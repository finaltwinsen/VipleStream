/**
 * @file tests/unit/test_ctrl_wake.cpp
 * @brief §REVIEW-1224 P3-2：叫醒控制迴圈（src/ctrl_wake.h）與佇列的 set_on_raise。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_ctrl_wake（只依賴標頭；socket 只用 127.0.0.1）。
 */
#include "../tests_common.h"

#include <src/ctrl_wake.h>
#include <src/thread_safe.h>

#include <thread>

namespace {
  sockaddr_in v4(std::uint32_t host_order, std::uint16_t port) {
    sockaddr_in a {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(host_order);
    a.sin_port = htons(port);
    return a;
  }

  std::string target_text(const void *bound) {
    const auto t = ctrl_wake::target_for(static_cast<const sockaddr *>(bound));
    if (!t) {
      return "none";
    }
    if (t->addr.ss_family == AF_INET) {
      const auto &a = reinterpret_cast<const sockaddr_in &>(t->addr);
      const std::uint32_t ip = ntohl(a.sin_addr.s_addr);
      return std::to_string(ip >> 24) + '.' + std::to_string((ip >> 16) & 255) + '.' + std::to_string((ip >> 8) & 255) + '.' +
             std::to_string(ip & 255) + ':' + std::to_string(ntohs(a.sin_port));
    }
    const auto &a = reinterpret_cast<const sockaddr_in6 &>(t->addr);
    return "v6:" + std::to_string(ntohs(a.sin6_port));
  }

  // 假的控制埠：綁在 127.0.0.1、不等待地讀
  struct fake_port_t {
    ctrl_wake::native_socket_t s = ctrl_wake::k_no_socket;
    sockaddr_in addr {};

    fake_port_t() {
#ifdef _WIN32
      WSADATA w;
      WSAStartup(MAKEWORD(2, 2), &w);
#endif
      s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
      addr = v4(INADDR_LOOPBACK, 0);
      EXPECT_EQ(::bind(s, (sockaddr *) &addr, sizeof(addr)), 0);
      socklen_t n = sizeof(addr);
      EXPECT_EQ(::getsockname(s, (sockaddr *) &addr, &n), 0);
#ifdef _WIN32
      DWORD tv = 200;
#else
      timeval tv {0, 200'000};
#endif
      ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof(tv));
    }

    ~fake_port_t() {
#ifdef _WIN32
      ::closesocket(s);
#else
      ::close(s);
#endif
    }

    // 收一包交給 intercept；沒收到（200 ms）回 false
    bool pump(ctrl_wake::waker_t &w) {
      char buf[64];
      const auto n = ::recv(s, buf, sizeof(buf), 0);
      return n > 0 && w.intercept(buf, static_cast<std::size_t>(n));
    }
  };

  const ctrl_wake::token_t token {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  int notified = 0;
}  // namespace

TEST(CtrlWake, TargetFollowsTheBindAddress) {
  const auto any4 = v4(INADDR_ANY, 48010);
  EXPECT_EQ(target_text(&any4), "127.0.0.1:48010");
  const auto one4 = v4(0x0A000005, 48010);
  EXPECT_EQ(target_text(&one4), "10.0.0.5:48010");

  sockaddr_in6 any6 {};
  any6.sin6_family = AF_INET6;
  any6.sin6_port = htons(48010);
  EXPECT_EQ(target_text(&any6), "127.0.0.1:48010");  // 雙協定 socket

  sockaddr_in6 mapped = any6;
  auto *b = reinterpret_cast<std::uint8_t *>(&mapped.sin6_addr);
  b[10] = b[11] = 0xFF;
  b[12] = 10;
  b[15] = 5;
  EXPECT_EQ(target_text(&mapped), "10.0.0.5:48010");

  sockaddr_in6 one6 = any6;
  reinterpret_cast<std::uint8_t *>(&one6.sin6_addr)[15] = 1;
  EXPECT_EQ(target_text(&one6), "v6:48010");

  sockaddr other {};
  EXPECT_EQ(target_text(&other), "none");
}

TEST(CtrlWake, OnlyTheTokenWakes) {
  fake_port_t port;
  ctrl_wake::waker_t w;
  ASSERT_TRUE(w.open((sockaddr *) &port.addr, token));
  EXPECT_FALSE(w.intercept(token.data(), token.size() - 1));
  auto wrong = token;
  wrong[7] ^= 1;
  EXPECT_FALSE(w.intercept(wrong.data(), wrong.size()));
  EXPECT_FALSE(w.take_woken());
  EXPECT_TRUE(w.intercept(token.data(), token.size()));
  EXPECT_TRUE(w.take_woken());
  EXPECT_FALSE(w.take_woken());  // 只算一次：下一個事件要照常處理
  w.close();
}

// 還沒被看到之前只送一個封包；控制迴圈開始新的一輪之後，下一個要求再送
TEST(CtrlWake, OnePacketPerRound) {
  fake_port_t port;
  ctrl_wake::waker_t w;
  ASSERT_TRUE(w.open((sockaddr *) &port.addr, token));
  EXPECT_EQ(w.begin_round(), 0);

  std::thread {[&w]() {
    w.wake();
    w.wake();
    w.wake();
  }}.join();
  EXPECT_TRUE(port.pump(w));
  EXPECT_FALSE(port.pump(w));
  EXPECT_EQ(w.take_wakes(), 1u);
  EXPECT_NE(w.begin_round(), 0);
  EXPECT_EQ(w.begin_round(), 0);

  w.wake();
  EXPECT_TRUE(port.pump(w));
  w.close();
}

// 沒開成功或已經關掉：呼叫不會出事，等的時間照樣記得下來
TEST(CtrlWake, ClosedIsHarmless) {
  ctrl_wake::waker_t w;
  w.wake();
  EXPECT_NE(w.begin_round(), 0);
  sockaddr other {};
  EXPECT_FALSE(w.open(&other, token));
  const ctrl_wake::token_t zero {};
  EXPECT_FALSE(w.intercept(zero.data(), zero.size()));
  w.wake();
  w.close();
}

TEST(CtrlWake, LatencySummary) {
  ctrl_wake::latency_t l;
  EXPECT_TRUE(l.empty());
  for (int i = 1; i <= 100; ++i) {
    l.add(i);
  }
  const auto s = l.take();
  EXPECT_EQ(s.n, 100u);
  EXPECT_EQ(s.p50_us, 51);
  EXPECT_EQ(s.p95_us, 96);
  EXPECT_EQ(s.max_us, 100);
  EXPECT_TRUE(l.empty());
  EXPECT_EQ(l.take().max_us, 0);
}

// 佇列的通知：放得進去才通知；預設沒有；停掉之後不再通知
TEST(CtrlWake, QueueNotifiesAfterRaise) {
  safe::queue_t<int> q {2, safe::queue_t<int>::overflow_policy_e::reject};
  notified = 0;
  q.raise(1);
  EXPECT_EQ(notified, 0);
  q.set_on_raise([]() {
    ++notified;
  });
  q.raise(2);
  EXPECT_EQ(notified, 1);
  EXPECT_FALSE(q.raise(3));  // 滿了
  EXPECT_EQ(notified, 1);
  q.stop();
  EXPECT_FALSE(q.raise(4));
  EXPECT_EQ(notified, 1);
}
