/**
 * @file tests/unit/test_relay_tcp_tunnel.cpp
 * @brief §REVIEW-1224 P3-1／P3-3：中繼 RTSP 隧道迴圈的等待與換場判斷（src/relay_tcp_tunnel.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_relay_tcp_tunnel（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/relay_tcp_tunnel.h>

using namespace std::chrono_literals;

namespace {
  using relay_tunnel::got_e;
  using relay_tunnel::state_t;

  const relay_tunnel::clock::time_point t0 {1000s};

  // 走完一個請求：重新連線 → 內容 → 回應 → 關閉
  void one_request(state_t &s, relay_tunnel::clock::time_point at) {
    s.on_open(true, at);
    s.on_request(at);
    s.on_reply(at);
    s.on_local_closed(at);
  }
}  // namespace

// 開隧道、重新連線之後不等本機：請求內容還在中繼那邊，等本機就是白等（原本每個請求固定 500 ms）
TEST(RelayTcpTunnel, DoesNotWaitForLocalBeforeTheRequest) {
  state_t s {t0};
  s.on_open(true, t0);
  for (auto g : {got_e::none, got_e::request, got_e::other}) {
    EXPECT_EQ(s.local_wait_ms(g), 0);
  }
  EXPECT_EQ(s.ws_wait_ms(), relay_tunnel::k_ws_wait_ms);

  one_request(s, t0);
  s.on_open(true, t0 + 100ms);  // 第 2 個請求的 reconnect
  EXPECT_FALSE(s.awaiting());
  EXPECT_EQ(s.local_wait_ms(got_e::other), 0);
}

// 請求送進本機之後到看見關閉為止都在等；收到回應不算結束（伺服器回完才關）
TEST(RelayTcpTunnel, WaitsFromRequestUntilClose) {
  state_t s {t0};
  s.on_open(true, t0);
  s.on_request(t0);
  EXPECT_TRUE(s.awaiting());
  EXPECT_EQ(s.local_wait_ms(got_e::request), relay_tunnel::k_local_wait_ms);
  EXPECT_EQ(s.local_wait_ms(got_e::none), relay_tunnel::k_local_wait_ms);
  EXPECT_EQ(s.ws_wait_ms(), relay_tunnel::k_ws_wait_awaiting_ms);
  s.on_request(t0 + 1ms);  // 分段送的第二段
  EXPECT_TRUE(s.awaiting());
  s.on_reply(t0 + 2ms);
  EXPECT_TRUE(s.awaiting());
  s.on_local_closed(t0 + 3ms);
  EXPECT_FALSE(s.awaiting());
  EXPECT_EQ(s.local_wait_ms(got_e::none), 0);
  EXPECT_EQ(s.ws_wait_ms(), relay_tunnel::k_ws_wait_ms);
}

// 等回應期間夾雜別的訊框（另一場的輸入）：那一輪不等本機，後面排著的才不會積壓
TEST(RelayTcpTunnel, OtherFramesAreNotHeldUp) {
  state_t s {t0};
  s.on_open(true, t0);
  s.on_request(t0);
  EXPECT_EQ(s.local_wait_ms(got_e::other), 0);
}

// 回應還沒回完就重新連線：舊的不等了
TEST(RelayTcpTunnel, ReconnectDropsThePendingRequest) {
  state_t s {t0};
  s.on_open(true, t0);
  s.on_request(t0);
  s.on_open(true, t0 + 10ms);
  EXPECT_FALSE(s.awaiting());
}

// 本機連不上：沒有連線可以等
TEST(RelayTcpTunnel, FailedConnectNeverAwaits) {
  state_t s {t0};
  s.on_open(false, t0);
  s.on_request(t0);
  EXPECT_FALSE(s.awaiting());
  EXPECT_EQ(s.local_wait_ms(got_e::request), 0);
}

TEST(RelayTcpTunnel, IdleTimeoutCountsFromTheLastActivity) {
  state_t s {t0};
  one_request(s, t0 + 5s);
  EXPECT_FALSE(s.idle_expired(t0 + 34s));
  EXPECT_TRUE(s.idle_expired(t0 + 35s));
}

// 交握做完、client 沒通知：新的開場可以接手（原本 30 秒內一律回絕）
TEST(RelayTcpTunnel, FinishedHandshakeCanBeReplaced) {
  state_t s {t0};
  for (int i = 0; i < 5; ++i) {
    one_request(s, t0 + i * 100ms);
  }
  EXPECT_FALSE(s.replaceable(t0 + 1s));
  EXPECT_TRUE(s.replaceable(t0 + 10s));
}

// 交握途中兩個請求之間的空檔（約一個往返）不可以被別台的開場換掉
TEST(RelayTcpTunnel, GapBetweenRequestsIsNotReplaced) {
  state_t s {t0};
  one_request(s, t0);
  EXPECT_FALSE(s.replaceable(t0 + 600ms));
  s.on_open(true, t0 + 700ms);
  EXPECT_FALSE(s.replaceable(t0 + 2900ms));  // 剛重新連線，請求還在路上
}

// 正在等回應的永遠不換；開到一半就放棄的（連上了但一直沒有請求）5 秒後可以換
TEST(RelayTcpTunnel, BusyIsKeptAndAbandonedIsReplaced) {
  state_t busy {t0};
  busy.on_open(true, t0);
  busy.on_request(t0);
  EXPECT_FALSE(busy.replaceable(t0 + 29s));

  state_t unused {t0};
  unused.on_open(true, t0);
  EXPECT_FALSE(unused.replaceable(t0 + 4s));
  EXPECT_TRUE(unused.replaceable(t0 + 5s));
}
