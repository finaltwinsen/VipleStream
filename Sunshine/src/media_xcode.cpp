/**
 * @file src/media_xcode.cpp
 * @brief VipleStream §MEDIA-XCODE（2026-12-18）：影片模式的即時轉檔。說明見 media_xcode.h。
 */
#include "media_xcode.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <iterator>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "logging.h"
#include "media_share.h"
#include "src/utf_utils.h"

#ifdef _WIN32
  #include "src/platform/windows/misc.h"
  #include "src/platform/windows/utf_utils.h"

  #include <windows.h>
  #include <userenv.h>
#else
  #include <cerrno>
  #include <fcntl.h>
  #include <signal.h>
  #include <sys/prctl.h>
  #include <sys/resource.h>
  #include <sys/syscall.h>
  #include <sys/wait.h>
  #include <unistd.h>

extern char **environ;
#endif

namespace fs = std::filesystem;
using namespace std::literals;

namespace media_xcode {

  namespace {
    using clock_t_ = std::chrono::steady_clock;

    constexpr int k_exit_unknown = INT_MIN;  // 拿不到結束碼（Linux：proc_t 的 waitpid(-1) 先收走了）
    constexpr std::size_t k_read_chunk = 256 * 1024;
    constexpr auto k_probe_timeout = 15s;  // 單一編碼器探測
    constexpr auto k_input_timeout = 20s;  // 讀檔案資訊
    constexpr auto k_retry_after = 60s;  // 沒有登入的使用者時多久再探測一次
    constexpr int k_max_attempts = 4;  // 編碼器 × 硬體／軟體解碼，最多試幾次
    constexpr auto k_awake_every = 60s;  // 轉檔期間多久提醒一次「不要睡」

    std::atomic<bool> g_stopping {false};

    std::string utf8(const fs::path &p) {
#ifdef _WIN32
      return utf_utils::to_utf8(p.wstring());
#else
      return p.string();
#endif
    }

    /// stderr 的一行摘要：不印檔名或路徑（換成 <file>），只留可見字元，最多 300 字。
    /// SVT-AV1 不管 -loglevel，一開始一定在 stderr 印一段設定（"Svt[info]: …"），那些不算錯誤訊息，先拿掉
    /// path 是原本的路徑（Windows 的命令列會帶真實路徑），input 是這次真正交給子行程的輸入字串
    /// （Linux 是 /proc/self/fd/3），兩個都要遮掉，不能從 stderr 漏回 log。
    std::string summarize(std::string text, const std::string &path, const std::string &input = {}) {
      {
        std::string kept;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);) {
          if (line.rfind("Svt[info]", 0) != 0) {
            kept += line;
            kept += '\n';
          }
        }
        text = std::move(kept);
      }
      auto scrub = [&text](const std::string &needle) {
        if (needle.empty()) {
          return;
        }
        for (std::size_t pos; (pos = text.find(needle)) != std::string::npos;) {
          text.replace(pos, needle.size(), "<file>");
        }
      };
      scrub(path);
      scrub(input);
      std::string r;
      for (const char c : text) {
        if (c == '\n' || c == '\r') {
          if (!r.empty() && r.back() != '|') {
            r += " | ";
          }
        } else if (static_cast<unsigned char>(c) >= 0x20) {
          r += c;
        }
      }
      while (!r.empty() && (r.back() == ' ' || r.back() == '|')) {
        r.pop_back();
      }
      if (r.size() > 300) {
        r = "..." + r.substr(r.size() - 300);
      }
      return r;
    }

    // ── 子行程 ──

    class child_t {
    public:
      child_t() = default;
      child_t(const child_t &) = delete;
      child_t &operator=(const child_t &) = delete;

      ~child_t() {
        kill();
        int code;
        wait_exit(5000, &code);
        if (err_thread_.joinable()) {
          err_thread_.join();
        }
        close_all();
      }

      /// keep_head：stderr 留開頭（讀檔案資訊）還是結尾（錯誤訊息）
      /// inherit_fd（POSIX）：已驗證檔案的獨立 fd，會映到子行程的 3（Windows 沒有這個做法，忽略）
      bool start(const fs::path &exe, const std::vector<std::string> &args, bool keep_head, std::string *err, int inherit_fd = -1) {
        keep_head_ = keep_head;
        if (!spawn(exe, args, err, inherit_fd)) {
          return false;
        }
        err_thread_ = std::thread([this]() {
          char buf[4096];
          for (;;) {
            const long n = read_fd(err_fd(), buf, sizeof(buf));
            if (n <= 0) {
              break;
            }
            std::lock_guard lk(err_mtx_);
            if (keep_head_) {
              if (err_buf_.size() < 256 * 1024) {
                err_buf_.append(buf, static_cast<std::size_t>(n));
              }
            } else {
              err_buf_.append(buf, static_cast<std::size_t>(n));
              if (err_buf_.size() > 8192) {
                err_buf_.erase(0, err_buf_.size() - 4096);
              }
            }
          }
        });
        return true;
      }

      /// 讀 stdout：>0 是位元組數，0＝結束，<0＝錯誤
      long read_out(char *buf, std::size_t n) {
        return read_fd(out_fd(), buf, n);
      }

      std::string err_text() {
        if (err_thread_.joinable()) {
          err_thread_.join();  // 行程結束後 stderr 也會結束
        }
        std::lock_guard lk(err_mtx_);
        return err_buf_;
      }

#ifdef _WIN32
      void kill() {
        std::lock_guard lk(kill_mtx_);
        if (job_) {
          TerminateJobObject(job_, 1);
        } else if (process_) {
          TerminateProcess(process_, 1);
        }
      }

      /// 等結束最多 ms 毫秒；結束了回 true，*code 是結束碼
      bool wait_exit(int ms, int *code) {
        if (!process_) {
          *code = k_exit_unknown;
          return true;
        }
        if (WaitForSingleObject(process_, static_cast<DWORD>(ms)) != WAIT_OBJECT_0) {
          return false;
        }
        DWORD c = 0;
        *code = GetExitCodeProcess(process_, &c) ? static_cast<int>(c) : k_exit_unknown;
        return true;
      }

    private:
      HANDLE process_ = nullptr;
      HANDLE job_ = nullptr;
      HANDLE out_r_ = nullptr;
      HANDLE err_r_ = nullptr;

      HANDLE out_fd() const {
        return out_r_;
      }

      HANDLE err_fd() const {
        return err_r_;
      }

      static long read_fd(HANDLE h, char *buf, std::size_t n) {
        DWORD got = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(std::min<std::size_t>(n, 1u << 30)), &got, nullptr)) {
          return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
        }
        return static_cast<long>(got);
      }

      void close_all() {
        for (HANDLE *h : {&process_, &job_, &out_r_, &err_r_}) {
          if (*h) {
            CloseHandle(*h);
            *h = nullptr;
          }
        }
      }

      bool spawn(const fs::path &exe, const std::vector<std::string> &args, std::string *err, int inherit_fd) {
        (void) inherit_fd;
        HANDLE token = nullptr;
        const bool as_user = platf::is_running_as_system();
        if (as_user) {
          // server 是 SYSTEM：用目前登入的使用者（不提升）跑，分享資料夾裡別人放的檔案不能用 SYSTEM 權限解析
          token = platf::retrieve_users_token(false);
          if (!token) {
            *err = "no signed-in user to run the transcoder as";
            return false;
          }
        }
        HANDLE out_w = nullptr, err_w = nullptr, nul = nullptr;
        LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
        void *env = nullptr;
        const auto cleanup = [&]() {
          for (HANDLE h : {out_w, err_w, nul, token}) {
            if (h && h != INVALID_HANDLE_VALUE) {
              CloseHandle(h);
            }
          }
          if (attrs) {
            DeleteProcThreadAttributeList(attrs);
            HeapFree(GetProcessHeap(), 0, attrs);
          }
          if (env) {
            DestroyEnvironmentBlock(env);
          }
        };
        SECURITY_ATTRIBUTES sa {sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&out_r_, &out_w, &sa, 1 << 20) || !CreatePipe(&err_r_, &err_w, &sa, 64 * 1024)) {
          *err = "CreatePipe failed (" + std::to_string(GetLastError()) + ")";
          cleanup();
          return false;
        }
        SetHandleInformation(out_r_, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(err_r_, HANDLE_FLAG_INHERIT, 0);
        nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        if (nul == INVALID_HANDLE_VALUE) {
          nul = nullptr;
          *err = "open NUL failed";
          cleanup();
          return false;
        }
        // 只讓子行程繼承這三個控制代碼（server 是 SYSTEM，其他控制代碼不可以漏給使用者身分的行程）
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
        if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &size)) {
          if (attrs) {
            HeapFree(GetProcessHeap(), 0, attrs);
            attrs = nullptr;
          }
          *err = "attribute list failed";
          cleanup();
          return false;
        }
        HANDLE inherit[3] = {nul, out_w, err_w};
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr)) {
          *err = "handle list failed";
          cleanup();
          return false;
        }
        STARTUPINFOEXW si {};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nul;
        si.StartupInfo.hStdOutput = out_w;
        si.StartupInfo.hStdError = err_w;
        si.lpAttributeList = attrs;
        std::wstring cmd = utf_utils::from_utf8(logic::windows_cmdline(utf8(exe), args));
        const std::wstring app = exe.wstring();
        const std::wstring dir = exe.parent_path().wstring();
        const DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS;
        PROCESS_INFORMATION pi {};
        BOOL ok = FALSE;
        if (as_user) {
          if (!CreateEnvironmentBlock(&env, token, FALSE)) {
            env = nullptr;
          }
          const auto ec = platf::impersonate_current_user(token, [&]() {
            ok = CreateProcessAsUserW(token, app.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, env, dir.c_str(), &si.StartupInfo, &pi);
          });
          if (ec) {
            ok = FALSE;
          }
        } else {
          ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.c_str(), &si.StartupInfo, &pi);
        }
        if (!ok) {
          *err = "CreateProcess failed (" + std::to_string(GetLastError()) + ")";
          cleanup();
          return false;
        }
        process_ = pi.hProcess;
        // 放進 job：server 結束（包含當掉）時 job 控制代碼關閉，轉檔器跟著結束
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof(li)) || !AssignProcessToJobObject(job_, process_)) {
          *err = "job object failed (" + std::to_string(GetLastError()) + ")";
          TerminateProcess(process_, 1);
          CloseHandle(pi.hThread);
          cleanup();
          return false;
        }
        // GPU 排程也低於串流（server 自己是 HIGH／REALTIME）
        using set_prio_t = LONG(WINAPI *)(HANDLE, int);
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) {
          gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (gdi) {
          if (auto fn = reinterpret_cast<set_prio_t>(reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")))) {
            fn(process_, 1 /* D3DKMT_SCHEDULINGPRIORITYCLASS_BELOW_NORMAL */);
          }
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        cleanup();  // 子行程那一端的控制代碼與 token 都可以關了
        return true;
      }

#else
      void kill() {
        std::lock_guard lk(kill_mtx_);
        if (pid_ > 0 && !reaped_) {
          ::kill(-pid_, SIGKILL);  // 自己的行程群組
          ::kill(pid_, SIGKILL);
        }
      }

      bool wait_exit(int ms, int *code) {
        if (pid_ <= 0 || reaped_) {
          *code = code_;
          return true;
        }
        const auto deadline = clock_t_::now() + std::chrono::milliseconds(ms);
        for (;;) {
          int st = 0;
          const pid_t w = ::waitpid(pid_, &st, WNOHANG);
          if (w == pid_) {
            reaped_ = true;
            code_ = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
            *code = code_;
            return true;
          }
          if (w < 0 && errno != EINTR) {
            // ECHILD：別的 waitpid(-1) 先收走了，拿不到結束碼
            reaped_ = true;
            code_ = k_exit_unknown;
            *code = code_;
            return true;
          }
          if (clock_t_::now() >= deadline) {
            return false;
          }
          std::this_thread::sleep_for(20ms);
        }
      }

    private:
      pid_t pid_ = -1;
      bool reaped_ = false;
      int code_ = k_exit_unknown;
      int out_r_ = -1;
      int err_r_ = -1;

      int out_fd() const {
        return out_r_;
      }

      int err_fd() const {
        return err_r_;
      }

      static long read_fd(int fd, char *buf, std::size_t n) {
        for (;;) {
          const ssize_t r = ::read(fd, buf, n);
          if (r < 0 && errno == EINTR) {
            continue;
          }
          return static_cast<long>(r);
        }
      }

      void close_all() {
        for (int *fd : {&out_r_, &err_r_}) {
          if (*fd >= 0) {
            ::close(*fd);
            *fd = -1;
          }
        }
      }

      bool spawn(const fs::path &exe, const std::vector<std::string> &args, std::string *err, int inherit_fd) {
        int out[2], er[2];
        if (::pipe2(out, O_CLOEXEC) != 0) {
          *err = std::string("pipe: ") + std::strerror(errno);
          return false;
        }
        if (::pipe2(er, O_CLOEXEC) != 0) {
          *err = std::string("pipe: ") + std::strerror(errno);
          ::close(out[0]);
          ::close(out[1]);
          return false;
        }
        std::vector<std::string> argv_s;
        argv_s.push_back(exe.string());
        argv_s.insert(argv_s.end(), args.begin(), args.end());
        std::vector<char *> argv;
        for (auto &a : argv_s) {
          argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        const std::string path = exe.string();
        const pid_t pid = ::fork();
        if (pid < 0) {
          *err = std::string("fork: ") + std::strerror(errno);
          for (int fd : {out[0], out[1], er[0], er[1]}) {
            ::close(fd);
          }
          return false;
        }
        if (pid == 0) {
          // 子行程：fork 之後只用 async-signal-safe 的呼叫
          ::setpgid(0, 0);
          ::prctl(PR_SET_PDEATHSIG, SIGKILL);  // server 結束（包含當掉）時一起結束
          const int nul = ::open("/dev/null", O_RDONLY);
          if (nul >= 0) {
            ::dup2(nul, 0);
            if (nul > 2) {
              ::close(nul);
            }
          }
          ::dup2(out[1], 1);
          ::dup2(er[1], 2);
          // 只留 stdin/stdout/stderr 與這次的輸入 fd（映到 3）；server 的 socket 與其他檔案都不留給子行程
          if (inherit_fd >= 0) {
            if (inherit_fd != 3) {
              if (::dup2(inherit_fd, 3) < 0) {
                ::_exit(127);
              }
            } else {
              // dup2(3, 3) 不會清 FD_CLOEXEC，自己清掉才活得過 exec
              const int flags = ::fcntl(3, F_GETFD);
              if (flags < 0 || ::fcntl(3, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
                ::_exit(127);
              }
            }
            if (::syscall(SYS_close_range, 4u, ~0u, 0u) != 0) {
              for (int fd = 4; fd < 65536; ++fd) {
                ::close(fd);
              }
            }
          } else if (::syscall(SYS_close_range, 3u, ~0u, 0u) != 0) {
            for (int fd = 3; fd < 65536; ++fd) {
              ::close(fd);
            }
          }
          // 優先權低於串流（server 可能是負的 nice；調高 nice 不需要權限）
          ::setpriority(PRIO_PROCESS, 0, 10);
          struct sigaction dfl {};
          dfl.sa_handler = SIG_DFL;
          for (int s : {SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
            ::sigaction(s, &dfl, nullptr);
          }
          sigset_t none;
          sigemptyset(&none);
          ::sigprocmask(SIG_SETMASK, &none, nullptr);
          ::execve(path.c_str(), argv.data(), environ);
          ::_exit(127);
        }
        ::close(out[1]);
        ::close(er[1]);
        pid_ = pid;
        out_r_ = out[0];
        err_r_ = er[0];
        return true;
      }
#endif

      std::mutex kill_mtx_;
      std::thread err_thread_;
      std::mutex err_mtx_;
      std::string err_buf_;
      bool keep_head_ = false;
    };

    struct run_result_t {
      bool started = false;
      bool timed_out = false;
      int code = k_exit_unknown;
      std::string err;  // 啟動失敗的原因，或 stderr
    };

    /// 跑到結束（stdout 丟掉），逾時或 server 要停止時結束它
    run_result_t run_to_end(const fs::path &exe, const std::vector<std::string> &args, std::chrono::milliseconds timeout, bool keep_head, int inherit_fd = -1) {
      run_result_t r;
      child_t c;
      if (!c.start(exe, args, keep_head, &r.err, inherit_fd)) {
        return r;
      }
      r.started = true;
      std::mutex m;
      std::condition_variable cv;
      bool finished = false;
      std::thread watchdog([&]() {
        std::unique_lock lk(m);
        const auto deadline = clock_t_::now() + timeout;
        while (!finished && clock_t_::now() < deadline && !g_stopping.load()) {
          cv.wait_for(lk, 200ms);
        }
        if (!finished) {
          r.timed_out = true;
          c.kill();
        }
      });
      char buf[4096];
      while (c.read_out(buf, sizeof(buf)) > 0) {
      }
      {
        std::lock_guard lk(m);
        finished = true;
      }
      cv.notify_all();
      watchdog.join();
      if (!c.wait_exit(5000, &r.code)) {
        c.kill();
        c.wait_exit(5000, &r.code);
      }
      r.err = c.err_text();
      return r;
    }

    // ── 轉檔器與探測 ──

    fs::path exe_dir() {
#ifdef _WIN32
      wchar_t buf[MAX_PATH * 4];
      const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
      if (n == 0 || n >= std::size(buf)) {
        return {};
      }
      return fs::path(std::wstring(buf, n)).parent_path();
#else
      std::error_code ec;
      const auto p = fs::read_symlink("/proc/self/exe", ec);
      return ec ? fs::path() : p.parent_path();
#endif
    }

    struct binary_t {
      fs::path path;
      bool system = false;  // Linux 系統的 ffmpeg
    };

    /// 候選的轉檔器，照優先順序：隨附的 viple-ffmpeg，再來（只有 Linux）系統的 ffmpeg
    std::vector<binary_t> binary_candidates() {
      std::vector<binary_t> v;
      const auto dir = exe_dir();
      std::error_code ec;
#ifdef _WIN32
      if (!dir.empty()) {
        for (const auto &p : {dir / "media" / "viple-ffmpeg.exe", dir / "viple-ffmpeg.exe"}) {
          if (fs::is_regular_file(p, ec)) {
            v.push_back({p, false});
          }
        }
      }
#else
      if (!dir.empty()) {
        for (const auto &p : {dir / "media" / "viple-ffmpeg", dir / ".." / "lib" / "viplestream" / "media" / "viple-ffmpeg", dir / ".." / "lib" / "media" / "viple-ffmpeg"}) {
          if (fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) {
            v.push_back({fs::weakly_canonical(p, ec), false});
          }
        }
      }
      // 系統的 ffmpeg 只從固定的系統路徑找（不照 PATH：PATH 裡可能有使用者可寫的資料夾）
      for (const char *p : {"/usr/bin/ffmpeg", "/usr/local/bin/ffmpeg"}) {
        if (::access(p, X_OK) == 0) {
          v.push_back({fs::path(p), true});
          break;
        }
      }
#endif
      return v;
    }

    struct probe_state_t {
      std::mutex m;
      bool running = false;
      bool done = false;  // 至少完成過一次（不論結果）
      bool retry = false;  // 因為暫時的原因（沒有登入的使用者）失敗，要再試
      clock_t_::time_point last {};
      binary_t binary;
      logic::caps_t caps;
      std::string list;  // <Transcode>
      std::thread thread;
    };

    probe_state_t &probe_state() {
      static probe_state_t s;
      return s;
    }

#ifdef _WIN32
    constexpr bool k_windows = true;
#else
    constexpr bool k_windows = false;
#endif

    /// 某個轉檔器能用的編碼器。*transient＝因為暫時的原因（沒有登入的使用者）完全跑不起來
    logic::caps_t probe_binary(const binary_t &b, bool *transient) {
      logic::caps_t caps;
      *transient = false;
#ifndef _WIN32
      // VAAPI：找第一個能編碼的 render node（NVIDIA 那張通常沒有 VAAPI 編碼）
      std::vector<std::string> nodes;
      for (int i = 128; i < 136; i++) {
        const auto p = "/dev/dri/renderD" + std::to_string(i);
        if (::access(p.c_str(), R_OK | W_OK) == 0) {
          nodes.push_back(p);
        }
      }
#endif
      for (const auto &e : logic::all_candidates(k_windows)) {
        if (g_stopping.load()) {
          break;
        }
        if (e.family == logic::family_e::vaapi) {
#ifndef _WIN32
          const std::vector<std::string> tries = caps.vaapi_device.empty() ? nodes : std::vector<std::string> {caps.vaapi_device};
          for (const auto &node : tries) {
            const auto r = run_to_end(b.path, logic::probe_encoder_args(e, node), k_probe_timeout, false);
            if (r.started && !r.timed_out && r.code == 0) {
              caps.encoders.push_back(e.name);
              caps.vaapi_device = node;
              break;
            }
          }
#endif
          continue;
        }
        const auto r = run_to_end(b.path, logic::probe_encoder_args(e, {}), k_probe_timeout, false);
        if (!r.started) {
          *transient = true;
          BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] probe: cannot run transcoder: "sv << r.err;
          return {};
        }
        if (!r.timed_out && r.code == 0) {
          caps.encoders.push_back(e.name);
        } else {
          BOOST_LOG(debug) << "[VIPLE-MEDIA-XCODE] probe: "sv << e.name << " unavailable (code="sv << r.code
                           << (r.timed_out ? " timeout"s : ""s) << "): "sv << summarize(r.err, {});
        }
      }
      return caps;
    }

    void probe_main() {
      const auto t0 = clock_t_::now();
      binary_t chosen;
      logic::caps_t caps;
      bool transient = false;
      const auto cands = binary_candidates();
      for (const auto &b : cands) {
        bool t = false;
        auto c = probe_binary(b, &t);
        transient = transient || t;
        if (!c.encoders.empty()) {
          chosen = b;
          caps = std::move(c);
          break;
        }
      }
      const auto list = logic::transcode_list(k_windows, caps);
      std::string encs;
      for (const auto &e : caps.encoders) {
        encs += (encs.empty() ? "" : ",") + e;
      }
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
      if (cands.empty()) {
        BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] probe: no transcoder installed; transcoding disabled"sv;
      } else if (list.empty()) {
        BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] probe: no usable encoder"sv << (transient ? " (will retry when a user is signed in)"sv : ""sv)
                        << " in "sv << ms << " ms"sv;
      } else {
        BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] probe: binary="sv << (chosen.system ? "system"sv : "bundled"sv)
                        << " encoders="sv << encs << (caps.vaapi_device.empty() ? ""s : " vaapi="s + caps.vaapi_device)
                        << " transcode="sv << list << " in "sv << ms << " ms"sv;
      }
      auto &s = probe_state();
      std::lock_guard lk(s.m);
      s.binary = chosen;
      s.caps = caps;
      s.list = list;
      s.done = true;
      s.retry = list.empty() && transient;
      s.last = clock_t_::now();
      s.running = false;
    }

    void launch_probe_locked(probe_state_t &s) {
      if (s.running || g_stopping.load()) {
        return;
      }
      if (s.thread.joinable()) {
        s.thread.join();  // 上一次已經結束（running=false）
      }
      s.running = true;
      try {
        s.thread = std::thread(probe_main);
      } catch (const std::exception &e) {
        s.running = false;
        BOOST_LOG(warning) << "[VIPLE-MEDIA-XCODE] probe thread failed: "sv << utf_utils::acp_to_utf8(e.what());
      }
    }

    // ── 轉檔場次 ──

    struct session_t {
      std::string uuid;
      std::atomic<bool> stop {false};
      std::atomic<bool> done {false};
      std::mutex m;
      std::condition_variable done_cv;  // done 變成 true（m 保護）
      std::string stop_reason;
      child_t *child = nullptr;  // 正在跑的子行程（m 保護）
      writer_t *writer = nullptr;
      std::thread thread;

      void request_stop(const std::string &reason) {
        std::lock_guard lk(m);
        if (!stop.exchange(true)) {
          stop_reason = reason;
        }
        if (child) {
          child->kill();
        }
        if (writer) {
          writer->abort();  // client 不讀時 write 正卡在等送出
        }
      }
    };

    struct registry_t {
      std::mutex m;
      std::vector<std::shared_ptr<session_t>> sessions;
    };

    registry_t &registry() {
      static registry_t r;
      return r;
    }

    /// 已經結束的場次：join 掉並移出清單（呼叫端持有 registry 的鎖）
    void reap_locked(registry_t &r) {
      for (auto it = r.sessions.begin(); it != r.sessions.end();) {
        if ((*it)->done.load()) {
          if ((*it)->thread.joinable()) {
            (*it)->thread.join();
          }
          it = r.sessions.erase(it);
        } else {
          ++it;
        }
      }
    }

    class child_slot_t {
    public:
      child_slot_t(session_t &s, child_t *c):
          s_(s) {
        std::lock_guard lk(s_.m);
        s_.child = c;
      }

      ~child_slot_t() {
        std::lock_guard lk(s_.m);
        s_.child = nullptr;
      }

    private:
      session_t &s_;
    };

    /// 探測結果的快取（跨場次共用）
    struct input_cache_state_t {
      std::mutex m;
      logic::input_cache_t cache;
    };

    input_cache_state_t &input_cache() {
      static input_cache_state_t s;
      return s;
    }

    std::int64_t steady_seconds() {
      return std::chrono::duration_cast<std::chrono::seconds>(clock_t_::now().time_since_epoch()).count();
    }

    void session_main(std::shared_ptr<session_t> s, std::shared_ptr<session_t> previous, media_share::file_t file, logic::request_t req, std::unique_ptr<writer_t> writer, binary_t bin, logic::caps_t caps) {
      const auto t0 = clock_t_::now();
      const auto path_u8 = utf8(file.path);
      const auto tag = logic::path_tag(path_u8);
      std::string reason = "failed";
      std::uint64_t bytes = 0;
      std::string encoder_name = "-";
      long long first_ms = -1;  // 受理到轉檔器吐出第一段資料；跳轉時 client 多半就在等這個
      {
        std::lock_guard lk(s->m);
        s->writer = writer.get();
      }
      // 同一台 client 的上一條：先等它的子行程結束（已經叫它停了），同一台不會同時有兩個轉檔器
      if (previous) {
        std::unique_lock lk(previous->m);
        previous->done_cv.wait_for(lk, 5s, [&]() {
          return previous->done.load();
        });
      }
      do {
        if (s->stop.load()) {
          reason = s->stop_reason;
          break;
        }
        // 讀檔案資訊：挑串流、知道片長（起點不超過片尾）。輸入由已驗證的 handle 產生（Linux：/proc/self/fd/3；
        // Windows：handle 的真實路徑，file 的 handle 與上層目錄都還開著且不允許刪除／改名）。
        logic::probe_t src_info;  // 不能叫 info：會蓋掉 BOOST_LOG(info) 的 logger
        const logic::input_cache_t::key_t cache_key {path_u8, file.size, file.mtime};
        bool cached = false;
        bool skip_hw = false;
        {
          auto &ic = input_cache();
          std::lock_guard lk(ic.m);
          cached = ic.cache.get(cache_key, steady_seconds(), &src_info, &skip_hw);
        }
        if (!cached) {
          media_share::external_source_t src;
          std::string src_err;
          if (!media_share::make_external_source(file, &src, &src_err)) {
            writer->fail(500, "cannot read file");
            reason = "cannot prepare input: " + src_err;
            break;
          }
          const auto r = run_to_end(bin.path, logic::probe_input_args(src.input), k_input_timeout, true, src.fd);
          if (!r.started) {
            writer->fail(503, r.err);
            reason = "cannot start transcoder: " + r.err;
            break;
          }
          src_info = logic::parse_probe(r.err);
          if (src_info.streams.empty()) {
            writer->fail(500, "unreadable file");
            reason = "unreadable file: " + summarize(r.err, path_u8, src.input);
            break;
          }
          auto &ic = input_cache();
          std::lock_guard lk(ic.m);
          ic.cache.put(cache_key, src_info);
        }
        const auto sel = logic::select_streams(src_info);
        if (sel.video < 0) {
          writer->fail(500, "no video stream");
          reason = "no video stream";
          break;
        }
        const double start = logic::clamp_start(req.start, src_info.duration);
        const auto encoders = logic::usable(req.codec, k_windows, caps);
        const auto video = std::find_if(src_info.streams.begin(), src_info.streams.end(), [&](const logic::stream_t &x) {
          return x.index == sel.video;
        });
        const logic::stream_t *src_video = video == src_info.streams.end() ? nullptr : &*video;
        const int source_depth = src_video ? logic::nvdec_gpu_depth(*src_video, true) : 0;
        BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] start file="sv << tag << " start="sv << logic::format_seconds(start)
                        << " kbps="sv << req.kbps << " height="sv << req.height << " codec="sv << req.codec
                        << " encoder="sv << (encoders.empty() ? "-"s : encoders.front().name)
                        << " source="sv << (src_video ? src_video->codec + '/' + src_video->pix_fmt : "-"s) << (cached ? " (known)"sv : ""sv)
                        << " binary="sv << (bin.system ? "system"sv : "bundled"sv) << " uuid="sv << s->uuid;

        std::vector<char> buf(k_read_chunk);
        bool began = false;
        int attempts = 0;
        std::string last_err = "no encoder";
        for (const auto &enc : encoders) {
          bool hw_failed = false;
          for (const auto decode : {logic::pick_decode(enc, src_video, caps), logic::decode_e::software}) {
            if (began || s->stop.load() || attempts >= k_max_attempts) {
              break;
            }
            const bool hw = decode != logic::decode_e::software;
            if (hw && skip_hw) {
              continue;
            }
            attempts++;
            media_share::external_source_t src;
            std::string src_err;
            if (!media_share::make_external_source(file, &src, &src_err)) {
              last_err = src_err;
              continue;
            }
            logic::transcode_opts_t o;
            o.path = src.input;
            o.start = start;
            o.kbps = req.kbps;
            o.height = req.height;
            o.encoder = enc;
            o.decode = decode;
            o.source_depth = source_depth;
            o.vaapi_device = caps.vaapi_device;
            child_t c;
            std::string err;
            if (!c.start(bin.path, logic::build_transcode_args(o, sel), false, &err, src.fd)) {
              last_err = err;
              continue;
            }
            src.close_fd();  // 子行程已經有自己的 copy；server 這邊不用再留
            child_slot_t slot(*s, &c);
            if (s->stop.load()) {
              c.kill();  // 停止要求在掛上 slot 之前到：自己收
            }
            long n = c.read_out(buf.data(), buf.size());
            if (n <= 0) {
              int code = k_exit_unknown;
              if (!c.wait_exit(5000, &code)) {
                c.kill();
              }
              last_err = summarize(c.err_text(), path_u8, src.input);
              BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] attempt failed file="sv << tag << " encoder="sv << enc.name
                              << " decode="sv << logic::decode_name(decode) << " code="sv << code << ": "sv << last_err;
              hw_failed = hw_failed || hw;
              continue;
            }
            began = true;
            first_ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count();
            encoder_name = enc.name + '+' + logic::decode_name(decode);
            if (hw_failed) {
              auto &ic = input_cache();
              std::lock_guard lk(ic.m);
              ic.cache.hw_failed(cache_key, steady_seconds());
            }
            writer->begin(start);
            auto last_awake = clock_t_::now();
            media_share::keep_awake();
            for (;;) {
              if (!writer->write(buf.data(), static_cast<std::size_t>(n))) {
                reason = s->stop.load() ? s->stop_reason : writer->error();
                break;
              }
              bytes += static_cast<std::uint64_t>(n);
              if (clock_t_::now() - last_awake > k_awake_every) {
                media_share::keep_awake();  // §MEDIA-AWAKE：看影片期間沒有別的請求，主機不能睡
                last_awake = clock_t_::now();
              }
              n = c.read_out(buf.data(), buf.size());
              if (n <= 0) {
                if (s->stop.load()) {
                  reason = s->stop_reason;
                  break;
                }
                int code = k_exit_unknown;
                if (!c.wait_exit(10000, &code)) {
                  c.kill();
                  c.wait_exit(5000, &code);
                }
                const auto tail = summarize(c.err_text(), path_u8, src.input);
                if (code == 0 || (code == k_exit_unknown && tail.empty())) {
                  writer->finish();
                  reason = "done";
                } else {
                  reason = "transcoder exited " + std::to_string(code) + ": " + tail;
                }
                break;
              }
            }
            c.kill();
          }
        }
        if (!began) {
          if (s->stop.load()) {
            reason = s->stop_reason;
          } else {
            {
              auto &ic = input_cache();
              std::lock_guard lk(ic.m);
              ic.cache.drop(cache_key);  // 可能是檔案換過而時間與大小剛好一樣：下次重新探測
            }
            writer->fail(503, "transcoder failed");
            reason = "all encoders failed: " + last_err;
          }
        }
      } while (false);
      {
        std::lock_guard lk(s->m);
        s->writer = nullptr;
      }
      writer.reset();  // 回應物件在這條執行緒放掉（shutdown 會等這裡）
      const auto secs = std::chrono::duration_cast<std::chrono::milliseconds>(clock_t_::now() - t0).count() / 1000.0;
      BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] end file="sv << tag << " reason="sv << reason << " bytes="sv << bytes
                      << " encoder="sv << encoder_name << " first_ms="sv << first_ms << " secs="sv << logic::format_seconds(secs);
      {
        std::lock_guard lk(s->m);
        s->done.store(true);
      }
      s->done_cv.notify_all();
    }
  }  // namespace

  void start_probe() {
    auto &s = probe_state();
    std::lock_guard lk(s.m);
    if (s.done || s.running) {
      return;
    }
    launch_probe_locked(s);
  }

  std::string capabilities() {
    auto &s = probe_state();
    std::lock_guard lk(s.m);
    if (!s.done) {
      launch_probe_locked(s);  // 啟動時沒跑（或還在跑）
    } else if (s.retry && clock_t_::now() - s.last > k_retry_after) {
      launch_probe_locked(s);
    }
    return s.list;
  }

  int start_stream(const std::string &client_uuid, media_share::file_t file, const logic::request_t &req, std::unique_ptr<writer_t> writer) {
    if (g_stopping.load() || !file.valid()) {
      return 503;
    }
    binary_t bin;
    logic::caps_t caps;
    {
      auto &ps = probe_state();
      std::lock_guard lk(ps.m);
      if (!ps.done) {
        launch_probe_locked(ps);
        return 503;
      }
      bin = ps.binary;
      caps = ps.caps;
    }
    if (bin.path.empty() || logic::usable(req.codec, k_windows, caps).empty()) {
      return 503;
    }
    auto &r = registry();
    std::lock_guard lk(r.m);
    reap_locked(r);
    std::vector<std::string> active;
    std::shared_ptr<session_t> previous;
    for (const auto &x : r.sessions) {
      if (!x->stop.load()) {
        active.push_back(x->uuid);
        if (x->uuid == client_uuid) {
          previous = x;
        }
      }
    }
    switch (logic::admit(active, client_uuid, k_max_sessions)) {
      case logic::admit_e::busy:
        BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] busy: "sv << active.size() << " sessions running"sv;
        return 409;
      case logic::admit_e::replace:
        previous->request_stop("replaced by a new request");
        break;
      case logic::admit_e::start:
        break;
    }
    auto s = std::make_shared<session_t>();
    s->uuid = client_uuid;
    try {
      s->thread = std::thread(session_main, s, previous, std::move(file), req, std::move(writer), bin, caps);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-MEDIA-XCODE] cannot start session thread: "sv << utf_utils::acp_to_utf8(e.what());
      return 503;
    }
    r.sessions.push_back(std::move(s));
    return 0;
  }

  void shutdown() {
    g_stopping.store(true);
    std::vector<std::shared_ptr<session_t>> all;
    {
      auto &r = registry();
      std::lock_guard lk(r.m);
      all = r.sessions;
    }
    for (auto &s : all) {
      s->request_stop("server stopping");
    }
    for (auto &s : all) {
      if (s->thread.joinable()) {
        s->thread.join();
      }
    }
    {
      auto &r = registry();
      std::lock_guard lk(r.m);
      r.sessions.clear();
    }
    auto &ps = probe_state();
    std::thread t;
    {
      std::lock_guard lk(ps.m);
      t = std::move(ps.thread);
    }
    if (t.joinable()) {
      t.join();  // 探測的子行程在 g_stopping 之後 200 ms 內會被結束
    }
  }

}  // namespace media_xcode
