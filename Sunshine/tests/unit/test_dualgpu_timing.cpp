/**
 * @file tests/unit/test_dualgpu_timing.cpp
 * @brief §VR-ARRIVAL-JITTER：雙顯卡驅動層分段計時累積器與相位集中度（tools/linux_vr/dualgpu/viple_layer_timing.h）。
 *
 * 參照 test_vr_dual_memtype.cpp 與 test_vr_dual_cadence.cpp 的寫法，只 include 受測標頭與標準函式庫／googletest。
 */
#include <gtest/gtest.h>

#ifdef _WIN32
  // 放在受測標頭之前：確認識別字不會撞到 Windows 標頭巨集（min／max／near／far 等）
  #include <windows.h>
#endif

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <tools/linux_vr/dualgpu/viple_layer_timing.h>

using viple_dual_timing::Accumulator;
using viple_dual_timing::FrameSample;
using viple_dual_timing::Summary;
using viple_dual_timing::format_pct;

TEST(DualGpuTiming, UniformIntervalAndPpmDrift) {
  Accumulator acc;
  // 144 Hz 加上 +350 ppm 微調，並穿插一個 2 倍週期漏格
  constexpr uint64_t kPeriodNs = 6'946'875ull;
  uint64_t t = 1'000'000'000ull;
  for (int i = 0; i < 120; ++i) {
    if (i > 0) {
      t += (i == 60) ? (2ull * kPeriodNs) : kPeriodNs;
    }
    FrameSample s {};
    s.t_claim = t;
    s.t_sub_a = t + 100'000ull;
    s.t_done_a = s.t_sub_a + 3'500'000ull;
    s.t_park_b = t + 200'000ull;
    s.t_sub_b = s.t_park_b + 800'000ull;
    s.t_done_b = s.t_sub_b + 4'200'000ull;
    s.t_seen_b = s.t_done_b + 50'000ull;
    acc.push(s);
  }
  const Summary sum = acc.take_summary();
  EXPECT_EQ(sum.n, 120u);
  EXPECT_FALSE(sum.capped);
  EXPECT_EQ(sum.a_claim_to_submit.p50_us, 100);
  EXPECT_EQ(sum.a_submit_to_done.p95_us, 3500);
  EXPECT_EQ(sum.b_claim_to_park.max_us, 200);
  EXPECT_EQ(sum.b_park_to_submit.p50_us, 800);
  EXPECT_EQ(sum.b_submit_to_done.p50_us, 4200);
  EXPECT_EQ(sum.b_done_to_seen.p50_us, 50);
  EXPECT_EQ(sum.pair_claim_to_both.p50_us, 5200);
  EXPECT_TRUE(sum.has_b_submit_phase);
  EXPECT_NEAR(sum.b_submit_phase_r, 1.0, 1e-6);
  EXPECT_EQ(sum.who_last_a, 0u);
  EXPECT_EQ(sum.who_last_b, 120u);
}

TEST(DualGpuTiming, KnownJitterAndPercentiles) {
  // 1) 相位交錯 0 與 period/4：101 筆（起終同相，50 筆 10 ms、50 筆 6 ms，中位數精確 8 ms）
  {
    Accumulator acc;
    constexpr uint64_t kPeriod = 8'000'000ull;
    for (int i = 0; i <= 100; ++i) {
      const uint64_t jitter = (i % 2 == 0) ? 0ull : (kPeriod / 4ull);
      FrameSample s {};
      s.t_sub_b = 100'000'000ull + static_cast<uint64_t>(i) * kPeriod + jitter;
      acc.push(s);
    }
    const Summary sum = acc.take_summary();
    EXPECT_TRUE(sum.has_b_submit_phase);
    EXPECT_NEAR(sum.b_submit_phase_r, std::hypot(51.0, 50.0) / 101.0, 1e-6);
  }

  // 2) 相位散在整個週期裡：集中度要低。落點用非線性的雜湊打散——等差的落點（包含乘上無理數取小數）等於另一個週期的格點，
  //    慢慢偏移和週期差一點點在這個算法裡是同一件事，都會被當成鎖定
  {
    Accumulator acc;
    constexpr uint64_t kPeriod = 8'000'000ull;
    for (int i = 0; i <= 1000; ++i) {
      uint32_t x = static_cast<uint32_t>(i) * 2654435761u;
      x ^= x >> 15;
      x *= 2246822519u;
      x ^= x >> 13;
      const uint64_t phase = kPeriod * static_cast<uint64_t>(x % 1000u) / 1000ull;
      FrameSample s {};
      s.t_sub_b = 100'000'000ull + static_cast<uint64_t>(i) * kPeriod + phase;
      acc.push(s);
    }
    const Summary sum = acc.take_summary();
    EXPECT_TRUE(sum.has_b_submit_phase);
    EXPECT_LT(sum.b_submit_phase_r, 0.3);
  }

  // 3) 鎖在格點上、但大多數間隔比真正的週期短萬分之七（少數幾個長的補回來）：中位數偏掉，整段除以中位數會多算一格
  {
    Accumulator acc;
    constexpr uint64_t kPeriod = 6'944'444ull;
    constexpr uint64_t kShort = kPeriod - kPeriod * 7ull / 10000ull;
    uint64_t t = 100'000'000ull;
    for (int i = 0; i <= 1440; ++i) {
      FrameSample s {};
      s.t_sub_b = t;
      acc.push(s);
      // 每 16 張有一個長的間隔把前面 15 個短的補回來，相位一直在格點附近
      t += (i % 16 == 15) ? (kPeriod + 15ull * (kPeriod - kShort)) : kShort;
    }
    const Summary sum = acc.take_summary();
    EXPECT_TRUE(sum.has_b_submit_phase);
    EXPECT_GT(sum.b_submit_phase_r, 0.99);
  }

  // 4) 鎖在格點上，但常有「一個長間隔後面跟兩個短的」（1.6、0.7、0.7 個週期）：逐個間隔四捨五入會多算一格
  {
    Accumulator acc;
    constexpr uint64_t kPeriod = 6'944'444ull;
    for (int i = 0; i <= 1440; ++i) {
      uint64_t off = 0ull;
      if (i % 120 == 60) {
        off = kPeriod * 6ull / 10ull;
      } else if (i % 120 == 61) {
        off = kPeriod * 3ull / 10ull;
      }
      FrameSample s {};
      s.t_sub_b = 100'000'000ull + static_cast<uint64_t>(i) * kPeriod + off;
      acc.push(s);
    }
    const Summary sum = acc.take_summary();
    EXPECT_TRUE(sum.has_b_submit_phase);
    EXPECT_GT(sum.b_submit_phase_r, 0.95);
  }

  // 3) 已知 100 筆不同耗時：nearest-rank p50=50、p95=95、max=100 (µs)
  {
    Accumulator acc;
    for (int i = 1; i <= 100; ++i) {
      FrameSample s {};
      s.t_claim = 1'000'000ull;
      s.t_sub_a = s.t_claim + static_cast<uint64_t>(i) * 1000ull;
      s.t_done_a = s.t_sub_a + 1'000'000ull;
      s.t_sub_b = s.t_claim + 10'000ull;
      s.t_done_b = s.t_sub_b + (i <= 30 ? 2'000'000ull : 500'000ull);
      acc.push(s);
    }
    const Summary sum = acc.take_summary();
    EXPECT_EQ(sum.a_claim_to_submit.p50_us, 50);
    EXPECT_EQ(sum.a_claim_to_submit.p95_us, 95);
    EXPECT_EQ(sum.a_claim_to_submit.max_us, 100);
    EXPECT_EQ(sum.who_last_a, 70u);
    EXPECT_EQ(sum.who_last_b, 30u);
  }
}

TEST(DualGpuTiming, MissingStagesFormatDash) {
  Accumulator acc;
  FrameSample s {};
  s.t_claim = 1'000'000ull;
  s.t_sub_a = 1'050'000ull;
  s.t_done_a = 4'050'000ull;
  s.t_park_b = 0;  // 模擬 OUT=local 無 g.park
  s.t_sub_b = 1'100'000ull;
  s.t_done_b = 5'100'000ull;
  s.t_seen_b = 0;  // 無法區分完成與看到時刻
  acc.push(s);

  const Summary sum = acc.take_summary();
  EXPECT_EQ(sum.n, 1u);
  EXPECT_EQ(sum.b_claim_to_park.count, 0u);
  EXPECT_EQ(sum.b_park_to_submit.count, 0u);
  EXPECT_EQ(sum.b_done_to_seen.count, 0u);
  EXPECT_FALSE(sum.has_b_submit_phase);

  char buf[32];
  format_pct(buf, sizeof buf, sum.b_claim_to_park);
  EXPECT_EQ(std::string(buf), "-");
  format_pct(buf, sizeof buf, sum.b_park_to_submit);
  EXPECT_EQ(std::string(buf), "-");
  format_pct(buf, sizeof buf, sum.b_done_to_seen);
  EXPECT_EQ(std::string(buf), "-");
  format_pct(buf, sizeof buf, sum.pair_claim_to_both);
  EXPECT_EQ(std::string(buf), "4100/4100/4100");
}

TEST(DualGpuTiming, CapAt2048Samples) {
  Accumulator acc;
  constexpr std::size_t kCap = Accumulator::kMaxSamples;
  for (std::size_t i = 0; i < kCap; ++i) {
    FrameSample s {};
    s.t_claim = 1'000'000ull + i * 7'000'000ull;
    s.t_sub_a = s.t_claim + 100'000ull;
    s.t_done_a = s.t_sub_a + 1'000'000ull;
    s.t_sub_b = s.t_claim + 150'000ull;
    s.t_done_b = s.t_sub_b + 2'000'000ull;
    acc.push(s);
  }
  EXPECT_EQ(acc.size(), kCap);
  EXPECT_FALSE(acc.capped());

  // 滿了之後塞入超大值，必須被忽略且標記 capped
  FrameSample huge {};
  huge.t_claim = 100'000'000'000ull;
  huge.t_sub_a = huge.t_claim + 500'000'000ull;
  huge.t_done_a = huge.t_sub_a + 500'000'000ull;
  huge.t_sub_b = huge.t_claim + 500'000'000ull;
  huge.t_done_b = huge.t_sub_b + 500'000'000ull;
  acc.push(huge);
  EXPECT_EQ(acc.size(), kCap);
  EXPECT_TRUE(acc.capped());

  const Summary sum = acc.take_summary();
  EXPECT_EQ(sum.n, kCap);
  EXPECT_TRUE(sum.capped);
  EXPECT_EQ(sum.a_claim_to_submit.max_us, 100);
  EXPECT_EQ(sum.b_submit_to_done.max_us, 2000);
}

TEST(DualGpuTiming, EmptyWindow) {
  Accumulator acc;
  const Summary sum = acc.take_summary();
  EXPECT_EQ(sum.n, 0u);
  EXPECT_FALSE(sum.capped);
  EXPECT_FALSE(sum.has_b_submit_phase);
  EXPECT_EQ(sum.a_claim_to_submit.count, 0u);
  EXPECT_EQ(sum.b_done_to_seen.count, 0u);
  EXPECT_EQ(sum.pair_claim_to_both.count, 0u);
  EXPECT_EQ(sum.who_last_a, 0u);
  EXPECT_EQ(sum.who_last_b, 0u);
}

TEST(DualGpuTiming, TakeSummaryClearsState) {
  Accumulator acc;
  for (std::size_t i = 0; i < Accumulator::kMaxSamples + 1u; ++i) {
    FrameSample s {};
    s.t_claim = 1'000'000ull + i * 7'000'000ull;
    s.t_sub_b = s.t_claim + 100'000ull;
    acc.push(s);
  }
  ASSERT_TRUE(acc.capped());
  const Summary first = acc.take_summary();
  EXPECT_EQ(first.n, Accumulator::kMaxSamples);
  EXPECT_TRUE(first.capped);

  EXPECT_EQ(acc.size(), 0u);
  EXPECT_FALSE(acc.capped());

  const Summary empty = acc.take_summary();
  EXPECT_EQ(empty.n, 0u);
  EXPECT_FALSE(empty.capped);

  // 新視窗就算時間跳很遠，也不可受舊視窗影響
  constexpr uint64_t kJump = 1'000'000'000'000ull;
  for (int i = 0; i < 4; ++i) {
    FrameSample s {};
    s.t_claim = kJump + static_cast<uint64_t>(i) * 7'000'000ull;
    s.t_sub_a = s.t_claim + 25'000ull;
    s.t_sub_b = s.t_claim + 50'000ull;
    acc.push(s);
  }
  const Summary next = acc.take_summary();
  EXPECT_EQ(next.n, 4u);
  EXPECT_FALSE(next.capped);
  EXPECT_EQ(next.a_claim_to_submit.p50_us, 25);
  EXPECT_TRUE(next.has_b_submit_phase);
  EXPECT_NEAR(next.b_submit_phase_r, 1.0, 1e-6);
}

TEST(DualGpuTiming, LargeTimestampAndClockGuard) {
  Accumulator acc;
  constexpr uint64_t kBaseNs = 1'000'000'000'000'000ull;
  constexpr uint64_t kPeriod = 8'000'000ull;
  for (int i = 0; i < 64; ++i) {
    FrameSample s {};
    s.t_claim = kBaseNs + static_cast<uint64_t>(i) * kPeriod;
    // end < start 應夾為 0，不可下溢
    s.t_sub_a = s.t_claim - 10'000ull;
    s.t_sub_b = s.t_claim + 200'000ull;
    s.t_done_b = s.t_sub_b + 3'000'000ull;
    acc.push(s);
  }
  const Summary sum = acc.take_summary();
  EXPECT_EQ(sum.n, 64u);
  EXPECT_EQ(sum.a_claim_to_submit.max_us, 0);
  EXPECT_EQ(sum.b_submit_to_done.p50_us, 3000);
  EXPECT_TRUE(sum.has_b_submit_phase);
  EXPECT_NEAR(sum.b_submit_phase_r, 1.0, 1e-6);
}
