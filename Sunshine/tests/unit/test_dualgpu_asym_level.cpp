/**
 * @file tests/unit/test_dualgpu_asym_level.cpp
 * @brief 異色瞳不對稱：弱卡那隻眼的自動省工級數（tools/linux_vr/dualgpu/viple_layer_asym_level.h）。
 *
 * 用模擬的兩張卡完成時刻驅動：面板週期固定，兩張卡各自排隊（done(k)=max(start(k),done(k-1))+工作時間），
 * 和 layer 交進去的值同一條 busy 公式。只 include 受測標頭與 googletest。
 */
#include "../tests_common.h"

#include <cstdint>
#include <vector>

#include "../../tools/linux_vr/dualgpu/viple_layer_asym_level.h"

namespace {

  using asymlevel::Change;
  using asymlevel::Engine;

  constexpr int64_t kMs = 1'000'000LL;
  constexpr int64_t kSec = 1'000'000'000LL;

  int64_t panel_for_target(int64_t target_ns) {
    return (target_ns * 100 + 44) / 88;
  }

  struct Sim {
    Engine eng;
    int64_t panel_ns = 0;
    int64_t start_ns = kSec;
    int64_t done_strong = 0, done_weak = 0;
    int64_t tick = 0;
    int64_t now_ns = kSec;
    std::vector<Change> changes;
    std::vector<int64_t> change_starts;

    explicit Sim(int64_t panel, int initial_level = asymlevel::kInitialLevel): panel_ns(panel) {
      eng.reset(initial_level);
      eng.set_target(asymlevel::target_ns_from_panel(panel_ns), panel_ns);
      now_ns = start_ns;
    }

    Change step_ms(double strong_ms, double weak_ms) {
      const int64_t start = start_ns;
      const int64_t strong_work = static_cast<int64_t>(strong_ms * 1e6 + 0.5);
      const int64_t weak_work = static_cast<int64_t>(weak_ms * 1e6 + 0.5);
      const int64_t base_strong = std::max(start, done_strong);
      const int64_t base_weak = std::max(start, done_weak);
      done_strong = base_strong + strong_work;
      done_weak = base_weak + weak_work;
      Change c = eng.observe(tick++, start, done_strong, done_weak);
      if (c.changed) {
        changes.push_back(c);
        change_starts.push_back(start);
      }
      const int64_t next = start + panel_ns;
      const int64_t prev = start_ns;
      start_ns = next;
      now_ns = next;
      (void) prev;
      return c;
    }

    /// 以固定強卡時間和「目前級數 → 弱卡時間」的表跑 frames 幀
    void run_frames(int frames, double strong_ms, const double weak_ms[asymlevel::kLevelCount]) {
      for (int i = 0; i < frames; ++i) step_ms(strong_ms, weak_ms[eng.level()]);
    }

    void run_until_ms(int64_t until_ns, double strong_ms, const double weak_ms[asymlevel::kLevelCount]) {
      while (now_ns < until_ns) step_ms(strong_ms, weak_ms[eng.level()]);
    }
  };

  int frames_for_ms(int64_t panel_ns, int64_t ms) {
    return static_cast<int>((ms * kMs + panel_ns - 1) / panel_ns);
  }

}  // namespace

TEST(DualGpuAsymLevel, ClearRadiiAndDensitiesMatchTheLevelTable) {
  EXPECT_EQ(asymlevel::kInitialLevel, 2);
  EXPECT_EQ(asymlevel::kLevelCount, 4);
  EXPECT_FLOAT_EQ(asymlevel::clear_radius(0, 0.6f), 0.0f);
  EXPECT_NEAR(asymlevel::clear_radius(1, 0.6f), 0.75f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(2, 0.6f), 0.60f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(3, 0.6f), 0.45f, 1e-6f);
  EXPECT_EQ(asymlevel::max_density_level(0), 0);
  EXPECT_EQ(asymlevel::max_density_level(1), 2);  // 2x2
  EXPECT_EQ(asymlevel::max_density_level(2), 3);  // 4x4
  EXPECT_EQ(asymlevel::max_density_level(3), 3);  // 4x4

  // 設定值取代第 2 級，其他兩級按比例
  EXPECT_NEAR(asymlevel::clear_radius(1, 0.8f), 1.0f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(2, 0.8f), 0.8f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(3, 0.8f), 0.6f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(1, 0.5f), 0.625f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(2, 0.5f), 0.5f, 1e-6f);
  EXPECT_NEAR(asymlevel::clear_radius(3, 0.5f), 0.45f, 1e-6f);  // 0.375 夾到下限 0.45
  for (int lv = 1; lv < asymlevel::kLevelCount; ++lv) {
    EXPECT_NEAR(asymlevel::clear_radius(lv, 0.1f), 0.45f, 1e-6f) << lv;  // 再小就不做
  }
  // 預設值（0）用 0.6
  EXPECT_NEAR(asymlevel::clear_radius(2, 0.0f), 0.60f, 1e-6f);

  EXPECT_EQ(asymlevel::target_ns_from_panel(7'840'000), 6'899'200);
  EXPECT_EQ(asymlevel::target_ns_from_panel(12'620'000), 11'105'600);
  EXPECT_EQ(asymlevel::target_ns_from_panel(0), 0);
  EXPECT_EQ(asymlevel::target_ns_from_panel(-1), 0);
}

TEST(DualGpuAsymLevel, StartsAtLevelTwoAndStopsAtLevelThree) {
  Sim s(panel_for_target(6'900'000LL));
  EXPECT_EQ(s.eng.level(), 2);  // 開場從第 2 級開始
  const double weak[4] = {14.0, 11.0, 9.0, 8.0};
  // 目標 6.9ms：第 2 級 9ms 太慢（強卡 3ms，弱卡慢超過 15%）→ 升到第 3 級；第 3 級 8ms 仍慢，但已經是最高級
  for (int i = 0; i < 1000 && s.eng.level() == 2; ++i) s.step_ms(3.0, 9.0);
  ASSERT_EQ(s.changes.size(), 1u);
  EXPECT_EQ(s.changes[0].from, 2);
  EXPECT_EQ(s.changes[0].to, 3);
  EXPECT_STREQ(s.changes[0].why, "weak_slow");
  EXPECT_NEAR(s.changes[0].weak_ms, 9.0, 0.05);
  EXPECT_NEAR(s.changes[0].strong_ms, 3.0, 0.05);
  EXPECT_NEAR(s.changes[0].target_ms, 6.9, 0.01);
  EXPECT_EQ(s.eng.level(), 3);
  // 換級後的前 30 幀不列入
  EXPECT_EQ(s.eng.settle_frames_left(), 30);
  EXPECT_EQ(s.eng.window_samples(), 0);
  const size_t used_before = s.eng.samples_used();
  for (int i = 0; i < 30; ++i) s.step_ms(3.0, 8.0);
  EXPECT_EQ(s.eng.level(), 3);
  EXPECT_EQ(s.eng.samples_used(), used_before);
  EXPECT_GE(s.eng.dropped_settle(), 30u);
  // 第 31 幀後才開始收樣本；第 3 級 8ms 仍超過 6.9ms，但已經是最高級不再換
  s.step_ms(3.0, 8.0);
  EXPECT_EQ(s.eng.samples_used(), used_before + 1);
  s.run_until_ms(8 * kSec, 3.0, weak);
  EXPECT_EQ(s.changes.size(), 1u);
  EXPECT_EQ(s.eng.level(), 3);
}

TEST(DualGpuAsymLevel, WeakTimesTableAtEightyHzAndNinetyHzTargets) {
  const double weak[4] = {14.0, 11.0, 9.0, 8.0};
  // 目標 11.1ms（約 90Hz 面板）：第 2 級 9ms 在 70%～100% 之間，不升也不降
  {
    Sim s(panel_for_target(11'100'000LL));
    s.run_until_ms(12 * kSec, 3.0, weak);
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 2);
  }
  // 從第 0 級開場（測試用）：14ms 超過目標且比強卡慢 → 升到第 1 級，11ms 落在區間內就停住
  {
    Sim s(panel_for_target(11'100'000LL), 0);
    s.run_until_ms(8 * kSec, 3.0, weak);
    ASSERT_EQ(s.changes.size(), 1u);
    EXPECT_EQ(s.changes[0].from, 0);
    EXPECT_EQ(s.changes[0].to, 1);
    EXPECT_EQ(s.eng.level(), 1);
  }
  // 第 1 級 11ms 在 11.1ms 目標內；第 3 級 8ms 也在 70% 以上
  {
    Sim s(panel_for_target(11'100'000LL), 1);
    s.run_until_ms(8 * kSec, 3.0, weak);
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 1);
  }
  {
    Sim s(panel_for_target(11'100'000LL), 3);
    s.run_until_ms(8 * kSec, 3.0, weak);
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 3);
  }
}

TEST(DualGpuAsymLevel, LoadGetsLighterThenHeavierMidway) {
  const int64_t panel = panel_for_target(11'100'000LL);
  const double heavy[4] = {14.0, 11.0, 9.0, 8.0};
  const double light[4] = {8.0, 6.0, 5.0, 4.0};
  Sim s(panel);
  s.run_until_ms(3 * kSec, 3.0, heavy);
  EXPECT_EQ(s.eng.level(), 2);

  // 負載變輕：第 2 級 5ms < 7.77ms 連續 5 秒 → 降第 1 級；6ms 仍 < 7.77ms → 再降第 0 級（8ms 落在區間內）
  s.run_until_ms(18 * kSec, 3.0, light);
  ASSERT_GE(s.changes.size(), 2u);
  EXPECT_EQ(s.changes[0].from, 2);
  EXPECT_EQ(s.changes[0].to, 1);
  EXPECT_STREQ(s.changes[0].why, "weak_fast");
  EXPECT_EQ(s.changes[1].from, 1);
  EXPECT_EQ(s.changes[1].to, 0);
  EXPECT_EQ(s.eng.level(), 0);

  // 之後變重：第 0 級 14ms 超過目標，強卡只有 3ms → 升回第 1 級；第 1 級 11ms 在目標內就停住
  const size_t n = s.changes.size();
  s.run_until_ms(26 * kSec, 3.0, heavy);
  ASSERT_EQ(s.changes.size(), n + 1);
  EXPECT_EQ(s.changes[n].from, 0);
  EXPECT_EQ(s.changes[n].to, 1);
  EXPECT_EQ(s.eng.level(), 1);
}

TEST(DualGpuAsymLevel, StrongCardBottleneckDoesNotUpgrade) {
  // 兩張卡都超過目標，但弱卡沒有比強卡慢 15% 以上（強卡才是瓶頸；弱卡完成後兩張都在等）→ 不升
  {
    Sim s(panel_for_target(6'900'000LL));
    const double weak[4] = {8.0, 8.0, 8.0, 8.0};
    s.run_until_ms(8 * kSec, 9.0, weak);
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 2);
  }
  // 強卡明顯更慢：弱卡 8ms、強卡 15ms → 弱卡不是瓶頸，不升
  {
    Sim s(panel_for_target(6'900'000LL));
    const double weak[4] = {8.0, 8.0, 8.0, 8.0};
    s.run_until_ms(8 * kSec, 15.0, weak);
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 2);
  }
}

TEST(DualGpuAsymLevel, NoiseAndSparseSpikesDoNotFlipTheLevel) {
  const int64_t panel = panel_for_target(11'100'000LL);
  // 基準 9ms 在 7.77～11.1ms 之間；加入小抖動與每 5 幀一次 15ms（20% 的樣本，p75 仍看得到基準）→ 不換級
  {
    Sim s(panel);
    for (int i = 0; i < 1000; ++i) {
      const double jitter = ((i * 37) % 7 - 3) * 0.1;  // ±0.3 ms
      const double weak = (i % 5 == 0) ? 15.0 : 9.0 + jitter;
      s.step_ms(3.0, weak);
    }
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_EQ(s.eng.level(), 2);
  }
  // 偶爾一次很長的卡頓不算，也不讓它推動換級
  {
    Sim s(panel);
    for (int i = 0; i < 1200; ++i) {
      const double weak = (i % 40 == 20) ? 90.0 : 9.0;
      s.step_ms(3.0, weak);
    }
    EXPECT_EQ(s.changes.size(), 0u);
    EXPECT_GE(s.eng.dropped_long(), 20u);
    EXPECT_EQ(s.eng.level(), 2);
  }
}

TEST(DualGpuAsymLevel, VeryLongFramesAreSkippedAndResetTheHold) {
  Sim s(panel_for_target(6'900'000LL));
  // 弱卡 9ms 超過 6.9ms 目標，本來會升；但不到 1 秒就遇到一次 100ms 的長幀，連續計時歸零
  for (int i = 0; i < 80; ++i) s.step_ms(3.0, 9.0);
  EXPECT_EQ(s.eng.level(), 2);
  EXPECT_EQ(s.eng.dropped_long(), 0u);
  const Change long_one = s.step_ms(3.0, 100.0);
  EXPECT_FALSE(long_one.changed);
  EXPECT_EQ(s.eng.dropped_long(), 1u);
  for (int i = 0; i < 80; ++i) s.step_ms(3.0, 9.0);
  EXPECT_EQ(s.eng.level(), 2);  // 長幀把連續時間打斷，還沒滿 1 秒
  for (int i = 0; i < 120; ++i) s.step_ms(3.0, 9.0);
  EXPECT_EQ(s.eng.level(), 3);  // 之後連續超過 1 秒才升
}

// 反例：弱卡持續 22 ms（144 Hz 的 3 個多週期）是最需要省的情況，不可以被當成卡頓整段丟掉
TEST(DualGpuAsymLevel, SteadyVerySlowWeakCardStillUpgrades) {
  Sim s(6'944'444LL, 1);
  for (int i = 0; i < 1200; ++i) s.step_ms(8.0, 22.0);
  EXPECT_EQ(s.eng.dropped_long(), 0u);
  EXPECT_EQ(s.eng.level(), 3);
}

TEST(DualGpuAsymLevel, BusyExcludesWaitingForThePreviousFrame) {
  Engine e;
  e.set_target(3 * kMs, panel_for_target(3 * kMs));
  // 第 1 幀：弱卡做 10ms（這幀很長，不列入統計，但完成時刻要留著）
  const int64_t s1 = 1 * kSec;
  e.observe(1, s1, s1 + 1 * kMs, s1 + 10 * kMs);
  EXPECT_EQ(e.last_busy_weak_ns(), 10 * kMs);
  // 第 2 幀 4ms 後就開始（前一幀還沒畫完，弱卡在排隊）：弱卡做 2ms
  const int64_t s2 = s1 + 4 * kMs;
  e.observe(2, s2, s2 + 1 * kMs, s2 + 8 * kMs);
  // done(2)=s1+12ms，max(start(2),done(1))=s1+10ms → busy=2ms（不是 done-start=8ms）
  EXPECT_EQ(e.last_busy_weak_ns(), 2 * kMs);
  EXPECT_EQ(e.last_busy_strong_ns(), 1 * kMs);
  // 倒序 tick、完成早於開始都不計
  const uint64_t before = e.samples_used();
  e.observe(2, s2 + 8 * kMs, s2 + 9 * kMs, s2 + 10 * kMs);
  e.observe(3, s2 + 16 * kMs, s2 + 15 * kMs, s2 + 18 * kMs);
  EXPECT_EQ(e.samples_used(), before);
  EXPECT_GE(e.dropped_order(), 2u);
}

TEST(DualGpuAsymLevel, DowngradeBounceDoublesTheTrialInterval) {
  const int64_t panel = panel_for_target(10'000'000LL);  // 目標 10ms
  // 第 2 級 6.5ms < 7ms（目標 70%）→ 想降；第 1 級 11ms > 10ms 且比強卡慢 → 很快又升回來
  const double weak[4] = {14.0, 11.0, 6.5, 6.0};
  Sim s(panel);
  s.run_until_ms(45 * kSec, 3.0, weak);

  // 每一次換級之間都隔著換級後的靜止幀（不會在同一幀或下一幀立刻反轉）
  ASSERT_GE(s.changes.size(), 6u);
  for (size_t i = 0; i < s.changes.size(); ++i) {
    if (i == 0) continue;
    EXPECT_EQ(s.changes[i].from, s.changes[i - 1].to);  // 相鄰換級接得起來
    const int64_t gap_frames = (s.change_starts[i] - s.change_starts[i - 1]) / panel;
    EXPECT_GE(gap_frames, asymlevel::kSettleFrames) << i;
  }
  // 前六次是「降 2→1、升 1→2」三次，之後被退避擋住；每次升回來是失敗的試降，退避 10→20→40 秒
  ASSERT_GE(s.changes.size(), 6u);
  EXPECT_EQ(s.changes[0].from, 2);
  EXPECT_EQ(s.changes[0].to, 1);
  EXPECT_EQ(s.changes[1].from, 1);
  EXPECT_EQ(s.changes[1].to, 2);
  const int64_t rise1 = s.change_starts[1];
  const int64_t down2 = s.change_starts[2];
  const int64_t rise2 = s.change_starts[3];
  const int64_t down3 = s.change_starts[4];
  const int64_t rise3 = s.change_starts[5];
  EXPECT_GE(down2 - rise1, 10 * kSec - 2 * panel);   // 第一次失敗後等 10 秒
  EXPECT_GE(down3 - rise2, 20 * kSec - 2 * panel);   // 再失敗等 20 秒
  EXPECT_GE(rise3 - down3, 1 * kSec);                // 升回來也要等靜止＋視窗＋1 秒
  EXPECT_EQ(s.eng.level(), 2);
  EXPECT_GE(s.eng.backoff_ns(), 40 * kSec - 2 * panel);  // 第三次失敗後退避變成 40 秒
  EXPECT_LE(s.eng.backoff_ns(), asymlevel::kBackoffMaxNs);
  EXPECT_GT(s.eng.next_downgrade_allowed_ns(), rise3 + 30 * kSec);
}
