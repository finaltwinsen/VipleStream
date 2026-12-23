/**
 * @file src/logdrop.h
 * @brief §LOGDROP：把遮過的 server log 送到開發者的 Apps Script（協定 v1，見 tools/logdrop/Code.gs）。
 */
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace logdrop {

  // §LOGDROP：網址會進二進位。空著代表這個版本還不能送；呼叫端要回 not_configured，不要對空網址發請求。
  inline constexpr std::string_view ENDPOINT = "https://script.google.com/macros/s/AKfycbzaTG_jii7H8485RNs9YRigKwT29F4RnA8wsLFQDGRPdiRVkt2dVMHiea56GNcJehu75w/exec";

  std::string redact(std::string_view text, const std::vector<std::string> &extra_secrets);

  struct result_t {
    bool ok = false;
    std::string code;
    std::string error;
  };

  // trigger 給協定分辨手動、串流結束、上次沒正常結束。prefer_previous 只讀上一輪，因為這次的檔通常還沒有當時的錯誤。
  // §LOGDROP-HDR（2026-11-26）：session-end 只送這次行程（最後一個分隔行之後）。crash 仍送上一輪。手動維持整份。
  // §LOGDROP-1127：payload 最前面會加 `# summary:`（可解析的欄位）與 crash 的 `# exit: unclean-exit`，
  // session-end 只讀最後 512 KB（crash／manual 維持 4 MB）。
  result_t upload(const std::string &note, const std::string &trigger = "manual", bool prefer_previous = false);

  // 跟硬體無關。第一次需要時才產生，所以沒打開網頁、也沒自動送的機器不會多一個檔。
  std::string install_id();

  // 網址空著或使用者還沒同意，就不要在背景送。
  bool auto_enabled();

  // 沒開、或一般報告太密、或今天的一般報告已送滿，直接返回。trigger=crash 不受這兩個限制。
  // 真正送出在別的執行緒，呼叫端不要等。送失敗會留在 logdrop_spool，下次啟動再補。
  void auto_upload_async(std::string trigger);

  struct status_t {
    bool configured = false;
    std::string mode;
    std::string install_id;
    std::string last_code;
    std::string last_time;
  };

  status_t status();

  // 只改 log_upload 這一鍵並立刻生效。模式不對或寫不進去回 false。
  bool persist_mode(std::string_view mode);

  // 下面幾個只給 server 行程：CLI 提前返回的路徑不能寫標記，否則一次查詢會被看成服務當掉。
  // LD-005（2026-11-30）：標記檔寫 pid、版本、啟動時間與階段（startup／running／stopping），下次啟動看到標記時
  // 印進 log，才分得出是啟動途中被砍、執行中被砍，還是已經開始收尾卻沒走完。
  // §LOGFIX-1215 LD-005：上一輪留下標記不一定是當機。startup_complete() 會先判定（logdrop_exitkind.h）：
  //   - 啟動途中被要求停止（服務包裝程式的記錄 logdrop_svc_exit 對得上，或標記是 stopping 且 how 帶 in-startup）→ 不上傳；
  //   - 啟動階段中斷、分不出原因（或啟動卡住）→ trigger=startup-interrupted、`# exit: startup-interrupted …`；
  //   - 其餘照舊 trigger=crash、`# exit: unclean-exit …`。
  // 每次判定印一行 `[VIPLE-LOGDROP] exit verdict kind=… cause=… upload=…`。
  void mark_process_start();
  void startup_complete();
  // 開始收尾（訊號處理常式、WM_ENDSESSION、主控台關閉、強制結束）。how 只用小寫英數與連字號，例："sigint"。
  // 第一次呼叫把階段改成 stopping，之後的呼叫只把途徑接在後面。
  // 啟動還沒完成（phase=startup）時呼叫，how 會多一項 in-startup。
  void note_stopping(std::string_view how);
  void mark_clean_exit();
  /// LD-018：收尾超過期限、馬上要強制結束。mark_clean_exit() 已經清掉標記也照樣寫回去（how 加 forced），
  /// 下次啟動才會把這一輪當成沒正常結束、把 log 送出來。
  void note_forced_exit();

  // §VIPLE-REPORT：供 Web UI /api/report-info 取得去識別化的 OS 與 GPU 摘要並套用與 logdrop 相同的主機祕密字遮罩。
  std::string os_summary();
  std::string gpu_summary();
  std::string redact_with_host_secrets(std::string_view text);

  namespace detail {

    inline std::string keep_chars(std::string_view text, std::string_view allowed, std::size_t max) {
      std::string out;
      out.reserve(max < text.size() ? max : text.size());
      for (const char c : text) {
        if (allowed.find(c) != std::string_view::npos && out.size() < max) {
          out.push_back(c);
        }
      }
      return out;
    }

    struct vr_compat_entry_t {
      std::string appid;
      std::string final_step;
      std::string result;
      std::string consist;  ///< §VR-DUAL-CONSIST：ok／warn／bad（一卡一眼場次才有）
    };

    inline constexpr std::size_t kMaxVrCompatEntries = 8;

    /// 掃描單行 `[VIPLE-VR-COMPAT] outcome ...`，依出現順序收集最多 8 筆 (appid, final, result)
    inline void scan_vr_compat_line(std::string_view line, std::vector<vr_compat_entry_t> &entries) {
      if (entries.size() >= kMaxVrCompatEntries) {
        return;
      }
      constexpr std::string_view kPrefix = "[VIPLE-VR-COMPAT] outcome";
      const auto at = line.find(kPrefix);
      if (at == std::string_view::npos) {
        return;
      }
      std::size_t pos = at + kPrefix.size();
      if (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') {
        return;
      }
      vr_compat_entry_t entry;
      while (pos < line.size()) {
        // §REVIEW-1215 R003：內層 token 掃描以 '\r' 為分隔，這裡若不一併跳過 '\r'，
        // pos 會停在原點（空 token），外層 while 永遠不結束。
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '\r')) {
          ++pos;
        }
        if (pos >= line.size()) {
          break;
        }
        const std::size_t begin = pos;
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t' && line[pos] != '\r') {
          ++pos;
        }
        if (pos == begin) {
          // 防護：任何情況都不允許空 token 讓外層卡住。
          ++pos;
          continue;
        }
        const auto tok = line.substr(begin, pos - begin);
        if (tok.size() > 6 && tok.substr(0, 6) == "appid=") {
          entry.appid = std::string {tok.substr(6)};
        } else if (tok.size() > 6 && tok.substr(0, 6) == "final=") {
          entry.final_step = std::string {tok.substr(6)};
        } else if (tok.size() > 7 && tok.substr(0, 7) == "result=") {
          entry.result = std::string {tok.substr(7)};
        } else if (tok.size() > 8 && tok.substr(0, 8) == "consist=") {
          entry.consist = std::string {tok.substr(8)};
        }
      }
      if (!keep_chars(entry.appid, "0123456789", 16).empty() &&
          !keep_chars(entry.final_step, "abcdefghijklmnopqrstuvwxyz0123456789_-", 16).empty() &&
          !keep_chars(entry.result, "abcdefghijklmnopqrstuvwxyz0123456789_-", 16).empty()) {
        entries.push_back(std::move(entry));
      }
    }

    /// 組合摘要的 `vrCompat=` 欄位值（每個欄位以 keep_chars 限制字元集、最多 8 筆）
    inline std::string build_vr_compat_summary(const std::vector<vr_compat_entry_t> &entries) {
      std::string out;
      std::size_t count = 0;
      for (const auto &e : entries) {
        if (count >= kMaxVrCompatEntries) {
          break;
        }
        const auto appid = keep_chars(e.appid, "0123456789", 16);
        const auto final_step = keep_chars(e.final_step, "abcdefghijklmnopqrstuvwxyz0123456789_-", 16);
        const auto result = keep_chars(e.result, "abcdefghijklmnopqrstuvwxyz0123456789_-", 16);
        if (appid.empty() || final_step.empty() || result.empty()) {
          continue;
        }
        if (!out.empty()) {
          out.push_back(',');
        }
        out += appid;
        out.push_back(':');
        out += final_step;
        out.push_back(':');
        out += result;
        // §VR-DUAL-CONSIST：一卡一眼場次的一致性結果（沒有取樣就不加，維持舊格式）
        const auto consist = keep_chars(e.consist, "abcdefghijklmnopqrstuvwxyz0123456789_-", 16);
        if (!consist.empty()) {
          out.push_back(':');
          out += consist;
        }
        ++count;
      }
      return out;
    }

  }  // namespace detail

#ifdef SUNSHINE_TESTS
  std::string build_summary_for_test(std::string_view head, std::string_view body, bool session_end);
#endif

}  // namespace logdrop
