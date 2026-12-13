/**
 * @file tests/unit/test_relay_tunnel.cpp
 * @brief §REVIEW-1214：host 經 relay 的 WebSocket 送時的碼率上限（relay_tunnel_rate.h）與
 *        還沒有 session 接手的 relay flow 通知暫存（relay_pending_flows.h）。兩個都是純邏輯。
 */
#include "../tests_common.h"

#include <src/relay_pending_flows.h>
#include <src/relay_tunnel_rate.h>

#include <cstdint>
#include <string>

namespace {
  TEST(RelayTunnelRate, CapsOnlyOnWebSocket) {
    EXPECT_EQ(relay_tunnel_rate::cap_kbps(false, 20000), 20000);
    EXPECT_EQ(relay_tunnel_rate::cap_kbps(true, 20000), relay_tunnel_rate::k_ws_cap_kbps);
    EXPECT_EQ(relay_tunnel_rate::cap_kbps(true, 1000), 1000);  // 本來就比上限低
    EXPECT_EQ(relay_tunnel_rate::cap_kbps(true, 0), 0);
    EXPECT_EQ(relay_tunnel_rate::k_ws_cap_kbps, 1500);  // 與 client 的 kWsTunnelBitrateCapKbps 一致
  }

  TEST(RelayTunnelRate, LowerOnlyWhenAboveCap) {
    // UDP 或沒有隧道：不動
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(false, 20000, 20000), 0);
    // WebSocket、還沒調整過（applied=0，編碼器跑設定值）：壓到上限
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 0, 20000), 1500);
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 8000, 20000), 1500);
    // 已經在上限或更低：不動（每一輪都檢查，不可重複觸發）
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 1500, 20000), 0);
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 1200, 20000), 0);
    // 設定值本來就低於上限
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 0, 1000), 0);
    EXPECT_EQ(relay_tunnel_rate::lower_to_kbps(true, 0, 0), 0);
  }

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
