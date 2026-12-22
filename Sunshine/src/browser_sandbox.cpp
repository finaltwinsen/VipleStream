/**
 * @file src/browser_sandbox.cpp
 * @brief 見 browser_sandbox.h。
 */
#include "browser_sandbox.h"

#ifdef _WIN32
  #include <Windows.h>
  #include <mutex>
  #include <optional>
  #include <vector>
#elif defined(__linux__)
  #include <cstdint>
  #include <fcntl.h>
  #include <cerrno>
  #include <cstddef>
  #include <linux/audit.h>
  #include <linux/capability.h>
  #include <linux/filter.h>
  #include <linux/seccomp.h>
  #include <sys/prctl.h>
  #include <sys/socket.h>
  #include <sys/stat.h>
  #include <sys/syscall.h>
  #include <unistd.h>
  #if __has_include(<linux/landlock.h>)
    #include <linux/landlock.h>
    #define VIPLE_LANDLOCK 1
  #endif
#endif

namespace fs = std::filesystem;

namespace browser_stream::sandbox {
#ifdef _WIN32
  namespace {
    /// 查不出來時是空的
    std::optional<bool> running_as_system() {
      HANDLE token = nullptr;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return std::nullopt;
      }
      DWORD size = 0;
      GetTokenInformation(token, TokenUser, nullptr, 0, &size);
      std::vector<unsigned char> buf(size);
      const bool ok = size > 0 && GetTokenInformation(token, TokenUser, buf.data(), size, &size);
      CloseHandle(token);
      if (!ok) {
        return std::nullopt;
      }
      return IsWellKnownSid(reinterpret_cast<const TOKEN_USER *>(buf.data())->User.Sid, WinLocalSystemSid) != FALSE;
    }
  }  // namespace

  bool gateway_token(void *&token, std::string &err) {
    token = nullptr;
    const auto system = running_as_system();
    if (!system) {
      err = "could not tell which account the server runs as";
      return false;
    }
    if (!*system) {
      return true;
    }
    const auto fail = [&](const char *what) {
      err = std::string {what} + " failed (" + std::to_string(GetLastError()) + ')';
      if (token) {
        CloseHandle(token);
        token = nullptr;
      }
      return false;
    };
    HANDLE logon = nullptr;
    if (!LogonUserW(L"LocalService", L"NT AUTHORITY", nullptr, LOGON32_LOGON_SERVICE, LOGON32_PROVIDER_DEFAULT, &logon)) {
      return fail("LogonUser(LocalService)");
    }
    const BOOL restricted = CreateRestrictedToken(logon, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, &token);
    if (!restricted) {
      const bool r = fail("CreateRestrictedToken");
      CloseHandle(logon);
      return r;
    }
    CloseHandle(logon);
    // server 跑在使用者的工作階段，登入得到的權杖會跟著它；LocalService 在那裡沒有桌面可用，載入 user32 就失敗
    // （0xC0000142）。放回服務的工作階段 0，也離使用者的桌面更遠
    DWORD services_session = 0;
    if (!SetTokenInformation(token, TokenSessionId, &services_session, sizeof(services_session))) {
      return fail("SetTokenInformation(session)");
    }
    // 服務登入的權杖是 system 完整性，寫得動系統標記過的物件；閘道用不到
    unsigned char sid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(sid);
    if (!CreateWellKnownSid(WinMediumLabelSid, nullptr, sid, &size)) {
      return fail("CreateWellKnownSid");
    }
    TOKEN_MANDATORY_LABEL label {};
    label.Label.Sid = sid;
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    if (!SetTokenInformation(token, TokenIntegrityLevel, &label, static_cast<DWORD>(sizeof(label) + GetLengthSid(sid)))) {
      return fail("SetTokenInformation");
    }
    return true;
  }

  as_gateway_t::as_gateway_t() {
    // 權杖留著重用：Web UI 的裝置清單每幾秒查一次，每次都登入的話，開了稽核的機器會一直多出登入紀錄
    static std::mutex mtx;
    static HANDLE token = nullptr;
    static bool ready = false;
    std::lock_guard lk {mtx};
    if (std::string err; !ready && !(ready = gateway_token(token, err))) {
      return;
    }
    if (token) {
      active_ = ImpersonateLoggedOnUser(token);
      ok_ = active_;
    } else {
      ok_ = true;
    }
  }

  as_gateway_t::~as_gateway_t() {
    if (active_) {
      RevertToSelf();
    }
  }
#elif defined(__linux__)
  namespace {
  #if defined(__x86_64__)
    constexpr std::uint32_t k_audit_arch = AUDIT_ARCH_X86_64;
  #elif defined(__aarch64__)
    constexpr std::uint32_t k_audit_arch = AUDIT_ARCH_AARCH64;
  #else
    constexpr std::uint32_t k_audit_arch = 0;
  #endif
    constexpr std::uint32_t k_errno_afnosupport = SECCOMP_RET_ERRNO | EAFNOSUPPORT;
    constexpr std::uint32_t k_errno_nosys = SECCOMP_RET_ERRNO | ENOSYS;

  #define VIPLE_LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offsetof(seccomp_data, field)))
  #define VIPLE_DENY(nr, action) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(nr), 0, 1), BPF_STMT(BPF_RET | BPF_K, action)

    // 沒開 UNIX socket 的名稱查詢會退回一般 DNS；io_uring 可以繞過這裡開 socket，一併不給
    const sock_filter k_filter[] = {
      VIPLE_LOAD(arch),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, k_audit_arch, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, k_errno_nosys),  // 別的呼叫慣例（32 位元）編號不同
      VIPLE_LOAD(nr),
  #if defined(__x86_64__)
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1),  // x32
      BPF_STMT(BPF_RET | BPF_K, k_errno_nosys),
  #endif
      VIPLE_DENY(SYS_io_uring_setup, k_errno_nosys),
      VIPLE_DENY(SYS_ptrace, k_errno_nosys),  // 沒有 Landlock 時，同一個使用者的 server 記憶體讀得到
      VIPLE_DENY(SYS_process_vm_readv, k_errno_nosys),
      VIPLE_DENY(SYS_process_vm_writev, k_errno_nosys),
  #ifdef SYS_truncate
      VIPLE_DENY(SYS_truncate, k_errno_nosys),  // 舊核心的 Landlock 不管截斷；閘道不用它
  #endif
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(SYS_socket), 1, 0),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(SYS_socketpair), 0, 3),
      VIPLE_LOAD(args[0]),  // family 是 int，低 32 位元在前（兩種架構都是 little-endian）
      VIPLE_DENY(AF_UNIX, k_errno_afnosupport),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };

  #undef VIPLE_LOAD
  #undef VIPLE_DENY
  }  // namespace

  #ifdef VIPLE_LANDLOCK
  namespace {
    // 舊的標頭沒有後來才加的權利，用數值寫；核心支援到哪一版就只要求到哪一版
    constexpr std::uint64_t k_exec = 1ULL << 0;
    constexpr std::uint64_t k_write = 1ULL << 1;
    constexpr std::uint64_t k_read_file = 1ULL << 2;
    constexpr std::uint64_t k_read_dir = 1ULL << 3;
    constexpr std::uint64_t k_remove_file = 1ULL << 5;
    constexpr std::uint64_t k_make_file = 1ULL << 8;
    constexpr std::uint64_t k_truncate = 1ULL << 14;
    constexpr std::uint64_t k_abi1 = (1ULL << 13) - 1;

    std::uint64_t handled_for(int abi) {
      std::uint64_t all = k_abi1;
      if (abi >= 2) {
        all |= 1ULL << 13;  // REFER：跨目錄搬檔
      }
      if (abi >= 3) {
        all |= k_truncate;
      }
      if (abi >= 5) {
        all |= 1ULL << 15;  // IOCTL_DEV
      }
      return all;
    }

    void allow(int ruleset, const fs::path &path, std::uint64_t rights) {
      const int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
      if (fd < 0) {
        return;  // 這台機器沒有這個路徑
      }
      struct stat st {};
      if (::fstat(fd, &st) == 0) {
        if (!S_ISDIR(st.st_mode)) {
          rights &= k_exec | k_write | k_read_file | k_truncate;  // 其他權利只能給目錄，帶了整條規則會被拒絕
        }
        landlock_path_beneath_attr rule {};
        rule.allowed_access = rights;
        rule.parent_fd = fd;
        ::syscall(SYS_landlock_add_rule, ruleset, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
      }
      ::close(fd);
    }
  }  // namespace
  #endif

  landlock_t prepare([[maybe_unused]] const fs::path &exe, [[maybe_unused]] const fs::path &assets, [[maybe_unused]] const fs::path &state) {
    landlock_t r;
  #ifdef VIPLE_LANDLOCK
    r.abi = static_cast<int>(::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION));
    if (r.abi < 1) {
      r.abi = 0;
      return r;
    }
    const std::uint64_t all = handled_for(r.abi);
    landlock_ruleset_attr attr {};
    attr.handled_access_fs = all;
    // 比核心認得的還大沒關係，多出來的欄位是 0 就好
    #ifdef LANDLOCK_SCOPE_SIGNAL
    if (r.abi >= 6) {
      attr.scoped = LANDLOCK_SCOPE_SIGNAL | LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET;  // 不能對 server 送訊號
    }
    #endif
    r.fd = static_cast<int>(::syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (r.fd < 0) {
      return r;
    }
    const std::uint64_t read = k_read_file | k_read_dir;
    // 動態連結器、函式庫、系統憑證、DNS 設定、時區
    for (const char *p : {"/usr", "/lib", "/lib64", "/nix/store"}) {
      allow(r.fd, p, read | k_exec);
    }
    for (const char *p : {"/etc", "/run/systemd/resolve", "/run/resolvconf", "/run/NetworkManager", "/sys/devices/system/cpu", "/dev/urandom", "/dev/random"}) {
      allow(r.fd, p, read);
    }
    allow(r.fd, "/dev/null", (read | k_write | k_truncate) & all);
    // 可攜安裝：bin/ 旁邊的 lib/
    std::error_code ec;
    const auto real = fs::canonical(exe, ec);
    if (!ec) {
      allow(r.fd, real, read | k_exec);
      allow(r.fd, real.parent_path().parent_path() / "lib", read | k_exec);
      allow(r.fd, real.parent_path() / "lib", read | k_exec);
    }
    allow(r.fd, assets, read);
    allow(r.fd, state, (read | k_write | k_remove_file | k_make_file | k_truncate) & all);
  #endif
    return r;
  }

  bool enter([[maybe_unused]] const landlock_t &rules) noexcept {
    // 服務單元用 AmbientCapabilities 給 server 的能力（擷取畫面用）會跟著 exec 傳下去
    ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
      return false;
    }
  #ifdef VIPLE_LANDLOCK
    if (rules.fd >= 0 && ::syscall(SYS_landlock_restrict_self, rules.fd, 0) != 0) {
      return false;
    }
  #endif
    if (k_audit_arch != 0) {
      const sock_fprog program {static_cast<unsigned short>(sizeof(k_filter) / sizeof(k_filter[0])), const_cast<sock_filter *>(k_filter)};
      if (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0) != 0) {
        return false;
      }
    }
    return true;
  }
#endif
}  // namespace browser_stream::sandbox
