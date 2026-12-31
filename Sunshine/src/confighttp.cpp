/**
 * @file src/confighttp.cpp
 * @brief Definitions for the Web UI Config HTTP server.
 *
 * @todo Authentication, better handling of routes common to nvhttp, cleanup
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/crypto.hpp>
#include <Simple-Web-Server/server_https.hpp>

#ifdef _WIN32
  #include "platform/windows/misc.h"

  #include <vector>
  #include <Windows.h>
#endif

// local includes
#include "browser_stream.h"  // §BROWSER
#include "config.h"
#include "config_keep.h"
#include "config_retired.h"  // §CFG-RETIRED：讀寫設定時略過已經拿掉的鍵
#include "confighttp.h"
#include "crypto.h"
#include "csrf_origin.h"  // §REVIEW-1213 H28
#include "display_device.h"
#include "exclusive_listener.h"
#include "file_handler.h"
#include "globals.h"
#include "http_busy.h"  // §SHUTDOWN-BUSY
#include "httpcommon.h"
#include "log_filter.h"
#include "logging.h"
#include "logdrop.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif
#include "rtsp.h"
#include "src/utf_utils.h"
#include "state_file.h"
#include "tailscale_path.h"  // §TS-UNATTENDED
#include "utility.h"
#include "uuid.h"
#include "vr/vr_link_bind.h"  // §ML-LINUX：設定頁的網卡清單
#include "vr/vr_dualgpu_decision.h"  // §DUAL-RULES：pair_state_t（設定頁的三種狀態）
#include "vr/vr_dualgpu_profiles.h"  // §VR-DUALGPU：相容紀錄的遊戲名稱（find）
#include "tools/linux_vr/common/viple_vr_ipc_proto.h"  // §AUTO-ALL：kAutoDualAllGames（「自動」對不對所有遊戲開放）
#include "vr/vr_compat_host.h"  // §VR-COMPAT：相容性紀錄（取代一卡一眼的失敗紀錄）
#include "vr/vr_compat_store.h"
#include "web_password.h"  // §WEB-PW-SCRYPT
#if defined(__linux__) || defined(_WIN32)
  #include "platform/linux/vr_gpu_probe.h"  // Windows：§VR-WIN-DUAL 的實作在 platform/windows/vr_win_gpu_probe.cpp
#endif

using namespace std::literals;

namespace confighttp {
  namespace fs = std::filesystem;

  using https_server_t = SimpleWeb::Server<SimpleWeb::HTTPS>;

  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  using resp_https_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response>;
  using req_https_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request>;
  using https_handler_t = std::function<void(resp_https_t, req_https_t)>;

  enum class op_e {
    ADD,  ///< Add client
    REMOVE  ///< Remove client
  };

  // CSRF token management
  struct csrf_token_t {
    std::string token;
    std::chrono::steady_clock::time_point expiration;
  };

  // Store CSRF tokens with thread safety
  std::map<std::string, csrf_token_t, std::less<>> csrf_tokens;  // NOSONAR(cpp:S5421) - intentionally mutable global
  std::mutex csrf_tokens_mutex;  // NOSONAR(cpp:S5421) - intentionally mutable global

  // CSRF token configuration
  constexpr auto CSRF_TOKEN_SIZE = 32;  // 32 bytes = 256 bits
  constexpr auto CSRF_TOKEN_LIFETIME = std::chrono::hours(1);  // Tokens valid for 1 hour

  /**
   * @brief Log the request details.
   * @param request The HTTP request object.
   */
  void print_req(const req_https_t &request) {
    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      // §REVIEW-1127 web_sec #17：改用不分大小寫的共用遮罩清單。
      BOOST_LOG(debug) << name << " -- " << (http::is_sensitive_header(name) ? "CREDENTIALS REDACTED"s : val);
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Send a response.
   * @param response The HTTP response object.
   * @param output_tree The JSON tree to send.
   */
  void send_response(const resp_https_t &response, const nlohmann::json &output_tree) {
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(output_tree.dump(), headers);
  }

  /**
   * @brief Send a 401 Unauthorized response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   */
  void send_unauthorized(const resp_https_t &response, const req_https_t &request) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
    // §LOGDROP-1127：本機（托盤／網頁介面自己輪詢）沒帶授權時降到 debug；其他來源仍留 info。
    if (address == "127.0.0.1" || address == "::1") {
      BOOST_LOG(debug) << "Web UI: ["sv << address << "] -- not authorized (loopback)"sv;
    } else {
      BOOST_LOG(info) << "Web UI: ["sv << address << "] -- not authorized"sv;
    }

    constexpr auto code = SimpleWeb::StatusCode::client_error_unauthorized;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["status"] = false;
    tree["error"] = "Unauthorized";

    // VipleStream HTTP Basic auth realm rebrand.
    // Old realm string was "Sunshine Gamestream Host" (shared coincidentally
    // with the TLS cert CN in httpcommon.cpp gen_creds(); the cert CN must
    // stay for wire-format compatibility, but this realm is purely
    // a browser-side credential bucket label and is safe to rename).
    // After upgrade, browsers will prompt for the Web UI password again
    // because saved credentials are filed under the old realm.
    const SimpleWeb::CaseInsensitiveMultimap headers {
      {"Content-Type", "application/json"},
      {"WWW-Authenticate", R"(Basic realm="VipleStream-Server Web UI", charset="UTF-8")"},
      {"X-Frame-Options", "DENY"},
      {"Content-Security-Policy", "frame-ancestors 'none';"}
    };

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Send a redirect response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param path The path to redirect to.
   */
  void send_redirect(const resp_https_t &response, const req_https_t &request, const char *path) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
    // §LOGDROP-1127：同上，本機請求降到 debug。
    if (address == "127.0.0.1" || address == "::1") {
      BOOST_LOG(debug) << "Web UI: ["sv << address << "] -- not authorized (loopback)"sv;
    } else {
      BOOST_LOG(info) << "Web UI: ["sv << address << "] -- not authorized"sv;
    }
    const SimpleWeb::CaseInsensitiveMultimap headers {
      {"Location", path},
      {"X-Frame-Options", "DENY"},
      {"Content-Security-Policy", "frame-ancestors 'none';"}
    };
    response->write(SimpleWeb::StatusCode::redirection_temporary_redirect, headers);
  }

  /**
   * @brief Authenticate the user.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @return True if the user is authenticated, false otherwise.
   */
  /**
   * @brief 來源位址是否在 origin_web_ui_allowed 允許的範圍內；不在就回 403。
   * §REVIEW-1127 web_sec #24：authenticate 與首次設定的 savePassword 共用同一個來源檢查。
   */
  bool check_origin(const resp_https_t &response, const req_https_t &request) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());

    if (const auto ip_type = net::from_address(address); ip_type > http::origin_web_ui_allowed) {
      BOOST_LOG(info) << "Web UI: ["sv << address << "] -- denied"sv;
      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      return false;
    }
    return true;
  }

  // §REVIEW-1127 web_sec #3：網頁登入失敗節流（每個來源 IP）。
  // 連續失敗 k_auth_fail_free 次之後開始封鎖，封鎖時間從 k_auth_lock_base 起每次加倍、
  // 上限 k_auth_lock_max；封鎖期間直接回 401、不做雜湊。成功一次就清掉該 IP 的紀錄。
  // loopback 不節流：托盤與本機網頁輪詢若帶著舊密碼，不能把本機使用者自己鎖在門外。
  // 只算「帶了帳密但錯誤」的請求；瀏覽器第一次不帶 Authorization 的 401 不算失敗。
  // 同一組錯誤帳密重複送（例如另一台改了密碼，這個分頁還拿舊密碼在輪詢）只算一次，
  // 不然使用者自己的舊分頁就會把同 IP 鎖住；暴力破解每次都換密碼，照樣會被計數。
  struct auth_fail_t {
    int count = 0;
    std::chrono::steady_clock::time_point locked_until {};
    std::chrono::steady_clock::time_point last {};
    std::vector<std::size_t> recent;  ///< 最近幾組失敗的 Authorization 值（std::hash）
  };

  std::map<std::string, auth_fail_t, std::less<>> auth_fails;  // NOSONAR(cpp:S5421) - intentionally mutable global
  std::mutex auth_fails_mutex;  // NOSONAR(cpp:S5421) - intentionally mutable global
  constexpr int k_auth_fail_free = 10;
  constexpr auto k_auth_lock_base = std::chrono::seconds(30);
  constexpr auto k_auth_lock_max = std::chrono::minutes(15);
  constexpr auto k_auth_fail_forget = std::chrono::hours(1);
  constexpr std::size_t k_auth_fail_max_entries = 4096;

  // §VIPLE-REPORT-ABUSE：/api/report-info 的簡單節流（每個來源 IP 每分鐘 30 次）。
  // 這支 API 只回固定摘要，但仍需要登入；節流避免已登入的頁面被拿來大量輪詢。
  struct report_rate_t {
    std::chrono::steady_clock::time_point window_start {};
    int count = 0;
  };

  std::map<std::string, report_rate_t, std::less<>> report_rates;  // NOSONAR(cpp:S5421)
  std::mutex report_rates_mutex;  // NOSONAR(cpp:S5421)
  constexpr int k_report_info_per_minute = 30;
  constexpr std::size_t k_report_rate_max_entries = 1024;

  bool report_info_allowed(const std::string &address) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lg {report_rates_mutex};
    if (report_rates.size() >= k_report_rate_max_entries && !report_rates.contains(address)) {
      std::erase_if(report_rates, [&](const auto &kv) {
        return now - kv.second.window_start > std::chrono::minutes(10);
      });
      if (report_rates.size() >= k_report_rate_max_entries) {
        report_rates.clear();
      }
    }
    auto &rate = report_rates[address];
    if (rate.window_start.time_since_epoch().count() == 0 || now - rate.window_start >= std::chrono::minutes(1)) {
      rate.window_start = now;
      rate.count = 0;
    }
    if (rate.count >= k_report_info_per_minute) {
      return false;
    }
    ++rate.count;
    return true;
  }

  bool is_loopback_address(const std::string &address) {
    return address == "127.0.0.1" || address == "::1";
  }

  /// 這個 IP 目前是否在封鎖期間。
  bool auth_locked(const std::string &address) {
    if (is_loopback_address(address)) {
      return false;
    }
    std::lock_guard lg {auth_fails_mutex};
    const auto it = auth_fails.find(address);
    return it != auth_fails.end() && std::chrono::steady_clock::now() < it->second.locked_until;
  }

  void auth_record_failure(const std::string &address, const std::string &raw_auth) {
    if (is_loopback_address(address)) {
      return;
    }
    const auto auth_hash = std::hash<std::string> {}(raw_auth);
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lg {auth_fails_mutex};
    if (auth_fails.size() >= k_auth_fail_max_entries && !auth_fails.contains(address)) {
      // 表太大時先丟掉很久沒失敗的紀錄；仍然太大就整個清掉（寧可少擋，不要無限長）。
      std::erase_if(auth_fails, [&](const auto &kv) {
        return now - kv.second.last > k_auth_fail_forget && now >= kv.second.locked_until;
      });
      if (auth_fails.size() >= k_auth_fail_max_entries) {
        auth_fails.clear();
      }
    }
    auto &f = auth_fails[address];
    if (now - f.last > k_auth_fail_forget && now >= f.locked_until) {
      f.count = 0;
      f.recent.clear();
    }
    f.last = now;
    if (std::find(f.recent.begin(), f.recent.end(), auth_hash) != f.recent.end()) {
      return;  // 同一組錯誤帳密重送，不再計數
    }
    if (f.recent.size() >= 16) {
      f.recent.erase(f.recent.begin());
    }
    f.recent.push_back(auth_hash);
    ++f.count;
    if (f.count >= k_auth_fail_free) {
      const int shift = std::min(f.count - k_auth_fail_free, 5);
      const auto lock = std::min<std::chrono::steady_clock::duration>(k_auth_lock_base * (1 << shift), k_auth_lock_max);
      f.locked_until = now + lock;
      BOOST_LOG(warning) << "[VIPLE-WEBAUTH] ["sv << address << "] "sv << f.count << " failed logins, locked for "sv
                         << std::chrono::duration_cast<std::chrono::seconds>(lock).count() << " s"sv;
    }
  }

  void auth_record_success(const std::string &address) {
    if (is_loopback_address(address)) {
      return;
    }
    std::lock_guard lg {auth_fails_mutex};
    auth_fails.erase(address);
  }

  // §WEB-PW-SCRYPT：Web UI 沒有 session，每個 API 請求都帶 Basic Auth；scrypt 一次一兩百毫秒、io 執行緒只有一條，
  // 所以驗證結果要快取（鍵與失效方式見 web_password.h 的 verify_cache_t）。
  web_password::verify_cache_t s_verify_cache;  // NOSONAR(cpp:S5421) - intentionally mutable global
  bool s_upgrade_attempted = false;  ///< 就地升級每個行程只試一次（失敗時不要每個請求都碰檔案）
  bool s_logged_verify_cost = false;
  bool s_logged_unknown_format = false;

  /**
   * @brief 用目前記憶體裡的帳密驗證（不查快取、不升級）。帳號不符時照樣算 KDF，回應時間不洩漏帳號對不對。
   */
  web_password::verify_result_t verify_stored_creds(const std::string &username, const std::string &password, const std::string &stored_user, const std::string &stored_hash) {
    const auto t0 = std::chrono::steady_clock::now();
    auto res = web_password::verify(password, stored_hash, config::sunshine.salt);
    if (!boost::iequals(username, stored_user)) {
      res.ok = false;
      res.needs_upgrade = false;
    }
    if (res.kind == web_password::kind_e::scrypt && !s_logged_verify_cost) {
      s_logged_verify_cost = true;
      BOOST_LOG(info) << "[VIPLE-AUTH] scrypt password check took "sv
                      << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"sv;
    } else if (res.kind == web_password::kind_e::unknown && !s_logged_unknown_format) {
      s_logged_unknown_format = true;
      BOOST_LOG(error) << "[VIPLE-AUTH] the stored Web UI password is in an unrecognized format; logins will fail until it is reset with --creds"sv;
    }
    return res;
  }

  bool authenticate(const resp_https_t &response, const req_https_t &request) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());

    if (!check_origin(response, request)) {
      return false;
    }

    // If credentials are shown, redirect the user to a /welcome page
    if (config::sunshine.username.empty()) {
      send_redirect(response, request, "/welcome");
      return false;
    }

    auto fg = util::fail_guard([&]() {
      send_unauthorized(response, request);
    });

    const auto auth = request->header.find("authorization");
    if (auth == request->header.end()) {
      return false;
    }

    // §REVIEW-1127 web_sec #3：封鎖期間直接 401，不做雜湊。
    if (auth_locked(address)) {
      return false;
    }

    const auto &rawAuth = auth->second;
    // §REVIEW-1213 U081#4：以前不看前綴就 substr(6)，短於 6 個字元時丟 std::out_of_range
    // （fail_guard 在解構時寫 401、例外再穿出 handler），而且不計入失敗次數、可一直重送。
    // 現在先不分大小寫確認是 "Basic " 開頭；不是、或解碼丟例外，都記一次失敗再走正常的 401。
    constexpr auto basic_prefix = "Basic "sv;
    if (rawAuth.size() <= basic_prefix.size() || !boost::iequals(std::string_view(rawAuth).substr(0, basic_prefix.size()), basic_prefix)) {
      auth_record_failure(address, rawAuth);
      return false;
    }
    std::string authData;
    try {
      authData = SimpleWeb::Crypto::Base64::decode(rawAuth.substr(basic_prefix.size()));
    } catch (const std::exception &) {
      auth_record_failure(address, rawAuth);
      return false;
    }

    const auto index = static_cast<int>(authData.find(':'));
    if (index >= authData.size() - 1) {
      auth_record_failure(address, rawAuth);  // §REVIEW-1127 web_sec #3
      return false;
    }

    const auto username = authData.substr(0, index);
    const auto password = authData.substr(index + 1);

    // §WEB-PW-SCRYPT：先查快取（只有正確的密碼算得出命中的鍵），沒命中才跑 KDF。快取綁目前的帳密，帳密一換就全部失效。
    const auto stored_user = config::sunshine.username;
    const auto stored_hash = config::sunshine.password;
    const auto now = std::chrono::steady_clock::now();
    bool ok = false;
    switch (s_verify_cache.lookup(username, password, stored_user, stored_hash, now)) {
      case web_password::verify_cache_t::lookup_e::ok:
        ok = true;
        break;
      case web_password::verify_cache_t::lookup_e::bad:
        ok = false;
        break;
      case web_password::verify_cache_t::lookup_e::miss:
        {
          const auto res = verify_stored_creds(username, password, stored_user, stored_hash);
          ok = res.ok;
          s_verify_cache.store(username, password, stored_user, stored_hash, ok, now);
          // 舊格式（或較弱參數）驗證成功：就地改存新格式。失敗不影響這次登入。
          // -1（FRESH_STATE）這次執行不改動真正的狀態檔，不升級。
          if (ok && res.needs_upgrade && !s_upgrade_attempted && !config::sunshine.flags[config::flag::FRESH_STATE]) {
            s_upgrade_attempted = true;
            if (http::upgrade_user_password(config::sunshine.credentials_file, stored_user, stored_hash, password) == 0) {
              s_verify_cache.store(username, password, config::sunshine.username, config::sunshine.password, true, now);
            }
          }
          break;
        }
    }
    if (!ok) {
      auth_record_failure(address, rawAuth);  // §REVIEW-1127 web_sec #3
      return false;
    }

    auth_record_success(address);  // §REVIEW-1127 web_sec #3
    fg.disable();
    return true;
  }

  /**
   * @brief Send a 404 Not Found response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param error_message The error message to include in the response.
   */
  void not_found(const resp_https_t &response, [[maybe_unused]] const req_https_t &request, const std::string &error_message) {
    constexpr auto code = SimpleWeb::StatusCode::client_error_not_found;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["error"] = error_message;

    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Send a 400 Bad Request response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param error_message The error message to include in the response.
   */
  void bad_request(const resp_https_t &response, [[maybe_unused]] const req_https_t &request, const std::string &error_message) {
    constexpr auto code = SimpleWeb::StatusCode::client_error_bad_request;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["status"] = false;
    tree["error"] = error_message;

    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Validate the request content type and send a bad request when mismatched.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param contentType The expected content type
   */
  bool check_content_type(const resp_https_t &response, const req_https_t &request, const std::string_view &contentType) {
    const auto requestContentType = request->header.find("content-type");
    if (requestContentType == request->header.end()) {
      bad_request(response, request, "Content type not provided");
      return false;
    }
    // Extract the media type part before any parameters (e.g., charset)
    std::string actualContentType = requestContentType->second;
    if (const size_t semicolonPos = actualContentType.find(';'); semicolonPos != std::string::npos) {
      actualContentType = actualContentType.substr(0, semicolonPos);
    }

    // Trim whitespace and convert to lowercase for case-insensitive comparison
    boost::algorithm::trim(actualContentType);
    boost::algorithm::to_lower(actualContentType);

    std::string expectedContentType(contentType);
    boost::algorithm::to_lower(expectedContentType);

    if (actualContentType != expectedContentType) {
      bad_request(response, request, "Content type mismatch");
      return false;
    }
    return true;
  }

  /**
   * @brief Get a unique client identifier for CSRF token management.
   * @param request The HTTP request object.
   * @return A unique identifier based on username or IP address.
   */
  std::string get_client_id(const req_https_t &request) {
    // Try to use the authenticated username as client ID
    if (const auto auth = request->header.find("authorization"); !config::sunshine.username.empty() && auth != request->header.end()) {
      if (const auto &rawAuth = auth->second; rawAuth.rfind("Basic "sv, 0) == 0) {
        auto authData = SimpleWeb::Crypto::Base64::decode(rawAuth.substr("Basic "sv.length()));
        if (const auto index = static_cast<int>(authData.find(':')); index < authData.size() - 1) {
          return authData.substr(0, index);  // Return username
        }
      }
    }

    // Fall back to IP address if no username
    return net::addr_to_normalized_string(request->remote_endpoint().address());
  }

  /**
   * @brief Generate a new CSRF token for a client.
   * @param client_id A unique identifier for the client (e.g., session ID or username).
   * @return The generated CSRF token.
   */
  std::string generate_csrf_token(const std::string &client_id) {
    // Generate a cryptographically secure random token
    std::string token = crypto::rand_alphabet(CSRF_TOKEN_SIZE);

    std::scoped_lock lock(csrf_tokens_mutex);

    // Clean up expired tokens first
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(csrf_tokens, [&now](const auto &entry) {
      return entry.second.expiration < now;
    });

    // Store the token with expiration
    csrf_tokens[client_id] = csrf_token_t {
      token,
      now + CSRF_TOKEN_LIFETIME
    };

    return token;
  }

  /**
   * @brief Validate a stored CSRF token for a client against a provided token string.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param client_id A unique identifier for the client.
   * @param provided_token The token string to validate.
   * @return True if the token is valid, false otherwise.
   */
  bool validate_stored_csrf_token(const resp_https_t &response, const req_https_t &request, const std::string_view client_id, const std::string_view provided_token) {
    std::scoped_lock lock(csrf_tokens_mutex);
    const auto token_it = csrf_tokens.find(client_id);

    if (token_it == csrf_tokens.end()) {
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: no token found for client"sv;
      bad_request(response, request, "Invalid CSRF token");
      return false;
    }

    if (const auto now = std::chrono::steady_clock::now(); token_it->second.expiration < now) {
      csrf_tokens.erase(token_it);
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: token expired"sv;
      bad_request(response, request, "CSRF token expired");
      return false;
    }

    if (token_it->second.token != provided_token) {
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: token mismatch"sv;
      bad_request(response, request, "Invalid CSRF token");
      return false;
    }

    return true;
  }

  bool validate_csrf_token(const resp_https_t &response, const req_https_t &request, const std::string &client_id) {
    // Helper function to check if a URL starts with any allowed origin
    auto is_allowed_origin = [](const std::string_view url) {
      return std::ranges::any_of(config::sunshine.csrf_allowed_origins, [&url](const std::string &allowed_origin) {
        // Ensure exact prefix match (with ":" or "/" after to prevent malicious.com matching allowed.com)
        if (url.rfind(allowed_origin, 0) != 0) {  // rfind with pos=0 checks if the url starts with allowed_origin
          return false;
        }
        // Check that it's followed by ":" (port) or "/" (path) or is an exact match
        const size_t len = allowed_origin.length();
        return url.length() == len || url[len] == ':' || url[len] == '/';
      });
    };

    // §REVIEW-1215 R002：只要帶了 Origin 就只依 Origin 判斷，不符時不可再改看 Referer 放行。
    const auto origin_it = request->header.find("Origin");
    const auto referer_it = request->header.find("Referer");
    if (origin_it != request->header.end()) {
      if (is_allowed_origin(origin_it->second)) {
        // Same origin request - allow without CSRF token
        return true;
      }
    } else if (referer_it != request->header.end() && is_allowed_origin(referer_it->second)) {
      // Same origin request - allow without CSRF token
      return true;
    }

    // If neither Origin nor Referer is present, this cannot be a browser-initiated CSRF attack.
    // Non-browser clients (e.g. curl, scripts) never send these headers, and a malicious web page
    // cannot cause a non-browser client to make requests on a user's behalf.
    if (origin_it == request->header.end() && referer_it == request->header.end()) {
      return true;
    }

    // A browser-like request arrived with an Origin/Referer that doesn't match an allowed origin.
    const std::string_view blocked_origin = (origin_it != request->header.end()) ? origin_it->second : referer_it->second;

    // §REVIEW-1213 H28：前端沒有帶 CSRF token（getCSRFToken 沒有人用），allowlist 預設只有 localhost，用區網位址開 Web UI 的
    // 寫入請求全部 400。來源跟這個請求的 Host 完全相同（https、主機、埠）就是 Web UI 自己的頁面，放行。
    // 有 Origin 時只看 Origin（瀏覽器一定送、網頁改不了）；沒有才看 Referer。
    if (const auto host_it = request->header.find("Host"); host_it != request->header.end() &&
                                                           csrf_origin::same_origin_as_host(blocked_origin, host_it->second)) {
      return true;
    }

    // Require a CSRF token.
    // Extract token from X-CSRF-Token header
    const auto header_it = request->header.find("X-CSRF-Token");
    if (header_it == request->header.end()) {
      // Also check query parameters as fallback
      auto query_params = request->parse_query_string();
      const auto query_it = query_params.find("csrf_token");
      if (query_it == query_params.end()) {
        auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
        BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF protection blocked request from origin: "sv << blocked_origin;
        BOOST_LOG(error) << "Web UI: To allow this origin, add it to the 'csrf_allowed_origins' option in your Sunshine configuration"sv;
        bad_request(response, request, "Missing CSRF token");
        return false;
      }

      return validate_stored_csrf_token(response, request, client_id, query_it->second);
    }

    // Validate token from header
    return validate_stored_csrf_token(response, request, client_id, header_it->second);
  }

  /**
   * @brief Validates the application index and sends an error response if invalid.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param index The application index/id.
   */
  // §REVIEW-1204 U091#2：原本先把 apps.json 截斷再寫、也不看結果；磁碟滿或當機時變成半截，重啟後整份遊戲清單消失，網頁也存不回去。
  // 先寫暫存檔、讀回確認、再換上（會多一份 apps.json.bak）。
  bool store_apps_file(const nlohmann::json &tree) {
    std::string detail;
    const bool stored = state_file::store(config::stream.file_apps, tree.dump(4), [](const std::string &text) {
      return nlohmann::json::accept(text);
    }, detail);
    if (!stored || !detail.empty()) {
      BOOST_LOG(stored ? warning : error) << "[VIPLE-WEBCFG] apps.json: "sv << detail;
    }
    return stored;
  }

  bool check_app_index(const resp_https_t &response, const req_https_t &request, int index) {
    std::string file = file_handler::read_file(config::stream.file_apps.c_str());
    nlohmann::json file_tree = nlohmann::json::parse(file);
    if (const auto &apps = file_tree["apps"]; index < 0 || index >= static_cast<int>(apps.size())) {
      std::string error;
      if (const int max_index = static_cast<int>(apps.size()) - 1; max_index < 0) {
        error = "No applications found";
      } else {
        error = std::format("'index' {} out of range, max index is {}", index, max_index);
      }
      bad_request(response, request, error);
      return false;
    }
    return true;
  }

  /**
   * @brief Get an HTML page.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param html_file The HTML file to serve (relative to WEB_DIR).
   * @param require_auth Whether to require authentication (default: true).
   * @param redirect_if_username If true, redirect to "/" when the username is set (for welcome page).
   */
  void getPage(const resp_https_t &response, const req_https_t &request, const char *html_file, const bool require_auth, const bool redirect_if_username) {
    // Special handling for welcome page: redirect if the username is already set
    if (redirect_if_username && !config::sunshine.username.empty()) {
      send_redirect(response, request, "/");
      return;
    }

    if (require_auth && !authenticate(response, request)) {
      return;
    }

    print_req(request);

#if defined(VIPLE_PORTABLE_ASSETS)
    const std::string content = file_handler::read_file((portable_asset("/web/") + html_file).c_str());
#else
    const std::string content = file_handler::read_file((std::string(WEB_DIR) + html_file).c_str());
#endif
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "text/html; charset=utf-8");

    // prevent click jacking
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(content, headers);
  }

  /**
   * @brief Get the favicon image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @todo combine function with getSunshineLogoImage and possibly getNodeModules
   * @todo use mime_types map
   */
  void getFaviconImage(const resp_https_t &response, const req_https_t &request) {
    print_req(request);

#if defined(VIPLE_PORTABLE_ASSETS)
    const std::string favicon_path = portable_asset("/web/images/sunshine.ico");
    std::ifstream in(favicon_path, std::ios::binary);
#else
    std::ifstream in(WEB_DIR "images/sunshine.ico", std::ios::binary);
#endif
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/x-icon");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Get the Sunshine logo image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @todo combine function with getFaviconImage and possibly getNodeModules
   * @todo use mime_types map
   */
  void getSunshineLogoImage(const resp_https_t &response, const req_https_t &request) {
    print_req(request);

#if defined(VIPLE_PORTABLE_ASSETS)
    const std::string logo_path = portable_asset("/web/images/logo-sunshine-45.png");
    std::ifstream in(logo_path, std::ios::binary);
#else
    std::ifstream in(WEB_DIR "images/logo-sunshine-45.png", std::ios::binary);
#endif
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Check if a path is a child of another path.
   * @param base The base path.
   * @param query The path to check.
   * @return True if the path is a child of the base path, false otherwise.
   */
  bool isChildPath(fs::path const &base, fs::path const &query) {
    auto relPath = fs::relative(base, query);
    // §REVIEW-1213 U081#6：relative 失敗回空路徑時不可對 begin() 解參考；"." 是目錄自己，也不算子路徑
    if (relPath.empty() || relPath == fs::path(".")) {
      return false;
    }
    return *(relPath.begin()) != fs::path("..");
  }

  /**
   * @brief Get an asset.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   */
  void getAsset(const resp_https_t &response, const req_https_t &request) {
    print_req(request);
#if defined(VIPLE_PORTABLE_ASSETS)
    fs::path webDirPath(portable_asset("/web/"));
#else
    fs::path webDirPath(WEB_DIR);
#endif
    fs::path nodeModulesPath(webDirPath / "assets");

    // §REVIEW-1213 U081#6：未登入即可打的路由。/assets/x/.. 會回到 assets 目錄自己（以前過 child 檢查，
    // 取副檔名時 substr(1) 丟 out_of_range）；路徑中間先碰到既有檔案時 weakly_canonical／relative 會丟
    // filesystem_error。兩者都沒人接，例外穿出 handler。現在檔案系統段落整段 try、只接受一般檔案、
    // 副檔名至少要有一個字元。
    fs::path filePath;
    std::string ext;
    try {
      // .relative_path is needed to shed any leading slash that might exist in the request path
      // §REVIEW-1224 R014：不修——這裡不解開目錄連結，但網頁資料夾在安裝目錄裡、要管理員才能放東西；改成比對真正的位置，
      // 可攜版把 assets 搬走再連回來的安裝反而會整個網頁打不開。擋的是要求路徑裡的 .. 與絕對路徑
      filePath = fs::weakly_canonical(webDirPath / fs::path(request->path).relative_path());

      // Don't do anything if the file does not exist or is outside the assets directory
      if (!isChildPath(filePath, nodeModulesPath)) {
        BOOST_LOG(warning) << "Someone requested a path " << filePath << " that is outside the assets folder";
        bad_request(response, request);
        return;
      }
      if (!fs::exists(filePath) || !fs::is_regular_file(filePath)) {
        not_found(response, request);
        return;
      }
      ext = filePath.extension().string();
    } catch (const std::exception &) {
      bad_request(response, request);
      return;
    }
    if (ext.size() < 2) {
      bad_request(response, request);
      return;
    }

    // get the mime type from the file extension mime_types map
    // remove the leading period from the extension
    auto mimeType = mime_types.find(ext.substr(1));
    // check if the extension is in the map at the x position
    if (mimeType == mime_types.end()) {
      bad_request(response, request);
      return;
    }

    // if it is, set the content type to the mime type
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", mimeType->second);
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    // §REVIEW-1224 P12-11：不加快取標頭、不壓縮——Chromium 系的瀏覽器不把憑證有錯的網站寫進快取，這裡多半是自簽憑證，
    // 加了對大多數人沒有效果；壓縮每頁只少約 0.6 MB（20 Mbps 的外網約 0.24 秒、區網沒感覺），不值得多一個建置步驟。
    std::ifstream in(filePath.string(), std::ios::binary);
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Get a CSRF token for the authenticated user.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/csrf-token| GET| null}
   */
  void getCSRFToken(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    std::string client_id = get_client_id(request);
    std::string token = generate_csrf_token(client_id);

    nlohmann::json output_tree;
    output_tree["csrf_token"] = token;
    send_response(response, output_tree);
  }

  /**
   * @brief Get the list of available applications.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps| GET| null}
   */
  void getApps(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    try {
      std::string content = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(content);

      // Legacy versions of Sunshine used strings for boolean and integers, let's convert them
      // List of keys to convert to boolean
      const std::vector<std::string> boolean_keys = {
        "exclude-global-prep-cmd",
        "elevated",
        "auto-detach",
        "wait-all"
      };

      // List of keys to convert to integers
      std::vector<std::string> integer_keys = {
        "exit-timeout"
      };

      // Walk fileTree and convert true/false strings to boolean or integer values
      for (auto &app : file_tree["apps"]) {
        for (const auto &key : boolean_keys) {
          if (app.contains(key) && app[key].is_string()) {
            app[key] = app[key] == "true";
          }
        }
        for (const auto &key : integer_keys) {
          if (app.contains(key) && app[key].is_string()) {
            app[key] = std::stoi(app[key].get<std::string>());
          }
        }
        if (app.contains("prep-cmd")) {
          for (auto &prep : app["prep-cmd"]) {
            if (prep.contains("elevated") && prep["elevated"].is_string()) {
              prep["elevated"] = prep["elevated"] == "true";
            }
          }
        }
      }

      send_response(response, file_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "GetApps: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Save an application. To save a new application, the index must be `-1`. To update an existing application, you must provide the current index of the application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "name": "Application Name",
   *   "output": "Log Output Path",
   *   "cmd": "Command to run the application",
   *   "index": -1,
   *   "exclude-global-prep-cmd": false,
   *   "elevated": false,
   *   "auto-detach": true,
   *   "wait-all": true,
   *   "exit-timeout": 5,
   *   "prep-cmd": [
   *     {
   *       "do": "Command to prepare",
   *       "undo": "Command to undo preparation",
   *       "elevated": false
   *     }
   *   ],
   *   "detached": [
   *     "Detached command"
   *   ],
   *   "image-path": "Full path to the application image. Must be a png file."
   * }
   * @endcode
   *
   * @api_examples{/api/apps| POST| {"name":"Hello, World!","index":-1}}
   */
  void saveApp(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(file);
      // §REVIEW-1224 S4v-1：只記筆數，應用程式清單（名稱、指令、路徑、環境變數）是使用者的內容
      BOOST_LOG(info) << "Saving an application; the list has "sv << (file_tree.contains("apps") && file_tree["apps"].is_array() ? file_tree["apps"].size() : 0) << " entries"sv;

      if (input_tree["prep-cmd"].empty()) {
        input_tree.erase("prep-cmd");
      }

      if (input_tree["detached"].empty()) {
        input_tree.erase("detached");
      }

      auto &apps_node = file_tree["apps"];
      int index = input_tree["index"].get<int>();  // this will intentionally cause an exception if the provided value is the wrong type

      input_tree.erase("index");

      if (index == -1) {
        apps_node.push_back(input_tree);
      } else {
        // §REVIEW-1215 SV-R002：index 超出範圍（另一個分頁刪過項目、或 -1 以外的負數）時下面的迴圈不會命中，
        // 原本什麼都沒換仍寫檔並回 status=true；改成明確回 400、不寫檔。合法值只有 -1 與 0..size-1。
        if (index < 0 || static_cast<size_t>(index) >= apps_node.size()) {
          bad_request(response, request, std::format("'index' {} out of range, {} application(s) in the list", index, apps_node.size()));
          return;
        }
        nlohmann::json newApps = nlohmann::json::array();
        for (size_t i = 0; i < apps_node.size(); ++i) {
          if (i == index) {
            newApps.push_back(input_tree);
          } else {
            newApps.push_back(apps_node[i]);
          }
        }
        file_tree["apps"] = newApps;
      }

      // Sort the apps array by name
      std::sort(apps_node.begin(), apps_node.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
        return a["name"].get<std::string>() < b["name"].get<std::string>();
      });

      if (!store_apps_file(file_tree)) {
        bad_request(response, request, "Failed to write the application list");
        return;
      }
      proc::refresh(config::stream.file_apps);

      output_tree["status"] = true;
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SaveApp: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Close the currently running application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps/close| POST| null}
   */
  void closeApp(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    proc::proc.terminate();

    nlohmann::json output_tree;
    output_tree["status"] = true;
    send_response(response, output_tree);
  }

  /**
   * @brief Delete an application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps/9999| DELETE| null}
   */
  void deleteApp(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    try {
      nlohmann::json output_tree;
      nlohmann::json new_apps = nlohmann::json::array();
      const int index = std::stoi(request->path_match[1]);

      if (!check_app_index(response, request, index)) {
        return;
      }

      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(file);
      auto &apps = file_tree["apps"];

      for (size_t i = 0; i < apps.size(); ++i) {
        if (i != index) {
          new_apps.push_back(apps[i]);
        }
      }
      file_tree["apps"] = new_apps;

      if (!store_apps_file(file_tree)) {
        bad_request(response, request, "Failed to write the application list");
        return;
      }
      proc::refresh(config::stream.file_apps);

      output_tree["status"] = true;
      output_tree["result"] = std::format("application {} deleted", index);
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "DeleteApp: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get the list of paired clients.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/clients/list| GET| null}
   */
  void getClients(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    const nlohmann::json named_certs = nvhttp::get_all_clients();

    nlohmann::json output_tree;
    output_tree["named_certs"] = named_certs;
    output_tree["status"] = true;
    send_response(response, output_tree);
  }

  /**
   * @brief 裝置停用或取消配對之後，中斷它正在進行的串流（連同身分不明、可能就是它的場次）；遊戲是它開的、而且沒有
   * 別人在串流時一併結束。要在改完配對清單之後呼叫：還在開場的場次由 rtsp 啟動前的檢查擋下。
   * @param uuid 裝置的 uuid。
   * @param why 寫進 log 的原因。
   */
  static void end_client_sessions(const std::string &uuid, const char *why) {
    rtsp_stream::terminate_sessions_for_client(uuid, why, true);

    if (rtsp_stream::session_count() == 0 && proc::proc.running() > 0 && proc::proc.running_owner_uuid() == uuid) {
      // terminate() 關不到 Steam 的遊戲（同 /cancel）；要在它之前叫，讀的是這一場的 app 資料
      proc::proc.quit_steam_game();
      proc::proc.terminate();
    }
  }

  /**
   * @brief Enable or disable a client.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "uuid": "<uuid>",
   *   "enabled": true
   * }
   * @endcode
   *
   * @api_examples{/api/clients/update| POST| {"uuid":"<uuid>","enabled":true}}
   */
  void updateClient(resp_https_t response, req_https_t request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }
    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json input_tree = nlohmann::json::parse(ss.str());
      nlohmann::json output_tree;
      std::string uuid = input_tree.value("uuid", "");
      const auto was_enabled = nvhttp::client_enabled(uuid);
      // §REVIEW-1204 U059#1：切 Admin 開關時網頁也會帶 enabled；沒帶就維持原狀（原本預設 true，等於把停用的裝置打開）
      const bool enabled = input_tree.value("enabled", was_enabled.value_or(true));
      auto changed = was_enabled ? nvhttp::client_change_e::saved : nvhttp::client_change_e::not_found;
      if (input_tree.contains("enabled")) {
        changed = nvhttp::set_client_enabled(uuid, enabled);
      }
      bool ok = changed == nvhttp::client_change_e::saved;

      // VipleStream §M.1 — optionally also update is_admin in the same call.
      // The Web UI clients page sends both fields together when the admin
      // toggle changes; legacy callers that only send {uuid, enabled} keep
      // their existing behaviour.
      if (input_tree.contains("is_admin")) {
        bool is_admin = input_tree.value("is_admin", false);
        ok = nvhttp::set_client_admin(uuid, is_admin) == nvhttp::client_change_e::saved && ok;
      }

      output_tree["status"] = ok;

      // 沒存進檔案時也已經停用（回報失敗是因為重啟後會恢復），正在進行的串流一樣要中斷。
      // §REVIEW-1204 U081#1：只在「由啟用變成停用」時、只中斷這一台（加上身分不明、可能就是它的場次）。原本每次都切斷所有人的
      // 串流，還把正在跑或暫停中的遊戲關掉；遊戲是這一台開的才結束。
      if (was_enabled.value_or(false) && !enabled && changed != nvhttp::client_change_e::not_found) {
        end_client_sessions(uuid, "client disabled");
      }

      send_response(response, output_tree);
    } catch (nlohmann::json::exception &e) {
      BOOST_LOG(warning) << "Update Client: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  // §XFER-PICK（2026-12-07）：原本這裡有 /transfer 網頁（xferPage）、/transfer/listing/latest、/transfer/pull、
  // /transfer/progress-proxy，讓 host 的瀏覽器瀏覽 client 的任意目錄、挑檔拉回來（排 list_dir／upload_from_client），
  // client 端沒有同意也沒有範圍限制。改成 tray「Receive file from client...」直接排 pick_upload、由 client 自己選檔，
  // 這組頁面與路由整個移除。

  /**
   * @brief VipleStream §M.1 — Get information about the currently running session.
   * Used by the Web UI multi-user dashboard to show owner / app / start time
   * and surface an admin "Force Disconnect" button.
   *
   * @api_examples{/api/current-session| GET| null}
   */
  void getCurrentSession(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree = nvhttp::get_current_session();
    send_response(response, output_tree);
  }

  /**
   * @brief VipleStream §M.1 — Admin force-cancel the currently running session.
   * Bypasses the per-paired-device ownership check on /cancel because the
   * admin authenticated through the Web UI (HTTP basic auth + CSRF) is by
   * definition the host operator.
   *
   * @api_examples{/api/force-cancel| POST| null}
   */
  void forceCancelSession(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }
    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = nvhttp::force_cancel_current_session();
    send_response(response, output_tree);
  }

  /**
   * @brief Unpair a client.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *  "uuid": "<uuid>"
   * }
   * @endcode
   *
   * @api_examples{/api/unpair| POST| {"uuid":"1234"}}
   */
  void unpair(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      const nlohmann::json input_tree = nlohmann::json::parse(ss);
      const std::string uuid = input_tree.value("uuid", "");
      const auto changed = nvhttp::unpair_client(uuid);
      output_tree["status"] = changed == nvhttp::client_change_e::saved;

      if (changed != nvhttp::client_change_e::not_found) {
        // §REVIEW-1224 S2-1：原本只有移除最後一台時才會結束，現在和停用一樣中斷這一台正在進行的串流
        end_client_sessions(uuid, "client unpaired");
        if (nvhttp::get_all_clients().empty()) {
          proc::proc.terminate();
        }
      }

      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "Unpair: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Unpair all clients.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/clients/unpair-all| POST| null}
   */
  void unpairAll(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    const bool saved = nvhttp::erase_all_clients();
    proc::proc.terminate();

    nlohmann::json output_tree;
    output_tree["status"] = saved;  // 沒存進檔案就要回報失敗：重啟後那些裝置又會是已配對
    send_response(response, output_tree);
  }

  /**
   * @brief Get the configuration settings.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/config| GET| null}
   */
  void getConfig(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["platform"] = SUNSHINE_PLATFORM;
    output_tree["version"] = PROJECT_VERSION;

    bool read_error = false;
    auto vars = config::parse_config(file_handler::read_file(config::sunshine.config_file.c_str(), &read_error));
    if (read_error) {
      // 回 200 的話，設定頁會顯示一整份預設值，使用者一存檔就把真的設定蓋掉
      nlohmann::json err_tree;
      err_tree["status"] = false;
      err_tree["error"] = "The config file could not be read. Try again.";
      response->write(SimpleWeb::StatusCode::server_error_internal_server_error, err_tree.dump(), {{"Content-Type", "application/json"}, {"X-Frame-Options", "DENY"}, {"Content-Security-Policy", "frame-ancestors 'none';"}});
      return;
    }
    // §CFG-RETIRED：已經拿掉的設定鍵不回給網頁；網頁存設定時就不會再寫回去，舊的那一行從設定檔消失
    (void) config::retired::take(vars);

    for (auto &[name, value] : vars) {
      output_tree[name] = std::move(value);
    }

    send_response(response, output_tree);
  }

  /**
   * @brief Get the locale setting. This endpoint does not require authentication.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/configLocale| GET| null}
   */
  void getLocale(const resp_https_t &response, const req_https_t &request) {
    // we need to return the locale whether authenticated or not

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["locale"] = config::sunshine.locale;
    send_response(response, output_tree);
  }

  /**
   * @brief Save the configuration settings.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "key": "value"
   * }
   * @endcode
   *
   * @attention{It is recommended to ONLY save the config settings that differ from the default behavior.}
   *
   * The optional X-Viple-Keep header lists keys (browser_stream, log_upload; comma separated) that the caller did not change:
   * they keep the value the config file has now, and the response reports it in "kept" (null = not set).
   *
   * @api_examples{/api/config| POST| {"key":"value"}}
   */
  void saveConfig(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      std::stringstream config_stream;
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      // §REVIEW-1223 R3-L1：網頁說沒動過的鍵保留檔案裡現在的值（config_keep.h）。讀不到檔案就照送來的寫
      std::vector<std::string_view> keep;
      if (const auto it = request->header.find(config_keep::k_header); it != request->header.end()) {
        keep = config_keep::parse(it->second);
      }
      if (!keep.empty()) {
        const auto current = state_file::load(config::sunshine.config_file, [](const std::string &) {
          return true;
        });
        if (current.unreadable) {
          keep.clear();
        } else {
          const auto vars = config::parse_config(current.text);
          output_tree["kept"] = nlohmann::json::object();
          for (const auto key : keep) {
            const auto it = vars.find(std::string {key});
            const bool present = it != vars.end() && !it->second.empty();
            if (present) {
              config_stream << key << " = " << it->second << std::endl;
            }
            output_tree["kept"][std::string {key}] = present ? nlohmann::json(it->second) : nlohmann::json();
          }
        }
      }
      for (const auto &[k, v] : input_tree.items()) {
        if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) {
          continue;
        }
        if (std::find(keep.begin(), keep.end(), k) != keep.end()) {
          continue;
        }
        // §CFG-RETIRED：已經拿掉的設定鍵不寫進設定檔（舊網頁或其他工具送來的也一樣）
        if (config::retired::find(k) != nullptr) {
          continue;
        }

        // v.dump() will dump valid json, which we do not want for strings in the config, right now
        // we should migrate the config file to straight JSON and get rid of all this nonsense
        const std::string value = v.is_string() ? v.get<std::string>() : v.dump();
        // §REVIEW-1127 web_sec #5(c)：設定檔一行一鍵，鍵或值含換行會多注入一個鍵；檔案裡本來就不可能有這種值，直接拒絕。
        if (k.find_first_of("\r\n=") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) {
          bad_request(response, request, "Invalid characters in config key or value: " + k.substr(0, 64));
          return;
        }
        config_stream << k << " = " << value << std::endl;
      }
      // §REVIEW-1127 web_sec #5(b)：寫檔失敗原本仍回報成功。
      // §REVIEW-1204 U091#2：同 apps.json，先寫暫存檔再換上，寫到一半失敗不會把設定檔毀掉
      std::string store_detail;
      if (!state_file::store(config::sunshine.config_file, config_stream.str(), [](const std::string &) {
            return true;  // 全部用預設值時內容可以是空的
          }, store_detail)) {
        BOOST_LOG(error) << "[VIPLE-WEBCFG] saveConfig: failed to write the config file: "sv << store_detail;
        nlohmann::json err_tree;
        err_tree["status_code"] = 500;
        err_tree["status"] = false;
        err_tree["error"] = "Failed to write config file";
        response->write(SimpleWeb::StatusCode::server_error_internal_server_error, err_tree.dump(), {{"Content-Type", "application/json"}, {"X-Frame-Options", "DENY"}, {"Content-Security-Policy", "frame-ancestors 'none';"}});
        return;
      }
      output_tree["status"] = true;
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SaveConfig: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get an application's image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @note{The index in the url path is the application index.}
   *
   * @api_examples{/api/covers/9999 | GET| null}
   */
  void getCover(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    try {
      const int index = std::stoi(request->path_match[1]);
      if (!check_app_index(response, request, index)) {
        return;
      }

      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(file);
      auto &apps = file_tree["apps"];

      auto &app = apps[index];

      // Get the image path from the app configuration
      std::string app_image_path;
      if (app.contains("image-path") && !app["image-path"].is_null()) {
        app_image_path = app["image-path"];
      }

      // Use validate_app_image_path to resolve and validate the path
      // This handles extension validation, PNG signature validation, and path resolution
      std::string validated_path = proc::validate_app_image_path(app_image_path);

      // Check if we got the default image path (means validation failed or no image configured)
      if (validated_path == DEFAULT_APP_IMAGE_PATH) {
        BOOST_LOG(debug) << "Application at index " << index << " does not have a valid cover image";
        not_found(response, request, "Cover image not found");
        return;
      }

      // Open and stream the validated file
      std::ifstream in(validated_path, std::ios::binary);
      if (!in) {
        BOOST_LOG(warning) << "Unable to read cover image file: " << validated_path;
        bad_request(response, request, "Unable to read cover image file");
        return;
      }

      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "image/png");
      headers.emplace("X-Frame-Options", "DENY");
      headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

      response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "GetCover: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Upload a cover image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "key": "igdb_<game_id>",
   *   "url": "https://images.igdb.com/igdb/image/upload/t_cover_big_2x/<slug>.png"
   * }
   * @endcode
   *
   * @api_examples{/api/covers/upload| POST| {"key":"igdb_1234","url":"https://images.igdb.com/igdb/image/upload/t_cover_big_2x/abc123.png"}}
   */
  void uploadCover(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    // §REVIEW-1127 web_sec #8(a)：其他 POST 端點都有 CSRF 檢查，這裡補上（網頁從允許的來源送，行為不變）。
    if (!validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);

      std::string key = input_tree.value("key", "");
      if (key.empty()) {
        bad_request(response, request, "Cover key is required");
        return;
      }
      std::string url = input_tree.value("url", "");

      const std::string coverdir = platf::appdata().string() + "/covers/";
      file_handler::make_directory(coverdir);

      std::basic_string path = coverdir + http::url_escape(key) + ".png";
      if (!url.empty()) {
        if (http::url_get_host(url) != "images.igdb.com") {
          bad_request(response, request, "Only images.igdb.com is allowed");
          return;
        }
        // §REVIEW-1127 web_sec #8(d)：只檢查主機名稱時 http:// 也會過，明文下載的圖可被竄改；網頁送的一律是 https。
        if (!boost::istarts_with(url, "https://")) {
          bad_request(response, request, "Only https URLs are allowed");
          return;
        }
        if (!http::download_file(url, path)) {
          bad_request(response, request, "Failed to download cover");
          return;
        }
      } else {
        // §REVIEW-1127 web_sec #8(b)：base64 沒有大小上限；封面圖 10 MB 綽綽有餘（base64 約 13.4 MB）。
        constexpr std::size_t k_cover_b64_max = 14ULL * 1024 * 1024;
        if (const auto it = input_tree.find("data"); it != input_tree.end() && it->is_string() && it->get_ref<const std::string &>().size() > k_cover_b64_max) {
          bad_request(response, request, "Cover image too large");
          return;
        }
        auto data = SimpleWeb::Crypto::Base64::decode(input_tree.value("data", ""));

        std::ofstream imgfile(path, std::ios::binary);  // §REVIEW-1103：文字模式會把 PNG 的 LF 轉成 CRLF
        // §REVIEW-1215 R002：開檔、寫入或 flush 失敗要回報錯誤，不能回 status:true。
        if (!imgfile.is_open()) {
          BOOST_LOG(warning) << "UploadCover: unable to open cover file for writing";
          bad_request(response, request, "Failed to write cover");
          return;
        }
        imgfile.write(data.data(), static_cast<int>(data.size()));
        imgfile.flush();
        if (!imgfile.good()) {
          BOOST_LOG(warning) << "UploadCover: failed to write cover file";
          bad_request(response, request, "Failed to write cover");
          return;
        }
      }
      output_tree["status"] = true;
      output_tree["path"] = path;
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "UploadCover: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  constexpr std::uint64_t LOG_TAIL_MIN_BYTES = 64ULL * 1024;  ///< `/api/logs?tail=` 的下限（位元組），低於就夾上來
  constexpr std::uint64_t LOG_TAIL_MAX_BYTES = 16ULL * 1024 * 1024;  ///< `/api/logs?tail=` 的上限（位元組），超過就夾下來
  constexpr std::uint64_t LOG_FULL_MAX_BYTES = 48ULL * 1024 * 1024;  ///< §REVIEW-1213 U082#6：不帶 tail 時最多回這麼多（log 32 MB 換檔，正常整檔都在內）

  constexpr std::size_t LOG_FATAL_MAX_BYTES = 64 * 1024;  ///< `/api/logs?level=fatal` 最多回這麼多

  /**
   * @brief 把 CRLF 就地併成 LF（單獨的 CR 保留）。
   * @param s 要處理的內容。
   *
   * log 檔在 Windows 以文字模式寫入，磁碟上是 CRLF；原本以文字模式讀回，回應是 LF。
   * 改成二進位一次讀之後在這裡併回去，回應內容才和原本相同。
   */
  static void log_crlf_to_lf(std::string &s) {
    char *const base = s.data();
    const char *const end = base + s.size();
    const char *r = static_cast<const char *>(std::memchr(base, '\r', s.size()));
    if (!r) {
      return;  // Linux／macOS 的 log 沒有 CR，不必搬動
    }

    char *w = base + (r - base);
    while (r < end) {
      const char *cr = static_cast<const char *>(std::memchr(r, '\r', static_cast<std::size_t>(end - r)));
      const char *const chunk_end = cr ? cr : end;
      const auto chunk = static_cast<std::size_t>(chunk_end - r);
      if (chunk && w != r) {
        std::memmove(w, r, chunk);
      }
      w += chunk;
      if (!cr) {
        break;
      }
      if (cr + 1 >= end || cr[1] != '\n') {
        *w++ = '\r';
      }
      r = cr + 1;
    }
    s.resize(static_cast<std::size_t>(w - base));
  }

  /**
   * @brief Get the logs from the log file.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * 不帶參數回整個檔。帶 `tail=N`（位元組，夾在 64 KB～16 MB，例如 `/api/logs?tail=4194304`）
   * 只回檔尾，並從第一個換行之後開始，不會回半行。兩種都帶 `X-Log-Size`（檔案大小）與
   * `X-Log-Start`（回應內容在檔案裡的起點，大於 0 代表前面有省略），單位是磁碟上的位元組。
   * 帶 `level=fatal` 只回 Fatal 的紀錄（從檔頭找起，最多 64 KB；不帶上面兩個標頭），首頁用。
   *
   * @api_examples{/api/logs| GET| null}
   */
  void getLogs(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "text/plain");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    bool tail_requested = false;
    std::uint64_t tail_bytes = 0;
    {
      const auto args = request->parse_query_string();
      if (const auto it = args.find("level"); it != args.end()) {
        if (it->second != "fatal") {
          bad_request(response, request, "Invalid level value");
          return;
        }
        // §REVIEW-1224 P12-3：首頁每次開都把整份 log（最多 32 MB）傳過去，只為了找 Fatal；改在這裡找
        std::ifstream in {config::sunshine.log_file, std::ios::binary};
        response->write(SimpleWeb::StatusCode::success_ok, log_filter::fatal_records(in, LOG_FATAL_MAX_BYTES), headers);
        return;
      }
      if (const auto it = args.find("tail"); it != args.end()) {
        const std::string &value = it->second;
        std::uint64_t parsed = 0;
        const auto [parse_end, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (ec != std::errc() || parse_end != value.data() + value.size()) {
          bad_request(response, request, "Invalid tail value");
          return;
        }
        tail_requested = true;
        tail_bytes = std::clamp(parsed, LOG_TAIL_MIN_BYTES, LOG_TAIL_MAX_BYTES);
      }
    }

    // §PERF-1113：原本用 istreambuf_iterator 逐字元讀進沒有 reserve 的字串（倍增成長），峰值
    // 是檔案的 3～5 倍；疑難排解頁每 5 秒抓一次，log 幾十 MB 時每次都是上百 MB 的暫時配置，
    // 這條 HTTPS 伺服器又是單執行緒。改成先量大小、一次讀進剛好大小的緩衝。
    std::string content;
    std::uint64_t file_size = 0;
    std::uint64_t start = 0;
    if (std::ifstream in {config::sunshine.log_file, std::ios::binary}; in) {
      in.seekg(0, std::ios::end);
      const std::streamoff end_off = in.tellg();
      if (end_off > 0) {
        file_size = static_cast<std::uint64_t>(end_off);
        if (tail_requested && file_size > tail_bytes) {
          start = file_size - tail_bytes;
        }
        // §REVIEW-1213 U082#6：沒帶 tail 時以前整檔一次配置（log 正常 32 MB 就換檔，但檔案本身沒有上限），
        // resize 失敗丟 bad_alloc 會穿出 handler。現在不帶 tail 也夾上限（只回檔尾，X-Log-Start 照實標），
        // 配置失敗回 503。
        if (!tail_requested && file_size > LOG_FULL_MAX_BYTES) {
          start = file_size - LOG_FULL_MAX_BYTES;
        }
        try {
          content.resize(static_cast<std::size_t>(file_size - start));
        } catch (const std::bad_alloc &) {
          response->write(SimpleWeb::StatusCode::server_error_service_unavailable, "Log too large to load right now");
          return;
        }
        in.seekg(static_cast<std::streamoff>(start), std::ios::beg);
        in.read(content.data(), static_cast<std::streamsize>(content.size()));
        content.resize(static_cast<std::size_t>(in.gcount()));

        if (start > 0) {
          // 起點多半落在一行中間：丟到第一個換行為止（前端的解析以時間戳開頭的整行為單位）
          if (const auto nl = content.find('\n'); nl != std::string::npos) {
            content.erase(0, nl + 1);
            start += nl + 1;
          }
        }
        log_crlf_to_lf(content);
      }
    }

    // 省略與否放標頭：寫成沒有時間戳的文字行會被前端的解析丟掉
    headers.emplace("X-Log-Size", std::to_string(file_size));
    headers.emplace("X-Log-Start", std::to_string(start));
    response->write(SimpleWeb::StatusCode::success_ok, content, headers);
  }

  // §LOGDROP：curl 最長 120 秒，這個處理函式又跑在 SimpleWeb 的 io 執行緒上
  // （thread_pool_size 維持預設 1，計時器要等函式返回才排得到）。標頭讀完時設的
  // timeout_content 預設 300 秒，confighttp 沒有改過，比上傳上限長，不會先切斷。
  void uploadLogs(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    const std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    if (logdrop::ENDPOINT.empty()) {
      nlohmann::json output_tree;
      output_tree["status"] = false;
      output_tree["error"] = "not_configured";
      send_response(response, output_tree);
      return;
    }

    std::string note;
    std::stringstream ss;
    ss << request->content.rdbuf();
    const std::string body = ss.str();
    if (body.find_first_not_of(" \t\r\n") != std::string::npos) {
      try {
        const auto input = nlohmann::json::parse(body);
        if (!input.is_object()) {
          bad_request(response, request, "Invalid request body");
          return;
        }
        if (input.contains("note") && !input["note"].is_null()) {
          if (!input["note"].is_string()) {
            bad_request(response, request, "note must be a string");
            return;
          }
          note = input["note"].get<std::string>();
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "UploadLogs: "sv << e.what();
        bad_request(response, request, e.what());
        return;
      }
    }

    // §LOGDROP：網頁按鈕是手動，跟串流結束、異常結束的 trigger 分開。
    // §LOGDROP-ASYNC（2026-11-26）：上傳最長 120 秒，原本直接在 SimpleWeb 唯一的 io 執行緒上跑，
    // 這段時間整個網頁介面（含其他分頁的 API）都卡住。改在背景執行緒上傳、完成時才寫回應：
    // SimpleWeb 的 Response 是 shared_ptr，可以從別的執行緒寫（官方範例 /work 就是這樣），前端不用改。
    // 同時只允許一個手動上傳，重複按回 busy。
    static std::atomic_bool s_manual_upload_running {false};
    if (s_manual_upload_running.exchange(true)) {
      nlohmann::json output_tree;
      output_tree["status"] = false;
      output_tree["error"] = "busy";
      send_response(response, output_tree);
      return;
    }
    try {
      std::thread([response, note]() {
        nlohmann::json output_tree;
        try {
          const auto result = logdrop::upload(note, "manual");
          if (result.ok) {
            output_tree["status"] = true;
            output_tree["code"] = result.code;
          } else {
            output_tree["status"] = false;
            output_tree["error"] = result.error.empty() ? "internal"sv : result.error;
          }
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "UploadLogs: "sv << e.what();
          output_tree["status"] = false;
          output_tree["error"] = "internal";
        }
        s_manual_upload_running.store(false);
        send_response(response, output_tree);
      }).detach();
    } catch (const std::system_error &e) {
      // 開不了執行緒就照舊同步做，不讓按鈕失效
      BOOST_LOG(warning) << "UploadLogs: thread: "sv << utf_utils::acp_to_utf8(e.what());
      const auto result = logdrop::upload(note, "manual");
      s_manual_upload_running.store(false);
      nlohmann::json output_tree;
      output_tree["status"] = result.ok;
      if (result.ok) {
        output_tree["code"] = result.code;
      } else {
        output_tree["error"] = result.error.empty() ? "internal"sv : result.error;
      }
      send_response(response, output_tree);
    }
  }

  // §LOGDROP：給首頁決定要不要問，以及疑難排解頁顯示匿名 ID。驗證跟其他 GET 一樣，沒有 CSRF。
  void getLogUploadStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    const auto st = logdrop::status();
    nlohmann::json output_tree;
    output_tree["configured"] = st.configured;
    output_tree["mode"] = st.mode;
    output_tree["install_id"] = st.install_id;
    output_tree["last_code"] = st.last_code;
    output_tree["last_time"] = st.last_time;
    send_response(response, output_tree);
  }

  // §BROWSER：瀏覽器串流的狀態與已配對的瀏覽器。不含配對碼、token、它們的雜湊，也不含驗證器的密鑰。
  void getBrowserStream(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    const auto st = browser_stream::status();
    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["enabled"] = st.enabled;
    output_tree["state"] = st.state;
    output_tree["port"] = st.port;
    output_tree["public_url"] = st.public_url;
    output_tree["public_url_invalid"] = st.public_url_invalid;
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    output_tree["devices"] = nlohmann::json::array();
    for (const auto &d : browser_stream::devices()) {
      output_tree["devices"].push_back({{"id", d.id}, {"name", d.name}, {"created", d.created}, {"last_seen", d.last_seen}});
    }
    send_response(response, output_tree);
  }

  /// POST 端點共用：檢查內容類型、登入與 CSRF，再把本體解析成 JSON 物件。沒過就已經回應了，回空
  static std::optional<nlohmann::json> browserStreamPost(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return std::nullopt;
    }
    if (!authenticate(response, request)) {
      return std::nullopt;
    }
    const std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return std::nullopt;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    auto input = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!input.is_object()) {
      bad_request(response, request, "Invalid request body");
      return std::nullopt;
    }
    return input;
  }

  // §BROWSER：開關立刻生效，也寫回 sunshine.conf（只改這一個鍵，理由同 setLogUploadConsent）
  void setBrowserStreamEnabled(const resp_https_t &response, const req_https_t &request) {
    const auto input = browserStreamPost(response, request);
    if (!input) {
      return;
    }
    const auto enabled = input->find("enabled");
    if (enabled == input->end() || !enabled->is_boolean()) {
      bad_request(response, request, "enabled must be a boolean");
      return;
    }
    nlohmann::json output_tree;
    output_tree["status"] = browser_stream::set_enabled(enabled->get<bool>());
    if (!output_tree["status"].get<bool>()) {
      output_tree["error"] = "write_failed";
    }
    send_response(response, output_tree);
  }

  // §BROWSER：產生配對碼。明碼只在這個回應裡出現一次，不寫 log
  void createBrowserPairCode(const resp_https_t &response, const req_https_t &request) {
    if (!browserStreamPost(response, request)) {
      return;
    }
    nlohmann::json output_tree;
    if (!browser_stream::status().enabled) {
      output_tree["status"] = false;
      output_tree["error"] = "disabled";
      send_response(response, output_tree);
      return;
    }
    std::string reason;
    const auto code = browser_stream::create_pair_code(reason);
    output_tree["status"] = code.has_value();
    if (code) {
      output_tree["code"] = code->code;
      output_tree["ttl"] = code->ttl_s;
    } else {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not create a pairing code: "sv << reason;
      output_tree["error"] = "write_failed";
    }
    send_response(response, output_tree);
  }

  // §BROWSER：驗證器 App。密鑰與 otpauth 網址只在這個回應裡出現一次，不寫 log；要再打一次 App 的碼才會啟用
  void setupBrowserOtp(const resp_https_t &response, const req_https_t &request) {
    if (!browserStreamPost(response, request)) {
      return;
    }
    nlohmann::json output_tree;
    if (!browser_stream::status().enabled) {
      output_tree["status"] = false;
      output_tree["error"] = "disabled";
      send_response(response, output_tree);
      return;
    }
    std::string reason;
    const auto setup = browser_stream::otp_begin(reason);
    output_tree["status"] = setup.has_value();
    if (setup) {
      output_tree["secret"] = setup->secret;
      output_tree["uri"] = setup->uri;
    } else {
      BOOST_LOG(error) << "[VIPLE-BROWSER] could not set up the authenticator: "sv << reason;
      output_tree["error"] = "write_failed";
    }
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    send_response(response, output_tree);
  }

  void confirmBrowserOtp(const resp_https_t &response, const req_https_t &request) {
    const auto input = browserStreamPost(response, request);
    if (!input) {
      return;
    }
    const auto code = input->find("code");
    if (code == input->end() || !code->is_string()) {
      bad_request(response, request, "Missing code");
      return;
    }
    const auto result = browser_stream::otp_confirm(code->get_ref<const std::string &>());
    nlohmann::json output_tree;
    output_tree["status"] = result == browser_stream::otp_confirm_e::ok;
    if (result == browser_stream::otp_confirm_e::wrong) {
      output_tree["error"] = "wrong_code";
    } else if (result == browser_stream::otp_confirm_e::expired) {
      output_tree["error"] = "expired";
    } else if (result == browser_stream::otp_confirm_e::failed) {
      output_tree["error"] = "write_failed";
    }
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    send_response(response, output_tree);
  }

  void disableBrowserOtp(const resp_https_t &response, const req_https_t &request) {
    if (!browserStreamPost(response, request)) {
      return;
    }
    nlohmann::json output_tree;
    output_tree["status"] = browser_stream::otp_disable();
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    send_response(response, output_tree);
  }

  void cancelBrowserOtp(const resp_https_t &response, const req_https_t &request) {
    if (!browserStreamPost(response, request)) {
      return;
    }
    browser_stream::otp_cancel();
    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    send_response(response, output_tree);
  }

  void reopenBrowserOtp(const resp_https_t &response, const req_https_t &request) {
    if (!browserStreamPost(response, request)) {
      return;
    }
    nlohmann::json output_tree;
    output_tree["status"] = browser_stream::otp_reopen();
    output_tree["otp"] = std::string {browser_stream::otp_state()};
    send_response(response, output_tree);
  }

  // §BROWSER：撤銷一個已配對的瀏覽器
  void revokeBrowserDevice(const resp_https_t &response, const req_https_t &request) {
    const auto input = browserStreamPost(response, request);
    if (!input) {
      return;
    }
    const auto id = input->find("id");
    if (id == input->end() || !id->is_string()) {
      bad_request(response, request, "Missing device id");
      return;
    }
    const auto result = browser_stream::revoke_device(id->get_ref<const std::string &>());
    nlohmann::json output_tree;
    // 已經不在的也算成功：使用者要的結果就是「它不能再連」
    output_tree["status"] = result != browser_stream::revoke_e::failed;
    send_response(response, output_tree);
  }

  // §LOGDROP：只改 log_upload。整份覆寫會把使用者同時開著的設定頁改掉的其他鍵清掉。
  void setLogUploadConsent(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    const std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    std::string mode;
    try {
      const auto input = nlohmann::json::parse(ss.str());
      if (!input.is_object()) {
        bad_request(response, request, "Invalid request body");
        return;
      }
      // 兩個都有時以 enabled 為準，避免舊頁面的 mode 蓋掉明確的同意或拒絕。
      if (input.contains("enabled") && !input["enabled"].is_null()) {
        if (!input["enabled"].is_boolean()) {
          bad_request(response, request, "enabled must be a boolean");
          return;
        }
        mode = input["enabled"].get<bool>() ? "enabled" : "disabled";
      } else if (input.contains("mode") && input["mode"].is_string()) {
        mode = input["mode"].get<std::string>();
        if (mode != "ask" && mode != "enabled" && mode != "disabled") {
          bad_request(response, request, "invalid_mode");
          return;
        }
      } else {
        bad_request(response, request, "missing enabled");
        return;
      }
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "LogUploadConsent: "sv << e.what();
      bad_request(response, request, e.what());
      return;
    }

    if (!logdrop::persist_mode(mode)) {
      nlohmann::json output_tree;
      output_tree["status"] = false;
      output_tree["error"] = "write_failed";
      send_response(response, output_tree);
      return;
    }

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["mode"] = mode;
    send_response(response, output_tree);
  }

  // §VIPLE-REPORT：回傳去識別化的 server 診斷摘要，給 Web UI「問題回報」對話框預填 GitHub issue 用。
  // 不回傳主機名稱、IP、MAC、檔案路徑、Steam 帳號或憑證 UUID。
  void getReportInfo(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    // §VIPLE-REPORT-ABUSE：登入後仍限每分鐘 30 次；超過回 429，不提供摘要。
    const auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
    if (!report_info_allowed(address)) {
      BOOST_LOG(warning) << "[VIPLE-REPORT] report-info rate limited ["sv << address << "]"sv;
      nlohmann::json tree;
      tree["status"] = false;
      tree["error"] = "rate_limited";
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      headers.emplace("Retry-After", "60");
      headers.emplace("X-Frame-Options", "DENY");
      response->write(SimpleWeb::StatusCode::client_error_too_many_requests, tree.dump(), headers);
      return;
    }

    print_req(request);

    const std::string encoder = config::video.encoder.empty() ? "auto" : config::video.encoder;
    const std::string vr_str = (config::vr.pcvr == config::vr_t::pcvr_e::disabled)
                                 ? "disabled"
                                 : (config::vr.pcvr == config::vr_t::pcvr_e::stub ? "stub" : "enabled");
    const std::string fruc_str = config::video.flat_fruc_srv ? "on" : "off";
    std::string summary = std::format(
      "encoder={}, hevc_mode={}, av1_mode={}, max_bitrate={}kbps, fec={}%, flat_fruc={}, vr={}",
      encoder,
      config::video.hevc_mode,
      config::video.av1_mode,
      config::video.max_bitrate,
      config::stream.fec_percentage,
      fruc_str,
      vr_str
    );

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["platform"] = SUNSHINE_PLATFORM;
    output_tree["server_version"] = PROJECT_VERSION;
    output_tree["os"] = logdrop::redact_with_host_secrets(logdrop::os_summary());
    output_tree["gpu"] = logdrop::redact_with_host_secrets(logdrop::gpu_summary());
    output_tree["locale"] = config::sunshine.locale;
    output_tree["stream_summary"] = logdrop::redact_with_host_secrets(summary);
    output_tree["logdrop_configured"] = !logdrop::ENDPOINT.empty();
    send_response(response, output_tree);
  }

  /**
   * @brief Update existing credentials.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "currentUsername": "Current Username",
   *   "currentPassword": "Current Password",
   *   "newUsername": "New Username",
   *   "newPassword": "New Password",
   *   "confirmNewPassword": "Confirm New Password"
   * }
   * @endcode
   *
   * @api_examples{/api/password| POST| {"currentUsername":"admin","currentPassword":"admin","newUsername":"admin","newPassword":"admin","confirmNewPassword":"admin"}}
   */
  void savePassword(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    // §STATE-FILE：啟動時讀不到帳密檔、現在讀得到了，就先載入；不可以當成第一次設定，讓人換掉原本的帳密
    if (config::sunshine.username.empty() && http::user_creds_exist(config::sunshine.credentials_file)) {
      http::reload_user_creds(config::sunshine.credentials_file);
    }
    // §REVIEW-1215 H1：還沒有帳密時，首次設定只收主機自己（loopback）。11-27 的 web_sec #24 讓它跟 origin_web_ui_allowed，
    // 但那個設定的預設是 `lan`，同網段任何裝置不用配對就能搶先設定管理員帳密、之後改應用程式命令。
    // 沒有螢幕的主機改用命令列 `--creds <帳號> <密碼>` 設定。
    if (config::sunshine.username.empty()) {
      const auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      if (net::from_address(address) != net::PC) {
        BOOST_LOG(warning) << "[VIPLE-WEBAUTH] first-time credential setup refused: not from this computer"sv;
        constexpr auto code = SimpleWeb::StatusCode::client_error_forbidden;
        nlohmann::json tree;
        tree["status_code"] = code;
        tree["status"] = false;
        tree["error"] = "First-time setup must be done on the host computer itself (open https://localhost:<port> there), or with the --creds command line option.";
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "application/json");
        headers.emplace("X-Frame-Options", "DENY");
        headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
        response->write(code, tree.dump(), headers);
        return;
      }
    } else if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::vector<std::string> errors = {};
    std::stringstream ss;
    std::stringstream config_stream;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::string username = input_tree.value("currentUsername", "");
      std::string newUsername = input_tree.value("newUsername", "");
      std::string password = input_tree.value("currentPassword", "");
      std::string newPassword = input_tree.value("newPassword", "");
      std::string confirmPassword = input_tree.value("confirmNewPassword", "");
      if (newUsername.empty()) {
        newUsername = username;
      }
      if (newUsername.empty()) {
        errors.emplace_back("Invalid Username");
      } else {
        // §WEB-PW-SCRYPT：目前的密碼一律重新驗證（不查快取），舊格式與新格式都認得
        if (config::sunshine.username.empty() || verify_stored_creds(username, password, config::sunshine.username, config::sunshine.password).ok) {
          if (newPassword.empty() || newPassword != confirmPassword) {
            errors.emplace_back("Password Mismatch");
          } else if (http::save_user_creds(config::sunshine.credentials_file, newUsername, newPassword) != 0) {
            // §REVIEW-1127 web_sec #4：存檔失敗時舊密碼仍然有效，不能回報成功。
            http::reload_user_creds(config::sunshine.credentials_file);
            BOOST_LOG(error) << "[VIPLE-WEBAUTH] savePassword: failed to write credentials file"sv;
            nlohmann::json err_tree;
            err_tree["status_code"] = 500;
            err_tree["status"] = false;
            err_tree["error"] = "Failed to save credentials file";
            response->write(SimpleWeb::StatusCode::server_error_internal_server_error, err_tree.dump(), {{"Content-Type", "application/json"}, {"X-Frame-Options", "DENY"}, {"Content-Security-Policy", "frame-ancestors 'none';"}});
            return;
          } else {
            http::reload_user_creds(config::sunshine.credentials_file);
            s_verify_cache.clear();  // §WEB-PW-SCRYPT：帳密換了；快取本來就綁帳密會自動失效，這裡明確清掉
            output_tree["status"] = true;
          }
        } else {
          errors.emplace_back("Invalid Current Credentials");
        }
      }

      if (!errors.empty()) {
        // join the errors array
        std::string error = std::accumulate(errors.begin(), errors.end(), std::string(), [](const std::string &a, const std::string &b) {
          return a.empty() ? b : a + ", " + b;
        });
        bad_request(response, request, error);
        return;
      }

      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SavePassword: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Send a pin code to the host. The pin is generated from the Moonlight client during the pairing process.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "pin": "<pin>",
   *   "name": "Friendly Client Name"
   * }
   * @endcode
   *
   * @api_examples{/api/pin| POST| {"pin":"1234","name":"My PC"}}
   */
  void savePin(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::string name = input_tree.value("name", "");
      const std::string pin = input_tree.value("pin", "");

      // VipleStream §M.1.f.3 (v1.4.139) — name 驗證.  Web UI 的 pin.html 有
      // `required` 屬性但 client-side 不可靠 (whitespace 一個空白 / curl
      // 直接打 / DOM 改掉 required 都能繞).  名字進到 named_devices.json 後
      // 變成 owner_name → 之後 /launch 503 訊息 "Server in use by ..." 帶這
      // 個 name, Web UI session 列表也顯示.  空白會變成「unnamed device」,
      // 讓使用者完全不知道是哪台 device 卡住 owner lock.  Trim + 拒空白 +
      // 長度上限保證進到 state 的 name 永遠有意義.
      auto trim = [](std::string s) {
        size_t b = s.find_first_not_of(" \t\r\n");
        size_t e = s.find_last_not_of(" \t\r\n");
        if (b == std::string::npos) return std::string {};
        return s.substr(b, e - b + 1);
      };
      name = trim(name);
      if (name.empty()) {
        bad_request(response, request, "Device name is required (cannot be empty or whitespace-only)");
        return;
      }
      if (name.size() > 64) {
        bad_request(response, request, "Device name too long (max 64 characters)");
        return;
      }

      int _pin = 0;
      _pin = std::stoi(pin);
      if (_pin < 0 || _pin > 9999) {
        bad_request(response, request, "PIN must be between 0000 and 9999");
        return;
      }

      // §REVIEW-1127 web_sec N1：失敗原因（例如同時有多筆在等 PIN）一併回給網頁
      std::string pin_error;
      const bool ok = nvhttp::pin(pin, name, &pin_error);
      output_tree["status"] = ok;
      if (!ok && !pin_error.empty()) {
        output_tree["error"] = pin_error;
      }
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SavePin: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Reset the display device persistence.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/reset-display-device-persistence| POST| null}
   */
  void resetDisplayDevicePersistence(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = display_device::reset_persistence();
    send_response(response, output_tree);
  }

  /**
   * @brief Restart Sunshine.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/restart| POST| null}
   */
  void restart(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    // We may not return from this call
    platf::restart();
  }

  /**
   * @brief §ML-LINUX（2026-12-06）：列出這台主機偵測到的網卡（給設定頁「多連線」旁邊顯示）。
   *        和 /serverinfo 的 <NetworkInterface> 是同一份清單（platf::enum_net_interfaces）；
   *        另回報這個平台有沒有平面多連線（macOS 沒有）。唯讀，不改任何設定。
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/net-interfaces| GET| null}
   */
  void getNetInterfaces(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["flat_ml_platform"] = ::vr::multilink::flat_ml_platform_supported;
    nlohmann::json list = nlohmann::json::array();
    for (const auto &i : platf::enum_net_interfaces()) {
      list.push_back({{"name", i.name}, {"type", i.type}, {"address", i.address}});
    }
    output_tree["interfaces"] = std::move(list);
    send_response(response, output_tree);
  }

  /**
   * @brief §VR-DUALGPU（2026-12-07）：一卡一眼的狀態（給設定頁 VR 分頁顯示）：這台主機的顯示卡、兩張卡是「自動會用」、
   *        「只有選啟用才用」還是「做不到」與原因（§DUAL-RULES，2.1.28），以及相容性紀錄。唯讀。
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/vr-dualgpu| GET| null}
   */
  void getVrDualGpu(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
#if defined(__linux__) || defined(_WIN32)
    // §VR-PCIE-LINK：門檻值一併回給網頁，讓「頻寬不足」的字串跟程式用同一個數值
    output_tree["pcie_min_bw_gbps"] = ::vr::dualgpu::kMinPcieBandwidthGbps;
    auto build_gpu_json = [](const ::vr::dualgpu::gpu_info_t &g) {
      const double bw = ::vr::dualgpu::effective_pcie_bw_gbps(g);
      const uint32_t ng = g.pcie_narrowest_gen > 0 ? g.pcie_narrowest_gen : g.pcie_max_gen;
      const uint32_t nw = g.pcie_narrowest_width > 0 ? g.pcie_narrowest_width : g.pcie_max_width;
      return nlohmann::json {
        {"name", g.name},
        {"vram_mb", g.vram_bytes >> 20},
        {"pcie_cur_gen", g.pcie_cur_gen},
        {"pcie_cur_width", g.pcie_cur_width},
        {"pcie_max_gen", g.pcie_max_gen},
        {"pcie_max_width", g.pcie_max_width},
        {"pcie_narrowest_gen", ng},
        {"pcie_narrowest_width", nw},
        {"pcie_chipset", ::vr::dualgpu::chipset_name(g.pcie_chipset)},
        {"pcie_bw_gbps", std::round(bw * 100.0) / 100.0},
        {"pcie_ok", ::vr::dualgpu::gpu_pcie_ok(g)},
      };
    };
#endif
    // §DUAL-RULES（2.1.28）：網頁顯示三種狀態，跟協商用同一份判斷（vr_dualgpu_decision.h 的 pair_state_t）：
    //   auto＝兩張卡能用而且合適，「自動」會用；on_only＝能用但不合適（型號、效能比、顯示記憶體、PCIe），只有頭盔選「啟用」才用；
    //   none＝做不到（不到兩張 NVIDIA 卡、某張沒有 HEVC 編碼器、Windows 關掉了 runtime 路徑）。原因都放 pair_why（英文，來自探測）。
    //   auto_all_games＝「自動」是否對所有遊戲開放（viple_vr_ipc::kAutoDualAllGames）；false 時只給有已知設定的遊戲。
    // 遊戲清單（kProfiles）不再回：它只是已知的 layer 設定，不決定能不能用。gpus_ok／reason 留給舊網頁，意思是「自動會不會用」。
    output_tree["auto_all_games"] = viple_vr_ipc::kAutoDualAllGames;
    auto put_pair = [&](const ::vr::dualgpu::pair_state_t &pair) {
      output_tree["pair_state"] = pair.suitable ? "auto" : pair.usable ? "on_only" : "none";
      output_tree["pair_why"] = pair.why;
    };
#if defined(__linux__)
    output_tree["platform_supported"] = true;
    const platf::linux_vr::dual_gpu_probe_t probe = platf::linux_vr::probe_dual_gpu();
    nlohmann::json gpus = nlohmann::json::array();
    for (const auto &g : probe.gpus) {
      gpus.push_back(build_gpu_json(g));
    }
    output_tree["gpus"] = std::move(gpus);
    output_tree["gpus_ok"] = probe.ok;
    output_tree["reason"] = probe.why;
    put_pair(probe.pair);
#elif defined(_WIN32)
    // §VR-WIN-DUAL（異色瞳 Windows M2）：Windows 的一卡一眼只在 runtime 路徑上（vr_windows_runtime_path != disabled）。
    // 關著時照樣顯示這一區，狀態是「做不到」並說明原因（win_runtime_disabled），不再整區藏起來
    const bool win_rt_allowed = config::vr.windows_runtime_path != ::vr::win_runtime::mode_e::disabled;
    output_tree["platform_supported"] = true;
    output_tree["win_runtime_disabled"] = !win_rt_allowed;
    nlohmann::json gpus = nlohmann::json::array();
    const platf::linux_vr::dual_gpu_probe_t probe = platf::linux_vr::probe_dual_gpu();
    for (const auto &g : probe.gpus) {
      gpus.push_back(build_gpu_json(g));
    }
    if (win_rt_allowed) {
      output_tree["gpus_ok"] = probe.ok;
      output_tree["reason"] = probe.why;
      put_pair(probe.pair);
    } else {
      output_tree["gpus_ok"] = false;
      output_tree["reason"] = "";
      put_pair({});
    }
    output_tree["gpus"] = std::move(gpus);
#else
    output_tree["platform_supported"] = false;
    output_tree["gpus"] = nlohmann::json::array();
    output_tree["gpus_ok"] = false;
    output_tree["reason"] = "";
    put_pair({});
#endif
    // §VR-COMPAT：相容性紀錄（取代 §VR-DUALGPU B5 的一卡一眼失敗紀錄，舊檔已移轉）。failures 照舊只列一卡一眼失敗過的
    // （給舊的網頁）；compat 列每一款有紀錄的遊戲：各步驟的失敗、最近可用的步驟、build、開場前的介面掃描
    nlohmann::json failures = nlohmann::json::array();
    nlohmann::json compat = nlohmann::json::array();
    for (const auto &[appid, r] : ::vr::compat::all_records(::vr::compat::store_path())) {
      const auto *p = ::vr::dualgpu::find(appid, ::vr::dualgpu::platform_e::both);
      const std::string name = !r.name.empty() ? r.name : p ? std::string(p->name) : std::string();
      if (const auto it = r.failed.find(::vr::compat::step_e::dual); it != r.failed.end()) {
        failures.push_back({{"appid", appid},
                            {"name", name},
                            {"reason", it->second.reason},
                            {"server_version", it->second.server_version},
                            {"time", it->second.time},
                            {"count", it->second.count}});
      }
      nlohmann::json failed = nlohmann::json::array();
      for (const auto &[s, f] : r.failed) {
        failed.push_back({{"step", ::vr::compat::step_name(s)}, {"reason", f.reason}, {"check", f.check}, {"server_version", f.server_version}, {"time", f.time}, {"count", f.count}});
      }
      const std::string current = ::vr::compat::cached_buildid(appid);
      compat.push_back({{"appid", appid},
                        {"name", name},
                        {"buildid", r.buildid},
                        {"current_buildid", current},
                        {"new_build", ::vr::compat::new_build(r, current)},
                        {"last_ok", r.last_ok ? ::vr::compat::step_name(*r.last_ok) : ""},
                        {"last_ok_time", r.last_ok_time},
                        {"failed", std::move(failed)},
                        {"scan_verdict", r.scan.verdict},
                        {"scan_detail", r.scan.detail}});
    }
    output_tree["failures"] = std::move(failures);
    output_tree["compat"] = std::move(compat);
    send_response(response, output_tree);
  }

  /**
   * @brief §VR-DUALGPU B5：清除一卡一眼的失敗紀錄（一筆或全部），之後那款遊戲下一場重新照條件判斷。
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * 本體：{"appid": 488310}（清一筆）或 {"appid": 0}／{}（全部）
   *
   * @api_examples{/api/vr-dualgpu/clear| POST| {"appid": 488310}}
   */
  void clearVrDualGpuFailures(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      const std::string body = ss.str();
      const nlohmann::json input_tree = body.empty() ? nlohmann::json::object() : nlohmann::json::parse(body);
      uint32_t appid = 0;
      if (input_tree.is_object() && input_tree.contains("appid")) {
        const auto &v = input_tree["appid"];
        if (v.is_number_unsigned()) {
          appid = v.get<uint32_t>();
        } else if (v.is_string()) {
          appid = (uint32_t) std::stoul(v.get<std::string>());
        } else if (!v.is_null()) {
          throw std::invalid_argument("appid must be a number");
        }
      }
      // §VR-COMPAT：清的是相容性紀錄（整款遊戲的紀錄；下一場從最好的那一步重新試）
      std::string err;
      const int n = ::vr::compat::clear_records(::vr::compat::store_path(), appid, &err);
      BOOST_LOG(info) << "[VIPLE-VR-COMPAT] web UI cleared " << (n < 0 ? 0 : n) << " compatibility record(s) for " << (appid ? std::to_string(appid) : std::string("all games"))
                      << (n < 0 ? " - write failed: " + err : std::string());
      nlohmann::json output_tree;
      output_tree["status"] = n >= 0;
      output_tree["cleared"] = n < 0 ? 0 : n;
      if (n < 0) {
        output_tree["error"] = err;
      }
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "ClearVrDualGpuFailures: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get ViGEmBus driver version and installation status.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/vigembus/status| GET| null}
   */
  void getViGEmBusStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;

#ifdef _WIN32
    std::string version_str;
    bool installed = false;
    bool version_compatible = false;

    // Check if ViGEmBus driver exists
    std::filesystem::path driver_path = std::filesystem::path(std::getenv("SystemRoot") ? std::getenv("SystemRoot") : "C:\\Windows") / "System32" / "drivers" / "ViGEmBus.sys";

    if (std::filesystem::exists(driver_path)) {
      installed = platf::getFileVersionInfo(driver_path, version_str);
      if (installed) {
        // Parse version string to check compatibility (>= 1.17.0.0)
        std::vector<std::string> version_parts;
        std::stringstream ss(version_str);
        std::string part;
        while (std::getline(ss, part, '.')) {
          version_parts.push_back(part);
        }

        if (version_parts.size() >= 2) {
          int major = std::stoi(version_parts[0]);
          int minor = std::stoi(version_parts[1]);
          version_compatible = (major > 1) || (major == 1 && minor >= 17);
        }
      }
    }

    output_tree["installed"] = installed;
    output_tree["version"] = version_str;
    output_tree["version_compatible"] = version_compatible;
    output_tree["packaged_version"] = VIGEMBUS_PACKAGED_VERSION;
#else
    output_tree["error"] = "ViGEmBus is only available on Windows";
    output_tree["installed"] = false;
    output_tree["version"] = "";
    output_tree["version_compatible"] = false;
    output_tree["packaged_version"] = "";
#endif

    send_response(response, output_tree);
  }

  /**
   * @brief §TS-UNATTENDED：首頁提醒用：Tailscale 在主機鎖定或登出時會不會斷線。唯讀。
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/tailscale/status| GET| null}
   */
  void getTailscaleStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["stops_when_locked"] = tailscale_path::stops_when_locked();
    send_response(response, output_tree);
  }

  /**
   * @brief Install ViGEmBus driver with elevated permissions.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/vigembus/install| POST| null}
   */
  void installViGEmBus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;

#ifdef _WIN32
    // Get the path to the vigembus installer
    const std::filesystem::path installer_path = platf::appdata().parent_path() / "scripts" / "vigembus_installer.exe";

    if (!std::filesystem::exists(installer_path)) {
      output_tree["status"] = false;
      output_tree["error"] = "ViGEmBus installer not found";
      send_response(response, output_tree);
      return;
    }

    // Run the installer with elevated permissions
    std::error_code ec;
    boost::filesystem::path working_dir = boost::filesystem::path(installer_path.string()).parent_path();
    boost::process::v1::environment env = boost::this_process::environment();

    // Run with elevated permissions, non-interactive
    // §REVIEW-1103：路徑加引號，避免未加引號路徑被 CreateProcess 依序嘗試（C:\Program.exe）
    const std::string install_cmd = std::format("\"{}\" /quiet", installer_path.string());
    auto child = platf::run_command(true, false, install_cmd, working_dir, env, nullptr, ec, nullptr);

    if (ec) {
      output_tree["status"] = false;
      output_tree["error"] = "Failed to start installer: " + utf_utils::errmsg(ec);
      send_response(response, output_tree);
      return;
    }

    // Wait for the installer to complete
    // LD-018：這裡佔著網頁介面唯一的 io 執行緒。原本 wait() 沒有期限，安裝程式卡住時 server 關不掉
    // （main 收尾 join confighttp 等到 10 秒被強制結束）。改成要停止或超過期限就不再等，安裝程式留著自己跑完。
    {
      const auto shutdown_event = mail::man->event<bool>(mail::shutdown);
      const auto deadline = std::chrono::steady_clock::now() + 5min;
      while (child.running(ec) && !ec) {
        const bool stopping = static_cast<bool>(shutdown_event->view(200ms));
        if (stopping || std::chrono::steady_clock::now() >= deadline) {
          BOOST_LOG(warning) << "ViGEmBus installer is still running; no longer waiting for it ("sv
                             << (stopping ? "server is stopping"sv : "5 minute limit"sv) << ')';
          child.detach();
          output_tree["status"] = false;
          output_tree["error"] = "The installer is still running";
          send_response(response, output_tree);
          return;
        }
      }
    }
    if (!ec) {
      child.wait(ec);
    }

    if (ec) {
      output_tree["status"] = false;
      output_tree["error"] = "Installer failed: " + utf_utils::errmsg(ec);
    } else {
      int exit_code = child.exit_code();
      output_tree["status"] = (exit_code == 0);
      output_tree["exit_code"] = exit_code;
      if (exit_code != 0) {
        output_tree["error"] = std::format("Installer exited with code {}", exit_code);
      }
    }
#else
    output_tree["status"] = false;
    output_tree["error"] = "ViGEmBus installation is only available on Windows";
#endif

    send_response(response, output_tree);
  }

  /**
   * @brief Checks whether a directory entry qualifies as an executable file.
   * @param entry The directory entry to check.
   * @param status The cached file status for the entry.
   * @return True if the file should be included in an executable-type listing.
   */
  bool is_browsable_executable([[maybe_unused]] const fs::directory_entry &entry, [[maybe_unused]] const fs::file_status &status) {
#ifdef _WIN32
    auto ext = entry.path().extension().string();
    boost::algorithm::to_lower(ext);
    return ext == ".exe" || ext == ".bat" || ext == ".cmd" || ext == ".com" || ext == ".ps1";
#else
    const auto perms = status.permissions();
    return (perms & fs::perms::owner_exec) != fs::perms::none ||
           (perms & fs::perms::group_exec) != fs::perms::none ||
           (perms & fs::perms::others_exec) != fs::perms::none;
#endif
  }

#ifdef _WIN32
  /**
   * @brief Builds a JSON array of available Windows drive letters.
   * @return JSON array of drive-letter entries.
   */
  nlohmann::json get_windows_drives() {
    nlohmann::json entries = nlohmann::json::array();
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
      if (drives & (1 << i)) {
        const auto drive_letter = static_cast<char>('A' + i);
        const auto drive_path = std::string(1, drive_letter) + ":\\";
        nlohmann::json entry;
        entry["name"] = drive_path;
        entry["type"] = "directory";
        entry["path"] = drive_path;
        entries.push_back(entry);
      }
    }
    return entries;
  }
#endif

  /**
   * @brief Lists, filters, and sorts the entries of a directory for the browse API.
   * @param dir_path The directory to list.
   * @param type_str Filter type: "directory", "executable", "file", or "any".
   * @return Sorted JSON array of entry objects with name/type/path fields.
   */
  nlohmann::json build_browse_entries(const fs::path &dir_path, const std::string &type_str) {
    nlohmann::json entries = nlohmann::json::array();

    std::error_code iter_ec;
    for (auto it = fs::directory_iterator(dir_path, fs::directory_options::skip_permission_denied, iter_ec);
         !iter_ec && it != fs::directory_iterator();
         it.increment(iter_ec)) {
      try {
        const auto status = it->status();
        const bool is_dir = fs::is_directory(status);

        if (const bool is_regular = fs::is_regular_file(status); !is_dir && !is_regular) {
          continue;
        }

        // Apply type filter (directories are always included for navigation)
        if (type_str == "directory" && !is_dir) {
          continue;
        }

        if (type_str == "executable" && !is_dir && !is_browsable_executable(*it, status)) {
          continue;
        }

        nlohmann::json file_entry;
        file_entry["name"] = it->path().filename().string();
        file_entry["path"] = it->path().string();
        file_entry["type"] = is_dir ? "directory" : "file";
        entries.push_back(file_entry);
      } catch (const fs::filesystem_error &e) {
        BOOST_LOG(debug) << "BrowseDirectory: skipping entry due to error: "sv << utf_utils::acp_to_utf8(e.what());
      }
    }

    if (iter_ec) {
      BOOST_LOG(debug) << "BrowseDirectory: directory iteration error: "sv << utf_utils::errmsg(iter_ec);
    }

    // Sort: directories first, then files; both case-insensitively alphabetical
    std::sort(entries.begin(), entries.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
      const bool a_dir = (a["type"] == "directory");
      if (const bool b_dir = (b["type"] == "directory"); a_dir != b_dir) {
        return a_dir && !b_dir;
      }
      auto a_name = a["name"].get<std::string>();
      auto b_name = b["name"].get<std::string>();
      boost::algorithm::to_lower(a_name);
      boost::algorithm::to_lower(b_name);
      return a_name < b_name;
    });

    return entries;
  }

  /**
   * @brief Browse the server filesystem.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @note On Windows, an empty or root path returns the list of available drive letters.
   * @note On non-Windows, an empty path defaults to the filesystem root ("/").
   *
   * @api_examples{/api/browse?path=/home/user&type=directory| GET| null}
   */
  void browseDirectory(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    try {
      const auto query_params = request->parse_query_string();

      std::string path_str;
      if (const auto path_it = query_params.find("path"); path_it != query_params.end()) {
        path_str = path_it->second;
      }

      std::string type_str = "any";
      if (const auto type_it = query_params.find("type"); type_it != query_params.end() && !type_it->second.empty()) {
        type_str = type_it->second;
      }

      nlohmann::json output_tree;

#ifdef _WIN32
      // §REVIEW-1204 U082#2：服務（SYSTEM）去連 UNC 路徑會送出機器帳號、也會卡住網頁執行緒，這裡只瀏覽本機磁碟
      if (path_str.size() >= 2 && (path_str[0] == '/' || path_str[0] == '\\') && (path_str[1] == '/' || path_str[1] == '\\')) {
        bad_request(response, request, "Network paths are not supported here");
        return;
      }
      // On Windows with an empty or root path, return the list of available drive letters
      if (path_str.empty() || path_str == "/" || path_str == "\\") {
        output_tree["path"] = "";
        output_tree["parent"] = "";
        output_tree["entries"] = get_windows_drives();
        send_response(response, output_tree);
        return;
      }
#else
      // On non-Windows, default an empty path to the filesystem root
      if (path_str.empty()) {
        path_str = "/";
      }
#endif

      // Normalize the path
      fs::path dir_path = fs::weakly_canonical(fs::path(path_str));

      // If the path points to a file, use its parent directory
      std::error_code ec;
      if (fs::is_regular_file(dir_path, ec)) {
        dir_path = dir_path.parent_path();
      }

      // If the path doesn't exist, try the parent
      if (!fs::exists(dir_path, ec)) {
        dir_path = dir_path.parent_path();
      }

      if (!fs::is_directory(dir_path, ec)) {
        bad_request(response, request, "Path is not a directory");
        return;
      }

      output_tree["path"] = dir_path.string();

      // Determine the parent path for the "Up" navigation
      const fs::path parent = dir_path.parent_path();
#ifdef _WIN32
      // At a drive root (e.g., C:\) the parent equals itself; signal the drive list with an empty string
      output_tree["parent"] = (parent == dir_path) ? "" : parent.string();
#else
      output_tree["parent"] = parent.string();
#endif

      output_tree["entries"] = build_browse_entries(dir_path, type_str);
      send_response(response, output_tree);
    } catch (const fs::filesystem_error &e) {
      const auto msg = utf_utils::acp_to_utf8(e.what());
      BOOST_LOG(warning) << "BrowseDirectory: "sv << msg;
      bad_request(response, request, msg);
    }
  }

  void start() {
    platf::set_thread_name("confighttp");
    const auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    const auto port_https = net::map_port(PORT_HTTPS);
    const auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    net::exclusive_server_t<https_server_t> server {config::nvhttp.cert, config::nvhttp.pkey};

    // Helper to create page handler lambdas without repeating the signature
    auto page_handler = [](const char *file, bool require_auth = true, bool redirect_if_username = false) {
      return [file, require_auth, redirect_if_username](const resp_https_t &response, const req_https_t &request) {
        getPage(response, request, file, require_auth, redirect_if_username);
      };
    };

    // Default resource handlers
    const https_handler_t bad_request_handler = [](const resp_https_t &response, const req_https_t &request) {
      bad_request(response, request);
    };
    const https_handler_t not_found_handler = [](const resp_https_t &response, const req_https_t &request) {
      not_found(response, request);
    };

    // error by default
    server.default_resource["DELETE"] = bad_request_handler;
    server.default_resource["PATCH"] = bad_request_handler;
    server.default_resource["POST"] = bad_request_handler;
    server.default_resource["PUT"] = bad_request_handler;
    server.default_resource["GET"] = not_found_handler;

    // web pages
    server.resource["^/$"]["GET"] = page_handler("index.html");
    server.resource["^/apps/?$"]["GET"] = page_handler("apps.html");
    server.resource["^/clients/?$"]["GET"] = page_handler("clients.html");
    server.resource["^/config/?$"]["GET"] = page_handler("config.html");
    server.resource["^/password/?$"]["GET"] = page_handler("password.html");
    server.resource["^/pin/?$"]["GET"] = page_handler("pin.html");
    server.resource["^/troubleshooting/?$"]["GET"] = page_handler("troubleshooting.html");
    server.resource["^/welcome/?$"]["GET"] = page_handler("welcome.html", false, true);

    // rest api
    server.resource["^/api/browse$"]["GET"] = browseDirectory;
    server.resource["^/api/apps$"]["GET"] = getApps;
    server.resource["^/api/apps$"]["POST"] = saveApp;
    server.resource["^/api/apps/([0-9]+)$"]["DELETE"] = deleteApp;
    server.resource["^/api/apps/close$"]["POST"] = closeApp;
    server.resource["^/api/clients/list$"]["GET"] = getClients;
    server.resource["^/api/clients/unpair$"]["POST"] = unpair;
    server.resource["^/api/clients/unpair-all$"]["POST"] = unpairAll;
    server.resource["^/api/clients/update$"]["POST"] = updateClient;
    // VipleStream §M.1 — multi-user dashboard endpoints.
    server.resource["^/api/current-session$"]["GET"] = getCurrentSession;
    server.resource["^/api/force-cancel$"]["POST"] = forceCancelSession;
    server.resource["^/api/config$"]["GET"] = getConfig;
    server.resource["^/api/config$"]["POST"] = saveConfig;
    server.resource["^/api/configLocale$"]["GET"] = getLocale;
    server.resource["^/api/covers/([0-9]+)$"]["GET"] = getCover;
    server.resource["^/api/covers/upload$"]["POST"] = uploadCover;
    server.resource["^/api/csrf-token$"]["GET"] = getCSRFToken;
    server.resource["^/api/password$"]["POST"] = savePassword;
    server.resource["^/api/pin$"]["POST"] = savePin;
    server.resource["^/api/logs$"]["GET"] = getLogs;
    server.resource["^/api/logs/upload$"]["POST"] = uploadLogs;
    server.resource["^/api/logs/upload-status$"]["GET"] = getLogUploadStatus;
    server.resource["^/api/logs/upload-consent$"]["POST"] = setLogUploadConsent;
    server.resource["^/api/report-info$"]["GET"] = getReportInfo;
    server.resource["^/api/browser$"]["GET"] = getBrowserStream;  // §BROWSER
    server.resource["^/api/browser/enable$"]["POST"] = setBrowserStreamEnabled;
    server.resource["^/api/browser/code$"]["POST"] = createBrowserPairCode;
    server.resource["^/api/browser/revoke$"]["POST"] = revokeBrowserDevice;
    server.resource["^/api/browser/otp/setup$"]["POST"] = setupBrowserOtp;
    server.resource["^/api/browser/otp/confirm$"]["POST"] = confirmBrowserOtp;
    server.resource["^/api/browser/otp/cancel$"]["POST"] = cancelBrowserOtp;
    server.resource["^/api/browser/otp/disable$"]["POST"] = disableBrowserOtp;
    server.resource["^/api/browser/otp/reopen$"]["POST"] = reopenBrowserOtp;
    server.resource["^/api/reset-display-device-persistence$"]["POST"] = resetDisplayDevicePersistence;
    server.resource["^/api/restart$"]["POST"] = restart;
    server.resource["^/api/net-interfaces$"]["GET"] = getNetInterfaces;  // §ML-LINUX
    server.resource["^/api/vr-dualgpu$"]["GET"] = getVrDualGpu;  // §VR-DUALGPU
    server.resource["^/api/vr-dualgpu/clear$"]["POST"] = clearVrDualGpuFailures;  // §VR-DUALGPU B5
    server.resource["^/api/vr-compat$"]["GET"] = getVrDualGpu;  // §VR-COMPAT：同一份（compat 欄位）
    server.resource["^/api/vr-compat/clear$"]["POST"] = clearVrDualGpuFailures;  // §VR-COMPAT：清相容性紀錄
    server.resource["^/api/tailscale/status$"]["GET"] = getTailscaleStatus;  // §TS-UNATTENDED
    server.resource["^/api/vigembus/status$"]["GET"] = getViGEmBusStatus;
    server.resource["^/api/vigembus/install$"]["POST"] = installViGEmBus;

    // §XFER-PICK：/transfer 網頁與 listing／pull／progress-proxy 路由已移除（見上方 xfer 區塊的說明）

    // static/dynamic resources
    server.resource["^/images/sunshine.ico$"]["GET"] = getFaviconImage;
    server.resource["^/images/logo-sunshine-45.png$"]["GET"] = getSunshineLogoImage;
    server.resource["^/assets\\/.+$"]["GET"] = getAsset;

    // §REVIEW-1204：請求本體在驗登入之前就整段讀進記憶體，原本沒有上限；最大的正常請求是封面上傳（約 14 MB）。
    server.config.max_request_streambuf_size = 32 * 1024 * 1024;
    server.config.address = net::get_bind_address(address_family);
    server.config.port = port_https;
    // §HTTP-LIMIT：連線數上限（握手前就檢查；瀏覽器每個來源約開 6 條，多開幾個分頁也夠）；
    // 收本體最多 120 秒（之後的 handler 仍是 timeout_content）；讀本體之前先做來源範圍檢查，
    // 範圍外的連線不會被讀本體。只有封面上傳需要大本體（base64 上限約 14 MB，見 uploadCover），其他上限 1 MB。
    server.config.max_connections = http::k_max_connections;
    server.config.max_connections_per_address = 32;
    server.config.timeout_body = 120;
    server.on_connection_limit = [](const std::string &address, bool per_address) {
      http::log_connection_limit("confighttp", address, per_address);
    };
    server.check_content = [](const req_https_t &request, unsigned long long content_length) {
      const auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      if (net::from_address(address) > http::origin_web_ui_allowed) {
        return SimpleWeb::StatusCode::client_error_forbidden;
      }
      constexpr unsigned long long k_cover_body_max = 16ULL * 1024 * 1024;
      constexpr unsigned long long k_body_max = 1024 * 1024;
      const auto limit = request->path == "/api/covers/upload" ? k_cover_body_max : k_body_max;
      return content_length <= limit ? SimpleWeb::StatusCode::unknown : SimpleWeb::StatusCode::client_error_payload_too_large;
    };
    // §REVIEW-1204：處理常式丟出沒接住的例外，原本整個行程結束；現在記下來繼續服務。
    server.on_exception = [](const char *what) {
      BOOST_LOG(error) << "[VIPLE-HTTP] config UI request handler threw: "sv << what;
    };

    auto accept_and_run = [&](auto *server) {
      try {
        platf::set_thread_name("confighttp::tcp");
        server->start_exclusive([&]() {
          return shutdown_event->peek();
        }, [](const unsigned short port) {
          BOOST_LOG(info) << "Configuration UI available at [https://localhost:"sv << port << "]";
        });
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start Configuration HTTPS server on port ["sv << port_https << "]: "sv << utf_utils::acp_to_utf8(err.what());
        shutdown_event->raise(true);
        return;
      }
    };
    http_busy::track_handlers(server, busy_slot::confighttp);  // §SHUTDOWN-BUSY（LD-018）
    std::thread tcp {accept_and_run, &server};

    // Wait for any event
    shutdown_event->view();

    // LD-018：與 nvhttp、rtsp 平行收尾，各自記進度
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] confighttp: stopping server"sv;
    server.stop();

    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] confighttp: joining"sv;
    tcp.join();
    // 這一行之後只剩 server 物件的解構（handler_runner->stop() 會等執行中的處理常式）
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] confighttp: thread joined"sv;
  }
}  // namespace confighttp
