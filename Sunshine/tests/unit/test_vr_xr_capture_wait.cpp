/**
 * @file tests/unit/test_vr_xr_capture_wait.cpp
 * @brief §VR-CAP-WAIT：xrWaitFrame 等第 k−2 幀擷取 fence 的純邏輯
 *        （tools/linux_vr/runtime/viple_xr_capture_wait.h）。
 *
 * 驗：單卡／兩張卡正常等待、掉幀不等、期限一格、連續逾時停用、停用後這一場不再等且新場次恢復、
 * 自動算圖比例用的等待時間調整、p50／p95 統計，以及一卡一眼 layer 共用狀態的版本檢查、幀紀錄與等待時間環。
 * 純標頭，不碰 Vulkan。
 */
#include "../tests_common.h"

#include <tools/linux_vr/common/viple_vr_capture_status.h>
#include <tools/linux_vr/runtime/viple_xr_capture_wait.h>

#include <cstdint>
#include <cstring>

namespace {
  using namespace viple_xr;
  namespace vc = viple_vr_capture;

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

TEST(VrXrCaptureWait, SingleWaitsForFrameTwoBackWithACap) {
  CaptureWaitPolicy p = single_two_pending();
  const CaptureWaitDecision d = p.decide(3, CaptureWaitMode::Single, 5000, kPeriod);
  ASSERT_TRUE(d.wait);
  EXPECT_EQ(d.frame, 1u);
  EXPECT_EQ(d.fences, 1u);
  EXPECT_EQ(d.deadline_ns, 5000 + kCaptureWaitMaxPeriods * kPeriod);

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

TEST(VrXrCaptureWait, StrictModeWaitsForThePreviousFrame) {
  CaptureWaitPolicy p;
  p.set_lookback(1);
  p.reset();  // 新場次不會改掉
  p.note_submitted(1, 1);
  CaptureWaitDecision d = p.decide(2, CaptureWaitMode::Single, 1000, kPeriod);
  ASSERT_TRUE(d.wait);
  EXPECT_EQ(d.frame, 1u);
  p.note_fence_done(1, 1);
  EXPECT_FALSE(p.decide(2, CaptureWaitMode::Single, 1000, kPeriod).wait);  // 前一幀好了就不等
  p.note_dropped(2);
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Single, 1000, kPeriod).wait);  // 丟掉的不等

  p.set_lookback(7);  // 只認 1，其他一律回預設的兩幀
  p.reset();
  p.note_submitted(1, 1);
  EXPECT_FALSE(p.decide(2, CaptureWaitMode::Single, 1000, kPeriod).wait);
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

TEST(VrXrCaptureWait, ThreeConsecutiveTimeoutsPauseTheWait) {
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
  EXPECT_FALSE(p.decide(7, CaptureWaitMode::Single, 10 * kPeriod, kPeriod).wait);  // 暫停中，不等

  CaptureWaitWindow w = p.take_window();
  EXPECT_EQ(w.waited, 3u);
  EXPECT_EQ(w.timeouts, 3u);
  EXPECT_TRUE(w.disabled);
  EXPECT_EQ(w.p50_ns, static_cast<uint64_t>(kPeriod));

  // 統計視窗取走後歸零，但停用狀態留著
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

TEST(VrXrCaptureWait, PausedWaitIsTriedAgainWithBackoff) {
  CaptureWaitPolicy p;
  const auto try_at = [&p](uint64_t k) {
    p.note_submitted(k - 2, 1);
    p.note_submitted(k - 1, 1);
    return p.decide(k, CaptureWaitMode::Single, 1000, kPeriod);
  };
  uint64_t k = 3;
  for (int i = 0; i < 3; i++, k++) {
    ASSERT_TRUE(try_at(k).wait);
    p.note_result(k - 2, CaptureWaitResult::Timeout, kPeriod);
  }
  k--;  // 最後一次逾時的那一次 xrWaitFrame
  EXPECT_FALSE(try_at(k + kCaptureWaitPauseFrames - 1).wait);
  k += kCaptureWaitPauseFrames;
  ASSERT_TRUE(try_at(k).wait);

  // 再逾時一次就停兩倍久，不必再等滿三次
  p.note_result(k - 2, CaptureWaitResult::Timeout, kPeriod);
  EXPECT_FALSE(try_at(k + kCaptureWaitPauseFrames).wait);
  k += 2 * kCaptureWaitPauseFrames;
  ASSERT_TRUE(try_at(k).wait);
  EXPECT_TRUE(p.session_disabled());

  // 等完一次就恢復正常
  p.note_result(k - 2, CaptureWaitResult::Done, kMs);
  EXPECT_FALSE(p.session_disabled());
  EXPECT_TRUE(try_at(k + 1).wait);

  // 停的時間有上限
  k++;
  for (int i = 0; i < 12; i++) {
    ASSERT_TRUE(try_at(k).wait) << i;
    p.note_result(k - 2, CaptureWaitResult::Timeout, kPeriod);
    k += i < 2 ? 1 : kCaptureWaitPauseMaxFrames;
  }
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
  EXPECT_EQ(d.deadline_ns, 1000 + kCaptureWaitMaxPeriods * kPeriod);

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

TEST(VrXrCaptureWait, DisplayTimeMovesByWholePeriods) {
  EXPECT_EQ(capture_wait_display_shift_ns(0, kPeriod), 0);
  EXPECT_EQ(capture_wait_display_shift_ns(kPeriod - 1, kPeriod), 0);  // 一格以內照舊
  EXPECT_EQ(capture_wait_display_shift_ns(kPeriod + kMs, kPeriod), kPeriod);
  EXPECT_EQ(capture_wait_display_shift_ns(3 * kPeriod, kPeriod), 3 * kPeriod);
  EXPECT_EQ(capture_wait_display_shift_ns(kPeriod, 0), 0);
}

TEST(VrXrCaptureWait, LayerWaitTargetFollowsTheBeginTick) {
  uint64_t tick = 0;
  // 上一格 xrBeginFrame 的 tick 是 n：接下來畫 n+1，等 n−1。跳過 BeginFrame 時 tick 不動，下一格照樣等得到
  EXPECT_TRUE(layer_capture_wait_target(2, &tick));
  EXPECT_EQ(tick, 1u);
  EXPECT_TRUE(layer_capture_wait_target(99, &tick));
  EXPECT_EQ(tick, 98u);
  EXPECT_FALSE(layer_capture_wait_target(0, &tick));  // 前面還沒有兩幀
  EXPECT_FALSE(layer_capture_wait_target(1, &tick));
  EXPECT_FALSE(layer_capture_wait_target(UINT64_MAX, &tick));
}

TEST(VrXrCaptureWait, LayerStatusHeaderRejectsOldOrWrongLayout) {
  vc::Status s {};
  EXPECT_FALSE(vc::status_header_ok(&s));
  EXPECT_FALSE(vc::read_header(&s).ok);
  s.struct_size = (uint32_t) sizeof(vc::Status);
  s.version = vc::kVersion;
  s.magic = vc::kMagic;
  s.enabled = 1;
  s.active = 1;
  s.epoch = 7;
  s.tick_source = vc::kTickSourceFrameTick;
  EXPECT_TRUE(vc::status_header_ok(&s));
  const vc::HeaderView h = vc::read_header(&s);
  EXPECT_TRUE(h.ok);
  EXPECT_EQ(h.epoch, 7u);
  EXPECT_EQ(h.tick_source, vc::kTickSourceFrameTick);

  // 舊／新版的一邊不可以讀錯：大小、版本、magic 不合都當成沒有介面
  s.version = vc::kVersion + 1;
  EXPECT_FALSE(vc::status_header_ok(&s));
  s.version = vc::kVersion;
  s.struct_size = (uint32_t) sizeof(vc::Status) - 8;
  EXPECT_FALSE(vc::status_header_ok(&s));
  s.struct_size = (uint32_t) sizeof(vc::Status);
  s.magic ^= 1u;
  EXPECT_FALSE(vc::status_header_ok(&s));
  s.magic = vc::kMagic;
  s.enabled = 0;
  EXPECT_FALSE(vc::status_header_ok(&s));
  s.enabled = 1;
  s.active = 0;
  EXPECT_FALSE(vc::read_header(&s).ok);
}

TEST(VrXrCaptureWait, LayerStatusFrameLifecycleAndDrops) {
  vc::Status s {};
  std::memset(&s, 0, sizeof(s));
  s.struct_size = (uint32_t) sizeof(vc::Status);
  s.version = vc::kVersion;
  s.magic = vc::kMagic;
  s.enabled = 1;
  s.active = 1;
  s.epoch = 7;
  s.tick_source = vc::kTickSourceFrameTick;

  vc::publish_frame(&s, 7, 42, vc::kFrameSubmitted);
  vc::FrameView v = vc::read_frame(&s, 42, 7);
  EXPECT_TRUE(v.valid);
  EXPECT_TRUE(v.submitted);
  EXPECT_FALSE(v.dropped);
  EXPECT_EQ(v.done_mask, 0u);
  EXPECT_FALSE(v.complete());
  // 別的 epoch 或別的 tick 對不到（舊場次的紀錄不會被新場次拿來等）
  EXPECT_FALSE(vc::read_frame(&s, 42, 8).valid);
  EXPECT_FALSE(vc::read_frame(&s, 41, 7).valid);

  // 只完成左卡還不算完成；右卡也完成才 complete
  EXPECT_TRUE(vc::update_frame_state(&s, 7, 42, vc::kFrameLeftDone));
  v = vc::read_frame(&s, 42, 7);
  EXPECT_EQ(v.done_mask, 1u);
  EXPECT_FALSE(v.complete());
  EXPECT_TRUE(vc::update_frame_state(&s, 7, 42, vc::kFrameRightDone));
  v = vc::read_frame(&s, 42, 7);
  EXPECT_EQ(v.done_mask, 3u);
  EXPECT_TRUE(v.complete());

  // 送出後才失敗（例如 socket 斷）標成 dropped：不可再當成可等
  vc::mark_frame_dropped(&s, 7, 42);
  v = vc::read_frame(&s, 42, 7);
  EXPECT_TRUE(v.dropped);
  EXPECT_FALSE(v.complete());

  // 沒有送出 fence 就被丟掉的幀也有紀錄，但不帶 submitted
  vc::mark_frame_dropped(&s, 7, 43);
  v = vc::read_frame(&s, 43, 7);
  EXPECT_TRUE(v.valid);
  EXPECT_TRUE(v.dropped);
  EXPECT_FALSE(v.submitted);

  // 同一個環槽被後來的 tick（+kRing）蓋掉：舊 tick 查不到
  vc::publish_frame(&s, 7, 43 + vc::kRing, vc::kFrameSubmitted);
  EXPECT_FALSE(vc::read_frame(&s, 43, 7).valid);
  EXPECT_TRUE(vc::read_frame(&s, 43 + vc::kRing, 7).valid);
}

TEST(VrXrCaptureWait, LayerStatusWaitTimeRing) {
  vc::Status s {};
  vc::publish_wait(&s, 5, 12345);
  EXPECT_EQ(vc::read_wait(&s, 5), 12345);
  EXPECT_EQ(vc::read_wait(&s, 6), 0);
  EXPECT_EQ(vc::read_wait(&s, 0), 0);

  // 環槽被新 tick 蓋掉後舊 tick 讀不到舊值，新 tick 讀到新值
  vc::publish_wait(&s, 5 + vc::kRing, 777);
  EXPECT_EQ(vc::read_wait(&s, 5), 0);
  EXPECT_EQ(vc::read_wait(&s, 5 + vc::kRing), 777);
  // 負值或 0 都當成沒有等待
  vc::publish_wait(&s, 9, -5);
  EXPECT_EQ(vc::read_wait(&s, 9), 0);
}

TEST(VrXrCaptureWait, LayerStatusFeedsDualWaitPolicy) {
  vc::Status s {};
  s.struct_size = (uint32_t) sizeof(vc::Status);
  s.version = vc::kVersion;
  s.magic = vc::kMagic;
  s.enabled = 1;
  s.active = 1;
  s.epoch = 3;
  s.tick_source = vc::kTickSourceFrameTick;
  vc::publish_frame(&s, 3, 1, vc::kFrameSubmitted);
  vc::update_frame_state(&s, 3, 1, vc::kFrameLeftDone);

  // runtime 的做法：把 layer 的紀錄餵進既有的雙卡等待規則，只到一張不可以放行
  CaptureWaitPolicy p;
  vc::FrameView v = vc::read_frame(&s, 1, 3);
  ASSERT_TRUE(v.valid && v.submitted && !v.dropped);
  p.note_submitted(1, 2);
  p.note_fence_done(1, v.done_mask);
  ASSERT_TRUE(p.decide(3, CaptureWaitMode::Dual, 1000, kPeriod).wait);
  EXPECT_FALSE(p.frame_done(1));

  vc::update_frame_state(&s, 3, 1, vc::kFrameRightDone);
  v = vc::read_frame(&s, 1, 3);
  EXPECT_TRUE(v.complete());
  p.note_fence_done(1, v.done_mask);
  EXPECT_TRUE(p.frame_done(1));
  EXPECT_FALSE(p.decide(3, CaptureWaitMode::Dual, 2000, kPeriod).wait);
}
