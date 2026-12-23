/**
 * @file src/system_tray.cpp
 * @brief Definitions for the system tray icon and notification system.
 */
// macros
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1

  #if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #include <accctrl.h>
    #include <aclapi.h>
    #define TRAY_ICON WEB_DIR "images/sunshine.ico"
    #define TRAY_ICON_PLAYING WEB_DIR "images/sunshine-playing.ico"
    #define TRAY_ICON_PAUSING WEB_DIR "images/sunshine-pausing.ico"
    #define TRAY_ICON_LOCKED WEB_DIR "images/sunshine-locked.ico"
  #elif defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
    #define TRAY_ICON SUNSHINE_TRAY_PREFIX "-tray"
    #define TRAY_ICON_PLAYING SUNSHINE_TRAY_PREFIX "-playing"
    #define TRAY_ICON_PAUSING SUNSHINE_TRAY_PREFIX "-pausing"
    #define TRAY_ICON_LOCKED SUNSHINE_TRAY_PREFIX "-locked"
  #elif defined(__APPLE__) || defined(__MACH__)
    #define TRAY_ICON WEB_DIR "images/logo-sunshine-16.png"
    #define TRAY_ICON_PLAYING WEB_DIR "images/sunshine-playing-16.png"
    #define TRAY_ICON_PAUSING WEB_DIR "images/sunshine-pausing-16.png"
    #define TRAY_ICON_LOCKED WEB_DIR "images/sunshine-locked-16.png"
    #include <CoreFoundation/CoreFoundation.h>
    #include <dispatch/dispatch.h>
    #include <unordered_map>
  #endif

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <csignal>
  #include <mutex>
  #include <format>
  #include <string>
  #include <thread>

  // lib includes
  #include <boost/filesystem.hpp>
  #include <boost/process/v1/environment.hpp>
  #include <tray/src/tray.h>

  // local includes
  #include "confighttp.h"
  #include "display_device.h"
  #include "file_transfer.h"
  #include "fs_picker.h"
  #include "loggable_command.h"
  #include "logging.h"
  #include "src/utf_utils.h"
  #include "platform/common.h"
  #include "process.h"
  #include "self_update.h"
  #include "src/entry_handler.h"
  #include "tray_apply_queue.h"

using namespace std::literals;

// system_tray namespace
namespace system_tray {
  static std::atomic tray_initialized = false;
  // §STARTUP-STOP：已經要求結束。停止可能剛好落在圖示建立的那幾毫秒，那時 end_tray 還沒有東西可關
  static std::atomic tray_exit_requested = false;
  int end_tray();  // init_tray 會用到，定義在後面

  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening UI from system tray"sv;
    launch_ui();
  }

  void tray_reset_display_device_config_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Resetting display device config from system tray"sv;

    std::ignore = display_device::reset_persistence();
  }

  void tray_restart_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Restarting from system tray"sv;

    platf::restart();
  }

  // VipleStream §N — file transfer tray callbacks ────────────────────────────
  //
  // 兩個 menu item 在 stream 未啟動時 disabled（由 update_tray_playing/stopped
  // 同步切換）。Callback 進入時再做一次 race-safe 確認。
  //
  // 「Send to client」流程：
  //   1. 確認 active stream + manager 沒 busy
  //   2. 開 native file picker，使用者選一個檔
  //   3. file_transfer::manager::queue_send_to_client → 命令塞入 client queue
  //   4. Client 下次 poll 拿到命令、回頭 GET /transfer/blob?token=… 拉檔
  //
  // 「Receive from client」流程（§XFER-PICK，2026-12-07 起；同 Chrome 遠端桌面「哪一邊出檔案就在哪一邊選」）：
  //   1. 確認 active stream + manager 沒 busy
  //   2. 排 pick_upload 命令；client 下次 poll 拿到後在 client 裝置上跳選檔視窗
  //   3. 使用者選好 → client POST /transfer/blob?token=…&filename=…&size=…，落在 host 的 Downloads
  //   原本的「host 網頁瀏覽 client 目錄、挑檔拉回來」（list_dir／upload_from_client）已拿掉：client 端沒有同意也沒有範圍限制
  /**
   * VipleStream §N — forward declared 給 tray xfer callbacks 用。實作在
   * `tray` 變數宣告之後（line ~212）才合法 reference `tray`。
   */
  // §REVIEW-1103：檔案傳輸選單的通知改走排隊的版本，避免跟串流開始／停止時
  // 背景執行緒的 update_tray_* 同時改 tray 結構並呼叫 tray_update。
  static void show_tray_balloon_owned(const std::string &title, const std::string &text);

  void tray_xfer_send_cb([[maybe_unused]] struct tray_menu *item) {
    auto owner = proc::proc.running_owner_uuid();
    if (proc::proc.running() <= 0 || owner.empty()) {
      BOOST_LOG(info) << "[VIPLE-XFER] tray Send: no active stream / no owner uuid";
      show_tray_balloon_owned("File transfer", "No active stream. Start streaming first.");
      return;
    }
    if (file_transfer::manager::instance().busy()) {
      BOOST_LOG(info) << "[VIPLE-XFER] tray Send: another transfer in progress";
      show_tray_balloon_owned("File transfer", "Another transfer in progress. Wait for it to finish.");
      return;
    }
    fs_picker::open_options opts;
    opts.title = "VipleStream — Select file to send to client";
    auto chosen = fs_picker::pick_open_file(opts);
    if (!chosen) {
      BOOST_LOG(info) << "[VIPLE-XFER] tray Send: user cancelled";
      return;
    }
    auto token = file_transfer::manager::instance().queue_send_to_client(owner, *chosen);
    if (token.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] tray Send: queue failed (" << loggable::file(chosen->filename().string()) << ')';  // §REVIEW-1224 S4-4
      return;
    }
    BOOST_LOG(info) << "[VIPLE-XFER] tray Send: queued token=" << token.substr(0, 8) << "..."  // §REVIEW-1219：只留前 8 碼
                    << " owner=" << owner;
  }

  void tray_xfer_recv_cb([[maybe_unused]] struct tray_menu *item) {
    auto owner = proc::proc.running_owner_uuid();
    if (proc::proc.running() <= 0 || owner.empty()) {
      BOOST_LOG(info) << "[VIPLE-XFER] tray Receive: no active stream / no owner uuid";
      show_tray_balloon_owned("File transfer", "No active stream. Start streaming first.");
      return;
    }
    if (file_transfer::manager::instance().busy()) {
      BOOST_LOG(info) << "[VIPLE-XFER] tray Receive: another transfer in progress";
      show_tray_balloon_owned("File transfer", "Another transfer in progress. Wait for it to finish.");
      return;
    }
    // §XFER-PICK：請 client 在自己那邊選檔，不再開網頁、不再瀏覽 client 的目錄
    auto token = file_transfer::manager::instance().queue_pick_upload(owner);
    if (token.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] tray Receive: queue pick_upload failed owner=" << owner;
      return;
    }
    BOOST_LOG(info) << "[VIPLE-XFER] tray Receive: queued pick_upload token=" << token.substr(0, 8)
                    << "... owner=" << owner;
    show_tray_balloon_owned("File transfer", "Choose the file to send on the client device.");
  }

  // VipleStream §SELF-UPDATE — 常駐圖示「Check for updates...」（兩段式）──────────
  // 第一次點只查版本；有新版時選單文字換成「Install update vX.Y.Z」，第二次點才
  // 下載＋驗證＋安裝（串流中拒絕）。進度／結果用 balloon 通知；文字指標必須長存
  // （tray 只存指標），所以用 static 緩衝；所有從背景執行緒改 tray 狀態的路徑都持
  // 同一把 s_tray_mtx。
  static constexpr int k_update_idx = 7;
  static std::mutex s_tray_mtx;
  static void set_update_menu_state(bool busy, const std::string &label);
  static void show_tray_balloon_owned(const std::string &title, const std::string &text);

  void tray_check_update_cb([[maybe_unused]] struct tray_menu *item) {
    auto notify = [](const std::string &title, const std::string &text) {
      show_tray_balloon_owned(title, text);
    };
    auto on_state = [](bool busy, const std::string &label) {
      set_update_menu_state(busy, label);
    };
    if (self_update::pending()) {
      BOOST_LOG(info) << "[VIPLE-UPDATE] install requested from system tray";
      std::string why;
      if (!self_update::install_pending_async(notify, on_state, &why)) {
        show_tray_balloon_owned("VipleStream update", why.empty() ? "An update is already in progress." : why);
      }
      return;
    }
    BOOST_LOG(info) << "[VIPLE-UPDATE] check requested from system tray";
    if (!self_update::check_async(notify, on_state)) {
      show_tray_balloon_owned("VipleStream update", "An update check is already in progress.");
    }
  }

  void tray_report_problem_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "[VIPLE-REPORT] opening web report modal from system tray";
    launch_ui("/troubleshooting?report=1"s);
  }

  void tray_quit_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Quitting from system tray"sv;

  #ifdef _WIN32
    // If we're running in a service, return a special status to
    // tell it to terminate too, otherwise it will just respawn us.
    if (GetConsoleWindow() == nullptr) {
      lifetime::exit_sunshine(ERROR_SHUTDOWN_IN_PROGRESS, true);
      return;
    }
  #endif

    lifetime::exit_sunshine(0, true);
  }

  // Tray menu - use named static arrays (compound literals are not standard C++)
  // VipleStream §N — index 持有的 menu item 位置（後面 update_tray_*
  // 用來切換 disabled）。如果 menu 順序變動，**記得**同步更新這兩個 index。
  static constexpr int k_xfer_send_idx = 2;
  static constexpr int k_xfer_recv_idx = 3;

  static struct tray_menu tray_menu_items[] = {
    // todo - use boost/locale to translate menu strings
    {.text = "Open VipleStream", .cb = tray_open_ui_cb},
    {.text = "-"},
    // VipleStream §N — 兩項都預設 disabled，update_tray_playing 啟用、
    // update_tray_stopped 關回 disabled。
    {.text = "Send file to client...",     .disabled = 1, .cb = tray_xfer_send_cb},
    {.text = "Receive file from client...", .disabled = 1, .cb = tray_xfer_recv_cb},
    {.text = "-"},
    // 12-07 使用者：拿掉捐款的子項目、這一項不可選（保留這一列，後面各項的 index 才不會移動）
    {.text = "Donate", .disabled = 1},
    {.text = "-"},
    // VipleStream §SELF-UPDATE — index 固定為 k_update_idx（放在 #ifdef 區塊之前，
    // 各平台索引一致）。
    {.text = "Check for updates...", .cb = tray_check_update_cb},
    {.text = "Report a problem...", .cb = tray_report_problem_cb},
  // Currently display device settings are only supported on Windows
  #ifdef _WIN32
    {.text = "Reset Display Device Config", .cb = tray_reset_display_device_config_cb},
  #endif
    {.text = "Restart", .cb = tray_restart_cb},
    {.text = "Quit", .cb = tray_quit_cb},
    {.text = nullptr}
  };

  static struct tray tray = {
    .icon = TRAY_ICON,
    .tooltip = PROJECT_NAME,
    .menu = tray_menu_items,
    .iconPathCount = 4,
    .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING},
  };

  // §REVIEW-1213 U057#2：常駐圖示的狀態模型與套用佇列。
  // 以前每個 update_tray_*／show_tray_balloon_owned／set_update_menu_state 都持 s_tray_mtx
  // 呼叫 tray_update，而 tray_update 會同步等托盤執行緒（Linux：g_main_context_invoke＋條件變數；
  // Windows：SendMessage）；托盤執行緒若正在選單回呼（檔案傳輸、檢查更新）又要拿 s_tray_mtx，
  // 兩邊互等就死結，連關機的 tray_exit 也一起卡住。
  // 現在：s_tray_mtx 只保護 s_model 與排隊（持鎖期間不呼叫 tray_update）；每次變更複製成一份
  // 自帶字串的快照放進佇列，由專用的套用執行緒在不持任何鎖的情況下逐筆 tray_update。
  // 呼叫者（包含托盤執行緒自己的選單回呼，以及持 running_sessions_mtx 的 stream.cpp）排隊後
  // 立刻返回，誰都不再同步等托盤執行緒。
  struct tray_model_t {
    const char *icon = TRAY_ICON;
    std::string tooltip = PROJECT_NAME;
    bool xfer_disabled = true;
    bool update_busy = false;
    std::string update_label = "Check for updates...";
  };

  struct tray_op_t {
    tray_model_t model;
    std::string notif_title;
    std::string notif_text;
    const char *notif_icon = nullptr;
    void (*notif_cb)() = nullptr;
  };

  static tray_model_t s_model;

  // 只由套用執行緒呼叫，不持任何鎖；tray 與 tray_menu_items 在 init 之後只在這裡改。
  static void apply_tray_op(tray_op_t &op) {
    if (!tray_initialized) {
      return;
    }
    // 套用用的字串要活過 tray_update（Windows 同步複製、Linux 等到托盤執行緒做完才返回），
    // 也要活到下一次套用前（選單文字指標留在 tray_menu_items）。只有套用者會寫。
    static tray_op_t s_applied;
    s_applied = std::move(op);
    tray_menu_items[k_xfer_send_idx].disabled = s_applied.model.xfer_disabled ? 1 : 0;
    tray_menu_items[k_xfer_recv_idx].disabled = s_applied.model.xfer_disabled ? 1 : 0;
    tray_menu_items[k_update_idx].disabled = s_applied.model.update_busy ? 1 : 0;
    tray_menu_items[k_update_idx].text = s_applied.model.update_label.c_str();
    tray.icon = s_applied.model.icon;
    tray.tooltip = s_applied.model.tooltip.c_str();
    tray.notification_title = s_applied.notif_title.empty() ? nullptr : s_applied.notif_title.c_str();
    tray.notification_text = s_applied.notif_text.empty() ? nullptr : s_applied.notif_text.c_str();
    tray.notification_icon = s_applied.notif_icon;
    tray.notification_cb = s_applied.notif_cb;
    tray_update(&tray);
  }

  // 刻意不解構（new 出來不 delete）：行程結束時套用執行緒可能卡在已停止的托盤 loop 上，
  // 靜態解構去 join 會讓結束卡住；end_tray 會改呼叫 detach_on_exit。
  static apply_worker_t<tray_op_t> &tray_worker() {
    static auto *w = new apply_worker_t<tray_op_t>(apply_tray_op);
    return *w;
  }

  // 在 s_tray_mtx 內由 mutate 改模型並排隊（可排多筆）；post 只拿佇列的鎖，不會等托盤執行緒。
  template<class F>
  static void change_tray(F &&mutate) {
    if (!tray_initialized) {
      return;
    }
    std::lock_guard<std::mutex> lg(s_tray_mtx);
    mutate([&](tray_op_t op) {
      tray_worker().post(std::move(op));
    });
  }

  static tray_op_t make_op(const std::string &title = {}, const std::string &text = {}, const char *icon = nullptr, void (*cb)() = nullptr) {
    tray_op_t op;
    op.model = s_model;
    op.notif_title = title;
    op.notif_text = text;
    op.notif_icon = icon;
    op.notif_cb = cb;
    return op;
  }

  // VipleStream §SELF-UPDATE — 擁有字串的 balloon（背景執行緒、托盤執行緒都可用）
  static void show_tray_balloon_owned(const std::string &title, const std::string &text) {
    change_tray([&](auto &&push) {
      push(make_op(title, text, TRAY_ICON));
    });
  }

  static void set_update_menu_state(bool busy, const std::string &label) {
    change_tray([&](auto &&push) {
      s_model.update_busy = busy;
      s_model.update_label = label;
      push(make_op());
    });
  }

  const char *GetResourcePath(const char *relativePath) {
  #ifdef __APPLE__
    if (!relativePath || !*relativePath) {
      return nullptr;
    }

    // Simple cache ensures our string pointers live forever
    static std::unordered_map<std::string, std::string> g_cache;
    auto search = g_cache.find(relativePath);
    if (search != g_cache.end()) {
      return search->second.c_str();
    }

    // If we're running from an .app bundle, get the internal Resources dir
    CFBundleRef bundle = CFBundleGetMainBundle();
    if (!bundle) {
      return relativePath;
    }

    CFURLRef resourcesURL = CFBundleCopyResourcesDirectoryURL(bundle);
    if (!resourcesURL) {
      return relativePath;
    }

    char resourcesPath[PATH_MAX];
    bool ok = CFURLGetFileSystemRepresentation(
      resourcesURL,
      true,
      reinterpret_cast<UInt8 *>(resourcesPath),
      sizeof(resourcesPath)
    );
    CFRelease(resourcesURL);
    if (!ok) {
      return relativePath;
    }

    std::string full;
    if (relativePath && relativePath[0] == '/') {
      full = relativePath;
    } else {
      full = std::string(resourcesPath) + "/" + relativePath;
    }

    BOOST_LOG(debug) << "System Tray: using " << full << " for icon path";

    auto [it, inserted] = g_cache.emplace(relativePath, std::move(full));
    return it->second.c_str();
  #else
    return relativePath;
  #endif
  }

  int init_tray() {
  #ifdef _WIN32
    // If we're running as SYSTEM, Explorer.exe will not have permission to open our thread handle
    // to monitor for thread termination. If Explorer fails to open our thread, our tray icon
    // will persist forever if we terminate unexpectedly. To avoid this, we will modify our thread
    // DACL to add an ACE that allows SYNCHRONIZE access to Everyone.
    {
      PACL old_dacl;
      PSECURITY_DESCRIPTOR sd;
      auto error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "GetSecurityInfo() failed: "sv << error;
        return 1;
      }

      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        error = GetLastError();
        BOOST_LOG(warning) << "AllocateAndInitializeSid() failed: "sv << error;
        return 1;
      }

      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl;
      error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetEntriesInAcl() failed: "sv << error;
        return 1;
      }

      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetSecurityInfo() failed: "sv << error;
        return 1;
      }
    }

    // Wait for the shell to be initialized before registering the tray icon.
    // This ensures the tray icon works reliably after a logoff/logon cycle.
    while (GetShellWindow() == nullptr) {
      Sleep(1000);
    }
  #endif

  #ifdef __APPLE__
    // if these icon paths are relative, resolve to internal .app Resources path
    tray.allIconPaths[0] = GetResourcePath(TRAY_ICON);
    tray.allIconPaths[1] = GetResourcePath(TRAY_ICON_LOCKED);
    tray.allIconPaths[2] = GetResourcePath(TRAY_ICON_PLAYING);
    tray.allIconPaths[3] = GetResourcePath(TRAY_ICON_PAUSING);

    tray.icon = tray.allIconPaths[0];
  #endif

    if (tray_init(&tray) < 0) {
      BOOST_LOG(warning) << "Failed to create system tray"sv;
      return 1;
    }

    BOOST_LOG(info) << "System tray created"sv;
    tray_initialized = true;
    if (tray_exit_requested) {
      // 要求結束時圖示還沒建好（end_tray 什麼都沒做）：自己收掉，否則主迴圈會一直等到 10 秒後被強制結束
      BOOST_LOG(info) << "[VIPLE-STARTUP-STOP] stop requested while the tray icon was being created"sv;
      end_tray();
      return 1;
    }

    // §AUTO-UPDATE：自動檢查的通知與選單狀態走常駐圖示
    self_update::set_ui(
      [](const std::string &title, const std::string &text) {
        show_tray_balloon_owned(title, text);
      },
      [](bool busy, const std::string &label) {
        set_update_menu_state(busy, label);
      }
    );

    // VipleStream §SELF-UPDATE — 上次更新腳本留下的結果檔：跳一次「已更新」通知
    if (auto updated = self_update::take_last_result()) {
      if (updated->rfind("FAILED", 0) == 0) {
        BOOST_LOG(warning) << "[VIPLE-UPDATE] last self-update failed: " << *updated;
        show_tray_balloon_owned("VipleStream update failed", *updated + " (see config/self_update.log)");
      }
      else {
        BOOST_LOG(info) << "[VIPLE-UPDATE] self-update completed: now running " << PROJECT_VERSION
                        << " (updater reported " << *updated << ")";
        show_tray_balloon_owned("VipleStream updated", "Now running version " + std::string(PROJECT_VERSION) + ".");
      }
    }
    return 0;
  }

  int process_tray_events() {
    if (!tray_initialized) {
      BOOST_LOG(error) << "System tray is not initialized"sv;
      return 1;
    }

    // Block until an event is processed or tray_quit() is called
    return tray_loop(1);
  }

  int end_tray() {
    tray_exit_requested = true;
    if (tray_initialized.exchange(false)) {
      // §REVIEW-1213 U057#2：不再接新的常駐圖示更新，也不等套用執行緒。
      tray_worker().detach_on_exit();
      tray_exit();
    }
    return 0;
  }

  // §REVIEW-1213 U057#2：以下四個都只在 s_tray_mtx 內改模型、排隊，放鎖之後才 tray_update。
  // 每個仍排兩筆：先換圖示不帶通知，再帶通知（與原本兩次 tray_update 的順序相同）。
  void update_tray_playing(std::string app_name) {
    if (!tray_initialized) {
      return;
    }
    change_tray([&](auto &&push) {
      // VipleStream §N — stream 開始時啟用檔案傳輸 menu items
      s_model.xfer_disabled = false;
      s_model.icon = TRAY_ICON_PLAYING;
      push(make_op());
      const auto msg = std::format("Streaming started for {}", app_name);
      s_model.tooltip = msg;
      push(make_op("Stream Started", msg, TRAY_ICON_PLAYING));
    });
  }

  void update_tray_pausing(std::string app_name) {
    if (!tray_initialized) {
      return;
    }
    change_tray([&](auto &&push) {
      s_model.icon = TRAY_ICON_PAUSING;
      push(make_op());
      const auto msg = std::format("Streaming paused for {}", app_name);
      s_model.tooltip = msg;
      push(make_op("Stream Paused", msg, TRAY_ICON_PAUSING));
    });
  }

  void update_tray_stopped(std::string app_name) {
    if (!tray_initialized) {
      return;
    }
    change_tray([&](auto &&push) {
      // VipleStream §N — stream 結束時 disable 檔案傳輸 menu items
      s_model.xfer_disabled = true;
      s_model.icon = TRAY_ICON;
      push(make_op());
      s_model.tooltip = PROJECT_NAME;
      push(make_op("Application Stopped", std::format("Application {} successfully stopped", app_name), TRAY_ICON));
    });
  }

  void update_tray_require_pin() {
    if (!tray_initialized) {
      return;
    }
    change_tray([&](auto &&push) {
      s_model.icon = TRAY_ICON;
      push(make_op());
      s_model.tooltip = PROJECT_NAME;
      push(make_op("Incoming Pairing Request", "Click here to complete the pairing process", TRAY_ICON_LOCKED, []() {
        launch_ui("/pin");
      }));
    });
  }

  // Threading functions available on all platforms
  static void tray_thread_worker() {
    platf::set_thread_name("system_tray");
    BOOST_LOG(info) << "System tray thread started"sv;

    // Initialize the tray in this thread
    if (init_tray() != 0) {
      BOOST_LOG(error) << "Failed to initialize tray in thread"sv;
      return;
    }

    // Main tray event loop
    while (process_tray_events() == 0);

    BOOST_LOG(info) << "System tray thread ended"sv;
  }

  int init_tray_threaded() {
    try {
      auto tray_thread = std::thread(tray_thread_worker);

      // The tray thread doesn't require strong lifetime management.
      // It will exit asynchronously when tray_exit() is called.
      tray_thread.detach();

      BOOST_LOG(info) << "System tray thread initialized successfully"sv;
      return 0;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << utf_utils::acp_to_utf8(e.what());
      return 1;
    }
  }

}  // namespace system_tray
#else
// SUNSHINE_TRAY 未啟用（例如明確關掉托盤）時，整段托盤實作不會編譯。
// main 的 SIGINT／SIGTERM 仍直接呼叫 end_tray()，沒有條件編譯，
// 所以這裡提供停用時的空實作，讓連結過得去。
// 可攜版改走 dlopen，SUNSHINE_TRAY 維持 1，不會進這個分支。

#include <string>

#include "system_tray.h"

namespace system_tray {
  int init_tray() {
    return -1;
  }

  int process_tray_events() {
    return -1;
  }

  int end_tray() {
    return 0;
  }

  void update_tray_playing([[maybe_unused]] std::string app_name) {}

  void update_tray_pausing([[maybe_unused]] std::string app_name) {}

  void update_tray_stopped([[maybe_unused]] std::string app_name) {}

  void update_tray_require_pin() {}

  int init_tray_threaded() {
    return -1;
  }
}  // namespace system_tray
#endif
