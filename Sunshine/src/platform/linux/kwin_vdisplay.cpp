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
#include <functional>
#include <memory>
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
#include "capture_import_diag.h"
#include "kwin_vdisplay_policy.h"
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
    // §LINUX-VDISP-FALLBACK：等 KWin 的 created 事件的上限、逾時後要不要再試、失敗後退回一般擷取多久，
    // 都在 kwin_vdisplay_policy.h（純邏輯，tests/unit/test_kwin_vdisplay_policy.cpp）。原本是固定 10 秒與固定 10 分鐘。
    using policy::create_result_e;
    constexpr auto k_outputs_poll = 50ms;  ///< 等輸出清單變成要的樣子時，兩次 kscreen-doctor 之間的間隔（它自己也要幾十毫秒以上）
    constexpr auto k_create_poll = 200ms;  ///< 等 created 期間多久看一次「server 要停了嗎」
    constexpr std::uint32_t k_pointer_embedded = 2;  ///< zkde_screencast pointer：游標畫進畫面
    constexpr std::uint32_t k_pointer_metadata = 4;  ///< zkde_screencast pointer：影像不畫、游標走 SPA_META_Cursor（§CLIENT-CURSOR 的 B）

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

    /// 一次 kscreen-doctor 最多等多久。建立虛擬輸出時 KWin 會關掉實體螢幕，主執行緒有時卡在顯示驅動裡 6～7 秒（12-20 NVIDIA 實測），
    /// 這段時間 kscreen-doctor 不會回應；原本的 5 秒比卡頓短，虛擬螢幕明明建好了卻被放棄，退回一般擷取 60 秒。
    constexpr auto k_kscreen_limit = 12s;

    std::string &kscreen_doctor_path() {
      static std::string p = find_in_path("kscreen-doctor");
      return p;
    }

    std::optional<std::vector<logic::output_t>> read_outputs() {
      const auto &exe = kscreen_doctor_path();
      if (exe.empty()) {
        return std::nullopt;
      }
      auto r = run({exe, "-j"}, k_kscreen_limit);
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
      auto r = run(argv, k_kscreen_limit);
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
        std::this_thread::sleep_for(k_outputs_poll);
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
    /// server 還在、但標記檔留了 10 秒（恢復失敗）時也再試一次。
    /// §REVIEW-1223 R6-L1：動手前核對標記檔還是自己那一次的內容（裡面有 pid 與時間），下一次串流寫的標記不算。
    /// systemd 停止服務時整個 cgroup 都會收到 SIGTERM：cat 會被結束，sh 本身攔下 TERM，接著等 server 結束（最多 10 秒）。
    constexpr const char *k_watchdog_script = R"SH(
M="$1"; P="$2"; K="$3"; shift 3
C=$(cat "$M" 2>/dev/null)
mine() { [ -f "$M" ] && [ "$(cat "$M" 2>/dev/null)" = "$C" ]; }
trap 'T=1' TERM INT HUP
cat >/dev/null
i=0
while [ -f "$M" ] && kill -0 "$P" 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i+1)); done
mine || exit 0
sleep 1.5
mine || exit 0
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
              leftover.push_back(pid);
              break;
            }
            std::this_thread::sleep_for(20ms);
          }
          pid = -1;
        }
      }

      /// §REVIEW-1223 R6-L1：之前 stop() 沒等到的看門狗。只在實體螢幕確定已經恢復之後呼叫：結束它們（連同它們跑的指令）並回收。
      /// 還沒恢復時不可以叫：它們晚一點的那一次重試還有用
      void finish_leftover() {
        for (const pid_t p : leftover) {
          int status = 0;
          // 回 0＝還是自己的子行程而且還在跑，號碼不會是別人的；其他（已回收、被別處收走）就不送訊號
          if (waitpid(p, &status, WNOHANG) != 0) {
            continue;
          }
          kill(-p, SIGKILL);  // 看門狗自成一個 session（spawn_common_attrs），行程群組就是它的 pid
          while (waitpid(p, &status, 0) < 0 && errno == EINTR) {
          }
          BOOST_LOG(info) << "[VIPLE-VDISP] watchdog pid="sv << p << " from an earlier session ended"sv;
        }
        leftover.clear();
      }

      std::vector<pid_t> leftover;  ///< stop() 沒等到結束的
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

      /// 建虛擬輸出，等 created 事件（最多 timeout）；回傳 PipeWire node。
      /// result 是這一步的結果（逾時才值得再試）、waited_ms 是實際等了多久。
      /// on_timeout：等到上限都沒有回應時、關掉串流之前呼叫一次（不握鎖），給呼叫端記下當時的輸出清單。
      /// should_abort：等待期間每 k_create_poll 問一次（握著這個連線的鎖，所以裡面只能讀旗標）；回 true 就不等了，結果是 aborted。
      ///   上限放寬到 25～30 秒之後不能再一路等到底：server 停止時看門狗只等 10 秒（k_watchdog_script）。
      std::optional<std::uint32_t> create(int width, int height, std::chrono::milliseconds timeout, create_result_e &result, std::int64_t &waited_ms, const std::function<void()> &on_timeout, const std::function<bool()> &should_abort) {
        std::unique_lock lk(mtx_);
        destroy_stream_locked(main_);
        const auto t0 = clock_t_::now();
        const auto name = std::string {logic::k_virtual_name};
        if (version_ >= 4) {
          main_.h = zkde_screencast_unstable_v1_stream_virtual_output_with_description(screencast_, name.c_str(), "VipleStream virtual display", width, height, wl_fixed_from_double(1.0), k_pointer_embedded);
        } else {
          main_.h = zkde_screencast_unstable_v1_stream_virtual_output(screencast_, name.c_str(), width, height, wl_fixed_from_double(1.0), k_pointer_embedded);
        }
        zkde_screencast_stream_unstable_v1_add_listener(main_.h, &stream_listener, &main_);
        wl_display_flush(display_);
        const auto answered = [&]() {
          return main_.answered() || broken_;
        };
        const bool aborted = wait_locked(lk, t0 + timeout, should_abort, answered);
        waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
        if (!aborted && !answered() && on_timeout) {
          // 逾時的診斷要在關串流之前做（關了 KWin 就會把虛擬輸出收掉，看不出它當時建了沒）。放開鎖：讀輸出清單要跑
          // kscreen-doctor，這段時間 created 還是可能到——到了就照常用它，不算逾時。
          lk.unlock();
          on_timeout();
          lk.lock();
          if (main_.created) {
            waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
            BOOST_LOG(warning) << "[VIPLE-VDISP] created arrived late, "sv << waited_ms << " ms after the request (limit "sv << timeout.count() << " ms); using it"sv;
          }
        }
        if (!main_.created) {
          result = failure_locked(main_, aborted);
          // 「timeout」開頭照舊（既有的 log 檢查在找這幾個字），後面補上等了多久與上限
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output not created: "sv << failure_text_locked(main_, result) << " (waited "sv << waited_ms << " ms, limit "sv << timeout.count() << " ms)"sv;
          destroy_stream_locked(main_);
          return std::nullopt;
        }
        result = create_result_e::created;
        return main_.node;
      }

      /**
       * @brief §KWIN-MODE-INPLACE：虛擬輸出留著，另外開一條錄這個輸出的串流；回傳它的 PipeWire node。
       *
       * 更新率上限照輸出「現在」的模式。建立虛擬輸出的那一條（main_）只負責讓輸出存在，沒有消費端就不花力氣；
       * 這一條不會讓輸出跟著消費端改大小。上一次開的（有的話）先關掉。
       */
      std::optional<std::uint32_t> capture_output(const std::string &name, std::chrono::milliseconds timeout, create_result_e &result, std::int64_t &waited_ms, const std::function<bool()> &should_abort) {
        std::unique_lock lk(mtx_);
        destroy_stream_locked(cap_);
        const auto t0 = clock_t_::now();
        // 輸出的名稱事件由讀取執行緒收，可能比 kscreen-doctor 列出來還晚一點
        bool aborted = wait_locked(lk, t0 + std::chrono::milliseconds {policy::k_inplace_output_ms}, should_abort, [&]() {
          return broken_ || find_output_locked(name);
        });
        auto *out = aborted || broken_ ? nullptr : find_output_locked(name);
        if (out) {
          cap_.h = zkde_screencast_unstable_v1_stream_output(screencast_, out, k_pointer_embedded);
          zkde_screencast_stream_unstable_v1_add_listener(cap_.h, &stream_listener, &cap_);
          wl_display_flush(display_);
          aborted = wait_locked(lk, t0 + timeout, should_abort, [&]() {
            return cap_.answered() || broken_;
          });
        }
        waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
        if (!cap_.created) {
          result = !out && !aborted && !broken_ ? create_result_e::other : failure_locked(cap_, aborted);
          BOOST_LOG(warning) << "[VIPLE-KWIN-MODE] cannot capture the virtual output in place: "sv << (result == create_result_e::other ? "output not announced"s : failure_text_locked(cap_, result))
                             << " (waited "sv << waited_ms << " ms)"sv;
          destroy_stream_locked(cap_);
          return std::nullopt;
        }
        result = create_result_e::created;
        return cap_.node;
      }

      /**
       * @brief §CLIENT-CURSOR：對同一個輸出另外開一條 metadata 串流（B），回傳它的 PipeWire node 與世代。
       * @details 輸出的名稱事件由讀取執行緒收，可能比 kscreen-doctor 列出來還晚一點，所以找輸出照 capture_output 等一下。
       *          B 的 zkde 串流活在這個連線裡，跟虛擬輸出一起生滅（teardown 時 conn_->close() 連它一起關）；
       *          世代每次成功開都加一，close_metadata_if 只關世代相符的那一條。
       */
      std::optional<std::uint32_t> open_metadata(const std::string &name, std::chrono::milliseconds timeout, create_result_e &result, std::int64_t &waited_ms, const std::function<bool()> &should_abort, std::uint64_t &generation) {
        std::unique_lock lk(mtx_);
        destroy_stream_locked(meta_);
        const auto t0 = clock_t_::now();
        bool aborted = wait_locked(lk, t0 + std::chrono::milliseconds {policy::k_inplace_output_ms}, should_abort, [&]() {
          return broken_ || find_output_locked(name);
        });
        auto *out = aborted || broken_ ? nullptr : find_output_locked(name);
        if (out) {
          meta_.h = zkde_screencast_unstable_v1_stream_output(screencast_, out, k_pointer_metadata);
          zkde_screencast_stream_unstable_v1_add_listener(meta_.h, &stream_listener, &meta_);
          wl_display_flush(display_);
          aborted = wait_locked(lk, t0 + timeout, should_abort, [&]() {
            return meta_.answered() || broken_;
          });
        }
        waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
        if (!meta_.created) {
          // 不在這裡印 log：呼叫端（portalgrab）只印一行 kwin metadata stream failed。
          result = !out && !aborted && !broken_ ? create_result_e::other : failure_locked(meta_, aborted);
          destroy_stream_locked(meta_);
          return std::nullopt;
        }
        result = create_result_e::created;
        generation = ++meta_generation_;
        if (generation == 0) {
          generation = ++meta_generation_;  // 0 留給「沒有世代」，跟 lease 世代同一作法
        }
        return meta_.node;
      }

      /// §CLIENT-CURSOR：世代相符才關 metadata 串流（舊擷取收尾不可以關掉新擷取的那一條）
      void close_metadata_if(std::uint64_t generation) {
        if (generation == 0) {
          return;
        }
        std::scoped_lock lk(mtx_);
        if (meta_generation_ == generation) {
          destroy_stream_locked(meta_);
        }
      }

      std::uint32_t version() const {
        return version_;
      }

      /// 關掉目前的串流（KWin 收掉虛擬輸出）；連線保留
      void close_stream() {
        std::scoped_lock lk(mtx_);
        destroy_stream_locked(cap_);
        destroy_stream_locked(meta_);
        destroy_stream_locked(main_);
      }

      bool stream_alive() {
        std::scoped_lock lk(mtx_);
        return !broken_ && main_.alive() && (!cap_.h || cap_.alive());
      }

      void close() {
        if (thread_.joinable()) {
          std::uint64_t one = 1;
          (void) !write(efd_, &one, sizeof(one));
          thread_.join();
        }
        {
          std::scoped_lock lk(mtx_);
          destroy_stream_locked(cap_);
          destroy_stream_locked(meta_);
          destroy_stream_locked(main_);
          for (auto &o : outputs_) {
            wl_output_release(o->h);
          }
          outputs_.clear();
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
      /// 一條 zkde_screencast 串流的狀態（mtx_ 保護）；位址就是 listener 的 data
      struct stream_t {
        wl_conn_t *self = nullptr;
        zkde_screencast_stream_unstable_v1 *h = nullptr;
        bool created = false;
        bool failed = false;
        bool closed = false;
        std::uint32_t node = 0;
        std::string fail_msg {};

        bool answered() const {
          return created || failed || closed;
        }

        bool alive() const {
          return h && created && !closed;
        }
      };

      struct out_t {
        wl_conn_t *self = nullptr;
        wl_output *h = nullptr;
        std::uint32_t global = 0;
        std::string name;
      };

      /// 等到 pred 成立或期限到；每 k_create_poll 問一次 should_abort。回 true＝中途不等了。
      template<class Pred>
      bool wait_locked(std::unique_lock<std::mutex> &lk, clock_t_::time_point deadline, const std::function<bool()> &should_abort, Pred pred) {
        while (!pred()) {
          const auto now = clock_t_::now();
          if (now >= deadline) {
            break;
          }
          if (should_abort && should_abort()) {
            return true;
          }
          cv_.wait_for(lk, std::min<clock_t_::duration>(deadline - now, k_create_poll), pred);
        }
        return false;
      }

      create_result_e failure_locked(const stream_t &s, bool aborted) const {
        return s.failed ? create_result_e::failed : broken_ ? create_result_e::broken : s.closed ? create_result_e::closed : aborted ? create_result_e::aborted : create_result_e::timeout;
      }

      std::string failure_text_locked(const stream_t &s, create_result_e r) const {
        switch (r) {
          case create_result_e::failed:
            return "failed: " + s.fail_msg;
          case create_result_e::broken:
            return "wayland connection lost";
          case create_result_e::aborted:
            return "aborted (server stopping)";
          default:
            return policy::to_string(r);
        }
      }

      void destroy_stream_locked(stream_t &s) {
        if (s.h) {
          zkde_screencast_stream_unstable_v1_close(s.h);
          if (display_) {
            wl_display_flush(display_);
          }
        }
        s.h = nullptr;
        s.created = s.failed = s.closed = false;
        s.node = 0;
        s.fail_msg.clear();
      }

      /// 最後出現的同名輸出（關掉再建時舊的可能還沒收到移除通知）
      wl_output *find_output_locked(const std::string &name) const {
        for (auto it = outputs_.rbegin(); it != outputs_.rend(); ++it) {
          if ((*it)->name == name) {
            return (*it)->h;
          }
        }
        return nullptr;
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
        } else if (std::strcmp(iface, wl_output_interface.name) == 0 && ver >= k_wl_output_version) {
          // §KWIN-MODE-INPLACE：要用名稱認出虛擬輸出，名稱事件從第 4 版才有
          auto o = std::make_unique<out_t>();
          o->self = self;
          o->global = name;
          o->h = static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, k_wl_output_version));
          wl_output_add_listener(o->h, &output_listener, o.get());
          std::scoped_lock lk(self->mtx_);
          self->outputs_.push_back(std::move(o));
        }
      }

      static void on_global_remove(void *data, wl_registry *, std::uint32_t name) {
        auto *self = static_cast<wl_conn_t *>(data);
        std::scoped_lock lk(self->mtx_);
        std::erase_if(self->outputs_, [&](const auto &o) {
          if (o->global != name) {
            return false;
          }
          wl_output_release(o->h);
          return true;
        });
      }

      static void on_output_geometry(void *, wl_output *, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t, const char *, const char *, std::int32_t) {}

      static void on_output_mode(void *, wl_output *, std::uint32_t, std::int32_t, std::int32_t, std::int32_t) {}

      static void on_output_done(void *, wl_output *) {}

      static void on_output_scale(void *, wl_output *, std::int32_t) {}

      static void on_output_name(void *data, wl_output *, const char *name) {
        auto *o = static_cast<out_t *>(data);
        {
          std::scoped_lock lk(o->self->mtx_);
          o->name = name ? name : "";
        }
        o->self->cv_.notify_all();
      }

      static void on_output_description(void *, wl_output *, const char *) {}

      // 事件進來時那條串流可能剛被關掉、又開了新的：用 proxy 核對，舊的不算
      static void on_closed(void *data, zkde_screencast_stream_unstable_v1 *h) {
        auto *s = static_cast<stream_t *>(data);
        {
          std::scoped_lock lk(s->self->mtx_);
          if (s->h != h) {
            return;
          }
          s->closed = true;
        }
        BOOST_LOG(info) << "[VIPLE-VDISP] compositor closed the virtual output stream"sv;
        s->self->cv_.notify_all();
      }

      static void on_created(void *data, zkde_screencast_stream_unstable_v1 *h, std::uint32_t node) {
        auto *s = static_cast<stream_t *>(data);
        {
          std::scoped_lock lk(s->self->mtx_);
          if (s->h != h) {
            return;
          }
          s->created = true;
          s->node = node;
        }
        s->self->cv_.notify_all();
      }

      static void on_failed(void *data, zkde_screencast_stream_unstable_v1 *h, const char *error) {
        auto *s = static_cast<stream_t *>(data);
        {
          std::scoped_lock lk(s->self->mtx_);
          if (s->h != h) {
            return;
          }
          s->failed = true;
          s->fail_msg = error ? error : "";
        }
        s->self->cv_.notify_all();
      }

      static void on_serial(void *, zkde_screencast_stream_unstable_v1 *, std::uint32_t, std::uint32_t) {}

      static constexpr wl_registry_listener registry_listener {on_global, on_global_remove};
      static constexpr zkde_screencast_stream_unstable_v1_listener stream_listener {
        .closed = on_closed,
        .created = on_created,
        .failed = on_failed,
        .serial = on_serial,
      };
      static constexpr std::uint32_t k_wl_output_version = 4;
      static constexpr wl_output_listener output_listener {
        .geometry = on_output_geometry,
        .mode = on_output_mode,
        .done = on_output_done,
        .scale = on_output_scale,
        .name = on_output_name,
        .description = on_output_description,
      };

      wl_display *display_ = nullptr;
      wl_registry *registry_ = nullptr;
      zkde_screencast_unstable_v1 *screencast_ = nullptr;
      std::uint32_t version_ = 0;
      int efd_ = -1;
      std::thread thread_;

      std::mutex mtx_;
      std::condition_variable cv_;
      bool broken_ = false;
      stream_t main_ {this};  ///< 建立虛擬輸出的那一條；關掉它 KWin 就收掉虛擬輸出
      stream_t cap_ {this};  ///< §KWIN-MODE-INPLACE：改模式後另外開的那一條（沒有就是空的）
      stream_t meta_ {this};  ///< §CLIENT-CURSOR：metadata 串流（B），跟 main_／cap_ 同一個輸出（沒有就是空的）
      std::uint64_t meta_generation_ = 0;  ///< B 成功開起來的次數（給 close_metadata_if 對照，mtx_ 保護）
      std::vector<std::unique_ptr<out_t>> outputs_;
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
      std::shared_ptr<lease_t> acquire(int width, int height, double hz, bool allow_create, session_info_t &out_info, const std::function<bool()> &cancelled) {
        const auto t_req = clock_t_::now();
        std::unique_lock lk(mtx_);
        const auto lock_ms = ms_since(t_req);  // 上一個虛擬螢幕正在收（3 秒寬限剛到）時會等在這裡
        std::int64_t teardown_ms = 0;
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
          // §KWIN-MODE-INPLACE：沒有別的擷取者時原地換模式，實體螢幕不必打開又關掉
          bool in_place = false;
          {
            std::scoped_lock flk(fb_mtx_);
            in_place = policy::can_switch_in_place(conn_ && conn_->stream_alive(), refs_, inplace_);
          }
          if (in_place && switch_in_place_locked(width, height, hz) == create_result_e::created) {
            return commit_locked(width, height, hz, lock_ms, 0, ms_since(t_req) - lock_ms, out_info);
          }
          const auto t_down = clock_t_::now();
          teardown_locked("mode change");
          teardown_ms = ms_since(t_down);
        }
        const auto t_setup = clock_t_::now();
        // §LINUX-VDISP-FALLBACK：等 created 逾時（KWin 主執行緒正忙）就收乾淨、放寬上限再建一次；其他失敗不重試。
        // 重試期間呼叫端（背景執行緒）還沒回報結果，擷取端照樣送黑畫面。
        for (int attempt = 0;; ++attempt) {
          const auto res = setup_locked(width, height, hz, attempt);
          if (res == create_result_e::created) {
            break;
          }
          const bool stop = stop_req_.load() || (cancelled && cancelled());
          if (!policy::should_retry_create(res, attempt + 1, stop)) {
            teardown_locked("setup failed");
            BOOST_LOG(warning) << "[VIPLE-VDISP] setup gave up: reason="sv << policy::to_string(res) << " attempts="sv << (attempt + 1) << '/' << policy::k_create_attempts
                               << (stop ? " (server stopping or capture cancelled)"sv : ""sv);
            return nullptr;
          }
          teardown_locked("create timed out, retrying");
          BOOST_LOG(warning) << "[VIPLE-VDISP] create timed out on attempt "sv << (attempt + 1) << '/' << policy::k_create_attempts << "; retrying once with a "sv
                             << policy::create_timeout_ms(create_hist_.slowest(), attempt + 1) << " ms limit"sv;
        }
        return commit_locked(width, height, hz, lock_ms, teardown_ms, ms_since(t_setup), out_info);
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
        stop_req_.store(true);  // 不等鎖先舉旗：正在建立的那一條執行緒握著 mtx_，逾時後看到就不再重試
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

      // §LINUX-VDISP-FALLBACK：退回狀態用自己的小鎖（fb_mtx_），不拿 mtx_——mtx_ 在整個建立期間（含重試，最長約一分鐘）
      // 被握住，別的執行緒的 decide() 不該跟著卡住。
      void note_failure() {
        const auto ok = platf::import_diag::ok_count();
        const auto fail = platf::import_diag::fail_count();
        std::scoped_lock lk(fb_mtx_);
        const auto hold = fallback_.on_failure(now_ms(), ok, fail);
        BOOST_LOG(warning) << "[VIPLE-VDISP] capture from the virtual display failed (consecutive failures="sv << fallback_.level << "); using the regular capture for the next "sv
                           << hold / 1000 << " s; ends after "sv << policy::early_end_min_ms(fallback_.level) / 1000 << " s if the regular capture imports no frame at all"sv;
      }

      void note_success() {
        std::scoped_lock lk(fb_mtx_);
        if (fallback_.level != 0) {
          BOOST_LOG(info) << "[VIPLE-VDISP] virtual display is capturing again; consecutive failures reset (was "sv << fallback_.level << ')';
        }
        fallback_.on_success();
      }

      void note_inplace_failure(const char *why) {
        std::scoped_lock lk(fb_mtx_);
        inplace_.on_capture_failed();
        BOOST_LOG(warning) << "[VIPLE-KWIN-MODE] in-place mode change gave no usable stream ("sv << why << "); recreating the virtual output for mode changes from now on"sv;
      }

      bool recently_failed() {
        const auto ok = platf::import_diag::ok_count();
        const auto fail = platf::import_diag::fail_count();
        std::scoped_lock lk(fb_mtx_);
        const auto now = now_ms();
        const auto held_s = (now - fallback_.since_ms) / 1000;
        const auto ok_d = fallback_.ok_since(ok);
        const auto fail_d = fallback_.fail_since(fail);
        using state_e = policy::fallback_t::state_e;
        switch (fallback_.poll(now, ok, fail)) {
          case state_e::holding:
            return true;
          case state_e::ended_early:
            BOOST_LOG(warning) << "[VIPLE-VDISP] fallback ended early after "sv << held_s << " s: the regular capture imported 0 frames and failed "sv << fail_d
                               << " times; trying the virtual display again (consecutive failures="sv << fallback_.level << ", early ends="sv << fallback_.early_ends << ')';
            return false;
          case state_e::expired:
            BOOST_LOG(info) << "[VIPLE-VDISP] fallback period over after "sv << held_s << " s (regular capture imported "sv << ok_d << " frames, failed "sv << fail_d
                            << "); the virtual display may be used again"sv;
            return false;
          case state_e::idle:
            break;
        }
        return false;
      }

      bool active() {
        return active_pub_.load();  // 不拿 mtx_：建立期間也立刻回答（那時實體螢幕可能已經被 KWin 關掉）
      }

      /// §CLIENT-CURSOR：對目前的虛擬輸出開 metadata 串流（B）。失敗回 false（呼叫端整場照舊只有 A）。
      bool open_metadata_stream(meta_stream_t &out) {
        std::unique_lock lk(mtx_);
        if (stopping_ || !active_ || !conn_ || !conn_->stream_alive()) {
          return false;
        }
        create_result_e result = create_result_e::other;
        std::int64_t waited = 0;
        std::uint64_t generation = 0;
        auto node = conn_->open_metadata(logic::virtual_output_name(), std::chrono::milliseconds {policy::k_inplace_timeout_ms}, result, waited, [this]() {
          return stop_req_.load();
        },
                                         generation);
        if (!node) {
          return false;
        }
        out = meta_stream_t {*node, generation};
        return true;
      }

      /// §CLIENT-CURSOR：關掉世代相符的那一條 B（portalgrab 收尾時呼叫；虛擬螢幕收掉時 conn_->close() 也會關）。
      void close_metadata_stream(std::uint64_t generation) {
        std::unique_lock lk(mtx_);
        if (conn_) {
          conn_->close_metadata_if(generation);
        }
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
      static std::int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now().time_since_epoch()).count();
      }

      static std::int64_t ms_since(clock_t_::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t).count();
      }

      static bool mode_matches(const logic::output_t &o, int width, int height, double hz) {
        return o.width == width && o.height == height && logic::refresh_matches(o.hz, hz);
      }

      /// 虛擬螢幕準備好了：記下模式、發租約
      std::shared_ptr<lease_t> commit_locked(int width, int height, double hz, std::int64_t lock_ms, std::int64_t teardown_ms, std::int64_t setup_ms, session_info_t &out_info) {
        bump_lease_gen_locked();  // §REVIEW-1215 R007：新虛擬螢幕是新世代，舊租約放開不影響它
        cur_w_ = width;
        cur_h_ = height;
        cur_hz_ = hz;
        info_.lock_ms = lock_ms;
        info_.teardown_ms = teardown_ms;
        info_.setup_ms = setup_ms;
        ++refs_;
        out_info = info_;
        return std::make_shared<lease_t>(lease_gen_);
      }

      /// 各步驟做完時距開始幾毫秒（log 用）
      struct phases_t {
        clock_t_::time_point t0 = clock_t_::now();
        std::int64_t before = 0;
        std::int64_t created = 0;
        std::int64_t listed = 0;
        std::int64_t mode_set = 0;  ///< 模式改好（0＝不必改）
        std::int64_t mode = 0;  ///< 對模式這一步整個做完（含重開串流或重建）
        std::int64_t created_ms = 0;  ///< 等 created 事件合計（含改模式後那一次）
        std::int64_t limit_ms = 0;
        int creates = 0;
        int attempt = 0;
        policy::path_e path = policy::path_e::fresh;
      };

      /**
       * @brief 把虛擬輸出換成 width×height@hz（沒有這個模式就先加自訂模式）。
       * @param outs 目前的輸出清單；加過自訂模式的話會換成重讀的
       * @return KWin 接受了嗎。呼叫端要重新從 outs 找虛擬輸出（清單可能換過）。
       */
      static bool set_mode(std::optional<std::vector<logic::output_t>> &outs, const std::string &vname, int width, int height, double hz) {
        const auto pick = [&]() -> std::optional<std::string> {
          const auto *v = outs ? logic::find_output(*outs, vname) : nullptr;
          return v ? logic::find_mode(*v, width, height, hz) : std::nullopt;
        };
        auto id = pick();
        if (!id) {
          apply({logic::custom_mode_arg(vname, width, height, hz)});
          outs = read_outputs();
          id = pick();
        }
        return id && apply({"output." + vname + ".mode." + *id});
      }

      /**
       * @brief §KWIN-MODE-INPLACE：模式已經改好，虛擬輸出不關，另外開一條串流來擷取。
       * @return node；nullopt＝這條路不能用（result 是原因，other＝沒有試或模式沒換成），呼叫端照舊關掉再建。成功時 outs 換成改好模式後的清單。
       */
      std::optional<std::uint32_t> reopen_in_place_locked(std::optional<std::vector<logic::output_t>> &outs, const std::string &vname, int width, int height, double hz, create_result_e &result, std::int64_t &waited_ms) {
        result = create_result_e::other;
        waited_ms = 0;
        {
          std::scoped_lock lk(fb_mtx_);
          if (!inplace_.allowed()) {
            return std::nullopt;
          }
        }
        // 串流的更新率上限在開的那一刻固定，所以一定要先看到模式真的換了
        const auto switched = [&](const std::vector<logic::output_t> &o) {
          const auto *v = logic::find_output(o, vname);
          return v && mode_matches(*v, width, height, hz);
        };
        auto now_outs = wait_outputs(switched, 2s);
        if (!now_outs || !switched(*now_outs)) {
          BOOST_LOG(info) << "[VIPLE-KWIN-MODE] the virtual output did not take the new mode in place; recreating it"sv;
          return std::nullopt;
        }
        auto node = conn_->capture_output(vname, std::chrono::milliseconds {policy::k_inplace_timeout_ms}, result, waited_ms, [this]() {
          return stop_req_.load();
        });
        {
          std::scoped_lock lk(fb_mtx_);
          inplace_.on_open(result);
          if (!inplace_.allowed()) {
            BOOST_LOG(warning) << "[VIPLE-KWIN-MODE] in-place mode change is off for this server run; the virtual output is recreated instead"sv;
          }
        }
        if (node) {
          outs = std::move(now_outs);
        }
        return node;
      }

      /// §KWIN-MODE-INPLACE：已經有虛擬螢幕（放開後 3 秒內）、換成另一個模式。回 created＝成功；其他＝呼叫端收掉重建。
      create_result_e switch_in_place_locked(int width, int height, double hz) {
        phases_t ph;
        ph.limit_ms = policy::k_inplace_timeout_ms;
        const auto vname = logic::virtual_output_name();
        auto outs = read_outputs();
        const auto *v = outs ? logic::find_output(*outs, vname) : nullptr;
        if (!v) {
          return create_result_e::other;
        }
        ph.before = ph.created = ph.listed = ms_since(ph.t0);
        std::uint32_t node = info_.node;
        ph.path = policy::path_e::reuse;
        bool inplace = info_.inplace;
        // 只有更新率寫法不同（120 與 119.88）、而且目前的串流就是照這個模式開的：直接沿用
        const bool same = mode_matches(*v, width, height, hz) && v->width == info_.width && v->height == info_.height && std::abs(v->hz - info_.hz) < 0.01;
        if (!same) {
          if (!mode_matches(*v, width, height, hz) && !set_mode(outs, vname, width, height, hz)) {
            return create_result_e::other;
          }
          ph.mode_set = ms_since(ph.t0);
          create_result_e res = create_result_e::other;
          const auto n = reopen_in_place_locked(outs, vname, width, height, hz, res, ph.created_ms);
          if (!n) {
            return res;
          }
          node = *n;
          ph.creates = 1;
          ph.path = policy::path_e::inplace;
          inplace = true;
        }
        ph.mode = ms_since(ph.t0);
        return finish_locked(node, inplace, std::move(outs), width, height, hz, marker_ && logic::marker_has_enabled_output(*marker_), ph);
      }

      /// 建立虛擬螢幕、對模式、只留虛擬螢幕。回 created＝成功；其他＝失敗的種類（呼叫端 teardown_locked，逾時才重試）。
      /// attempt：0＝第一次，1＝逾時後的重試（等 created 的上限較長）。
      create_result_e setup_locked(int width, int height, double hz, int attempt) {
        constexpr auto fail = create_result_e::other;
        phases_t ph;
        const auto vname = logic::virtual_output_name();
        const auto limit = std::chrono::milliseconds {policy::create_timeout_ms(create_hist_.slowest(), attempt)};
        create_result_e cres = create_result_e::other;
        ph.limit_ms = limit.count();
        ph.attempt = attempt;

        // 1. 上次沒收好的標記檔：先恢復（它記的才是真正的原狀）
        if (auto old = load_marker()) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] stale marker found before creating the virtual output; restoring first"sv;
          if (restore_from(*old, "stale marker")) {
            remove_marker();
          } else {
            return fail;  // 實體螢幕狀態不明：不再動它，退回原本的擷取
          }
        }
        watchdog_.finish_leftover();  // 走到這裡＝沒有標記檔、或剛恢復好：上一次的看門狗沒有事要做了

        // 2. 記下現在的實體輸出、寫標記、起看門狗。KWin 記得上次「有虛擬螢幕時」的排列，
        //    建出虛擬螢幕的瞬間就可能自己把實體螢幕關掉，所以標記與看門狗一定要在建立之前就位。
        auto before = read_outputs();
        if (!before) {
          return fail;
        }
        BOOST_LOG(info) << "[VIPLE-VDISP] outputs before: "sv << describe(*before);
        ph.before = ms_since(ph.t0);
        marker_ = logic::snapshot(*before, static_cast<long>(::getpid()), std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        const bool has_physical = logic::marker_has_enabled_output(*marker_);
        if (has_physical) {
          if (!write_marker(*marker_)) {
            BOOST_LOG(error) << "[VIPLE-VDISP] cannot write marker "sv << marker_path().string() << "; not using the virtual display"sv;
            marker_.reset();
            return fail;
          }
          marker_written_ = true;
          watchdog_.start(*marker_);
        }

        // 3. 建立
        conn_ = std::make_unique<wl_conn_t>();
        const auto ver = conn_->open();
        if (!ver) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] cannot bind zkde_screencast_unstable_v1"sv;
          return fail;
        }
        active_ = true;  // 從這裡起任何失敗都要 teardown（關串流、恢復實體螢幕）
        active_pub_.store(true);
        std::int64_t waited = 0;
        // 逾時當下 KWin 那邊是什麼狀態：虛擬輸出列出來了沒、實體螢幕關了沒。
        // 列出來了＝KWin 建了輸出但沒送 created；沒列出來＝請求還沒被處理（或被丟掉）。
        const auto on_timeout = [&]() {
          const auto now_outs = read_outputs();
          BOOST_LOG(warning) << "[VIPLE-VDISP] no created event within "sv << limit.count() << " ms; virtual output listed="sv
                             << (now_outs ? (logic::find_output(*now_outs, vname) ? "yes"sv : "no"sv) : "unknown"sv) << " outputs now: "sv << (now_outs ? describe(*now_outs) : "unreadable"s);
        };
        // server 停止（shutdown() 一進來就舉 stop_req_）就不再等。client 斷線不在這裡中止：擷取重建時舊的 pending 也會被 cancel，
        // 這時讓建立做完、新的擷取直接接上比較快（原本的行為）；cancelled 只在決定要不要重試時問。
        const auto should_abort = [this]() {
          return stop_req_.load();
        };
        auto node = conn_->create(width, height, limit, cres, waited, on_timeout, should_abort);
        if (!node) {
          return cres;  // 逾時的話呼叫端會收乾淨再試一次
        }
        create_hist_.add(waited);
        ph.created_ms += waited;
        ++ph.creates;
        ph.created = ms_since(ph.t0);

        // 4. 對模式。協定沒有更新率參數（KWin 以 60 Hz 建立，PipeWire 的 maxFramerate 在串流建立時就固定），
        //    而且 KWin 依名稱套用上次存下的模式。不對就：加自訂模式（需要時）→ 切過去 → 另外開一條串流錄這個輸出
        //    （§KWIN-MODE-INPLACE）；開不起來才關掉、同名再建一次。
        auto outs = wait_outputs([&](const auto &o) {
          return logic::find_output(o, vname) != nullptr;
        },
                                 2s);
        const logic::output_t *v = outs ? logic::find_output(*outs, vname) : nullptr;
        if (!v) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] "sv << vname << " not listed by kscreen-doctor"sv;
          return fail;
        }
        ph.listed = ms_since(ph.t0);
        bool inplace = false;
        if (!mode_matches(*v, width, height, hz)) {
          BOOST_LOG(info) << "[VIPLE-VDISP] virtual output came up as "sv << v->width << 'x' << v->height << '@' << v->hz << ", want "sv << width << 'x' << height << '@' << hz;
          if (set_mode(outs, vname, width, height, hz)) {
            ph.mode_set = ms_since(ph.t0);
            create_result_e ires = create_result_e::other;
            if (auto n = reopen_in_place_locked(outs, vname, width, height, hz, ires, waited)) {
              node = n;
              inplace = true;
              ph.path = policy::path_e::inplace;
            } else if (ires == create_result_e::aborted || ires == create_result_e::broken) {
              return ires;
            } else {
              // 關掉再同名建立：KWin 套用剛存下的模式，PipeWire 的 maxFramerate 才會跟著變
              ph.path = policy::path_e::recreate;
              ph.created_ms += waited;
              conn_->close_stream();
              wait_outputs([&](const auto &o) {
                return logic::find_output(o, vname) == nullptr;
              },
                           2s);
              node = conn_->create(width, height, limit, cres, waited, on_timeout, should_abort);
              if (!node) {
                return cres;
              }
              create_hist_.add(waited);
              outs = wait_outputs([&](const auto &o) {
                return logic::find_output(o, vname) != nullptr;
              },
                                  2s);
              if (!outs || !logic::find_output(*outs, vname)) {
                return fail;
              }
            }
            ph.created_ms += waited;
            ++ph.creates;
          } else {
            BOOST_LOG(warning) << "[VIPLE-VDISP] no "sv << width << 'x' << height << '@' << hz << " mode on "sv << vname;
          }
          v = outs ? logic::find_output(*outs, vname) : nullptr;  // 清單可能換過，重新找
        }
        if (!v) {
          // §REVIEW-1207：上面補自訂模式後重讀 kscreen-doctor 失敗時 v 是空的，原本直接解參考讓 server 當掉
          BOOST_LOG(warning) << "[VIPLE-VDISP] "sv << vname << " disappeared while setting its mode"sv;
          return fail;
        }
        ph.mode = ms_since(ph.t0);
        return finish_locked(*node, inplace, std::move(outs), width, height, hz, has_physical, ph);
      }

      /// 建立與換模式共用的最後一段：核對模式、只留虛擬螢幕、填 info_。outs 裡一定有虛擬輸出。
      create_result_e finish_locked(std::uint32_t node, bool inplace, std::optional<std::vector<logic::output_t>> outs, int width, int height, double hz, bool has_physical, const phases_t &ph) {
        constexpr auto fail = create_result_e::other;
        const auto vname = logic::virtual_output_name();
        const auto *v = outs ? logic::find_output(*outs, vname) : nullptr;
        if (!v) {
          return fail;
        }
        if (mode_matches(*v, width, height, hz)) {
          BOOST_LOG(info) << "[VIPLE-VDISP] virtual output mode verified: "sv << v->width << 'x' << v->height << '@' << v->hz;
        } else {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output mode mismatch: got "sv << v->width << 'x' << v->height << '@' << v->hz << ", wanted "sv << width << 'x' << height << '@' << hz
                             << " -- streaming the actual mode"sv;
        }

        // 5. 只留虛擬螢幕
        bool exclusive = false;
        if (has_physical) {
          for (int attempt = 0; attempt < 2 && !exclusive && outs; ++attempt) {
            const auto args = logic::exclusive_args(*outs, vname);
            if (args.empty() && logic::exclusive_ok(*outs, vname)) {
              exclusive = true;  // KWin 記得「有虛擬螢幕時」的排列，建好就已經是這樣：不必再讀一次
              break;
            }
            apply(args);
            outs = wait_outputs([&](const auto &o) {
              return logic::exclusive_ok(o, vname);
            },
                                1500ms);
            exclusive = outs && logic::exclusive_ok(*outs, vname);
          }
          if (!exclusive) {
            BOOST_LOG(warning) << "[VIPLE-VDISP] could not make the virtual output the only one: "sv << (outs ? describe(*outs) : "unknown"s);
            if (!outs) {
              return fail;
            }
          }
        }
        v = logic::find_output(*outs, vname);
        auto geo = v ? logic::virtual_geometry(*outs, vname) : std::nullopt;
        if (!v || !geo) {
          BOOST_LOG(warning) << "[VIPLE-VDISP] virtual output not enabled after arranging outputs"sv;
          return fail;
        }

        info_ = {};
        info_.node = node;
        info_.width = v->width;
        info_.height = v->height;
        info_.hz = v->hz;
        info_.geo = *geo;
        info_.exclusive = exclusive;
        info_.path = ph.path;
        info_.inplace = inplace;
        // §CLIENT-CURSOR：B 的 id==0 只有在這台是唯一啟用的輸出時才代表真的藏起來（見 misc.h）。
        info_.sole_output = logic::exclusive_ok(*outs, vname);
        BOOST_LOG(info) << "[VIPLE-VDISP] ready in "sv << ms_since(ph.t0) << " ms: node="sv << info_.node << ' '
                        << info_.width << 'x' << info_.height << '@' << info_.hz << " exclusive="sv << exclusive << " input offset="sv << geo->offset_x << ',' << geo->offset_y
                        << " desktop="sv << geo->env_width << 'x' << geo->env_height << " zkde v"sv << (conn_ ? conn_->version() : 0);
        // §LINUX-VDISP-FALLBACK：各步驟做完時距開始幾毫秒。逾時的上限只管「等 created」那一段，要看的是 created-wait，不是上面的 ready in。
        BOOST_LOG(info) << "[VIPLE-VDISP] setup phases (ms since start): outputs-read="sv << ph.before << " created="sv << ph.created << " listed="sv << ph.listed << " mode="sv << ph.mode
                        << " exclusive="sv << ms_since(ph.t0) << "; created-wait="sv << ph.created_ms << " ms over "sv << ph.creates << " create(s), limit "sv << ph.limit_ms
                        << " ms (slowest of last "sv << create_hist_.count << ": "sv << create_hist_.slowest() << " ms), attempt "sv << (ph.attempt + 1) << '/' << policy::k_create_attempts
                        << "; path="sv << policy::to_string(ph.path) << " mode-set="sv << ph.mode_set;
        return create_result_e::created;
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
        active_pub_.store(false);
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
      policy::create_history_t create_hist_;  ///< 最近幾次等 created 的時間（mtx_ 保護）
      std::atomic<bool> active_pub_ {false};  ///< active_ 的複本，給不拿 mtx_ 的 active() 讀
      std::atomic<bool> stop_req_ {false};  ///< shutdown() 一進來就設（不等 mtx_）

      std::mutex fb_mtx_;  ///< 只保護 fallback_ 與 inplace_
      policy::fallback_t fallback_;
      policy::inplace_t inplace_;  ///< §KWIN-MODE-INPLACE：換模式不重建這條路還能不能用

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

  bool may_use_for_stream() {
    return config_allows() && probe_version() != 0;
  }

  std::shared_ptr<lease_t> acquire(int width, int height, double hz, bool allow_create, session_info_t &out_info, const std::function<bool()> &cancelled) {
    if (kscreen_doctor_path().empty()) {
      BOOST_LOG(warning) << "[VIPLE-VDISP] kscreen-doctor not found in PATH; virtual display disabled"sv;
      return nullptr;
    }
    return manager().acquire(width, height, hz, allow_create, out_info, cancelled);
  }

  bool active() {
    return manager().active();
  }

  bool can_attach_now(int width, int height, double hz, bool allow_create) {
    return manager().can_attach_now(width, height, hz, allow_create);
  }

  bool open_metadata_stream(meta_stream_t &out) {
    return manager().open_metadata_stream(out);
  }

  void close_metadata_stream(std::uint64_t generation) {
    manager().close_metadata_stream(generation);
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
        // 擷取端已經不要了（client 斷線）就不必在逾時後再建一次
        auto lease = acquire(width, height, hz, allow_create, info, [p]() {
          std::scoped_lock lk(p->mtx_);
          return p->cancelled_;
        });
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
    manager().note_failure();
  }

  void note_inplace_failure(const char *why) {
    manager().note_inplace_failure(why);
  }

  void note_success() {
    manager().note_success();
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
