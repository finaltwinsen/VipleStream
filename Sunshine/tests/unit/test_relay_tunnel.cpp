/**
 * @file tests/unit/test_relay_tunnel.cpp
 * @brief §REVIEW-1214：還沒有 session 接手的 relay flow 通知暫存（relay_pending_flows.h，純邏輯）。
 */
#include "../tests_common.h"

#include <src/relay_pending_flows.h>

#include <cstdint>
#include <string>

namespace {
  struct fake_flow_t {
    std::uint16_t flow_id = 0;
    std::string tag;
  };

  using clock_t_ = std::chrono::steady_clock;

  TEST(RelayPendingFlows, ClosedFlowIsNotHandedOut) {
    relay_pending::pending_flows_t<fake_flow_t> p;
    const auto t0 = clock_t_::time_point {} + std::chrono::hours(1);
    p.push({1, "stale"}, t0);
    p.push({2, "live"}, t0);
    EXPECT_TRUE(p.erase(1));  // relay 關掉 flow 1
    EXPECT_FALSE(p.erase(1));
    EXPECT_FALSE(p.erase(77));  // 不在暫存裡（例如我們自己 close_flow 的回音）：什麼都不做
    const auto out = p.take(t0);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].flow_id, 2);
    EXPECT_EQ(p.size(), 0u);
  }

  TEST(RelayPendingFlows, BoundedDropsOldest) {
    relay_pending::pending_flows_t<fake_flow_t> p;
    const auto t0 = clock_t_::time_point {} + std::chrono::hours(1);
    std::size_t dropped = 0;
    for (std::uint16_t i = 1; i <= 20; i++) {
      dropped += p.push({i, ""}, t0);
    }
    EXPECT_EQ(p.size(), relay_pending::k_max);
    EXPECT_EQ(dropped, 20u - relay_pending::k_max);
    const auto out = p.take(t0);
    ASSERT_EQ(out.size(), relay_pending::k_max);
    EXPECT_EQ(out.front().flow_id, 20 - relay_pending::k_max + 1);  // 留下最新的
    EXPECT_EQ(out.back().flow_id, 20);
  }

  TEST(RelayPendingFlows, OldEntriesExpire) {
    relay_pending::pending_flows_t<fake_flow_t> p;
    const auto t0 = clock_t_::time_point {} + std::chrono::hours(1);
    p.push({1, ""}, t0);
    p.push({2, ""}, t0 + std::chrono::seconds(50));
    // 70 秒時第一筆已超過 60 秒
    const auto out = p.take(t0 + std::chrono::seconds(70));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].flow_id, 2);
  }

  TEST(RelayPendingFlows, SameIdReplacesOld) {
    relay_pending::pending_flows_t<fake_flow_t> p;
    const auto t0 = clock_t_::time_point {} + std::chrono::hours(1);
    p.push({5, "old"}, t0);
    p.push({6, ""}, t0);
    p.push({5, "new"}, t0);
    const auto out = p.take(t0);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].flow_id, 6);
    EXPECT_EQ(out[1].tag, "new");
  }
}  // namespace
