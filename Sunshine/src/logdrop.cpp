/**
 * @file src/logdrop.cpp
 * @brief §LOGDROP：遮罩與上傳。遮罩用單向掃描，不用巢狀量詞的 regex（log 可能數 MB）。
 */
#include <cctype>
#include <cwctype>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/ip/host_name.hpp>
#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "config.h"
#include "crypto.h"
#include "logdrop.h"
#include "logdrop_credential_mask.h"
#include "logdrop_exitkind.h"
#include "logdrop_policy.h"
#include "logdrop_prevlog.h"
#include "logging.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "stream_read.h"
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <io.h>
  #include <dxgi1_2.h>
  #include <winternl.h>
  #include <wtsapi32.h>  // §REVIEW-1127 web_sec #20：取各工作階段的登入使用者名稱

  #include "platform/windows/utf_utils.h"
#else
  #include <cerrno>
  #include <signal.h>
  #include <sys/utsname.h>
  #include <unistd.h>
#endif

namespace logdrop {

  namespace {

    constexpr std::uint64_t kCurrentTailBytes = 4ull * 1024ull * 1024ull;
    constexpr std::uint64_t kPreviousTailBytes = 2ull * 1024ull * 1024ull;
    // §LOGDROP-1127：串流結束常常是長時間的靜態畫面，整份 4 MB 幾乎都是重複的遙測行。這一種只送最後 512 KB；
    // crash 與手動上傳維持原上限（前者要當掉的現場，後者要看前後文）。
    constexpr std::uint64_t kSessionEndTailBytes = 512ull * 1024ull;
    // §LOGDROP-1127：`# summary:` 的解析度／編碼／要求幀率只出現在開場，檔尾 512 KB 常常看不到。只多讀檔頭，
    // 不為了摘要去掃整份 log。
    constexpr std::uint64_t kSummaryHeadBytes = 256ull * 1024ull;
    // §LOGDROP：重啟後新檔常常只剩開頭。門檻用檔案大小，不是裁過的內容長度。
    constexpr std::uint64_t kSmallCurrentBytes = 256ull * 1024ull;
    // §LOGDROP-HDR（2026-11-26）：上一輪和這次的界線。session-end 只留最後一次出現之後，避免每場都把已送過的內容再送一次。
    constexpr std::string_view kRunSeparator = "----- [VIPLE-LOGDROP] previous log above / current log below -----\n";
    constexpr std::size_t kNoteChars = 2000;
    constexpr std::size_t kDeviceChars = 200;
    constexpr std::size_t kResponseCap = 1024ull * 1024ull;

    constexpr const char *kUserAgent = "VipleStream-Server-LogDrop (" PROJECT_VERSION ")";

#ifdef _WIN32
    constexpr const char *kSource = "server-windows";
#else
    constexpr const char *kSource = "server-linux";
#endif

    std::mutex g_upload_mutex;

    // LD-005：這次啟動時讀到的標記（上一個行程留下的）與這次寫的標記
    std::mutex g_marker_mu;
    logdrop_prevlog::marker_t g_prev_marker;
    logdrop_prevlog::marker_t g_own_marker;
    // §LOGFIX-1215 LD-005：服務包裝程式對上一個子行程留下的記錄（怎麼結束的）。跟 g_prev_marker 用同一把鎖。
    logdrop_exitkind::svc_record_t g_prev_svc;
    bool g_own_marker_written = false;

    bool is_digit(char c) {
      return c >= '0' && c <= '9';
    }

    bool is_alpha(char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }

    bool is_hex(char c) {
      return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    char fold_ascii(char c) {
      if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
      }
      return c;
    }

    bool ieq_at(std::string_view text, std::size_t i, std::string_view secret) {
      if (i + secret.size() > text.size()) {
        return false;
      }
      for (std::size_t k = 0; k < secret.size(); ++k) {
        if (fold_ascii(text[i + k]) != fold_ascii(secret[k])) {
          return false;
        }
      }
      return true;
    }

    // 回傳四段的結尾；失敗是 npos。third 是第三段的起點（「a.b.」的下一個字元）。
    std::size_t parse_dotted_quad(std::string_view s, std::size_t begin, int oct[4], std::size_t &third) {
      std::size_t i = begin;
      third = std::string_view::npos;
      for (int k = 0; k < 4; ++k) {
        if (k > 0) {
          if (i >= s.size() || s[i] != '.') {
            return std::string_view::npos;
          }
          ++i;
        }
        if (k == 2) {
          third = i;
        }
        if (i >= s.size() || !is_digit(s[i])) {
          return std::string_view::npos;
        }
        int val = 0;
        int digits = 0;
        while (i < s.size() && digits < 3 && is_digit(s[i])) {
          val = val * 10 + (s[i] - '0');
          ++i;
          ++digits;
        }
        // 第四個數字代表這段超過三位數（版號 26300 這種），不是 IPv4。
        if (digits == 0 || val > 255 || (i < s.size() && is_digit(s[i]))) {
          return std::string_view::npos;
        }
        oct[k] = val;
      }
      return i;
    }

    bool is_email_local(char c) {
      return is_digit(c) || is_alpha(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
    }

    bool is_domain_char(char c) {
      return is_digit(c) || is_alpha(c) || c == '-';
    }

    std::size_t match_email(std::string_view s, std::size_t begin) {
      if (begin >= s.size() || !is_email_local(s[begin])) {
        return 0;
      }
      // 從信箱中間開始會切出另一個假位址；前面還是信箱字元就略過，讓起點那次吃整段。
      if (begin > 0 && is_email_local(s[begin - 1])) {
        return 0;
      }
      std::size_t i = begin;
      std::size_t local = 0;
      while (i < s.size() && local < 64 && s[i] != '@' && is_email_local(s[i])) {
        ++i;
        ++local;
      }
      if (local == 0 || i >= s.size() || s[i] != '@') {
        return 0;
      }
      ++i;

      int labels = 0;
      std::size_t label_len = 0;
      bool label_alpha = true;
      char label_first = 0;
      char label_last = 0;
      bool last_alpha = false;
      std::size_t last_len = 0;
      auto close_label = [&]() -> bool {
        if (label_len == 0 || label_len > 63) {
          return false;
        }
        if (label_first == '-' || label_last == '-') {
          return false;
        }
        last_alpha = label_alpha;
        last_len = label_len;
        ++labels;
        label_len = 0;
        label_alpha = true;
        return true;
      };

      std::size_t domain = 0;
      while (i < s.size() && domain < 253) {
        const char c = s[i];
        if (c == '.') {
          // 句尾的點不是網域的一段，留給後面的文字。
          if (i + 1 >= s.size() || !is_domain_char(s[i + 1])) {
            break;
          }
          if (!close_label()) {
            return 0;
          }
          ++i;
          ++domain;
          continue;
        }
        if (!is_domain_char(c)) {
          break;
        }
        if (label_len == 0) {
          label_first = c;
        }
        if (label_len >= 63) {
          return 0;
        }
        if (!is_alpha(c)) {
          label_alpha = false;
        }
        label_last = c;
        ++label_len;
        ++i;
        ++domain;
      }
      if (!close_label()) {
        return 0;
      }
      if (labels < 2 || !last_alpha || last_len < 2 || last_len > 24) {
        return 0;
      }
      return i;
    }

    bool consume_h16(std::string_view s, std::size_t &p, bool &hex_letter) {
      if (p >= s.size() || !is_hex(s[p])) {
        return false;
      }
      const std::size_t start = p;
      int digits = 0;
      bool letter = false;
      while (p < s.size() && digits < 4 && is_hex(s[p])) {
        if (!is_digit(s[p])) {
          letter = true;
        }
        ++p;
        ++digits;
      }
      // 第五個十六進位代表這組太長，整段不是 IPv6；位置退回去。
      if (p < s.size() && is_hex(s[p])) {
        p = start;
        return false;
      }
      if (letter) {
        hex_letter = true;
      }
      return digits > 0;
    }

    std::size_t match_ipv6(std::string_view s, std::size_t begin, bool &keep) {
      keep = false;
      const auto n = s.size();
      if (begin >= n) {
        return 0;
      }
      // §LOGDROP：前面若是數字、字母或冒號，代表還在同一個識別字裡。只擋十六進位時，word::1 會從最後一個十六進位被切開。
      if (begin > 0 && (is_digit(s[begin - 1]) || is_alpha(s[begin - 1]) || s[begin - 1] == ':')) {
        return 0;
      }
      if (!(is_hex(s[begin]) || s[begin] == ':')) {
        return 0;
      }

      std::size_t i = begin;
      int groups = 0;
      bool compressed = false;
      bool hex_letter = false;

      while (i < n && groups < 8) {
        if (s[i] != ':' && !is_hex(s[i])) {
          break;
        }
        if (s[i] == ':') {
          if (!(i + 1 < n && s[i + 1] == ':') || compressed) {
            return 0;
          }
          compressed = true;
          i += 2;
          if (i < n && s[i] == ':') {
            return 0;
          }
          continue;
        }

        if (is_digit(s[i])) {
          bool dotted = false;
          for (std::size_t k = i; k < n && s[k] != ':'; ++k) {
            if (s[k] == '.') {
              dotted = true;
              break;
            }
            if (!is_digit(s[k])) {
              break;
            }
          }
          if (dotted) {
            int oct[4];
            std::size_t third = 0;
            const auto after = parse_dotted_quad(s, i, oct, third);
            // 四段只用來確認長度並算成兩組；整段會變成 <ipv6>，數字不再另遮。
            (void) oct;
            (void) third;
            // 不是內嵌的 IPv4（例如句尾的 fe80::1.）就照一般的十六進位組往下判斷，不可以整段放棄
            if (after != std::string_view::npos) {
              groups += 2;
              i = after;
              break;
            }
          }
        }

        if (!consume_h16(s, i, hex_letter)) {
          return 0;
        }
        ++groups;
        if (i < n && s[i] == ':') {
          if (i + 1 < n && s[i + 1] == ':') {
            continue;
          }
          if (i + 1 < n && is_hex(s[i + 1])) {
            ++i;
            continue;
          }
          break;
        }
        break;
      }

      if (groups > 8) {
        return 0;
      }
      if (compressed) {
        if (groups >= 8) {
          return 0;
        }
      } else if (groups != 8 || !hex_letter) {
        // 沒有 a–f、也沒有 :: 的（12:34:56、八組全數字）不要當 IPv6。
        return 0;
      }
      if (i == begin) {
        return 0;
      }

      std::size_t end = i;
      if (end < n && s[end] == '%') {
        std::size_t p = end + 1;
        std::size_t len = 0;
        while (p < n && len < 32) {
          const char c = s[p];
          if (!(is_digit(c) || is_alpha(c) || c == '.' || c == '_' || c == '-')) {
            break;
          }
          ++p;
          ++len;
        }
        if (len > 0) {
          end = p;
        }
      }
      // §LOGDROP：後面還接著字母（::string、std::vector）代表這組寫不完，不是獨立的 IPv6。整段都是十六進位的 fade::beef 仍要遮。
      if (end < n && (is_digit(s[end]) || is_alpha(s[end]) || s[end] == ':')) {
        return 0;
      }

      std::size_t core_end = end;
      for (std::size_t k = begin; k < end; ++k) {
        if (s[k] == '%') {
          core_end = k;
          break;
        }
      }
      // ::1 與帶 zone 的 ::1%eth0 都是本機迴圈，留著。
      if (s.substr(begin, core_end - begin) == "::1") {
        keep = true;
      }
      return end;
    }

    std::size_t match_mac(std::string_view s, std::size_t begin, std::string &repl) {
      if (begin + 17 > s.size() || !is_hex(s[begin])) {
        return 0;
      }
      if (begin > 0 && is_hex(s[begin - 1])) {
        return 0;
      }
      const char sep = s[begin + 2];
      if (sep != ':' && sep != '-') {
        return 0;
      }
      for (int g = 0; g < 6; ++g) {
        const auto p = begin + static_cast<std::size_t>(g) * 3;
        if (!is_hex(s[p]) || !is_hex(s[p + 1])) {
          return 0;
        }
        if (g < 5 && s[p + 2] != sep) {
          return 0;
        }
      }
      const auto end = begin + 17;
      // 後面還接著同一種分隔，代表超過六組，不要切前六組。
      if (end < s.size() && (is_hex(s[end]) || s[end] == sep)) {
        return 0;
      }
      repl.assign(s.data() + begin, 8);
      repl.push_back(sep);
      repl += "xx";
      repl.push_back(sep);
      repl += "xx";
      repl.push_back(sep);
      repl += "xx";
      return end;
    }

    std::size_t match_ipv4(std::string_view s, std::size_t begin, std::string &repl) {
      if (begin >= s.size() || !is_digit(s[begin])) {
        return 0;
      }
      // 前後緊接數字或點的不是獨立的 IPv4（版號、多一段的位址）。
      if (begin > 0 && (is_digit(s[begin - 1]) || s[begin - 1] == '.')) {
        return 0;
      }
      int oct[4];
      std::size_t third = 0;
      const auto end = parse_dotted_quad(s, begin, oct, third);
      if (end == std::string_view::npos || third == std::string_view::npos) {
        return 0;
      }
      if (end < s.size() && (is_digit(s[end]) || s[end] == '.')) {
        return 0;
      }
      if (oct[0] == 127 || (oct[0] == 0 && oct[1] == 0 && oct[2] == 0 && oct[3] == 0)) {
        repl.assign(s.data() + begin, end - begin);
        return end;
      }
      const bool mask = oct[0] == 10 || (oct[0] == 172 && oct[1] >= 16 && oct[1] <= 31) || (oct[0] == 192 && oct[1] == 168) || (oct[0] == 100 && oct[1] >= 64 && oct[1] <= 127) || (oct[0] == 169 && oct[1] == 254);
      if (mask) {
        repl.assign(s.data() + begin, third - begin);
        repl += "x.x";
        return end;
      }
      repl = "<ip>";
      return end;
    }

    // §REVIEW-1205 U075#1：從 at 起連續的空白與 Tab 的結尾（at 不是空白就回傳 at）。
    std::size_t skip_blanks(std::string_view text, std::size_t at) {
      while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) {
        ++at;
      }
      return at;
    }

    // §REVIEW-1205 U075#1：text[p]（一段空白之後的第一個字）是不是「識別字=」的開頭——也就是同一行的下一個
    // key=value 欄位從這裡開始。含空白的名稱（Living Room PC、John Doe）靠它找到結尾。
    // 呼叫端一段空白只問一次（先用 skip_blanks 跳到結尾）：每個空白各掃一次的話，很長的一段空白會是平方時間。
    bool field_starts_at(std::string_view text, std::size_t p) {
      if (p >= text.size() || !(is_alpha(text[p]) || text[p] == '_')) {
        return false;
      }
      while (p < text.size() && (is_alpha(text[p]) || is_digit(text[p]) || text[p] == '_')) {
        ++p;
      }
      return p < text.size() && text[p] == '=';
    }

    std::string redact_structural(std::string_view text) {
      std::string out;
      out.reserve(text.size());
      std::size_t query_at = std::string_view::npos;
      std::size_t query_end = 0;
      for (std::size_t i = 0; i < text.size();) {
        // §REVIEW-1224 S4v-2：網址的「使用者:密碼@」與「?」之後的部分（主機與路徑照舊往下走其他規則）
        if (i >= query_at) {
          if (i < query_end) {
            out += i == query_at ? "?<query>" : "<query>";
            i = query_end;
          }
          query_at = std::string_view::npos;
          continue;
        }
        if (text[i] == ':' && text.substr(i, 3) == "://") {
          const auto url = logdrop_mask::scan_url(text, i);
          out += "://";
          i += 3;
          if (url.userinfo_end > i) {
            out += "<redacted>@";
            i = url.userinfo_end;
          }
          if (url.query != std::string_view::npos && url.query + 1 < url.end) {
            query_at = url.query;
            query_end = url.end;
          }
          continue;
        }
        // §REVIEW-1224 S4v-2：憑證樣子的欄位（password=、Authorization:、--token …）
        {
          std::string masked;
          if (const auto end = logdrop_mask::match_credential(text, i, masked); end > i) {
            out += masked;
            i = end;
            continue;
          }
        }
        // §LOGDROP：長度算錯時若停在同一位元組，上傳會轉不完；這時留原字。
        const auto copy_one = [&]() {
          out.push_back(text[i]);
          ++i;
        };
        // 信箱先吃掉，避免裡面的數字被當成 IP。IPv6 在 IPv4 之前，映射位址才會整段遮掉。
        if (const auto end = match_email(text, i)) {
          if (end <= i) {
            copy_one();
            continue;
          }
          out += "<email>";
          i = end;
          continue;
        }
        bool keep = false;
        if (const auto end = match_ipv6(text, i, keep)) {
          if (end <= i) {
            copy_one();
            continue;
          }
          if (keep) {
            out.append(text.data() + i, end - i);
          } else {
            out += "<ipv6>";
          }
          i = end;
          continue;
        }
        // §LOGDROP-NAME（2026-11-27）：配對裝置名稱也會出現在 owner=／prior_owner= 欄位。名稱另外會加進祕密字，
        // 但不到 3 個字的名稱不能當祕密字（會把 log 裡所有同樣的兩個字母都遮掉），匿名 log 實測就這樣漏了。
        // 所以這兩個欄位的值不論長短一律換掉。
        // §REVIEW-1205 U075#1：原本只換到第一個空白，「Living Room PC」會留下「Room PC」（結構遮罩先跑，之後拿完整
        // 名稱當祕密字也對不上了）。改成換到行尾，或同一行的下一個「空白＋識別字=」欄位之前。
        {
          bool hit_key = false;
          // §REVIEW-1224 S4-3：account=／persona= 是舊版本切換 Steam 帳號時留下的欄位，一樣換掉
          for (const std::string_view key : {std::string_view {"prior_owner="}, std::string_view {"owner="}, std::string_view {"account="}, std::string_view {"persona="}}) {
            const bool boundary = i == 0 || !(std::isalnum(static_cast<unsigned char>(text[i - 1])) || text[i - 1] == '_');
            if (boundary && text.size() - i > key.size() && text.substr(i, key.size()) == key) {
              std::size_t end = i + key.size();
              while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
                if (text[end] == ' ' || text[end] == '\t') {
                  const auto after = skip_blanks(text, end);
                  if (field_starts_at(text, after)) {
                    break;
                  }
                  end = after;
                  continue;
                }
                ++end;
              }
              // 行尾的空白不算名稱的一部分
              while (end > i + key.size() && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
                --end;
              }
              out.append(key);
              if (end > i + key.size()) {
                out += "<name>";
              }
              i = end;
              hit_key = true;
              break;
            }
          }
          if (hit_key) {
            continue;
          }
          // 同一類、沒有「欄位=」寫法的兩行（也是舊版本留下的）
          constexpr std::string_view k_login = "Logging in as ";
          constexpr std::string_view k_ellipsis = "\xe2\x80\xa6";
          if (text[i] == 'L' && text.substr(i, k_login.size()) == k_login) {
            auto end = std::min(text.find('\n', i), text.size());
            if (const auto dots = text.find(k_ellipsis, i); dots < end) {
              end = dots;
            }
            out.append(k_login);
            out += "<name>";
            i = end;
            continue;
          }
          bool hit_id = false;
          for (const std::string_view key : {std::string_view {"ActiveUser \xe2\x86\x92 '"}, std::string_view {"(target="}}) {
            const auto digits = i + key.size();
            if (text[i] == key[0] && text.substr(i, key.size()) == key && digits < text.size() && std::isdigit(static_cast<unsigned char>(text[digits]))) {
              out.append(key);
              out += "<redacted>";
              for (i = digits; i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])); ++i) {
              }
              hit_id = true;
              break;
            }
          }
          if (hit_id) {
            continue;
          }
        }
        // §REVIEW-1127 web_sec #20：路徑裡的使用者名稱（C:\Users\<名稱>\…、/home/<名稱>/…）。服務以 SYSTEM 執行時
        // 祕密字拿不到實際登入的使用者，這類路徑（例如檔案傳輸的 target=）就原樣上傳；這裡不論名稱長短都換成 <user>。
        // §REVIEW-1205 U075#1：Windows 的使用者目錄名稱可以有空白（C:\Users\John Doe\…），原本遇到空白就停，「Doe」
        // 照樣上傳。Users 底下的名稱改成只在路徑分隔符號、引號、換行，或下一個「空白＋識別字=」欄位之前結束；
        // 緊接著空白的（"/Users/ "）不算有名稱。可能多遮同一行後面的幾個字，寧可多遮。/home/ 的名稱不會有空白，照舊。
        // Users 底下的名稱遇到檔名不能用的字元（: * ? < > |）也結束：允許空白之後，「C:\Users\john: Permission denied」
        // 會一路遮到行尾、錯誤說明就沒了（Qt 端的規則同樣在這些字元結束）。
        {
          bool hit_path = false;
          for (const std::string_view key : {std::string_view {"\\Users\\"}, std::string_view {"/Users/"}, std::string_view {"/home/"}}) {
            if (!ieq_at(text, i, key)) {
              continue;
            }
            const bool spaces_allowed = key != "/home/";
            std::size_t end = i + key.size();
            while (end < text.size() && text[end] != '\\' && text[end] != '/' && text[end] != '\n' && text[end] != '\r' && text[end] != '"' &&
                   text[end] != '\'') {
              if (text[end] == ' ' || text[end] == '\t') {
                if (!spaces_allowed || end == i + key.size()) {
                  break;
                }
                const auto after = skip_blanks(text, end);
                if (field_starts_at(text, after)) {
                  break;
                }
                end = after;
                continue;
              }
              if (spaces_allowed && (text[end] == ':' || text[end] == '*' || text[end] == '?' || text[end] == '<' || text[end] == '>' || text[end] == '|')) {
                break;
              }
              ++end;
            }
            // 名稱後面接著行尾或引號時，尾端的空白不算名稱
            while (end > i + key.size() && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
              --end;
            }
            if (end == i + key.size()) {
              break;  // 後面沒有名稱（例如 "/home/" 結尾），照原字處理
            }
            out.append(text.data() + i, key.size());
            out += "<user>";
            i = end;
            hit_path = true;
            break;
          }
          if (hit_path) {
            continue;
          }
        }
        std::string repl;
        if (const auto end = match_mac(text, i, repl)) {
          if (end <= i) {
            copy_one();
            continue;
          }
          out += repl;
          i = end;
          continue;
        }
        if (const auto end = match_ipv4(text, i, repl)) {
          if (end <= i) {
            copy_one();
            continue;
          }
          out += repl;
          i = end;
          continue;
        }
        copy_one();
      }
      return out;
    }

    // §STREAM-ID：32 字元集（不含 0／O／1／I）。電腦名稱當子字串時會把編號遮掉，這兩個位置要跳過。
    bool stream_id_char(unsigned char c) {
      if (c >= '2' && c <= '9') {
        return true;
      }
      return c >= 'A' && c <= 'Z' && c != 'I' && c != 'O';
    }

    bool stream_id_at(std::string_view text, std::size_t at, std::size_t line_end) {
      if (at + 12 > line_end) {
        return false;
      }
      for (std::size_t k = 0; k < 12; ++k) {
        if (!stream_id_char(static_cast<unsigned char>(text[at + k]))) {
          return false;
        }
      }
      return at + 12 == line_end || !stream_id_char(static_cast<unsigned char>(text[at + 12]));
    }

    // [VIPLE-STREAM-ID] 的 id=，以及檔頭 # streams: 的編號。半開區間，索引跟原文一致。
    std::vector<std::pair<std::size_t, std::size_t>> stream_id_spans(std::string_view text) {
      std::vector<std::pair<std::size_t, std::size_t>> spans;
      for (std::size_t i = 0; i < text.size();) {
        const auto eol = text.find('\n', i);
        const auto line_end = eol == std::string_view::npos ? text.size() : eol;
        const auto line = text.substr(i, line_end - i);
        if (line.find("[VIPLE-STREAM-ID]") != std::string_view::npos) {
          for (std::size_t p = 0; p < line.size();) {
            const auto at = line.find("id=", p);
            if (at == std::string_view::npos) {
              break;
            }
            if (stream_id_at(text, i + at + 3, line_end)) {
              spans.emplace_back(i + at + 3, i + at + 3 + 12);
            }
            p = at + 3;
          }
        } else if (line.size() >= 10 && line.substr(0, 10) == "# streams:") {
          std::size_t j = line.find(':');
          if (j != std::string_view::npos) {
            ++j;
            while (j < line.size()) {
              while (j < line.size() && (line[j] == ' ' || line[j] == ',')) {
                ++j;
              }
              if (stream_id_at(text, i + j, line_end)) {
                spans.emplace_back(i + j, i + j + 12);
              }
              while (j < line.size() && line[j] != ',' && line[j] != ' ') {
                ++j;
              }
            }
          }
        }
        if (eol == std::string_view::npos) {
          break;
        }
        i = eol + 1;
      }
      return spans;
    }

    bool span_overlaps(const std::vector<std::pair<std::size_t, std::size_t>> &spans, std::size_t begin, std::size_t end) {
      for (const auto &sp : spans) {
        if (begin < sp.second && end > sp.first) {
          return true;
        }
      }
      return false;
    }

    // §LOG-SHORT-NAME：六個字元以下的名稱只遮整詞。不然固定欄位名稱會從中間被挖掉，數據壞掉，還能反推出名稱是什麼。
    // 只看 ASCII 英數：中文、底線、標點都算詞界，寧可多遮。
    constexpr std::size_t kWholeWordSecret = 6;

    bool word_bounded(std::string_view text, std::size_t begin, std::size_t end) {
      const auto alnum = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
      };
      const bool left = begin == 0 || !(alnum(text[begin - 1]) && alnum(text[begin]));
      const bool right = end >= text.size() || !(alnum(text[end]) && alnum(text[end - 1]));
      return left && right;
    }

    // 位址先遮完再遮名稱：名稱若是位址的一段，先遮名稱會把 IP 拆開，剩下的就不再像位址。
    // 置換後的 <redacted> 不再掃描，避免祕密字本身出現在這個佔位字裡時一直長下去。
    std::string apply_secrets(std::string text, const std::vector<std::string> &extra_secrets) {
      bool any = false;
      for (const auto &secret : extra_secrets) {
        if (secret.size() >= 3) {
          any = true;
          break;
        }
      }
      if (!any || text.empty()) {
        return text;
      }
      std::string out;
      out.reserve(text.size());
      const std::string_view view = text;
      const auto protected_spans = stream_id_spans(view);
      for (std::size_t i = 0; i < view.size();) {
        std::size_t best = 0;
        for (const auto &secret : extra_secrets) {
          if (secret.size() < 3 || secret.size() <= best) {
            continue;
          }
          if (!ieq_at(view, i, secret)) {
            continue;
          }
          // §STREAM-ID：名稱若是編號的一段，這一段留著，編號才對得起來。
          if (span_overlaps(protected_spans, i, i + secret.size())) {
            continue;
          }
          if (secret.size() < kWholeWordSecret && !word_bounded(view, i, i + secret.size())) {
            continue;
          }
          best = secret.size();
        }
        if (best > 0) {
          out += "<redacted>";
          i += best;
        } else {
          out.push_back(view[i]);
          ++i;
        }
      }
      return out;
    }

    // 協定與網頁 maxlength 的「字」都是 UTF-16 code unit（Apps Script 的 String.length）。
    std::string clip_utf16_units(std::string_view text, std::size_t max_units) {
      std::size_t i = 0;
      std::size_t units = 0;
      while (i < text.size() && units < max_units) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::size_t len = 1;
        std::size_t add = 1;
        if ((c & 0x80) == 0) {
          len = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
          len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
          len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
          len = 4;
          add = 2;
        }
        if (units + add > max_units) {
          break;
        }
        i += len;
        units += add;
      }
      return std::string(text.substr(0, i));
    }

    void crlf_to_lf(std::string &s) {
      // 空字串的 data() 可能是空指標，memchr 不能收。
      if (s.empty()) {
        return;
      }
      const char *const base = s.data();
      const char *const end = base + s.size();
      const char *r = static_cast<const char *>(std::memchr(base, '\r', s.size()));
      if (!r) {
        return;
      }
      char *w = s.data() + (r - base);
      while (r < end) {
        const char *cr = static_cast<const char *>(std::memchr(r, '\r', static_cast<std::size_t>(end - r)));
        const char *const chunk_end = cr ? cr : end;
        const auto chunk = static_cast<std::size_t>(chunk_end - r);
        if (chunk && w != r) {
          std::memmove(w, r, chunk);
        }
        w += chunk;
        if (!cr) {
          break;
        }
        if (cr + 1 >= end || cr[1] != '\n') {
          *w++ = '\r';
        }
        r = cr + 1;
      }
      s.resize(static_cast<std::size_t>(w - s.data()));
    }

    struct tail_t {
      std::string text;
      std::uint64_t size = 0;
    };

    // 跟 getLogs 一樣：路徑是 config::sunshine.log_file，二進位讀檔尾，起點落在半行就丟到下一個換行。
    tail_t read_tail(const std::string &path, std::uint64_t max_bytes) {
      tail_t out;
      std::ifstream in {path, std::ios::binary};
      if (!in) {
        return out;
      }
      in.seekg(0, std::ios::end);
      if (!in) {
        return out;
      }
      const auto end_off = in.tellg();
      if (end_off <= 0) {
        return out;
      }
      out.size = static_cast<std::uint64_t>(end_off);
      std::uint64_t start = 0;
      if (out.size > max_bytes) {
        start = out.size - max_bytes;
      }
      out.text.resize(static_cast<std::size_t>(out.size - start));
      in.seekg(static_cast<std::streamoff>(start), std::ios::beg);
      in.read(out.text.data(), static_cast<std::streamsize>(out.text.size()));
      const auto got = in.gcount();
      out.text.resize(static_cast<std::size_t>(got > 0 ? got : 0));
      if (start > 0) {
        if (const auto nl = out.text.find('\n'); nl != std::string::npos) {
          out.text.erase(0, nl + 1);
        }
      }
      // Windows 的 log 在磁碟上是 CRLF；併成 LF 才跟網頁讀到的同一份，也不會被換行灌大。
      crlf_to_lf(out.text);
      return out;
    }

    // §LOGDROP-1127：只讀檔頭，給 `# summary:` 找開場的解析度／編碼／要求幀率。切在最後一個完整行。
    std::string read_head(const std::string &path, std::uint64_t max_bytes) {
      std::ifstream in {path, std::ios::binary};
      if (!in) {
        return {};
      }
      std::string text(static_cast<std::size_t>(max_bytes), '\0');
      in.read(text.data(), static_cast<std::streamsize>(text.size()));
      const auto got = in.gcount();
      text.resize(static_cast<std::size_t>(got > 0 ? got : 0));
      if (const auto nl = text.rfind('\n'); nl != std::string::npos && nl + 1 < text.size()) {
        text.resize(nl + 1);
      }
      crlf_to_lf(text);
      return text;
    }

    std::string keep_chars(std::string_view text, std::string_view allowed, std::size_t max) {
      return detail::keep_chars(text, allowed, max);
    }

    // 只留可見 ASCII；GPU 名稱可能是中文，逐位元組過濾會留下殘缺的 UTF-8，所以整段略過。
#ifdef _WIN32
    std::string printable_ascii(std::string_view text, std::size_t max) {
      std::string out;
      out.reserve(max < text.size() ? max : text.size());
      for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (u >= 0x20 && u < 0x7f && out.size() < max) {
          out.push_back(c);
        }
      }
      return out;
    }
#endif

    std::string format_one_decimal(double value) {
      char buf[32] {};
      std::snprintf(buf, sizeof(buf), "%.1f", value);
      return buf;
    }

    template <typename Fn>
    void for_each_line(std::string_view text, Fn &&fn) {
      std::size_t i = 0;
      while (i < text.size()) {
        const auto nl = text.find('\n', i);
        const auto end = nl == std::string_view::npos ? text.size() : nl;
        fn(text.substr(i, end - i));
        if (nl == std::string_view::npos) {
          break;
        }
        i = nl + 1;
      }
    }

    std::string_view next_token(std::string_view s, std::size_t &pos) {
      while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
        ++pos;
      }
      const std::size_t begin = pos;
      while (pos < s.size() && s[pos] != ' ' && s[pos] != '\t') {
        ++pos;
      }
      return s.substr(begin, pos - begin);
    }

    std::string take_until(std::string_view s, std::size_t begin, char stop) {
      if (begin >= s.size()) {
        return {};
      }
      const auto end = s.find(stop, begin);
      if (end == std::string_view::npos) {
        return {};
      }
      return std::string {s.substr(begin, end - begin)};
    }

    // §LOGDROP-1127：`# summary:` 的來源。head 給開場設定，body 給最近的取樣；欄位拿不到就留空，不輸出。
    struct summary_t {
      std::string res;
      std::string fps;
      std::string codec;
      std::string avg_fps;
      std::string loss;
      std::string audio;
      int sessions = 0;
      std::vector<detail::vr_compat_entry_t> vr_compat;
    };

    // 音訊狀態只在變化時送出；監控中的那一筆（status 0）在開場，所以檔頭與檔尾都要看。
    void scan_audio_status(std::string_view line, summary_t &s) {
      const auto p = line.find("sent audio status ");
      if (p == std::string_view::npos || p + 18 >= line.size()) {
        return;
      }
      switch (line[p + 18]) {
        case '0':
        case '2':
          s.audio = "ok";
          break;
        case '1':
          s.audio = "stalled";
          break;
        case '3':
          s.audio = "none";
          break;
        default:
          break;
      }
    }

    // 解析度、要求幀率、編碼只在開場與（重）建編碼器時出現；檔頭與檔尾都看，取較新的那一筆。
    void scan_setting_line(std::string_view line, summary_t &s) {
      constexpr auto npos = std::string_view::npos;
      if (const auto p = line.find("Desktop resolution ["); p != npos) {
        s.res = take_until(line, p + 20, ']');
      }
      if (const auto p = line.find("Requested frame rate ["); p != npos) {
        // 兩種寫法：`[60fps]` 與 `[60/1 exactly 60 fps]`、`[60000/1001, approx. 59.94 fps]`。後兩種要取 exactly／approx. 後面的數字，
        // 否則下游只留數字時會變成 60160（2026-11-28 外部報告的 `res=2560x1440@60160`）。
        std::string fps = take_until(line, p + 22, ']');
        for (const std::string_view key : {std::string_view {"exactly "}, std::string_view {"approx. "}}) {
          if (const auto k = fps.find(key); k != std::string::npos) {
            fps = fps.substr(k + key.size());
            break;
          }
        }
        if (const auto sp = fps.find(' '); sp != std::string::npos) {
          fps.resize(sp);
        }
        s.fps = fps;
      }
      // VR 場次的探測行同時帶 codec、解析度與幀率：`probe shape codec=hevc 3840x1080@60`。
      if (const auto p = line.find("probe shape codec="); p != npos) {
        std::size_t q = p + 18;
        const auto codec = next_token(line, q);
        const auto shape = next_token(line, q);
        if (!codec.empty()) {
          s.codec = std::string {codec};
        }
        if (const auto at = shape.find('@'); at != npos) {
          s.res = std::string {shape.substr(0, at)};
          s.fps = std::string {shape.substr(at + 1)};
        }
      }
      if (const auto p = line.find("Creating encoder ["); p != npos) {
        s.codec = take_until(line, p + 18, ']');
      }
    }

    void scan_summary_head(std::string_view head, summary_t &s) {
      for_each_line(head, [&](std::string_view line) {
        scan_audio_status(line, s);
        scan_setting_line(line, s);
      });
    }

    void scan_summary_body(std::string_view body, summary_t &s) {
      double bcast_sum = 0;
      int bcast_n = 0;
      double vrcap_sum = 0;
      int vrcap_n = 0;
      for_each_line(body, [&](std::string_view line) {
        constexpr auto npos = std::string_view::npos;
        if (line.find("CLIENT CONNECTED") != npos) {
          ++s.sessions;
        }
        if (line.find("[VIPLE-BCAST-RATE]") != npos) {
          const auto eq = line.find(" = ");
          const auto fps_at = eq == npos ? npos : line.find(" fps", eq);
          if (fps_at != npos) {
            const std::string num {line.substr(eq + 3, fps_at - (eq + 3))};
            char *end = nullptr;
            const double v = std::strtod(num.c_str(), &end);
            if (end != num.c_str() && end != nullptr && *end == '\0' && v > 0) {
              bcast_sum += v;
              ++bcast_n;
            }
          }
        }
        if (line.find("[VIPLE-VR-CAP] 10s:") != npos) {
          if (const auto p = line.find("copied="); p != npos) {
            std::size_t q = p + 7;
            const std::string num {next_token(line, q)};
            char *end = nullptr;
            const auto v = std::strtoul(num.c_str(), &end, 10);
            if (end != num.c_str() && end != nullptr && *end == '\0' && v > 0) {
              vrcap_sum += static_cast<double>(v) / 10.0;
              ++vrcap_n;
            }
          }
        }
        scan_setting_line(line, s);
        if (const auto p = line.find("deliv="); p != npos) {
          std::size_t q = p + 6;
          const std::string num {next_token(line, q)};
          char *end = nullptr;
          const double v = std::strtod(num.c_str(), &end);
          // 這個 token 會帶結尾的 '%'，所以只要求有解析到數字，不要求整段結束。
          if (end != num.c_str() && v > 0 && v <= 100.0) {
            s.loss = format_one_decimal(100.0 - v) + "%";
          }
        }
        if (const auto p = line.find("sent audio status "); p != npos && p + 18 < line.size()) {
          scan_audio_status(line, s);
        }
        detail::scan_vr_compat_line(line, s.vr_compat);
      });
      if (bcast_n > 0) {
        s.avg_fps = format_one_decimal(bcast_sum / bcast_n);
      } else if (vrcap_n > 0) {
        s.avg_fps = format_one_decimal(vrcap_sum / vrcap_n);
      }
    }

    std::string build_summary(const summary_t &s, bool session_end) {
      std::string out;
      const auto add = [&](std::string_view key, const std::string &value) {
        if (value.empty()) {
          return;
        }
        if (!out.empty()) {
          out.push_back(' ');
        }
        out.append(key);
        out.push_back('=');
        out += value;
      };
      if (session_end) {
        // 串流結束一定有一場；檔尾被截掉、看不到 `CLIENT CONNECTED` 時就寫 1。
        add("sessions", s.sessions > 0 ? std::to_string(s.sessions) : "1");
      } else if (s.sessions > 0) {
        add("sessions", std::to_string(s.sessions));
      }
      std::string res = keep_chars(s.res, "0123456789x", 16);
      const auto fps = keep_chars(s.fps, "0123456789.", 8);
      if (!res.empty() && !fps.empty()) {
        res += "@" + fps;
      }
      add("res", res);
      add("codec", keep_chars(s.codec, "abcdefghijklmnopqrstuvwxyz0123456789_-", 32));
      add("avgFps", s.avg_fps);
      add("loss", s.loss);
      add("audio", s.audio);
      add("vrCompat", detail::build_vr_compat_summary(s.vr_compat));
      return out;
    }

    // §STREAM-ID：遮完之後才掃 [VIPLE-STREAM-ID]，把編號寫進檔頭。本文才算數，已有的 `# streams:` 換掉。
    // 沒有合格編號就不加這一行。`-` 與字元集外的都不算。最多 32 個，依出現順序、不重複。
    std::string with_streams_line(std::string text) {
      if (text.empty()) {
        return {};
      }
      const bool trailing_nl = text.back() == '\n';
      std::vector<std::string> rows;
      for (std::size_t i = 0; i < text.size();) {
        const auto eol = text.find('\n', i);
        const auto end = eol == std::string::npos ? text.size() : eol;
        std::string_view raw = std::string_view {text}.substr(i, end - i);
        if (!raw.empty() && raw.back() == '\r') {
          raw.remove_suffix(1);
        }
        rows.emplace_back(raw);
        if (eol == std::string::npos) {
          break;
        }
        i = eol + 1;
        if (i == text.size()) {
          break;
        }
      }

      std::vector<std::string> ids;
      auto remember = [&](std::string_view id) {
        if (ids.size() >= 32 || id.size() != 12) {
          return;
        }
        for (const char c : id) {
          if (!stream_id_char(static_cast<unsigned char>(c))) {
            return;
          }
        }
        for (const auto &existing : ids) {
          if (existing == id) {
            return;
          }
        }
        ids.emplace_back(id);
      };
      for (const auto &row : rows) {
        if (row.find("[VIPLE-STREAM-ID]") == std::string::npos) {
          continue;
        }
        for (std::size_t p = 0; p < row.size();) {
          const auto at = row.find("id=", p);
          if (at == std::string::npos) {
            break;
          }
          if (stream_id_at(row, at + 3, row.size())) {
            remember(std::string_view {row}.substr(at + 3, 12));
          }
          p = at + 3;
        }
      }

      auto starts = [](const std::string &row, std::string_view prefix) {
        return row.size() >= prefix.size() && std::string_view {row}.substr(0, prefix.size()) == prefix;
      };
      std::vector<std::string> kept;
      int header_end = 0;
      bool in_header = true;
      bool dropped = false;
      for (const auto &row : rows) {
        if (in_header && starts(row, "# streams:")) {
          dropped = true;
          continue;
        }
        if (in_header && (starts(row, "# summary:") || starts(row, "# exit:") || starts(row, "# content-version:") || starts(row, "# retry:"))) {
          kept.push_back(row);
          header_end = static_cast<int>(kept.size());
          continue;
        }
        in_header = false;
        kept.push_back(row);
      }
      if (ids.empty() && !dropped) {
        return text;
      }
      if (!ids.empty()) {
        std::string line = "# streams: ";
        for (std::size_t n = 0; n < ids.size(); ++n) {
          if (n != 0) {
            line.push_back(',');
          }
          line += ids[n];
        }
        kept.insert(kept.begin() + header_end, std::move(line));
      }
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

    // §LOGDROP-1127：`# summary:` 與 `# exit:` 加在 payload 最前面，再跟本文一起遮。
    // 兩行都只由數字、固定代碼與檔名組成，不會帶進 log 裡的自由文字。
    // LD-005：啟動版本行的開頭（main.cpp 與輪替新檔的第一行都是這個格式）
    std::string start_tag() {
      return std::string {PROJECT_NAME} + " version: ";
    }

    // 版號只留數字與點，避免自訂版本字串把檔頭弄亂
    std::string clean_version(std::string_view v) {
      std::string out;
      for (const char c : v) {
        if ((c >= '0' && c <= '9') || c == '.') {
          out.push_back(c);
        } else {
          break;
        }
        if (out.size() >= 32) {
          break;
        }
      }
      return out;
    }

    // content_version 空的時候從本文自己找（最後一個啟動版本行，再不然檔頭第一個）。exit_extra 接在 `# exit:` 後面。
    std::string decorate_payload(std::string text, const std::vector<std::string> &secrets,
                                 std::string_view trigger, std::string_view head,
                                 std::string_view content_version = {}, std::string_view exit_extra = {}) {
      summary_t summary;
      scan_summary_head(head, summary);
      scan_summary_body(text, summary);
      std::string prefix;
      const auto line = build_summary(summary, trigger == "session-end");
      if (!line.empty()) {
        prefix += "# summary: ";
        prefix += line;
        prefix.push_back('\n');
      }
      if (logdrop_exitkind::sends_previous(trigger)) {
        // §LOGDROP-1127：標記檔只代表「上次沒正常結束」，不等於程式當掉（停服務、被砍都會留下）。
        // 收件端仍收到 trigger=crash，這裡把實際判讀寫清楚。收尾執行緒沒 join 完是停服務的常見樣態，
        // 另外標出來，避免又像 GGNXV8 那樣被當成真當機。
        // §LOGFIX-1215 LD-005：啟動階段中斷、分不出原因的那一類用另一個開頭字（startup-interrupted），收件端不算進當機。
        prefix += "# exit: ";
        prefix += logdrop_exitkind::exit_word(trigger);
        if (!exit_extra.empty()) {
          prefix.push_back(' ');
          prefix += exit_extra;
        }
        if (text.find("session_monitor_join_thread_future reached timeout") != std::string::npos) {
          prefix += " detail=join-timeout";
        }
        prefix.push_back('\n');
      }
      // LD-005（2026-11-30）：檔頭的 app_version 是「現在」的版本；上一輪的 log 可能是更舊的版本。
      // 另外標出這份內容是哪一版寫的，收件端的分析優先採用這一欄。
      {
        const auto tag = start_tag();
        const auto version = clean_version(content_version.empty() ?
                                             logdrop_prevlog::run_version(logdrop_prevlog::last_run(text, tag), head, tag) :
                                             std::string {content_version});
        if (!version.empty()) {
          prefix += "# content-version: ";
          prefix += version;
          prefix.push_back('\n');
        }
      }
      if (!prefix.empty()) {
        prefix += text;
        text = std::move(prefix);
      }
      return redact(text, secrets);
    }

    // 分隔行不在檔裡時，整段就是這次行程。有多行時取最後一次之後，前面的是更早的行程。
    std::string after_last_run(std::string text) {
      const auto pos = text.rfind(kRunSeparator);
      if (pos == std::string::npos) {
        return text;
      }
      return text.substr(pos + kRunSeparator.size());
    }

    // LD-005：異常結束要送的那一輪。text／head 是檔案內容，run 指向 text 裡要上傳的那一段。
    struct prev_selection {
      std::string text0;
      std::string head0;
      std::string text1;
      std::string head1;
      logdrop_prevlog::choice_t choice;
      std::string hash;  ///< 要上傳那一段的雜湊（去重用）
    };

    std::int64_t mtime_ticks(const std::string &path) {
      std::error_code ec;
      const auto t = std::filesystem::last_write_time(std::filesystem::path {path}, ec);
      if (ec) {
        return 0;
      }
      return static_cast<std::int64_t>(t.time_since_epoch().count());
    }

    // 輪替規則見 logdrop_prevlog.h：上一輪在 `.0`（很短的一輪）或 `.1`，看哪個比較新；再用內容與標記核對。
    prev_selection select_previous(const std::string &log_path) {
      prev_selection sel;
      if (log_path.empty()) {
        sel.choice.reason = "missing";
        return sel;
      }
      const std::string p0 = log_path + ".0";
      const std::string p1 = log_path + ".1";
      sel.text0 = read_tail(p0, kCurrentTailBytes).text;
      sel.text1 = read_tail(p1, kCurrentTailBytes).text;
      if (!sel.text0.empty()) {
        sel.head0 = read_head(p0, kSummaryHeadBytes);
      }
      if (!sel.text1.empty()) {
        sel.head1 = read_head(p1, kSummaryHeadBytes);
      }
      logdrop_prevlog::candidate_t c0;
      c0.present = !sel.text0.empty();
      c0.mtime = c0.present ? mtime_ticks(p0) : 0;
      c0.text = sel.text0;
      c0.head = sel.head0;
      logdrop_prevlog::candidate_t c1;
      c1.present = !sel.text1.empty();
      c1.mtime = c1.present ? mtime_ticks(p1) : 0;
      c1.text = sel.text1;
      c1.head = sel.head1;
      const auto current_head = read_head(log_path, 4096);
      logdrop_prevlog::marker_t marker;
      {
        std::lock_guard lock {g_marker_mu};
        marker = g_prev_marker;
      }
      sel.choice = logdrop_prevlog::choose_previous(c0, c1, logdrop_prevlog::first_stamp(current_head), marker, start_tag());
      if (sel.choice.ok) {
        sel.hash = logdrop_prevlog::hex64(logdrop_prevlog::fnv1a64(sel.choice.run));
      }
      return sel;
    }

    // §LOGFIX-1215 LD-005：上一輪是哪一種結束。判定本身在 logdrop_exitkind.h（純函式），這裡只把素材湊齊。
    struct exit_facts {
      logdrop_exitkind::verdict_t verdict;
      logdrop_prevlog::marker_t marker;
      bool startup_like = false;  ///< 啟動還沒完成（phase=startup，或 stopping 且 how 帶 in-startup）
      bool svc_match = false;  ///< 包裝程式的記錄對得上留下標記的行程
      std::string svc;  ///< 包裝程式的記錄（對得上才有）
      std::string stage;  ///< 上一輪 log 走到啟動的哪一步
      std::int64_t ran_s = -1;  ///< 上一輪啟動到最後一行 log
      std::int64_t gap_s = -1;  ///< 上一輪最後一行 log 到這次啟動
    };

    exit_facts exit_facts_of(const prev_selection &sel, const std::string &log_path) {
      exit_facts f;
      logdrop_exitkind::svc_record_t svc;
      {
        std::lock_guard lock {g_marker_mu};
        f.marker = g_prev_marker;
        svc = g_prev_svc;
      }
      const auto last = logdrop_prevlog::stamp_seconds(logdrop_prevlog::last_stamp(sel.choice.run));
      auto begin = logdrop_prevlog::stamp_seconds(f.marker.start);
      if (!begin) {
        begin = logdrop_prevlog::stamp_seconds(logdrop_prevlog::first_stamp(sel.choice.run));
      }
      if (last && begin && *last >= *begin) {
        f.ran_s = *last - *begin;
      }
      const auto now_start = logdrop_prevlog::stamp_seconds(logdrop_prevlog::first_stamp(read_head(log_path, 4096)));
      if (last && now_start && *now_start >= *last) {
        f.gap_s = *now_start - *last;
      }
      f.stage = logdrop_exitkind::startup_stage(sel.choice.run);
      logdrop_exitkind::input_t in;
      in.phase = f.marker.phase;
      in.how = f.marker.how;
      in.marker_pid = f.marker.pid;
      in.svc = &svc;
      in.ran_s = f.ran_s;
      in.stop_in_log = logdrop_exitkind::log_has_stop_request(sel.choice.run);
      in.forced_in_log = logdrop_exitkind::log_has_forced_shutdown(sel.choice.run);
      in.http_init_failed_in_log = logdrop_exitkind::log_has_http_init_failed(sel.choice.run);
      f.verdict = logdrop_exitkind::classify(in);
      f.startup_like = f.marker.phase == "startup" ||
                       (f.marker.phase == "stopping" && logdrop_exitkind::how_has(f.marker.how, logdrop_exitkind::kHowInStartup));
      f.svc_match = logdrop_exitkind::svc_matches(in);
      if (f.svc_match) {
        f.svc = logdrop_exitkind::svc_text(svc);
      }
      return f;
    }

    // `# exit:` 後面的判讀：標記記到的階段、途徑，以及上傳的是哪個檔。
    // §LOGFIX-1215 LD-005：啟動沒完成的再接判定依據、走到哪一步、啟動後幾秒、離這次啟動幾秒；有包裝程式的記錄就附上。
    std::string exit_detail(const prev_selection &sel, const exit_facts &f) {
      const auto &marker = f.marker;
      std::string out = "phase=" + (marker.phase.empty() ? std::string {"unknown"} : marker.phase);
      if (!marker.how.empty()) {
        out += " how=" + marker.how;
      }
      out += " log=";
      out += logdrop_prevlog::source_name(sel.choice.source);
      if (f.startup_like) {
        out += " cause=" + f.verdict.cause;
        out += " stage=" + f.stage;
        out += " ran_s=" + std::to_string(f.ran_s);
        out += " gap_s=" + std::to_string(f.gap_s);
      }
      if (!f.svc.empty()) {
        out += " svc=" + f.svc;
      }
      return out;
    }

    // crash_hash：prefer_previous 時填入要上傳那一段的雜湊；選不到上一輪時回空字串（呼叫端不要送）
    std::string build_payload(const std::string &log_path, const std::vector<std::string> &secrets, bool prefer_previous, std::string_view trigger,
                              std::string *crash_hash = nullptr) {
      // 空路徑再接 ".1" 會去開工作目錄裡名為 .1 的檔，那不是上一輪 log。
      if (log_path.empty()) {
        return {};
      }
      if (prefer_previous) {
        // LD-005（2026-11-30）：以前只讀 `.1`。上一輪很短時它被接在 `.0` 後面，`.1` 是更早、通常是正常結束的那一輪
        // （實例 9K535F：標 2.0.318，內容是 11-26 的 2.0.285）。改成依輪替規則選，核對不過就不送。
        // 只送那一輪（`.0` 的最後一個行程段）：前面幾段是更早的短輪，之前的啟動已經判斷過。
        auto sel = select_previous(log_path);
        if (!sel.choice.ok) {
          BOOST_LOG(info) << "[VIPLE-LOGDROP] previous log unusable reason=" << sel.choice.reason
                          << " log=" << logdrop_prevlog::source_name(sel.choice.source);
          return {};
        }
        if (crash_hash != nullptr) {
          *crash_hash = sel.hash;
        }
        const auto &head = sel.choice.source == logdrop_prevlog::source_e::old0 ? sel.head0 : sel.head1;
        // 檔頭只在這一段就是整個檔時才拿來找摘要（`.0` 前面的短輪不屬於這一輪）
        const bool whole = sel.choice.run.size() == (sel.choice.source == logdrop_prevlog::source_e::old0 ? sel.text0.size() : sel.text1.size());
        return with_streams_line(decorate_payload(std::string {sel.choice.run}, secrets, trigger,
                                                  whole ? std::string_view {head} : std::string_view {},
                                                  sel.choice.version, exit_detail(sel, exit_facts_of(sel, log_path))));
      }
      auto current = read_tail(log_path, kCurrentTailBytes);
      if (trigger == "session-end") {
        // §LOGDROP-HDR（2026-11-26）：串流結束只送這次行程。不再把 .1 接在前面，否則每一場都把已送過的上一輪再送一次。
        // §LOGDROP-1127：只讀最後 512 KB；上面的推理仍成立（分隔行不在尾端時，整段尾端本來就屬於這次行程）。
        auto tail = read_tail(log_path, kSessionEndTailBytes);
        return with_streams_line(decorate_payload(after_last_run(std::move(tail.text)), secrets, trigger, read_head(log_path, kSummaryHeadBytes)));
      }
      // §LOGDROP-HDR（2026-11-26）：手動上傳維持現狀。目前檔很小就接上一輪，讓按按鈕的人一次看到前後文。
      std::string previous;
      if (current.size < kSmallCurrentBytes) {
        auto prev = read_tail(log_path + ".1", kPreviousTailBytes);
        if (!prev.text.empty()) {
          previous = redact(prev.text, secrets);
        }
      }
      std::string cur = decorate_payload(std::move(current.text), secrets, trigger, read_head(log_path, kSummaryHeadBytes));
      if (previous.empty()) {
        return with_streams_line(std::move(cur));
      }
      if (previous.back() != '\n') {
        previous.push_back('\n');
      }
      previous += kRunSeparator;
      previous += cur;
      // §STREAM-ID：兩段都已經遮過。編號從接起來的本文抽出，檔頭只留一行。
      return with_streams_line(std::move(previous));
    }

    void add_secret(std::vector<std::string> &out, std::string value) {
      if (value.size() < 3) {
        return;
      }
      for (const auto &existing : out) {
        if (existing.size() == value.size() && ieq_at(existing, 0, value)) {
          return;
        }
      }
      out.push_back(std::move(value));
    }

    std::vector<std::string> collect_secrets() {
      std::vector<std::string> secrets;
      add_secret(secrets, config::nvhttp.sunshine_name);
      // platf::get_host_name() 失敗會回 Sunshine／VipleStream，拿去當祕密字會把產品名稱全部遮掉。
      try {
        add_secret(secrets, boost::asio::ip::host_name());
      } catch (...) {
      }
#ifdef _WIN32
      // §REVIEW-1127 web_sec #20：服務以 LocalSystem 執行時 USERNAME 是 SYSTEM 或「電腦名稱$」，不是登入的使用者；
      // 拿 SYSTEM 當祕密字還會把 log 裡所有 system（system_tray…）都遮掉。這兩種跳過，
      // 改從 WTS 取目前各工作階段（主控台與遠端桌面）的登入使用者名稱。
      if (const char *user = std::getenv("USERNAME"); user != nullptr && user[0] != '\0') {
        const std::string_view u {user};
        if (!(u.size() == 6 && ieq_at(u, 0, "SYSTEM")) && u.back() != '$') {
          add_secret(secrets, user);
        }
      }
      {
        PWTS_SESSION_INFOW sessions = nullptr;
        DWORD count = 0;
        if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count) && sessions) {
          for (DWORD k = 0; k < count; ++k) {
            LPWSTR raw = nullptr;
            DWORD bytes = 0;
            if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessions[k].SessionId, WTSUserName, &raw, &bytes) && raw) {
              if (raw[0] != L'\0') {
                std::string name = utf_utils::to_utf8(std::wstring {raw});
                if (!(name.size() == 6 && ieq_at(name, 0, "SYSTEM")) && !name.empty() && name.back() != '$') {
                  add_secret(secrets, std::move(name));
                }
              }
              WTSFreeMemory(raw);
            }
          }
          WTSFreeMemory(sessions);
        }
      }
#else
      if (const char *user = std::getenv("USER"); user != nullptr && user[0] != '\0') {
        add_secret(secrets, user);
      }
#endif
      // 公開的 get_all_clients() 已有名稱；讀不到就略過，不要為了這個改 nvhttp 的介面。
      try {
        const auto clients = nvhttp::get_all_clients();
        if (clients.is_array()) {
          for (const auto &client : clients) {
            if (!client.is_object()) {
              continue;
            }
            const auto it = client.find("name");
            if (it != client.end() && it->is_string()) {
              add_secret(secrets, it->get<std::string>());
            }
          }
        }
      } catch (...) {
      }
      return secrets;
    }

#ifdef _WIN32
    // §LOGDROP-1127：RtlGetVersion 在 ntdll，專案沒有現成包裝；用 GetProcAddress 取，不新增連結相依。
    std::string windows_os_string() {
      using rtl_get_version_t = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
      rtl_get_version_t rtl = nullptr;
      const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      if (ntdll != nullptr) {
        *reinterpret_cast<FARPROC *>(&rtl) = GetProcAddress(ntdll, "RtlGetVersion");
      }
      RTL_OSVERSIONINFOW info {};
      info.dwOSVersionInfoSize = static_cast<ULONG>(sizeof(info));
      if (rtl == nullptr || rtl(&info) != 0) {
        return "Windows";
      }
      const auto build = static_cast<unsigned long>(info.dwBuildNumber);
      if (info.dwMajorVersion == 10 && build >= 22000) {
        return "Windows 11 (build " + std::to_string(build) + ")";
      }
      return "Windows " + std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion)
             + " (build " + std::to_string(build) + ")";
    }

    // 第一張非軟體轉接器就是主要 GPU。驅動版本是 UMD 版本（例如 32.0.15.6094）；拿不到就只寫型號。
    std::string windows_gpu_string() {
      IDXGIFactory1 *factory = nullptr;
      if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) || factory == nullptr) {
        return {};
      }
      std::string out;
      for (UINT i = 0; i < 16; ++i) {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) != S_OK || adapter == nullptr) {
          break;
        }
        DXGI_ADAPTER_DESC1 desc {};
        const bool software = SUCCEEDED(adapter->GetDesc1(&desc))
                              && (desc.Flags & static_cast<UINT>(DXGI_ADAPTER_FLAG_SOFTWARE)) != 0;
        if (!software) {
          out = printable_ascii(utf_utils::to_utf8(std::wstring {desc.Description}), 96);
          LARGE_INTEGER umd {};
          if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)) && umd.QuadPart != 0) {
            char version[48] {};
            std::snprintf(version, sizeof(version), "%u.%u.%u.%u",
                          static_cast<unsigned>(HIWORD(umd.HighPart)),
                          static_cast<unsigned>(LOWORD(umd.HighPart)),
                          static_cast<unsigned>(HIWORD(umd.LowPart)),
                          static_cast<unsigned>(LOWORD(umd.LowPart)));
            if (!out.empty()) {
              out += " / ";
            }
            out += version;
          }
          adapter->Release();
          break;
        }
        adapter->Release();
      }
      factory->Release();
      return out;
    }
#else
    std::string trim_ws(std::string s) {
      while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
      }
      std::size_t i = 0;
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
      }
      if (i > 0) {
        s.erase(0, i);
      }
      return s;
    }

    std::string linux_device_string() {
      std::string pretty;
      if (std::ifstream in {"/etc/os-release"}; in) {
        std::string line;
        while (std::getline(in, line)) {
          constexpr std::string_view key = "PRETTY_NAME=";
          if (line.rfind(key, 0) == 0) {
            pretty = line.substr(key.size());
            if (pretty.size() >= 2 && pretty.front() == '"' && pretty.back() == '"') {
              pretty = pretty.substr(1, pretty.size() - 2);
            }
            break;
          }
        }
      }
      std::string kernel;
      utsname info {};
      if (uname(&info) == 0) {
        kernel = std::string(info.sysname) + " " + info.release;
      }
      std::string out = pretty.empty() ? kernel : pretty + " / " + kernel;
      // NVIDIA 專有驅動的版本檔；其他廠牌沒有這個檔就略過。
      if (std::ifstream in {"/sys/module/nvidia/version"}; in) {
        std::string version;
        std::getline(in, version);
        version = trim_ws(std::move(version));
        if (!version.empty()) {
          out += " / nvidia " + keep_chars(version, "0123456789.", 24);
        }
      }
      return out;
    }
#endif

    std::string device_string() {
#ifdef _WIN32
      std::string out = windows_os_string();
      const auto gpu = windows_gpu_string();
      if (!gpu.empty()) {
        out += " / ";
        out += gpu;
      }
      return clip_utf16_units(out, kDeviceChars);
#else
      return clip_utf16_units(linux_device_string(), kDeviceChars);
#endif
    }

    std::string app_version_string() {
      // 協定上限 64。正常版本很短；裁掉是為了自訂版本字串也不會被收件端拒掉。
      std::string ver {PROJECT_VERSION};
      if (ver.size() > 64) {
        ver.resize(64);
      }
      return ver;
    }

    struct response_buf {
      std::string body;
      bool overflow = false;
    };

    std::size_t curl_write(char *ptr, std::size_t size, std::size_t nmemb, void *userdata) {
      auto *buf = static_cast<response_buf *>(userdata);
      if (size != 0 && nmemb > (std::numeric_limits<std::size_t>::max)() / size) {
        buf->overflow = true;
        return 0;
      }
      const auto n = size * nmemb;
      if (buf->body.size() + n > kResponseCap) {
        buf->overflow = true;
        return 0;
      }
      buf->body.append(ptr, n);
      return n;
    }

    result_t parse_response(const std::string &body) {
      nlohmann::json parsed;
      try {
        parsed = nlohmann::json::parse(body);
      } catch (...) {
        return {false, {}, "bad_response"};
      }
      if (!parsed.is_object() || !parsed.contains("ok") || !parsed["ok"].is_boolean()) {
        return {false, {}, "bad_response"};
      }
      if (parsed["ok"].get<bool>()) {
        if (!parsed.contains("code") || !parsed["code"].is_string()) {
          return {false, {}, "bad_response"};
        }
        auto code = parsed["code"].get<std::string>();
        if (code.empty()) {
          return {false, {}, "bad_response"};
        }
        return {true, std::move(code), {}};
      }
      if (!parsed.contains("error") || !parsed["error"].is_string()) {
        return {false, {}, "bad_response"};
      }
      auto error = parsed["error"].get<std::string>();
      if (error.empty()) {
        return {false, {}, "bad_response"};
      }
      return {false, {}, std::move(error)};
    }

    std::string clip_log_text(std::string_view text) {
      constexpr std::size_t kMax = 200;
      if (text.size() <= kMax) {
        return std::string {text};
      }
      return std::string {text.substr(0, kMax)};
    }

    bool valid_trigger(std::string_view trigger) {
      if (trigger.empty() || trigger.size() > 32) {
        return false;
      }
      for (const char c : trigger) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
          return false;
        }
      }
      return true;
    }

    std::string log_trigger(std::string_view trigger) {
      if (valid_trigger(trigger)) {
        return std::string {trigger};
      }
      return "invalid";
    }

    void log_result(const result_t &result, std::size_t sent, bool have_curl, CURLcode rc, std::string_view trigger) {
      if (result.ok) {
        BOOST_LOG(info) << "[VIPLE-LOGDROP] uploaded code=" << result.code << " bytes=" << sent << " trigger=" << log_trigger(trigger);
        return;
      }
      if (have_curl && rc != CURLE_OK) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] upload failed: " << clip_log_text(result.error) << " (" << curl_easy_strerror(rc) << ")";
        return;
      }
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] upload failed: " << clip_log_text(result.error);
    }

    struct curl_cleanup {
      CURL *curl = nullptr;
      curl_slist *headers = nullptr;

      curl_cleanup() = default;
      curl_cleanup(const curl_cleanup &) = delete;
      curl_cleanup &operator=(const curl_cleanup &) = delete;

      ~curl_cleanup() {
        if (headers) {
          curl_slist_free_all(headers);
        }
        if (curl) {
          curl_easy_cleanup(curl);
        }
      }
    };

    // 跟 self_update 的 curl_common 一樣：TLS 1.2；Windows 的 MSYS2 curl 沒有 CA bundle，改用系統憑證存放區。
    void set_tls(CURL *curl) {
      curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
      curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
      // 這個行程還有別的執行緒，不能讓 curl 用訊號做逾時。
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#ifdef _WIN32
      curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
      // 上傳用的 handle 只在 set_tls() 設 TLS。靜態 curl 改指到這台機器的 CA bundle。
      platf::apply_portable_ca_info(curl);
#endif
    }

    constexpr std::string_view kInstallAlphabet = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    constexpr int kSessionEndDelaySec = 5;
    constexpr int kCrashDelaySec = 30;
    // 測試者要能在一兩場之內看到報告；收件端另有每個安裝每日 20 份的上限，所以 client 端不必卡到 6 小時。
    constexpr int kMaxAutoPerDay = 8;
    constexpr std::chrono::minutes kTriggerGap {10};

    std::atomic<bool> g_shutdown {false};
    // 故意不解構：重試執行緒是 detach 的，行程從別的路徑結束時可能還在等，解構有人在等的條件變數會卡住
    std::mutex &g_shutdown_mu = *new std::mutex;
    std::condition_variable &g_shutdown_cv = *new std::condition_variable;
    std::atomic<bool> g_unclean {false};

    std::mutex g_id_mu;
    std::string g_install_id;

    std::mutex g_state_mu;
    std::string g_last_code;
    std::string g_last_time;

    std::mutex g_throttle_mu;
    std::vector<std::chrono::steady_clock::time_point> g_attempts;
    std::map<std::string, std::chrono::steady_clock::time_point> g_last_trigger;

    // spool 目錄的認領與淘汰。不要在持有這把鎖時再等 g_upload_mutex，反過來也不要。
    std::mutex g_spool_mu;
    std::atomic<bool> g_flush_running {false};
    std::once_flag g_retry_once;

    std::mutex g_mode_mu;
    std::string g_mode;
    bool g_mode_loaded = false;

    std::filesystem::path config_dir() {
      // sunshine_state.json 可能被指到別的目錄；匿名 ID 與執行中標記要跟它放一起。
      const std::filesystem::path state {config::nvhttp.file_state};
      if (!state.empty()) {
        const auto dir = state.parent_path();
        if (!dir.empty()) {
          return dir;
        }
      }
      return platf::appdata();
    }

    bool valid_install_id(std::string_view id) {
      return id.size() == 8 && id.find_first_not_of(kInstallAlphabet) == std::string_view::npos;
    }

    std::string trim_line(std::string s) {
      while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
      }
      std::size_t i = 0;
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
      }
      if (i > 0) {
        s.erase(0, i);
      }
      return s;
    }

    std::string utc_now() {
      const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      std::tm tm {};
#ifdef _WIN32
      if (gmtime_s(&tm, &now) != 0) {
        return {};
      }
#else
      if (gmtime_r(&now, &tm) == nullptr) {
        return {};
      }
#endif
      char buf[32] {};
      if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        return {};
      }
      return buf;
    }

    void remember_success(const std::string &code) {
      std::lock_guard lock {g_state_mu};
      g_last_code = code;
      g_last_time = utc_now();
    }

    std::string current_mode() {
      std::lock_guard lock {g_mode_mu};
      if (!g_mode_loaded) {
        const auto &raw = config::sunshine.log_upload;
        if (raw == "enabled" || raw == "disabled" || raw == "ask") {
          g_mode = raw;
        } else {
          g_mode = "ask";
        }
        g_mode_loaded = true;
      }
      return g_mode;
    }

    bool known_mode(std::string_view mode) {
      return mode == "ask" || mode == "enabled" || mode == "disabled";
    }

    bool is_log_upload_line(std::string_view line) {
      std::size_t i = 0;
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
      }
      constexpr std::string_view kKey = "log_upload";
      if (line.substr(i).size() < kKey.size() || line.substr(i, kKey.size()) != kKey) {
        return false;
      }
      i += kKey.size();
      while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
      }
      return i < line.size() && line[i] == '=';
    }

    std::string rewrite_mode(std::string_view content, std::string_view mode) {
      std::string out;
      out.reserve(content.size() + 32);
      bool replaced = false;
      std::size_t i = 0;
      while (i < content.size()) {
        const auto eol = content.find('\n', i);
        const auto line_end = eol == std::string_view::npos ? content.size() : eol + 1;
        const auto line = content.substr(i, line_end - i);
        auto core = line;
        if (!core.empty() && core.back() == '\n') {
          core.remove_suffix(1);
        }
        if (!core.empty() && core.back() == '\r') {
          core.remove_suffix(1);
        }
        if (is_log_upload_line(core)) {
          // 同一鍵寫了兩次時，解析器只留第一次。後面的重複要拿掉，不然下次啟動又讀回舊值。
          if (!replaced) {
            out += "log_upload = ";
            out.append(mode);
            out.push_back('\n');
            replaced = true;
          }
        } else {
          out.append(line);
        }
        i = line_end;
      }
      if (!replaced) {
        if (!out.empty() && out.back() != '\n') {
          out.push_back('\n');
        }
        out += "log_upload = ";
        out.append(mode);
        out.push_back('\n');
      }
      return out;
    }

    bool write_mode_file(std::string_view mode) {
      const std::filesystem::path path {config::sunshine.config_file};
      if (path.empty()) {
        return false;
      }
      std::error_code ec;
      if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
      }
      std::string content;
      {
        std::ifstream in {path, std::ios::binary};
        if (in) {
          in.seekg(0, std::ios::end);
          const auto n = in.tellg();
          if (n > 0) {
            content.resize(static_cast<std::size_t>(n));
            in.seekg(0, std::ios::beg);
            in.read(content.data(), static_cast<std::streamsize>(content.size()));
            const auto got = in.gcount();
            content.resize(static_cast<std::size_t>(got > 0 ? got : 0));
          }
        }
      }
      const auto rewritten = rewrite_mode(content, mode);
      // 先寫暫存再覆蓋：寫到一半當掉不能把整份 sunshine.conf 截掉。
      const auto tmp = path.parent_path() / (path.filename().string() + ".logdrop.tmp");
      {
        std::ofstream out {tmp, std::ios::binary | std::ios::trunc};
        if (!out) {
          std::filesystem::remove(tmp, ec);
          return false;
        }
        out << rewritten;
        out.close();
        if (!out) {
          std::filesystem::remove(tmp, ec);
          return false;
        }
      }
      // create_directories 可能留下錯誤碼。覆蓋成功時要以這次的結果為準。
      ec.clear();
      // §REVIEW-1215 R003：不修——改名替換會讓 sunshine.conf 換成暫存檔那個物件，啟動時套在它上面的受保護 ACL 就沒了；維持覆寫內容。
      std::filesystem::copy_file(tmp, path, std::filesystem::copy_options::overwrite_existing, ec);
      std::error_code ignore;
      std::filesystem::remove(tmp, ignore);
      return !ec;
    }

    struct spool_record {
      std::string trigger;
      std::string created;
      std::int64_t created_ms = 0;
      std::string app_version;
      std::string note;
      int attempts = 0;
      std::int64_t next_ms = 0;
      bool hold = false;
      std::string source;
      std::string device;
      std::string install_id;
      std::string encoding;
      std::string payload;
    };

    struct stored_file {
      std::filesystem::path claim;
      std::filesystem::path ready;
      std::string stem;
      std::uintmax_t bytes = 0;
      // false：寫進去之後馬上被保留上限丟掉。呼叫端不要再記一次 spooled。
      bool kept = true;
    };

    struct listed_file {
      logdrop_policy::parsed_name name;
      std::filesystem::path path;
      std::uintmax_t bytes = 0;
    };

    std::int64_t wall_now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::filesystem::path spool_dir() {
      // 跟 logdrop_id、logdrop_running 同一個設定目錄（state 檔的目錄，否則 platf::appdata()）。
      return config_dir() / "logdrop_spool";
    }

    std::int64_t own_pid() {
#ifdef _WIN32
      return static_cast<std::int64_t>(GetCurrentProcessId());
#else
      return static_cast<std::int64_t>(::getpid());
#endif
    }

    bool pid_alive(std::int64_t pid) {
      if (pid <= 0) {
        return false;
      }
#ifdef _WIN32
      HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
      if (handle == nullptr) {
        return false;
      }
      DWORD code = 0;
      const bool alive = GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
      CloseHandle(handle);
      return alive;
#else
      if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
      }
      return errno == EPERM;
#endif
    }

    std::uint32_t spool_salt() {
      try {
        std::random_device device;
        std::uniform_int_distribution<std::uint32_t> dist;
        return dist(device);
      } catch (...) {
        return static_cast<std::uint32_t>(wall_now_ms() & 0xffffffffu);
      }
    }

    bool write_all(const std::filesystem::path &path, const std::string &bytes) {
      {
        std::ofstream out {path, std::ios::binary | std::ios::trunc};
        if (!out) {
          return false;
        }
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
          return false;
        }
      }
      // 當機迴圈可能在寫完立刻再死。flush 不夠，還要把這份補送檔刷進磁碟。
#ifdef _WIN32
      FILE *file = _wfopen(path.c_str(), L"rb+");
#else
      FILE *file = std::fopen(path.c_str(), "rb+");
#endif
      if (file != nullptr) {
#ifdef _WIN32
        _commit(_fileno(file));
#else
        ::fsync(fileno(file));
#endif
        std::fclose(file);
      }
      return true;
    }

    std::string record_json(const spool_record &rec) {
      nlohmann::json body = {
        {"v", 1},
        {"trigger", rec.trigger},
        {"created", rec.created},
        {"created_ms", rec.created_ms},
        {"app_version", rec.app_version},
        {"note", rec.note},
        {"attempts", rec.attempts},
        {"next_ms", rec.next_ms},
        {"hold", rec.hold},
        {"source", rec.source},
        {"device", rec.device},
        {"install_id", rec.install_id},
        {"encoding", rec.encoding},
        {"payload", rec.payload},
      };
      // log 可能有非 UTF-8。跟 POST 一樣用 replace，spool 裡的內容與送出去的是同一份遮過的文字。
      return body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }

    bool parse_record(const std::string &bytes, spool_record &rec) {
      nlohmann::json parsed;
      try {
        parsed = nlohmann::json::parse(bytes);
      } catch (...) {
        return false;
      }
      if (!parsed.is_object() || !parsed.contains("payload") || !parsed["payload"].is_string()) {
        return false;
      }
      const auto text_of = [&](const char *key) -> std::string {
        if (!parsed.contains(key) || !parsed[key].is_string()) {
          return {};
        }
        return parsed[key].get<std::string>();
      };
      const auto num_of = [&](const char *key) -> std::int64_t {
        if (!parsed.contains(key) || !parsed[key].is_number_integer()) {
          return 0;
        }
        return parsed[key].get<std::int64_t>();
      };
      rec.trigger = text_of("trigger");
      rec.created = text_of("created");
      rec.created_ms = num_of("created_ms");
      rec.app_version = text_of("app_version");
      rec.note = text_of("note");
      rec.attempts = static_cast<int>(num_of("attempts"));
      if (rec.attempts < 0) {
        rec.attempts = 0;
      }
      rec.next_ms = num_of("next_ms");
      rec.hold = parsed.contains("hold") && parsed["hold"].is_boolean() && parsed["hold"].get<bool>();
      rec.source = text_of("source");
      rec.device = text_of("device");
      rec.install_id = text_of("install_id");
      rec.encoding = text_of("encoding");
      rec.payload = parsed["payload"].get<std::string>();
      return rec.encoding == "text" || rec.encoding == "gzip-base64";
    }

    std::string wire_payload(const spool_record &rec) {
      if (rec.attempts < 1) {
        return rec.payload;
      }
      return logdrop_policy::with_retry_line(rec.payload, rec.attempts, rec.created);
    }

    std::vector<listed_file> list_spool_files() {
      std::vector<listed_file> out;
      std::error_code ec;
      const auto dir = spool_dir();
      if (!std::filesystem::exists(dir, ec) || ec) {
        return out;
      }
      std::filesystem::directory_iterator it {dir, ec};
      if (ec) {
        return out;
      }
      const std::filesystem::directory_iterator end;
      for (; it != end; it.increment(ec)) {
        if (ec) {
          break;
        }
        std::error_code file_ec;
        if (!it->is_regular_file(file_ec) || file_ec) {
          continue;
        }
        auto parsed = logdrop_policy::parse_spool_filename(it->path().filename().string());
        if (!parsed.ok) {
          continue;
        }
        listed_file row;
        row.path = it->path();
        row.bytes = it->file_size(file_ec);
        if (file_ec) {
          row.bytes = 0;
        }
        row.name = std::move(parsed);
        out.push_back(std::move(row));
      }
      return out;
    }

    // 呼叫端已持有 g_spool_mu。認領中的檔不算可丟，但數量與位元組要算進上限。
    void retain_locked(std::int64_t now_ms) {
      const auto files = list_spool_files();
      int claim_count = 0;
      std::int64_t claim_bytes = 0;
      std::vector<logdrop_policy::spool_entry> ready;
      struct ref_t {
        int id;
        std::filesystem::path path;
      };
      std::vector<ref_t> refs;
      int next_id = 1;
      for (const auto &file : files) {
        if (file.name.tmp) {
          if (!pid_alive(file.name.pid)) {
            std::error_code ec;
            if (std::filesystem::remove(file.path, ec) && !ec) {
              BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=tmp";
            }
          }
          continue;
        }
        if (file.name.claim) {
          ++claim_count;
          claim_bytes += static_cast<std::int64_t>(file.bytes);
          continue;
        }
        logdrop_policy::spool_entry entry;
        entry.id = next_id++;
        entry.created_ms = file.name.created_ms;
        entry.bytes = static_cast<std::int64_t>(file.bytes);
        entry.crash = file.name.crash;
        ready.push_back(entry);
        refs.push_back({entry.id, file.path});
      }
      const auto drops = logdrop_policy::plan_drops(ready, now_ms, logdrop_policy::kSpoolMaxCount - claim_count, logdrop_policy::kSpoolMaxBytes - claim_bytes);
      for (const auto &drop : drops) {
        for (const auto &ref : refs) {
          if (ref.id != drop.id) {
            continue;
          }
          std::error_code ec;
          if (std::filesystem::remove(ref.path, ec) && !ec) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=" << drop.reason;
          }
        }
      }
    }

    // startup 時自己的 pid 若已經出現在認領檔，是 pid 被重用，那份要收回。執行中不要收回自己正在送的。
    void reclaim_locked(bool startup) {
      const auto self = own_pid();
      for (const auto &file : list_spool_files()) {
        if (!file.name.claim && !file.name.tmp) {
          continue;
        }
        const bool dead = !pid_alive(file.name.pid);
        const bool reused = startup && file.name.pid == self;
        if (!dead && !reused) {
          continue;
        }
        std::error_code ec;
        if (file.name.tmp) {
          if (std::filesystem::remove(file.path, ec) && !ec) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=tmp";
          }
          continue;
        }
        const auto ready = file.path.parent_path() / (file.name.stem + ".spool");
        std::filesystem::rename(file.path, ready, ec);
        if (ec) {
          // 同名 ready 已在，認領檔再留著會再送一次。
          ec.clear();
          if (std::filesystem::remove(file.path, ec) && !ec) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=claim";
          }
        }
      }
    }

    void clear_spool(const char *reason) {
      std::lock_guard lock {g_spool_mu};
      int removed = 0;
      for (const auto &file : list_spool_files()) {
        std::error_code ec;
        if (std::filesystem::remove(file.path, ec) && !ec) {
          ++removed;
        }
      }
      if (removed > 0) {
        BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=" << reason;
      }
    }

    std::optional<stored_file> write_record(const spool_record &rec, bool claim_now) {
      std::lock_guard lock {g_spool_mu};
      std::error_code ec;
      const auto dir = spool_dir();
      std::filesystem::create_directories(dir, ec);
      // §LOGFIX-1215 LD-005：startup-interrupted 跟 crash 共用連發保險（reserve_slot），spool 也放同一類
      const bool crash = logdrop_exitkind::sends_previous(rec.trigger);
      const auto bytes = record_json(rec);
      const auto pid = std::to_string(own_pid());
      // 檔名撞上已存在的 spool 時換一個 salt 再試一次。當機迴圈那份不能因為撞名就丟掉。
      for (int attempt = 0; attempt < 2; ++attempt) {
        ec.clear();
        const auto stem = logdrop_policy::spool_stem(rec.created_ms, spool_salt(), crash);
        stored_file stored;
        stored.stem = stem;
        stored.ready = dir / (stem + ".spool");
        stored.claim = dir / (stem + ".spool.claim." + pid);
        const auto tmp = dir / (stem + ".spool.tmp." + pid);
        if (!write_all(tmp, bytes)) {
          std::filesystem::remove(tmp, ec);
          continue;
        }
        const auto dest = claim_now ? stored.claim : stored.ready;
        std::filesystem::rename(tmp, dest, ec);
        if (ec) {
          std::filesystem::remove(tmp, ec);
          continue;
        }
        std::error_code size_ec;
        stored.bytes = std::filesystem::file_size(dest, size_ec);
        if (size_ec) {
          stored.bytes = static_cast<std::uintmax_t>(bytes.size());
        }
        // 認領中的這份不會被刪，但數量與位元組要算進上限，多出來的 ready 在這裡丟。
        retain_locked(wall_now_ms());
        if (!claim_now) {
          std::error_code exists_ec;
          stored.kept = std::filesystem::exists(stored.ready, exists_ec) && !exists_ec;
        }
        return stored;
      }
      return std::nullopt;
    }

    bool release_record(const stored_file &stored, const spool_record &rec) {
      std::lock_guard lock {g_spool_mu};
      if (!auto_enabled()) {
        std::error_code ec;
        if (std::filesystem::remove(stored.claim, ec) && !ec) {
          BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=consent";
        }
        return false;
      }
      const auto bytes = record_json(rec);
      const auto tmp = stored.ready.parent_path() / (stored.stem + ".spool.tmp." + std::to_string(own_pid()));
      if (!write_all(tmp, bytes)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return false;
      }
      std::error_code ec;
      // Windows 的 rename 不會蓋掉舊檔。ready 理論上已被改名成認領檔；若還在就先拿掉，否則這份會卡到行程結束。
      if (std::filesystem::exists(stored.ready, ec)) {
        ec.clear();
        std::filesystem::remove(stored.ready, ec);
        if (ec) {
          std::filesystem::remove(tmp, ec);
          return false;
        }
      }
      ec.clear();
      std::filesystem::rename(tmp, stored.ready, ec);
      if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
      }
      std::filesystem::remove(stored.claim, ec);
      retain_locked(wall_now_ms());
      return true;
    }

    void delete_stored(const stored_file &stored) {
      std::lock_guard lock {g_spool_mu};
      std::error_code ec;
      std::filesystem::remove(stored.claim, ec);
      ec.clear();
      std::filesystem::remove(stored.ready, ec);
    }

    void finish_delivery(const stored_file *stored, spool_record rec, const result_t &result) {
      if (stored == nullptr) {
        return;
      }
      if (result.ok && !result.code.empty()) {
        delete_stored(*stored);
        if (rec.attempts >= 1) {
          BOOST_LOG(info) << "[VIPLE-LOGDROP] retry ok code=" << result.code << " attempt=" << rec.attempts;
        }
        return;
      }
      if (logdrop_policy::permanent_error(result.error)) {
        delete_stored(*stored);
        BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=" << clip_log_text(result.error);
        return;
      }
      if (logdrop_policy::hold_for_backoff_cap(result.error)) {
        // 這個安裝自己的額度用完：直接等到退避上限再送（next_ms），不必等服務重啟。
        rec.attempts = rec.attempts + 1;
        rec.hold = true;
        rec.next_ms = wall_now_ms() + logdrop_policy::kBackoffCapMs;
        if (!release_record(*stored, rec)) {
          return;
        }
        BOOST_LOG(info) << "[VIPLE-LOGDROP] spool held reason=" << clip_log_text(result.error);
        return;
      }
      const int tried = rec.attempts;
      const int failures = tried + 1;
      rec.attempts = failures;
      rec.hold = false;
      const auto wait = logdrop_policy::backoff_ms(failures);
      rec.next_ms = wall_now_ms() + wait;
      if (!release_record(*stored, rec)) {
        return;
      }
      if (tried == 0) {
        BOOST_LOG(info) << "[VIPLE-LOGDROP] spooled code=- trigger=" << log_trigger(rec.trigger) << " bytes=" << stored->bytes << " reason=" << clip_log_text(result.error);
      } else {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=" << tried << " next=" << (wait / 1000) << "s reason=" << clip_log_text(result.error);
      }
    }

    result_t post_dumped(const std::string &dumped, std::string_view trigger) {
      const std::string url {ENDPOINT};
      curl_cleanup session;
      session.curl = curl_easy_init();
      if (!session.curl) {
        const result_t failed {false, {}, "network"};
        log_result(failed, dumped.size(), false, CURLE_OK, trigger);
        return failed;
      }
      session.headers = curl_slist_append(session.headers, "Content-Type: application/json");
      // 本文超過 1 KB 時 libcurl 會先等 100-continue。Apps Script 的 302 不該被這一步拖住。
      session.headers = curl_slist_append(session.headers, "Expect:");

      set_tls(session.curl);
      curl_easy_setopt(session.curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(session.curl, CURLOPT_POST, 1L);
      curl_easy_setopt(session.curl, CURLOPT_POSTFIELDS, dumped.c_str());
      curl_easy_setopt(session.curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(dumped.size()));
      curl_easy_setopt(session.curl, CURLOPT_HTTPHEADER, session.headers);
      curl_easy_setopt(session.curl, CURLOPT_FOLLOWLOCATION, 1L);
      curl_easy_setopt(session.curl, CURLOPT_MAXREDIRS, 5L);
      // 不設 CURLOPT_POSTREDIR：Apps Script 用 302 把 POST 改成 GET 才拿得到 JSON。設了會維持 POST。
      curl_easy_setopt(session.curl, CURLOPT_CONNECTTIMEOUT, 20L);
      curl_easy_setopt(session.curl, CURLOPT_TIMEOUT, 120L);
      curl_easy_setopt(session.curl, CURLOPT_WRITEFUNCTION, curl_write);
      response_buf response;
      curl_easy_setopt(session.curl, CURLOPT_WRITEDATA, &response);
#if LIBCURL_VERSION_NUM >= 0x075500
      curl_easy_setopt(session.curl, CURLOPT_PROTOCOLS_STR, "https");
      curl_easy_setopt(session.curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
      curl_easy_setopt(session.curl, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
      curl_easy_setopt(session.curl, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif

      const CURLcode rc = curl_easy_perform(session.curl);
      long http_code = 0;
      curl_easy_getinfo(session.curl, CURLINFO_RESPONSE_CODE, &http_code);

      result_t result;
      if (response.overflow) {
        result = {false, {}, "bad_response"};
      } else if (rc != CURLE_OK) {
        result = {false, {}, "network"};
      } else if (http_code != 200) {
        result = {false, {}, "http_" + std::to_string(http_code)};
      } else {
        result = parse_response(response.body);
      }
      log_result(result, dumped.size(), true, rc, trigger);
      return result;
    }

    result_t post_record(const spool_record &rec) {
      nlohmann::json body = {
        {"v", 1},
        {"source", rec.source},
        {"app_version", rec.app_version},
        {"device", rec.device},
        {"encoding", rec.encoding},
        {"payload", wire_payload(rec)},
        {"install_id", rec.install_id},
      };
      if (!rec.note.empty()) {
        body["note"] = rec.note;
      }
      if (valid_trigger(rec.trigger)) {
        body["trigger"] = rec.trigger;
      }
      const std::string dumped = body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      return post_dumped(dumped, rec.trigger);
    }

    // LD-005：已經送過（或進了 spool）的異常結束內容的雜湊，跟其他 logdrop 狀態放同一個目錄。每行一個，只留最近 8 個。
    std::mutex g_crash_sent_mu;

    std::filesystem::path crash_sent_path() {
      return config_dir() / "logdrop_crash_sent";
    }

    std::string read_small_file(const std::filesystem::path &path, std::size_t max_bytes) {
      std::ifstream in {path, std::ios::binary};
      if (!in) {
        return {};
      }
      std::string text(max_bytes, '\0');
      in.read(text.data(), static_cast<std::streamsize>(text.size()));
      const auto got = in.gcount();
      text.resize(static_cast<std::size_t>(got > 0 ? got : 0));
      return text;
    }

    bool crash_hash_seen(const std::string &hash) {
      std::lock_guard lock {g_crash_sent_mu};
      return logdrop_prevlog::hash_seen(read_small_file(crash_sent_path(), 4096), hash);
    }

    void remember_crash_hash(const std::string &hash) {
      std::lock_guard lock {g_crash_sent_mu};
      const auto path = crash_sent_path();
      const auto body = logdrop_prevlog::remember_hash(read_small_file(path, 4096), hash);
      std::error_code ec;
      if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
      }
      const auto tmp = path.parent_path() / "logdrop_crash_sent.tmp";
      if (!write_all(tmp, body)) {
        std::filesystem::remove(tmp, ec);
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not store sent crash hash";
        return;
      }
      std::filesystem::rename(tmp, path, ec);
      if (ec) {
        // Windows 的 rename 不會蓋掉舊檔
        ec.clear();
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
          std::filesystem::remove(tmp, ec);
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not store sent crash hash";
        }
      }
    }

    // §REVIEW-1213 U076#2：以前在這裡（spool 與上傳都還沒成功）就 remember_crash_hash；之後 spool 被保留上限丟掉、
    // 寫入失敗、POST 也失敗時，這份報告消失而且下次啟動被當成已送過（只記最近 8 個雜湊，不會過一陣子再試）。
    // 現在只把雜湊交給呼叫端，等 spool 真的留下（kept）或 POST 成功才記。
    spool_record make_record(const std::string &note, const std::string &trigger, bool prefer_previous, std::string *crash_hash_out = nullptr) {
      const auto secrets = collect_secrets();
      spool_record rec;
      rec.trigger = trigger;
      rec.created_ms = wall_now_ms();
      rec.created = utc_now();
      rec.next_ms = rec.created_ms;
      rec.app_version = app_version_string();
      rec.device = device_string();
      rec.source = kSource;
      rec.install_id = install_id();
      rec.encoding = "text";
      // 先裁再遮：說明很長時不必掃整段。遮完短名稱會變長，所以再裁一次，才不會超過協定的 2000。
      rec.note = clip_utf16_units(redact(clip_utf16_units(note, kNoteChars), secrets), kNoteChars);
      // payload 在寫進 spool 之前就遮完。server 的協定是 encoding=text，spool 存的就是這份遮過的本文，不再讀 log。
      std::string crash_hash;
      rec.payload = build_payload(config::sunshine.log_file, secrets, prefer_previous, trigger, &crash_hash);
      if (crash_hash_out != nullptr) {
        // LD-005：同一份內容下次啟動不再送——但要等真的留下或送出才記（見上）
        *crash_hash_out = (prefer_previous && !rec.payload.empty()) ? crash_hash : std::string {};
      }
      return rec;
    }

    result_t deliver(spool_record rec, bool manual, const std::string &crash_hash = {}) {
      auto stored = write_record(rec, true);
      if (!stored) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] spool dropped reason=write";
      }
      bool hash_remembered = false;
      if (!crash_hash.empty() && stored && stored->kept) {
        // §REVIEW-1213 U076#2：已在 spool 裡、之後會補送，可以記了
        remember_crash_hash(crash_hash);
        hash_remembered = true;
      }
      std::unique_lock<std::mutex> lock(g_upload_mutex, std::defer_lock);
      if (manual) {
        if (!lock.try_lock()) {
          if (stored) {
            rec.next_ms = wall_now_ms();
            // 同意已關時 release 會刪掉並自己記 consent，這裡不要再記成還留著。
            if (release_record(*stored, rec)) {
              BOOST_LOG(info) << "[VIPLE-LOGDROP] spooled code=- trigger=" << log_trigger(rec.trigger) << " bytes=" << stored->bytes << " reason=busy";
            }
          }
          const result_t busy {false, {}, "busy"};
          log_result(busy, 0, false, CURLE_OK, rec.trigger);
          return busy;
        }
      } else {
        lock.lock();
      }

      result_t result {false, {}, "internal"};
      try {
        result = post_record(rec);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] upload failed: internal (" << clip_log_text(e.what()) << ")";
        result = {false, {}, "internal"};
      } catch (...) {
        result = {false, {}, "internal"};
        log_result(result, 0, false, CURLE_OK, rec.trigger);
      }
      lock.unlock();
      if (result.ok && !result.code.empty()) {
        remember_success(result.code);
        if (!crash_hash.empty() && !hash_remembered) {
          remember_crash_hash(crash_hash);  // §REVIEW-1213 U076#2：送出成功才記
        }
      }
      finish_delivery(stored ? &*stored : nullptr, std::move(rec), result);
      return result;
    }

    void spool_only(spool_record rec, const char *reason, const std::string &crash_hash = {}) {
      const std::string trigger = rec.trigger;
      rec.attempts = 0;
      rec.next_ms = wall_now_ms();
      auto stored = write_record(rec, false);
      if (!stored) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] spool dropped reason=write";
        return;
      }
      if (!stored->kept) {
        return;  // §REVIEW-1213 U076#2：沒留下就不記雜湊，下次啟動還能再試
      }
      if (!crash_hash.empty()) {
        remember_crash_hash(crash_hash);
      }
      BOOST_LOG(info) << "[VIPLE-LOGDROP] spooled code=- trigger=" << log_trigger(trigger) << " bytes=" << stored->bytes << " reason=" << reason;
    }

    bool wait_or_shutdown(int seconds);

    void release_jobs(const std::vector<stored_file> &files, const std::vector<spool_record> &records, std::size_t from) {
      for (std::size_t k = from; k < files.size() && k < records.size(); ++k) {
        release_record(files[k], records[k]);
      }
    }

    void flush_spool() {
      if (ENDPOINT.empty()) {
        return;
      }
      bool expected = false;
      if (!g_flush_running.compare_exchange_strong(expected, true)) {
        return;
      }
      struct running_reset {
        ~running_reset() {
          g_flush_running.store(false);
        }
      } reset;

      if (!auto_enabled()) {
        clear_spool("consent");
        return;
      }
      {
        std::lock_guard lock {g_spool_mu};
        reclaim_locked(false);
        retain_locked(wall_now_ms());
      }

      std::vector<stored_file> files;
      std::vector<spool_record> records;
      {
        std::lock_guard lock {g_spool_mu};
        auto listed = list_spool_files();
        std::sort(listed.begin(), listed.end(), [](const listed_file &a, const listed_file &b) {
          return a.name.created_ms < b.name.created_ms;
        });
        const auto now = wall_now_ms();
        for (const auto &file : listed) {
          if (files.size() >= static_cast<std::size_t>(logdrop_policy::kRetryBatch)) {
            break;
          }
          if (!file.name.ok || file.name.claim || file.name.tmp) {
            continue;
          }
          std::ifstream in {file.path, std::ios::binary};
          // §REVIEW-1205 U076#5：開不了（別的行程暫時鎖著、防毒正在掃）原本讀到空字串、解析失敗，就當成損壞刪掉。
          // 開不了、或檔案有大小卻讀不到東西，都留到下一輪再試；真的讀到內容且解析不了才刪。
          if (!in.is_open()) {
            continue;
          }
          const std::string bytes = stream_read::rest(in);
          if (in.bad() || (bytes.empty() && file.bytes > 0)) {
            continue;
          }
          spool_record rec;
          if (!parse_record(bytes, rec)) {
            std::error_code ec;
            if (std::filesystem::remove(file.path, ec) && !ec) {
              BOOST_LOG(info) << "[VIPLE-LOGDROP] spool dropped reason=corrupt";
            }
            continue;
          }
          // hold 只是「等到退避上限」：next_ms 到了就照常送，不跳過到行程重啟。
          if (rec.next_ms > now) {
            continue;
          }
          const auto claim = file.path.parent_path() / (file.name.stem + ".spool.claim." + std::to_string(own_pid()));
          std::error_code ec;
          std::filesystem::rename(file.path, claim, ec);
          if (ec) {
            continue;
          }
          stored_file stored;
          stored.claim = claim;
          stored.ready = file.path;
          stored.stem = file.name.stem;
          stored.bytes = file.bytes;
          files.push_back(std::move(stored));
          records.push_back(std::move(rec));
        }
      }

      for (std::size_t i = 0; i < files.size(); ++i) {
        if (g_shutdown.load()) {
          release_jobs(files, records, i);
          return;
        }
        if (i > 0) {
          const int gap_s = static_cast<int>(logdrop_policy::kRetryGapMs / 1000);
          if (!wait_or_shutdown(gap_s)) {
            release_jobs(files, records, i);
            return;
          }
        }
        if (!auto_enabled()) {
          // clear 會連這幾份認領一起刪，並在真的有刪到東西時記一行。
          clear_spool("consent");
          return;
        }
        result_t result {false, {}, "internal"};
        {
          std::lock_guard lock {g_upload_mutex};
          try {
            result = post_record(records[i]);
          } catch (const std::exception &e) {
            BOOST_LOG(warning) << "[VIPLE-LOGDROP] upload failed: internal (" << clip_log_text(e.what()) << ")";
            result = {false, {}, "internal"};
          } catch (...) {
            result = {false, {}, "internal"};
          }
        }
        if (result.ok && !result.code.empty()) {
          remember_success(result.code);
        }
        finish_delivery(&files[i], records[i], result);
      }
    }

    void kick_flush() {
      try {
        std::thread([]() {
          try {
            flush_spool();
          } catch (const std::exception &e) {
            BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=" << clip_log_text(e.what());
          } catch (...) {
            BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=internal";
          }
        }).detach();
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=" << clip_log_text(e.what());
      }
    }

    void start_retry_scheduler() {
      std::call_once(g_retry_once, []() {
        try {
          std::thread([]() {
            try {
              if (!wait_or_shutdown(static_cast<int>(logdrop_policy::kRetryStartupDelayMs / 1000))) {
                return;
              }
              flush_spool();
              const int period = static_cast<int>(logdrop_policy::kRetryPeriodMs / 1000);
              while (wait_or_shutdown(period)) {
                flush_spool();
              }
            } catch (const std::exception &e) {
              BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=" << clip_log_text(e.what());
            } catch (...) {
              BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=internal";
            }
          }).detach();
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] retry failed attempt=0 next=0s reason=" << clip_log_text(e.what());
        }
      });
    }

    std::vector<std::int64_t> load_crash_stamps() {
      std::vector<std::int64_t> out;
      std::ifstream in {config_dir() / "logdrop_crash_burst", std::ios::binary};
      std::string line;
      while (std::getline(in, line)) {
        line = trim_line(std::move(line));
        if (line.empty()) {
          continue;
        }
        const auto value = logdrop_policy::parse_u64(line);
        if (value >= 0) {
          out.push_back(value);
        }
      }
      return out;
    }

    void save_crash_stamps(const std::vector<std::int64_t> &stamps) {
      const auto path = config_dir() / "logdrop_crash_burst";
      std::error_code ec;
      if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
      }
      const auto tmp = path.parent_path() / "logdrop_crash_burst.tmp";
      std::string body;
      for (const auto stamp : stamps) {
        body += std::to_string(stamp);
        body.push_back('\n');
      }
      if (!write_all(tmp, body)) {
        std::filesystem::remove(tmp, ec);
        return;
      }
      std::filesystem::rename(tmp, path, ec);
      if (ec) {
        // Windows 的 rename 不會蓋掉舊檔。先拿掉再換名，中間當掉最多少一筆時戳，下次多送一次即時報告。
        ec.clear();
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
          std::filesystem::remove(tmp, ec);
        }
      }
    }

    enum class slot_decision {
      send,
      defer,
      skip,
    };

    slot_decision reserve_slot(const std::string &trigger) {
      // §LOGFIX-1215 LD-005：startup-interrupted 也是每次啟動一份，跟 crash 共用寫在磁碟的連發保險
      // （不然每次開機都中斷的機器會一直即時送）。它不佔一般報告的額度。
      if (logdrop_exitkind::sends_previous(trigger)) {
        // 時戳寫在磁碟：當掉會把行程重開，記憶體裡的次數沒有用。兩個行程同時寫可能少算一筆，最多多一次即時送出。
        const auto now = wall_now_ms();
        auto stamps = load_crash_stamps();
        const int already = logdrop_policy::crashes_in_window(stamps, now);
        const auto decision = logdrop_policy::admit_auto(logdrop_exitkind::kTriggerCrash, now, 0, 0, 0, 1, already);
        save_crash_stamps(logdrop_policy::note_crash(std::move(stamps), now));
        if (decision.action == logdrop_policy::dispatch::defer) {
          return slot_decision::defer;
        }
        return slot_decision::send;
      }

      using clock = std::chrono::steady_clock;
      const auto now = clock::now();
      const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
      std::lock_guard lock {g_throttle_mu};
      std::erase_if(g_attempts, [&](const clock::time_point t) {
        return now - t >= std::chrono::hours {24};
      });
      std::int64_t last_ms = 0;
      const auto it = g_last_trigger.find(trigger);
      if (it != g_last_trigger.end()) {
        last_ms = std::chrono::duration_cast<std::chrono::milliseconds>(it->second.time_since_epoch()).count();
      }
      const auto gap_ms = std::chrono::duration_cast<std::chrono::milliseconds>(kTriggerGap).count();
      const auto decision = logdrop_policy::admit_auto(trigger, now_ms, last_ms, gap_ms, static_cast<int>(g_attempts.size()), kMaxAutoPerDay, 0);
      if (decision.action != logdrop_policy::dispatch::send_now) {
        return slot_decision::skip;
      }
      g_attempts.push_back(now);
      g_last_trigger[trigger] = now;
      return slot_decision::send;
    }

    bool wait_or_shutdown(int seconds) {
      if (seconds <= 0) {
        return !g_shutdown.load();
      }
      std::unique_lock lk(g_shutdown_mu);
      g_shutdown_cv.wait_for(lk, std::chrono::seconds(seconds), [] {
        return g_shutdown.load();
      });
      return !g_shutdown.load();
    }

    // 呼叫端已持有 g_spool_mu。行程啟動時把 install_limit 延後的報告放回可送（提早再試一次）。
    void clear_holds_locked() {
      const auto listed = list_spool_files();
      for (const auto &file : listed) {
        if (!file.name.ok || file.name.claim || file.name.tmp) {
          continue;
        }
        std::ifstream in {file.path, std::ios::binary};
        const std::string bytes = stream_read::rest(in);
        spool_record rec;
        if (!parse_record(bytes, rec) || !rec.hold) {
          continue;
        }
        rec.hold = false;
        rec.next_ms = 0;
        const auto rewritten = record_json(rec);
        const auto tmp = file.path.parent_path() / (file.name.stem + ".spool.tmp." + std::to_string(own_pid()));
        std::error_code ec;
        if (!write_all(tmp, rewritten)) {
          std::filesystem::remove(tmp, ec);
          continue;
        }
        // §REVIEW-1205 U076#4：原本先刪原檔再改名，改名失敗（防毒或索引正開著檔）或行程剛好在中間結束，這一筆報告
        // 就沒了。rename 本來就會蓋掉既有的檔（Windows 上是 MoveFileEx 的 REPLACE_EXISTING），失敗時原檔還在。
        ec.clear();
        std::filesystem::rename(tmp, file.path, ec);
        if (ec) {
          std::filesystem::remove(tmp, ec);
          continue;
        }
        BOOST_LOG(info) << "[VIPLE-LOGDROP] spool released reason=hold";
      }
    }

  }  // namespace

  std::string redact(std::string_view text, const std::vector<std::string> &extra_secrets) {
    return apply_secrets(redact_structural(text), extra_secrets);
  }

#ifdef SUNSHINE_TESTS
  std::string build_summary_for_test(std::string_view head, std::string_view body, bool session_end) {
    summary_t summary;
    scan_summary_head(head, summary);
    scan_summary_body(body, summary);
    return build_summary(summary, session_end);
  }
#endif

  result_t upload(const std::string &note, const std::string &trigger, bool prefer_previous) {
    if (ENDPOINT.empty()) {
      return {false, {}, "not_configured"};
    }
    try {
      // 手動：先把遮完的本文寫進 spool 再送。另一條上傳佔著鎖時回 busy，檔留著給補送。
      std::string crash_hash;
      auto rec = make_record(note, trigger, prefer_previous, &crash_hash);
      return deliver(std::move(rec), true, crash_hash);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] upload failed: internal (" << clip_log_text(e.what()) << ")";
      return {false, {}, "internal"};
    } catch (...) {
      const result_t failed {false, {}, "internal"};
      log_result(failed, 0, false, CURLE_OK, trigger);
      return failed;
    }
  }

  std::string install_id() {
    std::lock_guard lock {g_id_mu};
    if (!g_install_id.empty()) {
      return g_install_id;
    }
    const auto path = config_dir() / "logdrop_id";
    {
      std::ifstream in {path, std::ios::binary};
      if (in) {
        std::string line;
        std::getline(in, line);
        line = trim_line(std::move(line));
        if (valid_install_id(line)) {
          g_install_id = std::move(line);
          return g_install_id;
        }
      }
    }
    g_install_id = crypto::rand_alphabet(8, kInstallAlphabet);
    std::error_code ec;
    if (!path.parent_path().empty()) {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out {path, std::ios::binary | std::ios::trunc};
    if (!out) {
      // 這次行程還是用記憶體裡的 ID。路徑可能含使用者名稱，不要寫進 log。
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not store install id";
      return g_install_id;
    }
    out << g_install_id << '\n';
    if (!out) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not store install id";
      return g_install_id;
    }
    BOOST_LOG(info) << "[VIPLE-LOGDROP] created install id " << g_install_id;
    return g_install_id;
  }

  bool auto_enabled() {
    return !ENDPOINT.empty() && current_mode() == "enabled";
  }

  void auto_upload_async(std::string trigger) {
    // 沒同意、或正在關機，連節流額度都不要先扣。
    if (ENDPOINT.empty() || g_shutdown.load() || !auto_enabled()) {
      return;
    }
    if (!valid_trigger(trigger)) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload skipped: bad trigger";
      return;
    }
    const auto decision = reserve_slot(trigger);
    if (decision == slot_decision::skip) {
      BOOST_LOG(info) << "[VIPLE-LOGDROP] auto upload skipped: throttle trigger=" << trigger;
      // 這次不送，但之前失敗留在 spool 的，串流結束仍要補。
      if (trigger == "session-end") {
        kick_flush();
      }
      return;
    }
    const bool prefer_previous = logdrop_exitkind::sends_previous(trigger);
    const bool defer = decision == slot_decision::defer;
    const bool kick = trigger == "session-end";
    // crash 的 30 秒已在 startup_complete 等過。這裡再等會把當機迴圈的即時送出拖更晚。
    const int delay = kick ? kSessionEndDelaySec : 0;
    try {
      std::thread([trigger = std::move(trigger), prefer_previous, delay, defer]() {
        try {
          if (!wait_or_shutdown(delay)) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] auto upload cancelled: shutdown trigger=" << trigger;
            return;
          }
          if (!auto_enabled()) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] auto upload skipped: disabled trigger=" << trigger;
            return;
          }
          std::string crash_hash;
          auto rec = make_record("", trigger, prefer_previous, &crash_hash);
          if (prefer_previous && rec.payload.empty()) {
            // LD-005：找不到可以確認是上一輪的 log（原因已在 build_payload 記下）。不送空白或錯的那份。
            BOOST_LOG(info) << "[VIPLE-LOGDROP] auto upload skipped: no previous log trigger=" << trigger;
            return;
          }
          if (defer) {
            // 只進佇列。不要在這條路徑 POST，也不要立刻補送，否則當機迴圈的保險沒有用。
            spool_only(std::move(rec), "crash_burst", crash_hash);
            return;
          }
          // 自動上傳要等鎖，不能走手動的 try_lock；否則撞上補送會被當成 busy 而沒有即時送出。
          // deliver 成功時已經 remember_success。
          deliver(std::move(rec), false, crash_hash);
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: " << clip_log_text(e.what());
        } catch (...) {
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: internal";
        }
      }).detach();
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: " << clip_log_text(e.what());
    }
    // trigger 已經移進上面的執行緒。kick 要在移動前先記住。
    if (kick) {
      kick_flush();
    }
  }

  status_t status() {
    status_t out;
    out.configured = !ENDPOINT.empty();
    out.mode = current_mode();
    out.install_id = install_id();
    std::lock_guard lock {g_state_mu};
    out.last_code = g_last_code;
    out.last_time = g_last_time;
    return out;
  }

  bool persist_mode(std::string_view mode) {
    if (!known_mode(mode)) {
      return false;
    }
    {
      // 檔案與記憶體一起改。先放開這把鎖再清 spool：補送持有 spool 鎖時會來讀模式，反過來等會鎖死。
      std::lock_guard lock {g_mode_mu};
      if (!write_mode_file(mode)) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not store log_upload";
        return false;
      }
      g_mode = std::string {mode};
      g_mode_loaded = true;
      config::sunshine.log_upload = g_mode;
      BOOST_LOG(info) << "[VIPLE-LOGDROP] log_upload=" << g_mode;
    }
    if (mode != "enabled") {
      clear_spool("consent");
    }
    return true;
  }

  namespace {
    // 跟 log 時間戳同一種格式（本地時間，到秒）
    std::string local_stamp_now() {
      const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
      std::tm lt {};
#ifdef _WIN32
      localtime_s(&lt, &t);
#else
      localtime_r(&t, &lt);
#endif
      char buf[32] = {};
      std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
      return buf;
    }

    // 那個 pid 還活著、而且是同一支程式（pid 重用時不要把別的程式當成上一個 server）。判斷不了就回 false。
    bool same_program_alive(std::int64_t pid) {
      if (pid <= 0 || pid == own_pid() || !pid_alive(pid)) {
        return false;
      }
#ifdef _WIN32
      auto image_name = [](HANDLE process) -> std::wstring {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD size = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
        if (!QueryFullProcessImageNameW(process, 0, buf, &size)) {
          return {};
        }
        std::wstring path {buf, size};
        const auto slash = path.find_last_of(L"\\/");
        std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
        for (auto &c : name) {
          c = static_cast<wchar_t>(towlower(c));
        }
        return name;
      };
      HANDLE other = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
      if (other == nullptr) {
        return false;
      }
      const auto other_name = image_name(other);
      CloseHandle(other);
      const auto own_name = image_name(GetCurrentProcess());
      return !own_name.empty() && other_name == own_name;
#elif defined(__linux__)
      std::error_code ea;
      std::error_code eb;
      auto strip = [](std::string s) {
        constexpr std::string_view deleted = " (deleted)";
        if (s.size() > deleted.size() && s.compare(s.size() - deleted.size(), deleted.size(), deleted) == 0) {
          s.resize(s.size() - deleted.size());
        }
        return s;
      };
      const auto other = std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ea);
      const auto self = std::filesystem::read_symlink("/proc/self/exe", eb);
      return !ea && !eb && strip(other.string()) == strip(self.string());
#else
      return false;
#endif
    }

    void write_own_marker_locked() {
      const auto path = config_dir() / "logdrop_running";
      std::ofstream out {path, std::ios::binary | std::ios::trunc};
      if (out) {
        out << logdrop_prevlog::format_marker(g_own_marker);
        out.flush();
      }
      if (!out) {
        BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not write running marker";
        return;
      }
      g_own_marker_written = true;
    }
  }  // namespace

  void mark_process_start() {
    const auto path = config_dir() / "logdrop_running";
    std::error_code ec;
    const bool existed = std::filesystem::exists(path, ec) && !ec;
    bool unclean = existed;
    if (existed) {
      // LD-005：舊版的標記是空檔；新版記了 pid、版本、啟動時間與階段。印出來，下次才判斷得出是哪一種結束。
      const auto prev = logdrop_prevlog::parse_marker(read_small_file(path, 1024));
      std::error_code et;
      const auto marker_time = std::filesystem::last_write_time(path, et);
      const auto age_s = et ? -1 : std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - marker_time).count();
      const bool alive = same_program_alive(prev.pid);
      BOOST_LOG(info) << "[VIPLE-LOGDROP] running marker found: "
                      << (prev.legacy() ? "format=legacy" : "format=v2")
                      << " pid=" << prev.pid
                      << " version=" << (prev.version.empty() ? "-" : prev.version)
                      << " start=" << (prev.start.empty() ? "-" : prev.start)
                      << " phase=" << (prev.phase.empty() ? "-" : prev.phase)
                      << " how=" << (prev.how.empty() ? "-" : prev.how)
                      << " age_s=" << age_s
                      << " prev_alive=" << (alive ? 1 : 0);
      if (alive) {
        // 上一個行程還在跑（又手動啟動了一次，或服務重疊啟動）：它沒有結束，談不上「沒正常結束」
        BOOST_LOG(info) << "[VIPLE-LOGDROP] previous process still running; not treated as unclean exit";
        unclean = false;
      }
      std::lock_guard lock {g_marker_mu};
      g_prev_marker = prev;
    }
    g_unclean.store(unclean);
    {
      // §LOGFIX-1215 LD-005：Windows 服務包裝程式在每個子行程結束時留一筆記錄（停服務、關機、換工作階段、自己結束；
      // Ctrl-C 有沒有送成功、是不是逾時強制終止、結束碼）。讀進來就刪：它只描述上一個子行程，留著會在 pid 重用時誤判。
      // 記錄固定放在 <安裝目錄>\config（包裝程式不知道 file_state 被指到哪裡），所以不是用 config_dir()。
      // Linux 與主控台模式沒有這個檔。
      const auto svc_path = platf::appdata() / std::string {logdrop_exitkind::kSvcRecordFile};
      std::error_code es;
      if (std::filesystem::exists(svc_path, es) && !es) {
        const auto rec = logdrop_exitkind::parse_svc_record(read_small_file(svc_path, 512));
        std::filesystem::remove(svc_path, es);
        std::int64_t prev_pid = 0;
        {
          std::lock_guard lock {g_marker_mu};
          g_prev_svc = rec;
          prev_pid = g_prev_marker.pid;
        }
        BOOST_LOG(info) << "[VIPLE-LOGDROP] service exit record: pid=" << rec.pid
                        << " " << (rec.valid() ? logdrop_exitkind::svc_text(rec) : std::string {"unreadable"})
                        << " wait_ms=" << rec.wait_ms
                        << " marker=" << (existed ? 1 : 0)
                        << " match=" << ((existed && rec.valid() && rec.pid == prev_pid) ? 1 : 0);
      }
    }
    if (!path.parent_path().empty()) {
      std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::lock_guard lock {g_marker_mu};
    g_own_marker = {};
    g_own_marker.pid = own_pid();
    g_own_marker.version = clean_version(PROJECT_VERSION);
    g_own_marker.start = local_stamp_now();
    g_own_marker.phase = "startup";
    write_own_marker_locked();
  }

  void note_stopping(std::string_view how) {
    try {
      // 從訊號處理常式呼叫（POSIX 上可能剛好插在持有這把鎖的執行緒裡）：拿不到就不記，不能卡住關閉
      std::unique_lock lock {g_marker_mu, std::try_to_lock};
      if (!lock.owns_lock()) {
        return;
      }
      // 標記已經清掉（正常結束），或根本沒寫成功：不要再把它寫回來
      if (!g_own_marker_written || g_shutdown.load()) {
        return;
      }
      const bool first = g_own_marker.phase != "stopping";
      if (g_own_marker.phase == "startup") {
        // §LOGFIX-1215 LD-005：啟動還沒完成就被要求停。phase 改掉之後看不出來，另外記一項，下次啟動才不會當成當機。
        g_own_marker.how = logdrop_prevlog::append_how(g_own_marker.how, logdrop_exitkind::kHowInStartup);
      }
      g_own_marker.phase = "stopping";
      g_own_marker.how = logdrop_prevlog::append_how(g_own_marker.how, how);
      write_own_marker_locked();
      BOOST_LOG(info) << "[VIPLE-LOGDROP] marker phase=stopping how=" << g_own_marker.how << (first ? "" : " (again)");
    } catch (...) {
      // 收尾途中，這裡失敗不能擋住關閉
    }
  }

  void startup_complete() {
    // 上次是正常結束也要補送。網址是編譯期空的就不動 spool，也不要因為這樣把舊檔刪掉。
    if (!ENDPOINT.empty()) {
      if (!auto_enabled()) {
        clear_spool("consent");
      } else {
        // 同步收回：排程執行緒要等 60 秒，這之前當機報告可能已經在認領。自己的 pid 若出現，是上次的行程把 pid 用過了。
        std::lock_guard lock {g_spool_mu};
        reclaim_locked(true);
        clear_holds_locked();
      }
      start_retry_scheduler();
    }
    {
      // LD-005：啟動完成。之後才留下的標記＝執行中被砍（或當掉）
      std::lock_guard lock {g_marker_mu};
      if (g_own_marker_written && g_own_marker.phase == "startup") {
        g_own_marker.phase = "running";
        write_own_marker_locked();
      }
    }
    if (!g_unclean.load()) {
      return;
    }
    if (ENDPOINT.empty()) {
      BOOST_LOG(info) << "[VIPLE-LOGDROP] previous exit was unclean; upload disabled: endpoint empty";
      return;
    }
    {
      // §LOGFIX-1215 LD-005：上一輪停在啟動階段時換一句話。「previous exit was unclean」會跟著之後的串流結束報告上傳，
      // 收件端看到就當成上一輪異常結束；啟動階段的多半只是被要求停止，30 秒後的 exit verdict 那一行才是判定。
      bool startup_like = false;
      {
        std::lock_guard lock {g_marker_mu};
        startup_like = g_prev_marker.phase == "startup" ||
                       (g_prev_marker.phase == "stopping" && logdrop_exitkind::how_has(g_prev_marker.how, logdrop_exitkind::kHowInStartup));
      }
      if (startup_like) {
        BOOST_LOG(info) << "[VIPLE-LOGDROP] previous run ended during startup; checking in 30s";
      } else {
        BOOST_LOG(info) << "[VIPLE-LOGDROP] previous exit was unclean; uploading in 30s";
      }
    }
    try {
      std::thread([]() {
        try {
          // 等啟動 log 寫完，也讓使用者若在這段時間按同意，送的時候看得到。
          if (!wait_or_shutdown(kCrashDelaySec)) {
            return;
          }
          // LD-005：先確認找得到「真的上一輪」、而且這份內容還沒送過，才扣當機額度、排上傳。
          const auto sel = select_previous(config::sunshine.log_file);
          if (!sel.choice.ok) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] crash upload skipped: reason=" << sel.choice.reason
                            << " log=" << logdrop_prevlog::source_name(sel.choice.source)
                            << " content_version=" << (sel.choice.version.empty() ? "-" : sel.choice.version);
            return;
          }
          if (crash_hash_seen(sel.hash)) {
            BOOST_LOG(info) << "[VIPLE-LOGDROP] crash upload skipped: reason=duplicate hash=" << sel.hash
                            << " log=" << logdrop_prevlog::source_name(sel.choice.source);
            return;
          }
          // §LOGFIX-1215 LD-005：先判定上一輪是哪一種結束。啟動途中被要求停止的不是當機，不送；
          // 啟動階段中斷但分不出原因的用 startup-interrupted 送，不跟真當機混在一起。其餘照舊（crash）。
          const auto facts = exit_facts_of(sel, config::sunshine.log_file);
          const auto trigger = logdrop_exitkind::trigger_of(facts.verdict.kind);
          BOOST_LOG(info) << "[VIPLE-LOGDROP] exit verdict kind=" << logdrop_exitkind::kind_name(facts.verdict.kind)
                          << " cause=" << facts.verdict.cause
                          << " phase=" << (facts.marker.phase.empty() ? "-" : facts.marker.phase)
                          << " how=" << (facts.marker.how.empty() ? "-" : facts.marker.how)
                          << " stage=" << facts.stage
                          << " ran_s=" << facts.ran_s
                          << " gap_s=" << facts.gap_s
                          << " svc=" << (facts.svc.empty() ? "-" : facts.svc)
                          << " upload=" << (trigger.empty() ? "no" : std::string {trigger});
          if (trigger.empty()) {
            return;
          }
          BOOST_LOG(info) << "[VIPLE-LOGDROP] crash upload uses log=" << logdrop_prevlog::source_name(sel.choice.source)
                          << " content_version=" << (sel.choice.version.empty() ? "-" : sel.choice.version)
                          << " hash=" << sel.hash;
          auto_upload_async(std::string {trigger});
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: " << clip_log_text(e.what());
        } catch (...) {
          BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: internal";
        }
      }).detach();
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] auto upload failed: " << clip_log_text(e.what());
    }
  }

  void note_forced_exit() {
    try {
      std::unique_lock lock {g_marker_mu, std::try_to_lock};
      // pid 0＝這個行程從來沒寫過標記（CLI 模式）
      if (!lock.owns_lock() || g_own_marker.pid == 0) {
        return;
      }
      const auto path = config_dir() / "logdrop_running";
      // 同 mark_clean_exit()：檔裡是別的行程的標記就不動它
      if (const auto current = logdrop_prevlog::parse_marker(read_small_file(path, 1024)); current.pid != 0 && current.pid != own_pid()) {
        return;
      }
      g_own_marker.phase = "stopping";
      g_own_marker.how = logdrop_prevlog::append_how(g_own_marker.how, "forced");
      write_own_marker_locked();
    } catch (...) {
      // 馬上就要強制結束，失敗就算了
    }
  }

  void mark_clean_exit() {
    // 先讓還在等的自動上傳停下來，再拿掉標記。順序反了的話，關機途中的串流結束仍會送出。
    {
      std::lock_guard lk(g_shutdown_mu);
      g_shutdown.store(true);
    }
    g_shutdown_cv.notify_all();
    std::lock_guard lock {g_marker_mu};
    const bool wrote = g_own_marker_written;
    g_own_marker_written = false;
    const auto path = config_dir() / "logdrop_running";
    // §REVIEW-1205 U076#3：標記檔只有一個固定的名字。兩個 server 行程重疊時（手動再開一次、服務重疊啟動）後開的
    // 那個會把它蓋成自己的 pid；先結束的那個若照刪，還在跑的那個之後當掉就沒有標記、異常報告不會送。
    // 我們寫過標記、而檔裡現在是別人的 pid：那是另一個行程的，留著。
    if (const auto current = logdrop_prevlog::parse_marker(read_small_file(path, 1024)); wrote && current.pid != 0 && current.pid != own_pid()) {
      BOOST_LOG(info) << "[VIPLE-LOGDROP] running marker belongs to pid=" << current.pid << "; left in place";
      BOOST_LOG(info) << logdrop_prevlog::kCleanExitLine;
      return;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec) {
      BOOST_LOG(warning) << "[VIPLE-LOGDROP] could not remove running marker";
      // §REVIEW-1215 SV-R003：標記刪不掉也照寫正常結束行（和上面「標記屬於別的 pid」的分支一樣）。
      // 下次啟動看到標記還在會當成異常結束，選上一輪時靠這一行才判得出其實是正常結束。
      BOOST_LOG(info) << logdrop_prevlog::kCleanExitLine;
      return;
    }
    // LD-005：下次啟動選上一輪時，靠這一行判斷那一輪有沒有走到正常結束（字串在 logdrop_prevlog::kCleanExitLine）
    BOOST_LOG(info) << logdrop_prevlog::kCleanExitLine;
  }

  std::string os_summary() {
#ifdef _WIN32
    return windows_os_string();
#else
    return linux_device_string();
#endif
  }

  std::string gpu_summary() {
#ifdef _WIN32
    auto g = windows_gpu_string();
    return g.empty() ? "unknown" : g;
#else
    if (std::ifstream in {"/sys/module/nvidia/version"}; in) {
      std::string version;
      std::getline(in, version);
      version = trim_ws(std::move(version));
      if (!version.empty()) {
        return "NVIDIA (" + keep_chars(version, "0123456789.", 24) + ")";
      }
    }
    return "unknown";
#endif
  }

  std::string redact_with_host_secrets(std::string_view text) {
    return redact(text, collect_secrets());
  }

}  // namespace logdrop
