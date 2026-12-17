/**
 * @file tests/linux_vr/test_ipc.cpp
 * @brief §VR-IPC：控制協定的編解碼、握手（含版本不符、uid 核對）、memfd 經 SCM_RIGHTS 傳遞與封印、
 *        擷取 socket 的 abstract 名稱、runtime 端給 layer 用的擷取轉接。
 *
 * 只用 abstract socket 與 memfd，不碰 GPU。名稱都帶測試行程的 pid，不會撞到同一個帳號正在跑的 server
 * （唯一例外是 RuntimeClientRealName：撞到就跳過）。
 */
#include "src/platform/linux/vr_linux_capture.h"
#include "src/platform/linux/vr_linux_ipc.h"
#include "src/vr/vr_dualgpu_profiles.h"
#include "tools/linux_vr/common/viple_vr_ipc.h"
#include "viple_eye_state.h"
#include "viple_xr_ipc_client.h"
#include "viple_xr_proto.h"
#include "viple_xr_track.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <string>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace platf::linux_vr;
namespace ipc = viple_vr_ipc;
using namespace std::chrono_literals;

namespace {
  std::string unique_name(const char *tag) {
    static int counter = 0;
    return std::string("viple-test-") + tag + "-" + std::to_string(getpid()) + "-" + std::to_string(++counter);
  }

  struct Regions {
    int fd[ipc::kRegionCount] = {-1, -1, -1};
    void *ptr[ipc::kRegionCount] = {nullptr, nullptr, nullptr};

    Regions() {
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        fd[i] = make_region_memfd("viple-test-region", &ptr[i]);
      }
    }

    ~Regions() {
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        if (ptr[i]) munmap(ptr[i], ipc::kRegionBytes);
        if (fd[i] >= 0) close(fd[i]);
      }
    }
  };

  ipc_session_t sample_session() {
    ipc_session_t s;
    s.eye_width = 1440;
    s.eye_height = 1440;
    s.hz_milli = 72000;
    s.layer_mode = ipc::LayerMode::Dual;
    s.layer_capture = true;
    return s;
  }

  ControlServer::Options options_for(const std::string &name, const Regions &r) {
    ControlServer::Options o;
    o.name = name;
    o.uid = getuid();
    for (uint32_t i = 0; i < ipc::kRegionCount; i++) o.region_fd[i] = r.fd[i];
    o.capture_name = name + "-cap";
    o.hello_timeout_ms = 300;
    return o;
  }
}  // namespace

// ── 編解碼 ────────────────────────────────────────────────────────────

TEST(IpcProto, Layout) {
  EXPECT_EQ(sizeof(ipc::Header), 16u);
  EXPECT_EQ(sizeof(ipc::Hello), 64u);
  EXPECT_EQ(sizeof(ipc::Session), 160u);
  EXPECT_EQ(offsetof(ipc::Header, magic), 0u);
  EXPECT_EQ(offsetof(ipc::Header, version), 4u);
  // 共享區的版面要放得進一個 region
  EXPECT_LE(sizeof(viple_xr::TrackShm), ipc::kRegionBytes);
  EXPECT_LE(sizeof(viple_xr::StampShm), ipc::kRegionBytes);
  EXPECT_LE(sizeof(viple_xr::HapticShm), ipc::kRegionBytes);
  EXPECT_EQ(viple_xr::kTrackMapBytes, ipc::kRegionBytes);
}

TEST(IpcProto, Names) {
  EXPECT_EQ(ipc::control_name(1000), "viplestream-vr-1000");
  EXPECT_EQ(ipc::capture_name(1000), "viplestream-vr-1000-cap");
  sockaddr_un a;
  const socklen_t len = ipc::make_abstract_addr("abc", a);
  EXPECT_EQ(len, (socklen_t) (offsetof(sockaddr_un, sun_path) + 4));
  EXPECT_EQ(a.sun_path[0], '\0');
  EXPECT_EQ(std::memcmp(a.sun_path + 1, "abc", 3), 0);
  EXPECT_EQ(ipc::make_abstract_addr("", a), 0u);
  EXPECT_EQ(ipc::make_abstract_addr(std::string(sizeof(a.sun_path), 'x'), a), 0u);
}

TEST(IpcProto, HelloRoundTrip) {
  const ipc::Hello h = ipc::make_hello(ipc::Role::Runtime, 1234, 488310, "2.0.453");
  ipc::Hello out {};
  uint16_t ver = 0;
  ASSERT_EQ(ipc::decode_hello(&h, sizeof(h), out, &ver), ipc::Decode::Ok);
  EXPECT_EQ(ver, ipc::kVersion);
  EXPECT_EQ(out.role, (uint32_t) ipc::Role::Runtime);
  EXPECT_EQ(out.pid, 1234u);
  EXPECT_EQ(out.steam_appid, 488310u);
  EXPECT_EQ(ipc::field_str(out.build, sizeof(out.build)), "2.0.453");
}

TEST(IpcProto, DecodeRejects) {
  ipc::Hello h = ipc::make_hello(ipc::Role::Layer, 1, 0, "");
  ipc::Hello out {};
  EXPECT_EQ(ipc::decode_hello(&h, 8, out), ipc::Decode::TooShort);
  EXPECT_EQ(ipc::decode_hello(&h, sizeof(h) - 1, out), ipc::Decode::BadSize);

  ipc::Hello bad = h;
  bad.h.magic = 0x12345678;
  EXPECT_EQ(ipc::decode_hello(&bad, sizeof(bad), out), ipc::Decode::BadMagic);

  bad = h;
  bad.h.version = ipc::kVersion + 1;
  uint16_t ver = 0;
  EXPECT_EQ(ipc::decode_hello(&bad, sizeof(bad), out, &ver), ipc::Decode::VersionMismatch);
  EXPECT_EQ(ver, ipc::kVersion + 1);

  // 版本不同時，大小、型別都不再看（未來版本的 Hello 可以更長）
  unsigned char longer[200] {};
  std::memcpy(longer, &bad, sizeof(bad));
  EXPECT_EQ(ipc::decode_hello(longer, sizeof(longer), out, &ver), ipc::Decode::VersionMismatch);

  bad = h;
  bad.h.type = (uint16_t) ipc::MsgType::Session;
  EXPECT_EQ(ipc::decode_hello(&bad, sizeof(bad), out), ipc::Decode::BadType);

  bad = h;
  bad.role = 99;
  EXPECT_EQ(ipc::decode_hello(&bad, sizeof(bad), out), ipc::Decode::BadType);
}

TEST(IpcProto, ReplyByRole) {
  const int fds[ipc::kRegionCount] = {10, 11, 12};
  const ipc::Hello rt = ipc::make_hello(ipc::Role::Runtime, 1, 0, "");
  const ipc::Session s = ControlServer::make_reply(rt, sample_session(), 7, fds, "cap-name");
  EXPECT_EQ(s.status, (uint32_t) ipc::Status::Ok);
  EXPECT_EQ(s.generation, 7u);
  EXPECT_EQ(s.eye_width, 1440u);
  EXPECT_EQ(s.hz_milli, 72000u);
  EXPECT_EQ(s.layer_mode, (uint32_t) ipc::LayerMode::Dual);
  EXPECT_EQ(s.flags & ipc::kSessionLayerCapture, ipc::kSessionLayerCapture);
  EXPECT_EQ(s.region_mask, ipc::kAllRegions);
  EXPECT_EQ(s.region_bytes, ipc::kRegionBytes);
  EXPECT_EQ(ipc::field_str(s.capture_name, sizeof(s.capture_name)), "cap-name");
  ipc::Session back {};
  EXPECT_EQ(ipc::decode_session(&s, sizeof(s), back), ipc::Decode::Ok);

  // layer、工具不拿 region
  const ipc::Hello layer = ipc::make_hello(ipc::Role::Layer, 1, 0, "");
  EXPECT_EQ(ControlServer::make_reply(layer, sample_session(), 7, fds, "x").region_mask, 0u);
  // 少一個 region（memfd 建不出來）就不放進 mask
  const int partial[ipc::kRegionCount] = {10, -1, 12};
  EXPECT_EQ(ControlServer::make_reply(rt, sample_session(), 7, partial, "x").region_mask, 0x5u);
}

// ── memfd ──────────────────────────────────────────────────────────

TEST(IpcRegion, SealedAgainstResize) {
  void *p = nullptr;
  const int fd = make_region_memfd("viple-test-seal", &p);
  ASSERT_GE(fd, 0);
  ASSERT_NE(p, nullptr);
  const int seals = fcntl(fd, F_GET_SEALS);
  ASSERT_GE(seals, 0);
  EXPECT_TRUE(seals & F_SEAL_SHRINK);
  EXPECT_TRUE(seals & F_SEAL_GROW);
  EXPECT_TRUE(seals & F_SEAL_SEAL);
  EXPECT_NE(ftruncate(fd, 0), 0);  // 對方縮不了
  EXPECT_NE(ftruncate(fd, 8192), 0);
  EXPECT_EQ(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE), -1);  // 也加不了新的封印
  munmap(p, ipc::kRegionBytes);
  close(fd);
}

// ── 握手（實際的 abstract socket）──────────────────────────────────────

TEST(IpcHandshake, RuntimeGetsSessionAndSharedRegions) {
  Regions regions;
  ASSERT_GE(regions.fd[0], 0);
  const std::string name = unique_name("hs");
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), sample_session(), 3)) << server.last_error();

  std::string err;
  const int fd = ipc::connect_abstract(name, getuid(), &err);
  ASSERT_GE(fd, 0) << err;
  ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(ipc::Role::Runtime, (uint32_t) getpid(), 488310, "test"));
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_FALSE(r.version_mismatch);
  EXPECT_EQ(r.session.generation, 3u);
  EXPECT_EQ(r.session.eye_width, 1440u);
  EXPECT_EQ(r.session.eye_height, 1440u);
  EXPECT_EQ(r.session.hz_milli, 72000u);
  EXPECT_EQ(r.session.server_pid, (uint32_t) getpid());
  EXPECT_EQ(ipc::field_str(r.session.capture_name, sizeof(r.session.capture_name)), name + "-cap");

  // 收到的是同一塊 memfd：兩邊各寫一個方向
  for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
    ASSERT_GE(r.region_fd[i], 0);
    struct stat a {}, b {};
    ASSERT_EQ(fstat(r.region_fd[i], &a), 0);
    ASSERT_EQ(fstat(regions.fd[i], &b), 0);
    EXPECT_EQ(a.st_ino, b.st_ino);
    EXPECT_EQ((size_t) a.st_size, (size_t) ipc::kRegionBytes);
    EXPECT_NE(fcntl(r.region_fd[i], F_GETFD) & FD_CLOEXEC, 0);
    EXPECT_NE(ftruncate(r.region_fd[i], 0), 0);  // 對方縮不了
  }
  auto *client_track = (viple_xr::TrackShm *) mmap(nullptr, ipc::kRegionBytes, PROT_READ, MAP_SHARED, r.region_fd[ipc::kRegionTracking], 0);
  auto *client_stamp = (viple_xr::StampShm *) mmap(nullptr, ipc::kRegionBytes, PROT_READ | PROT_WRITE, MAP_SHARED, r.region_fd[ipc::kRegionStamp], 0);
  ASSERT_NE(client_track, MAP_FAILED);
  ASSERT_NE(client_stamp, MAP_FAILED);
  ((viple_xr::TrackShm *) regions.ptr[ipc::kRegionTracking])->eye_width = 2304;
  EXPECT_EQ(client_track->eye_width, 2304u);
  client_stamp->tick = 99;
  EXPECT_EQ(((viple_xr::StampShm *) regions.ptr[ipc::kRegionStamp])->tick, 99u);
  munmap(client_track, ipc::kRegionBytes);
  munmap(client_stamp, ipc::kRegionBytes);
  for (int f : r.region_fd) close(f);

  // 連線保持開著；server 收掉時這一端看得到
  server.stop();
  char c;
  EXPECT_EQ(recv(fd, &c, 1, 0), 0);
  close(fd);
  EXPECT_EQ(server.stats().sessions_sent, 1u);
}

TEST(IpcHandshake, LayerGetsParametersOnly) {
  Regions regions;
  const std::string name = unique_name("layer");
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), sample_session(), 1)) << server.last_error();
  const int fd = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd, 0);
  ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(ipc::Role::Layer, 1, 0, ""));
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.session.region_mask, 0u);
  EXPECT_EQ(r.region_fd[0], -1);
  EXPECT_EQ(r.session.layer_mode, (uint32_t) ipc::LayerMode::Dual);
  // 沒有設定就不送第二則
  EXPECT_EQ(r.session.flags & ipc::kSessionLayerProfile, 0u);
  EXPECT_TRUE(r.layer_profile.empty());
  close(fd);
}

// ── §VR-DUALGPU：layer 設定與遊戲過濾 ──────────────────────────────────

TEST(IpcProto, LayerProfileRoundTrip) {
  ipc::LayerProfile m;
  ASSERT_TRUE(ipc::make_layer_profile("A=1\nB=two\n", m));
  std::string text;
  ASSERT_EQ(ipc::decode_layer_profile(&m, sizeof(m), text), ipc::Decode::Ok);
  EXPECT_EQ(text, "A=1\nB=two\n");
  // 太長不截斷、直接拒絕
  EXPECT_FALSE(ipc::make_layer_profile(std::string(ipc::kLayerProfileMax + 1, 'x'), m));
  // len 超過上限＝壞訊息
  ASSERT_TRUE(ipc::make_layer_profile("A=1", m));
  m.len = ipc::kLayerProfileMax + 1;
  EXPECT_EQ(ipc::decode_layer_profile(&m, sizeof(m), text), ipc::Decode::BadSize);

  std::string v;
  const std::string t = "VIPLE_MIRROR_MP=1\nVIPLE_MIRROR_MPLOG=2000:1\nVIPLE_MIRROR_SPLIT=viewport";
  EXPECT_TRUE(ipc::profile_get(t, "VIPLE_MIRROR_MP", &v));
  EXPECT_EQ(v, "1");  // 不會被前綴相同的 MPLOG 誤認
  EXPECT_TRUE(ipc::profile_get(t, "VIPLE_MIRROR_SPLIT", &v));
  EXPECT_EQ(v, "viewport");  // 最後一行沒有換行也找得到
  EXPECT_FALSE(ipc::profile_get(t, "VIPLE_MIRROR", &v));
  EXPECT_FALSE(ipc::profile_get(t, "VIPLE_MIRROR_OUT", &v));
}

TEST(IpcProto, ReplyGatesLayerByAppid) {
  const int fds[ipc::kRegionCount] = {10, 11, 12};
  ipc_session_t s = sample_session();
  s.steam_appid = 488310;
  s.layer_profile = "VIPLE_MIRROR_SPLIT=viewport\n";

  // 這一場的遊戲：照場次的模式、帶設定
  const ipc::Session game = ControlServer::make_reply(ipc::make_hello(ipc::Role::Layer, 1, 488310, ""), s, 1, fds, "x");
  EXPECT_EQ(game.layer_mode, (uint32_t) ipc::LayerMode::Dual);
  EXPECT_EQ(game.flags & ipc::kSessionLayerProfile, ipc::kSessionLayerProfile);
  EXPECT_EQ(game.steam_appid, 488310u);

  // 別的程式（沒有 SteamAppId、或別款遊戲）：直通、不帶設定
  for (uint32_t other : {0u, 494150u}) {
    const ipc::Session o = ControlServer::make_reply(ipc::make_hello(ipc::Role::Layer, 1, other, ""), s, 1, fds, "x");
    EXPECT_EQ(o.layer_mode, (uint32_t) ipc::LayerMode::Off) << other;
    EXPECT_EQ(o.flags & ipc::kSessionLayerProfile, 0u) << other;
  }

  // runtime 不受遊戲過濾影響、也不拿設定
  const ipc::Session rt = ControlServer::make_reply(ipc::make_hello(ipc::Role::Runtime, 1, 0, ""), s, 1, fds, "x");
  EXPECT_EQ(rt.layer_mode, (uint32_t) ipc::LayerMode::Dual);
  EXPECT_EQ(rt.flags & ipc::kSessionLayerProfile, 0u);

  // 場次不限定遊戲（appid 0）：照舊
  s.steam_appid = 0;
  EXPECT_EQ(ControlServer::make_reply(ipc::make_hello(ipc::Role::Layer, 1, 123, ""), s, 1, fds, "x").layer_mode, (uint32_t) ipc::LayerMode::Dual);

  // 這一場不分眼：不帶設定
  s.layer_mode = ipc::LayerMode::Off;
  EXPECT_EQ(ControlServer::make_reply(ipc::make_hello(ipc::Role::Layer, 1, 123, ""), s, 1, fds, "x").flags & ipc::kSessionLayerProfile, 0u);
}

TEST(IpcHandshake, LayerGetsGameProfile) {
  Regions regions;
  const std::string name = unique_name("prof");
  ipc_session_t s = sample_session();
  s.steam_appid = 488310;
  s.layer_profile = vr::dualgpu::layer_profile(488310);
  ASSERT_FALSE(s.layer_profile.empty());
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), s, 2)) << server.last_error();

  const int fd = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd, 0);
  ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(ipc::Role::Layer, 1, 488310, ""));
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.layer_profile, s.layer_profile);
  std::string v;
  EXPECT_TRUE(ipc::profile_get(r.layer_profile, "VIPLE_MIRROR_SPLIT", &v));
  EXPECT_EQ(v, "viewport");
  close(fd);

  // 別的程式：直通、沒有設定
  const int fd2 = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd2, 0);
  ipc::HandshakeResult o = ipc::handshake(fd2, ipc::make_hello(ipc::Role::Layer, 1, 0, ""));
  ASSERT_TRUE(o.ok) << o.error;
  EXPECT_EQ(o.session.layer_mode, (uint32_t) ipc::LayerMode::Off);
  EXPECT_TRUE(o.layer_profile.empty());
  close(fd2);

  // runtime 照樣拿到三個 region，沒有多收一則
  const int fd3 = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd3, 0);
  ipc::HandshakeResult rt = ipc::handshake(fd3, ipc::make_hello(ipc::Role::Runtime, 1, 488310, ""));
  ASSERT_TRUE(rt.ok) << rt.error;
  EXPECT_TRUE(rt.layer_profile.empty());
  for (int f : rt.region_fd) {
    EXPECT_GE(f, 0);
    if (f >= 0) close(f);
  }
  close(fd3);
}

TEST(DualGpuProfiles, Whitelist) {
  using namespace vr::dualgpu;
  EXPECT_EQ(find(0), nullptr);
  EXPECT_EQ(find(1), nullptr);
  EXPECT_TRUE(layer_profile(1).empty());
  for (const profile_t &p : kProfiles) {
    const std::string t = layer_profile(p.steam_appid, p.platforms);
    std::string v;
    // 共同設定一定在
    EXPECT_TRUE(ipc::profile_get(t, "VIPLE_MIRROR_SPLIT", &v)) << p.name;
    EXPECT_EQ(v, "viewport");
    EXPECT_TRUE(ipc::profile_get(t, "VIPLE_MIRROR_PROTO", &v)) << p.name;
    EXPECT_EQ(v, "vxr1x2");
    // 放得進一則訊息
    EXPECT_LE(t.size(), (size_t) ipc::kLayerProfileMax) << p.name;
    // 顯示記憶體三項每款都明確寫（layer 沒設＝開）；開 LAZY 的一定要 BDA_DIFF=ignore
    for (const char *k : {"VIPLE_MIRROR_VRAM_SPECTATOR", "VIPLE_MIRROR_VRAM_LAZY", "VIPLE_MIRROR_VRAM_MINHEAP"}) {
      EXPECT_TRUE(ipc::profile_get(t, k, &v)) << p.name << " " << k;
    }
    ipc::profile_get(t, "VIPLE_MIRROR_VRAM_LAZY", &v);
    if (v != "0") {
      EXPECT_TRUE(ipc::profile_get(t, "VIPLE_MIRROR_BDA_DIFF", &v)) << p.name;
      EXPECT_EQ(v, "ignore") << p.name;
    }
  }
  EXPECT_NE(find(488310), nullptr);
  EXPECT_STREQ(find(488310)->verified, "worn");
  EXPECT_NE(find(494150, platform_e::linux_os), nullptr);
  EXPECT_EQ(find(837380, platform_e::linux_os), nullptr);
  EXPECT_NE(find(837380, platform_e::windows), nullptr);
}

TEST(IpcHandshake, VersionMismatchFailsExplicitly) {
  Regions regions;
  const std::string name = unique_name("ver");
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), sample_session(), 1)) << server.last_error();
  const int fd = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd, 0);
  ipc::Hello h = ipc::make_hello(ipc::Role::Runtime, 1, 0, "");
  h.h.version = ipc::kVersion + 1;  // 別的版本的 runtime
  ipc::HandshakeResult r = ipc::handshake(fd, h);
  EXPECT_FALSE(r.ok);
  EXPECT_TRUE(r.version_mismatch) << r.error;
  for (int f : r.region_fd) EXPECT_EQ(f, -1);  // 不帶 fd
  // server 回完就斷線
  char c;
  EXPECT_EQ(recv(fd, &c, 1, 0), 0);
  close(fd);
  EXPECT_EQ(server.stats().version_mismatch, 1u);
  EXPECT_EQ(server.stats().sessions_sent, 0u);
}

TEST(IpcHandshake, ClientSeesNewerServerAsMismatch) {
  // 模擬「server 比 runtime 新」：手動回一則 version 不同的 Session
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);
  std::thread fake([&] {
    unsigned char buf[256];
    ASSERT_GT(recv(sv[1], buf, sizeof(buf), 0), 0);
    ipc::Session s {};
    s.h = ipc::make_header(ipc::MsgType::Session, sizeof(s), ipc::kVersion + 1);
    ipc::send_msg(sv[1], &s, sizeof(s), nullptr, 0);
  });
  ipc::HandshakeResult r = ipc::handshake(sv[0], ipc::make_hello(ipc::Role::Runtime, 1, 0, ""));
  fake.join();
  EXPECT_FALSE(r.ok);
  EXPECT_TRUE(r.version_mismatch);
  EXPECT_EQ(r.peer_version, ipc::kVersion + 1);
  close(sv[0]);
  close(sv[1]);
}

TEST(IpcHandshake, FdCountMustMatchMask) {
  int sv[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);
  Regions regions;
  std::thread fake([&] {
    unsigned char buf[256];
    ASSERT_GT(recv(sv[1], buf, sizeof(buf), 0), 0);
    ipc::Session s {};
    s.h = ipc::make_header(ipc::MsgType::Session, sizeof(s));
    s.region_mask = ipc::kAllRegions;  // 說三個、只給一個
    ipc::send_msg(sv[1], &s, sizeof(s), regions.fd, 1);
  });
  ipc::HandshakeResult r = ipc::handshake(sv[0], ipc::make_hello(ipc::Role::Runtime, 1, 0, ""));
  fake.join();
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(r.version_mismatch);
  close(sv[0]);
  close(sv[1]);
}

TEST(IpcHandshake, PeerUidChecked) {
  Regions regions;
  const std::string name = unique_name("uid");
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), sample_session(), 1)) << server.last_error();
  // client 端：對方不是預期的 uid 就不收（別的帳號先佔了名稱時）
  std::string err;
  EXPECT_LT(ipc::connect_abstract(name, getuid() + 1, &err), 0);
  EXPECT_NE(err.find("peer uid"), std::string::npos) << err;
  // server 端：只收 Options.uid
  ControlServer strict;
  ControlServer::Options o = options_for(unique_name("uid2"), regions);
  o.uid = getuid() + 1;
  ASSERT_TRUE(strict.start(o, sample_session(), 1));
  const int fd = ipc::connect_abstract(o.name, getuid());
  ASSERT_GE(fd, 0);
  char c;
  EXPECT_EQ(recv(fd, &c, 1, 0), 0);  // 被 server 關掉
  close(fd);
  for (int i = 0; i < 50 && strict.stats().rejected_uid == 0; i++) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(strict.stats().rejected_uid, 1u);
}

TEST(IpcHandshake, SilentPeerIsDropped) {
  Regions regions;
  const std::string name = unique_name("silent");
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), sample_session(), 1));
  const int fd = ipc::connect_abstract(name, getuid());
  ASSERT_GE(fd, 0);
  pollfd p {fd, POLLIN, 0};
  ASSERT_EQ(poll(&p, 1, 3000), 1);  // hello_timeout_ms=300 之後被斷
  char c;
  EXPECT_EQ(recv(fd, &c, 1, 0), 0);
  close(fd);
}

TEST(IpcHandshake, SecondServerCannotTakeTheName) {
  Regions regions;
  const std::string name = unique_name("dup");
  ControlServer a, b;
  ASSERT_TRUE(a.start(options_for(name, regions), sample_session(), 1));
  EXPECT_FALSE(b.start(options_for(name, regions), sample_session(), 1));
  EXPECT_NE(b.last_error().find("bind"), std::string::npos);
  a.stop();
  EXPECT_TRUE(b.start(options_for(name, regions), sample_session(), 2));  // 前一個收掉之後名稱馬上可用
}

// runtime 端的全域連線（真的名稱 viplestream-vr-<uid>）。同一個帳號有 server 正在場次中時跳過。
TEST(IpcHandshake, RuntimeClientRealName) {
  Regions regions;
  ControlServer server;
  ControlServer::Options o = options_for(ipc::control_name(getuid()), regions);
  if (!server.start(o, sample_session(), 5)) {
    GTEST_SKIP() << "a VipleStream server of this user holds @" << o.name;
  }
  ASSERT_EQ(viple_xr::ipc_connect("test", true), viple_xr::IpcResult::Connected);
  EXPECT_TRUE(viple_xr::ipc_connected());
  EXPECT_EQ(viple_xr::ipc_session().generation, 5u);
  auto *track = (const viple_xr::TrackShm *) viple_xr::ipc_region_ptr(ipc::kRegionTracking);
  ASSERT_NE(track, nullptr);
  ((viple_xr::TrackShm *) regions.ptr[ipc::kRegionTracking])->hz = 144;
  EXPECT_EQ(track->hz, 144u);
  // server 收掉 → runtime 看得到、會重連
  server.stop();
  viple_xr::ipc_drop_if_closed();
  EXPECT_FALSE(viple_xr::ipc_connected());
  EXPECT_EQ(viple_xr::ipc_region_ptr(ipc::kRegionTracking), nullptr);
  EXPECT_EQ(viple_xr::ipc_connect("test", true), viple_xr::IpcResult::Unavailable);
}

// ── 擷取 socket 的 abstract 名稱＋轉接 ─────────────────────────────────

namespace {
  viple_xr::InitMsg init_msg() {
    viple_xr::InitMsg m {};
    m.magic = viple_xr::kProtoMagic;
    m.epoch = 1;
    m.width = 64;
    m.height = 32;
    m.eye_width = 32;
    m.vk_format = 44;
    m.pid = (uint32_t) getpid();
    return m;
  }

  // InitMsg＋3 個 fd → 等 Ring；Frame → 等 Frame、release → 對方收到 Ack
  void exercise_capture(CaptureServer &server, int fd) {
    Regions slots;  // 拿 memfd 當成擷取環的 fd
    const viple_xr::InitMsg m = init_msg();
    ASSERT_TRUE(ipc::send_msg(fd, &m, sizeof(m), slots.fd, 3));
    CaptureServer::Event ev;
    ASSERT_TRUE(server.wait_event(ev, 2000ms));
    ASSERT_EQ(ev.kind, CaptureServer::Kind::Ring);
    for (int i = 0; i < 3; i++) {
      struct stat a {}, b {};
      ASSERT_EQ(fstat(ev.fds[i], &a), 0);
      ASSERT_EQ(fstat(slots.fd[i], &b), 0);
      EXPECT_EQ(a.st_ino, b.st_ino);  // 同一塊記憶體原樣送到
    }
    close_ring_fds(ev);
    viple_xr::FrameMsg f {};
    f.tick = 1;
    f.epoch = 1;
    f.slot = 2;
    ASSERT_EQ(send(fd, &f, sizeof(f), MSG_NOSIGNAL), (ssize_t) sizeof(f));
    ASSERT_TRUE(server.wait_event(ev, 2000ms));
    ASSERT_EQ(ev.kind, CaptureServer::Kind::Frame);
    ASSERT_TRUE(server.release(ev.conn, ev.ring_id, ev.frame.epoch, ev.frame.slot));
    viple_xr::AckMsg ack {};
    pollfd p {fd, POLLIN, 0};
    ASSERT_EQ(poll(&p, 1, 2000), 1);
    ASSERT_EQ(recv(fd, &ack, sizeof(ack), 0), (ssize_t) sizeof(ack));
    EXPECT_EQ(ack.slot, 2u);
  }

  std::string temp_sock_path(const char *tag) {
    return (std::filesystem::temp_directory_path() / (std::string("viple-ipc-test-") + tag + "-" + std::to_string(getpid())) / "capture.sock").string();
  }
}  // namespace

TEST(IpcCapture, AbstractNameServesVxr1) {
  CaptureServer server;
  CaptureServer::Options o;
  o.socket_path = temp_sock_path("abs");
  o.abstract_name = unique_name("cap");
  ASSERT_TRUE(server.start(o)) << server.last_error();
  EXPECT_EQ(server.abstract_name(), o.abstract_name);
  const int fd = ipc::connect_abstract(o.abstract_name, getuid());
  ASSERT_GE(fd, 0);
  exercise_capture(server, fd);
  close(fd);
  server.stop();
}

TEST(IpcCapture, AbstractNameTakenStillListensOnPath) {
  const std::string name = unique_name("captaken");
  CaptureServer first, second;
  CaptureServer::Options o1;
  o1.socket_path = temp_sock_path("t1");
  o1.abstract_name = name;
  ASSERT_TRUE(first.start(o1));
  CaptureServer::Options o2;
  o2.socket_path = temp_sock_path("t2");
  o2.abstract_name = name;
  ASSERT_TRUE(second.start(o2));  // 路徑照常聽
  EXPECT_TRUE(second.abstract_name().empty());
  second.stop();
  first.stop();
}

TEST(IpcCapture, RelayForwardsLayerConnection) {
  CaptureServer server;
  CaptureServer::Options o;
  o.socket_path = temp_sock_path("relaysrv");
  o.abstract_name = unique_name("relaycap");
  ASSERT_TRUE(server.start(o)) << server.last_error();

  // 轉接聽在另一個路徑（模擬容器裡私有的 $XDG_RUNTIME_DIR/viple-vr/capture.sock）
  const std::string relay_path = temp_sock_path("relay");
  std::filesystem::create_directories(std::filesystem::path(relay_path).parent_path());
  ::unlink(relay_path.c_str());
  static viple_xr::CaptureRelay relay;  // 轉接執行緒到行程結束都在
  ASSERT_TRUE(relay.start(relay_path, o.abstract_name));

  const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un a {};
  a.sun_family = AF_UNIX;
  std::snprintf(a.sun_path, sizeof(a.sun_path), "%s", relay_path.c_str());
  ASSERT_EQ(connect(fd, (sockaddr *) &a, sizeof(a)), 0);
  exercise_capture(server, fd);
  close(fd);
  server.stop();
}

TEST(IpcCapture, RelayLeavesLiveServerPathAlone) {
  CaptureServer server;
  CaptureServer::Options o;
  o.socket_path = temp_sock_path("live");
  ASSERT_TRUE(server.start(o));
  viple_xr::CaptureRelay relay;
  EXPECT_FALSE(relay.start(o.socket_path, "unused"));  // 路徑上有活的 server：不接手
  server.stop();
}

// §VR-LINUX-GAME：編排器靠 runtime 的 Hello 數判斷遊戲接上了沒；別款遊戲、layer 不算
TEST(IpcHandshake, CountsRuntimeHellosOfThisGameOnly) {
  Regions regions;
  const std::string name = unique_name("rt-count");
  ipc_session_t s = sample_session();
  s.steam_appid = 488310;
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), s, 3)) << server.last_error();

  auto hello = [&](ipc::Role role, uint32_t pid, uint32_t appid) {
    const int fd = ipc::connect_abstract(name, getuid());
    ASSERT_GE(fd, 0);
    ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(role, pid, appid, ""));
    ASSERT_TRUE(r.ok) << r.error;
    for (int f : r.region_fd) {
      if (f >= 0) close(f);
    }
    close(fd);
  };
  auto wait_sent = [&](uint64_t n) {
    for (int i = 0; i < 100 && server.stats().sessions_sent < n; i++) std::this_thread::sleep_for(10ms);
  };

  hello(ipc::Role::Layer, 11, 488310);  // layer 不算
  hello(ipc::Role::Runtime, 12, 999);  // 別款遊戲的 runtime 不算
  wait_sent(2);
  EXPECT_EQ(server.stats().runtime_hellos, 0u);
  hello(ipc::Role::Runtime, 13, 488310);
  wait_sent(3);
  EXPECT_EQ(server.stats().runtime_hellos, 1u);
  EXPECT_EQ(server.stats().last_runtime_pid, 13u);
  hello(ipc::Role::Runtime, 14, 0);  // 不在 Steam 裡（開發用）：appid 0 也算
  wait_sent(4);
  EXPECT_EQ(server.stats().runtime_hellos, 2u);
  EXPECT_EQ(server.stats().last_runtime_pid, 14u);
  // Proton 的 steam.exe 等輔助程式的 runtime（kHelloHelperProcess）不算「遊戲接上了」（12-07 端到端 F5）
  {
    const int fd = ipc::connect_abstract(name, getuid());
    ASSERT_GE(fd, 0);
    ipc::Hello h = ipc::make_hello(ipc::Role::Runtime, 15, 488310, "");
    h.flags |= ipc::kHelloHelperProcess;
    ipc::HandshakeResult r = ipc::handshake(fd, h);
    ASSERT_TRUE(r.ok) << r.error;
    for (int f : r.region_fd) {
      if (f >= 0) close(f);
    }
    close(fd);
  }
  wait_sent(5);
  EXPECT_EQ(server.stats().runtime_hellos, 2u);
  EXPECT_EQ(server.stats().last_runtime_pid, 14u);
  server.stop();
}

TEST(IpcProto, WineHelperNames) {
  EXPECT_TRUE(ipc::is_wine_helper_comm("explorer.exe"));
  EXPECT_TRUE(ipc::is_wine_helper_comm("steam.exe"));
  EXPECT_TRUE(ipc::is_wine_helper_comm("XALIA.EXE"));
  EXPECT_FALSE(ipc::is_wine_helper_comm("pong_waves_vr.e"));  // 遊戲本體（comm 截成 15 字元）
  EXPECT_FALSE(ipc::is_wine_helper_comm(""));
  EXPECT_FALSE(ipc::is_wine_helper_comm(nullptr));
  EXPECT_FALSE(ipc::self_comm().empty());
}

// ── §VR-DUALGPU B5：layer 中途停分眼的回報 ──────────────────────────────

TEST(IpcProto, LayerReportRoundTrip) {
  EXPECT_EQ(sizeof(ipc::LayerReport), 128u);
  const ipc::LayerReport m = ipc::make_layer_report(ipc::LayerState::DualDegraded, ipc::DegradeReason::AddressDiffers, 42, "vkGetBufferDeviceAddress");
  ipc::LayerReport out {};
  ASSERT_EQ(ipc::decode_layer_report(&m, sizeof m, out), ipc::Decode::Ok);
  EXPECT_EQ(out.state, (uint32_t) ipc::LayerState::DualDegraded);
  EXPECT_EQ(out.reason, (uint32_t) ipc::DegradeReason::AddressDiffers);
  EXPECT_EQ(out.pid, 42u);
  EXPECT_EQ(ipc::field_str(out.detail, sizeof out.detail), "vkGetBufferDeviceAddress");
  EXPECT_EQ(ipc::decode_layer_report(&m, sizeof m - 1, out), ipc::Decode::BadSize);
  // 很長的說明截在欄位裡，不越界
  const std::string longer(300, 'x');
  const ipc::LayerReport l = ipc::make_layer_report(ipc::LayerState::DualDegraded, ipc::DegradeReason::Unsupported, 1, longer.c_str());
  EXPECT_EQ(ipc::field_str(l.detail, sizeof l.detail).size(), sizeof l.detail - 1);
  EXPECT_STREQ(ipc::degrade_reason_name((uint32_t) ipc::DegradeReason::DevInjected), "development fault injection");
  EXPECT_STREQ(ipc::degrade_reason_name(999), "unknown");
}

TEST(IpcHandshake, LayerReportsDegradedOnlyForThisGame) {
  Regions regions;
  const std::string name = unique_name("degraded");
  ipc_session_t s = sample_session();
  s.steam_appid = 488310;
  s.layer_profile = vr::dualgpu::layer_profile(488310);
  ControlServer server;
  ASSERT_TRUE(server.start(options_for(name, regions), s, 4)) << server.last_error();

  auto wait_for = [&](auto pred) {
    for (int i = 0; i < 200 && !pred(); i++) std::this_thread::sleep_for(10ms);
  };
  auto greet = [&](ipc::Role role, uint32_t appid) {
    const int fd = ipc::connect_abstract(name, getuid());
    EXPECT_GE(fd, 0);
    ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(role, 7, appid, ""));
    EXPECT_TRUE(r.ok) << r.error;
    for (int f : r.region_fd) {
      if (f >= 0) close(f);
    }
    return fd;
  };
  const ipc::LayerReport m = ipc::make_layer_report(ipc::LayerState::DualDegraded, ipc::DegradeReason::Unsupported, 77, "vkMapMemory2");

  // 別款遊戲的 layer、runtime：不算
  const int other = greet(ipc::Role::Layer, 999);
  ASSERT_TRUE(ipc::send_msg(other, &m, sizeof m, nullptr, 0));
  const int rt = greet(ipc::Role::Runtime, 488310);
  ASSERT_TRUE(ipc::send_msg(rt, &m, sizeof m, nullptr, 0));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(server.stats().layer_degraded, 0u);

  // 這一場遊戲的 layer：算，連線照樣開著
  const int fd = greet(ipc::Role::Layer, 488310);
  ASSERT_TRUE(ipc::send_msg(fd, &m, sizeof m, nullptr, 0));
  wait_for([&] {
    return server.stats().layer_degraded >= 1;
  });
  const auto st = server.stats();
  EXPECT_EQ(st.layer_degraded, 1u);
  EXPECT_EQ(st.last_degraded.pid, 77u);
  EXPECT_EQ(st.last_degraded.reason, (uint32_t) ipc::DegradeReason::Unsupported);
  EXPECT_EQ(st.last_degraded.detail, "vkMapMemory2");
  // 長度不對的回報只記 log，不斷線、不算數
  ipc::LayerReport bad = m;
  bad.h.size = 8;
  ASSERT_TRUE(ipc::send_msg(fd, &bad, sizeof bad, nullptr, 0));
  ASSERT_TRUE(ipc::send_msg(fd, &m, sizeof m, nullptr, 0));
  wait_for([&] {
    return server.stats().layer_degraded >= 2;
  });
  EXPECT_EQ(server.stats().layer_degraded, 2u);
  close(fd);
  close(other);
  close(rt);
  server.stop();
}

// ── §DUAL-BFAIL／§DUAL-VERIFY：server → layer 的命令、核對結果 ─────────────

TEST(IpcProto, LayerCommandRoundTrip) {
  const ipc::LayerCommand m = ipc::make_layer_command(ipc::LayerCmd::StopSplit, ipc::DegradeReason::VerifyMismatch, 9, "right eye differs");
  ipc::LayerCommand out {};
  ASSERT_EQ(ipc::decode_layer_command(&m, sizeof m, out), ipc::Decode::Ok);
  EXPECT_EQ(out.cmd, (uint32_t) ipc::LayerCmd::StopSplit);
  EXPECT_EQ(out.reason, (uint32_t) ipc::DegradeReason::VerifyMismatch);
  EXPECT_EQ(out.seq, 9u);
  EXPECT_EQ(ipc::field_str(out.detail, sizeof out.detail), "right eye differs");
  EXPECT_EQ(ipc::decode_layer_command(&m, sizeof m - 1, out), ipc::Decode::BadSize);
  EXPECT_EQ(ipc::decode_layer_command(&m, 3, out), ipc::Decode::TooShort);
  const ipc::LayerCommand l = ipc::make_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, 1, std::string(300, 'x').c_str());
  EXPECT_EQ(ipc::field_str(l.detail, sizeof l.detail).size(), sizeof l.detail - 1);
}

TEST(IpcProto, VerifyResultRoundTrip) {
  const ipc::LayerReport m = ipc::make_verify_result(42, ipc::VerifyOutcome::SecondWrong, 300, 1200, 70000, "periodic");
  ipc::LayerReport out {};
  ASSERT_EQ(ipc::decode_layer_report(&m, sizeof m, out), ipc::Decode::Ok);
  EXPECT_EQ(out.state, (uint32_t) ipc::LayerState::VerifyResult);
  uint32_t o = 0, w = 0, b = 0, f = 0;
  ipc::verify_result_fields(out, &o, &w, &b, &f);
  EXPECT_EQ(o, (uint32_t) ipc::VerifyOutcome::SecondWrong);
  EXPECT_EQ(w, 255u);  // 超出欄位的夾到上限
  EXPECT_EQ(b, 1000u);
  EXPECT_EQ(f, 65535u);
  EXPECT_STREQ(ipc::verify_outcome_name(o), "second GPU wrong");
}

namespace {
  // 一場有遊戲 appid、有 layer 設定的場次，與接上它的 client
  struct CommandFixture {
    Regions regions;
    std::string name = unique_name("cmd");
    ControlServer server;

    CommandFixture() {
      ipc_session_t s = sample_session();
      s.steam_appid = 488310;
      s.layer_profile = "VIPLE_MIRROR_SPLIT=viewport\n";
      EXPECT_TRUE(server.start(options_for(name, regions), s, 6)) << server.last_error();
    }

    int greet(ipc::Role role, uint32_t appid) {
      const int fd = ipc::connect_abstract(name, getuid());
      EXPECT_GE(fd, 0);
      ipc::HandshakeResult r = ipc::handshake(fd, ipc::make_hello(role, 7, appid, ""));
      EXPECT_TRUE(r.ok) << r.error;
      for (int f : r.region_fd) {
        if (f >= 0) close(f);
      }
      return fd;
    }

    // 等一則命令；ms 內沒有回 false
    static bool next(int fd, ipc::LayerCommand &out, int ms) {
      pollfd p {fd, POLLIN, 0};
      if (poll(&p, 1, ms) != 1) return false;
      unsigned char buf[512];
      const ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
      return n > 0 && ipc::decode_layer_command(buf, (size_t) n, out) == ipc::Decode::Ok;
    }

    void wait_handshakes(uint64_t n) {
      for (int i = 0; i < 200 && server.stats().sessions_sent < n; i++) std::this_thread::sleep_for(10ms);
    }
  };
}  // namespace

TEST(IpcHandshake, CommandsReachOnlyThisGamesLayer) {
  CommandFixture f;
  const int game = f.greet(ipc::Role::Layer, 488310), other = f.greet(ipc::Role::Layer, 999), rt = f.greet(ipc::Role::Runtime, 488310), tool = f.greet(ipc::Role::Tool, 488310);
  f.wait_handshakes(4);
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t a = f.server.send_layer_command(ipc::LayerCmd::StopSplit, ipc::DegradeReason::DevInjected, "dev fault");
  const uint32_t b = f.server.send_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, {});
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 50ms);  // 只排進佇列
  EXPECT_EQ(a, 1u);
  EXPECT_EQ(b, 2u);
  ipc::LayerCommand m {};
  ASSERT_TRUE(CommandFixture::next(game, m, 1000));
  EXPECT_EQ(m.cmd, (uint32_t) ipc::LayerCmd::StopSplit);
  EXPECT_EQ(m.reason, (uint32_t) ipc::DegradeReason::DevInjected);
  EXPECT_EQ(m.seq, a);
  EXPECT_EQ(ipc::field_str(m.detail, sizeof m.detail), "dev fault");
  ASSERT_TRUE(CommandFixture::next(game, m, 1000));  // 照排的順序
  EXPECT_EQ(m.cmd, (uint32_t) ipc::LayerCmd::VerifyNow);
  EXPECT_EQ(m.seq, b);
  EXPECT_FALSE(CommandFixture::next(other, m, 50));
  EXPECT_FALSE(CommandFixture::next(rt, m, 50));
  EXPECT_FALSE(CommandFixture::next(tool, m, 50));
  EXPECT_EQ(f.server.stats().commands_sent, 2u);
  EXPECT_EQ(f.server.stats().commands_dropped, 0u);
  for (int fd : {game, other, rt, tool}) close(fd);
}

TEST(IpcHandshake, CommandsNeverBlockTheServer) {
  CommandFixture f;
  // 沒有 layer 連著：丟掉
  EXPECT_NE(f.server.send_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, {}), 0u);
  for (int i = 0; i < 100 && f.server.stats().commands_dropped == 0; i++) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(f.server.stats().commands_dropped, 1u);
  // 舊版 layer：握手之後從不讀。送到緩衝滿為止，server 照樣回別人的 Hello、照樣收得到它的回報
  const int old_layer = f.greet(ipc::Role::Layer, 488310);
  f.wait_handshakes(1);
  for (int i = 0; i < 3000; i++) {
    f.server.send_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, "spam");
    if (i % 16 == 0) std::this_thread::sleep_for(1ms);
  }
  const int late = f.greet(ipc::Role::Layer, 488310);
  const ipc::LayerReport rep = ipc::make_layer_report(ipc::LayerState::DualDegraded, ipc::DegradeReason::SecondGpuFailed, 7, "x");
  ASSERT_TRUE(ipc::send_msg(old_layer, &rep, sizeof rep, nullptr, 0));
  for (int i = 0; i < 200 && f.server.stats().layer_degraded == 0; i++) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(f.server.stats().layer_degraded, 1u);
  EXPECT_EQ(f.server.stats().last_degraded.reason, (uint32_t) ipc::DegradeReason::SecondGpuFailed);
  // 對方在送的途中斷線也沒事
  close(old_layer);
  EXPECT_NE(f.server.send_layer_command(ipc::LayerCmd::StopSplit, ipc::DegradeReason::DevInjected, {}), 0u);
  ipc::LayerCommand m {};
  bool got_stop = false;
  for (int i = 0; i < 200 && !got_stop && CommandFixture::next(late, m, 1000); i++) got_stop = m.cmd == (uint32_t) ipc::LayerCmd::StopSplit;
  EXPECT_TRUE(got_stop);
  close(late);
  f.server.stop();
  EXPECT_EQ(f.server.send_layer_command(ipc::LayerCmd::VerifyNow, ipc::DegradeReason::Unknown, {}), 0u);  // 收掉之後排不進去
}

TEST(IpcHandshake, VerifyResultsAreCounted) {
  CommandFixture f;
  const int game = f.greet(ipc::Role::Layer, 488310), other = f.greet(ipc::Role::Layer, 999);
  const ipc::LayerReport m = ipc::make_verify_result(55, ipc::VerifyOutcome::FirstStale, 31, 47, 240, "requested");
  ASSERT_TRUE(ipc::send_msg(other, &m, sizeof m, nullptr, 0));  // 別的程式：不算
  ASSERT_TRUE(ipc::send_msg(game, &m, sizeof m - 8, nullptr, 0));  // 半則：不算、連線照舊
  ASSERT_TRUE(ipc::send_msg(game, &m, sizeof m, nullptr, 0));
  for (int i = 0; i < 200 && f.server.stats().layer_verify == 0; i++) std::this_thread::sleep_for(10ms);
  const auto st = f.server.stats();
  EXPECT_EQ(st.layer_verify, 1u);
  EXPECT_EQ(st.last_verify.pid, 55u);
  EXPECT_EQ(st.last_verify.outcome, (uint32_t) ipc::VerifyOutcome::FirstStale);
  EXPECT_EQ(st.last_verify.worst_block, 31u);
  EXPECT_EQ(st.last_verify.bad_permille, 47u);
  EXPECT_EQ(st.last_verify.frames, 240u);
  EXPECT_EQ(st.last_verify.detail, "requested");
  EXPECT_EQ(st.layer_degraded, 0u);  // 核對結果不是停分眼
  close(game);
  close(other);
}

TEST(IpcHandshake, DeclinedBecauseTheSecondGpuFailedCountsAsDegraded) {
  CommandFixture f;
  const int game = f.greet(ipc::Role::Layer, 488310);
  // 連不上擷取端的 DualDeclined 不算（不是第二張卡的錯），第二張卡出錯的算
  const ipc::LayerReport net = ipc::make_layer_report(ipc::LayerState::DualDeclined, ipc::DegradeReason::CaptureUnreachable, 7, "");
  const ipc::LayerReport gpu = ipc::make_layer_report(ipc::LayerState::DualDeclined, ipc::DegradeReason::SecondGpuNoMemory, 7, "vkAllocateMemory");
  ASSERT_TRUE(ipc::send_msg(game, &net, sizeof net, nullptr, 0));
  ASSERT_TRUE(ipc::send_msg(game, &gpu, sizeof gpu, nullptr, 0));
  for (int i = 0; i < 200 && f.server.stats().layer_degraded == 0; i++) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(f.server.stats().layer_degraded, 1u);
  EXPECT_EQ(f.server.stats().last_degraded.reason, (uint32_t) ipc::DegradeReason::SecondGpuNoMemory);
  // 開發用注入在第一個擷取幀之前就發生的（例：balloc:0）：一樣算，原因照樣是 DevInjected
  const ipc::LayerReport dev = ipc::make_layer_report(ipc::LayerState::DualDeclined, ipc::DegradeReason::DevInjected, 7, "injected");
  ASSERT_TRUE(ipc::send_msg(game, &dev, sizeof dev, nullptr, 0));
  for (int i = 0; i < 200 && f.server.stats().layer_degraded < 2; i++) std::this_thread::sleep_for(10ms);
  EXPECT_EQ(f.server.stats().layer_degraded, 2u);
  EXPECT_EQ(f.server.stats().last_degraded.reason, (uint32_t) ipc::DegradeReason::DevInjected);
  close(game);
}

TEST(IpcCaptureClock, EyeFrameAge) {
  reset_capture_frames();
  EXPECT_EQ(capture_frame_age_ms(0), -1);
  EXPECT_EQ(capture_frame_age_ms(1), -1);
  EXPECT_EQ(capture_frame_age_ms(2), -1);
  note_capture_frame(1);
  const int64_t a = capture_frame_age_ms(1);
  EXPECT_GE(a, 0);
  EXPECT_LT(a, 1000);
  EXPECT_EQ(capture_frame_age_ms(0), -1);
  EXPECT_EQ(capture_streamed_ms(1), 0);
  std::this_thread::sleep_for(30ms);
  note_capture_frame(1);
  EXPECT_GE(capture_streamed_ms(1), 25);
  EXPECT_EQ(capture_streamed_ms(0), -1);
  note_capture_frame(5);  // 越界：忽略
  reset_capture_frames();
  EXPECT_EQ(capture_frame_age_ms(1), -1);
}

TEST(IpcProto, EyeStateLayout) {
  // 新欄位只能接在舊版結尾（proj_eye 之後），既有偏移不可動
  EXPECT_EQ(offsetof(VipleEyeState, proj_eye), 312u);
  EXPECT_EQ(offsetof(VipleEyeState, proj_rect_seq), 328u);
  EXPECT_EQ(sizeof(VipleEyeState::ProjView), 24u);
  EXPECT_EQ(sizeof(VipleEyeState), 328u + 8u + 2u * 24u);
  EXPECT_EQ(kVipleEyeFlagProjRect, 16u);
}
