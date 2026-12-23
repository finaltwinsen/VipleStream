/**
 * @file src/logdrop_credential_mask.h
 * @brief §REVIEW-1224：匿名 log 的第二道遮罩——憑證樣子的欄位與網址裡的敏感部分。
 *
 * 主力仍是「不寫進 log」（見 loggable_command.h）；這裡處理 debug 等級的完整指令列、舊版本留下的 log，以及外部函式庫的訊息。
 * 每個函式從位置 i 往後看一段有上限的文字，回傳要換掉的範圍；不寫 log、只依賴標準函式庫。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace logdrop_mask {
  /// 一個值、一個網址最多看這麼長：沒有空白的超長一行不可以變成平方時間
  constexpr std::size_t k_max_value = 4096;
  constexpr std::size_t k_max_url = 1024;

  namespace detail {
    constexpr char lower(char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }

    constexpr bool is_word(char c) {
      return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z') || c == '_';
    }

    constexpr bool is_blank(char c) {
      return c == ' ' || c == '\t';
    }

    constexpr bool is_quote(char c) {
      return c == '"' || c == '\'';
    }

    constexpr bool is_eol(char c) {
      return c == '\n' || c == '\r';
    }

    /// word 一律小寫
    constexpr bool starts_with_nocase(std::string_view text, std::size_t i, std::string_view word) {
      if (text.size() - i < word.size()) {
        return false;
      }
      for (std::size_t k = 0; k < word.size(); ++k) {
        if (lower(text[i + k]) != word[k]) {
          return false;
        }
      }
      return true;
    }

    /// 從 at 起的一個值的結尾：有引號就到同一個引號（不含），沒有就到空白、引號或 &
    inline std::size_t value_end(std::string_view text, std::size_t at, char quote) {
      const auto limit = std::min(text.size(), at + k_max_value);
      while (at < limit && !is_eol(text[at])) {
        if (quote != 0 ? text[at] == quote : (is_blank(text[at]) || is_quote(text[at]) || text[at] == '&')) {
          break;
        }
        ++at;
      }
      return at;
    }
  }  // namespace detail

  /**
   * @brief text[i] 是不是憑證欄位的開頭；是就把替代文字寫進 repl、回傳原文的結尾，不是回 0。
   *
   * 認得的寫法：`password=…`（passwd／pwd／passphrase／secret／token／api_key，前面可以接別的字，例如 DB_PASSWORD=）、
   * `"password": "…"`、`--password …`、`Authorization: …`（Cookie、X-Api-Key）、`Bearer …`，以及 Steam 的登入參數與帳號編號。
   * `token=` 只遮長的值：我們自己的 log 印前 8 碼，留著才對得起同一次傳輸。
   */
  inline std::size_t match_credential(std::string_view text, std::size_t i, std::string &repl) {
    using namespace detail;
    if (i >= text.size()) {
      return 0;
    }
    const char first = lower(text[i]);
    const auto word_start = i == 0 || !is_word(text[i - 1]);

    // 標頭：值到行尾或包住它的引號
    if (word_start && (first == 'a' || first == 'c' || first == 'x')) {
      for (const std::string_view key : {std::string_view {"authorization"}, std::string_view {"cookie"}, std::string_view {"x-api-key"}}) {
        if (!starts_with_nocase(text, i, key)) {
          continue;
        }
        std::size_t at = i + key.size();
        if (at >= text.size() || text[at] != ':') {
          break;
        }
        ++at;
        while (at < text.size() && is_blank(text[at])) {
          ++at;
        }
        auto end = at;
        const auto limit = std::min(text.size(), at + k_max_value);
        while (end < limit && !is_eol(text[end]) && !is_quote(text[end])) {
          ++end;
        }
        if (end == at) {
          break;
        }
        repl.assign(text.substr(i, at - i));
        repl += "<redacted>";
        return end;
      }
    }

    if (word_start && first == 'b' && starts_with_nocase(text, i, "bearer ")) {
      const auto at = i + 7;
      const auto end = value_end(text, at, 0);
      if (end - at >= 8) {
        repl.assign(text.substr(i, 7));
        repl += "<redacted>";
        return end;
      }
      return 0;
    }

    if (word_start && first == '-' && starts_with_nocase(text, i, "-login ")) {
      const auto at = i + 7;
      const auto end = value_end(text, at, 0);
      if (end > at) {
        repl.assign(text.substr(i, 7));
        repl += "<redacted>";
        return end;
      }
      return 0;
    }

    if (first != 'p' && first != 's' && first != 't' && first != 'a') {
      return 0;
    }
    for (const std::string_view key : {std::string_view {"password"}, std::string_view {"passwd"}, std::string_view {"passphrase"}, std::string_view {"pwd"},
                                       std::string_view {"secret"}, std::string_view {"token"}, std::string_view {"api_key"}, std::string_view {"api-key"},
                                       std::string_view {"apikey"}, std::string_view {"activeuser"}, std::string_view {"steam_id3"}}) {
      if (!starts_with_nocase(text, i, key)) {
        continue;
      }
      std::size_t at = i + key.size();
      if (at >= text.size()) {
        return 0;
      }
      char quote = 0;
      if (text[at] == '=') {
        ++at;
        if (at < text.size() && is_quote(text[at])) {
          quote = text[at++];
        }
      } else if (is_quote(text[at])) {
        // "password": "…"
        ++at;
        while (at < text.size() && is_blank(text[at])) {
          ++at;
        }
        if (at >= text.size() || text[at] != ':') {
          return 0;
        }
        ++at;
        while (at < text.size() && is_blank(text[at])) {
          ++at;
        }
        if (at >= text.size() || !is_quote(text[at])) {
          return 0;
        }
        quote = text[at++];
      } else if (is_blank(text[at]) && i >= 2 && text[i - 1] == '-' && text[i - 2] == '-') {
        // --password …
        ++at;
        if (at < text.size() && is_quote(text[at])) {
          quote = text[at++];
        }
      } else {
        return 0;
      }
      const auto end = value_end(text, at, quote);
      const std::size_t shortest = key == "token" ? 13 : 1;
      if (end - at < shortest) {
        return 0;
      }
      repl.assign(text.substr(i, at - i));
      repl += "<redacted>";
      return end;
    }
    return 0;
  }

  struct url_parts_t {
    std::size_t userinfo_end = 0;  ///< 「使用者:密碼@」的下一個位置；沒有就是 0
    std::size_t query = std::string_view::npos;  ///< 「?」的位置
    std::size_t end = 0;  ///< 網址的結尾
  };

  /// text[i] 是 "://" 的冒號時，找出網址裡要遮的兩段。主機與路徑留給其他規則處理。
  inline url_parts_t scan_url(std::string_view text, std::size_t i) {
    url_parts_t out;
    const auto begin = i + 3;
    const auto limit = std::min(text.size(), begin + k_max_url);
    out.end = std::min(begin, text.size());
    bool authority = true;
    while (out.end < limit) {
      const char c = text[out.end];
      if (static_cast<unsigned char>(c) <= 0x20 || detail::is_quote(c) || c == '<' || c == '>' || c == '|') {
        break;
      }
      if (c == '/' || c == '?' || c == '#') {
        authority = false;
      }
      if (authority && c == '@') {
        out.userinfo_end = out.end + 1;
      }
      if (c == '?' && out.query == std::string_view::npos) {
        out.query = out.end;
      }
      ++out.end;
    }
    return out;
  }
}  // namespace logdrop_mask
