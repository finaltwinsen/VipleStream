/**
 * @file tests/unit/test_steam_relaunch.cpp
 * @brief §STEAM-RELAUNCH：剛結束一款 Steam 遊戲、馬上又啟動同一款時，什麼時候要等舊的關完（src/steam_relaunch.h）。
 *
 * 這個檔刻意不 include ../tests_common.h：受測的標頭只用標準函式庫，測試也只需要 googletest，可以脫離整個 server 單獨編譯。
 * 秒數在這裡寫死、不引用標頭的常數：常數被改掉時測試要會失敗。時間一律用假的。
 */
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <src/steam_relaunch.h>

namespace {
  using namespace std::chrono_literals;
  using clock_t_ = proc::steam_closing_t::clock;

  constexpr uint32_t k_game = 617290;
  constexpr uint32_t k_other = 488310;

  /// 任意的起點（不是 0）
  constexpr clock_t_::time_point k_t0 {std::chrono::hours(71) + 123ms};
}  // namespace

TEST(SteamRelaunch, NothingToWaitForNormally) {
  proc::steam_closing_t c;
  EXPECT_FALSE(c.closing(k_game, k_t0));
  EXPECT_FALSE(c.flag_may_be_old(k_game, k_t0));
}

TEST(SteamRelaunch, WaitsWhileTheGameIsStillClosing) {
  proc::steam_closing_t c;
  const auto ticket = c.begin(k_game, k_t0);
  // /cancel 一回去 client 就能送 /launch：登記的那一刻起就要算
  EXPECT_TRUE(c.closing(k_game, k_t0));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0));
  EXPECT_TRUE(c.closing(k_game, k_t0 + 9s));
  c.finish(ticket, k_t0 + 10s);
  EXPECT_FALSE(c.closing(k_game, k_t0 + 10s));
}

TEST(SteamRelaunch, OtherGamesAreNotHeldBack) {
  proc::steam_closing_t c;
  c.begin(k_game, k_t0);
  EXPECT_FALSE(c.closing(k_other, k_t0 + 1s));
  EXPECT_FALSE(c.flag_may_be_old(k_other, k_t0 + 1s));
}

TEST(SteamRelaunch, RunningFlagIsDistrustedForAWhileAfterClosing) {
  proc::steam_closing_t c;
  const auto ticket = c.begin(k_game, k_t0);
  c.finish(ticket, k_t0 + 4s);
  // 行程已經不在：可以啟動了，但 Steam 的旗標實測還會停 2～3 秒
  EXPECT_FALSE(c.closing(k_game, k_t0 + 4s));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0 + 7s));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0 + 9s - 1ms));
  EXPECT_FALSE(c.flag_may_be_old(k_game, k_t0 + 9s));
}

TEST(SteamRelaunch, AStuckCloseDoesNotBlockLaunchesForever) {
  proc::steam_closing_t c;
  const auto ticket = c.begin(k_game, k_t0);
  EXPECT_TRUE(c.closing(k_game, k_t0 + 20s - 1ms));
  EXPECT_FALSE(c.closing(k_game, k_t0 + 20s));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0 + 25s - 1ms));
  EXPECT_FALSE(c.flag_may_be_old(k_game, k_t0 + 25s));
  // 很久以後才回報關完：不可以又開始等
  c.finish(ticket, k_t0 + 40s);
  EXPECT_FALSE(c.closing(k_game, k_t0 + 40s));
  EXPECT_FALSE(c.flag_may_be_old(k_game, k_t0 + 40s));
}

TEST(SteamRelaunch, TwoClosesOfTheSameGameBothCount) {
  // 等待中又按了一次結束：第二次會再請同一批行程關閉，第一次做完時它們不一定都走了
  proc::steam_closing_t c;
  const auto first = c.begin(k_game, k_t0);
  const auto second = c.begin(k_game, k_t0 + 3s);
  EXPECT_NE(first, second);
  c.finish(first, k_t0 + 5s);
  EXPECT_TRUE(c.closing(k_game, k_t0 + 5s));
  c.finish(second, k_t0 + 6s);
  EXPECT_FALSE(c.closing(k_game, k_t0 + 6s));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0 + 6s));
}

TEST(SteamRelaunch, FinishingTwiceOrWithAnUnknownTicketIsHarmless) {
  proc::steam_closing_t c;
  const auto ticket = c.begin(k_game, k_t0);
  c.finish(ticket + 1, k_t0 + 1s);
  c.finish(0, k_t0 + 1s);
  EXPECT_TRUE(c.closing(k_game, k_t0 + 1s));
  c.finish(ticket, k_t0 + 2s);
  c.finish(ticket, k_t0 + 6s);  // 不可以把「剛關完」的時間往後延
  EXPECT_FALSE(c.flag_may_be_old(k_game, k_t0 + 7s));
}

TEST(SteamRelaunch, GamesWithoutAnAppIdNeverWaitForEachOther) {
  proc::steam_closing_t c;
  c.begin(0, k_t0);
  EXPECT_FALSE(c.closing(0, k_t0 + 1s));
  EXPECT_FALSE(c.flag_may_be_old(0, k_t0 + 1s));
}

TEST(SteamRelaunch, OldEntriesDoNotAffectTheNextClose) {
  proc::steam_closing_t c;
  c.finish(c.begin(k_game, k_t0), k_t0 + 2s);
  const auto later = k_t0 + 10min;
  const auto ticket = c.begin(k_game, later);
  EXPECT_TRUE(c.closing(k_game, later + 1s));
  c.finish(ticket, later + 2s);
  EXPECT_FALSE(c.closing(k_game, later + 2s));
}

// 2026-12-04 host log 的兩種時間軸（秒數取自 log）
TEST(SteamRelaunch, TimelineFromTheBugReport) {
  proc::steam_closing_t c;
  // 04.250 請它關閉，09.685 又啟動同一款，15.040 才被強制結束，約 17.7 Steam 的旗標清掉
  const auto ticket = c.begin(k_game, k_t0);
  EXPECT_TRUE(c.closing(k_game, k_t0 + 5435ms));  // 這時請 Steam 啟動會被放棄
  c.finish(ticket, k_t0 + 10790ms);
  EXPECT_FALSE(c.closing(k_game, k_t0 + 10790ms));
  EXPECT_TRUE(c.flag_may_be_old(k_game, k_t0 + 13450ms));  // 旗標清掉之前都不可以當成新的那一次
}

TEST(SteamRelaunch, RelaunchRightAfterTheGameIsGoneIsNotDelayed) {
  // 12-03 16:57:27：6.1 秒關完，隔 0.3 秒啟動——這種原本就正常，不可以被延後
  proc::steam_closing_t c;
  const auto ticket = c.begin(k_game, k_t0);
  c.finish(ticket, k_t0 + 6100ms);
  EXPECT_FALSE(c.closing(k_game, k_t0 + 6400ms));
}

// ── §STEAM-QUIT-EARLY：啟動要求剛送出、行程還沒出現時按「結束 App」──

TEST(SteamQuitEarly, NoLaunchIssuedMeansNoRecheck) {
  proc::steam_launch_mark_t m;
  EXPECT_EQ(m.recheck_window(k_game, k_t0), 0ms);
  // 延後的啟動、PCVR 等 SteamVR：新的一場開始但還沒送出
  m.issued(k_game, k_t0);
  m.clear();
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 1s), 0ms);
}

TEST(SteamQuitEarly, QuitTwoSecondsAfterLaunchKeepsLooking) {
  // 驗收情境：啟動後 2 秒結束。行程還沒出現，要再找到啟動後 10 秒為止
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  EXPECT_EQ(m.recheck_window(k_game, k_t0), 10s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 2s), 8s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 10s - 1ms), 1ms);
}

TEST(SteamQuitEarly, LongRunningGameIsNotDelayed) {
  // 玩了一陣子才結束、行程已經不在（遊戲自己關了）：照原本的，馬上結清
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 10s), 0ms);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 2h), 0ms);
}

TEST(SteamQuitEarly, OnlyTheLaunchedGameIsRechecked) {
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  EXPECT_EQ(m.recheck_window(k_other, k_t0 + 1s), 0ms);
  // 認不出 app id 的遊戲不登記、也不等
  proc::steam_launch_mark_t n;
  n.issued(0, k_t0);
  EXPECT_EQ(n.recheck_window(0, k_t0 + 1s), 0ms);
  // 0 也不可以蓋掉已經登記的那一款
  m.issued(0, k_t0 + 1s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 2s), 8s);
}

TEST(SteamQuitEarly, RepeatedReportsKeepTheFirstTime) {
  // PCVR：看門狗每 250 ms 看一次編排器的狀態，結束流程也可能補登記——都不可以把起點往後推
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  m.issued(k_game, k_t0 + 250ms);
  m.issued(k_game, k_t0 + 9s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 9s), 1s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 11s), 0ms);
}

TEST(SteamQuitEarly, ANewSessionStartsOver) {
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  // 同一款再開一場：先清掉，送出時重新起算
  m.clear();
  m.issued(k_game, k_t0 + 30s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 31s), 9s);
  // 換另一款：直接換成新的那一款
  m.issued(k_other, k_t0 + 40s);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 + 41s), 0ms);
  EXPECT_EQ(m.recheck_window(k_other, k_t0 + 41s), 9s);
}

TEST(SteamQuitEarly, AClockReadingBeforeTheLaunchIsHarmless) {
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  EXPECT_EQ(m.recheck_window(k_game, k_t0 - 1s), 0ms);
}

// 結束流程在行程晚出現時的登記方式（process.cpp 的 quit_steam_game）：原本那一筆結清、從行程出現的那一刻重新登記。
// 中間不可以有「沒有在關」的空檔，一次關閉的上限也要從行程出現時起算。
TEST(SteamQuitEarly, LateProcessRestartsTheClosingRecordWithoutAGap) {
  proc::steam_closing_t c;
  const auto first = c.begin(k_game, k_t0);  // 啟動後 2 秒按結束，還沒有行程
  EXPECT_TRUE(c.closing(k_game, k_t0 + 3s));
  const auto shown = k_t0 + 4s;  // 行程出現
  const auto second = c.begin(k_game, shown);
  c.finish(first, shown);
  EXPECT_TRUE(c.closing(k_game, shown));
  EXPECT_TRUE(c.closing(k_game, shown + 13s));  // 請它關 10 秒＋強制結束 3 秒，都還在上限內
  c.finish(second, shown + 13s);
  EXPECT_FALSE(c.closing(k_game, shown + 13s));
  EXPECT_TRUE(c.flag_may_be_old(k_game, shown + 15s));
}

TEST(SteamQuitEarly, ProcessThatNeverShowsUpReleasesTheNextLaunch) {
  // 行程始終沒出現（Steam 放棄了這次啟動）：等到啟動後 10 秒就結清，同一款的下一次啟動放行
  proc::steam_closing_t c;
  proc::steam_launch_mark_t m;
  m.issued(k_game, k_t0);
  const auto quit = k_t0 + 2s;
  const auto ticket = c.begin(k_game, quit);
  const auto until = quit + m.recheck_window(k_game, quit);
  EXPECT_EQ(until, k_t0 + 10s);
  EXPECT_TRUE(c.closing(k_game, until - 1ms));
  c.finish(ticket, until);
  EXPECT_FALSE(c.closing(k_game, until));
}
