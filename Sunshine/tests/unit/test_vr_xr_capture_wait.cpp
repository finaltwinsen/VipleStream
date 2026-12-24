/**
 * @file tests/unit/test_vr_xr_capture_wait.cpp
 * @brief §VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀擷取 fence 的純邏輯
 *        （tools/linux_vr/runtime/viple_xr_capture_wait.h）。
 *
 * 驗：單卡／兩張卡正常等待、掉幀不等、期限一格、連續逾時停用、停用後這一場不再等且新場次恢復、
 * 自動算圖比例用的等待時間調整、p50／p95 統計。純標頭，不碰 Vulkan。
 */
#include "../tests_common.h"

#include <tools/linux_vr/runtime/viple_xr_capture_wait.h>

#include <cstdint>

namespace {
  using namespace viple_xr;

  constexpr int64_t kMs = 1000000;
  constexpr int64_t kPeriod = 8 * kMs;  // 125 Hz

  CaptureWaitPolicy single_two_pending() {
    CaptureWaitPolicy p;
    p.note_submitted(1, 1);
    p.note_submitted(2, 1);
    return p;
  }
}  // namespace

TEST(VrXrCaptureWait, DisabledAndZeroPeriodNeverWait) {
  CaptureWaitPolicy p;
  p.note_submitted(1, 1);
  p.note_submitted(2, 1);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Off, 1000, kPeriod).wait);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 1000, 0).wait);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 1000, -1).wait);
  EXPECT_FALSE(p.decide(2, CaptureWaitMode::Single, 1000, kPeriod).wait);  // 還沒有 k−2
  EXPECT_FALSE(p.decide(0, CaptureWaitMode::Single, 1000, kPeriod).wait);
}

TEST(VrXrCaptureWait, SingleWaitsForFrameTwoBackWithOneFrameCap) {
  CaptureWaitPolicy p = single_two_pending();
  const CaptureWaitDecision d = p.decide(3, CaptureWaitMode::Single, 5000, kPeriod);
  ASSERT_TRUE(d.wait);
  EXPECT_EQ(d.frame, 1u);
  EXPECT_EQ(d.fences, 1u);
  EXPECT_EQ(d.deadline_ns, 5000 + kPeriod);  // 不超過一格

  // 等完（worker 標記完成）：下一次不再等
  p.note_fence_done(1, 1);
  EXPECT_TRUE(p.frame_done(1));
  EXPECT_FALSE(p.frame_waitable(1));
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 5000, kPeriod).wait);

  // 再來一幀：第 2、3 幀都在等，目標是第 2 幀
  p.note_submitted(3, 1);
  const CaptureWaitDecision d2 = p.decide(4, CaptureWaitMode::Single, 6000, kPeriod);
  ASSERT_TRUE(d2.wait);
  EXPECT_EQ(d2.frame, 2u);
}

TEST(VrXrCaptureWait, SingleDroppedFramesAreNeverWaited) {
  // 目標被丟掉（沒有 fence）：不等
  CaptureWaitPolicy p;
  p.note_dropped(1);
  p.note_submitted(2, 1);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);

  // 目標有 fence，但較新的 k−1 被丟掉：只剩一份「複製中＋等送出」，不必等
  CaptureWaitPolicy q;
  q.note_submitted(1, 1);
  q.note_dropped(2);
  EXPECT_FALSE(q.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);

  // 新的一幀送進來後又變成兩份，才等第 3 幀（第 2 幀被丟掉，k=5 的 k−2＝3）
  q.note_submitted(3, 1);
  const CaptureWaitDecision d = q.decide(5, CaptureWaitMode::Single, 2000, kPeriod);
  ASSERT_TRUE(d.wait);
  EXPECT_EQ(d.frame, 3u);
}

TEST(VrXrCaptureWait, SingleCancelUnblocksWithoutCountingAsTimeout) {
  CaptureWaitPolicy p = single_two_pending();
  ASSERT_TRUE(p.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);
  p.cancel_all_pending();
  EXPECT_FALSE(p.frame_done(1));
  EXPECT_FALSE(p.frame_waitable(1));
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);
  p.note_result(1, CaptureWaitResult::Cancelled, 2 * kMs);
  const CaptureWaitWindow w = p.take_window();
  EXPECT_EQ(w.waited, 0u);
  EXPECT_EQ(w.timeouts, 0u);
  EXPECT_FALSE(w.disabled);
}

TEST(VrXrCaptureWait, ThreeConsecutiveTimeoutsDisableForTheSession) {
  CaptureWaitPolicy p;
  for (uint64_t f = 1; f <= 4; f++) {
    p.note_submitted(f, 1);
  }
  // k=3 等第 1 幀逾時、k=4 等第 2 幀逾時、k=5 等第 3 幀逾時
  for (uint64_t k = 3; k <= 5; k++) {
    const CaptureWaitDecision d = p.decide(k, CaptureWaitMode::Single, static_cast<int64_t>(k) * kPeriod, kPeriod);
    ASSERT_TRUE(d.wait) << "k=" << k;
    EXPECT_EQ(d.frame, k - 2);
    p.note_result(d.frame, CaptureWaitResult::Timeout, kPeriod);
  }
  EXPECT_TRUE(p.session_disabled());
  EXPECT_EQ(p.consecutive_timeouts(), 3);

  p.note_submitted(5, 1);
  p.note_submitted(6, 1);
  EXPECT_FALSE(p.decide(7, CaptureWaitMode::Single, 10 * kPeriod, kPeriod).wait);  // 這一場不再等

  CaptureWaitWindow w = p.take_window();
  EXPECT_EQ(w.waited, 3u);
  EXPECT_EQ(w.timeouts, 3u);
  EXPECT_TRUE(w.disabled);
  EXPECT_EQ(w.p50_ns, static_cast<uint64_t>(kPeriod));

  // 統計視窗取走後歸零，但停用狀態留到這一場結束
  w = p.take_window();
  EXPECT_EQ(w.waited, 0u);
  EXPECT_EQ(w.timeouts, 0u);
  EXPECT_TRUE(w.disabled);

  // 新場次：重新啟用，正常等完
  p.reset();
  p.note_submitted(1, 1);
  p.note_submitted(2, 1);
  const CaptureWaitDecision d = p.decide(3, CaptureWaitMode::Single, 1000, kPeriod);
  ASSERT_TRUE(d.wait);
  p.note_result(d.frame, CaptureWaitResult::Done, 2 * kMs);
  EXPECT_FALSE(p.session_disabled());
  EXPECT_EQ(p.consecutive_timeouts(), 0);
}

TEST(VrXrCaptureWait, DoneOrCancelResetsConsecutiveTimeouts) {
  CaptureWaitPolicy p = single_two_pending();
  ASSERT_TRUE(p.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);
  p.note_result(1, CaptureWaitResult::Timeout, kPeriod);
  EXPECT_EQ(p.consecutive_timeouts(), 1);

  p.note_result(1, CaptureWaitResult::Done, 2 * kMs);
  EXPECT_EQ(p.consecutive_timeouts(), 0);
  EXPECT_FALSE(p.session_disabled());

  // 兩次逾時後取消：不是第三次逾時，不停用
  CaptureWaitPolicy q = single_two_pending();
  q.note_result(1, CaptureWaitResult::Timeout, kPeriod);
  q.note_result(1, CaptureWaitResult::Timeout, kPeriod);
  q.note_result(1, CaptureWaitResult::Cancelled, 0);
  EXPECT_FALSE(q.session_disabled());
  EXPECT_EQ(q.consecutive_timeouts(), 0);
}

TEST(VrXrCaptureWait, DualWaitsForBothCards) {
  CaptureWaitPolicy p;
  p.note_submitted(1, 2);  // 第 1 幀：左、右各一個 fence
  p.note_submitted(2, 2);

  const CaptureWaitDecision d = p.decide(3, CaptureWaitMode::Dual, 1000, kPeriod);
  ASSERT_TRUE(d.wait);
  EXPECT_EQ(d.frame, 1u);
  EXPECT_EQ(d.fences, 2u);
  EXPECT_EQ(d.deadline_ns, 1000 + kPeriod);

  // 只完成左眼（GPU A）：還要等右眼（GPU B）
  p.note_fence_done(1, 1);
  EXPECT_FALSE(p.frame_done(1));
  EXPECT_TRUE(p.frame_waitable(1));
  const CaptureWaitDecision still = p.decide(3, CaptureWaitMode::Dual, 2000, kPeriod);
  ASSERT_TRUE(still.wait);
  EXPECT_EQ(still.frame, 1u);

  // 兩張卡都完成才放行
  p.note_fence_done(1, 2);
  EXPECT_TRUE(p.frame_done(1));
  EXPECT_FALSE(p.frame_waitable(1));
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Dual, 3000, kPeriod).wait);

  // 有兩個 fence 但只到一張，到期限算逾時
  p.note_fence_done(2, 2);
  const CaptureWaitDecision t = p.decide(4, CaptureWaitMode::Dual, 4000, kPeriod);
  ASSERT_TRUE(t.wait);
  EXPECT_EQ(t.frame, 2u);
  p.note_result(2, CaptureWaitResult::Timeout, kPeriod);
  EXPECT_EQ(p.consecutive_timeouts(), 1);
  EXPECT_FALSE(p.frame_done(2));
  p.note_fence_done(2, 1);
  EXPECT_TRUE(p.frame_done(2));
}

TEST(VrXrCaptureWait, DualPartialOrDroppedFrameIsNotWaited) {
  // 只有一眼有 fence 的殘幀：當成被丟掉，不等
  CaptureWaitPolicy p;
  p.note_submitted(1, 1);
  p.note_submitted(2, 2);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Dual, 1000, kPeriod).wait);

  // 明確丟掉的幀不等，也不拿前一幀頂替
  CaptureWaitPolicy q;
  q.note_dropped(1);
  q.note_submitted(2, 2);
  EXPECT_FALSE(q.decide(3, CaptureWaitMode::Dual, 1000, kPeriod).wait);
}

TEST(VrXrCaptureWait, StatsPercentilesIncludeTimeouts) {
  CaptureWaitPolicy p;
  for (int i = 1; i <= 20; i++) {
    p.note_result(static_cast<uint64_t>(i), CaptureWaitResult::Done, static_cast<int64_t>(i) * kMs);
  }
  p.note_result(21, CaptureWaitResult::Timeout, 20 * kMs);
  CaptureWaitWindow w = p.take_window();
  EXPECT_EQ(w.waited, 21u);
  EXPECT_EQ(w.timeouts, 1u);
  // 21 個樣本：1..20 ms 各一筆、20 ms 再一筆。p50＝11 ms、p95＝20 ms（最近秩）
  EXPECT_EQ(w.p50_ns, 11u * static_cast<uint64_t>(kMs));
  EXPECT_EQ(w.p95_ns, 20u * static_cast<uint64_t>(kMs));
}

TEST(VrXrCaptureWait, AdjustedSubmitAccountsWaitSeparately) {
  EXPECT_EQ(capture_wait_adjusted_submit_ns(1000000, 0), 1000000);
  EXPECT_EQ(capture_wait_adjusted_submit_ns(1000000, 250000), 750000);
  EXPECT_EQ(capture_wait_adjusted_submit_ns(1000000, 5000000), 1);  // 不會變成非正數
  EXPECT_EQ(capture_wait_adjusted_submit_ns(0, 250000), 0);
}
