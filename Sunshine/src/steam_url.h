/**
 * @file src/steam_url.h
 * @brief §NO-STEAM：認出「要靠 Steam 才開得了」的 app。這台沒有裝 Steam 時不列給 client——
 *        Windows 的預設清單固定有一項「Steam Big Picture」，沒裝 Steam 的主機點下去只會失敗。
 *
 * 只用標準函式庫，單元測試可以單獨編。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace viple::steam {

  /// 這條指令就是一個 steam:// 網址（前面的空白與引號不算）。經別的程式轉交的（some.exe steam://…）不算
  inline bool is_steam_url(std::string_view cmd) {
    constexpr std::string_view scheme {"steam://"};
    const auto at = cmd.find_first_not_of(" \t\"'");
    if (at == std::string_view::npos || cmd.size() - at < scheme.size()) {
      return false;
    }
    return std::equal(scheme.begin(), scheme.end(), cmd.begin() + (std::ptrdiff_t) at, [](char a, char b) {
      return a == (char) std::tolower((unsigned char) b);
    });
  }

  /// 這個 app 整個靠 Steam：主指令是 steam:// 網址；沒有主指令時，每一條分離執行的指令都是
  inline bool app_needs_steam(std::string_view cmd, const std::vector<std::string> &detached) {
    if (cmd.find_first_not_of(" \t") != std::string_view::npos) {
      return is_steam_url(cmd);
    }
    return !detached.empty() && std::all_of(detached.begin(), detached.end(), [](const std::string &d) {
      return is_steam_url(d);
    });
  }

}  // namespace viple::steam
