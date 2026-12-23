/**
 * @file src/loggable_command.h
 * @brief §REVIEW-1224：使用者的指令與檔案寫進 log 時的樣子——指令只留程式名稱與其餘長度，檔案只留副檔名與長度。
 *
 * 指令列、工作目錄、網址參數與檔名是使用者的內容，匿名上傳的 log 不可以帶出去。info 以上的等級一律用這裡的結果，
 * 完整內容只在 debug 等級寫。只依賴標準函式庫，單元測試可以單獨編。
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace loggable {
  namespace detail {
    constexpr std::string_view k_unnamed = "<command>";
    constexpr std::size_t k_max_name = 64;

    constexpr bool is_blank(char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    constexpr char lower(char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }

    inline std::string_view trimmed(std::string_view v) {
      while (!v.empty() && is_blank(v.front())) {
        v.remove_prefix(1);
      }
      while (!v.empty() && is_blank(v.back())) {
        v.remove_suffix(1);
      }
      return v;
    }

    inline bool iends_with(std::string_view v, std::string_view tail) {
      return v.size() >= tail.size() && std::equal(tail.begin(), tail.end(), v.end() - static_cast<std::ptrdiff_t>(tail.size()), [](char a, char b) {
               return a == lower(b);
             });
    }

    /// 名稱裡有空白時，要有這些副檔名才當成程式
    inline bool known_program(std::string_view name) {
      constexpr std::array<std::string_view, 11> known {".exe", ".bat", ".cmd", ".com", ".ps1", ".vbs", ".lnk", ".url", ".sh", ".py", ".appimage"};
      return std::any_of(known.begin(), known.end(), [&](std::string_view ext) {
        return iends_with(name, ext);
      });
    }

    /// 看起來像檔名才印：整條指令被引號包起來時，「最後一個斜線之後」可能是參數
    inline bool looks_like_file_name(std::string_view name) {
      if (name.empty() || name.size() > k_max_name) {
        return false;
      }
      bool blank = false;
      for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f || std::string_view {"=?&:;@%*\"'<>|$`,"}.find(c) != std::string_view::npos) {
          return false;
        }
        blank = blank || c == ' ';
      }
      return !blank || known_program(name);
    }

    /// 「steam://…」；不是網址回空字串
    inline std::string url_scheme(std::string_view token) {
      const auto at = token.find("://");
      if (at == std::string_view::npos || at == 0 || at > 32) {
        return {};
      }
      const auto scheme = token.substr(0, at);
      const bool ok = std::all_of(scheme.begin(), scheme.end(), [](char c) {
        return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z') || c == '+' || c == '-' || c == '.';
      });
      return ok ? std::string {scheme} + "://..." : std::string {};
    }
  }  // namespace detail

  /**
   * @brief 執行檔路徑（或指令列的第一段）的檔名；不像檔名時回 `<command>`，網址只留協定。
   */
  inline std::string program(std::string_view path) {
    path = detail::trimmed(path);
    if (auto scheme = detail::url_scheme(path); !scheme.empty()) {
      return scheme;
    }
    if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos) {
      path.remove_prefix(slash + 1);
    }
    return std::string {detail::looks_like_file_name(path) ? path : detail::k_unnamed};
  }

  /**
   * @brief 一條指令列寫進 log 的樣子，例如 `curl.exe +84 chars`、`steam://... +20 chars`。
   */
  inline std::string command(std::string_view cmd) {
    cmd = detail::trimmed(cmd);
    if (cmd.empty()) {
      return "<empty>";
    }
    std::string_view target;
    std::string_view rest;
    if (cmd.front() == '"') {
      const auto close = cmd.find('"', 1);
      target = close == std::string_view::npos ? cmd.substr(1) : cmd.substr(1, close - 1);
      rest = close == std::string_view::npos ? std::string_view {} : cmd.substr(close + 1);
    } else {
      auto end = static_cast<std::size_t>(std::find_if(cmd.begin(), cmd.end(), detail::is_blank) - cmd.begin());
      // 沒加引號、路徑裡有空白的寫法（C:\Program Files\…\app.exe -x）：第一個「已知副檔名＋空白或結尾」之前整段是路徑。
      // 檔名本身也有空白時分不出哪裡是參數，整條都不印（只印第一段會留下資料夾名稱的一截）
      bool split_folder = false;
      for (std::size_t i = end; i < cmd.size() && cmd[i] != '"'; ++i) {
        const auto path = cmd.substr(0, i + 1);
        if ((i + 1 == cmd.size() || detail::is_blank(cmd[i + 1])) && detail::known_program(path)) {
          if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos && slash > end) {
            split_folder = path.find(' ', slash) != std::string_view::npos;
            end = split_folder ? end : i + 1;
          }
          break;
        }
      }
      if (split_folder) {
        return std::string {detail::k_unnamed} + " +" + std::to_string(cmd.size()) + " chars";
      }
      target = cmd.substr(0, end);
      rest = cmd.substr(end);
    }
    auto out = program(target);
    // 網址與認不出名稱的，連第一段一起算進省略的長度
    const bool hidden = out == detail::k_unnamed || out.ends_with("://...");
    const auto omitted = (hidden ? target.size() : 0) + detail::trimmed(rest).size();
    if (omitted > 0) {
      out += " +" + std::to_string(omitted) + " chars";
    }
    return out;
  }

  /**
   * @brief 一個檔名（或整條路徑）寫進 log 的樣子，例如 `ext=.mp4 name_len=12`。
   *
   * 副檔名只認 1～5 個英數字；其他（沒有副檔名、點開頭、太長）印 `other`。長度是 UTF-8 位元組數。
   */
  inline std::string file(std::string_view path) {
    if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos) {
      path.remove_prefix(slash + 1);
    }
    std::string ext;
    if (const auto dot = path.rfind('.'); dot != std::string_view::npos && dot > 0) {
      for (const char c : path.substr(dot + 1)) {
        ext += detail::lower(c);
      }
      const bool ok = !ext.empty() && ext.size() <= 5 && std::all_of(ext.begin(), ext.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
      });
      ext = ok ? "." + ext : std::string {};
    }
    return "ext=" + (ext.empty() ? std::string {"other"} : ext) + " name_len=" + std::to_string(path.size());
  }
}  // namespace loggable
