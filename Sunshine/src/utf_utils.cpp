/**
 * @file src/utf_utils.cpp
 * @brief 跨平台錯誤訊息轉 UTF-8 工具實作（§LOG-ERRMSG-UTF8）。
 */
#include "utf_utils.h"

#include <cstdint>
#include <limits>

#if __has_include(<boost/system/error_code.hpp>)
  #include <boost/system/error_code.hpp>
  #define VIPLE_UTF_UTILS_HAVE_BOOST 1
#endif

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

namespace utf_utils {
  namespace {
    /**
     * @brief 檢查 s[i..] 開頭的 UTF-8 序列長度（1..4）；非法回傳 0。
     */
    std::size_t utf8_seq_len(std::string_view s, std::size_t i) noexcept {
      const auto b0 = static_cast<std::uint8_t>(s[i]);
      if (b0 <= 0x7F) {
        return 1;
      }

      const std::size_t rem = s.size() - i;
      auto is_cont = [&](std::size_t offset) noexcept {
        const auto c = static_cast<std::uint8_t>(s[i + offset]);
        return (c & 0xC0) == 0x80;
      };

      if (b0 >= 0xC2 && b0 <= 0xDF) {
        return (rem >= 2 && is_cont(1)) ? 2 : 0;
      }

      if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (rem < 3 || !is_cont(1) || !is_cont(2)) {
          return 0;
        }
        const auto b1 = static_cast<std::uint8_t>(s[i + 1]);
        // 排除 overlong（E0 80..9F）與 UTF-16 surrogate（ED A0..BF）
        if ((b0 == 0xE0 && b1 < 0xA0) || (b0 == 0xED && b1 >= 0xA0)) {
          return 0;
        }
        return 3;
      }

      if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (rem < 4 || !is_cont(1) || !is_cont(2) || !is_cont(3)) {
          return 0;
        }
        const auto b1 = static_cast<std::uint8_t>(s[i + 1]);
        // 排除 overlong（F0 80..8F）與超過 U+10FFFF（F4 90..BF）
        if ((b0 == 0xF0 && b1 < 0x90) || (b0 == 0xF4 && b1 > 0x8F)) {
          return 0;
        }
        return 4;
      }

      return 0;
    }

    bool is_ascii_ws(char ch) noexcept {
      return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
    }

#ifdef _WIN32
    /**
     * @brief 以系統 ANSI 字碼頁（CP_ACP）轉 UTF-8，不寫 log 以免日誌路徑重入或依賴 server。
     */
    std::optional<std::string> win_acp_to_utf8(std::string_view s) {
      try {
        if (s.empty()) {
          return std::string {};
        }
        if (s.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
          return std::nullopt;
        }
        const auto input_len = static_cast<int>(s.size());
        auto wide_len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, s.data(), input_len, nullptr, 0);
        if (wide_len <= 0) {
          return std::nullopt;
        }
        std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
        wide_len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, s.data(), input_len, wide.data(), wide_len);
        if (wide_len <= 0) {
          return std::nullopt;
        }
        wide.resize(static_cast<std::size_t>(wide_len));

        auto utf8_len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_len, nullptr, 0, nullptr, nullptr);
        if (utf8_len <= 0) {
          return std::nullopt;
        }
        std::string out(static_cast<std::size_t>(utf8_len), '\0');
        utf8_len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wide_len, out.data(), utf8_len, nullptr, nullptr);
        if (utf8_len <= 0) {
          return std::nullopt;
        }
        out.resize(static_cast<std::size_t>(utf8_len));
        return out;
      } catch (...) {
        return std::nullopt;
      }
    }
#endif

    acp_convert_fn platform_acp_converter() noexcept {
#ifdef _WIN32
      return &win_acp_to_utf8;
#else
      return nullptr;
#endif
    }
  }  // namespace

  bool is_valid_utf8(std::string_view s) noexcept {
    for (std::size_t i = 0; i < s.size();) {
      const std::size_t len = utf8_seq_len(s, i);
      if (len == 0) {
        return false;
      }
      i += len;
    }
    return true;
  }

  std::string_view trim_trailing_ws(std::string_view s) noexcept {
    while (!s.empty() && is_ascii_ws(s.back())) {
      s.remove_suffix(1);
    }
    return s;
  }

  std::string strip_invalid_utf8(std::string_view s) noexcept {
    try {
      std::string out;
      out.reserve(s.size());
      for (std::size_t i = 0; i < s.size();) {
        const std::size_t len = utf8_seq_len(s, i);
        if (len == 0) {
          ++i;
          continue;
        }
        out.append(s.data() + i, len);
        i += len;
      }
      return out;
    } catch (...) {
      return {};
    }
  }

  std::string format_errmsg(std::string_view category, int value, std::string_view raw_message, acp_convert_fn convert_acp) noexcept {
    try {
      std::string prefix;
      const std::string_view cat = category.empty() ? std::string_view {"unknown"} : category;
      prefix.reserve(cat.size() + 16);
      prefix.append(cat);
      prefix.push_back(':');
      prefix.append(std::to_string(value));

      const std::string_view trimmed = trim_trailing_ws(raw_message);
      if (trimmed.empty()) {
        return prefix;
      }

      // 純 ASCII 與合法 UTF-8 不重轉，避免 Windows UTF-8 來源被誤轉成亂碼。
      if (is_valid_utf8(trimmed)) {
        std::string out;
        out.reserve(prefix.size() + 1 + trimmed.size());
        out.append(prefix);
        out.push_back(' ');
        out.append(trimmed);
        return out;
      }

      if (convert_acp != nullptr) {
        const auto conv = convert_acp(trimmed);
        if (conv && is_valid_utf8(*conv)) {
          const std::string_view ctrim = trim_trailing_ws(*conv);
          if (!ctrim.empty()) {
            std::string out;
            out.reserve(prefix.size() + 1 + ctrim.size());
            out.append(prefix);
            out.push_back(' ');
            out.append(ctrim);
            return out;
          }
        }
      }

      return prefix;
    } catch (...) {
      return {};
    }
  }

  std::string acp_to_utf8_with(std::string_view s, acp_convert_fn convert_acp) noexcept {
    try {
      const std::string_view trimmed = trim_trailing_ws(s);
      if (trimmed.empty()) {
        return {};
      }
      if (is_valid_utf8(trimmed)) {
        return std::string {trimmed};
      }
      if (convert_acp != nullptr) {
        const auto conv = convert_acp(trimmed);
        if (conv && is_valid_utf8(*conv)) {
          return std::string {trim_trailing_ws(*conv)};
        }
      }
      return std::string {trim_trailing_ws(strip_invalid_utf8(trimmed))};
    } catch (...) {
      return {};
    }
  }

  std::string errmsg(const std::error_code &ec) noexcept {
    try {
      const std::string msg = ec.message();
      return format_errmsg(ec.category().name(), ec.value(), msg, platform_acp_converter());
    } catch (...) {
      return {};
    }
  }

#ifdef VIPLE_UTF_UTILS_HAVE_BOOST
  std::string errmsg(const boost::system::error_code &ec) noexcept {
    try {
      const std::string msg = ec.message();
      return format_errmsg(ec.category().name(), ec.value(), msg, platform_acp_converter());
    } catch (...) {
      return {};
    }
  }
#endif

  std::string acp_to_utf8(std::string_view s) noexcept {
    return acp_to_utf8_with(s, platform_acp_converter());
  }
}  // namespace utf_utils
