/**
 * @file src/tailscale_path.cpp
 * @brief §TS-PATH：串流中若 Tailscale 路徑掉到中繼，重複 restun＋ping、久了再 rebind，嘗試打回直連。
 *
 * §TS-RELAY（2026-12-05）：在中繼上時 restun＋ping 一直重複到回直連（間隔見 tailscale_retry.h：前 30 秒每 3 秒、
 * 之後每 10 秒、5 分鐘後每 60 秒）；client 那一端同時做一樣的事。12-05 實測只打一次不夠，兩端重複打兩秒就回直連。
 * 沒有場次時，已配對的 client 也可以請這台 host 打一輪（request_punch；開 VR 串流前的往返時間檢查用）。
 *
 * rebind 不是沒有代價：tailscaled 除了重建 UDP socket，還會清掉「所有」peer 已經打通的直連位址（全部先退回
 * DERP 再重新打洞），並對 DERP 連線送 ping、3 秒沒回就關掉重連。所以它排在階梯最後、間隔 120 秒、每個 session
 * 最多 5 次，不可以為了早點打通而提早或加密。restun 只是重新問 STUN（非同步、冪等），開場就在中繼時當輪就做。
 * 呼叫端的 session 物件這個模組碰不到；停掉時只動自己的旗標。
 */
#include "tailscale_path.h"

#include "logging.h"
#include "src/utf_utils.h"
#include "tailscale_cli.h"
#include "tailscale_retry.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <boost/process/v1.hpp>
#include <boost/process/v1/args.hpp>
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/handles.hpp>
#include <boost/process/v1/io.hpp>
#include <boost/process/v1/search_path.hpp>
#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <boost/process/v1/windows.hpp>
  #include <windows.h>
#else
  #include <signal.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

#include <nlohmann/json.hpp>

using namespace std::literals;
namespace bp = boost::process::v1;

namespace tailscale_path {
  namespace {
    std::atomic<std::uint64_t> g_direct_upgrades {0};  // §ABR-PATH-UPGRADE
    std::atomic<std::uint64_t> g_relay_entries {0};  // §TS-RELAY-RATE
    std::atomic<std::uint64_t> g_relay_gen {0};  // §TS-RELAY-RATE：目前看到中繼的那一次監看的代號；0＝沒有
    std::atomic<std::uint64_t> g_direct_gen {0};  // §TS-RELAY-RATE：目前看到直連的那一次監看的代號；0＝沒有

    constexpr auto k_poll = 5s;
    constexpr auto k_cmd_timeout = 10s;
    constexpr auto k_slice = 100ms;
    constexpr auto k_stage3 = 45s;  // 這一段中繼持續這麼久才做第一次 rebind
    constexpr auto k_min_wait = 500ms;  // 在中繼上時兩次讀狀態之間至少隔這麼久
    constexpr auto k_hint_age = 30s;  // recently_on_relay 的有效期
    constexpr auto k_rebind_gap = 120s;
    constexpr int k_max_rebinds = 5;
    // Windows：TerminateProcess 不會卡，沿用短收屍。POSIX 不走這條。
    constexpr auto k_reap_budget = 300ms;
    constexpr auto k_posix_reap = 1s;
    constexpr auto k_posix_reap_slice = 50ms;
    constexpr std::size_t k_output_cap = 1024 * 1024;
    constexpr std::size_t k_log_clip = 180;

    using steady = std::chrono::steady_clock;

    enum class path_kind {
      unknown,
      direct,
      relay,
      missing,
    };

    /// 一條監看執行緒。done 在執行緒函式最後設起來，start 時才 join 已經結束的，不 detach。
    struct tracked_worker {
      std::thread thread;
      std::shared_ptr<std::atomic<bool>> done;
    };

    struct engine {
      std::mutex mu;
      std::condition_variable cv;
      // 0＝還沒有監看。之後每次 start／真的停掉目前這次，都會往上加。
      std::atomic<std::uint64_t> generation {0};
      std::atomic<bool> shutting_down {false};
      std::string client_ip;
      std::vector<tracked_worker> workers;
    };

    struct owner {
      std::shared_ptr<engine> eng = std::make_shared<engine>();
      /// §TS-RELAY：request_punch 用的那一組（代號固定是 0，只有關機會讓它停）。和場次的監看分開：場次開始、結束不會打斷它
      std::shared_ptr<engine> punch = std::make_shared<engine>();

      ~owner();
    };

    std::int64_t now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    owner &instance() {
      static owner o;
      return o;
    }

    bool alive(const engine &eng, std::uint64_t gen) {
      return !eng.shutting_down.load(std::memory_order_acquire) && eng.generation.load(std::memory_order_acquire) == gen;
    }

    /// 關機時 logging 的 sink 可能跟著靜態物件一起拆。回傳 false 就不要印，呼叫端要立刻離開這次監看。
    bool log_ok(const engine &eng) {
      return !eng.shutting_down.load(std::memory_order_acquire);
    }

    /// 呼叫端要握著 eng.mu。只搬走 done 已設起的執行緒，還在跑的留在清單裡。
    std::vector<std::thread> take_finished_workers(engine &eng) {
      std::vector<std::thread> out;
      for (auto it = eng.workers.begin(); it != eng.workers.end();) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
          if (it->thread.joinable()) {
            out.push_back(std::move(it->thread));
          }
          it = eng.workers.erase(it);
        } else {
          ++it;
        }
      }
      return out;
    }

    void join_threads(std::vector<std::thread> &threads) {
      for (auto &t : threads) {
        if (t.joinable()) {
          t.join();
        }
      }
    }

    /// 傳回 true 表示這次監看還沒被取代或結束。等待期間會放開鎖，session 結束能立刻叫醒。
    bool sleep_session(engine &eng, std::uint64_t gen, std::chrono::milliseconds dur) {
      std::unique_lock lk(eng.mu);
      eng.cv.wait_for(lk, dur, [&]() {
        return eng.shutting_down.load(std::memory_order_acquire) || eng.generation.load(std::memory_order_acquire) != gen;
      });
      return alive(eng, gen);
    }

    owner::~owner() {
      // 先讓還在跑的 worker 自己停（子行程會被立刻殺掉），再 join。不要 detach。
      for (const auto &e : {eng, punch}) {
        if (!e) {
          continue;
        }
        {
          std::lock_guard lk(e->mu);
          e->shutting_down.store(true, std::memory_order_release);
        }
        e->cv.notify_all();
      }
      for (const auto &e : {eng, punch}) {
        if (!e) {
          continue;
        }
        std::vector<tracked_worker> pending;
        {
          std::lock_guard lk(e->mu);
          pending.swap(e->workers);
        }
        for (auto &w : pending) {
          if (w.thread.joinable()) {
            w.thread.join();
          }
        }
      }
    }

    bool parse_ipv4(std::string_view s, int &a, int &b, int &c, int &d) {
      auto octet = [&](std::size_t &i, int &out) {
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) {
          return false;
        }
        int v = 0;
        int digits = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
          v = v * 10 + (s[i] - '0');
          if (v > 255 || ++digits > 3) {
            return false;
          }
          ++i;
        }
        out = v;
        return digits > 0;
      };
      std::size_t i = 0;
      if (!octet(i, a) || i >= s.size() || s[i++] != '.') {
        return false;
      }
      if (!octet(i, b) || i >= s.size() || s[i++] != '.') {
        return false;
      }
      if (!octet(i, c) || i >= s.size() || s[i++] != '.') {
        return false;
      }
      if (!octet(i, d) || i != s.size()) {
        return false;
      }
      return true;
    }

    /// 100.64.0.0/10。IPv4-mapped IPv6（::ffff:100.x.x.x，可帶括號或 zone）也認。其他位址回 nullopt。
    std::optional<std::string> tailscale_cgnat_ipv4(std::string_view in) {
      while (!in.empty() && std::isspace(static_cast<unsigned char>(in.front()))) {
        in.remove_prefix(1);
      }
      while (!in.empty() && std::isspace(static_cast<unsigned char>(in.back()))) {
        in.remove_suffix(1);
      }
      if (in.size() >= 2 && in.front() == '[' && in.back() == ']') {
        in.remove_prefix(1);
        in.remove_suffix(1);
      }
      if (const auto zone = in.find('%'); zone != std::string_view::npos) {
        in = in.substr(0, zone);
      }

      std::string lower;
      lower.reserve(in.size());
      for (unsigned char ch : in) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
      }
      std::string_view addr = in;
      if (const auto pos = lower.rfind("ffff:"); pos != std::string::npos) {
        const auto rest = in.substr(pos + 5);
        int a = 0;
        int b = 0;
        int c = 0;
        int d = 0;
        if (parse_ipv4(rest, a, b, c, d)) {
          addr = rest;
        }
      }

      int a = 0;
      int b = 0;
      int c = 0;
      int d = 0;
      if (!parse_ipv4(addr, a, b, c, d)) {
        return std::nullopt;
      }
      // /10：第二個 octet 64..127。
      if (a != 100 || b < 64 || b > 127) {
        return std::nullopt;
      }
      return std::to_string(a) + "." + std::to_string(b) + "." + std::to_string(c) + "." + std::to_string(d);
    }

    bp::filesystem::path to_bp(const std::filesystem::path &p) {
#ifdef _WIN32
      return bp::filesystem::path(p.wstring());
#else
      return bp::filesystem::path(p.string());
#endif
    }

    bp::filesystem::path find_cli() {
#ifdef _WIN32
      // 服務以 SYSTEM 跑時，PATH 常常沒有 Tailscale，先看安裝目錄。
      if (const char *pf = std::getenv("ProgramFiles"); pf != nullptr && *pf != '\0') {
        const std::filesystem::path candidate = std::filesystem::path(pf) / "Tailscale" / "tailscale.exe";
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
          return to_bp(candidate);
        }
      }
      // §REVIEW-1224 S4-5：裝在別的位置時看 Tailscale 服務登記的執行檔。系統工具一律用完整路徑，跟安裝程式同一個規則
      // ImagePath 可能是 REG_SZ 或 REG_EXPAND_SZ；兩種型別都列，沒有 RRF_NOEXPAND 時會自動展開環境變數
      wchar_t image[1024] = {};
      DWORD bytes = sizeof(image);
      if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\Tailscale", L"ImagePath", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, image, &bytes) == ERROR_SUCCESS) {
        const std::filesystem::path candidate = tailscale_cli::beside_service(image);
        std::error_code ec;
        if (!candidate.empty() && std::filesystem::is_regular_file(candidate, ec)) {
          return to_bp(candidate);
        }
      }
      return {};
#else
      if (auto found = bp::search_path("tailscale"); !found.empty()) {
        return found;
      }
      for (const char *candidate : {"/usr/bin/tailscale", "/usr/local/bin/tailscale"}) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
          return bp::filesystem::path(candidate);
        }
      }
      return {};
#endif
    }

    struct cmd_result {
      bool launched = false;
      bool timed_out = false;
      bool interrupted = false;
      int exit_code = -1;
      std::string stdout_text;
      std::string stderr_text;
      std::string error;
    };

    // §REVIEW-1215 R023：暫存輸出放在私有目錄；guard 依序刪檔再刪目錄（目錄必須在檔案之後刪）
    struct output_guard {
      std::filesystem::path dir;
      std::filesystem::path out;
      std::filesystem::path err;

      ~output_guard() {
        std::error_code ec;
        if (!out.empty()) {
          std::filesystem::remove(out, ec);
        }
        if (!err.empty()) {
          std::filesystem::remove(err, ec);
        }
        if (!dir.empty()) {
          ec.clear();
          std::filesystem::remove(dir, ec);
        }
      }
    };

    std::string slurp(const std::filesystem::path &path) {
      std::ifstream in(path, std::ios::in | std::ios::binary);
      if (!in) {
        return {};
      }
      std::string s;
      char buf[4096];
      while (in && s.size() < k_output_cap) {
        in.read(buf, sizeof(buf));
        const auto n = static_cast<std::size_t>(in.gcount());
        if (n == 0) {
          break;
        }
        const auto room = k_output_cap - s.size();
        s.append(buf, std::min(room, n));
      }
      return s;
    }

    void kill_child(engine &eng, bp::child &child) {
#ifdef _WIN32
      // TerminateProcess 不會卡在 wait。這裡只是等它真的結束，等不到就放掉把手。
      (void) eng;
      std::error_code ec;
      child.terminate(ec);
      const auto deadline = steady::now() + k_reap_budget;
      while (steady::now() < deadline) {
        if (!child.running(ec)) {
          return;
        }
        std::this_thread::sleep_for(20ms);
      }
      child.detach();
#else
      // 不要用 bp::child::terminate()：POSIX 實作是 kill 之後無逾時的 waitpid。
      const auto pid = static_cast<pid_t>(child.id());
      if (pid > 0) {
        ::kill(pid, SIGKILL);
        int st = 0;
        const auto deadline = steady::now() + k_posix_reap;
        bool reaped = false;
        while (steady::now() < deadline) {
          const pid_t got = ::waitpid(pid, &st, WNOHANG);
          if (got == pid || (got < 0 && errno == ECHILD)) {
            reaped = true;
            break;
          }
          std::this_thread::sleep_for(k_posix_reap_slice);
        }
        if (!reaped && log_ok(eng)) {
          BOOST_LOG(warning) << "[VIPLE-TS-PATH] pid "sv << pid << " still alive 1s after SIGKILL; detached"sv;
        }
      }
      // 成功收屍也要 detach，避免解構子再對同一個 pid 做一次 waitpid（pid 可能已被重用）。
      child.detach();
#endif
    }

    cmd_result run_cmd(engine &eng, std::uint64_t gen, const bp::filesystem::path &cli, const std::vector<std::string> &args) {
      cmd_result r;
      if (!alive(eng, gen)) {
        r.interrupted = true;
        return r;
      }

      // §REVIEW-1215 R023：原本用可預測的 <temp>/viple-ts-path-<seq>.out/.err 直接開檔，子行程再以路徑重開；
      // 共用 /tmp 的其他使用者可預先放同名符號連結讓 server 覆寫任意檔案，也能讀到 status JSON。
      // 改成先建立只有自己能進的私有暫存目錄（POSIX 用 mkdtemp 的 0700；Windows 用隨機名稱 create_directory），
      // 輸出檔只放在目錄內，不再使用可預測路徑。
      output_guard guard;
      try {
        const auto base = std::filesystem::temp_directory_path();
#ifdef _WIN32
        std::random_device rd;
        for (int attempt = 0; attempt < 8 && guard.dir.empty(); ++attempt) {
          char suffix[33];
          const std::uint64_t hi = (static_cast<std::uint64_t>(rd()) << 32) | rd();
          const std::uint64_t lo = (static_cast<std::uint64_t>(rd()) << 32) | rd();
          std::snprintf(suffix, sizeof(suffix), "%016llx%016llx",
                        static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo));
          auto dir = base / ("viple-ts-path-" + std::string(suffix));
          std::error_code ec;
          if (std::filesystem::create_directory(dir, ec) && !ec) {
            guard.dir = std::move(dir);
          }
        }
        if (guard.dir.empty()) {
          throw std::runtime_error("cannot create private temporary directory");
        }
#else
        std::string tmpl = (base / "viple-ts-path-XXXXXX").string();
        std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
        tmpl_buf.push_back('\0');
        const char *made = ::mkdtemp(tmpl_buf.data());
        if (made == nullptr) {
          throw std::runtime_error("cannot create private temporary directory");
        }
        guard.dir = std::filesystem::path(made);
#endif
        guard.out = guard.dir / "out";
        guard.err = guard.dir / "err";
        std::ofstream(guard.out, std::ios::trunc | std::ios::binary).close();
        std::ofstream(guard.err, std::ios::trunc | std::ios::binary).close();
      } catch (const std::exception &e) {
        r.error = utf_utils::acp_to_utf8(e.what());
        return r;
      }
      const auto &out_path = guard.out;
      const auto &err_path = guard.err;

      // child 放在 try 外面：丟例外時先用 kill_child 收掉，避免解構子再呼叫無逾時的 terminate()。
      std::optional<bp::child> child;
      try {
#ifdef _WIN32
        // create_no_window：不要為 console 子系統的 tailscale.exe 配主控台。
        // hide：若仍有視窗，STARTF_USESHOWWINDOW + SW_HIDE。
        // 不用 bp::limit_handles：Windows 實作會 NtQuerySystemInformation 掃整個系統的 handle，
        // 每 5 秒一次太重，失敗還會丟例外。隱藏視窗靠下面兩個 flag，跟 misc.cpp 的 CREATE_NO_WINDOW 同一條路。
        child.emplace(
          cli,
          bp::args(args),
          bp::std_out > to_bp(out_path),
          bp::std_err > to_bp(err_path),
          bp::std_in < bp::null,
          bp::windows::create_no_window,
          bp::windows::hide
        );
#else
        child.emplace(
          cli,
          bp::args(args),
          bp::std_out > to_bp(out_path),
          bp::std_err > to_bp(err_path),
          bp::std_in < bp::null,
          bp::limit_handles
        );
#endif
        r.launched = true;
        const auto deadline = steady::now() + k_cmd_timeout;
        bool saw_exit = false;
        while (steady::now() < deadline) {
          if (!alive(eng, gen)) {
            kill_child(eng, *child);
            r.interrupted = true;
            return r;
          }
          std::error_code ec;
          if (!child->running(ec)) {
            if (!ec) {
              r.exit_code = child->exit_code();
              saw_exit = true;
            } else {
              r.error = utf_utils::errmsg(ec);
            }
            break;
          }
          const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - steady::now());
          if (left.count() <= 0) {
            break;
          }
          if (!sleep_session(eng, gen, std::min(std::chrono::milliseconds {k_slice}, left))) {
            kill_child(eng, *child);
            r.interrupted = true;
            return r;
          }
        }
        if (!r.interrupted && !saw_exit) {
          std::error_code ec;
          if (child->running(ec)) {
            kill_child(eng, *child);
            r.timed_out = true;
          } else if (!ec) {
            r.exit_code = child->exit_code();
          } else if (r.error.empty()) {
            r.error = utf_utils::errmsg(ec);
          }
        }
      } catch (const std::exception &e) {
        if (child) {
          kill_child(eng, *child);
        }
        r.error = utf_utils::acp_to_utf8(e.what());
        r.launched = false;
        return r;
      }

      r.stdout_text = slurp(out_path);
      r.stderr_text = slurp(err_path);
      return r;
    }

    std::string one_line(std::string_view text, std::size_t cap = k_log_clip) {
      std::string s;
      s.reserve(std::min(text.size(), cap));
      bool space = false;
      for (unsigned char ch : text) {
        if (s.size() >= cap) {
          break;
        }
        if (ch < 0x20 || ch == 0x7f) {
          if (!s.empty() && !space) {
            s.push_back(' ');
            space = true;
          }
          continue;
        }
        s.push_back(static_cast<char>(ch));
        space = false;
      }
      while (!s.empty() && s.back() == ' ') {
        s.pop_back();
      }
      return s;
    }

    bool contains_ci(std::string_view hay, std::string_view needle) {
      if (needle.empty() || hay.size() < needle.size()) {
        return false;
      }
      auto lower = [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      };
      for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
          if (lower(static_cast<unsigned char>(hay[i + j])) != lower(static_cast<unsigned char>(needle[j]))) {
            match = false;
            break;
          }
        }
        if (match) {
          return true;
        }
      }
      return false;
    }

    bool has_privilege_text(std::string_view text) {
      // 錯誤訊息通常很短；掃整份 status JSON 會被主機名稱裡的 "permission" 誤傷。
      constexpr std::size_t k_scan = 16384;
      if (text.size() > k_scan) {
        text = text.substr(0, k_scan);
      }
      return contains_ci(text, "access denied") || contains_ci(text, "permission") || contains_ci(text, "--operator");
    }

    std::string describe_cmd(const cmd_result &r) {
      if (!r.launched && !r.error.empty()) {
        return "launch failed: " + one_line(r.error);
      }
      if (r.timed_out) {
        return "timed out after 10s, killed";
      }
      const auto blob = one_line(r.stderr_text.empty() ? std::string_view {r.stdout_text} : std::string_view {r.stderr_text});
      if (blob.empty() && r.exit_code == 0) {
        return "ok";
      }
      if (blob.empty()) {
        return "exit=" + std::to_string(r.exit_code);
      }
      return blob;
    }

    std::string describe_ping(const cmd_result &r) {
      if (!r.launched && !r.error.empty()) {
        return "launch failed: " + one_line(r.error);
      }
      if (r.timed_out) {
        return "timed out after 10s, killed";
      }
      const std::string blob = r.stdout_text + "\n" + r.stderr_text;
      if (contains_ci(blob, "via DERP")) {
        return "via DERP";
      }
      if (contains_ci(blob, "direct connection not established")) {
        return "no direct";
      }
      if (blob.find("via ") != std::string::npos) {
        return "via endpoint";
      }
      return describe_cmd(r);
    }

    struct session {
      std::shared_ptr<engine> eng;
      std::uint64_t gen = 0;
      std::string ip;
      bp::filesystem::path cli;
      path_kind path = path_kind::unknown;
      std::optional<steady::time_point> relay_since;
      /// §TS-RELAY：這一段中繼的 restun＋ping 排程（重複到回直連）
      ts_retry::Schedule retry;
      /// false＝request_punch 的一次性工作，不是場次的監看：不動 g_relay_gen／g_relay_entries／g_direct_upgrades
      bool watcher = true;
      /// 0＝這一段中繼還沒 rebind 過；3＝做過第一次（之後每 k_rebind_gap 最多一次）
      int stage = 0;
      int rebinds = 0;
      std::optional<steady::time_point> last_rebind;
      bool privilege_blocked = false;
      bool status_fault = false;
      bool cap_logged = false;
    };

    bool session_alive(const session &s) {
      return s.eng && alive(*s.eng, s.gen);
    }

    std::int64_t relay_seconds(const session &s) {
      if (!s.relay_since) {
        return 0;
      }
      return std::chrono::duration_cast<std::chrono::seconds>(steady::now() - *s.relay_since).count();
    }

    /// exit_counts 只給 restun／rebind。ping 在還沒打通時常常非 0，不能拿來停掉後面的階段。
    /// 回傳 false：關機中，呼叫端要立刻離開這次監看。
    bool note_privilege(session &s, const cmd_result &r, bool exit_counts, bool scan_stdout) {
      if (s.privilege_blocked || r.interrupted) {
        return true;
      }
      // §REVIEW-1215 R023：只有輸出文字明確指出權限問題才整場停用 restun/rebind；
      // 非零退出可能是 daemon 暫時停止／重啟或 CLI 版本不支援，不可當成永久權限不足（保留參數介面）。
      (void) exit_counts;
      const bool text = has_privilege_text(r.stderr_text) || has_privilege_text(r.error) || (scan_stdout && has_privilege_text(r.stdout_text));
      if (!text) {
        return true;
      }
      s.privilege_blocked = true;
      if (!log_ok(*s.eng)) {
        return false;
      }
      BOOST_LOG(warning) << "[VIPLE-TS-PATH] no privilege for restun/rebind; ping only for the rest of this session"sv;
      return true;
    }

    bool run_logged(session &s, const char *name, const std::vector<std::string> &args, bool exit_counts, bool ping) {
      auto r = run_cmd(*s.eng, s.gen, s.cli, args);
      if (r.interrupted || !session_alive(s)) {
        return false;
      }
      if (!log_ok(*s.eng)) {
        return false;
      }
      if (ping) {
        BOOST_LOG(info) << "[VIPLE-TS-PATH] "sv << name << " "sv << s.ip << " -> "sv << describe_ping(r) << " exit="sv << r.exit_code;
      } else {
        BOOST_LOG(info) << "[VIPLE-TS-PATH] "sv << name << " -> "sv << describe_cmd(r) << " exit="sv << r.exit_code;
      }
      if (!note_privilege(s, r, exit_counts, true)) {
        return false;
      }
      return session_alive(s);
    }

    /// quick：重複打洞的那幾輪只送一次、等 2 秒（--c 3 在打不通時要 9 秒，會把下一輪往後推）
    bool do_ping(session &s, bool quick = false) {
      return run_logged(s, "ping", {"ping", "--c", quick ? "1" : "3", "--timeout", quick ? "2s" : "3s", s.ip}, false, true);
    }

    bool do_restun(session &s) {
      return run_logged(s, "restun", {"debug", "restun"}, true, false);
    }

    bool do_rebind(session &s) {
      auto r = run_cmd(*s.eng, s.gen, s.cli, {"debug", "rebind"});
      if (r.interrupted || !session_alive(s)) {
        return false;
      }
      ++s.rebinds;
      s.last_rebind = steady::now();
      if (!log_ok(*s.eng)) {
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-TS-PATH] rebind "sv << s.rebinds << "/"sv << k_max_rebinds << " -> "sv << describe_cmd(r) << " exit="sv << r.exit_code;
      if (!note_privilege(s, r, true, true)) {
        return false;
      }
      return session_alive(s);
    }

    struct peer_obs {
      bool found = false;
      bool direct = false;
      std::string cur;
      std::string relay;
      /// §TS-RELAY-RATE：經由 Tailscale 的 UDP peer relay（使用者自己的節點轉送，不是 DERP）。CurAddr 一樣是空的，
      /// 打洞照做；但它不像 DERP 只有幾 Mbps，碼率不因此壓低
      std::string peer_relay;

      /// 給碼率用的路徑：-1 不知道（不在清單裡、或 peer relay）、0 直連、1 DERP 中繼
      int rate_path() const {
        if (!found) {
          return -1;
        }
        if (direct) {
          return 0;
        }
        return peer_relay.empty() ? 1 : -1;
      }
    };

    std::string json_string(const nlohmann::json &obj, const char *key) {
      const auto it = obj.find(key);
      if (it == obj.end() || it->is_null() || !it->is_string()) {
        return {};
      }
      return it->get<std::string>();
    }

    std::optional<peer_obs> find_peer(const nlohmann::json &root, const std::string &ip) {
      if (!root.is_object()) {
        return std::nullopt;
      }
      peer_obs obs;
      const auto peers = root.find("Peer");
      if (peers == root.end() || peers->is_null()) {
        return obs;
      }
      if (!peers->is_object()) {
        return std::nullopt;
      }
      for (auto it = peers->begin(); it != peers->end(); ++it) {
        if (!it->is_object()) {
          continue;
        }
        const auto ips = it->find("TailscaleIPs");
        if (ips == it->end() || !ips->is_array()) {
          continue;
        }
        bool match = false;
        for (const auto &one : *ips) {
          if (!one.is_string()) {
            continue;
          }
          const auto text = one.get<std::string>();
          if (text == ip) {
            match = true;
            break;
          }
          if (const auto norm = tailscale_cgnat_ipv4(text); norm && *norm == ip) {
            match = true;
            break;
          }
        }
        if (!match) {
          continue;
        }
        obs.found = true;
        obs.cur = json_string(*it, "CurAddr");
        obs.relay = json_string(*it, "Relay");
        obs.peer_relay = json_string(*it, "PeerRelay");
        obs.direct = !obs.cur.empty();
        return obs;
      }
      return obs;
    }

    std::optional<nlohmann::json> parse_status(const std::string &text) {
      if (text.empty()) {
        return std::nullopt;
      }
      auto parsed = nlohmann::json::parse(text, nullptr, false);
      if (!parsed.is_discarded() && parsed.is_object()) {
        return parsed;
      }
      const auto brace = text.find('{');
      if (brace == std::string::npos) {
        return std::nullopt;
      }
      parsed = nlohmann::json::parse(text.substr(brace), nullptr, false);
      if (parsed.is_discarded() || !parsed.is_object()) {
        return std::nullopt;
      }
      return parsed;
    }

    /// §TS-RELAY-RATE：最近一次看到某個對象的路徑（監看與 request_punch 都會寫）
    struct hint_t {
      std::mutex mu;
      std::string ip;
      int path = -1;  // -1 不知道、0 直連、1 中繼
      steady::time_point at {};
    };

    hint_t &hint() {
      static hint_t h;
      return h;
    }

    void note_hint(const std::string &ip, int path) {
      auto &h = hint();
      std::lock_guard lk(h.mu);
      h.ip = ip;
      h.path = path;
      h.at = steady::now();
    }

    /// 有效期內的那一筆：-1 不知道（沒有、過期、不是這個對象）、0 直連、1 中繼
    int hint_path(const std::string &ip) {
      auto &h = hint();
      std::lock_guard lk(h.mu);
      if (h.path < 0 || h.ip != ip || steady::now() - h.at > k_hint_age) {
        return -1;
      }
      return h.path;
    }

    void clear_gen(std::atomic<std::uint64_t> &slot, std::uint64_t gen) {
      auto expected = gen;
      slot.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }

    void clear_relay_gen(std::uint64_t gen) {
      clear_gen(g_relay_gen, gen);
      clear_gen(g_direct_gen, gen);
    }

    /// 回傳 false：關機中，呼叫端要立刻離開這次監看。
    bool note_path(session &s, const peer_obs &obs) {
      const int rate_path = obs.rate_path();
      note_hint(s.ip, rate_path);
      if (s.watcher && s.eng) {
        // 已經結束的監看不可以把狀態寫回去。握著 mu 檢查＋寫：on_session_end 是握著 mu 換代號、放開後才清，
        // 所以這裡不是在它換代號之前寫完（之後會被清掉），就是看到代號已經換了（不寫）
        std::lock_guard lk(s.eng->mu);
        if (session_alive(s)) {
          if (rate_path == 1) {
            clear_gen(g_direct_gen, s.gen);
            g_relay_gen.store(s.gen, std::memory_order_release);
          } else if (rate_path == 0) {
            clear_gen(g_relay_gen, s.gen);
            g_direct_gen.store(s.gen, std::memory_order_release);
          } else {
            clear_relay_gen(s.gen);
          }
        }
      }
      if (!obs.found) {
        s.retry.reset();
        if (s.path != path_kind::missing) {
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(info) << "[VIPLE-TS-PATH] peer "sv << s.ip << " not in status"sv;
          s.path = path_kind::missing;
        }
        return true;
      }
      if (obs.direct) {
        if (s.path == path_kind::relay && s.relay_since) {
          if (!log_ok(*s.eng)) {
            return false;
          }
          if (s.watcher) {
            g_direct_upgrades.fetch_add(1, std::memory_order_relaxed);  // §ABR-PATH-UPGRADE
          }
          BOOST_LOG(info) << "[VIPLE-TS-PATH] peer "sv << s.ip << " relay -> direct after "sv << relay_seconds(s) << "s cur="sv << obs.cur;
        } else if (s.path != path_kind::direct) {
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(info) << "[VIPLE-TS-PATH] peer "sv << s.ip << " direct cur="sv << obs.cur;
        }
        s.path = path_kind::direct;
        // 回到直連就重走升級階梯；本 session 的 rebind 次數不重置。
        s.stage = 0;
        s.retry.reset();
        s.relay_since.reset();
        return true;
      }
      const char *region = obs.relay.empty() ? "?" : obs.relay.c_str();
      if (s.path != path_kind::relay) {
        if (!log_ok(*s.eng)) {
          return false;
        }
        if (s.path == path_kind::direct) {
          BOOST_LOG(info) << "[VIPLE-TS-PATH] peer "sv << s.ip << " direct -> relay region="sv << region;
        } else {
          BOOST_LOG(info) << "[VIPLE-TS-PATH] peer "sv << s.ip << " on relay region="sv << region;
        }
        if (s.watcher) {
          g_relay_entries.fetch_add(1, std::memory_order_relaxed);  // §TS-RELAY-RATE：碼率從低起步（stream.cpp）
        }
        s.path = path_kind::relay;
        s.relay_since = steady::now();
        s.stage = 0;
        s.retry.reset();
      }
      return true;
    }

    /// §TS-RELAY：在中繼上時每到排程的時刻就 restun＋ping（重複到回直連）；rebind 的時間點、間隔與次數照原本的規則。
    /// 一次狀態輪詢最多做一輪，做完先再讀 status，避免 ping 還沒生效就 rebind。
    bool escalate(session &s) {
      if (s.path != path_kind::relay || !s.relay_since) {
        return true;
      }
      if (s.retry.relay_seen(now_ms())) {
        // 不管是開場就在中繼、還是串流中途掉下來，看到的那一輪就打：等 10 秒再打的話場次已經被中繼塞斷了
        const bool first = s.retry.attempts() == 1;
        if (!s.privilege_blocked && !do_restun(s)) {
          return false;
        }
        if (!session_alive(s) || !do_ping(s, !first)) {
          return false;
        }
        // 這一輪到此為止：rebind 留給下一次讀完狀態之後再判斷（這一次的 ping 可能剛把洞打開，
        // 緊接著 rebind 會把它連同其他 peer 的直連一起清掉）。打洞最密也是每 3 秒一輪、狀態每 0.5～5 秒讀一次，
        // 兩輪打洞之間一定有不打洞的輪詢，rebind 不會因此被餓死
        return session_alive(s);
      }
      const auto elapsed = steady::now() - *s.relay_since;
      if (s.stage < 3) {
        if (elapsed < k_stage3) {
          return true;
        }
        if (!s.privilege_blocked && s.rebinds < k_max_rebinds) {
          if (!do_rebind(s)) {
            return false;
          }
        } else if (s.rebinds >= k_max_rebinds && !s.cap_logged) {
          s.cap_logged = true;
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(info) << "[VIPLE-TS-PATH] rebind cap "sv << k_max_rebinds << " reached; restun/ping only"sv;
        }
        if (!session_alive(s) || !do_ping(s)) {
          return false;
        }
        s.stage = 3;
        return session_alive(s);
      }
      // 階段 3 之後：每 120 秒最多再 rebind 一次，本 session 總共不超過 5 次。這裡不再加 ping。
      if (s.privilege_blocked || s.rebinds >= k_max_rebinds) {
        if (s.rebinds >= k_max_rebinds && !s.cap_logged) {
          s.cap_logged = true;
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(info) << "[VIPLE-TS-PATH] rebind cap "sv << k_max_rebinds << " reached; not rebinding again this session"sv;
        }
        return true;
      }
      if (s.last_rebind && steady::now() - *s.last_rebind < k_rebind_gap) {
        return true;
      }
      return do_rebind(s);
    }

    bool poll_status(session &s) {
      auto r = run_cmd(*s.eng, s.gen, s.cli, {"status", "--json"});
      if (r.interrupted || !session_alive(s)) {
        return false;
      }
      const bool stdout_is_text = r.stdout_text.find('{') == std::string::npos;
      if (!note_privilege(s, r, false, stdout_is_text)) {
        return false;
      }

      auto parsed = (r.launched && !r.timed_out && r.exit_code == 0) ? parse_status(r.stdout_text) : std::optional<nlohmann::json> {};
      if (!parsed) {
        if (!s.status_fault) {
          s.status_fault = true;
          const auto detail = one_line(r.stderr_text.empty() ? std::string_view {r.stdout_text} : std::string_view {r.stderr_text});
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(warning) << "[VIPLE-TS-PATH] status failed exit="sv << r.exit_code
                             << (r.timed_out ? " timed out"sv : ""sv)
                             << (r.error.empty() ? ""sv : " err="sv)
                             << r.error
                             << (detail.empty() ? ""sv : " detail="sv)
                             << detail;
        }
        return session_alive(s);
      }
      if (s.status_fault) {
        s.status_fault = false;
        if (!log_ok(*s.eng)) {
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-TS-PATH] status ok"sv;
      }
      const auto obs = find_peer(*parsed, s.ip);
      if (!obs) {
        if (!s.status_fault) {
          s.status_fault = true;
          if (!log_ok(*s.eng)) {
            return false;
          }
          BOOST_LOG(warning) << "[VIPLE-TS-PATH] status JSON has no Peer object"sv;
        }
        return session_alive(s);
      }
      if (!note_path(s, *obs)) {
        return false;
      }
      if (!session_alive(s)) {
        return false;
      }
      return escalate(s);
    }

    void watch_session(std::shared_ptr<engine> eng, std::uint64_t gen, std::string ip) {
      if (!alive(*eng, gen)) {
        return;
      }
      const auto cli = find_cli();
      if (cli.empty()) {
        // 找不到就記一次然後結束這次監看，不要每 5 秒再找、再印。
        if (alive(*eng, gen)) {
          if (!log_ok(*eng)) {
            return;
          }
          BOOST_LOG(warning) << "[VIPLE-TS-PATH] tailscale CLI not found; stop watching "sv << ip;
        }
        return;
      }
      if (!alive(*eng, gen) || !log_ok(*eng)) {
        return;
      }
      BOOST_LOG(info) << "[VIPLE-TS-PATH] watching "sv << ip << " cli="sv << cli.string();

      session s;
      s.eng = std::move(eng);
      s.gen = gen;
      s.ip = std::move(ip);
      s.cli = cli;
      // 離開這次監看（場次結束、被新的取代、關機）時不可以把「在中繼上」留著
      struct relay_gen_guard {
        std::uint64_t gen;

        ~relay_gen_guard() {
          clear_relay_gen(gen);
        }
      } relay_guard {gen};

      while (session_alive(s)) {
        const auto cycle = steady::now();
        if (!poll_status(s) || !session_alive(s)) {
          return;
        }
        const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - cycle);
        const auto period = std::chrono::duration_cast<std::chrono::milliseconds>(k_poll);
        auto wait = period - spent;
        // §TS-RELAY：在中繼上就在下一輪打洞到期時醒來（先讀狀態：已經直連就不打了）
        if (const auto next = s.retry.next_delay_ms(now_ms()); next >= 0) {
          wait = std::max(std::chrono::milliseconds {k_min_wait}, std::min(wait, std::chrono::milliseconds {next}));
        }
        if (wait.count() > 0 && !sleep_session(*s.eng, s.gen, wait)) {
          return;
        }
      }
    }

    // ---- §TS-RELAY：沒有場次時的單次打洞（request_punch）----

    /// 以下三個都在 punch 引擎的 mu 底下讀寫
    ts_retry::RateGate g_punch_gate {2000};
    bool g_punch_no_privilege = false;
    bool g_punch_no_cli_logged = false;

    /// 讀一次 status，回傳對象的狀態；讀不到回 nullopt。被中斷（關機）時 *interrupted 設成 true
    std::optional<peer_obs> read_peer(session &s, bool *interrupted) {
      auto r = run_cmd(*s.eng, s.gen, s.cli, {"status", "--json"});
      if (r.interrupted || !session_alive(s)) {
        *interrupted = true;
        return std::nullopt;
      }
      auto parsed = (r.launched && !r.timed_out && r.exit_code == 0) ? parse_status(r.stdout_text) : std::optional<nlohmann::json> {};
      if (!parsed) {
        return std::nullopt;
      }
      return find_peer(*parsed, s.ip);
    }

    // §TS-ALWAYS：keep_direct 的節奏（每個對象一筆，最多記 16 個）
    struct keep_t {
      ts_retry::Schedule relay;
      int path = -1;  ///< 上一輪看到的：-1 不知道、0 直連、1 不是直連（DERP 或 peer relay）。每個對象各記各的
      bool first = true;  ///< 還沒做過第一輪
      std::int64_t next_ms = 0;  ///< 這個時刻之前不做
      std::int64_t last_ms = 0;  ///< 最近一次有請求（淘汰用）
    };
    struct keep_map_t {
      std::mutex mu;
      std::map<std::string, keep_t> peers;
    };
    keep_map_t &keep_map() {
      static keep_map_t m;
      return m;
    }
    /// punch_once 做完一輪後記下看到的路徑（只更新 keep_direct 正在管的對象）
    void note_keep(const std::string &ip, int path) {
      auto &m = keep_map();
      std::lock_guard lk(m.mu);
      if (auto it = m.peers.find(ip); it != m.peers.end()) {
        it->second.path = path;
      }
    }
    constexpr std::int64_t k_keep_direct_ms = 20000;
    constexpr std::size_t k_keep_peers_max = 16;

    /// quiet：keep_direct 叫的。已經直連、或對方不在清單裡就不印（每 20 秒一次會洗 log）
    void punch_once(std::shared_ptr<engine> eng, std::string ip, bool quiet) {
      const std::uint64_t gen = 0;  // punch 引擎的代號不變
      if (!alive(*eng, gen)) {
        return;
      }
      const auto cli = find_cli();
      if (cli.empty()) {
        bool log_it = false;
        {
          std::lock_guard lk(eng->mu);
          log_it = !g_punch_no_cli_logged;
          g_punch_no_cli_logged = true;
        }
        if (log_it && log_ok(*eng)) {
          BOOST_LOG(warning) << "[VIPLE-TS-PATH] punch for "sv << ip << ": tailscale CLI not found"sv;
        }
        return;
      }
      session s;
      s.eng = std::move(eng);
      s.gen = gen;
      s.ip = std::move(ip);
      s.cli = cli;
      s.watcher = false;
      {
        std::lock_guard lk(s.eng->mu);
        s.privilege_blocked = g_punch_no_privilege;
      }

      bool interrupted = false;
      auto obs = read_peer(s, &interrupted);
      if (interrupted || !log_ok(*s.eng)) {
        return;
      }
      if (!obs || !obs->found) {
        note_hint(s.ip, -1);
        note_keep(s.ip, -1);
        if (!quiet) {
          BOOST_LOG(info) << "[VIPLE-TS-PATH] punch for "sv << s.ip << ": peer not in status, nothing done"sv;
        }
        return;
      }
      if (obs->direct) {
        note_hint(s.ip, 0);
        note_keep(s.ip, 0);
        if (!quiet) {
          BOOST_LOG(info) << "[VIPLE-TS-PATH] punch for "sv << s.ip << ": already direct cur="sv << obs->cur;
        }
        return;
      }
      note_hint(s.ip, obs->rate_path());
      note_keep(s.ip, 1);
      BOOST_LOG(info) << "[VIPLE-TS-PATH] punch for "sv << s.ip
                      << (quiet ? " (a paired client is active, no session)"sv : " (asked by the paired client, no session yet)"sv) << ": on relay region="sv
                      << (obs->relay.empty() ? "?" : obs->relay.c_str()) << ", restun + ping"sv;
      if (!s.privilege_blocked && !do_restun(s)) {
        return;
      }
      if (!session_alive(s) || !do_ping(s, true)) {
        return;
      }
      {
        std::lock_guard lk(s.eng->mu);
        g_punch_no_privilege = s.privilege_blocked;
      }
      // 再讀一次：下一個請求的回應、以及緊接著開始的場次（recently_on_relay）用的是這個結果
      obs = read_peer(s, &interrupted);
      if (interrupted || !log_ok(*s.eng) || !obs || !obs->found) {
        return;
      }
      note_hint(s.ip, obs->rate_path());
      note_keep(s.ip, obs->direct ? 0 : 1);
      if (obs->direct) {
        BOOST_LOG(info) << "[VIPLE-TS-PATH] punch for "sv << s.ip << ": relay -> direct cur="sv << obs->cur;
      }
    }

  }  // namespace

  std::uint64_t relay_entry_count() {
    return g_relay_entries.load(std::memory_order_relaxed);
  }

  bool on_relay(std::uint64_t gen) {
    return gen != 0 && g_relay_gen.load(std::memory_order_acquire) == gen;
  }

  bool on_direct(std::uint64_t gen) {
    return gen != 0 && g_direct_gen.load(std::memory_order_acquire) == gen;
  }

  bool recently_on_relay(const std::string &client_ip) {
    const auto ip = tailscale_cgnat_ipv4(client_ip);
    return ip && hint_path(*ip) == 1;
  }

  const char *punch_name(punch_e result) {
    switch (result) {
      case punch_e::started:
        return "started";
      case punch_e::watching:
        return "watching";
      case punch_e::not_tailscale:
        return "not-tailscale";
      case punch_e::rate_limited:
        return "rate-limited";
      case punch_e::busy:
        return "busy";
      case punch_e::unavailable:
        break;
    }
    return "unavailable";
  }

  static punch_reply_t request_punch_impl(const std::string &client_ip, bool quiet) {
    punch_reply_t reply;
    const auto ip = tailscale_cgnat_ipv4(client_ip);
    if (!ip) {
      reply.result = punch_e::not_tailscale;
      return reply;
    }
    reply.path = hint_path(*ip);
    auto &slot = instance();
    auto main = slot.eng;
    auto eng = slot.punch;
    if (!eng || !main || eng->shutting_down.load(std::memory_order_acquire)) {
      return reply;
    }
    {
      // 這個對象正在串流：場次的監看自己會重複打，不要再多開一組
      std::lock_guard lk(main->mu);
      if (!main->client_ip.empty() && main->client_ip == *ip) {
        reply.result = punch_e::watching;
        return reply;
      }
    }

    std::vector<std::thread> finished;
    {
      std::lock_guard lk(eng->mu);
      if (eng->shutting_down.load(std::memory_order_acquire)) {
        return reply;
      }
      finished = take_finished_workers(*eng);
      if (!eng->workers.empty()) {
        reply.result = punch_e::busy;  // 上一輪還沒做完：不排隊、也不算進頻率限制
      } else if (!g_punch_gate.allow(now_ms())) {
        reply.result = punch_e::rate_limited;
      } else {
        auto done = std::make_shared<std::atomic<bool>>(false);
        try {
          std::thread worker([eng, ip = *ip, done, quiet]() {
            try {
              punch_once(eng, ip, quiet);
            } catch (const std::exception &e) {
              if (log_ok(*eng)) {
                BOOST_LOG(error) << "[VIPLE-TS-PATH] punch failed: "sv << utf_utils::acp_to_utf8(e.what());
              }
            } catch (...) {
            }
            done->store(true, std::memory_order_release);
          });
          eng->workers.push_back(tracked_worker {std::move(worker), std::move(done)});
          reply.result = punch_e::started;
        } catch (const std::exception &) {
          reply.result = punch_e::unavailable;
        }
      }
    }
    join_threads(finished);
    return reply;
  }

  punch_reply_t request_punch(const std::string &client_ip) {
    return request_punch_impl(client_ip, false);
  }

  void keep_direct(const std::string &client_ip) {
    const auto ip = tailscale_cgnat_ipv4(client_ip);
    if (!ip) {
      return;
    }
    const auto now = now_ms();
    auto &m = keep_map();
    {
      std::lock_guard lk(m.mu);
      if (m.peers.size() >= k_keep_peers_max && !m.peers.contains(*ip)) {
        m.peers.erase(std::min_element(m.peers.begin(), m.peers.end(), [](const auto &a, const auto &b) {
          return a.second.last_ms < b.second.last_ms;
        }));
      }
      auto &k = m.peers[*ip];
      k.last_ms = now;
      if (now < k.next_ms) {
        return;
      }
      // 上一輪看到的路徑決定這一輪之後多久再來。不是直連：照 ts_retry 的間隔；直連或不知道：20 秒看一次
      if (k.path == 1) {
        k.relay.relay_seen(now);
        k.next_ms = now + std::max<std::int64_t>(k.relay.next_delay_ms(now), ts_retry::kFastIntervalMs);
      } else {
        k.relay.reset();
        // 第一輪做完才知道路徑：5 秒後再來一次，讓它依結果決定節奏
        k.next_ms = now + (k.first ? 5000 : k_keep_direct_ms);
        k.first = false;
      }
    }
    if (request_punch_impl(client_ip, true).result == punch_e::busy) {
      // 正在忙別的對象：這一輪沒做到，3 秒後再試，不要等滿一個間隔
      std::lock_guard lk(m.mu);
      if (auto it = m.peers.find(*ip); it != m.peers.end()) {
        it->second.next_ms = now + ts_retry::kFastIntervalMs;
      }
    }
  }

  std::uint64_t on_session_start(const std::string &client_ip) {
    const auto ip = tailscale_cgnat_ipv4(client_ip);
    if (!ip) {
      return 0;
    }
    auto &slot = instance();
    auto eng = slot.eng;
    if (!eng || eng->shutting_down.load(std::memory_order_acquire)) {
      return 0;
    }

    std::vector<std::thread> finished;
    std::uint64_t gen = 0;
    bool started = false;
    std::string start_error;
    std::string new_ip = *ip;
    {
      std::lock_guard lk(eng->mu);
      if (!eng->shutting_down.load(std::memory_order_acquire)) {
        // 順手收掉已經結束的舊監看。還在跑的留在清單裡，看到代號變了會自己停。
        finished = take_finished_workers(*eng);
        // §REVIEW-1215 R023：先在鎖內算出候選代號，等執行緒真的建立成功才發布 generation／client_ip；
        // 原本先加 generation 再建 thread，建構失敗的還原窗口會讓舊 watcher 看到新代號而自行結束，client_ip 也沒還原。
        auto next_gen = eng->generation.load(std::memory_order_acquire) + 1;
        if (next_gen == 0) {
          // 0 留給「沒有監看」，繞回時跳過。
          next_gen = 1;
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        auto gate = std::make_shared<std::atomic<bool>>(false);
        try {
          eng->workers.reserve(eng->workers.size() + 1);
          std::thread worker([eng, next_gen, ip = *ip, done, gate]() {
            // 等 on_session_start 在鎖內發布新世代與 client_ip 後才開始，避免搶先看到舊 generation 就結束
            while (!gate->load(std::memory_order_acquire)) {
              std::this_thread::yield();
            }
            try {
              try {
                watch_session(eng, next_gen, ip);
              } catch (const std::exception &e) {
                if (log_ok(*eng)) {
                  BOOST_LOG(error) << "[VIPLE-TS-PATH] watcher failed: "sv << utf_utils::acp_to_utf8(e.what());
                }
              } catch (...) {
                if (log_ok(*eng)) {
                  BOOST_LOG(error) << "[VIPLE-TS-PATH] watcher failed"sv;
                }
              }
            } catch (...) {
            }
            done->store(true, std::memory_order_release);
          });
          eng->workers.push_back(tracked_worker {std::move(worker), std::move(done)});
          gen = next_gen;
          eng->generation.store(gen, std::memory_order_release);
          eng->client_ip.swap(new_ip);
          gate->store(true, std::memory_order_release);
          started = true;
        } catch (const std::exception &e) {
          // 執行緒沒生出來：世代與 client_ip 都還沒動過，舊監看繼續。
          start_error = utf_utils::acp_to_utf8(e.what());
        }
      }
    }
    // 先叫醒還在睡的舊監看，再 join 已經結束的。join 不擋這次叫醒。
    if (started) {
      eng->cv.notify_all();
    }
    join_threads(finished);
    if (!start_error.empty() && log_ok(*eng)) {
      BOOST_LOG(warning) << "[VIPLE-TS-PATH] failed to start watcher: "sv << start_error;
    }
    return started ? gen : 0;
  }

  void on_session_end(std::uint64_t gen) {
    if (gen == 0) {
      return;
    }
    auto &slot = instance();
    auto eng = slot.eng;
    if (!eng) {
      return;
    }
    {
      std::lock_guard lk(eng->mu);
      if (eng->shutting_down.load(std::memory_order_acquire)) {
        return;
      }
      // 只有仍是目前這一次才停。新的 session 已經換成別的代號就不要動。
      if (eng->generation.load(std::memory_order_acquire) != gen) {
        return;
      }
      eng->generation.fetch_add(1, std::memory_order_acq_rel);
      eng->client_ip.clear();
    }
    clear_relay_gen(gen);  // §TS-RELAY-RATE
    eng->cv.notify_all();
  }

  std::uint64_t direct_upgrade_count() {
    return g_direct_upgrades.load(std::memory_order_relaxed);
  }
  bool stops_when_locked() {
#ifdef _WIN32
    const auto eng = instance().punch;  // 代號固定是 0，只有關機會中斷
    const auto cli = find_cli();
    if (!eng || cli.empty()) {
      return false;
    }
    const auto r = run_cmd(*eng, 0, cli, {"debug", "prefs"});
    return r.launched && r.exit_code == 0 && tailscale_cli::stops_when_locked(r.stdout_text);
#else
    return false;  // tailscaled 是系統服務，跟登入狀態無關
#endif
  }

}  // namespace tailscale_path
