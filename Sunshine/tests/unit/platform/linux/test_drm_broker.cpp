/**
 * @file tests/unit/platform/linux/test_drm_broker.cpp
 * @brief 主行程與 DRM 小行程之間的訊息檢查、收送與失敗處理（src/platform/linux/drm_broker_proto.h）。
 *
 * 只依賴 POSIX，不需要顯示卡也不需要權限：小行程那一半用執行緒代替，開檔與讀 framebuffer 換成假的。
 * tests 的 GLOB 在 Windows 也會收到這個檔，所以整個包在 __linux__ 裡。
 */

#ifdef __linux__

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <functional>
  #include <string>
  #include <thread>
  #include <utility>

  // platform includes
  #include <fcntl.h>
  #include <sys/resource.h>

  // lib includes
  #include <gtest/gtest.h>

  // local includes
  #include "src/platform/linux/drm_broker_proto.h"

using namespace std::chrono_literals;
namespace broker = platf::drm_broker;
namespace proto = platf::drm_broker::proto;

namespace {
  constexpr auto k_wait = std::chrono::milliseconds {3000};

  /// 開著幾個 /dev/null（這裡所有假的 fd 都是它）。整套測試跑在同一個行程，別的測試的執行緒隨時會開關別的檔，不能數全部
  int open_fd_count() {
    struct stat null {};
    EXPECT_EQ(::stat("/dev/null", &null), 0);
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd) {
      struct stat st {};
      n += ::fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == null.st_rdev;
    }
    return n;
  }

  int null_fd() {
    return ::open("/dev/null", O_RDWR | O_CLOEXEC);
  }

  proto::packet_t packet(long len, int nfds) {
    proto::packet_t p;
    p.len = len;
    p.nfds = nfds;
    return p;
  }

  proto::request_t request(std::uint32_t op, std::uint32_t arg, std::uint32_t flags = 0) {
    proto::request_t r;
    r.op = op;
    r.arg = arg;
    r.flags = flags;
    r.seq = 7;
    return r;
  }

  proto::reply_t reply_to(const proto::request_t &req) {
    proto::reply_t r;
    r.op = req.op;
    r.seq = req.seq;
    return r;
  }

  struct pair_t {
    pair_t() {
      EXPECT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s), 0);
    }

    ~pair_t() {
      for (const int fd : s) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
    }

    int take(int i) {
      return std::exchange(s[i], -1);
    }

    int s[2] {-1, -1};
  };

  struct fake_ops_t {
    bool take_any_fd = true;  ///< 測試附的是 /dev/null
    int open_err = 0;
    int fb_err = 0;
    std::uint32_t handles = 0b0011;

    bool accept(int fd) const {
      return take_any_fd ? fd >= 0 : proto::is_drm_fd(fd);
    }

    int open_card(std::uint32_t) const {
      return open_err != 0 ? -open_err : null_fd();
    }

    int get_fb(int, std::uint32_t id, bool export_fds, broker::fb_info_t &info, int (&fds)[broker::k_max_planes]) const {
      info.width = id;
      info.height = 1080;
      info.handle_mask = handles;
      if (export_fds) {
        for (int i = 0; i < broker::k_max_planes; ++i) {
          if ((handles >> i) & 1u) {
            fds[i] = null_fd();
            info.fd_mask |= 1u << i;
          }
        }
      }
      return fb_err;
    }
  };

  /// 用執行緒當小行程。解構前要先把主行程那一端關掉
  struct fake_broker_t {
    fake_broker_t(int sock, std::function<void(int)> body):
        thread {[sock, body = std::move(body)]() {
          body(sock);
          ::close(sock);
        }} {
    }

    ~fake_broker_t() {
      join();
    }

    void join() {
      if (thread.joinable()) {
        thread.join();
      }
    }

    std::thread thread;
  };
}  // namespace

TEST(DrmBrokerProto, RequestChecks) {
  const long len = sizeof(proto::request_t);
  EXPECT_TRUE(proto::request_ok(request(proto::op_open, 0), packet(len, 0)));
  EXPECT_TRUE(proto::request_ok(request(proto::op_open, proto::k_max_card), packet(len, 0)));
  EXPECT_TRUE(proto::request_ok(request(proto::op_getfb, 41), packet(len, 1)));
  EXPECT_TRUE(proto::request_ok(request(proto::op_getfb, 41, proto::flag_export), packet(len, 1)));

  EXPECT_FALSE(proto::request_ok(request(proto::op_open, proto::k_max_card + 1), packet(len, 0)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_open, 1, proto::flag_export), packet(len, 0)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_open, 1), packet(len, 1)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_getfb, 41), packet(len, 0)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_getfb, 41), packet(len, 2)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_getfb, 0), packet(len, 1)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_getfb, 41, 2), packet(len, 1)));
  EXPECT_FALSE(proto::request_ok(request(0, 1), packet(len, 0)));
  EXPECT_FALSE(proto::request_ok(request(3, 1), packet(len, 0)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_open, 1), packet(len - 1, 0)));
  EXPECT_FALSE(proto::request_ok(request(proto::op_open, 1), packet(-1, 0)));

  auto other_version = request(proto::op_open, 1);
  ++other_version.version;
  EXPECT_FALSE(proto::request_ok(other_version, packet(len, 0)));

  auto truncated = packet(len, 0);
  truncated.truncated = true;
  EXPECT_FALSE(proto::request_ok(request(proto::op_open, 1), truncated));
}

TEST(DrmBrokerProto, ReplyChecks) {
  const long len = sizeof(proto::reply_t);
  const auto open_req = request(proto::op_open, 1);
  const auto fb_req = request(proto::op_getfb, 41, proto::flag_export);
  const auto probe_req = request(proto::op_getfb, 41);

  EXPECT_TRUE(proto::reply_ok(reply_to(open_req), packet(len, 1), open_req));
  EXPECT_FALSE(proto::reply_ok(reply_to(open_req), packet(len, 0), open_req));

  auto failed = reply_to(open_req);
  failed.err = ENOENT;
  EXPECT_TRUE(proto::reply_ok(failed, packet(len, 0), open_req));
  EXPECT_FALSE(proto::reply_ok(failed, packet(len, 1), open_req));
  failed.err = -1;
  EXPECT_FALSE(proto::reply_ok(failed, packet(len, 0), open_req));
  failed.err = proto::k_max_errno + 1;
  EXPECT_FALSE(proto::reply_ok(failed, packet(len, 0), open_req));

  auto fb = reply_to(fb_req);
  fb.fb.handle_mask = 0b0111;
  fb.fb.fd_mask = 0b0101;
  EXPECT_TRUE(proto::reply_ok(fb, packet(len, 2), fb_req));
  EXPECT_FALSE(proto::reply_ok(fb, packet(len, 3), fb_req));
  EXPECT_FALSE(proto::reply_ok(fb, packet(len, 2), probe_req));  // 沒有要 fd 卻附了
  fb.fb.fd_mask = 0b1000;
  EXPECT_FALSE(proto::reply_ok(fb, packet(len, 1), fb_req));  // 沒有 handle 的平面
  fb.fb.handle_mask = 0x10;
  fb.fb.fd_mask = 0;
  EXPECT_FALSE(proto::reply_ok(fb, packet(len, 0), fb_req));

  // 沒有權限：成功，但什麼都沒有
  fb.fb.handle_mask = 0;
  EXPECT_TRUE(proto::reply_ok(fb, packet(len, 0), fb_req));

  auto stale = reply_to(open_req);
  --stale.seq;
  EXPECT_FALSE(proto::reply_ok(stale, packet(len, 1), open_req));
  auto other_op = reply_to(open_req);
  other_op.op = proto::op_getfb;
  EXPECT_FALSE(proto::reply_ok(other_op, packet(len, 1), open_req));
  EXPECT_FALSE(proto::reply_ok(reply_to(open_req), packet(len - 4, 1), open_req));
}

TEST(DrmBrokerProto, CardPaths) {
  EXPECT_EQ(proto::card_index("/dev/dri/card0"), 0u);
  EXPECT_EQ(proto::card_index("/dev/dri/card12"), 12u);
  EXPECT_EQ(proto::card_index("/dev/dri/card1048575"), proto::k_max_card);
  for (const char *bad : {"", "/dev/dri/card", "/dev/dri/card01", "/dev/dri/card1048576", "/dev/dri/card99999999", "/dev/dri/card1/", "/dev/dri/card-1", "/dev/dri/renderD128", "/dev/dri/../card1", "/dev/dri/by-path/card1", "card1"}) {
    EXPECT_FALSE(proto::card_index(bad)) << bad;
  }
  for (const std::uint32_t n : {0u, 1u, 9u, 10u, 128u, proto::k_max_card}) {
    const std::string path = proto::card_path(n).data();
    EXPECT_EQ(path, "/dev/dri/card" + std::to_string(n));
    EXPECT_EQ(proto::card_index(path), n);
  }
}

TEST(DrmBrokerProto, OnlyDrmDevicesAreAccepted) {
  const int null = null_fd();
  EXPECT_FALSE(proto::is_drm_fd(null));
  ::close(null);
  EXPECT_FALSE(proto::is_drm_fd(-1));
  pair_t p;
  EXPECT_FALSE(proto::is_drm_fd(p.s[0]));
  EXPECT_EQ(proto::dev_major(0xe201), proto::k_drm_major);
  EXPECT_EQ(proto::dev_major(0xe280), proto::k_drm_major);
  EXPECT_NE(proto::dev_major(0x0103), proto::k_drm_major);
}

TEST(DrmBrokerPolicy, StillNeeded) {
  EXPECT_TRUE(broker::still_needed(false, false, false));  // 還沒挑到來源
  EXPECT_TRUE(broker::still_needed(true, true, false));
  EXPECT_TRUE(broker::still_needed(true, false, true));
  EXPECT_FALSE(broker::still_needed(true, false, false));
}

TEST(DrmBrokerPolicy, RoundTripWindow) {
  broker::rtt_window_t w;
  EXPECT_EQ(w.take().n, 0u);
  for (int i = 1; i <= 100; ++i) {
    w.add(i);
  }
  w.add(50'000);
  auto s = w.take();
  EXPECT_EQ(s.n, 101u);
  EXPECT_EQ(s.p50, 51u);
  EXPECT_EQ(s.p99, 100u);
  EXPECT_EQ(s.max, 50'000u);
  w.add(9'000);
  s = w.take();  // 取走之後歸零；超過範圍的回最大值
  EXPECT_EQ(s.n, 1u);
  EXPECT_EQ(s.p50, 9'000u);
}

TEST(DrmBrokerChannel, ServesRequestsAndLeaksNothing) {
  const int before = open_fd_count();
  {
    pair_t p;
    std::atomic_bool clean {false};
    fake_broker_t child {p.take(1), [&](int sock) {
                           clean = proto::serve(sock, fake_ops_t {});
                         }};
    broker::channel_t ch;
    ch.attach(p.take(0));
    const int drm = null_fd();

    int fd = -1;
    EXPECT_EQ(ch.open_card(1, k_wait, fd), 0);
    ASSERT_GE(fd, 0);
    EXPECT_NE(::fcntl(fd, F_GETFD) & FD_CLOEXEC, 0);
    ::close(fd);

    broker::fb_info_t info;
    int fds[broker::k_max_planes];
    for (std::uint32_t i = 1; i <= 50; ++i) {
      EXPECT_EQ(ch.get_fb(drm, i, true, k_wait, info, fds), 0);
      EXPECT_EQ(info.width, i);
      EXPECT_EQ(info.fd_mask, 0b0011u);
      EXPECT_GE(fds[0], 0);
      EXPECT_GE(fds[1], 0);
      EXPECT_EQ(fds[2], -1);
      EXPECT_NE(::fcntl(fds[1], F_GETFD) & FD_CLOEXEC, 0);
      proto::close_fds(fds, broker::k_max_planes);
    }
    EXPECT_EQ(ch.get_fb(drm, 9, false, k_wait, info, fds), 0);
    EXPECT_EQ(info.handle_mask, 0b0011u);
    EXPECT_EQ(fds[0], -1);
    EXPECT_TRUE(ch.alive());
    ::close(drm);
    ch.close();
    child.join();
    EXPECT_TRUE(clean);
  }
  EXPECT_EQ(open_fd_count(), before);
}

TEST(DrmBrokerChannel, ErrorsDoNotEndTheChannel) {
  const int before = open_fd_count();
  {
    pair_t p;
    fake_broker_t child {p.take(1), [](int sock) {
                           fake_ops_t ops;
                           ops.open_err = EACCES;
                           ops.fb_err = ENOENT;  // 已經開好的 fd 也要關掉
                           proto::serve(sock, ops);
                         }};
    broker::channel_t ch;
    ch.attach(p.take(0));
    int fd = -1;
    EXPECT_EQ(ch.open_card(1, k_wait, fd), EACCES);
    EXPECT_EQ(fd, -1);
    const int drm = null_fd();
    broker::fb_info_t info;
    int fds[broker::k_max_planes];
    EXPECT_EQ(ch.get_fb(drm, 1, true, k_wait, info, fds), ENOENT);
    EXPECT_EQ(fds[0], -1);
    ::close(drm);
    EXPECT_TRUE(ch.usable());
    EXPECT_TRUE(ch.alive());
    ch.close();
  }
  EXPECT_EQ(open_fd_count(), before);
}

// 主行程的 fd 一時用完：只有那一次失敗，有空出來之後照常。整個通道放棄的話，KMS 擷取要重新啟動 server 才會好
TEST(DrmBrokerChannel, RunningOutOfFdsFailsOnlyThatRequest) {
  struct fd_limit_t {
    fd_limit_t() {
      EXPECT_EQ(::getrlimit(RLIMIT_NOFILE, &old), 0);
      rlimit low = old;
      low.rlim_cur = 3;  // 0～2 都開著，之後不管要哪一個新的都拿不到
      EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
    }

    ~fd_limit_t() {
      ::setrlimit(RLIMIT_NOFILE, &old);
    }

    rlimit old {};
  };

  const int before = open_fd_count();
  {
    pair_t p;
    int spare[4] {null_fd(), null_fd(), null_fd(), null_fd()};  // 假的小行程跟測試同一個行程，要附的 fd 先開好
    fake_broker_t child {p.take(1), [&spare](int sock) {
                           for (int i = 0; i < 2; ++i) {
                             proto::request_t req;
                             if (::recv(sock, &req, sizeof(req), 0) != static_cast<ssize_t>(sizeof(req))) {
                               return;
                             }
                             auto rep = reply_to(req);
                             int n = 1;
                             if (req.op == proto::op_getfb) {
                               rep.fb.handle_mask = rep.fb.fd_mask = 0b0011;
                               n = 2;
                             }
                             proto::send_packet(sock, &rep, sizeof(rep), spare + i, n);
                           }
                           proto::serve(sock, fake_ops_t {});
                         }};
    broker::channel_t ch;
    ch.attach(p.take(0));
    const int drm = null_fd();
    broker::fb_info_t info;
    int fds[broker::k_max_planes];
    int fd = -1;
    {
      fd_limit_t limit;
      EXPECT_EQ(ch.open_card(1, k_wait, fd), EMFILE);
      EXPECT_EQ(fd, -1);
      EXPECT_EQ(ch.get_fb(drm, 5, true, k_wait, info, fds), 0);
      EXPECT_EQ(info.handle_mask, 0b0011u);
      EXPECT_EQ(info.fd_mask, 0u);
      EXPECT_EQ(info.export_err, EMFILE);
      EXPECT_EQ(fds[0], -1);
    }
    EXPECT_TRUE(ch.usable());
    EXPECT_EQ(ch.get_fb(drm, 6, true, k_wait, info, fds), 0);
    EXPECT_EQ(info.fd_mask, 0b0011u);
    EXPECT_GE(fds[1], 0);
    proto::close_fds(fds, broker::k_max_planes);
    ::close(drm);
    ch.close();
    child.join();
    proto::close_fds(spare, 4);
  }
  EXPECT_EQ(open_fd_count(), before);
}

TEST(DrmBrokerChannel, OtherDevicesAreRefused) {
  pair_t p;
  fake_broker_t child {p.take(1), [](int sock) {
                         fake_ops_t ops;
                         ops.take_any_fd = false;
                         proto::serve(sock, ops);
                       }};
  broker::channel_t ch;
  ch.attach(p.take(0));
  const int not_drm = null_fd();
  broker::fb_info_t info;
  int fds[broker::k_max_planes];
  EXPECT_EQ(ch.get_fb(not_drm, 1, true, k_wait, info, fds), ENODEV);
  ::close(not_drm);
  ch.close();
}

TEST(DrmBrokerChannel, ServeStopsOnMalformedRequest) {
  const int before = open_fd_count();
  {
    pair_t p;
    std::atomic_bool clean {true};
    {
      fake_broker_t child {p.take(1), [&](int sock) {
                             clean = proto::serve(sock, fake_ops_t {});
                           }};
      const int extra[2] {null_fd(), null_fd()};
      const auto req = request(proto::op_getfb, 1);
      EXPECT_TRUE(proto::send_packet(p.s[0], &req, sizeof(req), extra, 2));
      proto::close_fds(const_cast<int *>(extra), 2);
      proto::reply_t rep;
      EXPECT_EQ(proto::recv_packet(p.s[0], &rep, sizeof(rep), true).len, 0);
    }
    EXPECT_FALSE(clean);
  }
  EXPECT_EQ(open_fd_count(), before);
}

TEST(DrmBrokerChannel, PeerGone) {
  pair_t p;
  broker::channel_t ch;
  ch.attach(p.take(0));
  EXPECT_TRUE(ch.alive());
  ::close(p.take(1));
  EXPECT_FALSE(ch.alive());
  EXPECT_FALSE(ch.usable());
  EXPECT_EQ(ch.lost(), broker::lost_e::closed);
  int fd = -1;
  EXPECT_EQ(ch.open_card(1, k_wait, fd), EPIPE);
}

TEST(DrmBrokerChannel, PeerGoneWhileWaiting) {
  pair_t p;
  fake_broker_t child {p.take(1), [](int sock) {
                         proto::request_t req;
                         proto::recv_packet(sock, &req, sizeof(req), true);
                       }};
  broker::channel_t ch;
  ch.attach(p.take(0));
  int fd = -1;
  const auto began = std::chrono::steady_clock::now();
  EXPECT_EQ(ch.open_card(1, k_wait, fd), EPIPE);
  EXPECT_LT(std::chrono::steady_clock::now() - began, k_wait / 2);  // 對方結束馬上知道，不等逾時
  EXPECT_EQ(ch.lost(), broker::lost_e::closed);
}

TEST(DrmBrokerChannel, TimeoutEndsTheChannel) {
  pair_t p;
  broker::channel_t ch;
  ch.attach(p.take(0));
  int fd = -1;
  const auto began = std::chrono::steady_clock::now();
  EXPECT_EQ(ch.open_card(1, 100ms, fd), EPIPE);
  const auto took = std::chrono::steady_clock::now() - began;
  EXPECT_GE(took, 100ms);
  EXPECT_LT(took, 1s);
  EXPECT_EQ(ch.lost(), broker::lost_e::timeout);
  EXPECT_FALSE(ch.usable());
  // 之後的呼叫立刻失敗
  const auto again = std::chrono::steady_clock::now();
  EXPECT_EQ(ch.open_card(1, k_wait, fd), EPIPE);
  EXPECT_LT(std::chrono::steady_clock::now() - again, 50ms);
}

TEST(DrmBrokerChannel, WrongSequenceEndsTheChannel) {
  const int before = open_fd_count();
  {
    pair_t p;
    fake_broker_t child {p.take(1), [](int sock) {
                           proto::request_t req;
                           proto::recv_packet(sock, &req, sizeof(req), true);
                           auto rep = reply_to(req);
                           ++rep.seq;
                           const int fd = null_fd();
                           proto::send_packet(sock, &rep, sizeof(rep), &fd, 1);
                           ::close(fd);
                         }};
    broker::channel_t ch;
    ch.attach(p.take(0));
    int fd = -1;
    EXPECT_EQ(ch.open_card(1, k_wait, fd), EPIPE);
    EXPECT_EQ(fd, -1);
    EXPECT_EQ(ch.lost(), broker::lost_e::bad_reply);
  }
  EXPECT_EQ(open_fd_count(), before);
}

TEST(DrmBrokerChannel, UnaskedReplyIsNotAlive) {
  pair_t p;
  broker::channel_t ch;
  ch.attach(p.take(0));
  const proto::reply_t stray;
  EXPECT_TRUE(proto::send_packet(p.s[1], &stray, sizeof(stray), nullptr, 0));
  EXPECT_FALSE(ch.alive());
  EXPECT_FALSE(ch.usable());
}

#endif  // __linux__
