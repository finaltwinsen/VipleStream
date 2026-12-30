/**
 * @file src/vr/vr_orchestrator.cpp
 * @brief VipleStream 2.0 §VR M1b V5：SteamVR 編排器（設計 §D）。
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/rtsp.h"  // §PALVR-DESKTOP-RESTORE：rtsp_stream::session_count()
#include "src/vr/vr_session.h"  // 健康檢查：現在有沒有 VR 場次（active）
#include "src/steam_relaunch.h"  // §STEAM-RELAUNCH：proc::steam_game_closing()
#include "vr_bridge.h"
#include "vr_compat_host.h"  // §VR-COMPAT：相容性階梯（紀錄、健康檢查）
#include "vr_compat_store.h"  // §VR-DUAL-AUTO：量測紀錄併進相容性紀錄檔（update_record 原子寫入）
#include "vr_compat_outcome.h"  // §VR-COMPAT-LOGDROP：單次啟動結果行
#include "vr_dev_session.h"  // §VR-DEV-NOLEARN：開發用無人場次不寫回學到的姿態預測時間
#include "vr_game_exit.h"  // §VR-GAME-STUCK-NOTIFY：k_state_code_stuck
#include "vr_hold_stale.h"  // §VR-HOLD-STALE、§STEAM-HUSK：Steam 無反應或沒開始登入時重啟一次
#include "vr_hud.h"  // §VR-HUD：狀態面板的現況值（分工比例、右眼提示）
#include "vr_list_fresh.h"  // §VR-LIST-FRESH：proc::refresh_steam_if_changed()
#include "vr_orch_gate.h"  // §VR-RELAUNCH
#include "vr_orchestrator.h"
#include "vr_padmode.h"  // §VR-HOST-ACTION：場景程式 → 哪一款 Steam 遊戲（Windows）
#include "vr_platform.h"
#include "vr_predict.h"
#include "vr_runtime_lead.h"  // §DUAL-CTRL-LAG-1214
#include "vr_render_scale.h"
#include "vr_scan_plan.h"  // §VR-SCAN-BACKGROUND：先掃／背景掃／沿用
#include "vr_scan_timing.h"  // §VR-SCAN-TIMING：/launch 的介面掃描與接上 runtime 時間線
#include "vr_shortcuts.h"  // §VR-LAUNCH-HOOK
#include "vr_steam_update.h"  // §VR-UPDATE-WAIT：Steam 回報啟動失敗時剛好在更新，等更新完再重送一次
#include "vr_steam_relaunch.h"  // §VR-RELAUNCH-DIAG：上一場還沒真正結束時等它、送出後沒接上的診斷
#include "vr_xid_attrib.h"  // §XID-ATTRIB：Xid 是哪一張卡（右眼編碼器那張才算第二張卡）
#include "vr_clock.h"  // §VR-DUAL-AUTO：現在時刻換成 vr_clock ns，讀延遲窗口
#include "vr_dualgpu_latency.h"  // §VR-DUAL-AUTO：延遲 p95（編碼執行緒累計、這裡每 10 秒讀）

// §VR-GAME-STUCK-NOTIFY：VipleVr.h 補上正式編號之後，兩邊必須一致（撞號的話舊 client 會顯示錯的原因）
#ifdef VIPLE_VR_STATE_CODE_GAME_STUCK
static_assert(VIPLE_VR_STATE_CODE_GAME_STUCK == ::vr::game_exit::k_state_code_stuck);
#endif
static_assert(::vr::game_exit::k_state_code_stuck > VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED, "§VR-GAME-STUCK-NOTIFY: code 28 collides with an existing VIPLE_VR_STATE_CODE_*");
#if defined(__linux__)
  #include <cstdlib>
  #include <filesystem>
  #include <linux/ioprio.h>
  #include <sys/syscall.h>
  #include <unistd.h>

  #include "src/platform/linux/display_linux_vr.h"  // dual_test_layer_extra
  #include "src/platform/linux/linux_vr_pose.h"
  #include "src/platform/linux/vr_linux_game.h"  // §VR-LINUX-GAME
  #include "src/platform/linux/vr_linux_guard.h"
  #include "src/platform/linux/vr_linux_ipc.h"
  #include "src/platform/linux/vr_linux_steam.h"  // §VR-HOST-ACTION：Steam 的 console_log 在哪
  #include "src/platform/linux/vr_gpu_probe.h"  // §VR-DUALGPU B5：Xid 事件
  #include "vr_dualgpu_profiles.h"
  #include "vr_dualgpu_state.h"  // §VR-DUALGPU B5：失敗紀錄
#endif
#if VIPLE_VR_BRIDGE_HAS_ABI
  #include "vr_ipc_abi.h"
#endif
#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #ifdef min
    #undef min
  #endif
  #ifdef max
    #undef max
  #endif

  #include "src/platform/windows/palvr_bridge_win.h"
  #include "src/platform/windows/utf_utils.h"  // §VR-HOST-ACTION：steam_root（UTF-8）→ 路徑
  #include "src/platform/windows/vr_mv_bridge_win.h"
  // §VR-WIN-RUNTIME（異色瞳 Windows M1）：runtime 路徑的場次（run_windows_runtime_session）
  #include "src/platform/linux/linux_vr_pose.h"
  #include "src/platform/linux/vr_linux_ipc.h"
  #include "src/platform/windows/console_session.h"
  #include "src/platform/windows/vr_win_guard.h"
  #include "src/platform/windows/vr_win_runtime.h"
  // §VR-WIN-DUAL（異色瞳 Windows M2）：一卡一眼的 layer 設定、失敗紀錄、Xid、dual-test.conf 的 layer_extra（同 Linux）
  #include "src/platform/linux/display_linux_vr.h"
  #include "src/platform/linux/vr_gpu_probe.h"
  #include "vr_dualgpu_profiles.h"
  #include "vr_dualgpu_state.h"
#endif

using namespace std::literals;

namespace vr::orchestrator {
  /// §XID-ATTRIB：把 Xid 事件歸給「第二張卡（右眼編碼器那張卡）」才回傳失敗字串；第一張卡的 Xid 只記 log、回空字串，
  /// 不記成這款遊戲在一卡一眼上的失敗。PCI 查不到時沿用舊行為（保守地當成第二張卡），避免第二張卡的 Xid 完全抓不到。
  static std::string xid_failure_detail(const platf::linux_vr::xid_event_t &xe) {
    std::string eye1_pci;
    std::string why;
    const bool have_pci = platf::linux_vr::second_eye_gpu_pci(&eye1_pci, &why);
    const auto target = ::vr::xid::classify(xe.pci, eye1_pci);
    if (!::vr::xid::counts_as_second_gpu(target)) {
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] Xid " << xe.xid << " on GPU " << xe.gpu_index << " pci=" << xe.pci << " is not the right-eye GPU ("
                         << eye1_pci << ") - not attributing it to the second GPU";
      return {};
    }
    if (target == ::vr::xid::target_e::unknown) {
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] Xid " << xe.xid << " on GPU " << xe.gpu_index << " pci=" << (xe.pci.empty() ? "?" : xe.pci)
                         << ": cannot match the right-eye GPU (" << (have_pci ? eye1_pci : why) << ") - treating it as the second GPU";
    }
    return "Xid " + std::to_string(xe.xid) + " on GPU " + std::to_string((int) xe.gpu_index) + (xe.pci.empty() ? std::string() : " pci=" + xe.pci);
  }

  // §VR-RELAUNCH：vr_orch_gate.h 用數值傳狀態
  static_assert(static_cast<uint8_t>(state_e::idle) == orch_gate::k_idle);
  static_assert(static_cast<uint8_t>(state_e::precheck) == orch_gate::k_precheck);
  static_assert(static_cast<uint8_t>(state_e::driver_lost) == orch_gate::k_active_last);
  static_assert(static_cast<uint8_t>(state_e::stopping) == orch_gate::k_stopping);
  static_assert(static_cast<uint8_t>(state_e::restore_pending) == orch_gate::k_restore_pending);
  static_assert(static_cast<uint8_t>(state_e::error) == orch_gate::k_error);

  namespace {
    using steady = std::chrono::steady_clock;

    struct job_t {
      negotiated_t neg;
      app_ref_t app;
      bool force = false;
      uint64_t prewarm_seq = 0;  ///< 呼叫端交給 start() 的 prewarm() 回傳值（0＝這次 start() 沒有預先探測）
      /// §VR-HOST-ACTION（Windows）：頭盔回來接 ready 中的 HOLD——遊戲已經開著、接上 SteamVR，不再送啟動也不再偵測
      bool hold_attach = false;
    };

    /// §PREWARM：編排執行緒替某一次 prewarm() 探測好的環境
    struct prewarm_done_t {
      uint64_t seq = 0;
      platform::env_t env;
      std::chrono::steady_clock::time_point at {};
    };

    std::mutex g_mtx;
    std::condition_variable g_cv;

#ifdef _WIN32
    /// §LD-011（2026-12-19）：VR 場次不走桌面擷取（/launch 也跳過 configure_display），整場沒有任何程式碼查顯示路徑。
    /// 主機唯一的螢幕不見時（報告 BR9Q4Z），log 分不出是 /launch 之前就不見、開場幾步之間不見、還是場次中途才不見。
    /// 這裡看啟用中的路徑數，數量有變才印一行：開場（基準值）、進 ACTIVE 之前、ACTIVE 期間每 10 秒。
    /// 各條路徑共用同一個物件，run_session 開頭 reset；direct 路徑只有開場那一次。
    /// 只讀不改；只在編排執行緒用（不放擷取執行緒，那邊在幀路徑上），呼叫時不持有 g_mtx。
    /// idleS＝距離主機上一次鍵鼠輸入的秒數（client 送來、由我們注入的輸入也算），用來分辨「螢幕逾時關閉」與
    /// 「有人動過主機」；取不到印 -1。
    struct display_paths_probe_t {
      int prev = -1;  // -1＝還沒看過；-2＝查詢失敗
      steady::time_point next {};
      steady::time_point t0 {};

      void reset() {
        prev = -1;
        next = {};
        t0 = steady::now();
      }

      void sample(const char *phase, bool throttled) {
        const auto now = steady::now();
        if (throttled && now < next) {
          return;
        }
        next = now + 10s;
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        const LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
        const int cur = rc == ERROR_SUCCESS ? static_cast<int>(path_count) : -2;
        if (cur == prev) {
          return;
        }
        LASTINPUTINFO lii {};
        lii.cbSize = sizeof(lii);
        const long long idle_s = GetLastInputInfo(&lii) ? static_cast<long long>((GetTickCount() - lii.dwTime) / 1000) : -1;
        const auto session_s = std::chrono::duration_cast<std::chrono::seconds>(now - t0).count();
        const bool lost = cur <= 0;  // 走到這裡一定是數量有變：沒有路徑或查詢失敗（含第一次就是這樣）都用 warning
        BOOST_LOG(lost ? warning : info) << "[VIPLE-RES] vr session: active display paths " << prev << " -> " << cur
                                         << " phase=" << phase << " rc=" << rc << " idleS=" << idle_s << " sessionS=" << session_s
                                         << " (-1=not sampled yet, -2=query failed)";
        prev = cur;
      }
    };
    display_paths_probe_t g_display_probe;  // 只在編排執行緒讀寫
    // §VR-HOLD-STALE：上一次因 Steam 等使用者回應而放棄的對話框紀錄（只在編排執行緒讀寫；重啟 server 即遺忘）
    std::optional<::vr::hold_stale::abandoned_dialog_t> g_abandoned_dialog;
#endif
    // §VR-SHORTCUT：跟 g_mtx 分開。只會在已持有 g_mtx 時再拿這把，或完全不拿 g_mtx，避免鎖順序倒過來
    std::mutex g_session_app_mtx;
    std::string g_session_steam_app_id;

    void set_session_steam_app_id(const std::string &id) {
      std::lock_guard lk(g_session_app_mtx);
      g_session_steam_app_id = id;
    }
    std::thread g_thread;
    bool g_running = false;
    bool g_quit = false;
    bool g_kick = false;
    bool g_stop_req = false;
    /// §VR-RELAUNCH：編排執行緒正在跑一場（取走 job 時設、這一場收成 RESTORE_PENDING／ERROR 後清，都在 g_mtx 下）。
    /// start() 靠它分辨「上一場還在收」（等）、「真的在跑」（busy）與「排隊時就被取消、狀態留在 PRECHECK」（直接接手）
    bool g_in_session = false;
    bool g_session_ending = false;  ///< §VR-RELAUNCH：run_session 已返回、正在收尾（g_mtx 下）
    std::optional<job_t> g_pending;
    std::vector<job_t> g_aborted_pending;  ///< §VR-COMPAT-LOGDROP：排隊中就被 stop() 取消的 PCVR 啟動（g_mtx 下）
    std::optional<launch_params_t> g_cur_params;
    bool g_cur_win_runtime = false;  ///< §VR-WIN-RUNTIME：最近一次 start() 的 negotiated_t::win_runtime（g_mtx 下）
    bool g_cur_dual_eye = false;  ///< §VR-WIN-DUAL：最近一次 start() 的 negotiated_t::dual_eye（g_mtx 下）
    bool g_cur_encode_offload = false;  ///< §VR-ENC-OFFLOAD：最近一次 start() 的 negotiated_t::encode_offload（g_mtx 下）
    uint8_t g_cur_gpu_reason = 0;  ///< §DUAL-RULES：最近一次 start() 的 negotiated_t::gpu_reason（g_mtx 下）
    uint8_t g_cur_fovea_state = 0;  ///< §VR-HUD：最近一次 start() 的 negotiated_t::fovea_state（g_mtx 下；/resume 沿用）
    // §PREWARM（三個都在 g_mtx 下讀寫）：prewarm() 設要求、把序號加一並回傳給呼叫端；編排執行緒探測完存進
    // g_prewarm_done；PRECHECK 只在序號對得上「呼叫端交給 start() 的那一個」時沿用，用過就清
    bool g_prewarm_req = false;
    uint64_t g_prewarm_seq = 0;
    // `--steamvr-driver uninstall`（都在 g_mtx 下讀寫）：unregister_driver() 設要求並等 g_unreg_done；
    // 編排執行緒回到迴圈開頭（＝沒有編排在跑）時才做
    bool g_unreg_req = false;
    // 第三輪審查 C12：編排執行緒取走要求時就清 g_unreg_req、改設 g_unreg_running（do_unregister 做完才清）；
    // g_unreg_waiting＝有呼叫端在等結果。兩者讓「逾時之後立刻重試」拿到 busy，而不是拿到上一輪的結果、這一輪根本沒做
    bool g_unreg_running = false;
    bool g_unreg_waiting = false;
    std::optional<unregister_result_t> g_unreg_done;
    std::optional<prewarm_done_t> g_prewarm_done;

    std::atomic<uint8_t> g_state {0};
    std::atomic<uint8_t> g_start_from {0};  ///< start() 先把狀態設成 PRECHECK；轉換 log 要印真正的來源狀態
    std::atomic<uint8_t> g_stream_state {0};
    std::atomic<uint8_t> g_progress {0};
    std::atomic<uint16_t> g_code {0};
    std::atomic<uint64_t> g_seq {0};
    /// §VR-GAME-CRASH：這一場結束時 IDLE 要帶的 code（0＝沒有）。note_game_crashed() 設、start() 清
    std::atomic<uint16_t> g_end_code {0};
    /// §VR-DUALGPU B5：一卡一眼中途停了的通知（seq<<8 | reason），stream.cpp 輪詢
    std::atomic<uint32_t> g_dual_notice {0};

    /// §VR-DXVK：「啟用」時影片顯示不出來的通知（只有 seq），stream.cpp 輪詢
    std::atomic<uint32_t> g_video_notice {0};

    /// §VR-RATE-AUTO：相容性退回重啟（dual -> runtime）進行中，與完成後新擷取已有幀的序號
    std::atomic<bool> g_relaunching {false};
    std::atomic<uint32_t> g_relaunch_completed_seq {0};

    /// §VR-STEAM-BUSY：Steam 正在更新或準備遊戲的通知（seq<<8 | kind），stream.cpp 輪詢
    std::atomic<uint32_t> g_steam_busy_notice {0};
    std::mutex g_steam_busy_task_mtx;
    std::string g_steam_busy_task;

    /// 只在編排執行緒呼叫：排一則「Steam 正在忙」的通知（VIPLE_VR_NOTICE_STEAM_BUSY）
    void push_steam_busy_notice(uint8_t kind, std::string_view task) {
      {
        std::lock_guard lk(g_steam_busy_task_mtx);
        g_steam_busy_task.assign(task);
      }
      const uint32_t seq = (g_steam_busy_notice.load(std::memory_order_relaxed) >> 8) + 1;
      g_steam_busy_notice.store((seq << 8) | kind, std::memory_order_release);
    }

    /// 只在編排執行緒呼叫：排一則「這一場改成一張卡」的通知（NOTICE 6 的 reason）
    void push_dual_notice(uint8_t reason) {
      const uint32_t seq = (g_dual_notice.load() >> 8) + 1;
      g_dual_notice.store((seq << 8) | reason);
    }
    std::atomic<int64_t> g_error_until_ms {0};
    steady::time_point g_state_since = steady::now();
    /// §REVIEW-1103（B041-1）：編排執行緒取到新 job 時設 true，idle_quit_steamvr 看到就把等待計時歸零。
    /// 只在編排執行緒讀寫（thread_main 與它呼叫的 maintenance），不需要鎖。
    bool g_idle_quit_reset = false;
    /// §VR-REUSE-IDLE（只在編排執行緒讀寫）：這一場進 ACTIVE 時的 vrserver；上一場乾淨進 standby 的 vrserver 與時刻；
    /// 試過沿用而失敗的 vrserver（同一個行程不再試）
    uint32_t g_active_vrserver_pid = 0;
    std::atomic<uint32_t> g_standby_vrserver_pid {0};
    steady::time_point g_standby_at {};
    uint32_t g_idle_rearm_failed_pid = 0;
    /// §VR-COMPAT：由我們啟動或已送出結束要求的 vrserver PID（跨執行緒讀寫，用來區分使用者自己的 SteamVR）
    std::atomic<uint32_t> g_our_vrserver_pid {0};
    std::atomic<uint32_t> g_quitting_vrserver_pid {0};
#ifdef _WIN32  // 只有 Windows 的 SteamVR 卡住等待（下方 #ifdef _WIN32 區塊）用到；Linux 會出 -Wunused-variable
    std::mutex g_stuck_wait_mtx;
    uint32_t g_waited_stuck_pid = 0;
    steady::time_point g_waited_stuck_at {};
#endif

    // §VR-HOST-ACTION（docs/specs/vr_host_action.md）：Steam 在主機桌面等使用者處理時的 HOLD。
    // g_hold_mtx 是葉節點鎖：拿著它時不拿別的鎖。§REVIEW-1215 R028：start() 要把 HOLD 接上與 job 排入做成同一件事，
    // 允許先拿 g_mtx 再拿 g_hold_mtx；任何地方都不可以反過來（HTTP 執行緒的查詢／取消、stop()、編排執行緒都會碰）。
    std::mutex g_hold_mtx;
    host_action::hold_t g_hold;
    /// Windows：HOLD 被取消或逾時（run_session 已返回）——閒置關 SteamVR 不必再等
    std::atomic<bool> g_hold_release_now {false};

    /// 路徑比對鍵：斜線統一、ASCII 小寫、去尾端斜線
    std::string path_key(std::string s) {
      for (auto &c : s) {
        c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      while (!s.empty() && s.back() == '\\') {
        s.pop_back();
      }
      return s;
    }

    int64_t now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(steady::now().time_since_epoch()).count();
    }

    // §VR-SCAN-TIMING：一場一份掃描時間線（場次起點是編排器開始處理這一次 /launch）。
    // §VR-SCAN-BACKGROUND 起背景掃描執行緒會在自己的完成時刻補上 note_scan_end，所以用 g_scan_mtx 保護；
    // 每場的紀錄放在 shared_ptr 裡，舊場次的背景執行緒結束時不會碰到下一場的紀錄或已釋放的物件。
    struct scan_session_timing_t {
      scan_timing::record_t rec;
      bool ended = false;
      // §VR-SCAN-BACKGROUND：這一場用背景掃描掃的是哪個 (appid, buildid, server 版號)
      bool bg_started = false;
      uint32_t bg_appid = 0;
      std::string bg_buildid;
      std::string bg_server_version;
    };
    std::mutex g_scan_mtx;
    std::shared_ptr<scan_session_timing_t> g_scan_session;

    void begin_scan_timing(uint32_t appid) {
      auto s = std::make_shared<scan_session_timing_t>();
      scan_timing::begin(s->rec, appid, now_ms());
      std::lock_guard lk(g_scan_mtx);
      g_scan_session = std::move(s);
    }

    void note_scan_timing_start(int64_t started_ms, scan_timing::when_e when) {
      std::lock_guard lk(g_scan_mtx);
      if (g_scan_session) {
        scan_timing::note_scan_start(g_scan_session->rec, started_ms, when);
      }
    }

    void note_scan_timing_end(bool cache_hit) {
      std::optional<std::string> line;
      {
        std::lock_guard lk(g_scan_mtx);
        if (!g_scan_session) {
          return;
        }
        scan_timing::note_scan_end(g_scan_session->rec, now_ms(), cache_hit);
        line = scan_timing::take_line(g_scan_session->rec, false);
      }
      if (line) {
        BOOST_LOG(info) << *line;
      }
    }

    void note_scan_timing_attached() {
      std::optional<std::string> line;
      {
        std::lock_guard lk(g_scan_mtx);
        if (!g_scan_session) {
          return;
        }
        scan_timing::note_attached(g_scan_session->rec, now_ms());
        line = scan_timing::take_line(g_scan_session->rec, false);
      }
      if (line) {
        BOOST_LOG(info) << *line;
      }
    }

    void finish_scan_timing() {
      std::optional<std::string> line;
      {
        std::lock_guard lk(g_scan_mtx);
        if (!g_scan_session) {
          return;
        }
        auto &s = *g_scan_session;
        s.ended = true;
        // 背景掃描還在跑：等 worker 真正掃完（有結果、寫回紀錄）再補印那一行；它持有這份 shared_ptr。
        if (s.rec.open_scans > 0 && s.rec.when == scan_timing::when_e::background) {
          return;
        }
        line = scan_timing::take_line(s.rec, true);
      }
      if (line) {
        BOOST_LOG(info) << *line;
      }
    }

#if defined(_WIN32) || defined(__linux__)
    // §VR-SCAN-BACKGROUND：背景介面掃描。任務只帶值（路徑、appid、buildid）與當場時間線的 shared_ptr，
    // 不碰 compat_track_t／場次的堆疊物件；掃描結果由 record_scan 自己鎖 store 寫回。
    struct bg_scan_task_t {
      std::shared_ptr<scan_session_timing_t> session;
      uint32_t appid = 0;
      std::string buildid;
      std::filesystem::path install_dir;
      std::filesystem::path shim_binary;
      std::atomic<bool> cancel {false};
      std::atomic<bool> done {false};
    };

    struct bg_scan_worker_entry_t {
      std::shared_ptr<bg_scan_task_t> task;
      std::thread thread;
    };

    std::mutex g_bg_scan_mtx;
    std::vector<bg_scan_worker_entry_t> g_bg_workers;

    void note_scan_timing_bg_end(const std::shared_ptr<scan_session_timing_t> &session, int64_t end_ms) {
      std::optional<std::string> line;
      {
        std::lock_guard lk(g_scan_mtx);
        if (!session) {
          return;
        }
        scan_timing::note_scan_end(session->rec, end_ms, false);
        line = session->ended ? scan_timing::take_line(session->rec, true) : scan_timing::take_line(session->rec, false);
      }
      if (line) {
        BOOST_LOG(info) << *line;
      }
    }

    void bg_scan_worker(std::shared_ptr<bg_scan_task_t> task) {
      platf::set_thread_name("vr_iface_scan");
      platf::adjust_thread_priority(platf::thread_priority_e::low);
#if defined(_WIN32)
      // §VR-SCAN-IO：背景掃描跟遊戲載入同時讀同一顆磁碟時，把這條執行緒降到背景模式（I/O 優先權最低）。
      // 要在 adjust_thread_priority 之後才呼叫（背景模式中再設其他優先權會離開背景模式）；失敗就照舊。
      struct background_io_t {
        bool active = false;
        explicit background_io_t(bool ok): active(ok) {
        }
        ~background_io_t() {
          if (active) {
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
          }
        }
      } background_io {SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != 0};
#elif defined(__linux__)
      // §VR-SCAN-IO：Linux 把這條執行緒的 I/O 優先權設成 idle；不支援或沒權限就照舊（CPU 已是 low）。
      (void) ::syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0));
#endif
      const auto t0 = steady::now();
      std::string files;
      ::vr::compat::scan_stats_t stats;
      ::vr::compat::iface_verdict_t v;
      bool scan_threw = false;
      try {
        if (!task->cancel.load(std::memory_order_relaxed)) {
          v = ::vr::compat::scan_game(task->install_dir, task->shim_binary, &files, &stats, &task->cancel);
        } else {
          stats.cancelled = true;
        }
      } catch (...) {
        scan_threw = true;
        stats.cancelled = true;
      }
      const int64_t end_ms = now_ms();
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
      if (scan_threw) {
        BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] interface scan appid=" << task->appid << " threw an exception after " << ms << " ms (background)";
      } else if (!stats.cancelled && !task->cancel.load(std::memory_order_relaxed)) {
        try {
          BOOST_LOG(info) << "[VIPLE-VR-COMPAT] interface scan appid=" << task->appid << " verdict=" << v.verdict
                          << (v.detail.empty() ? "" : " (" + v.detail + ")") << " files=[" << files << "] bytes=" << stats.bytes
                          << (stats.per_file.empty() ? "" : " read=[" + stats.per_file + "]") << " ms=" << ms << " mode=background";
          ::vr::compat::record_scan(task->appid, task->buildid, v);
        } catch (...) {
          BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] interface scan appid=" << task->appid << " could not save the result (background)";
        }
      } else {
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] interface scan appid=" << task->appid << " cancelled after " << ms << " ms (background)";
      }
      note_scan_timing_bg_end(task->session, end_ms);
      task->done.store(true, std::memory_order_release);
    }

    void reap_done_bg_workers() {
      std::vector<std::thread> join;
      {
        std::lock_guard lk(g_bg_scan_mtx);
        for (auto it = g_bg_workers.begin(); it != g_bg_workers.end();) {
          if (it->task->done.load(std::memory_order_acquire)) {
            join.push_back(std::move(it->thread));
            it = g_bg_workers.erase(it);
          } else {
            ++it;
          }
        }
      }
      for (auto &t : join) {
        if (t.joinable()) {
          t.join();
        }
      }
    }

    bool session_bg_scan_started(uint32_t appid, const std::string &buildid, const std::string &server_version) {
      std::lock_guard lk(g_scan_mtx);
      const auto &s = g_scan_session;
      return s && s->bg_started && s->bg_appid == appid && s->bg_buildid == buildid && s->bg_server_version == server_version;
    }

    bool start_background_scan(uint32_t appid, const std::string &buildid, const std::filesystem::path &install_dir,
                               const std::filesystem::path &shim_binary) {
      reap_done_bg_workers();
      auto task = std::make_shared<bg_scan_task_t>();
      {
        std::lock_guard lk(g_scan_mtx);
        if (!g_scan_session) {
          return false;
        }
        task->session = g_scan_session;
        g_scan_session->bg_started = true;
        g_scan_session->bg_appid = appid;
        g_scan_session->bg_buildid = buildid;
        g_scan_session->bg_server_version = ::vr::compat::server_version();
      }
      task->appid = appid;
      task->buildid = buildid;
      task->install_dir = install_dir;
      task->shim_binary = shim_binary;
      try {
        std::lock_guard lk(g_bg_scan_mtx);
        g_bg_workers.push_back({task, std::thread()});
        g_bg_workers.back().thread = std::thread([task]() {
          bg_scan_worker(task);
        });
        return true;
      } catch (...) {
        {
          std::lock_guard lk(g_bg_scan_mtx);
          if (!g_bg_workers.empty() && g_bg_workers.back().task == task && !g_bg_workers.back().thread.joinable()) {
            g_bg_workers.pop_back();
          }
        }
        std::lock_guard lk(g_scan_mtx);
        if (g_scan_session) {
          g_scan_session->bg_started = false;
        }
        return false;
      }
    }

    /// 服務停止：取消所有背景掃描並 join。掃描在檔案／區塊之間看 cancel，不會卡住或碰到已釋放的狀態。
    void stop_background_scans() {
      std::vector<std::thread> join;
      {
        std::lock_guard lk(g_bg_scan_mtx);
        for (auto &w : g_bg_workers) {
          w.task->cancel.store(true, std::memory_order_release);
          join.push_back(std::move(w.thread));
        }
        g_bg_workers.clear();
      }
      for (auto &t : join) {
        if (t.joinable()) {
          t.join();
        }
      }
    }
#endif

#ifdef _WIN32
    bool stop_requested();

    /// §VR-HOLD-STALE：記下放棄的對話框與當時的 Steam 行程識別；查不到 Steam 行程時不留無效記憶
    void record_abandoned_dialog(const std::string &task, uint32_t appid, bool swallowed = false, bool steamvr = false) {
      const auto sp = platform::steam_process_identity();
      if (sp.pid == 0 || sp.start_id == 0) {
        g_abandoned_dialog.reset();
        return;
      }
      g_abandoned_dialog = ::vr::hold_stale::abandoned_dialog_t {task, now_ms(), appid, sp.pid, sp.start_id, swallowed, steamvr};
    }

    /// §VR-HOLD-OLD-PROMPT（SteamVR 路徑）：這款遊戲上一次的啟動還卡在 Steam 裡時，再送幾次都不會開。啟動 SteamVR 之前先把 Steam
    /// 重開一次。每次卡住最多重開一次（記憶用掉就清掉）
    bool launch_blocked_in_steam(uint32_t appid, const std::string &steam_root) {
      if (!g_abandoned_dialog || appid == 0 || g_abandoned_dialog->appid != appid || steam_root.empty()) {
        return false;
      }
      const auto &m = *g_abandoned_dialog;
      const auto cur = platform::steam_process_identity();
      host_action::blocker_t log(appid);
      log.seed(std::filesystem::path(utf_utils::from_utf8(steam_root)) / L"logs" / L"console_log.txt");
      ::vr::hold_stale::pre_restart_check_t c;
      c.has_memory = true;
      c.no_window = m.steamvr && host_action::is_session_conflict(m.task);
      c.swallowed = m.swallowed;
      c.memory_fresh = ::vr::hold_stale::is_memory_fresh(m.at_ms, now_ms());
      c.same_steam_instance = ::vr::hold_stale::is_same_steam_instance(m.steam_pid, m.steam_start_id, cur.pid, cur.start_id);
      c.prompt_in_log = log.prompt().has_value();
      c.other_game_running = platform::steam_any_game_running() != 0;
      c.auto_login = platform::steam_auto_login_configured();
      const bool go = ::vr::hold_stale::should_restart_before_launch(c);
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] an earlier launch of this game was never answered (task=" << m.task << " swallowed=" << c.swallowed
                      << " fresh=" << c.memory_fresh << " sameSteam=" << c.same_steam_instance << " stillInLog=" << c.prompt_in_log
                      << " otherGame=" << c.other_game_running << " autoLogin=" << c.auto_login << ") - "
                      << (go ? "the Steam client has to be restarted before SteamVR" : "not restarting Steam");
      return go;
    }

    /// 回傳有沒有重開。關掉了就一定再開回來，中途收到停止要求也一樣（不能把使用者的 Steam 留在關閉狀態）
    bool clear_blocked_launch(uint32_t appid, const std::string &steam_root) {
      if (!launch_blocked_in_steam(appid, steam_root)) {
        return false;
      }
      g_abandoned_dialog.reset();
      // 不用 wait_for()：停止要求會讓它立刻返回，正在存檔的 Steam 就被強制結束了
      const auto wait_gone = [](std::chrono::milliseconds limit, bool shorten_on_stop) {
        const auto t0 = steady::now();
        for (;;) {
          if (!platform::steam_running() && !platform::process_running("steamwebhelper.exe")) {
            return true;
          }
          const auto spent = steady::now() - t0;
          if (spent >= limit || (shorten_on_stop && spent >= 5s && stop_requested())) {
            return false;
          }
          std::this_thread::sleep_for(100ms);
        }
      };
      const bool asked = platform::request_steam_shutdown();
      if (!wait_gone(std::chrono::milliseconds(asked ? ::vr::hold_stale::k_graceful_shutdown_ms : 0), true)) {
        const int killed = platform::kill_steam_processes();
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] force-closed " << killed << " Steam process(es) before restarting";
        wait_gone(5s, false);
      }
      const bool started = platform::start_steam_silent();
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] restarted Steam client (started=" << started << ")";
      return true;
    }
#endif

    state_e cur() {
      return static_cast<state_e>(g_state.load());
    }

    // §REVIEW-1215 SV-R028：不修——publish() 與 g_end_code 的「讀了再送」沒有共同的鎖，watchdog 執行緒（note_game_crashed／note_game_stuck）和編排執行緒的 set_state 交錯時 IDLE 的結束原因可能被蓋回 0；加鎖會改變對 client 發布狀態的時序，要 VR 場次才驗得了。
    void publish(uint8_t stream_state, uint8_t progress, uint16_t code) {
      if (g_stream_state.load() != stream_state || g_progress.load() != progress || g_code.load() != code) {
        g_stream_state.store(stream_state);
        g_progress.store(progress);
        g_code.store(code);
        g_seq.fetch_add(1);
      }
    }

    uint8_t progress_of(state_e s) {
      switch (s) {
        case state_e::precheck:
          return 5;
        case state_e::deploy:
          return 15;
        case state_e::reg:
          return 25;
        case state_e::conflict:
          return 35;
        case state_e::quit_steamvr:
          return 40;
        case state_e::guard:
          return 45;
        case state_e::arm:
          return 50;
        case state_e::launch_steamvr:
          return 60;
        case state_e::wait_driver:
          return 70;
        case state_e::wait_hmd:
          return 85;
        case state_e::launch_app:
          return 95;
        case state_e::active:
          return 100;
        case state_e::driver_lost:
          return 60;
        default:
          return 0;
      }
    }

    void set_state(state_e to, uint16_t code = 0) {
      const auto from = cur();
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - g_state_since).count();
      g_state_since = steady::now();
      g_state.store(static_cast<uint8_t>(to));
      // start() 已先把狀態設成 PRECHECK（讓 active() 立即為真），log 記 start() 之前的狀態
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] state " << state_name(from == to ? static_cast<state_e>(g_start_from.load()) : from) << " -> " << state_name(to) << " ms=" << ms << (code ? std::format(" code={}", code) : ""s);
      // stream_state 對映（§D.2）：0–11 → ORCHESTRATING、12 → HMD_ACTIVE、13 → ORCHESTRATING+14、16 → ERROR
      const auto s = static_cast<uint8_t>(to);
      if (to == state_e::error) {
        publish(VIPLE_VR_STATE_ERROR, 0, code);
      } else if (to == state_e::active) {
        publish(VIPLE_VR_STATE_HMD_ACTIVE, 100, platform::cached_environment().openxr_other ? VIPLE_VR_STATE_CODE_OPENXR_RUNTIME_OTHER : VIPLE_VR_STATE_CODE_NONE);
      } else if (to == state_e::driver_lost) {
        publish(VIPLE_VR_STATE_ORCHESTRATING, progress_of(to), VIPLE_VR_STATE_CODE_DRIVER_LOST);
      } else if (s >= 1 && s <= 11) {
        publish(VIPLE_VR_STATE_ORCHESTRATING, progress_of(to), code);
      } else {
        // §VR-GAME-CRASH：遊戲當掉的那一場，STOPPING／RESTORE_PENDING／IDLE 都帶著原因（內容沒變就不會重送）
        publish(VIPLE_VR_STATE_IDLE, 0, g_end_code.load());
      }
      if (to == state_e::active) {
        note_scan_timing_attached();
      }
    }

    void step(const char *name, bool ok, const std::string &reason, steady::time_point t0) {
      BOOST_LOG(ok ? info : warning) << "[VIPLE-VR-ORCH] step=" << name << " result=" << (ok ? "ok" : "fail") << (reason.empty() ? ""s : " reason=" + reason)
                                     << " ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
    }

    bool stop_requested() {
      std::lock_guard lk(g_mtx);
      return g_stop_req || g_quit;
    }

    /// 若 SteamVR 正在執行且無活躍場次，而且是由我們啟動或正在結束中，最多等 20 秒讓它退出。回傳是否現在已沒在跑。
    bool wait_exiting_steamvr(bool allow_stop, const char *where) {
#ifdef _WIN32
      const uint32_t vs_pid = platform::vrserver_pid();
      if (vs_pid == 0) {
        return true;
      }
      const auto bs = bridge::status();
      const uint32_t quit_pid = g_quitting_vrserver_pid.load(std::memory_order_relaxed);
      const bool exiting = vs_pid == quit_pid || platform::vrserver_exiting();
      const bool active_session = bs.connected && !bs.peer_is_selftest && bs.other_hmd != VRIPC_OTHER_HMD_PRESENT &&
                                  bs.degraded_code == 0 && !bs.abi_mismatch_seen && !exiting;
      const bool started_by_us = vs_pid == g_our_vrserver_pid.load(std::memory_order_relaxed) ||
                                 vs_pid == g_standby_vrserver_pid.load(std::memory_order_relaxed) ||
                                 vs_pid == quit_pid || platform::guard_pending();
      const orch_gate::exiting_steamvr_input_t in {true, active_session, started_by_us, exiting};
      if (!orch_gate::should_wait_exiting_steamvr(in)) {
        return false;
      }
      {
        std::lock_guard lk(g_stuck_wait_mtx);
        if (g_waited_stuck_pid == vs_pid && steady::now() - g_waited_stuck_at < 5s) {
          return false;
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] " << where << ": SteamVR pid=" << vs_pid << " ("
                      << (exiting ? "exiting" : "started by us") << ") is still running without an active session - waiting up to "
                      << (orch_gate::k_exiting_steamvr_wait_ms / 1000) << " s for it to exit";
      const auto wt0 = steady::now();
      const auto limit = std::chrono::milliseconds(orch_gate::k_exiting_steamvr_wait_ms);
      bool gone = false;
      for (;;) {
        if (platform::vrserver_pid() == 0) {
          gone = true;
          break;
        }
        if (allow_stop && stop_requested()) {
          break;
        }
        if (steady::now() - wt0 >= limit) {
          break;
        }
        if (allow_stop) {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        } else {
          std::this_thread::sleep_for(200ms);
        }
      }
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - wt0).count();
      if (gone) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] " << where << ": SteamVR pid=" << vs_pid << " exited after " << ms << " ms";
        if (g_our_vrserver_pid.load(std::memory_order_relaxed) == vs_pid) {
          g_our_vrserver_pid.store(0, std::memory_order_relaxed);
        }
        if (g_quitting_vrserver_pid.load(std::memory_order_relaxed) == vs_pid) {
          g_quitting_vrserver_pid.store(0, std::memory_order_relaxed);
        }
        if (g_standby_vrserver_pid.load(std::memory_order_relaxed) == vs_pid) {
          g_standby_vrserver_pid.store(0, std::memory_order_relaxed);
        }
        return true;
      }
      {
        std::lock_guard lk(g_stuck_wait_mtx);
        g_waited_stuck_pid = platform::vrserver_pid();
        g_waited_stuck_at = steady::now();
      }
      BOOST_LOG(warning) << "[VIPLE-VR-ORCH] " << where << ": SteamVR pid=" << platform::vrserver_pid() << " is still running after " << ms << " ms";
      return false;
#else
      (void) allow_stop;
      (void) where;
      return true;
#endif
    }

    // ── §VR-HOST-ACTION ─────────────────────────────────────────────────────────

    /// 開遊戲之後、遊戲接上之前讀 Steam 的 console_log（規格第 2 節）。begin() 要在送出啟動之前呼叫：從那一刻的結尾讀起
    struct host_watch_t {
      std::optional<host_action::detector_t> det;
      host_action::launch_track_t track;  ///< §VR-LAUNCH-LEFTOVER：追蹤這一次啟動的 ActionID／Task／狀態
      host_action::tail_reader_t tail;
      steady::time_point last_poll {};
      bool on = false;
      bool begun = false;  ///< §VR-LAUNCH-LEFTOVER：begin() 成功過（遊戲接上後 end() 仍可保留 tail／track 給收場判斷）
      uint32_t appid = 0;
      bool app_seen = false;  ///< §VR-LINUX-LAUNCH-VR：這次啟動之後 Steam 寫過這款遊戲的 GameAction 行（它收到並開始處理了）
      uint64_t app_lines = 0;  ///< 這款遊戲的 GameAction 行累計幾行（§VR-HOLD-EULA：看接受合約之後啟動有沒有往下走）
      host_action::tail_reader_t ui_tail;  ///< §VR-HOLD-EULA：Steam 介面的 log（webhelper_js.txt），只看「合約都接受了」那一行
      bool eula_complete = false;  ///< 讀到那一行了（take_eula_complete() 取走）
      host_action::tail_reader_t content_tail;  ///< §VR-UPDATE-WAIT：Steam 的更新紀錄 content_log.txt
      std::optional<steam_update::tracker_t> update_tracker;  ///< 只追這一款遊戲的更新狀態
      std::optional<steam_update::wait_t> update_wait;  ///< 啟動失敗後正在等更新完成
      uint8_t busy_kind = 0;  ///< §VR-STEAM-BUSY：目前通知頭盔的忙碌種類（1＝更新中，2＝其他準備；0＝無）
      std::string busy_task;
      steady::time_point last_busy_notice {};
      host_action::blocker_t blocker;  ///< §VR-HOLD-OLD-PROMPT：先前沒人回答、擋住這一次啟動的對話框
      bool swallowed = false;  ///< 這一次啟動真的被它擋住了

      void begin(const std::filesystem::path &log, uint32_t app) {
        blocker = host_action::blocker_t(app);
        swallowed = false;
        blocker.seed(log);
        tail = host_action::tail_reader_t(log);
        tail.open_at_end();
        ui_tail = host_action::tail_reader_t(log.parent_path() / "webhelper_js.txt");
        ui_tail.open_at_end();
        content_tail = host_action::tail_reader_t(log.parent_path() / "content_log.txt");
        content_tail.open_at_end();
        update_tracker.emplace(app);
        update_tracker->seed(log.parent_path() / "content_log.txt");
        update_wait.reset();
        app_lines = 0;
        eula_complete = false;
        busy_kind = 0;
        busy_task.clear();
        last_busy_notice = {};
        det.emplace(app);
        track.reset(app);
        appid = app;
        app_seen = false;
        last_poll = {};
        on = true;
        begun = true;
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] watching Steam's console log for dialogs on the host (appid=" << appid << ")";
      }

      void end() {
        on = false;
        update_wait.reset();
        busy_kind = 0;
        busy_task.clear();
        last_busy_notice = {};
      }

      /// §VR-UPDATE-WAIT：把 content_log 目前已寫入的行餵給 tracker（收到 launch_failed 時立刻再讀一次，避免少看同一刻的更新行）
      void refresh_content() {
        if (!begun || !update_tracker) {
          return;
        }
        for (const auto &line : content_tail.poll()) {
          update_tracker->feed(line);
        }
      }

      /// §VR-LAUNCH-LEFTOVER：收場決定是否交給殘留監看執行緒前，不經節流先把最後不到 250 ms 的新行餵進 track
      void flush() {
        if (!begun) {
          return;
        }
        const int64_t t = now_ms();
        for (const auto &line : tail.poll()) {
          if (const auto ga = host_action::parse_line(line); ga && ga->appid == appid) {
            app_seen = true;
            ++app_lines;
            track.feed(*ga, t);
          } else if (!ga && host_action::is_steam_start_line(line)) {
            track.note_steam_restart();  // §VR-LAUNCH-LEFTOVER：場次中 Steam 重開過，那一次啟動已經不在了
          }
        }
      }

      /// 最多每 250 ms 讀一次；回這一輪的事件
      std::vector<host_action::event_t> poll() {
        std::vector<host_action::event_t> out;
        if (!on) {
          return out;
        }
        const auto now = steady::now();
        if (now - last_poll < 250ms) {
          return out;
        }
        last_poll = now;
        const int64_t t = now_ms();
        refresh_content();
        const auto rot = tail.rotations();
        for (const auto &line : tail.poll()) {
          if (const auto ga = host_action::parse_line(line); ga && ga->appid == appid) {
            app_seen = true;
            ++app_lines;
            track.feed(*ga, t);
          } else if (!ga && host_action::is_steam_start_line(line)) {
            track.note_steam_restart();
          }
          blocker.feed(line, t);
          auto ev = det->feed(line, t);
          if (ev.kind != host_action::event_t::kind_e::none) {
            out.push_back(std::move(ev));
          }
        }
        if (tail.rotations() != rot) {
          BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam's console log was rotated - reading the new file from the start";
        }
        auto ev = det->tick(t);
        if (ev.kind != host_action::event_t::kind_e::none) {
          out.push_back(std::move(ev));
        }
        if (const auto b = blocker.tick(t)) {
          swallowed = true;
          BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam ignored this launch: an earlier launch of this game is still waiting for the user (task="
                             << b->task << " appid=" << appid << ")";
          out.push_back(det->adopt(b->task, b->action, t));
        }
        // §VR-STEAM-BUSY：初次偵測到忙碌就立刻推一次；忙的期間每 30 秒再推一次，忙完就清掉停止重送
        bool pushed_busy = false;
        for (const auto &e : out) {
          if (e.kind == host_action::event_t::kind_e::steam_busy) {
            busy_kind = host_action::steam_busy_kind(e.task);
            busy_task = e.task;
            last_busy_notice = now;
            push_steam_busy_notice(busy_kind, busy_task);
            pushed_busy = true;
          }
        }
        if (!pushed_busy) {
          if (update_wait) {
            // §VR-UPDATE-WAIT：等更新完成期間沿用 steam_busy kind=1（頭盔顯示 Steam 正在更新），每 30 秒重推一次
            if (busy_kind != 1 || now - last_busy_notice >= 30s) {
              busy_kind = 1;
              busy_task = "Updating";
              last_busy_notice = now;
              push_steam_busy_notice(busy_kind, busy_task);
            }
          } else if (det && det->steam_busy()) {
            if (busy_kind != 0 && now - last_busy_notice >= 30s) {
              last_busy_notice = now;
              push_steam_busy_notice(busy_kind, busy_task);
            }
          } else {
            busy_kind = 0;
            busy_task.clear();
            last_busy_notice = {};
          }
        }
        for (const auto &line : ui_tail.poll()) {
          if (host_action::is_eula_complete_line(line, appid)) {
            eula_complete = true;
          }
        }
        return out;
      }

      bool take_eula_complete() {
        const bool v = eula_complete;
        eula_complete = false;
        return v;
      }

      /// §VR-UPDATE-WAIT：Steam 回報啟動失敗時，這款遊戲有沒有還沒完成的更新
      bool update_in_progress() const {
        return update_tracker && update_tracker->pending();
      }

      /// 開始等更新完成（呼叫端已確認 update_in_progress()），並立刻用既有的 steam_busy 通知頭盔
      void begin_update_wait(int64_t now_ms, int64_t max_wait_ms) {
        if (!update_tracker) {
          return;
        }
        update_wait.emplace(now_ms, max_wait_ms);
        busy_kind = 1;
        busy_task = "Updating";
        last_busy_notice = steady::now();
        push_steam_busy_notice(busy_kind, busy_task);
      }

      bool update_waiting() const {
        return update_wait.has_value();
      }

      steam_update::wait_tick_t tick_update_wait(int64_t now_ms) {
        if (!update_wait || !update_tracker) {
          return {};
        }
        const auto r = update_wait->tick(*update_tracker, now_ms);
        if (r.action != steam_update::wait_action_e::wait) {
          update_wait.reset();
        }
        return r;
      }

      void stop_update_wait() {
        update_wait.reset();
      }

      bool content_seen() const {
        return update_tracker && update_tracker->seen();
      }

      bool content_app_running() const {
        return update_tracker && update_tracker->app_running();
      }

      bool content_update_pending() const {
        return update_tracker && update_tracker->pending();
      }

      bool content_update_running() const {
        return update_tracker && update_tracker->running();
      }

      bool content_installed() const {
        return update_tracker && update_tracker->installed();
      }
    };

    // ── §VR-LAUNCH-LEFTOVER ─────────────────────────────────────────────────────
    // 獨立的監看執行緒與鎖（絕不與 g_mtx／g_hold_mtx 巢狀）：下一場可能是別的遊戲、編排執行緒正忙著，
    // 殘留的那一款仍要自己看住、避免在主機桌面冒出來。
#if defined(__linux__) || defined(_WIN32)
  #ifdef _WIN32
    // 定義在下面（HOLD 與 Windows 收場那兩段）
    bool hold_active();
    const char *quit_result_name(platform::quit_e q);
    template<class F>
    bool settle_steamvr(F &&abort);
  #endif
    constexpr size_t k_leftover_max_entries = 4;

    struct leftover_entry_t {
      uint64_t token = 0;
      uint32_t appid = 0;
      host_action::tail_reader_t tail;
      host_action::launch_track_t track;
      host_action::leftover_t lo {0, 0, 0};
      std::filesystem::path install_dir;  ///< Windows 用（照安裝目錄找／結束行程）
      bool steamvr_before = false;  ///< Windows：Steam 走到開行程的最後幾步之前 SteamVR 就開著（使用者自己開的）：不關它
      int64_t started_ms = 0;
    };

    std::mutex g_leftover_mtx;
    std::condition_variable g_leftover_cv;
    std::thread g_leftover_thread;
    bool g_leftover_thread_active = false;
    bool g_leftover_shutdown = false;
    uint64_t g_leftover_next_token = 0;
    std::vector<leftover_entry_t> g_leftover_entries;
    uint64_t g_leftover_busy_token = 0;
    uint32_t g_leftover_busy_appid = 0;
    bool g_leftover_busy_cancelled = false;
    bool g_leftover_busy_stopping = false;
    int64_t g_leftover_busy_started_ms = 0;
    std::filesystem::path g_leftover_busy_install_dir;
    /// 每款遊戲「新的啟動」的序號（g_leftover_mtx 保護）。同一款每來一次新的啟動（平面或 VR 的 /launch、編排自己送出啟動之前）
    /// 就加一；場次送出啟動時記下當時的號碼，收場要登記殘留監看時號碼變了＝之後又有人開了這一款，那就不是我們該看的。
    /// 用序號不用時間：取消與登記在不同執行緒，先後只差幾毫秒（停止旗標設了就回來，編排執行緒晚一點才收場）
    std::unordered_map<uint32_t, uint64_t> g_leftover_launch_seq;

    void log_leftover_done(uint32_t appid, const char *reason, int64_t elapsed_ms) {
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: appid=" << appid << " done (" << reason << ") after " << elapsed_ms << " ms";
    }

    void leftover_thread_main() {
      for (;;) {
        std::vector<uint64_t> tokens;
        {
          std::lock_guard lk(g_leftover_mtx);
          if (g_leftover_shutdown || g_leftover_entries.empty()) {
            g_leftover_thread_active = false;
            g_leftover_cv.notify_all();
            return;
          }
          tokens.reserve(g_leftover_entries.size());
          for (const auto &e : g_leftover_entries) {
            tokens.push_back(e.token);
          }
        }
        for (const uint64_t tok : tokens) {
          std::optional<leftover_entry_t> cur;
          {
            std::lock_guard lk(g_leftover_mtx);
            if (g_leftover_shutdown) {
              break;
            }
            for (auto it = g_leftover_entries.begin(); it != g_leftover_entries.end(); ++it) {
              if (it->token == tok) {
                cur = std::move(*it);
                g_leftover_entries.erase(it);
                g_leftover_busy_token = cur->token;
                g_leftover_busy_appid = cur->appid;
                g_leftover_busy_cancelled = false;
                g_leftover_busy_stopping = false;
                g_leftover_busy_started_ms = cur->started_ms;
                g_leftover_busy_install_dir = cur->install_dir;
                break;
              }
            }
          }
          if (!cur) {
            continue;
          }
          const int64_t t = now_ms();
          for (const auto &line : cur->tail.poll()) {
            if (const auto ga = host_action::parse_line(line); ga && ga->appid == cur->appid) {
              cur->track.feed(*ga, t);
            } else if (!ga && host_action::is_steam_start_line(line)) {
              cur->track.note_steam_restart();
            }
          }
          // Steam 還沒走到開行程那一步就不必掃行程（也不可以停，見 launch_track_t::process_created）
#if defined(__linux__)
          const auto procs = cur->track.process_created() ? platf::linux_vr::find_game_processes(cur->appid) : std::vector<platf::linux_vr::game_proc_t> {};
#else
          const auto procs = cur->track.process_created() ? platf::win_vr::find_game_processes(cur->install_dir) : std::vector<platf::win_vr::game_proc_t> {};
          if (!cur->track.launching()) {
            cur->steamvr_before = platf::win_vr::steamvr_running();
          }
#endif
          const auto tick_res = cur->lo.tick(cur->track, !procs.empty(), t);
          if (tick_res.action == host_action::leftover_action_e::stop_game) {
            bool skip_stop = false;
            {
              std::lock_guard lk(g_leftover_mtx);
              if (g_leftover_shutdown || g_leftover_busy_cancelled) {
                skip_stop = true;
              } else {
                g_leftover_busy_stopping = true;
              }
            }
            if (!skip_stop) {
#if defined(__linux__)
              const std::string desc = platf::linux_vr::describe_procs(procs);
              (void) platf::linux_vr::terminate_game(cur->appid);
#else
              const std::string desc = platf::win_vr::describe_procs(procs);
              std::vector<platf::win_vr::game_proc_t> remaining;
              (void) platf::win_vr::terminate_game_processes(cur->install_dir, &remaining);
#endif
              BOOST_LOG(warning) << "[VIPLE-VR-ORCH] leftover launch: appid=" << cur->appid
                                 << " started after the session ended - stopped it (" << desc << ")";
              cur->lo.note_stopped(now_ms());
              bool cancelled = false;
              {
                std::lock_guard lk(g_leftover_mtx);
                g_leftover_busy_stopping = false;  // 遊戲停完了：同一款的新啟動可以往下走，不必等下面關 SteamVR
                cancelled = g_leftover_shutdown || g_leftover_busy_cancelled;
              }
              g_leftover_cv.notify_all();
#ifdef _WIN32
              // 這次啟動順手帶起來的 SteamVR 也關掉；使用者自己先開的、或有場次正在用的不動。
              // 「使用者自己先開的」看 steamvr_before：Steam 走到開行程的最後幾步之前 SteamVR 就開著（每輪更新，
              // 所以監看期間他才開的也算）。SteamVR 剛起來未滿 20 秒不可以關（會讓 vrserver 當掉），等的這段可以被
              // 新場次、同一款的新啟動、關閉服務打斷。
              // §REVIEW-1220 T22：不修（第 2 條）——Steam 走到最後幾步之後、遊戲被我們停掉之前的那幾秒，使用者剛好用別的頭盔開了
              // SteamVR 的話會被一起關掉。Windows 上分不出 SteamVR 是誰開的（我們的虛擬頭盔驅動讓 vrcompositor 一定在跑，
              // 不能拿它當「有頭盔在用」）；要分得出來得讓 driver 回報目前作用中的頭盔是不是我們的，沒有實機對照過不動。
              const auto keep_steamvr = []() {
                if (active() || hold_active()) {
                  return true;
                }
                std::lock_guard lk(g_leftover_mtx);
                return g_leftover_shutdown || g_leftover_busy_cancelled;
              };
              if (!cancelled && !cur->steamvr_before && platf::win_vr::steamvr_running() && !keep_steamvr() &&
                  settle_steamvr(keep_steamvr) && !keep_steamvr() && platf::win_vr::steamvr_running()) {
                g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
                // §REVIEW-1220 T22：不修（第 6 條之二）——quit_steamvr 等 SteamVR 退出最久 15 秒、不能中途打斷；剛好這時關閉服務，
                // shutdown() 會等這條執行緒而超過 Windows 給服務的 10 秒。要改得把 platform::quit_steamvr 拆成送出與等待兩段
                // （四個呼叫點共用），這裡發生的條件是「殘留的遊戲剛被停掉的那幾秒內關服務」，先不動。
                const auto q = platform::quit_steamvr(false);
                BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: quit the SteamVR it started: " << quit_result_name(q);
              }
#else
              (void) cancelled;
#endif
            }
          }
          bool done_now = tick_res.action == host_action::leftover_action_e::give_up;
          bool cancelled_after = false;
          {
            std::lock_guard lk(g_leftover_mtx);
            const bool drop = done_now || g_leftover_shutdown || g_leftover_busy_cancelled;
            if (!done_now && g_leftover_busy_cancelled && !g_leftover_shutdown) {
              cancelled_after = true;
            }
            g_leftover_busy_token = 0;
            g_leftover_busy_appid = 0;
            g_leftover_busy_cancelled = false;
            g_leftover_busy_stopping = false;
            g_leftover_busy_started_ms = 0;
            g_leftover_busy_install_dir.clear();
            if (!drop) {
              // 取代與上限檢查已在 start_leftover_launch 做過，直接放回佇列
              g_leftover_entries.push_back(std::move(*cur));
            }
          }
          if (done_now) {
            log_leftover_done(cur->appid, tick_res.reason, now_ms() - cur->started_ms);
          } else if (cancelled_after) {
            log_leftover_done(cur->appid, "cancelled", now_ms() - cur->started_ms);
          }
        }
        {
          std::unique_lock lk(g_leftover_mtx);
          if (g_leftover_shutdown || g_leftover_entries.empty()) {
            g_leftover_thread_active = false;
            g_leftover_cv.notify_all();
            return;
          }
          g_leftover_cv.wait_for(lk, 1s, []() {
            return g_leftover_shutdown || g_leftover_entries.empty();
          });
        }
      }
    }

    /// @param launch_seq 這一場送出啟動之前 cancel_leftover_launch() 回的序號
    /// @param launches_sent 這一場自己送出的啟動次數
    void start_leftover_launch(uint32_t appid, host_action::tail_reader_t tail, host_action::launch_track_t track, uint64_t launch_seq,
                               int launches_sent, std::filesystem::path install_dir = {}) {
      if (appid == 0 || track.state() != host_action::launch_state_e::pending) {
        return;
      }
      // §REVIEW-1220 T22：不修（第 10 條）——只看「Steam 已經在準備」（pending）的啟動。還沒有任何一行（Steam 被這次啟動順便
      // 冷啟動、還在登入）與停在會自己往下走的 ShowInterstitials 這兩種，場次結束後遊戲仍可能自己開在桌面。要收就得
      // 「先登記、之後看到的第一個 ActionID 當成我們的」，那一個也可能是主機前的人自己開的；寧可留在桌面也不關錯。
      if (!host_action::leftover_should_watch(track, launches_sent)) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=" << appid << ", but "
                        << (track.steam_restarted() ? std::string("Steam was restarted during the session") :
                                                      std::format("it saw {} launch(es) of this title and this session sent {}", track.actions_seen(), launches_sent))
                        << " - not watching (the pending launch may be someone else's)";
        return;
      }
#ifdef _WIN32
      if (install_dir.empty()) {
        return;
      }
      const bool steamvr_before = platf::win_vr::steamvr_running();
#else
      const bool steamvr_before = false;
#endif
      const int64_t t = now_ms();
      const uint32_t action_id = track.action();
      const std::string task = track.task();
      std::vector<std::pair<uint32_t, int64_t>> replaced_logs;
      std::thread to_join;
      bool superseded = false;
      {
        std::lock_guard lk(g_leftover_mtx);
        if (g_leftover_shutdown) {
          return;
        }
        // 這一場送出啟動之後，同一款又有新的啟動（從別的裝置接手、改用平面開、重送）：Steam 手上那一次已經歸新的場次。
        // 那邊的 cancel 比我們的收場早到（只設停止旗標就回來），所以要在登記這一頭擋
        const auto seq_it = g_leftover_launch_seq.find(appid);
        superseded = seq_it == g_leftover_launch_seq.end() || seq_it->second != launch_seq;
        if (!superseded) {
          for (auto it = g_leftover_entries.begin(); it != g_leftover_entries.end();) {
            if (it->appid == appid) {
              replaced_logs.emplace_back(it->appid, t - it->started_ms);
              it = g_leftover_entries.erase(it);
            } else {
              ++it;
            }
          }
          if (g_leftover_busy_appid == appid) {
            g_leftover_busy_cancelled = true;
          }
          const size_t active_busy = g_leftover_busy_token != 0 && !g_leftover_busy_cancelled ? 1u : 0u;
          while (g_leftover_entries.size() + active_busy >= k_leftover_max_entries && !g_leftover_entries.empty()) {
            replaced_logs.emplace_back(g_leftover_entries.front().appid, t - g_leftover_entries.front().started_ms);
            g_leftover_entries.erase(g_leftover_entries.begin());
          }
          leftover_entry_t e;
          e.token = ++g_leftover_next_token;
          e.appid = appid;
          e.tail = std::move(tail);
          e.track = std::move(track);
          e.lo = host_action::leftover_t(appid, action_id, t);
          e.install_dir = std::move(install_dir);
          e.steamvr_before = steamvr_before;
          e.started_ms = t;
          g_leftover_entries.push_back(std::move(e));
          if (!g_leftover_thread_active && g_leftover_thread.joinable()) {
            to_join = std::move(g_leftover_thread);
          }
        }
      }
      if (superseded) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=" << appid
                        << ", but the same title was launched again after this session's launch - not watching (it belongs to the newer launch)";
        return;
      }
      for (const auto &[old_id, ms] : replaced_logs) {
        log_leftover_done(old_id, "replaced", ms);
      }
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: Steam is still preparing appid=" << appid << " (ActionID " << action_id << ", "
                      << (task.empty() ? std::string("unknown") : task) << ") after the session ended - watching for up to 20 min so the game does not start on the host by itself";
      if (to_join.joinable()) {
        to_join.join();
      }
      {
        std::lock_guard lk(g_leftover_mtx);
        if (!g_leftover_shutdown && !g_leftover_thread_active && !g_leftover_entries.empty()) {
          g_leftover_thread_active = true;
          g_leftover_thread = std::thread(leftover_thread_main);
        }
      }
      g_leftover_cv.notify_all();
    }
#endif

    /// 進 HOLD（或 HOLD 中又跳下一個對話框）並推 STATE ERROR code 24 給這一場的頭盔。沒有配對身分（認不出是哪個頭盔，
    /// 查不到也接不回）就不 HOLD、照原本的流程等到逾時。回傳有沒有在 HOLD 中
    bool hold_enter(const job_t &job, const std::string &task, bool steamvr = false) {
      if (job.neg.owner_uuid.empty()) {
        BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam is waiting for the user on the host (task=" << task << " appid=" << job.app.steam_app_id
                           << ") but this session has no paired identity - not holding";
        return false;
      }
      bool first = false;
      {
        std::lock_guard lk(g_hold_mtx);
        first = !g_hold.active();
        g_hold.enter(job.neg.owner_uuid, job.app.app_id, job.app.steam_app_id, job.app.name, task, now_ms(), steamvr);
      }
      BOOST_LOG(warning) << "[VIPLE-VR-HOLD] " << (first ? "enter" : "next dialog") << ": Steam is waiting for the user on the host (task=" << task
                         << " appid=" << job.app.steam_app_id << " app=\"" << job.app.name << "\") - asking the headset to switch to the host desktop";
      publish(VIPLE_VR_STATE_ERROR, 0, VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED);
      return true;
    }

    /// 遊戲接上了：waiting → ready。STATE 改回 ORCHESTRATING（頭盔回來時新的串流不會先收到 code 24）
    bool hold_mark_ready() {
      bool ok = false;
      {
        std::lock_guard lk(g_hold_mtx);
        ok = g_hold.mark_ready(now_ms());
      }
      if (ok) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] ready: the game connected - waiting up to " << host_action::k_ready_max_ms / 1000
                        << " s for the headset to come back";
        publish(VIPLE_VR_STATE_ORCHESTRATING, progress_of(state_e::launch_app), VIPLE_VR_STATE_CODE_NONE);
      }
      return ok;
    }

    /// §VR-HOLD-EARLY（2026-12-08）：使用者在主機上回答完 Steam 的對話框（continues）、之後幾秒沒有下一個對話框：
    /// 不等遊戲接上就 waiting → ready，讓頭盔馬上結束桌面串流、回 VR 的等待畫面（遊戲還在啟動，編排器繼續等 runtime）。
    /// 12-08 配戴：回答完之後桌面串流又停了 20 秒才切回 VR（等遊戲整個起來），使用者：「應該要馬上切入 VR 模式等待」
    bool hold_mark_answered() {
      bool ok = false;
      {
        std::lock_guard lk(g_hold_mtx);
        ok = g_hold.mark_ready(now_ms());
      }
      if (ok) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] ready (early): the user answered Steam and nothing else is asking - the headset can come back and wait in VR "
                           "while the game starts (up to " << host_action::k_ready_max_ms / 1000 << " s)";
        publish(VIPLE_VR_STATE_ORCHESTRATING, progress_of(state_e::launch_app), VIPLE_VR_STATE_CODE_NONE);
      }
      return ok;
    }

    struct hold_tick_t {
      host_action::hold_end_e end = host_action::hold_end_e::none;
      bool attached = false;
    };

    hold_tick_t hold_tick() {
      hold_tick_t r;
      std::lock_guard lk(g_hold_mtx);
      r.attached = g_hold.take_attached();
      r.end = g_hold.tick(now_ms());
      return r;
    }

    bool hold_active() {
      std::lock_guard lk(g_hold_mtx);
      return g_hold.active();
    }

    /// 這一場以別的原因結束（遊戲自己結束、失敗、server 關閉）：還在 HOLD 的話收掉
    void hold_clear(const char *why) {
      bool was = false;
      {
        std::lock_guard lk(g_hold_mtx);
        was = g_hold.active();
        g_hold.clear();
      }
      if (was) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] ended: " << why;
      }
    }

    /// run_session／run_linux_session 任何路徑返回都收掉 HOLD；keep＝Windows 的 ready（留給頭盔回來接）
    struct hold_scope_t {
      bool keep = false;

      ~hold_scope_t() {
        if (!keep) {
          hold_clear("session ended");
        }
      }
    };

    /// 在編排執行緒上等條件（每 50 ms 查一次，bridge 有狀態事件時由 on_bridge_event 提早叫醒）；stop 要求或逾時回 false
    template<class F>
    bool wait_for(std::chrono::milliseconds timeout, F &&cond) {
      const auto end = steady::now() + timeout;
      while (steady::now() < end) {
        if (cond()) {
          return true;
        }
        if (stop_requested()) {
          return false;
        }
        std::unique_lock lk(g_mtx);
        g_cv.wait_for(lk, 50ms);
      }
      return cond();
    }

    enum class previous_run_outcome_e : uint8_t {
      ready,
      stopped,
    };

    struct previous_run_gate_t {
      bool was_running = false;
      previous_run_outcome_e outcome = previous_run_outcome_e::ready;
    };

    enum class steam_client_state_e : uint8_t {
      running,
      not_running,
      unknown,
    };

    /// §VR-RELAUNCH-DIAG：Steam 用戶端在不在跑。Windows 由 platform::steam_client_running() 判斷：
    /// 只剩 steamwebhelper.exe 也算在跑，行程清單查詢失敗回 unknown（照舊等待）。
    /// 其他平台的 vr_stub 恆回 false，分不出「沒在跑」與「查不到」，不在每次開場新增行程列舉，照舊等待。
    steam_client_state_e steam_client_state() {
#ifdef _WIN32
      const auto running = platform::steam_client_running();
      if (!running) {
        return steam_client_state_e::unknown;
      }
      return *running ? steam_client_state_e::running : steam_client_state_e::not_running;
#else
      return steam_client_state_e::unknown;
#endif
    }

    /// §VR-RELAUNCH-DIAG：送出啟動之前看 content_log 是否還標著這款上一場 App Running。
    /// 只有看得到這個旗標、而且現在沒有遊戲行程時才等（最多 k_previous_exit_wait_ms；使用者停止立刻回報）。
    /// Steam 根本沒在執行時這個旗標一定是舊的，不要等；查不到答案時照舊等。
    /// 沒看到旗標或已有行程時立刻回 ready，行為跟以前一樣直接送出。
    previous_run_gate_t wait_for_previous_steam_run(const std::filesystem::path &content_log, uint32_t appid, bool game_process_running) {
      previous_run_gate_t r;
      if (content_log.empty() || appid == 0) {
        return r;
      }
      steam_update::tracker_t tracker(appid);
      tracker.seed(content_log);
      r.was_running = tracker.app_running();
      if (!r.was_running) {
        return r;
      }
      if (steam_client_state() == steam_client_state_e::not_running) {
        BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid
                        << ": Steam is not running - ignoring stale App Running in Steam content_log";
        return r;
      }
      if (game_process_running) {
        BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid
                        << ": Steam content_log still marks the previous run App Running, but a game process is present - not waiting (same as before)";
        return r;
      }
      BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid << ": Steam content_log still marks the previous run App Running - waiting up to "
                      << (steam_relaunch::k_previous_exit_wait_ms / 1000) << " s before sending the launch";
      host_action::tail_reader_t tail(content_log);
      tail.open_at_end();
      uint64_t rotations = tail.rotations();
      const auto t0 = steady::now();
      for (;;) {
        for (const auto &line : tail.poll()) {
          tracker.feed(line);
        }
        if (tail.rotations() != rotations) {
          // Steam 重開或輪替 content_log：舊檔的狀態跟著舊 Steam 一起不算，重新從新檔最後一行起算
          rotations = tail.rotations();
          tracker = steam_update::tracker_t(appid);
          tracker.seed(content_log);
          BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid << ": Steam content log rotated while waiting - re-read appRunning="
                          << (tracker.app_running() ? 1 : 0);
        }
        const int64_t waited = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
        const auto action = steam_relaunch::previous_action(tracker.app_running(), game_process_running, stop_requested(), waited);
        if (action == steam_relaunch::previous_action_e::send) {
          BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid << ": the previous run cleared in Steam content_log after " << waited
                          << " ms - sending the launch";
          r.outcome = previous_run_outcome_e::ready;
          return r;
        }
        if (action == steam_relaunch::previous_action_e::stopped) {
          BOOST_LOG(info) << "[VIPLE-VR-RELAUNCH] appid=" << appid << ": stopped while waiting for the previous run to end after " << waited
                          << " ms";
          r.outcome = previous_run_outcome_e::stopped;
          return r;
        }
        if (action == steam_relaunch::previous_action_e::give_up) {
          BOOST_LOG(warning) << "[VIPLE-VR-RELAUNCH] appid=" << appid << ": Steam content_log still marks the previous run App Running after "
                             << waited << " ms - sending the launch anyway";
          return r;
        }
        std::unique_lock lk(g_mtx);
        g_cv.wait_for(lk, 100ms);
      }
    }

    /**
     * @brief §QUIT-SETTLE 的可中斷版（§VR-RELAUNCH）：等 vrserver 啟動滿 20 秒才可以結束它（platform::wait_steamvr_settled
     *        同一個條件），但每 100 ms 問一次 abort()，回 true 就不等了。
     *        原本直接呼叫 platform::wait_steamvr_settled()，最久卡 20 秒、什麼都叫不醒：2026-12-06 實測場次剛開就結束時，
     *        QUIT_STEAMVR 停在這裡 16 秒、閒置關 SteamVR 停在這裡 15 秒，這段期間的 /launch 全部 503。
     * @return true＝已經可以結束 SteamVR；false＝abort() 要求放棄
     */
    template<class F>
    bool settle_steamvr(F &&abort) {
      const auto t0 = steady::now();
      bool ok = true;
      for (;;) {
        if (orch_gate::steamvr_settled(platform::vrserver_uptime_ms())) {
          break;
        }
        if (abort()) {
          ok = false;
          break;
        }
        // 與 platform 版相同的保險：系統時間異常時不要無窮等待
        if (steady::now() - t0 >= std::chrono::milliseconds(orch_gate::k_settle_ms + 5000)) {
          BOOST_LOG(warning) << "[VIPLE-VR-ORCH] quit-settle timed out waiting for uptime"sv;
          break;
        }
        std::unique_lock lk(g_mtx);
        g_cv.wait_for(lk, 100ms);
      }
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
      if (waited >= 100 || !ok) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=quit-settle waitedMs=" << waited << (ok ? " (vrserver uptime < 20 s)" : " aborted (stop or new session)");
      }
      return ok;
    }

    /**
     * @brief bridge 的事件 sink（在 bridge 執行緒上呼叫，不可阻塞）：只把編排執行緒從等待裡叫醒，讓它早一點看到
     *        「driver 好了／斷了／HMD 開始或停止呈現」，條件照舊由編排執行緒自己判斷。
     *
     * 不呼叫 kick()：那會跑一整輪維護，連得上 pipe 的本機行程就能反覆觸發。握手被拒、pipe 狀態、WELCOME 也不叫醒——
     * 那些不必通過驗證就能產生。叫醒與等待之間沒有共用的鎖，漏掉一次就是照舊等到 50 ms 的輪詢。
     */
    void on_bridge_event(const bridge::event_t &e) {
      switch (e.kind) {
        case bridge::event_e::ready:
        case bridge::event_e::teardown:
          // 每條通過握手的連線各只有一次，不限速也不佔下面的限速額度：SteamVR 已開著時 READY 之後一兩個幀週期
          // 就是 HMD_PRESENTING，共用額度的話後者會被丟掉、WAIT_HMD 又得等 50 ms 的輪詢
          g_cv.notify_all();
          return;
        case bridge::event_e::driver_state:
#if VIPLE_VR_BRIDGE_HAS_ABI
          if (e.a == VRIPC_ST_HMD_PRESENTING || e.a == VRIPC_ST_HMD_STANDBY || e.a == VRIPC_ST_DEGRADED) {
            break;
          }
#endif
          return;
        default:
          return;
      }
      // 通過握手的對端可以連續送 STATE：這幾種 STATE 合起來 20 ms 內只叫醒一次，其餘交給 50 ms 的輪詢
      static std::atomic<int64_t> last_wake_ms {0};
      const int64_t now = now_ms();
      const int64_t last = last_wake_ms.load(std::memory_order_relaxed);
      if (last != 0 && now - last < 20) {
        return;
      }
      last_wake_ms.store(now, std::memory_order_relaxed);
      g_cv.notify_all();
    }

    /// §PREWARM：PRECHECK 能沿用的探測結果最多放多久（中間隔著編碼器探測與啟動 app；超過就照舊完整探測）
    constexpr auto k_prewarm_max_age = 5s;
    // §VR-CTRL-EXTRAP：vr_ctrl_extrap_ms = auto 時 SteamVR 對控制器的外插上限。區網本來就只外插約 20 ms（等於不變），
    // 外出時是 45～55 ms（砍到 20 ms）——上限以內的部分維持原樣，手的畫面不會比在家裡時更晚。
    // §VR-CTRL-PREDICT（2026-11-15）：auto 改成「預測到顯示時刻＋用加速度修正」（driver 的 ctrl_predictor_t），這個值只給舊 driver 用
    constexpr int k_ctrl_extrap_auto_ms = 20;

    /// 取出替這個 job 的 /launch 預先探測好的環境（序號要對得上、而且夠新）；取過就清，不會被下一場誤用
    [[maybe_unused]] std::optional<platform::env_t> take_prewarmed_env(uint64_t seq) {
      std::lock_guard lk(g_mtx);
      if (!g_prewarm_done) {
        return std::nullopt;
      }
      auto done = std::move(*g_prewarm_done);
      g_prewarm_done.reset();
      if (seq == 0 || done.seq != seq || steady::now() - done.at > k_prewarm_max_age) {
        return std::nullopt;
      }
      return std::move(done.env);
    }

    /// 失敗：ERROR(code)；disarm；STATE 保留 10 s
    void fail(uint16_t code, const std::string &why) {
      BOOST_LOG(error) << "[VIPLE-VR-ORCH] error code=" << code << " reason=" << why;
      ::vr::rscale::end_session();
      bridge::set_armed(false);
#ifdef _WIN32
      if (!::vr::active()) {
        ::vr::mv_bridge::stop();
      }
#endif
      g_error_until_ms.store(now_ms() + 10000);
      set_state(state_e::error, code);
    }

#if VIPLE_VR_BRIDGE_HAS_ABI
    /// §DUAL-CTRL-LAG-1214：走我們 OpenXR runtime 的場次（Windows 的 runtime／一卡一眼、Linux 全部）開始時呼叫。
    /// 這條路徑沒有 SteamVR driver 可收 v2p，姿態預測改由追蹤發布的時間提前量補（src/vr/vr_runtime_lead.h）
    void begin_runtime_lead(const negotiated_t &neg) {
      const auto &p = neg.params;
      const int64_t period_ns = p.period_ns > 0 ? static_cast<int64_t>(p.period_ns) : 1000000000ll / std::max(1, p.hz);
      const uint32_t display_us = p.disp_hz > 0 ? 1000000u / static_cast<uint32_t>(p.disp_hz) : static_cast<uint32_t>(period_ns / 1000);
      const bool persist = ::vr::dev_session::keeps_learning(p.dev_mask);  // §VR-DEV-NOLEARN
      const auto s = ::vr::runtime_lead::session_begin(display_us, period_ns, persist);
      BOOST_LOG(info) << "[VIPLE-VR-PREDICT] runtime session start leadUs=" << s.us << (s.learned ? " (learned)" : " (default: display period + 41 ms)")
                      << std::format(" display={:.1f}Hz", display_us ? 1e6 / display_us : 0.0) << " (§DUAL-CTRL-LAG-1214)";
      if (!persist) {
        BOOST_LOG(info) << "[VIPLE-VR-DEV-NOLEARN] runtime lead: dev session (vrDev=" << p.dev_mask << ": " << ::vr::dev_session::describe(p.dev_mask)
                        << "); adjusts within this session but does not save the learned lead for later sessions";
      }
    }

    vripc_session_config_t make_config(const negotiated_t &neg, const platform::env_t &env, const app_ref_t &app) {
      const auto &p = neg.params;
      ::vr::runtime_lead::session_steamvr();  // §DUAL-CTRL-LAG-1214：SteamVR 場次的 CLIENT_TIMING 回到 §VR-PREDICT
      vripc_session_config_t c {};
      c.eye_width = static_cast<uint32_t>(p.eye_width);
      c.eye_height = static_cast<uint32_t>(p.eye_height);
      c.packed_width = static_cast<uint32_t>(neg.packed_width());  // §VR-FOVEA-TILES：分塊時是 2×每塊
      c.packed_height = static_cast<uint32_t>(neg.packed_height());
      c.dxgi_format = VRIPC_DXGI_FORMAT_B8G8R8A8_UNORM;
      c.refresh_mhz = static_cast<uint32_t>(p.hz) * 1000u;
      c.period_ns = p.period_ns > 0 ? static_cast<uint64_t>(p.period_ns) : 1000000000ull / static_cast<uint64_t>(std::max(1, p.hz));
      for (int e = 0; e < 2; ++e) {
        // vrFov 是 tan×10000（元素可為負值）；ABI 是 OpenXR 慣例：left／down 為負
        c.fov_tan[e][0] = -std::abs(p.fov[e * 4 + 0]) / 10000.0f;
        c.fov_tan[e][1] = std::abs(p.fov[e * 4 + 1]) / 10000.0f;
        c.fov_tan[e][2] = std::abs(p.fov[e * 4 + 2]) / 10000.0f;
        c.fov_tan[e][3] = -std::abs(p.fov[e * 4 + 3]) / 10000.0f;
        for (int i = 0; i < 3; ++i) {
          c.eye_to_head[e][i] = p.eye_to_head[e * 7 + i] / 100000.0f;  // mm×100 → m
        }
        for (int i = 3; i < 7; ++i) {
          c.eye_to_head[e][i] = p.eye_to_head[e * 7 + i] / 10000.0f;
        }
      }
      c.ipd_m = p.ipd / 100000.0f;
      // §VR-PLAYAREA（2026-10-30）：頭盔的真實遊玩區與坐姿零點；client 沒帶時 p 裡是預設值（10×10 m、(0, 1.2, 0)、yaw 0）
      c.play_area_m[0] = p.play_area_w_mm / 1000.0f;
      c.play_area_m[1] = p.play_area_d_mm / 1000.0f;
      for (int i = 0; i < 3; ++i) {
        c.seated_pos_m[i] = p.seated_pos_mm[i] / 1000.0f;
      }
      c.seated_yaw_rad = p.seated_yaw_mdeg / 1000.0f * 3.14159265f / 180.0f;
      BOOST_LOG(info) << "[VIPLE-VR-PLAYAREA] area=" << p.play_area_w_mm << 'x' << p.play_area_d_mm << "mm"
                      << (p.has_play_area ? "" : " (default)") << " seated=" << p.seated_pos_mm[0] << ',' << p.seated_pos_mm[1] << ','
                      << p.seated_pos_mm[2] << "mm yaw=" << p.seated_yaw_mdeg / 1000.0 << "deg" << (p.has_seated ? "" : " (default)");
      c.overscan_deg = p.overscan / 10.0f;
      c.controller_profile = 0;
      c.vr_caps = p.caps;
      c.universe_id = 0x5649504Cu;  // K24
      c.adapter_luid_low = env.adapter_luid_low;
      c.adapter_luid_high = env.adapter_luid_high;
      c.space_epoch = 0;  // client 的 0x5506 目前固定 spaceEpoch=0
      c.layout_epoch = 1;
      const uint32_t period_us = static_cast<uint32_t>(c.period_ns / 1000u);
      // §VR-PREDICT：設定檔 vr_vsync_to_photons_us > 0＝固定；否則用上一個 session 學到的值，沒有就用「一個
      // 顯示週期＋30 ms」，串流中再依 client 回報的姿態落後調整（stream.cpp 的 CLIENT_TIMING 處理）。
      // 2026-10-10：半速串流（vrDispHz 和 vrHz 不同）時把頭盔的顯示週期一起傳進去——起始值看的是顯示週期，
      // 不是加倍之後的 host 週期（原因與數字見 vr_predict.h）。沒帶 vrDispHz 時傳 0，行為和以前一樣。
      const uint32_t display_us = p.disp_hz > 0 && p.disp_hz != p.hz ? 1000000u / static_cast<uint32_t>(p.disp_hz) : 0u;
      // §VR-DEV-NOLEARN（2026-12-19）：client 帶 vrDev（開發用無人場次）時照常取既有的學到值、場次內照常調整，只是不寫回
      const bool v2p_persist = ::vr::dev_session::keeps_learning(p.dev_mask);
      const auto v2p = vr::predict::begin_session(period_us, config::vr.vsync_to_photons_us > 0 ? static_cast<uint32_t>(config::vr.vsync_to_photons_us) : 0u, display_us, v2p_persist);
      c.vsync_to_photons_us = v2p.us;
      {
        const auto hz_of = [](uint32_t us) {
          return us ? 1e6 / us : 0.0;
        };
        std::string src;
        switch (v2p.source) {
          case vr::predict::start_e::fixed:
            src = "fixed by config";
            break;
          case vr::predict::start_e::learned:
            src = "learned";
            break;
          case vr::predict::start_e::converted:
            // 2026-10-05：學到的值依更新率分開存；這個更新率沒學過時由最接近的更新率換算。
            // 2026-10-10：比的是頭盔的顯示更新率（全速串流時和以前印的是同一個數字）
            src = std::format("converted from the value learned at {:.1f} Hz", hz_of(v2p.from_display_us));
            if (v2p.from_period_us != 0 && v2p.from_display_us != 0 && v2p.from_period_us != v2p.from_display_us) {
              // 來源是半速那一筆（串流幀率和顯示更新率不同）：把串流的 Hz 也寫出來。不加括號（腳本解析到右括號為止）
              src += std::format(" display, {:.1f} Hz stream", hz_of(v2p.from_period_us));
            }
            break;
          case vr::predict::start_e::initial:
            src = display_us ? "default: display period + 30 ms" : "default: period + 30 ms";
            break;
          case vr::predict::start_e::same_display:
            // 2026-10-10：同一個顯示更新率、串流幀率不同（全速↔半速）學到的值直接沿用，不換算
            src = std::format("same display rate: value learned at {:.1f} Hz stream", hz_of(v2p.from_period_us));
            break;
        }
        // 右括號之前的格式不可以改（本機的腳本在解析）；新欄位一律加在後面
        BOOST_LOG(info) << "[VIPLE-VR-PREDICT] session start vsync_to_photons_us=" << v2p.us << " (" << src << ')'
                        << std::format(" stream={:.1f}Hz display={:.1f}Hz minSamples={}", hz_of(period_us), hz_of(display_us ? display_us : period_us), vr::predict::min_samples_for(period_us));
        if (!v2p_persist) {
          BOOST_LOG(info) << "[VIPLE-VR-DEV-NOLEARN] vsync_to_photons: dev session (vrDev=" << p.dev_mask << ": " << ::vr::dev_session::describe(p.dev_mask)
                          << "); adjusts within this session but does not save the learned value or the SteamVR mid-session verdict for later sessions";
        }
      }
      c.hmd_extrap_cap_us = 50000;
      c.ctrl_extrap_cap_us = 50000;
      c.stale_oor_ctrl_us = 300000;
      c.stale_zero_vel_us = std::max<uint32_t>(2 * period_us, 25000);
      c.stale_oor_hmd_us = 1000000;
      // §VR-CTRL-OFFSET／§VR-STALE-HOLD／§VR-STALE-BLEND（2026-10-31）：預設 blend＋ctrlOffset
      c.pose_flags = (config::vr.ctrl_pose_offset ? VRIPC_POSE_F_CTRL_OFFSET : 0u) |
                     (config::vr.stale_policy == config::vr_t::stale_e::hold ? VRIPC_POSE_F_STALE_HOLD : 0u) |
                     (config::vr.stale_policy == config::vr_t::stale_e::blend ? VRIPC_POSE_F_STALE_BLEND : 0u) |
                     // §VR-STALE-COAST：連 BLEND 一起設——driver 認得 COAST 就走新的軌跡，認不得（舊 driver）就照 blend
                     (config::vr.stale_policy == config::vr_t::stale_e::coast ? (VRIPC_POSE_F_STALE_BLEND | VRIPC_POSE_F_STALE_COAST) : 0u) |
                     (config::vr.angvel_local ? VRIPC_POSE_F_ANGVEL_LOCAL : 0u) |
                     // §VR-CTRL-PREDICT：auto＝控制器預測到顯示時刻（driver 的 ctrl_predictor_t）；ctrl_keep_ms_p1 只給不認得這個旗標的舊 driver 用
                     (config::vr.ctrl_extrap_ms == -2 ? VRIPC_POSE_F_CTRL_PREDICT : 0u) |
                     // §VR-HEAD-PREDICT（2026-12-27）：vr_head_smooth 開著時 SteamVR 場次的 HMD 也走 hmd_predictor_t
                     // （與 runtime 路徑同一個開關；改值下一場生效，行為與 ctrl_extrap_ms 的旗標一樣只看開場的設定）
                     (config::vr.head_smooth ? VRIPC_POSE_F_HEAD_PREDICT : 0u);
      // §VR-HEAD-PREDICT：加速度比例放在原本 reserved 的第 12 位元組（0＝driver 用預設 70；255＝0%）
      c.head_accel_gain_pct = config::vr.head_accel_gain == 0 ? 255u : (uint8_t) std::clamp(config::vr.head_accel_gain, 0, 100);
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] pose flags ctrlOffset=" << (config::vr.ctrl_pose_offset ? 1 : 0)
                      << " stalePolicy=" << (config::vr.stale_policy == config::vr_t::stale_e::blend ? "blend" : config::vr.stale_policy == config::vr_t::stale_e::hold ? "hold" : config::vr.stale_policy == config::vr_t::stale_e::coast ? "coast" : "legacy")
                      << " angvelLocal=" << (config::vr.angvel_local ? 1 : 0)
                      << " ctrlExtrapMs="
                      << (config::vr.ctrl_extrap_ms == -1 ? std::string {"unlimited"} :
                          config::vr.ctrl_extrap_ms < 0 ? std::string {"auto(predicted to the display time; a hand holding its trigger is not predicted)"} :
                                                          std::to_string(std::min(config::vr.ctrl_extrap_ms, 50)));
      // §VR-CTRL-EXTRAP：0＝不限制（舊行為；舊 driver 讀到的是原本的 reserved，不受影響），n＋1＝最多外插 n 毫秒
      c.ctrl_keep_ms_p1 = config::vr.ctrl_extrap_ms == -1 ? (uint8_t) 0 :
                          config::vr.ctrl_extrap_ms < 0 ? (uint8_t) (k_ctrl_extrap_auto_ms + 1) :
                                                          (uint8_t) (std::min(config::vr.ctrl_extrap_ms, 50) + 1);
      // §VR-RENDER-SCALE：算圖尺寸與串流尺寸分開（100＝相同）。§VR-RSCALE-AUTO：上限與夾住的規則集中在
      // vr::rscale::base_pct_for()，nvhttp 的注視點分塊用同一個值。
      c.render_scale_pct = (uint16_t) ::vr::rscale::base_pct_for((int) c.eye_width);
      // §VR-RSCALE-AUTO（2026-12-02）：每款遊戲記住的建議算圖比例。這裡只決定「這一場用多少」；之後量到撐不住
      // 會由 bridge 的時序樣本自動調整並記住，下一次啟動生效（同一場的遊戲自己重開也會即時收到新值）。
      {
        const std::string app_key = !app.steam_app_id.empty() ? app.steam_app_id : app.name;
        c.render_scale_pct = (uint16_t) ::vr::rscale::begin_session(app_key, c.render_scale_pct, (int) p.hz, config::vr.render_scale_auto);
      }
      // §VR-FOVEA：client 要求、而且是真的 driver 才開（協商回應裡的 fovea= 用同一個條件）
      // §VR-FOVEA-TILES：分塊時不做幾何變形（fovea_pct 維持 100），改帶每塊尺寸
      c.fovea_pct = (uint16_t) (neg.pcvr && p.fovea > 100 && p.fovea <= 250 && !neg.tiles() ? p.fovea : 100);
      if (neg.pcvr && neg.tiles()) {
        c.tile_w = (uint16_t) p.tile_w;
        c.tile_h = (uint16_t) p.tile_h;
        c.tile_render_w = (uint16_t) p.tile_render_w;
        c.tile_render_h = (uint16_t) p.tile_render_h;
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] foveation tiles: " << c.tile_w << 'x' << c.tile_h << " per tile, packed " << c.packed_width << 'x'
                        << c.packed_height << ", gaze tile = native crop of the " << c.tile_render_w << 'x' << c.tile_render_h << " render";
      }
      // §VR-FOVEA-INSET：協商時算好的分段曲線（0＝三次曲線）
      c.fovea_inset_u0 = (uint16_t) (c.fovea_pct > 100 && p.fovea_inset_u0 >= 1000 && p.fovea_inset_u0 <= 9000 ? p.fovea_inset_u0 : 0);
      if (c.fovea_pct > 100 && c.fovea_inset_u0 > 0) {
        const float a = 100.0f / c.fovea_pct, u0 = c.fovea_inset_u0 / 10000.0f;
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] foveated encoding (inset): centre density " << c.fovea_pct << "% over "
                        << (int) (u0 * 100.0f + 0.5f) << "% of the encoded image (" << (int) (a * u0 * 100.0f + 0.5f)
                        << "% of the view), edge " << (int) (100.0f * (1.0f - u0) / (1.0f - a * u0) + 0.5f) << "%";
      } else if (c.fovea_pct > 100) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] foveated encoding: centre density " << c.fovea_pct << "% of uniform (edge "
                        << (int) (100.0f / (3.0f - 200.0f / c.fovea_pct) + 0.5f) << "%)";
      }
      // §VR-GAZE-FOVEA：眼動追蹤驅動注視點渲染參數（B3 / C7）
      if (neg.gaze_fovea) {
        c.fovea_flags = VRIPC_FOVEA_F_GAZE;
        c.fovea_slew_dps = (uint32_t) (config::vr.fovea_gaze_slew_dps < 30 ? 30 : config::vr.fovea_gaze_slew_dps > 600 ? 600 : config::vr.fovea_gaze_slew_dps);
        c.fovea_max_mdeg = 20000;
        // §VR-FOVEA-TILES：注視點那塊完全清楚的範圍有二十幾度，視線偏 2° 內不必移（少一次移動＝少一次編碼成本）
        c.fovea_deadband_mdeg = neg.tiles() ? 2000 : 1500;
        BOOST_LOG(info) << "[VIPLE-VR-GAZE] session config: flags=0x" << std::hex << c.fovea_flags << std::dec
                        << " slew=" << c.fovea_slew_dps << "dps deadband=" << c.fovea_deadband_mdeg << "mdeg max=" << c.fovea_max_mdeg << "mdeg";
      }
      if (c.render_scale_pct != 100) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] render scale " << c.render_scale_pct << "% (recommended render target "
                        << c.eye_width * c.render_scale_pct / 100 << "x" << c.eye_height * c.render_scale_pct / 100 << " per eye, stream "
                        << c.eye_width << "x" << c.eye_height << ")";
      }
      return c;
    }
#endif

    // ── §VR-COMPAT（docs/specs/vr_compat_ladder.md）：我們的 runtime 那兩條路（Linux、Windows runtime 路徑）的一次嘗試 ──

    /**
     * §VR-RSCALE-RT：這一場要遊戲算多大（下發給 runtime 的每眼建議尺寸），並開始量這一場（vr_render_scale.h）。
     * 分塊時是協商好的算圖尺寸（注視點那塊才有原生像素可裁）；不分塊時是串流尺寸 × 算圖比例，擷取端的編碼器會縮放到串流尺寸。
     * 遊戲只在開 session 時問一次，所以這一場的尺寸不會再變；量到撐不住是下一場才改。
     * one_gpu_retry＝一卡一眼退成一張顯示卡重開：尺寸照協商，但負載不代表一卡一眼，不量。
     */
    ::vr::rscale::eye_size_t begin_runtime_render(const job_t &job, bool one_gpu_retry) {
      const auto &p = job.neg.params;
      const bool tiles = job.neg.tiles() && p.tile_render_w > 0 && p.tile_render_h > 0;
      const int pct = job.neg.render_pct > 0 ? job.neg.render_pct : 100;
      const int base = std::max(pct, job.neg.render_base_pct);
      ::vr::rscale::eye_size_t size = tiles ? ::vr::rscale::eye_size_t {p.tile_render_w, p.tile_render_h} :
                                              ::vr::rscale::eye_size(p.eye_width, p.eye_height, pct, config::vr.render_target_max);
      BOOST_LOG(info) << "[VIPLE-VR-RSCALE] render " << size.w << 'x' << size.h << " per eye (" << pct << "%), stream " << p.eye_width << 'x' << p.eye_height
                      << (tiles ? ", foveation tiles " + std::to_string(p.tile_w) + "x" + std::to_string(p.tile_h) : std::string(", whole pictures"))
                      << " - fixed for this session; a change takes effect the next time the game starts";
      const std::string app_key = !job.app.steam_app_id.empty() ? job.app.steam_app_id : job.app.name;
      ::vr::rscale::begin_runtime_session(app_key, job.neg.dual_eye && !job.neg.encode_offload ? ::vr::rscale::path_e::runtime_two_gpus : ::vr::rscale::path_e::runtime_one_gpu,
                                          base, pct, p.hz, config::vr.render_scale_auto, !one_gpu_retry, job.neg.render_tiles_goal);
      return size;
    }

    /// Steam 說這次啟動失敗了：告訴 client 哪一種
    uint16_t steam_launch_fail_code(const std::string &steam_err) {
      return host_action::is_library_locked_failure(steam_err) ? VIPLE_VR_STATE_CODE_STEAM_LIBRARY_LOCKED : VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED;
    }

    /// 一次嘗試的結果。外層（run_with_ladder）照它決定：正常結束、同一次啟動裡改單卡重開、或回報 STATE ERROR
    struct attempt_result_t {
      bool failed = false;  ///< false＝遊戲結束、被停止（不回報錯誤）
      uint16_t code = 0;
      std::string why;
      bool compat = false;  ///< 能歸咎於這一步（已經記進相容性紀錄；下一場或下一次嘗試換下一步）
      bool dual_only = false;  ///< 只是一卡一眼的錯：同一次啟動可以拿掉 layer、單卡重開
      bool shim = false;  ///< 轉換層不支援這款遊戲（單卡也不會好）
      uint8_t notice = VIPLE_VR_DUAL_NOTICE_RELAUNCH_ONE_GPU;  ///< §DUAL-RULES：改一張卡重開時，頭盔顯示哪一句（NOTICE 6）
    };

    struct attempt_opts_t {
      bool no_layer = false;  ///< 協商是一卡一眼（串流形狀不變），但這一次不放 layer：runtime 自己擷取並排、display 切成兩眼
      int index = 0;  ///< 第幾次嘗試（log 用）
    };

    /// §VR-COMPAT-LOGDROP：一次 PCVR 遊戲 /launch（含同一次啟動裡的退階重開）的結果追蹤，結束時只寫一行 outcome
    struct outcome_tracker_t {
      ::vr::compat::outcome_t data;
      bool active = false;
      bool emitted = false;
      bool fell_back = false;
      bool healthy = false;
      bool failed = false;

      void init(const job_t &job) {
        const uint32_t appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
        if (appid == 0 || !job.neg.pcvr || job.neg.bench) {
          return;
        }
#ifdef _WIN32
        if (::vr::shortcuts::direct_for(config::vr.shortcuts, job.app.steam_app_id)) {
          return;
        }
        data.os = ::vr::compat::os_e::win;
        data.first = job.neg.win_runtime ? (job.neg.dual_eye && !job.neg.encode_offload ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime) :
                                           ::vr::compat::step_e::steamvr;
        if (data.first == ::vr::compat::step_e::steamvr) {
          data.shim = ::vr::compat::shim_e::native;
        } else {
          const auto rg = platf::win_vr::resolve_game(appid, {}, true);  // 協商已經決定走這條路，遊戲一定解析得出來
          const auto *g = rg.game();
          data.shim = (g && g->openxr_native) ? ::vr::compat::shim_e::none : ::vr::compat::shim_e::opencomposite;
        }
#elif defined(__linux__)
        data.os = ::vr::compat::os_e::linux_os;
        data.first = job.neg.dual_eye && !job.neg.encode_offload ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime;
        data.shim = ::vr::compat::shim_e::xrizer;
#else
        return;
#endif
        active = true;
        data.appid = appid;
        data.build = ::vr::compat::cached_buildid(appid);
        data.final = data.first;
#if defined(__linux__) || defined(_WIN32)
        const auto probe = platf::linux_vr::probe_dual_gpu();
        data.gpus = probe.gpus.size() >= 2 ? 2 : 1;
        if (probe.nvml && probe.gpus.size() >= 2) {
          data.pair = probe.ok ? ::vr::compat::pair_e::dual : ::vr::compat::pair_e::single;
        } else {
          data.pair = ::vr::compat::pair_e::none;
        }
#endif
      }

      void add_check(std::string_view check) {
        if (active) {
          ::vr::compat::add_outcome_check(data, check);
        }
      }

      void emit() {
        if (!active || emitted) {
          return;
        }
        emitted = true;
        if (healthy) {
          data.result = fell_back ? ::vr::compat::result_e::fallback : ::vr::compat::result_e::ok;
        } else if (failed || cur() == state_e::error) {
          data.result = ::vr::compat::result_e::failed;
        } else {
          data.result = ::vr::compat::result_e::aborted;
        }
        if (data.final != ::vr::compat::step_e::dual) {
          data.split_permille.reset();
        }
        // §VR-DUAL-CONSIST：一卡一眼場次的兩眼一致性（先只記錄、不退回單卡）：寫進 outcome 與匿名 log 的 vrCompat 摘要
        const ::vr::compat::consist_state_t cs = ::vr::compat::dual_consist_state();
        if (data.final == ::vr::compat::step_e::dual && (cs.available || cs.verified_wrong)) {
          data.consist = ::vr::compat::consist_outcome_name(cs.any_warning, cs.any_bad, cs.cleared, cs.verified_wrong);
          if ((cs.any_warning && !cs.cleared) || cs.verified_wrong) {
            ::vr::compat::add_outcome_check(data, "dual_inconsistent");
          }
        }
        BOOST_LOG(info) << ::vr::compat::format_outcome(data);
      }

      ~outcome_tracker_t() {
        emit();
      }
    };

    /// §DUAL-RULES：下一次啟動會不會換一條路走。失敗紀錄不一定擋下一場（「啟用」每場重試；故障注入不記），不會換的時候不可以
    /// 告訴頭盔「下次會改用較相容的方式」
    bool next_launch_changes_path(const job_t &job) {
      const uint32_t appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
      const bool client_on = job.neg.params.dual_gpu == dual_gpu_req_e::on;
      return ::vr::compat::step_blocked(::vr::compat::lookup(appid).ctx(client_on),
                                        job.neg.dual_eye && !job.neg.encode_offload ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime, nullptr);
    }

    /// 這一場：先照協商試一次；一卡一眼的錯而且還沒被要求停 → 同一次啟動裡拿掉 layer 再試一次（頭盔繼續等，STATE 維持
    /// ORCHESTRATING；舊 client 看到的只是進度又走一遍）。最後還是失敗才送 STATE ERROR：能歸咎於這一步、而且下一場有別的路
    /// （Windows：SteamVR，而且紀錄真的會讓下一場換路）時用 COMPAT_NEXT_MODE；轉換層不支援、沒有別的路（Linux）時用 COMPAT_UNSUPPORTED
    template<class Attempt>
    void run_with_ladder(const job_t &job, bool linux_host, outcome_tracker_t &outcome, Attempt &&attempt) {
      struct relaunch_guard_t {
        ~relaunch_guard_t() {
          g_relaunching.store(false, std::memory_order_release);
        }
      } relaunch_guard;
      attempt_opts_t opts;
      attempt_result_t r = attempt(job, opts, outcome);
      if (r.failed && r.compat && r.dual_only && job.neg.dual_eye && !job.neg.encode_offload && !stop_requested()) {
        BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] fallback in the same launch: dual -> runtime (one GPU, no layer) after: " << r.why;
        g_relaunching.store(true, std::memory_order_release);
        outcome.fell_back = true;
        push_dual_notice(r.notice);
        opts.no_layer = true;
        opts.index = 1;
        // 第一次的遊戲剛被結束：Steam 還認為它在關（§STEAM-RELAUNCH）時送的啟動會被放棄，Linux 還留著行程時第二次會當成
        // 「開場前就開著」。等它真的走了（最多 30 秒、可被停止），再多等 3 秒讓 Steam 收完這一次
        const auto settle_t0 = steady::now();
        const uint32_t appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
        const bool gone = wait_for(30s, [&]() {
#if defined(_WIN32)
          return !::proc::steam_game_closing(job.app.steam_app_id);
#elif defined(__linux__)
          return appid == 0 || platf::linux_vr::find_game_processes(appid).empty();
#else
          return true;
#endif
        });
        wait_for(3s, []() {
          return false;
        });
        (void) appid;
        step("compat-relaunch-settle", gone, gone ? ""s : "the previous run was still closing after 30 s"s, settle_t0);
        if (stop_requested()) {
          return;
        }
        r = attempt(job, opts, outcome);
      }
      if (!r.failed) {
        return;
      }
      outcome.failed = true;
      uint16_t code = r.code;
      if (r.compat) {
        if (r.shim && linux_host) {
          code = VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED;
        } else if (!linux_host && next_launch_changes_path(job)) {
          code = VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE;  // Windows：下一場這款遊戲走 SteamVR
        }
      }
      fail(code, r.why);
    }

#if defined(_WIN32) || defined(__linux__)
    /// §VR-DUAL-AUTO：現在環境的指紋（編排執行緒組，探測結果有快取）。兩張卡查不到時名稱是空的
    ::vr::dualgpu::fingerprint_t dual_auto_fingerprint(const std::string &buildid, const launch_params_t &p) {
      ::vr::dualgpu::fingerprint_t fp;
      fp.buildid = buildid;
      fp.panel_hz = p.hz;
      fp.eye_w = p.eye_width;
      fp.eye_h = p.eye_height;
      const auto probe = platf::linux_vr::probe_dual_gpu();
      if (probe.gpus.size() > 0) {
        fp.gpu0 = probe.gpus[0].name;
        if (fp.driver.empty()) {
          fp.driver = probe.gpus[0].driver_version;
        }
      }
      if (probe.gpus.size() > 1) {
        fp.gpu1 = probe.gpus[1].name;
        if (fp.driver.empty()) {
          fp.driver = probe.gpus[1].driver_version;
        }
      }
      return fp;
    }

    /// §VR-DUAL-AUTO：場次收場——量到了就併進相容性紀錄（沿用它的原子寫入；編排執行緒上呼叫，
    /// 不在擷取或編碼執行緒上），印一行 [VIPLE-VR-DUAL-AUTO] 說量到什麼、有沒有存。
    /// buildid 空時不存：指紋缺了 build 就對不上任何一場，留著也用不到
    void dual_auto_finish_collect(uint32_t appid, const std::string &buildid, const ::vr::dualgpu::collector_t &collector) {
      const int64_t now_unix =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      const auto rec = collector.finish(now_unix);
      bool saved = false;
      std::string why = rec ? std::string() : collector.why_not();
      if (rec) {
        if (appid == 0 || buildid.empty()) {
          why = "no appid/buildid to key the record";
        } else {
          std::string err;
          saved = ::vr::compat::update_record(::vr::compat::store_path(), appid,
                                              [&](::vr::compat::game_record_t &r) {
                                                ::vr::compat::adopt_build(r, buildid);
                                                r.dual_records.fold(*rec);
                                              },
                                              &err);
          if (!saved) {
            why = "save failed: " + err;
          }
        }
      }
      BOOST_LOG(info) << ::vr::dualgpu::format_auto_session_line(appid, collector.way(), rec ? &*rec : nullptr, saved, why);
    }

    /// §VR-DUAL-AUTO：讀延遲窗口最近一個完整窗口的 p95（毫秒；-1＝未知）。
    /// 窗口在編碼執行緒累計（定義見 vr_dualgpu_latency.h）；這裡只讀、不餵。
    /// generation 對不上（編碼執行緒重建過）就重新對齊、這一筆回未知——上一場的數字
    /// 不會進這一場的紀錄。過期（超過 15 秒沒有新窗口）由 tracker 回未知。
    struct dual_lat_reader_t {
      bool have_gen = false;
      uint64_t gen = 0;

      void reset() {
        have_gen = false;
        gen = 0;
      }

      double read() {
        const uint64_t cur = ::vr::dualgpu_latency::session_generation();
        if (!have_gen || cur != gen) {
          gen = cur;
          have_gen = true;
          return -1.0;
        }
        const int64_t now_ns = ::vr::clk::ticks_to_ns(platf::vr_clock_ticks(), platf::vr_clock_frequency());
        return ::vr::dualgpu_latency::latest_p95_ms(now_ns, gen).value_or(-1.0);
      }
    };

    /// §VR-COMPAT：一次嘗試裡相容性階梯的帳——這一次算哪一步、紀錄、接上之後的健康檢查、轉換層的 log、開場前的介面掃描
    struct compat_track_t {
      uint32_t appid = 0;
      std::string name;
      std::string buildid;
      bool linux_host = false;
      ::vr::compat::step_e step = ::vr::compat::step_e::runtime;
      bool dual_layer = false;  ///< 這一次放了 layer（期待它分眼）
      bool split_failed = false;  ///< layer 沒分眼（已經記過；之後照單卡算）
      bool dual_degraded = false;  ///< layer 回報 DualDegraded（不得再記 dual 可用；若退階後健康則記 runtime）
      bool healthy = false;  ///< 已經記過可用
      bool active_failed = false;  ///< 接上之後的判斷已經失敗過（只處理一次）
      bool floor_noted = false;  ///< 最底那一步的「沒有幀／全黑」已經記過 log
      ::vr::compat::watch_track_t watch_track;  ///< 現在有沒有人在串流（沒有就不判停幀）
      int64_t watched_ms = -1;  ///< 已經連續有場次多久（-1＝現在沒有）
      bool unwatched_logged = false;
      ::vr::compat::submit_track_t submit_track;  ///< 遊戲有沒有在交幀（runtime 戳記的 tick 有沒有前進）
      bool stall_noted = false;  ///< 最底那一步的停幀（frames_stalled）已經記過；幀回來就清掉
      bool stall_pause_logged = false;  ///< 這一段停幀已經印過「還在等」；幀回來就清掉
      uint64_t split_seen = 0;  ///< 收過幾則 layer 的分眼統計（SplitStats）
      ::vr::compat::split_judge_t split_judge;
      bool split_suspect_logged = false;
      bool split_not_splitting_logged = false;
      ::vr::compat::overheat_judge_t overheat_judge;
      bool thermal_limits_logged = false;
      ::vr::compat::black_judge_t black_judge;
      int64_t black_fps_prev_ms = -1;
      uint64_t black_fps_prev_frames = 0;
      /// §VR-DUAL-AUTO：這一次嘗試的量測收集器（tick() 每 10 秒餵一次，finish_dual_collect() 收場）
      ::vr::dualgpu::collector_t dual_collect;
      bool dual_collect_on = false;
      uint64_t dual_collect_eye_px = 0;  ///< 這一次嘗試每眼實際算圖像素（begin_runtime_render 的尺寸）
      int dual_collect_panel_hz = 0;
      int64_t dual_collect_last_ms = -1;  ///< 上一次餵樣本的 now_ms（active_t0 起算）與當時的累計推幀數
      uint64_t dual_collect_last_frames = 0;
      dual_lat_reader_t dual_collect_lat;  ///< §VR-DUAL-AUTO：延遲窗口讀者（每 10 秒讀一次 p95）
      ::vr::compat::shim_watch_t shim;
      steady::time_point active_t0 {};
      outcome_tracker_t *outcome = nullptr;  ///< §VR-COMPAT-LOGDROP：所屬啟動的結果追蹤

      void begin(const job_t &job, uint32_t id, bool on_linux, bool dual_with_layer, const std::string &build, outcome_tracker_t *out = nullptr) {
        appid = id;
        name = job.app.name;
        buildid = build;
        linux_host = on_linux;
        dual_layer = dual_with_layer;
        split_failed = false;
        dual_degraded = false;
        healthy = false;
        active_failed = false;
        floor_noted = false;
        watch_track = {};
        watched_ms = -1;
        unwatched_logged = false;
        submit_track = {};
        stall_noted = false;
        stall_pause_logged = false;
        split_seen = 0;
        split_judge = {};
        split_suspect_logged = false;
        split_not_splitting_logged = false;
        overheat_judge = {};
        thermal_limits_logged = false;
        black_judge = {};
        black_fps_prev_ms = -1;
        black_fps_prev_frames = 0;
        dual_collect_on = false;
        dual_collect_last_ms = -1;
        dual_collect_last_frames = 0;
        step = dual_with_layer ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime;
        outcome = out;
        if (outcome) {
          if (!buildid.empty()) {
            outcome->data.build = buildid;
          }
          outcome->data.final = step;
          if (!outcome->fell_back && outcome->data.checks.empty()) {
            outcome->data.first = step;
          }
        }
        platf::linux_vr::reset_capture_frames();
        platf::linux_vr::reset_capture_any();
        ::vr::compat::reset_luma();
        ::vr::compat::reset_dual_consist();
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] attempt appid=" << appid << " step=" << ::vr::compat::step_name(step) << " build=" << (buildid.empty() ? "?" : buildid);
      }

      /// 這一步的錯記進紀錄（一卡一眼的 layer 沒分眼／降級之後算單卡）
      void record(const std::string &check, const std::string &reason, std::optional<::vr::compat::step_e> which = std::nullopt) {
        if (outcome) {
          outcome->add_check(check);
        }
        if (!config::vr.dual_gpu_dev_fault.empty() || ::vr::compat::failure_injected(reason)) {
          // §DUAL-RULES：開發用的故障注入不可以留下影響之後場次的紀錄。看設定字串有沒有值，不看解析出來的種類：
          // layer 端另有這裡不認得的種類。dual-test.conf 的 fail_open 不在設定裡，靠原因裡的那一句認
          BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] failure not recorded appid=" << appid << " check=" << check
                             << ": development fault injection is configured ("
                             << (config::vr.dual_gpu_dev_fault.empty() ? std::string("dual-test.conf") : config::vr.dual_gpu_dev_fault) << ") reason=" << reason;
          return;
        }
        if (::vr::compat::failure_dual_av1_only(reason)) {
          // §REVIEW-1223：只有雙卡 AV1 開不起來。下一場會改用 HEVC 雙卡；那個也不行時，由那一次的失敗來記
          BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] failure not recorded appid=" << appid << " check=" << check << ": only dual-GPU AV1 failed, HEVC on two GPUs is still allowed. reason=" << reason;
          return;
        }
        ::vr::compat::record_failure(appid, name, which ? *which : effective(), buildid, check, reason);
      }

      bool running_dual_layer() const {
        return dual_layer && !split_failed && !dual_degraded;
      }

      /// §VR-COMPAT：layer 中途回報 DualDegraded（之後兩條串流皆來自 GPU A）。
      /// 記下 failed.dual（check=dual_degraded），絕不再為這次啟動記 works step=dual；若繼續健康執行則記 works step=runtime。
      /// degrade_reason＝layer 回報的 viple_vr_ipc::DegradeReason：第二張卡自己出錯（7／8／9）記成 second_gpu，跟「分不了眼」分開
      void note_dual_degraded(const std::string &reason, uint32_t degrade_reason = 0) {
        record(std::string(::vr::compat::degrade_check(degrade_reason)), reason, ::vr::compat::step_e::dual);
        if (!dual_degraded) {
          dual_degraded = true;
          healthy = false;
          if (outcome) {
            outcome->healthy = false;
            outcome->fell_back = true;
            outcome->data.final = effective();
            outcome->data.split_permille.reset();
          }
        }
      }

      ::vr::compat::step_e effective() const {
        return (split_failed || dual_degraded) ? ::vr::compat::step_e::runtime : step;
      }

      bool floor() const {
        return ::vr::compat::is_floor(effective(), linux_host);
      }

      /// 掃描結果 unsupported 時依既有規則決定要不要擋（最底一步只記 log、照樣開）。
      /// 這個結果是這一場背景掃描剛寫回的不會走到這裡（下一場才照既有規則）。
      bool scan_blocks_from_verdict(const ::vr::compat::iface_verdict_t &v, std::string *why) {
        if (v.verdict != "unsupported") {
          return false;
        }
        const std::string reason = "the game uses OpenVR interfaces the shipped translation layer lacks: " + v.detail;
        if (floor()) {
          BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << reason << " - no other way to run it here, launching anyway";
          return false;
        }
        record("shim_scan", reason, ::vr::compat::step_e::runtime);  // 轉換層兩條 runtime 路都用：記在 runtime（dual 跟著被擋）
        if (why) {
          *why = reason;
        }
        return true;
      }

      /// 開場前的介面掃描（同一個 build、同一個 server 版號掃過就沿用）。轉換層缺遊戲要的核心介面而且這一步不是最底 → true
      /// （*why 放原因，已經記進紀錄）；最底的那一步只記 log、照樣開。
      /// §VR-SCAN-BACKGROUND：以前掃過、結果不是 unsupported，只是換了 build 或 server 版號時，先照樣開遊戲，
      /// 掃描放背景執行緒（低優先權）；掃出 unsupported 只寫回紀錄，不砍這一場，下一場照既有規則擋。
      bool scan_blocks(const std::filesystem::path &install_dir, const std::filesystem::path &shim_binary, std::string *why) {
        if (appid == 0 || install_dir.empty() || shim_binary.empty()) {
          return false;
        }
        const int64_t scan_started_ms = now_ms();
        const ::vr::compat::lookup_t l = ::vr::compat::lookup(appid);
        const std::string ver = ::vr::compat::server_version();
        const auto plan = ::vr::scan_plan::choose({l.has_record, l.record.scan.verdict, l.record.scan.buildid, l.record.scan.server_version}, buildid, ver);
        if (plan != ::vr::scan_plan::action_e::before && session_bg_scan_started(appid, buildid, ver)) {
          // 同一場（同一次啟動的多次嘗試）已經排過背景掃描：不重複排，也不拿它剛寫回的結果擋這一場。
          return false;
        }
        if (plan == ::vr::scan_plan::action_e::reuse) {
          note_scan_timing_start(scan_started_ms, scan_timing::when_e::before);
          ::vr::compat::iface_verdict_t v;
          v.verdict = l.record.scan.verdict;
          v.detail = l.record.scan.detail;
          note_scan_timing_end(true);
          return scan_blocks_from_verdict(v, why);
        }
        if (plan == ::vr::scan_plan::action_e::background) {
          note_scan_timing_start(scan_started_ms, scan_timing::when_e::background);
          if (!start_background_scan(appid, buildid, install_dir, shim_binary)) {
            BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] interface scan appid=" << appid << ": could not start the background scan thread - skipping it";
            note_scan_timing_end(false);
          }
          return false;
        }
        note_scan_timing_start(scan_started_ms, scan_timing::when_e::before);
        const auto t0 = steady::now();
        std::string files;
        ::vr::compat::scan_stats_t stats;
        const ::vr::compat::iface_verdict_t v = ::vr::compat::scan_game(install_dir, shim_binary, &files, &stats);
        BOOST_LOG(info) << "[VIPLE-VR-COMPAT] interface scan appid=" << appid << " verdict=" << v.verdict << (v.detail.empty() ? "" : " (" + v.detail + ")")
                        << " files=[" << files << "] bytes=" << stats.bytes << (stats.per_file.empty() ? "" : " read=[" + stats.per_file + "]")
                        << " ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
        ::vr::compat::record_scan(appid, buildid, v);
        note_scan_timing_end(false);
        return scan_blocks_from_verdict(v, why);
      }

      /// 進 ACTIVE（runtime 接上）時呼叫
      void active() {
        active_t0 = steady::now();
      }

      /// §VR-DUAL-AUTO：ACTIVE 開始時起收集器（時間零點跟 active_t0 同一個，tick() 的 now_ms 直接用）
      void begin_dual_collect(::vr::dualgpu::way_e way, const ::vr::dualgpu::fingerprint_t &fp, bool from_on, uint64_t eye_px) {
        dual_collect.begin(way, fp, from_on, 0.0);
        dual_collect_on = true;
        dual_collect_eye_px = eye_px;
        dual_collect_panel_hz = fp.panel_hz;
        dual_collect_last_ms = -1;
        dual_collect_last_frames = 0;
        dual_collect_lat.reset();
      }

      /// §VR-DUAL-AUTO：收場（attempt 的 scope guard 呼叫；只在編排執行緒上）
      void finish_dual_collect() {
        if (!dual_collect_on) {
          return;
        }
        dual_collect_on = false;
        dual_auto_finish_collect(appid, buildid, dual_collect);
      }

      /// ACTIVE 期間每秒一次。回 failed＝這一次要收場（已經記進紀錄）
      ::vr::compat::verdict_t tick(bool game_alive, const std::optional<platf::linux_vr::gpu_thermal_reading_t> &eye1_thermal = std::nullopt) {
        using namespace ::vr::compat;
        verdict_t out;
        if (!healthy && !active_failed) {
          shim_verdict_t sv;
          if (shim.poll(&sv)) {
            record("shim", sv.reason, step_e::runtime);
            active_failed = true;
            out.kind = verdict_e::failed;
            out.check = "shim";
            out.reason = sv.reason;
            // 轉換層已放棄或缺少核心介面：即使在最底一步也結束場次並通知 client，不再留在 ACTIVE 卡住且阻斷後續判斷
            out.end_session = true;
            return out;
          }
        }
        if (active_failed) {
          return out;
        }
        const limits_t lim {};
        // 只看 VR 場次：平面場次不收 VR 擷取的幀，算進去會把它當成擷取壞掉。
        // 不用 rtsp_stream::session_count()：它會順便 join 結束的場次，可能反過來等這條執行緒
        watched_ms = watch_step(watch_track, std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - active_t0).count(), ::vr::active() != nullptr);
        // §DUAL-RULES：分工比例低（兩張卡重複畫）與第二張卡過熱都只寫 log，不改回一張卡：畫面是對的，要不要繼續用由使用者決定
        //（分工比例在頭盔的狀態面板看得到），散熱由主機自己處理
        if (running_dual_layer()) {
          platf::linux_vr::layer_split_t ls;
          if (const uint64_t n = platf::linux_vr::ipc_layer_split(&ls); n > split_seen) {
            split_seen = n;
            split_sample_t s;
            s.since_active_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - active_t0).count();
            s.split_permille = ls.split_permille;
            s.one_gpu_permille = ls.one_gpu_permille;
            s.draws_per_frame = ls.draws_per_frame;
            const split_verdict_e sv = judge_split(split_judge, s, lim);
            if (sv == split_verdict_e::suspect && !split_suspect_logged) {
              split_suspect_logged = true;
              BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] dual may not be splitting: split=" << ls.split_permille / 10.0 << "% one-GPU=" << ls.one_gpu_permille / 10.0
                                 << "% (" << ls.detail << ") - watching";
            }
            if (sv == split_verdict_e::not_splitting && !split_not_splitting_logged) {
              split_not_splitting_logged = true;
              BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] dual not splitting appid=" << appid << ": " << ls.split_permille / 10 << "% of draws for one eye, "
                                 << ls.one_gpu_permille / 10 << "% on one GPU (" << ls.detail << ") - both GPUs draw most of the picture; keeping two GPUs";
            }
          }
          if (game_alive && eye1_thermal) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - active_t0).count();
            if (!thermal_limits_logged && (eye1_thermal->matched_by_uuid || now_ms >= 5000)) {
              thermal_limits_logged = true;
              BOOST_LOG(info) << "[VIPLE-VR-COMPAT] second GPU thermal limits: " << format_thermal_limits(eye1_thermal->limits);
            }
            gpu_thermal_sample_t ts;
            ts.now_ms = now_ms;
            ts.temp_c = eye1_thermal->temp_c;
            ts.throttle_reasons = eye1_thermal->throttle_reasons;
            const overheat_obs_t ho = judge_overheat(overheat_judge, ts, eye1_thermal->limits, lim);
            if (ho.started) {
              BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] second GPU hot appid=" << appid << ": " << ho.detail << " - keeping two GPUs (measurement only)";
            }
            if (ho.recovered) {
              BOOST_LOG(info) << "[VIPLE-VR-COMPAT] second GPU cooled down appid=" << appid;
            }
          }
        }
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - active_t0).count();
        const auto pushed_now = platf::linux_vr::capture_pushed_stats();
        double recent_fps = -1.0;
        if (black_fps_prev_ms >= 0 && now_ms > black_fps_prev_ms && pushed_now.frames >= black_fps_prev_frames) {
          recent_fps = static_cast<double>(pushed_now.frames - black_fps_prev_frames) * 1000.0 /
                       static_cast<double>(now_ms - black_fps_prev_ms);
        }
        black_fps_prev_ms = now_ms;
        black_fps_prev_frames = pushed_now.frames;

        // §VR-DUAL-AUTO：每 10 秒餵給收集器。張數點＝編完的新畫面累計差（各條路同一個點）。
        //沒有人在串流（watched_ms<0）或遊戲不在時 worn=false，
        // 這一段不算穩定——頭盔拿下時串流場次通常也跟著停。延遲讀最近一個完整 10 秒窗口的 p95
        //（姿態發布→編碼完成，編碼執行緒累計，定義見 vr_dualgpu_latency.h）；過期或換場次是未知。
        if (dual_collect_on) {
          if (dual_collect.way() == ::vr::dualgpu::way_e::split && !running_dual_layer()) {
            dual_collect.discard("the layer stopped splitting the eyes");
          } else if (dual_collect_last_ms < 0 || now_ms - dual_collect_last_ms >= 10000) {
            const bool have_base = dual_collect_last_ms >= 0 && now_ms > dual_collect_last_ms;
            const uint64_t encoded_now = ::vr::dualgpu_latency::encoded_total().load(std::memory_order_relaxed);
            const uint64_t delta = have_base ? encoded_now - dual_collect_last_frames : 0;
            ::vr::dualgpu::sample_t s;
            s.now_sec = now_ms / 1000.0;
            s.fps = have_base && delta > 0 ? static_cast<double>(delta) * 1000.0 / static_cast<double>(now_ms - dual_collect_last_ms) : -1.0;
            s.eye_pixels = dual_collect_eye_px;
            s.panel_hz = dual_collect_panel_hz;
            s.latency_p95_ms = dual_collect_lat.read();
            s.has_new_frames = delta > 0;
            s.worn = watched_ms >= 0 && game_alive;
            dual_collect.feed(s);
            dual_collect_last_ms = now_ms;
            dual_collect_last_frames = encoded_now;
          }
        }

        if (watched_ms < 0) {
          if (!unwatched_logged && game_alive) {
            unwatched_logged = true;
            BOOST_LOG(info) << "[VIPLE-VR-COMPAT] no stream session appid=" << appid << " - frame checks paused until a client is back";
          }
          return out;
        }
        if (unwatched_logged) {
          unwatched_logged = false;
          BOOST_LOG(info) << "[VIPLE-VR-COMPAT] stream session is back appid=" << appid << " - frame checks resumed";
        }

        active_obs_t o;
        o.since_hello_ms = watched_age(now_ms, watched_ms);
        o.game_alive = game_alive;
        o.streamed_ms = platf::linux_vr::capture_any_streamed_ms();
        o.any_frame_age_ms = watched_age(platf::linux_vr::capture_any_frame_age_ms(), watched_ms);
        o.dual_layer = running_dual_layer();
        o.dual_degraded = dual_degraded;
        if (o.dual_layer) {
          o.eye0_frame_age_ms = watched_age(platf::linux_vr::capture_frame_age_ms(0), watched_ms);
          o.eye1_frame_age_ms = watched_age(platf::linux_vr::capture_frame_age_ms(1), watched_ms);
        }
        o.eye1_streamed_ms = platf::linux_vr::capture_streamed_ms(1);
        o.floor = floor();
        // §VR-COMPAT（2026-12-16）：遊戲有沒有在交幀。讀不到戳記（回 0）或這一次還沒看過它前進＝不知道（-1），
        // 停幀就照「遊戲自己沒交幀」的門檻（120 秒）
        {
          const submit_obs_t so = submit_step(submit_track, now_ms, platf::linux_vr::latest_stamp_tick(), lim);
          o.submit_age_ms = so.age_ms;
          o.submit_run_ms = so.run_ms;
        }

        // 停幀：healthy 之前之後都判。failed＝收掉這一次；note＝最底一階、遊戲還活著，只記一筆不收場
        {
          const verdict_t sv = judge_frames_stalled(o, lim);
          if (sv.kind == verdict_e::failed) {
            active_failed = true;
            record(sv.check, sv.reason, sv.dual_only ? std::optional<step_e>(step_e::dual) : std::nullopt);
            return sv;
          }
          const stall_view_t st = frames_stall_view(o, lim);
          const bool paused = frames_paused(o, lim);  // 遊戲結束後幀齡只會變大：不會誤印「幀回來了」
          if (sv.kind == verdict_e::note && !stall_noted) {
            stall_noted = true;
            record(sv.check, sv.reason);
            BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << sv.reason << " (step " << step_name(effective())
                               << " is the last one here and the game is still running - not ending the session)";
          } else if (paused && game_alive && sv.kind == verdict_e::pending && !stall_pause_logged) {
            stall_pause_logged = true;
            BOOST_LOG(info) << "[VIPLE-VR-COMPAT] frames paused appid=" << appid << " step=" << step_name(effective()) << " for " << st.paused_ms / 1000
                            << " s (game submitting=" << (o.submit_age_ms < 0 ? "unknown" : st.submitting ? "yes" : "no") << ") - waiting up to "
                            << st.limit_ms / 1000 << " s";
          } else if (!paused && (stall_noted || stall_pause_logged)) {
            BOOST_LOG(info) << "[VIPLE-VR-COMPAT] frames resumed appid=" << appid << " step=" << step_name(effective());
            if (stall_noted && healthy) {
              // 最底一階停滿門檻時記過一筆失敗；幀回來了（只是載入很久），把「可用」記回去
              record_ok(appid, name, effective(), buildid);
            }
            stall_noted = false;
            stall_pause_logged = false;
          }
        }
        if (healthy) {
          return out;
        }
        const luma_state_t ls = luma_state();
        o.luma_available = ls.available;
        o.luma_bright_seen = ls.bright_seen;
        o.luma_dark_ms = judge_black_step(black_judge, {now_ms, ls.available, ls.bright_seen, recent_fps}, lim);
        const verdict_t v = evaluate_active(o, lim);
        switch (v.kind) {
          case verdict_e::healthy:
            healthy = true;
            if (outcome) {
              outcome->healthy = true;
              outcome->data.final = effective();
            }
            record_ok(appid, name, effective(), buildid);
            break;
          case verdict_e::note:
            if (v.check == "dual_not_split") {
              split_failed = true;
              if (outcome) {
                outcome->fell_back = true;
                outcome->data.final = effective();
                outcome->data.split_permille.reset();
              }
              record(v.check, v.reason, step_e::dual);
              push_dual_notice((uint8_t) viple_vr_ipc::DegradeReason::Unknown);  // 畫面不斷、由第一張卡出：頭盔要知道實際只有一張卡
            } else if (!floor_noted) {
              // 最底那一步沒有幀、全黑：只記 log 一次（沒有別的路可走，不收場；之後幀來了照樣記可用）
              floor_noted = true;
              if (outcome) {
                outcome->add_check(v.check);
              }
              BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << v.reason << " (step " << step_name(effective()) << " is the last one here - not ending the session)";
            }
            break;
          case verdict_e::failed:
            active_failed = true;
            record(v.check, v.reason, v.dual_only ? std::optional<step_e>(step_e::dual) : std::nullopt);
            out = v;
            break;
          default:
            break;
        }
        return out;
      }
    };

    /// 第二張卡出錯（Xid、它那一眼的擷取停了、編碼器開不起來）：記紀錄，同一次啟動改一張卡重開
    template<class FailCompat>
    attempt_result_t fail_second_gpu(compat_track_t &compat, const std::string &why, FailCompat &&fail_compat) {
      compat.record("second_gpu", "second GPU failed: " + why, ::vr::compat::step_e::dual);
      attempt_result_t r = fail_compat(VIPLE_VR_STATE_CODE_DUAL_GPU_FAILED, "one GPU per eye failed on the second GPU: " + why, true, false);
      r.notice = ::vr::compat::relaunch_notice_reason("second_gpu");
      return r;
    }

    /// 一卡一眼場次的迴圈裡，退路以外每一輪（約 200 ms）要做的事；Windows runtime 路徑與 Linux 共用，各加一行呼叫：
    ///   - §DUAL-BFAIL 開發用注入 stopcmd：到時間送一次 StopSplit（原因 DevInjected），結果照既有的 ipc_layer_degraded() 那條路處理；
    ///   - §DUAL-VERIFY：兩眼一致性（§VR-DUAL-CONSIST）變成 bad（連續不一致）的那一刻要 layer 核對一次，不是每個樣本都送；
    ///   - §DUAL-VERIFY／§VR-HUD：核對連續兩次「第二張卡畫錯」→ 頭盔的狀態面板提示右眼可能不正確，Same／Converged 清掉。
    ///     只提示（viple_vr_ipc::kVerifyContentActs＝false）：繼續用兩張，不留失敗紀錄。右眼空白或凍住由 layer 自己停分眼、回報
    ///     DualDegraded，走 note_dual_degraded() 那條路（會記下來，「自動」下次略過）；
    ///   - §VR-HUD：layer 回報的分工比例交給狀態面板。
    struct dual_side_tasks_t {
      bool stopcmd_sent = false;
      ::vr::hud::consist_verify_t consist;
      ::vr::hud::eyes_differ_t eyes;
      uint64_t verify_seen = 0;
      uint64_t split_seen = 0;

      /// splitting＝layer 還在分眼（compat_track_t::running_dual_layer()）
      void tick(const ::vr::dualgpu::dev_fault_t &fault, steady::time_point active_t0, bool splitting) {
        if (!stopcmd_sent && fault.kind == ::vr::dualgpu::dev_fault_t::kind_e::stopcmd && steady::now() - active_t0 >= std::chrono::seconds(fault.after_s)) {
          stopcmd_sent = true;
          const uint32_t seq = platf::linux_vr::ipc_send_layer_command(viple_vr_ipc::LayerCmd::StopSplit, viple_vr_ipc::DegradeReason::DevInjected, "dev fault");
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development fault injection: asked the layer to stop splitting (seq=" << seq << ")";
        }
        if (splitting) {
          const ::vr::compat::consist_state_t cs = ::vr::compat::dual_consist_state();
          const double now_sec = std::chrono::duration<double>(steady::now().time_since_epoch()).count();
          if (consist.want_verify(cs.warnings, cs.samples, cs.bad_samples, now_sec, cs.drifts)) {
            const uint32_t seq = platf::linux_vr::ipc_send_layer_command(viple_vr_ipc::LayerCmd::VerifyNow, viple_vr_ipc::DegradeReason::Unknown, "two-eye check went bad");
            BOOST_LOG(info) << "[VIPLE-VR-DUAL] two-eye check went bad (" << consist.why << "; " << cs.warnings << " warning(s), " << cs.bad_samples << "/" << cs.samples << " bad samples this session) - asked the layer to check the second GPU (seq=" << seq << ")";
          }
        }
        platf::linux_vr::layer_verify_t lv;
        if (const uint64_t n = platf::linux_vr::ipc_layer_verify(&lv); n > verify_seen) {
          verify_seen = n;
          ::vr::compat::note_dual_verify(lv.outcome == ::vr::hud::kVerifySame || lv.outcome == ::vr::hud::kVerifyConverged,
                                         lv.outcome == ::vr::hud::kVerifySecondWrong);
          if (eyes.on_result(lv.outcome)) {
            ::vr::hud::live::eyes_differ.store(eyes.flag, std::memory_order_relaxed);
            if (eyes.flag) {
              BOOST_LOG(warning) << "[VIPLE-VR-HUD] the second GPU drew the right eye wrong in two checks in a row - the headset shows a hint; keeping two GPUs";
            } else {
              BOOST_LOG(info) << "[VIPLE-VR-HUD] the right eye checked out again - hint cleared";
            }
          }
        }
        if (!splitting) {
          ::vr::hud::live::split_permille.store(-1, std::memory_order_relaxed);
          return;
        }
        platf::linux_vr::layer_split_t ls;
        if (const uint64_t n = platf::linux_vr::ipc_layer_split(&ls); n > split_seen) {
          split_seen = n;
          ::vr::hud::live::split_permille.store((int32_t) ::vr::compat::effective_split_permille(ls.split_permille, ls.one_gpu_permille), std::memory_order_relaxed);
        }
      }
    };

    /// 第二張卡的編碼器開不起來、而且這個階段該收掉這一次（什麼時候該收見 encoder_failure_ends_attempt）。
    /// 只給有放 layer 的那一次用：旗標留到下一場，改一張卡重開的那一次看到它是正常的
    bool encoder_failure_ends(::vr::compat::attempt_phase_e phase, bool pre_running, std::string *why) {
      return ::vr::compat::encoder_failure_ends_attempt(phase, pre_running) && platf::linux_vr::dual_encoder_failure(why);
    }

    /// 等 runtime 的期間編碼器失敗：先不收，印一次說明在等什麼
    void note_encoder_failure_while_waiting(bool *noted) {
      std::string why;
      if (*noted || !platf::linux_vr::dual_encoder_failure(&why)) {
        return;
      }
      *noted = true;
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] " << why << " - the launch is already on its way; switching to one GPU once the game connects";
    }
#endif

#if defined(_WIN32)
    /// §VR-DXVK（2026-12-18）：Windows 的 runtime 路徑上，DXVK 在原生 Windows 開不了同一個行程裡另一個 D3D11 裝置分享的貼圖
    /// （Unity 的影片兩眼都是空的、Tomb Raider 直接結束）。看遊戲 exe 旁的 <exe>_d3d11.log（判定在 vr_compat_health.h）：
    ///   - 「自動」、還沒記成可用：記在 runtime（單卡重開是同一份 DXVK，沒有用）、結束這一次，下一場走 SteamVR；
    ///   - 「自動」、已經記成可用：只記紀錄，這一場照走、下一場再換；
    ///   - 「啟用」（而且這一場真的用兩張卡）：照使用者的選擇不退、不記，只提示頭盔影片顯示不出來。
    /// 呼叫點只有 begin／wait_poll／hint／tick／after_finish 各一行（windows_runtime_attempt）
    struct dxvk_share_task_t {
      ::vr::compat::dxvk_watch_t watch;
      bool acted = false;  ///< 已經處理過（每一次嘗試只處理一次）

      void begin(const std::filesystem::path &exe_dir, const std::vector<std::wstring> &log_names) {
        acted = false;
        watch.begin(log_names.empty() || exe_dir.empty() ? std::filesystem::path() : exe_dir / log_names.front());
      }

      /// 等 runtime 期間：只數，不處理（遊戲還沒接上，結束時併進原因）
      void wait_poll() {
        watch.poll(nullptr);
      }

      std::string hint(std::string why) const {
        return ::vr::compat::with_d3d11_share_hint(std::move(why), watch.counts());
      }

      /// ACTIVE 期間每圈呼叫（watch 自己限每秒一次）。回傳要不要結束這一次（已經記進紀錄）
      template<class Compat>
      std::optional<::vr::compat::verdict_t> tick(Compat &compat, bool client_on_dual) {
        if (acted || !watch.poll(nullptr)) {
          return std::nullopt;
        }
        return act(compat, client_on_dual, false);
      }

      /// 正常收場（finish 之後；finish 已在 guard 刪檔前做了最後一次讀取）：最後才看到的只記紀錄
      template<class Compat>
      void after_finish(Compat &compat, bool client_on_dual) {
        if (!acted) {
          act(compat, client_on_dual, true);
        }
      }

    private:
      template<class Compat>
      std::optional<::vr::compat::verdict_t> act(Compat &compat, bool client_on_dual, bool ended) {
        using namespace ::vr::compat;
        const dxvk_share_counts_t &c = watch.counts();
        const share_action_e a = d3d11_share_action(d3d11_share_failed(c), client_on_dual, compat.healthy || ended);
        if (a == share_action_e::none) {
          return std::nullopt;
        }
        acted = true;
        const std::string reason = d3d11_share_reason(c);
        if (a == share_action_e::warn_only) {
          BOOST_LOG(warning) << "[VIPLE-VR-DXVK] " << reason << " - Dual-GPU VR is On, keeping two GPUs and telling the headset";
          g_video_notice.fetch_add(1);
          return std::nullopt;
        }
        compat.record(std::string(kCheckD3d11Share), reason, step_e::runtime);
        if (a == share_action_e::record_only) {
          BOOST_LOG(warning) << "[VIPLE-VR-DXVK] " << reason << " - recorded; this game uses SteamVR from the next launch";
          return std::nullopt;
        }
        BOOST_LOG(warning) << "[VIPLE-VR-DXVK] " << reason << " - ending this attempt; the next launch uses SteamVR";
        verdict_t v;
        v.kind = verdict_e::failed;
        v.check = std::string(kCheckD3d11Share);
        v.reason = reason;
        v.end_session = true;
        return v;
      }
    };
#endif

#if defined(_WIN32) && VIPLE_VR_BRIDGE_HAS_ABI
    /// §PALVR-DESKTOP-RESTORE：palvr 的 desktop_mode 用 CDS_FULLSCREEN 暫切主顯示器（例如 2560x1440）。遊戲行程結束時
    /// Windows 本來會自動還原（12-01 實測：正常結束與 taskkill /F 都在 2 秒內回 1920x1200），但 12-01 h2_c3 那一場中途有
    /// 平面串流 /resume 接手（套用 display device 設定時把暫時模式當成「原本的模式」記下、結束時還原成它），遊戲關掉後
    /// 桌面就停在 2560x1440、登錄的模式也變成 2560x1440。所以：場次開始時記下主顯示器的模式，遊戲確定結束、而且沒有
    /// 別的串流在跑時，目前模式跟開始時不同就還原（登錄的模式也被改掉時連登錄一起寫回）。
    /// 這支行程沒有宣告 DPI 感知，查顯示模式會拿到縮放過的值（2560x1440 在 133％ 下回 1920x1080），所以這段在
    /// per-monitor DPI 感知的執行緒狀態下查與設。
    struct palvr_desktop_mode_t {
      std::wstring device;
      DWORD w = 0;
      DWORD h = 0;
      DWORD hz = 0;
      bool ok = false;
    };

    palvr_desktop_mode_t palvr_desktop_mode(DWORD which) {
      palvr_desktop_mode_t m;
      const auto old_ctx = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
      DISPLAY_DEVICEW dd {};
      dd.cb = sizeof(dd);
      for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) {
          m.device = dd.DeviceName;
          break;
        }
        dd = {};
        dd.cb = sizeof(dd);
      }
      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsExW(m.device.empty() ? nullptr : m.device.c_str(), which, &dm, 0)) {
        m.w = dm.dmPelsWidth;
        m.h = dm.dmPelsHeight;
        m.hz = dm.dmDisplayFrequency;
        m.ok = true;
      }
      if (old_ctx) {
        SetThreadDpiAwarenessContext(old_ctx);
      }
      return m;
    }

    bool palvr_same_mode(const palvr_desktop_mode_t &a, const palvr_desktop_mode_t &b) {
      return a.w == b.w && a.h == b.h && a.hz == b.hz;
    }

    void palvr_desktop_restore_check(const palvr_desktop_mode_t &start) {
      if (!start.ok) {
        BOOST_LOG(info) << "[VIPLE-PALVR] desktop check: no start mode recorded; skipped";
        return;
      }
      palvr_desktop_mode_t cur;
      for (int i = 0; i < 15; ++i) {
        cur = palvr_desktop_mode(ENUM_CURRENT_SETTINGS);
        if (!cur.ok) {
          BOOST_LOG(info) << "[VIPLE-PALVR] desktop check: display settings unavailable err=" << GetLastError();
          return;
        }
        if (palvr_same_mode(cur, start)) {
          BOOST_LOG(info) << "[VIPLE-PALVR] desktop check: " << cur.w << 'x' << cur.h << '@' << cur.hz
                          << " matches the mode at session start" << (i > 0 ? " (restored by Windows)" : "");
          return;
        }
        std::this_thread::sleep_for(200ms);  // Windows 的自動還原可能稍晚：最多等 3 秒
      }
      if (rtsp_stream::session_count() > 0) {
        BOOST_LOG(info) << "[VIPLE-PALVR] desktop check: " << cur.w << 'x' << cur.h << '@' << cur.hz << " differs from "
                        << start.w << 'x' << start.h << '@' << start.hz << " but another stream is active; left as is";
        return;
      }
      const auto reg = palvr_desktop_mode(ENUM_REGISTRY_SETTINGS);
      const DWORD flags = (reg.ok && !palvr_same_mode(reg, start)) ? CDS_UPDATEREGISTRY : 0;
      const auto old_ctx = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      dm.dmPelsWidth = start.w;
      dm.dmPelsHeight = start.h;
      dm.dmDisplayFrequency = start.hz;
      dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
      const LONG r = ChangeDisplaySettingsExW(start.device.empty() ? nullptr : start.device.c_str(), &dm, nullptr, flags, nullptr);
      if (old_ctx) {
        SetThreadDpiAwarenessContext(old_ctx);
      }
      const auto after = palvr_desktop_mode(ENUM_CURRENT_SETTINGS);
      BOOST_LOG(warning) << "[VIPLE-PALVR] desktop check: still " << cur.w << 'x' << cur.h << '@' << cur.hz
                         << " after the game exited (registry " << reg.w << 'x' << reg.h << '@' << reg.hz << "); restoring "
                         << start.w << 'x' << start.h << '@' << start.hz << (flags ? " incl. registry" : "") << " result=" << r
                         << " now=" << after.w << 'x' << after.h << '@' << after.hz;
    }

    /// §PALVR-DIRECT：捷徑帶 direct 的這一場。不部署 driver、不開 SteamVR、不等 HMD。
    /// 遊戲仍走 launch_vr_app（含捷徑參數與啟動後指令）。收場時只關被注入的那支，跟 SteamVR 場次同一條 log。
    void run_direct_session(const job_t &job) {
      BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: skip steamvr";
      const auto desktop_at_start = palvr_desktop_mode(ENUM_CURRENT_SETTINGS);
      BOOST_LOG(info) << "[VIPLE-PALVR] desktop at session start: " << desktop_at_start.w << 'x' << desktop_at_start.h << '@'
                      << desktop_at_start.hz << (desktop_at_start.ok ? "" : " (unavailable)");
      if (!::vr::palvr::start()) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] orchestrator direct: palvr bridge did not start";
      }
      ::vr::mv_bridge::start();

      std::string launch_hook_cmd;
      steady::time_point launch_hook_at {};
      std::string launch_hook_exe;
      int launch_hook_delay_s = 0;
      bool launch_hook_ran = false;
      // 連上當下握著的 process handle。收場用它結束，不在結束時才拿記住的 PID 去 OpenProcess
      // （遊戲先走、PID 被別人重用時會殺錯行程）。拿不到、建立時間不符、或已經結束，就不殺。
      struct held_proc_t {
        HANDLE handle = nullptr;
        uint32_t pid = 0;
        ~held_proc_t() {
          if (handle) {
            CloseHandle(handle);
          }
        }
        held_proc_t() = default;
        held_proc_t(const held_proc_t &) = delete;
        held_proc_t &operator=(const held_proc_t &) = delete;
      } held;
      uint32_t seen_pid = 0;
      uint32_t seen_creation_low = 0;
      uint32_t seen_creation_high = 0;
      set_state(state_e::launch_app);
      auto t0 = steady::now();
      if (stop_requested()) {
        return;
      }
      if (!job.app.vr_class && !job.app.vr_launch_url.empty()) {
        const bool ok = platform::launch_vr_app(job.app.vr_launch_url, job.app.steam_app_id, job.app.vr_launch_args);
        step("launch-app", ok, ok ? ""s : "open_url"s, t0);
        if (ok && !job.app.steam_app_id.empty()) {
          for (auto &h : shortcuts::parse_hooks(config::vr.launch_hooks, [](const std::string &) {})) {
            if (h.app_id == job.app.steam_app_id) {
              if (h.wait_exe.empty()) {
                BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << h.app_id << " scheduled in " << h.delay_s << " s";
              } else {
                BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << h.app_id << " waiting for " << h.wait_exe << " (+" << h.delay_s << " s)";
              }
              launch_hook_cmd = std::move(h.command);
              launch_hook_exe = std::move(h.wait_exe);
              launch_hook_delay_s = h.delay_s;
              launch_hook_at = steady::now() + std::chrono::seconds {h.delay_s};
              break;
            }
          }
        }
      }

      set_state(state_e::active);
      while (!stop_requested()) {
        {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        }
        if (!launch_hook_cmd.empty() && !launch_hook_exe.empty() && platform::process_running(launch_hook_exe)) {
          BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << job.app.steam_app_id << ' ' << launch_hook_exe << " is running";
          launch_hook_exe.clear();
          launch_hook_at = steady::now() + std::chrono::seconds {launch_hook_delay_s};
        }
        if (!launch_hook_cmd.empty() && launch_hook_exe.empty() && steady::now() >= launch_hook_at) {
          const bool hook_ok = platform::run_launch_hook(launch_hook_cmd);
          BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << job.app.steam_app_id << " run " << (hook_ok ? "ok" : "failed");
          launch_hook_cmd.clear();
          launch_hook_ran = hook_ok;
        }
        // palvr 握手的 PID 就是這一場啟動的遊戲（遊戲端元件由遊戲目錄的代理 DLL 載入，不一定有 hook）。
        // client_pid() 變成非 0（或建立時間換了）的這一輪就 OpenProcess 握著。之後 PID 被清成 0 也不放開，
        // 收場仍結束當初那個行程。
        (void) launch_hook_ran;
        const auto id = ::vr::palvr::client_process();
        if (id.pid != 0 && (id.pid != seen_pid || id.creation_low != seen_creation_low || id.creation_high != seen_creation_high)) {
          seen_pid = id.pid;
          seen_creation_low = id.creation_low;
          seen_creation_high = id.creation_high;
          if (held.handle) {
            CloseHandle(held.handle);
            held.handle = nullptr;
            held.pid = 0;
          }
          const HANDLE opened = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id.pid);
          if (!opened) {
            BOOST_LOG(warning) << "[VIPLE-PALVR] orchestrator direct: OpenProcess pid=" << id.pid << " failed err=" << GetLastError() << "; will not terminate";
          } else {
            FILETIME created {}, exited {}, kernel {}, user {};
            ULARGE_INTEGER got {};
            const bool times_ok = GetProcessTimes(opened, &created, &exited, &kernel, &user) != 0;
            if (times_ok) {
              got.LowPart = created.dwLowDateTime;
              got.HighPart = created.dwHighDateTime;
            }
            ULARGE_INTEGER expect {};
            expect.LowPart = id.creation_low;
            expect.HighPart = id.creation_high;
            const bool have_expect = id.creation_low != 0 || id.creation_high != 0;
            // §REVIEW-1215 R028：拿不到建立時間就不握 handle、不收場殺行程（和上面註解一致，避免 PID 重複使用時殺錯行程）
            const bool creation_ok = have_expect && times_ok && got.QuadPart == expect.QuadPart;
            const bool alive = WaitForSingleObject(opened, 0) == WAIT_TIMEOUT;
            if (!alive || !creation_ok) {
              BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: not holding pid=" << id.pid
                              << (alive ? " creation mismatch" : " already exited");
              CloseHandle(opened);
            } else {
              held.handle = opened;
              held.pid = id.pid;
              BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: holding game pid=" << id.pid;
            }
          }
        }
      }
      if (held.handle) {
        const DWORD state = WaitForSingleObject(held.handle, 0);
        if (state == WAIT_TIMEOUT) {
          const bool killed = TerminateProcess(held.handle, 0) != 0;
          if (killed) {
            WaitForSingleObject(held.handle, 3000);
          }
          BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: session ending, closing game pid=" << held.pid << (killed ? " ok" : " failed");
          if (WaitForSingleObject(held.handle, 0) == WAIT_OBJECT_0) {
            palvr_desktop_restore_check(desktop_at_start);
          }
        } else {
          BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: session ending, game pid=" << held.pid << " already exited";
          palvr_desktop_restore_check(desktop_at_start);
        }
      } else if (seen_pid != 0) {
        BOOST_LOG(info) << "[VIPLE-PALVR] orchestrator direct: session ending, no process handle for pid=" << seen_pid << "; not terminating";
      }
    }

    const char *quit_result_name(platform::quit_e q) {
      switch (q) {
        case platform::quit_e::not_running:
          return "not_running";
        case platform::quit_e::exited:
          return "exited";
        case platform::quit_e::killed:
          return "killed";
        case platform::quit_e::failed:
          return "failed";
      }
      return "failed";
    }

    /**
     * @brief §VR-WIN-RUNTIME（異色瞳 Windows M1）：Windows 走「我們的 OpenXR runtime＋CUDA 編碼」的一場（照 run_linux_session）。
     *
     * 只有 /launch 協商成 runtime 路徑（job.neg.win_runtime，vr/vr_win_runtime_policy.h）才會走到這裡；不開 SteamVR、不部署 driver。
     * PRECHECK（主控台有人、沒鎖定、SteamVR 沒在跑、隨附檔在、找得到遊戲、遊戲還沒開著）→ GUARD（vr_win_guard：HKLM ActiveRuntime、
     * 使用者的 openvrpaths.vrpath、遊戲旁的 DXVK；M1 不放 layer）→ ARM（控制 pipe）→ LAUNCH_APP（`steam://launch/<appid>/VR`，
     * 等遊戲裡的 runtime 送 Hello，上限是遊戲本體出現後 90 秒、總共 180 秒（§VR-WAIT-BUDGET））→ ACTIVE（遊戲的 runtime 連線與遊戲行程都消失＝這一場結束）→
     * 收場（結束遊戲行程、disarm、都結束了才還原守護）。
     * 協商之後才發現條件不成立（例：SteamVR 被開起來了）就讓這一場失敗，不中途改走 SteamVR（RTSP 已經照 runtime 路徑建了 display）。
     * §VR-WIN-DUAL（M2）：協商成一卡一眼（job.neg.dual_eye）時照 run_linux_session：已知或試用的 layer 設定經控制 pipe 下發
     * （Session 之後的 LayerProfile）、守護多登錄 HKLM implicit layer、layer 兩張卡各自擷取（vxr1x2 兩條擷取連線）、
     * display 依每條連線 InitMsg 的 UUID 選 CUDA 裝置各開一個 NVENC；ACTIVE 期間看 layer 停分眼、Xid、第二條擷取沒幀，
     * 出錯記相容性紀錄並結束這一次嘗試。
     * 還沒做：主機桌面的 Steam 對話框（HOLD）、頭盔斷線後接回執行中的遊戲。
     * §VR-COMPAT（docs/specs/vr_compat_ladder.md）：這是一次嘗試（run_with_ladder 呼叫）。失敗不直接送 STATE ERROR，而是回
     * attempt_result_t；能歸咎於這一步的（轉換層不支援、遊戲沒接上 runtime 就結束、接上之後沒有幀、第二張卡出錯）先記進相容性紀錄。
     * opts.no_layer：一卡一眼的串流照舊，但這一次不放 layer（runtime 自己擷取並排）——同一次啟動裡退單卡用。
     */
    attempt_result_t windows_runtime_attempt(const job_t &job, const attempt_opts_t &opts, outcome_tracker_t &outcome) {
      namespace lvr = platf::linux_vr;
      namespace wvr = platf::win_vr;
      namespace wrt = ::vr::win_runtime;
      const bool encode_offload = job.neg.encode_offload;
      const bool layer_dual = job.neg.dual_eye && !opts.no_layer && !encode_offload;
      outcome.healthy = false;
      outcome.failed = false;
      outcome.data.streamed_sec = 0;
      outcome.data.mean_fps.reset();
      outcome.data.split_permille.reset();
      if (opts.index > 0) {
        outcome.fell_back = true;
      }
      outcome.data.final = layer_dual ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime;
      outcome.data.shim = ::vr::compat::shim_e::opencomposite;
      // 這一次嘗試裡的「失敗」只回結果，STATE ERROR 由 run_with_ladder 在最後送（遮住外層的 fail()）
      auto fail = [](uint16_t code, const std::string &why) {
        attempt_result_t r;
        r.failed = true;
        r.code = code;
        r.why = why;
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] attempt failed code=" << code << " reason=" << why;
        return r;
      };
      auto fail_compat = [&](uint16_t code, const std::string &why, bool dual_only, bool shim) {
        attempt_result_t r = fail(code, why);
        r.compat = true;
        r.dual_only = dual_only;
        r.shim = shim;
        return r;
      };
      const uint32_t appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
      // §VR-WIN-AUTO：表上沒有的遊戲用自動設定檔（跟 /launch 協商同一個探測快取）。協商已經決定這一場走 runtime 路徑，這裡不再判斷
      // 「可不可以探測」，免得兩邊不一致變成開不了遊戲；resolved 持有自動設定檔的字串，整個 attempt 期間 game 指標都有效
      const wrt::resolved_game_t resolved_game = wvr::resolve_game(appid, {}, true);
      const wrt::game_t *game = resolved_game.game();
      outcome.data.shim = (game && game->openxr_native) ? ::vr::compat::shim_e::none : ::vr::compat::shim_e::opencomposite;
      auto t0 = steady::now();
      hold_scope_t hold_scope;
      set_state(state_e::precheck);
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] windows runtime session app=\"" << job.app.name << "\" appid=" << appid << " - Steam starts the game with the VipleStream OpenXR runtime (no SteamVR)"
                      << (opts.index > 0 ? " (attempt " + std::to_string(opts.index + 1) + (opts.no_layer ? ", one GPU without the layer)" : ")") : std::string());

      // 1 PRECHECK
      if (!game) {
        const std::string why = resolved_game.reject_reason.empty() ? "appid is not in the Windows runtime game list" : resolved_game.reject_reason;
        step("precheck", false, why, t0);
        return fail(VIPLE_VR_STATE_CODE_DEPLOY_REFUSED, "appid " + std::to_string(appid) + ": " + why);
      }
      const auto console = platf::console::query();
      if (!console.user_on_console || !platform::console_user_present()) {
        step("precheck", false, "no console user", t0);
        return fail(VIPLE_VR_STATE_CODE_NO_USER_SESSION, "no console user");
      }
      if (console.locked) {
        step("precheck", false, "console session is locked", t0);
        return fail(VIPLE_VR_STATE_CODE_HOST_LOCKED, "console session is locked (sign-in or lock screen)");
      }
      if (wvr::steamvr_running()) {
        const steamvr_status_t svr = steamvr_status();
        if (svr.pid != 0 && svr.started_by_us && !svr.active_session && !svr.exiting) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] runtime-precheck: SteamVR pid=" << svr.pid
                          << " is idle (started by VipleStream, no active session) - asking it to quit";
          // §QUIT-SETTLE：啟動未滿 20 秒先等滿再請它結束，避免 vrserver 當掉進 safe mode
          if (!settle_steamvr([]() {
                return stop_requested();
              })) {
            return {};
          }
          if (const uint32_t cur_pid = platform::vrserver_pid(); cur_pid != 0) {
            g_quitting_vrserver_pid.store(cur_pid, std::memory_order_relaxed);
            if (g_standby_vrserver_pid.load(std::memory_order_relaxed) == cur_pid) {
              g_standby_vrserver_pid.store(0, std::memory_order_relaxed);
            }
            const auto bs = bridge::status();
            if (bs.connected && bs.hmd_added && !bs.peer_is_selftest) {
              bridge::request_steamvr_quit();
              wait_for(5s, []() {
                return platform::vrserver_pid() == 0;
              });
              if (stop_requested()) {
                return {};
              }
            }
            if (platform::vrserver_pid() != 0) {
              platform::request_vrmonitor_quit();
            }
          }
        }
        wait_exiting_steamvr(true, "runtime-precheck");
        if (stop_requested()) {
          return {};
        }
        if (!wvr::steamvr_running() && platform::guard_pending()) {
          const auto g = platform::guard_restore();
          if (g.result != platform::guard_e::nothing_to_do) {
            step("guard-restore", g.result == platform::guard_e::ok, g.detail, t0);
          }
        }
      }
      if (wvr::steamvr_running()) {
        // 使用者自己的 SteamVR 正在用（或非我們啟動／等了 20 s 仍沒退）：絕不關閉，也不搶它的 OpenXR／OpenVR 設定
        step("precheck", false, "SteamVR is running", t0);
        return fail(VIPLE_VR_STATE_CODE_VRLINK_ACTIVE, "SteamVR is running; not switching the OpenXR/OpenVR runtime under it");
      }
      // §VR-WIN-DUAL：一卡一眼的 layer 設定（照 run_linux_session）。已驗證（worn／emulated）的遊戲用自己的設定；
      // Windows DXVK D3D11 路徑上 smoke 等級與沒有已知設定的遊戲改用／疊加 kWinDxvkTrialLayer；純 Vulkan 或未知 API 用保守設定
      // §VR-COMPAT：opts.no_layer＝同一次啟動裡退單卡：串流形狀照協商（dual_stream），但不放 layer（dual＝false）
      const bool dual_stream = job.neg.dual_eye;
      const bool dual = dual_stream && !opts.no_layer && !encode_offload;
      std::string layer_profile;
      if (dual) {
        const bool win_dxvk_d3d11 = wrt::is_auto_dxvk_d3d11(resolved_game) || (resolved_game.from_table && game->dxvk);
        const ::vr::dualgpu::selected_profile_t sel = ::vr::dualgpu::select_layer_profile(appid, win_dxvk_d3d11);
        layer_profile = sel.layer_profile;
        // §VR-DUALGPU B5 開發用：layer 端的故障注入（中途停分眼／停送擷取幀）
        const ::vr::dualgpu::dev_fault_t fault = ::vr::dualgpu::parse_dev_fault(config::vr.dual_gpu_dev_fault);
        if (!layer_profile.empty()) {
          if (const std::string line = ::vr::dualgpu::dev_fault_layer_line(fault); !line.empty()) {
            layer_profile += line;
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development fault injection for the layer: " << config::vr.dual_gpu_dev_fault;
          }
        }
        if (!layer_profile.empty()) {
          // <install>\config\vr\dual-test.conf 的 layer_extra（server 的 protected 設定目錄）
          if (const std::string extra = lvr::dual_test_layer_extra(); !extra.empty()) {
            layer_profile += extra;
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development override from dual-test.conf appended to the layer profile (" << extra.size() << " bytes)";
          }
        }
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] layer profile for appid=" << appid << ": "
                        << (!sel.description.empty() ? sel.description :
                                                       std::string("no layer profile for this game"));
      }
      const bool want_layer = dual && !layer_profile.empty();
      const wrt::assets_result_t assets = wvr::find_runtime_assets(game->dxvk, want_layer, !game->openxr_native);
      if (!assets.ok) {
        step("precheck", false, "runtime files: " + assets.why, t0);
        return fail(VIPLE_VR_STATE_CODE_DEPLOY_REFUSED, "runtime files beside the server: " + assets.why);
      }
      const std::filesystem::path install_dir = wvr::steam_install_dir(appid);
      const std::filesystem::path exe_dir = wrt::game_exe_dir(install_dir, *game);
      if (install_dir.empty() || exe_dir.empty()) {
        step("precheck", false, "game install folder not found", t0);
        return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "Steam install folder of appid " + std::to_string(appid) + " not found");
      }
      if (const auto already = wvr::find_game_processes(install_dir); !already.empty()) {
        // 開場前就開著的遊戲已經載入了別的 runtime（守護還沒切換），不會接上這一場；不替使用者關掉它
        step("precheck", false, "the game is already running: " + wvr::describe_procs(already), t0);
        return fail(VIPLE_VR_STATE_CODE_VR_APP_RUNNING, "the game was already running before this session (" + wvr::describe_procs(already) + ")");
      }
      std::filesystem::path oc_dir;
      if (!game->openxr_native) {
        // OpenComposite 要在自己 DLL 旁寫 applist.json，protected 的安裝目錄寫不進去（會 abort 卡住遊戲）→ 用使用者目錄裡的副本
        std::string oc_why;
        oc_dir = wvr::stage_opencomposite_for_user(assets.assets.opencomposite_dir, &oc_why);
        if (oc_dir.empty()) {
          step("precheck", false, "OpenComposite copy for the user: " + oc_why, t0);
          return fail(VIPLE_VR_STATE_CODE_DEPLOY_REFUSED, "OpenComposite copy for the user: " + oc_why);
        }
      }
      step("precheck", true,
           std::format("game={} assets={} opencomposite={} dual={} layer={}", platf::win_vr::path_u8(exe_dir), platf::win_vr::path_u8(assets.assets.dir),
                       oc_dir.empty() ? std::string("none") : platf::win_vr::path_u8(oc_dir), dual ? 1 : 0,
                       want_layer ? platf::win_vr::path_u8(assets.assets.layer_dll) : std::string("none")),
           t0);
      // §VR-COMPAT：這一次算哪一步；開場前的介面掃描（這個 build 第一次開時讀遊戲檔案，轉換層缺核心介面就不開遊戲、下一場走 SteamVR；OpenXR 原生跳過）
      compat_track_t compat;
      compat.begin(job, appid, false, want_layer, ::vr::compat::app_info(appid, install_dir).buildid, &outcome);
      if (!game->openxr_native) {
        if (std::string scan_why; compat.scan_blocks(install_dir, assets.assets.opencomposite_dir / L"bin" / L"vrclient_x64.dll", &scan_why)) {
          step("compat-scan", false, scan_why, t0);
          return fail_compat(VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE, scan_why, false, true);
        }
      }

      // 2 GUARD：Steam 開的遊戲拿不到 server 設的環境變數，場次期間改 HKLM／使用者的 vrpath／遊戲資料夾（vr_win_guard.h）
      set_state(state_e::guard);
      t0 = steady::now();
      const auto ops = wvr::make_system_guard_ops();
      const wvr::oddeye_guard_paths_t gpaths = wvr::oddeye_guard_system_paths();
      std::string dir_why;
      if (!wvr::oddeye_guard_prepare_dirs(gpaths, &dir_why)) {
        step("guard", false, "guard directories: " + dir_why, t0);
        return fail(VIPLE_VR_STATE_CODE_GUARD_FAILED, "guard directories: " + dir_why);
      }
      wvr::oddeye_guard_targets_t targets;
      targets.runtime_json = assets.assets.runtime_json;
      targets.opencomposite_dir = oc_dir;
      targets.dxvk = game->dxvk;
      targets.hide_nvidia_gpu = game->hide_nvidia_gpu;
      targets.game_exe_dir = exe_dir;
      targets.dxvk_d3d11 = assets.assets.dxvk_d3d11;
      targets.dxvk_dxgi = assets.assets.dxvk_dxgi;
      targets.dxvk_log_names = wrt::dxvk_log_names(*game);  // 還原時清掉這一場 DXVK 寫的 log
      targets.steam_appid = appid;  // layer manifest 的 enable_environment SteamAppId（只有這一場的遊戲載入）
      if (want_layer) {
        // §VR-WIN-DUAL：manifest 寫進 <install>\config\oddeye\layer，HKLM Vulkan ImplicitLayers 登錄它（收場刪）
        targets.layer_dll = assets.assets.layer_dll;
      }
      const wvr::oddeye_guard_result_t gr = wvr::oddeye_guard_switch(*ops, gpaths, targets);
      for (const auto &item : gr.items) {
        BOOST_LOG(info) << "[VIPLE-VR-GUARD] switch " << item.what << ": " << item.action << (item.detail.empty() ? "" : " (" + item.detail + ")");
      }
      step("guard", gr.ok, gr.ok ? ""s : gr.error, t0);
      if (!gr.ok) {
        // 切換失敗時守護已經把改了一半的還原；遊戲會走 SteamVR、不會接上這一場
        return fail(VIPLE_VR_STATE_CODE_GUARD_FAILED, "switching the OpenXR/OpenVR runtime failed: " + gr.error);
      }

      // 3 ARM：這一場的參數經控制 pipe 下發給遊戲裡的 runtime
      lvr::ipc_session_t ipc;
      const auto render = begin_runtime_render(job, dual_stream && opts.no_layer);  // §VR-RSCALE-RT：比例與分塊都在這裡決定
      ipc.eye_width = (uint32_t) std::max(render.w, 0);
      ipc.eye_height = (uint32_t) std::max(render.h, 0);
      ipc.hz_milli = (uint32_t) std::max(job.neg.params.hz, 0) * 1000u;
      // 單卡（M1）：runtime 自己擷取並排。一卡一眼：layer（載入了的話）分眼、兩張卡各自擷取；設定在 Session 之後的 LayerProfile。
      // 沒有 layer（§VR-COMPAT 的單卡重試、只有開發開關成立）時 runtime 在 xrCreateSession 看到 layer 沒載入，自己擷取並排
      ipc.layer_mode = dual_stream ? viple_vr_ipc::LayerMode::Dual : viple_vr_ipc::LayerMode::Off;
      ipc.layer_capture = dual_stream;
      ipc.wait_capture = config::vr.wait_capture_fence;  // §VR-CAP-WAIT：顯示卡吃滿時遊戲少排一兩張
      ipc.layer_profile = layer_profile;
      ipc.layer_profile += ::vr::dualgpu::eye_px_layer_line(ipc.layer_profile, ipc.eye_width, ipc.eye_height, viple_vr_ipc::kLayerProfileMax);  // §DUAL-RING-EARLY
      ipc.steam_appid = appid;
      set_state(state_e::arm);
      t0 = steady::now();
      lvr::ipc_arm(ipc);
      const bool armed = lvr::ipc_armed();
      step("arm", armed, armed ? ""s : "control pipe not available"s, t0);
      lvr::set_tracking_open(true);

      dxvk_share_task_t dxvk_share;  // §VR-DXVK：遊戲旁 DXVK 的 log（開不了共用貼圖＝影片顯示不出來）
      const bool client_on_dual = dual && job.neg.params.dual_gpu == dual_gpu_req_e::on;
      host_watch_t watch;
      bool launch_sent = false;
      uint64_t leftover_seq = 0;  // §VR-LAUNCH-LEFTOVER：送出啟動時這款遊戲的啟動序號（收場時變了就不登記）
      int launches_sent = 0;  // 這一場自己送出幾次啟動
      bool game_connected = false;
      bool prev_running_at_launch = false;  // §VR-RELAUNCH-DIAG：送出前 content_log 還標著上一場 App Running
      // 收場：先結束遊戲（還載著我們的 runtime／OpenComposite／DXVK），再 disarm，遊戲都走了才還原守護
      auto finish = [&](const char *why) {
        const int64_t streamed_ms = lvr::capture_any_streamed_ms();
        outcome.data.streamed_sec = streamed_ms > 0 ? streamed_ms / 1000 : 0;
        const auto pushed = lvr::capture_pushed_stats();
        outcome.data.mean_fps = ::vr::compat::compute_mean_fps(pushed.frames, pushed.span_ms);
        if (compat.running_dual_layer()) {
          lvr::layer_split_t ls;
          if (lvr::ipc_layer_split(&ls) > 0) {
            // 並排（SBS）遊戲的分眼算在 one-GPU 那一欄：取兩者大的（12-16 GRIP 實際 73.9% 卻記成 0%）
            outcome.data.split_permille = ::vr::compat::effective_split_permille(ls.split_permille, ls.one_gpu_permille);
          }
        }
        const auto st0 = steady::now();
        std::string held;
        const int by_handle = lvr::ipc_terminate_runtimes(&held);
        std::vector<wvr::game_proc_t> remaining;
        const int by_folder = wvr::terminate_game_processes(install_dir, &remaining);
        step("stop-game", remaining.empty(),
             std::format("{}: runtime processes {} ({}), other game processes terminated={} remaining={}", why, by_handle, held, by_folder,
                         remaining.empty() ? std::string("none") : wvr::describe_procs(remaining)),
             st0);
        lvr::set_tracking_open(false);
        lvr::ipc_disarm();
        dxvk_share.watch.final_read();  // §VR-DXVK：guard 會刪掉這一場的 DXVK log，刪之前再讀最後一次
        // 結束不了的行程（例：卡在驅動裡）不再等：它早就載入了；留著切換只會讓使用者下一個遊戲跑錯 runtime
        const wvr::oddeye_guard_result_t rr = wvr::oddeye_guard_restore(*ops, gpaths);
        for (const auto &item : rr.items) {
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] restore " << item.what << ": " << item.action << (item.detail.empty() ? "" : " (" + item.detail + ")");
        }
        BOOST_LOG(info) << "[VIPLE-VR-GUARD] session end: restore " << (rr.ok ? "ok" : "incomplete: " + rr.error);
        // §VR-LAUNCH-LEFTOVER：我們送出過啟動、遊戲沒接上、Steam 還在準備且收場後沒有行程 → 交給殘留監看執行緒
        if (launch_sent && !game_connected && watch.begun && !install_dir.empty()) {
          watch.flush();
          if (watch.track.state() == host_action::launch_state_e::pending && wvr::find_game_processes(install_dir).empty()) {
            start_leftover_launch(appid, std::move(watch.tail), std::move(watch.track), leftover_seq, launches_sent, install_dir);
            watch.begun = false;
            watch.end();
          }
        }
      };

      if (!armed) {
        finish("arm failed");
        return fail(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, "control pipe not available (no console user, or another VipleStream server is in a VR session?)");
      }

      // 4 LAUNCH_APP＋等 runtime
      set_state(state_e::launch_app);
      t0 = steady::now();
      if (stop_requested()) {
        finish("stopped before launch");
        return {};
      }
      if (std::string encoder_fail; dual && encoder_failure_ends(::vr::compat::attempt_phase_e::before_launch, false, &encoder_fail)) {
        step("launch-app", false, "not sent: " + encoder_fail, t0);
        const attempt_result_t failed = fail_second_gpu(compat, encoder_fail, fail_compat);
        finish("second GPU encoder failed before launch");
        return failed;
      }
      // 監看 Steam console_log：遇到 AppError／Failed 就早點結束並回報正確原因，不必等滿 90 秒
      std::filesystem::path steam_console_log;
      if (const std::string &steam_root = platform::cached_environment().steam_root; !steam_root.empty()) {
        const std::filesystem::path logs_dir = std::filesystem::path(utf_utils::from_utf8(steam_root)) / L"logs";
        steam_console_log = logs_dir / L"console_log.txt";
        // §VR-RELAUNCH-DIAG：上一場若還被 content_log 標成 App Running，先等它真正結束再送，避免 Steam 略過新的啟動
        const auto prev = wait_for_previous_steam_run(logs_dir / L"content_log.txt", appid, !wvr::find_game_processes(install_dir).empty());
        prev_running_at_launch = prev.was_running;
        if (prev.outcome == previous_run_outcome_e::stopped) {
          finish("stopped while waiting for the previous run");
          return {};
        }
        t0 = steady::now();
        watch.begin(steam_console_log, appid);
      }
      // steam://launch/<appid>/<VR|openxr>：照 steamapps.vrmanifest 登記的啟動選項，查不到才退回 /VR
      const std::string url = wrt::steam_vr_launch_url(appid, platform::vr_manifest_app_ids(false));
      if (!game->openxr_native) {
        compat.shim.begin();  // §VR-COMPAT：送出啟動之前記下 OpenComposite log 的狀態，之後只看這一次寫的
      }
      dxvk_share.begin(exe_dir, wrt::dxvk_log_names(*game));  // §VR-DXVK：同上，DXVK 的 log（不用 DXVK 的遊戲沒有作用）
      // PRECHECK 已確認 SteamVR 沒在跑；啟動遊戲前再記一次，避免誤關這段空檔才由使用者手動開起的 SteamVR
      const bool steamvr_before_launch = wvr::steamvr_running();
      auto quit_game_steamvr = [&]() {
        if (steamvr_before_launch) {
          return;
        }
        g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
        const auto q = platform::quit_steamvr(false);
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] quit SteamVR started by the game: " << quit_result_name(q);
      };
      leftover_seq = cancel_leftover_launch(job.app.steam_app_id);
      platform::close_steam_husk(stop_requested);
      if (stop_requested()) {
        finish("stopped before launch");
        return {};
      }
      const bool launched = platform::launch_vr_app(url);
      launch_sent = launched;
      launches_sent += launched ? 1 : 0;
      step("launch-app", launched, url, t0);
      if (!launched) {
        finish("launch failed");
        return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "launch " + url + " failed (no console user?)");
      }
      // §VR-WAIT-BUDGET（2026-12-16）：原本固定 90 秒、從送出起算；改成遊戲行程出現之後 90 秒、從送出起算總上限 180 秒
      // （vr_compat_health.h 的 wait_limits_t；數字來自 Linux 的實測，Windows 沿用同一組）。Windows 照安裝目錄找行程，
      // 找到的就是遊戲本體（沒有 Steam 的啟動外殼），所以用第一次看到遊戲行程的時刻
      const ::vr::compat::wait_limits_t wait_lim {};
      std::optional<steady::time_point> game_main_t0;
      constexpr auto k_exit_grace = 5s;
      constexpr auto k_steam_busy_max = std::chrono::minutes(20);
      t0 = steady::now();
      auto wait_t0 = t0;
      bool connected = false;
      bool game_seen = false;
      bool running_now = false;
      bool started_steamvr = false;
      std::string steam_launch_err;
      bool update_relaunch_used = false;  // §VR-UPDATE-WAIT：更新完後只重送一次啟動
      std::string seen_dialog;
      uint32_t runtime_pid = 0;
      steady::time_point last_scan {};
      std::optional<steady::time_point> gone_since;
      std::optional<steady::time_point> steamvr_since;
      std::optional<::vr::compat::shim_verdict_t> shim_fail;  // §VR-COMPAT：OpenComposite 放棄了（不必等滿 90 秒）
      bool encoder_fail_noted = false;
      bool steam_restarted = false;  // §VR-HOLD-STALE：單次嘗試最多重啟 Steam 一次
      bool stale_other_game_blocked = false;  // §VR-HOLD-STALE：單次嘗試已因主機有別的遊戲在跑而略過重啟
      auto log_launch_diag = [&]() {
        if (!launch_sent || game_connected) {
          return;
        }
        watch.refresh_content();
        steam_relaunch::diag_input_t d;
        d.appid = appid;
        d.elapsed_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
        d.stopped = stop_requested();
        d.connected = connected;
        d.game_seen = game_seen;
        d.running_now = running_now;
        d.app_seen = watch.app_seen;
        d.app_lines = (int) std::min<uint64_t>(watch.app_lines, 0x7FFFFFFFull);
        d.actions_seen = watch.track.actions_seen();
        d.track_state = (int) watch.track.state();
        d.track_task = watch.track.task();
        d.steam_restarted = watch.track.steam_restarted() || steam_restarted;
        d.dialog_seen = !seen_dialog.empty();
        d.dialog = seen_dialog;
        d.steam_busy = watch.det && watch.det->steam_busy();
        d.busy = watch.busy_task;
        d.update_waiting = watch.update_waiting();
        d.update_in_progress = watch.update_in_progress();
        d.prev_running_at_launch = prev_running_at_launch;
        d.content_seen = watch.content_seen();
        d.content_app_running = watch.content_app_running();
        d.content_update_pending = watch.content_update_pending();
        d.content_update_running = watch.content_update_running();
        d.content_installed = watch.content_installed();
        BOOST_LOG(info) << steam_relaunch::format_diag(d);
      };
      while (!stop_requested()) {
        if (lvr::ipc_runtime_hellos(&runtime_pid) > 0) {
          connected = true;
          game_connected = true;
          g_abandoned_dialog.reset();
          watch.end();
          break;
        }
        if (dual) {
          note_encoder_failure_while_waiting(&encoder_fail_noted);
        }
        if (::vr::compat::shim_verdict_t sv; compat.shim.poll(&sv)) {
          shim_fail = sv;
          break;
        }
        dxvk_share.wait_poll();
        for (const auto &ev : watch.poll()) {
          if (ev.kind == host_action::event_t::kind_e::launch_failed) {
            watch.refresh_content();
            // 同一次啟動 Steam 會接連寫 `LaunchApp failed ...` 與 `changed task to Failed`：已在等更新就不重複處理
            if (!watch.update_waiting()) {
              if (!update_relaunch_used && watch.update_in_progress()) {
                // §VR-UPDATE-WAIT：同一款遊戲正在更新才等，更新完再重送一次；沒有在更新就照舊直接失敗
                watch.begin_update_wait(now_ms(), std::chrono::duration_cast<std::chrono::milliseconds>(k_steam_busy_max).count());
                seen_dialog.clear();
                g_abandoned_dialog.reset();
                BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam failed to launch the game while it is updating (" << ev.task << ") appid=" << appid
                                   << " - waiting for the update to finish before sending the launch again";
              } else {
                steam_launch_err = ev.task;
                seen_dialog.clear();
                g_abandoned_dialog.reset();
                break;
              }
            }
          } else if (ev.kind == host_action::event_t::kind_e::needs_user) {
            if (!watch.app_seen && g_abandoned_dialog) {
              continue;  // §VR-HOLD-OLD-PROMPT：是上一場放棄的那個對話框，留給下面的 §VR-HOLD-STALE 重啟 Steam 再送一次
            }
            seen_dialog = ev.task;
            BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam appears to be waiting for user response (" << ev.task << ") appid=" << appid;
          } else if (ev.kind == host_action::event_t::kind_e::user_responded) {
            seen_dialog.clear();
            g_abandoned_dialog.reset();
          } else if (ev.kind == host_action::event_t::kind_e::steam_busy) {
            BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam is busy with " << ev.task << " before it starts the game - waiting";
          }
        }
        if (!steam_launch_err.empty()) {
          break;
        }
        if (watch.update_waiting() && !stop_requested()) {
          const auto uw = watch.tick_update_wait(now_ms());
          if (uw.action == steam_update::wait_action_e::give_up) {
            steam_launch_err = std::string("the game update did not finish (") + uw.reason + ")";
            BOOST_LOG(warning) << "[VIPLE-VR-HOLD] stopped waiting for the game update (" << uw.reason << ") appid=" << appid;
            break;
          }
          if (uw.action == steam_update::wait_action_e::resend) {
            watch.stop_update_wait();
            update_relaunch_used = true;
            // 送出之前先記下 log 結尾：送出後才記的話，Steam 馬上拒絕的那幾行會被跳過，只能等到逾時
            if (!steam_console_log.empty()) {
              watch.begin(steam_console_log, appid);
            }
            const bool relaunched = platform::launch_vr_app(url);
            launch_sent = relaunched;
            launches_sent += relaunched ? 1 : 0;
            BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam finished updating the game - sent " << url << " again (ok=" << relaunched << ")";
            if (!relaunched) {
              steam_launch_err = "launch " + url + " failed after the update";
              break;
            }
            t0 = steady::now();
            wait_t0 = t0;
            last_scan = {};
            seen_dialog.clear();
            gone_since.reset();
            steamvr_since.reset();
            game_main_t0.reset();
            continue;
          }
        }
        if ((watch.app_seen || game_seen) && g_abandoned_dialog) {
          // Steam 對這一次啟動已經有反應（或遊戲已起來），舊對話框已不擋路
          g_abandoned_dialog.reset();
        }
        const auto now = steady::now();
        if (now - last_scan >= 1s) {
          last_scan = now;
          const auto procs = wvr::find_game_processes(install_dir);
          running_now = !procs.empty();
          if (running_now && !game_seen) {
            BOOST_LOG(info) << "[VIPLE-VR-ORCH] game processes appeared after " << std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count()
                            << " ms: " << wvr::describe_procs(procs);
          }
          if (running_now) {
            if (!game_main_t0) {
              game_main_t0 = now;
            }
            game_seen = true;
            g_abandoned_dialog.reset();
            gone_since.reset();
          } else if (game_seen) {
            if (!gone_since) {
              gone_since = now;
            } else if (now - *gone_since >= k_exit_grace) {
              break;
            }
          }
          // 遊戲自己帶起 host 的 SteamVR（PRECHECK 時沒有在跑），不會連上我們的 OpenXR runtime：早點收場並記失敗
          if (!steamvr_before_launch && game_seen && wvr::steamvr_running()) {
            if (!steamvr_since) {
              steamvr_since = now;
            } else if (now - *steamvr_since >= 3s) {
              started_steamvr = true;
              break;
            }
          } else {
            steamvr_since.reset();
          }
        }
        if (watch.on && ((watch.det && watch.det->steam_busy()) || watch.update_waiting()) && now - t0 < k_steam_busy_max) {
          wait_t0 = now;
        }
        {
          const auto ms_since = [&](steady::time_point from) {
            return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count();
          };
          // §VR-HOLD-STALE：記著上一次有未回應的對話框，且送出啟動後 20 秒內完全沒有反應，才重啟 Steam 用戶端並重送一次
          if (watch.on && g_abandoned_dialog) {
            const int64_t cur_ms = now_ms();
            if (!::vr::hold_stale::is_memory_fresh(g_abandoned_dialog->at_ms, cur_ms)) {
              g_abandoned_dialog.reset();
            } else {
              ::vr::hold_stale::restart_check_t rc;
              rc.has_abandoned_dialog = true;
              rc.elapsed_ms = ms_since(t0);
              rc.memory_age_ms = cur_ms - g_abandoned_dialog->at_ms;
              // 先以暫定值做輕量預判，滿門檻才去查行程與登錄檔
              rc.same_steam_instance = true;
              rc.other_game_running = false;
              rc.steam_event_seen = watch.app_seen || !seen_dialog.empty() || (watch.det && watch.det->steam_busy());
              rc.game_or_runtime_seen = game_seen || connected;
              rc.already_restarted = steam_restarted || stale_other_game_blocked;
              if (::vr::hold_stale::should_restart_steam(rc)) {
                // 重啟前最後再掃一次遊戲行程（不呼叫 watch.flush()，避免吃掉未餵給 detector 的 log 行）
                const auto late_procs = wvr::find_game_processes(install_dir);
                if (!late_procs.empty()) {
                  running_now = true;
                  if (!game_main_t0) {
                    game_main_t0 = now;
                  }
                  game_seen = true;
                  gone_since.reset();
                  g_abandoned_dialog.reset();
                  BOOST_LOG(info) << "[VIPLE-VR-ORCH] game processes appeared after " << ms_since(t0) << " ms: " << wvr::describe_procs(late_procs);
                } else {
                  const std::string prev_task = g_abandoned_dialog->task;
                  const auto cur_steam = platform::steam_process_identity();
                  rc.same_steam_instance = ::vr::hold_stale::is_same_steam_instance(
                    g_abandoned_dialog->steam_pid,
                    g_abandoned_dialog->steam_start_id,
                    cur_steam.pid,
                    cur_steam.start_id
                  );
                  if (!rc.same_steam_instance) {
                    g_abandoned_dialog.reset();
                    BOOST_LOG(info) << "[VIPLE-VR-HOLD] the Steam client was restarted since the unanswered dialog (" << prev_task
                                    << ") - nothing to recover";
                  } else {
                    uint32_t running_app = platform::steam_running_app_id();
                    if (running_app == 0) {
                      running_app = platform::steam_any_game_running();  // RunningAppID 會跳走，再逐一看一次
                    }
                    rc.other_game_running = running_app != 0;
                    if (rc.other_game_running) {
                      stale_other_game_blocked = true;
                      BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam is not reacting but another game (appid=" << running_app
                                      << ") is running on the host - not restarting Steam";
                    }
                  }
                  if (::vr::hold_stale::should_restart_steam(rc)) {
                    g_abandoned_dialog.reset();
                    steam_restarted = true;
                    bool shutdown_sent = false;
                    BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam is not reacting to the launch and an earlier dialog (" << prev_task
                                       << ") was never answered - restarting the Steam client";
                    if (platform::steam_running() && platform::request_steam_shutdown()) {
                      shutdown_sent = true;
                      wait_for(std::chrono::milliseconds(::vr::hold_stale::k_graceful_shutdown_ms), []() {
                        return !platform::steam_running();
                      });
                    }
                    if (stop_requested()) {
                      // 已經送出關閉後才收到 stop，仍先把 Steam 帶回來再跳出，避免留在關閉狀態。
                      // stop 之後 wait_for 會立刻回傳，舊的 steam.exe 多半還在收尾：這時起新的，它只會把命令列交給
                      // 正在退出的舊行程然後自己結束，Steam 最後仍是關著的。所以自己再等一下（最多 5 秒），還在就強制結束。
                      if (shutdown_sent) {
                        const auto dl = steady::now() + 5s;
                        while (steady::now() < dl && (platform::steam_running() || platform::process_running("steamwebhelper.exe"))) {
                          std::this_thread::sleep_for(100ms);
                        }
                        if (platform::steam_running() || platform::process_running("steamwebhelper.exe")) {
                          platform::kill_steam_processes();
                        }
                        const bool restarted = platform::start_steam_silent();
                        BOOST_LOG(info) << "[VIPLE-VR-HOLD] restarted Steam client (started=" << restarted << ")";
                      }
                      break;
                    }
                    if (platform::steam_running() || platform::process_running("steamwebhelper.exe")) {
                      const int killed = platform::kill_steam_processes();
                      if (killed > 0) {
                        shutdown_sent = true;
                      }
                      BOOST_LOG(info) << "[VIPLE-VR-HOLD] force-closed " << killed << " Steam process(es) before restarting";
                      wait_for(5s, []() {
                        return !platform::steam_running() && !platform::process_running("steamwebhelper.exe");
                      });
                    }
                    if (stop_requested()) {
                      if (shutdown_sent) {
                        const bool restarted = platform::start_steam_silent();
                        BOOST_LOG(info) << "[VIPLE-VR-HOLD] restarted Steam client (started=" << restarted << ")";
                      }
                      break;
                    }
                    const bool started = platform::start_steam_silent();
                    BOOST_LOG(info) << "[VIPLE-VR-HOLD] restarted Steam client (started=" << started << ")";
                    if (started) {
                      // 先停 2 秒避免強關後 PID 重用或殘留登錄值被誤判為就緒
                      wait_for(2s, []() {
                        return false;
                      });
                      if (stop_requested()) {
                        break;
                      }
                      const bool ready = wait_for(45s, []() {
                        return platform::steam_active_ready();
                      });
                      if (stop_requested()) {
                        break;
                      }
                      if (!ready) {
                        BOOST_LOG(warning) << "[VIPLE-VR-HOLD] restarted Steam client did not report ready within 45 s - resending launch URL anyway";
                      }
                    }
                    if (!steam_console_log.empty()) {
                      watch.begin(steam_console_log, appid);
                    }
                    const bool relaunched = platform::launch_vr_app(url);
                    launch_sent = relaunched;
                    BOOST_LOG(info) << "[VIPLE-VR-HOLD] resent " << url << " after restarting Steam (ok=" << relaunched << ")";
                    if (!relaunched) {
                      steam_launch_err = "launch " + url + " failed after restarting Steam";
                      break;
                    }
                    t0 = steady::now();
                    wait_t0 = t0;
                    last_scan = {};
                    seen_dialog.clear();
                    gone_since.reset();
                    steamvr_since.reset();
                    game_main_t0.reset();
                    continue;
                  }
                }
              }
            }
          }
          const auto expiry = ::vr::compat::wait_runtime_expiry(ms_since(wait_t0), game_main_t0 ? ms_since(*game_main_t0) : -1, wait_lim);
          if (expiry != ::vr::compat::wait_expiry_e::none) {
            BOOST_LOG(warning) << "[VIPLE-VR-ORCH] wait-runtime limit reached: " << ::vr::compat::wait_expiry_name(expiry)
                               << " sinceLaunchMs=" << ms_since(wait_t0) << " sinceGameMs=" << (game_main_t0 ? ms_since(*game_main_t0) : -1)
                               << " (limits " << wait_lim.after_game_ms << '/' << wait_lim.total_ms << ")";
            break;
          }
        }
        std::unique_lock lk(g_mtx);
        g_cv.wait_for(lk, 200ms);
      }
      log_launch_diag();
      if (shim_fail) {
        g_abandoned_dialog.reset();
        // §VR-COMPAT：OpenComposite 自己放棄（對話框卡住遊戲）或遊戲要它沒有的核心介面：單卡也一樣，記在 runtime
        step("wait-runtime", false, "OpenComposite: " + shim_fail->reason, t0);
        finish("translation layer gave up");
        compat.record("shim", shim_fail->reason, ::vr::compat::step_e::runtime);
        return fail_compat(VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE, shim_fail->reason, false, true);
      }
      if (!connected && stop_requested()) {
        // client 因 host 開出 SteamVR 而先送 stop：不需等滿 3 秒穩定期，仍記相容失敗並收掉遊戲帶起的 SteamVR
        if (!game_seen && !steamvr_before_launch && wvr::steamvr_running()) {
          game_seen = !wvr::find_game_processes(install_dir).empty();
        }
        if (!steamvr_before_launch && (started_steamvr || (game_seen && wvr::steamvr_running()))) {
          const std::string why = "the game started SteamVR on the host instead of connecting to the VipleStream runtime";
          step("wait-runtime", false, "stop requested while waiting (" + why + ")", t0);
          finish("stopped while waiting (game started SteamVR)");
          quit_game_steamvr();
          // 還沒接上 runtime 就走掉了，跟 game_exited 是同一種（「啟用」也要擋下一場，不然每次都在主機開出 SteamVR）
          const auto route = ::vr::compat::route_compat_failure(compat.effective(), "game_exited");
          compat.record("game_exited", why, route.record_step);
          return {};
        }
        if (!game_seen && !seen_dialog.empty()) {
          // §VR-HOLD-STALE：等對話框期間被停止，舊對話框可能仍留在主機桌面
          record_abandoned_dialog(seen_dialog, appid);
        }
        const bool update_stopped = watch.update_waiting();
        if (update_stopped) {
          watch.stop_update_wait();
          BOOST_LOG(info) << "[VIPLE-VR-HOLD] stopped while the game was updating (appid=" << appid << ")";
        }
        step("wait-runtime", false, update_stopped ? "stop requested while waiting for the game update" : "stop requested while waiting", t0);
        finish(update_stopped ? "stopped while waiting for the game update" : "stopped while waiting");
        return {};
      }
      if (!connected && !steam_launch_err.empty()) {
        const std::string why = "Steam failed to launch the game: " + steam_launch_err;
        step("wait-runtime", false, why, t0);
        finish("steam launch failed");
        return fail(steam_launch_fail_code(steam_launch_err), why);
      }
      if (!connected && started_steamvr) {
        const std::string why = "the game started SteamVR on the host instead of connecting to the VipleStream runtime";
        step("wait-runtime", false, why, t0);
        finish("game started SteamVR");
        quit_game_steamvr();
        const auto route = ::vr::compat::route_compat_failure(compat.effective(), "game_exited");  // 同上
        compat.record("game_exited", why, route.record_step);
        return fail_compat(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, why, route.relaunch_one_gpu, false);
      }
      if (!connected) {
        // 卡在 OpenComposite 的對話框、或走了別的 runtime 的遊戲，finish 會照安裝目錄把它結束
        const wrt::wait_fail_e f = wrt::classify_wait_failure(game_seen, running_now);
        const bool dialog_abandoned = f == wrt::wait_fail_e::host_action_required && !seen_dialog.empty();
        if (dialog_abandoned) {
          // §VR-HOLD-STALE：記下這次放棄的對話框，下次啟動若 Steam 20 秒內無反應就重啟 Steam 一次
          record_abandoned_dialog(seen_dialog, appid);
        }
        const std::string base_why = dialog_abandoned ? ("Steam is waiting for the user on the host (" + seen_dialog + ")") : std::string(wrt::wait_failure_name(f));
        step("wait-runtime", false, std::format("{} (seen={} running={})", base_why, game_seen ? 1 : 0, running_now ? 1 : 0), t0);
        finish("runtime never connected");
        const uint16_t code = dialog_abandoned                    ? VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED :
                              f == wrt::wait_fail_e::game_exited  ? VIPLE_VR_STATE_CODE_GAME_CRASHED :
                                                                    VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE;
        // §VR-COMPAT：遊戲起來了卻沒接上（或接上之前就結束）＝這一步的錯；遊戲從沒出現（Steam 等使用者或逾時）不算
        if (::vr::compat::wait_failure_attributable(game_seen, false, true)) {
          std::string why = dxvk_share.hint(base_why);  // §VR-DXVK：Tomb Raider 那種開不了共用貼圖就自己結束的，原因裡寫出來
          if (!compat.shim.unknown_list().empty()) {
            why += " (OpenComposite lacks " + compat.shim.unknown_list() + ")";
          }
          const char *chk = f == wrt::wait_fail_e::game_exited ? "game_exited" : "hello_timeout";
          const auto route = ::vr::compat::route_compat_failure(compat.effective(), chk);
          compat.record(chk, why, route.record_step);
          return fail_compat(code, why, route.relaunch_one_gpu, false);
        }
        return fail(code, base_why);
      }
      step("wait-runtime", true, std::format("runtime pid={}", runtime_pid), t0);

      // 5 ACTIVE：這一場遊戲的 runtime 連線與遊戲行程連續 3 秒都不在＝遊戲結束，正常收這一場
      set_state(state_e::active);
      compat.active();
      // §VR-DUAL-AUTO：這一場開始收集（量測點在 compat.tick()，收場由 guard 存）；方式跟這一次嘗試實際放了什麼一致
      if (appid != 0 && render.w > 0 && render.h > 0) {
        const ::vr::dualgpu::way_e collect_way = encode_offload ? ::vr::dualgpu::way_e::offload :
                                                  compat.dual_layer ? ::vr::dualgpu::way_e::split : ::vr::dualgpu::way_e::one;
        compat.begin_dual_collect(collect_way, dual_auto_fingerprint(compat.buildid, job.neg.params),
                                  job.neg.params.dual_gpu == dual_gpu_req_e::on,
                                  static_cast<uint64_t>(render.w) * static_cast<uint64_t>(render.h));
      }
      struct dual_collect_guard_t {
        compat_track_t &track;
        ~dual_collect_guard_t() {
          track.finish_dual_collect();
        }
      } dual_guard {compat};
      bool game_gone = false;
      int empty_scans = 0;
      auto last_active_scan = steady::now();
      // §VR-WIN-DUAL（同 run_linux_session 的 §VR-DUALGPU B5）：一卡一眼的退路。layer 中途停分眼（畫面不斷）只記失敗紀錄並通知
      // 頭盔；第二張卡出錯（Xid、第二條擷取連線 2 秒沒有幀）記失敗紀錄、結束這一次嘗試。
      // §VR-COMPAT（2026-12-09，取代 12-06「不自動以單卡重開」）：第二張卡出錯時 run_with_ladder 在同一次啟動裡拿掉 layer、
      // 以單卡重開遊戲；接上之後一直沒有幀、全黑也結束這一次（下一場走 SteamVR）。紀錄改進相容性紀錄（vr_compat_state.json）
      const auto active_t0 = steady::now();
      const ::vr::dualgpu::dev_fault_t fault = ::vr::dualgpu::parse_dev_fault(config::vr.dual_gpu_dev_fault);
      lvr::xid_watch_t xid_watch;
      lvr::temp_watch_t temp_watch;
      steady::time_point thermal_read_at {};  // §VR-THERMAL-POLL：上一次讀第二張卡溫度的時間
      bool thermal_log_on = false;            // §VR-THERMAL-POLL：這一場有沒有在讀（設定打開而且 NVML 可用）
      uint64_t degraded_seen = 0;
      std::string gpu_failure;
      bool relaunch_ready_signaled = (opts.index == 0);
      // §DUAL-BFAIL：第二張卡的 Xid 不馬上收場。layer 發現第二張卡壞了會當場改由第一張卡畫兩眼（畫面不斷），收到它的 DualDegraded
      // 就照中途停分眼處理、場次照走；6 秒（layer 判斷卡住 3 秒＋重連與開編碼器）還沒有回報才結束這一次、改一張卡重開
      std::string xid_pending;
      steady::time_point xid_at {};
      std::optional<::vr::compat::verdict_t> compat_fail;
      dual_side_tasks_t dual_tasks;  // stopcmd 注入、兩眼不一致時要求核對、狀態面板的分工比例與右眼提示
      if (dual) {
        lvr::reset_capture_frames();  // 上一場留下的時刻不算
        std::string why;
        const bool watching = xid_watch.start(2, &why);
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] Xid watch " << (watching ? "on: " : "off: ") << why
                        << (watching ? "" : " - relying on the capture stall check only");
        // §VR-THERMAL-POLL：預設不讀（讀取本身會讓第二張卡卡頓，結果又只拿來寫 log）
        thermal_log_on = config::vr.dual_thermal_log && temp_watch.start();
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] GPU temperature watch "
                        << (thermal_log_on ? "on (every 10 s)" : (config::vr.dual_thermal_log ? "off (NVML unavailable)" : "off (vr_dual_thermal_log is disabled)"));
        if (fault.kind == ::vr::dualgpu::dev_fault_t::kind_e::gpu) {
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development fault injection: simulated Xid on the second GPU after " << fault.after_s << " s";
        }
      }
      while (!stop_requested()) {
        {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        }
        if (!relaunch_ready_signaled && lvr::capture_any_frame_age_ms() >= 0) {
          // §VR-RATE-AUTO：相容性退回重啟的新擷取已有第一張遊戲幀，解除重啟中狀態並通知 stream.cpp 回全速重評
          relaunch_ready_signaled = true;
          g_relaunching.store(false, std::memory_order_release);
          g_relaunch_completed_seq.fetch_add(1, std::memory_order_release);
        }
#ifdef _WIN32
        g_display_probe.sample("active", true);  // §LD-011：每 10 秒看一次，有變才印
#endif
        if (dual) {
          lvr::layer_degraded_t ld;
          if (const uint64_t n = lvr::ipc_layer_degraded(&ld); n > degraded_seen) {
            degraded_seen = n;
            compat.note_dual_degraded(std::string("layer stopped splitting the eyes: ") + viple_vr_ipc::degrade_reason_name(ld.reason) + (ld.detail.empty() ? "" : " (" + ld.detail + ")"), ld.reason);
            push_dual_notice((uint8_t) (ld.reason & 0xffu));
            ::vr::rscale::pause_runtime_session("both eyes moved to one GPU");  // §VR-RSCALE-RT：之後的負載不代表一卡一眼
            if (!xid_pending.empty()) {
              BOOST_LOG(info) << "[VIPLE-VR-DUAL] after " << xid_pending << " the layer moved both eyes to the first GPU - keeping the session";
              xid_pending.clear();
            }
          }
          dual_tasks.tick(fault, active_t0, compat.running_dual_layer());
          lvr::xid_event_t xe;
          while (gpu_failure.empty() && xid_pending.empty() && xid_watch.poll(&xe)) {
            xid_pending = xid_failure_detail(xe);  // §XID-ATTRIB：第一張卡的 Xid 不算這一場的 second_gpu 失敗
            if (!xid_pending.empty()) {
              xid_at = steady::now();
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] " << xid_pending << " on the second GPU - waiting up to 6 s for the layer to move both eyes to the first GPU";
            }
          }
          if (gpu_failure.empty() && !xid_pending.empty() && steady::now() - xid_at >= 6s) {
            gpu_failure = xid_pending + " (the layer did not take over within 6 s)";
          }
          if (gpu_failure.empty()) {
            encoder_failure_ends(::vr::compat::attempt_phase_e::active, false, &gpu_failure);  // 第二張卡的編碼器開不起來：串流先由第一張卡撐著，這裡改一張卡重開
          }
          if (gpu_failure.empty() && fault.kind == ::vr::dualgpu::dev_fault_t::kind_e::gpu && steady::now() - active_t0 >= std::chrono::seconds(fault.after_s)) {
            gpu_failure = "simulated Xid on GPU 1 (development fault injection)";
          }
          if (!gpu_failure.empty()) {
            break;
          }
        }
        if (steady::now() - last_active_scan < 1s) {
          continue;
        }
        last_active_scan = steady::now();
        const bool runtime_live = lvr::ipc_live_runtimes() > 0;
        const bool alive = runtime_live || !wvr::find_game_processes(install_dir).empty();
        if (alive) {
          empty_scans = 0;
          // 後備訊號：遊戲活著，第二條擷取連線已經穩定送了一陣子、卻 2 秒沒有新的幀，而第一條還在送
          // （Xid 事件收不到時也抓得到第二張卡卡住；兩條一起停由 compat.tick() 的停幀判斷處理）
          // 沒有人在串流時兩條都停（watched_age 回 -1，不判）
          const int64_t age = compat.running_dual_layer() ? ::vr::compat::watched_age(lvr::capture_frame_age_ms(1), compat.watched_ms) : -1;
          if (compat.running_dual_layer() &&
              ::vr::dualgpu::capture_stalled(true, age, lvr::capture_streamed_ms(1), ::vr::compat::watched_age(lvr::capture_frame_age_ms(0), compat.watched_ms))) {
            gpu_failure = "the second capture connection had no frames for " + std::to_string(age) + " ms while the game was running";
            break;
          }
        } else if (++empty_scans >= 3) {
          game_gone = true;
          break;
        }
        std::optional<lvr::gpu_thermal_reading_t> eye1_thermal;
        // §VR-THERMAL-POLL（2026-12-21）：預設不讀（vr_dual_thermal_log）；打開時每 10 秒讀一次，不要每一輪（約 1 秒）都讀。
        // Windows 主機實測：NVML 讀第二張卡的溫度與降頻旗標會讓那張卡正在畫的那一張多花約 10 ms（14～17 ms，平常 4～5 ms），
        // 間隔剛好是這個迴圈的週期（1.03 秒），第一張卡沒被問所以沒有；每秒讀時 100 秒有 18 張，10 秒讀一次剩 1 張。
        // 過熱的判定看的是「連續 10 秒」，10 秒讀一次照樣判得出來，只是晚一點
        if (thermal_log_on && compat.running_dual_layer() && (thermal_read_at.time_since_epoch().count() == 0 || steady::now() - thermal_read_at >= std::chrono::seconds(10))) {
          thermal_read_at = steady::now();
          uint8_t uuid[16] {};
          const bool have_uuid = lvr::capture_second_gpu_uuid(uuid);
          eye1_thermal = temp_watch.read_second_gpu(have_uuid ? uuid : nullptr);
        }
        // §VR-COMPAT：接上之後的健康檢查（第一張幀、全黑、停幀、layer 有沒有分眼、OpenComposite 放棄）
        if (const ::vr::compat::verdict_t v = compat.tick(alive, eye1_thermal); v.kind == ::vr::compat::verdict_e::failed && v.end_session) {
          compat_fail = v;
          break;
        }
        if (auto v = dxvk_share.tick(compat, client_on_dual)) {
          compat_fail = std::move(v);
          break;
        }
      }
      temp_watch.stop();
      xid_watch.stop();
      if (!gpu_failure.empty()) {
        BOOST_LOG(error) << "[VIPLE-VR-DUAL] one GPU per eye failed on the second GPU: " << gpu_failure << " - ending this attempt";
        const attempt_result_t failed = fail_second_gpu(compat, gpu_failure, fail_compat);  // 先記紀錄再收場：收場可能卡在驅動裡
        finish("second GPU failed");
        return failed;
      }
      if (compat_fail) {
        BOOST_LOG(error) << "[VIPLE-VR-COMPAT] " << compat_fail->check << ": " << compat_fail->reason << " - ending this attempt";
        finish("health check failed");
        // 一卡一眼那一次的錯（轉換層除外）同一次啟動裡可以退單卡再試；單卡的錯下一場換 SteamVR（紀錄擋得住時，見 run_with_ladder）
        const bool shim = compat_fail->check == "shim";
        const auto route = ::vr::compat::route_compat_failure(compat.effective(), compat_fail->check);
        const uint16_t code = shim                   ? VIPLE_VR_STATE_CODE_COMPAT_NEXT_MODE :
                              route.relaunch_one_gpu ? VIPLE_VR_STATE_CODE_DUAL_GPU_FAILED :
                                                       VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE;
        attempt_result_t failed = fail_compat(code, compat_fail->reason, route.relaunch_one_gpu, shim);
        failed.notice = ::vr::compat::relaunch_notice_reason(compat_fail->check, compat_fail->stall_side);
        return failed;
      }
      const auto early_exit = ::vr::compat::judge_early_exit(game_gone, compat.healthy, stop_requested());
      if (early_exit.kind == ::vr::compat::verdict_e::failed) {
        BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << early_exit.check << " appid=" << appid << ": " << early_exit.reason << " - ending this attempt";
        const auto route = ::vr::compat::route_compat_failure(compat.effective(), early_exit.check);
        compat.record(early_exit.check, early_exit.reason, route.record_step);
        finish("game exited early");
        return fail_compat(VIPLE_VR_STATE_CODE_GAME_CRASHED, early_exit.reason, route.relaunch_one_gpu, false);
      }
      if (game_gone) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=game-exited result=ok reason=no runtime connection or process of appid=" << appid << " left - ending the session";
      }
      finish(game_gone ? "game exited" : "session stopped");
      dxvk_share.after_finish(compat, client_on_dual);  // §VR-DXVK：最後一次讀才看到的，只記紀錄（下一場再換）
      return {};
    }

    void run_windows_runtime_session(const job_t &job, outcome_tracker_t &outcome) {
      run_with_ladder(job, false, outcome, [](const job_t &j, const attempt_opts_t &o, outcome_tracker_t &out) {
        return windows_runtime_attempt(j, o, out);
      });
    }
#endif

#if defined(__linux__)
    /// §VR-GUARD：標記檔放 server 的設定目錄；家目錄設定檔照使用者的 XDG 路徑
    platf::linux_vr::guard_paths_t linux_guard_paths() {
      return platf::linux_vr::guard_paths_t::from_env(platf::appdata());
    }

    /// §VR-GUARD-IDLE-STEAMVR：Linux guard 切換結果
    enum class linux_guard_e : uint8_t {
      switched,  ///< 已切換（收場要還原）
      not_switched,  ///< 沒切換，但可以繼續（例如開發建置沒有 runtime 檔、或跑著 Monado／WiVRn）
      other_hmd_active,  ///< 另一台頭盔正在使用 SteamVR（不可繼續，立刻失敗）
      stopped,  ///< 等待期間收到停止要求
    };

    /// §VR-GUARD：server 安裝附的 runtime／xrizer（一卡一眼場次再加 layer；Steam 遊戲再關 overlay）部署到家目錄，切換設定檔，
    /// Steam 開的遊戲就會用上。安裝裡沒有這些檔（舊的安裝包、開發建置）時什麼都不改。
    linux_guard_e linux_guard_switch(const platf::linux_vr::ipc_session_t &ipc, bool want_layer, std::string *who_out = nullptr) {
      std::string why;
      const std::filesystem::path assets = platf::linux_vr::find_vr_assets(platf::linux_vr::server_exe_dir(), &why);
      if (assets.empty()) {
        BOOST_LOG(info) << "[VIPLE-VR-GUARD] no VR runtime package beside the server (" << why
                        << "); games started by Steam will not reach this session";
        return linux_guard_e::not_switched;
      }
      auto rt = platf::linux_vr::other_vr_runtime_status();
      if (rt.kind == platf::linux_vr::other_runtime_kind_e::steamvr_idle) {
        // §VR-GUARD-IDLE-STEAMVR：vrserver／vrmonitor 剛起來未滿 20 秒可能還在啟動、頭盔還沒接上 → 先等滿 20 秒再判
        const int64_t initial_age = platf::linux_vr::steamvr_idle_age_ms(rt.procs);
        if (initial_age >= 0 && initial_age < 20000) {
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] SteamVR started recently (" << initial_age
                          << " ms ago) without vrcompositor yet - waiting up to 20 s to see if a headset connects";
          const auto settle_deadline = steady::now() + 25s;
          while (steady::now() < settle_deadline) {
            if (stop_requested()) {
              return linux_guard_e::stopped;
            }
            wait_for(500ms, []() {
              return false;
            });
            if (stop_requested()) {
              return linux_guard_e::stopped;
            }
            rt = platf::linux_vr::other_vr_runtime_status();
            if (rt.kind != platf::linux_vr::other_runtime_kind_e::steamvr_idle) {
              break;
            }
            const int64_t age = platf::linux_vr::steamvr_idle_age_ms(rt.procs);
            if (age < 0 || age >= 20000) {
              break;
            }
          }
        }
      }
      if (rt.kind == platf::linux_vr::other_runtime_kind_e::steamvr_idle) {
        // 關之前再連看 3 秒：只看一眼的話，合成器剛好在重啟（頭盔重新接上、合成器當掉後 SteamVR 把它帶回來）的那一下
        // 會被當成「沒有頭盔」。這 3 秒內合成器出現就照「有頭盔在用」處理，SteamVR 自己關掉了就直接往下走
        const auto recheck_deadline = steady::now() + 3s;
        while (rt.kind == platf::linux_vr::other_runtime_kind_e::steamvr_idle && steady::now() < recheck_deadline) {
          if (stop_requested()) {
            return linux_guard_e::stopped;
          }
          wait_for(500ms, []() {
            return false;
          });
          if (stop_requested()) {
            return linux_guard_e::stopped;
          }
          rt = platf::linux_vr::other_vr_runtime_status();
        }
      }
      if (rt.kind == platf::linux_vr::other_runtime_kind_e::steamvr_idle) {
        int64_t close_ms = 0;
        std::string close_who;
        if (platf::linux_vr::close_idle_steamvr(&close_ms, &close_who, []() {
              return stop_requested();
            })) {
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] SteamVR was open on this computer without a headset - closed it to start this session (ms="
                          << close_ms << ")";
          rt = platf::linux_vr::other_vr_runtime_status();
        } else {
          if (stop_requested()) {
            return linux_guard_e::stopped;
          }
          // 關不掉（或關閉期間 vrcompositor 冒出來了）：當成有頭盔正在使用 SteamVR
          rt.kind = platf::linux_vr::other_runtime_kind_e::steamvr_in_use;
          if (!close_who.empty()) {
            rt.who = close_who;
          }
        }
      }
      if (rt.kind == platf::linux_vr::other_runtime_kind_e::steamvr_in_use) {
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] another headset is using SteamVR (" << rt.who
                           << "); not switching the OpenXR/OpenVR settings and aborting this launch";
        if (who_out) {
          *who_out = rt.who;
        }
        return linux_guard_e::other_hmd_active;
      }
      if (rt.kind == platf::linux_vr::other_runtime_kind_e::other) {
        // 使用者自己的 Monado／WiVRn 正在用：不搶它的設定檔（維持不致命）
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] another VR runtime is running (" << rt.who
                           << "); not switching the OpenXR/OpenVR settings - games started by Steam will use that runtime";
        return linux_guard_e::not_switched;
      }
      const platf::linux_vr::guard_paths_t paths = linux_guard_paths();
      platf::linux_vr::guard_targets_t t;
      std::string err;
#ifdef PROJECT_VERSION
      const std::string version = PROJECT_VERSION;
#else
      const std::string version;
#endif
      if (!platf::linux_vr::deploy_vr_assets(assets, paths.data_home / "viplestream" / "vr", version, want_layer, &t, &err)) {
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] deploy from " << assets.string() << " failed: " << err;
        return linux_guard_e::not_switched;
      }
      t.steam_appid = ipc.steam_appid;
      t.steam_overlay_off = true;  // §VR-OVERLAY-OFF：Steam 開的遊戲（appid≠0）在場次期間不載 Steam overlay 的 Vulkan layer
      const platf::linux_vr::guard_result_t r = platf::linux_vr::guard_switch(paths, t);
      BOOST_LOG(info) << "[VIPLE-VR-GUARD] switch " << (r.ok ? "ok" : "failed: " + r.error) << " (runtime " << t.runtime_so.string()
                      << ", layer " << (t.layer_so.empty() ? std::string("none") : t.layer_so.string()) << ", appid " << t.steam_appid << ")";
      return r.ok ? linux_guard_e::switched : linux_guard_e::not_switched;
    }

    /**
     * @brief §VR-LINUX-GAME：Linux 的一場 VR（取代原本「停在 ACTIVE 等 stop」的短路）。
     *
     * PRECHECK（有圖形工作階段、找得到 steam）→ GUARD（部署＋切換設定檔）→ ARM（控制 socket）→
     * LAUNCH_APP（`steam steam://rungameid/<appid>`，接著等遊戲裡的 runtime 送 Hello，上限是遊戲本體出現後 90 秒、總共 180 秒（§VR-WAIT-BUDGET））→ ACTIVE（遊戲行程
     * 全部消失＝這一場結束）→ 收場（結束遊戲行程，都消失後才還原設定檔）。
     * 沒有 Steam appid 的 app（"Linux VR Capture"）不開遊戲：直接 ACTIVE 等 stop，和原本一樣。
     * 遊戲一律由 Steam 開（雲端存檔、遊玩時數、DRM 照常；§VR-OVERLAY-OFF：場次期間不載 Steam overlay 的 Vulkan layer），
     * server 不直接跑 Proton。
     * §VR-COMPAT（docs/specs/vr_compat_ladder.md）：這是一次嘗試（run_with_ladder 呼叫），失敗回 attempt_result_t；
     * opts.no_layer＝一卡一眼的串流照舊、但不放 layer（同一次啟動裡退單卡）。
     */
    attempt_result_t linux_attempt(const job_t &job, const attempt_opts_t &opts, outcome_tracker_t &outcome) {
      namespace lvr = platf::linux_vr;
      const bool encode_offload = job.neg.encode_offload;
      const bool layer_dual = job.neg.dual_eye && !opts.no_layer && !encode_offload;
      outcome.healthy = false;
      outcome.failed = false;
      outcome.data.streamed_sec = 0;
      outcome.data.mean_fps.reset();
      outcome.data.split_permille.reset();
      if (opts.index > 0) {
        outcome.fell_back = true;
      }
      outcome.data.final = layer_dual ? ::vr::compat::step_e::dual : ::vr::compat::step_e::runtime;
      outcome.data.shim = ::vr::compat::shim_e::xrizer;
      // 這一次嘗試裡的「失敗」只回結果，STATE ERROR 由 run_with_ladder 在最後送（遮住外層的 fail()）
      auto fail = [](uint16_t code, const std::string &why) {
        attempt_result_t r;
        r.failed = true;
        r.code = code;
        r.why = why;
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] attempt failed code=" << code << " reason=" << why;
        return r;
      };
      auto fail_compat = [&](uint16_t code, const std::string &why, bool dual_only, bool shim) {
        attempt_result_t r = fail(code, why);
        r.compat = true;
        r.dual_only = dual_only;
        r.shim = shim;
        return r;
      };
      const uint32_t appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
      const bool launch = appid != 0;
      auto t0 = steady::now();
      hold_scope_t hold_scope;  // §VR-HOST-ACTION
      set_state(state_e::precheck);
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] linux session app=\"" << job.app.name << "\" appid=" << appid
                      << (launch ? " - Steam starts the game" : " - no game to start, holding ACTIVE until stop")
                      << (opts.index > 0 ? " (attempt " + std::to_string(opts.index + 1) + (opts.no_layer ? ", one GPU without the layer)" : ")") : std::string());

      // 1 PRECHECK（只有要開遊戲時才有東西要查）
      std::filesystem::path steam_exe;
      bool pre_running = false;
      std::vector<lvr::game_proc_t> pre_running_procs;  // §REVIEW-1213 M24：開場前就在跑的（收場不替使用者關）
      if (launch) {
        const char *wl = std::getenv("WAYLAND_DISPLAY");
        const char *dpy = std::getenv("DISPLAY");
        if (!lvr::has_graphical_session(wl, dpy)) {
          // Steam 開的遊戲要畫在使用者的桌面上：只開機沒登入、或 server 不是從圖形工作階段帶起來的
          step("precheck", false, "no graphical session (WAYLAND_DISPLAY and DISPLAY are unset for the server)", t0);
          return fail(VIPLE_VR_STATE_CODE_NO_USER_SESSION, "no graphical session");
        }
        steam_exe = lvr::find_in_path("steam", std::getenv("PATH"));
        if (steam_exe.empty()) {
          step("precheck", false, "steam executable not found in PATH", t0);
          return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "steam executable not found in PATH");
        }
        const auto already = lvr::find_game_processes(appid);
        pre_running = !already.empty();
        pre_running_procs = already;
        step("precheck", true,
             std::format("steam={} session={} game_running={}", steam_exe.string(), (wl && *wl) ? "wayland" : "x11",
                         pre_running ? lvr::describe_procs(already) : std::string("no")),
             t0);
      }

      // 2 GUARD：這一場的參數經 abstract 控制 socket 下發給遊戲裡的 runtime／layer（Steam 容器裡看不到 runtime.conf）
      lvr::ipc_session_t ipc;
      const auto render = begin_runtime_render(job, job.neg.dual_eye && opts.no_layer);  // §VR-RSCALE-RT：比例與分塊都在這裡決定
      ipc.eye_width = (uint32_t) std::max(render.w, 0);
      ipc.eye_height = (uint32_t) std::max(render.h, 0);
      ipc.hz_milli = (uint32_t) std::max(job.neg.params.hz, 0) * 1000u;
      // 一卡一眼：協商成兩眼各一段位元流時，layer（載入了的話）分眼並各自擷取
      ipc.layer_mode = job.neg.dual_eye ? viple_vr_ipc::LayerMode::Dual : viple_vr_ipc::LayerMode::Off;
      ipc.layer_capture = job.neg.dual_eye;
      ipc.wait_capture = config::vr.wait_capture_fence;  // §VR-CAP-WAIT
      // §VR-DUALGPU：layer 只認這一場的遊戲；設定照 vr_dualgpu_profiles.h（沒有已知設定的遊戲用試用設定）
      // §VR-COMPAT：同一次啟動裡退單卡（opts.no_layer）＝沒有設定、不部署 layer，runtime 自己擷取並排
      ipc.steam_appid = appid;
      if (layer_dual) {
        const ::vr::dualgpu::selected_profile_t sel = ::vr::dualgpu::select_layer_profile(ipc.steam_appid, false);
        ipc.layer_profile = sel.layer_profile;
        // §VR-DUALGPU B5 開發用：layer 端的故障注入（中途停分眼／停送擷取幀）
        const ::vr::dualgpu::dev_fault_t fault = ::vr::dualgpu::parse_dev_fault(config::vr.dual_gpu_dev_fault);
        if (!ipc.layer_profile.empty()) {
          if (const std::string line = ::vr::dualgpu::dev_fault_layer_line(fault); !line.empty()) {
            ipc.layer_profile += line;
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development fault injection for the layer: " << config::vr.dual_gpu_dev_fault;
          }
        }
        if (!ipc.layer_profile.empty()) {
          if (const std::string extra = platf::linux_vr::dual_test_layer_extra(); !extra.empty()) {
            ipc.layer_profile += extra;
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development override from dual-test.conf appended to the layer profile (" << extra.size() << " bytes)";
          }
        }
        ipc.layer_profile += ::vr::dualgpu::eye_px_layer_line(ipc.layer_profile, ipc.eye_width, ipc.eye_height, viple_vr_ipc::kLayerProfileMax);  // §DUAL-RING-EARLY
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] layer profile for appid=" << ipc.steam_appid << ": "
                        << (!sel.description.empty() ? sel.description :
                                                       std::string("no layer profile for this game"));
      }
      set_state(state_e::guard);
      t0 = steady::now();
      std::string other_hmd_who;
      const linux_guard_e guard_res = linux_guard_switch(ipc, layer_dual && !ipc.layer_profile.empty(), &other_hmd_who);
      if (guard_res == linux_guard_e::stopped) {  // 還沒切換。切換成功之後才收到停止的話照舊往下走，由 finish() 還原
        step("guard", false, "stopped while checking VR runtime", t0);
        return {};
      }
      if (guard_res == linux_guard_e::other_hmd_active) {
        const std::string why = "another headset is using SteamVR (" + (other_hmd_who.empty() ? std::string("vrcompositor") : other_hmd_who) + ")";
        step("guard", false, why, t0);
        // §VR-GUARD-IDLE-STEAMVR：不是相容性失敗，不寫相容紀錄、不退階、也不去開遊戲
        return fail(VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE, why);
      }
      const bool guarded = guard_res == linux_guard_e::switched;
      // 沒切換不致命（開發建置沒有 runtime 安裝、或跑著 Monado／WiVRn）；等不到 runtime 時才用它判斷原因
      step("guard", guarded, guarded ? ""s : "settings not switched (see [VIPLE-VR-GUARD])"s, t0);

      // §VR-COMPAT：這一次算哪一步；開場前的介面掃描（這個 build 第一次開時讀遊戲檔案）。Linux 的 runtime 是最底一步：
      // 掃到轉換層缺核心介面也照開（只記 log），開了之後 xrizer 的 log 會在幾秒內證實
      compat_track_t compat;
      if (launch) {
        const ::vr::compat::app_info_t ai = ::vr::compat::app_info(appid, {});
        compat.begin(job, appid, true, layer_dual && !ipc.layer_profile.empty(), ai.buildid, &outcome);
        std::string assets_why;
        if (const auto assets = lvr::find_vr_assets(lvr::server_exe_dir(), &assets_why); !assets.empty()) {
          compat.scan_blocks(ai.install_dir, assets / lvr::kVrXrizerClient, nullptr);
        }
      }

      // 3 ARM
      set_state(state_e::arm);
      t0 = steady::now();
      lvr::ipc_arm(ipc);
      const bool armed = lvr::ipc_armed();
      step("arm", armed, armed ? ""s : "control socket not available"s, t0);
      lvr::set_tracking_open(true);

      host_watch_t watch;
      bool launch_sent = false;
      uint64_t leftover_seq = 0;  // §VR-LAUNCH-LEFTOVER：送出啟動時這款遊戲的啟動序號（收場時變了就不登記）
      int launches_sent = 0;  // 這一場自己送出幾次啟動（含補送與接受授權後的重送）
      bool game_connected = false;
      bool prev_running_at_launch = false;  // §VR-RELAUNCH-DIAG：送出前 content_log 還標著上一場 App Running
      // 收場：先結束遊戲行程（Proton 只在啟動時讀設定檔，但下一個從 Steam 開的遊戲會讀；遊戲都走了才還原），再 disarm、還原
      auto finish = [&](const char *why) {
        if (launch) {
          const int64_t streamed_ms = lvr::capture_any_streamed_ms();
          outcome.data.streamed_sec = streamed_ms > 0 ? streamed_ms / 1000 : 0;
          const auto pushed = lvr::capture_pushed_stats();
          outcome.data.mean_fps = ::vr::compat::compute_mean_fps(pushed.frames, pushed.span_ms);
          if (compat.running_dual_layer()) {
            lvr::layer_split_t ls;
            if (lvr::ipc_layer_split(&ls) > 0) {
              // 並排（SBS）遊戲的分眼算在 one-GPU 那一欄：取兩者大的（12-16 GRIP 實際 73.9% 卻記成 0%）
              outcome.data.split_permille = ::vr::compat::effective_split_permille(ls.split_permille, ls.one_gpu_permille);
            }
          }
          const auto st0 = steady::now();
          // §REVIEW-1213 M24：原本不分誰開的一律結束。使用者先在桌面開著同一款遊戲、再從頭盔要求 VR 時，那一份不會載入我們的
          // runtime，等 90 秒失敗之後順便把使用者正在玩的遊戲關掉（可能丟進度）。開場前就在跑的行程還在的話就不結束。
          bool leave_game = false;
          if (pre_running) {
            const auto now_procs = lvr::find_game_processes(appid);
            if (!lvr::should_stop_game_at_end(pre_running_procs, now_procs)) {
              leave_game = true;
              step("stop-game", true,
                   std::format("{}: appid={} was already running before this session ({}); leaving it", why, appid, lvr::describe_procs(now_procs)), st0);
            }
          }
          if (!leave_game) {
            const auto r = lvr::terminate_game(appid);
            if (r.found == 0) {
              step("stop-game", true, std::format("{}: no processes of appid={} left", why, appid), st0);
            } else {
              step("stop-game", r.remaining.empty(),
                   std::format("{}: found={} sigterm={} sigkill={} remaining={}{}", why, r.found, r.termed, r.killed, r.remaining.size(),
                               r.remaining.empty() ? std::string() : " (" + lvr::describe_procs(r.remaining) + ")"),
                   st0);
            }
          }
        }
        lvr::set_tracking_open(false);
        lvr::ipc_disarm();
        if (guarded) {
          // 結束不了的行程（例：卡在核心裡）不再等：它早就讀過設定檔，留著切換只會讓使用者下一個遊戲跑錯 runtime
          const auto r = lvr::guard_restore(linux_guard_paths());
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] session end: restore " << (r.ok ? "ok" : "incomplete: " + r.error);
        }
        // §VR-LAUNCH-LEFTOVER：我們送出過啟動、遊戲沒接上、Steam 還在準備且收場後沒有行程 → 交給殘留監看執行緒
        if (launch && launch_sent && !game_connected && !pre_running && watch.begun) {
          watch.flush();
          if (watch.track.state() == host_action::launch_state_e::pending && lvr::find_game_processes(appid).empty()) {
            start_leftover_launch(appid, std::move(watch.tail), std::move(watch.track), leftover_seq, launches_sent);
            watch.begun = false;
            watch.end();
          }
        }
      };

      if (launch && !armed) {
        // 同帳號的另一個 server 正在場次中：Steam 開的遊戲會連到它，這一場拿不到畫面
        finish("arm failed");
        return fail(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, "control socket not available (another VipleStream server of this user is in a VR session?)");
      }

      // 4 LAUNCH_APP＋等 runtime
      if (launch) {
        set_state(state_e::launch_app);
        t0 = steady::now();
        if (stop_requested()) {
          finish("stopped before launch");
          return {};
        }
        if (std::string encoder_fail;
            layer_dual && encoder_failure_ends(::vr::compat::attempt_phase_e::before_launch, pre_running, &encoder_fail)) {
          step("launch-app", false, "not sent: " + encoder_fail, t0);
          const attempt_result_t failed = fail_second_gpu(compat, encoder_fail, fail_compat);
          finish("second GPU encoder failed before launch");
          return failed;
        }
        // §VR-HOST-ACTION：送出啟動之前記下 console_log 的結尾，之後只讀這一次啟動寫的行
        if (const auto root = lvr::find_steam_root_from_env(); !root.empty()) {
          const auto logs_dir = root / "logs";
          // §VR-RELAUNCH-DIAG：上一場若還被 content_log 標成 App Running，先等它真正結束再送，避免 Steam 略過新的啟動
          const auto prev = wait_for_previous_steam_run(logs_dir / "content_log.txt", appid, !lvr::find_game_processes(appid).empty());
          prev_running_at_launch = prev.was_running;
          if (prev.outcome == previous_run_outcome_e::stopped) {
            finish("stopped while waiting for the previous run");
            return {};
          }
          t0 = steady::now();
          watch.begin(logs_dir / "console_log.txt", appid);
        } else {
          BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam root not found - dialogs on the host desktop are not detected";
        }
        // §VR-LINUX-LAUNCH-VR（2026-12-08）：先用 `steam://launch/<appid>/VR`（Windows 從 vrmanifest 拿到的就是這種網址）：
        // 遊戲有好幾個啟動選項（SteamVR 模式／Oculus 模式）時 Steam 直接開登記成 VR 的那一個，不跳「要用哪一種模式」的
        // 對話框——12-08 配戴開 The Thrill of the Fight 每次都要切到桌面串流去點。Linux 沒有 steamapps.vrmanifest 可以查
        // 遊戲登記的是哪一種，所以送出後看 Steam 的 console_log：k_launch_vr_wait 內沒有這款遊戲的任何 GameAction、
        // 遊戲行程也沒出現，就照舊補送 rungameid。讀不到 console_log（找不到 Steam 根目錄）時直接用 rungameid。
        const std::string url_plain = "steam://rungameid/" + std::to_string(appid);
        const std::string url = watch.on ? "steam://launch/" + std::to_string(appid) + "/VR" : url_plain;
        bool launch_fallback_pending = watch.on;
        constexpr auto k_launch_vr_wait = 6s;
        compat.shim.begin();  // §VR-COMPAT：送出啟動之前記下 xrizer log 的狀態，之後只看這一次寫的
        leftover_seq = cancel_leftover_launch(job.app.steam_app_id);
        const auto lr = lvr::launch_steam_url(steam_exe, url);
        launch_sent = lr.ok;
        launches_sent += lr.ok ? 1 : 0;
        step("launch-app", lr.ok, std::format("{} via {}: {}", url, lr.how, lr.detail), t0);
        if (!lr.ok) {
          finish("launch failed");
          return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "steam launch failed: " + lr.detail);
        }

        // 上限含 Proton 第一次建前綴（數十秒）。遊戲起來過又全部消失 5 秒＝它沒接上就結束了，不必等滿
        // §VR-WAIT-BUDGET（2026-12-16）：原本固定 90 秒、從送出起算；改成遊戲本體出現之後 90 秒、從送出起算總上限 180 秒
        // （數字與依據在 vr_compat_health.h 的 wait_limits_t）。Linux 掃到的行程最先出現的是 Steam 的啟動外殼，
        // 所以「遊戲本體」＝第一個不是外殼、也不是 Proton／wine 輔助行程的（launch_helper_comm）
        const ::vr::compat::wait_limits_t wait_lim {};
        ::vr::compat::wait_expiry_e wait_expiry = ::vr::compat::wait_expiry_e::none;
        constexpr auto k_exit_grace = 5s;
        t0 = steady::now();
        // 開場前就開著的遊戲（pre_running）：本體早就在了，照舊從送出起算
        std::optional<steady::time_point> game_main_t0 = pre_running ? std::optional<steady::time_point>(t0) : std::nullopt;
        bool connected = false;
        bool game_seen = pre_running;
        bool running_now = pre_running;
        uint32_t runtime_pid = 0;
        steady::time_point last_scan {};
        std::optional<steady::time_point> gone_since;
        // §VR-HOST-ACTION：Steam 在主機桌面等使用者 → HOLD（等的上限改成 10 分鐘，頭盔結束串流也不收）；
        // runtime 接上時還在 HOLD＝ready，等同一個頭盔回來接（start() 叫醒這裡），最多 2 分鐘
        bool holding = false;
        bool hold_ready = false;
        // §VR-HOLD-EARLY：使用者回答完的時刻（之後 k_answer_settle 內沒有下一個對話框就先讓頭盔回 VR 等）；
        // wait_t0＝「沒有在 HOLD」的等待上限從哪裡起算（頭盔提早回來接時重新起算，不然早就超過 90 秒）
        constexpr auto k_answer_settle = 2s;
        constexpr auto k_steam_busy_max = std::chrono::minutes(20);  // §VR-HOLD-AUTOTASK：第一次處理著色器可能好幾分鐘
        // §VR-HOLD-EULA：使用者接受了授權合約、Steam 卻沒有繼續那一次啟動（見 vr_host_action.h 的 is_eula_complete_line）：
        // 接受之後 k_eula_settle 內這款遊戲沒有新的 GameAction、遊戲行程也沒出現，就重送一次啟動（合約已經接受，這次會直接開）。
        // 新的啟動是另一個 ActionID，偵測那邊會把舊的等待結束掉（user_responded），之後照「回答完了」的流程讓頭盔回 VR。
        constexpr auto k_eula_settle = 2s;
        constexpr int k_eula_relaunch_max = 3;  // 一場最多重送幾次（一款遊戲有好幾份合約時每份各一次）
        std::optional<steady::time_point> eula_done_at;
        uint64_t eula_lines_then = 0;
        int eula_relaunches = 0;
        std::optional<steady::time_point> answered_at;
        auto wait_t0 = t0;
        std::optional<::vr::compat::shim_verdict_t> shim_fail;  // §VR-COMPAT
        bool encoder_fail_noted = false;
        std::string steam_launch_err;
        bool update_relaunch_used = false;  // §VR-UPDATE-WAIT：更新完後只重送一次啟動
        std::string seen_dialog;  // §VR-RELAUNCH-DIAG：只給診斷用，不影響 HOLD 判斷
        auto log_launch_diag = [&]() {
          if (!launch_sent || game_connected) {
            return;
          }
          watch.refresh_content();
          steam_relaunch::diag_input_t d;
          d.appid = appid;
          d.elapsed_ms = (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
          d.stopped = stop_requested();
          d.connected = connected;
          d.game_seen = game_seen;
          d.running_now = running_now;
          d.app_seen = watch.app_seen;
          d.app_lines = (int) std::min<uint64_t>(watch.app_lines, 0x7FFFFFFFull);
          d.actions_seen = watch.track.actions_seen();
          d.track_state = (int) watch.track.state();
          d.track_task = watch.track.task();
          d.steam_restarted = watch.track.steam_restarted();
          d.dialog_seen = !seen_dialog.empty();
          d.dialog = seen_dialog;
          d.steam_busy = watch.det && watch.det->steam_busy();
          d.busy = watch.busy_task;
          d.update_waiting = watch.update_waiting();
          d.update_in_progress = watch.update_in_progress();
          d.prev_running_at_launch = prev_running_at_launch;
          d.content_seen = watch.content_seen();
          d.content_app_running = watch.content_app_running();
          d.content_update_pending = watch.content_update_pending();
          d.content_update_running = watch.content_update_running();
          d.content_installed = watch.content_installed();
          BOOST_LOG(info) << steam_relaunch::format_diag(d);
        };
        for (;;) {
          if ((!connected || (holding && !hold_ready)) && lvr::ipc_runtime_hellos(&runtime_pid) > 0) {
            connected = true;
            game_connected = true;
            watch.end();
            if (!holding) {
              break;
            }
            hold_ready = hold_mark_ready();
          }
          if (holding && !hold_ready && answered_at && steady::now() - *answered_at >= k_answer_settle) {
            answered_at.reset();
            hold_ready = hold_mark_answered();
          }
          if (holding) {
            const auto h = hold_tick();
            if (h.attached) {
              if (connected) {
                BOOST_LOG(info) << "[VIPLE-VR-HOLD] attach: the headset came back - continuing with the running game (runtime pid=" << runtime_pid << ")";
                break;
              }
              // §VR-HOLD-EARLY：遊戲還沒接上，頭盔先回來了：像一般的啟動那樣繼續等 runtime（頭盔上是等待畫面）
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] attach: the headset came back while the game is still starting - waiting for the game's runtime";
              // §VR-LAUNCH-LEFTOVER：接回用的那一次 /launch 在 process.cpp 把這款的啟動序號加了一，可是 Steam 手上仍是我們
              // 送的這一次。照目前的號碼重新記（不加一），不然這一場在遊戲接上前結束時會把自己當成被取代、不登記
              leftover_seq = cancel_leftover_launch(job.app.steam_app_id, false);
              holding = false;
              hold_ready = false;
              wait_t0 = steady::now();
            }
            if (h.end != host_action::hold_end_e::none) {
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] " << host_action::end_name(h.end) << " - ending the session like a normal stop";
              step("wait-runtime", false, std::string("hold ") + host_action::end_name(h.end), t0);
              finish(h.end == host_action::hold_end_e::cancelled ? "hold cancelled" : "hold timed out");
              return {};
            }
          }
          if (stop_requested()) {
            break;
          }
          // §VR-COMPAT：xrizer 放棄了、或遊戲要它沒有的核心介面：不必等滿 90 秒（HOLD 中不看：遊戲還沒起來）
          if (!connected && !holding) {
            if (layer_dual) {
              note_encoder_failure_while_waiting(&encoder_fail_noted);
            }
            if (::vr::compat::shim_verdict_t sv; compat.shim.poll(&sv)) {
              shim_fail = sv;
              break;
            }
          }
          for (const auto &ev : watch.poll()) {
            if (ev.kind == host_action::event_t::kind_e::launch_failed) {
              watch.refresh_content();
              // 同一次啟動 Steam 會接連寫 `LaunchApp failed ...` 與 `changed task to Failed`：已在等更新就不重複處理
              if (!watch.update_waiting()) {
                if (!update_relaunch_used && watch.update_in_progress()) {
                  // §VR-UPDATE-WAIT：同一款遊戲正在更新才等，更新完再重送一次；沒有在更新就照舊直接失敗
                  watch.begin_update_wait(now_ms(), std::chrono::duration_cast<std::chrono::milliseconds>(k_steam_busy_max).count());
                  BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam failed to launch the game while it is updating (" << ev.task << ") appid=" << appid
                                     << " - waiting for the update to finish before sending the launch again";
                } else {
                  steam_launch_err = ev.task;
                  break;
                }
              }
            } else if (ev.kind == host_action::event_t::kind_e::steam_busy) {
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam is busy with " << ev.task << " before it starts the game - not a dialog, waiting (up to "
                              << std::chrono::duration_cast<std::chrono::minutes>(k_steam_busy_max).count() << " min)";
            } else if (ev.kind == host_action::event_t::kind_e::needs_user) {
              holding = hold_enter(job, ev.task) || holding;
              seen_dialog = ev.task;
              // §VR-HOLD-EARLY：又一個對話框：之前的「回答完了」不算，提早標的 ready 也已經被 hold_enter 改回 waiting
              answered_at.reset();
              hold_ready = false;
            } else if (ev.kind == host_action::event_t::kind_e::user_responded) {
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] continues: the user answered " << ev.task << " on the host";
              seen_dialog.clear();
              if (holding && !hold_ready) {
                answered_at = steady::now();
              }
            }
          }
          if (!steam_launch_err.empty()) {
            break;
          }
          if (watch.update_waiting() && !stop_requested()) {
            const auto uw = watch.tick_update_wait(now_ms());
            if (uw.action == steam_update::wait_action_e::give_up) {
              steam_launch_err = std::string("the game update did not finish (") + uw.reason + ")";
              BOOST_LOG(warning) << "[VIPLE-VR-HOLD] stopped waiting for the game update (" << uw.reason << ") appid=" << appid;
              break;
            }
            if (uw.action == steam_update::wait_action_e::resend) {
              watch.stop_update_wait();
              update_relaunch_used = true;
              // 送出之前先記下 log 結尾（launch_steam_url 可能等好幾秒，那段時間寫的行不可以漏）
              if (const auto root = lvr::find_steam_root_from_env(); !root.empty()) {
                watch.begin(root / "logs" / "console_log.txt", appid);
              }
              const auto lru = lvr::launch_steam_url(steam_exe, url);
              launch_sent = lru.ok;
              launches_sent += lru.ok ? 1 : 0;
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam finished updating the game - sent " << url << " again (" << (lru.ok ? "ok" : lru.detail)
                              << ")";
              if (!lru.ok) {
                steam_launch_err = "launch " + url + " failed after the update";
                break;
              }
              t0 = steady::now();
              wait_t0 = t0;
              last_scan = {};
              launch_fallback_pending = false;
              eula_done_at.reset();
              gone_since.reset();
              game_main_t0.reset();
              continue;
            }
          }
          const auto now = steady::now();
          if (watch.take_eula_complete()) {
            eula_done_at = now;
            eula_lines_then = watch.app_lines;
            BOOST_LOG(info) << "[VIPLE-VR-HOLD] the user accepted the game's license agreement on the host";
          }
          if (eula_done_at && now - *eula_done_at >= k_eula_settle) {
            eula_done_at.reset();
            if (!game_seen && watch.app_lines == eula_lines_then && eula_relaunches < k_eula_relaunch_max) {
              ++eula_relaunches;
              const auto lr3 = lvr::launch_steam_url(steam_exe, url);
              launches_sent += lr3.ok ? 1 : 0;
              BOOST_LOG(warning) << "[VIPLE-VR-HOLD] Steam did not continue the launch after the license agreement was accepted - sent "
                                 << url << " again (" << (lr3.ok ? "ok" : lr3.detail) << ", " << eula_relaunches << "/" << k_eula_relaunch_max << ")";
            }
          }
          if (launch_fallback_pending) {
            if (watch.app_seen || game_seen) {
              launch_fallback_pending = false;  // Steam 收到了（在處理、在等使用者，或遊戲已經起來）
            } else if (now - t0 >= k_launch_vr_wait) {
              launch_fallback_pending = false;
              const auto lr2 = lvr::launch_steam_url(steam_exe, url_plain);
              // §REVIEW-1220 不修（T22 審查第 3 條）：補送只在 Steam 對第一個網址沒有任何反應時發生，兩個網址多半只有一個會被
              // 處理成 ActionID，這裡照加一等於多容許一個不是我們的（主機前的人取消後自己按開始、又在更新途中結束場次時，
              // 殘留監看會認到他那一次）。不收緊的理由：Steam 沒在跑、被這次啟動帶起來時（登入超過 6 秒，補送幾乎一定會送）
              // 兩個網址會不會各開一個 ActionID 沒有樣本；會的話收緊成「看到的＋1」就會在冷啟動時不登記殘留，
              // 那正是最需要看住的情況。寧可多容許一個。要收緊先抓一份冷啟動的 console_log 確認只有一個 ActionID
              launches_sent += lr2.ok ? 1 : 0;
              BOOST_LOG(warning) << "[VIPLE-VR-ORCH] Steam did not react to " << url << " within "
                                 << std::chrono::duration_cast<std::chrono::seconds>(k_launch_vr_wait).count() << " s - sent " << url_plain << " ("
                                 << (lr2.ok ? "ok" : lr2.detail) << ")";
            }
          }
          if (now - last_scan >= 1s) {
            last_scan = now;
            const auto procs = lvr::find_game_processes(appid);
            running_now = !procs.empty();
            if (running_now && !game_seen) {
              BOOST_LOG(info) << "[VIPLE-VR-ORCH] game processes appeared after "
                              << std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count() << " ms: " << lvr::describe_procs(procs);
            }
            if (running_now && !game_main_t0) {
              for (const auto &gp : procs) {
                if (!gp.supervisor && !::vr::compat::launch_helper_comm(gp.comm)) {
                  game_main_t0 = now;
                  BOOST_LOG(info) << "[VIPLE-VR-ORCH] game main process appeared after "
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count() << " ms: " << gp.comm << '(' << gp.pid
                                  << ") - waiting up to " << wait_lim.after_game_ms / 1000 << " s from here for its VR runtime (" << wait_lim.total_ms / 1000
                                  << " s in total)";
                  break;
                }
              }
            }
            if (running_now) {
              game_seen = true;
              gone_since.reset();
            } else if (game_seen) {
              if (!gone_since) {
                gone_since = now;
              } else if (now - *gone_since >= k_exit_grace) {
                if (holding) {
                  // 規格第 3.3 節：遊戲起來又自己結束 → 收場（不是錯誤：使用者可能在主機上關掉了它）
                  hold_clear("the game exited");
                  step("wait-runtime", false, "game exited during hold", t0);
                  finish("game exited during hold");
                  return {};
                }
                break;
              }
            }
          }
          // §VR-HOLD-AUTOTASK：Steam 自己在處理（著色器、雲端同步…）的那段不算進等 runtime 的上限，另外有自己的上限
          if (watch.on && ((watch.det && watch.det->steam_busy()) || watch.update_waiting()) && now - t0 < k_steam_busy_max) {
            wait_t0 = now;
          }
          // wait_t0 會被 Steam 自己在忙與 HOLD 接回往後推：兩個上限都從它起算（處理著色器好幾分鐘的場次不會被總上限砍掉）
          if (!holding) {
            const auto ms_since = [&](steady::time_point from) {
              return (int64_t) std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count();
            };
            wait_expiry = ::vr::compat::wait_runtime_expiry(ms_since(wait_t0), game_main_t0 ? ms_since(*game_main_t0) : -1, wait_lim);
            if (wait_expiry != ::vr::compat::wait_expiry_e::none) {
              BOOST_LOG(warning) << "[VIPLE-VR-ORCH] wait-runtime limit reached: " << ::vr::compat::wait_expiry_name(wait_expiry)
                                 << " sinceLaunchMs=" << ms_since(wait_t0) << " sinceGameMs=" << (game_main_t0 ? ms_since(*game_main_t0) : -1)
                                 << " (limits " << wait_lim.after_game_ms << '/' << wait_lim.total_ms << ")";
              break;
            }
          }
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        }
        log_launch_diag();
        if (shim_fail) {
          // §VR-COMPAT：xrizer 放棄了、或遊戲要它沒有的核心介面：單卡也一樣（記在 runtime；Linux 沒有別的路可退）
          step("wait-runtime", false, "xrizer: " + shim_fail->reason, t0);
          finish("translation layer gave up");
          compat.record("shim", shim_fail->reason, ::vr::compat::step_e::runtime);
          return fail_compat(VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED, shim_fail->reason, false, true);
        }
        if (!connected && stop_requested()) {
          const bool update_stopped = watch.update_waiting();
          if (update_stopped) {
            watch.stop_update_wait();
            BOOST_LOG(info) << "[VIPLE-VR-HOLD] stopped while the game was updating (appid=" << appid << ")";
          }
          step("wait-runtime", false, update_stopped ? "stop requested while waiting for the game update" : "stop requested while waiting", t0);
          finish(update_stopped ? "stopped while waiting for the game update" : "stopped while waiting");
          return {};
        }
        if (!connected && !steam_launch_err.empty()) {
          const std::string why = "Steam failed to launch the game: " + steam_launch_err;
          step("wait-runtime", false, why, t0);
          finish("steam launch failed");
          return fail(steam_launch_fail_code(steam_launch_err), why);
        }
        if (!connected) {
          const auto f = lvr::classify_wait_failure(game_seen, running_now, pre_running, guarded);
          step("wait-runtime", false,
               std::format("{} (seen={} running={} preRunning={} guarded={})", lvr::wait_failure_name(f), game_seen ? 1 : 0, running_now ? 1 : 0,
                           pre_running ? 1 : 0, guarded ? 1 : 0),
               t0);
          finish("runtime never connected");
          // §VR-COMPAT：遊戲起來了卻沒接上（或接上之前就結束）＝這一步的錯；遊戲從沒出現、開場前就開著、設定沒切換不算
          if (::vr::compat::wait_failure_attributable(game_seen, pre_running, guarded)) {
            std::string why = lvr::wait_failure_name(f);
            if (!compat.shim.unknown_list().empty()) {
              why += " (xrizer lacks " + compat.shim.unknown_list() + ")";
            }
            const bool timed_out = f != lvr::wait_fail_e::game_exited;
            const char *chk = timed_out ? "hello_timeout" : "game_exited";
            const auto route = ::vr::compat::route_compat_failure(compat.effective(), chk);
            // §VR-WAIT-BUDGET：逾時當下遊戲還活著、而且這筆會記在最底一階（Linux 的 runtime）時不寫相容紀錄——
            // 一次慢啟動不該讓下一場跳過一卡一眼（依據在 hello_timeout_recordable）。outcome 照樣記這項檢查
            if (timed_out && !::vr::compat::hello_timeout_recordable(running_now, ::vr::compat::is_floor(route.record_step, true))) {
              outcome.add_check(chk);
              BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << chk << " appid=" << appid << " not recorded: the game was still running when the wait ended ("
                                 << why << ") - the next launch tries the same step again";
            } else {
              compat.record(chk, why, route.record_step);
            }
            return fail_compat(lvr::wait_failure_code(f), why, route.relaunch_one_gpu, false);
          }
          return fail(lvr::wait_failure_code(f), lvr::wait_failure_name(f));
        }
        step("wait-runtime", true, std::format("runtime pid={}", runtime_pid), t0);
      }

      // 5 ACTIVE：遊戲行程連續 3 秒都不在＝遊戲結束（像 Windows 的遊戲結束），正常收這一場
      set_state(state_e::active);
      compat.active();
      // §VR-DUAL-AUTO：這一場開始收集（量測點在 compat.tick()，收場由 guard 存）；方式跟這一次嘗試實際放了什麼一致
      if (launch && appid != 0 && render.w > 0 && render.h > 0) {
        const ::vr::dualgpu::way_e collect_way = encode_offload ? ::vr::dualgpu::way_e::offload :
                                                  compat.dual_layer ? ::vr::dualgpu::way_e::split : ::vr::dualgpu::way_e::one;
        compat.begin_dual_collect(collect_way, dual_auto_fingerprint(compat.buildid, job.neg.params),
                                  job.neg.params.dual_gpu == dual_gpu_req_e::on,
                                  static_cast<uint64_t>(render.w) * static_cast<uint64_t>(render.h));
      }
      struct dual_collect_guard_t {
        compat_track_t &track;
        ~dual_collect_guard_t() {
          track.finish_dual_collect();
        }
      } dual_guard {compat};
      bool game_gone = false;
      int empty_scans = 0;
      auto last_scan = steady::now();
      // §VR-DUALGPU B5：一卡一眼場次的退路。layer 中途停分眼（畫面不斷）只記失敗紀錄並通知頭盔；第二張卡出錯（Xid、
      // 第二條擷取連線 2 秒沒有幀）記失敗紀錄、結束這一次嘗試，並用 STATE 告訴頭盔原因。
      // §VR-COMPAT（2026-12-09，取代 12-06「不自動以單卡重開」）：第二張卡出錯、接上之後一直沒有幀時，run_with_ladder 在同一次
      // 啟動裡拿掉 layer、以單卡重開遊戲（頭盔繼續等）。紀錄改進相容性紀錄（vr_compat_state.json）
      const bool dual = launch && layer_dual;
      const auto active_t0 = steady::now();
      const ::vr::dualgpu::dev_fault_t fault = ::vr::dualgpu::parse_dev_fault(config::vr.dual_gpu_dev_fault);
      lvr::xid_watch_t xid_watch;
      lvr::temp_watch_t temp_watch;
      steady::time_point thermal_read_at {};  // §VR-THERMAL-POLL：上一次讀第二張卡溫度的時間
      bool thermal_log_on = false;            // §VR-THERMAL-POLL：這一場有沒有在讀（設定打開而且 NVML 可用）
      uint64_t degraded_seen = 0;
      std::string gpu_failure;
      bool relaunch_ready_signaled = (opts.index == 0);
      // §DUAL-BFAIL：第二張卡的 Xid 不馬上收場。layer 發現第二張卡壞了會當場改由第一張卡畫兩眼（畫面不斷），收到它的 DualDegraded
      // 就照中途停分眼處理、場次照走；6 秒（layer 判斷卡住 3 秒＋重連與開編碼器）還沒有回報才結束這一次、改一張卡重開
      std::string xid_pending;
      steady::time_point xid_at {};
      std::optional<::vr::compat::verdict_t> compat_fail;
      dual_side_tasks_t dual_tasks;  // stopcmd 注入、兩眼不一致時要求核對、狀態面板的分工比例與右眼提示
      if (dual) {
        lvr::reset_capture_frames();  // 上一場留下的時刻不算
        std::string why;
        const bool watching = xid_watch.start(2, &why);
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] Xid watch " << (watching ? "on: " : "off: ") << why
                        << (watching ? "" : " - relying on the capture stall check only");
        // §VR-THERMAL-POLL：預設不讀（讀取本身會讓第二張卡卡頓，結果又只拿來寫 log）
        thermal_log_on = config::vr.dual_thermal_log && temp_watch.start();
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] GPU temperature watch "
                        << (thermal_log_on ? "on (every 10 s)" : (config::vr.dual_thermal_log ? "off (NVML unavailable)" : "off (vr_dual_thermal_log is disabled)"));
        if (fault.kind == ::vr::dualgpu::dev_fault_t::kind_e::gpu) {
          BOOST_LOG(warning) << "[VIPLE-VR-DUAL] development fault injection: simulated Xid on the second GPU after " << fault.after_s << " s";
        }
      }
      while (!stop_requested()) {
        {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        }
        if (!relaunch_ready_signaled && lvr::capture_any_frame_age_ms() >= 0) {
          // §VR-RATE-AUTO：相容性退回重啟的新擷取已有第一張遊戲幀，解除重啟中狀態並通知 stream.cpp 回全速重評
          relaunch_ready_signaled = true;
          g_relaunching.store(false, std::memory_order_release);
          g_relaunch_completed_seq.fetch_add(1, std::memory_order_release);
        }
        if (dual) {
          lvr::layer_degraded_t ld;
          if (const uint64_t n = lvr::ipc_layer_degraded(&ld); n > degraded_seen) {
            degraded_seen = n;
            compat.note_dual_degraded(std::string("layer stopped splitting the eyes: ") + viple_vr_ipc::degrade_reason_name(ld.reason) + (ld.detail.empty() ? "" : " (" + ld.detail + ")"), ld.reason);
            push_dual_notice((uint8_t) (ld.reason & 0xffu));
            ::vr::rscale::pause_runtime_session("both eyes moved to one GPU");  // §VR-RSCALE-RT：之後的負載不代表一卡一眼
            if (!xid_pending.empty()) {
              BOOST_LOG(info) << "[VIPLE-VR-DUAL] after " << xid_pending << " the layer moved both eyes to the first GPU - keeping the session";
              xid_pending.clear();
            }
          }
          dual_tasks.tick(fault, active_t0, compat.running_dual_layer());
          lvr::xid_event_t xe;
          while (gpu_failure.empty() && xid_pending.empty() && xid_watch.poll(&xe)) {
            xid_pending = xid_failure_detail(xe);  // §XID-ATTRIB：第一張卡的 Xid 不算這一場的 second_gpu 失敗
            if (!xid_pending.empty()) {
              xid_at = steady::now();
              BOOST_LOG(warning) << "[VIPLE-VR-DUAL] " << xid_pending << " on the second GPU - waiting up to 6 s for the layer to move both eyes to the first GPU";
            }
          }
          if (gpu_failure.empty() && !xid_pending.empty() && steady::now() - xid_at >= 6s) {
            gpu_failure = xid_pending + " (the layer did not take over within 6 s)";
          }
          if (gpu_failure.empty()) {
            encoder_failure_ends(::vr::compat::attempt_phase_e::active, false, &gpu_failure);  // 第二張卡的編碼器開不起來：串流先由第一張卡撐著，這裡改一張卡重開
          }
          if (gpu_failure.empty() && fault.kind == ::vr::dualgpu::dev_fault_t::kind_e::gpu && steady::now() - active_t0 >= std::chrono::seconds(fault.after_s)) {
            gpu_failure = "simulated Xid on GPU 1 (development fault injection)";
          }
        }
        if (!gpu_failure.empty()) {
          break;
        }
        if (!launch || steady::now() - last_scan < 1s) {
          continue;
        }
        last_scan = steady::now();
        const bool alive = !lvr::find_game_processes(appid).empty();
        if (alive) {
          empty_scans = 0;
          // 後備訊號：遊戲活著，第二條擷取連線已經穩定送了一陣子、卻 2 秒沒有新的幀，而第一條還在送
          // （Xid 事件收不到時也抓得到第二張卡卡住；兩條一起停由 compat.tick() 的停幀判斷處理）
          // 沒有人在串流時兩條都停（watched_age 回 -1，不判）
          const int64_t age = compat.running_dual_layer() ? ::vr::compat::watched_age(lvr::capture_frame_age_ms(1), compat.watched_ms) : -1;
          if (compat.running_dual_layer() &&
              ::vr::dualgpu::capture_stalled(true, age, lvr::capture_streamed_ms(1), ::vr::compat::watched_age(lvr::capture_frame_age_ms(0), compat.watched_ms))) {
            gpu_failure = "the second capture connection had no frames for " + std::to_string(age) + " ms while the game was running";
            break;
          }
        } else if (++empty_scans >= 3) {
          game_gone = true;
          break;
        }
        std::optional<lvr::gpu_thermal_reading_t> eye1_thermal;
        // §VR-THERMAL-POLL（2026-12-21）：預設不讀（vr_dual_thermal_log）；打開時每 10 秒讀一次，不要每一輪（約 1 秒）都讀。
        // Windows 主機實測：NVML 讀第二張卡的溫度與降頻旗標會讓那張卡正在畫的那一張多花約 10 ms（14～17 ms，平常 4～5 ms），
        // 間隔剛好是這個迴圈的週期（1.03 秒），第一張卡沒被問所以沒有；每秒讀時 100 秒有 18 張，10 秒讀一次剩 1 張。
        // 過熱的判定看的是「連續 10 秒」，10 秒讀一次照樣判得出來，只是晚一點
        if (thermal_log_on && compat.running_dual_layer() && (thermal_read_at.time_since_epoch().count() == 0 || steady::now() - thermal_read_at >= std::chrono::seconds(10))) {
          thermal_read_at = steady::now();
          uint8_t uuid[16] {};
          const bool have_uuid = lvr::capture_second_gpu_uuid(uuid);
          eye1_thermal = temp_watch.read_second_gpu(have_uuid ? uuid : nullptr);
        }
        // §VR-COMPAT：接上之後的健康檢查（第一張幀、全黑、停幀、layer 有沒有分眼、xrizer 放棄）
        if (const ::vr::compat::verdict_t v = compat.tick(alive, eye1_thermal); v.kind == ::vr::compat::verdict_e::failed && v.end_session) {
          compat_fail = v;
          break;
        }
      }
      temp_watch.stop();
      xid_watch.stop();
      if (!gpu_failure.empty()) {
        BOOST_LOG(error) << "[VIPLE-VR-DUAL] one GPU per eye failed on the second GPU: " << gpu_failure << " - ending this attempt";
        const attempt_result_t failed = fail_second_gpu(compat, gpu_failure, fail_compat);  // 先記紀錄再收場：收場可能卡在驅動裡
        finish("second GPU failed");
        return failed;
      }
      if (compat_fail) {
        BOOST_LOG(error) << "[VIPLE-VR-COMPAT] " << compat_fail->check << ": " << compat_fail->reason << " - ending this attempt";
        finish("health check failed");
        const bool shim = compat_fail->check == "shim";
        const auto route = ::vr::compat::route_compat_failure(compat.effective(), compat_fail->check);
        const uint16_t code = shim                   ? VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED :
                              route.relaunch_one_gpu ? VIPLE_VR_STATE_CODE_DUAL_GPU_FAILED :
                                                       VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE;
        attempt_result_t failed = fail_compat(code, compat_fail->reason, route.relaunch_one_gpu, shim);
        failed.notice = ::vr::compat::relaunch_notice_reason(compat_fail->check, compat_fail->stall_side);
        return failed;
      }
      const auto early_exit = ::vr::compat::judge_early_exit(game_gone, compat.healthy, stop_requested());
      if (early_exit.kind == ::vr::compat::verdict_e::failed) {
        BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << early_exit.check << " appid=" << appid << ": " << early_exit.reason << " - ending this attempt";
        const auto route = ::vr::compat::route_compat_failure(compat.effective(), early_exit.check);
        compat.record(early_exit.check, early_exit.reason, route.record_step);
        finish("game exited early");
        return fail_compat(VIPLE_VR_STATE_CODE_GAME_CRASHED, early_exit.reason, route.relaunch_one_gpu, false);
      }
      if (game_gone) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=game-exited result=ok reason=no processes of appid=" << appid << " left - ending the session";
      }
      finish(game_gone ? "game exited" : "session stopped");
      return {};
    }

    void run_linux_session(const job_t &job, outcome_tracker_t &outcome) {
      run_with_ladder(job, true, outcome, [](const job_t &j, const attempt_opts_t &o, outcome_tracker_t &out) {
        return linux_attempt(j, o, out);
      });
    }
#endif

    /// §D.2 的狀態機（在編排執行緒上同步跑到 ACTIVE 結束或失敗）
    /// 目前這個 SteamVR 行程裡，手把裝置是以哪一種型別新增的（vripc_session_config_t.controller_profile）。
    /// 換一種要重啟 SteamVR（裝置型別在新增之後不能改），所以併進 K20 的「參數不同」判斷。
    std::atomic<uint32_t> g_live_ctrl_profile {0};

    void run_session(const job_t &job) {
#if !VIPLE_VR_BRIDGE_HAS_ABI
      fail(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, "no IPC ABI on this architecture");
      return;
#else
      begin_scan_timing((uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10));
      struct scan_timing_guard_t {
        ~scan_timing_guard_t() {
          finish_scan_timing();
        }
      } scan_timing_guard;
      outcome_tracker_t outcome;
      outcome.init(job);
      // §DUAL-CTRL-LAG-1214：先當成 SteamVR／其他路徑；走 runtime 的分支各自再 begin_runtime_lead
      ::vr::runtime_lead::session_steamvr();
#if defined(__linux__)
      // Linux 沒有 SteamVR：遊戲經我們的 OpenXR runtime／xrizer 直接接上 server（§VR-LINUX-GAME）
      if (job.neg.pcvr) {
        begin_runtime_lead(job.neg);  // §DUAL-CTRL-LAG-1214
        run_linux_session(job, outcome);
        return;
      }
#endif
#ifdef _WIN32
      // §LD-011：分岔之前取基準值，runtime（雙顯卡）與 direct 路徑也有這一行
      g_display_probe.reset();
      g_display_probe.sample("start", false);
      // §STEAM-RELAUNCH：使用者剛結束同一款遊戲、它還沒關完就又啟動。現在就往下走的話，CONFLICT 會把快要關掉的那一個
      // 當成「留著給斷線後接回的遊戲」（rearm），送出的啟動也多半被 Steam 放棄（舊的還在），啟動後指令（注入器）也可能
      // 找到舊的那一個。先等它過去（最久十幾秒，狀態停在 PRECHECK；/launch 早就回應了）
      if (::proc::steam_game_closing(job.app.steam_app_id)) {
        const auto closing_t0 = steady::now();
        BOOST_LOG(info) << "[VIPLE-STEAM-RELAUNCH] " << job.app.name << ": the previous run is still closing - VR startup waits for it";
        const bool gone = wait_for(30s, [&job]() {
          return !::proc::steam_game_closing(job.app.steam_app_id);
        });
        if (stop_requested()) {
          return;
        }
        step("previous-run-closed", gone, gone ? ""s : "timeout"s, closing_t0);
      }
      // §VR-WIN-RUNTIME（異色瞳 Windows M1）：/launch 協商成 runtime 路徑的場次（rtsp.cpp 照同一個值建 CUDA 那份 display）
      if (job.neg.win_runtime) {
        begin_runtime_lead(job.neg);  // §DUAL-CTRL-LAG-1214
        run_windows_runtime_session(job, outcome);
        return;
      }
      // 跟 rtsp.cpp 同一個判斷：pcvr、不是網路測試、捷徑有 direct。沒有就整段維持原流程。
      if (job.neg.pcvr && !job.neg.bench && !job.app.steam_app_id.empty() && shortcuts::direct_for(config::vr.shortcuts, job.app.steam_app_id)) {
        run_direct_session(job);
        return;
      }
      if (!job.app.steam_app_id.empty()) {
        cancel_leftover_launch(job.app.steam_app_id);
      }
#endif
      const auto &neg = job.neg;
      auto t0 = steady::now();
      const auto session_t0 = t0;  // §VR-LAUNCHT：[VIPLE-VR-LAUNCHT] 的起點（編排執行緒取到這一場）
      hold_scope_t hold_scope;  // §VR-HOST-ACTION：ready 時留著（keep），其餘任何返回都收掉

      // 1 PRECHECK
      set_state(state_e::precheck);
#ifdef _WIN32
      g_display_probe.sample("precheck", false);  // §LD-011：基準值在 run_session 開頭取過，這裡有變才印
#endif
      // §PREWARM：/launch 一通過檢查就請這條執行緒先探測過環境了（和 HTTP 執行緒上的編碼器探測並行），這裡沿用
      // 「這一次 /launch」的結果，只補查隨時會變的幾項（使用者、鎖定、session；pipe 狀態下面本來就現查）。
      // 對不上（探測還沒輪到 job 就來了、隔太久）就照舊完整探測。不可以改用 60 秒的例行快取：選到的 LUID 會寫進
      // session config。
      auto prewarmed = take_prewarmed_env(job.prewarm_seq);
      const bool env_prewarmed = prewarmed.has_value();
      if (prewarmed) {
        platform::refresh_volatile_environment(*prewarmed);
      }
      const auto env = prewarmed ? std::move(*prewarmed) : platform::probe_environment(true);
      {
        const auto bs = bridge::status();
        uint16_t code = 0;
        std::string why;
        if (!env.steamvr_installed) {
          code = VIPLE_VR_STATE_CODE_STEAMVR_NOT_INSTALLED, why = "steamvr not installed";
        } else if (!env.user_present) {
          code = VIPLE_VR_STATE_CODE_NO_USER_SESSION, why = "no console user";
        } else if (env.console_locked) {
          // §VR-HOST-LOCKED：鎖定畫面下 SteamVR 與遊戲照跑、log 全部正常，但送出去的每一幀都是同一個顏色
          code = VIPLE_VR_STATE_CODE_HOST_LOCKED, why = "console session is locked (sign-in or lock screen)";
        } else if (!env.session_ok || bs.phase == bridge::phase_e::stopped || bs.phase == bridge::phase_e::no_pipe) {
          code = VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, why = "pipe=" + bs.pipe_reason;
        } else if (!env.adapter_rule_ok) {
          code = VIPLE_VR_STATE_CODE_ADAPTER_MISMATCH, why = env.adapter_reason;
        } else if (!env.install_dir_safe) {
          code = VIPLE_VR_STATE_CODE_DEPLOY_REFUSED, why = "install dir unsafe: " + env.unsafe_reason;
        }
        step("precheck", code == 0, code == 0 && env_prewarmed ? "prewarmed"s : why, t0);
        if (code) {
          return fail(code, why);
        }
      }

      // 2 DEPLOY
      set_state(state_e::deploy);
      t0 = steady::now();
      const auto dep = platform::deploy_driver();
      step("deploy", dep.ok, dep.ok ? std::format("ver={} reused={}", dep.version, dep.reused ? 1 : 0) : dep.reason + " level=" + dep.level, t0);
      if (!dep.ok) {
        platform::disable_pcvr_until_restart();
        return fail(VIPLE_VR_STATE_CODE_DEPLOY_REFUSED, dep.reason);
      }

      // 3 REGISTER
      set_state(state_e::reg);
      t0 = steady::now();
      {
        auto has = [&](const std::optional<std::vector<std::string>> &regs) {
          if (!regs) {
            return false;
          }
          for (const auto &r : *regs) {
            if (path_key(r) == path_key(dep.driver_dir)) {
              return true;
            }
          }
          return false;
        };
        if (!has(platform::registered_viplestream_drivers())) {
          const auto rr = platform::run_vrpathreg("adddriver", dep.driver_dir);
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] vrpathreg adddriver started=" << rr.started << " timedOut=" << rr.timed_out << " rc=" << rr.exit_code;
        }
        const bool ok = has(platform::registered_viplestream_drivers());
        if (ok && !platform::vrserver_pid()) {
          platform::remove_other_registrations(dep.driver_dir);
          platform::prune_old_versions(dep.version);
        }
        step("register", ok, ok ? ""s : "not in openvrpaths after adddriver"s, t0);
        if (!ok) {
          return fail(VIPLE_VR_STATE_CODE_REGISTER_FAILED, "register");
        }
      }

      auto cfg = make_config(neg, env, job.app);
      // vr_shortcuts 的 pad=touch：這款遊戲的手把以 Oculus Touch 型別出現（見 vr_shortcuts.h）。driver 在新增手把裝置時看這一欄
      if (!job.app.steam_app_id.empty()) {
        for (const auto &e : shortcuts::parse_warned(config::vr.shortcuts, {})) {
          if (e.app_id == job.app.steam_app_id && e.pad == shortcuts::pad_e::touch) {
            cfg.controller_profile = 1;
            BOOST_LOG(info) << "[VIPLE-VR-SHORTCUT] app=" << e.app_id << " controllers presented as oculus_touch";
            break;
          }
        }
      }

      // 4 CONFLICT
      set_state(state_e::conflict);
      t0 = steady::now();
      bool need_launch = true;
      bool rearm = false;  // §VR-REARM：我們的 HMD 在 standby、VR 遊戲還在跑——先試直接重新 arm
      bool rearm_idle = false;  // §VR-REUSE-IDLE：沒有遊戲、上一場剛乾淨收場——沿用還開著的 SteamVR，等不到 Present 才重啟

      // 5 QUIT_STEAMVR：結束我們的 SteamVR（CONFLICT 判要重啟、或 §VR-REUSE-IDLE 沿用失敗時）。
      // 回 false＝這一場已經處理完（被要求停止，或已經 fail()），呼叫端直接 return
      const auto quit_for_restart = [&](bool ask_driver) -> bool {
        set_state(state_e::quit_steamvr);
        g_live_ctrl_profile.store(cfg.controller_profile);  // 重啟之後的裝置照這一場的設定新增
        const auto tq = steady::now();
        bool quit = false;
        // §QUIT-SETTLE：啟動期不結束 SteamVR。§VR-RELAUNCH：等的期間被要求停止就不關了，直接收場（SteamVR 留給
        // RESTORE_PENDING 的閒置關閉），下一次 /launch 才不必等滿 20 秒
        if (!settle_steamvr([]() {
              return stop_requested();
            })) {
          step("quit-steamvr", false, "stopped while waiting for SteamVR to settle", tq);
          return false;
        }
        if (ask_driver) {
          // VendorSpecificEvent(DriverRequestedQuit) 實測（V5 T3）沒讓 vrserver 結束：只給 5 s，之後走 vrmonitor
          g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
          bridge::request_steamvr_quit();
          quit = wait_for(5s, []() {
            return platform::vrserver_pid() == 0;
          });
        }
        if (!quit) {
          g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
          const auto q = platform::quit_steamvr(job.force && !platform::guard_pending());
          quit = q == platform::quit_e::exited || q == platform::quit_e::killed || q == platform::quit_e::not_running;
        }
        step("quit-steamvr", quit, "", tq);
        if (!quit) {
          fail(VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE, "steamvr did not exit");
          return false;
        }
        return true;
      };
      // 6 GUARD（vrserver 保證不在跑）。回 false＝已經 fail()
      const auto apply_guard = [&]() -> bool {
        set_state(state_e::guard);
        const auto tg = steady::now();
        const int removed = platform::remove_other_registrations(dep.driver_dir);
        const auto regs = platform::registered_viplestream_drivers();
        if (!regs || regs->size() != 1) {
          step("register-finalize", false, std::format("count={} removed={}", regs ? (int) regs->size() : -1, removed), tg);
          fail(VIPLE_VR_STATE_CODE_REGISTER_FAILED, "register-finalize");
          return false;
        }
        const auto g = platform::guard_apply();
        if (g.user_disabled_driver) {
          step("guard", false, "driver disabled by user", tg);
          fail(VIPLE_VR_STATE_CODE_DRIVER_DISABLED_BY_USER, "driver_viplestream.enable=false");
          return false;
        }
        if (g.result != platform::guard_e::ok) {
          step("guard", false, g.detail, tg);
          fail(g.result == platform::guard_e::no_user ? VIPLE_VR_STATE_CODE_NO_USER_SESSION : VIPLE_VR_STATE_CODE_GUARD_FAILED, g.detail);
          return false;
        }
        step("guard", true, g.detail + (g.safe_mode_blocked ? " safeModeUnblocked=1" : ""), tg);
        return true;
      };
      // §VR-REUSE-IDLE：沿用的 SteamVR 等不到 driver／Present → 這個行程記為失敗（不再試）、disarm、照一般重啟流程
      // 關掉再開（QUIT_STEAMVR → GUARD → 重新 arm），這一場繼續往 LAUNCH_STEAMVR 走。回 false＝這一場已經處理完
      const auto fall_back_to_restart = [&]() -> bool {
        g_idle_rearm_failed_pid = platform::vrserver_pid();
        g_standby_vrserver_pid = 0;
        bridge::set_armed(false);
        const auto s = bridge::status();
        if (!quit_for_restart(s.connected && s.hmd_added && !s.peer_is_selftest) || !apply_guard()) {
          return false;
        }
        set_state(state_e::arm);
        const auto ta = steady::now();
        bridge::set_expected_driver_host_image(platform::expected_driver_host_image());
        if (!bridge::set_session_config(cfg)) {
          step("arm", false, "session config rejected", ta);
          fail(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, "session config rejected");
          return false;
        }
        bridge::set_armed(true);
        step("arm", true, "launch (reuse-idle fallback)", ta);
        rearm = false;
        rearm_idle = false;
        need_launch = true;
        return !stop_requested();
      };

      {
        auto bs = bridge::status();
        auto c = platform::detect_conflicts(bs.connected && !bs.peer_is_selftest, bs.other_hmd);
        uint32_t vs_pid = platform::vrserver_pid();
        bool running = vs_pid != 0;
        if (running && !job.force) {
          const bool ours_now = bs.connected && !bs.peer_is_selftest && bs.other_hmd != VRIPC_OTHER_HMD_PRESENT && bs.degraded_code == 0 && !bs.abi_mismatch_seen;
          if (!ours_now) {
            // §VR-COMPAT：若是我們啟動或正在結束中的 SteamVR 尚未完全退出，最多等 20 秒再判衝突（絕不殺使用者自己的 SteamVR）
            wait_exiting_steamvr(true, "steamvr-conflict");
            if (stop_requested()) {
              return;
            }
            bs = bridge::status();
            c = platform::detect_conflicts(bs.connected && !bs.peer_is_selftest, bs.other_hmd);
            vs_pid = platform::vrserver_pid();
            running = vs_pid != 0;
          }
        }
        if (!running) {
          // 手把型別（Frame／Touch）是 driver 新增裝置時決定的：SteamVR 沒在跑＝接下來由我們啟動，照這一場的設定
          g_live_ctrl_profile.store(cfg.controller_profile);
        }
        bool restart = false;
        const char *reuse = "none";
        if (running) {
          const bool ours = bs.connected && !bs.peer_is_selftest && bs.other_hmd != VRIPC_OTHER_HMD_PRESENT && bs.degraded_code == 0 && !bs.abi_mismatch_seen;
          if (ours) {
            // K20：HMD 已 Activate 時 Hz／每眼尺寸／LUID 不可變
            const bool differs = bs.act_valid && bs.act_refresh_mhz != 0 &&
                                 (bs.act_refresh_mhz != cfg.refresh_mhz || bs.act_eye_w != cfg.eye_width || bs.act_eye_h != cfg.eye_height || g_live_ctrl_profile.load() != cfg.controller_profile || bs.act_luid.low != cfg.adapter_luid_low || bs.act_luid.high != cfg.adapter_luid_high);
            if (differs && c.vr_app_running && !job.force) {
              step("conflict", false, "restart-required", t0);
              return fail(VIPLE_VR_STATE_CODE_STEAMVR_RESTART_REQUIRED, "K20 parameters differ");
            }
            // 我們的 HMD 在 standby（上一場 disarm）時：
            // - V5 S0 實測：standby 之後 re-arm，vrcompositor 不再 Present（45 s HMD_TIMEOUT，與 V4 未解 2 的 AcquireSync
            //   逾時同源），所以原本一律重啟 SteamVR。
            // - §VR-REARM（2026-10-04）：有 VR 遊戲在跑時重啟會把遊戲關掉（使用者斷線後想接回）。§VR-RING-RELEASE 修好
            //   frame ring 死結之後先試直接重新 arm，等不到 Present 才回 restart-required。RunningAppID 是 SteamVR 本身
            //   （250820）不算遊戲。
            // - §VR-REUSE-IDLE（2026-12-06，2.0.441 實測）：沒有遊戲時也一律重啟，短場次連開每場都重開 SteamVR，又要等
            //   §QUIT-SETTLE（前一場剛啟動過，每場 7～8 秒），15 秒的場次有的到不了 ACTIVE。上一場在這個 SteamVR 行程上
            //   到過 ACTIVE、乾淨進了 standby、不到 k_reuse_window_ms 時先試重新 arm；driver 5 秒內沒就緒或 Present 等不到
            //   k_rearm_idle_wait_ms 就照舊重啟（同一個行程不再試）。閒置關 SteamVR（沒有遊戲 30 秒）不變。
            const bool game_running = c.vr_app_running && c.running_app_id != platform::k_steamvr_app_id;
            const bool clean = g_standby_vrserver_pid != 0 && g_standby_vrserver_pid == vs_pid;
            const auto age = clean ? std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - g_standby_at).count() : -1;
            orch_gate::ours_input_t oi;
            oi.params_differ = differs;
            oi.hmd_presenting = bs.hmd_presenting;
            oi.game_running = game_running;
            oi.force = job.force;
            oi.clean_standby = clean;
            oi.standby_age_ms = age < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(std::min<int64_t>(age, 0xFFFFFFFELL));
            oi.idle_rearm_failed = g_idle_rearm_failed_pid != 0 && g_idle_rearm_failed_pid == vs_pid;
            switch (orch_gate::decide_ours(oi)) {
              case orch_gate::ours_e::reuse:
                need_launch = false;
                reuse = "presenting";
                break;
              case orch_gate::ours_e::rearm_game:
                rearm = true;
                need_launch = false;
                reuse = "rearm-game";
                break;
              case orch_gate::ours_e::rearm_idle:
                rearm = true;
                rearm_idle = true;
                need_launch = false;
                reuse = "rearm-idle";
                break;
              case orch_gate::ours_e::restart:
                restart = true;
                break;
            }
#ifdef _WIN32
            // §VR-HOLD-OLD-PROMPT：要先重開 Steam 才啟動得了時不沿用 SteamVR（它是 Steam 帶起來的，Steam 只能在它之前重開）
            if (!restart && !game_running && launch_blocked_in_steam((uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10), env.steam_root)) {
              restart = true;
              rearm = rearm_idle = false;
              reuse = "steam-blocked";
            }
#endif
            if (clean || oi.idle_rearm_failed) {
              BOOST_LOG(info) << "[VIPLE-VR-ORCH] reuse-idle check: standbyAgeMs=" << age << " failedBefore=" << (oi.idle_rearm_failed ? 1 : 0)
                              << " game=" << (game_running ? 1 : 0) << " presenting=" << (bs.hmd_presenting ? 1 : 0) << " differs=" << (differs ? 1 : 0)
                              << " -> " << (rearm_idle ? "reuse" : "restart");
            }
          } else {
            if (!job.force) {
              const uint16_t code = c.kind == "other-hmd" || c.kind == "vd-streamer" ? VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE :
                                    c.kind == "vr-app"                               ? VIPLE_VR_STATE_CODE_VR_APP_RUNNING :
                                                                                       VIPLE_VR_STATE_CODE_VRLINK_ACTIVE;
              step("conflict", false, "kind=" + (c.kind.empty() ? "vrlink"s : c.kind), t0);
              return fail(code, "steamvr running without our driver");
            }
            restart = true;
          }
        } else if (c.any && !job.force) {
          step("conflict", false, "kind=" + c.kind, t0);
          return fail(c.kind == "vr-app" ? VIPLE_VR_STATE_CODE_VR_APP_RUNNING : VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE, c.kind);
        }
        step("conflict", true, std::format("running={} restart={} kind={} force={} reuse={}", running ? 1 : 0, restart ? 1 : 0, c.kind.empty() ? "none" : c.kind, job.force ? 1 : 0, reuse), t0);

        // 5 QUIT_STEAMVR
        if (restart) {
          if (!quit_for_restart(bs.connected && bs.hmd_added && !bs.peer_is_selftest)) {
            return;
          }
          need_launch = true;
        }
      }

      // 6 GUARD（vrserver 保證不在跑）
      if (need_launch && !apply_guard()) {
        return;
      }

      // 7 ARM（STEP0-3：合法 driver 宿主映像在 SteamVR 啟動前就設好，避免第一次握手被拒）
      set_state(state_e::arm);
      t0 = steady::now();
      bridge::set_expected_driver_host_image(platform::expected_driver_host_image());
      if (!bridge::set_session_config(cfg)) {
        step("arm", false, "session config rejected", t0);
        return fail(VIPLE_VR_STATE_CODE_IPC_UNAVAILABLE, "session config rejected");
      }
      bridge::set_armed(true);
#ifdef _WIN32
      ::vr::mv_bridge::start();
#endif
      bool arm_logged = false;
      if (!need_launch) {
        const bool ready = wait_for(5s, []() {
          const auto s = bridge::status();
          return s.connected && s.ready && s.has_config && !s.peer_is_selftest;
        });
        if (rearm && !ready) {
          if (stop_requested()) {
            return;
          }
          if (rearm_idle) {
            step("arm", false, "rearm-idle: driver not ready - restarting SteamVR", t0);
            if (!fall_back_to_restart()) {
              return;
            }
            arm_logged = true;
          } else {
            step("arm", false, "rearm: driver not ready", t0);
            return fail(VIPLE_VR_STATE_CODE_STEAMVR_RESTART_REQUIRED, "re-arm from standby: driver not ready and a VR app is running");
          }
        }
        // §REVIEW-1111：wait_for 在「被要求停止」和「逾時」都回 false。原本只有 rearm 那條會分辨，其餘的把取消當成
        // 逾時：接著照樣把 SteamVR／遊戲開起來，或回報成「Steam 沒登入」「SteamVR 啟動失敗」並把錯誤狀態留 10 秒。
        // 每個等待之後、每個會啟動東西的動作之前都先看一次。
        if (stop_requested()) {
          return;
        }
        if (!arm_logged) {
          need_launch = !ready;
        }
      }
      if (!arm_logged) {
        step("arm", true, rearm_idle ? "rearm-idle" : rearm ? "rearm" : (need_launch ? "launch" : "reuse"), t0);
      }

      auto launch_t0 = steady::now();
      // §VR-LAUNCHT（2026-12-14）：送 steam:// 的動作抽成一個 lambda，順便記下送出的時刻，給下面 ACTIVE 迴圈的啟動分段 log。
      // 曾試過冷啟動時在 WAIT_DRIVER 成功後就送（與 WAIT_HMD 並行，ETT 實測三場）：steam:// 早送 0.8 秒，但 Steam 的
      // LaunchApp 在 ShowInterstitials 要等 SteamVR 自己的介面就緒，建立遊戲行程反而晚 0.6～0.8 秒，總時間只差約 0.1 秒
      // （在場間差以內），所以不做，照舊在 LAUNCH_APP 送。
      host_watch_t watch;
      bool app_launch_sent = false;
      bool app_launch_ok = false;
#ifdef _WIN32
      bool steamvr_launch_blocked = false;  // §VR-RELAUNCH-DIAG：送出前等上一場結束時被停止
#endif
      steady::time_point app_launch_at {};
      steady::time_point t_steamvr_up {};  // [VIPLE-VR-LAUNCHT] 各段的時刻（沒經過那一段就是預設值）
      steady::time_point t_driver_ready {};
      steady::time_point t_hmd_present {};
#ifdef _WIN32
      int64_t app_launch_wall_ms = 0;  // 牆上時間（ms since epoch），跟遊戲行程的建立時刻比
      std::filesystem::path steamvr_install_dir;  // §VR-LAUNCH-LEFTOVER
      bool steamvr_pre_running = false;
      bool steamvr_game_connected = false;
      uint64_t steamvr_leftover_seq = 0;  // 送出啟動時這款遊戲的啟動序號（收場時變了就不登記）
      int steamvr_launches_sent = 0;  // 這一場自己送出幾次啟動
      struct steamvr_leftover_scope_t {
        host_watch_t &watch;
        bool &sent;
        bool &ok;
        bool &connected;
        bool &pre_running;
        std::filesystem::path &install_dir;
        uint64_t &launch_seq;
        int &launches_sent;
        std::string steam_app_id;

        ~steamvr_leftover_scope_t() {
          if (!sent || !ok || connected || pre_running || !watch.begun || install_dir.empty()) {
            return;
          }
          const uint32_t sid = static_cast<uint32_t>(std::strtoul(steam_app_id.c_str(), nullptr, 10));
          if (sid == 0) {
            return;
          }
          watch.flush();
          if (watch.track.state() == host_action::launch_state_e::pending && platf::win_vr::find_game_processes(install_dir).empty()) {
            start_leftover_launch(sid, std::move(watch.tail), std::move(watch.track), launch_seq, launches_sent, install_dir);
            watch.begun = false;
            watch.end();
          }
        }
      } steamvr_leftover_scope {watch, app_launch_sent, app_launch_ok, steamvr_game_connected, steamvr_pre_running, steamvr_install_dir,
                                steamvr_leftover_seq, steamvr_launches_sent, job.app.steam_app_id};
#endif
      const auto send_app_launch = [&]() {
#ifdef _WIN32
        if (const uint32_t sid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10); sid != 0) {
          steamvr_install_dir = platf::win_vr::steam_install_dir(sid);
          if (!steamvr_install_dir.empty()) {
            steamvr_pre_running = !platf::win_vr::find_game_processes(steamvr_install_dir).empty();
          }
          if (!env.steam_root.empty()) {
            const std::filesystem::path logs_dir = std::filesystem::path(utf_utils::from_utf8(env.steam_root)) / L"logs";
            const bool game_proc_running = steamvr_pre_running ||
                                           (!steamvr_install_dir.empty() && !platf::win_vr::find_game_processes(steamvr_install_dir).empty());
            // §VR-RELAUNCH-DIAG：上一場若還被 content_log 標成 App Running，先等它真正結束再送，避免 Steam 略過新的啟動
            const auto prev = wait_for_previous_steam_run(logs_dir / L"content_log.txt", sid, game_proc_running);
            if (prev.outcome != previous_run_outcome_e::ready) {
              steamvr_launch_blocked = true;
              return false;
            }
            watch.begin(logs_dir / L"console_log.txt", sid);
          }
        }
        steamvr_leftover_seq = cancel_leftover_launch(job.app.steam_app_id);
        app_launch_wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
#endif
        app_launch_at = steady::now();
        // args 非空時 launch_vr_app 改走 steam.exe -applaunch；失敗會自己退回 url 並印 warning
        app_launch_ok = platform::launch_vr_app(job.app.vr_launch_url, job.app.steam_app_id, job.app.vr_launch_args);
        app_launch_sent = true;
#ifdef _WIN32
        steamvr_launches_sent += app_launch_ok ? 1 : 0;
#endif
        return app_launch_ok;
      };
      // §VR-REUSE-IDLE：沿用的 SteamVR 等不到 Present 時改走重啟，回到這裡從 LAUNCH_STEAMVR 再跑一次（只會發生一次：
      // fall_back_to_restart() 清掉 rearm_idle）
      for (;;) {
        // §SAFE-RETRY：上一次 vrserver 在啟動後很快當掉時，這一次 SteamVR 會以 safe mode 啟動並擋掉我們的 driver
        // （啟動當下才寫 blocked_by_safe_mode，前面的 guard 清不到）。偵測到就結束 SteamVR、清掉封鎖、重啟一次。
        for (int launch_attempt = 0; need_launch; ++launch_attempt) {
          // 8 LAUNCH_STEAMVR
          set_state(state_e::launch_steamvr);
          t0 = steady::now();
          const auto regs = platform::registered_viplestream_drivers();
          if (!regs || regs->size() != 1) {
            return fail(VIPLE_VR_STATE_CODE_REGISTER_FAILED, "not exactly one registration before launch");
          }
          if (!platform::vrserver_pid()) {
            // §STEAM-LOGIN（2026-10-04）：§VR-NODASH 改用 vrstartup.exe 之後，Steam 沒在跑時不會被帶起來；Steam 沒記住帳號時
            // 更會停在登入畫面（實測：使用者為了換帳號登出後沒登回來）——以前一律等 60 s 才回 STEAM_NOT_LOGGED_IN。
            // 沒登入又沒記住帳號就立刻失敗（頭盔裡的人也沒辦法登入）；有記住帳號但 Steam 沒在跑就先以使用者身分啟動。
            bool steam_started_here = false;
#ifdef _WIN32
            const bool steam_reopened = clear_blocked_launch((uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10), env.steam_root);
            steam_started_here = steam_reopened;
#else
            constexpr bool steam_reopened = false;
#endif
            // 強制結束的 Steam 會把「已登入」留在登錄裡：剛重開過就連行程一起核對
            const auto signed_in = [steam_reopened]() {
              return steam_reopened ? platform::steam_active_ready() : platform::steam_logged_in();
            };
            if (!steam_reopened && !platform::steam_logged_in()) {
              if (!platform::steam_auto_login_configured()) {
                step("launch-steamvr", false, "steam not signed in (no saved login)", t0);
                return fail(VIPLE_VR_STATE_CODE_STEAM_NOT_LOGGED_IN, "steam not signed in and no saved login");
              }
              platform::close_steam_husk(stop_requested);  // 空殼佔著時，下面不會啟動新的、登入也永遠等不到
              if (!platform::steam_running()) {
                steam_started_here = platform::start_steam_silent();
                BOOST_LOG(info) << "[VIPLE-VR-ORCH] steam not running (saved login) - started=" << steam_started_here;
              }
            }
            if (stop_requested()) {
              return;
            }
            if (!platform::launch_steamvr()) {
              return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "open_url");
            }
            // §STEAM-HUSK：剛啟動的 Steam 偶爾停在開始登入之前（2026-12-26 主機實測啟動 4 次遇到 1 次，等 60 秒也不會好），
            // 重開一次就正常。只動這裡自己啟動、而且已經過了自我更新階段的；使用者原本開著的不碰。
            // 也可能在開始登入之前自己當掉、連行程都沒了（同一天遇到 1 次）：不見滿幾秒就直接再開一次
            bool steam_gone = false;
            ::vr::hold_stale::login_gone_t gone;
            if (steam_started_here) {
              wait_for(std::chrono::milliseconds(::vr::hold_stale::k_login_retry_ms), [&]() {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                steam_gone = gone.update(now_ms, platform::steam_running());
                return steam_gone || signed_in();
              });
            }
            if (steam_started_here && !stop_requested() && !signed_in() && (steam_gone || platform::steam_ui_loaded())) {
              const int killed = platform::kill_steam_processes();
              wait_for(5s, []() {
                return !platform::steam_running();
              });
              const bool started = (steam_reopened || !stop_requested()) && platform::start_steam_silent();
              BOOST_LOG(warning) << "[VIPLE-STEAM-HUSK] Steam " << (steam_gone ? "closed by itself before signing in" : "did not start signing in")
                                 << " - restarted it once (ended " << killed << ", started=" << started << ")";
            }
            // Steam 沒登入時同一個 URL 會啟動 Steam；等 60 s 的 ActiveUser
            if (!signed_in() && !wait_for(60s, [&]() {
                  return signed_in();
                })) {
              if (stop_requested()) {
                return;
              }
              return fail(VIPLE_VR_STATE_CODE_STEAM_NOT_LOGGED_IN, "steam not logged in");
            }
            if (!wait_for(30s, []() {
                  return platform::vrserver_pid() != 0;
                })) {
              if (stop_requested()) {
                return;
              }
              step("launch-steamvr", false, "vrserver did not start", t0);
              return fail(VIPLE_VR_STATE_CODE_STEAMVR_LAUNCH_FAILED, "vrserver did not start in 30 s");
            }
          }
          // 實際啟動的 vrserver 映像（與推算的不同時更新；下一次握手生效）
          bridge::set_expected_driver_host_image(platform::expected_driver_host_image());
          const uint32_t launched_pid = platform::vrserver_pid();
          if (launched_pid != 0) {
            g_our_vrserver_pid.store(launched_pid, std::memory_order_relaxed);
          }
          step("launch-steamvr", true, std::format("vrserverPid={}", launched_pid), t0);
          t_steamvr_up = steady::now();

          // 9 WAIT_DRIVER
          set_state(state_e::wait_driver);
          t0 = steady::now();
          bool safe_blocked = false;
          auto safe_checked = steady::now();
          const auto driver_up = []() {
            const auto s = bridge::status();
            return (s.connected && s.ready && !s.peer_is_selftest) || s.abi_mismatch_seen;
          };
          const bool waited_ok = wait_for(30s, [&]() {
            if (driver_up()) {
              return true;
            }
            if (steady::now() - safe_checked >= 1s) {  // 讀設定檔要模擬使用者，每秒查一次就好
              safe_checked = steady::now();
              safe_blocked = platform::safe_mode_blocked();
            }
            return safe_blocked;
          });
          if (stop_requested()) {
            return;
          }
          if (!driver_up() && !safe_blocked) {
            safe_blocked = platform::safe_mode_blocked();  // SteamVR 可能晚寫設定檔：逾時後再查一次
          }
          if (!driver_up() && safe_blocked) {
            if (launch_attempt >= 1) {
              step("wait-driver", false, "safe-mode-blocked again", t0);
              return fail(VIPLE_VR_STATE_CODE_SAFE_MODE, "driver blocked by SteamVR safe mode after one retry");
            }
            step("wait-driver", false, "safe-mode-blocked retry=1", t0);
            BOOST_LOG(warning) << "[VIPLE-VR-ORCH] safe-mode: SteamVR blocked our driver at launch (previous vrserver crash); restarting SteamVR once"sv;
            set_state(state_e::quit_steamvr);
            t0 = steady::now();
            const auto q = platform::quit_steamvr(false);
            const bool quit = q == platform::quit_e::exited || q == platform::quit_e::not_running;
            step("quit-steamvr", quit, "safe-mode-retry", t0);
            if (!quit) {
              return fail(VIPLE_VR_STATE_CODE_SAFE_MODE, "steamvr did not exit after safe-mode block");
            }
            set_state(state_e::guard);
            t0 = steady::now();
            const auto g2 = platform::guard_apply();  // 清掉 blocked_by_safe_mode（vrserver 已不在跑）
            if (g2.result != platform::guard_e::ok) {
              step("guard", false, g2.detail, t0);
              return fail(g2.result == platform::guard_e::no_user ? VIPLE_VR_STATE_CODE_NO_USER_SESSION : VIPLE_VR_STATE_CODE_GUARD_FAILED, g2.detail);
            }
            step("guard", true, g2.detail + (g2.safe_mode_blocked ? " safeModeUnblocked=1" : ""), t0);
            launch_t0 = steady::now();  // WAIT_HMD 的 45 s 從重啟起算
            continue;
          }
          if (!waited_ok) {
            step("wait-driver", false, "timeout", t0);
            const auto s = bridge::status();
            return fail(s.last_reject_reason == VRIPC_REJ_ADAPTER_MISMATCH ? VIPLE_VR_STATE_CODE_ADAPTER_MISMATCH : VIPLE_VR_STATE_CODE_HMD_TIMEOUT, "driver not ready in 30 s");
          }
          if (bridge::status().abi_mismatch_seen) {
            return fail(VIPLE_VR_STATE_CODE_ABI_MISMATCH_RESTART, "abi mismatch");
          }
          step("wait-driver", true, std::format("gen={}", bridge::status().generation), t0);
          t_driver_ready = steady::now();
          break;
        }

        // 10 WAIT_HMD（自 LAUNCH 起累計 45 s；§VR-REARM 只等 k_rearm_wait、§VR-REUSE-IDLE 只等 k_rearm_idle_wait_ms）
        set_state(state_e::wait_hmd);
        t0 = steady::now();
        const auto left = 45s - std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - launch_t0);
        constexpr auto k_rearm_wait = 10s;
        const auto hmd_wait = rearm_idle ? std::chrono::milliseconds(orch_gate::k_rearm_idle_wait_ms) :
                              rearm      ? std::chrono::milliseconds(k_rearm_wait) :
                                           std::max<std::chrono::milliseconds>(left, 5s);
        if (!wait_for(hmd_wait, []() {
              const auto s = bridge::status();
              return s.hmd_presenting || s.other_hmd == VRIPC_OTHER_HMD_PRESENT || s.degraded_code != 0;
            })) {
          if (stop_requested()) {
            return;
          }
          if (rearm_idle) {
            // §VR-REUSE-IDLE：沿用的 SteamVR 沒有恢復 Present（V5 S0 那種情況）→ 照舊重啟，這一場不失敗
            step("wait-hmd", false, "rearm-idle: no present - restarting SteamVR", t0);
            if (!fall_back_to_restart()) {
              return;
            }
            launch_t0 = steady::now();
            continue;
          }
          if (rearm) {
            step("wait-hmd", false, "rearm: no present", t0);
            return fail(VIPLE_VR_STATE_CODE_STEAMVR_RESTART_REQUIRED, "our HMD stayed in standby after re-arm and a VR app is running");
          }
          step("wait-hmd", false, "timeout", t0);
          return fail(VIPLE_VR_STATE_CODE_HMD_TIMEOUT, "no HMD_PRESENTING in 45 s");
        }
        if (rearm) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] rearm from standby ok (" << (rearm_idle ? "SteamVR reused, no restart" : "VR app kept running") << ") ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
        }
        {
          const auto s = bridge::status();
          if (s.other_hmd == VRIPC_OTHER_HMD_PRESENT) {
            return fail(VIPLE_VR_STATE_CODE_OTHER_HMD_ACTIVE, "device 0 is " + s.other_hmd_system);
          }
          if (s.degraded_code) {
            return fail(VIPLE_VR_STATE_CODE_DRIVER_DEGRADED, std::format("degraded=0x{:x}", s.degraded_code));
          }
        }
        break;
      }
      step("wait-hmd", true, "", t0);
      t_hmd_present = steady::now();

      // 11 LAUNCH_APP
      std::string launch_hook_cmd;  // §VR-LAUNCH-HOOK
      steady::time_point launch_hook_at {};
      std::string launch_hook_exe;  // 非空＝還在等這個程序出現
      int launch_hook_delay_s = 0;
      bool launch_hook_ran = false;
      uint32_t hooked_scene_pid = 0;  // 注入之後 driver 回報的場景程式（＝那款遊戲）
      uint64_t hooked_scene_start = 0;  // §REVIEW-1213 M24：記下 PID 當下那個程序的建立時刻
      set_state(state_e::launch_app);
      t0 = steady::now();
      if (stop_requested()) {
        return;  // §REVIEW-1111：HMD 早就在呈現時上面的等待會直接成立、不看停止要求；取消了就不要再把遊戲開起來
      }
      // §VR-HOST-ACTION：開遊戲之後、遊戲接上 SteamVR 之前讀 Steam 的 console_log（規格第 2 節）；watch 在
      // send_app_launch() 裡開始
      if (job.hold_attach) {
        // 頭盔回來接 ready 的 HOLD：遊戲已經開著、接上了 SteamVR（CONFLICT 照「接回執行中遊戲」的規則重新 arm）
        step("launch-app", true, "hold attach: the game is already running - not launching it again", t0);
      } else if (!job.app.vr_class && !job.app.vr_launch_url.empty()) {
        const bool ok = send_app_launch();
#ifdef _WIN32
        if (steamvr_launch_blocked) {
          return;  // 使用者在等上一場結束時按了停止
        }
#endif
        step("launch-app", ok, ok ? ""s : "open_url"s, t0);  // 不致命
        // §VR-LAUNCH-HOOK：這款遊戲設定了「啟動後指令」（例：UEVR 注入器）→ 記下到期時間，在下面的 ACTIVE 迴圈裡執行。
        // 放在迴圈裡而不是另開執行緒：場次在延遲期間結束就自然不會執行。
        if (ok && !job.app.steam_app_id.empty()) {
          for (auto &h : shortcuts::parse_hooks(config::vr.launch_hooks, [](const std::string &) {})) {
            if (h.app_id == job.app.steam_app_id) {
              if (h.wait_exe.empty()) {
                BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << h.app_id << " scheduled in " << h.delay_s << " s";
              } else {
                BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << h.app_id << " waiting for " << h.wait_exe << " (+" << h.delay_s << " s)";
              }
              launch_hook_cmd = std::move(h.command);
              launch_hook_exe = std::move(h.wait_exe);
              launch_hook_delay_s = h.delay_s;
              launch_hook_at = app_launch_at + std::chrono::seconds {h.delay_s};
              break;
            }
          }
        }
      }

      // 12 ACTIVE（13 DRIVER_LOST）
#ifdef _WIN32
      g_display_probe.sample("pre-active", false);  // §LD-011：開場幾步（啟動 SteamVR、等 driver）之間有沒有變
#endif
      set_state(state_e::active);
      g_active_vrserver_pid = platform::vrserver_pid();  // §VR-REUSE-IDLE
      if (g_active_vrserver_pid != 0) {
        g_our_vrserver_pid.store(g_active_vrserver_pid, std::memory_order_relaxed);
      }
      const uint32_t compat_appid = (uint32_t) std::strtoul(job.app.steam_app_id.c_str(), nullptr, 10);
      std::string compat_buildid = compat_appid ? ::vr::compat::cached_buildid(compat_appid) : std::string();
#ifdef _WIN32
      if (compat_appid != 0 && compat_buildid.empty()) {
        compat_buildid = ::vr::compat::app_info(compat_appid, platf::win_vr::steam_install_dir(compat_appid)).buildid;
      }
#endif
      if (!compat_buildid.empty()) {
        outcome.data.build = compat_buildid;
      }
      ::vr::compat::reset_luma();
      bool compat_ok = false;
      bool steamvr_black_noted = false;
      std::optional<steady::time_point> steamvr_ok_since;
      ::vr::compat::black_judge_t steamvr_black_judge;
      std::optional<steady::time_point> steamvr_stream_t0;
      int64_t steamvr_streamed_ms = 0;
      double steamvr_fps_sum = 0.0;
      uint64_t steamvr_fps_n = 0;
      steady::time_point steamvr_fps_last {};
      // §VR-HOST-ACTION：HOLD 期間 stop() 不設停止要求（頭盔離開去開桌面串流），這個迴圈照跑、等遊戲接上 SteamVR
      bool holding = false;
      bool hold_ready_exit = false;  // 遊戲接上了：結束這一場（disarm），HOLD 留給頭盔回來接
      uint32_t hold_last_scene = 0;
#ifdef _WIN32
      std::string steamvr_seen_dialog;  // §VR-HOLD-STALE：記錄尚未回應的對話框，離開 ACTIVE 時還沒回答就記下
      // 不只逾時與取消：主機上關掉 SteamVR（driver 斷線）等任何一條離開的路，對話框都還留在主機桌面上
      const auto note_unanswered = util::fail_guard([&]() {
        if (!steamvr_game_connected && !steamvr_seen_dialog.empty()) {
          record_abandoned_dialog(steamvr_seen_dialog, compat_appid, watch.swallowed, true);
        }
      });
#endif
      bool launcht_logged = !app_launch_sent;  // §VR-LAUNCHT：這一場有送 steam:// 才記啟動分段
      uint32_t launcht_checked_pid = 0;
      // §VR-DUAL-AUTO（SteamVR 路徑＝Windows 單卡）：收集器在迴圈裡每 10 秒餵一次，收場由 guard 存。
      // 張數點是 bridge 的累計推幀數差 ÷ 實際間隔（和 runtime 路徑同一個算法；快照的 pushed_fps
      // 只涵蓋最近 1 s 視窗、會少算約一成，只供上面的 outcome 平均值與 log 用）。
#if defined(_WIN32) || defined(__linux__)
      ::vr::dualgpu::collector_t dual_collect_svr;
      const auto dual_collect_t0 = steady::now();
      steady::time_point dual_collect_last {};
      uint64_t dual_collect_svr_frames = 0;   // 上一次餵樣本時的累計推幀數與時刻（作廢的那一段靠它重對齊）
      double dual_collect_svr_frames_sec = 0.0;
      bool dual_collect_svr_have_frames = false;
      dual_lat_reader_t dual_collect_svr_lat;  // §VR-DUAL-AUTO：延遲窗口讀者（同 runtime 路徑）
      if (compat_appid != 0) {
        dual_collect_svr.begin(::vr::dualgpu::way_e::one, dual_auto_fingerprint(compat_buildid, job.neg.params),
                               job.neg.params.dual_gpu == dual_gpu_req_e::on, 0.0);
      }
      struct dual_collect_svr_guard_t {
        uint32_t appid;
        std::string buildid;
        const ::vr::dualgpu::collector_t &collector;
        ~dual_collect_svr_guard_t() {
          if (collector.begun()) {
            dual_auto_finish_collect(appid, buildid, collector);
          }
        }
      } dual_collect_guard {compat_appid, compat_buildid, dual_collect_svr};
#endif
      while (!stop_requested()) {
        {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 200ms);
        }
#ifdef _WIN32
        g_display_probe.sample("active", true);  // §LD-011：每 10 秒看一次，有變才印
#endif
        if (!launch_hook_cmd.empty() && !launch_hook_exe.empty() && platform::process_running(launch_hook_exe)) {
          BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << job.app.steam_app_id << ' ' << launch_hook_exe << " is running";
          launch_hook_exe.clear();
          launch_hook_at = steady::now() + std::chrono::seconds {launch_hook_delay_s};
        }
        if (!launch_hook_cmd.empty() && launch_hook_exe.empty() && steady::now() >= launch_hook_at) {
          const bool hook_ok = platform::run_launch_hook(launch_hook_cmd);
          BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] app=" << job.app.steam_app_id << " run " << (hook_ok ? "ok" : "failed");
          launch_hook_cmd.clear();
          launch_hook_ran = hook_ok;
        }
        const auto s = bridge::status();
        // §VR-COMPAT：SteamVR 路徑連續呈現 20 秒、已有場景程式且有不黑的畫面＝這一步可用（記 works step=steamvr）；
        // 若全黑於有效幀率期間累計滿 120 秒則記 black_frames（SteamVR 是最底一步，不收場、之後畫面正常照樣記可用）
        if (compat_appid != 0) {
          const auto now = steady::now();
          if (!holding && s.connected && !s.peer_is_selftest && s.hmd_presenting && s.scene_pid != 0) {
            if (!steamvr_stream_t0) {
              steamvr_stream_t0 = now;
              steamvr_fps_last = now;
            } else {
              steamvr_streamed_ms += std::chrono::duration_cast<std::chrono::milliseconds>(now - *steamvr_stream_t0).count();
              steamvr_stream_t0 = now;
            }
            outcome.data.streamed_sec = steamvr_streamed_ms / 1000;
            const auto ch_now = bridge::capture_health();
            if (now - steamvr_fps_last >= 1s) {
              steamvr_fps_last = now;
              if (ch_now.pushed_fps > 0) {
                steamvr_fps_sum += static_cast<double>(ch_now.pushed_fps);
                ++steamvr_fps_n;
                outcome.data.mean_fps = steamvr_fps_sum / static_cast<double>(steamvr_fps_n);
              }
            }
#if defined(_WIN32) || defined(__linux__)
            // §VR-DUAL-AUTO：每 10 秒餵一次收集器（這一格頭盔正在呈現、又有場景程式，worn 以 hmd_presenting 算）。
            // 每眼實際算圖像素照這一場 driver 實際套用的算圖比例（rscale 快照的 applied_pct）
            if (dual_collect_svr.begun() && (dual_collect_last.time_since_epoch().count() == 0 || now - dual_collect_last >= 10s)) {
              dual_collect_last = now;
              const auto snap = ::vr::rscale::snapshot();
              const auto esz = ::vr::rscale::eye_size(job.neg.params.eye_width, job.neg.params.eye_height, snap.applied_pct,
                                                      config::vr.render_target_max);
              ::vr::dualgpu::sample_t s;
              s.now_sec = std::chrono::duration<double>(now - dual_collect_t0).count();
              // 累計差 ÷ 實際間隔；跨 session（計數歸零）與沒有新張的那一段作廢，基準照樣更新成這一次
              const uint64_t frames_now = ::vr::dualgpu_latency::encoded_total().load(std::memory_order_relaxed);
              const auto cum_fps = dual_collect_svr_have_frames
                ? ::vr::capture::cumulative_fps(dual_collect_svr_frames, dual_collect_svr_frames_sec, frames_now, s.now_sec)
                : std::nullopt;
              dual_collect_svr_frames = frames_now;
              dual_collect_svr_frames_sec = s.now_sec;
              dual_collect_svr_have_frames = true;
              s.fps = cum_fps.value_or(-1.0);
              s.eye_pixels = esz.w > 0 && esz.h > 0 ? static_cast<uint64_t>(esz.w) * static_cast<uint64_t>(esz.h) : 0;
              s.panel_hz = job.neg.params.hz;
              s.latency_p95_ms = dual_collect_svr_lat.read();  // 最近一個完整 10 秒窗口的 p95；過期／換場次是未知
              s.has_new_frames = cum_fps.has_value();
              s.worn = true;
              dual_collect_svr.feed(s);
            }
#endif
            if (!compat_ok) {
              if (!steamvr_ok_since) {
                steamvr_ok_since = now;
              } else {
                const int64_t cont_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - *steamvr_ok_since).count();
                ::vr::compat::active_obs_t obs;
                obs.since_hello_ms = cont_ms;
                obs.game_alive = true;
                obs.streamed_ms = cont_ms;
                const ::vr::compat::luma_state_t ls = ::vr::compat::luma_state();
                obs.luma_available = ls.available;
                obs.luma_bright_seen = ls.bright_seen;
                obs.luma_dark_ms = ::vr::compat::judge_black_step(
                  steamvr_black_judge, {cont_ms, ls.available, ls.bright_seen, static_cast<double>(ch_now.pushed_fps)});
                obs.floor = true;
                const ::vr::compat::verdict_t v = ::vr::compat::evaluate_active(obs);
                if (v.kind == ::vr::compat::verdict_e::healthy) {
                  compat_ok = true;
                  outcome.healthy = true;
                  ::vr::compat::record_ok(compat_appid, job.app.name, ::vr::compat::step_e::steamvr, compat_buildid);
                } else if (v.kind == ::vr::compat::verdict_e::note && !steamvr_black_noted) {
                  steamvr_black_noted = true;
                  outcome.add_check(v.check);
                  BOOST_LOG(warning) << "[VIPLE-VR-COMPAT] " << v.reason << " (step steamvr is the last one here - not ending the session)";
                }
              }
            }
          } else {
            steamvr_stream_t0.reset();
            steamvr_ok_since.reset();
            if (!compat_ok) {
              ::vr::compat::reset_luma();
              steamvr_black_judge = {};
            }
          }
        }
        // §VR-LAUNCHT：遊戲第一次成為 SteamVR 的場景程式時記一行啟動分段（各段 ms；沒經過的段記 -1）。
        // 遊戲行程的建立時刻用 process_start_id（Windows 是 FILETIME），拆出「Steam 的 LaunchApp 流程」與「遊戲自己初始化」。
        if (!launcht_logged && s.scene_pid != 0 && s.scene_pid != launcht_checked_pid) {
          launcht_checked_pid = s.scene_pid;
          const auto a = ::vr::padmode::resolve_pid(s.scene_pid);
          if (a && a->appid == job.app.steam_app_id) {
            launcht_logged = true;
            const auto now = steady::now();
            const auto ms_between = [](steady::time_point from, steady::time_point to) -> long long {
              return from == steady::time_point {} || to == steady::time_point {} ? -1LL : (long long) std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
            };
            long long launch_to_proc = -1;
            long long proc_to_scene = -1;
#ifdef _WIN32
            if (const uint64_t ft = platform::process_start_id(s.scene_pid); ft > 116444736000000000ull && app_launch_wall_ms > 0) {
              const int64_t proc_wall_ms = static_cast<int64_t>((ft - 116444736000000000ull) / 10000ull);
              const int64_t now_wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
              launch_to_proc = proc_wall_ms - app_launch_wall_ms;
              proc_to_scene = now_wall_ms - proc_wall_ms;
            }
#endif
            BOOST_LOG(info) << "[VIPLE-VR-LAUNCHT] app=" << job.app.steam_app_id << " pid=" << s.scene_pid
                            << " start->steamvr=" << ms_between(session_t0, t_steamvr_up) << " start->driver=" << ms_between(session_t0, t_driver_ready)
                            << " start->hmd=" << ms_between(session_t0, t_hmd_present) << " start->launch=" << ms_between(session_t0, app_launch_at)
                            << " launch->proc=" << launch_to_proc << " proc->scene=" << proc_to_scene << " launch->scene=" << ms_between(app_launch_at, now)
                            << " start->scene=" << ms_between(session_t0, now);
          }
        }
        if (launch_hook_ran && s.scene_pid != 0 && s.scene_pid != hooked_scene_pid) {
          hooked_scene_pid = s.scene_pid;
          hooked_scene_start = platform::process_start_id(s.scene_pid);  // §REVIEW-1213 M24
        }
        if (watch.on || holding) {
          // 遊戲接上 SteamVR＝SteamVR 的場景程式是這款遊戲（和 Steam 看門狗的 §VR-EXIT-FAST 同一個判斷）
          bool game_up = false;
          if (s.scene_pid != 0 && s.scene_pid != hold_last_scene) {
            hold_last_scene = s.scene_pid;
            const auto a = ::vr::padmode::resolve_pid(s.scene_pid);
            game_up = a && a->appid == job.app.steam_app_id;
          }
          if (game_up) {
#ifdef _WIN32
            steamvr_game_connected = true;
            steamvr_seen_dialog.clear();
            g_abandoned_dialog.reset();
#endif
            watch.end();
            if (holding && hold_mark_ready()) {
              hold_ready_exit = true;
              hold_scope.keep = true;
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] the game is in VR (scene pid=" << s.scene_pid
                              << ") - ending this stream; the next VR launch of this app from the same headset re-arms without relaunching";
              break;
            }
          }
          for (const auto &ev : watch.poll()) {
            if (ev.kind == host_action::event_t::kind_e::needs_user) {
#ifdef _WIN32
              steamvr_seen_dialog = ev.task;
#endif
              holding = hold_enter(job, ev.task, true) || holding;
            } else if (ev.kind == host_action::event_t::kind_e::user_responded) {
#ifdef _WIN32
              steamvr_seen_dialog.clear();
              g_abandoned_dialog.reset();
#endif
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] continues: the user answered " << ev.task << " on the host";
            } else if (ev.kind == host_action::event_t::kind_e::steam_busy) {
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] Steam is busy with " << ev.task << " before it starts the game - waiting";
            }
          }
          if (holding) {
            const auto h = hold_tick();
            if (h.end != host_action::hold_end_e::none) {
              BOOST_LOG(info) << "[VIPLE-VR-HOLD] " << host_action::end_name(h.end) << " - ending the session like a normal stop";
              g_hold_release_now.store(true);
              break;
            }
          }
        }
        if (s.degraded_code) {
          return fail(VIPLE_VR_STATE_CODE_DRIVER_DEGRADED, std::format("degraded=0x{:x}", s.degraded_code));
        }
        if (!s.connected || s.peer_is_selftest) {
          set_state(state_e::driver_lost);
          t0 = steady::now();
          const auto reconnected = []() {
            const auto x = bridge::status();
            return x.connected && x.ready && !x.peer_is_selftest;
          };
          wait_for(10s, [&]() {
            return reconnected() || platform::vrserver_pid() == 0;
          });
          if (stop_requested()) {
            break;
          }
          if (!reconnected()) {
            // §VR-EXIT（2026-10-04）：使用者在 host 的 SteamVR 主控台按「退出 VR」→ vrserver 結束 → driver 斷線。以前等 10 s
            // 後自動重開 SteamVR（當成當掉），Frame 上畫面亂閃、使用者出不去。SteamVR 不在了就正常結束這個 session：
            // run_session 正常返回 → STOPPING → active() 變 false → proc.running() 回 0 → control 迴圈送 graceful
            // termination，client 不跳錯誤。SteamVR 真的當掉時遊戲也已經跟著結束，重開 SteamVR 接不回遊戲。
            if (platform::vrserver_pid() == 0) {
              step("driver-lost", true, "steamvr closed on host - ending session", t0);
              return;
            }
            step("driver-lost", false, "no reconnect", t0);
            return fail(VIPLE_VR_STATE_CODE_DRIVER_LOST, "driver lost");
          }
          step("driver-lost", true, "reconnected", t0);
          set_state(state_e::active);
        }
      }
      // §VR-LAUNCH-HOOK：被注入成 VR 的平面遊戲（例：Palworld＋UEVR）在我們的 HMD 進 standby 的瞬間會當掉
      // （2026-11-28 實測：場次結束 1 秒內 access violation），Unreal 的當機回報視窗留在主機桌面上，Steam 以為遊戲還在跑、
      // 下一次啟動開不起來。收場前先把它結束（原生 VR 遊戲不動，照舊留著給斷線後接回）。
      if (hooked_scene_pid != 0 && !hold_ready_exit) {  // §VR-HOST-ACTION：ready 的遊戲留給頭盔回來接
        // §REVIEW-1213 M24：原本只拿記下的 PID 去 OpenProcess＋TerminateProcess。遊戲中途結束、PID 被別的程序重用時會殺錯；
        // 改成核對建立時刻（同 run_direct_session 握 handle 的做法），不是當初那個程序就不動
        const bool killed = platform::terminate_pid_if_same(hooked_scene_pid, hooked_scene_start);
        BOOST_LOG(info) << "[VIPLE-VR-LAUNCH-HOOK] session ending: closing injected game pid=" << hooked_scene_pid << (killed ? " ok" : " failed");
      }
#endif
    }

    /// 現在的當地牆上時間，換成 orch_gate::civil_seconds() 的尺度（跟 Steam log 開頭的時間比）
    int64_t local_civil_now() {
      const std::time_t t = std::time(nullptr);
      std::tm tm {};
#ifdef _WIN32
      localtime_s(&tm, &t);
#else
      localtime_r(&t, &tm);
#endif
      return orch_gate::civil_seconds(tm.tm_year + 1900, static_cast<unsigned>(tm.tm_mon + 1), static_cast<unsigned>(tm.tm_mday),
                                      static_cast<unsigned>(tm.tm_hour), static_cast<unsigned>(tm.tm_min), static_cast<unsigned>(tm.tm_sec));
    }

    /// SteamVR（vrserver）啟動的時刻，同上的尺度；沒在跑回 -1
    int64_t steamvr_start_civil() {
      const uint32_t up = platform::vrserver_uptime_ms();
      return up == 0 ? -1 : local_civil_now() - static_cast<int64_t>(up / 1000);
    }

    /// §VR-YIELD-STEAMLINK（2026-10-30，Frame 實測）：頭盔改用 Steam 內建串流時，host 的 Steam 每次嘗試都會重新初始化
    /// Valve 網卡的 VR 模式，remote_connections.txt 多一行 `CRemoteClientDongle::OnRemoteClientUSBTriggerHotplug`
    /// （失敗時再記 `CRemoteClientJobStartStream timed out`）。回傳尾端最後一行這類紀錄（沒有回空字串），
    /// 跟等待開始時記下的那一行不同＝等待期間使用者在頭盔上要了 Steam 串流
    std::string last_steamlink_request_line() {
      const std::string tail = platform::steamvr_log_tail("remote_connections.txt", 16 * 1024);
      size_t best = std::string::npos;
      for (const char *key : {"OnRemoteClientUSBTriggerHotplug", "CRemoteClientJobStartStream"}) {
        const size_t at = tail.rfind(key);
        if (at != std::string::npos && (best == std::string::npos || at > best)) {
          best = at;
        }
      }
      if (best == std::string::npos) {
        return {};
      }
      const size_t b = tail.rfind('\n', best);
      const size_t e = tail.find('\n', best);
      return tail.substr(b == std::string::npos ? 0 : b + 1, (e == std::string::npos ? tail.size() : e) - (b == std::string::npos ? 0 : b + 1));
    }

    /// §VR-RESTORE-IDLE（2026-10-04，Frame 實測）：session 結束後 SteamVR 還開著時 guard 還原不了——host 的
    /// `forcedDriver` 還是 viplestream、vrlink 被我們關著，使用者改用 Steam 自己的串流就開不起來。我們的 HMD 在 standby、
    /// 沒有 VR 遊戲在跑滿 k_idle_quit 就結束 SteamVR（下一個維護 tick 還原設定）。遊戲還在跑時不動（留給斷線後接回）；
    /// §VR-REUSE-IDLE：等待的這 30 秒內重開的場次沿用這個 SteamVR（CONFLICT 的 rearm_idle）；過了才關，之後的場次照舊重新啟動。
    void idle_quit_steamvr(state_e st) {
      static steady::time_point idle_since {};
      constexpr auto k_idle_quit = 30s;
      const auto bs = bridge::status();
      const auto c = platform::cached_conflicts();
      // 遊戲結束後 RunningAppID 常變成 SteamVR 本身（250820，也在 vrmanifest 裡）——那不算還有遊戲在跑
      const bool game_running = c.vr_app_running && c.running_app_id != platform::k_steamvr_app_id;
      const bool pending = st == state_e::restore_pending && platform::guard_pending() && platform::vrserver_pid() != 0;
      const bool idle_ours = pending && bs.connected && !bs.peer_is_selftest && !bs.hmd_presenting && !game_running;
      const auto now = steady::now();
      // §VR-RESTORE-CAP（2026-10-30，Frame 實測）：session 結束、遊戲也退出了，idle-quit 卻 7 分鐘沒觸發，guard 一直套著，
      // 使用者改用 Steam 內建串流開不起來。原因當時沒有 log 可查 → 等待中每 30 秒記一次是哪個條件擋住；另外加上限：
      // 沒有遊戲 90 秒、遊戲還在跑（留給斷線接回）2 分鐘，到了就照樣結束 SteamVR 讓 guard 還原。自我測試連著時不動。
      static steady::time_point pending_since {};
      static steady::time_point last_why {};
      constexpr auto k_cap_idle = 90s;
      constexpr auto k_cap_game = 2min;  // 10-30：頭盔沒電斷線、遊戲還開著，5 分鐘內使用者改開 Steam 內建串流都會失敗 → 縮成 2 分鐘
      static std::string steamlink_baseline;
      static steady::time_point last_steamlink_check {};
      // §REVIEW-1103（B041-1）：RESTORE_PENDING 期間頭盔重連（§VR-REARM）時 run_session 會直接接手、不跑 maintenance，
      // pending_since 留著第一段的時間；第二段結束一回到 RESTORE_PENDING，cap 立刻成立、馬上關 SteamVR（含還在跑的遊戲），
      // 重連窗口等於沒有。新 session 開始就把計時歸零，從這一段結束才重新起算。
      if (g_idle_quit_reset) {
        g_idle_quit_reset = false;
        pending_since = {};
        idle_since = {};
      }
      if (!pending || bs.peer_is_selftest) {
        pending_since = {};
        idle_since = {};
        return;
      }
      // §VR-HOST-ACTION（Windows）：ready 的 HOLD 在等頭盔回來接——遊戲與 SteamVR 都留著，由 HOLD 自己的 2 分鐘上限決定。
      // HOLD 被取消或逾時時（g_hold_release_now）不再等閒置時間，直接照一般收場關 SteamVR（連同遊戲）
      if (hold_active()) {
        pending_since = {};
        idle_since = {};
        return;
      }
      const bool hold_released = g_hold_release_now.exchange(false);
      if (pending_since == steady::time_point {}) {
        pending_since = now;
        steamlink_baseline = last_steamlink_request_line();
        last_steamlink_check = now;
      }
      // §VR-YIELD-STEAMLINK：沒有 VR 串流連著（HMD 不在顯示）時，使用者在頭盔上要了 Steam 串流就立刻讓路
      bool steamlink_wanted = false;
      if (!bs.hmd_presenting && now - last_steamlink_check >= 2s) {
        last_steamlink_check = now;
        const std::string line = last_steamlink_request_line();
        const bool changed = !line.empty() && line != steamlink_baseline;
        // §VR-YIELD-STEAMLINK（2026-12-06 修正）：SteamVR 自己啟動時 Steam 也會寫一行 hotplug（約啟動後 2 秒）。場次很短時
        // 那一行晚於基準線，原本結束 2 秒就被當成頭盔要了 Steam 串流、連遊戲一起關掉。SteamVR 啟動後 15 秒內寫的不算；
        // 讀不到時間時照舊算。啟動時刻用 vrserver 的行程建立時間（server 重啟後也拿得到）
        const int64_t line_t = changed ? orch_gate::steam_log_line_time(line) : -1;
        const int64_t start_t = changed ? steamvr_start_civil() : -1;
        if (orch_gate::steamlink_request(changed, line_t, start_t)) {
          steamlink_wanted = true;
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] idle-quit: Steam Link VR request seen while waiting - yielding SteamVR now";
        } else if (changed) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] idle-quit: hotplug line written " << (line_t - start_t)
                          << " s after SteamVR started - SteamVR's own startup, not a Steam Link request";
          steamlink_baseline = line;  // 同一行只記一次
        }
      }
      const bool capped = hold_released || steamlink_wanted || now - pending_since >= (game_running ? k_cap_game : k_cap_idle);
      if (!idle_ours && !capped) {
        idle_since = {};
        if (now - last_why >= 30s) {
          last_why = now;
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] idle-quit waiting: connected=" << bs.connected << " presenting=" << bs.hmd_presenting
                          << " game=" << (game_running ? c.running_app_id : 0u)
                          << " pending=" << std::chrono::duration_cast<std::chrono::seconds>(now - pending_since).count() << "s";
        }
        return;
      }
      if (!capped) {
        if (idle_since == steady::time_point {}) {
          idle_since = now;
          return;
        }
        if (now - idle_since < k_idle_quit) {
          return;
        }
      }
      idle_since = {};
      pending_since = {};
      // §REVIEW-1111：st 是進 maintenance 時抄下來的。這中間（上面等了幾十秒的條件、下面等 SteamVR 退出）使用者可能
      // 已經重新 /launch：start() 把狀態改成 PRECHECK、排了新的 job。那時再關 SteamVR 會把要留給新 session 的遊戲一起關掉。
      const auto superseded = []() {
        std::lock_guard lk(g_mtx);
        return g_pending.has_value() || cur() != state_e::restore_pending;
      };
      if (superseded()) {
        return;
      }
      const auto t0 = steady::now();
      // §QUIT-SETTLE。§VR-RELAUNCH：等的期間有新的 /launch 就放手（原本最久卡 20 秒，新的 job 排著沒人取）
      if (!settle_steamvr(superseded) || superseded()) {
        return;
      }
      bool quit = false;
      if (bs.hmd_added) {
        g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
        bridge::request_steamvr_quit();
        quit = wait_for(5s, [&superseded]() {
          return platform::vrserver_pid() == 0 || superseded();
        });
        if (platform::vrserver_pid() != 0 && superseded()) {
          step("idle-quit-steamvr", false, "new session requested while quitting - not forcing", t0);
          return;
        }
        quit = platform::vrserver_pid() == 0;
      }
      if (!quit) {
        // §REVIEW-1215 R028：不修——最後一次檢查到送出結束要求之間，新場次仍可能排進來而用到正在關的 SteamVR；
        // 用旗標擋住 start() 會讓這時候的啟動要求等到 SteamVR 關完（最長約 10 秒）之後回 busy，比現在重新帶起來更差。
        g_quitting_vrserver_pid.store(platform::vrserver_pid(), std::memory_order_relaxed);
        const auto q = platform::quit_steamvr(false);
        quit = q == platform::quit_e::exited || q == platform::quit_e::killed || q == platform::quit_e::not_running;
      }
      step("idle-quit-steamvr", quit,
           steamlink_wanted ? "Steam Link VR requested" :
           hold_released    ? "host-action hold ended" :
           capped           ? (game_running ? "cap reached, VR app left running" : "cap reached") :
                              "no VR app, HMD in standby",
           t0);
    }

    /**
     * @brief §VR-HOST-ACTION（Windows 的 ready）：run_session 已經返回、HOLD 還在等頭盔回來接。在維護裡看結束條件：
     *        取消、2 分鐘逾時、SteamVR 連續 3 輪（約 6 秒）不在了（遊戲跟著它走了）。遊戲自己結束而 SteamVR 還開著的情況
     *        不另外判斷（Steam 的 RunningAppID 在 VR 遊戲啟動時會在 SteamVR 與遊戲之間切換，拿來判斷容易誤收），交給 2 分鐘上限。
     *        Linux 的 HOLD 一律在 run_linux_session 裡處理，這裡不會看到。
     */
    void hold_tick_idle(state_e st) {
      static int gone_rounds = 0;
      if (st != state_e::restore_pending && st != state_e::idle && st != state_e::error) {
        gone_rounds = 0;
        return;
      }
      if (!hold_active()) {
        gone_rounds = 0;
        return;
      }
      gone_rounds = platform::vrserver_pid() != 0 ? 0 : gone_rounds + 1;
      if (gone_rounds >= 3) {
        gone_rounds = 0;
        hold_clear("SteamVR is no longer running");
        g_hold_release_now.store(true);
        return;
      }
      const auto h = hold_tick();
      if (h.end != host_action::hold_end_e::none) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] " << host_action::end_name(h.end) << " - closing SteamVR and the game like a normal session end";
        g_hold_release_now.store(true);
      }
    }

    /// 維護（IDLE／RESTORE_PENDING／ERROR 時）：環境、衝突快取、guard 還原
#ifdef _WIN32
    /// 靜音包裝：避免 maintenance 每 30 秒呼叫 oddeye_guard_restore 時由內部 ops.log 洗版，統一由外層依結果變化與 10 分鐘節流輸出單行 log
    class quiet_win_guard_ops_t final: public platf::win_vr::guard_ops_t {
    public:
      explicit quiet_win_guard_ops_t(platf::win_vr::guard_ops_t &inner):
          inner_(inner) {}

      platf::win_vr::reg_value_t reg_get(const std::string &key, const std::string &value) override {
        return inner_.reg_get(key, value);
      }
      bool reg_key_exists(const std::string &key) override {
        return inner_.reg_key_exists(key);
      }
      bool reg_set(const std::string &key, const std::string &value, const platf::win_vr::reg_value_t &v, std::string *why) override {
        return inner_.reg_set(key, value, v, why);
      }
      bool reg_delete_value(const std::string &key, const std::string &value, std::string *why) override {
        return inner_.reg_delete_value(key, value, why);
      }
      bool reg_delete_key_if_empty(const std::string &key) override {
        return inner_.reg_delete_key_if_empty(key);
      }
      platf::win_vr::io_e read_file(platf::win_vr::zone_e z, const std::filesystem::path &p, size_t cap, std::string &out, std::string *why) override {
        return inner_.read_file(z, p, cap, out, why);
      }
      platf::win_vr::io_e write_file(platf::win_vr::zone_e z, const std::filesystem::path &p, const std::string &data, std::string *why) override {
        return inner_.write_file(z, p, data, why);
      }
      platf::win_vr::io_e create_new_file(platf::win_vr::zone_e z, const std::filesystem::path &p, const std::string &data, std::string *why) override {
        return inner_.create_new_file(z, p, data, why);
      }
      platf::win_vr::io_e remove_file_if(platf::win_vr::zone_e z, const std::filesystem::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why) override {
        return inner_.remove_file_if(z, p, cap, match, why);
      }
      platf::win_vr::io_e stat(platf::win_vr::zone_e z, const std::filesystem::path &p) override {
        return inner_.stat(z, p);
      }
      platf::win_vr::io_e create_dir(platf::win_vr::zone_e z, const std::filesystem::path &p, std::string *why) override {
        return inner_.create_dir(z, p, why);
      }
      platf::win_vr::io_e remove_dir_if_empty(platf::win_vr::zone_e z, const std::filesystem::path &p) override {
        return inner_.remove_dir_if_empty(z, p);
      }
      std::optional<std::filesystem::path> user_local_appdata() override {
        return inner_.user_local_appdata();
      }
      std::string user_sid() override {
        return inner_.user_sid();
      }
      void log(bool, const std::string &) override {}

    private:
      platf::win_vr::guard_ops_t &inner_;
    };

    std::string format_oddeye_guard_failure(const platf::win_vr::oddeye_guard_result_t &r) {
      std::string out = r.error.empty() ? "unknown error" : r.error;
      std::string reasons;
      size_t shown = 0;
      size_t total_failed = 0;
      for (const auto &it : r.items) {
        if (it.action != "failed") {
          continue;
        }
        ++total_failed;
        if (shown < 4) {
          if (!reasons.empty()) {
            reasons += ", ";
          }
          reasons += it.what;
          if (!it.detail.empty()) {
            reasons += ": " + it.detail;
          }
          ++shown;
        }
      }
      if (!reasons.empty()) {
        if (total_failed > shown) {
          reasons += ", ...";
        }
        out += " (" + reasons + ")";
      }
      return out;
    }

    void maintenance_win_oddeye_guard() {
      struct state_t {
        steady::time_point last_try {};
        bool has_last_try = false;
        std::string last_fail_key;
        steady::time_point last_fail_log {};
        bool has_last_fail_log = false;
      };
      static state_t s;
      const auto ops = platf::win_vr::make_system_guard_ops();
      const platf::win_vr::oddeye_guard_paths_t paths = platf::win_vr::oddeye_guard_system_paths();
      if (!platf::win_vr::oddeye_guard_pending(*ops, paths)) {
        s.last_fail_key.clear();
        s.has_last_fail_log = false;
        return;
      }
      const auto now = steady::now();
      if (s.has_last_try && (now - s.last_try < 30s)) {
        return;
      }
      s.last_try = now;
      s.has_last_try = true;
      quiet_win_guard_ops_t qops(*ops);
      platf::win_vr::restore_retry_t retry;
      retry.max_wait_ms = 0;  // maintenance 跑在編排執行緒，不可 sleep 等待鎖定的檔案
      const auto r = platf::win_vr::oddeye_guard_restore(qops, paths, retry);
      if (r.ok) {
        BOOST_LOG(info) << "[VIPLE-VR-GUARD] maintenance: restored the previous Windows runtime session's switch ok";
        s.last_fail_key.clear();
        s.has_last_fail_log = false;
        return;
      }
      const std::string fail_key = format_oddeye_guard_failure(r);
      if (!s.has_last_fail_log || fail_key != s.last_fail_key || (now - s.last_fail_log >= 10min)) {
        BOOST_LOG(warning) << "[VIPLE-VR-GUARD] maintenance: restored the previous Windows runtime session's switch incomplete: " << fail_key;
        s.last_fail_key = fail_key;
        s.last_fail_log = now;
        s.has_last_fail_log = true;
      }
    }
#endif

    void maintenance(steady::time_point &last_env) {
      if (steady::now() - last_env >= 60s) {
        last_env = steady::now();
        // 例行探測：adapter 沒變過就沿用上一次選到的，不必每分鐘對每張卡建一次 D3D11 device（PRECHECK 仍完整重選）
        platform::probe_environment(true, true);
      }
      // 這一輪要看的行程一次拍齊：下面三處原本各拍一次全系統快照，閒置時就是每 2 秒 3～4 次。
      // idle_quit_steamvr 裡的檢查與它之後的 guard 還原不用這一份、照舊現拍——那時 SteamVR 可能剛被我們結束。
      const auto procs = platform::snapshot_procs();
      // STEP0-3：vrserver 在跑時 bridge 一律知道合法 driver 宿主映像（server 重啟後 driver 才連得回來，
      // 否則衝突偵測會把我們自己的 SteamVR 當成 vrlink）
      if (procs.vrserver_pid != 0) {
        bridge::set_expected_driver_host_image(platform::expected_driver_host_image(procs));
      } else {
        g_our_vrserver_pid.store(0, std::memory_order_relaxed);
        g_quitting_vrserver_pid.store(0, std::memory_order_relaxed);
      }
      const auto bs = bridge::status();
      platform::detect_conflicts(bs.connected && !bs.peer_is_selftest, bs.other_hmd, procs);
      // §VR-LIST-FRESH（2026-12-01 實測）：app 清單原本只在 server 啟動時建一次，之後才裝好的 VR 遊戲（Steam 要到
      // SteamVR 下一次啟動才把它寫進 vrmanifest）一直被當成平面遊戲，頭盔點它就開出一個找不到頭盔的遊戲。
      // 每 15 秒比一次 Steam 的狀態，變了才重建。VR 場次進行中不會跑到這裡，場次一結束的第一輪就會比。
      {
        static steady::time_point last_list_check {};
        if (steady::now() - last_list_check >= 15s) {
          last_list_check = steady::now();
          proc::refresh_steam_if_changed();
        }
      }
      auto st = cur();
      if (st == state_e::error && now_ms() < g_error_until_ms.load()) {
        return;
      }
      // §VR-RELAUNCH：IDLE 卻有我們的 guard 套著、SteamVR 也還開著＝上一個 server（重啟前）開的 SteamVR 沒收。
      // 原本閒置關 SteamVR 只看 RESTORE_PENDING，重啟後就永遠不關、guard 也一直還原不了（2026-12-06 實測重啟後
      // 2 分 40 秒仍在）。改成 RESTORE_PENDING，交給下面的閒置關閉（沒有遊戲 30 秒、上限 90 秒；遊戲開著上限 2 分鐘）。
      if (orch_gate::adopt_orphan_steamvr(static_cast<uint8_t>(st), platform::guard_pending(), procs.vrserver_pid != 0, false)) {
        std::lock_guard lk(g_mtx);
        if (orch_gate::adopt_orphan_steamvr(static_cast<uint8_t>(cur()), true, true, g_pending.has_value())) {
          g_our_vrserver_pid.store(procs.vrserver_pid, std::memory_order_relaxed);
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] SteamVR pid=" << procs.vrserver_pid
                          << " is still running with our guard applied (left by an earlier server run) - closing it when idle";
          set_state(state_e::restore_pending);
          st = state_e::restore_pending;
        }
      }
      hold_tick_idle(st);
      idle_quit_steamvr(st);
      if (platform::guard_pending() && platform::vrserver_pid() == 0) {
        const auto t0 = steady::now();
        const auto g = platform::guard_restore();
        if (g.result != platform::guard_e::nothing_to_do) {
          step("guard-restore", g.result == platform::guard_e::ok, g.detail, t0);
        }
      }
#ifdef _WIN32
      // §VR-WIN-RUNTIME：開機未登入時 startup 刪不掉遊戲目錄裡的 DXVK，待使用者登入後由 maintenance 每 30 秒補還原一次（不阻塞）
      maintenance_win_oddeye_guard();
#endif
      // §REVIEW-1111：用現在的狀態判斷，而且新的 job 已經排進來（start() 把狀態改成 PRECHECK）就不要蓋回 IDLE
      // §REVIEW-1215 R028：判斷與寫入必須在同一次 g_mtx 臨界區內，否則中間排進來的 start() 設的 PRECHECK 會被蓋掉
      {
        const bool gp = platform::guard_pending();
        std::lock_guard lk(g_mtx);
        const auto now_st = cur();
        const bool stale = g_pending.has_value() || now_st != st;
        if (!stale && (st == state_e::error || (st == state_e::restore_pending && !gp))) {
          set_state(gp ? state_e::restore_pending : state_e::idle);
        }
      }
    }

    /// `--steamvr-driver uninstall`：install（DEPLOY＋REGISTER）的反向。只在編排執行緒、沒有編排進行中時呼叫
    unregister_result_t do_unregister() {
      unregister_result_t r;
      const auto t0 = steady::now();
      auto done = [&](bool ok, std::string reason) {
        r.ok = ok;
        r.reason = std::move(reason);
        step("unregister", ok, std::format("{}{}found={} guard_restored={}", r.reason, r.reason.empty() ? "" : " ", r.found, r.guard_restored ? 1 : 0), t0);
        return r;
      };
      // vrserver 在跑：它結束時會把記憶體中的設定寫回 vrsettings（guard 還原不了），driver DLL 也還被載入著
      if (platform::vrserver_pid() != 0) {
        return done(false, "steamvr-running");
      }
      // 先還原 guard：註冊拿掉之後 forcedDriver=viplestream 還留著的話，SteamVR 會找不到 HMD
      if (platform::guard_pending()) {
        const auto g = platform::guard_restore();
        if (g.result != platform::guard_e::ok && g.result != platform::guard_e::nothing_to_do) {
          return done(false, g.result == platform::guard_e::vrserver_running ? "steamvr-running"s :
                             g.result == platform::guard_e::no_user          ? "guard-restore:no-user"s :
                                                                               "guard-restore:" + g.detail);
        }
        r.guard_restored = g.result == platform::guard_e::ok;
      }
      const auto before = platform::registered_viplestream_drivers();
      if (!before) {
        return done(false, "openvrpaths-unreadable");
      }
      r.found = static_cast<int>(before->size());
      if (!before->empty()) {
        platform::remove_other_registrations(""s);  // keep 是空的＝全部移除
        const auto after = platform::registered_viplestream_drivers();
        if (!after || !after->empty()) {
          return done(false, "still-registered");
        }
      }
      // 已部署的版本目錄（<install>\config\steamvr\<ver>）：下一次 VR /launch 會從 <install>\steamvr 重新部署
      platform::prune_old_versions(""s);
      return done(true, ""s);
    }

    void thread_main() {
      platf::set_thread_name("vr_orchestrator");
      steady::time_point last_env {};
      // server 啟動時掃一遍：上次沒還原的 guard（§D.10）
      maintenance(last_env);
      for (;;) {
        std::optional<job_t> job;
        std::vector<job_t> aborted_jobs;
        std::optional<uint64_t> prewarm_seq;
        bool unreg = false;
        {
          std::unique_lock lk(g_mtx);
          g_cv.wait_for(lk, 2s, []() {
            return g_quit || g_pending.has_value() || !g_aborted_pending.empty() || g_kick || g_prewarm_req || g_unreg_req;
          });
          aborted_jobs.swap(g_aborted_pending);
          if (g_quit) {
            if (g_pending) {
              aborted_jobs.push_back(std::move(*g_pending));
              g_pending.reset();
            }
            lk.unlock();
            for (const auto &aj : aborted_jobs) {
              outcome_tracker_t out;
              out.init(aj);
              out.emit();
            }
            break;
          }
          // `--steamvr-driver uninstall`：job 已經排進來就不做（它馬上要部署、註冊），直接回覆
          if (g_unreg_req) {
            g_unreg_req = false;
            if (g_pending) {
              if (g_unreg_waiting) {
                g_unreg_done = unregister_result_t {false, "session-active"s};
              }
              g_cv.notify_all();
            } else {
              g_unreg_running = true;  // C12：取走就清要求，做的期間由這個旗標擋住新的呼叫
              unreg = true;
            }
          }
          // §PREWARM：job 已經排進來的話 PRECHECK 自己會完整探測，不必先探一次
          if (g_prewarm_req) {
            g_prewarm_req = false;
            if (!g_pending) {
              prewarm_seq = g_prewarm_seq;
            }
          }
          if (!prewarm_seq) {
            g_kick = false;  // 這一輪只做預先探測時留著，探完回到這裡再處理
          }
          if (g_pending) {
            job = std::move(g_pending);
            g_pending.reset();
            g_stop_req = false;
            g_in_session = true;  // §VR-RELAUNCH
          } else if (cur() == state_e::precheck) {
            // §REVIEW-1103（B041-2）：start() 設了 PRECHECK、執行緒還沒取走 job 就被 stop() 清掉（/launch 後立刻斷線或取消）。
            // 沒有人會再離開 PRECHECK，之後每次 start() 都因狀態不符被拒、VR 要重啟 server 才恢復 → 這裡復原。
            // start() 現在在鎖內同時設 g_pending 與 PRECHECK，鎖內看到「PRECHECK 但沒有 job」就一定是被取消的。
            // 在鎖內復原：放鎖後才改的話，中間插進來的新 start() 設的 PRECHECK 會被蓋掉
            BOOST_LOG(info) << "[VIPLE-VR-ORCH] start cancelled before run - leaving PRECHECK";
            set_session_steam_app_id({});
            set_state(platform::guard_pending() ? state_e::restore_pending : state_e::idle);
          }
        }
        for (const auto &aj : aborted_jobs) {
          outcome_tracker_t out;
          out.init(aj);
          out.emit();
        }
        if (prewarm_seq) {
          // §PREWARM：只探測環境、不跑這一輪維護——job 隨後就到，不讓它排在維護（行程快照、可能的 guard 還原）後面。
          // 完整探測（adapter 重選）：結果是給 PRECHECK 用的
          const auto t0 = steady::now();
          auto env = platform::probe_environment(true);
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] prewarm: environment probed ahead of PRECHECK ms="
                          << std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count();
          std::lock_guard lk(g_mtx);
          g_prewarm_done = prewarm_done_t {*prewarm_seq, std::move(env), steady::now()};
          continue;
        }
        if (unreg) {
          // 這時 job 一定是空的（上面在同一次鎖內看過）；做的期間排進來的 /launch 會在下一輪照常部署、註冊
          auto res = do_unregister();
          {
            std::lock_guard lk(g_mtx);
            g_unreg_running = false;
            // 呼叫端等到逾時已經走了（g_unreg_waiting 被它清掉）就不留結果；做的期間新的呼叫一律回 busy，
            // 所以這份結果只可能交給發出這一次要求的呼叫端
            if (g_unreg_waiting) {
              g_unreg_done = std::move(res);
            } else {
              BOOST_LOG(info) << "[VIPLE-VR-ORCH] unregister finished after the caller stopped waiting ok=" << (res.ok ? 1 : 0)
                              << " reason=" << (res.reason.empty() ? "-"s : res.reason);
            }
          }
          g_cv.notify_all();
        }
        if (job) {
          g_idle_quit_reset = true;  // §REVIEW-1103（B041-1）
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] start app=\"" << job->app.name << "\" vrClass=" << job->app.vr_class << " eye=" << job->neg.params.eye_width << 'x' << job->neg.params.eye_height
                          << " hz=" << job->neg.params.hz << " force=" << job->force << " session=" << log_guid(job->neg.guid);
          {
            // run_session 任何路徑返回都清掉，避免下一場沒有 Steam id 時還套用這一場的 shortcut
            struct session_id_clear_t {
              ~session_id_clear_t() {
                set_session_steam_app_id({});
              }
            } session_id_clear;
            set_session_steam_app_id(job->app.steam_app_id);
            run_session(*job);
            {
              std::lock_guard lk(g_mtx);
              g_session_ending = true;  // §VR-RELAUNCH：下面清 stop 要求之前就標記，start() 才會等而不是回 busy
            }
            // §VR-RSCALE-AUTO：run_session 返回＝這一場結束（成功、失敗或 client 斷線都一樣）。記住的值已經在
            // 決策時更新，這裡只停止判斷並把檔案寫回去；重複呼叫無害。
            ::vr::rscale::end_session();
          }
          if (cur() != state_e::error) {
            // 14 STOPPING → 15 RESTORE_PENDING（先清 stop 要求，wait_for 才會真的等 HMD_STANDBY）
            {
              std::lock_guard lk(g_mtx);
              g_stop_req = false;
            }
            set_state(state_e::stopping);
            bridge::set_armed(false);
#ifdef _WIN32
            if (!::vr::active()) {
              ::vr::mv_bridge::stop();
            }
#endif
            const bool standby = wait_for(1s, []() {
              return !bridge::status().hmd_presenting;
            });
            BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=disarm result=" << (standby ? "ok" : "fail") << " standby=" << standby;
            // §VR-REUSE-IDLE：記下「哪一個 SteamVR 行程、什麼時候乾淨進了 standby」，下一場短時間內重開時沿用它。
            // 這一場沒到 ACTIVE（例：還在等上一場遊戲關掉就被取消）而 SteamVR 還是同一個行程時，沿用原本的紀錄（時刻不更新）
            {
              const uint32_t vs = platform::vrserver_pid();
              if (standby && vs != 0 && vs == g_active_vrserver_pid) {
                g_standby_vrserver_pid = vs;
                g_standby_at = steady::now();
              } else if (!(standby && g_active_vrserver_pid == 0 && vs != 0 && vs == g_standby_vrserver_pid)) {
                g_standby_vrserver_pid = 0;
              }
              g_active_vrserver_pid = 0;
            }
            set_state(state_e::restore_pending);
          } else {
            g_active_vrserver_pid = 0;
            g_standby_vrserver_pid = 0;  // §VR-REUSE-IDLE：以錯誤結束的那一場不沿用
            std::lock_guard lk(g_mtx);
            g_stop_req = false;
          }
          // §VR-RELAUNCH：這一場收完了，在 start() 裡等它收場的 /launch 可以接手
          {
            std::lock_guard lk(g_mtx);
            g_in_session = false;
            g_session_ending = false;
          }
          g_cv.notify_all();
        }
        maintenance(last_env);
      }
      bridge::set_armed(false);
    }
  }  // namespace

  const char *state_name(state_e s) {
    switch (s) {
      case state_e::idle:
        return "IDLE";
      case state_e::precheck:
        return "PRECHECK";
      case state_e::deploy:
        return "DEPLOY";
      case state_e::reg:
        return "REGISTER";
      case state_e::conflict:
        return "CONFLICT";
      case state_e::quit_steamvr:
        return "QUIT_STEAMVR";
      case state_e::guard:
        return "GUARD";
      case state_e::arm:
        return "ARM";
      case state_e::launch_steamvr:
        return "LAUNCH_STEAMVR";
      case state_e::wait_driver:
        return "WAIT_DRIVER";
      case state_e::wait_hmd:
        return "WAIT_HMD";
      case state_e::launch_app:
        return "LAUNCH_APP";
      case state_e::active:
        return "ACTIVE";
      case state_e::driver_lost:
        return "DRIVER_LOST";
      case state_e::stopping:
        return "STOPPING";
      case state_e::restore_pending:
        return "RESTORE_PENDING";
      case state_e::error:
        return "ERROR";
    }
    return "?";
  }

  void init() {
    {
      std::lock_guard lk(g_mtx);
      if (g_running || !::vr::platform_supported()) {
        return;
      }
      g_quit = false;
      g_running = true;
#if defined(__linux__) || defined(_WIN32)
      {
        std::lock_guard llk(g_leftover_mtx);
        g_leftover_shutdown = false;
      }
#endif
      // §REVIEW-1215 R028：啟動時的 guard 還原必須在 g_thread 建立之前做完，否則會和 thread_main 第一次 maintenance
      // 同時還原同一份檔案與登錄值（兩邊都先檢查 pending 再還原，沒有共用鎖）
      // §VR-COMPAT：最早的一卡一眼失敗紀錄（vr_dualgpu_state.json）改名留作備份（只讀寫 server 自己的設定目錄）
      ::vr::compat::retire_legacy_records();
#if defined(__linux__)
      // §VR-GUARD：上一次 server 沒走到收場（被 kill、當機）留下的切換，照「內容仍是我們寫的才還原」補還原
      {
        const platf::linux_vr::guard_paths_t paths = linux_guard_paths();
        if (platf::linux_vr::guard_pending(paths)) {
          const auto r = platf::linux_vr::guard_restore(paths);
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] startup: restored the previous session's files " << (r.ok ? "ok" : "incomplete: " + r.error);
        }
      }
#endif
#ifdef _WIN32
      // §VR-WIN-RUNTIME：上一次 runtime 路徑的場次沒走到收場（server 當機、被 kill）留下的切換（HKLM ActiveRuntime、使用者的
      // vrpath、遊戲旁的 DXVK），照「仍是我們寫的才還原」補還原。不看 vr_windows_runtime_path：開過、當機、之後關掉設定也要還原
      {
        const auto ops = platf::win_vr::make_system_guard_ops();
        const platf::win_vr::oddeye_guard_paths_t paths = platf::win_vr::oddeye_guard_system_paths();
        if (platf::win_vr::oddeye_guard_pending(*ops, paths)) {
          const auto r = platf::win_vr::oddeye_guard_restore(*ops, paths);
          BOOST_LOG(info) << "[VIPLE-VR-GUARD] startup: restored the previous Windows runtime session's switch " << (r.ok ? "ok" : "incomplete: " + r.error);
        }
      }
#endif
      g_thread = std::thread(thread_main);
    }
    // 放掉 g_mtx 才設：不在自己的鎖裡去拿 bridge 的鎖
    bridge::set_event_sink(on_bridge_event);
  }

  void shutdown() {
    {
      std::lock_guard lk(g_mtx);
      if (!g_running) {
        return;
      }
      g_quit = true;
      g_stop_req = true;
    }
    // join 之前就拿掉：編排執行緒結束之後，bridge 不該再有東西往這裡叫
    bridge::set_event_sink(nullptr);
    g_cv.notify_all();
    if (g_thread.joinable()) {
      g_thread.join();
    }
#if defined(_WIN32) || defined(__linux__)
    stop_background_scans();  // §VR-SCAN-BACKGROUND：取消並等背景介面掃描結束（掃到一半也會很快看到取消）
#endif
#if defined(__linux__) || defined(_WIN32)
    {
      std::thread to_join;
      {
        std::lock_guard llk(g_leftover_mtx);
        g_leftover_shutdown = true;
        g_leftover_entries.clear();
        if (g_leftover_thread.joinable()) {
          to_join = std::move(g_leftover_thread);
        }
      }
      g_leftover_cv.notify_all();
      if (to_join.joinable()) {
        to_join.join();
      }
    }
#endif
    std::lock_guard lk(g_mtx);
    g_running = false;
  }

  bool running() {
    std::lock_guard lk(g_mtx);
    return g_running;
  }

  bool start(const negotiated_t &neg, const app_ref_t &app, bool force, uint64_t prewarm_token) {
    // §VR-HOST-ACTION（規格第 3.4 節）：HOLD 中只接受「同一個頭盔、同一個 app、而且已經 ready」——直接接上，
    // 不重開遊戲、不重切設定檔。其他 VR 啟動一律 busy（HOLD 還在等主機上的使用者，或是別人的）。
    bool hold_attach = false;
    bool relaunch = false;
    {
      std::lock_guard hl(g_hold_mtx);
      switch (host_action::start_gate(g_hold, neg.owner_uuid, app.app_id)) {
        case host_action::start_gate_e::normal:
          break;
        case host_action::start_gate_e::busy:
          BOOST_LOG(info) << "[VIPLE-VR-HOLD] start refused: a host-action hold is " << host_action::state_name(g_hold.state())
                          << (g_hold.owned_by(neg.owner_uuid) ? " for this headset (app " + app.app_id + ")" : std::string(" for another headset"));
          // §VR-HOLD-SWITCH（2026-12-08）：同一個頭盔改開另一款遊戲＝放棄等原本那一款。以前原本那一款的 HOLD 會一直佔著
          // （最久 10 分鐘），這期間這個頭盔開什麼都回 busy（12-08 無人測試：一款遊戲停在 EULA，後面幾款全部被擋）。
          // 取消要等編排執行緒收場（幾秒），這一次照舊回 busy，頭盔再開一次就進得去。
          if (g_hold.owned_by(neg.owner_uuid) && !g_hold.for_app(app.app_id) && g_hold.request_cancel(neg.owner_uuid)) {
            BOOST_LOG(info) << "[VIPLE-VR-HOLD] the same headset asked for another game - cancelling the hold it was waiting on";
            g_cv.notify_all();
          }
          return false;
        case host_action::start_gate_e::attach:
          // §REVIEW-1215 R028：這裡只記下可以接，還不能 attach()（會把 HOLD 改成 none）。等確定排得進 job 才消耗，
          // 中途 decide_start 回 busy／等待逾時或伺服器正在關閉時 HOLD 仍然留著等頭盔重試
          hold_attach = true;
          break;
        case host_action::start_gate_e::relaunch:
          relaunch = true;
          break;
      }
    }
    if (relaunch) {
      // §VR-HOLD-OLD-PROMPT：當成使用者結束了那一次；下面照 §VR-RELAUNCH 等它收完再接手
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] the same headset started the game again and there is nothing to answer on the host - replacing the waiting launch";
      {
        std::lock_guard lk(g_mtx);
        if (g_in_session) {
          g_stop_req = true;
        }
      }
      hold_clear("started again");
      g_cv.notify_all();
    }
    // 上一個 HOLD 結束時要求的「立刻關 SteamVR」只給那一次的收場用，不帶到這一場的結束
    g_hold_release_now.store(false);
    if (hold_attach) {
      g_end_code.store(0);
#if defined(__linux__)
      // Linux：編排執行緒停在 run_linux_session 的等待裡（runtime 已經連上），hold_tick() 取走接上的要求後進 ACTIVE。
      // 遊戲照最初那一次的參數在跑（IPC 已經下發），參數和這次 /launch 不同時只能記下來
      {
        std::lock_guard lk(g_mtx);
        if (!g_running || g_quit) {
          return false;
        }
        // §REVIEW-1215 R028：確認還在跑且要接受這次啟動才接上 HOLD（g_mtx -> g_hold_mtx 的唯一合法順序）
        {
          std::lock_guard hl(g_hold_mtx);
          if (!g_hold.attach(neg.owner_uuid, app.app_id)) {
            return false;
          }
        }
        if (g_cur_params && (g_cur_params->eye_width != neg.params.eye_width || g_cur_params->eye_height != neg.params.eye_height || g_cur_params->hz != neg.params.hz)) {
          BOOST_LOG(warning) << "[VIPLE-VR-HOLD] attach: the game keeps running at " << g_cur_params->eye_width << 'x' << g_cur_params->eye_height << '@'
                             << g_cur_params->hz << " (this launch asked for " << neg.params.eye_width << 'x' << neg.params.eye_height << '@' << neg.params.hz << ")";
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] attach: the headset is back for \"" << app.name << "\"";
      // 新的串流一連上就會收到目前的 STATE：先改掉 HOLD 時的 code 24
      publish(VIPLE_VR_STATE_ORCHESTRATING, progress_of(state_e::launch_app), VIPLE_VR_STATE_CODE_NONE);
      g_cv.notify_all();
      return true;
#endif
      // Windows：ready 時 run_session 已經結束（disarm），這裡照一般的 start() 排一場，CONFLICT 走「接回執行中遊戲」，
      // LAUNCH_APP 不再送啟動（job.hold_attach）
    }
    {
      // §VR-RELAUNCH（2026-12-06）：上一場正在收（stop 已要求、編排執行緒還沒收成 RESTORE_PENDING）就等它收完再接手，
      // 不回 503。等待在 HTTP 執行緒上、最多 k_wind_down_wait；編排執行緒收完會 notify。收場裡會久等的兩處
      // （§QUIT-SETTLE、§STEAM-RELAUNCH）都會被 stop 要求打斷：Windows 實際上多半在 1 秒內；Linux 還要等
      // Proton 的啟動外殼收尾，約 2～3 秒（vr_linux_game.h 的 terminate_game）。
      constexpr auto k_wind_down_wait = 10s;
      const auto wait_t0 = steady::now();
      bool waited = false;
      std::unique_lock lk(g_mtx);
      for (;;) {
        if (!g_running || g_quit) {
          return false;
        }
        const auto d = orch_gate::decide_start({static_cast<uint8_t>(cur()), g_pending.has_value(), g_stop_req, g_in_session, g_session_ending});
        if (d == orch_gate::start_e::busy) {
          return false;
        }
        if (d == orch_gate::start_e::wait) {
          const auto now = steady::now();
          if (!waited) {
            waited = true;
            BOOST_LOG(info) << "[VIPLE-VR-ORCH] start: previous session is still ending (state=" << state_name(cur()) << ") - waiting for it";
          }
          if (now - wait_t0 >= k_wind_down_wait) {
            BOOST_LOG(warning) << "[VIPLE-VR-ORCH] start: previous session still ending after "
                               << std::chrono::duration_cast<std::chrono::milliseconds>(now - wait_t0).count() << " ms (state=" << state_name(cur()) << ") - busy";
            return false;
          }
          // set_state 不 notify，所以也定時醒來重看
          g_cv.wait_for(lk, 50ms);
          continue;
        }
        if (d == orch_gate::start_e::take_over) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] start: the previous start was cancelled before it ran - taking over";
        }
        if (waited) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] start: previous session ended after "
                          << std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - wait_t0).count() << " ms (state=" << state_name(cur()) << ")";
        }
        break;
      }
      // §REVIEW-1215 R028：確定要排入這一筆 job 才消耗 ready 的 HOLD；attach() 檢查失敗就不排 job（HOLD 沒有被改動）
      if (hold_attach) {
        std::lock_guard hl(g_hold_mtx);
        if (!g_hold.attach(neg.owner_uuid, app.app_id)) {
          return false;
        }
      }
      if (hold_attach) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] attach: the headset is back for \"" << app.name << "\"";
      }
      g_pending = job_t {neg, app, force};
      g_pending->hold_attach = hold_attach;
      // §PREWARM：PRECHECK 只沿用呼叫端自己那一次 prewarm() 探測出來的環境。不可以改記「當下最新的序號」：
      // 沒有呼叫 prewarm() 的 start()（selftest）會撿到別次 /launch 留下來、沒人取走的結果
      g_pending->prewarm_seq = prewarm_token;
      g_cur_params = neg.params;
      g_cur_win_runtime = neg.win_runtime;
      g_cur_dual_eye = neg.dual_eye;
      g_cur_encode_offload = neg.encode_offload;
      g_cur_gpu_reason = neg.gpu_reason;
      g_cur_fovea_state = neg.fovea_state;
      // §VR-HUD：狀態面板的現況值（擷取的每眼大小、driver 量到的渲染大小、分工比例、右眼提示）屬於一場。
      // 接回 HOLD 中的遊戲時遊戲沒有重開、擷取環不會重送，留著原本的值
      if (!hold_attach) {
        ::vr::hud::live::reset();
      }
      // §DUAL-RULES：編碼器的失敗旗標屬於一場。這時頭盔還沒連 RTSP、這一場的編碼器還沒開，清掉的一定是上一場的
#if defined(__linux__) || defined(_WIN32)
      platf::linux_vr::reset_dual_encoder_failure();
#endif
      g_stop_req = false;
      g_end_code.store(0);  // §VR-GAME-CRASH：上一場的結束原因不帶到這一場
      // 從這裡起 active() 為 true（PRECHECK 由執行緒記轉換 log）
      // §REVIEW-1103（B041-2）：狀態跟 g_pending 一起在鎖內設定，編排執行緒才能在鎖內分辨「PRECHECK 但 job 已被取消」。
      g_error_until_ms.store(0);
      g_start_from.store(g_state.load());
      g_state.store(static_cast<uint8_t>(state_e::precheck));
      publish(VIPLE_VR_STATE_ORCHESTRATING, 0, 0);
      // padmode 可能在編排執行緒進入 run_session 之前就開始輪詢（/launch 返回後串流 session 就建立）
      set_session_steam_app_id(app.steam_app_id);
    }
    g_cv.notify_all();
    // §VR-LAUNCH-LEFTOVER：這裡不再取消殘留監看。/launch 在 proc::execute() 已經做過，編排執行緒送出啟動之前也會再做並記下
    // 序號；在這裡（已經叫醒編排執行緒之後）多加一次，萬一比編排執行緒記號碼還晚，那一場收場時會把自己當成被取代
    return true;
  }

  std::string session_steam_app_id() {
    std::lock_guard lk(g_session_app_mtx);
    return g_session_steam_app_id;
  }

  void stop(stop_reason_e reason) {
    // §VR-HOST-ACTION：HOLD 期間頭盔結束 VR 串流（/cancel、斷線後的 terminate、改開桌面串流時的 execute）不收場；
    // server 關閉、自我測試照收
    {
      std::lock_guard hl(g_hold_mtx);
      if (host_action::stop_keeps_hold(g_hold.active(), reason == stop_reason_e::user_ended || reason == stop_reason_e::terminated)) {
        BOOST_LOG(info) << "[VIPLE-VR-HOLD] headset left (" << (reason == stop_reason_e::user_ended ? "user-ended" : "terminated")
                        << ") - the hold stays " << host_action::state_name(g_hold.state());
        return;
      }
    }
    // §REVIEW-1215 R028：cur() 的讀取、idle/restore_pending 的早期返回與 g_pending 的取消要在同一次 g_mtx 內，
    // 否則剛排入 job 的 start() 會被讀到舊狀態的 stop() 漏掉
    state_e s {};
    {
      std::lock_guard lk(g_mtx);
      s = cur();
      if ((s == state_e::idle || s == state_e::restore_pending) && !g_pending) {
        return;
      }
      g_stop_req = true;
      if (g_pending) {
        g_aborted_pending.push_back(std::move(*g_pending));
        g_pending.reset();
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-ORCH] stop reason=" << (reason == stop_reason_e::user_ended ? "user-ended" : reason == stop_reason_e::terminated ? "terminated" :
                                                           reason == stop_reason_e::selftest   ? "selftest" :
                                                                                                 "shutdown")
                    << " state=" << state_name(s);
    ::vr::rscale::end_session();
    if (s == state_e::error) {
      g_error_until_ms.store(0);
    }
    g_cv.notify_all();
  }

  void note_game_crashed(uint32_t exit_code) {
    if (!active()) {
      return;
    }
    // §REVIEW-1215 SV-R028：不修——g_end_code 的寫入與下面的 publish 不在同一個臨界區（note_game_stuck 同）；調整順序或加鎖會改變對 client 發布狀態的時序，要 VR 場次才驗得了。
    g_end_code.store(VIPLE_VR_STATE_CODE_GAME_CRASHED);
    BOOST_LOG(warning) << "[VIPLE-VR-GAME-CRASH] the game crashed (exit code " << std::format("0x{:08X}", exit_code)
                       << ") - telling the client why the stream is ending";
    // 現在就送一次：收串流的那一刻（stop() → STOPPING）內容相同、不會重送，client 多一個控制迴圈的時間先收到
    publish(VIPLE_VR_STATE_IDLE, 0, VIPLE_VR_STATE_CODE_GAME_CRASHED);
  }

  void note_game_stuck() {
    if (!active()) {
      return;
    }
    // §VR-GAME-STUCK-NOTIFY：和 §VR-GAME-CRASH 同一條路——只隨 IDLE 送，絕不走 ERROR。舊 client 只把 IDLE 的 code 記進 log
    g_end_code.store(::vr::game_exit::k_state_code_stuck);
    BOOST_LOG(warning) << "[VIPLE-VR-GAME-STUCK] the game did not close after leaving VR - telling the client it was closed for them (code "
                       << ::vr::game_exit::k_state_code_stuck << ')';
    publish(VIPLE_VR_STATE_IDLE, 0, ::vr::game_exit::k_state_code_stuck);
  }

  dual_notice_t dual_notice() {
    const uint32_t v = g_dual_notice.load();
    return {v >> 8, static_cast<uint8_t>(v & 0xff)};
  }

  uint32_t video_notice_seq() {
    return g_video_notice.load();
  }

  bool relaunching() {
    return g_relaunching.load(std::memory_order_acquire);
  }

  uint32_t relaunch_completed_seq() {
    return g_relaunch_completed_seq.load(std::memory_order_acquire);
  }

  steam_busy_notice_t steam_busy_notice() {
    const uint32_t v = g_steam_busy_notice.load(std::memory_order_acquire);
    return {v >> 8, static_cast<uint8_t>(v & 0xff)};
  }

  std::string steam_busy_notice_task() {
    std::lock_guard lk(g_steam_busy_task_mtx);
    return g_steam_busy_task;
  }

  bool active() {
    const auto s = static_cast<uint8_t>(cur());
    if (s >= 1 && s <= 13) {
      return true;
    }
    return cur() == state_e::error && now_ms() < g_error_until_ms.load();
  }

  snapshot_t state() {
    snapshot_t s;
    // §REVIEW-1111：先讀 seq、再讀內容。原本相反：讀完內容之後 publish 剛好寫入，就會拿到「舊內容＋新 seq」，
    // 呼叫端以為這個 seq 已經送過，最後一次狀態（例如錯誤碼）就不會再送。先讀 seq 的話最壞是「舊 seq＋新內容」，
    // 下一次看到 seq 變了會再讀一次，不會漏。
    s.seq = g_seq.load();
    s.state = cur();
    s.stream_state = g_stream_state.load();
    s.progress = g_progress.load();
    s.code = g_code.load();
    return s;
  }

  std::optional<launch_params_t> current_params() {
    std::lock_guard lk(g_mtx);
    return g_cur_params;
  }

  std::optional<bool> current_win_runtime() {
    std::lock_guard lk(g_mtx);
    if (!g_in_session && !g_pending) {
      return std::nullopt;
    }
    return g_cur_win_runtime;
  }

  std::optional<session_path_t> current_session_path() {
    std::lock_guard lk(g_mtx);
    if (!g_in_session && !g_pending) {
      return std::nullopt;
    }
    return session_path_t {g_cur_win_runtime, g_cur_dual_eye, g_cur_gpu_reason, g_cur_encode_offload, g_cur_fovea_state};
  }

  void kick() {
    {
      std::lock_guard lk(g_mtx);
      g_kick = true;
    }
    g_cv.notify_all();
  }

  unregister_result_t unregister_driver(const std::function<bool()> &stop_requested) {
    std::unique_lock lk(g_mtx);
    if (!g_running) {
      return {false, "not-running"s};
    }
    if (g_unreg_req || g_unreg_running || g_unreg_waiting) {
      return {false, "busy"s};
    }
    const auto s = cur();
    if (g_pending || (s != state_e::idle && s != state_e::restore_pending && s != state_e::error)) {
      return {false, "session-active"s};
    }
    g_unreg_done.reset();
    g_unreg_req = true;
    g_unreg_waiting = true;
    g_cv.notify_all();
    // 編排執行緒可能正在跑一輪維護（閒置關 SteamVR 最久等十幾秒）；vrpathreg 每個註冊最多 15 秒。
    // 第三輪審查 D4：每秒看一次呼叫端的停止要求（admin pipe 的 stop 事件）。server 關閉時 admin pipe 先 join 這條執行緒、
    // 之後才 orchestrator::shutdown() 設 g_quit，只等 g_quit 的話最久要等滿 60 秒；還沒被取走的要求就此撤回
    const auto deadline = steady::now() + 60s;
    bool stopping = false;
    while (!g_unreg_done && !g_quit) {
      const auto now = steady::now();
      if (now >= deadline) {
        break;
      }
      g_cv.wait_for(lk, std::min<steady::duration>(1s, deadline - now), []() {
        return g_unreg_done.has_value() || g_quit;
      });
      if (!g_unreg_done && stop_requested) {
        lk.unlock();
        stopping = stop_requested();
        lk.lock();
        if (stopping) {
          break;
        }
      }
    }
    g_unreg_waiting = false;
    if (!g_unreg_done) {
      // 第三輪審查 C12：編排執行緒已經在做（do_unregister 中止不了）就回 in-progress，不說失敗；還沒取走才撤回要求
      if (g_unreg_running) {
        return {false, "in-progress"s};
      }
      g_unreg_req = false;
      return {false, g_quit ? "not-running"s : stopping ? "server-stopping"s : "timeout"s};
    }
    auto res = std::move(*g_unreg_done);
    g_unreg_done.reset();
    return res;
  }

  bool steamvr_running() {
    return platform::vrserver_pid() != 0;
  }

  steamvr_status_t steamvr_status() {
    steamvr_status_t out;
#ifdef _WIN32
    const uint32_t vs_pid = platform::vrserver_pid();
    if (vs_pid == 0) {
      return out;
    }
    out.pid = vs_pid;
    const uint32_t quit_pid = g_quitting_vrserver_pid.load(std::memory_order_relaxed);
    out.started_by_us = vs_pid == g_our_vrserver_pid.load(std::memory_order_relaxed) ||
                        vs_pid == g_standby_vrserver_pid.load(std::memory_order_relaxed) ||
                        vs_pid == quit_pid ||
                        platform::guard_pending();
    out.exiting = vs_pid == quit_pid || platform::vrserver_exiting();
    bool orch_steamvr = false;
    {
      std::lock_guard lk(g_mtx);
      orch_steamvr = (g_in_session && !g_cur_win_runtime) || (g_pending && !g_pending->neg.win_runtime);
    }
    const auto bs = bridge::status();
    const bool presenting = bs.connected && !bs.peer_is_selftest && bs.hmd_presenting &&
                            bs.other_hmd != VRIPC_OTHER_HMD_PRESENT && bs.degraded_code == 0 &&
                            !bs.abi_mismatch_seen && !out.exiting;
    out.active_session = orch_steamvr || hold_active() || presenting;
#endif
    return out;
  }

  host_action::hold_info_t hold_query(const std::string &caller_uuid, bool cancel) {
    bool cancelled = false;
    host_action::hold_info_t out;  // 不叫 info：BOOST_LOG(info) 的嚴重度名稱
    {
      std::lock_guard hl(g_hold_mtx);
      if (cancel) {
        cancelled = g_hold.request_cancel(caller_uuid);
      }
      out = g_hold.info_for(caller_uuid, now_ms());
    }
    if (cancelled) {
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] cancel requested by the headset";
      kick();  // Windows 的 ready 在維護裡處理；Linux／Windows 的 waiting 由編排執行緒的迴圈收到
    }
    return out;
  }

  void note_desktop_launch(const std::string &caller_uuid, const std::string &app_id) {
    std::lock_guard hl(g_hold_mtx);
    if (g_hold.owned_by(caller_uuid)) {
      BOOST_LOG(info) << "[VIPLE-VR-HOLD] desktop stream started by the headset (app " << app_id << ") - the hold stays "
                      << host_action::state_name(g_hold.state());
    }
  }

  uint64_t cancel_leftover_launch(const std::string &steam_app_id, bool new_launch) {
#if defined(__linux__) || defined(_WIN32)
    const uint32_t appid = static_cast<uint32_t>(std::strtoul(steam_app_id.c_str(), nullptr, 10));
    if (appid == 0) {
      return 0;
    }
    std::vector<std::pair<uint32_t, int64_t>> removed;
    const int64_t t = now_ms();
    uint64_t seq = 0;
    {
      std::unique_lock lk(g_leftover_mtx);
      if (new_launch) {
        seq = ++g_leftover_launch_seq[appid];
      } else if (const auto it = g_leftover_launch_seq.find(appid); it != g_leftover_launch_seq.end()) {
        seq = it->second;
      }
      for (auto it = g_leftover_entries.begin(); it != g_leftover_entries.end();) {
        if (it->appid == appid) {
          removed.emplace_back(it->appid, t - it->started_ms);
          it = g_leftover_entries.erase(it);
        } else {
          ++it;
        }
      }
      if (g_leftover_busy_appid == appid) {
        g_leftover_busy_cancelled = true;
        if (g_leftover_busy_stopping) {
          // 正在停同一款遊戲的殘留行程：等停完再放行新啟動，避免剛開的行程被殺掉。這裡可能是唯一的那條 HTTPS 執行緒，
          // 所以有上限（停一款遊戲最久約 11 秒）
          // §REVIEW-1220 T22：不修（第 6 條之一）——最久會讓 HTTPS 執行緒等 12 秒（Linux 的 terminate_game 是 TERM 5 秒＋KILL 3 秒＋3 秒），
          // 期間其他 client 的輪詢沒有回應。只發生在「殘留的遊戲正在被關的那幾秒，使用者又開同一款」；要縮短得讓
          // terminate_game／terminate_game_processes 接受中止回呼（兩個平台、收場也共用），不然提早放行會關到剛開的那一份。
          g_leftover_cv.wait_for(lk, 12s, [&]() {
            return !g_leftover_busy_stopping || g_leftover_busy_appid != appid;
          });
        }
      }
    }
    for (const auto &[id, ms] : removed) {
      log_leftover_done(id, "cancelled", ms);
    }
    return seq;
#else
    (void) steam_app_id;
    (void) new_launch;
    return 0;
#endif
  }

  leftover_watch_t leftover_watch() {
    leftover_watch_t out;
#ifdef _WIN32
    int64_t earliest_ms = 0;
    auto note = [&](int64_t started_ms, uint32_t appid) {
      if (started_ms <= 0) {
        return;
      }
      if (earliest_ms == 0 || started_ms < earliest_ms) {
        earliest_ms = started_ms;
      }
      out.appids.push_back(appid);
    };
    {
      std::lock_guard lk(g_leftover_mtx);
      for (const auto &e : g_leftover_entries) {
        note(e.started_ms, e.appid);
      }
      if (g_leftover_busy_token != 0 && !g_leftover_busy_cancelled) {
        note(g_leftover_busy_started_ms, g_leftover_busy_appid);
      }
    }
    if (earliest_ms != 0) {
      out.active = true;
      const uint32_t uptime_ms = platform::vrserver_uptime_ms();
      const int64_t watch_age_ms = now_ms() - earliest_ms;
      out.steamvr_started_after_watch = uptime_ms != 0 && watch_age_ms > static_cast<int64_t>(uptime_ms);
    }
#endif
    return out;
  }

  bool stop_leftover_steamvr_before_launch(bool force) {
#ifdef _WIN32
    struct entry_t {
      uint32_t appid = 0;
      int64_t started_ms = 0;
      std::filesystem::path install_dir;
    };
    std::vector<entry_t> entries;
    std::vector<std::pair<uint32_t, int64_t>> cancelled_logs;
    const int64_t t = now_ms();
    {
      std::unique_lock lk(g_leftover_mtx);
      for (const auto &e : g_leftover_entries) {
        entries.push_back({e.appid, e.started_ms, e.install_dir});
        cancelled_logs.emplace_back(e.appid, t - e.started_ms);
      }
      g_leftover_entries.clear();
      if (g_leftover_busy_token != 0) {
        const uint32_t busy_appid = g_leftover_busy_appid;
        if (!g_leftover_busy_cancelled) {
          g_leftover_busy_cancelled = true;
        }
        entries.push_back({busy_appid, g_leftover_busy_started_ms, g_leftover_busy_install_dir});
        // 跟 cancel_leftover_launch 同一個上限：等監看執行緒停完手上的遊戲，避免兩邊同時對同一份行程動手
        g_leftover_cv.wait_for(lk, 12s, [&]() {
          return g_leftover_busy_token == 0 || g_leftover_busy_appid != busy_appid;
        });
      }
    }
    g_leftover_cv.notify_all();
    for (const auto &[appid, ms] : cancelled_logs) {
      log_leftover_done(appid, "cancelled", ms);
    }
    // 把留下來的遊戲停掉（跟 leftover 監看執行緒同一個函式與逾時）
    for (const auto &e : entries) {
      if (e.install_dir.empty()) {
        continue;
      }
      const auto procs = platf::win_vr::find_game_processes(e.install_dir);
      if (procs.empty()) {
        continue;
      }
      const std::string desc = platf::win_vr::describe_procs(procs);
      std::vector<platf::win_vr::game_proc_t> remaining;
      (void) platf::win_vr::terminate_game_processes(e.install_dir, &remaining);
      BOOST_LOG(warning) << "[VIPLE-VR-ORCH] leftover launch: appid=" << e.appid
                         << " started after the session ended - stopped it (" << desc << ")";
    }
    if (!platf::win_vr::steamvr_running()) {
      return true;
    }
    // 等 SteamVR 啟動滿 20 秒才關（§QUIT-SETTLE），再照 leftover／vrForce 的流程請它退出
    if (!settle_steamvr([]() {
          return false;
        })) {
      return false;
    }
    if (!platf::win_vr::steamvr_running()) {
      return true;
    }
    const uint32_t pid = platform::vrserver_pid();
    g_quitting_vrserver_pid.store(pid, std::memory_order_relaxed);
    const auto q = platform::quit_steamvr(force && !platform::guard_pending());
    BOOST_LOG(info) << "[VIPLE-VR-ORCH] leftover launch: quit the SteamVR it started: " << quit_result_name(q);
    if (platf::win_vr::steamvr_running()) {
      return false;
    }
    if (g_quitting_vrserver_pid.load(std::memory_order_relaxed) == pid) {
      g_quitting_vrserver_pid.store(0, std::memory_order_relaxed);
    }
    if (g_our_vrserver_pid.load(std::memory_order_relaxed) == pid) {
      g_our_vrserver_pid.store(0, std::memory_order_relaxed);
    }
    if (g_standby_vrserver_pid.load(std::memory_order_relaxed) == pid) {
      g_standby_vrserver_pid.store(0, std::memory_order_relaxed);
    }
    return true;
#else
    (void) force;
    return true;
#endif
  }

  uint64_t prewarm() {
    uint64_t token = 0;
    {
      std::lock_guard lk(g_mtx);
      if (!g_running) {
        return 0;
      }
      // 先換序號、丟掉先前的結果：那是替別次 /launch 探測的，不能算在這一次頭上
      ++g_prewarm_seq;
      g_prewarm_done.reset();
      // 編排進行中或 job 已經排進來：start() 會被拒，或環境由 run_session 自己探測，不必先探
      const auto s = cur();
      if (g_pending || (s != state_e::idle && s != state_e::restore_pending && s != state_e::error)) {
        return 0;
      }
      g_prewarm_req = true;
      token = g_prewarm_seq;  // 從 1 起算，0 留給「沒有預先探測」
    }
    g_cv.notify_all();
    return token;
  }

  void wait_exiting_steamvr_before_launch() {
    wait_exiting_steamvr(false, "pre-launch");
  }

  bool wait_idle(std::chrono::milliseconds timeout) {
    const auto end = steady::now() + timeout;
    while (steady::now() < end) {
      if (cur() == state_e::idle) {
        return true;
      }
      kick();
      std::this_thread::sleep_for(250ms);
    }
    return cur() == state_e::idle;
  }
}  // namespace vr::orchestrator
