/**
 * @file tests/unit/test_rtp_video_clock.cpp
 * @brief §RTP-MONO：平面影像的 RTP 時間戳只往前走。
 */
#include "../tests_common.h"

#include <src/rtp_video_clock.h>

using namespace std::chrono_literals;

// 一般情況就是原本的換算（四捨五入到 1/90000 秒）
TEST(RtpVideoClock, KeepsTheCaptureTime) {
  rtp_video::clock_t c;
  EXPECT_EQ(c.stamp(1, 0ns), 0u);
  EXPECT_EQ(c.stamp(2, 1s), 90000u);
  EXPECT_EQ(c.stamp(3, 1s + 16667us), 91500u);
}

// 重複送的那一張用了比較晚的時刻，下一張真畫面不倒退也不相同；再下一張回到自己的時刻
TEST(RtpVideoClock, NeverGoesBackOrRepeats) {
  rtp_video::clock_t c;
  EXPECT_EQ(c.stamp(1, 100ms), 9000u);
  EXPECT_EQ(c.stamp(2, 120ms), 10800u);
  EXPECT_EQ(c.stamp(3, 116ms), 10801u);
  EXPECT_EQ(c.stamp(4, 116ms), 10802u);
  EXPECT_EQ(c.stamp(5, 133ms), 11970u);
}

// 同一幀的每個 FEC 區塊時間戳相同
TEST(RtpVideoClock, SameFrameSameStamp) {
  rtp_video::clock_t c;
  const auto a = c.stamp(7, 50ms);
  EXPECT_EQ(c.stamp(7, 50ms), a);
  EXPECT_EQ(c.stamp(7, 70ms), a);
}

// 32 位元繞回（約 13 小時 15 分）之後照樣往前
TEST(RtpVideoClock, WrapsLikeTheWireField) {
  rtp_video::clock_t c;
  const auto wrap = std::chrono::duration_cast<std::chrono::nanoseconds>(rtp_video::clock_t::ticks {std::int64_t {1} << 32});
  EXPECT_EQ(c.stamp(1, wrap - 1ms), 4294967206u);
  EXPECT_EQ(c.stamp(2, wrap + 1ms), 90u);
  EXPECT_EQ(c.stamp(3, wrap), 91u);
}
