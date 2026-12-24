/**
 * @file tests/unit/test_media_roots_probe.cpp
 * @brief /viple/media/roots 的總時限探測（src/media_share_at.h 的 deadline_runner_t）與逾時名稱。
 */
#include <gtest/gtest.h>

#include <src/media_share_at.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace probe = media_share::probe;
using namespace std::chrono_literals;

TEST(MediaRootsProbeTest, FastJobsKeepOrderAndSkippedStaysOut) {
  probe::deadline_runner_t<int> runner;
  std::vector<probe::deadline_runner_t<int>::request_t> requests;
  requests.push_back({"first", []() -> std::optional<int> { return 11; }});
  requests.push_back({"skipped", []() -> std::optional<int> { return std::nullopt; }});
  requests.push_back({"third", []() -> std::optional<int> { return 33; }});
  const auto out = runner.run(requests, 1000ms);
  ASSERT_EQ(out.size(), 3u);
  EXPECT_EQ(out[0].state, probe::state_e::ok);
  ASSERT_TRUE(out[0].payload.has_value());
  EXPECT_EQ(*out[0].payload, 11);
  EXPECT_EQ(out[1].state, probe::state_e::skipped);
  EXPECT_FALSE(out[1].payload.has_value());
  EXPECT_EQ(out[2].state, probe::state_e::ok);
  ASSERT_TRUE(out[2].payload.has_value());
  EXPECT_EQ(*out[2].payload, 33);
}

TEST(MediaRootsProbeTest, SlowJobTimesOutButOthersStillListAndInFlightIsReused) {
  probe::deadline_runner_t<int> runner;
  auto release = std::make_shared<std::atomic<bool>>(false);
  auto started = std::make_shared<std::atomic<bool>>(false);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  auto invocations = std::make_shared<std::atomic<int>>(0);
  probe::deadline_runner_t<int>::work_t slow = [release, started, finished, invocations]() -> std::optional<int> {
    invocations->fetch_add(1);
    started->store(true);
    while (!release->load()) {
      std::this_thread::sleep_for(1ms);
    }
    finished->store(true);
    return 7;
  };

  const auto t0 = std::chrono::steady_clock::now();
  const auto first = runner.run({{"slow", slow}, {"fast", []() -> std::optional<int> { return 42; }}}, 80ms);
  const auto first_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(first[0].state, probe::state_e::timed_out);
  EXPECT_EQ(first[1].state, probe::state_e::ok);
  ASSERT_TRUE(first[1].payload.has_value());
  EXPECT_EQ(*first[1].payload, 42);
  EXPECT_LT(first_ms, 400);

  for (int i = 0; i < 200 && !started->load(); i++) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_TRUE(started->load());

  // 仍在跑的同一個 key 不重開探測，且已過它自己的時限就立刻回逾時，不再等第二次
  const auto t1 = std::chrono::steady_clock::now();
  const auto second = runner.run({{"slow", slow}}, 80ms);
  const auto second_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
  ASSERT_EQ(second.size(), 1u);
  EXPECT_EQ(second[0].state, probe::state_e::timed_out);
  EXPECT_EQ(invocations->load(), 1);
  EXPECT_LT(second_ms, 60);

  release->store(true);
  for (int i = 0; i < 400 && !finished->load(); i++) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_TRUE(finished->load());

  // 上一次完成後，下一次查詢重新探測並拿到結果
  const auto third = runner.run({{"slow", slow}}, 500ms);
  ASSERT_EQ(third.size(), 1u);
  EXPECT_EQ(third[0].state, probe::state_e::ok);
  ASSERT_TRUE(third[0].payload.has_value());
  EXPECT_EQ(*third[0].payload, 7);
  EXPECT_EQ(invocations->load(), 2);
}

TEST(MediaRootsProbeTest, ThrowingJobBecomesSkipped) {
  probe::deadline_runner_t<int> runner;
  std::vector<probe::deadline_runner_t<int>::request_t> requests;
  requests.push_back({"throws", []() -> std::optional<int> { throw std::runtime_error("probe failed"); }});
  requests.push_back({"ok", []() -> std::optional<int> { return 1; }});
  const auto out = runner.run(requests, 1000ms);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].state, probe::state_e::skipped);
  EXPECT_EQ(out[1].state, probe::state_e::ok);
}

TEST(MediaRootsProbeTest, TimedOutRootNameComesFromConfiguredPath) {
  EXPECT_EQ(media_share::configured_root_name("C:\\Media\\Movies"), "Movies");
  EXPECT_EQ(media_share::configured_root_name("/mnt/share/"), "share");
  EXPECT_EQ(media_share::configured_root_name("Movies"), "Movies");
  EXPECT_EQ(media_share::configured_root_name("\\\\server\\share\\clips\\"), "clips");
  EXPECT_EQ(media_share::configured_root_name(""), "");
  EXPECT_EQ(media_share::configured_root_name("///"), "");
}
