/**
 * @file src/platform/windows/fs_picker.cpp
 * @brief Windows native file picker — spawn viple-fs-picker.exe helper into
 *        active user session (LocalSystem path) or in-proc fallback.
 *
 * §N.x 2026-05-26 — 由 viplestream-server.exe（LocalSystem context）直接
 * in-process 開 IFileOpenDialog 會踩到：
 *   - dialog 內部 shell32 worker thread 不繼承 main thread 的
 *     ImpersonateLoggedOnUser token，仍以 SYSTEM token 查 known-folder
 *     「Desktop」→ 解到 systemprofile\Desktop → shell verify 失敗
 *     → 跳「位置無法使用」警示窗。SetErrorMode SEM_FAILCRITICALERRORS
 *     不會被該 popup 抓到。
 *   - 主 thread impersonation 本身能讓 SetFolder 的 user path 正常顯示，
 *     但解決不了 worker thread 的 popup。
 *
 * 解：把整個 dialog 搬到獨立 helper 子程序 viple-fs-picker.exe，由本
 * fs_picker 透過 platf::run_command 的 CreateProcessAsUserW 路徑 spawn
 * 進 active console user 的 session。helper 整個 process token = user，
 * 所有 shell 內部 lookups 都解到 user 真實 profile。
 *
 * Helper IPC：argv 帶 --result <utf8 temp_path>，dialog 結果寫入該檔案
 * （UTF-8 path 或空字串 for cancel）。caller 等子程序結束後讀檔。
 */

#define WIN32_LEAN_AND_MEAN

#include "src/fs_picker.h"
#include "src/file_transfer.h"
#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/platform/common.h"  // platf::run_command
#include "misc.h"  // platf::retrieve_users_token / impersonation_guard

#include <boost/process/v1.hpp>
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/environment.hpp>
#include <boost/filesystem.hpp>

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>

#include <chrono>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>

namespace bp = boost::process::v1;

namespace fs_picker {

  namespace {

    std::wstring utf8_to_wide(const std::string &s) {
      if (s.empty()) return {};
      int len = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
      if (len <= 0) return {};
      std::wstring w(static_cast<std::size_t>(len - 1), L'\0');
      ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
      return w;
    }

    std::string wide_to_utf8(const std::wstring &s) {
      if (s.empty()) return {};
      int len = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
      if (len <= 0) return {};
      std::string out(static_cast<std::size_t>(len), '\0');
      if (::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr) != len) {
        return {};
      }
      return out;
    }

    /**
     * 找到跟本 process exe 同層的 viple-fs-picker.exe 絕對路徑。
     * 取不到回傳空（caller 走 in-proc fallback）。
     */
    std::wstring locate_helper_exe() {
      wchar_t mod[MAX_PATH] = {};
      DWORD n = ::GetModuleFileNameW(nullptr, mod, MAX_PATH);
      if (n == 0 || n >= MAX_PATH) {
        return {};
      }
      std::filesystem::path p {mod};
      p.replace_filename(L"viple-fs-picker.exe");
      std::error_code ec;
      if (!std::filesystem::exists(p, ec) || ec) {
        return {};
      }
      return p.wstring();
    }

    /**
     * 產生唯一 temp 檔路徑（wide）：C:\Windows\Temp\viple-picker-<rand>.txt
     * SYSTEM 與 user 都讀得到的位置；不用 user TEMP 因為 SYSTEM 不一定能讀。
     */
    std::wstring make_temp_result_path() {
      thread_local std::mt19937_64 rng {std::random_device {}()};
      std::wostringstream oss;
      // §REVIEW-1103：Windows 不一定裝在 C 槽，改查系統目錄（取不到才退回 C:\Windows）。
      // §REVIEW-1215 R012：改用 W 版 API，避免非 ASCII 系統目錄混入 ANSI 位元組。
      wchar_t win_dir[MAX_PATH] {};
      UINT win_len = ::GetSystemWindowsDirectoryW(win_dir, MAX_PATH);
      oss << ((win_len > 0 && win_len < MAX_PATH) ? std::wstring(win_dir, win_len) : std::wstring(L"C:\\Windows"))
          << L"\\Temp\\viple-picker-"
          << ::GetCurrentProcessId() << L"-"
          << std::hex << rng() << L".txt";
      return oss.str();
    }

    /**
     * 讀 helper 寫的結果檔。§REVIEW-1215 R012：拒絕 reparse point／目錄並限制大小，
     * 不讓使用者工作階段中的其他行程用符號連結或巨量檔案干擾 server。
     * 共用模式照原本 ifstream 的行為全開：防毒或索引服務正好開著結果檔時，獨佔開啟會失敗、
     * 被當成使用者取消。
     */
    std::string read_result_file(const std::wstring &path) {
      HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        return {};
      }
      struct handle_closer {
        HANDLE h;
        ~handle_closer() { ::CloseHandle(h); }
      } closer {h};

      FILE_ATTRIBUTE_TAG_INFO tag {};
      if (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag)) ||
          (tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        return {};
      }
      LARGE_INTEGER size {};
      if (!::GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 256 * 1024) {
        return {};
      }
      std::string out(static_cast<std::size_t>(size.QuadPart), '\0');
      if (!out.empty()) {
        DWORD read = 0;
        if (!::ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &read, nullptr) ||
            read != static_cast<DWORD>(out.size())) {
          return {};
        }
      }
      return out;
    }

    bool open_selected_file_as_current_user(const std::filesystem::path &p) {
      HANDLE h = ::CreateFileW(p.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        return false;
      }
      struct handle_closer {
        HANDLE h;
        ~handle_closer() { ::CloseHandle(h); }
      } closer {h};
      if (::GetFileType(h) != FILE_TYPE_DISK) {
        return false;
      }
      FILE_ATTRIBUTE_TAG_INFO tag {};
      if (!::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
        return false;
      }
      if (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return false;
      }
      // §REVIEW-1215 R012：只拒絕會把路徑導到別處的 reparse point（符號連結、掛載點）。雲端同步的佔位檔、
      // 重複資料刪除等也是 reparse point，但路徑指的仍是檔案本身，不可一併拒絕。
      if ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(tag.ReparseTag)) {
        return false;
      }
      return true;
    }

    /**
     * §REVIEW-1215 R012：helper 和使用者同權杖，結果字串本身不可信。以互動使用者的權杖（非 SYSTEM）
     * 驗證選到的檔案確實是一般檔案且使用者讀得到，避免本機使用者借 SYSTEM server 讀取無權存取的檔案。
     */
    bool verify_selected_file_readable_by_user(const std::filesystem::path &p) {
      if (!platf::is_running_as_system()) {
        return open_selected_file_as_current_user(p);
      }
      HANDLE user_token = platf::retrieve_users_token(false);
      if (!user_token) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: cannot obtain interactive user token to validate selection";
        return false;
      }
      struct token_closer {
        HANDLE h;
        ~token_closer() { ::CloseHandle(h); }
      } closer {user_token};
      platf::impersonation_guard impersonation {user_token};
      if (!impersonation.valid()) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: failed to impersonate user for selection validation err=" << impersonation.error();
        return false;
      }
      return open_selected_file_as_current_user(p);
    }

    /**
     * 依據 Windows CommandLineToArgvW 規範安全跳脫與雙引號包裝單一 argv。
     * 正確處理內部雙引號與結尾反斜線，防止引數截斷與命令引數注入（CWE-88）。

     */
    std::string quote_arg(const std::string &s) {
      std::string result = "\"";
      int backslashes = 0;
      for (char c : s) {
        if (c == '\\') {
          ++backslashes;
        } else if (c == '"') {
          result.append(backslashes * 2 + 1, '\\');
          result.push_back('"');
          backslashes = 0;
        } else {
          result.append(backslashes, '\\');
          result.push_back(c);
          backslashes = 0;
        }
      }
      result.append(backslashes * 2, '\\');
      result.push_back('"');
      return result;
    }

    /**
     * 用 helper 子程序展開 dialog；阻塞等結果。回傳 path 或 nullopt。
     */
    std::optional<std::filesystem::path>
    pick_via_helper(const std::wstring &helper_exe_w, const open_options &opts) {
      // §REVIEW-1215 R012：明確轉 UTF-8，不依賴 std::filesystem::path::string() 的實作字碼頁。
      std::string helper_exe_utf8 = wide_to_utf8(helper_exe_w);
      if (helper_exe_utf8.empty()) {
        return std::nullopt;
      }

      // 決定 starting folder：caller 指定 > 互動使用者 Downloads。
      std::string default_dir_utf8 = opts.default_dir;
      if (default_dir_utf8.empty()) {
        default_dir_utf8 = wide_to_utf8(file_transfer::manager::downloads_dir().wstring());
      }

      std::wstring result_path_w = make_temp_result_path();
      std::string result_path = wide_to_utf8(result_path_w);
      if (result_path.empty()) {
        return std::nullopt;
      }
      struct temp_file_guard {
        std::wstring path;
        ~temp_file_guard() {
          if (!path.empty()) {
            ::DeleteFileW(path.c_str());
          }
        }
      } guard {result_path_w};

      std::string cmd = quote_arg(helper_exe_utf8) +
                        " --result " + quote_arg(result_path) +
                        " --title " + quote_arg(opts.title) +
                        " --dir " + quote_arg(default_dir_utf8);

      BOOST_LOG(info) << "[VIPLE-XFER] fs_picker: spawning helper "
                      << helper_exe_utf8 << " result=" << result_path;

      // §REVIEW-1103：boost::filesystem 把窄字串當 ANSI，交 UTF-8 遇到非 ASCII 安裝路徑會亂掉；直接給寬字串。
      boost::filesystem::path work_dir {std::filesystem::path(helper_exe_w).parent_path().wstring()};
      bp::environment env;  // empty — run_command merges user env for SYSTEM->user spawn
      std::error_code ec;

      // interactive=false → CREATE_NO_WINDOW（不要 console 黑窗）。
      // helper 已是 WIN32 subsystem，IFileOpenDialog 自己會建 GUI window，
      // 跟 console flag 無關。
      auto child = platf::run_command(false, false, cmd, work_dir, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: spawn failed: " << utf_utils::errmsg(ec);

        return std::nullopt;
      }

      // 阻塞等子程序結束。helper 應該很快 (使用者按確定/取消)。
      child.wait();
      int rc = child.exit_code();

      // 讀 result 檔。helper 一進門就 truncate-write empty file，所以即使
      // helper 提早 crash 也不會讀到 stale 內容。
      std::string picked_path = read_result_file(result_path_w);

      BOOST_LOG(info) << "[VIPLE-XFER] fs_picker: helper rc=" << rc
                      << " path_len=" << picked_path.size();

      if (rc != 0 || picked_path.empty()) {
        // rc=1 cancel; rc=2 error；統一 nullopt
        return std::nullopt;
      }
      // §REVIEW-1215 R012：內嵌 NUL 會讓後面轉寬字串時被截斷，直接拒絕。
      if (picked_path.find('\0') != std::string::npos) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: rejecting result with embedded NUL";
        return std::nullopt;
      }

      // helper 寫 UTF-8 string；轉 wide path
      std::wstring wpath = utf8_to_wide(picked_path);
      if (wpath.empty()) {
        return std::nullopt;
      }
      std::filesystem::path picked {wpath};
      if (!picked.is_absolute()) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: rejecting non-absolute selection";
        return std::nullopt;
      }
      if (!verify_selected_file_readable_by_user(picked)) {
        BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: rejecting selection not readable by interactive user";
        return std::nullopt;
      }
      return picked;
    }

    /**
     * In-process fallback：本程序 token 已是 user（非 SYSTEM）時直接開 dialog。
     * 也用於 helper exe 找不到的場景（cap 降級而非完全失敗）。
     */
    std::optional<std::filesystem::path>
    pick_in_process(const open_options &opts) {
      HRESULT hr_init = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
      bool com_owned = SUCCEEDED(hr_init);
      bool com_ok = com_owned || hr_init == RPC_E_CHANGED_MODE;
      if (!com_ok) {
        BOOST_LOG(warning) << "[VIPLE-XFER] CoInitializeEx failed hr=0x" << std::hex << hr_init;
        return std::nullopt;
      }

      auto co_cleanup = [&]() { if (com_owned) ::CoUninitialize(); };

      IFileOpenDialog *dlg = nullptr;
      HRESULT hr = ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                      IID_IFileOpenDialog, reinterpret_cast<void **>(&dlg));
      if (FAILED(hr) || !dlg) {
        BOOST_LOG(warning) << "[VIPLE-XFER] CoCreateInstance(FileOpenDialog) failed hr=0x" << std::hex << hr;
        co_cleanup();
        return std::nullopt;
      }

      if (!opts.title.empty()) {
        auto wt = utf8_to_wide(opts.title);
        dlg->SetTitle(wt.c_str());
      }

      std::wstring start_dir;
      if (!opts.default_dir.empty()) {
        start_dir = utf8_to_wide(opts.default_dir);
      } else {
        start_dir = file_transfer::manager::downloads_dir().wstring();
      }
      if (!start_dir.empty()) {
        IShellItem *folder = nullptr;
        if (SUCCEEDED(::SHCreateItemFromParsingName(start_dir.c_str(), nullptr,
                                                    IID_IShellItem,
                                                    reinterpret_cast<void **>(&folder)))) {
          dlg->SetFolder(folder);
          folder->Release();
        }
      }

      DWORD opts_mask = 0;
      if (SUCCEEDED(dlg->GetOptions(&opts_mask))) {
        dlg->SetOptions(opts_mask | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
      }

      HRESULT show_hr = dlg->Show(nullptr);
      std::optional<std::filesystem::path> out;
      if (show_hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        // cancel: silent nullopt
      } else if (SUCCEEDED(show_hr)) {
        IShellItem *result = nullptr;
        if (SUCCEEDED(dlg->GetResult(&result)) && result) {
          PWSTR path_w = nullptr;
          if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path_w)) && path_w) {
            out = std::filesystem::path(std::wstring(path_w));
            ::CoTaskMemFree(path_w);
          }
          result->Release();
        }
      } else {
        BOOST_LOG(warning) << "[VIPLE-XFER] IFileOpenDialog::Show failed hr=0x" << std::hex << show_hr;
      }

      dlg->Release();
      co_cleanup();
      return out;
    }

  }  // namespace

  std::optional<std::filesystem::path> pick_open_file(const open_options &opts) {
    // §N.x 2026-05-26 — 優先走 helper 子程序路徑（不論本 process 是不是 SYSTEM，
    // CreateProcessAsUserW 都會把 helper 重新搬到 active console user session
    // 內，給的 process token = user，徹底避開 LocalSystem shell32 worker thread
    // 解到 systemprofile\Desktop 的問題）。
    //
    // helper exe 不存在時 fallback 到 in-process dialog（會碰到 systemprofile
    // 警示窗，但至少 dialog 還能用）。
    std::wstring helper_exe = locate_helper_exe();
    if (!helper_exe.empty()) {
      auto picked = pick_via_helper(helper_exe, opts);
      if (picked) {
        return picked;
      }
      // helper rc != 0 — 可能取消，可能 error；統一回 nullopt 不再做 fallback
      // （fallback 在「使用者按取消」也會二次彈窗，不合常理）。
      return std::nullopt;
    }

    BOOST_LOG(warning) << "[VIPLE-XFER] fs_picker: helper exe not found, using in-process fallback";
    return pick_in_process(opts);
  }

}  // namespace fs_picker
