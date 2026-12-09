/**
 * @file src/relay_auth.h
 * @brief §RELAY-AUTH：經 relay 代理的 HTTP 請求要由已配對的 client 簽章。
 *
 * 直連時，/applist、/launch、/resume、/cancel 只給 TLS 用戶端憑證對得到已配對紀錄的連線；relay 代理的請求沒有 TLS 用戶端憑證，
 * 改成要求 client 用自己的配對私鑰對請求簽章，server 用配對清單裡的憑證驗證，授權條件與直連相同。
 *
 * 流程：
 *  1. client 經 relay 送一個沒有簽章的 /serverinfo；server 回精簡版，裡面帶一次性的 `VipleRelayNonce`。
 *  2. client 在要送的路徑後面加上三個參數（一定在最後、依這個順序）：
 *       viplerelay_nonce=<nonce>&viplerelay_cert=<自己憑證 DER 的 SHA-256，hex>&viplerelay_sig=<簽章，hex>
 *     簽的內容是 message()：固定前綴、server 的 uniqueid、nonce、以及加參數之前的完整路徑（含查詢字串）。
 *  3. relay 代理（relay.cpp）驗 nonce 與簽章，通過後去掉這三個參數、帶上 `X-Viple-Relay-Client: <配對裝置 uuid>` 轉給 nvhttp。
 *
 * nonce 由 server 自己的金鑰做 HMAC、內含 server 的單調時間，所以不需要記住發出去的 nonce，也不受 client 時鐘影響；
 * 用過的 nonce 在有效期內記住，同一個 nonce 只能用一次。
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

// lib includes
#include <openssl/x509.h>

namespace relay_auth {
  /// nvhttp 從這個標頭得知 relay 代理驗過的配對裝置 uuid（只在帶著行程內 relay token 時採信）。
  inline constexpr std::string_view kClientHeader = "X-Viple-Relay-Client";

  inline constexpr std::string_view kNonceParam = "viplerelay_nonce";
  inline constexpr std::string_view kCertParam = "viplerelay_cert";
  inline constexpr std::string_view kSigParam = "viplerelay_sig";

  /// nonce 的有效期（server 發出到 client 用掉）。client 拿到後立刻送出請求，兩分鐘足夠。
  inline constexpr std::chrono::seconds kNonceLifetime {120};

  /// 有效期內最多記住多少個用過的 nonce。只有通過簽章驗證的請求會佔位置。
  inline constexpr std::size_t kMaxUsedNonces = 1024;

  /// 簽章最多 1024 bytes（RSA 8192 位元）；憑證指紋固定 32 bytes。
  inline constexpr std::size_t kMaxSignatureBytes = 1024;

  /**
   * @brief 路徑尾端的簽章參數。
   * present：路徑裡有 viplerelay_nonce 參數；well_formed：三個參數都在、順序正確、在最尾端、hex 格式正確。
   */
  struct signed_path_t {
    bool present = false;
    bool well_formed = false;
    std::string target;  ///< 去掉三個參數後的路徑（＝client 簽的那一段）
    std::string nonce;
    std::string cert_fingerprint;  ///< 小寫 hex
    std::string signature;  ///< 二進位
  };

  signed_path_t split_signed_path(std::string_view path);

  /// client 與 server 都用這個組出要簽的內容。
  std::string message(std::string_view server_uuid, std::string_view nonce, std::string_view target);

  /// 憑證 DER 的 SHA-256（小寫 hex）；cert 是 nullptr 時回空字串。
  std::string cert_fingerprint(const X509 *cert);

  enum class nonce_check_e {
    ok,
    malformed,
    bad_mac,
    expired,
    replayed,
    full,
  };

  const char *to_string(nonce_check_e e);

  /**
   * @brief 發 nonce、檢查 nonce、記錄用過的 nonce。執行緒安全。
   */
  class nonce_book_t {
  public:
    using clock = std::chrono::steady_clock;

    explicit nonce_book_t(std::string key);

    std::string issue(clock::time_point now);

    /// 只檢查格式、HMAC、有效期與是否用過；不記錄。
    nonce_check_e check(std::string_view nonce, clock::time_point now);

    /// 簽章驗過之後呼叫：記成用過。check() 之後到這裡之間被別人用掉時回 replayed。
    nonce_check_e consume(std::string_view nonce, clock::time_point now);

  private:
    nonce_check_e check_locked(std::string_view nonce, clock::time_point now);
    void purge_locked(clock::time_point now);

    std::string _key;
    std::mutex _mtx;
    std::map<std::string, clock::time_point, std::less<>> _used;  ///< nonce → 過期時間
  };

  /// 整個行程共用的一份（金鑰在第一次使用時隨機產生）。
  nonce_book_t &book();
}  // namespace relay_auth
