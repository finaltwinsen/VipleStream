/**
 * @file tests/unit/test_vr_dualgpu_record.cpp
 * @brief Test §VR-DUAL-AUTO（異色瞳第 4 期）：src/vr/vr_dualgpu_record.h 的收集器、指紋、中位數彙總、
 *        比較規則與「自動」選擇（pair_ok 成立／強弱配、只有一邊的紀錄、遲滯、延遲閘門）；
 *        接進 decide()／evaluate() 的行為（後半）打 vr_dualgpu_negotiate.h 的 evaluate()，系統查詢換成假的。
 *        接進 decide() 的行為在 test_vr_dualgpu_auto（同檔後半）打 vr_dualgpu_negotiate.h 的 evaluate()。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <cmath>
#include <string>

// local imports
#include <src/vr/vr_dualgpu_negotiate.h>
#include <src/vr/vr_dualgpu_record.h>

namespace dg = vr::dualgpu;

namespace {
  dg::fingerprint_t fp(const char *driver = "555.85", const char *build = "100", int hz = 144, int ew = 2160, int eh = 2160) {
    dg::fingerprint_t f;
    f.gpu0 = "GeForce RTX 5060 Ti";
    f.gpu1 = "GeForce GTX 1660 Ti";
    f.driver = driver;
    f.buildid = build;
    f.panel_hz = hz;
    f.eye_w = ew;
    f.eye_h = eh;
    return f;
  }

  dg::record_t rec(dg::way_e way, double fps, uint64_t eye_px, double lat = -1.0, bool from_on = false, double sec = 70.0,
                   const dg::fingerprint_t &f = fp()) {
    dg::record_t r;
    r.way = way;
    r.fp = f;
    r.sample_sec = sec;
    r.fps = fps;
    r.panel_hz = f.panel_hz;
    r.eye_pixels = eye_px;
    r.latency_p95_ms = lat;
    r.from_on = from_on;
    r.time = 1000;
    return r;
  }

  constexpr uint64_t k_full_px = 2160ull * 2160ull;

  /// 收集器餵滿：start=0 起每 10 秒一筆到 end_sec，fps／px 固定，latency 全未知
  dg::collector_t feed_steady(dg::way_e way, double end_sec, double fps, uint64_t px, bool from_on = false) {
    dg::collector_t c;
    c.begin(way, fp(), from_on, 0.0);
    for (double t = 0.0; t <= end_sec; t += 10.0) {
      dg::sample_t s;
      s.now_sec = t;
      s.fps = fps;
      s.eye_pixels = px;
      s.panel_hz = 144;
      c.feed(s);
    }
    return c;
  }
}  // namespace

// ── 指紋 ────────────────────────────────────────────────────────────────────

TEST(VrDualAutoRecord, FingerprintDiffersOnEveryField) {
  const auto base = fp();
  EXPECT_EQ(base, fp());
  EXPECT_NE(base, fp("556.12"));
  EXPECT_NE(base, fp("555.85", "101"));
  EXPECT_NE(base, fp("555.85", "100", 120));
  EXPECT_NE(base, fp("555.85", "100", 144, 1920));
  EXPECT_NE(base, fp("555.85", "100", 144, 2160, 1920));
  auto g = base;
  g.gpu1 = "GeForce RTX 4070";
  EXPECT_NE(base, g);
  EXPECT_EQ(base.negotiated_pixels(), k_full_px);
  EXPECT_EQ(fp("555.85", "100", 144, 0, 0).negotiated_pixels(), 0u);
}

// ── 收集器 ──────────────────────────────────────────────────────────────────

TEST(VrDualAutoCollector, WarmupSamplesDoNotCount) {
  // 前 30 秒的樣本不算：0→90 秒餵樣，穩定的只有 30→90＝60 秒
  const auto c = feed_steady(dg::way_e::one, 90.0, 120.0, k_full_px);
  EXPECT_EQ(c.samples(), 6u);
  const auto r = c.finish(2000);
  ASSERT_TRUE(r.has_value());
  EXPECT_DOUBLE_EQ(r->fps, 120.0);
  EXPECT_DOUBLE_EQ(r->sample_sec, 60.0);
  EXPECT_EQ(r->eye_pixels, k_full_px);
  EXPECT_DOUBLE_EQ(r->latency_p95_ms, -1.0);  // 沒有量到延遲就標未知
}

TEST(VrDualAutoCollector, TooShortIsNotARecord) {
  const auto c = feed_steady(dg::way_e::split, 80.0, 100.0, k_full_px);
  EXPECT_EQ(c.finish(2000).has_value(), false);  // 穩定只有 50 秒
  EXPECT_NE(c.why_not().find("50"), std::string::npos) << c.why_not();
  const auto empty = dg::collector_t {};
  EXPECT_FALSE(empty.finish(1).has_value());
  EXPECT_EQ(empty.why_not(), "not started");
}

TEST(VrDualAutoCollector, NoNewFramesAndHeadsetOffAreNotStable) {
  dg::collector_t c;
  c.begin(dg::way_e::one, fp(), false, 0.0);
  const auto feed = [&](double t, double fps, bool fresh, bool worn) {
    dg::sample_t s;
    s.now_sec = t;
    s.fps = fps;
    s.eye_pixels = k_full_px;
    s.panel_hz = 144;
    s.has_new_frames = fresh;
    s.worn = worn;
    c.feed(s);
  };
  for (double t = 0; t <= 30; t += 10) {
    feed(t, 120.0, true, true);  // 暖機
  }
  for (double t = 40; t <= 70; t += 10) {
    feed(t, 5.0, false, true);  // 選單停住／載入：沒有新畫面，不算
  }
  for (double t = 80; t <= 90; t += 10) {
    feed(t, 120.0, true, false);  // 頭盔拿下：不算
  }
  for (double t = 100; t <= 150; t += 10) {
    feed(t, 120.0, true, true);  // 穩定：100→150 這六格累計 60 秒
  }
  const auto r = c.finish(1);
  ASSERT_TRUE(r.has_value()) << c.why_not();
  EXPECT_DOUBLE_EQ(r->fps, 120.0);  // 停住那幾格的 5 fps 沒有進來
  EXPECT_DOUBLE_EQ(r->sample_sec, 60.0);
}

TEST(VrDualAutoCollector, MediansAndKnownLatencyOnly) {
  dg::collector_t c;
  c.begin(dg::way_e::split, fp(), true, 0.0);
  const double fps_seq[] = {90, 100, 110, 100, 100, 100, 100};  // 暖機之後取後 6 個的樣本間隔
  for (int i = 0; i < 7; ++i) {
    dg::sample_t s;
    s.now_sec = i * 10.0;
    s.fps = fps_seq[i];
    s.eye_pixels = k_full_px;
    s.panel_hz = 144;
    s.latency_p95_ms = i >= 3 ? 10.0 + i : -1.0;  // 前幾格未知，後面有量到
    c.feed(s);
  }
  for (double t = 70; t <= 90; t += 10) {
    dg::sample_t s;
    s.now_sec = t;
    s.fps = 100.0;
    s.eye_pixels = k_full_px;
    s.panel_hz = 144;
    s.latency_p95_ms = 20.0;
    c.feed(s);
  }
  const auto r = c.finish(42);
  ASSERT_TRUE(r.has_value());
  EXPECT_TRUE(r->from_on);
  EXPECT_EQ(r->time, 42);
  EXPECT_DOUBLE_EQ(r->fps, 100.0);
  EXPECT_GE(r->latency_p95_ms, 0.0);
}

TEST(VrDualAutoCollector, DiscardAndBackwardsClock) {
  auto c = feed_steady(dg::way_e::split, 90.0, 100.0, k_full_px);
  c.discard("layer stopped splitting");
  EXPECT_FALSE(c.finish(1).has_value());
  EXPECT_EQ(c.why_not(), "layer stopped splitting");

  dg::collector_t b;
  b.begin(dg::way_e::one, fp(), false, 0.0);
  dg::sample_t back;
  back.now_sec = 50;
  back.fps = 120;
  back.eye_pixels = k_full_px;
  back.panel_hz = 144;
  b.feed(back);
  back.now_sec = 40;  // 時鐘倒退：忽略，不倒扣穩定秒數
  b.feed(back);
  EXPECT_EQ(b.samples(), 0u);  // 50 秒那筆還在暖機之後的第一格（沒有間隔）也不算樣本
}

// ── 最近三場中位數 ───────────────────────────────────────────────────────────

TEST(VrDualAutoRecords, MedianOfRecentThreeBadSessionCannotTakeIt) {
  dg::game_records_t gr;
  gr.fold(rec(dg::way_e::one, 100.0, k_full_px));
  gr.fold(rec(dg::way_e::one, 104.0, k_full_px));
  gr.fold(rec(dg::way_e::one, 20.0, k_full_px));  // 單一壞場
  const auto e = gr.effective(dg::way_e::one, fp());
  ASSERT_TRUE(e.has_value());
  EXPECT_DOUBLE_EQ(e->fps, 100.0);

  // 第四場進來只留最近三場
  gr.fold(rec(dg::way_e::one, 108.0, k_full_px));
  const auto e2 = gr.effective(dg::way_e::one, fp());
  ASSERT_TRUE(e2.has_value());
  EXPECT_DOUBLE_EQ(e2->fps, 104.0);
  EXPECT_EQ(gr.history[dg::way_index(dg::way_e::one)].size(), 3u);
}

TEST(VrDualAutoRecords, FingerprintChangeMeansNoRecord) {
  dg::game_records_t gr;
  gr.fold(rec(dg::way_e::split, 130.0, k_full_px, -1.0, true));
  EXPECT_TRUE(gr.effective(dg::way_e::split, fp()).has_value());
  EXPECT_FALSE(gr.effective(dg::way_e::split, fp("556.12")).has_value());       // 驅動換版
  EXPECT_FALSE(gr.effective(dg::way_e::split, fp("555.85", "101")).has_value());  // 遊戲換 build
  EXPECT_FALSE(gr.effective(dg::way_e::split, fp("555.85", "100", 120)).has_value());
  EXPECT_FALSE(gr.effective(dg::way_e::one, fp()).has_value());
  // 新指紋的一筆進來，舊指紋的自動清掉（不會混著算）
  gr.fold(rec(dg::way_e::split, 90.0, k_full_px, -1.0, false, 70.0, fp("556.12")));
  EXPECT_FALSE(gr.effective(dg::way_e::split, fp()).has_value());
  const auto e = gr.effective(dg::way_e::split, fp("556.12"));
  ASSERT_TRUE(e.has_value());
  EXPECT_FALSE(e->from_on);
}

TEST(VrDualAutoRecords, FromOnSurvivesAMixedHistory) {
  dg::game_records_t gr;
  gr.fold(rec(dg::way_e::split, 100.0, k_full_px, -1.0, true));
  gr.fold(rec(dg::way_e::split, 102.0, k_full_px, -1.0, false));
  const auto e = gr.effective(dg::way_e::split, fp());
  ASSERT_TRUE(e.has_value() && e->from_on);  // 最近三場裡有一場是「啟用」量到的
}

// ── 比較 ────────────────────────────────────────────────────────────────────

TEST(VrDualAutoCompare, SingleAtPanelFullSizeStaysSingle) {
  const auto one = rec(dg::way_e::one, 144.0, k_full_px);
  const auto split = rec(dg::way_e::split, 144.0, k_full_px * 2);  // 張數一樣但像素多一倍也不換
  const auto c = dg::compare_records(one, split, false);
  EXPECT_EQ(c.way, dg::way_e::one);
  // 到 97% 門檻（139.68）也算到面板
  EXPECT_EQ(dg::compare_records(rec(dg::way_e::one, 141.0, k_full_px), split, false).way, dg::way_e::one);
}

TEST(VrDualAutoCompare, SingleAtPanelButScaleLoweredStillComparesPixels) {
  const auto one = rec(dg::way_e::one, 144.0, k_full_px / 4);  // 張數到面板，但算圖被降到四分之一
  const auto split = rec(dg::way_e::split, 100.0, k_full_px);
  EXPECT_EQ(dg::compare_records(one, split, false).way, dg::way_e::split);
}

TEST(VrDualAutoCompare, PixelsPerSecondNotFps) {
  // split 張數比較低，但每眼像素大很多 → 吞吐贏
  EXPECT_EQ(dg::compare_records(rec(dg::way_e::one, 144.0, k_full_px / 4), rec(dg::way_e::split, 100.0, k_full_px), false).way, dg::way_e::split);
  // split 張數比較高，但像素小很多 → 吞吐輸，用單卡
  EXPECT_EQ(dg::compare_records(rec(dg::way_e::one, 100.0, k_full_px), rec(dg::way_e::split, 144.0, k_full_px / 4), false).way, dg::way_e::one);
}

TEST(VrDualAutoCompare, GainThresholdsAndHysteresis) {
  const auto one = rec(dg::way_e::one, 100.0, k_full_px);
  const auto faster3 = rec(dg::way_e::split, 103.0, k_full_px);   // 快 3%
  const auto faster6 = rec(dg::way_e::split, 106.0, k_full_px);   // 快 6%
  const auto faster105 = rec(dg::way_e::split, 105.0, k_full_px); // 快 5%
  const auto faster1 = rec(dg::way_e::split, 101.0, k_full_px);   // 快 1%
  const auto slower = rec(dg::way_e::split, 90.0, k_full_px);

  EXPECT_EQ(dg::compare_records(one, faster6, false).way, dg::way_e::split);
  EXPECT_EQ(dg::compare_records(one, faster105, false).way, dg::way_e::one);  // 5% 整不算「超過 5%」
  EXPECT_EQ(dg::compare_records(one, faster3, false).way, dg::way_e::one);
  EXPECT_EQ(dg::compare_records(one, slower, false).way, dg::way_e::one);
  // 遲滯：已經是兩張卡時，快 3% 留著，快 1% 才換回來（不來回跳）
  EXPECT_EQ(dg::compare_records(one, faster3, true).way, dg::way_e::split);
  EXPECT_EQ(dg::compare_records(one, faster1, true).way, dg::way_e::one);
  EXPECT_EQ(dg::compare_records(one, slower, true).way, dg::way_e::one);
}

TEST(VrDualAutoCompare, LatencyGateBothKnownOnly) {
  const auto one = rec(dg::way_e::one, 100.0, k_full_px, 10.0);
  EXPECT_EQ(dg::compare_records(one, rec(dg::way_e::split, 110.0, k_full_px, 12.0), false).way, dg::way_e::one);  // 多 2 ms、只省 0.9 ms：不用
  EXPECT_EQ(dg::compare_records(one, rec(dg::way_e::split, 110.0, k_full_px, 11.0), false).way, dg::way_e::split);
  // 張數多很多時容許多一點：100 → 140 張每張省 2.9 ms
  EXPECT_EQ(dg::compare_records(one, rec(dg::way_e::offload, 140.0, k_full_px, 13.5), false).way, dg::way_e::split);
  EXPECT_EQ(dg::compare_records(one, rec(dg::way_e::offload, 140.0, k_full_px, 14.5), false).way, dg::way_e::one);
  // 任一邊未知就不看延遲
  EXPECT_EQ(dg::compare_records(rec(dg::way_e::one, 100.0, k_full_px, -1.0), rec(dg::way_e::split, 110.0, k_full_px, 30.0), false).way,
            dg::way_e::split);
  EXPECT_EQ(dg::compare_records(one, rec(dg::way_e::split, 110.0, k_full_px, -1.0), false).way, dg::way_e::split);
}

// ── 「自動」的選擇 ──────────────────────────────────────────────────────────

TEST(VrDualAutoRecords, OlderMethodIsIgnored) {
  dg::game_records_t g;
  auto old = rec(dg::way_e::offload, 108.0, k_full_px, 50.5);
  old.fp.method_rev = 0;  // 舊檔沒有這個欄位
  g.fold(old);
  EXPECT_FALSE(g.effective(dg::way_e::offload, fp()).has_value());
  g.fold(rec(dg::way_e::offload, 113.0, k_full_px, 31.5));
  const auto r = g.effective(dg::way_e::offload, fp());
  ASSERT_TRUE(r.has_value());
  EXPECT_DOUBLE_EQ(r->latency_p95_ms, 31.5);
}

TEST(VrDualAutoChoose, WhichTwoGpuWay) {
  using dg::way_e;
  const auto split = rec(way_e::split, 70.0, k_full_px);
  const auto offload = rec(way_e::offload, 107.0, k_full_px);
  EXPECT_EQ(dg::pick_two_gpu_way(true, false, std::nullopt, std::nullopt), way_e::split);
  EXPECT_EQ(dg::pick_two_gpu_way(false, false, std::nullopt, std::nullopt), way_e::offload);
  EXPECT_EQ(dg::pick_two_gpu_way(false, false, split, std::nullopt), way_e::offload);  // 只量過一種：照預設
  EXPECT_EQ(dg::pick_two_gpu_way(false, true, split, std::nullopt), way_e::split);  // 自動：用量過的那種
  EXPECT_EQ(dg::pick_two_gpu_way(true, false, split, offload), way_e::offload);
  EXPECT_EQ(dg::pick_two_gpu_way(false, false, split, offload), way_e::offload);
  EXPECT_EQ(dg::pick_two_gpu_way(false, false, rec(way_e::split, 120.0, k_full_px), offload), way_e::split);
  EXPECT_EQ(dg::pick_two_gpu_way(false, false, rec(way_e::split, 110.0, k_full_px), offload), way_e::offload);  // 不到 5%
}

TEST(VrDualAutoChoose, SuitablePairProbesOnceEachWay) {
  using dg::way_e;
  // 沒有任何紀錄：照現在用兩張卡
  EXPECT_TRUE(dg::auto_choose(true, std::nullopt, std::nullopt, false).dual);
  // 只有兩張卡那筆、沒到面板 Hz：下一場改用一張卡量一次
  const auto slow_split = rec(way_e::split, 80.0, k_full_px);
  EXPECT_FALSE(dg::auto_choose(true, std::nullopt, slow_split, false).dual);
  // 只有兩張卡那筆、到面板：用兩張卡
  const auto fast_split = rec(way_e::split, 144.0, k_full_px);
  EXPECT_TRUE(dg::auto_choose(true, std::nullopt, fast_split, false).dual);
  // 只有單卡那筆：下一場用兩張卡量一次
  EXPECT_TRUE(dg::auto_choose(true, rec(way_e::one, 70.0, k_full_px), std::nullopt, false).dual);
  // 兩筆都有：照比較（單卡到面板且沒降 → 單卡；兩張卡快很多 → 兩張卡）
  EXPECT_FALSE(dg::auto_choose(true, rec(way_e::one, 144.0, k_full_px), fast_split, false).dual);
  EXPECT_TRUE(dg::auto_choose(true, rec(way_e::one, 70.0, k_full_px / 2), fast_split, false).dual);
}

TEST(VrDualAutoChoose, AsymmetricPairNeverProbesWithoutOnRecord) {
  using dg::way_e;
  const auto one = rec(way_e::one, 100.0, k_full_px);
  const auto split_fast = rec(way_e::split, 180.0, k_full_px);  // 就算快很多…
  // …沒有「啟用」留下的紀錄就永遠是單卡（不可以自己拿使用者的場次去試）
  EXPECT_FALSE(dg::auto_choose(false, one, split_fast, false).dual);
  EXPECT_FALSE(dg::auto_choose(false, one, split_fast, true).dual);
  EXPECT_FALSE(dg::auto_choose(false, std::nullopt, split_fast, false).dual);
  EXPECT_FALSE(dg::auto_choose(false, std::nullopt, std::nullopt, false).dual);
  // 有「啟用」紀錄＋單卡紀錄、而且兩張卡贏 → 才用兩張卡
  const auto split_on = rec(way_e::split, 180.0, k_full_px, -1.0, true);
  EXPECT_TRUE(dg::auto_choose(false, one, split_on, false).dual);
  // 有「啟用」紀錄但沒贏 → 單卡
  const auto split_on_slow = rec(way_e::split, 90.0, k_full_px, -1.0, true);
  EXPECT_FALSE(dg::auto_choose(false, one, split_on_slow, false).dual);
  // 「啟用」紀錄有了，但單卡紀錄還沒有 → 單卡（下次啟用場次量到的單卡…實際上「啟用」不會量單卡，照舊單卡）
  EXPECT_FALSE(dg::auto_choose(false, std::nullopt, split_on, false).dual);
}

TEST(VrDualAutoRecord, FormatLinesCarryBothRecords) {
  const auto one = rec(dg::way_e::one, 100.0, k_full_px, 12.5);
  const auto split = rec(dg::way_e::split, 110.0, k_full_px);
  const std::string line = dg::format_auto_choice_line(488310, "split", "because", &one, &split);
  EXPECT_NE(line.find("[VIPLE-VR-DUAL-AUTO]"), std::string::npos);
  EXPECT_NE(line.find("choice=split"), std::string::npos);
  EXPECT_NE(line.find("one["), std::string::npos);
  EXPECT_NE(line.find("lat=12.50ms"), std::string::npos);
  EXPECT_NE(line.find("lat=?ms"), std::string::npos);
  const std::string end = dg::format_auto_session_line(488310, dg::way_e::one, &one, true, "");
  EXPECT_NE(end.find("saved=yes"), std::string::npos);
  const std::string end2 = dg::format_auto_session_line(488310, dg::way_e::one, nullptr, false, "only 40 s");
  EXPECT_NE(end2.find("saved=no"), std::string::npos);
  EXPECT_NE(end2.find("only 40 s"), std::string::npos);
}

// ── 接進 decide()／evaluate() 的「自動」路徑 ────────────────────────────────

namespace {
  dg::gpu_info_t auto_gpu(const char *name, uint32_t cores, uint32_t mhz) {
    dg::gpu_info_t g;
    g.name = name;
    g.vram_bytes = 8ull << 30;
    g.cores = cores;
    g.max_clock_mhz = mhz;
    g.pcie_max_gen = g.pcie_narrowest_gen = 4;
    g.pcie_max_width = g.pcie_narrowest_width = 8;
    g.hevc_encoder = dg::hevc_enc_e::yes;
    g.driver_version = "555.85";
    return g;
  }

  /// 一場協商的假環境：一強一弱（suitable=false）或同級卡（true），Linux 路徑（省掉 Windows runtime 查詢）
  struct auto_host_t {
    bool suitable = true;
    vr::compat::game_record_t record;
    int gpu_queries = 0;

    dg::negotiate_env_t env(dg::client_mode_e mode) {
      dg::negotiate_env_t e;
      e.base.client_dual = true;
      e.base.client_mode = mode;
      e.base.pcvr = true;
      e.base.steam_appid = 488310;
      e.base.auto_all_games = true;
      e.linux_host = true;
      record.buildid = "100";
      e.records = {&record, "100", "2.1.280", false};
      dg::fingerprint_t f;
      f.gpu0 = "GeForce RTX 5060 Ti";
      f.gpu1 = suitable ? "GeForce RTX 5060 Ti" : "GeForce GTX 1660 Ti";
      f.driver = "555.85";
      f.buildid = "100";
      f.panel_hz = 144;
      f.eye_w = 2160;
      f.eye_h = 2160;
      e.fp_context = f;
      e.has_fp_context = true;
      e.query_gpus = [this]() {
        ++gpu_queries;
        const auto strong = auto_gpu("GeForce RTX 5060 Ti", 4608, 3090);
        const auto weak = auto_gpu("GeForce GTX 1660 Ti", 1536, 2100);
        const auto &a = strong;
        const auto &b = suitable ? strong : weak;
        std::string why;
        return dg::evaluate_pair(true, &a, &b, dg::pair_ok(a, b, &why), why);
      };
      e.query_linux_game = []() { return vr::win_runtime::decision_t {true, "ok", 0}; };
      return e;
    }

    dg::decision_t run(dg::client_mode_e mode = dg::client_mode_e::automatic) {
      return dg::evaluate(env(mode), true).decision;
    }

    void fold(const dg::record_t &r) {
      record.dual_records.fold(r);
    }
  };

  dg::record_t auto_rec(dg::way_e way, double fps, uint64_t px, bool from_on, bool suitable) {
    dg::fingerprint_t f;
    f.gpu0 = "GeForce RTX 5060 Ti";
    f.gpu1 = suitable ? "GeForce RTX 5060 Ti" : "GeForce GTX 1660 Ti";
    f.driver = "555.85";
    f.buildid = "100";
    f.panel_hz = 144;
    f.eye_w = 2160;
    f.eye_h = 2160;
    return rec(way, fps, px, -1.0, from_on, 70.0, f);
  }
}  // namespace

TEST(VrDualAutoDecide, SuitableWithoutRecordsUsesTwoAsBefore) {
  auto_host_t h;
  EXPECT_TRUE(h.run().dual);
  EXPECT_EQ(h.run().code, 0);
}

TEST(VrDualAutoDecide, SuitableProbesSingleOnceThenCompares) {
  auto_host_t h;
  h.fold(auto_rec(dg::way_e::split, 80.0, k_full_px, false, true));
  EXPECT_FALSE(h.run().dual);  // 只有兩張卡那筆、沒到面板 Hz：下一場改用一張卡量一次
  EXPECT_GT(h.gpu_queries, 0);  // 量測選單卡不該讓「要不要查顯示卡」的探測失效
  h.fold(auto_rec(dg::way_e::one, 144.0, k_full_px, false, true));
  EXPECT_FALSE(h.run().dual);  // 單卡到面板且算圖沒被降 → 單卡

  auto_host_t h2;
  h2.fold(auto_rec(dg::way_e::split, 144.0, k_full_px, false, true));
  h2.fold(auto_rec(dg::way_e::one, 70.0, k_full_px / 2, false, true));
  EXPECT_TRUE(h2.run().dual);  // 兩張卡吞吐贏很多 → 兩張卡
}

TEST(VrDualAutoDecide, AsymmetricNeedsOnRecord) {
  auto_host_t h;
  h.suitable = false;
  h.fold(auto_rec(dg::way_e::one, 100.0, k_full_px, false, false));
  h.fold(auto_rec(dg::way_e::split, 160.0, k_full_px, false, false));  // 沒有 from_on：永遠單卡
  auto d = h.run();
  EXPECT_FALSE(d.dual);
  EXPECT_EQ((int) d.code, (int) VIPLE_VR_DUAL_UNAVAIL_PAIR);
  h.fold(auto_rec(dg::way_e::split, 160.0, k_full_px, true, false));  // 「啟用」留下的紀錄＋贏 → 兩張卡
  EXPECT_TRUE(h.run().dual);
}

TEST(VrDualAutoDecide, AsymmetricOnWindowsAsksTheRuntime) {
  auto_host_t h;
  h.suitable = false;
  int asked = 0;
  auto evaluate = [&](dg::client_mode_e mode) {
    auto e = h.env(mode);
    e.linux_host = false;
    e.query_linux_game = nullptr;
    e.query_runtime = [&](bool) {
      ++asked;
      return vr::win_runtime::decision_t {true, "ok", 0};
    };
    return dg::evaluate(e, true);
  };
  h.fold(auto_rec(dg::way_e::one, 75.0, k_full_px, false, false));
  EXPECT_FALSE(evaluate(dg::client_mode_e::automatic).decision.dual);  // 沒有紀錄會贏：不必讀遊戲資料夾
  EXPECT_EQ(asked, 0);
  auto r = evaluate(dg::client_mode_e::on);
  EXPECT_TRUE(r.decision.dual);
  EXPECT_EQ(r.two_way, dg::way_e::offload);  // 差太多的一對：弱卡只編右眼
  h.fold(auto_rec(dg::way_e::offload, 107.0, k_full_px, true, false));
  asked = 0;
  r = evaluate(dg::client_mode_e::automatic);
  EXPECT_EQ(asked, 1);
  EXPECT_TRUE(r.decision.dual);
  EXPECT_EQ(r.two_way, dg::way_e::offload);
}

TEST(VrDualAutoDecide, OnAndOffIgnoreRecords) {
  auto_host_t h;
  h.suitable = false;
  h.fold(auto_rec(dg::way_e::one, 144.0, k_full_px, false, false));
  h.fold(auto_rec(dg::way_e::split, 60.0, k_full_px, true, false));
  EXPECT_TRUE(h.run(dg::client_mode_e::on).dual);   // 「啟用」照用兩張卡（紀錄說它慢也一樣）
  EXPECT_FALSE(h.run(dg::client_mode_e::off).dual);  // 「關閉」照用一張卡
}

TEST(VrDualAutoDecide, HysteresisInDecide) {
  auto_host_t h;
  h.fold(auto_rec(dg::way_e::one, 100.0, k_full_px, false, true));
  h.fold(auto_rec(dg::way_e::split, 103.0, k_full_px, false, true));  // 快 3%
  EXPECT_FALSE(h.run().dual);                                          // 之前不是兩張卡 → 單卡
  h.record.dual_records.has_last_auto = true;
  h.record.dual_records.last_auto = dg::way_e::split;
  EXPECT_TRUE(h.run().dual);  // 已經選了兩張卡 → 留著（遲滯）
}

TEST(VrDualAutoDecide, FailureRecordBeatsAutoRecords) {
  auto_host_t h;
  h.fold(auto_rec(dg::way_e::one, 70.0, k_full_px / 2, false, true));
  h.fold(auto_rec(dg::way_e::split, 144.0, k_full_px, false, true));
  ASSERT_TRUE(h.run().dual);
  {
    auto e = h.env(dg::client_mode_e::automatic);
    vr::compat::game_record_t failed = h.record;
    vr::compat::note_failure(failed, vr::compat::step_e::dual, "100", "second GPU failed", "second_gpu", "2.1.280", 1);
    failed.dual_records = h.record.dual_records;  // adopt_build 清掉的還原：這裡要測的是失敗優先、不是清紀錄
    e.records = {&failed, "100", "2.1.280", false};
    EXPECT_FALSE(dg::evaluate(e, true).decision.dual);
  }
}

TEST(VrDualAutoDecide, FingerprintMismatchIsNoRecord) {
  auto_host_t h;
  auto r = auto_rec(dg::way_e::split, 80.0, k_full_px, false, true);
  r.fp.driver = "556.12";  // 驅動換版：當作沒有紀錄 → 照舊兩張卡
  h.fold(r);
  EXPECT_TRUE(h.run().dual);
}

