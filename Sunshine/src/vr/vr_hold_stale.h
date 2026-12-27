/**
 * @file src/vr/vr_hold_stale.h
 * @brief §VR-HOLD-STALE：上一次啟動因 Steam 等待使用者回應對話框而放棄後，
 *        下一次啟動若超過門檻仍無任何反應，判斷是否需要重啟 Steam 用戶端。
 *        純邏輯、平台無關，供編排器與單元測試共用。
 */
#pragma once

#include <cstdint>
#include <string>

namespace vr::hold_stale {

  /// 送出啟動網址後，多久沒看到該 appid 的任何 Steam 事件就判定被舊對話框卡住（毫秒）
  inline constexpr int64_t k_no_reaction_ms = 20000;

  /// 未回應對話框記憶的最長保留時間（毫秒，12 小時）
  inline constexpr int64_t k_memory_max_age_ms = 12LL * 60 * 60 * 1000;

  /// 優雅要求 Steam 關閉的等待上限（毫秒，同 nvhttp.cpp 切帳號流程）
  inline constexpr int64_t k_graceful_shutdown_ms = 15000;

  /// 上一次因 Steam 等待使用者回應而放棄的紀錄（行程內狀態）
  struct abandoned_dialog_t {
    std::string task;  ///< 對話框種類字串（ev.task）
    int64_t at_ms = 0;  ///< 放棄時的單調時鐘毫秒數
    uint32_t appid = 0;  ///< 當時嘗試啟動的 Steam AppID
    uint32_t steam_pid = 0;  ///< 放棄當時主控台 Steam 行程 PID
    uint64_t steam_start_id = 0;  ///< 放棄當時主控台 Steam 行程建立時刻
    bool swallowed = false;  ///< §VR-HOLD-OLD-PROMPT：親眼看到 Steam 收了這款遊戲的啟動卻不處理
    bool steamvr = false;  ///< 發生在 SteamVR 開著的場次
  };

  /// 判斷記憶年齡是否在上限內（時鐘倒退或上限為負時視為無效）
  constexpr bool is_memory_fresh(int64_t recorded_at_ms, int64_t now_ms, int64_t max_age_ms = k_memory_max_age_ms) {
    if (max_age_ms < 0 || now_ms < recorded_at_ms) {
      return false;
    }
    return (static_cast<uint64_t>(now_ms) - static_cast<uint64_t>(recorded_at_ms)) <= static_cast<uint64_t>(max_age_ms);
  }

  /// 判斷目前的 Steam 是否仍是放棄對話框當時的那一個行程
  constexpr bool is_same_steam_instance(
    uint32_t recorded_pid,
    uint64_t recorded_start_id,
    uint32_t current_pid,
    uint64_t current_start_id
  ) {
    return recorded_pid != 0 && recorded_start_id != 0 && recorded_pid == current_pid && recorded_start_id == current_start_id;
  }

  /// 判斷本次嘗試是否要重啟 Steam 用戶端
  struct restart_check_t {
    bool has_abandoned_dialog = false;  ///< 是否記著上一次因等使用者回應而放棄
    int64_t elapsed_ms = 0;  ///< 從送出啟動網址到現在經過的毫秒數
    int64_t memory_age_ms = 0;  ///< 距離設記憶經過的毫秒數（負值或超過上限視為過期）
    bool same_steam_instance = false;  ///< 當前 Steam 是否仍為記下對話框時的同一個行程（預設 false 以策安全）
    bool other_game_running = false;  ///< 主機上是否有別的 Steam 遊戲正在執行
    bool steam_event_seen = false;  ///< 這段時間內是否有看到這個 appid 的 Steam 事件
    bool game_or_runtime_seen = false;  ///< 這段時間內是否有看到遊戲或 runtime 行程
    bool already_restarted = false;  ///< 這次嘗試是否已經重啟過 Steam
  };

  /// 只有記著未過期的未回應對話框、仍是同一個 Steam 行程、無別的遊戲在跑、尚未重啟過、沒有任何 Steam 事件或遊戲行程，且已超過門檻時才重啟
  constexpr bool should_restart_steam(
    const restart_check_t &in,
    int64_t threshold_ms = k_no_reaction_ms,
    int64_t max_age_ms = k_memory_max_age_ms
  ) {
    if (!in.has_abandoned_dialog || in.already_restarted) {
      return false;
    }
    if (max_age_ms < 0 || in.memory_age_ms < 0 || in.memory_age_ms > max_age_ms) {
      return false;
    }
    if (!in.same_steam_instance || in.other_game_running) {
      return false;
    }
    if (in.steam_event_seen || in.game_or_runtime_seen) {
      return false;
    }
    return in.elapsed_ms >= threshold_ms;
  }

  /// §STEAM-HUSK：行程至少活了這麼久才可能是空殼（剛啟動的 Steam 有一小段時間也還沒開介面、沒寫登錄）
  inline constexpr int64_t k_husk_min_age_ms = 15000;

  /// §STEAM-HUSK：我們啟動的 Steam 過了這麼久還沒登入就重開一次（正常 3～5 秒；偶爾會停在開始登入之前不動）
  inline constexpr int64_t k_login_retry_ms = 25000;

  /// §STEAM-HUSK：我們啟動的 Steam 連行程都不見、而且持續這麼久＝啟動途中自己當掉了（自我更新時的重新啟動只空一瞬間）
  inline constexpr int64_t k_login_gone_ms = 4000;

  /// §STEAM-HUSK：等登入期間每次輪詢餵一次「Steam 還在不在」；連續不在滿 k_login_gone_ms 回 true，不必等滿 k_login_retry_ms
  struct login_gone_t {
    int64_t since_ms = -1;  ///< 這一段「不在」從何時開始；-1＝還在

    constexpr bool update(int64_t now_ms, bool steam_running) {
      if (steam_running) {
        since_ms = -1;
        return false;
      }
      if (since_ms < 0) {
        since_ms = now_ms;
      }
      return now_ms - since_ms >= k_login_gone_ms;
    }
  };

  /// §STEAM-HUSK：條件要持續這麼久才算。正常關閉時介面行程先走，steam.exe 隨後一兩秒就結束
  inline constexpr int64_t k_husk_confirm_ms = 4000;

  /// §STEAM-HUSK：主控台工作階段裡 Steam 的現況
  struct husk_check_t {
    int steam_procs = 0;  ///< steam.exe 個數
    int helper_procs = 0;  ///< steamwebhelper.exe 個數（介面與登入都靠它）
    bool ui_loaded = false;  ///< 每個 steam.exe 都載入過主介面（steamui.dll）；還在自我更新的沒有，不能動它
    int64_t youngest_age_ms = 0;  ///< 最晚啟動的 steam.exe 活了多久；查不到給 0
    uint32_t active_pid = 0;  ///< 登錄 ActiveProcess\pid；Steam 開始關閉時會清成 0
    uint32_t active_user = 0;  ///< 登錄 ActiveProcess\ActiveUser；登出後是 0
  };

  /// Steam 是不是只剩空殼：已登出、介面沒了，行程卻沒結束。這時新的 steam.exe 只會把命令交給它然後離開，
  /// 遊戲永遠不會開、也永遠等不到登入。2026-12-24 起的 Steam 關閉時偶爾不會結束（Windows 重新啟動、`-shutdown` 各遇過一次）。
  constexpr bool is_steam_husk(const husk_check_t &in) {
    return in.steam_procs > 0 && in.helper_procs == 0 && in.active_pid == 0 && in.active_user == 0 &&
           in.ui_loaded && in.youngest_age_ms >= k_husk_min_age_ms;
  }


  /// §VR-HOLD-OLD-PROMPT，SteamVR 路徑：啟動 SteamVR 之前要不要先重開 Steam
  struct pre_restart_check_t {
    bool has_memory = false;  ///< 記著這款遊戲上一次沒有回答的對話框
    bool no_window = false;  ///< SteamVR 開著時的 host_action::is_session_conflict()：主機上沒有視窗可以按
    bool swallowed = false;  ///< 見 abandoned_dialog_t::swallowed
    bool memory_fresh = false;
    bool same_steam_instance = false;
    bool prompt_in_log = false;  ///< Steam 的 log 到現在仍停在那個等待（往下走了或 Steam 重開過會是 false；在主機上按取消 Steam 不寫，仍是 true）
    bool other_game_running = false;
    bool auto_login = false;  ///< Steam 記住了帳號：關掉之後能自己登入回來
  };

  inline bool should_restart_before_launch(const pre_restart_check_t &in) {
    return in.has_memory && in.memory_fresh && in.same_steam_instance && in.prompt_in_log && !in.other_game_running && in.auto_login &&
           (in.swallowed || in.no_window);
  }
}  // namespace vr::hold_stale
