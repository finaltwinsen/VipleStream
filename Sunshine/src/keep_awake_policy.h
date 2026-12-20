/**
 * @file src/keep_awake_policy.h
 * @brief §MEDIA-AWAKE／§STREAM-AWAKE：Linux keep-awake 的純邏輯（到期時間只往後延、失敗冷卻與斷線重取）。
 *
 * 不依賴 GIO／D-Bus，單元測試在 tests/unit/test_keep_awake.cpp。
 */
#pragma once

#include <algorithm>
#include <chrono>

namespace keep_awake_policy {

  using clock = std::chrono::steady_clock;
  using time_point = clock::time_point;

  /// 三個 D-Bus 介面都失敗後，要等超過這個時間才會在下一次「從沒持有變成要持有」時重試。
  constexpr auto k_retry_cooldown = std::chrono::minutes(10);

  /// 呼叫端傳入 0 或負數時保底保留的分鐘數。
  constexpr int k_min_minutes = 1;

  enum class action_e {
    none,
    acquire,
    release,
  };

  /// 純狀態機（時間由呼叫端給）；多執行緒同步由呼叫端負責。
  struct state_t {
    bool held = false;
    time_point until {};
    bool has_failed = false;
    time_point last_fail {};
    bool warn_logged = false;

    /// 要求把保留到期時間延到 now + minutes；只往後延，不會縮短既有的到期時間。
    void extend(time_point now, int minutes) noexcept {
      const int clamped = minutes > 0 ? minutes : k_min_minutes;
      const auto target = now + std::chrono::minutes(clamped);
      until = (until == time_point {}) ? target : std::max(until, target);
    }

    /// 依目前狀態決定下一步動作。connection_lost＝已持有但 D-Bus 連線已斷（例如桌面重新登入）。
    action_e next_action(time_point now, bool connection_lost = false) noexcept {
      if (held && connection_lost) {
        // 原本 held 為真代表先前取得成功，不會被 has_failed 擋住；未到期就立刻重新取得。
        held = false;
      }
      if (held) {
        return now >= until ? action_e::release : action_e::none;
      }
      if (until != time_point {} && now < until) {
        if (!has_failed || (now - last_fail) > k_retry_cooldown) {
          return action_e::acquire;
        }
      }
      return action_e::none;
    }

    void on_acquired() noexcept {
      held = true;
      has_failed = false;
    }

    /// 回傳 true 代表整個行程第一次失敗（呼叫端據此印一次 warning）。
    bool on_acquire_failed(time_point now) noexcept {
      held = false;
      has_failed = true;
      last_fail = now;
      const bool first = !warn_logged;
      warn_logged = true;
      return first;
    }

    /// 釋放完成：不動 until，避免釋放途中新進來的 extend() 被清掉。
    void on_released() noexcept {
      held = false;
    }
  };

}  // namespace keep_awake_policy
