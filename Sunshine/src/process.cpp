/**
 * @file src/process.cpp
 * @brief Definitions for the startup and shutdown of the apps started by a streaming Session.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/crc.hpp>
#include <boost/filesystem.hpp>
#include <boost/program_options/parsers.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/token_functions.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>

// local includes
#include "config.h"
#include "crypto.h"
#include "display_device.h"
#include "file_transfer.h"
#include "globals.h"
#include "loggable_command.h"
#include "logging.h"
#include "platform/common.h"
#include "src/utf_utils.h"
#include "process.h"
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif
#if defined(__linux__)
  #include "src/platform/linux/vr_linux_game.h"  // §VR-LINUX-STEAM：找 Steam 執行檔、啟動、找行程
  #include "src/platform/linux/vr_linux_steam.h"  // §VR-LINUX-STEAM
#endif
#include "vr/vr_netbench.h"
#include "vr/vr_bridge.h"
#include "vr/vr_compat_host.h"  // §VR-COMPAT：buildid 快取
#include "vr/vr_game_exit.h"
#include "vr/vr_orchestrator.h"
#include "vr/vr_padmode.h"
#include "vr/vr_platform.h"
#include "vr/vr_shortcuts.h"
#include "vr/vr_list_fresh.h"
#include "vr/vr_storecats.h"
#include "app_release_policy.h"
#include "steam_relaunch.h"
#include "system_tray.h"
#include "utility.h"

#ifdef _WIN32
  #include "platform/windows/steam_scanner.h"
  #include "platform/windows/console_session.h"
  #include "platform/windows/misc.h"
  // from_utf8() string conversion function
  #include "platform/windows/utf_utils.h"

  // _SH constants for _wfsopen()
  #include <share.h>

  // CreateToolhelp32Snapshot：§STEAM-QUIT 找遊戲的程式
  #include <tlhelp32.h>

  // RegOpenKeyExW / RegEnumKeyExW for the Steam-game-exit watchdog —
  // we read RunningAppID from HKEY_USERS\<active SID>\... because
  // Sunshine runs as LocalSystem and HKCU points to the SYSTEM hive
  // (no Steam keys there).
  #include <windows.h>
  // §REVIEW-1111：steam_user_sid()
  #include <sddl.h>
  #include <wtsapi32.h>
#endif

namespace proc {
  using namespace std::literals;
  namespace pt = boost::property_tree;

  proc_t proc;

  // Definition for the static atomic generation counter declared in
  // process.h — see comment there explaining why this is static.
  std::atomic<uint64_t> proc_t::_steam_watchdog_gen {0};

  // §M.1.f.2 idle reconcile (2026-05-14) — see process.h.  Static for
  // the same reason _steam_watchdog_gen is: std::mutex / std::atomic
  // aren't move-constructible and proc_t needs default move ops.
  std::mutex proc_t::_owner_mutex;
  std::recursive_mutex proc_t::_state_mutex;  // §REVIEW-1103
  std::mutex proc_t::_apps_mutex;  // §APPS-LOCK
  std::atomic<int> proc_t::_running_cache {0};  // §REVIEW-1103
  std::mutex proc_t::_app_snap_mutex;  // §REVIEW-1213 M15

  // §REVIEW-1213 M15：呼叫端持有 _state_mutex（或在建構、整個換掉之後）。只複製，持有快照鎖時不拿別的鎖。
  void proc_t::publish_app_snap_() {
    app_snap_t s;
    s.app_id = _app_id;
    s.name = _app.name;
    s.source = _app.source;
    s.steam_install_dir = _app.steam_install_dir;
    s.steam_app_id = _app.steam_app_id;
    s.launch_wall = _app_launch_wall;
    std::lock_guard lk(_app_snap_mutex);
    _app_snap = std::move(s);
  }

  proc_t::app_snap_t proc_t::app_snap_() const {
    std::lock_guard lk(_app_snap_mutex);
    return _app_snap;
  }
  std::atomic<uint64_t> proc_t::_idle_watchdog_gen {0};

  class deinit_t: public platf::deinit_t {
  public:
    ~deinit_t() {
      proc.terminate();
    }
  };

  std::unique_ptr<platf::deinit_t> init() {
    return std::make_unique<deinit_t>();
  }

  void terminate_process_group(boost::process::v1::child &proc, boost::process::v1::group &group, std::chrono::seconds exit_timeout) {
    if (group.valid() && platf::process_group_running((std::uintptr_t) group.native_handle())) {
      if (exit_timeout.count() > 0) {
        // Request processes in the group to exit gracefully
        if (platf::request_process_group_exit((std::uintptr_t) group.native_handle())) {
          // If the request was successful, wait for a little while for them to exit.
          BOOST_LOG(info) << "Successfully requested the app to exit. Waiting up to "sv << exit_timeout.count() << " seconds for it to close."sv;

          // group::wait_for() and similar functions are broken and deprecated, so we use a simple polling loop
          // §PERF-1113：原本 1 秒看一次，app 100 ms 就關了也要等滿 1 秒（Linux 要多一輪回收 zombie，
          // 平均 1.5 秒），下一個 /launch 整段卡在這裡。改成期限＋50 ms 輪詢，等待上限不變。
          // 逾時與否只看「最後一次輪詢」的結果：Linux／macOS 的 process_group_running 是
          // waitpid(WNOHANG)，回收 zombie 的那一次也回 true，迴圈外再問一次會把結果弄反。
          const auto wait_start = std::chrono::steady_clock::now();
          const auto deadline = wait_start + exit_timeout;
          bool still_running = true;
          while ((still_running =platf::process_group_running((std::uintptr_t) group.native_handle()))) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
              break;
            }
            const std::chrono::steady_clock::duration remaining = deadline - now;
            const std::chrono::steady_clock::duration step = 50ms;
            std::this_thread::sleep_for(remaining < step ? remaining : step);
          }
          const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wait_start).count();

          if (still_running) {
            BOOST_LOG(warning) << "App did not fully exit within the timeout. Terminating the app's remaining processes."sv;
          } else {
            BOOST_LOG(info) << "All app processes have successfully exited."sv;
          }
          BOOST_LOG(info) << "[VIPLE-PROC-EXIT] waited="sv << waited_ms << "ms timeout="sv << exit_timeout.count()
                          << "s exited="sv << (still_running ? 0 : 1);
        } else {
          BOOST_LOG(info) << "App did not respond to a graceful termination request. Forcefully terminating the app's processes."sv;
        }
      } else {
        BOOST_LOG(info) << "No graceful exit timeout was specified for this app. Forcefully terminating the app's processes."sv;
      }

      // We always call terminate() even if we waited successfully for all processes above.
      // This ensures the process group state is consistent with the OS in boost.
      std::error_code ec;
      group.terminate(ec);
      group.detach();
    }

    if (proc.valid()) {
      // avoid zombie process
      proc.detach();
    }
  }

  namespace {
    /// §REVIEW-1224 S4v-2：使用者設定的指令只在 debug 等級寫完整內容與工作目錄；info 只留程式名稱與其餘長度
    void log_command(std::string_view what, const std::string &cmd, const boost::filesystem::path &working_dir) {
      BOOST_LOG(info) << what << '[' << loggable::command(cmd) << ']';
      BOOST_LOG(debug) << what << '[' << cmd << "] in ["sv << working_dir << ']';
    }
  }  // namespace

  boost::filesystem::path find_working_directory(const std::string &cmd, boost::process::v1::environment &env) {
    // Parse the raw command string into parts to get the actual command portion
    std::vector<std::string> parts;
    try {
#ifdef _WIN32
      parts = boost::program_options::split_winmain(cmd);
#else
      parts = boost::program_options::split_unix(cmd);
#endif
    } catch (boost::escaped_list_error &err) {
      BOOST_LOG(error) << "Boost failed to parse command ["sv << loggable::command(cmd) << "] because " << err.what();
      return boost::filesystem::path();
    }
    if (parts.empty()) {
      BOOST_LOG(error) << "Unable to parse command: "sv << loggable::command(cmd);
      return boost::filesystem::path();
    }

    BOOST_LOG(debug) << "Parsed target ["sv << parts.at(0) << "] from command ["sv << cmd << ']';

    // If the target is a URL, don't parse any further here
    if (parts.at(0).find("://") != std::string::npos) {
      return boost::filesystem::path();
    }

    // If the cmd path is not an absolute path, resolve it using our PATH variable
    boost::filesystem::path cmd_path(parts.at(0));
    if (!cmd_path.is_absolute()) {
#ifndef _WIN32
      // §REVIEW-1223 U1（上游 Sunshine d7e5fe00）：預設的搜尋清單會用 std::locale("") 讀環境，LC_* 指到沒安裝的語系時會丟例外；
      // 改用要交給子行程的 PATH
      if (const auto path_var = env.find("PATH"); path_var != env.end()) {
        const auto path_entries = path_var->to_vector();
        const std::vector<boost::filesystem::path> search_dirs {path_entries.begin(), path_entries.end()};
        cmd_path = boost::process::v1::search_path(parts.at(0), search_dirs);
      } else
#endif
      {
        cmd_path = boost::process::v1::search_path(parts.at(0));
      }
      if (cmd_path.empty()) {
        BOOST_LOG(error) << "Unable to find executable ["sv << loggable::program(parts.at(0)) << "]. Is it in your PATH?"sv;
        return boost::filesystem::path();
      }
    }

    BOOST_LOG(debug) << "Resolved target ["sv << parts.at(0) << "] to path ["sv << cmd_path << ']';

    // Now that we have a complete path, we can just use parent_path()
    return cmd_path.parent_path();
  }

#ifdef _WIN32
  // Read Steam's "what app is currently running" indicator from any
  // user hive. Steam writes RunningAppID (REG_DWORD) to
  // HKCU\Software\Valve\Steam — but Sunshine runs as a service under
  // LocalSystem so its own HKCU hive has no Steam keys. We have to
  // walk HKEY_USERS, look at each loaded user hive, and find the one
  // that has Software\Valve\Steam set up.
  //
  // Returns the AppID (0 if no game is running, or no Steam hive
  // found at all). Cheap enough to call every second — under normal
  // conditions there are 3-6 user hives loaded and each lookup is a
  // single registry read.
  // §REVIEW-1111：目前登入（主控台）使用者的 SID 字串。HKEY_USERS 底下可能同時有好幾個使用者的 hive
  // （快速切換使用者、服務帳號），原本「掃到第一個有值的」會採到別人的：別人的 Running=0 讓活著的遊戲 15 秒後被收掉，
  // 別人的 Running=1 讓結束的遊戲永遠不收。拿不到（沒有人登入）時回空字串，呼叫端照舊掃全部。
  std::wstring steam_user_sid() {
    HANDLE tok = nullptr;
    const DWORD sess = WTSGetActiveConsoleSessionId();
    if (sess == 0xFFFFFFFF || !WTSQueryUserToken(sess, &tok)) {
      // 不是以服務執行（沒有 SE_TCB）：用自己的
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        return {};
      }
    }
    std::wstring out;
    BYTE buf[256];
    DWORD len = 0;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &len)) {
      LPWSTR str = nullptr;
      if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buf)->User.Sid, &str) && str) {
        out = str;
        LocalFree(str);
      }
    }
    CloseHandle(tok);
    if (out == L"S-1-5-18" || out == L"S-1-5-19" || out == L"S-1-5-20") {
      out.clear();  // 服務帳號自己沒有 Steam
    }
    return out;
  }

  uint32_t read_steam_running_app_id() {
    const std::wstring only_sid = steam_user_sid();
    HKEY users_root = nullptr;
    if (RegOpenKeyExW(HKEY_USERS, nullptr, 0, KEY_ENUMERATE_SUB_KEYS | KEY_READ, &users_root) != ERROR_SUCCESS) {
      return 0;
    }
    auto root_guard = util::fail_guard([&]() {
      RegCloseKey(users_root);
    });

    uint32_t running = 0;
    for (DWORD i = 0; running == 0; ++i) {
      wchar_t sid_name[256];
      DWORD   sid_len = 256;
      auto rc = RegEnumKeyExW(users_root, i, sid_name, &sid_len, nullptr, nullptr, nullptr, nullptr);
      if (rc != ERROR_SUCCESS) {
        break;  // ERROR_NO_MORE_ITEMS or other — done enumerating
      }
      // Skip the per-user "_Classes" sub-hives — they aren't user hives.
      if (wcsstr(sid_name, L"_Classes")) {
        continue;
      }
      if (!only_sid.empty() && _wcsicmp(sid_name, only_sid.c_str()) != 0) {
        continue;
      }

      std::wstring path = std::wstring(sid_name) + L"\\Software\\Valve\\Steam";
      HKEY steam_key = nullptr;
      if (RegOpenKeyExW(users_root, path.c_str(), 0, KEY_READ, &steam_key) != ERROR_SUCCESS) {
        continue;
      }

      DWORD value = 0;
      DWORD value_size = sizeof(value);
      DWORD value_type = 0;
      if (RegQueryValueExW(steam_key, L"RunningAppID", nullptr, &value_type,
                           reinterpret_cast<BYTE *>(&value), &value_size) == ERROR_SUCCESS &&
          value_type == REG_DWORD && value != 0) {
        running = value;
      }
      RegCloseKey(steam_key);
    }
    return running;
  }

  // §STEAM-WATCHDOG-RUNNING（2026-10-23）：Steam 對每個 app 另外記 Apps\<AppID>\Running（REG_DWORD，執行中＝1）。
  // RunningAppID 只是「Steam 當下認為的目前遊戲」，旁邊的程式進出就會跳：頭盔實測上一場 Eleven Table Tennis 殘留的
  // UnityCrashHandler64.exe 結束時，RunningAppID 從剑途跳成 250820（SteamVR），剑途其實還在跑，監看器卻把串流收掉；
  // 沒有遊戲時 RunningAppID 也會停在舊值。所以判斷遊戲有沒有在跑以這個旗標為準。
  // 回傳 1＝執行中、0＝沒在跑、-1＝找不到這個 app 的鍵（舊版 Steam 等；呼叫端退回只看 RunningAppID）
  int read_steam_app_running(uint32_t app_id) {
    const std::wstring only_sid = steam_user_sid();
    HKEY users_root = nullptr;
    if (RegOpenKeyExW(HKEY_USERS, nullptr, 0, KEY_ENUMERATE_SUB_KEYS | KEY_READ, &users_root) != ERROR_SUCCESS) {
      return -1;
    }
    auto root_guard = util::fail_guard([&]() {
      RegCloseKey(users_root);
    });

    int result = -1;
    for (DWORD i = 0; result != 1; ++i) {
      wchar_t sid_name[256];
      DWORD sid_len = 256;
      if (RegEnumKeyExW(users_root, i, sid_name, &sid_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
        break;
      }
      if (wcsstr(sid_name, L"_Classes")) {
        continue;
      }
      if (!only_sid.empty() && _wcsicmp(sid_name, only_sid.c_str()) != 0) {
        continue;
      }
      const std::wstring path = std::wstring(sid_name) + L"\\Software\\Valve\\Steam\\Apps\\" + std::to_wstring(app_id);
      HKEY app_key = nullptr;
      if (RegOpenKeyExW(users_root, path.c_str(), 0, KEY_READ, &app_key) != ERROR_SUCCESS) {
        continue;
      }
      DWORD value = 0;
      DWORD value_size = sizeof(value);
      DWORD value_type = 0;
      if (RegQueryValueExW(app_key, L"Running", nullptr, &value_type, reinterpret_cast<BYTE *>(&value), &value_size) == ERROR_SUCCESS &&
          value_type == REG_DWORD) {
        result = value != 0 ? 1 : 0;
      }
      RegCloseKey(app_key);
    }
    return result;
  }

#endif  // _WIN32

  // §STEAM-RELAUNCH：正在關閉的 Steam 遊戲（見 steam_relaunch.h）。故意不解構：關閉流程與看門狗都是 detached 執行緒，
  // 行程結束、靜態物件解構的時候可能還在用。
  static steam_closing_t &steam_closing() {
    static auto &closing = *new steam_closing_t;
    return closing;
  }

#if defined(_WIN32) || defined(__linux__)
  // §STEAM-QUIT-EARLY：最近一次送出的啟動要求（見 steam_relaunch.h）。不解構的理由同上
  static steam_launch_mark_t &steam_launches() {
    static auto &launches = *new steam_launch_mark_t;
    return launches;
  }
#endif

  /// 不是數字就回 0（0 不會有紀錄）
  static uint32_t parse_steam_app_id(const std::string &steam_app_id) {
    try {
      return static_cast<uint32_t>(std::stoul(steam_app_id));
    } catch (const std::exception &) {
      return 0;
    }
  }

  bool steam_game_closing(const std::string &steam_app_id) {
#ifdef _WIN32
    const uint32_t app_id = parse_steam_app_id(steam_app_id);
    const auto now = std::chrono::steady_clock::now();
    return steam_closing().closing(app_id, now) ||
           (steam_closing().flag_may_be_old(app_id, now) && read_steam_app_running(app_id) == 1);
#else
    (void) steam_app_id;
    return false;
#endif
  }

#if defined(__linux__)
  namespace {
    // §VR-LINUX-STEAM：這一場啟動前就在跑的遊戲行程（使用者自己開的那一份）。看門狗在呼叫 launch_steam_url() 前記下，
    // quit_steam_game() 在自己的執行緒跑之前先複製出來；兩邊都經過這把鎖，detached 執行緒不讀 _app。
    struct linux_steam_before_t {
      bool recorded = false;
      uint32_t app_id = 0;
      std::vector<platf::linux_vr::game_proc_t> procs;
    };
    std::mutex g_linux_steam_before_mtx;
    linux_steam_before_t g_linux_steam_before;

    bool record_linux_steam_before(uint32_t app_id, uint64_t my_gen, const std::atomic<uint64_t> &gen_counter,
      std::vector<platf::linux_vr::game_proc_t> procs) {
      std::lock_guard lk(g_linux_steam_before_mtx);
      if (gen_counter.load() != my_gen) {
        return false;  // 已經被新的啟動或結束取代，不要蓋掉新的紀錄
      }
      g_linux_steam_before = {true, app_id, std::move(procs)};
      return true;
    }

    bool copy_linux_steam_before(uint32_t app_id, std::vector<platf::linux_vr::game_proc_t> *out) {
      std::lock_guard lk(g_linux_steam_before_mtx);
      if (!g_linux_steam_before.recorded || g_linux_steam_before.app_id != app_id) {
        return false;
      }
      *out = g_linux_steam_before.procs;
      return true;
    }

    void clear_linux_steam_before() {
      std::lock_guard lk(g_linux_steam_before_mtx);
      g_linux_steam_before = {};
    }
  }  // namespace
#endif

  // VipleStream H Phase 2.4: when the Steam game we launched exits,
  // tear down the streaming session instead of falling back to the
  // host desktop. Same teardown the /cancel HTTP endpoint does.
  //
  // Implementation notes:
  //   - The watchdog runs as a *detached* thread. We never join it.
  //     Cancellation is via the generation counter: each new launch
  //     bumps it, the watchdog checks at every poll iteration and
  //     bails on mismatch. This avoids deadlock when proc.terminate()
  //     itself is what's calling stop_steam_watchdog_().
  //   - Phase A (waiting for game to start) times out at 5 min — if
  //     RunningAppID never matches, the user probably cancelled the
  //     launch in Steam UI or owned-but-not-installed dialog.
  //   - Phase B (waiting for game to exit) has no timeout — games
  //     can run for hours.
  //   - §STEAM-RELAUNCH：launch_later＝同一款遊戲上一次的還沒關完，execute() 沒有跑啟動指令，
  //     由這條執行緒在它關完之後跑（見 execute()）。
  void proc_t::start_steam_watchdog_(uint32_t app_id, bool launch_later) {
#ifdef _WIN32
    // Bump generation; any watchdog still running for the previous
    // launch will see the mismatch and exit at its next poll tick.
    uint64_t my_gen = ++_steam_watchdog_gen;

    std::function<void()> launch;
    if (launch_later) {
      launch = [cmd = _app.cmd, elevated = _app.elevated, env = _env]() {
        boost::filesystem::path working_dir;  // steam:// 網址沒有工作目錄（同 find_working_directory()）
        std::error_code ec;
        log_command("Executing: "sv, cmd, working_dir);
        auto child = platf::run_command(elevated, true, cmd, working_dir, env, nullptr, ec, nullptr);
        if (ec) {
          BOOST_LOG(warning) << "Couldn't run ["sv << loggable::command(cmd) << "]: System: "sv << utf_utils::errmsg(ec);
        } else {
          child.detach();
        }
      };
    }

    // Capture `this` so we can read `_steam_watchdog_gen` directly.
    // `proc` is a global singleton with static lifetime so the
    // capture is safe even though the thread is detached and may
    // outlive any call frame.
    std::thread([this, app_id, my_gen, launch = std::move(launch), vr_launch_pending = _vr_pcvr, vr_win_runtime = _vr_win_runtime]() mutable {
      // 250 ms poll: balances "snappy detection of game exit" against
      // CPU cost (registry read is ~µs but we only need sub-second
      // detection). Shorter = less time the host desktop is visible
      // to the client between game-window-closes and stream-disconnect.
      const auto poll_interval = std::chrono::milliseconds(250);
      const auto watch_t0 = std::chrono::steady_clock::now();
      const auto start_deadline = watch_t0 + std::chrono::minutes(5);

      BOOST_LOG(info) << "[steam-watchdog "sv << app_id << "] started, waiting for game to launch"sv;

      // §STEAM-WATCHDOG-RUNNING：遊戲結束要「這個 app 的 Running 旗標是 0、而且 RunningAppID 也不是它」連續這麼久
      // （VR 遊戲啟動時 Steam 會在 SteamVR 與遊戲之間切換；找不到旗標的鍵時退回只看 RunningAppID）
      constexpr int k_exit_polls = 12;  // 12 × 250 ms ＝ 3 秒
      // §REVIEW-1103：沒有遊戲時 RunningAppID 會停在舊值（上面註解），只靠 AND 會永遠等不到結束。
      // Running 旗標讀得到而且是 0、RunningAppID 卻還停在這個 app，持續 15 秒也視為結束
      // （比 3 秒長，避開 VR 遊戲啟動時 SteamVR／遊戲之間切換的空檔）。
      constexpr int k_stale_exit_polls = 60;  // 60 × 250 ms ＝ 15 秒
      bool game_started = false;
      int gone_polls = 0;
      int stale_polls = 0;
      uint32_t ignored_running_id = 0;
      bool quit_game_too = false;  // §VR-GAME-STUCK
#if VIPLE_VR_BRIDGE_HAS_ABI
      // §VR-EXIT-FAST：追蹤中的遊戲行程（SteamVR 的場景程式）
      constexpr int k_vr_dead_polls = 2;  // 結束後再確認一次（250 ms），讓 SteamVR 有時間回報接手的行程
      HANDLE vr_game = nullptr;
      uint32_t vr_game_pid = 0;
      uint32_t vr_seen_pid = 0;
      int vr_dead_polls = 0;
      // §VR-GAME-STUCK：遊戲離開 VR（場景程式變 0）而行程還活著的時刻，與最近一窗的 CPU 用量
      std::optional<std::chrono::steady_clock::time_point> vr_left_at;
      std::chrono::steady_clock::time_point vr_cpu_win_t0 {};
      int64_t vr_cpu_win_ms0 = -1;
      double vr_recent_cpu_ms = -1.0;
      const auto vr_game_cpu_ms = [&vr_game]() -> int64_t {
        FILETIME created, exited, kernel, user;
        if (!vr_game || !GetProcessTimes(vr_game, &created, &exited, &kernel, &user)) {
          return -1;
        }
        const auto ticks = [](const FILETIME &f) {
          return (int64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime;
        };
        return (ticks(kernel) + ticks(user)) / 10000;  // 100 ns → ms
      };
      auto vr_game_close = util::fail_guard([&vr_game]() {
        if (vr_game) {
          CloseHandle(vr_game);
        }
      });
#endif
      while (_steam_watchdog_gen.load() == my_gen) {
        if (launch && !steam_closing().closing(app_id, std::chrono::steady_clock::now())) {
          // 和 execute()／terminate() 同一把鎖：拿到之後世代沒變，才代表這一場還在（沒有被結束、也沒有被新的一場取代）
          std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
          if (_steam_watchdog_gen.load() != my_gen) {
            break;
          }
          BOOST_LOG(info) << "[VIPLE-STEAM-RELAUNCH] app="sv << app_id << ": the previous run has closed - starting the game now (waited "sv
                          << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - watch_t0).count() << " ms)"sv;
          launch();
          launch = nullptr;
          steam_launches().issued(app_id, std::chrono::steady_clock::now());  // §STEAM-QUIT-EARLY
        }

        const uint32_t cur = read_steam_running_app_id();
        const int app_running = read_steam_app_running(app_id);

        if (vr_launch_pending) {
          // §STEAM-QUIT-EARLY：PCVR 的遊戲由編排器在 SteamVR 備妥之後啟動（開場後十幾秒），這裡看到它走到 LAUNCH_APP
          // 才算送出（最多晚一輪 250 ms）
          const auto vr_state = ::vr::orchestrator::state().state;
          if (vr_state >= ::vr::orchestrator::state_e::launch_app && vr_state <= ::vr::orchestrator::state_e::driver_lost) {
            steam_launches().issued(app_id, std::chrono::steady_clock::now());
            vr_launch_pending = false;
          }
        }
        // Windows runtime／雙卡路徑由 vr_orchestrator 自行監看遊戲結束；
        // 避免 steam-watchdog 在遊戲提早自己結束時先叫 proc.terminate()，讓編排器誤判為使用者／client 停止而不記失敗
        if (vr_win_runtime) {
          if (!vr_launch_pending) {
            return;
          }
          std::this_thread::sleep_for(poll_interval);
          continue;
        }

        if (!game_started) {
          // §STEAM-RELAUNCH：上一次的還在關、或剛關完（Steam 的旗標晚 2～3 秒才清）時，「執行中」說的可能是上一次。
          // 把它當成這一場的遊戲，它一結束就會把這一場收掉
          const bool old_run = steam_closing().flag_may_be_old(app_id, std::chrono::steady_clock::now());
          if (!old_run && (cur == app_id || app_running == 1)) {
            game_started = true;
            BOOST_LOG(info) << "[steam-watchdog "sv << app_id << "] game running"sv
                            << (app_running < 0 ? " (no Apps\\Running flag; using RunningAppID only)"sv : ""sv);
          } else if (std::chrono::steady_clock::now() > start_deadline) {
            BOOST_LOG(warning) << "[steam-watchdog "sv << app_id
                               << "] game never started in 5 min; giving up"sv;
            return;
          }
        } else {
#if VIPLE_VR_BRIDGE_HAS_ABI
          // §VR-EXIT-FAST（2026-11-11）：PCVR 時 driver 會回報 SteamVR 的場景程式 PID。那個行程是這個遊戲、而且已經
          // 結束、SteamVR 也沒有換成這個遊戲的另一個行程，就不必再等 Steam 的旗標。11-09 配戴實測：遊戲行程 10:48:07.5
          // 消失，Steam 的旗標約 2 秒後才清，加上下面 3 秒的確認，10:48:12.6 才收串流——使用者在空場景裡多等 5 秒。
          if (::vr::orchestrator::active()) {
            const uint32_t spid = ::vr::bridge::status().scene_pid;
            if (spid != 0 && spid != vr_seen_pid) {
              vr_seen_pid = spid;
              const auto a = ::vr::padmode::resolve_pid(spid);
              if (a && a->appid == std::to_string(app_id)) {
                if (vr_game) {
                  CloseHandle(vr_game);
                }
                // §VR-GAME-CRASH：多要「查詢」權限，結束時才讀得到結束碼；要不到就退回只等它結束
                vr_game = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spid);
                if (!vr_game) {
                  vr_game = OpenProcess(SYNCHRONIZE, FALSE, spid);
                }
                vr_game_pid = vr_game ? spid : 0;
                vr_dead_polls = 0;
              }
            }
            if (vr_game && WaitForSingleObject(vr_game, 0) == WAIT_OBJECT_0) {
              // 場景程式換成同一個遊戲的新行程（啟動器→本體）時上面已經改追新的；這裡是「追的那個結束了」
              const bool replaced = spid != 0 && spid != vr_game_pid;
              if (!replaced && ++vr_dead_polls >= k_vr_dead_polls) {
                // §VR-GAME-CRASH：結束碼是沒被接住的例外＝遊戲自己當掉。串流照樣正常收，但先讓 client 知道原因
                // （2026-12-05 配戴：遊戲進關卡時 0xC0000005，頭盔只看到串流自己退出）
                DWORD exit_code = 0;
                const bool have_code = GetExitCodeProcess(vr_game, &exit_code) && exit_code != STILL_ACTIVE;
                const bool game_crashed = have_code && ::vr::game_exit::crashed(exit_code);
                BOOST_LOG(info) << "[steam-watchdog "sv << app_id << "] game exited (VR scene process "sv << vr_game_pid
                                << " ended"sv << (have_code ? std::format(", exit code 0x{:08X}", (uint32_t) exit_code) : std::string {})
                                << (game_crashed ? std::format(" = {}: the game crashed", ::vr::game_exit::describe(exit_code)) : std::string {})
                                << "; RunningAppID="sv << cur << ", Running="sv << app_running << "); ending stream"sv;
                if (game_crashed) {
                  ::vr::orchestrator::note_game_crashed(exit_code);
                }
                break;
              }
              if (replaced) {
                vr_dead_polls = 0;
              }
            }
            // §VR-GAME-STUCK（2026-12-06）：遊戲已經離開 VR、行程卻沒結束（Arizona 選離開後卡在收尾、連關閉要求都不理）。
            // 原本兩個結束條件都不成立，頭盔會一直停在 SteamVR 空場景。判斷見 vr_game_exit.h。
            if (vr_game && spid == 0 && WaitForSingleObject(vr_game, 0) == WAIT_TIMEOUT) {
              const auto now = std::chrono::steady_clock::now();
              if (!vr_left_at) {
                vr_left_at = now;
                vr_cpu_win_t0 = now;
                vr_cpu_win_ms0 = vr_game_cpu_ms();
                vr_recent_cpu_ms = -1.0;
              } else if (now - vr_cpu_win_t0 >= std::chrono::duration<double>(::vr::game_exit::k_stuck_cpu_window_s)) {
                const int64_t cpu = vr_game_cpu_ms();
                vr_recent_cpu_ms = (cpu >= 0 && vr_cpu_win_ms0 >= 0) ? double(cpu - vr_cpu_win_ms0) : -1.0;
                vr_cpu_win_t0 = now;
                vr_cpu_win_ms0 = cpu;
              }
              const double left_s = std::chrono::duration<double>(now - *vr_left_at).count();
              if (::vr::game_exit::stuck_after_leaving_vr(left_s, vr_recent_cpu_ms)) {
                BOOST_LOG(warning) << "[steam-watchdog "sv << app_id << "] [VIPLE-VR-GAME-STUCK] the game left VR "sv
                                   << std::format("{:.1f}", left_s) << " s ago but its process "sv << vr_game_pid
                                   << " is still running (CPU in the last "sv << ::vr::game_exit::k_stuck_cpu_window_s << " s: "sv
                                   << (vr_recent_cpu_ms < 0 ? std::string("unknown") : std::format("{:.0f} ms", vr_recent_cpu_ms))
                                   << "); ending stream and closing the game"sv;
                // §VR-GAME-STUCK-NOTIFY：收串流前先讓 client 知道原因（頭盔原本只看到串流結束）
                ::vr::orchestrator::note_game_stuck();
                quit_game_too = true;
                break;
              }
            } else {
              vr_left_at.reset();
            }
          }
#endif
          const bool gone = cur != app_id && app_running != 1;
          const bool stale_id = cur == app_id && app_running == 0;
          stale_polls = stale_id ? stale_polls + 1 : 0;
          if (stale_polls >= k_stale_exit_polls) {
            BOOST_LOG(info) << "[steam-watchdog "sv << app_id
                            << "] game exited (Running=0 for 15 s; RunningAppID still "sv << cur << "); ending stream"sv;
            break;
          }
          if (!gone) {
            if (cur != app_id && cur != ignored_running_id) {
              // RunningAppID 跳走了、但遊戲本身還在跑：不收串流（每個新值記一次）
              ignored_running_id = cur;
              BOOST_LOG(info) << "[steam-watchdog "sv << app_id << "] RunningAppID changed to "sv << cur
                              << " but the game is still running; keeping the stream"sv;
            }
            gone_polls = 0;
          } else if (++gone_polls >= k_exit_polls) {
            BOOST_LOG(info) << "[steam-watchdog "sv << app_id
                            << "] game exited (RunningAppID="sv << cur << ", Running="sv << app_running << "); ending stream"sv;
            break;
          }
        }
        std::this_thread::sleep_for(poll_interval);
      }

      // Re-check generation in case we exited the loop because of
      // supersession (not game exit).
      if (_steam_watchdog_gen.load() != my_gen) {
        BOOST_LOG(info) << "[steam-watchdog "sv << app_id << "] superseded, bailing"sv;
        return;
      }

      // Trigger session teardown on yet another detached thread so
      // that proc.terminate() (which calls stop_steam_watchdog_(),
      // which bumps our generation) can run cleanly without us still
      // sitting in the polling loop.
      //
      // GRACEFUL-DISCONNECT NOTE: do NOT call rtsp_stream::terminate_sessions()
      // here. That force-stops every RTSP session and the controlBroadcast
      // loop reaps them via enet_peer_disconnect_now() *before* it gets a
      // chance to send the SERVER_TERMINATED_CLOSED (0x80030023) control
      // packet — which is exactly the packet moonlight-common-c maps to
      // ML_ERROR_GRACEFUL_TERMINATION (suppresses the "Connection
      // terminated" error dialog on the client).
      //
      // Instead, just call proc.terminate(). That makes proc.running()
      // return 0; the controlBroadcast loop notices on its next ~150 ms
      // iteration, sends the 0x80030023 packet to every connected session
      // and then stops it (ctrl_app_exit.h). Sessions then unwind cleanly —
      // no error dialog on the client.
      // §REVIEW-1111：帶著自己的世代，拿到狀態鎖之後再確認一次。execute() 整段持有這把鎖（先 terminate 舊的、跑 prep
      // 指令、啟動新的，可以好幾秒）；原本這條執行緒堵在鎖上，等新的一場啟動完才 terminate()，把新的一場拆掉，
      // 還把新場剛套用的顯示設定還原。世代變了＝已經有新的啟動接手，什麼都不做。
      std::thread([my_gen, quit_game_too]() {
        std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
        if (_steam_watchdog_gen.load() != my_gen) {
          BOOST_LOG(info) << "[steam-watchdog] a newer launch took over while ending the stream - leaving it alone"sv;
          return;
        }
        if (quit_game_too) {
          // §VR-GAME-STUCK：卡住的遊戲要一起關（先請它關閉、10 秒後強制），否則 Steam 一直當它在跑，下一場同一款又停在空場景。
          // 要在 terminate() 之前：quit_steam_game() 讀的是這一場的 app 資料
          proc.quit_steam_game();
        }
        if (proc.running() > 0) {
          proc.terminate();
        }
        display_device::revert_configuration();
      }).detach();
    }).detach();
#elif defined(__linux__)
    (void) launch_later;  // Linux：execute() 不自己跑 steam://，啟動一律由這條看門狗執行緒等完、記好、再呼叫 launch_steam_url()
    const uint64_t my_gen = ++_steam_watchdog_gen;
    const std::string url = _app.cmd;  // execute() 持有 _state_mutex 時呼叫這裡，先複製
    std::thread([this, app_id, my_gen, url]() {
      using clock = std::chrono::steady_clock;
      const auto k_poll_interval = std::chrono::seconds(1);  // 每秒掃一次 /proc（比 Windows 的 250 ms 省）
      constexpr int k_gone_checks = 3;
      const auto k_prev_close_wait = std::chrono::seconds(20);
      const auto k_start_timeout = std::chrono::minutes(5);
      const auto watch_t0 = clock::now();
      const auto start_deadline = watch_t0 + k_start_timeout;

      BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " watchdog started, waiting for game to launch";

      // 同一款上一次的關閉還在收尾（剛結束又啟動）：等它關完再送啟動，最多等 20 秒（同 §STEAM-RELAUNCH）。
      bool waited_prev = false;
      const auto close_wait_t0 = clock::now();
      while (_steam_watchdog_gen.load() == my_gen &&
             steam_closing().closing(app_id, clock::now()) &&
             clock::now() - close_wait_t0 < k_prev_close_wait) {
        waited_prev = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      if (_steam_watchdog_gen.load() != my_gen) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " watchdog superseded before launch, bailing";
        return;
      }
      if (waited_prev) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " previous run was still closing; waited "
                        << std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - close_wait_t0).count()
                        << " ms before launch";
      }

      // 先記下啟動前就在跑的行程（使用者自己開的那一份）：quit_steam_game() 靠這個決定要不要結束遊戲。
      const auto before = platf::linux_vr::find_game_processes(app_id);
      if (!record_linux_steam_before(app_id, my_gen, _steam_watchdog_gen, before)) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " watchdog superseded before launch, bailing";
        return;
      }
      if (!before.empty()) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " already running before launch: "
                        << platf::linux_vr::describe_procs(before);
      }

      const auto steam_exe = platf::linux_vr::find_in_path("steam", std::getenv("PATH"));
      platf::linux_vr::launch_result_t lr;
      if (steam_exe.empty()) {
        lr.ok = false;
        lr.how = "none";
        lr.detail = "steam executable not found in PATH";
      } else {
        // §STEAM-QUIT-EARLY：先登記再送。送出之後才登記的話，最多 5 秒的空檔裡按「結束」會以為沒有東西要等
        steam_launches().issued(app_id, clock::now());
        lr = platf::linux_vr::launch_steam_url(steam_exe, url);
      }
      if (_steam_watchdog_gen.load() != my_gen) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " watchdog superseded during launch, bailing";
        return;
      }

      auto end_session = [this, app_id, my_gen](const char *why) {
        // 照 Windows 看門狗的收場：另開一條 detached 執行緒拿狀態鎖、確認世代、proc.terminate()、還原顯示設定；
        // 不呼叫 rtsp_stream::terminate_sessions()，讓 controlBroadcast 送出正常的結束封包。
        std::thread([this, app_id, my_gen, why]() {
          std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
          if (_steam_watchdog_gen.load() != my_gen) {
            BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id
                            << " a newer launch took over while ending the stream - leaving it alone";
            return;
          }
          const int was_running = proc.running();
          if (was_running > 0) {
            proc.terminate();
          }
          display_device::revert_configuration();
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " session ended (" << why
                          << "), running_before=" << was_running;
        }).detach();
      };

      if (!lr.ok) {
        BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] app=" << app_id << " launch failed how=" << lr.how
                           << " detail=" << lr.detail << "; ending the session";
        end_session("launch failed");
        return;
      }
      BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " launched how=" << lr.how << " detail=" << lr.detail;

      bool game_seen = false;
      int gone_checks = 0;
      while (_steam_watchdog_gen.load() == my_gen) {
        const auto procs = platf::linux_vr::find_game_processes(app_id);
        bool has_body = false;
        for (const auto &p : procs) {
          if (!p.supervisor) {
            has_body = true;
            break;
          }
        }
        if (!game_seen) {
          if (has_body) {
            game_seen = true;
            gone_checks = 0;
            BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " game processes appeared: "
                            << platf::linux_vr::describe_procs(procs);
          } else if (clock::now() >= start_deadline) {
            BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] app=" << app_id
                               << " game never appeared in 5 min; giving up watching (stream stays up)";
            return;
          }
        } else if (has_body) {
          gone_checks = 0;
        } else if (++gone_checks >= k_gone_checks) {
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " game exited (" << k_gone_checks
                          << " checks without the game process); ending stream";
          break;
        }
        std::this_thread::sleep_for(k_poll_interval);
      }
      if (_steam_watchdog_gen.load() != my_gen) {
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app=" << app_id << " watchdog superseded, bailing";
        return;
      }
      end_session("game exited");
    }).detach();
#else
    (void) app_id;
    (void) launch_later;
#endif
  }

  void proc_t::stop_steam_watchdog_() {
    // Bump generation; any in-flight watchdog will notice and bail.
    // We do not join — see comment in start_steam_watchdog_().
    ++_steam_watchdog_gen;
  }

  int proc_t::execute(int app_id, std::shared_ptr<rtsp_stream::launch_session_t> launch_session,
                       std::string owner_uuid, std::string owner_name) {
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);  // §REVIEW-1103
    // §APPS-LOCK：這裡讀 _apps 不必拿 _apps_mutex——換清單的 adopt_app_list() 也要先拿上面這把狀態鎖
    // （Web UI 存檔與 §VR-LIST-FRESH 的背景重建都只經過它，沒有別的地方寫 _apps）。
    // §REVIEW-1204 U079#1：先查這個 app 存不存在再結束目前在跑的。原本先 terminate()，client 送來不存在的 id 就把正在玩的遊戲關掉
    auto iter = std::find_if(_apps.begin(), _apps.end(), [&app_id](const auto &app) {
      return app.id == std::to_string(app_id);
    });

    if (iter == _apps.end()) {
      BOOST_LOG(error) << "Couldn't find app with ID ["sv << app_id << ']';
      return 404;
    }
    const auto selected_app = *iter;

    // Ensure starting from a clean slate
    terminate();

    _app_id = app_id;
    _app = selected_app;
    publish_app_snap_();  // §REVIEW-1213 M15
    // VipleStream 2.0 §VR M1b V5（§D.12）：pcvr 不跑 cmd、prep_cmd（含全域，避免切顯示器解析度）、detached，
    // 也不啟 Steam 遊戲 watchdog；SteamVR 與 VR 遊戲由 nvhttp 在 execute 成功後交給 vr_orchestrator 啟動
    _vr_pcvr = launch_session && launch_session->vr && launch_session->vr->pcvr;
    _vr_win_runtime = _vr_pcvr && launch_session->vr->win_runtime && !launch_session->vr->bench;
    if (_vr_pcvr) {
      _app.cmd.clear();
      _app.prep_cmds.clear();
      _app.detached.clear();
    }
    // §M.1.f.2 — set owner + reset activity timestamp under lock to keep
    // the idle watchdog snapshot atomic.
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      _owner_uuid = std::move(owner_uuid);
      _owner_name = std::move(owner_name);
      _last_activity = std::chrono::steady_clock::now();
    }
    _app_prep_begin = std::begin(_app.prep_cmds);
    _app_prep_it = _app_prep_begin;

    BOOST_LOG(info) << "[VIPLE-MULTI] launching app_id="sv << _app_id
                    << " name="sv << _app.name
                    << " source="sv << (_app.source.empty() ? "manual" : _app.source)
                    << " owner_uuid="sv << (_owner_uuid.empty() ? "<unknown>" : _owner_uuid)
                    << " owner_name="sv << (_owner_name.empty() ? "<unknown>" : _owner_name);

    // §M.1.f.2 — spawn idle reconcile watchdog (auto-release ownership
    // after 60s with no RTSP session + no HTTP activity from owner, to
    // cover client crash / WiFi drop / power off that never sent /cancel).
    // stop_idle_watchdog_ is implicit via ++gen in any later execute() /
    // clear_owner_uuid() / terminate() / detach().
    if (!_owner_uuid.empty()) {
      start_idle_watchdog_();
    }

    // Add Stream-specific environment variables
    _env["SUNSHINE_APP_ID"] = std::to_string(_app_id);
    _env["SUNSHINE_APP_NAME"] = _app.name;
    _env["SUNSHINE_CLIENT_WIDTH"] = std::to_string(launch_session->width);
    _env["SUNSHINE_CLIENT_HEIGHT"] = std::to_string(launch_session->height);
    _env["SUNSHINE_CLIENT_FPS"] = std::to_string(launch_session->fps);
    _env["SUNSHINE_CLIENT_HDR"] = launch_session->enable_hdr ? "true" : "false";
    _env["SUNSHINE_CLIENT_GCMAP"] = std::to_string(launch_session->gcmap);
    _env["SUNSHINE_CLIENT_HOST_AUDIO"] = launch_session->host_audio ? "true" : "false";
    _env["SUNSHINE_CLIENT_ENABLE_SOPS"] = launch_session->enable_sops ? "true" : "false";
    int channelCount = launch_session->surround_info & 65535;
    switch (channelCount) {
      case 2:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "2.0";
        break;
      case 6:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "5.1";
        break;
      case 8:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "7.1";
        break;
    }
    // §REVIEW-1111：這個值是 client 在 /launch 的 query 給的，原樣放進之後每一個子行程的環境。實際的格式只有十幾個數字；
    // 其他內容（含 %00 解出來的 NUL，會把環境區塊截斷）一律不放。
    {
      const auto &sp = launch_session->surround_params;
      const bool digits_only = sp.size() <= 16 && std::all_of(sp.begin(), sp.end(), [](unsigned char c) {
        return c >= '0' && c <= '9';
      });
      _env["SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS"] = digits_only ? sp : std::string {};
    }

    if (!_app.output.empty() && _app.output != "null"sv) {
#ifdef _WIN32
      // fopen() interprets the filename as an ANSI string on Windows, so we must convert it
      // to UTF-16 and use the wchar_t variants for proper Unicode log file path support.
      auto woutput = utf_utils::from_utf8(_app.output);

      // Use _SH_DENYNO to allow us to open this log file again for writing even if it is
      // still open from a previous execution. This is required to handle the case of a
      // detached process executing again while the previous process is still running.
      _pipe.reset(_wfsopen(woutput.c_str(), L"a", _SH_DENYNO));
#else
      _pipe.reset(fopen(_app.output.c_str(), "a"));
#endif
    }

    std::error_code ec;
    // Executed when returning from function
    auto fg = util::fail_guard([&]() {
      terminate();
    });

#ifdef _WIN32
    // §CONSOLE-LOGIN：SYSTEM 沒有主控台使用者時，run_command 拿不到 token，立刻 permission_denied，不會卡住。
    // 有指令的 app 要讓 client 看得到 NEEDS_LOGIN。沒有指令的 Desktop 仍要成功，畫面就是登入畫面。
    if (platf::is_running_as_system() && !platf::console::query().user_on_console) {
      if (!_app.cmd.empty()) {
        BOOST_LOG(info) << "[VIPLE-CONSOLE] refusing app command; no console user";
        return proc::ERR_NEEDS_LOGIN;
      }
      if (!_app.prep_cmds.empty() || !_app.detached.empty()) {
        BOOST_LOG(info) << "[VIPLE-CONSOLE] skipping prep and detached commands; no console user";
        // 沒跑成的 do 不能留在已執行範圍，結束時才不會去跑對應的 undo。
        _app.prep_cmds.clear();
        _app.detached.clear();
        _app_prep_begin = std::begin(_app.prep_cmds);
        _app_prep_it = _app_prep_begin;
      }
    }
#endif

    for (; _app_prep_it != std::end(_app.prep_cmds); ++_app_prep_it) {
      auto &cmd = *_app_prep_it;

      // Skip empty commands
      if (cmd.do_cmd.empty()) {
        continue;
      }

      boost::filesystem::path working_dir = _app.working_dir.empty() ?
                                              find_working_directory(cmd.do_cmd, _env) :
                                              boost::filesystem::path(_app.working_dir);
      log_command("Executing Do Cmd: "sv, cmd.do_cmd, working_dir);
      auto child = platf::run_command(cmd.elevated, true, cmd.do_cmd, working_dir, _env, _pipe.get(), ec, nullptr);

      if (ec) {
        BOOST_LOG(error) << "Couldn't run ["sv << loggable::command(cmd.do_cmd) << "]: System: "sv << utf_utils::errmsg(ec);
        // We don't want any prep commands failing launch of the desktop.
        // This is to prevent the issue where users reboot their PC and need to log in with Sunshine.
        // permission_denied is typically returned when the user impersonation fails, which can happen when user is not signed in yet.
        if (!(_app.cmd.empty() && ec == std::errc::permission_denied)) {
#ifdef _WIN32
          if (ec == std::errc::permission_denied && platf::is_running_as_system() && !platf::console::query().user_on_console) {
            return proc::ERR_NEEDS_LOGIN;
          }
#endif
          return -1;
        }
        // §CONSOLE-LOGIN：啟動失敗的 child 再 wait 會得到 no_such_process，Desktop 就被判失敗。
        // 留下的 ec 會讓下一條 prep 即使建立成功也被當成失敗。
        ec.clear();
        continue;
      }

      child.wait(ec);
      if (ec) {
        BOOST_LOG(error) << '[' << loggable::command(cmd.do_cmd) << "] wait failed with error code ["sv << ec << ']';
        return -1;
      }
      auto ret = child.exit_code();
      if (ret != 0) {
        BOOST_LOG(error) << '[' << loggable::command(cmd.do_cmd) << "] exited with code ["sv << ret << ']';
        return -1;
      }
    }

    for (auto &cmd : _app.detached) {
      boost::filesystem::path working_dir = _app.working_dir.empty() ?
                                              find_working_directory(cmd, _env) :
                                              boost::filesystem::path(_app.working_dir);
      log_command("Spawning "sv, cmd, working_dir);
      auto child = platf::run_command(_app.elevated, true, cmd, working_dir, _env, _pipe.get(), ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "Couldn't spawn ["sv << loggable::command(cmd) << "]: System: "sv << utf_utils::errmsg(ec);
      } else {
        child.detach();
      }
    }

    // §VR-LAUNCH-LEFTOVER：同一款遊戲又有新的啟動（平面或 VR），取消殘留啟動監看，這一次歸新的場次
    if (!_app.steam_app_id.empty()) {
      ::vr::orchestrator::cancel_leftover_launch(_app.steam_app_id);
    }

    // §STEAM-RELAUNCH：使用者剛結束同一款 Steam 遊戲、它還沒關完就又啟動。Steam 這時多半會放棄這次啟動，所以等它關完才跑
    // 啟動指令。等待放在看門狗、不放在這裡：最久要十幾秒，HTTPS 只有一條執行緒，擋住它會讓 client 的輪詢以為 host 離線
    //（甚至改走中繼、換掉這一場要用的位址）。
    bool launch_later = false;
#ifdef _WIN32
    launch_later = _app.source == "steam" && !_app.cmd.empty() &&
                   steam_closing().closing(parse_steam_app_id(_app.steam_app_id), std::chrono::steady_clock::now());
    // §STEAM-QUIT-EARLY：這一場的啟動要求還沒送出。下面直接跑啟動指令的馬上登記；延後的與 PCVR 的由看門狗登記
    steam_launches().clear();
#endif
#if defined(__linux__)
    steam_launches().clear();  // §STEAM-QUIT-EARLY：由看門狗在送出啟動要求時登記
    // §VR-LINUX-STEAM：Linux 的 Steam 遊戲不經 platf::run_command 跑 steam:// 網址，交給看門狗執行緒呼叫
    // launch_steam_url()（最多會擋約 5 秒，不可以在 HTTPS 這條執行緒上跑）。
    const bool linux_steam_url = _app.source == "steam" && _app.cmd.starts_with("steam://");
#endif

    if (_app.cmd.empty()) {
      BOOST_LOG(info) << "Executing [Desktop]"sv;
      placebo = true;
    } else if (launch_later) {
      BOOST_LOG(info) << "[VIPLE-STEAM-RELAUNCH] "sv << _app.name << ": the previous run is still closing - the game starts once it is gone"sv;
      placebo = true;
    }
#if defined(__linux__)
    else if (linux_steam_url) {
      BOOST_LOG(info) << "[VIPLE-LIN-STEAM] app="sv << _app.steam_app_id << " launch handed to the watchdog"sv;
      placebo = true;
    }
#endif
    else {
#ifdef _WIN32
      if (_app.source == "steam") {
        ::vr::platform::close_steam_husk({});  // §STEAM-HUSK：平常只讀一次登錄；真的是空殼才在這裡停幾秒
      }
      // §STEAM-OWN-GROUP：Steam 沒開時，這個指令開起來的就是 Steam 本身。放進這一場的群組，結束遊戲時會在 5 秒後把 Steam
      // 強制結束，存檔可能還沒同步完（2026-12-26 主機實測）。Steam 遊戲的結束由看門狗負責，用不到群組。
      const bool via_steam = _app.source == "steam" && _app.cmd.starts_with("steam://");
#else
      constexpr bool via_steam = false;
#endif
      boost::filesystem::path working_dir = _app.working_dir.empty() ?
                                              find_working_directory(_app.cmd, _env) :
                                              boost::filesystem::path(_app.working_dir);
      log_command("Executing: "sv, _app.cmd, working_dir);
      _process = platf::run_command(_app.elevated, true, _app.cmd, working_dir, _env, _pipe.get(), ec, via_steam ? nullptr : &_process_group);
      if (ec) {
        BOOST_LOG(warning) << "Couldn't run ["sv << loggable::command(_app.cmd) << "]: System: "sv << utf_utils::errmsg(ec);
#ifdef _WIN32
        if (ec == std::errc::permission_denied && platf::is_running_as_system() && !platf::console::query().user_on_console) {
          return proc::ERR_NEEDS_LOGIN;
        }
#endif
        return -1;
      }
#ifdef _WIN32
      if (_app.source == "steam") {
        steam_launches().issued(parse_steam_app_id(_app.steam_app_id), std::chrono::steady_clock::now());  // §STEAM-QUIT-EARLY
      }
#endif
      if (via_steam) {
        // Steam 已經開著時這個行程馬上就離開，沒開時它就是 Steam：兩種都不能拿它的死活當成遊戲的
        _process.detach();
        _process = boost::process::v1::child();
        placebo = true;
      }
    }

    _app_launch_time = std::chrono::steady_clock::now();
    _app_launch_wall = std::chrono::system_clock::now();
    publish_app_snap_();  // §REVIEW-1213 M15

#ifdef _WIN32
    // VipleStream H Phase 2.4: kick off the Steam game-exit watchdog
    // for auto-imported Steam apps, AFTER all other launch steps so a
    // failure path above doesn't leave a watchdog running.
    //
    // §VR-EXIT（2026-10-04）：PCVR 的 Steam 遊戲也要看（M1b V5 起排除 _vr_pcvr）。遊戲結束後 host 的 SteamVR 還開著，
    // 編排器照樣 ACTIVE，串流一直送 SteamVR 的主控台（Frame 上變成雙介面，使用者出不去）。監看器要先看到遊戲在跑、
    // 之後 RunningAppID 變了才結束，不會在遊戲還沒起來時就收掉 session（設計 §3.6 的顧慮）；terminate() 會停編排器，
    // control 迴圈送 graceful termination，client 正常結束、不跳錯誤。
    if (_app.source == "steam" && !_app.steam_app_id.empty()) {
      try {
        uint32_t aid = static_cast<uint32_t>(std::stoul(_app.steam_app_id));
        if (aid > 0) {
          start_steam_watchdog_(aid, launch_later);
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Bad steam_app_id ["sv << _app.steam_app_id
                           << "]: "sv << e.what()
                           << " — game-exit watchdog disabled for this launch"sv;
      }
    }
#elif defined(__linux__)
    // §VR-LINUX-STEAM：一般 Steam 遊戲才走這裡的看門狗（啟動、等遊戲出現、遊戲結束收場）；VR 遊戲由編排器負責。
    if (linux_steam_url) {
      try {
        uint32_t aid = static_cast<uint32_t>(std::stoul(_app.steam_app_id));
        if (aid > 0) {
          start_steam_watchdog_(aid, false);
        } else {
          BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] app="sv << _app.steam_app_id
                             << " is not a valid Steam app id; the launch is not started"sv;
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] bad steam_app_id ["sv << _app.steam_app_id
                           << "]: "sv << e.what() << " - game launch and watchdog disabled for this launch"sv;
      }
    }
#endif

    fg.disable();
    // §REVIEW-1223 R5-1：啟動成功就更新 running() 拿不到鎖時用的值。留著啟動前的 0，控制迴圈剛好碰上別的執行緒在查時，
    // 會把跟著這個 App 來的場次當成「App 已結束」停掉
    _running_cache.store(_app_id);

    return 0;
  }

  int proc_t::running() {
    // §REVIEW-1103：別的執行緒正在 terminate()／execute() 時不等鎖，回傳上一次的結果（見 process.h）。
    std::unique_lock<std::recursive_mutex> state_lk(_state_mutex, std::try_to_lock);
    if (!state_lk.owns_lock()) {
      return _running_cache.load();
    }
    const int r = running_locked_();
    _running_cache.store(r);
    return r;
  }

  int proc_t::running_locked_() {
#ifndef _WIN32
    // On POSIX OSes, we must periodically wait for our children to avoid
    // them becoming zombies. This must be synchronized carefully with
    // calls to bp::wait() and platf::process_group_running() which both
    // invoke waitpid() under the hood.
    auto reaper = util::fail_guard([]() {
      while (waitpid(-1, nullptr, WNOHANG) > 0);
    });
#endif

    if (_vr_pcvr && _app.vr_bench) {
      return placebo ? _app_id : 0;  // §VR-NETBENCH：網路測試不經過編排器，terminate() 之前一直算在跑
    }
    if (_vr_pcvr) {
      // §D.2：pcvr 的 app 在編排器 active（PRECHECK～DRIVER_LOST，或 ERROR 的前 10 s）時才算在跑
      return placebo && ::vr::orchestrator::active() ? _app_id : 0;
    }
    if (placebo) {
      return _app_id;
    } else if (_app.wait_all && _process_group && platf::process_group_running((std::uintptr_t) _process_group.native_handle())) {
      // The app is still running if any process in the group is still running
      return _app_id;
    } else if (_process.running()) {
      // The app is still running only if the initial process launched is still running
      return _app_id;
    } else if (_app.auto_detach && _process.native_exit_code() == 0 &&
               std::chrono::steady_clock::now() - _app_launch_time < 5s) {
      BOOST_LOG(info) << "App exited gracefully within 5 seconds of launch. Treating the app as a detached command."sv;
      BOOST_LOG(info) << "Adjust this behavior in the Applications tab or apps.json if this is not what you want."sv;
      placebo = true;
      return _app_id;
    }

    // Perform cleanup actions now if needed
    if (_process) {
      BOOST_LOG(info) << "App exited with code ["sv << _process.native_exit_code() << ']';
      terminate();
    }

    return 0;
  }

  void proc_t::terminate() {
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);  // §REVIEW-1103
    std::error_code ec;
    placebo = false;
    if (_vr_pcvr) {
      _vr_pcvr = false;
      _vr_win_runtime = false;
      ::vr::orchestrator::stop(::vr::orchestrator::stop_reason_e::terminated);
    }
    // VipleStream H Phase 2.4: cancel any in-flight Steam game-exit
    // watchdog before tearing down the app — otherwise the watchdog
    // would race with us and call terminate() again.
    stop_steam_watchdog_();
#if defined(__linux__)
    clear_linux_steam_before();  // §VR-LINUX-STEAM：這一場的「啟動前行程」紀錄到這裡為止
#endif
    terminate_process_group(_process, _process_group, _app.exit_timeout);
    _process = boost::process::v1::child();
    _process_group = boost::process::v1::group();

    for (; _app_prep_it != _app_prep_begin; --_app_prep_it) {
      auto &cmd = *(_app_prep_it - 1);

      if (cmd.undo_cmd.empty()) {
        continue;
      }

      boost::filesystem::path working_dir = _app.working_dir.empty() ?
                                              find_working_directory(cmd.undo_cmd, _env) :
                                              boost::filesystem::path(_app.working_dir);
      log_command("Executing Undo Cmd: "sv, cmd.undo_cmd, working_dir);
      auto child = platf::run_command(cmd.elevated, true, cmd.undo_cmd, working_dir, _env, _pipe.get(), ec, nullptr);

      if (ec) {
        BOOST_LOG(warning) << "System: "sv << utf_utils::errmsg(ec);
        // §REVIEW-1103：啟動失敗時 child 無效，wait() 會拋 process_error（POSIX 上還可能變成 waitpid(-1)）
        continue;
      }

      std::error_code wait_ec;
      child.wait(wait_ec);
      if (wait_ec) {
        BOOST_LOG(warning) << "Undo Cmd wait failed: "sv << utf_utils::errmsg(wait_ec);
        continue;
      }
      auto ret = child.exit_code();

      if (ret != 0) {
        BOOST_LOG(warning) << "Return code ["sv << ret << ']';
      }
    }

    _pipe.reset();

    bool has_run = _app_id > 0;

    // Only show the Stopped notification if we actually have an app to stop
    // Since terminate() is always run when a new app has started
    if (proc::proc.get_last_run_app_name().length() > 0 && has_run) {
      // §XFER-STOP：不論有沒有系統匣都要收掉進行中的檔案傳輸；刪暫存檔可能慢，避免在 _state_mutex 內阻塞
      // 服務收尾時不開：main 已經同步做過 abort_all("server_stopping")，這條執行緒可能活得比靜態物件久
      if (!mail::man->event<bool>(mail::shutdown)->peek()) {
        std::thread([]() {
          file_transfer::manager::instance().abort_all("stream_stopped");
        }).detach();
      }
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      // §REVIEW-1103：這裡持有 _state_mutex。Windows 的 tray_update 會 SendMessage 給 tray 執行緒等它處理，
      // 而 tray 的檔案傳輸選單回呼會呼叫 running()（要同一把鎖）→ 兩邊互等。改由背景執行緒通知。
      std::thread([app_name = proc::proc.get_last_run_app_name()]() {
        system_tray::update_tray_stopped(app_name);
      }).detach();
#endif

      display_device::revert_configuration();
    }

    _app_id = -1;
    publish_app_snap_();  // §REVIEW-1213 M15（_app 留著：tray 的「暫停」仍顯示上一個 app 名稱）
    // VipleStream §M.1 — clear ownership so /launch /resume /cancel see
    // no current owner.  §M.1.f.2: stop the idle watchdog too.
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      _owner_uuid.clear();
      _owner_name.clear();
    }
    stop_idle_watchdog_();
  }

#ifdef _WIN32
  namespace {
    // §STEAM-QUIT：image 路徑在 dir 底下的所有程式（不分大小寫）
    std::vector<DWORD> pids_under_dir(const std::wstring &dirIn) {
      std::vector<DWORD> out;
      std::wstring dir = dirIn;
      if (!dir.empty() && dir.back() != L'\\') {
        dir += L'\\';
      }
      std::transform(dir.begin(), dir.end(), dir.begin(), ::towlower);
      HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snap == INVALID_HANDLE_VALUE) {
        return out;
      }
      PROCESSENTRY32W pe {};
      pe.dwSize = sizeof(pe);
      for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) {
          continue;
        }
        wchar_t buf[MAX_PATH * 2];
        DWORD len = (DWORD) (sizeof(buf) / sizeof(buf[0]));
        if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
          std::wstring path(buf, len);
          std::transform(path.begin(), path.end(), path.begin(), ::towlower);
          if (path.rfind(dir, 0) == 0) {
            out.push_back(pe.th32ProcessID);
          }
        }
        CloseHandle(h);
      }
      CloseHandle(snap);
      return out;
    }

    // §REVIEW-1215 R019：pids_under_dir 給的是快照 PID，開啟 handle 前 PID 可能已被重用；
    // 用同一個 handle 重新查映像路徑並確認仍在 dir 底下，不符就關掉不用。open_failed＝OpenProcess 本身失敗。
    HANDLE open_verified_game_process(DWORD pid, const std::wstring &dir, bool *open_failed) {
      if (open_failed) {
        *open_failed = false;
      }
      HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!h) {
        if (open_failed) {
          *open_failed = true;
        }
        return nullptr;
      }
      wchar_t buf[MAX_PATH * 2];
      DWORD len = (DWORD) (sizeof(buf) / sizeof(buf[0]));
      if (!QueryFullProcessImageNameW(h, 0, buf, &len) || !::vr::win_runtime::image_under(std::wstring(buf, len), dir)) {
        CloseHandle(h);
        return nullptr;
      }
      return h;
    }

  }  // namespace
#endif

  std::function<std::vector<uint32_t>()> proc_t::steam_game_pid_lister() {
#ifdef _WIN32
    const auto snap = app_snap_();  // §REVIEW-1213 M15：取副本，不直接讀 _app
    if (snap.app_id <= 0 || snap.source != "steam" || snap.steam_install_dir.empty()) {
      return {};
    }
    const std::wstring dir = utf_utils::from_utf8(snap.steam_install_dir);
    // 和 quit_steam_game 同樣的防呆：只認 ...\steamapps\common\<遊戲>，不碰 Steam 本體與 SteamVR
    std::wstring lower = dir;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    const auto common_pos = lower.find(L"\\steamapps\\common\\");
    std::wstring game_part = common_pos == std::wstring::npos ? std::wstring {} : lower.substr(common_pos + 18);
    while (!game_part.empty() && (game_part.back() == L'\\' || game_part.back() == L'/' || game_part.back() == L' ' || game_part.back() == L'.')) {
      game_part.pop_back();
    }
    if (game_part.empty() || lower.find(L"\\steamapps\\common\\steamvr") != std::wstring::npos) {
      return {};
    }
    return [dir]() {
      std::vector<uint32_t> out;
      for (const auto pid : pids_under_dir(dir)) {
        out.push_back(pid);
      }
      return out;
    };
#elif defined(__linux__)
    const auto snap = app_snap_();  // §REVIEW-1213 M15：取副本，不直接讀 _app
    if (snap.app_id <= 0 || snap.source != "steam" || snap.steam_app_id.empty()) {
      return {};
    }
    const uint32_t steam_id = parse_steam_app_id(snap.steam_app_id);
    if (steam_id == 0) {
      return {};
    }
    return [steam_id]() {
      std::vector<uint32_t> out;
      for (const auto &p : platf::linux_vr::find_game_processes(steam_id)) {
        out.push_back(static_cast<uint32_t>(p.pid));
      }
      return out;
    };
#else
    return {};
#endif
  }

  void proc_t::quit_steam_game() {
#ifdef _WIN32
    const auto snap = app_snap_();  // §REVIEW-1213 M15：取副本，不直接讀 _app（串流選單在 detached 執行緒呼叫）
    if (snap.app_id <= 0 || snap.source != "steam" || snap.steam_install_dir.empty()) {
      return;
    }
    const std::wstring dir = utf_utils::from_utf8(snap.steam_install_dir);
    // 防呆：只動 ...\steamapps\common\<遊戲> 底下（絕不碰 Steam 本體或 SteamVR）
    std::wstring lower = dir;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    // §REVIEW-1111：再確認「common 後面真的還有一段遊戲資料夾名稱」。appmanifest 的 installdir 是空的時，
    // 路徑會是 ...\steamapps\common\（結尾只有分隔符號），底下每一個遊戲的行程都會被當成這個遊戲來結束。
    const auto common_pos = lower.find(L"\\steamapps\\common\\");
    std::wstring game_part = common_pos == std::wstring::npos ? std::wstring {} : lower.substr(common_pos + 18);
    while (!game_part.empty() && (game_part.back() == L'\\' || game_part.back() == L'/' || game_part.back() == L' ' || game_part.back() == L'.')) {
      game_part.pop_back();
    }
    if (game_part.empty() ||
        lower.find(L"\\steamapps\\common\\steamvr") != std::wstring::npos) {
      BOOST_LOG(warning) << "[VIPLE-STEAM-QUIT] refusing unexpected install dir: "sv << snap.steam_install_dir;
      return;
    }
    const std::string name = snap.name;
    // §REVIEW-1213 U080#5：_env 由 execute()／terminate() 在 _state_mutex 下改寫；主控台「結束 App」走
    // stream_menu 的 detached 執行緒進來時沒拿這把鎖，複製到一半的環境變數會崩潰。這裡自己拿（遞迴鎖，
    // /cancel 已持有也不會卡），複製完就放。
    // §REVIEW-1215 R019：_vr_pcvr 也只在 _state_mutex 下被 execute()／terminate()／detach() 改寫，
    // 與 _env 一起在同一個鎖內快照，避免 detached 執行緒無鎖讀取形成資料競爭。
    bool vr_pcvr = false;
    const auto env = [this, &vr_pcvr] {
      std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
      vr_pcvr = _vr_pcvr;
      return _env;
    }();
    const uint32_t steam_id = parse_steam_app_id(snap.steam_app_id);
    const auto quit_at = std::chrono::steady_clock::now();
    // §STEAM-QUIT-EARLY：啟動要求剛送出、遊戲的行程還沒出現時（Steam 要先檢查更新、同步存檔，幾秒後才有行程），
    // 下面找不到行程不代表已經關了——不處理的話遊戲幾秒後照樣開起來、留在主機上，「正在關閉」的紀錄也已經結清。
    // PCVR 的啟動由看門狗輪詢登記，最多晚一輪；編排器已經走到 LAUNCH_APP 而還沒登記到的，在這裡補上。
    if (vr_pcvr) {
      const auto vr_state = ::vr::orchestrator::state().state;
      if (vr_state >= ::vr::orchestrator::state_e::launch_app && vr_state <= ::vr::orchestrator::state_e::driver_lost) {
        steam_launches().issued(steam_id, quit_at);
      }
    }
    const auto recheck_until = quit_at + steam_launches().recheck_window(steam_id, quit_at);
    // §STEAM-RELAUNCH：在這裡就登記，不等執行緒跑起來——這個函式一回去，client 就能送同一款的 /launch
    const uint64_t first_ticket = steam_closing().begin(steam_id, quit_at);
    std::thread([dir, name, env, first_ticket, steam_id, quit_at, recheck_until]() {
      uint64_t ticket = first_ticket;
      // §STEAM-RELAUNCH：開不成 handle 的行程（例如受保護的遊戲本體）下面的等待看不到。關完之前改用列舉確認它們
      // 已經從安裝資料夾消失，最多等到請它關閉後 14 秒（強制結束加上消失的時間），不然會在舊的還活著時放行下一次啟動
      std::vector<DWORD> unopened;
      auto quit_t0 = std::chrono::steady_clock::now();
      auto closing_done = util::fail_guard([&ticket, &unopened, &dir, &quit_t0]() {
        while (!unopened.empty() && std::chrono::steady_clock::now() < quit_t0 + 14s) {
          const auto still = pids_under_dir(dir);
          if (std::none_of(unopened.begin(), unopened.end(), [&still](DWORD pid) {
                return std::find(still.begin(), still.end(), pid) != still.end();
              })) {
            break;
          }
          std::this_thread::sleep_for(250ms);
        }
        steam_closing().finish(ticket, std::chrono::steady_clock::now());
      });
      auto pids = pids_under_dir(dir);
      auto late_until = recheck_until;
      bool late = false;  // §STEAM-QUIT-EARLY：按結束時還沒有行程、之後才出現＝遊戲正在啟動
      if (pids.empty() && std::chrono::steady_clock::now() < recheck_until) {
        // §STEAM-QUIT-EARLY：再找到「啟動要求送出後 k_start_grace」為止。這段時間「正在關閉」的紀錄還在，
        // 同一款的下一次啟動會等（它本來就要等這一次的行程被關掉；這一次的行程始終沒出現時，到期就放行）
        BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": launched moments ago and no process yet - checking again for up to "sv
                        << std::chrono::duration_cast<std::chrono::milliseconds>(recheck_until - quit_at).count() << " ms"sv;
        while (pids.empty() && std::chrono::steady_clock::now() < recheck_until) {
          std::this_thread::sleep_for(250ms);
          pids = pids_under_dir(dir);
        }
        if (!pids.empty()) {
          // 關閉流程從現在才開始：重新登記（一次關閉的上限從這裡起算），原本那一筆結清
          const auto now = std::chrono::steady_clock::now();
          BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": the game showed up "sv
                          << std::chrono::duration_cast<std::chrono::milliseconds>(now - quit_at).count() << " ms after the quit request"sv;
          const uint64_t fresh_ticket = steam_closing().begin(steam_id, now);
          steam_closing().finish(ticket, now);
          ticket = fresh_ticket;
          quit_t0 = now;
          late = true;
          // §REVIEW-1215 R019：late 成立時要從 now 起算新的 grace 期限；沿用原本的 recheck_until（此時已快到或已過）
          // 會讓第一批啟動器被關掉就立刻回 closed gracefully，稍後才出現的遊戲本體沒人收。
          late_until = now + steam_launch_mark_t::k_start_grace;
        }
      }
      if (pids.empty()) {
        BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": no running process under install dir"sv;
        return;
      }
      // §REVIEW-1111：先把每個行程開成 handle。之後 10 秒的等待與強制結束都用 handle，不再用 PID 重新開——
      // PID 在行程結束後可以馬上被別的行程拿去用，用 PID 再開一次可能殺到無關的行程。
      std::vector<std::pair<DWORD, HANDLE>> procs;
      // §REVIEW-1215 R019：開 handle 時重新核對映像路徑，PID 重用時不會把無關程序放進 procs／taskkill
      for (auto pid : pids) {
        bool open_failed = false;
        if (HANDLE h = open_verified_game_process(pid, dir, &open_failed)) {
          procs.emplace_back(pid, h);
        } else if (open_failed) {
          unopened.push_back(pid);
        }
      }
      auto close_procs = util::fail_guard([&procs]() {
        for (auto &p : procs) {
          CloseHandle(p.second);
        }
      });
      const auto handle_alive = [](HANDLE h) {
        return WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
      };
      // 1) 以登入使用者身分 taskkill（不加 /F＝送 WM_CLOSE，讓遊戲正常存檔關閉）。服務在
      //    session 0，跨 session 送不到視窗訊息，所以交給使用者 session 的 taskkill。
      // §REVIEW-1215 R019：taskkill 只用已由 handle 核對影像、且當下仍存活的 PID，不傳未驗證的快照 PID
      std::string cmd = "taskkill.exe";
      size_t asking = 0;
      for (auto &p : procs) {
        if (handle_alive(p.second)) {
          cmd += " /PID " + std::to_string(p.first);
          ++asking;
        }
      }
      if (!unopened.empty()) {
        // 開不成 handle 的行程（例如受保護的遊戲本體）改用當下列舉重新確認映像仍在安裝目錄，才交給 taskkill
        const auto still = pids_under_dir(dir);
        for (auto pid : unopened) {
          if (std::find(still.begin(), still.end(), pid) != still.end()) {
            cmd += " /PID " + std::to_string(pid);
            ++asking;
          }
        }
      }
      if (asking > 0) {
        BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": asking "sv << asking
                        << " process(es) to close: "sv << cmd;
        std::error_code ec;
        boost::filesystem::path wd = boost::filesystem::path(std::string("C:\\Windows\\System32"));
        auto child = platf::run_command(false, true, cmd, wd, env, nullptr, ec, nullptr);
        if (ec) {
          BOOST_LOG(warning) << "[VIPLE-STEAM-QUIT] taskkill failed to start: "sv << utf_utils::errmsg(ec);
        } else {
          // §REVIEW-1111：不帶 error_code 的 wait() 失敗時丟例外；這是 detached 執行緒，沒人接就是整個服務結束
          std::error_code wait_ec;
          child.wait(wait_ec);
          if (wait_ec) {
            BOOST_LOG(warning) << "[VIPLE-STEAM-QUIT] taskkill wait failed: "sv << utf_utils::errmsg(wait_ec);
          }
        }
      }
      // §STEAM-QUIT-EARLY：遊戲正在啟動時，行程是陸續出現的（安裝腳本或啟動器先、本體後），上面只列舉到第一批；
      // taskkill 不帶 /T，之後才出現的本體不會被關。只在「按結束時還沒有行程」的情況補收後來出現的，
      // 到期時一起強制結束（剛啟動的遊戲沒有存檔要顧）。平常的結束流程不走這裡，行為不變。
      int late_added = 0;
      const auto adopt_newcomers = [&]() {
        if (!late) {
          return;
        }
        for (auto pid : pids_under_dir(dir)) {
          const bool known = std::any_of(procs.begin(), procs.end(), [pid](const auto &p) {
                               return p.first == pid;
                             }) ||
                             std::find(unopened.begin(), unopened.end(), pid) != unopened.end();
          if (known) {
            continue;
          }
          bool open_failed = false;
          if (HANDLE h = open_verified_game_process(pid, dir, &open_failed)) {
            procs.emplace_back(pid, h);
          } else if (open_failed) {
            unopened.push_back(pid);
          } else {
            continue;
          }
          late_added++;
        }
      };
      // 2) 最多等 10 秒
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (std::chrono::steady_clock::now() < deadline) {
        adopt_newcomers();
        bool any = false;
        for (auto &p : procs) {
          any = any || handle_alive(p.second);
        }
        // 正在啟動的遊戲：第一批都關了也要看到「啟動要求送出後 k_start_grace」為止，本體可能還沒出現
        if (!any && (!late || std::chrono::steady_clock::now() >= late_until)) {
          BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": closed gracefully"sv;
          return;
        }
        std::this_thread::sleep_for(250ms);
      }
      adopt_newcomers();
      {
        const bool any_alive = std::any_of(procs.begin(), procs.end(), [&](const auto &p) {
          return handle_alive(p.second);
        });
        if (!any_alive && (!late || std::chrono::steady_clock::now() >= late_until)) {
          BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": closed gracefully"sv;
          return;
        }
      }
      if (late_added > 0) {
        BOOST_LOG(info) << "[VIPLE-STEAM-QUIT] "sv << name << ": "sv << late_added << " more process(es) appeared while the game was starting"sv;
      }
      // 3) 還在的強制結束
      int forced = 0;
      for (auto &p : procs) {
        if (!handle_alive(p.second)) {
          continue;
        }
        if (TerminateProcess(p.second, 1)) {
          forced++;
        }
      }
      BOOST_LOG(warning) << "[VIPLE-STEAM-QUIT] "sv << name << ": graceful close timed out — force-terminated "sv
                         << forced << " process(es)"sv;
      // §STEAM-RELAUNCH：TerminateProcess 只是送出要求，行程真的消失還要一下子。消失了才算關完，同一款的下一次啟動才放行
      const auto gone_by = std::chrono::steady_clock::now() + 3s;
      for (auto &p : procs) {
        while (handle_alive(p.second) && std::chrono::steady_clock::now() < gone_by) {
          std::this_thread::sleep_for(50ms);
        }
      }
    }).detach();
#elif defined(__linux__)
    const auto snap = app_snap_();  // §REVIEW-1213 M15：取副本，不直接讀 _app（串流選單在 detached 執行緒呼叫）
    if (snap.app_id <= 0 || snap.source != "steam" || snap.steam_app_id.empty()) {
      return;
    }
    const uint32_t steam_id = parse_steam_app_id(snap.steam_app_id);
    if (steam_id == 0) {
      return;
    }
    const std::string name = snap.name;
    // §VR-LINUX-STEAM：啟動前就在跑的行程也在這裡先複製；執行緒只拿副本，不碰 _app 或靜態狀態。
    std::vector<platf::linux_vr::game_proc_t> before;
    if (!copy_linux_steam_before(steam_id, &before)) {
      // 看門狗還沒記下「啟動前就在跑的行程」，或這一場不是平面 Steam 看門狗開的（例如 VR 由編排器負責）：
      // 沒有這份資料就分不出使用者自己開的遊戲，不動作，避免關掉不該關的行程。
      BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                      << "\": no pre-launch process snapshot for this session; not stopping the game";
      return;
    }
    const auto quit_at = std::chrono::steady_clock::now();
    // §STEAM-RELAUNCH：在這裡就登記「正在關閉」，不等執行緒跑起來——同一款的下一次啟動才會等它關完。
    const uint64_t ticket = steam_closing().begin(steam_id, quit_at);
    // §STEAM-QUIT-EARLY：啟動要求剛送出、行程還沒出現時，找不到行程不代表已經關了——不再找一下的話，
    // 遊戲幾秒後照樣開起來、留在主機上沒人串流
    const auto recheck_until = quit_at + steam_launches().recheck_window(steam_id, quit_at);
    std::thread([steam_id, name, before, ticket, recheck_until]() {
      auto closing_done = util::fail_guard([ticket]() {
        steam_closing().finish(ticket, std::chrono::steady_clock::now());
      });
      try {
        auto now_procs = platf::linux_vr::find_game_processes(steam_id);
        if (now_procs.empty() && std::chrono::steady_clock::now() < recheck_until) {
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                          << "\": launched moments ago and no process yet; checking again";
          while (now_procs.empty() && std::chrono::steady_clock::now() < recheck_until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            now_procs = platf::linux_vr::find_game_processes(steam_id);
          }
        }
        if (now_procs.empty()) {
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                          << "\": no running game process";
          return;
        }
        if (!platf::linux_vr::should_stop_game_at_end(before, now_procs)) {
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                          << "\": the game started before this session is still running; leaving it alone";
          return;
        }
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                        << "\": ending " << platf::linux_vr::describe_procs(now_procs);
        const auto r = platf::linux_vr::terminate_game(steam_id);
        BOOST_LOG(info) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                        << "\": found=" << r.found << " termed=" << r.termed << " killed=" << r.killed
                        << " remaining=" << r.remaining.size() << " elapsed=" << r.elapsed.count() << "ms";
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                           << "\": failed: " << e.what();
      } catch (...) {
        BOOST_LOG(warning) << "[VIPLE-LIN-STEAM] quit app=" << steam_id << " \"" << name
                           << "\": failed";
      }
    }).detach();
#endif
  }

  bool proc_t::is_running_steam_source() const {
    // Steam-source apps are auto-imported from the Steam library and run via
    // the steam://rungameid/<id> URL handler.  See process.cpp ~line 1041 in
    // refresh() where ctx.source is tagged.
    return app_snap_().source == "steam";  // §REVIEW-1213 M15
  }

  int64_t proc_t::running_started_unix_s() const {
    const auto snap = app_snap_();  // §REVIEW-1213 M15
    if (snap.app_id <= 0) return 0;
    using namespace std::chrono;
    return duration_cast<seconds>(snap.launch_wall.time_since_epoch()).count();
  }

  void proc_t::detach() {
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);  // §REVIEW-1103
    if (_vr_pcvr) {
      _vr_pcvr = false;
      _vr_win_runtime = false;
      ::vr::orchestrator::stop(::vr::orchestrator::stop_reason_e::user_ended);
    }
    // VipleStream §M.1 — soft handover.  End the streaming session and forget
    // the app, but skip terminate()'s destructive steps:
    //   - no group.terminate()  (would only kill the URL-handler child anyway;
    //                            Steam itself runs outside our Job Object)
    //   - no undo_cmds          (those undo display/audio prep we'll redo
    //                            immediately for the new owner)
    //   - no display revert     (caller will configure their own display state)
    //
    // After detach(), running() returns 0 so /launch from another paired
    // device proceeds normally.
    BOOST_LOG(info) << "[VIPLE-MULTI] detaching app_id="sv << _app_id
                    << " name="sv << _app.name
                    << " source="sv << (_app.source.empty() ? "manual"sv : std::string_view {_app.source})
                    << " prior_owner="sv << (_owner_name.empty() ? "<unknown>"sv : std::string_view {_owner_name});

    placebo = false;
    stop_steam_watchdog_();
#if defined(__linux__)
    clear_linux_steam_before();  // §VR-LINUX-STEAM
#endif

    // Release boost handles without terminating.
    std::error_code ec;
    if (_process_group.valid()) {
      _process_group.detach();
    }
    if (_process.valid()) {
      _process.detach();
    }
    _process = boost::process::v1::child();
    _process_group = boost::process::v1::group();

    _pipe.reset();

    _app_id = -1;
    _app = {};
    publish_app_snap_();  // §REVIEW-1213 M15
    // Re-seat the iterators on the empty _app to avoid leaving a dangling
    // _app_prep_begin pointing into the previous _app.prep_cmds storage.
    _app_prep_begin = std::begin(_app.prep_cmds);
    _app_prep_it = _app_prep_begin;
    // §M.1.f.2 — clear owner + stop idle watchdog under lock.
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      _owner_uuid.clear();
      _owner_name.clear();
    }
    stop_idle_watchdog_();
  }

  void proc_t::clear_owner_uuid() {
    // §M.1.f defensive fix (2026-05-14) — release ownership lock without
    // touching app/process state.  Originally hooked to RTSP TEARDOWN
    // session-count-zero (v1.4.38) but reverted in v1.4.39 due to race
    // with normal stream setup.  Now driven by §M.1.f.2 idle watchdog
    // (see start_idle_watchdog_) for the abnormal-disconnect coverage
    // it was always meant to provide.  Also still callable from /cancel
    // and similar admin endpoints if we want explicit owner release.
    std::string prior_name, prior_uuid;
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      if (_owner_uuid.empty() && _owner_name.empty()) {
        return;  // nothing to clear
      }
      prior_name = _owner_name;
      prior_uuid = _owner_uuid;
      _owner_uuid.clear();
      _owner_name.clear();
    }
    BOOST_LOG(info) << "[VIPLE-MULTI] clear_owner_uuid: releasing owner="sv
                    << (prior_name.empty() ? "<unknown>"sv : std::string_view {prior_name})
                    << " uuid="sv << (prior_uuid.empty() ? "<empty>"sv : std::string_view {prior_uuid});
    // Cancel any in-flight idle watchdog (next tick will observe gen
    // mismatch and exit).  Safe to call even if no watchdog running.
    stop_idle_watchdog_();
  }

  bool proc_t::claim_orphan_owner(const std::string &owner_uuid, const std::string &owner_name) {
    if (owner_uuid.empty()) {
      return false;
    }
    // 鎖的順序同 execute()：先狀態鎖、再擁有者鎖
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
    if (running() <= 0) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      if (!_owner_uuid.empty()) {
        return false;  // 檢查之後已經有人接手（/launch）
      }
      _owner_uuid = owner_uuid;
      _owner_name = owner_name;
      _last_activity = std::chrono::steady_clock::now();
    }
    BOOST_LOG(info) << "[VIPLE-MULTI] /resume: orphan app_id="sv << _app_id << " now owned by uuid="sv << owner_uuid
                    << " name="sv << (owner_name.empty() ? "<unknown>"sv : std::string_view {owner_name});
    start_idle_watchdog_();
    return true;
  }

  bool proc_t::take_over_owner(int app_id, const std::string &prior_uuid, const std::string &owner_uuid, const std::string &owner_name) {
    if (owner_uuid.empty()) {
      return false;
    }
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
    if (running() != app_id) {
      return false;
    }
    {
      std::lock_guard<std::mutex> lk(_owner_mutex);
      if (_owner_uuid != prior_uuid) {
        return false;
      }
      _owner_uuid = owner_uuid;
      _owner_name = owner_name;
      _last_activity = std::chrono::steady_clock::now();
    }
    start_idle_watchdog_();  // 世代加一：舊的看門狗正等著狀態鎖要收掉 app 的話，拿到鎖就會放棄
    return true;
  }

  std::string proc_t::running_owner_uuid() const {
    std::lock_guard<std::mutex> lk(_owner_mutex);
    return _owner_uuid;
  }

  std::string proc_t::running_owner_name() const {
    std::lock_guard<std::mutex> lk(_owner_mutex);
    return _owner_name;
  }

  void proc_t::touch_activity(const std::string &caller_uuid) {
    // §M.1.f.2 idle reconcile — refresh _last_activity if caller is the
    // current owner.  No-op when there's no owner, or when caller doesn't
    // match (some other paired device's poll, vanilla Moonlight without
    // UUID, etc).  Cheap enough to call on every authenticated request.
    if (caller_uuid.empty()) return;
    std::lock_guard<std::mutex> lk(_owner_mutex);
    if (_owner_uuid.empty() || caller_uuid != _owner_uuid) return;
    _last_activity = std::chrono::steady_clock::now();
  }

  int64_t proc_t::idle_seconds() const {
    std::lock_guard<std::mutex> lk(_owner_mutex);
    if (_owner_uuid.empty()) return -1;
    auto delta = std::chrono::steady_clock::now() - _last_activity;
    return std::chrono::duration_cast<std::chrono::seconds>(delta).count();
  }

  void proc_t::start_idle_watchdog_() {
    // §M.1.f.2 idle reconcile (2026-05-14) — detached thread, polls every
    // kPoll, auto-releases owner if it's been idle for kIdleTimeout AND
    // no RTSP session is alive.  Pattern mirrors start_steam_watchdog_:
    // generation atomic for cancel-without-join (joining would deadlock
    // if the watchdog itself called clear_owner_uuid()).
    using namespace std::chrono_literals;
    constexpr auto kPoll = 10s;
    constexpr auto kIdleTimeout = 60s;

    uint64_t my_gen = ++_idle_watchdog_gen;

    BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog start gen="sv << my_gen
                    << " poll="sv << kPoll.count() << "s"sv
                    << " timeout="sv << kIdleTimeout.count() << "s"sv;

    std::thread([this, my_gen, kPoll, kIdleTimeout]() {
      while (_idle_watchdog_gen.load() == my_gen) {
        std::this_thread::sleep_for(kPoll);
        if (_idle_watchdog_gen.load() != my_gen) break;

        // Snapshot owner + last_activity under lock.
        std::string cur_owner, cur_name;
        std::chrono::steady_clock::time_point last_act;
        {
          std::lock_guard<std::mutex> lk(_owner_mutex);
          cur_owner = _owner_uuid;
          cur_name = _owner_name;
          last_act = _last_activity;
        }

        if (cur_owner.empty()) {
          BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog exit (no owner) gen="sv << my_gen;
          return;
        }

        // RTSP session alive → owner is actively streaming, refresh
        // activity timestamp ourselves so HTTP-quiet sessions (long
        // gameplay without /serverinfo polls) don't trip the timeout.
        if (rtsp_stream::session_count() > 0) {
          std::lock_guard<std::mutex> lk(_owner_mutex);
          _last_activity = std::chrono::steady_clock::now();
          continue;
        }

        auto idle = std::chrono::steady_clock::now() - last_act;
        if (idle < kIdleTimeout) continue;

        BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog AUTO-RELEASE owner="sv
                        << (cur_name.empty() ? "<unknown>"sv : std::string_view {cur_name})
                        << " uuid="sv << cur_owner
                        << " idle="sv << std::chrono::duration_cast<std::chrono::seconds>(idle).count() << "s"sv
                        << " (no RTSP session for >="sv
                        << kIdleTimeout.count() << "s, presumed abnormal disconnect)"sv;
        // §M.2 (2026-06-16) — idle watchdog 必須呼叫 terminate()（而非
        // 只有 clear_owner_uuid()）。舊版只清 owner 但留下 _app_id > 0
        // （特別是 Steam placebo 模式），導致 serverinfo 永遠回 BUSY，
        // 其他 client 看到 host 被佔用無法連線。
        //
        // terminate() 清 _app_id / placebo / owner / 停 watchdog，讓
        // running() 回 0、serverinfo 回 FREE。在 detached thread 執行
        // 避免 deadlock（terminate() 內部 bump _idle_watchdog_gen，
        // 若在同 thread 會自我 cancel）。模式同 start_steam_watchdog_
        // line 295-300。
        std::thread([my_gen]() {
          // §REVIEW-1111：同 Steam 看門狗——拿到狀態鎖之後世代變了就是新的一場已經啟動，不可以拆它
          std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
          if (_idle_watchdog_gen.load() != my_gen) {
            BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog: a newer launch took over - leaving it alone"sv;
            return;
          }
          if (proc.running() > 0) {
            // §IDLE-KEEP-STEAM（app_release_policy.h）：Steam 遊戲不在 Job Object 裡，terminate() 關不到它，只會讓 host
            // 忘了這一場（client 的「結束」看到 currentgame=0 就不送 /cancel，遊戲一直開著）。遊戲還在跑時只放掉擁有者，
            // app 狀態留給之後的 /cancel／/resume；Steam 看門狗照常監看，遊戲自己結束時一樣收掉場次。
            const auto lister = proc.steam_game_pid_lister();
            const size_t game_pids = lister ? lister().size() : 0;
            if (idle_release_action(proc.is_running_steam_source(), proc._vr_pcvr, game_pids > 0) == idle_release_e::keep_app) {
              BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog: keeping Steam app \""sv << proc._app.name << "\" (app_id="sv << proc._app_id
                              << ", "sv << game_pids << " game process(es) still running) - releasing the owner only; "
                                                      "/cancel closes the game, /resume picks it up again"sv;
              proc.clear_owner_uuid();
            } else {
              BOOST_LOG(info) << "[VIPLE-MULTI] idle watchdog → terminate() "
                                 "to fully release server state"sv;
              proc.terminate();
            }
          }
          display_device::revert_configuration();
        }).detach();
        return;
      }
      BOOST_LOG(debug) << "[VIPLE-MULTI] idle watchdog cancelled gen="sv << my_gen;
    }).detach();
  }

  void proc_t::stop_idle_watchdog_() {
    // §M.1.f.2 — cancel the in-flight idle watchdog (if any).  We do not
    // join; see comment in start_idle_watchdog_ on deadlock risk.
    ++_idle_watchdog_gen;
  }

  std::unique_lock<std::recursive_mutex> proc_t::lock_state() {
    return std::unique_lock<std::recursive_mutex>(_state_mutex);
  }

  void proc_t::adopt_app_list(proc_t &&fresh, bool list_only) {
    // §REVIEW-1111：Web UI 存 app 清單時原本把整個 proc 換掉，沒有拿鎖。有 app 在跑（串流中）時這會把 _app_id、
    // placebo、_vr_pcvr、行程控制代碼一起清成新物件的空值：控制執行緒下一圈看到 running()==0 就把串流收掉，
    // 而且沒有經過 terminate()，VR 編排器停不下來，下一次 /launch 回 503。有東西在跑時只換清單。
    //
    // 鎖的順序（§APPS-LOCK，三條路徑都一樣）：先 _state_mutex 再 _apps_mutex。_state_mutex 讓 execute() 讀 _apps 時
    // 清單不會被換掉（它不拿 _apps_mutex）；_apps_mutex 擋 get_apps()／get_app_image() 的複製。
    // 持有 _apps_mutex 的區段只做搬移，不呼叫任何會再拿鎖的東西。
    std::lock_guard<std::recursive_mutex> state_lk(_state_mutex);
    const bool running = _app_id > 0 || placebo;
    if (running || list_only) {
      if (running) {
        BOOST_LOG(info) << "App list reloaded while an app is running: replaced the list only ("sv << fresh._apps.size() << " apps)"sv;
      }
      // §VR-LIST-FRESH（list_only）：背景自動重建（apps.json 沒有變，只有 Steam 那一部分變了）。整個物件換掉會連 _env、
      // _app 一起換，而 HTTP、tray、看門狗執行緒讀那些成員時不一定拿著 _state_mutex；沒有人按存檔的時候不冒這個險。
      // §APPS-LOCK：/applist、/appasset、/launch 的查找在別的執行緒讀 _apps（get_apps()、get_app_image()）
      std::lock_guard<std::mutex> apps_lk(_apps_mutex);
      _apps = std::move(fresh._apps);
      return;
    }
    std::lock_guard<std::mutex> apps_lk(_apps_mutex);  // §APPS-LOCK：整個換掉時 _apps 也跟著換
    // §REVIEW-1215 SV-R019：不修——這個整體 move 指派會在 _app_snap_mutex／_owner_mutex 之外改寫 _app_snap 與 _owner_*，
    // 和只拿那兩把鎖的讀取端（tray、/serverinfo）有極窄的競爭。要修得在這裡再拿兩把鎖，動到行程狀態的鎖順序，沒有實測不動。
    *this = std::move(fresh);
    publish_app_snap_();  // §REVIEW-1213 M15：快照跟著換（_app_snap_mutex 是葉子鎖，持有 _apps_mutex 時拿也不會反向）
  }

  std::vector<ctx_t> proc_t::get_apps() const {
    std::lock_guard<std::mutex> apps_lk(_apps_mutex);  // §APPS-LOCK
    return _apps;
  }

  // Gets application image from application list.
  // Returns image from assets directory if found there.
  // Returns default image if image configuration is not set.
  // Returns http content-type header compatible image type.
  std::string proc_t::get_app_image(int app_id) {
    // §APPS-LOCK：只在鎖內找出路徑；驗證要讀檔，放到鎖外
    std::string app_image_path;
    {
      const auto id = std::to_string(app_id);
      std::lock_guard<std::mutex> apps_lk(_apps_mutex);
      auto iter = std::find_if(_apps.begin(), _apps.end(), [&id](const auto &app) {
        return app.id == id;
      });
      if (iter != _apps.end()) {
        app_image_path = iter->image_path;
      }
    }

    return validate_app_image_path(app_image_path);
  }

  std::string proc_t::get_last_run_app_name() {
    return app_snap_().name;  // §REVIEW-1213 M15
  }

  proc_t::~proc_t() {
    // It's not safe to call terminate() here because our proc_t is a static variable
    // that may be destroyed after the Boost loggers have been destroyed. Instead,
    // we return a deinit_t to main() to handle termination when we're exiting.
    // Once we reach this point here, termination must have already happened.
    assert(!placebo);
    assert(!_process.running());
  }

  template<class It>
  It find_match(It begin, It end) {
    int stack = 0;

    // §REVIEW-1111：原本先 ++begin 再解參考，才檢查是不是到結尾——`$(` 沒有對應的 `)` 時會讀到字串結尾之後。
    for (; begin != end; ++begin) {
      if (*begin == '(') {
        ++stack;
      } else if (*begin == ')') {
        --stack;
      }
      if (stack == 0) {
        break;
      }
    }

    if (begin == end) {
      throw std::out_of_range("Missing closing bracket \')\'");
    }
    return begin;
  }

  std::string parse_env_val(boost::process::v1::native_environment &env, const std::string_view &val_raw) {
    auto pos = val_raw.data();
    auto val_raw_end = val_raw.data() + val_raw.size();
    auto dollar = std::find(pos, val_raw_end, '$');

    std::stringstream ss;

    while (dollar != val_raw_end) {
      auto next = dollar + 1;
      if (next != val_raw_end) {
        switch (*next) {
          case '(':
            {
              ss.write(pos, (dollar - pos));
              auto var_begin = next + 1;
              auto var_end = find_match(next, val_raw_end);
              auto var_name = std::string {var_begin, var_end};

#ifdef _WIN32
              // Windows treats environment variable names in a case-insensitive manner,
              // so we look for a case-insensitive match here. This is critical for
              // correctly appending to PATH on Windows.
              auto itr = std::find_if(env.cbegin(), env.cend(), [&](const auto &e) {
                return boost::iequals(e.get_name(), var_name);
              });
              if (itr != env.cend()) {
                // Use an existing case-insensitive match
                var_name = itr->get_name();
              }
#endif

              ss << env[var_name].to_string();

              pos = var_end + 1;
              next = var_end;

              break;
            }
          case '$':
            ss.write(pos, (next - pos));
            pos = next + 1;
            ++next;
            break;
        }

        dollar = std::find(next, val_raw_end, '$');
      } else {
        dollar = next;
      }
    }

    ss.write(pos, (dollar - pos));

    return ss.str();
  }

  namespace {
    // §REVIEW-1215 R019：Windows 的 fs::path(std::string)／.string() 走 ANSI code page，但 app_image_path 是 UTF-8；
    // 邊界一律用 utf_utils 轉換。非 Windows 的路徑本來就是 UTF-8 bytes，直接轉換。
#ifdef _WIN32
    std::filesystem::path app_fs_path_from_utf8(const std::string &s) {
      return std::filesystem::path {utf_utils::from_utf8(s)};
    }

    std::string app_fs_path_to_utf8(const std::filesystem::path &p) {
      return utf_utils::to_utf8(p.wstring());
    }
#else
    std::filesystem::path app_fs_path_from_utf8(const std::string &s) {
      return std::filesystem::path {s};
    }

    std::string app_fs_path_to_utf8(const std::filesystem::path &p) {
      return p.string();
    }
#endif

    // 只讀檔案開頭 n bytes（讀不到或不足就回較短的字串）
    std::string read_app_file_head(const std::filesystem::path &p, size_t n) {
      std::string out(n, '\0');
      std::ifstream file(p, std::ios::binary);
      if (!file) {
        return {};
      }
      file.read(out.data(), (std::streamsize) n);
      out.resize((size_t) file.gcount());
      return out;
    }

    bool has_png_magic(std::string_view data) {
      static constexpr std::array<unsigned char, 8> PNG_SIGNATURE = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
      };
      return data.size() >= PNG_SIGNATURE.size() &&
             std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), data.begin(),
                        [](unsigned char a, char b) {
                          return a == (unsigned char) b;
                        });
    }

    bool has_jpeg_magic(std::string_view data) {
      return data.size() >= 3 &&
             (unsigned char) data[0] == 0xFF &&
             (unsigned char) data[1] == 0xD8 &&
             (unsigned char) data[2] == 0xFF;
    }
  }  // namespace

  /**
   * @brief Validates a path whether it is a valid PNG.
   * @param path The path to the PNG file.
   * @return true if the file has a valid PNG signature, false otherwise.
   */
  bool check_valid_png(const std::filesystem::path &path) {
    // PNG signature as defined in PNG specification
    // http://www.libpng.org/pub/png/spec/1.2/PNG-Structure.html
    return has_png_magic(read_app_file_head(path, 8));
  }

  // VipleStream H Phase 2: Steam library covers are JPEG not PNG.
  // Validate via magic bytes: JPEG starts with FF D8 FF (SOI marker).
  bool check_valid_jpeg(const std::filesystem::path &path) {
    return has_jpeg_magic(read_app_file_head(path, 3));
  }

  std::string validate_app_image_path(std::string app_image_path) {
    if (app_image_path.empty()) {
      return DEFAULT_APP_IMAGE_PATH;
    }

    const std::filesystem::path app_path = app_fs_path_from_utf8(app_image_path);

    // get the image extension and convert it to lowercase
    auto image_extension = app_path.extension().string();
    boost::to_lower(image_extension);

    // VipleStream H Phase 2: also accept .jpg / .jpeg — Steam's local
    // librarycache uses JPEG for header.jpg / library_600x900.jpg and
    // we auto-populate image_path to those. Upstream Sunshine only
    // accepted .png which silently rejected every Steam cover and
    // substituted the generic placeholder. The appasset HTTP handler
    // picks Content-Type at send time based on the actual extension.
    const bool is_png  = (image_extension == ".png");
    const bool is_jpeg = (image_extension == ".jpg" || image_extension == ".jpeg");
    if (!is_png && !is_jpeg) {
      return DEFAULT_APP_IMAGE_PATH;
    }

    // §STEAM-ART：Steam 的 librarycache 會把 PNG 存成 .jpg（11-03 host 實測 DeoVR 的 library_600x900.jpg
    // 檔頭是 PNG），只照副檔名檢查會把它當壞檔換成預設圖。副檔名只用來篩「是圖片」，內容兩種格式都接受；
    // appasset 依檔頭決定 Content-Type。
    auto validate_magic = [&](const std::filesystem::path &p) -> bool {
      return check_valid_png(p) || check_valid_jpeg(p);
    };

    // check if image is in assets directory
#if defined(VIPLE_PORTABLE_ASSETS)
    if (auto full_image_path = app_fs_path_from_utf8(portable_asset("")) / app_path; std::filesystem::exists(full_image_path)) {
#else
    if (auto full_image_path = app_fs_path_from_utf8(SUNSHINE_ASSETS_DIR) / app_path; std::filesystem::exists(full_image_path)) {
#endif
      if (!validate_magic(full_image_path)) {
        BOOST_LOG(warning) << "Invalid " << (is_png ? "PNG" : "JPEG") << " app image: "sv << loggable::file(app_fs_path_to_utf8(full_image_path));
        BOOST_LOG(debug) << "app image path ["sv << app_fs_path_to_utf8(full_image_path) << ']';
        return DEFAULT_APP_IMAGE_PATH;
      }
      return app_fs_path_to_utf8(full_image_path);
    }

    if (app_image_path == "./assets/steam.png") {
      // handle old default steam image definition
#if defined(VIPLE_PORTABLE_ASSETS)
      return portable_asset("/steam.png");
#else
      return SUNSHINE_ASSETS_DIR "/steam.png";
#endif
    }

    // §REVIEW-1215 R019：不修——封面改走主控台使用者身分的安全讀檔會拒絕經連結或非本機磁碟的 Steam 收藏庫，
    // 讀不到時封面換成預設圖、app id 也跟著變（id 含圖檔雜湊），已存的 app id 會對不上；維持原本的讀法。
    // check if specified image exists
    if (std::error_code code; !std::filesystem::exists(app_path, code)) {
      // return default box image if image does not exist
      BOOST_LOG(warning) << "Couldn't find app image: "sv << loggable::file(app_image_path);
      BOOST_LOG(debug) << "app image path ["sv << app_image_path << ']';
      return DEFAULT_APP_IMAGE_PATH;
    }

    if (!validate_magic(app_path)) {
      BOOST_LOG(warning) << "Invalid " << (is_png ? "PNG" : "JPEG") << " app image: "sv << loggable::file(app_image_path);
      BOOST_LOG(debug) << "app image path ["sv << app_image_path << ']';
      return DEFAULT_APP_IMAGE_PATH;
    }

    // image is valid; return path verbatim so appasset can serve the bytes
    return app_image_path;
  }

  std::optional<std::string> calculate_sha256(const std::string &filename) {
    crypto::md_ctx_t ctx {EVP_MD_CTX_create()};
    if (!ctx) {
      return std::nullopt;
    }

    if (!EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr)) {
      return std::nullopt;
    }

    // Read file and update calculated SHA
    char buf[1024 * 16];
    std::ifstream file(filename, std::ifstream::binary);
    while (file.good()) {
      file.read(buf, sizeof(buf));
      if (!EVP_DigestUpdate(ctx.get(), buf, file.gcount())) {
        return std::nullopt;
      }
    }
    file.close();

    unsigned char result[SHA256_DIGEST_LENGTH];
    if (!EVP_DigestFinal_ex(ctx.get(), result, nullptr)) {
      return std::nullopt;
    }

    // Transform byte-array to string
    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    for (const auto &byte : result) {
      ss << std::setw(2) << (int) byte;
    }
    return ss.str();
  }

  uint32_t calculate_crc32(const std::string &input) {
    boost::crc_32_type result;
    result.process_bytes(input.data(), input.length());
    return result.checksum();
  }

  std::tuple<std::string, std::string> calculate_app_id(const std::string &app_name, std::string app_image_path, int index) {
    // Generate id by hashing name with image data if present
    std::vector<std::string> to_hash;
    to_hash.push_back(app_name);
    auto file_path = validate_app_image_path(app_image_path);
    if (file_path != DEFAULT_APP_IMAGE_PATH) {
      auto file_hash = calculate_sha256(file_path);
      if (file_hash) {
        to_hash.push_back(file_hash.value());
      } else {
        // Fallback to just hashing image path
        to_hash.push_back(file_path);
      }
    }

    // Create combined strings for hash
    std::stringstream ss;
    for_each(to_hash.begin(), to_hash.end(), [&ss](const std::string &s) {
      ss << s;
    });
    auto input_no_index = ss.str();
    ss << index;
    auto input_with_index = ss.str();

    // CRC32 then truncate to signed 32-bit range due to client limitations
    // §REVIEW-1111：abs(INT_MIN) 是未定義行為（CRC 剛好是 0x80000000 時）。其餘的值結果和原本相同。
    const auto crc_id = [](const std::string &s) {
      const int64_t v = (int32_t) calculate_crc32(s);
      return std::to_string(v == INT32_MIN ? (int64_t) INT32_MAX : (v < 0 ? -v : v));
    };
    auto id_no_index = crc_id(input_no_index);
    auto id_with_index = crc_id(input_with_index);

    return std::make_tuple(id_no_index, id_with_index);
  }

#ifdef _WIN32
  namespace {
    // §VR-LIST-FRESH：目前這份 app 清單是照哪一個 Steam 狀態建的（parse() 寫、refresh_steam_if_changed() 比）。
    // 這把鎖只保護下面三個變數，持有時不拿 _state_mutex／_apps_mutex，也不呼叫 parse()／adopt_app_list()。
    std::mutex g_list_inputs_mtx;
    std::optional<::vr::list_fresh::inputs_t> g_list_inputs;
    /// parse() 剛算出來、還沒有變成現行清單的那一份。清單真的換上去之後才由 commit_list_inputs() 記成 g_list_inputs：
    /// parse() 在 Steam 那一段之後失敗的話，舊清單還在用，不能記成「已經照新狀態建過」
    std::optional<::vr::list_fresh::inputs_t> g_list_inputs_parsed;
    /// 照這個狀態重建過、但清單沒有變成它（parse 失敗）：同一個狀態不要每一輪都重試
    std::optional<::vr::list_fresh::inputs_t> g_list_inputs_failed;
    /// parse()＋adopt_app_list()＋commit_list_inputs() 當成一個動作：Web UI 存檔（HTTP 執行緒）和背景重建（編排器執行緒）
    /// 同時跑的話，兩邊的「剛算出來的狀態」會互相蓋掉，而且比較舊的那一份清單可能後換上去。
    /// 順序：這把最先拿，之後才是 _state_mutex → _apps_mutex；持有 _state_mutex 的路徑（execute／terminate）不會拿這把。
    std::mutex g_list_rebuild_mtx;

    /// @param enqueue true＝商店快取沒有的遊戲排進背景查詢（只在背景執行緒這樣叫）；false＝只讀快取
    ::vr::list_fresh::inputs_t steam_list_inputs(const viple::steam::Result &scan, const std::map<std::string, std::string> &vr_ids, bool vr_apps, bool enqueue) {
      ::vr::list_fresh::inputs_t in;
      in.vr_manifest = vr_ids;
      for (const auto &sa : scan.apps) {
        in.installed.insert(sa.app_id);
        in.has_loc_names = in.has_loc_names || !sa.loc_names.empty();
      }
      if (vr_apps) {
        for (const auto &id : ::vr::list_fresh::store_candidates(in.installed, in.vr_manifest)) {
          const auto only = enqueue ? ::vr::storecats::vr_only(id, true) : ::vr::storecats::vr_only_cached(id);
          if (only && *only) {
            in.store_vr_only.insert(id);
          }
        }
      }
      return in;
    }

    void commit_list_inputs() {
      std::lock_guard lk(g_list_inputs_mtx);
      if (g_list_inputs_parsed) {
        g_list_inputs = std::move(*g_list_inputs_parsed);
        g_list_inputs_parsed.reset();
      }
    }
  }  // namespace
#endif

#if defined(__linux__)
  namespace {
    /// §VR-LINUX-STEAM：Linux 的 VR App 清單只在 vr_pcvr=enabled 且 vr_linux_capture 開著時有
    bool linux_vr_list_enabled() {
      // 2026-12-07 起 vr_linux_capture 預設開：這台真的能做 PCVR（NVIDIA、PTX）才列
      return config::vr.pcvr == config::vr_t::pcvr_e::enabled && config::vr.linux_capture && ::vr::platform::pcvr_available(nullptr);
    }

    struct linux_vr_game_t {
      std::string app_id;
      std::string name;
      std::string image;
      std::string install_dir;
      std::vector<locnames_policy::alias_t> loc_names;  // §LOCNAMES
    };

    /// §LOCNAMES：[VIPLE-LOCNAMES] 上次印的 (有名稱的遊戲數, 遊戲總數)，數量沒變不重印（snapshot 會被背景檢查反覆呼叫）
    std::mutex g_locnames_log_mtx;
    std::optional<std::pair<std::size_t, std::size_t>> g_locnames_logged;

    /// §VR-LINUX-STEAM：同一份掃描結果給 VR 清單、一般清單與清單指紋共用（parse() 與背景檢查都走這裡，不各掃各的）
    struct linux_steam_snapshot_t {
      bool root_found = false;
      bool steam_exe_found = false;
      bool vr_enabled = false;
      std::vector<platf::linux_vr::steam_app_t> scanned;
      std::vector<linux_vr_game_t> vr_games;
      std::map<std::string, std::optional<bool>> vr_only;  ///< appid → 商店分類 54（只讀快取，沒有就排背景查）
    };

    /**
     * @brief §VR-LINUX-STEAM：掃這台主機的 Steam 收藏庫一次。
     *
     * 只讀檔與商店分類快取：快取沒有的遊戲排進不急的背景查詢（不在這個執行緒上連網），查到之後由
     * refresh_steam_if_changed() 重建清單。Proton、Steam Linux Runtime、Legacy Steam Runtime 等工具不進任何清單；
     * VR 遊戲（商店分類 52/53/54，或 steamapps.vrmanifest／vr_shortcuts）只在 VR 清單開著時才算。
     */
    linux_steam_snapshot_t linux_steam_snapshot() {
      linux_steam_snapshot_t s;
      s.vr_enabled = linux_vr_list_enabled();
      const auto root = platf::linux_vr::find_steam_root_from_env();
      if (root.empty()) {
        return s;
      }
      s.root_found = true;
      s.scanned = platf::linux_vr::scan_steam_apps(root);
      // §LOCNAMES：掃描器只回統計（這個檔案不依賴 Boost），數量有變才在這裡印一行（不印遊戲名）
      if (const auto loc = platf::linux_vr::last_locnames_stats(); loc.valid) {
        std::lock_guard lk(g_locnames_log_mtx);
        const std::pair<std::size_t, std::size_t> counts {loc.games_with_names, loc.games_total};
        if (!g_locnames_logged || *g_locnames_logged != counts) {
          BOOST_LOG(info) << "[VIPLE-LOCNAMES] " << loc.games_with_names << " of " << loc.games_total
                          << " Steam games have localized names (parse " << loc.parse_ms << " ms)";
          g_locnames_logged = counts;
        }
      }
      s.steam_exe_found = !platf::linux_vr::find_in_path("steam", std::getenv("PATH")).empty();
      if (s.vr_enabled) {
        const auto vr_ids = platf::linux_vr::vr_manifest_app_ids(root);
        const auto vr_shortcuts = ::vr::shortcuts::parse_warned(config::vr.shortcuts, {});
        const auto has_shortcut = [&](const std::string &app_id) {
          for (const auto &e : vr_shortcuts) {
            if (e.app_id == app_id) {
              return true;
            }
          }
          return false;
        };
        for (const auto &a : s.scanned) {
          // §VR-COMPAT：協商時查相容性紀錄要知道遊戲現在的 build（這裡在編排器的維護執行緒上，協商只讀記憶體）
          ::vr::compat::note_buildid((uint32_t) std::strtoul(a.app_id.c_str(), nullptr, 10), a.buildid);
          if (!::vr::storecats::app_id_ok(a.app_id)) {
            continue;
          }
          ::vr::list_fresh::linux_vr_evidence_t ev;
          ev.steam_tool = platf::linux_vr::is_steam_tool(a);
          ev.in_vrmanifest = vr_ids.count(a.app_id) != 0;
          ev.in_vr_shortcut = has_shortcut(a.app_id);
          if (!ev.steam_tool) {
            ev.store_vr = ::vr::storecats::store_vr(a.app_id, true);
          }
          if (::vr::list_fresh::linux_vr_decide(ev) == ::vr::list_fresh::linux_vr_decision_e::include) {
            s.vr_games.push_back({a.app_id, a.name, a.image, a.install_dir.string(), a.loc_names});
          }
        }
      }
      // §VR-LINUX-STEAM：一般清單不看商店的 52/53，只看分類 54（VR Only）與 VR 清單是否已經列了它。
      // VR 清單關著時這裡也要查，才知道哪幾款只能用 VR 玩、不該列成平面遊戲。
      for (const auto &a : s.scanned) {
        if (!::vr::storecats::app_id_ok(a.app_id) || platf::linux_vr::is_steam_tool(a)) {
          continue;
        }
        s.vr_only[a.app_id] = ::vr::storecats::vr_only(a.app_id, true);
      }
      return s;
    }

    /// 清單內容的指紋：掃到什麼遊戲、VR 清單有哪些、商店 VR Only、steam 執行檔在不在、VR 清單開關有變才重建。
    /// 商店查詢從未知（nullopt）變成 false 不影響清單，不算變。
    std::string linux_steam_signature(const linux_steam_snapshot_t &s) {
      std::string out = std::string(s.vr_enabled ? "vr=1\n" : "vr=0\n") + (s.steam_exe_found ? "steam=1\n" : "steam=0\n");
      // §LOCNAMES：第一次讀到名稱時重建一次；名稱內容變了不算（跟 Windows 的 inputs_t 同一規則）
      out += std::any_of(s.scanned.begin(), s.scanned.end(), [](const auto &a) {
               return !a.loc_names.empty();
             }) ? "loc=1\n" : "loc=0\n";
      std::set<std::string> vr_listed;
      for (const auto &g : s.vr_games) {
        vr_listed.insert(g.app_id);
      }
      std::vector<const platf::linux_vr::steam_app_t *> sorted;
      sorted.reserve(s.scanned.size());
      for (const auto &a : s.scanned) {
        sorted.push_back(&a);
      }
      std::sort(sorted.begin(), sorted.end(), [](const auto *a, const auto *b) {
        return a->app_id < b->app_id;
      });
      for (const auto *a : sorted) {
        out += a->app_id;
        out += '\t';
        out += a->name;
        out += '\t';
        out += a->image;
        out += '\t';
        out += a->install_dir.string();
        out += vr_listed.count(a->app_id) != 0 ? "\tvr=1" : "\tvr=0";
        const auto only = s.vr_only.find(a->app_id);
        out += (only != s.vr_only.end() && only->second && *only->second) ? "\tonly=1\n" : "\tonly=0\n";
      }
      return out;
    }

    /// 現行清單是照哪一份 Steam 狀態建的（parse() 寫、refresh_steam_if_changed() 比）
    std::mutex g_linux_vr_sig_mtx;
    std::optional<std::string> g_linux_vr_sig;
    /// parse()＋adopt_app_list() 當成一個動作（Web UI 存檔與背景重建不交錯）；這把最先拿
    std::mutex g_linux_list_rebuild_mtx;
  }  // namespace
#endif

  std::optional<proc::proc_t> parse(const std::string &file_name) {
    pt::ptree tree;
#ifdef _WIN32
    {
      std::lock_guard lk(g_list_inputs_mtx);
      g_list_inputs_parsed.reset();  // §VR-LIST-FRESH：上一次沒有用掉的不留給這一次
    }
#endif

    try {
      pt::read_json(file_name, tree);

      auto &apps_node = tree.get_child("apps"s);
      auto &env_vars = tree.get_child("env"s);

      auto this_env = boost::this_process::environment();

      for (auto &[name, val] : env_vars) {
        this_env[name] = parse_env_val(this_env, val.get_value<std::string>());
      }

      std::set<std::string> ids;
      std::vector<proc::ctx_t> apps;
      int i = 0;
      for (auto &[_, app_node] : apps_node) {
        proc::ctx_t ctx;

        auto prep_nodes_opt = app_node.get_child_optional("prep-cmd"s);
        auto detached_nodes_opt = app_node.get_child_optional("detached"s);
        auto exclude_global_prep = app_node.get_optional<bool>("exclude-global-prep-cmd"s);
        auto output = app_node.get_optional<std::string>("output"s);
        auto name = parse_env_val(this_env, app_node.get<std::string>("name"s));
        auto cmd = app_node.get_optional<std::string>("cmd"s);
        auto image_path = app_node.get_optional<std::string>("image-path"s);
        auto working_dir = app_node.get_optional<std::string>("working-dir"s);
        auto elevated = app_node.get_optional<bool>("elevated"s);
        auto auto_detach = app_node.get_optional<bool>("auto-detach"s);
        auto wait_all = app_node.get_optional<bool>("wait-all"s);
        auto exit_timeout = app_node.get_optional<int>("exit-timeout"s);

        std::vector<proc::cmd_t> prep_cmds;
        if (!exclude_global_prep.value_or(false)) {
          prep_cmds.reserve(config::sunshine.prep_cmds.size());
          for (auto &prep_cmd : config::sunshine.prep_cmds) {
            auto do_cmd = parse_env_val(this_env, prep_cmd.do_cmd);
            auto undo_cmd = parse_env_val(this_env, prep_cmd.undo_cmd);

            prep_cmds.emplace_back(
              std::move(do_cmd),
              std::move(undo_cmd),
              std::move(prep_cmd.elevated)
            );
          }
        }

        if (prep_nodes_opt) {
          auto &prep_nodes = *prep_nodes_opt;

          prep_cmds.reserve(prep_cmds.size() + prep_nodes.size());
          for (auto &[_, prep_node] : prep_nodes) {
            auto do_cmd = prep_node.get_optional<std::string>("do"s);
            auto undo_cmd = prep_node.get_optional<std::string>("undo"s);
            auto elevated = prep_node.get_optional<bool>("elevated");

            prep_cmds.emplace_back(
              parse_env_val(this_env, do_cmd.value_or("")),
              parse_env_val(this_env, undo_cmd.value_or("")),
              std::move(elevated.value_or(false))
            );
          }
        }

        std::vector<std::string> detached;
        if (detached_nodes_opt) {
          auto &detached_nodes = *detached_nodes_opt;

          detached.reserve(detached_nodes.size());
          for (auto &[_, detached_val] : detached_nodes) {
            detached.emplace_back(parse_env_val(this_env, detached_val.get_value<std::string>()));
          }
        }

        if (output) {
          ctx.output = parse_env_val(this_env, *output);
        }

        if (cmd) {
          ctx.cmd = parse_env_val(this_env, *cmd);
        }

        if (working_dir) {
          ctx.working_dir = parse_env_val(this_env, *working_dir);
#ifdef _WIN32
          // The working directory, unlike the command itself, should not be quoted
          // when it contains spaces. Unlike POSIX, Windows forbids quotes in paths,
          // so we can safely strip them all out here to avoid confusing the user.
          boost::erase_all(ctx.working_dir, "\"");
#endif
        }

        if (image_path) {
          ctx.image_path = parse_env_val(this_env, *image_path);
        }

        ctx.elevated = elevated.value_or(false);
        ctx.auto_detach = auto_detach.value_or(true);
        ctx.wait_all = wait_all.value_or(true);
        ctx.exit_timeout = std::chrono::seconds {exit_timeout.value_or(5)};

        auto possible_ids = calculate_app_id(name, ctx.image_path, i++);
        if (ids.count(std::get<0>(possible_ids)) == 0) {
          // Avoid using index to generate id if possible
          ctx.id = std::get<0>(possible_ids);
        } else {
          // Fallback to include index on collision
          ctx.id = std::get<1>(possible_ids);
        }
        ids.insert(ctx.id);

        ctx.name = std::move(name);
        ctx.prep_cmds = std::move(prep_cmds);
        ctx.detached = std::move(detached);

        apps.emplace_back(std::move(ctx));
      }

#ifdef _WIN32
      // VipleStream Phase 2 of Steam auto-import: augment in-memory
      // apps list with installed Steam games. 5-minute cache inside the
      // scanner — a scan costs a few ms per game (hundreds of ms for a
      // library with hundreds of games), and users editing apps.json via
      // Web UI trigger a refresh, so it must not run on every parse().
      //
      // Merge rules:
      //   - only append Steam apps whose name doesn't clash with an
      //     already-loaded manual entry (user may have hand-crafted
      //     a "Counter-Strike 2" launcher with custom prep-cmds; keep
      //     theirs)
      //   - each Steam ctx_t is tagged `source = "steam"` +
      //     `steam_app_id` + `steam_owners` so the /applist endpoint
      //     (Phase 3) can expose provenance to clients
      //   - `cmd = steam://rungameid/<AppID>` lets Steam handle
      //     DRM / overlay / cloud save transparently
      //   - image_path prefers library_600x900 (cover art), falls
      //     back to header.jpg
      if (auto steam_result = viple::steam::scan_cached()) {
        // Build set of lowercased manual app names to detect collisions.
        std::set<std::string> manual_names;
        for (const auto &m : apps) {
          std::string lower = m.name;
          std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
          manual_names.insert(std::move(lower));
        }
        int steam_added = 0, steam_skipped = 0;
        // VipleStream 2.0 §VR M1b V5（S1-16、§D.12）：只在 vr_pcvr=enabled 時改變 app 清單
        // （disabled／stub 與 M1b 之前逐字相同，ops-M7）：250820 不當平面 app，改合成「SteamVR Home」；
        // steamapps.vrmanifest 裡的 VR 遊戲帶 vr_launch_url。
        // §VR-SHORTCUT：vr_shortcuts 裡的 app 也視為 VR。2D 的 cmd 仍是 steam://rungameid/<id>。
        const bool vr_apps = config::vr.pcvr == config::vr_t::pcvr_e::enabled;
        const auto vr_ids = vr_apps ? ::vr::platform::vr_manifest_app_ids(true) : std::map<std::string, std::string> {};
        // §VR-LIST-FRESH：這份清單照哪一個 Steam 狀態建的。這裡只讀商店快取、不排查詢（parse() 在啟動初期也會被呼叫）；
        // 沒查過的遊戲由 refresh_steam_if_changed() 在背景排，查到 VR Only 之後它會再重建一次清單。
        const auto list_inputs = steam_list_inputs(*steam_result, vr_ids, vr_apps, false);
        // 語法警告在 apply_config 印過；重掃不重印。pcvr 沒開就不解析、不套用。
        const auto vr_shortcuts = vr_apps ? ::vr::shortcuts::parse_warned(config::vr.shortcuts, {}) : std::vector<::vr::shortcuts::entry_t> {};
        const auto shortcut_for = [&](const std::string &app_id) -> const ::vr::shortcuts::entry_t * {
          for (const auto &e : vr_shortcuts) {
            if (e.app_id == app_id) {
              return &e;
            }
          }
          return nullptr;
        };
        // 含名稱衝突、250820：有掃到就不算「沒安裝」
        std::set<std::string> shortcut_installed;
        for (const auto &sa : steam_result->apps) {
          // 只認這一個編號。Linux 用的名稱比對（Proton 開頭等）在 Windows 沒有對象，只會誤傷同名的遊戲
          if (sa.app_id == ::vr::list_fresh::k_steamworks_common_app_id) {
            continue;
          }
          if (vr_apps) {
            shortcut_installed.insert(sa.app_id);
          }
          if (vr_apps && sa.app_id == "250820") {
            proc::ctx_t ctx;
            ctx.name = "SteamVR Home";
            ctx.image_path = !sa.image_library.empty() ? sa.image_library : sa.image_header;
            ctx.source = "steam";
            ctx.steam_app_id = sa.app_id;
            ctx.steam_owners = sa.owners;
            ctx.loc_names = sa.loc_names;  // §LOCNAMES
            ctx.vr_class = true;
            ctx.auto_detach = true;
            ctx.wait_all = false;
            ctx.elevated = false;
            ctx.exit_timeout = std::chrono::seconds {5};
            auto vr_ids_tuple = calculate_app_id(ctx.name, ctx.image_path, i++);
            ctx.id = ids.count(std::get<0>(vr_ids_tuple)) == 0 ? std::get<0>(vr_ids_tuple) : std::get<1>(vr_ids_tuple);
            ids.insert(ctx.id);
            apps.emplace_back(std::move(ctx));
            steam_added++;
            continue;
          }
          const std::string name = ::vr::list_fresh::trim_app_name(sa.name);
          std::string lower = name;
          std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
          if (name.empty() || manual_names.count(lower)) {
            steam_skipped++;
            // 手動 app 同名時這筆 Steam ctx 不會進清單，shortcut 也套不上去
            if (shortcut_for(sa.app_id)) {
              BOOST_LOG(info) << "[VIPLE-VR-SHORTCUT] app=" << sa.app_id << " \"" << name
                              << "\" skipped: a manual app has the same name";
            }
            continue;
          }
          proc::ctx_t ctx;
          ctx.name         = name;
          ctx.cmd          = sa.launch_url;
          ctx.steam_install_dir = sa.install_dir;  // §STEAM-QUIT
          ctx.image_path   = !sa.image_library.empty() ? sa.image_library : sa.image_header;
          ctx.source                 = "steam";
          ctx.steam_app_id           = sa.app_id;
          ctx.steam_owners           = sa.owners;
          ctx.steam_last_played      = sa.last_played;
          ctx.steam_playtime_minutes = sa.playtime_minutes;
          ctx.loc_names            = sa.loc_names;  // §LOCNAMES（不清單指紋、不改 app id：見 ctx_t）
          if (const auto vr_it = vr_ids.find(sa.app_id); vr_apps && vr_it != vr_ids.end()) {
            ctx.vr_launch_url = "steam://launch/" + sa.app_id + "/" + vr_it->second;  // "VR" 或 "openxr"
          }
          if (const auto *sc = shortcut_for(sa.app_id)) {
            // 不在 vrmanifest：rungameid 是「這是 VR」的標記，也是 -applaunch 失敗時的退路。
            // 已在 vrmanifest：保留官方 VR 網址當退路；有參數時啟動仍先走 -applaunch。pad 也照 shortcut。
            if (ctx.vr_launch_url.empty()) {
              ctx.vr_launch_url = "steam://rungameid/" + sa.app_id;
            }
            ctx.vr_launch_args = sc->args;
            ctx.vr_pad = ::vr::shortcuts::pad_name(sc->pad);
            BOOST_LOG(info) << "[VIPLE-VR-SHORTCUT] app=" << sa.app_id << " \"" << sa.name << "\" pad=" << ctx.vr_pad
                            << " args=\"" << sc->args << '"';
          } else if (ctx.vr_launch_url.empty() && list_inputs.store_vr_only.count(sa.app_id) != 0) {
            // §VR-LIST-FRESH：商店分類是 VR Only、Steam 還沒把它寫進 vrmanifest（剛裝好，SteamVR 還沒啟動過）。
            // 當成平面遊戲的話，頭盔點它會走平面啟動：遊戲自己帶起 SteamVR、找不到我們的頭盔。先列成 VR 遊戲，
            // VR 啟動走 rungameid（不知道它登記的是 /VR 還是 /openxr）；SteamVR 與頭盔就緒後編排器才開遊戲。
            // 這種項目的記號是「rungameid 網址＋vr_pad 是空的」（vr::list_fresh::store_only_entry）：/applist 列成
            // <VrKind>only、平面清單不列，平面 /launch 會被拒絕。
            ctx.vr_launch_url = "steam://rungameid/" + sa.app_id;
            BOOST_LOG(info) << "[VIPLE-VR-LIST] app=" << sa.app_id << " \"" << sa.name
                            << "\" is VR Only in the store but not in steamapps.vrmanifest yet: listed as a VR game";
          }

          // VipleStream H Phase 2.3: cover the "launching game" desktop
          // leak. Sunshine launches via `steam://rungameid/<AppID>`,
          // which returns instantly (steam.exe URL handler forwards
          // the launch), so from Sunshine's POV the app is "up" but
          // the game is still 5-15 s from showing. During that window
          // we're streaming the bare Windows desktop to the client.
          //
          // Fix: inject `viple-splash.exe` as a detached command that
          // brings up a topmost full-virtual-screen black window,
          // then times out (default 10 s) or exits when it detects
          // a fullscreen foreground window. Runs in parallel with the
          // steam URL launch, so the splash appears essentially
          // instantly while steam is still warming up.
          //
          // Path: viple-splash.exe is shipped next to sunshine.exe by
          // build_sunshine.cmd. Look up via the running module dir;
          // fall back to PATH lookup which Windows handles automatically
          // when we pass a bare name.
  #ifdef _WIN32
          {
            wchar_t mod[MAX_PATH] = {};
            DWORD n = GetModuleFileNameW(nullptr, mod, MAX_PATH);
            std::string splash;
            if (n > 0 && n < MAX_PATH) {
              std::filesystem::path p {mod};
              p.replace_filename("viple-splash.exe");
              if (std::filesystem::exists(p)) {
                // §REVIEW-1215 R019：p.string() 走 ANSI code page，非 ASCII 安裝路徑會變亂碼；改以 UTF-8 組命令
                splash = "\"" + utf_utils::to_utf8(p.wstring()) + "\"";
              }
            }
            if (splash.empty()) {
              splash = "viple-splash.exe";
            }
            ctx.detached.emplace_back(splash + " --timeout 12 --watch-new-window");  // §REVIEW-1103：拿不到遊戲 PID，改偵測新出現的大型視窗提早掀開
          }
  #endif
          // Steam's URL handler returns quickly, so auto-detach ON keeps
          // Sunshine from treating "steam.exe quit 0 after launch" as
          // session end. wait_all=false means don't wait for child
          // processes — Steam launches the game in its own session.
          ctx.auto_detach  = true;
          ctx.wait_all     = false;
          ctx.elevated     = false;
          ctx.exit_timeout = std::chrono::seconds {5};
          auto ids_tuple = calculate_app_id(ctx.name, ctx.image_path, i++);
          if (ids.count(std::get<0>(ids_tuple)) == 0) {
            ctx.id = std::get<0>(ids_tuple);
          } else {
            ctx.id = std::get<1>(ids_tuple);
          }
          ids.insert(ctx.id);
          apps.emplace_back(std::move(ctx));
          steam_added++;
        }
        for (const auto &e : vr_shortcuts) {
          if (shortcut_installed.count(e.app_id) == 0) {
            BOOST_LOG(info) << "[VIPLE-VR-SHORTCUT] app=" << e.app_id << " not installed";
          }
        }
        BOOST_LOG(info) << "[steam-import] merged " << steam_added
                        << " Steam apps (" << steam_skipped
                        << " skipped due to name collision with manual entries)";
        {
          std::lock_guard lk(g_list_inputs_mtx);
          g_list_inputs_parsed = list_inputs;  // §VR-LIST-FRESH：adopt_app_list 之後才生效
        }
      }
      // §VR-NETBENCH（2026-11-08）：片段檔存在時合成「VR Network Test」（只在 VR 清單；不啟動 SteamVR、不跑任何程式）
      if (config::vr.pcvr == config::vr_t::pcvr_e::enabled) {
        if (const auto clip = ::vr::netbench_clip_path(); !clip.empty() && std::filesystem::exists(clip)) {
          proc::ctx_t ctx;
          ctx.name = "VR Network Test";
          ctx.vr_class = true;
          ctx.vr_bench = true;
          ctx.auto_detach = true;
          ctx.wait_all = false;
          ctx.elevated = false;
          ctx.exit_timeout = std::chrono::seconds {1};
          auto bench_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
          ctx.id = ids.count(std::get<0>(bench_ids)) == 0 ? std::get<0>(bench_ids) : std::get<1>(bench_ids);
          ids.insert(ctx.id);
          apps.emplace_back(std::move(ctx));
          // §REVIEW-1215 R019：同類——Windows 的 path::string() 走 ANSI，log 也要用 UTF-8 輸出
          BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] app \"VR Network Test\" listed (clip " << utf_utils::to_utf8(clip.wstring()) << ')';
        }
      }
#endif

#if defined(__linux__)
      {
        const auto steam_state = linux_steam_snapshot();

        // 空的 cmd：execute() 不啟動程式。模擬頭盔連這筆，畫面來自 VXR1 或測試亮條。
        // vr_linux_capture 沒開就不把這個空 app 放進清單。
        if (steam_state.vr_enabled) {
          proc::ctx_t ctx;
          ctx.name = "Linux VR Capture";
          ctx.vr_class = true;
          ctx.auto_detach = true;
          ctx.wait_all = false;
          ctx.elevated = false;
          ctx.exit_timeout = std::chrono::seconds {1};
          auto linux_vr_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
          ctx.id = ids.count(std::get<0>(linux_vr_ids)) == 0 ? std::get<0>(linux_vr_ids) : std::get<1>(linux_vr_ids);
          ids.insert(ctx.id);
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] app \"Linux VR Capture\" id=" << ctx.id;
          apps.emplace_back(std::move(ctx));
        }

        std::set<std::string> manual_names;
        std::set<std::string> manual_names_raw;
        for (const auto &m : apps) {
          manual_names_raw.insert(m.name);
          std::string lower = m.name;
          std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
          manual_names.insert(std::move(lower));
        }

        // §VR-LINUX-STEAM：Steam 收藏庫裡的 VR 遊戲。只在 VR 清單出現（vr_class）；cmd 是空的——遊戲由編排器在 VR 場次裡
        // 經 Steam 開（steam://rungameid），結束也由編排器負責。和手動 app 同名的不列（照 Windows 的規則）
        std::set<std::string> vr_listed_ids;
        if (steam_state.vr_enabled) {
          int added = 0;
          for (const auto &g : steam_state.vr_games) {
            const std::string name = ::vr::list_fresh::trim_app_name(g.name);
            std::string lower = name;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (name.empty() || manual_names.count(lower)) {
              BOOST_LOG(info) << "[VIPLE-VR-LINUX] Steam VR game " << g.app_id << " \"" << name << "\" skipped (no name, or a manual app has the same name)";
              continue;
            }
            proc::ctx_t gctx;
            gctx.name = name;
            gctx.image_path = g.image;
            gctx.source = "steam";
            gctx.steam_app_id = g.app_id;
            gctx.loc_names = g.loc_names;  // §LOCNAMES
            gctx.steam_install_dir = g.install_dir;
            gctx.vr_class = true;
            gctx.vr_launch_url = "steam://rungameid/" + g.app_id;
            gctx.auto_detach = true;
            gctx.wait_all = false;
            gctx.elevated = false;
            gctx.exit_timeout = std::chrono::seconds {5};
            auto game_ids = calculate_app_id(gctx.name, gctx.image_path, i++);
            gctx.id = ids.count(std::get<0>(game_ids)) == 0 ? std::get<0>(game_ids) : std::get<1>(game_ids);
            ids.insert(gctx.id);
            apps.emplace_back(std::move(gctx));
            vr_listed_ids.insert(g.app_id);
            ++added;
          }
          BOOST_LOG(info) << "[VIPLE-VR-LINUX] listed " << added << " Steam VR games from this host's Steam library";
        }

        // §VR-LINUX-STEAM：Steam 收藏庫裡的一般遊戲（VR 清單沒開時也要列）。和 VR 清單一樣用 scan_steam_apps 的結果，
        // 不列 Steam 自己的工具、和手動 app 同名的、已經列成 VR 遊戲的、商店說只能用 VR 玩的；steam 執行檔不在 PATH 全部不列。
        if (!steam_state.root_found) {
          // 這台沒有 Steam 收藏庫，沒有東西可列
        } else if (!steam_state.steam_exe_found) {
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] steam executable not found in PATH; skipping "
                          << steam_state.scanned.size() << " installed Steam game(s)";
        } else {
          const auto picked = platf::linux_vr::select_flat_steam_games(
            steam_state.scanned, vr_listed_ids, steam_state.vr_only, manual_names_raw);
          int flat_added = 0;
          for (const auto &sa : picked.apps) {
            const std::string name = ::vr::list_fresh::trim_app_name(sa.name);
            proc::ctx_t fctx;
            fctx.name = name;
            fctx.cmd = "steam://rungameid/" + sa.app_id;
            fctx.steam_install_dir = sa.install_dir.string();
            fctx.image_path = sa.image;
            fctx.source = "steam";
            fctx.steam_app_id = sa.app_id;
            fctx.loc_names = sa.loc_names;  // §LOCNAMES
            fctx.auto_detach = true;
            fctx.wait_all = false;
            fctx.elevated = false;
            fctx.exit_timeout = std::chrono::seconds {5};
            auto flat_ids = calculate_app_id(fctx.name, fctx.image_path, i++);
            fctx.id = ids.count(std::get<0>(flat_ids)) == 0 ? std::get<0>(flat_ids) : std::get<1>(flat_ids);
            ids.insert(fctx.id);
            apps.emplace_back(std::move(fctx));
            ++flat_added;
          }
          BOOST_LOG(info) << "[VIPLE-LIN-STEAM] listed " << flat_added << " Steam games; skipped "
                          << picked.skipped_total() << " (tool=" << picked.skipped_steam_tool
                          << " manual=" << picked.skipped_manual_name
                          << " vrListed=" << picked.skipped_vr_listed
                          << " vrOnly=" << picked.skipped_vr_only
                          << " noName=" << picked.skipped_empty_name << ")";
        }

        std::lock_guard lk(g_linux_vr_sig_mtx);
        g_linux_vr_sig = linux_steam_signature(steam_state);
      }
#endif

      return proc::proc_t {
        std::move(this_env),
        std::move(apps)
      };
    } catch (std::exception &e) {
      BOOST_LOG(error) << utf_utils::acp_to_utf8(e.what());
    }

    return std::nullopt;
  }

  void refresh(const std::string &file_name) {
#ifdef _WIN32
    // §VR-LIST-FRESH：和背景重建互斥（見 g_list_rebuild_mtx）。呼叫端（main、Web UI 存檔）都沒有拿著 _state_mutex
    std::lock_guard rebuild_lk(g_list_rebuild_mtx);
#elif defined(__linux__)
    std::lock_guard rebuild_lk(g_linux_list_rebuild_mtx);  // §VR-LINUX-STEAM
#endif
    auto proc_opt = proc::parse(file_name);

    if (proc_opt) {
      proc.adopt_app_list(std::move(*proc_opt));
#ifdef _WIN32
      commit_list_inputs();  // §VR-LIST-FRESH
#endif
    }
  }

#ifdef _WIN32
  static bool refresh_steam_if_changed_impl();
#endif

  bool refresh_steam_if_changed() {
#ifdef _WIN32
    if (config::vr.pcvr != config::vr_t::pcvr_e::enabled) {
      return false;
    }
    // 這裡在編排器的執行緒上：讀檔、解析的例外沒有人接就是整個服務結束，一律在這裡接住、當成這一輪沒看
    try {
      return refresh_steam_if_changed_impl();
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-VR-LIST] Steam library check failed: "sv << utf_utils::acp_to_utf8(e.what());
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-VR-LIST] Steam library check failed"sv;
    }
    return false;
#elif defined(__linux__)
    // §VR-LINUX-STEAM：重掃一次 Steam 收藏庫與商店分類快取，清單內容有變（新裝、移除、VR 清單／商店分類改變）
    // 才重建清單。讀檔很便宜（libraryfolders.vdf＋各 appmanifest）；例外一律接住。
    // 編排器的維護執行緒每 15 秒呼叫一次；VR 關著時編排器沒在跑，由 /applist 在背景每 60 秒以上觸發一次。
    try {
      const auto state = linux_steam_snapshot();
      const std::string now_sig = linux_steam_signature(state);
      std::lock_guard rebuild_lk(g_linux_list_rebuild_mtx);
      {
        std::lock_guard lk(g_linux_vr_sig_mtx);
        if (!g_linux_vr_sig || *g_linux_vr_sig == now_sig) {
          return false;  // 清單還沒建過（啟動中），或沒變
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-LIST] Linux Steam VR games changed: rebuilding the app list"sv;
      if (auto fresh = parse(config::stream.file_apps)) {
        proc.adopt_app_list(std::move(*fresh), true);
        return true;
      }
      // parse 失敗：記成已看過這個狀態，不要每 15 秒重試
      std::lock_guard lk(g_linux_vr_sig_mtx);
      g_linux_vr_sig = now_sig;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-VR-LIST] Linux Steam library check failed: "sv << e.what();
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-VR-LIST] Linux Steam library check failed"sv;
    }
    return false;
#else
    return false;
#endif
  }

#ifdef _WIN32
  static bool refresh_steam_if_changed_impl() {
    const auto scan = viple::steam::scan_cached();  // 5 分鐘內沿用上一次的掃描
    if (!scan) {
      return false;
    }
    // §VR-COMPAT：協商時查相容性紀錄要知道遊戲現在的 build（這裡在編排器的維護執行緒上，協商只讀記憶體）
    for (const auto &a : scan->apps) {
      ::vr::compat::note_buildid((uint32_t) std::strtoul(a.app_id.c_str(), nullptr, 10), a.buildid);
    }
    const auto now_in = steam_list_inputs(*scan, ::vr::platform::vr_manifest_app_ids(true), true, true);
    // 比較、重建、記錄當成一個動作：Web UI 存檔（refresh()）同時在跑的話等它做完再比，它剛照新狀態建過就不必再建一次
    std::lock_guard rebuild_lk(g_list_rebuild_mtx);
    std::string what;
    {
      std::lock_guard lk(g_list_inputs_mtx);
      if (!g_list_inputs) {
        return false;  // 清單還沒建過（啟動中），或建的時候 Steam 掃不到
      }
      switch (::vr::list_fresh::decide(*g_list_inputs, now_in)) {
        case ::vr::list_fresh::decision_e::same:
          g_list_inputs_failed.reset();
          return false;
        case ::vr::list_fresh::decision_e::unreadable:
          return false;
        case ::vr::list_fresh::decision_e::rebuild:
          break;
      }
      if (g_list_inputs_failed && *g_list_inputs_failed == now_in) {
        return false;
      }
      what = ::vr::list_fresh::describe(*g_list_inputs, now_in);
    }
    BOOST_LOG(info) << "[VIPLE-VR-LIST] Steam library changed ("sv << what << "): rebuilding the app list"sv;
    // 只換清單（adopt_app_list 的 list_only）：apps.json 沒有變，執行中的狀態與環境變數都不動。
    // adopt_app_list 會等 _state_mutex：execute()／terminate() 正拿著時（prep／undo 指令、等程式結束，最久幾秒）
    // 編排器執行緒就停在這裡等。那兩個函式持鎖時不會等編排器執行緒（orchestrator::stop() 只設旗標），不會互鎖；
    // 這段時間排進來的 VR 啟動晚幾秒開始——它自己的 execute() 本來也要等同一把鎖。
    if (auto fresh = parse(config::stream.file_apps)) {
      proc.adopt_app_list(std::move(*fresh), true);
      commit_list_inputs();
    }
    {
      std::lock_guard lk(g_list_inputs_mtx);
      if (g_list_inputs && *g_list_inputs == now_in) {
        g_list_inputs_failed.reset();
      } else {
        // parse() 失敗（清單沒換），或這中間狀態又變了（清單換了，但照的是更新的狀態）。
        // 同一個狀態不再重試；又變了的話下一輪的 now_in 不同，會再比
        g_list_inputs_failed = now_in;
        BOOST_LOG(warning) << "[VIPLE-VR-LIST] the app list was not rebuilt from the Steam state seen a moment ago (parse failed or the state changed again)"sv;
      }
    }
    return true;
  }
#endif
}  // namespace proc
