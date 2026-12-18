/**
 * @file tests/unit/test_fruc_srv_auto_off.cpp
 * @brief §FRUC-SRV-AUTO-SPLIT：主機協力補幀自動停用的純邏輯（退避、成本超標與來源慢分開、改幀率、VR 退避級數）。
 */
#include "../tests_common.h"

#include <src/fruc_srv_auto_off.h>

using namespace fruc_srv_auto;

namespace {
  window_t win(double cost_ms, double budget, double interval_ms = 0.0) {
    window_t w;
    w.avg_cost_ms = cost_ms;
    w.budget_ms = budget;
    w.have_interval = interval_ms > 0.0;
    w.avg_interval_ms = w.have_interval ? interval_ms : budget;
    return w;
  }

  /// 跑 n 個窗口，回傳第一次要求停用是第幾個（1 起算）；沒有回 0
  int run_until_disable(flat_monitor_t &m, const window_t &w, int n) {
    for (int i = 1; i <= n; ++i) {
      if (m.on_window(w, false).action == action_e::disable) {
        return i;
      }
    }
    return 0;
  }
}  // namespace

TEST(FrucSrvAutoOff, CooldownFollowsSpec60_180_300) {
  EXPECT_DOUBLE_EQ(retry_cooldown_secs(0), 60.0);
  EXPECT_DOUBLE_EQ(retry_cooldown_secs(1), 60.0);
  EXPECT_DOUBLE_EQ(retry_cooldown_secs(2), 180.0);
  EXPECT_DOUBLE_EQ(retry_cooldown_secs(3), 300.0);
  EXPECT_DOUBLE_EQ(retry_cooldown_secs(10), 300.0);
}

TEST(FrucSrvAutoOff, BudgetAndSessionFps) {
  EXPECT_NEAR(budget_ms(60), 16.6667, 1e-3);
  EXPECT_NEAR(budget_ms(30), 33.3333, 1e-3);
  EXPECT_NEAR(budget_ms(0), 16.6667, 1e-3);
  EXPECT_EQ(session_fps(60, 0), 60);
  EXPECT_EQ(session_fps(60, 5994), 60);
  EXPECT_EQ(session_fps(30, 11988), 120);  // x100 優先（Android 一律送）
  EXPECT_EQ(session_fps(0, 0), 60);
}

TEST(FrucSrvAutoOff, FrameCostCountsGpuOnce) {
  // 編碼完才取：GPU 早做完，等待約 0 → 打包＋GPU（跟原本一樣）
  EXPECT_DOUBLE_EQ(frame_cost_ms(0.5, 0.0, 4.4), 4.9);
  // 硬體編碼期間取：Map 等到向量算完（約等於 GPU 時間）→ 不能再加一次 GPU
  EXPECT_DOUBLE_EQ(frame_cost_ms(0.5, 4.2, 4.4), 4.9);
  // 等得比量到的 GPU 時間還久（時間戳還沒回來、或真的卡住）：以等待為準
  EXPECT_DOUBLE_EQ(frame_cost_ms(0.5, 7.0, 4.4), 7.5);
  EXPECT_DOUBLE_EQ(frame_cost_ms(-1.0, -1.0, 0.0), 0.0);
  // 60 fps 預算 16.7 ms：gpu 4.4 ms 的卡不可因為提前取就超過 40%
  EXPECT_LT(frame_cost_ms(0.5, 4.4, 4.4), k_cost_ratio * budget_ms(60));
}

TEST(FrucSrvAutoOff, ClassifySeparatesCostAndSource) {
  const double b = budget_ms(60);
  auto v = classify(win(0.5 * b, b));
  EXPECT_TRUE(v.cost_over);
  EXPECT_FALSE(v.source_slow);
  v = classify(win(0.1 * b, b, 1.5 * b));
  EXPECT_FALSE(v.cost_over);
  EXPECT_TRUE(v.source_slow);
  v = classify(win(0.1 * b, b, 1.2 * b));
  EXPECT_FALSE(v.source_slow);
  // 事件驅動擷取沒有間隔可看：永遠不是來源慢
  v = classify(win(0.1 * b, b));
  EXPECT_FALSE(v.source_slow);
}

TEST(FrucSrvAutoOff, CostOverDisablesAfterWarmupPlus15s) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  // 前 3 秒暖機不算，第 4 秒起連續 15 秒＝第 18 個窗口停用
  EXPECT_EQ(run_until_disable(m, win(0.6 * b, b), 30), k_warm_secs + k_bad_secs_to_disable);
  EXPECT_EQ(m.cost_bad_secs, k_bad_secs_to_disable);
}

TEST(FrucSrvAutoOff, SourceSlowIsLoggedButNeverDisables) {
  if (k_source_slow_disables) {
    GTEST_SKIP() << "來源慢設定成算進停用（k_source_slow_disables）";
  }
  flat_monitor_t m;
  const double b = budget_ms(60);
  int log_lines = 0;
  for (int i = 0; i < 120; ++i) {
    const auto s = m.on_window(win(0.1 * b, b, 2.0 * b), false);
    EXPECT_NE(s.action, action_e::disable);
    EXPECT_FALSE(s.log_cost);
    log_lines += s.log_source ? 1 : 0;
  }
  EXPECT_EQ(m.cost_bad_secs, 0);
  EXPECT_EQ(m.source_slow_secs, 120 - k_warm_secs);
  EXPECT_GT(log_lines, 0);  // 第 1 秒與每 5 秒一行
  EXPECT_LT(log_lines, 30);
}

TEST(FrucSrvAutoOff, SourceSlowDoesNotResetCostStreakButIsCountedAsGoodForVectors) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  for (int i = 0; i < k_warm_secs + 5; ++i) {
    m.on_window(win(0.6 * b, b), false);
  }
  EXPECT_EQ(m.cost_bad_secs, 5);
  // 成本正常、只有來源慢的一秒：向量工作是好的，成本計數歸零
  m.on_window(win(0.1 * b, b, 2.0 * b), false);
  EXPECT_EQ(m.cost_bad_secs, 0);
  EXPECT_EQ(m.good_secs, 1);
}

TEST(FrucSrvAutoOff, TwoDisablesWait60Then180) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_GT(run_until_disable(m, win(0.6 * b, b), 30), 0);
  EXPECT_DOUBLE_EQ(m.on_disable(), 60.0);
  m.on_reenable();
  // 重試後一樣慢：不可從最短重來
  ASSERT_GT(run_until_disable(m, win(0.6 * b, b), 30), 0);
  EXPECT_DOUBLE_EQ(m.on_disable(), 180.0);
  m.on_reenable();
  ASSERT_GT(run_until_disable(m, win(0.6 * b, b), 30), 0);
  EXPECT_DOUBLE_EQ(m.on_disable(), 300.0);
}

TEST(FrucSrvAutoOff, StableSixtySecondsResetsBackoff) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_GT(run_until_disable(m, win(0.6 * b, b), 30), 0);
  m.on_disable();
  m.on_reenable();
  bool reset_seen = false;
  for (int i = 0; i < k_stable_secs_to_reset; ++i) {
    reset_seen = m.on_window(win(0.1 * b, b), false).stable_reset || reset_seen;
  }
  EXPECT_TRUE(reset_seen);
  EXPECT_EQ(m.retries, 0);
  ASSERT_GT(run_until_disable(m, win(0.6 * b, b), 30), 0);
  EXPECT_DOUBLE_EQ(m.on_disable(), 60.0);
}

TEST(FrucSrvAutoOff, RateChangeRestartsWarmupKeepsBackoff) {
  flat_monitor_t m;
  const double b60 = budget_ms(60);
  ASSERT_GT(run_until_disable(m, win(0.6 * b60, b60), 30), 0);
  m.on_disable();
  m.on_reenable();
  for (int i = 0; i < k_warm_secs + 10; ++i) {
    m.on_window(win(0.6 * b60, b60), false);
  }
  EXPECT_EQ(m.cost_bad_secs, 10);
  // 改成 30 fps：同樣 10 ms 的成本在新預算（33.3 ms）下不超標；舊的 10 秒不能留著
  m.on_rate_change();
  EXPECT_EQ(m.cost_bad_secs, 0);
  EXPECT_EQ(m.retries, 1);
  const double b30 = budget_ms(30);
  for (int i = 0; i < 30; ++i) {
    EXPECT_NE(m.on_window(win(0.6 * b60, b30), false).action, action_e::disable);
  }
}

TEST(FrucSrvAutoOff, IntegratedGpuCoarsensBeforeCounting) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  for (int i = 0; i < k_warm_secs; ++i) {
    EXPECT_EQ(m.on_window(win(0.6 * b, b), true).action, action_e::none);
  }
  EXPECT_EQ(m.on_window(win(0.6 * b, b), true).action, action_e::coarsen);
  EXPECT_EQ(m.warm_secs, 0);
  // 加粗之後重新暖機；加不上去（can_coarsen＝false）才開始數
  EXPECT_EQ(run_until_disable(m, win(0.6 * b, b), 30), k_warm_secs + k_bad_secs_to_disable);
}

TEST(FrucSrvAutoOff, VrStreakNotResetByFirstGoodFrameAfterRetry) {
  using clock = std::chrono::steady_clock;
  streak_t st;
  const auto t0 = clock::now();
  // 第一次停用（開場後 20 秒）
  st.on_slow(t0 + std::chrono::seconds(20));
  EXPECT_DOUBLE_EQ(st.on_disable(), 60.0);
  // 60 秒後重試，第一張就不慢：舊的 Linux 規則（開場 15 秒後任何不慢的幀）會在這裡歸零
  const auto retry = t0 + std::chrono::seconds(80);
  st.on_retry(retry);
  EXPECT_FALSE(st.on_good(retry + std::chrono::milliseconds(11)));
  EXPECT_EQ(st.streak, 1);
  // 之後又慢下來 → 第二次停用等 180 秒
  st.on_slow(retry + std::chrono::seconds(5));
  EXPECT_DOUBLE_EQ(st.on_disable(), 180.0);
}

TEST(FrucSrvAutoOff, VrStreakResetsAfter15sClean) {
  using clock = std::chrono::steady_clock;
  streak_t st;
  const auto t0 = clock::now();
  st.on_slow(t0);
  st.on_disable();
  const auto retry = t0 + std::chrono::seconds(60);
  st.on_retry(retry);
  st.on_slow(retry + std::chrono::seconds(2));  // 重試後還慢過一張：從那張起算
  EXPECT_FALSE(st.on_good(retry + std::chrono::seconds(16)));
  EXPECT_TRUE(st.on_good(retry + std::chrono::seconds(18)));
  EXPECT_EQ(st.streak, 0);
  EXPECT_DOUBLE_EQ(st.on_disable(), 60.0);
}

// §FRUC-SRV-SEVERE：成本整個超過一幀預算（平板實測 load 233～470%）時連續 3 秒就停，不等 15 秒。
TEST(FrucSrvAutoOff, SevereCostDisablesAfterWarmupPlus3s) {
  flat_monitor_t m;
  const double b = budget_ms(72);
  EXPECT_EQ(run_until_disable(m, win(2.5 * b, b), 30), k_warm_secs + k_severe_secs_to_disable);
}

TEST(FrucSrvAutoOff, SevereStreakNeedsConsecutiveSeconds) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  for (int i = 0; i < k_warm_secs; ++i) {
    m.on_window(win(2.0 * b, b), false);
  }
  // 嚴重、普通超標、嚴重：嚴重秒數中斷，只剩 15 秒那條規則在數
  EXPECT_NE(m.on_window(win(2.0 * b, b), false).action, action_e::disable);
  EXPECT_NE(m.on_window(win(0.6 * b, b), false).action, action_e::disable);
  EXPECT_NE(m.on_window(win(2.0 * b, b), false).action, action_e::disable);
  EXPECT_NE(m.on_window(win(2.0 * b, b), false).action, action_e::disable);
  const auto s = m.on_window(win(2.0 * b, b), false);
  EXPECT_EQ(s.action, action_e::disable);
  EXPECT_TRUE(s.severe);
}

TEST(FrucSrvAutoOff, SevereStreakClearedByRetry) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_warm_secs + k_severe_secs_to_disable);
  m.on_disable();
  m.on_reenable();
  // 重試後一樣要先暖機
  EXPECT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_warm_secs + k_severe_secs_to_disable);
}

TEST(FrucSrvAutoOff, IntegratedGpuCoarsensBeforeSevere) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  for (int i = 0; i < k_warm_secs; ++i) {
    m.on_window(win(2.0 * b, b), true);
  }
  EXPECT_EQ(m.on_window(win(2.0 * b, b), true).action, action_e::coarsen);
}
