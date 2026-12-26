/**
 * @file tests/unit/test_vr_abr_fast.cpp
 * @brief VipleStream 2.0 §ABR-ADAPT：VR 自適應快速碼率控制器單元測試（第 1、2、3 期）。
 */
#include "../tests_common.h"

#include <cmath>
#include <functional>
#include <random>
#include <tuple>
#include <string>
#include <vector>

#include <src/abr_signals.h>
#include <src/vr/vr_abr_fast.h>
#include <src/vr/vr_abr_outage.h>
#include <src/vr/vr_abr_seed.h>

namespace fast = vr::abr;
using namespace std::chrono_literals;

namespace {
  constexpr int kConfigured100Mbps = 100000;
  constexpr int kConfigured50Mbps = 50000;
  constexpr int kConfigured20Mbps = 20000;

  struct VrAbrFastTest : testing::Test {
    fast::steady::time_point t0 = fast::steady::now();

    /// 輔助函式：讓控制器內部 delay_trend_t 進入過載狀態（模擬網路壅塞）
    void make_trend_overuse(fast::fast_controller_t &c, fast::steady::time_point at) {
      // 5 秒 20 ms 基準，接著急劇上升觸發 delay-trend overuse
      for (int i = 0; i < 50; ++i) {
        c.on_rtt(20, at + i * 100ms);
      }
      double rtt = 20.0;
      for (int i = 1; i <= 20; ++i) {
        rtt += 10.0;
        c.on_rtt(static_cast<int>(rtt), at + 5000ms + i * 100ms);
      }
    }
  };

  /// 穩定在 75 Mbps、事件開始之後有過飽和降碼、applied 被放到 10 Mbps。給分步拉回的測試用。
  struct congestion_episode_t {
    fast::fast_controller_t c{kConfigured100Mbps};
    fast::steady::time_point episode;
    fast::steady::time_point t_sat;

    explicit congestion_episode_t(fast::steady::time_point t0)
        : episode(t0 + 13s), t_sat(t0 + 14s) {
      c.set_cap_kbps(75000);
      c.set_applied_kbps(75000);
      c.on_rates(75000, 75000, t0);  // 開場起點：14 秒後的飽和降碼才算數（開場 10 秒內不算）
      for (auto t = t0; t <= t0 + 12s; t += 100ms) {
        c.set_applied_kbps(75000);
        c.tick(t);
      }
      c.on_rates(40000, 75000, t_sat);  // 收 40、送 75：飽和
      c.on_loss(12, t_sat);
      c.tick(t_sat);
      c.set_applied_kbps(10000);
    }
  };
}  // namespace

// ==============================================================================
// 既有測試更新（因應 §ABR-ADAPT 規則改動更新並在註解說明）
// ==============================================================================

// 1. 單張救不回：§ABR-ADAPT 新規則下，零星丟包需伴隨延遲過載（或剛脫離過載 1.5s 內）才視為壅塞降碼打 9 折（×0.90），原因加註 +delay
TEST_F(VrAbrFastTest, SingleFecFailedCutsByTenPercent) {
  fast::fast_controller_t c(kConfigured100Mbps);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);

  // 延遲平穩時視為隨機丟包，不降碼
  c.on_fec_failed(1, t0);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);
  EXPECT_EQ(c.random_losses(), 1);

  // 注入延遲過載後，救不回事件即判定為壅塞觸發中度降碼（×0.90）
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);  // 先消化 delay-trend 降碼進入 hold/ramp
  c.set_applied_kbps(100000);  // 重設為基準測試

  const auto t_loss = t0 + 10000ms;
  c.on_fec_failed(1, t_loss);
  EXPECT_EQ(c.state(), fast::fast_state_e::cut);
  EXPECT_STREQ(c.last_reason(), "fec-failed-1+delay");

  auto next = c.tick(t_loss);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(*next, 90000);  // 100000 * 0.90 = 90000
  EXPECT_EQ(c.applied_kbps(), 90000);
}

// 2. 1 秒內救不回 ≥ 2 張：伴隨延遲過載時觸發嚴重降碼打 75 折（×0.75），原因加註 +delay
TEST_F(VrAbrFastTest, TwoFecFailedWithinOneSecondCutsByTwentyFivePercent) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t_loss = t0 + 10000ms;
  c.on_fec_failed(2, t_loss);
  EXPECT_EQ(c.state(), fast::fast_state_e::cut);
  EXPECT_STREQ(c.last_reason(), "fec-failed-ge-2+delay");

  auto next = c.tick(t_loss);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(*next, 75000);  // 100000 * 0.75 = 75000
}

// 2b. 1 秒內分批達到 2 張救不回亦觸發嚴重降碼（伴隨延遲過載）
TEST_F(VrAbrFastTest, TwoFecFailedBatchedWithinOneSecond) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t1 = t0 + 10000ms;
  c.on_fec_failed(1, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(*res1, 90000);  // 第 1 張先打 9 折

  // 200 ms 後來第 2 張（1 秒內累積 2 張）
  const auto t2 = t1 + 200ms;
  c.on_fec_failed(1, t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(*res2, 67500);  // 90000 * 0.75 = 67500
}

// 3. 同一秒內第二次嚴重降碼打 60 折（×0.60），原因加註 +delay
TEST_F(VrAbrFastTest, SecondCriticalCutWithinSameSecondCutsToSixtyPercent) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t1 = t0 + 10000ms;
  c.on_loss(2, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(*res1, 75000);  // 100000 * 0.75 = 75000
  EXPECT_STREQ(c.last_reason(), "loss-ge-2+delay");

  // 500 ms 後（同一秒視窗內）第二次嚴重降碼（連線 dropBlock）
  const auto t2 = t1 + 500ms;
  c.on_drop_block(t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(*res2, 60000);  // 基準 100000 * 0.60 = 60000
  EXPECT_STREQ(c.last_reason(), "drop-block+delay");
}

// §VR-ABR-CUT-NO-RAISE：第一刀之後舊 AIMD 把 applied 砍半，同一秒第二刀不可用舊基準把碼率拉高。
// 要繼續降（以砍半後的 applied × 同一個 0.60），不是停在原地，更不是拉回 60000。
TEST_F(VrAbrFastTest, SecondCriticalCutAfterExternalHalveStaysBelowApplied) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t1 = t0 + 10000ms;
  c.on_loss(2, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(*res1, 75000);  // 第一刀：100000 × 0.75，基準留在 100000

  c.set_applied_kbps(37500);  // 舊 AIMD（丟包 ≥ 30%）再砍半

  const auto t2 = t1 + 500ms;
  c.on_drop_block(t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_LT(*res2, 37500);
  EXPECT_EQ(*res2, static_cast<int>(37500 * 0.60f));  // 不是舊基準 100000 × 0.60 = 60000
  EXPECT_STREQ(c.last_reason(), "drop-block+delay");
}

// 同一條規則的飽和分支（V-4：17187 被拉回 48125）。收／送 = 0.8 時飽和係數約 0.76，
// 第二刀係數是 min(飽和係數, 0.70)＝0.70。外部砍半之後要從砍半後的 applied 再乘 0.70。
TEST_F(VrAbrFastTest, SecondSaturatedCutAfterExternalHalveStaysBelowApplied) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(100000);
  c.set_applied_kbps(100000);
  c.on_rates(100000, 100000, t0);  // 開場起點，後面的飽和降碼才算數
  const auto t1 = t0 + 20s;
  c.on_rates(80000, 100000, t1);  // 收 80、送 100
  c.on_loss(12, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());

  const int half = *res1 / 2;
  c.set_applied_kbps(half);

  const auto t2 = t1 + 500ms;
  c.on_loss(12, t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_LT(*res2, half);
  EXPECT_EQ(*res2, static_cast<int>(std::round(half * 0.70)));
}

// §VR-ABR-CUT-NO-RAISE：pending 是上一拍排好的降碼。外部把 applied 砍到 pending 以下之後，
// tick 不可以把那個 pending 套回去把碼率拉高。
TEST_F(VrAbrFastTest, PendingCutDoesNotRaiseAfterExternalDrop) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t_loss = t0 + 10000ms;
  c.on_loss(2, t_loss);           // 排入 100000 × 0.75＝75000，applied 還是 100000
  c.set_applied_kbps(50000);      // 外部砍到 pending 以下
  const int before = c.applied_kbps();
  auto r = c.tick(t_loss);
  EXPECT_FALSE(r.has_value());
  EXPECT_EQ(c.applied_kbps(), before);
  EXPECT_EQ(c.applied_kbps(), 50000);
  EXPECT_EQ(c.state(), fast::fast_state_e::hold);
}

// 同秒第二刀：外部降碼剛好落在「基準 × 係數」上時，仍要以現在的 applied 再乘同一個係數，不能停在原地。
TEST_F(VrAbrFastTest, SecondCriticalCutAtFromBaseKeepsCutting) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t1 = t0 + 10000ms;
  c.on_loss(2, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());
  EXPECT_EQ(*res1, 75000);

  const int from_base = static_cast<int>(100000 * 0.60f);  // 第二刀用的舊基準 × 0.60
  c.set_applied_kbps(from_base);

  const auto t2 = t1 + 500ms;
  c.on_drop_block(t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(*res2, static_cast<int>(from_base * 0.60f));
  EXPECT_LT(*res2, from_base);
}

// 飽和分支的同一種邊界：from_base 剛好等於 applied 時，第二刀要繼續降。
TEST_F(VrAbrFastTest, SecondSaturatedCutAtFromBaseKeepsCutting) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(100000);
  c.set_applied_kbps(100000);
  c.on_rates(100000, 100000, t0);
  const auto t1 = t0 + 20s;
  c.on_rates(80000, 100000, t1);  // 飽和係數 0.76，第二刀係數是 min(0.76, 0.70)＝0.70
  c.on_loss(12, t1);
  auto res1 = c.tick(t1);
  ASSERT_TRUE(res1.has_value());

  const int from_base = static_cast<int>(std::round(100000 * 0.70));
  c.set_applied_kbps(from_base);

  const auto t2 = t1 + 500ms;
  c.on_loss(12, t2);
  auto res2 = c.tick(t2);
  ASSERT_TRUE(res2.has_value());
  EXPECT_EQ(*res2, static_cast<int>(std::round(from_base * 0.70)));
  EXPECT_LT(*res2, from_base);
}

// 4. HOLD 期間禁止任何碼率回升
TEST_F(VrAbrFastTest, HoldPeriodProhibitsBitrateRamping) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t_cut = t0 + 10000ms;
  c.on_loss(2, t_cut);
  auto res = c.tick(t_cut);
  ASSERT_TRUE(res.has_value());
  EXPECT_EQ(*res, 75000);
  EXPECT_EQ(c.state(), fast::fast_state_e::hold);

  // 在 HOLD 冷卻期間內（未滿 600 ms），tick 不得回升任何碼率
  EXPECT_FALSE(c.tick(t_cut + 200ms).has_value());
  EXPECT_FALSE(c.tick(t_cut + 400ms).has_value());
  EXPECT_FALSE(c.tick(t_cut + 590ms).has_value());
  EXPECT_EQ(c.state(), fast::fast_state_e::hold);
  EXPECT_EQ(c.current_target_kbps(), 75000);
}

// 5. 自適應 RAMP 平滑回升：隨 base RTT 動態調整間隔與步長
//    §ABR-ADAPT 新規則：HOLD 與 RAMP 間隔隨 base RTT 縮放，回升初期採乘法增加
TEST_F(VrAbrFastTest, AdaptiveRampTimingAndStep) {
  fast::fast_controller_t c(kConfigured100Mbps);
  // 給定穩定 base 200 ms
  for (int i = 0; i < 50; ++i) {
    c.on_rtt(200, t0 + i * 100ms);
  }
  const auto t_cut = t0 + 5000ms;
  // 透過 12 筆 persistent 丟包觸發降碼
  c.on_loss(12, t_cut);
  c.tick(t_cut);
  EXPECT_EQ(c.applied_kbps(), 75000);
  EXPECT_EQ(c.state(), fast::fast_state_e::hold);

  // base 200 ms 時 HOLD 長度 = 8 * 200 = 1600 ms
  EXPECT_FALSE(c.tick(t_cut + 1590ms).has_value());
  c.tick(t_cut + 1600ms);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);

  // base 200 ms 時 RAMP 間隔 = clamp(4 * 200, 250, 1000) = 800 ms
  // 滿 800 ms（t_cut + 2400ms）第一次回升：乘法步長 = 75000 * 0.08 * 0.8s = 4800 kbps
  EXPECT_FALSE(c.tick(t_cut + 2390ms).has_value());
  auto r1 = c.tick(t_cut + 2400ms);
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(*r1, 79800);  // 75000 + 4800 = 79800
}

// 6. 下限：§ABR-ADAPT 改為技術最低值 k_floor_tech_kbps = 2000 kbps，不再採用 10 Mbps / 30%
TEST_F(VrAbrFastTest, LowerBoundFloorProtection) {
  // 案例 A：設定 20 Mbps，舊規則下限為 10 Mbps；新規則技術下限為 2 Mbps (2000 Kbps)
  {
    fast::fast_controller_t c(kConfigured20Mbps);
    EXPECT_EQ(c.floor_kbps(), 2000);

    make_trend_overuse(c, t0);
    c.tick(t0 + 7000ms);

    auto t = t0 + 10000ms;
    for (int i = 0; i < 15; ++i) {
      t += 2000ms;
      c.on_loss(2, t);
      c.tick(t);
    }
    // 應降至 2000 kbps 且不得低於 2000
    EXPECT_EQ(c.applied_kbps(), 2000);
  }

  // 案例 B：設定 100 Mbps，舊規則下限為 30 Mbps；新規則技術下限仍為 2 Mbps (2000 Kbps)
  {
    fast::fast_controller_t c(kConfigured100Mbps);
    EXPECT_EQ(c.floor_kbps(), 2000);
  }

  // 案例 C：設定碼率低於 2000 kbps（如 1500 kbps）時，下限不可高於設定值（保留 B039-2）
  {
    fast::fast_controller_t c(1500);
    EXPECT_EQ(c.floor_kbps(), 1500);
  }
}

// 7. 防振盪：RAMP 中 5 秒內再次降碼 -> 上限暫壓至 applied × 0.85 維持 30 秒（整段保留）
TEST_F(VrAbrFastTest, AntiOscillationPenaltyThirtySeconds) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t_cut1 = t0 + 10000ms;
  c.on_loss(2, t_cut1);
  c.tick(t_cut1);  // target = 75000, 進入 hold

  // 解除 HOLD 進入 RAMP
  c.tick(t_cut1 + 2000ms);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);

  // 回升到 79000
  c.set_applied_kbps(79000);

  // 於進入 RAMP 後 2 秒遭遇阻力再次降碼，applied 為 79000，防振盪上限 penalty_cap = 79000 * 0.85 = 67150
  const auto t_cut2 = t_cut1 + 3000ms;
  c.on_loss(2, t_cut2);
  auto cut2 = c.tick(t_cut2);
  ASSERT_TRUE(cut2.has_value());
  EXPECT_EQ(*cut2, 59250);  // 79000 * 0.75 = 59250

  // 解除 HOLD 再次進入 RAMP
  c.tick(t_cut2 + 2000ms);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);

  // 期間持續回升，但必須受限於 penalty_cap (67150)，維持 30 秒
  auto t = t_cut2 + 2000ms;
  while (t < t_cut2 + 29000ms) {
    t += 1000ms;
    c.tick(t);
    EXPECT_LE(c.current_target_kbps(), 67150);
  }

  // 超過 30 秒後防振盪懲罰解除，上限恢復為 100000
  EXPECT_EQ(c.effective_cap_kbps(t_cut2 + 35000ms), 100000);
}

// 8. 訊號來源判定：LATCH 延遲中度降碼、送達率低中度降碼、delay-trend 快速降碼
TEST_F(VrAbrFastTest, ModerateAndCriticalSignalSources) {
  // LATCH 連續 2 筆 slack < -1000 us 觸發中度降碼（不改行為）
  {
    fast::fast_controller_t c(kConfigured100Mbps);
    c.on_latch_slack(-1200, t0);
    EXPECT_EQ(c.state(), fast::fast_state_e::healthy);
    c.on_latch_slack(-1500, t0 + 100ms);
    EXPECT_EQ(c.state(), fast::fast_state_e::cut);
    EXPECT_STREQ(c.last_reason(), "latch-slack-late");
    auto next = c.tick(t0 + 100ms);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 90000);
  }

  // 主連線送達率 < 90% 伴隨延遲過載時觸發中度降碼
  {
    fast::fast_controller_t c(kConfigured100Mbps);
    make_trend_overuse(c, t0);
    c.tick(t0 + 7000ms);
    c.set_applied_kbps(100000);

    const auto t = t0 + 10000ms;
    c.on_delivery(88.5, t);
    EXPECT_EQ(c.state(), fast::fast_state_e::cut);
    EXPECT_STREQ(c.last_reason(), "delivery-low+delay");
    auto next = c.tick(t);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(*next, 90000);
  }

  // RTT 膨脹由 delay_trend_t 判定：進入 overuse 時觸發 delay-trend 降碼（單次 ×0.85）
  {
    fast::fast_controller_t c(kConfigured100Mbps);
    // 5 秒 base 20 ms
    for (int i = 0; i < 50; ++i) {
      c.on_rtt(20, t0 + i * 100ms);
      EXPECT_EQ(c.state(), fast::fast_state_e::healthy);
    }
    // 急劇上升觸發 delay-trend
    double rtt = 20.0;
    bool cut_triggered = false;
    for (int i = 1; i <= 20; ++i) {
      rtt += 10.0;
      const auto t = t0 + 5000ms + i * 100ms;
      c.on_rtt(static_cast<int>(rtt), t);
      auto res = c.tick(t);
      if (res.has_value() && !cut_triggered) {
        cut_triggered = true;
        EXPECT_STREQ(c.last_reason(), "delay-trend");
        EXPECT_EQ(*res, 85000);  // 100000 * 0.85 = 85000
      }
    }
    EXPECT_TRUE(cut_triggered);
  }
}

// ==============================================================================
// 任務 §ABR-ADAPT 第 1 期第 1 段新增測試（情境 6 ~ 10）
// ==============================================================================

// 6. 控制器：行動網路抖動＋零星丟包不降碼
//    fast_controller_t(20000)，餵情境 1 的 RTT，並每 3 s on_fec_failed(1) 一次，跑 60 s，每 100 ms tick
//    -> 碼率不得低於 20000 × 0.9，random_losses() > 0。
TEST_F(VrAbrFastTest, ControllerMobileJitterAndSporadicLossDoesNotCut) {
  fast::fast_controller_t c(kConfigured20Mbps);
  std::mt19937 rng(1);
  std::uniform_real_distribution<double> dist(0.0, 25.0);

  for (int i = 0; i < 600; ++i) {
    const auto t = t0 + i * 100ms;
    const double rtt = 38.0 + dist(rng);
    c.on_rtt(static_cast<int>(rtt), t);

    if (i > 0 && i % 80 == 0) {  // 每 8 秒一次 FEC 救不回 (n=1)：20 秒視窗內最多 3 次，低於 §ABR-LOSSRATE 門檻
      c.on_fec_failed(1, t);
    }

    c.tick(t);
  }

  EXPECT_GE(c.applied_kbps(), static_cast<int>(kConfigured20Mbps * 0.9));
  EXPECT_GT(c.random_losses(), 0);
  EXPECT_EQ(c.cuts(), 0);
}

// 7. 控制器：持續大量丟包仍會降
//    同上但每 200 ms on_fec_failed(2) -> 3 s 內要降碼，原因含 +persistent。
TEST_F(VrAbrFastTest, ControllerPersistentHeavyLossTriggersCut) {
  fast::fast_controller_t c(kConfigured20Mbps);
  std::mt19937 rng(1);
  std::uniform_real_distribution<double> dist(0.0, 25.0);

  bool cut_triggered = false;
  std::string cut_reason = "";
  double cut_latency_sec = -1.0;

  for (int i = 0; i < 30; ++i) {  // 最長跑 3 秒
    const auto t = t0 + i * 100ms;
    const double rtt = 38.0 + dist(rng);
    c.on_rtt(static_cast<int>(rtt), t);

    if (i % 2 == 0) {  // 每 200 ms 丟包 2 張 (每秒累計 10 權重)
      c.on_fec_failed(2, t);
    }

    auto res = c.tick(t);
    if (res.has_value() && !cut_triggered) {
      cut_triggered = true;
      cut_reason = c.last_reason();
      cut_latency_sec = i * 0.1;
    }
  }

  EXPECT_TRUE(cut_triggered);
  EXPECT_LE(cut_latency_sec, 3.0);
  EXPECT_NE(cut_reason.find("+persistent"), std::string::npos);
}

// 8. 控制器：bufferbloat 降碼並回升
//    configured 50000，情境 3 的延遲上升 -> 降碼（原因 delay-trend）；
//    之後 RTT 回到 base -> 最終爬回 ≥ 45000，並驗證回升前段是乘法（單步增量隨 applied 變大）。
TEST_F(VrAbrFastTest, ControllerBufferbloatCutAndRampRecovery) {
  fast::fast_controller_t c(kConfigured50Mbps);

  // 10 秒 base 20 ms 平穩
  for (int i = 0; i < 100; ++i) {
    const auto t = t0 + i * 100ms;
    c.on_rtt(20, t);
    c.tick(t);
  }

  // 開始 bufferbloat 每 100 ms +5 ms
  const auto t_bloat = t0 + 10000ms;
  double rtt = 20.0;
  bool cut_triggered = false;
  for (int i = 1; i <= 20; ++i) {
    rtt += 5.0;
    const auto t = t_bloat + i * 100ms;
    c.on_rtt(static_cast<int>(rtt), t);
    auto res = c.tick(t);
    if (res.has_value() && !cut_triggered) {
      cut_triggered = true;
      EXPECT_STREQ(c.last_reason(), "delay-trend");
    }
  }
  EXPECT_TRUE(cut_triggered);

  // RTT 回復為 base (20 ms)，持續推進觀測回升步長
  const auto t_recover = t_bloat + 2000ms;
  std::vector<int> ramp_steps;
  int prev_applied = c.applied_kbps();

  for (int i = 1; i <= 600; ++i) {
    const auto t = t_recover + i * 100ms;
    c.on_rtt(20, t);
    auto res = c.tick(t);
    if (res.has_value() && std::string(c.last_reason()) == "ramp-clean") {
      ramp_steps.push_back(*res - prev_applied);
      prev_applied = *res;
    }
  }

  // 最終應成功爬回 >= 45000
  EXPECT_GE(c.applied_kbps(), 45000);

  // 驗證回升乘法階段：在 applied < 0.8 * last_congested 時，步長隨 applied 變大
  // 尋找連續兩步乘法階段步長
  bool mult_step_growth_found = false;
  for (size_t i = 1; i < ramp_steps.size(); ++i) {
    if (ramp_steps[i] > ramp_steps[i - 1]) {
      mult_step_growth_found = true;
      break;
    }
  }
  EXPECT_TRUE(mult_step_growth_found);
}

// 9. 下限：連續嚴重丟包可降到 2000 但不低於 2000
TEST_F(VrAbrFastTest, LowerBoundTechFloorProtectionAt2000) {
  fast::fast_controller_t c(kConfigured20Mbps);
  EXPECT_EQ(c.floor_kbps(), 2000);

  // 營造持續延遲過載環境使丟包皆觸發嚴重降碼
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);

  auto t = t0 + 10000ms;
  for (int i = 0; i < 20; ++i) {
    t += 2000ms;
    c.on_loss(5, t);
    c.tick(t);
  }

  EXPECT_EQ(c.applied_kbps(), 2000);
  EXPECT_EQ(c.floor_kbps(), 2000);
}

// 10. HOLD 長度隨 RTT：base 5 ms 時 HOLD ≈ 600 ms；base 200 ms 時 HOLD = 1600 ms
TEST_F(VrAbrFastTest, HoldDurationAdaptsToBaseRtt) {
  // 案例 A：base 5 ms -> 8 * 5 = 40 ms，clamp 至下限 600 ms
  {
    fast::fast_controller_t c(kConfigured20Mbps);
    for (int i = 0; i < 50; ++i) {
      c.on_rtt(5, t0 + i * 100ms);
    }
    const auto t_cut = t0 + 5000ms;
    c.on_loss(12, t_cut);  // 12 筆 persistent 觸發降碼
    c.tick(t_cut);
    EXPECT_EQ(c.state(), fast::fast_state_e::hold);

    // 590 ms 仍處於 HOLD
    EXPECT_FALSE(c.tick(t_cut + 590ms).has_value());
    EXPECT_EQ(c.state(), fast::fast_state_e::hold);

    // 610 ms 已解除 HOLD 轉入 RAMP
    c.tick(t_cut + 610ms);
    EXPECT_EQ(c.state(), fast::fast_state_e::ramp);
  }

  // 案例 B：base 200 ms -> 8 * 200 = 1600 ms
  {
    fast::fast_controller_t c(kConfigured20Mbps);
    for (int i = 0; i < 50; ++i) {
      c.on_rtt(200, t0 + i * 100ms);
    }
    const auto t_cut = t0 + 5000ms;
    c.on_loss(12, t_cut);
    c.tick(t_cut);
    EXPECT_EQ(c.state(), fast::fast_state_e::hold);

    // 1590 ms 仍處於 HOLD
    EXPECT_FALSE(c.tick(t_cut + 1590ms).has_value());
    EXPECT_EQ(c.state(), fast::fast_state_e::hold);

    // 1610 ms 已解除 HOLD 轉入 RAMP
    c.tick(t_cut + 1610ms);
    EXPECT_EQ(c.state(), fast::fast_state_e::ramp);
  }
}

// ==============================================================================
// 任務 §ABR-ADAPT 第 2、3 期新增測試（情境 1 ~ 7）
// ==============================================================================

// 1. OWD 可用時，RTT 劇烈膨脹但 OWD 平穩 -> 不降碼；OWD 膨脹（每 100 ms +5 ms）-> 1 s 內降碼，原因 owd-trend
TEST_F(VrAbrFastTest, OwdActiveSuppressesRttAndTriggersOwdTrendCut) {
  fast::fast_controller_t c(kConfigured50Mbps);

  // 先建立 5 秒平穩基準（RTT = 20 ms，OWD = -300.0 ms 含固定時鐘偏移）
  for (int i = 0; i < 50; ++i) {
    const auto t = t0 + i * 100ms;
    c.on_rtt(20, t);
    c.on_owd(-300.0, t);
    c.tick(t);
  }
  EXPECT_TRUE(c.owd_active(t0 + 4900ms));

  // RTT 劇烈膨脹（每 100 ms +10 ms），但 OWD 維持平穩 -> RTT 雖進 overuse，但因 OWD 可用而不觸發降碼
  const auto t_rtt_spike = t0 + 5000ms;
  int rtt = 20;
  for (int i = 1; i <= 20; ++i) {
    rtt += 10;
    const auto t = t_rtt_spike + i * 100ms;
    c.on_owd(-300.0, t);
    c.on_rtt(rtt, t);
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.trend().state(), fast::trend_state_e::overuse);
  EXPECT_EQ(c.owd_trend().state(), fast::trend_state_e::normal);
  EXPECT_FALSE(c.congested(t_rtt_spike + 2000ms));
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.applied_kbps(), kConfigured50Mbps);

  // OWD 開始膨脹（每 100 ms +5 ms）-> 1 秒內觸發降碼，原因 owd-trend
  const auto t_owd_rise = t_rtt_spike + 2000ms;
  double owd = -300.0;
  bool cut_triggered = false;
  double cut_latency_sec = -1.0;
  for (int i = 1; i <= 20; ++i) {
    owd += 5.0;
    const auto t = t_owd_rise + i * 100ms;
    c.on_owd(owd, t);
    auto res = c.tick(t);
    if (res.has_value() && !cut_triggered) {
      cut_triggered = true;
      cut_latency_sec = i * 0.1;
      EXPECT_STREQ(c.last_reason(), "owd-trend");
      EXPECT_EQ(*res, 42500);  // 50000 * 0.85 = 42500
      EXPECT_TRUE(c.congested(t));
    }
  }
  EXPECT_TRUE(cut_triggered);
  EXPECT_LE(cut_latency_sec, 1.0);
}

// 2. OWD 停 3 s 後 -> 回到看 RTT（RTT 膨脹會觸發 delay-trend）
TEST_F(VrAbrFastTest, OwdInactiveAfterThreeSecondsFallsBackToRtt) {
  fast::fast_controller_t c(kConfigured50Mbps);

  // 前 5 秒同時餵 OWD 與 RTT
  for (int i = 0; i < 50; ++i) {
    const auto t = t0 + i * 100ms;
    c.on_rtt(20, t);
    c.on_owd(15.0, t);
  }
  const auto t_last_owd = t0 + 4900ms;
  EXPECT_TRUE(c.owd_active(t_last_owd));

  // OWD 停餵 3 秒，期間 RTT 維持平穩 20 ms
  for (int i = 1; i <= 30; ++i) {
    const auto t = t_last_owd + i * 100ms;
    c.on_rtt(20, t);
    c.tick(t);
  }
  const auto t_after_3s = t_last_owd + 3000ms;
  EXPECT_FALSE(c.owd_active(t_after_3s));

  // 此時 RTT 膨脹（每 100 ms +5 ms）應能正常觸發 delay-trend 降碼
  double rtt = 20.0;
  bool cut_triggered = false;
  for (int i = 1; i <= 20; ++i) {
    rtt += 5.0;
    const auto t = t_after_3s + i * 100ms;
    c.on_rtt(static_cast<int>(rtt), t);
    auto res = c.tick(t);
    if (res.has_value() && !cut_triggered) {
      cut_triggered = true;
      EXPECT_STREQ(c.last_reason(), "delay-trend");
      EXPECT_EQ(*res, 42500);
    }
  }
  EXPECT_TRUE(cut_triggered);
}

// 3. 鏈路飽和：applied 50000、rates recv=20000 send=40000 -> delay 類降碼一步落到 ≈ 50000×0.5=25000（factor 夾在 0.5）；
//    recv=36000 send=40000 -> factor=0.855 -> 夾 0.85
TEST_F(VrAbrFastTest, SaturatedRatesCutDirectlyToLinkCapacity) {
  // 案例 A：recv=20000, send=40000 -> 0.95 * 20000 / 40000 = 0.475 -> clamp 至 0.5 -> 50000 * 0.5 = 25000
  {
    fast::fast_controller_t c(kConfigured50Mbps);
    make_trend_overuse(c, t0);
    c.tick(t0 + 7000ms);
    c.set_applied_kbps(50000);

    const auto t_cut = t0 + 8000ms;
    c.on_rates(20000, 40000, t_cut);
    EXPECT_EQ(c.recv_kbps(), 20000);
    EXPECT_EQ(c.send_kbps(), 40000);

    c.on_loss(2, t_cut);
    auto res = c.tick(t_cut);
    ASSERT_TRUE(res.has_value());
    EXPECT_STREQ(c.last_reason(), "loss-ge-2+delay");
    EXPECT_EQ(*res, 25000);
  }

  // 案例 B：recv=36000, send=40000 (send >= recv * 1.05 = 37800) -> 0.95 * 36000 / 40000 = 0.855 -> clamp 至 0.85
  // 若無 saturated rates，loss-ge-2+delay 原本為 0.75 (37500)；有飽和 rates 則夾在 0.85 (50000 * 0.85 = 42500)
  {
    fast::fast_controller_t c(kConfigured50Mbps);
    make_trend_overuse(c, t0);
    c.tick(t0 + 7000ms);
    c.set_applied_kbps(50000);

    const auto t_cut = t0 + 8000ms;
    c.on_rates(36000, 40000, t_cut);
    c.on_loss(2, t_cut);
    auto res = c.tick(t_cut);
    ASSERT_TRUE(res.has_value());
    EXPECT_STREQ(c.last_reason(), "loss-ge-2+delay");
    EXPECT_EQ(*res, 42500);
  }
}

// 4. 畫質飽和：QP 一直 20 -> RAMP 不回升；QP 改 30 -> 恢復回升
TEST_F(VrAbrFastTest, QualitySaturationBlocksRampUntilQpRises) {
  fast::fast_controller_t c(kConfigured50Mbps);
  for (int i = 0; i < 50; ++i) {
    c.on_rtt(20, t0 + i * 100ms);
  }

  // 先降碼並解除 HOLD 進入 RAMP（applied = 37500）
  const auto t_cut = t0 + 5000ms;
  c.on_loss(12, t_cut);
  c.tick(t_cut);
  EXPECT_EQ(c.applied_kbps(), 37500);

  const auto t_ramp = t_cut + 1000ms;
  c.on_quality(2000, 1, t_ramp);  // HEVC, QP = 20.00 <= 22.00
  c.tick(t_ramp);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);
  EXPECT_TRUE(c.quality_saturated(t_ramp));
  EXPECT_STREQ(c.ramp_block_reason(t_ramp), "quality");

  // 持續 5 秒每 500 ms 餵 QP = 20 -> RAMP 停住不回升
  for (int i = 1; i <= 50; ++i) {
    const auto t = t_ramp + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(2000, 1, t);
    }
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.applied_kbps(), 37500);
  EXPECT_EQ(c.ramps(), 0);

  // QP 改為 30（3000）-> 解除畫質飽和並恢復回升
  const auto t_unblock = t_ramp + 5000ms;
  c.on_quality(3000, 1, t_unblock);
  EXPECT_FALSE(c.quality_saturated(t_unblock));
  EXPECT_STREQ(c.ramp_block_reason(t_unblock), "none");

  for (int i = 1; i <= 20; ++i) {
    const auto t = t_unblock + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(3000, 1, t);
    }
    c.tick(t);
  }
  EXPECT_GT(c.applied_kbps(), 37500);
  EXPECT_GT(c.ramps(), 0);
}

// 5. quality-trim（沒有塞過車＝有餘裕，回收門檻是 QP 6）：QP 一直 6、HEALTHY -> 10 s 後開始每 3 s −5%，cuts() 不變、trims() 增加、狀態不進 HOLD；
//    QP 回到 25 -> 停止 trim 並開始回升
TEST_F(VrAbrFastTest, QualityTrimReducesBitrateWithoutHoldAndRecoversWhenQpRises) {
  fast::fast_controller_t c(kConfigured50Mbps);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);

  // t = 0 起餵 QP = 6 (600)，前 9.9 秒尚未滿 10 秒門檻，不觸發 trim
  c.on_quality(600, 1, t0);
  for (int i = 1; i < 100; ++i) {
    const auto t = t0 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(600, 1, t);
    }
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.trims(), 0);
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.applied_kbps(), 50000);

  // 滿 10 秒（t0 + 10000ms）：第一次 quality-trim（-5% -> 47500），狀態維持 HEALTHY（不進 HOLD）
  const auto t_10s = t0 + 10000ms;
  c.on_quality(600, 1, t_10s);
  auto trim1 = c.tick(t_10s);
  ASSERT_TRUE(trim1.has_value());
  EXPECT_EQ(*trim1, 47500);
  EXPECT_STREQ(c.last_reason(), "quality-trim");
  EXPECT_EQ(c.trims(), 1);
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);

  // 10.1s ~ 12.9s 之間未滿 3 秒間隔，不再次 trim，且因畫質飽和不進入 RAMP
  for (int i = 101; i < 130; ++i) {
    const auto t = t0 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(600, 1, t);
    }
    EXPECT_FALSE(c.tick(t).has_value());
    EXPECT_NE(c.state(), fast::fast_state_e::hold);
  }
  EXPECT_EQ(c.trims(), 1);

  // 滿 13 秒（距上次 trim 滿 3 秒）：第二次 quality-trim（round(47500 * 0.95) = 45125）
  const auto t_13s = t0 + 13000ms;
  c.on_quality(600, 1, t_13s);
  auto trim2 = c.tick(t_13s);
  ASSERT_TRUE(trim2.has_value());
  EXPECT_EQ(*trim2, 45125);
  EXPECT_EQ(c.trims(), 2);
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);

  // QP 回到 25 (2500) -> 停止 trim 並轉入 RAMP 開始回升
  const auto t_recover = t0 + 14000ms;
  c.on_quality(2500, 1, t_recover);
  for (int i = 0; i <= 30; ++i) {
    const auto t = t_recover + i * 100ms;
    if (i > 0 && i % 5 == 0) {
      c.on_quality(2500, 1, t);
    }
    c.tick(t);
  }
  EXPECT_EQ(c.trims(), 2);
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_GT(c.applied_kbps(), 45125);
  EXPECT_GT(c.ramps(), 0);
}

// 5b. §VR-ABR-TRIM-PROP：QP 比門檻低越多，單步收得越多。這個測試沒有塞過車＝§VR-QP-ROOM 的「有餘裕」，門檻是 6：
//     QP 6 -> ×0.95，QP 4 -> ×0.95×2^(-2/12)，QP 1 以下 -> 封頂 −25%
TEST_F(VrAbrFastTest, QualityTrimStepGrowsWithQpGap) {
  auto first_trim = [&](int qp_x100) {
    fast::fast_controller_t c(kConfigured50Mbps);
    for (int i = 0; i < 100; ++i) {
      const auto t = t0 + i * 100ms;
      if (i % 5 == 0) {
        c.on_quality(qp_x100, 1, t);
      }
      EXPECT_FALSE(c.tick(t).has_value());
    }
    c.on_quality(qp_x100, 1, t0 + 10000ms);
    auto r = c.tick(t0 + 10000ms);
    EXPECT_TRUE(r.has_value());
    return r.value_or(0);
  };
  EXPECT_EQ(first_trim(600), 47500);
  EXPECT_EQ(first_trim(400), 42318);
  EXPECT_EQ(first_trim(100), 37500);
  EXPECT_EQ(first_trim(0), 37500);
}

// 5c. §VR-ABR-TRIM-PROP 回程：quality-trim 收下來的碼率，QP 變差時幾步內補回收之前的水準（不超過）
TEST_F(VrAbrFastTest, QualityRestoreReturnsToPreTrimRateQuickly) {
  fast::fast_controller_t c(kConfigured50Mbps);
  auto t = t0;
  // 載入畫面：QP 1，30 秒（有餘裕時的回收門檻是 6，QP 1 每步收到封頂的 −25%）
  for (int i = 0; i <= 300; ++i) {
    t = t0 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(100, 1, t);
    }
    c.tick(t);
  }
  const int low = c.applied_kbps();
  EXPECT_LT(low, 15000);
  EXPECT_EQ(c.cuts(), 0);
  // 進場景：QP 27，10 秒內要回到 3 萬以上、且不超過收之前的 5 萬
  const auto t1 = t;
  for (int i = 1; i <= 100; ++i) {
    t = t1 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(c.applied_kbps() < 30000 ? 2700 : 1800, 1, t);
    }
    c.tick(t);
  }
  EXPECT_GE(c.applied_kbps(), 30000);
  EXPECT_LE(c.applied_kbps(), 50000);
  EXPECT_EQ(c.cuts(), 0);
}

// 6. 解碼：p95 = 0.9×period -> 不回升；連 2 筆 1.1×period -> decode-overload 降 10%；之後 4 s 沒樣本 -> 解除
TEST_F(VrAbrFastTest, DecodeTightBlocksRampAndOverloadCutsByTenPercent) {
  fast::fast_controller_t c(kConfigured50Mbps);
  for (int i = 0; i < 50; ++i) {
    c.on_rtt(20, t0 + i * 100ms);
  }

  // 設定 applied = 40000 並推進 tick 使其進入 RAMP
  const auto t_start = t0 + 5000ms;
  c.set_applied_kbps(40000);
  c.tick(t_start);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);

  // p95 = 0.9 * period (9000 us / 10000 us) -> 解碼吃緊，RAMP 不回升
  c.on_decode(9000, 10000, t_start);
  EXPECT_STREQ(c.ramp_block_reason(t_start), "decode");
  for (int i = 1; i <= 15; ++i) {
    const auto t = t_start + i * 100ms;
    if (i == 10) {
      c.on_decode(9000, 10000, t);
    }
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.applied_kbps(), 40000);
  EXPECT_EQ(c.ramps(), 0);

  // 連續 2 筆 p95 = 1.1 * period (11000 us / 10000 us) -> 觸發 decode-overload 降碼 10%
  const auto t_ov1 = t_start + 2000ms;
  c.on_decode(11000, 10000, t_ov1);
  EXPECT_EQ(c.state(), fast::fast_state_e::ramp);  // 第 1 筆尚未降碼

  const auto t_ov2 = t_start + 3000ms;
  c.on_decode(11000, 10000, t_ov2);
  EXPECT_EQ(c.state(), fast::fast_state_e::cut);
  EXPECT_STREQ(c.last_reason(), "decode-overload");

  auto cut_res = c.tick(t_ov2);
  ASSERT_TRUE(cut_res.has_value());
  EXPECT_EQ(*cut_res, 36000);  // 40000 * 0.90 = 36000

  // 之後 4 秒沒有新 decode 樣本 -> 3 秒有效期限屆滿後解除阻擋並恢復回升
  for (int i = 1; i <= 40; ++i) {
    const auto t = t_ov2 + i * 100ms;
    c.on_rtt(20, t);
    c.tick(t);
  }
  const auto t_after_4s = t_ov2 + 4000ms;
  EXPECT_STREQ(c.ramp_block_reason(t_after_4s), "none");
  EXPECT_GT(c.applied_kbps(), 36000);
  EXPECT_GT(c.ramps(), 0);
}

// 7. ramp_block_reason 依優先序回傳正確（"delay" > "decode" > "quality" > "none"）
TEST_F(VrAbrFastTest, RampBlockReasonFollowsPriorityOrder) {
  fast::fast_controller_t c(kConfigured50Mbps);

  // 初始無任何阻擋 -> "none"
  EXPECT_STREQ(c.ramp_block_reason(t0), "none");

  // 1. 僅畫質飽和（沒有塞過車＝有餘裕，門檻是 QP 10）-> "quality"
  c.on_quality(1000, 1, t0);
  EXPECT_STREQ(c.ramp_block_reason(t0), "quality");

  // 2. 同時解碼吃緊 (p95 = 9000 > 8500) 與畫質飽和 -> 優先回傳 "decode"
  c.on_decode(9000, 10000, t0);
  EXPECT_STREQ(c.ramp_block_reason(t0), "decode");

  // 3. 同時延遲過載、解碼吃緊、畫質飽和 -> 優先回傳 "delay"
  make_trend_overuse(c, t0);
  const auto t_over = t0 + 7000ms;
  c.on_quality(2000, 1, t_over);
  c.on_decode(9000, 10000, t_over);
  EXPECT_STREQ(c.ramp_block_reason(t_over), "delay");

  // 4. 當 OWD 可用且平穩時，delay 改看 OWD（normal），應退回次高優先序 "decode"
  for (int i = 0; i < 10; ++i) {
    c.on_owd(10.0, t_over + i * 50ms);
  }
  const auto t_owd_clean = t_over + 450ms;
  c.on_quality(2000, 1, t_owd_clean);
  c.on_decode(9000, 10000, t_owd_clean);
  EXPECT_STREQ(c.ramp_block_reason(t_owd_clean), "decode");

  // 5. 解碼恢復正常 (p95 = 5000 <= 8500)，應退回 "quality"
  c.on_decode(5000, 10000, t_owd_clean);
  EXPECT_STREQ(c.ramp_block_reason(t_owd_clean), "quality");

  // 6. 畫質不再飽和 (QP = 28 > 22)，應退回 "none"
  c.on_quality(2800, 1, t_owd_clean);
  EXPECT_STREQ(c.ramp_block_reason(t_owd_clean), "none");
}


// §ABR-LOSSRATE（11-04 桌球實測）：延遲平穩但每 3 秒一張救不回 -> 視為跟碼率有關，降 10% 並暫壓上限；不低於 10 Mbps
TEST_F(VrAbrFastTest, SustainedRandomLossCutsByLossRateButNotBelowTenMbps) {
  fast::fast_controller_t c(kConfigured20Mbps);
  std::vector<int> cuts;
  for (int i = 0; i < 3000; ++i) {  // 300 秒
    const auto t = t0 + i * 100ms;
    c.on_rtt(30, t);
    if (i > 0 && i % 30 == 0) {
      c.on_fec_failed(1, t);
    }
    auto r = c.tick(t);
    if (r.has_value() && std::string(c.last_reason()) == "loss-rate") {
      cuts.push_back(*r);
    }
  }
  ASSERT_FALSE(cuts.empty());
  EXPECT_EQ(cuts.front(), 18000);  // 20000 × 0.90
  EXPECT_GE(c.applied_kbps(), 10000);
  EXPECT_GE(c.loss_rate_cuts(), 1);
}

// §ABR-LOSSRATE-VERIFY（11-07 遠端桌球）：丟包頻率跟碼率無關（降碼前後都是每 3 秒一張）-> 30 秒後撤銷、回到原碼率、
// 上限解除，之後 10 分鐘不再因此降
TEST_F(VrAbrFastTest, LossRateCutRevertedWhenLossDoesNotDrop) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);  // 單一連線上限（同 stream.cpp）
  c.set_applied_kbps(75000);
  int firstCutAt = -1, revertAt = -1;
  for (int i = 0; i < 6000; ++i) {  // 600 秒
    const auto t = t0 + i * 100ms;
    c.on_rtt(30, t);
    if (i > 0 && i % 30 == 0) {
      c.on_fec_failed(1, t);
    }
    auto r = c.tick(t);
    if (r.has_value()) {
      c.set_applied_kbps(*r);
      if (firstCutAt < 0 && std::string(c.last_reason()) == "loss-rate") {
        firstCutAt = i;
        EXPECT_EQ(*r, 67500);
      }
      if (revertAt < 0 && std::string(c.last_reason()) == "loss-rate-revert") {
        revertAt = i;
        EXPECT_EQ(*r, 75000);
      }
    }
  }
  ASSERT_GE(firstCutAt, 0);
  ASSERT_GE(revertAt, 0);
  EXPECT_EQ(revertAt - firstCutAt, 300);  // 30 秒試驗
  EXPECT_EQ(c.loss_rate_cuts(), 1);       // 停用 10 分鐘：整場只降這一次
  EXPECT_EQ(c.loss_rate_reverts(), 1);
  EXPECT_EQ(c.applied_kbps(), 75000);
  EXPECT_EQ(c.effective_cap_kbps(t0 + 600s), 75000);  // 丟包率上限已解除，只剩連線上限
}

// §ABR-LOSSRATE-VERIFY：降碼後丟包真的變少（每 3 秒一張 -> 每 15 秒一張）-> 保留這一刀
TEST_F(VrAbrFastTest, LossRateCutKeptWhenLossDrops) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);  // 單一連線上限（同 stream.cpp）
  c.set_applied_kbps(75000);
  int cutAt = -1, maxDuringCap = 0;
  for (int i = 0; i < 1200; ++i) {  // 120 秒
    const auto t = t0 + i * 100ms;
    c.on_rtt(30, t);
    const int every = (cutAt < 0) ? 30 : 150;
    if (i > 0 && i % every == 0) {
      c.on_fec_failed(1, t);
    }
    auto r = c.tick(t);
    if (r.has_value()) {
      c.set_applied_kbps(*r);
      if (cutAt < 0 && std::string(c.last_reason()) == "loss-rate") {
        cutAt = i;
      }
    }
    if (cutAt >= 0 && i > cutAt && i < cutAt + 590) {
      maxDuringCap = std::max(maxDuringCap, c.applied_kbps());
    }
  }
  ASSERT_GE(cutAt, 0);
  EXPECT_EQ(c.loss_rate_reverts(), 0);
  EXPECT_EQ(maxDuringCap, 67500);  // 試驗判定有效：上限照留 60 秒，不會被拉回 75 Mbps
}

// §VR-ABR-OUTAGE：斷訊連刀觸發防振盪上限；拉回斷訊前碼率時要清掉，下一輪不可被壓回去（11-07：29.6 -> 5.9 Mbps）
TEST_F(VrAbrFastTest, OutageRestoreClearsAntiOscillationCap) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.set_applied_kbps(40000);
  for (auto t = t0 + 7000ms; t <= t0 + 20000ms; t += 100ms) {  // 40 Mbps 穩定撐住 13 秒
    c.set_applied_kbps(40000);
    c.tick(t);
  }
  ASSERT_EQ(c.stable_kbps(), 40000);
  const auto t1 = t0 + 20000ms;
  c.on_loss(2, t1);
  c.tick(t1);                       // 40000 -> 30000，HOLD
  c.tick(t1 + 2100ms);              // 進 RAMP
  c.set_applied_kbps(32000);
  c.on_loss(2, t1 + 3000ms);        // RAMP 5 秒內又降 -> 防振盪上限 32000 × 0.85
  c.tick(t1 + 3000ms);
  ASSERT_LT(c.effective_cap_kbps(t1 + 4000ms), 30000);

  EXPECT_EQ(c.on_outage_restored(30000, t1 + 8000ms), 30000);
  EXPECT_EQ(c.effective_cap_kbps(t1 + 8000ms), 100000);
  auto r = c.tick(t1 + 8100ms);
  EXPECT_FALSE(r.has_value());      // 不會被壓回
  EXPECT_EQ(c.applied_kbps(), 30000);
}

// §ABR-RESTORE-STABLE（11-08）：斷訊前的值從沒撐住過（開場 75 Mbps 6 秒就塞）-> 不拉回；
// 撐住 10 秒的值才拉回、而且不超過它；拉回後 5 秒內又塞 -> 穩定值作廢
TEST_F(VrAbrFastTest, OutageRestoreOnlyUpToStableBitrate) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  make_trend_overuse(c, t0);        // 開場就塞（約第 6 秒降碼）
  c.tick(t0 + 6500ms);
  c.set_applied_kbps(20000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 8000ms), 0);
  EXPECT_EQ(c.stable_kbps(), 0);

  // 20 Mbps 撐住 12 秒 -> 穩定值 20000；拉回 75000 只給 20000
  for (auto t = t0 + 8000ms; t <= t0 + 20000ms; t += 100ms) {
    c.set_applied_kbps(20000);
    c.tick(t);
  }
  EXPECT_EQ(c.stable_kbps(), 20000);
  c.set_applied_kbps(8000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 20500ms), 20000);

  // 拉回後 2 秒又塞 -> 穩定值作廢，下一次斷訊不再拉回
  c.on_loss(2, t0 + 22500ms);
  c.tick(t0 + 22500ms);
  EXPECT_EQ(c.stable_kbps(), 0);
  c.set_applied_kbps(10000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 25000ms), 0);
}

// §VR-ABR-STARTUP-RESTORE（11-09）：開場一陣丟包（延遲沒漲）連降到底、還沒有穩定值 -> 拉回斷訊前的一半；
// 拉回後 5 秒內又降碼 -> 這一場不再拉回一半
TEST_F(VrAbrFastTest, StartupOutageRestoresHalfWithoutDelayCongestion) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(9375);
  ASSERT_EQ(c.stable_kbps(), 0);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 5000ms), 37500);
  EXPECT_EQ(c.applied_kbps(), 37500);

  c.on_loss(12, t0 + 7000ms);  // 拉回後 2 秒又降（一次 12 張＝persistent 門檻）
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(10000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 12000ms), 0);
}

// §VR-ABR-STARTUP-HELD（2026-12-06，2.0.444 B1）：開場 5 秒就斷訊，一刀 75000 -> 56250，還沒有穩定值。拉回一半（37500）
// 比現在還低＝不拉，靠回升爬了 73 秒。斷訊前那個碼率已經連續撐住 3 秒以上、沒有降過、事件裡沒有飽和降碼 -> 一步拉回它
namespace {
  /// 開場 75000 撐住 heldFor，接著一刀 persistent 丟包（75000 × 0.75），回傳事件開始時刻
  fast::steady::time_point startup_cut(fast::fast_controller_t &c, fast::steady::time_point t0, std::chrono::milliseconds heldFor) {
    c.set_cap_kbps(75000);
    c.set_applied_kbps(75000);
    for (auto t = t0; t < t0 + heldFor; t += 100ms) {
      c.set_applied_kbps(75000);
      c.tick(t);
    }
    const auto ep = t0 + heldFor;
    c.on_loss(12, ep);
    auto cut = c.tick(ep);
    EXPECT_TRUE(cut.has_value());
    if (cut) {
      EXPECT_EQ(*cut, 56250);
      c.set_applied_kbps(*cut);
    }
    return ep;
  }
}  // namespace

TEST_F(VrAbrFastTest, StartupOutageRestoresHeldRateInOneStep) {
  fast::fast_controller_t c(kConfigured100Mbps);
  const auto ep = startup_cut(c, t0, 5000ms);
  ASSERT_EQ(c.stable_kbps(), 0);
  EXPECT_EQ(c.on_outage_restored(75000, ep + 1700ms, ep), 75000);
  EXPECT_STREQ(c.last_reason(), "outage-restore-held");
  EXPECT_EQ(c.applied_kbps(), 75000);
}

TEST_F(VrAbrFastTest, StartupOutageHeldRuleNeedsEnoughHistory) {
  {
    // 只撐了 2 秒：照舊拉回一半（37500 比現在低＝不拉）
    fast::fast_controller_t c(kConfigured100Mbps);
    const auto ep = startup_cut(c, t0, 2000ms);
    EXPECT_EQ(c.on_outage_restored(75000, ep + 1700ms, ep), 0);
  }
  {
    // 呼叫端不知道事件開始：與以前相同
    fast::fast_controller_t c(kConfigured100Mbps);
    const auto ep = startup_cut(c, t0, 5000ms);
    EXPECT_EQ(c.on_outage_restored(75000, ep + 1700ms), 0);
  }
  {
    // 斷訊前 3 秒內還在爬（低於要拉回的值）：不算撐住
    fast::fast_controller_t c(kConfigured100Mbps);
    c.set_cap_kbps(75000);
    for (auto t = t0; t < t0 + 3000ms; t += 100ms) {
      c.set_applied_kbps(40000);
      c.tick(t);
    }
    for (auto t = t0 + 3000ms; t < t0 + 5000ms; t += 100ms) {
      c.set_applied_kbps(75000);
      c.tick(t);
    }
    const auto ep = t0 + 5000ms;
    c.set_applied_kbps(56250, ep);
    EXPECT_EQ(c.on_outage_restored(75000, ep + 1700ms, ep), 0);
  }
}

TEST_F(VrAbrFastTest, StartupOutageHeldRestoreFailureBlocksTheRule) {
  fast::fast_controller_t c(kConfigured100Mbps);
  const auto ep = startup_cut(c, t0, 5000ms);
  ASSERT_EQ(c.on_outage_restored(75000, ep + 1700ms, ep), 75000);
  // 拉回後 2 秒又降：這一場不再用沒有穩定值的拉回（與拉回一半同一個封鎖）
  const auto t_cut = ep + 3700ms;
  c.on_loss(12, t_cut);
  ASSERT_TRUE(c.tick(t_cut).has_value());
  c.set_applied_kbps(56250);
  const auto ep2 = t_cut;
  EXPECT_EQ(c.on_outage_restored(75000, ep2 + 1700ms, ep2), 0);
}

TEST_F(VrAbrFastTest, StartupOutageHeldRuleNotUsedRemotely) {
  // 外地沒有穩定值時照舊不拉（外地規則自己每秒加兩成，不放大）
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_far_peer(true);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(75000);
  c.tick(t0);  // 起始碼率已經決定，外地判定不再壓低它
  c.update_remote(20, t0 + 50ms);
  ASSERT_TRUE(c.remote());
  for (auto t = t0 + 100ms; t < t0 + 5000ms; t += 100ms) {
    c.set_applied_kbps(75000);
    c.tick(t);
  }
  const auto ep = t0 + 5000ms;
  c.set_applied_kbps(56250, ep);
  EXPECT_EQ(c.on_outage_restored(75000, ep + 1700ms, ep), 0);
}

// §VR-ABR-SATURATED-NO-RESTORE（11-09 午）：鏈路飽和（送出 ≥ 收到 × 1.05）時的降碼＝塞車，6 秒內不做斷訊拉回
TEST_F(VrAbrFastTest, NoOutageRestoreRightAfterSaturatedCut) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(100000);
  c.set_applied_kbps(90000);
  c.on_rates(90000, 90000, t0);  // 開場起點
  const auto t1 = t0 + 20000ms;  // 開場 10 秒以後
  c.on_rates(60000, 90000, t1);  // 送 90、收 60：飽和
  c.on_loss(12, t1);             // persistent（飽和才允許）
  c.tick(t1);
  ASSERT_LT(c.applied_kbps(), 90000);
  c.set_applied_kbps(40000);
  EXPECT_EQ(c.on_outage_restored(90000, t1 + 3000ms), 0);
  EXPECT_EQ(c.on_outage_restored(90000, t1 + 8000ms), 0);  // 沒有穩定值、又塞過：也不拉回一半
}

// §VR-ABR-RESTORE-STEP：塞車事件過了 6 秒也不一步拉回，每次最多翻倍，直到達到目標
TEST_F(VrAbrFastTest, CongestionEpisodeRestoreDoublesUntilTarget) {
  congestion_episode_t f(t0);
  ASSERT_EQ(f.c.stable_kbps(), 75000);
  ASSERT_EQ(f.c.applied_kbps(), 10000);

  EXPECT_EQ(f.c.on_outage_restored(75000, f.t_sat + 3000ms, f.episode), 0);  // 6 秒內仍不拉

  const auto t_step = f.t_sat + 7000ms;
  EXPECT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore-step");
  EXPECT_TRUE(f.c.restore_stepped_this_call());  // stream 靠這個回報部分拉回，不靠回傳值比 want
  EXPECT_EQ(f.c.applied_kbps(), 20000);

  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 100ms, f.episode), 40000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore-step");
  EXPECT_TRUE(f.c.restore_stepped_this_call());

  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 200ms, f.episode), 75000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore");  // 這一階已經到目標，不再是分步
  EXPECT_FALSE(f.c.restore_stepped_this_call());
}

// 分步後 5 秒內外部把碼率降下來：同一個事件之後回 0；換一個 episode_start 才可以再拉
TEST_F(VrAbrFastTest, RestoreStepCutBlocksSameEpisodeUntilANewOne) {
  congestion_episode_t f(t0);
  ASSERT_EQ(f.c.stable_kbps(), 75000);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);

  f.c.set_applied_kbps(12000, t_step + 1s);  // 外部降碼，穩定值不會被清掉
  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 1s, f.episode), 0);
  EXPECT_TRUE(f.c.restore_step_blocked_this_call());
  EXPECT_TRUE(f.c.take_restore_step_block_log());
  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 1500ms, f.episode), 0);
  EXPECT_TRUE(f.c.restore_step_blocked_this_call());
  EXPECT_FALSE(f.c.take_restore_step_block_log());  // 同一個事件只記一次

  // 新事件的起點晚於那次飽和降碼：不是塞車事件，旗標已清，一步拉回穩定值
  const auto episode2 = f.t_sat + 1s;
  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 2s, episode2), 75000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore");
}

// 分步後 5 秒內控制器自己的降碼也封鎖同一個事件。穩定值會被既有的「拉回失敗」清掉，
// 重新撐住之後同一個事件仍回 0；換事件才拉得回去。
TEST_F(VrAbrFastTest, FastCutAfterRestoreStepBlocksSameEpisode) {
  congestion_episode_t f(t0);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);

  const auto t_cut = t_step + 500ms;
  f.c.on_loss(12, t_cut);
  auto cut = f.c.tick(t_cut);
  ASSERT_TRUE(cut.has_value());
  EXPECT_EQ(*cut, 15000);  // 20000 × 0.75，收送樣本已經超過 1 秒，不是飽和刀
  EXPECT_EQ(f.c.on_outage_restored(75000, t_cut + 100ms, f.episode), 0);

  const int held = f.c.applied_kbps();
  for (auto t = t_cut; t <= t_cut + 12s; t += 100ms) {
    f.c.set_applied_kbps(held);
    f.c.tick(t);
  }
  ASSERT_EQ(f.c.stable_kbps(), held);
  f.c.set_applied_kbps(held / 2);
  // 穩定值回來了、也過了飽和降碼的 6 秒，仍因同一個事件的旗標拒絕
  EXPECT_EQ(f.c.on_outage_restored(75000, t_cut + 13s, f.episode), 0);
  const auto episode2 = t_cut + 13s;
  EXPECT_EQ(f.c.on_outage_restored(75000, t_cut + 13s, episode2), held);
}

// 事件裡沒有飽和降碼：有 episode_start 也是一步拉回
TEST_F(VrAbrFastTest, OutageRestoreWithoutSaturatedCutIsOneShot) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(75000);
  for (auto t = t0; t <= t0 + 12s; t += 100ms) {
    c.set_applied_kbps(75000);
    c.tick(t);
  }
  ASSERT_EQ(c.stable_kbps(), 75000);
  c.set_applied_kbps(10000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 13s, t0 + 13s), 75000);
  EXPECT_STREQ(c.last_reason(), "outage-restore");
}

// 飽和降碼在事件開始之前：這次事件裡沒有那一刀，一步拉回
TEST_F(VrAbrFastTest, SaturatedCutBeforeEpisodeStartRestoresInOneStep) {
  congestion_episode_t f(t0);
  ASSERT_EQ(f.c.stable_kbps(), 75000);
  const auto later = f.t_sat + 1s;
  EXPECT_EQ(f.c.on_outage_restored(75000, f.t_sat + 7000ms, later), 75000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore");
}

// 不傳 episode_start：過了 6 秒、有穩定值時仍一步拉回（既有呼叫的結果不變）
TEST_F(VrAbrFastTest, OutageRestoreWithoutEpisodeStartMatchesPreviousBehavior) {
  congestion_episode_t f(t0);
  ASSERT_EQ(f.c.stable_kbps(), 75000);
  ASSERT_EQ(f.c.applied_kbps(), 10000);
  EXPECT_EQ(f.c.on_outage_restored(75000, f.t_sat + 7000ms), 75000);
  EXPECT_STREQ(f.c.last_reason(), "outage-restore");
}

// 分步後先停 hold：每 500 ms 的 tick（乾淨視窗）在 1.5 秒內不得回升，之後第 2 階才是 applied×2。
// 最後一階到達目標，回到 healthy。
TEST_F(VrAbrFastTest, SteppedRestoreHoldBlocksRampUntilSecondStep) {
  congestion_episode_t f(t0);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);
  EXPECT_EQ(f.c.state(), fast::fast_state_e::hold);
  EXPECT_EQ(f.c.applied_kbps(), 20000);

  for (int i = 1; i <= 3; ++i) {  // +500、+1000、+1500 ms，涵蓋整個維持窗
    auto r = f.c.tick(t_step + i * 500ms);
    EXPECT_FALSE(r.has_value()) << "tick +" << (i * 500) << " ms";
    EXPECT_EQ(f.c.applied_kbps(), 20000);
  }

  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 1600ms, f.episode), 40000);
  EXPECT_TRUE(f.c.restore_stepped_this_call());
  EXPECT_EQ(f.c.state(), fast::fast_state_e::hold);

  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 1700ms, f.episode), 75000);
  EXPECT_FALSE(f.c.restore_stepped_this_call());
  EXPECT_STREQ(f.c.last_reason(), "outage-restore");
  EXPECT_EQ(f.c.state(), fast::fast_state_e::healthy);
}

// 分步後 5 秒內的 quality-trim 是省頻寬，不是降碼，不可以封鎖下一階。
TEST_F(VrAbrFastTest, QualityTrimAfterRestoreStepDoesNotBlockNextStep) {
  congestion_episode_t f(t0);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);

  const auto t_trim = t_step + 2s;  // hold 1.5 秒已過，tick 才會做到 quality-trim
  for (auto t = t_trim - 10s; t <= t_trim; t += 1s) {
    f.c.on_quality(600, 1, t);  // QP 6，間隔 1 秒小於 1.5 秒的新鮮窗，連續滿 10 秒
  }
  auto trim = f.c.tick(t_trim);
  ASSERT_TRUE(trim.has_value());
  EXPECT_EQ(*trim, 19000);  // round(20000 × 0.95)
  EXPECT_STREQ(f.c.last_reason(), "quality-trim");

  EXPECT_EQ(f.c.on_outage_restored(75000, t_trim, f.episode), 38000);
  EXPECT_TRUE(f.c.restore_stepped_this_call());
  EXPECT_FALSE(f.c.restore_step_blocked_this_call());
}

// 上限往下夾仍算降碼：分步後 5 秒內要把同一個事件的後續拉回停掉。
TEST_F(VrAbrFastTest, CapCutAfterRestoreStepStillBlocks) {
  congestion_episode_t f(t0);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);

  f.c.set_cap_kbps(15000);
  auto cut = f.c.tick(t_step + 100ms);
  ASSERT_TRUE(cut.has_value());
  EXPECT_EQ(*cut, 15000);

  EXPECT_EQ(f.c.on_outage_restored(75000, t_step + 200ms, f.episode), 0);
  EXPECT_TRUE(f.c.restore_step_blocked_this_call());
}

// 分步後又飽和降碼，6 秒冷卻還沒過也要標成封鎖，呼叫端才印得出那一行。
TEST_F(VrAbrFastTest, BlockedRestoreInsideSaturatedCooldownFlagsTheBlock) {
  congestion_episode_t f(t0);
  const auto t_step = f.t_sat + 7000ms;
  ASSERT_EQ(f.c.on_outage_restored(75000, t_step, f.episode), 20000);

  const auto t_cut = t_step + 500ms;
  f.c.on_rates(10000, 20000, t_cut);  // 新鮮的飽和收送，這一刀才會改寫 last_saturated_cut_
  f.c.on_loss(12, t_cut);
  auto cut = f.c.tick(t_cut);
  ASSERT_TRUE(cut.has_value());
  EXPECT_LT(*cut, 20000);

  const auto t_ask = t_cut + 2000ms;  // 仍在這次飽和降碼的 6 秒內，也在分步後的 5 秒內
  EXPECT_EQ(f.c.on_outage_restored(75000, t_ask, f.episode), 0);
  EXPECT_TRUE(f.c.restore_step_blocked_this_call());
}

// applied > INT_MAX/2 時，applied×2 用 32 位元會溢位成負數、拉回被拒絕。64 位元計算後應一步給到目標。
TEST_F(VrAbrFastTest, RestoreStepMultiplyStaysPositiveAboveIntMaxHalf) {
  constexpr int kBig = 2000000000;
  constexpr int kApplied = 1500000000;  // > INT_MAX/2，×2 超出 int
  static_assert(kApplied > 2147483647 / 2, "must overflow a 32-bit multiply");
  fast::fast_controller_t c(kBig);
  c.on_rates(kBig, kBig, t0);
  for (auto t = t0; t <= t0 + 12s; t += 100ms) {
    c.set_applied_kbps(kBig);
    c.tick(t);
  }
  ASSERT_EQ(c.stable_kbps(), kBig);

  const auto t_cut = t0 + 20s;
  const auto episode = t_cut - 1s;
  c.on_rates(kBig / 2, kBig, t_cut);
  c.on_loss(12, t_cut);
  auto cut = c.tick(t_cut);
  ASSERT_TRUE(cut.has_value());
  c.set_applied_kbps(kApplied);

  EXPECT_EQ(c.on_outage_restored(kBig, t_cut + 7s, episode), kBig);
  EXPECT_FALSE(c.restore_stepped_this_call());
  EXPECT_STREQ(c.last_reason(), "outage-restore");
}

// §ABR-LOSSRATE：零星（每 15 秒一張）不觸發
TEST_F(VrAbrFastTest, SparseRandomLossDoesNotTriggerLossRate) {
  fast::fast_controller_t c(kConfigured100Mbps);
  for (int i = 0; i < 1200; ++i) {
    const auto t = t0 + i * 100ms;
    c.on_rtt(30, t);
    if (i > 0 && i % 150 == 0) {
      c.on_fec_failed(1, t);
    }
    c.tick(t);
  }
  EXPECT_EQ(c.loss_rate_cuts(), 0);
  EXPECT_EQ(c.cuts(), 0);
}

// 11-04：同一次塞車連降兩刀，塞車點要記第一刀前的值；之後回升接近塞車點要慢（每秒 ≤ 0.5%）
TEST_F(VrAbrFastTest, CongestionEpisodeKeepsFirstCutPointAndRampsSlowlyNearIt) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.tick(t0);
  ASSERT_EQ(c.applied_kbps(), 75000);
  make_trend_overuse(c, t0);  // 第一刀 delay-trend
  c.tick(t0 + 7000ms);
  const int after_first = c.applied_kbps();
  ASSERT_LT(after_first, 75000);
  EXPECT_EQ(c.last_congested_kbps(), 75000);
  // 1.6 秒後同一次塞車的第二刀（丟包＋延遲）
  c.on_fec_failed(1, t0 + 7600ms);
  c.tick(t0 + 7600ms);
  EXPECT_EQ(c.last_congested_kbps(), 75000);

  // 延遲回到平穩後回升：從 0.8×75000＝60000 以上起算，每秒最多 +0.5%
  int prev = c.applied_kbps();
  auto prev_t = t0 + 7600ms;
  for (int i = 1; i <= 1200; ++i) {
    const auto t = t0 + 7600ms + i * 100ms;
    c.on_rtt(25, t);
    auto r = c.tick(t);
    if (r.has_value() && std::string(c.last_reason()) == "ramp-clean" && prev >= 60000) {
      const double dt = std::chrono::duration<double>(t - prev_t).count();
      EXPECT_LE(*r - prev, static_cast<int>(prev * 0.005) + 1);
      EXPECT_GE(dt, 0.99);
    }
    if (r.has_value()) {
      prev = *r;
      prev_t = t;
    }
  }
}

// §ABR-RATCHET：30 秒沒再塞車後，塞車點每秒往上放寬 0.1%，最多 +50%
TEST_F(VrAbrFastTest, CongestionPointRelaxesWhenQuiet) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.tick(t0);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  ASSERT_EQ(c.last_congested_kbps(), 75000);
  const int lc0 = c.effective_congested_kbps();
  for (int i = 1; i <= 600; ++i) {  // 60 秒平穩
    const auto t = t0 + 7000ms + i * 100ms;
    c.on_rtt(25, t);
    c.tick(t);
  }
  const int lc60 = c.effective_congested_kbps();
  EXPECT_GE(lc60, static_cast<int>(lc0 * 1.02));
  EXPECT_LE(lc60, static_cast<int>(lc0 * 1.04));
  for (int i = 601; i <= 6500; ++i) {
    const auto t = t0 + 7000ms + i * 100ms;
    c.on_rtt(25, t);
    c.tick(t);
  }
  EXPECT_EQ(c.effective_congested_kbps(), static_cast<int>(75000 * 1.5));
  EXPECT_EQ(c.applied_kbps(), 75000);  // 平穩夠久要回到上限
}

// §ABR-SHORTFALL：沒有延遲趨勢、沒有丟包，但收到的比送出少三成，連續兩次回報就直接降到約收得到的量
TEST_F(VrAbrFastTest, RateShortfallCutsWithoutWaitingForTrend) {
  fast::fast_controller_t c(75000);
  for (int i = 0; i < 50; ++i) {
    c.on_rtt(5, t0 + i * 100ms);
  }
  c.set_applied_kbps(75000);
  const auto t1 = t0 + 6000ms;
  c.on_rates(58600, 84800, t1);
  EXPECT_FALSE(c.tick(t1).has_value());  // 只有一次：還不降
  const auto t2 = t1 + 500ms;
  c.on_rates(58600, 84800, t2);
  auto res = c.tick(t2);
  ASSERT_TRUE(res.has_value());
  EXPECT_STREQ(c.last_reason(), "rate-shortfall+delay");
  // 0.95 × 58600 / 84800 = 0.656 → 75000 × 0.656 ≈ 49200
  EXPECT_NEAR(*res, 49200, 600);
}

// §ABR-SHORTFALL：無線零星掉包造成的小落差（送 80、收 74，約 8%）不降
TEST_F(VrAbrFastTest, SmallRateGapDoesNotCut) {
  fast::fast_controller_t c(75000);
  for (int i = 0; i < 50; ++i) {
    c.on_rtt(5, t0 + i * 100ms);
  }
  c.set_applied_kbps(75000);
  for (int i = 0; i < 6; ++i) {
    const auto t = t0 + 6000ms + i * 500ms;
    c.on_rates(74000, 80000, t);
    EXPECT_FALSE(c.tick(t).has_value());
  }
}

// §ABR-OWD-STALL（11-08 在家）：Wi-Fi 停頓（一段時間收不到、之後一次全到）不是排隊——判過載時最新幾張已回到基準 -> 不降碼
namespace {
  // 144 Hz 逐張餵單向延遲：base_ms 平穩、stall_ms>0 時在 at 那一刻停頓 stall_ms，停頓期間送出的幀在停頓結束時一起到
  struct owd_feeder_t {
    fast::fast_controller_t &c;
    std::chrono::steady_clock::time_point t;
    double jitter_phase = 0.0;
    void steady_for(std::chrono::milliseconds dur, double owd_ms) {
      const auto end = t + dur;
      while (t < end) {
        jitter_phase += 1.0;
        c.on_owd(owd_ms + (static_cast<int>(jitter_phase) % 3) * 0.5, t);  // 0～1 ms 抖動
        c.tick(t);
        t += 6944us;
      }
    }
    void stall(std::chrono::milliseconds stall, double base_owd_ms) {
      const int n = static_cast<int>(stall / 6944us);
      const auto arrive = t + stall;
      for (int i = 0; i < n; ++i) {
        const double waited = std::chrono::duration<double, std::milli>(stall - i * 6944us).count();
        c.on_owd(base_owd_ms + waited, arrive);
      }
      c.tick(arrive);
      t = arrive + 6944us;
    }
  };
}  // namespace

TEST_F(VrAbrFastTest, OwdWifiStallIsNotCongestion) {
  fast::fast_controller_t c(kConfigured50Mbps);
  owd_feeder_t f{c, t0};
  f.steady_for(5000ms, 2.0);
  ASSERT_EQ(c.cuts(), 0);
  // 每隔 3 秒停頓一次 100 ms（11-08 在家 1728 那場：每 30～50 秒一次 20～100 ms）
  for (int k = 0; k < 4; ++k) {
    f.stall(100ms, 2.0);
    f.steady_for(3000ms, 2.0);
  }
  EXPECT_EQ(c.cuts(), 0) << "last reason=" << c.last_reason();
  EXPECT_GT(c.owd_stall_skips(), 0);  // 確實判過載過，是新規則擋下的
  EXPECT_EQ(c.applied_kbps(), kConfigured50Mbps);
  EXPECT_EQ(c.last_congested_kbps(), 0);
}

TEST_F(VrAbrFastTest, OwdQueueBuildupAfterStallStillCuts) {
  fast::fast_controller_t c(kConfigured50Mbps);
  owd_feeder_t f{c, t0};
  f.steady_for(5000ms, 2.0);
  f.stall(100ms, 2.0);
  f.steady_for(3000ms, 2.0);
  const int skips = c.owd_stall_skips();
  // 真的排隊：每張多 0.15 ms（每秒 +21 ms），佇列一直不消
  double owd = 2.0;
  bool cut = false;
  for (int i = 0; i < 144 * 2 && !cut; ++i) {
    owd += 0.15;
    c.on_owd(owd, f.t);
    if (c.tick(f.t).has_value() && std::strcmp(c.last_reason(), "owd-trend") == 0) cut = true;
    f.t += 6944us;
  }
  EXPECT_TRUE(cut);
  EXPECT_EQ(c.owd_stall_skips(), skips);
}

// §VR-NETSEL-HOLD：頭盔通知要切網路後，丟包與延遲都不降碼、隨機丟包不計數；過了那段時間照常降
TEST_F(VrAbrFastTest, NetSwitchHoldSkipsNetworkCuts) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);

  const auto t1 = t0 + 10000ms;
  c.begin_net_switch(8000, t1);
  c.begin_net_switch(2000, t1 + 100ms);  // 重複通知（ENet 與連線各一份）不會縮短
  for (int i = 0; i < 20; ++i) {
    const auto t = t1 + std::chrono::milliseconds(300 * i);
    c.on_loss(5, t);
    c.on_drop_block(t);
    EXPECT_FALSE(c.tick(t).has_value()) << "i=" << i << " reason=" << c.last_reason();
  }
  EXPECT_EQ(c.applied_kbps(), 100000);
  EXPECT_GT(c.net_switch_skips(), 0);
  EXPECT_EQ(c.random_losses(), 0);
  // 解碼過載也擋（畫面一次湧進來時解碼 p95 會被拉高）
  for (int i = 0; i < 10; ++i) {
    const auto t = t1 + 6000ms + std::chrono::milliseconds(200 * i);
    c.on_decode(20000, 6944, t);
    EXPECT_FALSE(c.tick(t).has_value()) << "decode i=" << i << " reason=" << c.last_reason();
  }

  const auto t2 = t1 + 8500ms;
  EXPECT_FALSE(c.net_switch_active(t2));
  c.on_loss(2, t2);
  auto res = c.tick(t2);
  ASSERT_TRUE(res.has_value());
  EXPECT_LT(*res, 100000);
}

// 超過上限的要求只算 20 秒
TEST_F(VrAbrFastTest, NetSwitchHoldIsCapped) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.begin_net_switch(60000, t0);
  EXPECT_TRUE(c.net_switch_active(t0 + 19000ms));
  EXPECT_FALSE(c.net_switch_active(t0 + 20500ms));
}

// ==============================================================================
// 2026-11-13 的四組實驗規則（vr_abr_experimental）已經刪掉。這裡守住刪掉之後的行為＝開關關著時的行為
// ==============================================================================
namespace {
  /// 每 period 一次短暫斷訊（一筆回報掉 13 張），送出與收到相近（沒有持續的落差，只有斷訊那一下收得少）。回傳最後的碼率
  int run_bursty_line(fast::fast_controller_t &c, fast::steady::time_point t0, std::chrono::milliseconds from, std::chrono::milliseconds to,
                      std::chrono::milliseconds period, int *lowest = nullptr) {
    int applied = c.applied_kbps();
    auto next_burst = from + 3000ms;  // 先有幾秒乾淨的收／送回報
    for (auto t = from; t < to; t += 100ms) {
      const auto now = t0 + t;
      c.on_rtt(35, now);
      if (t >= next_burst) {
        c.on_rates(applied * 80 / 100, applied, now);  // 斷訊那一下收到的比送出的少
        c.on_loss(13, now);
        next_burst += period;
      } else {
        c.on_rates(applied, applied, now);
      }
      if (auto r = c.tick(now)) {
        applied = *r;
        c.set_applied_kbps(applied);
      }
      if (lowest && applied < *lowest) {
        *lowest = applied;
      }
    }
    return applied;
  }
}  // namespace

// 區網規則：每 1.5 秒一次成串丟包，照舊每次都降，不判定「跟碼率無關」、不暫停、不因為像斷訊而擋
TEST_F(VrAbrFastTest, BurstyLossKeepsCuttingOnLanRules) {
  fast::fast_controller_t c(75000);
  int lowest = 75000;
  const int end = run_bursty_line(c, t0, 1000ms, 61000ms, 1500ms, &lowest);
  EXPECT_FALSE(c.remote());
  EXPECT_LE(end, 10000);
  EXPECT_GT(c.cuts(), 5);
  EXPECT_STRNE(c.last_reason(), "persistent-revert");
}

// 收到的只剩一成的 4 秒（幾乎全斷）：rate-shortfall 在區網規則下照舊會降，沒有「落差太大算斷訊」的例外
TEST_F(VrAbrFastTest, DeepShortfallStillCutsOnLanRules) {
  fast::fast_controller_t c(25000);
  int applied = 25000;
  int lowest = applied;
  bool by_shortfall = false;
  for (auto t = 1000ms; t < 30000ms; t += 100ms) {
    const auto now = t0 + t;
    c.on_rtt(35, now);
    const bool outage = t >= 15000ms && t < 19000ms;
    if ((t.count() % 500) == 0) {
      c.on_rates(outage ? applied * 10 / 100 : applied, applied, now);
    }
    if (auto r = c.tick(now)) {
      by_shortfall = by_shortfall || std::strcmp(c.last_reason(), "rate-shortfall+delay") == 0;
      applied = *r;
      c.set_applied_kbps(applied);
    }
    lowest = std::min(lowest, applied);
  }
  EXPECT_TRUE(by_shortfall);
  EXPECT_LT(lowest, 20000);
}

// §VR-QP-ROOM：沒有塞過車時用較嚴的門檻（QP 10 才算飽和）；QP 15 在這時不擋回升
TEST_F(VrAbrFastTest, RoomyLinkUsesStricterQualityGates) {
  fast::fast_controller_t c(kConfigured50Mbps);
  EXPECT_TRUE(c.link_roomy(t0));
  EXPECT_EQ(c.qp_saturated_x100(t0), fast::k_fast_qp_saturated_roomy_x100);
  EXPECT_EQ(c.qp_trim_x100(t0), fast::k_fast_qp_trim_roomy_x100);
  c.on_quality(1500, 1, t0);
  EXPECT_STREQ(c.ramp_block_reason(t0), "none");
  c.on_quality(900, 1, t0 + 100ms);
  EXPECT_STREQ(c.ramp_block_reason(t0 + 100ms), "quality");
}

// §VR-QP-ROOM：回收門檻固定 QP 6，不隨線路狀況切換；剛塞過車的 30 秒內停止回升的門檻回到 QP 20
TEST_F(VrAbrFastTest, RecentCongestionUsesLooseSaturationGateButSameTrimGate) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);
  const auto t_loss = t0 + 10000ms;
  c.on_fec_failed(2, t_loss);
  ASSERT_TRUE(c.tick(t_loss).has_value());
  ASSERT_GT(c.last_congested_kbps(), 0);
  const auto t1 = t_loss + 5000ms;
  EXPECT_TRUE(c.recently_congested(t1));
  EXPECT_FALSE(c.link_roomy(t1));
  EXPECT_EQ(c.qp_saturated_x100(t1), fast::k_fast_qp_saturated_x100);
  EXPECT_EQ(c.qp_trim_x100(t1), fast::k_fast_qp_trim_roomy_x100);
}

// §VR-QP-ROOM：接近塞車點（原始塞車點的九成以內）時停止回升的門檻是 QP 20；離開要低過遲滯；150 秒沒再塞車後界線失效
TEST_F(VrAbrFastTest, NearCeilingGateHasHysteresisAndExpires) {
  fast::fast_controller_t c(kConfigured100Mbps);
  make_trend_overuse(c, t0);
  c.tick(t0 + 7000ms);
  c.set_applied_kbps(100000);
  const auto t_loss = t0 + 10000ms;
  c.on_fec_failed(2, t_loss);
  ASSERT_TRUE(c.tick(t_loss).has_value());
  const int ceiling = c.last_congested_kbps();
  ASSERT_GT(ceiling, 0);
  const auto t1 = t_loss + 40000ms;  // 安靜期過了、界線還有效
  ASSERT_FALSE(c.recently_congested(t1));
  const int limit = static_cast<int>(fast::k_fast_roomy_ceiling_ratio * ceiling);  // 40 秒只放寬 1%，仍是八成那一條
  c.set_applied_kbps(limit / 2);
  EXPECT_FALSE(c.near_ceiling(t1));
  EXPECT_EQ(c.qp_saturated_x100(t1), fast::k_fast_qp_saturated_roomy_x100);
  c.set_applied_kbps(static_cast<int>(ceiling * 0.89));
  EXPECT_TRUE(c.near_ceiling(t1));
  EXPECT_EQ(c.qp_saturated_x100(t1), fast::k_fast_qp_saturated_x100);
  // 遲滯：剛好低於界線一點點仍算接近；低過 6% 才離開
  c.set_applied_kbps(static_cast<int>(limit * 1.01 * 0.97));
  EXPECT_TRUE(c.near_ceiling(t1));
  c.set_applied_kbps(static_cast<int>(limit * 0.90));
  EXPECT_FALSE(c.near_ceiling(t1));
  // 150 秒沒再塞車：界線失效，碼率高於塞車點也不算接近
  c.set_applied_kbps(ceiling);
  EXPECT_FALSE(c.near_ceiling(t_loss + 151000ms));
  EXPECT_TRUE(c.link_roomy(t_loss + 151000ms));
}

// ==============================================================================
// §RATE-UNIFIED 第 0 期（2026-11-20）：RTT 嚴重膨脹交給控制器、補包量大停止回升
// ==============================================================================

// 沒有單向延遲的 client：照樣降 ×0.75，但走控制器——有冷卻、記塞車點；冷卻中再來一次不疊刀
TEST_F(VrAbrFastTest, RttSevereWithoutOwdCutsThroughController) {
  using sev = fast::fast_controller_t::rtt_severe_e;
  fast::fast_controller_t c(kConfigured50Mbps);
  c.tick(t0);
  const auto t1 = t0 + 1000ms;
  EXPECT_EQ(c.on_rtt_severe(t1), sev::cut);
  EXPECT_STREQ(c.last_reason(), "rtt-severe+delay");
  EXPECT_LT(c.rtt_severe_owd_excess_ms(), 0.0);  // 沒有單向延遲可看
  auto r = c.tick(t1);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 37500);  // 50000 × 0.75
  EXPECT_EQ(c.state(), fast::fast_state_e::hold);
  EXPECT_EQ(c.last_congested_kbps(), 50000);
  EXPECT_TRUE(c.recently_congested(t1 + 500ms));
  EXPECT_FALSE(c.link_roomy(t1 + 500ms));
  // 冷卻中（沒有 RTT 樣本時冷卻 2 秒）：不處理
  EXPECT_EQ(c.on_rtt_severe(t1 + 500ms), sev::held);
  EXPECT_FALSE(c.tick(t1 + 500ms).has_value());
  EXPECT_EQ(c.cuts(), 1);
  EXPECT_EQ(c.rtt_severe_cuts(), 1);
  // 冷卻過了還是嚴重：再降一刀
  c.tick(t1 + 2100ms);
  EXPECT_EQ(c.on_rtt_severe(t1 + 2200ms), sev::cut);
  r = c.tick(t1 + 2200ms);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 28125);  // 37500 × 0.75
  EXPECT_EQ(c.rtt_severe_cuts(), 2);
  EXPECT_EQ(c.rtt_severe_skips(), 0);
}

// 單向延遲可用而且平穩：塞的是上行，不降；單向延遲樣本斷了（回饋到不了）就退回照 RTT 降
TEST_F(VrAbrFastTest, RttSevereWithFlatOwdIsUplinkOnly) {
  using sev = fast::fast_controller_t::rtt_severe_e;
  fast::fast_controller_t c(kConfigured50Mbps);
  for (int i = 0; i < 50; ++i) {
    c.on_owd(20.0, t0 + i * 10ms);
  }
  const auto t1 = t0 + 500ms;
  c.tick(t1);
  EXPECT_EQ(c.on_rtt_severe(t1), sev::uplink_only);
  EXPECT_NEAR(c.rtt_severe_owd_excess_ms(), 0.0, 0.5);
  EXPECT_FALSE(c.tick(t1).has_value());
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.rtt_severe_skips(), 1);
  EXPECT_EQ(c.last_congested_kbps(), 0);
  EXPECT_TRUE(c.link_roomy(t1));
  // 3 秒沒有單向延遲樣本
  const auto t2 = t1 + 3000ms;
  ASSERT_FALSE(c.owd_active(t2));
  EXPECT_EQ(c.on_rtt_severe(t2), sev::cut);
  auto r = c.tick(t2);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 37500);
}

// 單向延遲慢慢墊高（每秒 1 ms，趨勢抓不到）到比這一場的最低值高出 50 ms 以上：影像方向也在排隊，RTT 嚴重膨脹時要降
TEST_F(VrAbrFastTest, RttSevereWithStandingOwdCuts) {
  using sev = fast::fast_controller_t::rtt_severe_e;
  fast::fast_controller_t c(kConfigured50Mbps);
  auto t = t0;
  for (int i = 0; i < 5000; ++i) {  // 100 秒
    t = t0 + i * 20ms;
    c.on_owd(20.0 + i * 0.02, t);
    if (i % 25 == 0) {
      c.tick(t);
    }
  }
  ASSERT_EQ(c.cuts(), 0);  // 趨勢與安全網都沒有判過載
  ASSERT_EQ(c.applied_kbps(), 50000);
  EXPECT_EQ(c.on_rtt_severe(t), sev::cut);
  EXPECT_GE(c.rtt_severe_owd_excess_ms(), fast::k_fast_rtt_severe_owd_excess_ms);
  auto r = c.tick(t);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 37500);
  EXPECT_STREQ(c.last_reason(), "rtt-severe+delay");
}

// 補包量 ≥ 3%：停止回升；降到 1.5% 以下、再過 2 秒才解除（遲滯）；估不出來（−1）的那一輪不算
TEST_F(VrAbrFastTest, RepairLoadBlocksRampWithHysteresis) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  ASSERT_EQ(c.state(), fast::fast_state_e::ramp);
  EXPECT_EQ(c.take_repair_event(t0), 0);
  c.on_repair_load(4.0, t0);
  EXPECT_TRUE(c.repair_tight(t0));
  EXPECT_STREQ(c.ramp_block_reason(t0), "repair");
  EXPECT_EQ(c.take_repair_event(t0), 1);
  EXPECT_EQ(c.take_repair_event(t0), 0);
  // 3 秒、每 500 ms 一筆 2%（比平常多 1.5 個百分點以上）：還擋著
  for (int i = 1; i <= 6; ++i) {
    const auto t = t0 + i * 500ms;
    c.on_repair_load(2.0, t);
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.applied_kbps(), 20000);
  EXPECT_EQ(c.ramps(), 0);
  // 降到 0.5%：最後一次超過門檻（t0+3000）之後 2 秒內仍擋
  for (int i = 7; i <= 9; ++i) {
    const auto t = t0 + i * 500ms;
    c.on_repair_load(i == 8 ? -1.0 : 0.5, t);
    EXPECT_STREQ(c.ramp_block_reason(t), "repair");
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.take_repair_event(t0 + 4500ms), 0);
  // 滿 2 秒：解除、回升
  const auto t_free = t0 + 5000ms;
  c.on_repair_load(0.5, t_free);
  EXPECT_FALSE(c.repair_tight(t_free));
  EXPECT_STREQ(c.ramp_block_reason(t_free), "none");
  EXPECT_EQ(c.take_repair_event(t_free), -1);
  auto r = c.tick(t_free + 250ms);
  ASSERT_TRUE(r.has_value());
  EXPECT_GT(*r, 20000);
  EXPECT_EQ(c.cuts(), 0);
}

// 線路乾淨（補包量 0～1%）：完全不擋，回升照常
TEST_F(VrAbrFastTest, SmallRepairLoadNeverBlocksRamp) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  for (int i = 1; i <= 40; ++i) {
    const auto t = t0 + i * 500ms;
    c.on_repair_load(i % 2 ? 0.0 : 1.0, t);
    EXPECT_FALSE(c.repair_tight(t));
    c.tick(t);
  }
  EXPECT_EQ(c.take_repair_event(t0 + 20000ms), 0);
  EXPECT_GT(c.ramps(), 0);
  EXPECT_GT(c.applied_kbps(), 20000);
  EXPECT_LT(c.repair_floor_pct(), 1.0);
}

// 補包量一直固定在 4%（跟碼率無關的無線成串掉包）：擋 25 秒、碼率沒動、補包量沒變少＝跟碼率無關，放行並當成這條線路
// 平常的量；之後 3 秒平均再多出 3 個百分點才又擋。
// （第二輪審查 C01／C13 改了語意：擋著時平常量不往上學、比的是 3 秒平均，所以平常量是放行時直接設成 4%，
//  單一個 8% 的視窗也不再觸發，要持續約 3 秒）
TEST_F(VrAbrFastTest, RepairUsualLevelIsLearnedSoConstantLoadDoesNotBlockForever) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  for (int i = 0; i <= 90; ++i) {  // 45 秒
    const auto t = t0 + i * 500ms;
    c.on_repair_load(4.0, t);
    if (i == 40) {
      EXPECT_TRUE(c.repair_tight(t));  // 20 秒時還擋著
      EXPECT_STREQ(c.ramp_block_reason(t), "repair");
      EXPECT_DOUBLE_EQ(c.repair_floor_pct(), 0.0);  // 擋著時不往上學
    }
  }
  const auto t1 = t0 + 45000ms;
  EXPECT_FALSE(c.repair_tight(t1));
  EXPECT_STREQ(c.ramp_block_reason(t1), "none");
  EXPECT_EQ(c.repair_unrelated_releases(), 1);
  EXPECT_GT(c.repair_floor_pct(), 2.5);
  EXPECT_LE(c.repair_floor_pct(), 4.0);
  c.on_repair_load(5.0, t1 + 500ms);  // 只多 1 個百分點
  EXPECT_FALSE(c.repair_tight(t1 + 500ms));
  c.on_repair_load(8.0, t1 + 1000ms);  // 單一視窗多了 4 個百分點：3 秒平均還沒到
  EXPECT_FALSE(c.repair_tight(t1 + 1000ms));
  for (int i = 3; i <= 8; ++i) {  // 持續 3 秒
    c.on_repair_load(8.0, t1 + i * 500ms);
  }
  EXPECT_TRUE(c.repair_tight(t1 + 4000ms));
  EXPECT_STREQ(c.ramp_block_reason(t1 + 4000ms), "repair");
}

// 審查 11-21：平常補包量約 14%（高過 floor 上限 10）。放行時 floor 被夾成 10，若再觸發仍用 floor+3＝13，
// 下一個 14% 樣本立刻又擋，放行等於沒有。接受量記的是放行當下的量（不夾 10），連續 14% 不該再擋；升到 20% 以上才再觸發。
TEST_F(VrAbrFastTest, HighUsualRepairLoadStaysReleasedUntilItRisesFurther) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  for (int i = 0; i <= 90; ++i) {  // 45 秒，涵蓋 25 秒判定
    const auto t = t0 + i * 500ms;
    c.on_repair_load(14.0, t);
  }
  const auto t1 = t0 + 45000ms;
  EXPECT_FALSE(c.repair_tight(t1));
  EXPECT_EQ(c.repair_unrelated_releases(), 1);
  EXPECT_DOUBLE_EQ(c.repair_floor_pct(), fast::k_fast_repair_floor_max_pct);  // 14% 被夾成 10
  for (int i = 1; i <= 40; ++i) {  // 放行後再 20 秒的 14%
    const auto t = t1 + i * 500ms;
    c.on_repair_load(14.0, t);
    EXPECT_FALSE(c.repair_tight(t));
  }
  EXPECT_EQ(c.repair_unrelated_releases(), 1);
  const auto t2 = t1 + 20000ms;
  for (int i = 1; i <= 8; ++i) {  // 升到 20%，3 秒平均超過接受量 + 3 後再擋
    c.on_repair_load(20.0, t2 + i * 500ms);
  }
  EXPECT_TRUE(c.repair_tight(t2 + 4000ms));
  EXPECT_STREQ(c.ramp_block_reason(t2 + 4000ms), "repair");
}

// 補包量固定在 14%（跟碼率無關、高過平常量上限 10%）的線路：一開始擋住回升，25 秒後判定跟碼率無關放行，
// 之後同樣的 14% 不再擋，碼率一路加到上限——不會因為補包量本來就高而整場停在開場的碼率
TEST_F(VrAbrFastTest, ConstantHighRepairLoadLetsTheBitrateClimbAfterRelease) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  int applied_at_release = 0;
  fast::steady::time_point released {};
  for (int i = 1; i <= 240; ++i) {  // 120 秒
    const auto t = t0 + i * 500ms;
    c.on_repair_load(14.0, t);
    if (released == fast::steady::time_point {}) {
      if (c.repair_unrelated_releases() == 1) {
        released = t;
        applied_at_release = c.applied_kbps();
      } else if (i >= 8) {
        EXPECT_STREQ(c.ramp_block_reason(t), "repair") << "i=" << i;  // 3 秒平均滿了之後、放行之前一直擋著
      }
    } else {
      EXPECT_FALSE(c.repair_tight(t)) << "i=" << i;
    }
    if (auto r = c.tick(t)) {
      c.set_applied_kbps(*r);
    }
  }
  ASSERT_NE(released, fast::steady::time_point {});
  EXPECT_LE(released - t0, 30000ms);
  EXPECT_EQ(applied_at_release, 20000);  // 擋著時沒有加碼
  EXPECT_EQ(c.repair_unrelated_releases(), 1);
  EXPECT_EQ(c.applied_kbps(), 50000);
  EXPECT_EQ(c.cuts(), 0);
}

// C01：每 1.5 秒有一個視窗補 5%、其餘 0（跟碼率無關的週期性成串補包）。3 秒平均約 1.4～2.1%，從頭到尾都不擋，回升照常
TEST_F(VrAbrFastTest, PeriodicRepairBurstsDoNotBlockRamp) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  int tight_samples = 0;
  for (int i = 1; i <= 120; ++i) {  // 60 秒
    const auto t = t0 + i * 500ms;
    c.on_repair_load(i % 3 == 0 ? 5.0 : 0.0, t);
    tight_samples += c.repair_tight(t) ? 1 : 0;
    c.tick(t);
  }
  EXPECT_EQ(tight_samples, 0);
  EXPECT_LT(c.repair_mean_pct(), 3.0);
  EXPECT_EQ(c.applied_kbps(), 50000);  // 一路爬到上限
}

// C01＋出口：週期性成串補包剛好在開場就碰上一個 5% 的視窗（3 秒平均只有這一筆）而開始擋：碼率沒動、補包量沒變少，
// 25 秒後判定跟碼率無關放行，平常量設成當時的 3 秒平均；之後不再擋，碼率爬到上限
TEST_F(VrAbrFastTest, PeriodicRepairBurstsStartingTightAreReleasedAsUnrelated) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  auto last_tight = t0;
  for (int i = 0; i <= 160; ++i) {  // 80 秒
    const auto t = t0 + i * 500ms;
    c.on_repair_load(i % 3 == 0 ? 5.0 : 0.0, t);
    if (c.repair_tight(t)) {
      last_tight = t;
      EXPECT_EQ(c.applied_kbps(), 20000);  // 擋著時不回升
    }
    c.tick(t);
  }
  EXPECT_TRUE(last_tight > t0);
  EXPECT_LE(last_tight - t0, 27000ms);  // 25 秒判定（加最後 2 秒維持以內）
  EXPECT_EQ(c.repair_unrelated_releases(), 1);
  EXPECT_FALSE(c.repair_related());  // 開始擋之前碼率沒有往上加
  EXPECT_GT(c.repair_floor_pct(), 1.0);
  EXPECT_LT(c.repair_floor_pct(), 2.5);
  EXPECT_EQ(c.applied_kbps(), 50000);
}

namespace {
  /// C13：補包比例隨碼率上升（越加碼補越多）：20 Mbps 時 0%，每多 1 Mbps 多 1 個百分點
  double rising_repair_pct(int applied_kbps) {
    return std::max(0.0, (applied_kbps - 20000) / 1000.0);
  }
}  // namespace

// C13：越加碼補越多。開始擋之前碼率剛往上加過＝可能是加碼造成的：第一階擋 90 秒、之後每一階加倍；擋著期間平常量不往上學。
// 以前（平常量照樣往上學、每階只擋約 25 秒）三分鐘內就爬到平常量的 10% 上限（約 33 Mbps，補包 13%）
TEST_F(VrAbrFastTest, RepairRisingWithBitrateKeepsRampBlocked) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.set_applied_kbps(20000);
  c.tick(t0);
  fast::steady::time_point first_tight {};
  int applied_at_first_tight = 0;
  int applied_at_3min = 0;
  for (int i = 1; i <= 1200; ++i) {  // 10 分鐘
    const auto t = t0 + i * 500ms;
    c.on_repair_load(rising_repair_pct(c.applied_kbps()), t);
    if (c.repair_tight(t) && first_tight == fast::steady::time_point {}) {
      first_tight = t;
      applied_at_first_tight = c.applied_kbps();
      EXPECT_TRUE(c.repair_related());
      EXPECT_EQ(c.repair_judge_s(), 90);
    }
    if (first_tight != fast::steady::time_point {} && t - first_tight < 89000ms) {
      EXPECT_TRUE(c.repair_tight(t));  // 第一階整整擋 90 秒
      EXPECT_EQ(c.applied_kbps(), applied_at_first_tight);
      EXPECT_LT(c.repair_floor_pct(), 1.0);  // 擋著時平常量不往上學
    }
    c.tick(t);
    if (i == 360) {
      applied_at_3min = c.applied_kbps();
    }
  }
  ASSERT_NE(first_tight, fast::steady::time_point {});
  EXPECT_LT(applied_at_first_tight, 26000);  // 補包多出 3 個百分點左右就擋住
  EXPECT_LT(applied_at_3min, 30000);
  EXPECT_LE(c.repair_unrelated_releases(), 3);  // 90＋180＋360 秒：10 分鐘最多放行 3 次
  // 3 秒平均比單一視窗晚約 1.5 秒反應，乘法回升（每秒 +8%）時每一階會多爬一點：實測三階停在約 24.9／29.7／34.8 Mbps
  EXPECT_LT(c.applied_kbps(), 36000);
  EXPECT_EQ(c.cuts(), 0);  // 只擋回升，不降碼
}

// C02：估不出來的那一輪（−1，fast-loss 那種 elapsedMs = 0 的呼叫）完全不算：3 秒平均、平常量、擋不擋都不變
TEST_F(VrAbrFastTest, UnmeasurableRepairWindowIsIgnored) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.on_repair_load(2.0, t0);
  c.on_repair_load(2.0, t0 + 500ms);
  const double mean = c.repair_mean_pct();
  const double floor = c.repair_floor_pct();
  c.on_repair_load(-1.0, t0 + 600ms);
  EXPECT_DOUBLE_EQ(c.repair_mean_pct(), mean);
  EXPECT_DOUBLE_EQ(c.repair_floor_pct(), floor);
  EXPECT_DOUBLE_EQ(c.repair_pct(), 2.0);
  EXPECT_FALSE(c.repair_tight(t0 + 600ms));
}

// ==============================================================================
// 補包比例的視窗（第三輪審查 C07／C08／C09）
// ==============================================================================

namespace {
  /// 和 stream.cpp abr_expected_packets 同一條式子：kbps × 125 ÷ 封包大小 × 秒數
  auto expected_at(int kbps, int pkt = 1392) {
    return [kbps, pkt](long long ms) {
      return (int) ((double) kbps * 125.0 / (double) pkt * (double) ms / 1000.0);
    };
  }
}  // namespace

// C07／C09：3 Mbps 時 500 ms 只有約 134 個封包（不到 200）：這一輪不取走，和下一輪合起來算，分母是合起來的 1000 ms。
// 以前每一輪都取走、比例回 −1 被丟掉，低碼率時控制器整段看不到補包量
TEST_F(VrAbrFastTest, RepairWindowCarriesOverUntilEnoughPackets) {
  fast::repair_window_t w;
  const auto exp = expected_at(3000);
  int accum = 0;
  accum += 5;
  EXPECT_EQ(w.settle(t0, 500, 200, exp), 0);  // 134 個：不取
  accum += 5;
  const long long win = w.settle(t0 + 500ms, 500, 200, exp);
  ASSERT_EQ(win, 1000);
  const double pct = 100.0 * accum / exp(win);
  EXPECT_NEAR(pct, 10.0 * 100.0 / 269.0, 0.01);  // 約 3.7%，不是用 500 ms 的分母放大成兩倍
  accum = 0;
  // 結算之後從這一刻重新起算
  EXPECT_EQ(w.settle(t0 + 1000ms, 500, 200, exp), 0);
  EXPECT_EQ(w.settle(t0 + 1500ms, 500, 200, exp), 1000);
}

// C08：FEC status 停下後的第一個 ping-tick 涵蓋 1.2 秒，呼叫端照樣傳 500：分母要用實際的 1200 ms
TEST_F(VrAbrFastTest, RepairWindowUsesRealElapsedTimeNotCallerWindow) {
  fast::repair_window_t w;
  const auto exp = expected_at(50000);
  EXPECT_EQ(w.settle(t0, 500, 200, exp), 500);  // 第一次：照呼叫端的視窗
  EXPECT_EQ(w.settle(t0 + 1200ms, 500, 200, exp), 1200);
  EXPECT_EQ(w.settle(t0 + 1700ms, 500, 200, exp), 500);
}

// 沒有視窗的呼叫（fast-loss，elapsedMs = 0）不結算、也不移動起點
TEST_F(VrAbrFastTest, RepairWindowIgnoresCallsWithoutAWindow) {
  fast::repair_window_t w;
  const auto exp = expected_at(50000);
  EXPECT_EQ(w.settle(t0, 500, 200, exp), 500);
  EXPECT_EQ(w.settle(t0 + 300ms, 0, 200, exp), 0);
  EXPECT_EQ(w.settle(t0 + 700ms, 500, 200, exp), 700);
}

// 碼率估不出來（0 個封包）時不會無限期累積：10 秒後回 −1（呼叫端丟掉），從那一刻重新起算
TEST_F(VrAbrFastTest, RepairWindowDropsStaleDataWhenNeverMeasurable) {
  fast::repair_window_t w;
  const auto none = [](long long) { return 0; };
  long long r = 0;
  int calls = 0;
  for (int i = 0; i <= 20 && r == 0; ++i) {
    r = w.settle(t0 + i * 500ms, 500, 200, none);
    ++calls;
  }
  EXPECT_EQ(r, -1);
  EXPECT_EQ(calls, 20);  // 起點是 t0 − 500 ms，t0 + 9.5 s 剛好滿 10 秒
  EXPECT_EQ(w.settle(t0 + 10000ms, 500, 200, none), 0);
}

// ==============================================================================
// §VR-QP-ROOM 退避（第二輪審查 C12）
// ==============================================================================

namespace {
  /// 在 at 這一刻、applied = kbps 時塞一次車（沒有單向延遲的 client：RTT 嚴重膨脹 → ×0.75，記塞車點）
  void congest_at(fast::fast_controller_t &c, int kbps, fast::steady::time_point at) {
    c.set_applied_kbps(kbps);
    ASSERT_EQ(c.on_rtt_severe(at), fast::fast_controller_t::rtt_severe_e::cut);
    ASSERT_TRUE(c.tick(at).has_value());
  }
}  // namespace

// 界線失效後在同一個塞車點附近又塞＝線路的容量：有效期 150 → 300 → 600 秒封頂；有效期內又塞維持
TEST_F(VrAbrFastTest, NearCeilingExpiryBacksOffWhenSamePointCongestsAgain) {
  fast::fast_controller_t c(kConfigured100Mbps);
  auto t = t0 + 1000ms;
  congest_at(c, 60000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 150);
  t += 171s;  // 失效後約 21 秒爬回塞車點
  congest_at(c, 61000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 300);
  EXPECT_EQ(c.ceiling_backoffs(), 1);
  // 200 秒後界線仍有效（以前 150 秒就失效）
  c.set_applied_kbps(static_cast<int>(c.last_congested_kbps() * 0.9));
  EXPECT_TRUE(c.near_ceiling(t + 200s));
  EXPECT_FALSE(c.near_ceiling(t + 301s));
  t += 321s;
  congest_at(c, 60000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 600);
  t += 621s;
  congest_at(c, 60500, t);
  EXPECT_EQ(c.ceiling_expire_s(), 600);  // 封頂
  t += 100s;  // 有效期內又塞（窄線路）：維持
  congest_at(c, 59000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 600);
}

// 縮回 150 秒：在離舊點很遠的地方塞、很久沒塞、碼率爬過舊點 1.15 倍都沒塞。
// 換路（on_path_upgraded）只作廢外地規則學到的東西，區網規則的退避不動
TEST_F(VrAbrFastTest, NearCeilingBackoffShrinksWhenLinkChanges) {
  fast::fast_controller_t c(kConfigured100Mbps);
  auto t = t0 + 1000ms;
  congest_at(c, 60000, t);
  t += 171s;
  congest_at(c, 60000, t);
  ASSERT_EQ(c.ceiling_expire_s(), 300);
  // 在很不一樣的點塞（線路變了）
  t += 310s;
  congest_at(c, 40000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 150);
  // 重新退避一次，再「很久沒塞」
  t += 160s;
  congest_at(c, 40000, t);
  ASSERT_EQ(c.ceiling_expire_s(), 300);
  t += 300s + 121s;
  congest_at(c, 40000, t);
  EXPECT_EQ(c.ceiling_expire_s(), 150);
  // 退避後碼率爬過舊點的 1.15 倍都沒塞：線路變好了
  t += 160s;
  congest_at(c, 40000, t);
  ASSERT_EQ(c.ceiling_expire_s(), 300);
  c.set_applied_kbps(47000);
  c.tick(t + 200s);
  EXPECT_EQ(c.ceiling_expire_s(), 150);
  // 換路
  t += 400s;
  congest_at(c, 47000, t);
  t += 160s;
  congest_at(c, 47000, t);
  ASSERT_EQ(c.ceiling_expire_s(), 300);
  const int applied = c.applied_kbps();
  const int congested = c.last_congested_kbps();
  c.on_path_upgraded(t + 1s);
  EXPECT_EQ(c.ceiling_expire_s(), 300);
  EXPECT_EQ(c.applied_kbps(), applied);
  EXPECT_EQ(c.last_congested_kbps(), congested);
  EXPECT_FALSE(c.tick(t + 1s).has_value());
}

// 在家寬線路：單次偶發塞車之後沒有在同一點再塞，150 秒就失效、回到 QP 10 門檻（不會被鎖）
TEST_F(VrAbrFastTest, SingleTransientCongestionStillExpiresAfter150s) {
  fast::fast_controller_t c(kConfigured100Mbps);
  const auto t = t0 + 1000ms;
  congest_at(c, 100000, t);
  c.set_applied_kbps(95000);
  EXPECT_TRUE(c.near_ceiling(t + 60s));
  EXPECT_FALSE(c.near_ceiling(t + 151s));
  EXPECT_TRUE(c.link_roomy(t + 151s));
  EXPECT_EQ(c.qp_saturated_x100(t + 151s), fast::k_fast_qp_saturated_roomy_x100);
  EXPECT_EQ(c.ceiling_backoffs(), 0);
}

// 中等線路 30 分鐘：約 60 Mbps 就塞、塞車點附近 QP 15。以前每約 170 秒重撞一次（約 10 次），退避後約 5 次
TEST_F(VrAbrFastTest, MediumLineDoesNotRehitCongestionPointPeriodically) {
  fast::fast_controller_t c(150000);
  c.set_applied_kbps(60000);
  auto t = t0;
  c.tick(t);
  for (int i = 1; i <= 3600; ++i) {  // 30 分鐘、每 500 ms
    t = t0 + i * 500ms;
    c.on_quality(1500, 1, t);
    if (c.applied_kbps() >= 60000 && c.state() != fast::fast_state_e::hold) {
      c.on_rtt_severe(t);
    }
    c.tick(t);
  }
  EXPECT_GE(c.cuts(), 3);
  EXPECT_LE(c.cuts(), 6);
  EXPECT_GE(c.ceiling_backoffs(), 2);
  EXPECT_EQ(c.ceiling_expire_s(), 600);
}

// ==============================================================================
// §VR-RATE-ENC（第二輪審查 C11）：半速時控制器的上限夾在編碼器實際送得出的量
// ==============================================================================

// 半速：上限＝設定碼率 ÷ 2，applied 立刻壓到實際送出量（不記塞車點）；之後的降碼每一刀都真的降、塞車點是真的值
TEST_F(VrAbrFastTest, HalfRateCapsAppliedToWhatTheEncoderCanSend) {
  fast::fast_controller_t c(150000);
  c.set_applied_kbps(140000);
  c.tick(t0);
  EXPECT_TRUE(c.set_rate_div(2));
  EXPECT_FALSE(c.set_rate_div(2));
  EXPECT_EQ(c.cap_kbps(), 75000);
  c.set_cap_kbps(150000);  // 呼叫端每一輪都會重設上限：分頻的限制要留著
  EXPECT_EQ(c.cap_kbps(), 75000);
  auto r = c.tick(t0 + 500ms);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 75000);
  EXPECT_STREQ(c.last_reason(), "cap");
  EXPECT_EQ(c.last_congested_kbps(), 0);  // 換分頻不是塞車
  EXPECT_EQ(c.cuts(), 0);
  // 半速期間塞車：從真正送出的 75 Mbps 降
  const auto t1 = t0 + 5000ms;
  ASSERT_EQ(c.on_rtt_severe(t1), fast::fast_controller_t::rtt_severe_e::cut);
  r = c.tick(t1);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 56250);
  EXPECT_EQ(c.last_congested_kbps(), 75000);
  // 單連線上限（75 Mbps）比半速上限低時取較低的
  c.set_cap_kbps(60000);
  EXPECT_EQ(c.cap_kbps(), 60000);
}

// 升回全速：applied 從半速時的實際送出量照 RAMP 往上爬，不會一下翻倍
TEST_F(VrAbrFastTest, FullRateAgainRampsFromHalfRateOutputWithoutJump) {
  fast::fast_controller_t c(150000);
  c.set_applied_kbps(140000);
  c.tick(t0);
  c.set_rate_div(2);
  ASSERT_EQ(c.tick(t0 + 500ms).value_or(0), 75000);
  for (int i = 2; i <= 20; ++i) {  // 半速期間 QP 一直很高也不會爬過 75
    c.on_quality(2500, 1, t0 + i * 500ms);
    c.tick(t0 + i * 500ms);
  }
  ASSERT_EQ(c.applied_kbps(), 75000);
  const auto t1 = t0 + 10000ms;
  EXPECT_TRUE(c.set_rate_div(1));
  EXPECT_EQ(c.cap_kbps(), 150000);
  int prev = c.applied_kbps();
  for (int i = 1; i <= 40; ++i) {  // 每 500 ms 一輪，20 秒
    const auto t = t1 + i * 500ms;
    c.on_quality(2500, 1, t);
    c.tick(t);
    EXPECT_LE(c.applied_kbps(), static_cast<int>(prev * 1.10) + 1);  // 每一步最多約 +8%
    prev = c.applied_kbps();
  }
  EXPECT_GT(c.applied_kbps(), 75000);  // 有在往上爬
}

// quality-trim 收下來的碼率往回補（quality-restore）不受補包量擋：那是回到剛才送得動的碼率
TEST_F(VrAbrFastTest, RepairLoadDoesNotBlockQualityRestore) {
  fast::fast_controller_t c(kConfigured50Mbps);
  auto t = t0;
  for (int i = 0; i <= 300; ++i) {  // 載入畫面：QP 1，30 秒
    t = t0 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(100, 1, t);
    }
    c.tick(t);
  }
  ASSERT_LT(c.applied_kbps(), 15000);
  const auto t1 = t;
  for (int i = 1; i <= 100; ++i) {  // 進場景：QP 27，同時補包量 5%
    t = t1 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(c.applied_kbps() < 30000 ? 2700 : 1800, 1, t);
      c.on_repair_load(5.0, t);
    }
    c.tick(t);
  }
  EXPECT_TRUE(c.repair_tight(t));
  EXPECT_GE(c.applied_kbps(), 30000);
  EXPECT_LE(c.applied_kbps(), 50000);
  EXPECT_EQ(c.cuts(), 0);
}

// §VR-AV1-CBR：qindex 換成 HEVC 閘門尺度。62→8（維持）、47→6（trim）、78→10（飽和邊緣）。
TEST(Av1QpGate, QindexMapsOntoHevcScale) {
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(62), 8);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(47), 6);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(78), 10);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(7), 1);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(31), 4);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(255), 32);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(0), 0);
  EXPECT_EQ(abr_signals::av1_qindex_to_gate_qp(-3), -3);
}

// 閘門吃的是已經換成 HEVC 尺度的 QP（×100），codec 2 不再被排除。
TEST_F(VrAbrFastTest, Av1MappedQpUsesTheSameSaturationGate) {
  fast::fast_controller_t c(150000);
  c.on_quality(1000, 2, t0);  // 已換成 QP 10（qindex 78）
  EXPECT_TRUE(c.quality_saturated(t0));
  EXPECT_STREQ(c.ramp_block_reason(t0), "quality");
  c.on_quality(1200, 2, t0 + 100ms);  // 換成 QP 12，未飽和
  EXPECT_FALSE(c.quality_saturated(t0 + 100ms));
  EXPECT_STREQ(c.ramp_block_reason(t0 + 100ms), "none");
}

// codec 2、QP 6（qindex 33 換算後）走跟 HEVC 同一條 quality-trim。
TEST_F(VrAbrFastTest, Av1MappedQpTrimsLikeHevc) {
  fast::fast_controller_t c(kConfigured50Mbps);
  c.on_quality(600, 2, t0);
  for (int i = 1; i < 100; ++i) {
    const auto t = t0 + i * 100ms;
    if (i % 5 == 0) {
      c.on_quality(600, 2, t);
    }
    EXPECT_FALSE(c.tick(t).has_value());
  }
  EXPECT_EQ(c.trims(), 0);
  EXPECT_EQ(c.applied_kbps(), 50000);

  const auto t_10s = t0 + 10000ms;
  c.on_quality(600, 2, t_10s);
  auto trim1 = c.tick(t_10s);
  ASSERT_TRUE(trim1.has_value());
  EXPECT_EQ(*trim1, 47500);
  EXPECT_STREQ(c.last_reason(), "quality-trim");
  EXPECT_EQ(c.trims(), 1);
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.state(), fast::fast_state_e::healthy);
}

// ==============================================================================
// §VR-ABR-WAN（2026-12-04）：外地線路的規則
// ==============================================================================
namespace {
  /// 一條外地連線：往返 20 ms、單向延遲 20 ms ＋ queue_ms，每 100 ms 一批收包報告、每 500 ms 一次收送速率與 tick
  struct wan_link_t {
    fast::fast_controller_t c{150000};
    fast::steady::time_point t;
    int cap = 75000;

    explicit wan_link_t(fast::steady::time_point t0, int start_kbps = 148988, int rtt_ms = 20): t(t0) {
      c.set_far_peer(true);
      c.set_applied_kbps(start_kbps);
      c.set_cap_kbps(cap);
      c.on_rtt(rtt_ms, t);
      c.update_remote(rtt_ms, t);
      c.tick(t);
    }

    /// 跑 secs 秒；queue_ms(經過秒數) 是排隊延遲；recv 是收到／送出的比例
    template<class Q>
    void run(double secs, Q &&queue_ms, double recv = 1.0, int rtt_ms = 20) {
      const auto begin = t;
      for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
        t += 100ms;
        c.on_rtt(rtt_ms, t);
        for (int k = 0; k < 14; ++k) {
          c.on_owd(10020.0 + queue_ms(std::chrono::duration<double>(t - begin).count()), t);
        }
        if (i % 5 == 4) {
          const int send = static_cast<int>(c.applied_kbps() * 1.2);
          c.on_rates(static_cast<int>(send * recv), send, t, 72, 72);
        }
        c.set_cap_kbps(cap);
        c.update_remote(rtt_ms, t);
        if (i % 5 == 4 || c.remote_cut_pending()) {
          c.tick(t);
        }
      }
    }
  };
}  // namespace

// 開場 75 Mbps 塞爆：0.84 秒內四次嚴重丟包用的是同一筆收送速率。舊規則連砍四刀到 9 Mbps，外地規則只算一刀
TEST_F(VrAbrFastTest, WanBurstOfLossReportsFromOneOverloadCutsOnce) {
  auto replay = [&](bool remote) {
    fast::fast_controller_t c(150000);
    c.set_far_peer(remote);
    c.set_cap_kbps(75000);
    c.set_applied_kbps(75000);
    c.on_rtt(20, t0);
    c.tick(t0);  // 起始碼率已經決定（這裡要的就是在 75 Mbps 時塞爆）
    c.update_remote(remote ? 20 : 1, t0 + 100ms);
    c.on_rates(50000, 81000, t0 + 2300ms);  // 送 81、收 50（實際紀錄的比例 0.62）
    for (const auto &[at, lost] : {std::pair {2370, 28}, {2600, 13}, {2615, 13}, {3000, 13}}) {
      c.on_loss(lost, t0 + std::chrono::milliseconds(at));
      c.tick(t0 + std::chrono::milliseconds(at));
    }
    return c.applied_kbps();
  };
  EXPECT_LT(replay(false), 16000);  // 區網規則（這一版不改）：同一件事算了好幾次
  EXPECT_GT(replay(true), 30000);   // 實際送達 50 Mbps（含 FEC）的等級，不會掉到個位數
}

// 外地線路從 20 Mbps 起步，乾淨時幾秒內探到上限
TEST_F(VrAbrFastTest, WanStartsLowAndProbesUpQuickly) {
  wan_link_t l(t0);
  EXPECT_TRUE(l.c.remote());
  EXPECT_EQ(l.c.applied_kbps(), fast::k_wan_start_kbps);
  EXPECT_STREQ(l.c.last_reason(), "wan-start");
  l.run(9.0, [](double) { return 0.0; });
  EXPECT_EQ(l.c.applied_kbps(), 75000);
  EXPECT_EQ(l.c.cuts(), 0);
}

// 區網第一筆往返時間常是 16 ms（計時器粒度）：很快看到真正的值就還原起始碼率；換回區網規則
TEST_F(VrAbrFastTest, WanStartIsUndoneWhenThePathTurnsOutToBeLan) {
  wan_link_t l(t0, 148988, 16);
  EXPECT_EQ(l.c.applied_kbps(), fast::k_wan_start_kbps);
  l.c.update_remote(1, t0 + 600ms);
  const auto r = l.c.tick(t0 + 600ms);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 75000);
  EXPECT_FALSE(l.c.remote());
  // 位址是區網時，第一筆 16 ms 根本不會進外地規則
  fast::fast_controller_t lan(150000);
  lan.set_applied_kbps(148988);
  lan.update_remote(16, t0);
  EXPECT_FALSE(lan.remote());
}

// 畫面還在載入（幾乎沒有流量）：不往上加，不然一進遊戲就用沒驗證過的碼率塞爆線路
TEST_F(VrAbrFastTest, WanDoesNotProbeWhileTheStreamIsIdle) {
  wan_link_t l(t0);
  for (int i = 1; i <= 40; ++i) {
    const auto t = t0 + i * 250ms;
    l.c.on_owd(10020.0, t);
    l.c.on_rates(2000, 2000, t);
    l.c.tick(t);
  }
  EXPECT_LE(l.c.applied_kbps(), 22000);
  EXPECT_STREQ(l.c.ramp_block_reason(t0 + 10s), "idle");
}

// 常駐佇列（一直排著隊）降到實際送達量附近，排空後很快回到塞車點的八成以上；100 ms 停頓（會自己消）不降
TEST_F(VrAbrFastTest, WanStandingQueueCutsToDeliveredRateButStallsDoNot) {
  wan_link_t l(t0, 30000);
  l.run(3.0, [](double) { return 0.0; });
  const int before = l.c.applied_kbps();
  l.run(6.0, [](double s) { return std::fmod(s, 1.0) < 0.2 ? 100.0 : 0.0; });  // 每秒一次停頓
  EXPECT_EQ(l.c.cuts(), 0);
  EXPECT_GE(l.c.applied_kbps(), before);

  const int full = l.c.applied_kbps();
  l.run(0.8, [](double s) { return 100.0 * s; }, 0.8);  // 佇列一直長、收到八成
  EXPECT_EQ(l.c.cuts(), 1);
  EXPECT_STREQ(l.c.last_reason(), "owd-queue");
  EXPECT_LT(l.c.applied_kbps(), full * 0.80);
  EXPECT_GT(l.c.applied_kbps(), full * 0.50);
  const int capacity = l.c.remote_ref_kbps();
  l.run(5.0, [](double) { return 0.0; });
  EXPECT_GT(l.c.applied_kbps(), capacity * 0.80);
  EXPECT_LT(l.c.applied_kbps(), capacity * 1.10);  // 停在塞車點附近，不會馬上衝回去
}

// 低碼率時塞過一次，線路變好之後不可以再一次只加 50 kbps 慢慢爬（12-04：2.6 → 5.9 Mbps 爬了三分半）
TEST_F(VrAbrFastTest, WanRecoversFromALowCongestionPointWithinSeconds) {
  wan_link_t l(t0, 5000);
  l.run(0.8, [](double s) { return 100.0 * s; }, 0.7);
  EXPECT_LT(l.c.applied_kbps(), 5000);
  // §VR-ABR-WAN-CEIL：15 Mbps 以下不受上界與探頂後的限速管，幾秒內回到那裡；再往上是慢慢試探（用分鐘計）
  l.run(35.0, [](double) { return 0.0; });
  EXPECT_GT(l.c.applied_kbps(), 14500);
  l.run(120.0, [](double) { return 0.0; });
  EXPECT_GT(l.c.applied_kbps(), 20000);
}

// 上行丟掉收包報告（一則涵蓋 100 ms）不是送不動；真的收得少照樣降
TEST_F(VrAbrFastTest, WanLostFeedbackReportIsNotAShortfall) {
  wan_link_t l(t0, 15000);
  l.run(2.0, [](double) { return 0.0; });
  const int before = l.c.cuts();
  for (int i = 1; i <= 8; ++i) {
    l.t += 500ms;
    l.c.on_rates(14400, 18000, l.t, 72, 57);  // 少了一則報告：只算到八成的幀
    l.c.tick(l.t);
  }
  EXPECT_EQ(l.c.cuts(), before);
  for (int i = 1; i <= 3; ++i) {
    l.t += 500ms;
    l.c.on_rates(14400, 18000, l.t, 72, 72);  // 報告都到了，真的少收兩成
    l.c.tick(l.t);
  }
  EXPECT_EQ(l.c.cuts(), before + 1);
}

// 換到較遠的路（延遲多 40 ms、送的都收得到）：降過一次沒有用就把它當成新基準，不可以一路砍下去
TEST_F(VrAbrFastTest, WanLongerRouteIsNotCutRepeatedly) {
  wan_link_t l(t0, 30000);
  l.run(3.0, [](double) { return 0.0; });
  const int before = l.c.applied_kbps();
  l.run(20.0, [](double) { return 40.0; });
  EXPECT_LE(l.c.cuts(), 2);
  EXPECT_GE(l.c.remote_rebases(), 1);
  EXPECT_GT(l.c.applied_kbps(), before * 0.75);
}

// 解碼 p95 含排隊等待：中位數很低＝封包成批到達，不是解碼跟不上（區網也適用）；中位數也高才降
TEST_F(VrAbrFastTest, DecodeQueueWaitWithLowMedianIsNotOverload) {
  fast::fast_controller_t c(kConfigured100Mbps);
  for (int i = 0; i < 5; ++i) {
    c.on_decode(14203, 6944, t0 + i * 1s, 3017);  // 12-04 的實際數字
  }
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_STREQ(c.ramp_block_reason(t0 + 5s), "none");
  c.on_decode(14203, 6944, t0 + 6s, 9000);
  c.on_decode(14203, 6944, t0 + 7s, 9000);
  EXPECT_EQ(c.cuts(), 1);
  EXPECT_STREQ(c.last_reason(), "decode-overload");
}

// 區網：交不交往返時間基線，控制器的每一步都一樣
TEST_F(VrAbrFastTest, LanDecisionsAreUnchangedByTheWanRules) {
  fast::fast_controller_t a(150000), b(150000);
  b.set_far_peer(true);  // 在家用 Tailscale 位址連、實際走區網
  for (auto *c : {&a, &b}) {
    c->set_cap_kbps(150000);
    c->set_applied_kbps(148988);
  }
  for (int i = 0; i < 600; ++i) {
    const auto t = t0 + i * 100ms;
    b.update_remote(1, t);
    for (auto *c : {&a, &b}) {
      c->on_rtt(1 + i % 3, t);
      c->on_owd(10002.0 + (i > 200 && i < 220 ? (i - 200) * 8.0 : 0.0), t);
      if (i % 5 == 0) {
        c->on_rates(i > 200 && i < 220 ? 120000 : 160000, 160000, t, 72, i == 300 ? 40 : 72);
      }
      if (i == 210 || i == 212) {
        c->on_loss(13, t);
      }
    }
    EXPECT_EQ(a.tick(t), b.tick(t)) << "step " << i;
    ASSERT_EQ(a.applied_kbps(), b.applied_kbps()) << "step " << i;
  }
  EXPECT_GT(a.cuts(), 0);
}

// 開場的低起始碼率不可以被「斷訊恢復」推翻：呼叫端把壓低之前的 148988 當成降碼前的值，黑畫面期間一次短斷訊之後
// 會要求拉回去，舊行為是一步拉到一半（74 Mbps），又把線路塞爆
TEST_F(VrAbrFastTest, WanStartIsNotUndoneByAnOutageRestore) {
  wan_link_t l(t0);
  ASSERT_EQ(l.c.applied_kbps(), fast::k_wan_start_kbps);
  l.run(1.6, [](double) { return 0.0; });
  EXPECT_EQ(l.c.on_outage_restored(148988, l.t, t0 + 600ms), 0);
  EXPECT_LT(l.c.applied_kbps(), 40000);
}

// 下行塞車而救不回的幀會出現在報告的張數裡（呼叫端把它算成有報告）：收到量不可以被補回去，照樣要降
TEST_F(VrAbrFastTest, WanFramesLostOnTheDownlinkAreStillAShortfall) {
  wan_link_t l(t0, 15000);
  l.run(2.0, [](double) { return 0.0; });
  const int before = l.c.cuts();
  for (int i = 1; i <= 3; ++i) {
    l.t += 500ms;
    l.c.on_rates(12600, 18000, l.t, 72, 72);  // 72 張裡有 20 張救不回：張數齊全，收到量少三成
    l.c.tick(l.t);
  }
  EXPECT_GT(l.c.cuts(), before);
}

// 同城光纖（往返 9 ms）也會塞；只有對方是公網或 Tailscale 位址時才用較低的門檻
TEST_F(VrAbrFastTest, WanRulesCoverShortRoundTripsToAFarPeer) {
  fast::fast_controller_t far_c(150000), near_c(150000);
  far_c.set_far_peer(true);
  for (int i = 0; i < 100; ++i) {
    far_c.update_remote(9, t0 + i * 100ms);
    near_c.update_remote(9, t0 + i * 100ms);
  }
  EXPECT_TRUE(far_c.remote());
  EXPECT_FALSE(near_c.remote());
  far_c.update_remote(2, t0 + 11s);
  EXPECT_FALSE(far_c.remote());
}

// 在家用 Tailscale 位址連：第一筆剛好碰上抖動，之後是區網的 5 ms，幾秒內要換回區網規則；真的 8 ms 就維持
TEST_F(VrAbrFastTest, AHomeLinkOverAFarAddressLeavesTheWanRules) {
  for (const int rtt : {5, 8}) {
    fast::fast_controller_t c(150000);
    c.set_far_peer(true);
    c.update_remote(9, t0);
    ASSERT_TRUE(c.remote());
    for (int i = 1; i <= 20; ++i) {
      c.update_remote(rtt, t0 + i * 200ms);
    }
    EXPECT_EQ(c.remote(), rtt == 8) << rtt;
  }
}

// ==============================================================================
// §VR-ABR-WAN-DROP（2026-12-05）：容量突然掉一大半
// ==============================================================================
namespace {
  /// 72 fps 連續 n 幀各收到 recv/total；holes＝最後收到的封包之前缺幾個。第一幀在 l.t 送出，60 ms 後一起回報。
  /// queue_ms＝收得齊的最後一幀已經排隊多久（容量掉了佇列會先長起來；0＝沒有在排隊，像一陣無線干擾）
  void short_frames(wan_link_t &l, uint32_t first, int n, int total, int recv, int holes = 0, int every = 1, double queue_ms = 40.0) {
    const auto begin = l.t;
    if (queue_ms > 0.0) {
      l.c.on_owd(10020.0 + queue_ms, begin);
    }
    l.t = begin + std::chrono::milliseconds(n * every * 14 + 60);
    for (int i = 0; i < n; ++i) {
      l.c.on_short_frame(first + i * every, total, recv, holes, begin + std::chrono::milliseconds(i * every * 14), l.t);
      l.c.on_fec_failed(1, l.t);
    }
  }
}  // namespace

// 12-05 模擬線路 28→12 Mbps：每幀 40 個封包只收到 16 個左右。四幀（約 55 ms）就夠，一刀到容量以下；
// 同一批降碼前送出的幀之後才回報，不可以再砍一次
TEST_F(VrAbrFastTest, WanCapacityDropCutsFromTheReceivedShareOfAFewFrames) {
  wan_link_t l(t0, 19000);
  l.run(3.0, [](double) { return 0.0; });
  const int before = l.c.applied_kbps();
  const int cuts = l.c.cuts();
  short_frames(l, 1000, 5, 40, 16);
  EXPECT_TRUE(l.c.remote_cut_pending());
  l.c.tick(l.t);
  EXPECT_STREQ(l.c.last_reason(), "frame-drop+delay");
  EXPECT_EQ(l.c.cuts(), cuts + 1);
  const int after = l.c.applied_kbps();
  EXPECT_LT(after, before * 0.40);
  EXPECT_GT(after, before * 0.20);
  for (int i = 0; i < 8; ++i) {  // 降碼前送出的，晚到的回報
    l.c.on_short_frame(1005 + i, 40, 16, 0, l.t - 50ms + i * 1ms, l.t + 40ms);
  }
  EXPECT_FALSE(l.c.remote_cut_pending());
  // 塞車造成的「斷訊」不可以一步拉回
  EXPECT_EQ(l.c.on_outage_restored(before, l.t + 2s, l.t - 100ms), 0);
}

// 深佇列：降了一刀、送的都收得到、延遲卻還很高＝還沒排空，不可以當成換了較遠的路而整段停在滿的佇列後面
TEST_F(VrAbrFastTest, WanFullQueueAfterACapacityDropIsDrainedNotTakenAsALongerRoute) {
  wan_link_t l(t0, 20000);
  l.run(3.0, [](double) { return 0.0; });
  short_frames(l, 1000, 5, 40, 14);
  l.c.tick(l.t);
  const int first = l.c.applied_kbps();
  l.run(3.0, [](double) { return 200.0; });
  EXPECT_EQ(l.c.remote_rebases(), 0);
  EXPECT_LT(l.c.applied_kbps(), first * 0.85);
}

// 降了之後新碼率送出的幀還是收不齊（容量又掉了）：不必等 0.9 秒
TEST_F(VrAbrFastTest, WanSecondCapacityDropDoesNotWaitForTheSettleTime) {
  wan_link_t l(t0, 30000);
  l.run(3.0, [](double) { return 0.0; });
  short_frames(l, 1000, 5, 60, 24);
  l.c.tick(l.t);
  const int first = l.c.applied_kbps();
  l.c.set_applied_kbps(first, l.t);
  l.t += 60ms;
  short_frames(l, 1020, 5, 24, 14);
  l.c.tick(l.t);
  EXPECT_LT(l.c.applied_kbps(), first * 0.75);
}

// 一陣無線干擾（單次成串丟包、或中間夾著收得齊的幀）不是容量掉了
TEST_F(VrAbrFastTest, WanShortBurstsAreNotACapacityDrop) {
  wan_link_t l(t0, 19000);
  l.run(3.0, [](double) { return 0.0; });
  const int cuts = l.c.cuts();
  for (int k = 0; k < 10; ++k) {
    short_frames(l, 1000 + k * 100, 3, 40, 15, 0, 1, 0.0);  // 約 40 ms 的成串丟包
    l.t += 500ms;
    short_frames(l, 1050 + k * 100, 5, 40, 26, 14, 2, 0.0);  // 隔一幀壞一幀
    l.t += 500ms;
    short_frames(l, 1070 + k * 100, 6, 40, 27, 13, 1, 0.0);  // 80 ms 內隨機丟三成
    EXPECT_STRNE(l.c.last_reason(), "frame-drop+delay");
    l.t += 500ms;
  }
  EXPECT_LE(l.c.cuts(), cuts + 1);
}

// 丟包跟碼率無關（降了之後收到的比例沒有變好）：不可以一直砍到底
TEST_F(VrAbrFastTest, WanLossUnrelatedToBitrateIsNotCutRepeatedlyByTheReceivedShare) {
  wan_link_t l(t0, 30000);
  l.run(3.0, [](double) { return 0.0; });
  int drops = 0;
  for (int k = 0; k < 20; ++k) {
    const int before = l.c.cuts();
    for (int i = 0; i < 6; ++i) {
      l.t += 14ms;
      l.c.on_short_frame(1000 + k * 6 + i, 40, 22, 18, l.t - 60ms, l.t);
    }
    if (l.c.cuts() != before) {
      ++drops;
    }
    l.c.tick(l.t);
    l.c.set_applied_kbps(l.c.applied_kbps(), l.t);
  }
  EXPECT_EQ(drops, 1);
}

// 區網規則完全不看它
TEST_F(VrAbrFastTest, LanIgnoresShortFrames) {
  fast::fast_controller_t c(150000);
  c.set_applied_kbps(75000);
  c.update_remote(1, t0);
  c.tick(t0);
  for (int i = 0; i < 30; ++i) {
    c.on_short_frame(100 + i, 100, 30, 0, t0 + i * 14ms, t0 + i * 14ms + 20ms);
  }
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_FALSE(c.remote_cut_pending());
}

// ==============================================================================
// §VR-FEC-WAN（2026-12-05）：外地線路的 FEC 回降
// ==============================================================================
namespace {
  /// 每 500 ms 問一次，跑 secs 秒；needs_per_s＝每秒幾個 block 用掉「再低一階就沒有」的 parity
  int run_fec(fast::wan_fec_t &f, int pct, fast::steady::time_point &t, double secs, double needs_per_s, bool nack = true) {
    double acc = 0.0;
    for (int i = 0; i < static_cast<int>(secs * 2); ++i) {
      t += 500ms;
      for (acc += needs_per_s / 2; acc >= 1.0; acc -= 1.0) {
        f.on_need(t);
      }
      pct = f.next(pct, 10, nack, {}, t);
    }
    return pct;
  }
}  // namespace

// 升到 40% 之後沒有救不回的幀、parity 也用不到：半分鐘內回到 20%，再安靜一段時間回到基準
TEST_F(VrAbrFastTest, WanFecComesBackDownWhenTheExtraParityIsNotUsed) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(10, 20, t);
  f.on_lost(20, 30, t + 200ms);
  f.on_lost(30, 40, t + 400ms);
  EXPECT_EQ(run_fec(f, 40, t, 9.0, 0.0), 40);
  EXPECT_EQ(run_fec(f, 40, t, 18.0, 0.0), 20);
  EXPECT_EQ(run_fec(f, 20, t, 20.0, 0.0), 10);
}

// 成串丟包的線路（12-04 22:02：每秒四個 block 靠升高的 parity 還原）停在高檔；沒有補包時一個都不行
TEST_F(VrAbrFastTest, WanFecStaysUpWhileTheExtraParitySavesFrames) {
  fast::wan_fec_t f, g;
  auto t = t0;
  f.on_lost(30, 40, t);
  EXPECT_EQ(run_fec(f, 40, t, 120.0, 4.0), 40);
  t = t0;
  g.on_lost(30, 40, t);
  EXPECT_EQ(run_fec(g, 40, t, 120.0, 0.12, false), 40);
}

// 降了之後很快又有救不回的幀：下次等久一點
TEST_F(VrAbrFastTest, WanFecWaitsLongerAfterGoingTooLow) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(30, 40, t);
  int pct = run_fec(f, 40, t, 11.0, 0.0);
  EXPECT_EQ(pct, 35);
  f.on_lost(35, 40, t);
  EXPECT_EQ(f.hold_s(), 20);
  EXPECT_EQ(run_fec(f, 40, t, 18.0, 0.0), 40);
  EXPECT_LT(run_fec(f, 40, t, 5.0, 0.0), 40);
}

// 塞車時佇列把幀尾連 parity 一起丟掉：那次升高沒有用，丟幀停了（最後一張過了 1.5 秒）就退回去；也不算「降太低」
TEST_F(VrAbrFastTest, WanFecRaisedByCongestionIsTakenBack) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(20, 30, t);
  f.on_lost(30, 40, t + 100ms);
  EXPECT_EQ(f.next(40, 10, true, t + 300ms, t + 500ms), 40);  // 才過 0.4 秒，降碼還沒生效
  EXPECT_EQ(f.next(40, 10, true, t + 300ms, t + 1500ms), 40);
  EXPECT_EQ(f.next(40, 10, true, t + 300ms, t + 1600ms), 20);
  EXPECT_EQ(f.hold_s(), 10);
  EXPECT_EQ(f.take_back_misses(), 0);
  fast::wan_fec_t g;  // 只升一階（10 → 20）的留著：限速器與單顆掉包靠它
  g.on_lost(10, 20, t);
  EXPECT_EQ(g.next(20, 10, true, t + 100ms, t + 2000ms), 20);
}

namespace {
  /// 一次塞車：from → to 升一階，同時控制器降碼；之後每 200 ms 一張救不回的幀（已經在 to，不再升），共 lost_ms。
  /// 每 100 ms 問一次，回傳 {這段期間 FEC 降了幾次, 結束時的值}。結束時刻＝最後一張救不回的幀之後 after_ms
  std::pair<int, int> congest_raise(fast::wan_fec_t &f, int from, int to, fast::steady::time_point &t, int lost_ms, int after_ms) {
    const auto cut = t + 50ms;
    f.on_lost(from, to, t);
    int pct = to;
    int lowered = 0;
    const auto start = t;
    for (int ms = 100; ms <= lost_ms + after_ms; ms += 100) {
      t = start + std::chrono::milliseconds(ms);
      if (ms <= lost_ms && ms % 200 == 0) {
        const int up = pct < to ? to : pct;  // 退回之後又救不回：stream.cpp 會再升回去
        f.on_lost(pct, up, t);
        pct = up;
      }
      const int next = f.next(pct, 10, true, cut, t);
      lowered += next < pct ? 1 : 0;
      pct = next;
    }
    return {lowered, pct};
  }
}  // namespace

// 2026-12-05 的場次：升到 40% 之後 0.2～0.8 秒就退回 30%，接著又丟幀再升。幀還在丟的時候不可以退；
// 丟幀停了 1.5 秒才退，整段只降一次、沒有再升
TEST_F(VrAbrFastTest, WanFecCongestionTakeBackWaitsUntilFramesStopFailing) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(20, 30, t - 10s);  // 先前就在 30%
  const auto [lowered, pct] = congest_raise(f, 30, 40, t, 1200, 1600);
  EXPECT_EQ(lowered, 1);
  EXPECT_EQ(pct, 30);
  EXPECT_EQ(f.take_back_misses(), 0);
}

// 退回之後 10 秒內又因為救不回的幀而升：這條線路的丟幀不是佇列造成的（限速器、成串丟包剛好碰上降碼），
// 2 分鐘內不再照「塞車升高」退回——下一次塞車升高留著，照一般規則（10 秒沒有救不回的幀才開始降）
TEST_F(VrAbrFastTest, WanFecCongestionTakeBackIsSuspendedAfterItProvedWrong) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(20, 30, t - 10s);
  auto r = congest_raise(f, 30, 40, t, 400, 1600);
  ASSERT_EQ(r.second, 30);  // 第一次：退回
  t += 3s;
  r = congest_raise(f, 30, 40, t, 400, 3000);  // 退回 3 秒後又救不回、又升＝退錯了
  EXPECT_EQ(f.take_back_misses(), 1);
  EXPECT_EQ(r.first, 0);
  EXPECT_EQ(r.second, 40);
  t += 30s;
  r = congest_raise(f, 30, 40, t, 400, 3000);  // 停用期間（FEC 已經照一般規則降回 30% 之後又塞一次）：不退
  EXPECT_EQ(r.first, 0);
  EXPECT_EQ(r.second, 40);
  EXPECT_EQ(f.take_back_misses(), 1);
  // 過了 2 分鐘，規則恢復
  t += 130s;
  r = congest_raise(f, 30, 40, t, 400, 1600);
  EXPECT_EQ(r.second, 30);
  EXPECT_EQ(f.take_back_misses(), 1);
}

// 退回之後一口氣升兩階（20 → 30 → 40）：只算一次退錯
TEST_F(VrAbrFastTest, WanFecTakeBackMissIsCountedOncePerTakeBack) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(20, 30, t);
  f.on_lost(30, 40, t + 100ms);
  ASSERT_EQ(f.next(40, 10, true, t + 50ms, t + 1700ms), 20);
  f.on_lost(20, 30, t + 3000ms);
  f.on_lost(30, 40, t + 3100ms);
  EXPECT_EQ(f.take_back_misses(), 1);
  // 停用期間：這次升高不照「塞車升高」退回
  EXPECT_EQ(f.next(40, 10, true, t + 3050ms, t + 5000ms), 40);
}

// 退回之後隔了十幾秒才又升：不算退錯，規則照常
TEST_F(VrAbrFastTest, WanFecLaterRaiseDoesNotCountAgainstTheTakeBack) {
  fast::wan_fec_t f;
  auto t = t0;
  f.on_lost(20, 30, t - 10s);
  auto r = congest_raise(f, 30, 40, t, 400, 1600);
  ASSERT_EQ(r.second, 30);
  t += 15s;
  r = congest_raise(f, 30, 40, t, 400, 1600);
  EXPECT_EQ(f.take_back_misses(), 0);
  EXPECT_EQ(r.second, 30);
}

// 每 8 秒一次 120 ms 的無線干擾（連續九幀只收到四成，沒有在排隊）：不是容量掉了。照收到的比例砍，塞車點會跟著設低，
// 三次之後就卡在 2 Mbps 下限（12-05 查核時在模擬裡看到）
TEST_F(VrAbrFastTest, WanRadioInterferenceDoesNotDragTheBitrateDown) {
  wan_link_t l(t0, 19000);
  l.run(3.0, [](double) { return 0.0; });
  for (int k = 0; k < 6; ++k) {
    short_frames(l, 1000 + k * 600, 9, 40, 16, 12, 1, 0.0);
    l.c.tick(l.t);
    EXPECT_STRNE(l.c.last_reason(), "frame-drop+delay") << k;
    l.run(8.0, [](double) { return 0.0; });
  }
  EXPECT_GT(l.c.applied_kbps(), 10000);
}

// 沒有在排隊、但連續 400 ms 都只收到一半（限速器直接丟包）：還是要降
TEST_F(VrAbrFastTest, WanPolicerWithoutAQueueIsStillFound) {
  wan_link_t l(t0, 19000);
  l.run(3.0, [](double) { return 0.0; });
  const int before = l.c.applied_kbps();
  short_frames(l, 1000, 14, 40, 18, 10, 1, 0.0);
  l.c.tick(l.t);
  l.t += 10ms;
  short_frames(l, 1014, 16, 40, 18, 10, 1, 0.0);
  l.c.tick(l.t);
  EXPECT_LT(l.c.applied_kbps(), before * 0.75);
}

// ==============================================================================
// §VR-ABR-WAN-FEEL（2026-12-05）：外地線路找體感最好的碼率
// ==============================================================================
namespace {
  /// 一條排隊不是限制的外地連線：loss_pct(kbps)＝缺包佔送出封包的比例，rtt_ms(kbps)＝往返時間。每 100 ms 一筆往返時間、
  /// 每 500 ms 一次收送速率、缺包比例與 tick
  template<class L, class R>
  void feel_run(wan_link_t &l, double secs, L &&loss_pct, R &&rtt_ms) {
    for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
      l.t += 100ms;
      l.c.on_rtt(rtt_ms(l.c.applied_kbps()), l.t);
      for (int k = 0; k < 7; ++k) {
        l.c.on_owd(10020.0, l.t);
      }
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(20, l.t);
      if (i % 5 == 4) {
        const int send = static_cast<int>(l.c.applied_kbps() * 1.2);
        l.c.on_rates(send, send, l.t, 36, 36);
        l.c.on_wan_loss(loss_pct(l.c.applied_kbps()), 500, l.t);
        l.c.tick(l.t);
      }
    }
  }
  const auto feel_rtt_flat = [](int) { return 20; };
}  // namespace

// 12-05 早上那條線路的形狀：20 Mbps 缺 0.5%、30 Mbps 0.9%、40 Mbps 1.3%，沒有排隊。原本的規則一路加到上限；
// 這一組要停在缺包 1% 上下的碼率
TEST_F(VrAbrFastTest, WanFeelSettlesWhereLossIsAboutOnePercent) {
  wan_link_t l(t0, 19000);
  const auto loss = [](int kbps) { return 0.5 + std::max(0, kbps - 20000) * 0.4 / 10000.0; };
  feel_run(l, 240.0, loss, feel_rtt_flat);
  EXPECT_GT(l.c.applied_kbps(), 20000);
  EXPECT_LT(l.c.applied_kbps(), 36000);
  EXPECT_EQ(l.c.cuts(), 0);  // 不是塞車：沒有照塞車的規則降過
  EXPECT_LT(loss(l.c.applied_kbps()), 1.2);
}

// 丟包跟碼率無關（固定 2%）：試一刀、沒有變少就撤銷，之後不再擋，照樣爬到上限
TEST_F(VrAbrFastTest, WanFeelLossUnrelatedToBitrateIsNotHeldDown) {
  wan_link_t l(t0, 19000);
  feel_run(l, 150.0, [](int) { return 2.0; }, feel_rtt_flat);
  EXPECT_GE(l.c.feel_reverts(), 1);
  EXPECT_NEAR(l.c.feel_base_pct(), 2.0, 0.8);
  EXPECT_EQ(l.c.applied_kbps(), 75000);
  EXPECT_LE(l.c.feel_cuts(), 2);
}

// 撤銷的那一刀要回到降前的碼率
TEST_F(VrAbrFastTest, WanFeelRevertGoesBackToTheBitrateBeforeTheCut) {
  wan_link_t l(t0, 19000);
  int before = 0, lowest = 1 << 30;
  bool reverted = false;
  for (int i = 0; i < 600 && !reverted; ++i) {
    const int cuts = l.c.feel_cuts();
    const int was = l.c.applied_kbps();
    feel_run(l, 0.5, [](int) { return 2.0; }, feel_rtt_flat);
    if (l.c.feel_cuts() > cuts) {
      before = was;
      EXPECT_STREQ(l.c.last_reason(), "loss-feel");
      EXPECT_EQ(l.c.applied_kbps(), static_cast<int>(std::lround(was * fast::k_wan_feel_step)));
    }
    if (before > 0) {
      lowest = std::min(lowest, l.c.applied_kbps());
    }
    reverted = l.c.feel_reverts() > 0;
  }
  ASSERT_TRUE(reverted);
  EXPECT_STREQ(l.c.last_reason(), "loss-feel-revert");
  EXPECT_EQ(l.c.applied_kbps(), before);
  EXPECT_LT(lowest, before);
}

// 往返時間隨碼率慢慢變長（30 Mbps 以上每 3 Mbps 多 1 ms）：單向延遲的基準每秒往上放 1 ms，常駐佇列一直是 0，原本的規則看不到。
// 這一組用往返時間的中位數看得到，降下來之後不再衝回去
TEST_F(VrAbrFastTest, WanFeelSlowQueueSeenThroughRtt) {
  wan_link_t l(t0, 19000);
  const auto rtt = [](int kbps) { return 20 + std::max(0, kbps - 30000) / 3000; };
  bool seen = false;
  for (int i = 0; i < 300; ++i) {
    feel_run(l, 0.5, [](int) { return 0.0; }, rtt);
    seen = seen || l.c.feel_rtt_excess_ms() >= fast::k_wan_feel_rtt_ms;
    EXPECT_LT(l.c.remote_queue_ms(l.t), fast::k_wan_queue_busy_ms);
  }
  EXPECT_TRUE(seen);
  EXPECT_GE(l.c.feel_cuts(), 1);
  EXPECT_EQ(l.c.feel_reverts(), 0);
  EXPECT_EQ(l.c.cuts(), 0);
  EXPECT_LT(l.c.applied_kbps(), 72000);  // 最低值每秒往上放 0.02 ms，所以會慢慢再往上一點，但回不到上限
}

// 換了較遠的路（往返時間多 30 ms，跟碼率無關）：降了沒有少，撤銷並把現在的值當成新的最低值，之後照常到上限
TEST_F(VrAbrFastTest, WanFeelLongerRouteIsRebasedNotHeldDown) {
  wan_link_t l(t0, 19000);
  feel_run(l, 20.0, [](int) { return 0.0; }, feel_rtt_flat);
  EXPECT_EQ(l.c.applied_kbps(), 75000);
  feel_run(l, 60.0, [](int) { return 0.0; }, [](int) { return 50; });
  EXPECT_EQ(l.c.feel_cuts(), 1);
  EXPECT_EQ(l.c.feel_reverts(), 1);
  EXPECT_LT(l.c.feel_rtt_excess_ms(), fast::k_wan_feel_rtt_exit_ms);
  EXPECT_EQ(l.c.applied_kbps(), 75000);
}

// 8 Mbps 以下不照這一組降（12-04 晚 3～6 Mbps 時這條線路仍有約 0.4%，再降只有畫質變差）
TEST_F(VrAbrFastTest, WanFeelDoesNotCutBelowItsFloor) {
  wan_link_t l(t0, 19000);
  l.cap = 7500;
  feel_run(l, 90.0, [](int) { return 3.0; }, [](int) { return 40; });
  EXPECT_EQ(l.c.feel_cuts(), 0);
  EXPECT_EQ(l.c.applied_kbps(), 7500);
}

// 區網規則下這些入口什麼都不做：同樣的輸入，有沒有交缺包比例、往返時間高不高，決定都一樣
TEST_F(VrAbrFastTest, WanFeelIsInertUnderLanRules) {
  fast::fast_controller_t a(150000), b(150000);
  for (auto *c : {&a, &b}) {
    c->set_applied_kbps(60000);
    c->set_cap_kbps(75000);
  }
  auto t = t0;
  for (int i = 0; i < 1200; ++i) {
    t += 100ms;
    for (auto *c : {&a, &b}) {
      c->on_rtt(i % 300 < 150 ? 2 : 3, t);
      c->update_remote(2, t);
    }
    b.on_wan_loss(5.0, 500, t);
    if (i % 100 == 50) {
      a.on_loss(3, t);
      b.on_loss(3, t);
    }
    EXPECT_EQ(a.tick(t), b.tick(t)) << i;
    ASSERT_EQ(a.applied_kbps(), b.applied_kbps()) << i;
  }
  EXPECT_FALSE(b.remote());
  EXPECT_EQ(b.feel_cuts(), 0);
  EXPECT_STRNE(b.ramp_block_reason(t), "loss");
}

// 為了體感降下來之後，斷訊恢復不可以把碼率拉回降前的值
TEST_F(VrAbrFastTest, WanFeelCutIsNotUndoneByOutageRestore) {
  wan_link_t l(t0, 19000);
  const auto loss = [](int kbps) { return kbps > 50000 ? 3.0 : 0.2; };
  int cut_to = 0;
  for (int i = 0; i < 200 && cut_to == 0; ++i) {
    const int cuts = l.c.feel_cuts();
    feel_run(l, 0.5, loss, feel_rtt_flat);
    if (l.c.feel_cuts() > cuts) {
      cut_to = l.c.applied_kbps();
    }
  }
  ASSERT_GT(cut_to, 0);
  EXPECT_LE(l.c.on_outage_restored(75000, l.t + 1s), cut_to);
  EXPECT_LE(l.c.applied_kbps(), cut_to);
}

// 往返時間抖動大但跟碼率無關（行動網路、Wi-Fi：大多 32～44 ms，偶爾一筆 20 ms）：單筆最低值比中位數低十幾毫秒是這種線路的常態，
// 不是排隊。基準跟的是中位數的最低值，所以不擋回升、不降碼
TEST_F(VrAbrFastTest, WanFeelJitteryRttIsNotTakenForAQueue) {
  wan_link_t l(t0, 19000);
  int n = 0;
  int blocked = 0;
  for (int i = 0; i < 600; ++i) {
    feel_run(l, 0.5, [](int) { return 0.0; }, [&n](int) {
      ++n;
      return n % 20 == 0 ? 20 : 32 + (n * 7) % 13;
    });
    blocked += std::string_view(l.c.ramp_block_reason(l.t)) == "rtt";
  }
  EXPECT_EQ(l.c.feel_cuts(), 0);
  EXPECT_EQ(blocked, 0);
  EXPECT_EQ(l.c.applied_kbps(), 75000);
}

// 12-06 實測（兩場）：為體感降的那一刀判成有效之後，碼率又被別的刀降下去、上界也記了；之後那個判定被推翻、撤銷，
// 一步 15.5 → 33.4 Mbps（另一場 10.0 → 25.3 Mbps，高過上界本身）。撤銷只還那一刀：中間有別的刀時一步最多到上界的七成
TEST_F(VrAbrFastTest, WanCeilFeelRevertAfterAnotherCutDoesNotJumpPastWhereItBroke) {
  wan_link_t l(t0, 19000);
  int before = 0, low = 0, prev = 0;
  auto quiet_until = l.t;
  for (int i = 0; i < 800 && l.c.feel_reverts() == 0; ++i) {
    const int cuts = l.c.feel_cuts();
    const int was = l.c.applied_kbps();
    prev = was;
    feel_run(l, 0.5, [&](int) { return before == 0 ? 1.3 : l.t < quiet_until ? 0.3 : 3.0; }, feel_rtt_flat);
    if (l.c.feel_cuts() > cuts) {
      ASSERT_EQ(before, 0) << "second cut at " << l.c.applied_kbps();
      before = was;
      quiet_until = l.t + 16s;
    }
    if (before > 0 && low == 0 && l.t >= quiet_until) {
      // 判成有效之後：在降後的碼率出事（沒有排隊證據），碼率被那一刀降到六成
      const int kept = l.c.applied_kbps();
      l.c.on_wan_outage(kept, l.t);
      low = static_cast<int>(kept * 0.6);
      l.c.set_applied_kbps(low, l.t);
    }
  }
  ASSERT_GT(before, 0);
  ASSERT_GT(low, 0);
  ASSERT_EQ(l.c.feel_reverts(), 1);
  ASSERT_GT(l.c.wan_trouble_kbps(), 0);
  EXPECT_GT(before, static_cast<int>(fast::k_wan_feel_revert_jump * low));
  // prev＝撤銷前半秒的碼率（中間 RAMP 可能已經慢慢加過）；撤銷那一步不可以超過它與上界七成的較大者（留半秒 RAMP 的量）
  EXPECT_LE(l.c.applied_kbps(), static_cast<int>(1.01 * std::max(prev, l.c.wan_trouble_near_kbps())));
  EXPECT_LT(l.c.applied_kbps(), before);
}

// 缺包跟碼率無關（1.3%）：降後剛好安靜了十幾秒，那一刀被判成有效；之後在降後的碼率量到的不比降前少（3%）。
// 這代表判錯了：不可以接著再降（週期性短斷訊的線路會一刀接一刀降到 8 Mbps），要撤銷上一刀、把這個量記成線路本來就有的
TEST_F(VrAbrFastTest, WanFeelKeptVerdictIsOverturnedWhenLossComesBackAtTheLowerBitrate) {
  wan_link_t l(t0, 19000);
  int before = 0;
  auto quiet_until = l.t;
  for (int i = 0; i < 800 && l.c.feel_reverts() == 0; ++i) {
    const int cuts = l.c.feel_cuts();
    const int was = l.c.applied_kbps();
    feel_run(l, 0.5, [&](int) { return before == 0 ? 1.3 : l.t < quiet_until ? 0.3 : 3.0; }, feel_rtt_flat);
    if (l.c.feel_cuts() > cuts) {
      ASSERT_EQ(before, 0) << "second cut at " << l.c.applied_kbps();  // 不可以有第二刀
      before = was;
      quiet_until = l.t + 16s;
    }
  }
  ASSERT_GT(before, 0);
  EXPECT_EQ(l.c.feel_cuts(), 1);
  EXPECT_EQ(l.c.feel_reverts(), 1);
  EXPECT_NEAR(l.c.feel_base_pct(), 1.3, 0.2);  // 之後的門檻往上加這麼多（不超過那一刀降前的量）
  EXPECT_STREQ(l.c.last_reason(), "loss-feel-revert");
  EXPECT_EQ(l.c.applied_kbps(), before);  // 回到第一刀之前的碼率
}

// ==============================================================================
// §VR-ABR-WAN-HITCH（2026-12-05 晚）：體感看「每秒幾張要等補包或救不回」，不是缺包比例
// ==============================================================================
namespace {
  /// feel_run 再加一個量：hitch_per_s(kbps)＝每秒要等補包或救不回的幀數（每 500 ms 交一次，小數累計到整數才交）
  template<class L, class H>
  void hitch_run(wan_link_t &l, double secs, L &&loss_pct, H &&hitch_per_s, double &carry, int *highest = nullptr) {
    for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
      l.t += 100ms;
      l.c.on_rtt(20, l.t);
      for (int k = 0; k < 7; ++k) {
        l.c.on_owd(10020.0, l.t);
      }
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(20, l.t);
      if (i % 5 == 4) {
        const int send = static_cast<int>(l.c.applied_kbps() * 1.2);
        l.c.on_rates(send, send, l.t, 36, 36);
        l.c.on_wan_loss(loss_pct(l.c.applied_kbps()), 500, l.t);
        carry += hitch_per_s(l.c.applied_kbps()) * 0.5;
        const int n = static_cast<int>(carry);
        carry -= n;
        l.c.on_wan_hitch(n, 500, l.t);
        l.c.tick(l.t);
        if (highest) {
          *highest = std::max(*highest, l.c.applied_kbps());
        }
      }
    }
  }
  // 12-05 晚全速 144 Hz 那一場量到的斜率：線上每 Mbps 每 10 秒約 1.9 次補包，線上流量約是目標的 1.4 倍（FEC 40%）
  const auto hitch_1205 = [](int kbps) { return 0.19 * 1.4 * kbps / 1000.0; };
}  // namespace

// 那一場的形狀：缺包比例固定 1.5%（跟碼率無關），沒有排隊，但要等補包的幀數跟碼率成正比。原本的規則試一刀、比例沒變就撤銷、
// 之後一路加到上限（那一場 7 秒內 19 → 42 Mbps）；現在每一刀次數都少兩成＝有效，停在保底附近
TEST_F(VrAbrFastTest, WanHitchCountThatGrowsWithBitrateKeepsTheBitrateLow) {
  wan_link_t l(t0, 19000);
  double carry = 0.0;
  hitch_run(l, 120.0, [](int) { return 1.5; }, hitch_1205, carry);
  int highest = 0;
  hitch_run(l, 180.0, [](int) { return 1.5; }, hitch_1205, carry, &highest);
  EXPECT_GE(l.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
  EXPECT_LE(highest, 13000);
  EXPECT_EQ(l.c.feel_reverts(), 0);
  EXPECT_EQ(l.c.cuts(), 0);  // 不是塞車
  EXPECT_LT(hitch_1205(l.c.applied_kbps()), 3.0);
  // 對照：同一條線路、沒有人餵次數（原本的行為）會爬到上限
  wan_link_t o(t0, 19000);
  feel_run(o, 300.0, [](int) { return 1.5; }, feel_rtt_flat);
  EXPECT_GT(o.c.applied_kbps(), 40000);
}

// 次數跟碼率無關（固定每秒 4 次的短斷訊、比例 2%）：試一刀、兩個量都沒有少就撤銷；連續兩次試驗都這樣才把次數記成
// 線路本來就有的（一次的量只有二三十次，會判錯），之後不擋
TEST_F(VrAbrFastTest, WanHitchCountUnrelatedToBitrateIsNotHeldDown) {
  wan_link_t l(t0, 19000);
  double carry = 0.0;
  hitch_run(l, 60.0, [](int) { return 2.0; }, [](int) { return 4.0; }, carry);
  EXPECT_LT(l.c.hitch_base(), 1.0);  // 第一次試驗之後還沒有記
  hitch_run(l, 300.0, [](int) { return 2.0; }, [](int) { return 4.0; }, carry);
  EXPECT_GE(l.c.feel_reverts(), 2);
  EXPECT_NEAR(l.c.hitch_base(), 4.0, 2.5);
  EXPECT_EQ(l.c.applied_kbps(), 75000);
  EXPECT_LE(l.c.feel_cuts(), 3);
}

namespace {
  /// 帶雜訊的版本：每 500 ms 的次數是卜瓦松分布（平均＝hitch_per_s × 0.5），缺包比例平均 1.5%、同樣起伏。
  /// 亂數自己算（各平台的標準函式庫分布實作不同，結果要一樣）。回傳 60 秒之後的平均碼率，highest＝60 秒之後的最高碼率
  struct noisy_rng_t {
    std::uint64_t x;
    double uniform() {
      x = x * 6364136223846793005ULL + 1442695040888963407ULL;
      return (static_cast<double>(x >> 11) + 0.5) / 9007199254740992.0;
    }
    int poisson(double mean) {
      const double limit = std::exp(-mean);
      int n = 0;
      for (double prod = uniform(); prod > limit; prod *= uniform()) {
        ++n;
      }
      return n;
    }
  };
  template<class H>
  double hitch_noisy_run(fast::steady::time_point t0, unsigned seed, double secs, H &&hitch_per_s, int &highest) {
    wan_link_t l(t0, 19000);
    noisy_rng_t g {0x9E3779B97F4A7C15ULL * (seed + 1)};
    double sum = 0.0;
    int n = 0;
    highest = 0;
    for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
      l.t += 100ms;
      l.c.on_rtt(20, l.t);
      for (int k = 0; k < 7; ++k) {
        l.c.on_owd(10020.0, l.t);
      }
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(20, l.t);
      if (i % 5 == 4) {
        const int send = static_cast<int>(l.c.applied_kbps() * 1.2);
        l.c.on_rates(send, send, l.t, 36, 36);
        l.c.on_wan_loss(1.5 * g.poisson(3.0) / 3.0, 500, l.t);
        l.c.on_wan_hitch(g.poisson(hitch_per_s(l.c.applied_kbps()) * 0.5), 500, l.t);
        l.c.tick(l.t);
        if (i >= 600) {
          sum += l.c.applied_kbps();
          ++n;
          highest = std::max(highest, l.c.applied_kbps());
        }
      }
    }
    return sum / n;
  }
}  // namespace

// 12-05 晚那條線路加上雜訊（8～12 秒只有二三十次，起伏約兩成）：一次試驗有三成機率量不出「少了」。只判一次就把次數記成
// 線路本來就有的，門檻會一路墊高、碼率照樣加到上限（沒有這三條時六個種子的平均是 40 Mbps 以上）。
// 連續兩次才記、有效的一刀讓之前記的作廢、次數接近門檻時慢慢加：平均留在 20 Mbps 以下
TEST_F(VrAbrFastTest, WanHitchNoisyCountThatGrowsWithBitrateStaysLow) {
  double mean = 0.0;
  int ran_away = 0;
  for (unsigned seed = 1; seed <= 6; ++seed) {
    int highest = 0;
    mean += hitch_noisy_run(t0, seed, 300.0, hitch_1205, highest) / 6.0;
    ran_away += highest >= 45000;
  }
  EXPECT_LT(mean, 20000.0);
  EXPECT_LE(ran_away, 1);
}

// 次數跟碼率無關（平均每秒 3.5 次）加上雜訊：不可以因為雜訊一刀一刀降到保底。多數種子要回到上限附近
TEST_F(VrAbrFastTest, WanHitchNoisyCountUnrelatedToBitrateIsMostlyNotHeldDown) {
  double mean = 0.0;
  int reached = 0;
  for (unsigned seed = 1; seed <= 6; ++seed) {
    int highest = 0;
    // §VR-ABR-WAN-CEIL：次數仍多時一律每秒 0.5%（記成線路本來就有的也一樣），往上是用分鐘計的：看 8 分鐘、
    // 多數種子要到起點（19 Mbps）的兩倍以上（原本是 5 分鐘內到 60 Mbps，靠的是記了之後每秒 2% 的大步）
    mean += hitch_noisy_run(t0, seed, 480.0, [](int) { return 3.5; }, highest) / 6.0;
    reached += highest >= 45000;
  }
  EXPECT_GT(mean, 30000.0);
  EXPECT_GE(reached, 4);
}

// 次數偏高會擋回升；回到 2.0 以下才解除
TEST_F(VrAbrFastTest, WanHitchCountBlocksTheRampWithHysteresis) {
  wan_link_t l(t0, 19000);
  double carry = 0.0;
  double rate = 3.0;
  hitch_run(l, 10.0, [](int) { return 0.2; }, [&](int) { return rate; }, carry);
  EXPECT_TRUE(l.c.hitch_blocks(l.t));
  EXPECT_STREQ(l.c.ramp_block_reason(l.t), "hitch");
  const int held = l.c.applied_kbps();
  rate = 2.2;  // 還在遲滯區間內
  hitch_run(l, 10.0, [](int) { return 0.2; }, [&](int) { return rate; }, carry);
  EXPECT_TRUE(l.c.hitch_blocks(l.t));
  EXPECT_EQ(l.c.applied_kbps(), held);
  rate = 1.0;
  hitch_run(l, 12.0, [](int) { return 0.2; }, [&](int) { return rate; }, carry);
  EXPECT_FALSE(l.c.hitch_blocks(l.t));
  EXPECT_GT(l.c.applied_kbps(), held);
}

// 在保底以下、沒有排隊證據：次數再多也不擋（那不是碼率的問題），照樣爬回保底
TEST_F(VrAbrFastTest, WanHitchCountDoesNotBlockBelowTheLossFloor) {
  wan_link_t l(t0, 6000);
  double carry = 0.0;
  hitch_run(l, 20.0, [](int) { return 0.2; }, [](int) { return 5.0; }, carry);
  EXPECT_GE(l.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
}

// 區網規則下這個入口什麼都不做
TEST_F(VrAbrFastTest, WanHitchCountIsInertUnderLanRules) {
  fast::fast_controller_t c(150000);
  c.set_applied_kbps(40000);
  c.tick(t0);
  for (int i = 1; i <= 40; ++i) {
    c.on_wan_hitch(5, 500, t0 + i * 500ms);
    c.tick(t0 + i * 500ms);
  }
  EXPECT_FALSE(c.hitch_blocks(t0 + 20s));
  EXPECT_EQ(c.hitch_rate(), 0.0);
  EXPECT_STRNE(c.ramp_block_reason(t0 + 20s), "hitch");
}

// ==============================================================================
// §VR-ABR-WAN-LOSS（2026-12-05 午）：丟包跟碼率無關的外地線路不可以一路降到下限
// ==============================================================================

// 那一場的樣子：沒有在排隊，每隔幾秒一陣成串丟包（那 500 ms 收到的比送出的少 8%）。原本每一陣都照「收到的量」再降一刀，
// 三分鐘到 2 Mbps；現在最低到保底（10 Mbps），已經在保底就不降
TEST_F(VrAbrFastTest, WanLossBurstsWithoutAQueueStopAtTheFloor) {
  wan_link_t l(t0, 12000);
  l.cap = 12000;
  l.run(3.0, [](double) { return 0.0; });
  ASSERT_TRUE(l.c.remote());
  int lowest = l.c.applied_kbps();
  for (int k = 0; k < 30; ++k) {
    l.run(0.5, [](double) { return 0.0; }, 0.92);
    l.c.on_loss(13, l.t);
    l.c.tick(l.t);
    lowest = std::min(lowest, l.c.applied_kbps());
    l.run(3.0, [](double) { return 0.0; });
    if (k == 14) {
      l.cap = fast::k_wan_loss_floor_kbps;  // 後半：停在保底（回升不上去），每一陣都應該是「不降」
    }
  }
  EXPECT_EQ(lowest, fast::k_wan_loss_floor_kbps);
  EXPECT_GE(l.c.wan_loss_floor_skips(), 14);
  EXPECT_FALSE(l.c.wan_queue_evidence(l.t));
  // 同一條線路真的開始排隊：照舊降，可以降到保底以下
  l.run(2.0, [](double) { return 30.0; }, 0.92);
  EXPECT_LT(l.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
  EXPECT_STREQ(l.c.last_reason(), "owd-queue");
}

// 已經被壓在 2.3 Mbps（升級前的場次、或有排隊證據時降下去的）：缺包 3% 沒有在排隊。原本缺包偏高一直擋著回升、
// 低於 8 Mbps 又不能再試一刀，整場停在那裡；現在保底以下不擋，幾秒內回到保底，再把這個量記成線路本來就有的往上探
TEST_F(VrAbrFastTest, WanBelowTheFloorClimbsBackDespiteLoss) {
  wan_link_t l(t0, 2300);
  const auto loss = [](int) { return 3.0; };
  feel_run(l, 12.0, loss, feel_rtt_flat);
  EXPECT_GE(l.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
  EXPECT_EQ(l.c.cuts(), 0);
  feel_run(l, 90.0, loss, feel_rtt_flat);
  EXPECT_GT(l.c.feel_base_pct(), 2.0);  // 3% 記成線路本來就有的（在保底學到，或試一刀沒有變少）
  EXPECT_GT(l.c.applied_kbps(), 30000);
}

// 保底以下時補包量大、解碼吃緊也不擋回升（講的都不是碼率）；回到保底以上照舊擋
TEST_F(VrAbrFastTest, WanBelowTheFloorIgnoresRepairAndDecodeBlocks) {
  wan_link_t l(t0, 4000);
  l.cap = 4000;  // 先停在 4 Mbps
  l.run(3.0, [](double) { return 0.0; });
  l.cap = 75000;
  l.c.set_cap_kbps(l.cap);
  for (int i = 0; i < 8; ++i) {
    l.c.on_repair_load(8.0, l.t + i * 500ms);
  }
  l.t += 4s;
  l.c.on_rates(4800, 4800, l.t, 72, 72);
  l.c.on_owd(10020.0, l.t);
  ASSERT_TRUE(l.c.repair_tight(l.t));
  EXPECT_STRNE(l.c.ramp_block_reason(l.t), "repair");
  l.c.set_applied_kbps(20000, l.t);
  l.c.on_rates(24000, 24000, l.t, 72, 72);
  EXPECT_STREQ(l.c.ramp_block_reason(l.t), "repair");
}

// 12-05 午：碼率 2～3 Mbps 時被判了六次解碼過載。丟包、等補包之後幾張一起到，「進佇列到解出」的中位數也跟著變長
// （5.6 ms，超過週期的 65%），解碼器本身只花 3 ms。前 1.5 秒內有丟包或補包的回報不採用
TEST_F(VrAbrFastTest, WanDecodeReportsDuringLossAreNotOverload) {
  wan_link_t l(t0, 30000);
  l.cap = 30000;
  l.run(3.0, [](double) { return 0.0; });
  for (int i = 0; i < 6; ++i) {
    l.run(1.0, [](double) { return 0.0; });
    l.c.on_loss(1, l.t - 300ms);
    l.c.on_decode(14000, 6944, l.t, 5600);
    l.c.tick(l.t);
    EXPECT_STRNE(l.c.ramp_block_reason(l.t), "decode");
  }
  EXPECT_EQ(l.c.cuts(), 0);
  EXPECT_EQ(l.c.wan_decode_skips(), 6);
  // 沒有丟包的時候同樣的數字：照舊算過載
  l.run(3.0, [](double) { return 0.0; });
  l.c.on_decode(14000, 6944, l.t, 5600);
  l.run(1.0, [](double) { return 0.0; });
  l.c.on_decode(14000, 6944, l.t, 5600);
  l.c.tick(l.t);
  EXPECT_EQ(l.c.cuts(), 1);
  EXPECT_STREQ(l.c.last_reason(), "decode-overload");
  EXPECT_EQ(l.c.applied_kbps(), 27000);

  // 已經在保底以下：解碼過載不再降（這麼低的碼率不是解碼慢的原因）
  wan_link_t low(t0, 9000);
  low.cap = 9000;
  low.run(3.0, [](double) { return 0.0; });
  low.c.on_decode(14000, 6944, low.t, 9000);
  low.run(1.0, [](double) { return 0.0; });
  low.c.on_decode(14000, 6944, low.t, 9000);
  low.c.tick(low.t);
  EXPECT_EQ(low.c.cuts(), 0);
  EXPECT_EQ(low.c.applied_kbps(), 9000);
  EXPECT_EQ(low.c.wan_loss_floor_skips(), 1);
}

// 限速器直接丟、不排隊：連續兩筆回報都只收到六成＝不是隨機丟包，可以降到保底以下。只少一成的成串丟包停在保底
TEST_F(VrAbrFastTest, WanPolicerBelowTheFloorIsStillFollowed) {
  wan_link_t l(t0, 12000);
  l.cap = 12000;
  l.run(3.0, [](double) { return 0.0; });
  l.run(0.5, [](double) { return 0.0; }, 0.88);
  l.c.on_loss(13, l.t);
  l.c.tick(l.t);
  EXPECT_EQ(l.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
  l.run(4.0, [](double) { return 0.0; });
  l.run(1.5, [](double) { return 0.0; }, 0.60);
  EXPECT_TRUE(l.c.wan_queue_evidence(l.t));
  EXPECT_LT(l.c.applied_kbps(), 8000);
  // 一秒的短斷訊（收不到四分之一）不算限速器
  wan_link_t o(t0, 12000);
  o.cap = 12000;
  o.run(3.0, [](double) { return 0.0; });
  o.run(1.0, [](double) { return 0.0; }, 0.20);
  EXPECT_FALSE(o.c.wan_queue_evidence(o.t));
  EXPECT_GE(o.c.applied_kbps(), fast::k_wan_loss_floor_kbps);
}

// 確認過送得動 30 Mbps 的線路：一陣丟包（那 500 ms 只收到一半）最低降到它的一半，塞車點留在原本的地方，幾秒內回去
TEST_F(VrAbrFastTest, WanLossOnlyCutKeepsHalfOfTheProvenRateAndTheCongestionPoint) {
  wan_link_t l(t0, 30000);
  l.cap = 30000;
  l.run(25.0, [](double) { return 0.0; });  // 起始 20 Mbps 爬到 30，再撐滿 10 秒
  ASSERT_EQ(l.c.wan_proven_kbps(), 30000);
  EXPECT_EQ(l.c.wan_loss_floor_kbps(l.t), 15000);
  l.run(0.5, [](double) { return 0.0; }, 0.50);
  l.c.on_loss(13, l.t);
  l.c.tick(l.t);
  EXPECT_STREQ(l.c.last_reason(), "loss-ge-2+persistent");
  EXPECT_EQ(l.c.applied_kbps(), 15000);
  EXPECT_GE(l.c.remote_ref_kbps(), 27000);
  // §VR-ABR-WAN-CEIL：幾秒內回到出事那個碼率的七成，再往上慢慢試探，約一分鐘多回到原本的碼率
  l.run(5.0, [](double) { return 0.0; });
  EXPECT_GE(l.c.applied_kbps(), 21000);
  EXPECT_LT(l.c.applied_kbps(), 23000);
  EXPECT_EQ(l.c.wan_trouble_kbps(), 30000);
  EXPECT_STREQ(l.c.ramp_limit_reason(l.t), "slow-ceil");
  l.run(85.0, [](double) { return 0.0; });
  EXPECT_EQ(l.c.applied_kbps(), 30000);
  // 真的塞車（常駐佇列 40 ms、只收到六成）：照舊降到容量，確認過的碼率也跟著壓回來
  l.run(12.0, [](double) { return 0.0; });
  l.run(3.0, [](double) { return 40.0; }, 0.60);
  EXPECT_LT(l.c.applied_kbps(), 15000);
  EXPECT_LT(l.c.wan_proven_kbps(), 25000);
}

// 排隊的證據：常駐佇列 ≥ 8 ms，消掉之後 1.5 秒內仍算；之後不算
TEST_F(VrAbrFastTest, WanQueueEvidenceFollowsTheStandingQueue) {
  wan_link_t l(t0, 12000);
  l.cap = 12000;
  l.run(3.0, [](double) { return 0.0; });
  EXPECT_FALSE(l.c.wan_queue_evidence(l.t));
  l.run(1.0, [](double) { return 12.0; });
  EXPECT_TRUE(l.c.wan_queue_evidence(l.t));
  l.run(1.0, [](double) { return 0.0; });
  EXPECT_TRUE(l.c.wan_queue_evidence(l.t));
  l.run(1.5, [](double) { return 0.0; });
  EXPECT_FALSE(l.c.wan_queue_evidence(l.t));
}

// 沒有排隊證據的刀不可以把進行中的 loss-feel 試驗作廢：成串丟包的線路每幾秒一刀，試驗永遠判不完、上限一次一次留下來
TEST_F(VrAbrFastTest, WanLossOnlyCutDoesNotCancelTheFeelTrial) {
  wan_link_t l(t0, 19000);
  l.cap = 40000;
  const auto loss = [](int) { return 3.0; };
  int cuts = 0;
  for (int i = 0; i < 400 && l.c.feel_reverts() == 0; ++i) {
    feel_run(l, 0.5, loss, feel_rtt_flat);
    if (l.c.feel_cuts() > cuts) {
      cuts = l.c.feel_cuts();
      // 試驗進行中來一陣成串丟包（沒有在排隊）
      l.c.on_rates(static_cast<int>(l.c.applied_kbps() * 1.2 * 0.92), static_cast<int>(l.c.applied_kbps() * 1.2), l.t, 36, 36);
      l.c.on_loss(13, l.t);
      l.c.tick(l.t);
    }
  }
  EXPECT_EQ(l.c.feel_cuts(), 1);
  EXPECT_EQ(l.c.feel_reverts(), 1);  // 降了沒有變少：撤銷，3% 記成線路本來就有的
  EXPECT_GT(l.c.feel_base_pct(), 2.0);
}

// 區網規則：保底、排隊證據、解碼回報的過濾都不存在
TEST_F(VrAbrFastTest, WanLossRulesAreInertUnderLanRules) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_applied_kbps(5000);
  c.on_rtt(1, t0);
  c.update_remote(1, t0);
  c.tick(t0);
  ASSERT_FALSE(c.remote());
  c.on_loss(1, t0 + 1s);
  c.on_decode(14000, 6944, t0 + 1s, 9000);
  c.on_decode(14000, 6944, t0 + 2s, 9000);
  c.tick(t0 + 2s);
  EXPECT_EQ(c.cuts(), 1);  // 5 Mbps 照樣因為解碼過載降
  EXPECT_EQ(c.applied_kbps(), 4500);
  EXPECT_EQ(c.wan_loss_floor_skips(), 0);
  EXPECT_EQ(c.wan_decode_skips(), 0);
  EXPECT_FALSE(c.wan_queue_evidence(t0 + 2s));
  EXPECT_FALSE(c.wan_below_loss_floor(t0 + 2s));
}

// --- 審查補的情況 ---

// 使用者把碼率上限設在保底以下（6 Mbps）：保底跟著上限走。沒有排隊證據的成串丟包完全不降，有排隊時照舊降
TEST_F(VrAbrFastTest, WanLossFloorFollowsACapBelowIt) {
  wan_link_t l(t0, 6000);
  l.cap = 6000;
  l.run(3.0, [](double) { return 0.0; });
  ASSERT_TRUE(l.c.remote());
  ASSERT_EQ(l.c.applied_kbps(), 6000);
  EXPECT_EQ(l.c.wan_loss_floor_kbps(l.t), 6000);
  for (int k = 0; k < 6; ++k) {
    l.run(0.5, [](double) { return 0.0; }, 0.92);
    l.c.on_loss(13, l.t);
    l.c.tick(l.t);
    l.run(3.0, [](double) { return 0.0; });
  }
  EXPECT_EQ(l.c.applied_kbps(), 6000);
  EXPECT_EQ(l.c.cuts(), 0);
  EXPECT_FALSE(l.c.wan_below_loss_floor(l.t));  // 已經在上限：不是「保底以下」
  l.run(2.0, [](double) { return 30.0; }, 0.80);
  EXPECT_LT(l.c.applied_kbps(), 6000);
}

// 開場那一刀（12-05 午 10:51:04，frame-drop+delay 20000 → 6933）：連續幾幀收不齊但沒有在排隊，最低到保底；
// 同樣的幀、佇列已經長起來：照收到的量降到保底以下
TEST_F(VrAbrFastTest, WanShortFramesWithoutAQueueStopAtTheFloor) {
  const auto burst = [&](double queue_ms) {
    wan_link_t l(t0, 19000);
    l.cap = 20000;
    l.run(3.0, [](double) { return 0.0; });
    for (int k = 0; k < 3 && l.c.cuts() == 0; ++k) {
      short_frames(l, 1000 + k * 10, 10, 40, 13, 0, 1, queue_ms);  // 每幀只收到三成，連續 10 幀
      l.c.tick(l.t);
    }
    l.c.tick(l.t);
    return l.c.applied_kbps();
  };
  const int no_queue = burst(0.0);
  const int queued = burst(40.0);
  EXPECT_GE(no_queue, fast::k_wan_loss_floor_kbps);
  EXPECT_LT(queued, fast::k_wan_loss_floor_kbps);
}

// 從來不回報單向延遲的 client（舊版）：排隊的證據只能看往返時間。往返時間平穩時成串丟包停在保底
TEST_F(VrAbrFastTest, WanLossFloorWorksWithoutOwdReports) {
  fast::fast_controller_t c(150000);
  c.set_far_peer(true);
  c.set_cap_kbps(12000);
  c.set_applied_kbps(12000);
  auto t = t0;
  c.on_rtt(25, t);
  c.update_remote(25, t);
  c.tick(t);
  ASSERT_TRUE(c.remote());
  int lowest = c.applied_kbps();
  for (int i = 0; i < 400; ++i) {
    t += 100ms;
    c.on_rtt(25 + (i % 3), t);
    c.update_remote(25, t);
    if (i % 5 == 4) {
      const int send = static_cast<int>(c.applied_kbps() * 1.2);
      const bool burst = i % 40 == 39;
      c.on_rates(static_cast<int>(send * (burst ? 0.92 : 1.0)), send, t, 72, 72);
      if (burst) {
        c.on_loss(13, t);
      }
      c.tick(t);
      lowest = std::min(lowest, c.applied_kbps());
    }
  }
  EXPECT_FALSE(c.wan_queue_evidence(t));
  EXPECT_GE(lowest, fast::k_wan_loss_floor_kbps);
}

// 12-05 午那一場：單向延遲的常駐佇列是 0，往返時間自己晃上去 15 ms（上行或 client 那一端）。這不是下行在排隊：
// 成串丟包照樣停在保底。從來不回報單向延遲的 client 只有往返時間可看，那時才算排隊的證據
TEST_F(VrAbrFastTest, WanRttWanderIsNotQueueEvidenceWhenOwdSaysNoQueue) {
  wan_link_t l(t0, 12000);
  l.cap = 12000;
  l.run(40.0, [](double) { return 0.0; });  // 30 秒內沒有塞車降碼，往返時間那一條才動作
  int lowest = l.c.applied_kbps();
  for (int k = 0; k < 6; ++k) {
    l.run(3.5, [](double) { return 0.0; }, 1.0, 36);
    EXPECT_FALSE(l.c.wan_queue_evidence(l.t));
    l.run(0.5, [](double) { return 0.0; }, 0.92, 36);
    l.c.on_loss(13, l.t);
    l.c.tick(l.t);
    lowest = std::min(lowest, l.c.applied_kbps());
  }
  EXPECT_GE(lowest, fast::k_wan_loss_floor_kbps);

  fast::fast_controller_t c(150000);
  c.set_far_peer(true);
  c.set_cap_kbps(12000);
  c.set_applied_kbps(12000);
  auto t = t0;
  c.on_rtt(20, t);
  c.update_remote(20, t);
  c.tick(t);
  for (int i = 0; i < 460; ++i) {
    t += 100ms;
    const int rtt = i < 400 ? 20 : 36;
    c.on_rtt(rtt, t);
    c.update_remote(rtt, t);
    if (i % 5 == 4) {
      const int send = static_cast<int>(c.applied_kbps() * 1.2);
      c.on_rates(send, send, t, 72, 72);
      c.on_wan_loss(0.0, 500, t);
      c.tick(t);
    }
  }
  EXPECT_TRUE(c.wan_queue_evidence(t));
}

// ---------------------------------------------------------------------------------------------------------------------
// §VR-ABR-WAN-CEIL（2026-12-06）：回升不可以在十秒左右把碼率加到兩三倍再斷訊，不論幀率
namespace {
  /// 12-06 凌晨真頭盔場次的線路模型（參數取自 host log 的 10 秒行與事件行；同一個模型對 2.0.436 的結果見各測試的註解）：
  /// 每秒等補包的次數＝hitch_per_mbps × 碼率（Mbps）＋hitch_flat，帶卜瓦松雜訊；缺包比例平均 loss_pct；
  /// 碼率超過 cliff 1.5 秒就掉一串（那 500 ms 只收到一半、on_loss 13 張、client 回報斷訊），超過時缺包與次數也變多
  struct ceil_line_t {
    int fps;
    double hitch_per_mbps;
    double hitch_flat;
    double loss_pct;
    int cliff;
  };
  struct ceil_result_t {
    int outages = 0;
    double max_growth = 0.0;  ///< 15 秒之後，任一時刻的碼率 ÷ 10 秒前的碼率，最大值
    double mean = 0.0;
    int highest = 0;
    double to_cap = -1.0;     ///< 第一次到上限（75 Mbps）的時刻（秒）
    double back = -1.0;       ///< 最後一次斷訊之後多久回到斷訊時的碼率（秒）
  };
  /// outage_at_cap_after＞0：那個時刻之後第一次在上限時掉一串（只一次）
  ceil_result_t ceil_run(fast::steady::time_point t0, const ceil_line_t &L, unsigned seed, double secs, int rtt_ms = 20, double outage_at_cap_after = 0.0) {
    wan_link_t l(t0, 148988, rtt_ms);
    l.c.set_stream_fps(L.fps);
    noisy_rng_t g {0x9E3779B97F4A7C15ULL * (seed + 1)};
    ceil_result_t r;
    std::deque<int> hist;
    double over_s = 0.0, sum = 0.0, outage_at = -1.0;
    int n = 0, outage_kbps = 0;
    bool did_one = false;
    for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
      l.t += 100ms;
      l.c.on_rtt(rtt_ms, l.t);
      for (int k = 0; k < 7; ++k) {
        l.c.on_owd(10020.0, l.t);
      }
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(rtt_ms, l.t);
      if (i % 5 != 4) {
        continue;
      }
      const double s = std::chrono::duration<double>(l.t - t0).count();
      const int kb = l.c.applied_kbps();
      const bool over = L.cliff > 0 && kb > L.cliff;
      double loss = L.loss_pct * g.poisson(3.0) / 3.0;
      double hitch = L.hitch_per_mbps * kb / 1000.0 + L.hitch_flat;
      if (over) {
        loss += 2.0 + 4.0 * (kb - L.cliff) / L.cliff;
        hitch += 4.0;
      }
      over_s = over ? over_s + 0.5 : 0.0;
      bool outage = over_s >= 1.5;
      if (outage_at_cap_after > 0.0 && !did_one && kb >= l.cap && s > outage_at_cap_after) {
        outage = did_one = true;
      }
      const int send = static_cast<int>(kb * 1.2);
      l.c.on_rates(outage ? send / 2 : send, send, l.t, 36, 36);
      l.c.on_wan_loss(loss, 500, l.t);
      l.c.on_wan_hitch(g.poisson(hitch * 0.5), 500, l.t);
      if (outage) {
        over_s = 0.0;
        ++r.outages;
        outage_at = s;
        outage_kbps = kb;
        r.back = -1.0;
        l.c.on_wan_outage(kb, l.t);
        l.c.on_loss(13, l.t);
      }
      l.c.tick(l.t);
      const int now_kb = l.c.applied_kbps();
      if (outage_at >= 0.0 && r.back < 0.0 && s > outage_at && now_kb >= outage_kbps) {
        r.back = s - outage_at;
      }
      if (r.to_cap < 0.0 && now_kb >= l.cap) {
        r.to_cap = s;
      }
      hist.push_back(now_kb);
      if (hist.size() > 21) {
        hist.pop_front();
      }
      if (s > 15.0) {  // 開場第一次探頂不算
        r.max_growth = std::max(r.max_growth, static_cast<double>(now_kb) / hist.front());
        sum += now_kb;
        ++n;
        r.highest = std::max(r.highest, now_kb);
      }
    }
    r.mean = n > 0 ? sum / n : 0.0;
    return r;
  }
  /// 四個種子：斷訊次數的總和、最大的 10 秒成長倍數、最高碼率、平均碼率
  struct ceil_sum_t {
    int outages = 0;
    double max_growth = 0.0;
    int highest = 0;
    double mean = 0.0;
  };
  ceil_sum_t ceil_seeds(fast::steady::time_point t0, const ceil_line_t &L) {
    ceil_sum_t a;
    for (unsigned seed = 1; seed <= 4; ++seed) {
      const auto r = ceil_run(t0, L, seed, 300.0);
      a.outages += r.outages;
      a.max_growth = std::max(a.max_growth, r.max_growth);
      a.highest = std::max(a.highest, r.highest);
      a.mean += r.mean / 4.0;
    }
    return a;
  }
}  // namespace

// 120 Hz 那一場（t120）：每秒 1.1～1.5 次（到不了舊的 1.25／2.5）、35～41 Mbps 出事。2.0.436 同一個模型四個種子 5 分鐘
// 共 37 次斷訊、10 秒最多 2.4 倍、最高衝到 48 Mbps；現在不超過 12 次、不超過 1.7 倍（降碼後回到上界七成的那一段）、
// 不會衝過出事的碼率一成以上，平均碼率不比原本（約 22.7 Mbps）低
TEST_F(VrAbrFastTest, WanCeilReplay120HzDoesNotShootPastWhereItBroke) {
  const auto a = ceil_seeds(t0, {120, 0.055, 0.0, 1.2, 36000});
  EXPECT_LE(a.outages, 12);
  EXPECT_LE(a.max_growth, 1.7);
  EXPECT_LE(a.highest, 39600);
  EXPECT_GT(a.mean, 22000.0);
}

// 90/45＋補幀的查核場（v1）：每秒 0.2～1.8 次，20 秒 16.9 → 75 Mbps。2.0.436 同一個模型共 61 次斷訊、10 秒最多 3.6 倍、
// 最高 62 Mbps
TEST_F(VrAbrFastTest, WanCeilReplay45HzDoesNotShootPastWhereItBroke) {
  const auto a = ceil_seeds(t0, {45, 0.030, 0.0, 1.1, 46000});
  EXPECT_LE(a.outages, 10);
  EXPECT_LE(a.max_growth, 2.2);  // 最大的一段是撤銷一刀＋回到上界七成，不是往上探
  EXPECT_LE(a.highest, 50600);
  EXPECT_GT(a.mean, 27000.0);
}

// 半速＋補幀每秒 72 張（使用者下一次配戴要測的）：2.0.436 同一個模型共 57 次斷訊、10 秒最多 2.5 倍、最高 49 Mbps
TEST_F(VrAbrFastTest, WanCeilReplay72HzDoesNotShootPastWhereItBroke) {
  const auto a = ceil_seeds(t0, {72, 0.045, 0.0, 1.2, 40000});
  EXPECT_LE(a.outages, 12);
  EXPECT_LE(a.max_growth, 1.7);
  EXPECT_LE(a.highest, 44000);
  EXPECT_GT(a.mean, 24000.0);
}

// 全速 144 Hz（t144、12-05 play5 的斜率）：次數本來就擋得住，結果不比 2.0.436 差（同一個模型：各 1 次斷訊、最高 17.6 Mbps；
// play5 沒有斷訊、平均 13～14 Mbps，一個種子 39 Mbps）
TEST_F(VrAbrFastTest, WanCeilReplay144HzIsNotWorseThanBefore) {
  const auto a = ceil_seeds(t0, {144, 0.19, 0.0, 1.1, 34000});
  EXPECT_LE(a.outages, 4);
  EXPECT_LE(a.max_growth, 1.5);
  EXPECT_GT(a.mean, 12000.0);
  const auto b = ceil_seeds(t0, {144, 0.266, 0.0, 1.5, 0});
  EXPECT_EQ(b.outages, 0);
  EXPECT_LE(b.max_growth, 1.4);
  EXPECT_GT(b.mean, 12000.0);
}

// 不退步 (1)：區網完全不受影響——幀率、斷訊回報都交進去，碼率照常在上限，不印 hitch、沒有上界
TEST_F(VrAbrFastTest, WanCeilIsInertUnderLanRules) {
  const auto r = ceil_run(t0, {72, 0.3, 2.0, 1.5, 0}, 1, 60.0, 1, 20.0);
  EXPECT_EQ(r.outages, 1);
  fast::fast_controller_t c(150000);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(75000);
  c.set_stream_fps(72);
  c.on_rtt(1, t0);
  c.update_remote(1, t0);
  c.tick(t0);
  for (int i = 1; i <= 40; ++i) {
    const auto t = t0 + i * 500ms;
    c.on_rtt(1, t);
    c.update_remote(1, t);
    c.on_wan_hitch(5, 500, t);
    c.on_wan_outage(75000, t);
    c.tick(t);
  }
  EXPECT_FALSE(c.remote());
  EXPECT_EQ(c.applied_kbps(), 75000);
  EXPECT_EQ(c.wan_trouble_kbps(), 0);
  EXPECT_FALSE(c.wan_probe_done());
  EXPECT_FALSE(c.hitch_slow());
  EXPECT_DOUBLE_EQ(c.hitch_rate(), 0.0);
  EXPECT_STREQ(c.ramp_limit_reason(t0 + 20s), "none");
}

// 不退步 (2)：外地線路乾淨（沒有補包、沒有斷訊）：開場 20 → 75 Mbps 仍在 10 秒內，之後沒有任何限制
TEST_F(VrAbrFastTest, WanCeilCleanLineStillReachesTheCapWithinTenSeconds) {
  for (int fps : {144, 120, 72, 45}) {
    const auto r = ceil_run(t0, {fps, 0.0, 0.0, 0.0, 0}, 1, 60.0);
    EXPECT_GT(r.to_cap, 0.0) << fps;
    EXPECT_LE(r.to_cap, 10.0) << fps;
    EXPECT_EQ(r.outages, 0);
  }
}

// 不退步 (3)：乾淨的外地線路只出過一次事（在上限時掉一串）：幾秒內回到七成，90 秒內回到上限（「合理」定在這裡）；
// 但不是幾秒內（2.0.436 是 10.5 秒，那就是「十秒加到兩倍」）
TEST_F(VrAbrFastTest, WanCeilSingleOutageOnACleanLineComesBackWithinNinetySeconds) {
  for (int fps : {144, 72}) {
    const auto r = ceil_run(t0, {fps, 0.0, 0.0, 0.0, 0}, 1, 200.0, 20, 30.0);
    EXPECT_EQ(r.outages, 1) << fps;
    EXPECT_GE(r.back, 45.0) << fps;
    EXPECT_LE(r.back, 90.0) << fps;
    EXPECT_LE(r.max_growth, 1.6) << fps;
  }
}

// 放慢的門檻依幀率換算（每秒 1.25 次 × 幀率 ÷ 144），有遲滯：到門檻才放慢、回到七成以下才解除
TEST_F(VrAbrFastTest, WanCeilHitchSlowThresholdScalesWithFrameRateAndHasHysteresis) {
  wan_link_t l(t0, 19000);
  EXPECT_DOUBLE_EQ(l.c.hitch_slow_per_s(), 1.25);  // 不知道幀率：照 144 算
  l.c.set_stream_fps(72);
  EXPECT_DOUBLE_EQ(l.c.hitch_slow_per_s(), 0.625);
  l.c.set_stream_fps(45);
  EXPECT_NEAR(l.c.hitch_slow_per_s(), 0.39, 0.005);
  l.c.set_stream_fps(20);
  EXPECT_DOUBLE_EQ(l.c.hitch_slow_per_s(), 1.25 * 0.3);
  l.c.set_stream_fps(240);
  EXPECT_DOUBLE_EQ(l.c.hitch_slow_per_s(), 1.25);
  l.c.set_stream_fps(72);
  const auto feed = [&](double per_s, double secs) {
    double carry = 0.0;
    for (int i = 0; i < static_cast<int>(secs * 2); ++i) {
      l.t += 500ms;
      l.c.on_rtt(20, l.t);
      l.c.update_remote(20, l.t);
      carry += per_s * 0.5;
      const int n = static_cast<int>(carry);
      carry -= n;
      l.c.on_wan_hitch(n, 500, l.t);
    }
  };
  feed(0.5, 10.0);  // 72 Hz 的門檻 0.625：還沒到
  EXPECT_FALSE(l.c.hitch_slow());
  EXPECT_STREQ(l.c.ramp_limit_reason(l.t), "none");
  feed(1.0, 10.0);  // 144 Hz 的門檻（1.25）到不了，72 Hz 的到了
  EXPECT_TRUE(l.c.hitch_slow());
  EXPECT_STREQ(l.c.ramp_limit_reason(l.t), "slow-hitch");
  feed(0.5, 10.0);  // 回到 0.5：還在七成（0.44）以上，不解除
  EXPECT_TRUE(l.c.hitch_slow());
  feed(0.25, 10.0);
  EXPECT_FALSE(l.c.hitch_slow());
}

// 記成「線路本來就有的次數」之後回升仍是每秒 0.5%（2.0.436 是每秒 2%：t144 那一場 60 秒 14.9 → 33.8 Mbps，當時每秒 7.9 次）
TEST_F(VrAbrFastTest, WanCeilOwnHitchCountDoesNotBringBackTheBigSteps) {
  wan_link_t l(t0, 19000);
  double carry = 0.0;
  hitch_run(l, 360.0, [](int) { return 2.0; }, [](int) { return 4.0; }, carry);
  ASSERT_GT(l.c.hitch_base(), 1.0);  // 已經記了
  EXPECT_STREQ(l.c.ramp_block_reason(l.t), "none");  // 不擋
  int lowest = l.c.applied_kbps();
  // 之後任何 60 秒都不超過 1.4 倍（每秒 0.5% 是 1.35 倍）
  std::deque<int> hist;
  double worst = 0.0;
  for (int i = 0; i < 240; ++i) {
    hitch_run(l, 0.5, [](int) { return 2.0; }, [](int) { return 4.0; }, carry);
    hist.push_back(l.c.applied_kbps());
    if (hist.size() > 121) {
      hist.pop_front();
    }
    worst = std::max(worst, static_cast<double>(hist.back()) / hist.front());
    lowest = std::min(lowest, l.c.applied_kbps());
  }
  EXPECT_LE(worst, 1.4);
  EXPECT_GE(lowest, fast::k_wan_loss_floor_kbps);
}

// 上界的記法：有排隊證據的刀直接記成當時的碼率；沒有排隊證據的只往上記；同一點附近再出事安靜期加倍；換路就作廢
TEST_F(VrAbrFastTest, WanCeilRemembersWhereItBrokeAndBacksOffOnRepeats) {
  wan_link_t l(t0, 30000);
  l.run(25.0, [](double) { return 0.0; });
  ASSERT_EQ(l.c.applied_kbps(), 75000);
  EXPECT_EQ(l.c.wan_trouble_kbps(), 0);
  EXPECT_FALSE(l.c.wan_probe_done());
  l.c.on_wan_outage(60000, l.t);  // 沒有降碼也要記
  EXPECT_EQ(l.c.wan_trouble_kbps(), 60000);
  EXPECT_EQ(l.c.wan_trouble_near_kbps(), 42000);
  EXPECT_TRUE(l.c.wan_probe_done());
  EXPECT_EQ(l.c.wan_trouble_quiet_s(), 60);
  EXPECT_NEAR(l.c.wan_trouble_probe_pct(l.t + 30s), 0.5, 1e-9);
  EXPECT_NEAR(l.c.wan_trouble_probe_pct(l.t + 120s), 1.0, 1e-9);
  EXPECT_NEAR(l.c.wan_trouble_probe_pct(l.t + 600s), 2.0, 1e-9);
  l.c.on_wan_outage(30000, l.t + 10s);  // 較低的碼率、沒有排隊證據：不往下記
  EXPECT_EQ(l.c.wan_trouble_kbps(), 60000);
  EXPECT_EQ(l.c.wan_trouble_quiet_s(), 60);
  l.c.on_wan_outage(66000, l.t + 20s);  // 同一點附近又出事：往上記、安靜期加倍
  EXPECT_EQ(l.c.wan_trouble_kbps(), 66000);
  EXPECT_EQ(l.c.wan_trouble_quiet_s(), 120);
  l.t += 30s;
  // 真的塞車（常駐佇列）：上界記成那一刀之前的碼率
  const int before = l.c.applied_kbps();
  l.run(0.8, [](double s) { return 100.0 * s; }, 0.8);
  EXPECT_STREQ(l.c.last_reason(), "owd-queue");
  EXPECT_EQ(l.c.wan_trouble_kbps(), before);
  // 同一次出事的後續刀（12-06 實測：owd-queue 把 30.7 降到 16.3 Mbps，150 ms 後又一刀 frame-drop+delay）：
  // 上界不可以被改寫成已經降過的碼率
  const int after_first = l.c.applied_kbps();
  short_frames(l, 5000, 5, 40, 12);
  l.c.tick(l.t);
  EXPECT_STREQ(l.c.last_reason(), "frame-drop+delay");
  EXPECT_LT(l.c.applied_kbps(), after_first);
  EXPECT_EQ(l.c.wan_trouble_kbps(), before);
  // 第一刀沒有排隊證據（不往下記）、同一次出事的後續刀有：上界記成這一次出事開始時的碼率，不是降過的碼率
  l.run(12.0, [](double) { return 0.0; });
  const int started = l.c.applied_kbps();
  ASSERT_LT(started, l.c.wan_trouble_kbps());
  l.c.on_wan_outage(started, l.t);
  EXPECT_EQ(l.c.wan_trouble_kbps(), before);
  l.c.set_applied_kbps(started * 8 / 10, l.t);
  l.run(1.0, [](double) { return 0.0; });
  short_frames(l, 6000, 5, 40, 12);
  l.c.tick(l.t);
  EXPECT_STREQ(l.c.last_reason(), "frame-drop+delay");
  EXPECT_EQ(l.c.wan_trouble_kbps(), started);
  // 斷訊後拉回不超過上界的七成
  l.run(12.0, [](double) { return 0.0; });
  EXPECT_LE(l.c.on_outage_restored(before, l.t), l.c.wan_trouble_near_kbps());
  l.c.on_path_upgraded(l.t);
  EXPECT_EQ(l.c.wan_trouble_kbps(), 0);
  EXPECT_FALSE(l.c.wan_probe_done());
}

// 12-06 真頭盔（72 張）：回升被放慢了一陣子，解除後的第一步是一整秒的量（+25%），一步跨過「確認過送得動的碼率」
// （23.7 → 29.6 Mbps，8 秒後掉 13 張）與上界的七成（23.1 → 27.7 Mbps）——限速只在已經到了那個碼率之後才生效。
// 回升的一步最多到那個碼率。用 72 Hz 的線路模型跑四個種子，每一步 ramp-clean 都檢查；沒有夾住時這裡會看到
// 一步越過好幾 Mbps
TEST_F(VrAbrFastTest, WanCeilARampStepStopsWhereTheSlowProbingStarts) {
  const ceil_line_t L {72, 0.045, 0.0, 1.2, 40000};
  int reached = 0;
  for (unsigned seed = 1; seed <= 4; ++seed) {
    wan_link_t l(t0, 148988, 20);
    l.c.set_stream_fps(L.fps);
    noisy_rng_t g {0x9E3779B97F4A7C15ULL * (seed + 1)};
    double over_s = 0.0;
    for (int i = 0; i < 3000; ++i) {
      l.t += 100ms;
      l.c.on_rtt(20, l.t);
      for (int k = 0; k < 7; ++k) {
        l.c.on_owd(10020.0, l.t);
      }
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(20, l.t);
      if (i % 5 != 4) {
        continue;
      }
      const int kb = l.c.applied_kbps();
      const bool over = kb > L.cliff;
      double loss = L.loss_pct * g.poisson(3.0) / 3.0;
      double hitch = L.hitch_per_mbps * kb / 1000.0;
      if (over) {
        loss += 2.0 + 4.0 * (kb - L.cliff) / L.cliff;
        hitch += 4.0;
      }
      over_s = over ? over_s + 0.5 : 0.0;
      const bool outage = over_s >= 1.5;
      const int send = static_cast<int>(kb * 1.2);
      l.c.on_rates(outage ? send / 2 : send, send, l.t, 36, 36);
      l.c.on_wan_loss(loss, 500, l.t);
      l.c.on_wan_hitch(g.poisson(hitch * 0.5), 500, l.t);
      if (outage) {
        over_s = 0.0;
        l.c.on_wan_outage(kb, l.t);
        l.c.on_loss(13, l.t);
      }
      const int before = l.c.applied_kbps();
      const int from = l.c.wan_slow_from_kbps(l.t);
      const auto got = l.c.tick(l.t);
      if (!got.has_value() || std::strcmp(l.c.last_reason(), "ramp-clean") != 0 || *got <= before) {
        continue;
      }
      if (from > 0 && *got >= from) {
        ++reached;
        EXPECT_EQ(*got, from) << "seed " << seed << " step " << before << " -> " << *got << " over " << from;
      }
    }
  }
  EXPECT_GT(reached, 8);  // 這個情況真的有發生（不然上面什麼都沒檢查到）
}

// 12-06 真頭盔（72 張）：開場一刀把碼率降到 8.3 Mbps，之後每秒 0.6～1.9 次（換算後的門檻 0.62 以上、沒換算的 1.25
// 以下）讓回升一直是每秒 0.5%，五分鐘沒回到 20 Mbps。15 Mbps 以下放慢的門檻用沒換算的 1.25；到了 15 Mbps 才用換算後的
TEST_F(VrAbrFastTest, WanCeilScaledHitchThresholdDoesNotSlowTheClimbBelowTheLowRate) {
  wan_link_t l(t0, 12000);
  l.c.set_stream_fps(72);
  const auto feed = [&](double per_s, double secs, bool tick) {
    double carry = 0.0;
    for (int i = 0; i < static_cast<int>(secs * 2); ++i) {
      l.t += 500ms;
      l.c.on_rtt(20, l.t);
      l.c.set_cap_kbps(l.cap);
      l.c.update_remote(20, l.t);
      carry += per_s * 0.5;
      const int n = static_cast<int>(carry);
      carry -= n;
      l.c.on_wan_hitch(n, 500, l.t);
      if (tick) {
        const int send = static_cast<int>(l.c.applied_kbps() * 1.2);
        l.c.on_rates(send, send, l.t, 36, 36);
        l.c.tick(l.t);
      }
    }
  };
  feed(1.0, 10.0, false);  // 72 Hz 換算後的門檻（0.625）到了
  EXPECT_TRUE(l.c.hitch_slow());
  EXPECT_STRNE(l.c.ramp_limit_reason(l.t), "slow-hitch");  // 12 Mbps（保底 10 Mbps 以上）：不放慢
  feed(1.0, 20.0, true);
  EXPECT_GE(l.c.applied_kbps(), 15000);  // 每秒 0.5% 的話 20 秒只到 13.3 Mbps
  EXPECT_TRUE(l.c.hitch_slow());
  EXPECT_STREQ(l.c.ramp_limit_reason(l.t), "slow-hitch");  // 到了 15 Mbps 照換算後的門檻放慢
  const int at = l.c.applied_kbps();
  feed(1.0, 10.0, true);
  EXPECT_LE(l.c.applied_kbps(), static_cast<int>(at * 1.06));

  wan_link_t m(t0, 12000);  // 沒換算的門檻（1.25）到了：15 Mbps 以下也放慢，和 2.0.436 相同
  m.c.set_stream_fps(72);
  double carry = 0.0;
  for (int i = 0; i < 20; ++i) {
    m.t += 500ms;
    m.c.on_rtt(20, m.t);
    m.c.update_remote(20, m.t);
    carry += 0.75;
    const int n = static_cast<int>(carry);
    carry -= n;
    m.c.on_wan_hitch(n, 500, m.t);
  }
  EXPECT_GE(m.c.hitch_rate(), 1.25);
  EXPECT_STREQ(m.c.ramp_limit_reason(m.t), "slow-hitch");
}

// ---------------------------------------------------------------------------------------------------------------------
// §VR-ABR-RESTORE-DEFER（2026-12-06 午）：飽和降碼後 6 秒冷卻裡的「clean again」不可以把這次事件的拉回用掉
namespace {
  /// stream.cpp run_abr_aimd 乾淨視窗那一段的同一套呼叫（on_clean → on_outage_restored → note_restore／defer_restore）。
  /// 回傳控制器給的值（0＝這一輪沒拉）；logs＝defer_restore 要求印 log 的次數
  struct restore_caller_t {
    fast::fast_controller_t &c;
    fast::outage_state_t &st;
    int target;
    int logs = 0;
    int clean(fast::steady::time_point t, int max_kbps = 75000) {
      const int want = fast::on_clean(st, target, max_kbps, t);
      if (want <= target) {
        return 0;
      }
      const int got = c.on_outage_restored(want, t, st.episode_start);
      if (got > target && got < want && c.restore_stepped_this_call()) {
        fast::note_restore(st, got, want);
      } else if (got <= target && c.restore_deferred_this_call() && fast::defer_restore(st)) {
        ++logs;
      } else if (got <= target && c.restore_step_retry_possible()) {
        fast::reopen_restore(st, c.restore_step_retry_at() + 5s);  // §VR-ABR-RESTORE-RETRY：分步後被砍、還可以再試：事件的拉回留著
      }
      if (got > target) {
        target = got;
        return got;
      }
      return 0;
    }
  };
}  // namespace

// 12-06 外地 Arizona：frame-drop 深砍（21.6 → 4.2 Mbps）後 3.9 秒「clean again: not restoring」，之後整個事件不再拉，
// 回到 15 Mbps 花了 37～81 秒。冷卻裡的拒絕現在只是延後：冷卻一過，下一組乾淨視窗就拉（這裡是事件裡有飽和降碼的 ×2 分步）
TEST_F(VrAbrFastTest, RestoreDeferredByTheSaturatedCooldownIsAskedAgainAfterIt) {
  congestion_episode_t f(t0);
  fast::outage_state_t st;
  ASSERT_EQ(fast::on_outage(st, 75000, f.episode), fast::outage_e::started);
  restore_caller_t r {f.c, st, f.c.applied_kbps()};
  ASSERT_EQ(r.target, 10000);
  EXPECT_EQ(r.clean(f.t_sat + 3000ms), 0);
  EXPECT_EQ(r.clean(f.t_sat + 3500ms), 0);  // 兩個乾淨視窗：事件想拉，控制器還在冷卻裡
  EXPECT_TRUE(f.c.restore_deferred_this_call());
  EXPECT_GT(f.c.saturated_cooldown_left_ms(f.t_sat + 3500ms), 2000);
  EXPECT_EQ(st.restored_at, fast::steady::time_point {});  // 沒有算成拉回過
  {
    // 2.0.438 的呼叫端不呼叫 defer_restore：restored_at 留著，這個事件之後永遠不再拉
    fast::outage_state_t old = st;
    old.restored_at = f.t_sat + 3500ms;
    EXPECT_EQ(fast::on_clean(old, 10000, 75000, f.t_sat + 8s), 10000);
    EXPECT_EQ(fast::on_clean(old, 10000, 75000, f.t_sat + 9s), 10000);
  }
  fast::steady::time_point granted {};
  int got = 0;
  for (auto t = f.t_sat + 4000ms; t <= f.t_sat + 10s && got == 0; t += 500ms) {
    got = r.clean(t);
    if (got > 0) {
      granted = t;
    }
  }
  EXPECT_EQ(got, 20000);  // 事件裡有飽和降碼：照舊 ×2 一階
  EXPECT_STREQ(f.c.last_reason(), "outage-restore-step");
  EXPECT_GT(granted, f.t_sat + 6000ms);
  EXPECT_LE(granted, f.t_sat + 7000ms);
  EXPECT_GE(st.deferrals, 2);  // 冷卻裡問了不只一次
  EXPECT_EQ(r.logs, 1);        // log 每個事件只印一次
  // 之後照 §VR-ABR-RESTORE-STEP 一階一階拉到斷訊前的值
  for (auto t = granted + 500ms; t <= granted + 10s; t += 500ms) {
    r.clean(t);
  }
  EXPECT_EQ(r.target, 75000);
  // 冷卻以外的拒絕（沒有東西可拉）不是延後：沿用舊的行為
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(40000);
  EXPECT_EQ(c.on_outage_restored(75000, t0 + 1s), 0);  // 沒有穩定值、沒有塞過車：拉回一半（37.5）不比現在高
  EXPECT_FALSE(c.restore_deferred_this_call());
}

// 外地規則：延後之後的拉回照舊夾在上界的七成，不會一步回到出事的碼率
TEST_F(VrAbrFastTest, WanRestoreAfterTheCooldownStaysUnderTheCeilingNear) {
  wan_link_t l(t0, 19000);
  l.cap = 30000;
  l.run(40.0, [](double) { return 0.0; });
  ASSERT_EQ(l.c.applied_kbps(), 30000);
  ASSERT_EQ(l.c.stable_kbps(), 30000);
  fast::outage_state_t st;
  fast::on_outage(st, 30000, l.t);
  short_frames(l, 5000, 5, 40, 12);
  l.c.tick(l.t);
  ASSERT_STREQ(l.c.last_reason(), "frame-drop+delay");
  ASSERT_LT(l.c.applied_kbps(), 15000);
  ASSERT_EQ(l.c.wan_trouble_kbps(), 30000);
  l.cap = 75000;
  l.run(3.0, [](double) { return 0.0; });
  EXPECT_EQ(l.c.on_outage_restored(30000, l.t, st.episode_start), 0);
  EXPECT_TRUE(l.c.restore_deferred_this_call());
  l.run(3.5, [](double) { return 0.0; });
  const int before = l.c.applied_kbps();
  ASSERT_LT(before, l.c.wan_trouble_near_kbps());
  const int got = l.c.on_outage_restored(30000, l.t, st.episode_start);
  EXPECT_FALSE(l.c.restore_deferred_this_call());
  EXPECT_GT(got, before);
  EXPECT_LE(got, l.c.wan_trouble_near_kbps());  // 21 Mbps
  EXPECT_LE(got, 2 * before);                   // 事件裡有飽和降碼：一次最多翻倍
}

// §VR-ABR-RESTORE-RAMP（2026-12-06 晚，P15 C1：區網 40 Mbps 限速）：延後之後控制器每 0.5 秒回升一次。
// stream.cpp 以前在控制器改碼率的那一輪跳過 on_clean，延後後 75 秒都沒有再問；往上加的那一輪也算乾淨，冷卻一過就拉
TEST_F(VrAbrFastTest, RestoreDeferredWhileTheControllerRampsIsAskedAgain) {
  const auto run = [&](bool ramp_counts) {
    congestion_episode_t f(t0);
    fast::outage_state_t st;
    fast::on_outage(st, 75000, f.episode);
    restore_caller_t r {f.c, st, f.c.applied_kbps()};
    fast::steady::time_point granted {};
    for (auto t = f.t_sat + 500ms; t <= f.t_sat + 75s && granted == fast::steady::time_point {}; t += 500ms) {
      const int before = f.c.applied_kbps();
      const auto got = f.c.tick(t);
      if (got) {
        f.c.set_applied_kbps(*got, t);
      }
      r.target = f.c.applied_kbps();
      const bool changed = got && *got != before;
      const bool clean = ramp_counts ? fast::restore_clean_window(changed, changed && *got > before) : !changed;
      if (clean && r.clean(t) > 0) {
        granted = t;
      }
    }
    return std::pair {granted == fast::steady::time_point {} ? -1.0 : std::chrono::duration<double>(granted - f.t_sat).count(), r.logs};
  };
  const auto [old_s, old_logs] = run(false);
  EXPECT_LT(old_s, 0.0);  // 2.0.442：75 秒內沒有拉回（控制器一直在回升）
  const auto [new_s, new_logs] = run(true);
  EXPECT_GT(new_s, 6.0);  // 6 秒冷卻照舊
  EXPECT_LE(new_s, 7.0);  // 冷卻一過的下一組乾淨視窗就拉
  EXPECT_EQ(new_logs, 1);
}

// §VR-ABR-RESTORE-STABLE（2026-12-06 晚，P15 B1）：拉回值的上限是「斷訊前」的穩定值。事件開始後回升超過 10 秒沒有降碼，
// 穩定值會滾成回升中途的值（B1：stable before outage=41791，斷訊前其實穩在 75 Mbps），每斷一次少一截。用事件開始時的值
TEST_F(VrAbrFastTest, OutageRestoreUsesTheStableValueFromBeforeTheEpisode) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  auto t = t0;
  for (; t <= t0 + 12s; t += 500ms) {
    c.set_applied_kbps(75000, t);
    c.tick(t);
  }
  ASSERT_EQ(c.stable_kbps(), 75000);
  const auto episode = t;
  c.on_loss(12, episode);  // 斷訊：一刀
  if (const auto got = c.tick(episode)) {
    c.set_applied_kbps(*got, episode);
  }
  c.set_applied_kbps(28125, episode);  // 舊 AIMD 再砍半
  for (t = episode + 500ms; t <= episode + 21s; t += 500ms) {
    if (const auto got = c.tick(t)) {
      c.set_applied_kbps(*got, t);
    }
  }
  ASSERT_LT(c.applied_kbps(), 70000);
  EXPECT_LT(c.stable_kbps(), 70000);  // 滾動的穩定值本身照舊（回升中途的值）
  EXPECT_EQ(c.on_outage_restored(75000, t, episode), 75000);
  // 不知道事件開始（舊呼叫端）：照舊用滾動的值
  fast::fast_controller_t d(kConfigured100Mbps);
  d.set_cap_kbps(75000);
  for (auto u = t0; u <= t0 + 12s; u += 500ms) {
    d.set_applied_kbps(40000, u);
    d.tick(u);
  }
  ASSERT_EQ(d.stable_kbps(), 40000);
  d.set_applied_kbps(20000, t0 + 12s);
  EXPECT_EQ(d.on_outage_restored(75000, t0 + 13s), 40000);
}

// 拉回後 5 秒內又降碼＝穩定值作廢。凍結的值也一起作廢，不會因為事件開始時有值就再拉一次
TEST_F(VrAbrFastTest, FrozenStableValueIsVoidedWhenTheRestoreFails) {
  fast::fast_controller_t c(kConfigured100Mbps);
  c.set_cap_kbps(75000);
  c.on_rtt(1, t0);
  auto t = t0;
  for (; t <= t0 + 12s; t += 500ms) {
    c.set_applied_kbps(75000, t);
    c.tick(t);
  }
  const auto episode = t;
  c.on_loss(12, episode);
  c.tick(episode);
  c.set_applied_kbps(20000, episode);
  ASSERT_EQ(c.on_outage_restored(75000, episode + 2s, episode), 75000);
  c.on_loss(12, episode + 4s);  // 拉回後 2 秒又斷
  c.tick(episode + 4s);
  EXPECT_EQ(c.stable_kbps(), 0);
  c.set_applied_kbps(20000, episode + 5s);
  EXPECT_LT(c.on_outage_restored(75000, episode + 8s, episode), 75000);  // 沒有穩定值：最多拉回一半（和以前一樣）
}

// ---------------------------------------------------------------------------------------------------------------------
// §VR-ABR-WAN-CEIL2（2026-12-06 午）：上界本身以上維持最慢；體感刀也記進上界；往下修不低於撐住過的碼率
// 12-06 外地 Arizona：上界記成 17.2 Mbps 後，slow-hitch 的每秒 0.5% 與加倍到 2% 的試探讓碼率不到 3 分鐘到 26.4 Mbps 又出事
TEST_F(VrAbrFastTest, WanCeil2AboveTheCeilingTheClimbStaysSlowestUntilALongQuiet) {
  wan_link_t l(t0, 19000);
  l.cap = 20000;
  l.run(20.0, [](double) { return 0.0; });
  ASSERT_EQ(l.c.applied_kbps(), 20000);
  l.c.on_wan_outage(20000, l.t);
  ASSERT_EQ(l.c.wan_trouble_kbps(), 20000);
  const auto at = l.t;
  EXPECT_NEAR(l.c.wan_trouble_over_pct(at + 30s), 0.1, 1e-9);
  EXPECT_NEAR(l.c.wan_trouble_over_pct(at + 299s), 0.1, 1e-9);  // 不隨時間加倍
  EXPECT_NEAR(l.c.wan_trouble_over_pct(at + 300s), 0.5, 1e-9);  // 撐過 300 秒：從每秒 0.5% 起
  EXPECT_NEAR(l.c.wan_trouble_over_pct(at + 360s), 1.0, 1e-9);
  EXPECT_NEAR(l.c.wan_trouble_over_pct(at + 900s), 2.0, 1e-9);
  EXPECT_NEAR(l.c.wan_trouble_probe_pct(at + 120s), 1.0, 1e-9);  // 上界以下那一段的試探不變
  l.cap = 75000;
  l.run(120.0, [](double) { return 0.0; });
  EXPECT_STREQ(l.c.ramp_limit_reason(l.t), "slow-over");
  EXPECT_GT(l.c.applied_kbps(), 20000);                          // 仍在往上試
  EXPECT_LE(l.c.applied_kbps(), static_cast<int>(20000 * 1.14));  // 每秒 0.1%：兩分鐘約 1.13 倍（2.0.438 會到 1.5 倍以上）
  l.run(240.0, [](double) { return 0.0; });                      // 一共 360 秒沒出事：恢復加倍的試探
  EXPECT_GT(l.c.applied_kbps(), static_cast<int>(20000 * 1.6));
  // 同一個安靜期裡又出事：重新計時，回到最慢
  const int high = l.c.applied_kbps();
  l.c.on_wan_outage(high, l.t);
  EXPECT_NEAR(l.c.wan_trouble_over_pct(l.t + 10s), 0.1, 1e-9);
}

// 上界在 15 Mbps 以下時不管（那裡畫質差，容量回來要早點發現）；區網規則下沒有作用
TEST_F(VrAbrFastTest, WanCeil2DoesNothingBelowTheLowRateOrUnderLanRules) {
  wan_link_t l(t0, 19000);
  l.cap = 12000;
  l.run(20.0, [](double) { return 0.0; });
  l.c.on_wan_outage(12000, l.t);
  ASSERT_EQ(l.c.wan_trouble_kbps(), 12000);
  l.cap = 75000;
  l.run(1.0, [](double) { return 0.0; });
  EXPECT_STRNE(l.c.ramp_limit_reason(l.t), "slow-over");
  l.run(60.0, [](double) { return 0.0; });
  EXPECT_GT(l.c.applied_kbps(), 15000);
  fast::fast_controller_t c(150000);
  c.set_cap_kbps(75000);
  c.set_applied_kbps(75000);
  c.on_rtt(1, t0);
  c.update_remote(1, t0);
  c.tick(t0);
  c.on_wan_outage(30000, t0);
  EXPECT_EQ(c.wan_trouble_kbps(), 0);
  EXPECT_EQ(c.wan_held(t0 + 100s), 0);
  EXPECT_EQ(c.wan_feel_troubles(), 0);
}

// 上界往下修不低於最近撐住 60 秒以上的碼率：24 Mbps 撐了一分多鐘，之後在 18 Mbps 有排隊證據的一刀，上界留在 24
TEST_F(VrAbrFastTest, WanCeil2LoweringTheCeilingStopsAtWhatHeldForAMinute) {
  wan_link_t l(t0, 19000);
  l.cap = 24000;
  l.run(90.0, [](double) { return 0.0; });
  ASSERT_EQ(l.c.applied_kbps(), 24000);
  EXPECT_EQ(l.c.wan_held(l.t), 24000);
  l.c.on_wan_outage(30000, l.t);  // 沒有排隊證據：只往上記
  ASSERT_EQ(l.c.wan_trouble_kbps(), 30000);
  l.c.set_applied_kbps(18000, l.t);
  l.cap = 18000;
  l.run(6.0, [](double) { return 0.0; });
  l.cap = 75000;
  l.run(0.8, [](double s) { return 100.0 * s; }, 0.8);
  ASSERT_STREQ(l.c.last_reason(), "owd-queue");
  EXPECT_EQ(l.c.wan_trouble_kbps(), 24000);  // 2.0.438：18000
  // 5 分鐘沒再撐住過就不算「最近」：照舊記成出事的碼率
  wan_link_t m(t0, 19000);
  m.cap = 24000;
  m.run(90.0, [](double) { return 0.0; });
  m.c.on_wan_outage(30000, m.t);
  m.c.set_applied_kbps(18000, m.t);
  m.cap = 18000;
  m.run(310.0, [](double) { return 0.0; });
  ASSERT_EQ(m.c.wan_held(m.t), 18000);  // 期間撐住的是 18 Mbps
  m.cap = 75000;
  m.run(0.8, [](double s) { return 100.0 * s; }, 0.8);
  ASSERT_STREQ(m.c.last_reason(), "owd-queue");
  EXPECT_EQ(m.c.wan_trouble_kbps(), 18000);
}

// 為體感降的刀：同一個碼率帶（0.8～1.25 倍）、中間爬回去過的第二次有效的刀記進上界（只往下記）；
// 開場衝過頭連刀往下找不算（12-05 乾淨線路 m1：38.7 → 31.0 → 24.8，算進去上界就是 24.8）
TEST_F(VrAbrFastTest, WanCeil2RepeatedFeelCutsInOneBandSetTheCeilingButAStartupCascadeDoesNot) {
  // 缺包跟碼率有關：20 Mbps 0.5%、30 Mbps 0.9%（同 WanFeelSettlesWhereLossIsAboutOnePercent）
  wan_link_t l(t0, 19000);
  const auto loss = [](int kbps) { return 0.5 + std::max(0, kbps - 20000) * 0.4 / 10000.0; };
  feel_run(l, 600.0, loss, feel_rtt_flat);
  EXPECT_GE(l.c.feel_cuts(), 2);
  EXPECT_GE(l.c.wan_feel_troubles(), 1);
  EXPECT_GT(l.c.wan_trouble_kbps(), 20000);
  EXPECT_LT(l.c.wan_trouble_kbps(), 40000);
  // 記了之後上界以上每秒最多 0.1%
  const int ceil = l.c.wan_trouble_kbps();
  int highest = 0;
  for (int i = 0; i < 240; ++i) {
    feel_run(l, 0.5, loss, feel_rtt_flat);
    highest = std::max(highest, l.c.applied_kbps());
  }
  EXPECT_LE(highest, static_cast<int>(std::max(ceil, l.c.wan_trouble_kbps()) * 1.13));

  // 開場：探頂衝過頭，缺包很重，連續幾刀往下找到不缺的碼率，中間沒有爬回去
  wan_link_t s(t0, 19000);
  const auto steep = [](int kbps) { return kbps > 20000 ? 0.3 + (kbps - 20000) / 10000.0 * 2.0 : 0.3; };
  feel_run(s, 90.0, steep, feel_rtt_flat);
  EXPECT_GE(s.c.feel_cuts(), 2);
  EXPECT_EQ(s.c.wan_feel_troubles(), 0);
}

// §VR-ABR-RESTORE-RETRY（2026-12-06 夜，2.0.443 實機 C1：區網 40 Mbps 限速 12 秒）：限速比 6 秒冷卻長，延後的拉回落在塞車裡，
// ×2 那一階馬上被砍，之後整個事件不再拉，只靠 ramp-clean 每 10 秒約 1 Mbps（解除後 2 分 20 秒只有 27 Mbps）。
// 區網規則下，分步後被砍只封住到「之後 15 秒沒有任何降碼」，再試一次（照舊 ×2 分步、夾在事件開始時的穩定值）；再被砍就封死
namespace {
  /// C1 形狀：塞車事件 → 冷卻 → 分步拉回 → 限速還在（cap_kbps 以上每一輪都降）→ 限速在 limit_s 秒解除。
  /// 回傳最後的碼率；granted_after_cut＝最後一次降碼之後第一次拉回的時刻（{}＝沒有）
  struct c1_run_t {
    int final_kbps = 0;
    int cuts_after_step = 0;
    fast::steady::time_point last_cut {};
    fast::steady::time_point first_grant_after_cut {};
    int retries_logged = 0;
  };
  /// far_after_s >= 0：那個時刻（被砍之後）起對方變成外地、往返時間 60 ms
  c1_run_t run_c1(fast::steady::time_point t0, double limit_s, int limit_kbps, double far_after_s = -1.0, double secs = 40.0) {
    congestion_episode_t f(t0);
    fast::outage_state_t st;
    fast::on_outage(st, 75000, f.episode);
    restore_caller_t r {f.c, st, f.c.applied_kbps()};
    c1_run_t out;
    bool stepped = false;
    const auto end = f.t_sat + std::chrono::milliseconds(static_cast<int>(secs * 1000));
    const auto lift = f.t_sat + std::chrono::milliseconds(static_cast<int>(limit_s * 1000));
    for (auto t = f.t_sat + 500ms; t <= end; t += 500ms) {
      if (far_after_s >= 0.0 && t >= f.t_sat + std::chrono::milliseconds(static_cast<int>(far_after_s * 1000))) {
        f.c.set_far_peer(true);
        f.c.on_rtt(60, t);
        f.c.update_remote(60, t);
      }
      const bool limited = t < lift;
      bool congested = false;
      if (limited && f.c.applied_kbps() > limit_kbps) {
        f.c.on_loss(12, t);  // 送不動：排隊／丟包（實機是 owd-trend）
        congested = true;
      }
      const int before = f.c.applied_kbps();
      const auto got = f.c.tick(t);
      if (got) {
        f.c.set_applied_kbps(*got, t);
      }
      const bool changed = got && *got != before;
      if (changed && *got < before && stepped) {
        ++out.cuts_after_step;
        out.last_cut = t;
        out.first_grant_after_cut = {};
      }
      r.target = f.c.applied_kbps();
      if (!congested && fast::restore_clean_window(changed, changed && *got > before)) {
        const int was = r.target;
        if (r.clean(t) > was) {
          stepped = true;
          if (f.c.restore_step_retried_this_call()) {
            ++out.retries_logged;
          }
          if (out.last_cut != fast::steady::time_point {} && out.first_grant_after_cut == fast::steady::time_point {}) {
            out.first_grant_after_cut = t;
          }
        }
      }
    }
    out.final_kbps = f.c.applied_kbps();
    return out;
  }
}  // namespace

TEST_F(VrAbrFastTest, RestoreStepCutDuringALongLimitIsRetriedAfterQuietLan) {
  const auto r = run_c1(t0, 12.0, 15000);
  ASSERT_GE(r.cuts_after_step, 1);  // 限速裡的那一階被砍（C1 的 22856 → 19427）
  EXPECT_EQ(r.final_kbps, 75000);  // 2.0.443：停在 ramp-clean 的二十幾 Mbps
  ASSERT_NE(r.first_grant_after_cut, fast::steady::time_point {});
  // 被砍之後要安靜 15 秒才再試（控制器從排下那一刀起算，最多早半輪）
  EXPECT_GE(r.first_grant_after_cut - r.last_cut, 14500ms);
  EXPECT_LE(r.first_grant_after_cut - r.last_cut, 17s);
  EXPECT_EQ(r.retries_logged, 1);
}

// 再試的那一階也被砍（限速比再試的時刻還長）：同一個事件不再試第二次
TEST_F(VrAbrFastTest, RestoreStepRetryIsOncePerEpisode) {
  const auto r = run_c1(t0, 60.0, 15000, -1.0, 60.0);
  EXPECT_EQ(r.retries_logged, 1);
  EXPECT_LT(r.final_kbps, 40000);
  EXPECT_GE(r.cuts_after_step, 2);
}

// 外地規則：分步後被砍照舊封死（上界、slow-over 那一套不放鬆）
TEST_F(VrAbrFastTest, RestoreStepRetryDoesNotApplyOnRemoteRules) {
  const auto r = run_c1(t0, 12.0, 15000, 9.0);  // 分步（約 6.5 秒）被砍之後才判成外地
  ASSERT_GE(r.cuts_after_step, 1);
  EXPECT_EQ(r.retries_logged, 0);
  EXPECT_EQ(r.first_grant_after_cut, fast::steady::time_point {});  // 被砍之後不再有斷訊拉回
}

// ---- §VR-ABR-LAN-LOSS（2026-12-07，12-06 晚一卡一眼桌球：家用 Wi-Fi 單一連線，75 Mbps 被丟包刀一路壓到 14～17 Mbps）----
namespace {
  /// 區網家用 Wi-Fi：往返 3 ms、延遲平穩；每 500 ms 一筆收送速率（收到 recv_pct%）；period > 0 時每 period 一陣成串丟包
  /// （on_loss(13)，那一筆收到 93%：比送出少 5% 以上、不到 shortfall 的 15%）
  struct lan_wifi_t {
    fast::fast_controller_t c;
    fast::steady::time_point t0;
    fast::steady::time_point t;
    int applied;

    lan_wifi_t(fast::steady::time_point start, int configured, int cap, int start_kbps):
        c(configured),
        t0(start),
        t(start),
        applied(start_kbps) {
      c.set_cap_kbps(cap);
      c.set_applied_kbps(start_kbps);
    }

    void run(std::chrono::milliseconds dur, std::chrono::milliseconds period, int *lowest = nullptr, int recv_pct = 97) {
      const auto end = t + dur;
      auto next_burst = period.count() > 0 ? t + period : end + std::chrono::hours(1);
      for (; t < end; t += 100ms) {
        c.on_rtt(3, t);
        const bool burst = t >= next_burst;
        if (((t - t0) / 100ms) % 5 == 0 || burst) {
          c.on_rates(applied * (burst ? 93 : recv_pct) / 100, applied, t);
        }
        if (burst) {
          c.on_loss(13, t);
          next_burst += period;
        }
        if (auto r = c.tick(t)) {
          applied = *r;
          c.set_applied_kbps(applied);
        }
        if (lowest) {
          *lowest = std::min(*lowest, applied);
        }
      }
    }
  };
}  // namespace

// 開場 12 秒收到 97%＝確認過 75 Mbps；之後每 1.5 秒一陣成串丟包（延遲平穩）：丟包刀最低只到 37.5 Mbps，
// 到了之後不再降（記在 skip）；防振盪上限也不壓到它以下（沒顧到時停在 32194）。沒有確認過碼率的情形見 LanLossFloorWithoutAProvenRateIsTenMbps
TEST_F(VrAbrFastTest, LanLossOnlyCutsStopAtHalfTheProvenRate) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_FALSE(l.c.remote());
  ASSERT_EQ(l.applied, 75000);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  EXPECT_EQ(l.c.lan_loss_floor_kbps(l.t), 37500);
  int lowest = l.applied;
  l.run(60000ms, 1500ms, &lowest);
  EXPECT_GE(l.c.cuts(), 1);
  EXPECT_GE(lowest, 37500);
  EXPECT_GE(l.applied, 37500);
  EXPECT_GT(l.c.lan_loss_floor_skips(), 5);
  EXPECT_EQ(l.c.lan_floor_drops(), 0);
}

// 還沒有確認過的碼率（開場就一直丟、收到不到九成）：保底是 10 Mbps（同外地）。以前一路降到 2 Mbps
// （12-07 開發機注入每 0.7 秒斷 60 ms：40 秒內 75 → 2 Mbps）
TEST_F(VrAbrFastTest, LanLossFloorWithoutAProvenRateIsTenMbps) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  int lowest = l.applied;
  l.run(60000ms, 1500ms, &lowest, 88);  // 收到 88%：不到九成（不算確認過）、送收落差也不到 shortfall 的 1.15 倍
  EXPECT_LE(l.c.lan_proven_kbps(l.t), 10000);  // 停在保底之後，成串丟包那一筆（93%）剛好落在 10 秒尾端時會確認到 10 Mbps
  EXPECT_EQ(l.c.lan_loss_floor_kbps(l.t), 10000);
  EXPECT_GE(lowest, 10000);
  EXPECT_LE(lowest, 15000);
  EXPECT_GT(l.c.lan_loss_floor_skips(), 0);
}

// 送收落差（rate-shortfall，延遲平穩）：照舊可以降到確認過的碼率的一半以下（它是容量訊號），但不低於 10 Mbps
// （12-07 注入每 0.7 秒斷 60 ms：丟包刀停在 10 Mbps 之後，rate-shortfall 每 30 秒一刀把它帶到 2～3 Mbps）
TEST_F(VrAbrFastTest, LanShortfallWithoutDelayStopsAtTenMbps) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_loss_floor_kbps(l.t), 37500);
  int lowest = l.applied;
  l.run(120000ms, 0ms, &lowest, 80);  // 每一筆都只收到 80%（送出是收到的 1.25 倍）
  EXPECT_LT(lowest, 37500);
  EXPECT_GE(lowest, 10000);
  EXPECT_GT(l.c.lan_loss_floor_skips(), 0);
}

// 確認過的碼率 5 分鐘沒再確認就作廢（保底回到 10 Mbps）
TEST_F(VrAbrFastTest, LanProvenRateExpires) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  EXPECT_EQ(l.c.lan_proven_kbps(l.t + 299s), 75000);
  EXPECT_EQ(l.c.lan_proven_kbps(l.t + 301s), 0);
  EXPECT_EQ(l.c.lan_loss_floor_kbps(l.t + 301s), 10000);
}

// 換網路（頭盔切 Wi-Fi）：確認過的碼率是舊網路的，作廢
TEST_F(VrAbrFastTest, LanProvenRateIsDroppedOnNetworkSwitch) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  l.c.begin_net_switch(3000, l.t);
  EXPECT_EQ(l.c.lan_proven_kbps(l.t), 0);
}

// 外地規則下沒有區網保底（外地有自己的 §VR-ABR-WAN-LOSS）
TEST_F(VrAbrFastTest, LanLossFloorIsInertUnderWanRules) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  for (int i = 0; i < 100; ++i) {
    l.c.update_remote(40, l.t + i * 100ms);
  }
  ASSERT_TRUE(l.c.remote());
  EXPECT_EQ(l.c.lan_proven_kbps(l.t + 10s), 0);
  EXPECT_EQ(l.c.lan_loss_floor_kbps(l.t + 10s), 0);
}

// 在保底以下（含）又因為延遲趨勢降碼＝保底本身送不動：確認過的碼率改成那一刀降前的碼率（保底減半）
TEST_F(VrAbrFastTest, LanDelayCutAtTheFloorLowersTheFloor) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  int lowest = l.applied;
  l.run(60000ms, 1500ms, &lowest);
  ASSERT_LE(l.applied, 40000);
  const int at_floor = l.applied;
  ASSERT_EQ(l.c.lan_floor_drops(), 0);
  // 延遲趨勢過載（往返時間 3 ms 一路升上去）
  bool delay_cut = false;
  for (int i = 1; i <= 60 && !delay_cut; ++i) {
    l.t += 100ms;
    l.c.on_rtt(3 + i * 5, l.t);
    if (auto r = l.c.tick(l.t)) {
      delay_cut = std::strstr(l.c.last_reason(), "delay") != nullptr;
      l.applied = *r;
      l.c.set_applied_kbps(l.applied);
    }
  }
  ASSERT_TRUE(delay_cut) << l.c.last_reason();
  EXPECT_EQ(l.c.lan_floor_drops(), 1);
  EXPECT_LE(l.c.lan_loss_floor_kbps(l.t), at_floor / 2 + 1);
}

// ---- §VR-ABR-UNDERUSE-1214（12-14 真頭盔無人場次：確認過 70.6 Mbps，塞車點卻被記成 38.8，之後 2 分鐘只從 33 爬到 40）----
namespace {
  /// 延遲過載一陣（往返時間 3 ms 一路升上去），直到出現一刀延遲類的降碼；回傳有沒有砍到
  bool lan_delay_cut(lan_wifi_t &l) {
    for (int i = 1; i <= 80; ++i) {
      l.t += 100ms;
      l.c.on_rtt(3 + i * 5, l.t);
      if (auto r = l.c.tick(l.t)) {
        l.applied = *r;
        l.c.set_applied_kbps(l.applied);
        if (std::strstr(l.c.last_reason(), "delay") != nullptr) {
          return true;
        }
      }
    }
    return false;
  }

  /// 延遲回到平穩後，跑到碼率到 want 為止（最多 limit）；回傳花了多久（ms），沒到回 -1
  long long lan_time_to(lan_wifi_t &l, int want, std::chrono::milliseconds limit) {
    const auto start = l.t;
    for (; l.t - start < limit; l.t += 100ms) {
      l.c.on_rtt(3, l.t);
      if (((l.t - l.t0) / 100ms) % 5 == 0) {
        l.c.on_rates(l.applied * 97 / 100, l.applied, l.t);
      }
      if (auto r = l.c.tick(l.t)) {
        l.applied = *r;
        l.c.set_applied_kbps(l.applied);
      }
      if (l.applied >= want) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(l.t - start).count();
      }
    }
    return -1;
  }
}  // namespace

// 重建 rb4_d（12:22:25 確認過 70.6 Mbps → 上限把它壓到 38.8 → owd-trend 把塞車點記成 38.8）：塞車點八成以上本來每秒 0.5%，
// 現在確認過的碼率以下用乘法速度爬回去，延遲平穩後 15 秒內就回到確認值（以前要 2 分鐘以上）
TEST_F(VrAbrFastTest, UnderuseClimbsBackToTheProvenRateFastAfterAWifiStall) {
  lan_wifi_t l(t0, 150000, 70000, 70000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 70000);
  // 外部上限（LINKCAP／無線電預算）把它壓到 38834，接著 Wi-Fi 停頓觸發延遲刀（塞車點記成 38834）
  l.c.set_cap_kbps(38834);
  l.run(1000ms, 0ms);
  ASSERT_LE(l.applied, 38834);
  ASSERT_TRUE(lan_delay_cut(l)) << l.c.last_reason();
  l.c.set_cap_kbps(75000);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 70000);  // 保底以上的延遲刀不動確認值
  const long long ms = lan_time_to(l, 69000, 120s);
  ASSERT_GE(ms, 0);
  EXPECT_LE(ms, 15000);
  EXPECT_GT(l.c.lan_proven_ramps(), 0);
  EXPECT_EQ(l.c.lan_proven_ramp_fails(), 0);
  // 到了確認值以後照舊慢爬（不再是 ramp-proven）
  const int ramps_at_proven = l.c.lan_proven_ramps();
  const int at = l.applied;
  l.run(10000ms, 0ms);
  EXPECT_EQ(l.c.lan_proven_ramps(), ramps_at_proven);
  EXPECT_LE(l.applied, at * 106 / 100);
}

// 反例：容量真的掉到 50 Mbps（超過就排隊、往返時間一路升）。確認值 75 Mbps 只拿來快爬一次：快爬撞上延遲刀後確認值
// 往下修成那一刀降前的碼率，之後不再一路衝回 75（11-04 那種鋸齒）
TEST_F(VrAbrFastTest, UnderuseFastClimbStopsAfterOneFailureWhenCapacityReallyDropped) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  // 外部上限壓到 40 Mbps、這時一陣延遲刀（塞車點記在 40 Mbps）；上限放開時線路容量已經只剩 50 Mbps
  l.c.set_cap_kbps(40000);
  l.run(1000ms, 0ms);
  ASSERT_TRUE(lan_delay_cut(l));
  l.c.set_cap_kbps(75000);
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 75000);
  int delay_cuts = 1, rtt = 3, highest_late = 0;
  const auto start = l.t;
  for (; l.t - start < 180s; l.t += 100ms) {
    rtt = l.applied > 50000 ? std::min(rtt + 4, 300) : std::max(3, rtt - 20);
    l.c.on_rtt(rtt, l.t);
    if (((l.t - l.t0) / 100ms) % 5 == 0) {
      l.c.on_rates(std::min(l.applied, 50000) * 97 / 100, l.applied, l.t);
    }
    if (auto r = l.c.tick(l.t)) {
      if (*r < l.applied && std::strstr(l.c.last_reason(), "delay") != nullptr) {
        ++delay_cuts;
      }
      l.applied = *r;
      l.c.set_applied_kbps(l.applied);
    }
    if (l.t - start >= 60s) {
      highest_late = std::max(highest_late, l.applied);
    }
  }
  EXPECT_LE(l.c.lan_proven_ramp_fails(), 2);
  EXPECT_LE(l.c.lan_ramp_proven_kbps(l.t), 60000);
  EXPECT_LE(highest_late, 62000);  // 一分鐘後不再衝到 75
  // 舊規則這 3 分鐘 3 刀（但碼率卡在 40 Mbps 爬很久）；新規則多一次往上探＋探過頭的連刀，塞車點記在 54 附近，之後鋸齒稍密：7 刀
  EXPECT_LE(delay_cuts, 8);
}

// 載入畫面（送出遠小於碼率）撐了 12 秒：丟包刀的半值保底照舊確認，但不拿來當快爬目標（b3 開場 send=1616 就確認成 70.6 Mbps）
TEST_F(VrAbrFastTest, UnderuseLoadingScreenDoesNotProveARampTarget) {
  lan_wifi_t l(t0, 150000, 70000, 70000);
  for (; l.t - l.t0 < 12s; l.t += 100ms) {
    l.c.on_rtt(3, l.t);
    if (((l.t - l.t0) / 100ms) % 5 == 0) {
      l.c.on_rates(1500 * 97 / 100, 1500, l.t);
    }
    if (auto r = l.c.tick(l.t)) {
      l.applied = *r;
      l.c.set_applied_kbps(l.applied);
    }
  }
  ASSERT_EQ(l.c.lan_proven_kbps(l.t), 70000);
  EXPECT_EQ(l.c.lan_ramp_proven_kbps(l.t), 0);
  l.c.set_cap_kbps(38834);
  l.run(1000ms, 0ms);
  ASSERT_TRUE(lan_delay_cut(l));
  EXPECT_EQ(l.c.lan_ramp_proven_kbps(l.t), 0);
  l.c.set_cap_kbps(75000);
  lan_time_to(l, 69000, 20s);
  EXPECT_EQ(l.c.lan_proven_ramps(), 0);
}

// 舊情境：容量 40 Mbps、確認值一路跟著長到塞車點附近（兩者差不到一成）。沒有 1.25 倍門檻時快爬讓鋸齒變密（3 分鐘延遲刀 8 → 15），
// 有門檻時不快爬
TEST_F(VrAbrFastTest, UnderuseNoFastClimbWhenTheProvenRateIsAtTheCongestionPoint) {
  lan_wifi_t l(t0, 150000, 75000, 75000);
  l.run(12000ms, 0ms);
  ASSERT_TRUE(lan_delay_cut(l));
  int delay_cuts = 1, rtt = 3;
  const auto start = l.t;
  for (; l.t - start < 180s; l.t += 100ms) {
    rtt = l.applied > 40000 ? std::min(rtt + 4, 300) : std::max(3, rtt - 20);
    l.c.on_rtt(rtt, l.t);
    if (((l.t - l.t0) / 100ms) % 5 == 0) {
      l.c.on_rates(std::min(l.applied, 40000) * 97 / 100, l.applied, l.t);
    }
    if (auto r = l.c.tick(l.t)) {
      if (*r < l.applied && std::strstr(l.c.last_reason(), "delay") != nullptr) {
        ++delay_cuts;
      }
      l.applied = *r;
      l.c.set_applied_kbps(l.applied);
    }
  }
  EXPECT_EQ(l.c.lan_proven_ramps(), 0);
  EXPECT_LE(delay_cuts, 8);  // 舊規則同一情境 8 刀
}

// 外地規則不受影響（外地有自己的探頂與上界）
TEST_F(VrAbrFastTest, UnderuseIsInertUnderWanRules) {
  lan_wifi_t l(t0, 150000, 75000, 70000);
  l.run(12000ms, 0ms);
  for (int i = 0; i < 100; ++i) {
    l.c.update_remote(40, l.t + i * 100ms);
  }
  ASSERT_TRUE(l.c.remote());
  EXPECT_EQ(l.c.lan_proven_kbps(l.t + 10s), 0);
  EXPECT_EQ(l.c.lan_proven_ramps(), 0);
}

// ---- §VR-ABR-WAN-CLIMB（12-16 頭盔經 VPN 直連的桌球：每秒約 12 張要等補包、全部補得回來，碼率最後 90 秒固定在 10 Mbps）----
namespace {
  /// 一條外地線路：往返 25～45 ms、沒有排隊時單向延遲持平；cap(秒)＝影像碼率的容量，超過就排隊（最深 120 ms，再多就丟、變成
  /// 救不回的幀）；hitch(碼率)＝每秒幾張要等補包（全部補得回來），每張缺 pieces(碼率) 片（補包量＝佔影像封包的比例，碼率越低越高）。
  /// seed＝0 時次數固定不抖，其餘是卜瓦松（亂數同 noisy_rng_t）。
  /// 每 100 ms 一筆往返時間與單向延遲、每 500 ms 一次收送速率、缺包、補包量、次數與 tick，同 stream.cpp 的節奏
  struct climb_line_t {
    fast::fast_controller_t c {150000};
    fast::steady::time_point t0;
    fast::steady::time_point t;
    std::function<double(double)> cap;
    std::function<double(int)> hitch;
    std::function<double(int)> pieces = [](int) { return 2.0; };
    unsigned seed;
    noisy_rng_t g;
    int session_cap = 75000;
    double loss_pct = 0.3;
    double queue_ms = 0.0;
    double carry = 0.0;
    double sent = 0.0;
    double recv = 0.0;
    double dropped = 0.0;
    int lost = 0;                   ///< 救不回的幀
    double spike_s = 0.0;           ///< 佇列超過 20 ms 的時間
    std::vector<int> curve;         ///< 每 5 秒的碼率
    struct step_t {
      double at;
      int from;
      int to;
    };
    std::vector<step_t> steps;      ///< 往上試的每一步
    struct end_t {
      double at;
      fast::fast_controller_t::climb_event_t e;
    };
    std::vector<end_t> ends;        ///< 每一步的結果

    climb_line_t(fast::steady::time_point start, unsigned seed_, std::function<double(double)> cap_, std::function<double(int)> hitch_, int start_kbps = 10000):
        t0(start),
        t(start),
        cap(std::move(cap_)),
        hitch(std::move(hitch_)),
        seed(seed_),
        g {0x9E3779B97F4A7C15ULL * (seed_ + 1)} {
      c.set_far_peer(true);
      c.set_applied_kbps(start_kbps);
      c.set_cap_kbps(session_cap);
      c.on_rtt(25, t);
      c.update_remote(25, t);
      c.tick(t);
      c.set_stream_fps(144);
    }

    double now_s() const { return std::chrono::duration<double>(t - t0).count(); }

    void run(double secs) {
      for (int i = 0; i < static_cast<int>(secs * 10); ++i) {
        t += 100ms;
        const double room = cap(now_s());
        const double kbps = c.applied_kbps();
        double backlog = queue_ms * room / 1000.0 + kbps * 0.1;
        const double out = std::min(backlog, room * 0.1);
        backlog -= out;
        const double drop = std::max(0.0, backlog - 120.0 * room / 1000.0);
        queue_ms = (backlog - drop) / room * 1000.0;
        sent += kbps * 0.1;
        recv += out;
        dropped += drop;
        spike_s += queue_ms > 20.0 ? 0.1 : 0.0;
        const int n = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(t - t0).count() / 100);
        c.on_rtt(25 + (n * 7) % 21 + static_cast<int>(queue_ms), t);  // 25～45 ms，跟碼率無關
        for (int k = 0; k < 3; ++k) {
          c.on_owd(10020.0 + queue_ms, t);
        }
        c.set_cap_kbps(session_cap);
        c.update_remote(25, t);
        if (n % 5 == 0) {
          c.on_rates(static_cast<int>(recv * 2 * 1.2), static_cast<int>(sent * 2 * 1.2), t, 72, 72);
          c.on_wan_loss(loss_pct, 500, t);
          const double mean = hitch(c.applied_kbps()) * 0.5;
          int frames = seed > 0 ? g.poisson(mean) : static_cast<int>(carry += mean);
          carry -= seed > 0 ? 0.0 : frames;
          const double packets = kbps * 125.0 / 1392.0 * 0.5;  // 這 500 ms 的影像封包；太少時 stream.cpp 留到下一輪
          c.on_repair_load(packets >= 200.0 ? 100.0 * frames * pieces(c.applied_kbps()) / packets : -1.0, t);
          c.on_wan_hitch(frames, 500, t);
          if (dropped > 0.0) {
            const int f = std::max(1, static_cast<int>(72.0 * dropped / sent));
            lost += f;
            if (f > 2) {
              c.on_wan_outage(c.applied_kbps(), t);
            }
            c.on_loss(f, t);
          }
          sent = recv = dropped = 0.0;
        }
        if (n % 5 == 0 || c.remote_cut_pending()) {
          const int before = c.applied_kbps();
          if (const auto got = c.tick(t)) {
            c.set_applied_kbps(*got, t);
            if (std::strcmp(c.last_reason(), "hitch-try") == 0 && *got > before) {
              steps.push_back({now_s(), before, *got});
            }
          }
          if (const auto e = c.take_climb_event()) {
            ends.push_back({now_s(), *e});
          }
        }
        if (n % 50 == 0) {
          curve.push_back(c.applied_kbps());
        }
      }
    }

    /// 停在保底（10 Mbps）被次數擋著：先把上限壓在那裡 10 秒，次數的統計滿了再放開。那一場最後 90 秒的樣子
    void settle_at_floor() {
      session_cap = fast::k_wan_loss_floor_kbps;
      run(10.0);
      session_cap = 75000;
      c.set_cap_kbps(session_cap);
    }

    /// 從現在起多久到 kbps（秒；到不了回 −1）
    double time_to(int kbps, double limit) {
      const double from = now_s();
      while (now_s() - from < limit) {
        run(0.5);
        if (c.applied_kbps() >= kbps) {
          return now_s() - from;
        }
      }
      return -1.0;
    }

    /// 曲線（Mbps，every 秒一點），給測試報告看
    std::string curve_text(int every) const {
      std::string s;
      for (std::size_t i = static_cast<std::size_t>(every / 5 - 1); i < curve.size(); i += static_cast<std::size_t>(every / 5)) {
        const std::string v = std::to_string((curve[i] + 50) / 100);
        s += (s.empty() ? "" : " ") + v.substr(0, v.size() - 1) + "." + v.back();
      }
      return s;
    }
  };
  const auto k_hitch_1216 = [](int) { return 12.0; };
  const auto k_room = [](double kbps) { return [kbps](double) { return kbps; }; };
}  // namespace

// 證據：次數跟碼率無關＝負、成正比＝正；只有一個碼率時看不出來。線路每秒有幾次不影響方向，只影響把握多大
TEST(HitchEvidence, ScoreTellsFlatFromProportional) {
  for (const double per_s : {3.0, 12.0}) {
    fast::hitch_evidence_t one, flat, prop;
    one.add(static_cast<int>(per_s * 20), 20.0, 1.0);
    EXPECT_DOUBLE_EQ(one.score(), 0.0);
    flat = prop = one;
    flat.add(static_cast<int>(per_s * 8), 8.0, 1.2);
    prop.add(static_cast<int>(std::lround(per_s * 8 * 1.2)), 8.0, 1.2);
    EXPECT_LT(flat.score(), 0.0);
    EXPECT_GT(prop.score(), 0.0);
    const double after_one_step = flat.score();
    flat.add(static_cast<int>(per_s * 8), 8.0, 1.44);  // 多爬一階，把握大很多
    EXPECT_LT(flat.score(), 3.0 * after_one_step);
    EXPECT_NEAR(flat.per_s(), per_s, 0.01);
  }
}

// 驗收 (1)：每秒固定 12 次、全部補得回來、容量 42 Mbps。停在 10 Mbps 之後 2 分鐘內要到容量附近（原本永遠停在 10 Mbps）。
// 到了之後撞一次容量就停在下面等，不會每半分鐘撞一次
TEST_F(VrAbrFastTest, WanClimbLeavesTheFloorWhenEveryHitchIsRepaired) {
  climb_line_t l(t0, 0, k_room(42000), k_hitch_1216);
  l.settle_at_floor();
  ASSERT_EQ(l.c.applied_kbps(), 10000);
  ASSERT_STREQ(l.c.ramp_block_reason(l.t), "hitch");
  const double to_room = l.time_to(35700, 300.0);  // 容量的八成五
  EXPECT_GT(to_room, 0.0);
  EXPECT_LE(to_room, 120.0);
  EXPECT_GT(l.c.climb_own(l.t), 11.0);  // 記成線路本來就有的
  for (std::size_t i = 0; i < l.steps.size(); ++i) {  // 一步最多兩成、至少隔 10 秒（同 slow-guard 的「10 秒最多 1.22 倍」）
    EXPECT_LE(l.steps[i].to, std::lround(1.2 * l.steps[i].from)) << i;
    EXPECT_GE(i == 0 ? 10.0 : l.steps[i].at - l.steps[i - 1].at, 9.9) << i;
  }
  EXPECT_EQ(l.lost, 0);
  EXPECT_EQ(l.c.feel_cuts(), 0);
  l.run(300.0 - l.now_s());
  EXPECT_GE(l.c.applied_kbps(), 36000);
  EXPECT_LE(l.c.cuts(), 4);
  RecordProperty("curve_10s_mbps", l.curve_text(10));
  RecordProperty("seconds_to_85_percent", std::to_string(to_room));

  // 每張缺幾片決定補包量（10 Mbps 時 1.3～8%）。多到一開始就擋著回升（repair）時也一樣要上得去：那一條自己判要 25～90 秒，
  // block= 又只看得到 hitch
  for (const double n : {1.0, 3.0, 4.0, 6.0}) {
    climb_line_t p(t0, 0, k_room(42000), k_hitch_1216);
    p.pieces = [n](int) { return n; };
    p.settle_at_floor();
    EXPECT_EQ(p.c.repair_tight(p.t), n >= 3.0) << n;
    const double s = p.time_to(35700, 300.0);
    EXPECT_GT(s, 0.0) << n;
    EXPECT_LE(s, 120.0) << n;
  }

  // 次數有卜瓦松起伏（一次判定本來就有機率判錯）：多數種子 2 分鐘內到，其餘隔久一點再試也要上得去
  int in_time = 0;
  for (unsigned seed = 1; seed <= 12; ++seed) {
    climb_line_t n(t0, seed, k_room(42000), k_hitch_1216);
    n.settle_at_floor();
    const double s = n.time_to(35700, 400.0);
    EXPECT_GT(s, 0.0) << "seed " << seed;
    in_time += s > 0.0 && s <= 120.0;
    EXPECT_EQ(n.lost, 0) << "seed " << seed;
  }
  EXPECT_GE(in_time, 8);
  RecordProperty("noisy_seeds_within_120s_of_12", in_time);
}

// 同一件事的另一種來路：不是一開始就在 10 Mbps，而是被一刀一刀判成有效的體感刀帶下來的（次數先跟著碼率走，之後線路變成固定每秒 12 次）。
// 這時最後一刀的 60 秒上限、降後慢慢加（slow-feel）都還在；上限一過就要開始往上爬
TEST_F(VrAbrFastTest, WanClimbAlsoLeavesTheFloorAfterTheFeelCutsBroughtItDown) {
  double flat_from = 1e9;
  climb_line_t l(t0, 0, k_room(42000), [](int) { return 0.0; }, 148988);
  l.hitch = [&l, &flat_from](int kbps) { return l.now_s() < flat_from ? 1.2 * kbps / 1000.0 : 12.0; };
  int cuts = 0;
  while (l.c.applied_kbps() > 10000) {
    l.run(0.5);
    cuts = l.c.feel_cuts();
    ASSERT_LT(l.now_s(), 300.0);
  }
  EXPECT_GE(cuts, 3);
  EXPECT_EQ(l.c.climb_passes(), 0);  // 次數真的跟著碼率走的時候沒有被往上帶
  flat_from = l.now_s();
  const double to_room = l.time_to(35700, 400.0);
  EXPECT_GT(to_room, 0.0);
  EXPECT_LE(to_room, 180.0);
  RecordProperty("curve_10s_mbps", l.curve_text(10));
  RecordProperty("reached_floor_at_s", std::to_string(static_cast<int>(flat_from)));
  RecordProperty("seconds_from_floor_to_85_percent", std::to_string(static_cast<int>(to_room)));
}

// 驗收 (2)：容量真的只有 12 Mbps。試到容量以上就退回，同一點附近的間隔一次比一次長、步幅變小，碼率不來回跳；
// 撞容量的次數比沒有補包的同一條線路（照原本的規則每十幾秒探一次）少得多
TEST_F(VrAbrFastTest, WanClimbBacksOffWhenTheCapacityIsReallyThatLow) {
  climb_line_t l(t0, 0, k_room(12000), k_hitch_1216);
  l.settle_at_floor();
  l.run(600.0);
  std::vector<double> failed;
  int biggest_late = 0;
  for (const auto &e : l.ends) {
    if (std::strcmp(e.e.result, "passed") != 0) {
      EXPECT_STREQ(e.e.result, "queue");
      failed.push_back(e.at);
    }
  }
  ASSERT_GE(failed.size(), 3u);
  EXPECT_LE(failed.size(), 7u);  // 10 分鐘
  double last_gap = 0.0;
  for (std::size_t i = 1; i < failed.size(); ++i) {
    const double gap = failed[i] - failed[i - 1];
    EXPECT_GE(gap, 40.0) << i;
    EXPECT_GE(gap, 0.9 * last_gap) << i;  // 只會變長（到 160 秒為止）
    last_gap = gap;
  }
  EXPECT_GE(last_gap, 155.0);
  for (const auto &s : l.steps) {
    if (s.at > 120.0) {
      biggest_late = std::max(biggest_late, s.to);
    }
  }
  EXPECT_LE(biggest_late, 13000);  // 後面幾次只超過容量一點點
  for (std::size_t i = 12; i < l.curve.size(); ++i) {  // 1 分鐘之後
    EXPECT_GE(l.curve[i], 10000) << i;
    EXPECT_LE(l.curve[i], 12800) << i;
  }
  RecordProperty("curve_20s_mbps", l.curve_text(20));
  RecordProperty("failed_at_s", [&] {
    std::string s;
    for (const double f : failed) {
      s += (s.empty() ? "" : " ") + std::to_string(static_cast<int>(f));
    }
    return s;
  }());

  climb_line_t clean(t0, 0, k_room(12000), [](int) { return 0.0; });
  clean.run(610.0);
  // §VR-ABR-WAN-LOW：低碼率塞車點記住之後，有補包的那條線也少撞了（對照的乾淨線路自己也一樣少撞），
  // 原本 ×4 的餘裕不再成立；只要求不比對照線路多撞。
  EXPECT_LE(l.c.cuts(), clean.c.cuts());
  EXPECT_LT(l.spike_s, clean.spike_s);
  RecordProperty("cuts_vs_clean_line", std::to_string(l.c.cuts()) + " vs " + std::to_string(clean.c.cuts()));
}

// 驗收 (3)：中途容量從 40 掉到 8 Mbps 一分鐘再恢復。恢復之後自己爬回來，而且不比沒有補包的同一條線路慢多少（兩邊都受上界的規則管：
// 到出過事的碼率七成之後慢慢試探）。原本恢復之後停在 10 Mbps
TEST_F(VrAbrFastTest, WanClimbComesBackAfterTheCapacityReturns) {
  const auto room = [](double s) { return s < 250.0 ? 40000.0 : s < 310.0 ? 8000.0 : 40000.0; };
  const auto run = [&](std::function<double(int)> hitch) {
    climb_line_t l(t0, 0, room, std::move(hitch));
    l.settle_at_floor();
    EXPECT_GT(l.time_to(34000, 240.0), 0.0);
    l.run(310.0 - l.now_s());
    EXPECT_LE(l.c.applied_kbps(), 9000);  // 塞車期間照原本的規則降到容量
    const double to_25 = l.time_to(25000, 600.0);
    const double to_34 = to_25 + l.time_to(34000, 600.0);
    EXPECT_GT(to_25, 0.0);
    l.run(900.0 - l.now_s());
    EXPECT_GE(l.c.applied_kbps(), 34000);
    return std::tuple {to_25, to_34, l.curve_text(20), l.c.cuts()};
  };
  const auto [to_25, to_34, curve, cuts] = run(k_hitch_1216);
  const auto [clean_25, clean_34, clean_curve, clean_cuts] = run([](int) { return 0.0; });
  EXPECT_LE(to_25, 120.0);
  EXPECT_LE(to_25, clean_25 + 45.0);
  EXPECT_LE(to_34, clean_34 + 60.0);
  EXPECT_LE(cuts, clean_cuts);
  RecordProperty("curve_20s_mbps", curve);
  RecordProperty("curve_20s_mbps_clean_line", clean_curve);
  RecordProperty("seconds_to_25_and_34_mbps", std::to_string(static_cast<int>(to_25)) + "/" + std::to_string(static_cast<int>(to_34)) + " (clean line " +
                                                std::to_string(static_cast<int>(clean_25)) + "/" + std::to_string(static_cast<int>(clean_34)) + ")");
}

// 12-05 晚的線路：次數跟碼率成正比。在保底往上試會看出來、退回原本的碼率，間隔加倍；不算塞車降碼，也不算體感試驗的撤銷
// （stream.cpp 的單連線上限看降碼次數判斷線路出事）
TEST_F(VrAbrFastTest, WanClimbGoesBackWhenHitchesFollowTheBitrate) {
  climb_line_t l(t0, 0, k_room(60000), hitch_1205);
  l.settle_at_floor();
  l.run(600.0);
  ASSERT_GE(l.ends.size(), 2u);
  for (const auto &e : l.ends) {
    EXPECT_STREQ(e.e.result, "more") << e.at;
    EXPECT_GT(e.e.score, 0.0);
    EXPECT_FALSE(e.e.own);
  }
  EXPECT_LE(l.ends.size(), 6u);  // 40、80、160 秒……
  for (const int kbps : l.curve) {
    EXPECT_LE(kbps, 12000);
  }
  EXPECT_EQ(l.c.climb_wait_s(), 160);
  EXPECT_EQ(l.c.climb_passes(), 0);
  EXPECT_EQ(l.c.cuts(), 0);
  EXPECT_EQ(l.c.feel_reverts(), 0);

  // 從上面下來的時候，往上試也不可以把它留在高處：有起伏的 8 個種子，10 分鐘後半的平均仍在低檔
  double mean = 0.0;
  for (unsigned seed = 1; seed <= 8; ++seed) {
    climb_line_t n(t0, seed, k_room(90000), hitch_1205, 148988);
    n.run(600.0);
    double sum = 0.0;
    for (std::size_t i = 60; i < n.curve.size(); ++i) {
      sum += n.curve[i] / static_cast<double>(n.curve.size() - 60);
    }
    mean += sum / 8.0;
  }
  EXPECT_LT(mean, 15000.0);
}

// 有救不回的幀時不往上試；試的途中又救不回就退回，下次步幅小一半
TEST_F(VrAbrFastTest, WanClimbWaitsForAQuietSpellAndStopsOnLostFrames) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.settle_at_floor();
  for (int i = 0; i < 6; ++i) {  // 每 15 秒有一張救不回：一直不試
    l.c.on_loss(1, l.t);
    l.run(15.0);
  }
  EXPECT_TRUE(l.steps.empty());
  EXPECT_EQ(l.c.applied_kbps(), 10000);
  l.run(6.0);  // 安靜滿 20 秒
  ASSERT_EQ(l.steps.size(), 1u);
  EXPECT_EQ(l.steps[0].to, 12000);
  EXPECT_STREQ(l.c.ramp_block_reason(l.t), "hitch-try");
  l.c.on_loss(1, l.t);  // 一張可能只是碰巧
  l.run(1.0);
  EXPECT_EQ(l.c.applied_kbps(), 12000);
  l.c.on_fec_failed(1, l.t);  // 第二張
  l.run(0.5);
  EXPECT_EQ(l.c.applied_kbps(), 10000);
  ASSERT_EQ(l.ends.size(), 1u);
  EXPECT_STREQ(l.ends[0].e.result, "lost");
  EXPECT_EQ(l.ends[0].e.retry_s, 40);
  l.run(60.0);
  ASSERT_GE(l.steps.size(), 2u);
  EXPECT_GE(l.steps[1].at - l.ends[0].at, 39.5);
  EXPECT_EQ(l.steps[1].to, 11000);
}

// 試過的碼率以下走一般回升：次數還是多，所以仍是每秒 0.5%（§VR-ABR-WAN-CEIL：記成線路本來就有的也一樣），而且只到試過的碼率為止；
// 再往上才是一步一步試
TEST_F(VrAbrFastTest, WanClimbBelowATriedRateUsesTheOrdinarySlowRamp) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.settle_at_floor();
  ASSERT_GT(l.time_to(24000, 120.0), 0.0);
  const int tried = l.c.climb_ok_kbps();
  ASSERT_EQ(tried, 20736);
  l.session_cap = 12000;  // 上限暫時壓低（例如換成單連線）
  l.run(3.0);
  ASSERT_EQ(l.c.applied_kbps(), 12000);
  EXPECT_EQ(l.c.climb_to_kbps(), 0);
  EXPECT_EQ(l.c.climb_fails(), 0);  // 不是線路不行，不算失敗
  l.session_cap = 75000;
  const std::size_t steps = l.steps.size();
  const double back = l.time_to(tried, 300.0);
  EXPECT_GE(back, 0.9 * std::log(tried / 12000.0) / std::log(1.005));
  EXPECT_EQ(l.c.applied_kbps(), tried);
  EXPECT_EQ(l.steps.size(), steps);
  EXPECT_STREQ(l.c.ramp_block_reason(l.t), "hitch");
  l.run(25.0);
  EXPECT_GT(l.steps.size(), steps);
  EXPECT_EQ(l.steps[steps].from, tried);
}

// 超過某個碼率就一次掉一串、沒有先排隊的線路（12-06 的幾場）：每試一次就是一次看得到的停頓，同一點的間隔一路加倍到 10 分鐘
TEST_F(VrAbrFastTest, WanClimbWaitsLongerWhenATryCostsLostFrames) {
  climb_line_t l(t0, 0, k_room(90000), k_hitch_1216);
  l.settle_at_floor();
  std::vector<double> broke;
  double over_s = 0.0;
  while (l.now_s() < 2400.0) {
    l.run(0.5);
    over_s = l.c.applied_kbps() > 22000 ? over_s + 0.5 : 0.0;
    if (over_s >= 1.5) {
      broke.push_back(l.now_s());
      l.c.on_wan_outage(l.c.applied_kbps(), l.t);
      l.c.on_loss(13, l.t);
      over_s = 0.0;
    }
  }
  ASSERT_GE(broke.size(), 4u);
  EXPECT_LE(broke.size(), 8u);  // 40 分鐘
  for (std::size_t i = 2; i < broke.size(); ++i) {
    EXPECT_GE(broke[i] - broke[i - 1], 0.95 * (broke[i - 1] - broke[i - 2])) << i;
  }
  EXPECT_EQ(l.c.climb_wait_s(), 600);
  EXPECT_GE(l.c.applied_kbps(), 18000);  // 停在下面，不是回到保底
  for (const auto &e : l.ends) {
    EXPECT_TRUE(std::strcmp(e.e.result, "passed") == 0 || std::strcmp(e.e.result, "lost") == 0) << e.at << " " << e.e.result;
  }
  RecordProperty("curve_60s_mbps", l.curve_text(60));
  RecordProperty("broke_at_s", [&] {
    std::string s;
    for (const double b : broke) {
      s += (s.empty() ? "" : " ") + std::to_string(static_cast<int>(b));
    }
    return s;
  }());
}

// 補包量不擋往上試，但是加一階就多出 3 個百分點（次數沒有變多、每張缺的片數變多）＝這一步失敗
TEST_F(VrAbrFastTest, WanClimbGoesBackWhenTheRepairLoadJumps) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.pieces = [](int kbps) { return kbps > 11000 ? 8.0 : 2.0; };
  l.settle_at_floor();
  while (l.ends.empty()) {
    l.run(0.5);
    ASSERT_LT(l.now_s(), 60.0);
  }
  EXPECT_STREQ(l.ends[0].e.result, "more");
  EXPECT_NEAR(l.ends[0].e.after, 12.0, 0.5);  // 次數真的沒有變多
  EXPECT_EQ(l.c.applied_kbps(), 10000);
}

// 10 秒行的 climb=：次數擋著、卻沒有在往上試的時候要說得出原因（block= 只看得到 hitch）
TEST_F(VrAbrFastTest, WanClimbSaysWhyItIsNotClimbing) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.settle_at_floor();
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "wait");
  l.c.on_loss(1, l.t);
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "lost");
  l.session_cap = 10000;
  l.run(21.0);
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "cap");
  EXPECT_TRUE(l.steps.empty());
  l.session_cap = 75000;
  l.run(1.0);
  ASSERT_EQ(l.steps.size(), 1u);
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "try");
  l.c.on_wan_outage(l.c.applied_kbps(), l.t);  // 失敗一次
  l.run(0.5);
  ASSERT_EQ(l.c.applied_kbps(), 10000);
  l.run(25.0);
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "backoff");
  l.hitch = [](int) { return 0.0; };
  l.run(10.0);
  EXPECT_STREQ(l.c.climb_idle_reason(l.t), "-");

  // 次數跟著碼率走的線路：往下試（trial），之後看得出來還要再往下（down）
  climb_line_t p(t0, 0, k_room(90000), [](int kbps) { return 0.4 * kbps / 1000.0; }, 148988);
  bool trial = false, down = false;
  while (p.now_s() < 90.0) {
    p.run(0.5);
    const std::string why = p.c.climb_idle_reason(p.t);
    trial |= why == "trial";
    down |= why == "down";
    EXPECT_NE(why, "try") << p.now_s();
  }
  EXPECT_TRUE(trial);
  EXPECT_TRUE(down);
}

// 上界（§VR-ABR-WAN-CEIL、CEIL2）照舊：一步不跨過它的七成與它本身，七成以上一步加的量照 slow-ceil、上界以上照 slow-over
TEST_F(VrAbrFastTest, WanClimbRespectsWhereThisSessionBroke) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.settle_at_floor();
  l.c.on_wan_outage(24000, l.t);
  const double broke = l.now_s();
  ASSERT_EQ(l.c.wan_trouble_kbps(), 24000);
  const int soft = l.c.wan_trouble_near_kbps();
  ASSERT_EQ(soft, 16800);
  l.run(600.0);
  int at_soft = 0, at_ceiling = 0;
  for (std::size_t i = 0; i < l.steps.size(); ++i) {
    const auto &s = l.steps[i];
    EXPECT_FALSE(s.from < soft && s.to > soft) << s.from << " -> " << s.to;
    EXPECT_FALSE(s.from < 24000 && s.to > 24000) << s.from << " -> " << s.to;
    at_soft += s.to == soft;
    at_ceiling += s.to == 24000;
    if (s.from >= soft && s.at - broke < 60.0) {
      EXPECT_LE(s.to, std::lround(s.from * 1.05)) << s.at;  // 每秒 0.5%，一步 10 秒
    }
    if (s.from >= 24000 && s.at - broke < 300.0) {
      EXPECT_LE(s.to, std::lround(s.from * 1.05)) << s.at;
      EXPECT_GE(s.at - l.steps[i - 1].at, 49.0) << s.at;  // 每秒 0.1%
    }
  }
  EXPECT_EQ(at_soft, 1);
  EXPECT_EQ(at_ceiling, 1);
  EXPECT_GT(l.c.applied_kbps(), 24000);  // 慢，但是上得去
}

// 上限（單連線上限、體感的 60 秒上限）照舊夾著；換路、換幀率、換網路時進行中的那一步不算，也不算失敗
TEST_F(VrAbrFastTest, WanClimbStaysUnderTheCapAndForgetsOnPathOrRateChanges) {
  climb_line_t l(t0, 0, k_room(60000), k_hitch_1216);
  l.settle_at_floor();
  l.session_cap = 13000;
  l.run(120.0);
  EXPECT_EQ(l.c.applied_kbps(), 13000);
  for (const auto &s : l.steps) {
    EXPECT_LE(s.to, 13000);
  }

  for (int how = 0; how < 3; ++how) {
    climb_line_t m(t0, 0, k_room(60000), k_hitch_1216);
    m.settle_at_floor();
    while (m.c.climb_to_kbps() == 0) {
      m.run(0.5);
      ASSERT_LT(m.now_s(), 60.0);
    }
    if (how == 0) {
      m.c.on_path_upgraded(m.t);
    } else if (how == 1) {
      m.c.set_stream_fps(72);
    } else {
      m.c.begin_net_switch(1000, m.t);
    }
    EXPECT_EQ(m.c.climb_to_kbps(), 0) << how;
    EXPECT_EQ(m.c.climb_fails(), 0) << how;
    EXPECT_EQ(m.c.climb_own(m.t), 0.0) << how;
    m.run(120.0);
    EXPECT_GE(m.c.applied_kbps(), 30000) << how;  // 重新量、重新爬
  }
}

// 區網規則：次數、斷訊、幀率都交進去，控制器的每一步都和沒有交的一樣（含延遲刀、丟包、快爬）
TEST_F(VrAbrFastTest, WanClimbIsInertUnderLanRules) {
  fast::fast_controller_t a(150000), b(150000);
  for (auto *c : {&a, &b}) {
    c->set_cap_kbps(75000);
    c->set_applied_kbps(75000);
  }
  noisy_rng_t g {12345};
  int changes = 0;
  for (int i = 0; i < 6000; ++i) {
    const auto t = t0 + i * 100ms;
    const bool jam = i % 1500 > 900 && i % 1500 < 960;
    const int rtt = 2 + static_cast<int>(3 * g.uniform()) + (jam ? (i % 1500 - 900) * 4 : 0);
    const bool lose = g.uniform() < 0.01;
    const int lost = 1 + static_cast<int>(13 * g.uniform());
    b.on_wan_hitch(6, 500, t);
    b.set_stream_fps(i % 2000 < 1000 ? 144 : 72);
    for (auto *c : {&a, &b}) {
      c->on_rtt(rtt, t);
      c->update_remote(2, t);
      if (i % 5 == 0) {
        const int send = static_cast<int>(c->applied_kbps() * 1.2);
        c->on_rates(jam ? send * 8 / 10 : send, send, t, 72, 72);
      }
      if (lose) {
        c->on_loss(lost, t);
      }
    }
    if (lose && lost > 2) {
      b.on_wan_outage(b.applied_kbps(), t);
    }
    const auto ra = a.tick(t), rb = b.tick(t);
    ASSERT_EQ(ra, rb) << i;
    ASSERT_EQ(a.applied_kbps(), b.applied_kbps()) << i;
    changes += ra.has_value();
  }
  EXPECT_FALSE(b.remote());
  EXPECT_GT(changes, 50);  // 真的有在升降，不是整場不動
  EXPECT_GT(a.cuts(), 3);
  EXPECT_EQ(b.climb_passes() + b.climb_fails() + b.climb_to_kbps() + b.climb_ok_kbps(), 0);
}

// §VR-LINUX-QP：一卡一眼兩台編碼器的平均 QP 取較差的那一個；一邊沒有時用另一邊
TEST(AbrSignalsDualQp, TakesTheWorseEye) {
  EXPECT_EQ(abr_signals::dual_frame_qp(20, 25), 25);
  EXPECT_EQ(abr_signals::dual_frame_qp(31, 22), 31);
  EXPECT_EQ(abr_signals::dual_frame_qp(0, 22), 22);
  EXPECT_EQ(abr_signals::dual_frame_qp(18, -1), 18);
  EXPECT_EQ(abr_signals::dual_frame_qp(0, 0), -1);
  EXPECT_EQ(abr_signals::dual_frame_qp(-1, -1), -1);
}

// ==============================================================================
// §VR-ABR-WAN-LOW（2026-12-26）：外地低碼率的塞車點要記得住
// ==============================================================================
namespace {
  /// 小型閉迴路線路模型：applied×1.2 是線上送出量、cap(秒)×1.2 是線路容量（cap 是影像碼率容量，kbps）。
  /// 每 100 ms 用流體佇列算排隊延遲（上限 200 ms），餵 3 筆單向延遲與往返時間；每 500 ms 餵一次收送速率並 tick
  /// （有一刀待套用時當場 tick，跟 stream.cpp 一樣）。remote＝false 模擬區網（非 remote），其他節奏相同。
  /// 另記下每次降碼的時刻與過程中 ramp_limit_reason() 是否出現 slow-low。
  struct low_line_t {
    static constexpr double kOverhead = 1.2;
    fast::fast_controller_t c{150000};
    fast::steady::time_point t;
    fast::steady::time_point t0;
    std::function<double(double)> cap;
    bool remote_line;
    double queue_kbit = 0.0;
    double queue_ms = 0.0;
    int last_cuts = 0;
    bool saw_slow_low = false;
    double max_queue_ms = 0.0;  // §VR-ABR-WAN-SEED：開場最大佇列（ms）
    std::vector<double> cuts_at;

    low_line_t(fast::steady::time_point start, std::function<double(double)> cap_, bool remote = true, int seed_kbps = 0)
        : t(start), t0(start), cap(std::move(cap_)), remote_line(remote) {
      c.set_far_peer(remote);
      c.set_applied_kbps(20000);
      c.set_cap_kbps(75000);
      c.on_rtt(remote ? 20 : 2, t);
      c.update_remote(remote ? 20 : 2, t);
      if (seed_kbps > 0) {
        c.seed_wan_capacity(seed_kbps, t);  // §VR-ABR-WAN-SEED：跟 stream.cpp 一樣在 update_remote 之後、tick 之前
      }
      c.tick(t);
    }
    double now_s() const { return std::chrono::duration<double>(t - t0).count(); }
    void step() {
      t += 100ms;
      const double s = now_s();
      const double ck = std::max(1.0, cap(s));
      const double cap_online = ck * kOverhead;
      const double arr = c.applied_kbps() * kOverhead;
      const double dt = 0.1;
      const double in_kbit = arr * dt;
      const double out_cap = cap_online * dt;
      const double out_kbit = (queue_kbit > 0.0 || in_kbit > out_cap) ? std::min(queue_kbit + in_kbit, out_cap) : in_kbit;
      queue_kbit = std::min(queue_kbit + in_kbit - out_kbit, cap_online * 0.2);
      queue_ms = queue_kbit / cap_online * 1000.0;
      max_queue_ms = std::max(max_queue_ms, queue_ms);
      c.on_rtt((remote_line ? 20 : 2) + static_cast<int>(queue_ms), t);
      for (int k = 0; k < 3; ++k) {
        c.on_owd((remote_line ? 10020.0 : 2000.0) + queue_ms, t);
      }
      const int n = static_cast<int>(std::lround(s * 10.0));
      if (n % 5 == 0) {
        const int send = static_cast<int>(std::lround(arr));
        const int recv = static_cast<int>(std::lround(out_kbit / dt));
        c.on_rates(recv, send, t, 72, 72);
        c.on_wan_loss(0.0, 500, t);
        c.on_wan_hitch(0, 500, t);
      }
      c.set_cap_kbps(75000);
      c.update_remote(remote_line ? 20 : 2, t);
      if (n % 5 == 0 || c.remote_cut_pending()) {
        if (const auto r = c.tick(t)) {
          c.set_applied_kbps(*r, t);
        }
      }
      for (; last_cuts < c.cuts(); ++last_cuts) {
        cuts_at.push_back(s);
      }
      if (std::strcmp(c.ramp_limit_reason(t), "slow-low") == 0) {
        saw_slow_low = true;
      }
    }
    void run(double secs) {
      for (int i = 0; i < static_cast<int>(std::lround(secs * 10.0)); ++i) {
        step();
      }
    }
  };

  /// 直接觸發一刀 capacity 類（owd-queue）：先洗 450 ms 的基準樣本，再連續送 +30 ms 的樣本直到降碼並套用。
  void wan_low_cut(fast::fast_controller_t &c, fast::steady::time_point &t, int kbps) {
    c.set_applied_kbps(kbps, t);
    for (int i = 0; i < 30; ++i) {
      t += 20ms;
      c.on_owd(10020.0, t);
    }
    const int before = c.cuts();
    for (int i = 0; i < 40 && c.cuts() == before; ++i) {
      t += 20ms;
      c.on_owd(10050.0, t);
    }
    if (c.remote_cut_pending()) {
      if (const auto r = c.tick(t)) {
        c.set_applied_kbps(*r, t);
      }
    }
  }
  /// 讓上一刀的事件視窗（5 秒）與佇列樣本都過期，下一次同一個點才算新的一次事件
  void wan_low_settle(fast::fast_controller_t &c, fast::steady::time_point &t) {
    t += 6s;
    c.on_owd(10020.0, t);
    c.tick(t);
  }

  /// f 用：外地 46987 kbps 穩態。可選擇 12 秒「滿載送出」或「只送 2000 kbps」（閒置），再做一次深的塞車降碼。
  struct low_stable_t {
    fast::fast_controller_t c{150000};
    fast::steady::time_point t;
    explicit low_stable_t(fast::steady::time_point start) : t(start) {
      c.set_far_peer(true);
      c.set_applied_kbps(46987);
      c.set_cap_kbps(75000);
      c.on_rtt(20, t);
      c.update_remote(20, t);
      c.tick(t);  // 記下 46987 這筆歷史（wan-start 之後馬上恢復 46987）
      c.set_cap_kbps(46987);
      c.set_applied_kbps(46987, t);
    }
    void feed(double secs, bool full) {
      for (int i = 0; i < static_cast<int>(std::lround(secs * 10.0)); ++i) {
        t += 100ms;
        c.on_rtt(20, t);
        c.update_remote(20, t);
        for (int k = 0; k < 3; ++k) {
          c.on_owd(10020.0, t);
        }
        if (i % 5 == 4) {
          if (full) {
            const int send = static_cast<int>(c.applied_kbps() * 1.2);
            c.on_rates(send, send, t, 72, 72);
          } else {
            c.on_rates(2000, 2000, t, 72, 72);
          }
        }
        if (const auto r = c.tick(t)) {
          c.set_applied_kbps(*r, t);
        }
      }
    }
    /// 5 幀只收到 16/40（有排隊 40 ms）：frame-drop+delay 一刀降到約容量以下
    void cut_deep() {
      const auto begin = t;
      c.on_owd(10020.0, begin);
      c.on_owd(10060.0, begin);
      t = begin + 5 * 14ms + 60ms;
      for (int i = 0; i < 5; ++i) {
        c.on_short_frame(1000 + i, 40, 16, 0, begin + i * 14ms, t);
        c.on_fec_failed(1, t);
      }
      if (const auto r = c.tick(t)) {
        c.set_applied_kbps(*r, t);
      }
    }
    void wait_after_cut(double secs, bool full) {
      const int n = static_cast<int>(std::lround(secs * 2.0));
      for (int i = 0; i < n; ++i) {
        t += 500ms;
        c.on_rtt(20, t);
        c.update_remote(20, t);
        if (full) {
          const int send = static_cast<int>(c.applied_kbps() * 1.2);
          c.on_rates(send, send, t, 72, 72);
        } else {
          c.on_rates(2000, 2000, t, 72, 72);
        }
        if (const auto r = c.tick(t)) {
          c.set_applied_kbps(*r, t);
        }
      }
    }
  };
}  // namespace

// a. 固定 9 Mbps 閉迴路 300 秒：同一個低碼率點塞過第二次之後，每分鐘塞車不超過 2 次，而且過程真的出現 slow-low
TEST_F(VrAbrFastTest, WanLowFixedNineMbpsCongestsAtMostTwiceAMinute) {
  low_line_t l(t0, [](double) { return 9000.0; });
  l.run(300.0);
  EXPECT_TRUE(l.saw_slow_low);
  ASSERT_GE(l.cuts_at.size(), 3u);
  const double second = l.cuts_at[1];
  // 第二次塞車之後（不含第二次本身）任何連續 60 秒內最多再塞 2 次
  int in_first_minute = 0;
  for (const double c : l.cuts_at) {
    if (c > second && c <= second + 60.0) {
      ++in_first_minute;
    }
  }
  EXPECT_LE(in_first_minute, 2);
  for (std::size_t i = 2; i < l.cuts_at.size(); ++i) {
    int count = 0;
    for (const double c : l.cuts_at) {
      if (c > second && c >= l.cuts_at[i] && c < l.cuts_at[i] + 60.0) {
        ++count;
      }
    }
    EXPECT_LE(count, 2) << i << " at " << l.cuts_at[i];
  }
  RecordProperty("cuts_at_s", [&] {
    std::string out;
    for (const double c : l.cuts_at) {
      out += (out.empty() ? "" : " ") + std::to_string(static_cast<int>(c));
    }
    return out;
  }());
}

// b. 容量 9 → 18 Mbps：舊的低碼率點記著，但容量回來後 75 秒內仍要爬到新容量的 85%（15.3 Mbps）
TEST_F(VrAbrFastTest, WanLowCapacityRecoversFromNineToEighteenWithin75s) {
  low_line_t l(t0, [](double s) { return s < 120.0 ? 9000.0 : 18000.0; });
  double reach = -1.0;
  for (int i = 0; i < 2000 && reach < 0.0; ++i) {
    l.step();
    if (l.now_s() >= 120.0 && l.c.applied_kbps() >= std::lround(0.85 * 18000.0)) {
      reach = l.now_s() - 120.0;
    }
  }
  EXPECT_TRUE(l.saw_slow_low);
  ASSERT_GE(reach, 0.0);
  EXPECT_LE(reach, 75.0);
  EXPECT_GE(l.c.applied_kbps(), std::lround(0.85 * 18000.0));
}

// c. 只有斷訊或隨機丟包：不算容量類塞車點，整段不會出現 slow-low
TEST_F(VrAbrFastTest, WanLowOutagesAndRandomLossNeverSlowLow) {
  bool saw = false;
  // 斷訊：6100 kbps 連續三次新事件的 on_wan_outage；若被算成容量點，第二次起就會 slow-low
  {
    fast::fast_controller_t c(150000);
    auto t = t0;
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.set_cap_kbps(75000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    c.set_applied_kbps(6100, t);
    for (int i = 0; i < 3; ++i) {
      if (i > 0) {
        t += 6s;
      }
      c.on_wan_outage(6100, t);
    }
    for (int i = 0; i < 300; ++i) {
      t += 100ms;
      c.on_rtt(20, t);
      c.update_remote(20, t);
      for (int k = 0; k < 3; ++k) {
        c.on_owd(10020.0, t);
      }
      if (const auto r = c.tick(t)) {
        c.set_applied_kbps(*r, t);
      }
      saw = saw || std::strcmp(c.ramp_limit_reason(t), "slow-low") == 0;
    }
  }
  // 隨機丟包：沒有排隊證據的 loss-ge-2+persistent（12000 kbps 連兩次）；若被算成容量點，點會記在 12000
  {
    fast::fast_controller_t c(150000);
    auto t = t0;
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.set_cap_kbps(75000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    for (int i = 0; i < 2; ++i) {
      if (i > 0) {
        t += 6s;
      }
      c.set_applied_kbps(12000, t);
      c.on_loss(12, t);
      if (const auto r = c.tick(t)) {
        c.set_applied_kbps(*r, t);
      }
    }
    EXPECT_GE(c.cuts(), 2);
    c.set_applied_kbps(11000, t);
    for (int i = 0; i < 300; ++i) {
      t += 100ms;
      c.on_rtt(20, t);
      c.update_remote(20, t);
      if (const auto r = c.tick(t)) {
        c.set_applied_kbps(*r, t);
      }
      saw = saw || std::strcmp(c.ramp_limit_reason(t), "slow-low") == 0;
    }
  }
  EXPECT_FALSE(saw);
}

// d. 25 與 40 Mbps 線路（>=15000 不記低碼率點）、以及區網（非 remote）：不出現 slow-low
TEST_F(VrAbrFastTest, WanLowNeverAppliesToHighRateLinesOrLan) {
  for (const int cap : {25000, 40000}) {
    low_line_t l(t0, [cap](double) { return static_cast<double>(cap); });
    l.run(300.0);
    EXPECT_GT(l.c.cuts(), 0) << cap;
    EXPECT_FALSE(l.saw_slow_low) << cap;
  }
  low_line_t lan(t0, [](double) { return 9000.0; }, false);
  lan.run(120.0);
  EXPECT_FALSE(lan.c.remote());
  EXPECT_FALSE(lan.saw_slow_low);
}

// e. 同一點（約 6100、6200、6100）連塞：第二次之後 30 秒內碼率不超過該點的 0.95 倍；
//    而且回升的一步不可以跨過點的 0.90 倍（慢速回升會停在 0.90 倍，再由每秒 0.1% 慢慢加）
TEST_F(VrAbrFastTest, WanLowSamePointStaysUnder95PercentFor30s) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(20000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  c.tick(t);  // 先套用起始 20 Mbps

  wan_low_cut(c, t, 6100);
  wan_low_settle(c, t);
  wan_low_cut(c, t, 6200);
  ASSERT_EQ(c.cuts(), 2);
  const int point2 = 6200;
  const int from2 = static_cast<int>(0.90 * point2);
  int prev = c.applied_kbps();
  int highest = prev;
  bool crossed = false;
  for (int i = 0; i < 300; ++i) {  // 第二次塞車後 30 秒
    t += 100ms;
    c.on_owd(10020.0, t);
    if (const auto r = c.tick(t)) {
      c.set_applied_kbps(*r, t);
    }
    const int now = c.applied_kbps();
    if (prev < from2 && now > from2) {
      crossed = true;
    }
    prev = now;
    highest = std::max(highest, now);
  }
  EXPECT_FALSE(crossed);  // 一步不可跨過 0.90 倍
  EXPECT_LE(highest, static_cast<int>(0.95 * point2));
  EXPECT_STREQ(c.ramp_limit_reason(t), "slow-low");

  wan_low_settle(c, t);
  wan_low_cut(c, t, 6100);
  ASSERT_EQ(c.cuts(), 3);
  const int point3 = 6100;
  const int from3 = static_cast<int>(0.90 * point3);
  prev = c.applied_kbps();
  highest = prev;
  crossed = false;
  for (int i = 0; i < 300; ++i) {  // 第三次（同一個點再塞）之後 30 秒
    t += 100ms;
    c.on_owd(10020.0, t);
    if (const auto r = c.tick(t)) {
      c.set_applied_kbps(*r, t);
    }
    const int now = c.applied_kbps();
    if (prev < from3 && now > from3) {
      crossed = true;
    }
    prev = now;
    highest = std::max(highest, now);
  }
  EXPECT_FALSE(crossed);
  EXPECT_LE(highest, static_cast<int>(0.95 * point3));
  EXPECT_STREQ(c.ramp_limit_reason(t), "slow-low");
}

// f. 閒置期間不更新穩定值：
//    從 46987 起步、12 秒只送 2000 kbps，再塞車降碼，約 8 秒後要求拉回：不拉回、stable_kbps() 為 0。
//    對照：12 秒都滿載送出 → 仍會拉回；滿載 10 秒後才閒置 → 之前的穩定值保留。
TEST_F(VrAbrFastTest, WanLowIdleDoesNotCreateOrOverwriteStableValue) {
  // 12 秒只送 2000 kbps（閒置）→ 沒有穩定值；塞車降碼後 8 秒要求拉回，外地規則沒有穩定值不拉回
  {
    low_stable_t l(t0);
    l.feed(12.0, false);
    ASSERT_EQ(l.c.stable_kbps(), 0);
    l.cut_deep();
    ASSERT_STREQ(l.c.last_reason(), "frame-drop+delay");
    ASSERT_LT(l.c.applied_kbps(), 30000);
    l.wait_after_cut(8.0, false);
    EXPECT_EQ(l.c.on_outage_restored(46987, l.t), 0);
    EXPECT_EQ(l.c.stable_kbps(), 0);
  }
  // 對照：12 秒都滿載送出 → 穩定值 46987；同樣塞車降碼後 8 秒要求拉回 → 拉回（夾在上界七成 32890）
  {
    low_stable_t l(t0);
    l.feed(12.0, true);
    ASSERT_EQ(l.c.stable_kbps(), 46987);
    l.cut_deep();
    ASSERT_STREQ(l.c.last_reason(), "frame-drop+delay");
    const int deep = l.c.applied_kbps();
    ASSERT_LT(deep, 30000);
    l.wait_after_cut(8.0, true);
    const int before = l.c.applied_kbps();
    const int got = l.c.on_outage_restored(46987, l.t);
    EXPECT_GT(got, before);
    EXPECT_LE(got, l.c.wan_trouble_near_kbps());
    EXPECT_GT(l.c.stable_kbps(), 0);
  }
  // 滿載 10 秒（穩定值 46987）之後才閒置：閒置期間即使碼率被降下來也不更新穩定值，之前的值保留
  {
    low_stable_t l(t0);
    l.feed(10.0, true);
    ASSERT_EQ(l.c.stable_kbps(), 46987);
    l.feed(2.0, false);
    l.c.set_applied_kbps(20000, l.t);
    l.feed(10.0, false);
    EXPECT_EQ(l.c.stable_kbps(), 46987);
  }
}

// ==============================================================================
// §VR-ABR-WAN-SEED（2026-12-26）：外地場次沿用上一場量到的容量
// ==============================================================================

// 種子走待套用流程：起始碼率＝min(現在, 20000, 值×0.9)，理由是 wan-seed；不算降碼、不進塞車點記憶、不動穩定值
TEST_F(VrAbrFastTest, WanSeedStartsFromLastCapacityWithoutCountingAsCut) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(100000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  ASSERT_TRUE(c.remote());
  ASSERT_EQ(c.cuts(), 0);

  ASSERT_TRUE(c.seed_wan_capacity(13000, t));
  EXPECT_TRUE(c.remote_cut_pending());
  EXPECT_EQ(c.remote_ref_kbps(), 13000);
  EXPECT_EQ(c.remote_cut_at(), t);
  EXPECT_STREQ(c.last_reason(), "wan-seed");
  EXPECT_EQ(c.cuts(), 0);
  EXPECT_EQ(c.stable_kbps(), 0);
  EXPECT_EQ(c.wan_troubles(), 0);
  EXPECT_EQ(c.wan_trouble_kbps(), 0);
  EXPECT_EQ(c.wan_low_hits(), 0);
  EXPECT_EQ(c.wan_low_kbps(), 0);
  EXPECT_EQ(c.last_capacity_cut_kbps(), 0);

  auto first = c.tick(t + 100ms);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, 11700);  // min(100000, 20000, 13000 * 0.9)
  EXPECT_EQ(c.applied_kbps(), 11700);
  EXPECT_STREQ(c.last_reason(), "wan-seed");
  EXPECT_EQ(c.cuts(), 0);  // 不是降碼
  EXPECT_EQ(c.stable_kbps(), 0);
  EXPECT_EQ(c.wan_troubles(), 0);
  EXPECT_EQ(c.wan_low_hits(), 0);
  EXPECT_EQ(c.last_capacity_cut_kbps(), 0);
  // 舊的 wan-start（20000）不可以把種子起始碼率再抬回去
  (void) c.tick(t + 200ms);
  EXPECT_EQ(c.applied_kbps(), 11700);

  // 現在已經比較低時不再往上抬（min 裡有「現在」）
  fast::fast_controller_t low(150000);
  low.set_far_peer(true);
  low.set_applied_kbps(5000);
  low.on_rtt(20, t);
  low.update_remote(20, t);
  ASSERT_TRUE(low.seed_wan_capacity(30000, t));
  auto r = low.tick(t + 100ms);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, 5000);

  // 種子值比原本起始還高時仍夾在 20000
  fast::fast_controller_t fastStart(150000);
  fastStart.set_far_peer(true);
  fastStart.set_applied_kbps(100000);
  fastStart.set_cap_kbps(75000);
  fastStart.on_rtt(20, t);
  fastStart.update_remote(20, t);
  ASSERT_TRUE(fastStart.seed_wan_capacity(30000, t));
  auto r2 = fastStart.tick(t + 100ms);
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(*r2, 20000);
}

// 區網規則不生效（不遠處地規則的起始壓低）
TEST_F(VrAbrFastTest, WanSeedIsIgnoredUnderLanRules) {
  fast::fast_controller_t c(150000);
  const auto t = t0;
  c.set_far_peer(false);
  c.set_applied_kbps(100000);
  c.on_rtt(2, t);
  c.update_remote(2, t);
  ASSERT_FALSE(c.remote());
  EXPECT_FALSE(c.seed_wan_capacity(13000, t));
  EXPECT_FALSE(c.remote_cut_pending());
  EXPECT_EQ(c.remote_ref_kbps(), 0);
  EXPECT_EQ(c.remote_cut_at(), fast::steady::time_point {});
  EXPECT_EQ(c.applied_kbps(), 100000);
  EXPECT_STRNE(c.last_reason(), "wan-seed");
  EXPECT_EQ(c.cuts(), 0);

  low_line_t lan(t0, [](double) { return 15000.0; }, false, 13000);
  EXPECT_FALSE(lan.c.remote());
  EXPECT_EQ(lan.c.remote_ref_kbps(), 0);
  EXPECT_EQ(lan.c.cuts(), 0);
  lan.run(10.0);
  EXPECT_FALSE(lan.saw_slow_low);
}

// 這一場已經降過任何一刀之後再呼叫無效（那只代表線路的容量已經被這一場改寫）
TEST_F(VrAbrFastTest, WanSeedIsIgnoredAfterAnyCut) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(20000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  c.tick(t);
  wan_low_cut(c, t, 20000);
  ASSERT_GT(c.cuts(), 0);
  const int ref_before = c.remote_ref_kbps();
  const int applied_before = c.applied_kbps();
  const int cuts_before = c.cuts();
  EXPECT_FALSE(c.seed_wan_capacity(13000, t));
  EXPECT_EQ(c.cuts(), cuts_before);
  EXPECT_EQ(c.remote_ref_kbps(), ref_before);
  EXPECT_EQ(c.applied_kbps(), applied_before);
  EXPECT_FALSE(c.remote_cut_pending());
  EXPECT_EQ(c.stable_kbps(), 0);

  // 種子本身不增加 cuts、也不改穩定值
  fast::fast_controller_t fresh(150000);
  fresh.set_far_peer(true);
  fresh.set_applied_kbps(20000);
  fresh.on_rtt(20, t);
  fresh.update_remote(20, t);
  fresh.tick(t);
  ASSERT_EQ(fresh.cuts(), 0);
  ASSERT_EQ(fresh.stable_kbps(), 0);
  EXPECT_TRUE(fresh.seed_wan_capacity(13000, t));
  EXPECT_EQ(fresh.cuts(), 0);
  EXPECT_EQ(fresh.stable_kbps(), 0);
}

// 外地、記憶 13000、線路 15 Mbps：開場 40 秒內塞車次數與最大佇列都比不帶種子時少
TEST_F(VrAbrFastTest, WanSeedLowersOpeningCongestionAndQueue) {
  low_line_t plain(t0, [](double) { return 15000.0; });
  plain.run(40.0);
  low_line_t seeded(t0, [](double) { return 15000.0; }, true, 13000);
  seeded.run(40.0);
  ASSERT_GT(plain.cuts_at.size(), 0u);
  EXPECT_LT(seeded.cuts_at.size(), plain.cuts_at.size())
      << "plain cuts=" << plain.cuts_at.size() << " seeded cuts=" << seeded.cuts_at.size();
  EXPECT_LT(seeded.max_queue_ms, plain.max_queue_ms)
      << "plain max queue=" << plain.max_queue_ms << " seeded max queue=" << seeded.max_queue_ms;
}

// 線路 60 Mbps：帶 13000 種子 45 秒內爬到 40 Mbps 以上（實測約 19.5 秒）
TEST_F(VrAbrFastTest, WanSeedClimbsToFortyOnSixtyMbpsLineWithin45s) {
  low_line_t l(t0, [](double) { return 60000.0; }, true, 13000);
  // 起始真的降到 13000 × 0.9（不是沒有種子的 20000）
  ASSERT_EQ(l.c.applied_kbps(), 11700);
  double reached = -1.0;
  for (int i = 0; i < 600 && reached < 0.0; ++i) {
    l.step();
    if (l.c.applied_kbps() >= 40000) {
      reached = l.now_s();
    }
  }
  ASSERT_GE(reached, 0.0);
  EXPECT_LE(reached, 45.0) << "reached 40 Mbps at " << reached << " s";
}

// 種子不進塞車點記憶（wan_low_*、wan_trouble_*），也不出現 slow-low
TEST_F(VrAbrFastTest, WanSeedLeavesCongestionPointMemoryAndSlowLowAlone) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(20000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  c.tick(t);
  ASSERT_TRUE(c.seed_wan_capacity(13000, t));
  EXPECT_TRUE(c.remote_cut_pending());
  EXPECT_EQ(c.remote_ref_kbps(), 13000);
  for (int i = 0; i < 100; ++i) {
    t += 100ms;
    c.on_rtt(20, t);
    c.update_remote(20, t);
    for (int k = 0; k < 3; ++k) {
      c.on_owd(10020.0, t);
    }
    if (i % 5 == 4) {
      const int send = c.applied_kbps() * 6 / 5;
      c.on_rates(send, send, t, 72, 72);
      c.on_wan_loss(0.0, 500, t);
      c.on_wan_hitch(0, 500, t);
    }
    if (const auto r = c.tick(t)) {
      c.set_applied_kbps(*r, t);
    }
    EXPECT_NE(std::strcmp(c.ramp_limit_reason(t), "slow-low"), 0) << t.time_since_epoch().count();
  }
  EXPECT_EQ(c.wan_troubles(), 0);
  EXPECT_EQ(c.wan_trouble_kbps(), 0);
  EXPECT_EQ(c.wan_low_hits(), 0);
  EXPECT_EQ(c.wan_low_kbps(), 0);
  EXPECT_EQ(c.cuts(), 0);
}

// 換路（中繼→直連的 on_path_upgraded、既有 trouble_reset）或回到區網時，種子一併作廢
TEST_F(VrAbrFastTest, WanSeedIsInvalidatedOnPathChange) {
  auto t = t0;
  // 已套用的種子：換路後塞車點／停留時間清掉
  {
    fast::fast_controller_t c(150000);
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    ASSERT_TRUE(c.seed_wan_capacity(13000, t));
    const auto r = c.tick(t + 100ms);
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(c.applied_kbps(), 11700);
    ASSERT_EQ(c.remote_ref_kbps(), 13000);
    c.on_path_upgraded(t + 1s);
    EXPECT_EQ(c.remote_ref_kbps(), 0);
    EXPECT_EQ(c.remote_cut_at(), fast::steady::time_point {});
    EXPECT_EQ(c.last_capacity_cut_kbps(), 0);
  }
  // 還沒套用的種子 pending：換路時取消，不把舊路徑起始碼率套出去
  {
    fast::fast_controller_t c(150000);
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    ASSERT_TRUE(c.seed_wan_capacity(13000, t));
    ASSERT_TRUE(c.remote_cut_pending());
    c.on_path_upgraded(t + 10ms);
    EXPECT_FALSE(c.remote_cut_pending());
    EXPECT_EQ(c.remote_ref_kbps(), 0);
    EXPECT_FALSE(c.tick(t + 20ms).has_value());
    EXPECT_EQ(c.applied_kbps(), 20000);
    EXPECT_STRNE(c.last_reason(), "wan-seed");
  }
  // 回到區網（遠端→區網）也作廢；pending 一樣取消
  {
    fast::fast_controller_t c(150000);
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    ASSERT_TRUE(c.seed_wan_capacity(13000, t));
    ASSERT_TRUE(c.remote_cut_pending());
    c.update_remote(1, t + 10ms);
    ASSERT_FALSE(c.remote());
    EXPECT_FALSE(c.remote_cut_pending());
    EXPECT_EQ(c.remote_ref_kbps(), 0);
    EXPECT_FALSE(c.tick(t + 20ms).has_value());
    EXPECT_EQ(c.applied_kbps(), 20000);
  }
  // 已套用後回到區網：塞車點清掉，舊容量不再留給之後重新進外地規則
  {
    fast::fast_controller_t c(150000);
    c.set_far_peer(true);
    c.set_applied_kbps(20000);
    c.on_rtt(20, t);
    c.update_remote(20, t);
    c.tick(t);
    ASSERT_TRUE(c.seed_wan_capacity(13000, t));
    ASSERT_TRUE(c.tick(t + 100ms).has_value());
    c.update_remote(1, t + 1s);
    ASSERT_FALSE(c.remote());
    EXPECT_EQ(c.remote_ref_kbps(), 0);
    EXPECT_EQ(c.remote_cut_at(), fast::steady::time_point {});
  }
}

// 容量類降碼之後的碼率才是要存的值：controller getter 記下降後的目標，而不是降前或非容量刀
TEST_F(VrAbrFastTest, WanCapacityCutGetterKeepsThePostCutBitrate) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(20000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  c.tick(t);
  ASSERT_EQ(c.last_capacity_cut_kbps(), 0);
  wan_low_cut(c, t, 30000);
  ASSERT_GT(c.cuts(), 0);
  ASSERT_LT(c.applied_kbps(), 30000);
  EXPECT_EQ(c.last_capacity_cut_kbps(), c.applied_kbps());
  // 用這個 getter 存進種子記憶體，下一場拿到的就是降後的值
  vr::abr::wan_seed_store_t store;
  store.finish_session("client-a", vr::abr::wan_path_e::direct, 20, c.remote(), c.last_capacity_cut_kbps(), t);
  const auto got = store.take("client-a", vr::abr::wan_path_e::direct, 20, t + 1min);
  ASSERT_EQ(got.result, vr::abr::seed_take_e::ok);
  EXPECT_EQ(got.kbps, c.applied_kbps());
  EXPECT_LT(got.kbps, 30000);
}

// §VR-ABR-WAN-SEED：那一刀只是暫時的低谷、之後爬回去撐住了 → 留給下一場的是撐住的碼率，不是低谷。
// 剛降完就結束的場次還沒有新的穩定值，仍然用降後的值（降碼前留下的穩定值就是塞車的碼率，不可以拿來用）
TEST_F(VrAbrFastTest, WanSeedValueFollowsRecoveryAfterADip) {
  fast::fast_controller_t c(150000);
  auto t = t0;
  c.set_far_peer(true);
  c.set_applied_kbps(20000);
  c.set_cap_kbps(75000);
  c.on_rtt(20, t);
  c.update_remote(20, t);
  for (int i = 0; i < 40; ++i) {  // 降碼前先有 20 秒的穩定值
    c.tick(t);
    t += 500ms;
  }
  EXPECT_EQ(c.next_session_capacity_kbps(), 0);  // 沒塞過就不留
  wan_low_cut(c, t, 30000);
  const int dip = c.last_capacity_cut_kbps();
  ASSERT_GT(dip, 0);
  EXPECT_EQ(c.next_session_capacity_kbps(), dip);
  for (int i = 0; i < 240; ++i) {
    c.tick(t);
    t += 500ms;
  }
  ASSERT_GT(c.applied_kbps(), dip);
  EXPECT_GT(c.next_session_capacity_kbps(), dip);
  EXPECT_LE(c.next_session_capacity_kbps(), c.applied_kbps());
}
