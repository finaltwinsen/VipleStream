// §VR-XR-PORT（2026-12-08，異色瞳 Windows 化 W2）OpenXR runtime 平台層的 Windows 實作。介面說明在 viple_xr_platform.h。
// 只用 kernel32（不連 winmm／advapi32）。路徑一律以 UTF-8 的 std::string 傳，呼叫 Win32 時轉成寬字元。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#define VIPLE_XR_EXPORT __declspec(dllexport)

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
  #define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace viple_xr::plat {

  // ---------------------------------------------------------------- 字串

  inline std::wstring widen(const std::string &s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w((size_t) (n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), w.data(), n);
    return w;
  }

  inline std::string narrow(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t) (n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), s.data(), n, nullptr, nullptr);
    return s;
  }

  inline std::wstring env_w(const wchar_t *name) {
    wchar_t buf[1024];
    const DWORD n = GetEnvironmentVariableW(name, buf, 1024);
    if (n == 0 || n >= 1024) return std::wstring();
    return std::wstring(buf, n);
  }

  // ---------------------------------------------------------------- 時間

  inline int64_t qpc_frequency() {
    static const int64_t f = [] {
      LARGE_INTEGER v;
      QueryPerformanceFrequency(&v);
      return (int64_t) v.QuadPart;
    }();
    return f;
  }

  /// QueryPerformanceCounter 的值 → ns（先除再乘，不會溢位）
  inline int64_t qpc_to_ns(int64_t c) {
    const int64_t f = qpc_frequency();
    return (c / f) * 1000000000ll + (c % f) * 1000000000ll / f;
  }

  /// ns → QueryPerformanceCounter 的值（xrConvertTimeToWin32PerformanceCounterKHR 用）
  inline int64_t ns_to_qpc(int64_t ns) {
    const int64_t f = qpc_frequency();
    return (ns / 1000000000ll) * f + (ns % 1000000000ll) * f / 1000000000ll;
  }

  inline int64_t mono_ns() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return qpc_to_ns((int64_t) c.QuadPart);
  }

  // Windows 一般的 Sleep／等待以系統計時器為單位（預設 15.6 ms），xrWaitFrame 的節拍會被拉成 64 Hz。
  // 這裡用高精度的可等待計時器（Windows 10 1803 起有）睡到目標前約 1 ms，剩下的用忙等補齊；
  // 建不出高精度計時器時退回一般計時器（精度差，但不會更糟）。計時器每條執行緒一個。
  // §REVIEW-1215 R033：包成 RAII 型別，執行緒結束時由解構子關閉，避免短生命週期執行緒累積核心 handle。
  struct ThreadTimer {
    HANDLE handle = nullptr;
    ThreadTimer() {
      handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!handle) handle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    ~ThreadTimer() {
      if (handle) CloseHandle(handle);
    }
    ThreadTimer(const ThreadTimer &) = delete;
    ThreadTimer &operator=(const ThreadTimer &) = delete;
  };

  inline void sleep_until_ns(int64_t t) {
    thread_local ThreadTimer timer;
    constexpr int64_t kSpinNs = 1000000;  // 最後 1 ms 忙等
    for (;;) {
      const int64_t left = t - mono_ns();
      if (left <= 0) return;
      if (left <= kSpinNs || !timer.handle) {
        if (left > 2 * kSpinNs) Sleep(1);  // 沒有計時器時至少讓出 CPU
        else YieldProcessor();
        continue;
      }
      LARGE_INTEGER due;
      due.QuadPart = -((left - kSpinNs) / 100);  // 相對時間，100 ns 為單位
      if (!SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(timer.handle, INFINITE) != WAIT_OBJECT_0) {
        Sleep(1);
      }
    }
  }

  inline void sleep_ms(int ms) {
    sleep_until_ns(mono_ns() + (int64_t) ms * 1000000ll);
  }

  inline void wall_clock(int *h, int *m, int *s, long *ms) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    *h = st.wHour;
    *m = st.wMinute;
    *s = st.wSecond;
    *ms = st.wMilliseconds;
  }

  // ---------------------------------------------------------------- 行程

  inline uint32_t process_id() {
    return (uint32_t) GetCurrentProcessId();
  }

  inline int current_tid() {
    return (int) GetCurrentThreadId();
  }

  /// Windows 沒有「主執行緒＝pid」這回事；回 0＝停頓診斷不印主執行緒那一行
  inline int main_tid() {
    return 0;
  }

  /// §VR-GAME-TIMER：遊戲的視窗在主機桌面上常常看不到（被蓋住、沒有焦點），Windows 11 會不理這種行程的計時器解析度要求，
  /// Sleep(1) 退回 15.6 ms 一格。遊戲經 SteamVR 跑時由它的 client 處理，我們的 runtime 取代了它，要自己做：提高解析度、
  /// 要求系統照辦，並關掉這個行程的省電限速。只影響這個行程，結束就沒了。回傳給 log 用的結果字串。
  inline const char *set_vr_process_timing() {
    HMODULE mm = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using BeginFn = UINT(WINAPI *)(UINT);
    const auto begin = mm ? reinterpret_cast<BeginFn>(reinterpret_cast<void *>(GetProcAddress(mm, "timeBeginPeriod"))) : nullptr;
    const bool timer = begin && begin(1) == 0;
    PROCESS_POWER_THROTTLING_STATE st {};
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4u /* IGNORE_TIMER_RESOLUTION，Windows 11 才有 */;
    st.StateMask = 0;
    bool honored = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st) != 0;
    if (!honored) {
      st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;  // Windows 10 不認得上面那個旗標，也不需要
      SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
    }
    return timer ? (honored ? "1 ms, always honored" : "1 ms") : (honored ? "timeBeginPeriod failed, throttling off" : "unchanged");
  }

  /// §NVAPI-PIN（2026-12-16）：遊戲跑在 DXVK 上時行程裡沒有原生 D3D11 裝置，NVIDIA 的 D3D11 驅動（nvwgf2umx.dll）沒有人留著。
  /// Unreal 每幀呼叫好幾次 NVAPI，NVAPI 每次都把它整個載入、用完卸載，一次約 16 ms：Moss、GRIP、Assetto Corsa Competizione
  /// 因此只剩 20～33 fps、兩張卡都閒著（堆疊取樣 12 次有 5 次停在載入它）。第一次看到它被載入就釘住，之後的載入只是參照加一。
  /// 沒有用 NVAPI 的遊戲不會載入它：找 limit_ms 就放棄。在自己的執行緒呼叫；釘住回 true。
  inline bool pin_module_when_loaded(const wchar_t *name, uint32_t limit_ms) {
    const ULONGLONG end = GetTickCount64() + limit_ms;
    while (GetTickCount64() < end) {
      HMODULE h = nullptr;
      if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, name, &h) && h) return true;
      Sleep(2);
    }
    return false;
  }

  /// 對應 Linux 的 -z nodelete：OpenXR loader 在 xrDestroyInstance 會 FreeLibrary runtime，但 log 寫入執行緒、
  /// 停頓看門狗是 detached 執行緒，程式碼被卸載後它們一醒來就當掉。釘住包含 addr 的模組，到行程結束都不卸載。
  inline void pin_module(const void *addr) {
    HMODULE h = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(addr), &h);
  }

  // ---------------------------------------------------------------- 路徑式退路的目錄與共享檔

  /// %LOCALAPPDATA%\VipleStream\viple-vr（拿不到 LOCALAPPDATA 時用 %TEMP%\viple-vr）。對應 Linux 的 $XDG_RUNTIME_DIR/viple-vr。
  inline std::string runtime_dir() {
    std::wstring base = env_w(L"LOCALAPPDATA");
    if (!base.empty()) return narrow(base) + "\\VipleStream\\viple-vr";
    wchar_t tmp[MAX_PATH + 1];
    const DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
    std::string t = n ? narrow(std::wstring(tmp, n)) : std::string(".\\");
    if (!t.empty() && t.back() != '\\') t.push_back('\\');
    return t + "viple-vr";
  }

  inline std::string runtime_path(const char *name) {
    return runtime_dir() + "\\" + name;
  }

  /// 逐層建立（%LOCALAPPDATA%\VipleStream 可能還不存在）
  inline void ensure_dir(const std::string &dir) {
    const std::wstring w = widen(dir);
    for (size_t i = 3; i <= w.size(); i++) {
      if (i == w.size() || w[i] == L'\\' || w[i] == L'/') CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
    }
  }

  // create=true：可讀寫，不在就建、不到 bytes 就加大；create=false：唯讀，檔案不在或比 bytes 小就回 nullptr。
  // 跟 Linux 的差別：已經比 bytes 大的檔案不會被縮小（Windows 不能截斷別的行程正在對映的檔案）。
  inline void *map_shared_file(const std::string &path, size_t bytes, bool create) {
    const HANDLE f = CreateFileW(widen(path).c_str(), create ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz {};
    if (!GetFileSizeEx(f, &sz)) {
      CloseHandle(f);
      return nullptr;
    }
    if ((uint64_t) sz.QuadPart < bytes) {
      LARGE_INTEGER want;
      want.QuadPart = (LONGLONG) bytes;
      if (!create || !SetFilePointerEx(f, want, nullptr, FILE_BEGIN) || !SetEndOfFile(f)) {
        CloseHandle(f);
        return nullptr;
      }
    }
    const HANDLE m = CreateFileMappingW(f, nullptr, create ? PAGE_READWRITE : PAGE_READONLY, 0, (DWORD) bytes, nullptr);
    CloseHandle(f);
    if (!m) return nullptr;
    void *p = MapViewOfFile(m, create ? (FILE_MAP_READ | FILE_MAP_WRITE) : FILE_MAP_READ, 0, 0, bytes);
    CloseHandle(m);  // 對映還在就不會釋放
    return p;
  }

  /// Linux 檢查目錄是不是記憶體檔案系統；Windows 的檔案對映由快取管理員延後回寫、不會擋住寫入的執行緒，不檢查。
  inline std::string fs_writeback_warning(const std::string &) {
    return std::string();
  }

  // ---------------------------------------------------------------- log 的輸出
  // 遊戲行程的 stderr 在 Windows 通常沒有接到任何地方，所以同時寫一份到 runtime_dir()\viple_openxr.log
  // （開啟時超過 16 MB 就改名成 .old 再開新的）。兩邊都寫不出去就放棄，不影響呼叫端。

  struct LogSink {
    std::once_flag once;
    HANDLE err = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
  };

  inline LogSink &log_sink() {
    static LogSink *s = new LogSink;  // 故意不釋放：行程結束時寫入執行緒可能還在用
    return *s;
  }

  inline void log_sink_open(LogSink &s) {
    const HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE && GetFileType(e) != FILE_TYPE_UNKNOWN) s.err = e;
    const std::string dir = runtime_dir();
    ensure_dir(dir);
    const std::wstring path = widen(dir + "\\viple_openxr.log");
    WIN32_FILE_ATTRIBUTE_DATA fa {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (((uint64_t) fa.nFileSizeHigh << 32) | fa.nFileSizeLow) > (16ull << 20)) {
      MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    s.file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  }

  inline void log_write_handle(HANDLE h, const char *p, size_t n) {
    while (n) {
      DWORD w = 0;
      if (!WriteFile(h, p, (DWORD) (n > 65536 ? 65536 : n), &w, nullptr) || w == 0) return;
      p += w;
      n -= w;
    }
  }

  inline void log_write_all(const char *p, size_t n) {
    LogSink &s = log_sink();
    std::call_once(s.once, [&s] { log_sink_open(s); });
    if (s.err) log_write_handle(s.err, p, n);
    if (s.file != INVALID_HANDLE_VALUE) log_write_handle(s.file, p, n);
  }

  // ---------------------------------------------------------------- 停頓診斷（stall_log = 1）
  // Linux 從 /proc 看得到執行緒的狀態與卡在哪個系統呼叫；Windows 沒有對應的唯讀介面（要暫停執行緒才拿得到堆疊），
  // 這裡只報名稱與 CPU 時間（看得出它在跑還是在睡）。

  inline std::string wd_thread(int tid) {
    char out[256];
    const HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) tid);
    if (!t) {
      snprintf(out, sizeof(out), "tid=%d (OpenThread error %lu)", tid, (unsigned long) GetLastError());
      return out;
    }
    std::string name;
    using GetDescFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
    static const GetDescFn get_desc = [] {
      const HMODULE k = GetModuleHandleW(L"kernel32.dll");
      return k ? reinterpret_cast<GetDescFn>(reinterpret_cast<void *>(GetProcAddress(k, "GetThreadDescription"))) : nullptr;
    }();
    if (get_desc) {
      PWSTR d = nullptr;
      if (SUCCEEDED(get_desc(t, &d)) && d) {
        name = narrow(d);
        LocalFree(d);
      }
    }
    FILETIME c, e, k, u;
    unsigned long long kt = 0, ut = 0;
    if (GetThreadTimes(t, &c, &e, &k, &u)) {
      kt = (((unsigned long long) k.dwHighDateTime << 32) | k.dwLowDateTime) / 10000ull;
      ut = (((unsigned long long) u.dwHighDateTime << 32) | u.dwLowDateTime) / 10000ull;
    }
    CloseHandle(t);
    snprintf(out, sizeof(out), "tid=%d(%s) cpu_ms=%llu+%llu", tid, name.c_str(), ut, kt);
    return out;
  }

  inline std::string wd_running() {
    return "n/a on Windows";
  }

}  // namespace viple_xr::plat
