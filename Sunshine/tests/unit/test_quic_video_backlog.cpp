/**
 * @file tests/unit/test_quic_video_backlog.cpp
 * @brief §Q-STALE-RATE：QUIC 影像佇列的丟棄門檻照產出速率換算。
 */
#include "../tests_common.h"

#include <src/quic_video_backlog.h>

namespace {
  // 每張 per_frame 個、60 fps，跑 seconds 秒；回傳結束的時刻
  std::uint64_t feed(quic_video_backlog::limits_t &l, std::int64_t per_frame, double seconds, std::uint64_t now) {
    for (int i = 0; i < static_cast<int>(seconds * 60); ++i) {
      l.on_batch(per_frame, now);
      now += 16667;
    }
    return now;
  }
}  // namespace

TEST(QuicVideoBacklogTest, LowBitrateKeepsTheOldLimits) {
  quic_video_backlog::limits_t l;
  EXPECT_EQ(l.blocked(), 60);
  EXPECT_EQ(l.starved(), 240);
  feed(l, 8, 2, 1000000);  // 480/s
  EXPECT_EQ(l.blocked(), 60);
  EXPECT_EQ(l.starved(), 240);
}

TEST(QuicVideoBacklogTest, HighBitrateHoldsSeveralFrames) {
  quic_video_backlog::limits_t l;
  feed(l, 88, 2, 1000000);  // 5280/s：40 Mbps 加補償
  EXPECT_NEAR(static_cast<double>(l.blocked()), 528.0, 60.0);
  EXPECT_NEAR(static_cast<double>(l.starved()), 1056.0, 120.0);
  EXPECT_GE(l.blocked(), 88 * 5);
}

TEST(QuicVideoBacklogTest, FollowsUpAtOnceAndDownSlowly) {
  quic_video_backlog::limits_t l;
  auto now = feed(l, 88, 1, 1000000);
  const auto high = l.blocked();
  now = feed(l, 2, 0.25, now);
  EXPECT_GT(l.blocked(), high / 2);
  now = feed(l, 2, 5, now);
  EXPECT_EQ(l.blocked(), 60);
  feed(l, 88, 0.5, now);
  EXPECT_NEAR(static_cast<double>(l.blocked()), static_cast<double>(high), 80.0);
}

TEST(QuicVideoBacklogTest, ClockGoingBackDoesNotBlowUp) {
  quic_video_backlog::limits_t l;
  l.on_batch(1000, 5000000);
  l.on_batch(10, 1000000);
  l.on_batch(10, 1300000);
  EXPECT_EQ(l.blocked(), 60);
}
