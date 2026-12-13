/**
 * @file tests/unit/test_nvenc_inflight_wait.cpp
 * @brief §REVIEW-1214 U047#4：還在飛的 NVENC 編碼等到完成或裝置遺失，沒遺失時有上限。
 */
#include "../tests_common.h"

#include <src/nvenc/nvenc_inflight_wait.h>

using nvenc::inflight_wait_result;
using nvenc::wait_inflight;

TEST(NvencInflightWait, CompletesOnThirdStep) {
  int waits = 0, steps = 0;
  auto r = wait_inflight([&](uint32_t ms) { EXPECT_EQ(ms, 1000u); return ++waits == 3; }, [] { return false; }, [&](uint32_t) { ++steps; }, 1000, 5);
  EXPECT_EQ(r, inflight_wait_result::done);
  EXPECT_EQ(waits, 3);
  EXPECT_EQ(steps, 3);
}

TEST(NvencInflightWait, DeviceLostStopsWaitingImmediately) {
  int waits = 0;
  auto r = wait_inflight([&](uint32_t) { ++waits; return false; }, [] { return true; }, [](uint32_t) {}, 1000, 5);
  EXPECT_EQ(r, inflight_wait_result::device_lost);
  EXPECT_EQ(waits, 0);
}

TEST(NvencInflightWait, DeviceLostMidwayStops) {
  int waits = 0;
  auto r = wait_inflight([&](uint32_t) { ++waits; return false; }, [&] { return waits >= 2; }, [](uint32_t) {}, 1000, 10);
  EXPECT_EQ(r, inflight_wait_result::device_lost);
  EXPECT_EQ(waits, 2);
}

TEST(NvencInflightWait, BoundedWhenDeviceStaysAlive) {
  int waits = 0;
  auto r = wait_inflight([&](uint32_t) { ++waits; return false; }, [] { return false; }, [](uint32_t) {}, 1000, 5);
  EXPECT_EQ(r, inflight_wait_result::timeout);
  EXPECT_EQ(waits, 5);
}

TEST(NvencInflightWait, LostDuringLastStepReportedAsLost) {
  int waits = 0;
  auto r = wait_inflight([&](uint32_t) { ++waits; return false; }, [&] { return waits >= 3; }, [](uint32_t) {}, 1000, 3);
  EXPECT_EQ(r, inflight_wait_result::device_lost);
}

TEST(NvencInflightWait, ZeroStepsJustChecksDevice) {
  auto r = wait_inflight([](uint32_t) { return true; }, [] { return false; }, [](uint32_t) {}, 1000, 0);
  EXPECT_EQ(r, inflight_wait_result::timeout);
}
