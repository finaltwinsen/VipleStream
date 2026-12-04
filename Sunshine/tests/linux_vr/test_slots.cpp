/**
 * @file tests/linux_vr/test_slots.cpp
 * @brief slot 狀態機，以及真的走 capture.sock 的 ack／斷線／重連。
 */
#include "src/platform/linux/vr_linux_capture.h"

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

namespace {

  std::string temp_socket() {
    std::string dir = (std::filesystem::temp_directory_path() / "b6-slots-XXXXXX").string();
    if (::mkdtemp(dir.data()) == nullptr) {
      return {};
    }
    return dir + "/capture.sock";
  }

  InitMsg make_init(uint32_t epoch, uint32_t reserved) {
    InitMsg msg {};
    msg.magic = kProtoMagic;
    msg.epoch = epoch;
    msg.width = 320;
    msg.height = 240;
    msg.eye_width = 160;
    msg.vk_format = 44;
    msg.pid = 1;
    msg.reserved = reserved;
    msg.alloc_size[0] = 100;
    msg.alloc_size[1] = 100;
    msg.alloc_size[2] = 100;
    return msg;
  }

  FrameMsg make_frame(uint32_t epoch, uint32_t slot, uint64_t tick) {
    FrameMsg msg {};
    msg.tick = tick;
    msg.epoch = epoch;
    msg.slot = slot;
    return msg;
  }

  struct Pipes {
    int read_fd[3] = {-1, -1, -1};
    int write_fd[3] = {-1, -1, -1};

    Pipes() {
      for (int i = 0; i < 3; ++i) {
        int pair[2] = {-1, -1};
        if (::pipe(pair) != 0) {
          continue;
        }
        read_fd[i] = pair[0];
        write_fd[i] = pair[1];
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
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
  }

  bool send_bytes(int sock, const void *data, size_t size, const int *fds, int fd_count) {
    char control[CMSG_SPACE(sizeof(int) * 8)] {};
    iovec iov {};
    iov.iov_base = const_cast<void *>(data);
    iov.iov_len = size;
    msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (fd_count > 0) {
      msg.msg_control = control;
      msg.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<size_t>(fd_count));
      cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int) * static_cast<size_t>(fd_count));
      std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * static_cast<size_t>(fd_count));
    }
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(size);
  }

  bool wait_kind(CaptureServer &server, CaptureServer::Kind kind, CaptureServer::Event &event) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!server.wait_event(event, std::chrono::milliseconds(200))) {
        continue;
      }
      if (event.kind == kind) {
        return true;
      }
      close_ring_fds(event);
    }
    return false;
  }

  bool no_ack(int sock) {
    pollfd pfd {};
    pfd.fd = sock;
    pfd.events = POLLIN;
    int polled = ::poll(&pfd, 1, 150);
    return polled == 0;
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

}  // namespace

TEST(SlotBook, HoldRejectsDuplicateUntilRelease) {
  SlotBook book;
  book.reset(4);
  EXPECT_TRUE(book.on_frame(4, 0));
  EXPECT_FALSE(book.on_frame(4, 0));
  EXPECT_TRUE(book.on_frame(4, 1));
  EXPECT_FALSE(book.on_frame(3, 2));
  EXPECT_FALSE(book.on_frame(4, 9));
  EXPECT_EQ(book.held_count(), 2);
  EXPECT_TRUE(book.release(4, 0));
  EXPECT_FALSE(book.release(4, 0));
  EXPECT_TRUE(book.release(4, 1));
  EXPECT_FALSE(book.release(4, 1));
  EXPECT_EQ(book.held_count(), 0);
  book.reset(5);
  EXPECT_EQ(book.held_count(), 0);
  EXPECT_TRUE(book.on_frame(5, 0));
  EXPECT_FALSE(book.release(4, 0));
}

TEST(CaptureSocket, AckOnceAndDuplicateIsSilent) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();

  int sock = connect_to(path);
  ASSERT_GE(sock, 0);
  Pipes pipes;
  InitMsg init = make_init(1, 0);
  ASSERT_TRUE(send_bytes(sock, &init, sizeof(init), pipes.read_fd, 3));
  CaptureServer::Event event;
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  EXPECT_EQ(event.ring.msg.epoch, 1u);
  close_ring_fds(event);

  FrameMsg frame = make_frame(1, 0, 1);
  ASSERT_TRUE(send_bytes(sock, &frame, sizeof(frame), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));
  EXPECT_EQ(event.frame.slot, 0u);
  EXPECT_TRUE(no_ack(sock));

  FrameMsg again = make_frame(1, 0, 2);
  ASSERT_TRUE(send_bytes(sock, &again, sizeof(again), nullptr, 0));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (server.stats().rejected_frames == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_GE(server.stats().rejected_frames, 1u);
  EXPECT_FALSE(server.wait_event(event, std::chrono::milliseconds(100)));

  FrameMsg other = make_frame(1, 1, 3);
  ASSERT_TRUE(send_bytes(sock, &other, sizeof(other), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));
  EXPECT_EQ(event.frame.slot, 1u);

  EXPECT_TRUE(server.release(1, 0));
  AckMsg ack {};
  ASSERT_TRUE(read_ack(sock, ack));
  EXPECT_EQ(ack.epoch, 1u);
  EXPECT_EQ(ack.slot, 0u);
  uint64_t dup_before = server.stats().duplicate_releases;
  EXPECT_FALSE(server.release(1, 0));
  EXPECT_EQ(server.stats().duplicate_releases, dup_before + 1);
  EXPECT_TRUE(no_ack(sock));
  EXPECT_GE(server.stats().acks, 1u);
  EXPECT_GE(server.stats().connects, 1u);

  ::close(sock);
  server.stop();
}

TEST(CaptureSocket, ReinitDropsHeldEpoch) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  int sock = connect_to(path);
  ASSERT_GE(sock, 0);

  Pipes first;
  InitMsg init = make_init(1, 0);
  ASSERT_TRUE(send_bytes(sock, &init, sizeof(init), first.read_fd, 3));
  CaptureServer::Event event;
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  close_ring_fds(event);
  FrameMsg frame = make_frame(1, 0, 1);
  ASSERT_TRUE(send_bytes(sock, &frame, sizeof(frame), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));

  Pipes second;
  InitMsg next = make_init(2, pack_reserved(1, CaptureSource::PresentLayer, CaptureLayout::Sbs, false));
  ASSERT_TRUE(send_bytes(sock, &next, sizeof(next), second.read_fd, 3));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  EXPECT_EQ(event.ring.msg.epoch, 2u);
  EXPECT_EQ(event.ring.source, CaptureSource::PresentLayer);
  close_ring_fds(event);
  EXPECT_FALSE(server.release(1, 0));

  FrameMsg stale = make_frame(1, 0, 2);
  ASSERT_TRUE(send_bytes(sock, &stale, sizeof(stale), nullptr, 0));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  uint64_t rejected = server.stats().rejected_frames;
  while (server.stats().rejected_frames == rejected && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_GT(server.stats().rejected_frames, rejected);

  FrameMsg fresh = make_frame(2, 0, 3);
  ASSERT_TRUE(send_bytes(sock, &fresh, sizeof(fresh), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));
  EXPECT_EQ(event.frame.epoch, 2u);
  EXPECT_TRUE(server.release(2, 0));
  AckMsg ack {};
  ASSERT_TRUE(read_ack(sock, ack));
  EXPECT_EQ(ack.epoch, 2u);
  ::close(sock);
  server.stop();
}

TEST(CaptureSocket, DisconnectThenNewEpoch) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();

  int sock = connect_to(path);
  ASSERT_GE(sock, 0);
  Pipes pipes;
  InitMsg init = make_init(1, 0);
  ASSERT_TRUE(send_bytes(sock, &init, sizeof(init), pipes.read_fd, 3));
  CaptureServer::Event event;
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  close_ring_fds(event);
  FrameMsg frame = make_frame(1, 0, 1);
  ASSERT_TRUE(send_bytes(sock, &frame, sizeof(frame), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));
  ::close(sock);
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Disconnected, event));
  EXPECT_FALSE(server.release(1, 0));
  EXPECT_GE(server.stats().disconnects, 1u);

  sock = connect_to(path);
  ASSERT_GE(sock, 0);
  Pipes again;
  InitMsg next = make_init(5, 0);
  ASSERT_TRUE(send_bytes(sock, &next, sizeof(next), again.read_fd, 3));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  EXPECT_EQ(event.ring.msg.epoch, 5u);
  close_ring_fds(event);
  FrameMsg reused = make_frame(5, 0, 1);
  ASSERT_TRUE(send_bytes(sock, &reused, sizeof(reused), nullptr, 0));
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Frame, event));
  EXPECT_TRUE(server.release(5, 0));
  EXPECT_FALSE(server.release(1, 0));
  AckMsg ack {};
  ASSERT_TRUE(read_ack(sock, ack));
  EXPECT_EQ(ack.slot, 0u);
  EXPECT_EQ(ack.epoch, 5u);
  ::close(sock);
  server.stop();
}

TEST(CaptureSocket, LongerInitIsAccepted) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  int sock = connect_to(path);
  ASSERT_GE(sock, 0);
  Pipes pipes;
  InitMsg init = make_init(8, pack_reserved(1, CaptureSource::PresentLayer, CaptureLayout::Sbs, false));
  std::vector<uint8_t> bytes(sizeof(init) + 4, 0);
  std::memcpy(bytes.data(), &init, sizeof(init));
  ASSERT_TRUE(send_bytes(sock, bytes.data(), bytes.size(), pipes.read_fd, 3));
  CaptureServer::Event event;
  ASSERT_TRUE(wait_kind(server, CaptureServer::Kind::Ring, event));
  EXPECT_EQ(event.ring.version, 1u);
  EXPECT_EQ(event.ring.source, CaptureSource::PresentLayer);
  EXPECT_EQ(server.stats().inits, 1u);
  close_ring_fds(event);
  ::close(sock);
  server.stop();
}

// vr_linux_capture_socket 可以由設定指定路徑（2026-12-04）。指到一個既有的普通檔時 start() 要拒絕，
// 而且結束時不可以把那個檔刪掉（原本 stop() 不管有沒有綁上都會 unlink 設定的路徑）。
TEST(CaptureSocket, ConfiguredPathOnARegularFileIsLeftAlone) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  {
    std::FILE *f = std::fopen(path.c_str(), "w");
    ASSERT_NE(f, nullptr);
    std::fputs("not a socket\n", f);
    std::fclose(f);
  }
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  EXPECT_FALSE(server.start(options));
  server.stop();
  EXPECT_TRUE(std::filesystem::exists(path)) << "stop() removed a file this server never bound";
  std::filesystem::remove(path);
}

// 綁上過的 socket，結束時照舊刪掉（下一個 server 才能用同一個路徑）
TEST(CaptureSocket, BoundSocketIsRemovedOnStop) {
  const std::string path = temp_socket();
  ASSERT_FALSE(path.empty());
  CaptureServer server;
  CaptureServer::Options options;
  options.socket_path = path;
  ASSERT_TRUE(server.start(options)) << server.last_error();
  EXPECT_TRUE(std::filesystem::exists(path));
  server.stop();
  EXPECT_FALSE(std::filesystem::exists(path));
}
