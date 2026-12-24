/**
 * @file tests/unit/test_vr_steam_relaunch.cpp
 * @brief §VR-RELAUNCH-DIAG：上一場 Steam 遊戲還沒真正結束時等它、送出後沒接上的診斷（src/vr/vr_steam_relaunch.h）。
 *
 * 只用標準函式庫與 gtest，可直接單獨編譯。時間一律用假的。
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "src/vr/vr_steam_relaunch.h"
#include "src/vr/vr_steam_update.h"

using namespace vr::steam_relaunch;

TEST(VrSteamRelaunch, NoEvidenceSendsImmediately) {
  EXPECT_EQ(previous_action(false, false, false, 0), previous_action_e::send);
}

TEST(VrSteamRelaunch, WaitsForPreviousRunToClearInContentLog) {
  EXPECT_EQ(previous_action(true, false, false, 0), previous_action_e::wait);
  EXPECT_EQ(previous_action(true, false, false, k_previous_exit_wait_ms - 1), previous_action_e::wait);
  // 到上限還在：不送，避免被 Steam 忽略或開兩份
  EXPECT_EQ(previous_action(true, false, false, k_previous_exit_wait_ms), previous_action_e::give_up);
  EXPECT_EQ(previous_action(true, false, false, k_previous_exit_wait_ms + 1000), previous_action_e::give_up);
  // 清掉了就照舊送出
  EXPECT_EQ(previous_action(false, false, false, 500), previous_action_e::send);
}

TEST(VrSteamRelaunch, AnAlreadyRunningProcessKeepsTheOldBehavior) {
  // 使用者自己開著的遊戲（pre_running）：不可以因為 content_log 的旗標而多等
  EXPECT_EQ(previous_action(true, true, false, 0), previous_action_e::send);
  EXPECT_EQ(previous_action(true, true, false, k_previous_exit_wait_ms), previous_action_e::send);
}

TEST(VrSteamRelaunch, StopEndsTheWaitImmediately) {
  EXPECT_EQ(previous_action(true, false, true, 0), previous_action_e::stopped);
  EXPECT_EQ(previous_action(true, false, true, k_previous_exit_wait_ms), previous_action_e::stopped);
  EXPECT_EQ(previous_action(false, false, true, 0), previous_action_e::stopped);
}

TEST(VrSteamUpdateAppRunning, TracksAppRunningFlagFromStateChangedLine) {
  vr::steam_update::tracker_t t(488310);
  EXPECT_FALSE(t.seen());
  EXPECT_FALSE(t.app_running());
  EXPECT_FALSE(t.installed());

  // repo 既有的 state changed 格式（同一款遊戲的旗標清單）
  t.feed("[2026-12-24 18:46:57] AppID 488310 state changed : Fully Installed,App Running,");
  EXPECT_TRUE(t.seen());
  EXPECT_TRUE(t.app_running());
  EXPECT_TRUE(t.installed());
  EXPECT_FALSE(t.pending());

  // 別的遊戲或不是 state changed 的行都不算
  t.feed("[2026-12-24 18:47:00] AppID 999999 state changed : Fully Installed,");
  EXPECT_TRUE(t.app_running());
  t.feed("[2026-12-24 18:47:00] AppID 488310 App update changed : None");
  EXPECT_TRUE(t.app_running());

  // 同款關閉後：同一種 state changed 行，只是沒有 App Running 了
  t.feed("[2026-12-24 18:47:02] AppID 488310 state changed : Fully Installed,");
  EXPECT_TRUE(t.seen());
  EXPECT_FALSE(t.app_running());
  EXPECT_TRUE(t.installed());
}

TEST(VrSteamUpdateAppRunning, RealUpdateSampleDoesNotLookLikeAppRunning) {
  vr::steam_update::tracker_t t(488310);
  t.feed("[2026-12-24 18:46:09] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,");
  EXPECT_TRUE(t.seen());
  EXPECT_FALSE(t.app_running());
  EXPECT_TRUE(t.pending());
  EXPECT_TRUE(t.installed());
  t.feed("[2026-12-24 18:46:57] AppID 488310 state changed : Fully Installed,");
  EXPECT_FALSE(t.pending());
  EXPECT_FALSE(t.app_running());
  EXPECT_TRUE(t.done());
}

TEST(VrSteamRelaunchDiag, ClassifiesTheObservableCause) {
  diag_input_t d;
  d.appid = 488310;

  d.connected = true;
  EXPECT_EQ(classify(d), reason_e::connected);
  d.connected = false;

  d.game_seen = true;
  d.running_now = true;
  EXPECT_EQ(classify(d), reason_e::game_running_no_runtime);

  d.running_now = false;
  EXPECT_EQ(classify(d), reason_e::game_exited);

  d = {};
  d.content_app_running = true;
  EXPECT_EQ(classify(d), reason_e::previous_still_running);

  d = {};
  d.steam_restarted = true;
  EXPECT_EQ(classify(d), reason_e::steam_restarted);

  d = {};
  d.dialog_seen = true;
  d.dialog = "ShowEula extra/field";
  EXPECT_EQ(classify(d), reason_e::host_dialog);

  d = {};
  d.update_in_progress = true;
  EXPECT_EQ(classify(d), reason_e::game_updating);

  d = {};
  d.content_update_pending = true;
  EXPECT_EQ(classify(d), reason_e::game_updating);

  d = {};
  d.steam_busy = true;
  d.busy = "ProcessingShaderCache";
  EXPECT_EQ(classify(d), reason_e::steam_busy);

  d = {};
  d.app_seen = true;
  EXPECT_EQ(classify(d), reason_e::steam_reacted_no_process);

  d = {};
  d.prev_running_at_launch = true;
  EXPECT_EQ(classify(d), reason_e::previous_was_running);

  d = {};
  EXPECT_EQ(classify(d), reason_e::no_steam_reaction);
}

TEST(VrSteamRelaunchDiag, FormatsStableSafeLine) {
  diag_input_t d;
  d.appid = 617290;
  d.elapsed_ms = 46000;
  d.stopped = true;
  d.dialog_seen = true;
  d.dialog = "ShowEula extra/field";
  d.busy = "SynchronizingCloud pending";
  d.prev_running_at_launch = true;
  d.content_seen = true;
  d.content_installed = true;
  const std::string line = format_diag(d);
  EXPECT_EQ(line.rfind("[VIPLE-VR-LAUNCH-DIAG] appid=617290 why=host-dialog elapsedMs=46000 stopped=1", 0), 0u);
  EXPECT_NE(line.find(" dialog=ShowEula "), std::string::npos) << line;
  EXPECT_EQ(line.find("extra"), std::string::npos) << line;
  EXPECT_EQ(line.find("\\\\"), std::string::npos) << line;
  EXPECT_NE(line.find(" busy=SynchronizingCloud "), std::string::npos) << line;
  EXPECT_NE(line.find(" prevRunningAtLaunch=1 contentSeen=1 contentRunning=0 contentUpdatePending=0 contentUpdateRunning=0 contentInstalled=1"), std::string::npos)
    << line;

  diag_input_t none;
  const std::string empty = format_diag(none);
  EXPECT_NE(empty.find("why=no-steam-reaction"), std::string::npos) << empty;
  EXPECT_NE(empty.find(" task=- steamRestarted=0 dialogSeen=0 dialog=-"), std::string::npos) << empty;
  EXPECT_EQ(empty.find('\n'), std::string::npos);
}

// 兩台主機的真實行：開著、結束、以及 Steam 當掉後重新啟動
TEST(VrSteamRelaunch, RealLinesClearOnExitAndOnSteamStart) {
  vr::steam_update::tracker_t t(488310);
  t.feed("[2026-12-24 19:30:55] AppID 488310 state changed : Fully Installed,App Running,");
  EXPECT_TRUE(t.app_running());
  t.feed("[2026-12-24 19:31:40] AppID 488310 state changed : Fully Installed,");
  EXPECT_FALSE(t.app_running());
  t.feed("[2026-12-24 19:32:36] AppID 488310 state changed : Fully Installed,App Running,");
  t.feed("[2026-12-24 19:40:00] Client version: 1797911173");
  EXPECT_FALSE(t.app_running());
  EXPECT_TRUE(t.installed());
}

// 等更新時 Steam 重新啟動又不再碰這款：不可以被舊的 Update Running 拖到總上限
TEST(VrSteamRelaunch, SteamRestartStopsCountingTheOldUpdateAsRunning) {
  vr::steam_update::tracker_t t(488310);
  t.feed("[2026-12-24 18:46:14] AppID 488310 state changed : Update Required,Fully Installed,Update Queued,Update Running,Update Started,");
  ASSERT_TRUE(t.running());
  t.feed("[2026-12-24 18:47:00] Client version: 1797911173");
  EXPECT_FALSE(t.running());
  EXPECT_TRUE(t.pending());
  EXPECT_FALSE(t.done());
}
