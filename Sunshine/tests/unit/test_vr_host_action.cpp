/**
 * @file tests/unit/test_vr_host_action.cpp
 * @brief Test src/vr/vr_host_action.h 的 ShowInterstitials 寬限時間與 Steam 啟動錯誤（Failed／AppError）偵測。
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
