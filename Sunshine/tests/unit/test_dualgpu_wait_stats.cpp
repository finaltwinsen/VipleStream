/**
 * @file tests/unit/test_dualgpu_wait_stats.cpp
 * @brief 雙顯卡驅動層第二張卡錄製佇列的每幀等待統計（tools/linux_vr/dualgpu/viple_layer_wait_stats.h）。
 */
#include <cstring>
#include <gtest/gtest.h>
#include <tools/linux_vr/dualgpu/viple_layer_wait_stats.h>

using viple_dual_wait::FrameWaits;
using viple_dual_wait::Summary;
using viple_dual_wait::format_tail;
using viple_dual_wait::kOverWaitNs;

TEST(DualGpuWaitStats, NoFramesIsZero) {
  const FrameWaits w;
  const Summary s = w.summary();
  EXPECT_EQ(s.frames, 0u);
  EXPECT_EQ(s.over_frames, 0u);
  EXPECT_EQ(s.total_ns, 0u);
  EXPECT_DOUBLE_EQ(s.avg_ms, 0.0);
  EXPECT_DOUBLE_EQ(s.over_pct, 0.0);
}

TEST(DualGpuWaitStats, SumsWaitPerFrameAndClassifiesStrictlyOver100us) {
  FrameWaits w;
  // 第 1 幀：剛好 0.1 ms，不算「超過」
  w.add(60000);
  w.add(40000);
  w.end_frame();
  // 第 2 幀：多 1 ns，算超過
  w.add(100000);
  w.add(1);
  w.end_frame();
  // 第 3 幀：沒有任何等待也要算一幀
  w.end_frame();
  // 第 4 幀：單筆超過
  w.add(250000);
  w.end_frame();
  const Summary s = w.summary();
  EXPECT_EQ(s.frames, 4u);
  EXPECT_EQ(s.over_frames, 2u);
  EXPECT_EQ(s.total_ns, 60000u + 40000u + 100001u + 250000u);
  EXPECT_NEAR(s.avg_ms, 0.11250025, 1e-9);
  EXPECT_NEAR(s.over_pct, 50.0, 1e-9);
}

TEST(DualGpuWaitStats, BoundaryIsOneHundredMicroseconds) {
  EXPECT_EQ(kOverWaitNs, 100000u);
  FrameWaits w;
  w.add(kOverWaitNs);
  w.end_frame();
  EXPECT_EQ(w.summary().over_frames, 0u);
  w.add(kOverWaitNs + 1);
  w.end_frame();
  EXPECT_EQ(w.summary().over_frames, 1u);
}

TEST(DualGpuWaitStats, FormatTailAppendsBothFields) {
  FrameWaits w;
  w.add(50000);
  w.end_frame();
  w.add(150000);
  w.end_frame();
  char buf[96];
  const int n = format_tail(buf, sizeof buf, w);
  ASSERT_GT(n, 0);
  EXPECT_STREQ(buf, " avg_frame_wait_ms=0.100 over_100us_pct=50.0");
  EXPECT_EQ(static_cast<std::size_t>(n), std::strlen(buf));
}
