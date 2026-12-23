/**
 * @file tests/linux_vr/test_xr_capture_slots.cpp
 * @brief §REVIEW-1214 U065#2b：runtime 擷取環 slot 在重新連上與等 fence 之後的狀態轉移。
 */
#include "viple_xr_capture_slots.h"

#include <gtest/gtest.h>

using namespace viple_xr;

TEST(XrCaptureSlots, ReconnectKeepsCopying) {
  SlotState s[3] = {COPYING, SENT, FREE};
  slots_on_reconnect(s, 3);
  EXPECT_EQ(s[0], COPYING);  // GPU 可能還在寫：不可給下一幀
  EXPECT_EQ(s[1], FREE);     // 舊接收端的 ack 不會來了
  EXPECT_EQ(s[2], FREE);
}

TEST(XrCaptureSlots, ReconnectAllCopyingStaysBusy) {
  SlotState s[3] = {COPYING, COPYING, COPYING};
  slots_on_reconnect(s, 3);
  for (auto v : s) EXPECT_EQ(v, COPYING);
}

TEST(XrCaptureSlots, TimeoutRetriesErrorDisables) {
  EXPECT_EQ(copy_done_action(FenceWait::Timeout, true, true, true, true), CopyDone::Retry);
  EXPECT_EQ(copy_done_action(FenceWait::Timeout, false, false, false, false), CopyDone::Retry);
  EXPECT_EQ(copy_done_action(FenceWait::Error, true, true, true, true), CopyDone::Disable);
}

TEST(XrCaptureSlots, OldConnectionFrameIsReleasedNotSent) {
  // 斷線前提交、重新連上後才完成的複製：放回 FREE，不送給新的接收端
  EXPECT_EQ(copy_done_action(FenceWait::Signaled, true, true, true, false), CopyDone::Release);
  // 新連線還沒送 InitMsg
  EXPECT_EQ(copy_done_action(FenceWait::Signaled, true, false, true, true), CopyDone::Release);
  // 環已重建
  EXPECT_EQ(copy_done_action(FenceWait::Signaled, true, true, false, true), CopyDone::Release);
  // 沒有連線
  EXPECT_EQ(copy_done_action(FenceWait::Signaled, false, true, true, true), CopyDone::Release);
  EXPECT_EQ(copy_done_action(FenceWait::Signaled, true, true, true, true), CopyDone::Send);
}

// §REVIEW-1224 P9-2：背景執行緒在等 fence、接收端已經還了格子時，這一幀不可以被丟掉
TEST(XrCaptureSlots, PicksASlotTheReceiverAlreadyReturned) {
  SlotState s[3] = {COPYING, SENT, SENT};
  int reads = 0;
  const auto p = pick_slot(s, 3, 1, [&] {
    ++reads;
    s[2] = FREE;  // socket 裡早就有這一格的 ack
    return true;
  });
  EXPECT_TRUE(p.link);
  EXPECT_EQ(p.slot, 2);
  EXPECT_EQ(reads, 1);
}

TEST(XrCaptureSlots, DoesNotReadAcksWhileASlotIsFree) {
  SlotState s[3] = {FREE, SENT, FREE};
  int reads = 0;
  const auto p = pick_slot(s, 3, 1, [&] {
    ++reads;
    return true;
  });
  EXPECT_EQ(p.slot, 2);  // 從 start 開始輪
  EXPECT_EQ(reads, 0);
}

TEST(XrCaptureSlots, StillBusyAfterReadingAcksDropsTheFrame) {
  SlotState s[3] = {COPYING, SENT, COPYING};
  const auto p = pick_slot(s, 3, 0, [] {
    return true;
  });
  EXPECT_TRUE(p.link);
  EXPECT_EQ(p.slot, -1);
}

TEST(XrCaptureSlots, LinkLostWhileReadingAcksTakesNoSlot) {
  SlotState s[3] = {COPYING, SENT, SENT};
  const auto p = pick_slot(s, 3, 0, [&] {
    slots_on_reconnect(s, 3);  // 斷線會把 SENT 放回 FREE：有空格也不能用，沒有人收
    return false;
  });
  EXPECT_FALSE(p.link);
  EXPECT_EQ(p.slot, -1);
}

TEST(XrCaptureSlots, ReconnectThenFenceCompletesFreesSlot) {
  // 情境：slot 0 複製中斷線 → 重新連上（只收 SENT）→ fence 完成，世代不同 → 才放回 FREE
  SlotState s[3] = {COPYING, SENT, SENT};
  uint32_t conn = 0;
  const uint32_t submitted_conn = conn;
  slots_on_reconnect(s, 3);
  conn++;
  EXPECT_EQ(s[0], COPYING);
  const CopyDone act = copy_done_action(FenceWait::Signaled, true, true, true, submitted_conn == conn);
  ASSERT_EQ(act, CopyDone::Release);
  s[0] = FREE;
  for (auto v : s) EXPECT_EQ(v, FREE);
}
