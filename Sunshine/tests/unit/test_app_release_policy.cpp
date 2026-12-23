/**
 * @file tests/unit/test_app_release_policy.cpp
 * @brief §IDLE-KEEP-STEAM：閒置看門狗放掉場次的方式、/cancel 對無主 Steam 遊戲的處理、
 *        §RESUME-CLAIM：/resume 接回無主場次時設擁有者（src/app_release_policy.h）。
 *
 * 這個檔刻意不 include ../tests_common.h：受測的標頭只用標準函式庫，可以脫離整個 server 單獨編譯。
 */
#include <gtest/gtest.h>

#include <src/app_release_policy.h>

using proc::cancel_action;
using proc::cancel_e;
using proc::idle_release_action;
using proc::idle_release_e;
using proc::resume_action;
using proc::resume_claims_owner;
using proc::resume_e;

// 2026-12-06 實測的情境：REMNANT（Steam）串流中 client 被結束，約 1 分半後閒置看門狗清場，遊戲還開著
TEST(AppReleasePolicy, IdleKeepsRunningSteamGame) {
  EXPECT_EQ(idle_release_action(true, false, true), idle_release_e::keep_app);
}

// Steam 遊戲已經不在（或還在等上一次關完、還沒啟動）：照 §M.2 整個收掉，不然 serverinfo 一直回 BUSY
TEST(AppReleasePolicy, IdleTerminatesWhenSteamGameGone) {
  EXPECT_EQ(idle_release_action(true, false, false), idle_release_e::terminate);
}

// 一般 app 的行程在 Job Object 裡，terminate() 本來就關得到：行為不變
TEST(AppReleasePolicy, IdleTerminatesNonSteamApps) {
  EXPECT_EQ(idle_release_action(false, false, true), idle_release_e::terminate);
  EXPECT_EQ(idle_release_action(false, false, false), idle_release_e::terminate);
}

// PCVR 的 running() 看編排器，維持原本的處理
TEST(AppReleasePolicy, IdleTerminatesPcvr) {
  EXPECT_EQ(idle_release_action(true, true, true), idle_release_e::terminate);
  EXPECT_EQ(idle_release_action(true, true, false), idle_release_e::terminate);
}

TEST(AppReleasePolicy, CancelNothingRunning) {
  for (int m = 0; m < 8; ++m) {
    EXPECT_EQ(cancel_action(false, m & 1, m & 2, m & 4), cancel_e::leave);
  }
}

// 擁有者自己結束：Steam 遊戲也要關
TEST(AppReleasePolicy, CancelByOwnerQuits) {
  EXPECT_EQ(cancel_action(true, true, false, true), cancel_e::quit_game);
  EXPECT_EQ(cancel_action(true, true, false, false), cancel_e::quit_game);
}

// 閒置看門狗放掉擁有者之後的「結束」：原本走 detach()，遊戲留在 host 上
TEST(AppReleasePolicy, CancelOrphanSteamQuits) {
  EXPECT_EQ(cancel_action(true, false, true, true), cancel_e::quit_game);
  EXPECT_EQ(cancel_action(true, false, true, false), cancel_e::quit_game);
}

// 管理者接手別人進行中的 Steam 遊戲：維持 soft detach（遊戲留給原本的人）；一般 app 照舊 terminate
TEST(AppReleasePolicy, CancelByAdminOfOwnedSteamDetaches) {
  EXPECT_EQ(cancel_action(true, false, false, true), cancel_e::soft_detach);
  EXPECT_EQ(cancel_action(true, false, false, false), cancel_e::quit_game);
}

// §RESUME-CLAIM：2.0.450 實測 /resume 接回孤兒後 SessionOwnedByCaller=0、整場無主
TEST(AppReleasePolicy, ResumeOrphanClaimsOwner) {
  EXPECT_TRUE(resume_claims_owner(true, true));
}

// 沒有配對身分的呼叫（relay 代打）不設，維持無主
TEST(AppReleasePolicy, ResumeOrphanByUnknownCallerStaysOrphan) {
  EXPECT_FALSE(resume_claims_owner(true, false));
}

// 已經有擁有者（擁有者自己、或管理者接回別人的場次）：擁有者不變
TEST(AppReleasePolicy, ResumeOwnedKeepsOwner) {
  EXPECT_FALSE(resume_claims_owner(false, true));
  EXPECT_FALSE(resume_claims_owner(false, false));
}

// §RESUME-TAKEOVER：別人的場次，確認接手才放行；沒有配對身分的不行
TEST(AppReleasePolicy, ResumeTakeover) {
  EXPECT_EQ(resume_action(false, false, false, false, true), resume_e::deny);
  EXPECT_EQ(resume_action(false, false, false, true, true), resume_e::take_over);
  EXPECT_EQ(resume_action(false, false, false, true, false), resume_e::deny);
  // 管理者不帶 takeover：照舊一起看，不搶；帶了就是接手
  EXPECT_EQ(resume_action(false, false, true, false, true), resume_e::allow);
  EXPECT_EQ(resume_action(false, false, true, true, true), resume_e::take_over);
}

// 自己的、無主的：帶不帶 takeover 都一樣直接接回，不必斷開誰
TEST(AppReleasePolicy, ResumeOwnOrOrphanIgnoresTakeover) {
  for (const bool takeover : {false, true}) {
    EXPECT_EQ(resume_action(false, true, false, takeover, true), resume_e::allow);
    EXPECT_EQ(resume_action(true, false, false, takeover, true), resume_e::allow);
    EXPECT_EQ(resume_action(true, false, false, takeover, false), resume_e::allow);
  }
}

// 編譯期也算得出來（constexpr）
static_assert(idle_release_action(true, false, true) == idle_release_e::keep_app);
static_assert(cancel_action(true, false, true, true) == cancel_e::quit_game);
static_assert(resume_claims_owner(true, true));
