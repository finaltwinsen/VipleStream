/**
 * @file tests/unit/test_vr_dual_cadence.cpp
 * @brief VipleStream 2.0 §VR-ARRIVAL-JITTER：雙顯卡主機出幀節奏與相位抖動累積器
 *        （src/vr/vr_dual_cadence.h）。
 *
 * 只 include 受測標頭與標準函式庫／googletest（不 include ../tests_common.h），
 * 可脫離整個 server 單獨編譯執行（-Wall -Wextra -Wshadow -Wconversion -Werror）。
 */
#include <gtest/gtest.h>

#ifdef _WIN32
  // 放在受測標頭之前：確認識別字不會撞到 Windows 標頭的巨集（min／max／near／far……）
  #include <windows.h>
#endif

#include <cmath>
#include <cstdint>
#include <limits>
#include <src/vr/vr_dual_cadence.h>

using vr::dual_cadence::accumulator_t;
using vr::dual_cadence::summary_t;

namespace {
  constexpr int64_t kPeriod144Ns = 6'944'444;  // 144 Hz（約 6944 µs）
  constexpr int64_t kSubToRdyNs = 5'200'000;   // 5200 µs
  constexpr int64_t kRdyToDoneNs = 4'700'000;  // 4700 µs
}  // namespace

TEST(VrDualCadence, UniformInterval) {
  accumulator_t acc;
  constexpr int kFrames = 100;
  for (int i = 0; i < kFrames; ++i) {
    const int64_t sub = 1'000'000'000LL + static_cast<int64_t>(i) * kPeriod144Ns;
    const int64_t rdy = sub + kSubToRdyNs;
    const int64_t don = rdy + kRdyToDoneNs;
    acc.push(sub, rdy, don, kPeriod144Ns);
  }
  EXPECT_EQ(acc.size(), static_cast<std::size_t>(kFrames));
  EXPECT_FALSE(acc.capped());

  const summary_t s = acc.take_summary();
  EXPECT_EQ(s.n, static_cast<std::size_t>(kFrames));
  EXPECT_FALSE(s.capped);

  EXPECT_EQ(s.interval_submit.p50_us, 6944);
  EXPECT_EQ(s.interval_submit.p95_us, 6944);
  EXPECT_EQ(s.interval_submit.max_us, 6944);
  EXPECT_EQ(s.interval_ready.p50_us, 6944);
  EXPECT_EQ(s.interval_ready.p95_us, 6944);
  EXPECT_EQ(s.interval_ready.max_us, 6944);
  EXPECT_EQ(s.interval_done.p50_us, 6944);
  EXPECT_EQ(s.interval_done.p95_us, 6944);
  EXPECT_EQ(s.interval_done.max_us, 6944);

  EXPECT_NEAR(s.phase_r_submit, 1.0, 1e-6);
  EXPECT_NEAR(s.phase_r_ready, 1.0, 1e-6);
  EXPECT_NEAR(s.phase_r_done, 1.0, 1e-6);

  EXPECT_EQ(s.submit_to_ready.p50_us, 5200);
  EXPECT_EQ(s.submit_to_ready.p95_us, 5200);
  EXPECT_EQ(s.submit_to_ready.max_us, 5200);
  EXPECT_EQ(s.ready_to_done.p50_us, 4700);
  EXPECT_EQ(s.ready_to_done.p95_us, 4700);
  EXPECT_EQ(s.ready_to_done.max_us, 4700);

  EXPECT_EQ(s.gaps, 0u);
  EXPECT_EQ(s.gap_max_us, 0);
}

TEST(VrDualCadence, KnownJitterLowersPhaseRAndMatchesP95) {
  // 1) 相位交錯在 0 與 period/4：平均單位向量長度應為 sqrt(0.5) ≈ 0.7071
  {
    accumulator_t acc;
    constexpr int64_t kPeriod = 8'000'000;  // 8000 µs，整除 4 沒有捨入誤差
    // 101 筆：頭尾都落在沒有偏移的那一格，視窗實測的平均週期剛好等於名目值
    for (int i = 0; i < 101; ++i) {
      const int64_t jitter = (i % 2 == 0) ? 0 : (kPeriod / 4);
      const int64_t sub = 100'000'000LL + static_cast<int64_t>(i) * kPeriod + jitter;
      const int64_t rdy = sub + 4'000'000;
      const int64_t don = rdy + 3'000'000;
      acc.push(sub, rdy, don, kPeriod);
    }
    const summary_t s = acc.take_summary();
    EXPECT_EQ(s.n, 101u);
    EXPECT_NEAR(s.phase_r_submit, std::sqrt(0.5), 0.01);
    EXPECT_NEAR(s.phase_r_ready, std::sqrt(0.5), 0.01);
    EXPECT_NEAR(s.phase_r_done, std::sqrt(0.5), 0.01);
  }

  // 2) 相位不規則地散在整個週期（偏移量是 0～79 的一個排列，不是一路遞增）：R 應接近 0
  {
    accumulator_t acc;
    constexpr int64_t kPeriod = 8'000'000;
    constexpr int kN = 81;  // 第 0 與第 80 筆的偏移都是 0
    for (int i = 0; i < kN; ++i) {
      const int64_t off = (static_cast<int64_t>((i * 37) % 80) * kPeriod) / 80;
      const int64_t sub = 100'000'000LL + static_cast<int64_t>(i) * kPeriod + off;
      acc.push(sub, sub + 2'000'000, sub + 4'000'000, kPeriod);
    }
    const summary_t s = acc.take_summary();
    EXPECT_LT(s.phase_r_submit, 0.05);
    EXPECT_LT(s.phase_r_ready, 0.05);
    EXPECT_LT(s.phase_r_done, 0.05);
  }

  // 2b) 實際週期比名目值長 200 ppm、沒有抖動（相位鎖定在調整週期）：1440 筆會漂掉 0.29 個週期，
  //     用名目週期取餘數會算出 0.87；改用視窗實測的平均週期後應該是 1
  {
    accumulator_t acc;
    constexpr int64_t kNominal = 6'944'444;
    constexpr int64_t kActual = kNominal + kNominal / 5000;
    for (int i = 0; i < 1440; ++i) {
      const int64_t sub = 100'000'000LL + static_cast<int64_t>(i) * kActual;
      acc.push(sub, sub + 2'000'000, sub + 4'000'000, kNominal);
    }
    const summary_t s = acc.take_summary();
    EXPECT_GT(s.phase_r_submit, 0.999);
    EXPECT_GT(s.phase_r_ready, 0.999);
    EXPECT_GT(s.phase_r_done, 0.999);
  }

  // 3) 已知 100 個間隔：前 90 個 7000 µs，第 91~95 個 8000 µs，第 96~99 個 9000 µs，第 100 個 10000 µs
  //    nearest-rank：p50＝第 50 小（7000）、p95＝第 95 小（8000）、max＝10000
  {
    accumulator_t acc;
    constexpr int64_t kPeriod = 7'000'000;
    int64_t t = 1'000'000'000LL;
    acc.push(t, t + 5'000'000, t + 9'000'000, kPeriod);
    for (int i = 1; i <= 100; ++i) {
      int64_t dt_us = 7000;
      if (i >= 91 && i <= 95) {
        dt_us = 8000;
      } else if (i >= 96 && i <= 99) {
        dt_us = 9000;
      } else if (i == 100) {
        dt_us = 10000;
      }
      t += dt_us * 1000;
      const int64_t sr_us = (i <= 50) ? 5000 : (i <= 94 ? 6000 : 7500);
      const int64_t rd_us = (i <= 50) ? 4000 : (i <= 94 ? 4500 : 5500);
      acc.push(t, t + sr_us * 1000, t + (sr_us + rd_us) * 1000, kPeriod);
    }
    const summary_t s = acc.take_summary();
    EXPECT_EQ(s.n, 101u);
    EXPECT_EQ(s.interval_submit.p50_us, 7000);
    EXPECT_EQ(s.interval_submit.p95_us, 8000);
    EXPECT_EQ(s.interval_submit.max_us, 10000);
    EXPECT_EQ(s.submit_to_ready.p50_us, 5000);
    EXPECT_EQ(s.submit_to_ready.p95_us, 7500);
    EXPECT_EQ(s.submit_to_ready.max_us, 7500);
    EXPECT_EQ(s.ready_to_done.p50_us, 4000);
    EXPECT_EQ(s.ready_to_done.p95_us, 5500);
    EXPECT_EQ(s.ready_to_done.max_us, 5500);
    EXPECT_EQ(s.gaps, 0u);  // 10000 µs ≤ 1.5 × 7000 µs（10500 µs）
  }
}

TEST(VrDualCadence, ThreePeriodGapAndBoundary) {
  // 單一 3 個週期漏格
  {
    accumulator_t acc;
    int64_t t = 1'000'000'000LL;
    for (int i = 0; i < 10; ++i) {
      if (i == 5) {
        t += 3 * kPeriod144Ns;
      } else if (i > 0) {
        t += kPeriod144Ns;
      }
      acc.push(t, t + kSubToRdyNs, t + kSubToRdyNs + kRdyToDoneNs, kPeriod144Ns);
    }
    const summary_t s = acc.take_summary();
    EXPECT_EQ(s.gaps, 1u);
    EXPECT_EQ(s.gap_max_us, 20833);
    EXPECT_EQ(s.interval_done.max_us, 20833);
  }

  // 邊界：剛好 1.5 個週期不算漏格，多 1 ns 才算；多個漏格取最大值
  {
    accumulator_t acc;
    constexpr int64_t kExactHalf = kPeriod144Ns + kPeriod144Ns / 2;  // 10'416'666 ns
    int64_t t = 1'000'000'000LL;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
    t += kExactHalf;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
    t += kExactHalf + 1;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
    t += 4 * kPeriod144Ns;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
    const summary_t s = acc.take_summary();
    EXPECT_EQ(s.gaps, 2u);
    EXPECT_EQ(s.gap_max_us, 27778);  // round(4 * 6944444 / 1000)
  }
}

TEST(VrDualCadence, SampleCapStopsAtLimit) {
  accumulator_t acc;
  constexpr std::size_t kCap = accumulator_t::kMaxSamples;
  int64_t t = 1'000'000'000LL;
  for (std::size_t i = 0; i < kCap; ++i) {
    t += kPeriod144Ns;
    acc.push(t, t + kSubToRdyNs, t + kSubToRdyNs + kRdyToDoneNs, kPeriod144Ns);
  }
  EXPECT_EQ(acc.size(), kCap);
  EXPECT_FALSE(acc.capped());

  // 超過上限後插入超大漏格，必須被忽略且標記 capped
  t += 100 * kPeriod144Ns;
  acc.push(t, t + kSubToRdyNs, t + kSubToRdyNs + kRdyToDoneNs, kPeriod144Ns);
  EXPECT_EQ(acc.size(), kCap);
  EXPECT_TRUE(acc.capped());

  const summary_t s = acc.take_summary();
  EXPECT_EQ(s.n, kCap);
  EXPECT_TRUE(s.capped);
  EXPECT_EQ(s.gaps, 0u);
  EXPECT_EQ(s.gap_max_us, 0);
}

TEST(VrDualCadence, InvalidInputsSkipped) {
  accumulator_t acc;
  acc.push(1000, 2000, 3000, 0);
  acc.push(1000, 2000, 3000, -100);
  acc.push(0, 2000, 3000, kPeriod144Ns);
  acc.push(-1, 2000, 3000, kPeriod144Ns);
  acc.push(1000, 0, 3000, kPeriod144Ns);
  acc.push(1000, -5, 3000, kPeriod144Ns);
  acc.push(1000, 2000, 0, kPeriod144Ns);
  acc.push(1000, 2000, -9, kPeriod144Ns);
  EXPECT_EQ(acc.size(), 0u);
  EXPECT_FALSE(acc.capped());

  // 單筆有效樣本：不當機、間隔與漏格為 0
  acc.push(1'000'000, 2'000'000, 3'000'000, kPeriod144Ns);
  const summary_t single = acc.take_summary();
  EXPECT_EQ(single.n, 1u);
  EXPECT_EQ(single.interval_submit.p50_us, 0);
  EXPECT_EQ(single.interval_ready.p50_us, 0);
  EXPECT_EQ(single.interval_done.p50_us, 0);
  EXPECT_EQ(single.submit_to_ready.p50_us, 1000);
  EXPECT_EQ(single.ready_to_done.p50_us, 1000);
  EXPECT_NEAR(single.phase_r_submit, 1.0, 1e-6);
  EXPECT_EQ(single.gaps, 0u);
  EXPECT_EQ(single.gap_max_us, 0);

  // 塞滿上限後再餵無效輸入，不可設 capped
  int64_t t = 1'000'000'000LL;
  for (std::size_t i = 0; i < accumulator_t::kMaxSamples; ++i) {
    t += kPeriod144Ns;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
  }
  acc.push(0, 2'000'000, 3'000'000, kPeriod144Ns);
  acc.push(1'000'000, 2'000'000, 3'000'000, 0);
  EXPECT_FALSE(acc.capped());
}

TEST(VrDualCadence, TakeSummaryClearsState) {
  accumulator_t acc;
  int64_t t = 1'000'000'000LL;
  for (std::size_t i = 0; i < accumulator_t::kMaxSamples + 1; ++i) {
    t += kPeriod144Ns;
    acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
  }
  ASSERT_TRUE(acc.capped());
  const summary_t first = acc.take_summary();
  EXPECT_EQ(first.n, accumulator_t::kMaxSamples);
  EXPECT_TRUE(first.capped);

  EXPECT_EQ(acc.size(), 0u);
  EXPECT_FALSE(acc.capped());

  const summary_t empty = acc.take_summary();
  EXPECT_EQ(empty.n, 0u);
  EXPECT_FALSE(empty.capped);
  EXPECT_EQ(empty.gaps, 0u);
  EXPECT_EQ(empty.gap_max_us, 0);
  EXPECT_DOUBLE_EQ(empty.phase_r_done, 0.0);

  // 新視窗就算時間跳很遠，也不可跟已清空的舊視窗比出假漏格
  t += 1'000'000'000'000LL;
  acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
  t += kPeriod144Ns;
  acc.push(t, t + 1'000'000, t + 2'000'000, kPeriod144Ns);
  const summary_t next = acc.take_summary();
  EXPECT_EQ(next.n, 2u);
  EXPECT_EQ(next.gaps, 0u);
  EXPECT_EQ(next.gap_max_us, 0);
}

TEST(VrDualCadence, LargeTimestampPrecision) {
  accumulator_t acc;
  constexpr int64_t kBaseNs = 1'000'000'000'000'000LL;  // 10^15 ns
  constexpr int64_t kPeriod = 8'000'000;
  for (int i = 0; i < 64; ++i) {
    const int64_t sub = kBaseNs + static_cast<int64_t>(i) * kPeriod;
    acc.push(sub, sub + 3'000'000, sub + 6'000'000, kPeriod);
  }
  const summary_t s = acc.take_summary();
  EXPECT_EQ(s.n, 64u);
  EXPECT_NEAR(s.phase_r_submit, 1.0, 1e-6);
  EXPECT_NEAR(s.phase_r_ready, 1.0, 1e-6);
  EXPECT_NEAR(s.phase_r_done, 1.0, 1e-6);
}
