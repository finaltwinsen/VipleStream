/**
 * @file tests/unit/test_host_stall_observe.cpp
 * @brief §HOST-STALL：observe() 要把 classify() 的不確定範圍帶回給廣播端（src/host_stall.h）。
 */
#include <gtest/gtest.h>

#include "src/host_stall.h"

namespace {
  namespace hs = host_stall;
  constexpr std::int64_t k_ms = 1'000'000;
  constexpr std::int64_t k_period = hs::frame_period_ns(144, 0, 1);

  hs::frame_record_t make_frame(std::int64_t idx, std::int64_t present_ns) {
    hs::frame_record_t r;
    r.frame_index = idx;
    r.new_image = true;
    r.period_ns = k_period;
    r.present_ns = present_ns;
    r.ready_ns = present_ns + 1 * k_ms;
    r.convert_end_ns = r.ready_ns + 500 * 1000;
    r.encode_start_ns = r.convert_end_ns + 100 * 1000;
    r.encode_end_ns = r.encode_start_ns + 4 * k_ms;
    r.pop_ns = r.encode_end_ns + 200 * 1000;
    r.first_send_ns = r.pop_ns + 800 * 1000;
    r.send_end_ns = r.first_send_ns + 1500 * 1000;
    return r;
  }
}  // namespace

TEST(HostStallObserve, CarriesCertainStage) {
  hs::recorder_t rec;
  const auto prev = make_frame(10, 1'000 * k_ms);
  auto cur = make_frame(11, prev.present_ns + k_period);
  cur.encode_end_ns += 50 * k_ms;
  cur.pop_ns += 50 * k_ms;
  cur.first_send_ns += 50 * k_ms;
  cur.send_end_ns += 50 * k_ms;

  EXPECT_FALSE(rec.observe(prev).stall);
  const auto obs = rec.observe(cur);
  ASSERT_TRUE(obs.stall);
  EXPECT_FALSE(obs.uncertain);
  EXPECT_EQ(obs.stage, hs::stage_e::encode);
  EXPECT_EQ(obs.stage_first, hs::stage_e::encode);
  EXPECT_EQ(obs.stage_last, hs::stage_e::encode);
}

TEST(HostStallObserve, CarriesUncertainRange) {
  hs::recorder_t rec;
  auto prev = make_frame(20, 2'000 * k_ms);
  auto cur = make_frame(21, prev.present_ns + k_period);
  cur.encode_end_ns += 50 * k_ms;
  cur.pop_ns += 50 * k_ms;
  cur.first_send_ns += 50 * k_ms;
  cur.send_end_ns += 50 * k_ms;
  prev.ready_ns = prev.convert_end_ns = 0;
  cur.ready_ns = cur.convert_end_ns = 0;

  EXPECT_FALSE(rec.observe(prev).stall);
  const auto obs = rec.observe(cur);
  ASSERT_TRUE(obs.stall);
  EXPECT_TRUE(obs.uncertain);
  EXPECT_EQ(obs.stage, hs::stage_e::none);
  EXPECT_EQ(obs.stage_first, hs::stage_e::capture);
  EXPECT_EQ(obs.stage_last, hs::stage_e::encode);
}
