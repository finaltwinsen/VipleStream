/**
 * @file src/tailscale_cli.h
 * @brief §REVIEW-1224 S4-5：從 Tailscale 服務的執行檔路徑推出同一個資料夾的 tailscale.exe。只有字串規則，單元測試可以單獨編。
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

namespace tailscale_cli {
  namespace detail {
    inline wchar_t lower(wchar_t c) {
      return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    }

    inline bool is_drive_letter(wchar_t c) {
      return lower(c) >= L'a' && lower(c) <= L'z';
    }
  }  // namespace detail

  /**
   * @brief 服務的 ImagePath（可以有引號與參數）→ 同一個資料夾的 tailscale.exe；看不懂或不是磁碟機開頭的完整路徑回空字串。
   *
   * 檔案在不在由呼叫端檢查。
   */
  inline std::wstring beside_service(std::wstring_view image) {
    while (!image.empty() && (image.front() == L' ' || image.front() == L'\t')) {
      image.remove_prefix(1);
    }
    if (!image.empty() && image.front() == L'"') {
      image.remove_prefix(1);
      const auto close = image.find(L'"');
      if (close == std::wstring_view::npos) {
        return {};
      }
      image = image.substr(0, close);
    } else {
      // 沒有引號：到第一個「.exe＋空白或結尾」為止
      constexpr std::wstring_view ext = L".exe";
      std::size_t end = 0;
      for (std::size_t i = 0; end == 0 && i + ext.size() <= image.size(); ++i) {
        std::size_t k = 0;
        while (k < ext.size() && detail::lower(image[i + k]) == ext[k]) {
          ++k;
        }
        const auto after = i + ext.size();
        if (k == ext.size() && (after == image.size() || image[after] == L' ' || image[after] == L'\t')) {
          end = after;
        }
      }
      image = image.substr(0, end);
    }
    if (image.size() < 4 || !detail::is_drive_letter(image[0]) || image[1] != L':' || (image[2] != L'\\' && image[2] != L'/')) {
      return {};
    }
    const auto slash = image.find_last_of(L"\\/");
    if (slash + 1 >= image.size()) {
      return {};
    }
    return std::wstring {image.substr(0, slash + 1)} + L"tailscale.exe";
  }

  /**
   * @brief §TS-UNATTENDED：`tailscale debug prefs` 的輸出是不是「使用中，但鎖定或登出 Windows 就會斷線」。
   *
   * 沒開 Run unattended 時 Tailscale 不輸出 ForceDaemon 這個欄位。目前沒在連線（WantRunning 不是 true）的不提醒：
   * 可能是使用者自己關的。
   */
  inline bool stops_when_locked(std::string_view prefs) {
    const auto is_true = [prefs](std::string_view key) {
      auto pos = prefs.find(key);
      if (pos == std::string_view::npos) {
        return false;
      }
      pos = prefs.find_first_not_of(" \t:", pos + key.size());
      return pos != std::string_view::npos && prefs.substr(pos).starts_with("true");
    };
    return is_true("\"WantRunning\"") && !is_true("\"ForceDaemon\"");
  }
}  // namespace tailscale_cli
