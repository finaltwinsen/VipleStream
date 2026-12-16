/**
 * @file tests/unit/test_vr_compat.cpp
 * @brief Test §VR-COMPAT 相容性階梯的純邏輯：src/vr/vr_compat.h（從哪一步開始、結果怎麼記、換 build）與
 *        src/vr/vr_compat_health.h（等 runtime 的失敗歸咎、接上之後的判斷、轉換層 log、介面掃描）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <string>

// local imports
#include <src/platform/linux/vr_gpu_probe.h>
#include <src/vr/vr_compat.h>
#include <src/vr/vr_compat_health.h>

namespace vc = vr::compat;

namespace {
  vc::avail_list_t avail(bool dual, bool runtime, bool steamvr) {
    vc::avail_list_t a;
    a[0] = {dual, dual ? "" : "dual not available"};
    a[1] = {runtime, runtime ? "" : "runtime not available"};
    a[2] = {steamvr, steamvr ? "" : "no SteamVR"};
    return a;
  }

  vc::avail_list_t windows_all() {
    return avail(true, true, true);
  }

  vc::avail_list_t linux_all() {
    return avail(true, true, false);
  }

  vc::game_record_t failed_on(const std::string &build, std::initializer_list<vc::step_e> steps) {
    vc::game_record_t r;
    r.buildid = build;
    for (const auto s : steps) {
      r.failed[s].reason = std::string(vc::step_name(s)) + " broke";
      r.failed[s].count = 1;
    }
    return r;
  }
}  // namespace

// ── 從哪一步開始 ──────────────────────────────────────────────────────────

TEST(VrCompatLadder, NoRecordPicksTheBestAvailableStep) {
  EXPECT_EQ(vc::choose(windows_all(), {}).step, vc::step_e::dual);
  EXPECT_EQ(vc::choose(linux_all(), {}).step, vc::step_e::dual);
  // Windows：一卡一眼不可用（單卡主機、不在清單）→ runtime；runtime 路徑也關著 → SteamVR
  EXPECT_EQ(vc::choose(avail(false, true, true), {}).step, vc::step_e::runtime);
  EXPECT_EQ(vc::choose(avail(false, false, true), {}).step, vc::step_e::steamvr);
  // Linux 單卡主機
  EXPECT_EQ(vc::choose(avail(false, true, false), {}).step, vc::step_e::runtime);
  const auto none = vc::choose(avail(false, false, false), {});
  EXPECT_FALSE(none.any);
}

TEST(VrCompatLadder, FailedStepIsSkippedOnTheSameBuild) {
  const auto r = failed_on("100", {vc::step_e::dual});
  const vc::ladder_ctx_t ctx {&r, "100", "2.0.528"};
  const auto c = vc::choose(windows_all(), ctx);
  EXPECT_EQ(c.step, vc::step_e::runtime);
  EXPECT_FALSE(c.floor_forced);
  EXPECT_FALSE(c.retry_new_build);
  EXPECT_NE(c.skipped.find("dual failed before on build 100"), std::string::npos) << c.skipped;
  EXPECT_EQ(vc::choose(linux_all(), ctx).step, vc::step_e::runtime);
}

TEST(VrCompatLadder, RuntimeFailureAlsoSkipsDual) {
  // 一卡一眼跑在同一套 runtime 上：單卡 runtime 失敗過，dual 也跳過，Windows 直接走 SteamVR
  const auto r = failed_on("100", {vc::step_e::runtime});
  const vc::ladder_ctx_t ctx {&r, "100", "v"};
  const auto c = vc::choose(windows_all(), ctx);
  EXPECT_EQ(c.step, vc::step_e::steamvr);
  EXPECT_NE(c.skipped.find("the runtime path it builds on failed"), std::string::npos) << c.skipped;
  std::string why;
  EXPECT_TRUE(vc::step_blocked(ctx, vc::step_e::dual, &why));
  EXPECT_FALSE(vc::step_blocked(ctx, vc::step_e::steamvr, &why));
}

TEST(VrCompatLadder, EveryStepFailedStillReturnsTheFloor) {
  const auto w = failed_on("100", {vc::step_e::dual, vc::step_e::runtime, vc::step_e::steamvr});
  const auto cw = vc::choose(windows_all(), {&w, "100", "v"});
  EXPECT_TRUE(cw.any);
  EXPECT_TRUE(cw.floor_forced);
  EXPECT_EQ(cw.step, vc::step_e::steamvr);
  // Linux：最底是 runtime（SteamVR 不可用）
  const auto l = failed_on("100", {vc::step_e::dual, vc::step_e::runtime});
  const auto cl = vc::choose(linux_all(), {&l, "100", "v"});
  EXPECT_TRUE(cl.floor_forced);
  EXPECT_EQ(cl.step, vc::step_e::runtime);
  // 只有一卡一眼可用又失敗過（理論上不會，但不能回「沒有」）
  const auto cd = vc::choose(avail(true, false, false), {&l, "100", "v"});
  EXPECT_TRUE(cd.any);
  EXPECT_EQ(cd.step, vc::step_e::dual);
}

TEST(VrCompatLadder, NewBuildRetriesTheBestStepOnce) {
  auto r = failed_on("100", {vc::step_e::dual, vc::step_e::runtime});
  // 遊戲更新成 101：再試最好的那一步
  const auto c = vc::choose(windows_all(), {&r, "101", "v"});
  EXPECT_EQ(c.step, vc::step_e::dual);
  EXPECT_TRUE(c.retry_new_build);
  // 這一次 dual 又失敗：寫回紀錄時舊 build 的結果清掉，只剩這一次的
  vc::note_failure(r, vc::step_e::dual, "101", "layer declined", "dual_degraded", "2.0.528", 50);
  EXPECT_EQ(r.buildid, "101");
  EXPECT_EQ(r.prev_buildid, "100");
  EXPECT_EQ(r.failed.size(), 1u);
  EXPECT_EQ(r.failed.at(vc::step_e::dual).count, 1u);
  // 下一場同一個 build：dual 跳過、runtime 再試（runtime 的舊失敗已經清掉）
  const auto c2 = vc::choose(windows_all(), {&r, "101", "v"});
  EXPECT_EQ(c2.step, vc::step_e::runtime);
  EXPECT_FALSE(c2.retry_new_build);
}

TEST(VrCompatLadder, UnknownBuildKeepsTheRecord) {
  const auto r = failed_on("100", {vc::step_e::dual});
  // 協商時還不知道現在的 build（快取沒有）：照紀錄原樣
  EXPECT_EQ(vc::choose(windows_all(), {&r, "", "v"}).step, vc::step_e::runtime);
  // 紀錄沒有 build（舊的一卡一眼失敗紀錄移轉來的）：照樣擋
  const auto m = failed_on("", {vc::step_e::dual});
  const auto c = vc::choose(linux_all(), {&m, "555", "v"});
  EXPECT_EQ(c.step, vc::step_e::runtime);
  EXPECT_FALSE(c.retry_new_build);
}

TEST(VrCompatLadder, ScanVerdictBlocksTheRuntimeStepsForThatBuildAndVersion) {
  vc::game_record_t r;
  r.buildid = "100";
  r.scan = {"100", "2.0.528", "unsupported", "IVRSystem_026 (shim has 022)", 1};
  const auto c = vc::choose(windows_all(), {&r, "100", "2.0.528"});
  EXPECT_EQ(c.step, vc::step_e::steamvr);
  // server 換版（轉換層跟著換）→ 不再擋
  EXPECT_EQ(vc::choose(windows_all(), {&r, "100", "2.0.529"}).step, vc::step_e::dual);
  // 遊戲換 build → 不再擋（再掃一次）
  EXPECT_EQ(vc::choose(windows_all(), {&r, "101", "2.0.528"}).step, vc::step_e::dual);
  // Linux 沒有 SteamVR：還是用最底的 runtime
  const auto cl = vc::choose(linux_all(), {&r, "100", "2.0.528"});
  EXPECT_EQ(cl.step, vc::step_e::runtime);
  EXPECT_TRUE(cl.floor_forced);
}

TEST(VrCompatLadder, PerfFailuresBlockedOnlyWhenPerfFallbackEnabled) {
  for (const char *chk : {"dual_slower", "dual_not_splitting"}) {
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::dual, "100", "perf", chk, "2.0.551", 10);
    // 預設停用 vr_compat_perf_fallback：先前記下的效能失敗不擋 dual
    vc::ladder_ctx_t ctx_off {&r, "100", "2.0.552", false};
    EXPECT_FALSE(vc::step_blocked(ctx_off, vc::step_e::dual, nullptr)) << chk;
    EXPECT_EQ(vc::choose(windows_all(), ctx_off).step, vc::step_e::dual) << chk;
    // 啟用後照舊擋 dual
    vc::ladder_ctx_t ctx_on {&r, "100", "2.0.552", true};
    EXPECT_TRUE(vc::step_blocked(ctx_on, vc::step_e::dual, nullptr)) << chk;
    EXPECT_EQ(vc::choose(windows_all(), ctx_on).step, vc::step_e::runtime) << chk;
  }
  // 安全性／正確性失敗即使停用 perf_fallback 仍照常擋住 dual
  for (const char *chk : {"dual_overheat", "dual_degraded", "second_gpu"}) {
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::dual, "100", "safety", chk, "2.0.552", 10);
    vc::ladder_ctx_t ctx_off {&r, "100", "2.0.552", false};
    EXPECT_TRUE(vc::step_blocked(ctx_off, vc::step_e::dual, nullptr)) << chk;
    EXPECT_EQ(vc::choose(windows_all(), ctx_off).step, vc::step_e::runtime) << chk;
  }
}

// ── 結果怎麼記 ────────────────────────────────────────────────────────────

// §DUAL-NVK：layer 不認得引擎（原生 Vulkan）的失敗只在記下它的那個 server 版本擋著
TEST(VrCompatLadder, UnsupportedEngineFailureRetriesOnANewServerVersion) {
  vc::game_record_t r;
  vc::note_failure(r, vc::step_e::dual, "100", "layer stopped splitting the eyes: unsupported feature (engine not supported: device #1 engine='Unity')",
                   "dual_degraded", "2.1.19", 10);
  vc::ladder_ctx_t ctx;
  ctx.record = &r;
  ctx.buildid = "100";
  ctx.server_version = "2.1.19";
  EXPECT_EQ(vc::choose(windows_all(), ctx).step, vc::step_e::runtime);  // 同一版：照擋
  ctx.server_version = "2.1.20";
  EXPECT_EQ(vc::choose(windows_all(), ctx).step, vc::step_e::dual);
  ctx.server_version.clear();  // 不知道現在的版本：照紀錄擋
  EXPECT_EQ(vc::choose(windows_all(), ctx).step, vc::step_e::runtime);

  // 別的原因（原生 Vulkan 分眼試過但接不上）不因為換版就重試
  ctx.server_version = "2.1.20";
  r.failed[vc::step_e::dual].reason = "layer stopped splitting the eyes: unsupported feature (native Vulkan: no capture trigger on the XR swapchain)";
  EXPECT_EQ(vc::choose(windows_all(), ctx).step, vc::step_e::runtime);
  // 別的檢查項目也不放行
  r.failed[vc::step_e::dual].reason = "engine not supported";
  r.failed[vc::step_e::dual].check = "dual_overheat";
  EXPECT_EQ(vc::choose(windows_all(), ctx).step, vc::step_e::runtime);
}

TEST(VrCompatRecord, OkClearsThatStepsFailureAndSetsLastOk) {
  vc::game_record_t r;
  vc::note_failure(r, vc::step_e::runtime, "100", "no frames", "no_first_frame", "v1", 10);
  vc::note_failure(r, vc::step_e::runtime, "100", "no frames again", "no_first_frame", "v1", 20);
  EXPECT_EQ(r.failed.at(vc::step_e::runtime).count, 2u);
  EXPECT_EQ(r.failed.at(vc::step_e::runtime).reason, "no frames again");
  EXPECT_EQ(r.failed.at(vc::step_e::runtime).time, 20);
  vc::note_ok(r, vc::step_e::runtime, "100", "v2", 30);
  EXPECT_TRUE(r.failed.empty());
  ASSERT_TRUE(r.last_ok.has_value());
  EXPECT_EQ(*r.last_ok, vc::step_e::runtime);
  EXPECT_EQ(r.last_ok_version, "v2");
  EXPECT_EQ(r.last_ok_time, 30);
  // 可用的那一步之後失敗了：last_ok 與時間、版號一併清掉
  vc::note_failure(r, vc::step_e::runtime, "100", "black", "black_frames", "v2", 40);
  EXPECT_FALSE(r.last_ok.has_value());
  EXPECT_TRUE(r.last_ok_version.empty());
  EXPECT_EQ(r.last_ok_time, 0);
  // 其他步驟失敗時保留既有的 last_ok 紀錄
  vc::note_ok(r, vc::step_e::steamvr, "100", "v2", 50);
  vc::note_failure(r, vc::step_e::dual, "100", "xid", "second_gpu", "v2", 60);
  ASSERT_TRUE(r.last_ok.has_value());
  EXPECT_EQ(*r.last_ok, vc::step_e::steamvr);
  EXPECT_EQ(r.last_ok_version, "v2");
  EXPECT_EQ(r.last_ok_time, 50);
}

TEST(VrCompatRecord, LowerStepDoesNotDowngradeLastOkUnlessHigherStepFailed) {
  vc::game_record_t r;
  vc::note_ok(r, vc::step_e::dual, "100", "v2", 10);
  // 較低階（steamvr / runtime）成功不得蓋掉已知可用的 dual
  vc::note_ok(r, vc::step_e::steamvr, "100", "v3", 20);
  ASSERT_TRUE(r.last_ok.has_value());
  EXPECT_EQ(*r.last_ok, vc::step_e::dual);
  EXPECT_EQ(r.last_ok_version, "v2");
  EXPECT_EQ(r.last_ok_time, 10);
  vc::note_ok(r, vc::step_e::runtime, "100", "v3", 25);
  EXPECT_EQ(*r.last_ok, vc::step_e::dual);

  // dual 失敗後（例如 DualDegraded）即可改由 runtime 成為 last_ok
  vc::note_failure(r, vc::step_e::dual, "100", "degraded", "dual_degraded", "v3", 30);
  EXPECT_FALSE(r.last_ok.has_value());
  vc::note_ok(r, vc::step_e::runtime, "100", "v3", 35);
  ASSERT_TRUE(r.last_ok.has_value());
  EXPECT_EQ(*r.last_ok, vc::step_e::runtime);
  EXPECT_EQ(r.last_ok_time, 35);
  EXPECT_EQ(r.failed.count(vc::step_e::dual), 1u);

  // 較高階成功可升級 last_ok（steamvr -> runtime -> dual）
  vc::game_record_t up;
  vc::note_ok(up, vc::step_e::steamvr, "200", "v1", 10);
  vc::note_ok(up, vc::step_e::runtime, "200", "v2", 20);
  EXPECT_EQ(*up.last_ok, vc::step_e::runtime);
  vc::note_ok(up, vc::step_e::dual, "200", "v2", 30);
  EXPECT_EQ(*up.last_ok, vc::step_e::dual);

  // runtime 失敗（例如 shim）也會清掉建在它之上的 last_ok=dual
  vc::note_failure(up, vc::step_e::runtime, "200", "shim gave up", "shim", "v2", 40);
  EXPECT_FALSE(up.last_ok.has_value());
  vc::note_ok(up, vc::step_e::steamvr, "200", "v2", 50);
  EXPECT_EQ(*up.last_ok, vc::step_e::steamvr);
}

TEST(VrCompatRecord, MigratedRecordAdoptsTheFirstBuildWithoutReset) {
  vc::game_record_t r;
  r.failed[vc::step_e::dual].reason = "legacy";
  EXPECT_FALSE(vc::adopt_build(r, "777"));
  EXPECT_EQ(r.buildid, "777");
  EXPECT_EQ(r.failed.count(vc::step_e::dual), 1u);
  vc::note_ok(r, vc::step_e::runtime, "777", "v", 1);
  EXPECT_EQ(r.failed.count(vc::step_e::dual), 1u);  // 移轉來的失敗留到遊戲更新或網頁清除
  EXPECT_TRUE(vc::adopt_build(r, "778"));
  EXPECT_TRUE(r.failed.empty());
  EXPECT_EQ(r.prev_buildid, "777");
  // 記結果時不知道 build：不動 build 號
  vc::note_failure(r, vc::step_e::dual, "", "x", "y", "v", 2);
  EXPECT_EQ(r.buildid, "778");
}

TEST(VrCompatRecord, StepNamesRoundTrip) {
  for (const auto s : {vc::step_e::dual, vc::step_e::runtime, vc::step_e::steamvr}) {
    const auto p = vc::parse_step(vc::step_name(s));
    ASSERT_TRUE(p.has_value());
    EXPECT_EQ(*p, s);
  }
  EXPECT_FALSE(vc::parse_step("Dual").has_value());
  EXPECT_TRUE(vc::is_floor(vc::step_e::runtime, true));
  EXPECT_FALSE(vc::is_floor(vc::step_e::runtime, false));
  EXPECT_TRUE(vc::is_floor(vc::step_e::steamvr, false));
}

TEST(VrCompatRecord, AcfBuildid) {
  const char *acf = "\"AppState\"\n{\n\t\"appid\"\t\t\"488310\"\n\t\"name\"\t\t\"Eleven Table Tennis\"\n\t\"buildid\"\t\t\"16754321\"\n\t\"StateFlags\"\t\t\"4\"\n}\n";
  EXPECT_EQ(vc::acf_buildid(acf), "16754321");
  EXPECT_EQ(vc::acf_buildid("\"AppState\"\n{\n\"buildid\" \"12a\"\n}\n"), "");
  EXPECT_EQ(vc::acf_buildid("\"AppState\"\n{\n\"appid\" \"1\"\n}\n"), "");
  EXPECT_EQ(vc::acf_buildid("garbage"), "");
}

// ── 等 runtime 的失敗歸咎 ─────────────────────────────────────────────────

TEST(VrCompatHealth, WaitFailureAttribution) {
  EXPECT_TRUE(vc::wait_failure_attributable(true, false, true));  // 遊戲起來了卻沒接上／接上前就結束
  EXPECT_FALSE(vc::wait_failure_attributable(false, false, true));  // 遊戲從沒出現（Steam 在主機等使用者）
  EXPECT_FALSE(vc::wait_failure_attributable(true, true, true));  // 開場前就開著
  EXPECT_FALSE(vc::wait_failure_attributable(true, false, false));  // 設定沒切到我們的 runtime
}

// ── 接上之後的判斷 ────────────────────────────────────────────────────────

TEST(VrCompatHealth, NoFirstFrameFailsOnlyAboveTheFloor) {
  vc::active_obs_t o;
  o.since_hello_ms = 119000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  o.since_hello_ms = 121000;
  auto v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "no_first_frame");
  EXPECT_TRUE(v.end_session);
  o.floor = true;
  v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::note);
  EXPECT_FALSE(v.end_session);
  // 遊戲已經結束：不判斷（那是收場）
  o.floor = false;
  o.game_alive = false;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
}

TEST(VrCompatHealth, HealthyAfterFramesFlowLongEnough) {
  vc::active_obs_t o;
  o.since_hello_ms = 30000;
  o.streamed_ms = 19000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  o.streamed_ms = 21000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
}

TEST(VrCompatHealth, BlackFramesNeedLumaAndALongWindow) {
  vc::active_obs_t o;
  o.since_hello_ms = 130000;
  o.streamed_ms = 125000;
  // 沒有亮度取樣：不判黑，照幀算可用
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  o.luma_available = true;
  o.luma_dark_ms = 119000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);  // 載入畫面常是黑的：還沒到上限（120 秒）、也不能算可用
  o.luma_dark_ms = 121000;
  auto v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "black_frames");
  o.luma_bright_seen = true;
  o.luma_dark_ms = -1;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  // 依 max 判斷黑畫面：limited range <= 32、full range <= 16
  EXPECT_TRUE(vc::luma_dark(16, false));
  EXPECT_TRUE(vc::luma_dark(32, false));
  EXPECT_FALSE(vc::luma_dark(33, false));
  EXPECT_TRUE(vc::luma_dark(0, true));
  EXPECT_TRUE(vc::luma_dark(16, true));
  EXPECT_FALSE(vc::luma_dark(17, true));
}

// 12-16 Tilt Brush：黑場景只有兩支手把（2160 高裡約 60 列），固定 8 列一直沒看到。換列之後 20 次內一定要看到
TEST(VrCompatHealth, LumaRowsSweepTheWholePicture) {
  for (const int height : {2160, 1440, 1832, 2161}) {
    for (int top = 0; top + 60 <= height; top += 7) {
      bool seen = false;
      for (uint32_t seq = 0; seq < 20 && !seen; ++seq) {
        for (int i = 0; i < 8; ++i) {
          const int row = vc::luma_row(i, 8, height, seq);
          ASSERT_GE(row, 0);
          ASSERT_LT(row, height);
          seen = seen || (row >= top && row < top + 60);
        }
      }
      EXPECT_TRUE(seen) << "height=" << height << " top=" << top;
    }
  }
  EXPECT_EQ(vc::luma_row(0, 0, 100, 1), 0);
  EXPECT_EQ(vc::luma_row(3, 8, 4, 9), 1);
}

TEST(VrCompatHealth, BlackFramesAccumulateOnlyWhenFpsHealthy) {
  vc::black_judge_t j;
  // Arizona 載入畫面（3–14 fps、全黑）持續 90 秒：fps 低於 15 不累計全黑時間
  EXPECT_EQ(vc::judge_black_step(j, {1000, true, false, -1.0}), 0);
  for (int64_t t = 2000; t <= 90000; t += 1000) {
    const double slow_fps = (t % 2000 == 0) ? 3.0 : 14.9;
    EXPECT_EQ(vc::judge_black_step(j, {t, true, false, slow_fps}), 0);
  }
  // 幀停住（0 fps）也不累計
  EXPECT_EQ(vc::judge_black_step(j, {95000, true, false, 0.0}), 0);

  // 幀率 >= 15 fps 且持續全黑時才累計，滿 120 秒才達 black_ms
  for (int64_t t = 96000; t <= 214000; t += 1000) {
    const int64_t dark = vc::judge_black_step(j, {t, true, false, 24.0});
    EXPECT_LT(dark, 120000);
  }
  EXPECT_EQ(vc::judge_black_step(j, {215000, true, false, 24.0}), 120000);

  // 一旦看過不黑的幀，重置為 -1
  EXPECT_EQ(vc::judge_black_step(j, {216000, true, true, 60.0}), -1);
}

// 12-16 改規格（原測試名 FramesStalledTriggersOnSingleAndDualEvenOnFloor，斷言是「一律 10 秒、最底一階也收場」）：
// 遊戲載入時自己不交幀會被 10 秒門檻誤收（All-In-One Sports VR、GRIP、Arizona Sunshine），門檻改成依情況分三種
TEST(VrCompatHealth, FramesStalledUsesLoadingGraceUnlessCaptureSideFault) {
  // 還沒收到任何幀時不判 frames_stalled（交給 no_first_frame）
  {
    vc::active_obs_t o;
    o.since_hello_ms = 20000;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
    EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  }
  // 最底一階（單卡）、不知道遊戲有沒有在交幀：10 秒、38 秒（Arizona 的正常載入）都不判；滿 120 秒記一筆但不收場
  {
    vc::active_obs_t o;
    o.since_hello_ms = 200000;
    o.streamed_ms = 30000;
    o.floor = true;
    o.any_frame_age_ms = 10000;
    EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);  // 停幀中也不記 healthy
    EXPECT_TRUE(vc::frames_paused(o));
    o.any_frame_age_ms = 37900;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = 119999;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = 120000;
    const auto v = vc::judge_frames_stalled(o);
    EXPECT_EQ(v.kind, vc::verdict_e::note);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_FALSE(v.end_session);
    EXPECT_FALSE(v.dual_only);
    // 遊戲行程已經不在：不判（那是收場）
    o.game_alive = false;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
  }
  // 最底一階、遊戲確定沒在交幀（戳記 15 秒沒前進）：一樣等到 120 秒
  {
    vc::active_obs_t o;
    o.streamed_ms = 30000;
    o.floor = true;
    o.any_frame_age_ms = 15000;
    o.submit_age_ms = 15000;
    o.submit_run_ms = 0;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
  }
  // 最底一階、遊戲整段都在交幀而擷取沒有幀：擷取真的壞了，照舊 10 秒收場
  {
    vc::active_obs_t o;
    o.streamed_ms = 30000;
    o.floor = true;
    o.submit_age_ms = 800;
    o.submit_run_ms = 12000;
    o.any_frame_age_ms = 9999;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = 10000;
    const auto v = vc::judge_frames_stalled(o);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_TRUE(v.end_session);
    EXPECT_FALSE(v.dual_only);
    EXPECT_NE(v.reason.find("while the game kept submitting"), std::string::npos) << v.reason;
    // 載入剛結束的那一瞬間（戳記先到、擷取幀還沒到）：戳記才剛開始前進，不算「整段都在交幀」
    o.submit_age_ms = 0;
    o.submit_run_ms = 0;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
    // 戳記停了（最近 3 秒沒有前進）：遊戲沒在交幀
    o.submit_age_ms = 3001;
    o.submit_run_ms = 0;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
  }
  // 一卡一眼、兩眼一起停：10 秒不判（AIO 冷啟動 11.6 秒、GRIP 8.2 秒的載入），滿 30 秒退單卡（dual_only=true）
  {
    vc::active_obs_t o;
    o.since_hello_ms = 60000;
    o.streamed_ms = 20000;
    o.dual_layer = true;
    o.any_frame_age_ms = 11600;
    o.eye0_frame_age_ms = 11600;
    o.eye1_frame_age_ms = 11600;
    EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = o.eye0_frame_age_ms = o.eye1_frame_age_ms = 29999;
    EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = o.eye0_frame_age_ms = o.eye1_frame_age_ms = 30000;
    const auto v = vc::evaluate_active(o);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_TRUE(v.end_session);
    EXPECT_TRUE(v.dual_only);
    EXPECT_NE(v.reason.find("both eyes"), std::string::npos);
  }
  // 一卡一眼、兩眼一起停但遊戲整段都在交幀（Premium Bowling 那種兩眼接上後就停）：10 秒退單卡
  {
    vc::active_obs_t o;
    o.streamed_ms = 0;
    o.dual_layer = true;
    o.any_frame_age_ms = 10000;
    o.eye0_frame_age_ms = 10000;
    o.eye1_frame_age_ms = 10000;
    o.submit_age_ms = 500;
    o.submit_run_ms = 10500;
    const auto v = vc::evaluate_active(o);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_TRUE(v.end_session);
    EXPECT_TRUE(v.dual_only);
    EXPECT_NE(v.reason.find("both eyes"), std::string::npos);
  }
  // 一卡一眼僅左眼停住、右眼還在送：不是遊戲在載入，照舊 10 秒抓到（不必知道遊戲有沒有交幀）
  {
    vc::active_obs_t o;
    o.since_hello_ms = 40000;
    o.streamed_ms = 35000;
    o.dual_layer = true;
    o.any_frame_age_ms = 100;
    o.eye0_frame_age_ms = 10500;
    o.eye1_frame_age_ms = 100;
    const auto v = vc::judge_frames_stalled(o);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_TRUE(v.dual_only);
    EXPECT_NE(v.reason.find("left eye"), std::string::npos);
    const auto view = vc::frames_stall_view(o);
    EXPECT_TRUE(view.capture_side);
    EXPECT_EQ(view.limit_ms, 10000);
  }
  // 中間那一階（Windows 的單卡 runtime：不是一卡一眼、也不是最底）：維持原本的 10 秒收場
  {
    vc::active_obs_t o;
    o.since_hello_ms = 15000;
    o.streamed_ms = 0;
    o.any_frame_age_ms = 9999;
    EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
    o.any_frame_age_ms = 10000;
    const auto v = vc::evaluate_active(o);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "frames_stalled");
    EXPECT_TRUE(v.end_session);
    EXPECT_FALSE(v.dual_only);
  }
  // 遊戲已結束時不誤判
  {
    vc::active_obs_t o;
    o.game_alive = false;
    o.streamed_ms = 5000;
    o.any_frame_age_ms = 15000;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, vc::verdict_e::pending);
  }
}

// 12-17：頭盔斷線後 server 不收幀、遊戲照樣交幀，10 秒後被當成擷取壞掉、關掉遊戲
TEST(VrCompatHealth, NoStallVerdictWhileNobodyIsStreaming) {
  vc::watch_track_t t;
  EXPECT_EQ(vc::watch_step(t, 1000, true), 0);
  EXPECT_EQ(vc::watch_step(t, 61000, true), 60000);
  EXPECT_EQ(vc::watch_step(t, 62000, false), -1);
  EXPECT_EQ(vc::watched_age(10000, -1), -1);

  vc::active_obs_t o;
  o.dual_layer = true;
  o.streamed_ms = 60000;
  o.submit_age_ms = 100;
  o.submit_run_ms = 90000;
  // 斷線 35 秒後接回來：停幀時間從接回來算，剛接上不判；接上之後真的 10 秒沒幀才判
  for (const auto &[now, want] : {std::pair {97000, vc::verdict_e::pending}, std::pair {106000, vc::verdict_e::pending}, std::pair {107000, vc::verdict_e::failed}}) {
    const int64_t w = vc::watch_step(t, now, true);
    const int64_t age = vc::watched_age(now - 62000, w);
    o.any_frame_age_ms = o.eye0_frame_age_ms = o.eye1_frame_age_ms = age;
    EXPECT_EQ(vc::judge_frames_stalled(o).kind, want) << now;
  }
  EXPECT_EQ(vc::watched_age(-1, 5000), -1);  // 還沒有幀
}

TEST(VrCompatHealth, StallViewPicksTheLimitForTheStep) {
  vc::active_obs_t o;
  o.any_frame_age_ms = 12000;
  // 最底一階
  o.floor = true;
  EXPECT_EQ(vc::frames_stall_view(o).limit_ms, 120000);
  EXPECT_FALSE(vc::frames_stall_view(o).capture_side);
  EXPECT_EQ(vc::frames_stall_view(o).paused_ms, 12000);
  // 一卡一眼
  o.floor = false;
  o.dual_layer = true;
  o.eye0_frame_age_ms = 12500;
  o.eye1_frame_age_ms = 12000;
  EXPECT_EQ(vc::frames_stall_view(o).limit_ms, 30000);
  EXPECT_EQ(vc::frames_stall_view(o).paused_ms, 12500);
  // 遊戲整段都在交幀 → 擷取端的問題，短門檻
  o.submit_age_ms = 1000;
  o.submit_run_ms = 11000;
  const auto v = vc::frames_stall_view(o);
  EXPECT_TRUE(v.submitting);
  EXPECT_TRUE(v.capture_side);
  EXPECT_EQ(v.limit_ms, 10000);
  EXPECT_TRUE(v.eye0);
  EXPECT_TRUE(v.eye1);
  // 幀沒有停：不算暫停
  vc::active_obs_t ok;
  ok.any_frame_age_ms = 40;
  EXPECT_FALSE(vc::frames_paused(ok));
  EXPECT_FALSE(vc::frames_paused(vc::active_obs_t {}));
}

TEST(VrCompatHealth, SubmitTrackFollowsTheRuntimeStamp) {
  vc::submit_track_t t;
  // 沒有戳記（0）：不知道
  auto o = vc::submit_step(t, 1000, 0);
  EXPECT_EQ(o.age_ms, -1);
  EXPECT_EQ(o.run_ms, -1);
  // 第一次讀到的值只當基準（可能是上一次嘗試留下的）
  o = vc::submit_step(t, 2000, 500);
  EXPECT_EQ(o.age_ms, -1);
  o = vc::submit_step(t, 3000, 500);
  EXPECT_EQ(o.age_ms, -1);
  // 值變了＝交幀；每秒都在變＝連續前進
  o = vc::submit_step(t, 4000, 590);
  EXPECT_EQ(o.age_ms, 0);
  EXPECT_EQ(o.run_ms, 0);
  for (int i = 1; i <= 12; ++i) {
    o = vc::submit_step(t, 4000 + i * 1000, 590 + (uint64_t) i * 90);
  }
  EXPECT_EQ(o.age_ms, 0);
  EXPECT_EQ(o.run_ms, 12000);
  // 讀到一半（0）那一次略過，不算中斷
  o = vc::submit_step(t, 17000, 0);
  EXPECT_EQ(o.age_ms, 1000);
  EXPECT_EQ(o.run_ms, 12000);
  // 遊戲停止交幀（載入）：超過 3 秒就不算「還在交幀」
  o = vc::submit_step(t, 20000, 590 + 12 * 90);
  EXPECT_EQ(o.age_ms, 4000);
  EXPECT_EQ(o.run_ms, 0);
  // 載入結束：重新起算連續前進的長度
  o = vc::submit_step(t, 60000, 5000);
  EXPECT_EQ(o.age_ms, 0);
  EXPECT_EQ(o.run_ms, 0);
  o = vc::submit_step(t, 61000, 5090);
  EXPECT_EQ(o.run_ms, 1000);
}

// ── 等 runtime 的上限（§VR-WAIT-BUDGET）──────────────────────────────────

TEST(VrCompatWait, BudgetCountsFromTheGameMainProcess) {
  using e = vc::wait_expiry_e;
  // 遊戲本體還沒出現：照舊從送出起算 90 秒
  EXPECT_EQ(vc::wait_runtime_expiry(89999, -1), e::none);
  EXPECT_EQ(vc::wait_runtime_expiry(90000, -1), e::after_game);
  // 12-16 Hellsweeper：本體 36 秒才出現，送出後 90.1 秒時遊戲才初始化 54 秒 → 還不算逾時
  EXPECT_EQ(vc::wait_runtime_expiry(90100, 54100), e::none);
  // 本體出現後滿 90 秒
  EXPECT_EQ(vc::wait_runtime_expiry(125999, 89999), e::none);
  EXPECT_EQ(vc::wait_runtime_expiry(126000, 90000), e::after_game);
  // 總上限 180 秒：本體很晚才出現也會收場
  EXPECT_EQ(vc::wait_runtime_expiry(179999, 60000), e::none);
  EXPECT_EQ(vc::wait_runtime_expiry(180000, 60000), e::total);
  // 送出時刻被延後（Steam 在處理著色器、HOLD 接回）、本體更早就在：照延後的時刻算
  EXPECT_EQ(vc::wait_runtime_expiry(5000, 400000), e::none);
  EXPECT_EQ(vc::wait_runtime_expiry(90000, 400000), e::after_game);
  EXPECT_STREQ(vc::wait_expiry_name(e::total), "total");
  EXPECT_STREQ(vc::wait_expiry_name(e::after_game), "after-game");
}

TEST(VrCompatWait, LaunchHelperCommsAreNotTheGame) {
  // 12-16 CachyOS 各場送出後 1～3 秒掃到的（都不是遊戲本體）
  for (const char *comm : {"reaper", "pressure-vessel", "x86_64-linux-gn", "i386-linux-gnu-", "_v2-entry-point", "steam-launch-wr"}) {
    EXPECT_TRUE(vc::launch_helper_comm(comm)) << comm;
  }
  // Proton／wine 的輔助行程（comm 最多 15 字元，長名字被截斷）
  for (const char *comm : {"python3", "proton", "wineserver", "wine64-preloade", "winedevice.exe", "explorer.exe", "services.exe", "steam.exe",
                           "iscriptevaluato", "srt-bwrap", "pv-adverb", "explorer.exe\n", ""}) {
    EXPECT_TRUE(vc::launch_helper_comm(comm)) << comm;
  }
  // 遊戲本體
  for (const char *comm : {"HellsweeperVR.e", "ArizonaSunshine", "HITMAN3.exe", "Bowling.exe", "GRIP-Win64-Ship", "ElevenTableTenn\n"}) {
    EXPECT_FALSE(vc::launch_helper_comm(comm)) << comm;
  }
}

TEST(VrCompatWait, SlowStartWithTheGameAliveIsNotRecordedAtTheFloor) {
  // Linux：hello_timeout 記在 runtime（最底）。逾時時遊戲還活著＝可能只是慢，不記
  EXPECT_FALSE(vc::hello_timeout_recordable(true, vc::is_floor(vc::step_e::runtime, true)));
  // 遊戲已經不在了：照記
  EXPECT_TRUE(vc::hello_timeout_recordable(false, vc::is_floor(vc::step_e::runtime, true)));
  // Windows：runtime 底下還有 SteamVR，記了下一場才會改走那條路
  EXPECT_TRUE(vc::hello_timeout_recordable(true, vc::is_floor(vc::step_e::runtime, false)));
  EXPECT_TRUE(vc::hello_timeout_recordable(false, vc::is_floor(vc::step_e::runtime, false)));
}

TEST(VrCompatSplit, EffectiveSplitTakesTheLargerShare) {
  // 12-16 GRIP（UE4 兩眼並排）：split=0% one-GPU=73.9%
  EXPECT_EQ(vc::effective_split_permille(0, 739), 739u);
  // multiview（每個 draw 兩張卡都送、各畫一眼）：split 高、one-GPU 低
  EXPECT_EQ(vc::effective_split_permille(950, 20), 950u);
  // Premium Bowling：兩個都很低
  EXPECT_EQ(vc::effective_split_permille(20, 10), 20u);
  EXPECT_EQ(vc::effective_split_permille(0, 0), 0u);
  EXPECT_EQ(vc::effective_split_permille(1200, 5000), 1000u);  // 夾在 1000
  // judge_split 的結果與看有效比例一致：並排遊戲不算沒分眼
  vc::split_judge_t j;
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(vc::judge_split(j, {20000 + i * 5000, 0, 739, 3298}), vc::split_verdict_e::splitting);
  }
  EXPECT_TRUE(j.good_seen);
}

TEST(VrCompatHealth, FloorStepRespectsBlackFrameRule) {
  // SteamVR 是 Windows 最底一步：全黑 20+ 秒不能記 works，滿 120 秒記 black_frames 但不收場；之後變亮才記可用
  vc::active_obs_t o;
  o.since_hello_ms = 25000;
  o.streamed_ms = 25000;
  o.luma_available = true;
  o.luma_bright_seen = false;
  o.luma_dark_ms = 25000;
  o.floor = true;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);

  o.since_hello_ms = 125000;
  o.streamed_ms = 125000;
  o.luma_dark_ms = 125000;
  auto v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::note);
  EXPECT_EQ(v.check, "black_frames");
  EXPECT_FALSE(v.end_session);

  o.luma_bright_seen = true;
  o.luma_dark_ms = -1;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
}

TEST(VrCompatHealth, SampleBgraLumaMeanMaxAndThreshold) {
  // 32 像素寬 × 2 列（每列每 4 個像素取一點＝8 點，共 16 點）
  constexpr int kW = 32;
  constexpr int kH = 2;
  std::vector<uint8_t> buf(kW * kH * 4u, 0);
  // 全黑：limited range Y=16、full range Y=0
  const auto blk_lim = vc::sample_bgra_luma(buf.data(), kW * 4u, kW, kH, false);
  EXPECT_EQ(blk_lim.mean, 16);
  EXPECT_EQ(blk_lim.max, 16);
  EXPECT_TRUE(vc::luma_dark(blk_lim.max, false));
  const auto blk_full = vc::sample_bgra_luma(buf.data(), kW * 4u, kW, kH, true);
  EXPECT_EQ(blk_full.mean, 0);
  EXPECT_EQ(blk_full.max, 0);
  EXPECT_TRUE(vc::luma_dark(blk_full.max, true));

  // 模擬偏暗但有效的場景（如 Toy Trains 開場：mean <= 24 但最亮取樣點 > 32）：不應誤判為黑畫面
  std::vector<uint8_t> dark_scene(128 * 2 * 4u, 0);
  dark_scene[0] = 40;
  dark_scene[1] = 40;
  dark_scene[2] = 40;
  dark_scene[3] = 255;
  const auto dark_s = vc::sample_bgra_luma(dark_scene.data(), 128 * 4u, 128, 2, false);
  EXPECT_LE(dark_s.mean, 24);
  EXPECT_GT(dark_s.max, 32);
  EXPECT_FALSE(vc::luma_dark(dark_s.max, false));

  // 黑底上只有 1 個取樣點是亮白：max=235，不算全黑
  buf[0] = 255;
  buf[1] = 255;
  buf[2] = 255;
  buf[3] = 255;
  const auto ctrl = vc::sample_bgra_luma(buf.data(), kW * 4u, kW, kH, false);
  EXPECT_GT(ctrl.mean, 16);
  EXPECT_EQ(ctrl.max, 235);
  EXPECT_FALSE(vc::luma_dark(ctrl.max, false));

  // 整張灰色畫面（BGR = 80,80,80）：不黑
  std::fill(buf.begin(), buf.end(), static_cast<uint8_t>(80));
  const auto gray = vc::sample_bgra_luma(buf.data(), kW * 4u, kW, kH, false);
  EXPECT_FALSE(vc::luma_dark(gray.max, false));

  // 無效輸入回 {-1, -1}
  EXPECT_EQ(vc::sample_bgra_luma(nullptr, kW * 4u, kW, kH).mean, -1);
  EXPECT_EQ(vc::sample_bgra_luma(buf.data(), kW * 4u, 8, kH).mean, -1);
  EXPECT_EQ(vc::sample_bgra_luma(buf.data(), kW * 4u, kW, 0).mean, -1);
  EXPECT_EQ(vc::sample_bgra_luma(buf.data(), 16, kW, kH).mean, -1);
}

TEST(VrCompatHealth, DualStepRequiresNonBlackFramesAndStopsOnDegradedOrOverheat) {
  vc::active_obs_t o;
  o.since_hello_ms = 35000;
  o.streamed_ms = 30000;
  o.dual_layer = true;
  o.eye1_streamed_ms = 30000;
  o.split_reports = 3;
  o.split_good = true;
  // 全黑串流（Tilt Brush 等）不得判 dual healthy，滿 120 秒記 black_frames
  o.luma_available = true;
  o.luma_bright_seen = false;
  o.luma_dark_ms = 60000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  o.luma_dark_ms = 120000;
  auto v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "black_frames");

  // 畫面正常但 DualDegraded 發生過：絕不判 dual healthy
  o.luma_bright_seen = true;
  o.luma_dark_ms = -1;
  o.dual_degraded = true;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);

  // 未降級時回報 dual_overheat_reason → dual_overheat（同次啟動退單卡）
  o.dual_degraded = false;
  o.dual_overheat_reason.clear();
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  o.dual_overheat_reason = "the second GPU overheated: temp=90 C >= trigger 90 C for 10 s";
  v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "dual_overheat");
  EXPECT_TRUE(v.end_session);
  EXPECT_TRUE(v.dual_only);

  // 已降級或單卡時不檢查 dual_overheat
  o.dual_degraded = true;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  o.dual_degraded = false;
  o.dual_layer = false;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
}

TEST(VrCompatOverheat, Follows1660TiLimitsAndIgnoresNormalRegulation) {
  vc::gpu_thermal_limits_t tl;
  tl.target_c = 83;
  tl.max_op_c = 90;
  tl.slowdown_c = 92;
  EXPECT_EQ(vc::dual_overheat_trigger_c(tl), 90);
  EXPECT_EQ(vc::format_thermal_limits(tl), "target=83 max_op=90 slowdown=92 -> trigger 90 C");

  // 83–89 °C 連續 30 秒屬正常 Boost 調控範圍，不得觸發過熱
  vc::overheat_judge_t j;
  for (int64_t t = 0; t <= 30000; t += 1000) {
    const auto v = vc::judge_overheat(j, {t, t % 2000 == 0 ? 85 : 89, std::nullopt}, tl);
    EXPECT_EQ(v.kind, vc::verdict_e::pending);
  }

  // 達 90 °C 連續滿 10 秒才觸發
  for (int64_t t = 31000; t <= 40000; t += 1000) {
    const auto v = vc::judge_overheat(j, {t, 90, std::nullopt}, tl);
    EXPECT_EQ(v.kind, vc::verdict_e::pending);
  }
  const auto v = vc::judge_overheat(j, {41000, 91, std::nullopt}, tl);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "dual_overheat");
  EXPECT_TRUE(v.end_session);
  EXPECT_TRUE(v.dual_only);
  EXPECT_NE(v.reason.find("91 C"), std::string::npos);
  EXPECT_NE(v.reason.find("trigger 90 C"), std::string::npos);
}

TEST(VrCompatOverheat, MissingThresholdsFallbackAndClamp) {
  vc::gpu_thermal_limits_t only_slowdown;
  only_slowdown.target_c = 83;
  only_slowdown.slowdown_c = 92;
  EXPECT_EQ(vc::dual_overheat_trigger_c(only_slowdown), 90);
  EXPECT_EQ(vc::format_thermal_limits(only_slowdown), "target=83 max_op=? slowdown=92 -> trigger 90 C");

  vc::gpu_thermal_limits_t none;
  EXPECT_EQ(vc::dual_overheat_trigger_c(none), 90);
  EXPECT_EQ(vc::format_thermal_limits(none), "target=? max_op=? slowdown=? -> trigger 90 C");

  vc::gpu_thermal_limits_t low;
  low.max_op_c = 75;
  EXPECT_EQ(vc::dual_overheat_trigger_c(low), 80);
  low.max_op_c.reset();
  low.slowdown_c = 80;
  EXPECT_EQ(vc::dual_overheat_trigger_c(low), 80);

  vc::gpu_thermal_limits_t high;
  high.max_op_c = 100;
  EXPECT_EQ(vc::dual_overheat_trigger_c(high), 95);
  high.max_op_c.reset();
  high.slowdown_c = 99;
  EXPECT_EQ(vc::dual_overheat_trigger_c(high), 95);
}

TEST(VrCompatOverheat, RequiresTenSecondsSustainedAndResetsOnDrop) {
  vc::gpu_thermal_limits_t tl;
  tl.max_op_c = 90;
  vc::overheat_judge_t j;

  // 90 °C 維持 9 秒（1000..10000 ms）不夠久
  for (int64_t t = 1000; t <= 10000; t += 1000) {
    EXPECT_EQ(vc::judge_overheat(j, {t, 90, std::nullopt}, tl).kind, vc::verdict_e::pending);
  }
  // 掉回 89 °C：計時歸零
  EXPECT_EQ(vc::judge_overheat(j, {11000, 89, std::nullopt}, tl).kind, vc::verdict_e::pending);
  // 再從 90 °C 開始：9 秒仍不夠，滿 10 秒才過熱
  for (int64_t t = 12000; t <= 21000; t += 1000) {
    EXPECT_EQ(vc::judge_overheat(j, {t, 90, std::nullopt}, tl).kind, vc::verdict_e::pending);
  }
  const auto v = vc::judge_overheat(j, {22000, 90, std::nullopt}, tl);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "dual_overheat");
}

TEST(VrCompatOverheat, IgnoresSwThermalSlowdownAndTriggersOnHwSlowdown) {
  vc::gpu_thermal_limits_t tl;
  tl.target_c = 83;
  tl.max_op_c = 90;
  tl.slowdown_c = 92;
  vc::overheat_judge_t j;

  // 僅 SW thermal slowdown（於 target 附近調控），連續 30 秒也不算過熱
  for (int64_t t = 0; t <= 30000; t += 1000) {
    const auto v = vc::judge_overheat(j, {t, 86, vc::kNvmlThrottleSwThermalSlowdown}, tl);
    EXPECT_EQ(v.kind, vc::verdict_e::pending);
  }

  // HW thermal slowdown 少於 10 秒不觸發，中斷後歸零
  for (int64_t t = 31000; t <= 40000; t += 1000) {
    EXPECT_EQ(vc::judge_overheat(j, {t, 87, vc::kNvmlThrottleHwThermalSlowdown}, tl).kind, vc::verdict_e::pending);
  }
  EXPECT_EQ(vc::judge_overheat(j, {41000, 86, vc::kNvmlThrottleSwThermalSlowdown}, tl).kind, vc::verdict_e::pending);

  // HW slowdown 連續 >= 10 秒（即使溫度仍低於 90 °C）獨立觸發
  for (int64_t t = 42000; t <= 51000; t += 1000) {
    EXPECT_EQ(vc::judge_overheat(j, {t, 87, vc::kNvmlThrottleHwSlowdown}, tl).kind, vc::verdict_e::pending);
  }
  const auto v = vc::judge_overheat(j, {52000, 87, vc::kNvmlThrottleHwSlowdown | vc::kNvmlThrottleHwThermalSlowdown}, tl);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "dual_overheat");
  EXPECT_TRUE(v.end_session);
  EXPECT_TRUE(v.dual_only);
  EXPECT_NE(v.reason.find("HW_THERMAL_SLOWDOWN|HW_SLOWDOWN"), std::string::npos);
  EXPECT_NE(v.reason.find("temp=87 C"), std::string::npos);
}

TEST(VrCompatHealth, DualNeedsTheSecondGpuToStream) {
  vc::active_obs_t o;
  o.since_hello_ms = 40000;
  o.streamed_ms = 25000;
  o.dual_layer = true;
  // 第二張卡那一眼還沒有幀、整體才 25 秒：等
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);
  o.streamed_ms = 31000;
  auto v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::note);
  EXPECT_EQ(v.check, "dual_not_split");
  EXPECT_TRUE(v.dual_only);
  EXPECT_FALSE(v.end_session);
  o.eye1_streamed_ms = 21000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  o.gpu_failure = "Xid 79 on GPU 1";
  v = vc::evaluate_active(o);
  EXPECT_EQ(v.kind, vc::verdict_e::failed);
  EXPECT_EQ(v.check, "second_gpu");
  EXPECT_TRUE(v.dual_only);
  EXPECT_TRUE(v.end_session);
}

// ── 一卡一眼有沒有真的分眼（layer 的 SplitStats）─────────────────────────

namespace {
  vc::split_sample_t sample(int64_t t_ms, uint32_t split_pm, uint32_t one_gpu_pm, uint32_t draws = 1200) {
    vc::split_sample_t s;
    s.since_active_ms = t_ms;
    s.split_permille = split_pm;
    s.one_gpu_permille = one_gpu_pm;
    s.draws_per_frame = draws;
    return s;
  }
}  // namespace

TEST(VrCompatSplit, EttNotClassifyingTheEyesFallsBackAfterWarmup) {
  // 12-09 host：左眼=0 右眼=0、每個 draw 兩張卡都送（只送一張卡的 draw＝0）
  vc::split_judge_t j;
  EXPECT_EQ(vc::judge_split(j, sample(5000, 0, 0)), vc::split_verdict_e::ignored);  // 暖機中
  EXPECT_EQ(vc::judge_split(j, sample(10000, 0, 0)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(j, sample(15000, 0, 0)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(j, sample(20000, 0, 0)), vc::split_verdict_e::not_splitting);
  EXPECT_FALSE(j.good_seen);
}

TEST(VrCompatSplit, SplittingResetsAndMultiviewCounts) {
  vc::split_judge_t j;
  EXPECT_EQ(vc::judge_split(j, sample(10000, 0, 0)), vc::split_verdict_e::suspect);
  // 有分眼的視窗：會重置壞統計，但單一視窗尚不足以確認 works step=dual
  EXPECT_EQ(vc::judge_split(j, sample(15000, 600, 550)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(vc::judge_split(j, sample(20000, 0, 0)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(j, sample(25000, 0, 0)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(j, sample(30000, 0, 0)), vc::split_verdict_e::not_splitting);
  EXPECT_FALSE(j.good_seen);
  // multiview：每個 draw 都送兩張卡（只送一張卡＝0），連續 3 則分到單眼比例高才確認
  vc::split_judge_t m;
  EXPECT_EQ(vc::judge_split(m, sample(10000, 900, 0)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(m, sample(15000, 900, 0)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(m.good_seen);
  EXPECT_EQ(vc::judge_split(m, sample(20000, 900, 0)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(m.good_seen);
  // 只送一張卡的比例高（第二張卡有省到）也算
  vc::split_judge_t a;
  EXPECT_EQ(vc::judge_split(a, sample(10000, 0, 400)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(a, sample(15000, 0, 400)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(a, sample(20000, 0, 400)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(a.good_seen);
}

TEST(VrCompatSplit, RealHostSamplesHealthyAndNonEyeOnly) {
  // 12-09 host h1b_dual.log（健康分眼）：L=1 R=1 mvs=63 A=85 B=1 both=73 draws/frame=159
  // split=40.6%（406‰），逐眼單卡僅 2/159（13‰）；靠 split_permille >= 200 連過 3 則後確認有分眼
  vc::split_judge_t healthy;
  EXPECT_EQ(vc::judge_split(healthy, sample(10000, 406, 13, 159)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(healthy.good_seen);
  EXPECT_EQ(vc::judge_split(healthy, sample(15000, 406, 13, 159)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(healthy.good_seen);
  EXPECT_EQ(vc::judge_split(healthy, sample(20000, 406, 13, 159)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(healthy.good_seen);

  // Round 3 實測健康遊戲皆 >= 200‰（20%）：PowerBeats 32.2%、Tiny Flock 33%、ETT 40%、Toy Trains 45%、AIO 96%、DeoVR 99.6%
  for (const uint32_t pm : {322u, 330u, 400u, 450u, 960u, 996u}) {
    vc::split_judge_t j;
    EXPECT_EQ(vc::judge_split(j, sample(10000, pm, 0, 150)), vc::split_verdict_e::splitting) << "pm=" << pm;
  }
  // 逐眼單卡 >= 200‰ 亦成立；兩者皆 < 200‰（如 Arizona Sunshine 10.4%）判為 not_splitting
  vc::split_judge_t sbs_ok;
  EXPECT_EQ(vc::judge_split(sbs_ok, sample(10000, 0, 200, 150)), vc::split_verdict_e::splitting);
  vc::split_judge_t low_split;
  EXPECT_EQ(vc::judge_split(low_split, sample(10000, 106, 0, 178)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(low_split, sample(15000, 104, 0, 181)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(low_split, sample(20000, 104, 0, 182)), vc::split_verdict_e::not_splitting);
  // 可透過 limits_t 覆寫門檻
  vc::limits_t custom_lim;
  custom_lim.split_min_permille = 100;
  vc::split_judge_t custom_j;
  EXPECT_EQ(vc::judge_split(custom_j, sample(10000, 104, 0, 178), custom_lim), vc::split_verdict_e::splitting);

  // 12-09 host h2a_mvs1_nodetect.log（未認出眼睛陣列）：L=0 R=0 mvs=0 A=84 B=0 both=75 draws/frame=159
  // A=84 全來自旁觀鏡頭／前置跳過等非眼別路由，layer 回報 eyeOne=0‰、split=0‰ → 先 suspect，連續 10 秒後判 not_splitting
  vc::split_judge_t broken;
  EXPECT_EQ(vc::judge_split(broken, sample(5000, 0, 0, 159)), vc::split_verdict_e::ignored);
  EXPECT_EQ(vc::judge_split(broken, sample(10000, 0, 0, 159)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(broken, sample(15000, 0, 0, 159)), vc::split_verdict_e::suspect);
  EXPECT_EQ(vc::judge_split(broken, sample(20000, 0, 0, 159)), vc::split_verdict_e::not_splitting);
  EXPECT_FALSE(broken.good_seen);
}

TEST(VrCompatSplit, FewDrawsDoNotCount) {
  vc::split_judge_t j;
  // 載入畫面：每幀 draw 很少的視窗不算壞也不算好
  for (int64_t t = 10000; t <= 60000; t += 5000) {
    EXPECT_EQ(vc::judge_split(j, sample(t, 0, 0, 8)), vc::split_verdict_e::ignored);
  }
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(j.bad_since_ms, -1);
}

TEST(VrCompatSplit, DualHealthyNeedsConfirmedSplitWhenPerfFallbackEnabled) {
  vc::limits_t lim_on;
  lim_on.perf_fallback = true;
  vc::active_obs_t o;
  o.since_hello_ms = 25000;
  o.streamed_ms = 24000;
  o.dual_layer = true;
  o.eye1_streamed_ms = 23000;
  o.split_reports = 3;
  o.split_good = false;
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::pending);  // 啟用 perf_fallback 時沒證實有分眼：不記可用
  // 預設停用 perf_fallback：只要兩張卡都有幀與正常亮度即可記 works step=dual，不受分眼門檻阻擋
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  o.eye1_streamed_ms = 19000;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::pending);  // 第二張卡還沒滿 20 秒仍不能記可用
  o.eye1_streamed_ms = 23000;

  o.split_reports = 2;
  o.split_good = true;
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::pending);  // 統計則數不足 N=3：不記可用
  o.split_reports = 3;
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::healthy);
  // 舊 layer（不送統計）：啟用 perf_fallback 時 30 秒後照以前；停用時 20 秒兩張卡都有幀即 healthy
  o.split_reports = 0;
  o.split_good = false;
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::pending);
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);
  o.since_hello_ms = 31000;
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::healthy);
}

TEST(VrCompatSplit, ArizonaLoadingWindowsConfirmThenNotSplitting) {
  // 門檻降到 split_min_draws (20)：3 個 32 draw／60% 視窗會先確認分眼（記 works），接著進真實場景 180 draw／10% 持續後判 not_splitting
  vc::split_judge_t j;
  EXPECT_EQ(vc::judge_split(j, sample(5000, 0, 0, 8)), vc::split_verdict_e::ignored);
  EXPECT_EQ(vc::judge_split(j, sample(10000, 0, 0, 9)), vc::split_verdict_e::ignored);
  EXPECT_EQ(vc::judge_split(j, sample(15000, 475, 0, 16)), vc::split_verdict_e::ignored);  // 低於 20 draw 仍不算
  EXPECT_EQ(vc::judge_split(j, sample(20000, 600, 0, 32)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(j.good_streak, 1u);
  EXPECT_EQ(vc::judge_split(j, sample(25000, 600, 0, 32)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(j.good_streak, 2u);
  EXPECT_EQ(vc::judge_split(j, sample(30000, 600, 0, 32)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(j.good_seen);
  EXPECT_EQ(j.good_streak, 3u);

  vc::active_obs_t o;
  o.since_hello_ms = 30000;
  o.streamed_ms = 25000;
  o.dual_layer = true;
  o.eye1_streamed_ms = 25000;
  o.split_reports = 6;
  o.split_good = j.good_seen;

  vc::limits_t lim_on;
  lim_on.perf_fallback = true;
  // 先確認分眼時記 works step=dual
  EXPECT_EQ(vc::evaluate_active(o, lim_on).kind, vc::verdict_e::healthy);

  vc::game_record_t rec;
  vc::note_ok(rec, vc::step_e::dual, "100", "2.1.1", 10);
  ASSERT_TRUE(rec.last_ok.has_value());
  EXPECT_EQ(*rec.last_ok, vc::step_e::dual);

  // 進真正場景後 180 draws/frame、10% 持續：先清除 good_seen，持續後判 not_splitting 並記失敗、退單卡
  EXPECT_EQ(vc::judge_split(j, sample(35000, 100, 0, 180)), vc::split_verdict_e::suspect);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(j.good_streak, 0u);
  EXPECT_EQ(vc::judge_split(j, sample(40000, 100, 0, 180)), vc::split_verdict_e::suspect);
  const auto last_sv = vc::judge_split(j, sample(45000, 100, 0, 180));
  EXPECT_EQ(last_sv, vc::split_verdict_e::not_splitting);
  EXPECT_FALSE(j.good_seen);

  // 停用 perf_fallback：仍產出 check 供 log 記錄，但不失敗也不退單卡
  const auto v_off = vc::evaluate_split_verdict(last_sv, 100, 0, "eyeOne=0 nonEyeOne=0");
  EXPECT_EQ(v_off.kind, vc::verdict_e::pending);
  EXPECT_EQ(v_off.check, "dual_not_splitting");
  EXPECT_FALSE(v_off.end_session);

  // 啟用 perf_fallback：判失敗退單卡，且記失敗時清掉先前的 last_ok=dual
  const auto v_on = vc::evaluate_split_verdict(last_sv, 100, 0, "eyeOne=0 nonEyeOne=0", lim_on);
  EXPECT_EQ(v_on.kind, vc::verdict_e::failed);
  EXPECT_EQ(v_on.check, "dual_not_splitting");
  EXPECT_TRUE(v_on.end_session);
  EXPECT_TRUE(v_on.dual_only);
  vc::note_failure(rec, vc::step_e::dual, "100", v_on.reason, v_on.check, "2.1.1", 20);
  EXPECT_FALSE(rec.last_ok.has_value());
  EXPECT_EQ(rec.failed.count(vc::step_e::dual), 1u);

  // 低 draw 選單（例：The Thrill of the Fight 26 draws/frame）連續 3 則即可確認分眼
  vc::split_judge_t totf;
  EXPECT_EQ(vc::judge_split(totf, sample(10000, 884, 400, 26)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(totf, sample(15000, 884, 400, 26)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(totf, sample(20000, 884, 400, 26)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(totf.good_seen);
}

TEST(VrCompatSplit, EttHealthyRequiresThreeConsecutiveHighDrawWindowsWithNoSuspect) {
  // ETT 健康序列（~150 draws、40%）：暖機後須連續 3 則（~15 秒）才算 good
  vc::split_judge_t j;
  EXPECT_EQ(vc::judge_split(j, sample(5000, 400, 0, 150)), vc::split_verdict_e::ignored);
  EXPECT_EQ(vc::judge_split(j, sample(10000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(vc::judge_split(j, sample(15000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(j.good_seen);
  EXPECT_EQ(vc::judge_split(j, sample(20000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(j.good_seen);

  vc::active_obs_t o;
  o.since_hello_ms = 25000;
  o.streamed_ms = 24000;
  o.dual_layer = true;
  o.eye1_streamed_ms = 22000;
  o.split_reports = 4;
  o.split_good = j.good_seen;
  EXPECT_EQ(vc::evaluate_active(o).kind, vc::verdict_e::healthy);

  // 中間穿插一則 suspect 會重置連續計數；即使已滿 3 則後遇到 suspect 也會清除確認旗標
  vc::split_judge_t s;
  EXPECT_EQ(vc::judge_split(s, sample(10000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(s, sample(15000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(s, sample(20000, 100, 0, 180)), vc::split_verdict_e::suspect);
  EXPECT_FALSE(s.good_seen);
  EXPECT_EQ(s.good_streak, 0u);
  EXPECT_EQ(vc::judge_split(s, sample(25000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_EQ(vc::judge_split(s, sample(30000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_FALSE(s.good_seen);
  EXPECT_EQ(vc::judge_split(s, sample(35000, 400, 0, 150)), vc::split_verdict_e::splitting);
  EXPECT_TRUE(s.good_seen);
  // 確認後若尚未記錄 healthy 前又掉回 suspect，good_seen 重置
  EXPECT_EQ(vc::judge_split(s, sample(40000, 100, 0, 180)), vc::split_verdict_e::suspect);
  EXPECT_FALSE(s.good_seen);

  // limits_t 覆寫視窗數與 draw 下限
  vc::limits_t lim;
  lim.split_good_windows = 2;
  lim.split_good_min_draws = 30;
  vc::split_judge_t custom;
  EXPECT_EQ(vc::judge_split(custom, sample(10000, 600, 0, 32), lim), vc::split_verdict_e::splitting);
  EXPECT_FALSE(custom.good_seen);
  EXPECT_EQ(vc::judge_split(custom, sample(15000, 600, 0, 32), lim), vc::split_verdict_e::splitting);
  EXPECT_TRUE(custom.good_seen);
}

// ── 轉換層 log ────────────────────────────────────────────────────────────

TEST(VrCompatShim, XrizerUnknownInterfaces) {
  const char *log =
    "[2026-12-09T10:00:00Z INFO  xrizer] xrizer v0.6\n"
    "[2026-12-09T10:00:01Z WARN  xrizer::clientcore] app requested unknown interface \"IVRHeadsetView_001\"\n"
    "[2026-12-09T10:00:01Z WARN  xrizer::clientcore] app asked about unknown interface \"FnTable:IVRIOBuffer_002\"\n";
  auto r = vc::parse_shim_log(log);
  EXPECT_FALSE(r.fatal);
  EXPECT_EQ(r.unknown.size(), 2u);
  EXPECT_EQ(r.unknown.count("IVRHeadsetView_001"), 1u);
  EXPECT_EQ(r.unknown.count("IVRIOBuffer_002"), 1u);
  auto v = vc::judge_shim(r, "xrizer");
  EXPECT_FALSE(v.fail);  // 非核心介面：只記下來
  EXPECT_EQ(v.unknown_list, "IVRHeadsetView_001,IVRIOBuffer_002");
  // 核心介面沒有：這一場不會起來
  r = vc::parse_shim_log("WARN xrizer::clientcore] app requested unknown interface \"IVRSystem_027\"\n");
  v = vc::judge_shim(r, "xrizer");
  EXPECT_TRUE(v.fail);
  EXPECT_NE(v.reason.find("IVRSystem_027"), std::string::npos);
  r = vc::parse_shim_log("ERROR xrizer::clientcore] Application requested unknown ClientCore version: \"IVRClientCore_004\"\n");
  EXPECT_TRUE(r.fatal);
  EXPECT_TRUE(vc::judge_shim(r, "xrizer").fail);
}

TEST(VrCompatShim, OpenCompositeAbortAndStub) {
  auto r = vc::parse_shim_log("[12:00:00] main:10\t- starting\r\n[12:00:01] oovr_abort_raw:55\t- Abort!\r\n[12:00:01] x:1\t- Hit stubbed file at OpenOVR/Reimpl/BaseInput.cpp:900 func GetFoo\r\n");
  EXPECT_TRUE(r.fatal);
  EXPECT_NE(r.fatal_line.find("Abort!"), std::string::npos);
  EXPECT_EQ(r.fatal_line.find('\r'), std::string::npos);  // 不可印的字換掉
  EXPECT_TRUE(vc::judge_shim(r, "OpenComposite").fail);
  // 一般的 log 不算
  r = vc::parse_shim_log("[12:00:00] init:1\t- Using OpenXR runtime VipleStream\n");
  EXPECT_FALSE(r.fatal);
  EXPECT_TRUE(r.unknown.empty());
  EXPECT_FALSE(vc::judge_shim(r, "OpenComposite").fail);
}

TEST(VrCompatShim, OpenCompositeXrInitFailuresAreFatal) {
  auto r = vc::parse_shim_log("[12:00:00] DrvOpenXR::Setup:123\t- Failed to enumerate XR extensions: -13\r\n");
  EXPECT_TRUE(r.fatal);
  EXPECT_NE(r.fatal_line.find("Failed to enumerate XR extensions: -13"), std::string::npos);
  EXPECT_TRUE(vc::judge_shim(r, "OpenComposite").fail);

  r = vc::parse_shim_log("[12:00:00] DrvOpenXR::CreateOpenXRBackend:55\t- xrCreateInstance failed: -2\n");
  EXPECT_TRUE(r.fatal);
  EXPECT_TRUE(vc::judge_shim(r, "OpenComposite").fail);

  r = vc::parse_shim_log("[12:00:00] init:10\t- Failed to create XR instance (-9)\n");
  EXPECT_TRUE(r.fatal);
  EXPECT_TRUE(vc::judge_shim(r, "OpenComposite").fail);
}

// ── 介面掃描 ──────────────────────────────────────────────────────────────

TEST(VrCompatScan, ExtractAsciiAndUtf16) {
  std::string bin;
  for (const char *piece : {"IVRSystem_022", "IVRCompositor_027", "FnTable:IVRInput_010", "IVRFoo_1234"}) {
    bin.push_back('\0');
    bin.push_back('\x01');
    bin += piece;
  }
  bin.push_back('\0');
  // UTF-16LE "IVRChaperone_004"
  const std::string u16name = "IVRChaperone_004";
  for (const char c : u16name) {
    bin.push_back(c);
    bin.push_back('\0');
  }
  vc::iface_map_t m;
  vc::extract_ifaces(bin, m);
  EXPECT_EQ(m["IVRSystem"].count(22), 1u);
  EXPECT_EQ(m["IVRCompositor"].count(27), 1u);
  EXPECT_EQ(m["IVRInput"].count(10), 1u);
  EXPECT_EQ(m.count("IVRFoo"), 0u);  // 四位數不是版本
  EXPECT_EQ(m["IVRChaperone"].count(4), 1u);
  // Rust 的字串常數沒有結尾 0、一個接一個
  vc::iface_map_t rust;
  vc::extract_ifaces("IVRSystem_026IVRSystem_023IVRCompositor_028", rust);
  EXPECT_EQ(rust["IVRSystem"].size(), 2u);
  EXPECT_EQ(rust["IVRCompositor"].count(28), 1u);
}

TEST(VrCompatScan, CompareCoreInterfaces) {
  vc::iface_map_t shim {{"IVRSystem", {19, 22}}, {"IVRCompositor", {22, 26, 27}}, {"IVRInput", {7, 10}}};
  vc::iface_map_t game {{"IVRSystem", {22}}, {"IVRCompositor", {27}}, {"IVRInput", {10}}, {"IVRClientCore", {3}}};
  EXPECT_EQ(vc::compare_ifaces(game, shim).verdict, "ok");
  game["IVRSystem"] = {23};
  auto v = vc::compare_ifaces(game, shim);
  EXPECT_EQ(v.verdict, "unsupported");
  EXPECT_NE(v.detail.find("IVRSystem_023"), std::string::npos) << v.detail;
  // 一款遊戲裡有好幾個版本（Unity 舊內建 VR＋XR 外掛）：有一個對得上就算
  game["IVRSystem"] = {19, 23};
  EXPECT_EQ(vc::compare_ifaces(game, shim).verdict, "ok");
  // 非核心介面缺版本：只寫在 detail
  game["IVRInput"] = {11};
  v = vc::compare_ifaces(game, shim);
  EXPECT_EQ(v.verdict, "ok");
  EXPECT_NE(v.detail.find("IVRInput_011"), std::string::npos);
  // 只有 openvr_api.dll（IVRClientCore）：不是能判斷的檔
  EXPECT_EQ(vc::compare_ifaces({{"IVRClientCore", {3}}}, shim).verdict, "not_openvr");
  // 轉換層的字串找不到：不判
  EXPECT_EQ(vc::compare_ifaces(game, {{"IVRClientCore", {3}}}).verdict, "unknown");
}

TEST(VrCompatScan, CandidateFiles) {
  EXPECT_TRUE(vc::scan_candidate("openvr_api.dll", 0));
  EXPECT_TRUE(vc::scan_candidate("game_data/plugins/x86_64/openvr_api.dll", 3));
  EXPECT_TRUE(vc::scan_candidate("game_data/plugins/x86_64/xrsdkopenvr.dll", 3));
  EXPECT_TRUE(vc::scan_candidate("game_data/il2cpp_data/metadata/global-metadata.dat", 3));
  EXPECT_TRUE(vc::scan_candidate("game_data/managed/assembly-csharp.dll", 2));
  EXPECT_TRUE(vc::scan_candidate("unityplayer.dll", 0));
  EXPECT_TRUE(vc::scan_candidate("pong_waves_vr.exe", 0));
  EXPECT_TRUE(vc::scan_candidate("bin/game.exe", 1));
  EXPECT_TRUE(vc::scan_candidate("mygame/binaries/win64/mygame-win64-shipping.exe", 3));
  EXPECT_FALSE(vc::scan_candidate("tools/deep/helper.exe", 2));
  EXPECT_FALSE(vc::scan_candidate("game_data/plugins/fmod.dll", 2));
  EXPECT_FALSE(vc::scan_candidate("readme.txt", 0));
}

TEST(VrCompatScan, IfaceFamily) {
  EXPECT_EQ(vc::iface_family("IVRSystem_022"), "IVRSystem");
  EXPECT_EQ(vc::iface_family("IVRSystem_22"), "");
  EXPECT_EQ(vc::iface_family("Foo_022"), "");
  EXPECT_TRUE(vc::core_family("IVRCompositor"));
  EXPECT_FALSE(vc::core_family("IVRInput"));
}

TEST(VrCompatNvmlUuid, ParseNvmlUuidString) {
  uint8_t u[16] {};
  ASSERT_TRUE(platf::linux_vr::parse_nvml_uuid("GPU-01234567-89ab-cdef-0123-456789abcdef", u));
  EXPECT_EQ(u[0], 0x01);
  EXPECT_EQ(u[3], 0x67);
  EXPECT_EQ(u[4], 0x89);
  EXPECT_EQ(u[15], 0xef);
  EXPECT_FALSE(platf::linux_vr::parse_nvml_uuid("GPU-1234", u));
  EXPECT_FALSE(platf::linux_vr::parse_nvml_uuid("GPU-zzzzzzzz-89ab-cdef-0123-456789abcdef", u));
}

// ── 單卡基準與 dual_slower ─────────────────────────────────────────────────

TEST(VrCompatBaseline, KeepsMaxOfLastThreePrefersRuntimeAndResetsOnNewBuild) {
  vc::game_record_t r;
  // 先有 steamvr 基準
  vc::note_single_baseline(r, "100", 62.0, 90.0, "steamvr", 10);
  EXPECT_TRUE(vc::has_single_baseline(r, "100"));
  EXPECT_DOUBLE_EQ(r.single_fps, 62.0);
  EXPECT_EQ(r.single_source, "steamvr");

  // runtime 基準會取代不同路徑的 steamvr 基準
  vc::note_single_baseline(r, "100", 70.0, 144.0, "runtime", 20);
  EXPECT_DOUBLE_EQ(r.single_fps, 70.0);
  EXPECT_DOUBLE_EQ(r.single_target_fps, 144.0);
  EXPECT_EQ(r.single_fps_time, 20);
  EXPECT_EQ(r.single_source, "runtime");

  // 已有 runtime 基準時忽略 steamvr
  vc::note_single_baseline(r, "100", 95.0, 144.0, "steamvr", 25);
  EXPECT_DOUBLE_EQ(r.single_fps, 70.0);
  EXPECT_EQ(r.single_source, "runtime");

  // 保留最近 3 筆的最大值：70 -> 65 -> 68 => 70；再加 66 => 最近 3 筆 [65, 68, 66] => 68
  vc::note_single_baseline(r, "100", 65.0, 144.0, "runtime", 30);
  vc::note_single_baseline(r, "100", 68.0, 144.0, "runtime", 40);
  EXPECT_DOUBLE_EQ(r.single_fps, 70.0);
  vc::note_single_baseline(r, "100", 66.0, 144.0, "runtime", 50);
  EXPECT_EQ(r.single_samples.size(), 3u);
  EXPECT_DOUBLE_EQ(r.single_fps, 68.0);
  EXPECT_EQ(r.single_fps_time, 40);

  // 換了 build 後舊基準不算有效，寫新結果時清除
  EXPECT_FALSE(vc::has_single_baseline(r, "101"));
  vc::note_ok(r, vc::step_e::runtime, "101", "2.0.600", 60);
  EXPECT_DOUBLE_EQ(r.single_fps, 0.0);
  EXPECT_EQ(r.single_fps_time, 0);
  EXPECT_TRUE(r.single_source.empty());
  EXPECT_TRUE(r.single_samples.empty());
}

TEST(VrCompatDualSpeed, EvaluatesArizonaEttNoBaselineAndCapMismatch) {
  vc::limits_t lim_on;
  lim_on.perf_fallback = true;

  // Arizona-like：雙卡 42 fps vs 單卡 70 fps
  // 預設停用 perf_fallback：照常測得 slower=true 並記 log，但不退單卡（fallback=false）
  {
    const vc::dual_speed_input_t in {42.0, 70.0, 144.0, 144.0};
    const auto v_off = vc::judge_dual_speed(in);
    EXPECT_TRUE(v_off.has_baseline);
    EXPECT_TRUE(v_off.slower);
    EXPECT_FALSE(v_off.fallback);
    EXPECT_EQ(v_off.reason, "dual 42.0 fps vs single 70.0 fps");
    EXPECT_EQ(vc::format_dual_vs_single(in, v_off), "[VIPLE-VR-COMPAT] dual vs single: dual=42.0 single=70.0 (cap 144) -> would fall back (perf fallback disabled)");

    // 啟用 perf_fallback：維持既有退單卡行為
    const auto v_on = vc::judge_dual_speed(in, lim_on);
    EXPECT_TRUE(v_on.has_baseline);
    EXPECT_TRUE(v_on.slower);
    EXPECT_TRUE(v_on.fallback);
    EXPECT_EQ(v_on.reason, "dual 42.0 fps vs single 70.0 fps");
    EXPECT_EQ(vc::format_dual_vs_single(in, v_on), "[VIPLE-VR-COMPAT] dual vs single: dual=42.0 single=70.0 (cap 144) -> fallback");
  }
  // ETT-like：雙卡 144 fps vs 單卡 144 fps、更新率 144 Hz（同頂更新率上限 → keep）
  {
    const vc::dual_speed_input_t in {144.0, 144.0, 144.0, 144.0};
    const auto v = vc::judge_dual_speed(in);
    EXPECT_TRUE(v.has_baseline);
    EXPECT_FALSE(v.slower);
    EXPECT_FALSE(v.fallback);
    EXPECT_EQ(vc::format_dual_vs_single(in, v), "[VIPLE-VR-COMPAT] dual vs single: dual=144.0 single=144.0 (cap 144) -> keep");
  }
  // 兩者皆在目標更新率 3% 內（即使單卡略高於 144，雙卡 140 亦在 144*0.97=139.68 以上 → keep）
  {
    const vc::dual_speed_input_t in {140.0, 148.0, 144.0, 144.0};
    const auto v = vc::judge_dual_speed(in);
    EXPECT_TRUE(v.has_baseline);
    EXPECT_FALSE(v.slower);
    EXPECT_FALSE(v.fallback);
  }
  // 沒有單卡基準 → keep
  {
    const vc::dual_speed_input_t in {42.0, 0.0, 144.0, 0.0};
    const auto v = vc::judge_dual_speed(in);
    EXPECT_FALSE(v.has_baseline);
    EXPECT_FALSE(v.slower);
    EXPECT_FALSE(v.fallback);
  }
  // 單卡在更新率上限（144）但雙卡低於它（120 < 144*0.95 且不在 144*0.97 內）
  {
    const vc::dual_speed_input_t in {120.0, 144.0, 144.0, 144.0};
    const auto v_off = vc::judge_dual_speed(in);
    EXPECT_TRUE(v_off.has_baseline);
    EXPECT_TRUE(v_off.slower);
    EXPECT_FALSE(v_off.fallback);
    EXPECT_EQ(vc::format_dual_vs_single(in, v_off), "[VIPLE-VR-COMPAT] dual vs single: dual=120.0 single=144.0 (cap 144) -> would fall back (perf fallback disabled)");

    const auto v_on = vc::judge_dual_speed(in, lim_on);
    EXPECT_TRUE(v_on.has_baseline);
    EXPECT_TRUE(v_on.slower);
    EXPECT_TRUE(v_on.fallback);
    EXPECT_EQ(v_on.reason, "dual 120.0 fps vs single 144.0 fps");
    EXPECT_EQ(vc::format_dual_vs_single(in, v_on), "[VIPLE-VR-COMPAT] dual vs single: dual=120.0 single=144.0 (cap 144) -> fallback");
  }
}

// §VR-DUALGPU（2026-12-10）：vr_compat_perf_fallback＝auto｜enabled｜disabled，以及 client on 對效能／安全紀錄的處理
TEST(VrCompatLadder, PerfFallbackThreeModesAndWinAutoLadder) {
  // auto：client auto 開效能退回，client on 關效能退回；enabled／disabled 強制覆蓋
  EXPECT_TRUE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, false));
  EXPECT_FALSE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, true));
  EXPECT_TRUE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::enabled, false));
  EXPECT_TRUE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::enabled, true));
  EXPECT_FALSE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::disabled, false));
  EXPECT_FALSE(vc::resolve_perf_fallback(vc::perf_fallback_mode_e::disabled, true));

  // on 模式（perf_fallback=false）不被效能類紀錄（dual_slower／dual_not_splitting）擋，
  // 但安全類（dual_degraded／dual_overheat／shim／game_exited／hello_timeout）照擋
  for (const char *perf_chk : {"dual_slower", "dual_not_splitting"}) {
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::dual, "100", "slow", perf_chk, "2.1.1", 10);
    // client auto（perf_fallback=true）：擋 dual
    EXPECT_EQ(vc::choose(windows_all(), {&r, "100", "2.1.1", vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, false)}).step,
              vc::step_e::runtime)
      << perf_chk;
    // client on（perf_fallback=false）：不擋 dual
    EXPECT_EQ(vc::choose(windows_all(), {&r, "100", "2.1.1", vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, true)}).step,
              vc::step_e::dual)
      << perf_chk;
  }

  for (const char *safety_chk : {"dual_degraded", "dual_overheat", "game_exited", "game_exited_early", "hello_timeout", "frames_stalled"}) {
    EXPECT_FALSE(vc::is_perf_check(safety_chk)) << safety_chk;
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::dual, "100", "safety", safety_chk, "2.1.1", 10);
    // client on 照擋
    EXPECT_NE(vc::choose(windows_all(), {&r, "100", "2.1.1", vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, true)}).step,
              vc::step_e::dual)
      << safety_chk;
  }
  {
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::runtime, "100", "shim panic", "shim", "2.1.1", 10);
    // shim 記在 runtime，dual 建在 runtime 上，client on 一樣照擋 dual
    EXPECT_EQ(vc::choose(windows_all(), {&r, "100", "2.1.1", vc::resolve_perf_fallback(vc::perf_fallback_mode_e::automatic, true)}).step,
              vc::step_e::steamvr);
  }

  // Windows vr_windows_runtime_path = auto 下的階梯：runtime 不單獨成為第一階，dual 不可用或被擋時直接走 SteamVR
  const auto win_auto_avail = avail(true, false, true);
  EXPECT_EQ(vc::choose(win_auto_avail, {}).step, vc::step_e::dual);
  EXPECT_EQ(vc::choose(avail(false, false, true), {}).step, vc::step_e::steamvr);
  {
    vc::game_record_t r;
    vc::note_failure(r, vc::step_e::dual, "100", "overheat", "dual_overheat", "2.1.1", 10);
    EXPECT_EQ(vc::choose(win_auto_avail, {&r, "100", "2.1.1", false}).step, vc::step_e::steamvr);
  }
}

TEST(VrCompatLadder, FailureRouteSkipsOneGpuRelaunchForHelloTimeoutAndShim) {
  // runtime 根本沒連上（hello_timeout）與轉換層失敗（shim/shim_scan）跟一卡一眼無關：
  // 記在 runtime 失敗且不做同一次啟動的 dual→runtime 退回
  for (const char *chk : {"hello_timeout", "shim", "shim_scan"}) {
    const auto r = vc::route_compat_failure(vc::step_e::dual, chk);
    EXPECT_EQ(r.record_step, vc::step_e::runtime) << chk;
    EXPECT_FALSE(r.relaunch_one_gpu) << chk;
  }
  // 遊戲提早自己結束（game_exited／game_exited_early）：記在目前那一步，但同一次啟動不重開（避免遊戲被開兩次）
  for (const char *chk : {"game_exited", "game_exited_early"}) {
    const auto rd = vc::route_compat_failure(vc::step_e::dual, chk);
    EXPECT_EQ(rd.record_step, vc::step_e::dual) << chk;
    EXPECT_FALSE(rd.relaunch_one_gpu) << chk;
    const auto rr = vc::route_compat_failure(vc::step_e::runtime, chk);
    EXPECT_EQ(rr.record_step, vc::step_e::runtime) << chk;
    EXPECT_FALSE(rr.relaunch_one_gpu) << chk;
  }
  // dual 階段發生的其餘問題（frames_stalled、no_first_frame、black_frames、second_gpu、dual_overheat 等）才記 dual 並同次退單卡
  for (const char *chk : {"frames_stalled", "no_first_frame", "black_frames", "second_gpu", "dual_overheat"}) {
    const auto r = vc::route_compat_failure(vc::step_e::dual, chk);
    EXPECT_EQ(r.record_step, vc::step_e::dual) << chk;
    EXPECT_TRUE(r.relaunch_one_gpu) << chk;
  }
  // 本身已在 runtime 階段：一律記 runtime 且不再重開
  for (const char *chk : {"hello_timeout", "game_exited", "game_exited_early", "frames_stalled", "shim"}) {
    const auto r = vc::route_compat_failure(vc::step_e::runtime, chk);
    EXPECT_EQ(r.record_step, vc::step_e::runtime) << chk;
    EXPECT_FALSE(r.relaunch_one_gpu) << chk;
  }
}

TEST(VrCompatHealth, JudgeEarlyExitBeforeHealthy) {
  // 未健康時遊戲自己結束（非使用者／client 停止）→ 記 game_exited_early
  {
    const auto v = vc::judge_early_exit(true, false, false);
    EXPECT_EQ(v.kind, vc::verdict_e::failed);
    EXPECT_EQ(v.check, "game_exited_early");
    EXPECT_TRUE(v.end_session);
    EXPECT_FALSE(v.dual_only);
  }
  // 已經健康（works）後正常結束 → 不算失敗
  EXPECT_EQ(vc::judge_early_exit(true, true, false).kind, vc::verdict_e::pending);
  // 使用者或 client 主動停止 → 不算失敗
  EXPECT_EQ(vc::judge_early_exit(true, false, true).kind, vc::verdict_e::pending);
  // 遊戲還活著 → 不觸發
  EXPECT_EQ(vc::judge_early_exit(false, false, false).kind, vc::verdict_e::pending);
}
