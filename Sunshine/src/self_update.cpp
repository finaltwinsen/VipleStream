/**
 * @file src/self_update.cpp
 * @brief VipleStream §SELF-UPDATE — host 端自我更新實作（設計說明見 self_update.h）。
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <charconv>
#include <deque>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>

// lib includes
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

// local includes
#include "self_update.h"
#include "self_update_policy.h"
#include "self_update_swap_win.h"
#include "config.h"
#include "entry_handler.h"
#include "logging.h"
#include "media_share.h"
#include "src/utf_utils.h"
#include "platform/common.h"
#include "rtsp.h"
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <cerrno>
  #include <fcntl.h>
  #include <pwd.h>
  #include <signal.h>
  #include <sys/stat.h>
  #include <sys/syscall.h>
  #include <sys/wait.h>
  #include <unistd.h>

  // 由 cmake/compile_definitions/common.cmake 從 src_assets/linux/misc/self-update-helper.sh 產生（kLinuxScript 的來源）
  #include "self_update_helper_script.h"
#endif

using namespace std::literals;

namespace self_update {

  namespace {
    constexpr auto kRepo = "finaltwinsen/VipleStream"sv;
    constexpr auto kRepoTagPrefix = "https://github.com/finaltwinsen/VipleStream/releases/tag/"sv;
    constexpr auto kLatestPage = "https://github.com/finaltwinsen/VipleStream/releases/latest"sv;
    constexpr auto kApiBase = "https://api.github.com/repos/finaltwinsen/VipleStream/releases"sv;
    constexpr auto kUserAgent = "VipleStream-Server-SelfUpdate/2.0 (" PROJECT_VERSION ")";
    constexpr auto kResultFile = "self_update.result"sv;

    std::atomic<state_e> g_state {state_e::idle};
    std::atomic<bool> g_busy {false};
    std::atomic<bool> g_cancel {false};
    // §REVIEW-1111：下載期間有人開始串流而放棄的那一次安裝；自動安裝看到就把「這一版試過了」清掉
    std::atomic<bool> g_deferred_by_stream {false};
    std::mutex g_pending_mtx;
    std::optional<release_info> g_pending;
    std::mutex g_worker_mtx;
    std::thread g_worker;

    std::string current_version() {
      return std::string(PROJECT_VERSION);
    }

#ifndef _WIN32
    // 執行檔路徑在行程裡不會變。可攜版認 /opt、/var/opt、~/.local/opt 的版號目錄，其餘（含 dpkg 的 /usr/bin）維持 .deb。
    linux_install_layout linux_runtime_layout() {
      static linux_install_layout cached;
      static bool ready = false;
      if (ready) return cached;
      std::string exe;
      char buf[4096];
      const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
      if (n > 0) {
        buf[n] = '\0';
        exe.assign(buf, static_cast<std::size_t>(n));
      }
      std::string home;
      if (const char *env_home = std::getenv("HOME"); env_home != nullptr && env_home[0] != '\0') {
        home = env_home;
      }
      else if (const passwd *pw = ::getpwuid(::geteuid()); pw != nullptr && pw->pw_dir != nullptr) {
        home = pw->pw_dir;
      }
      cached = classify_linux_install_path(exe, home);
      ready = true;
      return cached;
    }

    bool linux_install_is_portable() {
      return linux_runtime_layout().kind == linux_install_kind::portable;
    }
#endif

    // 還沒看到 asset 名單時的預期檔名。
    // Linux 可攜版預期 .tar.zst；dpkg 安裝仍預期 .deb。兩種檔名不互相回退。
    std::string asset_name_for(const std::string &version) {
#ifdef _WIN32
      return preferred_server_asset_name(true, version);
#else
      if (linux_install_is_portable()) return portable_server_asset_name(version);
      return preferred_server_asset_name(false, version);
#endif
    }

    std::string label_for(state_e st, const std::optional<release_info> &pend) {
      switch (st) {
        case state_e::checking:
          return "Checking for updates...";
        case state_e::update_available:
          return pend ? ("Install update v" + pend->version) : "Check for updates...";
        case state_e::downloading:
        case state_e::installing:
          return "Updating...";
        default:
          return "Check for updates...";
      }
    }

    void set_state(state_e st, const state_fn &on_state) {
      g_state.store(st);
      if (on_state) {
        std::optional<release_info> pend;
        {
          std::lock_guard<std::mutex> lg(g_pending_mtx);
          pend = g_pending;
        }
        const bool busy = (st == state_e::checking || st == state_e::downloading || st == state_e::installing);
        on_state(busy, label_for(st, pend));
      }
    }

    std::filesystem::path result_path() {
      return platf::appdata() / std::string(kResultFile);
    }

    /// 上一次自動安裝到「要停服務」那一步的版號與時間（一行：版號 epoch 秒）
    std::filesystem::path tried_path() {
      return platf::appdata() / "self_update.tried";
    }

    std::int64_t epoch_now() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    void write_tried(const std::string &version) {
      std::ofstream out(tried_path(), std::ios::trunc);
      out << version << ' ' << epoch_now() << '\n';
    }

    /// §REVIEW-1223 R9-M1：在這台裝不了或起不來而被換回舊版的那一版（更新腳本寫的，一行：版號 epoch 秒 [start|install]）
    self_update_policy::bad_version_record_t bad_record() {
      std::ifstream in(platf::appdata() / "self_update.bad");
      std::string line;
      std::getline(in, line);
      return self_update_policy::parse_bad_version_record(line);
    }

    std::string bad_version() {
      return bad_record().version;
    }

    [[maybe_unused]] void write_bad_version(const std::string &version,
                                            self_update_policy::bad_reason_e reason = self_update_policy::bad_reason_e::start) {
      const std::string line = self_update_policy::format_bad_version_record(version, reason, epoch_now());
      if (line.empty()) return;
      std::ofstream(platf::appdata() / "self_update.bad", std::ios::trunc) << line << '\n';
    }

    bool auto_install_allowed(const std::string &version) {
      std::ifstream in(tried_path());
      std::string tried;
      std::int64_t at = 0;
      if (!(in >> tried >> at)) at = 0;
      return self_update_policy::auto_install_allowed(tried, at, version, epoch_now(), bad_version());
    }

    /// §REVIEW-1223 R9-L3：延後或等授權時留下的套件，下一版出來就用不到了。下載新版前刪掉自家檔名、但不是這一次要用的。
    void remove_other_packages(const std::filesystem::path &dir, const std::string &keep) {
      std::error_code ec;
      std::vector<std::filesystem::path> stale;
      for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code st_ec;
        if (!std::filesystem::is_regular_file(it->symlink_status(st_ec)) || st_ec) continue;
        if (self_update_policy::is_stale_server_package(it->path().filename().string(), keep)) stale.push_back(it->path());
      }
      for (const auto &path : stale) {
        std::error_code rm_ec;
        if (std::filesystem::remove(path, rm_ec)) {
          BOOST_LOG(info) << "[VIPLE-UPDATE] removed an older downloaded package " << path.filename().string();
        }
      }
    }

    /// 有人在串流，或在看影片、操作選單、複製搬移檔案（那些沒有串流場次，停服務一樣會打斷）
    bool host_in_use() {
      return rtsp_stream::session_count() > 0 || media_share::client_active();
    }

    std::string log_tail(const std::filesystem::path &file, int lines) {
      std::ifstream in(file);
      if (!in) return {};
      if (lines <= 0) return {};
      std::deque<std::string> ring;
      std::string line;
      while (std::getline(in, line)) {
        if ((int) ring.size() >= lines) ring.pop_front();
        ring.push_back(std::move(line));
      }
      std::string out;
      for (const auto &l : ring) {
        out += l;
        out += '\n';
      }
      return out;
    }

#ifdef _WIN32
    std::filesystem::path install_dir() {
      wchar_t buf[MAX_PATH];
      if (GetModuleFileNameW(nullptr, buf, MAX_PATH) == 0) {
        return std::filesystem::current_path();
      }
      return std::filesystem::path(buf).parent_path();
    }

    bool dir_writable(const std::filesystem::path &dir) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      if (ec) return false;
      const auto probe = dir / (".probe-" + std::to_string(GetCurrentProcessId()));
      FILE *fp = _wfopen(probe.c_str(), L"wb");
      if (!fp) return false;
      fclose(fp);
      std::filesystem::remove(probe, ec);
      return true;
    }

    /// §REVIEW-1223 R9-L4：裝更新要不要跳 UAC。規則同更新腳本的 $needAdmin：安裝目錄寫不進去，或安裝目錄裡的程式
    /// 已登記成服務；行程本身已提權（服務的 SYSTEM 也算）就不用。
    bool update_needs_elevation() {
      HANDLE token = nullptr;
      TOKEN_ELEVATION elevation {};
      DWORD len = 0;
      if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        const bool have = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &len) != FALSE;
        CloseHandle(token);
        if (have && elevation.TokenIsElevated) return false;
      }
      const auto install = install_dir();
      if (!dir_writable(install)) return true;
      wchar_t image[1024] = {};
      DWORD bytes = sizeof(image) - sizeof(wchar_t);
      if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\VipleStreamServer", L"ImagePath",
                       RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, image, &bytes) != ERROR_SUCCESS) {
        return false;
      }
      std::wstring_view path(image);
      if (!path.empty() && path.front() == L'"') path.remove_prefix(1);
      const std::wstring prefix = install.wstring() + L"\\";
      return path.size() > prefix.size() && _wcsnicmp(path.data(), prefix.c_str(), prefix.size()) == 0;
    }

    // 更新工作目錄：優先 <install>\config\update（Program Files：只有 Admin/SYSTEM 可寫，
    // SYSTEM service 用這裡不會被一般使用者預佈檔案劫持）；standalone 且不可寫時退到
    // %LOCALAPPDATA%\VipleStream\update（使用者私有）。絕不用 C:\Windows\Temp。
    std::filesystem::path update_dir() {
      auto dir = install_dir() / "config" / "update";
      if (dir_writable(dir)) return dir;
      if (const char *la = std::getenv("LOCALAPPDATA"); la && *la) {
        dir = std::filesystem::path(la) / "VipleStream" / "update";
        if (dir_writable(dir)) return dir;
      }
      return {};
    }
#else
    // Linux：<config>/update，0700，驗 owner 與非 symlink（root 會執行裡面的腳本）
    std::filesystem::path update_dir() {
      std::error_code ec;
      auto dir = platf::appdata() / "update";
      std::filesystem::create_directories(dir, ec);
      std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
      struct stat st {};
      if (lstat(dir.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) ||
          st.st_uid != geteuid() || (st.st_mode & 077) != 0) {
        BOOST_LOG(warning) << "[VIPLE-UPDATE] update dir not private/owned: " << dir.string();
        return {};
      }
      return dir;
    }
#endif

    size_t curl_write_string(char *ptr, size_t size, size_t nmemb, void *userdata) {
      auto *out = static_cast<std::string *>(userdata);
      out->append(ptr, size * nmemb);
      return size * nmemb;
    }

    int curl_xferinfo(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
      return g_cancel.load() ? 1 : 0;  // 非 0 → CURLE_ABORTED_BY_CALLBACK
    }

    void curl_common(CURL *curl) {
      curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);  // NOSONAR
      curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_xferinfo);
#ifdef _WIN32
      // MSYS2 的 curl 是 OpenSSL 後端，預設 CA bundle 路徑只存在於 msys 環境，部署後
      // 一律 curl 77「Problem with the SSL CA cert」。改用 Windows 憑證存放區驗證。
      curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, (long) CURLSSLOPT_NATIVE_CA);
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
      // 靜態 curl 的預設 CA 路徑是建置機的。三個 handle（HEAD、API、下載）都走這裡。
      platf::apply_portable_ca_info(curl);
#endif
      static std::once_flag logged;
      std::call_once(logged, [] {
        BOOST_LOG(info) << "[VIPLE-UPDATE] " << curl_version();
      });
    }

    std::string curl_error_text(CURLcode rc, long code) {
      std::ostringstream ss;
      if (rc != CURLE_OK) {
        ss << "curl " << rc << " (" << curl_easy_strerror(rc) << ")";
        if (code > 0) ss << " HTTP " << code;
      }
      else {
        ss << "HTTP " << code;
      }
      return ss.str();
    }

    std::string ascii_lower(std::string s) {
      for (char &c : s) {
        const unsigned char u = (unsigned char) c;
        if (u >= 'A' && u <= 'Z') c = (char) (u - 'A' + 'a');
      }
      return s;
    }

    struct url_parts {
      std::string scheme;
      std::string host;
      std::string port;
      bool ok = false;
    };

    // §SELF-UPDATE：--update-url 與 asset URL 都靠這份拆解。不接受 userinfo，避免把帳密寫進 log 或下載位址。
    url_parts split_url(const std::string &raw) {
      url_parts p;
      if (raw.empty() || raw.find_first_of(" \t\r\n\\") != std::string::npos) return p;
      const auto scheme_end = raw.find("://");
      if (scheme_end == std::string::npos || scheme_end == 0) return p;
      p.scheme = ascii_lower(raw.substr(0, scheme_end));
      if (p.scheme != "http" && p.scheme != "https") return p;
      const std::string rest = raw.substr(scheme_end + 3);
      if (rest.empty() || rest.find('@') != std::string::npos) return p;
      const auto auth_end = rest.find_first_of("/?#");
      const std::string hostport = auth_end == std::string::npos ? rest : rest.substr(0, auth_end);
      if (hostport.empty()) return p;
      if (hostport.front() == '[') {
        const auto br = hostport.find(']');
        if (br == std::string::npos) return p;
        p.host = ascii_lower(hostport.substr(0, br + 1));
        if (br + 1 < hostport.size()) {
          if (hostport[br + 1] != ':') return p;
          p.port = hostport.substr(br + 2);
        }
      }
      else {
        const auto colon = hostport.rfind(':');
        if (colon != std::string::npos && hostport.find(':') != colon) return p;
        if (colon != std::string::npos) {
          p.host = ascii_lower(hostport.substr(0, colon));
          p.port = hostport.substr(colon + 1);
        }
        else {
          p.host = ascii_lower(hostport);
        }
      }
      if (p.host.empty()) return p;
      if (!p.port.empty() && p.port.find_first_not_of("0123456789") != std::string::npos) return p;
      p.ok = true;
      return p;
    }

    bool loopback_http_host(const url_parts &p) {
      return p.ok && p.scheme == "http" && (p.host == "127.0.0.1" || p.host == "localhost");
    }

    // §SELF-UPDATE：開發用 base 不寫設定、不讀環境變數。http 只留迴圈位址，否則同一參數能打內網任意主機。
    bool update_base_allowed(const std::string &raw, std::string *why) {
      auto fail = [&](const char *msg) {
        if (why) *why = msg;
        return false;
      };
      if (raw.find_first_of("?#") != std::string::npos) return fail("base URL must not contain '?' or '#'");
      const auto p = split_url(raw);
      if (!p.ok) return fail("base URL must be http://127.0.0.1, http://localhost, or https");
      if (p.scheme == "https") return true;
      if (loopback_http_host(p)) return true;
      return fail("http is only allowed for 127.0.0.1 and localhost");
    }

    std::string normalize_update_base(std::string base) {
      while (base.size() > 8 && base.back() == '/') base.pop_back();
      return base;
    }

    // §SELF-UPDATE：正式下載只許 https。本機假 release 的 asset 是 http://127.0.0.1 或 http://localhost；
    // 這裡若一律禁 http，--update-url 的下載一定失敗。其他 http 仍拒絕。
    bool download_url_acceptable(const std::string &url) {
      const auto p = split_url(url);
      if (!p.ok) return false;
      if (p.scheme == "https") return true;
      return loopback_http_host(p);
    }

    void curl_apply_protocols(CURL *curl, const std::string &url) {
      const bool plain = loopback_http_host(split_url(url));
#if LIBCURL_VERSION_NUM >= 0x075500  // 7.85.0 起用字串版，舊的 bitmask 版已標為 deprecated
      curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, plain ? "http,https" : "https");
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, plain ? "http,https" : "https");
#else
      const long mask = plain ? (long) (CURLPROTO_HTTPS | CURLPROTO_HTTP) : (long) CURLPROTO_HTTPS;
      curl_easy_setopt(curl, CURLOPT_PROTOCOLS, mask);
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, mask);
#endif
    }

    // 回 false：參數不合法（log 已寫）。沒有 --update-url 時 base 為空、回 true。
    // 服務背景不呼叫這裡，所以這個參數不會改到自動更新。
    // 參數不叫 error：BOOST_LOG(error) 的 error 是嚴重度名稱，同名參數會把它遮掉而編不過
    bool extract_update_base(int argc, char **argv, std::string &base, std::string &err) {
      base.clear();
      for (int i = 0; i < argc; ++i) {
        if (std::string_view(argv[i]) != "--update-url"sv) continue;
        if (i + 1 >= argc) {
          err = "--update-url needs a base URL";
          BOOST_LOG(error) << "[VIPLE-UPDATE] " << err;
          return false;
        }
        ++i;
        std::string why;
        if (!update_base_allowed(argv[i], &why)) {
          err = "rejected --update-url: " + why;
          BOOST_LOG(error) << "[VIPLE-UPDATE] " << err;
          return false;
        }
        base = normalize_update_base(argv[i]);
      }
      if (!base.empty()) {
        BOOST_LOG(info) << "[VIPLE-UPDATE] CLI release base " << base;
      }
      return true;
    }

    bool parse_version_parts(const std::string &s, std::vector<int> &out) {
      out.clear();
      std::stringstream ss(s);
      std::string part;
      while (std::getline(ss, part, '.')) {
        if (part.empty() || part.size() > 9 || part.find_first_not_of("0123456789") != std::string::npos) {
          return false;
        }
        int v = 0;
        auto res = std::from_chars(part.data(), part.data() + part.size(), v);
        if (res.ec != std::errc() || res.ptr != part.data() + part.size()) return false;
        out.push_back(v);
      }
      return out.size() >= 2;
    }

    std::optional<std::string> parse_tag_from_location(const std::string &location) {
      // 只接受本 repo 的 tag 頁；302 帶去別處一律拒絕
      if (location.rfind(std::string(kRepoTagPrefix), 0) != 0) return std::nullopt;
      std::string tag = location.substr(kRepoTagPrefix.size());
      const auto cut = tag.find_first_of("/?#");
      if (cut != std::string::npos) tag = tag.substr(0, cut);
      if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
      std::vector<int> parts;
      if (!parse_version_parts(tag, parts)) return std::nullopt;
      return tag;
    }

    release_info make_release(const std::string &version) {
      release_info rel;
      rel.version = version;
      rel.page_url = std::string(kRepoTagPrefix) + "v" + version;
      rel.asset_name = asset_name_for(version);
      rel.asset_url = server_asset_download_url(version, rel.asset_name);
      return rel;
    }

    // 主通道：HEAD releases/latest → 302 Location 取 tag（免 API 配額）
    std::optional<release_info> query_via_head(std::string *error) {
      CURL *curl = curl_easy_init();  // NOSONAR
      if (!curl) {
        if (error) *error = "curl init failed";
        return std::nullopt;
      }
      curl_common(curl);
      curl_easy_setopt(curl, CURLOPT_URL, std::string(kLatestPage).c_str());
      curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
      const CURLcode rc = curl_easy_perform(curl);
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      char *redirect = nullptr;
      curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect);
      const std::string location = redirect ? redirect : "";
      const std::string err = curl_error_text(rc, code);
      curl_easy_cleanup(curl);

      if (rc != CURLE_OK || code < 300 || code >= 400 || location.empty()) {
        if (error) *error = "HEAD " + std::string(kLatestPage) + ": " + err;
        return std::nullopt;
      }
      auto tag = parse_tag_from_location(location);
      if (!tag) {
        if (error) *error = "HEAD redirect is not a release tag of this repo: " + location;
        return std::nullopt;
      }
      return make_release(*tag);
    }

    std::optional<nlohmann::json> api_get_json(const std::string &url, std::string *error, long *http_code, long timeout_s = 30L) {
      CURL *curl = curl_easy_init();  // NOSONAR
      if (!curl) {
        if (error) *error = "curl init failed";
        return std::nullopt;
      }
      std::string body;
      struct curl_slist *headers = nullptr;
      headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
      headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
      curl_common(curl);
      curl_apply_protocols(curl, url);
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_string);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s);
      const CURLcode rc = curl_easy_perform(curl);
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      const std::string err = curl_error_text(rc, code);
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);
      if (http_code) *http_code = code;
      if (rc != CURLE_OK || code != 200) {
        if (error) *error = "API " + url + ": " + err + (code == 403 || code == 429 ? " (rate limited?)" : "");
        return std::nullopt;
      }
      auto j = nlohmann::json::parse(body, nullptr, false);
      if (j.is_discarded() || !j.is_object()) {
        if (error) *error = "API JSON malformed";
        return std::nullopt;
      }
      return j;
    }

    std::string json_str(const nlohmann::json &j, const char *key) {
      auto it = j.find(key);
      return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
    }

    bool json_bool(const nlohmann::json &j, const char *key) {
      auto it = j.find(key);
      return it != j.end() && it->is_boolean() && it->get<bool>();
    }

    // ── §UPDATE-NOTES-TRAY（2026-11-20）：「有新版」通知後面接一行更新摘要 ──
    // 摘要＝release 內文裡第一個「## 」標題行（「vX.Y.Z — 一句話主軸」）。內文是雙語：英文段在前，單獨一行
    // 「# 繁體中文」之後是中文段（規則同 client 的 moonlight-qt/app/backend/updatenotes.h）；介面語系 zh 開頭取中文段。
    // 內文要打 GitHub API（匿名每小時 60 次）才拿得到，所以一個版號在這個行程裡只查一次（失敗也算），結果記在這裡；
    // 備援查版（/latest）與安裝前取 digest（/tags/vX）拿到的 JSON 也順手存進來，之後同一版就不用為了摘要再打一次。
    std::mutex g_notes_mtx;
    std::string g_notes_version;  ///< 已經查過內文的版號（查失敗也記，body 留空）
    std::string g_notes_body;

    void remember_notes(const std::string &version, const nlohmann::json &j) {
      std::string body = json_str(j, "body");
      if (body.size() > 256 * 1024) body.resize(256 * 1024);  // 正規的 release notes 遠小於這個上限
      std::lock_guard<std::mutex> lg(g_notes_mtx);
      g_notes_version = version;
      g_notes_body = std::move(body);
    }

    std::string trim_ws(const std::string &s) {
      const auto b = s.find_first_not_of(" \t\r\n");
      if (b == std::string::npos) return {};
      const auto e = s.find_last_not_of(" \t\r\n");
      return s.substr(b, e - b + 1);
    }

    /// 從 release 內文取出這個語系那一段的標題；找不到就回空字串
    std::string notes_headline(const std::string &body, bool want_zh) {
      std::string en, zh;
      bool in_zh = false;
      std::istringstream in(body);
      std::string raw;
      while (std::getline(in, raw)) {
        const std::string line = trim_ws(raw);
        if (!in_zh && !raw.empty() && raw[0] == '#' && raw.compare(0, 2, "##") != 0 && trim_ws(raw.substr(1)) == "繁體中文") {
          in_zh = true;  // 分隔行：單獨一行的一級標題「# 繁體中文」
          continue;
        }
        if (line.compare(0, 3, "## ") != 0) continue;
        std::string &dst = in_zh ? zh : en;
        if (dst.empty()) dst = trim_ws(line.substr(3));
        if (in_zh && !zh.empty()) break;  // 中文段的標題拿到了，後面不用看
      }
      // 沒有分隔行的舊 release 只有一段（落在 en），任何語系都顯示它；那個語系的段落沒有標題就退回另一段
      if (want_zh) return zh.empty() ? en : zh;
      return en.empty() ? zh : en;
    }

    /// UTF-8 字串佔幾個 UTF-16 單位（Windows 的通知文字是 256 個 wchar_t 的固定緩衝，放不下時整段轉換會失敗）
    size_t utf16_units(const std::string &s) {
      size_t n = 0;
      for (unsigned char c : s) {
        if ((c & 0xC0) == 0x80) continue;  // 接續位元組
        n += (c >= 0xF0) ? 2 : 1;
      }
      return n;
    }

    /// 截到最多 max_units 個 UTF-16 單位（不切在一個字的中間）；截過就在尾端加「…」
    std::string clip_utf16(const std::string &s, size_t max_units) {
      if (utf16_units(s) <= max_units) return s;
      if (max_units == 0) return {};
      size_t units = 0;
      size_t i = 0;
      while (i < s.size()) {
        const unsigned char c = (unsigned char) s[i];
        const size_t len = c < 0x80 ? 1 : (c >= 0xF0 ? 4 : (c >= 0xE0 ? 3 : (c >= 0xC0 ? 2 : 1)));
        const size_t w = c >= 0xF0 ? 2 : 1;
        if (i + len > s.size() || units + w > max_units - 1) break;  // 留一格給「…」
        units += w;
        i += len;
      }
      return trim_ws(s.substr(0, i)) + "…";
    }

    /// 這個版號的更新摘要。沒查過就打一次 API（在背景工作執行緒上，最多等 10 秒）；拿不到就回空字串，不影響查版與安裝
    std::string notes_summary_for(const std::string &version) {
      bool known = false;
      std::string body;
      {
        std::lock_guard<std::mutex> lg(g_notes_mtx);
        if (g_notes_version == version) {
          known = true;
          body = g_notes_body;
        }
        else {
          // 先記下「這一版查過了」：下面失敗（沒網路、限流）也不再重查，免得把匿名配額用掉
          g_notes_version = version;
          g_notes_body.clear();
        }
      }
      if (!known) {
        std::string err;
        long code = 0;
        auto j = api_get_json(std::string(kApiBase) + "/tags/v" + version, &err, &code, 10L);
        if (!j) {
          BOOST_LOG(info) << "[VIPLE-UPDATE] release notes for v" << version << " not available (" << err
                          << "); the notification goes without a summary";
          return {};
        }
        remember_notes(version, *j);
        body = json_str(*j, "body");
        if (body.size() > 256 * 1024) body.resize(256 * 1024);
      }
      const bool want_zh = config::sunshine.locale.compare(0, 2, "zh") == 0;
      std::string head = notes_headline(body, want_zh);
      for (char &c : head) {
        const unsigned char u = (unsigned char) c;
        if (u < 0x20 || u == 0x7F) {
          c = ' ';
        }
        else if (c == '<') {
          c = '(';  // Linux 的通知內文可能被通知服務當成標記語言解析
        }
        else if (c == '>') {
          c = ')';
        }
#ifndef _WIN32
        else if (c == '&') {
          c = '+';
        }
#endif
      }
      head = clip_utf16(trim_ws(head), 120);
      BOOST_LOG(info) << "[VIPLE-UPDATE] release notes summary for v" << version << " (" << (want_zh ? "zh" : "en")
                      << "): " << (head.empty() ? "<none>" : head);
      return head;
    }

    /// 把摘要接在通知文字後面（另起一行）；整段不超過 250 個 UTF-16 單位，放不下就不接
    std::string with_summary(const std::string &text, const std::string &summary) {
      if (summary.empty()) return text;
      const size_t used = utf16_units(text) + 1;
      if (used + 16 > 250) return text;
      return text + "\n" + clip_utf16(summary, std::min<size_t>(120, 250 - used));
    }

    // 備援：REST API JSON（匿名 60 次/小時/IP）
    std::optional<release_info> query_via_api(std::string *error) {
      long code = 0;
      auto j = api_get_json(std::string(kApiBase) + "/latest", error, &code);
      if (!j) return std::nullopt;
      if (json_bool(*j, "draft") || json_bool(*j, "prerelease")) {
        if (error) *error = "latest release is draft/prerelease";
        return std::nullopt;
      }
      std::string tag = json_str(*j, "tag_name");
      if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
      std::vector<int> parts;
      if (!parse_version_parts(tag, parts)) {
        if (error) *error = "API tag not version-like: " + tag;
        return std::nullopt;
      }
      remember_notes(tag, *j);  // §UPDATE-NOTES-TRAY：內文已經在這份 JSON 裡，不用再查一次
      return make_release(tag);
    }

    // §SELF-UPDATE：--update-url 與 GitHub /tags 若各寫一份解析，假 release 會漏掉 digest 仍去抓正式版。
    bool apply_asset_fields(release_info &rel, const nlohmann::json &release_json, std::string *error) {
      auto assets = release_json.find("assets");
      if (assets == release_json.end() || !assets->is_array()) {
        if (error) *error = "release JSON has no assets[]";
        return false;
      }
      std::vector<std::string> names;
      names.reserve(assets->size());
      for (const auto &a : *assets) {
        if (!a.is_object()) continue;
        const std::string name = json_str(a, "name");
        if (!name.empty()) names.push_back(name);
      }
#ifdef _WIN32
      const std::string chosen = choose_server_asset_name(true, rel.version, names);
#else
      // 可攜版只認 .tar.zst，dpkg 安裝只認 .deb，不互相回退。
      const std::string chosen = choose_linux_server_asset_name(linux_install_is_portable(), rel.version, names);
#endif
      if (chosen.empty()) {
        rel.asset_listed = false;
        return true;
      }
      for (const auto &a : *assets) {
        if (!a.is_object() || json_str(a, "name") != chosen) continue;
        const std::string previous_name = rel.asset_name;
        const std::string previous_url = rel.asset_url;
        rel.asset_name = chosen;
        rel.asset_listed = true;
        // 預期網址是用檔名組的。改選到另一個名字時不能沿用另一個檔的網址。
        rel.asset_url = server_asset_url_after_choice(rel.version, previous_name, previous_url, chosen,
                                                      json_str(a, "browser_download_url"));
        auto sz = a.find("size");
        if (sz != a.end() && sz->is_number_integer()) rel.asset_size = sz->get<long long>();
        std::string digest = json_str(a, "digest");  // "sha256:<hex>"
        if (digest.rfind("sha256:", 0) == 0) {
          digest.erase(0, 7);
          digest = ascii_lower(std::move(digest));
          if (digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos) {
            rel.asset_sha256 = std::move(digest);
          }
        }
        return true;
      }
      rel.asset_listed = false;
      return true;
    }

    // §SELF-UPDATE：假 release 用一份 JSON 同時給版號與 asset（模仿 GitHub /releases/latest）。
    // 不走 HEAD 302，失敗也不退回真正的 GitHub，避免測到一半裝上正式版。
    std::optional<release_info> query_from_base(const std::string &base, std::string *error) {
      const std::string url = base + "/releases/latest";
      long code = 0;
      auto j = api_get_json(url, error, &code);
      if (!j) return std::nullopt;
      if (json_bool(*j, "draft") || json_bool(*j, "prerelease")) {
        if (error) *error = "latest release is draft/prerelease";
        return std::nullopt;
      }
      std::string tag = json_str(*j, "tag_name");
      if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
      std::vector<int> parts;
      if (!parse_version_parts(tag, parts)) {
        if (error) *error = "release tag not version-like: " + tag;
        return std::nullopt;
      }
      auto rel = make_release(tag);
      // make_release 填的是 GitHub。假 release 只信這份 JSON，留著會在測試時去抓正式版。
      rel.page_url = url;
      rel.asset_url.clear();
      rel.asset_sha256.clear();
      rel.asset_size = 0;
      rel.asset_listed = false;
      std::string asset_err;
      if (!apply_asset_fields(rel, *j, &asset_err)) {
        BOOST_LOG(warning) << "[VIPLE-UPDATE] " << url << ": " << asset_err;
      }
      BOOST_LOG(info) << "[VIPLE-UPDATE] latest via --update-url: " << rel.version << " (" << url << ")";
      return rel;
    }

    bool looks_like_package(const std::filesystem::path &file) {
      std::error_code ec;
      const auto size = std::filesystem::file_size(file, ec);
      if (ec || size < 1024 * 1024) return false;
      std::ifstream in(file, std::ios::binary);
      char magic[8] = {};
      in.read(magic, sizeof(magic));
#ifdef _WIN32
      return magic[0] == 'P' && magic[1] == 'K' && magic[2] == 3 && magic[3] == 4;
#else
      const auto *bytes = reinterpret_cast<const unsigned char *>(magic);
      const bool zst = bytes[0] == 0x28 && bytes[1] == 0xb5 && bytes[2] == 0x2f && bytes[3] == 0xfd;
      const bool deb = std::string_view(magic, 7) == "!<arch>"sv;
      // 可攜版只接受 zstd；dpkg 安裝只接受 deb。對調的檔在這裡就擋下，不交給另一種安裝器。
      if (linux_install_is_portable()) return zst;
      return deb;
#endif
    }

    void write_result(const std::string &text) {
      std::error_code ec;
      std::filesystem::create_directories(platf::appdata(), ec);
      std::ofstream out(result_path(), std::ios::trunc);
      out << text << "\n";
    }

    /// Linux 更新失敗：把原因的第一行寫進 <config>/self_update.result（FAILED …），
    /// 既有的圖示／網頁失敗顯示下次啟動讀得到（system_tray 的 take_last_result）。
    [[maybe_unused]] void write_failed_result(const std::string &reason) {
      const std::string line = self_update_policy::last_nonempty_line(reason);
      write_result(line.empty() ? std::string("FAILED update failed") : ("FAILED " + line));
    }

#ifdef _WIN32
    // 內嵌的 Windows 更新腳本（PowerShell 5.1）。
    //   -Mode 由 C++ 提示（service / standalone），腳本再自行核對。
    //   service：確認 Stopped 才動檔；兩段式 rename .old → 覆蓋，失敗回滾；重啟後確認新版真的在服務（Wait-ServerServing）。
    //   standalone：解壓成功後寫 ProceedMarker（server 看到才退出）→ 等 ParentPid 結束 → 覆蓋 → 重啟。
    //   非管理員且需要提權：Start-Process -Verb RunAs -Wait，回傳子行程 exit code；取消 → exit 3。
    //   已有另一個更新在進行 → exit 9；新版試跑就起不來 → exit 10；兩者都還沒動任何檔案（顯示文字在 updater_error）。
    //   結果寫 config\self_update.result（版號或 "FAILED …"），tray 下次啟動讀取。
    //   §SELF-UPDATE：NSIS 服務實際跑 tools\viplestream-svc.exe，zip 沒有這個目錄。不另外複製的話，服務程式永遠停在安裝時那一版。
    //   服務確認已停才換檔，所以不會被鎖；先改名 .old 再複製，失敗走同一條回滾。
    //   §SELF-UPDATE：解除安裝登錄的 DisplayVersion 不會跟著 zip 走。空版號不寫，避免把欄位清成空白；寫失敗不回滾，檔案已經是新的。
    constexpr const char *kWindowsScript = R"PS1(
param(
    [string]$ZipPath,
    [string]$InstallPath,
    [string]$WorkDir,
    [string]$ServiceName = 'VipleStreamServer',
    [int]$ParentPid = 0,
    [string]$Version = '',
    [string]$Sha256 = '',
    [string]$ProceedMarker = '',
    [int]$CallerPid = 0,
    [string]$ScriptSha256 = '',
    [string]$PhaseFile = '',
    [string]$CancelFile = '',
    [switch]$RecoverOnly
)
# 不依賴 script module（Get-FileHash / Expand-Archive 在某些環境的 PSModulePath 下載不到）
Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction SilentlyContinue
function Get-Sha256Hex($path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $fs = [IO.File]::OpenRead($path)
    try { $bytes = $sha.ComputeHash($fs) } finally { $fs.Dispose(); $sha.Dispose() }
    return (($bytes | ForEach-Object { $_.ToString('x2') }) -join '')
}
$ErrorActionPreference = 'Stop'
try { New-Item -ItemType Directory -Force -Path (Join-Path $InstallPath 'config') | Out-Null } catch {}
$logPath = Join-Path $InstallPath 'config\self_update.log'
function Log($m) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $m
    try { Add-Content -Path $logPath -Value $line -Encoding UTF8 } catch {}
}
function Write-Result($text) {
    # UTF-8、不帶 BOM：讀的那一方照 UTF-8 顯示。以前用 ASCII，中文 Windows 的例外訊息會變成一串問號
    try { [IO.File]::WriteAllText((Join-Path $InstallPath 'config\self_update.result'), [string]$text + "`r`n") } catch {}
}
function Set-Phase($name) {
    if (-not $PhaseFile) { return }
    try { Set-Content -LiteralPath $PhaseFile -Value $name -Encoding ASCII } catch {}
}
function Test-Sha256File($path, $expected) {
    if (-not $expected -or $expected -eq 'none' -or $expected -eq '-') { return $true }
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        Log ('ERROR: missing file for sha256 check: ' + $path)
        return $false
    }
    $h = Get-Sha256Hex $path
    if ($h -ne $expected.ToLowerInvariant()) {
        Log ('ERROR: sha256 mismatch for ' + $path + ': got ' + $h + ' expected ' + $expected)
        return $false
    }
    return $true
}
function Test-Cancelled {
    if ($CancelFile -and (Test-Path -LiteralPath $CancelFile)) {
        Log 'ERROR: update cancelled by the caller (timeout); aborting before replacing files'
        Write-Result 'FAILED update cancelled (caller timed out)'
        return $true
    }
    return $false
}
# §REVIEW-1223 R9-L1／L2：跨行程互斥。整段換檔期間握著這個檔（不共用）。第二個更新、以及服務啟動時的
# 中斷還原，都看它判斷「現在有沒有更新在跑」。行程死掉或斷電時控制代碼自動放掉，不會留下過期的鎖。
# 只有「共用違規」算有人在跑；其他開檔錯誤照舊往下做，不可以因為鎖檔本身有問題就永遠不能更新。
$script:lockStream = $null
function Open-UpdateLock {
    $lockPath = Join-Path $InstallPath 'config\self_update.lock'
    for ($n = 0; $n -lt 10; $n++) {
        try {
            $script:lockStream = [IO.File]::Open($lockPath, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
            return $true
        }
        catch {
            $ex = $_.Exception
            while ($ex.InnerException) { $ex = $ex.InnerException }
            if ($ex.HResult -ne -2147024864) {
                Log ('WARN: cannot open the update lock: ' + $ex.Message)
                return $true
            }
        }
        Start-Sleep -Milliseconds 500
    }
    return $false
}
function Close-UpdateLock {
    if ($script:lockStream) { try { $script:lockStream.Dispose() } catch {}; $script:lockStream = $null }
}
# §REVIEW-1223 R9-L1：換檔記錄（config\self_update.swap）。每一步「先寫記錄、再動檔案」，斷電後才知道要搬回什麼。
#   V1 <時間戳>／F <還沒動的檔> <大小與時間>／R <原路徑> <備份路徑>／C <新建的路徑>
#   T <版號> <新版自己報的版號>：檔案都放好了，從這裡開始啟動新版。之後才中斷的話，不能排除是新版害的（見 Write-InterruptedVersion）
#   S：不需要還原。確認新版在服務之後先寫 S 再刪掉整份記錄；沒拿到更新鎖時更早就寫（見下面）
#   U：要還原了。取消前面的 S 與 G
#   G <server 執行檔> <大小與時間>：還原沒做完、之後再試時的樣子。下次再看不一樣＝有人重新安裝過，不可以再還原
# 只在尾端加一行、不改寫整份：改寫到一半斷電的話，記錄就沒了。
$script:journalPath = Join-Path $InstallPath 'config\self_update.swap'
$script:journal = $null
function Add-SwapJournal([string]$kind, [string]$a = '', [string]$b = '') {
    if (-not $script:journal) { return }
    $bytes = [Text.Encoding]::UTF8.GetBytes($kind + "`t" + $a + "`t" + $b + "`n")
    $script:journal.Write($bytes, 0, $bytes.Length)
    $script:journal.Flush($true)
}
function Start-SwapJournal([string]$stamp) {
    $script:journal = [IO.File]::Open($script:journalPath, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::Read)
    Add-SwapJournal 'V1' $stamp
}
function Close-SwapJournal([bool]$remove) {
    # 還開著就要刪＝不必還原了。先寫 S 再刪：刪不掉（正被別的程式開著）時才不會被當成中斷
    if ($remove) { try { Add-SwapJournal 'S' } catch {} }
    if ($script:journal) { try { $script:journal.Dispose() } catch {}; $script:journal = $null }
    if ($remove) { Remove-Item -LiteralPath $script:journalPath -Force -ErrorAction SilentlyContinue }
}
# 記錄已經關起來之後再補一行
function Add-SwapNote([string]$kind, [string]$a = '', [string]$b = '') {
    if (-not (Test-Path -LiteralPath $script:journalPath -PathType Leaf)) { return }
    try {
        $script:journal = [IO.File]::Open($script:journalPath, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::Read)
        # 上一次可能停在寫到一半的那一行，先換行
        $script:journal.WriteByte(10)
        Add-SwapJournal $kind $a $b
    }
    catch { Log ('WARN: could not update the swap record: ' + $_.Exception.Message) }
    Close-SwapJournal $false
}
function Add-SwapGuard {
    $server = Join-Path $InstallPath 'viplestream-server.exe'
    Add-SwapNote 'G' $server (Get-FileStamp $server)
}
function Read-SwapJournal {
    $renamedList = @()
    $createdList = @()
    $stamps = @{}
    $started = ''
    $complete = $false
    $guard = $null
    $lines = [IO.File]::ReadAllText($script:journalPath, [Text.Encoding]::UTF8).Split([char]10)
    # 最後一段沒有換行＝寫到一半：那一步還沒動檔案，不看
    for ($i = 0; $i -lt $lines.Length - 1; $i++) {
        $f = $lines[$i].Split([char]9)
        if ($f[0] -eq 'S') { $complete = $true; continue }
        if ($f[0] -eq 'U') { $complete = $false; $guard = $null; continue }
        if ($f[0] -eq 'T' -and $f.Length -ge 3) { $started = $f[1]; continue }
        if ($f[0] -eq 'G' -and $f.Length -ge 3) { $guard = @($f[1], $f[2]); continue }
        if ($f[0] -eq 'R' -and $f.Length -ge 3) {
            if ((Test-IsPathUnderDirectory $f[1] $InstallPath) -and (Test-IsPathUnderDirectory $f[2] $InstallPath)) {
                $renamedList += ,@($f[1], $f[2])
            }
        }
        elseif ($f[0] -eq 'F' -and $f.Length -ge 3) { $stamps[$f[1]] = $f[2] }
        # 每一行都寫滿三欄；欄數不對＝寫到一半，路徑可能被截短，不可以拿來刪
        elseif ($f[0] -eq 'C' -and $f.Length -ge 3) {
            if (Test-IsPathUnderDirectory $f[1] $InstallPath) { $createdList += $f[1] }
        }
    }
    return @{ Complete = $complete; Renamed = $renamedList; Created = $createdList; Stamps = $stamps; Guard = $guard; Started = $started }
}
# 寫檔並等到內容真的在磁碟上。一般的複製與寫入只到系統快取，幾秒內斷電的話檔案大小對、內容是 0。
function Write-DurableFile([string]$path, [byte[]]$bytes) {
    $fs = [IO.File]::Open($path, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::None)
    try {
        $fs.Write($bytes, 0, $bytes.Length)
        $fs.Flush($true)
    }
    finally { $fs.Dispose() }
}
# 一次改名蓋過去（同一個磁碟區的 NTFS 是單一步驟）：目的路徑上任何時候都有一份完整的檔案。做不到回 $false、什麼都沒動。
# 不用 [IO.File]::Replace：它分成兩次改名，中途失敗會留下缺檔。
# §REVIEW-1224 M1#3：正在執行的檔案蓋不過去，除非它還有別的名字。給了 $aside 就先替目的檔多做一個硬連結（正在執行的那一份留在那裡），
# 再蓋一次。以前改走兩次改名，中間那幾毫秒路徑上沒有檔案。磁碟不支援硬連結時回 $false，由呼叫端退回舊做法。
function Move-OverFile([string]$src, [string]$dst, [string]$aside = '') {
    if (-not (Test-Path -LiteralPath $dst -PathType Leaf) -or -not (Initialize-NativeHelpers)) { return $false }
    # 1＝MOVEFILE_REPLACE_EXISTING、8＝MOVEFILE_WRITE_THROUGH
    try {
        if ([VipleSelfUpdate.Native]::MoveFileExW($src, $dst, 9)) { return $true }
        if (-not $aside -or -not [VipleSelfUpdate.Native]::CreateHardLinkW($aside, $dst, [IntPtr]::Zero)) { return $false }
        if ([VipleSelfUpdate.Native]::MoveFileExW($src, $dst, 9)) { return $true }
        Remove-Item -LiteralPath $aside -Force -ErrorAction SilentlyContinue
    }
    catch {}
    return $false
}
# 剛放好的檔案逐一寫進磁碟。要在啟動 server 之前做：之後執行檔與載入的 DLL 不能用寫入模式開。
function Sync-PlacedFiles($entries) {
    $failed = 0
    foreach ($entry in @($entries)) {
        $dst = Join-Path $InstallPath $entry.Name
        $paths = @($dst)
        if ($entry.PSIsContainer) {
            $skip = $entry.FullName.TrimEnd([char]92).Length
            $paths = @(Get-ChildItem -LiteralPath $entry.FullName -Recurse -File -Force | ForEach-Object { $dst + $_.FullName.Substring($skip) })
        }
        foreach ($path in $paths) {
            try {
                $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::Read)
                try { $fs.Flush($true) } finally { $fs.Dispose() }
            }
            catch { $failed++ }
        }
    }
    if ($failed -gt 0) { Log ('WARN: ' + $failed + ' new file(s) could not be flushed to disk') }
}
# <安裝目錄>\viple_files.txt：UTF-16LE、沒有 BOM，一行一個相對路徑。格式與讀的那一方在 own-files.nsh。
# 只增不減：舊版才有的檔案更新時不會刪，解除安裝仍要認得。
function Update-InstalledFileList([string]$packageRoot, [string]$installRoot) {
    $enc = New-Object Text.UnicodeEncoding($false, $false)
    $listPath = Join-Path $installRoot 'viple_files.txt'
    $seen = New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    $lines = New-Object 'Collections.Generic.List[string]'
    $known = @()
    if (Test-Path -LiteralPath $listPath -PathType Leaf) { $known = @([IO.File]::ReadAllLines($listPath, $enc)) }
    $prefix = $packageRoot.TrimEnd([char]92).Length + 1
    $fresh = @(Get-ChildItem -LiteralPath $packageRoot -Recurse -File -Force | ForEach-Object { $_.FullName.Substring($prefix) } |
        Where-Object { $_ -notmatch '^(?i)(config|credentials)\\' })
    foreach ($line in @($known + $fresh)) {
        if ($line -and $seen.Add($line)) { $lines.Add($line) }
    }
    $tmp = $listPath + '.new'
    [IO.File]::WriteAllLines($tmp, $lines, $enc)
    Move-Item -LiteralPath $tmp -Destination $listPath -Force
}
function Get-FileStamp([string]$path) {
    $fi = New-Object IO.FileInfo($path)
    if (-not $fi.Exists) { return 'missing' }
    return ([string]$fi.Length + '|' + $fi.LastWriteTimeUtc.Ticks)
}
# 照相反順序把舊檔搬回去、刪掉這次新建的項目。回傳沒做成的步數。
# $tolerant：從換檔記錄還原、或再試一次時用。備份不存在代表那一步還沒做、或已經搬回去，不算失敗。
# $script:rollbackMissing＝備份不見、再試也沒有用的步數（含在回傳值裡）；$script:rollbackDone＝真的動了幾個。
$script:rollbackQuiet = $false
$script:rollbackMissing = 0
$script:rollbackDone = 0
function Write-RollbackLog([string]$text) {
    if (-not $script:rollbackQuiet) { Log $text }
}
# §REVIEW-1223 R9-L1：檔案或資料夾改名。PS 5.1 的 Move-Item 遇到資料夾裡有檔案被占用時會改成一個一個搬、搬到一半才失敗，
# 留下拆成兩半的資料夾，之後就還原不回來。Directory.Move 是一次改名：不是整個成功，就是什麼都沒動。
function Move-Entry([string]$src, [string]$dst) {
    if (Test-Path -LiteralPath $src -PathType Container) { [IO.Directory]::Move($src, $dst) }
    else { Move-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop }
}
# §REVIEW-1224 M1#1：往前換檔用。資料夾裡只要有一個檔被掃毒、備份或索引程式開著，改名就失敗，通常一下子就放開。
# 改名失敗時什麼都沒動，所以可以每 0.5 秒再試。換回舊版那一邊有自己的重試（Invoke-RollbackWithRetry）。
function Move-EntryWithRetry([string]$src, [string]$dst, [int]$seconds = 15) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $waited = $false
    while ($true) {
        try {
            Move-Entry $src $dst
            if ($waited) { Log ('' + (Split-Path -Leaf $src) + ' was in use; moved aside after ' + [int]$clock.Elapsed.TotalSeconds + ' s') }
            return
        }
        catch {
            $waited = $true
            if ($clock.Elapsed.TotalSeconds -ge $seconds) {
                Log ('ERROR: ' + $_.Exception.Message)
                throw ('cannot move ' + (Split-Path -Leaf $src) + ' aside; a file in it may be in use')
            }
        }
        Start-Sleep -Milliseconds 500
    }
}
function Invoke-Rollback($renamedList, $createdList, [string]$stamp, [bool]$tolerant) {
    $failures = 0
    $renamedList = @($renamedList)
    $createdList = @($createdList)
    for ($i = $renamedList.Count - 1; $i -ge 0; $i--) {
        $dst = $renamedList[$i][0]; $old = $renamedList[$i][1]
        $rb = $null
        try {
            # 先確認備份在才讓開新檔：備份不見時留著新檔，比留一個洞好
            if (-not (Test-Path -LiteralPath $old)) {
                if ($tolerant) { continue }
                $failures++
                $script:rollbackMissing++
                Write-RollbackLog ('ERROR: rollback backup missing: ' + $old + ' (target ' + $dst + ')')
                continue
            }
            # 服務程式一步換回去：斷電後它還要能起來做還原。由它自己叫起還原時它正在執行，換下來的那一份留到下一次更新才刪。
            # 做不到（磁碟不支援硬連結）才照下面一般的做法
            if ((Split-Path -Leaf $dst) -eq 'viplestream-svc.exe' -and (Move-OverFile $old $dst (New-OldBackupPath $dst ($stamp + '-rb')))) {
                $script:rollbackDone++
                continue
            }
            if (Test-Path -LiteralPath $dst) {
                # 先把新檔改名讓開（被載入的檔案不能直接刪），舊檔移回成功後才刪讓開的檔
                $rb = New-OldBackupPath $dst ($stamp + '-rb')
                try {
                    Move-Entry $dst $rb
                }
                catch {
                    $failures++
                    Write-RollbackLog ('ERROR: rollback could not move aside ' + $dst + ' -> ' + $rb + ': ' + $_.Exception.Message)
                    continue
                }
            }
            try {
                Move-Entry $old $dst
                $script:rollbackDone++
            }
            catch {
                $failures++
                Write-RollbackLog ('ERROR: rollback could not restore ' + $old + ' -> ' + $dst + ': ' + $_.Exception.Message)
                if ($rb) { Write-RollbackLog ('ERROR: rollback left new entry at ' + $rb) }
                continue
            }
            if ($rb) {
                try { Remove-Item -LiteralPath $rb -Recurse -Force -ErrorAction Stop }
                catch {
                    Write-RollbackLog ('WARN: rollback restored ' + $dst + ' but could not delete ' + $rb + ': ' + $_.Exception.Message)
                }
            }
        }
        catch {
            $failures++
            Write-RollbackLog ('ERROR: rollback failed for ' + $dst + ': ' + $_.Exception.Message)
            if ($rb) { Write-RollbackLog ('ERROR: rollback left new entry at ' + $rb) }
        }
    }
    # §REVIEW-1215 R021：移除本次新建、原本不存在的項目
    for ($i = $createdList.Count - 1; $i -ge 0; $i--) {
        if (-not (Test-Path -LiteralPath $createdList[$i])) { continue }
        try { Remove-Item -LiteralPath $createdList[$i] -Recurse -Force -ErrorAction Stop; $script:rollbackDone++ }
        catch { Write-RollbackLog ('ERROR: rollback cleanup failed for ' + $createdList[$i] + ': ' + $_.Exception.Message) }
        if (Test-Path -LiteralPath $createdList[$i]) {
            $failures++
            Write-RollbackLog ('ERROR: rollback leftover could not be removed: ' + $createdList[$i])
        }
    }
    return [int]$failures
}
# 檔案可能正被防毒或別的程式開著，一下子就放開：每 2 秒再試，最多 $seconds 秒。回傳還沒做成的步數。
function Invoke-RollbackWithRetry($renamedList, $createdList, [string]$stamp, [bool]$tolerant, [int]$seconds) {
    $script:rollbackMissing = 0
    $left = (Invoke-Rollback $renamedList $createdList $stamp $tolerant)
    $missing = $script:rollbackMissing
    $left -= $missing
    if ($left -gt 0) {
        Log ('' + $left + ' file(s) are in use; trying again for up to ' + $seconds + ' s')
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $script:rollbackQuiet = $true
        while ($left -gt 0 -and $clock.Elapsed.TotalSeconds -lt $seconds) {
            Start-Sleep -Seconds 2
            $left = (Invoke-Rollback $renamedList $createdList $stamp $true)
        }
        $script:rollbackQuiet = $false
        if ($left -gt 0) { $left = (Invoke-Rollback $renamedList $createdList $stamp $true) }
        else { Log 'the files were released and restored' }
    }
    $script:rollbackMissing = $missing
    return [int]($left + $missing)
}
# §REVIEW-1223 R9-L1：上一次換檔被中斷（斷電、當機）就先還原成換檔前的樣子。回傳沒做成的步數。
# 沒有這一步的話，下面清 *.old 會把唯一完好的那一份刪掉。
# $script:restoreState：none＝沒有記錄或不需要還原；dropped＝有人重新安裝過，記錄丟掉；untouched＝中斷時還沒動到檔案；restored＝真的搬回去了
$script:restoreState = 'none'
function Restore-InterruptedSwap {
    $script:restoreState = 'none'
    if (-not (Test-Path -LiteralPath $script:journalPath -PathType Leaf)) { return 0 }
    $j = Read-SwapJournal
    if ($j.Complete) {
        Remove-Item -LiteralPath $script:journalPath -Force -ErrorAction SilentlyContinue
        return 0
    }
    # 中斷之後有人重新安裝或手動解壓蓋過去。這時搬回舊檔會變成新舊混雜，所以不還原。
    #   現在應該是舊版的檔（還沒動、或已經搬回去：沒有備份）跟記錄不同，或上一次沒還原完時記下的 server 執行檔（G）已經換過
    $touched = @($j.Renamed | Where-Object { Test-Path -LiteralPath $_[1] } | ForEach-Object { $_[0] })
    $replaced = $j.Guard -and (Get-FileStamp $j.Guard[0]) -ne $j.Guard[1]
    foreach ($path in @($j.Stamps.Keys)) {
        if ($touched -notcontains $path -and (Get-FileStamp $path) -ne $j.Stamps[$path]) { $replaced = $true; break }
    }
    if ($replaced) {
        Log 'an earlier update was interrupted, but the files were replaced since; dropping its record'
        Remove-Item -LiteralPath $script:journalPath -Force -ErrorAction SilentlyContinue
        $script:restoreState = 'dropped'
        return 0
    }
    Log ('previous update was interrupted while replacing files; restoring ' + @($j.Renamed).Count + ' entries')
    # server 執行檔等一下就會換掉，G 要先作廢，否則還原到一半又中斷時會被當成有人重新安裝過
    Add-SwapNote 'U'
    $script:rollbackDone = 0
    $failed = Invoke-RollbackWithRetry $j.Renamed $j.Created (Get-Date -Format 'yyyyMMddHHmmss') $true 60
    if ($script:rollbackDone -gt 0) { $script:restoreState = 'restored' } else { $script:restoreState = 'untouched' }
    if ($failed -eq 0) {
        if ($j.Started -and $script:restoreState -eq 'restored') { Write-InterruptedVersion $j.Started }
        Remove-Item -LiteralPath $script:journalPath -Force -ErrorAction SilentlyContinue
        # 上一次還原到一半就中斷時，讓開的新檔還留著
        foreach ($lf in @(Get-ChildItem -LiteralPath $InstallPath -Force -ErrorAction SilentlyContinue)) {
            if ($lf.Name -match '\.old-[0-9]+-rb(-[0-9]+)?$') { Remove-Item -LiteralPath $lf.FullName -Recurse -Force -ErrorAction SilentlyContinue }
        }
        Log ('interrupted update handled (' + $script:rollbackDone + ' item(s) restored)')
    }
    else {
        Add-SwapGuard
        Log ('ERROR: interrupted update not fully restored (' + $failed + ' step(s) failed); keeping the record for the next try')
    }
    return [int]$failed
}
# §REVIEW-1223 R9-L2：以前提早結束或被砍掉的更新留下的暫存。只刪一天以上的。
function Remove-StaleStages([string]$dir) {
    if (-not $dir -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return }
    $limit = (Get-Date).AddDays(-1)
    foreach ($d in @(Get-ChildItem -LiteralPath $dir -Directory -Force -ErrorAction SilentlyContinue)) {
        if ($d.Name -notmatch '^(stage|elevated)-[0-9a-f]{32}$' -or $d.CreationTime -gt $limit) { continue }
        try { Remove-Item -LiteralPath $d.FullName -Recurse -Force -ErrorAction Stop; Log ('removed stale ' + $d.Name) }
        catch { Log ('WARN: could not remove stale ' + $d.Name + ': ' + $_.Exception.Message) }
    }
}
# 安裝目錄底下、指定名稱的行程（比到目錄邊界）。發起更新的 CLI 行程（CallerPid）除外：它在等我們回報。
function Get-InstallProcess([string[]]$names) {
    return @(Get-Process -Name $names -ErrorAction SilentlyContinue | Where-Object {
            $_.Id -ne $CallerPid -and (Test-IsPathUnderDirectory $_.Path $InstallPath)
        })
}
# 停服務並收掉安裝目錄下的 server。回傳 $false＝服務停不下來。
function Stop-ServerForSwap {
    if ($serviceMode) {
        Log 'stopping service'
        Stop-Service -Name $ServiceName -Force -ErrorAction SilentlyContinue
        $tries = 0
        while ((Get-Service -Name $ServiceName).Status -ne 'Stopped' -and $tries -lt 30) { Start-Sleep -Seconds 1; $tries++ }
        if ((Get-Service -Name $ServiceName).Status -ne 'Stopped') {
            Log 'service did not stop in 30 s; force killing'
            Get-InstallProcess @('viplestream-svc', 'viplestream-server') | Stop-Process -Force -ErrorAction SilentlyContinue
            $tries = 0
            while ((Get-Service -Name $ServiceName).Status -ne 'Stopped' -and $tries -lt 10) { Start-Sleep -Seconds 1; $tries++ }
        }
        if ((Get-Service -Name $ServiceName).Status -ne 'Stopped') { return $false }
    }
    return $true
}
function Stop-LeftoverServers {
    Get-InstallProcess @('viplestream-server') | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
}
# ---- §REVIEW-1223 R9-M1：新版真的在服務才算更新成功 ----
# 服務一啟動就回報 Running，過幾秒才去開 server；server 開不起來時服務仍是 Running。所以要看 server 本身：
# 從本機 /serverinfo 讀得到新版號、而且同一個行程穩定一段時間。
function Initialize-NativeHelpers {
    try {
        if (-not ('VipleSelfUpdate.Native' -as [type])) {
            Add-Type -Namespace VipleSelfUpdate -Name Native -ErrorAction Stop -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll")] public static extern uint WTSGetActiveConsoleSessionId();
[System.Runtime.InteropServices.DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint mode);
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern int GetSystemMetrics(int index);
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)] public static extern bool MoveFileExW(string src, string dst, uint flags);
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)] public static extern bool CreateHardLinkW(string link, string existing, System.IntPtr reserved);
'@
        }
        return $true
    }
    catch { return $false }
}
function Stop-ServerForRollback {
    try {
        if (-not (Stop-ServerForSwap)) { Log 'WARN: the service did not stop before the rollback' }
        Stop-LeftoverServers
    }
    catch { Log ('WARN: could not stop the server before the rollback: ' + $_.Exception.Message) }
}
function Start-ServerAfterRollback {
    if ($serviceMode) { Start-Service -Name $ServiceName -ErrorAction SilentlyContinue }
    elseif (@(Get-InstallProcess @('viplestream-server')).Count -eq 0) {
        Start-Process -FilePath (Join-Path $InstallPath 'viplestream-server.exe') -WorkingDirectory $InstallPath
    }
}
# 沒有主控台工作階段時服務本來就不會開 server，這種情況不能當成新版壞了
function Test-NoConsoleSession {
    if (-not (Initialize-NativeHelpers)) { return $false }
    try { return ([VipleSelfUpdate.Native]::WTSGetActiveConsoleSessionId() -eq [uint32]::MaxValue) } catch { return $false }
}
# 正在登出或關機：這時程式開不起來、服務啟動不了都很正常
function Test-ShuttingDown {
    if (-not (Initialize-NativeHelpers)) { return $false }
    # 0x2000＝SM_SHUTTINGDOWN
    try { return ([VipleSelfUpdate.Native]::GetSystemMetrics(0x2000) -ne 0) } catch { return $false }
}
function Get-ConfiguredPort {
    try {
        $text = [IO.File]::ReadAllText((Join-Path $InstallPath 'config\sunshine.conf'))
        $m = [regex]::Match($text, '(?m)^\s*port\s*=\s*"?([0-9]{1,5})')
        if ($m.Success) { return [int]$m.Groups[1].Value }
    }
    catch {}
    return 47989
}
# 這個行程正在聽的 TCP 位址。直接看行程，改過埠、綁特定位址、用命令列改埠都對得到；也保證回應的是它、不是別的程式。
function Get-ListeningEndpoints([int]$procId) {
    $found = @()
    try {
        # 「LISTENING」這個字會翻譯，所以看遠端位址是不是全 0、埠 0
        foreach ($line in @(& (Join-Path $env:SystemRoot 'System32\netstat.exe') -ano)) {
            $m = [regex]::Match([string]$line, '^\s*TCP\s+(\S+):(\d+)\s+(?:0\.0\.0\.0|\[::\]):0\s+\S+\s+(\d+)\s*$')
            if (-not $m.Success -or [int]$m.Groups[3].Value -ne $procId) { continue }
            $addr = $m.Groups[1].Value
            if ($addr -eq '0.0.0.0') { $addr = '127.0.0.1' }
            elseif ($addr -eq '[::]') { $addr = '[::1]' }
            $found += ,@($addr, [int]$m.Groups[2].Value)
        }
    }
    catch {}
    return ,$found
}
function Get-ServerInfoVersion([string]$addr, [int]$port) {
    $resp = $null
    try {
        $req = [Net.WebRequest]::Create(('http://{0}:{1}/serverinfo' -f $addr, $port))
        $req.Proxy = $null
        $req.KeepAlive = $false
        $req.Timeout = 10000
        $req.ReadWriteTimeout = 5000
        $resp = $req.GetResponse()
        $reader = New-Object IO.StreamReader($resp.GetResponseStream())
        $buf = New-Object char[] 65536
        $n = $reader.ReadBlock($buf, 0, $buf.Length)
        $m = [regex]::Match((New-Object string($buf, 0, $n)), '<VipleStreamVersion>\s*([0-9][0-9.]*)\s*</VipleStreamVersion>')
        if ($m.Success) { return $m.Groups[1].Value }
    }
    catch {}
    finally { if ($resp) { $resp.Close() } }
    return ''
}
function Get-RunningServerVersion([int]$procId) {
    $port = Get-ConfiguredPort
    $all = Get-ListeningEndpoints $procId
    $candidates = @($all | Where-Object { $_[1] -eq $port })
    # 設定檔讀不到（不是管理員）或埠是用命令列給的：逐一問它正在聽的每個埠，小的先問
    if ($candidates.Count -eq 0) { $candidates = @($all | Sort-Object { $_[1] }) }
    # 整次最多約 25 秒：花了 10 秒就不再問下一個，每一個最多等回應 10 秒、讀內容 5 秒（Wait-ServerServing 靠這個上限認出睡眠）
    $spent = [Diagnostics.Stopwatch]::StartNew()
    foreach ($ep in $candidates) {
        if ($spent.Elapsed.TotalSeconds -ge 10) { break }
        $v = Get-ServerInfoVersion $ep[0] $ep[1]
        if ($v) { return $v }
    }
    return ''
}
# $needHttp：更新前舊版讀得到 /serverinfo 才要求新版也讀得到。更新前就讀不到（埠被占、設定有問題、server 沒開）時
# 用同樣的條件量新版沒有意義，會把每一次更新都退回去，只看行程有沒有活穩。
# 起始期限 90 秒；行程還在（慢機器在偵測編碼器、防毒在掃新檔）就延長到 180 秒。
# 已經看到成功的樣子、只差穩定時間沒走完時不看期限：這時退回去等於丟掉一個好的新版。它中途死掉或不再回應就重新照期限判斷。
# 期限不算主機睡著的時間。睡著時這支腳本也停著，醒來才發現一小段工作花了很久，所以拿「正常最多花多久」去比：
#   查一次：列行程與 netstat 正常不到 2 秒（慢機器抓 10 秒）＋HTTP 最多 25 秒，約 35 秒 → 超過 45 秒當成睡過
#   兩輪之間：只睡 1 秒 → 超過 10 秒當成睡過
# 睡過的那一段整段不計，查到一半睡著的那一次結果也不看（連線逾時是睡眠造成的）。次數有上限，機器真的慢成這樣時還是會結束。
function Wait-ServerServing([string]$expected, [bool]$needHttp, [int]$baseSeconds = 90, [int]$maxSeconds = 180, [int]$stableSeconds = 10, [int]$aliveSeconds = 30) {
    $maxRestarts = 2
    $queryLimit = 45
    $pauseLimit = 10
    $maxSleeps = 20
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $mark = 0.0
    $slept = 0.0
    $sleeps = 0
    $seen = @()
    $cur = 0
    $curSince = 0
    $okSince = -1
    $lastVersion = ''
    while ($true) {
        $raw = $clock.Elapsed.TotalSeconds
        if ($raw - $mark -gt $pauseLimit -and $sleeps -lt $maxSleeps) {
            $slept += $raw - $mark
            $sleeps++
            Log ('this PC was asleep for about ' + [int]($raw - $mark) + ' s; not counted')
        }
        $mark = $raw
        $now = $raw - $slept
        $procs = @(Get-InstallProcess @('viplestream-server'))
        $v = ''
        if ($procs.Count -eq 0) {
            $cur = 0
            $okSince = -1
        }
        else {
            if (@($procs | ForEach-Object { $_.Id }) -notcontains $cur) {
                $cur = $procs[0].Id
                $curSince = $now
                $okSince = -1
                $seen += $cur
                if ($seen.Count -gt $maxRestarts + 1) {
                    return @{ Ok = $false; Unknown = $false; Reason = ('the server keeps restarting (' + $seen.Count + ' starts in ' + [int]$now + ' s)') }
                }
            }
            $v = Get-RunningServerVersion $cur
        }
        $raw = $clock.Elapsed.TotalSeconds
        if ($raw - $mark -gt $queryLimit -and $sleeps -lt $maxSleeps) {
            $slept += $raw - $mark
            $sleeps++
            Log ('this PC was asleep for about ' + [int]($raw - $mark) + ' s; not counted')
            $mark = $raw
            continue
        }
        $mark = $raw
        $now = $raw - $slept
        if ($cur -ne 0) {
            if ($v) { $lastVersion = $v }
            if ($v -and (-not $expected -or $v -eq $expected)) {
                if ($okSince -lt 0) {
                    $okSince = $now
                    Log ('server answers /serverinfo with version ' + $v + ' after ' + [int]$now + ' s')
                }
                if ($now - $okSince -ge $stableSeconds) { return @{ Ok = $true; Unknown = $false; Reason = '' } }
            }
            else { $okSince = -1 }
            if (-not $needHttp -and $now - $curSince -ge $aliveSeconds) {
                Log 'server process is stable; /serverinfo was not reachable before the update either, so it is not required'
                return @{ Ok = $true; Unknown = $false; Reason = '' }
            }
        }
        # 重啟次數有上限，所以 $settling 不會讓迴圈無限延長
        $settling = $okSince -ge 0 -or (-not $needHttp -and $cur -ne 0)
        if (-not $settling -and $now -ge $baseSeconds -and ($cur -eq 0 -or $now -ge $maxSeconds)) {
            if ($serviceMode -and $seen.Count -eq 0 -and (Test-NoConsoleSession)) {
                return @{ Ok = $false; Unknown = $true; Reason = 'there is no console session, so the service does not start the server' }
            }
            $why = 'the server did not answer /serverinfo'
            if ($seen.Count -eq 0) { $why = 'the server process never started' }
            elseif ($cur -eq 0) { $why = 'the server process exited' }
            elseif ($lastVersion -and $expected -and $lastVersion -ne $expected) { $why = 'the running server reports version ' + $lastVersion }
            return @{ Ok = $false; Unknown = $false; Reason = ($why + ' within ' + [int]$now + ' s') }
        }
        Start-Sleep -Milliseconds 1000
    }
}
# 動任何檔案之前，先在暫存目錄把新版跑一次 --version（不開連接埠、設定寫在暫存目錄裡）。
# 開不起來（缺 DLL、啟動就崩、被防毒擋下）就不停服務。跑不出結論（逾時、不能執行）不擋，後面還有上面那一關。
function Invoke-NewServerProbe([string]$exePath) {
    $dir = Split-Path -Parent $exePath
    $outFile = Join-Path $dir 'viple_probe.out'
    $errFile = Join-Path $dir 'viple_probe.err'
    $text = ''
    try {
        # 子行程繼承錯誤模式：缺 DLL 時直接以錯誤碼結束，不跳系統對話框
        if (Initialize-NativeHelpers) { [void][VipleSelfUpdate.Native]::SetErrorMode(0x8003) }
        $p = Start-Process -FilePath $exePath -ArgumentList '--version' -WorkingDirectory $dir -PassThru -WindowStyle Hidden -RedirectStandardOutput $outFile -RedirectStandardError $errFile
        $null = $p.Handle
        if (-not $p.WaitForExit(60000)) {
            try { $p.Kill(); [void]$p.WaitForExit(5000) } catch {}
            Log 'WARN: the new server did not finish --version in 60 s; continuing'
            return @{ Ok = $true; Version = '' }
        }
        $code = $p.ExitCode
        try { $text = [IO.File]::ReadAllText($outFile) } catch {}
        if ($code -ne 0) {
            Log ('ERROR: the new server exits with code ' + $code + ' (0x' + $code.ToString('X8') + ') for --version')
            return @{ Ok = $false; Version = '' }
        }
    }
    catch {
        Log ('WARN: could not try the new server before replacing files: ' + $_.Exception.Message)
        return @{ Ok = $true; Version = '' }
    }
    finally {
        Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
    }
    $m = [regex]::Match($text, 'version:\s*([0-9]+(?:\.[0-9]+)+)')
    if ($m.Success) { return @{ Ok = $true; Version = $m.Groups[1].Value } }
    return @{ Ok = $true; Version = '' }
}
# §REVIEW-1224 M1#4：記憶體一時不夠、或剛好在關機，好的新版也會以非 0 結束。隔 3 秒再試一次，兩次都不行才算開不起來。
function Test-NewServerBinary([string]$exePath) {
    $r = Invoke-NewServerProbe $exePath
    if ($r.Ok) { return $r }
    Start-Sleep -Seconds 3
    Log 'trying the new server once more'
    return (Invoke-NewServerProbe $exePath)
}
# 這一版在這台起不來：記下來，背景自動更新不再裝同一版（使用者從選單或命令列仍可以裝）
function Write-BadVersion([string]$bad = $Version) {
    if (-not $bad) { return }
    if (Test-ShuttingDown) {
        Log ('Windows is shutting down; not marking version ' + $bad + ' as bad')
        return
    }
    $epoch = [int64]((Get-Date).ToUniversalTime() - [datetime]'1970-01-01').TotalSeconds
    try { Set-Content -LiteralPath (Join-Path $InstallPath 'config\self_update.bad') -Value ($bad + ' ' + $epoch) -Encoding ASCII } catch {}
}
# §REVIEW-1224 M1#4：新版啟動之後、還沒確認就中斷，已經還原成舊版。可能是新版讓整台當掉，也可能只是剛好斷電或重開機：
# 第一次只把版號記在 config\self_update.interrupted，同一版第二次才當成起不來。確認成功時兩個檔都刪掉。
function Write-InterruptedVersion([string]$name) {
    $path = Join-Path $InstallPath 'config\self_update.interrupted'
    $before = ''
    try { $before = ([IO.File]::ReadAllText($path)).Trim() } catch {}
    if ($before -eq $name) {
        Log ('version ' + $name + ' was interrupted right after starting for the second time; marking it as bad')
        Write-BadVersion $name
        Remove-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
        return
    }
    Log ('version ' + $name + ' was interrupted right after starting; it may be installed once more')
    try { [IO.File]::WriteAllText($path, $name + "`r`n") } catch {}
}
function Test-FileLocked([string]$path) {
    try {
        $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
        $fs.Dispose()
        return $false
    }
    catch {
        return $true
    }
}
function Test-IsVrOldBackupName([string]$name) {
    if (-not $name) { return $false }
    $leaf = [IO.Path]::GetFileName($name)
    if (-not $leaf) { return $false }
    $idx = $leaf.LastIndexOf('.old-', [StringComparison]::OrdinalIgnoreCase)
    if ($idx -le 0) { return $false }
    $tail = $leaf.Substring($idx)
    return ($tail -match '(?i)^\.old-[0-9]+(?:-rb(?:-[0-9]+)?|-[0-9]+(?:-rb)?)?$')
}
function New-OldBackupPath([string]$path, [string]$suffix) {
    $candidate = $path + '.old-' + $suffix
    $n = 1
    while (Test-Path -LiteralPath $candidate) {
        $candidate = $path + '.old-' + $suffix + '-' + $n
        $n++
    }
    return $candidate
}
function Add-UniqueItem($list, [string]$value) {
    if ($list -notcontains $value) {
        [void]$list.Add($value)
    }
}
function Get-SteamInstallPath {
    foreach ($key in @('HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam')) {
        try {
            $value = (Get-ItemProperty -LiteralPath $key -ErrorAction Stop).InstallPath
            if ($value) {
                $s = ([string]$value).Trim()
                if ($s.Length -ge 2 -and $s.StartsWith('"') -and $s.EndsWith('"')) {
                    $s = $s.Substring(1, $s.Length - 2)
                }
                if ($s) {
                    try { return [IO.Path]::GetFullPath($s) } catch { return $s }
                }
            }
        }
        catch {}
    }
    return ''
}
function Test-IsPathUnderDirectory([string]$path, [string]$directory) {
    if (-not $path -or -not $directory) { return $false }
    try {
        $p = [IO.Path]::GetFullPath($path).TrimEnd([char]92)
        $d = [IO.Path]::GetFullPath($directory).TrimEnd([char]92)
    }
    catch { return $false }
    if (-not $p -or -not $d) { return $false }
    if ($p.Equals($d, [StringComparison]::OrdinalIgnoreCase)) { return $false }
    return $p.StartsWith($d + [string][char]92, [StringComparison]::OrdinalIgnoreCase)
}
function Assert-NoTypeConflict([string]$srcPath, [string]$dstPath) {
    if (-not (Test-Path -LiteralPath $dstPath)) { return }
    $srcIsDir = Test-Path -LiteralPath $srcPath -PathType Container
    $dstIsDir = Test-Path -LiteralPath $dstPath -PathType Container
    if ($srcIsDir -ne $dstIsDir) {
        $srcKind = 'file'
        $dstKind = 'file'
        if ($srcIsDir) { $srcKind = 'directory' }
        if ($dstIsDir) { $dstKind = 'directory' }
        throw ('type conflict at ' + $dstPath + ': existing is ' + $dstKind + ', package is ' + $srcKind)
    }
}
function Get-FileLockHolders([string[]]$Paths) {
    if (-not $Paths -or $Paths.Count -eq 0) { return ,@() }
    try {
        if (-not ('VipleSelfUpdate.RestartManager' -as [type])) {
            Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace VipleSelfUpdate {
    public static class RestartManager {
        [StructLayout(LayoutKind.Sequential)]
        public struct FILETIME {
            public uint dwLowDateTime;
            public uint dwHighDateTime;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct RM_UNIQUE_PROCESS {
            public int dwProcessId;
            public FILETIME ProcessStartTime;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        public struct RM_PROCESS_INFO {
            public RM_UNIQUE_PROCESS Process;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)]
            public string strAppName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)]
            public string strServiceShortName;
            public int ApplicationType;
            public uint AppStatus;
            public uint TSSessionId;
            [MarshalAs(UnmanagedType.Bool)]
            public bool bRestartable;
        }

        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
        private static extern int RmStartSession(out uint pSessionHandle, int dwSessionFlags, StringBuilder strSessionKey);

        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
        private static extern int RmRegisterResources(uint pSessionHandle, uint nFiles, string[] rgsFilenames, uint nApplications, RM_UNIQUE_PROCESS[] rgApplications, uint nServices, string[] rgsServiceNames);

        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)]
        private static extern int RmGetList(uint pSessionHandle, out uint pnProcInfoNeeded, ref uint pnProcInfo, [In, Out] RM_PROCESS_INFO[] rgAffectedApps, ref uint lpdwRebootReasons);

        [DllImport("rstrtmgr.dll")]
        private static extern int RmEndSession(uint pSessionHandle);

        public static int[] GetFileLockHolders(string[] paths) {
            if (paths == null || paths.Length == 0) {
                return new int[0];
            }
            uint session = 0;
            bool started = false;
            try {
                StringBuilder key = new StringBuilder(33);
                int rc = RmStartSession(out session, 0, key);
                if (rc != 0) {
                    return null;
                }
                started = true;
                rc = RmRegisterResources(session, (uint)paths.Length, paths, 0, null, 0, null);
                if (rc != 0) {
                    return null;
                }
                uint needed = 0;
                uint count = 0;
                uint reasons = 0;
                RM_PROCESS_INFO[] infos = null;
                for (int attempt = 0; attempt < 8; ++attempt) {
                    rc = RmGetList(session, out needed, ref count, infos, ref reasons);
                    if (rc == 0) {
                        if (count == 0 || infos == null) {
                            return new int[0];
                        }
                        List<int> pids = new List<int>();
                        HashSet<int> seen = new HashSet<int>();
                        int n = (int)Math.Min(count, (uint)infos.Length);
                        for (int i = 0; i < n; ++i) {
                            int pid = infos[i].Process.dwProcessId;
                            if (pid > 0 && seen.Add(pid)) {
                                pids.Add(pid);
                            }
                        }
                        return pids.ToArray();
                    }
                    if (rc != 234 || needed == 0) {
                        return null;
                    }
                    int alloc = (int)needed;
                    if (alloc < 1) {
                        alloc = 1;
                    }
                    infos = new RM_PROCESS_INFO[alloc];
                    count = (uint)alloc;
                }
                return null;
            }
            catch {
                return null;
            }
            finally {
                if (started) {
                    try { RmEndSession(session); } catch {}
                }
            }
        }
    }
}
'@ -Language CSharp -ErrorAction Stop
        }
    }
    catch {
        return $null
    }
    try {
        $pids = [VipleSelfUpdate.RestartManager]::GetFileLockHolders([string[]]$Paths)
        if ($null -eq $pids) { return $null }
        return ,$pids
    }
    catch {
        return $null
    }
}
function Get-VrLockDecision([string]$vrDir) {
    $lockedFiles = New-Object System.Collections.ArrayList
    $lockedOldFiles = New-Object System.Collections.ArrayList
    if (Test-Path -LiteralPath $vrDir -PathType Container) {
        foreach ($vf in @(Get-ChildItem -LiteralPath $vrDir -Recurse -File -Force -ErrorAction SilentlyContinue)) {
            if (Test-FileLocked $vf.FullName) {
                if (Test-IsVrOldBackupName $vf.Name) {
                    [void]$lockedOldFiles.Add($vf.FullName)
                }
                else {
                    [void]$lockedFiles.Add($vf.FullName)
                }
            }
        }
    }
    if ($lockedFiles.Count -eq 0 -and $lockedOldFiles.Count -eq 0) {
        return @{
            Action = 'normal'
            HeldBy = ''
            Reason = 'vr files not in use'
            LockedFiles = @()
            LockedOldFiles = @()
        }
    }
    $lockedPaths = [string[]](@($lockedFiles) + @($lockedOldFiles))
    $holders = Get-FileLockHolders $lockedPaths
    if ($null -eq $holders) {
        return @{
            Action = 'abort'
            HeldBy = 'unknown'
            Reason = 'vr files in use (holder list unavailable, Restart Manager query failed)'
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    $holderPids = @($holders)
    if ($holderPids.Count -eq 0) {
        return @{
            Action = 'abort'
            HeldBy = 'unknown'
            Reason = 'vr files in use (Restart Manager reported no holding process)'
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    $steamRoot = Get-SteamInstallPath
    $steamVrProcs = New-Object System.Collections.ArrayList
    $steamHolders = New-Object System.Collections.ArrayList
    $nonSteamHolders = New-Object System.Collections.ArrayList
    $unknownHolders = New-Object System.Collections.ArrayList
    foreach ($holderPid in $holderPids) {
        $proc = $null
        try { $proc = Get-Process -Id ([int]$holderPid) -ErrorAction Stop } catch {}
        $pname = ''
        if ($proc) {
            try { $pname = [string]$proc.ProcessName } catch {}
        }
        $pLower = $pname.ToLowerInvariant()
        if ($pLower.EndsWith('.exe')) { $pLower = $pLower.Substring(0, $pLower.Length - 4) }
        if (-not $pLower) {
            Add-UniqueItem $unknownHolders ("unknown (pid $holderPid)")
            continue
        }
        $procLabel = "$pLower.exe (pid $holderPid)"
        if ($pLower -in @('vrserver', 'vrcompositor', 'vrmonitor')) {
            Add-UniqueItem $steamVrProcs $procLabel
        }
        elseif ($pLower -in @('steam', 'steamwebhelper')) {
            $procPath = ''
            if ($proc) {
                try { $procPath = [string]$proc.Path } catch {}
            }
            if (-not $procPath -or -not $steamRoot) {
                Add-UniqueItem $unknownHolders $procLabel
            }
            elseif (Test-IsPathUnderDirectory $procPath $steamRoot) {
                Add-UniqueItem $steamHolders $procLabel
            }
            else {
                Add-UniqueItem $nonSteamHolders $procLabel
            }
        }
        else {
            Add-UniqueItem $nonSteamHolders $procLabel
        }
    }
    if ($steamVrProcs.Count -gt 0) {
        return @{
            Action = 'abort'
            HeldBy = 'steamvr'
            Reason = 'vr files in use by SteamVR (' + ($steamVrProcs -join ', ') + ')'
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    if ($nonSteamHolders.Count -gt 0) {
        return @{
            Action = 'abort'
            HeldBy = 'other'
            Reason = 'vr files in use by ' + ($nonSteamHolders -join ', ')
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    if ($unknownHolders.Count -gt 0) {
        $reason = 'vr files in use by unknown process(es): ' + ($unknownHolders -join ', ')
        if (-not $steamRoot) { $reason += ' (Steam install path unavailable)' }
        return @{
            Action = 'abort'
            HeldBy = 'unknown'
            Reason = $reason
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    if ($steamHolders.Count -gt 0) {
        return @{
            Action = 'in_place'
            HeldBy = 'steam'
            Reason = 'vr files held by the Steam client (' + ($steamHolders -join ', ') + ')'
            LockedFiles = @($lockedFiles)
            LockedOldFiles = @($lockedOldFiles)
        }
    }
    return @{
        Action = 'abort'
        HeldBy = 'unknown'
        Reason = 'vr files in use (holder not identified by Restart Manager)'
        LockedFiles = @($lockedFiles)
        LockedOldFiles = @($lockedOldFiles)
    }
}
function Replace-VrDirInPlace([string]$srcVr, [string]$dstVr, [string]$ts) {
    $srcPrefix = [IO.Path]::GetFullPath($srcVr).TrimEnd([char]92) + [string][char]92
    $movedAside = 0
    $srcRelSet = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)

    $srcDirs = @(Get-ChildItem -LiteralPath $srcVr -Recurse -Directory -Force -ErrorAction SilentlyContinue | Sort-Object { $_.FullName.Length })
    $srcFiles = @(Get-ChildItem -LiteralPath $srcVr -Recurse -File -Force -ErrorAction SilentlyContinue)

    # 型別衝突直接中止（在動任何檔案之前先驗完）：舊的是檔案、新的是目錄，或反過來
    foreach ($sd in $srcDirs) {
        $rel = $sd.FullName.Substring($srcPrefix.Length)
        $dd = Join-Path $dstVr $rel
        if (Test-Path -LiteralPath $dd -PathType Leaf) {
            throw ('type conflict at ' + $dd + ': existing is file, package is directory')
        }
    }
    foreach ($sf in $srcFiles) {
        $rel = $sf.FullName.Substring($srcPrefix.Length)
        $df = Join-Path $dstVr $rel
        if (Test-Path -LiteralPath $df -PathType Container) {
            throw ('type conflict at ' + $df + ': existing is directory, package is file')
        }
    }

    foreach ($sd in $srcDirs) {
        $rel = $sd.FullName.Substring($srcPrefix.Length)
        $dd = Join-Path $dstVr $rel
        if (-not (Test-Path -LiteralPath $dd -PathType Container)) {
            Add-SwapJournal 'C' $dd
            New-Item -ItemType Directory -Force -Path $dd | Out-Null
            $script:created += $dd
        }
    }

    foreach ($sf in $srcFiles) {
        $rel = $sf.FullName.Substring($srcPrefix.Length)
        [void]$srcRelSet.Add($rel)
        $df = Join-Path $dstVr $rel
        $parent = Split-Path -Parent $df
        if (-not (Test-Path -LiteralPath $parent -PathType Container)) {
            Add-SwapJournal 'C' $parent
            New-Item -ItemType Directory -Force -Path $parent | Out-Null
            $script:created += $parent
        }
        if (Test-Path -LiteralPath $df -PathType Leaf) {
            # 先改名挪開再放入新檔：Windows 上被載入的 DLL 不能覆寫但可以同磁碟區改名
            $wasLocked = Test-FileLocked $df
            $aside = New-OldBackupPath $df $ts
            Add-SwapJournal 'R' $df $aside
            Move-EntryWithRetry $df $aside 5
            $script:renamed += ,@($df, $aside)
            if ($wasLocked) { $movedAside++ }
        }
        else {
            Add-SwapJournal 'C' $df
            $script:created += $df
        }
        Copy-Item -LiteralPath $sf.FullName -Destination $df -Force
    }

    $dstPrefix = [IO.Path]::GetFullPath($dstVr).TrimEnd([char]92) + [string][char]92
    foreach ($df in @(Get-ChildItem -LiteralPath $dstVr -Recurse -File -Force -ErrorAction SilentlyContinue)) {
        if (Test-IsVrOldBackupName $df.Name) { continue }
        $rel = $df.FullName.Substring($dstPrefix.Length)
        if (-not $srcRelSet.Contains($rel)) {
            $wasLocked = Test-FileLocked $df.FullName
            $aside = New-OldBackupPath $df.FullName $ts
            Add-SwapJournal 'R' $df.FullName $aside
            Move-EntryWithRetry $df.FullName $aside 5
            $script:renamed += ,@($df.FullName, $aside)
            if ($wasLocked) { $movedAside++ }
        }
    }

    return [int]$movedAside
}
# Steam Controller 虛擬 HID。用安裝目錄裡目前那一份腳本：更新時裝新版驅動，回滾後再跑一次就換回舊版驅動。
function Update-HidDriver {
    # 只有安裝目錄裡有腳本，而且這台本來就有裝置節點或驅動套件，才跑預設模式（不帶 -Reinstall）。
    # 失敗只記 log，不能丟出例外，否則外層 catch 會把已經蓋好的檔案回滾掉。
    try {
        $ErrorActionPreference = 'Continue'
        $hidScript = $null
        foreach ($hidCandidate in @(
                (Join-Path $InstallPath 'Install-VipleSCHid.ps1'),
                (Join-Path (Join-Path $InstallPath 'sc_hid_driver') 'Install-VipleSCHid.ps1')
            )) {
            if (Test-Path -LiteralPath $hidCandidate -PathType Leaf) {
                $hidScript = $hidCandidate
                break
            }
        }
        if (-not $hidScript) {
            Log 'Install-VipleSCHid.ps1 not in the install directory; skipping HID driver update'
        }
        else {
            $hidPresent = $false
            try {
                $nodes = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
                        $_.InstanceId -like 'ROOT\*' -and (
                            $_.InstanceId -like '*VID_28DE&PID_1302*' -or
                            $_.InstanceId -like '*SteamController*' -or
                            $_.HardwareID -like '*VID_28DE&PID_1302*' -or
                            $_.HardwareID -like '*SteamController*'
                        )
                    })
                if ($nodes.Count -gt 0) { $hidPresent = $true }
            }
            catch { }
            if (-not $hidPresent) {
                try {
                    $enum = & (Join-Path $env:SystemRoot 'System32\pnputil.exe') /enum-drivers 2>&1 | Out-String
                    if ($enum -match 'VipleSCHid\.inf') { $hidPresent = $true }
                }
                catch { }
            }
            if (-not $hidPresent) {
                Log 'Steam Controller HID not installed; not installing it during update'
            }
            else {
                Log 'Steam Controller HID already present; running Install-VipleSCHid.ps1'
                $ps51 = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
                $hidOut = Join-Path $InstallPath 'config\hid_update.log'
                $hidErr = Join-Path $InstallPath 'config\hid_update.err.log'
                $p = Start-Process -FilePath $ps51 -ArgumentList @(
                        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $hidScript + '"')
                    ) -PassThru -WindowStyle Hidden -RedirectStandardOutput $hidOut -RedirectStandardError $hidErr
                # 先讓 Process 物件快取 handle，否則 5.1 的 ExitCode 讀出來是空的（§REVIEW-1203 #38）
                $null = $p.Handle
                if (-not $p.WaitForExit(180000)) {
                    try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch { }
                    Log 'WARN: Install-VipleSCHid.ps1 timed out after 180s'
                }
                else {
                    Log ('Install-VipleSCHid.ps1 exit=' + $p.ExitCode)
                }
            }
        }
    }
    catch {
        Log ('WARN: Steam Controller HID update failed: ' + $_.Exception.Message)
    }
}
# §REVIEW-1223 R9-L1：服務啟動時發現上一次換檔被中斷，會用這個模式把舊檔搬回去（tools\sunshinesvc.cpp）。只還原、不更新。
if ($RecoverOnly) {
    if (-not (Open-UpdateLock)) { exit 9 }
    $failed = 1
    try { $failed = Restore-InterruptedSwap } catch { Log ('ERROR: recovery failed: ' + $_.Exception.Message) }
    if ($failed -eq 0 -and $script:restoreState -eq 'restored') {
        Write-Result 'FAILED the update was interrupted; the previous version was restored'
        # 中斷前可能已經裝了新版的虛擬 HID 驅動，換回跟舊版同一份
        Update-HidDriver
    }
    elseif ($failed -eq 0 -and $script:restoreState -eq 'untouched') { Write-Result 'FAILED the update was interrupted before any file was replaced' }
    Close-UpdateLock
    if ($failed -eq 0) { exit 0 }
    exit 1
}
Set-Phase 'starting'
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$serviceMode = $false
try {
    $imagePath = (Get-ItemProperty -Path ("HKLM:\SYSTEM\CurrentControlSet\Services\" + $ServiceName) -ErrorAction SilentlyContinue).ImagePath
    if (-not $imagePath) {
        $svcObj = Get-CimInstance Win32_Service -Filter "Name='$ServiceName'" -ErrorAction SilentlyContinue
        if ($svcObj) { $imagePath = $svcObj.PathName }
    }
    if ($imagePath) {
        $svcExe = ($imagePath -replace '^"([^"]+)".*$', '$1')
        $serviceMode = $svcExe.StartsWith($InstallPath.TrimEnd([char]92) + [string][char]92, [StringComparison]::OrdinalIgnoreCase)
    }
} catch {}
$needAdmin = $serviceMode
if (-not $needAdmin) {
    try { $probe = Join-Path $InstallPath ('.self_update_probe_' + [guid]::NewGuid().ToString('N')); [IO.File]::WriteAllText($probe, 'x'); Remove-Item $probe -Force } catch { $needAdmin = $true }
}
Log "self-update invoked: version=$Version admin=$isAdmin serviceMode=$serviceMode needAdmin=$needAdmin install=$InstallPath work=$WorkDir"
# §SELF-UPDATE：提權前再核對一次下載後驗過的雜湊。提權後（child）會再驗一次，
# 並在只有 Admin/SYSTEM 可寫的目錄裡用複本，避免提權前後被一般使用者換掉。
if (-not (Test-Sha256File $PSCommandPath $ScriptSha256)) {
    Write-Result 'FAILED updater script sha256 mismatch'
    exit 6
}
if (-not (Test-Sha256File $ZipPath $Sha256)) {
    Write-Result 'FAILED sha256 mismatch'
    exit 4
}
Log 'pre-elevation sha256 verified'
if ($needAdmin -and -not $isAdmin) {
    Log 'elevating via UAC'
    try {
        # §SELF-UPDATE：要提權時腳本在 %LOCALAPPDATA%（同一個使用者寫得到）。提權的子行程如果直接
        # -File 執行這個檔，UAC 之前被換掉的腳本就會以管理員身分跑，它自己的雜湊檢查也是換過的。
        # 改成：子行程跑一段寫在命令列裡的開機程式（按下 UAC 時就固定了），先把腳本複製到只有
        # Admin/SYSTEM 可寫的 <install>\config\update\elevated-*，驗過 ScriptSha256 才執行那個複本。
        if (-not $ScriptSha256) {
            Write-Result 'FAILED updater script sha256 missing'
            exit 6
        }
        function Format-PsLiteral([string]$s) { return "'" + $s.Replace("'", "''") + "'" }
        $call = '& $dst -ZipPath ' + (Format-PsLiteral $ZipPath) + ' -InstallPath ' + (Format-PsLiteral $InstallPath) +
                ' -WorkDir ' + (Format-PsLiteral $WorkDir) + ' -ServiceName ' + (Format-PsLiteral $ServiceName) +
                ' -ParentPid ' + [int]$ParentPid + ' -Sha256 ' + (Format-PsLiteral $Sha256) +
                ' -ProceedMarker ' + (Format-PsLiteral $ProceedMarker) + ' -CallerPid ' + [int]$CallerPid +
                ' -ScriptSha256 ' + (Format-PsLiteral $ScriptSha256)
        if ($Version) { $call += ' -Version ' + (Format-PsLiteral $Version) }
        if ($PhaseFile) { $call += ' -PhaseFile ' + (Format-PsLiteral $PhaseFile) }
        if ($CancelFile) { $call += ' -CancelFile ' + (Format-PsLiteral $CancelFile) }
        $boot = @(
            '$ErrorActionPreference = ''Stop'''
            'try {'
            ('  $root = Join-Path (Join-Path ' + (Format-PsLiteral $InstallPath) + ' ''config'') ''update''')
            '  New-Item -ItemType Directory -Force -Path $root | Out-Null'
            '  $dir = Join-Path $root (''elevated-'' + [guid]::NewGuid().ToString(''N''))'
            '  New-Item -ItemType Directory -Force -Path $dir | Out-Null'
            '  $dst = Join-Path $dir ''self_update.ps1'''
            ('  Copy-Item -LiteralPath ' + (Format-PsLiteral $PSCommandPath) + ' -Destination $dst -Force')
            '  $sha = [System.Security.Cryptography.SHA256]::Create()'
            '  $fs = [IO.File]::OpenRead($dst)'
            '  try { $bytes = $sha.ComputeHash($fs) } finally { $fs.Dispose(); $sha.Dispose() }'
            '  $h = (($bytes | ForEach-Object { $_.ToString(''x2'') }) -join '''')'
            ('  if ($h -ne ' + (Format-PsLiteral $ScriptSha256.ToLowerInvariant()) + ') {')
            '    Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue'
            '    exit 6'
            '  }'
            '} catch {'
            '  if ($dir) { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue }'
            '  exit 7'
            '}'
            $call
            '$rc = $LASTEXITCODE'
            'Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue'
            'exit $rc'
        ) -join "`n"
        $enc = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($boot))
        $argList = @('-NoProfile','-ExecutionPolicy','Bypass','-EncodedCommand',$enc)
        $p = Start-Process -FilePath 'powershell.exe' -ArgumentList $argList -Verb RunAs -WindowStyle Hidden -Wait -PassThru
        Log ("elevated child exit=" + $p.ExitCode)
        if ($p.ExitCode -eq 6) { Write-Result 'FAILED updater script sha256 mismatch after elevation' }
        elseif ($p.ExitCode -eq 7) { Write-Result 'FAILED cannot stage update inputs' }
        exit $p.ExitCode
    }
    catch {
        Log ('ERROR: elevation cancelled/failed: ' + $_.Exception.Message)
        Write-Result ('FAILED elevation cancelled')
        exit 3
    }
}
$renamed = @()
# §REVIEW-1215 R021：記下本次新建的頂層項目，失敗回滾時一併刪除，避免新檔案殘留
$created = @()
$ts = Get-Date -Format 'yyyyMMddHHmmss'
$stage = ''
$secureStage = ''
$swapStarted = $false
$keepBackups = $false
$placedStamp = ''
$startingNew = $false
$verifiedNew = $false
$script:hidTouched = $false
# §REVIEW-1223 R9-L2：同時只能有一個更新。拿不到鎖就什麼都不動；不寫結果檔，那是正在跑的那一個要寫的。
if (-not (Open-UpdateLock)) {
    Log 'ERROR: another update is already in progress; nothing was changed'
    exit 9
}
try {
    Remove-StaleStages (Join-Path (Join-Path $InstallPath 'config') 'update')
    Remove-StaleStages $WorkDir
    # §SELF-UPDATE：zip 不在 <install>\config\update（只有 Admin/SYSTEM 可寫）底下時，例如提權的
    # standalone 更新（zip 在 %LOCALAPPDATA%），先複製進受保護的目錄再對複本重算 sha256，之後只用複本，
    # 驗完到解壓之間不會被一般使用者換掉。注意提權後試寫安裝目錄會成功，$needAdmin 在這裡是 false，
    # 所以條件不能看 $needAdmin。
    $secureRoot = Join-Path (Join-Path $InstallPath 'config') 'update'
    $zipFull = [IO.Path]::GetFullPath($ZipPath)
    $rootFull = [IO.Path]::GetFullPath($secureRoot).TrimEnd('\') + '\'
    if ($isAdmin -and -not $zipFull.StartsWith($rootFull, [StringComparison]::OrdinalIgnoreCase)) {
        try {
            New-Item -ItemType Directory -Force -Path $secureRoot | Out-Null
            $secureStage = Join-Path $secureRoot ('elevated-' + [guid]::NewGuid().ToString('N'))
            New-Item -ItemType Directory -Force -Path $secureStage | Out-Null
            $secureZip = Join-Path $secureStage (Split-Path -Leaf $ZipPath)
            Copy-Item -LiteralPath $ZipPath -Destination $secureZip -Force
            if (-not (Test-Sha256File $secureZip $Sha256)) {
                Write-Result 'FAILED sha256 mismatch after elevation'
                exit 4
            }
            Log ('staged the package in ' + $secureStage + ' and re-verified sha256')
            $ZipPath = $secureZip
        }
        catch {
            Log ('ERROR: cannot stage update inputs: ' + $_.Exception.Message)
            Write-Result 'FAILED cannot stage update inputs'
            exit 7
        }
    }
    if ($Sha256 -and $Sha256 -ne 'none' -and $Sha256 -ne '-') { Log 'sha256 verified' }
    if (Test-Cancelled) { exit 8 }
    # §REVIEW-1215 R021：提權後 stage 不可放在一般使用者可寫的 WorkDir，否則解壓到複製之間可被替換。
    # 管理員子行程一律解壓到只有 Admin/SYSTEM 可寫的 <install>\config\update。
    if ($isAdmin) {
        New-Item -ItemType Directory -Force -Path $secureRoot | Out-Null
        $stage = Join-Path $secureRoot ('stage-' + [guid]::NewGuid().ToString('N'))
    }
    else {
        $stage = Join-Path $WorkDir ('stage-' + [guid]::NewGuid().ToString('N'))
    }
    # PowerShell 5.1 在編譯整支腳本時就解析型別字面值，Add-Type 之後的 [ZipFile] 仍會
    # 「找不到類型」；改用 [Type]::GetType 在執行期取型別再呼叫靜態方法。
    $zipType = [Type]::GetType('System.IO.Compression.ZipFile, System.IO.Compression.FileSystem, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089')
    if ($zipType) { $zipType::ExtractToDirectory($ZipPath, $stage) }
    else { Expand-Archive -Path $ZipPath -DestinationPath $stage -Force }
    $exe = Get-ChildItem -Path $stage -Recurse -File -Force -Filter 'viplestream-server.exe' | Select-Object -First 1
    if (-not $exe) { Log 'ERROR: viplestream-server.exe not found in package'; Write-Result 'FAILED package has no server exe'; exit 2 }
    $root = $exe.DirectoryName
    # §REVIEW-1223 R9-M1：先試跑新版，開不起來就不停服務
    $probe = Test-NewServerBinary $exe.FullName
    if (-not $probe.Ok) {
        Write-BadVersion
        Write-Result ('FAILED version ' + $Version + ' does not start on this PC; nothing was changed')
        exit 10
    }
    # 換檔後要看到的版號：以那支程式自己報的為準
    $expectedVersion = $probe.Version
    if (-not $expectedVersion) { $expectedVersion = $Version }
    # 換檔前舊版讀不讀得到 /serverinfo：決定換檔後能不能用同一個方法判斷
    $servedBefore = $false
    foreach ($sp in @(Get-InstallProcess @('viplestream-server'))) {
        if (Get-RunningServerVersion $sp.Id) { $servedBefore = $true; break }
    }
    # 更新前有沒有一個活得久的 server。沒有的話（例如埠被別的程式占用，一啟動就結束、服務一直重開它），新版起不來不能怪新版
    $stableBefore = $servedBefore
    foreach ($sp in @(Get-InstallProcess @('viplestream-server'))) {
        try { if (((Get-Date) - $sp.StartTime).TotalSeconds -ge 60) { $stableBefore = $true } } catch {}
    }
    Log ('new server probed: version=' + $probe.Version + ' servedBefore=' + $servedBefore + ' stableBefore=' + $stableBefore)
    if (-not $serviceMode -and $ProceedMarker) {
        Set-Content -Path $ProceedMarker -Value 'go' -Encoding ASCII
        Log 'proceed marker written'
    }
    if (Test-Cancelled) { exit 8 }
    if ($serviceMode) {
        Set-Phase 'replacing'
        if (-not (Stop-ServerForSwap)) {
            Log 'ERROR: service still not stopped; aborting without touching files'
            Write-Result 'FAILED service did not stop'
            # §REVIEW-1223 R9-L2：停止的要求已經送出去了，它晚一點才停下來時沒有人會再啟動它。等它停、再啟動。
            for ($n = 0; $n -lt 60; $n++) {
                if ((Get-Service -Name $ServiceName).Status -eq 'Stopped') {
                    Start-Service -Name $ServiceName -ErrorAction SilentlyContinue
                    Log 'service stopped late; started again'
                    break
                }
                Start-Sleep -Seconds 1
            }
            exit 5
        }
    }
    elseif ($ParentPid -gt 0) {
        Log "waiting for pid $ParentPid to exit"
        $tries = 0
        while ((Get-Process -Id $ParentPid -ErrorAction SilentlyContinue) -and $tries -lt 60) { Start-Sleep -Seconds 1; $tries++ }
        if (Get-Process -Id $ParentPid -ErrorAction SilentlyContinue) { Log 'parent still alive; killing'; Stop-Process -Id $ParentPid -Force -ErrorAction SilentlyContinue }
    }
    if (-not $serviceMode -and (Test-Cancelled)) { exit 8 }
    Set-Phase 'replacing'
    # 收掉 InstallPath 下其他 server 行程；發起更新的 CLI 行程（CallerPid）除外——它在等我們回報
    Stop-LeftoverServers
    # §REVIEW-1223 R9-L1：上一次換檔被中斷就先還原，之後才可以清 *.old
    if ((Restore-InterruptedSwap) -ne 0) { throw 'a previous update was interrupted and could not be restored' }
    # §4.10：檢查 vr\ 是否被佔用。用 Restart Manager 查佔用者；SteamVR、VR 遊戲／其他行程、
    # 查不到或無法辨識的佔用者一律中止；正面確認只有 Steam 用戶端佔用時改為逐檔就地替換。
    $vrDir = Join-Path $InstallPath 'vr'
    $vrInPlace = $false
    $vrHeldBy = ''
    if (Test-Path -LiteralPath $vrDir -PathType Container) {
        $vrDecision = Get-VrLockDecision $vrDir
        if ($vrDecision.Action -eq 'abort') {
            foreach ($lf in ($vrDecision.LockedFiles + $vrDecision.LockedOldFiles)) {
                Log ("ERROR: VR file locked before update: " + $lf)
            }
            Log ('ERROR: VR update aborted: ' + $vrDecision.Reason)
            throw $vrDecision.Reason
        }
        elseif ($vrDecision.Action -eq 'in_place') {
            Log ($vrDecision.Reason + ' - will replace vr\ in place')
            $vrInPlace = $true
            $vrHeldBy = $vrDecision.HeldBy
        }
    }
    # 頂層殘留（舊版 *.old 與回滾／就地替換留下的 *.old-<時間戳>[-rb...]）下次更新開頭一併清掉
    $topLeftovers = @(Get-ChildItem -LiteralPath $InstallPath -Force -ErrorAction SilentlyContinue | Where-Object {
            $_.Name -like '*.old' -or (Test-IsVrOldBackupName $_.Name)
        })
    foreach ($lf in $topLeftovers) {
        try { Remove-Item -LiteralPath $lf.FullName -Recurse -Force -ErrorAction Stop }
        catch { Log ('WARN: could not remove top-level leftover ' + $lf.FullName + ': ' + $_.Exception.Message) }
    }
    # 服務程式自己執行還原時，換下來的那一份還在執行、刪不掉。
    # 不用 -Filter 'viplestream-svc.exe.*'：Windows 的萬用字元會連 viplestream-svc.exe 本身也對上。
    foreach ($lf in @(Get-ChildItem -LiteralPath (Join-Path $InstallPath 'tools') -File -Force -ErrorAction SilentlyContinue)) {
        if ($lf.Name -match '^viplestream-svc\.exe\.(new|old.*)$') { Remove-Item -LiteralPath $lf.FullName -Force -ErrorAction SilentlyContinue }
    }
    if (Test-Path -LiteralPath $vrDir -PathType Container) {
        $oldRemoved = 0
        $oldKept = 0
        foreach ($of in @(Get-ChildItem -LiteralPath $vrDir -Recurse -File -Force -ErrorAction SilentlyContinue | Where-Object { Test-IsVrOldBackupName $_.Name })) {
            try {
                Remove-Item -LiteralPath $of.FullName -Force -ErrorAction Stop
                $oldRemoved++
            }
            catch {
                $oldKept++
            }
        }
        if ($oldRemoved -gt 0 -or $oldKept -gt 0) {
            Log ("vr cleanup: removed $oldRemoved leftover *.old-* file(s), $oldKept still in use")
        }
        if ($oldKept -gt 0 -and -not $vrInPlace) {
            $vrInPlace = $true
            $vrHeldBy = 'unknown'
        }
    }
    # 頂層項目的型別衝突先驗完再動任何檔案：舊的是目錄、新的是檔案（或反過來）直接中止
    $topEntries = @(Get-ChildItem -Path $root -Force | Where-Object { $_.Name -notin @('config','credentials') })
    foreach ($entry in $topEntries) {
        $dstCheck = Join-Path $InstallPath $entry.Name
        Assert-NoTypeConflict $entry.FullName $dstCheck
    }
    $copied = 0
    if ($serviceMode) {
        # 斷電後服務會用這一份還原（<install>\config\update 只有 Admin/SYSTEM 可寫）
        # 內容要先到磁碟上，才可以開始寫換檔記錄；寫不了就不換檔
        New-Item -ItemType Directory -Force -Path $secureRoot | Out-Null
        Write-DurableFile (Join-Path $secureRoot 'recover.ps1') ([IO.File]::ReadAllBytes($PSCommandPath))
    }
    # §REVIEW-1223 R9-M2：安裝程式裝的那一份，解除安裝只刪清單上的檔案；這一版新增的檔案要補進清單
    if (Test-Path -LiteralPath (Join-Path $InstallPath 'uninstall.exe') -PathType Leaf) {
        try { Update-InstalledFileList $root $InstallPath }
        catch { Log ('WARN: could not update the installed file list: ' + $_.Exception.Message) }
    }
    Start-SwapJournal $ts
    $swapStarted = $true
    foreach ($entry in $topEntries) {
        $dst = Join-Path $InstallPath $entry.Name
        if (Test-Path -LiteralPath $dst -PathType Leaf) { Add-SwapJournal 'F' $dst (Get-FileStamp $dst) }
    }
    foreach ($entry in $topEntries) {
        $dst = Join-Path $InstallPath $entry.Name
        $old = $dst + '.old'
        if ($entry.Name -ieq 'vr' -and (Test-Path -LiteralPath $dst -PathType Container)) {
            if ($vrInPlace) {
                $movedAside = Replace-VrDirInPlace $entry.FullName $dst $ts
                if ($vrHeldBy -eq 'steam') {
                    Log ("vr files held by the Steam client - replaced in place ($movedAside moved aside)")
                }
                else {
                    Log ("vr files held by unknown process (no SteamVR running) - replaced in place ($movedAside moved aside)")
                }
                $copied++
                continue
            }
            try {
                Add-SwapJournal 'R' $dst $old
                # 後面還有逐檔就地替換可以退，不必等太久
                Move-EntryWithRetry $dst $old 5
                $script:renamed += ,@($dst, $old)
                Copy-Item -LiteralPath $entry.FullName -Destination $dst -Recurse -Force
                Log 'vr files not in use - replaced normally'
                $copied++
                continue
            }
            catch {
                if ((Test-Path -LiteralPath $dst -PathType Container) -and -not (Test-Path -LiteralPath $old)) {
                    $retry = Get-VrLockDecision $dst
                    if ($retry.Action -eq 'abort') {
                        Log ('ERROR: VR update aborted: ' + $retry.Reason)
                        throw $retry.Reason
                    }
                    $movedAside = Replace-VrDirInPlace $entry.FullName $dst $ts
                    if ($retry.HeldBy -eq 'steam') {
                        Log ("vr files held by the Steam client - replaced in place ($movedAside moved aside)")
                    }
                    else {
                        Log ("vr files held by unknown process (no SteamVR running) - replaced in place ($movedAside moved aside)")
                    }
                    $copied++
                    continue
                }
                throw
            }
        }
        if (Test-Path -LiteralPath $dst) {
            Add-SwapJournal 'R' $dst $old
            Move-EntryWithRetry $dst $old
            $script:renamed += ,@($dst, $old)
        }
        else {
            # §REVIEW-1215 R021：本次新建的頂層項目也記下來，回滾時才不會留在安裝目錄
            Add-SwapJournal 'C' $dst
            $script:created += $dst
        }
        Copy-Item -LiteralPath $entry.FullName -Destination $dst -Recurse -Force
        $copied++
    }
    Log "copied $copied top-level entries"
    # §SELF-UPDATE：NSIS 實際跑的是 tools\viplestream-svc.exe，zip 只在根目錄放一份。
    # 服務這時已停，檔案沒被鎖。留一份 .old，後面失敗才跟其他項目一起還原。
    # 斷電後負責還原的就是這支服務程式，所以那個路徑上任何時候都要有一份完整的：先把新的寫好、寫進磁碟，再一步換入。
    $svcDst = Join-Path (Join-Path $InstallPath 'tools') 'viplestream-svc.exe'
    $svcSrc = Join-Path $root 'viplestream-svc.exe'
    if (Test-Path -LiteralPath $svcDst -PathType Leaf) {
        if (Test-Path -LiteralPath $svcSrc -PathType Leaf) {
            $svcOld = $svcDst + '.old'
            $svcNew = $svcDst + '.new'
            Add-SwapJournal 'C' $svcNew
            $script:created += $svcNew
            Write-DurableFile $svcNew ([IO.File]::ReadAllBytes($svcSrc))
            # 備份用複製的，而且完整寫好才記 R：有 R 就代表備份可以用
            Write-DurableFile $svcOld ([IO.File]::ReadAllBytes($svcDst))
            Add-SwapJournal 'R' $svcDst $svcOld
            $script:renamed += ,@($svcDst, $svcOld)
            $svcAside = New-OldBackupPath $svcDst $ts
            if (-not (Move-OverFile $svcNew $svcDst $svcAside)) {
                # 退一步（磁碟不支援硬連結）：兩次改名，中間只有幾毫秒
                Move-Item -LiteralPath $svcDst -Destination $svcAside -Force
                Move-Item -LiteralPath $svcNew -Destination $svcDst -Force
            }
            Remove-Item -LiteralPath $svcAside -Force -ErrorAction SilentlyContinue
            Log 'updated tools\viplestream-svc.exe'
        }
        else {
            Log 'tools\viplestream-svc.exe present but package has no viplestream-svc.exe; left unchanged'
        }
    }
    Sync-PlacedFiles $topEntries
    $placedStamp = Get-FileStamp (Join-Path $InstallPath 'viplestream-server.exe')
    # 換檔記錄留到確認新版在服務之後才刪：在那之前斷電，開機就換回舊版（好的新版之後會再裝一次）。
    # 下面啟動服務時，服務看得出更新鎖有人拿著，不會動手。沒拿到鎖（見 Open-UpdateLock）就擋不住它，只好現在標成不必還原。
    if (-not $script:lockStream) { Add-SwapJournal 'S' }
    Write-Result $Version
    Set-Phase 'restarting'
    # Steam Controller 虛擬 HID：檔案蓋完、服務拉起之前（內容見 Update-HidDriver）
    $script:hidTouched = $true
    Update-HidDriver
    $ErrorActionPreference = 'Stop'
    # 從這裡到確認完成之前出的事，都算這一版起不來（下面的 catch、Write-InterruptedVersion）
    Add-SwapJournal 'T' $Version $expectedVersion
    $startingNew = $true
    if ($serviceMode) {
        # §SELF-UPDATE：舊版手動註冊的服務 ImagePath 可能沒加引號；路徑含空白時 Windows 會
        # 依序去試 C:\Program.exe 等路徑。這裡只在 ImagePath 指到我們自己的 svc 時補上引號，
        # 指到別的地方就只記 log、不動它。
        try {
            $svcKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\' + $ServiceName
            $svcExe = Join-Path (Join-Path $InstallPath 'tools') 'viplestream-svc.exe'
            $cur = (Get-ItemProperty -LiteralPath $svcKey -ErrorAction Stop).ImagePath
            if ($cur) {
                $curExe = ''
                $suffix = ''
                if ($cur.StartsWith('"')) {
                    $m = [regex]::Match($cur, '^"([^"]+)"')
                    if ($m.Success) {
                        $curExe = $m.Groups[1].Value
                        $suffix = $cur.Substring($m.Length)
                    }
                }
                elseif ($cur.StartsWith($svcExe, [StringComparison]::OrdinalIgnoreCase)) {
                    $curExe = $svcExe
                    $suffix = $cur.Substring($svcExe.Length)
                }
                if ($curExe -and ($curExe.TrimEnd([char]92) -ieq $svcExe.TrimEnd([char]92))) {
                    $quoted = '"' + $svcExe + '"' + $suffix
                    if ($cur -ne $quoted) {
                        Set-ItemProperty -LiteralPath $svcKey -Name ImagePath -Value $quoted
                        Log ('service ImagePath quoted: ' + $quoted)
                    }
                }
                else {
                    Log ('service ImagePath points elsewhere; left unchanged: ' + $cur)
                }
            }
        }
        catch {
            Log ('WARN: service ImagePath check failed: ' + $_.Exception.Message)
        }
        Log 'starting service'
        Start-Service -Name $ServiceName
        $tries = 0
        while ((Get-Service -Name $ServiceName).Status -ne 'Running' -and $tries -lt 30) { Start-Sleep -Seconds 1; $tries++ }
        if ((Get-Service -Name $ServiceName).Status -ne 'Running') { throw 'service did not reach Running after update' }
    }
    else {
        Log 'relaunching standalone server'
        Start-Process -FilePath (Join-Path $InstallPath 'viplestream-server.exe') -WorkingDirectory $InstallPath
    }
    # §REVIEW-1223 R9-M1：看到新版真的在服務，才寫 DisplayVersion、才刪備份
    Set-Phase 'verifying'
    $health = Wait-ServerServing $expectedVersion $servedBefore
    if ($health.Unknown) {
        # 判斷不了就不退，但備份留到下一次更新
        $verifiedNew = $true
        $keepBackups = $true
        Log ('WARN: cannot verify the new version: ' + $health.Reason + '; keeping the backups')
    }
    elseif (-not $health.Ok) {
        throw ('version ' + $Version + ' did not start serving on this PC: ' + $health.Reason)
    }
    else {
        $verifiedNew = $true
        Log 'new version verified'
        Remove-Item -LiteralPath (Join-Path $InstallPath 'config\self_update.bad'), (Join-Path $InstallPath 'config\self_update.interrupted') -Force -ErrorAction SilentlyContinue
    }
    # §SELF-UPDATE：覆蓋成功而且服務已拉起（或 standalone 已重開）才寫。
    # 登錄不會跟著 zip 走，「新增或移除程式」會停在安裝時的版號。
    # $Version 空不寫，避免把 DisplayVersion 清成空白。寫失敗不回滾：檔案已經是新的。
    if ($Version) {
        $uninst = 'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\VipleStreamServer'
        try {
            if (Test-Path -LiteralPath $uninst) {
                Set-ItemProperty -LiteralPath $uninst -Name 'DisplayVersion' -Value $Version
                Log ("DisplayVersion set to " + $Version)
            }
        }
        catch {
            # 登錄寫失敗不能把已經覆蓋好的檔案回滾掉。
            Log ('WARN: DisplayVersion not updated: ' + $_.Exception.Message)
        }
    }
    Close-SwapJournal $true
    $leftoverBackups = 0
    foreach ($pair in $renamed) {
        if ($keepBackups) { break }
        try { Remove-Item -LiteralPath $pair[1] -Recurse -Force -ErrorAction Stop }
        catch { $leftoverBackups++ }
    }
    if ($leftoverBackups -gt 0) {
        Log ("cleanup: $leftoverBackups leftover backup(s) could not be removed; will retry on next update")
    }
    # 只刪自己下載到工作目錄的套件；使用者以 CLI 指定的路徑（例如 release 下的 zip）不能動
    if ($ZipPath.StartsWith($WorkDir.TrimEnd([char]92) + [string][char]92, [StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $ZipPath -Force -ErrorAction SilentlyContinue
    }
    Set-Phase 'done'
    Log 'self-update done'
    exit 0
}
catch {
    $updateError = $_.Exception.Message
    Set-Phase 'failed'
    Log ('ERROR: ' + $updateError)
    # §REVIEW-1224 M1#2：放好新版之後，server 執行檔又被換過＝確認期間有人重新安裝（舊的安裝程式、手動解壓縮不看更新鎖）。
    # 這時換回去會把剛裝好的蓋掉，所以不動檔案、丟掉記錄；備份由下一次更新清掉。
    # 執行檔不見了（例如被防毒隔離）不算，那要換回舊版。
    if ($placedStamp) {
        $nowStamp = Get-FileStamp (Join-Path $InstallPath 'viplestream-server.exe')
        if ($nowStamp -ne $placedStamp -and $nowStamp -ne 'missing') {
            Log 'the server was reinstalled while the new version was being checked; leaving the installed files as they are'
            Close-SwapJournal $true
            Remove-Item -LiteralPath (Join-Path $InstallPath 'config\self_update.result') -Force -ErrorAction SilentlyContinue
            exit 1
        }
    }
    # §REVIEW-1224 M1#4：服務啟動不了也算起不來。以前只有「啟動了但沒在服務」才記，起不來的服務程式會每天再裝一次、再停一次服務。
    # 照樣換回舊版；只是舊版本來就活不穩時不記成壞的，原因排除之後自動更新還會再裝
    if ($startingNew -and -not $verifiedNew) {
        if ($stableBefore) { Write-BadVersion }
        else { Log 'the previous version was not running steadily before the update either; not marking this version as bad' }
    }
    if ($swapStarted) {
        # 回滾途中斷電，開機也要接著還原。能不能怪新版上面已經判斷過，T 作廢，還原時不再算一次「剛啟動就中斷」
        if ($startingNew) { Add-SwapJournal 'T' }
        Add-SwapJournal 'U'
        Close-SwapJournal $false
    }
    if ($swapStarted -and ($renamed.Count + $created.Count) -gt 0) {
        # §REVIEW-1223 R9-M1：新版已經被拉起來時，要先停掉才換得回去
        Stop-ServerForRollback
    }
    Log ('rolling back ' + $renamed.Count + ' entries')
    $rollbackFailures = Invoke-RollbackWithRetry $renamed $created $ts $false 60
    # 還原不完整時記錄留著，下一次啟動服務或更新時再試
    if ($swapStarted) {
        if ($rollbackFailures -eq $script:rollbackMissing) { Close-SwapJournal $true }
        else { Add-SwapGuard }
    }
    if ($script:hidTouched) { Update-HidDriver }
    if ($rollbackFailures -gt 0) {
        Log ('ERROR: rollback incomplete (' + $rollbackFailures + ' step(s) failed); vr\ may be incomplete')
        Write-Result ('FAILED ' + $updateError + '; rollback incomplete (' + $rollbackFailures + ' step(s) failed); vr\ may be incomplete')
    }
    else {
        Log 'rollback complete'
        Write-Result ('FAILED ' + $updateError)
    }
    try {
        Start-ServerAfterRollback
        if ($swapStarted) {
            $back = Wait-ServerServing '' $servedBefore
            # 還有檔案沒換回去、server 也沒在服務：停下來再試幾次。已經在服務就不打斷，留給下一次啟動。
            for ($round = 0; $round -lt 3 -and -not $back.Ok -and $rollbackFailures -gt $script:rollbackMissing; $round++) {
                Log 'the rollback is incomplete and the server is not serving; restoring again'
                Stop-ServerForRollback
                Add-SwapNote 'U'
                $missing = $script:rollbackMissing
                $rollbackFailures = $missing + (Invoke-RollbackWithRetry $renamed $created $ts $true 30)
                $script:rollbackMissing = $missing
                if ($rollbackFailures -eq $missing) {
                    Close-SwapJournal $true
                    if ($missing -eq 0) {
                        Log 'rollback complete'
                        Write-Result ('FAILED ' + $updateError)
                    }
                }
                else { Add-SwapGuard }
                Start-ServerAfterRollback
                $back = Wait-ServerServing '' $servedBefore
            }
            if ($back.Ok) { Log 'the previous version is serving again' }
            else { Log ('ERROR: the previous version is not serving after the rollback: ' + $back.Reason) }
        }
    } catch {}
    exit 1
}
finally {
    # §REVIEW-1223 R9-L2：上面每一個 exit 都會經過這裡，解開的整包不留在主機上
    Close-SwapJournal $false
    foreach ($tmp in @($stage, $secureStage)) {
        if ($tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue }
    }
    Close-UpdateLock
}
)PS1";

    bool running_under_service() {
      return GetConsoleWindow() == nullptr;
    }

    struct launched_t {
      HANDLE process = nullptr;
      DWORD pid = 0;
    };

    // 腳本自己寫的進度。只有明確的 starting 才可以中止；讀不到或任何其他值都當成
    // 已經動過服務／檔案（或狀態不明），寧可留著讓它完成或回滾。
    void handle_updater_timeout(HANDLE process, const std::filesystem::path &phase_path,
                                const std::filesystem::path &cancel_path, const char *what,
                                std::string *error) {
      std::string phase;
      {
        std::ifstream in(phase_path);
        std::getline(in, phase);
      }
      while (!phase.empty() &&
             (phase.back() == '\r' || phase.back() == '\n' || phase.back() == ' ' || phase.back() == '\t')) {
        phase.pop_back();
      }
      const std::string shown = phase.empty() ? "<none>" : phase;
      const bool left_running = self_update_policy::timeout_left_running(phase);
      {
        std::ofstream record(platf::appdata() / "self_update.timeout", std::ios::trunc);
        record << "phase=" << shown << "\naction=" << (left_running ? "left-running" : "terminated") << "\n";
      }
      if (left_running) {
        BOOST_LOG(warning) << "[VIPLE-UPDATE] updater " << what << " timed out with phase=" << shown
                           << "; it had already started replacing files, so it is left running to finish or roll back";
        if (error) {
          *error = "updater timed out " + std::string(what) + " after it started replacing files (phase=" + shown +
                   "); left running";
        }
        return;
      }
      BOOST_LOG(warning) << "[VIPLE-UPDATE] updater " << what << " timed out with phase=" << shown
                         << "; terminating before it replaces files";
      {
        // 提升後的子行程不一定殺得掉；取消檔讓它在換檔前自己停手。
        std::ofstream out(cancel_path, std::ios::trunc);
        out << "cancel\n";
      }
      TerminateProcess(process, 1);
      WaitForSingleObject(process, 3000);
      if (error) *error = "updater timed out " + std::string(what) + " before replacing files; terminated";
    }

    // §REVIEW-1223 R9-L2：同一個安裝目錄的跨行程互斥在更新腳本裡（config\self_update.lock），第二個以結束碼 9 結束、什麼都不動。
    bool launch_updater(const std::filesystem::path &script, const std::filesystem::path &package,
                        const std::string &package_sha, const std::string &script_sha, const release_info &rel,
                        const std::filesystem::path &work, const std::filesystem::path &marker,
                        const std::filesystem::path &phase, const std::filesystem::path &cancel,
                        DWORD parent_pid, DWORD caller_pid, launched_t &out, std::string *error) {
      wchar_t sysdir[MAX_PATH];
      std::wstring ps = L"powershell.exe";
      if (GetSystemDirectoryW(sysdir, MAX_PATH) > 0) {
        ps = std::wstring(sysdir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
      }
      const auto install = install_dir();
      auto wide = [](const std::string &s) { return std::filesystem::path(s).wstring(); };
      // 空雜湊用 "none"：單獨一個 "-" 會被 PowerShell 當成空名稱的參數（PSArgumentException "name"）
      const std::wstring sha = package_sha.empty() ? L"none" : wide(package_sha);
      const std::wstring script_sha_w = script_sha.empty() ? L"none" : wide(script_sha);
      // 空版號不傳 -Version，避免 PowerShell 把下一個 -Sha256 當成 $Version 的值
      const std::wstring ver_arg = rel.version.empty()
        ? L""
        : L" -Version " + self_update_policy::quote_windows_arg(wide(rel.version));
      // 路徑一律走 quote_windows_arg：Program Files 含空白、結尾反斜線都不會被拆錯。
      std::wstring cmd = self_update_policy::quote_windows_arg(ps) +
                         L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " +
                         self_update_policy::quote_windows_arg(script.wstring()) +
                         L" -ZipPath " + self_update_policy::quote_windows_arg(package.wstring()) +
                         L" -InstallPath " + self_update_policy::quote_windows_arg(install.wstring()) +
                         L" -WorkDir " + self_update_policy::quote_windows_arg(work.wstring()) +
                         L" -ServiceName VipleStreamServer -ParentPid " + std::to_wstring(parent_pid) + ver_arg +
                         L" -Sha256 " + self_update_policy::quote_windows_arg(sha) +
                         L" -ProceedMarker " + self_update_policy::quote_windows_arg(marker.wstring()) +
                         L" -CallerPid " + std::to_wstring(caller_pid) +
                         L" -ScriptSha256 " + self_update_policy::quote_windows_arg(script_sha_w) +
                         L" -PhaseFile " + self_update_policy::quote_windows_arg(phase.wstring()) +
                         L" -CancelFile " + self_update_policy::quote_windows_arg(cancel.wstring());
      STARTUPINFOW si {};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi {};
      DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;
      std::wstring mutable_cmd = cmd;
      BOOL ok = CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, install.c_str(), &si, &pi);
      if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
        flags &= ~CREATE_BREAKAWAY_FROM_JOB;
        mutable_cmd = cmd;
        ok = CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, install.c_str(), &si, &pi);
      }
      if (!ok) {
        if (error) *error = "CreateProcess(powershell) failed: " + std::to_string(GetLastError());
        return false;
      }
      CloseHandle(pi.hThread);
      out.process = pi.hProcess;
      out.pid = pi.dwProcessId;
      return true;
    }

    /// 更新腳本自己結束時的錯誤訊息。看得懂的原因放最前面，log 尾巴照附。
    std::string updater_error(DWORD code, const char *when, const std::filesystem::path &log_file, int lines) {
      std::string text;
      if (const auto why = self_update_policy::windows_updater_exit_text(code); !why.empty()) {
        text = std::string(why) + "\n";
      }
      return text + "updater exited " + when + "with code " + std::to_string(code) + "\n" + log_tail(log_file, lines);
    }

    bool apply_windows(const std::filesystem::path &package, const release_info &rel, bool tray_mode, std::string *error) {
      // §REVIEW-1215 R021：launch_updater() 以安裝目錄當子行程的工作目錄，CLI 給的相對路徑要先轉絕對路徑
      std::error_code abs_ec;
      const auto package_abs = std::filesystem::absolute(package, abs_ec);
      if (abs_ec || package_abs.empty()) {
        if (error) *error = "cannot resolve package path " + package.string();
        return false;
      }
      const auto work = update_dir();
      if (work.empty()) {
        if (error) *error = "no writable update directory";
        return false;
      }
      const auto script = work / "self_update.ps1";
      {
        std::ofstream out(script, std::ios::binary | std::ios::trunc);
        if (!out) {
          if (error) *error = "cannot write " + script.string();
          return false;
        }
        // 必須帶 UTF-8 BOM：Windows PowerShell 5.1 讀沒有 BOM 的 .ps1 會用系統字碼頁（中文 Windows 是 Big5），
        // 腳本裡的中文註解被誤讀時會吃掉換行，把下一行程式碼併進註解，整支腳本語法錯誤、更新器一啟動就以 1 結束
        // （2026-11-25 在中文 Windows 實測：self_update.log 都沒寫出來）。
        out << "\xEF\xBB\xBF";
        out << kWindowsScript;
      }
      const std::string script_sha = sha256_file(script);
      if (script_sha.size() != 64) {
        if (error) *error = "cannot compute sha256 of " + script.string();
        return false;
      }
      // §SELF-UPDATE：提權前後要拿同一個值重驗。CLI 指定本機套件時 asset_sha256 是空的，
      // 這裡算出目前檔案的雜湊傳給腳本；提權後腳本對複本再算一次，換掉就會被擋下。
      std::string package_sha = rel.asset_sha256;
      if (package_sha.empty()) {
        package_sha = sha256_file(package_abs);
        if (package_sha.size() != 64) {
          if (error) *error = "cannot compute sha256 of " + package_abs.string();
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-UPDATE] local package sha256 " << package_sha;
      }
      const auto marker = work / ("proceed-" + std::to_string(GetCurrentProcessId()));
      const auto phase = work / "self_update.phase";
      const auto cancel = work / ("cancel-" + std::to_string(GetCurrentProcessId()));
      std::error_code ec;
      std::filesystem::remove(marker, ec);
      std::filesystem::remove(phase, ec);
      std::filesystem::remove(cancel, ec);
      const bool service = running_under_service();

      // ParentPid 只在「tray 觸發的 standalone server」才給：腳本會等它退出。CLI 行程
      // 本身不是 server，給 0（腳本改用路徑找出正在跑的 server 收掉），否則 CLI 等腳本、
      // 腳本等 CLI 會互等 60 秒。
      const DWORD parent_pid = (tray_mode && !service) ? GetCurrentProcessId() : 0;
      // CLI 行程自己也是 InstallPath 下的 viplestream-server.exe，腳本收行程時要跳過它
      const DWORD caller_pid = tray_mode ? 0 : GetCurrentProcessId();
      launched_t child;
      if (!launch_updater(script, package_abs, package_sha, script_sha, rel, work, marker, phase, cancel,
                          parent_pid, caller_pid, child, error)) {
        return false;
      }
      BOOST_LOG(info) << "[VIPLE-UPDATE] updater launched (pid " << child.pid << ") script=" << script.string()
                      << " package=" << package_abs.string() << " service=" << service << " tray=" << tray_mode;
      const auto log_file = install_dir() / "config" / "self_update.log";

      if (!tray_mode) {
        // CLI：等腳本結束（含 UAC 等待），回報 exit code 與 log 尾
        const DWORD w = WaitForSingleObject(child.process, 15 * 60 * 1000);
        if (w != WAIT_OBJECT_0) {
          handle_updater_timeout(child.process, phase, cancel, "after 15 minutes", error);
          if (error) *error += "; see " + log_file.string();
          CloseHandle(child.process);
          return false;
        }
        DWORD code = 0;
        GetExitCodeProcess(child.process, &code);
        CloseHandle(child.process);
        if (code != 0) {
          if (error) *error = updater_error(code, "", log_file, 6);
          return false;
        }
        return true;
      }

      if (service) {
        // service 模式：腳本自己 Stop-Service（會結束本行程與 tray）。
        // §REVIEW-1111：原本一啟動腳本就回成功。腳本在停服務之前失敗（checksum、解壓、找不到 exe）時服務還活著，
        // 狀態卻停在 installing、自動檢查從此不再跑。「我們還活著而腳本已經結束」就是它沒走到停服務：照失敗處理。
        const auto svc_deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
        while (std::chrono::steady_clock::now() < svc_deadline && !g_cancel.load()) {
          if (WaitForSingleObject(child.process, 250) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(child.process, &code);
            CloseHandle(child.process);
            if (error) *error = updater_error(code, "before restarting the service ", log_file, 4);
            return false;
          }
        }
        if (g_cancel.load()) {
          CloseHandle(child.process);
          return true;  // 服務正在被停下來（腳本做的）
        }
        handle_updater_timeout(child.process, phase, cancel, "after 10 minutes", error);
        if (error) *error += "; see " + log_file.string();
        CloseHandle(child.process);
        return false;
      }

      // standalone：等腳本取得權限並解壓成功（proceed 標記）才退出；腳本失敗就不退出
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(240);
      while (std::chrono::steady_clock::now() < deadline && !g_cancel.load()) {
        if (std::filesystem::exists(marker, ec)) {
          std::filesystem::remove(marker, ec);
          CloseHandle(child.process);
          BOOST_LOG(info) << "[VIPLE-UPDATE] updater ready; exiting so it can replace files";
          lifetime::exit_sunshine(0, true);
          return true;
        }
        if (WaitForSingleObject(child.process, 250) == WAIT_OBJECT_0) {
          DWORD code = 0;
          GetExitCodeProcess(child.process, &code);
          CloseHandle(child.process);
          if (error) *error = updater_error(code, "early ", log_file, 4);
          return false;
        }
      }
      // §REVIEW-1111：放棄時把 updater 結束掉。原本只關 handle：UAC 對話框還開著，使用者過了這 240 秒才按「是」，
      // 提升後的腳本沒有人在等它，卻照樣強制結束 server、覆蓋檔案、重開。
      // 這裡還沒看到 proceed 標記，正常是 phase=starting；真的已經開始換檔就留著讓它完成（見 handle_updater_timeout）。
      handle_updater_timeout(child.process, phase, cancel, "before it became ready (240 s)", error);
      if (error) *error += "; see " + log_file.string();
      CloseHandle(child.process);
      return false;
    }
#else
    // 內嵌的 Linux 更新腳本（以 root 執行，位於使用者 0700 的 update 目錄）。
    //   §SELF-UPDATE (4)（2026-11-20）：.deb 另外把同一支腳本裝在固定路徑（SUNSHINE_UPDATE_HELPER）；
    //   那一支存在時優先用它，這份內嵌的只當備援（還沒裝過帶 helper 的版本、或不是從 .deb 安裝）。
    //   審查 F7：兩者共用同一份來源 src_assets/linux/misc/self-update-helper.sh——建置時由
    //   cmake/compile_definitions/common.cmake 包成 self_update_helper_script.h，這裡不再手寫腳本內容；
    //   腳本行為（參數格式、複製到 root 目錄再驗再裝、拒絕降版）看那支 .sh 的檔頭。
    //   參數：<套件絕對路徑> <64 字元小寫 sha256> <0|1：同版時是否 --reinstall>；結果檔由呼叫端（使用者身分）寫。
    constexpr const char *kLinuxScript = kViplestreamSelfUpdateHelperScript;

    /// §REVIEW-1223 R9-M3：這個行程是不是 systemd 單元的主行程、而且正常結束後會被重啟。
    /// 不看 INVOCATION_ID：桌面環境與終端機本身就是 systemd 使用者服務，從那裡開的程式會繼承它，照著退出就沒人再啟動 server。
    /// 也不能只看 SYSTEMD_EXEC_PID：有的桌面把每個程式放進自己的臨時單元，那種單元不會重啟。直接問 systemd。
    /// 任何一步不確定都回 false，由呼叫端自己重啟自己（原地 exec 新版，PID 不變；在服務裡這樣做也安全）。
    bool systemd_will_restart_us() {
      std::string cgroup;
      {
        std::ifstream in("/proc/self/cgroup");
        std::stringstream ss;
        ss << in.rdbuf();
        cgroup = ss.str();
      }
      const auto unit = self_update_policy::systemd_unit_from_cgroup(cgroup);
      if (unit.name.empty()) return false;
      // 單元名稱只含 systemd 允許的字元（policy 檢查過，沒有引號），所以可以放進單引號
      const std::string cmd = std::string("systemctl ") + (unit.user ? "--user " : "") + "show -p MainPID -p Restart -- '" + unit.name + "' 2>/dev/null";
      // popen 的子行程也會繼承 server 的 socket；這裡等它結束才往下走，不會留到重啟之後
      FILE *pipe = popen(cmd.c_str(), "r");
      if (!pipe) return false;
      std::string out;
      char buf[256];
      while (out.size() < 4096 && fgets(buf, sizeof(buf), pipe)) out += buf;
      pclose(pipe);
      return self_update_policy::systemd_restarts_main_pid(out, static_cast<long>(::getpid()));
    }

    bool executable_in_path(const char *name) {
      for (const char *dir : {"/usr/bin/", "/bin/", "/usr/local/bin/"}) {
        if (::access((std::string(dir) + name).c_str(), X_OK) == 0) return true;
      }
      return false;
    }

    constexpr int kHandedOff = self_update_policy::managed_helper_handed_off;  ///< run_argv：server 要關了，子行程留著自己做完
    std::atomic<bool> g_handed_off {false};  ///< 重啟與結果檔交給單元外的更新腳本

    // fork/execvp（不經 shell、不需引號逃逸），stdout/stderr 導向 log 檔
    // leave_on_cancel：關機時不結束子行程，直接回 kHandedOff
    int run_argv(const std::vector<std::string> &argv, const std::filesystem::path &log, bool leave_on_cancel = false) {
      std::vector<char *> args;
      for (const auto &a : argv) args.push_back(const_cast<char *>(a.c_str()));
      args.push_back(nullptr);
      const pid_t pid = fork();
      if (pid < 0) return -1;
      if (pid == 0) {
        const int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd >= 0) {
          dup2(fd, STDOUT_FILENO);
          dup2(fd, STDERR_FILENO);
          if (fd > STDERR_FILENO) close(fd);
        }
        const int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd >= 0) {
          dup2(nullfd, STDIN_FILENO);
          if (nullfd > STDERR_FILENO) close(nullfd);
        }
        // §REVIEW-1223 R9-L5：監聽中的 socket 沒有 O_CLOEXEC。安裝腳本活得比這個 server 久，拿著它們的話新的 server 綁不到埠
  #ifdef SYS_close_range
        const bool closed = ::syscall(SYS_close_range, 3u, ~0u, 0u) == 0;
  #else
        const bool closed = false;
  #endif
        for (int other = 3; !closed && other < 65536; ++other) ::close(other);
        execvp(args[0], args.data());
        _exit(127);
      }
      int status = 0;
      // §REVIEW-1215 R021：原本 waitpid(..., 0) 會無限期等 pkexec／sudo（甚至等密碼框），關機時 shutdown() join worker 就卡死。
      // 改成非阻塞輪詢；取消時送 SIGTERM，2 秒內沒收就 SIGKILL，讓 worker 能回應關機。
      for (;;) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
          if (WIFEXITED(status)) return WEXITSTATUS(status);
          return -1;
        }
        if (r < 0) {
          if (errno == EINTR) continue;
          return -1;
        }
        if (g_cancel.load()) {
          if (leave_on_cancel) return kHandedOff;
          BOOST_LOG(info) << "[VIPLE-UPDATE] cancelling child process during shutdown";
          kill(pid, SIGTERM);
          bool reaped = false;
          for (int i = 0; i < 40; ++i) {
            const pid_t rr = waitpid(pid, &status, WNOHANG);
            if (rr == pid) {
              reaped = true;
              break;
            }
            if (rr < 0 && errno != EINTR) {
              reaped = true;
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
          if (!reaped) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
          }
          return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }

    // §SELF-UPDATE：背景路徑用這個判斷要不要跳過 pkexec。-n 失敗就代表一定會互動或直接失敗。
    bool passwordless_sudo() {
      // 探測失敗時 sudo 會把 "a password is required" 寫進 stderr。導到 /dev/null，
      // 避免 self_update.log 看起來像安裝已經失敗。真正的安裝輸出仍走原本的 log。
      return run_argv({"sudo", "-n", "true"}, "/dev/null") == 0;
    }

    /// §SELF-UPDATE (4)：.deb 裝在固定路徑的 helper 可不可以用。要是 root 擁有、其他人不可寫的一般檔案才算——
    /// polkit 的政策檔（app.viplestream.server.self-update）靠這個路徑對上 action，授權對話框才會顯示看得懂的說明；
    /// 也不必再讓 root 執行放在使用者目錄裡的腳本。
    std::string installed_helper() {
#ifdef SUNSHINE_UPDATE_HELPER
      struct stat st {};
      if (lstat(SUNSHINE_UPDATE_HELPER, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 &&
          (st.st_mode & 022) == 0 && (st.st_mode & 0100) != 0) {
        return SUNSHINE_UPDATE_HELPER;
      }
#endif
      return {};
    }

    bool apply_linux_impl(const std::filesystem::path &package, const release_info &rel, bool tray_mode, bool &installer_failed, std::string *error) {
      const auto dir = update_dir();
      if (dir.empty()) {
        if (error) *error = "update directory is not private (refusing to run installer)";
        return false;
      }
      std::error_code ec;
      const std::string helper = installed_helper();
      const auto script = dir / "self_update.sh";
      // §REVIEW-1215 R021：已知沒有 root 端 helper 時，備援腳本放在目前使用者 0700 目錄並由 root 執行，
      // 同 uid 的其他行程可在授權前替換；這是既有決策（§SELF-UPDATE (4)），可攜版尚無可搬移的 root helper，
      // 保留備援以免舊版或可攜版無法更新。
      const auto runtime = linux_runtime_layout();
      const bool user_portable = runtime.kind == linux_install_kind::portable &&
                                 runtime.root.find("/.local/opt/viplestream-server") != std::string::npos && ::geteuid() != 0;
      // 使用者模式的可攜版不需要 root 端的 helper，一律用跟這支程式同一版的內嵌腳本
      if (helper.empty() || user_portable) {
        std::ofstream out(script, std::ios::binary | std::ios::trunc);
        if (!out) {
          if (error) *error = "cannot write " + script.string();
          return false;
        }
        out << kLinuxScript;
        out.close();
        std::filesystem::permissions(script, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
      }
      BOOST_LOG(info) << "[VIPLE-UPDATE] installer: " << (helper.empty() ? "embedded script " + script.string() : "helper " + helper);
      const auto log = platf::appdata() / "self_update.log";
      // 審查 F5：helper 不再接受 "-"（略過驗證）。下載路徑（常駐圖示與 CLI 不帶路徑）拿不到 digest 時
      // 在下載前就拒裝了，走到這裡一定有 digest；只有 CLI `--self-update <本機檔案>` 會清空 digest
      // （來源由下指令的人負責）。那種情況就在這裡算出檔案目前的 sha256 傳下去：helper 複製到 root 目錄後
      // 比對的是「server 看到的那份內容」，驗證之後才被換掉的檔案不會被裝上去。
      std::string sha = rel.asset_sha256;
      if (sha.empty()) {
        sha = sha256_file(package);
        if (sha.size() != 64) {
          if (error) *error = "cannot compute sha256 of " + package.string();
          return false;
        }
        BOOST_LOG(info) << "[VIPLE-UPDATE] local package sha256 " << sha;
      }
      const auto cmp = compare_versions(current_version(), rel.version);
      // 審查 F6：helper 一律拒絕降版（比對 dpkg 已安裝版本，或可攜版的 current 版號），這個旗標只決定「同版時要不要重裝」。
      // 同版重裝的情況：`--self-update --force` 在已是最新版時重裝最新版，或 `--self-update <本機檔案>` 從檔名解析到的版號
      // 與目前版本相同時才會重裝（檔名解析不到時 rel.version 為空字串，compare_versions 回傳 nullopt，不重裝同版）。
      // 可攜版的版號目錄以壓縮檔裡的 VERSION 為準，不信這個行程的版號。
      const std::string reinstall = (cmp && *cmp == 0) ? "1" : "0";

      // helper 要求絕對路徑（審查 F5）；CLI 的本機檔案可能是相對路徑，這裡先轉成絕對路徑
      const auto package_abs = std::filesystem::absolute(package, ec);
      if (ec || package_abs.empty()) {
        if (error) *error = "cannot resolve package path " + package.string();
        return false;
      }

      const auto layout = linux_runtime_layout();
      const bool portable = layout.kind == linux_install_kind::portable;
      if (portable && layout.root.empty()) {
        if (error) *error = "portable install root is empty";
        return false;
      }
      if (portable && !looks_like_package(package_abs)) {
        if (error) *error = "portable install requires a .tar.zst package; refusing to use another format";
        return false;
      }
      if (!portable) {
        std::ifstream magic_in(package_abs, std::ios::binary);
        unsigned char magic[4] = {};
        magic_in.read(reinterpret_cast<char *>(magic), sizeof(magic));
        const bool zst = magic[0] == 0x28 && magic[1] == 0xb5 && magic[2] == 0x2f && magic[3] == 0xfd;
        if (zst) {
          if (error) *error = "this install uses dpkg; refusing to apply a portable tar.zst";
          return false;
        }
      }

      // helper 直接當成被執行的程式（pkexec 用它的路徑找 polkit action）；備援才是 /bin/sh＋使用者目錄的腳本。
      // 可攜版多 --portable 與安裝根。不執行套件裡的腳本。
      std::vector<std::string> base;
      if (helper.empty()) base.push_back("/bin/sh");
      else base.push_back(helper);
      if (helper.empty()) base.push_back(script.string());
      if (portable) {
        base.push_back("--portable");
        base.push_back(package_abs.string());
        base.push_back(sha);
        base.push_back(layout.root);
        base.push_back(reinstall);
      }
      else {
        base.push_back(package_abs.string());
        base.push_back(sha);
        base.push_back(reinstall);
      }
      const bool user_mode = portable && layout.root.find("/.local/opt/viplestream-server") != std::string::npos;
      int rc = -1;
      auto run_privileged = [&](const std::vector<std::string> &cmd) -> int {
        // 已經是 root（容器裡常沒有 sudo）就直接跑，不經過 sudo／pkexec。
        if (::geteuid() == 0) {
          const int direct = run_argv(cmd, log);
          BOOST_LOG(info) << "[VIPLE-UPDATE] direct root path rc=" << direct;
          return direct;
        }
        if (passwordless_sudo()) {
          std::vector<std::string> argv = {"sudo", "-n"};
          argv.insert(argv.end(), cmd.begin(), cmd.end());
          const int sudo_rc = run_argv(argv, log);
          BOOST_LOG(info) << "[VIPLE-UPDATE] sudo path rc=" << sudo_rc;
          return sudo_rc;
        }
        std::vector<std::string> argv = {"pkexec"};
        argv.insert(argv.end(), cmd.begin(), cmd.end());
        const int pk_rc = run_argv(argv, log);
        BOOST_LOG(info) << "[VIPLE-UPDATE] pkexec path rc=" << pk_rc;
        return pk_rc;
      };
      if (portable && user_mode && ::geteuid() != 0) {
        // §REVIEW-1223 R9-L5／M1：server 是自己的 systemd 單元時，更新腳本要跑在單元外面，否則它重啟單元的那一刻自己也被
        // 結束，「新版沒在服務就換回舊版」永遠做不到。systemd-run --scope 在新的 cgroup 裡直接變成那支腳本（同一個 PID）。
        // 重啟之後這個行程就不在了：結果檔與刪套件都由腳本做。沒有 systemd-run 或開不了 scope 時走下面原本的路，
        // 腳本看得出自己在單元裡，不重啟，由 server 自己來。
        if (tray_mode && systemd_will_restart_us() && executable_in_path("systemd-run")) {
          const std::vector<std::string> scope {"systemd-run", "--user", "--scope", "--collect", "--quiet", "--"};
          auto probe = scope;
          probe.push_back("true");
          if (run_argv(probe, log) == 0) {
            auto managed = scope;
            managed.insert(managed.end(), {"/bin/sh", script.string(), "--portable-managed", package_abs.string(), sha,
                                           layout.root, reinstall, platf::appdata().string()});
            rc = run_argv(managed, log, true);
            if (rc == kHandedOff) {
              g_handed_off.store(true);
              return true;
            }
            BOOST_LOG(info) << "[VIPLE-UPDATE] supervised portable update rc=" << rc;
            if (rc == 2) write_bad_version(rel.version);
            if (rc != 0) {
              // helper 在重啟前失敗（驗證、解壓、試跑、切換等）不會自己寫 self_update.result，由還活著的 server 補寫；
              // 重啟失敗且舊版本來不穩的 6 已由 helper 寫過 FAILED，不再重複。
              if (self_update_policy::managed_helper_failure_needs_result(rc)) {
                installer_failed = true;
              }
              if (error) *error = "package install failed (rc " + std::to_string(rc) + ")\n" + log_tail(log, 4);
              return false;
            }
            return true;
          }
          BOOST_LOG(info) << "[VIPLE-UPDATE] cannot start a systemd scope; updating without it";
        }
        // 使用者模式搬檔不需要 root。setcap 才另外要一次授權，失敗只警告，不把更新判失敗。
        rc = run_argv(base, log);
        BOOST_LOG(info) << "[VIPLE-UPDATE] user portable path rc=" << rc;
        if (rc == 0) {
          std::vector<std::string> cap_cmd;
          if (helper.empty()) {
            // §REVIEW-1215 R021：已知可攜版沒有 root 端 helper，--portable-setcap 同樣經使用者目錄腳本提權（既有決策，見上）
            cap_cmd = {"/bin/sh", script.string(), "--portable-setcap", layout.root};
          }
          else {
            cap_cmd = {helper, "--portable-setcap", layout.root};
          }
          const int cap_rc = run_privileged(cap_cmd);
          if (cap_rc != 0) {
            BOOST_LOG(warning) << "[VIPLE-UPDATE] setcap was not applied (rc " << cap_rc
                               << "). KMS capture will be unavailable; other capture methods still work.";
          }
        }
      }
      else {
        rc = run_privileged(base);
        if (rc == 126 || rc == 127) {
          if (error) *error = "no permission to install (polkit rc " + std::to_string(rc) + "). Package saved at " + package.string() +
                              " — run: sudo viplestream-server --self-update " + package.string();
          return false;
        }
      }
      const auto outcome = self_update_policy::linux_helper_exit(rc);
      installer_failed = outcome == self_update_policy::linux_helper_exit_e::failed ||
                         outcome == self_update_policy::linux_helper_exit_e::installed_not_starting ||
                         outcome == self_update_policy::linux_helper_exit_e::cannot_install;
      if (outcome == self_update_policy::linux_helper_exit_e::installed_not_starting && !portable) {
        // §REVIEW-1223 R9-M1：套件裝上去了，但新程式試跑失敗。這個行程還是舊版、還在服務，所以不重啟；也不再自動裝這一版。
        write_bad_version(rel.version, self_update_policy::bad_reason_e::start);
        if (error) *error = "version " + rel.version + " was installed but does not start on this PC. The server keeps running the previous version until it is restarted.";
        return false;
      }
      if (outcome == self_update_policy::linux_helper_exit_e::cannot_install && !portable) {
        // helper 在安裝前確認這台裝不了（相依不滿足等），舊檔完整保留。記成安裝失敗的壞版，
        // 自動更新不再每天重下載／重試，手動仍可重試，下一版照常。
        write_bad_version(rel.version, self_update_policy::bad_reason_e::install);
        std::string msg = self_update_policy::last_nonempty_line(log_tail(log, 8));
        if (msg.empty()) {
          msg = "version " + rel.version + " cannot be installed on this PC; the previous version was left untouched";
        }
        if (error) *error = msg + " (installer exit 7)";
        return false;
      }
      // 可攜版的 2 只有「試跑失敗」與「重啟失敗」兩種，都已經換回舊版。6＝也換回去了，但舊版本來就活不穩，不記成壞的
      if (outcome == self_update_policy::linux_helper_exit_e::failed && portable) write_bad_version(rel.version, self_update_policy::bad_reason_e::start);
      if (outcome != self_update_policy::linux_helper_exit_e::ok) {
        const std::string detail = self_update_policy::last_nonempty_line(log_tail(log, 8));
        if (error) {
          *error = detail.empty() ? ("package install failed (rc " + std::to_string(rc) + ")")
                                  : (detail + " (installer exit " + std::to_string(rc) + ")");
        }
        return false;
      }
      // 只刪自己下載到 update 目錄的套件；使用者指定的路徑不能動
      if (package.parent_path() == dir) {
        std::filesystem::remove(package, ec);
      }
      return true;
    }

    // 安裝程式真的跑了而且失敗，才寫 FAILED 狀態檔（下次啟動還會提醒一次）。按了取消授權、沒有權限這些
    // 沒動到系統，當下已經通知過，不留到下次。error 由呼叫端寫進主機 log 並通知。
    bool apply_linux(const std::filesystem::path &package, const release_info &rel, bool tray_mode, std::string *error) {
      std::string local_err;
      bool installer_failed = false;
      const bool ok = apply_linux_impl(package, rel, tray_mode, installer_failed, &local_err);
      if (error) *error = local_err;
      if (!ok && installer_failed && !local_err.empty()) {
        write_failed_result(local_err);
      }
      return ok;
    }
#endif

    struct worker_guard_t {
      state_fn st;
      ~worker_guard_t() {
        if (st) st(false, label_for(g_state.load(), pending()));
        g_busy.store(false);
      }
    };

    // 啟動背景執行緒（可 join；前一輪結束後才會開新一輪）
    bool start_worker(std::function<void()> body) {
      bool expected = false;
      if (!g_busy.compare_exchange_strong(expected, true)) return false;
      std::lock_guard<std::mutex> lg(g_worker_mtx);
      if (g_cancel.load()) {  // §STARTUP-STOP：shutdown() 之後不再開新的一輪（同 start_auto）
        g_busy.store(false);
        return false;
      }
      if (g_worker.joinable()) g_worker.join();
      try {
        g_worker = std::thread([body = std::move(body)]() {
          try {
            body();
          }
          catch (const std::exception &e) {
            BOOST_LOG(warning) << "[VIPLE-UPDATE] worker exception: " << utf_utils::acp_to_utf8(e.what());
          }
          catch (...) {
            BOOST_LOG(warning) << "[VIPLE-UPDATE] worker unknown exception";
          }
        });
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-UPDATE] cannot start worker: " << utf_utils::acp_to_utf8(e.what());
        g_busy.store(false);
        return false;
      }
      return true;
    }
  }  // namespace

  std::optional<int> compare_versions(const std::string &a, const std::string &b) {
    std::vector<int> va, vb;
    if (!parse_version_parts(a, va) || !parse_version_parts(b, vb)) return std::nullopt;
    const size_t n = std::max(va.size(), vb.size());
    for (size_t i = 0; i < n; i++) {
      const int x = i < va.size() ? va[i] : 0;
      const int y = i < vb.size() ? vb[i] : 0;
      if (x != y) return x < y ? -1 : 1;
    }
    return 0;
  }

  std::optional<release_info> query_latest(std::string *error) {
    std::string head_err;
    if (auto rel = query_via_head(&head_err)) {
      BOOST_LOG(info) << "[VIPLE-UPDATE] latest via HEAD: " << rel->version;
      return rel;
    }
    BOOST_LOG(warning) << "[VIPLE-UPDATE] HEAD probe failed (" << head_err << "), falling back to API";
    std::string api_err;
    if (auto rel = query_via_api(&api_err)) {
      BOOST_LOG(info) << "[VIPLE-UPDATE] latest via API: " << rel->version;
      return rel;
    }
    if (error) *error = head_err + "; " + api_err;
    return std::nullopt;
  }

  namespace {
    // §UPDATE-SUMS：抓 release 附的 SHA256SUMS（github.com 下載網址會轉到 GitHub 的檔案主機，只許 https）
    std::optional<std::string> fetch_sha256_sums(const std::string &version, std::string *error) {
      const std::string url = server_asset_download_url(version, sha256_sums_name(version));
      CURL *curl = curl_easy_init();  // NOSONAR
      if (!curl) {
        if (error) *error = "curl init failed";
        return std::nullopt;
      }
      std::string body;
      curl_common(curl);
      curl_apply_protocols(curl, url);
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
      curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
      curl_easy_setopt(curl, CURLOPT_MAXFILESIZE, 64L * 1024L);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_string);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
      const CURLcode rc = curl_easy_perform(curl);
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      const std::string err = curl_error_text(rc, code);
      curl_easy_cleanup(curl);
      if (rc != CURLE_OK || code != 200 || body.size() > 64 * 1024) {
        if (error) *error = sha256_sums_name(version) + ": " + err;
        return std::nullopt;
      }
      return body;
    }
  }  // namespace

  bool fetch_asset_details(release_info &rel, std::string *error) {
    long code = 0;
    std::string api_err;
    if (auto j = api_get_json(std::string(kApiBase) + "/tags/v" + rel.version, &api_err, &code)) {
      remember_notes(rel.version, *j);  // §UPDATE-NOTES-TRAY：同一份 JSON 帶著內文
      return apply_asset_fields(rel, *j, error);
    }
    // §UPDATE-SUMS：API 不能用（多半是 403／429 配額用光）時改用 release 附的校驗檔。下載網址仍由檔名組成、
    // 一樣要求 sha256；校驗檔裡沒有的檔不會被選到
    BOOST_LOG(warning) << "[VIPLE-UPDATE] " << api_err << " - trying " << sha256_sums_name(rel.version);
    std::string sums_err;
    const auto text = fetch_sha256_sums(rel.version, &sums_err);
    const auto entries = text ? parse_sha256_sums(*text) : std::vector<sum_entry_t> {};
    if (entries.empty()) {
      if (sums_err.empty()) sums_err = sha256_sums_name(rel.version) + ": no usable lines";
      BOOST_LOG(warning) << "[VIPLE-UPDATE] " << sums_err;
      if (error) *error = api_err + "; " + sums_err;
      return false;
    }
    nlohmann::json release = {{"tag_name", "v" + rel.version}, {"assets", nlohmann::json::array()}};
    for (const auto &e : entries) {
      release["assets"].push_back({{"name", e.name},
                                   {"browser_download_url", server_asset_download_url(rel.version, e.name)},
                                   {"digest", "sha256:" + e.sha256}});
    }
    BOOST_LOG(info) << "[VIPLE-UPDATE] using " << sha256_sums_name(rel.version) << " instead of the release API";
    return apply_asset_fields(rel, release, error);
  }

  std::string sha256_file(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return {};
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    std::vector<char> buf(1 << 16);
    while (in) {
      in.read(buf.data(), (std::streamsize) buf.size());
      const auto n = in.gcount();
      if (n > 0) EVP_DigestUpdate(ctx, buf.data(), (size_t) n);
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx, md, &len);
    EVP_MD_CTX_free(ctx);
    static const char *hex = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < len; i++) {
      out.push_back(hex[md[i] >> 4]);
      out.push_back(hex[md[i] & 0xF]);
    }
    return out;
  }

  bool download_file(const std::string &url, const std::filesystem::path &dest, std::string *error) {
    if (!download_url_acceptable(url)) {
      const std::string msg = "refusing download URL (only https, or http on 127.0.0.1/localhost): " + url;
      BOOST_LOG(warning) << "[VIPLE-UPDATE] " << msg;
      if (error) *error = msg;
      return false;
    }
    CURL *curl = curl_easy_init();  // NOSONAR
    if (!curl) {
      if (error) *error = "curl init failed";
      return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dest.parent_path(), ec);
#ifdef _WIN32
    FILE *fp = _wfopen(dest.c_str(), L"wb");
#else
    FILE *fp = fopen(dest.c_str(), "wb");
#endif
    if (!fp) {
      curl_easy_cleanup(curl);
      if (error) *error = "cannot open " + dest.string();
      return false;
    }
    curl_common(curl);
    curl_apply_protocols(curl, url);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fwrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    const CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    const std::string err = curl_error_text(rc, code);
    curl_easy_cleanup(curl);
    fclose(fp);
    if (rc != CURLE_OK) {
      std::filesystem::remove(dest, ec);
      if (error) *error = "download " + url + ": " + err;
      return false;
    }
    if (!looks_like_package(dest)) {
      std::filesystem::remove(dest, ec);
      if (error) *error = "downloaded file is not a valid package: " + dest.string();
      return false;
    }
    BOOST_LOG(info) << "[VIPLE-UPDATE] downloaded " << url << " → " << dest.string()
                    << " (" << std::filesystem::file_size(dest, ec) << " bytes)";
    return true;
  }

  bool apply_package(const std::filesystem::path &package, const release_info &rel, bool tray_mode, std::string *error) {
#ifdef _WIN32
    if (!looks_like_package(package)) {
      if (error) *error = "not a valid package: " + package.string();
      return false;
    }
    return apply_windows(package, rel, tray_mode, error);
#else
    // 可攜版遇到非 tar.zst、dpkg 安裝遇到 tar.zst，都要在 apply_linux 裡講明原因再拒絕。
    // 這裡若先用 looks_like_package 擋下，那兩句不會被執行到。
    return apply_linux(package, rel, tray_mode, error);
#endif
  }

  state_e state() {
    return g_state.load();
  }

  std::optional<release_info> pending() {
    std::lock_guard<std::mutex> lg(g_pending_mtx);
    return g_pending;
  }

  std::optional<std::string> take_last_result() {
    const auto path = result_path();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return std::nullopt;
    std::string text;
    {
      std::ifstream in(path);
      std::getline(in, text);
    }
    if (!std::filesystem::remove(path, ec)) {
      // 刪不掉（權限）就清空，避免每次啟動都重複通知
      std::ofstream(path, std::ios::trunc);
    }
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) text.pop_back();
    if (text.empty()) return std::nullopt;
    return text;
  }

  bool check_async(notify_fn notify, state_fn on_state) {
    return start_worker([notify, on_state]() {
      worker_guard_t guard {on_state};
      set_state(state_e::checking, on_state);
      const auto cur = current_version();
      std::string err;
      auto latest = query_latest(&err);
      if (!latest) {
        set_state(state_e::idle, on_state);
        if (notify) notify("Update check failed", "Could not reach GitHub: " + err);
        return;
      }
      const auto cmp = compare_versions(cur, latest->version);
      if (!cmp || *cmp >= 0) {
        BOOST_LOG(info) << "[VIPLE-UPDATE] up to date: current " << cur << ", latest " << latest->version;
        {
          std::lock_guard<std::mutex> lg(g_pending_mtx);
          g_pending.reset();
        }
        set_state(state_e::idle, on_state);
        if (notify) notify("VipleStream is up to date", "Version " + cur + " is the latest release.");
        return;
      }
      BOOST_LOG(info) << "[VIPLE-UPDATE] update available: " << cur << " → " << latest->version;
      // §UPDATE-NOTES-TRAY：先拿更新摘要（一版只查一次；拿不到就照舊只報版號），再把選單換成「Install update」。
      // 2026-11-20 第三輪審查：原本先改選單再查（最多 10 秒），這段期間 worker 還佔著，按「Install update」會被擋下來
      // 顯示「already in progress」。現在查摘要時狀態還是 checking（選單停用），選單變成可按時 worker 只剩發通知
      latest->summary = notes_summary_for(latest->version);
      {
        std::lock_guard<std::mutex> lg(g_pending_mtx);
        g_pending = latest;
      }
      set_state(state_e::update_available, on_state);
      if (notify) notify("VipleStream update available", with_summary("Version " + latest->version + " is available. Click \"Install update v" + latest->version + "\" in the tray menu to install (streaming will be interrupted).", latest->summary));
    });
  }

  bool install_pending_async(notify_fn notify, state_fn on_state, std::string *why_not, bool from_auto) {
    std::optional<release_info> rel;
    {
      std::lock_guard<std::mutex> lg(g_pending_mtx);
      rel = g_pending;
    }
    if (!rel) {
      if (why_not) *why_not = "No update is pending. Check for updates first.";
      return false;
    }
    if (rtsp_stream::session_count() > 0) {
      if (why_not) *why_not = "A stream is active. Stop streaming before installing the update.";
      return false;
    }
    auto target = *rel;  // 非 const：by-value 捕捉會保留 const，mutable lambda 內也改不了
    const bool started = start_worker([notify, on_state, target, from_auto]() mutable {
      worker_guard_t guard {on_state};
      std::string err;
      set_state(state_e::downloading, on_state);
      // 安裝前一定要拿到 digest（fail closed）
      if (!fetch_asset_details(target, &err)) {
        set_state(state_e::update_available, on_state);
        if (notify) notify("Update failed", "Cannot verify package integrity: " + err);
        return;
      }
      if (!target.asset_listed) {
        set_state(state_e::idle, on_state);
        {
          std::lock_guard<std::mutex> lg(g_pending_mtx);
          g_pending.reset();
        }
        if (notify) notify("No package for this platform", "Release v" + target.version + " has no " + target.asset_name + ". Nothing to install.");
        return;
      }
      if (target.asset_sha256.empty()) {
        set_state(state_e::update_available, on_state);
        if (notify) notify("Update failed", "Release asset has no sha256 digest; refusing to install unverified package.");
        return;
      }
      const auto dir = update_dir();
      if (dir.empty()) {
        set_state(state_e::update_available, on_state);
        if (notify) notify("Update failed", "No safe update directory available.");
        return;
      }
      const auto dest = dir / target.asset_name;
      remove_other_packages(dir, target.asset_name);
      // §SELF-UPDATE：pkexec 取消、或背景已經下載待安裝時，檔案還在。雜湊相符就不要再抓一次。
      std::error_code reuse_ec;
      const auto reuse_st = std::filesystem::symlink_status(dest, reuse_ec);
      const bool reuse = !reuse_ec && std::filesystem::is_regular_file(reuse_st) && looks_like_package(dest) &&
                         self_update_policy::sha256_hex_matches(target.asset_sha256, sha256_file(dest));
      if (reuse) {
        BOOST_LOG(info) << "[VIPLE-UPDATE] reusing verified package " << dest.string();
      }
      else {
        if (notify) notify("Downloading update", "Version " + target.version + " (" + target.asset_name + ")...");
        if (!download_file(target.asset_url, dest, &err)) {
          set_state(state_e::update_available, on_state);
          if (notify) notify("Update download failed", err);
          return;
        }
        const auto sum = sha256_file(dest);
        if (!self_update_policy::sha256_hex_matches(target.asset_sha256, sum)) {
          std::error_code ec;
          std::filesystem::remove(dest, ec);
          set_state(state_e::update_available, on_state);
          BOOST_LOG(warning) << "[VIPLE-UPDATE] sha256 mismatch: got " << sum << " expected " << target.asset_sha256;
          if (notify) notify("Update failed", "Package checksum mismatch; download discarded.");
          return;
        }
        BOOST_LOG(info) << "[VIPLE-UPDATE] sha256 verified " << sum;
      }
      // §REVIEW-1111：「串流中不安裝」原本只在開始下載前看一次；下載與驗證期間開始的串流會被停服務打斷。
      // §SELF-UPDATE：套件已核對過就留下。刪掉的話，串流結束後的下一輪會把同一份再抓一次。
      // 使用者自己按安裝時只看串流：操作選單後 5 分鐘內都算「使用中」，不可以讓他按不動。
      if (from_auto ? host_in_use() : rtsp_stream::session_count() > 0) {
        g_deferred_by_stream.store(true);
        set_state(state_e::update_available, on_state);
        BOOST_LOG(info) << "[VIPLE-UPDATE] the host came into use during the download; install postponed";
        if (notify) notify("Update postponed", "Someone started using this PC while downloading. The update will be installed later.");
        return;
      }
#ifndef _WIN32
      // §SELF-UPDATE：背景自動安裝沒有免密碼 sudo 時不跑 pkexec。
      // 每輪重試不是突然彈密碼框，就是沒有 polkit agent 時直接失敗，而且這一版會被標成試過。
      // 套件留下，選單維持 Install update，等使用者點了才授權。
      if (from_auto && !passwordless_sudo()) {
        set_state(state_e::update_available, on_state);
        BOOST_LOG(info) << "[VIPLE-UPDATE] no passwordless sudo; package kept at " << dest.string()
                        << "; waiting for tray Install update (pkexec). Headless: sudo viplestream-server --self-update "
                        << dest.string();
        if (notify) {
          notify("Update ready to install",
                 with_summary("Version " + target.version + " is downloaded and waiting. Click \"Install update v" + target.version +
                              "\" in the tray menu to install. An administrator password will be requested.",
                              target.summary));
        }
        return;
      }
#else
      // §REVIEW-1223 R9-L4：跟 Linux 一樣，背景自動安裝不可以突然跳授權對話框（使用者什麼都沒按）。
      // 套件留下，選單維持 Install update，等使用者點了才提權。
      if (from_auto && update_needs_elevation()) {
        set_state(state_e::update_available, on_state);
        BOOST_LOG(info) << "[VIPLE-UPDATE] installing needs administrator rights; package kept, waiting for tray Install update";
        if (notify) {
          notify("Update ready to install",
                 with_summary("Version " + target.version + " is downloaded and waiting. Click \"Install update v" + target.version +
                              "\" in the tray menu to install. Windows will ask for administrator permission.",
                              target.summary));
        }
        return;
      }
#endif
      if (from_auto) write_tried(target.version);  // 從這裡開始會停服務；失敗後起來的是新行程，要靠檔案才記得
      set_state(state_e::installing, on_state);
      if (notify) notify("Installing update", "Version " + target.version + ". The server will restart shortly.");
      if (!apply_package(dest, target, true, &err)) {
        set_state(state_e::update_available, on_state);
        BOOST_LOG(warning) << "[VIPLE-UPDATE] " << err;
        if (notify) notify("Update failed", err);
        return;
      }
#ifndef _WIN32
      // Linux：套件已裝好。systemd 會重啟我們時直接退出交給它；
      // 否則自己重啟自己。這個行程的執行檔路徑帶舊版號（.deb 升級後已經刪掉、可攜版還留著舊版），所以要指定新版的入口。
      if (g_handed_off.load()) {
        BOOST_LOG(info) << "[VIPLE-UPDATE] the update script restarts the server and checks the new version";
        return;
      }
      write_result(target.version);
      {
        std::error_code bad_ec;
        std::filesystem::remove(platf::appdata() / "self_update.bad", bad_ec);
      }
      {
        std::lock_guard<std::mutex> lg(g_pending_mtx);
        g_pending.reset();
      }
      set_state(state_e::idle, on_state);
      BOOST_LOG(info) << "[VIPLE-UPDATE] package installed, restarting";
      if (systemd_will_restart_us()) {
        lifetime::exit_sunshine(0, true);
      }
      else {
  #if defined(__linux__) || defined(__FreeBSD__)
        const auto layout = linux_runtime_layout();
        platf::set_restart_executable(linux_restart_executable(layout.kind, layout.root));
  #endif
        platf::restart();
      }
#endif
    });
    if (!started && why_not) {
      // 還有一個 worker 在跑。查版剛做完、只剩發通知時（state 已是 update_available）提示稍後再按；下載／安裝中維持原本的說法
      *why_not = g_state.load() == state_e::update_available ? "Still finishing the update check. Try again in a moment." :
                                                               "An update is already in progress.";
    }
    return started;
  }

  // ── §AUTO-UPDATE ──
  namespace {
    std::mutex g_auto_mtx;
    std::condition_variable g_auto_cv;
    std::thread g_auto;
    bool g_auto_stop = false;
    bool g_auto_closed = false;  ///< §STARTUP-STOP：shutdown() 跑過了。停止剛好落在啟動尾聲時，main 之後才呼叫 start_auto()
    std::string g_auto_mode;
    std::string g_auto_announced;  ///< 已經跳過「有新版」通知的版號（每版只跳一次）
    std::string g_auto_tried;  ///< 已經自動安裝過的版號（失敗不重試）
#ifdef _WIN32
    std::thread g_swap_watch;  ///< §REVIEW-1224 M1#6：只有啟動時換檔記錄還在才開
#endif
    std::mutex g_ui_mtx;
    notify_fn g_ui_notify;
    state_fn g_ui_state;

    notify_fn ui_notify() {
      std::lock_guard<std::mutex> lg(g_ui_mtx);
      if (g_ui_notify) return g_ui_notify;
      return [](const std::string &title, const std::string &text) {
        BOOST_LOG(info) << "[VIPLE-UPDATE] (no tray) " << title << ": " << text;
      };
    }

    state_fn ui_state() {
      std::lock_guard<std::mutex> lg(g_ui_mtx);
      return g_ui_state;
    }

    /// 自動檢查的通知過濾：只轉送「有新版」，而且每版一次；「已是最新」「查詢失敗」只留 log
    void auto_notify(const std::string &title, const std::string &text) {
      if (title != "VipleStream update available") {
        BOOST_LOG(info) << "[VIPLE-UPDATE] auto check: " << title << " (" << text << ")";
        return;
      }
      const auto pend = pending();
      std::string mode;
      {
        std::lock_guard<std::mutex> lg(g_auto_mtx);
        if (!pend || g_auto_announced == pend->version) return;
        g_auto_announced = pend->version;
        mode = g_auto_mode;
      }
      const auto bad = bad_record();
      if (mode == "install" && self_update_policy::is_bad_version(bad.version, pend->version)) {
        if (bad.reason == self_update_policy::bad_reason_e::install) {
          // helper 在安裝前就確認這台裝不了：舊版完整保留，自動更新不再重下載同一版。
          BOOST_LOG(info) << "[VIPLE-UPDATE] v" << pend->version << " cannot be installed on this PC; it will not be installed automatically";
          ui_notify()(title, with_summary("Version " + pend->version + " is available, but it cannot be installed on this PC. "
                                          "The previous version was kept and the update will not be installed automatically. "
                                          "You can try it again from the tray menu.", pend->summary));
          return;
        }
        // §REVIEW-1223 R9-M1：這一版在這台起不來、已經換回舊版。不再自動裝，也不說「會自動安裝」。
        BOOST_LOG(info) << "[VIPLE-UPDATE] v" << pend->version << " did not start on this PC before; it will not be installed automatically";
        ui_notify()(title, with_summary("Version " + pend->version + " is available, but it did not start on this PC and the previous version was restored. "
                                        "It will not be installed automatically. You can try it again from the tray menu.", pend->summary));
        return;
      }
      if (mode == "install") {
#ifdef _WIN32
        if (update_needs_elevation()) {
          ui_notify()(title, with_summary("Version " + pend->version + " is available. It will be downloaded and kept ready. Click \"Install update v" + pend->version + "\" in the tray menu to install (Windows will ask for administrator permission).", pend->summary));
          return;
        }
#else
        // §SELF-UPDATE：沒有免密碼 sudo 時背景不會真的裝上。通知若仍說即將自動安裝，人會空等。
        if (!passwordless_sudo()) {
          ui_notify()(title, with_summary("Version " + pend->version + " is available. It will be downloaded and kept ready. Click \"Install update v" + pend->version + "\" in the tray menu to install (an administrator password will be requested).", pend->summary));
          return;
        }
#endif
        ui_notify()(title, with_summary("Version " + pend->version + " will be installed automatically when nobody is streaming. "
                                        "You can also install it now from the tray menu.", pend->summary));
      } else {
        ui_notify()(title, text);
      }
    }

    /// 等 ms 毫秒或被 shutdown 叫醒；回 true＝要停止
    bool auto_wait(std::chrono::milliseconds ms) {
      std::unique_lock<std::mutex> lk(g_auto_mtx);
      return g_auto_cv.wait_for(lk, ms, [] { return g_auto_stop; });
    }

#ifdef _WIN32
    /// §REVIEW-1224 M1#6：確認新版的更新腳本中途被結束（例如使用者登出）時，換檔記錄會留著，之後某次開機就換回舊版。
    /// 這個行程活滿 5 分鐘就算確認過了（腳本自己最多等 3 分鐘左右）。腳本、還原或安裝程式還在用就 5 分鐘後再看。
    void swap_watch() {
      while (!auto_wait(std::chrono::minutes(5))) {
        switch (self_update_swap::retire(install_dir() / "config", current_version())) {
          case self_update_swap::result_e::busy:
            continue;
          case self_update_swap::result_e::retired:
            BOOST_LOG(info) << "[VIPLE-UPDATE] nobody finished checking this version, but it has been running for a while; keeping it";
            return;
          case self_update_swap::result_e::failed:
            BOOST_LOG(warning) << "[VIPLE-UPDATE] cannot close the record of the last update; the previous version may come back after a restart";
            return;
          default:
            return;
        }
      }
    }
#endif

    void auto_loop() {
      using namespace std::chrono;
      if (auto_wait(minutes(3))) return;
      std::string mode;
      {
        std::lock_guard<std::mutex> lg(g_auto_mtx);
        mode = g_auto_mode;
      }
      auto last_stream = steady_clock::now();
      while (true) {
        const auto st = state();
        if (st == state_e::idle || st == state_e::update_available) {
          BOOST_LOG(info) << "[VIPLE-UPDATE] auto check (update_mode=" << mode << ")";
          check_async(auto_notify, ui_state());
        }
        // 下一次檢查：24 小時後（加最多 1 小時的隨機偏移，避免很多台同時打 GitHub）
        const auto next = steady_clock::now() + hours(24) + minutes(std::rand() % 60);
        while (steady_clock::now() < next) {
          if (auto_wait(minutes(1))) return;
          if (mode != "install") continue;
          if (g_deferred_by_stream.exchange(false)) {
            // 上一次是被串流擋下來的，不算試過
            std::lock_guard<std::mutex> lg(g_auto_mtx);
            g_auto_tried.clear();
            last_stream = steady_clock::now();
          }
          if (host_in_use()) {
            last_stream = steady_clock::now();
            continue;
          }
          const auto pend = pending();
          if (!pend || state() != state_e::update_available || steady_clock::now() - last_stream < minutes(10)) continue;
          {
            std::lock_guard<std::mutex> lg(g_auto_mtx);
            if (g_auto_tried == pend->version) continue;
          }
          if (!auto_install_allowed(pend->version)) {
            const auto bad = bad_record();
            std::string why;
            if (self_update_policy::is_bad_version(bad.version, pend->version)) {
              why = bad.reason == self_update_policy::bad_reason_e::install
                      ? " skipped: it cannot be installed on this PC (the previous version was kept; the tray menu can still install it)"
                      : " skipped: it did not start on this PC and was rolled back (the tray menu can still install it)";
            }
            else {
              why = " was already tried within 24 h and did not complete; waiting (the tray menu can still install it)";
            }
            BOOST_LOG(info) << "[VIPLE-UPDATE] auto install v" << pend->version << why;
            std::lock_guard<std::mutex> lg(g_auto_mtx);
            g_auto_tried = pend->version;
            continue;
          }
          BOOST_LOG(info) << "[VIPLE-UPDATE] auto install v" << pend->version << " (host not in use for 10 min)";
          std::string why;
          if (install_pending_async(ui_notify(), ui_state(), &why, true)) {
            // 開始了就記住：這一版裝失敗不再自動重試（失敗通知已由安裝流程跳出），等下一版或手動
            std::lock_guard<std::mutex> lg(g_auto_mtx);
            g_auto_tried = pend->version;
          } else {
            BOOST_LOG(info) << "[VIPLE-UPDATE] auto install not started: " << why;
          }
        }
      }
    }
  }  // namespace

  void set_ui(notify_fn notify, state_fn on_state) {
    std::lock_guard<std::mutex> lg(g_ui_mtx);
    g_ui_notify = std::move(notify);
    g_ui_state = std::move(on_state);
  }

  void start_auto(const std::string &mode) {
#ifdef _WIN32
    // 跟 update_mode 無關：手動更新也會留下記錄。平常沒有這個檔，不開執行緒
    if (std::error_code ec; std::filesystem::exists(install_dir() / "config" / "self_update.swap", ec)) {
      std::lock_guard<std::mutex> lg(g_auto_mtx);
      if (!g_auto_closed && !g_swap_watch.joinable()) {
        try {
          g_swap_watch = std::thread(swap_watch);
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "[VIPLE-UPDATE] cannot start the update record thread: " << utf_utils::acp_to_utf8(e.what());
        }
      }
    }
#endif
    if (mode == "off") {
      BOOST_LOG(info) << "[VIPLE-UPDATE] automatic update checks are off (update_mode=off)";
      return;
    }
    std::lock_guard<std::mutex> lg(g_auto_mtx);
    if (g_auto_closed || g_auto.joinable()) return;  // 已經收尾：再開就沒人 join，全域解構時會 std::terminate
    g_auto_mode = mode == "install" ? "install" : "notify";
    g_auto_stop = false;
    try {
      g_auto = std::thread(auto_loop);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-UPDATE] cannot start auto update thread: " << utf_utils::acp_to_utf8(e.what());
    }
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> lg(g_auto_mtx);
      g_auto_stop = true;
      g_auto_closed = true;
    }
    g_auto_cv.notify_all();
#ifdef _WIN32
    if (g_swap_watch.joinable()) g_swap_watch.join();  // 它不會自己要求關機，不必像 g_auto 那樣防自己 join 自己
#endif
    if (g_auto.joinable()) {
      if (g_auto.get_id() == std::this_thread::get_id()) {
        g_auto.detach();
      } else {
        g_auto.join();
      }
    }
    g_cancel.store(true);
    std::lock_guard<std::mutex> lg(g_worker_mtx);
    if (!g_worker.joinable()) return;
    // §REVIEW-1103：更新完成後是在 g_worker 自己身上 exit_sunshine → raise(SIGINT)，處理常式
    // 同步跑到這裡；join 自己會丟 EDEADLK，還會跳過後面的 tray 收尾與顯示器設定還原。
    // 是自己就 detach（行程馬上要結束），讓 SIGINT 處理常式照常做完收尾。
    if (g_worker.get_id() == std::this_thread::get_id()) {
      g_worker.detach();
      return;
    }
    g_worker.join();
  }

  int cli_check_update(int argc, char **argv) {
    std::string base;
    std::string err;
    if (!extract_update_base(argc, argv, base, err)) {
      std::cout << err << std::endl;
      return 1;
    }
    const auto cur = current_version();
    auto latest = base.empty() ? query_latest(&err) : query_from_base(base, &err);
    if (!latest) {
      std::cout << "current " << cur << "; check failed: " << err << std::endl;
      return 1;
    }
    const auto cmp = compare_versions(cur, latest->version);
    std::cout << "current " << cur << "; latest " << latest->version << " (" << latest->page_url << ")" << std::endl;
    if (cmp && *cmp < 0) {
      // query_latest 只知道版號，網址是用預期檔名組的。印之前先看 asset 名單，用 GitHub 回報的下載網址
      // （查不到就照印預期網址，這裡只是顯示，真正安裝時會再查一次）。
      if (base.empty()) {
        std::string detail_err;
        fetch_asset_details(*latest, &detail_err);
      }
      std::cout << "update available: " << latest->asset_url << std::endl;
      return 2;
    }
    std::cout << "up to date" << std::endl;
    return 0;
  }

  int cli_self_update(int argc, char **argv) {
    std::string base;
    std::string err;
    if (!extract_update_base(argc, argv, base, err)) {
      std::cout << err << std::endl;
      return 1;
    }
    bool force = false;
    std::filesystem::path package;
    for (int i = 0; i < argc; i++) {
      const std::string_view a = argv[i];
      if (a == "--force"sv) force = true;
      else if (a == "--update-url"sv) {
        if (i + 1 < argc) ++i;  // 值已在 extract_update_base 驗過；不當成套件路徑
      }
      else if (!a.empty() && a[0] != '-') package = std::string(a);
    }
    const auto cur = current_version();
    release_info target = make_release(cur);
    if (package.empty()) {
      auto latest = base.empty() ? query_latest(&err) : query_from_base(base, &err);
      if (!latest) {
        std::cout << "check failed: " << err << std::endl;
        return 1;
      }
      const auto cmp = compare_versions(cur, latest->version);
      std::cout << "current " << cur << "; latest " << latest->version << std::endl;
      if (!force && (!cmp || *cmp >= 0)) {
        std::cout << "up to date (use --force to reinstall latest)" << std::endl;
        return 0;
      }
      target = *latest;
      // §SELF-UPDATE：--update-url 的 JSON 已經帶 asset。再打 GitHub /tags 會裝到正式版，或在假伺服器上失敗。
      if (base.empty() && !fetch_asset_details(target, &err)) {
        std::cout << "cannot verify package integrity: " << err << std::endl;
        return 1;
      }
      if (!target.asset_listed) {
        std::cout << "release v" << target.version << " has no " << target.asset_name << " for this platform" << std::endl;
        return 1;
      }
      if (target.asset_sha256.empty()) {
        std::cout << "release asset has no sha256 digest; refusing to install unverified package" << std::endl;
        return 1;
      }
      if (target.asset_url.empty()) {
        std::cout << "release asset has no download URL" << std::endl;
        BOOST_LOG(error) << "[VIPLE-UPDATE] asset " << target.asset_name << " has no download URL";
        return 1;
      }
      const auto dir = update_dir();
      if (dir.empty()) {
        std::cout << "no safe update directory" << std::endl;
        return 1;
      }
      package = dir / target.asset_name;
      remove_other_packages(dir, target.asset_name);
      // §SELF-UPDATE：同一份已核對的套件不要重抓（背景待安裝、或上一次 pkexec 取消後再下指令）。
      std::error_code reuse_ec;
      const auto reuse_st = std::filesystem::symlink_status(package, reuse_ec);
      const bool reuse = !reuse_ec && std::filesystem::is_regular_file(reuse_st) && looks_like_package(package) &&
                         self_update_policy::sha256_hex_matches(target.asset_sha256, sha256_file(package));
      if (reuse) {
        std::cout << "reusing verified package " << package.string() << std::endl;
        BOOST_LOG(info) << "[VIPLE-UPDATE] reusing verified package " << package.string();
      }
      else {
        std::cout << "downloading " << target.asset_url << std::endl;
        if (!download_file(target.asset_url, package, &err)) {
          std::cout << "download failed: " << err << std::endl;
          return 1;
        }
        const auto sum = sha256_file(package);
        if (!self_update_policy::sha256_hex_matches(target.asset_sha256, sum)) {
          std::cout << "sha256 mismatch: got " << sum << " expected " << target.asset_sha256 << std::endl;
          return 1;
        }
        std::cout << "sha256 verified" << std::endl;
      }
    }
    else {
      if (!base.empty()) {
        // 呼叫端已經指定本機套件。--update-url 若仍拿去查版，會蓋掉他要裝的那一份。
        BOOST_LOG(info) << "[VIPLE-UPDATE] --update-url ignored because a local package was given";
      }
      // 本機套件：從檔名解析版號；解析不到就傳空版號（腳本不寫 DisplayVersion，take_last_result 忽略空字串）
      const std::string pkg_ver = parse_server_package_version(package.filename().string());
      target = pkg_ver.empty() ? release_info {} : make_release(pkg_ver);
      // 本機套件：不驗 digest（來源由使用者負責），但腳本仍驗套件形式
      target.asset_sha256.clear();
    }
    std::cout << "applying " << package.string() << " (version " << (target.version.empty() ? "unknown" : target.version) << ")" << std::endl;
    if (!apply_package(package, target, false, &err)) {
      BOOST_LOG(warning) << "[VIPLE-UPDATE] " << err;
      std::cout << "apply failed: " << err << std::endl;
      return 1;
    }
#ifdef _WIN32
    std::cout << "update applied; the service/server has been restarted" << std::endl;
#else
    write_result(target.version);
    std::cout << "package installed; restart the server to run the new version" << std::endl;
#endif
    return 0;
  }

}  // namespace self_update
