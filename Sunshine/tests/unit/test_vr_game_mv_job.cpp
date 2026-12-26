/**
 * @file tests/unit/test_vr_game_mv_job.cpp
 * @brief §VR-GAME-MV 單元測試：背景 MV 壓縮工作的等待（完成等得到、失敗立刻回報、pending 逾時）。
 */
#include "../tests_common.h"

#include <chrono>
#include <cstdint>
#include <thread>

#include <src/vr/vr_game_mv_job.h>

namespace {
  using namespace std::chrono_literals;
  using job_t = video::vr_game_mv_job_t;
  using state_t = job_t::wait_state_t;
  using clock = std::chrono::steady_clock;
}  // namespace

TEST(VrGameMvJob, CompletesAtTwoAndAHalfMs) {
  auto job = std::make_shared<job_t>();
  std::thread worker([job] {
    // 不靠 sleep_for：Windows 的計時器粒度可能把 2.5 ms 拉成十幾 ms，用忙等到時間到再發布
    const auto until = clock::now() + 2500us;
    while (clock::now() < until) {
      std::this_thread::yield();
    }
    job->compressed = {1, 2, 3};
    job->state.store(job_t::ready, std::memory_order_release);
  });
  // 等待上限給得比 4 ms 寬：這裡驗證的是「完成時等得到」，不是邊界；
  // 4 ms 邊界由下面 pending 的逾時測試涵蓋，機器忙時才不會把正常完成誤判成逾時
  const auto st = job->wait_state(40ms);
  worker.join();
  EXPECT_EQ(st, state_t::ready);
  EXPECT_FALSE(job->compressed.empty());
  EXPECT_TRUE(job->wait_ready(0us));
}

TEST(VrGameMvJob, FailedReturnsFailedImmediately) {
  auto job = std::make_shared<job_t>();
  job->state.store(job_t::failed, std::memory_order_release);
  const auto begin = clock::now();
  const auto st = job->wait_state(4ms);
  const auto elapsed = clock::now() - begin;
  EXPECT_EQ(st, state_t::failed);
  EXPECT_FALSE(job->wait_ready(4ms));
  EXPECT_LT(elapsed, 2ms);
}

TEST(VrGameMvJob, PendingTimesOutAroundFourMs) {
  auto job = std::make_shared<job_t>();
  const auto begin = clock::now();
  const auto st = job->wait_state(4ms);
  const auto elapsed = clock::now() - begin;
  EXPECT_EQ(st, state_t::timeout);
  EXPECT_FALSE(job->wait_ready(4ms));
  EXPECT_GE(elapsed, 3ms);
  // 上限給寬，避免機器忙或睡眠粒度讓幾毫秒的等待被誤判
  EXPECT_LE(elapsed, 250ms);
}
