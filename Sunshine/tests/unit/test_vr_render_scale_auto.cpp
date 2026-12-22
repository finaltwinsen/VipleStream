/**
 * @file tests/unit/test_vr_render_scale_auto.cpp
 * @brief VipleStream 2.0 §VR-RSCALE-AUTO：依量到的遊戲幀時間調整建議算圖比例的判斷（src/vr/vr_render_scale_auto.h）。
 *
 * 這個檔刻意不 include ../tests_common.h：受測標頭只用標準函式庫，測試也只需要 googletest，可以脫離整個 server
 * 單獨編譯執行（-Wall -Wextra -Wshadow -Wconversion -Werror 也過得了）。
 *
 * 寫法：sim_t 每 10 秒一個視窗，視窗內把 frames 張 present 平均鋪在時間轴上（目標 72 Hz 的一個視窗約 720 張），
 * late 指定幾張 arg1=2（＝跳過一格），submits 指定 SubmitLayer 次數；收窗用 tick(現在)。開場 20 秒的寬限由
 * 「第一個視窗的第一張 present」起算，所以每個測試都先跑兩個乾淨視窗把寬限用完。規格的數字（20 秒、5%／3%／97%、
 * 1%／0.5%／99.5%、6 個好視窗、40 秒觀察期、60→120 秒的退避、50% 下限）在測試裡寫死，常數被改掉時測試要失敗。
 */
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <src/vr/vr_render_scale_auto.h>
#include <vector>

using namespace vr::rscale;

namespace {
  struct sim_t {
    controller_t ctl;
    int64_t now_ns = 0;
    std::optional<decision_t> last;

    void start(int start_pct, int max_pct, int hz = 72) {
      ctl.reset(start_pct, max_pct, hz, 0);
    }

    /// 一個 10 秒視窗：frames 張 present（前 late 張跳過一格）、submits 次 SubmitLayer
    void window(int frames, int late = 0, int submits = -1, int64_t length_ns = 10 * k_ns_per_s) {
      if (submits < 0) {
        submits = frames;
      }
      const int64_t t0 = now_ns;
      for (int i = 0; i < frames; ++i) {
        ctl.on_present(t0 + (int64_t) (i + 1) * length_ns / (frames + 1), i < late ? 2 : 1);
      }
      for (int i = 0; i < submits; ++i) {
        ctl.on_submit(t0 + length_ns / 2);
      }
      now_ns = t0 + length_ns;
      last = ctl.tick(now_ns);
    }

    /// 一個帶顯示卡時間的 10 秒視窗（透過 on_batch）；gpu_avg_ns <= 0 表示沒有顯示卡時間（SteamVR 路徑）
    void gpu_window(int frames, int64_t gpu_avg_ns, int late = 0, int submits = -1, int64_t length_ns = 10 * k_ns_per_s) {
      if (submits < 0) {
        submits = frames;
      }
      batch_t b;
      b.presents = (uint32_t) frames;
      b.submits = (uint32_t) submits;
      b.late_frames = (uint32_t) late;
      b.missed_slots = (uint64_t) late;
      if (gpu_avg_ns > 0) {
        b.gpu_frames = (uint32_t) frames;
        b.gpu_sum_ns = gpu_avg_ns * (int64_t) frames;
        b.gpu_slower[1] = (uint32_t) frames;
      }
      const int64_t t0 = now_ns;
      ctl.on_batch(t0 + k_ns_per_ms, b);
      now_ns = t0 + length_ns;
      last = ctl.tick(now_ns);
    }

    /// 兩個乾淨視窗＝把 20 秒的開場寬限用完
    void grace(int frames = 720) {
      window(frames);
      window(frames);
    }

    void expect_none() {
      ASSERT_FALSE(last.has_value());
    }

    decision_t expect_action(action_e a) {
      EXPECT_TRUE(last.has_value());
      if (!last) {
        return decision_t {};
      }
      EXPECT_EQ(last->action, a);
      return *last;
    }
  };
}  // namespace

TEST(VrRenderScaleAuto, LadderStaysInsideTheSupportedRange)
{
  EXPECT_EQ(normalize_pct(0), 100);
  EXPECT_EQ(normalize_pct(20), 50);
  EXPECT_EQ(normalize_pct(100), 100);
  EXPECT_EQ(normalize_pct(188), 188);
  EXPECT_EQ(normalize_pct(999), 250);

  EXPECT_EQ(lower_step(100), 90);
  EXPECT_EQ(lower_step(90), 80);
  EXPECT_EQ(lower_step(188), 180);
  EXPECT_EQ(lower_step(50), 50);

  EXPECT_EQ(raise_step(90, 100), 100);
  EXPECT_EQ(raise_step(100, 100), 100);
  EXPECT_EQ(raise_step(180, 188), 188);
  EXPECT_EQ(raise_step(180, 250), 200);
  EXPECT_EQ(raise_step(250, 250), 250);
}

TEST(VrRenderScaleAuto, CleanWindowsDoNotChangeAMaxedOutScale)
{
  sim_t s;
  s.start(100, 100);
  s.grace();
  for (int i = 0; i < 20; ++i) {
    s.window(720);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 100);
}

TEST(VrRenderScaleAuto, TwoBadWindowsStepDownOneStep)
{
  sim_t s;
  s.start(100, 100);
  s.grace();

  s.window(720, 60);  // late 8.3% → 壞
  s.expect_none();
  s.window(720, 60);
  const auto d = s.expect_action(action_e::lower);
  EXPECT_EQ(d.prev_pct, 100);
  EXPECT_EQ(d.pct, 90);
  EXPECT_EQ(s.ctl.pct(), 90);
}

TEST(VrRenderScaleAuto, OneSlowStallIsNotEnough)
{
  sim_t s;
  s.start(100, 100);
  s.grace();

  // 一張卡了 200 格（約 2.8 秒）：late 只有 1/720，不該被當成撐不住
  const int64_t t0 = s.now_ns;
  for (int i = 0; i < 720; ++i) {
    s.ctl.on_present(t0 + (int64_t) (i + 1) * 10 * k_ns_per_s / 721, i == 300 ? 200 : 1);
    s.ctl.on_submit(t0 + 10 * k_ns_per_s / 2);
  }
  s.now_ns = t0 + 10 * k_ns_per_s;
  s.last = s.ctl.tick(s.now_ns);
  s.expect_none();
}

TEST(VrRenderScaleAuto, FewerSubmitsThanPresentsCountsAsShort)
{
  sim_t s;
  s.start(100, 100);
  s.grace();

  s.window(720, 0, 650);  // 90.3% → 壞
  s.expect_none();
  s.window(720, 0, 650);
  s.expect_action(action_e::lower);
}

TEST(VrRenderScaleAuto, PausedMenuIsNotAValidWindow)
{
  sim_t s;
  s.start(100, 100);
  s.grace();

  // 只有 10 張（暫停、選單）：有效視窗要求至少四分之一（180 張），不算
  s.window(10, 10, 10);
  s.expect_none();
  s.window(10, 10, 10);
  s.expect_none();
  EXPECT_EQ(s.ctl.pct(), 100);
}

TEST(VrRenderScaleAuto, StartupGraceIgnoresEarlyStruggle)
{
  sim_t s;
  s.start(100, 100);
  // 第一個視窗就是壞的，還在 20 秒寬限內
  s.window(720, 100);
  s.expect_none();
  s.window(720, 100);
  s.expect_none();
  EXPECT_EQ(s.ctl.pct(), 100);
}

// §REVIEW-1203 #7：改建議尺寸要等遊戲下一次啟動才生效，一場之內只降一階，之後凍結到這一場結束
TEST(VrRenderScaleAuto, OnlyOneDecisionPerSession)
{
  sim_t s;
  s.start(100, 100);
  s.grace();

  int decisions = 0;
  for (int i = 0; i < 40; ++i) {
    s.window(720, 60);
    if (s.last) {
      ++decisions;
    }
  }
  EXPECT_EQ(decisions, 1);
  EXPECT_EQ(s.ctl.pct(), 90);
  EXPECT_TRUE(s.ctl.decided());

  // 好的方向一樣：升一階之後這一場不再升
  sim_t u;
  u.start(50, 100);
  u.grace();
  decisions = 0;
  for (int i = 0; i < 40; ++i) {
    u.window(720);
    if (u.last) {
      ++decisions;
    }
  }
  EXPECT_EQ(decisions, 1);
  EXPECT_EQ(u.ctl.pct(), 60);
  // 試升留給下一場確認
  EXPECT_EQ(u.ctl.pending_probe_prev_pct(), 50);
}

TEST(VrRenderScaleAuto, StopsAtTheMinimumAndReportsItOccasionally)
{
  sim_t s;
  s.start(50, 100);
  s.grace();

  int at_min = 0;
  for (int i = 0; i < 40; ++i) {
    s.window(720, 60);
    if (s.last && s.last->action == action_e::at_min) {
      ++at_min;
    }
  }
  EXPECT_EQ(s.ctl.pct(), 50);
  EXPECT_GE(at_min, 1);
  // 每 120 秒最多一次：40 個視窗＝400 秒，最多 3～4 次
  EXPECT_LE(at_min, 4);
}

TEST(VrRenderScaleAuto, SixCleanWindowsRaiseOneStep)
{
  sim_t s;
  s.start(50, 100);
  s.grace();

  for (int i = 0; i < 5; ++i) {
    s.window(720);
    s.expect_none();
  }
  s.window(720);
  const auto d = s.expect_action(action_e::raise_);
  EXPECT_EQ(d.prev_pct, 50);
  EXPECT_EQ(d.pct, 60);
  EXPECT_EQ(s.ctl.pct(), 60);
}

TEST(VrRenderScaleAuto, FailedRaiseRevertsAndDoublesTheWait)
{
  sim_t s;
  s.start(90, 100);
  s.grace();
  for (int i = 0; i < 6; ++i) {
    s.window(720);
  }
  ASSERT_EQ(s.ctl.pct(), 100);
  EXPECT_EQ(s.ctl.up_wait_ns(), 60 * k_ns_per_s);
  const int probe_prev = s.ctl.pending_probe_prev_pct();
  ASSERT_EQ(probe_prev, 90);

  // 同一場之後再壞也不動（遊戲還在用 90 的尺寸算圖）
  s.window(720, 60);
  s.window(720, 60);
  s.expect_none();

  // 下一場以 100 啟動：寬限後 20 秒就撐不住＝試升失敗，退回 90，等待時間加倍
  sim_t n;
  n.start(100, 100);
  n.ctl.carry_over(probe_prev, s.ctl.up_wait_ns());
  n.grace();
  n.window(720, 60);
  n.expect_none();
  n.window(720, 60);
  const auto d = n.expect_action(action_e::revert);
  EXPECT_EQ(d.pct, 90);
  EXPECT_EQ(n.ctl.pct(), 90);
  EXPECT_EQ(n.ctl.up_wait_ns(), 120 * k_ns_per_s);
  EXPECT_EQ(n.ctl.pending_probe_prev_pct(), 0);

  // 再下一場（90）：帶著 120 秒的等待，12 個好視窗之後才再試一次
  sim_t m;
  m.start(90, 100);
  m.ctl.carry_over(0, n.ctl.up_wait_ns());
  m.grace();
  for (int i = 0; i < 11; ++i) {
    m.window(720);
    m.expect_none();
  }
  m.window(720);
  m.expect_action(action_e::raise_);
}

TEST(VrRenderScaleAuto, RaiseConfirmedInTheNextSessionResetsTheWait)
{
  // 上一場從 90 升到 100、等待時間已經退避到 240 秒；這一場撐過 40 秒就確認
  sim_t s;
  s.start(100, 100);
  s.ctl.carry_over(90, 240 * k_ns_per_s);
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 90);
  EXPECT_EQ(s.ctl.up_wait_ns(), 240 * k_ns_per_s);
  s.grace();
  for (int i = 0; i < 4; ++i) {
    s.window(720);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);
  EXPECT_EQ(s.ctl.up_wait_ns(), 60 * k_ns_per_s);
  // 確認之後再壞就是一般的降一階，不是退回
  s.window(720, 60);
  s.window(720, 60);
  s.expect_action(action_e::lower);

  // 帶進來的試升比例不合理（不低於起始比例）就忽略
  sim_t b;
  b.start(90, 100);
  b.ctl.carry_over(90, 0);
  EXPECT_EQ(b.ctl.pending_probe_prev_pct(), 0);
}

// ── §VR-TILES-LEARN：頭盔要注視點、比例還不夠分塊 ──
TEST(VrRenderScaleAuto, TilesGoalJumpsWhenTheGpuHasRoom)
{
  // 2026-12-22 實測：兩張 1660 Ti、每眼 1152、144 Hz，每張 0.5 ms → 直接到 150%
  sim_t s;
  s.start(100, 150, 144);
  s.ctl.set_tiles_goal(100, 125, 150);
  s.gpu_window(1440, 500'000);
  s.gpu_window(1440, 500'000);
  for (int i = 0; i < 5; ++i) {
    s.gpu_window(1440, 500'000);
    s.expect_none();
  }
  s.gpu_window(1440, 500'000);
  const auto d = s.expect_action(action_e::raise_);
  EXPECT_EQ(d.pct, 150);
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 100);

  // 下一場吃緊：退回使用者設的 100%，不停在 140
  s.start(150, 150, 144);
  s.now_ns = 0;
  s.ctl.set_tiles_goal(100, 125, 150);
  s.ctl.carry_over(100, 0);
  s.gpu_window(1440, 5'400'000);
  for (int i = 0; i < 6 && !s.last; ++i) {
    s.gpu_window(1440, 5'400'000);
  }
  EXPECT_EQ(s.expect_action(action_e::revert).pct, 100);
}

TEST(VrRenderScaleAuto, TilesGoalFallsBackToTheMinimumOrStays)
{
  const auto after = [](int64_t gpu_ns) {
    sim_t s;
    s.start(100, 150, 144);
    s.ctl.set_tiles_goal(100, 125, 150);
    for (int i = 0; i < 9 && !s.last; ++i) {
      s.gpu_window(1440, gpu_ns);
    }
    return s.last;
  };
  // 150% 要 2.25 倍：2.5 ms → 5.6 ms 放不下（上限 5.0）；125% 是 3.9 ms，放得下
  ASSERT_TRUE(after(2'500'000).has_value());
  EXPECT_EQ(after(2'500'000)->pct, 125);
  // 3.5 ms → 125% 也要 5.5 ms：不動，只說明一次
  ASSERT_TRUE(after(3'500'000).has_value());
  EXPECT_EQ(after(3'500'000)->action, action_e::no_room);
  EXPECT_EQ(after(3'500'000)->pct, 100);
  // 沒有顯示卡時間：不猜
  EXPECT_FALSE(after(0).has_value());
}

TEST(VrRenderScaleAuto, TilesGoalLowersStraightBackToTheConfiguredScale)
{
  sim_t s;
  s.start(125, 150, 144);
  s.ctl.set_tiles_goal(100, 125, 150);
  for (int i = 0; i < 9 && !s.last; ++i) {
    s.gpu_window(1440, 5'400'000);
  }
  EXPECT_EQ(s.expect_action(action_e::tight).pct, 100);  // 110% 分不了塊，不停在那裡

  // 降到設定值以下的，先一階一階回到設定值
  s.start(80, 150, 144);
  s.now_ns = 0;
  s.last.reset();
  s.ctl.set_tiles_goal(100, 125, 150);
  for (int i = 0; i < 9 && !s.last; ++i) {
    s.gpu_window(1440, 500'000);
  }
  EXPECT_EQ(s.expect_action(action_e::raise_).pct, 90);
}

namespace {
  /// 有分塊目標（設定 100%、最低 125%、目標 150%）的 144 Hz 場次，開場寬限已經用完
  sim_t tiles_session(int start_pct, int probe_prev = 0, int64_t up_wait_ns = 0) {
    sim_t s;
    s.start(start_pct, 150, 144);
    s.ctl.set_tiles_goal(100, 125, 150);
    s.ctl.carry_over(probe_prev, up_wait_ns);
    s.grace(1440);
    return s;
  }

  /// 在很輕的選單裡停到試升為止
  void raise_in_menu(sim_t &s, int64_t menu_ns, int expect_pct) {
    s.last.reset();
    for (int i = 0; i < 6 && !s.last; ++i) {
      s.gpu_window(1440, menu_ns);
    }
    EXPECT_EQ(s.expect_action(action_e::raise_).pct, expect_pct);
  }
}  // namespace

TEST(VrRenderScaleAuto, TilesRaiseFromALightMenuIsWithdrawnWhenPlayIsTight)
{
  auto s = tiles_session(100);
  raise_in_menu(s, 500'000, 150);
  // 遊玩 3.5 ms：現在還好（50%），換算成 150% 是 7.9 ms，放不進一個週期。中斷一次就重新數
  s.gpu_window(1440, 3'500'000);
  s.gpu_window(1440, 3'500'000);
  s.gpu_window(1440, 500'000);
  s.expect_none();
  EXPECT_EQ(s.ctl.pct(), 150);
  s.gpu_window(1440, 3'500'000);
  s.expect_none();
  s.gpu_window(1440, 3'500'000);
  s.expect_none();
  s.gpu_window(1440, 3'500'000);
  const auto d = s.expect_action(action_e::revert);
  EXPECT_EQ(d.prev_pct, 150);
  EXPECT_EQ(d.pct, 100);
  EXPECT_EQ(s.ctl.pct(), 100);
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);
  EXPECT_EQ(s.ctl.up_wait_ns(), 120 * k_ns_per_s);
  // 撤回之後凍結到這一場結束
  for (int i = 0; i < 20; ++i) {
    s.gpu_window(1440, i < 10 ? 500'000 : 5'400'000);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 100);
}

TEST(VrRenderScaleAuto, TilesRaiseIsWithdrawnOnLateFramesUnlessTheGpuIsIdle)
{
  // 掉幀，150% 換算 4.5 ms：不到吃緊的 5.0 ms，但超過半個週期，升上去會被當成顯示卡撐不住
  auto s = tiles_session(100);
  raise_in_menu(s, 500'000, 150);
  s.gpu_window(1440, 2'000'000, 100);
  s.expect_none();
  s.gpu_window(1440, 2'000'000, 100);
  EXPECT_EQ(s.expect_action(action_e::revert).pct, 100);

  // 掉幀但顯示卡升上去也很閒（處理器跟不上）：不撤回
  auto c = tiles_session(100);
  raise_in_menu(c, 500'000, 150);
  for (int i = 0; i < 10; ++i) {
    c.gpu_window(1440, 600'000, 100);
    c.expect_none();
  }
  EXPECT_EQ(c.ctl.pct(), 150);
  EXPECT_EQ(c.ctl.pending_probe_prev_pct(), 100);
}

TEST(VrRenderScaleAuto, TilesRaiseFromTheMinimumFallsBackAsFarAsNeeded)
{
  // 125% 在畫、選單裡升到 140% 或 150%。遊玩時 125% 還可以：回 125%
  auto a = tiles_session(125);
  raise_in_menu(a, 500'000, 140);
  for (int i = 0; i < 3; ++i) {
    a.gpu_window(1440, 4'500'000);
  }
  EXPECT_EQ(a.expect_action(action_e::revert).pct, 125);

  // 連 125% 都吃緊：直接回設定值
  auto b = tiles_session(125);
  raise_in_menu(b, 500'000, 140);
  for (int i = 0; i < 3; ++i) {
    b.gpu_window(1440, 5'400'000);
  }
  EXPECT_EQ(b.expect_action(action_e::revert).pct, 100);
}

TEST(VrRenderScaleAuto, TilesConfirmedScaleDropsToTheConfiguredScaleAndWaitsLonger)
{
  // 150% 在選單裡確認過了，之後才掉幀：回 100%，不停在 140%
  auto s = tiles_session(150, 100);
  for (int i = 0; i < 5; ++i) {
    s.gpu_window(1440, 1'100'000);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);
  s.gpu_window(1270, 7'900'000, 170);
  s.gpu_window(1270, 7'900'000, 170);
  EXPECT_EQ(s.expect_action(action_e::lower).pct, 100);
  EXPECT_EQ(s.ctl.up_wait_ns(), 120 * k_ns_per_s);

  // 只是吃緊也一樣
  auto t = tiles_session(150);
  for (int i = 0; i < 3; ++i) {
    t.gpu_window(1440, 5'400'000);
  }
  EXPECT_EQ(t.expect_action(action_e::tight).pct, 100);
  EXPECT_EQ(t.ctl.up_wait_ns(), 120 * k_ns_per_s);

  // 設定值以下照舊一次一階、等待時間不變
  auto u = tiles_session(100);
  for (int i = 0; i < 3; ++i) {
    u.gpu_window(1440, 5'400'000);
  }
  EXPECT_EQ(u.expect_action(action_e::tight).pct, 90);
  EXPECT_EQ(u.ctl.up_wait_ns(), 60 * k_ns_per_s);
}

TEST(VrRenderScaleAuto, TilesLightMenuAndHeavyPlayDoNotCycle)
{
  // 選單 0.5 ms、遊玩 3.5 ms（100% 時）。每次啟動都先在選單待 menu_windows 個視窗，遊玩 20 個視窗；first_menu_only＝第一場只逛選單
  const auto run = [](int menu_windows, bool first_menu_only) {
    int pct = 100, probe_prev = 0, high_sessions = 0;
    int64_t wait = 0;
    for (int session = 0; session < 12; ++session) {
      auto s = tiles_session(pct, probe_prev, wait);
      high_sessions += pct > 100;
      const int64_t k = (int64_t) pct * pct;
      for (int i = 0; i < menu_windows; ++i) {
        s.gpu_window(1440, 500'000 * k / 10'000);
      }
      for (int i = 0; i < (session == 0 && first_menu_only ? 0 : 20); ++i) {
        const int64_t play = 3'500'000 * k / 10'000;
        const bool slow = play > k_ns_per_s / 144;
        s.gpu_window(slow ? (int) (10 * k_ns_per_s / play) : 1440, play, slow ? 170 : 0);
      }
      pct = s.ctl.pct();
      probe_prev = s.ctl.pending_probe_prev_pct();
      wait = s.ctl.up_wait_ns();
    }
    EXPECT_EQ(pct, 100);
    return high_sessions;
  };
  EXPECT_EQ(run(8, false), 0);  // 真實負載在同一場就看到：從來沒有用撐不住的比例玩過
  EXPECT_EQ(run(70, false), 0);  // 選單待得比最長的退避還久也一樣
  EXPECT_EQ(run(8, true), 1);  // 第一場沒進遊戲：只有下一場用到 150%，之後不再回去
}

TEST(VrRenderScaleAuto, TilesUnpredictedOverloadBacksOffAcrossSessions)
{
  // 100% 時量到的時間推不出 150% 會撐不住，同一場的 check_raise 看不出來；每場先在選單待 8 個視窗，150% 在那裡就先確認成功。
  // 等待時間不可因此回到 60 秒，不然每隔一場就用撐不住的比例玩一次
  const auto run = [](int64_t play_ns) {
    int pct = 100, probe_prev = 0, high_sessions = 0;
    int64_t wait = 0;
    std::vector<int64_t> waits;  // 每次從 150% 退回之後的等待時間（秒）
    for (int session = 0; session < 14; ++session) {
      auto s = tiles_session(pct, probe_prev, wait);
      const bool high = pct > 100;
      high_sessions += high;
      for (int i = 0; i < 8; ++i) {
        s.gpu_window(1440, high ? 1'100'000 : 500'000);
      }
      if (high) {
        EXPECT_EQ(s.ctl.pct(), 150);
        EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);  // 選單裡就確認了
      }
      for (int i = 0; i < 20; ++i) {
        s.gpu_window(high ? 1270 : 1440, high ? 7'900'000 : play_ns, high ? 170 : 0);
      }
      pct = s.ctl.pct();
      probe_prev = s.ctl.pending_probe_prev_pct();
      wait = s.ctl.up_wait_ns();
      if (high) {
        EXPECT_EQ(pct, 100);
        waits.push_back(wait / k_ns_per_s);
      }
    }
    EXPECT_EQ(waits, (std::vector<int64_t> {120, 240, 480}));
    EXPECT_EQ(high_sessions, 3);  // 之後要連續順跑 480 秒才會再試
  };
  run(500'000);  // 量到的只是排隊的尾巴
  run(2'200'000);  // 換算成 150% 是 4.95 ms，剛好低於 5.0 ms 的門檻
}

TEST(VrRenderScaleAuto, TilesLongSessionsStopRetryingAScaleThatFails)
{
  // 每場玩 15 分鐘（90 個視窗）：等待上限只有 600 秒的話，每隔一場就會再用一次撐不住的 150%
  int pct = 100, probe_prev = 0, high_sessions = 0;
  int64_t wait = 0;
  for (int session = 0; session < 14; ++session) {
    auto s = tiles_session(pct, probe_prev, wait);
    const bool high = pct > 100;
    high_sessions += high;
    for (int i = 0; i < 90; ++i) {
      s.gpu_window(high ? 1270 : 1440, high ? 7'900'000 : 500'000, high ? 170 : 0);
    }
    pct = s.ctl.pct();
    probe_prev = s.ctl.pending_probe_prev_pct();
    wait = s.ctl.up_wait_ns();
  }
  EXPECT_EQ(high_sessions, 4);  // 120、240、480、960 秒之後一場裡等不到
  EXPECT_EQ(wait, 960 * k_ns_per_s);
}

TEST(VrRenderScaleAuto, TilesConfirmingAboveTheConfiguredScaleKeepsTheWait)
{
  // 掉幀但顯示卡很閒的那條確認也一樣
  auto idle = tiles_session(150, 100, 240 * k_ns_per_s);
  for (int i = 0; i < 4; ++i) {
    idle.gpu_window(1390, 1'000'000, 80);
  }
  EXPECT_EQ(idle.ctl.pending_probe_prev_pct(), 0);
  EXPECT_EQ(idle.ctl.pct(), 150);
  EXPECT_EQ(idle.ctl.up_wait_ns(), 240 * k_ns_per_s);

  // 回到設定值的試升（90% → 100%）確認成功：照舊重設
  auto back = tiles_session(100, 90, 240 * k_ns_per_s);
  for (int i = 0; i < 4; ++i) {
    back.gpu_window(1440, 3'500'000);
  }
  EXPECT_EQ(back.ctl.pending_probe_prev_pct(), 0);
  EXPECT_EQ(back.ctl.up_wait_ns(), 60 * k_ns_per_s);

  // 沒有分塊目標：兩條確認都照舊重設
  for (const int late : {0, 80}) {
    sim_t s;
    s.start(150, 150, 144);
    s.ctl.carry_over(140, 240 * k_ns_per_s);
    s.grace(1440);
    for (int i = 0; i < 4; ++i) {
      s.gpu_window(late ? 1390 : 1440, 1'000'000, late);
    }
    EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);
    EXPECT_EQ(s.ctl.up_wait_ns(), 60 * k_ns_per_s);
  }
}

TEST(VrRenderScaleAuto, TilesIdleGpuWithLateFramesTriesTheMinimum)
{
  // 處理器偶爾跟不上（約 139 fps），顯示卡每張 2.0 ms：150% 是 4.5 ms，超過實際間隔的一半；125% 是 3.1 ms，放得下
  auto s = tiles_session(100);
  s.last.reset();
  for (int i = 0; i < 12 && !(s.last && s.last->action == action_e::raise_); ++i) {
    s.gpu_window(1390, 2'000'000, 80);
  }
  EXPECT_EQ(s.expect_action(action_e::raise_).pct, 125);
  // 同樣的負載繼續下去不撤回
  for (int i = 0; i < 10; ++i) {
    s.gpu_window(1390, 2'000'000, 80);
    s.expect_none();
  }

  // 更閒的（1.0 ms → 150% 是 2.3 ms）還是直接到目標
  auto t = tiles_session(100);
  t.last.reset();
  for (int i = 0; i < 12 && !(t.last && t.last->action == action_e::raise_); ++i) {
    t.gpu_window(1390, 1'000'000, 80);
  }
  EXPECT_EQ(t.expect_action(action_e::raise_).pct, 150);
}

TEST(VrRenderScaleAuto, WithoutATilesGoalARaiseIsNotWatched)
{
  // 沒有分塊目標：升完就凍結，留給下一場確認（和以前一樣）
  sim_t s;
  s.start(125, 150, 144);
  s.grace(1440);
  s.last.reset();
  raise_in_menu(s, 500'000, 140);
  for (int i = 0; i < 10; ++i) {
    s.gpu_window(1270, 7'900'000, 170);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 140);
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 125);

  // 降也是一次一階、等待時間不變
  sim_t d;
  d.start(150, 150, 144);
  d.grace(1440);
  d.gpu_window(1270, 7'900'000, 170);
  d.gpu_window(1270, 7'900'000, 170);
  EXPECT_EQ(d.expect_action(action_e::lower).pct, 140);
  EXPECT_EQ(d.ctl.up_wait_ns(), 60 * k_ns_per_s);
}

TEST(VrRenderScaleAuto, FixedModeNeverMoves)
{
  sim_t s;
  s.start(100, 100);
  s.ctl.set_auto_enabled(false);
  s.grace();
  for (int i = 0; i < 10; ++i) {
    s.window(720, 100, 100);  // 壞到不能再壞
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 100);
}

// §VR-RSCALE-TIGHT：144 Hz、gpu_avg 5.2 ms（約 75%）、late/missed 全好 → 第 3 個有效視窗降一階並凍結
TEST(VrRenderScaleAuto, TightGpuStepsDownAfterThreeWindowsAndFreezes)
{
  sim_t s;
  s.start(100, 100, 144);
  s.grace(1440);

  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  const auto d = s.expect_action(action_e::tight);
  EXPECT_STREQ(action_name(d.action), "down-tight");
  EXPECT_EQ(d.prev_pct, 100);
  EXPECT_EQ(d.pct, 90);
  EXPECT_EQ(s.ctl.pct(), 90);
  EXPECT_TRUE(s.ctl.decided());

  // 降過之後凍結到這一場結束
  for (int i = 0; i < 10; ++i) {
    s.gpu_window(1440, 5'200'000);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 90);

  // 已經在下限就不動（不回報 at_min）
  sim_t m;
  m.start(50, 100, 144);
  m.grace(1440);
  for (int i = 0; i < 10; ++i) {
    m.gpu_window(1440, 5'200'000);
    m.expect_none();
  }
  EXPECT_EQ(m.ctl.pct(), 50);
}

TEST(VrRenderScaleAuto, ComfortableGpuNeverStepsDown)
{
  sim_t s;
  s.start(100, 100, 144);
  s.grace(1440);

  for (int i = 0; i < 20; ++i) {
    s.gpu_window(1440, 4'300'000);  // 約 62%，低於 72%
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 100);
}

TEST(VrRenderScaleAuto, NonTightWindowResetsTightCounter)
{
  sim_t s;
  s.start(100, 100, 144);
  s.grace(1440);

  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  // 中間出現不吃緊的有效視窗就歸零
  s.gpu_window(1440, 4'300'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  EXPECT_EQ(s.ctl.pct(), 100);

  // 無效視窗不推進也不歸零：接著再 1 個吃緊視窗就降一階
  s.gpu_window(10, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_action(action_e::tight);
  EXPECT_EQ(s.ctl.pct(), 90);
}

TEST(VrRenderScaleAuto, NoGpuTimeKeepsSteamVrBehavior)
{
  // gpu_frames=0（SteamVR 場次）：不會觸發 tight 或 no_room，照常升階
  sim_t u;
  u.start(90, 100, 144);
  u.grace(1440);
  for (int i = 0; i < 5; ++i) {
    u.gpu_window(1440, 0);
    u.expect_none();
  }
  u.gpu_window(1440, 0);
  const auto up = u.expect_action(action_e::raise_);
  EXPECT_EQ(up.prev_pct, 90);
  EXPECT_EQ(up.pct, 100);

  // 壞視窗也照常降階（action_e::lower）
  sim_t d;
  d.start(100, 100, 144);
  d.grace(1440);
  d.gpu_window(1440, 0, 120);  // late 8.3%
  d.expect_none();
  d.gpu_window(1440, 0, 120);
  d.expect_action(action_e::lower);
  EXPECT_EQ(d.ctl.pct(), 90);
}

TEST(VrRenderScaleAuto, HalfRate72HzIsNotTightAtFivePointTwoMs)
{
  // 72 Hz 週期約 13.9 ms，5.2 ms 只占 37%，不算吃緊
  sim_t s;
  s.start(100, 100, 72);
  s.grace(720);

  for (int i = 0; i < 10; ++i) {
    s.gpu_window(720, 5'200'000);
    s.expect_none();
  }
  EXPECT_EQ(s.ctl.pct(), 100);
}

TEST(VrRenderScaleAuto, TightDuringProbeRevertsAndDoublesWait)
{
  sim_t s;
  s.start(100, 100, 144);
  s.ctl.carry_over(90, 60 * k_ns_per_s);
  s.grace(1440);

  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  s.expect_none();
  s.gpu_window(1440, 5'200'000);
  const auto d = s.expect_action(action_e::revert);
  EXPECT_EQ(d.prev_pct, 100);
  EXPECT_EQ(d.pct, 90);
  EXPECT_EQ(s.ctl.pct(), 90);
  EXPECT_EQ(s.ctl.up_wait_ns(), 120 * k_ns_per_s);
  EXPECT_EQ(s.ctl.pending_probe_prev_pct(), 0);
  EXPECT_TRUE(s.ctl.decided());
}

TEST(VrRenderScaleAuto, RaiseSkipsWhenProjectedGpuTimeWouldBeTight)
{
  // 90% 量到 4.24 ms，推算 100% 是 5.23 ms（75% ≥ 72%）→ 不試升，即使還沒失敗過
  sim_t blocked;
  blocked.start(90, 100, 144);
  blocked.grace(1440);
  for (int i = 0; i < 5; ++i) {
    blocked.gpu_window(1440, 4'240'000);
    blocked.expect_none();
  }
  blocked.gpu_window(1440, 4'240'000);
  const auto d = blocked.expect_action(action_e::no_room);
  EXPECT_EQ(d.pct, 90);
  EXPECT_EQ(blocked.ctl.pct(), 90);
  // 同一場之後不再試升、也不再重複回報 no_room
  for (int i = 0; i < 8; ++i) {
    blocked.gpu_window(1440, 4'240'000);
    blocked.expect_none();
  }
  EXPECT_EQ(blocked.ctl.pct(), 90);

  // 90% 量到 3.0 ms，推算 100% 是 3.70 ms（53% < 72%）→ 會試升
  sim_t ok;
  ok.start(90, 100, 144);
  ok.grace(1440);
  for (int i = 0; i < 5; ++i) {
    ok.gpu_window(1440, 3'000'000);
    ok.expect_none();
  }
  ok.gpu_window(1440, 3'000'000);
  const auto up = ok.expect_action(action_e::raise_);
  EXPECT_EQ(up.prev_pct, 90);
  EXPECT_EQ(up.pct, 100);
  EXPECT_EQ(ok.ctl.pct(), 100);
}
