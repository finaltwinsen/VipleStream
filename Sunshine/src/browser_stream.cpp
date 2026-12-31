/**
 * @file src/browser_stream.cpp
 * @brief §BROWSER：啟動與監看瀏覽器閘道、配對碼、驗證器與裝置清單。說明見 browser_stream.h。
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/rand.h>

// local includes
#include "browser_otp.h"
#include "browser_policy.h"
#include "browser_sandbox.h"
#include "browser_stream.h"
#include "config.h"
#include "crypto.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#include "state_file.h"

#ifdef _WIN32
  // platform includes
  #include <Windows.h>
  #include <aclapi.h>
  #include <sddl.h>

  #include "platform/windows/browser_firewall.h"
  #include "platform/windows/config_acl.h"
  #include "platform/windows/misc.h"
#elif defined(__linux__)
  #include <fcntl.h>
  #include <poll.h>
  #include <signal.h>
  #include <sys/eventfd.h>
  #include <sys/prctl.h>
  #include <sys/stat.h>
  #include <sys/syscall.h>
  #include <sys/wait.h>
  #include <unistd.h>

  #if defined(SUNSHINE_BUILD_PORTABLE)
    #include "platform/linux/portable.h"
  #endif

extern char **environ;
#endif

#if defined(_WIN32) || defined(__linux__)
  #define VIPLE_BROWSER_SUPPORTED 1
#else
  #define VIPLE_BROWSER_SUPPORTED 0
#endif

namespace fs = std::filesystem;
using namespace std::literals;

namespace browser_stream {
  namespace policy = browser_policy;

  namespace {
    using steady = std::chrono::steady_clock;

    constexpr auto k_stop_grace = 2s;  // 關掉 stdin 之後等它自己結束多久（整個 server 關機有 10 秒上限）
    constexpr auto k_kill_wait = 1s;
    constexpr std::uintmax_t k_max_device_file = 4096;
    constexpr std::size_t k_max_devices = 256;

    // ── 小工具 ──────────────────────────────────────────────────────────────

    std::string utf8(const fs::path &p) {
      const auto s = p.u8string();
      return {reinterpret_cast<const char *>(s.data()), s.size()};
    }

    std::string to_hex(const unsigned char *data, std::size_t n) {
      static constexpr char digits[] = "0123456789abcdef";
      std::string out;
      out.reserve(n * 2);
      for (std::size_t i = 0; i < n; ++i) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 15]);
      }
      return out;
    }

    template<std::size_t N>
    bool random_bytes(std::array<unsigned char, N> &out) {
      return RAND_bytes(out.data(), static_cast<int>(out.size())) == 1;
    }

    std::int64_t unix_now() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    fs::path browser_dir() {
      return platf::appdata() / "browser";
    }

    // ── 設定目錄裡的檔案 ────────────────────────────────────────────────────

#ifdef _WIN32
    /**
     * 安裝目錄的 config\ 繼承 Program Files 的 ACL，本機的一般使用者讀得到。pair.json 裡是 8 位數配對碼的加鹽雜湊，
     * 一億種組合幾秒就試得完——讀得到檔案就等於知道配對碼。所以整個 browser\ 只留 SYSTEM 與 Administrators，
     * 裡面的檔案（閘道建立的裝置檔也是）跟著繼承。閘道以 LocalService 執行（browser_sandbox.h）：這一層只給它讀，
     * 加上刪掉用過的 pair.json；寫入只給 devices\\，它就換不掉 server 要寫的檔案。
     * 要不要收緊沿用 config_acl 的身分規則：不是由服務管理的設定目錄（開發機的可攜執行）不動，否則執行的人自己也讀不到。
     */
    void protect_dir(const fs::path &dir, const wchar_t *sddl) {
      if (platf::config_acl::new_secret_file_sd(platf::appdata() / "browser.probe").empty()) {
        return;
      }
      PSECURITY_DESCRIPTOR sd = nullptr;
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) {
        BOOST_LOG(warning) << "[VIPLE-BROWSER] could not build the directory permissions ("sv << GetLastError() << ')';
        return;
      }
      BOOL present = FALSE;
      BOOL defaulted = FALSE;
      PACL dacl = nullptr;
      DWORD rc = ERROR_INVALID_ACL;
      if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present && dacl) {
        std::wstring path = dir.wstring();
        rc = SetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
      }
      LocalFree(sd);
      if (rc != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "[VIPLE-BROWSER] could not restrict the browser directory permissions ("sv << rc << ')';
      }
    }
#endif

    /// 建好 browser\ 與 browser\devices\，只有 server 的身分（與管理員）能進去
    bool ensure_dirs() {
      const auto dir = browser_dir();
      std::error_code ec;
#ifndef _WIN32
      for (const auto &d : {dir, dir / "devices"}) {
        fs::create_directories(d, ec);
        // 目錄可能是舊的或使用者自己建的：每次都收成 0700，不靠當時的 umask
        fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (ec) {
          return false;
        }
      }
#else
      fs::create_directories(dir, ec);
      if (ec && !fs::is_directory(dir)) {
        return false;
      }
      protect_dir(dir, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200a9;;;LS)(A;OIIO;0x1300a9;;;LS)");
      fs::create_directories(dir / "devices", ec);
      protect_dir(dir / "devices", L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1201bf;;;LS)(A;OICIIO;0x1301bf;;;LS)");
#endif
      return fs::is_directory(dir / "devices", ec);
    }

    /// 先寫暫存檔再改名：閘道隨時可能在讀，不能讓它看到寫了一半的內容
    bool write_private_file(const fs::path &file, const std::string &text) {
      auto tmp = file;
      tmp += ".tmp";
      std::error_code ec;
      fs::remove(tmp, ec);
#ifndef _WIN32
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0) {
        return false;
      }
      std::size_t done = 0;
      while (done < text.size()) {
        const auto n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          break;
        }
        done += static_cast<std::size_t>(n);
      }
      const bool closed = ::close(fd) == 0;
      if (done != text.size() || !closed) {
        fs::remove(tmp, ec);
        return false;
      }
      fs::rename(tmp, file, ec);
      if (ec) {
        std::error_code ignore;
        fs::remove(tmp, ignore);
        return false;
      }
      return true;
#else
      {
        std::ofstream out {tmp, std::ios::binary | std::ios::trunc};
        out << text;
        out.close();
        if (!out) {
          fs::remove(tmp, ec);
          return false;
        }
      }
      // 閘道正好開著 pair.json 讀的那一瞬間換不上去，稍等再試
      for (int i = 0; i < 10; ++i) {
        if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
          return true;
        }
        std::this_thread::sleep_for(30ms);
      }
      fs::remove(tmp, ec);
      return false;
#endif
    }

    /**
     * 只給 server 自己讀的檔案（驗證器的密鑰）：放在設定目錄，不放 browser\\，閘道的身分與 Landlock 規則都讀不到那裡。
     * 設定目錄繼承 Program Files 的權限，一般使用者與 LocalService 讀得到，所以 Windows 上建檔時就帶收緊的權限；
     * 該收緊卻建不出來就算失敗，不退回繼承的權限。寫完要確實落到磁碟：斷電後退回舊的內容等於用過的碼又能再用。
     */
    bool write_server_only_file(const fs::path &file, const std::string &text) {
      auto tmp = file;
      tmp += ".tmp";
#ifdef _WIN32
      DeleteFileW(tmp.c_str());
      auto sd = platf::config_acl::new_secret_file_sd(tmp);
      if (sd.empty() && platf::is_running_as_system()) {
        return false;  // 空的在一般身分是「照舊繼承」；服務身分拿到空的就是建不出來
      }
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd.empty() ? nullptr : sd.data(), FALSE};
      const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) {
        return false;
      }
      DWORD written = 0;
      const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() && FlushFileBuffers(h);
      CloseHandle(h);
      // 防毒或備份程式正好開著檔案時換不上去，稍等再試
      for (int i = 0; ok && i < 10; ++i) {
        if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
          return true;
        }
        std::this_thread::sleep_for(30ms);
      }
      DeleteFileW(tmp.c_str());
      return false;
#else
      ::unlink(tmp.c_str());
      const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0) {
        return false;
      }
      std::size_t done = 0;
      while (done < text.size()) {
        const auto n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          break;
        }
        done += static_cast<std::size_t>(n);
      }
      const bool synced = done == text.size() && ::fsync(fd) == 0;
      if (::close(fd) != 0 || !synced || ::rename(tmp.c_str(), file.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
      }
      // 改名本身也要落到磁碟；做不到時新內容已經換上，這次執行期間仍然有效
      if (const int dir = ::open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dir >= 0) {
        ::fsync(dir);
        ::close(dir);
      }
      return true;
#endif
    }

    /// 讀不到、超過 max 都回 nullopt；空檔回空字串。§REVIEW-1223 R3-M1：先看大小與種類再開檔（資料夾在這裡就擋下），而且一定
    /// 用 istream::read：它把讀取錯誤轉成 badbit，istreambuf_iterator 會丟例外（同 state_file.cpp 的 slurp()）
    std::optional<std::string> read_limited(const fs::path &file, std::uintmax_t max) {
      std::error_code ec;
      const auto size = fs::file_size(file, ec);
      if (ec || size > max) {
        return std::nullopt;
      }
      std::ifstream in {file, std::ios::binary};
      if (!in.is_open()) {
        return std::nullopt;
      }
      std::string text(static_cast<std::size_t>(max) + 1, '\0');
      in.read(text.data(), static_cast<std::streamsize>(text.size()));
      text.resize(static_cast<std::size_t>(in.gcount()));
      if (in.bad() || text.size() < size || text.size() > max) {
        return std::nullopt;
      }
      return text;
    }

    std::optional<std::string> read_small_file(const fs::path &file) {
      return read_limited(file, k_max_device_file);
    }

    // ── 閘道的啟動資料 ──────────────────────────────────────────────────────

    /// 前端檔案的目錄（Web UI 也在同一個 assets 底下）
    fs::path assets_dir() {
#if defined(SUNSHINE_BUILD_PORTABLE) && defined(__linux__) && !defined(SUNSHINE_ASSETS_DIR)
      return fs::path {portable_asset("/browser")};
#else
      return fs::absolute(fs::path {SUNSHINE_ASSETS_DIR} / "browser");
#endif
    }

    fs::path gateway_exe() {
#ifdef _WIN32
      std::array<wchar_t, 32768> buf {};
      const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
      if (n == 0 || n >= buf.size()) {
        return {};
      }
      return fs::path {std::wstring {buf.data(), n}}.parent_path() / L"viplestream-browser.exe";
#elif defined(__linux__)
      // 套件更新換掉執行檔之後，/proc/self/exe 的檔名會多一段 " (deleted)"；這裡只取目錄，不受影響
      std::error_code ec;
      const auto self = fs::read_symlink("/proc/self/exe", ec);
      if (ec) {
        return {};
      }
      const auto bin = self.parent_path();
      for (const auto &p : {bin / "viplestream-browser", bin.parent_path() / "lib" / "viplestream" / "viplestream-browser"}) {
        if (fs::is_regular_file(p, ec)) {
          return p;
        }
      }
      return bin / "viplestream-browser";
#else
      return {};
#endif
    }

    /// 憑證與私鑰由 server 讀好交給閘道：它沒有權限讀設定資料夾
    class tls_files_t {
    public:
      tls_files_t() {
        const auto &s = config::sunshine;
        own_ = !s.browser_cert.empty() && !s.browser_pkey.empty();
        if (own_) {
          cert_ = path_of(s.browser_cert);
          key_ = path_of(s.browser_pkey);
          stamp_ = stamp();
        }
      }

      /// 讀不到時回說明，out 不動
      std::optional<std::string> read(nlohmann::json &out) const {
        if (!own_) {
          return read_builtin(out);
        }
        for (const auto &[file, name] : {std::pair {&cert_, "certPem"}, std::pair {&key_, "keyPem"}}) {
          auto text = read_limited(*file, k_max_pem);
          if (!text || text->empty()) {
            return name == "certPem"sv ? "the certificate file could not be read" : "the private key file could not be read";
          }
          auto pem = policy::pem_blocks(*text);
          OPENSSL_cleanse(text->data(), text->size());
          if (pem.empty()) {
            return name == "certPem"sv ? "the certificate file is not in PEM format" : "the private key file is not in PEM format";
          }
          if (pem.find("ENCRYPTED") != std::string::npos) {
            return "the private key file is protected with a password; remove the password first";
          }
          out[name] = pem;
          OPENSSL_cleanse(pem.data(), pem.size());
        }
        return std::nullopt;
      }

      /// 憑證續期後換了檔案：讀到新的內容時回 true。讀不到就記一行，下次再試
      bool renewed(nlohmann::json &out) {
        const auto now = stamp();
        if (!own_ || now == stamp_) {
          return false;
        }
        if (const auto why = read(out)) {
          if (now != warned_) {
            warned_ = now;
            BOOST_LOG(warning) << "[VIPLE-BROWSER] the certificate files changed but "sv << *why << "; still using the previous ones"sv;
          }
          return false;
        }
        stamp_ = now;
        BOOST_LOG(info) << "[VIPLE-BROWSER] certificate files changed; handing them to the gateway"sv;
        return true;
      }

    private:
      static constexpr std::uintmax_t k_max_pem = 20 * 1024;  // 整條憑證鏈也用不到；兩個加起來要放得進 64 KB 的管線

      /**
       * 沒有設定憑證時用閘道自己的一組自簽憑證。不用 server 的那一組：它同時是配對與 Web UI 的身分，
       * 閘道的記憶體一旦外洩，別人就能對所有配對過的用戶端冒充這台主機，只能全部重新配對。
       */
      static std::optional<std::string> read_builtin(nlohmann::json &out) {
        const auto file = platf::appdata() / "browser_tls.json";
        const auto usable = [](const std::string &text) {
          const auto j = nlohmann::json::parse(text, nullptr, false);
          for (const auto *name : {"certPem", "keyPem"}) {
            if (!j.is_object() || !j.contains(name) || !j[name].is_string() || policy::pem_blocks(j[name].get_ref<const std::string &>()).empty()) {
              return false;
            }
          }
          return true;
        };
        auto loaded = state_file::load(file, usable);
        if (loaded.from == state_file::source_e::none) {
          if (loaded.unreadable) {
            return "browser_tls.json in the config folder could not be read";
          }
          auto creds = crypto::gen_creds("VipleStream Browser"sv, 2048);
          loaded.text = nlohmann::json {{"certPem", creds.x509}, {"keyPem", creds.pkey}}.dump(2);
          OPENSSL_cleanse(creds.pkey.data(), creds.pkey.size());
          std::string why;
          if (!usable(loaded.text) || !state_file::store(file, loaded.text, usable, why)) {
            BOOST_LOG(error) << "[VIPLE-BROWSER] could not save the browser certificate: "sv << why;
            return "a certificate for the browser page could not be created";
          }
          BOOST_LOG(info) << "[VIPLE-BROWSER] created a certificate for the browser page"sv;
        }
        const auto j = nlohmann::json::parse(loaded.text, nullptr, false);
        out["certPem"] = j["certPem"];
        out["keyPem"] = j["keyPem"];
        OPENSSL_cleanse(loaded.text.data(), loaded.text.size());
        return std::nullopt;
      }

      static fs::path path_of(const std::string &value) {
        try {
          fs::path p {value};
          return p.is_relative() ? platf::appdata() / p : p;
        } catch (const std::exception &) {
          return {};  // §REVIEW-1223 R3-M1：設定檔不是 UTF-8 時路徑轉不過去；當成讀不到，照樣有說明
        }
      }

      std::pair<fs::file_time_type, fs::file_time_type> stamp() const {
        std::error_code ec;
        auto a = fs::last_write_time(cert_, ec);
        auto b = fs::last_write_time(key_, ec);
        return {a, b};
      }

      fs::path cert_;
      fs::path key_;
      bool own_ = false;
      std::pair<fs::file_time_type, fs::file_time_type> stamp_;
      std::pair<fs::file_time_type, fs::file_time_type> warned_;
    };

    std::string launch_json(const std::string &token, nlohmann::json j) {
      const auto &s = config::sunshine;
      j["port"] = net::map_port(policy::k_port_offset);
      j["httpPort"] = net::map_port(0);
      j["token"] = token;
      j["stateDir"] = utf8(browser_dir());
      j["assetsDir"] = utf8(assets_dir());
      j["logLevel"] = std::clamp(s.min_log_level, 0, 5);
      j["version"] = PROJECT_VERSION;
      j["addressFamily"] = s.address_family == "both" ? "both" : "ipv4";
      // 路徑裡萬一有不合法的 UTF-8，換成替代字元讓閘道回報找不到檔案，不要在這裡丟例外
      return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    }

    void log_gateway_line(const policy::log_line_t &line) {
      switch (line.level) {
        case 0:
          BOOST_LOG(verbose) << "[VIPLE-BROWSER] gateway: "sv << line.text;
          break;
        case 1:
          BOOST_LOG(debug) << "[VIPLE-BROWSER] gateway: "sv << line.text;
          break;
        case 2:
          BOOST_LOG(info) << "[VIPLE-BROWSER] gateway: "sv << line.text;
          break;
        case 3:
          BOOST_LOG(warning) << "[VIPLE-BROWSER] gateway: "sv << line.text;
          break;
        default:
          // 閘道的 fatal 是「閘道跑不下去」，server 本身沒事；記成 error，首頁才不會把它當成 server 的致命錯誤
          BOOST_LOG(error) << "[VIPLE-BROWSER] gateway: "sv << line.text;
          break;
      }
    }

#if VIPLE_BROWSER_SUPPORTED
    // ── 子行程 ──────────────────────────────────────────────────────────────

    /// 叫醒正在等閘道的監看執行緒（關機、開關切換）
    class waker_t {
    public:
  #ifdef _WIN32
      waker_t():
          h_ {CreateEventW(nullptr, FALSE, FALSE, nullptr)} {
      }

      ~waker_t() {
        if (h_) {
          CloseHandle(h_);
        }
      }

      void wake() {
        if (h_) {
          SetEvent(h_);
        }
      }

      HANDLE handle() const {
        return h_;
      }

    private:
      HANDLE h_;
  #else
      waker_t():
          fd_ {::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)} {
      }

      ~waker_t() {
        if (fd_ >= 0) {
          ::close(fd_);
        }
      }

      void wake() {
        const std::uint64_t one = 1;
        [[maybe_unused]] const auto n = ::write(fd_, &one, sizeof(one));
      }

      void drain() {
        std::uint64_t v = 0;
        [[maybe_unused]] const auto n = ::read(fd_, &v, sizeof(v));
      }

      int handle() const {
        return fd_;
      }

    private:
      int fd_;
  #endif
      waker_t(const waker_t &) = delete;
      waker_t &operator=(const waker_t &) = delete;
    };

    /**
     * @brief 一個閘道行程：stdin／stdout 接管線，跟 server 同生共死。
     *
     * 用 server 自己的身分執行（不是登入中的使用者）：沒有人登入時也要能連進來。
     * 不留孤兒有兩層：stdin 關閉時它自己結束；server 直接當掉或被強制結束時由作業系統收
     *（Windows 是 Job Object，Linux 是 PR_SET_PDEATHSIG）。
     * 除了三個標準控制代碼之外什麼都不讓它繼承。
     */
    class child_t {
    public:
      child_t() = default;
      child_t(const child_t &) = delete;
      child_t &operator=(const child_t &) = delete;

      ~child_t() {
        kill();
        close_all();
      }

      enum class step_e {
        running,
        exited
      };

  #ifdef _WIN32
      bool start(const fs::path &exe, const std::string &input, std::string &err) {
        HANDLE in_r = nullptr;
        HANDLE out_w = nullptr;
        LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
        bool attrs_ready = false;
        const auto cleanup = [&]() {
          for (HANDLE h : {in_r, out_w}) {
            if (h) {
              CloseHandle(h);
            }
          }
          if (attrs) {
            if (attrs_ready) {
              DeleteProcThreadAttributeList(attrs);
            }
            HeapFree(GetProcessHeap(), 0, attrs);
          }
        };
        const auto fail = [&](const char *what) {
          err = std::string {what} + " failed (" + std::to_string(GetLastError()) + ')';
          cleanup();
          return false;
        };

        // 兩條管線都先建成不可繼承，只有子行程那一端在 CreateProcess 之前才打開：server 同時也在開別的子行程，
        // 我們這一端漏出去的話，server 結束後 stdin 還被別人握著，閘道就收不到「server 不在了」。
        // stdout 給 256 KB：這裡每 250 ms 收一次，管線滿了會卡住閘道的即時執行緒。
        if (!CreatePipe(&in_r, &stdin_w_, nullptr, 64 * 1024) || !CreatePipe(&stdout_r_, &out_w, nullptr, 256 * 1024)) {
          return fail("CreatePipe");
        }
        // 啟動資料先寫進管線（遠小於緩衝，不會卡）；token 走 stdin，不出現在命令列與環境變數
        DWORD written = 0;
        if (!WriteFile(stdin_w_, input.data(), static_cast<DWORD>(input.size()), &written, nullptr) || written != input.size()) {
          return fail("WriteFile");
        }
        if (!SetHandleInformation(in_r, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) || !SetHandleInformation(out_w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
          return fail("SetHandleInformation");
        }

        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
        if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &size)) {
          return fail("attribute list");
        }
        attrs_ready = true;
        HANDLE inherit[2] = {in_r, out_w};
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr)) {
          return fail("handle list");
        }

        HANDLE token = nullptr;  // 空的＝沿用自己的身分
        if (!sandbox::gateway_token(token, err)) {
          cleanup();
          return false;
        }
        struct closer_t {
          void operator()(void *h) const {
            CloseHandle(h);
          }
        };

        const std::unique_ptr<void, closer_t> token_owner {token};
        confinement_ = token ? "LocalService" : "server-account";

        // job 要在行程開始跑之前就綁好，所以先暫停著建
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        if (!job_ || !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
          return fail("job object");
        }

        STARTUPINFOEXW si {};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in_r;
        si.StartupInfo.hStdOutput = out_w;
        si.StartupInfo.hStdError = out_w;
        si.lpAttributeList = attrs;
        const std::wstring app = exe.wstring();
        std::wstring cmd = L"\"" + app + L"\"";
        const std::wstring dir = exe.parent_path().wstring();
        // 影音經過它轉送，遊戲吃滿 CPU 時不能排在遊戲後面（server 自己的串流執行緒也是提高的）
        DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | ABOVE_NORMAL_PRIORITY_CLASS;
        PROCESS_INFORMATION pi {};
        // 不要指到 server 所在的使用者桌面；空字串＝用它自己登入工作階段的
        wchar_t own_desktop[] = L"";
        if (token) {
          si.StartupInfo.lpDesktop = own_desktop;
          // server 在服務給它的 job 裡，同一個 job 不能跨工作階段：不脫離就被拒絕存取。server 結束時由上面自己的 job 收掉它
          flags |= CREATE_BREAKAWAY_FROM_JOB;
        }
        const BOOL created = token ? CreateProcessAsUserW(token, app.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.c_str(), &si.StartupInfo, &pi) :
                                     CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.c_str(), &si.StartupInfo, &pi);
        if (!created) {
          return fail("CreateProcess");
        }
        process_ = pi.hProcess;
        pid_ = pi.dwProcessId;
        if (!AssignProcessToJobObject(job_, process_)) {
          err = "AssignProcessToJobObject failed (" + std::to_string(GetLastError()) + ')';
          TerminateProcess(process_, 1);
          CloseHandle(pi.hThread);
          cleanup();
          return false;
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        cleanup();  // 子行程那一端的控制代碼
        return true;
      }

      /// 等到行程結束、被叫醒或逾時，順便收 stdout
      template<class F>
      step_e step(waker_t &waker, std::chrono::milliseconds timeout, F &&on_data) {
        HANDLE waits[2] = {process_, waker.handle()};
        const DWORD ms = static_cast<DWORD>(std::min<long long>(timeout.count(), 250));  // 匿名管線不能拿來等，只好定時看
        const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, ms);
        const bool exited = rc == WAIT_OBJECT_0 || (rc == WAIT_FAILED && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0);
        if (rc == WAIT_FAILED) {
          std::this_thread::sleep_for(50ms);  // 不該發生；避免空轉
        }
        std::array<char, 4096> buf;
        DWORD avail = 0;
        while (PeekNamedPipe(stdout_r_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
          DWORD got = 0;
          if (!ReadFile(stdout_r_, buf.data(), std::min<DWORD>(avail, buf.size()), &got, nullptr) || got == 0) {
            break;
          }
          on_data(std::string_view {buf.data(), got});
        }
        if (!exited) {
          return step_e::running;
        }
        DWORD code = 0;
        exit_code_ = GetExitCodeProcess(process_, &code) ? std::optional<int> {static_cast<int>(code)} : std::nullopt;
        exited_ = true;
        return step_e::exited;
      }

      /// 再給閘道一行資料（憑證換新）。它一直在讀，不會塞住
      void send(const std::string &line) {
        DWORD written = 0;
        if (stdin_w_) {
          WriteFile(stdin_w_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
      }

      void close_stdin() {
        close_handle(stdin_w_);
      }

      void kill() {
        if (exited_ || !process_) {
          return;
        }
        if (!job_ || !TerminateJobObject(job_, 1)) {
          TerminateProcess(process_, 1);
        }
      }

    private:
      static void close_handle(HANDLE &h) {
        if (h) {
          CloseHandle(h);
          h = nullptr;
        }
      }

      void close_all() {
        close_handle(stdin_w_);
        close_handle(stdout_r_);
        close_handle(process_);
        close_handle(job_);
      }

      HANDLE process_ = nullptr;
      HANDLE job_ = nullptr;
      HANDLE stdin_w_ = nullptr;
      HANDLE stdout_r_ = nullptr;

  #else
      bool start(const fs::path &exe, const std::string &input, std::string &err) {
        int in[2] = {-1, -1};
        int out[2] = {-1, -1};
        const auto fail = [&](const char *what) {
          err = std::string {what} + ": " + std::strerror(errno);
          for (int fd : {in[0], in[1], out[0], out[1]}) {
            if (fd >= 0) {
              ::close(fd);
            }
          }
          return false;
        };
        if (::pipe2(in, O_CLOEXEC) != 0 || ::pipe2(out, O_CLOEXEC) != 0) {
          return fail("pipe");
        }
        // 啟動資料在 fork 之前就寫好：讀的那一端這時還在自己手上，不會收到 SIGPIPE（server 沒有忽略它）。
        // 遠小於管線緩衝，不會卡。token 走 stdin，不出現在命令列與環境變數。
        std::size_t done = 0;
        while (done < input.size()) {
          const auto n = ::write(in[1], input.data() + done, input.size() - done);
          if (n < 0 && errno == EINTR) {
            continue;
          }
          if (n <= 0) {
            return fail("write");
          }
          done += static_cast<std::size_t>(n);
        }

        const std::string path = exe.string();
        std::string arg0 = path;
        char *argv[] = {arg0.data(), nullptr};
        const auto rules = sandbox::prepare(exe, assets_dir(), browser_dir());
        if (rules.failed()) {
          return fail("landlock_create_ruleset");
        }
        // server 的環境變數裡有工作階段匯流排的位址之類的東西，閘道只需要這幾個
        std::vector<std::string> env;
        for (const char *name : {"PATH", "LANG", "LC_ALL", "LC_CTYPE", "TZ", "LD_LIBRARY_PATH", "RES_OPTIONS"}) {
          if (const char *value = std::getenv(name)) {
            env.push_back(std::string {name} + '=' + value);
          }
        }
        std::vector<char *> envp;
        for (auto &e : env) {
          envp.push_back(e.data());
        }
        envp.push_back(nullptr);
        confinement_ = "server-account landlock=" + (rules.fd >= 0 ? std::to_string(rules.abi) : "unavailable"s);
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        if (pid != 0 && rules.fd >= 0) {
          ::close(rules.fd);
        }
        if (pid < 0) {
          return fail("fork");
        }
        if (pid == 0) {
          // fork 之後、exec 之前只能用 async-signal-safe 的呼叫
          ::setpgid(0, 0);  // 終端機的 Ctrl+C 只給 server，由 server 負責收它
          // 跟著「開它的那條執行緒」一起結束：監看執行緒活到閘道結束之後，所以等於跟著 server 行程
          ::prctl(PR_SET_PDEATHSIG, SIGKILL);
          if (::getppid() != parent) {
            ::_exit(127);  // 上一行生效之前 server 就已經不在了
          }
          if (::dup2(in[0], 0) < 0 || ::dup2(out[1], 1) < 0 || ::dup2(out[1], 2) < 0) {
            ::_exit(127);
          }
          if (!sandbox::enter(rules)) {
            ::_exit(127);
          }
          // server 的 socket 與檔案有些沒有 O_CLOEXEC，全部關掉
          if (::syscall(SYS_close_range, 3u, ~0u, 0u) != 0) {
            for (int fd = 3; fd < 65536; ++fd) {
              ::close(fd);
            }
          }
          struct sigaction dfl {};
          dfl.sa_handler = SIG_DFL;
          for (int s : {SIGPIPE, SIGCHLD, SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
            ::sigaction(s, &dfl, nullptr);
          }
          sigset_t none;
          sigemptyset(&none);
          ::sigprocmask(SIG_SETMASK, &none, nullptr);
          ::execve(path.c_str(), argv, envp.data());
          ::_exit(127);
        }
        ::close(in[0]);
        ::close(out[1]);
        stdin_w_ = in[1];
        stdout_r_ = out[0];
        ::fcntl(stdout_r_, F_SETFL, O_NONBLOCK);
        pid_ = pid;
        return true;
      }

      /// 等到有輸出、行程結束、被叫醒或逾時
      template<class F>
      step_e step(waker_t &waker, std::chrono::milliseconds timeout, F &&on_data) {
        // stdout 關了就要靠定時看行程有沒有結束
        const int ms = static_cast<int>(std::min<long long>(timeout.count(), stdout_r_ >= 0 ? 1000 : 100));
        pollfd fds[2] = {{waker.handle(), POLLIN, 0}, {stdout_r_, POLLIN, 0}};
        const int n = ::poll(fds, stdout_r_ >= 0 ? 2 : 1, ms);
        if (n > 0 && (fds[0].revents & POLLIN)) {
          waker.drain();
        }
        const auto read_all = [&]() {
          std::array<char, 4096> buf;
          while (stdout_r_ >= 0) {
            const auto got = ::read(stdout_r_, buf.data(), buf.size());
            if (got > 0) {
              on_data(std::string_view {buf.data(), static_cast<std::size_t>(got)});
            } else if (got < 0 && errno == EINTR) {
              continue;
            } else if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
              break;
            } else {
              ::close(stdout_r_);
              stdout_r_ = -1;
            }
          }
        };
        read_all();

        int st = 0;
        const pid_t w = ::waitpid(pid_, &st, WNOHANG);
        if (w == 0 || (w < 0 && errno == EINTR)) {
          return step_e::running;
        }
        read_all();  // waitpid 之前最後寫的那幾行
        exited_ = true;
        if (w == pid_) {
          exit_code_ = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        }
        // ECHILD：別處的 waitpid(-1) 先收走了，結束碼不明
        return step_e::exited;
      }

      /// 再給閘道一行資料（憑證換新）。它一直在讀，不會塞住；閘道剛好結束時管線已斷，擋下 SIGPIPE
      void send(const std::string &line) {
        if (stdin_w_ < 0) {
          return;
        }
        sigset_t pipe_only;
        sigset_t old;
        sigemptyset(&pipe_only);
        sigaddset(&pipe_only, SIGPIPE);
        ::pthread_sigmask(SIG_BLOCK, &pipe_only, &old);
        bool broken = false;
        for (std::size_t done = 0; done < line.size();) {
          const auto n = ::write(stdin_w_, line.data() + done, line.size() - done);
          if (n < 0 && errno == EINTR) {
            continue;
          }
          if (n <= 0) {
            broken = errno == EPIPE;
            break;
          }
          done += static_cast<std::size_t>(n);
        }
        if (broken) {
          const timespec none {};
          ::sigtimedwait(&pipe_only, nullptr, &none);  // 收掉剛才那一個，恢復遮罩之後才不會被它結束
        }
        ::pthread_sigmask(SIG_SETMASK, &old, nullptr);
      }

      void close_stdin() {
        if (stdin_w_ >= 0) {
          ::close(stdin_w_);
          stdin_w_ = -1;
        }
      }

      void kill() {
        if (exited_ || pid_ <= 0) {
          return;
        }
        ::kill(-pid_, SIGKILL);
        ::kill(pid_, SIGKILL);
      }

    private:
      void close_all() {
        close_stdin();
        if (stdout_r_ >= 0) {
          ::close(stdout_r_);
          stdout_r_ = -1;
        }
        if (!exited_ && pid_ > 0) {
          ::waitpid(pid_, nullptr, 0);  // 已經送過 SIGKILL，不會等很久；不收的話會留下殭屍行程
        }
      }

      int stdin_w_ = -1;
      int stdout_r_ = -1;
  #endif

    public:
      long long pid() const {
        return static_cast<long long>(pid_);
      }

      /// 以什麼身分與限制執行，寫 log 用
      const std::string &confinement() const {
        return confinement_;
      }

      /// 只有 step() 回 exited 之後才有意義；空的是「不知道」
      std::optional<int> exit_code() const {
        return exit_code_;
      }

    private:
  #ifdef _WIN32
      DWORD pid_ = 0;
  #else
      pid_t pid_ = -1;
  #endif
      std::string confinement_;
      bool exited_ = false;
      std::optional<int> exit_code_;
    };
#endif  // VIPLE_BROWSER_SUPPORTED

    // ── 監看 ────────────────────────────────────────────────────────────────

    class manager_t {
    public:
      void service_start() {
        std::lock_guard lk {mtx_};
        service_ = true;
        stopping_ = false;
        enabled_ = config::sunshine.browser_stream;
        ensure_thread_locked();
      }

      void service_stop() {
        std::thread t;
        {
          std::lock_guard lk {mtx_};
          service_ = false;
          stopping_ = true;
          t = std::move(thread_);
          notify_locked();
        }
        if (t.joinable()) {
          t.join();
        }
      }

      void server_listening() {
        std::lock_guard lk {mtx_};
        server_listening_ = true;
        cv_.notify_all();
      }

      void set_enabled(bool enabled) {
        std::lock_guard lk {mtx_};
        if (enabled_ == enabled) {
          return;
        }
        enabled_ = enabled;
        // 關掉再打開也要重新檢查（使用者可能剛修好憑證或補上檔案），執行緒靠這個值分辨「又切換過一次」
        ++generation_;
        ensure_thread_locked();
        notify_locked();
      }

      void fill(status_t &out) {
        std::lock_guard lk {mtx_};
        out.enabled = service_ ? enabled_ : config::sunshine.browser_stream;
        out.state = !VIPLE_BROWSER_SUPPORTED ? "unsupported" : (out.enabled ? state_ : "disabled");
      }

      bool token_matches(std::string_view provided) {
        std::lock_guard lk {mtx_};
        return !token_.empty() && provided.size() == token_.size() && CRYPTO_memcmp(provided.data(), token_.data(), token_.size()) == 0;
      }

    private:
      void ensure_thread_locked() {
#if VIPLE_BROWSER_SUPPORTED
        if (service_ && enabled_ && !thread_.joinable()) {
          state_ = "starting";
          waker_ = std::make_unique<waker_t>();
          thread_ = std::thread {[this]() {
            platf::set_thread_name("browser_stream");
            run();
          }};
        }
#else
        if (service_ && enabled_) {
          BOOST_LOG(warning) << "[VIPLE-BROWSER] browser streaming is not available on this platform"sv;
        }
#endif
      }

      void notify_locked() {
        cv_.notify_all();
#if VIPLE_BROWSER_SUPPORTED
        if (waker_) {
          waker_->wake();
        }
#endif
      }

#if VIPLE_BROWSER_SUPPORTED
      void run() {
        int failures = 0;
        std::unique_lock lk {mtx_};
        while (!stopping_) {
          if (!enabled_) {
            failures = 0;
            cv_.wait(lk, [&]() {
              return stopping_ || enabled_;
            });
            continue;
          }
          if (!server_listening_) {
            state_ = "starting";
            cv_.wait(lk, [&]() {
              return stopping_ || !enabled_ || server_listening_;
            });
            continue;
          }
          const auto gen = generation_;
          const auto changed = [&]() {
            return stopping_ || !enabled_ || generation_ != gen;
          };

          state_ = "starting";
          lk.unlock();
          const char *blocked = nullptr;
          const auto exe = gateway_exe();
          std::error_code ec;
          if (!policy::bind_address_ok(config::sunshine.bind_address)) {
            blocked = "bind_address";
            BOOST_LOG(error) << "[VIPLE-BROWSER] not started: bind_address is set, but the gateway has to reach the server on 127.0.0.1. Clear bind_address to use browser streaming"sv;
          } else if (exe.empty() || !fs::is_regular_file(exe, ec)) {
            blocked = "missing";
            BOOST_LOG(error) << "[VIPLE-BROWSER] not started: viplestream-browser is not installed next to the server"sv;
          }
          result_t r;
          if (!blocked) {
#ifdef _WIN32
            // 從舊版自動更新上來的安裝沒有閘道的防火牆規則（只有安裝檔會加），區網的瀏覽器會連線逾時
            if (!firewall_checked_) {
              firewall_checked_ = true;
              if (const auto note = ensure_firewall_rules(exe); !note.empty()) {
                BOOST_LOG(info) << "[VIPLE-BROWSER] "sv << note;
              }
            }
#endif
            // §REVIEW-1223 R3-M1：閘道是附加功能，任何例外都不可以帶走 server。照一般的失敗處理：隔一段時間再開
            try {
              r = run_once(exe, changed);
            } catch (const std::exception &) {
              clear_token();
              r = {};
              r.what = "an unexpected error stopped the gateway";  // 不印例外內容：可能帶檔案路徑
            }
          }
          lk.lock();
          if (changed()) {
            continue;
          }
          if (blocked || r.config_error) {
            // 重試也不會好：等使用者關掉再打開（或重啟 server）
            state_ = blocked ? blocked : "config_error";
            cv_.wait(lk, changed);
            failures = 0;
            continue;
          }
          failures = r.ran >= policy::k_healthy_run ? 1 : failures + 1;
          const auto delay = policy::restart_delay(failures);
          state_ = "restarting";
          BOOST_LOG(warning) << "[VIPLE-BROWSER] "sv << r.what << "; restarting in "sv << delay.count() << " s"sv;
          cv_.wait_for(lk, delay, changed);
        }
        state_ = "disabled";
      }

      struct result_t {
        bool config_error = false;
        std::chrono::seconds ran {0};
        std::string what;
      };

      /// 開一次閘道並顧到它結束（或被要求停）。呼叫時不持有 mtx_
      template<class C>
      result_t run_once(const fs::path &exe, const C &changed) {
        result_t r;
        if (!ensure_dirs()) {
          r.what = "could not create the browser directory in the config folder";
          return r;
        }
        if (config::sunshine.browser_cert.empty() != config::sunshine.browser_pkey.empty()) {
          BOOST_LOG(warning) << "[VIPLE-BROWSER] browser_cert and browser_pkey must be set together; using the built-in self-signed certificate"sv;
        }
        tls_files_t tls;
        nlohmann::json pem;
        if (const auto why = tls.read(pem)) {
          r.config_error = true;
          BOOST_LOG(error) << "[VIPLE-BROWSER] not started: "sv << *why << "; check browser_cert and browser_pkey, then turn browser streaming off and on again"sv;
          return r;
        }
        std::array<unsigned char, 32> raw;
        if (!random_bytes(raw)) {
          r.what = "no random numbers for the gateway token";
          return r;
        }
        std::string token = to_hex(raw.data(), raw.size());
        {
          std::lock_guard lk {mtx_};
          token_ = token;
        }

        child_t child;
        std::string err;
        auto input = launch_json(token, std::move(pem));
        const bool started = child.start(exe, input, err);
        OPENSSL_cleanse(input.data(), input.size());
        OPENSSL_cleanse(token.data(), token.size());
        if (!started) {
          clear_token();
          r.what = "could not start the gateway: " + err;
          return r;
        }
        const auto begin = steady::now();
        BOOST_LOG(info) << "[VIPLE-BROWSER] gateway started pid="sv << child.pid() << " port="sv << net::map_port(policy::k_port_offset) << " as="sv << child.confinement();
        {
          std::lock_guard lk {mtx_};
          state_ = "running";
        }

        policy::line_splitter_t lines;
        policy::line_limiter_t limiter;
        auto dropped_log_at = begin;
        const auto on_line = [&](std::string_view line) {
          // 先算額度再處理，洪水來的時候也不花時間整理
          if (!limiter.allow(steady::now())) {
            return;
          }
          if (const auto parsed = policy::parse_log_line(line)) {
            log_gateway_line(*parsed);
          }
        };
        const auto on_data = [&](std::string_view data) {
          lines.feed(data, on_line);
        };
        const auto report_dropped = [&](steady::time_point now, bool force) {
          if (!force && now - dropped_log_at < 10s) {
            return;
          }
          dropped_log_at = now;
          if (const auto n = limiter.take_dropped()) {
            BOOST_LOG(warning) << "[VIPLE-BROWSER] "sv << n << " gateway log lines dropped (too many)"sv;
          }
        };

        auto next_tls_check = begin + 60s;
        bool stop_asked = false;
        bool killed = false;
        steady::time_point deadline {};
        for (;;) {
          if (child.step(*waker_, 1000ms, on_data) == child_t::step_e::exited) {
            break;
          }
          const auto now = steady::now();
          report_dropped(now, false);
          if (!stop_asked && now >= next_tls_check) {
            next_tls_check = now + 60s;
            nlohmann::json renewed;
            if (tls.renewed(renewed)) {
              auto line = renewed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
              child.send(line);
              OPENSSL_cleanse(line.data(), line.size());
            }
          }
          if (!stop_asked) {
            std::unique_lock lk {mtx_};
            if (changed()) {
              lk.unlock();
              stop_asked = true;
              deadline = now + k_stop_grace;
              child.close_stdin();
            }
          } else if (!killed && now >= deadline) {
            BOOST_LOG(warning) << "[VIPLE-BROWSER] gateway did not exit in time; terminating it"sv;
            killed = true;
            deadline = now + k_kill_wait;
            child.kill();
          } else if (killed && now >= deadline) {
            break;  // 交給 job／解構收，不讓 server 關機卡在這裡
          }
        }
        clear_token();
        lines.finish(on_line);
        report_dropped(steady::now(), true);

        const auto code = child.exit_code();
        const auto code_text = code ? std::to_string(*code) : "unknown"s;
        r.ran = std::chrono::duration_cast<std::chrono::seconds>(steady::now() - begin);
        if (stop_asked) {
          BOOST_LOG(info) << "[VIPLE-BROWSER] gateway stopped code="sv << code_text << " after="sv << r.ran.count() << 's';
          return r;
        }
        if (code == policy::k_exit_config_error) {
          r.config_error = true;
          BOOST_LOG(error) << "[VIPLE-BROWSER] gateway reported a configuration error (see its log lines above); not restarting. Fix it, then turn browser streaming off and on again"sv;
          return r;
        }
        r.what = "gateway exited code=" + code_text + " after=" + std::to_string(r.ran.count()) + "s";
        return r;
      }

      void clear_token() {
        std::lock_guard lk {mtx_};
        OPENSSL_cleanse(token_.data(), token_.size());
        token_.clear();
      }

      std::unique_ptr<waker_t> waker_;
#endif  // VIPLE_BROWSER_SUPPORTED

      std::mutex mtx_;
      std::condition_variable cv_;
      std::thread thread_;
      bool service_ = false;
      bool stopping_ = false;
      bool enabled_ = false;
      bool server_listening_ = false;
      std::uint64_t generation_ = 0;
      bool firewall_checked_ = false;  ///< 只有執行緒自己用；Windows 專用
      std::string state_ = "disabled";
      std::string token_;
    };

    manager_t &manager() {
      static manager_t m;
      return m;
    }

    class service_guard_t: public platf::deinit_t {
    public:
      ~service_guard_t() override {
        manager().service_stop();
      }
    };

    std::mutex g_conf_mtx;  // 讀出、改一個鍵、寫回要連在一起

    /// 驗證器的密鑰、最後用掉的時間格與錯誤次數（browser_otp.h）
    fs::path otp_file() {
      return platf::appdata() / "browser_otp.json";
    }

    browser_otp::authority_t &otp() {
      static browser_otp::authority_t a {{
        []() {
          return read_small_file(otp_file());
        },
        [](const std::string &text) {
          return write_server_only_file(otp_file(), text);
        },
        []() {
          std::error_code ec;
          fs::remove(otp_file(), ec);
          return !ec;
        },
        []() {
          std::error_code ec;
          const bool there = fs::exists(otp_file(), ec);
          return there || ec;
        },
        [](unsigned char *out, std::size_t n) {
          return RAND_bytes(out, static_cast<int>(n)) == 1;
        },
      }};
      return a;
    }
  }  // namespace

  std::unique_ptr<platf::deinit_t> start() {
    manager().service_start();
    return std::make_unique<service_guard_t>();
  }

  void server_listening() {
    manager().server_listening();
  }

  status_t status() {
    status_t out;
    manager().fill(out);
    out.port = net::map_port(policy::k_port_offset);
    const auto &url = config::sunshine.browser_public_url;
    if (policy::public_url_ok(url)) {
      out.public_url = url;
    } else {
      out.public_url_invalid = !url.empty();
    }
    return out;
  }

  bool set_enabled(bool enabled) {
    std::lock_guard lk {g_conf_mtx};
    const fs::path file {config::sunshine.config_file};
    const auto any = [](const std::string &) {
      return true;
    };
    const auto loaded = state_file::load(file, any);
    if (loaded.unreadable) {
      // 讀不到就不能寫：寫回去會只剩這一個鍵，其他設定全部不見
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not read the config file; browser_stream not changed"sv;
      return false;
    }
    std::string reason;
    if (!state_file::store(file, policy::rewrite_conf_key(loaded.text, "browser_stream", enabled ? "enabled" : "disabled"), any, reason)) {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not write browser_stream to the config file: "sv << reason;
      return false;
    }
    BOOST_LOG(info) << "[VIPLE-BROWSER] browser_stream="sv << (enabled ? "enabled"sv : "disabled"sv) << " (changed from the web UI)"sv;
    manager().set_enabled(enabled);
    return true;
  }

  std::optional<pair_code_t> create_pair_code(std::string &reason) {
    if (!ensure_dirs()) {
      reason = "could not create the browser directory in the config folder";
      return std::nullopt;
    }
    std::array<unsigned char, 16> salt;
    std::optional<std::string> code;
    bool random_ok = random_bytes(salt);
    while (random_ok && !code) {
      std::array<unsigned char, 4> r;
      random_ok = random_bytes(r);
      code = policy::code_from_random(static_cast<std::uint32_t>(r[0]) << 24 | static_cast<std::uint32_t>(r[1]) << 16 | static_cast<std::uint32_t>(r[2]) << 8 | r[3]);
    }
    if (!random_ok) {
      reason = "no random numbers available";
      return std::nullopt;
    }
    // hash ＝ sha256(salt 的原始位元組 ‖ 配對碼的 ASCII)
    std::string plain {reinterpret_cast<const char *>(salt.data()), salt.size()};
    plain += *code;
    const auto digest = crypto::hash(plain);
    pair_code_t out;
    out.code = std::move(*code);
    out.ttl_s = static_cast<int>(policy::k_code_ttl_s);
    out.expires_unix = unix_now() + policy::k_code_ttl_s;
    if (!write_private_file(browser_dir() / "pair.json", policy::pair_json(to_hex(salt.data(), salt.size()), to_hex(digest.data(), digest.size()), out.expires_unix))) {
      reason = "could not write the pairing file in the config folder";
      return std::nullopt;
    }
    BOOST_LOG(info) << "[VIPLE-BROWSER] new pairing code created, valid for "sv << out.ttl_s << " s"sv;
    return out;
  }

  std::string_view otp_state() {
    switch (otp().state()) {
      case browser_otp::state_e::on:
        return "on";
      case browser_otp::state_e::locked:
        return "locked";
      default:
        return "off";
    }
  }

  std::optional<otp_setup_t> otp_begin(std::string &reason) {
    auto secret = otp().begin_setup(unix_now());
    if (!secret) {
      reason = "no random numbers available";
      return std::nullopt;
    }
    otp_setup_t out;
    // 主機名稱和用戶端清單上顯示的相同
    out.uri = browser_otp::otpauth_uri(*secret, policy::clip_utf8(config::nvhttp.sunshine_name, 64));
    out.secret = std::move(*secret);
    return out;
  }

  otp_confirm_e otp_confirm(std::string_view code) {
    switch (otp().confirm_setup(code, unix_now())) {
      case browser_otp::confirm_e::ok:
        BOOST_LOG(info) << "[VIPLE-BROWSER] authenticator codes are now required each time a browser is used"sv;
        return otp_confirm_e::ok;
      case browser_otp::confirm_e::wrong:
        return otp_confirm_e::wrong;
      case browser_otp::confirm_e::expired:
        return otp_confirm_e::expired;
      default:
        BOOST_LOG(error) << "[VIPLE-BROWSER] could not save the authenticator state in the config folder"sv;
        return otp_confirm_e::failed;
    }
  }

  void otp_cancel() {
    otp().cancel_setup();
  }

  bool otp_disable() {
    const bool active = otp().state() != browser_otp::state_e::off;
    if (!otp().disable()) {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not delete the authenticator state in the config folder"sv;
      return false;
    }
    if (active) {
      BOOST_LOG(info) << "[VIPLE-BROWSER] authenticator codes are no longer required"sv;
    }
    return true;
  }

  bool otp_reopen() {
    if (!otp().reopen()) {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not save the authenticator state in the config folder"sv;
      return false;
    }
    BOOST_LOG(info) << "[VIPLE-BROWSER] authenticator unlocked"sv;
    return true;
  }

  bool otp_verify(std::string_view code) {
    switch (otp().verify(code, unix_now())) {
      case browser_otp::verify_e::ok:
        BOOST_LOG(info) << "[VIPLE-BROWSER] authenticator code accepted, a browser signed in"sv;
        return true;
      case browser_otp::verify_e::locked_now:
        BOOST_LOG(warning) << "[VIPLE-BROWSER] authenticator locked after "sv << browser_otp::k_max_failures << " wrong codes in a row; browsers cannot sign in until it is unlocked in the web UI"sv;
        return false;
      case browser_otp::verify_e::storage_failed:
        BOOST_LOG(error) << "[VIPLE-BROWSER] could not save the authenticator state in the config folder"sv;
        return false;
      default:
        return false;
    }
  }

  std::vector<device_t> devices() {
    std::vector<device_t> out;
#ifdef _WIN32
    const sandbox::as_gateway_t as_gateway;
    if (!as_gateway) {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not switch to the gateway account to list the browsers"sv;
      return out;
    }
#endif
    std::error_code ec;
    fs::directory_iterator it {browser_dir() / "devices", ec};
    for (; !ec && it != fs::directory_iterator {} && out.size() < k_max_devices; it.increment(ec)) {
      const auto &path = it->path();
      if (path.extension() != ".json") {
        continue;
      }
      const auto id = path.stem().string();
      if (!policy::valid_device_id(id)) {
        continue;
      }
      device_t d;
      d.id = id;
      // 讀不懂的檔也列出來（沒有名稱）：不列的話使用者就沒辦法從網頁撤銷它
      if (const auto text = read_small_file(path)) {
        const auto j = nlohmann::json::parse(*text, nullptr, false);
        if (j.is_object()) {
          if (const auto n = j.find("name"); n != j.end() && n->is_string()) {
            d.name = policy::printable(policy::clip_utf8(n->get_ref<const std::string &>(), 128));
          }
          const auto number = [&j](const char *key) -> std::int64_t {
            const auto v = j.find(key);
            return v != j.end() && v->is_number() ? v->get<std::int64_t>() : 0;
          };
          d.created = number("created");
          d.last_seen = number("lastSeen");
        }
      }
      out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(), [](const device_t &a, const device_t &b) {
      return a.last_seen != b.last_seen ? a.last_seen > b.last_seen : a.id < b.id;
    });
    return out;
  }

  revoke_e revoke_device(std::string_view id) {
    if (!policy::valid_device_id(id)) {
      return revoke_e::not_found;
    }
    const auto file = browser_dir() / "devices" / (std::string {id} + ".json");
#ifdef _WIN32
    const sandbox::as_gateway_t as_gateway;
    if (!as_gateway) {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not switch to the gateway account to remove a browser"sv;
      return revoke_e::failed;
    }
#endif
    std::error_code ec;
    // 閘道可能正在更新 lastSeen：Windows 上那一瞬間刪不掉，稍等再試
    for (int i = 0; i < 10; ++i) {
      const bool removed = fs::remove(file, ec);
      if (!ec) {
        if (!removed) {
          return revoke_e::not_found;
        }
        BOOST_LOG(info) << "[VIPLE-BROWSER] revoked a paired browser id="sv << id.substr(0, 4) << "..."sv;
        return revoke_e::ok;
      }
      std::this_thread::sleep_for(30ms);
    }
    BOOST_LOG(error) << "[VIPLE-BROWSER] could not delete the device file: "sv << ec.value();
    return revoke_e::failed;
  }

  bool token_matches(std::string_view provided) {
    return manager().token_matches(provided);
  }
}  // namespace browser_stream
