/**
 * @file src/vr/vr_host_action.h
 * @brief §VR-HOST-ACTION（docs/specs/vr_host_action.md 第 2、3 節）：Steam 開 VR 遊戲時在主機桌面跳對話框
 *        （授權合約、選擇啟動方式、雲端存檔衝突……），戴著頭盔的人看不到，以前只能等到逾時報錯。
 *
 * 這個檔案只放平台無關、可以單獨測試的部分（只用標準函式庫）：
 *   - parse_line()：解析 Steam `logs/console_log.txt` 的 `GameAction` 行。
 *   - detector_t：開遊戲之後讀到的新行 → 「需要使用者在主機上處理」／「使用者處理了」。時間由呼叫端給（毫秒）。
 *   - hold_t：server 的 HOLD 狀態（waiting → ready → 接回／取消／逾時）。時間同樣由呼叫端給。
 *   - tail_reader_t：從檔案目前的結尾往後讀新寫入的完整行；處理 log 輪替（檔案變小、或換了一個檔案）。
 *
 * 編排器（vr_orchestrator.cpp）在 Windows 與 Linux 兩條路都用這裡的邏輯；STATE code 24（VipleVr.h 的
 * VIPLE_VR_STATE_CODE_HOST_ACTION_REQUIRED）與 `/viplevrhold`（nvhttp）是和頭盔之間的介面。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
  #include <sys/stat.h>
#endif

namespace vr::host_action {
  /// 規格第 2 節：`waiting for user response` 之後這麼久沒有 `continues`＝要使用者在主機上處理
  constexpr int64_t k_grace_ms = 2000;
  /// Premium Bowling 等遊戲第一次啟動時 ShowInterstitials 會跑 2～3 秒，寬限放寬到 8 秒避免誤判成對話框
  constexpr int64_t k_interstitial_grace_ms = 8000;
  /// 規格第 3 節：HOLD 最久等這麼久（使用者一直沒去主機桌面處理）
  constexpr int64_t k_hold_max_ms = 10LL * 60 * 1000;
  /// 規格第 3 節：遊戲接上之後（ready）等頭盔回來接的上限
  constexpr int64_t k_ready_max_ms = 2LL * 60 * 1000;

  inline int64_t grace_for_task(std::string_view task, int64_t default_grace_ms = k_grace_ms) {
    if (task == "ShowInterstitials") {
      return std::max(default_grace_ms, k_interstitial_grace_ms);
    }
    return default_grace_ms;
  }

  enum class line_kind_e : uint8_t {
    waiting,  ///< `LaunchApp waiting for user response to <Task> "<細節>"`
    continues,  ///< `LaunchApp continues with user response "<回應>"`（回應不一定等於 Task：ShowLaunchOption 回 "0"）
    changed,  ///< `LaunchApp changed task to <Task> with ""`
    failed,  ///< `LaunchApp changed task to Failed …`／`LaunchApp failed …`／含 `AppError`
    other,  ///< 其他 GameAction 行
  };

  struct game_action_t {
    uint32_t appid = 0;
    uint32_t action = 0;
    line_kind_e kind = line_kind_e::other;
    std::string task;  ///< waiting／changed 的 Task 名稱；continues 的回應字串（已經過 sanitize_task）
    /// waiting 行引號裡的細節（已經過 sanitize_task）。Steam 自己跑的步驟都是空字串；有內容＝跳出了對話框，
    /// 例如 `SynchronizingCloud "pendingcloudsessions"`（別台裝置還有沒結束的雲端存檔）、`"syncfailed"`（同步失敗）。
    std::string detail;
  };

  /// Task 名稱只留英數與底線、最長 64 字（會出現在 log 與 /viplevrhold 的回應裡）
  inline std::string sanitize_task(std::string_view s) {
    std::string out;
    for (const char c : s) {
      if (out.size() >= 64) {
        break;
      }
      if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
        out.push_back(c);
      }
    }
    return out;
  }

  namespace detail {
    /// s 從 pos 起的十進位數字（至少一位）；成功時 pos 移到數字後面
    inline bool read_u32(std::string_view s, size_t &pos, uint32_t &out) {
      uint64_t v = 0;
      const size_t start = pos;
      while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        v = v * 10 + static_cast<uint64_t>(s[pos] - '0');
        if (v > 0xFFFFFFFFull) {
          return false;
        }
        ++pos;
      }
      if (pos == start) {
        return false;
      }
      out = static_cast<uint32_t>(v);
      return true;
    }

    inline bool consume(std::string_view s, size_t &pos, std::string_view lit) {
      if (s.substr(pos, lit.size()) != lit) {
        return false;
      }
      pos += lit.size();
      return true;
    }

    /// 從 pos 起取一個「字」（到空白或結尾）
    inline std::string_view word(std::string_view s, size_t pos) {
      size_t e = pos;
      while (e < s.size() && s[e] != ' ' && s[e] != '\t' && s[e] != '\r' && s[e] != '\n') {
        ++e;
      }
      return s.substr(pos, e - pos);
    }

    /// 清理可印 ASCII 原因字串（去頭尾空白、引號改單引號、限制長度）
    inline std::string sanitize_reason(std::string_view s) {
      std::string out;
      out.reserve(std::min<size_t>(s.size(), 96));
      for (const char c : s) {
        if (out.size() >= 96) {
          break;
        }
        if (c >= 0x20 && c <= 0x7E) {
          out.push_back(c == '"' ? '\'' : c);
        }
      }
      while (!out.empty() && out.front() == ' ') {
        out.erase(out.begin());
      }
      while (!out.empty() && out.back() == ' ') {
        out.pop_back();
      }
      return out;
    }

    /// 取出 `Failed with "..."` 裡的內容
    inline std::string extract_quoted(std::string_view s) {
      const size_t q1 = s.find('"');
      if (q1 == std::string_view::npos) {
        return {};
      }
      const size_t q2 = s.find('"', q1 + 1);
      if (q2 == std::string_view::npos || q2 <= q1 + 1) {
        return {};
      }
      return sanitize_reason(s.substr(q1 + 1, q2 - q1 - 1));
    }
  }  // namespace detail

  /**
   * @brief 解析一行 console_log。不是 `GameAction [AppID <n>, ActionID <n>] : LaunchApp …` 的行回 nullopt。
   *        行首的 `[日期 時間] ` 可有可無（只找 `GameAction [AppID `）。
   */
  inline std::optional<game_action_t> parse_line(std::string_view line) {
    constexpr std::string_view k_head = "GameAction [AppID ";
    const size_t at = line.find(k_head);
    if (at == std::string_view::npos) {
      return std::nullopt;
    }
    game_action_t r;
    size_t pos = at + k_head.size();
    if (!detail::read_u32(line, pos, r.appid) || !detail::consume(line, pos, ", ActionID ") || !detail::read_u32(line, pos, r.action) ||
        !detail::consume(line, pos, "] : ")) {
      return std::nullopt;
    }
    const std::string_view rest = line.substr(pos);
    constexpr std::string_view k_waiting = "LaunchApp waiting for user response to ";
    constexpr std::string_view k_continues = "LaunchApp continues with user response ";
    constexpr std::string_view k_changed = "LaunchApp changed task to ";
    constexpr std::string_view k_failed = "LaunchApp failed";
    if (rest.substr(0, k_waiting.size()) == k_waiting) {
      r.kind = line_kind_e::waiting;
      r.task = sanitize_task(detail::word(rest, k_waiting.size()));
      r.detail = sanitize_task(detail::extract_quoted(rest.substr(k_waiting.size())));
    } else if (rest.substr(0, k_continues.size()) == k_continues) {
      r.kind = line_kind_e::continues;
      r.task = sanitize_task(rest.substr(k_continues.size()));
    } else if (rest.substr(0, k_changed.size()) == k_changed) {
      r.task = sanitize_task(detail::word(rest, k_changed.size()));
      if (r.task == "Failed") {
        r.kind = line_kind_e::failed;
        const std::string detail = detail::extract_quoted(rest.substr(k_changed.size()));
        if (!detail.empty()) {
          r.task = detail;
        }
      } else {
        r.kind = line_kind_e::changed;
      }
    } else if (rest.substr(0, k_failed.size()) == k_failed || rest.find("AppError") != std::string_view::npos) {
      r.kind = line_kind_e::failed;
      r.task = detail::sanitize_reason(rest);
      if (r.task.empty()) {
        r.task = "Failed";
      }
    } else {
      r.kind = line_kind_e::other;
    }
    return r;
  }

  /**
   * @brief §VR-HOLD-AUTOTASK（2026-12-08）：這個 Task 是 Steam 自己在做事（不是對話框），不需要使用者到主機上處理。
   *
   * Steam 對每個啟動步驟都寫 `waiting for user response to <Task>`，連它自己會跑完的步驟也一樣。12-08 無人測試
   * 第一次開 Moss：`ProcessingShaderCache`（處理 Vulkan 著色器，可能好幾分鐘，會自己結束）被當成「要使用者回答」，
   * 頭盔被請去桌面串流。對話框類的 Task 名稱都是 Show… 開頭（ShowLaunchOption、ShowEula、ShowInterstitials…）；
   * 這裡列的是看得出在做事的字首。認不得的名稱照舊當成要使用者處理。
   */
  inline bool is_auto_task(std::string_view task) {
    constexpr std::string_view k_auto_prefix[] = {
      "Processing",  // ProcessingShaderCache、ProcessingInstallScript
      "Synchronizing",  // SynchronizingCloud、SynchronizingControllerConfig
      "Updating",
      "Verifying",
      "Creating",  // CreatingProcess
      "Waiting",  // WaitingGameWindow
      "Delay",  // DelayLaunch
      "SiteLicense",  // SiteLicenseSeatCheckout
      "Prefetch",
      "Downloading",
      "Preallocating",
    };
    for (const auto pre : k_auto_prefix) {
      if (task.substr(0, pre.size()) == pre) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief §VR-HOLD-EULA（2026-12-08）：Steam 介面的 log（`logs/webhelper_js.txt`）裡「這款遊戲的授權合約都接受了」那一行。
   *
   * 12-08 配戴（Linux host）：使用者在主機桌面按了 EULA 的「接受」，Steam 記了 `accepted eula <appid>_eula_0`、
   * `eulas complete <appid>_eula_0`，但那一次啟動沒有繼續——console_log 沒有 `continues`、遊戲沒起來，HOLD 一直停在
   * waiting，頭盔一再請使用者去回答。使用者取消後重開一次（EULA 已經接受過）才正常。這一行用來知道「可以重送啟動了」。
   * 按「取消」不會寫任何一行。
   */
  inline bool is_eula_complete_line(std::string_view line, uint32_t appid) {
    constexpr std::string_view k_head = "eulas complete ";
    const size_t at = line.find(k_head);
    if (at == std::string_view::npos) {
      return false;
    }
    size_t pos = at + k_head.size();
    uint32_t id = 0;
    return detail::read_u32(line, pos, id) && id == appid && pos < line.size() && line[pos] == '_';
  }

  struct event_t {
    enum class kind_e : uint8_t {
      none,
      needs_user,  ///< 等使用者回應超過寬限：要在主機上處理，原因＝task
      user_responded,  ///< 之前回報過的那一次等待結束了（continues，或使用者取消後又開了一次＝換了 ActionID）
      steam_busy,  ///< §VR-HOLD-AUTOTASK：Steam 自己在做事超過寬限（task＝在做什麼）；不用使用者處理，只是要多等
      launch_failed,  ///< Steam 啟動這個 app 失敗（Failed／AppError），不必再等滿 90 秒
    };
    kind_e kind = kind_e::none;
    std::string task;
    uint32_t action = 0;
  };

  /**
   * @brief 規格第 2 節的判斷。只餵「開遊戲之後」新寫入的行（tail_reader_t 從結尾開始讀），只看這一款遊戲的 AppID。
   *        Steam 取消時不寫 continues、這個 ActionID 就沒有後續了——偵測不出來，HOLD 以遊戲有沒有起來為準。
   */
  class detector_t {
  public:
    explicit detector_t(uint32_t appid, int64_t grace_ms = k_grace_ms):
        appid_(appid),
        grace_ms_(grace_ms) {
    }

    uint32_t appid() const {
      return appid_;
    }

    /// 一行新的 log；now_ms＝讀到這一行的時間（不用 log 上的秒數：只到秒、而且是牆上時間）
    event_t feed(std::string_view line, int64_t now_ms) {
      const auto a = parse_line(line);
      if (!a || a->appid != appid_) {
        return {};
      }
      event_t ev;
      if (pending_ && a->action != pending_->action) {
        // 使用者在主機上取消、又從 Steam 開了一次：舊的那一次不會再有後續
        ev = end_pending();
      }
      switch (a->kind) {
        case line_kind_e::waiting:
          if (pending_ && pending_->reported) {
            // 同一個 ActionID 接著等下一個對話框（中間沒有 continues 的話不會發生；保險起見先結束舊的）
            ev = end_pending();
          }
          pending_ = pending_t {a->action, a->task, now_ms, false, false, a->detail};
          break;
        case line_kind_e::continues:
          if (pending_ && pending_->action == a->action) {
            ev = end_pending();
          }
          break;
        case line_kind_e::failed:
          pending_.reset();
          ev = {event_t::kind_e::launch_failed, a->task, a->action};
          break;
        default:
          break;
      }
      return ev;
    }

    /// 沒有新行時也要定期呼叫：等待超過 grace 才回報（同一次等待只回報一次）
    event_t tick(int64_t now_ms) {
      if (pending_ && !pending_->reported && now_ms - pending_->since_ms >= grace_for_task(pending_->task, grace_ms_)) {
        pending_->reported = true;
        // §VR-HOLD-CLOUD-1214：自動步驟帶了細節＝Steam 在那一步跳了對話框（雲端存檔衝突等），要使用者處理
        if (is_auto_task(pending_->task) && pending_->detail.empty()) {
          pending_->busy = true;
          return {event_t::kind_e::steam_busy, pending_->task, pending_->action};
        }
        return {event_t::kind_e::needs_user, pending_->detail.empty() ? pending_->task : pending_->task + "_" + pending_->detail, pending_->action};
      }
      return {};
    }

    /// 目前有沒有一個已回報、還沒結束的等待
    bool waiting_reported() const {
      return pending_ && pending_->reported;
    }

    /// §VR-HOLD-AUTOTASK：Steam 正在做一個自己會跑完的步驟（已經超過 grace、還沒結束）
    bool steam_busy() const {
      return pending_ && pending_->busy;
    }

  private:
    struct pending_t {
      uint32_t action = 0;
      std::string task;
      int64_t since_ms = 0;
      bool reported = false;
      bool busy = false;  ///< reported 的是 steam_busy（不是 needs_user）
      std::string detail;  ///< waiting 行引號裡的細節（見 game_action_t::detail）
    };

    event_t end_pending() {
      event_t ev;
      if (pending_ && pending_->reported && !pending_->busy) {
        ev = {event_t::kind_e::user_responded, pending_->task, pending_->action};
      }
      pending_.reset();
      return ev;
    }

    uint32_t appid_;
    int64_t grace_ms_;
    std::optional<pending_t> pending_;
  };

  // ── HOLD（規格第 3 節）────────────────────────────────────────────────────────

  enum class hold_state_e : uint8_t {
    none,
    waiting,  ///< 在等使用者到主機桌面處理（頭盔可以離開、開桌面串流）
    ready,  ///< 遊戲的 runtime 接上了，等同一個頭盔回來接
  };

  enum class hold_end_e : uint8_t {
    none,
    cancelled,  ///< 頭盔取消（/viplevrhold?cancel=1）
    timeout,  ///< waiting 超過 k_hold_max_ms
    ready_timeout,  ///< ready 之後 k_ready_max_ms 內沒有回來接
  };

  inline const char *state_name(hold_state_e s) {
    switch (s) {
      case hold_state_e::waiting:
        return "waiting";
      case hold_state_e::ready:
        return "ready";
      default:
        return "none";
    }
  }

  inline const char *end_name(hold_end_e e) {
    switch (e) {
      case hold_end_e::cancelled:
        return "cancelled";
      case hold_end_e::timeout:
        return "timeout";
      case hold_end_e::ready_timeout:
        return "ready-timeout";
      default:
        return "none";
    }
  }

  /// /viplevrhold 回給呼叫者的內容
  struct hold_info_t {
    hold_state_e state = hold_state_e::none;
    std::string app_id;  ///< server 端的 app id（/launch 用的那個）
    std::string steam_app_id;
    std::string app_name;
    std::string task;
    int64_t seconds = 0;  ///< HOLD 已經多久
  };

  /**
   * @brief HOLD 的純邏輯（呼叫端自己上鎖）。誰在 HOLD 是用配對憑證的 uuid 認的；空的 uuid（沒有配對身分）不能接回、
   *        查詢、取消。結束（取消／逾時／接回）一律回到 none，結束原因由 tick() 回給編排器、接回由 take_attached() 取走。
   */
  class hold_t {
  public:
    hold_state_e state() const {
      return state_;
    }

    bool active() const {
      return state_ != hold_state_e::none;
    }

    /// none → waiting；已經在 waiting（同一次啟動又跳下一個對話框）只更新 task
    void enter(std::string owner_uuid, std::string app_id, std::string steam_app_id, std::string app_name, std::string task, int64_t now_ms) {
      if (state_ == hold_state_e::none) {
        owner_ = std::move(owner_uuid);
        app_id_ = std::move(app_id);
        steam_app_id_ = std::move(steam_app_id);
        app_name_ = std::move(app_name);
        since_ms_ = now_ms;
        ready_ms_ = 0;
        cancel_req_ = false;
        attached_ = false;
        state_ = hold_state_e::waiting;
      } else if (state_ == hold_state_e::ready) {
        // §VR-HOLD-EARLY：使用者回答完就先標成 ready（頭盔回 VR 等）；頭盔還沒回來接、Steam 又跳下一個對話框 → 回到 waiting
        state_ = hold_state_e::waiting;
        since_ms_ = now_ms;
        ready_ms_ = 0;
      }
      task_ = std::move(task);
    }

    /// waiting → ready（遊戲接上）；不在 waiting 時回 false
    bool mark_ready(int64_t now_ms) {
      if (state_ != hold_state_e::waiting || cancel_req_) {
        return false;
      }
      state_ = hold_state_e::ready;
      ready_ms_ = now_ms;
      return true;
    }

    bool owned_by(const std::string &uuid) const {
      return active() && !uuid.empty() && uuid == owner_;
    }

    /// HOLD 的是不是這個 app
    bool for_app(const std::string &app_id) const {
      return active() && !app_id.empty() && app_id == app_id_;
    }

    /// 頭盔要求取消（HTTP 執行緒）：之後查詢一律回 none，編排器下一次 tick() 收到 cancelled
    bool request_cancel(const std::string &uuid) {
      if (!owned_by(uuid) || cancel_req_) {
        return false;
      }
      cancel_req_ = true;
      return true;
    }

    /// 規格第 3.4 節：同一個頭盔對同一個 app 的 VR /launch，只在 ready 時接得上
    bool can_attach(const std::string &uuid, const std::string &app_id) const {
      return state_ == hold_state_e::ready && !cancel_req_ && owned_by(uuid) && !app_id.empty() && app_id == app_id_;
    }

    /// 接上：HOLD 結束（none），編排器用 take_attached() 取走
    bool attach(const std::string &uuid, const std::string &app_id) {
      if (!can_attach(uuid, app_id)) {
        return false;
      }
      state_ = hold_state_e::none;
      attached_ = true;
      return true;
    }

    bool take_attached() {
      const bool a = attached_;
      attached_ = false;
      return a;
    }

    /// 編排器定期呼叫：有結束條件成立就回原因並回到 none
    hold_end_e tick(int64_t now_ms) {
      if (state_ == hold_state_e::none) {
        return hold_end_e::none;
      }
      hold_end_e e = hold_end_e::none;
      if (cancel_req_) {
        e = hold_end_e::cancelled;
      } else if (state_ == hold_state_e::waiting && now_ms - since_ms_ >= k_hold_max_ms) {
        e = hold_end_e::timeout;
      } else if (state_ == hold_state_e::ready && now_ms - ready_ms_ >= k_ready_max_ms) {
        e = hold_end_e::ready_timeout;
      }
      if (e != hold_end_e::none) {
        clear();
      }
      return e;
    }

    /// 這一場以別的原因結束（遊戲自己結束、失敗、server 關閉）
    void clear() {
      state_ = hold_state_e::none;
      cancel_req_ = false;
      attached_ = false;
      owner_.clear();
      app_id_.clear();
      steam_app_id_.clear();
      app_name_.clear();
      task_.clear();
      since_ms_ = ready_ms_ = 0;
    }

    /// 規格第 4 節：只回呼叫者自己的 HOLD；別人查到的（或已要求取消的）是 none
    hold_info_t info_for(const std::string &uuid, int64_t now_ms) const {
      hold_info_t i;
      if (!owned_by(uuid) || cancel_req_) {
        return i;
      }
      i.state = state_;
      i.app_id = app_id_;
      i.steam_app_id = steam_app_id_;
      i.app_name = app_name_;
      i.task = task_;
      i.seconds = now_ms > since_ms_ ? (now_ms - since_ms_) / 1000 : 0;
      return i;
    }

    const std::string &task() const {
      return task_;
    }

    const std::string &owner() const {
      return owner_;
    }

  private:
    hold_state_e state_ = hold_state_e::none;
    std::string owner_;
    std::string app_id_;
    std::string steam_app_id_;
    std::string app_name_;
    std::string task_;
    int64_t since_ms_ = 0;
    int64_t ready_ms_ = 0;
    bool cancel_req_ = false;
    bool attached_ = false;
  };

  /// 編排器 stop()：HOLD 期間頭盔結束 VR 串流（/cancel、斷線後的 terminate）不收掉 HOLD；server 關閉、自我測試照收
  constexpr bool stop_keeps_hold(bool hold_active, bool headset_side_stop) {
    return hold_active && headset_side_stop;
  }

  enum class start_gate_e : uint8_t {
    normal,  ///< 沒有 HOLD：照原本的 start()
    attach,  ///< ready 中、同一個頭盔、同一個 app：直接接上
    busy,  ///< HOLD 中（別的頭盔、別的 app、或還在 waiting）：VR 啟動回 busy
  };

  inline start_gate_e start_gate(const hold_t &h, const std::string &uuid, const std::string &app_id) {
    if (!h.active()) {
      return start_gate_e::normal;
    }
    return h.can_attach(uuid, app_id) ? start_gate_e::attach : start_gate_e::busy;
  }

  // ── log 讀取 ──────────────────────────────────────────────────────────────────

  /// 檔案的身分（換了一個檔案＝輪替）。POSIX 用 st_dev／st_ino；Windows 回 0（只靠「檔案變小」判斷輪替）
  inline uint64_t file_identity(const std::filesystem::path &p) {
#ifndef _WIN32
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) {
      return 0;
    }
    return (static_cast<uint64_t>(st.st_dev) << 40) ^ static_cast<uint64_t>(st.st_ino);
#else
    (void) p;
    return 0;
#endif
  }

  /**
   * @brief 從 open_at_end() 那一刻的結尾開始，每次 poll() 回新寫入的完整行（沒有換行的尾巴留到下一次）。
   *        檔案變小、或身分變了（Steam 啟動時把舊檔改名、開新檔）→ 從新檔開頭讀。檔案不存在時什麼都不回，出現後從頭讀。
   */
  class tail_reader_t {
  public:
    tail_reader_t() = default;

    explicit tail_reader_t(std::filesystem::path p):
        path_(std::move(p)) {
    }

    const std::filesystem::path &path() const {
      return path_;
    }

    /// 記下目前的結尾（舊內容一律不讀）
    void open_at_end() {
      std::error_code ec;
      const auto sz = std::filesystem::file_size(path_, ec);
      offset_ = ec ? 0 : static_cast<uint64_t>(sz);
      ident_ = ec ? 0 : file_identity(path_);
      partial_.clear();
      opened_ = true;
    }

    /// 新寫入的完整行（去掉行尾的 \r）；cap＝這一次最多讀多少位元組（其餘留到下一次）
    std::vector<std::string> poll(size_t cap = 256 * 1024) {
      std::vector<std::string> lines;
      if (!opened_) {
        return lines;
      }
      std::error_code ec;
      const auto sz_raw = std::filesystem::file_size(path_, ec);
      if (ec) {
        // 不見了（輪替的瞬間）：等它再出現，從頭讀
        offset_ = 0;
        ident_ = 0;
        partial_.clear();
        return lines;
      }
      const uint64_t sz = static_cast<uint64_t>(sz_raw);
      const uint64_t id = file_identity(path_);
      if (sz < offset_ || (ident_ != 0 && id != 0 && id != ident_)) {
        ++rotations_;
        offset_ = 0;
        partial_.clear();
      }
      ident_ = id;
      if (sz == offset_) {
        return lines;
      }
      const uint64_t want = std::min<uint64_t>(sz - offset_, cap);
      std::ifstream in(path_, std::ios::binary);
      if (!in) {
        return lines;
      }
      in.seekg(static_cast<std::streamoff>(offset_));
      std::string buf(static_cast<size_t>(want), '\0');
      in.read(buf.data(), static_cast<std::streamsize>(want));
      const auto got = static_cast<size_t>(in.gcount());
      buf.resize(got);
      offset_ += got;
      partial_ += buf;
      size_t start = 0;
      for (;;) {
        const size_t nl = partial_.find('\n', start);
        if (nl == std::string::npos) {
          break;
        }
        size_t end = nl;
        if (end > start && partial_[end - 1] == '\r') {
          --end;
        }
        lines.emplace_back(partial_.substr(start, end - start));
        start = nl + 1;
      }
      partial_.erase(0, start);
      if (partial_.size() > 64 * 1024) {
        partial_.clear();  // 沒有換行的超長內容不是我們要的行
      }
      return lines;
    }

    uint64_t rotations() const {
      return rotations_;
    }

  private:
    std::filesystem::path path_;
    uint64_t offset_ = 0;
    uint64_t ident_ = 0;
    uint64_t rotations_ = 0;
    std::string partial_;
    bool opened_ = false;
  };
}  // namespace vr::host_action
