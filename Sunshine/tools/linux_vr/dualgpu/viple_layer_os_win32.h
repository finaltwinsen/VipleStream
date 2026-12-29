// SPDX-License-Identifier: GPL-3.0-only
// §VR-DUALGPU-WIN（2026-12-08，異色瞳 Windows 化 W4）layer 的作業系統層：Windows（MSYS2 ucrt64 的 g++，build_win.sh）。
// 跟 viple_layer_os_posix.h 提供同一組名稱（namespace vos），核心程式不分平台：
//   VIPLE_LAYER_EXPORT              匯出符號的修飾（__declspec(dllexport)）
//   Handle／kExtMemType             擷取環匯出的記憶體：OPAQUE_WIN32 的 NT handle
//   kLayerLibFrag／kLoaderLibFrag   driver_leaf() 認模組用的檔名片段（module_of() 回的路徑一律轉小寫）
//   mono_ns()                       QueryPerformanceCounter 換成 ns（跟 runtime 的 plat::mono_ns 同一個時鐘）
//   tid_now()                       GetCurrentThreadId
//   futex_wait()／futex_wake()／futex_wake_all()  WaitOnAddress／WakeByAddressSingle／WakeByAddressAll（逾時以毫秒計，0.1 ms 會變成 1 ms；只影響搶鎖時的喚醒延遲）
//   local_time()／make_dir()／allow_any_tracer()（沒有對應，空的）／pin_self()（GET_MODULE_HANDLE_EX_FLAG_PIN）
//   each_thread()                   Toolhelp32 列出這個行程的執行緒（名稱用 GetThreadDescription；沒有 state／wchan）
//   bt_arm()／bt_signal_others()    Windows 沒有「對別的執行緒送訊號拿背蹤」：bt_arm() 回 0，卡住診斷只列執行緒
//   install_segv_report()           SetUnhandledExceptionFilter：沒人處理的存取違規印出階段號
//   module_of()                     GetModuleHandleEx(FROM_ADDRESS)＋GetModuleFileName（沒有符號名稱）
//   log_stderr()／file_put()        stderr＋%LOCALAPPDATA%\VipleStream\viple-vr\viple_layer.log（遊戲的 stderr 通常沒接到任何地方）；
//                                   檔案一律二進位模式（傾印的 .raw 不能被換行轉換）
//   shadow_alloc()／shadow_free()   VirtualAlloc／VirtualFree；watch＝帶 MEM_WRITE_WATCH（髒頁追蹤用，見 viple_layer_win32.inc）
//   eye_state_map()                 先問同一個行程裡的 runtime（viple_vr_layer_info()->eye_state），沒有才開 runtime_dir 的 eye_state 檔
//   conn_*()                        named pipe（../common/viple_vr_ipc_win32.h）。連線 id 是這裡一張表的索引（>= 0），
//                                   跟 Linux 的 fd 一樣用 int、< 0＝沒有，核心程式不用分平台。
//                                   conn_recv_nb() 沒有資料時回 -1、errno＝EAGAIN（跟 recv(MSG_DONTWAIT) 同樣的約定）
//   ctl_connect()／ctl_handshake()  控制通道 pipe viplestream-vr-<登入工作階段>
//   export_mem()／handle_after_send()／export_forget()
//                                   vkGetMemoryWin32HandleKHR 的 NT handle 每塊記憶體只拿一次、一直留著：pipe 送的是「這個行程裡的
//                                   handle 值」（HandleFrame 的 Pull 模式），server 用 PROCESS_DUP_HANDLE 自己複製，送出時不一定已經複製完，
//                                   所以 handle 要留到擷取環的記憶體釋放（export_forget()）才關；重連時重送同一組值。
// MinGW 本身就有的 POSIX 名稱（usleep、nanosleep、clock_gettime、getpid、pthread_setname_np／getname_np、ssize_t、errno）核心照用，
// 不經這裡；它們在 Windows 上的時間精度（Sleep 的 1～15.6 ms）只影響效能，不影響正確性。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <synchapi.h>
#include <vulkan/vulkan_win32.h>

#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <map>
#include <utility>

#define VIPLE_LAYER_EXPORT __declspec(dllexport)

namespace vos {

  // ---------------------------------------------------------------- 名稱與常數

  using Handle = HANDLE;
  inline constexpr VkExternalMemoryHandleTypeFlagBits kExtMemType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
  inline constexpr const char *kExternalMemoryExt = "VK_KHR_external_memory_win32";  // 匯出記憶體的擴充（擷取環）
  inline constexpr int kImportMemoryStype = 1000073000;  // VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR（要 vulkan_win32.h 才有名字）
  inline constexpr const char *kLayerLibFrag = "vklayer_viple_dualgpu";
  inline constexpr const char *kLoaderLibFrag = "vulkan-1.dll";

  // ---------------------------------------------------------------- 時間、執行緒

  inline uint64_t mono_ns() {
    static const int64_t freq = [] {
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      return (int64_t) f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t s = c.QuadPart / freq, r = c.QuadPart % freq;
    return (uint64_t) s * 1000000000ull + (uint64_t) (r * 1000000000ll / freq);
  }

  inline long tid_now() { return (long) GetCurrentThreadId(); }

  /// 執行緒名稱（GetThreadDescription），拿不到就空字串；只在印 THREAD-WAIT 時呼叫
  inline void thread_name(long tid, char *buf, size_t n) {
    if (!buf || !n) return;
    buf[0] = 0;
    if (tid <= 0) return;
    using GetDescFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
    static const GetDescFn get_desc = [] {
      HMODULE k = GetModuleHandleW(L"kernel32.dll");
      FARPROC p = k ? GetProcAddress(k, "GetThreadDescription") : nullptr;
      return reinterpret_cast<GetDescFn>(reinterpret_cast<void *>(p));
    }();
    if (!get_desc) return;
    HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) tid);
    if (!th) return;
    PWSTR d = nullptr;
    if (SUCCEEDED(get_desc(th, &d)) && d) {
      if (d[0]) WideCharToMultiByte(CP_UTF8, 0, d, -1, buf, (int) n, nullptr, nullptr);
      LocalFree(d);
    }
    CloseHandle(th);
  }

  inline void futex_wait(int *addr, int val, long timeout_ns) {
    DWORD ms = (DWORD) ((timeout_ns + 999999) / 1000000);
    if (ms == 0) ms = 1;
    WaitOnAddress(addr, &val, sizeof(int), ms);
  }

  inline void futex_wake(int *addr) { WakeByAddressSingle(addr); }
  inline void futex_wake_all(int *addr) { WakeByAddressAll(addr); }

  inline void local_time(time_t t, tm *out) { localtime_s(out, &t); }

  inline int make_dir(const char *path) { return _mkdir(path); }

  inline void allow_any_tracer() {}

  /// 讓 loader 卸載不掉這個 DLL（對應 Linux 的 -z nodelete：背景執行緒不可跑到已卸載的程式碼）
  inline void pin_self() {
    static std::once_flag once;
    std::call_once(once, [] {
      HMODULE h = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR) (void *) &pin_self, &h);
    });
  }

  // ---------------------------------------------------------------- 卡住時的診斷（B8e）

  template <class F>
  void each_thread(F &&fn) {
    using GetDescFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
    static const GetDescFn get_desc = [] {
      HMODULE k = GetModuleHandleW(L"kernel32.dll");
      FARPROC p = k ? GetProcAddress(k, "GetThreadDescription") : nullptr;
      return reinterpret_cast<GetDescFn>(reinterpret_cast<void *>(p));
    }();
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    const DWORD me = GetCurrentProcessId();
    THREADENTRY32 te {};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
      if (te.th32OwnerProcessID != me) continue;
      char tid[24], comm[64] = "?";
      snprintf(tid, sizeof tid, "%lu", (unsigned long) te.th32ThreadID);
      if (get_desc) {
        if (HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID)) {
          PWSTR d = nullptr;
          if (SUCCEEDED(get_desc(th, &d)) && d) {
            if (d[0]) WideCharToMultiByte(CP_UTF8, 0, d, -1, comm, (int) sizeof comm, nullptr, nullptr);
            LocalFree(d);
          }
          CloseHandle(th);
        }
      }
      fn(tid, comm, '?', "");
    }
    CloseHandle(snap);
  }

  inline int bt_arm() { return 0; }

  inline int bt_sig() { return 0; }

  inline bool bt_signal_others(long self) {
    (void) self;
    return false;
  }

  inline volatile sig_atomic_t *g_segv_phase = nullptr;
  inline LPTOP_LEVEL_EXCEPTION_FILTER g_segv_prev = nullptr;

  inline LONG WINAPI segv_filter(EXCEPTION_POINTERS *ep) {
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
      char buf[200];
      const ULONG_PTR *inf = ep->ExceptionRecord->ExceptionInformation;
      int n = snprintf(buf, sizeof buf, "\n[VIPLE-MIRROR] ACCESS_VIOLATION phase=%d pc=%p addr=%p\n", g_segv_phase ? (int) *g_segv_phase : 0,
        ep->ExceptionRecord->ExceptionAddress, ep->ExceptionRecord->NumberParameters >= 2 ? (void *) inf[1] : nullptr);
      if (n > 0) _write(2, buf, (unsigned) std::min<int>(n, (int) sizeof buf - 1));
    }
    return g_segv_prev ? g_segv_prev(ep) : EXCEPTION_CONTINUE_SEARCH;
  }

  /// 開發用（VIPLE_MIRROR_SEGV=1）。只接「沒有人處理」的例外：驅動與 DXVK 自己用 SEH 接住的不算
  inline void install_segv_report(volatile sig_atomic_t *phase) {
    g_segv_phase = phase;
    g_segv_prev = SetUnhandledExceptionFilter(segv_filter);
  }

  // ---------------------------------------------------------------- 模組

  struct ModInfo {
    const char *file = nullptr;
    const char *sym = nullptr;
    void *base = nullptr;
  };

  /// file 指向這條執行緒自己的緩衝（下一次呼叫前有效），已轉小寫
  inline bool module_of(const void *addr, ModInfo *mi) {
    thread_local char path[MAX_PATH * 3];
    HMODULE h = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR) addr, &h) || !h) return false;
    wchar_t w[MAX_PATH];
    const DWORD n = GetModuleFileNameW(h, w, MAX_PATH);
    if (!n || !WideCharToMultiByte(CP_UTF8, 0, w, (int) n, path, (int) sizeof path - 1, nullptr, nullptr)) path[0] = 0;
    else path[std::min<size_t>(sizeof path - 1, (size_t) WideCharToMultiByte(CP_UTF8, 0, w, (int) n, nullptr, 0, nullptr, nullptr))] = 0;
    for (char *p = path; *p; p++)
      if (*p >= 'A' && *p <= 'Z') *p = (char) (*p - 'A' + 'a');
    mi->file = path;
    mi->sym = nullptr;
    mi->base = (void *) h;
    return true;
  }

  // ---------------------------------------------------------------- §DUAL-WD：卡住時看別條執行緒停在哪（2026-12-14）
  // Windows 沒有「對別的執行緒送訊號拿背蹤」，看門狗改成：暫停那條執行緒 → 讀 RIP／RSP、把 RSP 往上的堆疊抄進呼叫端的
  // 緩衝 → 立刻恢復。暫停期間只做核心呼叫（GetThreadContext、VirtualQuery）與 memcpy：不配置記憶體、不拿 loader lock、
  // 不寫 log（被暫停的執行緒可能正拿著 heap 或 loader 的鎖）。恢復之後才在抄下來的堆疊裡找「前面是 call 指令、
  // 落在可執行映像裡」的值當成返回位址（啟發式：會混到舊的返回位址，越靠近 RSP 越可信），模組名稱用
  // GetMappedFileName（核心查詢，不經 loader lock）。回傳抄了幾個位元組；< 0＝沒辦法（自己、打不開、暫停失敗）。
  inline int stack_grab(long tid, uint64_t *rip, uint64_t *rsp, uint8_t *buf, size_t cap) {
    if ((DWORD) tid == GetCurrentThreadId() || tid <= 0) return -1;
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) tid);
    if (!th) return -2;
    int n = -3;
    if (SuspendThread(th) != (DWORD) -1) {
      alignas(16) CONTEXT ctx;
      memset(&ctx, 0, sizeof ctx);
      ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
      if (GetThreadContext(th, &ctx)) {  // 也確保真的停下來了（SuspendThread 是非同步的）
        *rip = ctx.Rip;
        *rsp = ctx.Rsp;
        n = 0;
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((void *) ctx.Rsp, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
          const size_t avail = (size_t) ((const uint8_t *) mbi.BaseAddress + mbi.RegionSize - (const uint8_t *) ctx.Rsp);
          const size_t m = std::min(avail, cap) & ~(size_t) 7;
          memcpy(buf, (const void *) ctx.Rsp, m);
          n = (int) m;
        }
      }
      ResumeThread(th);
    }
    CloseHandle(th);
    return n;
  }
  /// v 在不在可執行的映像（DLL／EXE）裡；是的話 *base＝模組載入位址
  inline bool code_addr(uint64_t v, uint64_t *base) {
    if (v < 0x10000 || v > 0x7FFFFFFFFFFFull) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((const void *) v, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) return false;
    if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return false;
    *base = (uint64_t) mbi.AllocationBase;
    return true;
  }
  /// 返回位址 v 的前面是不是一個 call 指令（E8 rel32、FF /2 的各種定址）
  inline bool after_call(uint64_t v) {
    uint64_t b0 = 0;
    if (!code_addr(v - 7, &b0)) return false;
    const uint8_t *p = (const uint8_t *) v;
    auto ff2 = [&](int at) { return p[at] == 0xFF && ((p[at + 1] >> 3) & 7) == 2; };
    return p[-5] == 0xE8 || ff2(-6) || ff2(-2) || ff2(-3) || ff2(-7) || ff2(-4);
  }
  /// 「模組名稱+位移」（位移＝RVA；layer 自己的位移可以用 addr2line -e VkLayer_viple_dualgpu.dll 對回原始碼，要加映像基底）
  inline void addr_name(uint64_t v, uint64_t base, char *out, size_t n) {
    wchar_t w[MAX_PATH];
    char nm[MAX_PATH] = "?";
    const DWORD k = K32GetMappedFileNameW(GetCurrentProcess(), (void *) base, w, MAX_PATH);
    if (k) {
      const wchar_t *b = wcsrchr(w, L'\\');
      WideCharToMultiByte(CP_UTF8, 0, b ? b + 1 : w, -1, nm, (int) sizeof nm, nullptr, nullptr);
    }
    snprintf(out, n, "%s+0x%llx", nm, (unsigned long long) (v - base));
  }
  /// 一條執行緒的堆疊摘要（一行）：rip 與最多 max_hits 個可能的返回位址（+堆疊位移）。緩衝由呼叫端給（看門狗用靜態的）
  inline std::string stack_line(long tid, uint8_t *buf, size_t cap, int max_hits) {
    uint64_t rip = 0, rsp = 0;
    const int n = stack_grab(tid, &rip, &rsp, buf, cap);
    if (n < 0) return n == -1 ? "（自己）" : "（暫停不了）";
    char t[200];
    std::string o;
    uint64_t base = 0;
    if (code_addr(rip, &base)) addr_name(rip, base, t, sizeof t);
    else snprintf(t, sizeof t, "0x%llx", (unsigned long long) rip);
    o += "rip=";
    o += t;
    int hits = 0;
    uint64_t last = 0;
    for (int off = 0; off + 8 <= n && hits < max_hits; off += 8) {
      uint64_t v;
      memcpy(&v, buf + off, 8);
      if (v == last || !code_addr(v, &base) || !after_call(v)) continue;
      last = v;
      addr_name(v, base, t, sizeof t);
      char h[240];
      snprintf(h, sizeof h, " | +%x %s", off, t);
      o += h;
      hits++;
    }
    return o;
  }

  // ---------------------------------------------------------------- 路徑

  inline std::string runtime_dir() {
    wchar_t w[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", w, MAX_PATH);
    std::string base;
    if (n && n < MAX_PATH) {
      char b[MAX_PATH * 3];
      const int k = WideCharToMultiByte(CP_UTF8, 0, w, (int) n, b, (int) sizeof b, nullptr, nullptr);
      base.assign(b, k > 0 ? (size_t) k : 0);
    }
    if (base.empty()) {
      char t[MAX_PATH + 1];
      const DWORD m = GetTempPathA(MAX_PATH + 1, t);
      base.assign(t, m);
      while (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
      return base + "\\viple-vr";
    }
    return base + "\\VipleStream\\viple-vr";
  }

  inline std::wstring widen(const std::string &s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) (n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), w.data(), n);
    return w;
  }

  inline void ensure_dir(const std::string &dir) {
    const std::wstring w = widen(dir);
    for (size_t i = 3; i <= w.size(); i++)
      if (i == w.size() || w[i] == L'\\' || w[i] == L'/') CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
  }

  // ---------------------------------------------------------------- log 的實際輸出

  inline void write_all(int fd, const char *p, size_t n) {
    while (n) {
      const int w = _write(fd, p, (unsigned) std::min<size_t>(n, 1u << 30));
      if (w <= 0) return;
      p += w;
      n -= (size_t) w;
    }
  }

  /// 只有 log 的背景執行緒會呼叫（不必加鎖）。開啟時超過 16 MB 就改名成 .old 再開新的（同 runtime 的 viple_openxr.log）
  inline void log_stderr(const char *p, size_t n) {
    write_all(2, p, n);
    static HANDLE f = [] {
      const std::string dir = runtime_dir();
      ensure_dir(dir);
      const std::wstring path = widen(dir + "\\viple_layer.log");
      WIN32_FILE_ATTRIBUTE_DATA fa {};
      if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (((uint64_t) fa.nFileSizeHigh << 32) | fa.nFileSizeLow) > (16ull << 20))
        MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
      return CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }();
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD done = 0;
    WriteFile(f, p, (DWORD) n, &done, nullptr);
  }

  inline void file_put(const std::string &path, const std::string &data, bool append) {
    const int fd = _wopen(widen(path).c_str(), _O_WRONLY | _O_CREAT | _O_BINARY | _O_NOINHERIT | (append ? _O_APPEND : _O_TRUNC), _S_IREAD | _S_IWRITE);
    if (fd < 0) return;
    write_all(fd, data.data(), data.size());
    _close(fd);
  }

  // ---------------------------------------------------------------- 對齊的配置（UCRT 沒有 aligned_alloc）

  inline void *aligned_buf_alloc(size_t align, size_t n) { return _aligned_malloc(n, align); }

  inline void aligned_buf_free(void *p) { _aligned_free(p); }

  // ---------------------------------------------------------------- 主機記憶體的 CPU 影子

  inline void *shadow_alloc(size_t n, bool watch) {
    return VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | (watch ? MEM_WRITE_WATCH : 0), PAGE_READWRITE);
  }

  inline void shadow_free(void *p, size_t n) {
    (void) n;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
  }

  /// VirtualFree(MEM_RELEASE) 只能整塊放（不能像 munmap 分段），所以 Windows 一次放掉
  inline void shadow_free_slow(void *p, size_t n) { shadow_free(p, n); }

  // ---------------------------------------------------------------- eye_state

  inline void *g_eye_inproc = nullptr;

  inline void *eye_state_map(size_t n, const char **how) {
    *how = "";
    // 同一個行程裡的 runtime（不增加參照；找到之後 find_runtime_entry() 會多拿一個參照，runtime 之後不會被卸載）
    if (GetModuleHandleW(viple_vr_ipc::kRuntimeDllName)) {
      viple_vr_ipc::LayerInfoFn info = nullptr;
      if (viple_vr_ipc::find_runtime_entry(&info, nullptr) && info) {
        const viple_vr_ipc::LayerInfo *li = info();
        if (li && li->struct_size >= offsetof(viple_vr_ipc::LayerInfo, eye_state) + sizeof(void *) && li->eye_state) {
          g_eye_inproc = li->eye_state;
          *how = "，runtime 行程內查詢點";
          return li->eye_state;
        }
      }
    }
    // 退路：runtime 的 eye_state 檔（%LOCALAPPDATA%\VipleStream\viple-vr\eye_state）
    const HANDLE f = CreateFileW(widen(runtime_dir() + "\\eye_state").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(f, &sz) || (uint64_t) sz.QuadPart < n) {
      CloseHandle(f);
      return nullptr;
    }
    const HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, (DWORD) n, nullptr);
    CloseHandle(f);
    if (!m) return nullptr;
    void *p = MapViewOfFile(m, FILE_MAP_READ, 0, 0, n);
    CloseHandle(m);
    *how = "，eye_state 檔";
    return p;
  }

  inline void eye_state_unmap(void *p, size_t n) {
    (void) n;
    if (p && p != g_eye_inproc) UnmapViewOfFile(p);
  }

  // ---------------------------------------------------------------- 連線

  struct ConnTab {
    static constexpr int kMax = 64;
    std::mutex mu;
    viple_vr_ipc::Conn c[kMax];
    bool used[kMax] {};
  };

  inline ConnTab &conn_tab() {
    static ConnTab *t = new ConnTab;  // 故意不釋放：行程結束時背景執行緒可能還在用
    return *t;
  }

  inline int conn_add(const viple_vr_ipc::Conn &c) {
    ConnTab &t = conn_tab();
    std::lock_guard lk(t.mu);
    for (int i = 0; i < ConnTab::kMax; i++)
      if (!t.used[i]) {
        t.used[i] = true;
        t.c[i] = c;
        return i;
      }
    viple_vr_ipc::Conn x = c;
    viple_vr_ipc::close_conn(x);
    return -1;
  }

  /// 同一條連線同時只有一條執行緒在用（跟 Linux 的 fd 一樣由呼叫端保證）；表本身只在加入、關閉時加鎖
  inline viple_vr_ipc::Conn *conn_get(int id) {
    ConnTab &t = conn_tab();
    if (id < 0 || id >= ConnTab::kMax || !t.used[id]) return nullptr;
    return &t.c[id];
  }

  inline int conn_connect_name(const std::string &name, std::string *err) {
    viple_vr_ipc::Conn c;
    if (!viple_vr_ipc::connect_pipe(name, c, 50, err)) return -1;
    return conn_add(c);
  }

  /// 路徑式的對應：只有 VXR1 的 capture.sock 有（這個登入工作階段預設的擷取 pipe）；VXR2 的 capture-dual.sock 在 Windows 沒有
  inline int conn_connect_dir(const char *file) {
    if (!file || std::strcmp(file, viple_xr::kSocketName) != 0) return -1;
    return conn_connect_name(viple_vr_ipc::capture_name(viple_vr_ipc::current_session_id()), nullptr);
  }

  inline ssize_t conn_send(int id, const void *p, size_t n) {
    viple_vr_ipc::Conn *c = conn_get(id);
    if (!c) {
      errno = EBADF;
      return -1;
    }
    if (!viple_vr_ipc::send_msg(*c, p, n, nullptr, 0)) {
      errno = EPIPE;
      return -1;
    }
    return (ssize_t) n;
  }

  /// 控制通道上的小訊息：pipe 的緩衝放得下，不會擋
  inline ssize_t conn_send_nb(int id, const void *p, size_t n) { return conn_send(id, p, n); }

  inline ssize_t conn_recv_nb(int id, void *p, size_t n) {
    viple_vr_ipc::Conn *c = conn_get(id);
    if (!c) {
      errno = EBADF;
      return -1;
    }
    DWORD avail = 0;
    if (!PeekNamedPipe(c->pipe, nullptr, 0, nullptr, &avail, nullptr)) {
      const DWORD e = GetLastError();
      if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_NO_DATA) return 0;
      errno = EIO;
      return -1;
    }
    if (avail == 0) {
      errno = EAGAIN;
      return -1;
    }
    // message mode：有位元組就有一整則訊息，不會等
    int nh = 0;
    const std::ptrdiff_t r = viple_vr_ipc::recv_msg(*c, p, n, nullptr, 0, &nh, -1);
    if (r < 0) errno = GetLastError() == ERROR_MORE_DATA ? EMSGSIZE : EIO;
    return (ssize_t) r;
  }

  /// handle 送的是這個行程裡的值（Pull）：server 自己複製，所以 handle 要留著（見檔頭 export_mem）
  inline bool conn_send_handles(int id, const void *msg, size_t size, const Handle *hs, int nh) {
    viple_vr_ipc::Conn *c = conn_get(id);
    if (!c || nh < 0 || nh > viple_vr_ipc::kMaxHandles) return false;
    return viple_vr_ipc::send_msg(*c, msg, size, hs, nh);
  }

  inline void conn_close(int id) {
    ConnTab &t = conn_tab();
    std::lock_guard lk(t.mu);
    if (id < 0 || id >= ConnTab::kMax || !t.used[id]) return;
    viple_vr_ipc::close_conn(t.c[id]);
    t.used[id] = false;
  }

  inline int ctl_connect(std::string *err) {
    viple_vr_ipc::Conn c;
    if (!viple_vr_ipc::connect_pipe(viple_vr_ipc::control_name(viple_vr_ipc::current_session_id()), c, 1000, err)) return -1;
    const int id = conn_add(c);
    if (id < 0 && err) *err = "too many connections";
    return id;
  }

  inline viple_vr_ipc::HandshakeResult ctl_handshake(int id, const viple_vr_ipc::Hello &hello, int timeout_ms) {
    viple_vr_ipc::Conn *c = conn_get(id);
    if (!c) {
      viple_vr_ipc::HandshakeResult r;
      r.error = "no connection";
      return r;
    }
    return viple_vr_ipc::handshake(*c, hello, timeout_ms);
  }

  /// Wine 的輔助程式只在 Linux 有
  inline bool helper_process(std::string *comm) {
    comm->clear();
    return false;
  }

  // ---------------------------------------------------------------- 擷取環的記憶體匯出

  struct ExportTab {
    std::mutex mu;
    std::map<std::pair<uint64_t, uint64_t>, HANDLE> h;  ///< (VkDevice, VkDeviceMemory) → 匯出的 NT handle
  };

  inline ExportTab &export_tab() {
    static ExportTab *t = new ExportTab;
    return *t;
  }

  inline bool export_mem(PFN_vkGetDeviceProcAddr gdpa, PFN_vkGetMemoryFdKHR get_fd, VkDevice dev, VkDeviceMemory mem, Handle *out) {
    (void) get_fd;
    ExportTab &t = export_tab();
    std::lock_guard lk(t.mu);
    auto it = t.h.find({(uint64_t) (uintptr_t) dev, (uint64_t) mem});
    if (it != t.h.end()) {
      *out = it->second;
      return true;
    }
    auto fn = gdpa ? (PFN_vkGetMemoryWin32HandleKHR) gdpa(dev, "vkGetMemoryWin32HandleKHR") : nullptr;
    if (!fn) return false;
    VkMemoryGetWin32HandleInfoKHR gi {VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    gi.memory = mem;
    gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE h = nullptr;
    if (fn(dev, &gi, &h) != VK_SUCCESS || !h) return false;
    t.h[{(uint64_t) (uintptr_t) dev, (uint64_t) mem}] = h;
    *out = h;
    return true;
  }

  inline void handle_after_send(Handle h) { (void) h; }

  inline void export_forget(VkDevice dev, VkDeviceMemory mem) {
    ExportTab &t = export_tab();
    std::lock_guard lk(t.mu);
    auto it = t.h.find({(uint64_t) (uintptr_t) dev, (uint64_t) mem});
    if (it == t.h.end()) return;
    CloseHandle(it->second);
    t.h.erase(it);
  }

}  // namespace vos
