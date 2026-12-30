/**
 * @file tests/unit/test_quic_linux_sock.cpp
 * @brief §MPQUIC-LINUX：真的在 loopback 上收發。127.0.0.0/8 整段都是本機，剛好當成「主機有兩個位址」。
 *
 * 其他平台編成空的。單獨編：g++ -std=c++20 -DVIPLE_STANDALONE tests/unit/test_quic_linux_sock.cpp -Isrc
 */
#ifdef VIPLE_STANDALONE
  #include "quic_linux_sock.h"
#else
  #include <src/quic_linux_sock.h>
  #include <gtest/gtest.h>
#endif

#ifdef __linux__
  #include <arpa/inet.h>
  #include <string>
  #include <unistd.h>

namespace {
  std::string text(const sockaddr_storage &a) {
    char b[INET6_ADDRSTRLEN] {};
    inet_ntop(AF_INET6, &((const sockaddr_in6 &) a).sin6_addr, b, sizeof(b));
    return b;
  }

  sockaddr_storage v6(const char *ip, in_port_t port) {
    sockaddr_storage s {};
    auto &a = (sockaddr_in6 &) s;
    a.sin6_family = AF_INET6;
    a.sin6_port = port;
    inet_pton(AF_INET6, ip, &a.sin6_addr);
    return s;
  }

  /// 失敗時回傳說明，成功回空字串
  std::string run() {
    const int host = socket(AF_INET6, SOCK_DGRAM, 0);
    const int off = 0;
    setsockopt(host, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    if (!quic_linux_sock::enable_pktinfo(host)) {
      return "enable_pktinfo";
    }
    auto any = v6("::", 0);
    if (bind(host, (sockaddr *) &any, sizeof(sockaddr_in6)) != 0) {
      return "bind";
    }
    socklen_t len = sizeof(any);
    getsockname(host, (sockaddr *) &any, &len);
    const in_port_t port = ((sockaddr_in6 &) any).sin6_port;

    for (const char *ip : {"127.0.0.1", "127.0.0.2", "127.0.0.3"}) {
      const int c = socket(AF_INET, SOCK_DGRAM, 0);
      sockaddr_in to {};
      to.sin_family = AF_INET;
      to.sin_port = port;
      inet_pton(AF_INET, ip, &to.sin_addr);
      sendto(c, "hi", 2, 0, (sockaddr *) &to, sizeof(to));

      char buf[16];
      sockaddr_storage peer {}, local {};
      socklen_t peer_len = 0;
      int ifindex = 0;
      if (quic_linux_sock::recv_from(host, buf, sizeof(buf), peer, peer_len, local, port, ifindex) != 2) {
        return "recv";
      }
      if (text(local) != std::string("::ffff:") + ip || ((sockaddr_in6 &) local).sin6_port != port || ifindex <= 0) {
        return "local address: " + text(local);
      }
      // 回覆的來源要是剛才寄達的那個位址；v4 與 v4-mapped 兩種寫法都要行
      sockaddr_storage from4 {};
      ((sockaddr_in &) from4) = to;
      for (const auto &from : {local, from4}) {
        if (quic_linux_sock::send_to(host, "yo", 2, peer, peer_len, from, ifindex) != 2) {
          return "send";
        }
        sockaddr_in got {};
        socklen_t got_len = sizeof(got);
        recvfrom(c, buf, sizeof(buf), 0, (sockaddr *) &got, &got_len);
        if (got.sin_addr.s_addr != to.sin_addr.s_addr || got.sin_port != port) {
          return std::string("source address for ") + ip;
        }
      }
      // 沒填、萬用位址、已經不在這台機器上的位址（192.0.2.0/24 是文件用網段）：退回核心挑的來源，仍然送得出去
      for (const auto &from : {sockaddr_storage {}, v6("::", port), v6("::ffff:0.0.0.0", port), v6("::ffff:192.0.2.7", port), v6("2001:db8::7", port)}) {
        if (quic_linux_sock::send_to(host, "yo", 2, peer, peer_len, from, 0) != 2 || recv(c, buf, sizeof(buf), 0) != 2) {
          return "fallback " + text(from);
        }
      }
      close(c);
    }
    close(host);
    return {};
  }
}  // namespace

  #ifdef VIPLE_STANDALONE
    #include <cstdio>

int main() {
  const auto e = run();
  std::printf("%s\n", e.empty() ? "PASS" : e.c_str());
  return e.empty() ? 0 : 1;
}
  #else
TEST(QuicLinuxSock, RepliesFromTheAddressThePacketArrivedOn) {
  EXPECT_EQ(run(), "");
}
  #endif
#elif defined(VIPLE_STANDALONE)
int main() {
  return 0;
}
#endif
