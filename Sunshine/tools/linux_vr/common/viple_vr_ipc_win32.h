// §VR-IPC-PORT（2026-12-08，異色瞳 Windows 化 W1）控制通道的 Windows 傳輸。
// 線上格式在 viple_vr_ipc_proto.h（跟 Linux 同一份、版面相同）；這份是 named pipe＋DuplicateHandle＋CreateFileMapping。
// 對應 Linux 的 viple_vr_ipc_posix.h，函式形狀相同（send_msg／recv_msg／handshake／close_handle），型別換成 Windows 的。
// 跟 posix 一樣是 header-only：只有呼叫到的 inline 函式才會進目的檔，連結需求也只跟著用到的函式走：
//   advapi32（token、SDDL、GetSecurityInfo；幾乎都會用到）、wtsapi32（只有 session_user_sid()）。
// 需要 Windows Vista 以上的 API（GetNamedPipeClientProcessId／GetNamedPipeServerProcessId、CancelIoEx）。
//
// ── 名稱 ──
//   控制  \\.\pipe\viplestream-vr-<sessionId>       sessionId＝遊戲所在的 Windows 登入工作階段（ProcessIdToSessionId），
//   擷取  \\.\pipe\viplestream-vr-<sessionId>-cap   對應 Linux 的 <uid>。Session.capture_name 放的是不含 \\.\pipe\ 的名稱。
//   server 不在 VR 場次時不建 pipe：連線失敗（ERROR_FILE_NOT_FOUND）＝runtime 退回，跟 Linux 一樣。
//
// ── 存取控制 ──
//   pipe 用 message mode（一則 WriteFile＝一則訊息，對應 SOCK_SEQPACKET）、PIPE_REJECT_REMOTE_CLIENTS（擋 SMB 遠端）、
//   第一個 instance 帶 FILE_FLAG_FIRST_PIPE_INSTANCE（別人先佔了這個名稱時 server 建立失敗，不會默默共用）。
//   DACL（pipe_sddl()）：SYSTEM 全權、server 自己的帳號全權、互動使用者只有讀寫資料／屬性（0x120183，不含
//   FILE_CREATE_PIPE_INSTANCE，使用者的程式不能替這個名稱多開 instance 來攔別人的連線）。
//   client 因此不可以用 GENERIC_READ|GENERIC_WRITE 開（GENERIC_WRITE 含 FILE_APPEND_DATA＝FILE_CREATE_PIPE_INSTANCE，會被拒），
//   connect_pipe() 用的是明確的 kClientPipeAccess；並帶 SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION，server 不能冒用 client 身分。
//
// ── 對方身分（對應 SO_PEERCRED）──
//   server 端：GetNamedPipeClientProcessId → OpenProcess → 行程 token 的使用者 SID，必須等於預期的互動使用者 SID
//              （或 server 自己的 SID：開發時 server 跟遊戲同一個帳號）。不符就 DisconnectNamedPipe。
//   client 端：一般使用者打不開 SYSTEM 服務的行程與 token，所以不看 server 行程，改看 pipe 物件的 owner SID：
//              必須是 SYSTEM、Administrators 或自己（其他一般帳號建不出 owner 是這三者的物件）。pid 用 GetNamedPipeServerProcessId。
//
// ── handle 傳遞（對應 SCM_RIGHTS）──
//   Windows 沒有「隨訊息送 handle」，handle 值只在擁有它的行程有效，要用 DuplicateHandle 放進對方的 handle table，
//   做這件事的一方必須對「另一個行程」持有 PROCESS_DUP_HANDLE。server 以 SYSTEM 跑、遊戲以登入使用者跑時：
//     SYSTEM 開使用者的行程拿得到 PROCESS_DUP_HANDLE；使用者開 SYSTEM 服務拿不到。
//   所以規則是「只有 server 端做 DuplicateHandle，client 端永遠不需要 server 的行程 handle」：
//     server → client（Session 帶共享區）：server 推（HandleMode::Pushed）。server 把自己的 handle 複製進 client 行程，
//       訊息裡帶的是「在 client 行程裡已經有效」的值；client 收到直接用，用完 CloseHandle。
//       權限在複製時就限定：tracking 只給 FILE_MAP_READ（對應 Linux 的 F_SEAL_FUTURE_WRITE），client 自己再 DuplicateHandle
//       也升不了權限（共享區的 DACL 不給互動使用者任何權限，見 region_sddl()）。
//     client → server（之後擷取的記憶體／semaphore handle）：client 只填自己行程裡的 handle 值（HandleMode::Pull），
//       server 收到時用它對 client 持有的 PROCESS_DUP_HANDLE 把它們複製過來。client 要讓這些 handle 一直開著，
//       直到 server 在上層協定確認收到（訊息送出時 server 不一定已經複製完）。
//   接收端只接受符合自己角色的模式（client 只收 Pushed、server 只收 Pull）：否則一般使用者的程式可以宣稱「已推進 server」，
//   拿任意數字冒充 server 自己的 handle。
//   因為 Windows 沒有可以夾帶的 cmsg，每則 pipe 訊息前面加一個傳輸層的 HandleFrame（112 bytes），後面才是
//   proto 的訊息本體；proto 的訊息版面、kVersion 都不受影響。
//
// ── 共享區（對應 memfd）──
//   region_create()：沒有名稱的 CreateFileMapping（大小固定，沒有 Linux 被縮檔而 SIGBUS 的問題，不需要 seal）。
//   region_map(h, bytes, writable)：唯讀的一方只拿 FILE_MAP_READ，MapViewOfFile 要寫入權限會失敗。
#pragma once

#include "viple_vr_ipc_proto.h"

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#if defined(_MSC_VER)
  #pragma comment(lib, "advapi32.lib")
  #pragma comment(lib, "wtsapi32.lib")
#endif

namespace viple_vr_ipc {

  static_assert(sizeof(PlatformHandle) == sizeof(HANDLE), "Windows 的 PlatformHandle 就是 HANDLE");

  // ── 錯誤字串（對應 posix 的 strerror(errno)）─────────────────────────

  inline std::string win32_error_str(DWORD e) {
    char *msg = nullptr;
    const DWORD n = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e,
                                   MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), (LPSTR) &msg, 0, nullptr);
    std::string s = "error " + std::to_string((unsigned long) e);
    if (n && msg) {
      std::string t(msg, n);
      while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ' || t.back() == '.')) t.pop_back();
      s += " (" + t + ")";
    }
    if (msg) LocalFree(msg);
    return s;
  }

  inline std::string last_error_str() {
    return win32_error_str(GetLastError());
  }

  // ── 名稱 ────────────────────────────────────────────────────────────

  /// 對應 posix 的 control_name(uid)：Windows 用登入工作階段編號
  inline std::string control_name(uint32_t session_id) {
    return std::string(kNamePrefix) + std::to_string((unsigned long) session_id);
  }

  inline std::string capture_name(uint32_t session_id) {
    return control_name(session_id) + kCaptureSuffix;
  }

  /// "viplestream-vr-…" → L"\\.\pipe\viplestream-vr-…"（名稱只會是 ASCII）
  inline std::wstring pipe_path(const std::string &name) {
    std::wstring w = L"\\\\.\\pipe\\";
    for (char c : name) w += (wchar_t) (unsigned char) c;
    return w;
  }

  /// 這個行程所在的登入工作階段；拿不到回 0xFFFFFFFF
  inline uint32_t current_session_id() {
    DWORD s = 0;
    return ProcessIdToSessionId(GetCurrentProcessId(), &s) ? (uint32_t) s : 0xFFFFFFFFu;
  }

  // ── SID ─────────────────────────────────────────────────────────────

  inline constexpr const wchar_t *kSidSystem = L"S-1-5-18";
  inline constexpr const wchar_t *kSidAdministrators = L"S-1-5-32-544";

  inline bool sid_to_string(PSID sid, std::wstring *out) {
    LPWSTR s = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &s)) return false;
    if (out) *out = s;
    LocalFree(s);
    return true;
  }

  /// token 的使用者 SID（字串形式）
  inline bool token_user_sid(HANDLE token, std::wstring *out) {
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    if (len == 0) return false;
    std::vector<unsigned char> buf(len);
    if (!GetTokenInformation(token, TokenUser, buf.data(), len, &len)) return false;
    return sid_to_string(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid, out);
  }

  /// 行程的使用者 SID；process 要有 PROCESS_QUERY_LIMITED_INFORMATION
  inline bool process_user_sid(HANDLE process, std::wstring *out) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return false;
    const bool ok = token_user_sid(tok, out);
    CloseHandle(tok);
    return ok;
  }

  inline bool current_user_sid(std::wstring *out) {
    return process_user_sid(GetCurrentProcess(), out);
  }

  /// 行程所在的登入工作階段（token 的 TokenSessionId）；process 要有 PROCESS_QUERY_LIMITED_INFORMATION
  inline bool process_session_id(HANDLE process, uint32_t *out) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return false;
    DWORD sid = 0, n = 0;
    const bool ok = GetTokenInformation(tok, TokenSessionId, &sid, sizeof(sid), &n) != FALSE;
    CloseHandle(tok);
    if (ok) *out = (uint32_t) sid;
    return ok;
  }

  /// listen_pipe 的 expect_session 傳這個＝不核對工作階段。只給開發與測試工具用（例：從 SSH 跑的診斷程式）；
  /// 正式的 server 一律傳遊戲所在的工作階段。
  inline constexpr uint32_t kAnySession = 0xFFFFFFFFu;

  /// 某個登入工作階段的使用者 SID。WTSQueryUserToken 需要 SE_TCB_NAME：只有以 SYSTEM 跑的 server 能用（連結 wtsapi32）。
  inline bool session_user_sid(uint32_t session_id, std::wstring *out) {
    HANDLE tok = nullptr;
    if (!WTSQueryUserToken(session_id, &tok)) return false;
    const bool ok = token_user_sid(tok, out);
    CloseHandle(tok);
    return ok;
  }

  // ── 安全描述元 ─────────────────────────────────────────────────────

  /// 互動使用者對 pipe 的權限：FILE_READ_DATA|FILE_WRITE_DATA|FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES|READ_CONTROL|SYNCHRONIZE。
  /// 刻意不含 FILE_CREATE_PIPE_INSTANCE（＝FILE_APPEND_DATA）
  inline constexpr DWORD kClientPipeAccess = 0x120183u;
  static_assert(kClientPipeAccess == (FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE),
                "kClientPipeAccess 的組成");

  /// pipe 的 DACL：SYSTEM 全權、server 自己全權、互動使用者 kClientPipeAccess。D:P＝不繼承。
  inline std::wstring pipe_sddl(const std::wstring &server_sid, const std::wstring &user_sid) {
    std::wstring s = L"D:P(A;;GA;;;SY)";
    if (!server_sid.empty() && server_sid != kSidSystem) s += L"(A;;GA;;;" + server_sid + L")";
    if (!user_sid.empty() && user_sid != server_sid && user_sid != kSidSystem) s += L"(A;;0x120183;;;" + user_sid + L")";
    return s;
  }

  /// 共享區的 DACL：只給 SYSTEM 與建立者（server）。互動使用者沒有任何 ACE：它手上的 handle 只能是 server 複製給它、
  /// 權限已限定的那一個，自己再 DuplicateHandle 要更多權限會被這個 DACL 拒絕。OW 只留 READ_CONTROL（owner 預設的
  /// WRITE_DAC 被拿掉，不能改 DACL 給自己加權限）。server 跟遊戲同一個帳號（開發）時隔離本來就不存在。
  inline std::wstring region_sddl(const std::wstring &creator_sid) {
    std::wstring s = L"D:P(A;;GA;;;SY)";
    if (!creator_sid.empty() && creator_sid != kSidSystem) s += L"(A;;GA;;;" + creator_sid + L")";
    s += L"(A;;RC;;;OW)";
    return s;
  }

  /// SDDL → SECURITY_ATTRIBUTES 用的描述元（呼叫端 LocalFree）
  inline PSECURITY_DESCRIPTOR sd_from_sddl(const std::wstring &sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return nullptr;
    return sd;
  }

  // ── 連線 ────────────────────────────────────────────────────────────

  /// 一條控制／擷取連線（對應 posix 的 int fd）。純資料、可複製，但只能 close_conn() 一次。
  struct Conn {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    bool is_server = false;  ///< server 端：推 handle、收 Pull；client 端：收 Pushed、送 Pull
    DWORD peer_pid = 0;
    HANDLE peer_process = nullptr;  ///< 只有 server 端：PROCESS_DUP_HANDLE|PROCESS_QUERY_LIMITED_INFORMATION
    std::wstring peer_sid;  ///< server 端：client 行程 token 的使用者 SID；client 端：pipe 物件的 owner SID
    uint32_t peer_session = 0;  ///< 只有 server 端：client 行程所在的工作階段
  };

  inline bool conn_valid(const Conn &c) {
    return c.pipe != INVALID_HANDLE_VALUE && c.pipe != nullptr;
  }

  inline void close_conn(Conn &c) {
    if (conn_valid(c)) {
      if (c.is_server) DisconnectNamedPipe(c.pipe);
      CloseHandle(c.pipe);
    }
    if (c.peer_process) CloseHandle(c.peer_process);
    c = Conn {};
  }

  /// 對應 posix 的 peer_uid()
  struct PeerIdentity {
    uint32_t pid = 0;
    std::wstring sid;
    uint32_t session = 0;
  };

  inline PeerIdentity peer_identity(const Conn &c) {
    PeerIdentity p;
    p.pid = c.peer_pid;
    p.sid = c.peer_sid;
    p.session = c.peer_session;
    return p;
  }

  /// 關一個收到的 PlatformHandle；無效值不動
  inline void close_handle(PlatformHandle h) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }

  namespace win32_detail {

    inline constexpr DWORD kPipeBufferBytes = 64 * 1024;

    inline HANDLE create_instance(const std::wstring &path, const std::wstring &sddl, bool first) {
      PSECURITY_DESCRIPTOR sd = sd_from_sddl(sddl);
      if (!sd) return INVALID_HANDLE_VALUE;
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
      const HANDLE h = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, PIPE_UNLIMITED_INSTANCES,
                                        kPipeBufferBytes, kPipeBufferBytes, 0, &sa);
      const DWORD e = GetLastError();
      LocalFree(sd);
      SetLastError(e);
      return h;
    }

    /// 等一個 overlapped 動作完成。timeout_ms < 0＝無限。逾時會取消並回 false、GetLastError()＝ERROR_TIMEOUT
    /// （取消前剛好完成的話照樣算成功，不丟資料）。
    inline bool wait_io(HANDLE h, OVERLAPPED &ov, DWORD *bytes, int timeout_ms) {
      const DWORD w = WaitForSingleObject(ov.hEvent, timeout_ms < 0 ? INFINITE : (DWORD) timeout_ms);
      if (w == WAIT_TIMEOUT) {
        CancelIoEx(h, &ov);
        if (GetOverlappedResult(h, &ov, bytes, TRUE)) return true;
        const DWORD e = GetLastError();
        SetLastError(e == ERROR_OPERATION_ABORTED ? ERROR_TIMEOUT : e);
        return false;
      }
      return GetOverlappedResult(h, &ov, bytes, TRUE) != FALSE;
    }

    /// 同步風格的 overlapped ReadFile／WriteFile（每次自己的 event：同一條連線可以一條執行緒收、另一條送，跟 socket 一樣）
    inline bool io(HANDLE h, bool write, void *buf, DWORD len, DWORD *done, int timeout_ms) {
      OVERLAPPED ov {};
      ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!ov.hEvent) return false;
      *done = 0;
      const BOOL ok = write ? WriteFile(h, buf, len, nullptr, &ov) : ReadFile(h, buf, len, nullptr, &ov);
      bool r;
      if (ok) r = GetOverlappedResult(h, &ov, done, TRUE) != FALSE;
      else if (GetLastError() == ERROR_IO_PENDING) r = wait_io(h, ov, done, timeout_ms);
      else r = false;
      const DWORD e = GetLastError();
      CloseHandle(ov.hEvent);
      SetLastError(r ? ERROR_SUCCESS : e);
      return r;
    }

  }  // namespace win32_detail

  // ── server 端：listen／accept ───────────────────────────────────────

  /// 聽一個 pipe 名稱。建立後不可搬移（accept 等待中的 OVERLAPPED 在裡面）。
  struct Listener {
    std::wstring path;
    std::wstring sddl;
    std::wstring server_sid;
    std::wstring expect_user_sid;  ///< 接受的 client 使用者（另外也接受 server 自己的 SID）
    uint32_t expect_session = kAnySession;  ///< 接受的 client 工作階段（kAnySession＝不核對，只給開發工具）
    HANDLE pending = INVALID_HANDLE_VALUE;  ///< 下一個等連線的 instance
    OVERLAPPED ov {};
    bool connecting = false;
    Listener() = default;
    Listener(const Listener &) = delete;
    Listener &operator=(const Listener &) = delete;
  };

  /// 建 pipe（第一個 instance 帶 FILE_FLAG_FIRST_PIPE_INSTANCE：名稱已被佔用時失敗）。
  /// expect_user_sid：遊戲所在工作階段的使用者（SYSTEM 的 server 用 session_user_sid() 取得；開發時可傳自己的 SID）。
  /// expect_session：遊戲所在的工作階段（§VR-IPC-SESSION，2026-12-08）。同一個帳號在別的工作階段的行程（例：從 SSH 登入、
  /// session 0 的提權行程）一樣過得了帳號核對，但它不是這一場的遊戲，不該拿到共享區——帳號與工作階段都要對。
  /// 開發與測試工具才傳 kAnySession。
  inline bool listen_pipe(const std::string &name, const std::wstring &expect_user_sid, uint32_t expect_session, Listener &l,
                          std::string *err = nullptr) {
    if (!current_user_sid(&l.server_sid)) {
      if (err) *err = "own sid: " + last_error_str();
      return false;
    }
    l.path = pipe_path(name);
    l.expect_user_sid = expect_user_sid;
    l.expect_session = expect_session;
    l.sddl = pipe_sddl(l.server_sid, expect_user_sid);
    l.ov = OVERLAPPED {};
    l.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!l.ov.hEvent) {
      if (err) *err = "event: " + last_error_str();
      return false;
    }
    l.pending = win32_detail::create_instance(l.path, l.sddl, true);
    if (l.pending == INVALID_HANDLE_VALUE) {
      if (err) *err = "CreateNamedPipe: " + last_error_str();
      CloseHandle(l.ov.hEvent);
      l.ov.hEvent = nullptr;
      return false;
    }
    return true;
  }

  inline void close_listener(Listener &l) {
    if (l.pending != INVALID_HANDLE_VALUE) {
      if (l.connecting) {
        CancelIoEx(l.pending, &l.ov);
        DWORD n;
        GetOverlappedResult(l.pending, &l.ov, &n, TRUE);
      }
      CloseHandle(l.pending);
    }
    if (l.ov.hEvent) CloseHandle(l.ov.hEvent);
    l.pending = INVALID_HANDLE_VALUE;
    l.ov = OVERLAPPED {};
    l.connecting = false;
  }

  /// 等一個 client（timeout_ms < 0＝無限）。成功時 out 是 server 端連線，已核對對方的使用者 SID，並持有對方行程的
  /// PROCESS_DUP_HANDLE。逾時回 false、GetLastError()＝ERROR_TIMEOUT，listener 保持等待狀態，可以再呼叫。
  /// 對方 SID 不符時斷掉那條連線、回 false（*err 說明），listener 照常可以再 accept。
  inline bool accept_pipe(Listener &l, Conn &out, int timeout_ms, std::string *err = nullptr) {
    out = Conn {};
    if (l.pending == INVALID_HANDLE_VALUE) {
      l.pending = win32_detail::create_instance(l.path, l.sddl, false);
      if (l.pending == INVALID_HANDLE_VALUE) {
        if (err) *err = "CreateNamedPipe: " + last_error_str();
        return false;
      }
    }
    if (!l.connecting) {
      ResetEvent(l.ov.hEvent);
      const HANDLE ev = l.ov.hEvent;
      l.ov = OVERLAPPED {};
      l.ov.hEvent = ev;
      if (!ConnectNamedPipe(l.pending, &l.ov)) {
        const DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) l.connecting = true;
        else if (e != ERROR_PIPE_CONNECTED) {
          if (err) *err = "ConnectNamedPipe: " + win32_error_str(e);
          // 這個 instance 壞了（例：client 連上又馬上斷，ERROR_NO_DATA）：丟掉、下次重建
          CloseHandle(l.pending);
          l.pending = INVALID_HANDLE_VALUE;
          SetLastError(e);
          return false;
        }
      }
    }
    if (l.connecting) {
      DWORD n = 0;
      if (!win32_detail::wait_io(l.pending, l.ov, &n, timeout_ms)) {
        const DWORD e = GetLastError();
        if (e == ERROR_TIMEOUT) {
          // wait_io 逾時已取消 ConnectNamedPipe：下次呼叫重新開始等
          l.connecting = false;
          if (err) *err = "timeout";
          SetLastError(e);
          return false;
        }
        l.connecting = false;
        CloseHandle(l.pending);
        l.pending = INVALID_HANDLE_VALUE;
        if (err) *err = "ConnectNamedPipe: " + win32_error_str(e);
        SetLastError(e);
        return false;
      }
      l.connecting = false;
    }
    // 連上了：這個 instance 交給呼叫端，馬上準備下一個（失敗的話下次 accept 再建）
    Conn c;
    c.pipe = l.pending;
    c.is_server = true;
    l.pending = win32_detail::create_instance(l.path, l.sddl, false);

    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(c.pipe, &pid) || pid == 0) {
      if (err) *err = "GetNamedPipeClientProcessId: " + last_error_str();
      close_conn(c);
      return false;
    }
    c.peer_pid = pid;
    // PROCESS_DUP_HANDLE：server 推 handle 給它、從它拉 handle 都靠這個（SYSTEM 對使用者行程一定拿得到）
    c.peer_process = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!c.peer_process) {
      if (err) *err = "OpenProcess(" + std::to_string((unsigned long) pid) + "): " + last_error_str();
      close_conn(c);
      return false;
    }
    if (!process_user_sid(c.peer_process, &c.peer_sid)) {
      if (err) *err = "peer token: " + last_error_str();
      close_conn(c);
      return false;
    }
    // pid 可能在 GetNamedPipeClientProcessId 與 OpenProcess 之間被重用：確認 pipe 還連著（client 還活著就不會被重用）
    DWORD avail = 0;
    if (!PeekNamedPipe(c.pipe, nullptr, 0, nullptr, &avail, nullptr)) {
      if (err) *err = "peer went away during accept";
      close_conn(c);
      return false;
    }
    if (c.peer_sid != l.expect_user_sid && c.peer_sid != l.server_sid) {
      if (err) {
        *err = "peer sid is not the session user (pid " + std::to_string((unsigned long) pid) + ")";
      }
      close_conn(c);
      return false;
    }
    if (!process_session_id(c.peer_process, &c.peer_session)) {
      if (err) *err = "peer session: " + last_error_str();
      close_conn(c);
      return false;
    }
    if (l.expect_session != kAnySession && c.peer_session != l.expect_session) {
      if (err) {
        *err = "peer is in session " + std::to_string((unsigned long) c.peer_session) + ", not the game's session " +
               std::to_string((unsigned long) l.expect_session) + " (pid " + std::to_string((unsigned long) pid) + ")";
      }
      close_conn(c);
      return false;
    }
    out = c;
    return true;
  }

  // ── client 端：connect ──────────────────────────────────────────────

  /// 連 pipe（對應 posix 的 connect_abstract）。核對 pipe 物件的 owner＝SYSTEM／Administrators／自己。
  /// server 不在場次時回 false、GetLastError()＝ERROR_FILE_NOT_FOUND。
  inline bool connect_pipe(const std::string &name, Conn &out, int timeout_ms = 2000, std::string *err = nullptr) {
    out = Conn {};
    const std::wstring path = pipe_path(name);
    // §REVIEW-1215 R030：跟 wait_io／accept_pipe 慣例一致，timeout_ms < 0 代表無限等待
    const bool infinite = timeout_ms < 0;
    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG) (infinite ? 0 : timeout_ms);
    HANDLE h = INVALID_HANDLE_VALUE;
    for (;;) {
      h = CreateFileW(path.c_str(), kClientPipeAccess, 0, nullptr, OPEN_EXISTING,
                      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
      if (h != INVALID_HANDLE_VALUE) break;
      const DWORD e = GetLastError();
      const ULONGLONG now = GetTickCount64();
      if (e == ERROR_PIPE_BUSY && (infinite || now < deadline)) {
        WaitNamedPipeW(path.c_str(), infinite ? NMPWAIT_WAIT_FOREVER : (DWORD) (deadline - now));
        continue;
      }
      if (err) *err = "CreateFile: " + win32_error_str(e);
      SetLastError(e);
      return false;
    }
    Conn c;
    c.pipe = h;
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(h, &mode, nullptr, nullptr)) {
      if (err) *err = "SetNamedPipeHandleState: " + last_error_str();
      close_conn(c);
      return false;
    }
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD gr = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd);
    if (gr != ERROR_SUCCESS || !sid_to_string(owner, &c.peer_sid)) {
      if (sd) LocalFree(sd);
      if (err) *err = "pipe owner: " + win32_error_str(gr != ERROR_SUCCESS ? gr : GetLastError());
      close_conn(c);
      return false;
    }
    LocalFree(sd);
    std::wstring self;
    current_user_sid(&self);
    if (c.peer_sid != kSidSystem && c.peer_sid != kSidAdministrators && c.peer_sid != self) {
      if (err) *err = "pipe owner is not SYSTEM, Administrators or ourselves";
      close_conn(c);
      return false;
    }
    ULONG pid = 0;
    if (GetNamedPipeServerProcessId(h, &pid)) c.peer_pid = pid;
    out = c;
    return true;
  }

  // ── 訊息＋handle ───────────────────────────────────────────────────

  enum class HandleMode : uint16_t {
    None = 0,
    Pushed = 1,  ///< server 已經複製進 client 行程；value 在接收端有效
    Pull = 2,  ///< value 是 client 行程裡的值；server 收到時自己 DuplicateHandle 過來
  };

  inline constexpr uint32_t kHandleFrameMagic = 0x48504956u;  // 'VIPH'

  /// 傳輸層前綴（只在 Windows 的 pipe 上，不屬於 proto）：每則 pipe 訊息＝HandleFrame＋proto 訊息本體
  struct HandleFrame {
    uint32_t magic;  ///< kHandleFrameMagic
    uint16_t count;  ///< 帶了幾個 handle（≤ kMaxHandles）
    uint16_t mode;  ///< HandleMode
    uint32_t payload_bytes;  ///< 後面 proto 訊息的 bytes
    uint32_t reserved;
    uint64_t value[kMaxHandles];  ///< handle 值（見 mode）
    uint32_t access[kMaxHandles];  ///< 複製時要的權限；0＝跟來源相同（DUPLICATE_SAME_ACCESS）
  };

  static_assert(sizeof(HandleFrame) == 112, "HandleFrame 是 112 bytes");

  /// 共享區常用的權限（send_msg 的 access）
  inline constexpr uint32_t kAccessRegionRead = FILE_MAP_READ;
  inline constexpr uint32_t kAccessRegionReadWrite = FILE_MAP_READ | FILE_MAP_WRITE;

  /// 一則訊息＋最多 kMaxHandles 個 handle（對應 posix 的 send_msg）。access 可為 nullptr（全部跟來源同權限）。
  /// server 端：handle 先複製進 client 行程（失敗的話已複製的會收回），呼叫端自己的 handle 不受影響、照樣要自己關。
  /// client 端：只送值（Pull），handle 要開著直到 server 在上層協定確認收到。
  inline bool send_msg(Conn &c, const void *bytes, size_t size, const PlatformHandle *handles, int nhandles, const uint32_t *access = nullptr) {
    if (!conn_valid(c) || nhandles < 0 || nhandles > kMaxHandles || (nhandles > 0 && !handles) || size > win32_detail::kPipeBufferBytes) {
      SetLastError(ERROR_INVALID_PARAMETER);
      return false;
    }
    HandleFrame f {};
    f.magic = kHandleFrameMagic;
    f.count = (uint16_t) nhandles;
    f.payload_bytes = (uint32_t) size;
    f.mode = (uint16_t) (nhandles == 0 ? HandleMode::None : (c.is_server ? HandleMode::Pushed : HandleMode::Pull));
    int pushed = 0;
    auto rollback = [&] {
      const DWORD e = GetLastError();
      for (int i = 0; i < pushed; i++) {
        DuplicateHandle(c.peer_process, (HANDLE) (uintptr_t) f.value[i], nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      }
      pushed = 0;
      SetLastError(e);
    };
    for (int i = 0; i < nhandles; i++) {
      const uint32_t acc = access ? access[i] : 0;
      f.access[i] = acc;
      if (c.is_server) {
        HANDLE remote = nullptr;
        if (!c.peer_process ||
            !DuplicateHandle(GetCurrentProcess(), handles[i], c.peer_process, &remote, acc, FALSE, acc ? 0 : DUPLICATE_SAME_ACCESS)) {
          rollback();
          return false;
        }
        f.value[i] = (uint64_t) (uintptr_t) remote;
        pushed++;
      } else {
        f.value[i] = (uint64_t) (uintptr_t) handles[i];
      }
    }
    std::vector<unsigned char> msg(sizeof(f) + size);
    std::memcpy(msg.data(), &f, sizeof(f));
    if (size) std::memcpy(msg.data() + sizeof(f), bytes, size);
    DWORD done = 0;
    if (!win32_detail::io(c.pipe, true, msg.data(), (DWORD) msg.size(), &done, -1) || done != msg.size()) {
      rollback();
      return false;
    }
    return true;
  }

  /// 等最多 timeout_ms 收一則訊息（對應 posix 的 recv_msg）。回傳 proto 訊息的 bytes（0＝對方關閉、-1＝錯誤或逾時，
  /// GetLastError()＝ERROR_TIMEOUT／ERROR_MORE_DATA（訊息比 cap 大，整則丟掉）／ERROR_INVALID_DATA（傳輸層前綴不對））。
  /// 收到的 handle 放進 handles（最多 maxhandles 個；多出來的關掉），*nhandles＝實際個數；呼叫端擁有、用 close_handle() 關。
  inline std::ptrdiff_t recv_msg(Conn &c, void *buf, size_t cap, PlatformHandle *handles, int maxhandles, int *nhandles, int timeout_ms) {
    if (nhandles) *nhandles = 0;
    if (!conn_valid(c)) {
      SetLastError(ERROR_INVALID_HANDLE);
      return -1;
    }
    std::vector<unsigned char> raw(sizeof(HandleFrame) + cap);
    DWORD got = 0;
    bool truncated = false;
    if (!win32_detail::io(c.pipe, false, raw.data(), (DWORD) raw.size(), &got, timeout_ms)) {
      const DWORD e = GetLastError();
      if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA) return 0;
      if (e != ERROR_MORE_DATA) {
        SetLastError(e);
        return -1;
      }
      // message mode：剩下的部分還在 pipe 裡，讀掉丟棄，下一則才對得上
      truncated = true;
      got = (DWORD) raw.size();
      unsigned char sink[4096];
      for (;;) {
        DWORD n = 0;
        if (win32_detail::io(c.pipe, false, sink, sizeof(sink), &n, -1)) break;
        if (GetLastError() != ERROR_MORE_DATA) break;
      }
    }
    HandleFrame f {};
    const bool have_frame = got >= sizeof(HandleFrame);
    if (have_frame) std::memcpy(&f, raw.data(), sizeof(f));
    const bool frame_ok = have_frame && f.magic == kHandleFrameMagic && f.count <= kMaxHandles &&
                          (f.count == 0 ? f.mode == (uint16_t) HandleMode::None
                                        : f.mode == (uint16_t) (c.is_server ? HandleMode::Pull : HandleMode::Pushed));
    // client 端收到 server 推來的 handle，就算這則不收也要關掉（不然留在這個行程裡）；
    // 對方宣稱的模式不符時一個都不碰（那些值不是給我們的，關掉可能關到自己別的 handle）。
    auto drop_pushed = [&] {
      if (frame_ok && !c.is_server && f.mode == (uint16_t) HandleMode::Pushed) {
        for (int i = 0; i < f.count; i++) CloseHandle((HANDLE) (uintptr_t) f.value[i]);
      }
    };
    if (!frame_ok || truncated || f.payload_bytes != got - sizeof(HandleFrame)) {
      drop_pushed();
      SetLastError(truncated ? ERROR_MORE_DATA : ERROR_INVALID_DATA);
      return -1;
    }
    for (int i = 0; i < f.count; i++) {
      const HANDLE v = (HANDLE) (uintptr_t) f.value[i];
      const bool keep = handles && nhandles && *nhandles < maxhandles;
      if (f.mode == (uint16_t) HandleMode::Pushed) {
        if (keep) handles[(*nhandles)++] = v;
        else CloseHandle(v);
        continue;
      }
      // Pull：server 用對 client 的 PROCESS_DUP_HANDLE 複製過來
      if (!keep) continue;
      HANDLE mine = nullptr;
      if (!c.peer_process ||
          !DuplicateHandle(c.peer_process, v, GetCurrentProcess(), &mine, f.access[i], FALSE, f.access[i] ? 0 : DUPLICATE_SAME_ACCESS)) {
        const DWORD e = GetLastError();
        for (int k = 0; k < *nhandles; k++) CloseHandle(handles[k]);
        *nhandles = 0;
        SetLastError(e);
        return -1;
      }
      handles[(*nhandles)++] = mine;
    }
    if (f.payload_bytes) std::memcpy(buf, raw.data() + sizeof(HandleFrame), f.payload_bytes);
    return (std::ptrdiff_t) f.payload_bytes;
  }

  // ── 共享區 ─────────────────────────────────────────────────────────

  /// 建一個 bytes 大小、清為 0 的共享區，*view 放可讀寫的對映（server 自己用）。失敗回 nullptr。
  /// sddl_override 只給測試用（例：模擬 SYSTEM 建立、只給 SYSTEM 權限）。
  inline PlatformHandle region_create(uint32_t bytes, void **view, std::string *err = nullptr, const wchar_t *sddl_override = nullptr) {
    if (view) *view = nullptr;
    std::wstring creator;
    if (!sddl_override && !current_user_sid(&creator)) {
      if (err) *err = "own sid: " + last_error_str();
      return nullptr;
    }
    PSECURITY_DESCRIPTOR sd = sd_from_sddl(sddl_override ? std::wstring(sddl_override) : region_sddl(creator));
    if (!sd) {
      if (err) *err = "sddl: " + last_error_str();
      return nullptr;
    }
    SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
    const HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, bytes, nullptr);
    const DWORD e = GetLastError();
    LocalFree(sd);
    if (!h) {
      if (err) *err = "CreateFileMapping: " + win32_error_str(e);
      return nullptr;
    }
    if (view) {
      *view = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, bytes);
      if (!*view) {
        if (err) *err = "MapViewOfFile: " + last_error_str();
        CloseHandle(h);
        return nullptr;
      }
    }
    return h;
  }

  /// 對映收到的共享區。writable=false 只要 FILE_MAP_READ（拿到的 handle 只有讀權限時，要寫入會失敗）。失敗回 nullptr。
  inline void *region_map(PlatformHandle h, uint32_t bytes, bool writable) {
    if (!h) return nullptr;
    return MapViewOfFile(h, writable ? (FILE_MAP_READ | FILE_MAP_WRITE) : FILE_MAP_READ, 0, 0, bytes);
  }

  inline void region_unmap(void *view) {
    if (view) UnmapViewOfFile(view);
  }

  // ── client 端握手（runtime、layer、工具共用；邏輯同 posix 的 handshake）──────

  struct HandshakeResult {
    bool ok = false;
    bool version_mismatch = false;  ///< 明確的不相容（兩邊任一方看到 version 不同）
    uint16_t peer_version = 0;
    std::string error;
    Session session {};
    /// 呼叫端擁有；沒有帶的是 nullptr。名稱沿用 posix 的 region_fd，呼叫端不必依平台分岔（這裡是 HANDLE）
    PlatformHandle region_fd[kRegionCount] = {nullptr, nullptr, nullptr};
    std::string layer_profile;  ///< Session 有 kSessionLayerProfile 時收到的 KEY=VALUE 文字
  };

  /// 已連上的 client 連線上送 Hello、收 Session 與共享區 handle。timeout_ms 是等 Session 的上限。
  inline HandshakeResult handshake(Conn &c, const Hello &hello, int timeout_ms = 2000) {
    HandshakeResult r;
    if (!send_msg(c, &hello, sizeof(hello), nullptr, 0)) {
      r.error = "send hello: " + last_error_str();
      return r;
    }
    alignas(8) unsigned char buf[512];
    PlatformHandle hs[kMaxHandles];
    int nh = 0;
    const std::ptrdiff_t n = recv_msg(c, buf, sizeof(buf), hs, kMaxHandles, &nh, timeout_ms);
    if (n <= 0) {
      r.error = n == 0 ? "server closed the connection" : "recv session: " + last_error_str();
      return r;
    }
    auto close_all = [&] {
      for (int i = 0; i < nh; i++) close_handle(hs[i]);
      nh = 0;
    };
    const Decode d = decode_session(buf, (size_t) n, r.session, &r.peer_version);
    if (d == Decode::VersionMismatch) {
      close_all();
      r.version_mismatch = true;
      r.error = "server ipc version " + std::to_string(r.peer_version) + ", ours " + std::to_string(kVersion);
      return r;
    }
    if (d != Decode::Ok) {
      close_all();
      r.error = std::string("bad session message: ") + decode_name(d);
      return r;
    }
    if (r.session.status == (uint32_t) Status::VersionMismatch) {
      close_all();
      r.version_mismatch = true;
      r.error = "server rejected our ipc version " + std::to_string(kVersion);
      return r;
    }
    if (r.session.status != (uint32_t) Status::Ok) {
      close_all();
      r.error = "server status " + std::to_string(r.session.status);
      return r;
    }
    if (popcount_mask(r.session.region_mask) != nh) {
      close_all();
      r.error = "region handle count " + std::to_string(nh) + " does not match mask " + std::to_string(r.session.region_mask);
      return r;
    }
    int k = 0;
    for (uint32_t i = 0; i < kRegionCount; i++) {
      if (r.session.region_mask & (1u << i)) r.region_fd[i] = hs[k++];
    }
    if (r.session.flags & kSessionLayerProfile) {
      alignas(8) unsigned char pbuf[sizeof(LayerProfile) + 16];
      PlatformHandle phs[kMaxHandles];
      int nph = 0;
      const std::ptrdiff_t pn = recv_msg(c, pbuf, sizeof(pbuf), phs, kMaxHandles, &nph, timeout_ms);
      for (int i = 0; i < nph; i++) close_handle(phs[i]);
      const Decode pd = pn > 0 ? decode_layer_profile(pbuf, (size_t) pn, r.layer_profile) : Decode::TooShort;
      if (pd != Decode::Ok) {
        for (PlatformHandle &h : r.region_fd) {
          close_handle(h);
          h = nullptr;
        }
        r.error = pn <= 0 ? std::string("recv layer profile: ") + (pn == 0 ? std::string("server closed the connection") : last_error_str())
                          : std::string("bad layer profile: ") + decode_name(pd);
        return r;
      }
    }
    r.ok = true;
    return r;
  }

  // ── 同一個行程裡的 runtime／異色瞳 layer 互查（對應 posix 的 find_runtime_entry／query_dual_layer）──
  // 匯出函式的約定跟 Linux 相同（viple_vr_layer_info／viple_vr_layer_report／viple_dualgpu_layer_state）。
  // DLL 檔名是暫定的，Windows 版 runtime／layer 建置時要跟這裡對齊。

  inline constexpr const wchar_t *kRuntimeDllName = L"viple_openxr.dll";
  inline constexpr const wchar_t *kLayerDllName = L"VkLayer_viple_dualgpu.dll";
  using DualLayerStateFn = uint32_t (*)();  ///< 同 posix（那邊跟 .so 名稱放在一起，所以不在 proto）

  namespace win32_detail {
    /// FARPROC 轉成指定的函式指標型別（經 void*，避開 -Wcast-function-type）
    template<class Fn>
    inline Fn proc_cast(FARPROC p) {
      return reinterpret_cast<Fn>(reinterpret_cast<void *>(p));
    }
  }  // namespace win32_detail

  /// layer 用：找同一個行程裡已載入的 runtime，取它的查詢函式。沒載入回 false（不會因此把 runtime 載進來）。
  inline bool find_runtime_entry(LayerInfoFn *info, LayerReportFn *report) {
    HMODULE h = nullptr;
    // 不帶 UNCHANGED_REFCOUNT：多一個參照，行程結束前都不會卸載（同 posix 不 dlclose）
    if (!GetModuleHandleExW(0, kRuntimeDllName, &h) || !h) return false;
    if (info) *info = win32_detail::proc_cast<LayerInfoFn>(GetProcAddress(h, "viple_vr_layer_info"));
    if (report) *report = win32_detail::proc_cast<LayerReportFn>(GetProcAddress(h, "viple_vr_layer_report"));
    return info ? *info != nullptr : true;
  }

  /// 異色瞳 layer 有沒有載入這個行程；有的話 *state 放它回報的 LayerState（沒有匯出查詢函式＝Unknown）
  inline bool query_dual_layer(uint32_t *state) {
    if (state) *state = (uint32_t) LayerState::Unknown;
    HMODULE h = nullptr;
    if (!GetModuleHandleExW(0, kLayerDllName, &h) || !h) return false;
    auto fn = win32_detail::proc_cast<DualLayerStateFn>(GetProcAddress(h, "viple_dualgpu_layer_state"));
    if (fn && state) *state = fn();
    return true;
  }

  /// runtime 匯出的其他函式（§DUAL-SWAP-EYES；對應 find_dual_layer_export）；沒載入或舊版 runtime 沒有＝nullptr
  inline void *find_runtime_export(const char *name) {
    HMODULE h = nullptr;
    if (!GetModuleHandleExW(0, kRuntimeDllName, &h) || !h) return nullptr;
    return win32_detail::proc_cast<void *>(GetProcAddress(h, name));
  }

  /// 異色瞳 layer 匯出的其他函式（§XR-QUAD）；沒載入或舊版 layer 沒有＝nullptr。每次都多一個參照：找到之後自己留著
  inline void *find_dual_layer_export(const char *name) {
    HMODULE h = nullptr;
    if (!GetModuleHandleExW(0, kLayerDllName, &h) || !h) return nullptr;
    return win32_detail::proc_cast<void *>(GetProcAddress(h, name));
  }

}  // namespace viple_vr_ipc
