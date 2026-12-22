/**
 * @file tests/unit/test_video_probe_cache_2d.cpp
 * @brief §PROBE-CACHE-2D：2D 編碼器探測快取的沿用判斷（src/video_probe_cache_2d.h）。
 */
#include "../tests_common.h"

#include <src/video_probe_cache_2d.h>

namespace pc = video::probe_cache_2d;

namespace {
  constexpr const char *k5060 = "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9144";
  constexpr const char *k1660 = "00000000000456cd:10de:2191:87654321:a1:32.0.15.9144";

  pc::key_t stored_key() {
    pc::key_t k;
    k.adapter = k5060;
    k.hdr = false;
    k.encoder = "";
    k.hevc_mode = 0;
    k.av1_mode = 0;
    k.adapter_name = "";
    k.output_name = "{abc}";
    return k;
  }

  pc::key_t config_now() {
    auto k = stored_key();
    k.adapter.clear();  // 設定那一段不看卡
    k.hdr = true;
    return k;
  }
}  // namespace

TEST(ProbeCache2d, NoEntryMisses) {
  EXPECT_EQ(pc::check_config(std::nullopt, config_now()), pc::verdict_e::no_entry);
}

TEST(ProbeCache2d, SameConfigHitsRegardlessOfAdapterAndHdrFieldsInConfigStage) {
  EXPECT_EQ(pc::check_config(stored_key(), config_now()), pc::verdict_e::hit);
}

TEST(ProbeCache2d, AnyEncoderSettingChangeMisses) {
  const auto s = stored_key();
  auto n = config_now();
  n.encoder = "nvenc";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.hevc_mode = 3;
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.av1_mode = 1;
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.adapter_name = "NVIDIA GeForce GTX 1660 Ti";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
  n = config_now();
  n.output_name = "{def}";
  EXPECT_EQ(pc::check_config(s, n), pc::verdict_e::config_changed);
}

TEST(ProbeCache2d, OldCapabilityVersionMisses) {
  auto s = stored_key();
  s.caps_version = pc::k_current_caps_version - 1;
  EXPECT_EQ(pc::check_config(s, config_now()), pc::verdict_e::capabilities_version);
  EXPECT_EQ(pc::verdict_name(pc::verdict_e::capabilities_version), "probe capability version changed");
  EXPECT_TRUE(pc::miss_drops_cache(pc::verdict_e::capabilities_version, 4));
}

TEST(ProbeCache2d, StoredWithoutAdapterNeverHits) {
  auto s = stored_key();
  s.adapter.clear();
  EXPECT_EQ(pc::check_config(s, config_now()), pc::verdict_e::adapter_unknown);
}

TEST(ProbeCache2d, SameAdapterSameHdrHits) {
  EXPECT_EQ(pc::check_display(stored_key(), k5060, false), pc::verdict_e::hit);
}

TEST(ProbeCache2d, OutputMovedToAnotherCardMisses) {
  // 1660 Ti 沒有 AV1：沿用 5060 Ti 的結果會讓 client 拿到錯的能力
  EXPECT_EQ(pc::check_display(stored_key(), k1660, false), pc::verdict_e::adapter_changed);
}

TEST(ProbeCache2d, DriverUpdateMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9200", false), pc::verdict_e::adapter_changed);
}

TEST(ProbeCache2d, UnknownAdapterMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), "", false), pc::verdict_e::adapter_unknown);
}

TEST(ProbeCache2d, HdrToggleMisses) {
  EXPECT_EQ(pc::check_display(stored_key(), k5060, true), pc::verdict_e::hdr_changed);
  auto s = stored_key();
  s.hdr = true;
  EXPECT_EQ(pc::check_display(s, k5060, false), pc::verdict_e::hdr_changed);
  EXPECT_EQ(pc::check_display(s, k5060, true), pc::verdict_e::hit);
}

TEST(ProbeCache2d, MayStore) {
  EXPECT_TRUE(pc::may_store(k5060, false, false, 10));  // /launch 的探測：不看開機時間
  EXPECT_FALSE(pc::may_store("", false, false, 10000));
  EXPECT_FALSE(pc::may_store(k5060, true, false, 10000));  // 軟體編碼
  EXPECT_FALSE(pc::may_store(k5060, false, true, 60));  // 剛開機的啟動探測
  EXPECT_FALSE(pc::may_store(k5060, false, true, -1));
  EXPECT_FALSE(pc::may_store(k5060, false, true, pc::k_min_uptime_for_startup_seed_s - 1));
  EXPECT_TRUE(pc::may_store(k5060, false, true, pc::k_min_uptime_for_startup_seed_s));
}

TEST(ProbeCache2d, RevalidatePicksHighestClaim) {
  using p = pc::revalidate_pick_t;
  EXPECT_EQ(pc::revalidate_pick(true, true, true, true), (p {2, 1}));
  EXPECT_EQ(pc::revalidate_pick(true, true, true, false), (p {2, 0}));
  EXPECT_EQ(pc::revalidate_pick(true, true, false, false), (p {1, 1}));
  EXPECT_EQ(pc::revalidate_pick(true, false, false, false), (p {1, 0}));
  EXPECT_EQ(pc::revalidate_pick(false, false, false, false), (p {0, 0}));
}

// §REVIEW-1214 PROBE-DOWNGRADE：比同一把鍵看過的最佳結果少就不存
TEST(ProbeCache2d, DowngradeDetection) {
  const pc::caps_t full {0, pc::cap_h264 | pc::cap_hevc | pc::cap_hevc_10bit | pc::cap_av1 | pc::cap_av1_10bit | pc::cap_rfi};
  const pc::caps_t no_av1 {0, pc::cap_h264 | pc::cap_hevc | pc::cap_hevc_10bit | pc::cap_rfi};
  const pc::caps_t full_plus444 {0, full.bits | pc::cap_yuv444_hevc};
  EXPECT_FALSE(pc::is_downgrade(full, full));
  EXPECT_TRUE(pc::is_downgrade(full, no_av1));  // 這次少探到 AV1
  EXPECT_FALSE(pc::is_downgrade(no_av1, full));  // 多了：升級
  EXPECT_FALSE(pc::is_downgrade(full, full_plus444));
  // 多一項少一項也算少
  EXPECT_TRUE(pc::is_downgrade(full_plus444, pc::caps_t {0, no_av1.bits | pc::cap_yuv444_hevc | pc::cap_yuv444_av1}));
  // 換成探測順序較後的編碼器（例如 NVENC 沒起來、退到軟體）＝降級；較前的＝升級
  EXPECT_TRUE(pc::is_downgrade(full, pc::caps_t {3, full.bits}));
  EXPECT_FALSE(pc::is_downgrade(pc::caps_t {3, pc::cap_h264}, pc::caps_t {0, pc::cap_h264}));
  // 沒有比較對象／這次沒選到
  EXPECT_FALSE(pc::is_downgrade(pc::caps_t {}, no_av1));
  EXPECT_TRUE(pc::is_downgrade(full, pc::caps_t {}));
}

TEST(ProbeCache2d, DecideStoreComparesOnlyTheSameKey) {
  const pc::caps_t full {0, pc::cap_h264 | pc::cap_hevc | pc::cap_av1};
  const pc::caps_t no_av1 {0, pc::cap_h264 | pc::cap_hevc};
  const auto k = stored_key();
  // 還沒有最佳結果：存
  EXPECT_EQ(pc::decide_store(std::nullopt, k, no_av1), pc::store_e::store);
  const std::optional<pc::best_t> best = pc::best_t {k, full};
  EXPECT_EQ(pc::decide_store(best, k, full), pc::store_e::store);
  EXPECT_EQ(pc::decide_store(best, k, no_av1), pc::store_e::skip_downgrade);
  // 換卡、換驅動、改設定、HDR 不同：不同的鍵，不比較
  auto other = k;
  other.adapter = k1660;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.adapter = "00000000000123ab:10de:2d04:12345678:a1:32.0.15.9200";
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.av1_mode = 1;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
  other = k;
  other.hdr = !k.hdr;
  EXPECT_EQ(pc::decide_store(best, other, no_av1), pc::store_e::store);
}

// ---- 每個擷取來源各留一筆（Linux：KMS 與 KWin 虛擬螢幕輪流用）----

namespace {
  struct entry_t {
    pc::key_t key;
    int tag = 0;
  };

  pc::key_t source_key(const char *adapter, bool hdr) {
    auto k = stored_key();
    k.adapter = adapter;
    k.hdr = hdr;
    return k;
  }

  const auto kms = source_key("kms|mem=3|cap=0000:02:00.0|gpus", true);
  const auto pipewire = source_key("pipewire|mem=3|cap=-|via=dmabuf|gpus", false);
}  // namespace

TEST(ProbeCache2dEntries, AlternatingCaptureSourcesKeepBothResults) {
  pc::entries_t<entry_t> c;
  c.put({kms, 1}, 4);
  c.put({pipewire, 2}, 4);
  ASSERT_EQ(c.size(), 2u);
  ASSERT_NE(c.find(kms), nullptr);
  EXPECT_EQ(c.find(kms)->tag, 1);
  ASSERT_NE(c.find(pipewire), nullptr);
  EXPECT_EQ(c.find(pipewire)->tag, 2);
}

TEST(ProbeCache2dEntries, FindNeedsTheSameAdapterAndHdr) {
  pc::entries_t<entry_t> c;
  c.put({kms, 1}, 4);
  auto sdr = kms;
  sdr.hdr = false;
  EXPECT_EQ(c.find(sdr), nullptr);
  EXPECT_EQ(c.find(pipewire), nullptr);
}

TEST(ProbeCache2dEntries, PutReplacesTheSameKeyAndDropsOtherSettings) {
  pc::entries_t<entry_t> c;
  c.put({kms, 1}, 4);
  c.put({pipewire, 2}, 4);
  c.put({kms, 3}, 4);
  EXPECT_EQ(c.size(), 2u);
  EXPECT_EQ(c.front()->tag, 3);

  auto changed = kms;
  changed.encoder = "vaapi";
  c.put({changed, 4}, 4);  // 設定改了：舊設定的全部丟掉
  EXPECT_EQ(c.size(), 1u);
  EXPECT_EQ(c.find(pipewire), nullptr);
}

TEST(ProbeCache2dEntries, TouchDecidesWhatIsDropped) {
  pc::entries_t<entry_t> c;
  const auto third = source_key("x11|mem=3|cap=-|via=mem|gpus", false);
  c.put({kms, 1}, 2);
  c.put({pipewire, 2}, 2);
  c.touch(kms);
  EXPECT_EQ(c.front()->tag, 1);
  c.put({third, 3}, 2);
  EXPECT_EQ(c.size(), 2u);
  EXPECT_NE(c.find(kms), nullptr);
  EXPECT_EQ(c.find(pipewire), nullptr);
}

// 上限 1（Windows）＝原本只留最後一筆的行為
TEST(ProbeCache2dEntries, LimitOfOneKeepsOnlyTheLastResult) {
  pc::entries_t<entry_t> c;
  c.put({kms, 1}, 1);
  c.put({pipewire, 2}, 1);
  EXPECT_EQ(c.size(), 1u);
  EXPECT_EQ(c.front()->tag, 2);
  c.clear();
  EXPECT_EQ(c.front(), nullptr);
}

TEST(ProbeCache2dEntries, OnlyASettingsChangeDropsEveryEntry) {
  for (const auto v : {pc::verdict_e::adapter_unknown, pc::verdict_e::adapter_changed, pc::verdict_e::hdr_changed, pc::verdict_e::no_match}) {
    EXPECT_FALSE(pc::miss_drops_cache(v, 4)) << pc::verdict_name(v);
    EXPECT_TRUE(pc::miss_drops_cache(v, 1)) << pc::verdict_name(v);
  }
  EXPECT_TRUE(pc::miss_drops_cache(pc::verdict_e::config_changed, 4));
  EXPECT_FALSE(pc::miss_drops_cache(pc::verdict_e::no_entry, 1));
}
