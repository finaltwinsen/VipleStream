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
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <winsock2.h>  // 要在 Windows.h 之前：這個標頭也會被用到 asio 的檔案引入
  #include <Windows.h>
#else
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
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
   * @brief §VR-STEAM-BUSY：這個 `changed task to <Task>` 是 Steam 自己在做、而且可能很久的步驟。
   *        `UpdatingAppTicket` 是瞬間完成的，不該算成更新中。
   */
  inline bool is_long_auto_task(std::string_view task) {
    if (task == "UpdatingAppTicket") {
      return false;
    }
    constexpr std::string_view k_long_prefix[] = {
      "Downloading",
      "Preallocating",
      "Verifying",
      "Updating",
      "Processing",
      "RunningInstallScript",
    };
    for (const auto pre : k_long_prefix) {
      if (task.substr(0, pre.size()) == pre) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief §VR-STEAM-BUSY：NOTICE 10 的 kind（1＝正在更新，2＝其他啟動前準備）。
   */
  inline uint8_t steam_busy_kind(std::string_view task) {
    constexpr std::string_view k_update_prefix[] = {
      "Downloading",
      "Preallocating",
      "Verifying",
      "Updating",
    };
    for (const auto pre : k_update_prefix) {
      if (task.substr(0, pre.size()) == pre) {
        return 1;
      }
    }
    return 2;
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
      if (step_ && a->action != step_->action) {
        step_.reset();
      }
      switch (a->kind) {
        case line_kind_e::changed:
          if (is_long_auto_task(a->task)) {
            // 同一個步驟重複寫一次不重新計時、不重複回報
            if (!step_ || step_->action != a->action || step_->task != a->task) {
              step_ = step_t {a->action, a->task, now_ms, false};
            }
          } else {
            step_.reset();
          }
          break;
        case line_kind_e::waiting:
          step_.reset();
          if (pending_ && pending_->reported) {
            // 同一個 ActionID 接著等下一個對話框（中間沒有 continues 的話不會發生；保險起見先結束舊的）
            ev = end_pending();
          }
          pending_ = pending_t {a->action, a->task, now_ms, false, false, a->detail};
          break;
        case line_kind_e::continues:
          step_.reset();
          if (pending_ && pending_->action == a->action) {
            ev = end_pending();
          }
          break;
        case line_kind_e::failed:
          step_.reset();
          pending_.reset();
          ev = {event_t::kind_e::launch_failed, a->task, a->action};
          break;
        default:
          step_.reset();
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
      if (step_ && !step_->reported && now_ms - step_->since_ms >= grace_ms_) {
        step_->reported = true;
        return {event_t::kind_e::steam_busy, step_->task, step_->action};
      }
      return {};
    }

    /// §VR-HOLD-OLD-PROMPT：這次啟動被先前沒人回答的對話框擋住（blocker_t）。當成已回報的等待：使用者回答後照樣回
    /// user_responded；Steam 改用新的 ActionID 開這款遊戲也算
    event_t adopt(const std::string &task, uint32_t action, int64_t now_ms) {
      step_.reset();
      pending_ = pending_t {action, task, now_ms, true, false, {}};
      return {event_t::kind_e::needs_user, task, action};
    }

    /// 目前有沒有一個已回報、還沒結束的等待
    bool waiting_reported() const {
      return pending_ && pending_->reported;
    }

    /// §VR-HOLD-AUTOTASK：Steam 正在做一個自己會跑完的步驟（已經超過 grace、還沒結束）
    bool steam_busy() const {
      return (pending_ && pending_->busy) || (step_ && step_->reported);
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

    struct step_t {
      uint32_t action = 0;
      std::string task;
      int64_t since_ms = 0;
      bool reported = false;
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
    std::optional<step_t> step_;
  };

  // ── §VR-LAUNCH-LEFTOVER（場次結束時 Steam 還在準備）─────────────────────────

  /// 殘留啟動監看上限（著色器處理可能很久，最多看 20 分鐘）
  constexpr int64_t k_leftover_max_ms = 20LL * 60 * 1000;
  /// 停掉遊戲或看到 Completed/Failed 後再觀察 10 秒（Steam 會分段啟動行程）
  constexpr int64_t k_leftover_settle_ms = 10LL * 1000;

  /**
   * @brief Steam 每次啟動都會寫一行 `[時間] Client version: <n>`（Windows、Linux 都有），ActionID 從那裡重新從 1 編號。
   *        殘留啟動是靠 ActionID 認的：Steam 重開之後同一個號碼可能是使用者自己開的，不可以再拿來比。
   */
  inline bool is_steam_start_line(std::string_view line) {
    constexpr std::string_view k_mark = "Client version: ";
    const size_t at = line.find(k_mark);
    return at != std::string_view::npos && (at == 0 || (line.front() == '[' && line.substr(0, at).find("] ") + 2 == at));
  }

  /// §VR-HOLD-OLD-PROMPT：Steam 收到啟動網址之後這麼久沒有任何動作，才算被舊的對話框擋住（正常不到 1 秒就有第一行）
  constexpr int64_t k_blocked_ms = 6000;
  /// 開場往回讀多少 console_log 找還沒回答的對話框
  constexpr std::streamoff k_blocker_seed_bytes = 1024 * 1024;

  /**
   * @brief §VR-HOLD-OLD-PROMPT（2026-12-27）：同一款遊戲先前某一次啟動還在等使用者回答時，Steam 對它之後的啟動
   *        只寫 `ExecuteSteamURL`，不寫任何 GameAction，也不開遊戲。只從送出啟動之後讀起就看不到原因：SteamVR 路徑停在
   *        等待畫面、一卡一眼路徑等滿 90 秒（實例：KickingOtherSession，同一個帳號正在別台裝置上玩）。
   *        別款遊戲不受影響（2026-12-21：一款停在 KickingOtherSession，兩分鐘後開另一款 Steam 照常處理），所以只看這一款。
   *
   * 使用者在對話框按取消時 Steam 什麼都不寫，光看 log 分不出「還開著」與「取消了」；所以要三件事同時成立才算擋住：
   * 有沒回答的對話框、Steam 收到了這一次的網址、之後 k_blocked_ms 內沒有任何 GameAction。
   */
  class blocker_t {
  public:
    struct prompt_t {
      uint32_t action = 0;
      std::string task;
    };

    explicit blocker_t(uint32_t appid = 0):
        appid_(appid) {
    }

    /// 啟動之前已經寫在 log 裡的行
    void feed_old(std::string_view line) {
      track(line);
    }

    /// 送出啟動之後新寫入的行
    void feed(std::string_view line, int64_t now_ms) {
      if (track(line)) {
        url_ms_.reset();  // Steam 有在處理這款遊戲的啟動：沒有被擋住
      } else if (is_launch_url(line, appid_)) {
        url_ms_ = now_ms;
      }
    }

    /// 被擋住了就回那個對話框；一次啟動只回一次
    std::optional<prompt_t> tick(int64_t now_ms) {
      if (told_ || !prompt_ || !url_ms_ || now_ms - *url_ms_ < k_blocked_ms) {
        return std::nullopt;
      }
      told_ = true;
      return prompt_;
    }

    const std::optional<prompt_t> &prompt() const {
      return prompt_;
    }

    void seed(const std::filesystem::path &path) {
      std::ifstream f(path, std::ios::binary);
      if (!f) {
        return;
      }
      f.seekg(0, std::ios::end);
      const std::streamoff size = f.tellg();
      f.seekg(size > k_blocker_seed_bytes ? size - k_blocker_seed_bytes : 0);
      for (std::string line; std::getline(f, line);) {
        feed_old(line);
      }
    }

    /// `ExecuteSteamURL: "steam://launch/<appid>/VR"` 或 `steam://rungameid/<appid>`
    static bool is_launch_url(std::string_view line, uint32_t appid) {
      size_t pos = line.find("ExecuteSteamURL");
      if (pos == std::string_view::npos) {
        return false;
      }
      for (const std::string_view key : {std::string_view("steam://launch/"), std::string_view("steam://rungameid/")}) {
        if (const size_t at = line.find(key, pos); at != std::string_view::npos) {
          size_t p = at + key.size();
          uint32_t id = 0;
          return detail::read_u32(line, p, id) && id == appid;
        }
      }
      return false;
    }

  private:
    /// 回 true＝這一行是這款遊戲啟動的 GameAction
    bool track(std::string_view line) {
      const auto a = parse_line(line);
      if (!a) {
        if (is_steam_start_line(line)) {
          prompt_.reset();  // Steam 重開過，對話框跟著沒了
        }
        return false;
      }
      if (a->appid != appid_) {
        return false;
      }
      if (a->kind == line_kind_e::waiting && !(is_auto_task(a->task) && a->detail.empty())) {
        prompt_ = prompt_t {a->action, a->detail.empty() || !is_auto_task(a->task) ? a->task : a->task + "_" + a->detail};
      } else {
        // 同一次啟動往下走了，或 Steam 又受理了一次這款遊戲的啟動（舊的那個已經不擋路）
        prompt_.reset();
      }
      return true;
    }

    uint32_t appid_ = 0;
    std::optional<prompt_t> prompt_;
    std::optional<int64_t> url_ms_;
    bool told_ = false;
  };

  enum class launch_state_e : uint8_t {
    none,  ///< 還沒看過這款遊戲的任何 LaunchApp 行
    pending,  ///< Steam 自己在往下走（非 Completed/Failed 的 changed、無細節自動步驟的 waiting、continues）
    asking,  ///< waiting 的步驟不是自動的、或帶了細節（對話框）
    done,  ///< changed task to Completed 或 Failed
  };

  /**
   * @brief 只餵同一款遊戲的 game_action_t，記住最後一次看到的 ActionID、Task 與狀態。
   *        ActionID 變了就改記新的（場次中可能重送啟動，或使用者從 Steam 重開）。
   */
  class launch_track_t {
  public:
    explicit launch_track_t(uint32_t appid = 0):
        appid_(appid) {
    }

    void reset(uint32_t appid) {
      appid_ = appid;
      action_ = 0;
      state_ = launch_state_e::none;
      task_.clear();
      asking_since_ms_ = 0;
      done_since_ms_ = 0;
      launching_ = false;
      process_created_ = false;
      steam_restarted_ = false;
      actions_seen_ = 0;
    }

    /// 讀到 is_steam_start_line()：原本那一次啟動跟著舊的 Steam 一起沒了。
    /// 還沒看過這款遊戲的任何一行時不算：Steam 沒在跑、被這一次啟動順便帶起來時，它的開機行排在我們那一次的第一行之前
    ///（監看從送出啟動之前就開始讀），之後的 ActionID 正是我們的。這種場次 Steam 剛起來，最容易卡在更新。
    void note_steam_restart() {
      if (state_ == launch_state_e::none) {
        return;
      }
      steam_restarted_ = true;
    }

    void feed(const game_action_t &a, int64_t now_ms) {
      if ((appid_ != 0 && a.appid != appid_) || a.kind == line_kind_e::other) {
        return;
      }
      if (state_ == launch_state_e::none || a.action != action_) {
        action_ = a.action;
        if (actions_seen_ < 1000) {
          ++actions_seen_;
        }
        asking_since_ms_ = 0;
        done_since_ms_ = 0;
        launching_ = false;
        process_created_ = false;
      }
      if (a.kind == line_kind_e::changed || a.kind == line_kind_e::waiting) {
        // 順序：…（更新、著色器、安裝腳本，可能很久）→ ShowInterstitials → SynchronizingControllerConfig →
        // SiteLicenseSeatCheckout → DelayLaunch → CreatingProcess → WaitingGameWindow → Completed（這一段一兩秒內走完）
        constexpr std::string_view k_created[] = {"CreatingProcess", "WaitingGameWindow", "Completed"};
        constexpr std::string_view k_last_steps[] = {"ShowInterstitials", "SynchronizingControllerConfig", "SiteLicenseSeatCheckout", "DelayLaunch"};
        for (const auto t : k_created) {
          process_created_ = process_created_ || a.task == t;
        }
        for (const auto t : k_last_steps) {
          launching_ = launching_ || a.task == t;
        }
        launching_ = launching_ || process_created_;
      }
      switch (a.kind) {
        case line_kind_e::changed:
          task_ = a.task;
          if (a.task == "Completed" || a.task == "Failed") {
            if (state_ != launch_state_e::done) {
              done_since_ms_ = now_ms;
            }
            state_ = launch_state_e::done;
          } else {
            state_ = launch_state_e::pending;
          }
          break;
        case line_kind_e::waiting:
          task_ = a.task;
          if (is_auto_task(a.task) && a.detail.empty()) {
            state_ = launch_state_e::pending;
          } else {
            state_ = launch_state_e::asking;
            asking_since_ms_ = now_ms;
          }
          break;
        case line_kind_e::continues:
          if (!a.task.empty()) {
            task_ = a.task;
          }
          state_ = launch_state_e::pending;
          break;
        case line_kind_e::failed:
          task_ = a.task;
          if (state_ != launch_state_e::done) {
            done_since_ms_ = now_ms;
          }
          state_ = launch_state_e::done;
          break;
        default:
          break;
      }
    }

    uint32_t appid() const {
      return appid_;
    }

    uint32_t action() const {
      return action_;
    }

    launch_state_e state() const {
      return state_;
    }

    const std::string &task() const {
      return task_;
    }

    int64_t asking_since_ms() const {
      return asking_since_ms_;
    }

    int64_t done_since_ms() const {
      return done_since_ms_;
    }

    /// Steam 已經走到開行程那一步。還沒到之前，遊戲資料夾裡的行程不是這次啟動開的（Windows 的安裝腳本就是從
    /// 遊戲資料夾執行 DirectX／VC++ 的安裝程式，使用者也可能自己開了裡面的工具）
    bool process_created() const {
      return process_created_;
    }

    /// 走到開行程前的最後幾步了（Steam 可能在這時把 SteamVR 帶起來）
    bool launching() const {
      return launching_;
    }

    bool steam_restarted() const {
      return steam_restarted_;
    }

    /// 這款遊戲看過幾次不同的啟動（ActionID 每換一次算一次）
    int actions_seen() const {
      return actions_seen_;
    }

  private:
    uint32_t appid_ = 0;
    uint32_t action_ = 0;
    int actions_seen_ = 0;
    launch_state_e state_ = launch_state_e::none;
    std::string task_;
    int64_t asking_since_ms_ = 0;
    int64_t done_since_ms_ = 0;
    bool launching_ = false;
    bool process_created_ = false;
    bool steam_restarted_ = false;
  };

  /**
   * @brief §VR-LAUNCH-LEFTOVER：場次結束時，還在準備的那一次啟動要不要交給殘留監看。
   * @param launches_sent 這一場自己送出的啟動次數（Linux 會補送 rungameid、接受授權後再送一次）
   *
   * 殘留監看認的是「場次結束時最後看到的 ActionID」，之後遊戲一起來就關掉，所以要確定那一次是我們的：
   * 看到的啟動比送出的多，就是場次中有別人（主機前的人取消後自己按開始、另一台裝置）也開了這一款，
   * 最後記到的不一定是我們那一次——不看，寧可讓遊戲留在桌面，也不關掉別人開的。Steam 重開過也不看。
   */
  inline bool leftover_should_watch(const launch_track_t &track, int launches_sent) {
    return track.state() == launch_state_e::pending && !track.steam_restarted() && launches_sent > 0 && track.actions_seen() <= launches_sent;
  }

  enum class leftover_action_e : uint8_t {
    wait,
    stop_game,
    give_up,
  };

  struct leftover_tick_t {
    leftover_action_e action = leftover_action_e::wait;
    const char *reason = "";
  };

  /**
   * @brief §VR-LAUNCH-LEFTOVER 的純邏輯：場次在 Steam 還沒準備好時就結束，追蹤那一次啟動的 ActionID；
   *        若遊戲自己冒出來就停掉，若使用者重新開了、跳對話框、收完或逾時就放棄。時間由呼叫端提供（毫秒）。
   */
  class leftover_t {
  public:
    leftover_t(uint32_t appid, uint32_t action_id, int64_t start_ms):
        appid_(appid),
        action_id_(action_id),
        start_ms_(start_ms) {
    }

    uint32_t appid() const {
      return appid_;
    }

    uint32_t action_id() const {
      return action_id_;
    }

    int64_t start_ms() const {
      return start_ms_;
    }

    /// 實機停完行程後更新時刻，確保之後真的再觀察滿 k_leftover_settle_ms
    void note_stopped(int64_t now_ms) {
      last_stop_ms_ = now_ms;
    }

    leftover_tick_t tick(const launch_track_t &track, bool game_running, int64_t now_ms) {
      // 0. Steam 重開過：那一次啟動已經不在了，之後的 ActionID 重新編號、不能再比
      if (track.steam_restarted()) {
        return {leftover_action_e::give_up, "steam restarted"};
      }
      // 1. 出現別的 ActionID：使用者自己（或另一場）重新開的，就算有行程也不停
      if (track.state() != launch_state_e::none && track.action() != action_id_) {
        return {leftover_action_e::give_up, "started again"};
      }
      // 2. 跳出需要使用者回答的對話框超過寬限：他回答了就是他自己要開
      if (track.state() == launch_state_e::asking && now_ms - track.asking_since_ms() >= grace_for_task(track.task())) {
        return {leftover_action_e::give_up, "dialog"};
      }
      // §REVIEW-1220 T22：不修（第 11 條）——使用者在著色器處理畫面按「略過」時 Steam 寫哪一種行，沒有實機樣本。
      // 現在照「同一個 ActionID 繼續往下走到 CreatingProcess」處理；實際若是換一個 ActionID，規則 1 會回 started again、
      // 不關遊戲（錯也錯在保守的一邊）。上機抓到樣本再補進測試。
      // 3. 從開始監看起算滿 20 分鐘。要排在「有行程就停」之前：關不掉或一直重生的行程（開不到 handle、卡在核心裡）
      //    每一輪都還看得到，排在後面就永遠走不到這個上限，監看執行緒也跟著不結束
      if (now_ms - start_ms_ >= k_leftover_max_ms) {
        return {leftover_action_e::give_up, "timeout"};
      }
      // 4. Steam 走到開行程那一步之後有遊戲行程就停掉；停掉後再看 10 秒確認沒有分段行程又冒出來
      if (game_running && track.process_created()) {
        last_stop_ms_ = now_ms;
        return {leftover_action_e::stop_game, "game started"};
      }
      if (last_stop_ms_.has_value()) {
        if (now_ms - *last_stop_ms_ >= k_leftover_settle_ms) {
          return {leftover_action_e::give_up, "stopped"};
        }
      } else if (track.state() == launch_state_e::done) {
        // 5. 還沒停過行程、而且這次啟動已經結束：10 秒內都沒有行程出現就收掉監看
        if (!done_seen_ms_.has_value()) {
          done_seen_ms_ = std::max(start_ms_, track.done_since_ms());
        }
        if (now_ms - *done_seen_ms_ >= k_leftover_settle_ms) {
          return {leftover_action_e::give_up, "finished"};
        }
      } else {
        done_seen_ms_.reset();
      }
      return {leftover_action_e::wait, ""};
    }

  private:
    uint32_t appid_ = 0;
    uint32_t action_id_ = 0;
    int64_t start_ms_ = 0;
    std::optional<int64_t> last_stop_ms_;
    std::optional<int64_t> done_seen_ms_;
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

  /// 「同一個 Steam 帳號正在別台裝置上玩」。SteamVR 開著時 Steam 不開任何桌面視窗（2026-12-21、12-27 的 webhelper log），
  /// 使用者在主機上沒有東西可以按；那邊的遊戲結束後，這款遊戲的啟動一樣一直不處理，直到 Steam 重開
  inline bool is_session_conflict(std::string_view task) {
    return task.starts_with("KickingOtherSession");
  }

  /// Steam 直接拒絕啟動、原因是「同享遊戲庫已鎖定」（家庭同享的這款遊戲正被別的帳號玩）：`LaunchApp failed with AppError_33 with ""`。
  /// 2026-12-28 重現：頭盔在一台主機玩著時，從另一台主機（另一個帳號）開同一款，Steam 0.4 秒內就回這個，桌面上沒有對話框、
  /// 只有 Steam 自己的通知。三次的時間都落在 librarysharing_log.txt 的 `Shared lock for app … changed` 與 `removed` 之間。
  /// 同一個帳號在別台玩是另一回事，見 is_session_conflict()
  inline bool is_library_locked_failure(std::string_view failure) {
    constexpr std::string_view k_code = "AppError_33";
    const auto pos = failure.find(k_code);
    if (pos == std::string_view::npos) {
      return false;
    }
    const auto end = pos + k_code.size();
    return end >= failure.size() || failure[end] < '0' || failure[end] > '9';
  }

  /// /viplevrhold 回給呼叫者的內容
  struct hold_info_t {
    hold_state_e state = hold_state_e::none;
    std::string app_id;  ///< server 端的 app id（/launch 用的那個）
    std::string steam_app_id;
    std::string app_name;
    std::string task;
    int64_t seconds = 0;  ///< HOLD 已經多久
    bool no_dialog = false;  ///< 主機桌面上沒有對話框可以回答（見 is_session_conflict()）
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

    bool no_dialog() const {
      return no_dialog_;
    }

    /// none → waiting；已經在 waiting（同一次啟動又跳下一個對話框）只更新 task
    void enter(std::string owner_uuid, std::string app_id, std::string steam_app_id, std::string app_name, std::string task, int64_t now_ms, bool steamvr = false) {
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
      no_dialog_ = steamvr && is_session_conflict(task_);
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
      i.no_dialog = no_dialog_;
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
    bool no_dialog_ = false;
  };

  /// 編排器 stop()：HOLD 期間頭盔結束 VR 串流（/cancel、斷線後的 terminate）不收掉 HOLD；server 關閉、自我測試照收
  constexpr bool stop_keeps_hold(bool hold_active, bool headset_side_stop) {
    return hold_active && headset_side_stop;
  }

  enum class start_gate_e : uint8_t {
    normal,  ///< 沒有 HOLD：照原本的 start()
    attach,  ///< ready 中、同一個頭盔、同一個 app：直接接上
    busy,  ///< HOLD 中（別的頭盔、別的 app、或還在 waiting）：VR 啟動回 busy
    relaunch,  ///< waiting 中、同一個頭盔、同一個 app，而主機上沒有東西可以回答：收掉那一次、重新啟動
  };

  inline start_gate_e start_gate(const hold_t &h, const std::string &uuid, const std::string &app_id) {
    if (!h.active()) {
      return start_gate_e::normal;
    }
    if (h.can_attach(uuid, app_id)) {
      return start_gate_e::attach;
    }
    // 頭盔上請使用者結束另一台的遊戲之後再開一次；這時回 busy 的話最久要等 HOLD 的 10 分鐘上限
    return h.state() == hold_state_e::waiting && h.owned_by(uuid) && h.for_app(app_id) && h.no_dialog() ? start_gate_e::relaunch :
                                                                                                                          start_gate_e::busy;
  }

  // ── log 讀取 ──────────────────────────────────────────────────────────────────

#ifdef _WIN32
  /// 從已開啟檔案的中繼資料算出檔案身分；拿不到檔案索引時回 0
  inline uint64_t file_identity_from_info(const BY_HANDLE_FILE_INFORMATION &info) {
    const uint64_t index = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | static_cast<uint64_t>(info.nFileIndexLow);
    if (index == 0) {
      return 0;  // 這個檔案系統不提供檔案索引：照舊只靠大小判斷
    }
    // volume serial（32 位）＋ file index（64 位）放不進 64 位：FNV-1a 混合所有位元，只拿來比相等
    uint64_t id = 14695981039346656037ull;
    const auto mix = [&id](uint64_t v) {
      for (int i = 0; i < 8; ++i) {
        id ^= (v >> (i * 8)) & 0xffu;
        id *= 1099511628211ull;
      }
    };
    mix(info.dwVolumeSerialNumber);
    mix(index);
    return id == 0 ? 1 : id;
  }
#else
  inline uint64_t file_identity_from_stat(const struct stat &st) {
    return (static_cast<uint64_t>(st.st_dev) << 40) ^ static_cast<uint64_t>(st.st_ino);
  }
#endif

  /// 檔案的身分（換了一個檔案＝輪替）。POSIX 用 st_dev／st_ino；Windows 用 volume serial＋file index，
  /// 拿不到時回 0（只靠「檔案變小」判斷輪替）
  inline uint64_t file_identity(const std::filesystem::path &p) {
#ifdef _WIN32
    // 不跟著連結走：只拿來比「是不是同一個檔案」
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return 0;
    }
    BY_HANDLE_FILE_INFORMATION info {};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok) {
      return 0;
    }
    return file_identity_from_info(info);
#else
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) {
      return 0;
    }
    return file_identity_from_stat(st);
#endif
  }

  namespace detail {
    /// 這次查不到身分（0）時保留已知值；否則一次暫時失敗會把身分洗掉、之後就偵測不到換檔
    inline uint64_t keep_known_identity(uint64_t known, uint64_t observed) {
      return observed != 0 ? observed : known;
    }
#ifdef _WIN32
    inline bool win_open_error_is_missing(DWORD err) {
      return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_INVALID_NAME;
    }
#endif
  }  // namespace detail

  /**
   * @brief 從 open_at_end() 那一刻的結尾開始，每次 poll() 回新寫入的完整行（沒有換行的尾巴留到下一次）。
   *        檔案變小、或身分變了（Steam 啟動時把舊檔改名、開新檔）→ 從新檔開頭讀。檔案不存在時什麼都不回，
   *        先前看過的檔短暫不見再出現算一次輪替，從頭讀。大小、身分與讀取都在同一個已開啟的 handle 上做。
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

    /// 先開檔尾再讀目前狀態（同一個已開啟檔案）：中間才不會因為剛換檔而漏掉新檔開頭的行
    void open_at_end() {
      offset_ = 0;
      ident_ = 0;
      partial_.clear();
      opened_ = true;
      seen_ = false;
      missing_ = false;
      skip_to_end_ = false;
#ifdef _WIN32
      HANDLE h = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        if (detail::win_open_error_is_missing(GetLastError())) {
          missing_ = true;
        } else {
          // 檔案存在但暫時開不了（分享衝突、權限）：之後能開時要從當時的檔尾開始，不可以重讀舊 log
          seen_ = true;
          skip_to_end_ = true;
        }
        return;
      }
      BY_HANDLE_FILE_INFORMATION info {};
      const BOOL info_ok = GetFileInformationByHandle(h, &info);
      CloseHandle(h);
      if (!info_ok) {
        seen_ = true;
        skip_to_end_ = true;
        return;
      }
      if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        missing_ = true;
        return;
      }
      offset_ = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
      ident_ = file_identity_from_info(info);
      seen_ = true;
#else
      const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
      if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
          missing_ = true;
        } else {
          // 檔案存在但暫時開不了（權限、忙線）：之後能開時要從當時的檔尾開始，不可以重讀舊 log
          seen_ = true;
          skip_to_end_ = true;
        }
        return;
      }
      struct stat st {};
      const int frc = ::fstat(fd, &st);
      ::close(fd);
      if (frc != 0) {
        seen_ = true;
        skip_to_end_ = true;
        return;
      }
      if (!S_ISREG(st.st_mode)) {
        missing_ = true;
        return;
      }
      offset_ = static_cast<uint64_t>(st.st_size);
      ident_ = file_identity_from_stat(st);
      seen_ = true;
#endif
    }

    /// 新寫入的完整行（去掉行尾的 \r）；cap＝這一次最多讀多少位元組（其餘留到下一次）
    std::vector<std::string> poll(size_t cap = 256 * 1024) {
      std::vector<std::string> lines;
      if (!opened_) {
        return lines;
      }
#ifdef _WIN32
      HANDLE h = CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        if (detail::win_open_error_is_missing(GetLastError())) {
          missing_ = true;
          offset_ = 0;
          ident_ = 0;
          partial_.clear();
          skip_to_end_ = false;
        }
        // 存在但暫時開不了：保留目前位置與身分，等下一次
        return lines;
      }
      BY_HANDLE_FILE_INFORMATION info {};
      if (!GetFileInformationByHandle(h, &info)) {
        CloseHandle(h);
        return lines;
      }
      if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(h);
        missing_ = true;
        offset_ = 0;
        ident_ = 0;
        partial_.clear();
        skip_to_end_ = false;
        return lines;
      }
      const uint64_t sz = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
      const uint64_t id = file_identity_from_info(info);
      if (skip_to_end_) {
        offset_ = sz;
        ident_ = detail::keep_known_identity(ident_, id);
        partial_.clear();
        missing_ = false;
        seen_ = true;
        skip_to_end_ = false;
        CloseHandle(h);
        return lines;
      }
      const bool reappeared = missing_ && seen_;
      missing_ = false;
      seen_ = true;
      if (reappeared || sz < offset_ || (ident_ != 0 && id != 0 && id != ident_)) {
        ++rotations_;
        offset_ = 0;
        partial_.clear();
      }
      ident_ = detail::keep_known_identity(ident_, id);
      if (sz <= offset_) {
        CloseHandle(h);
        return lines;
      }
      const uint64_t want = std::min<uint64_t>(sz - offset_, cap);
      LARGE_INTEGER pos {};
      pos.QuadPart = static_cast<LONGLONG>(offset_);
      if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return lines;
      }
      std::string buf(static_cast<size_t>(want), '\0');
      size_t got = 0;
      while (got < buf.size()) {
        DWORD n = 0;
        const DWORD ask = static_cast<DWORD>(std::min<size_t>(buf.size() - got, 1u << 30));
        if (!ReadFile(h, buf.data() + got, ask, &n, nullptr) || n == 0) {
          break;
        }
        got += n;
      }
      CloseHandle(h);
      buf.resize(got);
#else
      const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
      if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
          missing_ = true;
          offset_ = 0;
          ident_ = 0;
          partial_.clear();
          skip_to_end_ = false;
        }
        // 存在但暫時開不了：保留目前位置與身分，等下一次
        return lines;
      }
      struct stat st {};
      if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return lines;
      }
      if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        missing_ = true;
        offset_ = 0;
        ident_ = 0;
        partial_.clear();
        skip_to_end_ = false;
        return lines;
      }
      const uint64_t sz = static_cast<uint64_t>(st.st_size);
      const uint64_t id = file_identity_from_stat(st);
      if (skip_to_end_) {
        offset_ = sz;
        ident_ = detail::keep_known_identity(ident_, id);
        partial_.clear();
        missing_ = false;
        seen_ = true;
        skip_to_end_ = false;
        ::close(fd);
        return lines;
      }
      const bool reappeared = missing_ && seen_;
      missing_ = false;
      seen_ = true;
      if (reappeared || sz < offset_ || (ident_ != 0 && id != 0 && id != ident_)) {
        ++rotations_;
        offset_ = 0;
        partial_.clear();
      }
      ident_ = detail::keep_known_identity(ident_, id);
      if (sz <= offset_) {
        ::close(fd);
        return lines;
      }
      const uint64_t want = std::min<uint64_t>(sz - offset_, cap);
      std::string buf(static_cast<size_t>(want), '\0');
      size_t got = 0;
      while (got < buf.size()) {
        const ssize_t n = ::pread(fd, buf.data() + got, buf.size() - got, static_cast<off_t>(offset_ + got));
        if (n > 0) {
          got += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
      ::close(fd);
      buf.resize(got);
#endif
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
    bool seen_ = false;  ///< 看過檔案存在（用來分辨初次出現與短暫不見後再出現）
    bool missing_ = false;  ///< 上一次 poll／open 時檔案不存在
    bool skip_to_end_ = false;  ///< open_at_end() 時檔案存在但開不了：第一次開成功要從當時的檔尾起算，不重讀舊內容
  };
}  // namespace vr::host_action
