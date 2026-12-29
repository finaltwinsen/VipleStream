/**
 * @file src/logdrop_exitkind.h
 * @brief §LOGFIX-1215 LD-005：上一輪留下執行中標記時，判定那是哪一種結束。純函式、只用標準函式庫，
 *        server（src/logdrop.cpp）與 Windows 服務包裝程式（tools/sunshinesvc.cpp）共用，單元測試直接用。
 *
 * 背景：標記在 main() 很前面就寫下（phase=startup），SIGINT／SIGTERM 的處理常式要晚一段才註冊；這之間收到
 * 停止要求，行程走預設處理直接結束，標記沒人清。服務包裝程式在送不出 Ctrl-C 時也會立刻 TerminateProcess
 * （換主控台工作階段重啟 server 走同一段）。這些都不是當機，以前卻全部用 trigger=crash 上傳。
 *
 * 判定用到的資訊：
 *   - 標記檔的 phase／how（how 多了一項 `in-startup`：啟動還沒完成就進入 stopping）；
 *   - 包裝程式在每個子行程結束時寫的一筆記錄（svc_record_t：pid、原因、怎麼結束、結束碼），用 pid 對標記；
 *   - 上一輪 log 的啟動到最後一行經過幾秒。
 * 啟動階段分不出來的，一律用另一個標示（startup-interrupted）上傳，不丟掉：探測編碼器時真的當掉也在這一類裡。
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace logdrop_exitkind {

  /// 上傳用的 trigger／`# exit:` 開頭字（收件端 scripts/logdrop/logdrop.py 靠這個字分類，改字要一起改）
  inline constexpr std::string_view kTriggerCrash = "crash";
  inline constexpr std::string_view kTriggerStartupInterrupted = "startup-interrupted";
  inline constexpr std::string_view kExitUnclean = "unclean-exit";

  /// 標記 how 裡的一項：進入 stopping 的時候啟動還沒完成
  inline constexpr std::string_view kHowInStartup = "in-startup";

  /// 包裝程式寫的記錄檔名（放在 <安裝目錄>\config，也就是 platf::appdata()）
  inline constexpr std::string_view kSvcRecordFile = "logdrop_svc_exit";

  /// 啟動超過這麼久還沒完成就被要求停止：當成啟動卡住，仍然上傳
  inline constexpr std::int64_t kSlowStartupSec = 120;

  /// Windows：預設的 Ctrl-C 處理結束行程時的結束碼（STATUS_CONTROL_C_EXIT）
  inline constexpr std::uint32_t kCtrlCExit = 0xC000013Au;
  /// DBG_TERMINATE_PROCESS：登出或關機時 Windows 結束那個工作階段的行程用的結束碼
  inline constexpr std::uint32_t kSessionEndExit = 0x40010004u;

  /// 包裝程式的記錄。reason：stop（停服務）、shutdown（系統關機前）、session-change（主控台工作階段換了，重啟 server）、
  /// self-exit（子行程自己結束）。how：ctrl-c（送了 Ctrl-C，20 秒內結束）、helper-failed（Ctrl-C 送不出去，立刻強制終止）、
  /// timeout（送了 Ctrl-C，20 秒沒結束，強制終止）、-（self-exit）。
  struct svc_record_t {
    std::int64_t pid = 0;
    std::string reason;
    std::string how;
    bool has_code = false;
    std::uint32_t code = 0;
    std::int64_t wait_ms = -1;  ///< 從要求停止到行程結束（或被強制終止）

    bool valid() const {
      return pid > 0 && !reason.empty();
    }
  };

  inline bool token_ok(std::string_view v) {
    if (v.empty() || v.size() > 24) {
      return false;
    }
    for (const char c : v) {
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
        return false;
      }
    }
    return true;
  }

  inline std::string hex32(std::uint32_t v) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "0x00000000";
    for (int i = 9; i >= 2; --i) {
      out[static_cast<std::size_t>(i)] = digits[v & 0xf];
      v >>= 4;
    }
    return out;
  }

  inline std::string format_svc_record(const svc_record_t &r) {
    std::string out;
    out += "pid=" + std::to_string(r.pid) + '\n';
    out += "reason=" + r.reason + '\n';
    out += "how=" + (r.how.empty() ? std::string {"-"} : r.how) + '\n';
    if (r.has_code) {
      out += "code=" + hex32(r.code) + '\n';
    }
    if (r.wait_ms >= 0) {
      out += "wait_ms=" + std::to_string(r.wait_ms) + '\n';
    }
    return out;
  }

  inline bool parse_uint(std::string_view v, int base, std::uint64_t max, std::uint64_t &out) {
    if (v.empty() || v.size() > 18) {
      return false;
    }
    std::uint64_t acc = 0;
    for (const char c : v) {
      int d = -1;
      if (c >= '0' && c <= '9') {
        d = c - '0';
      } else if (base == 16 && c >= 'a' && c <= 'f') {
        d = c - 'a' + 10;
      } else if (base == 16 && c >= 'A' && c <= 'F') {
        d = c - 'A' + 10;
      }
      if (d < 0) {
        return false;
      }
      acc = acc * static_cast<std::uint64_t>(base) + static_cast<std::uint64_t>(d);
      if (acc > max) {
        return false;
      }
    }
    out = acc;
    return true;
  }

  /// 格式不對的欄位略過；pid 或 reason 讀不到時 valid() 為 false
  inline svc_record_t parse_svc_record(std::string_view text) {
    svc_record_t r;
    std::size_t pos = 0;
    while (pos < text.size()) {
      const auto nl = text.find('\n', pos);
      auto line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      const auto eq = line.find('=');
      if (eq != std::string_view::npos) {
        const auto key = line.substr(0, eq);
        const auto value = line.substr(eq + 1);
        std::uint64_t n = 0;
        if (key == "pid") {
          if (parse_uint(value, 10, 0xffffffffull, n)) {
            r.pid = static_cast<std::int64_t>(n);
          }
        } else if (key == "reason") {
          if (token_ok(value)) {
            r.reason = std::string {value};
          }
        } else if (key == "how") {
          if (token_ok(value)) {
            r.how = std::string {value};
          }
        } else if (key == "code") {
          if (value.size() > 2 && value.substr(0, 2) == "0x" && parse_uint(value.substr(2), 16, 0xffffffffull, n)) {
            r.code = static_cast<std::uint32_t>(n);
            r.has_code = true;
          }
        } else if (key == "wait_ms") {
          if (parse_uint(value, 10, 86400000ull, n)) {
            r.wait_ms = static_cast<std::int64_t>(n);
          }
        }
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    if (r.how == "-") {
      r.how.clear();
    }
    return r;
  }

  /// 給 log 與 `# exit:` 用的一段字，例："session-change/helper-failed code=0x0000042b"
  inline std::string svc_text(const svc_record_t &r) {
    std::string out = r.reason;
    if (!r.how.empty()) {
      out += '/' + r.how;
    }
    if (r.has_code) {
      out += " code=" + hex32(r.code);
    }
    return out;
  }

  /// 逗號分隔的 how 裡有沒有這一項
  inline bool how_has(std::string_view how, std::string_view item) {
    std::size_t pos = 0;
    while (pos <= how.size()) {
      const auto comma = how.find(',', pos);
      if (how.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos) == item) {
        return true;
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1;
    }
    return false;
  }

  /// 有人（服務、系統、使用者）要求停止才會記下的途徑
  inline bool how_requested(std::string_view how) {
    return how_has(how, "sigint") || how_has(how, "sigterm") || how_has(how, "endsession") || how_has(how, "console-close");
  }

  /// 驗證行首為 `[YYYY-MM-DD HH:MM:SS.mmm]` 且緊接指定等級前綴（如 `: Info: `），回傳後段訊息
  inline std::string_view log_line_message(std::string_view line, std::string_view level_sep) {
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.size() < 25 + level_sep.size() || line[0] != '[' || line[24] != ']') {
      return {};
    }
    const auto s = line.substr(1, 23);
    for (std::size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      if (i == 4 || i == 7) {
        if (c != '-') {
          return {};
        }
      } else if (i == 10) {
        if (c != ' ') {
          return {};
        }
      } else if (i == 13 || i == 16) {
        if (c != ':') {
          return {};
        }
      } else if (i == 19) {
        if (c != '.') {
          return {};
        }
      } else if (c < '0' || c > '9') {
        return {};
      }
    }
    if (line.substr(25, level_sep.size()) != level_sep) {
      return {};
    }
    return line.substr(25 + level_sep.size());
  }

  /// 上一輪 log 是否已有「收到停止要求」的 Info 行（標記來不及改成 stopping 時的旁證）
  inline bool log_has_stop_request(std::string_view run) {
    std::size_t pos = 0;
    while (pos < run.size()) {
      const auto nl = run.find('\n', pos);
      const auto line = run.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      const auto msg = log_line_message(line, ": Info: ");
      if (!msg.empty()) {
        if (msg.starts_with("[VIPLE-STARTUP-STOP] stop requested during ") ||
            msg.starts_with("[VIPLE-LOGDROP] stop requested during startup (signal ") ||
            msg == "Terminate handler called" ||
            msg == "Interrupt handler called" ||
            msg == "Console closed handler called") {
          return true;
        }
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  /// 上一輪 log 是否出現 10 秒強制結束的 Fatal 行
  inline bool log_has_forced_shutdown(std::string_view run) {
    std::size_t pos = 0;
    while (pos < run.size()) {
      const auto nl = run.find('\n', pos);
      const auto line = run.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      const auto msg = log_line_message(line, ": Fatal: ");
      if (!msg.empty() && (msg.starts_with("[VIPLE-SHUTDOWN] forced:") || msg.starts_with("10 seconds passed, yet"))) {
        return true;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  /// 上一輪 log 是否出現 HTTP 介面初始化失敗的 Fatal 行
  inline bool log_has_http_init_failed(std::string_view run) {
    std::size_t pos = 0;
    while (pos < run.size()) {
      const auto nl = run.find('\n', pos);
      const auto line = run.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      const auto msg = log_line_message(line, ": Fatal: ");
      if (msg == "HTTP interface failed to initialize") {
        return true;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  enum class kind_e {
    crash,  ///< 照舊：trigger=crash、`# exit: unclean-exit`
    stop_requested,  ///< 啟動途中被要求停止，不是當機：不上傳，只記 log
    startup_interrupted,  ///< 啟動階段中斷、原因分不出來（或啟動卡住）：用 startup-interrupted 上傳
  };

  inline const char *kind_name(kind_e k) {
    switch (k) {
      case kind_e::stop_requested:
        return "stop-requested";
      case kind_e::startup_interrupted:
        return "startup-interrupted";
      default:
        return "crash";
    }
  }

  struct verdict_t {
    kind_e kind = kind_e::crash;
    std::string cause;  ///< 判定依據（短字，進 log 與 `# exit:`）
  };

  struct input_t {
    std::string_view phase;  ///< 標記的 phase（startup／running／stopping；舊版空檔是空字串）
    std::string_view how;  ///< 標記的 how
    std::int64_t marker_pid = 0;
    const svc_record_t *svc = nullptr;  ///< 包裝程式的記錄（沒有就 nullptr）
    std::int64_t ran_s = -1;  ///< 上一輪從啟動到最後一行 log 經過幾秒；算不出來給 -1
    bool stop_in_log = false;  ///< 上一輪 log 是否已有停止要求的 Info 行（Linux／主控台旁證）
    bool forced_in_log = false;  ///< 上一輪 log 是否出現 10 秒強制結束的 Fatal 行
    bool http_init_failed_in_log = false;  ///< 上一輪 log 是否出現 HTTP 介面初始化失敗的 Fatal 行
  };

  /// 包裝程式的記錄是不是在講留下標記的那個行程
  inline bool svc_matches(const input_t &in) {
    return in.svc != nullptr && in.svc->valid() && in.marker_pid > 0 && in.svc->pid == in.marker_pid;
  }

  /**
   * 判定。執行中（running）與啟動完成後才進入 stopping 的，行為不變（crash）。
   * 只有「啟動還沒完成」的兩種樣態會改判：phase=startup，或 phase=stopping 且 how 帶 in-startup。
   */
  inline verdict_t classify(const input_t &in) {
    const bool slow = in.ran_s >= kSlowStartupSec;
    const svc_record_t *svc = svc_matches(in) ? in.svc : nullptr;

    // 使用者登出或關機時，Windows 會直接結束那個工作階段裡的行程，來不及收尾。不是當機，不必上傳
    if (svc != nullptr && svc->reason == "self-exit" && svc->has_code && svc->code == kSessionEndExit) {
      return {kind_e::stop_requested, "session-end"};
    }

    if (in.phase == "stopping") {
      if (in.http_init_failed_in_log || !how_has(in.how, kHowInStartup) || how_has(in.how, "http-init-failed") || !how_requested(in.how)) {
        return {kind_e::crash, "phase-stopping"};
      }
      // 處理常式跑過了＝確定有人要求停止。10 秒強制結束（forced）也出現，代表初始化卡著出不來：留著上傳，另外標示。
      if (how_has(in.how, "forced") || in.forced_in_log) {
        return {kind_e::startup_interrupted, "stop-forced"};
      }
      if (slow) {
        return {kind_e::startup_interrupted, "slow-startup"};
      }
      // 被要求停止之後、收尾途中才出錯結束（包裝程式記到 NTSTATUS 錯誤碼）：不能當成正常停止丟掉
      if (svc != nullptr && svc->has_code && svc->code >= 0xC0000000u && svc->code != kCtrlCExit) {
        return {kind_e::startup_interrupted, "stop-fault"};
      }
      return {kind_e::stop_requested, "stop-in-startup"};
    }

    if (in.phase != "startup") {
      return {kind_e::crash, in.phase.empty() ? "phase-unknown" : "phase-running"};
    }

    if (in.http_init_failed_in_log) {
      // 真的初始化失敗不被停止訊號蓋掉
      return {kind_e::crash, "http-init-failed"};
    }

    if (svc == nullptr) {
      // Linux、主控台模式、舊的包裝程式、包裝程式與 server 一起被砍：
      // 若 log 已留下停止要求行（例如標記檔沒來得及改成 stopping），則視為正常被要求停止；
      // 否則（當掉、SIGKILL、斷電）維持 startup-interrupted。
      if (in.stop_in_log) {
        if (in.forced_in_log) {
          return {kind_e::startup_interrupted, "stop-forced"};
        }
        if (slow) {
          return {kind_e::startup_interrupted, "slow-startup"};
        }
        return {kind_e::stop_requested, "stop-in-log"};
      }
      return {kind_e::startup_interrupted, "no-record"};
    }
    if (svc->reason == "self-exit") {
      // 沒人要它停、它自己結束。結束碼是 NTSTATUS 錯誤（0xC…，例如存取違規）＝真當機，照舊。
      // STATUS_CONTROL_C_EXIT 是預設的 Ctrl-C 處理（別的途徑送來的 Ctrl-C），其餘結束碼多半是被別的程式終止。
      if (svc->has_code && svc->code >= 0xC0000000u && svc->code != kCtrlCExit) {
        return in.stop_in_log ? verdict_t {kind_e::startup_interrupted, "stop-fault"} :
                                verdict_t {kind_e::crash, "self-exit-fault"};
      }
      if (in.stop_in_log) {
        if (in.forced_in_log) {
          return {kind_e::startup_interrupted, "stop-forced"};
        }
        if (slow) {
          return {kind_e::startup_interrupted, "slow-startup"};
        }
        return {kind_e::stop_requested, "stop-in-log"};
      }
      return {kind_e::startup_interrupted, svc->has_code && svc->code == kCtrlCExit ? "ctrl-c-exit" : "self-exit"};
    }
    // 包裝程式要它停（停服務、關機、換工作階段）
    if (svc->has_code && svc->code >= 0xC0000000u && svc->code != kCtrlCExit) {
      // 收到 Ctrl-C 之後不是正常結束、也不是預設的 Ctrl-C 處理，而是出錯結束：不要丟掉
      return {kind_e::startup_interrupted, "stop-fault"};
    }
    if (svc->how == "timeout") {
      // Ctrl-C 送出去了，20 秒沒結束、標記也沒變成 stopping：啟動階段卡住沒反應
      return {kind_e::startup_interrupted, "stop-timeout"};
    }
    if (in.forced_in_log) {
      return {kind_e::startup_interrupted, "stop-forced"};
    }
    if (slow) {
      return {kind_e::startup_interrupted, "slow-startup"};
    }
    return {kind_e::stop_requested, svc->how == "helper-failed" ? "svc-killed" : "svc-stop"};
  }

  /// 要不要上傳、用哪個 trigger（stop_requested 回空字串＝不上傳）
  inline std::string_view trigger_of(kind_e k) {
    switch (k) {
      case kind_e::crash:
        return kTriggerCrash;
      case kind_e::startup_interrupted:
        return kTriggerStartupInterrupted;
      default:
        return {};
    }
  }

  /// 這個 trigger 送的是「上一輪」的 log（選檔、`# exit:` 行、內容去重、當機連發保險都跟著它）
  inline bool sends_previous(std::string_view trigger) {
    return trigger == kTriggerCrash || trigger == kTriggerStartupInterrupted;
  }

  /// `# exit:` 行的開頭字
  inline std::string_view exit_word(std::string_view trigger) {
    return trigger == kTriggerStartupInterrupted ? kTriggerStartupInterrupted : kExitUnclean;
  }

  /**
   * 上一輪 log 走到啟動的哪一步（取位置最後面的那個已知步驟）。只用來在報告上標示，不參與判定。
   * 回傳例：early、config-acl、vr-pkg、display、nvprefs、shaders、encoder-probe、encoder-nvenc、encoders-done、http
   */
  inline std::string startup_stage(std::string_view run) {
    struct step_t {
      std::string_view needle;
      std::string_view name;
    };
    static constexpr step_t steps[] = {
      {"[VIPLE-SEC] config-acl", "config-acl"},
      {"[VIPLE-VR-PKG]", "vr-pkg"},
      {"Currently available display devices", "display"},
      {"nvprefs:", "nvprefs"},
      {"Compiling shaders", "shaders"},
      {"Compiled shaders", "shaders-done"},
      {"Testing for available encoders", "encoder-probe"},
      {"Trying encoder [", "encoder-"},
      {"Found H.264 encoder", "encoders-done"},
      {"Configuration UI available at", "http"},
    };
    std::size_t best = std::string_view::npos;
    const step_t *hit = nullptr;
    for (const auto &s : steps) {
      const auto at = run.rfind(s.needle);
      if (at != std::string_view::npos && (best == std::string_view::npos || at > best)) {
        best = at;
        hit = &s;
      }
    }
    if (hit == nullptr) {
      return "early";
    }
    std::string out {hit->name};
    if (hit->name == "encoder-") {
      // 編碼器名字只留小寫英數與 _，最多 16 個字
      std::size_t p = best + hit->needle.size();
      std::size_t n = 0;
      while (p < run.size() && n < 16) {
        const char c = run[p];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
          break;
        }
        out.push_back(c);
        ++p;
        ++n;
      }
      if (n == 0) {
        out += "unknown";
      }
    }
    return out;
  }

}  // namespace logdrop_exitkind
