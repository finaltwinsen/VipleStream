/**
 * @file src/platform/windows/nvprefs/undo_file.cpp
 * @brief Definitions for the nvidia undo file.
 */
// local includes
#include "undo_file.h"

// standard includes
#include <cwchar>
#include <string>
#include <vector>

// platform includes
#include <sddl.h>

namespace {

  using namespace nvprefs;

  // §REVIEW-1215 R013：undo 檔與目錄只允許 SYSTEM／Administrators 完全控制（protected DACL，不繼承 ProgramData 的 Users ACE）。
  // 還原流程以 SYSTEM 身分寫入 NVIDIA 全域設定，不能讓本機一般使用者改寫或獨占這個檔案。
  constexpr auto kSecureSddl = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)";

  // §REVIEW-1215 R013：server 也可以不提權直接執行（不是服務）。這時行程本身就是一般使用者，只給
  // SYSTEM／Administrators 的權限它自己也開不了檔，全域設定會永遠改不成。未提權時把「自己這個帳號」也算成可信：
  // 行程讀自己帳號擁有的檔案沒有跨越任何權限邊界；提權或以 SYSTEM 執行時這裡回空，只信 SYSTEM／Administrators。
  struct self_sid_t {
    std::vector<BYTE> buf;
    PSID sid = nullptr;
  };

  const self_sid_t &unelevated_self_sid() {
    static const self_sid_t cached = []() {
      self_sid_t r;
      HANDLE raw = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) {
        return r;
      }
      safe_handle token;
      token.reset(raw);
      TOKEN_ELEVATION elevation = {};
      DWORD len = 0;
      if (!GetTokenInformation(raw, TokenElevation, &elevation, sizeof(elevation), &len) || elevation.TokenIsElevated) {
        return r;
      }
      len = 0;
      GetTokenInformation(raw, TokenUser, nullptr, 0, &len);
      if (len == 0) {
        return r;
      }
      r.buf.resize(len);
      if (!GetTokenInformation(raw, TokenUser, r.buf.data(), len, &len)) {
        r.buf.clear();
        return r;
      }
      // 指標指進 buf 的堆積區塊；物件搬移時區塊位址不變。
      r.sid = reinterpret_cast<TOKEN_USER *>(r.buf.data())->User.Sid;
      return r;
    }();
    return cached;
  }

  bool make_secure_sd(safe_hlocal<PSECURITY_DESCRIPTOR> &sd) {
    std::wstring sddl = kSecureSddl;
    if (PSID self = unelevated_self_sid().sid) {
      LPWSTR sid_str = nullptr;
      if (!ConvertSidToStringSidW(self, &sid_str)) {
        return false;
      }
      sddl += L"(A;;FA;;;";
      sddl += sid_str;
      sddl += L")";
      LocalFree(sid_str);
    }
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) != FALSE;
  }

  bool apply_secure_dacl(HANDLE handle) {
    safe_hlocal<PSECURITY_DESCRIPTOR> sd;
    if (!make_secure_sd(sd)) {
      return false;
    }
    BOOL present = FALSE;
    PACL dacl = nullptr;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(sd.get(), &present, &dacl, &defaulted) || !present || !dacl) {
      return false;
    }
    return SetSecurityInfo(handle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr) == ERROR_SUCCESS;
  }

  bool is_trusted_sid(PSID sid) {
    if (!sid) {
      return false;
    }
    safe_sid system_sid;
    safe_sid admins_sid;
    SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
    if (!AllocateAndInitializeSid(&nt_authority, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &system_sid)) {
      return false;
    }
    if (!AllocateAndInitializeSid(&nt_authority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins_sid)) {
      return false;
    }
    if (EqualSid(sid, system_sid.get()) || EqualSid(sid, admins_sid.get())) {
      return true;
    }
    PSID self = unelevated_self_sid().sid;
    return self && EqualSid(sid, self);
  }

  // §REVIEW-1215 R013：目錄的擁有者不可信（例如先前由未提權的行程建立）時，把擁有者收回來再套受保護的 DACL，
  // 不直接失敗——否則這台機器的 undo 流程永遠走不通。收不回來（要不到 WRITE_OWNER）才算失敗。
  bool take_ownership(HANDLE handle) {
    if (PSID self = unelevated_self_sid().sid) {
      return SetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, self, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    }
    safe_sid admins_sid;
    SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
    if (!AllocateAndInitializeSid(&nt_authority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins_sid)) {
      return false;
    }
    return SetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, admins_sid.get(), nullptr, nullptr, nullptr) == ERROR_SUCCESS;
  }

  bool has_trusted_owner(HANDLE handle) {
    PSID owner = nullptr;
    safe_hlocal<PSECURITY_DESCRIPTOR> sd;
    const DWORD status = GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd);
    return status == ERROR_SUCCESS && is_trusted_sid(owner);
  }

  bool has_trusted_security(HANDLE handle) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    safe_hlocal<PSECURITY_DESCRIPTOR> sd;
    DWORD status = GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd);
    if (status != ERROR_SUCCESS || !is_trusted_sid(owner) || !dacl) {
      return false;
    }

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!GetSecurityDescriptorControl(sd.get(), &control, &revision) || !(control & SE_DACL_PROTECTED)) {
      return false;
    }

    ACL_SIZE_INFORMATION size_info = {};
    if (!GetAclInformation(dacl, &size_info, sizeof(size_info), AclSizeInformation) || size_info.AceCount == 0) {
      return false;
    }
    for (DWORD i = 0; i < size_info.AceCount; ++i) {
      void *ace = nullptr;
      if (!GetAce(dacl, i, &ace) || !ace) {
        return false;
      }
      const auto *header = static_cast<const ACE_HEADER *>(ace);
      if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
        return false;
      }
      auto *allowed = static_cast<ACCESS_ALLOWED_ACE *>(ace);
      if (!is_trusted_sid(reinterpret_cast<PSID>(&allowed->SidStart))) {
        return false;
      }
    }
    return true;
  }

  bool verify_file_handle(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(handle, &info)) {
      return false;
    }
    // §REVIEW-1215 R013：拒絕 reparse point、目錄與 hard link，避免還原／刪除跟著連結動到別的檔案
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
      return false;
    }
    if (info.nNumberOfLinks != 1) {
      return false;
    }
    // §REVIEW-1215 R013：未提權執行（不是服務）時行程本身就是一般使用者，沒有可以被借用的特權，
    // 只需要上面的連結檢查；ProgramData 下的資料夾與舊檔它也改不了權限。擁有者與 DACL 的要求只對提權的行程有意義。
    if (unelevated_self_sid().sid) {
      return true;
    }
    return has_trusted_security(handle);
  }

  bool secure_folder(const std::filesystem::path &folder_path, bool create) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(folder_path, ec);
    if (ec) {
      error_message("Couldn't inspect undo folder");
      return false;
    }
    if (!exists) {
      if (!create) {
        return true;
      }
      safe_hlocal<PSECURITY_DESCRIPTOR> sd;
      if (!make_secure_sd(sd)) {
        error_message("Couldn't build security descriptor for undo folder");
        return false;
      }
      SECURITY_ATTRIBUTES sa = {sizeof(sa), sd.get(), FALSE};
      if (!CreateDirectoryW(folder_path.c_str(), &sa) && GetLastError() != ERROR_ALREADY_EXISTS) {
        error_message("Couldn't create undo folder with protected permissions");
        return false;
      }
    }

    safe_handle dir_handle;
    const DWORD dir_share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD dir_flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    if (unelevated_self_sid().sid) {
      // §REVIEW-1215 R013：未提權時要不到 WRITE_DAC（資料夾通常是服務建的），原本整個 nvprefs 會因此停用。
      // 這裡只確認它是一般目錄、不是連結；見 verify_file_handle 的說明。
      const DWORD attrs = GetFileAttributesW(folder_path.c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        error_message("Undo folder is not a regular directory");
        return false;
      }
      return true;
    }
    // 先連 WRITE_OWNER 一起要（收回擁有者用）；要不到就退回只要 WRITE_DAC。
    bool can_write_owner = true;
    HANDLE handle = CreateFileW(folder_path.c_str(), GENERIC_READ | WRITE_DAC | WRITE_OWNER, dir_share, nullptr, OPEN_EXISTING, dir_flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      can_write_owner = false;
      handle = CreateFileW(folder_path.c_str(), GENERIC_READ | WRITE_DAC, dir_share, nullptr, OPEN_EXISTING, dir_flags, nullptr);
    }
    if (handle == INVALID_HANDLE_VALUE) {
      error_message("Couldn't open undo folder: " + std::to_string(GetLastError()));
      return false;
    }
    dir_handle.reset(handle);

    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(handle, &info)) {
      error_message("Couldn't inspect undo folder attributes");
      return false;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      error_message("Undo folder is not a regular directory");
      return false;
    }
    if (!has_trusted_owner(handle)) {
      if (!can_write_owner || !take_ownership(handle) || !has_trusted_owner(handle)) {
        error_message("Undo folder has an untrusted owner and ownership couldn't be taken");
        return false;
      }
      info_message("Took ownership of undo folder that had an untrusted owner");
    }
    if (!has_trusted_security(handle)) {
      if (!apply_secure_dacl(handle)) {
        error_message("Couldn't secure undo folder permissions: " + std::to_string(GetLastError()));
        return false;
      }
    }
    return true;
  }

  bool open_verified_read_write(const std::filesystem::path &path, safe_handle &out) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      return false;
    }
    if (!verify_file_handle(handle)) {
      CloseHandle(handle);
      return false;
    }
    out.reset(handle);
    return true;
  }

}  // namespace

namespace nvprefs {

  std::optional<undo_file_t> undo_file_t::open_existing_file(const std::filesystem::path &file_path, bool &access_denied, bool &in_use) {
    in_use = false;
    // §REVIEW-1215 R013：開啟前先確認目錄安全；檔案本身也必須不是連結、只有一個連結數，且擁有者／DACL 可信
    if (!secure_folder(file_path.parent_path(), false)) {
      access_denied = true;
      return std::nullopt;
    }

    undo_file_t file;
    HANDLE handle = CreateFileW(file_path.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      file.file_handle.reset(handle);
      file.file_path = file_path;
      if (!verify_file_handle(handle)) {
        // §REVIEW-1215 R013：權限、擁有者或連結不可信的檔案（包含舊版放寬給 Users 的 undo 檔）內容不能拿來還原，
        // 但留著會讓之後永遠建不出新的 undo 檔、全域設定再也改不成。目錄已確認安全，直接以這個 handle 刪掉
        // （handle 是以 FILE_FLAG_OPEN_REPARSE_POINT 開的，刪的是這個名稱本身，不會跟著連結刪到別的檔案），
        // 然後當成沒有 undo 檔。代價：舊版異常結束後緊接著升級的那一次，全域設定不會被還原。
        BY_HANDLE_FILE_INFORMATION info = {};
        FILE_DISPOSITION_INFO discard = {TRUE};
        if (GetFileInformationByHandle(handle, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            SetFileInformationByHandle(handle, FileDispositionInfo, &discard, sizeof(discard))) {
          error_message("Discarded undo file with unsafe permissions, owner, or links - its contents are not trusted");
          access_denied = false;
          return std::nullopt;
        }
        error_message("Refusing to use undo file with unsafe permissions, owner, or links, and couldn't discard it");
        access_denied = true;
        return std::nullopt;
      }
      access_denied = false;
      return file;
    } else {
      auto last_error = GetLastError();
      access_denied = (last_error != ERROR_FILE_NOT_FOUND && last_error != ERROR_PATH_NOT_FOUND);
      // §LD-019：undo 檔一律以獨占（share mode 0）開啟，改過全域設定的行程整個執行期間都握著它。
      // 同機另一個 server 行程（包含共用這個路徑的其他 Sunshine 系 server）還在跑時，這裡拿到的是
      // ERROR_SHARING_VIOLATION，不是打不開的殘檔。分開記錄；其餘錯誤印出錯誤碼，下次看 log 就能分辨。
      // 不會因此變成「沒有 undo 檔就改全域設定」：create_new_file 用 CREATE_NEW，檔案還在就失敗並回復設定。
      if (last_error == ERROR_SHARING_VIOLATION) {
        in_use = true;
        info_message("[VIPLE-NVPREFS] undo file is open in another process (error 32), not restoring from it now");
      } else if (access_denied) {
        error_message("[VIPLE-NVPREFS] couldn't open undo file, CreateFileW error: " + std::to_string(last_error));
      }
      return std::nullopt;
    }
  }

  std::optional<undo_file_t> undo_file_t::create_new_file(const std::filesystem::path &file_path) {
    if (!secure_folder(file_path.parent_path(), true)) {
      return std::nullopt;
    }

    safe_hlocal<PSECURITY_DESCRIPTOR> sd;
    if (!make_secure_sd(sd)) {
      error_message("Couldn't build security descriptor for undo file");
      return std::nullopt;
    }

    undo_file_t file;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd.get(), FALSE};
    HANDLE handle = CreateFileW(file_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | WRITE_DAC, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);

    if (handle != INVALID_HANDLE_VALUE) {
      file.file_handle.reset(handle);
      file.file_path = file_path;
      if (!apply_secure_dacl(handle) || !verify_file_handle(handle)) {
        error_message("Newly created undo file has unsafe attributes");
        file.delete_file();
        return std::nullopt;
      }
      return file;
    } else {
      return std::nullopt;
    }
  }

  bool undo_file_t::delete_file() {
    if (!file_handle) {
      // §REVIEW-1215 R013：替換後重開失敗時仍保有路徑，刪除前再嘗試重新開啟，不要留下無法清理的檔案
      if (file_path.empty() || !secure_folder(file_path.parent_path(), false) || !open_verified_read_write(file_path, file_handle)) {
        return false;
      }
    }

    FILE_DISPOSITION_INFO delete_file_info = {TRUE};
    if (SetFileInformationByHandle(file_handle.get(), FileDispositionInfo, &delete_file_info, sizeof(delete_file_info))) {
      file_handle.reset();
      file_path.clear();
      return true;
    } else {
      error_message("SetFileInformationByHandle(FileDispositionInfo) failed with error: " + std::to_string(GetLastError()));
      return false;
    }
  }

  bool undo_file_t::quarantine() {
    if (file_path.empty()) {
      return false;
    }
    // 自己的 handle 是獨佔開啟，先關掉才能改名。目錄只有可信帳號能寫，關掉到改名之間不會被別人換掉。
    file_handle.reset();
    const std::filesystem::path bad_path = file_path.wstring() + L".bad";
    if (!MoveFileExW(file_path.c_str(), bad_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      error_message("Couldn't move unreadable undo file aside: " + std::to_string(GetLastError()));
      return false;
    }
    file_path.clear();
    return true;
  }

  bool undo_file_t::write_undo_data(const undo_data_t &undo_data) {
    if (!file_handle) {
      // §REVIEW-1215 R013：上次替換後重開失敗時，下一次寫入前先嘗試重新開啟既有檔案
      if (file_path.empty() || !secure_folder(file_path.parent_path(), false) || !open_verified_read_write(file_path, file_handle)) {
        return false;
      }
    }

    std::string buffer;
    try {
      buffer = undo_data.write();
    } catch (...) {
      error_message("Couldn't serialize undo data");
      return false;
    }

    if (buffer.empty()) {
      error_message("Serialized undo data is empty");
      return false;
    }

    // §REVIEW-1215 R013：先寫同目錄暫存檔並 flush，再以 MoveFileEx 原子替換；避免截斷舊檔後崩潰造成兩份 undo 資料都消失
    safe_hlocal<PSECURITY_DESCRIPTOR> sd;
    if (!make_secure_sd(sd)) {
      error_message("Couldn't build security descriptor for temporary undo file");
      return false;
    }
    const std::filesystem::path temp_path = file_path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    SECURITY_ATTRIBUTES sa = {sizeof(sa), sd.get(), FALSE};
    HANDLE temp_handle = CreateFileW(temp_path.c_str(), GENERIC_WRITE | DELETE | WRITE_DAC, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (temp_handle == INVALID_HANDLE_VALUE) {
      error_message("Couldn't create temporary undo file");
      return false;
    }
    if (!apply_secure_dacl(temp_handle)) {
      error_message("Couldn't secure temporary undo file permissions");
      CloseHandle(temp_handle);
      DeleteFileW(temp_path.c_str());
      return false;
    }

    DWORD bytes_written = 0;
    if (!WriteFile(temp_handle, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_written, nullptr) || bytes_written != buffer.size()) {
      error_message("Couldn't write temporary undo file");
      CloseHandle(temp_handle);
      DeleteFileW(temp_path.c_str());
      return false;
    }

    if (!FlushFileBuffers(temp_handle)) {
      // §REVIEW-1215 R013：flush 失敗不可回報成功，否則呼叫端會在 undo 檔尚未落盤時就儲存全域設定
      error_message("Failed to flush temporary undo file");
      CloseHandle(temp_handle);
      DeleteFileW(temp_path.c_str());
      return false;
    }
    CloseHandle(temp_handle);

    file_handle.reset();
    if (!MoveFileExW(temp_path.c_str(), file_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      error_message("Couldn't replace undo file: " + std::to_string(GetLastError()));
      DeleteFileW(temp_path.c_str());
      // 保留舊檔：盡量重新開啟它，下一次仍可直接重寫
      open_verified_read_write(file_path, file_handle);
      return false;
    }

    if (!open_verified_read_write(file_path, file_handle)) {
      error_message("Couldn't reopen undo file after replacing it");
      return false;
    }
    return true;
  }

  std::optional<undo_data_t> undo_file_t::read_undo_data() {
    if (!file_handle) {
      return std::nullopt;
    }

    LARGE_INTEGER zero_offset = {};
    if (!SetFilePointerEx(file_handle.get(), zero_offset, nullptr, FILE_BEGIN)) {
      error_message("Couldn't seek to beginning of undo file");
      return std::nullopt;
    }

    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(file_handle.get(), &file_size)) {
      error_message("Couldn't get undo file size");
      return std::nullopt;
    }

    if (file_size.QuadPart <= 0 || file_size.QuadPart > 1024) {
      error_message("Undo file size is invalid or unexpectedly large, aborting");
      return std::nullopt;
    }

    std::vector<char> buffer(static_cast<size_t>(file_size.QuadPart));
    DWORD bytes_read = 0;
    if (!ReadFile(file_handle.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read, nullptr) || bytes_read != buffer.size()) {
      error_message("Couldn't read undo file");
      return std::nullopt;
    }

    undo_data_t undo_data;
    if (!undo_data.read(buffer)) {
      error_message("Couldn't parse undo file");
      return std::nullopt;
    }
    return undo_data;
  }

}  // namespace nvprefs
