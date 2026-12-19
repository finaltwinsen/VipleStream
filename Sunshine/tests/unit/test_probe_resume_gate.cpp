/**
 * @file tests/unit/test_probe_resume_gate.cpp
 * @brief §PROBE-SLEEP：編碼器探測撞上系統睡眠時的判斷規則。
 */
#include "../tests_common.h"

#include <src/probe_resume_gate.h>

namespace rg = video::probe_resume;

// 沒有睡過、也不是剛醒來：不等、不重來，行為照舊
TEST(ProbeResumeGate, NormalLaunchIsNeverInterrupted) {
  EXPECT_FALSE(rg::interrupted(0, -1));
  EXPECT_FALSE(rg::interrupted(0, rg::k_recent_wake_ms));
  EXPECT_FALSE(rg::interrupted(0, 840000));
  // 兩個計時器相減的誤差（正負都有）不可以當成睡過
  EXPECT_FALSE(rg::interrupted(32, -1));
  EXPECT_FALSE(rg::interrupted(-32, -1));
  EXPECT_FALSE(rg::redo_full(true, 0, false));
  EXPECT_FALSE(rg::redo_full(true, 32, false));
}

// 2026-12-20 的實例：探測期間睡了 24 秒
TEST(ProbeResumeGate, SleepDuringTheProbe) {
  EXPECT_TRUE(rg::interrupted(24328, 400));
  // 問不到上次醒來的時間，光靠睡了多久也認得出來
  EXPECT_TRUE(rg::interrupted(24328, -1));
}

// /launch 在醒來之後才到（網路喚醒後馬上連線）：期間沒有睡，但顯示器可能還沒回來
TEST(ProbeResumeGate, LaunchRightAfterWake) {
  EXPECT_TRUE(rg::interrupted(0, 0));
  EXPECT_TRUE(rg::interrupted(0, rg::k_recent_wake_ms - 1));
}

TEST(ProbeResumeGate, WaitStopsWhenReadyOrOutOfBudget) {
  constexpr auto budget = rg::k_max_wait_ms;
  EXPECT_EQ(rg::next(true, 0, budget), rg::wait_e::ready);
  EXPECT_EQ(rg::next(false, 0, budget), rg::wait_e::again);
  EXPECT_EQ(rg::next(false, budget - 1, budget), rg::wait_e::again);
  EXPECT_EQ(rg::next(false, budget, budget), rg::wait_e::give_up);
  // 最後一刻才回來也算數
  EXPECT_EQ(rg::next(true, budget + 1, budget), rg::wait_e::ready);
  // 額度前面就用完了：只看一次，不再等
  EXPECT_EQ(rg::next(false, 0, 0), rg::wait_e::give_up);
  EXPECT_EQ(rg::next(true, 0, 0), rg::wait_e::ready);
}

TEST(ProbeResumeGate, FullProbeIsRedoneOnlyOnceAndOnlyAfterSleep) {
  EXPECT_TRUE(rg::redo_full(true, 24328, false));
  EXPECT_FALSE(rg::redo_full(true, 24328, true));
  // 沿用快取（已經在目前的顯示器上驗過）不必重來
  EXPECT_FALSE(rg::redo_full(false, 24328, false));
}
