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

TEST(QuicVideoBacklogTest, GraceIsBounded) {
  quic_video_backlog::limits_t l;
  EXPECT_EQ(l.grace_cap(), 360);
  feed(l, 88, 2, 1000000);  // 5280/s
  EXPECT_NEAR(static_cast<double>(l.grace_cap()), 1584.0, 180.0);
  EXPECT_GT(l.grace_cap(), l.starved());
}

namespace {
  struct node_t {
    node_t *next_misc_frame = nullptr;
    node_t *previous_misc_frame = nullptr;
    char kind = 0;
  };

  /// 照字串逐一排進佇列（小寫 v＝影像，其餘不是影像），音訊（數字）排完就往前移；回傳最後的順序
  std::string queue_order(const std::string &arrivals) {
    std::vector<node_t> nodes(arrivals.size());
    node_t *first = nullptr;
    node_t *last = nullptr;
    for (size_t i = 0; i < arrivals.size(); ++i) {
      node_t *n = &nodes[i];
      n->kind = arrivals[i];
      n->previous_misc_frame = last;
      (last != nullptr ? last->next_misc_frame : first) = n;
      last = n;
      if (n->kind >= '0' && n->kind <= '9') {
        quic_video_backlog::move_last_before_first_video(first, last, [](const node_t *f) {
          return f->kind == 'v';
        });
      }
    }
    std::string forward;
    for (node_t *f = first; f != nullptr; f = f->next_misc_frame) {
      forward += f->kind;
    }
    std::string backward;
    for (node_t *f = last; f != nullptr; f = f->previous_misc_frame) {
      backward.insert(backward.begin(), f->kind);
    }
    EXPECT_EQ(forward, backward);
    return forward;
  }
}  // namespace

TEST(QuicVideoBacklogTest, AudioGoesAheadOfQueuedVideoInOrder) {
  EXPECT_EQ(queue_order(""), "");
  EXPECT_EQ(queue_order("1"), "1");
  EXPECT_EQ(queue_order("12"), "12");
  EXPECT_EQ(queue_order("v1"), "1v");
  EXPECT_EQ(queue_order("vvv1v2vv3"), "123vvvvvv");
  EXPECT_EQ(queue_order("hv1v2"), "h12vv");  // 交握完成之類的框留在原位
}

TEST(QuicVideoBacklogTest, DeliveryRateFollowsWhatArrived) {
  quic_video_backlog::delivery_rate_t r;
  std::uint64_t now = 1000000;
  std::uint64_t total = 0;
  const auto run = [&](std::uint64_t kbps, int ms) {
    for (int i = 0; i < ms / 10; ++i) {
      now += 10000;
      total += kbps * 10 / 8;
      r.on_total(total, now);
    }
  };
  r.on_total(total, now);
  EXPECT_EQ(r.kbps(), 0);
  run(24000, 600);
  EXPECT_NEAR(r.kbps(), 24000, 200);
  run(6000, 600);
  EXPECT_NEAR(r.kbps(), 6000, 200);
  total = 0;  // 路徑被刪掉，總和變小
  EXPECT_FALSE(r.on_total(total, now + 400000));
  EXPECT_NEAR(r.kbps(), 6000, 200);
}

TEST(QuicVideoBacklogTest, OnlyALargeDropAsksForAKeyFrame) {
  using quic_video_backlog::broken_t;
  broken_t b;
  std::uint64_t now = 5000000;
  const auto drop = [&](int n) {
    int raised = 0;
    for (int i = 0; i < n; ++i) {
      raised += b.on_drop(now += 1000) ? 1 : 0;
    }
    return raised;
  };
  EXPECT_EQ(drop(4), 0);  // 幾個封包交給 FEC
  now += broken_t::EPISODE_US + 1;
  EXPECT_EQ(drop(broken_t::DROPS - 1), 0);  // 隔很久的不累加
  EXPECT_EQ(drop(1), 1);
  EXPECT_EQ(drop(300), 0);  // 剛補過
  b.on_key_frame();
  now += broken_t::RETRY_US;
  EXPECT_EQ(drop(broken_t::DROPS), 1);
}

TEST(QuicVideoBacklogTest, RepairPacketsPauseOnAFullLineOnly) {
  using quic_video_backlog::parity_hold_t;
  parity_hold_t p;
  std::uint64_t now = 5000000, sent = 0, lost = 0, drop = 0;
  bool held = false;
  const auto run = [&](int seconds, int lost_per_second) {
    for (int i = 0; i < seconds; ++i) {
      now += 1000000;
      sent += 400;
      lost += lost_per_second;
      held = p.update(drop, sent, lost, now);
    }
  };
  run(3, 0);
  EXPECT_FALSE(held);  // 沒有丟過影像
  drop = now;
  run(1, 1);  // 0.25%：當成沒有掉
  EXPECT_TRUE(held);
  run(8, 0);
  EXPECT_TRUE(held);
  run(1, 0);
  EXPECT_FALSE(held);  // 最後一次丟影像之後 10 秒
  drop = now;
  run(1, 8);  // 2%：線路真的在掉封包
  EXPECT_FALSE(held);
  run(4, 0);
  EXPECT_FALSE(held);
  run(1, 0);
  EXPECT_TRUE(held);
  lost -= 5;  // 事後發現是誤判，累計值變小
  run(1, 0);
  EXPECT_TRUE(held);
}
