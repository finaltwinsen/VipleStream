/**
 * @file src/media_share_at.h
 * @brief §REVIEW-1213 H6：分享資料夾的遞迴刪除／複製，一律「以持有的目錄 handle 相對開檔」。
 *
 * 原本的 erase_tree／copy_tree 每一層都拿完整路徑重新開檔，只在展開目錄時檢查「現在還不是連結」。檢查之後、真的刪或
 * 複製子項之前，對分享資料夾有寫入權的本機使用者可以把子資料夾換成 junction／符號連結，服務（Windows 是 SYSTEM）就沿著
 * 它刪掉或讀出分享根以外的檔案、或把複製的檔案寫到任意位置。
 *
 * 這裡的做法：
 * - 從分享根開一個目錄 handle（Windows 會確認開到的就是設定的那個資料夾，見 opened_in_place），之後每一層都用上一層的
 *   handle 相對開檔，而且不跟隨連結：
 *   Windows 用 NtCreateFile 的 OBJECT_ATTRIBUTES.RootDirectory＋FILE_OPEN_REPARSE_POINT，開到之後用同一個 handle 讀屬性，
 *   是 reparse point 就當成連結（刪除只刪連結本身、複製略過）；POSIX 用 openat／fstatat／unlinkat／mkdirat 加
 *   O_NOFOLLOW／AT_SYMLINK_NOFOLLOW。
 * - 列目錄用持有的 handle（Windows 的 FileFullDirectoryInfo、POSIX 的 fdopendir），不再用路徑重開。
 * - Windows 刪除用開檔時拿到的同一個 handle 設 disposition，不再「放掉 handle 再用路徑 RemoveDirectoryW」。
 * - 複製的目的目錄用建立時拿到的 handle 一路用到底（FILE_CREATE｜FILE_DIRECTORY_FILE）。2026-12-13 實測：持有的空目錄被
 *   別人用 FSCTL_SET_REPARSE_POINT 原地變成 junction 之後，相對它建立子項會回 STATUS_REPARSE_POINT_NOT_RESOLVED，
 *   不會跟著 junction 跑出去；目錄被改名移走、原地放一個同名 junction 時，相對開檔仍落在原本那個目錄裡。
 * - 每層持有兩個 handle，樹太深會吃光行程的 handle／fd 上限（連 socket 都開不了），所以限制深度。
 *
 * 這個標頭不依賴 config／logging，取消、進度、系統錯誤字串都由呼叫端傳進來，單元測試可以單獨編。
 * T60：刪除、複製、改名（rename_in_place）、mkdir、計數（count_items／count_bytes）、列目錄（list）與
 * /viple/media/file 的讀檔都走持有的 handle 相對開檔；resolve() 只留作第一道檢查（會把分享內部的連結正規化到
 * 真正的目的路徑，開檔端再從分享根不跟隨連結逐層開到那個路徑，所以既有的「連結指向分享內可讀、指向分享外不可讀」
 * 不變，檢查之後被換成連結也穿不出去）。2.1.123 起縮圖／轉檔外部行程也改用已驗證的 handle 供應內容（media_share.h 的
 * open_external_file／make_external_source）：Linux 繼承獨立 fd 給 /proc/self/fd/3，Windows 在 handle 與上層目錄都不允許
 * 刪除／改名（share mode 不含 DELETE）期間交出由 handle 查出的真實路徑。仍是路徑式、沒有在這裡處理的：resolve() 本身
 * （只當第一道檢查）、列目錄時單一連結項目為了維持舊顯示用 fs::status 看目標型別（不讀內容）、檔案操作前的
 * locate_source／locate_dir／classify 等檢查。
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>

  #include "platform/windows/final_path.h"
#else
  #include <cerrno>
  #include <dirent.h>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <sys/time.h>
  #include <unistd.h>
#endif

namespace media_share::at {

  namespace fs = std::filesystem;

  // 刪除／複製可以展開的最深層數（目錄層數，不是待處理項目數）。刪除每層持有 2 個 handle（項目本身＋列目錄用），
  // 複製每層 2 個（來源＋目的），128 層＝最多約 256 個，遠低於 Linux 預設的 1024。
  constexpr std::size_t k_max_depth = 128;

  struct env_t {
    // 系統錯誤轉成給 client 的字串。Windows 傳 Win32 錯誤碼，POSIX 傳 errno。沒給時用 "failed: error N"。
    std::function<std::string(unsigned long)> sys_error;
    // 沒給＝不可取消
    std::function<bool()> cancelled;
    // 刪除：每刪掉（或發現已經不在）一個項目加 1；複製：寫出的位元組數
    std::function<void(std::uint64_t)> add_done;
    // 只給單元測試用：在競爭的時間窗呼叫，測試在裡面換 junction／symlink 或改名掉包。
    //   "erase:listed"      刪除時，一個目錄已經持有 handle 並列完子項、還沒處理任何子項
    //   "copy:dst_created"  複製時，目的目錄剛建好並持有 handle、還沒列來源
    //   "copy:listed"       複製時，來源目錄已經列完子項、還沒處理任何子項
    // 第二個參數是這個目錄相對於操作起點的路徑（起點本身是空的）。
    std::function<void(const char *, const fs::path &)> stage;
  };

  inline std::string sys_err(const env_t &env, unsigned long code) {
    if (env.sys_error) {
      return env.sys_error(code);
    }
    return "failed: error " + std::to_string(code);
  }

  inline bool is_cancelled(const env_t &env) {
    return env.cancelled && env.cancelled();
  }

  inline void add_done(const env_t &env, std::uint64_t n) {
    if (env.add_done) {
      env.add_done(n);
    }
  }

  inline void stage(const env_t &env, const char *name, const fs::path &rel) {
    if (env.stage) {
      env.stage(name, rel);
    }
  }

  enum class kind_e {
    missing,
    link,  // 符號連結、junction、其他 reparse point（含 Windows 的掛載點）
    dir,
    file,
    other,  // FIFO、裝置等（只有 POSIX 會出現）
  };

#ifdef _WIN32
  using name_t = std::wstring;

  struct handle_t {
    HANDLE h = INVALID_HANDLE_VALUE;
    handle_t() = default;
    explicit handle_t(HANDLE x):
        h(x) {}
    ~handle_t() {
      reset();
    }
    handle_t(const handle_t &) = delete;
    handle_t &operator=(const handle_t &) = delete;
    handle_t(handle_t &&o) noexcept:
        h(o.h) {
      o.h = INVALID_HANDLE_VALUE;
    }
    handle_t &operator=(handle_t &&o) noexcept {
      if (this != &o) {
        reset();
        h = o.h;
        o.h = INVALID_HANDLE_VALUE;
      }
      return *this;
    }
    void reset() {
      if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        CloseHandle(h);
      }
      h = INVALID_HANDLE_VALUE;
    }
    bool valid() const {
      return h != INVALID_HANDLE_VALUE && h != nullptr;
    }
  };

  namespace nt {
    // 自己宣告 ntdll 的型別與常數：MinGW 與 MSVC 的 winternl.h 內容不一樣，不依賴它。
    struct unicode_string_t {
      USHORT Length;
      USHORT MaximumLength;
      PWSTR Buffer;
    };

    struct object_attributes_t {
      ULONG Length;
      HANDLE RootDirectory;
      unicode_string_t *ObjectName;
      ULONG Attributes;
      PVOID SecurityDescriptor;
      PVOID SecurityQualityOfService;
    };

    struct io_status_block_t {
      union {
        LONG Status;
        PVOID Pointer;
      };

      ULONG_PTR Information;
    };

    using nt_create_file_t = LONG(NTAPI *)(PHANDLE, ACCESS_MASK, object_attributes_t *, io_status_block_t *, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    using rtl_nt_status_to_dos_error_t = ULONG(NTAPI *)(LONG);

    constexpr ULONG k_obj_case_insensitive = 0x00000040;
    constexpr ULONG k_file_open = 0x00000001;
    constexpr ULONG k_file_create = 0x00000002;
    constexpr ULONG k_file_directory_file = 0x00000001;
    constexpr ULONG k_file_sequential_only = 0x00000004;
    constexpr ULONG k_file_synchronous_io_nonalert = 0x00000020;
    constexpr ULONG k_file_non_directory_file = 0x00000040;
    constexpr ULONG k_file_open_reparse_point = 0x00200000;

    constexpr LONG k_status_object_name_collision = static_cast<LONG>(0xC0000035);
    constexpr LONG k_status_object_name_not_found = static_cast<LONG>(0xC0000034);
    constexpr LONG k_status_object_path_not_found = static_cast<LONG>(0xC000003A);
    constexpr LONG k_status_delete_pending = static_cast<LONG>(0xC0000056);

    inline nt_create_file_t create_file_fn() {
      static const auto fn = reinterpret_cast<nt_create_file_t>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile")));
      return fn;
    }

    inline ULONG to_dos(LONG status) {
      static const auto fn = reinterpret_cast<rtl_nt_status_to_dos_error_t>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError")));
      return fn ? fn(status) : ERROR_GEN_FAILURE;
    }

    // FileDispositionInfoEx（Windows 10 1809 起；MinGW 的標頭可能沒有）
    constexpr int k_file_disposition_info_ex = 21;
    constexpr int k_file_full_directory_info = 14;
    constexpr int k_file_full_directory_restart_info = 15;
    constexpr DWORD k_disp_delete = 0x00000001;
    constexpr DWORD k_disp_posix_semantics = 0x00000002;
    constexpr DWORD k_disp_ignore_readonly = 0x00000010;

    struct disposition_ex_t {
      DWORD Flags;
    };

    struct full_dir_info_t {
      ULONG NextEntryOffset;
      ULONG FileIndex;
      LARGE_INTEGER CreationTime;
      LARGE_INTEGER LastAccessTime;
      LARGE_INTEGER LastWriteTime;
      LARGE_INTEGER ChangeTime;
      LARGE_INTEGER EndOfFile;
      LARGE_INTEGER AllocationSize;
      ULONG FileAttributes;
      ULONG FileNameLength;
      ULONG EaSize;
      WCHAR FileName[1];
    };
  }  // namespace nt

  enum class reason_e {
    ok,
    missing,
    exists,
    changed,  // 中途碰到 reparse point、或型別跟預期不符
    error,
  };

  // 相對 root 開 name（name 空＝重開 root 自己）。不跟隨 reparse point。
  inline reason_e nt_open(HANDLE root, const name_t &name, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options, ULONG attrs, handle_t *out, unsigned long *code) {
    *code = 0;
    const auto fn = nt::create_file_fn();
    if (!fn) {
      *code = ERROR_PROC_NOT_FOUND;
      return reason_e::error;
    }
    if (name.size() * sizeof(wchar_t) > 0xFFF0) {
      *code = ERROR_FILENAME_EXCED_RANGE;
      return reason_e::error;
    }
    nt::unicode_string_t us {};
    us.Buffer = const_cast<PWSTR>(name.c_str());
    us.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    us.MaximumLength = us.Length;
    nt::object_attributes_t oa {};
    oa.Length = sizeof(oa);
    oa.RootDirectory = root;
    oa.ObjectName = &us;
    oa.Attributes = nt::k_obj_case_insensitive;
    nt::io_status_block_t io {};
    HANDLE h = nullptr;
    const LONG st = fn(&h, access | SYNCHRONIZE, &oa, &io, nullptr, attrs, share, disposition, options | nt::k_file_synchronous_io_nonalert | nt::k_file_open_reparse_point, nullptr, 0);
    if (st >= 0) {
      *out = handle_t(h);
      return reason_e::ok;
    }
    if (st == nt::k_status_object_name_not_found || st == nt::k_status_object_path_not_found || st == nt::k_status_delete_pending) {
      return reason_e::missing;
    }
    if (st == nt::k_status_object_name_collision) {
      return reason_e::exists;
    }
    *code = nt::to_dos(st);
    switch (*code) {
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        return reason_e::missing;
      case ERROR_ALREADY_EXISTS:
      case ERROR_FILE_EXISTS:
        return reason_e::exists;
      // 父目錄（我們持有的 handle）被原地換成 reparse point、或路徑中碰到連結：一律當成「中途被換掉」，不依賴特定 NTSTATUS
      case ERROR_CANT_RESOLVE_FILENAME:
      case ERROR_CANT_ACCESS_FILE:
      case ERROR_STOPPED_ON_SYMLINK:
      case ERROR_REPARSE_TAG_INVALID:
      case ERROR_REPARSE_TAG_MISMATCH:
      case ERROR_NOT_A_REPARSE_POINT:
      case ERROR_DIRECTORY:  // STATUS_NOT_A_DIRECTORY／STATUS_FILE_IS_A_DIRECTORY
        return reason_e::changed;
      default:
        break;
    }
    if (st == static_cast<LONG>(0xC0000280) /* REPARSE_POINT_NOT_RESOLVED */ || st == static_cast<LONG>(0x8000002D) /* STOPPED_ON_SYMLINK */ ||
        st == static_cast<LONG>(0xC000050B) /* REPARSE_POINT_ENCOUNTERED */ || st == static_cast<LONG>(0xC0000103) /* NOT_A_DIRECTORY */ ||
        st == static_cast<LONG>(0xC00000BA) /* FILE_IS_A_DIRECTORY */) {
      return reason_e::changed;
    }
    return reason_e::error;
  }

  inline bool handle_attrs(HANDLE h, DWORD *attrs) {
    FILE_ATTRIBUTE_TAG_INFO tag {};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
      return false;
    }
    *attrs = tag.FileAttributes;
    return true;
  }

  // §REVIEW T50a：舊式 disposition fallback 清掉唯讀屬性後刪不掉時，透過同一個 handle 把唯讀屬性加回去
  // （與 client mediamovefs.cpp 的 restoreReadOnly 一致；不跟隨連結，由呼叫端確保 handle 不是連結）。
  inline void restore_readonly_handle(HANDLE h) {
    FILE_BASIC_INFO cur {};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &cur, sizeof(cur))) {
      return;
    }
    if (cur.FileAttributes & FILE_ATTRIBUTE_READONLY) {
      return;
    }
    cur.FileAttributes |= FILE_ATTRIBUTE_READONLY;
    SetFileInformationByHandle(h, FileBasicInfo, &cur, sizeof(cur));
  }

  // 開著的 handle 現在的完整路徑
  inline std::wstring final_path_of(HANDLE h, DWORD flags) {
    return platf::final_path::of_handle(h, flags);
  }

  /**
   * §REVIEW-1224 S2-4：開到的（h）是不是設定的那個資料夾本身，不是經過連結（junction、符號連結）到了別的地方。
   *
   * 不看連結是誰建的，位置不同就不算。比對的是持有的 handle，所以檢查完再換掉也沒有用。
   * 短檔名、大小寫、斜線、subst 的磁碟機、掛在資料夾底下的磁碟區都視為同一個位置。
   * 網路路徑，以及拿不到最終路徑的磁碟（部分第三方檔案系統）無從比對，照舊放行。
   */
  inline bool opened_in_place(HANDLE h, const fs::path &configured) {
    const auto expand = [](const std::wstring &in, auto fn) {
      std::wstring buf(1024, L'\0');
      for (int tries = 0; tries < 4; tries++) {
        const DWORD n = fn(in.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
          return in;
        }
        if (n < buf.size()) {
          buf.resize(n);
          return buf;
        }
        buf.resize(static_cast<std::size_t>(n) + 1);
      }
      return in;
    };
    const auto full = expand(configured.wstring(), [](const wchar_t *in, wchar_t *out, DWORD size) {
      return GetFullPathNameW(in, size, out, nullptr);
    });
    const auto has_prefix = [&](const wchar_t *prefix) {
      const std::wstring p(prefix);
      return full.size() >= p.size() && CompareStringOrdinal(full.data(), static_cast<int>(p.size()), p.data(), static_cast<int>(p.size()), TRUE) == CSTR_EQUAL;
    };
    std::size_t root_len = 3;  // X:\ 或 \\?\X:\、\\?\Volume{…}\ 的長度
    const bool device_form = has_prefix(L"\\\\?\\") || has_prefix(L"\\\\.\\");
    if (device_form && !has_prefix(L"\\\\?\\UNC\\")) {
      const auto slash = full.find(L'\\', 4);
      root_len = slash == std::wstring::npos ? full.size() : slash + 1;
    } else if (full.size() < 3 || full[1] != L':' || full[2] != L'\\') {
      return true;  // 網路路徑
    }
    const auto root = full.substr(0, root_len);
    if (GetDriveTypeW(root.c_str()) == DRIVE_REMOTE) {
      return true;
    }
    const auto below_root = [root_len](const std::wstring &path) {
      auto rel = path.size() > root_len ? path.substr(root_len) : std::wstring {};
      while (!rel.empty() && rel.back() == L'\\') {
        rel.pop_back();
      }
      return rel;
    };
    const auto same = [](std::wstring base, const std::wstring &rel, const std::wstring &got) {
      while (!base.empty() && base.back() == L'\\') {
        base.pop_back();
      }
      if (!rel.empty()) {
        base += L'\\' + rel;
      }
      return base.size() == got.size() && CompareStringOrdinal(base.data(), static_cast<int>(base.size()), got.data(), static_cast<int>(got.size()), TRUE) == CSTR_EQUAL;
    };
    const handle_t root_handle {CreateFileW(root.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
    bool compared = false;
    // 開檔時的名稱便宜，平常第一次就對得上；設定裡寫的是短檔名時，兩邊都展開成長檔名再比一次
    for (const DWORD name_flag : {static_cast<DWORD>(FILE_NAME_OPENED), static_cast<DWORD>(FILE_NAME_NORMALIZED)}) {
      const auto rel = below_root(name_flag == FILE_NAME_OPENED ? full : expand(full, [](const wchar_t *in, wchar_t *out, DWORD size) {
        return GetLongPathNameW(in, out, size);
      }));
      // 裝置路徑：以磁碟機根目錄現在的位置為基準，所以 subst 的磁碟機也對得上
      const auto base = root_handle.valid() ? final_path_of(root_handle.h, VOLUME_NAME_NT | name_flag) : std::wstring {};
      if (const auto got = final_path_of(h, VOLUME_NAME_NT | name_flag); !base.empty() && !got.empty()) {
        compared = true;
        if (same(base, rel, got)) {
          return true;
        }
      }
      // 磁碟機代號的路徑：沒有代號、掛在資料夾底下的磁碟區，系統回的就是掛載的那個資料夾
      if (const auto got = final_path_of(h, VOLUME_NAME_DOS | name_flag); !got.empty()) {
        compared = true;
        if (same(device_form ? root : L"\\\\?\\" + root, rel, got)) {
          return true;
        }
      }
    }
    return !compared;
  }

  constexpr ULONG k_share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  // 要交給外部程式用真實路徑時，自己和上層目錄的 handle 都不允許別人刪除／改名
  constexpr ULONG k_share_no_delete = FILE_SHARE_READ | FILE_SHARE_WRITE;
  constexpr ACCESS_MASK k_dir_access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES;
#else
  using name_t = std::string;

  struct handle_t {
    int fd = -1;
    handle_t() = default;
    explicit handle_t(int x):
        fd(x) {}
    ~handle_t() {
      reset();
    }
    handle_t(const handle_t &) = delete;
    handle_t &operator=(const handle_t &) = delete;
    handle_t(handle_t &&o) noexcept:
        fd(o.fd) {
      o.fd = -1;
    }
    handle_t &operator=(handle_t &&o) noexcept {
      if (this != &o) {
        reset();
        fd = o.fd;
        o.fd = -1;
      }
      return *this;
    }
    void reset() {
      if (fd >= 0) {
        ::close(fd);
      }
      fd = -1;
    }
    bool valid() const {
      return fd >= 0;
    }
  };
#endif

  using dir_ptr = std::shared_ptr<handle_t>;

  // 一個子項：開檔時就判定型別，之後的動作都用這個 handle（POSIX 的連結與要刪的檔案沒有 fd，用父目錄＋名稱）。
  struct item_t {
    kind_e kind = kind_e::missing;
    handle_t h;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;  // epoch 秒；拿到才填
#ifdef _WIN32
    DWORD attrs = 0;
#else
    dev_t dev = 0;
    bool foreign = false;  // 跟走訪起點不同的 st_dev（掛載點）
#endif
  };

  enum class mode_e {
    erase,  // 要刪：Windows 帶 DELETE
    read,  // 要複製／讀檔：檔案要讀內容、目錄要列
    stat,  // 只查型別、大小、時間（計數、列目錄）；POSIX 的一般檔不開 fd，Windows 不要求讀內容權限
  };

  // open_base 開到的不是設定的資料夾本身時回這個（Windows；見 opened_in_place）
  inline constexpr const char *k_base_is_link = "failed: the shared folder is a link to another folder";

  // 開分享根。根是設定檔裡的資料夾（已經 canonical），這一層照常跟隨；Windows 開到之後再確認就是那個資料夾本身
  // （POSIX 的 canonical 已經解析過連結，server 又是用使用者自己的身分執行）。
  inline std::string open_base(const fs::path &base, handle_t *out, const env_t &env, bool no_delete = false) {
#ifdef _WIN32
    const ULONG share = no_delete ? k_share_no_delete : k_share_all;
    HANDLE h = CreateFileW(base.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, share, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      // 寫不進去的根（唯讀媒體）仍要能當複製來源
      h = CreateFileW(base.c_str(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, share, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) {
      const DWORD e = GetLastError();
      return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? std::string("not found") : sys_err(env, e);
    }
    *out = handle_t(h);
    DWORD attrs = 0;
    if (!handle_attrs(out->h, &attrs) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
      return "not found";
    }
    if (!opened_in_place(out->h, base)) {
      out->reset();
      return k_base_is_link;
    }
    return {};
#else
    (void) no_delete;
    const int fd = ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
      return errno == ENOENT || errno == ENOTDIR ? std::string("not found") : sys_err(env, static_cast<unsigned long>(errno));
    }
    *out = handle_t(fd);
    return {};
#endif
  }

  // 從 dir 往下開一層目錄，不跟隨連結；碰到連結或不是目錄就回 changed。
  inline std::string open_subdir(const handle_t &dir, const name_t &name, handle_t *out, const char *changed, const env_t &env, bool no_delete = false) {
#ifdef _WIN32
    const ULONG share = no_delete ? k_share_no_delete : k_share_all;
    unsigned long code = 0;
    auto r = nt_open(dir.h, name, k_dir_access, share, nt::k_file_open, 0, 0, out, &code);
    if (r == reason_e::error && code == ERROR_ACCESS_DENIED) {
      // 唯讀媒體、或 ACL 不給新增權限的目錄：只當來源用時列得出來就夠
      r = nt_open(dir.h, name, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, share, nt::k_file_open, 0, 0, out, &code);
    }
    if (r == reason_e::error) {
      return sys_err(env, code);
    }
    if (r == reason_e::missing) {
      return "not found";
    }
    if (r != reason_e::ok) {
      return changed;
    }
    DWORD attrs = 0;
    if (!handle_attrs(out->h, &attrs)) {
      return sys_err(env, GetLastError());
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
      out->reset();
      return changed;
    }
    return {};
#else
    (void) no_delete;
    const int fd = ::openat(dir.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      if (errno == ENOENT) {
        return "not found";
      }
      if (errno == ELOOP || errno == ENOTDIR) {
        return changed;
      }
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    *out = handle_t(fd);
    return {};
#endif
  }

  // 把 target 拆成 base 底下的各層名稱。target 必須在 base 裡（呼叫端已經檢查過）。
  inline bool split_under(const fs::path &base, const fs::path &target, std::vector<name_t> *parts) {
    parts->clear();
    const auto rel = target.lexically_relative(base);
    if (rel.empty()) {
      return false;
    }
    for (const auto &c : rel) {
      const auto n = c.native();
      if (n.empty()) {
        continue;
      }
#ifdef _WIN32
      if (n == L".") {
        continue;
      }
      if (n == L".." || n.find_first_of(L"\\/:") != name_t::npos) {
        return false;
      }
#else
      if (n == ".") {
        continue;
      }
      if (n == ".." || n.find('/') != name_t::npos) {
        return false;
      }
#endif
      parts->push_back(n);
    }
    return true;
  }

  // 從 base 開到 parts 的前 count 層（每一層都不跟隨連結）。
  // keep（可省）：把沿途所有目錄 handle 也留著（Windows 用來釘住整條路徑，不讓上層資料夾被改名／換掉）。
  inline std::string open_chain(const fs::path &base, const std::vector<name_t> &parts, std::size_t count, dir_ptr *out, const char *changed, const env_t &env, bool no_delete = false, std::vector<dir_ptr> *keep = nullptr) {
    auto cur = std::make_shared<handle_t>();
    if (auto err = open_base(base, cur.get(), env, no_delete); !err.empty()) {
      return err;
    }
    if (keep) {
      keep->push_back(cur);
    }
    for (std::size_t i = 0; i < count; i++) {
      auto next = std::make_shared<handle_t>();
      if (auto err = open_subdir(*cur, parts[i], next.get(), changed, env, no_delete); !err.empty()) {
        return err;
      }
      cur = std::move(next);
      if (keep) {
        keep->push_back(cur);
      }
    }
    *out = std::move(cur);
    return {};
  }

  // 開 dir 裡的 name、判定型別。不跟隨連結。
  inline std::string probe(const handle_t &dir, const name_t &name, mode_e mode, item_t *out, const char *changed, const env_t &env, bool no_delete = false) {
    *out = item_t {};
#ifdef _WIN32
    const ULONG share = no_delete ? k_share_no_delete : k_share_all;
    // 刪除：DELETE＋寫屬性（清唯讀）；讀取：讀內容（目錄＝列子項，同一個權限位元）；stat：只要屬性
    const ACCESS_MASK access = mode == mode_e::erase ? (DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES) : mode == mode_e::read ? (FILE_READ_DATA | FILE_READ_ATTRIBUTES) : FILE_READ_ATTRIBUTES;
    unsigned long code = 0;
    auto r = nt_open(dir.h, name, access, share, nt::k_file_open, 0, 0, &out->h, &code);
    if (r == reason_e::error && mode == mode_e::erase && code == ERROR_ACCESS_DENIED) {
      // 寫屬性被 ACL 擋下時仍可能刪得掉（不是唯讀檔就不需要）
      r = nt_open(dir.h, name, DELETE | FILE_READ_ATTRIBUTES, share, nt::k_file_open, 0, 0, &out->h, &code);
    }
    if (r == reason_e::missing) {
      out->kind = kind_e::missing;
      return {};
    }
    if (r == reason_e::changed) {
      return changed;
    }
    if (r != reason_e::ok) {
      return sys_err(env, code ? code : ERROR_GEN_FAILURE);
    }
    if (!handle_attrs(out->h.h, &out->attrs)) {
      return sys_err(env, GetLastError());
    }
    FILE_BASIC_INFO basic {};
    if (GetFileInformationByHandleEx(out->h.h, FileBasicInfo, &basic, sizeof(basic))) {
      const long long unix100ns = basic.LastWriteTime.QuadPart - 116444736000000000LL;  // FILETIME 起點是 1601 年
      out->mtime = unix100ns / 10000000LL;
    }
    if (out->attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
      out->kind = kind_e::link;
      return {};
    }
    if (out->attrs & FILE_ATTRIBUTE_DIRECTORY) {
      out->kind = kind_e::dir;
      if (mode == mode_e::stat) {
        // 計數／列目錄要拿這個 handle 當 parent；stat 開的只有讀屬性權限，用同一個 handle 重開自己（不經過路徑）補上列目錄權限
        handle_t dh;
        unsigned long c = 0;
        const auto rr = nt_open(out->h.h, name_t {}, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, share, nt::k_file_open, nt::k_file_directory_file, 0, &dh, &c);
        if (rr != reason_e::ok) {
          return rr == reason_e::error ? sys_err(env, c ? c : ERROR_GEN_FAILURE) : std::string(changed);
        }
        out->h = std::move(dh);
      }
      return {};
    }
    if (GetFileType(out->h.h) != FILE_TYPE_DISK) {
      return changed;
    }
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(out->h.h, &sz)) {
      return sys_err(env, GetLastError());
    }
    out->kind = kind_e::file;
    out->size = static_cast<std::uint64_t>(sz.QuadPart);
    return {};
#else
    (void) no_delete;
    struct stat st {};
    if (::fstatat(dir.fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno == ENOENT) {
        out->kind = kind_e::missing;
        return {};
      }
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    out->dev = st.st_dev;
#if defined(__APPLE__)
    out->mtime = static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
#else
    out->mtime = static_cast<std::int64_t>(st.st_mtim.tv_sec);
#endif
    if (S_ISLNK(st.st_mode)) {
      out->kind = kind_e::link;
      return {};
    }
    if (S_ISDIR(st.st_mode)) {
      const int fd = ::openat(dir.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0) {
        if (errno == ENOENT) {
          out->kind = kind_e::missing;
          return {};
        }
        if (errno == ELOOP || errno == ENOTDIR) {
          return changed;
        }
        return sys_err(env, static_cast<unsigned long>(errno));
      }
      out->h = handle_t(fd);
      struct stat st2 {};
      if (::fstat(fd, &st2) != 0) {
        return sys_err(env, static_cast<unsigned long>(errno));
      }
      // fstatat 與 openat 之間被換成別的目錄
      if (st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
        return changed;
      }
      out->kind = kind_e::dir;
      return {};
    }
    if (S_ISREG(st.st_mode)) {
      out->kind = kind_e::file;
      if (st.st_size < 0) {
        return "failed: bad file size";
      }
      out->size = static_cast<std::uint64_t>(st.st_size);
      if (mode == mode_e::read) {
        const int fd = ::openat(dir.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
          if (errno == ELOOP) {
            return changed;
          }
          return sys_err(env, static_cast<unsigned long>(errno));
        }
        out->h = handle_t(fd);
        struct stat st2 {};
        if (::fstat(fd, &st2) != 0) {
          return sys_err(env, static_cast<unsigned long>(errno));
        }
        if (!S_ISREG(st2.st_mode) || st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
          return changed;
        }
        out->size = static_cast<std::uint64_t>(st2.st_size < 0 ? 0 : st2.st_size);
      }
      return {};
    }
    out->kind = kind_e::other;
    return {};
#endif
  }

#ifdef _WIN32
  // 重複資料刪除等檔案也帶 reparse 屬性，但不是連結（標籤沒有 name surrogate 位元），內容由檔案系統的過濾驅動還原，
  // 要用一般方式開才讀得到。用持有的 handle 重開「自己」（名稱空，不經過路徑），再核對還是同一個檔案。
  // 回傳 true＝已換成可以讀內容的 handle，item 改成一般檔案；真正的連結（symlink、junction）一律不動、回 false。
  inline bool reopen_data_reparse(item_t *item, bool no_delete = false) {
    if (item->kind != kind_e::link || (item->attrs & FILE_ATTRIBUTE_DIRECTORY)) {
      return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag {};
    if (!GetFileInformationByHandleEx(item->h.h, FileAttributeTagInfo, &tag, sizeof(tag)) || tag.ReparseTag == 0 || IsReparseTagNameSurrogate(tag.ReparseTag)) {
      return false;
    }
    handle_t h(ReOpenFile(item->h.h, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, no_delete ? k_share_no_delete : k_share_all, 0));
    BY_HANDLE_FILE_INFORMATION a {}, b {};
    if (!h.valid() || !GetFileInformationByHandle(item->h.h, &a) || !GetFileInformationByHandle(h.h, &b)) {
      return false;
    }
    LARGE_INTEGER sz {};
    if (a.dwVolumeSerialNumber != b.dwVolumeSerialNumber || a.nFileIndexHigh != b.nFileIndexHigh || a.nFileIndexLow != b.nFileIndexLow || !GetFileSizeEx(h.h, &sz)) {
      return false;
    }
    item->h = std::move(h);
    item->kind = kind_e::file;
    item->size = static_cast<std::uint64_t>(sz.QuadPart);
    return true;
  }
#endif

  // 用持有的目錄 handle 列子項（不含 . 與 ..）。
  inline std::string list(const handle_t &dir, std::vector<name_t> *out, const env_t &env) {
    out->clear();
#ifdef _WIN32
    // 列目錄要 FILE_LIST_DIRECTORY：刪除時開的 handle 沒有這個權限，重開同一個物件（名稱空＝root 自己，不經過路徑）
    handle_t lh;
    unsigned long code = 0;
    const auto r = nt_open(dir.h, name_t {}, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, k_share_all, nt::k_file_open, nt::k_file_directory_file, 0, &lh, &code);
    if (r != reason_e::ok) {
      return r == reason_e::error ? sys_err(env, code) : std::string("failed: path changed");
    }
    std::vector<unsigned char> buf(64 * 1024);
    bool first = true;
    for (;;) {
      const auto cls = static_cast<FILE_INFO_BY_HANDLE_CLASS>(first ? nt::k_file_full_directory_restart_info : nt::k_file_full_directory_info);
      first = false;
      if (!GetFileInformationByHandleEx(lh.h, cls, buf.data(), static_cast<DWORD>(buf.size()))) {
        const DWORD e = GetLastError();
        if (e == ERROR_NO_MORE_FILES) {
          break;
        }
        return sys_err(env, e);
      }
      std::size_t off = 0;
      for (;;) {
        if (off + offsetof(nt::full_dir_info_t, FileName) > buf.size()) {
          return "failed: bad directory listing";
        }
        const auto *info = reinterpret_cast<const nt::full_dir_info_t *>(buf.data() + off);
        if (off + offsetof(nt::full_dir_info_t, FileName) + info->FileNameLength > buf.size()) {
          return "failed: bad directory listing";
        }
        name_t n(info->FileName, info->FileNameLength / sizeof(wchar_t));
        if (n != L"." && n != L"..") {
          if (n.empty() || n.find_first_of(L"\\/") != name_t::npos) {
            return "failed: bad child name";
          }
          out->push_back(std::move(n));
        }
        if (info->NextEntryOffset == 0) {
          break;
        }
        off += info->NextEntryOffset;
      }
    }
    return {};
#else
    const int fd2 = ::openat(dir.fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd2 < 0) {
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    DIR *d = ::fdopendir(fd2);
    if (d == nullptr) {
      const int e = errno;
      ::close(fd2);
      return sys_err(env, static_cast<unsigned long>(e));
    }
    std::string err;
    for (;;) {
      errno = 0;
      const dirent *de = ::readdir(d);
      if (de == nullptr) {
        if (errno != 0) {
          err = sys_err(env, static_cast<unsigned long>(errno));
        }
        break;
      }
      const name_t n(de->d_name);
      if (n == "." || n == "..") {
        continue;
      }
      if (n.empty() || n.find('/') != name_t::npos) {
        err = "failed: bad child name";
        break;
      }
      out->push_back(n);
    }
    ::closedir(d);
    return err;
#endif
  }

  // 刪掉 parent 裡的 name。Windows 用 probe 時拿到的 handle（item.h）設 disposition，刪的一定是 probe 看過的那個物件；
  // POSIX 用 unlinkat（不跟隨最後一層，作用範圍限於持有的 parent）。已經不在＝成功。
  inline std::string remove_item(const handle_t &parent, const name_t &name, item_t &item, const char *changed, const env_t &env) {
#ifdef _WIN32
    (void) parent;
    (void) name;
    (void) changed;
    nt::disposition_ex_t ex {nt::k_disp_delete | nt::k_disp_posix_semantics | nt::k_disp_ignore_readonly};
    if (SetFileInformationByHandle(item.h.h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(nt::k_file_disposition_info_ex), &ex, sizeof(ex))) {
      item.h.reset();
      return {};
    }
    DWORD e = GetLastError();
    if (e == ERROR_DIR_NOT_EMPTY) {
      return sys_err(env, e);
    }
    // FAT／exFAT、舊版 Windows 不支援 Ex：自己清唯讀再用舊的 disposition（刪除在關閉 handle 時生效）
    bool cleared_readonly = false;
    if (item.attrs & FILE_ATTRIBUTE_READONLY) {
      FILE_BASIC_INFO bi {};
      if (GetFileInformationByHandleEx(item.h.h, FileBasicInfo, &bi, sizeof(bi))) {
        bi.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
        if (bi.FileAttributes == 0) {
          bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        }
        if (!SetFileInformationByHandle(item.h.h, FileBasicInfo, &bi, sizeof(bi))) {
          return sys_err(env, GetLastError());
        }
        cleared_readonly = true;
      }
    }
    // §REVIEW T50a：舊式 fallback 清掉唯讀屬性後仍刪不掉時要還原，不能讓使用者的來源檔默默少了唯讀屬性
    // （與 client mediamovefs.cpp 的 restoreReadOnly 一致）。錯誤碼先留存，還原失敗不蓋掉原本的原因。
    FILE_DISPOSITION_INFO di {};
    di.DeleteFile = TRUE;
    if (!SetFileInformationByHandle(item.h.h, FileDispositionInfo, &di, sizeof(di))) {
      e = GetLastError();
      if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
        return {};
      }
      if (cleared_readonly) {
        restore_readonly_handle(item.h.h);
      }
      return sys_err(env, e);
    }
    item.h.reset();
    return {};
#else
    const bool is_dir = item.kind == kind_e::dir;
    item.h.reset();
    if (::unlinkat(parent.fd, name.c_str(), is_dir ? AT_REMOVEDIR : 0) != 0) {
      if (errno == ENOENT) {
        return {};
      }
      // 刪檔時那個名稱被換成目錄（EISDIR／EPERM），或刪目錄時被換成連結／檔案（ENOTDIR）
      if (errno == EISDIR || errno == ENOTDIR || (!is_dir && errno == EPERM)) {
        return changed;
      }
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    return {};
#endif
  }

  // 在 parent 裡建新目錄並持有它。已存在回 "exists"。
  inline std::string make_dir(const handle_t &parent, const name_t &name, handle_t *out, const char *changed, const env_t &env) {
#ifdef _WIN32
    unsigned long code = 0;
    const auto r = nt_open(parent.h, name, k_dir_access, k_share_all, nt::k_file_create, nt::k_file_directory_file, FILE_ATTRIBUTE_NORMAL, out, &code);
    if (r == reason_e::exists) {
      return "exists";
    }
    if (r == reason_e::changed || r == reason_e::missing) {
      return changed;
    }
    if (r != reason_e::ok) {
      return sys_err(env, code);
    }
    return {};
#else
    if (::mkdirat(parent.fd, name.c_str(), 0777) != 0) {
      if (errno == EEXIST) {
        return "exists";
      }
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    // mkdirat 與 openat 之間被換成連結：O_NOFOLLOW 擋下。被換成別的真目錄時仍在持有的 parent 裡，跑不出分享範圍。
    const int fd = ::openat(parent.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      return errno == ELOOP || errno == ENOTDIR || errno == ENOENT ? std::string(changed) : sys_err(env, static_cast<unsigned long>(errno));
    }
    *out = handle_t(fd);
    return {};
#endif
  }

  // 在 parent 裡建新檔（已存在就失敗，不蓋掉別人的檔）。
  inline std::string make_file(const handle_t &parent, const name_t &name, handle_t *out, const char *changed, const env_t &env) {
#ifdef _WIN32
    unsigned long code = 0;
    const auto r = nt_open(parent.h, name, FILE_GENERIC_WRITE, 0, nt::k_file_create, nt::k_file_non_directory_file | nt::k_file_sequential_only, FILE_ATTRIBUTE_NORMAL, out, &code);
    if (r == reason_e::exists) {
      return "exists";
    }
    if (r == reason_e::changed || r == reason_e::missing) {
      return changed;
    }
    if (r != reason_e::ok) {
      return sys_err(env, code);
    }
    return {};
#else
    (void) changed;
    const int fd = ::openat(parent.fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
      // O_NOFOLLOW 碰到連結回的是 ELOOP，不是 EEXIST，一樣不能蓋
      if (errno == EEXIST || errno == ELOOP) {
        return "exists";
      }
      return sys_err(env, static_cast<unsigned long>(errno));
    }
    *out = handle_t(fd);
    return {};
#endif
  }

  inline std::string copy_bytes(item_t &in, handle_t &out, const env_t &env) {
    constexpr std::size_t k_chunk = 4u * 1024u * 1024u;
    std::vector<char> buf(k_chunk);
#ifdef _WIN32
    for (;;) {
      if (is_cancelled(env)) {
        return "cancelled";
      }
      DWORD n = 0;
      if (!ReadFile(in.h.h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr)) {
        return sys_err(env, GetLastError());
      }
      if (n == 0) {
        break;
      }
      DWORD off = 0;
      while (off < n) {
        DWORD w = 0;
        if (!WriteFile(out.h, buf.data() + off, n - off, &w, nullptr) || w == 0) {
          return sys_err(env, GetLastError());
        }
        off += w;
      }
      add_done(env, n);
    }
    // 修改時間跟著檔案走（清單依時間排序）。設不上不算失敗：內容已經完整。
    FILETIME written {};
    if (GetFileTime(in.h.h, nullptr, nullptr, &written)) {
      SetFileTime(out.h, nullptr, nullptr, &written);
    }
    return {};
#else
    for (;;) {
      if (is_cancelled(env)) {
        return "cancelled";
      }
      const ssize_t n = ::read(in.h.fd, buf.data(), buf.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return sys_err(env, static_cast<unsigned long>(errno));
      }
      if (n == 0) {
        break;
      }
      std::size_t off = 0;
      while (off < static_cast<std::size_t>(n)) {
        const ssize_t w = ::write(out.fd, buf.data() + off, static_cast<std::size_t>(n) - off);
        if (w < 0) {
          if (errno == EINTR) {
            continue;
          }
          return sys_err(env, static_cast<unsigned long>(errno));
        }
        if (w == 0) {
          return "failed: short write";
        }
        off += static_cast<std::size_t>(w);
      }
      add_done(env, static_cast<std::uint64_t>(n));
    }
    return {};
#endif
  }

  /// §MEDIA-XVOL（T47）：erase_tree 的刪除統計與第一個失敗項目，讓呼叫端分得清「一個項目都沒刪」與「刪到一半（含 0 位元組檔、空目錄）」。
  /// §REVIEW T50a：uncertain＝來源有變動或不確定（項目消失、changed、被略過）；即使其他刪除數都是 0，也不能把來源當成原封不動。
  struct erase_stats_t {
    std::uint64_t files_removed = 0;  // 實際刪掉的一般檔數（含 0 位元組檔）
    std::uint64_t dirs_removed = 0;  // 實際刪掉的目錄數（含空目錄）
    std::uint64_t other_removed = 0;  // 實際刪掉的連結或其他非目錄項目數
    std::uint64_t uncertain = 0;  // 來源有變動或不確定（項目消失、changed、被略過）
    unsigned long first_error_code = 0;  // 第一個系統錯誤碼（Win32 或 errno；非系統錯誤為 0）
    kind_e first_failed_kind = kind_e::missing;
    fs::path first_failed_rel;  // 相對於操作起點的路徑（起點本身為空；不可印進 log）
  };

  /**
   * 刪掉 target（檔案、連結或整棵目錄）。target 必須在 base 底下、不是 base 本身。
   * 連結只刪連結本身；POSIX 的掛載點只刪掛載點本身（多半會因為忙碌而失敗），不走進去。
   * honor_cancel＝false 用在收尾：取消之後還是要把已經建立的目的項目刪乾淨。
   * stats（可省）：回報實際刪掉的檔案／目錄／其他數量與第一個失敗項目。
   */
  inline std::string erase_tree(const fs::path &base, const fs::path &target, bool honor_cancel, const env_t &env, erase_stats_t *stats = nullptr) {
    const char *const changed = "failed: path changed during delete";
    env_t local_env = env;
    if (stats != nullptr) {
      *stats = erase_stats_t {};
      local_env.sys_error = [&env, stats](unsigned long code) {
        if (stats->first_error_code == 0 && code != 0) {
          stats->first_error_code = code;
        }
        return sys_err(env, code);
      };
    }
    auto record_fail = [stats](const fs::path &rel, kind_e kind) {
      if (stats != nullptr && stats->first_failed_rel.empty() && stats->first_failed_kind == kind_e::missing) {
        stats->first_failed_rel = rel;
        stats->first_failed_kind = kind;
      }
    };
    auto record_removed = [stats](kind_e kind) {
      if (stats == nullptr) {
        return;
      }
      if (kind == kind_e::file) {
        stats->files_removed++;
      } else if (kind == kind_e::dir) {
        stats->dirs_removed++;
      } else {
        // 種類不明也算一筆：寧可多算（保留目的複本），不可把動過的來源當成原封不動
        stats->other_removed++;
      }
    };
    auto record_uncertain = [stats]() {
      if (stats != nullptr) {
        stats->uncertain++;
      }
    };
    std::vector<name_t> parts;
    if (!split_under(base, target, &parts) || parts.empty()) {
      return "failed: bad path";
    }
    dir_ptr top_parent;
    if (auto err = open_chain(base, parts, parts.size() - 1, &top_parent, changed, local_env); !err.empty()) {
      // 上層已經不在＝要刪的東西也不在了；這是執行中被別人動過，不能算來源原封不動
      if (err == "not found") {
        record_uncertain();
        return {};
      }
      if (err == changed) {
        record_uncertain();
      }
      record_fail(fs::path {}, kind_e::missing);
      return err;
    }
    struct frame_t {
      dir_ptr parent;
      name_t name;
      fs::path rel;
      item_t item;
      dir_ptr self;  // 展開後的目錄 handle（子項的 parent）
      bool expanded = false;
      std::size_t depth = 0;  // 頂層 0。不可用 stack.size()：stack 裡還有每一層沒處理的兄弟項
    };

    std::vector<frame_t> stack;
    stack.push_back(frame_t {top_parent, parts.back(), fs::path {}, item_t {}, nullptr, false});
#ifndef _WIN32
    dev_t walk_dev = 0;
    {
      // §REVIEW-1215 R086：走訪基準取 target 上層目錄的裝置，不是第一個處理項目（target 自己）。target 本身就是掛載點時，
      // 以 target 的 dev 當基準會把整個掛載檔案系統當成同一棵樹遞迴刪掉。不可取分享根的裝置：
      // 分享根底下另一個掛載「裡面」的資料夾是正常的刪除對象，拿分享根比會被誤判成掛載點而刪不掉。
      struct stat st {};
      if (::fstat(top_parent->fd, &st) != 0) {
        record_fail(fs::path {}, kind_e::missing);
        return sys_err(local_env, static_cast<unsigned long>(errno));
      }
      walk_dev = st.st_dev;
    }
#endif
    while (!stack.empty()) {
      if (honor_cancel && is_cancelled(local_env)) {
        return "cancelled";
      }
      const std::size_t idx = stack.size() - 1;
      if (!stack[idx].expanded) {
        stack[idx].expanded = true;
        if (auto err = probe(*stack[idx].parent, stack[idx].name, mode_e::erase, &stack[idx].item, changed, local_env); !err.empty()) {
          if (err == changed) {
            record_uncertain();
          }
          record_fail(stack[idx].rel, stack[idx].item.kind);
          return err;
        }
        auto &item = stack[idx].item;
        if (item.kind == kind_e::missing) {
          // 列舉之後才消失：來源被別人動過，不是我們刪掉的，也不能當成沒發生
          record_uncertain();
          add_done(local_env, 1);
          stack.pop_back();
          continue;
        }
        bool descend = item.kind == kind_e::dir;
#ifndef _WIN32
        if (descend && item.dev != walk_dev) {
          descend = false;  // 掛載點只刪掛載點本身，不刪裡面
        }
#endif
        if (descend) {
          if (stack[idx].depth >= k_max_depth) {
            record_fail(stack[idx].rel, item.kind);
            return "failed: folder too deep";
          }
          std::vector<name_t> kids;
          if (auto err = list(item.h, &kids, local_env); !err.empty()) {
            if (err.find("path changed") != std::string::npos) {
              record_uncertain();
            }
            record_fail(stack[idx].rel, item.kind);
            return err;
          }
#ifdef _WIN32
          // 子項相對這個目錄開：要能列（重開）且能當 RootDirectory，刪除用的 handle 就夠；另外重開一個有列目錄權限的
          auto self = std::make_shared<handle_t>();
          unsigned long code = 0;
          const auto r = nt_open(item.h.h, name_t {}, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES, k_share_all, nt::k_file_open, nt::k_file_directory_file, 0, self.get(), &code);
          if (r != reason_e::ok) {
            record_fail(stack[idx].rel, item.kind);
            return r == reason_e::error ? sys_err(local_env, code) : std::string(changed);
          }
#else
          auto self = std::make_shared<handle_t>(::dup(item.h.fd));
          if (!self->valid()) {
            record_fail(stack[idx].rel, item.kind);
            return sys_err(local_env, static_cast<unsigned long>(errno));
          }
#endif
          stack[idx].self = self;
          stage(local_env, "erase:listed", stack[idx].rel);
          const fs::path rel = stack[idx].rel;
          const std::size_t depth = stack[idx].depth + 1;
          for (auto &k : kids) {
            stack.push_back(frame_t {self, k, rel / fs::path(k), item_t {}, nullptr, false, depth});
          }
          continue;
        }
        const kind_e removed_kind = item.kind;
        if (auto err = remove_item(*stack[idx].parent, stack[idx].name, item, changed, local_env); !err.empty()) {
          if (err == changed) {
            record_uncertain();
          }
          record_fail(stack[idx].rel, removed_kind);
          return err;
        }
        record_removed(removed_kind);
        add_done(local_env, 1);
        stack.pop_back();
        continue;
      }
      // 子項都處理完了：刪這個目錄本身（Windows 用 probe 時拿到的同一個 handle）
      stack[idx].self.reset();
      const kind_e removed_kind = stack[idx].item.kind;
      if (auto err = remove_item(*stack[idx].parent, stack[idx].name, stack[idx].item, changed, local_env); !err.empty()) {
        if (err == changed) {
          record_uncertain();
        }
        record_fail(stack[idx].rel, removed_kind);
        return err;
      }
      record_removed(removed_kind);
      add_done(local_env, 1);
      stack.pop_back();
    }
    return {};
  }

  /**
   * 把 src 複製成 dst（dst 不可已存在）。src 可以是 sbase 本身；dst 必須在 dbase 底下、不是 dbase 本身。
   * 連結略過（不建目的）；POSIX 的掛載點略過。*created＝目的的頂層已經建出來（失敗時呼叫端要清掉）。
   * reject_skipped＝移動模式（複製再刪）：複製途中遇到任何被略過的項目就讓整個複製失敗，不可以接著刪來源
   * （複製前檢查與複製不是原子的，中途才出現的連結不能讓它被複製略過、卻被刪來源刪掉）。
   */
  inline std::string copy_tree(const fs::path &sbase, const fs::path &src, const fs::path &dbase, const fs::path &dst, bool *created, const env_t &env, bool reject_skipped = false) {
    const char *const changed = "failed: path changed during copy";
    *created = false;
    std::vector<name_t> sparts;
    std::vector<name_t> dparts;
    const bool src_is_base = src.lexically_relative(sbase) == fs::path(".");
    if ((!src_is_base && (!split_under(sbase, src, &sparts) || sparts.empty())) || !split_under(dbase, dst, &dparts) || dparts.empty()) {
      return "failed: bad path";
    }
    dir_ptr dparent;
    if (auto err = open_chain(dbase, dparts, dparts.size() - 1, &dparent, changed, env); !err.empty()) {
      return err;
    }
    item_t top;
#ifndef _WIN32
    dev_t walk_dev = 0;
#endif
    if (src_is_base) {
      if (auto err = open_base(sbase, &top.h, env); !err.empty()) {
        return err;
      }
      top.kind = kind_e::dir;
#ifndef _WIN32
      struct stat st {};
      if (::fstat(top.h.fd, &st) != 0) {
        return sys_err(env, static_cast<unsigned long>(errno));
      }
      top.dev = st.st_dev;
      walk_dev = st.st_dev;
#endif
    } else {
      dir_ptr sparent;
      if (auto err = open_chain(sbase, sparts, sparts.size() - 1, &sparent, changed, env); !err.empty()) {
        return err;
      }
#ifndef _WIN32
      {
        // §REVIEW-1215 R086：走訪基準取 src 上層目錄的裝置；原本用 top.dev，src 本身是掛載點時整棵會被複製出去。
        // 不可取分享根的裝置：分享根底下另一個掛載「裡面」的資料夾會被誤判成掛載點而整個略過。
        struct stat st {};
        if (::fstat(sparent->fd, &st) != 0) {
          return sys_err(env, static_cast<unsigned long>(errno));
        }
        walk_dev = st.st_dev;
      }
#endif
      if (auto err = probe(*sparent, sparts.back(), mode_e::read, &top, changed, env); !err.empty()) {
        return err;
      }
      if (top.kind == kind_e::missing) {
        return "not found";
      }
    }
    struct frame_t {
      std::shared_ptr<item_t> src;  // 來源（目錄時是子項的 parent）
      dir_ptr sparent;  // 來源的上層（頂層以外才有；子項要 probe 時用）
      name_t sname;
      dir_ptr dparent;
      name_t dname;
      fs::path rel;
      dir_ptr dself;  // 建好的目的目錄
      bool expanded = false;
      bool top = false;
      std::size_t depth = 0;  // 頂層 0（理由同 erase_tree）
    };

    std::vector<frame_t> stack;
    {
      frame_t f;
      f.src = std::make_shared<item_t>(std::move(top));
      f.dparent = dparent;
      f.dname = dparts.back();
      f.top = true;
      stack.push_back(std::move(f));
    }
    while (!stack.empty()) {
      if (is_cancelled(env)) {
        return "cancelled";
      }
      const std::size_t idx = stack.size() - 1;
      if (stack[idx].expanded) {
        stack.pop_back();
        continue;
      }
      stack[idx].expanded = true;
      if (!stack[idx].src) {
        auto it = std::make_shared<item_t>();
        if (auto err = probe(*stack[idx].sparent, stack[idx].sname, mode_e::read, it.get(), changed, env); !err.empty()) {
          return err;
        }
        if (it->kind == kind_e::missing) {
          return "not found";
        }
        stack[idx].src = std::move(it);
      }
      auto &s = *stack[idx].src;
      if (s.kind == kind_e::link) {
        stack.pop_back();  // 複製略過連結本身
        if (reject_skipped) {
          return "failed: cannot move a link across volumes";
        }
        continue;
      }
      if (s.kind == kind_e::other) {
        return "failed: unsupported file type";
      }
      if (s.kind == kind_e::dir) {
#ifndef _WIN32
        if (s.dev != walk_dev) {
          stack.pop_back();  // 掛載點略過：不建立目的、也不複製裡面
          if (reject_skipped) {
            return "failed: cannot move across volumes: skipped mount point";
          }
          continue;
        }
#endif
        if (stack[idx].depth >= k_max_depth) {
          return "failed: folder too deep";
        }
        auto dself = std::make_shared<handle_t>();
        if (auto err = make_dir(*stack[idx].dparent, stack[idx].dname, dself.get(), changed, env); !err.empty()) {
          return err;
        }
        if (stack[idx].top) {
          *created = true;
        }
        stack[idx].dself = dself;
        stage(env, "copy:dst_created", stack[idx].rel);
        std::vector<name_t> kids;
        if (auto err = list(s.h, &kids, env); !err.empty()) {
          return err;
        }
        stage(env, "copy:listed", stack[idx].rel);
        // 子項的 parent＝這個來源目錄的 handle（共用，跟著 frame 活到子項處理完）
        auto shandle = std::shared_ptr<handle_t>(stack[idx].src, &stack[idx].src->h);
        const fs::path rel = stack[idx].rel;
        for (auto &k : kids) {
          frame_t f;
          f.sparent = shandle;
          f.sname = k;
          f.dparent = dself;
          f.dname = k;
          f.rel = rel / fs::path(k);
          f.depth = stack[idx].depth + 1;
          stack.push_back(std::move(f));
        }
        continue;
      }
      // 一般檔案
      handle_t out;
      if (auto err = make_file(*stack[idx].dparent, stack[idx].dname, &out, changed, env); !err.empty()) {
        return err;
      }
      if (stack[idx].top) {
        *created = true;
      }
      if (auto err = copy_bytes(s, out, env); !err.empty()) {
        return err;
      }
      stack.pop_back();
    }
    return {};
  }

}  // namespace media_share::at

namespace media_share {

  /// §MEDIA-ROOTS：/viple/media/roots 的一個分享根。unavailable=true＝探測超過總時限，
  /// 仍照設定的編號順序列出並標示暫時無法使用；其他根照常列出。
  struct root_listing_t {
    int index = -1;
    std::string name;
    std::filesystem::path path;
    bool drive = false;
    bool unavailable = false;
  };

  /// /viple/media/roots 查詢所有分享根的總時限（小於 client 的 4 秒請求逾時）。
  inline constexpr std::chrono::milliseconds k_roots_probe_timeout {2500};

  /// 定義在 media_share.cpp；roots() 只把 available 的項目轉成 root_t。
  std::vector<root_listing_t> roots_with_status();

  /// 設定的分享路徑（UTF-8）拿來當逾時項目的顯示名稱：最後一段；只有分隔符時回空字串。
  inline std::string configured_root_name(std::string_view configured) {
    while (!configured.empty() && (configured.back() == '/' || configured.back() == '\\')) {
      configured.remove_suffix(1);
    }
    if (configured.empty()) {
      return {};
    }
    const std::size_t sep = configured.find_last_of("/\\");
    const std::string_view leaf = sep == std::string_view::npos ? configured : configured.substr(sep + 1);
    return std::string(leaf);
  }

}  // namespace media_share

namespace media_share::probe {

  enum class state_e {
    ok,        ///< 在時限內完成並回傳結果
    skipped,   ///< 在時限內完成、判定不列出
    timed_out, ///< 超過時限還沒完成
  };

  template <typename Payload>
  struct outcome_t {
    state_e state = state_e::skipped;
    std::optional<Payload> payload;
  };

  /**
   * @brief 同時執行多個探測工作，全部共用一個總時限；同一個 key 在上一條還沒結束前不重跑。
   *
   * 每個工作在自己的 detach 執行緒跑（探測可能是卡住的網路磁碟 I/O，無法取消）；
   * 未完成的工作留在 slots_ 裡，下次同 key 呼叫沿用，且等它自己的 started+timeout 到期，
   * 不會因為重複請求而再開一條卡住的執行緒或重新等滿總時限。工作結束時只寫自己的 shared state。
   */
  template <typename Payload>
  class deadline_runner_t {
  public:
    using work_t = std::function<std::optional<Payload>()>;

    struct request_t {
      std::string key;
      work_t work;
    };

    template <typename Rep, typename Period>
    std::vector<outcome_t<Payload>> run(const std::vector<request_t> &requests, std::chrono::duration<Rep, Period> timeout) {
      using clock = std::chrono::steady_clock;
      const auto timeout_d = std::chrono::duration_cast<clock::duration>(timeout);
      const auto deadline = clock::now() + timeout_d;
      std::vector<std::shared_ptr<state_t>> states;
      states.reserve(requests.size());
      {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = slots_.begin(); it != slots_.end();) {
          if (it->state->done.load(std::memory_order_acquire)) {
            it = slots_.erase(it);
          }
          else {
            ++it;
          }
        }
        for (const auto &req : requests) {
          std::shared_ptr<state_t> existing;
          for (const auto &slot : slots_) {
            if (slot.key == req.key && !slot.state->done.load(std::memory_order_acquire)) {
              existing = slot.state;
              break;
            }
          }
          if (existing) {
            states.push_back(std::move(existing));
            continue;
          }
          auto st = std::make_shared<state_t>();
          st->started = clock::now();
          try {
            std::thread([st, work = req.work]() mutable {
              std::optional<Payload> result;
              try {
                if (work) {
                  result = work();
                }
              }
              catch (...) {
                result.reset();
              }
              {
                std::lock_guard<std::mutex> glk(st->mu);
                st->result = std::move(result);
                st->done.store(true, std::memory_order_release);
              }
              st->cv.notify_all();
            }).detach();
          }
          catch (...) {
            st->done.store(true, std::memory_order_release);
          }
          slots_.push_back({req.key, st});
          states.push_back(std::move(st));
        }
      }
      std::vector<outcome_t<Payload>> out;
      out.reserve(states.size());
      for (const auto &st : states) {
        std::unique_lock<std::mutex> lk(st->mu);
        const auto wait_until_tp = std::min(deadline, st->started + timeout_d);
        const bool done = st->cv.wait_until(lk, wait_until_tp, [&]() {
          return st->done.load(std::memory_order_acquire);
        });
        if (!done) {
          out.push_back({state_e::timed_out, std::nullopt});
        }
        else if (st->result) {
          out.push_back({state_e::ok, st->result});
        }
        else {
          out.push_back({state_e::skipped, std::nullopt});
        }
      }
      {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = slots_.begin(); it != slots_.end();) {
          if (it->state->done.load(std::memory_order_acquire)) {
            it = slots_.erase(it);
          }
          else {
            ++it;
          }
        }
      }
      return out;
    }

  private:
    struct state_t {
      std::mutex mu;
      std::condition_variable cv;
      std::atomic<bool> done {false};
      std::optional<Payload> result;
      std::chrono::steady_clock::time_point started {};
    };

    struct slot_t {
      std::string key;
      std::shared_ptr<state_t> state;
    };

    std::mutex mu_;
    std::vector<slot_t> slots_;
  };

}  // namespace media_share::probe
