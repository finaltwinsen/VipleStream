/**
 * @file src/nvhttp.h
 * @brief Declarations for the nvhttp (GameStream) server.
 */
// macros
#pragma once

// standard includes
#include <chrono>
#include <optional>
#include <string>

// lib includes
#include <boost/property_tree/ptree.hpp>
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/server_https.hpp>

// local includes
#include "crypto.h"
#include "thread_safe.h"

/**
 * @brief Contains all the functions and variables related to the nvhttp (GameStream) server.
 */
namespace nvhttp {

  /**
   * @brief The protocol version.
   * @details The version of the GameStream protocol we are mocking.
   * @note The negative 4th number indicates to Moonlight that this is Sunshine.
   */
  constexpr auto VERSION = "7.1.431.-1";

  /**
   * @brief The GFE version we are replicating.
   */
  constexpr auto GFE_VERSION = "3.23.0.74";

  /**
   * @brief The HTTP port, as a difference from the config port.
   */
  constexpr auto PORT_HTTP = 0;

  /**
   * @brief The HTTPS port, as a difference from the config port.
   */
  constexpr auto PORT_HTTPS = -5;

  /**
   * @brief Start the nvhttp server.
   * @examples
   * nvhttp::start();
   * @examples_end
   */
  void start();

  /**
   * @brief §SERVERINFO-WARM：`/serverinfo` 只需要問一次顯示卡的兩件事（兩張卡能不能編 AV1、PyroWave 能不能用）先在背景問好，
   *        啟動後第一台連上來的 client 不必等。結果各自有快取；同時進來的 `/serverinfo` 照舊自己問或等它問完。
   */
  void warm_capability_checks();

  /**
   * @brief Setup the nvhttp server.
   * @param pkey
   * @param cert
   */
  void setup(const std::string &pkey, const std::string &cert);

  class SunshineHTTPS: public SimpleWeb::HTTPS {
  public:
    SunshineHTTPS(boost::asio::io_context &io_context, boost::asio::ssl::context &ctx):
        SimpleWeb::HTTPS(io_context, ctx) {
    }

    virtual ~SunshineHTTPS() {
      // Gracefully shutdown the TLS connection
      // VipleStream §VR-PLAYER：只送出自己的 close_notify、不等對方回。阻塞式的 shutdown 會在 recv 等對方的
      // close_notify，對方無聲消失時（頭盔 Wi-Fi 換基地台斷線，沒有 FIN 也沒有 RST）會永遠等下去；這個解構子跑在
      // HTTPS 伺服器唯一的 io 執行緒上，於是 47984 上所有請求都不再回應，要重啟服務（2026-10-20 本機實測）。
      SimpleWeb::error_code ec;
      lowest_layer().non_blocking(true, ec);
      shutdown(ec);
    }
  };

  enum class PAIR_PHASE {
    NONE,  ///< Sunshine is not in a pairing phase
    GETSERVERCERT,  ///< Sunshine is in the get server certificate phase
    CLIENTCHALLENGE,  ///< Sunshine is in the client challenge phase
    SERVERCHALLENGERESP,  ///< Sunshine is in the server challenge response phase
    CLIENTPAIRINGSECRET  ///< Sunshine is in the client pairing secret phase
  };

  struct pair_session_t {
    struct {
      std::string uniqueID = {};
      std::string cert = {};
      std::string name = {};
    } client;

    std::unique_ptr<crypto::aes_t> cipher_key = {};
    std::vector<uint8_t> clienthash = {};

    std::string serversecret = {};
    std::string serverchallenge = {};

    struct {
      util::Either<
        std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>,
        std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>>
        response;
      std::string salt = {};
    } async_insert_pin;

    /**
     * @brief used as a security measure to prevent out of order calls
     */
    PAIR_PHASE last_phase = PAIR_PHASE::NONE;

    /// §REVIEW-1111：這筆配對是什麼時候開始的（逾時清除、PIN 套用到最新的一筆）
    std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();

    /// §REVIEW-1127 web_sec #1：發起這筆配對的來源位址（每個 IP 的待配對上限用）
    std::string remote_addr = {};
  };

  /**
   * @brief removes the temporary pairing session
   * @param sess
   */
  void remove_session(const pair_session_t &sess);

  /**
   * @brief Pair, phase 1
   *
   * Moonlight will send a salt and client certificate, we'll also need the user provided pin.
   *
   * PIN and SALT will be used to derive a shared AES key that needs to be stored
   * in order to be used to decrypt_symmetric in the next phases.
   *
   * At this stage we only have to send back our public certificate.
   */
  void getservercert(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &pin);

  /**
   * @brief Pair, phase 2
   *
   * Using the AES key that we generated in phase 1 we have to decrypt the client challenge,
   *
   * We generate a SHA256 hash with the following:
   *  - Decrypted challenge
   *  - Server certificate signature
   *  - Server secret: a randomly generated secret
   *
   * The hash + server_challenge will then be AES encrypted and sent as the `challengeresponse` in the returned XML
   */
  void clientchallenge(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &challenge);

  /**
   * @brief Pair, phase 3
   *
   * Moonlight will send back a `serverchallengeresp`: an AES encrypted client hash,
   * we have to send back the `pairingsecret`:
   * using our private key we have to sign the certificate_signature + server_secret (generated in phase 2)
   */
  void serverchallengeresp(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &encrypted_response);

  /**
   * @brief Pair, phase 4 (final)
   *
   * We now have to use everything we exchanged before in order to verify and finally pair the clients
   *
   * We'll check the client_hash obtained at phase 3, it should contain the following:
   *   - The original server_challenge
   *   - The signature of the X509 client_cert
   *   - The unencrypted client_pairing_secret
   * We'll check that SHA256(server_challenge + client_public_cert_signature + client_secret) == client_hash
   *
   * Then using the client certificate public key we should be able to verify that
   * the client secret has been signed by Moonlight
   */
  void clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, boost::property_tree::ptree &tree, const std::string &client_pairing_secret);

  /**
   * @brief Compare the user supplied pin to the Moonlight pin.
   * @param pin The user supplied pin.
   * @param name The user supplied name.
   * @param error 失敗時填入給網頁看的原因（可為 nullptr）。§REVIEW-1127 web_sec N1
   * @return `true` if the pin is correct, `false` otherwise.
   * @examples
   * bool pin_status = nvhttp::pin("1234", "laptop");
   * @examples_end
   */
  bool pin(std::string pin, std::string name, std::string *error = nullptr);

  /// Result of changing a paired client.
  enum class client_change_e {
    not_found,  ///< There is no such client.
    not_saved,  ///< In effect now, but not written to disk: it is undone by a restart.
    saved  ///< In effect and written to disk.
  };

  /**
   * @brief Remove single client.
   * @param uuid The UUID of the client to remove.
   * @examples
   * nvhttp::unpair_client("4D7BB2DD-5704-A405-B41C-891A022932E1");
   * @examples_end
   */
  client_change_e unpair_client(std::string_view uuid);

  /**
   * @brief Enable or disable a client.
   * @param uuid The UUID of the client.
   * @param enabled Whether the client should be enabled.
   * @return Whether the client was found and the change was saved.
   */
  client_change_e set_client_enabled(std::string_view uuid, bool enabled);

  /**
   * @brief Grant or revoke admin privileges on a paired client.
   * Admin clients can take over or cancel sessions started by any other paired
   * device.  Used by the Web UI multi-user dashboard.
   * @param uuid The UUID of the client.
   * @param is_admin Whether the client should be admin.
   * @return Whether the client was found and the change was saved.
   */
  client_change_e set_client_admin(std::string_view uuid, bool is_admin);

  /**
   * @brief Whether a paired client is enabled.
   * @param uuid The UUID of the client.
   * @return The current state, or nullopt when there is no such client.
   */
  std::optional<bool> client_enabled(std::string_view uuid);

  /**
   * @brief §REVIEW-1224 S2-2：這台裝置現在可不可以用：還在配對清單裡，而且沒有停用。
   *
   * 直連的 HTTPS 請求、relay 代理的請求、場次啟動前都用這一條規則。瀏覽器閘道的固定身分不在配對清單裡，由呼叫端排除。
   * @param uuid 裝置的 uuid。
   */
  bool client_allowed(std::string_view uuid);

  /**
   * @brief §RELAY-AUTH：用配對清單驗證 relay 代理請求的簽章（說明見 relay_auth.h）。
   * @param cert_fingerprint client 宣告的憑證指紋（DER 的 SHA-256，小寫 hex）。
   * @param message relay_auth::message() 組出的簽章內容。
   * @param signature 簽章（二進位）。
   * @param reason 失敗時填原因（給 log 用），可為 nullptr。
   * @return 通過時回配對裝置的 uuid；找不到憑證、該憑證有任何一筆紀錄停用、或簽章不對時回空字串。
   */
  std::string relay_signature_uuid(std::string_view cert_fingerprint, std::string_view message, std::string_view signature, const char **reason);

  /**
   * @brief Get information about the currently running app, if any.
   * @return JSON describing the session — fields:
   *   - active:           bool, whether a session is currently active
   *   - owner_uuid:       string, paired-device uuid that launched the app
   *   - owner_name:       string, paired-device display name
   *   - app_id:           int, the app id from apps.json / Steam import
   *   - app_name:         string, app display name
   *   - app_source:       string, "steam" for auto-imported, "" for manual
   *   - started_at_s:     int64, seconds since unix epoch
   */
  nlohmann::json get_current_session();

  /**
   * @brief Force the currently running app to stop, regardless of ownership.
   * Used by the Web UI "Force Disconnect" button (admin-only path).
   * @return true if there was a session to cancel.
   */
  bool force_cancel_current_session();

  /**
   * @brief Get all paired clients.
   * @return The list of all paired clients.
   * @examples
   * nlohmann::json clients = nvhttp::get_all_clients();
   * @examples_end
   */
  nlohmann::json get_all_clients();

  /**
   * @brief Remove all paired clients.
   * @return `true` if the change was saved. Otherwise the devices are paired again after a restart.
   * @examples
   * nvhttp::erase_all_clients();
   * @examples_end
   */
  bool erase_all_clients();
}  // namespace nvhttp
