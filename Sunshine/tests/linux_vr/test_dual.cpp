/**
 * @file tests/linux_vr/test_dual.cpp
 * @brief §VR-DUAL-EYE：左右眼依 tick 配對（EyePairer），以及 capture.sock 同時接兩條連線。
 */
#include "src/platform/linux/vr_linux_capture.h"
#include "src/platform/linux/vr_linux_pair.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace platf::linux_vr;
using namespace std::chrono_literals;

namespace {

  EyeFrame frame_of(uint64_t tick, uint32_t slot, std::chrono::steady_clock::time_point at = {}) {
    EyeFrame f;
    f.tick = tick;
    f.epoch = 1;
    f.slot = slot;
    f.arrived = at;
    return f;
  }

  std::string temp_socket() {
    std::string dir = (std::filesystem::temp_directory_path() / "dual-XXXXXX").string();
    if (::mkdtemp(dir.data()) == nullptr) {
      return {};
    }
    return dir + "/capture.sock";
  }

  InitMsg make_init(uint32_t epoch, uint32_t reserved, uint32_t pid = 7) {
    InitMsg msg {};
    msg.magic = kProtoMagic;
    msg.epoch = epoch;
    msg.width = 320;
    msg.height = 240;
    msg.eye_width = 160;
    msg.vk_format = 44;
    msg.pid = pid;
    msg.reserved = reserved;
    msg.alloc_size[0] = msg.alloc_size[1] = msg.alloc_size[2] = 100;
    return msg;
  }

  struct Pipes {
    int read_fd[3] = {-1, -1, -1};
    int write_fd[3] = {-1, -1, -1};

    Pipes() {
      for (int i = 0; i < 3; ++i) {
        int pair[2] = {-1, -1};
        if (::pipe(pair) == 0) {
          read_fd[i] = pair[0];
          write_fd[i] = pair[1];
        }
      }
    }

    ~Pipes() {
      for (int fd : read_fd) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
      for (int fd : write_fd) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
    }
  };

  int connect_to(const std::string &path) {
    for (int attempt = 0; attempt < 50; ++attempt) {
      int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
      if (fd < 0) {
        return -1;
      }
      sockaddr_un addr {};
      addr.sun_family = AF_UNIX;
      std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
      if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
        return fd;
      }
      ::close(fd);
      std::this_thread::sleep_for(20ms);
    }
    return -1;
  }

  bool send_init(int sock, const InitMsg &init, const Pipes &pipes) {
    char control[CMSG_SPACE(sizeof(int) * 3)] {};
    iovec iov {};
    iov.iov_base = const_cast<InitMsg *>(&init);
    iov.iov_len = sizeof(init);
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 3);
    std::memcpy(CMSG_DATA(cmsg), pipes.read_fd, sizeof(int) * 3);
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(init));
  }

  bool send_frame(int sock, uint32_t epoch, uint32_t slot, uint64_t tick) {
    FrameMsg msg {};
    msg.tick = tick;
    msg.epoch = epoch;
    msg.slot = slot;
    return ::send(sock, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
  }

  bool next_event(CaptureServer &server, CaptureServer::Event &event, int wait_ms = 1500) {
    return server.wait_event(event, std::chrono::milliseconds(wait_ms));
  }

  bool read_ack(int sock, AckMsg &ack) {
    pollfd pfd {};
    pfd.fd = sock;
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, 500) <= 0) {
      return false;
    }
    return ::recv(sock, &ack, sizeof(ack), 0) == static_cast<ssize_t>(sizeof(ack));
  }

  const uint32_t kLeft = pack_reserved(1, CaptureSource::PresentLayer, CaptureLayout::SeparateEyes, false);
  const uint32_t kRight = pack_reserved(1, CaptureSource::PresentLayer, CaptureLayout::SeparateEyes, true);

}  // namespace

// ── EyePairer ────────────────────────────────────────────────────────────────────────────────

TEST(EyePairer, PairsEqualTicksInEitherOrder) {
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  EXPECT_FALSE(pairer.on_frame(0, frame_of(5, 0), left, right, drops));
  EXPECT_TRUE(pairer.on_frame(1, frame_of(5, 2), left, right, drops));
  EXPECT_EQ(left.tick, 5u);
  EXPECT_EQ(right.tick, 5u);
  EXPECT_EQ(left.slot, 0u);
  EXPECT_EQ(right.slot, 2u);
  // 右眼先到
  EXPECT_FALSE(pairer.on_frame(1, frame_of(6, 1), left, right, drops));
  EXPECT_TRUE(pairer.on_frame(0, frame_of(6, 0), left, right, drops));
  EXPECT_EQ(left.slot, 0u);
  EXPECT_EQ(right.slot, 1u);
  EXPECT_TRUE(drops.empty());
  EXPECT_EQ(pairer.stats().pairs, 2u);
}

TEST(EyePairer, InterleavedSocketsStillPairByTick) {
  // 兩條 socket 各自有序，跨 socket 交錯：左 5、左 6、右 5、右 6
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  EXPECT_FALSE(pairer.on_frame(0, frame_of(5, 0), left, right, drops));
  EXPECT_FALSE(pairer.on_frame(0, frame_of(6, 1), left, right, drops));
  ASSERT_TRUE(pairer.on_frame(1, frame_of(5, 0), left, right, drops));
  EXPECT_EQ(left.tick, 5u);
  EXPECT_EQ(right.tick, 5u);
  ASSERT_TRUE(pairer.on_frame(1, frame_of(6, 1), left, right, drops));
  EXPECT_EQ(left.tick, 6u);
  EXPECT_EQ(right.tick, 6u);
  EXPECT_TRUE(drops.empty());
}

TEST(EyePairer, NeverPairsDifferentTicks) {
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  // 右眼少了 5：左 5 不能跟右 6 配
  EXPECT_FALSE(pairer.on_frame(0, frame_of(5, 0), left, right, drops));
  EXPECT_FALSE(pairer.on_frame(1, frame_of(6, 1), left, right, drops));
  ASSERT_EQ(drops.size(), 1u);
  EXPECT_EQ(drops[0].eye, 0);
  EXPECT_EQ(drops[0].frame.tick, 5u);
  drops.clear();
  ASSERT_TRUE(pairer.on_frame(0, frame_of(6, 1), left, right, drops));
  EXPECT_EQ(left.tick, 6u);
  EXPECT_EQ(right.tick, 6u);
  EXPECT_EQ(pairer.stats().dropped_no_partner, 1u);
}

TEST(EyePairer, LateFrameWhosePartnerIsGoneIsReturned) {
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  // 右眼已經送到 8，左眼的 7 才來：不會有伴，立刻退回
  EXPECT_FALSE(pairer.on_frame(1, frame_of(8, 0), left, right, drops));
  EXPECT_FALSE(pairer.on_frame(0, frame_of(7, 0), left, right, drops));
  ASSERT_EQ(drops.size(), 1u);
  EXPECT_EQ(drops[0].eye, 0);
  EXPECT_EQ(drops[0].frame.tick, 7u);
  EXPECT_EQ(pairer.pending(0), 0u);
  EXPECT_EQ(pairer.pending(1), 1u);
}

TEST(EyePairer, OneSideOnlyNeverBlocks) {
  // 只有左眼在送：等著的最多三個，超過退回最舊的；到期全部退回
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  const auto t0 = std::chrono::steady_clock::now();
  for (uint64_t tick = 1; tick <= 5; ++tick) {
    EXPECT_FALSE(pairer.on_frame(0, frame_of(tick, static_cast<uint32_t>(tick % 3), t0), left, right, drops));
  }
  EXPECT_EQ(pairer.pending(0), EyePairer::kMaxPending);
  EXPECT_EQ(drops.size(), 2u);
  drops.clear();
  pairer.expire(t0 + 50ms, 100ms, drops);
  EXPECT_TRUE(drops.empty());
  pairer.expire(t0 + 100ms, 100ms, drops);
  EXPECT_EQ(drops.size(), 3u);
  EXPECT_EQ(pairer.pending(0), 0u);
  EXPECT_EQ(pairer.stats().dropped_timeout, 3u);
  EXPECT_EQ(pairer.stats().pairs, 0u);
}

TEST(EyePairer, TickRestartDropsEverythingPending) {
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  EXPECT_FALSE(pairer.on_frame(1, frame_of(100, 0), left, right, drops));
  EXPECT_FALSE(pairer.on_frame(0, frame_of(101, 0), left, right, drops));
  drops.clear();
  // 左眼的 tick 倒退（擷取端重來）：舊的右 100、左 101 都作廢，新的 1 不會配到舊的
  EXPECT_FALSE(pairer.on_frame(0, frame_of(1, 1), left, right, drops));
  EXPECT_EQ(pairer.pending(1), 0u);
  ASSERT_TRUE(pairer.on_frame(1, frame_of(1, 1), left, right, drops));
  EXPECT_EQ(left.tick, 1u);
  EXPECT_EQ(right.tick, 1u);
}

TEST(EyePairer, ClearReturnsAllPending) {
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  pairer.on_frame(0, frame_of(3, 0), left, right, drops);
  pairer.on_frame(0, frame_of(4, 1), left, right, drops);
  pairer.clear(drops);
  EXPECT_EQ(drops.size(), 2u);
  EXPECT_EQ(pairer.pending(0), 0u);
  // 清掉之後右眼的舊 tick 不會被當成「對方已經超前」
  drops.clear();
  EXPECT_FALSE(pairer.on_frame(1, frame_of(2, 0), left, right, drops));
  EXPECT_TRUE(drops.empty());
}

TEST(EyePairer, EyeThatIsAlwaysOneFrameLateStillPairsEveryTick) {
  // 一張卡比另一張慢：右眼的每一幀都在左眼的下一幀之後才到。每個 tick 都要配得起來，沒有一幀被退回。
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  for (uint64_t tick = 1; tick <= 20; ++tick) {
    EXPECT_FALSE(pairer.on_frame(0, frame_of(tick, static_cast<uint32_t>(tick % 3)), left, right, drops));
    if (tick > 1) {
      ASSERT_TRUE(pairer.on_frame(1, frame_of(tick - 1, static_cast<uint32_t>((tick - 1) % 3)), left, right, drops));
      EXPECT_EQ(left.tick, tick - 1);
      EXPECT_EQ(right.tick, tick - 1);
      EXPECT_EQ(left.slot, right.slot);
    }
    EXPECT_LE(pairer.pending(0), 2u);
  }
  EXPECT_TRUE(drops.empty());
  EXPECT_EQ(pairer.stats().pairs, 19u);
}

TEST(EyePairer, EyeAtHalfRateReturnsTheUnpairedFrames) {
  // 右眼那張卡只跟得上一半：左眼沒有伴的幀要退回（不然三個 slot 會被佔死），有伴的照配。
  EyePairer pairer;
  std::vector<EyePairer::Dropped> drops;
  EyeFrame left, right;
  uint64_t pairs = 0;
  for (uint64_t tick = 1; tick <= 20; ++tick) {
    EXPECT_FALSE(pairer.on_frame(0, frame_of(tick, static_cast<uint32_t>(tick % 3)), left, right, drops));
    if ((tick % 2) == 0) {
      ASSERT_TRUE(pairer.on_frame(1, frame_of(tick, 0), left, right, drops));
      EXPECT_EQ(left.tick, tick);
      EXPECT_EQ(right.tick, tick);
      ++pairs;
    }
    EXPECT_LE(pairer.pending(0), 1u);
  }
  EXPECT_EQ(pairs, 10u);
  ASSERT_EQ(drops.size(), 10u);
  for (const EyePairer::Dropped &drop : drops) {
    EXPECT_EQ(drop.eye, 0);
    EXPECT_EQ(drop.frame.tick % 2, 1u);
  }
  EXPECT_EQ(pairer.stats().dropped_no_partner, 10u);
  EXPECT_EQ(pairer.pending(1), 0u);
}

// ── 角色 ─────────────────────────────────────────────────────────────────────────────────────

TEST(ConnRole, OnlyLeftPlusRightCoexist) {
  EXPECT_FALSE(roles_conflict(ConnRole::Left, ConnRole::Right));
  EXPECT_FALSE(roles_conflict(ConnRole::Right, ConnRole::Left));
  EXPECT_TRUE(roles_conflict(ConnRole::Left, ConnRole::Left));
  EXPECT_TRUE(roles_conflict(ConnRole::Sbs, ConnRole::Sbs));
  EXPECT_TRUE(roles_conflict(ConnRole::Sbs, ConnRole::Right));
  EXPECT_FALSE(roles_conflict(ConnRole::None, ConnRole::Sbs));
}

// ── capture.sock 兩條連線 ─────────────────────────────────────────────────────────────────────

TEST(CaptureServerDual, LeftAndRightHaveSeparateSlotsAndAcks) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  Pipes pipes_l, pipes_r;
  const int left = connect_to(path);
  const int right = connect_to(path);
  ASSERT_GE(left, 0);
  ASSERT_GE(right, 0);
  ASSERT_TRUE(send_init(left, make_init(3, kLeft), pipes_l));
  CaptureServer::Event ring_l;
  ASSERT_TRUE(next_event(server, ring_l));
  ASSERT_EQ(ring_l.kind, CaptureServer::Kind::Ring);
  EXPECT_FALSE(ring_l.ring.right_eye);
  ASSERT_TRUE(send_init(right, make_init(3, kRight), pipes_r));
  CaptureServer::Event ring_r;
  ASSERT_TRUE(next_event(server, ring_r));
  ASSERT_EQ(ring_r.kind, CaptureServer::Kind::Ring);
  EXPECT_TRUE(ring_r.ring.right_eye);
  EXPECT_NE(ring_l.conn, ring_r.conn);
  close_ring_fds(ring_l);
  close_ring_fds(ring_r);

  // 同一個 slot 編號、同一個 epoch，兩條連線各算各的
  ASSERT_TRUE(send_frame(left, 3, 0, 11));
  ASSERT_TRUE(send_frame(right, 3, 0, 11));
  CaptureServer::Event a, b;
  ASSERT_TRUE(next_event(server, a));
  ASSERT_TRUE(next_event(server, b));
  EXPECT_EQ(a.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(b.kind, CaptureServer::Kind::Frame);
  EXPECT_NE(a.conn, b.conn);
  EXPECT_EQ(a.frame.tick, 11u);
  EXPECT_EQ(b.frame.tick, 11u);

  // 還右眼：只有右眼那條收到 ack
  EXPECT_TRUE(server.release(ring_r.conn, 3, 0));
  AckMsg ack {};
  ASSERT_TRUE(read_ack(right, ack));
  EXPECT_EQ(ack.slot, 0u);
  pollfd pfd {left, POLLIN, 0};
  EXPECT_EQ(::poll(&pfd, 1, 100), 0);
  EXPECT_FALSE(server.release(ring_r.conn, 3, 0));  // 重複
  EXPECT_TRUE(server.release(ring_l.conn, 3, 0));
  ASSERT_TRUE(read_ack(left, ack));

  // 右眼斷線：事件帶右眼的編號，左眼照常
  ::close(right);
  CaptureServer::Event gone;
  ASSERT_TRUE(next_event(server, gone));
  EXPECT_EQ(gone.kind, CaptureServer::Kind::Disconnected);
  EXPECT_EQ(gone.conn, ring_r.conn);
  ASSERT_TRUE(send_frame(left, 3, 1, 12));
  CaptureServer::Event more;
  ASSERT_TRUE(next_event(server, more));
  EXPECT_EQ(more.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(more.conn, ring_l.conn);
  EXPECT_TRUE(server.release(ring_l.conn, 3, 1));

  // 右眼重連（新的 epoch）：拿到新的 Ring，舊 epoch 的 release 不成立
  Pipes pipes_r2;
  const int right2 = connect_to(path);
  ASSERT_GE(right2, 0);
  ASSERT_TRUE(send_init(right2, make_init(4, kRight), pipes_r2));
  CaptureServer::Event ring_r2;
  ASSERT_TRUE(next_event(server, ring_r2));
  ASSERT_EQ(ring_r2.kind, CaptureServer::Kind::Ring);
  EXPECT_TRUE(ring_r2.ring.right_eye);
  EXPECT_EQ(ring_r2.ring.msg.epoch, 4u);
  close_ring_fds(ring_r2);
  EXPECT_FALSE(server.release(ring_r2.conn, 3, 0));

  ::close(left);
  ::close(right2);
  server.stop();
}

TEST(CaptureServerDual, SlotOfAReplacedRingIsNotAckedOnTheNewCapture) {
  // 擷取端重開：新的連線拿到同一個編號，epoch 又從同一個值開始（雙卡 layer 每次啟動都是 1）。
  // 上層手上還留著舊環的 slot（影像還在池子裡），晚一點才還：不能變成對新連線同一個 slot 的 ack。
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  Pipes pipes_a, pipes_b;
  const int first = connect_to(path);
  ASSERT_GE(first, 0);
  ASSERT_TRUE(send_init(first, make_init(1, kLeft), pipes_a));
  CaptureServer::Event ring_a;
  ASSERT_TRUE(next_event(server, ring_a));
  ASSERT_EQ(ring_a.kind, CaptureServer::Kind::Ring);
  EXPECT_NE(ring_a.ring_id, 0u);
  close_ring_fds(ring_a);
  ASSERT_TRUE(send_frame(first, 1, 0, 50));
  CaptureServer::Event old_frame;
  ASSERT_TRUE(next_event(server, old_frame));
  ASSERT_EQ(old_frame.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(old_frame.ring_id, ring_a.ring_id);

  ::close(first);
  CaptureServer::Event gone;
  ASSERT_TRUE(next_event(server, gone));
  ASSERT_EQ(gone.kind, CaptureServer::Kind::Disconnected);

  const int second = connect_to(path);
  ASSERT_GE(second, 0);
  ASSERT_TRUE(send_init(second, make_init(1, kLeft), pipes_b));
  CaptureServer::Event ring_b;
  ASSERT_TRUE(next_event(server, ring_b));
  ASSERT_EQ(ring_b.kind, CaptureServer::Kind::Ring);
  EXPECT_EQ(ring_b.conn, ring_a.conn);  // 編號被重用
  EXPECT_EQ(ring_b.ring.msg.epoch, ring_a.ring.msg.epoch);
  EXPECT_NE(ring_b.ring_id, ring_a.ring_id);
  close_ring_fds(ring_b);
  ASSERT_TRUE(send_frame(second, 1, 0, 1));
  CaptureServer::Event new_frame;
  ASSERT_TRUE(next_event(server, new_frame));
  ASSERT_EQ(new_frame.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(new_frame.ring_id, ring_b.ring_id);

  // 舊環的 slot 0 現在才還：新連線的 slot 0 還沒讀完，不能收到 ack
  EXPECT_FALSE(server.release(old_frame.conn, old_frame.ring_id, old_frame.frame.epoch, old_frame.frame.slot));
  pollfd pfd {second, POLLIN, 0};
  EXPECT_EQ(::poll(&pfd, 1, 150), 0);
  EXPECT_EQ(server.stats().stale_releases, 1u);
  EXPECT_EQ(server.stats().acks, 0u);
  // 新環自己的還：照常
  EXPECT_TRUE(server.release(new_frame.conn, new_frame.ring_id, new_frame.frame.epoch, new_frame.frame.slot));
  AckMsg ack {};
  ASSERT_TRUE(read_ack(second, ack));
  EXPECT_EQ(ack.slot, 0u);

  // 同一條連線重送 InitMsg（同一個 epoch）也是新的環
  ASSERT_TRUE(send_frame(second, 1, 1, 2));
  CaptureServer::Event held;
  ASSERT_TRUE(next_event(server, held));
  ASSERT_EQ(held.kind, CaptureServer::Kind::Frame);
  Pipes pipes_c;
  ASSERT_TRUE(send_init(second, make_init(1, kLeft), pipes_c));
  CaptureServer::Event ring_c;
  ASSERT_TRUE(next_event(server, ring_c));
  ASSERT_EQ(ring_c.kind, CaptureServer::Kind::Ring);
  EXPECT_NE(ring_c.ring_id, ring_b.ring_id);
  close_ring_fds(ring_c);
  ASSERT_TRUE(send_frame(second, 1, 1, 3));
  CaptureServer::Event again;
  ASSERT_TRUE(next_event(server, again));
  ASSERT_EQ(again.kind, CaptureServer::Kind::Frame);
  EXPECT_FALSE(server.release(held.conn, held.ring_id, held.frame.epoch, held.frame.slot));
  EXPECT_EQ(::poll(&pfd, 1, 150), 0);
  EXPECT_TRUE(server.release(again.conn, again.ring_id, again.frame.epoch, again.frame.slot));
  ASSERT_TRUE(read_ack(second, ack));
  EXPECT_EQ(ack.slot, 1u);

  ::close(second);
  server.stop();
}

TEST(CaptureServerDual, ConflictingCaptureWaitsUntilTheFirstLeaves) {
  // 兩個並排影像的擷取同時連上：第二個停著，第一個離開才輪到它（跟舊版排在 listen 佇列等價）
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  Pipes pipes_a, pipes_b;
  const int first = connect_to(path);
  ASSERT_GE(first, 0);
  ASSERT_TRUE(send_init(first, make_init(1, 0, 100), pipes_a));
  CaptureServer::Event ring_a;
  ASSERT_TRUE(next_event(server, ring_a));
  ASSERT_EQ(ring_a.kind, CaptureServer::Kind::Ring);
  EXPECT_EQ(ring_a.conn, 0);
  EXPECT_EQ(ring_a.ring.msg.pid, 100u);
  close_ring_fds(ring_a);

  const int second = connect_to(path);
  ASSERT_GE(second, 0);
  ASSERT_TRUE(send_init(second, make_init(9, 0, 200), pipes_b));
  ASSERT_TRUE(send_frame(second, 9, 0, 1));
  CaptureServer::Event none;
  EXPECT_FALSE(next_event(server, none, 300));
  EXPECT_EQ(server.stats().parked, 1u);

  // 第一個照常
  ASSERT_TRUE(send_frame(first, 1, 0, 50));
  CaptureServer::Event frame_a;
  ASSERT_TRUE(next_event(server, frame_a));
  EXPECT_EQ(frame_a.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(frame_a.conn, 0);
  EXPECT_TRUE(server.release(1, 0));

  ::close(first);
  CaptureServer::Event gone;
  ASSERT_TRUE(next_event(server, gone));
  EXPECT_EQ(gone.kind, CaptureServer::Kind::Disconnected);
  EXPECT_EQ(gone.conn, 0);
  CaptureServer::Event ring_b;
  ASSERT_TRUE(next_event(server, ring_b));
  ASSERT_EQ(ring_b.kind, CaptureServer::Kind::Ring);
  EXPECT_EQ(ring_b.ring.msg.pid, 200u);
  close_ring_fds(ring_b);
  // 停著時留在 socket 裡的幀，現在才讀
  CaptureServer::Event frame_b;
  ASSERT_TRUE(next_event(server, frame_b));
  EXPECT_EQ(frame_b.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(frame_b.conn, ring_b.conn);
  EXPECT_EQ(frame_b.frame.tick, 1u);
  EXPECT_TRUE(server.release(ring_b.conn, 9, 0));

  ::close(second);
  server.stop();
}

TEST(CaptureServerDual, WaitingCaptureThatLeavesMakesNoEvent) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  Pipes pipes_a, pipes_b;
  const int first = connect_to(path);
  ASSERT_TRUE(send_init(first, make_init(1, kLeft), pipes_a));
  CaptureServer::Event ring_a;
  ASSERT_TRUE(next_event(server, ring_a));
  close_ring_fds(ring_a);
  // 第二個左眼：衝突，停著；然後自己走掉
  const int second = connect_to(path);
  ASSERT_TRUE(send_init(second, make_init(2, kLeft), pipes_b));
  CaptureServer::Event none;
  EXPECT_FALSE(next_event(server, none, 300));
  ::close(second);
  EXPECT_FALSE(next_event(server, none, 500));
  EXPECT_GE(server.stats().disconnects, 1u);
  // 第一個不受影響
  ASSERT_TRUE(send_frame(first, 1, 2, 9));
  CaptureServer::Event frame;
  ASSERT_TRUE(next_event(server, frame));
  EXPECT_EQ(frame.kind, CaptureServer::Kind::Frame);
  EXPECT_EQ(frame.conn, ring_a.conn);
  ::close(first);
  server.stop();
}
