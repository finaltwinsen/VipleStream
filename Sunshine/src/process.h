/**
 * @file src/process.h
 * @brief Declarations for the startup and shutdown of the apps started by a streaming Session.
 */
#pragma once

#ifndef __kernel_entry
  #define __kernel_entry
#endif

// standard includes
#include <functional>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <unordered_map>

// lib includes
#include <boost/process/v1.hpp>

// local includes
#include "config.h"
#include "locnames_policy.h"  // §LOCNAMES
#include "platform/common.h"
#include "rtsp.h"
#include "utility.h"

// 可攜版的預設封面由 platform/linux/portable.h 提供（執行期路徑，不能跟字面值相接）。
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE) && !defined(SUNSHINE_ASSETS_DIR)
#else
  #define DEFAULT_APP_IMAGE_PATH SUNSHINE_ASSETS_DIR "/box.png"
#endif

namespace proc {
  /// §CONSOLE-LOGIN：Windows 以 SYSTEM 執行、沒有主控台使用者、app 卻有指令時，execute() 回這個值。
  inline constexpr int ERR_NEEDS_LOGIN = 403;

  using file_t = util::safe_ptr_v2<FILE, int, fclose>;

  typedef config::prep_cmd_t cmd_t;

  /**
   * pre_cmds -- guaranteed to be executed unless any of the commands fail.
   * detached -- commands detached from Sunshine
   * cmd -- Runs indefinitely until:
   *    No session is running and a different set of commands it to be executed
   *    Command exits
   * working_dir -- the process working directory. This is required for some games to run properly.
   * cmd_output --
   *    empty    -- The output of the commands are appended to the output of sunshine
   *    "null"   -- The output of the commands are discarded
   *    filename -- The output of the commands are appended to filename
   */
  struct ctx_t {
    std::vector<cmd_t> prep_cmds;

    /**
     * Some applications, such as Steam, either exit quickly, or keep running indefinitely.
     *
     * Apps that launch normal child processes and terminate will be handled by the process
     * grouping logic (wait_all). However, apps that launch child processes indirectly or
     * into another process group (such as UWP apps) can only be handled by the auto-detach
     * heuristic which catches processes that exit 0 very quickly, but we won't have proper
     * process tracking for those.
     *
     * For cases where users just want to kick off a background process and never manage the
     * lifetime of that process, they can use detached commands for that.
     */
    std::vector<std::string> detached;

    std::string name;
    std::string cmd;
    std::string working_dir;
    std::string output;
    std::string image_path;
    std::string id;
    bool elevated;
    bool auto_detach;
    bool wait_all;
    std::chrono::seconds exit_timeout;

    // VipleStream: provenance tags for auto-discovered apps (Steam etc).
    // `source` is the origin of this entry:
    //   ""            (or missing) — declared in apps.json manually
    //   "steam"       — emitted by viple::steam::scan_cached() every 5 min
    // Future: "epic" / "xbox" / "gog". Manual entries are never
    // touched by the auto-import layer.
    std::string source;
    std::string steam_app_id;
    // §STEAM-QUIT（2026-10-23）：Steam 遊戲的安裝資料夾（steam_scanner 的 install_dir）。
    // /cancel（使用者按「結束 APP」）時用它找出遊戲的程式關掉——steam:// 網址啟動的
    // 遊戲是 Steam 的子程式，terminate() 只關得到網址處理器。
    std::string steam_install_dir;
    // steam_owners is the list of SteamID3 strings that have this app in
    // their localconfig.vdf entitlement. Used client-side (Phase 3) to
    // filter the apps list by profile.
    std::vector<std::string> steam_owners;
    // VipleStream H Phase 2.2: aggregated playtime stats across all owners.
    // Client uses these to offer Recently-Played / Most-Played sort modes.
    int64_t steam_last_played      = 0;
    int64_t steam_playtime_minutes = 0;
    // §LOCNAMES：這款的各語言名稱（原始解析結果，手動項目恆空）。只在 /applist 帶 locnames=1 時輸出，
    // 且刻意不進清單重建的指紋（steam_list_inputs／linux_steam_signature）：別名變了不重建清單、不改 app id。
    std::vector<locnames_policy::alias_t> loc_names;
    // VipleStream 2.0 §VR M1b V5（S1-16、§D.12）：只在 vr_pcvr=enabled 時設定
    bool vr_class = false;  ///< 「SteamVR Home」：只在 /applist?vr=1 出現，一般 /launch 回 VR_NEEDS_VR_CLIENT
    std::string vr_launch_url;  ///< steamapps.vrmanifest 裡的 VR 遊戲：`steam://launch/<id>/VR`；§VR-SHORTCUT 不在清單裡的則是 `steam://rungameid/<id>`
    /// §VR-SHORTCUT：非空時 VR 啟動改走 `steam.exe -applaunch <id> <args>`；空＝沒有額外參數。2D 的 cmd 不變
    std::string vr_launch_args;
    /// §VR-SHORTCUT：手把覆寫 "auto"／"vr"／"xbox"；空＝這筆不是 shortcut
    std::string vr_pad;
    /// §VR-NETBENCH（2026-11-08）：「VR Network Test」——不啟動 SteamVR，host 播放預錄片段（vr_netbench_clip）
    bool vr_bench = false;
  };

  class proc_t {
  public:
    KITTY_DEFAULT_CONSTR_MOVE_THROW(proc_t)

    proc_t(
      boost::process::v1::environment &&env,
      std::vector<ctx_t> &&apps
    ):
        _app_id(0),
        _env(std::move(env)),
        _apps(std::move(apps)) {
    }

    int execute(int app_id, std::shared_ptr<rtsp_stream::launch_session_t> launch_session,
                std::string owner_uuid = {}, std::string owner_name = {});

    /**
     * @return `_app_id` if a process is running, otherwise returns `0`
     */
    int running();

    ~proc_t();

    /// §APPS-LOCK（2026-12-05）：回傳清單的副本（持 _apps_mutex 複製），不是參考。網頁存 app 清單時 adopt_app_list()
    /// 會在別的執行緒把 _apps 換掉；原本回傳參考，/applist 正在走訪就會讀到已釋放的記憶體。
    /// §VR-LIST-FRESH：清單也會在編排器執行緒被換掉（Steam 的狀態變了）。要逐筆看清單就用這個（唯一的取得方式）。
    std::vector<ctx_t> get_apps() const;
    std::string get_app_image(int app_id);
    std::string get_last_run_app_name();
    void terminate();
    /// §REVIEW-1111：換成重新讀進來的 app 清單；有 app 在跑時只換清單，不動執行中的狀態
    /// @param list_only §VR-LIST-FRESH：沒有 app 在跑也只換清單（背景自動重建用；Web UI 存檔照舊整個換，環境變數才會更新）
    void adopt_app_list(proc_t &&fresh, bool list_only = false);
    /// §REVIEW-1111：拿狀態鎖（可重入）。呼叫端要把「再看一次擁有者／是否在跑」和接下來的 terminate／detach 當成一個動作時用
    std::unique_lock<std::recursive_mutex> lock_state();

    // VipleStream §M.1 — multi-user ownership.
    //
    // running_owner_uuid()/_name() identify which paired device launched the
    // currently-running app; empty when nothing is running or when the launch
    // predates the ownership-tracking patch.
    //
    // detach() ends the streaming-session bookkeeping for the running app
    // WITHOUT calling group.terminate() / undo_cmds / display revert.  Used
    // for "soft handover" on /launch?takeover=1 and friendly /cancel by a
    // non-owner: B's Steam game keeps running on the host (Steam runs outside
    // Sunshine's Job Object via the URL handler anyway, see proc_t::running()
    // placebo path) while the new caller takes the streaming session.
    //
    // is_running_steam_source() tells the endpoint guards whether the current
    // app was auto-imported from Steam, in which case detach is the safe
    // takeover path; manual apps may have prep_cmds whose undo step we must
    // run, so they fall back to terminate().
    // §M.1.f.2 (2026-05-14) — return by value snapshot under _owner_mutex,
    // so cross-thread reads (HTTP handlers / idle watchdog) can't tear on a
    // concurrent clear() in another thread.  Callers all `auto owner = ...`
    // so no ABI change.
    std::string running_owner_uuid() const;
    std::string running_owner_name() const;
    bool is_running_steam_source() const;
    void detach();

    /**
     * §STEAM-QUIT：使用者明確結束 app（/cancel）時呼叫，在 terminate() 之前。
     * 目前的 app 是 Steam 遊戲時，在背景先請它安裝資料夾底下的程式正常關閉
     *（以登入使用者身分跑 taskkill），10 秒內沒關的才強制結束。不會阻塞呼叫端。
     * 只能從 /cancel 呼叫：terminate() 也會在啟動器結束、換 app 等時機被呼叫。
     * §STEAM-RELAUNCH：同時把這款遊戲登記成「關閉中」（steam_relaunch.h），關完之前同一款的下一次啟動
     *（平面由看門狗、VR 由編排器）會先等它，看門狗也不會把它當成新的那一次。
     */
    void quit_steam_game();

    /// §VR-FOCUS（2026-11-18）：回傳一個函式，呼叫時列出「目前這個 Steam 遊戲安裝目錄底下正在執行的行程」。
    /// 不是 Steam 遊戲（或目錄不像 ...\steamapps\common\<遊戲>）時回傳空的函式。安裝目錄在呼叫這個方法時就複製好，
    /// 回傳的函式可以在別的執行緒用。
    std::function<std::vector<uint32_t>()> steam_game_pid_lister();

    /**
     * §M.1.f defensive fix (2026-05-14) — clear `_owner_uuid` / `_owner_name`
     * without touching the running process or app state.  Hook point for the
     * RTSP TEARDOWN handler when `rtsp_stream::session_count()` drops to 0
     * (i.e. all paired-client RTSP streams have ended).  Catches the case
     * where moonlight-qt client crashes / loses network without sending the
     * graceful /cancel — without this, ownership stays stuck on the host
     * and the next /launch from any device gets 503 `Server in use by
     * another paired device`.
     *
     * Why not terminate()/detach()?  Those tear down the running app, which
     * is too aggressive — the app may legitimately still be running (Steam
     * game continuing in background, manual app etc).  This only releases
     * the ownership lock so a fresh /launch can take over without manual
     * Web UI Force Disconnect.
     */
    void clear_owner_uuid();

    /**
     * §RESUME-CLAIM（2026-12-06）：/resume 接回無主的場次時把呼叫者設成擁有者（同 execute() 的做法：
     * 設擁有者、重設活動時間、啟動閒置看門狗）。拿狀態鎖後再確認一次「app 還在跑、而且仍然無主」，
     * 中間有別人 /launch 或場次已經結束就不動。回傳 true＝設了。Thread-safe.
     */
    bool claim_orphan_owner(const std::string &owner_uuid, const std::string &owner_name);

    /**
     * §RESUME-TAKEOVER：把正在跑的 app 從 prior_uuid 轉給 owner_uuid，app 不關，閒置看門狗重新計時。
     * 整段在狀態鎖裡確認「還在跑、是同一個 app、擁有者仍是檢查時那一位」，不符合就不動並回 false。
     */
    bool take_over_owner(int app_id, const std::string &prior_uuid, const std::string &owner_uuid, const std::string &owner_name);

    /**
     * §M.1.f.2 idle reconcile (2026-05-14) — refresh activity timestamp
     * for the running owner.  Called from request handlers in nvhttp.cpp
     * / confighttp.cpp; pass the SSL-cert uuid of whoever is making the
     * request.  No-op unless caller_uuid matches _owner_uuid.
     *
     * Companion to the idle watchdog spawned by execute(): if the owner
     * stops doing anything for kIdleTimeout AND no RTSP session is
     * alive, watchdog calls clear_owner_uuid() to recover from
     * abnormal disconnects (client crash / WiFi drop / power off) that
     * never sent /cancel.  Thread-safe.
     */
    void touch_activity(const std::string &caller_uuid);

    /**
     * §M.1.f.2 — current idle duration (now - _last_activity) in
     * seconds.  Returns -1 if no owner.  Exposed for /api/current_session
     * Web UI display.  Thread-safe.
     */
    int64_t idle_seconds() const;

    // Wall-clock time the current app was launched, in seconds since epoch.
    // Returns 0 if no app is running.  Used by /api/current_session.
    int64_t running_started_unix_s() const;

  private:
    int _app_id;

    // VipleStream §M.1 — paired-device that owns the currently-running app.
    std::string _owner_uuid;
    std::string _owner_name;

    boost::process::v1::environment _env;
    std::vector<ctx_t> _apps;
    ctx_t _app;
    std::chrono::steady_clock::time_point _app_launch_time;
    // VipleStream §M.1 — wall-clock launch time for Web UI session dashboard
    // (steady_clock is monotonic, can't be converted to a calendar timestamp).
    std::chrono::system_clock::time_point _app_launch_wall;

    // If no command associated with _app_id, yet it's still running
    bool placebo {};

    // VipleStream 2.0 §VR M1b V5：這次 execute 是 pcvr session（app 生命週期由 vr_orchestrator 負責）
    bool _vr_pcvr {};
    bool _vr_win_runtime {};  ///< Windows runtime／雙卡路徑由 vr_orchestrator 自行監看遊戲結束

    boost::process::v1::child _process;
    boost::process::v1::group _process_group;

    file_t _pipe;
    std::vector<cmd_t>::const_iterator _app_prep_it;
    std::vector<cmd_t>::const_iterator _app_prep_begin;

    // VipleStream H Phase 2.4: Steam game-exit watchdog.
    //
    // Steam launches via URL handler (`steam://rungameid/<id>`); the
    // URL handler exits in <1s but the actual game runs minutes-to-
    // hours. Sunshine's auto_detach heuristic flips the app to
    // placebo mode and `running()` then returns `_app_id` forever,
    // so the streaming session never ends when the game closes and
    // the client falls back to seeing the host desktop.
    //
    // Workaround: kick off a detached watchdog thread on Steam-app
    // launch. It polls `RunningAppID` under HKEY_USERS &lt;SID&gt;
    // Software Valve Steam (any user, since Sunshine itself runs
    // as LocalSystem). When that DWORD goes from our app id to 0
    // (or any other value), it triggers the same teardown as the
    // /cancel HTTP handler: terminate sessions, terminate proc,
    // revert display config.
    //
    // The generation counter lets us cancel a running watchdog
    // without joining its thread (which would deadlock when the
    // watchdog itself initiated proc.terminate()).  Each new launch
    // bumps it; the watchdog checks each iteration and bails if the
    // value changed.
    //
    // Static because std::atomic isn't move-constructible and
    // proc_t needs default move ops (parse() returns std::optional
    // and gets assigned to the singleton).  Functionally identical
    // since `proc` is a singleton anyway.
    static std::atomic<uint64_t> _steam_watchdog_gen;
    void start_steam_watchdog_(uint32_t app_id, bool launch_later);
    void stop_steam_watchdog_();

    // §M.1.f.2 idle reconcile (2026-05-14) — owner activity bookkeeping
    // + auto-release watchdog.  See process.h doc-comments on
    // touch_activity() / idle_seconds() and process.cpp impl.
    //
    // _owner_mutex protects _owner_uuid / _owner_name / _last_activity
    // for cross-thread access between HTTP request handlers, RTSP
    // teardown, the idle watchdog itself, and execute() / detach() /
    // terminate() called from main.
    //
    // Static for the same reason _steam_watchdog_gen is: std::mutex
    // isn't move-constructible and proc_t needs default move ops
    // (parse() returns std::optional<proc_t> and gets assigned to the
    // singleton via std::move).  Functionally identical since `proc` is
    // a singleton — only one proc_t exists program-wide.
    //
    // _idle_watchdog_gen mirrors the _steam_watchdog_gen pattern: each
    // new execute() / clear_owner_uuid() / terminate() / detach() bumps
    // it, so any pre-existing watchdog thread checks the gen and self-
    // exits without joining (joining from clear_owner_uuid() would
    // deadlock when the watchdog itself initiated the clear).
    static std::mutex _owner_mutex;
    // §REVIEW-1103：running()／terminate()／execute()／detach() 會從 stream、HTTP／HTTPS、tray、
    // Steam／idle 看門狗等多條執行緒呼叫；app 結束時兩條執行緒可能同時進 terminate()，undo 指令重複執行、
    // _app_prep_it 被遞減兩次而越界。用一把 recursive mutex 序列化（execute→terminate、running→terminate
    // 會在同一條執行緒重入）。static 是因為 proc_t 會被 move 指派（refresh），和 _owner_mutex 同理。
    static std::recursive_mutex _state_mutex;
    // §APPS-LOCK：只保護 _apps。/applist、/appasset 不可以等 _state_mutex（execute／terminate 會持有好幾秒），所以另外一把。
    // 寫入只有 adopt_app_list 一處（Web UI 存檔、§VR-LIST-FRESH 的背景重建都走它，含 list_only），先拿 _state_mutex
    // 再拿這把；已經持有 _state_mutex 的讀取（execute）不必再拿。
    // 持有這把時不可以再去拿 _state_mutex。static 的理由同上。
    static std::mutex _apps_mutex;
    // §REVIEW-1103：running() 每輪都會被串流控制執行緒呼叫，不能被 terminate()（undo 指令、等程式結束）
    // 或 execute()（prep 指令）持鎖擋住好幾秒；拿不到鎖時回傳上一次的結果。
    static std::atomic<int> _running_cache;
    // §REVIEW-1213 M15：HTTP、tray、串流選單（detached 執行緒）讀「目前的 app」時原本直接讀 _app／_app_id，沒有拿
    // _state_mutex，與 execute()／terminate()／adopt_app_list() 的寫入競爭（std::string 被同時改寫＝讀到已釋放的緩衝）。
    // 這些讀取端不能等 _state_mutex（execute／terminate 會持有好幾秒；串流的 join／start 握著 running_sessions_mtx 時
    // 也會呼叫 get_last_run_app_name，等 _state_mutex 會跟「持 _state_mutex 去收串流」的路徑互鎖）。
    // 改成寫入端（都持有 _state_mutex）每次改完就複製一份快照，讀取端只拿這把葉子鎖取副本。
    // 持有 _app_snap_mutex 時不可以再拿任何鎖。static 的理由同 _state_mutex。
    struct app_snap_t {
      int app_id = 0;
      std::string name;
      std::string source;
      std::string steam_install_dir;
      std::string steam_app_id;
      std::chrono::system_clock::time_point launch_wall {};
    };
    static std::mutex _app_snap_mutex;
    app_snap_t _app_snap;
    void publish_app_snap_();
    app_snap_t app_snap_() const;
    int running_locked_();
    std::chrono::steady_clock::time_point _last_activity {};
    static std::atomic<uint64_t> _idle_watchdog_gen;
    void start_idle_watchdog_();
    void stop_idle_watchdog_();
  };

  /**
   * @brief Calculate a stable id based on name and image data
   * @return Tuple of id calculated without index (for use if no collision) and one with.
   */
  std::tuple<std::string, std::string> calculate_app_id(const std::string &app_name, std::string app_image_path, int index);

  bool check_valid_png(const std::filesystem::path &path);
  bool check_valid_jpeg(const std::filesystem::path &path);  // §STEAM-ART：appasset 依檔頭決定 Content-Type
  std::string validate_app_image_path(std::string app_image_path);
  void refresh(const std::string &file_name);
  std::optional<proc::proc_t> parse(const std::string &file_name);

  /**
   * @brief Initialize proc functions
   * @return Unique pointer to `deinit_t` to manage cleanup
   */
  std::unique_ptr<platf::deinit_t> init();

  /**
   * @brief Terminates all child processes in a process group.
   * @param proc The child process itself.
   * @param group The group of all children in the process tree.
   * @param exit_timeout The timeout to wait for the process group to gracefully exit.
   */
  void terminate_process_group(boost::process::v1::child &proc, boost::process::v1::group &group, std::chrono::seconds exit_timeout);

  extern proc_t proc;
}  // namespace proc
