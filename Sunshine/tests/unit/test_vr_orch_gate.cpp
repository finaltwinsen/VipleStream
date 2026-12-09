/**
 * @file tests/unit/test_vr_orch_gate.cpp
 * @brief §VR-RELAUNCH：SteamVR 編排器的 start() 閘門、server 重啟後接手殘留的 SteamVR、§QUIT-SETTLE 的判斷。
 */
#include "../tests_common.h"

#include <src/vr/vr_orch_gate.h>

using namespace vr::orch_gate;

namespace {
  start_e decide(uint8_t state, bool pending, bool stop_req, bool in_session, bool ending = false) {
    return decide_start({state, pending, stop_req, in_session, ending});
  }
}  // namespace

TEST(VrOrchGate, IdleLikeStatesAccept) {
  EXPECT_EQ(decide(k_idle, false, false, false), start_e::accept);
  EXPECT_EQ(decide(k_restore_pending, false, false, false), start_e::accept);
  EXPECT_EQ(decide(k_error, false, false, false), start_e::accept);
  // stop 要求殘留（例如 stop() 在 RESTORE_PENDING 之前送到）不影響
  EXPECT_EQ(decide(k_restore_pending, false, true, false), start_e::accept);
}

TEST(VrOrchGate, QueuedJobIsBusy) {
  // 已經有 job 排著（另一個 /launch 剛被接受）：不論狀態都不可以蓋掉
  EXPECT_EQ(decide(k_precheck, true, false, false), start_e::busy);
  EXPECT_EQ(decide(k_idle, true, false, false), start_e::busy);
  EXPECT_EQ(decide(k_restore_pending, true, true, true, true), start_e::busy);
}

TEST(VrOrchGate, LiveSessionIsBusy) {
  // 真的在跑的場次（沒有 stop 要求）：照舊 busy，不可以搶
  for (uint8_t s = k_precheck; s <= k_active_last; ++s) {
    EXPECT_EQ(decide(s, false, false, true), start_e::busy) << "state=" << int(s);
  }
}

TEST(VrOrchGate, EndingSessionWaits) {
  // 2026-12-06 實測：stop 落在 QUIT_STEAMVR（5）時那一場還要 16 秒才收完，原本這段期間的 /launch 全部 503
  for (uint8_t s = k_precheck; s <= k_active_last; ++s) {
    EXPECT_EQ(decide(s, false, true, true), start_e::wait) << "state=" << int(s);
  }
  // run_session 已返回、stop 要求已清、狀態還沒改（或已經 STOPPING／RESTORE_PENDING 但還沒標記收完）
  EXPECT_EQ(decide(12, false, false, true, true), start_e::wait);
  EXPECT_EQ(decide(k_stopping, false, false, true, true), start_e::wait);
  EXPECT_EQ(decide(k_restore_pending, false, false, true, true), start_e::wait);
  // run_session 自己失敗返回（不是被要求停止，狀態 ERROR）也一樣在收尾
  EXPECT_EQ(decide(k_error, false, false, true, true), start_e::wait);
}

TEST(VrOrchGate, CancelledStartIsTakenOver) {
  // 2026-12-06 實測：/launch 被接受（PRECHECK＋job）後 client 馬上取消，stop() 清掉 job，狀態卻留在 PRECHECK
  // 直到編排執行緒醒來（當時卡在閒置關 SteamVR 的 settle 15 秒），之後兩次 /launch 都 503
  EXPECT_EQ(decide(k_precheck, false, true, false), start_e::take_over);
  EXPECT_EQ(decide(k_precheck, false, false, false), start_e::take_over);
  // 同樣是 PRECHECK、但編排執行緒已經在跑這一場：被要求停止＝等；沒有＝busy
  EXPECT_EQ(decide(k_precheck, false, true, true), start_e::wait);
  EXPECT_EQ(decide(k_precheck, false, false, true), start_e::busy);
}

TEST(VrOrchGate, OtherStatesOutsideSessionWait) {
  // 理論上不會出現（編排執行緒在同一次鎖內取 job 與標記），保守當收場中
  EXPECT_EQ(decide(5, false, false, false), start_e::wait);
  EXPECT_EQ(decide(k_stopping, false, false, false), start_e::wait);
}

TEST(VrOrchGate, AdoptOrphanSteamVrAfterRestart) {
  // 2026-12-06 實測：場次結束 13 秒後重啟服務，新的 server 是 IDLE，SteamVR 與 guard 一直留著
  EXPECT_TRUE(adopt_orphan_steamvr(k_idle, true, true, false));
  // 少任何一個條件都不接手
  EXPECT_FALSE(adopt_orphan_steamvr(k_idle, false, true, false));  // 不是我們開的（沒有 guard）
  EXPECT_FALSE(adopt_orphan_steamvr(k_idle, true, false, false));  // SteamVR 沒在跑：維護直接還原 guard
  EXPECT_FALSE(adopt_orphan_steamvr(k_idle, true, true, true));  // 新的 job 已經排著
  EXPECT_FALSE(adopt_orphan_steamvr(k_restore_pending, true, true, false));  // 本來就在等閒置關閉
  EXPECT_FALSE(adopt_orphan_steamvr(k_precheck, true, true, false));
  EXPECT_FALSE(adopt_orphan_steamvr(12, true, true, false));
  EXPECT_FALSE(adopt_orphan_steamvr(k_error, true, true, false));  // ERROR 由維護自己轉 RESTORE_PENDING
}

TEST(VrOrchGate, SteamVrSettled) {
  EXPECT_TRUE(steamvr_settled(0));  // 沒在跑
  EXPECT_FALSE(steamvr_settled(1));
  EXPECT_FALSE(steamvr_settled(19999));
  EXPECT_TRUE(steamvr_settled(20000));
  EXPECT_TRUE(steamvr_settled(0xFFFFFFFFu));
}

TEST(VrOrchGate, SteamLogLineTime) {
  constexpr auto t = steam_log_line_time("[2026-12-06 12:47:07] CRemoteClientDongle::OnRemoteClientUSBTriggerHotplug() valid");
  static_assert(t == civil_seconds(2026, 12, 6, 12, 47, 7));
  EXPECT_EQ(steam_log_line_time("[2026-12-06 12:47:07]"), civil_seconds(2026, 12, 6, 12, 47, 7));
  // 跨日、跨月、跨年都是連續的秒數
  EXPECT_EQ(civil_seconds(2027, 1, 1, 0, 0, 0) - civil_seconds(2026, 12, 31, 23, 59, 59), 1);
  EXPECT_EQ(civil_seconds(2028, 3, 1, 0, 0, 0) - civil_seconds(2028, 2, 28, 0, 0, 0), 2 * 86400);  // 閏年
  EXPECT_EQ(civil_seconds(1970, 1, 1, 0, 0, 0), 0);
  // 讀不到
  EXPECT_EQ(steam_log_line_time(""), -1);
  EXPECT_EQ(steam_log_line_time("CRemoteClientDongle::OnRemoteClientUSBTriggerHotplug() valid"), -1);
  EXPECT_EQ(steam_log_line_time("[2026-12-06 12:47]"), -1);
  EXPECT_EQ(steam_log_line_time("[2026/12/06 12:47:07] x"), -1);
  EXPECT_EQ(steam_log_line_time("[2026-13-06 12:47:07] x"), -1);
  EXPECT_EQ(steam_log_line_time("[2026-12-06 25:47:07] x"), -1);
  EXPECT_EQ(steam_log_line_time("[2O26-12-06 12:47:07] x"), -1);
}

TEST(VrOrchGate, SteamLinkRequestIgnoresSteamVrStartup) {
  // 2026-12-06 實測：SteamVR 12:47:04.9 啟動，Steam 12:47:07 寫 hotplug；場次 12:47:07.6 結束，12:47:09.7 被當成頭盔要求
  const int64_t start = civil_seconds(2026, 12, 6, 12, 47, 4);
  const int64_t line = civil_seconds(2026, 12, 6, 12, 47, 7);
  EXPECT_FALSE(steamlink_request(true, line, start));
  EXPECT_FALSE(steamlink_request(true, start + k_steamlink_startup_grace_s, start));  // 剛好 15 秒還算啟動期
  EXPECT_TRUE(steamlink_request(true, start + k_steamlink_startup_grace_s + 1, start));
  // SteamVR 跑了一陣子之後的新行＝頭盔真的要了 Steam 串流（原本的行為）
  EXPECT_TRUE(steamlink_request(true, start + 300, start));
  // 比 SteamVR 啟動還早的行（上一次 SteamVR 的）不算
  EXPECT_FALSE(steamlink_request(true, start - 60, start));
  // 沒有新的一行
  EXPECT_FALSE(steamlink_request(false, start + 300, start));
  EXPECT_FALSE(steamlink_request(false, -1, -1));
  // 讀不到時間：照舊算
  EXPECT_TRUE(steamlink_request(true, -1, start));
  EXPECT_TRUE(steamlink_request(true, line, -1));
  EXPECT_TRUE(steamlink_request(true, -1, -1));
}

namespace {
  ours_input_t idle_standby(uint32_t age_ms = 3000) {
    ours_input_t in;
    in.clean_standby = true;
    in.standby_age_ms = age_ms;
    return in;
  }
}  // namespace

TEST(VrOrchGate, ReuseIdleSteamVrOnQuickRelaunch) {
  // 2.0.441 實測：上一場 15 秒、收場後 2～3 秒重開，遊戲已關、HMD standby → 原本 restart=1，每場重啟 SteamVR
  EXPECT_EQ(decide_ours(idle_standby()), ours_e::rearm_idle);
  EXPECT_EQ(decide_ours(idle_standby(0)), ours_e::rearm_idle);
  EXPECT_EQ(decide_ours(idle_standby(k_reuse_window_ms)), ours_e::rearm_idle);
}

TEST(VrOrchGate, ReuseIdleNeedsCleanRecentStandby) {
  // 太久以前的 standby（閒置關閉被擋住才會發生）
  EXPECT_EQ(decide_ours(idle_standby(k_reuse_window_ms + 1)), ours_e::restart);
  // 不是上一場乾淨收場的那個 SteamVR（行程換過、上一場沒到 ACTIVE、上一場以錯誤結束）
  auto in = idle_standby();
  in.clean_standby = false;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
  // 這個 SteamVR 已經試過一次沿用而失敗：直接重啟，不再試
  in = idle_standby();
  in.idle_rearm_failed = true;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
  // force：照舊重啟
  in = idle_standby();
  in.force = true;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
}

TEST(VrOrchGate, ExistingRulesUnchanged) {
  // K20 參數不同一律重啟（遊戲在跑、沒 force 時呼叫端回 restart-required）
  auto in = idle_standby();
  in.params_differ = true;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
  in.hmd_presenting = true;
  in.game_running = true;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
  // HMD 還在 Present：直接用（force 也一樣，原本的行為）
  in = {};
  in.hmd_presenting = true;
  EXPECT_EQ(decide_ours(in), ours_e::reuse);
  in.force = true;
  EXPECT_EQ(decide_ours(in), ours_e::reuse);
  // §VR-REARM：遊戲還在跑（不看 standby 紀錄）
  in = {};
  in.game_running = true;
  EXPECT_EQ(decide_ours(in), ours_e::rearm_game);
  in.idle_rearm_failed = true;
  EXPECT_EQ(decide_ours(in), ours_e::rearm_game);
  in.force = true;
  EXPECT_EQ(decide_ours(in), ours_e::restart);
  // 沒有 standby 紀錄、沒有遊戲：照舊重啟
  in = {};
  EXPECT_EQ(decide_ours(in), ours_e::restart);
}

TEST(VrOrchGate, WaitExitingSteamVrOnlyWhenOursOrExiting) {
  // 沒在跑：不需等待
  EXPECT_FALSE(should_wait_exiting_steamvr({false, false, true, true}));
  // 已有活躍場次：不需當成正在退出等待
  EXPECT_FALSE(should_wait_exiting_steamvr({true, true, true, false}));
  // 使用者自己的 SteamVR（非我們啟動且未退出）：絕不等待（也不殺）
  EXPECT_FALSE(should_wait_exiting_steamvr({true, false, false, false}));
  // 由我們啟動且目前無活躍場次（例如閒置關閉剛斷開 driver）：應先等待最多 20 s
  EXPECT_TRUE(should_wait_exiting_steamvr({true, false, true, false}));
  // 正在退出中且無活躍場次：應先等待最多 20 s
  EXPECT_TRUE(should_wait_exiting_steamvr({true, false, false, true}));
  EXPECT_TRUE(should_wait_exiting_steamvr({true, false, true, true}));
}
