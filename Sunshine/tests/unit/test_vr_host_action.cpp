/**
 * @file tests/unit/test_vr_host_action.cpp
 * @brief Test src/vr/vr_host_action.h 的 ShowInterstitials 寬限時間、Steam 啟動錯誤（Failed／AppError）與雲端存檔對話框偵測。
 */
// test imports
#include "../tests_common.h"

// local imports
#include <src/vr/vr_host_action.h>

using namespace vr::host_action;
using kind = event_t::kind_e;

TEST(VrHostAction, ShowInterstitialsUsesEightSecondGrace) {
  EXPECT_EQ(grace_for_task("ShowEula"), k_grace_ms);
  EXPECT_EQ(grace_for_task("ShowInterstitials"), k_interstitial_grace_ms);
  EXPECT_EQ(k_interstitial_grace_ms, 8000);

  // Premium Bowling 實例：ShowInterstitials 約 2～3 秒才 continues，不可誤判成要使用者處理
  {
    detector_t d(898580);
    EXPECT_EQ(d.feed("[2026-12-10 13:54:08] GameAction [AppID 898580, ActionID 1] : LaunchApp waiting for user response to ShowInterstitials \"\"", 0).kind, kind::none);
    EXPECT_EQ(d.tick(2000).kind, kind::none);
    EXPECT_EQ(d.tick(3000).kind, kind::none);
    EXPECT_EQ(d.tick(7999).kind, kind::none);
    EXPECT_EQ(d.feed("[2026-12-10 13:54:11] GameAction [AppID 898580, ActionID 1] : LaunchApp continues with user response \"ShowInterstitials\"", 3200).kind, kind::none);
    EXPECT_FALSE(d.waiting_reported());
  }

  // 真的超過 8 秒沒繼續才判為 needs_user
  {
    detector_t d(898580);
    d.feed("GameAction [AppID 898580, ActionID 2] : LaunchApp waiting for user response to ShowInterstitials \"\"", 0);
    EXPECT_EQ(d.tick(7999).kind, kind::none);
    const auto ev = d.tick(8000);
    EXPECT_EQ(ev.kind, kind::needs_user);
    EXPECT_EQ(ev.task, "ShowInterstitials");
    EXPECT_EQ(ev.action, 2u);
  }

  // ShowEula 等其他對話框仍維持 2 秒寬限
  {
    detector_t d(488310);
    d.feed("GameAction [AppID 488310, ActionID 1] : LaunchApp waiting for user response to ShowEula \"\"", 0);
    EXPECT_EQ(d.tick(1999).kind, kind::none);
    const auto ev = d.tick(2000);
    EXPECT_EQ(ev.kind, kind::needs_user);
    EXPECT_EQ(ev.task, "ShowEula");
  }
}

TEST(VrHostAction, DetectsSteamLaunchFailedAndAppError) {
  // LaunchApp changed task to Failed with "AppError"
  {
    detector_t d(2897700);
    const auto p = parse_line("[2026-12-10 15:08:45] GameAction [AppID 2897700, ActionID 1] : LaunchApp changed task to Failed with \"AppError\"");
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::failed);
    EXPECT_EQ(p->task, "AppError");

    const auto ev = d.feed("[2026-12-10 15:08:45] GameAction [AppID 2897700, ActionID 1] : LaunchApp changed task to Failed with \"AppError\"", 100);
    EXPECT_EQ(ev.kind, kind::launch_failed);
    EXPECT_EQ(ev.task, "AppError");
  }

  // LaunchApp failed with AppError "..."
  {
    detector_t d(2897700);
    const auto ev = d.feed("GameAction [AppID 2897700, ActionID 2] : LaunchApp failed with AppError \"Missing executable\"", 200);
    EXPECT_EQ(ev.kind, kind::launch_failed);
    EXPECT_NE(ev.task.find("AppError"), std::string::npos);
    EXPECT_NE(ev.task.find("Missing executable"), std::string::npos);
  }

  // 別款遊戲的 Failed 不影響這個 detector
  {
    detector_t d(2897700);
    EXPECT_EQ(d.feed("GameAction [AppID 999999, ActionID 1] : LaunchApp changed task to Failed with \"AppError\"", 100).kind, kind::none);
  }
}

TEST(VrHostAction, CloudConflictDialogNeedsUser) {
  // §VR-HOLD-CLOUD-1214：host 實例（Tiny Flock）。SynchronizingCloud 本來是 Steam 自己會跑完的步驟，
  // 但引號裡帶了 pendingcloudsessions＝跳出「別台裝置還有沒結束的雲端存檔」對話框，要使用者到主機上回答。
  {
    const auto p = parse_line("[2026-12-14 20:15:05] GameAction [AppID 3133010, ActionID 174] : LaunchApp waiting for user response to SynchronizingCloud \"pendingcloudsessions\"");
    ASSERT_TRUE(p);
    EXPECT_EQ(p->kind, line_kind_e::waiting);
    EXPECT_EQ(p->task, "SynchronizingCloud");
    EXPECT_EQ(p->detail, "pendingcloudsessions");

    detector_t d(3133010);
    d.feed("[2026-12-14 20:15:05] GameAction [AppID 3133010, ActionID 174] : LaunchApp waiting for user response to SynchronizingCloud \"pendingcloudsessions\"", 0);
    EXPECT_EQ(d.tick(1999).kind, kind::none);
    const auto ev = d.tick(2000);
    EXPECT_EQ(ev.kind, kind::needs_user);
    EXPECT_EQ(ev.task, "SynchronizingCloud_pendingcloudsessions");
    EXPECT_FALSE(d.steam_busy());
    // 使用者在主機上回答之後，照一般對話框回報回答了
    EXPECT_EQ(d.feed("GameAction [AppID 3133010, ActionID 174] : LaunchApp continues with user response \"SynchronizingCloud\"", 9000).kind, kind::user_responded);
  }

  // 同步失敗的對話框（CachyOS 實例）也一樣
  {
    detector_t d(3133010);
    d.feed("GameAction [AppID 3133010, ActionID 2] : LaunchApp waiting for user response to SynchronizingCloud \"syncfailed\"", 0);
    EXPECT_EQ(d.tick(2000).kind, kind::needs_user);
  }

  // 引號裡是空的＝Steam 自己在同步，照舊當成忙碌、不請使用者
  {
    detector_t d(3133010);
    const auto p = parse_line("GameAction [AppID 3133010, ActionID 3] : LaunchApp waiting for user response to SynchronizingCloud \"\"");
    ASSERT_TRUE(p);
    EXPECT_TRUE(p->detail.empty());
    d.feed("GameAction [AppID 3133010, ActionID 3] : LaunchApp waiting for user response to SynchronizingCloud \"\"", 0);
    EXPECT_EQ(d.tick(2000).kind, kind::steam_busy);
    EXPECT_TRUE(d.steam_busy());
  }
}

TEST(VrHostAction, LaunchTrackRealProcessingShaderCacheLog) {
  // 2026-12-20 Linux 主機真實 console_log（場次在 ProcessingShaderCache 期間結束，9 秒後 Steam 繼續啟動）
  const char *k_real[] = {
    "[2026-12-20 16:47:21] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"",
    "[2026-12-20 16:47:21] GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ProcessingShaderCache \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to SiteLicenseSeatCheckout with \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to DelayLaunch with \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to CreatingProcess with \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to CreatingProcess \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp continues with user response \"CreatingProcess\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to WaitingGameWindow with \"\"",
    "[2026-12-20 16:48:56] GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Completed with \"\"",
  };
  launch_track_t track(242760);
  EXPECT_EQ(track.state(), launch_state_e::none);

  for (size_t i = 0; i < 8; ++i) {
    const auto p = parse_line(k_real[i]);
    ASSERT_TRUE(p);
    track.feed(*p, static_cast<int64_t>(i * 1000));
    EXPECT_EQ(track.action(), 2u);
    EXPECT_EQ(track.state(), launch_state_e::pending) << "line " << i;
  }
  const auto done = parse_line(k_real[8]);
  ASSERT_TRUE(done);
  track.feed(*done, 9000);
  EXPECT_EQ(track.state(), launch_state_e::done);
  EXPECT_EQ(track.task(), "Completed");

  // Failed 與帶細節的自動步驟
  const auto failed = parse_line("GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Failed with \"AppError\"");
  ASSERT_TRUE(failed);
  track.feed(*failed, 10000);
  EXPECT_EQ(track.state(), launch_state_e::done);

  const auto cloud_dlg = parse_line("GameAction [AppID 242760, ActionID 3] : LaunchApp waiting for user response to SynchronizingCloud \"syncfailed\"");
  ASSERT_TRUE(cloud_dlg);
  track.feed(*cloud_dlg, 11000);
  EXPECT_EQ(track.action(), 3u);
  EXPECT_EQ(track.state(), launch_state_e::asking);
  EXPECT_EQ(track.asking_since_ms(), 11000);

  // 別款遊戲的行會被忽略
  const auto other = parse_line("GameAction [AppID 999999, ActionID 9] : LaunchApp changed task to Completed with \"\"");
  ASSERT_TRUE(other);
  track.feed(*other, 12000);
  EXPECT_EQ(track.action(), 3u);
  EXPECT_EQ(track.state(), launch_state_e::asking);
}

TEST(VrHostAction, LeftoverLaunchLifecycle) {
  auto feed_line = [](launch_track_t &track, const char *line, int64_t t) {
    const auto p = parse_line(line);
    ASSERT_TRUE(p);
    track.feed(*p, t);
  };

  // 行程在第 9 秒出現 → stop_game；停掉後 3 秒（第 12 秒）又出現 → 再 stop_game；之後 10 秒沒有 → stopped
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ProcessingShaderCache \"\"", 0);
    leftover_t lo(242760, 2, 0);
    EXPECT_EQ(lo.tick(track, false, 8000).action, leftover_action_e::wait);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to CreatingProcess with \"\"", 8900);
    auto r = lo.tick(track, true, 9000);
    EXPECT_EQ(r.action, leftover_action_e::stop_game);
    lo.note_stopped(9000);
    EXPECT_EQ(lo.tick(track, false, 11000).action, leftover_action_e::wait);
    r = lo.tick(track, true, 12000);
    EXPECT_EQ(r.action, leftover_action_e::stop_game);
    lo.note_stopped(12000);
    EXPECT_EQ(lo.tick(track, false, 21999).action, leftover_action_e::wait);
    r = lo.tick(track, false, 22000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "stopped");
  }

  // Steam 還沒走到開行程那一步：遊戲資料夾裡的行程是安裝腳本（DirectX、VC++）或使用者自己開的工具，不可以停
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to RunningInstallScript with \"\"", 0);
    leftover_t lo(242760, 2, 0);
    EXPECT_EQ(lo.tick(track, true, 1000).action, leftover_action_e::wait);
    EXPECT_FALSE(track.launching());
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ShowInterstitials with \"\"", 2000);
    EXPECT_TRUE(track.launching());
    EXPECT_FALSE(track.process_created());
    EXPECT_EQ(lo.tick(track, true, 2000).action, leftover_action_e::wait);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to CreatingProcess with \"\"", 3000);
    EXPECT_TRUE(track.process_created());
    EXPECT_EQ(lo.tick(track, true, 3000).action, leftover_action_e::stop_game);
  }

  // Steam 重開：ActionID 重新從 1 編號，同號也不是我們那一次 → 放棄，就算已經有行程
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 1] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 1, 0);
    EXPECT_FALSE(is_steam_start_line("[2026-12-18 13:22:49] System startup time: 3.58 seconds"));
    EXPECT_FALSE(is_steam_start_line("[2026-12-18 13:22:49] chat: what is \"Client version: 5\""));
    ASSERT_TRUE(is_steam_start_line("[2026-12-18 13:22:45] Client version: 1797451042"));
    track.note_steam_restart();
    feed_line(track, "GameAction [AppID 242760, ActionID 1] : LaunchApp changed task to CreatingProcess with \"\"", 9000);
    const auto r = lo.tick(track, true, 9000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "steam restarted");
    track.reset(242760);
    EXPECT_FALSE(track.steam_restarted());
    EXPECT_FALSE(track.process_created());
  }

  // 別的 ActionID → started again（就算同時有行程也不可以停）
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 2, 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 3] : LaunchApp changed task to CreatingProcess with \"\"", 5000);
    const auto r = lo.tick(track, true, 5000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "started again");
  }

  // ShowEula 等 2 秒 → dialog
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 2, 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ShowEula \"\"", 1000);
    EXPECT_EQ(lo.tick(track, false, 2999).action, leftover_action_e::wait);
    const auto r = lo.tick(track, false, 3000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "dialog");
  }

  // ShowInterstitials 1 秒內 continues 不算對話框；真的超過 8 秒沒 continues 才放棄
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 2, 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ShowInterstitials \"\"", 1000);
    EXPECT_EQ(lo.tick(track, false, 1500).action, leftover_action_e::wait);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp continues with user response \"ShowInterstitials\"", 2000);
    EXPECT_EQ(lo.tick(track, false, 15000).action, leftover_action_e::wait);

    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ShowInterstitials \"\"", 20000);
    EXPECT_EQ(lo.tick(track, false, 27999).action, leftover_action_e::wait);
    const auto r = lo.tick(track, false, 28000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "dialog");
  }

  // done 之後 10 秒沒有行程 → finished
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 2, 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Completed with \"\"", 5000);
    EXPECT_EQ(lo.tick(track, false, 14999).action, leftover_action_e::wait);
    const auto r = lo.tick(track, false, 15000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "finished");
  }

  // 停過一次行程後，就算已經 done 也要等停掉後滿 10 秒（不可提前回 finished）
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Completed with \"\"", 1000);
    leftover_t lo(242760, 2, 0);
    EXPECT_EQ(lo.tick(track, true, 12000).action, leftover_action_e::stop_game);
    lo.note_stopped(12000);
    EXPECT_EQ(lo.tick(track, false, 21000).action, leftover_action_e::wait);
    const auto r = lo.tick(track, false, 22000);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "stopped");
  }

  // 從開始監看算滿 20 分鐘 → timeout
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    leftover_t lo(242760, 2, 1000);
    EXPECT_EQ(lo.tick(track, false, 1000 + k_leftover_max_ms - 1).action, leftover_action_e::wait);
    const auto r = lo.tick(track, false, 1000 + k_leftover_max_ms);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "timeout");
  }

  // 行程關不掉（每一輪都還看得到）：照樣在 20 分鐘收掉，不可以永遠停下去
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to CreatingProcess with \"\"", 0);
    leftover_t lo(242760, 2, 1000);
    EXPECT_EQ(lo.tick(track, true, 2000).action, leftover_action_e::stop_game);
    lo.note_stopped(2000);
    EXPECT_EQ(lo.tick(track, true, 1000 + k_leftover_max_ms - 1).action, leftover_action_e::stop_game);
    const auto r = lo.tick(track, true, 1000 + k_leftover_max_ms);
    EXPECT_EQ(r.action, leftover_action_e::give_up);
    EXPECT_STREQ(r.reason, "timeout");
  }
}

TEST(VrHostAction, LeftoverOnlyWatchesOurOwnLaunch) {
  auto feed_line = [](launch_track_t &track, const char *line, int64_t t) {
    const auto p = parse_line(line);
    ASSERT_TRUE(p);
    track.feed(*p, t);
  };
  const char *k_ours = "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"";
  const char *k_theirs = "GameAction [AppID 242760, ActionID 3] : LaunchApp changed task to ProcessingShaderCache with \"\"";

  // 還沒看過任何一行：不看（Steam 可能根本沒收到）
  {
    launch_track_t track(242760);
    EXPECT_EQ(track.actions_seen(), 0);
    EXPECT_FALSE(leftover_should_watch(track, 1));
  }
  // 我們送了一次、只看到一次啟動、還在準備：看
  {
    launch_track_t track(242760);
    feed_line(track, k_ours, 0);
    feed_line(track, k_ours, 500);
    EXPECT_EQ(track.actions_seen(), 1);
    EXPECT_TRUE(leftover_should_watch(track, 1));
    EXPECT_FALSE(leftover_should_watch(track, 0));  // 這一場沒有送出過啟動
  }
  // 場次中主機前的人取消了我們那一次、自己按開始：ActionID 換了，最後記到的是他的 → 不看
  {
    launch_track_t track(242760);
    feed_line(track, k_ours, 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Failed with \"\"", 3000);
    feed_line(track, k_theirs, 5000);
    EXPECT_EQ(track.action(), 3u);
    EXPECT_EQ(track.actions_seen(), 2);
    EXPECT_FALSE(leftover_should_watch(track, 1));
    // 接受授權之後我們自己重送過一次（送出次數 2）：兩次都是我們的
    EXPECT_TRUE(leftover_should_watch(track, 2));
  }
  // 別款遊戲的行不算
  {
    launch_track_t track(242760);
    feed_line(track, k_ours, 0);
    feed_line(track, "GameAction [AppID 999999, ActionID 9] : LaunchApp changed task to ProcessingShaderCache with \"\"", 100);
    EXPECT_EQ(track.actions_seen(), 1);
    EXPECT_TRUE(leftover_should_watch(track, 1));
  }
  // 已經結束、在等使用者回答、Steam 重開過：都不看
  {
    launch_track_t track(242760);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to Completed with \"\"", 0);
    EXPECT_FALSE(leftover_should_watch(track, 1));
    track.reset(242760);
    EXPECT_EQ(track.actions_seen(), 0);
    feed_line(track, "GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ShowEula \"\"", 0);
    EXPECT_FALSE(leftover_should_watch(track, 1));
    track.reset(242760);
    feed_line(track, k_ours, 0);
    track.note_steam_restart();
    EXPECT_TRUE(track.steam_restarted());
    EXPECT_FALSE(leftover_should_watch(track, 1));
  }
  // Steam 沒在跑、被這一次啟動順便帶起來：它的開機行排在我們那一次的第一行之前，不算「重開」，照樣要看
  {
    launch_track_t track(242760);
    EXPECT_TRUE(is_steam_start_line("[2026-12-20 20:15:01] Client version: 1766451605"));
    track.note_steam_restart();
    EXPECT_FALSE(track.steam_restarted());
    feed_line(track, k_ours, 9000);
    EXPECT_FALSE(track.steam_restarted());
    EXPECT_TRUE(leftover_should_watch(track, 1));
    // 之後 Steam 真的重開：我們那一次跟著舊的 Steam 沒了，不看
    track.note_steam_restart();
    EXPECT_TRUE(track.steam_restarted());
    EXPECT_FALSE(leftover_should_watch(track, 1));
  }
}

TEST(VrHostAction, LongAutoTaskClassification) {
  EXPECT_TRUE(is_long_auto_task("DownloadingDepots"));
  EXPECT_TRUE(is_long_auto_task("Preallocating"));
  EXPECT_TRUE(is_long_auto_task("VerifyingContent"));
  EXPECT_TRUE(is_long_auto_task("UpdatingContent"));
  EXPECT_TRUE(is_long_auto_task("ProcessingShaderCache"));
  EXPECT_TRUE(is_long_auto_task("RunningInstallScript"));
  EXPECT_FALSE(is_long_auto_task("UpdatingAppTicket"));
  EXPECT_FALSE(is_long_auto_task("CheckShaderDepotManifest"));
  EXPECT_FALSE(is_long_auto_task("SynchronizingStats"));
  EXPECT_FALSE(is_long_auto_task("ShowInterstitials"));
  EXPECT_FALSE(is_long_auto_task("CreatingProcess"));
  EXPECT_FALSE(is_long_auto_task("Completed"));

  EXPECT_EQ(steam_busy_kind("DownloadingDepots"), 1u);
  EXPECT_EQ(steam_busy_kind("Preallocating"), 1u);
  EXPECT_EQ(steam_busy_kind("VerifyingContent"), 1u);
  EXPECT_EQ(steam_busy_kind("UpdatingContent"), 1u);
  EXPECT_EQ(steam_busy_kind("ProcessingShaderCache"), 2u);
  EXPECT_EQ(steam_busy_kind("RunningInstallScript"), 2u);
  EXPECT_EQ(steam_busy_kind("SynchronizingCloud"), 2u);
}

TEST(VrHostAction, RealUpdateLogBusyFiveMinutesThenCompletes) {
  // 2026-12-12 Windows 主機真實 console_log：大更新時 DownloadingDepots 可停數分鐘
  detector_t d(488310);

  EXPECT_EQ(d.feed("[2026-12-12 09:40:19] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to CheckShaderDepotManifest with \"\"", 0).kind, kind::none);
  EXPECT_EQ(d.tick(2500).kind, kind::none);
  EXPECT_FALSE(d.steam_busy());

  EXPECT_EQ(d.feed("[2026-12-12 09:40:20] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 3000).kind, kind::none);
  // 同一 task 再寫一次不重新計時
  EXPECT_EQ(d.feed("[2026-12-12 09:40:20] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 4500).kind, kind::none);
  EXPECT_EQ(d.tick(4999).kind, kind::none);
  EXPECT_FALSE(d.steam_busy());

  const auto ev = d.tick(5000);
  EXPECT_EQ(ev.kind, kind::steam_busy);
  EXPECT_EQ(ev.task, "DownloadingDepots");
  EXPECT_EQ(ev.action, 2u);
  EXPECT_TRUE(d.steam_busy());

  // 停滿 5 分鐘：重複行與 tick 都不再回報第二次，steam_busy() 一直為真
  EXPECT_EQ(d.feed("[2026-12-12 09:42:00] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 120000).kind, kind::none);
  EXPECT_TRUE(d.steam_busy());
  EXPECT_EQ(d.tick(303000).kind, kind::none);
  EXPECT_TRUE(d.steam_busy());

  // 進入 RunningInstallScript（未滿寬限）→ 結束前一段 busy；500 ms 後轉 SynchronizingStats 恢復 false
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to RunningInstallScript with \"\"", 303000).kind, kind::none);
  EXPECT_FALSE(d.steam_busy());
  EXPECT_EQ(d.tick(303400).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to SynchronizingStats with \"\"", 303500).kind, kind::none);
  EXPECT_FALSE(d.steam_busy());

  // 後續正常流程一路到 Completed
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to ShowInterstitials with \"\"", 303600).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp waiting for user response to ShowInterstitials \"\"", 303650).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp continues with user response \"ShowInterstitials\"", 303700).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to CreatingProcess with \"\"", 303750).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp waiting for user response to CreatingProcess \"\"", 303800).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp continues with user response \"CreatingProcess\"", 303850).kind, kind::none);
  EXPECT_EQ(d.feed("[2026-12-12 09:45:23] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to Completed with \"\"", 303900).kind, kind::none);
  EXPECT_EQ(d.tick(310000).kind, kind::none);
  EXPECT_FALSE(d.steam_busy());
  EXPECT_FALSE(d.waiting_reported());
}

TEST(VrHostAction, ChangedLongTaskEdgeCases) {
  // 小更新 3 秒：超過 2 秒寬限才回報；接上 RunningInstallScript 超過 2 秒回第二次（kind=2）
  {
    detector_t d(488310);
    d.feed("GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 0);
    EXPECT_EQ(d.tick(1999).kind, kind::none);
    const auto ev1 = d.tick(2000);
    EXPECT_EQ(ev1.kind, kind::steam_busy);
    EXPECT_EQ(ev1.task, "DownloadingDepots");
    EXPECT_EQ(steam_busy_kind(ev1.task), 1u);
    EXPECT_TRUE(d.steam_busy());

    d.feed("GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to RunningInstallScript with \"\"", 3000);
    EXPECT_FALSE(d.steam_busy());
    EXPECT_EQ(d.tick(4999).kind, kind::none);
    const auto ev2 = d.tick(5000);
    EXPECT_EQ(ev2.kind, kind::steam_busy);
    EXPECT_EQ(ev2.task, "RunningInstallScript");
    EXPECT_EQ(steam_busy_kind(ev2.task), 2u);
    EXPECT_TRUE(d.steam_busy());
  }

  // UpdatingAppTicket 是瞬間步驟，不算長時間忙碌
  {
    detector_t d(488310);
    d.feed("GameAction [AppID 488310, ActionID 1] : LaunchApp changed task to UpdatingAppTicket with \"\"", 0);
    EXPECT_EQ(d.tick(5000).kind, kind::none);
    EXPECT_FALSE(d.steam_busy());
  }

  // 更新到一半 Failed：回 launch_failed 並清除 steam_busy()
  {
    detector_t d(488310);
    d.feed("GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 0);
    EXPECT_EQ(d.tick(2000).kind, kind::steam_busy);
    EXPECT_TRUE(d.steam_busy());

    const auto ev = d.feed("GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to Failed with \"Disk write failure\"", 5000);
    EXPECT_EQ(ev.kind, kind::launch_failed);
    EXPECT_FALSE(d.steam_busy());
    EXPECT_EQ(d.tick(10000).kind, kind::none);
  }

  // 換 ActionID：結束舊的 busy（非長步驟保持 false；新長步驟重新計時並以新 ActionID 回報）
  {
    detector_t d(488310);
    d.feed("GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to DownloadingDepots with \"\"", 0);
    EXPECT_EQ(d.tick(2000).kind, kind::steam_busy);
    EXPECT_TRUE(d.steam_busy());

    EXPECT_EQ(d.feed("GameAction [AppID 488310, ActionID 3] : LaunchApp changed task to CreatingProcess with \"\"", 3000).kind, kind::none);
    EXPECT_FALSE(d.steam_busy());
    EXPECT_EQ(d.tick(10000).kind, kind::none);

    d.feed("GameAction [AppID 488310, ActionID 4] : LaunchApp changed task to DownloadingDepots with \"\"", 11000);
    EXPECT_EQ(d.tick(12999).kind, kind::none);
    const auto ev = d.tick(13000);
    EXPECT_EQ(ev.kind, kind::steam_busy);
    EXPECT_EQ(ev.action, 4u);
    EXPECT_TRUE(d.steam_busy());
  }

  // changed 緊接同一步驟的 waiting：只由 pending_ 回報一次 steam_busy，不重複回報
  {
    detector_t d(242760);
    d.feed("GameAction [AppID 242760, ActionID 2] : LaunchApp changed task to ProcessingShaderCache with \"\"", 0);
    d.feed("GameAction [AppID 242760, ActionID 2] : LaunchApp waiting for user response to ProcessingShaderCache \"\"", 100);
    const auto ev = d.tick(2100);
    EXPECT_EQ(ev.kind, kind::steam_busy);
    EXPECT_EQ(ev.task, "ProcessingShaderCache");
    EXPECT_TRUE(d.steam_busy());
    EXPECT_EQ(d.tick(5000).kind, kind::none);
  }
}

// §VR-LIBRARY-LOCKED：2026-12-28 主機 console_log 的原文
TEST(VrHostAction, LibraryLockedFailureIsRecognised) {
  detector_t d(488310);
  const auto ev = d.feed("[2026-12-28 16:02:58] GameAction [AppID 488310, ActionID 42] : LaunchApp failed with AppError_33 with \"\"", 100);
  EXPECT_EQ(ev.kind, kind::launch_failed);
  EXPECT_TRUE(vr::host_action::is_library_locked_failure(ev.task));
}

TEST(VrHostAction, OtherLaunchFailuresAreNotLibraryLocked) {
  using vr::host_action::is_library_locked_failure;
  EXPECT_FALSE(is_library_locked_failure("LaunchApp failed with AppError_19 with ''"));
  EXPECT_FALSE(is_library_locked_failure("LaunchApp failed with AppError_3 with ''"));
  EXPECT_FALSE(is_library_locked_failure("LaunchApp failed with AppError_330 with ''"));
  EXPECT_FALSE(is_library_locked_failure("the game update did not finish (timeout)"));
  EXPECT_FALSE(is_library_locked_failure(""));
  EXPECT_TRUE(is_library_locked_failure("AppError_33"));
}
