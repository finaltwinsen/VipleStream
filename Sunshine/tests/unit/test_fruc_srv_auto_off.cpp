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

TEST(FrucSrvAutoOff, FullRateSuspendsOnlyWhenClientStoppedFilling) {
  // 1/2 或 1/3 改收全幀：client 已停補
  EXPECT_TRUE(full_rate_suspend(60, 120));
  EXPECT_TRUE(full_rate_suspend(30, 60));
  EXPECT_TRUE(full_rate_suspend(40, 120));
  EXPECT_TRUE(full_rate_suspend(37, 75));  // 開場幀率四捨五入過
  EXPECT_TRUE(full_rate_suspend(72, 144));
  // 三倍降成兩倍、沒變、或又降低：還在補
  EXPECT_FALSE(full_rate_suspend(40, 60));
  EXPECT_FALSE(full_rate_suspend(80, 120));
  EXPECT_FALSE(full_rate_suspend(60, 90));  // 螢幕降到 90 Hz 之後停補：分不出來，照算
  EXPECT_FALSE(full_rate_suspend(60, 60));
  EXPECT_FALSE(full_rate_suspend(60, 40));
  // 不知道開場幀率：照算
  EXPECT_FALSE(full_rate_suspend(0, 60));
  EXPECT_FALSE(full_rate_suspend(-1, 60));
}

TEST(FrucSrvAutoOff, EncoderHeadroomCoversTheFullRateOnce) {
  EXPECT_EQ(encoder_headroom_fps(true, false, 60, 60), 120);  // 1/2 開場
  EXPECT_EQ(encoder_headroom_fps(true, true, 40, 40), 120);  // 1/3 開場
  EXPECT_EQ(encoder_headroom_fps(true, true, 40, 60), 120);  // 退成 1/2 之後重建
  EXPECT_EQ(encoder_headroom_fps(true, false, 0, 60), 120);  // 不知道開場幀率
  // 已經是全幀時重建：不再往上要
  EXPECT_EQ(encoder_headroom_fps(true, false, 60, 120), 0);
  EXPECT_EQ(encoder_headroom_fps(true, true, 40, 120), 0);
  // 沒有協商（一般平面、VR、探測）
  EXPECT_EQ(encoder_headroom_fps(false, true, 60, 60), 0);
  EXPECT_EQ(encoder_headroom_fps(true, false, 60, 0), 0);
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

// §FRUC-SRV-HOPELESS：嚴重停用後的重試用縮短的規則（暖機 1 秒、連續 2 秒就再停），不再拖 6 秒的低幀率。
TEST(FrucSrvAutoOff, SevereRetryProbesQuickly) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_warm_secs + k_severe_secs_to_disable);
  EXPECT_TRUE(m.last_severe);
  EXPECT_DOUBLE_EQ(m.on_disable(), 300.0);
  m.on_reenable();
  EXPECT_TRUE(m.probing);
  EXPECT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_probe_warm_secs + k_probe_severe_secs);
  EXPECT_DOUBLE_EQ(m.on_disable(), 900.0);
  m.on_reenable();
  ASSERT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_probe_warm_secs + k_probe_severe_secs);
  EXPECT_DOUBLE_EQ(m.on_disable(), 1800.0);
  m.on_reenable();
  ASSERT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_probe_warm_secs + k_probe_severe_secs);
  EXPECT_DOUBLE_EQ(m.on_disable(), 1800.0);
}

// 普通超標（沒超過整幀預算）的停用照舊：60／180／300、重試照樣暖機 3 秒。
TEST(FrucSrvAutoOff, OrdinaryDisableKeepsShortBackoffAndFullWarmup) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_EQ(run_until_disable(m, win(0.6 * b, b), 40), k_warm_secs + k_bad_secs_to_disable);
  EXPECT_FALSE(m.last_severe);
  EXPECT_DOUBLE_EQ(m.on_disable(), 60.0);
  m.on_reenable();
  EXPECT_FALSE(m.probing);
  EXPECT_EQ(run_until_disable(m, win(0.6 * b, b), 40), k_warm_secs + k_bad_secs_to_disable);
}

// 重試量得過：穩定 60 秒後退避、嚴重記號、縮短規則都清掉。
TEST(FrucSrvAutoOff, StableAfterSevereClearsProbe) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  ASSERT_GT(run_until_disable(m, win(2.0 * b, b), 30), 0);
  m.on_disable();
  m.on_reenable();
  bool reset = false;
  for (int i = 0; i < k_stable_secs_to_reset; ++i) {
    reset = m.on_window(win(0.1 * b, b), false).stable_reset || reset;
  }
  EXPECT_TRUE(reset);
  EXPECT_EQ(m.retries, 0);
  EXPECT_FALSE(m.last_severe);
  EXPECT_FALSE(m.probing);
}

// 嚴重超標時加粗格子救不回來（實測 32→64 px 是 51→47 ms）：不加粗，直接數到停用。
TEST(FrucSrvAutoOff, IntegratedGpuSkipsCoarsenWhenSevere) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  int n = 0;
  for (int i = 1; i <= 30 && n == 0; ++i) {
    const auto s = m.on_window(win(2.0 * b, b), true);
    EXPECT_NE(s.action, action_e::coarsen);
    if (s.action == action_e::disable) {
      n = i;
    }
  }
  EXPECT_EQ(n, k_warm_secs + k_severe_secs_to_disable);
}

// 沒超過整幀預算的內顯照舊先加粗。
TEST(FrucSrvAutoOff, IntegratedGpuStillCoarsensBelowFullBudget) {
  flat_monitor_t m;
  const double b = budget_ms(60);
  for (int i = 0; i < k_warm_secs; ++i) {
    m.on_window(win(0.9 * b, b), true);
  }
  EXPECT_EQ(m.on_window(win(0.9 * b, b), true).action, action_e::coarsen);
}

TEST(FrucSrvAutoOff, MemoryStartsNextSessionOffUntilRetryTime) {
  using clock = std::chrono::steady_clock;
  memory_t mem;
  const memory_key_t k {1920, 1080, 60, true};
  const auto t0 = clock::now();
  EXPECT_FALSE(mem.lookup(k, t0).known);
  memory_entry_t e;
  e.retries = 2;
  e.severe = true;
  e.retry_at = t0 + std::chrono::seconds(900);
  e.gpu_ms = 45.0;
  mem.remember(k, e);
  // 等待期內的新場次：從停用開始，沿用同一個重試時間
  auto r = mem.lookup(k, t0 + std::chrono::seconds(100));
  EXPECT_TRUE(r.known);
  EXPECT_TRUE(r.start_off);
  EXPECT_EQ(r.entry.retries, 2);
  EXPECT_TRUE(r.entry.retry_at == e.retry_at);
  // 等待期過了：照常開，但退避級數與縮短規則延續
  r = mem.lookup(k, t0 + std::chrono::seconds(1000));
  EXPECT_TRUE(r.known);
  EXPECT_FALSE(r.start_off);
  flat_monitor_t m;
  m.restore(r.entry.retries, r.entry.severe);
  const double b = budget_ms(60);
  EXPECT_EQ(run_until_disable(m, win(2.0 * b, b), 30), k_probe_warm_secs + k_probe_severe_secs);
  EXPECT_DOUBLE_EQ(m.on_disable(), 1800.0);
  // 別的尺寸或幀率不受影響
  EXPECT_FALSE(mem.lookup(memory_key_t {1280, 720, 60, true}, t0).known);
  EXPECT_FALSE(mem.lookup(memory_key_t {1920, 1080, 40, true}, t0).known);
  EXPECT_FALSE(mem.lookup(memory_key_t {1920, 1080, 60, false}, t0).known);
}

// 停用後 client 會要求升幀率（1/3 → 1/2），編碼器重建時估計器是新的：等待期內要照樣停用，不可馬上又打開
TEST(FrucSrvAutoOff, HigherRateInheritsTheWait) {
  using clock = std::chrono::steady_clock;
  memory_t mem;
  const auto t0 = clock::now();
  memory_entry_t e;
  e.retries = 1;
  e.retry_at = t0 + std::chrono::seconds(60);
  mem.remember(memory_key_t {1920, 1080, 30, false}, e);
  const auto r = mem.lookup(memory_key_t {1920, 1080, 45, false}, t0 + std::chrono::seconds(1));
  EXPECT_TRUE(r.known);
  EXPECT_TRUE(r.start_off);
  EXPECT_TRUE(r.entry.retry_at == e.retry_at);
  EXPECT_FALSE(mem.lookup(memory_key_t {1920, 1080, 45, false}, t0 + std::chrono::seconds(61)).known);
  EXPECT_FALSE(mem.lookup(memory_key_t {1920, 1080, 24, false}, t0).known);
  EXPECT_FALSE(mem.lookup(memory_key_t {1280, 720, 45, false}, t0).known);
  EXPECT_FALSE(mem.lookup(memory_key_t {1920, 1080, 45, true}, t0).known);
}

TEST(FrucSrvAutoOff, MemoryExpiresAndForgets) {
  using clock = std::chrono::steady_clock;
  memory_t mem;
  const memory_key_t k {1920, 1080, 60, true};
  const auto t0 = clock::now();
  memory_entry_t e;
  e.retries = 1;
  e.severe = true;
  e.retry_at = t0 + std::chrono::seconds(300);
  mem.remember(k, e);
  // 可以重試之後超過 30 分鐘都沒有場次：丟掉，從頭量
  EXPECT_FALSE(mem.lookup(k, t0 + std::chrono::seconds(300 + 1801)).known);
  EXPECT_TRUE(mem.items.empty());
  mem.remember(k, e);
  mem.forget(k);
  EXPECT_FALSE(mem.lookup(k, t0).known);
}

TEST(FrucSrvAutoOff, StatsLineEveryTenSecondsOnlyWhenNotable) {
  EXPECT_FALSE(stats_line_due(9.9, true, true, 20.0, 16.7));
  EXPECT_TRUE(stats_line_due(10.0, true, false, 1.0, 16.7));  // 開場第一行
  EXPECT_FALSE(stats_line_due(10.0, false, false, 1.0, 16.7));  // 正常：等到 30 秒
  EXPECT_TRUE(stats_line_due(30.0, false, false, 1.0, 16.7));
  EXPECT_TRUE(stats_line_due(10.0, false, true, 1.0, 16.7));  // 已停用
  EXPECT_TRUE(stats_line_due(10.0, false, false, 9.0, 16.7));  // 超過預算一半
}
