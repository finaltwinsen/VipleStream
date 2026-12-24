/**
 * @file src/httpcommon.cpp
 * @brief Definitions for common HTTP.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <curl/curl.h>
#include <openssl/crypto.h>
#include <Simple-Web-Server/server_http.hpp>
#include <Simple-Web-Server/server_https.hpp>

// platform includes
#ifndef _WIN32
  #include <fcntl.h>
  #include <unistd.h>
#endif

// local includes
#include "config.h"
#include "crypto.h"
#include "file_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#ifdef _WIN32
  #include "platform/windows/config_acl.h"
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif
#include "process.h"
#include "published_value.h"
#include "rtsp.h"
#include "src/utf_utils.h"
#include "state_file.h"
#include "utility.h"
#include "uuid.h"
#include "web_password.h"

namespace http {
  using namespace std::literals;
  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  std::string unique_id;
  net::net_e origin_web_ui_allowed;

  namespace {
    // §REVIEW-1213 U092#4：relay 執行緒與 nvhttp 的 load_state() 並行，不能直接讀 unique_id。
    util::published_value_t<std::string> s_published_unique_id;
  }  // namespace

  void set_unique_id(std::string id) {
    unique_id = id;
    s_published_unique_id.set(std::move(id));
  }

  std::string published_unique_id() {
    return s_published_unique_id.get();
  }

  int init() {
    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];
    origin_web_ui_allowed = net::from_enum_string(config::nvhttp.origin_web_ui_allowed);

    if (clean_slate) {
      set_unique_id(uuid_util::uuid_t::generate().string());
      auto dir = std::filesystem::temp_directory_path() / "Sunshine"sv;
      config::nvhttp.cert = (dir / ("cert-"s + unique_id)).string();
      config::nvhttp.pkey = (dir / ("pkey-"s + unique_id)).string();
    }

    if ((!fs::exists(config::nvhttp.pkey) || !fs::exists(config::nvhttp.cert)) &&
        create_creds(config::nvhttp.pkey, config::nvhttp.cert)) {
      return -1;
    }
    if (!user_creds_exist(config::sunshine.credentials_file)) {
      BOOST_LOG(info) << "Open the Web UI to set your new username and password and getting started";
    } else if (reload_user_creds(config::sunshine.credentials_file)) {
      return -1;
    }
    return 0;
  }

  bool is_json(const std::string &text) {
    pt::ptree tree;
    std::istringstream in(text);
    try {
      pt::read_json(in, tree);
    } catch (const std::exception &) {
      return false;
    }
    // 最上層一定要是物件：null、0、"x" 也解析得過，但 write_json 寫不回去，等於永遠存不了檔
    const auto first = text.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    return first != std::string::npos && text[first] == '{';
  }

  // §STATE-FILE（2026-12-04）：帳密和配對清單是同一個檔，讀寫都走 state_file（主檔壞了用 .bak，寫入是原子的）。
  // 原本讀不懂舊檔就放棄寫入，改密碼會永遠失敗；帳密讀不到時 Web UI 還會退回「第一次設定」。
  int save_user_creds(const std::string &file, const std::string &username, const std::string &password, bool run_our_mouth) {
    // §WEB-PW-SCRYPT：一律寫新格式（scrypt）。KDF 約一兩百毫秒，在拿檔案鎖之前算好，不讓配對存檔等它。
    auto hashed = web_password::make_hash(password);
    if (hashed.empty()) {
      BOOST_LOG(error) << "[VIPLE-AUTH] could not hash the new Web UI password (random source or KDF failed); credentials not saved"sv;
      return -1;
    }
    std::lock_guard<std::mutex> io(state_file::rmw_mutex());
    pt::ptree outputTree;

    const auto loaded = state_file::load(file, is_json);
    if (loaded.unreadable) {
      BOOST_LOG(error) << "[VIPLE-STATE] the credentials file exists but cannot be read (permissions, or locked by another program); not overwriting it"sv;
      return -1;
    }
    if (loaded.from != state_file::source_e::none) {
      std::istringstream in(loaded.text);
      pt::read_json(in, outputTree);
      if (loaded.from == state_file::source_e::backup) {
        BOOST_LOG(warning) << "[VIPLE-STATE] the credentials file was damaged; continuing from its backup copy"sv;
      }
    } else if (loaded.existed) {
      BOOST_LOG(error) << "[VIPLE-STATE] the credentials file is damaged and has no usable backup; writing a new one"sv;
    }

    // §WEB-PW-SCRYPT："salt" 照樣寫一個隨機值、新格式不使用：降版到舊 server 時，舊版要三個欄位都在才認得
    // 「已設定帳密」，認得之後拿 SHA-256 的十六進位比 "$scrypt$…" 永遠不符，只會登入失敗、不會退回首次設定。
    auto salt = crypto::rand_alphabet(16);
    outputTree.put("username", username);
    outputTree.put("salt", salt);
    outputTree.put("password", hashed);
    std::ostringstream text;
    std::string why;
    try {
      pt::write_json(text, outputTree);
      if (!state_file::store(file, text.str(), is_json, why)) {
        throw std::runtime_error(why);
      }
    } catch (std::exception &e) {
      BOOST_LOG(error) << "error writing to the credentials file, perhaps try this again as an administrator? Details: "sv << e.what();
      return -1;
    }
    if (!why.empty()) {
      BOOST_LOG(warning) << "[VIPLE-STATE] "sv << why;
    }

    BOOST_LOG(info) << "New credentials have been created"sv;
    return 0;
  }

  // §WEB-PW-SCRYPT：舊格式（加鹽 SHA-256）或較弱參數驗證成功時，就地改存新格式。
  // 在檔案鎖裡重讀一次，檔案裡的帳號與雜湊要跟這次驗證用的值一模一樣才寫：server 執行中有人用 --creds 改過檔案時，
  // 記憶體裡還是舊帳密，這時寫回會把新設定的密碼蓋掉。KDF 在拿鎖之前算好，不讓配對存檔等這一兩百毫秒。
  int upgrade_user_password(const std::string &file, const std::string &verified_username, const std::string &verified_stored, const std::string &password) {
    auto hashed = web_password::make_hash(password);
    if (hashed.empty()) {
      BOOST_LOG(warning) << "[VIPLE-AUTH] password format upgrade skipped: hashing failed"sv;
      return -1;
    }
    std::lock_guard<std::mutex> io(state_file::rmw_mutex());
    const auto loaded = state_file::load(file, is_json);
    if (loaded.from != state_file::source_e::main) {
      // 主檔讀不到或只剩備份時不動它；登入照常，下次登入再試
      BOOST_LOG(warning) << "[VIPLE-AUTH] password format upgrade skipped: the credentials file is not readable as-is"sv;
      return -1;
    }
    pt::ptree tree;
    try {
      std::istringstream in(loaded.text);
      pt::read_json(in, tree);
      if (tree.get<std::string>("username") != verified_username || tree.get<std::string>("password") != verified_stored) {
        BOOST_LOG(info) << "[VIPLE-AUTH] password format upgrade skipped: the credentials file changed since it was loaded"sv;
        return 1;
      }
      tree.put("password", hashed);
      std::ostringstream text;
      pt::write_json(text, tree);
      std::string why;
      if (!state_file::store(file, text.str(), is_json, why)) {
        throw std::runtime_error(why);
      }
      if (!why.empty()) {
        BOOST_LOG(warning) << "[VIPLE-STATE] "sv << why;
      }
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-AUTH] password format upgrade failed, the old format stays valid: "sv << e.what();
      return -1;
    }
    // 檔案已經是新格式；記憶體跟著換（salt 不變，新格式不使用它）
    config::sunshine.password = std::move(hashed);
    BOOST_LOG(info) << "[VIPLE-AUTH] stored Web UI password upgraded to scrypt"sv;
    return 0;
  }

  bool user_creds_exist(const std::string &file) {
    std::lock_guard<std::mutex> io(state_file::rmw_mutex());
    const auto loaded = state_file::load(file, is_json);
    if (loaded.from == state_file::source_e::none) {
      if (loaded.existed) {
        BOOST_LOG(error) << "[VIPLE-STATE] validating user credentials: the file "sv << (loaded.unreadable ? "cannot be read (permissions, or locked by another program)"sv : "is damaged and has no usable backup"sv);
      }
      return false;
    }

    pt::ptree inputTree;
    std::istringstream in(loaded.text);
    pt::read_json(in, inputTree);
    return inputTree.find("username") != inputTree.not_found() &&
           inputTree.find("password") != inputTree.not_found() &&
           inputTree.find("salt") != inputTree.not_found();
  }

  int reload_user_creds(const std::string &file) {
    std::lock_guard<std::mutex> io(state_file::rmw_mutex());
    const auto loaded = state_file::load(file, is_json);
    if (loaded.from == state_file::source_e::none) {
      BOOST_LOG(error) << "loading user credentials: the file is missing, damaged or cannot be read"sv;
      return -1;
    }
    // 帳密放在另一個檔（credentials_file）時也要有備份；和配對清單同一個檔時內容相同，什麼都不做
    if (std::string why; loaded.from == state_file::source_e::main && !state_file::ensure_backup(file, loaded.text, is_json, why)) {
      BOOST_LOG(warning) << "[VIPLE-STATE] "sv << why;
    }
    pt::ptree inputTree;
    try {
      std::istringstream in(loaded.text);
      pt::read_json(in, inputTree);
      // §REVIEW-1215 R003：先讀進區域變數，三個欄位都成功才一起換掉全域帳密；
      // 任何一個缺失或型別不對時，原本的 username/password/salt 維持整組舊值。
      // §REVIEW-1219：不修——config::sunshine 的 username／password／salt 沒有資料競爭，不必另外加鎖或快照。
      // (1) 寫入只有這裡與 upgrade_user_password，都在 state_file::rmw_mutex() 內；
      // (2) confighttp io 執行緒以外，只有 nvhttp::save_state() 會讀（狀態檔壞掉要重建時），它不論從哪條執行緒進來都持有同一把鎖；
      // (3) 其餘讀取全在 confighttp 唯一的 io 執行緒上（thread_pool_size 預設 1），啟動時那次寫入早於所有執行緒。
      // 前提：confighttp 的 thread_pool_size 改成大於 1、或有新的執行緒要讀這三個欄位時，要改成鎖內取複本
      // （比照 published_value.h，複本要含 salt：confighttp.cpp 的 verify_stored_creds 直接讀 config::sunshine.salt），不可直接讀。
      auto username = inputTree.get<std::string>("username");
      auto password = inputTree.get<std::string>("password");
      auto salt = inputTree.get<std::string>("salt");
      config::sunshine.username = std::move(username);
      config::sunshine.password = std::move(password);
      config::sunshine.salt = std::move(salt);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "loading user credentials: "sv << e.what();
      return -1;
    }
    return 0;
  }

  namespace {
    /**
     * §REVIEW-1224 S4-2：私鑰寫入之前先以收緊的權限建一個空檔，後面的截斷式寫入會保留它的權限。
     * 結果不檢查：金鑰與憑證只缺一個時也會走 create_creds()，檔案可能已經存在，pkey 也可以設在設定目錄以外；
     * 建不出來就照原流程寫，不可以讓主機起不來。
     */
    void reserve_private_file(const fs::path &file) {
#ifdef _WIN32
      platf::config_acl::precreate_secret_file(file);
#else
      if (const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600); fd >= 0) {
        ::close(fd);
      }
#endif
    }
  }  // namespace

  int create_creds(const std::string &pkey, const std::string &cert) {
    fs::path pkey_path = pkey;
    fs::path cert_path = cert;

    auto creds = crypto::gen_creds("Sunshine Gamestream Host"sv, 2048);

    auto pkey_dir = pkey_path;
    auto cert_dir = cert_path;
    pkey_dir.remove_filename();
    cert_dir.remove_filename();

    std::error_code err_code {};
    fs::create_directories(pkey_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << pkey_dir << "] :"sv << utf_utils::errmsg(err_code);
      return -1;
    }

    fs::create_directories(cert_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << cert_dir << "] :"sv << utf_utils::errmsg(err_code);
      return -1;
    }

    reserve_private_file(pkey_path);
    if (file_handler::write_file(pkey.c_str(), creds.pkey)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.pkey << ']';
      return -1;
    }

    if (file_handler::write_file(cert.c_str(), creds.x509)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.cert << ']';
      return -1;
    }

    fs::permissions(pkey_path, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.pkey << "] :"sv << utf_utils::errmsg(err_code);
      return -1;
    }

    fs::permissions(cert_path, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.cert << "] :"sv << utf_utils::errmsg(err_code);
      return -1;
    }

    return 0;
  }

  std::string library_versions() {
    return curl_version();
  }

  bool download_file(const std::string &url, const std::string &file, long ssl_version) {
    // sonar complains about weak ssl and tls versions; however sonar cannot detect the fix
    CURL *curl = curl_easy_init();  // NOSONAR
    if (!curl) {
      BOOST_LOG(error) << "Couldn't create CURL instance";
      return false;
    }

    if (std::string file_dir = file_handler::get_parent_directory(file); !file_handler::make_directory(file_dir)) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << file_dir << ']';
      curl_easy_cleanup(curl);
      return false;
    }

#ifdef _WIN32
    // VipleStream：路徑可能含非 ASCII（使用者名稱），走寬字元開檔
    FILE *fp = _wfopen(std::filesystem::path(file).c_str(), L"wb");
#else
    FILE *fp = fopen(file.c_str(), "wb");
#endif
    if (!fp) {
      BOOST_LOG(error) << "Couldn't open ["sv << file << ']';
      curl_easy_cleanup(curl);
      return false;
    }

    curl_easy_setopt(curl, CURLOPT_SSLVERSION, ssl_version);  // NOSONAR
#ifdef _WIN32
    // VipleStream §SELF-UPDATE 順手修：MSYS2 curl（OpenSSL 後端）部署後沒有 CA bundle，
    // 封面下載一律 curl 77；改用 Windows 憑證存放區。
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, (long) CURLSSLOPT_NATIVE_CA);
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
    platf::apply_portable_ca_info(curl);
#endif
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);  // §REVIEW-1223 U1（上游 Sunshine 10383ad0）：4xx／5xx 不是下載成功
    // §REVIEW-1127 web_sec #8(c)：confighttp 只有一條 io 執行緒，下載卡住會讓整個網頁介面不回應。
    // 封面圖只有幾百 KB，30 秒足夠；協定限制（只收 https）放在呼叫端，單元測試仍用本機 http。
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    // LD-018：下載期間要停止 server 時馬上放棄，不讓收尾等滿 30 秒（10 秒就會被強制結束）
    const auto shutdown_event = mail::man ? mail::man->event<bool>(mail::shutdown) : nullptr;
    if (shutdown_event) {
      using shutdown_event_t = std::remove_reference_t<decltype(*shutdown_event)>;
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFODATA, static_cast<void *>(shutdown_event.get()));
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, +[](void *event, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
        return static_cast<shutdown_event_t *>(event)->peek() ? 1 : 0;
      });
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fwrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);

    CURLcode result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
      BOOST_LOG(error) << "Couldn't download ["sv << url << ", code:" << result << ']';
    }

    curl_easy_cleanup(curl);
    fclose(fp);
    return result == CURLE_OK;
  }

  std::string url_escape(const std::string &url) {
    char *string = curl_easy_escape(nullptr, url.c_str(), static_cast<int>(url.length()));
    std::string result(string);
    curl_free(string);
    return result;
  }

  std::string url_get_host(const std::string &url) {
    // §REVIEW-1213 U029#1：curl_url_set 的第四個參數是 CURLU_* 旗標，以前誤傳 URL 長度，長度的位元
    // 會打開 CURLU_DISALLOW_USER、CURLU_URLDECODE 等選項，使這裡切出的主機和 download_file 實際連線的
    // 不是同一套規則（封面網址的主機允許清單靠這支）。改傳 0（預設解析），並檢查每一步的失敗。
    CURLU *curlu = curl_url();
    if (curlu == nullptr) {
      return "";
    }
    if (curl_url_set(curlu, CURLUPART_URL, url.c_str(), 0) != CURLUE_OK) {
      curl_url_cleanup(curlu);
      return "";
    }
    char *host = nullptr;
    if (curl_url_get(curlu, CURLUPART_HOST, &host, 0) != CURLUE_OK || host == nullptr) {
      curl_url_cleanup(curlu);
      return "";
    }
    std::string result(host);
    curl_free(host);
    curl_url_cleanup(curlu);
    return result;
  }

  bool is_sensitive_header(std::string_view name) {
    // §REVIEW-1127 web_sec #17：HTTP 標頭名稱不分大小寫，原本 confighttp 只比對大小寫完全相同的 "Authorization"。
    // X-Viple-Relay 是 relay 送本機請求時帶的行程內 token（§REVIEW-1127 web_sec #7），也不能進 log。
    // X-Viple-Browser 是瀏覽器閘道的（§BROWSER），同樣道理；X-Viple-Browser-Otp 是使用者打的 6 位數。
    for (const auto s : {"Authorization"sv, "Proxy-Authorization"sv, "Cookie"sv, "Set-Cookie"sv, "X-CSRF-Token"sv, "X-Viple-Relay"sv, "X-Viple-Browser"sv, "X-Viple-Browser-Otp"sv}) {
      if (boost::iequals(name, s)) {
        return true;
      }
    }
    return false;
  }

  const std::string &local_proxy_token() {
    // §REVIEW-1127 web_sec #7：函式內 static 的初始化是執行緒安全的（relay 執行緒與 nvhttp 執行緒都會呼叫）
    static const std::string token = crypto::rand_alphabet(32);
    return token;
  }

  void log_connection_limit(const char *server, const std::string &address, bool per_address) {
    // 被灌連線時不要讓 log 也跟著灌：每個伺服器每 10 秒最多一行
    static std::mutex mtx;
    static std::map<std::string, std::pair<std::chrono::steady_clock::time_point, std::uint64_t>> last;
    std::uint64_t dropped = 0;
    {
      std::lock_guard<std::mutex> lg(mtx);
      auto &entry = last[server];
      ++entry.second;
      const auto now = std::chrono::steady_clock::now();
      if (entry.first != std::chrono::steady_clock::time_point {} && now - entry.first < std::chrono::seconds(10)) {
        return;
      }
      entry.first = now;
      dropped = entry.second;
      entry.second = 0;
    }
    BOOST_LOG(warning) << "[VIPLE-HTTP-LIMIT] "sv << server << ": closed new connection from "sv << address
                       << (per_address ? " (too many connections from this address)"sv : " (too many connections in total)"sv)
                       << ", "sv << dropped << " closed since the last report"sv;
  }

  bool local_proxy_token_matches(std::string_view provided) {
    const auto &token = local_proxy_token();
    if (provided.size() != token.size()) {
      return false;
    }
    return CRYPTO_memcmp(provided.data(), token.data(), token.size()) == 0;
  }
}  // namespace http
