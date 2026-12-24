/**
 * @file src/platform/linux/drm_broker.cpp
 * @brief §DRM-BROKER：需要 CAP_SYS_ADMIN 的 DRM 操作用的小行程（用途與規則見 drm_broker.h）。
 */
#include "drm_broker.h"

#ifdef SUNSHINE_BUILD_DRM

  // standard includes
  #include <atomic>
  #include <cerrno>
  #include <chrono>
  #include <cstring>
  #include <string>

  // platform includes
  #include <drm_fourcc.h>
  #include <fcntl.h>
  #include <sys/ioctl.h>
  #include <unistd.h>
  #include <xf86drm.h>

  #ifdef __linux__
    #include <csignal>
    #include <fstream>
    #include <linux/capability.h>
    #include <mutex>
    #include <sys/prctl.h>
    #include <sys/resource.h>
    #include <sys/syscall.h>
    #include <sys/wait.h>
    #include <thread>
  #endif

  // local includes
  #include "src/config.h"
  #include "src/logging.h"

using namespace std::literals;

namespace platf::drm_broker {
  namespace {
    /// 同 libdrm 的 drmIoctl()
    int drm_ioctl(int fd, unsigned long request, void *arg) {
      int rc;
      do {
        rc = ::ioctl(fd, request, arg);
      } while (rc == -1 && (errno == EINTR || errno == EAGAIN));
      return rc;
    }

    /**
     * @brief 讀一個 framebuffer，要的話匯出各平面，最後把核心給的 GEM handle 關掉。
     *
     * 小行程與「直接在主行程做」共用，所以同樣只能用系統呼叫（見 drm_broker_proto.h）。
     * GETFB2 不能用時（舊核心、驅動沒有把 GEM 物件放在 framebuffer 裡）才退回 GETFB，那個不帶格式，當成 XRGB8888。
     *
     * @return 0 或 errno
     */
    int query_fb(int fd, std::uint32_t fb_id, bool export_fds, fb_info_t &info, int (&fds)[k_max_planes]) {
      info = {};
      std::fill_n(fds, k_max_planes, -1);
      std::uint32_t handles[k_max_planes] {};

      drm_mode_fb_cmd2 fb2 {};
      fb2.fb_id = fb_id;
      if (drm_ioctl(fd, DRM_IOCTL_MODE_GETFB2, &fb2) == 0) {
        info.width = fb2.width;
        info.height = fb2.height;
        info.pixel_format = fb2.pixel_format;
        info.modifier = (fb2.flags & DRM_MODE_FB_MODIFIERS) ? fb2.modifier[0] : DRM_FORMAT_MOD_INVALID;
        for (int i = 0; i < k_max_planes; ++i) {
          handles[i] = fb2.handles[i];
          info.pitches[i] = fb2.pitches[i];
          info.offsets[i] = fb2.offsets[i];
        }
      } else {
        drm_mode_fb_cmd fb {};
        fb.fb_id = fb_id;
        if (drm_ioctl(fd, DRM_IOCTL_MODE_GETFB, &fb) != 0) {
          return errno != 0 ? errno : EIO;
        }
        info.width = fb.width;
        info.height = fb.height;
        info.pixel_format = DRM_FORMAT_XRGB8888;
        info.modifier = DRM_FORMAT_MOD_INVALID;
        handles[0] = fb.handle;
        info.pitches[0] = fb.pitch;
      }

      for (int i = 0; i < k_max_planes; ++i) {
        if (handles[i] == 0) {
          continue;
        }
        info.handle_mask |= 1u << i;
        if (!export_fds) {
          continue;
        }
        drm_prime_handle prime {};
        prime.handle = handles[i];
        prime.flags = O_CLOEXEC;
        prime.fd = -1;
        if (drm_ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0) {
          fds[i] = prime.fd;
          info.fd_mask |= 1u << i;
        } else if (info.export_err == 0) {
          info.export_err = errno;
        }
      }

      for (int i = 0; i < k_max_planes; ++i) {
        // 同一個物件給幾個平面用時核心回同一個 handle，只關一次
        if (handles[i] == 0 || std::find(handles, handles + i, handles[i]) != handles + i) {
          continue;
        }
        drm_gem_close gem {};
        gem.handle = handles[i];
        drm_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem);
      }
      return 0;
    }

  #ifdef __linux__
    // ---- 小行程這一半：fork 之後執行，到 _exit() 為止只用系統呼叫 ----

    constexpr std::uint32_t k_admin_mask = CAP_TO_MASK(CAP_SYS_ADMIN);
    constexpr std::uint32_t k_nice_mask = CAP_TO_MASK(CAP_SYS_NICE);
    static_assert(CAP_SYS_ADMIN < 32 && CAP_SYS_NICE < 32);

    std::uint32_t permitted_caps() {
      __user_cap_header_struct header {_LINUX_CAPABILITY_VERSION_3, 0};
      __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] {};
      return ::syscall(SYS_capget, &header, data) == 0 ? data[0].permitted : 0;
    }

    /// inheritable 一律清空，ambient 也就跟著空了
    bool set_caps(std::uint32_t permitted, std::uint32_t effective) {
      __user_cap_header_struct header {_LINUX_CAPABILITY_VERSION_3, 0};
      __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] {};
      data[0].permitted = permitted;
      data[0].effective = effective;
      return ::syscall(SYS_capset, &header, data) == 0;
    }

    /// 處理一個請求的期間才把權限拉進 effective
    class admin_scope_t {
    public:
      explicit admin_scope_t(std::uint32_t admin):
          admin_ {admin} {
        set_caps(admin_, admin_);
      }

      ~admin_scope_t() {
        set_caps(admin_, 0);
      }

      admin_scope_t(const admin_scope_t &) = delete;
      admin_scope_t &operator=(const admin_scope_t &) = delete;

    private:
      std::uint32_t admin_;
    };

    struct broker_ops_t {
      std::uint32_t admin = 0;

      bool accept(int fd) const {
        return proto::is_drm_fd(fd);
      }

      int open_card(std::uint32_t n) const {
        const auto path = proto::card_path(n);
        int fd;
        int err;
        {
          const admin_scope_t scope {admin};
          fd = ::open(path.data(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
          err = errno;
        }
        if (fd < 0) {
          return -err;
        }
        if (!proto::is_drm_fd(fd)) {
          ::close(fd);
          return -ENODEV;
        }
        return fd;
      }

      int get_fb(int fd, std::uint32_t id, bool export_fds, fb_info_t &info, int (&fds)[k_max_planes]) const {
        const admin_scope_t scope {admin};
        return query_fb(fd, id, export_fds, info, fds);
      }
    };

    void close_from(unsigned int first) {
    #ifdef SYS_close_range
      if (::syscall(SYS_close_range, first, ~0u, 0u) == 0) {
        return;
      }
    #endif
      rlimit limit {};
      unsigned int end = 65536;
      if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur < end) {
        end = static_cast<unsigned int>(limit.rlim_cur);
      }
      for (unsigned int fd = first; fd < end; ++fd) {
        ::close(static_cast<int>(fd));
      }
    }

    /// 訊號在 fork 之前就全部擋住：終端機的 Ctrl+C、systemd 停止服務時對整個 cgroup 送的 SIGTERM 都由主行程決定收尾順序，
    /// 小行程看到 socket 關閉才結束。
    [[noreturn]] void broker_main(int sock, pid_t parent) {
      ::prctl(PR_SET_NAME, "viple-drm", 0, 0, 0);
      ::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

      // 啟動時從外面繼承來的 fd（stdout 的管線、systemd 給的 socket 等）一個都不留，否則讀那條管線的程式等不到結束
      const int parked = ::fcntl(sock, F_DUPFD_CLOEXEC, 10);
      if (parked < 0) {
        ::_exit(2);
      }
      const int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
      for (int fd = 0; fd < 3; ++fd) {
        if (null_fd < 0 || ::dup2(null_fd, fd) < 0) {
          ::close(fd);
        }
      }
      constexpr int k_sock = 3;
      if (::dup2(parked, k_sock) != k_sock) {
        ::_exit(2);
      }
      close_from(k_sock + 1);

      // 優先權比照擷取執行緒（adjust_thread_priority 的 critical），主機滿載時才不會是它在等 CPU。沒有 CAP_SYS_NICE 就算了
      const std::uint32_t permitted = permitted_caps();
      set_caps(permitted & (k_admin_mask | k_nice_mask), permitted & k_nice_mask);
      ::setpriority(PRIO_PROCESS, 0, -15);
      const std::uint32_t admin = permitted & k_admin_mask;
      if (!set_caps(admin, 0)) {
        ::_exit(3);
      }

      // 主行程不管怎麼結束都跟著走。設定之前主行程就已經不在的話，訊號不會來
      ::prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
      if (::getppid() != parent) {
        ::_exit(0);
      }

      const bool clean = proto::serve(k_sock, broker_ops_t {admin});
      ::_exit(clean ? 0 : 4);
    }

    // ---- 主行程這一半 ----

    // 逾時就再也不能用 KMS（要重新啟動 server），所以寧可等久一點：小行程真的死掉時 socket 會馬上關閉，不靠逾時發現；
    // 會等到的只有核心卡住（顯示卡重設、從省電醒來），以前的執行緒做法是無限等。
    constexpr auto k_open_timeout = 10s;
    constexpr auto k_getfb_timeout = 5s;
    constexpr auto k_report_every = 60s;

    enum class state_e {
      direct,  ///< 沒有小行程：沒有權限，或用完結束了
      running,
      lost,  ///< 啟動失敗或遺失，KMS 擷取不能用
    };

    struct broker_t {
      std::timed_mutex mtx;  ///< 一次一個請求
      channel_t channel;
      pid_t pid = 0;
      rtt_window_t rtt;
      std::chrono::steady_clock::time_point next_report {};
      bool reported = false;
      const char *failed_step = nullptr;  ///< start() 失敗在哪一步
      int failed_errno = 0;
    };

    std::atomic<state_e> g_state {state_e::direct};
    std::atomic<bool> g_lost_after_start {false};

    /// 不解構：行程結束時別的執行緒可能還在擷取。socket 由核心關掉，小行程一樣看得到
    broker_t &broker() {
      static auto *const instance = new broker_t;
      return *instance;
    }

    int above_stdio(int fd) {
      if (fd < 0 || fd > STDERR_FILENO) {
        return fd;
      }
      const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      const int err = errno;
      ::close(fd);
      errno = err;
      return moved;
    }

    /// 收屍，最多等 limit。proc_t 的 waitpid(-1) 可能先收走（ECHILD），那也算完成
    bool reap(broker_t &l, std::chrono::milliseconds limit) {
      const auto deadline = std::chrono::steady_clock::now() + limit;
      while (l.pid > 0) {
        const pid_t w = ::waitpid(l.pid, nullptr, WNOHANG);
        if (w == l.pid || (w < 0 && errno != EINTR)) {
          l.pid = 0;
          break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          return false;
        }
        std::this_thread::sleep_for(1ms);
      }
      return true;
    }

    /// 呼叫端已經上鎖，通道剛失效
    void note_lost(broker_t &l) {
      g_lost_after_start.store(true);
      g_state.store(state_e::lost);
      // 指定 capture = kms 時沒有別的來源可以換，用 fatal 讓網頁首頁也看得到
      BOOST_LOG((config::video.capture == "kms") ? fatal : error)
        << "[VIPLE-CAP] drm broker lost: "sv << lost_name(l.channel.lost()) << " - KMS capture is unavailable until the server restarts"sv;
      reap(l, 100ms);
    }

    void note_rtt(broker_t &l, std::chrono::steady_clock::duration took) {
      l.rtt.add(std::chrono::duration_cast<std::chrono::microseconds>(took).count());
      const auto now = std::chrono::steady_clock::now();
      if (now < l.next_report) {
        return;
      }
      const bool first = l.next_report == std::chrono::steady_clock::time_point {};
      l.next_report = now + k_report_every;
      if (first) {
        return;
      }
      const auto s = l.rtt.take();
      // 第一次與偏慢時用 info，平常每分鐘一行不佔 log
      const bool notable = !l.reported || s.p99 >= 1000;
      l.reported = true;
      BOOST_LOG(notable ? info : debug) << "[VIPLE-CAP] drm broker getfb n="sv << s.n << " rtt_us p50="sv << s.p50
                                        << " p99="sv << s.p99 << " max="sv << s.max;
    }

    std::string status_field(pid_t pid, const std::string &key) {
      std::ifstream in {"/proc/" + std::to_string(pid) + "/status"};
      std::string line;
      while (std::getline(in, line)) {
        if (line.rfind(key + ":", 0) == 0) {
          const auto at = line.find_first_not_of(" \t", key.size() + 1);
          return at == std::string::npos ? "?"s : line.substr(at);
        }
      }
      return "?"s;
    }
  #endif
  }  // namespace

  void start() {
  #ifdef __linux__
    auto &l = broker();
    int pair[2] {-1, -1};
    const auto failed = [&](const char *step, int err) {
      for (const int fd : pair) {
        if (fd >= 0) {
          ::close(fd);
        }
      }
      l.failed_step = step;
      l.failed_errno = err;
      g_state.store(state_e::lost);
    };

    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
      return failed("socketpair", errno);
    }
    for (int &fd : pair) {
      // 啟動時 stdin／stdout 是關著的話，socket 會拿到 0～2
      fd = above_stdio(fd);
      if (fd < 0) {
        return failed("fcntl", errno);
      }
    }

    sigset_t all;
    sigset_t old;
    sigfillset(&all);
    ::pthread_sigmask(SIG_SETMASK, &all, &old);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
      broker_main(pair[1], parent);
    }
    const int fork_err = errno;
    ::pthread_sigmask(SIG_SETMASK, &old, nullptr);
    if (pid < 0) {
      return failed("fork", fork_err);
    }

    ::close(pair[1]);
    l.channel.attach(pair[0]);
    l.pid = pid;
    g_state.store(state_e::running);
  #endif
  }

  void log_startup() {
  #ifdef __linux__
    auto &l = broker();
    if (running() && !available()) {
      return;  // 起來之後就結束了，available() 已經寫了 log
    }
    switch (g_state.load()) {
      case state_e::running:
        // 小行程開頭要先整理 fd 與權限；主機很忙時可能還沒做完，等它做完再印，否則印出來的是中途的權限
        for (int i = 0; i < 100 && status_field(l.pid, "CapEff").find_first_not_of('0') != std::string::npos; ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        BOOST_LOG(info) << "[VIPLE-CAP] drm broker started pid="sv << l.pid << " CapPrm="sv << status_field(l.pid, "CapPrm")
                        << " CapEff="sv << status_field(l.pid, "CapEff");
        break;
      case state_e::lost:
        BOOST_LOG((config::video.capture == "kms") ? fatal : error)
          << "[VIPLE-CAP] drm broker failed to start ("sv << (l.failed_step ? l.failed_step : "?") << ": "sv << std::strerror(l.failed_errno)
          << ") - KMS capture is unavailable until the server restarts"sv;
        break;
      default:
        break;
    }
  #endif
  }

  void shutdown([[maybe_unused]] const char *why) {
  #ifdef __linux__
    if (g_state.load() != state_e::running) {
      return;
    }
    auto &l = broker();
    std::unique_lock lk {l.mtx, 2s};
    if (!lk) {
      BOOST_LOG(warning) << "[VIPLE-CAP] drm broker is busy; not stopped ("sv << why << ')';
      return;
    }
    if (g_state.load() != state_e::running) {
      return;
    }
    g_state.store(state_e::direct);
    l.channel.close();
    const bool gone = reap(l, 500ms);
    BOOST_LOG(info) << "[VIPLE-CAP] drm broker stopped ("sv << why << ')' << (gone ? ""sv : ", still exiting"sv);
  #endif
  }

  bool lost_after_start() {
    return g_lost_after_start.load();
  }

  bool available() {
  #ifdef __linux__
    if (g_state.load() == state_e::direct) {
      return true;
    }
    auto &l = broker();
    std::unique_lock lk {l.mtx, std::try_to_lock};
    if (!lk) {
      return g_state.load() != state_e::lost;  // 別的執行緒正在等回覆
    }
    if (g_state.load() == state_e::lost) {
      reap(l, 0ms);  // 逾時的那一種當時還卡在核心裡，結束之後在這裡收
      return false;
    }
    if (g_state.load() == state_e::running && !l.channel.alive()) {
      note_lost(l);
      return false;
    }
  #endif
    return true;
  }

  bool running() {
  #ifdef __linux__
    return g_state.load() == state_e::running;
  #else
    return false;
  #endif
  }

  int open_card(const char *path) {
  #ifdef __linux__
    if (running()) {
      if (const auto card = proto::card_index(path)) {
        auto &l = broker();
        std::lock_guard lk {l.mtx};
        if (running()) {
          int fd = -1;
          const int err = l.channel.open_card(*card, k_open_timeout, fd);
          if (l.channel.usable()) {
            errno = err;
            return fd;
          }
          note_lost(l);
        }
      }
    }
  #endif
    return ::open(path, O_RDWR | O_CLOEXEC);
  }

  bool get_fb(int drm_fd, std::uint32_t fb_id, bool export_fds, fb_info_t &info, int (&fds)[k_max_planes]) {
  #ifdef __linux__
    if (g_state.load() != state_e::direct) {
      std::fill_n(fds, k_max_planes, -1);
      auto &l = broker();
      std::lock_guard lk {l.mtx};
      if (running()) {
        const auto began = std::chrono::steady_clock::now();
        const int err = l.channel.get_fb(drm_fd, fb_id, export_fds, k_getfb_timeout, info, fds);
        if (l.channel.usable()) {
          if (export_fds) {
            note_rtt(l, std::chrono::steady_clock::now() - began);
          }
          errno = err;
          return err == 0;
        }
        note_lost(l);
      }
      if (g_state.load() == state_e::lost) {
        errno = EPIPE;
        return false;
      }
    }
  #endif
    const int err = query_fb(drm_fd, fb_id, export_fds, info, fds);
    errno = err;
    return err == 0;
  }
}  // namespace platf::drm_broker

#endif
