/**
 * @file tests/unit/test_vr_compat_store.cpp
 * @brief Test §VR-COMPAT 相容性紀錄檔：src/vr/vr_compat_store.h（讀寫、清除、舊的一卡一眼失敗紀錄移轉）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

// local imports
#include <src/vr/vr_compat_store.h>

namespace vc = vr::compat;
namespace fs = std::filesystem;

namespace {
  /// 每個測試一個空的暫存目錄
  struct temp_dir_t {
    fs::path dir;

    temp_dir_t() {
      dir = fs::temp_directory_path() / ("viple_compat_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      fs::create_directories(dir);
    }

    ~temp_dir_t() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  };

  void write(const fs::path &p, const std::string &text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
  }

  std::string read(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
}  // namespace

TEST(VrCompatStore, RoundTrip) {
  vc::records_t recs;
  auto &r = recs[488310];
  r.name = "Eleven Table Tennis";
  vc::note_failure(r, vc::step_e::dual, "100", "second GPU failed: Xid 79", "second_gpu", "2.0.528", 10);
  vc::note_ok(r, vc::step_e::runtime, "100", "2.0.528", 20);
  r.scan = {"100", "2.0.528", "ok", "", 5};
  std::string err;
  vc::records_t back;
  ASSERT_TRUE(vc::parse_store(vc::store_json(recs).dump(), &back, &err)) << err;
  ASSERT_EQ(back.size(), 1u);
  const auto &b = back.at(488310);
  EXPECT_EQ(b.name, "Eleven Table Tennis");
  EXPECT_EQ(b.buildid, "100");
  ASSERT_TRUE(b.last_ok.has_value());
  EXPECT_EQ(*b.last_ok, vc::step_e::runtime);
  ASSERT_EQ(b.failed.count(vc::step_e::dual), 1u);
  EXPECT_EQ(b.failed.at(vc::step_e::dual).check, "second_gpu");
  EXPECT_EQ(b.failed.at(vc::step_e::dual).count, 1u);
  EXPECT_EQ(b.scan.verdict, "ok");
}

TEST(VrCompatStore, BadInputIsSkippedNotFatal) {
  vc::records_t recs;
  EXPECT_FALSE(vc::parse_store("not json", &recs));
  EXPECT_FALSE(vc::parse_store("[]", &recs));
  EXPECT_FALSE(vc::parse_store("{\"version\":1}", &recs));
  // 壞掉的項目略過：appid 不是數字、0、太大、步驟名稱不認得、型別不對
  ASSERT_TRUE(vc::parse_store(R"({"version":1,"games":{"abc":{},"0":{},"99999999999":{},"7":{"failed":{"warp":{"reason":"x"},"dual":"bad","runtime":{"reason":5,"count":-1}},"last_ok":"nope"}}})", &recs));
  ASSERT_EQ(recs.size(), 1u);
  const auto &r = recs.at(7);
  EXPECT_FALSE(r.last_ok.has_value());
  ASSERT_EQ(r.failed.size(), 1u);
  EXPECT_EQ(r.failed.at(vc::step_e::runtime).reason, "");
  EXPECT_EQ(r.failed.at(vc::step_e::runtime).count, 0u);
}

TEST(VrCompatStore, FileUpdateFindClear) {
  temp_dir_t t;
  const fs::path p = t.dir / vc::kStoreFile;
  vc::game_record_t r;
  EXPECT_FALSE(vc::find_record(p, 488310, &r));  // 檔案不存在＝沒有紀錄
  EXPECT_EQ(vc::clear_records(p, 0), 0);
  std::string err;
  ASSERT_TRUE(vc::update_record(p, 488310, [](vc::game_record_t &g) {
    vc::note_failure(g, vc::step_e::dual, "100", "layer declined", "dual_degraded", "v", 1);
  }, &err)) << err;
  ASSERT_TRUE(vc::update_record(p, 1623730, [](vc::game_record_t &g) {
    vc::note_ok(g, vc::step_e::runtime, "5", "v", 2);
  }, &err)) << err;
  EXPECT_FALSE(vc::update_record(p, 0, [](vc::game_record_t &) {}, &err));
  ASSERT_TRUE(vc::find_record(p, 488310, &r));
  EXPECT_EQ(r.failed.count(vc::step_e::dual), 1u);
  EXPECT_EQ(vc::all_records(p).size(), 2u);
  EXPECT_EQ(vc::clear_records(p, 999), 0);
  EXPECT_EQ(vc::clear_records(p, 1623730), 1);
  EXPECT_FALSE(vc::find_record(p, 1623730, nullptr));
  EXPECT_EQ(vc::clear_records(p, 0), 1);
  EXPECT_TRUE(vc::all_records(p).empty());
  // 壞掉的檔：讀成空的，寫入時從頭來
  write(p, "{broken");
  EXPECT_FALSE(vc::find_record(p, 488310, nullptr));
  ASSERT_TRUE(vc::update_record(p, 488310, [](vc::game_record_t &g) {
    g.name = "x";
  }, &err)) << err;
  EXPECT_TRUE(vc::find_record(p, 488310, nullptr));
}

TEST(VrCompatStore, IgnoredFailuresAreDroppedOnLoad) {
  // §DUAL-RULES：升級上來的主機帶著舊的紀錄檔。這幾種一讀到就丟掉，其他的留著；舊的單卡基準欄位略過
  const char *old_json = R"json({"version":1,"games":{
    "1":{"name":"a","buildid":"100","last_ok":"runtime","failed":{"dual":{"reason":"the second GPU overheated (85 C >= 85 C)","check":"dual_overheat","server_version":"2.0.545","time":1,"count":1}}},
    "2":{"name":"b","buildid":"100","failed":{"dual":{"reason":"dual 42.0 fps vs single 70.0 fps","check":"dual_slower","server_version":"2.1.1","time":1,"count":3}},
         "single_fps":70.0,"single_fps_time":5,"single_target_fps":144.0,"single_source":"runtime","single_samples":[{"fps":70.0,"time":5}]},
    "3":{"name":"c","buildid":"100","failed":{"dual":{"reason":"x","check":"dual_not_splitting","server_version":"2.1.1","time":1,"count":1}}},
    "4":{"name":"d","buildid":"","failed":{"dual":{"reason":"old","check":"legacy","server_version":"2.0.464","time":1,"count":2}}},
    "5":{"name":"e","buildid":"100","failed":{"dual":{"reason":"layer stopped splitting the eyes: development fault injection (VIPLE_MIRROR_DEV_FAULT)","check":"dual_degraded","server_version":"2.1.27","time":1,"count":1}}},
    "6":{"name":"f","buildid":"100","last_ok":"dual","failed":{"runtime":{"reason":"xrizer gave up","check":"shim","server_version":"2.1.27","time":1,"count":1}}}}})json";
  vc::records_t recs;
  std::string err;
  ASSERT_TRUE(vc::parse_store(old_json, &recs, &err)) << err;
  ASSERT_EQ(recs.size(), 6u);
  for (const uint32_t id : {1u, 2u, 3u, 4u, 5u}) {
    EXPECT_TRUE(recs.at(id).failed.empty()) << id;
  }
  EXPECT_EQ(recs.at(6).failed.at(vc::step_e::runtime).check, "shim");
  EXPECT_TRUE(recs.at(6).dual_ok_once);  // 舊檔沒有這個欄位：最近可用的是 dual＝成功過
  EXPECT_FALSE(recs.at(1).dual_ok_once);
  // 下一次寫檔就不在檔案裡了
  const std::string out = vc::store_json(recs).dump();
  for (const char *gone : {"single_", "dual_slower", "dual_overheat", "legacy", "fault injection"}) {
    EXPECT_EQ(out.find(gone), std::string::npos) << gone;
  }
}

TEST(VrCompatStore, DualOkOnceRoundTrip) {
  temp_dir_t t;
  const fs::path p = t.dir / vc::kStoreFile;
  std::string err;
  ASSERT_TRUE(vc::update_record(p, 7, [](vc::game_record_t &g) {
    vc::note_ok(g, vc::step_e::dual, "100", "2.1.28", 10);
    vc::note_failure(g, vc::step_e::dual, "100", "left", "game_exited_early", "2.1.28", 20);  // 清掉 last_ok
  }, &err)) << err;
  vc::game_record_t back;
  ASSERT_TRUE(vc::find_record(p, 7, &back));
  EXPECT_FALSE(back.last_ok.has_value());
  EXPECT_TRUE(back.dual_ok_once);
  EXPECT_TRUE(back.runtime_ok_once);
}

TEST(VrCompatStore, DualAutoRoundTripAndOldFile) {
  namespace dg = vr::dualgpu;
  dg::fingerprint_t f;
  f.gpu0 = "GeForce RTX 5060 Ti";
  f.gpu1 = "GeForce GTX 1660 Ti";
  f.driver = "555.85";
  f.buildid = "100";
  f.panel_hz = 144;
  f.eye_w = 2160;
  f.eye_h = 2160;
  dg::record_t one;
  one.way = dg::way_e::one;
  one.fp = f;
  one.sample_sec = 70;
  one.fps = 100.5;
  one.panel_hz = 144;
  one.eye_pixels = 4665600;
  one.latency_p95_ms = 12.5;
  one.time = 123;
  dg::record_t split = one;
  split.way = dg::way_e::split;
  split.fps = 130.25;
  split.latency_p95_ms = -1.0;  // 未知就不寫 lat_ms
  split.from_on = true;

  vc::records_t recs;
  auto &r = recs[488310];
  r.buildid = "100";
  r.dual_records.fold(one);
  r.dual_records.fold(split);
  r.dual_records.has_last_auto = true;
  r.dual_records.last_auto = dg::way_e::split;
  const std::string text = vc::store_json(recs).dump();
  EXPECT_NE(text.find("\"dual_auto\""), std::string::npos);
  EXPECT_EQ(vc::store_json(recs)["version"].get<int>(), 1);  // 版號不升：舊版主機略過新鍵

  vc::records_t back;
  std::string err;
  ASSERT_TRUE(vc::parse_store(text, &back, &err)) << err;
  const auto &b = back.at(488310);
  ASSERT_TRUE(b.dual_records.has_last_auto);
  EXPECT_EQ(b.dual_records.last_auto, dg::way_e::split);
  const auto eo = b.dual_records.effective(dg::way_e::one, f);
  ASSERT_TRUE(eo.has_value());
  EXPECT_DOUBLE_EQ(eo->fps, 100.5);
  EXPECT_DOUBLE_EQ(eo->latency_p95_ms, 12.5);
  EXPECT_EQ(eo->eye_pixels, 4665600u);
  const auto es = b.dual_records.effective(dg::way_e::split, f);
  ASSERT_TRUE(es.has_value());
  EXPECT_DOUBLE_EQ(es->fps, 130.25);
  EXPECT_DOUBLE_EQ(es->latency_p95_ms, -1.0);
  EXPECT_TRUE(es->from_on);
  EXPECT_FALSE(b.dual_records.effective(dg::way_e::one, [&] {
                 auto g = f;
                 g.driver = "556.12";
                 return g;
               }()).has_value());  // 指紋變了就當沒有

  // 舊檔（沒有 dual_auto）讀進來就是空的，其他欄位照舊
  vc::records_t old;
  ASSERT_TRUE(vc::parse_store(R"({"version":1,"games":{"7":{"name":"x","buildid":"100"}}})", &old, &err));
  EXPECT_TRUE(old.at(7).dual_records.empty());
  // 沒有量測紀錄的遊戲寫檔時不帶 dual_auto（逐字跟以前一樣）
  const std::string old_text = vc::store_json(old).dump();
  EXPECT_EQ(old_text.find("dual_auto"), std::string::npos);
}

TEST(VrCompatStore, DualAutoBadEntriesSkipped) {
  const char *text = R"json({"version":1,"games":{"7":{"buildid":"100","dual_auto":{"last_auto":"bogus","records":[
    {"way":"one","fps":100.0,"sec":70,"panel_hz":144,"eye_px":4665600,"fp":{"gpu0":"A","gpu1":"B","driver":"1","buildid":"100","panel_hz":144,"eye_w":2160,"eye_h":2160}},
    {"way":"warp","fps":100.0,"sec":70,"eye_px":4665600,"fp":{}},
    {"way":"split","fps":"fast","sec":70,"eye_px":4665600,"fp":{"buildid":"100"}},
    {"way":"split","fps":120.0,"sec":70,"eye_px":-5,"fp":{"buildid":"100"}},
    "junk",
    {"way":"split","fps":120.0,"sec":70,"eye_px":4665600,"lat_ms":"x","fp":{"buildid":"100","panel_hz":144,"eye_w":2160,"eye_h":2160}}
  ]}}}})json";
  vc::records_t recs;
  std::string err;
  ASSERT_TRUE(vc::parse_store(text, &recs, &err)) << err;
  const auto &r = recs.at(7);
  EXPECT_FALSE(r.dual_records.has_last_auto);  // 不認得的 last_auto 不算
  EXPECT_EQ(r.dual_records.history[0].size(), 1u);
  EXPECT_EQ(r.dual_records.history[1].size(), 1u);  // 只剩最後一筆好的 split（fps 字串、負像素都略過）
  EXPECT_DOUBLE_EQ(r.dual_records.history[1][0].latency_p95_ms, -1.0);  // lat_ms 型別不對當未知
}

TEST(VrCompatStore, LegacyFileIsRetiredNotMerged) {
  temp_dir_t t;
  const fs::path legacy = t.dir / ::vr::dualgpu::kStateFile;
  fs::path backup = legacy;
  backup += ".migrated";
  EXPECT_FALSE(vc::retire_legacy_file(t.dir).done);  // 沒有舊檔：不做事
  for (const char *content : {R"({"488310":{"result":"failed","reason":"x","server_version":"2.0.464","time":100,"count":1}})", "not json at all"}) {
    write(legacy, content);
    const auto m = vc::retire_legacy_file(t.dir);
    EXPECT_TRUE(m.done) << m.error;
    EXPECT_FALSE(fs::exists(legacy));
    EXPECT_EQ(read(backup), content);
    EXPECT_FALSE(fs::exists(t.dir / vc::kStoreFile));  // 不併進相容性紀錄
  }
}
