/**
 * @file tests/unit/test_dualgpu_stats.cpp
 * @brief §REVIEW-1224 P9-8：雙顯卡驅動層的每幀統計只留最近一段（tools/linux_vr/dualgpu/viple_layer_stats.h）。
 */
#include <cstddef>
#include <gtest/gtest.h>
#include <tools/linux_vr/dualgpu/viple_layer_stats.h>
#include <vector>

using namespace viple_dual_stats;

// 90 Hz 玩兩小時的張數：陣列與它佔的記憶體都不可以跟著長
TEST(DualGpuStats, TwoHoursStayBounded) {
  constexpr std::size_t kFrames = 90 * 2 * 3600;
  std::vector<double> v;
  for (std::size_t i = 0; i < kFrames; ++i) {
    keep_recent(v, static_cast<double>(i));
    ASSERT_LE(v.size(), kMaxRecent);
  }
  EXPECT_GE(v.size(), kMaxRecent / 2);
  EXPECT_LE(v.capacity(), 2 * kMaxRecent);
}

// 留下來的是最新的、連續的、順序不變
TEST(DualGpuStats, KeepsTheNewestInOrder) {
  std::vector<double> v;
  constexpr std::size_t kFrames = 3 * kMaxRecent + 7;
  for (std::size_t i = 0; i < kFrames; ++i) {
    keep_recent(v, static_cast<double>(i));
  }
  ASSERT_FALSE(v.empty());
  EXPECT_EQ(v.back(), static_cast<double>(kFrames - 1));
  for (std::size_t i = 1; i < v.size(); ++i) {
    ASSERT_EQ(v[i], v[i - 1] + 1.0);
  }
}

// 短場次（沒滿）一筆都不少
TEST(DualGpuStats, ShortSessionKeepsEverything) {
  std::vector<double> v;
  for (std::size_t i = 0; i < kMaxRecent; ++i) {
    keep_recent(v, static_cast<double>(i));
  }
  EXPECT_EQ(v.size(), kMaxRecent);
  EXPECT_EQ(v.front(), 0.0);
}
