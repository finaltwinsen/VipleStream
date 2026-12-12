/**
 * @file src/self_update_policy.h
 * @brief 主機自我更新的純規則：雜湊比對、Windows 參數加引號、逾時要不要結束腳本。
 *
 * 沒有相依、不碰檔案系統，單元測試在 tests/unit/test_self_update_policy.cpp。
 */
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace self_update_policy {

  /// 64 個小寫十六進位字元（API digest 的正規形式）
  constexpr bool sha256_hex_valid(std::string_view value) {
    if (value.size() != 64) {
      return false;
    }
    for (char c : value) {
      const bool digit = c >= '0' && c <= '9';
      const bool lower = c >= 'a' && c <= 'f';
      const bool upper = c >= 'A' && c <= 'F';
      if (!digit && !lower && !upper) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 下載後驗過的雜湊和提權前重算的雜湊一不一樣。
   *
   * 大小寫不敏感（API 給小寫、PowerShell 的 Get-FileHash 也是小寫，但不要靠這個）；
   * 任一格式不合法、或 expected 是空的，一律回 false（fail closed）。
   */
  constexpr bool sha256_hex_matches(std::string_view expected, std::string_view actual) {
    if (!sha256_hex_valid(expected) || !sha256_hex_valid(actual)) {
      return false;
    }
    for (std::size_t i = 0; i < 64; ++i) {
      char a = expected[i];
      char b = actual[i];
      if (a >= 'A' && a <= 'F') a = (char) (a - 'A' + 'a');
      if (b >= 'A' && b <= 'F') b = (char) (b - 'A' + 'a');
      if (a != b) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 把一個 Windows 命令列參數加上引號（CommandLineToArgvW 的規則）。
   *
   * 一律加引號；路徑結尾的反斜線要加倍，否則會把結尾的引號逃逸掉。
   * 服務路徑、更新腳本路徑都走這裡，含空白的路徑才不會被拆成兩個參數。
   */
  inline std::wstring quote_windows_arg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 2);
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
      if (c == L'\\') {
        ++backslashes;
        continue;
      }
      if (c == L'"') {
        out.append(backslashes * 2 + 1, L'\\');
        out.push_back(L'"');
        backslashes = 0;
        continue;
      }
      out.append(backslashes, L'\\');
      backslashes = 0;
      out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
  }

  enum class timeout_action_e {
    terminate,     ///< 腳本還沒開始換檔：可以結束
    leave_running, ///< 已經開始換檔（或狀態不明）：不可以中途殺掉，留給它完成或回滾
  };

  /**
   * @brief 更新腳本逾時時要不要結束它。
   *
   * 腳本一啟動就寫 phase=starting；第一次動服務或檔案之前改成 replacing。
   * 只有明確看到 starting 才可以結束；沒寫、讀不到或任何其他值都當成已經開始換檔，
   * 寧可留著讓它走完回滾，也不要在換檔中途殺掉留下半套檔案。
   */
  constexpr timeout_action_e timeout_action(std::string_view phase) {
    return phase == "starting" ? timeout_action_e::terminate : timeout_action_e::leave_running;
  }

  /// 逾時時要寫進 log 的「已開始換檔」判斷（給呼叫端決定要不要記錄 left running）
  constexpr bool timeout_left_running(std::string_view phase) {
    return timeout_action(phase) == timeout_action_e::leave_running;
  }

}  // namespace self_update_policy
