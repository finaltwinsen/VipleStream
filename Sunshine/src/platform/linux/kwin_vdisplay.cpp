/**
 * @file src/platform/linux/kwin_vdisplay.cpp
 * @brief §LINUX-VDISP：KWin 虛擬螢幕。說明見 kwin_vdisplay.h 與 docs/linux_virtual_display.md。
 */
#include "kwin_vdisplay.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

// lib includes
#include <wayland-client.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "zkde-screencast-unstable-v1.h"

extern char **environ;

using namespace std::literals;

namespace kwin_vdisplay {
  namespace {
    namespace fs = std::filesystem;
    using clock_t_ = std::chrono::steady_clock;

    constexpr auto k_grace = 3s;  ///< 最後一個擷取者放開後多久收掉虛擬螢幕
    constexpr auto k_create_timeout = 10s;  ///< 等 KWin 的 created 事件（KWin 先套用記住的排列、實體螢幕關掉要 modeset，實測 3.8 秒）
    constexpr auto k_failure_backoff = 10min;  ///< 擷取初始化失敗後多久不再用虛擬螢幕
    constexpr std::uint32_t k_pointer_embedded = 2;  ///< zkde_screencast pointer：游標畫進畫面

    // ---------------------------------------------------------------- 子行程

    struct run_result_t {
      int rc = -1;
      std::string out;
      std::string err;
    };

    std::string join_args(const std::vector<std::string> &args) {
      std::string s;
      for (const auto &a : args) {
        if (!s.empty()) {
          s += ' ';
        }
        s += a;
      }
      return s;
    }

    /// 在 PATH 找執行檔，回傳絕對路徑（找不到回空字串）。看門狗要用絕對路徑：它結束時的環境可能已經不同。
    std::string find_in_path(std::string_view exe) {
      const char *path = std::getenv("PATH");
      std::string_view p = path ? path : "/usr/local/bin:/usr/bin:/bin";
      while (!p.empty()) {
        const auto colon = p.find(':');
        const auto dir = p.substr(0, colon);
        if (!dir.empty()) {
          fs::path cand = fs::path(std::string {dir}) / std::string {exe};
          if (::access(cand.c_str(), X_OK) == 0) {
            return cand.string();
          }
        }
        if (colon == std::string_view::npos) {
          break;
        }
        p.remove_prefix(colon + 1);
      }
      return {};
    }

    /// 子行程不繼承 server 的 fd（監聽中的 socket 等）、訊號回到預設。
    void spawn_common_attrs(posix_spawnattr_t &attr, bool setsid) {
      posix_spawnattr_init(&attr);
      sigset_t empty;
      sigemptyset(&empty);
      sigset_t def;
      sigemptyset(&def);
      for (int s : {SIGPIPE, SIGTERM, SIGINT, SIGHUP, SIGCHLD, SIGQUIT}) {
        sigaddset(&def, s);
      }
      posix_spawnattr_setsigmask(&attr, &empty);
      posix_spawnattr_setsigdefault(&attr, &def);
      short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_SETSID
      if (setsid) {
        flags |= POSIX_SPAWN_SETSID;
      }
#else
      (void) setsid;
#endif
      posix_spawnattr_setflags(&attr, flags);
    }

    void close_from_3(posix_spawn_file_actions_t &fa) {
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
      posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#else
      (void) fa;
#endif
    }

    /// 執行指令、收 stdout／stderr，逾時就 SIGKILL。
    std::optional<run_result_t> run(const std::vector<std::string> &argv, std::chrono::milliseconds timeout) {
      if (argv.empty()) {
        return std::nullopt;
      }
      int out_p[2];
      int err_p[2];
      if (pipe2(out_p, O_CLOEXEC) != 0) {
        return std::nullopt;
      }
      if (pipe2(err_p, O_CLOEXEC) != 0) {
        close(out_p[0]);
        close(out_p[1]);
        return std::nullopt;
      }
      posix_spawn_file_actions_t fa;
      posix_spawn_file_actions_init(&fa);
      posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
      posix_spawn_file_actions_adddup2(&fa, out_p[1], 1);
      posix_spawn_file_actions_adddup2(&fa, err_p[1], 2);
      close_from_3(fa);
      posix_spawnattr_t attr;
      spawn_common_attrs(attr, false);

      std::vector<char *> cargv;
      for (const auto &a : argv) {
        cargv.push_back(const_cast<char *>(a.c_str()));
      }
      cargv.push_back(nullptr);

      pid_t pid = -1;
      const int rc = posix_spawnp(&pid, cargv[0], &fa, &attr, cargv.data(), environ);
      posix_spawn_file_actions_destroy(&fa);
      posix_spawnattr_destroy(&attr);
      close(out_p[1]);
      close(err_p[1]);
      if (rc != 0) {
        close(out_p[0]);
        close(err_p[0]);
        BOOST_LOG(warning) << "[VIPLE-VDISP] cannot run "sv << argv[0] << ": "sv << std::strerror(rc);
        return std::nullopt;
      }

      run_result_t res;
      const auto deadline = clock_t_::now() + timeout;
      bool out_open = true;
      bool err_open = true;
      bool timed_out = false;
      char buf[4096];
      while (out_open || err_open) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock_t_::now()).count();
        if (left <= 0) {
          timed_out = true;
          break;
        }
        pollfd pfd[2] {{out_open ? out_p[0] : -1, POLLIN, 0}, {err_open ? err_p[0] : -1, POLLIN, 0}};
        const int n = poll(pfd, 2, static_cast<int>(left));
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          continue;
        }
        for (int i = 0; i < 2; ++i) {
          if (pfd[i].fd < 0 || !(pfd[i].revents & (POLLIN | POLLHUP | POLLERR))) {
            continue;
          }
          const ssize_t r = read(pfd[i].fd, buf, sizeof(buf));
          if (r > 0) {
            (i == 0 ? res.out : res.err).append(buf, static_cast<size_t>(r));
          } else if (r == 0 || errno != EINTR) {
            (i == 0 ? out_open : err_open) = false;
          }
        }
      }
      close(out_p[0]);
      close(err_p[0]);
      if (timed_out) {
        kill(pid, SIGKILL);
      }
      int status = 0;
      // §REVIEW-1215 SV-R007：不修——子行程被 proc_t 的 waitpid(-1) 收走時這裡拿到 ECHILD、status 維持 0（rc=0）。
      // 改成 rc=-1 會把「其實成功、只是結束碼被收走」的 kscreen-doctor 判成失敗（成功遠比失敗常見），虛擬螢幕會無故建不起來；
      // 用 stderr 是否為空來猜，要在 KWin 上實跑確認成功時 stderr 一定是空的才能用。
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      if (timed_out) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] "sv << argv[0] << " timed out"sv;
        return std::nullopt;
      }
      res.rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      return res;
    }

    // ---------------------------------------------------------------- kscreen-doctor

    std::string &kscreen_doctor_path() {
      static std::string p = find_in_path("kscreen-doctor");
      return p;
    }

    std::optional<std::vector<logic::output_t>> read_outputs() {
      const auto &exe = kscreen_doctor_path();
      if (exe.empty()) {
        return std::nullopt;
      }
      auto r = run({exe, "-j"}, 5s);
      if (!r || r->rc != 0) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] kscreen-doctor -j failed"sv << (r ? " rc="s + std::to_string(r->rc) + ": " + r->err : ""s);
        return std::nullopt;
      }
      std::string err;
      auto outs = logic::parse_kscreen_json(r->out, &err);
      if (!outs) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] cannot parse kscreen-doctor -j: "sv << err;
      }
      return outs;
    }

    bool apply(const std::vector<std::string> &args) {
      if (args.empty()) {
        return true;
      }
      const auto &exe = kscreen_doctor_path();
      if (exe.empty()) {
        return false;
      }
      std::vector<std::string> argv {exe};
      argv.insert(argv.end(), args.begin(), args.end());
      BOOST_LOG(info) << "[VIPLE-VDISP] kscreen-doctor "sv << join_args(args);
      auto r = run(argv, 8s);
      if (!r || r->rc != 0) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] kscreen-doctor failed"sv << (r ? " rc="s + std::to_string(r->rc) + ": " + r->err : ""s);
        return false;
      }
      return true;
    }

    std::string describe(const std::vector<logic::output_t> &outs) {
      std::ostringstream ss;
      for (const auto &o : outs) {
        ss << '[' << o.name << (o.enabled ? " on " : " off ") << o.width << 'x' << o.height << '@' << o.hz << " pos=" << o.x << ',' << o.y
           << " prio=" << o.priority << " scale=" << o.scale << ']';
      }
      return ss.str();
    }

    /// 等到條件成立或逾時；回傳最後一次讀到的輸出清單（讀不到回 nullopt）
    template<class Pred>
    std::optional<std::vector<logic::output_t>> wait_outputs(Pred pred, std::chrono::milliseconds timeout) {
      const auto deadline = clock_t_::now() + timeout;
      std::optional<std::vector<logic::output_t>> last;
      while (true) {
        last = read_outputs();
        if (last && pred(*last)) {
          return last;
        }
        if (clock_t_::now() >= deadline) {
          return last;
        }
        std::this_thread::sleep_for(150ms);
      }
    }

    // ---------------------------------------------------------------- 標記檔

    fs::path marker_path() {
      return platf::appdata() / "vdisplay_restore.json";
    }

    fs::path watchdog_log_path() {
      return platf::appdata() / "vdisplay_watchdog.log";
    }

    bool write_marker(const logic::marker_t &m) {
      const auto path = marker_path();
      const auto tmp = path.string() + ".tmp";
      {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
          return false;
        }
        f << logic::serialize_marker(m);
        f.flush();
        if (!f) {
          return false;
        }
      }
      // 確實落盤再改名：server 被 kill、機器斷電後下次啟動也讀得到完整的檔
      if (int fd = ::open(tmp.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) {
        ::fsync(fd);
        ::close(fd);
      }
      std::error_code ec;
      fs::rename(tmp, path, ec);
      return !ec;
    }

    std::optional<logic::marker_t> load_marker() {
      std::ifstream f(marker_path());
      if (!f) {
        return std::nullopt;
      }
      std::stringstream ss;
      ss << f.rdbuf();
      std::string err;
      auto m = logic::parse_marker(ss.str(), &err);
      if (!m) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] marker "sv << marker_path().string() << " unreadable: "sv << err;
      }
      return m;
    }

    void remove_marker() {
      std::error_code ec;
      fs::remove(marker_path(), ec);
    }

    /// 依標記恢復實體螢幕，最多試三次；回傳是否已恢復（KWin 自己恢復好時不會下任何指令）
    bool restore_from(const logic::marker_t &m, std::string_view why) {
      if (!logic::marker_has_enabled_output(m)) {
        return true;
      }
      for (int attempt = 1; attempt <= 3; ++attempt) {
        auto outs = read_outputs();
        if (!outs) {
          std::this_thread::sleep_for(300ms);
          continue;
        }
        if (logic::restored(m, *outs)) {
          BOOST_LOG(info) << "[VIPLE-VDISP] physical outputs restored ("sv << why << ", attempt "sv << attempt << "): "sv << describe(*outs);
          return true;
        }
        auto args = logic::restore_args(m, *outs);
        if (args.empty()) {
          // 標記裡開著的螢幕都已經拔掉（沒有可恢復的）
          BOOST_LOG(warning) << "[VIPLE-VDISP] nothing to restore ("sv << why << "): "sv << describe(*outs);
          return true;
        }
        apply(args);
        std::this_thread::sleep_for(300ms);
      }
      auto outs = read_outputs();
      const bool ok = outs && logic::restored(m, *outs);
      if (ok) {
        BOOST_LOG(info) << "[VIPLE-VDISP] physical outputs restored ("sv << why << "): "sv << describe(*outs);
      } else {
        BOOST_LOG(error) << "[VIPLE-VDISP] could not restore physical outputs ("sv << why << "): "sv << (outs ? describe(*outs) : "unknown"s)
                         << " -- marker kept at "sv << marker_path().string();
      }
      return ok;
    }

    // ---------------------------------------------------------------- 看門狗

    /// server 被 kill／當掉時恢復實體螢幕的子行程。stdin 是 server 握著寫端的管道：
    /// 管道關掉（server 結束或串流結束時主動關）後，標記檔還在、server 也不在了，就照標記恢復。
    /// systemd 停止服務時整個 cgroup 都會收到 SIGTERM：cat 會被結束，sh 本身攔下 TERM，接著等 server 結束（最多 10 秒）。
    constexpr const char *k_watchdog_script = R"SH(
M="$1"; P="$2"; K="$3"; shift 3
trap 'T=1' TERM INT HUP
cat >/dev/null
i=0
while [ -f "$M" ] && kill -0 "$P" 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i+1)); done
[ -f "$M" ] || exit 0
sleep 1.5
echo "$(date '+%F %T') [VIPLE-VDISP] watchdog: server $P gone, restoring physical outputs: $*"
"$K" "$@"
echo "$(date '+%F %T') [VIPLE-VDISP] watchdog: kscreen-doctor rc=$?"
)SH";

    struct watchdog_t {
      pid_t pid = -1;
      int fd = -1;  ///< 管道寫端（O_CLOEXEC，server 啟動的遊戲不會繼承）

      bool start(const logic::marker_t &m) {
        const auto args = logic::watchdog_args(m);
        if (args.empty() || kscreen_doctor_path().empty()) {
          return false;
        }
        int p[2];
        if (pipe2(p, O_CLOEXEC) != 0) {
          return false;
        }
        const auto log = watchdog_log_path().string();
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, p[0], 0);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        close_from_3(fa);
        posix_spawnattr_t attr;
        spawn_common_attrs(attr, true);

        std::vector<std::string> sargv {"/bin/sh", "-c", k_watchdog_script, "viple-vdisp-watchdog", marker_path().string(), std::to_string(::getpid()), kscreen_doctor_path()};
        sargv.insert(sargv.end(), args.begin(), args.end());
        std::vector<char *> cargv;
        for (auto &a : sargv) {
          cargv.push_back(a.data());
        }
        cargv.push_back(nullptr);
        const int rc = posix_spawn(&pid, "/bin/sh", &fa, &attr, cargv.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&attr);
        close(p[0]);
        if (rc != 0) {
          close(p[1]);
          pid = -1;
          BOOST_LOG(warning) << "[VIPLE-VDISP] cannot start watchdog: "sv << std::strerror(rc);
          return false;
        }
        fd = p[1];
        BOOST_LOG(info) << "[VIPLE-VDISP] watchdog pid="sv << pid << " armed: "sv << join_args(args);
        return true;
      }

      /// 正常收尾：標記檔已刪，關管道讓看門狗結束並回收它
      void stop() {
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
        if (pid > 0) {
          const auto deadline = clock_t_::now() + 2s;
          int status = 0;
          while (true) {
            const pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid || (r < 0 && errno != EINTR)) {
              break;
            }
            if (clock_t_::now() >= deadline) {
              BOOST_LOG(warning) << "[VIPLE-VDISP] watchdog pid="sv << pid << " still running"sv;
              break;
            }
            std::this_thread::sleep_for(20ms);
          }
          pid = -1;
        }
      }
    };

    // ---------------------------------------------------------------- Wayland

    /// 握著 zkde_screencast 串流的 Wayland 連線。連線斷掉（含 server 當掉）KWin 就收掉虛擬螢幕。
    class wl_conn_t {
    public:
      ~wl_conn_t() {
        close();
      }

      /// 連上 compositor、綁 zkde_screencast_unstable_v1。回傳綁到的版本（0＝沒有）。
      std::uint32_t open() {
        display_ = wl_display_connect(nullptr);
        if (!display_) {
          return 0;
        }
        registry_ = wl_display_get_registry(display_);
        wl_registry_add_listener(registry_, &registry_listener, this);
        wl_display_roundtrip(display_);
        if (!screencast_) {
          return 0;
        }
        efd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        thread_ = std::thread([this]() {
          dispatch_loop();
        });
        return version_;
      }

      /// 建虛擬輸出，等 created 事件；回傳 PipeWire node
      std::optional<std::uint32_t> create(int width, int height) {
        std::unique_lock lk(mtx_);
        created_ = failed_ = closed_ = false;
        node_ = 0;
        const auto name = std::string {logic::k_virtual_name};
        if (version_ >= 4) {
          stream_ = zkde_screencast_unstable_v1_stream_virtual_output_with_description(screencast_, name.c_str(), "VipleStream virtual display", width, height, wl_fixed_from_double(1.0), k_pointer_embedded);
        } else {
          stream_ = zkde_screencast_unstable_v1_stream_virtual_output(screencast_, name.c_str(), width, height, wl_fixed_from_double(1.0), k_pointer_embedded);
        }
        zkde_screencast_stream_unstable_v1_add_listener(stream_, &stream_listener, this);
        wl_display_flush(display_);
        cv_.wait_for(lk, k_create_timeout, [&]() {
          return created_ || failed_ || closed_ || broken_;
        });
        if (!created_) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output not created: "sv << (failed_ ? "failed: " + fail_msg_ : broken_ ? "wayland connection lost"s : closed_ ? "closed"s : "timeout"s);
          destroy_stream_locked();
          return std::nullopt;
        }
        return node_;
      }

      /// 關掉目前的串流（KWin 收掉虛擬輸出）；連線保留
      void close_stream() {
        std::scoped_lock lk(mtx_);
        destroy_stream_locked();
      }

      bool stream_alive() {
        std::scoped_lock lk(mtx_);
        return stream_ && created_ && !closed_ && !broken_;
      }

      void close() {
        if (thread_.joinable()) {
          std::uint64_t one = 1;
          (void) !write(efd_, &one, sizeof(one));
          thread_.join();
        }
        {
          std::scoped_lock lk(mtx_);
          destroy_stream_locked();
        }
        if (screencast_) {
          zkde_screencast_unstable_v1_destroy(screencast_);
          screencast_ = nullptr;
        }
        if (registry_) {
          wl_registry_destroy(registry_);
          registry_ = nullptr;
        }
        if (display_) {
          wl_display_roundtrip(display_);
          wl_display_disconnect(display_);
          display_ = nullptr;
        }
        if (efd_ >= 0) {
          ::close(efd_);
          efd_ = -1;
        }
      }

    private:
      void destroy_stream_locked() {
        if (stream_) {
          zkde_screencast_stream_unstable_v1_close(stream_);
          stream_ = nullptr;
          if (display_) {
            wl_display_flush(display_);
          }
        }
      }

      void dispatch_loop() {
        const int fd = wl_display_get_fd(display_);
        while (true) {
          while (wl_display_prepare_read(display_) != 0) {
            if (wl_display_dispatch_pending(display_) < 0) {
              mark_broken();
              return;
            }
          }
          wl_display_flush(display_);
          pollfd pfd[2] {{fd, POLLIN, 0}, {efd_, POLLIN, 0}};
          const int n = poll(pfd, 2, -1);
          if (n < 0 && errno == EINTR) {
            wl_display_cancel_read(display_);
            continue;
          }
          if (pfd[1].revents & POLLIN) {
            wl_display_cancel_read(display_);
            return;
          }
          if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (wl_display_read_events(display_) < 0) {
              mark_broken();
              return;
            }
          } else {
            wl_display_cancel_read(display_);
          }
          if (wl_display_dispatch_pending(display_) < 0) {
            mark_broken();
            return;
          }
        }
      }

      void mark_broken() {
        {
          std::scoped_lock lk(mtx_);
          broken_ = true;
        }
        BOOST_LOG(warning) << "[VIPLE-VDISP] wayland connection error"sv;
        cv_.notify_all();
      }

      static void on_global(void *data, wl_registry *registry, std::uint32_t name, const char *iface, std::uint32_t ver) {
        auto *self = static_cast<wl_conn_t *>(data);
        if (std::strcmp(iface, zkde_screencast_unstable_v1_interface.name) == 0 && !self->screencast_ && ver >= 2) {
          self->version_ = std::min<std::uint32_t>(ver, static_cast<std::uint32_t>(zkde_screencast_unstable_v1_interface.version));
          self->screencast_ = static_cast<zkde_screencast_unstable_v1 *>(wl_registry_bind(registry, name, &zkde_screencast_unstable_v1_interface, self->version_));
        }
      }

      static void on_global_remove(void *, wl_registry *, std::uint32_t) {}

      static void on_closed(void *data, zkde_screencast_stream_unstable_v1 *) {
        auto *self = static_cast<wl_conn_t *>(data);
        {
          std::scoped_lock lk(self->mtx_);
          self->closed_ = true;
        }
        BOOST_LOG(info) << "[VIPLE-VDISP] compositor closed the virtual output stream"sv;
        self->cv_.notify_all();
      }

      static void on_created(void *data, zkde_screencast_stream_unstable_v1 *, std::uint32_t node) {
        auto *self = static_cast<wl_conn_t *>(data);
        {
          std::scoped_lock lk(self->mtx_);
          self->created_ = true;
          self->node_ = node;
        }
        self->cv_.notify_all();
      }

      static void on_failed(void *data, zkde_screencast_stream_unstable_v1 *, const char *error) {
        auto *self = static_cast<wl_conn_t *>(data);
        {
          std::scoped_lock lk(self->mtx_);
          self->failed_ = true;
          self->fail_msg_ = error ? error : "";
        }
        self->cv_.notify_all();
      }

      static void on_serial(void *, zkde_screencast_stream_unstable_v1 *, std::uint32_t, std::uint32_t) {}

      static constexpr wl_registry_listener registry_listener {on_global, on_global_remove};
      static constexpr zkde_screencast_stream_unstable_v1_listener stream_listener {
        .closed = on_closed,
        .created = on_created,
        .failed = on_failed,
        .serial = on_serial,
      };

      wl_display *display_ = nullptr;
      wl_registry *registry_ = nullptr;
      zkde_screencast_unstable_v1 *screencast_ = nullptr;
      zkde_screencast_stream_unstable_v1 *stream_ = nullptr;
      std::uint32_t version_ = 0;
      int efd_ = -1;
      std::thread thread_;

      std::mutex mtx_;
      std::condition_variable cv_;
      bool created_ = false;
      bool failed_ = false;
      bool closed_ = false;
      bool broken_ = false;
      std::uint32_t node_ = 0;
      std::string fail_msg_;
    };

    /// 這個 compositor 有沒有 zkde_screencast（只有 KWin 有）。成功的結果記住；失敗 30 秒後再試。
    std::uint32_t probe_version() {
      static std::mutex mtx;
      static std::uint32_t cached = 0;
      static clock_t_::time_point next_try {};
      std::scoped_lock lk(mtx);
      if (cached) {
        return cached;
      }
      if (clock_t_::now() < next_try) {
        return 0;
      }
      next_try = clock_t_::now() + 30s;
      if (!std::getenv("WAYLAND_DISPLAY") && !std::getenv("WAYLAND_SOCKET")) {
        return 0;
      }
      wl_conn_t c;
      cached = c.open();
      c.close();
      if (cached) {
        BOOST_LOG(info) << "[VIPLE-VDISP] KWin zkde_screencast_unstable_v1 v"sv << cached << " available"sv;
      } else {
        BOOST_LOG(info) << "[VIPLE-VDISP] compositor has no zkde_screencast_unstable_v1 (not KWin, or not allowed) -- virtual display unavailable"sv;
      }
      return cached;
    }

    // ---------------------------------------------------------------- 管理

    class manager_t {
    public:
      std::shared_ptr<lease_t> acquire(int width, int height, double hz, bool allow_create, session_info_t &out_info) {
        std::unique_lock lk(mtx_);
        // §REVIEW-1215 R007：shutdown() 之後不可再由背景 acquire 建立虛擬螢幕（會留下標記檔與看門狗）。
        if (stopping_) {
          return nullptr;
        }
        ++gen_;  // 取消等待中的收尾
        cv_.notify_all();

        if (active_ && conn_ && !conn_->stream_alive()) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output stream is gone; recreating"sv;
          teardown_locked("stream gone");
        }
        if (active_ && (!allow_create || (cur_w_ == width && cur_h_ == height && std::abs(cur_hz_ - hz) < 0.01))) {
          ++refs_;
          out_info = info_;
          return std::make_shared<lease_t>(lease_gen_);
        }
        if (!allow_create) {
          return nullptr;
        }
        if (active_) {
          BOOST_LOG(info) << "[VIPLE-VDISP] mode change "sv << cur_w_ << 'x' << cur_h_ << '@' << cur_hz_ << " -> "sv << width << 'x' << height << '@' << hz;
          teardown_locked("mode change");
        }
        if (!setup_locked(width, height, hz)) {
          teardown_locked("setup failed");
          return nullptr;
        }
        bump_lease_gen_locked();  // §REVIEW-1215 R007：新虛擬螢幕是新世代，舊租約放開不影響它
        cur_w_ = width;
        cur_h_ = height;
        cur_hz_ = hz;
        ++refs_;
        out_info = info_;
        return std::make_shared<lease_t>(lease_gen_);
      }

      void release(std::uint64_t generation, bool abandoned) {
        std::unique_lock lk(mtx_);
        // §REVIEW-1215 R007：舊世代租約（螢幕已重建或被 shut down）放開時不能再減 refs_ 或拆掉目前的新螢幕。
        if (generation != lease_gen_) {
          return;
        }
        if (refs_ > 0) {
          --refs_;
        }
        if (refs_ > 0 || !active_) {
          return;
        }
        if (abandoned || stopping_) {
          teardown_locked(abandoned ? "capture init failed" : "server shutdown");
          return;
        }
        const auto my_gen = ++gen_;
        const auto my_lease_gen = lease_gen_;
        cv_.notify_all();
        lk.unlock();

        std::scoped_lock glk(grace_mtx_);
        if (grace_.joinable()) {
          grace_.join();  // 前一個等待已被 gen_ 改變喚醒，會立刻結束
        }
        grace_ = std::thread([this, my_gen, my_lease_gen]() {
          std::unique_lock lk2(mtx_);
          cv_.wait_for(lk2, k_grace, [&]() {
            return stopping_ || gen_ != my_gen;
          });
          if (!stopping_ && gen_ == my_gen && lease_gen_ == my_lease_gen && refs_ == 0 && active_) {
            teardown_locked("idle");
          }
        });
      }

      void shutdown() {
        {
          std::unique_lock lk(mtx_);
          stopping_ = true;
          cv_.notify_all();
          if (active_) {
            teardown_locked("server shutdown");
          }
        }
        std::scoped_lock glk(grace_mtx_);
        if (grace_.joinable()) {
          grace_.join();
        }
      }

      void note_failure() {
        std::scoped_lock lk(mtx_);
        failed_until_ = clock_t_::now() + k_failure_backoff;
      }

      bool recently_failed() {
        std::scoped_lock lk(mtx_);
        return clock_t_::now() < failed_until_;
      }

      bool active() {
        std::scoped_lock lk(mtx_);
        return active_;
      }

      /// 不等鎖：另一條執行緒正在建立／收尾時回 false（呼叫端改走背景建立）
      bool can_attach_now(int width, int height, double hz, bool allow_create) {
        std::unique_lock lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock() || !active_ || !conn_ || !conn_->stream_alive()) {
          return false;
        }
        return !allow_create || (cur_w_ == width && cur_h_ == height && std::abs(cur_hz_ - hz) < 0.01);
      }

    private:
      /// 建立虛擬螢幕、對模式、只留虛擬螢幕。失敗回 false（呼叫端 teardown_locked）。
      bool setup_locked(int width, int height, double hz) {
        const auto t0 = clock_t_::now();
        const auto vname = logic::virtual_output_name();

        // 1. 上次沒收好的標記檔：先恢復（它記的才是真正的原狀）
        if (auto old = load_marker()) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] stale marker found before creating the virtual output; restoring first"sv;
          if (restore_from(*old, "stale marker")) {
            remove_marker();
          } else {
            return false;  // 實體螢幕狀態不明：不再動它，退回原本的擷取
          }
        }

        // 2. 記下現在的實體輸出、寫標記、起看門狗。KWin 記得上次「有虛擬螢幕時」的排列，
        //    建出虛擬螢幕的瞬間就可能自己把實體螢幕關掉，所以標記與看門狗一定要在建立之前就位。
        auto before = read_outputs();
        if (!before) {
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-VDISP] outputs before: "sv << describe(*before);
        marker_ = logic::snapshot(*before, static_cast<long>(::getpid()), std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        const bool has_physical = logic::marker_has_enabled_output(*marker_);
        if (has_physical) {
          if (!write_marker(*marker_)) {
            BOOST_LOG(error) << "[VIPLE-VDISP] cannot write marker "sv << marker_path().string() << "; not using the virtual display"sv;
            marker_.reset();
            return false;
          }
          marker_written_ = true;
          watchdog_.start(*marker_);
        }

        // 3. 建立
        conn_ = std::make_unique<wl_conn_t>();
        const auto ver = conn_->open();
        if (!ver) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] cannot bind zkde_screencast_unstable_v1"sv;
          return false;
        }
        active_ = true;  // 從這裡起任何失敗都要 teardown（關串流、恢復實體螢幕）
        auto node = conn_->create(width, height);
        if (!node) {
          return false;
        }

        // 4. 對模式。協定沒有更新率參數（KWin 以 60 Hz 建立，PipeWire 的 maxFramerate 在串流建立時就固定），
        //    而且 KWin 依名稱套用上次存下的模式。不對就：加自訂模式（需要時）→ 切過去 → 關 → 同名再建一次。
        auto outs = wait_outputs([&](const auto &o) {
          return logic::find_output(o, vname) != nullptr;
        },
                                 2s);
        const logic::output_t *v = outs ? logic::find_output(*outs, vname) : nullptr;
        if (!v) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] "sv << vname << " not listed by kscreen-doctor"sv;
          return false;
        }
        auto mode_ok = [&](const logic::output_t &o) {
          return o.width == width && o.height == height && logic::refresh_matches(o.hz, hz);
        };
        if (!mode_ok(*v)) {
          BOOST_LOG(info) << "[VIPLE-VDISP] virtual output came up as "sv << v->width << 'x' << v->height << '@' << v->hz << ", want "sv << width << 'x' << height << '@' << hz;
          auto id = logic::find_mode(*v, width, height, hz);
          if (!id) {
            apply({logic::custom_mode_arg(vname, width, height, hz)});
            outs = read_outputs();
            v = outs ? logic::find_output(*outs, vname) : nullptr;
            if (v) {
              id = logic::find_mode(*v, width, height, hz);
            }
          }
          if (id && apply({"output." + vname + ".mode." + *id})) {
            // 關掉再同名建立：KWin 套用剛存下的模式，PipeWire 的 maxFramerate 才會跟著變
            conn_->close_stream();
            wait_outputs([&](const auto &o) {
              return logic::find_output(o, vname) == nullptr;
            },
                         2s);
            node = conn_->create(width, height);
            if (!node) {
              return false;
            }
            outs = wait_outputs([&](const auto &o) {
              return logic::find_output(o, vname) != nullptr;
            },
                                2s);
            v = outs ? logic::find_output(*outs, vname) : nullptr;
            if (!v) {
              return false;
            }
          } else {
            BOOST_LOG(warning) << "[VIPLE-VDISP] no "sv << width << 'x' << height << '@' << hz << " mode on "sv << vname;
          }
        }
        if (!v) {
          // §REVIEW-1207：上面補自訂模式後重讀 kscreen-doctor 失敗時 v 是空的，原本直接解參考讓 server 當掉
          BOOST_LOG(warning) << "[VIPLE-VDISP] "sv << vname << " disappeared while setting its mode"sv;
          return false;
        }
        if (mode_ok(*v)) {
          BOOST_LOG(info) << "[VIPLE-VDISP] virtual output mode verified: "sv << v->width << 'x' << v->height << '@' << v->hz;
        } else {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output mode mismatch: got "sv << v->width << 'x' << v->height << '@' << v->hz << ", wanted "sv << width << 'x' << height << '@' << hz
                             << " -- streaming the actual mode"sv;
        }

        // 5. 只留虛擬螢幕
        bool exclusive = false;
        if (has_physical) {
          for (int attempt = 0; attempt < 2 && !exclusive && outs; ++attempt) {
            apply(logic::exclusive_args(*outs, vname));
            outs = wait_outputs([&](const auto &o) {
              return logic::exclusive_ok(o, vname);
            },
                                1500ms);
            exclusive = outs && logic::exclusive_ok(*outs, vname);
          }
          if (!exclusive) {
            BOOST_LOG(warning) << "[VIPLE-VDISP] could not make the virtual output the only one: "sv << (outs ? describe(*outs) : "unknown"s);
            if (!outs) {
              return false;
            }
          }
        }
        v = logic::find_output(*outs, vname);
        auto geo = v ? logic::virtual_geometry(*outs, vname) : std::nullopt;
        if (!v || !geo) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output not enabled after arranging outputs"sv;
          return false;
        }

        info_ = {};
        info_.node = *node;
        info_.width = v->width;
        info_.height = v->height;
        info_.hz = v->hz;
        info_.geo = *geo;
        info_.exclusive = exclusive;
        BOOST_LOG(info) << "[VIPLE-VDISP] ready in "sv << std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count() << " ms: node="sv << info_.node << ' '
                        << info_.width << 'x' << info_.height << '@' << info_.hz << " exclusive="sv << exclusive << " input offset="sv << geo->offset_x << ',' << geo->offset_y
                        << " desktop="sv << geo->env_width << 'x' << geo->env_height << " zkde v"sv << ver;
        return true;
      }

      void bump_lease_gen_locked() {
        ++lease_gen_;
        if (lease_gen_ == 0) {
          ++lease_gen_;  // 0 保留給預設值，不當有效世代
        }
      }

      void teardown_locked(std::string_view why) {
        const auto vname = logic::virtual_output_name();
        const bool had_output = active_;
        if (conn_) {
          conn_->close();
          conn_.reset();
        }
        active_ = false;
        bump_lease_gen_locked();  // §REVIEW-1215 R007：拆掉螢幕即作廢所有舊租約
        refs_ = 0;
        if (had_output) {
          // KWin 收掉虛擬輸出時會套用「只有實體螢幕」那組排列（通常就是原狀）；等它消失再核對
          wait_outputs([&](const auto &o) {
            return logic::find_output(o, vname) == nullptr;
          },
                       3s);
        }
        if (marker_) {
          if (restore_from(*marker_, why)) {
            if (marker_written_) {
              remove_marker();
            }
          }
          marker_.reset();
        }
        marker_written_ = false;
        watchdog_.stop();
        BOOST_LOG(info) << "[VIPLE-VDISP] virtual display closed ("sv << why << ')';
      }

      std::mutex mtx_;
      std::condition_variable cv_;
      std::uint64_t gen_ = 0;
      std::uint64_t lease_gen_ = 0;
      int refs_ = 0;
      bool active_ = false;
      bool stopping_ = false;
      int cur_w_ = 0;
      int cur_h_ = 0;
      double cur_hz_ = 0.0;
      session_info_t info_;
      std::unique_ptr<wl_conn_t> conn_;
      std::optional<logic::marker_t> marker_;
      bool marker_written_ = false;
      watchdog_t watchdog_;
      clock_t_::time_point failed_until_ {};

      std::mutex grace_mtx_;
      std::thread grace_;
    };

    manager_t &manager() {
      // 刻意不解構（行程結束時的靜態解構順序不可控）；正常停止走 shutdown()
      static auto *m = new manager_t();
      return *m;
    }

    bool config_allows() {
      const auto &v = config::video.linux_virtual_display;
      if (v == "disabled" || v == "off" || v == "false" || v == "0") {
        return false;
      }
      const auto &c = config::video.capture;
      return c.empty() || c == "kwin_virtual" || c == "kms" || c == "portal";
    }
  }  // namespace

  lease_t::~lease_t() {
    manager().release(generation_, abandoned_);
  }

  use_e decide(bool stream_capture, bool no_other_source) {
    if (!config_allows() || manager().recently_failed()) {
      return use_e::none;
    }
    if (stream_capture) {
      return probe_version() ? use_e::create : use_e::none;
    }
    // 編碼器探測：已有虛擬螢幕就接上（實體螢幕關著，KMS 擷取不到）；指定 kwin_virtual 或沒有其他來源時才建立
    if (manager().active()) {
      return use_e::attach;
    }
    if ((config::video.capture == "kwin_virtual" || no_other_source) && probe_version()) {
      return use_e::create;
    }
    return use_e::none;
  }

  std::shared_ptr<lease_t> acquire(int width, int height, double hz, bool allow_create, session_info_t &out_info) {
    if (kscreen_doctor_path().empty()) {
      BOOST_LOG(warning) << "[VIPLE-VDISP] kscreen-doctor not found in PATH; virtual display disabled"sv;
      return nullptr;
    }
    return manager().acquire(width, height, hz, allow_create, out_info);
  }

  bool active() {
    return manager().active();
  }

  bool can_attach_now(int width, int height, double hz, bool allow_create) {
    return manager().can_attach_now(width, height, hz, allow_create);
  }

  pending_t::state_e pending_t::wait_for(std::chrono::milliseconds timeout) {
    std::unique_lock lk(mtx_);
    cv_.wait_for(lk, timeout, [&]() {
      return state_ != state_e::pending;
    });
    return state_;
  }

  std::shared_ptr<lease_t> pending_t::take(session_info_t &info) {
    std::scoped_lock lk(mtx_);
    info = info_;
    return std::move(lease_);
  }

  void pending_t::cancel() {
    std::shared_ptr<lease_t> drop;
    {
      std::scoped_lock lk(mtx_);
      cancelled_ = true;
      drop = std::move(lease_);
    }
    // drop 在鎖外解構（放開租約會去拿管理者的鎖）
  }

  std::shared_ptr<pending_t> acquire_async(int width, int height, double hz, bool allow_create) {
    auto p = std::make_shared<pending_t>();
    // 分離執行緒：它握著 pending 的 shared_ptr，擷取端先走了也只是把完成的租約放掉
    std::thread([p, width, height, hz, allow_create]() {
      try {
        session_info_t info;
        auto lease = acquire(width, height, hz, allow_create, info);
        std::shared_ptr<lease_t> drop;
        {
          std::scoped_lock lk(p->mtx_);
          if (p->cancelled_) {
            drop = std::move(lease);
          } else if (lease) {
            p->lease_ = std::move(lease);
            p->info_ = info;
          }
          p->state_ = p->lease_ ? pending_t::state_e::ready : pending_t::state_e::failed;
        }
        p->cv_.notify_all();
      } catch (const std::exception &e) {
        // §REVIEW-1215 R007：detached 執行緒未捕獲例外會直接 std::terminate()；收成 failed 讓擷取端退回一般來源。
        BOOST_LOG(warning) << "[VIPLE-VDISP] background acquire failed: "sv << e.what();
        std::scoped_lock lk(p->mtx_);
        p->state_ = pending_t::state_e::failed;
        p->cv_.notify_all();
      } catch (...) {
        BOOST_LOG(warning) << "[VIPLE-VDISP] background acquire failed (unknown exception)"sv;
        std::scoped_lock lk(p->mtx_);
        p->state_ = pending_t::state_e::failed;
        p->cv_.notify_all();
      }
    }).detach();
    return p;
  }

  void note_failure() {
    BOOST_LOG(warning) << "[VIPLE-VDISP] capture from the virtual display failed; using the regular capture for the next 10 minutes"sv;
    manager().note_failure();
  }

  void startup_recover() {
    auto m = load_marker();
    if (!m) {
      return;
    }
    BOOST_LOG(warning) << "[VIPLE-VDISP] found "sv << marker_path().string() << " from pid "sv << m->pid << " (server did not stop cleanly); restoring physical outputs"sv;
    if (kscreen_doctor_path().empty()) {
      BOOST_LOG(error) << "[VIPLE-VDISP] kscreen-doctor not found; cannot restore"sv;
      return;
    }
    // 舊 server 的 Wayland 連線早已斷，KWin 應已收掉虛擬輸出；保險起見等它消失
    const auto vname = logic::virtual_output_name();
    wait_outputs([&](const auto &o) {
      return logic::find_output(o, vname) == nullptr;
    },
                 3s);
    if (restore_from(*m, "startup")) {
      remove_marker();
    }
  }

  void shutdown() {
    manager().shutdown();
  }

}  // namespace kwin_vdisplay
