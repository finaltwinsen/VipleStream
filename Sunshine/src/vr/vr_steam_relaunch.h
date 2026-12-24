/**
 * @file src/vr/vr_steam_relaunch.h
 * @brief §VR-RELAUNCH-DIAG（2026-12-24）：上一場 VR 遊戲收掉後很快再開，Steam 收了網址卻沒開遊戲。
 *        純邏輯，只用標準函式庫（單元測試 tests/unit/test_vr_steam_relaunch.cpp）。
 *
 * 兩台主機的真實 content_log：遊戲開著時是 `Fully Installed,App Running,`，結束後變回 `Fully Installed,`。
 * 只有 content_log 還標著 App Running、而且安裝目錄底下沒有遊戲行程時，
 * 才在送出前等它清掉（最多 10 秒，等不到照舊送出；使用者停止立刻放棄）；其他情況完全照舊直接送出，
 * 並在送出後沒接上時印一行 [VIPLE-VR-LAUNCH-DIAG] 讓下一次看得出是哪一種。
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace vr::steam_relaunch {
  /// 送出啟動前，content_log 還標著上一場 App Running 時最多等這麼久
  constexpr int64_t k_previous_exit_wait_ms = 10 * 1000;

  enum class previous_action_e : uint8_t {
    send,     ///< 沒有上一場仍標成執行中的證據：照舊送出
    wait,     ///< content_log 還標著 App Running：等它清掉
    give_up,  ///< 等滿上限還在：不再等，照舊送出（紀錄可能是當掉的 Steam 留下的，不可以因此開不了遊戲）
    stopped,  ///< 使用者要求停止：立刻結束等待
  };

  /// 送出前閘門：只有 content_log 標著上一場還在跑、而且目前找不到遊戲行程時才等。
  /// 已經有遊戲行程（使用者自己開的）時照舊送出，不改既有行為。
  inline previous_action_e previous_action(bool content_app_running, bool game_process_running, bool stopped,
                                            int64_t waited_ms, int64_t max_wait_ms = k_previous_exit_wait_ms) {
    if (stopped) {
      return previous_action_e::stopped;
    }
    if (!content_app_running || game_process_running) {
      return previous_action_e::send;
    }
    if (waited_ms >= max_wait_ms) {
      return previous_action_e::give_up;
    }
    return previous_action_e::wait;
  }

  // ── 送出後沒接上的診斷 ─────────────────────────────────────────────────────

  enum class reason_e : uint8_t {
    connected,
    game_running_no_runtime,    ///< 遊戲行程有出現，但 runtime 沒接上
    game_exited,                ///< 遊戲行程出現過又消失
    previous_still_running,     ///< 沒有遊戲行程，但 content_log 還標著 App Running
    steam_restarted,            ///< 等待期間 console_log 出現 Client version（Steam 重開）
    host_dialog,                ///< 看到 Steam 要使用者回答的對話框（或自動步驟帶了細節）
    game_updating,              ///< content_log／LaunchApp failed 顯示這款還在更新
    steam_busy,                 ///< 看到 Steam 自己在做長時間步驟（著色器、雲端同步…）
    steam_reacted_no_process,   ///< console_log 有這款的 GameAction，但沒看到遊戲行程
    previous_was_running,       ///< 送出前 content_log 還標著上一場 App Running（之後清掉了）
    no_steam_reaction,          ///< 完全沒有 Steam 收到這次啟動的痕跡（可能被合併、略過或還在忙）
  };

  inline const char *reason_name(reason_e r) {
    switch (r) {
      case reason_e::connected:
        return "connected";
      case reason_e::game_running_no_runtime:
        return "game-running-no-runtime";
      case reason_e::game_exited:
        return "game-exited";
      case reason_e::previous_still_running:
        return "previous-still-running";
      case reason_e::steam_restarted:
        return "steam-restarted";
      case reason_e::host_dialog:
        return "host-dialog";
      case reason_e::game_updating:
        return "game-updating";
      case reason_e::steam_busy:
        return "steam-busy";
      case reason_e::steam_reacted_no_process:
        return "steam-reacted-no-process";
      case reason_e::previous_was_running:
        return "previous-was-running";
      case reason_e::no_steam_reaction:
        return "no-steam-reaction";
    }
    return "no-steam-reaction";
  }

  struct diag_input_t {
    uint32_t appid = 0;
    int64_t elapsed_ms = 0;
    bool stopped = false;
    bool connected = false;
    bool game_seen = false;
    bool running_now = false;
    bool app_seen = false;         ///< console_log 看過這款的 GameAction 行
    int app_lines = 0;
    int actions_seen = 0;          ///< 這款看過幾個不同的 ActionID
    int track_state = 0;           ///< host_action::launch_state_e（none=0 pending=1 asking=2 done=3）
    std::string track_task;
    bool steam_restarted = false;
    bool dialog_seen = false;
    std::string dialog;
    bool steam_busy = false;
    std::string busy;
    bool update_waiting = false;
    bool update_in_progress = false;
    bool prev_running_at_launch = false;
    bool content_seen = false;
    bool content_app_running = false;
    bool content_update_pending = false;
    bool content_update_running = false;
    bool content_installed = false;
  };

  inline reason_e classify(const diag_input_t &d) {
    if (d.connected) {
      return reason_e::connected;
    }
    if (d.game_seen && d.running_now) {
      return reason_e::game_running_no_runtime;
    }
    if (d.game_seen) {
      return reason_e::game_exited;
    }
    if (d.content_app_running) {
      return reason_e::previous_still_running;
    }
    if (d.steam_restarted) {
      return reason_e::steam_restarted;
    }
    if (d.dialog_seen) {
      return reason_e::host_dialog;
    }
    if (d.update_waiting || d.update_in_progress || d.content_update_pending || d.content_update_running) {
      return reason_e::game_updating;
    }
    if (d.steam_busy) {
      return reason_e::steam_busy;
    }
    if (d.app_seen) {
      return reason_e::steam_reacted_no_process;
    }
    if (d.prev_running_at_launch) {
      return reason_e::previous_was_running;
    }
    return reason_e::no_steam_reaction;
  }

  namespace detail {
    inline std::string token(std::string_view s, size_t max_len = 64) {
      std::string out;
      for (const char c : s) {
        if (out.size() >= max_len) {
          break;
        }
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
          break;
        }
        out.push_back(c);
      }
      return out.empty() ? std::string("-") : out;
    }
  }  // namespace detail

  inline const char *track_state_name(int s) {
    switch (s) {
      case 0:
        return "none";
      case 1:
        return "pending";
      case 2:
        return "asking";
      case 3:
        return "done";
      default:
        return "unknown";
    }
  }

  /// 一行穩定的診斷輸出（不含路徑、遊戲名或自由文字；task 名稱只留英數與 _-）
  inline std::string format_diag(const diag_input_t &d) {
    std::string out = "[VIPLE-VR-LAUNCH-DIAG] appid=" + std::to_string(d.appid);
    out += " why=";
    out += reason_name(classify(d));
    out += " elapsedMs=" + std::to_string(d.elapsed_ms);
    out += " stopped=" + std::to_string(d.stopped ? 1 : 0);
    out += " connected=" + std::to_string(d.connected ? 1 : 0);
    out += " gameSeen=" + std::to_string(d.game_seen ? 1 : 0);
    out += " running=" + std::to_string(d.running_now ? 1 : 0);
    out += " appSeen=" + std::to_string(d.app_seen ? 1 : 0);
    out += " appLines=" + std::to_string(d.app_lines);
    out += " actions=" + std::to_string(d.actions_seen);
    out += " track=";
    out += track_state_name(d.track_state);
    out += " task=" + detail::token(d.track_task);
    out += " steamRestarted=" + std::to_string(d.steam_restarted ? 1 : 0);
    out += " dialogSeen=" + std::to_string(d.dialog_seen ? 1 : 0);
    out += " dialog=" + detail::token(d.dialog);
    out += " steamBusy=" + std::to_string(d.steam_busy ? 1 : 0);
    out += " busy=" + detail::token(d.busy);
    out += " updateWaiting=" + std::to_string(d.update_waiting ? 1 : 0);
    out += " updateInProgress=" + std::to_string(d.update_in_progress ? 1 : 0);
    out += " prevRunningAtLaunch=" + std::to_string(d.prev_running_at_launch ? 1 : 0);
    out += " contentSeen=" + std::to_string(d.content_seen ? 1 : 0);
    out += " contentRunning=" + std::to_string(d.content_app_running ? 1 : 0);
    out += " contentUpdatePending=" + std::to_string(d.content_update_pending ? 1 : 0);
    out += " contentUpdateRunning=" + std::to_string(d.content_update_running ? 1 : 0);
    out += " contentInstalled=" + std::to_string(d.content_installed ? 1 : 0);
    return out;
  }
}  // namespace vr::steam_relaunch
