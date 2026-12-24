/**
 * @file src/httpcommon.h
 * @brief Declarations for common HTTP.
 */
#pragma once

// standard includes
#include <atomic>
#include <string>
#include <string_view>

// lib includes
#include <curl/curl.h>

// local includes
#include "network.h"
#include "thread_safe.h"

namespace http {

  int init();
  int create_creds(const std::string &pkey, const std::string &cert);
  int save_user_creds(
    const std::string &file,
    const std::string &username,
    const std::string &password,
    bool run_our_mouth = false
  );

  int reload_user_creds(const std::string &file);

  /**
   * @brief §WEB-PW-SCRYPT：把剛驗證成功的舊格式密碼就地改存新格式。
   * 檔案裡的帳號與雜湊要跟 verified_username／verified_stored 相同才寫（server 執行中檔案被 --creds 改過就跳過）。
   * @return 0 已升級；1 檔案已變更、沒寫；-1 失敗（舊格式照樣有效）。
   */
  int upgrade_user_password(const std::string &file, const std::string &verified_username, const std::string &verified_stored, const std::string &password);
  bool user_creds_exist(const std::string &file);

  /// 是不是有效的 JSON 物件（state_file 判斷狀態檔有沒有壞掉用）
  bool is_json(const std::string &text);

  /**
   * @brief 實際連結的程式庫版本（libcurl 與它用的 OpenSSL），啟動時印進 log。
   */
  std::string library_versions();
  bool download_file(const std::string &url, const std::string &file, long ssl_version = CURL_SSLVERSION_TLSv1_2);
  std::string url_escape(const std::string &url);
  std::string url_get_host(const std::string &url);

  /// §REVIEW-1127 web_sec #17：寫 debug log 時要遮罩的標頭（不分大小寫：Authorization、Cookie、X-CSRF-Token…）。
  bool is_sensitive_header(std::string_view name);

  /**
   * @brief §REVIEW-1127 web_sec #7：relay 代理打本機 HTTP 時帶的行程內隨機 token（`X-Viple-Relay` 標頭）。
   * 第一次呼叫時產生，行程結束前不變；只在同一個行程內傳遞，不寫檔、不進 log。
   */
  const std::string &local_proxy_token();

  /// 請求帶的 `X-Viple-Relay` 值是否等於 local_proxy_token()（常數時間比較）。
  bool local_proxy_token_matches(std::string_view provided);

  /// nvhttp 的 HTTP 埠已經獨占綁好、開始接受連線。之前不可以把 token 送過去：先占住這個埠的別支程式會收到
  inline std::atomic<bool> local_http_listening {false};

  /**
   * @brief §HTTP-LIMIT：三個 HTTP(S) 伺服器共用的連線上限（Simple-Web-Server 的 max_connections／max_connections_per_address）。
   * 一般 client 同時只開幾條（輪詢 serverinfo、配對、串流前的 launch），瀏覽器每個來源約 6 條；超過的新連線在讀任何資料前就關掉。
   */
  inline constexpr std::size_t k_max_connections = 64;
  inline constexpr std::size_t k_max_connections_per_address = 16;

  /// §HTTP-LIMIT：連線因為超過上限被關掉時記一行 log（每個伺服器最多每 10 秒一行，附上這段期間被關掉的數量）。
  void log_connection_limit(const char *server, const std::string &address, bool per_address);

  /// 只給 nvhttp 執行緒（與它之後才建立的 HTTP 執行緒）直接讀；寫入一律走 set_unique_id()。
  extern std::string unique_id;

  /// §REVIEW-1213 U092#4：寫 unique_id 並同時發布一份帶鎖的複本，給與 nvhttp 啟動並行的執行緒（relay）讀。
  void set_unique_id(std::string id);

  /// §REVIEW-1213 U092#4：別的執行緒讀 unique_id 用這個（鎖內複製）；還沒載入時回空字串。
  std::string published_unique_id();

  extern net::net_e origin_web_ui_allowed;

}  // namespace http
