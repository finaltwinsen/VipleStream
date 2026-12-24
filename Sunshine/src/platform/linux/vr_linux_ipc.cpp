/**
 * @file src/platform/linux/vr_linux_ipc.cpp
 * @brief §VR-IPC 的 server 端：abstract 控制 socket（SO_PEERCRED 核對 uid）＋三個共享 memfd。
 */
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include "src/platform/linux/vr_linux_ipc.h"

#include "src/platform/linux/vr_linux_log.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef F_SEAL_SEAL
  #define F_SEAL_SEAL 0x0001
  #define F_SEAL_SHRINK 0x0002
  #define F_SEAL_GROW 0x0004
#endif
#ifndef F_SEAL_FUTURE_WRITE
  #define F_SEAL_FUTURE_WRITE 0x0020
#endif
#ifndef F_ADD_SEALS
  #define F_ADD_SEALS 1033
#endif
#ifndef MFD_ALLOW_SEALING
  #define MFD_ALLOW_SEALING 0x0002U
#endif

namespace platf::linux_vr {
  namespace ipc = viple_vr_ipc;

  namespace {
    const char *server_build() {
#ifdef PROJECT_VERSION
      return PROJECT_VERSION;
#else
      return "";
#endif
    }

    const char *role_name(uint32_t role) {
      switch (role) {
        case (uint32_t) ipc::Role::Runtime:
          return "runtime";
        case (uint32_t) ipc::Role::Layer:
          return "layer";
        case (uint32_t) ipc::Role::Tool:
          return "tool";
        default:
          return "?";
      }
    }

    const char *mode_name(uint32_t mode) {
      switch (mode) {
        case (uint32_t) ipc::LayerMode::Off:
          return "off";
        case (uint32_t) ipc::LayerMode::Present:
          return "present";
        case (uint32_t) ipc::LayerMode::Dual:
          return "dual";
        default:
          return "?";
      }
    }
  }  // namespace

  int make_region_memfd(const char *name, void **ptr, bool read_only) {
    const int fd = ::memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
      return -1;
    }
    if (::ftruncate(fd, ipc::kRegionBytes) != 0) {
      ::close(fd);
      return -1;
    }
    void *p = ::mmap(nullptr, ipc::kRegionBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
      ::close(fd);
      return -1;
    }
    // 對方（遊戲行程）不能改大小：縮小會讓 server 讀到 SIGBUS。封不住（核心太舊）也照用，只記一行。
    // §REVIEW-1215 R010：tracking 區（server 寫、runtime 讀）依協定要封 F_SEAL_FUTURE_WRITE，讓對方只能唯讀對映；
    // F_SEAL_SEAL 一旦加上就不能再補封印，所以必須同一次呼叫一起加；舊核心不認這個旗標時退回只封大小。
    int seals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    if (read_only) {
      seals |= F_SEAL_FUTURE_WRITE;
    }
    if (::fcntl(fd, F_ADD_SEALS, seals) != 0) {
      const int seal_errno = errno;
      if (read_only && ::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] could not add F_SEAL_FUTURE_WRITE to " << name << ": " << std::strerror(seal_errno);
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] could not seal " << name << ": " << std::strerror(seal_errno);
      }
    }
    *ptr = p;
    return fd;
  }

  // ── 三個共享區（整個行程一份）────────────────────────────────────────
  namespace {
    std::mutex g_region_mu;
    int g_region_fd[ipc::kRegionCount] = {-1, -1, -1};
    void *g_region_ptr[ipc::kRegionCount] = {nullptr, nullptr, nullptr};

    // 持有 g_region_mu
    void ensure_region_locked(uint32_t region) {
      if (region >= ipc::kRegionCount || g_region_fd[region] >= 0) {
        return;
      }
      static const char *const kNames[ipc::kRegionCount] = {"viple-vr-tracking", "viple-vr-stamp", "viple-vr-haptic"};
      void *p = nullptr;
      // §REVIEW-1215 R010：只有 tracking（region 0）是 server 寫、runtime 讀，加 F_SEAL_FUTURE_WRITE 防遊戲行程寫入。
      const int fd = make_region_memfd(kNames[region], &p, region == ipc::kRegionTracking);
      if (fd < 0) {
        BOOST_LOG(error) << "[VIPLE-VR-IPC] memfd " << kNames[region] << " failed: " << std::strerror(errno);
        return;
      }
      g_region_fd[region] = fd;
      // 這個指標交出去之後就不再改（不 munmap），讀寫端不必上鎖
      __atomic_store_n(&g_region_ptr[region], p, __ATOMIC_RELEASE);
    }
  }  // namespace

  void *ipc_region(uint32_t region) {
    if (region >= ipc::kRegionCount) {
      return nullptr;
    }
    if (void *p = __atomic_load_n(&g_region_ptr[region], __ATOMIC_ACQUIRE)) {
      return p;
    }
    std::lock_guard lk(g_region_mu);
    ensure_region_locked(region);
    return g_region_ptr[region];
  }

  int ipc_region_fd(uint32_t region) {
    if (region >= ipc::kRegionCount) {
      return -1;
    }
    std::lock_guard lk(g_region_mu);
    ensure_region_locked(region);
    return g_region_fd[region];
  }

  std::string ipc_capture_name() {
    return ipc::capture_name(::getuid());
  }

  // ── ControlServer ─────────────────────────────────────────────────

  ipc::Session ControlServer::make_reply(const ipc::Hello &hello, const ipc_session_t &session, uint32_t generation, const int region_fd[ipc::kRegionCount],
    const std::string &capture_name) {
    ipc::Session s {};
    s.h = ipc::make_header(ipc::MsgType::Session, sizeof(ipc::Session));
    s.status = (uint32_t) ipc::Status::Ok;
    s.generation = generation;
    s.eye_width = session.eye_width;
    s.eye_height = session.eye_height;
    s.hz_milli = session.hz_milli;
    s.layer_mode = (uint32_t) session.layer_mode;
    s.flags = (session.layer_capture ? ipc::kSessionLayerCapture : 0u) | (session.wait_capture ? ipc::kSessionWaitCapture : 0u);
    s.region_bytes = ipc::kRegionBytes;
    s.server_pid = (uint32_t) ::getpid();
    s.steam_appid = session.steam_appid;
    if (hello.role == (uint32_t) ipc::Role::Layer || hello.role == (uint32_t) ipc::Role::Tool) {
      if (session.steam_appid != 0 && hello.steam_appid != session.steam_appid) {
        // 不是這一場的遊戲（使用者別的 Vulkan 程式、Steam 自己）：直通
        s.layer_mode = (uint32_t) ipc::LayerMode::Off;
      } else if (session.layer_mode != ipc::LayerMode::Off && !session.layer_profile.empty() &&
                 session.layer_profile.size() <= ipc::kLayerProfileMax) {
        s.flags |= ipc::kSessionLayerProfile;
      }
    }
    ipc::copy_str(s.build, sizeof(s.build), server_build());
    ipc::copy_str(s.capture_name, sizeof(s.capture_name), capture_name.c_str());
    // runtime 才拿 region；layer／工具只要參數
    if (hello.role == (uint32_t) ipc::Role::Runtime) {
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        if (region_fd[i] >= 0) {
          s.region_mask |= 1u << i;
        }
      }
    }
    return s;
  }

  struct ControlServer::Impl {
    struct Client {
      int fd = -1;
      bool greeted = false;
      std::chrono::steady_clock::time_point deadline;
      pid_t pid = 0;
      uint32_t role = 0;  ///< Hello.role（握手之後才有）
      bool this_game = false;  ///< Hello 的 SteamAppId 對得上這一場（或任一邊是 0）
      bool dual_layer = false;  ///< 這一場遊戲的 layer、而且拿到的模式不是 Off：命令只送給它
    };

    Options opt;
    ipc_session_t session;
    uint32_t generation = 0;
    int listen_fd = -1;
    int wake[2] = {-1, -1};  ///< stop() 與排了命令時叫醒 poll
    std::atomic<bool> quit {false};
    std::vector<Client> clients;
    std::thread thread;
    mutable std::mutex mu;
    Stats st;
    std::string err;
    // §DUAL-BFAIL／§DUAL-VERIFY：要送給 layer 的命令。誰都可以排（持有 mu），只有控制連線的執行緒送
    std::deque<ipc::LayerCommand> outbox;
    uint32_t command_seq = 0;

    static constexpr size_t kMaxClients = 16;

    void close_client(size_t i) {
      ::close(clients[i].fd);
      clients.erase(clients.begin() + (std::ptrdiff_t) i);
    }

    void on_accept() {
      const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
      if (fd < 0) {
        return;
      }
      pid_t pid = 0;
      const uid_t uid = ipc::peer_uid(fd, &pid);
      if (uid != opt.uid) {
        {
          std::lock_guard lk(mu);
          ++st.rejected_uid;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] rejected a connection from uid=" << (long) (int) uid << " pid=" << pid << " (expected uid=" << opt.uid << ")";
        ::close(fd);
        return;
      }
      if (clients.size() >= kMaxClients) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] too many connections; dropping pid=" << pid;
        ::close(fd);
        return;
      }
      {
        std::lock_guard lk(mu);
        ++st.accepted;
      }
      Client c;
      c.fd = fd;
      c.pid = pid;
      c.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt.hello_timeout_ms);
      clients.push_back(c);
    }

    // §VR-DUALGPU B5：layer 中途停分眼。只算這一場遊戲的 layer（別的程式不會拿到 dual，正常不會送）
    void on_layer_report(const Client &c, const unsigned char *buf, size_t n) {
      ipc::LayerReport r {};
      const ipc::Decode d = ipc::decode_layer_report(buf, n, r);
      if (d != ipc::Decode::Ok) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] bad layer report from pid=" << c.pid << ": " << ipc::decode_name(d) << " size=" << n;
        return;
      }
      const std::string detail = ipc::field_str(r.detail, sizeof(r.detail));
      if (c.role != (uint32_t) ipc::Role::Layer || !c.this_game) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.pid << " layer report state=" << r.state << " ignored (not this session's game layer)";
        return;
      }
      if (r.state == (uint32_t) ipc::LayerState::SplitStats) {
        // §VR-COMPAT：分眼統計（約 5 秒一則）。編排器的健康檢查判斷一卡一眼是不是真的有分眼
        layer_split_t ls;
        ipc::split_stats_fields(r, &ls.split_permille, &ls.one_gpu_permille, &ls.draws_per_frame);
        ls.detail = detail;
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] layer pid=" << c.pid << " split stats: split=" << ls.split_permille / 10.0 << "% one-GPU="
                        << ls.one_gpu_permille / 10.0 << "% draws/frame=" << ls.draws_per_frame << " (" << detail << ")";
        std::lock_guard lk(mu);
        ++st.layer_split;
        st.last_split = std::move(ls);
        return;
      }
      if (r.state == (uint32_t) ipc::LayerState::VerifyResult) {
        layer_verify_t lv;
        lv.pid = r.pid != 0 ? r.pid : (uint32_t) c.pid;
        ipc::verify_result_fields(r, &lv.outcome, &lv.worst_block, &lv.bad_permille, &lv.frames);
        lv.detail = detail;
        BOOST_LOG(info) << "[VIPLE-DUAL-VERIFY] layer pid=" << lv.pid << " result=" << ipc::verify_outcome_name(lv.outcome) << " worst_block=" << lv.worst_block
                        << " bad_blocks=" << lv.bad_permille / 10.0 << "% frames=" << lv.frames << (detail.empty() ? "" : " (" + detail + ")");
        std::lock_guard lk(mu);
        ++st.layer_verify;
        st.last_verify = std::move(lv);
        return;
      }
      // §DUAL-ABANDON（2026-12-16）：layer 宣告過能分眼、之後發現沒有任何裝置會用第二張卡（原生 Vulkan 的遊戲），擷取已經交回
      // runtime（並排、單卡）。和中途停止分眼同一個結果：記 failed.dual、場次照走、通知頭盔，不重開遊戲
      const bool abandoned = r.state == (uint32_t) ipc::LayerState::DualDeclined &&
                             (r.reason == (uint32_t) ipc::DegradeReason::Unsupported ||
                              // §DUAL-BFAIL：第一個擷取幀之前第二張卡就壞了；注入的也算，不然頭盔收不到通知
                              r.reason == (uint32_t) ipc::DegradeReason::DevInjected || ipc::degrade_reason_second_gpu(r.reason));
      if (r.state != (uint32_t) ipc::LayerState::DualDegraded && !abandoned) {
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.pid << " layer report state=" << r.state << " (" << detail << ")";
        return;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] layer pid=" << r.pid << (abandoned ? " cannot split the eyes for this game: " : " stopped splitting the eyes mid-session: ") << ipc::degrade_reason_name(r.reason)
                         << " (" << detail << ") - the first GPU now renders both eyes";
      std::lock_guard lk(mu);
      ++st.layer_degraded;
      st.last_degraded.pid = r.pid != 0 ? r.pid : (uint32_t) c.pid;
      st.last_degraded.reason = r.reason;
      st.last_degraded.detail = detail;
    }

    // 回 false＝這條連線該收掉
    bool on_readable(Client &c) {
      alignas(8) unsigned char buf[512];
      int fds[8];
      int nfds = 0;
      const ssize_t n = ipc::recv_msg(c.fd, buf, sizeof(buf), fds, 8, &nfds, -1);
      for (int i = 0; i < nfds; i++) {
        ::close(fds[i]);  // 對方目前沒有理由送 fd 過來
      }
      if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          return true;
        }
        if (c.greeted) {
          BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.pid << " disconnected";
        }
        return false;
      }
      if (c.greeted) {
        uint16_t type = 0;
        if ((size_t) n >= sizeof(ipc::Header)) {
          std::memcpy(&type, buf + offsetof(ipc::Header, type), sizeof(type));
        }
        if (type == (uint16_t) ipc::MsgType::LayerReport) {
          on_layer_report(c, buf, (size_t) n);
          return true;
        }
        BOOST_LOG(info) << "[VIPLE-VR-IPC] pid=" << c.pid << " sent message type=" << type << " (not handled in this version)";
        return true;
      }
      ipc::Hello hello {};
      uint16_t peer_version = 0;
      const ipc::Decode d = ipc::decode_hello(buf, (size_t) n, hello, &peer_version);
      if (d == ipc::Decode::VersionMismatch) {
        {
          std::lock_guard lk(mu);
          ++st.version_mismatch;
        }
        BOOST_LOG(error) << "[VIPLE-VR-IPC] version mismatch pid=" << c.pid << " peer=" << peer_version << " server=" << ipc::kVersion
                         << " -- the game process loaded a runtime/layer from a different VipleStream build";
        ipc::Session s {};
        s.h = ipc::make_header(ipc::MsgType::Session, sizeof(ipc::Session));
        s.status = (uint32_t) ipc::Status::VersionMismatch;
        s.server_pid = (uint32_t) ::getpid();
        ipc::copy_str(s.build, sizeof(s.build), server_build());
        ipc::send_msg(c.fd, &s, sizeof(s), nullptr, 0);
        return false;
      }
      if (d != ipc::Decode::Ok) {
        {
          std::lock_guard lk(mu);
          ++st.bad_hello;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] bad hello from pid=" << c.pid << ": " << ipc::decode_name(d) << " size=" << n;
        return false;
      }
      ipc::Session s;
      std::string profile;
      {
        std::lock_guard lk(mu);
        s = make_reply(hello, session, generation, opt.region_fd, opt.capture_name);
        if (s.flags & ipc::kSessionLayerProfile) {
          profile = session.layer_profile;
        }
      }
      int out[ipc::kRegionCount];
      int nout = 0;
      for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
        if (s.region_mask & (1u << i)) {
          out[nout++] = opt.region_fd[i];
        }
      }
      if (!ipc::send_msg(c.fd, &s, sizeof(s), out, nout)) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] send session to pid=" << c.pid << " failed: " << std::strerror(errno);
        return false;
      }
      if (s.flags & ipc::kSessionLayerProfile) {
        ipc::LayerProfile lp;
        if (!ipc::make_layer_profile(profile, lp) || !ipc::send_msg(c.fd, &lp, sizeof(lp), nullptr, 0)) {
          BOOST_LOG(warning) << "[VIPLE-VR-IPC] send layer profile to pid=" << c.pid << " failed: " << std::strerror(errno);
          return false;
        }
      }
      c.greeted = true;
      c.role = hello.role;
      c.this_game = session.steam_appid == 0 || hello.steam_appid == 0 || hello.steam_appid == session.steam_appid;
      c.dual_layer = hello.role == (uint32_t) ipc::Role::Layer && c.this_game && s.layer_mode != (uint32_t) ipc::LayerMode::Off;
      {
        std::lock_guard lk(mu);
        ++st.sessions_sent;
        // §VR-LINUX-GAME：別款遊戲的 runtime（場次期間使用者自己從 Steam 開的）不算這一場接上
        // Wine／Proton 的輔助程式（Proton 的 steam.exe 會開一次 OpenXR instance）也不算：遊戲本體還沒起來（12-07 端到端 F5）
        if (hello.role == (uint32_t) ipc::Role::Runtime && (hello.flags & ipc::kHelloHelperProcess) == 0 &&
            (session.steam_appid == 0 || hello.steam_appid == 0 || hello.steam_appid == session.steam_appid)) {
          ++st.runtime_hellos;
          st.last_runtime_pid = hello.pid != 0 ? hello.pid : (uint32_t) c.pid;
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-IPC] " << role_name(hello.role) << " pid=" << hello.pid << " (peer pid=" << c.pid << ") appid=" << hello.steam_appid
                      << " build=" << ipc::field_str(hello.build, sizeof(hello.build)) << " -> gen=" << s.generation << " eye=" << s.eye_width << "x" << s.eye_height
                      << " hz=" << s.hz_milli / 1000.0 << " layer=" << mode_name(s.layer_mode) << " layer_capture=" << ((s.flags & ipc::kSessionLayerCapture) ? 1 : 0)
                      << " profile=" << profile.size() << "B"
                      << ((session.steam_appid != 0 && hello.steam_appid != session.steam_appid && hello.role != (uint32_t) ipc::Role::Runtime) ? " (not this session's game)" : "")
                      << " regions=0x" << std::hex << s.region_mask << std::dec;
      return true;
    }

    // 連線在 accept 時就設成非阻塞，送不出去立刻回來
    void flush_commands() {
      std::deque<ipc::LayerCommand> out;
      {
        std::lock_guard lk(mu);
        out.swap(outbox);
      }
      for (const ipc::LayerCommand &m : out) {
        uint64_t sent = 0;
        for (Client &c : clients) {
          if (!c.dual_layer) {
            continue;
          }
          if (ipc::send_msg(c.fd, &m, sizeof(m), nullptr, 0)) {
            ++sent;
          } else {
            // 對方沒在讀（舊版 layer）或剛好斷線：這一則對它就算了，連線的收尾照舊由讀的那邊做
            BOOST_LOG(warning) << "[VIPLE-VR-IPC] layer command seq=" << m.seq << " to pid=" << c.pid << " failed: " << std::strerror(errno);
          }
        }
        {
          std::lock_guard lk(mu);
          st.commands_sent += sent;
          st.commands_dropped += sent == 0 ? 1 : 0;
        }
        BOOST_LOG(info) << "[VIPLE-VR-IPC] layer command seq=" << m.seq << " cmd=" << m.cmd << " reason=" << ipc::degrade_reason_name(m.reason) << " ("
                        << ipc::field_str(m.detail, sizeof(m.detail)) << ") -> " << sent << " layer(s)" << (sent == 0 ? ": no layer of this game is connected, dropped" : "");
      }
    }

    void thread_main() {
      std::vector<pollfd> pfds;
      while (true) {
        pfds.clear();
        pfds.push_back({wake[0], POLLIN, 0});
        pfds.push_back({listen_fd, POLLIN, 0});
        for (const Client &c : clients) {
          pfds.push_back({c.fd, POLLIN, 0});
        }
        const int r = ::poll(pfds.data(), (nfds_t) pfds.size(), 200);
        if (r < 0 && errno != EINTR) {
          return;
        }
        if (pfds[0].revents & POLLIN) {
          char drain[64];
          (void) !::read(wake[0], drain, sizeof(drain));
        }
        if (quit.load() || (pfds[0].revents & (POLLERR | POLLNVAL))) {
          return;  // stop()
        }
        // 先處理既有連線（從後往前，刪掉不影響前面的索引）
        const auto now = std::chrono::steady_clock::now();
        for (size_t k = clients.size(); k-- > 0;) {
          const short re = pfds[2 + k].revents;
          bool keep = true;
          if (re & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            keep = (re & POLLNVAL) == 0 && on_readable(clients[k]);
          }
          if (keep && !clients[k].greeted && now > clients[k].deadline) {
            BOOST_LOG(warning) << "[VIPLE-VR-IPC] pid=" << clients[k].pid << " sent no hello within " << opt.hello_timeout_ms << " ms";
            keep = false;
          }
          if (!keep) {
            close_client(k);
          }
        }
        if (pfds[1].revents & POLLIN) {
          on_accept();
        }
        flush_commands();
      }
    }
  };

  ControlServer::ControlServer():
      impl_(new Impl) {
  }

  ControlServer::~ControlServer() {
    stop();
    delete impl_;
  }

  bool ControlServer::start(const Options &options, const ipc_session_t &session, uint32_t generation) {
    if (impl_->thread.joinable()) {
      return true;
    }
    impl_->opt = options;
    impl_->session = session;
    impl_->generation = generation;
    sockaddr_un addr;
    const socklen_t len = ipc::make_abstract_addr(options.name, addr);
    if (len == 0) {
      impl_->err = "name too long";
      return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
      impl_->err = std::string("socket: ") + std::strerror(errno);
      return false;
    }
    if (::bind(fd, (const sockaddr *) &addr, len) != 0) {
      impl_->err = std::string("bind @") + options.name + ": " + std::strerror(errno);
      ::close(fd);
      return false;
    }
    if (::listen(fd, 8) != 0) {
      impl_->err = std::string("listen: ") + std::strerror(errno);
      ::close(fd);
      return false;
    }
    if (::pipe2(impl_->wake, O_CLOEXEC | O_NONBLOCK) != 0) {
      impl_->err = std::string("pipe: ") + std::strerror(errno);
      ::close(fd);
      return false;
    }
    impl_->listen_fd = fd;
    impl_->quit = false;
    impl_->thread = std::thread([this] {
      impl_->thread_main();
    });
    return true;
  }

  void ControlServer::stop() {
    if (!impl_ || !impl_->thread.joinable()) {
      return;
    }
    impl_->quit = true;
    const char b = 1;
    (void) !::write(impl_->wake[1], &b, 1);
    impl_->thread.join();
    for (auto &c : impl_->clients) {
      ::close(c.fd);
    }
    impl_->clients.clear();
    ::close(impl_->listen_fd);
    ::close(impl_->wake[0]);
    ::close(impl_->wake[1]);
    impl_->listen_fd = impl_->wake[0] = impl_->wake[1] = -1;
  }

  bool ControlServer::running() const {
    return impl_->thread.joinable();
  }

  ControlServer::Stats ControlServer::stats() const {
    std::lock_guard lk(impl_->mu);
    return impl_->st;
  }

  uint32_t ControlServer::send_layer_command(ipc::LayerCmd cmd, ipc::DegradeReason reason, const std::string &detail) {
    if (!running()) {
      return 0;
    }
    uint32_t seq;
    {
      std::lock_guard lk(impl_->mu);
      if (impl_->outbox.size() >= kMaxQueuedCommands) {
        BOOST_LOG(warning) << "[VIPLE-VR-IPC] layer command queue is full, dropping cmd=" << (uint32_t) cmd;
        ++impl_->st.commands_dropped;
        return 0;
      }
      if (++impl_->command_seq == 0) {
        ++impl_->command_seq;
      }
      seq = impl_->command_seq;
      impl_->outbox.push_back(ipc::make_layer_command(cmd, reason, seq, detail.c_str()));
    }
    // 叫醒控制連線的執行緒。pipe 滿了（同時排了很多）也沒關係：它本來就醒著，而且每 200 ms 會自己看一次
    const char b = 2;
    (void) !::write(impl_->wake[1], &b, 1);
    return seq;
  }

  std::string ControlServer::last_error() const {
    std::lock_guard lk(impl_->mu);
    return impl_->err;
  }

  // ── 全域 arm／disarm ──────────────────────────────────────────────

  namespace {
    std::mutex g_arm_mu;
    ControlServer *g_server = nullptr;
    uint32_t g_generation = 0;

    // §VR-CAP-RETRY：場次世代號。只有 arm／disarm 會動它；開擷取失敗的重試在
    // ipc_wait_session_change() 等它變，收場時立刻醒來，不必等完退避。
    std::mutex g_session_mu;
    std::condition_variable g_session_cv;
    uint64_t g_session_epoch = 1;

    void bump_session_epoch() {
      std::lock_guard lk(g_session_mu);
      if (++g_session_epoch == 0) {
        ++g_session_epoch;
      }
      g_session_cv.notify_all();
    }
  }  // namespace

  uint64_t ipc_session_epoch() {
    std::lock_guard lk(g_session_mu);
    return g_session_epoch;
  }

  bool ipc_wait_session_change(uint64_t epoch, std::chrono::milliseconds timeout) {
    std::unique_lock lk(g_session_mu);
    return g_session_cv.wait_for(lk, timeout, [&] {
      return g_session_epoch != epoch;
    });
  }

  void ipc_arm(const ipc_session_t &session) {
    bump_session_epoch();
    std::lock_guard lk(g_arm_mu);
    if (g_server) {
      g_server->stop();
      delete g_server;
      g_server = nullptr;
    }
    ControlServer::Options opt;
    opt.uid = ::getuid();
    opt.name = ipc::control_name(opt.uid);
    opt.capture_name = ipc_capture_name();
    for (uint32_t i = 0; i < ipc::kRegionCount; i++) {
      opt.region_fd[i] = ipc_region_fd(i);
    }
    if (++g_generation == 0) {
      ++g_generation;
    }
    auto *server = new ControlServer();
    if (!server->start(opt, session, g_generation)) {
      // 同一個帳號的另一個 server（常駐的或測試用的）正在場次中：遊戲會連到它。這一場的遊戲若由這個 server 開、
      // 又在容器裡，就拿不到參數與擷取（runtime 退回路徑式，容器裡看不到）。
      BOOST_LOG(warning) << "[VIPLE-VR-IPC] control socket not available: " << server->last_error()
                         << " -- games in the Steam container cannot reach this server (another VipleStream server of this user is in a VR session?)";
      delete server;
      return;
    }
    g_server = server;
    BOOST_LOG(info) << "[VIPLE-VR-IPC] armed @" << opt.name << " gen=" << g_generation << " eye=" << session.eye_width << "x" << session.eye_height
                    << " hz=" << session.hz_milli / 1000.0 << " layer=" << mode_name((uint32_t) session.layer_mode) << " layer_capture=" << (session.layer_capture ? 1 : 0) << " wait_capture=" << (session.wait_capture ? 1 : 0)
                    << " appid=" << session.steam_appid << " layer_profile=" << session.layer_profile.size() << "B"
                    << " capture=@" << opt.capture_name << " regions=" << (opt.region_fd[0] >= 0) << (opt.region_fd[1] >= 0) << (opt.region_fd[2] >= 0);
  }

  void ipc_disarm() {
    bump_session_epoch();
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      return;
    }
    const auto st = g_server->stats();
    g_server->stop();
    delete g_server;
    g_server = nullptr;
    BOOST_LOG(info) << "[VIPLE-VR-IPC] disarmed sessions_sent=" << st.sessions_sent << " rejected_uid=" << st.rejected_uid << " version_mismatch=" << st.version_mismatch
                    << " bad_hello=" << st.bad_hello << " runtime_hellos=" << st.runtime_hellos << " layer_degraded=" << st.layer_degraded
                    << " layer_verify=" << st.layer_verify << " layer_commands=" << st.commands_sent;
  }

  bool ipc_armed() {
    std::lock_guard lk(g_arm_mu);
    return g_server != nullptr && g_server->running();
  }

  uint64_t ipc_runtime_hellos(uint32_t *last_pid) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last_pid) {
        *last_pid = 0;
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last_pid) {
      *last_pid = st.last_runtime_pid;
    }
    return st.runtime_hellos;
  }

  uint64_t ipc_layer_split(layer_split_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_split;
    }
    return st.layer_split;
  }

  uint64_t ipc_layer_verify(layer_verify_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_verify;
    }
    return st.layer_verify;
  }

  uint32_t ipc_send_layer_command(ipc::LayerCmd cmd, ipc::DegradeReason reason, const std::string &detail) {
    std::lock_guard lk(g_arm_mu);
    return g_server ? g_server->send_layer_command(cmd, reason, detail) : 0;
  }

  uint64_t ipc_layer_degraded(layer_degraded_t *last) {
    std::lock_guard lk(g_arm_mu);
    if (!g_server) {
      if (last) {
        *last = {};
      }
      return 0;
    }
    const auto st = g_server->stats();
    if (last) {
      *last = st.last_degraded;
    }
    return st.layer_degraded;
  }

  // ── §VR-DUALGPU B5：每一眼最近一次收到擷取幀的時刻 ───────────────────────
  namespace {
    std::atomic<int64_t> g_eye_frame_ns[2] = {0, 0};
    std::atomic<int64_t> g_eye_first_ns[2] = {0, 0};  ///< reset 之後第一幀的時刻
    std::mutex g_eye_uuid_mtx;
    uint8_t g_eye_uuid[2][16] {};

    bool non_zero_uuid(const uint8_t u[16]) {
      for (int i = 0; i < 16; ++i) {
        if (u[i] != 0) {
          return true;
        }
      }
      return false;
    }

    int64_t steady_ns() {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
  }  // namespace

  void note_capture_frame(int eye) {
    if (eye == 0 || eye == 1) {
      const int64_t now = steady_ns();
      int64_t zero = 0;
      g_eye_first_ns[eye].compare_exchange_strong(zero, now, std::memory_order_relaxed);
      g_eye_frame_ns[eye].store(now, std::memory_order_relaxed);
    }
  }

  int64_t capture_streamed_ms(int eye) {
    if (eye != 0 && eye != 1) {
      return -1;
    }
    const int64_t first = g_eye_first_ns[eye].load(std::memory_order_relaxed);
    const int64_t last = g_eye_frame_ns[eye].load(std::memory_order_relaxed);
    return first == 0 || last == 0 ? -1 : (last - first) / 1000000;
  }

  int64_t capture_frame_age_ms(int eye) {
    if (eye != 0 && eye != 1) {
      return -1;
    }
    const int64_t t = g_eye_frame_ns[eye].load(std::memory_order_relaxed);
    return t == 0 ? -1 : (steady_ns() - t) / 1000000;
  }

  void reset_capture_frames() {
    g_eye_frame_ns[0].store(0);
    g_eye_frame_ns[1].store(0);
    g_eye_first_ns[0].store(0);
    g_eye_first_ns[1].store(0);
    std::lock_guard lk(g_eye_uuid_mtx);
    std::memset(g_eye_uuid, 0, sizeof(g_eye_uuid));
  }

  void note_capture_eye_uuid(int eye, const uint8_t uuid[16]) {
    if ((eye != 0 && eye != 1) || uuid == nullptr) {
      return;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    std::memcpy(g_eye_uuid[eye], uuid, 16);
  }

  bool capture_first_gpu_uuid(uint8_t out[16]) {
    if (out == nullptr) {
      return false;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    if (!non_zero_uuid(g_eye_uuid[0])) {
      return false;
    }
    std::memcpy(out, g_eye_uuid[0], 16);
    return true;
  }

  bool capture_second_gpu_uuid(uint8_t out[16]) {
    if (out == nullptr) {
      return false;
    }
    std::lock_guard lk(g_eye_uuid_mtx);
    if (!non_zero_uuid(g_eye_uuid[1])) {
      return false;
    }
    if (non_zero_uuid(g_eye_uuid[0]) && std::memcmp(g_eye_uuid[0], g_eye_uuid[1], 16) == 0) {
      return false;
    }
    std::memcpy(out, g_eye_uuid[1], 16);
    return true;
  }

  // ── §VR-COMPAT：任何模式的擷取幀 ─────────────────────────────────────────
  namespace {
    std::atomic<int64_t> g_any_first_ns {0};
    std::atomic<int64_t> g_any_last_ns {0};
    std::atomic<int64_t> g_pushed_first_ns {0};
    std::atomic<int64_t> g_pushed_last_ns {0};
    std::atomic<uint64_t> g_pushed_frames {0};
  }  // namespace

  void note_capture_any() {
    const int64_t now = steady_ns();
    int64_t zero = 0;
    g_any_first_ns.compare_exchange_strong(zero, now, std::memory_order_relaxed);
    g_any_last_ns.store(now, std::memory_order_relaxed);
  }

  int64_t capture_any_streamed_ms() {
    const int64_t first = g_any_first_ns.load(std::memory_order_relaxed);
    const int64_t last = g_any_last_ns.load(std::memory_order_relaxed);
    return first == 0 || last == 0 ? -1 : (last - first) / 1000000;
  }

  int64_t capture_any_frame_age_ms() {
    const int64_t t = g_any_last_ns.load(std::memory_order_relaxed);
    return t == 0 ? -1 : (steady_ns() - t) / 1000000;
  }

  void note_capture_pushed() {
    const int64_t now = steady_ns();
    int64_t zero = 0;
    g_pushed_first_ns.compare_exchange_strong(zero, now, std::memory_order_relaxed);
    g_pushed_frames.fetch_add(1, std::memory_order_relaxed);
    g_pushed_last_ns.store(now, std::memory_order_relaxed);
  }

  capture_pushed_stats_t capture_pushed_stats() {
    capture_pushed_stats_t s;
    const int64_t first = g_pushed_first_ns.load(std::memory_order_relaxed);
    const int64_t last = g_pushed_last_ns.load(std::memory_order_relaxed);
    s.frames = g_pushed_frames.load(std::memory_order_relaxed);
    s.span_ms = (first == 0 || last < first) ? -1 : (last - first) / 1000000;
    return s;
  }

  void reset_capture_any() {
    g_any_first_ns.store(0);
    g_any_last_ns.store(0);
    g_pushed_first_ns.store(0);
    g_pushed_last_ns.store(0);
    g_pushed_frames.store(0);
  }

}  // namespace platf::linux_vr
