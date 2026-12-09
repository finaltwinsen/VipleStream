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

TEST(VrCompatStore, MigrateLegacyRecords) {
  ::vr::dualgpu::failures_t legacy;
  ::vr::dualgpu::record_failure(legacy, 488310, "second GPU failed: Xid 79", "2.0.464", 100);
  ::vr::dualgpu::record_failure(legacy, 488310, "second GPU failed: Xid 79", "2.0.464", 200);
  ::vr::dualgpu::record_failure(legacy, 494150, "", "2.0.470", 300);
  vc::records_t recs;
  // 新檔已經有一款比較新的 dual 結果：留新的，次數取大的
  vc::note_failure(recs[494150], vc::step_e::dual, "9", "newer reason", "second_gpu", "2.0.528", 900);
  // 舊檔 dual 失敗清掉 last_ok 時，時間與版號也一併清掉
  vc::note_ok(recs[488310], vc::step_e::dual, "", "2.0.528", 50);
  EXPECT_EQ(vc::migrate_legacy(recs, legacy), 2);
  const auto &a = recs.at(488310);
  EXPECT_FALSE(a.last_ok.has_value());
  EXPECT_TRUE(a.last_ok_version.empty());
  EXPECT_EQ(a.last_ok_time, 0);
  EXPECT_EQ(a.buildid, "");  // 舊紀錄不知道是哪個 build
  ASSERT_EQ(a.failed.count(vc::step_e::dual), 1u);
  EXPECT_EQ(a.failed.at(vc::step_e::dual).count, 2u);
  EXPECT_EQ(a.failed.at(vc::step_e::dual).check, "legacy");
  EXPECT_EQ(a.failed.at(vc::step_e::dual).server_version, "2.0.464");
  const auto &b = recs.at(494150);
  EXPECT_EQ(b.failed.at(vc::step_e::dual).reason, "newer reason");
  EXPECT_EQ(b.buildid, "9");
  // 移轉來的失敗擋下一卡一眼，直到遊戲換 build
  const vc::ladder_ctx_t ctx {&a, "", "v"};
  EXPECT_TRUE(vc::step_blocked(ctx, vc::step_e::dual, nullptr));
}

TEST(VrCompatStore, MigrateLegacyFileOnceAndKeepBackup) {
  temp_dir_t t;
  const fs::path legacy = t.dir / ::vr::dualgpu::kStateFile;
  std::string err;
  ASSERT_TRUE(::vr::dualgpu::store_failure(legacy, 488310, "layer stopped splitting the eyes", "2.0.464", 100, &err)) << err;
  {
    std::lock_guard lk(vc::store_mutex());
    const auto m = vc::migrate_legacy_file_locked(t.dir);
    EXPECT_TRUE(m.done) << m.error;
    EXPECT_EQ(m.records, 1);
  }
  EXPECT_FALSE(fs::exists(legacy));
  fs::path backup = legacy;
  backup += ".migrated";
  EXPECT_TRUE(fs::exists(backup));
  vc::game_record_t r;
  ASSERT_TRUE(vc::find_record(t.dir / vc::kStoreFile, 488310, &r));
  EXPECT_EQ(r.failed.at(vc::step_e::dual).reason, "layer stopped splitting the eyes");
  const std::string after_first = read(t.dir / vc::kStoreFile);
  {
    // 再跑一次：沒有舊檔、不做事
    std::lock_guard lk(vc::store_mutex());
    const auto m = vc::migrate_legacy_file_locked(t.dir);
    EXPECT_FALSE(m.done);
    EXPECT_TRUE(m.error.empty());
  }
  EXPECT_EQ(read(t.dir / vc::kStoreFile), after_first);
  // 降版的 server 又寫了舊檔：再併一次（不重複計數同一筆的時間較舊的內容）
  ASSERT_TRUE(::vr::dualgpu::store_failure(legacy, 488310, "again", "2.0.465", 200, &err)) << err;
  {
    std::lock_guard lk(vc::store_mutex());
    EXPECT_TRUE(vc::migrate_legacy_file_locked(t.dir).done);
  }
  ASSERT_TRUE(vc::find_record(t.dir / vc::kStoreFile, 488310, &r));
  EXPECT_EQ(r.failed.at(vc::step_e::dual).reason, "again");
  EXPECT_EQ(r.failed.at(vc::step_e::dual).count, 1u);  // 舊檔被改名後重寫，裡面只有一次
}

TEST(VrCompatStore, MigrateCorruptLegacyFile) {
  temp_dir_t t;
  write(t.dir / ::vr::dualgpu::kStateFile, "not json at all");
  std::lock_guard lk(vc::store_mutex());
  const auto m = vc::migrate_legacy_file_locked(t.dir);
  EXPECT_TRUE(m.done);  // 壞掉的舊檔照樣改名（不要每次啟動都再讀）
  EXPECT_EQ(m.records, 0);
  EXPECT_FALSE(fs::exists(t.dir / ::vr::dualgpu::kStateFile));
  EXPECT_FALSE(fs::exists(t.dir / vc::kStoreFile));  // 沒東西可併：不建新檔
}

TEST(VrCompatStore, BaselineRoundTripAndBackwardCompat) {
  // 舊檔沒有 single_fps 等欄位：仍可正常載入，single_fps 為 0
  {
    const char *old_json = R"({"version":1,"games":{"488310":{"name":"ETT","buildid":"100","prev_buildid":"","last_ok":"runtime","last_ok_version":"2.0.528","last_ok_time":10,"failed":{}}}})";
    vc::records_t recs;
    std::string err;
    ASSERT_TRUE(vc::parse_store(old_json, &recs, &err)) << err;
    ASSERT_EQ(recs.count(488310), 1u);
    EXPECT_DOUBLE_EQ(recs.at(488310).single_fps, 0.0);
    EXPECT_EQ(recs.at(488310).single_fps_time, 0);
    EXPECT_FALSE(vc::has_single_baseline(recs.at(488310), "100"));
  }

  // 新欄位讀寫往返：含 single_fps、single_fps_time、single_target_fps、single_source、single_samples
  temp_dir_t t;
  const fs::path p = t.dir / vc::kStoreFile;
  std::string err;
  ASSERT_TRUE(vc::update_record(p, 342180, [](vc::game_record_t &g) {
    g.name = "Arizona Sunshine";
    vc::note_ok(g, vc::step_e::runtime, "999", "2.0.600", 100);
    vc::note_single_baseline(g, "999", 68.5, 144.0, "runtime", 110);
    vc::note_single_baseline(g, "999", 70.0, 144.0, "runtime", 120);
  }, &err)) << err;

  vc::game_record_t back;
  ASSERT_TRUE(vc::find_record(p, 342180, &back));
  EXPECT_EQ(back.name, "Arizona Sunshine");
  EXPECT_EQ(back.buildid, "999");
  EXPECT_DOUBLE_EQ(back.single_fps, 70.0);
  EXPECT_EQ(back.single_fps_time, 120);
  EXPECT_DOUBLE_EQ(back.single_target_fps, 144.0);
  EXPECT_EQ(back.single_source, "runtime");
  ASSERT_EQ(back.single_samples.size(), 2u);
  EXPECT_DOUBLE_EQ(back.single_samples[0].fps, 68.5);
  EXPECT_DOUBLE_EQ(back.single_samples[1].fps, 70.0);
}
