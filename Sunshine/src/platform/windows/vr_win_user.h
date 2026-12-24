/**
 * @file src/platform/windows/vr_win_user.h
 * @brief vr_platform_win.cpp 裡「主控台使用者」與安全讀檔 helper 的對外薄包裝（給 vr_win_guard_ops.cpp 用，Windows 專屬）。
 *
 * 實作就是 vr_platform_win.cpp 匿名 namespace 裡既有的函式（user_local_appdata、as_user、is_local_drive_path、
 * read_user_file、install_dir、ensure_protected_dir），這裡只換個能從別的 TU 呼叫的名字，行為不變。
 */
#pragma once

// standard includes
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace vr::platform::win_user {

  /// 主控台使用者的 %LOCALAPPDATA%（SHGetKnownFolderPath＋使用者 token；不建立資料夾）；沒有使用者回 nullopt
  std::optional<std::filesystem::path> local_appdata();

  /// 主控台使用者的 SID 字串；沒有使用者回空字串
  std::wstring console_user_sid();

  /// §VR-WIN-RUNTIME：主控台使用者的 SID 與它所在的工作階段，取自同一個 token（WTSGetActiveConsoleSessionId＋WTSQueryUserToken，
  /// 跟 console_user_sid 同一個來源；兩項不會分屬不同次登入）。沒有使用者（或 server 不是 SYSTEM、拿不到 token）回 false
  bool console_identity(std::wstring *sid, uint32_t *session_id);

  /// 在主控台使用者的模擬身分下執行 fn；沒有使用者或模擬失敗回 false（fn 沒有執行）
  bool run_as_console_user(const std::function<void()> &fn);

  /// 「磁碟代號:\」開頭、而且不是網路磁碟的本機路徑
  bool local_drive_path(const std::wstring &p);

  enum class read_e {
    ok,
    missing,
    unsafe,  ///< reparse point 或最終路徑對不上
    too_big,
    io,
  };

  /// 使用者可寫檔案的安全讀取（FILE_FLAG_OPEN_REPARSE_POINT、拒絕 reparse、最終路徑比對、大小上限）；
  /// 有主控台使用者時在模擬身分下讀
  read_e read_console_user_file(const std::filesystem::path &p, size_t cap, std::string &out);

  /// §VR-COMPAT：同上，但檔案超過 cap 時只讀尾端 cap 位元組（log 檔用）
  read_e read_console_user_file_tail(const std::filesystem::path &p, size_t cap, std::string &out);

  /// §VR-DXVK：同上的安全檢查，從 offset 起讀最多 cap 位元組（會一直變長的 log 接著讀，不必每次整份讀）。
  /// *file_size＝檔案目前長度；檔案比 offset 短（被重寫）就從頭讀，*restarted＝true
  read_e read_console_user_file_from(const std::filesystem::path &p, uint64_t offset, size_t cap, std::string &out, uint64_t *file_size, bool *restarted);

  /// §VR-SCAN-BACKGROUND：與 read_console_user_file 相同的安全檢查（模擬使用者身分、拒絕 reparse point、最終路徑比對、
  /// 大小上限），但不在記憶體留整份：在同一個已檢查的 handle 上一塊一塊（最多 chunk 位元組）讀，每塊交給 feed；
  /// 讀之前檢查 cancel，feed 回 false 提早停止。讀不到、不安全、超過 cap 或被取消回 false
  bool read_console_user_file_stream(const std::filesystem::path &p, size_t cap, size_t chunk, const std::function<bool(std::string_view)> &feed,
                                     const std::atomic<bool> *cancel);

  /// server 執行檔所在目錄
  std::filesystem::path server_install_dir();

  /// 建 protected 目錄（SY/BA 完全、BU 讀取＋執行）；已存在就驗 owner／非 reparse 後重設 DACL。nullopt＝成功，否則原因
  std::optional<std::string> make_protected_dir(const std::filesystem::path &p);

}  // namespace vr::platform::win_user
