/**
 * @file tests/unit/test_task_waker.cpp
 * @brief 延遲工作的叫醒（src/task_waker.h、src/thread_pool.h）：準時，而且等待期間少醒來。
 */
#include "../tests_common.h"

#include <src/task_waker.h>
#include <src/thread_pool.h>

#include <atomic>
#include <future>

using namespace std::chrono_literals;
using thread_pool_util::next_nap;

namespace {
  using dur = std::chrono::steady_clock::duration;

  struct run_t {
    int wakes = 0;
    dur late {};
  };

  /// 一件 due 之後到期的工作，照 _waker_main 的順序走：條件變數每次都晚 cv_late，高精度計時器準時
  run_t run_one(dur due, dur cv_late) {
    run_t r;
    dur now {};
    while (now < due) {
      const auto nap = next_nap(due - now);
      EXPECT_GT(nap.length, dur::zero());
      now += nap.length + (nap.interruptible ? cv_late : dur::zero());
      ++r.wakes;
    }
    r.late = now - due;
    return r;
  }
}  // namespace

TEST(TaskWakerTest, ShortDelaysOnlyUseThePreciseTimer) {
  // 滑鼠左鍵放開是 10 ms：完全不碰條件變數，跟以前一樣
  for (auto due = 1ms; due <= 35ms; ++due) {
    const auto nap = next_nap(due);
    EXPECT_FALSE(nap.interruptible) << due.count();
    EXPECT_LE(nap.length, 2ms);
  }
  EXPECT_EQ(next_nap(500us).length, 500us);  // 不會睡過頭
}

TEST(TaskWakerTest, NeverLateEvenWhenTheConditionVariableIs) {
  for (const dur cv_late : {dur(0ms), dur(1ms), dur(8ms), dur(16ms), dur(34ms)}) {
    for (auto due = 1ms; due <= 600ms; due += 7ms) {
      EXPECT_EQ(run_one(due, cv_late).late, dur::zero()) << due.count();
    }
  }
}

TEST(TaskWakerTest, WakesAFewTimesInsteadOfFifty) {
  // DS4 手把每 100 ms 重送一次：以前每 2 ms 醒一次，一輪 50 次
  EXPECT_LE(run_one(100ms, 0ms).wakes, 19);
  EXPECT_LE(run_one(100ms, 14ms).wakes, 12);  // Windows 的條件變數比較晚醒，要補的更少
  EXPECT_LE(run_one(10s, 0ms).wakes, 19);  // 等很久也一樣
}

TEST(TaskWakerTest, RunsDelayedTasksInTheirOwnTime) {
  thread_pool_util::ThreadPool pool(1);
  const auto start = std::chrono::steady_clock::now();
  std::promise<std::chrono::steady_clock::duration> ran;
  auto f = ran.get_future();
  pool.pushDelayed([&]() {
    ran.set_value(std::chrono::steady_clock::now() - start);
  }, 120ms);
  ASSERT_EQ(f.wait_for(5s), std::future_status::ready);
  EXPECT_GE(f.get(), 120ms);  // 不可以提早
}

TEST(TaskWakerTest, AnEarlierTaskPushedDuringALongWaitIsNotHeldBack) {
  thread_pool_util::ThreadPool pool(1);
  std::atomic<bool> late_ran {false};
  const auto late = pool.pushDelayed([&]() {
    late_ran = true;
  }, 30s);
  std::this_thread::sleep_for(50ms);  // 叫醒執行緒已經進入長的等待

  std::promise<void> early;
  auto f = early.get_future();
  pool.pushDelayed([&]() {
    early.set_value();
  }, 10ms);
  EXPECT_EQ(f.wait_for(5s), std::future_status::ready);  // 沒有人叫醒的話要等到 30 秒那件
  EXPECT_FALSE(late_ran);
  EXPECT_TRUE(pool.cancel(late.task_id));
}

TEST(TaskWakerTest, StopsAtOnceDuringALongWait) {
  const auto start = std::chrono::steady_clock::now();
  {
    thread_pool_util::ThreadPool pool(1);
    const auto id = pool.pushDelayed([]() {}, 30s).task_id;
    std::this_thread::sleep_for(50ms);
    pool.stop();
    pool.join();
    pool.cancel(id);
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}
