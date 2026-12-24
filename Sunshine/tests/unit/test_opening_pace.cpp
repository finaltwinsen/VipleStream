/**
 * @file tests/unit/test_opening_pace.cpp
 * @brief §PACE-2D 開場：第一張影像分散送出的判斷、速度與 60 ms 上限（src/opening_pace.h）。
 */
#include "../tests_common.h"

#include <src/opening_pace.h>

namespace op = opening_pace;

TEST(OpeningPace, SpreadsOnlyRemoteOpeningFrameWithoutPathInfo) {
  EXPECT_TRUE(op::should_spread(true, true, false, 37));
  EXPECT_FALSE(op::should_spread(false, true, false, 37));  // 不是開場第一張
  EXPECT_FALSE(op::should_spread(true, false, false, 37));  // 區網不減速
  EXPECT_FALSE(op::should_spread(true, true, true, 37));    // 已經有路徑資訊
  EXPECT_FALSE(op::should_spread(true, true, false, 1));    // 一個封包沒什麼好分散
  EXPECT_FALSE(op::should_spread(true, true, false, 0));
}

TEST(OpeningPace, SpreadIsCappedAtSixtyMilliseconds) {
  EXPECT_EQ(op::spread_us(0), 0);
  EXPECT_EQ(op::spread_us(1), 0);
  EXPECT_EQ(op::spread_us(2), 2000);
  EXPECT_EQ(op::spread_us(37), 37000);
  EXPECT_EQ(op::spread_us(59), 59000);
  EXPECT_EQ(op::spread_us(60), 60000);
  EXPECT_EQ(op::spread_us(61), 60000);
  EXPECT_EQ(op::spread_us(400), 60000);
}

TEST(OpeningPace, RateFinishesTheFirstFrameWithinTheLimit) {
  // 37 包的 IDR：1 包／ms，約 37 ms 送完
  EXPECT_EQ(op::packets_per_ms(37, op::spread_us(37), 96), 1u);
  EXPECT_EQ(op::duration_ms(37, 1), 37);
  EXPECT_LE(op::duration_ms(37, op::packets_per_ms(37, op::spread_us(37), 96)), 60);

  // 100 包：2 包／ms，50 ms
  EXPECT_EQ(op::packets_per_ms(100, op::spread_us(100), 96), 2u);
  EXPECT_LE(op::duration_ms(100, 2), 60);

  // 很大的開場幀也一定不超過 60 ms（在線速夠的前提下）
  for (const int packets : {61, 100, 180, 400, 1000, 2000}) {
    const auto rate = op::packets_per_ms(packets, op::spread_us(packets), 96);
    EXPECT_GE(rate, 1u) << packets;
    EXPECT_LE(op::duration_ms(packets, rate), 60) << packets;
  }

  // 不超過原本的線速，也不低於 1 包／ms
  EXPECT_EQ(op::packets_per_ms(100, 1000, 3), 3u);
  EXPECT_EQ(op::packets_per_ms(100, 0, 96), 96u);
  EXPECT_EQ(op::packets_per_ms(0, 4000, 96), 96u);
  EXPECT_EQ(op::packets_per_ms(1, 60000, 96), 1u);
  EXPECT_EQ(op::duration_ms(0, 1), 0);
  EXPECT_EQ(op::duration_ms(10, 0), 0);
}
