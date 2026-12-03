/**
 * @file backend/logdrop_policy.h
 * @brief §LOGDROP：要不要即時送、退避、spool 淘汰、哪些錯誤是永久性。沒有檔案、沒有網路。
 *
 * 這份是 Sunshine/src/logdrop_policy.h 的複本。Sunshine 的單元測試鎖住行為。
 * 頭盔建置不一定拿得到 server 原始碼，所以規則放一份在這裡。改一邊要連 Android 的 LogDropPolicy 一起改。
 *
 * 異常報告（trigger=crash）不受「同一種觸發至少間隔 N」與「每天最多 N 份」。那兩個額度只算一般報告，crash 不佔用。
 * 唯一的保險是當機迴圈：同一個安裝在 10 分鐘內第 4 次起的異常報告不在當下送出，改放進補送佇列。
 * 這不是配額。一啟動就當掉的迴圈若每次都同步 POST，會把收件端與網路洗版；佇列照自己的節奏送，每一份最後都會出去。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace logdrop_policy {

  // 10 分鐘內已有 3 份才把下一份延後。視窗用呼叫端給的時間，重開行程也算得準。
  inline constexpr int kCrashBurstImmediate = 3;
  inline constexpr std::int64_t kCrashBurstWindowMs = 10LL * 60LL * 1000LL;

  inline constexpr int kSpoolMaxCount = 20;
  inline constexpr std::int64_t kSpoolMaxBytes = 40LL * 1024LL * 1024LL;
  inline constexpr std::int64_t kSpoolMaxAgeMs = 14LL * 24LL * 60LL * 60LL * 1000LL;

  inline constexpr int kRetryBatch = 3;
  inline constexpr std::int64_t kRetryGapMs = 5LL * 1000LL;
  inline constexpr std::int64_t kRetryStartupDelayMs = 60LL * 1000LL;
  inline constexpr std::int64_t kRetryPeriodMs = 30LL * 60LL * 1000LL;
  inline constexpr std::int64_t kBackoffCapMs = 6LL * 60LL * 60LL * 1000LL;

  enum class dispatch {
    send_now,  // 這次就 POST
    defer,     // 寫進 spool，不要在這條路徑上 POST
    skip,      // 一般報告的間隔或每日上限，維持舊行為：這次不送、也不進 spool
  };

  struct admit_result {
    dispatch action = dispatch::skip;
    const char *reason = "";
  };

  inline bool is_crash(std::string_view trigger) {
    return trigger == "crash";
  }

  // crashes_in_window 不含這一次。last_same_ms 為 0 代表這種 trigger 還沒送過。
  // day_count／day_limit 只描述一般報告。crash 不讀它們。
  inline admit_result admit_auto(std::string_view trigger,
                                  std::int64_t now_ms,
                                  std::int64_t last_same_ms,
                                  std::int64_t gap_ms,
                                  int day_count,
                                  int day_limit,
                                  int crashes_in_window) {
    if (is_crash(trigger)) {
      if (crashes_in_window >= kCrashBurstImmediate) {
        return {dispatch::defer, "crash_burst"};
      }
      return {dispatch::send_now, "ok"};
    }
    if (last_same_ms > 0 && now_ms >= last_same_ms && gap_ms > 0 && now_ms - last_same_ms < gap_ms) {
      return {dispatch::skip, "interval"};
    }
    if (day_limit > 0 && day_count >= day_limit) {
      return {dispatch::skip, "daily"};
    }
    return {dispatch::send_now, "ok"};
  }

  // 落在視窗內的舊時戳留下，並加上這一筆。未來太遠的時鐘錯位不當成「剛剛」。
  inline std::vector<std::int64_t> note_crash(std::vector<std::int64_t> stamps, std::int64_t now_ms) {
    std::vector<std::int64_t> kept;
    kept.reserve(stamps.size() + 1);
    for (const std::int64_t t : stamps) {
      const std::int64_t delta = t > now_ms ? t - now_ms : now_ms - t;
      if (delta < kCrashBurstWindowMs) {
        kept.push_back(t);
      }
    }
    kept.push_back(now_ms);
    return kept;
  }

  inline int crashes_in_window(const std::vector<std::int64_t> &stamps, std::int64_t now_ms) {
    int n = 0;
    for (const std::int64_t t : stamps) {
      const std::int64_t delta = t > now_ms ? t - now_ms : now_ms - t;
      if (delta < kCrashBurstWindowMs) {
        ++n;
      }
    }
    return n;
  }

  // 第 n 次失敗之後至少再等這麼久。n>=9 時 2^n 分鐘已超過 6 小時，直接用上限，避免位移溢位。
  inline std::int64_t backoff_ms(int failures) {
    if (failures < 1) {
      failures = 1;
    }
    if (failures >= 9) {
      return kBackoffCapMs;
    }
    const std::int64_t minutes = std::int64_t {1} << failures;
    const std::int64_t ms = minutes * 60LL * 1000LL;
    return ms > kBackoffCapMs ? kBackoffCapMs : ms;
  }

  // Code.gs doPost 裡重送同一份也不會成功的錯誤。配額與連線失敗都不在這裡。
  inline bool permanent_error(std::string_view error) {
    return error == "empty" || error == "too_large" || error == "bad_install_id" || error == "bad_trigger" || error == "bad_version" || error == "bad_source" || error == "bad_payload" || error == "bad_request";
  }

  // 這個安裝自己的額度用完（收件端只對 install_limit 回 hold）：這份留在 spool，直接等到退避上限
  // （kBackoffCapMs，6 小時）再送，不照 2、4、8 分鐘一路撞。等的是 next_ms，不是行程重啟，
  // 常駐的 server 不會被凍結；行程重啟時 hold 清掉、提早再試。
  // 其他配額錯誤（rate_limit、global_limit、daily_limit、source_limit、overflow_limit、quota）是全體或共用的額度，
  // 照一般退避（backoff_ms），攻擊或尖峰過去就自己恢復。舊版收件端只看錯誤碼，所以也用錯誤碼判斷。
  inline bool hold_for_backoff_cap(std::string_view error) {
    return error == "install_limit";
  }

  struct spool_entry {
    int id = 0;
    std::int64_t created_ms = 0;
    std::int64_t bytes = 0;
    bool crash = false;
  };

  struct drop_action {
    int id = 0;
    const char *reason = "";
  };

  // 先丟超過保存天數的（含異常報告）。再在數量或位元組超過上限時，先丟最舊的一般報告，異常報告最後才丟。
  // max_count／max_bytes 由呼叫端扣掉「別的行程正在認領」的份之後傳入；這裡只決定剩下的該丟誰。
  inline std::vector<drop_action> plan_drops(std::vector<spool_entry> entries,
                                              std::int64_t now_ms,
                                              int max_count = kSpoolMaxCount,
                                              std::int64_t max_bytes = kSpoolMaxBytes,
                                              std::int64_t max_age_ms = kSpoolMaxAgeMs) {
    if (max_count < 0) {
      max_count = 0;
    }
    if (max_bytes < 0) {
      max_bytes = 0;
    }
    if (max_age_ms < 0) {
      max_age_ms = 0;
    }

    std::vector<drop_action> drops;
    std::vector<spool_entry> live;
    live.reserve(entries.size());
    for (const spool_entry &entry : entries) {
      const bool aged = entry.created_ms > 0 && now_ms >= entry.created_ms && now_ms - entry.created_ms >= max_age_ms;
      if (aged) {
        drops.push_back({entry.id, "age"});
      } else {
        spool_entry kept = entry;
        if (kept.bytes < 0) {
          kept.bytes = 0;
        }
        live.push_back(kept);
      }
    }

    const auto worse = [](const spool_entry &a, const spool_entry &b) {
      if (a.crash != b.crash) {
        return a.crash < b.crash;
      }
      if (a.created_ms != b.created_ms) {
        return a.created_ms < b.created_ms;
      }
      return a.id < b.id;
    };
    const auto total_bytes = [&]() {
      std::int64_t sum = 0;
      for (const spool_entry &entry : live) {
        sum += entry.bytes;
      }
      return sum;
    };

    while (!live.empty() && (static_cast<int>(live.size()) > max_count || total_bytes() > max_bytes)) {
      const auto it = std::min_element(live.begin(), live.end(), worse);
      const bool over_count = static_cast<int>(live.size()) > max_count;
      drops.push_back({it->id, over_count ? "count" : "bytes"});
      live.erase(it);
    }
    return drops;
  }

  inline bool starts_with(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
  }

  // 檔名：<16 位建立時間>_<8 位十六進位>_<crash|normal>.spool[.claim.<pid>|.tmp.<pid>]
  // 多行程用 rename 認領。時間補零，字典序就是舊到新。
  struct parsed_name {
    bool ok = false;
    std::int64_t created_ms = 0;
    bool crash = false;
    bool claim = false;
    bool tmp = false;
    std::int64_t pid = 0;
    std::string stem;
  };

  inline bool all_digits(std::string_view text) {
    if (text.empty()) {
      return false;
    }
    for (const char c : text) {
      if (c < '0' || c > '9') {
        return false;
      }
    }
    return true;
  }

  inline std::int64_t parse_u64(std::string_view text) {
    std::int64_t value = 0;
    for (const char c : text) {
      if (c < '0' || c > '9') {
        return -1;
      }
      if (value > (std::int64_t {9223372036854775807LL} - 9) / 10) {
        return -1;
      }
      value = value * 10 + (c - '0');
    }
    return value;
  }

  inline std::string spool_stem(std::int64_t created_ms, std::uint32_t salt, bool crash) {
    if (created_ms < 0) {
      created_ms = 0;
    }
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
      out[static_cast<std::size_t>(i)] = static_cast<char>('0' + (created_ms % 10));
      created_ms /= 10;
    }
    out.push_back('_');
    static constexpr char kHex[] = "0123456789abcdef";
    char hex[8];
    std::uint32_t bits = salt;
    for (int i = 7; i >= 0; --i) {
      hex[i] = kHex[bits & 0xFu];
      bits >>= 4;
    }
    out.append(hex, 8);
    out.push_back('_');
    out += crash ? "crash" : "normal";
    return out;
  }

  inline parsed_name parse_spool_filename(std::string_view name) {
    parsed_name out;
    if (name.size() < 37 || name[16] != '_' || name[25] != '_') {
      return out;
    }
    for (int i = 0; i < 16; ++i) {
      if (name[static_cast<std::size_t>(i)] < '0' || name[static_cast<std::size_t>(i)] > '9') {
        return out;
      }
    }
    for (int i = 17; i < 25; ++i) {
      const char c = name[static_cast<std::size_t>(i)];
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) {
        return out;
      }
    }
    const std::int64_t created = parse_u64(name.substr(0, 16));
    if (created < 0) {
      return out;
    }
    const std::string_view rest = name.substr(26);
    std::string_view tail;
    if (starts_with(rest, "crash.spool")) {
      out.crash = true;
      tail = rest.substr(std::string_view {"crash.spool"}.size());
    } else if (starts_with(rest, "normal.spool")) {
      out.crash = false;
      tail = rest.substr(std::string_view {"normal.spool"}.size());
    } else {
      return out;
    }
    if (!tail.empty()) {
      std::string_view pid_text;
      if (starts_with(tail, ".claim.")) {
        out.claim = true;
        pid_text = tail.substr(std::string_view {".claim."}.size());
      } else if (starts_with(tail, ".tmp.")) {
        out.tmp = true;
        pid_text = tail.substr(std::string_view {".tmp."}.size());
      } else {
        return out;
      }
      if (pid_text.size() > 18 || !all_digits(pid_text)) {
        return out;
      }
      const std::int64_t pid = parse_u64(pid_text);
      if (pid <= 0) {
        return out;
      }
      out.pid = pid;
    }
    out.created_ms = created;
    out.stem = std::string {name.substr(0, 26 + (out.crash ? 5 : 6))};
    out.ok = true;
    return out;
  }

  // 補送時加在 payload 本文，跟 `# summary:`／`# exit:`／`# streams:` 放在一起。已有的 `# retry:` 列換掉，不疊兩行。
  // 收件端不解析這一行。ISO 只留時間會用到的字元，避免說明文字把換行送進去。
  inline std::string with_retry_line(std::string_view text, int attempts, std::string_view first_attempt_iso) {
    if (attempts < 1) {
      attempts = 1;
    }
    std::string iso;
    iso.reserve(first_attempt_iso.size());
    for (const char c : first_attempt_iso) {
      const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == ':' || c == '+' || c == '.' || c == 'T' || c == 'Z';
      if (!ok) {
        continue;
      }
      iso.push_back(c);
      if (iso.size() >= 40) {
        break;
      }
    }
    const std::string line = "# retry: " + std::to_string(attempts) + " first_attempt=" + iso;

    const bool trailing_nl = text.empty() || text.back() == '\n';
    std::vector<std::string> rows;
    for (std::size_t i = 0; i < text.size();) {
      const auto eol = text.find('\n', i);
      const auto end = eol == std::string_view::npos ? text.size() : eol;
      std::string_view raw = text.substr(i, end - i);
      if (!raw.empty() && raw.back() == '\r') {
        raw.remove_suffix(1);
      }
      rows.emplace_back(raw);
      if (eol == std::string_view::npos) {
        break;
      }
      i = eol + 1;
      if (i == text.size()) {
        break;
      }
    }

    std::vector<std::string> kept;
    int header_end = 0;
    bool in_header = true;
    for (const std::string &row : rows) {
      if (in_header && starts_with(row, "# retry:")) {
        continue;
      }
      if (in_header && (starts_with(row, "# summary:") || starts_with(row, "# exit:") || starts_with(row, "# streams:"))) {
        kept.push_back(row);
        header_end = static_cast<int>(kept.size());
        continue;
      }
      in_header = false;
      kept.push_back(row);
    }
    kept.insert(kept.begin() + header_end, line);

    std::string out;
    for (std::size_t n = 0; n < kept.size(); ++n) {
      if (n != 0) {
        out.push_back('\n');
      }
      out += kept[n];
    }
    if (trailing_nl) {
      out.push_back('\n');
    }
    return out;
  }

}  // namespace logdrop_policy
