/**
 * @file src/self_update_swap_win.h
 * @brief 新版已經正常在跑時，把沒人收尾的換檔記錄（config\self_update.swap）結掉。只有標頭，單元測試在 tests/unit/test_self_update_swap.cpp。
 *
 * §REVIEW-1224 M1#6：更新腳本在確認新版的途中跟著使用者登出一起結束時，記錄會留著；新版照常服務，之後某次開機
 * 服務卻照它換回舊版。server 自己活滿一段時間就是最好的確認，由它來補「不必還原」。
 */
#pragma once

#ifdef _WIN32
  #include <filesystem>
  #include <string>
  #include <string_view>

  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>

  #include "self_update_policy.h"

namespace self_update_swap {
  enum class result_e {
    nothing,  ///< 沒有記錄、已經不必還原，或那份記錄還有用（換到一半、決定換回去、正在跑的是別的版本）
    busy,     ///< 更新、還原或安裝程式正在用，這次不碰
    retired,  ///< 補上了
    failed,   ///< 開不了或寫不進去
  };

  /**
   * @brief 記錄是 running 這一版留下的就補一行 S（不必還原）再刪掉。
   *
   * 先拿更新鎖、握到寫完為止，內容也在拿到鎖之後才讀：更新腳本從頭到尾都握著同一個鎖，所以不會跟正在換檔、確認或換回的那一個互搶。
   * 它剛好在這時開始的話，會等這邊放開（腳本拿鎖會試 5 秒），之後看到的是已經結掉的記錄。
   */
  inline result_e retire(const std::filesystem::path &config_dir, std::string_view running) {
    const auto record = config_dir / L"self_update.swap";
    if (GetFileAttributesW(record.c_str()) == INVALID_FILE_ATTRIBUTES) {
      return result_e::nothing;
    }
    const auto why = [] {
      return GetLastError() == ERROR_SHARING_VIOLATION ? result_e::busy : result_e::failed;
    };
    const HANDLE lock = CreateFileW((config_dir / L"self_update.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
      return why();
    }
    result_e result = result_e::failed;
    const HANDLE file = CreateFileW(record.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      // 剛好在拿到鎖之前被收掉
      result = GetLastError() == ERROR_FILE_NOT_FOUND ? result_e::nothing : why();
    }
    else {
      std::string text;
      char buf[4096];
      DWORD got = 0;
      // 上限同服務程式讀這個檔的上限
      while (text.size() < 1024 * 1024 && ReadFile(file, buf, sizeof(buf), &got, nullptr) && got > 0) {
        text.append(buf, got);
      }
      if (!self_update_policy::swap_record_confirmed_by(text, running)) {
        result = result_e::nothing;
      }
      else {
        // 前面多一個換行：最後一行可能停在寫到一半
        constexpr std::string_view keep = "\nS\t\t\n";
        DWORD wrote = 0;
        if (SetFilePointer(file, 0, nullptr, FILE_END) != INVALID_SET_FILE_POINTER &&
            WriteFile(file, keep.data(), static_cast<DWORD>(keep.size()), &wrote, nullptr) && wrote == keep.size() &&
            FlushFileBuffers(file)) {
          result = result_e::retired;
        }
      }
      CloseHandle(file);
      if (result == result_e::retired) {
        DeleteFileW(record.c_str());  // 刪不掉也沒關係，S 已經寫進去了
      }
    }
    CloseHandle(lock);
    return result;
  }
}  // namespace self_update_swap
#endif
