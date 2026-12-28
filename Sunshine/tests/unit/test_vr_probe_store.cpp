/**
 * @file tests/unit/test_vr_probe_store.cpp
 * @brief §VR-PROBE-STORE：VR 編碼器探測結果落地檔的鍵比對、過期、序列化往返與壞檔處理（src/vr/vr_probe_store.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_probe_store.h>

namespace ps = vr::probe_store;

namespace {
  constexpr size_t kFlags = 6;

  ps::key_t make_key() {
    ps::key_t k;
    k.packed_w = 4320;
    k.packed_h = 2160;
    k.hz = 144;
    k.codec_mask = 0x2;
    k.ir_frames = 8;
    k.adapter = "10de:2d04:12345678:a1:32.0.15.9144:NVIDIA GeForce RTX 5060 Ti";
    k.gpus = "10de:2d04:12345678:a1:32.0.15.9144:o1|10de:2191:87654321:a1:32.0.15.9144:o0";
    k.server = "2.1.14";
    k.encoder = "";
    k.hevc_mode = 0;
    k.av1_mode = 0;
    k.adapter_name = "";
    k.config = "1765600000:1234";
    return k;
  }

  ps::entry_t make_entry() {
    ps::entry_t e;
    e.key = make_key();
    e.stored_unix = 1765600000;
    e.full_ms = 1800;
    e.state.chosen = "nvenc";
    e.state.hevc_mode = 3;
    e.state.av1_mode = 3;
    e.state.ref_frames_invalidation = true;
    e.state.yuv444[1] = true;
    e.state.vr_intra_refresh = true;
    e.state.capture_source = 1;
    e.state.caps = {{"nvenc", "110101", "111111", "110001"}, {"quicksync", "000000", "000000", "000000"}};
    return e;
  }
}  // namespace

TEST(VrProbeStoreTest, RoundTripKeepsEveryField) {
  std::vector<ps::entry_t> v {make_entry()};
  auto e2 = make_entry();
  e2.key.hz = 90;
  e2.state.caps.clear();
  e2.state.chosen = "amdvce";
  v.push_back(e2);
  const auto text = ps::serialize(v);
  const auto back = ps::parse(text, kFlags);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(*back, v);
}

TEST(VrProbeStoreTest, EmptyListRoundTrips) {
  const auto back = ps::parse(ps::serialize({}), kFlags);
  ASSERT_TRUE(back.has_value());
  EXPECT_TRUE(back->empty());
}

TEST(VrProbeStoreTest, AnyChangeInTheKeyIsAMiss) {
  const std::vector<ps::entry_t> v {make_entry()};
  const int64_t now = 1765600100;
  ps::miss_e why {};
  ASSERT_NE(ps::find(v, make_key(), now, 86400, &why), nullptr);
  EXPECT_EQ(why, ps::miss_e::hit);

  // 每個欄位單獨改一次都不可以命中：驅動更新、換卡、插拔螢幕、升版、改設定、換形狀
  std::vector<void (*)(ps::key_t &)> changes = {
    [](ps::key_t &k) { k.packed_w = 2880; },
    [](ps::key_t &k) { k.packed_h = 1440; },
    [](ps::key_t &k) { k.hz = 90; },
    [](ps::key_t &k) { k.codec_mask = 0x6; },
    [](ps::key_t &k) { k.ir_frames = 1; },
    [](ps::key_t &k) { k.adapter = "10de:2d04:12345678:a1:32.0.15.9200:NVIDIA GeForce RTX 5060 Ti"; },
    [](ps::key_t &k) { k.gpus = "10de:2d04:12345678:a1:32.0.15.9144:o1"; },
    [](ps::key_t &k) { k.server = "2.1.15"; },
    [](ps::key_t &k) { k.encoder = "nvenc"; },
    [](ps::key_t &k) { k.hevc_mode = 2; },
    [](ps::key_t &k) { k.av1_mode = 1; },
    [](ps::key_t &k) { k.adapter_name = "NVIDIA GeForce GTX 1660 Ti"; },
    [](ps::key_t &k) { k.config = "1765600500:1234"; },
  };
  for (size_t i = 0; i < changes.size(); ++i) {
    auto k = make_key();
    changes[i](k);
    EXPECT_EQ(ps::find(v, k, now, 86400, &why), nullptr) << "change #" << i;
    EXPECT_EQ(why, ps::miss_e::not_found) << "change #" << i;
  }
}

TEST(VrProbeStoreTest, OldOrFutureEntriesAreNotUsed) {
  const std::vector<ps::entry_t> v {make_entry()};
  ps::miss_e why {};
  EXPECT_NE(ps::find(v, make_key(), 1765600000 + 86400, 86400, &why), nullptr);
  EXPECT_EQ(ps::find(v, make_key(), 1765600000 + 86401, 86400, &why), nullptr);
  EXPECT_EQ(why, ps::miss_e::expired);
  // 時鐘倒退（現在比存的時間早）：不可信
  EXPECT_EQ(ps::find(v, make_key(), 1765599999, 86400, &why), nullptr);
  EXPECT_EQ(why, ps::miss_e::expired);
}

TEST(VrProbeStoreTest, MalformedFilesAreRejectedWhole) {
  const auto good = ps::serialize({make_entry()});
  ASSERT_TRUE(ps::parse(good, kFlags).has_value());

  EXPECT_FALSE(ps::parse("", kFlags).has_value());
  EXPECT_FALSE(ps::parse("VIPLE-VR-PROBE-STORE\t2\n", kFlags).has_value());  // 別的格式版號
  // 旗標數不同（別的 server 版本寫的）
  EXPECT_FALSE(ps::parse(good, kFlags + 1).has_value());
  // 少了一行 caps（檔案被截斷）
  const auto truncated = good.substr(0, good.rfind("C\t"));
  EXPECT_FALSE(ps::parse(truncated, kFlags).has_value());
  // 數字欄位壞掉
  auto bad = good;
  bad.replace(bad.find("\t4320\t"), 6, "\t43x0\t");
  EXPECT_FALSE(ps::parse(bad, kFlags).has_value());
  // 旗標字串有 0／1 以外的字元
  auto bad2 = good;
  bad2.replace(bad2.find("110101"), 6, "1101x1");
  EXPECT_FALSE(ps::parse(bad2, kFlags).has_value());
  // 多出一行不認得的
  EXPECT_FALSE(ps::parse(good + "X\tjunk\n", kFlags).has_value());
}

TEST(VrProbeStoreTest, CrlfLineEndingsAreAccepted) {
  auto text = ps::serialize({make_entry()});
  std::string crlf;
  for (char c : text) {
    if (c == '\n') {
      crlf += "\r\n";
    } else {
      crlf += c;
    }
  }
  const auto back = ps::parse(crlf, kFlags);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->size(), 1u);
}

TEST(VrProbeStoreTest, SeparatorsInStringsCannotBreakTheFile) {
  auto e = make_entry();
  e.key.adapter = "name\twith\ttabs\nand newline";
  const auto back = ps::parse(ps::serialize({e}), kFlags);
  ASSERT_TRUE(back.has_value());
  ASSERT_EQ(back->size(), 1u);
  EXPECT_EQ((*back)[0].key.adapter, "name with tabs and newline");
  // 呼叫端算鍵時也用 sanitize，存進去的和下一次算出來的才會一樣
  auto k = make_key();
  k.adapter = ps::sanitize("name\twith\ttabs\nand newline");
  EXPECT_NE(ps::find(*back, k, 1765600001, 86400), nullptr);
}

TEST(VrProbeStoreTest, UpsertReplacesSameKeyAndDropsOldest) {
  std::vector<ps::entry_t> v;
  for (int i = 0; i < 4; ++i) {
    auto e = make_entry();
    e.key.hz = 60 + i;
    e.stored_unix = 1000 + i;
    ps::upsert(v, e, 3);
  }
  ASSERT_EQ(v.size(), 3u);
  for (const auto &e : v) {
    EXPECT_NE(e.key.hz, 60);  // 最舊的那筆被丟掉
  }
  auto again = make_entry();
  again.key.hz = 62;
  again.stored_unix = 2000;
  again.full_ms = 999;
  ps::upsert(v, again, 3);
  ASSERT_EQ(v.size(), 3u);
  int found = 0;
  for (const auto &e : v) {
    if (e.key.hz == 62) {
      ++found;
      EXPECT_EQ(e.full_ms, 999);
    }
  }
  EXPECT_EQ(found, 1);
}

TEST(VrProbeStoreTest, EraseRemovesOnlyThatKey) {
  std::vector<ps::entry_t> v {make_entry()};
  auto other = make_entry();
  other.key.hz = 90;
  v.push_back(other);
  EXPECT_TRUE(ps::erase(v, make_key()));
  EXPECT_FALSE(ps::erase(v, make_key()));
  ASSERT_EQ(v.size(), 1u);
  EXPECT_EQ(v[0].key.hz, 90);
}

TEST(VrProbeStoreTest, SavedMsNeverNegative) {
  EXPECT_EQ(ps::saved_ms(1800, 200), 1600);
  EXPECT_EQ(ps::saved_ms(1800, 2000), 0);
  EXPECT_EQ(ps::saved_ms(0, 200), 0);
}

// 只看內容：同樣的內容（什麼都沒改就按儲存）同一個值，改一個字、多一行都不同
TEST(VrProbeStoreTest, ContentStampFollowsTheContentOnly) {
  EXPECT_EQ(ps::content_stamp("vr_av1 = auto\n"), ps::content_stamp("vr_av1 = auto\n"));
  EXPECT_NE(ps::content_stamp("vr_av1 = auto\n"), ps::content_stamp("vr_av1 = autO\n"));
  EXPECT_NE(ps::content_stamp("a = 1\n"), ps::content_stamp("a = 1\n\n"));
  EXPECT_NE(ps::content_stamp("ab"), ps::content_stamp("ba"));
  EXPECT_EQ(ps::content_stamp(""), "0:cbf29ce484222325");  // FNV-1a 64 的起始值
  EXPECT_EQ(ps::content_stamp("a"), "1:af63dc4c8601ec8c");
  // 存進檔案的值不可以被清理成別的樣子，不然下次一定對不上
  EXPECT_EQ(ps::sanitize(ps::content_stamp("a")), ps::content_stamp("a"));
}
