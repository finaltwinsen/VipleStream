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

}  // namespace vr::hold_stale
