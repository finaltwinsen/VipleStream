/**
 * @file tools/sunshinesvc.cpp
 * @brief Handles launching Sunshine.exe into user sessions as SYSTEM
 */
#define WIN32_LEAN_AND_MEAN
#include <format>
#include <string>
#include <Windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <WtsApi32.h>

// §LOGFIX-1215 LD-005：子行程結束記錄的格式（只用標準函式庫的標頭，跟 server 共用）
#include "../src/logdrop_exitkind.h"
// §REVIEW-1223 R9-L1：換檔記錄要不要還原的規則（一樣只用標準函式庫）
#include "../src/self_update_policy.h"

// PROC_THREAD_ATTRIBUTE_JOB_LIST is currently missing from MinGW headers
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
  #define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

SERVICE_STATUS_HANDLE service_status_handle;
SERVICE_STATUS service_status;
HANDLE stop_event;
HANDLE session_change_event;
// §LOGFIX-1215 LD-005：stop_event 是停服務還是系統關機前設的（寫進子行程結束記錄）
volatile LONG g_stop_is_shutdown = 0;

constexpr auto SERVICE_NAME = "SunshineService";

DWORD WINAPI HandlerEx(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID lpContext) {
  switch (dwControl) {
    case SERVICE_CONTROL_INTERROGATE:
      return NO_ERROR;

    case SERVICE_CONTROL_SESSIONCHANGE:
      // If a new session connects to the console, restart Sunshine
      // to allow it to spawn inside the new console session.
      if (dwEventType == WTS_CONSOLE_CONNECT) {
        SetEvent(session_change_event);
      }
      return NO_ERROR;

    case SERVICE_CONTROL_PRESHUTDOWN:
      // The system is shutting down
      InterlockedExchange(&g_stop_is_shutdown, 1);
      [[fallthrough]];
    case SERVICE_CONTROL_STOP:
      // Let SCM know we're stopping in up to 30 seconds
      service_status.dwCurrentState = SERVICE_STOP_PENDING;
      service_status.dwControlsAccepted = 0;
      service_status.dwWaitHint = 30 * 1000;
      SetServiceStatus(service_status_handle, &service_status);

      // Trigger ServiceMain() to start cleanup
      SetEvent(stop_event);
      return NO_ERROR;

    default:
      return ERROR_CALL_NOT_IMPLEMENTED;
  }
}

HANDLE CreateJobObjectForChildProcess() {
  HANDLE job_handle = CreateJobObjectW(nullptr, nullptr);
  if (!job_handle) {
    return nullptr;
  }

  JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limit_info = {};

  // Kill Sunshine.exe when the final job object handle is closed (which will happen if we terminate unexpectedly).
  // This ensures we don't leave an orphaned Sunshine.exe running with an inherited handle to our log file.
  job_limit_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;

  // Allow Sunshine.exe to use CREATE_BREAKAWAY_FROM_JOB when spawning processes to ensure they can to live beyond
  // the lifetime of SunshineSvc.exe. This avoids unexpected user data loss if we crash or are killed.
  job_limit_info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_BREAKAWAY_OK;

  if (!SetInformationJobObject(job_handle, JobObjectExtendedLimitInformation, &job_limit_info, sizeof(job_limit_info))) {
    CloseHandle(job_handle);
    return nullptr;
  }

  return job_handle;
}

LPPROC_THREAD_ATTRIBUTE_LIST AllocateProcThreadAttributeList(DWORD attribute_count) {
  SIZE_T size;
  InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &size);

  auto list = (LPPROC_THREAD_ATTRIBUTE_LIST) HeapAlloc(GetProcessHeap(), 0, size);
  if (list == nullptr) {
    return nullptr;
  }

  if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &size)) {
    HeapFree(GetProcessHeap(), 0, list);
    return nullptr;
  }

  return list;
}

static void FreeProcThreadAttributeList(LPPROC_THREAD_ATTRIBUTE_LIST list) {
  if (list == nullptr) {
    return;
  }
  DeleteProcThreadAttributeList(list);
  HeapFree(GetProcessHeap(), 0, list);
}

HANDLE DuplicateTokenForSession(DWORD console_session_id) {
  HANDLE current_token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &current_token)) {
    return nullptr;
  }

  // Duplicate our own LocalSystem token
  HANDLE new_token;
  if (!DuplicateTokenEx(current_token, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &new_token)) {
    CloseHandle(current_token);
    return nullptr;
  }

  CloseHandle(current_token);

  // Change the duplicated token to the console session ID
  if (!SetTokenInformation(new_token, TokenSessionId, &console_session_id, sizeof(console_session_id))) {
    CloseHandle(new_token);
    return nullptr;
  }

  return new_token;
}

// VipleStream §S1-02：安裝目錄（本 exe 在 <install>\tools\，main() 去掉兩層路徑後記在這裡）
static std::wstring g_install_dir;

// VipleStream §S1-02 [VIPLE-SEC]：viplestream-svc.log 的安全描述元。protected DACL 只有 SYSTEM 與
// Administrators（沒有 Users），與 server 端 src/platform/windows/config_acl.cpp 的 kSddlFull 相同。
constexpr auto LOG_FILE_SDDL = L"O:SYG:SYD:P(A;;FA;;;SY)(A;;FA;;;BA)";

// 把既有檔改名成 <name>.stale-<16 hex>，讓出原本的名字；失敗回 false
static bool MoveAsideStaleLogFile(const std::wstring &path) {
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  const auto stamp = (static_cast<unsigned long long>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
  const std::wstring stale = path + std::format(L".stale-{:016x}", stamp);
  return MoveFileExW(path.c_str(), stale.c_str(), 0) != FALSE;
}

// 在 CREATE_ALWAYS 之前處理「檔案已存在」的情況（CREATE_ALWAYS 會保留既有檔的 SD，傳入的 SD 只用在新檔）：
//   - owner 是 SYSTEM 或 Administrators → 就地套用 LOG_FILE_SDDL（冪等），沿用這個檔；
//   - owner 是別人、是 reparse point／目錄／有多個 hard link、或打不開 → 改名成 .stale-<hex> 讓出名字。
// 回 true 表示可以對 path 做 CREATE_ALWAYS。
static bool PrepareExistingLogFile(const std::wstring &path, PSECURITY_DESCRIPTOR sd) {
  HANDLE file = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC | WRITE_OWNER, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND) {
      return true;  // 新檔：CREATE_ALWAYS 會直接套用 SD
    }
    // 連 SYSTEM 都打不開（例如被人加了拒絕 ACE）：改名讓開（config 目錄的 FILE_DELETE_CHILD 仍允許）
    return MoveAsideStaleLogFile(path);
  }

  bool usable = false;
  BY_HANDLE_FILE_INFORMATION file_info {};
  if (GetFileInformationByHandle(file, &file_info) &&
      !(file_info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
      file_info.nNumberOfLinks == 1) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR current = nullptr;
    if (GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &current) == ERROR_SUCCESS) {
      usable = owner != nullptr && (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
      LocalFree(current);
    }
    if (usable) {
      PSID new_owner = nullptr;
      PSID new_group = nullptr;
      PACL new_dacl = nullptr;
      BOOL present = FALSE;
      BOOL defaulted = FALSE;
      usable = GetSecurityDescriptorOwner(sd, &new_owner, &defaulted) &&
               GetSecurityDescriptorGroup(sd, &new_group, &defaulted) &&
               GetSecurityDescriptorDacl(sd, &present, &new_dacl, &defaulted) && present &&
               SetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, new_owner, new_group, new_dacl, nullptr) == ERROR_SUCCESS;
    }
  }
  CloseHandle(file);

  return usable || MoveAsideStaleLogFile(path);
}

HANDLE OpenLogFileHandle() {
  // VipleStream §S1-02：以前寫在 %SystemRoot%\Temp\viplestream.log。那個目錄一般使用者可以建檔，
  // 可以先建一個同名檔並保留自己的 DACL（CREATE_ALWAYS 會沿用既有檔的 SD），之後就讀得到 server 的
  // 全部 stdout。改寫到 <install>\config\viplestream-svc.log（一般使用者在 config 目錄只有 RX），
  // 並以 LOG_FILE_SDDL 建立。
  // 不建立 config 目錄（它由安裝程式／server 建立）；任何一步失敗就把 stdout 接到 NUL，
  // 絕不退回 Temp。server 自己的 sunshine.log 不受影響。

  // The file handle must be inheritable for our child process to use it
  SECURITY_ATTRIBUTES security_attributes = {sizeof(security_attributes), nullptr, TRUE};

  HANDLE handle = INVALID_HANDLE_VALUE;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!g_install_dir.empty() && ConvertStringSecurityDescriptorToSecurityDescriptorW(LOG_FILE_SDDL, SDDL_REVISION_1, &sd, nullptr)) {
    const std::wstring config_dir = g_install_dir + L"\\config";
    const std::wstring log_file_name = config_dir + L"\\viplestream-svc.log";
    const DWORD dir_attrs = GetFileAttributesW(config_dir.c_str());
    if (dir_attrs != INVALID_FILE_ATTRIBUTES && (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) && PrepareExistingLogFile(log_file_name, sd)) {
      security_attributes.lpSecurityDescriptor = sd;
      // Overwrite the old log
      handle = CreateFileW(log_file_name.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security_attributes, CREATE_ALWAYS, 0, nullptr);
      security_attributes.lpSecurityDescriptor = nullptr;
    }
    LocalFree(sd);
  }

  if (handle == INVALID_HANDLE_VALUE) {
    handle = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security_attributes, OPEN_EXISTING, 0, nullptr);
  }
  return handle;
}

// §LOGFIX-1215 LD-005：server 在 main() 很前面就寫下「執行中」標記（phase=startup），Ctrl-C 的處理常式晚一段才註冊。
// 這之間我們要它停，它走預設處理直接結束；Ctrl-C 送不出去時我們更是立刻 TerminateProcess。兩種它都來不及改標記，
// 下次啟動就把那段啟動 log 當成當機上傳。所以每個子行程結束時在 <install>\config\logdrop_svc_exit 留一筆：
// pid、原因（stop／shutdown／session-change／self-exit）、怎麼結束（ctrl-c／helper-failed／timeout）、結束碼。
// 下一個 server 啟動時讀它、用 pid 對標記、讀完就刪（src/logdrop.cpp 的 mark_process_start）。
// 內容只有固定的幾個欄位，沒有機密；config 目錄一般使用者不能寫。寫不成就算了，server 會當成「沒有記錄」。
static void WriteChildExitRecord(DWORD pid, const char *reason, const char *how, bool has_code, DWORD code, ULONGLONG wait_ms) {
  if (g_install_dir.empty()) {
    return;
  }
  logdrop_exitkind::svc_record_t rec;
  rec.pid = pid;
  rec.reason = reason;
  rec.how = how;
  rec.has_code = has_code;
  rec.code = code;
  rec.wait_ms = static_cast<std::int64_t>(wait_ms);
  const std::string body = logdrop_exitkind::format_svc_record(rec);

  std::wstring path = g_install_dir + L"\\config\\";
  for (const char c : logdrop_exitkind::kSvcRecordFile) {
    path.push_back(static_cast<wchar_t>(c));
  }
  // 不跟著 reparse point 走；既有的東西不是單純的檔案（目錄、連結、多個 hard link）就不寫
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return;
  }
  BY_HANDLE_FILE_INFORMATION file_info {};
  if (GetFileInformationByHandle(file, &file_info) &&
      !(file_info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
      file_info.nNumberOfLinks == 1 &&
      SetEndOfFile(file)) {
    DWORD written = 0;
    WriteFile(file, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
  }
  CloseHandle(file);
}

bool RunTerminationHelper(HANDLE console_token, DWORD pid) {
  WCHAR module_path[MAX_PATH];
  GetModuleFileNameW(nullptr, module_path, _countof(module_path));
  std::wstring command;

  command += L'"';
  command += module_path;
  command += L'"';
  command += std::format(L" --terminate {}", pid);

  STARTUPINFOW startup_info = {};
  startup_info.cb = sizeof(startup_info);
  startup_info.lpDesktop = (LPWSTR) L"winsta0\\default";

  // Execute ourselves as a detached process in the user session with the --terminate argument.
  // This will allow us to attach to Sunshine's console and send it a Ctrl-C event.
  PROCESS_INFORMATION process_info;
  if (!CreateProcessAsUserW(console_token, module_path, (LPWSTR) command.c_str(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS, nullptr, nullptr, &startup_info, &process_info)) {
    return false;
  }

  // Wait for the termination helper to complete
  WaitForSingleObject(process_info.hProcess, INFINITE);

  // Check the exit status of the helper process
  // §REVIEW-1215 R033：GetExitCodeProcess 失敗時不可讀未初始化的 exit_code；預設非 0 當成 helper 失敗。
  DWORD exit_code = 1;
  const bool have_exit_code = GetExitCodeProcess(process_info.hProcess, &exit_code) != FALSE;

  // Cleanup handles
  CloseHandle(process_info.hProcess);
  CloseHandle(process_info.hThread);

  // If the helper process returned 0, it succeeded
  return have_exit_code && exit_code == 0;
}

// §REVIEW-1223 R9-L1：更新換檔到一半斷電或當機時，開機後可能缺檔、server 起不來，而還原的程式只在更新腳本裡。
// 更新腳本換檔前在 config\self_update.swap 記下每一步，並把自己複製到 config\update\recover.ps1（只有 Admin／SYSTEM 可寫）。
// 服務第一次開 server 之前看一次：記錄還在、沒有「不必還原」的標記、也沒有更新正在跑，就用那一份把舊檔搬回去。
// 記錄要到新版確認在服務之後才刪，所以確認期間、回滾途中斷電也會還原。
// 記錄的內容、哪些可以搬都由那支腳本判斷，這裡只決定要不要叫它。

// 小檔讀進來（最多 1 MB）；讀不到回空字串
static std::string ReadSmallFile(const std::wstring &path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return {};
  }
  std::string text;
  char buf[4096];
  DWORD got = 0;
  while (text.size() < 1024 * 1024 && ReadFile(file, buf, sizeof(buf), &got, nullptr) && got > 0) {
    text.append(buf, got);
  }
  CloseHandle(file);
  return text;
}

static void RecoverInterruptedUpdate() {
  if (g_install_dir.empty()) {
    return;
  }
  const std::wstring config_dir = g_install_dir + L"\\config";
  const std::string journal = ReadSmallFile(config_dir + L"\\self_update.swap");
  if (!self_update_policy::swap_record_needs_restore(journal)) {
    return;
  }
  // 更新腳本整段都握著這個檔（不共用）。打不開＝它還活著，不要插手。
  HANDLE lock = CreateFileW((config_dir + L"\\self_update.lock").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (lock == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) {
    return;
  }
  if (lock != INVALID_HANDLE_VALUE) {
    CloseHandle(lock);
  }
  const std::wstring script = config_dir + L"\\update\\recover.ps1";
  const DWORD attrs = GetFileAttributesW(script.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    return;
  }
  WCHAR system_dir[MAX_PATH];
  if (GetSystemDirectoryW(system_dir, _countof(system_dir)) == 0) {
    return;
  }
  const std::wstring shell = std::wstring(system_dir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
  std::wstring command = L"\"" + shell + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + script +
                         L"\" -InstallPath \"" + g_install_dir + L"\" -RecoverOnly";

  STARTUPINFOW startup_info = {};
  startup_info.cb = sizeof(startup_info);
  PROCESS_INFORMATION process_info = {};
  if (!CreateProcessW(shell.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, g_install_dir.c_str(), &startup_info, &process_info)) {
    return;
  }
  // 服務要停止時不等它，也不結束它：搬到一半被砍掉比讓它做完糟
  const HANDLE wait_objects[] = {stop_event, process_info.hProcess};
  WaitForMultipleObjects(_countof(wait_objects), wait_objects, FALSE, 5 * 60 * 1000);
  CloseHandle(process_info.hThread);
  CloseHandle(process_info.hProcess);
}

VOID WINAPI ServiceMain(DWORD dwArgc, LPTSTR *lpszArgv) {
  service_status_handle = RegisterServiceCtrlHandlerEx(SERVICE_NAME, HandlerEx, nullptr);
  if (service_status_handle == nullptr) {
    // Nothing we can really do here but terminate ourselves
    ExitProcess(GetLastError());
    return;
  }

  // Tell SCM we're starting
  service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  service_status.dwServiceSpecificExitCode = 0;
  service_status.dwWin32ExitCode = NO_ERROR;
  service_status.dwWaitHint = 0;
  service_status.dwControlsAccepted = 0;
  service_status.dwCheckPoint = 0;
  service_status.dwCurrentState = SERVICE_START_PENDING;
  SetServiceStatus(service_status_handle, &service_status);

  // Create a manual-reset stop event
  stop_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  if (stop_event == nullptr) {
    // Tell SCM we failed to start
    service_status.dwWin32ExitCode = GetLastError();
    service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(service_status_handle, &service_status);
    return;
  }

  // Create an auto-reset session change event
  session_change_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  if (session_change_event == nullptr) {
    // Tell SCM we failed to start
    service_status.dwWin32ExitCode = GetLastError();
    service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(service_status_handle, &service_status);
    return;
  }

  auto log_file_handle = OpenLogFileHandle();
  if (log_file_handle == INVALID_HANDLE_VALUE) {
    // Tell SCM we failed to start
    service_status.dwWin32ExitCode = GetLastError();
    service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(service_status_handle, &service_status);
    return;
  }

  // We can use a single STARTUPINFOEXW for all the processes that we launch
  STARTUPINFOEXW startup_info = {};
  startup_info.StartupInfo.cb = sizeof(startup_info);
  startup_info.StartupInfo.lpDesktop = (LPWSTR) L"winsta0\\default";
  startup_info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup_info.StartupInfo.hStdInput = nullptr;
  startup_info.StartupInfo.hStdOutput = log_file_handle;
  startup_info.StartupInfo.hStdError = log_file_handle;

  // Tell SCM we're running (and stoppable now)
  service_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
  service_status.dwCurrentState = SERVICE_RUNNING;
  SetServiceStatus(service_status_handle, &service_status);

  RecoverInterruptedUpdate();

  // Loop every 3 seconds until the stop event is set or Sunshine.exe is running
  while (WaitForSingleObject(stop_event, 3000) != WAIT_OBJECT_0) {
    auto console_session_id = WTSGetActiveConsoleSessionId();
    if (console_session_id == 0xFFFFFFFF) {
      // No console session yet
      continue;
    }

    auto console_token = DuplicateTokenForSession(console_session_id);
    if (console_token == nullptr) {
      continue;
    }

    // Job objects cannot span sessions, so we must create one for each process
    auto job_handle = CreateJobObjectForChildProcess();
    if (job_handle == nullptr) {
      CloseHandle(console_token);
      continue;
    }

    // §REVIEW-1215 R033：每輪重建 attribute list 並檢查 UpdateProcThreadAttribute 的回傳值，不依賴重複更新 JOB_LIST 的替換語意。
    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = AllocateProcThreadAttributeList(2);
    if (attr_list == nullptr) {
      CloseHandle(console_token);
      CloseHandle(job_handle);
      continue;
    }
    // Only allow Sunshine.exe to inherit the log file handle, not all inheritable handles
    const BOOL handle_list_ok = UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &log_file_handle, sizeof(log_file_handle), nullptr, nullptr);
    const BOOL job_list_ok = handle_list_ok && UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job_handle, sizeof(job_handle), nullptr, nullptr);
    if (!handle_list_ok || !job_list_ok) {
      FreeProcThreadAttributeList(attr_list);
      CloseHandle(console_token);
      CloseHandle(job_handle);
      continue;
    }
    startup_info.lpAttributeList = attr_list;

    // Start viplestream-server.exe inside our job object.
    // VipleStream rebrand v1.2.93: was L"Sunshine.exe".  This is a
    // critical literal — the service helper spawns the main host
    // binary by exact filename via CreateProcessAsUserW, and Windows
    // searches the caller's CWD (the install dir).  If this string
    // doesn't match the on-disk filename the service starts but the
    // host process never spawns and HTTP 47984/47989 won't bind.
    PROCESS_INFORMATION process_info;
    const BOOL created = CreateProcessAsUserW(console_token, L"viplestream-server.exe", nullptr, nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, (LPSTARTUPINFOW) &startup_info, &process_info);
    startup_info.lpAttributeList = nullptr;
    FreeProcThreadAttributeList(attr_list);
    if (!created) {
      CloseHandle(console_token);
      CloseHandle(job_handle);
      continue;
    }

    bool still_running = false;
    do {
      // Wait for the stop event to be set, Sunshine.exe to terminate, or the console session to change
      const HANDLE wait_objects[] = {stop_event, process_info.hProcess, session_change_event};
      const DWORD wait_result = WaitForMultipleObjects(_countof(wait_objects), wait_objects, FALSE, INFINITE);
      switch (wait_result) {
        case WAIT_OBJECT_0 + 2:
          if (WTSGetActiveConsoleSessionId() == console_session_id) {
            // The active console session didn't actually change. Let Sunshine keep running.
            still_running = true;
            continue;
          }
          // Fall-through to terminate Sunshine.exe and start it again.
        case WAIT_OBJECT_0:
          // The service is shutting down, so try to gracefully terminate Sunshine.exe.
          // If it doesn't terminate in 20 seconds, we will forcefully terminate it.
          {
            // §LOGFIX-1215 LD-005：行為不變（先 Ctrl-C、等 20 秒、不行就強制終止），只多留一筆記錄。
            const char *reason = wait_result == WAIT_OBJECT_0 + 2 ? "session-change" :
                                 (InterlockedCompareExchange(&g_stop_is_shutdown, 0, 0) ? "shutdown" : "stop");
            const char *how = "ctrl-c";
            const ULONGLONG stop_begin = GetTickCount64();
            if (!RunTerminationHelper(console_token, process_info.dwProcessId)) {
              how = "helper-failed";
              TerminateProcess(process_info.hProcess, ERROR_PROCESS_ABORTED);
            } else if (WaitForSingleObject(process_info.hProcess, 20000) != WAIT_OBJECT_0) {
              // If it won't terminate gracefully, kill it now
              how = "timeout";
              TerminateProcess(process_info.hProcess, ERROR_PROCESS_ABORTED);
            }
            // 結束碼只在它自己走完（ctrl-c）時有意義：0＝收尾完成，3＝啟動初期的暫時處理常式（標記已改成 stopping），0xC000013A＝連暫時處理常式都還沒掛上、走了預設的 Ctrl-C 處理
            DWORD stop_exit_code = 0;
            const bool has_code = how[0] == 'c' && GetExitCodeProcess(process_info.hProcess, &stop_exit_code) && stop_exit_code != STILL_ACTIVE;
            WriteChildExitRecord(process_info.dwProcessId, reason, how, has_code, stop_exit_code, GetTickCount64() - stop_begin);
          }
          still_running = false;
          break;

        case WAIT_OBJECT_0 + 1:
          {
            // Sunshine terminated itself.

            DWORD exit_code = 0;
            const bool have_exit_code = GetExitCodeProcess(process_info.hProcess, &exit_code) != FALSE;
            // §LOGFIX-1215 LD-005：沒人要它停、它自己結束（當掉、被別的程式終止、自己要求重啟）。留下結束碼。
            WriteChildExitRecord(process_info.dwProcessId, "self-exit", "", have_exit_code, exit_code, 0);
            if (have_exit_code && exit_code == ERROR_SHUTDOWN_IN_PROGRESS) {
              // Sunshine is asking for us to shut down, so gracefully stop ourselves.
              SetEvent(stop_event);
            } else if (have_exit_code && exit_code == 0x40010004) {
              // 登出或關機時被系統直接結束（DBG_TERMINATE_PROCESS）：那個工作階段正在收掉，馬上重開只會再被結束一次
              WaitForSingleObject(stop_event, 8000);
            }
            still_running = false;
            break;
          }

        default:
          // §REVIEW-1215 R033：WaitForMultipleObjects 失敗或回傳非預期值時視為停止，避免 still_running 未指派就被讀取。
          still_running = false;
          break;
      }
    } while (still_running);

    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    CloseHandle(console_token);
    CloseHandle(job_handle);
  }

  // Let SCM know we've stopped
  service_status.dwCurrentState = SERVICE_STOPPED;
  SetServiceStatus(service_status_handle, &service_status);
}

// This will run in a child process in the user session
int DoGracefulTermination(DWORD pid) {
  // Attach to Sunshine's console
  if (!AttachConsole(pid)) {
    return GetLastError();
  }

  // Disable our own Ctrl-C handling
  SetConsoleCtrlHandler(nullptr, TRUE);

  // Send a Ctrl-C event to Sunshine
  if (!GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0)) {
    return GetLastError();
  }

  return 0;
}

int main(int argc, char *argv[]) {
  static const SERVICE_TABLE_ENTRY service_table[] = {
    {(LPSTR) SERVICE_NAME, ServiceMain},
    {nullptr, nullptr}
  };

  // Check if this is a reinvocation of ourselves to send Ctrl-C to Sunshine.exe
  if (argc == 3 && strcmp(argv[1], "--terminate") == 0) {
    return DoGracefulTermination(atol(argv[2]));
  }

  // By default, services have their current directory set to %SYSTEMROOT%\System32.
  // We want to use the directory where Sunshine.exe is located instead of system32.
  // This requires stripping off 2 path components: the file name and the last folder
  WCHAR module_path[MAX_PATH];
  GetModuleFileNameW(nullptr, module_path, _countof(module_path));
  for (auto i = 0; i < 2; i++) {
    auto last_sep = wcsrchr(module_path, '\\');
    if (last_sep) {
      *last_sep = 0;
    }
  }
  SetCurrentDirectoryW(module_path);
  g_install_dir = module_path;  // VipleStream §S1-02：viplestream-svc.log 放在 <install>\config

  // Trigger our ServiceMain()
  return StartServiceCtrlDispatcher(service_table);
}
