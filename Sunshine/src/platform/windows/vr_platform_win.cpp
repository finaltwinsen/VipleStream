/**
 * @file src/platform/windows/vr_platform_win.cpp
 * @brief VipleStream 2.0 §VR：Windows 平台的 VR 支援（M1b V5：SteamVR 探索、部署、註冊、settings guard、衝突偵測）。
 *
 * 介面與執行緒規則見 src/vr/vr_platform.h。重點：
 *   - 讀使用者可寫檔案一律 `FILE_FLAG_OPEN_REPARSE_POINT`、拒絕 reparse point、以已開 handle 的最終路徑比對預期路徑、
 *     有大小上限；有主控台使用者時在模擬身分下讀（sec-m5、sec-m6）。
 *   - 寫 steamvr.vrsettings 只在模擬身分下（不變式 9）；vrpathreg 以使用者 limited token 執行。
 *   - 部署目的地 `<install>\config\steamvr\<ver>\viplestream` 用 protected DACL（SY/BA 完全、BU 讀取＋執行）。
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// lib includes（boost 要在 Windows.h 之前，理由同 misc.cpp）
#include <boost/filesystem/path.hpp>
#include <boost/process/v1.hpp>
#include <nlohmann/json.hpp>

// platform includes
#include <Windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <ShlObj.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <WtsApi32.h>

// local includes
#include "final_path.h"
#include "misc.h"
#include "proc_list_win.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/self_update.h"
#include "src/utf_utils.h"
#include "src/vr/vr_bridge.h"
#include "src/vr/vr_hold_stale.h"
#include "src/vr/vr_ipc_abi.h"
#include "src/vr/vr_platform.h"
#include "src/vr/vr_scan_files.h"
#include "src/vr/vr_shortcuts.h"
#include "steam_scanner.h"
#include "utf_utils.h"
#include "vdf_parser.h"
#include "vr_win_user.h"

using namespace std::literals;

namespace platf::dxgi {
  bool vr_pick_adapter_luid(LUID &out, std::string &why);  // display_vr.cpp（K22）
  bool vr_pick_adapter_luid_cached(LUID &out, std::string &why);  // 同上，adapter 沒變過就沿用上一次成功的結果
}

namespace vr {
  bool platform_supported() {
    return true;
  }

  namespace platform {
    namespace {
      namespace fs = std::filesystem;
      using steady = std::chrono::steady_clock;

      constexpr size_t k_cap_1m = 1u << 20;
      constexpr size_t k_cap_4m = 4u << 20;
      constexpr const wchar_t *k_protected_sddl = L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)";
      constexpr const char *k_ti_sid = "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";

      struct handle_t {
        HANDLE h = nullptr;

        handle_t() = default;

        explicit handle_t(HANDLE v):
            h(v) {
        }

        handle_t(const handle_t &) = delete;
        handle_t &operator=(const handle_t &) = delete;

        handle_t(handle_t &&o) noexcept:
            h(std::exchange(o.h, nullptr)) {
        }

        handle_t &operator=(handle_t &&o) noexcept {
          if (this != &o) {
            reset();
            h = std::exchange(o.h, nullptr);
          }
          return *this;
        }

        ~handle_t() {
          reset();
        }

        void reset() {
          if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
          }
          h = nullptr;
        }

        explicit operator bool() const {
          return h && h != INVALID_HANDLE_VALUE;
        }
      };

      // ── 共用狀態（快取）─────────────────────────────────────────────────
      std::mutex g_mtx;
      env_t g_env;
      steady::time_point g_env_at {};
      std::atomic<bool> g_disabled {false};
      conflict_t g_conf;
      std::map<std::string, std::string> g_vr_ids;  // Steam app id → 啟動選項（"VR"／"openxr"）
      bool g_vr_ids_loaded = false;

      fs::path install_dir() {
        std::wstring buf(MAX_PATH, L'\0');
        for (;;) {
          const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
          if (n == 0) {
            return {};
          }
          if (n < buf.size()) {
            buf.resize(n);
            break;
          }
          buf.resize(buf.size() * 2);
        }
        return fs::path {buf}.parent_path();
      }

      fs::path state_root() {
        return install_dir() / L"config" / L"steamvr";
      }

      std::wstring lower(std::wstring s) {
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
          return static_cast<wchar_t>(std::towlower(c));
        });
        return s;
      }

      /// 比對用的正規化：斜線、`..`、大小寫、尾端反斜線
      std::wstring norm(const fs::path &p) {
        auto s = lower(fs::path {p}.make_preferred().lexically_normal().wstring());
        while (s.size() > 3 && s.back() == L'\\') {
          s.pop_back();
        }
        if (s.size() == 3 && s[1] == L':' && s[2] == L'\\') {
          s.pop_back();
        }
        return s;
      }

      bool same_path(const fs::path &a, const fs::path &b) {
        return norm(a) == norm(b);
      }

      /// 路徑只印尾端（前面可能含使用者名稱）
      std::string tail(const fs::path &p) {
        const auto s = utf_utils::to_utf8(p.wstring());
        const auto pos = s.find_last_of("\\/");
        return pos == std::string::npos ? s : ".." + s.substr(pos);
      }

      /// 已開 handle 的最終路徑（去掉 `\\?\`）；網路路徑回空
      std::wstring final_path(HANDLE h) {
        std::wstring buf(1024, L'\0');
        DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n >= buf.size()) {
          buf.resize(n + 1);
          n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        }
        if (n == 0 || n >= buf.size()) {
          return {};
        }
        buf.resize(n);
        if (buf.starts_with(L"\\\\?\\UNC\\")) {
          return {};
        }
        if (buf.starts_with(L"\\\\?\\")) {
          buf.erase(0, 4);
        }
        return buf;
      }

      bool is_reparse(HANDLE h) {
        FILE_ATTRIBUTE_TAG_INFO tag {};
        if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
          return true;  // 查不到就當成不安全
        }
        return (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
      }

      // ── 主控台使用者 ─────────────────────────────────────────────────────
      struct user_t {
        handle_t token;
        std::wstring sid;
        DWORD rid = 0;
      };

      std::optional<user_t> console_user() {
        handle_t tok {platf::retrieve_users_token(false)};
        if (!tok) {
          return std::nullopt;
        }
        user_t u;
        DWORD len = 0;
        GetTokenInformation(tok.h, TokenUser, nullptr, 0, &len);
        std::vector<BYTE> buf(len ? len : 1);
        if (len && GetTokenInformation(tok.h, TokenUser, buf.data(), len, &len)) {
          PSID sid = reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid;
          if (sid && IsValidSid(sid)) {
            LPWSTR str = nullptr;
            if (ConvertSidToStringSidW(sid, &str)) {
              u.sid = str;
              LocalFree(str);
            }
            PUCHAR count_ptr = GetSidSubAuthorityCount(sid);
            if (count_ptr && *count_ptr > 0) {
              PDWORD sub_auth = GetSidSubAuthority(sid, static_cast<DWORD>(*count_ptr - 1));
              u.rid = sub_auth ? *sub_auth : 0;
            }
          }
        }
        u.token = std::move(tok);
        if (u.sid.empty()) {
          return std::nullopt;
        }
        return u;
      }

      /// 以使用者身分執行（有使用者時）；沒有使用者時 allow_system 決定要不要以 SYSTEM 執行
      bool as_user(const std::function<void()> &fn, bool allow_system) {
        auto u = console_user();
        if (!u) {
          if (allow_system) {
            fn();
            return true;
          }
          return false;
        }
        return !platf::impersonate_current_user(u->token.h, fn);
      }

      // ── 安全讀寫使用者可寫檔案 ─────────────────────────────────────────
      enum class rd_e {
        ok,
        missing,
        reparse,
        path,
        too_big,
        io,
      };

      const char *rd_name(rd_e r) {
        switch (r) {
          case rd_e::ok:
            return "ok";
          case rd_e::missing:
            return "missing";
          case rd_e::reparse:
            return "reparse";
          case rd_e::path:
            return "path";
          case rd_e::too_big:
            return "too-big";
          default:
            return "io";
        }
      }

      /// 以安全旗標開檔、拒絕 reparse point、比對最終路徑並取得大小（呼叫端決定身分）
      rd_e open_checked_file(const fs::path &p, handle_t &out, uint64_t &size) {
        handle_t h {CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        if (!h) {
          const DWORD e = GetLastError();
          return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? rd_e::missing : rd_e::io;
        }
        if (is_reparse(h.h)) {
          return rd_e::reparse;
        }
        if (!same_path(final_path(h.h), p)) {
          return rd_e::path;
        }
        LARGE_INTEGER sz {};
        if (!GetFileSizeEx(h.h, &sz) || sz.QuadPart < 0) {
          return rd_e::io;
        }
        size = static_cast<uint64_t>(sz.QuadPart);
        out = std::move(h);
        return rd_e::ok;
      }

      /// 呼叫端決定身分；tail=true 時超過上限只讀尾端 cap 位元組
      rd_e read_file_checked(const fs::path &p, size_t cap, bool tail_mode, std::string &out) {
        out.clear();
        uint64_t size = 0;
        handle_t h;
        if (const rd_e r = open_checked_file(p, h, size); r != rd_e::ok) {
          return r;
        }
        uint64_t want = size;
        if (want > cap) {
          if (!tail_mode) {
            return rd_e::too_big;
          }
          LARGE_INTEGER off;
          off.QuadPart = static_cast<LONGLONG>(size) - static_cast<LONGLONG>(cap);
          if (!SetFilePointerEx(h.h, off, nullptr, FILE_BEGIN)) {
            return rd_e::io;
          }
          want = cap;
        }
        out.resize(static_cast<size_t>(want));
        size_t got = 0;
        while (got < out.size()) {
          DWORD n = 0;
          if (!ReadFile(h.h, out.data() + got, static_cast<DWORD>(std::min<size_t>(out.size() - got, 1u << 20)), &n, nullptr)) {
            return rd_e::io;
          }
          if (n == 0) {
            break;
          }
          got += n;
        }
        out.resize(got);
        return rd_e::ok;
      }

      /// §VR-DXVK：read_file_checked 的「從 offset 起讀」版本（呼叫端決定身分）。檔案比 offset 短＝被重寫，從頭讀
      rd_e read_file_range_checked(const fs::path &p, uint64_t offset, size_t cap, std::string &out, uint64_t &file_size, bool &restarted) {
        out.clear();
        file_size = 0;
        restarted = false;
        handle_t h;
        uint64_t size = 0;
        if (const rd_e r = open_checked_file(p, h, size); r != rd_e::ok) {
          return r;
        }
        file_size = size;
        if (offset > file_size) {
          offset = 0;
          restarted = true;
        }
        LARGE_INTEGER off;
        off.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(h.h, off, nullptr, FILE_BEGIN)) {
          return rd_e::io;
        }
        out.resize(static_cast<size_t>(std::min<uint64_t>(file_size - offset, cap)));
        size_t got = 0;
        while (got < out.size()) {
          DWORD n = 0;
          if (!ReadFile(h.h, out.data() + got, static_cast<DWORD>(std::min<size_t>(out.size() - got, 1u << 20)), &n, nullptr)) {
            return rd_e::io;
          }
          if (n == 0) {
            break;
          }
          got += n;
        }
        out.resize(got);
        return rd_e::ok;
      }

      /// §VR-SCAN-BACKGROUND：同一個已檢查過的 handle 邊讀邊餵（不整份留在記憶體）；cap 上限在讀之前檢查
      rd_e read_file_stream_checked(const fs::path &p, uint64_t cap, size_t chunk, const std::function<bool(std::string_view)> &feed, const std::atomic<bool> *cancel) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          return rd_e::io;
        }
        uint64_t size = 0;
        handle_t h;
        if (const rd_e r = open_checked_file(p, h, size); r != rd_e::ok) {
          return r;
        }
        if (size > cap) {
          return rd_e::too_big;
        }
        const bool ok = ::vr::compat::stream_scan_chunks(size, chunk, [&h](char *buf, size_t want) -> long long {
          DWORD n = 0;
          if (!ReadFile(h.h, buf, static_cast<DWORD>(std::min<size_t>(want, 1u << 20)), &n, nullptr)) {
            return -1;
          }
          return static_cast<long long>(n);
        }, feed, cancel);
        return ok ? rd_e::ok : rd_e::io;
      }

      /// 有使用者時在模擬身分下讀，沒有時以 SYSTEM 讀
      rd_e read_user_file(const fs::path &p, size_t cap, bool tail_mode, std::string &out) {
        rd_e r = rd_e::io;
        if (!as_user([&]() {
              r = read_file_checked(p, cap, tail_mode, out);
            },
                     true)) {
          return rd_e::io;
        }
        return r;
      }

      /// 在目前身分下以暫存檔＋ReplaceFileW 原子寫入（呼叫端負責模擬）
      bool write_file_atomic(const fs::path &target, const std::string &data, std::string &why) {
        const fs::path tmp = fs::path {target}.concat(L".viple-tmp");
        {
          handle_t h {CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
          if (!h) {
            why = std::format("create tmp err={}", GetLastError());
            return false;
          }
          if (is_reparse(h.h) || !same_path(final_path(h.h), tmp)) {
            why = "tmp path";
            return false;
          }
          DWORD n = 0;
          if (!WriteFile(h.h, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) || n != data.size() || !FlushFileBuffers(h.h)) {
            why = std::format("write err={}", GetLastError());
            return false;
          }
        }
        const DWORD attrs = GetFileAttributesW(target.c_str());
        const bool ok = attrs == INVALID_FILE_ATTRIBUTES ? MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) :
                                                           ReplaceFileW(target.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr);
        if (!ok) {
          why = std::format("replace err={}", GetLastError());
          DeleteFileW(tmp.c_str());
          return false;
        }
        return true;
      }

      /// SYSTEM 寫 protected 目錄內的檔案（marker、state）
      bool write_system_file(const fs::path &target, const std::string &data) {
        std::string why;
        return write_file_atomic(target, data, why);
      }

      // ── registry ─────────────────────────────────────────────────────────
      std::wstring reg_sz(HKEY root, const wchar_t *key, const wchar_t *value) {
        DWORD bytes = 0;
        if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes == 0) {
          return {};
        }
        std::wstring s(bytes / sizeof(wchar_t), L'\0');
        if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, s.data(), &bytes) != ERROR_SUCCESS) {
          return {};
        }
        s.resize(wcsnlen(s.c_str(), s.size()));
        return s;
      }

      std::optional<DWORD> reg_dword(HKEY root, const std::wstring &key, const wchar_t *value) {
        DWORD v = 0, bytes = sizeof(v);
        if (RegGetValueW(root, key.c_str(), value, RRF_RT_REG_DWORD, nullptr, &v, &bytes) != ERROR_SUCCESS) {
          return std::nullopt;
        }
        return v;
      }

      // ── 行程 ─────────────────────────────────────────────────────────────
      struct proc_t {
        DWORD pid = 0;
        std::wstring image;
      };

      bool same_exe(std::wstring_view name, std::wstring_view exe) {
        return name.size() == exe.size() && _wcsnicmp(name.data(), exe.data(), exe.size()) == 0;
      }

      /// 查一份清單；false＝呼叫端用 Toolhelp。狀態放在非樣板函式裡，所有呼叫端共用一份
      bool query_process_list(platf::proclist::source_t::list_t &list) {
        using query_fn_t = LONG(NTAPI *)(ULONG, PVOID, ULONG, PULONG);
        static const auto nt_query = reinterpret_cast<query_fn_t>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
        static platf::proclist::source_t source;
        static std::atomic<int> logged {-1};
        const bool listed = source.query(
          [](unsigned info_class, void *buf, std::uint32_t size, std::uint32_t &got) -> std::int32_t {
            if (!nt_query) {
              return static_cast<std::int32_t>(0xC0000002);  // STATUS_NOT_IMPLEMENTED
            }
            ULONG written = 0;
            const auto status = nt_query(info_class, buf, size, &written);
            got = written;
            return status;
          },
          GetCurrentProcessId(),
          list
        );
        if (const int now = static_cast<int>(source.preferred()); logged.exchange(now, std::memory_order_relaxed) != now) {
          constexpr std::array names {"system information class 252"sv, "system information class 5"sv, "Toolhelp snapshots"sv};
          BOOST_LOG(info) << "[VIPLE-PROCLIST] listing processes with "sv << names[now];
        }
        return listed;
      }

      /**
       * @brief 走訪全部行程，f(編號, 執行檔名稱)。§REVIEW-1224 P11-8：先用便宜的查詢，不行才用 Toolhelp（proc_list_win.h）。
       * @details 順序和 Toolhelp 相同。列不出來時一筆都不會呼叫，和原本的快照失敗一樣。
       * @return true＝列舉成功（沒有符合的行程也算）；false＝查詢與快照都失敗，呼叫端分不出沒有與查不到。
       */
      template<class F>
      bool for_each_process(F &&f) {
        platf::proclist::source_t::list_t list;
        if (query_process_list(list)) {
          list.for_each(f);
          return true;
        }

        handle_t snap {CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
        if (!snap) {
          return false;
        }
        PROCESSENTRY32W pe {};
        pe.dwSize = sizeof(pe);
        BOOL ok = Process32FirstW(snap.h, &pe);
        if (!ok) {
          return false;
        }
        for (; ok; ok = Process32NextW(snap.h, &pe)) {
          f(static_cast<std::uint32_t>(pe.th32ProcessID), std::wstring_view {pe.szExeFile});
        }
        return GetLastError() == ERROR_NO_MORE_FILES;
      }

      /// 主控台 session 內映像名稱為 exe 的行程（附完整映像路徑）；false＝列舉失敗
      bool console_procs_checked(const wchar_t *exe, std::vector<proc_t> &out) {
        out.clear();
        const DWORD console = WTSGetActiveConsoleSessionId();
        return for_each_process([&](DWORD pid, std::wstring_view name) {
          if (!same_exe(name, exe)) {
            return;
          }
          DWORD sess = 0;
          if (!ProcessIdToSessionId(pid, &sess) || sess != console) {
            return;
          }
          proc_t p;
          p.pid = pid;
          handle_t h {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
          if (h) {
            std::wstring buf(1024, L'\0');
            DWORD n = static_cast<DWORD>(buf.size());
            if (QueryFullProcessImageNameW(h.h, 0, buf.data(), &n)) {
              buf.resize(n);
              p.image = buf;
            }
          }
          out.push_back(std::move(p));
        });
      }

      std::vector<proc_t> console_procs(const wchar_t *exe) {
        std::vector<proc_t> out;
        console_procs_checked(exe, out);
        return out;
      }

      bool wait_pid_exit(DWORD pid, std::chrono::milliseconds timeout) {
        handle_t h {OpenProcess(SYNCHRONIZE, FALSE, pid)};
        if (!h) {
          return true;  // 已經不在
        }
        return WaitForSingleObject(h.h, static_cast<DWORD>(timeout.count())) == WAIT_OBJECT_0;
      }

      int terminate_all(const wchar_t *exe) {
        int n = 0;
        for (const auto &p : console_procs(exe)) {
          handle_t h {OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, p.pid)};
          if (h && TerminateProcess(h.h, 1)) {
            WaitForSingleObject(h.h, 3000);
            ++n;
          }
        }
        return n;
      }

      // ── openvrpaths ──────────────────────────────────────────────────────
      struct openvrpaths_t {
        std::vector<std::wstring> runtime;
        std::vector<std::wstring> config;
        std::vector<std::wstring> external_drivers;
      };

      std::optional<fs::path> user_local_appdata() {
        auto u = console_user();
        if (!u) {
          return std::nullopt;
        }
        PWSTR base = nullptr;
        // flags=0：不可 KF_FLAG_CREATE（§S1-13）
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, u->token.h, &base)) || !base) {
          if (base) {
            CoTaskMemFree(base);
          }
          return std::nullopt;
        }
        fs::path p {base};
        CoTaskMemFree(base);
        return p;
      }

      /// §REVIEW-1103（B031-1）：openvrpaths.vrpath 在使用者可寫的 %LocalAppData%，裡面的路徑不可信。
      /// 只收「磁碟代號:\」開頭、而且不是網路磁碟的本機路徑：`\\host`、`//host`、`\/host`、`\\?\UNC\`、`\\.\` 一律拒絕，
      /// 避免 SYSTEM 身分去碰 SMB（強迫驗證、NTLM relay）。
      bool is_local_drive_path(const std::wstring &p) {
        if (p.size() < 3 || !std::iswalpha(p[0]) || p[1] != L':' || (p[2] != L'\\' && p[2] != L'/')) {
          return false;
        }
        const wchar_t root[] = {p[0], L':', L'\\', L'\0'};
        return GetDriveTypeW(root) != DRIVE_REMOTE;
      }

      /// §REVIEW-1213 H5：使用者可控路徑上的「這個檔案在不在」。原本直接以 SYSTEM 做 fs::is_regular_file／fs::exists，
      /// is_local_drive_path 只看字串：一般使用者在自己的目錄放一個 junction／symlink 指向 \\host\share，字串仍是 `C:\...`，
      /// 核心解析之後就由 SYSTEM 對外發 SMB 驗證（機器帳號 NetNTLM 外洩、可被 relay）。
      /// 改成：字串先過本機磁碟白名單；以主控台使用者身分開 handle（沒有使用者就當不存在，不以 SYSTEM 碰）；
      /// 最後一段是 reparse point、或最終路徑和要求的不同（中間某一層是 junction／symlink）都拒絕；目錄不算。
      bool user_regular_file(const fs::path &p) {
        const auto s = p.wstring();
        if (!is_local_drive_path(s) || s.find(L"..") != std::wstring::npos) {
          return false;
        }
        bool ok = false;
        const char *why = nullptr;
        as_user([&]() {
          handle_t h {CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
          if (!h) {
            return;
          }
          if (is_reparse(h.h)) {
            why = "reparse point";
            return;
          }
          if (!same_path(final_path(h.h), p)) {
            why = "path resolves elsewhere";
            return;
          }
          FILE_BASIC_INFO bi {};
          if (!GetFileInformationByHandleEx(h.h, FileBasicInfo, &bi, sizeof(bi)) || (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return;
          }
          ok = true;
        },
                false);
        if (why) {
          static std::atomic<int> logged {0};
          if (logged.fetch_add(1) < 3) {
            BOOST_LOG(warning) << "[VIPLE-VR-ORCH] ignoring " << tail(p) << ": " << why;
          }
        }
        return ok;
      }

      /// §REVIEW-1215 R018：使用者可控目錄的列舉。原本以 SYSTEM 直接 fs::directory_iterator 使用者可寫目錄，裡面的
      /// junction／symlink 會讓 SYSTEM 對外發 SMB 驗證。改成：字串先過本機磁碟白名單、不含 ..；以主控台使用者身分
      /// 開目錄 handle（沒有使用者就不碰）、拒絕 reparse point、最終路徑相符且確實是目錄，並在模擬身分下列舉。
      std::vector<fs::path> user_directory_entries(const fs::path &p) {
        std::vector<fs::path> out;
        const auto s = p.wstring();
        if (!is_local_drive_path(s) || s.find(L"..") != std::wstring::npos) {
          return out;
        }
        bool ok = false;
        as_user([&]() {
          handle_t h {CreateFileW(p.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
          if (!h) {
            return;
          }
          if (is_reparse(h.h)) {
            return;
          }
          if (!same_path(final_path(h.h), p)) {
            return;
          }
          FILE_BASIC_INFO bi {};
          if (!GetFileInformationByHandleEx(h.h, FileBasicInfo, &bi, sizeof(bi)) || !(bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return;
          }
          std::error_code ec;
          for (fs::directory_iterator it {p, ec}, end; !ec && it != end; it.increment(ec)) {
            out.push_back(it->path());
          }
          ok = !ec;
        },
               false);
        if (!ok) {
          out.clear();
        }
        return out;
      }

      std::optional<openvrpaths_t> read_openvrpaths() {
        const auto base = user_local_appdata();
        if (!base) {
          return std::nullopt;
        }
        std::string text;
        if (read_user_file(*base / L"openvr" / L"openvrpaths.vrpath", k_cap_1m, false, text) != rd_e::ok) {
          return std::nullopt;
        }
        const auto j = nlohmann::json::parse(text, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
          return std::nullopt;
        }
        openvrpaths_t o;
        auto grab = [&](const char *key, std::vector<std::wstring> &dst) {
          if (j.contains(key) && j[key].is_array()) {
            for (const auto &v : j[key]) {
              if (v.is_string()) {
                dst.push_back(utf_utils::from_utf8(v.get<std::string>()));
              }
            }
          }
        };
        grab("runtime", o.runtime);
        grab("config", o.config);
        grab("external_drivers", o.external_drivers);
        return o;
      }

      // ── 安裝目錄的 owner／DACL 檢查（§D.11 第 1 點）──────────────────
      bool sid_is(PSID sid, WELL_KNOWN_SID_TYPE t) {
        return IsWellKnownSid(sid, t) != FALSE;
      }

      bool sid_is_ti(PSID sid) {
        static const auto ti = []() -> std::vector<BYTE> {
          PSID psid = nullptr;
          if (ConvertStringSidToSidA(k_ti_sid, &psid)) {
            const DWORD len = GetLengthSid(psid);
            std::vector<BYTE> b(reinterpret_cast<BYTE *>(psid), reinterpret_cast<BYTE *>(psid) + len);
            LocalFree(psid);
            return b;
          }
          return {};
        }();
        if (ti.empty() || !sid || !IsValidSid(sid)) {
          return false;
        }
        return EqualSid(sid, const_cast<BYTE *>(ti.data())) != FALSE;
      }

      bool sid_admin(PSID sid) {
        return sid_is(sid, WinLocalSystemSid) || sid_is(sid, WinBuiltinAdministratorsSid) || sid_is_ti(sid);
      }

      /// @return nullopt = 通過；否則 reason（reparse｜path｜owner｜dacl｜volume｜missing）
      std::optional<std::string> check_dir(const fs::path &p, bool ancestor) {
        handle_t h {CreateFileW(p.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (!h) {
          return "missing"s;
        }
        if (is_reparse(h.h)) {
          return "reparse"s;
        }
        const auto fp = final_path(h.h);
        if (fp.empty()) {
          return "volume"s;
        }
        if (!same_path(fp, p)) {
          return "path"s;
        }
        DWORD vflags = 0;
        if (!GetVolumeInformationByHandleW(h.h, nullptr, 0, nullptr, nullptr, &vflags, nullptr, 0) || !(vflags & FILE_PERSISTENT_ACLS)) {
          return "volume"s;
        }
        PSID owner = nullptr;
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (GetSecurityInfo(h.h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
          return "dacl"s;
        }
        std::optional<std::string> bad;
        if (!owner || !sid_admin(owner)) {
          bad = "owner"s;
        } else if (!dacl) {
          bad = "dacl"s;
        } else {
          const DWORD install_bad = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED;
          const DWORD ancestor_bad = DELETE | FILE_DELETE_CHILD | WRITE_DAC | WRITE_OWNER | GENERIC_ALL;
          for (DWORD i = 0; i < dacl->AceCount && !bad; ++i) {
            ACE_HEADER *ace = nullptr;
            if (!GetAce(dacl, i, reinterpret_cast<void **>(&ace)) || ace->AceType != ACCESS_ALLOWED_ACE_TYPE) {
              continue;
            }
            if (ace->AceSize < sizeof(ACCESS_ALLOWED_ACE)) {
              bad = "dacl"s;
              break;
            }
            auto *a = reinterpret_cast<ACCESS_ALLOWED_ACE *>(ace);
            PSID sid = reinterpret_cast<PSID>(&a->SidStart);
            if (!IsValidSid(sid)) {
              bad = "dacl"s;
              break;
            }
            if (sid_admin(sid)) {
              continue;
            }
            const bool inherit_only = (ace->AceFlags & INHERIT_ONLY_ACE) != 0;
            if (inherit_only && (ancestor || sid_is(sid, WinCreatorOwnerSid))) {
              continue;
            }
            if (a->Mask & (ancestor ? ancestor_bad : install_bad)) {
              bad = "dacl"s;
            }
          }
        }
        LocalFree(sd);
        return bad;
      }

      /// 從根到 leaf 逐層檢查：安裝目錄（含）以下用嚴格規則，之上用祖先規則
      std::optional<std::pair<std::string, std::string>> check_chain(const fs::path &leaf) {
        const auto inst = norm(install_dir());
        std::vector<fs::path> chain;
        for (fs::path p = leaf; !p.empty(); p = p.parent_path()) {
          chain.push_back(p);
          if (p == p.parent_path()) {
            break;
          }
        }
        std::reverse(chain.begin(), chain.end());
        for (const auto &p : chain) {
          const auto n = norm(p);
          const bool ancestor = n.size() < inst.size() || (n != inst && !n.starts_with(inst + L"\\"));
          if (auto r = check_dir(p, ancestor)) {
            return std::make_pair(*r, tail(p));
          }
        }
        return std::nullopt;
      }

      /// 建 protected 目錄；已存在時驗證 owner 與非 reparse，並重設成 protected DACL（偏差：設計是改名成 .stale 重建）
      std::optional<std::string> ensure_protected_dir(const fs::path &p) {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(k_protected_sddl, SDDL_REVISION_1, &sd, nullptr)) {
          return "dacl"s;
        }
        SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
        std::optional<std::string> r;
        if (!CreateDirectoryW(p.c_str(), &sa)) {
          if (GetLastError() != ERROR_ALREADY_EXISTS) {
            r = "io"s;
          } else {
            handle_t h {CreateFileW(p.c_str(), READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
            PSID owner = nullptr;
            PSECURITY_DESCRIPTOR cur = nullptr;
            if (!h) {
              r = "stale-in-use"s;
            } else if (is_reparse(h.h)) {
              r = "reparse"s;
            } else if (!same_path(final_path(h.h), p)) {
              r = "path"s;
            } else if (GetSecurityInfo(h.h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &cur) != ERROR_SUCCESS || !owner || !sid_admin(owner)) {
              r = "owner"s;
            } else {
              BOOL present = FALSE, defaulted = FALSE;
              PACL dacl = nullptr;
              PSID sy = nullptr;
              GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
              GetSecurityDescriptorOwner(sd, &sy, &defaulted);
              if (SetSecurityInfo(h.h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sy, nullptr, dacl, nullptr) != ERROR_SUCCESS) {
                r = "dacl"s;
              }
            }
            if (cur) {
              LocalFree(cur);
            }
          }
        }
        LocalFree(sd);
        return r;
      }

      // ── Steam／SteamVR 探索 ──────────────────────────────────────────────
      struct steamvr_found_t {
        fs::path steam_root;
        fs::path runtime;
        std::string buildid;
        bool installed = false;
      };

      steamvr_found_t find_steamvr() {
        steamvr_found_t f;
        // 不看 SYSTEM 的 HKCU（§S1-13）
        auto root = reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
        if (root.empty()) {
          root = reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath");
        }
        if (root.empty()) {
          return f;
        }
        f.steam_root = root;
        std::vector<fs::path> libs {f.steam_root};
        std::string text;
        if (read_user_file(f.steam_root / L"steamapps" / L"libraryfolders.vdf", k_cap_1m, false, text) == rd_e::ok) {
          if (auto doc = viple::vdf::parse(text)) {
            if (const auto *lf = doc->child("libraryfolders"); lf && lf->is_map()) {
              for (const auto &[k, v] : lf->as_map()) {
                if (v.is_map()) {
                  const auto path = v.leaf_or("path");
                  // §REVIEW-1213 H5：libraryfolders.vdf 是使用者可寫的，裡面的路徑同樣只收本機磁碟、不含 ..
                  // （沒有主控台使用者時 read_user_file 會以 SYSTEM 讀，UNC 路徑就是 SYSTEM 對外連 SMB）
                  const fs::path lp_check {utf_utils::from_utf8(path)};
                  if (!path.empty() && is_local_drive_path(lp_check.wstring()) && lp_check.wstring().find(L"..") == std::wstring::npos) {
                    const fs::path lp {utf_utils::from_utf8(path)};
                    if (std::none_of(libs.begin(), libs.end(), [&](const fs::path &x) {
                          return same_path(x, lp);
                        })) {
                      libs.push_back(lp);
                    }
                  }
                }
              }
            }
          }
        }
        for (const auto &lib : libs) {
          if (read_user_file(lib / L"steamapps" / L"appmanifest_250820.acf", k_cap_1m, false, text) != rd_e::ok) {
            continue;
          }
          auto doc = viple::vdf::parse(text);
          const auto *st = doc ? doc->child("AppState") : nullptr;
          if (!st) {
            continue;
          }
          const auto installdir = st->leaf_or("installdir");
          const auto flags = std::strtoul(st->leaf_or("StateFlags", "0").c_str(), nullptr, 10);
          if (installdir.empty() || installdir.find_first_of("\\/:") != std::string::npos || installdir.find("..") != std::string::npos) {
            continue;
          }
          f.runtime = lib / L"steamapps" / L"common" / utf_utils::from_utf8(installdir);
          f.buildid = st->leaf_or("buildid");
          f.installed = (flags & 4u) && user_regular_file(f.runtime / L"bin" / L"win64" / L"vrserver.exe");  // §REVIEW-1213 H5
          break;
        }
        // openvrpaths runtime[0] 交叉比對：不一致時以 openvrpaths 為準（兩個都記 log）
        if (auto o = read_openvrpaths(); o && !o->runtime.empty()) {
          const fs::path rt {o->runtime.front()};
          const auto rts = rt.wstring();
          // 拒絕 UNC 網路路徑、非絕對路徑或包含 .. 的路徑，防止強迫驗證洩漏 (NTLM Relay) 與目錄走訪
          // §REVIEW-1103（B031-1）：原本只擋 `\\` 開頭，`//host/share`、`\/host`、`/\host` 這些 Win32 一樣當 UNC，
          // openvrpaths 又在使用者可寫的 %LocalAppData% → SYSTEM 身分會對外發 SMB 驗證。改成白名單：只收「磁碟代號:\」
          // 開頭的本機路徑（`\\?\`、`\\.\` 裝置路徑也一併排除），而且該磁碟不能是網路磁碟。
          if (is_local_drive_path(rts) && rt.is_absolute() && rts.find(L"..") == std::wstring::npos) {
            // §REVIEW-1213 H5：以使用者身分、拒絕 reparse point 檢查（字串白名單擋不住 junction）
            if (user_regular_file(rt / L"bin" / L"win64" / L"vrserver.exe") && !same_path(rt, f.runtime)) {
              BOOST_LOG(info) << "[VIPLE-VR-ORCH] steamvr runtime differs: appmanifest=" << tail(f.runtime) << " openvrpaths=" << tail(rt) << " (using openvrpaths)";
              f.runtime = rt;
              f.installed = true;
            }
          }
        }
        return f;
      }

      std::wstring vrserver_image_running() {
        for (const auto &p : console_procs(L"vrserver.exe")) {
          if (!p.image.empty()) {
            return p.image;
          }
        }
        return {};
      }

      std::string read_version_file() {
        std::ifstream in(install_dir() / L"steamvr" / L"viplestream.version", std::ios::binary);
        std::string v;
        std::getline(in, v);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) {
          v.pop_back();
        }
        return v;
      }

      // ── vrsettings 讀寫（guard）─────────────────────────────────────────
      struct guard_key_t {
        const char *section;
        const char *key;
        nlohmann::json value;
      };

      std::vector<guard_key_t> guard_keys() {
        return {
          {"steamvr", "forcedDriver", "viplestream"},
          {"driver_vrlink", "enable", false},
          // 2026-11-28：SteamVR 開著時啟動平面遊戲，Steam 會把它放進「桌面遊戲劇院」（一塊虛擬螢幕）。靠注入器變成 VR 的遊戲
          // （vr_shortcuts＋vr_launch_hooks，例：Palworld＋UEVR）注入之後，劇院與遊戲自己的 VR 畫面兩個來源輪流送給合成器，
          // 頭盔看到的是畫面中間一塊平面畫面與 VR 畫面交替閃爍，手把輸入也被劇院拿走。場次期間關掉、結束還原。
          {"dashboard", "autoShowGameTheater", false},
        };
      }

      std::optional<fs::path> vrsettings_path() {
        if (auto o = read_openvrpaths(); o && !o->config.empty()) {
          // §REVIEW-1103（B031-1 延伸）：config 路徑同樣來自使用者可寫的 openvrpaths，guard 會以 SYSTEM 讀寫它
          const fs::path cfg {o->config.front()};
          const auto cfgs = cfg.wstring();
          if (is_local_drive_path(cfgs) && cfgs.find(L"..") == std::wstring::npos) {
            return cfg / L"steamvr.vrsettings";
          }
          static std::atomic<bool> warned {false};
          if (!warned.exchange(true)) {
            BOOST_LOG(warning) << "[VIPLE-VR-ORCH] openvrpaths config path rejected (not a local drive path)";
          }
        }
        const auto env = cached_environment();
        if (!env.steam_root.empty()) {
          return fs::path {utf_utils::from_utf8(env.steam_root)} / L"config" / L"steamvr.vrsettings";
        }
        return std::nullopt;
      }

      fs::path marker_path(const std::wstring &sid) {
        return state_root() / L"guard" / (sid + L".json");
      }

      std::optional<nlohmann::json> read_marker(const fs::path &p) {
        std::string text;
        if (read_file_checked(p, k_cap_1m, false, text) != rd_e::ok) {
          return std::nullopt;
        }
        auto j = nlohmann::json::parse(text, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
          return std::nullopt;
        }
        return j;
      }

      std::string utc_now() {
        SYSTEMTIME st {};
        GetSystemTime(&st);
        return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
      }

      /// vrsettings 的使用者操作：讀（模擬身分）→ 解析（模擬外）
      enum class vs_e {
        ok,
        missing,
        read_fail,
        parse_fail,
      };

      vs_e load_vrsettings(const fs::path &p, nlohmann::ordered_json &out, std::string &raw) {
        const auto r = read_user_file(p, k_cap_1m, false, raw);
        if (r == rd_e::missing) {
          out = nlohmann::ordered_json::object();
          return vs_e::missing;
        }
        if (r != rd_e::ok) {
          return vs_e::read_fail;
        }
        out = nlohmann::ordered_json::parse(raw, nullptr, false);
        if (out.is_discarded() || !out.is_object()) {
          return vs_e::parse_fail;
        }
        return vs_e::ok;
      }

      bool store_vrsettings(const fs::path &p, const nlohmann::ordered_json &j, const std::string *backup, std::string &why) {
        const std::string data = j.dump(3);
        bool ok = false;
        if (!as_user([&]() {
              // 目錄 handle：不是 reparse、最終路徑與 openvrpaths 給的相同（擋祖先層 junction）
              handle_t d {CreateFileW(p.parent_path().c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
              if (!d || is_reparse(d.h) || !same_path(final_path(d.h), p.parent_path())) {
                why = "config dir path";
                return;
              }
              if (backup) {
                std::string bwhy;
                write_file_atomic(fs::path {p}.concat(L".viplestream-bak"), *backup, bwhy);
              }
              ok = write_file_atomic(p, data, why);
            },
                     false)) {
          why = "no user";
          return false;
        }
        return ok;
      }

      /// 讀一個鍵（沒有回 nullopt）
      std::optional<nlohmann::ordered_json> get_key(const nlohmann::ordered_json &j, const char *section, const char *key) {
        if (!j.contains(section) || !j[section].is_object() || !j[section].contains(key)) {
          return std::nullopt;
        }
        return j[section][key];
      }
    }  // namespace

    // ── 環境 ─────────────────────────────────────────────────────────────
    void refresh_volatile_environment(env_t &e) {
      e.user_present = console_user().has_value();
      e.console_locked = false;
      {
        // §VR-HOST-LOCKED：WTSSessionInfoEx 的 SessionFlags＝WTS_SESSIONSTATE_LOCK 表示鎖定（含開機自動登入後停在鎖定畫面）
        PWTSINFOEXW info = nullptr;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTSGetActiveConsoleSessionId(), WTSSessionInfoEx, (LPWSTR *) &info, &bytes) && info) {
          e.console_locked = bytes >= sizeof(WTSINFOEXW) && info->Level == 1 && info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
          WTSFreeMemory(info);
        }
      }
      DWORD self_sess = 0;
      ProcessIdToSessionId(GetCurrentProcessId(), &self_sess);
      e.session_ok = platf::is_running_as_system() && self_sess == WTSGetActiveConsoleSessionId();
    }

    env_t probe_environment(bool force_refresh, bool reuse_adapter) {
      {
        std::lock_guard lk(g_mtx);
        if (!force_refresh && g_env.probed && steady::now() - g_env_at < 60s) {
          return g_env;
        }
      }
      env_t e;
      e.probed = true;
      const auto sv = find_steamvr();
      e.steamvr_installed = sv.installed;
      e.steam_root = utf_utils::to_utf8(sv.steam_root.wstring());
      e.steamvr_runtime = utf_utils::to_utf8(sv.runtime.wstring());
      e.buildid = sv.buildid;

      const auto src = install_dir() / L"steamvr" / L"viplestream";
      if (auto bad = check_chain(src)) {
        e.install_dir_safe = false;
        e.unsafe_reason = bad->first + " level=" + bad->second;
      } else {
        e.install_dir_safe = true;
      }

      // 隨時會變的三項（使用者、鎖定、session）：和 PRECHECK 沿用探測結果時的補查是同一段
      refresh_volatile_environment(e);

      LUID luid {};
      std::string why;
      // 閒置時每 60 秒的例行探測：adapter 沒變過就不必再對每張卡建一次 D3D11 device
      e.adapter_rule_ok = reuse_adapter ? platf::dxgi::vr_pick_adapter_luid_cached(luid, why) : platf::dxgi::vr_pick_adapter_luid(luid, why);
      e.adapter_reason = e.adapter_rule_ok ? std::format("luid=0x{:08x}{:08x}", (uint32_t) luid.HighPart, luid.LowPart) : why;
      e.adapter_luid_low = luid.LowPart;
      e.adapter_luid_high = luid.HighPart;

      const auto xr = reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime");
      e.openxr_other = !xr.empty() && (sv.runtime.empty() || !norm(xr).starts_with(norm(sv.runtime) + L"\\"));
      e.driver_version = read_version_file();

      bool changed;
      {
        std::lock_guard lk(g_mtx);
        changed = !g_env.probed || g_env.steamvr_installed != e.steamvr_installed || g_env.install_dir_safe != e.install_dir_safe || g_env.adapter_rule_ok != e.adapter_rule_ok ||
                  g_env.session_ok != e.session_ok || g_env.user_present != e.user_present || g_env.buildid != e.buildid;
        g_env = e;
        g_env_at = steady::now();
      }
      if (changed) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] env installed=" << e.steamvr_installed << " buildid=" << e.buildid << " runtime=" << tail(sv.runtime) << " installDirSafe=" << e.install_dir_safe
                        << (e.install_dir_safe ? "" : " unsafe=" + e.unsafe_reason) << " user=" << e.user_present << " sessionOk=" << e.session_ok << " adapter=" << e.adapter_rule_ok << " (" << e.adapter_reason
                        << ") openxrOther=" << e.openxr_other << " driverVer=" << e.driver_version;
      }
      return e;
    }

    env_t cached_environment() {
      std::lock_guard lk(g_mtx);
      return g_env;
    }

    void refresh_cached_volatile_environment() {
      // 還沒探測過就不要把 probed 設成 true：其餘欄位仍是空的，pcvr_available 會誤判成 steamvr not installed。
      {
        std::lock_guard lk(g_mtx);
        if (!g_env.probed) {
          return;
        }
      }
      env_t vol;
      refresh_volatile_environment(vol);
      std::lock_guard lk(g_mtx);
      if (!g_env.probed) {
        return;
      }
      g_env.user_present = vol.user_present;
      g_env.console_locked = vol.console_locked;
      g_env.session_ok = vol.session_ok;
    }

    bool pcvr_available(std::string *reason) {
      auto set = [&](const char *r) {
        if (reason) {
          *reason = r;
        }
        return false;
      };
      if (g_disabled.load()) {
        return set("disabled until restart");
      }
      const auto e = cached_environment();
      if (!e.probed) {
        return set("not probed yet");
      }
      if (!e.steamvr_installed) {
        return set("steamvr not installed");
      }
      if (!e.install_dir_safe) {
        return set("install dir unsafe");
      }
      if (!e.session_ok) {
        return set("session mismatch");
      }
      if (!e.user_present) {
        return set("no console user");
      }
      if (!e.adapter_rule_ok) {
        return set("adapter mismatch");
      }
      const auto ph = vr::bridge::status().phase;
      if (ph == vr::bridge::phase_e::stopped || ph == vr::bridge::phase_e::no_pipe) {
        return set("pipe unavailable");
      }
      return true;
    }

    void disable_pcvr_until_restart() {
      g_disabled.store(true);
    }

    bool console_user_present() {
      handle_t tok {platf::retrieve_users_token(false)};
      return static_cast<bool>(tok);
    }

    uint32_t console_user_rid() {
      auto u = console_user();
      return u ? u->rid : 0;
    }

    uint32_t vrserver_pid() {
      const auto v = console_procs(L"vrserver.exe");
      return v.empty() ? 0 : v.front().pid;
    }

    bool vrserver_exiting() {
      const DWORD pid = vrserver_pid();
      if (!pid) {
        return false;
      }
      handle_t h {OpenProcess(SYNCHRONIZE, FALSE, pid)};
      return h && WaitForSingleObject(h.h, 0) == WAIT_OBJECT_0;
    }

    proc_snapshot_t snapshot_procs() {
      // 一次走訪取齊；每一欄的取法要和各自的無參數函式一致（vrserver_pid()＝第一個 vrserver.exe，
      // vrserver_image_running()＝第一個查得到映像的，detect_conflicts 的 VirtualDesktop 檢查＝有就算）
      proc_snapshot_t out;
      const DWORD console = WTSGetActiveConsoleSessionId();
      for_each_process([&](DWORD pid, std::wstring_view name) {
        const bool is_vrserver = same_exe(name, L"vrserver.exe");
        if (!is_vrserver && !same_exe(name, L"VirtualDesktop.Streamer.exe")) {
          return;
        }
        DWORD sess = 0;
        if (!ProcessIdToSessionId(pid, &sess) || sess != console) {
          return;
        }
        if (!is_vrserver) {
          out.vd_streamer = true;
          return;
        }
        if (out.vrserver_pid == 0) {
          out.vrserver_pid = pid;
        }
        if (out.vrserver_image.empty()) {
          handle_t h {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
          if (h) {
            std::wstring buf(1024, L'\0');
            DWORD n = static_cast<DWORD>(buf.size());
            if (QueryFullProcessImageNameW(h.h, 0, buf.data(), &n)) {
              buf.resize(n);
              out.vrserver_image = std::move(buf);
            }
          }
        }
      });
      return out;
    }

    uint32_t vrserver_uptime_ms() {
      const DWORD pid = vrserver_pid();
      if (!pid) {
        return 0;
      }
      handle_t h {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
      FILETIME created {}, exited {}, kernel {}, user {};
      if (!h || !GetProcessTimes(h.h, &created, &exited, &kernel, &user)) {
        return 0;
      }
      FILETIME now {};
      GetSystemTimeAsFileTime(&now);
      const auto to64 = [](const FILETIME &f) {
        return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
      };
      const uint64_t n = to64(now), s = to64(created);
      if (n <= s) {
        return 1;
      }
      const uint64_t ms = (n - s) / 10000;  // FILETIME 單位 100 ns
      return ms >= UINT32_MAX ? UINT32_MAX : std::max<uint32_t>(1, static_cast<uint32_t>(ms));
    }

    uint32_t wait_steamvr_settled() {
      constexpr uint32_t settle_ms = 20000;
      const auto t0 = steady::now();
      for (;;) {
        const uint32_t up = vrserver_uptime_ms();
        if (up == 0 || up >= settle_ms) {
          break;
        }
        // 防止系統時間異常調整或行程時間計算停滯導致無窮等待（逾時上限設為 settle_ms + 5000ms）
        if (steady::now() - t0 >= std::chrono::milliseconds(settle_ms + 5000)) {
          BOOST_LOG(warning) << "[VIPLE-VR-ORCH] wait_steamvr_settled timed out waiting for uptime";
          break;
        }
        std::this_thread::sleep_for(100ms);
      }
      const auto waited = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - t0).count());
      if (waited >= 100) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=quit-settle waitedMs=" << waited << " (vrserver uptime < " << settle_ms / 1000 << " s)";
      }
      return waited;
    }

    std::wstring expected_driver_host_image() {
      proc_snapshot_t procs;
      procs.vrserver_image = vrserver_image_running();
      return expected_driver_host_image(procs);
    }

    std::wstring expected_driver_host_image(const proc_snapshot_t &procs) {
      auto img = procs.vrserver_image;
      if (img.empty()) {
        const auto e = cached_environment();
        if (!e.steamvr_runtime.empty()) {
          img = (fs::path {utf_utils::from_utf8(e.steamvr_runtime)} / L"bin" / L"win64" / L"vrserver.exe").wstring();
        }
      }
      return img;
    }

    bool steam_logged_in() {
      return !viple::steam::read_active_user_id3().empty();
    }

    bool steam_auto_login_configured() {
      const auto u = console_user();
      if (!u) {
        return false;
      }
      return !reg_sz(HKEY_USERS, (u->sid + L"\\Software\\Valve\\Steam").c_str(), L"AutoLoginUser").empty();
    }

    bool steam_running() {
      return !console_procs(L"steam.exe").empty();
    }

    /// §VR-RELAUNCH-DIAG：Steam 用戶端是否在執行，包括自我更新空窗只剩 steamwebhelper.exe 的狀態。
    /// 回 nullopt＝行程清單列舉失敗（分不出沒有與查不到）；其他呼叫端仍用只看 steam.exe 的 steam_running()。
    std::optional<bool> steam_client_running() {
      const DWORD console = WTSGetActiveConsoleSessionId();
      bool steam = false;
      bool helper = false;
      const bool listed = for_each_process([&](DWORD pid, std::wstring_view name) {
        const bool is_steam = same_exe(name, L"steam.exe");
        if (!is_steam && !same_exe(name, L"steamwebhelper.exe")) {
          return;
        }
        DWORD sess = 0;
        if (!ProcessIdToSessionId(pid, &sess) || sess != console) {
          return;
        }
        if (is_steam) {
          steam = true;
        } else {
          helper = true;
        }
      });
      if (!listed) {
        return std::nullopt;
      }
      if (steam || helper) {
        return true;
      }
      return false;
    }

    namespace {
      std::string steam_root_dir() {
        auto root = cached_environment().steam_root;
        if (root.empty()) {
          root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));
        }
        if (root.empty()) {
          root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath"));
        }
        return root;
      }

      struct steam_running_app_t {
        uint32_t raw_id = 0;
        bool running = false;
      };

      steam_running_app_t query_steam_running_app() {
        steam_running_app_t r;
        const auto u = console_user();
        if (!u) {
          return r;
        }
        const auto id = reg_dword(HKEY_USERS, u->sid + L"\\Software\\Valve\\Steam", L"RunningAppID");
        if (!id || *id == 0) {
          return r;
        }
        r.raw_id = *id;
        // 2026-10-30 實測：遊戲退出後 RunningAppID 會殘留舊值（Apps\<id>\Running 已是 0）→ 兩個條件皆須符合才算執行中
        const auto running = reg_dword(HKEY_USERS, u->sid + L"\\Software\\Valve\\Steam\\Apps\\" + std::to_wstring(*id), L"Running");
        r.running = !running || *running != 0;
        return r;
      }
    }  // namespace

    bool start_steam_silent() {
      if (!console_user_present()) {
        return false;
      }
      const auto root = steam_root_dir();
      if (root.empty()) {
        return false;
      }
      const fs::path dir {utf_utils::from_utf8(root)};
      const fs::path exe = dir / L"steam.exe";
      // §REVIEW-1215 R018：steam_root 可能位於使用者可寫目錄，原本以 SYSTEM 做 fs::exists 會被 junction／symlink 帶去 SMB 驗證
      if (!user_regular_file(exe)) {
        return false;
      }
      const std::string cmd = std::format("\"{}\" -silent", utf_utils::to_utf8(exe.wstring()));
      boost::filesystem::path wd {dir.wstring()};
      std::error_code ec;
      auto env = boost::this_process::environment();
      auto child = platf::run_command(false, false, cmd, wd, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] steam start failed (" << utf_utils::errmsg(ec) << ')';
        return false;
      }
      child.detach();
      return true;
    }

    bool request_steam_shutdown() {
      if (!console_user_present() || !steam_running()) {
        return false;
      }
      const auto root = steam_root_dir();
      if (root.empty()) {
        return false;
      }
      const fs::path dir {utf_utils::from_utf8(root)};
      const fs::path exe = dir / L"steam.exe";
      // §REVIEW-1215 R018：同 start_steam_silent，不以 SYSTEM 直接 stat 使用者可寫的 steam_root
      if (!user_regular_file(exe)) {
        return false;
      }
      const std::string cmd = std::format("\"{}\" -shutdown", utf_utils::to_utf8(exe.wstring()));
      boost::filesystem::path wd {dir.wstring()};
      std::error_code ec;
      auto env = boost::this_process::environment();
      auto child = platf::run_command(false, false, cmd, wd, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] steam shutdown request failed (" << utf_utils::errmsg(ec) << ')';
        return false;
      }
      child.detach();
      return true;
    }

    int kill_steam_processes() {
      // 只結束主控台工作階段內的 Steam 行程，避免影響其他工作階段
      return terminate_all(L"steam.exe") + terminate_all(L"steamwebhelper.exe");
    }

    namespace {
      /// 行程載入了指定的模組；打不開或列不出來回 false
      bool process_has_module(DWORD pid, std::wstring_view module) {
        handle_t h {OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid)};
        if (!h) {
          return false;
        }
        std::vector<HMODULE> mods(1024);
        DWORD need = 0;
        if (!K32EnumProcessModulesEx(h.h, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &need, LIST_MODULES_ALL)) {
          return false;
        }
        mods.resize(std::min<std::size_t>(mods.size(), need / sizeof(HMODULE)));
        for (const HMODULE m : mods) {
          wchar_t name[MAX_PATH] {};
          const DWORD n = K32GetModuleBaseNameW(h.h, m, name, MAX_PATH);
          if (n != 0 && same_exe(std::wstring_view {name, n}, module)) {
            return true;
          }
        }
        return false;
      }
    }  // namespace

    bool steam_ui_loaded() {
      const auto steam = console_procs(L"steam.exe");
      return !steam.empty() && std::all_of(steam.begin(), steam.end(), [](const proc_t &p) {
        return process_has_module(p.pid, L"steamui.dll");
      });
    }

    bool close_steam_husk(const std::function<bool()> &stop) {
      const auto looks_like_husk = []() {
        const auto u = console_user();
        if (!u) {
          return false;
        }
        const std::wstring key = u->sid + L"\\Software\\Valve\\Steam\\ActiveProcess";
        ::vr::hold_stale::husk_check_t in;
        // 登錄先看：正常執行的 Steam 在這裡就結束，不用列舉行程。讀不到（沒裝過 Steam、登錄打不開）不算
        const auto pid = reg_dword(HKEY_USERS, key, L"pid");
        const auto user = reg_dword(HKEY_USERS, key, L"ActiveUser");
        if (!pid || !user || *pid != 0 || *user != 0) {
          return false;
        }
        std::vector<proc_t> steam;
        std::vector<proc_t> helper;
        if (!console_procs_checked(L"steam.exe", steam) || steam.empty() || !console_procs_checked(L"steamwebhelper.exe", helper)) {
          return false;
        }
        in.steam_procs = static_cast<int>(steam.size());
        in.helper_procs = static_cast<int>(helper.size());
        FILETIME now_ft {};
        GetSystemTimeAsFileTime(&now_ft);
        const uint64_t now = (uint64_t(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
        uint64_t youngest = 0;
        for (const auto &p : steam) {
          const uint64_t created = process_start_id(p.pid);  // 就是建立時刻（100 ns）
          if (created == 0 || created > now) {
            return false;
          }
          youngest = std::max(youngest, created);
        }
        in.youngest_age_ms = static_cast<int64_t>((now - youngest) / 10000);
        in.ui_loaded = steam_ui_loaded();
        return ::vr::hold_stale::is_steam_husk(in);
      };

      if (!looks_like_husk()) {
        return false;
      }
      const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(::vr::hold_stale::k_husk_confirm_ms);
      while (std::chrono::steady_clock::now() < until) {
        if (stop && stop()) {
          return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!looks_like_husk()) {
          return false;
        }
      }
      const int killed = terminate_all(L"steam.exe");
      BOOST_LOG(warning) << "[VIPLE-STEAM-HUSK] Steam had signed out and closed its windows but never exited - ended "
                         << killed << " leftover process(es) so that a new one can start";
      return killed > 0;
    }

    bool steam_active_ready() {
      const auto u = console_user();
      if (!u) {
        return false;
      }
      const auto procs = console_procs(L"steam.exe");
      if (procs.empty()) {
        return false;
      }
      const std::wstring key = u->sid + L"\\Software\\Valve\\Steam\\ActiveProcess";
      const auto active_user = reg_dword(HKEY_USERS, key, L"ActiveUser");
      const auto active_pid = reg_dword(HKEY_USERS, key, L"pid");
      if (!active_user || *active_user == 0 || !active_pid || *active_pid == 0) {
        return false;
      }
      for (const auto &p : procs) {
        if (p.pid == *active_pid) {
          return true;
        }
      }
      return false;
    }

    steam_process_t steam_process_identity() {
      const auto procs = console_procs(L"steam.exe");
      if (procs.empty()) {
        return {};
      }
      uint32_t active_pid = 0;
      if (const auto u = console_user()) {
        const auto pid_opt = reg_dword(HKEY_USERS, u->sid + L"\\Software\\Valve\\Steam\\ActiveProcess", L"pid");
        if (pid_opt) {
          active_pid = *pid_opt;
        }
      }
      steam_process_t first_valid;
      for (const auto &p : procs) {
        const uint64_t sid = process_start_id(p.pid);
        if (sid == 0) {
          continue;
        }
        if (active_pid != 0 && p.pid == active_pid) {
          return {p.pid, sid};
        }
        if (first_valid.pid == 0) {
          first_valid = {p.pid, sid};
        }
      }
      return first_valid;
    }

    uint32_t steam_running_app_id() {
      const auto r = query_steam_running_app();
      return r.running ? r.raw_id : 0;
    }

    uint32_t steam_any_game_running() {
      constexpr uint32_t k_unknown = UINT32_MAX;
      const auto u = console_user();
      if (!u) {
        return k_unknown;
      }
      const std::wstring apps = u->sid + L"\\Software\\Valve\\Steam\\Apps";
      HKEY key = nullptr;
      if (RegOpenKeyExW(HKEY_USERS, apps.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return k_unknown;
      }
      uint32_t found = 0;
      for (DWORD i = 0; found == 0; ++i) {
        wchar_t name[64] {};
        DWORD len = ARRAYSIZE(name);
        const LSTATUS st = RegEnumKeyExW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
          break;
        }
        if (st == ERROR_MORE_DATA) {
          continue;  // 不是 AppID（最多 10 位數）
        }
        if (st != ERROR_SUCCESS) {
          found = k_unknown;
          break;
        }
        const auto id = static_cast<uint32_t>(std::wcstoul(name, nullptr, 10));
        if (id != 0 && id != k_steamvr_app_id && reg_dword(HKEY_USERS, apps + L"\\" + name, L"Running").value_or(0) != 0) {
          found = id;
        }
      }
      RegCloseKey(key);
      return found;
    }

    bool launch_steamvr() {
      if (!console_user_present()) {
        return false;
      }
      // §VR-NODASH（2026-10-03，Frame 實測）：以使用者身分直接執行 vrstartup.exe（同遊戲自己帶起 SteamVR）。
      // 透過 steam://rungameid/250820 等於從收藏庫「執行 SteamVR」：Steam 會打開主控台顯示目前 app 的頁面，
      // 串流畫面一開場就疊著 host 的主控台；Steam 的 RunningAppID 也會變成 250820（在 vrmanifest 裡），
      // 下一次 /launch 被 detect_conflicts 當成別的 VR app 回 VRLINK_ACTIVE。找不到或起不來才退回 Steam URL。
      const auto e = cached_environment();
      if (!e.steamvr_runtime.empty()) {
        const fs::path bin = fs::path {utf_utils::from_utf8(e.steamvr_runtime)} / L"bin" / L"win64";
        const fs::path exe = bin / L"vrstartup.exe";
        // §REVIEW-1213 H5：runtime 路徑可能來自 openvrpaths（使用者可寫），不以 SYSTEM 直接 stat
        if (user_regular_file(exe)) {
          const std::string cmd = std::format("\"{}\"", utf_utils::to_utf8(exe.wstring()));
          boost::filesystem::path wd {bin.wstring()};
          std::error_code ec;
          auto env = boost::this_process::environment();
          auto child = platf::run_command(false, false, cmd, wd, env, nullptr, ec, nullptr);
          if (!ec) {
            child.detach();
            BOOST_LOG(info) << "[VIPLE-VR-ORCH] launch-steamvr via vrstartup.exe";
            return true;
          }
          BOOST_LOG(warning) << "[VIPLE-VR-ORCH] vrstartup.exe start failed (" << utf_utils::errmsg(ec)
                             << ") - falling back to steam://rungameid/250820";
        }
      }
      platf::open_url("steam://rungameid/250820");
      return true;
    }

    bool launch_vr_app(const std::string &url, const std::string &app_id, const std::string &args) {
      // §VR-SHORTCUT：-applaunch 不會跳 Steam 的確認視窗。steam://run/<id>//<args>/ 會跳，不要用。
      // 只引用 steam.exe；id 是數字、args 再驗過字元集，所以後面不再加引號（引號、&、| 都不在允許的字元裡）。
      if (!args.empty()) {
        bool launched = false;
        if (!::vr::shortcuts::app_id_ok(app_id) || !::vr::shortcuts::args_ok(args)) {
          BOOST_LOG(warning) << "[VIPLE-VR-SHORTCUT] launch rejected: app id or args failed validation; falling back to vr_launch_url";
        } else if (!console_user_present()) {
          BOOST_LOG(warning) << "[VIPLE-VR-SHORTCUT] launch app=" << app_id << " failed: no console user; falling back to vr_launch_url";
        } else {
          // 跟 vr_manifest_app_ids 一樣：先快取的 steam_root，沒有再讀 WOW6432Node。
          // 再補 HKLM\SOFTWARE\Valve\Steam（find_steamvr 有、vrmanifest 那條沒有），32-bit 登錄路徑不在時才找得到。
          auto root = cached_environment().steam_root;
          if (root.empty()) {
            root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));
          }
          if (root.empty()) {
            root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath"));
          }
          const std::filesystem::path dir = root.empty() ? std::filesystem::path {} : std::filesystem::path {utf_utils::from_utf8(root)};
          const std::filesystem::path exe = dir / L"steam.exe";
          // §REVIEW-1215 R018：同 start_steam_silent，不以 SYSTEM 直接 stat 使用者可寫的 steam_root
          if (root.empty() || !user_regular_file(exe)) {
            BOOST_LOG(warning) << "[VIPLE-VR-SHORTCUT] launch app=" << app_id << " failed: steam.exe not found; falling back to vr_launch_url";
          } else {
            const std::string cmd = std::format("\"{}\" -applaunch {} {}", utf_utils::to_utf8(exe.wstring()), app_id, args);
            BOOST_LOG(info) << "[VIPLE-VR-SHORTCUT] launch app=" << app_id << " via steam -applaunch args=\"" << args << '"';
            boost::filesystem::path wd {dir.wstring()};
            std::error_code ec;
            auto env = boost::this_process::environment();
            auto child = platf::run_command(false, false, cmd, wd, env, nullptr, ec, nullptr);
            if (ec) {
              BOOST_LOG(warning) << "[VIPLE-VR-SHORTCUT] launch app=" << app_id << " failed (" << utf_utils::errmsg(ec) << "); falling back to vr_launch_url";
            } else {
              child.detach();
              launched = true;
            }
          }
        }
        if (launched) {
          return true;
        }
      }

      static const std::regex ok_url {R"(^steam://(launch/\d{1,10}/(VR|openxr)|rungameid/\d{1,10})$)"};
      if (!std::regex_match(url, ok_url) || !console_user_present()) {
        return false;
      }
      platf::open_url(url);
      return true;
    }

    bool process_running(const std::string &exe_name) {
      if (exe_name.empty()) {
        return false;
      }
      const std::wstring w = utf_utils::from_utf8(exe_name);
      return !console_procs(w.c_str()).empty();
    }

    const char *foreground_kind() {
      const HWND fg = GetForegroundWindow();
      if (!fg) {
        return "none";
      }
      DWORD pid = 0;
      GetWindowThreadProcessId(fg, &pid);
      if (pid == 0) {
        return "none";
      }
      if (pid == GetCurrentProcessId()) {
        return "self";
      }
      const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!h) {
        return "other";
      }
      wchar_t path[1024];
      DWORD len = static_cast<DWORD>(std::size(path));
      const bool ok = QueryFullProcessImageNameW(h, 0, path, &len) != 0;
      CloseHandle(h);
      if (!ok || len == 0) {
        return "other";
      }
      std::wstring p(path, len);
      for (auto &c : p) {
        c = static_cast<wchar_t>(std::towlower(c));
      }
      if (p.find(L"\\steamapps\\common\\") != std::wstring::npos) {
        return "game";
      }
      const auto slash = p.find_last_of(L'\\');
      const std::wstring name = slash == std::wstring::npos ? p : p.substr(slash + 1);
      if (name == L"steam.exe" || name == L"steamwebhelper.exe") {
        return "steam";
      }
      if (name == L"explorer.exe") {
        return "shell";
      }
      return "other";
    }

    bool terminate_pid(uint32_t pid) {
      if (pid == 0) {
        return false;
      }
      const HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
      if (!h) {
        return false;
      }
      const bool ok = TerminateProcess(h, 0) != 0;
      if (ok) {
        WaitForSingleObject(h, 3000);
      }
      CloseHandle(h);
      return ok;
    }

    uint64_t process_start_id(uint32_t pid) {
      if (pid == 0) {
        return 0;
      }
      handle_t h {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
      if (!h) {
        return 0;
      }
      FILETIME created {}, exited {}, kernel {}, user {};
      if (!GetProcessTimes(h.h, &created, &exited, &kernel, &user)) {
        return 0;
      }
      return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    }

    bool terminate_pid_if_same(uint32_t pid, uint64_t start_id) {
      if (pid == 0 || start_id == 0) {
        return false;
      }
      // 先握住 handle 再核對建立時刻：核對之後 PID 不會再被重用（handle 讓程序物件留著）
      handle_t h {OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
      if (!h) {
        return false;
      }
      FILETIME created {}, exited {}, kernel {}, user {};
      if (!GetProcessTimes(h.h, &created, &exited, &kernel, &user) || ((uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime) != start_id) {
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] pid=" << pid << " is no longer the process we recorded; not terminating it";
        return false;
      }
      if (WaitForSingleObject(h.h, 0) == WAIT_OBJECT_0) {
        return false;  // 已經結束
      }
      const bool ok = TerminateProcess(h.h, 0) != 0;
      if (ok) {
        WaitForSingleObject(h.h, 3000);
      }
      return ok;
    }

    bool run_launch_hook(const std::string &command) {
      if (command.empty() || !console_user_present()) {
        return false;
      }
      // 工作目錄用系統目錄：指令是主機擁有者寫的完整指令列，不依賴目前目錄
      wchar_t sysdir[MAX_PATH] = {};
      const UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
      boost::filesystem::path wd {n > 0 && n < MAX_PATH ? std::wstring {sysdir, n} : std::wstring {L"C:\\"}};
      std::error_code ec;
      auto env = boost::this_process::environment();
      auto child = platf::run_command(false, false, command, wd, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-LAUNCH-HOOK] failed to start (" << utf_utils::errmsg(ec) << ')';
        return false;
      }
      child.detach();
      return true;
    }

    bool request_vrmonitor_quit() {
      const DWORD pid = vrserver_pid();
      if (!pid) {
        return false;
      }
      // §D.8 第 2 步：結束主控台 session 內的 vrmonitor（WM_CLOSE 實測 30 s 內關不掉）→ vrserver 約 1 s 內 Graceful exit
      const int n = terminate_all(L"vrmonitor.exe");
      BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=quit-vrmonitor terminated=" << n << " vrserverPid=" << pid;
      return n > 0;
    }

    quit_e quit_steamvr(bool allow_kill) {
      const DWORD pid = vrserver_pid();
      if (!pid) {
        return quit_e::not_running;
      }
      // §QUIT-SETTLE：啟動期就結束 vrmonitor 會讓 vrserver 偶發當掉、下一次進 safe mode（見 wait_steamvr_settled）
      wait_steamvr_settled();
      request_vrmonitor_quit();
      if (wait_pid_exit(pid, 15s)) {
        return quit_e::exited;
      }
      if (!allow_kill) {
        return quit_e::failed;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-ORCH] steamvr-kill";
      terminate_all(L"vrcompositor.exe");
      terminate_all(L"vrserver.exe");
      return wait_pid_exit(pid, 5s) ? quit_e::killed : quit_e::failed;
    }

    run_result_t run_vrpathreg(const std::string &verb, const std::string &path_utf8) {
      run_result_t r;
      if (verb != "adddriver" && verb != "removedriver") {
        return r;
      }
      const auto e = cached_environment();
      if (e.steamvr_runtime.empty() || path_utf8.find_first_of("\"\r\n") != std::string::npos) {
        return r;
      }
      const fs::path bin = fs::path {utf_utils::from_utf8(e.steamvr_runtime)} / L"bin" / L"win64";
      const std::string cmd = std::format("\"{}\" {} \"{}\"", utf_utils::to_utf8((bin / L"vrpathreg.exe").wstring()), verb, path_utf8);
      boost::filesystem::path wd {bin.wstring()};
      std::error_code ec;
      auto env = boost::this_process::environment();
      auto child = platf::run_command(false, false, cmd, wd, env, nullptr, ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] vrpathreg start failed: " << utf_utils::errmsg(ec);
        return r;
      }
      r.started = true;
      HANDLE h = child.native_handle();
      const DWORD wait_res = WaitForSingleObject(h, 15000);
      if (wait_res != WAIT_OBJECT_0) {
        r.timed_out = (wait_res == WAIT_TIMEOUT);
        if (TerminateProcess(h, 1)) {
          WaitForSingleObject(h, 2000);
        }
      }
      DWORD code = 0;
      if (GetExitCodeProcess(h, &code)) {
        r.exit_code = static_cast<int>(code);
      }
      child.detach();
      return r;
    }

    std::optional<std::vector<std::string>> registered_viplestream_drivers() {
      auto o = read_openvrpaths();
      if (!o) {
        return std::nullopt;
      }
      std::vector<std::string> out;
      for (const auto &d : o->external_drivers) {
        // 以目錄名判定（manifest name == "viplestream" 的目錄一律叫 viplestream；偏差：不讀每個 manifest）
        if (lower(fs::path {d}.make_preferred().lexically_normal().filename().wstring()) == L"viplestream" ||
            lower(fs::path {d}.make_preferred().lexically_normal().parent_path().filename().wstring()) == L"viplestream") {
          out.push_back(utf_utils::to_utf8(d));
        }
      }
      return out;
    }

    int remove_other_registrations(const std::string &keep_dir_utf8) {
      const auto regs = registered_viplestream_drivers();
      if (!regs) {
        return -1;
      }
      int n = 0;
      const fs::path keep {utf_utils::from_utf8(keep_dir_utf8)};
      for (const auto &r : *regs) {
        if (!keep_dir_utf8.empty() && same_path(fs::path {utf_utils::from_utf8(r)}, keep)) {
          continue;
        }
        const auto rr = run_vrpathreg("removedriver", r);
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=unregister-other path=" << tail(fs::path {utf_utils::from_utf8(r)}.parent_path()) << " started=" << rr.started << " rc=" << rr.exit_code;
        ++n;
      }
      return n;
    }

    deploy_result_t deploy_driver() {
      deploy_result_t r;
      auto refuse = [&](std::string reason, std::string level) {
        r.ok = false;
        r.reason = std::move(reason);
        r.level = std::move(level);
        BOOST_LOG(error) << "[VIPLE-VR-ORCH] deploy-refused reason=" << r.reason << " level=" << r.level;
        return r;
      };
      const auto inst = install_dir();
      const auto src_root = inst / L"steamvr";
      const auto src = src_root / L"viplestream";
      if (auto bad = check_chain(src)) {
        return refuse(bad->first == "missing" ? "source" : bad->first, bad->second);
      }
      r.version = read_version_file();
      static const std::regex ver_re {R"(^(\d+\.\d+\.\d+)-h([0-9a-f]{8})$)"};
      std::smatch m;
      if (!std::regex_match(r.version, m, ver_re) || m[1].str() != PROJECT_VERSION) {
        return refuse("version", "viplestream.version");
      }
      const auto manifest = src_root / L"viplestream.sha256";
      const auto mhash = self_update::sha256_file(manifest);
      if (mhash.size() < 8 || mhash.substr(0, 8) != m[2].str()) {
        return refuse("hash", "viplestream.sha256");
      }
      struct entry_t {
        std::string sha;
        std::string rel;
      };
      std::vector<entry_t> entries;
      {
        std::ifstream in(manifest, std::ios::binary);
        std::string line;
        static const std::regex line_re {R"(^([0-9a-f]{64})  viplestream/([A-Za-z0-9_.\-/]+)$)"};
        while (std::getline(in, line)) {
          if (!line.empty() && line.back() == '\r') {
            line.pop_back();
          }
          if (line.empty()) {
            continue;
          }
          std::smatch lm;
          if (!std::regex_match(line, lm, line_re) || lm[2].str().find("..") != std::string::npos) {
            return refuse("hash", "manifest-line");
          }
          entries.push_back({lm[1].str(), lm[2].str()});
        }
      }
      if (entries.empty()) {
        return refuse("hash", "manifest-empty");
      }
      for (const auto &en : entries) {
        if (self_update::sha256_file(src / utf_utils::from_utf8(en.rel)) != en.sha) {
          return refuse("hash", "src/" + en.rel);
        }
      }

      // 目的地：config（安裝目錄規則）→ config\steamvr、guard、<ver>、<ver>\viplestream…（protected）
      if (auto bad = check_chain(inst / L"config")) {
        return refuse(bad->first, bad->second);
      }
      const auto root = state_root();
      const auto ver_dir = root / utf_utils::from_utf8(r.version);
      const auto dst = ver_dir / L"viplestream";
      for (const auto &d : {root, root / L"guard", ver_dir, dst}) {
        if (auto bad = ensure_protected_dir(d)) {
          return refuse(*bad, tail(d));
        }
      }
      bool all_same = true;
      for (const auto &en : entries) {
        std::error_code ec;
        const auto f = dst / utf_utils::from_utf8(en.rel);
        if (!fs::is_regular_file(f, ec) || self_update::sha256_file(f) != en.sha) {
          all_same = false;
          break;
        }
      }
      if (all_same) {
        r.reused = true;
      } else {
        for (const auto &en : entries) {
          const auto rel = fs::path {utf_utils::from_utf8(en.rel)}.make_preferred();
          fs::path cur = dst;
          for (auto it = rel.begin(); it != rel.end() && std::next(it) != rel.end(); ++it) {
            cur /= *it;
            if (auto bad = ensure_protected_dir(cur)) {
              return refuse(*bad, tail(cur));
            }
          }
          const auto to = dst / rel;
          if (!CopyFileW((src / rel).c_str(), to.c_str(), FALSE)) {
            return refuse(GetLastError() == ERROR_SHARING_VIOLATION ? "stale-in-use" : "io", en.rel);
          }
          if (self_update::sha256_file(to) != en.sha) {
            return refuse("hash", "dst/" + en.rel);
          }
        }
      }
      if (auto bad = check_chain(dst)) {
        return refuse(bad->first, bad->second);
      }
      std::string fv;
      if (!platf::getFileVersionInfo(dst / L"bin" / L"win64" / L"driver_viplestream.dll", fv) || fv != std::string {PROJECT_VERSION} + ".0") {
        return refuse("version", "driver_viplestream.dll=" + fv);
      }
      r.ok = true;
      r.driver_dir = utf_utils::to_utf8(dst.wstring());
      return r;
    }

    void prune_old_versions(const std::string &keep_version) {
      static const std::regex ver_re {R"(^\d+\.\d+\.\d+-h[0-9a-f]{8}$)"};
      std::error_code ec;
      for (const auto &d : fs::directory_iterator(state_root(), ec)) {
        const auto name = utf_utils::to_utf8(d.path().filename().wstring());
        if (name == keep_version || !std::regex_match(name, ver_re) || !d.is_directory(ec) || platf::final_path::is_link(d.path())) {
          continue;  // 連結不刪：fs::remove_all 認不出目錄連結，會進去把它指到的內容刪掉
        }
        std::error_code rm;
        fs::remove_all(d.path(), rm);
        BOOST_LOG(info) << "[VIPLE-VR-ORCH] step=prune ver=" << name << " result=" << (rm ? "kept(in-use)" : "removed");
      }
    }

    // ── guard ────────────────────────────────────────────────────────────
    guard_report_t guard_apply() {
      guard_report_t g;
      if (vrserver_pid()) {
        g.result = guard_e::vrserver_running;
        return g;
      }
      auto u = console_user();
      if (!u) {
        g.result = guard_e::no_user;
        return g;
      }
      const auto vs = vrsettings_path();
      if (!vs) {
        g.detail = "no vrsettings path";
        return g;
      }
      nlohmann::ordered_json j;
      std::string raw;
      const auto lr = load_vrsettings(*vs, j, raw);
      if (lr == vs_e::read_fail || lr == vs_e::parse_fail) {
        g.detail = lr == vs_e::parse_fail ? "parse" : "read";
        return g;  // 解析失敗絕不覆蓋
      }
      if (auto en = get_key(j, "driver_viplestream", "enable"); en && en->is_boolean() && !en->get<bool>()) {
        g.user_disabled_driver = true;
        g.result = guard_e::ok;
        g.detail = "driver_viplestream.enable=false";
        return g;
      }
      bool safe_mode = false;
      if (auto sm = get_key(j, "driver_viplestream", "blocked_by_safe_mode"); sm && sm->is_boolean() && sm->get<bool>()) {
        safe_mode = true;
        g.safe_mode_blocked = true;
        j["driver_viplestream"].erase("blocked_by_safe_mode");  // 不列入 guard 還原
      }

      const auto mpath = marker_path(u->sid);
      auto marker = read_marker(mpath);
      if (!marker) {
        nlohmann::json keys = nlohmann::json::array();
        for (const auto &k : guard_keys()) {
          const bool sec = j.contains(k.section) && j[k.section].is_object();
          const auto old = get_key(j, k.section, k.key);
          keys.push_back({{"section", k.section}, {"key", k.key}, {"section_existed", sec}, {"existed", old.has_value()}, {"old", old ? nlohmann::json::parse(old->dump()) : nlohmann::json()}, {"wrote", k.value}});
        }
        marker = nlohmann::json {{"v", 1}, {"sid", utf_utils::to_utf8(u->sid)}, {"vrsettings", utf_utils::to_utf8(vs->wstring())}, {"file_existed", lr == vs_e::ok}, {"driver_ver", read_version_file()}, {"applied_utc", utc_now()}, {"state", "applying"}, {"keys", keys}};
        if (auto bad = ensure_protected_dir(state_root()); bad || ensure_protected_dir(state_root() / L"guard")) {
          g.detail = "marker dir";
          return g;
        }
        if (!write_system_file(mpath, marker->dump(2))) {
          g.detail = "marker write";
          return g;
        }
      }
      bool changed = safe_mode;
      for (const auto &k : guard_keys()) {
        const auto cur = get_key(j, k.section, k.key);
        if (!cur || nlohmann::json::parse(cur->dump()) != k.value) {
          if (!j.contains(k.section) || !j[k.section].is_object()) {
            j[k.section] = nlohmann::ordered_json::object();
          }
          j[k.section][k.key] = nlohmann::ordered_json::parse(k.value.dump());
          changed = true;
        }
      }
      if (changed) {
        std::string why;
        if (!store_vrsettings(*vs, j, lr == vs_e::ok ? &raw : nullptr, why)) {
          g.detail = "write: " + why;
          return g;
        }
        // 重讀驗證
        nlohmann::ordered_json v;
        std::string raw2;
        if (load_vrsettings(*vs, v, raw2) != vs_e::ok) {
          g.detail = "verify read";
          return g;
        }
        for (const auto &k : guard_keys()) {
          const auto cur = get_key(v, k.section, k.key);
          if (!cur || nlohmann::json::parse(cur->dump()) != k.value) {
            g.detail = std::format("verify {}.{}", k.section, k.key);
            return g;
          }
        }
      }
      (*marker)["state"] = "applied";
      write_system_file(mpath, marker->dump(2));
      if (safe_mode) {
        BOOST_LOG(warning) << "[VIPLE-VR-ORCH] safe-mode unblocked ver=" << read_version_file();
      }
      g.result = guard_e::ok;
      g.detail = changed ? "applied" : "already-applied";
      return g;
    }

    guard_report_t guard_restore() {
      guard_report_t g;
      auto u = console_user();
      if (!u) {
        g.result = guard_pending() ? guard_e::no_user : guard_e::nothing_to_do;
        return g;
      }
      const auto mpath = marker_path(u->sid);
      auto marker = read_marker(mpath);
      if (!marker) {
        std::error_code ec;
        g.result = fs::exists(mpath, ec) ? guard_e::failed : guard_e::nothing_to_do;
        g.detail = g.result == guard_e::failed ? "marker parse" : "";
        return g;
      }
      if (vrserver_pid()) {
        g.result = guard_e::vrserver_running;
        return g;
      }
      const fs::path vs {utf_utils::from_utf8(marker->value("vrsettings", ""))};
      const auto expect = vrsettings_path();
      if (vs.empty() || !expect || !same_path(vs, *expect)) {
        g.detail = "vrsettings path changed";
        return g;
      }
      nlohmann::ordered_json j;
      std::string raw;
      const auto lr = load_vrsettings(vs, j, raw);
      if (lr == vs_e::read_fail || lr == vs_e::parse_fail) {
        g.detail = lr == vs_e::parse_fail ? "parse" : "read";
        return g;
      }
      bool changed = false;
      std::string skipped;
      for (const auto &k : (*marker)["keys"]) {
        if (!k.is_object()) {
          continue;
        }
        const auto sec = k.value("section", "");
        const auto key = k.value("key", "");
        const auto cur = get_key(j, sec.c_str(), key.c_str());
        if (!cur || nlohmann::json::parse(cur->dump()) != k["wrote"]) {
          skipped += " " + sec + "." + key;
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] guard-restore skipped key=" << sec << "." << key << " reason=changed";
          continue;
        }
        if (k.value("existed", false)) {
          j[sec][key] = nlohmann::ordered_json::parse(k["old"].dump());
        } else {
          j[sec].erase(key);
          if (!k.value("section_existed", true) && j[sec].empty()) {
            j.erase(sec);
          }
        }
        changed = true;
      }
      if (changed) {
        std::string why;
        if (!store_vrsettings(vs, j, nullptr, why)) {
          g.detail = "write: " + why;
          return g;
        }
      }
      std::error_code ec;
      fs::remove(mpath, ec);
      g.result = guard_e::ok;
      g.detail = changed ? "restored" + (skipped.empty() ? ""s : " skipped:" + skipped) : "unchanged" + (skipped.empty() ? ""s : " skipped:" + skipped);
      return g;
    }

    bool guard_pending() {
      std::error_code ec;
      for (const auto &d : fs::directory_iterator(state_root() / L"guard", ec)) {
        if (d.path().extension() == L".json") {
          return true;
        }
      }
      return false;
    }

    std::string guard_keys_snapshot() {
      const auto vs = vrsettings_path();
      if (!vs) {
        return "no-path";
      }
      nlohmann::ordered_json j;
      std::string raw;
      const auto lr = load_vrsettings(*vs, j, raw);
      if (lr == vs_e::read_fail || lr == vs_e::parse_fail) {
        return "unreadable";
      }
      std::string out;
      for (const auto &[sec, key] : {std::pair {"steamvr", "forcedDriver"}, std::pair {"driver_vrlink", "enable"}, std::pair {"driver_viplestream", "enable"}, std::pair {"driver_viplestream", "blocked_by_safe_mode"}}) {
        const auto v = get_key(j, sec, key);
        out += std::format("{}{}.{}={}", out.empty() ? "" : " ", sec, key, v ? v->dump() : "<absent>");
      }
      return out;
    }

    bool safe_mode_blocked() {
      const auto vs = vrsettings_path();
      if (!vs) {
        return false;
      }
      nlohmann::ordered_json j;
      std::string raw;
      if (load_vrsettings(*vs, j, raw) != vs_e::ok) {
        return false;
      }
      const auto sm = get_key(j, "driver_viplestream", "blocked_by_safe_mode");
      return sm && sm->is_boolean() && sm->get<bool>();
    }

    std::string steamvr_log_tail(const std::string &file, size_t cap) {
      const auto root = cached_environment().steam_root;
      if (root.empty() || file.find_first_of("\\/:") != std::string::npos) {
        return {};
      }
      std::string out;
      if (read_user_file(fs::path {utf_utils::from_utf8(root)} / L"logs" / utf_utils::from_utf8(file), cap, true, out) != rd_e::ok) {
        out.clear();
      }
      return out;
    }

    // ── 衝突 ─────────────────────────────────────────────────────────────
    conflict_t detect_conflicts(bool driver_connected, uint32_t other_hmd) {
      return detect_conflicts(driver_connected, other_hmd, snapshot_procs());
    }

    conflict_t detect_conflicts(bool driver_connected, uint32_t other_hmd, const proc_snapshot_t &procs) {
      conflict_t c;
      const auto env = cached_environment();
      c.openxr_other = env.openxr_other;
      c.steamvr_running = procs.vrserver_pid != 0;
      c.our_driver = c.steamvr_running && driver_connected && other_hmd != VRIPC_OTHER_HMD_PRESENT;
      const auto app = query_steam_running_app();
      if (app.raw_id != 0) {
        c.running_app_id = app.raw_id;
        if (app.running) {
          const auto ids = vr_manifest_app_ids(false);
          c.vr_app_running = ids.contains(std::to_string(app.raw_id));
        }
      }
      if (driver_connected && other_hmd == VRIPC_OTHER_HMD_PRESENT) {
        c.kind = "other-hmd";
      } else if (c.steamvr_running && !driver_connected) {
        // 我們的 driver 沒在這個 vrserver 載入 → 一定要重啟；「HMD 啟用」的 vrserver.txt 行樣式未定案（U25），保守視為 vrlink
        c.kind = "vrlink";
      } else if (c.vr_app_running) {
        c.kind = "vr-app";
      } else if (procs.vd_streamer) {
        c.kind = "vd-streamer";
      }
      c.any = !c.kind.empty();
      {
        std::lock_guard lk(g_mtx);
        g_conf = c;
      }
      return c;
    }

    conflict_t cached_conflicts() {
      std::lock_guard lk(g_mtx);
      return g_conf;
    }

    std::map<std::string, std::string> vr_manifest_app_ids(bool refresh) {
      {
        std::lock_guard lk(g_mtx);
        if (g_vr_ids_loaded && !refresh) {
          return g_vr_ids;
        }
      }
      std::map<std::string, std::string> ids;
      auto root = cached_environment().steam_root;
      if (root.empty()) {
        root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));
      }
      std::string text;
      if (!root.empty() && read_user_file(fs::path {utf_utils::from_utf8(root)} / L"config" / L"steamapps.vrmanifest", k_cap_4m, false, text) == rd_e::ok) {
        const auto j = nlohmann::json::parse(text, nullptr, false);
        static const std::regex key_re {R"(^steam\.app\.(\d{1,10})$)"};
        static const std::regex url_re {R"(^steam://launch/(\d{1,10})/(VR|openxr)$)"};
        if (!j.is_discarded() && j.is_object() && j.contains("applications") && j["applications"].is_array()) {
          for (const auto &a : j["applications"]) {
            if (!a.is_object() || !a.contains("app_key") || !a["app_key"].is_string() || !a.contains("url") || !a["url"].is_string()) {
              continue;
            }
            std::smatch km, um;
            const auto key = a["app_key"].get<std::string>();
            const auto url = a["url"].get<std::string>();
            if (std::regex_match(key, km, key_re) && std::regex_match(url, um, url_re) && km[1].str() == um[1].str()) {
              ids[km[1].str()] = um[2].str();
            }
          }
        }
      }
      std::lock_guard lk(g_mtx);
      g_vr_ids = ids;
      g_vr_ids_loaded = true;
      return ids;
    }

    bool openxr_controller_bindings(const std::string &appid) {
      if (appid.empty() || appid.size() > 10 || !std::all_of(appid.begin(), appid.end(), [](char c) {
            return c >= '0' && c <= '9';
          })) {
        return false;
      }
      auto root = cached_environment().steam_root;
      if (root.empty()) {
        root = utf_utils::to_utf8(reg_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath"));
      }
      if (root.empty()) {
        return false;
      }
      const std::string prefix = "steam.app." + appid + "_";
      // §REVIEW-1215 R018：config\openxr 可能在 console user 可寫的 Steam 目錄下，改成以使用者身分＋reparse／最終路徑檢查列舉
      for (const auto &entry : user_directory_entries(fs::path {utf_utils::from_utf8(root)} / L"config" / L"openxr")) {
        const auto name = utf_utils::to_utf8(entry.filename().wstring());
        if (name.rfind(prefix, 0) != 0 || name.size() < prefix.size() + 13 || name.compare(name.size() - 13, 13, "_binding.json") != 0) {
          continue;
        }
        // 檔名中段＝<手把類型>_<序號>
        const auto type = name.substr(prefix.size(), name.size() - prefix.size() - 13);
        if (type.find("gamepad") != std::string::npos || type.find("hand_interaction") != std::string::npos) {
          continue;
        }
        if (type.find("touch") != std::string::npos || type.find("knuckles") != std::string::npos || type.find("controller") != std::string::npos ||
            type.find("cosmos") != std::string::npos) {
          return true;
        }
      }
      return false;
    }

    // ── 對外薄包裝（vr_win_user.h；給異色瞳守護 vr_win_guard_ops.cpp 用）────────
    namespace win_user {
      std::optional<fs::path> local_appdata() {
        return user_local_appdata();
      }

      std::wstring console_user_sid() {
        auto u = console_user();
        return u ? u->sid : std::wstring();
      }

      bool console_identity(std::wstring *sid, uint32_t *session_id) {
        auto u = console_user();
        if (!u) {
          return false;
        }
        DWORD sess = 0;
        DWORD n = 0;
        if (!GetTokenInformation(u->token.h, TokenSessionId, &sess, sizeof(sess), &n)) {
          return false;
        }
        if (sid) {
          *sid = u->sid;
        }
        if (session_id) {
          *session_id = static_cast<uint32_t>(sess);
        }
        return true;
      }

      bool run_as_console_user(const std::function<void()> &fn) {
        return as_user(fn, false);
      }

      bool local_drive_path(const std::wstring &p) {
        return is_local_drive_path(p);
      }

      static read_e read_console_user_file_mode(const fs::path &p, size_t cap, bool tail_mode, std::string &out);

      read_e read_console_user_file(const fs::path &p, size_t cap, std::string &out) {
        return read_console_user_file_mode(p, cap, false, out);
      }

      read_e read_console_user_file_tail(const fs::path &p, size_t cap, std::string &out) {
        return read_console_user_file_mode(p, cap, true, out);
      }

      bool read_console_user_file_stream(const fs::path &p, size_t cap, size_t chunk, const std::function<bool(std::string_view)> &feed, const std::atomic<bool> *cancel) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          return false;
        }
        rd_e r = rd_e::io;
        if (!as_user([&]() {
              r = read_file_stream_checked(p, cap, chunk, feed, cancel);
            },
                     true)) {
          return false;
        }
        return r == rd_e::ok;
      }

      read_e read_console_user_file_from(const fs::path &p, uint64_t offset, size_t cap, std::string &out, uint64_t *file_size, bool *restarted) {
        rd_e r = rd_e::io;
        uint64_t size = 0;
        bool again = false;
        if (!as_user([&]() {
              r = read_file_range_checked(p, offset, cap, out, size, again);
            },
                     true)) {
          r = rd_e::io;
        }
        if (file_size) {
          *file_size = size;
        }
        if (restarted) {
          *restarted = again;
        }
        switch (r) {
          case rd_e::ok:
            return read_e::ok;
          case rd_e::missing:
            return read_e::missing;
          case rd_e::reparse:
          case rd_e::path:
            return read_e::unsafe;
          default:
            return read_e::io;
        }
      }

      static read_e read_console_user_file_mode(const fs::path &p, size_t cap, bool tail_mode, std::string &out) {
        switch (read_user_file(p, cap, tail_mode, out)) {
          case rd_e::ok:
            return read_e::ok;
          case rd_e::missing:
            return read_e::missing;
          case rd_e::reparse:
          case rd_e::path:
            return read_e::unsafe;
          case rd_e::too_big:
            return read_e::too_big;
          default:
            return read_e::io;
        }
      }

      fs::path server_install_dir() {
        return install_dir();
      }

      std::optional<std::string> make_protected_dir(const fs::path &p) {
        return ensure_protected_dir(p);
      }
    }  // namespace win_user
  }  // namespace platform
}  // namespace vr
