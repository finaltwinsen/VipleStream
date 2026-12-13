/**
 * @file tests/unit/test_tray_apply_queue.cpp
 * @brief §REVIEW-1213 U057#2：常駐圖示更新改由專用執行緒套用，呼叫者（含托盤執行緒）不會被擋住。
 */
#include "../tests_common.h"

#include <src/tray_apply_queue.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using system_tray::apply_worker_t;

namespace {
  template<class Pred>
  bool wait_until(Pred p, std::chrono::milliseconds limit = 5000ms) {
    auto end = std::chrono::steady_clock::now() + limit;
    while (!p()) {
      if (std::chrono::steady_clock::now() > end) {
        return false;
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }
}  // namespace

TEST(TrayApplyWorker, AppliesInPostOrder) {
  std::mutex mu;
  std::vector<std::string> seen;
  apply_worker_t<std::string> w([&](std::string &s) {
    std::lock_guard<std::mutex> lg(mu);
    seen.push_back(s);
  });
  EXPECT_TRUE(w.post("a"));
  EXPECT_TRUE(w.post("b"));
  ASSERT_TRUE(wait_until([&] {
    std::lock_guard<std::mutex> lg(mu);
    return seen.size() == 2;
  }));
  w.stop();
  EXPECT_EQ(seen[0], "a");
  EXPECT_EQ(seen[1], "b");
  EXPECT_FALSE(w.post("c"));  // 停止後不再接
}

// 重現死結的情境：套用（tray_update）同步等「托盤執行緒」回到 main loop；
// 托盤執行緒此時在選單回呼裡更新常駐圖示，呼叫端還持著一把外層鎖（s_tray_mtx／running_sessions_mtx）。
// 舊做法兩邊互等；新做法排隊後立刻返回。
TEST(TrayApplyWorker, CallerNeverBlocksWhileApplyWaitsOnTrayThread) {
  std::mutex mu;
  std::condition_variable cv;
  bool tray_loop_ran = false;
  bool applying_first = false;
  std::vector<std::string> seen;

  apply_worker_t<std::string> w([&](std::string &s) {
    std::unique_lock<std::mutex> lk(mu);
    seen.push_back(s);
    if (s == "bg") {
      applying_first = true;
      cv.notify_all();
      cv.wait_for(lk, 5s, [&] {
        return tray_loop_ran;
      });
    }
  });

  std::mutex outer;  // 模擬 s_tray_mtx
  {
    std::lock_guard<std::mutex> lg(outer);
    EXPECT_TRUE(w.post("bg"));
  }
  {
    std::unique_lock<std::mutex> lk(mu);
    ASSERT_TRUE(cv.wait_for(lk, 5s, [&] {
      return applying_first;
    }));
  }

  // 托盤執行緒：持外層鎖排一筆，必須馬上返回
  auto t0 = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lg(outer);
    EXPECT_TRUE(w.post("tray"));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 500ms);
  EXPECT_EQ(w.pending(), 1u);

  {
    std::lock_guard<std::mutex> lk(mu);
    tray_loop_ran = true;
  }
  cv.notify_all();

  ASSERT_TRUE(wait_until([&] {
    std::lock_guard<std::mutex> lg(mu);
    return seen.size() == 2;
  }));
  w.stop();
  EXPECT_EQ(seen[0], "bg");
  EXPECT_EQ(seen[1], "tray");
}

TEST(TrayApplyWorker, ThrowingApplyDoesNotStopWorker) {
  std::atomic<int> ok {0};
  apply_worker_t<int> w([&](int &v) {
    if (v == 1) {
      throw std::runtime_error("boom");
    }
    ok += v;
  });
  w.post(1);
  w.post(2);
  ASSERT_TRUE(wait_until([&] {
    return ok.load() == 2;
  }));
}

TEST(TrayApplyWorker, ManyThreadsKeepOrderUnderOuterLock) {
  std::mutex seen_mu;
  std::vector<int> seen;
  apply_worker_t<int> w([&](int &v) {
    std::lock_guard<std::mutex> lg(seen_mu);
    seen.push_back(v);
  });
  std::mutex outer;
  int next = 0;
  auto worker = [&] {
    for (int i = 0; i < 100; ++i) {
      std::lock_guard<std::mutex> lg(outer);
      w.post(next++);
    }
  };
  std::thread a(worker), b(worker), c(worker);
  a.join();
  b.join();
  c.join();
  ASSERT_TRUE(wait_until([&] {
    std::lock_guard<std::mutex> lg(seen_mu);
    return seen.size() == 300;
  }));
  for (int i = 0; i < 300; ++i) {
    EXPECT_EQ(seen[i], i);
  }
}

TEST(TrayApplyWorker, DetachOnExitDoesNotWaitForStuckApply) {
  auto release = std::make_shared<std::atomic<bool>>(false);
  auto *w = new apply_worker_t<int>([release](int &) {
    while (!release->load()) {
      std::this_thread::sleep_for(1ms);
    }
  });
  w->post(1);
  std::this_thread::sleep_for(20ms);
  auto t0 = std::chrono::steady_clock::now();
  w->detach_on_exit();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 500ms);
  EXPECT_FALSE(w->post(2));
  release->store(true);
  // 刻意不 delete：與 system_tray 的用法相同（套用執行緒已 detach，仍參照這個物件）
}
