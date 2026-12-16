/**
 * @file tests/unit/test_qsv_rebuild_policy.cpp
 * @brief §QSV-ABR：QuickSync 碼率重建時機。
 */
#include <src/qsv_rebuild_policy.h>

#include <gtest/gtest.h>

using video::qsv_rebuild::due;

TEST(QsvRebuildPolicy, NothingPendingOrTooYoung) {
  EXPECT_FALSE(due(10000, 0, 60000));
  EXPECT_FALSE(due(10000, 5000, 1999));
  EXPECT_FALSE(due(10000, 30000, 1999));
}

TEST(QsvRebuildPolicy, CutAppliesAfterMinAge) {
  EXPECT_TRUE(due(17000, 8500, 2000));
  EXPECT_TRUE(due(17000, 16000, 2000));
}

TEST(QsvRebuildPolicy, SmallRampWaitsForSettle) {
  EXPECT_FALSE(due(1500, 2349, 2000));
  EXPECT_FALSE(due(1500, 2999, 9999));
  EXPECT_TRUE(due(1500, 2349, 10000));
}

TEST(QsvRebuildPolicy, BigRampAppliesAfterMinAge) {
  EXPECT_TRUE(due(1500, 3000, 2000));
  EXPECT_TRUE(due(1500, 17000, 2000));
}

// 12-16 的實例：1.5 Mbps 起、每 1.5 秒加 850 kbps 回到 17 Mbps，重建次數要在 5 次以內（原本每一步都重建，約 18 次）
TEST(QsvRebuildPolicy, RampFromFloorRebuildsFewTimes) {
  int current = 1500, target = 1500, rebuilds = 0;
  long age = 0;
  for (long t = 0; t <= 60000; t += 100) {
    if (t % 1500 == 0 && target < 17000) {
      target = target + 850 > 17000 ? 17000 : target + 850;
    }
    const int pending = (target > current + current / 10) ? target : 0;
    if (due(current, pending, age)) {
      current = pending;
      age = 0;
      ++rebuilds;
    } else {
      age += 100;
    }
  }
  EXPECT_EQ(current, 17000);
  EXPECT_LE(rebuilds, 5);
  EXPECT_GE(rebuilds, 3);
}
