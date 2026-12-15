// §VR-XR-PORT（2026-12-08，異色瞳 Windows 化 W2）擷取通道（VXR1，viple_xr_proto.h）的傳輸層。
// 訊息版面（InitMsg／FrameMsg／AckMsg）兩個平台完全相同；不同的只有「連線」與「記憶體 handle 怎麼跟著 InitMsg 走」：
//   Linux    AF_UNIX SOCK_SEQPACKET：先試 server 給的 abstract 名稱，再試 $XDG_RUNTIME_DIR/viple-vr/capture.sock；
//            記憶體是 OPAQUE_FD，以 SCM_RIGHTS 跟 InitMsg 同一則送出（送完 runtime 就關掉自己那一份）。
//            這段程式是從 viple_xr_capture.h（try_connect／send_init／worker 的 poll 與 recv）原樣搬過來的。
//   Windows  named pipe（message mode，viple_vr_ipc_win32.h）：server 給的擷取名稱，沒有就用預設的
//            viplestream-vr-<工作階段>-cap；記憶體是 OPAQUE_WIN32 的 NT handle，以 HandleFrame 的 Pull 模式送值，
//            由 server（持有對 runtime 行程的 PROCESS_DUP_HANDLE）自己 DuplicateHandle 過去。
//            所以 runtime 要讓這些 handle 一直開著直到 server 用完：擷取環在、handle 就在（Capture::destroy_ring 才關）。
// 每個 CaptureLink 是一條連線；呼叫端（Capture）持有自己的鎖，這裡不加鎖。
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#if !defined(_WIN32)
  #include <cerrno>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/un.h>
  #include <unistd.h>
#endif

#include "../common/viple_vr_ipc.h"
#include "viple_xr_log.h"
#include "viple_xr_platform.h"
#include "viple_xr_proto.h"

namespace viple_xr {

  enum class LinkRecv {
    Data,  ///< 收到一則完整的訊息
    WouldBlock,  ///< 現在沒有（或長度不對、已丟掉）
    Closed,  ///< 對方關閉
    Error,
  };

#if defined(_WIN32)

  struct CaptureLink {
    using Token = uint64_t;  ///< 每條連線不同；worker 用它判斷等待期間連線有沒有被換掉
    viple_vr_ipc::Conn conn;
    Token gen = 0;

    bool valid() const {
      return viple_vr_ipc::conn_valid(conn);
    }

    Token token() const {
      return gen;
    }

    /// name：server 在控制通道給的擷取名稱（不含 \\.\pipe\）；空的就用這個工作階段的預設名稱。連不上回無效的 link。
    /// *logged：同一個 Capture 只記一次「連不上」（呼叫端每 2 秒試一次）。
    static CaptureLink open(const std::string &name_in, bool *logged) {
      const std::string name = name_in.empty() ? viple_vr_ipc::capture_name(viple_vr_ipc::current_session_id()) : name_in;
      CaptureLink l;
      std::string err;
      if (!viple_vr_ipc::connect_pipe(name, l.conn, 50, &err)) {
        if (logged && !*logged) {
          *logged = true;
          char buf[400];
          snprintf(buf, sizeof(buf), "[VIPLE-XR-CAP] 擷取 pipe %s 連不上（%s），之後每 2 秒再試（不再記 log）", name.c_str(), err.c_str());
          log_line(buf);
        }
        return l;
      }
      static std::atomic<uint64_t> next {0};
      l.gen = ++next;
      return l;
    }

    /// InitMsg＋kSlots 個記憶體 handle（Pull：server 自己複製；呼叫端繼續持有，直到擷取環銷毀）
    bool send_init(const InitMsg &msg, const viple_vr_ipc::PlatformHandle (&handles)[kSlots]) {
      return viple_vr_ipc::send_msg(conn, &msg, sizeof(msg), handles, kSlots);
    }

    bool send_frame(const FrameMsg &fm) {
      return viple_vr_ipc::send_msg(conn, &fm, sizeof(fm), nullptr, 0);
    }

    /// pipe 沒有 poll：等 ms 之後一律回 true，由 recv_ack（PeekNamedPipe，不阻塞）判斷有沒有資料。
    /// §REVIEW-1215 R032：Capture::worker 在 Windows 改用 condition_variable 等待（新 pending 立刻叫醒，
    /// 空閒時最多 20 ms），不再在此以 2 ms 為單位輪詢。
    static bool wait_readable(Token, int ms) {
      plat::sleep_ms(ms);
      return true;
    }

    LinkRecv recv_ack(AckMsg &a) {
      DWORD avail = 0;
      if (!PeekNamedPipe(conn.pipe, nullptr, 0, nullptr, &avail, nullptr)) {
        const DWORD e = GetLastError();
        return (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA) ? LinkRecv::Closed : LinkRecv::Error;
      }
      if (avail == 0) return LinkRecv::WouldBlock;
      // message mode：有位元組就有一整則訊息，ReadFile 不會等
      alignas(8) unsigned char buf[64];
      int nh = 0;
      const std::ptrdiff_t n = viple_vr_ipc::recv_msg(conn, buf, sizeof(buf), nullptr, 0, &nh, -1);
      if (n == 0) return LinkRecv::Closed;
      if (n < 0) return GetLastError() == ERROR_MORE_DATA ? LinkRecv::WouldBlock : LinkRecv::Error;
      if (n != (std::ptrdiff_t) sizeof(a)) return LinkRecv::WouldBlock;
      std::memcpy(&a, buf, sizeof(a));
      return LinkRecv::Data;
    }

    void close() {
      viple_vr_ipc::close_conn(conn);
    }
  };

#else  // POSIX

  struct CaptureLink {
    using Token = int;
    int fd = -1;

    bool valid() const {
      return fd >= 0;
    }

    Token token() const {
      return fd;
    }

    // §VR-IPC：控制 socket 給了 abstract 擷取名稱就先連那個（Steam 容器裡看不到下面的路徑）；連不上才試路徑
    static CaptureLink open(const std::string &abstract_name, bool *abstract_logged) {
      CaptureLink l;
      if (!abstract_name.empty()) {
        std::string err;
        const int afd = viple_vr_ipc::connect_abstract(abstract_name, getuid(), &err);
        if (afd >= 0) {
          l.fd = afd;
          return l;
        }
        if (abstract_logged && !*abstract_logged) {
          *abstract_logged = true;
          std::string line = "[VIPLE-XR-CAP] @" + abstract_name + " 連不上（" + err + "），改試路徑式 capture.sock";
          log_line(line.c_str());
        }
      }
      const char *xdg = getenv("XDG_RUNTIME_DIR");
      sockaddr_un addr {};
      addr.sun_family = AF_UNIX;
      if (xdg && xdg[0]) {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s/%s", xdg, kSocketDir, kSocketName);
      } else {
        // §REVIEW-1213 M9：沒有 XDG_RUNTIME_DIR 時不用大家共用的 /tmp/viple-vr（別的帳號可以先佔住），改成每個 uid 一個目錄；
        // server 的 default_capture_socket_path() 是同樣的規則
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/%s-%lu/%s", kSocketDir, (unsigned long) getuid(), kSocketName);
      }
      const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
      if (fd < 0) return l;
      if (connect(fd, (sockaddr *) &addr, sizeof(addr)) != 0) {
        ::close(fd);
        return l;
      }
      // §REVIEW-1213 M9：連上之後核對對方是同一個 uid（同 abstract 那條的 connect_abstract），不是就不送記憶體 fd
      if (viple_vr_ipc::peer_uid(fd) != getuid()) {
        ::close(fd);
        log_line("[VIPLE-XR-CAP] capture.sock 的對方不是同一個帳號，不連");
        return l;
      }
      l.fd = fd;
      return l;
    }

    /// InitMsg＋kSlots 個記憶體 fd（SCM_RIGHTS）。fd 由呼叫端關（送出之後對方已經有自己的一份）
    bool send_init(const InitMsg &msg, const viple_vr_ipc::PlatformHandle (&fds)[kSlots]) {
      char ctrl[CMSG_SPACE(sizeof(fds))] {};
      iovec iov {(void *) &msg, sizeof(msg)};
      msghdr mh {};
      mh.msg_iov = &iov;
      mh.msg_iovlen = 1;
      mh.msg_control = ctrl;
      mh.msg_controllen = sizeof(ctrl);
      cmsghdr *cm = CMSG_FIRSTHDR(&mh);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(fds));
      memcpy(CMSG_DATA(cm), fds, sizeof(fds));
      const ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
      return n == (ssize_t) sizeof(msg);
    }

    bool send_frame(const FrameMsg &fm) {
      return send(fd, &fm, sizeof(fm), MSG_NOSIGNAL) == (ssize_t) sizeof(fm);
    }

    static bool wait_readable(Token t, int ms) {
      pollfd pfd {t, POLLIN, 0};
      return poll(&pfd, 1, ms) > 0;
    }

    // 不阻塞
    LinkRecv recv_ack(AckMsg &a) {
      const ssize_t n = recv(fd, &a, sizeof(a), MSG_DONTWAIT);
      if (n == (ssize_t) sizeof(a)) return LinkRecv::Data;
      if (n == 0) return LinkRecv::Closed;
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return LinkRecv::Error;
      return LinkRecv::WouldBlock;
    }

    void close() {
      if (fd >= 0) ::close(fd);
      fd = -1;
    }
  };

#endif

}  // namespace viple_xr
