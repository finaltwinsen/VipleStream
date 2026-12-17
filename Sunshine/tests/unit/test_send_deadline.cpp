/**
 * @file tests/unit/test_send_deadline.cpp
 * @brief §VIDEO-SEND-DEADLINE：單一路徑影像送出的期限規則，與 §K.5 diag 的逐場狀態記錄（src/send_deadline.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_send_deadline（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/send_deadline.h>

namespace sd = send_deadline;
using namespace std::chrono_literals;

namespace {
  const sd::steady::time_point t0 = sd::steady::time_point {} + 10s;
}  // namespace

// ── wait_for ──────────────────────────────────────────────────────────────

// 不限期：用呼叫端給的上限（−1＝一直等，和原本的 poll(-1) 相同）
TEST(SendDeadline, ForeverUsesCap) {
  auto w = sd::wait_for(sd::k_forever, t0, -1);
  EXPECT_FALSE(w.expired);
  EXPECT_EQ(w.timeout_ms, -1);
  w = sd::wait_for(sd::k_forever, t0, sd::k_forever_poll_cap_ms);
  EXPECT_FALSE(w.expired);
  EXPECT_EQ(w.timeout_ms, sd::k_forever_poll_cap_ms);
}

// 不等：一定是期限已到
TEST(SendDeadline, NoWaitIsAlwaysExpired) {
  EXPECT_TRUE(sd::wait_for(sd::k_no_wait, t0, -1).expired);
  EXPECT_TRUE(sd::wait_for(sd::k_no_wait, sd::steady::time_point {}, 10).expired);
}

// 期限已到（含剛好等於）
TEST(SendDeadline, PastDeadlineExpired) {
  EXPECT_TRUE(sd::wait_for(t0, t0, -1).expired);
  EXPECT_TRUE(sd::wait_for(t0 - 1ms, t0, -1).expired);
}

// 剩餘時間進位到 ms、至少 1 ms，不超過上限
TEST(SendDeadline, RemainingRoundsUpAndCaps) {
  auto w = sd::wait_for(t0 + 37ms, t0, -1);
  EXPECT_FALSE(w.expired);
  EXPECT_EQ(w.timeout_ms, 37);
  w = sd::wait_for(t0 + 36500us, t0, -1);
  EXPECT_EQ(w.timeout_ms, 37);
  w = sd::wait_for(t0 + 1us, t0, -1);
  EXPECT_FALSE(w.expired);
  EXPECT_EQ(w.timeout_ms, 1);
  w = sd::wait_for(t0 + 80ms, t0, 10);
  EXPECT_EQ(w.timeout_ms, 10);
  w = sd::wait_for(t0 + 3ms, t0, 10);
  EXPECT_EQ(w.timeout_ms, 3);
}

// ── frame_budget ──────────────────────────────────────────────────────────

// 60／120／240 fps 都是下限 100 ms；低幀率改用兩個幀週期；fps 無效時用下限
TEST(SendDeadline, FrameBudgetValues) {
  EXPECT_EQ(sd::frame_budget(60), 100ms);
  EXPECT_EQ(sd::frame_budget(120), 100ms);
  EXPECT_EQ(sd::frame_budget(240), 100ms);
  EXPECT_EQ(sd::frame_budget(20), 100ms);
  EXPECT_EQ(sd::frame_budget(10), 200ms);
  EXPECT_EQ(sd::frame_budget(15), 134ms);  // 2000/15 = 133.3 → 進位
  EXPECT_EQ(sd::frame_budget(0), sd::k_frame_budget_floor);
  EXPECT_EQ(sd::frame_budget(-5), sd::k_frame_budget_floor);
}

// ── frame_budget_t ────────────────────────────────────────────────────────

// §VR-SEND-DEADLINE（R022）的重現：出口整段塞住，影像執行緒處理一張 VR 幀要多久。
// 原本 VR 不限期（每一批都等到送得出去為止），塞多久就卡多久，所有場次都跟著停；現在每一種 VR 更新率最多 100 ms
TEST(SendDeadline, ReproVrFrameOnBlockedEgressIsBounded) {
  for (const int hz : {72, 90, 120, 144}) {
    sd::frame_budget_t b(sd::frame_budget(hz));
    auto now = t0;
    int batches = 0;
    // 每一批都塞滿緩衝、等到期限（平台函式回 timed_out）；一張 VR 幀大約 8 批
    for (; batches < 8 && !b.is_cut(); ++batches) {
      const auto until = b.deadline(now);
      ASSERT_NE(until, sd::k_forever) << hz << " Hz";
      b.note(until - now);
      now = until;
      b.cut();
    }
    EXPECT_EQ(batches, 1) << hz << " Hz：第一批到期限之後，剩下的不再送";
    EXPECT_EQ(now - t0, 100ms) << hz << " Hz";
  }
}

// 每次送出的期限＝現在＋剩下的預算；用完之後只送一次不等
TEST(SendDeadline, BudgetIsSharedAcrossBatches) {
  sd::frame_budget_t b(100ms);
  EXPECT_EQ(b.deadline(t0), t0 + 100ms);
  b.note(30ms);
  EXPECT_EQ(b.deadline(t0 + 50ms), t0 + 50ms + 70ms);
  b.note(70ms);
  EXPECT_EQ(b.used_ms(), 100);
  // 用完：期限＝現在（wait_for 判定已到 → 平台函式送一次、緩衝滿就回 timed_out）
  EXPECT_EQ(b.deadline(t0 + 200ms), t0 + 200ms);
  EXPECT_TRUE(sd::wait_for(b.deadline(t0 + 200ms), t0 + 200ms, -1).expired);
}

// 正常負載：每批等待是 0（送出緩衝沒滿），整幀不會用掉預算
TEST(SendDeadline, NormalLoadNeverCuts) {
  sd::frame_budget_t b(sd::frame_budget(120));
  for (int i = 0; i < 64; ++i) {
    b.note(50us);  // 一批交給系統的正常耗時
  }
  EXPECT_LT(b.used_ms(), 5);
  EXPECT_GT(b.deadline(t0), t0 + 95ms);
  EXPECT_FALSE(b.is_cut());
}

// 時間倒退（負的耗時）當 0；cut 之後保持
TEST(SendDeadline, NegativeDurationIgnoredAndCutSticks) {
  sd::frame_budget_t b(100ms);
  b.note(-50ms);
  EXPECT_EQ(b.used_ms(), 0);
  b.cut();
  EXPECT_TRUE(b.is_cut());
  b.note(1ms);
  EXPECT_TRUE(b.is_cut());
}

// ── state_log_t（§K.5 diag 每場一份）──────────────────────────────────────

// 第一次一定印（不論 FOUND 或 NULL），之後只有狀態轉變才印
TEST(SendDeadline, StateLogFirstAndTransitions) {
  sd::state_log_t s;
  EXPECT_TRUE(s.note(false));
  EXPECT_FALSE(s.note(false));
  EXPECT_FALSE(s.note(false));
  EXPECT_TRUE(s.note(true));
  EXPECT_FALSE(s.note(true));
  EXPECT_TRUE(s.note(false));
}

// 每場一份：上一場最後是 FOUND，新的一場第一次（同樣 FOUND）也要印
TEST(SendDeadline, StateLogIsPerSession) {
  sd::state_log_t first;
  EXPECT_TRUE(first.note(true));
  EXPECT_FALSE(first.note(true));
  sd::state_log_t second;
  EXPECT_TRUE(second.note(true));
  sd::state_log_t third;
  EXPECT_TRUE(third.note(false));
}
