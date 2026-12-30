/**
 * @file tests/unit/test_quic_loss_resend.cpp
 * @brief §Q-RESEND：影像 datagram 被判遺失後要不要補送（src/quic_loss_resend.h）。
 */
#include "../tests_common.h"

#include <src/quic_loss_resend.h>

namespace lr = quic_loss_resend;
using v = lr::verdict_e;

namespace {
  constexpr std::uint64_t t0 = 50'000'000;
}

TEST(QuicLossResend, ResendsTwiceWhenStillUseful) {
  lr::policy_t p;
  EXPECT_EQ(p.on_lost(7, t0, t0 + 15000), v::resend);
  EXPECT_EQ(p.on_lost(7, t0 + 15000, t0 + 30000), v::resend) << "補的那份又掉，還來得及就再補一次";
  EXPECT_EQ(p.on_lost(7, t0 + 30000, t0 + 45000), v::repeated);
  EXPECT_EQ(p.on_lost(8, t0, t0 + 15000), v::resend);
  EXPECT_EQ(p.on_lost(7, t0 + 5'000'000, t0 + 5'015'000), v::resend) << "序號繞回來是新的一份";
}

TEST(QuicLossResend, SkipsWhatTheOtherPathDelivered) {
  lr::policy_t p;
  p.on_acked(7, t0 + 9000);
  EXPECT_EQ(p.on_lost(7, t0, t0 + 15000), v::acked);
  EXPECT_EQ(p.on_lost(7, t0 + 5'000'000, t0 + 5'015'000), v::resend) << "上一輪同號的 ACK 不算";
  EXPECT_EQ(p.on_lost(7, t0 + 60'000'000, t0 + 70'000'000), v::late) << "很久以前的 ACK 也不可被當成這一份的";
}

TEST(QuicLossResend, TooLateIsNotSent) {
  lr::policy_t p;
  EXPECT_EQ(p.on_lost(7, t0, t0 + lr::MAX_AGE_US + 1000), v::late);
  EXPECT_EQ(p.on_lost(8, t0, t0 + lr::MAX_AGE_US), v::resend);
  EXPECT_EQ(p.on_lost(9, t0, t0 + 50000), v::resend);
  EXPECT_EQ(p.on_lost(9, t0 + 50000, t0 + 90000), v::late) << "第二次要從最早那份算起，不是從補的那份";
}

TEST(QuicLossResend, BudgetLimitsACongestedLink) {
  lr::policy_t p;
  int sent = 0;
  std::uint16_t seq = 0;
  for (int i = 0; i < 1000; i++) {
    sent += p.on_lost(seq++, t0, t0 + 10000) == v::resend;
  }
  EXPECT_EQ(sent, lr::BURST / 2);
  for (int i = 0; i < 100; i++) {
    p.on_queued();
  }
  sent = 0;
  for (int i = 0; i < 1000; i++) {
    sent += p.on_lost(seq++, t0, t0 + 10000) == v::resend;
  }
  EXPECT_EQ(sent, 10) << "平均不超過一成";
}

TEST(QuicLossResend, PicksTheFastestPathWithRoom) {
  using P = lr::path_t;
  EXPECT_EQ(lr::pick_path(std::vector<P> {{0, 7000, true, false}, {1, 61000, true, false}}), 0);
  EXPECT_EQ(lr::pick_path(std::vector<P> {{0, 7000, false, false}, {1, 61000, true, false}}), 1);
  EXPECT_EQ(lr::pick_path(std::vector<P> {{0, 7000, true, true}, {1, 61000, true, false}}), 1) << "計量的備援最後才用";
  EXPECT_EQ(lr::pick_path(std::vector<P> {{0, 7000, true, true}}), 0);
  EXPECT_EQ(lr::pick_path(std::vector<P> {{0, 7000, false, false}}), -1);
}
