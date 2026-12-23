/**
 * @file src/browser_policy.h
 * @brief §BROWSER：瀏覽器串流（docs/specs/browser_streaming.md）server 端的純邏輯。
 *
 * 只有規則，不碰行程、檔案、設定與 logging，單元測試可以單獨編。接線在 browser_stream.cpp。
 */
#pragma once

// standard includes
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace browser_policy {
  /// 閘道在 server 裡的固定身分。它不是配對裝置，不會出現在 named_devices，也不可能跟真的 uuid 撞（那些是十六進位＋連字號）
  inline constexpr std::string_view k_client_uuid = "viple-browser-gateway";
  inline constexpr std::string_view k_client_name = "Browser";
  /// 閘道打本機 HTTP 埠時帶的行程身分標頭（值是每次啟動閘道時重新產生的 token）
  inline constexpr std::string_view k_token_header = "X-Viple-Browser";

  /// 閘道請 server 驗證 6 位數時放碼的標頭。不放網址：網址在找不到端點時會進 debug log，標頭有遮罩清單（httpcommon.cpp）
  inline constexpr std::string_view k_otp_header = "X-Viple-Browser-Otp";

  /// 閘道的埠相對於基準埠的位移（TCP 與 UDP 同一個號碼）
  inline constexpr int k_port_offset = 30;

  inline constexpr int k_code_digits = 8;
  inline constexpr std::int64_t k_code_ttl_s = 600;
  inline constexpr int k_exit_config_error = 3;  ///< 閘道的結束碼：設定或憑證有錯，重啟也不會好
  inline constexpr int k_min_kbps = 500;
  /// 畫面不動時每秒送幾張（still_pace.h）。頁面每一張都要解碼、上傳、重畫，走行動網路時還要付流量
  inline constexpr int k_still_fps = 5;

  // ── 憑證檔 ────────────────────────────────────────────────────────────────

  /**
   * @brief 只留下 PEM 區塊（"-----BEGIN …" 到 "-----END …-----"），區塊外的註解不要。
   *
   * 內容會放進 JSON 交給閘道：DER／PFX 或其他編碼的註解不是合法的 UTF-8，也會讓跳脫後的長度變成好幾倍。
   * @return 沒有任何區塊，或區塊裡有不該出現的位元組時是空的
   */
  inline std::string pem_blocks(std::string_view text) {
    constexpr std::string_view begin_mark = "-----BEGIN ";
    constexpr std::string_view end_mark = "-----END ";
    constexpr std::string_view dashes = "-----";
    std::string out;
    for (std::size_t at = text.find(begin_mark); at != std::string_view::npos; at = text.find(begin_mark, at)) {
      const auto end = text.find(end_mark, at);
      const auto stop = end == std::string_view::npos ? end : text.find(dashes, end + end_mark.size());
      if (stop == std::string_view::npos) {
        return {};
      }
      const auto block = text.substr(at, stop + dashes.size() - at);
      for (const char c : block) {
        if (c != '\n' && c != '\r' && c != '\t' && (c < 0x20 || c > 0x7e)) {
          return {};
        }
      }
      out += block;
      out += '\n';
      at = stop + dashes.size();
    }
    return out;
  }

  // ── 配對碼 ────────────────────────────────────────────────────────────────

  /**
   * @brief 把一個均勻的 32 位元亂數變成 8 位數字。
   * 直接取餘數會讓小的號碼多一點點機會；落在最後不完整的一段時回空，呼叫端再抽一次。
   */
  inline std::optional<std::string> code_from_random(std::uint32_t r) {
    constexpr std::uint64_t space = 100'000'000ull;
    constexpr std::uint64_t limit = (0x1'0000'0000ull / space) * space;
    if (r >= limit) {
      return std::nullopt;
    }
    std::string digits = std::to_string(r % space);
    return std::string(static_cast<std::size_t>(k_code_digits) - digits.size(), '0') + digits;
  }

  inline bool is_lower_hex(std::string_view s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
  }

  /// pair.json 的內容。參數都是自己產生的十六進位字串，不需要跳脫
  inline std::string pair_json(std::string_view salt_hex, std::string_view hash_hex, std::int64_t expires_unix) {
    std::string out = "{\"salt\":\"";
    out += salt_hex;
    out += "\",\"hash\":\"";
    out += hash_hex;
    out += "\",\"expires\":";
    out += std::to_string(expires_unix);
    out += ",\"tries\":0}\n";
    return out;
  }

  /// 裝置代號＝檔名（devices/<id>.json）。只收 16 個小寫十六進位字，網頁送來的值就不可能帶出這個目錄
  inline bool valid_device_id(std::string_view id) {
    return id.size() == 16 && is_lower_hex(id);
  }

  // ── 監看與重啟 ────────────────────────────────────────────────────────────

  /// 連續第 failures 次（從 1 算）異常結束後要等多久才重啟：2、4、8…最多 60 秒
  inline std::chrono::seconds restart_delay(int failures) {
    const int shift = std::clamp(failures, 1, 6) - 1;
    return std::chrono::seconds {std::min(60, 2 << shift)};
  }

  /// 跑滿這麼久才結束的，當成「之前是正常的」，退避從頭算
  inline constexpr std::chrono::seconds k_healthy_run {120};

  // ── 閘道的 stdout ─────────────────────────────────────────────────────────

  inline constexpr std::size_t k_max_line = 512;

  /// 最多留 max 個位元組，不切在 UTF-8 字元中間
  inline std::string_view clip_utf8(std::string_view s, std::size_t max) {
    if (s.size() <= max) {
      return s;
    }
    while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) {
      --max;
    }
    return s.substr(0, max);
  }

  /// 控制字元換成空白，拿掉結尾的空白
  inline std::string printable(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      out.push_back(u < 0x20 || u == 0x7F ? ' ' : c);
    }
    out.resize(out.find_last_not_of(' ') + 1);  // 全是空白時 npos + 1 ＝ 0
    return out;
  }

  struct log_line_t {
    int level = 2;  ///< 0 verbose … 5 fatal（和 min_log_level 相同）
    std::string text;
  };

  /**
   * @brief 解析一行 `<level 0-5> <message>`，並清成可以安全寫進 log 的樣子。
   *
   * 閘道處理的是網路來的資料：控制字元（換頁、ANSI 跳脫）會讓 log 檢視亂掉或偽造別的行，一律換成空白；
   * 太長的截斷，而且不切在 UTF-8 字元中間。沒有等級開頭的（函式庫自己印的、當掉前的訊息）當成 info。
   * 整行都是空白時回空。
   */
  inline std::optional<log_line_t> parse_log_line(std::string_view line) {
    log_line_t out;
    if (line.size() >= 2 && line[0] >= '0' && line[0] <= '5' && line[1] == ' ') {
      out.level = line[0] - '0';
      line.remove_prefix(2);
    }
    out.text = printable(clip_utf8(line, k_max_line));
    if (out.text.empty()) {
      return std::nullopt;
    }
    if (line.size() > k_max_line) {
      out.text += "...";
    }
    return out;
  }

  /// 把一段一段讀到的位元組切成行。沒有換行的超長輸出只留前面一段，不會一直佔記憶體
  class line_splitter_t {
  public:
    template<class F>
    void feed(std::string_view data, F &&on_line) {
      for (const char c : data) {
        if (c == '\n') {
          on_line(std::string_view {buf_});
          buf_.clear();
        } else if (buf_.size() < k_keep) {
          buf_.push_back(c);
        }
      }
    }

    /// 行程結束時最後一段可能沒有換行
    template<class F>
    void finish(F &&on_line) {
      if (!buf_.empty()) {
        on_line(std::string_view {buf_});
        buf_.clear();
      }
    }

  private:
    static constexpr std::size_t k_keep = 2048;  // 比 k_max_line 大：截斷由 parse_log_line 決定並標出來
    std::string buf_;
  };

  /**
   * @brief 閘道的 log 不可以把 sunshine.log 灌滿（檔案寫滿會輪替，前一輪的紀錄就沒了）。
   * 每秒補 20 行、最多一次放行 200 行（啟動與連線時會一次印很多）。超過的丟掉，記數量。
   */
  class line_limiter_t {
  public:
    bool allow(std::chrono::steady_clock::time_point now) {
      if (last_ == std::chrono::steady_clock::time_point {}) {
        last_ = now;
      }
      if (now > last_) {
        tokens_ = std::min(k_burst, tokens_ + k_per_second * std::chrono::duration<double>(now - last_).count());
        last_ = now;
      }
      if (tokens_ < 1.0) {
        ++dropped_;
        return false;
      }
      tokens_ -= 1.0;
      return true;
    }

    /// 上次取走之後丟了幾行；取走就歸零
    std::uint64_t take_dropped() {
      const auto n = dropped_;
      dropped_ = 0;
      return n;
    }

  private:
    static constexpr double k_burst = 200.0;
    static constexpr double k_per_second = 20.0;
    double tokens_ = k_burst;
    std::chrono::steady_clock::time_point last_ {};
    std::uint64_t dropped_ = 0;
  };

  // ── 碼率 ──────────────────────────────────────────────────────────────────

  /// `kbps=` 的值。只收純數字；空的、帶單位、負的、超出 int 的都回空
  inline std::optional<int> parse_kbps(std::string_view s) {
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc {} || end != s.data() + s.size() || v <= 0) {
      return std::nullopt;
    }
    return v;
  }

  /// 夾在 500 與場次上限之間。上限本來就低於 500 的場次以上限為準（不可以反而拉高）
  inline int clamp_kbps(int kbps, int cap_kbps) {
    return std::clamp(kbps, std::min(k_min_kbps, cap_kbps), cap_kbps);
  }

  /// 變動太小就不動編碼器（2%；到頂的最後一步除外，否則永遠差一點）
  inline bool worth_applying(int applied_kbps, int target_kbps, int cap_kbps) {
    if (target_kbps == applied_kbps) {
      return false;
    }
    if (target_kbps == cap_kbps) {
      return true;
    }
    const long long diff = target_kbps > applied_kbps ? static_cast<long long>(target_kbps) - applied_kbps :
                                                        static_cast<long long>(applied_kbps) - target_kbps;
    return diff * 50 >= applied_kbps;
  }

  // ── 張數 ──────────────────────────────────────────────────────────────────

  inline constexpr int k_min_fps = 24;

  /**
   * @brief `fps=` 能不能照做：這一場的張數，或它的一半、四分之一（碼率撐不起時閘道會要求每兩張送一張）。
   * 其他的不收：編碼器開場時證明過的只有這一場的張數。
   */
  inline bool valid_fps(int fps, int session_fps) {
    for (int f = session_fps; f >= k_min_fps; f /= 2) {
      if (f == fps) {
        return true;
      }
      if (f % 2 != 0) {
        return false;
      }
    }
    return false;
  }

  // ── 設定 ──────────────────────────────────────────────────────────────────

  /**
   * @brief 閘道從 127.0.0.1 連 server 的 HTTP、RTSP、串流埠；bind_address 指定了某一個位址時那裡沒有人在聽。
   * 使用者會指定位址，多半也是不想讓其他介面連得到——閘道沒有這個限制，所以連 127.0.0.1 也不放行，明講不支援。
   */
  inline bool bind_address_ok(std::string_view bind_address) {
    return bind_address.empty() || bind_address == "0.0.0.0" || bind_address == "::";
  }

  /// 只拿來顯示的對外網址：http(s) 開頭、可見的 ASCII、不太長。不合的當成沒設定
  inline bool public_url_ok(std::string_view url) {
    if (url.size() > 256 || !(url.starts_with("https://") || url.starts_with("http://"))) {
      return false;
    }
    return std::all_of(url.begin(), url.end(), [](char c) {
      return c > 0x20 && c < 0x7F && c != '"' && c != '<' && c != '>' && c != '\\';
    });
  }

  /**
   * @brief 只改 sunshine.conf 裡的一個鍵，其他位元組照原樣留下。
   * 同一鍵寫了兩次時設定檔解析器只看第一次，後面重複的要一起拿掉。
   */
  inline std::string rewrite_conf_key(std::string_view content, std::string_view key, std::string_view value) {
    const auto is_key_line = [key](std::string_view line) {
      const auto b = line.find_first_not_of(" \t");
      if (b == std::string_view::npos || !line.substr(b).starts_with(key)) {
        return false;
      }
      const auto rest = line.substr(b + key.size());
      const auto eq = rest.find_first_not_of(" \t");
      return eq != std::string_view::npos && rest[eq] == '=';
    };
    const std::string wanted = std::string {key} + " = " + std::string {value};
    std::string out;
    out.reserve(content.size() + wanted.size() + 2);
    bool done = false;
    for (std::size_t i = 0; i < content.size();) {
      const auto eol = content.find('\n', i);
      const auto end = eol == std::string_view::npos ? content.size() : eol + 1;
      const auto line = content.substr(i, end - i);
      i = end;
      if (!is_key_line(line)) {
        out += line;
        continue;
      }
      if (!done) {
        out += wanted;
        out += line.ends_with("\r\n") ? "\r\n" : "\n";
        done = true;
      }
    }
    if (!done) {
      if (!out.empty() && out.back() != '\n') {
        out += '\n';
      }
      out += wanted;
      out += '\n';
    }
    return out;
  }
}  // namespace browser_policy
