/**
 * @file src/vr/vr_orchestrator.h
 * @brief VipleStream 2.0 §VR M1b V5（S1-17、M1b 設計 §D）：pcvr session 的 SteamVR 編排器。
 *
 * 單例、一條背景執行緒（命令佇列＋維護 tick）。平台操作全部經 `vr::platform::*` 與 `vr::bridge::*`；
 * 讀使用者可寫檔案的動作都在這條執行緒上。HTTP 執行緒只讀 atomic 快照（`state()`、`active()`）。
 *
 * 狀態與逾時見設計 §D.2；每次轉換記 `[VIPLE-VR-ORCH] state <from> -> <to> ms=<在前一狀態的時間>`，
 * 每步結果記 `[VIPLE-VR-ORCH] step=<name> result=ok|fail reason=<…> ms=<…>`。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// local includes
#include "vr_host_action.h"
#include "vr_session.h"

namespace vr::orchestrator {
  enum class state_e : uint8_t {
    idle = 0,
    precheck,
    deploy,
    reg,
    conflict,
    quit_steamvr,
    guard,
    arm,
    launch_steamvr,
    wait_driver,
    wait_hmd,
    launch_app,
    active,
    driver_lost,
    stopping,
    restore_pending,
    error,
  };

  const char *state_name(state_e s);

  /// STATE 推送用的快照（stream.cpp 的 vr_control_tick 每 tick 比對 seq）
  struct snapshot_t {
    state_e state = state_e::idle;
    uint8_t stream_state = 0;  ///< VIPLE_VR_STATE_*
    uint8_t progress = 0;
    uint16_t code = 0;  ///< VIPLE_VR_STATE_CODE_*
    uint64_t seq = 0;  ///< 每次 (stream_state, progress, code) 改變就遞增
  };

  struct app_ref_t {
    std::string name;
    bool vr_class = false;  ///< SteamVR Home（不另外啟動遊戲）
    std::string vr_launch_url;  ///< `steam://launch/<id>/VR`，或 §VR-SHORTCUT 的 `steam://rungameid/<id>`
    /// §VR-SHORTCUT：Steam app id（空＝不是 Steam 遊戲）。padmode 認不出場景程式時拿來對 vr_shortcuts
    std::string steam_app_id;
    /// §VR-SHORTCUT：非空時以 `steam.exe -applaunch` 啟動；空則走 vr_launch_url
    std::string vr_launch_args;
    /// §VR-HOST-ACTION：server 端的 app id（/launch 的 appid）。HOLD 用它認「同一個 app」、/viplevrhold 回給頭盔
    std::string app_id;
  };

  enum class stop_reason_e {
    user_ended,
    terminated,
    selftest,
    shutdown,
  };

  /// server 啟動、`vr_pcvr=enabled` 時呼叫：起背景執行緒（重複呼叫無害）
  void init();

  /// server 結束：停止進行中的編排（disarm）、join
  void shutdown();

  /// 執行緒在跑（`vr_pcvr=enabled`）
  bool running();

  /**
   * @brief /launch（pcvr）成功後呼叫；背景執行緒從 PRECHECK 開始跑。
   * @param force vrForce：允許關掉現有 SteamVR（§D.8）
   * @param prewarm_token 這一次 /launch 自己呼叫 `prewarm()` 拿到的值；PRECHECK 只沿用那一次探測的環境。
   *        0（預設，selftest 用）＝沒有預先探測，PRECHECK 一律自己完整探測。
   * @return 已排入；已有編排進行中（非 IDLE／RESTORE_PENDING／ERROR）時 false。
   */
  bool start(const negotiated_t &neg, const app_ref_t &app, bool force, uint64_t prewarm_token = 0);

  /// §VR-SHORTCUT：這一場 /launch 的 Steam app id（空＝沒有）。start() 成功就設定，場次結束或啟動前被取消就清掉
  std::string session_steam_app_id();

  /// session 結束：STOPPING → RESTORE_PENDING（不關 SteamVR，§D.8）
  void stop(stop_reason_e reason);

  /**
   * @brief §VR-GAME-CRASH：這一場的遊戲行程自己當掉了（steam-watchdog 由結束碼判斷）。在收串流之前呼叫（任何執行緒）。
   *        之後這一場送給 client 的 IDLE 會帶 `VIPLE_VR_STATE_CODE_GAME_CRASHED`，client 才能告訴使用者串流為什麼結束；
   *        下一次 start() 清掉。沒有編排在進行時不做事。
   */
  void note_game_crashed(uint32_t exit_code);

  /**
   * @brief §VR-GAME-STUCK-NOTIFY：這一場的遊戲離開 VR 後行程卡住，host 要收場並把它關掉（steam-watchdog 判斷，見
   *        vr_game_exit.h 的 stuck_after_leaving_vr）。在收串流之前呼叫（任何執行緒）。之後這一場送給 client 的 IDLE
   *        帶 `vr::game_exit::k_state_code_stuck`，client 顯示「遊戲沒有正常關閉，已幫你關掉」；下一次 start() 清掉。
   *        沒有編排在進行時不做事。
   */
  void note_game_stuck();

  /// §VR-DUALGPU B5：這一場的一卡一眼中途停了（layer 改第一張卡畫兩眼）。seq 每次加一（0＝這個 server 還沒發生過），
  /// reason 是 viple_vr_ipc::DegradeReason。stream.cpp 看到 seq 變了就送 NOTICE 給頭盔
  struct dual_notice_t {
    uint32_t seq = 0;
    uint8_t reason = 0;
  };

  dual_notice_t dual_notice();

  /// §VR-DXVK：「啟用」一律用兩張卡，但這款遊戲的影片在雙顯卡加速下顯示不出來（DXVK 開不了共用貼圖）。stream.cpp 看到 seq 變了
  /// 就送 NOTICE VIPLE_VR_NOTICE_GAME_VIDEO_BLANK 給頭盔（0＝這個 server 還沒發生過）
  uint32_t video_notice_seq();

  /// §VR-RATE-AUTO：相容性退回重啟（dual -> runtime）進行中，直到新嘗試連上擷取並收到第一張遊戲幀為止
  bool relaunching();

  /// §VR-RATE-AUTO：每次退回重啟完成且新擷取已有幀時遞增（0＝尚未發生）；stream.cpp 用來把先前自動降下的半速重設回全速
  uint32_t relaunch_completed_seq();

  /// §VR-STEAM-BUSY：主機的 Steam 正在更新遊戲或做啟動前準備。seq 每次加一（0＝這個 server 還沒發生過），
  /// kind：1＝正在更新、2＝其他準備工作。忙的期間每 30 秒再遞增一次 seq；stream.cpp 看到 seq 變了就送 NOTICE 給頭盔
  struct steam_busy_notice_t {
    uint32_t seq = 0;
    uint8_t kind = 0;
  };

  steam_busy_notice_t steam_busy_notice();
  std::string steam_busy_notice_task();

  /// running() 用：狀態 1–13，或 ERROR 的前 10 s
  bool active();

  snapshot_t state();

  /// 最近一次 start() 的 VR 參數（/resume 比對用）；沒有回 nullopt
  std::optional<launch_params_t> current_params();

  /// §VR-WIN-RUNTIME：排著或正在跑的那一場走不走 runtime 路徑（negotiated_t::win_runtime）；沒有場次回 nullopt。
  /// /resume 照這個值，不重新判斷（判斷裡有會變的狀態，重算可能跟進行中的編排器不同路）
  std::optional<bool> current_win_runtime();

  /// 排著或正在跑的那一場當初協商的結果；沒有場次回 nullopt。/resume 照它，不重新判斷（§VR-WIN-DUAL、§DUAL-RULES：Linux 也是）：
  /// 遊戲裡的 layer 已經照當初的設定分眼或沒分，失敗紀錄與顯示卡的狀態可能已經變了。中途改成一張卡重開的場次 dual_eye 仍是 true
  ///（串流的形狀沒變，兩眼都由第一張卡畫）
  struct session_path_t {
    bool win_runtime = false;  ///< negotiated_t::win_runtime（Linux 永遠是 false）
    bool dual_eye = false;
    uint8_t gpu_reason = 0;  ///< negotiated_t::gpu_reason
    bool encode_offload = false;  ///< negotiated_t::encode_offload（/resume 照開場時的方式）
    uint8_t fovea_state = 0;  ///< §VR-HUD：negotiated_t::fovea_state（/resume 沿用進行中的值：driver 的注視點在編排開始時就定了）
  };

  std::optional<session_path_t> current_session_path();

  /// 立刻跑一次維護（guard 還原、環境與衝突探測）；selftest 與登入事件用
  void kick();

  /**
   * @brief §PREWARM：/launch（pcvr）通過擁有權檢查、確定會走到 start() 之前呼叫（任何執行緒；只設旗標、叫醒編排執行緒）。
   *        編排執行緒先把環境探測一次，和呼叫端接下來的編碼器探測並行；把回傳值交給隨後的 start()，它的 PRECHECK
   *        才沿用這一次的結果，只補查隨時會變的項目。探測在編排執行緒上做——會讀使用者可寫的檔案，不可以放在 HTTP 執行緒。
   *        之後沒有 start()（/launch 中途失敗）也無妨：結果只認這個回傳值，別的 start() 拿不到。
   * @return 交給 start() 的 prewarm_token；0＝沒有安排探測（編排器沒在跑、或編排進行中）。
   */
  [[nodiscard]] uint64_t prewarm();

  /// 等到狀態是 IDLE（或 timeout）；selftest 用
  bool wait_idle(std::chrono::milliseconds timeout);

  /// `--steamvr-driver uninstall` 的結果
  struct unregister_result_t {
    bool ok = false;
    /// 失敗原因：not-running（編排器沒在跑＝vr_pcvr 停用）｜session-active｜busy｜steamvr-running｜
    /// guard-restore[:細節]｜openvrpaths-unreadable｜still-registered｜timeout｜in-progress｜server-stopping
    std::string reason;
    int found = 0;  ///< 註銷前 openvrpaths 裡的 viplestream 註冊數
    bool guard_restored = false;  ///< 這一次順便還原了 steamvr.vrsettings 的 guard
  };

  /**
   * @brief 註銷 SteamVR driver（vr_architecture §3.8 的註銷路徑；install 的反向：DEPLOY＋REGISTER）。
   *        在編排執行緒上做（會讀使用者可寫的檔案、以使用者身分跑 vrpathreg），呼叫端等結果（最多約 60 秒）。
   *        只在沒有編排進行中、而且 SteamVR 沒在跑時動手（和 REGISTER_FINALIZE 同一個條件；vrserver 在跑時
   *        guard 也還原不了）；SteamVR 在跑時回 `steamvr-running`、什麼都不改，要不要等由呼叫端決定。
   *        動作：還原 guard（有 marker 時）→ `vrpathreg removedriver` 每一個 viplestream 註冊 → 確認 openvrpaths 裡
   *        沒有了 → 刪 `<install>\config\steamvr\` 下的版本目錄（來源 `<install>\steamvr\` 不動）。
   *        不碰使用者其他的 SteamVR 設定。`vr_pcvr` 仍是 enabled 時，下一次 VR /launch 會重新部署並註冊。
   *        stop_requested：等待期間每秒呼叫一次（不持鎖），回 true＝呼叫端要停（server 關閉）：還沒開始做就撤回、回
   *        `server-stopping`。編排執行緒已經開始做（中止不了）時，停止或逾時都回 `in-progress`（之後照樣做完，結果寫在 log），
   *        做的期間新的呼叫一律回 `busy`。
   */
  unregister_result_t unregister_driver(const std::function<bool()> &stop_requested = {});

  /**
   * @brief SteamVR（vrserver）是不是在跑。給 `--steamvr-driver uninstall --wait-steamvr` 的等待迴圈用：
   *        `unregister_driver()` 回 `steamvr-running` 之後，等待期間只用這個查（唯讀、不進編排執行緒、不寫 step log），
   *        它結束了才再呼叫一次 `unregister_driver()`。任何執行緒都可以呼叫。
   */
  bool steamvr_running();

  /// §VR-COMPAT：SteamVR 目前歸屬與狀態（任何執行緒可呼叫；只讀 atomic、短暫鎖與 protected 標記）
  struct steamvr_status_t {
    uint32_t pid = 0;  ///< vrserver.exe PID（0＝沒在跑）
    bool started_by_us = false;  ///< 由 VipleStream 啟動（已知 PID 相符或有 guard marker）
    bool active_session = false;  ///< 目前有活躍的 VipleStream SteamVR 場次（含 HOLD／正在呈現）
    bool exiting = false;  ///< 已送出結束要求或行程已進入結束狀態
  };

  steamvr_status_t steamvr_status();

  /// §VR-COMPAT：/launch 決定路線之前若偵測到我們啟動或正在結束中的 SteamVR 尚未完全退出，最多等待 20 秒。
  /// 僅在沒有活躍場次時等待；絕不等待或結束使用者自己的 SteamVR。
  void wait_exiting_steamvr_before_launch();

  /**
   * @brief §VR-HOST-ACTION（docs/specs/vr_host_action.md 第 4 節）：呼叫者（配對憑證的 uuid）自己的 HOLD。
   *        別的頭盔、沒有配對身分、沒有 HOLD 一律回 state=none。cancel＝取消這個頭盔的 HOLD（照一般收場），回 none。
   *        任何執行緒都可以呼叫（只拿 HOLD 自己的鎖）。
   */
  host_action::hold_info_t hold_query(const std::string &caller_uuid, bool cancel);

  /// §VR-HOST-ACTION：一般（非 VR）的 /launch 成功了；是 HOLD 中的頭盔的話記一行 log（HOLD 不受影響）
  void note_desktop_launch(const std::string &caller_uuid, const std::string &app_id);

  /// §VR-LAUNCH-LEFTOVER：同一款遊戲又有新的 /launch 或 /resume（VR 或平面）時取消殘留啟動的監看。
  /// new_launch＝這是一次新的啟動（/resume 接回執行中的那一份不是）：還在收場的舊場次之後就不會把 Steam 手上那一次
  /// 登記成殘留。回這款遊戲目前的啟動序號（編排自己送出啟動時記下來用）。
  uint64_t cancel_leftover_launch(const std::string &steam_app_id, bool new_launch = true);

  /// §T53：上一場 leftover launch 監看的現況（/launch 判斷要不要先收掉 SteamVR）。
  struct leftover_watch_t {
    bool active = false;  ///< 有殘留啟動正在監看（排隊或處理中）
    bool steamvr_started_after_watch = false;  ///< SteamVR 啟動時刻晚於進行中的監看開始時刻（只有 Windows 會成立）
    std::vector<uint32_t> appids;  ///< 正在監看的遊戲（判斷 SteamVR 上跑的是不是它就是留下來的那一款）
  };
  leftover_watch_t leftover_watch();

  /// §T53：/launch 要用雙卡／runtime、SteamVR 卻被上一場留下的遊戲帶起來時，先收掉留下來的遊戲與 SteamVR。
  /// 沿用既有的 terminate_game_processes／settle_steamvr／quit_steamvr 與逾時（只有 Windows 會動手）；
  /// force＝照 vrForce 流程允許強制結束 SteamVR（沒有 guard 時）。全部結束才回 true。
  bool stop_leftover_steamvr_before_launch(bool force);
}  // namespace vr::orchestrator
