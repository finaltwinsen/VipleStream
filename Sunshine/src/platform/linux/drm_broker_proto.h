/**
 * @file src/platform/linux/drm_broker_proto.h
 * @brief §DRM-BROKER：主行程與 DRM 小行程（drm_broker.cpp）之間的訊息、檢查規則與收送。
 *
 * 不依賴 libdrm、libcap 與 log，單元測試可以單獨編。小行程那一半（serve()）是在 fork 之後執行的，fork 當下行程裡可能已經有
 * 別的執行緒，所以只用固定大小的緩衝區與系統呼叫：不配置記憶體、不丟例外、不碰任何鎖。
 *
 * 一問一答，走 SOCK_SEQPACKET（一則訊息一次收完）：
 *   OPEN   節點編號                    → errno；成功時附一個 fd
 *   GETFB  framebuffer 編號，附 DRM fd → errno、尺寸與格式；要的話附各平面的 dma-buf fd
 *
 * GETFB 給的是 dma-buf，不是 GEM handle。Linux 6.7 起核心把 DRM fd 的擁有者換成「最近一次對它下 ioctl 的行程」，
 * 每換一次要等一個 RCU 週期（drm_file_update_pid() 的 synchronize_rcu()，數毫秒到數十毫秒）。小行程拿 handle、主行程再用
 * 同一個 fd 匯出與關閉的話，每一幀都要換兩次；所以匯出與關閉也在小行程做完，而且交給小行程的 fd 主行程自己不下 ioctl
 * （見 kmsgrab.cpp 的 card_t::broker_fd）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

#ifdef __linux__
  #include <cerrno>
  #include <chrono>
  #include <cstring>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace platf::drm_broker {
  constexpr int k_max_planes = 4;

  /// 一個 framebuffer 的資訊（GETFB2 與 GETFB 整理成同一種）
  struct fb_info_t {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pixel_format = 0;  ///< DRM fourcc
    std::uint32_t handle_mask = 0;  ///< 核心肯給 GEM handle 的平面。沒有權限時核心照樣回成功，但全部是 0
    std::uint32_t fd_mask = 0;  ///< 有附 dma-buf fd 的平面（fd 依平面順序排）
    std::int32_t export_err = 0;  ///< 有 handle 但匯出成 dma-buf 失敗時的 errno
    std::uint64_t modifier = 0;
    std::uint32_t pitches[k_max_planes] {};
    std::uint32_t offsets[k_max_planes] {};
  };

  static_assert(sizeof(fb_info_t) == 64 && std::is_trivially_copyable_v<fb_info_t>);

  namespace proto {
    constexpr std::uint32_t k_version = 1;
    constexpr std::uint32_t k_drm_major = 226;  ///< 核心的 DRM_MAJOR
    constexpr std::uint32_t k_max_card = (1u << 20) - 1;  ///< 裝置次編號只有 20 位元
    constexpr std::int32_t k_max_errno = 4095;
    constexpr std::uint32_t k_plane_bits = (1u << k_max_planes) - 1;

    enum op_e : std::uint32_t {
      op_open = 1,  ///< arg＝/dev/dri/card<N> 的 N
      op_getfb = 2,  ///< arg＝framebuffer 編號，附一個 DRM fd
    };

    enum flag_e : std::uint32_t {
      flag_export = 1,  ///< GETFB：把各平面匯出成 dma-buf 附在回覆裡
    };

    struct request_t {
      std::uint32_t version = k_version;
      std::uint32_t op = 0;
      std::uint32_t seq = 0;
      std::uint32_t arg = 0;
      std::uint32_t flags = 0;
    };

    struct reply_t {
      std::uint32_t version = k_version;
      std::uint32_t op = 0;
      std::uint32_t seq = 0;
      std::int32_t err = 0;  ///< 0＝成功，否則 errno
      fb_info_t fb;
    };

    static_assert(sizeof(request_t) == 20 && std::is_trivially_copyable_v<request_t>);
    static_assert(sizeof(reply_t) == 80 && std::is_trivially_copyable_v<reply_t>);

    /// 收到的一則訊息的外觀（內容另外放）
    struct packet_t {
      long len = -1;  ///< 0＝對方關閉；< 0＝失敗，看 err
      int err = 0;
      int nfds = 0;  ///< 收到幾個 fd（超過 k_max_planes 的已經關掉，數字照算）
      bool truncated = false;  ///< 內容放不下
      bool fds_lost = false;  ///< 附來的 fd 沒有全部收進來（這個行程的 fd 用完了）
      int fds[k_max_planes] {-1, -1, -1, -1};
    };

    /// 小行程收到的請求：格式對不對。不對代表兩邊已經對不上，小行程直接結束
    constexpr bool request_ok(const request_t &req, const packet_t &pkt) {
      if (pkt.truncated || pkt.fds_lost || pkt.len != static_cast<long>(sizeof(request_t)) || req.version != k_version) {
        return false;
      }
      switch (req.op) {
        case op_open:
          return pkt.nfds == 0 && req.arg <= k_max_card && req.flags == 0;
        case op_getfb:
          return pkt.nfds == 1 && req.arg != 0 && (req.flags & ~static_cast<std::uint32_t>(flag_export)) == 0;
        default:
          return false;
      }
    }

    constexpr int plane_count(std::uint32_t mask) {
      int n = 0;
      for (int i = 0; i < k_max_planes; ++i) {
        n += (mask >> i) & 1u;
      }
      return n;
    }

    /// 主行程收到的回覆：是不是這一個請求的、格式對不對
    constexpr bool reply_ok(const reply_t &rep, const packet_t &pkt, const request_t &req) {
      if (pkt.truncated || pkt.fds_lost || pkt.len != static_cast<long>(sizeof(reply_t)) || rep.version != k_version ||
          rep.op != req.op || rep.seq != req.seq || rep.err < 0 || rep.err > k_max_errno) {
        return false;
      }
      if (rep.err != 0) {
        return pkt.nfds == 0;
      }
      if (req.op == op_open) {
        return pkt.nfds == 1;
      }
      const auto &fb = rep.fb;
      const bool wants_fds = (req.flags & flag_export) != 0;
      return (fb.handle_mask & ~k_plane_bits) == 0 && (fb.fd_mask & ~fb.handle_mask) == 0 && (wants_fds || fb.fd_mask == 0) &&
             pkt.nfds == plane_count(fb.fd_mask);
    }

    /// "/dev/dri/card<N>" → N；不是這個樣子就回空（呼叫端改成自己開）
    constexpr std::optional<std::uint32_t> card_index(std::string_view path) {
      constexpr std::string_view prefix = "/dev/dri/card";
      if (path.size() <= prefix.size() || path.size() > prefix.size() + 7 || path.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
      }
      path.remove_prefix(prefix.size());
      if (path.size() > 1 && path.front() == '0') {
        return std::nullopt;
      }
      std::uint32_t n = 0;
      for (const char c : path) {
        if (c < '0' || c > '9') {
          return std::nullopt;
        }
        n = n * 10 + static_cast<std::uint32_t>(c - '0');
      }
      return n <= k_max_card ? std::optional<std::uint32_t> {n} : std::nullopt;
    }

    using card_path_t = std::array<char, 32>;

    /// N → "/dev/dri/card<N>"（小行程用，不碰 snprintf）
    constexpr card_path_t card_path(std::uint32_t n) {
      constexpr std::string_view prefix = "/dev/dri/card";
      card_path_t out {};
      std::size_t at = 0;
      for (const char c : prefix) {
        out[at++] = c;
      }
      char digits[10] {};
      std::size_t count = 0;
      do {
        digits[count++] = static_cast<char>('0' + n % 10);
        n /= 10;
      } while (n != 0);
      while (count != 0) {
        out[at++] = digits[--count];
      }
      return out;
    }
  }  // namespace proto

  /// 這個行程還需不需要小行程。any_source＝已經挑到擷取來源；全空（例如螢幕休眠）時之後還會再偵測，要留著
  constexpr bool still_needed(bool any_source, bool kms, bool nvfbc_with_cuda) {
    return !any_source || kms || nvfbc_with_cuda;
  }

  /// 往返時間的統計（微秒）。一格 1 微秒，超過範圍的都算在最後一格
  class rtt_window_t {
  public:
    struct summary_t {
      std::uint32_t n = 0;
      std::uint32_t p50 = 0;
      std::uint32_t p99 = 0;
      std::uint32_t max = 0;
    };

    void add(std::int64_t us) {
      const auto v = static_cast<std::uint32_t>(std::clamp<std::int64_t>(us, 0, 100'000'000));
      ++buckets_[std::min<std::uint32_t>(v, k_buckets - 1)];
      ++n_;
      max_ = std::max(max_, v);
    }

    /// 取走並歸零
    summary_t take() {
      summary_t out {n_, at(50), at(99), max_};
      buckets_.fill(0);
      n_ = 0;
      max_ = 0;
      return out;
    }

  private:
    static constexpr std::uint32_t k_buckets = 4096;

    std::uint32_t at(std::uint32_t percent) const {
      if (n_ == 0) {
        return 0;
      }
      const std::uint64_t rank = (static_cast<std::uint64_t>(n_) * percent + 99) / 100;
      std::uint64_t seen = 0;
      for (std::uint32_t i = 0; i < k_buckets - 1; ++i) {
        seen += buckets_[i];
        if (seen >= rank) {
          return i;
        }
      }
      return max_;
    }

    std::array<std::uint32_t, k_buckets> buckets_ {};
    std::uint32_t n_ = 0;
    std::uint32_t max_ = 0;
  };

#ifdef __linux__
  namespace proto {
    /// 送一則訊息，可附 fd。收的一方已經關閉時回 false（不會有 SIGPIPE）
    inline bool send_packet(int sock, const void *data, std::size_t len, const int *fds, int nfds) {
      iovec iov {const_cast<void *>(data), len};
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * k_max_planes)] {};
      msghdr msg {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      if (nfds > 0) {
        if (nfds > k_max_planes) {
          return false;
        }
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<std::size_t>(nfds));
        cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * static_cast<std::size_t>(nfds));
        std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * static_cast<std::size_t>(nfds));
      }
      ssize_t n;
      do {
        // 一問一答，對方的佇列不會滿；真的滿了就是壞了，不可以卡在這裡
        n = ::sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
      } while (n < 0 && errno == EINTR);
      return n == static_cast<ssize_t>(len);
    }

    /// 收一則訊息。收到的 fd 一律帶 CLOEXEC，由呼叫端關
    inline packet_t recv_packet(int sock, void *data, std::size_t len, bool wait) {
      packet_t out;
      iovec iov {data, len};
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * k_max_planes)] {};
      msghdr msg {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = control;
      msg.msg_controllen = sizeof(control);
      ssize_t n;
      do {
        n = ::recvmsg(sock, &msg, MSG_CMSG_CLOEXEC | (wait ? 0 : MSG_DONTWAIT));
      } while (n < 0 && errno == EINTR);
      out.len = static_cast<long>(n);
      if (n < 0) {
        out.err = errno;
        return out;
      }
      out.truncated = (msg.msg_flags & MSG_TRUNC) != 0;
      out.fds_lost = (msg.msg_flags & MSG_CTRUNC) != 0;
      for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
          continue;
        }
        const std::size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
          int fd = -1;
          std::memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
          if (out.nfds < k_max_planes) {
            out.fds[out.nfds] = fd;
          } else {
            ::close(fd);
          }
          ++out.nfds;
        }
      }
      return out;
    }

    inline void close_fds(int *fds, int count) {
      for (int i = 0; i < count; ++i) {
        if (fds[i] >= 0) {
          ::close(fds[i]);
          fds[i] = -1;
        }
      }
    }

    /// 裝置的主編號（同 glibc 的 major()；那個是巨集，不從這個標頭帶進別的檔）
    constexpr std::uint32_t dev_major(std::uint64_t dev) {
      return static_cast<std::uint32_t>(((dev >> 8) & 0xfffu) | ((dev >> 32) & 0xfffff000u));
    }

    /// 這個 fd 是不是 DRM 的字元裝置
    inline bool is_drm_fd(int fd) {
      struct stat st {};
      return ::fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && dev_major(st.st_rdev) == k_drm_major;
    }

    /**
     * @brief 小行程的迴圈：收請求、檢查、呼叫、回覆，直到主行程關閉。不保留任何 fd。
     *
     * ops 要有：
     *   bool accept(int fd)                                       GETFB 附來的 fd 收不收（正式的用 is_drm_fd）
     *   int open_card(std::uint32_t n)                            回 fd；失敗回 -errno
     *   int get_fb(int fd, std::uint32_t id, bool export_fds, fb_info_t &info, int (&fds)[k_max_planes])
     *                                                             回 0 或 errno；fds 依平面放，沒有的填 -1
     *
     * @return true＝主行程關閉（正常）；false＝格式不對或 socket 出錯。
     */
    template<class Ops>
    bool serve(int sock, Ops &&ops) {
      for (;;) {
        request_t req;
        auto pkt = recv_packet(sock, &req, sizeof(req), true);
        if (pkt.len == 0) {
          close_fds(pkt.fds, k_max_planes);
          return true;
        }
        if (!request_ok(req, pkt)) {
          close_fds(pkt.fds, k_max_planes);
          return false;
        }

        reply_t rep;
        rep.op = req.op;
        rep.seq = req.seq;
        int send_fds[k_max_planes] {-1, -1, -1, -1};
        int nfds = 0;
        if (req.op == op_open) {
          const int fd = ops.open_card(req.arg);
          if (fd < 0) {
            rep.err = -fd;
          } else {
            send_fds[nfds++] = fd;
          }
        } else if (!ops.accept(pkt.fds[0])) {
          rep.err = ENODEV;
        } else {
          int planes[k_max_planes] {-1, -1, -1, -1};
          rep.err = ops.get_fb(pkt.fds[0], req.arg, (req.flags & flag_export) != 0, rep.fb, planes);
          if (rep.err != 0) {
            close_fds(planes, k_max_planes);
          }
          for (const int fd : planes) {
            if (fd >= 0) {
              send_fds[nfds++] = fd;
            }
          }
        }
        close_fds(pkt.fds, k_max_planes);
        const bool sent = send_packet(sock, &rep, sizeof(rep), send_fds, nfds);
        close_fds(send_fds, k_max_planes);
        if (!sent) {
          return false;
        }
      }
    }
  }  // namespace proto

  /// 小行程為什麼不能再用
  enum class lost_e {
    none,
    closed,  ///< 小行程結束了
    timeout,  ///< 等不到回覆
    bad_reply,  ///< 回覆的格式或序號不對
  };

  constexpr const char *lost_name(lost_e why) {
    switch (why) {
      case lost_e::closed:
        return "closed";
      case lost_e::timeout:
        return "timeout";
      case lost_e::bad_reply:
        return "bad reply";
      default:
        return "none";
    }
  }

  /**
   * @brief 主行程這一端。不是執行緒安全的（一次一個請求，由呼叫端上鎖）。
   *
   * 任何一種失敗之後就不再使用：晚到的回覆會讓一問一答錯位，也沒辦法知道小行程停在哪裡。
   */
  class channel_t {
  public:
    channel_t() = default;
    channel_t(const channel_t &) = delete;
    channel_t &operator=(const channel_t &) = delete;

    ~channel_t() {
      close();
    }

    void attach(int sock) {
      close();
      sock_ = sock;
      lost_ = lost_e::none;
    }

    bool usable() const {
      return sock_ >= 0;
    }

    lost_e lost() const {
      return lost_;
    }

    /// 關掉這一端，小行程看到就結束。shutdown() 讓剛 fork 出來、還沒 exec 的子行程握著的那一份也一起失效
    void close() {
      if (sock_ >= 0) {
        ::shutdown(sock_, SHUT_RDWR);
        ::close(sock_);
        sock_ = -1;
      }
    }

    /// 沒有請求在等的時候問：小行程還在不在。這時不該有東西可讀，有就是關閉或錯位
    bool alive() {
      if (sock_ < 0) {
        return false;
      }
      pollfd p {sock_, POLLIN, 0};
      int n;
      do {
        n = ::poll(&p, 1, 0);
      } while (n < 0 && errno == EINTR);
      return n == 0 ? true : fail(lost_e::closed);
    }

    /// @return 0 或 errno。通道失效時回 EPIPE（lost() 有原因）
    int open_card(std::uint32_t card, std::chrono::milliseconds timeout, int &fd) {
      fd = -1;
      proto::request_t req;
      req.op = proto::op_open;
      req.arg = card;
      proto::reply_t rep;
      proto::packet_t pkt;
      if (!call(req, -1, timeout, rep, pkt)) {
        return EPIPE;
      }
      if (rep.err == 0) {
        fd = pkt.fds[0];
      }
      return rep.err;
    }

    /// @return 0 或 errno。成功時 fds 依平面放（沒有的是 -1），由呼叫端關
    int get_fb(int drm_fd, std::uint32_t fb_id, bool export_fds, std::chrono::milliseconds timeout, fb_info_t &info, int (&fds)[k_max_planes]) {
      std::fill_n(fds, k_max_planes, -1);
      proto::request_t req;
      req.op = proto::op_getfb;
      req.arg = fb_id;
      req.flags = export_fds ? static_cast<std::uint32_t>(proto::flag_export) : 0u;
      proto::reply_t rep;
      proto::packet_t pkt;
      if (!call(req, drm_fd, timeout, rep, pkt)) {
        return EPIPE;
      }
      if (rep.err == 0) {
        info = rep.fb;
        int next = 0;
        for (int i = 0; i < k_max_planes; ++i) {
          if ((info.fd_mask >> i) & 1u) {
            fds[i] = pkt.fds[next++];
          }
        }
      }
      return rep.err;
    }

  private:
    bool fail(lost_e why) {
      lost_ = why;
      close();
      return false;
    }

    bool call(proto::request_t &req, int send_fd, std::chrono::milliseconds timeout, proto::reply_t &rep, proto::packet_t &pkt) {
      if (sock_ < 0) {
        return false;
      }
      req.seq = ++seq_;
      if (!proto::send_packet(sock_, &req, sizeof(req), &send_fd, send_fd >= 0 ? 1 : 0)) {
        return fail(lost_e::closed);
      }
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        pollfd p {sock_, POLLIN, 0};
        const int n = ::poll(&p, 1, static_cast<int>(std::clamp<std::int64_t>(left + 1, 0, 60'000)));
        if (n > 0) {
          break;
        }
        if (n < 0 && errno != EINTR) {
          return fail(lost_e::closed);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          return fail(lost_e::timeout);
        }
      }
      pkt = proto::recv_packet(sock_, &rep, sizeof(rep), false);
      if (pkt.len <= 0) {
        proto::close_fds(pkt.fds, k_max_planes);
        return fail(lost_e::closed);
      }
      if (pkt.fds_lost && !pkt.truncated && pkt.len == static_cast<long>(sizeof(rep)) && rep.version == proto::k_version &&
          rep.op == req.op && rep.seq == req.seq && rep.err == 0) {
        // 這個行程的 fd 一時用完，附來的收不進來。一問一答沒有錯位，只算這一次失敗，有空出來就恢復
        proto::close_fds(pkt.fds, k_max_planes);
        pkt.nfds = 0;
        if (req.op == proto::op_open) {
          rep.err = EMFILE;
        } else {
          rep.fb.fd_mask = 0;
          rep.fb.export_err = EMFILE;
        }
        return true;
      }
      if (!proto::reply_ok(rep, pkt, req)) {
        proto::close_fds(pkt.fds, k_max_planes);
        return fail(lost_e::bad_reply);
      }
      return true;
    }

    int sock_ = -1;
    std::uint32_t seq_ = 0;
    lost_e lost_ = lost_e::none;
  };
#endif
}  // namespace platf::drm_broker
