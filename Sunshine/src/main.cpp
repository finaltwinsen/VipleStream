/**
 * @file src/main.cpp
 * @brief Definitions for the main entry point for VipleStream-Server (upstream: Sunshine).
 */
// standard includes
#include <atomic>
#include <chrono>
#include <codecvt>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>

#ifdef __APPLE__
  #include <mach-o/dyld.h>
#endif
#ifndef _WIN32
  // §REVIEW-1213 U076#1：訊號轉送用的 self-pipe
  #include <atomic>
  #include <cerrno>
  #include <fcntl.h>
  #include <mutex>
  #include <thread>
  #include <unistd.h>
#endif
#ifdef __linux__
  #include <cerrno>
  #include <cstring>
  #include <sys/auxv.h>
#endif

// local includes
#include "browser_stream.h"
#include "busy_slot.h"
#include "confighttp.h"
#include "display_device.h"
#include "entry_handler.h"
#include "file_transfer.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "logdrop.h"
#include "main.h"
#include "nvhttp.h"
#include "process.h"
#include "system_tray.h"
#include "self_update.h"
#include "relay.h"
#include "stun.h"
#include "upnp.h"
#include "video.h"
#include "vr/vr_selftest.h"

#ifdef _WIN32
  #include "platform/windows/config_acl.h"
  #include "platform/windows/vr_admin_pipe.h"
  #include "platform/windows/vr_win_runtime.h"
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif
#ifdef __linux__
  #include "src/platform/linux/misc.h"
#endif
#if defined(__linux__) || defined(_WIN32)
  #include "platform/linux/vr_gpu_probe.h"
#endif

extern "C" {
#include "rswrapper.h"
}

using namespace std::literals;

// LD-018：收尾走到哪一步。10 秒強制結束時把它印出來，才知道 main 卡在哪一個 join／deinit。
// 只存字串常值的指標，任何執行緒都可以讀。
namespace {
  std::atomic<const char *> g_shutdown_step {"running"};

  void shutdown_step(const char *step) {
    g_shutdown_step.store(step, std::memory_order_relaxed);
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] step="sv << step;
  }

  // LD-018：強制結束的期限。原本是 task_pool 的延遲工作，有兩個漏洞：task_pool 只有一條執行緒，它自己卡住時期限永遠不會到；
  // 收尾走到 task_pool.stop() 之後就完全沒有期限，之後的步驟（UPnP、中繼、結束遊戲、顯示卡設定…）卡住時行程會一直留著。
  // 改成獨立的執行緒看期限，main 走過 task_pool 之後換成較長的第二段期限。
  constexpr int k_shutdown_limit_s = 10;  ///< 從收到停止要求到各伺服器執行緒都 join 完
  constexpr int k_teardown_limit_s = 45;  ///< 之後的解構；結束遊戲要等它自己關（exit-timeout）與還原指令，不可以太短
  std::atomic<std::int64_t> g_force_at_ms {0};  ///< steady 毫秒；0＝沒有期限
  std::atomic<int> g_force_limit_s {0};
  /// 期限的中途先記一行卡在哪：Windows 服務停止時包裝程式只等 20 秒就結束行程，走不到第二段的期限
  constexpr int k_slow_note_s = 5;
  std::atomic<std::int64_t> g_slow_note_at_ms {0};
  std::atomic<bool> g_watchdog_started {false};

  void force_exit(int limit_s) {
    BOOST_LOG(fatal) << limit_s << " seconds passed, yet VipleStream-Server's still running: Forcing shutdown"sv;
    BOOST_LOG(fatal) << "[VIPLE-SHUTDOWN] forced: main thread stuck at step="sv << g_shutdown_step.load(std::memory_order_relaxed)
                     << " busy="sv << busy_slot::describe_all();
    // 走到這裡時「正常結束」多半已經記過了（mark_clean_exit 在 join 之前）：把標記寫回去，下次啟動才會把這一輪送出來
    logdrop::note_forced_exit();
    logging::log_flush();
#ifdef _WIN32
    // 結束碼有意義時（常駐圖示的 Quit 用 ERROR_SHUTDOWN_IN_PROGRESS 告訴服務包裝程式「連你也停」）照原本的意思結束。
    // 用中斷點結束的話結束碼會變成例外代碼，包裝程式當成自己當掉、幾秒後又把 server 開起來（匿名 log 4XP9HW 就是這樣）。
    if (const int code = lifetime::desired_exit_code.load(); code != 0) {
      TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    }
#endif
    lifetime::debug_trap();
  }

  /// 設定強制結束的期限；第一次呼叫時開執行緒。那條執行緒只碰上面的 atomic，行程結束時跟著消失。
  /// keep_existing：已經有期限就不動（停止要求送了第二次時不重新起算，也不縮短第二段）。
  void arm_shutdown_watchdog(int limit_s, bool keep_existing = false) {
    if (keep_existing && g_force_at_ms.load(std::memory_order_acquire) != 0) {
      return;
    }
    g_force_limit_s.store(limit_s, std::memory_order_relaxed);
    g_slow_note_at_ms.store(busy_slot::now_ms() + k_slow_note_s * 1000LL, std::memory_order_relaxed);
    g_force_at_ms.store(busy_slot::now_ms() + limit_s * 1000LL, std::memory_order_release);
    if (g_watchdog_started.exchange(true)) {
      return;
    }
    try {
      std::thread([]() {
        for (;;) {
          std::this_thread::sleep_for(100ms);
          const auto at = g_force_at_ms.load(std::memory_order_acquire);
          if (at != 0 && busy_slot::now_ms() >= at) {
            force_exit(g_force_limit_s.load(std::memory_order_relaxed));
            return;
          }
          // 換成 0 才印：main 同時改設下一段期限時不會重複
          if (auto note_at = g_slow_note_at_ms.load(std::memory_order_relaxed);
              note_at != 0 && busy_slot::now_ms() >= note_at && g_slow_note_at_ms.compare_exchange_strong(note_at, 0)) {
            BOOST_LOG(warning) << "[VIPLE-SHUTDOWN] still waiting after "sv << k_slow_note_s << " s: step="sv
                               << g_shutdown_step.load(std::memory_order_relaxed) << " busy="sv << busy_slot::describe_all();
            logging::log_flush();
          }
        }
      }).detach();
    } catch (const std::system_error &) {
      g_watchdog_started.store(false);
      BOOST_LOG(warning) << "[VIPLE-SHUTDOWN] could not start the shutdown watchdog; no time limit for this shutdown"sv;
    }
  }
}  // namespace

std::map<int, std::function<void()>> signal_handlers;
// §LOGFIX-1215 LD-005：處理常式現在會被換掉一次（啟動初期的暫時版 → 正式版），分派端先在鎖內複製再呼叫
std::mutex signal_handlers_mu;

namespace {
  std::function<void()> signal_handler_copy(int sig) {
    std::lock_guard lock {signal_handlers_mu};
    if (auto it = signal_handlers.find(sig); it != signal_handlers.end()) {
      return it->second;
    }
    return {};
  }
  // §REVIEW-1215 R004：處理常式執行期間與 main 收尾互斥（main 返回前等它跑完）
  std::mutex g_signal_exec_mu;
}  // namespace

#ifndef _WIN32
// §REVIEW-1213 U076#1：POSIX 的訊號處理常式只能做 async-signal-safe 的事。以前直接在處理常式裡跑整段關機 lambda
// （logdrop::note_stopping 的字串配置與 ofstream 截斷標記檔、BOOST_LOG、task_pool、end_tray…），任一執行緒正拿著
// heap 鎖時收到 SIGTERM（systemd 停服務）就死結在處理常式裡，後面的關機事件與 10 秒強制結束都還沒排上，
// 行程一直停到 SIGKILL，標記檔還可能被截成空的。現在處理常式只設旗標並寫一個位元組到 self-pipe
// （write 是 async-signal-safe），由一條一般執行緒讀到之後呼叫原本的 lambda。
// Windows 不走這條：CRT 的 SIGINT 本來就在另一條執行緒，exit_sunshine 的 raise 也是一般呼叫。
namespace {
  constexpr int k_max_sig = 65;
  std::atomic<bool> g_sig_pending[k_max_sig] {};
  int g_sig_pipe[2] {-1, -1};
  std::once_flag g_sig_once;
  // §REVIEW-1215 R004：原本 detach 的分派執行緒在 main 返回後仍可能跑處理常式（存取已解構的堆疊變數）；
  // 改為保留 std::thread，main 返回前由 stop_signal_dispatch() 設停止旗標、喚醒並 join。
  std::thread g_sig_thread;
  std::atomic<bool> g_sig_stop {false};
  std::atomic<bool> g_sig_started {false};

  void signal_dispatch_loop() {
    for (;;) {
      char b;
      const auto n = ::read(g_sig_pipe[0], &b, 1);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return;
      }
      if (g_sig_stop.load()) {
        return;
      }
      for (int sig = 1; sig < k_max_sig; ++sig) {
        if (g_sig_pending[sig].exchange(false)) {
          if (auto fn = signal_handler_copy(sig)) {
            std::lock_guard<std::mutex> lk {g_signal_exec_mu};
            fn();
          }
        }
      }
    }
  }

  void start_signal_dispatch() {
    std::call_once(g_sig_once, []() {
      if (::pipe(g_sig_pipe) != 0) {
        g_sig_pipe[0] = g_sig_pipe[1] = -1;
        return;
      }
      ::fcntl(g_sig_pipe[0], F_SETFD, FD_CLOEXEC);
      ::fcntl(g_sig_pipe[1], F_SETFD, FD_CLOEXEC);
      // 寫端不阻塞：管線滿了表示已經有一大堆待處理的喚醒，丟掉這一個也沒關係
      ::fcntl(g_sig_pipe[1], F_SETFL, ::fcntl(g_sig_pipe[1], F_GETFL) | O_NONBLOCK);
      g_sig_stop.store(false);
      g_sig_thread = std::thread(signal_dispatch_loop);
      g_sig_started.store(true);
    });
  }
}  // namespace

void stop_signal_dispatch() {
  if (!g_sig_started.exchange(false)) {
    return;
  }
  g_sig_stop.store(true);
  if (g_sig_pipe[1] >= 0) {
    const char b = 1;
    (void) !::write(g_sig_pipe[1], &b, 1);
  }
  if (g_sig_thread.joinable()) {
    g_sig_thread.join();
  }
  // 先把欄位設成 -1 再關：on_signal_forwarder 是真正的訊號處理常式，關掉之後 fd 號碼被重用時不可以再寫進去
  const int rd = g_sig_pipe[0];
  const int wr = g_sig_pipe[1];
  g_sig_pipe[1] = -1;
  g_sig_pipe[0] = -1;
  if (rd >= 0) {
    ::close(rd);
  }
  if (wr >= 0) {
    ::close(wr);
  }
}

void on_signal_forwarder(int sig) {
  const int saved_errno = errno;
  if (sig > 0 && sig < k_max_sig && g_sig_pipe[1] >= 0) {
    g_sig_pending[sig].store(true);
    const char b = 1;
    (void) !::write(g_sig_pipe[1], &b, 1);
  }
  errno = saved_errno;
}
#else
void stop_signal_dispatch() {
  // Windows 的處理常式可能跑在 CRT／主控台的另一條執行緒；等執行中的處理常式跑完再讓 main 收尾
  std::lock_guard<std::mutex> lk {g_signal_exec_mu};
}

void on_signal_forwarder(int sig) {
  if (auto fn = signal_handler_copy(sig)) {
    std::lock_guard<std::mutex> lk {g_signal_exec_mu};
    fn();
  }
}
#endif

template<class FN>
void on_signal(int sig, FN &&fn) {
  {
    // §LOGFIX-1215 LD-005：原本是 emplace（同一個訊號第二次註冊會被無聲忽略）
    std::lock_guard lock {signal_handlers_mu};
    signal_handlers.insert_or_assign(sig, std::function<void()> {std::forward<FN>(fn)});
  }

#ifndef _WIN32
  start_signal_dispatch();
  if (g_sig_pipe[1] < 0) {
    // 開不了 self-pipe（極少見）：退回原本的做法，至少還能關機
    std::signal(sig, [](int s) {
      // 這裡是真正的訊號處理常式：不能等鎖（訊號可能打在正拿著這把鎖的執行緒上）。拿不到就放掉這一次
      std::unique_lock lock {signal_handlers_mu, std::try_to_lock};
      if (!lock.owns_lock()) {
        return;
      }
      std::function<void()> fn;
      if (auto it = signal_handlers.find(s); it != signal_handlers.end()) {
        fn = it->second;
      }
      lock.unlock();
      if (fn) {
        fn();
      }
    });
    return;
  }
#endif
  std::signal(sig, on_signal_forwarder);
}

std::map<std::string_view, std::function<int(const char *name, int argc, char **argv)>> cmd_to_func {
  {"creds"sv, [](const char *name, int argc, char **argv) {
     return args::creds(name, argc, argv);
   }},
  {"help"sv, [](const char *name, int argc, char **argv) {
     return args::help(name);
   }},
  {"version"sv, [](const char *name, int argc, char **argv) {
     return args::version();
   }},
  // VipleStream §SELF-UPDATE — CLI：--check-update / --self-update [--force] [package]
  {"check-update"sv, [](const char *name, int argc, char **argv) {
     return self_update::cli_check_update(argc, argv);
   }},
  {"self-update"sv, [](const char *name, int argc, char **argv) {
     return self_update::cli_self_update(argc, argv);
   }},
  // §BROWSER：產生瀏覽器串流的配對碼
  {"browser-code"sv, [](const char *name, int argc, char **argv) {
     return args::browser_code();
   }},
#ifdef _WIN32
  {"restore-nvprefs-undo"sv, [](const char *name, int argc, char **argv) {
     return args::restore_nvprefs_undo();
   }},
  // VipleStream 2.0 §VR（M1b S1-18、§F.5）：經 admin pipe 請執行中的 SYSTEM server 代勞；只有提升的管理員能連
  {"vr-selftest"sv, [](const char *name, int argc, char **argv) {
     return platf::vr_admin::cli_vr_selftest(argc, argv);
   }},
  {"vr-status"sv, [](const char *name, int argc, char **argv) {
     return platf::vr_admin::cli_vr_status(argc, argv);
   }},
  {"vr-abort"sv, [](const char *name, int argc, char **argv) {
     return platf::vr_admin::cli_vr_abort(argc, argv);
   }},
  {"steamvr-driver"sv, [](const char *name, int argc, char **argv) {
     return platf::vr_admin::cli_steamvr_driver(argc, argv);
   }},
#else
  // VipleStream 2.0 §VR（S1-19）：非 Windows 沒有 SteamVR driver 與 VR IPC
  {"vr-selftest"sv, [](const char *name, int argc, char **argv) {
     BOOST_LOG(error) << "--vr-selftest is not supported on this platform"sv;
     return vr::selftest::rc_unsupported;
   }},
  {"vr-status"sv, [](const char *name, int argc, char **argv) {
     BOOST_LOG(error) << "--vr-status is not supported on this platform"sv;
     return vr::selftest::rc_unsupported;
   }},
  {"vr-abort"sv, [](const char *name, int argc, char **argv) {
     BOOST_LOG(error) << "--vr-abort is not supported on this platform"sv;
     return vr::selftest::rc_unsupported;
   }},
  {"steamvr-driver"sv, [](const char *name, int argc, char **argv) {
     BOOST_LOG(error) << "--steamvr-driver is not supported on this platform"sv;
     return vr::selftest::rc_unsupported;
   }},
#endif
};

#ifdef _WIN32
LRESULT CALLBACK SessionMonitorWindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
  switch (uMsg) {
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    case WM_ENDSESSION:
      {
        // Terminate ourselves with a blocking exit call
        std::cout << "Received WM_ENDSESSION"sv << std::endl;
        // LD-005：登出／關機。系統可能在收尾走完之前就收掉行程，標記會留下；先記下是這條路徑
        logdrop::note_stopping("endsession");
        lifetime::exit_sunshine(0, false);
        return 0;
      }
    default:
      return DefWindowProc(hwnd, uMsg, wParam, lParam);
  }
}

BOOL WINAPI ConsoleCtrlHandler(DWORD type) {
  if (type == CTRL_CLOSE_EVENT) {
    BOOST_LOG(info) << "Console closed handler called";
    logdrop::note_stopping("console-close");
    lifetime::exit_sunshine(0, false);
  }
  return FALSE;
}
#endif

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
constexpr bool tray_is_enabled = true;
#else
constexpr bool tray_is_enabled = false;
#endif

// 可攜版托盤是 dlopen。初始化失敗（沒函式庫或沒有顯示環境）時不能走進托盤迴圈，
// 否則 process_tray_events() 會因為尚未初始化而立刻回 1，整個伺服器跟著退出。
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
static bool portable_tray_ready = false;
#endif

void mainThreadLoop(const std::shared_ptr<safe::event_t<bool>> &shutdown_event) {
  bool run_loop = false;

  // Conditions that would require the main thread event loop
#ifndef _WIN32
  run_loop = tray_is_enabled && config::sunshine.system_tray;  // On Windows, tray runs in separate thread, so no main loop needed for tray
  #if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  if (run_loop && !portable_tray_ready) {
    BOOST_LOG(info) << "System tray is unavailable; continuing without a tray event loop"sv;
    run_loop = false;
  }
  #endif
#endif

  if (!run_loop) {
    BOOST_LOG(info) << "No main thread features enabled, skipping event loop"sv;
    // Wait for shutdown
    shutdown_event->view();
    return;
  }

  // Main thread event loop
  BOOST_LOG(info) << "Starting main loop"sv;
  while (system_tray::process_tray_events() == 0);
  BOOST_LOG(info) << "Main loop has exited"sv;
}

int main(int argc, char *argv[]) {
#ifdef __linux__
  // 依上游 Sunshine c553565b：帶 capability（setcap）或 AT_SECURE 執行時，先清掉函式庫的模組、驅動與設定檔路徑變數，
  // 清不掉就不啟動。要在任何執行緒建立、任何這類函式庫初始化之前。
  {
    const bool privileged_execution = getauxval(AT_SECURE) != 0 || platf::has_elevated_privileges(true);
    if (privileged_execution && !platf::sanitize_process_environment()) {
      std::cerr << "Failed to sanitize the environment for privileged execution: " << std::strerror(errno) << '\n';
      return 1;
    }
  }
  // §DRM-BROKER：需要 CAP_SYS_ADMIN 的 DRM 操作交給這裡 fork 出來的小行程，這個行程丟掉 CAP_SYS_ADMIN、保留 CAP_SYS_NICE。
  // 新執行緒繼承建立者當下的 capability，小行程也不該帶著設定、金鑰與開著的檔案，所以這一步要維持在 main() 最前面
  // （config 解析、logging 之前），而且在主執行緒上（小行程跟著建立它的那條執行緒結束）。
  platf::drop_startup_privileges();
#endif

#ifdef __APPLE__
  // Bundle assets are referenced relative to the executable
  // (e.g. ../Resources/assets), so anchor cwd to Contents/MacOS.
  {
    char executable[2048];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) == 0) {
      std::error_code ec;
      auto exec_dir = std::filesystem::weakly_canonical(std::filesystem::path {executable}, ec).parent_path();
      if (!ec) {
        std::filesystem::current_path(exec_dir, ec);
      }
      if (ec) {
        std::cerr << "Failed to set working directory to executable path: " << ec.message() << '\n';
      }
    }
  }
#endif

  lifetime::argv = argv;

#ifdef _WIN32
  // Avoid searching the PATH in case a user has configured their system insecurely
  // by placing a user-writable directory in the system-wide PATH variable.
  SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);

  setlocale(LC_ALL, "C");
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  // Use UTF-8 conversion for the default C++ locale (used by boost::log)
  std::locale::global(std::locale(std::locale(), new std::codecvt_utf8<wchar_t>));
#pragma GCC diagnostic pop

  mail::man = std::make_shared<safe::mail_raw_t>();

  // parse config file
  if (config::parse(argc, argv)) {
    return 0;
  }

  // VipleStream §S1-02（K25）：CLI 模式（任何 --<command>，含未知指令）改寫同目錄的 sunshine-cli.log。
  // logging::init() 是截斷式開檔；以前從 SSH 跑一次 --version 就會清掉 service 正在寫的 sunshine.log。
  // stdout 照舊。tray 的自我更新在 service 行程內執行，不經過這裡。
  std::string log_path = config::sunshine.log_file;
  if (!config::sunshine.cmd.name.empty()) {
    log_path = (std::filesystem::path {config::sunshine.log_file}.parent_path() / "sunshine-cli.log").string();
  }

#ifdef _WIN32
  // VipleStream [VIPLE-SEC]：以 SYSTEM（或 config 已被收緊時的提升管理員）執行時，先以 protected SD
  // 建立／收緊 log 檔，logging::init() 的截斷式開檔會沿用這個 SD，沒有「先繼承 Users:RX」的窗口。
  platf::config_acl::prepare_log_file(platf::appdata(), log_path);
#endif

  // §PERF-1113-R2（A14）：server 模式的 sunshine.log 不再一啟動就清掉——上一輪留成 sunshine.log.1（再前一輪 .2；
  // 很短的一輪收進 sunshine.log.0，連續啟動失敗才不會把當機前那一輪擠掉），
  // 執行中寫到 32 MB 也同樣輪替（原本沒有上限，VR 中每小時 8～15 MB）。CLI 模式照舊（sunshine-cli.log、截斷、stdout 照印）。
  logging::file_options_t log_file_options;
  if (config::sunshine.cmd.name.empty()) {
    log_file_options.max_bytes = 32ull * 1024 * 1024;
    {
      // 和下面啟動時印的 version 行同一個格式：執行中輪替出來的新檔開頭也要有
      std::ostringstream version_line;
      version_line << PROJECT_NAME << " version: " << PROJECT_VERSION << " commit: " << PROJECT_VERSION_COMMIT;
      log_file_options.first_line = version_line.str();
    }
#ifdef _WIN32
    // 輪替出來的新檔也要先以 protected SD 建立，否則會繼承 config 目錄的 Users:(RX)
    log_file_options.prepare_file = [config_dir = platf::appdata()](const std::string &path) {
      platf::config_acl::prepare_log_file(config_dir, path);
    };
    // 服務模式的 stdout 是 viplestream-svc.log（磁碟檔）：不再把每一行也寫過去。那個檔只在服務啟動時清一次，
    // 跨多次 server 重啟一直累積；上面的輪替已經留住前一輪，不必靠它。判斷用「stdout 是不是磁碟檔」而不是
    // 「是不是主控台」：SSH 管線下的輸出（pipe）要照常印。
    log_file_options.no_stdout_mirror = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_DISK;
#endif
  }

  auto log_deinit_guard = logging::init(config::sunshine.min_log_level, log_path, log_file_options);
  if (!log_deinit_guard) {
    BOOST_LOG(error) << "Logging failed to initialize"sv;
  }

  // logging can begin at this point
  // if anything is logged prior to this point, it will appear in stdout, but not in the log viewer in the UI
  // the version should be printed to the log before anything else
  BOOST_LOG(info) << PROJECT_NAME << " version: " << PROJECT_VERSION << " commit: " << PROJECT_VERSION_COMMIT;
  BOOST_LOG(info) << "[VIPLE-DEPS] " << http::library_versions();

#ifdef __linux__
  // systemd 的 AmbientCapabilities 會穿過 exec。子程式（xdg-open、prep／undo、遊戲）不該帶著。
  // permitted 留在這個行程，EGL 與 setpriority 仍在自己身上暫時拉 effective。
  // 這裡印的是主執行緒：main() 開頭已丟掉 CAP_SYS_ADMIN，CapPrm 預期只剩 CAP_SYS_NICE（0x800000）。
  platf::clear_ambient_caps();
  platf::log_startup_privilege_drop();
#endif

#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  // 版本行先寫。資源目錄與 CA 路徑才進 sunshine.log；config 解析時 logging 還沒起來。
  platf::log_portable_paths();
#endif

  // Log publisher metadata
  log_publisher_data();

  // Log modified_config_settings
  // VipleStream §S1-02（K25）：modified_config_settings 寫入時就只存遮蔽後的值；這裡再套一次 loggable_value
  // 當第二道防線（它對佔位字串是冪等的）。這是 config dump 進 sunshine.log 的唯一一處。
  for (auto &[name, val] : config::modified_config_settings) {
    BOOST_LOG(info) << "config: '"sv << name << "' = "sv << config::loggable_value(name, val);
  }
  config::modified_config_settings.clear();

  // VipleStream §CFG.defer: 補播設定解析期間（logging::init() 之前）累積的警告。
  // 不這樣做的話，這些訊息只會出現在 console，永遠不會進 sunshine.log 或 Web UI 的 log 檢視。
  // 位置必須在下面的 cmd.name 分支之前：像 `--creds` 這種跑完就 return 的路徑也要先寫出警告。
  for (const auto &message : config::deferred_config_warnings) {
    BOOST_LOG(warning) << message;
  }
  config::deferred_config_warnings.clear();
  for (const auto &message : config::deferred_config_notes) {
    BOOST_LOG(info) << message;  // §CFG-RETIRED
  }
  config::deferred_config_notes.clear();

  if (!config::sunshine.cmd.name.empty()) {
    auto fn = cmd_to_func.find(config::sunshine.cmd.name);
    if (fn == std::end(cmd_to_func)) {
      BOOST_LOG(fatal) << "Unknown command: "sv << config::sunshine.cmd.name;

      BOOST_LOG(info) << "Possible commands:"sv;
      for (auto &[key, _] : cmd_to_func) {
        BOOST_LOG(info) << '\t' << key;
      }

      return 7;
    }

    return fn->second(argv[0], config::sunshine.cmd.argc, config::sunshine.cmd.argv);
  }

  // §LOGFIX-1215 LD-005：正式的 SIGINT／SIGTERM 處理常式要到下面初始化完才註冊（它要用 task_pool、顯示器狀態）。
  // 先掛暫時的處理常式再寫啟動標記，消除「標記已寫入但尚未掛上處理常式」的微小視窗：收到停止要求時只把標記
  // 改成 stopping（若已寫入），再照預設動作結束。結束碼跟以前不同（Windows 的 raise(SIGINT) 在 SIG_DFL 下是
  // _exit(3)，不是 0xC000013A）；判定看的是標記與 log，不靠結束碼。
  for (const int early_sig : {SIGINT, SIGTERM}) {
    on_signal(early_sig, [early_sig]() {
      BOOST_LOG(info) << "[VIPLE-LOGDROP] stop requested during startup (signal " << early_sig << ")"sv;
      logdrop::note_stopping(early_sig == SIGINT ? "sigint" : "sigterm");
      logging::log_flush();
      std::signal(early_sig, SIG_DFL);
      std::raise(early_sig);
    });
  }

  // §LOGDROP：CLI 在上面就返回。寫了標記的話，一次查詢會被看成服務沒正常結束。
  logdrop::mark_process_start();

#ifdef _WIN32
  // VipleStream [VIPLE-SEC]：server 模式、以 SYSTEM 執行時，把 config 目錄內的機密檔案（sunshine.conf、
  // sunshine*.conf* 備份、sunshine_state.json（或 config 頂層的 credentials_file／file_state）、
  // sunshine*.log*、viplestream-svc.log、credentials\ 下的檔案、驗證器密鑰與瀏覽器憑證）收成只有 SYSTEM 與 Administrators
  // 可存取；冪等，只動檔案不動目錄。非 SYSTEM（console 模式）直接返回。寫一行 [VIPLE-SEC] config-acl。
  {
    const std::filesystem::path secret_files[] {
      config::sunshine.credentials_file,
      config::nvhttp.file_state,
      platf::appdata() / "browser_otp.json",
      platf::appdata() / "browser_tls.json",
    };
    platf::config_acl::tighten_config_dir(platf::appdata(), secret_files);
  }
  // conf 收緊後，一般使用者的 `--shortcut` 讀不到 conf 裡的 port；另外發佈一份不含機密的 webui_port 給它讀
  platf::config_acl::publish_webui_port(platf::appdata(), config::sunshine.port);
  // §4.11：啟動時檢查一次 vr\ 隨附檔版本與 sha256 清單並記 [VIPLE-VR-PKG] log（依檔案大小與時間快取，協商時沿用）
  platf::win_vr::verify_vr_package_cached();
#endif

  // Adding guard here first as it also performs recovery after crash,
  // otherwise people could theoretically end up without display output.
  // It also should be destroyed before forced shutdown to expedite the cleanup.
  // §REVIEW-1215 R004：訊號處理常式會在另一條執行緒執行（可能比 main 晚結束），它要改的狀態改由 shared_ptr 持有，
  // 不再捕獲 main 的堆疊變數；main 返回前仍會用 stop_signal_dispatch() 等處理常式跑完。
  struct shutdown_state_t {
    std::unique_ptr<platf::deinit_t> display_guard;
  };
  auto shutdown_state = std::make_shared<shutdown_state_t>();
  shutdown_state->display_guard = display_device::init(platf::appdata() / "display_device.state", config::video);
  if (!shutdown_state->display_guard) {
    BOOST_LOG(error) << "Display device session failed to initialize"sv;
  }
  // 訊號處理常式也持有 shutdown_state（存在全域的處理常式表裡），沒有經過處理常式的返回路徑（例如 http::init 失敗）
  // 要在 main 返回時就放掉顯示器還原物件，不可以拖到全域物件解構。宣告在 signal_stop_guard 之前，
  // 所以會在訊號執行緒停掉之後才執行。
  auto display_guard_release = util::fail_guard([shutdown_state]() {
    shutdown_state->display_guard.reset();
  });

#ifdef _WIN32
  // Modify relevant NVIDIA control panel settings if the system has corresponding gpu
  if (nvprefs_instance.load()) {
    // Restore global settings to the undo file left by improper termination of sunshine.exe
    nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
    // Modify application settings for sunshine.exe
    nvprefs_instance.modify_application_profile();
    // Modify global settings, undo file is produced in the process to restore after improper termination
    nvprefs_instance.modify_global_profile();
    // Unload dynamic library to survive driver re-installation
    nvprefs_instance.unload();
  }

  // §STARTUP-STOP（LD-005）：啟動途中提早返回也要還原 nvprefs 並刪 undo 檔，不拖到靜態解構
  auto nvprefs_restore_guard = util::fail_guard([]() {
    platf::streaming_start_tasks_wait();
    if (nvprefs_instance.owning_undo_file() && nvprefs_instance.load()) {
      nvprefs_instance.restore_global_profile();
      nvprefs_instance.unload();
    }
  });

  // Wait as long as possible to terminate VipleStream-Server.exe during logoff/shutdown
  SetProcessShutdownParameters(0x100, SHUTDOWN_NORETRY);

  // We must create a hidden window to receive shutdown notifications since we load gdi32.dll
  // §REVIEW-1215 R004：同類（另一條可能被 detach 的執行緒捕獲 main 的堆疊變數）。下面逾時會 detach 這條執行緒，
  // 所以 promise 改由 shared_ptr 持有並以值捕獲，main 返回後執行緒仍只碰到自己的 shared_ptr。
  auto session_monitor_hwnd_promise = std::make_shared<std::promise<HWND>>();
  auto session_monitor_hwnd_future = session_monitor_hwnd_promise->get_future();
  auto session_monitor_join_thread_promise = std::make_shared<std::promise<void>>();
  auto session_monitor_join_thread_future = session_monitor_join_thread_promise->get_future();

  std::thread session_monitor_thread([session_monitor_hwnd_promise, session_monitor_join_thread_promise]() {
    platf::set_thread_name("session_monitor");
    session_monitor_join_thread_promise->set_value_at_thread_exit();

    WNDCLASSA wnd_class {};
    wnd_class.lpszClassName = "SunshineSessionMonitorClass";
    wnd_class.lpfnWndProc = SessionMonitorWindowProc;
    if (!RegisterClassA(&wnd_class)) {
      session_monitor_hwnd_promise->set_value(nullptr);
      BOOST_LOG(error) << "Failed to register session monitor window class"sv << std::endl;
      return;
    }

    auto wnd = CreateWindowExA(
      0,
      wnd_class.lpszClassName,
      "VipleStream-Server Session Monitor Window",
      0,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      CW_USEDEFAULT,
      nullptr,
      nullptr,
      nullptr,
      nullptr
    );

    session_monitor_hwnd_promise->set_value(wnd);

    if (!wnd) {
      BOOST_LOG(error) << "Failed to create session monitor window"sv << std::endl;
      return;
    }

    ShowWindow(wnd, SW_HIDE);

    // Run the message loop for our window
    MSG msg {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }
  });

  auto session_monitor_join_thread_guard = util::fail_guard([&]() {
    if (session_monitor_hwnd_future.wait_for(1s) == std::future_status::ready) {
      if (HWND session_monitor_hwnd = session_monitor_hwnd_future.get()) {
        PostMessage(session_monitor_hwnd, WM_CLOSE, 0, 0);
      }

      if (session_monitor_join_thread_future.wait_for(1s) == std::future_status::ready) {
        session_monitor_thread.join();
        return;
      } else {
        BOOST_LOG(warning) << "session_monitor_join_thread_future reached timeout";
      }
    } else {
      BOOST_LOG(warning) << "session_monitor_hwnd_future reached timeout";
    }

    session_monitor_thread.detach();
  });

#endif

  task_pool.start(1);

  // §STARTUP-STOP（LD-005）：提早返回路徑在 signal_stop_guard 之後、logging 結束前停掉 task_pool
  auto task_pool_stop_guard = util::fail_guard([]() {
    task_pool.stop();
    task_pool.join();
  });

  // Create signal handler after logging has been initialized
  auto shutdown_event = mail::man->event<bool>(mail::shutdown);
  on_signal(SIGINT, [shutdown_state, shutdown_event]() {
    BOOST_LOG(info) << "Interrupt handler called"sv;
    // LD-005：標記改成 stopping。收尾沒走完（卡住被強制結束、被服務砍掉）時，下次啟動看得出來
    logdrop::note_stopping("sigint");

    arm_shutdown_watchdog(k_shutdown_limit_s, true);

    // Break out of the main loop
    shutdown_event->raise(true);
    // LD-018：處理常式自己的三步也記下來（Windows 的 main 會在 stop_signal_dispatch() 等這個處理常式跑完）
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: self-update"sv;
    self_update::shutdown();  // §SELF-UPDATE：取消 curl、join 背景執行緒
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: tray"sv;
    system_tray::end_tray();

    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: display"sv;
    shutdown_state->display_guard.reset();
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: done"sv;
  });

  on_signal(SIGTERM, [shutdown_state, shutdown_event]() {
    BOOST_LOG(info) << "Terminate handler called"sv;
    // LD-005：標記改成 stopping。收尾沒走完（卡住被強制結束、被服務砍掉）時，下次啟動看得出來
    logdrop::note_stopping("sigterm");

    arm_shutdown_watchdog(k_shutdown_limit_s, true);

    // Break out of the main loop
    shutdown_event->raise(true);
    // LD-018：處理常式自己的三步也記下來（Windows 的 main 會在 stop_signal_dispatch() 等這個處理常式跑完）
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: self-update"sv;
    self_update::shutdown();  // §SELF-UPDATE：取消 curl、join 背景執行緒
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: tray"sv;
    system_tray::end_tray();

    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: display"sv;
    shutdown_state->display_guard.reset();
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] handler: done"sv;
  });

  // §REVIEW-1215 R004：任何 return 路徑（含 http::init 失敗、啟動中已被要求關閉）都要先停／join 訊號執行緒
  auto signal_stop_guard = util::fail_guard([]() {
    stop_signal_dispatch();
  });

#ifdef _WIN32
  // Terminate gracefully on Windows when console window is closed
  SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif

  proc::refresh(config::stream.file_apps);

  // If any of the following fail, we log an error and continue event though sunshine will not function correctly.
  // This allows access to the UI to fix configuration problems or view the logs.

  auto platf_deinit_guard = platf::init();
  if (!platf_deinit_guard) {
    BOOST_LOG(error) << "Platform failed to initialize"sv;
  }

  auto proc_deinit_guard = proc::init();
  if (!proc_deinit_guard) {
    BOOST_LOG(error) << "Proc failed to initialize"sv;
  }

  reed_solomon_init();
  auto input_deinit_guard = input::init();

  if (input::probe_gamepads()) {
    BOOST_LOG(warning) << "No gamepad input is available"sv;
  }

  auto bail_if_stopping = [&](std::string_view step) -> bool {
    if (!shutdown_event->peek()) {
      return false;
    }
    // §STARTUP-STOP（LD-005）：啟動途中已要求停止，跳過後續步驟並走正常收尾
    BOOST_LOG(info) << "[VIPLE-STARTUP-STOP] stop requested during "sv << step << " - skipping the rest of startup"sv;
    logdrop::mark_clean_exit();
    return true;
  };

  if (bail_if_stopping("encoder-probe"sv)) {
    return lifetime::desired_exit_code;
  }

  // §REVIEW-1224 P11-10：不修——服務啟動要等這次完整探測做完才開始監聽（Windows 約 1.5 秒以上）。把 2D 的探測結果存檔、啟動時
  // 先套用再背景複驗可以更快，但在複驗完之前 /serverinfo 回的編碼能力可能是錯的，/launch 也得等它；一次開機只省這一回，
  // 不值得。P11-1 讓探測少建幾次顯示卡裝置，已經縮短一段。
  const int probe_rc = video::probe_encoders();
  if (bail_if_stopping("encoder-probe"sv)) {
    return lifetime::desired_exit_code;
  }
  if (probe_rc) {
    BOOST_LOG(error) << "Video failed to find working encoder"sv;
  }

#if defined(__linux__) || defined(_WIN32)
  // §VR-PCIE-LINK：server 啟動時先探測一次雙卡與每張卡的 PCIe 鏈路（印出 [VIPLE-PCIE] 與 [VIPLE-VR-DUAL]）
  platf::linux_vr::probe_dual_gpu();
#endif

  if (bail_if_stopping("encoder-probe"sv)) {
    return lifetime::desired_exit_code;
  }

  if (http::init()) {
    BOOST_LOG(fatal) << "HTTP interface failed to initialize"sv;
    // LD-005：這條路徑不清標記（下次會當成沒正常結束、送這一輪的 log），記下原因
    logdrop::note_stopping("http-init-failed");

#ifdef _WIN32
    BOOST_LOG(fatal) << "To relaunch VipleStream-Server successfully, use the shortcut in the Start Menu. Do not run the server executable manually."sv;
    std::this_thread::sleep_for(10s);
#endif

    return -1;
  }

  if (bail_if_stopping("mdns"sv)) {
    return lifetime::desired_exit_code;
  }

  std::unique_ptr<platf::deinit_t> mDNS;
  auto sync_mDNS = std::async(std::launch::async, [&mDNS, shutdown_event]() {
    if (shutdown_event->peek()) {
      return;
    }
    mDNS = platf::publish::start();
  });

  if (bail_if_stopping("upnp"sv)) {
    return lifetime::desired_exit_code;
  }

  std::unique_ptr<platf::deinit_t> upnp_unmap;
  auto sync_upnp = std::async(std::launch::async, [&upnp_unmap, shutdown_event]() {
    if (shutdown_event->peek()) {
      return;
    }
    upnp_unmap = upnp::start();
  });

  // VipleStream: STUN NAT traversal prober
  std::unique_ptr<platf::deinit_t> stun_prober;
  auto sync_stun = std::async(std::launch::async, [&stun_prober, shutdown_event]() {
    if (shutdown_event->peek()) {
      return;
    }
    stun_prober = stun::start();
  });

  // VipleStream: Relay signaling client (optional, depends on config)
  std::unique_ptr<platf::deinit_t> relay_client;
  auto sync_relay = std::async(std::launch::async, [&relay_client, shutdown_event]() {
    if (shutdown_event->peek()) {
      return;
    }
    relay_client = relay::start();
  });

  // §SERVERINFO-WARM：編碼器找得到（驅動已經起來）才先問；PyroWave 的結果只問一次，太早問到「不能用」就會一直留著
  auto sync_caps = std::async(std::launch::async, [probe_rc, shutdown_event]() {
    if (probe_rc || shutdown_event->peek()) {
      return;
    }
    nvhttp::warm_capability_checks();
  });

  // FIXME: Temporary workaround: Simple-Web_server needs to be updated or replaced
  if (bail_if_stopping("servers"sv)) {
    return lifetime::desired_exit_code;
  }

#ifdef _WIN32
  // VipleStream 2.0 §VR（M1b S1-07／S1-18）：VR pipe（bridge，K3：一啟動就建、DACL 先只有 SY）與只給提升管理員的
  // admin pipe（--vr-selftest 等 CLI 的通道）。不變式 5：vr_pcvr=disabled 時完全不啟動，VR 程式碼閒置。
  std::unique_ptr<platf::deinit_t> vr_services;
  if (config::vr.pcvr != config::vr_t::pcvr_e::disabled) {
    vr_services = platf::vr_admin::start_services();
  }
#endif

  std::thread httpThread {nvhttp::start};
  std::thread configThread {confighttp::start};
  std::thread rtspThread {rtsp_stream::start};

  // §BROWSER：瀏覽器閘道是 HTTP／RTSP 的 client，等三個伺服器的執行緒都開了才啟動。沒啟用時什麼都不做
  std::unique_ptr<platf::deinit_t> browser_gateway;
  if (!shutdown_event->peek()) {
    browser_gateway = browser_stream::start();
  }

  if (shutdown_event->peek()) {
    // §STARTUP-STOP（LD-005）：已起的三條執行緒交由下方既有收尾 join，跳過托盤與 startup_complete()
    BOOST_LOG(info) << "[VIPLE-STARTUP-STOP] stop requested during servers - skipping the rest of startup"sv;
  } else {
#ifdef _WIN32
    // If we're using the default port and GameStream is enabled, warn the user
    if (config::sunshine.port == 47989 && is_gamestream_enabled()) {
      BOOST_LOG(fatal) << "GameStream is still enabled in GeForce Experience! This *will* cause streaming problems with VipleStream-Server!"sv;
      BOOST_LOG(fatal) << "Disable GameStream on the SHIELD tab in GeForce Experience or change the Port setting on the Advanced tab in the VipleStream-Server Web UI."sv;
    }
#endif

    if (tray_is_enabled && config::sunshine.system_tray) {
      BOOST_LOG(info) << "Starting system tray"sv;
#ifdef _WIN32
      // TODO: Windows has a weird bug where when running as a service and on the first Windows boot,
      // the tray icon would not appear even though VipleStream-Server is running correctly otherwise.
      // Restarting the service would allow the icon to appear normally.
      // For now we will keep the Windows tray icon on a separate thread.
      // Ideally, we would run the system tray on the main thread for all platforms.
      system_tray::init_tray_threaded();
#elif defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
      portable_tray_ready = system_tray::init_tray() == 0;
#else
      system_tray::init_tray();
#endif
    }

    // §AUTO-UPDATE：update_mode（off／notify／install）的自動檢查；有常駐圖示時由它登記通知出口
    self_update::start_auto(config::sunshine.update_mode);

    // §LOGDROP：到這裡才算啟動完成。上次的標記還在，才會等 log 寫完再送上一輪。
    logdrop::startup_complete();

    mainThreadLoop(shutdown_event);
  }

  // LD-018：以下每一步之前記一行；卡住時 10 秒強制結束會印出最後一步
  shutdown_step("main-loop-returned");

  // §LOGDROP：迴圈返回就是正常關閉。要在拆執行緒之前清掉，收尾中的串流結束才看得到關閉旗標。
  logdrop::mark_clean_exit();

#ifdef _WIN32
  // 先中止進行中的 selftest（它持有 VR 預約、可能開著 vr_probe），再停 admin pipe 與 bridge（BYE(SERVER_SHUTDOWN)）
  shutdown_step("vr-services");
  vr_services.reset();
#endif

  // §BROWSER：先收閘道，它手上的 HTTP 連線才不會讓下面的 join 多等
  shutdown_step("browser-gateway");
  browser_gateway.reset();

  // §XFER-STOP：服務正常結束時同步收掉進行中的上傳（仍在寫的由 https_server 解構時的 ~chunk_upload_t 刪）
  shutdown_step("xfer-abort");
  file_transfer::manager::instance().abort_all("server_stopping");

  shutdown_step("join-nvhttp");
  httpThread.join();
  shutdown_step("join-confighttp");
  configThread.join();
  shutdown_step("join-rtsp");
  rtspThread.join();

  // §REVIEW-1215 R004：先等訊號處理常式結束再停 task_pool，避免處理常式在此之後才用到它
  shutdown_step("signal-dispatch");
  stop_signal_dispatch();
  // 伺服器執行緒都收掉了：剩下的解構換成第二段期限
  arm_shutdown_watchdog(k_teardown_limit_s);
  task_pool_stop_guard.disable();
  shutdown_step("task-pool");
  task_pool.stop();
  task_pool.join();

#ifdef _WIN32
  // Restore global NVIDIA control panel settings
  // §PERF-1113-R2（A4）：開場重套設定檔的工作改在背景做。還原之前先等它做完，再看 owning_undo_file——
  // 那個狀態是它寫的，而且 nvprefs_instance 不可以兩條執行緒同時用。
  nvprefs_restore_guard.disable();
  shutdown_step("nvprefs");
  platf::streaming_start_tasks_wait();
  if (nvprefs_instance.owning_undo_file() && nvprefs_instance.load()) {
    nvprefs_instance.restore_global_profile();
    nvprefs_instance.unload();
  }
#endif

  // LD-018：以下原本都是區域變數的解構，log 只看得到 locals-teardown。照同樣的順序（宣告的相反）逐個放掉並記名字；
  // sync_* 要先等完，開機後馬上關閉時那條執行緒可能還在寫這個指標。
  shutdown_step("capability-checks");
  sync_caps.wait();
  shutdown_step("relay");
  sync_relay.wait();
  relay_client.reset();
  shutdown_step("stun");
  sync_stun.wait();
  stun_prober.reset();
  shutdown_step("upnp");
  sync_upnp.wait();
  upnp_unmap.reset();
  shutdown_step("mdns");
  sync_mDNS.wait();
  mDNS.reset();
  shutdown_step("input");
  input_deinit_guard.reset();
  shutdown_step("apps");  // 結束執行中的遊戲與還原指令
  proc_deinit_guard.reset();
  shutdown_step("platform");
  platf_deinit_guard.reset();
  // 剩下的區域變數（Windows 的 session monitor、log）
  shutdown_step("locals-teardown");
  return lifetime::desired_exit_code;
}
