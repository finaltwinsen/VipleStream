/**
 * @file src/platform/linux/vr_linux_game.cpp
 * @brief §VR-LINUX-GAME：Steam 開遊戲、認出與結束遊戲行程（見標頭）。
 */
#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif

// standard includes
#include "src/platform/linux/vr_linux_game.h"

#include "src/platform/linux/vr_linux_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <thread>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

// platform includes
#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_pidfd_open
  #define __NR_pidfd_open 434
#endif
#ifndef __NR_pidfd_send_signal
  #define __NR_pidfd_send_signal 424
#endif
#ifndef __NR_close_range
  #define __NR_close_range 436
#endif

extern char **environ;

namespace platf::linux_vr {
  namespace fs = std::filesystem;

  namespace {
    bool read_small(const fs::path &p, std::string *out, size_t max_bytes = 256u << 10) {
      std::ifstream in(p, std::ios::binary);
      if (!in) {
        return false;
      }
      std::string s;
      char buf[8192];
      while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        s.append(buf, (size_t) in.gcount());
        if (s.size() > max_bytes) {
          break;  // environ 超大：前面的部分也夠判斷了
        }
      }
      *out = std::move(s);
      return true;
    }

    std::string_view trim_comm(std::string_view c) {
      while (!c.empty() && (c.back() == '\n' || c.back() == ' ' || c.back() == '\0')) {
        c.remove_suffix(1);
      }
      return c;
    }

    bool in_list(std::string_view comm, std::initializer_list<std::string_view> names) {
      comm = trim_comm(comm);
      for (auto n : names) {
        // comm 最多 15 字元：名字比 15 長時比前 15 個
        if (comm == (n.size() > 15 ? n.substr(0, 15) : n)) {
          return true;
        }
      }
      return false;
    }

    /// status 的 "Uid:" 第一欄（real uid）與 "PPid:"；讀不到回 false
    bool parse_status(const std::string &status, uid_t *uid, pid_t *ppid) {
      const size_t u = status.find("\nUid:");
      if (u == std::string::npos) {
        return false;
      }
      *uid = (uid_t) std::strtoul(status.c_str() + u + 5, nullptr, 10);
      const size_t p = status.find("\nPPid:");
      *ppid = p == std::string::npos ? 0 : (pid_t) std::strtol(status.c_str() + p + 6, nullptr, 10);
      return true;
    }

    /// 這個 pid（在 proc_root 下）現在是不是這款遊戲的行程
    bool examine(const fs::path &dir, uid_t uid, uint32_t appid, game_proc_t *out) {
      std::string status;
      uid_t puid = (uid_t) -1;
      pid_t ppid = 0;
      if (!read_small(dir / "status", &status) || !parse_status(status, &puid, &ppid) || puid != uid) {
        return false;
      }
      std::string env;
      if (!read_small(dir / "environ", &env) || !environ_has_appid(env, appid)) {
        return false;
      }
      std::string comm;
      read_small(dir / "comm", &comm);
      if (is_steam_client_comm(comm)) {
        return false;
      }
      out->ppid = ppid;
      out->comm = std::string(trim_comm(comm));
      out->supervisor = is_launch_supervisor_comm(comm);
      return true;
    }

    /// 用 pidfd 鎖住 pid、重新核對還是這款遊戲的行程，才送訊號（PID 被重用時不會打到別人）
    bool signal_verified(pid_t pid, uid_t uid, uint32_t appid, int sig) {
      const int fd = (int) ::syscall(__NR_pidfd_open, pid, 0);
      const int open_err = fd < 0 ? errno : 0;
      game_proc_t g;
      if (!examine(fs::path("/proc") / std::to_string(pid), uid, appid, &g)) {
        if (fd >= 0) {
          ::close(fd);
        }
        return false;
      }
      if (fd >= 0) {
        const long r = ::syscall(__NR_pidfd_send_signal, fd, sig, nullptr, 0);
        ::close(fd);
        return r == 0;
      }
      if (open_err == ENOSYS) {
        // 核心太舊（< 5.3）沒有 pidfd：核對與送訊號之間有很短的空檔，只能接受
        return ::kill(pid, sig) == 0;
      }
      return false;  // ESRCH：已經結束
    }
  }  // namespace

  bool environ_has_appid(std::string_view blob, uint32_t appid) {
    if (appid == 0) {
      return false;
    }
    const std::string want = "SteamAppId=" + std::to_string(appid);
    size_t pos = 0;
    while (pos < blob.size()) {
      size_t end = blob.find('\0', pos);
      if (end == std::string_view::npos) {
        end = blob.size();
      }
      if (blob.substr(pos, end - pos) == want) {
        return true;
      }
      pos = end + 1;
    }
    return false;
  }

  bool is_steam_client_comm(std::string_view comm) {
    return in_list(comm, {"steam", "steam.sh", "steamwebhelper", "steamerrorreporter", "steam-runtime-launcher-service", "steam-runtime-check-requirements"});
  }

  bool is_launch_supervisor_comm(std::string_view comm) {
    return in_list(comm, {"reaper", "pressure-vessel-wrap", "pressure-vessel-adverb", "pv-adverb", "bwrap", "srt-bwrap", "steam-launch-wrapper", "_v2-entry-point", "srt-logger"});
  }

  std::vector<game_proc_t> find_game_processes(const fs::path &proc_root, uid_t uid, uint32_t appid, pid_t self_pid) {
    std::vector<game_proc_t> out;
    if (appid == 0) {
      return out;
    }
    std::error_code ec;
    for (auto it = fs::directory_iterator(proc_root, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (name.empty() || name.size() > 10 || name.find_first_not_of("0123456789") != std::string::npos) {
        continue;
      }
      const pid_t pid = (pid_t) std::strtol(name.c_str(), nullptr, 10);
      if (pid <= 0 || pid == self_pid) {
        continue;
      }
      game_proc_t g;
      g.pid = pid;
      if (examine(it->path(), uid, appid, &g)) {
        out.push_back(std::move(g));
      }
    }
    std::sort(out.begin(), out.end(), [](const game_proc_t &a, const game_proc_t &b) {
      return a.pid < b.pid;
    });
    return out;
  }

  std::vector<game_proc_t> find_game_processes(uint32_t appid) {
    return find_game_processes("/proc", ::getuid(), appid, ::getpid());
  }

  std::string describe_procs(const std::vector<game_proc_t> &procs, size_t max) {
    std::string s;
    for (size_t i = 0; i < procs.size() && i < max; ++i) {
      if (!s.empty()) {
        s += ' ';
      }
      s += procs[i].comm + "(" + std::to_string(procs[i].pid) + ")";
    }
    if (procs.size() > max) {
      s += " +" + std::to_string(procs.size() - max);
    }
    return s;
  }

  std::vector<pid_t> first_round_targets(const std::vector<game_proc_t> &procs) {
    std::vector<pid_t> out;
    for (const auto &p : procs) {
      if (!p.supervisor) {
        out.push_back(p.pid);
      }
    }
    if (out.empty()) {
      for (const auto &p : procs) {
        out.push_back(p.pid);
      }
    }
    return out;
  }

  terminate_result_t terminate_game(uint32_t appid, std::chrono::milliseconds grace, std::chrono::milliseconds kill_wait) {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const uid_t uid = ::getuid();
    terminate_result_t r;
    auto procs = find_game_processes(appid);
    r.found = procs.size();
    if (procs.empty()) {
      return r;
    }
    BOOST_LOG(info) << "[VIPLE-VR-ORCH] stop: ending appid=" << appid << " processes: " << describe_procs(procs);
    std::vector<pid_t> termed_pids;
    // 等到全部結束或 limit。until_game_gone：遊戲本體走完、只剩要外殼去收的服務行程時提早回 true（only_wine_services_left）
    auto wait_gone = [&](std::chrono::milliseconds limit, bool until_game_gone) {
      const auto end = clock::now() + limit;
      std::optional<clock::time_point> services_since;
      for (;;) {
        procs = find_game_processes(appid);
        const auto now = clock::now();
        if (procs.empty() || now >= end) {
          return false;
        }
        if (until_game_gone) {
          if (!only_wine_services_left(procs, termed_pids)) {
            services_since.reset();
          } else if (!services_since) {
            services_since = now;
          } else if (now - *services_since >= k_wine_services_settle) {
            return true;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    };
    const auto ms_since_start = [&] {
      return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
    };
    auto term_round = [&](bool everyone) {
      std::vector<pid_t> targets;
      if (everyone) {
        for (const auto &p : procs) {
          targets.push_back(p.pid);
        }
      } else {
        targets = first_round_targets(procs);
      }
      size_t sent = 0;
      for (pid_t pid : targets) {
        if (std::find(termed_pids.begin(), termed_pids.end(), pid) != termed_pids.end()) {
          continue;
        }
        termed_pids.push_back(pid);
        if (signal_verified(pid, uid, appid, SIGTERM)) {
          ++r.termed;
          ++sent;
        }
      }
      return sent;
    };
    term_round(false);
    const bool game_gone = wait_gone(grace, true);
    const auto first_round_ms = ms_since_start();
    // 第二輪（12-07 端到端 F7）：遊戲本體走完、或寬限期過了還在的，啟動外殼（Steam 的 reaper、pressure-vessel…）也送 SIGTERM，
    // 讓它們照自己的流程收掉底下的行程（Wine 的服務行程 winedevice.exe 不理 SIGTERM，要等外殼收；Steam 也才不會
    // 記成異常結束），還不走才 SIGKILL
    if (!procs.empty() && term_round(true) > 0) {
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] stop: " << (game_gone ? "the game itself has exited" : "still running after SIGTERM") << " (" << first_round_ms
                      << " ms), asked the launch wrappers to exit too: " << describe_procs(procs);
      wait_gone(std::min(grace, std::chrono::milliseconds(3000)), false);
    }
    if (!procs.empty()) {
      BOOST_LOG(warning) << "[VIPLE-VR-ORCH] stop: still running after SIGTERM (" << ms_since_start() << " ms): " << describe_procs(procs) << " - SIGKILL";
      for (const auto &p : procs) {
        if (signal_verified(p.pid, uid, appid, SIGKILL)) {
          ++r.killed;
        }
      }
      wait_gone(kill_wait, false);
    }
    r.remaining = procs;
    r.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0);
    return r;
  }

  // ── 開遊戲 ─────────────────────────────────────────────────────────

  bool has_graphical_session(const char *wayland_display, const char *display) {
    return (wayland_display && *wayland_display) || (display && *display);
  }

  fs::path find_in_path(std::string_view name, const char *path_env) {
    if (name.empty() || name.find('/') != std::string_view::npos || !path_env || !*path_env) {
      return {};
    }
    std::string_view rest(path_env);
    while (true) {
      const size_t colon = rest.find(':');
      const std::string_view dir = rest.substr(0, colon);
      if (!dir.empty() && dir.front() == '/') {
        const fs::path p = fs::path(std::string(dir)) / std::string(name);
        std::error_code ec;
        if (fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) {
          return p;
        }
      }
      if (colon == std::string_view::npos) {
        break;
      }
      rest.remove_prefix(colon + 1);
    }
    return {};
  }

  namespace {
    constexpr int k_still_running = 200;  ///< 中間行程的結束碼：孫行程 5 秒後還在跑（Steam 這時才啟動）

    /// 兩層 fork：中間行程 setsid、開孫行程 exec，最多等它 5 秒，把結束碼帶回來（孫行程還在跑就回 k_still_running，
    /// 留給 systemd 使用者管理員收）。fork 之後只用 async-signal-safe 的呼叫。回中間行程的結束碼；拿不到回 -1
    int spawn_detached(const std::vector<std::string> &args, std::string *err) {
      std::vector<char *> argv;
      for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
      }
      argv.push_back(nullptr);
      long max_fd = ::sysconf(_SC_OPEN_MAX);
      if (max_fd <= 0 || max_fd > 65536) {
        max_fd = 65536;
      }
      const pid_t mid = ::fork();
      if (mid < 0) {
        *err = std::string("fork: ") + std::strerror(errno);
        return -1;
      }
      if (mid == 0) {
        ::setsid();
        const int null_fd = ::open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
          ::dup2(null_fd, 0);
          ::dup2(null_fd, 1);
          ::dup2(null_fd, 2);
        }
        // server 的 socket（含監聽埠）不可以留給 Steam：Steam 若因此第一次啟動，server 重啟後會綁不回自己的埠
        if (::syscall(__NR_close_range, 3u, ~0u, 0u) != 0) {
          for (long fd = 3; fd < max_fd; ++fd) {
            ::close((int) fd);
          }
        }
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        for (int s : {SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
          ::sigaction(s, &dfl, nullptr);
        }
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        const pid_t g = ::fork();
        if (g < 0) {
          ::_exit(197);
        }
        if (g == 0) {
          ::execve(argv[0], argv.data(), environ);
          ::_exit(127);
        }
        for (int i = 0; i < 100; ++i) {
          int st = 0;
          const pid_t w = ::waitpid(g, &st, WNOHANG);
          if (w == g) {
            if (WIFEXITED(st)) {
              ::_exit(WEXITSTATUS(st) < 199 ? WEXITSTATUS(st) : 199);
            }
            ::_exit(198);  // 被訊號結束
          }
          const struct timespec ts {0, 50 * 1000 * 1000};
          ::nanosleep(&ts, nullptr);
        }
        ::_exit(k_still_running);
      }
      int st = 0;
      pid_t w;
      do {
        w = ::waitpid(mid, &st, 0);
      } while (w < 0 && errno == EINTR);
      if (w != mid) {
        // proc_t 的 waitpid(-1) 收走了（或 SIGCHLD 被忽略）：拿不到結束碼
        *err = "launcher status unavailable";
        return -1;
      }
      return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }
  }  // namespace

  launch_result_t launch_steam_url(const fs::path &steam_exe, const std::string &url) {
    launch_result_t r;
    const char *path_env = std::getenv("PATH");
    // systemd 服務才有 INVOCATION_ID：Steam 若因這一次才啟動，不可以落在 server 的 cgroup（server 重啟會把它一起收掉）
    const fs::path systemd_run = std::getenv("INVOCATION_ID") ? find_in_path("systemd-run", path_env) : fs::path();
    auto run = [&](bool via_systemd) {
      std::vector<std::string> args;
      if (via_systemd) {
        args = {systemd_run.string(), "--user", "--scope", "--quiet", "--collect", "--", steam_exe.string(), url};
      } else {
        args = {steam_exe.string(), url};
      }
      std::string err;
      const int code = spawn_detached(args, &err);
      r.how = via_systemd ? "systemd-run" : "direct";
      if (code == k_still_running) {
        r.ok = true;
        r.detail = "launcher still running after 5 s (Steam was starting)";
      } else if (code == 0) {
        r.ok = true;
        r.detail = "launcher exited 0";
      } else if (code < 0) {
        // fork 失敗＝沒送出；拿不到結束碼（被別處的 waitpid 收走）＝已經送出，當成功
        r.ok = err.rfind("fork:", 0) != 0;
        r.detail = err.empty() ? std::string("unknown") : err;
      } else {
        r.ok = false;
        r.detail = code == 127 ? std::string("exec failed (exit 127)") : "launcher exited " + std::to_string(code);
      }
    };
    if (!systemd_run.empty()) {
      run(true);
      if (r.ok) {
        return r;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-ORCH] launch via systemd-run failed (" << r.detail << "); starting steam directly";
    }
    run(false);
    return r;
  }

  // ── 等 runtime 逾時的判斷 ───────────────────────────────────────────

  wait_fail_e classify_wait_failure(bool game_seen, bool running_now, bool pre_running, bool guarded) {
    if (pre_running && running_now) {
      return wait_fail_e::game_was_running;
    }
    if (!game_seen && !pre_running) {
      return wait_fail_e::host_action_required;
    }
    if (!running_now) {
      return wait_fail_e::game_exited;
    }
    if (!guarded) {
      return wait_fail_e::guard_not_switched;
    }
    return wait_fail_e::runtime_not_connected;
  }

  uint16_t wait_failure_code(wait_fail_e f) {
    switch (f) {
      case wait_fail_e::host_action_required:
        return VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED;
      case wait_fail_e::game_exited:
        return VIPLE_VR_STATE_CODE_GAME_CRASHED;
      case wait_fail_e::game_was_running:
        return VIPLE_VR_STATE_CODE_VR_APP_RUNNING;
      case wait_fail_e::guard_not_switched:
        return VIPLE_VR_STATE_CODE_GUARD_FAILED;
      case wait_fail_e::runtime_not_connected:
        return VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE;
    }
    return VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE;
  }

  const char *wait_failure_name(wait_fail_e f) {
    switch (f) {
      case wait_fail_e::host_action_required:
        return "the game did not connect within 90 s";
      case wait_fail_e::game_exited:
        return "the game exited before its VR runtime connected";
      case wait_fail_e::game_was_running:
        return "the game was already running before this session and its VR runtime did not reconnect";
      case wait_fail_e::guard_not_switched:
        return "the game is running but the OpenXR/OpenVR settings were not switched to VipleStream";
      case wait_fail_e::runtime_not_connected:
        return "the game opened but did not enter VR; it may need to be operated on the host desktop first";
    }
    return "?";
  }

}  // namespace platf::linux_vr
