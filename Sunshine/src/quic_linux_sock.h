/**
 * @file src/quic_linux_sock.h
 * @brief §MPQUIC-LINUX：雙協定 UDP socket 收發時帶上「這台機器的哪個位址」。只給 Linux。
 *
 * 主機有兩個位址（兩張網卡、或區網＋VPN）時，多路徑的每條路徑連到不同位址：收的時候要知道封包寄到哪一個，
 * 回的時候要從同一個寄出去，不然對方收到來源不對的封包會直接丟掉。
 * IPv4 封包在 AF_INET6 的 socket 上一律用 ::ffff:a.b.c.d，核心對這種位址也收 IPV6_PKTINFO。
 */
#pragma once
#ifdef __linux__

  #include <cerrno>
  #include <cstring>
  #include <netinet/in.h>
  #include <sys/socket.h>
  #include <sys/uio.h>

namespace quic_linux_sock {
  /// 收端選項叫 IPV6_RECVPKTINFO；IPV6_PKTINFO 是另一回事（固定送出來源），給 int 會直接失敗
  inline bool enable_pktinfo(int fd) {
    const int yes = 1;
    return setsockopt(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &yes, sizeof(yes)) == 0;
  }

  /**
   * @brief 收一包，local 填成寄達的位址（埠用 port，網路位元組序）。
   * @return 同 recvfrom。核心沒給位址時 local 不動、ifindex 維持 0。
   */
  inline ssize_t recv_from(int fd, void *buf, std::size_t cap, sockaddr_storage &peer, socklen_t &peer_len, sockaddr_storage &local, in_port_t port, int &ifindex) {
    iovec iov {buf, cap};
    alignas(cmsghdr) char control[128];
    msghdr msg {};
    msg.msg_name = &peer;
    msg.msg_namelen = sizeof(peer);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    const ssize_t n = recvmsg(fd, &msg, 0);
    if (n < 0) {
      return n;
    }
    peer_len = msg.msg_namelen;
    for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
        in6_pktinfo info;
        std::memcpy(&info, CMSG_DATA(c), sizeof(info));
        sockaddr_in6 sa {};
        sa.sin6_family = AF_INET6;
        sa.sin6_port = port;
        sa.sin6_addr = info.ipi6_addr;
        local = {};
        std::memcpy(&local, &sa, sizeof(sa));
        ifindex = (int) info.ipi6_ifindex;
        break;
      }
    }
    return n;
  }

  /**
   * @brief 從 from 這個位址送一包。from 沒填、是萬用位址、或那個位址已經不在這台機器上時，交給核心挑來源。
   *
   * 介面編號只在 fe80:: 時指定：其他位址交給路由表，網卡換了編號也照樣送得出去。
   */
  inline ssize_t send_to(int fd, const void *buf, std::size_t len, const sockaddr_storage &dest, socklen_t dest_len, const sockaddr_storage &from, int ifindex) {
    const auto plain = [&] {
      return sendto(fd, buf, len, 0, (const sockaddr *) &dest, dest_len);
    };
    in6_pktinfo info {};
    if (from.ss_family == AF_INET6) {
      info.ipi6_addr = ((const sockaddr_in6 &) from).sin6_addr;
    } else if (from.ss_family == AF_INET) {
      std::memset(&info.ipi6_addr.s6_addr[10], 0xff, 2);
      std::memcpy(&info.ipi6_addr.s6_addr[12], &((const sockaddr_in &) from).sin_addr, 4);
    } else {
      return plain();
    }
    // ::ffff:0.0.0.0 也是「沒有指定」
    in6_addr mapped_any {};
    std::memset(&mapped_any.s6_addr[10], 0xff, 2);
    if (IN6_IS_ADDR_UNSPECIFIED(&info.ipi6_addr) || std::memcmp(&info.ipi6_addr, &mapped_any, sizeof(mapped_any)) == 0) {
      return plain();
    }
    if (IN6_IS_ADDR_LINKLOCAL(&info.ipi6_addr)) {
      info.ipi6_ifindex = (unsigned) ifindex;
    }

    iovec iov {const_cast<void *>(buf), len};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(in6_pktinfo))] {};
    msghdr msg {};
    msg.msg_name = const_cast<sockaddr_storage *>(&dest);
    msg.msg_namelen = dest_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = IPPROTO_IPV6;
    c->cmsg_type = IPV6_PKTINFO;
    c->cmsg_len = CMSG_LEN(sizeof(info));
    std::memcpy(CMSG_DATA(c), &info, sizeof(info));
    const ssize_t n = sendmsg(fd, &msg, 0);
    if (n < 0 && (errno == EINVAL || errno == EADDRNOTAVAIL || errno == ENETUNREACH)) {
      return plain();
    }
    return n;
  }
}  // namespace quic_linux_sock

#endif
