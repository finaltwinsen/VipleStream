/**
 * @file tests/unit/test_bcast_session_gate.cpp
 * @brief §REVIEW-1213 H9：廣播執行緒與 session::join 之間的閘門（src/bcast_session_gate.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_bcast_session_gate（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/bcast_session_gate.h>

#include <condition_variable>
#include <mutex>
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
  std::atomic<bool> got_hold {false};
  std::mutex mu;
  std::condition_variable cv;
  std::thread bc([&]() {
    auto h = r.enter(&a_session);
    got_hold = static_cast<bool>(h);
    {
      std::lock_guard lk(mu);
      entered = true;
    }
    cv.notify_one();
    if (!h) {
      return;
    }
    std::this_thread::sleep_for(150ms);
    released = true;
  });
  {
    // §REVIEW-1215 R087：原本無上限自旋，enter 失敗時背景執行緒提前返回會讓主執行緒永遠卡住；改用帶逾時的等待。
    std::unique_lock lk(mu);
    EXPECT_TRUE(cv.wait_for(lk, 2s, [&] { return entered.load(); }));
  }
  EXPECT_TRUE(got_hold.load());
  EXPECT_TRUE(r.close(&a_session, 3s));
  EXPECT_TRUE(released.load());
  bc.join();
}

// 處理中的封包超過上限：close 回 false，但之後的封包一樣會被拒絕
TEST(BcastSessionGate, CloseTimesOutButStillCloses) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  std::atomic<bool> entered {false};
  std::atomic<bool> got_hold {false};
  std::atomic<bool> stop {false};
  std::mutex mu;
  std::condition_variable cv;
  std::thread bc([&]() {
    auto h = r.enter(&a_session);
    got_hold = static_cast<bool>(h);
    {
      std::lock_guard lk(mu);
      entered = true;
    }
    cv.notify_one();
    while (!stop) {
      std::this_thread::sleep_for(5ms);
    }
  });
  {
    // §REVIEW-1215 R087：同上，等待改為有逾時的條件變數，避免回歸時測試卡死。
    std::unique_lock lk(mu);
    EXPECT_TRUE(cv.wait_for(lk, 2s, [&] { return entered.load(); }));
  }
  EXPECT_TRUE(got_hold.load());
  EXPECT_FALSE(r.close(&a_session, 50ms));
  EXPECT_FALSE(r.enter(&a_session));
  stop = true;
  bc.join();
}

namespace {
  /// 代替 session_t：解構時記下來、之後再碰到就看得出是用到已釋放的物件
  struct fake_session_t {
    std::atomic<bool> *freed;
    std::atomic<int> touched {0};
    explicit fake_session_t(std::atomic<bool> *f):
        freed(f) {
    }
    ~fake_session_t() {
      freed->store(true);
    }
  };
}  // namespace

// §BCAST-KEEPALIVE（R086）的重現順序：廣播執行緒卡在這一場的送出裡 → join 等到逾時、照樣收完 → 呼叫端放掉最後一個參照
// → 送出返回、廣播執行緒接著用這個場次。沒有把擁有權交給閘門（改之前的用法）時，場次在第三步就被釋放了
TEST(BcastSessionGate, ReproTimedOutCloseFreesSessionInUse) {
  for (const bool hand_over : {false, true}) {
    bcast_gate::registry_t r;
    std::atomic<bool> freed {false};
    auto session = std::make_shared<fake_session_t>(&freed);
    auto *const raw = session.get();  // 封包裡帶的就是這個裸指標
    r.open(raw);

    std::atomic<bool> in_send {false};
    std::atomic<bool> egress_open {false};
    std::atomic<bool> freed_when_send_returned {false};
    std::thread bc([&]() {
      const auto h = r.enter(raw);
      ASSERT_TRUE(h);
      in_send = true;
      while (!egress_open) {  // 出口塞住，送出不返回
        std::this_thread::sleep_for(1ms);
      }
      freed_when_send_returned = freed.load();
      if (!freed_when_send_returned) {
        raw->touched++;  // session->video.xxx = …
      }
    });
    while (!in_send) {
      std::this_thread::sleep_for(1ms);
    }
    EXPECT_FALSE(r.close(raw, 20ms, hand_over ? session : nullptr));
    session.reset();  // rtsp.cpp 把 slot 移出清單
    egress_open = true;
    bc.join();

    EXPECT_EQ(freed_when_send_returned.load(), !hand_over) << (hand_over ? "交了擁有權：送出返回時場次還在" : "沒交：送出返回時場次已經釋放");
    EXPECT_TRUE(freed.load()) << "那一包做完之後要釋放，不能一直留著";
  }
}

// 等到了就不留擁有權：呼叫端放手的當下就釋放，和以前一樣
TEST(BcastSessionGate, CloseInTimeDoesNotKeepOwner) {
  bcast_gate::registry_t r;
  std::atomic<bool> freed {false};
  auto session = std::make_shared<fake_session_t>(&freed);
  r.open(session.get());
  EXPECT_TRUE(r.close(session.get(), 100ms, session));
  EXPECT_EQ(session.use_count(), 1);
  session.reset();
  EXPECT_TRUE(freed.load());
}

// 影像與音訊兩條廣播執行緒都還拿著通行證：要等最後一條放掉才釋放
TEST(BcastSessionGate, OwnerLivesUntilLastHoldIsGone) {
  bcast_gate::registry_t r;
  std::atomic<bool> freed {false};
  auto session = std::make_shared<fake_session_t>(&freed);
  r.open(session.get());
  auto video = r.enter(session.get());
  auto audio = r.enter(session.get());
  std::thread([&]() {  // close 取獨佔鎖，不能和持有共享鎖的同一條執行緒
    EXPECT_FALSE(r.close(session.get(), 10ms, session));
  }).join();
  session.reset();
  EXPECT_FALSE(freed.load());
  video = {};
  EXPECT_FALSE(freed.load());
  audio = {};
  EXPECT_TRUE(freed.load());
}

// 拿到閘門之後、上鎖之前被 close：上鎖後看到已關閉，回空通行證（不會碰已收場的 session）
TEST(BcastSessionGate, ClosedWhileWaitingForLock) {
  bcast_gate::registry_t r;
  r.open(&a_session);
  auto first = r.enter(&a_session);
  ASSERT_TRUE(first);
  // §REVIEW-1215 R087：不修——這個測試照舊走公開 API（close 等通行證放掉才回 true、之後 enter 失敗）；
  // 上鎖後的 alive 檢查只在極短的競賽裡走得到，要測它得打開 private，會拿掉原本對 close 的斷言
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
