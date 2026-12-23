/**
 * @file src/logdrop_prevlog.h
 * @brief LD-005：異常結束上傳時找「真的上一輪」的 log、標內容版本、去重。純函式，不碰檔案，給單元測試直接用。
 *
 * 輪替規則（logging.cpp 的 rotating_log_buf_t）：每次啟動把上一輪改名成 `.1`（原本的 `.1` 變 `.2`）；
 * 但上一輪不到 64 KB 時改接在 `.0` 後面，`.1` 不動。所以上一輪在 `.0` 還是 `.1`，看哪個檔最後寫入時間比較新
 * （接在 `.0` 後面＝這次啟動時才寫；改名不會動到修改時間）。選到之後再用 log 內容核對：
 *   - 那一輪的結尾有「標記已清掉」的行（或舊版的 mDNS 解除註冊）→ 那一輪是正常結束，標記不是它留的；
 *   - 那一輪最後一行比這次啟動還晚 → 不是上一輪；
 *   - 標記檔記了版本與啟動時間時，跟那一輪的啟動版本行對不上 → 不是留下標記的那個行程。
 * 任何一項不成立就不當成異常結束上傳（呼叫端記原因）。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace logdrop_prevlog {

  /// mark_clean_exit() 拿掉標記後印的那一行（內容核對靠它，改字要一起改這裡）
  inline constexpr std::string_view kCleanExitLine = "[VIPLE-LOGDROP] running marker removed";
  /// 2.0.356 以前沒有上面那行：Windows 的 main() 返回時解構 mDNS 會印這行，它一定在 mark_clean_exit() 之後
  inline constexpr std::string_view kLegacyCleanLine = "Unregistered Sunshine mDNS service";
  /// main.cpp 超過收尾期限、強制結束之前印的那一行
  inline constexpr std::string_view kForcedExitLine = ": Fatal: [VIPLE-SHUTDOWN] forced:";
  /// 執行中輪替出來的新檔開頭（logging.cpp 的 rotated_tag）：這種檔是上一輪的後半段，開頭的時間不是啟動時間
  inline constexpr std::string_view kRotatedTag = "[VIPLE-LOG] rotated after ";

  /// log 行開頭的時間戳 `[YYYY-MM-DD HH:MM:SS.mmm]`；回傳中間 23 個字，不是就回空
  inline std::string_view stamp_of_line(std::string_view line) {
    if (line.size() < 25 || line[0] != '[' || line[24] != ']') {
      return {};
    }
    const auto s = line.substr(1, 23);
    for (std::size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      const bool want_digit = !(i == 4 || i == 7 || i == 10 || i == 13 || i == 16 || i == 19);
      if (want_digit ? (c < '0' || c > '9') : false) {
        return {};
      }
    }
    if (s[4] != '-' || s[7] != '-' || s[10] != ' ' || s[13] != ':' || s[16] != ':' || s[19] != '.') {
      return {};
    }
    return s;
  }

  /// 第一個帶時間戳的行
  inline std::string_view first_stamp(std::string_view text) {
    std::size_t pos = 0;
    while (pos < text.size()) {
      auto nl = text.find('\n', pos);
      const auto line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      if (const auto s = stamp_of_line(line); !s.empty()) {
        return s;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return {};
  }

  /// 最後一個帶時間戳的行
  inline std::string_view last_stamp(std::string_view text) {
    std::size_t end = text.size();
    while (end > 0) {
      std::size_t stop = end;
      if (text[stop - 1] == '\n') {
        --stop;
      }
      const auto nl = text.rfind('\n', stop == 0 ? 0 : stop - 1);
      const std::size_t begin = (nl == std::string_view::npos || stop == 0) ? 0 : nl + 1;
      if (const auto s = stamp_of_line(text.substr(begin, stop - begin)); !s.empty()) {
        return s;
      }
      if (begin == 0) {
        break;
      }
      end = begin;
    }
    return {};
  }

  /// `[時間]: Info: <start_tag>` 開頭的行（啟動版本行），最後一個的行首位置；沒有回 npos。
  /// start_tag 例："VipleStream-Server version: "
  inline std::size_t last_start_line(std::string_view text, std::string_view start_tag) {
    if (start_tag.empty()) {
      return std::string_view::npos;
    }
    std::size_t from = text.size();
    while (true) {
      const auto at = text.rfind(start_tag, from);
      if (at == std::string_view::npos) {
        return std::string_view::npos;
      }
      const auto nl = at == 0 ? std::string_view::npos : text.rfind('\n', at - 1);
      const std::size_t line_start = nl == std::string_view::npos ? 0 : nl + 1;
      const auto prefix = text.substr(line_start, at - line_start);
      // 前綴要剛好是 `[時間]: Info: `，避免別的行（例如 config dump）裡剛好有同一段字
      if (prefix.size() == 33 && !stamp_of_line(prefix).empty() && prefix.substr(25) == ": Info: ") {
        return line_start;
      }
      if (at == 0) {
        return std::string_view::npos;
      }
      from = at - 1;
    }
  }

  /// 行首在 line_start 的啟動版本行裡的版本字串（tag 之後到空白為止）
  inline std::string version_at(std::string_view text, std::size_t line_start, std::string_view start_tag) {
    if (line_start == std::string_view::npos) {
      return {};
    }
    const auto at = text.find(start_tag, line_start);
    if (at == std::string_view::npos) {
      return {};
    }
    std::size_t p = at + start_tag.size();
    std::size_t q = p;
    while (q < text.size() && text[q] != ' ' && text[q] != '\n' && text[q] != '\r' && q - p < 64) {
      ++q;
    }
    return std::string {text.substr(p, q - p)};
  }

  /// 最後一個行程段：從最後一個啟動版本行到結尾。找不到版本行（檔尾被截過）就是整段。
  inline std::string_view last_run(std::string_view text, std::string_view start_tag) {
    const auto at = last_start_line(text, start_tag);
    return at == std::string_view::npos ? text : text.substr(at);
  }

  /// 一段 log 的內容版本：段內最後一個啟動版本行；沒有就用檔頭（head）的第一個
  inline std::string run_version(std::string_view run, std::string_view head, std::string_view start_tag) {
    if (auto v = version_at(run, last_start_line(run, start_tag), start_tag); !v.empty()) {
      return v;
    }
    std::size_t from = 0;
    while (true) {
      const auto at = head.find(start_tag, from);
      if (at == std::string_view::npos) {
        return {};
      }
      const auto nl = at == 0 ? std::string_view::npos : head.rfind('\n', at - 1);
      const std::size_t line_start = nl == std::string_view::npos ? 0 : nl + 1;
      const auto prefix = head.substr(line_start, at - line_start);
      if (prefix.size() == 33 && !stamp_of_line(prefix).empty() && prefix.substr(25) == ": Info: ") {
        return version_at(head, line_start, start_tag);
      }
      from = at + start_tag.size();
    }
  }

  /// 這一段有沒有走到正常結束（標記已清掉）
  /// LD-018：標記是在 join 各執行緒之前就清掉的，之後卡住被強制結束的那一輪也有這一行；後面又出現強制結束就不算。
  inline bool ended_clean(std::string_view run) {
    const auto clean = std::min(run.find(kCleanExitLine), run.find(kLegacyCleanLine));
    return clean != std::string_view::npos && run.find(kForcedExitLine, clean) == std::string_view::npos;
  }

  /// 這一段是不是執行中輪替出來的後半段（開頭幾行有輪替標記）
  inline bool is_continuation(std::string_view run) {
    return run.substr(0, 1024).find(kRotatedTag) != std::string_view::npos;
  }

  /// "YYYY-MM-DD HH:MM:SS"（至少 19 字）→ 自 1970-01-01 起的秒數（不管時區，只拿來相減）
  inline std::optional<std::int64_t> stamp_seconds(std::string_view s) {
    if (s.size() < 19) {
      return std::nullopt;
    }
    auto num = [&](std::size_t at, std::size_t n) -> int {
      int v = 0;
      for (std::size_t i = 0; i < n; ++i) {
        const char c = s[at + i];
        if (c < '0' || c > '9') {
          return -1;
        }
        v = v * 10 + (c - '0');
      }
      return v;
    };
    const int y = num(0, 4);
    const int mo = num(5, 2);
    const int d = num(8, 2);
    const int h = num(11, 2);
    const int mi = num(14, 2);
    const int se = num(17, 2);
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60) {
      return std::nullopt;
    }
    // Howard Hinnant 的 days_from_civil
    const int yy = y - (mo <= 2 ? 1 : 0);
    const int era = yy / 400;
    const int yoe = yy - era * 400;
    const int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + doe - 719468;
    return days * 86400 + h * 3600 + mi * 60 + se;
  }

  /// 執行中標記檔（logdrop_running）的內容。2.0.356 以前是空檔（legacy）。
  struct marker_t {
    std::int64_t pid = 0;
    std::string version;
    std::string start;  ///< 本地時間 "YYYY-MM-DD HH:MM:SS"，跟 log 時間戳同一種
    std::string phase;  ///< startup／running／stopping
    std::string how;  ///< 進入 stopping 的途徑（sigint、sigterm、endsession…，以逗號接續）

    bool legacy() const {
      return pid == 0 && version.empty() && start.empty() && phase.empty();
    }
  };

  inline bool marker_value_ok(std::string_view v) {
    if (v.size() > 64) {
      return false;
    }
    for (const char c : v) {
      const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      c == '.' || c == '-' || c == '_' || c == ':' || c == ' ' || c == ',' || c == '+';
      if (!ok) {
        return false;
      }
    }
    return true;
  }

  inline marker_t parse_marker(std::string_view text) {
    marker_t m;
    std::size_t pos = 0;
    while (pos < text.size()) {
      auto nl = text.find('\n', pos);
      auto line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      const auto eq = line.find('=');
      if (eq != std::string_view::npos) {
        const auto key = line.substr(0, eq);
        const auto value = line.substr(eq + 1);
        if (marker_value_ok(value)) {
          if (key == "pid") {
            std::int64_t v = 0;
            bool ok = !value.empty() && value.size() <= 18;
            for (const char c : value) {
              if (c < '0' || c > '9') {
                ok = false;
                break;
              }
              v = v * 10 + (c - '0');
            }
            if (ok) {
              m.pid = v;
            }
          } else if (key == "version") {
            m.version = std::string {value};
          } else if (key == "start") {
            m.start = std::string {value};
          } else if (key == "phase") {
            m.phase = std::string {value};
          } else if (key == "how") {
            m.how = std::string {value};
          }
        }
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return m;
  }

  inline std::string format_marker(const marker_t &m) {
    std::string out;
    out += "pid=" + std::to_string(m.pid) + '\n';
    out += "version=" + m.version + '\n';
    out += "start=" + m.start + '\n';
    out += "phase=" + m.phase + '\n';
    if (!m.how.empty()) {
      out += "how=" + m.how + '\n';
    }
    return out;
  }

  /// how 接上一個途徑（已經有就不重複；總長有上限）
  inline std::string append_how(std::string how, std::string_view add) {
    if (add.empty() || !marker_value_ok(add)) {
      return how;
    }
    std::size_t pos = 0;
    while (pos <= how.size()) {
      const auto comma = how.find(',', pos);
      const auto part = std::string_view {how}.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
      if (part == add) {
        return how;
      }
      if (comma == std::string::npos) {
        break;
      }
      pos = comma + 1;
    }
    if (how.size() + add.size() + 1 > 64) {
      return how;
    }
    if (!how.empty()) {
      how.push_back(',');
    }
    how += add;
    return how;
  }

  struct candidate_t {
    bool present = false;  ///< 檔案存在且有內容
    std::int64_t mtime = 0;  ///< 最後寫入時間（同一個時鐘就好）
    std::string_view text;  ///< 檔尾
    std::string_view head;  ///< 檔頭（檔尾被截掉版本行時用）
  };

  enum class source_e {
    none,
    old0,
    old1,
  };

  inline const char *source_name(source_e s) {
    switch (s) {
      case source_e::old0:
        return ".0";
      case source_e::old1:
        return ".1";
      default:
        return "-";
    }
  }

  struct choice_t {
    bool ok = false;
    source_e source = source_e::none;  ///< 看的是哪一個檔（ok=false 時也填，給 log 用）
    std::string_view run;  ///< 要上傳的那一段（指向 candidate 的 text）
    std::string version;  ///< 那一段的啟動版本
    std::string reason;  ///< ok、missing、ended-clean、after-current、marker-version、marker-start
  };

  /**
   * 選上一輪。current_first_stamp＝這次 log 的第一個時間戳（空＝不比）；marker＝這次啟動時讀到的標記內容。
   * 只看最後寫入時間較新的那一個檔：留下標記的是最近的那個行程，它的 log 一定是最新的那份。
   */
  inline choice_t choose_previous(const candidate_t &c0, const candidate_t &c1, std::string_view current_first_stamp,
                                  const marker_t &marker, std::string_view start_tag) {
    choice_t out;
    const candidate_t *pick = nullptr;
    if (c0.present && (!c1.present || c0.mtime >= c1.mtime)) {
      pick = &c0;
      out.source = source_e::old0;
    } else if (c1.present) {
      pick = &c1;
      out.source = source_e::old1;
    }
    if (pick == nullptr) {
      out.reason = "missing";
      return out;
    }
    out.run = last_run(pick->text, start_tag);
    out.version = run_version(out.run, pick->head, start_tag);
    if (ended_clean(out.run)) {
      out.reason = "ended-clean";
      return out;
    }
    if (!current_first_stamp.empty()) {
      const auto last = last_stamp(out.run);
      if (!last.empty() && last > current_first_stamp) {
        out.reason = "after-current";
        return out;
      }
    }
    if (!marker.version.empty() && !out.version.empty() && marker.version != out.version) {
      out.reason = "marker-version";
      return out;
    }
    if (!marker.start.empty()) {
      // §REVIEW-1203 #6：檔案超過讀取的尾端長度（4 MB）時，text 只是檔尾，可能截掉了啟動版本行；這時 run 的第一個時間戳
      // 不是啟動時間。只有 run 真的從啟動版本行開始才拿它比；否則看檔頭：檔頭是輪替出來的續檔就照續檔規則比檔頭的第一個時間，
      // 檔頭有啟動版本行就拿（最後）那一行的時間做非續檔比對，兩者都沒有就不比（版本已經靠 run_version 的檔頭備援比過）。
      const bool has_start = last_start_line(out.run, start_tag) == 0;
      std::string_view start_stamp;
      bool cont = false;
      if (has_start || is_continuation(out.run)) {
        start_stamp = first_stamp(out.run);
        cont = is_continuation(out.run);
      } else if (is_continuation(pick->head)) {
        start_stamp = first_stamp(pick->head);
        cont = true;
      } else if (const auto at = last_start_line(pick->head, start_tag); at != std::string_view::npos) {
        start_stamp = stamp_of_line(pick->head.substr(at));
      }
      const auto run_start = stamp_seconds(start_stamp);
      const auto mark_start = stamp_seconds(marker.start);
      if (run_start && mark_start) {
        // 啟動版本行在 logging::init() 之後馬上寫，標記在幾行之後才寫：標記時間不早於版本行（容許 5 秒時鐘誤差）、
        // 也不會晚太多。執行中輪替出來的後半段開頭不是啟動時間，只要求標記不晚於它。
        const bool ok = cont ? *mark_start <= *run_start + 5 :
                               (*mark_start >= *run_start - 5 && *mark_start <= *run_start + 300);
        if (!ok) {
          out.reason = "marker-start";
          return out;
        }
      }
    }
    out.ok = true;
    out.reason = "ok";
    return out;
  }

  /// FNV-1a 64：只拿來判斷「這份內容送過了沒」
  inline std::uint64_t fnv1a64(std::string_view text) {
    std::uint64_t h = 14695981039346656037ull;
    for (const unsigned char c : text) {
      h ^= c;
      h *= 1099511628211ull;
    }
    return h;
  }

  inline std::string hex64(std::uint64_t v) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
      out[static_cast<std::size_t>(i)] = digits[v & 0xf];
      v >>= 4;
    }
    return out;
  }

  /// 已送清單（每行一個雜湊）裡有沒有這個
  inline bool hash_seen(std::string_view stored, std::string_view hex) {
    if (hex.empty()) {
      return false;
    }
    std::size_t pos = 0;
    while (pos < stored.size()) {
      auto nl = stored.find('\n', pos);
      auto line = stored.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      if (line == hex) {
        return true;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    return false;
  }

  /// 把雜湊加到已送清單最後，只留最近 keep 個
  inline std::string remember_hash(std::string_view stored, std::string_view hex, std::size_t keep = 8) {
    std::vector<std::string> rows;
    std::size_t pos = 0;
    while (pos < stored.size()) {
      auto nl = stored.find('\n', pos);
      auto line = stored.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
      if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
      }
      if (line.size() == 16 && line != hex) {
        rows.emplace_back(line);
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1;
    }
    rows.emplace_back(hex);
    while (rows.size() > keep) {
      rows.erase(rows.begin());
    }
    std::string out;
    for (const auto &r : rows) {
      out += r;
      out.push_back('\n');
    }
    return out;
  }

}  // namespace logdrop_prevlog
