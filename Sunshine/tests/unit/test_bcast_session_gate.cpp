/**
 * @file tests/unit/test_bcast_session_gate.cpp
 * @brief §REVIEW-1213 H9：廣播執行緒與 session::join 之間的閘門（src/bcast_session_gate.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_bcast_session_gate（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/bcast_session_gate.h>

#include <thread>

using namespace std::chrono_literals;

namespace {
  int a_session = 0;
  int b_session = 0;
}  // namespace

// 沒登記（場次還沒 start 或已 join）：廣播執行緒拿不到通行證，丟包
TEST(BcastSessionGate, UnknownSessionIsRejected) {
  bcast_gate::registry_t r;
  EXPECT_FALSE(r.enter(&a_session));
}

TEST(BcastSessionGate, OpenThenEnter) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  auto h = r.enter(&a_session);
  EXPECT_TRUE(h);
  EXPECT_FALSE(r.enter(&b_session));
}

// 影像與音訊兩條廣播執行緒同時持有同一場的通行證（共享鎖，不互擋）
TEST(BcastSessionGate, TwoBroadcastersShare) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  auto h1 = r.enter(&a_session);
  auto h2 = r.enter(&a_session);
  EXPECT_TRUE(h1);
  EXPECT_TRUE(h2);
}

// close 之後不再發通行證，登記也撤掉
TEST(BcastSessionGate, CloseRejectsLaterPackets) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  EXPECT_TRUE(r.close(&a_session, 100ms));
  EXPECT_FALSE(r.enter(&a_session));
  EXPECT_EQ(r.size(), 0u);
  // 沒登記過的 close 不出錯
  EXPECT_TRUE(r.close(&b_session, 1ms));
}

// close 要等正在處理的那一包做完才返回
TEST(BcastSessionGate, CloseWaitsForInFlightPacket) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  std::atomic<bool> released {false};
  std::atomic<bool> entered {false};
  std::thread bc([&]() {
    auto h = r.enter(&a_session);
    ASSERT_TRUE(h);
    entered = true;
    std::this_thread::sleep_for(150ms);
    released = true;
  });
  while (!entered) {
    std::this_thread::yield();
  }
  EXPECT_TRUE(r.close(&a_session, 3s));
  EXPECT_TRUE(released.load());
  bc.join();
}

// 處理中的封包超過上限：close 回 false，但之後的封包一樣會被拒絕
TEST(BcastSessionGate, CloseTimesOutButStillCloses) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  std::atomic<bool> entered {false};
  std::atomic<bool> stop {false};
  std::thread bc([&]() {
    auto h = r.enter(&a_session);
    entered = true;
    while (!stop) {
      std::this_thread::sleep_for(5ms);
    }
  });
  while (!entered) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(r.close(&a_session, 50ms));
  EXPECT_FALSE(r.enter(&a_session));
  stop = true;
  bc.join();
}

// 拿到閘門之後、上鎖之前被 close：上鎖後看到已關閉，回空通行證（不會碰已收場的 session）
TEST(BcastSessionGate, ClosedWhileWaitingForLock) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  auto first = r.enter(&a_session);
  ASSERT_TRUE(first);
  // 另一條執行緒 close：會等 first 放掉
  std::thread closer([&]() {
    EXPECT_TRUE(r.close(&a_session, 3s));
  });
  std::this_thread::sleep_for(30ms);
  first = {};  // 放掉共享鎖，close 拿到獨佔鎖並關閉
  closer.join();
  EXPECT_FALSE(r.enter(&a_session));
}

// 同一個位址的新場次重新登記（位址重用）：新閘門可用
TEST(BcastSessionGate, ReopenAfterClose) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  EXPECT_TRUE(r.close(&a_session, 10ms));
  r.open(&a_session);
  EXPECT_TRUE(r.enter(&a_session));
}
