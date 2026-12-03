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
