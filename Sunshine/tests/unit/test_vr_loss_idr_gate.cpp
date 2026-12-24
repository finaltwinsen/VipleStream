/**
 * @file tests/unit/test_vr_loss_idr_gate.cpp
 * @brief §VR-AV1-IDR-FAST：LOSS 只能用 IDR 恢復時的 IDR 間隔（src/vr/vr_loss_idr_gate.h）。
 */
#include "../tests_common.h"

#include <src/vr/vr_loss_idr_gate.h>

#include <algorithm>
#include <vector>

namespace li = vr::loss_idr;

namespace {
  constexpr int kCooldown = 300;  // video.cpp 的 kVrIdrCooldownMs

  /// 模擬 video.cpp：每次請求在 now 到達，能送就送；不能送就延後到間隔一到（每毫秒重算）。回傳實際送出的時間。
  int64_t emit_at(li::pacer_t &p, int64_t &last_idr, int64_t now) {
    for (int64_t t = now;; ++t) {
      if (li::may_emit(t - last_idr, p.gap_ms(t, kCooldown))) {
        p.note(t);
        last_idr = t;
        return t;
      }
    }
  }
}  // namespace

TEST(VrLossIdrGateTest, CalmGapIsShortAndNeverAboveTheCooldown) {
  li::pacer_t p;
  EXPECT_EQ(p.gap_ms(0, kCooldown), li::kFastGapMs);
  EXPECT_LT(li::kFastGapMs, kCooldown);
  // 冷卻本身比快速間隔短時不會反而拉長
  EXPECT_EQ(p.gap_ms(0, 20), 20);
}

TEST(VrLossIdrGateTest, HeadsetCasesFrom1214RecoverMuchFaster) {
  // 12-14 頭盔 AV1 單卡場次的三筆：第二次丟包距上一張 IDR 62、28、110 ms（log 的 deferred 行），
  // 改前都等到 300 ms 才補送（client 定格 271～318 ms）。改後：≥ 50 ms 的立刻送，28 ms 的等到 50 ms。
  for (const int second_loss_ms : {62, 28, 110}) {
    li::pacer_t p;
    int64_t last = -100000;
    const int64_t t0 = 1000000;
    EXPECT_EQ(emit_at(p, last, t0), t0);  // 第一張 IDR 立刻送
    const int64_t second = emit_at(p, last, t0 + second_loss_ms);
    const int64_t wait = second - (t0 + second_loss_ms);
    EXPECT_EQ(wait, second_loss_ms >= li::kFastGapMs ? 0 : li::kFastGapMs - second_loss_ms) << second_loss_ms;
    // 改前要等到 t0 + 300
    EXPECT_LT(second, t0 + kCooldown) << second_loss_ms;
  }
}

TEST(VrLossIdrGateTest, SustainedLossSlowsToTheBurstGap) {
  // 每 10 ms 就有一筆新的 LOSS（連線持續壞）：先快送 kBurstMax 張（間隔 50 ms），之後每張隔 100 ms
  li::pacer_t p;
  int64_t last = -100000;
  std::vector<int64_t> sent;
  int64_t t = 0;
  while (t < 5000) {
    const int64_t s = emit_at(p, last, t);
    sent.push_back(s);
    t = s + 10;
  }
  ASSERT_GE(sent.size(), 4u);
  for (int i = 1; i < li::kBurstMax; ++i) {
    EXPECT_EQ(sent[i] - sent[i - 1], li::kFastGapMs) << i;
  }
  for (size_t i = li::kBurstMax; i < sent.size(); ++i) {
    EXPECT_EQ(sent[i] - sent[i - 1], li::kBurstGapMs) << i;
  }
  // 任何 1 秒視窗內最多 11 張；穩定狀態每秒約 10 張
  for (size_t i = 0; i < sent.size(); ++i) {
    int n = 0;
    for (size_t j = i; j < sent.size() && sent[j] - sent[i] < 1000; ++j) {
      ++n;
    }
    EXPECT_LE(n, 11) << i;
  }
  const auto late = std::count_if(sent.begin(), sent.end(), [](int64_t s) {
    return s >= 3000 && s < 4000;
  });
  EXPECT_LE(late, 11);
  EXPECT_GE(late, 9);
}

TEST(VrLossIdrGateTest, BurstClearsOnceTheWindowPasses) {
  li::pacer_t p;
  p.note(0);
  p.note(50);
  p.note(100);
  EXPECT_TRUE(p.burst(100));
  EXPECT_EQ(p.gap_ms(100, kCooldown), li::kBurstGapMs);
  // 冷卻比連發間隔短時不會反而拉長
  EXPECT_EQ(p.gap_ms(100, 80), 80);
  EXPECT_TRUE(p.burst(999));
  // 最舊的一張（0）滿一秒：最近 3 張不再都在視窗內
  EXPECT_FALSE(p.burst(1000));
  EXPECT_EQ(p.gap_ms(1000, kCooldown), li::kFastGapMs);
}

TEST(VrLossIdrGateTest, FewerThanBurstMaxNeverCountsAsBurst) {
  li::pacer_t p;
  p.note(0);
  p.note(1);
  EXPECT_FALSE(p.burst(2));
  EXPECT_EQ(p.gap_ms(2, kCooldown), li::kFastGapMs);
}

TEST(VrLossIdrGateTest, MayEmitIsInclusive) {
  EXPECT_FALSE(li::may_emit(49, 50));
  EXPECT_TRUE(li::may_emit(50, 50));
  EXPECT_TRUE(li::may_emit(5000, 300));
}
