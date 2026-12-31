/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/process/v1/environment.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <openssl/ssl.h>
#include <Simple-Web-Server/server_http.hpp>

#ifdef _WIN32
  #include <windows.h>
  #include <tlhelp32.h>   // CreateToolhelp32Snapshot / Process32FirstW etc
#endif

// local includes
#include "browser_policy.h"
#include "browser_stream.h"
#include "config.h"
#include "display_device.h"
#include "exclusive_listener.h"
#include "file_handler.h"
#include "file_transfer.h"
#include "media_share.h"  // §VR-PLAYER（V3）
#include "media_share_at.h"  // §MEDIA-ROOTS：roots_with_status／逾時探測
#include "media_xcode.h"  // §MEDIA-XCODE
#include "media_range_send.h"  // §MEDIA-RANGE-STREAM
#include "media_range_stats.h"  // §MEDIA-RANGE-TIMING
#include "media_work_slots.h"  // §MEDIA-WORK-SLOTS
#include "globals.h"
#include "http_busy.h"  // §SHUTDOWN-BUSY
#include "http_gate.h"
#include "httpcommon.h"
#include "loggable_command.h"
#include "loopback_host.h"
#include "logging.h"
#include "network.h"
#include "stream.h"  // §BROWSER：set_browser_bitrate
#include "nvhttp.h"
#include "platform/common.h"
#if defined(__linux__)
  #include "platform/linux/drm_broker.h"  // §DRM-BROKER-RECOVER
  #include "platform/linux/vr_linux_hotspot.h"
#endif
#include "app_release_policy.h"
#include "paired_records.h"
#include "process.h"
#include "rtsp.h"
#include "src/utf_utils.h"
#include "state_file.h"
#include "steam_url.h"  // §NO-STEAM
#include "stun.h"
#include "system_tray.h"
#include "tailscale_path.h"  // §TS-RELAY
#include "tls_resume.h"  // §TLS-RESUME
#include "utility.h"
#include "uuid.h"
#include "video.h"
#include "pyrowave_encode.h"
#include "quic_cert_pin.h"  // §REVIEW-1213 H4
#include "relay_auth.h"  // §RELAY-AUTH
#include "relay.h"
#include "locnames_policy.h"  // §LOCNAMES：/applist 別名的整理規則（純函式）
#include "relay_peer_bind.h"
#include "vr/vr_av1_policy.h"
#include "vr/vr_codec_offer.h"  // §VR-DUAL-OFFER
#include "vr/vr_compat_host.h"  // §VR-COMPAT：相容性階梯（取代 vr_dualgpu_state.h 的失敗紀錄）
#include "vr/vr_compat_store.h"  // §VR-DUAL-AUTO：量測紀錄的原子寫入（update_record）
#include "tools/linux_vr/common/viple_vr_ipc_proto.h"  // §AUTO-ALL：kAutoDualAllGames（「自動」對不對所有遊戲開放）
#include "vr/vr_dualgpu_negotiate.h"  // §VR-DUALGPU、§DUAL-RULES
#include "vr/vr_dualgpu_profiles.h"  // §VR-DUALGPU：已知的 layer 設定
#include "vr/vr_dual_tiles.h"  // §VR-DUAL-TILES
#include "vr/vr_hud.h"  // §VR-HUD：注視點結果（STATS.foveaState）
#include "vr/vr_fovea_profile.h"  // §VR-FOVEA-INSET
#include "vr/vr_kind.h"  // §VR-UNIFY
#include "vr/vr_link_bind.h"  // §ML-LINUX：平面多連線的宣告與接受
#include "vr/vr_list_fresh.h"  // §VR-LIST-FRESH
#include "vr/vr_mic.h"
#include "vr/vr_mv_dual.h"  // §VR-DUAL-MV
#include "vr/vr_orchestrator.h"
#include "vr/vr_platform.h"
#include "vr/vr_render_scale.h"  // §VR-RSCALE-AUTO
#include "vr/vr_selftest.h"
#include "vr/vr_session.h"
#include "vr/vr_shortcuts.h"  // §PALVR-DIRECT
#include "vr/vr_storecats.h"  // §VR-UNIFY：分類 54 的快取。applist 只讀，不在這條執行緒連網

#if defined(__linux__)
  #include "platform/linux/vr_gpu_probe.h"  // §VR-DUALGPU：雙卡條件
  #include "platform/linux/display_linux_vr.h"  // §VR-DUAL-TILES：測試開關 assume_dual_tiles
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
  #include "platform/linux/flat_fruc_mv_vk.h"
#endif

#ifdef _WIN32
  #include "platform/windows/steam_scanner.h"
  #include "platform/windows/console_session.h"
  #include "platform/windows/vr_win_runtime.h"  // §VR-WIN-RUNTIME
  #include "platform/linux/display_linux_vr.h"  // §VR-WIN-DUAL：dual-test.conf 的 assume_dual_tiles
  #include "vr/vr_bridge.h"  // §T53：/launch 判斷 SteamVR 的實體頭盔狀態
  #include "vr/vr_dualgpu_win.h"  // §VR-WIN-DUAL
#endif

using namespace std::literals;

namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Sunshine. Moonlight-qt will report Malformed XML (missing root element)."sv;

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  crypto::cert_chain_t cert_chain;

  class SunshineHTTPSServer: public SimpleWeb::ServerBase<SunshineHTTPS> {
  public:
    SunshineHTTPSServer(const std::string &certification_file, const std::string &private_key_file):
        ServerBase<SunshineHTTPS>::ServerBase(443),
        context(boost::asio::ssl::context::tls_server) {
      // Disabling TLS 1.0 and 1.1 (see RFC 8996)
      context.set_options(boost::asio::ssl::context::no_tlsv1);
      context.set_options(boost::asio::ssl::context::no_tlsv1_1);
      context.use_certificate_chain_file(certification_file);
      context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
    }

    std::function<int(SSL *)> verify;
    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> on_verify_failed;

  protected:
    boost::asio::ssl::context context;

    void after_bind() override {
      if (verify) {
        context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
        context.set_verify_callback([](int verified, boost::asio::ssl::verify_context &ctx) {
          // To respond with an error message, a connection must be established
          return 1;
        });
        // §TLS-RESUME：要求 client 憑證又沒設 session id context 時，client 一重用 TLS session，握手就失敗
        // （client 看到 TLSV1_ALERT_INTERNAL_ERROR；Android 檔案傳輸輪詢的 SSL 錯誤就是這個）。重用的握手照樣會走到
        // 下面 accept() 裡的 verify()，憑證從 session 取回來重新對照配對清單，所以身分與權限不受影響。
        // 只開 session ticket、server 端不留 session：握手完成時還沒對過配對清單，留在 server 的話未配對的人也塞得進來。
        if (!tls_resume::allow_ticket_resumption(context.native_handle(), "viple-gamestream-https"sv)) {
          BOOST_LOG(warning) << "[VIPLE-TLS] couldn't set the session id context; clients that resume TLS sessions will fail to connect"sv;
        }
      }
    }

    // This is Server<HTTPS>::accept() with SSL validation support added
    void accept() override {
      auto connection = create_connection(*io_service, context);

      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const SimpleWeb::error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if (!lock) {
          return;
        }

        if (ec != SimpleWeb::error::operation_aborted) {
          this->accept();
        }

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if (!ec) {
          if (!this->admit_connection(connection)) {
            connection->close();  // §HTTP-LIMIT：連線數超過上限，握手前就關掉
            return;
          }
          boost::asio::ip::tcp::no_delay option(true);
          SimpleWeb::error_code ec;
          session->connection->socket->lowest_layer().set_option(option, ec);

          session->connection->set_timeout(config.timeout_request);
          session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session](const SimpleWeb::error_code &ec) {
            session->connection->cancel_timeout();
            auto lock = session->connection->handler_runner->continue_lock();
            if (!lock) {
              return;
            }
            if (!ec) {
              if (verify && !verify(session->connection->socket->native_handle())) {
                this->write(session, on_verify_failed);
              } else {
                this->read(session);
              }
            } else {
              // §TLS-RESUME：握手失敗以前完全沒有紀錄（沒有人設 on_error），這類問題只能從 client 端猜
              BOOST_LOG(debug) << "[VIPLE-TLS] handshake failed: "sv << utf_utils::errmsg(ec);
              if (this->on_error) {
                this->on_error(session->request, ec);
              }
            }
          });
        } else if (this->on_error) {
          this->on_error(session->request, ec);
        }
      });
    }
  };

  using https_server_t = net::exclusive_server_t<SunshineHTTPSServer>;
  using http_server_t = net::exclusive_server_t<SimpleWeb::Server<SimpleWeb::HTTP>>;

  struct conf_intern_t {
    std::string servercert;
    std::string pkey;
  } conf_intern;

  struct named_cert_t {
    std::string name;
    std::string uuid;
    std::string cert;
    bool enabled = true;
    bool is_admin = false;  // VipleStream §M.1 — admin can takeover/cancel any session
  };

  struct client_t {
    std::vector<named_cert_t> named_devices;
  };

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t> map_id_sess;
  // §REVIEW-1111：配對中的工作階段原本沒有鎖（/pair 在 HTTP／HTTPS 執行緒、PIN 在 Web UI 執行緒）、沒有筆數上限、
  // 也不會過期——未配對的人只要一直換 uniqueid 送 getservercert，連線與憑證就一直堆著；PIN 還固定套到 map 的第一筆。
  std::recursive_mutex map_id_sess_mtx;
  constexpr std::size_t k_pair_sessions_max = 8;
  constexpr auto k_pair_session_ttl = std::chrono::seconds(180);
  // §REVIEW-1127 web_sec #1：每個來源 IP 最多幾筆待配對。超過時淘汰「同一個 IP」最舊的那筆，
  // 不淘汰別人的（全域淘汰最舊會讓攻擊者一直送新請求把合法使用者那筆擠掉）。
  constexpr std::size_t k_pair_sessions_per_ip_max = 2;
  client_t client_root;

  /// §REVIEW-1127 web_sec #1(c)：TTL 清理抽成函式，getservercert 與 pin() 都呼叫（呼叫端持有 map_id_sess_mtx）。
  void prune_expired_pair_sessions() {
    const auto now = std::chrono::steady_clock::now();
    for (auto i = map_id_sess.begin(); i != map_id_sess.end();) {
      i = now - i->second.created > k_pair_session_ttl ? map_id_sess.erase(i) : std::next(i);
    }
  }
  // §REVIEW-1103：client_root 與 cert_chain 會被 confighttp 執行緒（unpair／enable／admin）
  // 改動，同時 nvhttp HTTPS 執行緒在握手驗證時遍歷 → 一把鎖保護兩者。用 recursive_mutex，
  // 因為 unpair_client → save_state、add_authorized_client → save_state 會重入。
  std::recursive_mutex client_root_mtx;
  std::atomic<uint32_t> session_id_counter;

  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
  using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  std::string get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  // VipleStream §M.1 — per-SSL caller uuid for multi-user ownership checks.
  // The verify callback (1750+) is the only place that has the peer cert in hand;
  // we stash the matched named_cert_t::uuid on the SSL object via OpenSSL ex_data
  // so /launch /resume /cancel handlers can later cheap-lookup who is calling.
  // Per-SSL lifetime — OpenSSL invokes the free_func on SSL_free, so no leaks.
  static int g_ssl_caller_uuid_idx = -1;

  static void ssl_caller_uuid_free(void * /*parent*/, void *ptr, CRYPTO_EX_DATA * /*ad*/,
                                    int /*idx*/, long /*argl*/, void * /*argp*/) {
    delete static_cast<std::string *>(ptr);
  }

  static void init_ssl_caller_uuid_idx() {
    if (g_ssl_caller_uuid_idx >= 0) return;
    g_ssl_caller_uuid_idx = SSL_get_ex_new_index(0, (void *) "viplestream_caller_uuid",
                                                  nullptr, nullptr, &ssl_caller_uuid_free);
  }

  static void set_caller_uuid_on_ssl(SSL *ssl, std::string uuid) {
    if (g_ssl_caller_uuid_idx < 0 || !ssl) return;
    if (auto *prev = static_cast<std::string *>(SSL_get_ex_data(ssl, g_ssl_caller_uuid_idx))) {
      SSL_set_ex_data(ssl, g_ssl_caller_uuid_idx, nullptr);
      delete prev;
    }
    SSL_set_ex_data(ssl, g_ssl_caller_uuid_idx, new std::string(std::move(uuid)));
  }

  std::string caller_uuid_for(const req_https_t &request) {
    if (g_ssl_caller_uuid_idx < 0 || !request) return {};
    SSL *ssl = request->native_handle();
    if (!ssl) return {};
    auto *uuid = static_cast<std::string *>(SSL_get_ex_data(ssl, g_ssl_caller_uuid_idx));
    return uuid ? *uuid : std::string {};
  }

  static bool is_relay_proxy_request(const req_http_t &request);
  static std::string relay_client_uuid(const req_http_t &request);
  // 這次開場是不是經 relay 簽章代理送進來的（舊 client 的隧道授權規則只認這條路徑）。
  bool relay_proxy_origin(const req_http_t &request) {
    return is_relay_proxy_request(request) && !relay_client_uuid(request).empty();
  }
  template<class Req>
  bool relay_proxy_origin(const Req &) {
    return false;
  }

  static bool is_browser_gateway_request(const req_http_t &request);

  std::string caller_uuid_for(const req_http_t &request) {
    // HTTP listener has no client certificate (relay localhost path or pair handshake).
    // §BROWSER：瀏覽器閘道的身分固定，不在配對清單裡（所以永遠不是 admin）；owner／takeover 規則與一般裝置相同。
    if (is_browser_gateway_request(request)) {
      return std::string {browser_policy::k_client_uuid};
    }
    // §RELAY-AUTH：relay 代理驗過簽章的請求，身分就是簽章對到的配對裝置（owner／takeover 規則與直連相同）。
    return relay_client_uuid(request);
  }

  std::string caller_name_for(const std::string &uuid) {
    if (uuid.empty()) return {};
    if (uuid == browser_policy::k_client_uuid) {
      return std::string {browser_policy::k_client_name};  // §BROWSER：不在配對清單裡，名稱固定
    }
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    for (const auto &nc : client_root.named_devices) {
      if (nc.uuid == uuid) return nc.name;
    }
    return {};
  }

  bool is_admin_device(const std::string &uuid) {
    if (uuid.empty()) return false;
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    for (const auto &nc : client_root.named_devices) {
      if (nc.uuid == uuid) {
        // Task 5 promotes named_cert_t::is_admin; until then nobody is admin.
        return nc.is_admin;
      }
    }
    return false;
  }

  /**
   * §CERT-EXACT（上游 4d768847 的 is_client_enabled 部分）：在配對清單裡找和這張憑證完全相同的紀錄。
   * 用解析後的憑證比對（crypto::same_certificate），不比 PEM 字串：存檔裡的 PEM 換行或空白不同時照樣認得。
   * 同一張憑證可能有多筆紀錄（2.1.192 以前重新配對會再加一筆）：任何一筆停用就算停用，uuid 取第一筆。
   */
  struct paired_match_t {
    bool found = false;
    bool enabled = true;
    std::string uuid;
  };

  static paired_match_t find_paired_client(const X509 *cert) {
    paired_match_t match;
    if (!cert) {
      return match;
    }
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    for (const auto &nc : client_root.named_devices) {
      auto stored = crypto::x509(nc.cert);
      if (!crypto::same_certificate(stored.get(), cert)) {
        continue;
      }
      if (!match.found) {
        match.found = true;
        match.uuid = nc.uuid;
      }
      match.enabled = match.enabled && nc.enabled;
    }
    return match;
  }

  // §STATE-FILE：啟動時主檔讀不到，記憶體裡的清單改用 .bak（沒有就是空的），這裡記著那份清單。之後主檔變得可讀、
  // 裡面的清單又不是這一份，代表有沒載入過的裝置，存檔會把它們蓋掉
  static std::optional<pt::ptree> loaded_instead_of_main;

  /**
   * @brief 把配對清單寫進檔案。
   * @return 有沒有真的存進去。失敗時記憶體裡的清單已經更新，但重啟後會回到檔案裡的舊內容，所以呼叫端要回報失敗。
   */
  bool save_state() {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    if (config::sunshine.flags[config::flag::FRESH_STATE]) {
      return true;  // -1：這次執行不使用也不改動真正的配對清單
    }
    pt::ptree root;

    // §STATE-FILE（2026-12-04）：帳密也寫在這個檔，讀出到寫回整段持有同一把鎖。主檔讀不懂時用 .bak；連 .bak 也沒有才用
    // 記憶體裡的資料重建——舊行為是讀不懂就放棄寫入，配對清單壞一次之後，重新配對永遠存不進去。
    std::lock_guard<std::mutex> io(state_file::rmw_mutex());
    const auto loaded = state_file::load(config::nvhttp.file_state, http::is_json);
    if (loaded.unreadable) {
      BOOST_LOG(error) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " exists but could not be read (permissions, or locked by another program); not overwriting it"sv;
      return false;
    }
    if (loaded.from != state_file::source_e::none) {
      std::istringstream in(loaded.text);
      pt::read_json(in, root);
      if (loaded.from == state_file::source_e::backup) {
        BOOST_LOG(warning) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " was damaged; continuing from its backup copy"sv;
      }
    } else if (loaded.existed) {
      BOOST_LOG(error) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " is damaged and has no usable backup; rebuilding it from the running server"sv;
      if (config::sunshine.credentials_file == config::nvhttp.file_state && !config::sunshine.username.empty()) {
        root.put("username"s, config::sunshine.username);
        root.put("salt"s, config::sunshine.salt);
        root.put("password"s, config::sunshine.password);
      }
    }

    if (const auto listed = root.get_child_optional("root"); loaded_instead_of_main && loaded.from == state_file::source_e::main && listed && *listed != *loaded_instead_of_main) {
      BOOST_LOG(error) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " could not be read when the server started and lists devices that were never loaded; not overwriting it, restart the server to load them"sv;
      return false;
    }

    root.erase("root"s);

    root.put("root.uniqueid", http::unique_id);
    client_t &client = client_root;
    pt::ptree node;

    pt::ptree named_cert_nodes;
    for (auto &named_cert : client.named_devices) {
      pt::ptree named_cert_node;
      named_cert_node.put("name"s, named_cert.name);
      named_cert_node.put("cert"s, named_cert.cert);
      named_cert_node.put("uuid"s, named_cert.uuid);
      named_cert_node.put("enabled"s, named_cert.enabled);
      // VipleStream §M.1 — paired device admin flag for multi-user takeover.
      named_cert_node.put("is_admin"s, named_cert.is_admin);
      named_cert_nodes.push_back(std::make_pair(""s, named_cert_node));
    }
    root.add_child("root.named_devices"s, named_cert_nodes);

    std::string why;
    try {
      std::ostringstream text;
      pt::write_json(text, root);
      if (!state_file::store(config::nvhttp.file_state, text.str(), http::is_json, why)) {
        throw std::runtime_error(why);
      }
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't write "sv << config::nvhttp.file_state << ": "sv << e.what();
      return false;
    }
    if (!why.empty()) {
      BOOST_LOG(warning) << "[VIPLE-STATE] "sv << why;
    }
    loaded_instead_of_main.reset();
    return true;
  }

  static void rebuild_cert_chain(const client_t &client) {
    cert_chain.clear();
    for (auto &named_cert : client.named_devices) {
      cert_chain.add(crypto::x509(named_cert.cert));
    }
  }

  void load_state() {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    pt::ptree tree;
    {
      // §STATE-FILE：主檔壞了就用 .bak，並順手把主檔寫好（下次啟動不必再走這條路）
      std::lock_guard<std::mutex> io(state_file::rmw_mutex());
      state_file::remove_leftovers(config::nvhttp.file_state);
      const auto loaded = state_file::load(config::nvhttp.file_state, http::is_json);
      loaded_instead_of_main = loaded.unreadable ? std::optional {pt::ptree {}} : std::nullopt;
      if (loaded.from == state_file::source_e::none) {
        if (!loaded.existed) {
          BOOST_LOG(info) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
        } else if (loaded.unreadable) {
          BOOST_LOG(error) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " exists but cannot be read (permissions, or locked by another program): no device is paired until it can be read and the server is restarted"sv;
        } else {
          BOOST_LOG(error) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << " is damaged and has no usable backup: no device is paired until you pair again"sv;
        }
        http::set_unique_id(uuid_util::uuid_t::generate().string());  // §REVIEW-1213 U092#4：寫入一律經 set_unique_id（relay 執行緒讀的是它發布的複本）
        return;
      }
      std::istringstream in(loaded.text);
      pt::read_json(in, tree);
      if (const auto listed = tree.get_child_optional("root"); loaded_instead_of_main && listed) {
        *loaded_instead_of_main = *listed;
      }
      if (loaded.from == state_file::source_e::backup) {
        BOOST_LOG(warning) << "[VIPLE-STATE] "sv << config::nvhttp.file_state << (loaded.unreadable ? " cannot be read"sv : " was damaged"sv) << "; paired devices restored from its backup copy"sv;
        std::string why;
        if (!loaded.unreadable && !state_file::store(config::nvhttp.file_state, loaded.text, http::is_json, why)) {
          BOOST_LOG(warning) << "[VIPLE-STATE] could not repair the file: "sv << why;
        }
      } else if (std::string why; !state_file::ensure_backup(config::nvhttp.file_state, loaded.text, http::is_json, why)) {
        BOOST_LOG(warning) << "[VIPLE-STATE] "sv << why;
      }
    }

    auto unique_id_p = tree.get_optional<std::string>("root.uniqueid");
    if (!unique_id_p) {
      // This file doesn't contain moonlight credentials
      http::set_unique_id(uuid_util::uuid_t::generate().string());
      return;
    }
    http::set_unique_id(std::move(*unique_id_p));

    auto root = tree.get_child("root");
    client_t client;

    // Import from old format
    if (root.get_child_optional("devices")) {
      auto device_nodes = root.get_child("devices");
      for (auto &[_, device_node] : device_nodes) {
        // §REVIEW-1205 U003#3：這裡原本讀一次 uniqueid（值沒有用到），舊格式的紀錄少了這一欄就丟 ptree_bad_path。
        // 這個函式跑在啟動執行緒上、外面沒有人接例外，服務會一啟動就結束、反覆重啟。
        // （下面 enabled／is_admin 的 get<bool>(key, 預設值) 轉不成布林時回預設值，不丟例外，不用改。）
        if (device_node.count("certs")) {
          for (auto &[_, el] : device_node.get_child("certs")) {
            named_cert_t named_cert;
            named_cert.name = ""s;
            named_cert.cert = el.get_value<std::string>();
            named_cert.uuid = uuid_util::uuid_t::generate().string();
            client.named_devices.emplace_back(named_cert);
          }
        }
      }
    }

    if (root.count("named_devices")) {
      for (auto &[_, el] : root.get_child("named_devices")) {
        named_cert_t named_cert;
        // §REVIEW-1111：少了欄位的紀錄（手改、寫到一半）原本在這裡丟 ptree_bad_path。這個函式跑在啟動執行緒上、
        // 外面沒有人接例外，整個服務直接結束。缺欄位的那一筆跳過，其餘照常載入。
        const auto name = el.get_optional<std::string>("name");
        const auto cert = el.get_optional<std::string>("cert");
        const auto uuid = el.get_optional<std::string>("uuid");
        if (!name || !cert || !uuid) {
          BOOST_LOG(warning) << "Skipping a paired-device record without name/cert/uuid in the state file"sv;
          continue;
        }
        named_cert.name = *name;
        named_cert.cert = *cert;
        named_cert.uuid = *uuid;
        named_cert.enabled = el.get<bool>("enabled", true);
        // VipleStream §M.1 — default false for state files written before
        // this patch, so old pairings remain non-admin until explicitly granted.
        named_cert.is_admin = el.get<bool>("is_admin", false);
        client.named_devices.emplace_back(named_cert);
      }
    }

    // 不在這裡存檔：規則固定，每次載入的結果都一樣，下次改動清單時自然寫成合併後的內容
    const auto merged = paired_records::merge_same_client(
      client.named_devices,
      [](const named_cert_t &record) {
        return crypto::x509(record.cert);
      },
      [](const crypto::x509_t &a, const crypto::x509_t &b) {
        return crypto::same_certificate(a.get(), b.get());
      }
    );
    if (merged > 0) {
      BOOST_LOG(info) << "[VIPLE-STATE] merged "sv << merged << " repeated record(s) of already listed devices"sv;
    }

    // Empty certificate chain and import certs from file
    rebuild_cert_chain(client);

    client_root = client;
  }

  void add_authorized_client(const std::string &name, std::string &&cert) {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    client_t &client = client_root;
    named_cert_t named_cert;
    named_cert.name = name;
    named_cert.cert = std::move(cert);
    named_cert.uuid = uuid_util::uuid_t::generate().string();
    // §REVIEW-1223 U1：以前每配對一次就多一筆，同一台裝置的舊紀錄停用過就永遠連不上（任何一筆停用就算停用）
    const auto x509 = crypto::x509(named_cert.cert);
    paired_records::replace_same_client(client.named_devices, std::move(named_cert), [&x509](const named_cert_t &old) {
      return crypto::same_certificate(crypto::x509(old.cert).get(), x509.get());
    });

    if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
      save_state();
    }
  }

  // §STREAM-ID：12 字，字元集不含 0／O／1／I。不合格就當沒帶，原文不寫進 log。
  // get_arg 只取指名的參數；多出來的查詢參數（舊版不認得 vipleStreamId）維持忽略，不會丟例外。
  bool viple_stream_id_ok(const std::string &id) {
    if (id.size() != 12) {
      return false;
    }
    for (unsigned char c : id) {
      if (c >= '2' && c <= '9') {
        continue;
      }
      if (c >= 'A' && c <= 'Z' && c != 'I' && c != 'O') {
        continue;
      }
      return false;
    }
    return true;
  }

  /// §FRUC-SRV-OFFER：這一場的編碼器選好之後再確認一次給得出向量（軟體編碼、NvFBC 給不出來）。給不出來就不答應：
  /// 答應了卻不送，client 要空等 2 秒才會改收完整幀率。跟 /serverinfo 的能力位元問同一個函式
  void withdraw_flat_fruc_srv_if_unusable(rtsp_stream::launch_session_t &launch_session) {
    if (launch_session.flat_fruc_srv && !video::flat_fruc_srv_usable()) {
      launch_session.flat_fruc_srv = false;
      launch_session.flat_fruc_srv_reason = "capture";
      BOOST_LOG(info) << "[VIPLE-FRUC-SRV] frame interpolation not offered: the current encoder or capture gives no picture to the motion estimator (reason=capture)"sv;
    }
  }

  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, const args_t &args) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));
    // §REVIEW-1111：AES-128-GCM 固定讀 16 bytes 的金鑰。client 給的 rikey 不是 16 bytes 時（短的、空的）原本照用，
    // 初始化加密時就讀過配置的結尾（空的更是空指標）。補零或截成 16 bytes：金鑰不對的 client 只是解不開，不會讀過界。
    if (launch_session->gcm_key.size() != 16) {
      BOOST_LOG(warning) << "rikey is "sv << launch_session->gcm_key.size() << " bytes instead of 16 - padding/truncating; this client will not be able to decrypt"sv;
      launch_session->gcm_key.resize(16, 0);
    }

    launch_session->host_audio = host_audio;
    std::stringstream mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) {
        launch_session->width = atoi(segment.c_str());
      }
      if (x == 1) {
        launch_session->height = atoi(segment.c_str());
      }
      if (x == 2) {
        launch_session->fps = atoi(segment.c_str());
      }
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->appid = (int) util::from_view(get_arg(args, "appid", "unknown"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
    // §FLAT-ML：client 要求平面場次用多連線。帶了 vr=1 的請求不理（VR 有自己的協商）；舊 client 不會送這個參數
    // §ML-LINUX（2026-12-06）：Windows 與 Linux 都接受（條件和 /serverinfo 的宣告同一個函式，vr/vr_link_bind.h）
    launch_session->flat_ml = ::vr::multilink::flat_ml_accept(
      ::vr::multilink::flat_ml_platform_supported,
      config::vr.multilink == config::vr_t::multilink_e::disabled,
      get_arg(args, "flatMl", "0") == "1",
      get_arg(args, "vr", "0") == "1"
    );
    launch_session->flat_ml_one = launch_session->flat_ml && get_arg(args, "flatMlOne", "0") == "1";  // §FLAT-ML-ONE
    // §Q-DUP：client 要求 MPQUIC 內複製（quicDup=1）。接受條件：這場有 MPQUIC、不是 VR、不是平面多連線
    // （平面多連線走 RTP、不用 QUIC）；成立才在回應放 <VipleStreamQuicDup>1</...>，舊 client 不送這個參數、行為不變。
    // VR 協商成功後在 launch／resume 的 VR 分支再清一次（flat_ml 在那裡也是這樣清的）。
    launch_session->quic_dup = config::stream.mpquic_enabled &&
                               get_arg(args, "quicDup", "0") == "1" &&
                               get_arg(args, "vr", "0") != "1" &&
                               !launch_session->flat_ml;
    // §Q-DUP-INPUT：client 帶 quicDupInput=1 代表它看得懂回應元素、且知道 host 已去重才可多送輸入。
    // 舊 client 不帶這個參數：host 不放元素也不開收端 filter（舊 host 沒有去重，多送一份會執行兩次）
    launch_session->quic_dup_input = launch_session->quic_dup &&
                                     get_arg(args, "quicDupInput", "0") == "1";
    // §Q-PUNCH：client 帶 quicPunch=1 代表它看得懂 <VipleStreamQuicPunch>、且知道主連線
    // datagram 的打洞交換格式。不要求同時協商 quicDup（備援模式的第二條路也要能打洞）；
    // 舊 client 不帶這個參數，host 不放元素也不回應打洞要求，行為不變。
    launch_session->quic_punch = config::stream.mpquic_enabled &&
                                 get_arg(args, "quicPunch", "0") == "1" &&
                                 get_arg(args, "vr", "0") != "1" &&
                                 !launch_session->flat_ml;
    // §VIEW-PHASE：client 帶 viewPhase=1 代表它會回報 pacer 等待、且看得懂 <VipleStreamViewPhase>。
    // 舊 client 不帶這個參數：host 不放元素、0x5515 handler 不收，行為不變；VR 場次在下面清掉。
    launch_session->view_phase = get_arg(args, "viewPhase", "0") == "1" &&
                                 get_arg(args, "vr", "0") != "1";
    launch_session->view_phase_locked = launch_session->view_phase && get_arg(args, "viewPhaseLocked", "0") == "1";
    // §CLIENT-CURSOR：client 帶 clientCursor=1 代表它看得懂 <VipleStreamClientCursor>、且會用自己的指標顯示游標。
    // Windows 取樣完整實作；Linux 有兩條路：KMS 擷取有游標平面（熱點要量測，見 src/linux_cursor.h），
    // KWin 虛擬螢幕擷取另外開一條 metadata 串流拿 SPA_META_Cursor（熱點是 KWin 給的，不用量測）。
    // portal、wlroots、X11 擷取取不到游標資料，樣本一律 unknown，所以 Linux 只在確定會用 KMS（
    // platf::stream_capture_is_kms，跟 display() 同一套優先序）或會用 KWin 虛擬螢幕（may_use_for_stream）
    // 時才接受；虛擬螢幕建不起來退到別的擷取時樣本是 unknown、行為照舊，不會誤抑制游標。
    // macOS 沒有實作，整場行為跟以前相同。
    // 滑鼠輸入關閉（config::input.mouse）時量測座標送不出去（Linux），也不協商；VR 場次不提（下面 VR 分支再清一次）。
    {
      const bool client_cursor_asked = get_arg(args, "clientCursor", "0") == "1" &&
                                       get_arg(args, "vr", "0") != "1";
#ifdef _WIN32
      launch_session->client_cursor = client_cursor_asked;
#elif defined(__linux__) && !defined(__FreeBSD__)
      launch_session->client_cursor = client_cursor_asked && config::input.mouse && platf::stream_capture_can_supply_client_cursor();
#else
      (void) client_cursor_asked;
      launch_session->client_cursor = false;
#endif
    }
    // §FLAT-FRUC-SRV（2026-12-01）：client 要求 server 協力補幀（支援 H.264=0 / HEVC=1 / AV1=2）。舊 client 不會送；VR 場次不理
    const bool flat_fruc_asked = get_arg(args, "flatFrucSrv", "0") == "1";
    const auto flat_fruc_codec = get_arg(args, "flatFrucSrvCodec", "");
    launch_session->flat_fruc_triple = get_arg(args, "flatFrucSrvRatio", "") == "3";
    if (flat_fruc_asked) {
      // 編碼器與擷取來源給不給得出向量，要等 /launch 探測完編碼器才知道：見 withdraw_flat_fruc_srv_if_unusable()
#ifdef _WIN32
      if (get_arg(args, "vr", "0") == "1") {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "vr";
      } else if (!config::video.flat_fruc_srv) {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "disabled";
      } else if (!flat_fruc_codec.empty() && flat_fruc_codec != "0" && flat_fruc_codec != "1" && flat_fruc_codec != "2") {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "codec";
      } else {
        launch_session->flat_fruc_srv = true;
        launch_session->flat_fruc_srv_reason.clear();
      }
#elif defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
      // 有 Vulkan compute 就接受。裝置暫時起不來時仍接受協商、這一場不送向量，client 2 秒收不到就停補、改收完整幀率。
      if (!platf::flat_mv_vk::available()) {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "platform";
      } else if (get_arg(args, "vr", "0") == "1") {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "vr";
      } else if (!config::video.flat_fruc_srv) {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "disabled";
      } else if (!flat_fruc_codec.empty() && flat_fruc_codec != "0" && flat_fruc_codec != "1" && flat_fruc_codec != "2") {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "codec";
      } else {
        launch_session->flat_fruc_srv = true;
        launch_session->flat_fruc_srv_reason.clear();
      }
#else
      launch_session->flat_fruc_srv = false;
      launch_session->flat_fruc_srv_reason = "platform";
#endif
    }

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key,
        false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    unsigned char raw_payload[8];
    RAND_bytes(raw_payload, sizeof(raw_payload));
    launch_session->av_ping_payload = util::hex_vec(raw_payload);
    RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));

    // §STREAM-ID：/launch 與 /resume 都走這裡（含 localhost relay）。沒帶或不合格就留空。
    {
      const auto raw = get_arg(args, "vipleStreamId", "");
      if (viple_stream_id_ok(raw)) {
        launch_session->viple_stream_id = raw;
      }
    }
    // 中繼隧道的 peer UUID 宣告：帶了就記在這次開場，之後隧道／flow 只認清單內的 peer；
    // 參數存在但格式不合格也算「有宣告」，不可退回舊 client 的寬鬆規則。
    {
      const auto it = args.find(std::string(relay_peer_bind::kParamName));
      if (it != std::end(args)) {
        const auto parsed = relay_peer_bind::parse_value(it->second);
        launch_session->relay_peer_declared = true;
        launch_session->relay_peer_valid = parsed.valid;
        launch_session->relay_peer_uuids = parsed.peers;
      }
    }
    return launch_session;
  }

  void remove_session(const pair_session_t &sess) {
    map_id_sess.erase(sess.client.uniqueID);
  }

  // VipleStream §pair-diag — readable name for PAIR_PHASE for log output.
  // 配對流程靜默問題之前讓 server 一個字都不留，這個 helper 配合
  // fail_pair / phase-entry BOOST_LOG 補上可診斷性。
  inline std::string_view pair_phase_str(PAIR_PHASE p) {
    switch (p) {
      case PAIR_PHASE::NONE: return "NONE"sv;
      case PAIR_PHASE::GETSERVERCERT: return "GETSERVERCERT"sv;
      case PAIR_PHASE::CLIENTCHALLENGE: return "CLIENTCHALLENGE"sv;
      case PAIR_PHASE::SERVERCHALLENGERESP: return "SERVERCHALLENGERESP"sv;
      case PAIR_PHASE::CLIENTPAIRINGSECRET: return "CLIENTPAIRINGSECRET"sv;
    }
    return "UNKNOWN"sv;
  }

  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
    // VipleStream §pair-diag — 之前 fail_pair 純寫 XML response 不留 log，
    // 配對失敗時 server 端完全靜默，無法事後查。加 warning level 印出
    // uniqueID + 卡在哪 phase + 失敗原因，至少能對齊 client side timeline。
    BOOST_LOG(warning) << "[PAIR-FAIL] uniqueID="sv << sess.client.uniqueID
                       << " phase="sv << pair_phase_str(sess.last_phase)
                       << " reason="sv << status_msg;
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    remove_session(sess);  // Security measure, delete the session when something went wrong and force a re-pair
  }

  void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
    BOOST_LOG(info) << "[PAIR-PHASE] getservercert enter uniqueID="sv << sess.client.uniqueID
                    << " current_phase="sv << pair_phase_str(sess.last_phase);
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return;
    }

    std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    BOOST_LOG(info) << "[PAIR-PHASE] clientchallenge enter uniqueID="sv << sess.client.uniqueID
                    << " current_phase="sv << pair_phase_str(sess.last_phase);
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    cipher.decrypt(challenge, decrypted);

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);
    auto serverchallenge = crypto::rand(16);
    // §REVIEW-1213 U086#5：亂數失敗時 crypto::rand 回空字串，這次配對直接中止（不可拿可預測的值繼續）
    if (serversecret.size() != 16 || serverchallenge.size() != 16) {
      fail_pair(sess, tree, "Random number generation failed");
      return;
    }

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    cipher.encrypt(plaintext, encrypted);

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    BOOST_LOG(info) << "[PAIR-PHASE] serverchallengeresp enter uniqueID="sv << sess.client.uniqueID
                    << " current_phase="sv << pair_phase_str(sess.last_phase);
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    cipher.decrypt(encrypted_response, decrypted);

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, pt::ptree &tree, const std::string &client_pairing_secret) {
    BOOST_LOG(info) << "[PAIR-PHASE] clientpairingsecret enter uniqueID="sv << sess.client.uniqueID
                    << " current_phase="sv << pair_phase_str(sess.last_phase);
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret {client_pairing_secret.data(), 16};
    std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    // if hash not correct, probably MITM
    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    if (same_hash && verify) {
      // VipleStream §pair-diag — 配對最終成功的 info log，搭配前面 phase log
      // 看 timeline 能對齊 client side。client.name 是 web UI 輸 PIN 時填的。
      BOOST_LOG(info) << "[PAIR-OK] client paired uniqueID="sv << client.uniqueID
                      << " name="sv << client.name;
      tree.put("root.paired", 1);
      add_cert->raise(crypto::x509(client.cert));

      // The client is now successfully paired and will be authorized to connect
      add_authorized_client(client.name, std::move(client.cert));
    } else {
      // VipleStream §pair-diag — 把 MITM-suspect 失敗的兩個判定條件都印出來，
      // 區分「PIN 錯」(same_hash=false) vs「cert 簽章不合法」(verify=false)。
      BOOST_LOG(warning) << "[PAIR-FAIL] clientpairingsecret final verify failed uniqueID="sv
                         << client.uniqueID << " same_hash="sv << same_hash
                         << " verify="sv << verify << " (probable MITM or wrong PIN)"sv;
      tree.put("root.paired", 0);
    }

    remove_session(sess);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  template<class T>
  struct tunnel;

  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;
  };

  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;
  };

  template<class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    // §REVIEW-1213 U003#4：/pair 一進來就呼叫這裡，比 uniqueid 的控制字元檢查早；未認證 client 的 query
    // （%0A 會解成換行）原樣寫進 debug log 就能切出偽造的 log 行。所有值先把控制字元換成 \xNN 再寫。
    const auto safe = [](std::string_view v) {
      std::string out;
      out.reserve(v.size());
      for (const char c : v) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f) {
          static constexpr char hex[] = "0123456789abcdef";
          out += "\\x";
          out += hex[u >> 4];
          out += hex[u & 0xf];
        } else {
          out += c;
        }
      }
      return out;
    };

    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << safe(request->method);
    BOOST_LOG(debug) << "DESTINATION :: "sv << safe(request->path);

    for (auto &[name, val] : request->header) {
      // §REVIEW-1127 web_sec #17：跟 confighttp 共用遮罩清單（Authorization、Cookie、relay token…）
      if (http::is_sensitive_header(name)) {
        BOOST_LOG(debug) << name << " -- CREDENTIALS REDACTED"sv;
        continue;
      }
      BOOST_LOG(debug) << safe(name) << " -- " << safe(val);
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      // §REVIEW-1111：串流金鑰與配對用的值不寫進 log，只記長度
      if (name == "rikey" || name == "rikeyid" || name == "salt" || name == "clientcert" || name == "clientpairingsecret" ||
          name == "clientchallenge" || name == "serverchallengeresp" || name == "account" || name == relay_peer_bind::kParamName) {
        BOOST_LOG(debug) << name << " -- <"sv << val.size() << " chars>"sv;
        continue;
      }
      BOOST_LOG(debug) << safe(name) << " -- " << safe(val);
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    // §LOGFIX-1212：原本先用 response->write() 送出一份 200 的完整回應，再往 stream 補一段
    // 「HTTP/1.1 404 NOT FOUND」＋XML——連線上的位元組變成兩個回應疊在一起，HTTP 格式不合法。
    // 改成單一 404 回應：狀態行、標頭、XML 本體各一次（SimpleWeb 會自己補 Content-Length 等標頭）。
    response->write(SimpleWeb::StatusCode::client_error_not_found, data.str());

    response->close_connection_after_response = true;
  }

  template<class T>
  void pair(std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;

    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    std::lock_guard<std::recursive_mutex> pair_lk(map_id_sess_mtx);  // §REVIEW-1111

    auto args = request->parse_query_string();
    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    // §REVIEW-1127 web_sec #16：uniqueid 來自未認證的 query string（%0A 會解成換行），原樣寫進 [PAIR-PHASE] log
    // 就能偽造 log 行。只擋長度與控制字元，不限十六進位，避免擋到格式特別的第三方 client。
    if (uniqID.empty() || uniqID.size() > 64 ||
        std::any_of(uniqID.begin(), uniqID.end(), [](char c) {
          const auto u = static_cast<unsigned char>(c);
          return u < 0x20 || u == 0x7f;
        })) {
      BOOST_LOG(warning) << "[PAIR-FAIL] rejecting malformed uniqueid (len="sv << uniqID.size() << ')';
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid parameter");
      return;
    }

    args_t::const_iterator it;
    if (it = args.find("phrase"); it != std::end(args)) {
      if (it->second == "getservercert"sv) {
        // §REVIEW-1215 R005：缺少 clientcert／salt 時 get_arg 會丟例外，SimpleWeb 只記 on_error 不回任何 HTTP 回應
        // （或送出沒有 status_code 的空 XML）。先檢查，缺參數就回 400 XML。
        if (args.find("clientcert"s) == std::end(args) || args.find("salt"s) == std::end(args)) {
          BOOST_LOG(warning) << "[PAIR-FAIL] getservercert missing clientcert or salt parameter"sv;
          tree.put("root.<xmlattr>.status_code", 400);
          tree.put("root.<xmlattr>.status_message", "Missing clientcert or salt parameter");
          return;
        }
        pair_session_t sess;

        sess.client.uniqueID = std::move(uniqID);
        sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);

        // §REVIEW-1213 U003#4：解出來的憑證是未認證的任意內容（PEM 本身就有換行），只記長度
        BOOST_LOG(debug) << "[PAIR-PHASE] getservercert clientcert bytes="sv << sess.client.cert.size();
        // §REVIEW-1111：先把參數都取完再放進 map（原本 salt 缺了會在 emplace 之後丟例外，留下半筆）
        auto salt = get_arg(args, "salt");
        // 過期的清掉（等 PIN 等了三分鐘以上：使用者早就放棄了；連線跟著關閉）
        prune_expired_pair_sessions();
        // 同一個 uniqueid 重新開始配對：以新的為準（Moonlight 系的 client 都用同一個固定的 uniqueid；原本 emplace
        // 不會換掉舊的憑證，卻會蓋掉 salt 與等待中的 response，新舊混在一起）
        map_id_sess.erase(sess.client.uniqueID);
        // §REVIEW-1127 web_sec #1：每個來源 IP 的上限。同一個 IP 已經有 k_pair_sessions_per_ip_max 筆時，
        // 淘汰這個 IP 自己最舊的那筆（只動自己的，不會擠掉別台裝置的配對）。
        sess.remote_addr = net::addr_to_normalized_string(request->remote_endpoint().address());
        for (;;) {
          std::size_t same_ip = 0;
          auto oldest = std::end(map_id_sess);
          for (auto i = map_id_sess.begin(); i != map_id_sess.end(); ++i) {
            if (i->second.remote_addr != sess.remote_addr) {
              continue;
            }
            ++same_ip;
            if (oldest == std::end(map_id_sess) || i->second.created < oldest->second.created) {
              oldest = i;
            }
          }
          if (same_ip < k_pair_sessions_per_ip_max || oldest == std::end(map_id_sess)) {
            break;
          }
          BOOST_LOG(warning) << "[PAIR-FAIL] ["sv << sess.remote_addr << "] too many pending pairings from this address ("sv << same_ip
                             << ") - dropping its oldest one"sv;
          map_id_sess.erase(oldest);  // 等著的 response 隨之釋放、連線關閉
        }
        if (map_id_sess.size() >= k_pair_sessions_max) {
          BOOST_LOG(warning) << "[PAIR-FAIL] too many pairing attempts in progress ("sv << map_id_sess.size() << ") - rejecting a new one"sv;
          tree.put("root.paired", 0);
          tree.put("root.<xmlattr>.status_code", 503);
          tree.put("root.<xmlattr>.status_message", "Too many pairing attempts in progress; try again in a few minutes");
          return;
        }
        auto ptr = map_id_sess.emplace(sess.client.uniqueID, std::move(sess)).first;

        ptr->second.async_insert_pin.salt = std::move(salt);
        if (config::sunshine.flags[config::flag::PIN_STDIN]) {
          std::string pin;

          std::cout << "Please insert pin: "sv;
          std::getline(std::cin, pin);

          getservercert(ptr->second, tree, pin);
          return;
        } else {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_require_pin();
#endif
          ptr->second.async_insert_pin.response = std::move(response);

          fg.disable();
          return;
        }
      } else if (it->second == "pairchallenge"sv) {
        tree.put("root.paired", 1);
        tree.put("root.<xmlattr>.status_code", 200);
        return;
      }
    }

    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    if (it = args.find("clientchallenge"); it != std::end(args)) {
      auto challenge = util::from_hex_vec(it->second, true);
      clientchallenge(sess_it->second, tree, challenge);
    } else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
      auto encrypted_response = util::from_hex_vec(it->second, true);
      serverchallengeresp(sess_it->second, tree, encrypted_response);
    } else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
      auto pairingsecret = util::from_hex_vec(it->second, true);
      clientpairingsecret(sess_it->second, add_cert, tree, pairingsecret);
    } else {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
    }
  }

  bool pin(std::string pin, std::string name, std::string *error) {
    auto set_error = [error](std::string msg) {
      if (error) {
        *error = std::move(msg);
      }
    };
    // VipleStream §pair-diag — pin() 是 Web UI 端送 PIN 進來的觸發點。
    // 印 entry log 能確認「PIN 確實有送到 server」，再對齊 client side
    // 的 getservercert request 看是不是同一個 session 起飛了。
    pt::ptree tree;
    std::lock_guard<std::recursive_mutex> pair_lk(map_id_sess_mtx);  // §REVIEW-1111
    // §REVIEW-1215 R005：map_id_sess 由 HTTP／HTTPS 執行緒在鎖內增刪，size() 必須在鎖內讀，否則資料競爭
    BOOST_LOG(info) << "[PAIR-PIN] received name=\""sv << name
                    << "\" pin_len="sv << pin.size()
                    << " pending_sessions="sv << map_id_sess.size();
    prune_expired_pair_sessions();  // §REVIEW-1127 web_sec #1(c)：過期的不能算進下面「幾筆在等 PIN」
    if (map_id_sess.empty()) {
      BOOST_LOG(warning) << "[PAIR-PIN] no pending session — client side didn't initiate getservercert yet"sv;
      set_error("No pairing request is waiting for a PIN");
      return false;
    }

    // ensure pin is 4 digits
    if (pin.size() != 4) {
      BOOST_LOG(warning) << "[PAIR-PIN] reject: pin length="sv << pin.size() << " (must be 4)"sv;
      set_error("PIN must be 4 digits");
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put(
        "root.<xmlattr>.status_message",
        std::format("Pin must be 4 digits, {} provided", pin.size())
      );
      return false;
    }

    // ensure all pin characters are numeric
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
      BOOST_LOG(warning) << "[PAIR-PIN] reject: pin contains non-digit chars"sv;
      set_error("PIN must be numeric");
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Pin must be numeric");
      return false;
    }

    // §REVIEW-1111：getservercert 失敗時（順序不對、salt 太短——同一個 PIN 送兩次就會遇到）fail_pair 會把這個 session
    // 從 map 刪掉。原本之後還繼續寫 sess.client.name、用 sess 裡的 response，等於用已經解構的物件。
    // 先把等著的 response 拿出來，呼叫完再用 uniqueID 重新找一次 session。
    // PIN 套到「最近一筆還在等 PIN 的配對」——使用者是看著剛跳出來的那一個在輸入；原本拿 map 的第一筆
    // （順序由雜湊決定），有人先塞了別的配對請求就會把 PIN 用在那一筆上。
    auto first = std::end(map_id_sess);
    std::size_t waiting = 0;
    for (auto i = map_id_sess.begin(); i != map_id_sess.end(); ++i) {
      if (i->second.last_phase != PAIR_PHASE::NONE) {
        continue;
      }
      ++waiting;
      if (first == std::end(map_id_sess) || i->second.created > first->second.created) {
        first = i;
      }
    }
    if (first == std::end(map_id_sess)) {
      BOOST_LOG(warning) << "[PAIR-PIN] no session is waiting for a PIN"sv;
      set_error("No pairing request is waiting for a PIN");
      return false;
    }
    // §REVIEW-1127 web_sec N1：網頁看不出 PIN 會給哪一台。LAN 上的人只要一直保有一筆「最新」的待配對，
    // 使用者輸入的 PIN 就會套到他那筆（第二次重輸同一個 PIN 時他已經能離線算出 PIN，配對成功）。
    // 同時有兩筆以上在等 PIN 時一律不套用，讓使用者關掉其他裝置的配對畫面再試；正常情況同時只有一筆。
    if (waiting > 1) {
      std::string sources;
      for (const auto &[uid, s] : map_id_sess) {
        if (s.last_phase == PAIR_PHASE::NONE) {
          sources += (sources.empty() ? ""s : ","s) + s.remote_addr;
        }
      }
      BOOST_LOG(warning) << "[PAIR-PIN] reject: "sv << waiting << " pairing requests are waiting for a PIN (from "sv << sources
                         << ") - refusing to guess which one"sv;
      set_error(std::format(
        "{} pairing requests are waiting for a PIN (from {}). Cancel pairing on the other devices, wait a few minutes if needed, and try again.",
        waiting,
        sources
      ));
      return false;
    }
    const std::string unique_id = first->second.client.uniqueID;
    auto async_response = std::move(first->second.async_insert_pin.response);
    first->second.async_insert_pin.response = std::decay_t<decltype(async_response.left())>();
    getservercert(first->second, tree, pin);
    const auto alive = map_id_sess.find(unique_id);
    if (alive != std::end(map_id_sess)) {
      alive->second.client.name = name;
    }

    // response to the request for pin
    std::ostringstream data;
    pt::write_xml(data, tree);

    if (async_response.has_left() && async_response.left()) {
      async_response.left()->write(data.str());
    } else if (async_response.has_right() && async_response.right()) {
      async_response.right()->write(data.str());
    } else {
      return false;
    }

    // response to the current request（配對已經失敗、session 被刪掉時回報失敗）
    return alive != std::end(map_id_sess);
  }

  namespace {
    // §PERF-1113-R2（A12）：每個請求都印的診斷行改成「內容變了才印」，另外每 10 分鐘補印一次——client 停在主機清單時
    // /serverinfo 每 1.5～3 秒一次，這些行佔 host log 的一到兩成；補印是因為讀 host 顯示狀態的工具只掃 log 的最後幾千行。
    // key 固定不變時就是「第一次＋每 10 分鐘一次」的取樣。HTTP 與 HTTPS 是兩條執行緒，而且 serverinfo 是樣板
    // （函式內的 static 會各有一份），所以狀態放在函式外並加鎖。
    class changed_log_gate_t {
    public:
      bool should_log(std::string_view key) {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lk {mtx_};
        if (valid_ && key == last_ && now - at_ < std::chrono::minutes(10)) {
          return false;
        }
        valid_ = true;
        last_.assign(key);
        at_ = now;
        return true;
      }

      /// 只記下目前的狀態、不印：之後 key 再變回別的值時才認得出「變了」
      void note(std::string_view key) {
        (void) should_log(key);
      }

    private:
      std::mutex mtx_;
      bool valid_ = false;
      std::string last_;
      std::chrono::steady_clock::time_point at_ {};
    };

    changed_log_gate_t serverinfo_diag_gate;  // [VIPLE-DIAG] ServerCodecModeSupport
    changed_log_gate_t serverinfo_res_gate;  // [VIPLE-RES] /serverinfo advertising ...
    [[maybe_unused]] changed_log_gate_t serverinfo_dd_gate;  // [VIPLE-RES] dd 目標裝置找不到／列舉不到模式（只有 Windows 用）
    // 每個 key 各自「第一次＋每 10 分鐘一次」的取樣：兩台以上 client 同時連著時每一台都留得到一組
    // （§N.5.bug 要看的是特定那一台）。只記上一個 key 的話兩台交替進來會每次都印，所以記一張小表；
    // 滿了換掉最久沒印的那一格。
    class keyed_sample_gate_t {
    public:
      bool should_log(std::string_view key) {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lk {mtx_};
        slot_t *victim = &slots_[0];
        for (auto &slot : slots_) {
          if (slot.used && slot.key == key) {
            if (now - slot.at < std::chrono::minutes(10)) {
              return false;
            }
            slot.at = now;
            return true;
          }
          // 空格優先，其次是最久沒印的
          if (victim->used && (!slot.used || slot.at < victim->at)) {
            victim = &slot;
          }
        }
        victim->used = true;
        victim->key.assign(key);
        victim->at = now;
        return true;
      }

    private:
      struct slot_t {
        bool used = false;
        std::string key;
        std::chrono::steady_clock::time_point at {};
      };

      std::mutex mtx_;
      std::array<slot_t, 32> slots_;
    };

    changed_log_gate_t verify_sample_gate;  // [VIPLE-VERIFY] enter（＋同一條連線的 OK）的取樣
    keyed_sample_gate_t verify_ok_sample_gate;  // [VIPLE-VERIFY] OK：每台 client（uuid）各自取樣
    keyed_sample_gate_t xfer_poll_sample_gate;  // [VIPLE-XFER] poll ENTER／EXIT：每個來源位址各自取樣
  }  // namespace

#ifdef _WIN32
  namespace {
    // §LOGDROP-1127：顯示狀態查詢連續失敗時指數退避（1→5→30 秒）。/serverinfo 每 1～2 秒被輪詢，
    // 以前每次都會呼叫 libdisplaydevice 而洗版；現在失敗後暫時跳過查詢，同一原因只印第一次與每 60 秒一行。
    class dd_query_backoff_t {
    public:
      bool allow() {
        std::lock_guard lk {mtx_};
        return std::chrono::steady_clock::now() >= retry_at_;
      }

      void note_success() {
        std::lock_guard lk {mtx_};
        failures_ = 0;
        retry_at_ = {};
        reason_.clear();
      }

      void note_failure(std::string reason) {
        std::lock_guard lk {mtx_};
        const auto now = std::chrono::steady_clock::now();
        ++failures_;
        const auto delay = failures_ <= 1 ? std::chrono::seconds(1) : failures_ == 2 ? std::chrono::seconds(5) : std::chrono::seconds(30);
        retry_at_ = now + delay;
        if (failures_ == 1 || reason != reason_ || now - last_log_ >= std::chrono::seconds(60)) {
          BOOST_LOG(warning) << "[VIPLE-RES] display query failed (" << failures_ << " consecutive, retrying every " << delay.count()
                             << "s): " << reason;
          last_log_ = now;
          reason_ = std::move(reason);
        }
      }

    private:
      std::mutex mtx_;
      int failures_ = 0;
      std::chrono::steady_clock::time_point retry_at_ {};
      std::chrono::steady_clock::time_point last_log_ {};
      std::string reason_;
    };

    dd_query_backoff_t dd_query_backoff;
    // §H.4-SWITCH：dd 會在串流前切換的目標裝置，其「可切換最高模式」。
    struct switchable_mode_t {
      std::string display_name;
      int width {0};
      int height {0};
      int refresh_hz {0};
      int mode_count {0};
      bool from_cache {false};
    };

    /**
     * 找出 output_name 對應裝置（比對 device_id，或直接給 \.\DISPLAYn），
     * 再用 EnumDisplaySettingsW 列舉它的模式表，取面積最大、同面積最高 Hz。
     * /serverinfo 呼叫頻繁（client 輪詢），列舉結果快取 10 秒；裝置未啟用
     * （沒有 m_info／display_name）或列舉不到模式時回 nullopt，由呼叫端退回
     * 原本的「primary 目前模式」行為。
     */
    std::optional<switchable_mode_t> best_switchable_mode_for_output(const std::string &output_name) {
      static std::mutex cache_mutex;
      static std::optional<switchable_mode_t> cached;
      static std::string cached_key;
      static std::chrono::steady_clock::time_point cached_at;
      constexpr auto cache_ttl = std::chrono::seconds(10);

      std::lock_guard lock {cache_mutex};
      const auto now = std::chrono::steady_clock::now();
      if (cached && cached_key == output_name && now - cached_at < cache_ttl) {
        auto hit = *cached;
        hit.from_cache = true;
        return hit;
      }

      // §LOGDROP-1127：連續失敗的退避期間直接跳過查詢（libdisplaydevice 才不會被 /serverinfo 輪詢洗版）
      if (!dd_query_backoff.allow()) {
        cached.reset();
        return std::nullopt;
      }

      std::string display_name;
      const auto devices = display_device::enumerate_devices();
      if (devices.empty()) {
        dd_query_backoff.note_failure("display enumeration returned no devices");
      } else {
        dd_query_backoff.note_success();
      }
      for (const auto &device : devices) {
        const bool match = device.m_device_id == output_name ||
                           (!device.m_display_name.empty() && device.m_display_name == output_name);
        if (match && device.m_info && !device.m_display_name.empty()) {
          display_name = device.m_display_name;
          break;
        }
      }
      if (display_name.empty()) {
        // §PERF-1113-R2（A12）：這條路徑沒有快取，目標裝置沒啟用時每次 /serverinfo 都會走到
        if (serverinfo_dd_gate.should_log("inactive/" + output_name)) {
          BOOST_LOG(info) << "[VIPLE-RES] dd target '" << output_name
                          << "' not active/enumerable; falling back to primary current mode";
        }
        cached.reset();
        return std::nullopt;
      }

      // EnumDisplaySettingsW 傳 null 會回 FALSE，一定要給 \.\DISPLAYn。
      const int wlen = MultiByteToWideChar(CP_UTF8, 0, display_name.c_str(), -1, nullptr, 0);
      std::wstring wname(wlen > 0 ? wlen : 0, L'\0');
      if (wlen > 0) {
        MultiByteToWideChar(CP_UTF8, 0, display_name.c_str(), -1, wname.data(), wlen);
      }

      switchable_mode_t best;
      best.display_name = display_name;
      long long best_area = 0;
      DEVMODEW dm {};
      dm.dmSize = sizeof(dm);
      for (DWORD i = 0; EnumDisplaySettingsW(wname.c_str(), i, &dm); ++i) {
        if (dm.dmBitsPerPel < 24 || (dm.dmDisplayFlags & DM_INTERLACED)) {
          continue;
        }
        ++best.mode_count;
        const long long area = static_cast<long long>(dm.dmPelsWidth) * dm.dmPelsHeight;
        const int hz = static_cast<int>(dm.dmDisplayFrequency);
        if (area > best_area || (area == best_area && hz > best.refresh_hz)) {
          best_area = area;
          best.width = static_cast<int>(dm.dmPelsWidth);
          best.height = static_cast<int>(dm.dmPelsHeight);
          best.refresh_hz = hz;
        }
        dm = {};
        dm.dmSize = sizeof(dm);
      }
      if (best_area <= 0 || best.refresh_hz <= 1) {
        dd_query_backoff.note_failure("EnumDisplaySettingsW returned no usable modes for " + display_name);
        if (serverinfo_dd_gate.should_log("nomodes/" + display_name)) {  // §PERF-1113-R2（A12）：同上
          BOOST_LOG(warning) << "[VIPLE-RES] EnumDisplaySettingsW(" << display_name
                             << ") returned no usable modes; falling back to primary current mode";
        }
        cached.reset();
        return std::nullopt;
      }

      serverinfo_dd_gate.note("ok");  // 之後又找不到時要再印
      dd_query_backoff.note_success();
      cached = best;
      cached_key = output_name;
      cached_at = now;
      return best;
    }
  }  // namespace
#endif

  /**
   * @brief §LOGDROP-1127：/launch／/resume 的 503 訊息要能分辨「找不到顯示器」與「找不到 encoder」。
   *        client 會直接顯示這一句；錯誤碼維持 503（舊 client 相容）。
   *        判斷依據是 video::probe_encoders() 留下的失敗原因。
   */
  static std::string probe_failure_status_message(bool launching = false) {
#if defined(__linux__) && defined(SUNSHINE_BUILD_DRM)
    // §DRM-BROKER-RECOVER：擷取小行程中途不見了，權限已經放掉、這個行程補不回來，只有重啟才會好。
    // /launch 走到這裡時沒有場次也沒有遊戲在跑，回覆送出後自己重啟；/resume 有遊戲在跑，不可以重啟。
    if (platf::drm_broker::lost_after_start()) {
      if (!launching) {
        return "Screen capture on the host stopped working. Restart VipleStream Server on the host, then try again.";
      }
      static std::atomic<bool> scheduled {false};
      if (!scheduled.exchange(true)) {
        BOOST_LOG(warning) << "[VIPLE-CAP] screen capture helper is gone and nothing is streaming; restarting the server"sv;
        task_pool.pushDelayed([]() {
          platf::restart();
        }, 1s);
      }
      return "Screen capture on the host stopped working and is restarting. Try again in a few seconds.";
    }
#endif
    switch (video::last_probe_failure()) {
      case video::probe_failure_e::display:
        return "Host has no active display. Connect or power on a monitor (or a virtual display) on the host, then try again.";
      case video::probe_failure_e::encoder:
        return "Host has no usable video encoder for the requested codec and resolution. Check the GPU driver and encoder settings on the host.";
      default:
        return "Failed to initialize video capture/encoding. Is a display connected and turned on?";
    }
  }

#ifdef _WIN32
  /// 使用者沒有停用一卡一眼（/serverinfo 與 warm_capability_checks() 用同一個條件決定要不要問兩張卡）
  static bool dual_gpu_enabled_in_config() {
    return config::vr.dual_gpu_auto && config::vr.windows_runtime_path != ::vr::win_runtime::mode_e::disabled;
  }
#endif

  template<class T>
  void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    int pair_status = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tailscale_path::keep_direct(net::addr_to_normalized_string(request->remote_endpoint().address()));  // §TS-ALWAYS
      auto args = request->parse_query_string();
      auto clientID = args.find("uniqueid"s);

      if (clientID != std::end(args)) {
        pair_status = 1;
      }
      if (get_arg(args, "vipleactive", "0") == "1") {
        media_share::keep_awake(5);  // §HOST-ASLEEP：有人正在這台主機的選單裡操作，不要在他挑遊戲時睡著
      }
    } else if (is_browser_gateway_request(request)) {
      pair_status = 1;  // §BROWSER：瀏覽器在閘道那邊配對過；閘道本身等同已配對的 client
    }

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    // §SERVERINFO-MIN（2026-11-12）：沒有配對憑證的 HTTP 請求只回配對需要的欄位。原本區網上任何人都拿得到
    // 所有網卡與 VPN 位址、公網位址、session 擁有者的裝置名稱、顯示器模式與編碼能力。
    // 完整內容只給 HTTPS（已配對）、relay 代理附上已配對 client 簽章的請求（§RELAY-AUTH），以及 host 本機的其他程式。
    // client 配對後下一輪輪詢走 HTTPS 就拿到完整內容。
    if constexpr (!std::is_same_v<SunshineHTTPS, T>) {
      const auto remote = net::addr_to_normalized_string(request->remote_endpoint().address());
      // §RELAY-AUTH：relay 代理的請求只有在附上已配對 client 的簽章時才拿完整版；沒有簽章的回精簡版，並帶一個 nonce 讓 client 簽下一個請求
      const bool relay_request = is_relay_proxy_request(request);
      const bool relay_unsigned = relay_request && relay_client_uuid(request).empty();
      // §REVIEW-1223 R3-L2：其他從 loopback 來的，Host 也要是本機（loopback_host.h）
      const auto host = request->header.find("Host");
      const bool local_program = relay_request || is_browser_gateway_request(request) ||
                                 (host != request->header.end() && ::loopback_host::matches(host->second));
      if ((remote != "127.0.0.1" && remote != "::1") || relay_unsigned || !local_program) {
        const auto appid = proc::proc.running();
        tree.put("root.<xmlattr>.status_code", 200);
        tree.put("root.hostname", config::nvhttp.sunshine_name);
        tree.put("root.VipleStreamProtocol", "1");
        tree.put("root.VipleStreamVersion", PROJECT_VERSION);
        tree.put("root.appversion", VERSION);
        tree.put("root.GfeVersion", GFE_VERSION);
        tree.put("root.uniqueid", http::unique_id);
        tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
        tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
        tree.put("root.mac", "00:00:00:00:00:00");
        // LocalIP 就是對方連進來的那個位址，沒有新資訊；IPv6 照原本的規則回 127.0.0.1
        if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
          tree.put("root.LocalIP", "127.0.0.1");
        } else {
          tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
        }
        tree.put("root.PairStatus", 0);
        tree.put("root.currentgame", appid);  // client 靠它擋「遊戲執行中不能配對」
        tree.put("root.state", appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");
        if (relay_unsigned) {
          if (auto nonce = relay_auth::book().issue(std::chrono::steady_clock::now()); !nonce.empty()) {
            tree.put("root.VipleRelayNonce", nonce);
          }
        }

        std::ostringstream min_data;
        pt::write_xml(min_data, tree);
        response->write(min_data.str());
        response->close_connection_after_response = true;
        return;
      }
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    // VipleStream capability marker (v1.2.93): non-blocking advertisement
    // that this host is a VipleStream-Server.  Vanilla Moonlight clients
    // ignore the unknown XML element entirely; VipleStream clients pick
    // it up to enable VipleStream-only UI affordances (e.g. badge in the
    // host card, FRUC backend dropdown only on Viple-paired hosts, etc.).
    // Critically: presence/absence of this marker does NOT affect protocol
    // compatibility — vanilla ↔ Viple connections still work, just without
    // the VipleStream-only features.
    tree.put("root.VipleStreamProtocol", "1");

    // VipleStream server version — actual build version (e.g. "1.5.229").
    // Displayed in the client's host card so operators can verify which
    // build is running without leaving the UI.
    tree.put("root.VipleStreamVersion", PROJECT_VERSION);
#if defined(_WIN32)
    tree.put("root.VipleStreamPlatform", "windows");  // §HOST-PLATFORM：client 記 log 用，不必再從能力去推
#elif defined(__APPLE__)
    tree.put("root.VipleStreamPlatform", "macos");
#else
    tree.put("root.VipleStreamPlatform", "linux");
#endif
    // §LAT-2D：bit 0＝收累計位移滑鼠（SS_MOUSE_MOVE_REL_CUM_MAGIC）。
    // §INPUT-OFF：bit 1～3＝設定關掉了鍵盤、滑鼠（觸控與筆也算）、手把。封包照收但不執行，client 要能告訴使用者，
    // 不然看起來像觸控或鍵盤壞了
    tree.put("root.VipleStreamInput", 1 | (config::input.keyboard ? 0 : 2) | (config::input.mouse ? 0 : 4) | (config::input.controller ? 0 : 8));

    // VipleStream MP-QUIC capability: advertise if enabled in config.
    // Vanilla Moonlight clients ignore unknown XML elements.
    if (config::stream.mpquic_enabled) {
      tree.put("root.VipleStreamMPQUIC", "1");
    }

    // VipleStream 2.0 §VR（docs/vr_protocol.md §4.2）：<VipleStreamVR> 十進位 bitmask。
    // PROTO_V1 恆設；PCVR 只在平台支援（Windows）且 vr_pcvr 不是 disabled 時設；
    // RECOVERY_INTRA 在 PCVR 成立且最近一次探測選到的 encoder 能做隨選 intra refresh
    // （Windows 原生 NVENC）時設。vanilla／舊版 client 忽略未知元素，不影響相容性。
    {
      uint32_t vr_caps = VIPLE_VR_SERVER_CAP_PROTO_V1;
      // M1b V5（S1-11）：stub → 平台支援即設（M1a 行為）；enabled → pcvr_available()（只讀快取）
      const bool pcvr_bit = ::vr::platform_supported() &&
                            (config::vr.pcvr == config::vr_t::pcvr_e::stub || (config::vr.pcvr == config::vr_t::pcvr_e::enabled && ::vr::platform::pcvr_available()));
      if (pcvr_bit) {
        vr_caps |= VIPLE_VR_SERVER_CAP_PCVR;
        if (video::last_encoder_probe_supported_vr_intra_refresh) {
          vr_caps |= VIPLE_VR_SERVER_CAP_RECOVERY_INTRA;
        }
      }
      // §VR-MULTILINK：只在 pcvr 且 vr_multilink 開啟時宣告
      if ((vr_caps & VIPLE_VR_SERVER_CAP_PCVR) && config::vr.multilink != config::vr_t::multilink_e::disabled) {
        vr_caps |= VIPLE_VR_SERVER_CAP_MULTILINK;
      }
      // §VR-GAZE-FOVEA：只在 pcvr 且 vr_gaze_fovea 開啟時宣告
      if ((vr_caps & VIPLE_VR_SERVER_CAP_PCVR) && config::vr.gaze_fovea) {
        vr_caps |= VIPLE_VR_SERVER_CAP_GAZE_UPLINK | VIPLE_VR_SERVER_CAP_GAZE_FOVEA;
      }
      // §VR-MIC：pcvr、vr_mic 開著、而且 host 找得到 Steam Streaming Microphone 才宣告（30 秒快取，避免每次 /serverinfo 都列舉音訊裝置）
      if ((vr_caps & VIPLE_VR_SERVER_CAP_PCVR) && config::vr.mic) {
        static std::mutex mic_mtx;
        static std::chrono::steady_clock::time_point mic_at {};
        static bool mic_ok = false;
        std::lock_guard lk(mic_mtx);
        const auto now = std::chrono::steady_clock::now();
        if (mic_at.time_since_epoch().count() == 0 || now - mic_at > std::chrono::seconds(30)) {
          mic_ok = ::vr::mic::available();
          mic_at = now;
        }
        if (mic_ok) {
          vr_caps |= VIPLE_VR_SERVER_CAP_MIC;
        }
      }
      // §FLAT-ML（2026-11-18）：平面場次的多連線（每張網卡一條 UDP、影像與音訊各送一份）。和 pcvr 無關。
      // §ML-LINUX（2026-12-06）：Linux 也宣告（hub、打洞、QoS 在 Linux 的 VR 場次都跑過）；macOS 照舊不宣告。
      // 條件和 /launch 的接受同一個函式（vr/vr_link_bind.h）
      if (::vr::multilink::flat_ml_advertise(::vr::multilink::flat_ml_platform_supported, config::vr.multilink == config::vr_t::multilink_e::disabled)) {
        vr_caps |= VIPLE_VR_SERVER_CAP_FLAT_ML;
      }
      // §FLAT-FRUC-SRV（2026-12-01）：平面串流 server 協力補幀（host 編碼前算向量、隨影像送出）。Windows 用 D3D11、Linux 用 Vulkan
      // compute；其他平台、或目前的編碼器與擷取給不出向量時不設這個位元
      if (video::flat_fruc_srv_usable()) {
        vr_caps |= VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV;
      }
#ifdef _WIN32
      // §HOTSPOT-FLAT（2026-11-18）：平面（2D）場次也收頭盔的熱點資訊、讓無線網卡連上去，給 MP-QUIC 當第二條路徑。
      // 和 pcvr 無關；只有 Windows 有連熱點的實作
      if (config::vr.hotspot_autoconnect) {
        vr_caps |= VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT;
      }
#endif
#if defined(__linux__)
      // §HOTSPOT-LINUX（2026-12-07）：Linux 經 NetworkManager 加入頭盔熱點。NetworkManager 在、polkit 允許、有無線網卡才宣告
      // （結果快取 30 秒）；不宣告時平面場次不收熱點資訊，VR 場次照樣收、回 UNSUPPORTED。
      if (config::vr.hotspot_autoconnect && platf::linux_hotspot::available()) {
        vr_caps |= VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT;
      }
#endif
      // §HOTSPOT-ADAPT（2026-11-20）：回報熱點加入狀態（S2C HOTSPOT_STATUS）、收 C2S HOTSPOT_STATE。每個平台都宣告：
      // 沒有連熱點功能的平台回 UNSUPPORTED，頭盔不必空等
      vr_caps |= VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS;
      // §VR-AV1-DEFAULT（2026-12-17）：一張卡的 VR 預設用 AV1。預設只宣告 VIPLE_VR_SERVER_CAP_VR_AV1_HOLD（2.1.28 起的 client 才認得）；
      // 舊位元 VIPLE_VR_SERVER_CAP_VR_AV1 要設定明寫 vr_av1 = enabled 才加：2.0.417 的頭盔認得它，卻不會在丟幀後停送，
      // 丟一張之後畫面可能一路花到場次結束（12-03 配戴的桌球與拳擊各發生一次）。
      // 條件和下面 vr_negotiate 的 server_av1 是同一個函式（vr/vr_av1_policy.h），兩邊不會說不一樣的話。
      const bool vr_av1_ok = ::vr::av1_allowed(config::vr.av1, video::active_av1_mode, video::active_encoder_is_nvenc(), ::vr::av1_capture_supported);
      vr_caps |= ::vr::av1_server_caps(config::vr.av1, vr_av1_ok);
#ifdef _WIN32
      // §VR-DUAL-AV1：Windows、AV1 允許、擷取支援 AV1、主機未停用雙卡，且兩張實際編碼卡 av1_support 皆為 1 才宣告 0x8000；
      // 內部快取確保單卡主機不建 CUDA context、雙卡主機查到明確結果後不再重複查詢（查不到 -1 不快取、下次再查）。
      {
        ::vr::dualgpu::dual_av1_server_cap_inputs_t cap_in;
        cap_in.is_windows = true;
        cap_in.av1_allowed = vr_av1_ok;
        cap_in.capture_supports_av1 = ::vr::av1_capture_supported;
        cap_in.host_dual_enabled = (vr_caps & VIPLE_VR_SERVER_CAP_PCVR) != 0 && dual_gpu_enabled_in_config();
        if (cap_in.is_windows && cap_in.av1_allowed && cap_in.capture_supports_av1 && cap_in.host_dual_enabled) {
          int dev0 = -1, dev1 = -1;
          if (platf::win_vr::av1_on_dual_gpus_cached(&cap_in.gpus_usable, &dev0, &dev1, &cap_in.gpu0_av1, &cap_in.gpu1_av1)) {
            cap_in.dual_av1_failed = ::vr::dualgpu::dual_av1_failures().any_failed(dev0, dev1);
          }
        }
        if (::vr::dualgpu::should_advertise_dual_av1(cap_in)) {
          vr_caps |= VIPLE_VR_SERVER_CAP_DUAL_AV1;
        }
      }
#endif
      tree.put("root.VipleStreamVR", vr_caps);
      tree.put("root.VipleStreamVRProto", VIPLE_VR_PROTO_VERSION);
    }

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
    tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    // §PERF-1113-R2（A2）：網卡在這裡列舉一次，MAC、下面的 NetworkInterface 清單、VPN／區網位址清單共用。
    // 原本一次 HTTPS 請求列舉三遍（各約 15 ms），而 HTTPS 伺服器只有一條處理執行緒。
    std::string mac_address = "00:00:00:00:00:00";
    std::vector<platf::advertised_interface> net_ifaces;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      net_ifaces = platf::enum_net_interfaces(net::addr_to_normalized_string(local_endpoint.address()), mac_address);
    } else {
      net_ifaces = platf::enum_net_interfaces();
    }
    tree.put("root.mac", mac_address);

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    } else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    uint32_t codec_mode_flags = SCM_H264;
    if (video::yuv444_offered(0)) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::yuv444_offered(1)) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if (video::active_hevc_mode >= 3) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
      if (video::yuv444_offered(1)) {
        codec_mode_flags |= SCM_HEVC_REXT10_444;
      }
    }
    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::yuv444_offered(2)) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if (video::active_av1_mode >= 3) {
      codec_mode_flags |= SCM_AV1_MAIN10;
      if (video::yuv444_offered(2)) {
        codec_mode_flags |= SCM_AV1_HIGH10_444;
      }
    }
    if (pyrowave::is_available()) {
      codec_mode_flags |= SCM_PYROWAVE_MAIN8 | SCM_PYROWAVE_MAIN10 | SCM_PYROWAVE_444_8 | SCM_PYROWAVE_444_10;
    }
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);
    // §PERF-1113-R2（A12）：值變了才印（另外每 10 分鐘補印一次）
    if (serverinfo_diag_gate.should_log(std::format("{:x}/{}/{}", codec_mode_flags, (int) video::active_hevc_mode, (int) video::active_av1_mode))) {
      BOOST_LOG(info) << "[VIPLE-DIAG] ServerCodecModeSupport=0x" << std::hex << codec_mode_flags << std::dec
                      << " (hevc_mode=" << video::active_hevc_mode
                      << " av1_mode=" << video::active_av1_mode
                      << " MaxLumaHEVC=" << (video::active_hevc_mode > 1 ? "1869449984" : "0") << ")";
    }

    // VipleStream: expose STUN-discovered public endpoint for NAT traversal
    {
      auto stun_ep = stun::get_endpoint();
      if (stun_ep.valid()) {
        tree.put("root.StunEndpoint", stun_ep.to_string());
        tree.put("root.StunNatType", stun_ep.nat_type == stun::NAT_SYMMETRIC ? "symmetric" : "punchable");
      }
    }

    auto current_appid = proc::proc.running();
    tree.put("root.PairStatus", pair_status);
    tree.put("root.currentgame", current_appid);
    tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");

    // §M.2 (2026-06-16) — expose session owner info in serverinfo so the
    // client can distinguish "busy by device X" from "orphan session
    // (no owner, reclaimable)".  Wire-compat-safe: vanilla Moonlight
    // ignores unknown XML elements.
    if (current_appid > 0) {
      auto owner_uuid = proc::proc.running_owner_uuid();
      auto owner_name = proc::proc.running_owner_name();
      // §M.2-SELF（2026-11-14）：告訴 client「這個 session 是不是你自己的」。
      // SessionOwnerUuid 是配對紀錄的編號（server 配對時產生的），client 卻拿它和自己的 uniqueid 比——兩個本來就不是同一種
      // 東西，永遠不相等。結果是用熱鍵離開串流（session 留在 host）再進來，client 一律跳「<自己的名字> 正在使用這台主機，
      // 要接管嗎」（/launch 與 /resume 本身認得同一張憑證，一直都放行，錯的只有這個提示）。
      //   - SessionOwnedByCaller：憑證對得上擁有者就是 1（新的 client 看這一欄）；
      //   - 同時把 SessionOwnerUuid 換成對方在這個請求裡帶來的 uniqueid：已經發佈的 client 照舊拿它和自己的 uniqueid 比，
      //     這樣不必更新 client 也會判斷成「是自己」。別的裝置問到的仍是配對紀錄的編號。
      // 身分只看 TLS 憑證（caller_uuid_for）；uniqueid 參數只回填給帶它來的那個請求，而且只接受十六進位與連字號。
      bool owned_by_caller = false;
      if (const auto caller_uuid = caller_uuid_for(request); !caller_uuid.empty() && caller_uuid == owner_uuid) {
        owned_by_caller = true;
        const auto query = request->parse_query_string();
        if (const auto it = query.find("uniqueid"s); it != std::end(query)) {
          const std::string &id = it->second;
          const bool sane = !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
            return std::isxdigit(c) || c == '-';
          });
          if (sane) {
            owner_uuid = id;
          }
        }
      }
      tree.put("root.SessionOwnerUuid", owner_uuid);
      tree.put("root.SessionOwnerName", owner_name);
      tree.put("root.SessionOwnedByCaller", owned_by_caller ? 1 : 0);
    }

    // VipleStream §H.4 — expose host primary display mode(s) so the client
    // can filter its resolution dropdown / clamp selections that exceed what
    // the host display physically supports.  Upstream Sunshine omits these
    // elements entirely; vanilla Moonlight's client parser treats them as
    // optional, so adding them is wire-compat-safe.
    //
    // §H.4-SWITCH（2026-10-01）：開了 display device 設定（dd）且 output_name
    // 對得到一台已啟用裝置時，串流開始前 server 本來就會把該裝置切到 client
    // 要求的模式，所以此時回報「目前模式」會把 client 錯夾到閒置模式（例：VDD
    // 閒置 1080p180 → 1440p／4K 被壓成 1080p）。改回報該裝置可切換的最高模式
    // （面積最大，同面積取最高 Hz），並加 <DisplayModeSwitchable>1。目標裝置未
    // 啟用、列舉不到或非 Windows 時退回原本行為。
    {
      bool advertised_switchable = false;
#ifdef _WIN32
      const auto &dd_cfg = config::video.dd;
      if (dd_cfg.configuration_option != config::video_t::dd_t::config_option_e::disabled &&
          dd_cfg.resolution_option != config::video_t::dd_t::resolution_option_e::disabled &&
          !config::video.output_name.empty()) {
        if (const auto best = best_switchable_mode_for_output(config::video.output_name)) {
          pt::ptree mode;
          mode.put("Width", best->width);
          mode.put("Height", best->height);
          mode.put("RefreshRate", best->refresh_hz);
          tree.add_child("root.DisplayMode", mode);
          tree.put("root.DisplayModeSwitchable", 1);
          advertised_switchable = true;
          // §PERF-1113-R2（A12）：內容變了才印。比較的內容不含 from_cache——它每 10 秒就翻一次，不算改變
          if (serverinfo_res_gate.should_log(std::format("switchable/{}/{}x{}@{}/{}", best->display_name, best->width, best->height, best->refresh_hz, best->mode_count))) {
            BOOST_LOG(info) << "[VIPLE-RES] /serverinfo advertising switchable max of "
                            << best->display_name << ": " << best->width << "x" << best->height
                            << " @ " << best->refresh_hz << "Hz (" << best->mode_count << " modes"
                            << (best->from_cache ? ", cached" : "") << ")";
          }
        }
      }
#endif
      if (!advertised_switchable) {
        // §PERF-1113-R2（A12）：先收起來，整組內容和上次不同才印
        std::string res_key = "primary";
        std::vector<std::string> res_modes;
#ifdef _WIN32
        // §LOGDROP-1127：和上面的 switchable 查詢共用退避；失敗期間不再呼叫 display_device
        display_device::EnumeratedDeviceList enumerated;
        if (dd_query_backoff.allow()) {
          enumerated = display_device::enumerate_devices();
          if (enumerated.empty()) {
            dd_query_backoff.note_failure("display enumeration returned no devices");
          } else {
            dd_query_backoff.note_success();
          }
        }
#else
        const auto enumerated = display_device::enumerate_devices();
#endif
        for (const auto &device : enumerated) {
          if (!device.m_info || !device.m_info->m_primary) {
            continue;  // skip inactive / non-primary outputs
          }
          const auto &res = device.m_info->m_resolution;
          const double refresh = std::visit(
            [](auto &&val) -> double {
              using V = std::decay_t<decltype(val)>;
              if constexpr (std::is_same_v<V, display_device::Rational>) {
                return val.m_denominator ? static_cast<double>(val.m_numerator) / val.m_denominator : 60.0;
              } else {
                return static_cast<double>(val);
              }
            },
            device.m_info->m_refresh_rate);
          const int refresh_hz = static_cast<int>(std::lround(refresh > 0.0 ? refresh : 60.0));
          pt::ptree mode;
          mode.put("Width", res.m_width);
          mode.put("Height", res.m_height);
          mode.put("RefreshRate", refresh_hz);
          tree.add_child("root.DisplayMode", mode);
          res_modes.push_back(std::format("{}x{} @ {}Hz", res.m_width, res.m_height, refresh_hz));
          res_key += '/';
          res_key += res_modes.back();
        }
        if (serverinfo_res_gate.should_log(res_key)) {
          for (const auto &mode_text : res_modes) {
            BOOST_LOG(info) << "[VIPLE-RES] /serverinfo advertising primary display current mode: " << mode_text;
          }
        }
      }
    }

    // §BROWSER-SCREEN：瀏覽器預設跟螢幕一樣大；主機只能用處理器編碼時頁面要自己選小一點
    if (video::active_encoder_is_software()) {
      tree.put("root.SoftwareEncoder", 1);
    }

    // VipleStream §MP-ADV — 廣告伺服器所有可用介面 IP，供客戶端
    // MP-QUIC 多路徑探測。客戶端會從中篩選可達的 IP，為每個可達
    // 的 client-NIC × server-IP 組合建立 QUIC path。舊客戶端的
    // XML parser 會忽略未知元素，不影響相容性。
    // §VR-MULTILINK：多連線的 client 也靠這份清單找「和它每張網卡同子網路的 server 位址」
    if (config::stream.mpquic_enabled || config::vr.multilink != config::vr_t::multilink_e::disabled) {
      for (const auto &iface : net_ifaces) {
        pt::ptree node;
        node.put("Address", iface.address);
        node.put("Name", iface.name);
        node.put("Type", iface.type);
        tree.add_child("root.NetworkInterface", node);
      }
    }
    // §VPN-ADDR（2026-10-21）：VPN 介面（Tailscale 等）的位址一律廣告，不受上面兩個開關影響。client 記下來，離開區網時
    // （頭盔帶出門）用它連；本來 client 只記得區網、熱點與公網位址，Tailscale 連得通卻顯示離線
    // §LAN-PREF（2026-11-08）：區網位址（有線先、Wi-Fi 後；只收私有 IPv4）也一律廣告。client 平常用 Tailscale 連進來時，
    // LocalIP 回的是 Tailscale 位址，它從不知道 host 在區網的位址，回到家也一直繞 Tailscale（頭盔實測：控制通道綁在
    // Tailscale 上，家用 Wi-Fi 一暫停就跟著斷 18 秒）。client 看到這份清單、區網連得通就改走區網
    {
      std::vector<std::string> lan_wired, lan_wifi;
      for (const auto &iface : net_ifaces) {
        if (iface.type == "vpn") {
          tree.add("root.VipleStreamVpnAddress", iface.address);
          continue;
        }
        if (iface.type != "ethernet" && iface.type != "wifi") {
          continue;
        }
        boost::system::error_code ec;
        const auto a = boost::asio::ip::make_address_v4(iface.address, ec);
        if (ec) {
          continue;
        }
        const auto b = a.to_bytes();
        const bool priv = b[0] == 10 || (b[0] == 172 && (b[1] & 0xF0) == 16) || (b[0] == 192 && b[1] == 168);
        if (priv) {
          (iface.type == "ethernet" ? lan_wired : lan_wifi).push_back(iface.address);
        }
      }
      for (const auto &a : lan_wired) {
        tree.add("root.VipleStreamLanAddress", a);
      }
      for (const auto &a : lan_wifi) {
        tree.add("root.VipleStreamLanAddress", a);
      }
    }

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients() {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      // VipleStream §M.1 — admin flag for the multi-user takeover dashboard.
      named_cert_node["is_admin"] = named_cert.is_admin;
      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

#if defined(__linux__)
  /// §VR-LINUX-STEAM：VR 關著時編排器的維護執行緒沒在跑，委託 /applist 每 60 秒以上在背景檢查一次 Steam 收藏庫
  /// 有沒有新裝或移除的遊戲（掃磁碟、重建清單都不在 HTTPS 這條執行緒上做）。
  void maybe_refresh_linux_steam_list() {
    static std::atomic<int64_t> last_check_ms {0};
    static std::atomic<bool> running {false};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
    int64_t prev = last_check_ms.load(std::memory_order_relaxed);
    if (prev != 0 && now_ms - prev < 60'000) {
      return;
    }
    if (!last_check_ms.compare_exchange_strong(prev, now_ms, std::memory_order_relaxed)) {
      return;
    }
    if (running.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    try {
      std::thread([]() {
        try {
          proc::refresh_steam_if_changed();
        } catch (...) {
        }
        running.store(false, std::memory_order_release);
      }).detach();
    } catch (...) {
      running.store(false, std::memory_order_release);
      last_check_ms.store(0, std::memory_order_relaxed);
    }
  }
#endif

  template <class T>
  void applist(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
               std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);
#if defined(__linux__)
    maybe_refresh_linux_steam_list();
#endif

    pt::ptree tree;

    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto &apps = tree.add_child("root", pt::ptree {});

    apps.put("<xmlattr>.status_code", 200);

    // VipleStream 2.0 §VR M1b V5（S1-16、§D.12）：只在 vr_pcvr=enabled 時有 VR app（disabled／stub 時 ctx_t
    // 的 vr_* 欄位恆為空，輸出與 M1b 之前逐字相同）。標準清單不含 vr_class；`?vr=1` 且 pcvr 可用時加上。
    auto args = request->parse_query_string();
    bool want_vr = false;
    if (config::vr.pcvr == config::vr_t::pcvr_e::enabled) {
      auto it = args.find("vr"s);
      want_vr = it != std::end(args) && it->second == "1" && ::vr::platform::pcvr_available();
    }

    // §LOCNAMES：client 帶 locnames=1（可與 vr=1 併存）才在每款 <App> 裡多輸出 <AliasName lang="…">。
    // 沒帶這個參數時不要輸出任何新元素，舊 client（與原版 Moonlight）看到的回應要跟以前逐位元組相同。
    // 別名只讀 ctx_t 裡掃描時存好的資料，這支 handler 不讀檔。
    bool want_locnames = false;
    {
      auto it = args.find("locnames"s);
      want_locnames = it != std::end(args) && it->second == "1";
    }

    // §VR-UNIFY：這一行在清單送出時記一次。客戶端大約每 30 秒抓一次，所以這行也大約 30 秒一次。
    int unify_total = 0;
    int unify_vr_only = 0;
    int unify_vr_optional = 0;
    int unify_unknown_cats = 0;
    int unify_hidden_flat = 0;  // §VR-FLAT-HIDE
    int unify_no_steam = 0;  // §NO-STEAM

    // §APPS-LOCK／§VR-LIST-FRESH：get_apps() 回傳副本。清單可能在別的執行緒被換掉（Web UI 存檔、Steam 的狀態變了）
    const auto apps_now = proc::proc.get_apps();
#ifdef _WIN32
    const bool no_steam = !viple::steam::installed();  // §NO-STEAM
#else
    constexpr bool no_steam = false;
#endif
    for (auto &proc : apps_now) {
      if (proc.vr_class && !want_vr) {
        continue;
      }
      if (no_steam && viple::steam::app_needs_steam(proc.cmd, proc.detached)) {
        ++unify_no_steam;
        continue;
      }
      pt::ptree app;

      app.put("IsHdrSupported"s, video::active_hevc_mode == 3 ? 1 : 0);
      app.put("AppTitle"s, proc.name);
      app.put("ID", proc.id);

      // VipleStream H Phase 2: provenance + Steam metadata.
      //
      // These tags are *additive* to the standard NVIDIA GameStream
      // applist schema — vanilla Moonlight ignores unknown elements,
      // so vanilla ↔ VipleStream remains wire-compatible.  VipleStream
      // clients consume them for:
      //   - "manual entries pin to top" sort behaviour (any entry
      //     without <Source> is treated as a hand-curated apps.json
      //     row and gets sorted before auto-imported ones).
      //   - Recently-Played / Most-Played sort modes (lastPlayed +
      //     playtime).
      //   - Future profile-aware filtering (steamOwners list).
      //
      // Empty / zero values are *omitted* rather than emitted so the
      // common case (manual app, no Steam metadata) doesn't bloat the
      // XML payload — and absence of <Source> is exactly what the
      // client comparator looks for to identify a manual entry.
      if (!proc.source.empty()) {
        app.put("Source"s, proc.source);
      }
      if (!proc.steam_app_id.empty()) {
        app.put("SteamAppId"s, proc.steam_app_id);
      }
      if (!proc.steam_owners.empty()) {
        std::string owners;
        for (size_t i = 0; i < proc.steam_owners.size(); ++i) {
          if (i > 0) owners += ",";
          owners += proc.steam_owners[i];
        }
        app.put("SteamOwners"s, owners);
      }
      if (proc.steam_last_played > 0) {
        app.put("LastPlayed"s, std::to_string(proc.steam_last_played));
      }
      if (proc.steam_playtime_minutes > 0) {
        app.put("Playtime"s, std::to_string(proc.steam_playtime_minutes));
      }
      if (proc.vr_class || !proc.vr_launch_url.empty()) {
        app.put("IsVr"s, 1);
      }

      // §VR-UNIFY：<VrKind>only|optional。平面 app 不輸出這個元素（舊 client 只看 IsVr，多一個元素無害）。
      // manifest 的分類 54 沒有快取時先當 optional（classify 的 unknown），背景查完下次清單才會變成 only。
      // 這裡不呼叫 curl。
      {
        auto cat54 = vr::kind::cat54_e::unknown;
        if (!proc.vr_class && proc.vr_launch_url.starts_with("steam://launch/")) {
          if (!vr::storecats::app_id_ok(proc.steam_app_id)) {
            ++unify_unknown_cats;
          } else if (const auto cat = vr::storecats::vr_only(proc.steam_app_id)) {
            cat54 = *cat ? vr::kind::cat54_e::yes : vr::kind::cat54_e::no;
          } else {
            ++unify_unknown_cats;
          }
        }
        // §VR-LIST-FRESH：商店說 VR Only、還沒進 vrmanifest 的遊戲（rungameid 網址、沒有手把覆寫；process.cpp 已經查過
        // 商店快取才會列成這樣）也是 only。分類的規則在 vr::list_fresh::entry_kind()，平面 /launch 的拒絕用同一個。
        const auto kind = vr::list_fresh::entry_kind(proc.vr_class, proc.vr_launch_url, proc.vr_pad, cat54);
        // §VR-FLAT-HIDE（使用者 2026-12-05：「平面的串流，在主機的遊戲選單不應該出現純VR遊戲」）：沒帶 vr=1 的清單
        // （平面 client、原版 Moonlight，或頭盔連上來但這台 host 的 PCVR 現在不能用）不列只能用 VR 玩的遊戲——
        // vrmanifest＋商店分類 54 認出來的、與只靠商店認出來的都算。分類還沒查到時是 optional，照列，
        // 背景查完後下一次清單才消失。用 app id 直接啟動的路徑由 /launch 擋（同一個條件）。
        // vr_pcvr 沒開時 process.cpp 不標任何 VR 欄位，這裡每一筆都是 flat：不藏、不擋，和沒有 VR 功能時一樣。
        if (vr::list_fresh::flat_blocked(kind) && !want_vr) {
          ++unify_hidden_flat;
          continue;
        }
        if (kind == vr::kind::result_e::only) {
          app.put("VrKind"s, "only"s);
          ++unify_vr_only;
        } else if (kind == vr::kind::result_e::optional) {
          app.put("VrKind"s, "optional"s);
          ++unify_vr_optional;
        }
      }

      // §LOCNAMES：整理規則（lang 白名單、合法 UTF-8、去控制字元、去重、最多 32 個、照 lang 排序）在 locnames_policy。
      // 名稱裡的 XML 特殊字元由 ptree 寫出時跳脫；lang 已驗證只含 [a-z0-9_]，直接放屬性。
      if (want_locnames && !proc.loc_names.empty()) {
        for (const auto &alias : locnames_policy::sanitize_aliases(proc.name, proc.loc_names)) {
          pt::ptree node;
          node.put("<xmlattr>.lang", alias.lang);
          node.put_value(alias.name);
          app.push_back(std::make_pair("AliasName", std::move(node)));
        }
      }

      apps.push_back(std::make_pair("App", std::move(app)));
      ++unify_total;
    }

    // 客戶端每 30 秒抓一次清單：數字有變才印，避免洗 log
    {
      static std::atomic<std::uint64_t> last_unify_sig {~0ull};
      const std::uint64_t sig = (static_cast<std::uint64_t>(unify_total) << 48) ^ (static_cast<std::uint64_t>(unify_vr_only) << 32) ^
                                (static_cast<std::uint64_t>(unify_vr_optional) << 16) ^ static_cast<std::uint64_t>(unify_unknown_cats) ^
                                (static_cast<std::uint64_t>(unify_hidden_flat) << 8) ^ (static_cast<std::uint64_t>(unify_no_steam) << 12) ^ (want_vr ? 1ull << 63 : 0ull);
      if (last_unify_sig.exchange(sig) != sig) {
        BOOST_LOG(info) << "[VIPLE-VR-UNIFY] apps total="sv << unify_total
                        << " vrOnly="sv << unify_vr_only
                        << " vrOptional="sv << unify_vr_optional
                        << " unknownCats="sv << unify_unknown_cats
                        << " vrList="sv << (want_vr ? 1 : 0)
                        << " hiddenVrOnly="sv << unify_hidden_flat
                        << " hiddenNoSteam="sv << unify_no_steam;
      }
    }
  }

  // ── VipleStream 2.0 §VR（M1a）：/launch、/resume 的 VR 協商（docs/vr_protocol.md §4.2、
  //    docs/vr_architecture.md §3.6）。錯誤一律沿用既有的 XML status_code／status_message，
  //    status_message 以 VipleVr.h 的錯誤碼字串開頭、後接 ": 說明"。─────────────────────

  /// 這次 /launch 或 /resume 是否要求 VR（有 vr 參數且不是 "0"；vr=2 之類交給解析報錯）
  bool is_vr_request(const args_t &args) {
    auto it = args.find("vr"s);
    return it != std::end(args) && it->second != "0";
  }

  /// 寫 VR 錯誤回應並記 [VIPLE-VR-SESSION]
  void put_vr_error(pt::ptree &tree, bool is_resume, int status, const char *code, const std::string &detail) {
    // §REVIEW-1215 SV-R029：detail 會帶 client 送來、已解過百分比編碼的 vr* 參數值；寫 log 前把控制字元換成 \xNN，
    // 不讓它多出偽造的 log 行。只影響 log，回給 client 的 status_message 照舊（不截短、不改字）。
    std::string log_detail;
    log_detail.reserve(detail.size());
    for (const char c : detail) {
      const auto u = static_cast<unsigned char>(c);
      if (u < 0x20 || u == 0x7f) {
        static constexpr char hex[] = "0123456789abcdef";
        log_detail += "\\x";
        log_detail += hex[u >> 4];
        log_detail += hex[u & 0xf];
      } else {
        log_detail += c;
      }
    }
    BOOST_LOG(info) << "[VIPLE-VR-SESSION] rejected "sv << (is_resume ? "/resume"sv : "/launch"sv)
                    << ": "sv << status << ' ' << code << ": "sv << log_detail;
    if (is_resume) {
      tree.put("root.resume", 0);
    } else {
      tree.put("root.gamesession", 0);
    }
    tree.put("root.<xmlattr>.status_code", status);
    tree.put("root.<xmlattr>.status_message", std::string(code) + ": " + detail);
  }

  /**
   * @brief 步驟 1–3：relay 路徑、停用、參數解析。放在任何副作用（takeover、收殘留
   *        session、configure_display）之前。
   * @return 解析好的參數；失敗時已寫好錯誤回應並回傳 nullopt。
   */
  template<class T>
  std::optional<::vr::launch_params_t> vr_precheck(pt::ptree &tree, const args_t &args, bool is_resume) {
    // 1. relay 走 localhost 的 HTTP 路由：M1a 的 VR 視訊強制 RTP/UDP，不支援經 relay／tunnel
    if constexpr (std::is_same_v<T, SimpleWeb::HTTP>) {
      put_vr_error(tree, is_resume, 400, VIPLE_VR_ERR_TRANSPORT_UNSUPPORTED, "VR video requires a direct RTP/UDP connection; relay/tunnel transport is not supported yet");
      return std::nullopt;
    }

    // 2. 平台不支援（非 Windows）或 vr_pcvr=disabled
    if (!::vr::platform_supported()) {
      put_vr_error(tree, is_resume, 403, VIPLE_VR_ERR_DISABLED, "PCVR is not supported on this host platform");
      return std::nullopt;
    }
    if (config::vr.pcvr == config::vr_t::pcvr_e::disabled) {
      put_vr_error(tree, is_resume, 403, VIPLE_VR_ERR_DISABLED, "PCVR is disabled on this host (vr_pcvr=disabled)");
      return std::nullopt;
    }

    // 3. 嚴格解析 vr* 參數
    auto result = ::vr::parse_launch_params([&args](std::string_view name) -> std::optional<std::string> {
      auto it = args.find(std::string {name});
      if (it == std::end(args)) {
        return std::nullopt;
      }
      return it->second;
    });
    if (!result.params) {
      put_vr_error(tree, is_resume, 400, VIPLE_VR_ERR_BAD_PARAMS, result.error);
      return std::nullopt;
    }

    return result.params;
  }

  /**
   * @brief VR 獨佔：有別的 client 的 VR session（進行中或 /launch 後的預約）時回 503 VR_BUSY。
   *        放在 §M.1 擁有權判斷之前，admin／takeover 也不能搶走進行中的 VR session。
   * @return true 表示已拒絕。
   */
  bool vr_reject_if_busy(pt::ptree &tree, const std::string &caller_uuid, bool is_resume) {
    if (!::vr::busy_for(caller_uuid)) {
      return false;
    }
    // §M1b §F.5：`--vr-selftest` 執行期間持有 VR 預約（owner=selftest），所有 /launch 都在這裡被擋下
    if (::vr::selftest::running()) {
      put_vr_error(tree, is_resume, 503, VIPLE_VR_ERR_BUSY, "selftest running on this host");
      return true;
    }
    put_vr_error(tree, is_resume, 503, VIPLE_VR_ERR_BUSY, "another device's VR session is active on this host (caller uuid=" + (caller_uuid.empty() ? "<unknown>"s : caller_uuid) + ")");
    return true;
  }

  /**
   * @brief §VR-FOVEA-TILES：這組 /launch 參數會不會改成每眼兩塊影像，以及每塊多大。協商（vr_negotiate）與
   *        encoder 探測（vr_shape_of）用同一個判斷：client 懂分塊、真的 driver、要注視點、算圖比一塊大得夠多。
   *        大小照 client 帶的 vrFoveaTiles（設定頁的小／中／大），沒帶才用 vr_fovea_tiles；vr_fovea_tiles＝disabled 時
   *        一律不分塊。tier_out：實際用的檔位（給 log）。render_scale_pct：這一場實際要用的算圖比例（0＝用設定檔的
   *        §VR-RSCALE-AUTO 值；自動調降過時要和 driver 回給遊戲的尺寸一致，否則注視點那塊的密度會對不上）。
   */
  ::vr::fovea::tiles_t vr_tiles_of(const ::vr::launch_params_t &params, int *tier_out = nullptr, int *render_w_out = nullptr, int *render_h_out = nullptr, int render_scale_pct = 0) {
    // host 設成 disabled＝一律不分塊（總開關）；否則照 client 選的大小，client 沒帶才用 host 的值
    const int tier = config::vr.fovea_tiles <= 0 ? 0 : (params.fovea_tiles_req >= 0 ? params.fovea_tiles_req : config::vr.fovea_tiles);
    if (tier_out) {
      *tier_out = tier;
    }
    if (!(params.caps & VIPLE_VR_CLIENT_CAP_FOVEA_TILES) || config::vr.pcvr != config::vr_t::pcvr_e::enabled || params.fovea <= 100 || tier <= 0) {
      return {};
    }
    const int pct = render_scale_pct > 0 ? render_scale_pct : ::vr::rscale::base_pct_for(params.eye_width);
    const int render_w = ::vr::fovea::render_width(params.eye_width, pct, config::vr.render_target_max);
    // §REVIEW-1111：高度用和寬度同一個倍率。driver 回報給遊戲的建議算圖尺寸是用寬度算出的單一倍率；原本這裡兩軸各自封頂，
    // 每眼不是正方形、只有一軸碰到上限時，協商出去的 tile_render_h 和遊戲實際交出的貼圖高度不一樣，注視點那塊的垂直密度就不是 1:1。
    const int render_h = params.eye_width > 0 ? (int) ((int64_t) params.eye_height * render_w / params.eye_width) & ~1 : 0;
    if (render_w_out) {
      *render_w_out = render_w;
    }
    if (render_h_out) {
      *render_h_out = render_h;
    }
    return ::vr::fovea::compute_tiles(params.eye_width, params.eye_height, render_w, render_h, tier);
  }

  /**
   * @brief 步驟 5–7：codec 交集（vr/vr_codec_offer.h：照 vrCodecs 挑，一卡一眼時改 HEVC）、recovery 模式、
   *        session GUID。必須在 probe_encoders 之後呼叫（codec 與 intra refresh 能力看這次探測）。
   * @return 協商結果；失敗時已寫好錯誤回應並回傳 nullptr。
   */
  std::shared_ptr<const ::vr::negotiated_t> vr_negotiate(pt::ptree &tree, const ::vr::launch_params_t &params, const std::string &caller_uuid, bool is_resume, int render_scale_pct = 0, uint32_t steam_appid = 0, const std::string &app_key = {}) {
    const bool server_hevc = video::active_hevc_mode >= 2;
    // §VR-AV1（2026-12-02）：NVENC 的 AV1 有 VR intra refresh；client 只在頭盔 AV1 硬解可用時才會送這一位。
    // §VR-AV1-DEFAULT（2026-12-17）：預設就收 AV1（vr_av1 = auto），條件同 /serverinfo。這次不能用時看 client 有沒有另外提 HEVC
    //（下面的 fallback_choice）：有就用 HEVC，沒有才回 400。
    const bool server_av1 = ::vr::av1_allowed(config::vr.av1, video::active_av1_mode, video::active_encoder_is_nvenc(), ::vr::av1_capture_supported);

    auto neg = std::make_shared<::vr::negotiated_t>();
    neg->params = params;
    // §VR-DUAL-OFFER：先照 vrCodecs 挑（vr/vr_codec_offer.h 的 first_choice；PyroWave、AV1、HEVC、H.264 的順序跟以前一樣）。
    // §PYROWAVE-VR：client 只在使用者選了 PyroWave 時才送那一位，所以排最前面。is_available() 第一次呼叫會建 Vulkan 裝置，
    // 跟以前一樣只在 client 要 PyroWave 時才問
    const ::vr::codec_offer::server_codecs_t server_codecs {(params.codecs & VIPLE_VR_CODEC_PYROWAVE) != 0 && pyrowave::is_available(), server_av1, server_hevc};
    uint32_t codec_choice = ::vr::codec_offer::first_choice(params.codecs, server_codecs);
    if (codec_choice == 0) {
      // §VR-AV1-DEFAULT：client 照較早的 /serverinfo 選了 AV1，這次卻不能用（換了編碼卡、AV1 探測失敗、剛把 AV1 關掉）。
      // client 以 vrDualCodecs 提過 HEVC 就用 HEVC：回 400 的話它不會改格式重試，整場開不起來
      codec_choice = ::vr::codec_offer::fallback_choice(params.codecs, params.dual_codecs, server_codecs);
      if (codec_choice != 0) {
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] codec HEVC instead of AV1: AV1 is not available for this session (mode="sv << ::vr::av1_mode_name(config::vr.av1)
                        << " av1_mode="sv << video::active_av1_mode << " nvenc="sv << (video::active_encoder_is_nvenc() ? 1 : 0)
                        << "; HEVC offered by vrDualCodecs)"sv;
      }
    }
    switch (codec_choice) {
      case VIPLE_VR_CODEC_PYROWAVE:
        neg->codec = ::vr::codec_e::pyrowave;
        break;
      case VIPLE_VR_CODEC_AV1:
        neg->codec = ::vr::codec_e::av1;
        break;
      case VIPLE_VR_CODEC_HEVC:
        neg->codec = ::vr::codec_e::hevc;
        break;
      case VIPLE_VR_CODEC_H264:
        neg->codec = ::vr::codec_e::h264;
        break;
      default:
        put_vr_error(tree, is_resume, 400, VIPLE_VR_ERR_CODEC_LIMIT, std::format("no common codec (client vrCodecs=0x{:x}, server supports {}; av1={})", params.codecs, server_hevc ? "hevc,h264"sv : "h264"sv, server_av1));
        return nullptr;
    }
    // §VR-DUAL-OFFER：client 收得了「HEVC＋一幀兩張」——舊 client 是 vrCodecs＝HEVC 時帶 vrDual=1；新 client 選了 AV1 時另帶
    // vrDualCodecs（HEVC 那一位）。下面的一卡一眼判斷都看這個值
    const uint32_t client_dual_mask = ::vr::codec_offer::dual_mask(params.codecs, params.dual, params.dual_codecs);
    const bool client_dual_hevc = (client_dual_mask & VIPLE_VR_CODEC_HEVC) != 0;
    const bool client_cap_dual_av1 = (params.caps & VIPLE_VR_CLIENT_CAP_DUAL_AV1) != 0;
    // §VR-DUALGPU（2026-12-10）：client 選的模式（auto｜on｜off）與這一場的效能退回開關
    const bool client_dual_on = params.dual_gpu == ::vr::dual_gpu_req_e::on;
    const ::vr::dualgpu::client_mode_e client_dual_mode =
      params.dual_gpu == ::vr::dual_gpu_req_e::on ? ::vr::dualgpu::client_mode_e::on :
      params.dual_gpu == ::vr::dual_gpu_req_e::off ? ::vr::dualgpu::client_mode_e::off :
                                                      ::vr::dualgpu::client_mode_e::automatic;
    neg->pcvr = config::vr.pcvr == config::vr_t::pcvr_e::enabled;  // M1b V5：enabled 才是真的 SteamVR 串流
    BOOST_LOG(info) << "[VIPLE-VR-DUAL] client mode="sv << ::vr::dual_gpu_req_name(params.dual_gpu);
    // §VR-COMPAT：這款遊戲的相容性紀錄（server 自己設定目錄裡的檔＋記憶體裡的 buildid，不讀使用者可寫的檔）
    const ::vr::compat::lookup_t compat_l = ::vr::compat::lookup(steam_appid);
    // §DUAL-RULES（2026-12-17）：/resume 兩個平台都照進行中那一場當初的決定（走哪條路、一張還是兩張卡），不重新判斷
    const std::optional<::vr::orchestrator::session_path_t> running = is_resume ? ::vr::orchestrator::current_session_path() : std::nullopt;
    // 一張還是兩張卡：輸入在這裡組一次，AV1 的預判與下面的正式判斷都呼叫 evaluate()（vr/vr_dualgpu_negotiate.h）
    ::vr::dualgpu::negotiate_env_t dual_env;
    dual_env.base.client_dual = client_dual_hevc;
    dual_env.base.client_mode = client_dual_mode;
    dual_env.base.pcvr = neg->pcvr;
    dual_env.base.host_disabled = config::vr.dual_gpu_auto ? std::string() : "vr_dual_gpu is disabled"s;
    dual_env.base.steam_appid = steam_appid;
    dual_env.base.auto_all_games = viple_vr_ipc::kAutoDualAllGames;
    dual_env.base.known_game = ::vr::dualgpu::find(steam_appid) != nullptr;
    dual_env.records = compat_l.ctx(client_dual_on);
    // §VR-DUAL-AUTO：現在環境的指紋（協商就知道的部分；兩張卡名稱／驅動版本由 evaluate() 補）。
    // buildid 只用記憶體快取（協商執行緒不讀使用者可寫的檔案）：還沒快取到時指紋對不上任何紀錄，
    // 「自動」照舊的行為，下一次開始才用得上量測。
    dual_env.fp_context.buildid = compat_l.buildid;
    dual_env.fp_context.panel_hz = params.hz;
    dual_env.fp_context.eye_w = params.eye_width;
    dual_env.fp_context.eye_h = params.eye_height;
    dual_env.has_fp_context = neg->pcvr && steam_appid != 0;
    // §VR-DUAL-AV1：一卡一眼 AV1 的決策輸入（不看顯卡型號或名單；只有條件全成立時才查兩張卡的 av1_support）
    ::vr::dualgpu::dual_av1_inputs_t dual_av1_in;
    dual_av1_in.client_chose_av1 = neg->codec == ::vr::codec_e::av1;
    dual_av1_in.client_cap_dual_av1 = client_cap_dual_av1;
    dual_av1_in.capture_supports_av1 = ::vr::av1_capture_supported;
    bool use_dual_av1 = false;
    ::vr::dualgpu::dual_av1_decision_t dual_av1_dec = ::vr::dualgpu::decide_dual_av1(dual_av1_in);
#if defined(__linux__)
    dual_env.linux_host = true;
    dual_env.query_gpus = []() {
      return platf::linux_vr::probe_dual_gpu().pair;
    };
    dual_env.query_linux_game = [&]() {  // §AUTO-ALL：「自動」＋沒有已知設定的遊戲才會問
      ::vr::win_runtime::decision_t d;
      d.use = ::vr::compat::linux_auto_dual_allowed(steam_appid, &d.reason, &d.code);
      return d;
    };
#elif defined(_WIN32)
    const bool win_direct_shortcut = steam_appid != 0 && ::vr::shortcuts::direct_for(config::vr.shortcuts, std::to_string(steam_appid));
    const auto win_rt_mode = config::vr.windows_runtime_path;
    const bool win_rt_mode_enabled = win_rt_mode != ::vr::win_runtime::mode_e::disabled;
    if (!win_rt_mode_enabled && dual_env.base.host_disabled.empty()) {
      dual_env.base.host_disabled = "vr_windows_runtime_path is disabled"s;  // Windows 的一卡一眼只在 runtime 路徑上
    }
    // allow_auto＝遊戲表上沒有時讀遊戲資料夾建自動設定檔（resolve_game 自己快取 30 秒）
    auto eval_win_rt = [&](bool for_dual, ::vr::codec_e codec, bool allow_auto, bool dual_av1 = false, bool ignore_steamvr = false) -> ::vr::win_runtime::decision_t {
      ::vr::win_runtime::resolved_game_t resolved;
      if (win_rt_mode_enabled && neg->pcvr && steam_appid != 0 && !win_direct_shortcut) {
        resolved = platf::win_vr::resolve_game(steam_appid, {}, allow_auto);
      }
      ::vr::win_runtime::decision_inputs_t wi;
      wi.mode_enabled = win_rt_mode_enabled;
      wi.pcvr = neg->pcvr;
      wi.steam_appid = steam_appid;
      wi.direct_shortcut = win_direct_shortcut;
      wi.hevc = codec == ::vr::codec_e::hevc;
      wi.av1 = codec == ::vr::codec_e::av1;
      wi.dual_eye = for_dual;
      wi.dual_av1 = dual_av1;
      wi.game = resolved.game();
      wi.game_why = resolved.reject_reason;
      wi.game_code = resolved.reject_code;
      return platf::win_vr::runtime_decide(wi, ignore_steamvr);
    };
    dual_env.query_gpus = []() {
      return platf::win_vr::query_gpu_pair();
    };
    dual_env.query_runtime = [&](bool hevc) {
      return eval_win_rt(true, hevc ? ::vr::codec_e::hevc : neg->codec, true, false);
    };
    dual_env.query_runtime_codec = [&](bool hevc, bool dual_av1) {
      return eval_win_rt(true, hevc ? ::vr::codec_e::hevc : neg->codec, true, dual_av1);
    };
    // §VR-DUAL-AV1：只在 client 選 AV1、宣告 0x800、主機允許雙卡、且確實有兩張可用 NVIDIA 卡時才查 av1_support，避免單卡機或舊 client 多建 CUDA context
    int dual_av1_dev[2] = {-1, -1};
    if (dual_av1_in.client_chose_av1 && dual_av1_in.capture_supports_av1 && dual_av1_in.client_cap_dual_av1 &&
        neg->pcvr && client_dual_mode != ::vr::dualgpu::client_mode_e::off &&
        dual_env.base.host_disabled.empty() && steam_appid != 0 &&
        dual_env.query_gpus().usable) {
      std::string av1_err;
      if (platf::win_vr::av1_on_dual_gpus(&dual_av1_dev[0], &dual_av1_dev[1], &dual_av1_in.gpu0_av1, &dual_av1_in.gpu1_av1, &av1_err)) {
        dual_av1_in.dual_av1_failed = ::vr::dualgpu::dual_av1_failures().any_failed(dual_av1_dev[0], dual_av1_dev[1]);
      }
    }
    dual_av1_dec = ::vr::dualgpu::decide_dual_av1(dual_av1_in);
    // §T53：SteamVR 正在跑，但它是上一場 leftover 留下來的遊戲帶起來的（或 client 帶了 vrForce=1），
    // 而且不收掉就會用不了雙卡／我們的 runtime → 先收掉留下來的遊戲與 SteamVR，等它退出再往下做 codec 與雙卡判斷。
    // 使用者自己的 SteamVR、有其他 VR 場次、原本就會走 SteamVR 的路徑都不動。
    if (!is_resume && !running && win_rt_mode_enabled) {
      const auto svr_now = ::vr::orchestrator::steamvr_status();
      if (svr_now.pid != 0) {
        const auto lo = ::vr::orchestrator::leftover_watch();
        const auto conflicts = ::vr::platform::cached_conflicts();
        const auto bs = ::vr::bridge::status();
        bool physical_headset = bs.other_hmd == VRIPC_OTHER_HMD_PRESENT || conflicts.kind == "other-hmd" || conflicts.kind == "vd-streamer";
        if (conflicts.vr_app_running && conflicts.running_app_id != ::vr::platform::k_steamvr_app_id &&
            std::find(lo.appids.begin(), lo.appids.end(), conflicts.running_app_id) == lo.appids.end()) {
          physical_headset = true;  // SteamVR 上有別的 VR 遊戲在跑：可能是使用者自己戴實體頭盔在玩
        }
        ::vr::win_runtime::stop_steamvr_inputs_t stop_in;
        stop_in.steamvr_running = true;
        stop_in.runtime_needed = true;
        stop_in.force = params.force;
        stop_in.other_vr_session = svr_now.active_session || ::vr::busy_for(caller_uuid);
        stop_in.leftover_watch = lo.active;
        stop_in.steamvr_after_watch = lo.steamvr_started_after_watch;
        stop_in.physical_headset = physical_headset;
        auto stop_dec = ::vr::win_runtime::decide_stop_steamvr(stop_in);
        if (stop_dec.stop) {
          // 沒有 SteamVR 擋著時，這一場會不會用我們的 runtime／一卡一眼（跟下面正式判斷同一組條件，只是忽略 SteamVR）
          ::vr::dualgpu::negotiate_env_t probe_env = dual_env;
          probe_env.query_runtime = [&](bool hevc) {
            return eval_win_rt(true, hevc ? ::vr::codec_e::hevc : neg->codec, true, false, true);
          };
          probe_env.query_runtime_codec = [&](bool hevc, bool dual_av1) {
            return eval_win_rt(true, hevc ? ::vr::codec_e::hevc : neg->codec, true, dual_av1, true);
          };
          auto dual_uses_runtime = [&](bool hevc, bool dual_av1) {
            const ::vr::dualgpu::negotiate_result_t pr = ::vr::dualgpu::evaluate(probe_env, hevc, dual_av1);
            return pr.decision.dual && pr.runtime.use;
          };
          bool dual_rt_ok = false;
          if (neg->codec == ::vr::codec_e::hevc) {
            dual_rt_ok = dual_uses_runtime(true, false);
          } else if (neg->codec == ::vr::codec_e::av1) {
            if (dual_av1_dec.use_av1) {
              dual_rt_ok = dual_uses_runtime(false, true);
            }
            if (!dual_rt_ok && client_dual_hevc && server_hevc) {
              dual_rt_ok = dual_uses_runtime(true, false);
            }
          }
          const bool single_rt_ok = win_rt_mode == ::vr::win_runtime::mode_e::enabled &&
                                    eval_win_rt(false, neg->codec, dual_env.base.known_game || client_dual_on, false, true).use;
          // 相容性階梯：兩條 runtime 步驟都被這款遊戲的先前的失敗紀錄擋下時，這一場原本就會走 SteamVR，不收 SteamVR
          ::vr::compat::avail_list_t probe_avail;
          probe_avail[(int) ::vr::compat::step_e::dual] = {dual_rt_ok, ""};
          const ::vr::win_runtime::decision_t probe_rt_step = ::vr::win_runtime::runtime_step_avail(win_rt_mode, {single_rt_ok, ""});
          probe_avail[(int) ::vr::compat::step_e::runtime] = {probe_rt_step.use, probe_rt_step.reason};
          probe_avail[(int) ::vr::compat::step_e::steamvr] = {true, ""};
          const auto probe_choice = ::vr::compat::choose(probe_avail, compat_l.ctx(client_dual_on));
          const bool probe_ladder_steamvr = probe_choice.any && probe_choice.step == ::vr::compat::step_e::steamvr;
          stop_in.runtime_needed = ::vr::win_runtime::should_use_runtime(win_rt_mode, dual_rt_ok, dual_rt_ok, single_rt_ok, probe_ladder_steamvr);
          stop_dec = ::vr::win_runtime::decide_stop_steamvr(stop_in);
        }
        if (stop_dec.stop) {
          BOOST_LOG(info) << "[VIPLE-VR-ORCH] steamvr left over from an earlier launch: stopping it before choosing the runtime (reason="
                          << stop_dec.reason << ')';
          const auto stop_t0 = std::chrono::steady_clock::now();
          const bool stopped = ::vr::orchestrator::stop_leftover_steamvr_before_launch(params.force);
          const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_t0).count();
          BOOST_LOG(stopped ? info : warning) << "[VIPLE-VR-ORCH] steamvr left over from an earlier launch: "
                                              << (stopped ? "stopped" : "still running") << " (reason=" << stop_dec.reason << ") ms=" << stop_ms;
        }
      }
    }
    // 一卡一眼兩張卡各開一個 NVENC：若雙卡 AV1 三項條件全成立（decide_dual_av1），維持 AV1 走雙卡；
    // 否則退回既有的 HEVC 協商路徑（不退單卡），並在 log 寫明原因
    std::optional<::vr::dualgpu::decision_t> av1_kept;  ///< 留在 AV1 時，「改成 HEVC 也走不成」的真正原因
    if (!running && neg->codec == ::vr::codec_e::av1) {
      if (dual_av1_dec.use_av1) {
        const ::vr::dualgpu::negotiate_result_t assumed_av1 = ::vr::dualgpu::evaluate(dual_env, false, true);
        if (::vr::dualgpu::dual_if_hevc(dual_env, assumed_av1)) {
          use_dual_av1 = true;
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] codec AV1 for one GPU per eye: "sv << dual_av1_dec.reason
                          << " (devices="sv << dual_av1_dev[0] << '/' << dual_av1_dev[1]
                          << " av1="sv << dual_av1_in.gpu0_av1 << '/' << dual_av1_in.gpu1_av1
                          << " appid="sv << steam_appid << ')';
        } else {
          av1_kept = assumed_av1.decision;
        }
      }
      if (!use_dual_av1 && client_dual_hevc) {
        const ::vr::dualgpu::negotiate_result_t assumed = ::vr::dualgpu::evaluate(dual_env, true);
        const bool dual_if_hevc = ::vr::dualgpu::dual_if_hevc(dual_env, assumed);
        if (::vr::codec_offer::switch_to_hevc(VIPLE_VR_CODEC_AV1, client_dual_mask, server_hevc, dual_if_hevc)) {
          neg->codec = ::vr::codec_e::hevc;
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] codec HEVC instead of AV1: "sv << dual_av1_dec.reason
                          << " (devices="sv << dual_av1_dev[0] << '/' << dual_av1_dev[1]
                          << " av1="sv << dual_av1_in.gpu0_av1 << '/' << dual_av1_in.gpu1_av1
                          << " appid="sv << steam_appid
                          << (params.dual_codecs != 0 ? ", offered by vrDualCodecs"sv : ""sv) << ')';
        } else if (dual_if_hevc) {
          BOOST_LOG(info) << "[VIPLE-VR-DUAL] one GPU per eye would apply with HEVC, but "sv
                          << ::vr::codec_offer::keep_reason(client_dual_mask, server_hevc) << "; staying on AV1 with one GPU"sv;
        } else if (server_hevc && !assumed.decision.dual) {
          av1_kept = assumed.decision;
        }
      }
    } else if (running && running->win_runtime && running->dual_eye && neg->codec == ::vr::codec_e::av1) {
      // §VR-DUAL-OFFER／§VR-DUAL-AV1：/resume 接回一卡一眼的那一場；若雙卡 AV1 條件全成立就維持 AV1，否則切回 HEVC
      if (dual_av1_dec.use_av1) {
        use_dual_av1 = true;
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] /resume of a one-GPU-per-eye session: keeping AV1 ("sv << dual_av1_dec.reason << ')';
      } else if (::vr::codec_offer::switch_to_hevc(VIPLE_VR_CODEC_AV1, client_dual_mask, server_hevc, true)) {
        neg->codec = ::vr::codec_e::hevc;
        BOOST_LOG(info) << "[VIPLE-VR-DUAL] /resume of a one-GPU-per-eye session: codec HEVC instead of AV1 ("sv << dual_av1_dec.reason << ')';
      }
    }
#endif
#if defined(__linux__)
    // §REVIEW-1204 U002#1：Linux 的 PCVR 場次（pcvr＝enabled 且 vr_linux_capture 開著）一律走 VXR1 擷取＋NvencCuda
    // （platform/linux/misc.cpp 的 display()），那支編碼器只出 HEVC。協商成 H.264（client 只帶 H.264，或 hevc_mode 關掉）
    // 時以前照收，整場送 HEVC 給 H.264 解碼器＝黑畫面、server 沒有錯誤 log；PyroWave 同樣接不到擷取的畫面。這裡明確拒絕。
    // 不改 display_linux_vr 的 is_codec_supported：探測會把「H.264 不支援」當成整顆編碼器失敗，HEVC 也一起被判掉。
    // pcvr 用設定值判斷；網路測試（bench）只在 Windows 合成，Linux 不會走到這裡；
    // AV1 在 Linux 已被上面的 av1_capture_supported 擋掉。
    if (neg->pcvr && config::vr.linux_capture && neg->codec != ::vr::codec_e::hevc) {
      put_vr_error(tree, is_resume, 400, VIPLE_VR_ERR_CODEC_LIMIT, std::format("Linux VR capture encodes HEVC only (negotiated {}; client vrCodecs=0x{:x}, server hevc={})", ::vr::codec_name(neg->codec), params.codecs, server_hevc));
      return nullptr;
    }
#endif

    const bool server_intra = video::last_encoder_probe_supported_vr_intra_refresh;
    // PyroWave 每幀都是 intra，沒有 intra-refresh wave 可做（LOSS 照 IDR 路徑走，encoder 本來就每幀 IDR）
    // §VR-AV1-LOSS：AV1 在 idr_wait 政策下協商成 recovery=idr（client 丟幀後停送到 IDR）
    // 政策只在這裡讀一次，這一場從協商到編碼都用同一個值（場次進行中改設定，下一場才生效）
    neg->av1_recovery = config::vr.av1_recovery;
    if (use_dual_av1 && (neg->av1_recovery == ::vr::av1_recovery_e::wave || neg->av1_recovery == ::vr::av1_recovery_e::rfi_hold)) {
      // §VR-DUAL-AV1：雙卡 AV1 必須兩眼同步以 IDR 恢復，不可跑部分刷新波（避免只有一眼恢復）。
      // rfi_hold（預設）也換掉：NVENC 的 AV1 作廢太多張時各自改送 IDR，兩個編碼器會不會同一張一起改還沒有兩張 AV1 卡能驗
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] AV1 dual-GPU overrides recovery policy "sv << ::vr::av1_recovery_name(neg->av1_recovery)
                      << " -> idr_hold (both eyes recover on IDR together)"sv;
      neg->av1_recovery = ::vr::av1_recovery_e::idr_hold;
    }
    neg->recovery_intra = ::vr::recovery_intra_for(neg->codec == ::vr::codec_e::av1, neg->codec == ::vr::codec_e::pyrowave,
                                                   (params.caps & VIPLE_VR_CLIENT_CAP_RECOVERY_INTRA) != 0, server_intra, neg->av1_recovery);
    neg->loss_hold = ::vr::loss_hold_for(neg->codec == ::vr::codec_e::av1, neg->recovery_intra, neg->av1_recovery);
    if (neg->codec == ::vr::codec_e::av1) {
      BOOST_LOG(info) << "[VIPLE-VR-SESSION] av1 mode="sv << ::vr::av1_mode_name(config::vr.av1)
                      << " policy="sv << ::vr::av1_recovery_name(neg->av1_recovery)
                      << " recovery="sv << (neg->recovery_intra ? "intra"sv : "idr"sv) << (neg->loss_hold ? " lossHold=1"sv : ""sv);
    }
    neg->ir_frames = config::vr.intra_refresh_frames;
    neg->safety_ms = config::vr.intra_refresh_safety_ms;
    neg->guid = uuid_util::uuid_t::generate().string();
    neg->owner_uuid = caller_uuid;
    // §VR-MULTILINK：雙方都支援才啟用
    neg->multilink = (params.caps & VIPLE_VR_CLIENT_CAP_MULTILINK) && config::vr.multilink != config::vr_t::multilink_e::disabled;
    neg->haptic_redundancy = config::vr.haptic_redundancy;
    // §VR-GAZE-FOVEA：三方同時成立才啟用：client 支援 gaze + gaze fovea、server 開啟 vr_gaze_fovea、pcvr 模式、vrFovea > 100
    neg->gaze_fovea = (params.caps & VIPLE_VR_CLIENT_CAP_GAZE_FOVEA) &&
                      (params.caps & VIPLE_VR_CLIENT_CAP_GAZE) &&
                      config::vr.gaze_fovea &&
                      neg->pcvr &&
                      (params.fovea > 100);
    // §VR-DUAL-EYE／§VR-DUALGPU：左右眼各一段位元流（一卡一眼）。只用 HEVC。注視點只以分塊的形式並用
    // （client 要宣告 DUAL_TILES），協力向量要 client 宣告 DUAL_MV（§VR-DUAL-MV）。
    // 規則在 vr/vr_dualgpu_decision.h（§DUAL-RULES）。
    // §VR-COMPAT（docs/specs/vr_compat_ladder.md）：相容性階梯——dual／runtime／steamvr 三步各自「可不可用」，再由
    // vr::compat::choose() 照這款遊戲（appid＋Steam buildid）的紀錄挑第一個沒失敗過的（dual 的紀錄 evaluate() 已經看過）；
    // Windows vr_windows_runtime_path = auto 下，單卡 runtime 不單獨選為第一階（只當一卡一眼同一次啟動退回用）。
    std::optional<::vr::compat::choice_t> compat_choice;
    ::vr::compat::avail_list_t compat_avail;
    ::vr::dualgpu::decision_t dual_dec;
    std::optional<::vr::dualgpu::negotiate_result_t> dual_eval;  ///< §VR-DUAL-AUTO：最後一次正式 evaluate 的指紋與兩筆紀錄（log／遲滯持久化用）
    [[maybe_unused]] ::vr::win_runtime::decision_t wd_dual;  ///< Windows：runtime 路徑收不收這一場的一卡一眼（沒問時 reason 說明為什麼沒問）
    [[maybe_unused]] ::vr::win_runtime::decision_t wd_single;
    if (running) {
      bool warn = false;
      dual_dec = ::vr::dualgpu::resume_decision({running->dual_eye, running->gpu_reason}, dual_env.base, neg->codec == ::vr::codec_e::hevc, &warn, use_dual_av1);
      if (warn) {
        BOOST_LOG(warning) << "[VIPLE-VR-DUAL] "sv << dual_dec.reason_text;
      }
    } else {
      ::vr::dualgpu::negotiate_result_t r = ::vr::dualgpu::evaluate(dual_env, neg->codec == ::vr::codec_e::hevc, use_dual_av1);
      dual_dec = r.decision;
      dual_eval = r;
      wd_dual = r.runtime;
#ifdef _WIN32
      if (av1_kept && neg->codec == ::vr::codec_e::av1 && !dual_dec.dual) {
        // 留在 AV1 是因為改成 HEVC 也用不成兩張卡：說那個原因，不說「需要 HEVC」
        dual_dec = *av1_kept;
        wd_dual.reason = "dual-GPU VR does not apply: " + dual_dec.reason_text;
      }
      if (win_rt_mode == ::vr::win_runtime::mode_e::enabled) {
        wd_single = eval_win_rt(false, neg->codec, dual_env.base.known_game || client_dual_on);
      }
#endif
      if (!neg->bench && neg->pcvr && steam_appid != 0) {
        compat_avail[(int) ::vr::compat::step_e::dual] = {dual_dec.dual, dual_dec.reason_text};
#if defined(__linux__)
        compat_avail[(int) ::vr::compat::step_e::runtime] = {true, ""};
        compat_avail[(int) ::vr::compat::step_e::steamvr] = {false, "no SteamVR path on Linux"};
#elif defined(_WIN32)
        const ::vr::win_runtime::decision_t rt_step = ::vr::win_runtime::runtime_step_avail(win_rt_mode, wd_single);
        compat_avail[(int) ::vr::compat::step_e::runtime] = {rt_step.use, rt_step.reason};
        compat_avail[(int) ::vr::compat::step_e::steamvr] = {true, ""};
#endif
        compat_choice = ::vr::compat::choose(compat_avail, compat_l.ctx(client_dual_on));
      }
    }
    neg->dual_eye = dual_dec.dual;
    if (client_dual_hevc || client_cap_dual_av1 || client_dual_mode != ::vr::dualgpu::client_mode_e::automatic) {
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] decision "sv << (dual_dec.dual ? "dual"sv : "single"sv) << " appid="sv << steam_appid
                      << " code="sv << (int) dual_dec.code << " reason="sv << dual_dec.reason_text
                      << (dual_dec.dual ? (std::string(" codec=") + std::string(::vr::codec_name(neg->codec)) +
                                           (use_dual_av1 ? " av1=on" : std::string(" av1=off (") + dual_av1_dec.reason + ")")) :
                                          std::string());
    }
#ifdef _WIN32
    // §VR-WIN-RUNTIME（異色瞳 Windows M1/M2）：這一場走不走「我們的 runtime＋CUDA 編碼」。只在這裡決定一次（RTSP 與編排器都照
    // neg->win_runtime），不成立就照舊走 SteamVR。網路測試在 /launch 之後才標 bench，那裡會把這個值清掉
    // （§VR-WIN-DUAL：跟上面一卡一眼的判斷用同一份 /resume 快照）
    if (running) {
      // /resume 接回進行中的那一場：照它當初的決定（判斷裡有會變的狀態，重算可能跟編排器不同路），也不看設定鍵現在的值
      neg->win_runtime = running->win_runtime;
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] /resume keeps the running session's path: "sv << (running->win_runtime ? "runtime path"sv : "steamvr"sv);
    } else {
      const bool ladder_steamvr = compat_choice && compat_choice->any && compat_choice->step == ::vr::compat::step_e::steamvr;
      neg->win_runtime = ::vr::win_runtime::should_use_runtime(win_rt_mode, neg->dual_eye, wd_dual.use, wd_single.use, ladder_steamvr);
      if (win_rt_mode_enabled) {
        const std::string &rt_reason = neg->win_runtime ? std::string("ok") :
                                       (win_rt_mode == ::vr::win_runtime::mode_e::automatic) ?
                                         wd_dual.reason :
                                       (ladder_steamvr && compat_choice && (!compat_choice->skipped.empty() || !compat_choice->reason.empty())) ?
                                         ("compatibility ladder: " + (compat_choice->skipped.empty() ? compat_choice->reason : compat_choice->skipped)) :
                                         wd_single.reason;
        BOOST_LOG(info) << "[VIPLE-VR-WINRT] decision "sv << (neg->win_runtime ? "runtime path"sv : "steamvr"sv)
                        << " mode="sv << ::vr::win_runtime::mode_name(win_rt_mode)
                        << " appid="sv << steam_appid
                        << " codec="sv << ::vr::codec_name(neg->codec) << (neg->dual_eye ? " dual=1"sv : ""sv)
                        << " reason="sv << rt_reason;
      }
      if (neg->win_runtime) {
        if (const auto svr = ::vr::orchestrator::steamvr_status(); svr.pid != 0 && svr.started_by_us && !svr.active_session) {
          BOOST_LOG(info) << "[VIPLE-VR-WINRT] idle SteamVR pid=" << svr.pid
                          << " (started by VipleStream, no active session) does not block runtime path; precheck will ask it to quit";
        }
      }
    }
    // §VR-WIN-DUAL：Windows 自動的一卡一眼只在 runtime 路徑上。若因為某些條件沒走 runtime 路徑，退回單路走 SteamVR
    if (!neg->win_runtime && neg->dual_eye) {
      neg->dual_eye = false;
      dual_dec = {false, VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "one GPU per eye needs the runtime path, which this session does not use"};
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] decision changed to single: one GPU per eye needs the runtime path, which this session does not use"sv;
    }
#endif
    // §VR-ENC-OFFLOAD：兩張卡差太多（或這台主機量過比較快）時，弱卡只編右眼（pick_two_gpu_way）。
    // 協商照樣是「一幀兩張影像」，但編排時不放分眼 layer（遊戲只在強卡畫兩眼，右眼搬到第二張卡編碼）。
    bool encode_offload = false;
#if defined(__linux__) || defined(_WIN32)
    if (neg->dual_eye) {
      encode_offload = running ? running->encode_offload :
                                 platf::linux_vr::dual_test_encode_offload().value_or(dual_eval && dual_eval->two_way == ::vr::dualgpu::way_e::offload);
    }
#endif
    neg->encode_offload = encode_offload;
    if (neg->encode_offload) {
      BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] two pictures per frame, no split-eye layer; right eye will encode on the second GPU";
    }
    // §VR-HUD：用一張卡的原因，三種模式都填（每秒的 STATS 帶給頭盔的狀態面板）；走成兩張時是 0
    neg->gpu_reason = neg->dual_eye ? 0 : dual_dec.code;
    // §VR-DUAL-AUTO：每一場一行——選了什麼（最終值，含 Windows runtime 路徑改判之後）、為什麼、兩筆紀錄的數字。
    // /resume 不印（進行中那一場在開場時印過了）。「啟用」「關閉」照樣印：選了什麼說得出就好，紀錄不影響它們。
    if (!running && neg->pcvr && steam_appid != 0) {
      const char *chosen = neg->encode_offload ? "offload" : neg->dual_eye ? "split" : "one";
      const ::vr::dualgpu::record_t *rec_one = dual_eval && dual_eval->rec_one ? &*dual_eval->rec_one : nullptr;
      const ::vr::dualgpu::record_t *rec_split = dual_eval && dual_eval->rec_two ? &*dual_eval->rec_two : nullptr;
      BOOST_LOG(info) << ::vr::dualgpu::format_auto_choice_line(steam_appid, chosen, dual_dec.reason_text, rec_one, rec_split);
      // §VR-DUAL-AUTO 遲滯：上次「自動」選了什麼要留下來（只有「自動」、而且選擇真的變了才寫檔；
      // 寫檔走相容性紀錄的原子寫入，在協商執行緒上，不在擷取／編碼執行緒上）
      if (dual_eval && dual_eval->has_fp && client_dual_mode == ::vr::dualgpu::client_mode_e::automatic) {
        const bool now_dual = neg->dual_eye;
        const auto now_way = !now_dual ? ::vr::dualgpu::way_e::one : neg->encode_offload ? ::vr::dualgpu::way_e::offload : ::vr::dualgpu::way_e::split;
        if (now_dual != dual_eval->prev_auto_dual) {
          std::string persist_err;
          const bool ok = ::vr::compat::update_record(::vr::compat::store_path(), steam_appid, [now_way](::vr::compat::game_record_t &gr) {
            gr.dual_records.has_last_auto = true;
            gr.dual_records.last_auto = now_way;
          }, &persist_err);
          if (!ok) {
            BOOST_LOG(warning) << "[VIPLE-VR-DUAL-AUTO] could not save the automatic choice for appid=" << steam_appid << ": " << persist_err;
          }
        }
      }
    }
    // §VR-DUALGPU（2026-12-10）：client 選 on 且有提兩路解碼卻沒走成一卡一眼 → VR 通道建好後另外送 NOTICE 7
    if (client_dual_mode == ::vr::dualgpu::client_mode_e::on && !neg->dual_eye && (client_dual_hevc || client_cap_dual_av1)) {
      neg->dual_gpu_unavailable_reason = dual_dec.code;
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] client asked on, single GPU used (notice reason="sv << (int) dual_dec.code << "): "sv << dual_dec.reason_text;
    }
    // §VR-COMPAT：這一場實際走哪一步（一行，給相容性紀錄對照）
    if (compat_choice && compat_choice->any) {
#ifdef _WIN32
      const char *applied = neg->dual_eye && neg->win_runtime ? "dual" : neg->win_runtime ? "runtime" : "steamvr";
#else
      const char *applied = neg->dual_eye ? "dual" : "runtime";
#endif
      ::vr::compat::log_choice(steam_appid, compat_l, *compat_choice, applied);
    }
    // §VR-RFI（2026-12-08）：Linux 的 PCVR 場次（VXR1 擷取＋NvencCuda，單卡與一卡一眼都是）丟張後不跑 intra refresh 波，
    // 下一張直接改參考丟張之前那張（reference frame invalidation），一張就是恢復點；做不到時退回 IDR。
    // 12-08 配戴連 Linux host（只有家用 Wi-Fi 一條連線，每 10 秒 2～4 張補不回來）：等 8 張的波跑完才恢復顯示，
    // 每次停 65～175 ms，使用者看到「幾秒頓一下」。波本身是有效的（丟一張、波結束後跟完整串流逐點相同），慢在它要 8 張。
    // client 不用改：它拿到的波長是 1（neg->client_ir_frames()）。
    // §VR-AV1-RFI（2026-12-23）：AV1 的停送場次在 vr_av1_recovery = rfi_hold、client 認得恢復幀時走同一條路
    const bool av1_hold_rfi = neg->codec == ::vr::codec_e::av1 &&
                              ::vr::hold_rfi_for(neg->loss_hold, (params.caps & VIPLE_VR_CLIENT_CAP_HOLD_RFI) != 0, neg->av1_recovery);
    const bool rfi_codec = neg->codec == ::vr::codec_e::hevc || av1_hold_rfi;
#if defined(__linux__)
    if (neg->recovery_intra && rfi_codec && config::vr.pcvr == config::vr_t::pcvr_e::enabled && config::vr.linux_capture) {
      neg->rfi = true;
      BOOST_LOG(info) << "[VIPLE-VR-RFI] loss recovery: reference invalidation (IDR when the lost range is too long), client irFrames=1"sv;
    }
#elif defined(_WIN32)
    // §VR-WIN-RUNTIME：Windows 走 runtime 路徑的場次用的是同一份 NvencCuda，恢復方式比照 Linux
    if (neg->win_runtime && neg->recovery_intra && rfi_codec) {
      neg->rfi = true;
      BOOST_LOG(info) << "[VIPLE-VR-RFI] loss recovery (Windows runtime path): reference invalidation (IDR when the lost range is too long), client irFrames=1"sv;
    } else if (!neg->win_runtime && neg->recovery_intra && rfi_codec &&
               config::vr.pcvr == config::vr_t::pcvr_e::enabled &&
               video::active_encoder_is_nvenc() &&
               video::last_encoder_probe_supported_ref_frames_invalidation) {
      // §VR-RFI：Windows 走 SteamVR 的 PCVR 場次（D3D11 NVENC）；stub（桌面擷取測試）與 AMD／Intel 編碼器照舊
      neg->rfi = true;
      BOOST_LOG(info) << "[VIPLE-VR-RFI] loss recovery (SteamVR path): reference invalidation (IDR when the lost range is too long), client irFrames=1"sv;
    }
#endif
    neg->hold_rfi = neg->rfi && av1_hold_rfi;
    if (neg->av1_recovery == ::vr::av1_recovery_e::rfi_hold && neg->codec == ::vr::codec_e::av1) {
      BOOST_LOG(info) << "[VIPLE-VR-RFI] av1 rfi_hold: "sv
                      << (neg->hold_rfi ? "holdRfi=1 (the client resumes on the frame after the invalidation)"sv :
                          !av1_hold_rfi ? "not used, the client does not announce it or cannot hold frames - IDR recovery"sv :
                                          "not used, this path or encoder cannot invalidate references - IDR recovery"sv);
    }
    // §VR-DUAL-TILES、§VR-SINGLE-TILES：注視點在這個平台、這種場次能做到哪裡（vr/vr_dual_tiles.h）。走我們自己的 runtime 的場次沒有
    // driver 做注視點，由 CUDA 編碼器自己分塊（單卡與一卡一眼都是，HEVC 與 AV1 同一份版面）：Linux 一律是，Windows 是 runtime 路徑。
    // Windows 走 SteamVR 的場次照舊由 driver 做
#ifdef _WIN32
    const bool cuda_capture_host = neg->win_runtime;
#elif defined(__linux__)
    constexpr bool cuda_capture_host = true;
#else
    constexpr bool cuda_capture_host = false;
#endif
    uint32_t fovea_caps = params.caps;
#if defined(__linux__) || defined(_WIN32)
    if (cuda_capture_host && !::vr::dual_tiles::client_shows(neg->dual_eye, fovea_caps) && platf::linux_vr::dual_test_assume_tiles()) {
      // 開發機的模擬頭盔不宣告分塊、也不帶 vrFovea：一併補上（小檔位、200%），主機端才走得到分塊。
      // dual-test.conf：Linux 在擷取 socket 同一個目錄，Windows 在 server 的 protected 設定目錄 <install>\config\vr
      fovea_caps |= VIPLE_VR_CLIENT_CAP_FOVEA_TILES | VIPLE_VR_CLIENT_CAP_DUAL_TILES;
      neg->params.caps = fovea_caps;
      if (neg->params.fovea <= 100) {
        neg->params.fovea = 200;
      }
      if (neg->params.fovea_tiles_req < 0) {
        neg->params.fovea_tiles_req = 1;
      }
      BOOST_LOG(warning) << "[VIPLE-VR-DUAL] dual-test.conf assume_dual_tiles=1: treating the client as able to show foveation tiles"sv
                         << (neg->dual_eye ? " with two pictures"sv : ""sv) << " (it may draw them wrong)"sv;
    }
#endif
    const ::vr::dual_tiles::plan_t fovea_plan = ::vr::dual_tiles::plan(cuda_capture_host, neg->dual_eye, fovea_caps);
    const int fovea_asked = neg->params.fovea;  // §VR-HUD：協商前要求的中央密度（下面會被改成實際做的）
    if (!fovea_plan.fovea_allowed && (neg->params.fovea > 100 || neg->gaze_fovea)) {
      BOOST_LOG(info) << "[VIPLE-VR-FOVEA] foveation off: "sv << fovea_plan.why << " (client asked "sv << params.fovea << "%)"sv;
    }
    if (!fovea_plan.fovea_allowed) {
      neg->params.fovea = 100;
      neg->gaze_fovea = false;
    }
    if (neg->dual_eye) {
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] two pictures per frame: "sv << params.eye_width << 'x' << params.eye_height << " per eye"sv;
    }
    // §VR-RSCALE-RT：走我們自己的 runtime（單顯卡、一卡一眼）的場次，比例在這裡重查一次：呼叫端帶進來的是 SteamVR 那份記憶，
    // 而到這裡才知道走哪條路、一張還是兩張卡。下面的分塊尺寸與編排器下發的建議尺寸都照這個值。
    // §VR-DUAL-TILES-RSCALE（2026-12-07）：一卡一眼的分塊要遊戲畫得比串流大（至少 1.25 倍）才有原生清晰的注視點可裁。
    // 雙卡每張只畫一眼，2160@72 兩卡實測只用三到四成（2160@144 才到頂），所以 90 Hz 以下基準自動拉到 150%
    // （照樣受 vr_render_target_max 封頂）；不必使用者手改 vr_render_scale_pct。量到撐不住時自動調整照樣可以往下降。
    if (cuda_capture_host && neg->pcvr && !is_resume && !app_key.empty()) {
      const auto path = neg->dual_eye ? ::vr::rscale::path_e::runtime_two_gpus : ::vr::rscale::path_e::runtime_one_gpu;
      const int configured = config::vr.render_scale_pct;
      const bool would_tile = fovea_plan.tiles_allowed && ::vr::rscale::tiles_floor_wanted(path, params.hz, configured) &&
                              vr_tiles_of(neg->params, nullptr, nullptr, nullptr, ::vr::rscale::k_tiles_floor_pct).on;
      neg->render_base_pct = ::vr::rscale::base_pct(path, params.eye_width, params.hz, configured, config::vr.render_target_max, would_tile);
      // §VR-TILES-LEARN（2026-12-22）：其他場次（90 Hz 以上、單顯卡）預設 100% 永遠分不了塊。不直接拉高（不知道這張卡撐不撐得住），
      // 把上限放到 150%、從設定值開始：量到放得下，下一次啟動才升上去
      if (fovea_plan.tiles_allowed) {
        neg->render_tiles_goal = ::vr::rscale::tiles_goal(path, params.eye_width, params.hz, configured, config::vr.render_target_max, config::vr.render_scale_auto, [&](int pct) {
          return vr_tiles_of(neg->params, nullptr, nullptr, nullptr, pct).on;
        });
        if (neg->render_tiles_goal.goal > 0) {
          neg->render_base_pct = neg->render_tiles_goal.goal;
        }
      }
      neg->render_pct = ::vr::rscale::preview_pct(::vr::rscale::memory_key(app_key, path, params.hz), neg->render_base_pct, neg->render_tiles_goal);
      render_scale_pct = neg->render_pct;
      BOOST_LOG(info) << "[VIPLE-VR-RSCALE] launch path="sv << ::vr::rscale::path_name(path) << " configured="sv << configured << "% base="sv
                      << neg->render_base_pct << "% use="sv << neg->render_pct << '%'
                      << (neg->render_tiles_goal.goal > 0        ? " (foveation needs a larger render; it is raised at the next launch if the GPU has room)"sv :
                          neg->render_base_pct > configured ? " (raised for foveation tiles, one GPU per eye)"sv :
                                                              ""sv);
    }
    // §VR-FRUC-SRV：host 開啟 vr_fruc_srv 且 client 要求 vrSrvFruc=1 時成立（PyroWave 以外、有 multilink）。
    // §VR-MV-HALF：client 只帶 vrMvHalf=1（自動半速的場次）也算要向量，條件相同；差別在下面的 mv_half（全速期間不估、不送）
    // §VR-DUAL-MV（2026-12-20）：一幀兩張影像的場次由兩張卡各估一眼（CUDA），client 要宣告 DUAL_MV
    ::vr::mv_dual::negotiate_in_t mv_in;
    mv_in.wanted = ::vr::mv_half::wants_vectors(params.srv_fruc, params.mv_half);
    mv_in.enabled = config::vr.fruc_srv != config::vr_t::fruc_srv_e::disabled;
    mv_in.pcvr = neg->pcvr;
    mv_in.multilink = neg->multilink;
    mv_in.pyrowave = neg->codec == ::vr::codec_e::pyrowave;
    mv_in.dual = neg->dual_eye;
    mv_in.client_dual_mv = (params.caps & VIPLE_VR_CLIENT_CAP_DUAL_MV) != 0;
#if defined(_WIN32) || defined(SUNSHINE_BUILD_VULKAN)
    mv_in.cuda_runtime = cuda_capture_host;  // 向量的打包（vr_mv_codec）在 Linux 只跟著 Vulkan 建置編進來
#endif
#if defined(_WIN32)
    mv_in.single_path = true;  // SteamVR 那條路由 D3D11 擷取估；runtime 路徑由 CUDA 編碼器估（§VR-SINGLE-MV，線上格式相同，client 不用新的能力位元）
#elif defined(__linux__) && defined(SUNSHINE_BUILD_VULKAN)
    mv_in.single_path = cuda_capture_host;  // §REVIEW-1224 P9-3：Linux 單顯卡也由 CUDA 編碼器估（§VR-SINGLE-MV）
#endif
    neg->srv_fruc = ::vr::mv_dual::negotiate(mv_in);
    if (neg->dual_eye && mv_in.wanted && mv_in.enabled) {
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] dual-GPU session: server-assisted vectors "sv << (neg->srv_fruc ? "on (each GPU estimates its own eye)"sv :
                                                                                           !mv_in.client_dual_mv ? "off (this client does not declare vrCaps 0x400; the headset estimates motion itself)"sv :
                                                                                                                   "off (needs the multilink data path and the CUDA capture path; the headset estimates motion itself)"sv);
    }
    if (neg->win_runtime && !neg->dual_eye && mv_in.wanted && mv_in.enabled) {
      BOOST_LOG(info) << "[VIPLE-VR-FRUC-SRV] single-GPU runtime session: server-assisted vectors "sv
                      << (neg->srv_fruc ? "on (both eyes estimated on the encoder's GPU)"sv : "off (needs the multilink data path; the headset estimates motion itself)"sv);
    }
    neg->mv_half = ::vr::mv_half::half_only(params.srv_fruc, params.mv_half, neg->srv_fruc);
    // §VR-FOVEA-TILES：client 懂分塊、真的 driver、要注視點、算圖比一塊大得夠多 → 每眼兩塊影像（不做幾何變形）。
    // 大小照 client 選的（vrFoveaTiles），沒帶才用 vr_fovea_tiles。/resume 沿用進行中編排的值（/resume 那段照抄）
    if (!is_resume) {
      neg->params.tile_w = neg->params.tile_h = neg->params.tile_render_w = neg->params.tile_render_h = 0;
    }
    if (!is_resume && fovea_plan.tiles_allowed) {
      int tier = 0, renderW = 0, renderH = 0;
      const int tiles_pct = render_scale_pct > 0 ? render_scale_pct : ::vr::rscale::base_pct_for(params.eye_width);
      const auto tiles = vr_tiles_of(neg->params, &tier, &renderW, &renderH, tiles_pct);  // fovea 可能已改成 100（上面的 fovea_plan）
      if (renderW > 0) {  // 條件都成立、算過尺寸了（＝0 表示根本不考慮分塊：client 不懂、沒要注視點、檔位關著）
        if (tiles.on) {
          neg->params.tile_w = tiles.tile_w;
          neg->params.tile_h = tiles.tile_h;
          neg->params.tile_render_w = tiles.render_w;
          neg->params.tile_render_h = tiles.render_h;
          BOOST_LOG(info) << "[VIPLE-VR-FOVEA] tiles: tier "sv << tier << " -> "sv << tiles.tile_w << 'x' << tiles.tile_h << " per tile (packed "sv
                          << tiles.tile_w * 2 << 'x' << tiles.tile_h * 2 << "), render "sv << renderW << 'x' << renderH
                          << ": periphery density "sv << tiles.tile_w * 100 / renderW << "%, gaze tile covers "sv << tiles.tile_w * 100 / renderW
                          << "% of the view"sv;
        } else {
          BOOST_LOG(info) << "[VIPLE-VR-FOVEA] tiles not used: render "sv << renderW << 'x' << renderH << " is not large enough for tier "sv << tier
                          << " at "sv << params.eye_width << 'x' << params.eye_height << " per eye"sv;
        }
      }
    }
    // §VR-DUAL-TILES、§VR-SINGLE-TILES：我們自己的編碼器只會分塊。分塊不成立（算圖不夠大、檔位關著）就整個不做注視點，
    // 不退回變形曲線（這條路不做變形）——同 §VR-FOVEA-SANE-1214：算圖沒有比串流大就編整張
    if (!is_resume && fovea_plan.tiles_only && !neg->tiles()) {
      if (neg->pcvr && !neg->dual_eye && fovea_plan.tiles_allowed && neg->params.fovea > 100) {  // 一卡一眼下面有自己的一行
        BOOST_LOG(info) << "[VIPLE-VR-FOVEA] foveation off: this session's encoder only does tiles and they do not apply (tiles off, or the render is below 1.25x the stream; "sv
                        << "render scale "sv << (render_scale_pct > 0 ? render_scale_pct : ::vr::rscale::base_pct_for(params.eye_width)) << "%) - sending whole pictures"sv;
      }
      neg->params.fovea = 100;
      neg->gaze_fovea = false;
    }
    if (neg->dual_eye) {
      BOOST_LOG(info) << "[VIPLE-VR-DUAL] dual=1 foveaTiles="sv
                      << (neg->tiles() ? std::format("{}x{} render={}x{} perEye={}x{} gaze={}", neg->params.tile_w, neg->params.tile_h,
                                                     neg->params.tile_render_w, neg->params.tile_render_h, neg->params.tile_w,
                                                     neg->params.tile_h * 2, neg->gaze_fovea ? 1 : 0) :
                                          std::string("0 (") + (fovea_plan.tiles_allowed ? "client did not ask for foveation or the render is not larger than a tile" : fovea_plan.why) + ")");
    }
    // §VR-FOVEA-INSET：client 懂分段曲線、真的 driver、要注視點、而且算圖比串流大 → 用分段曲線（中央保留原生細節）。
    // /resume 的 params 已經是進行中編排的值（下面 /resume 那段照抄），不重算。分塊成立時不用曲線
    if (!is_resume) {
      neg->params.fovea_inset_u0 = 0;
      if (!neg->tiles() && (params.caps & VIPLE_VR_CLIENT_CAP_FOVEA_INSET) && neg->pcvr && neg->params.fovea > 100) {
        const int pct = render_scale_pct > 0 ? render_scale_pct : ::vr::rscale::base_pct_for(params.eye_width);
        const int renderW = ::vr::fovea::render_width(params.eye_width, pct, config::vr.render_target_max);
        const auto inset = ::vr::fovea::compute_inset(params.eye_width, renderW, params.fovea);
        if (inset.on) {
          neg->params.fovea = inset.fovea_pct;
          neg->params.fovea_inset_u0 = inset.u0_x10000;
          BOOST_LOG(info) << "[VIPLE-VR-FOVEA] inset profile: render "sv << renderW << " / stream "sv << params.eye_width
                          << " -> centre density "sv << inset.fovea_pct << "% over u0="sv << inset.u0_x10000 / 10000.0
                          << " (client asked up to "sv << params.fovea << "%)"sv;
        }
      }
      // §VR-FOVEA-SANE-1214：分塊與分段曲線都不成立、還要做三次曲線時，中央密度不超過算圖／串流；算圖不比串流大就不做
      // （12-14 單卡 2160／每眼、算圖 2160：原本照要求 200% 做，中央放大沒有細節、邊緣只剩 50%）。
      // 放在分塊與分段曲線都決定之後：提早把 fovea 改成 100 會讓 vr_tiles_of 的「fovea<=100 就不分塊」誤關分塊
      if (neg->pcvr && !neg->tiles() && neg->params.fovea_inset_u0 == 0 && neg->params.fovea > 100) {
        const int pct = render_scale_pct > 0 ? render_scale_pct : ::vr::rscale::base_pct_for(params.eye_width);
        const int renderW = ::vr::fovea::render_width(params.eye_width, pct, config::vr.render_target_max);
        const int sane = ::vr::fovea::sane_curve_pct(params.eye_width, renderW, neg->params.fovea);
        if (sane != neg->params.fovea) {
          BOOST_LOG(info) << "[VIPLE-VR-FOVEA] §VR-FOVEA-SANE-1214 curve: render "sv << renderW << " / stream "sv << params.eye_width << " -> "sv
                          << (sane > 100 ? std::format("centre density {}%", sane) : std::string("foveation off (uniform: the render has no detail beyond the stream)"))
                          << " (client asked "sv << neg->params.fovea << "%)"sv;
          neg->params.fovea = sane;
          if (sane <= 100) {
            neg->gaze_fovea = false;  // 眼動只是移動曲線的中心：沒有曲線就不帶 gazeFovea、driver 也不帶 GAZE 旗標
          }
        }
      }
    }

#if defined(__linux__) || defined(_WIN32)
    // 雙卡而且弱卡那隻眼的清晰範圍要跟著視線走：注視點編碼沒成立時 client 本來不取樣視線，這裡另外要
    neg->gaze_uplink = neg->pcvr && neg->dual_eye && !neg->gaze_fovea && (params.caps & VIPLE_VR_CLIENT_CAP_GAZE) &&
                       platf::linux_vr::dual_test_layer_extra().find("VIPLE_MIRROR_ASYM_VRS_GAZE=1") != std::string::npos;
#endif

    // §VR-HUD：注視點最後的結果與原因（STATS.foveaState）。協商全部結束之後從結果推一次，不在每個分支各設；
    // /resume 沿用進行中那一場的值（driver 的注視點在編排開始時就定了，這裡的 params 已經是照抄的值）
    if (running && running->fovea_state != VIPLE_VR_FOVEA_UNKNOWN) {
      neg->fovea_state = running->fovea_state;
    } else {
      ::vr::hud::fovea_in_t fi;
      fi.pcvr = neg->pcvr;
      fi.asked_pct = std::max(params.fovea, fovea_asked);
      fi.plan_fovea_allowed = fovea_plan.fovea_allowed;
      fi.plan_tiles_only = fovea_plan.tiles_only;
      fi.plan_client_cannot_show = fovea_plan.client_cannot_show;
      fi.host_tiles_off = config::vr.fovea_tiles <= 0;
      fi.client_tiles_off = neg->params.fovea_tiles_req == 0;
      fi.tiles_on = neg->tiles();
      fi.final_pct = neg->params.fovea;
      neg->fovea_state = ::vr::hud::fovea_state_of(fi);
    }
    if (neg->pcvr) {
      BOOST_LOG(info) << "[VIPLE-VR-HUD] foveation "sv << ::vr::hud::fovea_state_name(neg->fovea_state) << " (client asked "sv << std::max(params.fovea, fovea_asked)
                      << "%"sv << (running ? ", kept from the running session"sv : ""sv) << ')';
    }

    BOOST_LOG(info) << "[VIPLE-VR-SESSION] accepted "sv << (is_resume ? "/resume"sv : "/launch"sv)
                    << " caller="sv << (caller_uuid.empty() ? "<unknown>"s : caller_uuid)
                    << " eye="sv << params.eye_width << 'x' << params.eye_height
                    << " hz="sv << params.hz
                    << " periodNs="sv << params.period_ns
                    << " fov=["sv << params.fov[0] << ',' << params.fov[1] << ',' << params.fov[2] << ',' << params.fov[3]
                    << '|' << params.fov[4] << ',' << params.fov[5] << ',' << params.fov[6] << ',' << params.fov[7] << ']'
                    << " ipd="sv << params.ipd
                    << " caps=0x"sv << std::format("{:x}", params.caps)
                    << " codecs=0x"sv << std::format("{:x}", params.codecs)
                    << " ctrl="sv << params.ctrl
                    << " overscan="sv << params.overscan
                    << " force="sv << (params.force ? 1 : 0)
                    << " -> "sv << ::vr::format_session_element_for_log(*neg)
                    << " (serverIntra="sv << server_intra << " safetyMs="sv << neg->safety_ms << ')'
                    // vrDispHz：半速串流才有（頭盔的顯示更新率和 hz 不同）；沒帶時這一行和以前一樣
                    << (params.disp_hz > 0 ? std::format(" dispHz={}", params.disp_hz) : std::string());
    return neg;
  }

  /// appid 對應的 app（找不到回 nullopt）
  std::optional<proc::ctx_t> find_app(int64_t appid) {
    const auto wanted = std::to_string(appid);
    for (const auto &a : proc::proc.get_apps()) {  // §APPS-LOCK：副本，清單可能在別的執行緒被換掉
      if (a.id == wanted) {
        return a;
      }
    }
    return std::nullopt;
  }

  /// §FRUC-HOSTHZ：清單上的這一項是不是「一個」遊戲。沒有指令的（Desktop）與 Steam Big Picture 裡面會換不同的遊戲，不算
  bool is_single_game(const std::optional<proc::ctx_t> &app) {
    return app && (!app->steam_app_id.empty() || (!app->cmd.empty() && app->cmd.find("bigpicture") == std::string::npos));
  }

  /// §VR-DUALGPU：app 的 Steam AppID（不是 Steam 遊戲回 0）
  uint32_t steam_appid_of(const std::optional<proc::ctx_t> &app) {
    return app ? (uint32_t) std::strtoul(app->steam_app_id.c_str(), nullptr, 10) : 0u;
  }

  /**
   * @brief M1b V5（§D.4）：pcvr /launch 的同步檢查（≤ 200 ms，只讀快取與 atomic，不讀使用者可寫檔案）。
   * @return 目標 app；失敗時已寫好錯誤回應並回 nullopt。
   */
  std::optional<::vr::orchestrator::app_ref_t> vr_pcvr_checks(pt::ptree &tree, const ::vr::launch_params_t &params, int64_t appid) {
    std::string reason;
    if (!::vr::platform::pcvr_available(&reason)) {
#ifdef _WIN32
      // §CONSOLE-LOGIN：這一種不再用 VR_DISABLED。其他 reason 維持原樣。
      if (reason == "no console user") {
        put_vr_error(tree, false, 403, "VR_NEEDS_LOGIN", "sign in to Windows first");
        return std::nullopt;
      }
#endif
      put_vr_error(tree, false, 403, VIPLE_VR_ERR_DISABLED, reason);
      return std::nullopt;
    }
#ifdef _WIN32
    // §CONSOLE-LOGIN：人已經在主控台但畫面鎖著。PCVR 這時送出去的是單色，而且不能沒打密碼就進桌面。
    if (::vr::platform::cached_environment().console_locked) {
      put_vr_error(tree, false, 403, "VR_NEEDS_LOGIN", "sign in to Windows first");
      return std::nullopt;
    }
#endif
    const auto app = find_app(appid);
    if (!app || (!app->vr_class && app->vr_launch_url.empty())) {
      put_vr_error(tree, false, 400, VIPLE_VR_ERR_BAD_PARAMS, "not a VR app");
      return std::nullopt;
    }
    if (app->vr_bench) {
      // §VR-NETBENCH：不碰 SteamVR，不看衝突（SteamVR 開著也無妨）
      if (::vr::selftest::running()) {
        put_vr_error(tree, false, 503, VIPLE_VR_ERR_BUSY, "selftest running on this host");
        return std::nullopt;
      }
      return ::vr::orchestrator::app_ref_t {app->name, app->vr_class, app->vr_launch_url, app->steam_app_id, app->vr_launch_args, app->id};
    }
    const auto c = ::vr::platform::cached_conflicts();
    // §VR-REARM（2026-10-04）：SteamVR 用的是我們的 driver 時，執行中的 VR 遊戲多半是上一個 VR session 留下的
    // （斷線、從頭盔結束串流）。不在這裡擋——交給編排器：HMD 還在 Present 就沿用，standby 先試重新 arm，不行才回
    // restart-required。原本一律回 503 VRLINK_ACTIVE: kind=vr-app，斷線後就接不回原本的遊戲。
    const bool own_vr_app = c.kind == "vr-app" && c.our_driver;
    if (c.any && !own_vr_app && !params.force) {
      put_vr_error(tree, false, 503, VIPLE_VR_ERR_VRLINK_ACTIVE, "kind=" + c.kind + " (retry with vrForce=1 to let the host restart SteamVR)");
      return std::nullopt;
    }
    if (::vr::selftest::running()) {
      put_vr_error(tree, false, 503, VIPLE_VR_ERR_BUSY, "selftest running on this host");
      return std::nullopt;
    }
    return ::vr::orchestrator::app_ref_t {app->name, app->vr_class, app->vr_launch_url, app->steam_app_id, app->vr_launch_args, app->id};
  }

  /// §C.6：pcvr 的 encoder 探測形狀
  video::vr_probe_shape_t vr_shape_of(const ::vr::launch_params_t &params, int render_scale_pct = 0) {
    video::vr_probe_shape_t shape;
    shape.packed_w = params.eye_width * 2;
    shape.packed_h = params.eye_height;
    // §VR-FOVEA-TILES：分塊時實際編碼的是 (2·tile_w)×(2·tile_h)。/resume 的 params 已帶進行中編排的尺寸；
    // /launch 這時還沒協商，用同一個判斷先算
    if (params.tile_w > 0 && params.tile_h > 0) {
      shape.packed_w = params.tile_w * 2;
      shape.packed_h = params.tile_h * 2;
    } else if (const auto tiles = vr_tiles_of(params, nullptr, nullptr, nullptr, render_scale_pct); tiles.on) {
      shape.packed_w = tiles.tile_w * 2;
      shape.packed_h = tiles.tile_h * 2;
    }
    shape.hz = params.hz;
    shape.codec_mask = params.codecs;
    shape.ir_frames = config::vr.intra_refresh_frames;
    return shape;
  }

  /// /launch（或 /resume）接受 VR 之後到 RTSP 建立 session 之前，其他 client 也要看到 VR_BUSY
  std::chrono::steady_clock::duration vr_reservation_ttl() {
    return std::max<std::chrono::milliseconds>(config::stream.ping_timeout, 10s) + 5s;
  }

#ifdef _WIN32
  // §CONSOLE-LOGIN：/launch 與 /resume 一進來就做，在 VR 檢查與 app 啟動之前。
  // 成功後要寫回 VR 快取。pcvr_available() 只讀快取，不能等下一輪 60 秒的 probe_environment()。
  void reclaim_console_session() {
    if (config::sunshine.console_reclaim == "off") {
      return;
    }
    const auto st = platf::console::query();
    if (st.user_on_console || st.disconnected_id == platf::console::k_no_session) {
      if (!st.user_on_console) {
        BOOST_LOG(info) << "[VIPLE-CONSOLE] no disconnected session to reclaim console=" << st.console_id;
      }
      return;
    }
    std::string why;
    const bool lock_after = config::sunshine.console_reclaim != "unlock";
    BOOST_LOG(info) << "[VIPLE-CONSOLE] reclaiming disconnected session=" << st.disconnected_id << " user=" << st.user << " lock_after=" << (lock_after ? 1 : 0);
    if (!platf::console::reclaim_disconnected(lock_after, &why)) {
      BOOST_LOG(warning) << "[VIPLE-CONSOLE] reclaim failed: " << why;
      return;
    }
    ::vr::platform::refresh_cached_volatile_environment();
    const auto env = ::vr::platform::cached_environment();
    BOOST_LOG(info) << "[VIPLE-CONSOLE] volatile cache refreshed probed=" << env.probed << " user_present=" << env.user_present << " console_locked=" << env.console_locked;
  }

  // §REVIEW-1213 M13：/launch 的擁有權檢查（launch() 裡 §M.1 區塊）會不會回 503，條件與那個區塊相同、沒有副作用。
  // 只用來決定 VR 路徑要不要先接回主控台；真正的拒絕仍由 §M.1 區塊做。
  bool launch_owner_would_deny(const std::string &caller_uuid, bool caller_admin, bool takeover_requested) {
    if (proc::proc.running() <= 0) {
      return false;
    }
    const auto owner_uuid = proc::proc.running_owner_uuid();
    if (owner_uuid.empty() || (!caller_uuid.empty() && caller_uuid == owner_uuid)) {
      return false;
    }
    if ((caller_admin || takeover_requested) && !(caller_uuid.empty() && rtsp_stream::session_count() > 0)) {
      return false;
    }
    return true;
  }
#endif

  /**
   * §REVIEW-1213 H4：已配對的 /launch、/resume 回應帶 QUIC 憑證指紋，client 在 QUIC 握手時比對（原本 client 用
   * null verifier，路徑上的人可以冒充 server）。只給驗過身分的呼叫者：HTTPS 是雙向 TLS 的配對裝置，HTTP 只有 relay
   * 代理驗過簽章的請求（caller_uuid 非空）；未簽章與 relay_unsigned 一律不給。沒開 MP-QUIC 也不給。
   */
  void put_quic_cert_pin(pt::ptree &tree, const std::string &caller_uuid) {
#ifdef VIPLE_MPQUIC
    if (!config::stream.mpquic_enabled || caller_uuid.empty()) {
      return;
    }
    const auto fp = quic_server::quic_cert_sha256_hex(config::nvhttp.cert);
    if (fp.size() == 64) {
      tree.put("root.VipleStreamQuicCertSha256", fp);
    } else {
      BOOST_LOG(warning) << "[VIPLE-QUIC-PIN] no QUIC certificate fingerprint available - the client will not verify the QUIC server"sv;
    }
#else
    (void) tree;
    (void) caller_uuid;
#endif
  }

  /**
   * /launch 與 /resume 一次只做一個：HTTPS（一般用戶端）與 HTTP（中繼、瀏覽器閘道）各有自己的執行緒，兩邊同時接手時，
   * 後做完的會把先做完的那一場收掉，或兩邊都回成功卻只有一邊連得上。
   */
  std::timed_mutex session_change_mutex;

  /// 等不到就回 503。不可以等久：這個埠只有一條執行緒，等的時候 /serverinfo 也停住，用戶端會以為主機離線
  bool lock_session_change(std::unique_lock<std::timed_mutex> &lock, pt::ptree &tree, const char *result) {
    lock = std::unique_lock {session_change_mutex, std::defer_lock};
    if (lock.try_lock_for(3s)) {
      return true;
    }
    BOOST_LOG(warning) << "[VIPLE-MULTI] another /launch or /resume is still being handled - refusing this one"sv;
    tree.put(result, 0);
    tree.put("root.<xmlattr>.status_code", 503);
    tree.put("root.<xmlattr>.status_message", "The host is busy starting another session. Try again in a moment.");
    return false;
  }

  /// 主機強制加密、用戶端做不到（和 make_launch_session 的 rtsp_cipher 同一個條件）。要在斷開別人之前判斷
  template<class T>
  bool reject_unencrypted(pt::ptree &tree, const args_t &args, const std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> &request, const char *result) {
    if (util::from_view(get_arg(args, "corever", "0")) >= 1 || net::encryption_mode_for_address(request->remote_endpoint().address()) != config::ENCRYPTION_MODE_MANDATORY) {
      return false;
    }
    BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;
    tree.put(result, 0);
    tree.put("root.<xmlattr>.status_code", 403);
    tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
    return true;
  }

  template<class T>
  void launch(bool &host_audio,
              std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
              std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    std::unique_lock<std::timed_mutex> change_lk;  // 要在 g 之前宣告：g 還原完顯示器才放開
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      if (revert_display_configuration) {
        display_device::revert_configuration();
      }
    });

    // §REVIEW-1213 M13：主控台工作階段的接回（reclaim_console_session）原本一進來就做，被拒絕的請求（缺參數、VR 忙碌、
    // 別台在用的 503）也會先把中斷的工作階段拉回實體主控台並鎖上。改成通過這些拒絕檢查之後才做：
    // VR（pcvr）路徑在 vr_pcvr_checks 之前（那些檢查要讀接回後的主控台狀態），一般路徑在擁有權檢查之後。
#ifdef _WIN32
    bool console_reclaimed = false;
    auto reclaim_console_once = [&console_reclaimed]() {
      if (!console_reclaimed) {
        console_reclaimed = true;
        reclaim_console_session();
      }
    };
#endif

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args) ||
      args.find("appid"s) == std::end(args)
    ) {
      tree.put("root.gamesession", 0);  // §REVIEW-1215 R005：/launch 的回應欄位要和其他錯誤出口一致（gamesession）
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }
    if (reject_unencrypted<T>(tree, args, request, "root.gamesession")) {
      return;
    }
    if (!lock_session_change(change_lk, tree, "root.gamesession")) {
      return;
    }

    // VipleStream 2.0 §VR 步驟 1–3（relay、停用、參數），在任何副作用之前
    std::optional<::vr::launch_params_t> vr_params;
    if (is_vr_request(args)) {
      vr_params = vr_precheck<T>(tree, args, false);
      if (!vr_params) {
        return;
      }
    }

    auto appid = util::from_view(get_arg(args, "appid"));

    // VipleStream 2.0 §VR M1b V5（§D.4、§D.12）：pcvr 的同步檢查；一般 launch 指到 SteamVR Home → VR_NEEDS_VR_CLIENT
    const bool pcvr_mode = config::vr.pcvr == config::vr_t::pcvr_e::enabled;
    std::optional<::vr::orchestrator::app_ref_t> vr_app;
    std::optional<video::vr_probe_scope> vr_scope;
    bool palvr_fovea_off = false;  // §VR-HUD：§PALVR-DIRECT 把 client 要的注視點關掉了（協商看到的是 100）
    if (pcvr_mode && vr_params) {
#ifdef _WIN32
      // §REVIEW-1213 M13：VR 忙碌與擁有權的拒絕先判斷（與下面正式檢查同一套條件），會被拒絕就不接回主控台
      {
        const auto early_caller = caller_uuid_for(request);
        if (vr_reject_if_busy(tree, early_caller, false)) {
          return;
        }
        const bool early_takeover = args.find("takeover"s) != std::end(args) && get_arg(args, "takeover") == "1";
        if (!launch_owner_would_deny(early_caller, is_admin_device(early_caller), early_takeover)) {
          reclaim_console_once();
        }
      }
#endif
      vr_app = vr_pcvr_checks(tree, *vr_params, appid);
      if (!vr_app) {
        return;
      }
      // §PALVR-DIRECT：直接提交的遊戲交的是一般的並排兩眼，沒有 SteamVR driver 去裁注視點那一塊、做分段曲線。
      // 注視點（分塊、分段曲線、眼動注視點）一律關掉，否則協商出來的打包版面（例如 2880x2880 的上下兩排）
      // 和遊戲交的畫面對不上（11-30 頭盔實測）。
      if (!vr_app->steam_app_id.empty() && ::vr::shortcuts::direct_for(config::vr.shortcuts, vr_app->steam_app_id) && vr_params->fovea > 100) {
        BOOST_LOG(info) << "[VIPLE-PALVR] direct app: foveation off (client asked "sv << vr_params->fovea << "%)"sv;
        vr_params->fovea = 100;
        vr_params->fovea_tiles_req = 0;
        palvr_fovea_off = true;
      }
    } else if (pcvr_mode && !vr_params) {
      const auto a = find_app(appid);
      if (a && a->vr_class) {
        put_vr_error(tree, false, 400, VIPLE_VR_ERR_NEEDS_VR_CLIENT, "\"" + a->name + "\" needs a VR client (launch with vr=1)");
        return;
      }
      // §VR-LIST-FRESH（使用者 2026-12-05：「純 VR 遊戲不應該被平面串流啟動」）：純 VR 遊戲用平面方式啟動一律拒絕。
      // 放行的話遊戲會自己帶起 SteamVR、找不到串流的頭盔（12-01 的 Arizona Sunshine）。會走到這裡的情況：頭盔的清單還是舊的
      // （這款剛被認出是 VR）、或平面 client 用記住的 app id／捷徑啟動。
      // 條件和平面清單藏不藏（§VR-FLAT-HIDE）是同一個：vrmanifest 裡、商店分類 54 的，與只靠商店認出來的（還沒進
      // vrmanifest）都擋。這裡只讀商店快取、不排查詢；分類還沒查到的 vrmanifest 遊戲是 optional，放行（平面清單這時也還列著它）。
      // 只在 vr_pcvr=enabled 時生效（外層的 pcvr_mode）：沒開時 process.cpp 不標 VR 欄位，host 也沒有可以代替的 VR 啟動，
      // 純 VR 遊戲照舊當一般 Steam 遊戲啟動（頭盔直接接在主機上的人用得到）。
      // 已知的代價：vr_pcvr 開著、頭盔直接接在主機上、用平面 client 按開始的用法從此不行。
      if (a && !a->vr_launch_url.empty()) {
        if (::vr::list_fresh::flat_request_blocked(false, a->vr_launch_url, a->vr_pad, ::vr::storecats::vr_only_cached(a->steam_app_id))) {
          BOOST_LOG(warning) << "[VIPLE-VR-LIST] refused flat launch of a VR-only game \""sv << a->name << "\" (Steam app "sv
                             << a->steam_app_id << "): the client's app list is probably out of date"sv;
          put_vr_error(tree, false, 400, VIPLE_VR_ERR_NEEDS_VR_CLIENT,
                       "\"" + a->name + "\" is a VR-only game. Refresh the app list and start it in VR from a headset");
          return;
        }
      }
    }

    // §VR-RSCALE-AUTO：這一場的算圖比例（每款遊戲記住的値；協商注視點分塊與 encoder 探測要先知道）。
    // 實際套用與 log 在編排器的 make_config()（begin_session），這裡只讀。
    // 走我們自己的 runtime 的場次有自己的記憶與基準，vr_negotiate 決定路徑之後會重查（§VR-RSCALE-RT）。
    int vr_render_pct = 0;
    std::string vr_app_key;
    if (vr_app) {
      vr_app_key = !vr_app->steam_app_id.empty() ? vr_app->steam_app_id : vr_app->name;
      vr_render_pct = ::vr::rscale::preview_pct_for(vr_app_key, vr_params->eye_width);
    }

    // VipleStream §M.1 — multi-user ownership guard.  Identify the caller from
    // its TLS client cert (cached in SSL ex_data by the verify callback) and
    // compare to the owner of the currently-running app.  Behaviour:
    //   - caller == owner               : proceed (same device re-launching)
    //   - caller != owner + admin       : takeover; soft-detach Steam-source,
    //                                     hard-terminate manual apps
    //   - caller != owner + takeover=1  : same as admin path (caller explicitly
    //                                     confirmed via Moonlight dialog)
    //   - caller != owner + neither     : friendly 503 with owner name so the
    //                                     Moonlight client can surface "X is
    //                                     using the server, takeover?" UI
    auto caller_uuid = caller_uuid_for(request);
    auto caller_admin = is_admin_device(caller_uuid);

    // VipleStream 2.0 §VR：VR 獨佔。別的 client 的 VR session 進行中（或剛 launch 完、RTSP
    // 還沒到）時，任何 /launch（VR 或一般）都回 503 VR_BUSY——放在 §M.1 之前，
    // admin／takeover 也不能搶走進行中的 VR session。
    if (vr_reject_if_busy(tree, caller_uuid, false)) {
      return;
    }

    // §M.1.f.2 idle reconcile — refresh activity for the current owner if
    // caller matches.  No-op for non-owner / no-owner.
    proc::proc.touch_activity(caller_uuid);

    auto current_appid = proc::proc.running();
    if (current_appid > 0) {
      auto owner_uuid = proc::proc.running_owner_uuid();
      auto owner_name = proc::proc.running_owner_name();
      bool same_caller = !caller_uuid.empty() && caller_uuid == owner_uuid;
      // VipleStream §M.1.f.4 — owner 空表示 idle watchdog 已釋放，但 placebo
      // / process state 還在（見 cancel handler 同段註解）。視為「無主孤兒」
      // 直接 fall-through 到 execute() —— execute() 內會 terminate() 收乾淨
      // 再開新的，等同 takeover 但不走 503 confirmation flow。
      bool no_owner = owner_uuid.empty();
      bool takeover_requested = args.find("takeover"s) != std::end(args) && get_arg(args, "takeover") == "1";

      if (same_caller || no_owner) {
        if (no_owner) {
          BOOST_LOG(info) << "[VIPLE-MULTI] /launch reclaiming orphan app (no owner) by uuid="sv
                          << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                          << " — idle watchdog had released ownership but app state remained"sv;
        } else {
          BOOST_LOG(info) << "[VIPLE-MULTI] /launch by owner uuid="sv << caller_uuid
                          << " — proceeding (re-launch)"sv;
        }
        // Fall through to standard launch path; execute() calls terminate() first.
      } else if ((caller_admin || takeover_requested) && !(caller_uuid.empty() && rtsp_stream::session_count() > 0)) {
        // §REVIEW-1111：沒有配對身分的呼叫（relay 代打的 HTTP，只憑共用的 PSK）不可以搶走「正在串流中」的 session；
        // 沒有人在串流（上一個 client 斷線、app 還掛著）時照舊可以接手——那是 relay 重連的正常用途。
        BOOST_LOG(info) << "[VIPLE-MULTI] /launch takeover by uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                        << " admin="sv << caller_admin
                        << " takeover_param="sv << takeover_requested
                        << " prior_owner="sv << owner_name;
        rtsp_stream::terminate_sessions();
        if (proc::proc.is_running_steam_source()) {
          proc::proc.detach();
        } else {
          proc::proc.terminate();
        }
      } else {
        BOOST_LOG(info) << "[VIPLE-MULTI] /launch denied — server in use by owner="sv
                        << owner_name << " caller_uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid});
        tree.put("root.gamesession", 0);  // §REVIEW-1215 R005：/launch 的被佔用錯誤要用 gamesession 欄位
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message",
                 "Server in use by "s + (owner_name.empty() ? "another paired device"s : owner_name)
                   + ". Confirm takeover and retry."s);
        tree.put("root.BusyByDevice", owner_name);
        tree.put("root.OwnerUuid", owner_uuid);
        return;
      }
    }

#ifdef _WIN32
    reclaim_console_once();  // §REVIEW-1213 M13：拒絕檢查都過了（VR 路徑上面已做過時是 no-op）
#endif

    // §M01-D A1 2026-09-23：同一個 client（同一張 TLS 憑證）重新 /launch
    // 時先收掉它自己殘留的 stream session（事故說明見 resume()）。放在
    // 擁有權區塊（503 deny）之後、session_count() 之前；current_appid == 0
    // 時也要做（沒有 app 但仍可能有殘留 session）。takeover 分支上面已經
    // terminate_sessions() 全收，這裡是 no-op。
    rtsp_stream::terminate_sessions_for_client(caller_uuid, "/launch");

    // VipleStream 2.0 §VR 步驟 4：VR 獨佔——同一 client 的殘留 session 已在上面收掉，
    // 這時還有其他 session 就不能開 VR。
    if (vr_params && rtsp_stream::session_count() != 0) {
      put_vr_error(tree, false, 503, VIPLE_VR_ERR_BUSY, std::format("{} other streaming session(s) are active on this host", rtsp_stream::session_count()));
      return;
    }

    // §PROBE-SLEEP：從這裡到串流真的開始（探測編碼器、開遊戲、等 client 的 RTSP）系統看來還是閒置的，例如網路喚醒後 2 分鐘
    // Windows 就會再睡。先請系統這幾分鐘不要因為閒置睡著。擋不住別人直接叫系統睡眠（SetSuspendState），那種情況由探測自己處理
    media_share::keep_awake(5);

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    auto launch_session = make_launch_session(host_audio, args);
    launch_session->client_cert_uuid = caller_uuid;  // §M01-D：A1／A3 的身分依據
    launch_session->opener_address = net::addr_to_normalized_string(request->remote_endpoint().address());

    // §PREWARM：這一次 /launch 自己要求的預先探測（0＝沒有）；下面交給 orchestrator::start()，PRECHECK 只認它
    uint64_t vr_prewarm_token = 0;
    if (rtsp_stream::session_count() == 0) {
      if (!vr_params) {
        // The display should be restored in case something fails as there are no other sessions.
        revert_display_configuration = true;

        // We want to prepare display only if there are no active sessions at
        // the moment. This should be done before probing encoders as it could
        // change the active displays.
        launch_session->single_game = is_single_game(find_app(appid));
        display_device::configure_display(config::video, *launch_session);
      } else {
        // §VR 步驟 6：stub 直接擷取目前的桌面（encoder 縮放到 client 要求的尺寸），
        // 不動顯示器設定，所以也沒有要還原的東西。
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] /launch: skipping configure_display ("sv << (pcvr_mode ? "pcvr captures the SteamVR driver"sv : "stub captures the current desktop"sv) << ')';
      }

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      // M1b S1-11（§C.6）：pcvr 以 VR 形狀探測（display_vr_t），守衛保證任何失敗出口都還原桌面探測狀態
      if (vr_app) {
#ifdef _WIN32
        if (pcvr_mode) {
          if (const auto a = find_app(appid); !(a && a->vr_bench)) {
            ::vr::orchestrator::wait_exiting_steamvr_before_launch();
          }
        }
#endif
        // §PREWARM：編排器 PRECHECK 要用的環境探測先在它自己的執行緒上跑，和下面的編碼器探測並行（這裡只設旗標）。
        // 擁有權與 VR 獨佔的檢查都過了才走到這裡。網路測試不啟動編排器，不必探。
        if (const auto a = find_app(appid); !(a && a->vr_bench)) {
          vr_prewarm_token = ::vr::orchestrator::prewarm();
        }
        vr_scope.emplace();
        const auto shape = vr_shape_of(*vr_params, vr_render_pct);
        if (video::probe_encoders(1, &shape)) {
          put_vr_error(tree, false, 503, VIPLE_VR_ERR_BUSY, probe_failure_status_message(true));
          return;
        }
      } else if (video::probe_encoders()) {
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", probe_failure_status_message(true));
        tree.put("root.gamesession", 0);

        return;
      }
    }

    // VipleStream 2.0 §VR 步驟 5–7：codec 交集、recovery 模式、GUID（要看這次 probe 的結果）
    if (vr_params) {
      launch_session->vr = vr_negotiate(tree, *vr_params, caller_uuid, false, vr_render_pct, steam_appid_of(find_app(appid)), vr_app_key);
      if (!launch_session->vr) {
        return;
      }
      // §VR-HUD：直接提交的遊戲是主機把注視點關掉的，不是 client 沒要求
      if (palvr_fovea_off && launch_session->vr->pcvr) {
        auto n = std::make_shared<::vr::negotiated_t>(*launch_session->vr);
        n->fovea_state = VIPLE_VR_FOVEA_OFF_HOST;
        launch_session->vr = n;
      }
      // §VR-NETBENCH：「VR Network Test」標成 bench（RTSP 據此改用片段擷取）
      if (const auto a = find_app(appid); a && a->vr_bench && launch_session->vr->pcvr) {
        auto n = std::make_shared<::vr::negotiated_t>(*launch_session->vr);
        n->bench = true;
        n->win_runtime = false;  // §VR-WIN-RUNTIME：網路測試播片段，不開遊戲
        if (!n->dual_eye) {
          n->gpu_reason = VIPLE_VR_DUAL_UNAVAIL_OTHER;  // 沒有遊戲：不要說成「遊戲的繪圖方式做不到」
        }
        // §VR-FOVEA-TILES：片段是一般的左右並排影像，不分塊（網路測試的 client 本來就不要求注視點，這裡只是保險）
        n->params.tile_w = n->params.tile_h = n->params.tile_render_w = n->params.tile_render_h = 0;
        if (n->fovea_state == VIPLE_VR_FOVEA_TILES || n->fovea_state == VIPLE_VR_FOVEA_CURVE) {
          n->fovea_state = VIPLE_VR_FOVEA_OFF_HOST;  // §VR-HUD：片段沒有注視點
        }
        launch_session->vr = n;
        BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] /launch: network test session " << n->params.eye_width << 'x' << n->params.eye_height << '@'
                        << n->params.hz << " (no SteamVR; playing the clip)";
      }
    }

    if (appid > 0) {
      // VipleStream §M.1 — record which paired device owns this launch.
      auto owner_name = caller_name_for(caller_uuid);
      auto err = proc::proc.execute((int) appid, launch_session, caller_uuid, owner_name);
      if (err) {
        if (err == proc::ERR_NEEDS_LOGIN) {
          tree.put("root.<xmlattr>.status_code", 403);
          tree.put("root.<xmlattr>.status_message", "NEEDS_LOGIN: sign in to Windows first");
        } else {
          tree.put("root.<xmlattr>.status_code", err);
          tree.put("root.<xmlattr>.status_message", "Failed to start the specified application");
        }
        tree.put("root.gamesession", 0);

        return;
      }
    }

    // M1b V5（S1-17）：pcvr 交給編排器（背景執行緒從 PRECHECK 開始）；探測狀態改由 VR session 結束時還原
    if (vr_app && launch_session->vr && launch_session->vr->bench) {
      vr_scope->handoff_to_session();  // §VR-NETBENCH：不啟動編排器
    } else if (vr_app) {
      if (!::vr::orchestrator::start(*launch_session->vr, *vr_app, vr_params->force, vr_prewarm_token)) {
        proc::proc.terminate();
        put_vr_error(tree, false, 503, VIPLE_VR_ERR_BUSY, std::format("SteamVR orchestration busy (state={})", ::vr::orchestrator::state_name(::vr::orchestrator::state().state)));
        return;
      }
      vr_scope->handoff_to_session();
    }

#if defined(__linux__)
    // §HOTSPOT-BORROW（2026-12-13）：記下這一場 client 連進來的本機位址與 client 位址。借用已連線的無線網卡加入頭盔熱點之前，
    // 用它們判斷 client 的路徑在哪張卡上（那張絕對不借）
    platf::linux_hotspot::note_client(net::addr_to_normalized_string(request->local_endpoint().address()),
                                      net::addr_to_normalized_string(request->remote_endpoint().address()));
#endif
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.gamesession", 1);
    put_quic_cert_pin(tree, caller_uuid);  // §REVIEW-1213 H4

    // VipleStream 2.0 §VR 步驟 8：只有真的接受了 VR 才回 <VipleStreamVRSession>（client 只在
    // 收到這個元素時才設 vrFlags，不變式 1）。並預約到 RTSP 建立 session 為止。
    if (launch_session->vr) {
      tree.put("root.VipleStreamVRSession", ::vr::format_session_element(*launch_session->vr));
      ::vr::reserve(caller_uuid, vr_reservation_ttl());
      launch_session->flat_ml = false;
      launch_session->quic_dup = false;  // §Q-DUP：VR 場次不做 MPQUIC 複製（和 flat_ml 同一處清）
      launch_session->quic_dup_input = false;  // §Q-DUP-INPUT：同上，VR 場次不複製輸入
      launch_session->quic_punch = false;  // §Q-PUNCH：同上，VR 場次不打洞
      launch_session->view_phase = false;  // §VIEW-PHASE：VR 場次不微調（和上面同一處清）
      launch_session->client_cursor = false;  // §CLIENT-CURSOR：VR 場次不由觀看端顯示游標（和上面同一處清）
      if (launch_session->flat_fruc_srv) {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "vr";
      }
    } else if (launch_session->flat_ml) {
      tree.put("root.VipleStreamFlatMl", 1);  // §FLAT-ML：client 看到這個元素才啟用
    }
    if (launch_session->quic_dup) {
      tree.put("root.VipleStreamQuicDup", "1");  // §Q-DUP：client 看到這個元素才啟用逐路徑複製；沒有就照舊備援切換
      if (launch_session->quic_dup_input) {
        tree.put("root.VipleStreamQuicDupInput", "1");  // §Q-DUP-INPUT：另加元素（值不裝進 QuicDup，舊 client 只認精確的 "1"，改成 2 會連影音 dup 一起失去）
      }
    }
    if (launch_session->quic_punch) {
      tree.put("root.VipleStreamQuicPunch", "1");  // §Q-PUNCH：client 看到這個元素才經主連線要求打洞；沒有就只試固定位址
    }
    if (launch_session->view_phase) {
      tree.put("root.VipleStreamViewPhase", "1");  // §VIEW-PHASE：client 看到這個元素才回報等待；沒有就整場不微調
    }
    if (launch_session->client_cursor) {
      tree.put("root.VipleStreamClientCursor", "1");  // §CLIENT-CURSOR：client 看到這個元素才用自己的指標；沒有就照舊畫進影像
    }
    withdraw_flat_fruc_srv_if_unusable(*launch_session);
    if (launch_session->flat_fruc_srv) {
      tree.put("root.VipleStreamFlatFrucSrv", 1);  // §FLAT-FRUC-SRV：client 看到這個元素才等向量
    } else if (!launch_session->flat_fruc_srv_reason.empty()) {
      tree.put("root.VipleStreamFlatFrucSrvReason", launch_session->flat_fruc_srv_reason);  // §FLAT-FRUC-SRV：不提供向量的可選原因（舊 client 忽略）
    }

    rtsp_stream::launch_session_raise(launch_session);
    relay::note_launch_binding(launch_session->id, caller_uuid, launch_session->relay_peer_declared,
                               launch_session->relay_peer_valid, launch_session->relay_peer_uuids,
                               relay_proxy_origin(request));

    // §VR-HOST-ACTION：HOLD 中的頭盔去開桌面串流處理主機上的對話框（HOLD 不受影響，這裡只記 log）
    if (!vr_params) {
      ::vr::orchestrator::note_desktop_launch(caller_uuid, std::to_string(appid));
    }

    // Stream was started successfully, we will revert the config when the app or session terminates
    revert_display_configuration = false;
  }

  template <class T>
  void resume(bool &host_audio,
              std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
              std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    std::unique_lock<std::timed_mutex> change_lk;  // 要在 g 之前宣告：g 還原完顯示器才放開
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      // §REVIEW-1215 R005：比照 /launch，configure_display 之後任何失敗出口都要還原顯示器設定
      if (revert_display_configuration) {
        display_device::revert_configuration();
      }
    });

    // §REVIEW-1213 M13：reclaim_console_session 移到下面的拒絕檢查（沒有 app、VR 忙碌、擁有權、缺參數）之後

    if (!lock_session_change(change_lk, tree, "root.resume")) {
      return;
    }

    auto current_appid = proc::proc.running();
    if (current_appid == 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "No running app to resume");

      return;
    }

    // VipleStream §M.1 — only the owner (or an admin) may resume; anyone else has to
    // confirm the takeover on the client first (§RESUME-TAKEOVER, takeover=1).
    //
    // §M.1.f.4 (2026-05-20) — owner 空 + app_running 是 idle watchdog 釋放
    // 後的孤兒狀態，視為「無主」放行（resume code path 下面在 no_active_sessions
    // 時會 reconfigure display + probe encoders 等同新 launch，由新 caller 接手）。
    //
    // §M01-D：caller_uuid 提到區塊外，下面 supersede 殘留 session 與標記
    // launch_session 身分都要用。
    const auto caller_uuid = caller_uuid_for(request);

    // VipleStream 2.0 §VR：VR 獨佔（同 /launch）。別的 client 的 VR session 進行中時一律
    // 503 VR_BUSY，放在 §M.1 擁有權（403）之前。
    if (vr_reject_if_busy(tree, caller_uuid, true)) {
      return;
    }

    // §RESUME-CLAIM（app_release_policy.h）：接回的是無主場次 → 回應成功時把呼叫者設成擁有者
    bool resume_orphan = false;
    bool resume_takeover = false;
    std::string prior_owner_uuid;
    std::string prior_owner_name;
    auto args = request->parse_query_string();
    {
      // §M.1.f.2 idle reconcile — refresh activity if caller is the owner.
      proc::proc.touch_activity(caller_uuid);
      auto owner_uuid = proc::proc.running_owner_uuid();
      bool same_caller = !caller_uuid.empty() && caller_uuid == owner_uuid;
      bool no_owner = owner_uuid.empty();
      bool caller_admin = is_admin_device(caller_uuid);
      const auto verdict = proc::resume_action(no_owner, same_caller, caller_admin, args.contains("takeover"s) && get_arg(args, "takeover") == "1", !caller_uuid.empty());
      resume_takeover = verdict == proc::resume_e::take_over;
      prior_owner_uuid = owner_uuid;
      prior_owner_name = proc::proc.running_owner_name();
      if (verdict == proc::resume_e::deny) {
        auto owner_name = proc::proc.running_owner_name();
        BOOST_LOG(info) << "[VIPLE-MULTI] /resume denied — owner="sv << owner_name
                        << " caller_uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid});
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message",
                 "Cannot resume session owned by "s
                   + (owner_name.empty() ? "another paired device"s : owner_name));
        return;
      }
      resume_orphan = no_owner;
      if (no_owner) {
        BOOST_LOG(info) << "[VIPLE-MULTI] /resume reclaiming orphan app (no owner) by uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                        << " — idle watchdog had released ownership but app state remained"sv;
      }
    }

    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }
    if (reject_unencrypted<T>(tree, args, request, "root.resume")) {
      return;
    }

    // VipleStream 2.0 §VR 步驟 1–3（relay、停用、參數），在收殘留 session 之前。
    // /resume 帶 vr=1 用於 host 上已經有 app 在跑、client 以 VR 重新接上的情況。
    std::optional<::vr::launch_params_t> vr_params;
    if (is_vr_request(args)) {
      vr_params = vr_precheck<T>(tree, args, true);
      if (!vr_params) {
        return;
      }
    }

    // §VR-LIST-FRESH（2026-12-06 查核）：平面的 /resume 和平面的 /launch 用同一條規則。VR 場次斷線後遊戲還在跑
    // （proc 仍然 running），同一台裝置、管理者、或擁有權被閒置看門狗放掉之後的任何人用平面 client 按「繼續」
    // 就會走到這裡——放行的話接到的是桌面，純 VR 遊戲仍然在等沒有人串流的頭盔。別台裝置在 VR 場次進行中
    // 已經被上面的 VR_BUSY 擋掉；這裡補的是「VR 場次已經不在、遊戲還在」的情況。
    // 只在 vr_pcvr=enabled 時生效，理由同 /launch。SteamVR Home、VR Network Test（vr_class）同樣只能用 VR 接回。
    if (!vr_params && config::vr.pcvr == config::vr_t::pcvr_e::enabled) {
      if (const auto a = find_app(current_appid);
          a && (a->vr_class || (!a->vr_launch_url.empty() &&
                                ::vr::list_fresh::flat_request_blocked(false, a->vr_launch_url, a->vr_pad, ::vr::storecats::vr_only_cached(a->steam_app_id))))) {
        BOOST_LOG(warning) << "[VIPLE-VR-LIST] refused flat resume of a VR-only "sv << (a->vr_class ? "entry"sv : "game"sv) << " \""sv << a->name
                           << "\" (Steam app "sv << a->steam_app_id << ")"sv;
        put_vr_error(tree, true, 400, VIPLE_VR_ERR_NEEDS_VR_CLIENT,
                     "\"" + a->name + "\" is running as a VR-only game. Resume it in VR from a headset, or quit it first");
        return;
      }
    }

#ifdef _WIN32
    reclaim_console_session();  // §REVIEW-1213 M13：拒絕檢查都過了才接回；下面 pcvr 的登入檢查要讀接回後的狀態
#endif

    // M1b V5（S1-11）：pcvr 的 /resume 只接回進行中的編排，而且 VR 參數要一致
    const bool pcvr_resume = vr_params && config::vr.pcvr == config::vr_t::pcvr_e::enabled;
#ifdef _WIN32
    if (pcvr_resume) {
      const auto env = ::vr::platform::cached_environment();
      // §CONSOLE-LOGIN：與 /launch 相同。沒探測過時不在這裡改錯誤，維持原本的回應。
      if (env.probed && (!env.user_present || env.console_locked)) {
        put_vr_error(tree, true, 403, "VR_NEEDS_LOGIN", "sign in to Windows first");
        return;
      }
    }
#endif
    std::optional<video::vr_probe_scope> vr_scope;
    // §REVIEW-1111：「VR Network Test」不經過 SteamVR 編排器（host 直接播片段），所以沒有「進行中的編排」可以比對。
    // 原本這裡一律要求編排器 active：網路測試中途斷線重連時 /resume 永遠 503，而 app 還算在跑，client 下一次仍然走
    // /resume——要另外送 /cancel 才出得來。
    const auto resumed_app = pcvr_resume ? find_app(proc::proc.running()) : std::optional<proc::ctx_t> {};
    const bool bench_resume = resumed_app && resumed_app->vr_bench;
    if (pcvr_resume && !bench_resume) {
      const auto cur = ::vr::orchestrator::current_params();
      if (!::vr::orchestrator::active() || !cur) {
        put_vr_error(tree, true, 503, VIPLE_VR_ERR_BUSY, "no SteamVR orchestration to resume (use /launch)");
        return;
      }
      if (cur->eye_width != vr_params->eye_width || cur->eye_height != vr_params->eye_height || cur->hz != vr_params->hz || cur->fov != vr_params->fov) {
        put_vr_error(tree, true, 503, VIPLE_VR_ERR_BUSY, "VR parameters differ from the running orchestration");
        return;
      }
      // §VR-FOVEA：driver 的設定在編排開始時就定了，/resume 不會重寫。回應裡的 fovea= 要照 driver 實際在做的，
      // client 依回應決定要不要還原（要求的值不一樣不算錯）。
      if (cur->fovea != vr_params->fovea) {
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] /resume: foveation stays at "sv << cur->fovea << "% (running orchestration; client asked for "sv << vr_params->fovea << "%)"sv;
        vr_params->fovea = cur->fovea;
      }
      // §VR-FOVEA-INSET：driver 正在用分段曲線，client 卻不懂 → 還原會錯位，不接
      if (cur->fovea_inset_u0 > 0 && !(vr_params->caps & VIPLE_VR_CLIENT_CAP_FOVEA_INSET)) {
        put_vr_error(tree, true, 503, VIPLE_VR_ERR_BUSY, "the running orchestration uses the inset foveation profile, which this client does not support");
        return;
      }
      vr_params->fovea_inset_u0 = cur->fovea_inset_u0;
      // §VR-FOVEA-TILES：同理——driver 正在出分塊的影像，client 不懂就不接；懂就沿用同一組尺寸
      if (cur->tile_w > 0 && !(vr_params->caps & VIPLE_VR_CLIENT_CAP_FOVEA_TILES)) {
        put_vr_error(tree, true, 503, VIPLE_VR_ERR_BUSY, "the running orchestration uses foveation tiles, which this client does not support");
        return;
      }
      vr_params->tile_w = cur->tile_w;
      vr_params->tile_h = cur->tile_h;
      vr_params->tile_render_w = cur->tile_render_w;
      vr_params->tile_render_h = cur->tile_render_h;
      // vrDispHz 同理：姿態預測在編排開始時就照當時的顯示更新率起算，/resume 不會重設。log 與之後用到的值都照進行中的那一次
      if (cur->disp_hz != vr_params->disp_hz) {
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] /resume: display rate for pose prediction stays at "sv << (cur->disp_hz > 0 ? cur->disp_hz : cur->hz)
                        << " Hz (running orchestration; client reported "sv << (vr_params->disp_hz > 0 ? vr_params->disp_hz : vr_params->hz) << " Hz)"sv;
        vr_params->disp_hz = cur->disp_hz;
      }
      // §VR-GAZE-FOVEA：/resume 沿用進行中的注視點協商設定（避免中途認知不一致）
      const bool cur_gaze = (cur->caps & VIPLE_VR_CLIENT_CAP_GAZE_FOVEA) && (cur->caps & VIPLE_VR_CLIENT_CAP_GAZE);
      const bool req_gaze = (vr_params->caps & VIPLE_VR_CLIENT_CAP_GAZE_FOVEA) && (vr_params->caps & VIPLE_VR_CLIENT_CAP_GAZE);
      if (cur_gaze != req_gaze) {
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] /resume: gaze foveation stays "sv << (cur_gaze ? "enabled"sv : "disabled"sv)
                        << " (running orchestration)"sv;
        if (cur_gaze) {
          vr_params->caps |= VIPLE_VR_CLIENT_CAP_GAZE_FOVEA | VIPLE_VR_CLIENT_CAP_GAZE;
        } else {
          vr_params->caps &= ~VIPLE_VR_CLIENT_CAP_GAZE_FOVEA;
        }
      }
    }

    // §M01-D A1 2026-09-23：同一個 client（同一張 TLS 憑證）重新 /resume
    // 時，先收掉它自己殘留的 stream session。
    // 事故：app 被強制關閉（沒送 /cancel、沒斷 ENet）後 10 s 內重開，舊
    // session 仍在編碼；MP-QUIC 只以 IP 當 key，新 client 的 QUIC 一連上，
    // 舊 session 的 P-frame（幀號數萬）就從新連線灌過去，新 session 的
    // IDR 被 client 的 §FRZ-B1 isBefore32 當成過期幀丟掉 → -101；而且新
    // client 的 QUIC 還會替舊 session 的 §Q-SERVER-GRACE 續命。
    // 放在擁有權（403）與參數（400）檢查之後：deny 分支結果不變；放在
    // session_count() 之前：殭屍若是最後一條，收掉後走 no_active_sessions
    // 的 configure_display + probe_encoders，與「斷線後 resume」的正規路徑
    // 相同。只收同一張憑證的 session，其他 client 不受影響。
    rtsp_stream::terminate_sessions_for_client(caller_uuid, "/resume");

    // §RESUME-TAKEOVER：放在參數檢查之後，那些被拒的請求不會把別人斷線（要看編碼器探測結果的 VR 協商除外）。擁有權當場換：之後才失敗（編碼器探測不過）時
    // 由呼叫者的閒置看門狗照平常的規則收
    if (resume_takeover) {
      BOOST_LOG(info) << "[VIPLE-MULTI] /resume takeover by uuid="sv << caller_uuid << " prior_owner="sv << prior_owner_name;
      rtsp_stream::terminate_sessions();
      if (!proc::proc.take_over_owner(current_appid, prior_owner_uuid, caller_uuid, caller_name_for(caller_uuid))) {
        BOOST_LOG(info) << "[VIPLE-MULTI] /resume takeover: the running app changed while this request was being handled"sv;
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "The running app changed. Try again.");
        return;
      }
    }

    // VipleStream 2.0 §VR 步驟 4：VR 獨佔——還有其他 session 就不能開 VR
    if (vr_params && rtsp_stream::session_count() != 0) {
      put_vr_error(tree, true, 503, VIPLE_VR_ERR_BUSY, std::format("{} other streaming session(s) are active on this host", rtsp_stream::session_count()));
      return;
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.
    const bool no_active_sessions {rtsp_stream::session_count() == 0};
    media_share::keep_awake(5);  // §PROBE-SLEEP：同 /launch
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
    const auto launch_session = make_launch_session(host_audio, args);
    launch_session->client_cert_uuid = caller_uuid;  // §M01-D：A1／A3 的身分依據
    launch_session->opener_address = net::addr_to_normalized_string(request->remote_endpoint().address());

    if (no_active_sessions) {
      if (!vr_params) {
        // §REVIEW-1215 R005：設定顯示器後若下面任何檢查失敗（probe／VR 協商／加密）要由 fail_guard 還原
        revert_display_configuration = true;
        // We want to prepare display only if there are no active sessions at
        // the moment. This should be done before probing encoders as it could
        // change the active displays.
        launch_session->appid = current_appid;  // /resume 不帶 appid；§FRUC-HOSTHZ 靠它認出是哪個遊戲
        launch_session->single_game = is_single_game(find_app(current_appid));
        launch_session->resumed = true;
        display_device::configure_display(config::video, *launch_session);
      } else {
        // §VR 步驟 6：stub 直接擷取目前的桌面，不動顯示器設定
        BOOST_LOG(info) << "[VIPLE-VR-SESSION] /resume: skipping configure_display (stub captures the current desktop)"sv;
      }

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      int probe_rc;
      if (pcvr_resume) {
        vr_scope.emplace();
        const auto shape = vr_shape_of(*vr_params);
        probe_rc = video::probe_encoders(1, &shape);
      } else {
        probe_rc = video::probe_encoders();
      }
      if (probe_rc) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", probe_failure_status_message());

        return;
      }
    }

    // VipleStream 2.0 §VR 步驟 5–7：codec 交集、recovery 模式、GUID（要看這次 probe 的結果）
    if (vr_params) {
      launch_session->vr = vr_negotiate(tree, *vr_params, caller_uuid, true, 0, steam_appid_of(resumed_app));
      if (launch_session->vr && bench_resume && launch_session->vr->pcvr) {
        // 同 /launch：標成 bench，RTSP 據此改用片段擷取；片段不分塊
        auto n = std::make_shared<::vr::negotiated_t>(*launch_session->vr);
        n->bench = true;
        n->win_runtime = false;  // §VR-WIN-RUNTIME：網路測試播片段，不開遊戲
        if (!n->dual_eye) {
          n->gpu_reason = VIPLE_VR_DUAL_UNAVAIL_OTHER;  // 沒有遊戲：不要說成「遊戲的繪圖方式做不到」
        }
        n->params.tile_w = n->params.tile_h = n->params.tile_render_w = n->params.tile_render_h = 0;
        if (n->fovea_state == VIPLE_VR_FOVEA_TILES || n->fovea_state == VIPLE_VR_FOVEA_CURVE) {
          n->fovea_state = VIPLE_VR_FOVEA_OFF_HOST;  // §VR-HUD：片段沒有注視點
        }
        launch_session->vr = n;
        BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] /resume: network test session " << n->params.eye_width << 'x' << n->params.eye_height << '@'
                        << n->params.hz << " (no SteamVR; playing the clip)";
      }
      if (!launch_session->vr) {
        return;
      }
    }

    // §VR-LAUNCH-LEFTOVER：同一款遊戲有新的 /resume（VR 或平面），取消殘留啟動監看
    if (const auto a = find_app(current_appid); a && !a->steam_app_id.empty()) {
      ::vr::orchestrator::cancel_leftover_launch(a->steam_app_id, false);  // 接回執行中的那一份，不是新的啟動
    }

#if defined(__linux__)
    // §HOTSPOT-BORROW（2026-12-13）：記下這一場 client 連進來的本機位址與 client 位址。借用已連線的無線網卡加入頭盔熱點之前，
    // 用它們判斷 client 的路徑在哪張卡上（那張絕對不借）
    platf::linux_hotspot::note_client(net::addr_to_normalized_string(request->local_endpoint().address()),
                                      net::addr_to_normalized_string(request->remote_endpoint().address()));
#endif
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.resume", 1);
    put_quic_cert_pin(tree, caller_uuid);  // §REVIEW-1213 H4
    if (vr_scope) {
      vr_scope->handoff_to_session();
    }

    // VipleStream 2.0 §VR 步驟 8（同 /launch）
    if (launch_session->vr) {
      tree.put("root.VipleStreamVRSession", ::vr::format_session_element(*launch_session->vr));
      ::vr::reserve(caller_uuid, vr_reservation_ttl());
      launch_session->flat_ml = false;
      launch_session->quic_dup = false;  // §Q-DUP：VR 場次不做 MPQUIC 複製（和 flat_ml 同一處清）
      launch_session->quic_dup_input = false;  // §Q-DUP-INPUT：同上，VR 場次不複製輸入
      launch_session->quic_punch = false;  // §Q-PUNCH：同上，VR 場次不打洞
      launch_session->view_phase = false;  // §VIEW-PHASE：VR 場次不微調（和上面同一處清）
      launch_session->client_cursor = false;  // §CLIENT-CURSOR：VR 場次不由觀看端顯示游標（和上面同一處清）
      if (launch_session->flat_fruc_srv) {
        launch_session->flat_fruc_srv = false;
        launch_session->flat_fruc_srv_reason = "vr";
      }
    } else if (launch_session->flat_ml) {
      tree.put("root.VipleStreamFlatMl", 1);  // §FLAT-ML：client 看到這個元素才啟用
    }
    if (launch_session->quic_dup) {
      tree.put("root.VipleStreamQuicDup", "1");  // §Q-DUP：client 看到這個元素才啟用逐路徑複製；沒有就照舊備援切換
      if (launch_session->quic_dup_input) {
        tree.put("root.VipleStreamQuicDupInput", "1");  // §Q-DUP-INPUT：另加元素（值不裝進 QuicDup，舊 client 只認精確的 "1"，改成 2 會連影音 dup 一起失去）
      }
    }
    if (launch_session->quic_punch) {
      tree.put("root.VipleStreamQuicPunch", "1");  // §Q-PUNCH：client 看到這個元素才經主連線要求打洞；沒有就只試固定位址
    }
    if (launch_session->view_phase) {
      tree.put("root.VipleStreamViewPhase", "1");  // §VIEW-PHASE：client 看到這個元素才回報等待；沒有就整場不微調
    }
    if (launch_session->client_cursor) {
      tree.put("root.VipleStreamClientCursor", "1");  // §CLIENT-CURSOR：client 看到這個元素才用自己的指標；沒有就照舊畫進影像
    }
    withdraw_flat_fruc_srv_if_unusable(*launch_session);
    if (launch_session->flat_fruc_srv) {
      tree.put("root.VipleStreamFlatFrucSrv", 1);  // §FLAT-FRUC-SRV：client 看到這個元素才等向量
    } else if (!launch_session->flat_fruc_srv_reason.empty()) {
      tree.put("root.VipleStreamFlatFrucSrvReason", launch_session->flat_fruc_srv_reason);  // §FLAT-FRUC-SRV：不提供向量的可選原因（舊 client 忽略）
    }

    // §RESUME-CLAIM：放在所有拒絕分支之後（被拒的 /resume 不改擁有者）。claim_orphan_owner() 會在鎖內再確認一次仍然無主
    if (proc::resume_claims_owner(resume_orphan, !caller_uuid.empty())) {
      proc::proc.claim_orphan_owner(caller_uuid, caller_name_for(caller_uuid));
    }

    rtsp_stream::launch_session_raise(launch_session);
    relay::note_launch_binding(launch_session->id, caller_uuid, launch_session->relay_peer_declared,
                               launch_session->relay_peer_valid, launch_session->relay_peer_uuids,
                               relay_proxy_origin(request));
    // §REVIEW-1215 R005：場次已建立，顯示器設定交給場次結束時還原（同 /launch）
    revert_display_configuration = false;
  }

  template <class T>
  void cancel(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
              std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    // VipleStream §M.1 — multi-user ownership guard.  /cancel without an
    // owner/admin check was the original bug: any paired device could blow
    // away anyone else's session (including Steam game children).  Behaviour:
    //   - caller == owner  : proceed (own /cancel)
    //   - caller admin     : proceed (admin can kick anyone)
    //   - no owner         : proceed (orphan reclaim — see §M.1.f.4 below)
    //   - otherwise        : 403, leave the running app alone
    // The Web UI dashboard's "Force Disconnect" button does NOT come through
    // here; it calls confighttp's /api/force_cancel which has its own admin
    // auth.  No ?force=1 escape hatch on this endpoint by design — adding one
    // would re-open the very bug we're fixing (any paired client could pass
    // ?force=1 to kill another user's session).
    auto caller_uuid = caller_uuid_for(request);
    auto caller_admin = is_admin_device(caller_uuid);
    auto owner_uuid = proc::proc.running_owner_uuid();
    auto owner_name = proc::proc.running_owner_name();
    bool same_caller = !caller_uuid.empty() && caller_uuid == owner_uuid;
    // VipleStream §M.1.f.4 (2026-05-20) — owner_uuid 為空表示 §M.1.f.2
    // idle watchdog 在 abnormal disconnect 後 AUTO-RELEASE 過，但 placebo /
    // process state 還沒收（watchdog 故意不動 app state，避免從 background
    // thread 碰 display / system_tray UI IO）。這時 running() 還會 > 0。沒
    // 這條 no_owner 旁路會把同一台 client 之後重連發的 /cancel 一律 403 擋
    // 掉，使用者必須等 service 重啟才能再用。視為「無主孤兒」對任何已驗證
    // caller 都允許收掉。
    bool no_owner = owner_uuid.empty();
    bool app_running = proc::proc.running() > 0;

    if (app_running && !no_owner && !same_caller && !caller_admin) {
      BOOST_LOG(info) << "[VIPLE-MULTI] /cancel denied — owner="sv << owner_name
                      << " caller_uuid="sv
                      << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid});
      tree.put("root.cancel", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message",
               "Cannot cancel session owned by "s
                 + (owner_name.empty() ? "another paired device"s : owner_name));
      tree.put("root.BusyByDevice", owner_name);
      tree.put("root.OwnerUuid", owner_uuid);
      return;
    }

    if (app_running && no_owner) {
      BOOST_LOG(info) << "[VIPLE-MULTI] /cancel reclaiming orphan app (no owner) by uuid="sv
                      << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                      << " — idle watchdog had released ownership but app state remained"sv;
    }

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    // §REVIEW-1215 R005：不修——terminate_sessions 維持在取狀態鎖之前；持鎖收串流會讓串流收尾（托盤通知、看門狗）在鎖內執行，互鎖風險沒有實機驗過。
    rtsp_stream::terminate_sessions();
    // VipleStream 2.0 §VR：/launch 之後還沒建立 session 的 VR 預約一併作廢（進行中的 VR
    // session 由上面的 terminate_sessions → join 撤下）
    ::vr::clear_reservation();
    // §REVIEW-1111：VR 探測交給 session 之後、session 還沒建立就 /cancel 的話，沒有人還原桌面的編碼器探測狀態
    // （正常是 VR session 結束時還原；已經還原過就是空操作）
    video::restore_desktop_probe_state();

    // §REVIEW-1111：上面的擁有者檢查和這裡之間沒有鎖。這中間若有另一個 /launch 做完（execute 整段持有狀態鎖，
    // 這裡會等到它結束），現在在跑的已經是別人的新場——照舊往下做就把它關掉了。拿到鎖之後重看一次：
    // 擁有者和檢查時不同，或已經沒有東西在跑，就不動。
    auto cancel_state_lk = proc::proc.lock_state();
    if (app_running && (proc::proc.running() <= 0 || proc::proc.running_owner_uuid() != owner_uuid)) {
      BOOST_LOG(info) << "[VIPLE-MULTI] /cancel: the running app changed while this request was being handled - leaving it alone"sv;
      app_running = false;
    }
    if (app_running) {
      // Soft handover for Steam-source apps when a non-owner takes over: Steam
      // itself runs outside our Job Object via the URL handler, so detach()
      // leaves it (and its game children) alive on the host even after our
      // streaming session ends.  Manual apps may have undo_cmds that must fire
      // (display/audio cleanup), so they fall through to terminate().
      // §IDLE-KEEP-STEAM（app_release_policy.h）：沒有擁有者（client 斷線後閒置看門狗放掉的）時是「結束 App」，
      // 不是接手——原本這裡也走 detach()，遊戲照樣留在 host 上。
      bool soft_handover = proc::cancel_action(true, same_caller, no_owner, proc::proc.is_running_steam_source()) == proc::cancel_e::soft_detach;
      if (soft_handover) {
        BOOST_LOG(info) << "[VIPLE-MULTI] /cancel soft-detach (steam-source) by uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                        << " prior_owner="sv << owner_name;
        proc::proc.detach();
      } else {
        BOOST_LOG(info) << "[VIPLE-MULTI] /cancel terminate by uuid="sv
                        << (caller_uuid.empty() ? "<unknown>"sv : std::string_view {caller_uuid})
                        << " owner="sv << owner_name
                        << " admin="sv << caller_admin;
        // §STEAM-QUIT：使用者明確結束 app → Steam 遊戲本身也要關（terminate 只關得到
        // steam:// 網址處理器，遊戲是 Steam 的子程式）。背景執行，不擋這個 HTTP 回應。
        proc::proc.quit_steam_game();
        proc::proc.terminate();
      }
    }

    // The config needs to be reverted regardless of whether "proc::proc.terminate()" was called or not.
    display_device::revert_configuration();
  }

  // ── VipleStream 2.0 §VR-PLAYER（V3）：host 的影片分享（media_share.h）。只在 HTTPS（已配對的 client 憑證）──

  namespace {
    // §REVIEW-1215 R005：縮圖與媒體 worker 都持有 response；response 的 deleter 會用到 HTTPS server，
    // 若在 server 銷毀後才釋放就成了懸空指標。所有 worker 都登記起來，完成的適時 join，關站前全部 join 收斂。
    struct worker_entry_t {
      std::thread thread;
      std::shared_ptr<std::atomic<bool>> done;
    };

    struct worker_pool_t {
      std::mutex mutex;
      std::vector<worker_entry_t> entries;
    };

    worker_pool_t &thumb_worker_pool() {
      static worker_pool_t pool;
      return pool;
    }

    void reap_thumb_workers(bool join_all) {
      auto &pool = thumb_worker_pool();
      std::vector<std::thread> to_join;
      {
        std::lock_guard lk(pool.mutex);
        for (auto it = pool.entries.begin(); it != pool.entries.end();) {
          if (join_all || it->done->load()) {
            if (it->thread.joinable()) {
              to_join.emplace_back(std::move(it->thread));
            }
            it = pool.entries.erase(it);
          } else {
            ++it;
          }
        }
      }
      for (auto &thread : to_join) {
        if (thread.joinable()) {
          thread.join();
        }
      }
    }

    // §MEDIA-WORK-SLOTS：目錄、縮圖與邊讀邊送的 Range 分別計數（各自上限）：長時間的 Range 連線
    // （含預先開好、還沒被讀的下一段）只佔 range_stream 名額，不會把目錄／縮圖的短工作名額用完；
    // 滿了直接回 503 並印各類佔用數，不排隊也不無限開執行緒。工作執行緒先放掉 response 再標記完成，
    // 關站前由 reap_thumb_workers(true) join。
    media_work_slots::slots_t &media_work_slot_board() {
      static media_work_slots::slots_t slots;
      return slots;
    }

    void log_media_slots_busy(const char *what, const media_work_slots::counts_t &counts) {
      const auto limits = media_work_slot_board().limits();
      BOOST_LOG(info) << "[VIPLE-MEDIA] " << what << " busy range=" << counts.range_streams << '/' << limits.range_streams
                      << " open=" << counts.ranges_open << '/' << limits.ranges_open
                      << " list=" << counts.short_jobs << '/' << limits.short_jobs << " thumb=" << counts.thumbnails
                      << '/' << limits.thumbnails;
    }

    template <typename Fn>
    bool run_media_worker(resp_https_t response, media_work_slots::kind_e kind, const char *what, Fn &&fn) {
      auto lease = std::make_shared<media_work_slots::lease_t>(media_work_slot_board(), kind);
      media_work_slots::counts_t counts;
      // Range 等 client 讀走時會讓出 range_stream，所以連線（執行緒）總數另外限制
      std::shared_ptr<media_work_slots::lease_t> open;
      if (kind == media_work_slots::kind_e::range_stream) {
        open = std::make_shared<media_work_slots::lease_t>(media_work_slot_board(), media_work_slots::kind_e::range_open);
      }
      if ((open && !open->try_acquire(&counts)) || !lease->try_acquire(&counts)) {
        log_media_slots_busy(what, counts);
        response->write(SimpleWeb::StatusCode::server_error_service_unavailable);
        return false;
      }
      reap_thumb_workers(false);
      auto done = std::make_shared<std::atomic<bool>>(false);
      auto held = std::make_shared<resp_https_t>(std::move(response));
      try {
        std::thread worker([held, fn = std::forward<Fn>(fn), lease, open, done]() mutable {
          // §REVIEW-1215 R005：先放掉 response（讓 deleter 在 server 還活著時執行）再標記完成
          const auto mark_done = util::fail_guard([&]() {
            held->reset();
            done->store(true, std::memory_order_release);
          });
          fn(*held, *lease);
        });
        auto &pool = thumb_worker_pool();
        std::lock_guard lk(pool.mutex);
        pool.entries.push_back({std::move(worker), std::move(done)});
      } catch (...) {
        BOOST_LOG(warning) << "[VIPLE-MEDIA] worker could not start"sv;
        if (held && *held) {
          (*held)->write(SimpleWeb::StatusCode::server_error_internal_server_error);
        }
        held->reset();
        return false;
      }
      return true;
    }

    // §MEDIA-RANGE-TIMING：每個播放（同一台裝置的 root＋相對路徑）在記憶體裡累積每一段 Range 的量測。
    // 鍵只在內部使用，log 只印流水號，不含檔名、路徑或位址。
    std::int64_t media_range_now_ms() {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct media_range_play_t {
      std::uint64_t id = 0;
      std::int64_t window_start_ms = 0;
      std::int64_t last_activity_ms = 0;
      int pending = 0;
      bool eof_ok = false;
      std::vector<media_range_stats::segment_t> window;
      std::optional<media_range_stats::segment_t> prev;
    };

    struct media_range_pending_t {
      std::string key;
      std::uint64_t play_id = 0;
      bool last = false;
      media_range_stats::segment_t sample;
    };

    /// 不開計時執行緒：中途停播的那一場，等下一次有人播放或 server 關站時才補印。
    class media_range_tracker_t {
    public:
      /// Range 要求一進來就更新活動時間，避免讀檔／送出很久時被當成中途停止。
      void note_request(const std::string &key, std::int64_t now_ms) {
        std::vector<std::string> lines;
        {
          std::lock_guard lk(mutex_);
          housekeep_locked(now_ms, lines);  // 先收掉停太久的那一場，暫停的時間才不會算成段間隔
          if (auto it = plays_.find(key); it != plays_.end()) {
            it->second.last_activity_ms = std::max(it->second.last_activity_ms, now_ms);
          }
        }
        for (const auto &line : lines) {
          BOOST_LOG(info) << line;
        }
      }

      std::uint64_t segment_ready(const std::string &key, std::int64_t req_ms, bool offset_zero, bool last, std::uint64_t bytes,
                                  std::int64_t open_ms, std::int64_t read_ms) {
        std::vector<std::string> lines;
        std::uint64_t token = 0;
        {
          std::lock_guard lk(mutex_);
          const std::int64_t now = media_range_now_ms();
          housekeep_locked(now, lines);
          auto it = plays_.find(key);
          if (it != plays_.end() && offset_zero) {
            // 同一個檔重新從頭播放（或使用者拉回開頭）：上一場先收掉，這次算新的一場播放。
            emit_window_locked(it->second, "restart", false, lines);
            plays_.erase(it);
            it = plays_.end();
          }
          if (it == plays_.end()) {
            media_range_play_t play;
            play.id = next_play_id_++;
            play.window_start_ms = req_ms;
            play.last_activity_ms = std::max(req_ms, now);
            it = plays_.emplace(key, std::move(play)).first;
          }
          auto &play = it->second;
          play.last_activity_ms = std::max(play.last_activity_ms, std::max(req_ms, now));
          ++play.pending;

          token = next_token_++;
          media_range_pending_t pending;
          pending.key = key;
          pending.play_id = play.id;
          pending.last = last;
          pending.sample.req_ms = req_ms;
          pending.sample.open_ms = std::max<std::int64_t>(0, open_ms);
          pending.sample.read_ms = std::max<std::int64_t>(0, read_ms);
          pending.sample.bytes = bytes;
          pending.sample.ok = true;
          pending_.emplace(token, std::move(pending));
        }
        for (const auto &line : lines) {
          BOOST_LOG(info) << line;
        }
        return token;
      }

      /// 邊讀邊送時 read_file 分散在每次送出之間：先記下起始段，結束前補上實際讀檔總時間與送出的位元組。
      void segment_update(std::uint64_t token, std::int64_t read_ms, std::uint64_t bytes) {
        std::lock_guard lk(mutex_);
        auto pit = pending_.find(token);
        if (pit == pending_.end()) {
          return;
        }
        pit->second.sample.read_ms = std::max<std::int64_t>(0, read_ms);
        pit->second.sample.bytes = bytes;
      }

      void segment_sent(std::uint64_t token, std::int64_t send_ms, bool ok) {
        std::vector<std::string> lines;
        {
          std::lock_guard lk(mutex_);
          auto pit = pending_.find(token);
          if (pit == pending_.end()) {
            return;
          }
          media_range_pending_t pending = std::move(pit->second);
          pending_.erase(pit);
          const std::int64_t now = media_range_now_ms();
          auto it = plays_.find(pending.key);
          if (it == plays_.end() || it->second.id != pending.play_id) {
            return;
          }
          auto &play = it->second;
          play.pending = std::max(0, play.pending - 1);
          media_range_stats::segment_t sample = pending.sample;
          sample.send_ms = std::max<std::int64_t>(0, send_ms);
          sample.send_done_ms = now;
          sample.ok = ok;
          play.window.push_back(sample);
          play.last_activity_ms = std::max(play.last_activity_ms, now);
          if (pending.last && ok) {
            play.eof_ok = true;
          }
          housekeep_locked(now, lines);
        }
        for (const auto &line : lines) {
          BOOST_LOG(info) << line;
        }
      }

      /// server 關站前呼叫：把還沒印的場次收尾。
      void stop() {
        std::vector<std::string> lines;
        {
          std::lock_guard lk(mutex_);
          for (auto &kv : plays_) {
            emit_window_locked(kv.second, "server-stop", false, lines);
          }
          plays_.clear();
          pending_.clear();
        }
        for (const auto &line : lines) {
          BOOST_LOG(info) << line;
        }
      }

    private:
      void emit_window_locked(media_range_play_t &play, const char *reason, bool keep, std::vector<std::string> &lines) {
        if (play.window.empty()) {
          return;
        }
        const auto last = *std::max_element(play.window.begin(), play.window.end(), [](const auto &a, const auto &b) {
          if (a.req_ms != b.req_ms) {
            return a.req_ms < b.req_ms;
          }
          return a.send_done_ms < b.send_done_ms;
        });
        const auto summary = media_range_stats::summarize(std::move(play.window), play.prev);
        play.window.clear();
        lines.push_back(media_range_stats::format_line(play.id, reason, summary));
        if (keep) {
          play.prev = last;
        }
      }

      void housekeep_locked(std::int64_t now, std::vector<std::string> &lines) {
        for (auto it = plays_.begin(); it != plays_.end();) {
          auto &play = it->second;
          if (play.pending == 0 && play.eof_ok) {
            emit_window_locked(play, "eof", false, lines);
            it = plays_.erase(it);
            continue;
          }
          if (play.pending == 0 && now - play.last_activity_ms >= media_range_stats::k_window_ms) {
            emit_window_locked(play, "idle", false, lines);
            it = plays_.erase(it);
            continue;
          }
          if (now - play.window_start_ms >= media_range_stats::k_window_ms) {
            emit_window_locked(play, "60s", true, lines);
            play.window_start_ms = now;
          }
          ++it;
        }
      }

      std::mutex mutex_;
      std::uint64_t next_play_id_ = 1;
      std::uint64_t next_token_ = 1;
      std::unordered_map<std::string, media_range_play_t> plays_;
      std::unordered_map<std::uint64_t, media_range_pending_t> pending_;
    };

    media_range_tracker_t &media_range_tracker() {
      static media_range_tracker_t tracker;
      return tracker;
    }

    /// §MEDIA-RANGE-STREAM：worker 每送一塊就等 send() 的完成回呼；關站時 io 先停，回呼不一定會來，
    /// 關站前先叫醒等著的 worker，reap_thumb_workers(true) 才不會卡到逾時。
    struct media_send_wait_t {
      bool done = false;
      SimpleWeb::error_code ec;
    };
    std::mutex media_send_wait_mutex;
    std::condition_variable media_send_wait_cv;
    bool media_send_stopping = false;

    void cancel_media_file_sends() {
      std::lock_guard lk(media_send_wait_mutex);
      media_send_stopping = true;
      media_send_wait_cv.notify_all();
    }
  }  // namespace

  void media_xml_reply(resp_https_t &response, pt::ptree &tree) {
    std::ostringstream data;
    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  /// 影片模式的每個請求：別讓主機因為閒置而睡眠，Tailscale 掉到中繼就打洞
  void media_activity(const req_https_t &request) {
    media_share::keep_awake();
    tailscale_path::keep_direct(net::addr_to_normalized_string(request->remote_endpoint().address()));
  }

  void media_roots(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    print_req<SunshineHTTPS>(request);
    // §MEDIA-ROOTS：分享根可能在沒回應的網路磁碟上，探測改在 media worker 做（media_share 內另有總時限），
    // 不再占住唯一的 HTTPS 執行緒。
    run_media_worker(response, media_work_slots::kind_e::short_job, "roots",
                     [](resp_https_t &response, media_work_slots::lease_t &) {
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", 200);
      for (const auto &r : media_share::roots_with_status()) {
        pt::ptree node;
        node.put("Index", r.index);
        node.put("Name", r.name);
        node.put("Kind", r.drive ? "drive" : "folder");  // §VR-PLAYER：舊 client 不認得這個欄位，會忽略
        const media_share::root_t view {r.index, r.name, r.path, r.drive};
        // §MEDIA-FILEOPS：舊 client 忽略。新 client 連舊 server、讀不到這個欄位時要當成 0。
        node.put("Writable", (!r.unavailable && media_share::root_writable(view)) ? 1 : 0);
        // §MEDIA-ROOTS：逾時暫時無法使用的根目錄。舊 client 忽略未知欄位；新 client 讀不到時當成 0（可用）。
        node.put("Unavailable", r.unavailable ? 1 : 0);
        tree.add_child("root.Folder", node);
      }
      // §MEDIA-XCODE：這台主機能即時轉檔成哪些格式（探測結果；不能轉檔時沒有這個元素，舊 client 忽略）
      if (const auto t = media_xcode::capabilities(); !t.empty()) {
        tree.put("root.Transcode", t);
      }
      // §MEDIA-RANGE-STREAM：主機宣告每一段 Range 最多回多少位元組。舊 client 忽略未知元素、照自己要的 8 MB 送；
      // 新 client 看到才把每段上限放大（/viple/media/file 仍照要求的範圍與這個上限截短）。
      tree.put("root.MediaRangeMax", media_range_send::k_max_range_bytes);
      media_xml_reply(response, tree);
    });
  }

  void media_list(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    print_req<SunshineHTTPS>(request);
    auto args = request->parse_query_string();
    int root = -1;
    try {
      root = std::stoi(get_arg(args, "root"));
    } catch (...) {
      root = -1;
    }
    const auto rel = get_arg(args, "path", "");
    if (!media_range_send::valid_utf8_path(rel)) {
      pt::ptree tree;
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "bad path");
      media_xml_reply(response, tree);
      return;
    }
    // §MEDIA-PARALLEL：列目錄（含開目錄、stat 每個項目）在 worker 做
    run_media_worker(response, media_work_slots::kind_e::short_job, "list",
                     [root, rel](resp_https_t &response, media_work_slots::lease_t &) {
      pt::ptree tree;
      std::vector<media_share::entry_t> entries;
      std::string err;
      if (!media_share::list(root, rel, &entries, &err)) {
        tree.put("root.<xmlattr>.status_code", 404);
        tree.put("root.<xmlattr>.status_message", err);
        media_xml_reply(response, tree);
        return;
      }
      tree.put("root.<xmlattr>.status_code", 200);
      for (const auto &e : entries) {
        pt::ptree node;
        node.put("Name", e.name);
        node.put("Dir", e.is_dir ? 1 : 0);
        node.put("Size", e.size);
        node.put("Mtime", e.mtime);
        tree.add_child("root.Entry", node);
      }
      media_xml_reply(response, tree);
    });
  }

  void media_file(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    // §MEDIA-RANGE-STREAM：每段最多回 k_max_range_bytes（206 的範圍可能比要求的短，Content-Range 照實際的寫；
    // client 一段一段要，見頭盔端的 mediapipeline.cpp 的 RangeReader）。整段讀進記憶體再送在 64 MB 上限時
    // 同時幾條就佔掉數百 MB，而且第一塊要等整段讀完才出去；改成固定 k_buffer_bytes 邊讀邊送，送完一塊才讀下一塊：
    //   - 記憶體與段長無關；client 不讀時 worker 就停在等送出，不再往後讀檔。
    //   - 2026-10-19 用 Response::send() 分段送遇到 seek 後整個 HTTPS 不回，原因是連線解構等對方的 TLS close_notify；
    //     2026-10-20 已在 nvhttp.h 的 SunshineHTTPS 解構子修掉（只送自己的 close_notify、不等對方），所以可以這樣送。
    //   - 每送一塊前重設連線計時器（45 秒），只看單塊有沒有進度，不被整段花超過 45 秒切斷。
    const std::int64_t range_req_ms = media_range_now_ms();  // §MEDIA-RANGE-TIMING：段間隔用要求到達時間
    auto args = request->parse_query_string();
    int root = -1;
    try {
      root = std::stoi(get_arg(args, "root"));
    } catch (...) {
      root = -1;
    }
    const auto rel = get_arg(args, "path", "");
    if (!media_range_send::valid_utf8_path(rel)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA] file denied root="sv << root << " (bad path)";
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      return;
    }
    std::string range;
    if (auto it = request->header.find("Range"); it != request->header.end()) {
      range = it->second;
    }
    // 播放分組鍵只在記憶體使用（裝置 UUID＋root＋路徑），不寫進 log。
    std::string range_play_key = std::to_string(root) + '\x1f' + rel + '\x1f' + caller_uuid_for(request);
    media_range_tracker().note_request(range_play_key, range_req_ms);
    // §MEDIA-PARALLEL：開檔、Range 讀取都在 worker 做，HTTPS 執行緒不等磁碟；檢查與錯誤碼同原本
    run_media_worker(response, media_work_slots::kind_e::range_stream, "range",
                     [root, rel, range = std::move(range), play_key = std::move(range_play_key), range_req_ms](
                         resp_https_t &response, media_work_slots::lease_t &lease) {
      // §REVIEW-1213 H6/T60：以持有的目錄 handle 相對開檔一次，之後的 Range 讀取都用同一個 handle，
      // 不再拿 resolve 的路徑重開（檢查後被換成連結也讀不到分享根以外；改名／刪除也不影響已開的 handle）。
      media_share::file_t file;
      std::string err;
      const auto open_t0 = std::chrono::steady_clock::now();
      if (!media_share::open_file(root, rel, &file, &err)) {
        BOOST_LOG(info) << "[VIPLE-MEDIA] file denied root="sv << root << " ("sv << (err.empty() ? "not a file"s : err) << ')';
        response->write(SimpleWeb::StatusCode::client_error_not_found);
        return;
      }
      const auto open_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - open_t0).count();
      const std::uint64_t size = file.size;
      std::uint64_t b = 0, e = 0;
      if (!media_share::parse_range(range, size, media_range_send::k_max_range_bytes, &b, &e)) {
        SimpleWeb::CaseInsensitiveMultimap h;
        h.emplace("Content-Range", "bytes */" + std::to_string(size));
        response->write(SimpleWeb::StatusCode::client_error_range_not_satisfiable, h);
        return;
      }
      const std::uint64_t total = e - b + 1;
      const bool last_range = (size > 0 && e + 1 == size);
      std::string buffer(media_range_send::k_buffer_bytes, '\0');
      std::uint64_t range_token = 0;

      auto start = [&](std::uint64_t length) {
        if (b == 0) {
          BOOST_LOG(info) << "[VIPLE-MEDIA] serving root="sv << root << " size="sv << size;
        }
        SimpleWeb::CaseInsensitiveMultimap h;
        h.emplace("Content-Type", media_share::content_type(file.path));
        h.emplace("Accept-Ranges", "bytes");
        h.emplace("Content-Range", "bytes " + std::to_string(b) + "-" + std::to_string(e) + "/" + std::to_string(size));
        h.emplace("Content-Length", std::to_string(length));
        response->close_connection_after_response = true;
        response->write(SimpleWeb::StatusCode::success_partial_content, ""sv, h);
        // §MEDIA-RANGE-TIMING：先登記這一段（req_ms 是要求到達時間、pending 讓長時間串流不被當成停播），
        // 全部讀完後 segment_update 補實際讀檔時間與送出的位元組。
        range_token = media_range_tracker().segment_ready(play_key, range_req_ms, b == 0, last_range, length, open_ms, 0);
        return true;
      };

      auto read_chunk = [&](std::uint64_t at, char *dst, std::size_t want, std::size_t *got) {
        return media_share::read_file(file, at, dst, want, got);
      };

      auto send_chunk = [&](const char *data, std::size_t n) {
        response->write(data, static_cast<std::streamsize>(n));
        auto wait = std::make_shared<media_send_wait_t>();
        // §MEDIA-WORK-SLOTS：單塊送出最多等 45 秒；client 暫停太久被關線時，下一次讀會從正確位移
        // 重開一段（見頭盔端 RangeReader 的 read／openAt），不會壞片。
        constexpr long k_idle_timeout_sec = 45;
        response->set_timeout(k_idle_timeout_sec);
        response->send([wait](const SimpleWeb::error_code &ec) {
          std::lock_guard lk(media_send_wait_mutex);
          wait->ec = ec;
          wait->done = true;
          media_send_wait_cv.notify_all();
        });
        // §MEDIA-WORK-SLOTS：client 還沒讀走這一塊（例如預先開好的下一段）時 worker 會卡在這裡等送出；
        // 等的期間先把 Range 名額還回去，才不會佔著名額擋住其他 Range 或短工作。寫完再拿回來讀下一塊。
        lease.release();
        bool ok;
        {
          std::unique_lock lk(media_send_wait_mutex);
          const bool woken = media_send_wait_cv.wait_for(lk, std::chrono::seconds(k_idle_timeout_sec + 15), [&]() {
            return wait->done || media_send_stopping;
          });
          if (!woken || media_send_stopping) {
            return false;
          }
          ok = !wait->ec;
        }
        if (ok) {
          lease.acquire();
        }
        return ok;
      };

      auto cancelled = []() {
        std::lock_guard lk(media_send_wait_mutex);
        return media_send_stopping;
      };

      const auto res = media_range_send::stream(b, total, buffer.data(), buffer.size(), read_chunk, start, send_chunk, cancelled);
      if (range_token != 0) {
        media_range_tracker().segment_update(range_token, res.read_ms, res.bytes_sent);
        media_range_tracker().segment_sent(range_token, res.send_ms, res.ok());
      } else if (res.status == media_range_send::status_e::read_error || res.status == media_range_send::status_e::short_read) {
        // 表頭還沒開始送：跟原本整段讀不滿時一樣回 500（之後才變短就只能斷連線，client 自己重開）
        response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      }
    });
  }

  // §VR-PLAYER-THUMB（2026-10-23）：影片檔的縮圖（頭盔影片模式「電腦」分頁的格狀檢視）。路徑檢查同 media_file；
  // 拿不到縮圖回 404（client 顯示預設圖示）。舊 server 沒有這個端點也是 404，client 一樣處理
  void media_thumb(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    auto args = request->parse_query_string();
    int root = -1;
    try {
      root = std::stoi(get_arg(args, "root"));
    } catch (...) {
      root = -1;
    }
    const auto rel = get_arg(args, "path", "");
    if (!media_range_send::valid_utf8_path(rel)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA] thumb denied root="sv << root << " (bad path)";
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      return;
    }
    // 以已驗證的 handle 產生縮圖（Windows 用 handle 查出的真實路徑並讓 handle／上層目錄釘住；Linux 用繼承的 fd），
    // 不再只是檢查路徑後再交給外部程式重開。
    media_share::file_t file;
    std::string err;
    if (!media_share::open_external_file(root, rel, &file, &err)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA] thumb denied root="sv << root << " ("sv << (err.empty() ? "not a file"s : err) << ')';
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      return;
    }
    // 縮圖可能要好幾秒：https_server 只有一條執行緒，不能在這裡等（code review 2026-10-23：會卡住 /serverinfo、/launch、
    // 影片的範圍請求）。改在自己的執行緒產生，做完再寫回應——Simple-Web-Server 的回應在最後一個 shared_ptr 釋放時才送出，
    // 支援從別的執行緒寫（官方範例的做法）；不是 Response::send() 的邊讀邊送（那個 10-19 曾讓整個 HTTPS 卡死）。
    // §REVIEW-1205 U004#6：每個請求開一條執行緒、原本沒有上限：對大資料夾連發（或刻意連發）會同時跑幾十條解碼。
    // §MEDIA-WORK-SLOTS：縮圖用獨立的 thumbnail 名額（最多 4 條），和 Range 串流分開；滿了回 503 並印佔用數。
    // （我們的 client 一次最多要 2 張，非 404 的失敗會晚點再試）
    auto lease = std::make_shared<media_work_slots::lease_t>(media_work_slot_board(), media_work_slots::kind_e::thumbnail);
    media_work_slots::counts_t counts;
    if (!lease->try_acquire(&counts)) {
      char what[48];
      snprintf(what, sizeof(what), "thumb root=%d", root);
      log_media_slots_busy(what, counts);
      response->write(SimpleWeb::StatusCode::server_error_service_unavailable);
      return;
    }
    // 名額跟著 lease 走：執行緒結束、或執行緒根本開不起來（std::thread 丟例外）時都會還回去
    reap_thumb_workers(false);  // §REVIEW-1215 R005：順手收掉已結束的 worker，避免執行緒控制代碼一直累積
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread worker([response, file = std::move(file), root, lease, done]() mutable {
      // §REVIEW-1215 R005：先放掉 response（讓 deleter 在 server 還活著時執行）再標記完成
      const auto mark_done = util::fail_guard([&]() {
        response.reset();
        done->store(true);
      });
      std::string data, type, err;
      const auto t0 = std::chrono::steady_clock::now();
      if (!media_share::thumbnail(std::move(file), &data, &type, &err)) {
        BOOST_LOG(info) << "[VIPLE-MEDIA] thumb unavailable root="sv << root << ": "sv << err;
        response->write(SimpleWeb::StatusCode::client_error_not_found);
        return;
      }
      BOOST_LOG(debug) << "[VIPLE-MEDIA] thumb root="sv << root << " bytes="sv << data.size() << " in "sv
                       << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"sv;
      SimpleWeb::CaseInsensitiveMultimap h;
      h.emplace("Content-Type", type);
      h.emplace("Cache-Control", "private, max-age=86400");
      response->write(SimpleWeb::StatusCode::success_ok, data, h);
    });
    {
      auto &pool = thumb_worker_pool();
      std::lock_guard lk(pool.mutex);
      pool.entries.push_back({std::move(worker), std::move(done)});
    }
  }

  namespace {
    /**
     * §MEDIA-XCODE：轉檔串流的送出端。轉檔執行緒每讀到一段就包成一個 chunk、send() 之後等它送完才讀下一段：
     * 記憶體只有一段，client 不讀時轉檔器的管線也會塞住而停下來。每送完一段就把連線計時器重設成
     * k_idle_timeout_sec，client 那麼久都沒讀走資料時計時器關掉連線、send 失敗，轉檔執行緒就結束子行程。
     */
    class media_stream_writer_t: public media_xcode::writer_t {
    public:
      explicit media_stream_writer_t(resp_https_t response):
          response_(std::move(response)),
          st_(std::make_shared<state_t>()) {}

      ~media_stream_writer_t() override {
        response_.reset();
      }

      void begin(double actual_start) override {
        SimpleWeb::CaseInsensitiveMultimap h;
        h.emplace("Content-Type", "video/x-matroska");
        h.emplace("Transfer-Encoding", "chunked");
        h.emplace("Cache-Control", "no-store");
        h.emplace("X-Viple-Start", media_xcode::logic::format_seconds(actual_start));
        response_->close_connection_after_response = true;
        response_->write(SimpleWeb::StatusCode::success_ok, h);  // 狀態行與表頭；跟第一段一起送
      }

      void fail(int status, const std::string &) override {
        response_->close_connection_after_response = true;
        response_->write(status == 503 ? SimpleWeb::StatusCode::server_error_service_unavailable : SimpleWeb::StatusCode::server_error_internal_server_error);
        response_.reset();
      }

      bool write(const char *data, std::size_t n) override {
        if (n == 0) {
          return true;  // 長度 0 的 chunk 是結尾，不能拿來送一般資料
        }
        *response_ << media_xcode::logic::chunk_header(n);
        response_->write(data, static_cast<std::streamsize>(n));
        *response_ << "\r\n";
        return flush();
      }

      void finish() override {
        *response_ << "0\r\n\r\n";
        flush();
        response_.reset();
      }

      std::string error() const override {
        std::lock_guard lk(st_->m);
        return st_->error.empty() ? "client closed"s : st_->error;
      }

      void abort() override {
        std::lock_guard lk(st_->m);
        st_->aborted = true;
        if (st_->error.empty()) {
          st_->error = "aborted";
        }
        st_->cv.notify_all();
      }

    private:
      struct state_t {
        mutable std::mutex m;
        std::condition_variable cv;
        bool pending = false;
        bool failed = false;
        bool aborted = false;
        std::string error;
      };

      bool flush() {
        {
          std::lock_guard lk(st_->m);
          if (st_->failed || st_->aborted) {
            return false;
          }
          st_->pending = true;
        }
        response_->set_timeout(media_xcode::k_idle_timeout_sec);
        auto st = st_;
        response_->send([st](const SimpleWeb::error_code &ec) {
          std::lock_guard lk(st->m);
          st->pending = false;
          if (ec) {
            st->failed = true;
            if (st->error.empty()) {
              // 計時器關掉連線（client 太久沒讀）也是這裡；分不出來時兩個都寫
              st->error = "client closed or idle: " + utf_utils::errmsg(ec);
            }
          }
          st->cv.notify_all();
        });
        std::unique_lock lk(st_->m);
        // 計時器會在 k_idle_timeout_sec 關掉連線；這裡多等一點當保險（伺服器停止時回呼可能永遠不來）
        const bool ok = st_->cv.wait_for(lk, std::chrono::seconds(media_xcode::k_idle_timeout_sec + 15), [&]() {
          return !st_->pending || st_->aborted;
        });
        if (!ok && st_->error.empty()) {
          st_->error = "idle timeout";
        }
        return ok && !st_->failed && !st_->aborted;
      }

      resp_https_t response_;
      std::shared_ptr<state_t> st_;
    };
  }  // namespace

  // §MEDIA-XCODE（2026-12-18）：轉檔串流。路徑檢查同 media_file；參數見 media_xcode_logic.h 的 parse_request。
  // 回應是 chunked 的 Matroska（不支援 Range；跳轉就重新要一條，start 帶新的起點），X-Viple-Start 是實際起點秒。
  // 400 參數不對、404 不在分享內、409 別的 client 已經用滿、503 轉檔器不能用（沒有、還在探測、沒有登入的使用者、全部編碼器失敗）。
  // §REVIEW-1224 S2-2：不修——裝置停用時不另外停掉已經開始的轉檔：那是停用之前就核准的一部影片，播完或跳轉就結束，新的請求會被擋下。
  void media_stream(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    auto args = request->parse_query_string();
    int root = -1;
    try {
      root = std::stoi(get_arg(args, "root"));
    } catch (...) {
      root = -1;
    }
    const auto rel = get_arg(args, "path", "");
    if (!media_range_send::valid_utf8_path(rel)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] denied root="sv << root << " (bad path)";
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      return;
    }
    // 先以已驗證的 handle 開檔（Windows：含上層目錄都不允許刪除／改名），再交給轉檔執行緒；不再用路徑重開。
    media_share::file_t file;
    std::string err;
    if (!media_share::open_external_file(root, rel, &file, &err)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] denied root="sv << root << " ("sv << (err.empty() ? "not a file"s : err) << ')';
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      return;
    }
    media_xcode::logic::request_t req;
    if (!media_xcode::logic::parse_request(get_arg(args, "start", ""), get_arg(args, "kbps", ""), get_arg(args, "height", ""), get_arg(args, "codec", ""), &req, &err)) {
      BOOST_LOG(info) << "[VIPLE-MEDIA-XCODE] bad request: "sv << err;
      response->write(SimpleWeb::StatusCode::client_error_bad_request, err);
      return;
    }
    auto uuid = caller_uuid_for(request);
    if (uuid.empty()) {
      uuid = "<unknown>";
    }
    const int status = media_xcode::start_stream(uuid, std::move(file), req, std::make_unique<media_stream_writer_t>(response));
    if (status == 409) {
      response->write(SimpleWeb::StatusCode::client_error_conflict);
    } else if (status != 0) {
      response->write(SimpleWeb::StatusCode::server_error_service_unavailable);
    }
  }

  // §MEDIA-FILEOPS：失敗都走跟 /list 一樣的 XML 外殼（HTTP 仍是 200），status_code／status_message 給 client 對翻譯。
  void media_fail(resp_https_t response, int code, const std::string &message) {
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", code);
    tree.put("root.<xmlattr>.status_message", message);
    media_xml_reply(response, tree);
  }

  bool media_has_arg(const args_t &args, const char *name) {
    return args.find(name) != std::end(args);
  }

  bool media_parse_i32(const std::string &s, int *out) {
    if (s.empty() || s.size() > 11) {
      return false;
    }
    std::size_t i = 0;
    int sign = 1;
    if (s[0] == '-') {
      if (s.size() == 1) {
        return false;
      }
      sign = -1;
      i = 1;
    }
    // Windows 的 long 是 32 位元，先乘再比會溢位。用 64 位元，而且在乘之前就擋掉。
    unsigned long long value = 0;
    for (; i < s.size(); i++) {
      if (s[i] < '0' || s[i] > '9') {
        return false;
      }
      const auto digit = static_cast<unsigned long long>(s[i] - '0');
      if (value > (2147483647ull - digit) / 10ull) {
        return false;
      }
      value = value * 10ull + digit;
    }
    *out = static_cast<int>(sign * static_cast<long long>(value));
    return true;
  }

  bool media_parse_job_id(const std::string &s, std::uint64_t *out) {
    if (s.empty() || s.size() > 20) {
      return false;
    }
    std::uint64_t value = 0;
    for (unsigned char c : s) {
      if (c < '0' || c > '9') {
        return false;
      }
      const auto digit = static_cast<std::uint64_t>(c - '0');
      if (value > (~std::uint64_t {0} - digit) / 10) {
        return false;
      }
      value = value * 10 + digit;
    }
    if (value == 0) {
      return false;
    }
    *out = value;
    return true;
  }

  // 參數在進 media_share 之前就缺了：那裡不會記 log，這裡補一行。op 只允許四個已知名字，避免把 client 的字串寫進 log。
  void media_log_reject(const std::string &op) {
    const char *shown = "unknown";
    if (op == "mkdir" || op == "delete" || op == "copy" || op == "move") {
      shown = op.c_str();
    }
    BOOST_LOG(info) << "[VIPLE-MEDIA] op="sv << shown << " result=bad request"sv;
  }

  void media_op(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    print_req<SunshineHTTPS>(request);
    const auto args = request->parse_query_string();
    if (!media_has_arg(args, "op")) {
      media_log_reject("");
      media_fail(response, 400, "bad request");
      return;
    }
    const auto op = get_arg(args, "op");
    const bool is_mkdir = op == "mkdir";
    const bool is_delete = op == "delete";
    const bool is_copy = op == "copy";
    const bool is_move = op == "move";
    if (!is_mkdir && !is_delete && !is_copy && !is_move) {
      media_log_reject(op);
      media_fail(response, 400, "bad request");
      return;
    }
    if (!media_has_arg(args, "root") || !media_has_arg(args, "path") || (is_mkdir && !media_has_arg(args, "name")) ||
        ((is_copy || is_move) && (!media_has_arg(args, "droot") || !media_has_arg(args, "dpath")))) {
      media_log_reject(op);
      media_fail(response, 400, "bad request");
      return;
    }
    int root = 0;
    if (!media_parse_i32(get_arg(args, "root"), &root)) {
      media_log_reject(op);
      media_fail(response, 400, "bad request");
      return;
    }
    const auto path = get_arg(args, "path");
    if (!media_range_send::valid_utf8_path(path) ||
        ((is_copy || is_move) && !media_range_send::valid_utf8_path(get_arg(args, "dpath")))) {
      media_log_reject(op);
      media_fail(response, 400, "bad request");
      return;
    }
    media_share::op_result_t result;
    if (is_mkdir) {
      result = media_share::make_directory(root, path, get_arg(args, "name"));
    } else if (is_delete) {
      result = media_share::start_background("delete", root, path, 0, {}, false);
    } else {
      int droot = 0;
      if (!media_parse_i32(get_arg(args, "droot"), &droot)) {
        media_log_reject(op);
        media_fail(response, 400, "bad request");
        return;
      }
      result = media_share::start_background(op, root, path, droot, get_arg(args, "dpath"), true);
    }
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", result.status);
    if (result.status != 200) {
      tree.put("root.<xmlattr>.status_message", result.message);
    } else if (result.job != 0) {
      tree.put("root.Job", result.job);
    }
    media_xml_reply(response, tree);
  }

  void media_opstatus(resp_https_t response, req_https_t request) {
    media_activity(request);  // §MEDIA-AWAKE、§TS-ALWAYS
    print_req<SunshineHTTPS>(request);
    const auto args = request->parse_query_string();
    if (!media_has_arg(args, "id")) {
      media_fail(response, 400, "bad request");
      return;
    }
    std::uint64_t id = 0;
    if (!media_parse_job_id(get_arg(args, "id"), &id)) {
      media_fail(response, 400, "bad request");
      return;
    }
    media_share::job_status_t status;
    const auto result = media_share::background_status(id, &status);
    if (result.status != 200) {
      media_fail(response, result.status, result.message);
      return;
    }
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.State", status.state);
    tree.put("root.Done", status.done);
    tree.put("root.Total", status.total);
    tree.put("root.Error", status.error);
    media_xml_reply(response, tree);
  }

  void media_opcancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    const auto args = request->parse_query_string();
    if (!media_has_arg(args, "id")) {
      media_fail(response, 400, "bad request");
      return;
    }
    std::uint64_t id = 0;
    if (!media_parse_job_id(get_arg(args, "id"), &id)) {
      media_fail(response, 400, "bad request");
      return;
    }
    const auto result = media_share::background_cancel(id);
    if (result.status != 200) {
      media_fail(response, result.status, result.message);
      return;
    }
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    media_xml_reply(response, tree);
  }

  // §TS-RELAY（2026-12-05）：已配對的 client 在開串流之前發現 VPN 走中繼時，請這台 host 也對它打洞（restun＋disco ping）。
  // 打洞要兩端同時做；還沒有場次時 host 不會自己打。只掛在 HTTPS（憑證驗過＝已配對）；對象只能是這條連線的來源位址
  // （不收參數，叫不動 host 去打別人）；不是 Tailscale 位址就不做；頻率限制與「同時最多一輪」在 tailscale_path 裡。
  void tspunch(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    const auto remote = net::addr_to_normalized_string(request->remote_endpoint().address());
    const auto reply = tailscale_path::request_punch(remote);
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.Result", tailscale_path::punch_name(reply.result));
    tree.put("root.Path", reply.path < 0 ? "unknown" : (reply.path == 0 ? "direct" : "relay"));
    media_xml_reply(response, tree);
  }

  // §VR-HOST-ACTION（docs/specs/vr_host_action.md 第 4 節）：頭盔查自己的 HOLD（Steam 在主機桌面等使用者處理時）、或取消它。
  // 只掛在 HTTPS（憑證驗過＝已配對）；身分照這條連線的配對憑證認，uniqueid 參數只是頭盔帶來對照用——別的頭盔查到的一律是 none。
  void viplevrhold(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    const auto args = request->parse_query_string();
    const bool cancel = get_arg(args, "cancel", "0") == "1";
    const auto hold = ::vr::orchestrator::hold_query(caller_uuid_for(request), cancel);
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.state", ::vr::host_action::state_name(hold.state));
    tree.put("root.appid", hold.app_id);
    tree.put("root.steamappid", hold.steam_app_id);
    tree.put("root.appname", hold.app_name);
    tree.put("root.task", hold.task);
    tree.put("root.seconds", hold.seconds);
    tree.put("root.nodialog", hold.no_dialog ? 1 : 0);
    media_xml_reply(response, tree);
  }

  template<class T>
  void appasset(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    auto args = request->parse_query_string();
    // §REVIEW-1215 R005：缺 appid 時 get_arg 會丟例外，SimpleWeb 不寫任何 HTTP 回應；明確回 400
    if (args.find("appid"s) == std::end(args)) {
      response->write(SimpleWeb::StatusCode::client_error_bad_request);
      response->close_connection_after_response = true;
      return;
    }
    auto app_image = proc::proc.get_app_image((int) util::from_view(get_arg(args, "appid")));

    std::ifstream in(app_image, std::ios::binary);
    // §REVIEW-1215 SV-R005：封面檔開不起來時 Response::write(istream) 會送出 200＋Content-Length: -1（不合法的回應）；改回 404
    if (!in.is_open()) {
      response->write(SimpleWeb::StatusCode::client_error_not_found);
      response->close_connection_after_response = true;
      return;
    }
    SimpleWeb::CaseInsensitiveMultimap headers;

    // VipleStream H Phase 2: Steam-imported apps use the Steam library
    // cache header.jpg as their cover art (Steam ships them as JPEG,
    // never PNG).  Pick the Content-Type by extension so Moonlight's
    // image decoder doesn't reject the JPEG payload as a malformed PNG.
    // Manual apps still typically point at .png files and keep the
    // upstream behaviour.
    // §STEAM-ART：依檔頭判斷，不看副檔名（Steam 會把 PNG 存成 .jpg）。
    std::string ct = "image/png";
    if (!app_image.empty() && proc::check_valid_jpeg(app_image)) {
      ct = "image/jpeg";
    }
    headers.emplace("Content-Type", ct);
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    response->close_connection_after_response = true;
  }

  // ── VipleStream H.4: Steam profile / account switch endpoints ────────────
  //
  // All endpoints live behind the standard Sunshine HTTPS server (paired
  // cert auth).  The underlying Steam scanner is Windows-only (#ifdef
  // _WIN32 guard in steam_scanner.h), so on non-Windows builds the
  // endpoints respond with 503-equivalent.
  //
  // /steamprofiles         GET → ptree XML of profiles + current user.
  //                              Profiles list comes from the in-memory
  //                              steam_scanner cache (5 min TTL); the
  //                              `current_user` field is read fresh from
  //                              HKEY_USERS on every call so the client
  //                              dropdown reflects the actually-active
  //                              account.
  //
  // /steamswitch?account=X GET → KICKS OFF an async switch task and
  //                              returns 202 + task_id immediately.  The
  //                              actual shutdown/login work happens on a
  //                              detached worker thread so the HTTPS
  //                              worker thread is freed in <100 ms — this
  //                              is what stops /serverinfo (and any other
  //                              endpoint) from being starved during the
  //                              ~9 s Steam restart, which v1.2.118 saw
  //                              cause spurious "host disconnected" UI.
  //
  // /steamswitch/status?id=X GET → returns current state of a task: state
  //                              ("starting" / "shutting_down" /
  //                              "logging_in" / "done" / "error" /
  //                              "already_active"), message, error,
  //                              current_user_after, http_status, and
  //                              elapsed_ms.  Client polls this every
  //                              ~1 s until state is in a terminal value.

#ifdef _WIN32
  // Async-switch task registry. One task per /steamswitch invocation;
  // the entry stays in the map until 60 s after it reaches a terminal
  // state, so a slow client poll can still observe the result.
  struct SteamSwitchTask {
    std::string id;
    // Live state. Read/write under `mu`.
    std::string state;          // starting | shutting_down | logging_in | done | error | already_active
    std::string message;        // human-readable progress text
    std::string error;          // populated when state == error
    int         http_status;    // final logical HTTP status (200 / 4xx / 5xx)

    // Inputs — set once at task creation, never mutated by worker.
    std::string steam_exe;
    std::string steam_root;
    std::string target_account;
    std::string target_steam_id3;
    std::string target_persona_name;

    // Output — set when state transitions to done.
    std::string current_user_after;

    std::chrono::steady_clock::time_point started_at;
    std::chrono::steady_clock::time_point finished_at;  // 0 if still running
    bool detected_login_ui_stuck = false;

    mutable std::mutex mu;
  };

  static std::mutex                                          g_switch_tasks_mu;
  static std::map<std::string, std::shared_ptr<SteamSwitchTask>> g_switch_tasks;

  // Drop tasks that finished more than `keep` seconds ago. Called
  // opportunistically on every /steamswitch and /steamswitch/status
  // entry — no dedicated GC thread needed for the volumes we expect.
  inline void gc_steam_switch_tasks(std::chrono::seconds keep = std::chrono::seconds{60}) {
    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk{g_switch_tasks_mu};
    for (auto it = g_switch_tasks.begin(); it != g_switch_tasks.end();) {
      auto &t = *it->second;
      bool expired = false;
      {
        // §REVIEW-1111：鎖只包到讀完為止。原本整個迴圈本體都鎖著，erase 若剛好釋放最後一個參考，
        // 任務會在自己的 mutex 還鎖著時被解構。
        std::lock_guard<std::mutex> tlk{t.mu};
        expired = t.finished_at != std::chrono::steady_clock::time_point{} && (now - t.finished_at) > keep;
      }
      if (expired) {
        it = g_switch_tasks.erase(it);
      } else {
        ++it;
      }
    }
  }

  inline std::string steam_switch_state_terminal(const std::string &s) {
    return (s == "done" || s == "error" || s == "already_active") ? s : "";
  }

  // Walk Toolhelp32 process snapshot counting alive steam.exe /
  // steamwebhelper.exe.  Returns -1 on snapshot failure.
  inline int count_steam_processes() {
    int n = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    PROCESSENTRY32W pe {sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
      do {
        std::wstring exe {pe.szExeFile};
        if (exe == L"steam.exe" || exe == L"steamwebhelper.exe") ++n;
      } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return n;
  }

  inline int kill_steam_processes() {
    int killed = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    PROCESSENTRY32W pe {sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
      do {
        std::wstring exe {pe.szExeFile};
        if (exe == L"steam.exe" || exe == L"steamwebhelper.exe") {
          HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
          if (h) {
            if (TerminateProcess(h, 1)) ++killed;
            CloseHandle(h);
          }
        }
      } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
  }

  inline bool spawn_steam_command(const std::string &steam_root, const std::string &cmdline) {
    std::error_code ec;
    boost::filesystem::path wd {steam_root};
    boost::process::v1::environment env = boost::this_process::environment();
    auto child = platf::run_command(/*elevated*/ false, /*interactive*/ true,
                                    cmdline, wd, env, nullptr, ec, nullptr);
    if (ec) {
      // §REVIEW-1224 S4-3：指令列帶著要登入的帳號，只留程式名稱
      BOOST_LOG(warning) << "[steam-switch] run_command(" << loggable::command(cmdline)
                         << ") failed: " << utf_utils::errmsg(ec);
      return false;
    }
    child.detach();
    return true;
  }

  // Worker body — runs on a detached std::thread spawned by
  // /steamswitch.  Writes progress to `task` under `task->mu` so the
  // /steamswitch/status handler sees consistent snapshots.
  // §REVIEW-1224 S4-3：log 不寫登入帳號、暱稱與 SteamID；要對照時用 task 編號與「是不是目標帳號」。
  // `task->message` 是 client 畫面上的文字，照舊帶帳號，所以 set_state 的 log 文字可以另外給。
  inline void run_steam_switch_worker(std::shared_ptr<SteamSwitchTask> task) {
    auto set_state = [&](const std::string &state, const std::string &msg, const char *log_msg = nullptr) {
      std::lock_guard<std::mutex> lk{task->mu};
      task->state   = state;
      task->message = msg;
      BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                         << " state=" << state << " msg=" << (log_msg ? log_msg : msg.c_str());
    };
    auto set_terminal = [&](const std::string &state, int http_status,
                            const std::string &msg, const std::string &err) {
      std::lock_guard<std::mutex> lk{task->mu};
      task->state       = state;
      task->message     = msg;
      task->error       = err;
      task->http_status = http_status;
      task->finished_at = std::chrono::steady_clock::now();
      BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                         << " TERMINAL state=" << state
                         << " http=" << http_status
                         << " msg=" << msg
                         << (err.empty() ? "" : (" err=" + err));
    };

    // 1. Graceful -shutdown attempt FIRST (lets Steam flush cloud sync,
    //    friend-list goodbye, etc).  We always attempt this regardless
    //    of an upstream `steam_running` check because the cache might
    //    be stale by the time we land here.
    bool any_steam = (count_steam_processes() > 0);
    if (any_steam) {
      set_state("shutting_down", "Asking Steam to shut down…");
      spawn_steam_command(task->steam_root, "\"" + task->steam_exe + "\" -shutdown");
      auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
      while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (count_steam_processes() == 0) break;
      }
      int still = count_steam_processes();
      BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                         << " graceful shutdown done; remaining steam processes=" << still;
      // 2. Force-kill stragglers so the upcoming -login starts a fresh
      //    Steam process instead of being intercepted by a Steam still
      //    stuck at the login UI (which silently no-ops).
      if (still > 0) {
        set_state("shutting_down", "Force-closing stuck Steam processes…");
        int killed = kill_steam_processes();
        BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                           << " force-killed " << killed << " straggler steam processes";
        std::this_thread::sleep_for(std::chrono::seconds(2));
      }
    }

    // 3. -login <account_name>
    set_state("logging_in", "Logging in as " + task->target_account + "…", "Logging in to the target account");
    if (!spawn_steam_command(task->steam_root,
                             "\"" + task->steam_exe + "\" -login " + task->target_account)) {
      set_terminal("error", 500, "Failed to spawn steam.exe -login",
                   "spawn failed; check host steam install");
      return;
    }

    // 4. Poll ActiveUser until it matches target.  90 s ceiling — first
    //    login of a session can take 45-60 s on a workstation-class box
    //    (Steam self-update + friend-list sync + shader pre-warm).
    auto deadline   = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    auto next_log   = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto login_start = std::chrono::steady_clock::now();
    std::string last_seen;
    // 走到要印的地方時 cur 一定不是目標（是目標就已經返回）
    const auto signed_in_as = [](const std::string &cur) {
      return cur.empty() || cur == "0" ? "none" : "another account";
    };
    while (std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(750));
      auto now = std::chrono::steady_clock::now();
      auto cur = viple::steam::read_active_user_id3();

      // Diagnostic: Steam process up but ActiveUser stuck at 0 for >20 s
      // → almost certainly waiting for 2FA / manual Sign-In click.
      {
        std::lock_guard<std::mutex> lk{task->mu};
        if (!task->detected_login_ui_stuck && cur.empty()
            && (now - login_start) > std::chrono::seconds(20)
            && count_steam_processes() > 0) {
          task->detected_login_ui_stuck = true;
          BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                             << " login UI stuck (Steam Guard 2FA / manual Sign-In suspected)";
        }
      }

      if (cur == task->target_steam_id3) {
        // Don't invalidate scan cache here — /steamprofiles overrides
        // current_user with a fresh registry read (see steamprofiles<T>),
        // and the rest of the cached scan (profiles list, apps list) is
        // still valid after a profile switch.  Skipping the invalidation
        // means the post-switch /steamprofiles call returns instantly
        // from cache instead of triggering a full filesystem re-scan.
        std::lock_guard<std::mutex> lk{task->mu};
        task->state              = "done";
        task->message            = "Switch complete";
        task->http_status        = 200;
        task->current_user_after = task->target_steam_id3;
        task->finished_at        = std::chrono::steady_clock::now();
        BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                           << " SUCCESS signed in to the target account";
        return;
      }

      if (cur != last_seen) {
        BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                           << " active account changed: " << signed_in_as(cur);
        last_seen = cur;
      }
      if (now > next_log) {
        BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                           << " still waiting for login… active account: " << signed_in_as(cur);
        next_log = now + std::chrono::seconds(5);
      }
    }

    // Timeout.  Distinguish 2FA-stuck from generic timeout for a useful
    // error message in the client.
    bool stuck;
    {
      std::lock_guard<std::mutex> lk{task->mu};
      stuck = task->detected_login_ui_stuck;
    }
    if (stuck) {
      set_terminal("error", 504,
                   "Steam needs human interaction on the host (2FA / manual Sign-In)",
                   "Steam is showing its login window on the host (Steam Guard 2FA "
                   "code, manual Sign-In, or device-trust prompt) and needs human "
                   "interaction. Sign in once on the host, then retry switching.");
    } else {
      set_terminal("error", 504,
                   "Steam did not finish logging in within 90 s",
                   "Steam did not finish logging in within 90 s. The host's Steam "
                   "UI may need a manual Sign-In or 2FA code, or the previous "
                   "session is still unwinding. Check the host's Steam UI.");
    }
    // Failed switches DO invalidate cache so the next /steamprofiles
    // surfaces whatever partial state Steam ended up in (not the
    // pre-switch snapshot).
    viple::steam::invalidate_cache();
  }

  // Serialize a task into a ptree under `root.`. Caller must hold
  // task->mu (or have taken a snapshot first).
  inline void serialize_steam_switch_task(const SteamSwitchTask &task, pt::ptree &tree) {
    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.task_id",            task.id);
    tree.put("root.state",              task.state);
    tree.put("root.message",            task.message);
    tree.put("root.error",              task.error);
    tree.put("root.http_status",        task.http_status);
    tree.put("root.account_name",       task.target_account);
    tree.put("root.persona_name",       task.target_persona_name);
    tree.put("root.target_steam_id3",   task.target_steam_id3);
    tree.put("root.current_user_after", task.current_user_after);
    auto now = std::chrono::steady_clock::now();
    auto ms_since = [&](const std::chrono::steady_clock::time_point &tp) -> int64_t {
      if (tp == std::chrono::steady_clock::time_point{}) return -1;
      return std::chrono::duration_cast<std::chrono::milliseconds>(now - tp).count();
    };
    tree.put("root.elapsed_ms",  ms_since(task.started_at));
    tree.put("root.finished_ms", ms_since(task.finished_at));
  }
#endif  // _WIN32

  // §STEAM-SWITCH-ACL（2026-11-12）：閒置時誰可以切換 host 的 Steam 帳號（conf 的 steam_switch）。
  // 回傳空字串＝可以；否則是拒絕的原因。
  inline std::string steam_switch_denied_by_config(const std::string &caller_uuid) {
    if (config::nvhttp.steam_switch == "disabled") {
      return "Steam account switching is disabled on this host (steam_switch = disabled)";
    }
    if (config::nvhttp.steam_switch == "admin" && !is_admin_device(caller_uuid)) {
      return "Only devices marked Admin on the host may switch the Steam account (steam_switch = admin)";
    }
    return {};
  }

  template <class T>
  void steamprofiles(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
                     std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);
    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

#ifdef _WIN32
    // §STEAM-SWITCH-ACL：這台裝置依 steam_switch 設定不能切換帳號時，連清單也不給（client 收到非 200 就把選單藏起來）
    if (const auto denied = steam_switch_denied_by_config(caller_uuid_for(request)); !denied.empty()) {
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", denied);
      return;
    }

    auto scan = viple::steam::scan_cached();
    if (!scan) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Steam not installed on host");
      return;
    }

    // v1.2.118: bypass scan_cached's 5-min TTL for `current_user`. The
    // scanner's read_current_user_id3 was fixed to walk HKEY_USERS in
    // the same release (root cause: HKCU was the wrong hive — Sunshine
    // is spawned without LoadUserProfile), so scan->current_user is
    // now also correct. The fresh read here is defence-in-depth for
    // sub-TTL races (e.g. user switches Steam manually on the host
    // without going through /steamswitch — cache wouldn't get
    // invalidated until the next 5-min refresh).
    std::string fresh_current = viple::steam::read_active_user_id3();
    const std::string &current_user_out = !fresh_current.empty()
        ? fresh_current
        : scan->current_user;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.steam_running", scan->steam_running ? 1 : 0);
    tree.put("root.current_user", current_user_out);
    auto &profiles = tree.add_child("root.profiles", pt::ptree {});
    for (const auto &p : scan->profiles) {
      pt::ptree node;
      node.put("steam_id3", p.steam_id3);
      node.put("steam_id64", p.steam_id64);
      node.put("account_name", p.account_name);
      node.put("persona_name", p.persona_name);
      node.put("remember_password", p.remember_password ? 1 : 0);
      node.put("switchable", p.switchable ? 1 : 0);
      node.put("most_recent", p.most_recent ? 1 : 0);
      node.put("last_login", p.last_login);
      profiles.push_back({"profile", std::move(node)});
    }
#else
    tree.put("root.<xmlattr>.status_code", 503);
    tree.put("root.<xmlattr>.status_message", "Steam profile API is Windows-only");
#endif
  }

  // v1.2.119: /steamswitch is now async — this handler validates +
  // creates a SteamSwitchTask, spawns a detached worker thread, and
  // returns 202 with the task id within milliseconds.  Previous
  // versions blocked the only HTTPS worker thread for ~9 s while
  // polling for Steam login, which starved /serverinfo and made the
  // client UI flash a spurious "host disconnected".
  template <class T>
  void steamswitch(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
                   std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);
    BOOST_LOG(warning) << "[steam-switch] handler entered, query=" << request->path;
    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

#ifdef _WIN32
    gc_steam_switch_tasks();

    // §STEAM-SWITCH-ACL（2026-11-12）：原本任何已配對裝置都能切換——切換會關掉 Steam，等於把別人正在玩的遊戲踢掉。
    // 第一層（固定）：比照 /cancel 的 session 擁有權；第二層：steam_switch 設定（閒置時誰可以切）。
    {
      const auto caller_uuid = caller_uuid_for(request);
      const bool caller_admin = is_admin_device(caller_uuid);
      auto deny = [&](int code, const std::string &why) {
        BOOST_LOG(warning) << "[VIPLE-STEAM-ACL] /steamswitch denied caller="sv
                           << (caller_uuid.empty() ? "<unknown>"s : caller_uuid) << " admin="sv << caller_admin << ": "sv << why;
        tree.put("root.<xmlattr>.status_code", code);
        tree.put("root.<xmlattr>.status_message", why);
      };
      if (const auto denied = steam_switch_denied_by_config(caller_uuid); !denied.empty()) {
        deny(403, denied);
        return;
      }
      // 別的裝置的 VR session 進行中（或已預約）：admin 也不行，和 /launch 一致
      if (::vr::busy_for(caller_uuid)) {
        deny(403, "Another device's VR session is active on this host");
        return;
      }
      if (proc::proc.running() > 0) {
        const auto owner_uuid = proc::proc.running_owner_uuid();
        const bool same_caller = !caller_uuid.empty() && caller_uuid == owner_uuid;
        if (!owner_uuid.empty() && !same_caller && !caller_admin) {
          const auto owner_name = proc::proc.running_owner_name();
          deny(403, "An app started by " + (owner_name.empty() ? "another device"s : owner_name) +
                      " is running; only that device or an Admin device can switch the Steam account now");
          return;
        }
      }
      // 已經有一個切換在跑：不開第二個（兩條 worker 會同時關、開 Steam）
      bool in_progress = false;
      {
        std::lock_guard<std::mutex> lk {g_switch_tasks_mu};
        for (const auto &[id, t] : g_switch_tasks) {
          std::lock_guard<std::mutex> tlk {t->mu};
          if (t->finished_at == std::chrono::steady_clock::time_point {}) {
            in_progress = true;
            break;
          }
        }
      }
      if (in_progress) {
        deny(409, "A Steam account switch is already in progress");
        return;
      }
    }

    auto args = request->parse_query_string();
    auto it = args.find("account"s);
    if (it == std::end(args) || it->second.empty()) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing 'account' query parameter");
      return;
    }
    const std::string target_account = it->second;

    auto scan = viple::steam::scan_cached();
    if (!scan) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "Steam not installed on host");
      return;
    }

    const viple::steam::Profile *target = nullptr;
    for (const auto &p : scan->profiles) {
      if (p.account_name == target_account) { target = &p; break; }
    }
    if (!target) {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "Account not found in Steam profiles");
      return;
    }
    if (!target->remember_password) {
      tree.put("root.<xmlattr>.status_code", 409);
      tree.put("root.<xmlattr>.status_message",
               "Account has no saved credentials (remember_password=0); "
               "log in manually on the host once first.");
      return;
    }

    // Build the task even for the already-active short-circuit so the
    // client uses the same response shape for both paths.
    auto task = std::make_shared<SteamSwitchTask>();
    task->id                  = "sw_" + uuid_util::uuid_t::generate().string();
    task->steam_root          = scan->steam_root;
    task->steam_exe           = scan->steam_root + "\\steam.exe";
    task->target_account      = target_account;
    task->target_steam_id3    = target->steam_id3;
    task->target_persona_name = target->persona_name;
    task->started_at          = std::chrono::steady_clock::now();
    task->state               = "starting";
    task->message             = "Validating switch request…";
    task->http_status         = 0;

    // No-op if already on this account.  Read fresh — see steamprofiles<T>
    // for why scan->current_user can be wrong here.  The cached value
    // would force a pointless 30-90 s shutdown/login round-trip.
    std::string fresh_current = viple::steam::read_active_user_id3();
    if (fresh_current == target->steam_id3) {
      task->state              = "already_active";
      task->message            = "Already on " + target->persona_name;
      task->current_user_after = fresh_current;
      task->http_status        = 200;
      task->finished_at        = std::chrono::steady_clock::now();
      {
        std::lock_guard<std::mutex> lk{g_switch_tasks_mu};
        g_switch_tasks[task->id] = task;
      }
      tree.put("root.<xmlattr>.status_code", 202);
      serialize_steam_switch_task(*task, tree);
      return;
    }

    if (!std::filesystem::exists(task->steam_exe)) {
      tree.put("root.<xmlattr>.status_code", 500);
      tree.put("root.<xmlattr>.status_message",
               "steam.exe not found at " + task->steam_exe);
      return;
    }

    BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                       << " start; the target is not the active account"
                       << (fresh_current.empty() || fresh_current == "0" ? " (nobody is signed in)" : "");

    {
      std::lock_guard<std::mutex> lk{g_switch_tasks_mu};
      g_switch_tasks[task->id] = task;
    }

    // Detach worker.  shared_ptr capture keeps the task alive past the
    // handler's stack frame; the registry holds the second strong ref
    // so /steamswitch/status can find it.
    std::thread([task]() {
      try {
        run_steam_switch_worker(task);
      } catch (const std::exception &e) {
        const auto what = utf_utils::acp_to_utf8(e.what());
        std::lock_guard<std::mutex> lk{task->mu};
        task->state       = "error";
        task->error       = std::string{"worker exception: "} + what;
        task->message     = "Internal error";
        task->http_status = 500;
        task->finished_at = std::chrono::steady_clock::now();
        BOOST_LOG(warning) << "[steam-switch] task=" << task->id
                           << " worker threw: " << what;
      } catch (...) {
        std::lock_guard<std::mutex> lk{task->mu};
        task->state       = "error";
        task->error       = "worker threw unknown exception";
        task->message     = "Internal error";
        task->http_status = 500;
        task->finished_at = std::chrono::steady_clock::now();
      }
    }).detach();

    tree.put("root.<xmlattr>.status_code", 202);
    {
      std::lock_guard<std::mutex> lk{task->mu};
      serialize_steam_switch_task(*task, tree);
    }
#else
    tree.put("root.<xmlattr>.status_code", 503);
    tree.put("root.<xmlattr>.status_message", "Steam switch is Windows-only");
#endif
  }

  // /steamswitch/status?id=<task_id>  GET
  // Returns the current state of an in-flight or recently-finished
  // steam-switch task. Client polls every ~1 s until state is in a
  // terminal value (done | error | already_active).
  template <class T>
  void steamswitch_status(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response,
                          std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);
    pt::ptree tree;
    auto fg = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

#ifdef _WIN32
    gc_steam_switch_tasks();

    auto args = request->parse_query_string();
    auto it = args.find("id"s);
    if (it == std::end(args) || it->second.empty()) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing 'id' query parameter");
      return;
    }
    std::shared_ptr<SteamSwitchTask> task;
    {
      std::lock_guard<std::mutex> lk{g_switch_tasks_mu};
      auto found = g_switch_tasks.find(it->second);
      if (found != g_switch_tasks.end()) task = found->second;
    }
    if (!task) {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message",
               "Task id unknown (already GC'd, or never existed)");
      return;
    }
    std::lock_guard<std::mutex> lk{task->mu};
    serialize_steam_switch_task(*task, tree);
#else
    tree.put("root.<xmlattr>.status_code", 503);
    tree.put("root.<xmlattr>.status_message", "Steam switch is Windows-only");
#endif
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  // ── VipleStream §N — In-stream 雙向檔案傳輸 endpoints ────────────────────
  //
  // 全部走既有 https_server，cert 驗證 + caller_uuid 識別。任一 endpoint 進入
  // 都先 gate「stream is active」（proc::proc.running() > 0），沒 stream 就拒
  // 409，避免閒置時被慢慢探測。
  //
  // 路徑表（全為 HTTPS、需 paired cert）：
  //   GET  /transfer/poll                 client 長輪詢拿命令（非阻塞、空就 204）
  //   POST /transfer/result               client 回傳 final ack／progress／picking
  //   GET  /transfer/blob?token=…         server→client：client 拉檔
  //   POST /transfer/blob?token=…         client→server：client 推檔
  //        §XFER-PICK：pick_upload 建的 transfer 還要帶 &filename=<檔名>&size=<位元組>，server 才決定落地檔名
  //   GET  /transfer/progress?token=…     兩端拿即時進度（給 toast / web UI）
  //   POST /transfer/chunk?token=…&offset=…[&filename=…&size=…]   §XFER-CHUNK：client→server 分段上傳的一段
  //   POST /transfer/chunk/finish?token=…&size=…                  §XFER-CHUNK：全部送完，核對長度後改名成目的檔
  //        （協定在 xfer_chunk.h；只有 pick_upload 命令帶 chunk_size 時 client 才走這兩個）
  //
  // Token 是 v4-style 36-byte UUID，由 manager 統一發；不暴露給未認證對端。

  namespace {
    bool xfer_gate_stream(resp_https_t resp) {
      if (proc::proc.running() <= 0) {
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "application/json");
        resp->write(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"no_active_stream"})", headers);
        return false;
      }
      return true;
    }

    std::string xfer_caller(req_https_t request) {
      return caller_uuid_for(request);
    }

    // poll 的 log 取樣用的 key：來源位址（ENTER 那一行在還不知道是哪台 client 時就要印，拿不到 uuid）。
    // 拿不到位址就全部歸成同一組；不可以往外丟例外（這一行在 handler 的 try 之外）。
    std::string xfer_poll_sample_key(const req_https_t &request) {
      try {
        if (request) {
          return net::addr_to_normalized_string(request->remote_endpoint().address());
        }
      } catch (...) {
      }
      return {};
    }

    // §REVIEW-1215 R005：client 送來的 kind／token 進 log 前先過濾控制字元（避免偽造 log 行），token 另只留前 8 碼。
    std::string xfer_log_escape(std::string_view v, std::size_t max_len = 64) {
      const auto n = std::min(v.size(), max_len);
      std::string out;
      out.reserve(n + 3);
      for (std::size_t i = 0; i < n; ++i) {
        const auto u = static_cast<unsigned char>(v[i]);
        if (u < 0x20 || u == 0x7f) {
          static constexpr char hex[] = "0123456789abcdef";
          out += "\\x";
          out += hex[u >> 4];
          out += hex[u & 0xf];
        } else {
          out += static_cast<char>(u);
        }
      }
      if (v.size() > max_len) {
        out += "...";
      }
      return out;
    }

    std::string xfer_log_token(const std::string &token) {
      if (token.size() <= 8) {
        return xfer_log_escape(token, 8);
      }
      return xfer_log_escape(std::string_view(token).substr(0, 8), 8) + "...";
    }

    std::string xfer_log_kind(std::string_view kind) {
      if (kind == "picking" || kind == "progress" || kind == "done" || kind == "failed" || kind == "canceled") {
        return std::string(kind);
      }
      return xfer_log_escape(kind, 64);
    }

    constexpr std::size_t k_xfer_blob_chunk = 256 * 1024;

    // §REVIEW-1215 R005：Response::write(istream&) 會把整個檔案複製進 streambuf 才送出（大檔 OOM）。
    // 改成每次只讀固定大小的一段，送完由 send() 的完成回呼讀下一段；同時只保留一個 chunk 的記憶體。
    struct xfer_blob_send_t {
      resp_https_t response;
      std::shared_ptr<std::ifstream> in;
      SimpleWeb::CaseInsensitiveMultimap headers;
      std::string token;
      std::uint64_t sent = 0;
      std::vector<char> buf;
      bool header_sent = false;
      bool finished = false;
    };

    void xfer_blob_send_next(const std::shared_ptr<xfer_blob_send_t> &st) {
      if (!st || !st->response || st->finished) {
        return;
      }
      std::streamsize n = 0;
      if (st->in->good()) {
        st->in->read(st->buf.data(), static_cast<std::streamsize>(k_xfer_blob_chunk));
        n = st->in->gcount();
      }
      if (n <= 0) {
        if (!st->header_sent) {
          // 0 位元組的檔：還是要送出狀態行與表頭
          st->header_sent = true;
          st->response->write(SimpleWeb::StatusCode::success_ok, std::string_view {}, st->headers);
          st->response->send([st](const SimpleWeb::error_code &) {
            st->finished = true;
            st->response.reset();
            st->in.reset();
          });
        } else {
          // 上一段已經送完，沒有下一段了；放掉 response 讓框架收尾並關閉連線
          st->finished = true;
          st->response.reset();
          st->in.reset();
        }
        return;
      }
      if (!st->header_sent) {
        st->header_sent = true;
        st->response->write(SimpleWeb::StatusCode::success_ok,
                            std::string_view {st->buf.data(), static_cast<std::size_t>(n)},
                            st->headers);
      } else {
        st->response->write(st->buf.data(), n);
      }
      st->sent += static_cast<std::uint64_t>(n);
      st->response->send([st](const SimpleWeb::error_code &ec) {
        if (ec) {
          st->finished = true;
          st->response.reset();
          st->in.reset();
          return;
        }
        xfer_blob_send_next(st);
      });
    }
  }  // namespace

  void xfer_poll(resp_https_t response, req_https_t request) {
    // §N.5.bug diagnostic (2026-05-14) — Scenario B identified: TLS handshake
    // 過 (verify_callback OK + uuid set) 但 client 收 TLSV1_ALERT_INTERNAL_ERROR
    // 在 application 層送回.  此 try/catch + entry/exit log 看 handler 是否
    // invoke (ENTER fire?) + 是否 throw (EXCEPTION fire?) + write 是否完成
    // (EXIT fire?).  Spam ~2s 一次但 retest window 短 (1-2 min) 可接受，找完
    // root cause 後升回 debug 級.
    void *ssl_ptr = request ? (void *)request->native_handle() : nullptr;
    // §PERF-1113-R2（A12）：照上面說的降回 debug——每次輪詢兩行，串流中每台 client 每小時約 0.6 MB。
    // 每個來源位址第一次與之後每 10 分鐘留一組 info（ENTER＋EXIT），「handler 有進來、有寫完」的證據還在；
    // 要逐次看就把 min_log_level 調成 debug。401、200_cmd、EXCEPTION 照舊。
    const bool poll_sampled = xfer_poll_sample_gate.should_log(xfer_poll_sample_key(request));
    BOOST_LOG(poll_sampled ? info : debug) << "[VIPLE-XFER] poll ENTER ssl="sv << ssl_ptr;
    try {
      if (!xfer_gate_stream(response)) {
        BOOST_LOG(poll_sampled ? info : debug) << "[VIPLE-XFER] poll EXIT gate_blocked ssl="sv << ssl_ptr;
        return;
      }
      auto uuid = xfer_caller(request);
      if (uuid.empty()) {
        response->write(SimpleWeb::StatusCode::client_error_unauthorized,
                        R"({"error":"unidentified_client"})");
        BOOST_LOG(info) << "[VIPLE-XFER] poll EXIT 401_unidentified ssl="sv << ssl_ptr;
        return;
      }
      // §XFER-CHUNK：client 輪詢順便收掉閒置太久的分段上傳（client 不送了，暫存檔不可以一直留著）
      file_transfer::manager::instance().sweep_chunk_idle();
      // 非阻塞 poll，client 自己每 2s 拉一次。
      auto cmd = file_transfer::manager::instance().poll(uuid, std::chrono::milliseconds(0));
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      if (!cmd) {
        response->write(SimpleWeb::StatusCode::success_no_content, std::string {}, headers);
        BOOST_LOG(poll_sampled ? info : debug) << "[VIPLE-XFER] poll EXIT 204_no_cmd ssl="sv << ssl_ptr;
        return;
      }
      const char *type_str = "unknown";
      switch (cmd->type) {
        case file_transfer::command_type::download_to_client: type_str = "download_to_client"; break;
        case file_transfer::command_type::pick_upload: type_str = "pick_upload"; break;  // §XFER-PICK
        case file_transfer::command_type::cancel: type_str = "cancel"; break;
      }
      nlohmann::json out;
      out["type"] = type_str;
      out["token"] = cmd->token;
      out["filename"] = cmd->filename;
      out["size"] = cmd->size;
      if (cmd->chunk_size > 0) {
        // §XFER-CHUNK：能力宣告。舊 client 不認得這個欄位，照舊整檔 POST /transfer/blob；新 client 看到才分段
        out["chunk_size"] = cmd->chunk_size;
      }
      response->write(SimpleWeb::StatusCode::success_ok, out.dump(), headers);
      BOOST_LOG(info) << "[VIPLE-XFER] poll EXIT 200_cmd=" << type_str
                      << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] poll EXCEPTION ssl="sv << ssl_ptr
                         << " what="sv << e.what();
      throw;  // let SimpleWeb framework handle
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] poll EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  void xfer_result(resp_https_t response, req_https_t request) {
    // §N.5.bug Scenario A diagnostic (v1.4.42) — wrap whole body in
    // try/catch so any std::exception in handler propagates to a
    // structured WARN log line. v1.4.35 [VIPLE-VERIFY] proved TLS handshake
    // succeeds; if alert fires here the WARN line will tell us why.
    void *ssl_ptr = request ? (void *)request->native_handle() : nullptr;
    BOOST_LOG(info) << "[VIPLE-XFER] result ENTER ssl="sv << ssl_ptr;
    try {
      if (!xfer_gate_stream(response)) {
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT gate_blocked ssl="sv << ssl_ptr;
        return;
      }
      auto uuid = xfer_caller(request);
      if (uuid.empty()) {
        response->write(SimpleWeb::StatusCode::client_error_unauthorized,
                        R"({"error":"unidentified_client"})");
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 401_unidentified ssl="sv << ssl_ptr;
        return;
      }
      std::string body = request->content.string();
      nlohmann::json j;
      try {
        j = nlohmann::json::parse(body);
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "[VIPLE-XFER] /transfer/result bad JSON: " << e.what();
        response->write(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_json"})");
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 400_bad_json ssl="sv << ssl_ptr;
        return;
      }
      auto kind = j.value("kind", "");
      auto token = j.value("token", "");
      // §REVIEW-1215 R005：transfer 記了 client_uuid，但 result 的各種 kind 原本只把 token 交給 manager，
      // 沒有核對呼叫者；token 若被別的已配對裝置知道就能回報進度或把別人的傳輸標成完成／失敗。不符一律 403。
      if (auto owner = file_transfer::manager::instance().get_transfer(token); owner && owner->client_uuid != uuid) {
        response->write(SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})");
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 403_wrong_client kind="sv << xfer_log_kind(kind)
                        << " token="sv << xfer_log_token(token) << " ssl="sv << ssl_ptr;
        return;
      }
      // §XFER-PICK：kind=listing（client 回傳目錄列表）已拿掉——server 不再排 list_dir，舊 client 送來也走下面的 400
      if (kind == "picking") {
        // §XFER-PICK：client 的選檔視窗已開，放寬等待上限（見 manager::ack_picking）
        file_transfer::manager::instance().ack_picking(uuid, token);
        response->write(SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 200_picking token="sv << xfer_log_token(token) << " ssl="sv << ssl_ptr;
        return;
      } else if (kind == "progress") {
        // §REVIEW-1103：client 每 5% 回報一次，原本一律 400 unknown_kind；而且 server→client 方向（blob GET）
        // server 自己看不到進度，Web UI 永遠 0%。to_client 方向採用 client 的數字，另一方向忽略。
        std::uint64_t bytes_done = 0;
        if (j.contains("bytes_done") && j["bytes_done"].is_number()) {
          // §REVIEW-1111：double 超過 uint64 範圍時轉型是未定義行為；先夾在可表示的範圍內
          const double v = j["bytes_done"].get<double>();
          bytes_done = !(v > 0) ? 0 : (v >= 9.0e18 ? static_cast<std::uint64_t>(9000000000000000000ull) : static_cast<std::uint64_t>(v));
        }
        file_transfer::manager::instance().set_client_progress(token, bytes_done);
        response->write(SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
        // §REVIEW-1215 R005：token 只留前 8 碼
        BOOST_LOG(debug) << "[VIPLE-XFER] result EXIT 200_progress token="sv << xfer_log_token(token) << " bytes=" << bytes_done;
        return;
      } else if (kind == "done" || kind == "failed" || kind == "canceled") {
        auto err = j.value("error", "");
        if (kind == "canceled" && err.empty()) {
          err = "canceled";
        }
        file_transfer::manager::instance().finalize(token, kind == "done", err);
        response->write(SimpleWeb::StatusCode::success_ok, R"({"ok":true})");
        // §REVIEW-1215 R005：token 只留前 8 碼，kind 用固定字串
        BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 200_finalize kind="sv << xfer_log_kind(kind)
                        << " token="sv << xfer_log_token(token) << " ssl="sv << ssl_ptr;
        return;
      }
      response->write(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"unknown_kind"})");
      // §REVIEW-1215 R005：kind 是 client 原樣帶來的字串，先轉義控制字元再寫 log
      BOOST_LOG(info) << "[VIPLE-XFER] result EXIT 400_unknown_kind kind="sv << xfer_log_kind(kind)
                      << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] result EXCEPTION ssl="sv << ssl_ptr
                         << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] result EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  /// §REVIEW-1127 web_sec #11：query string 裡的傳輸 token 寫進 info log 時只留前 8 碼。
  std::string mask_xfer_token_query(const std::string &qs) {
    std::string out = qs;
    for (std::size_t pos = 0; (pos = out.find("token=", pos)) != std::string::npos;) {
      if (pos > 0 && out[pos - 1] != '&' && out[pos - 1] != '?') {
        pos += 6;
        continue;
      }
      const std::size_t v = pos + 6;
      std::size_t end = out.find('&', v);
      if (end == std::string::npos) {
        end = out.size();
      }
      if (end - v > 8) {
        out.replace(v + 8, end - v - 8, "...");
      }
      pos = v;
    }
    return out;
  }

  void xfer_blob_get(resp_https_t response, req_https_t request) {
    // §N.5.bug diagnostic (2026-05-14) — narrow: poll OK + 0% notification
    // 出現後 client 端 download failed: SSL library (45ms 後). Server 端
    // verify_callback 對應 blob GET request 完全沒 fire — 推測 handler 從
    // 未 invoke，request 在 SimpleWeb 之前的 TLS / framework 層 reject.
    // 加 ENTER log 確認 handler 是否真的被 invoke.
    void *ssl_ptr = request ? (void *)request->native_handle() : nullptr;
    BOOST_LOG(info) << "[VIPLE-XFER] blob_get ENTER ssl="sv << ssl_ptr
                    << " path="sv << (request ? request->path : std::string {})
                    << " query="sv << (request ? mask_xfer_token_query(request->query_string) : std::string {});  // §REVIEW-1127 web_sec #11
    try {
      if (!xfer_gate_stream(response)) {
        BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT gate_blocked ssl="sv << ssl_ptr;
        return;
      }
      auto args = request->parse_query_string();
      // §REVIEW-1215 R005：沒有 token 參數時 get_arg 會丟例外，沒有 HTTP 回應；改用空字串落到 404
      auto token = get_arg(args, "token", "");
      auto t = file_transfer::manager::instance().get_transfer(token);
      if (!t) {
        response->write(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})");
        BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT 404_unknown_token ssl="sv << ssl_ptr;
        return;
      }
      // §REVIEW-1215 R005：token 是排給特定 client 的，呼叫者不是同一台就不能下載
      if (t->client_uuid != xfer_caller(request)) {
        response->write(SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})");
        BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT 403_wrong_client token="sv << xfer_log_token(token) << " ssl="sv << ssl_ptr;
        return;
      }
      if (t->dir != file_transfer::direction::to_client) {
        response->write(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"wrong_direction"})");
        BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT 400_wrong_dir ssl="sv << ssl_ptr;
        return;
      }
      auto in = std::make_shared<std::ifstream>();
      if (!file_transfer::manager::instance().open_for_send(token, *in)) {
        response->write(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"open_failed"})");
        BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT 404_open_failed ssl="sv << ssl_ptr;
        return;
      }
      auto st = std::make_shared<xfer_blob_send_t>();
      st->response = response;
      st->in = std::move(in);
      st->token = token;
      st->buf.resize(k_xfer_blob_chunk);
      // §REVIEW-1215 R005：Content-Length 依實際開啟檔案的大小（與佇列時的總量可能不同）
      auto actual_size = t->total_bytes;
      st->in->seekg(0, std::ios::end);
      if (const auto pos = st->in->tellg(); pos >= 0) {
        actual_size = static_cast<std::uint64_t>(pos);
      }
      st->in->clear();
      st->in->seekg(0, std::ios::beg);
      st->headers.emplace("Content-Type", "application/octet-stream");
      st->headers.emplace("Content-Length", std::to_string(actual_size));
      st->headers.emplace("X-VipleStream-Token", token);
      st->headers.emplace("X-VipleStream-Filename", t->display_name);
      // §REVIEW-1215 R005：Response::write(istream&) 會整檔緩衝；改成有界分段送出（每段 256 KB）
      response->close_connection_after_response = true;
      xfer_blob_send_next(st);
      // 暫不在此 finalize（送完 client 會發 /transfer/result kind=done）
      BOOST_LOG(info) << "[VIPLE-XFER] blob_get EXIT 200_streamed token="sv << xfer_log_token(token)
                      << " size="sv << actual_size << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] blob_get EXCEPTION ssl="sv << ssl_ptr
                         << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] blob_get EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  /// §XFER-CHUNK：上傳端點回失敗用的內容（狀態碼、JSON 本體、log 標籤）
  struct xfer_fail_t {
    SimpleWeb::StatusCode status;
    std::string body;
    std::string tag;
  };

  /**
   * §XFER-PICK：pick_upload 建的 transfer 第一次收到本體時，依 query 的 filename／size 決定 host 端的目標。
   * /transfer/blob（整檔）與 /transfer/chunk（分段的第一段）共用。成功回 nullopt；需要時已 finalize 失敗。
   * tag_suffix 加在 log 標籤後面，分辨是哪個端點（" (pick)"、" (chunk)"）。
   */
  std::optional<xfer_fail_t> xfer_bind_pick(const std::string &token, const std::string &caller, const args_t &args, const char *tag_suffix) {
    // §XFER-PICK：client 在自己那邊選好檔，目標檔名與大小由 query 帶來；server 只用檔名（不含路徑）、落在 host 的 Downloads
    const auto raw_name = get_arg(args, "filename", "");
    const auto size_str = get_arg(args, "size", "");
    std::uint64_t size = 0;
    if (!xfer_chunk::parse_u64(size_str, size)) {
      file_transfer::manager::instance().finalize(token, false, "bad_size");
      return xfer_fail_t {SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_size"})", std::string("400_bad_size") + tag_suffix};
    }
    const auto bind = file_transfer::manager::instance().bind_pick_target(token, caller, raw_name, size, nullptr);
    switch (bind) {
      case file_transfer::pick_bind_result::ok:
      case file_transfer::pick_bind_result::not_pick:  // 另一條連線剛決定過；呼叫端照一般流程（開檔時會檢查）
        return std::nullopt;
      case file_transfer::pick_bind_result::not_found:
        return xfer_fail_t {SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", std::string("404_unknown_token") + tag_suffix};
      case file_transfer::pick_bind_result::wrong_client:
        return xfer_fail_t {SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})", std::string("403_wrong_client") + tag_suffix};
      case file_transfer::pick_bind_result::not_pending:
        return xfer_fail_t {SimpleWeb::StatusCode::client_error_gone, R"({"error":"canceled"})", std::string("410_not_pending") + tag_suffix};
      case file_transfer::pick_bind_result::bad_filename:
        file_transfer::manager::instance().finalize(token, false, "bad_filename");
        return xfer_fail_t {SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_filename"})", std::string("400_bad_filename") + tag_suffix};
      case file_transfer::pick_bind_result::no_folder:  // §XFER-AS-USER
        file_transfer::manager::instance().finalize(token, false, "no_folder");
        return xfer_fail_t {SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"no_folder"})", std::string("500_no_folder") + tag_suffix};
    }
    return std::nullopt;
  }

  // §REVIEW-1213 H7：/transfer/blob 的上傳本體原本由 Simple-Web-Server 在呼叫 handler 之前整包讀進記憶體
  // （check_content 對這條路徑不設限、HTTPS 伺服器的 max_request_streambuf_size 是 SIZE_MAX），已配對的裝置帶一個
  // 很大的 Content-Length 慢慢送，主機記憶體就被吃光；正常傳一個十幾 GB 的 zip 也一樣。
  // 現在改成串流：表頭一讀完，blob_upload_prepare() 先做原本 handler 開頭的檢查（有沒有串流、token、方向、pick 綁定、
  // 開檔），本體每到一段就交給 blob_upload_write() 寫檔；handler 在本體結束後只做收尾與回應。
  // 記憶體用量固定在一段（64 KB；chunked 時一個 chunk，上限 16 MB）。
  struct blob_upload_t {
    std::string token;
    void *ssl_ptr = nullptr;
    std::optional<file_transfer::transfer_snapshot> t;
    std::ofstream out;
    std::uint64_t total = 0;
    std::uint64_t last_logged_mb = 0;
    std::uint64_t undeclared_cap = 0;
    bool opened = false;
    bool done = false;  // 已經 finalize（成功或失敗）
    // 失敗時要回的內容（prepare 或 write 階段發現的）
    bool failed = false;
    SimpleWeb::StatusCode fail_status = SimpleWeb::StatusCode::client_error_bad_request;
    std::string fail_body;
    std::string fail_tag;

    void fail(SimpleWeb::StatusCode status, std::string body, std::string tag) {
      failed = true;
      fail_status = status;
      fail_body = std::move(body);
      fail_tag = std::move(tag);
    }

    // 收掉寫到一半的檔：關檔、刪檔、標成失敗
    void abort_file(const char *reason) {
      if (opened) {
        out.close();
        if (t) {
          file_transfer::manager::discard_received(*t);  // §XFER-AS-USER：用資料夾主人的身分刪
        }
        opened = false;
      }
      if (!done) {
        file_transfer::manager::instance().finalize(token, false, reason);
        done = true;
      }
    }

    ~blob_upload_t() {
      // 連線中途斷掉（handler 沒有跑）：不留半個檔，也不讓 transfer 一直停在進行中
      if (opened || (!done && failed)) {
        abort_file("aborted");
      }
    }
  };

  std::shared_ptr<blob_upload_t> blob_upload_prepare(const req_https_t &request) {
    auto st = std::make_shared<blob_upload_t>();
    st->ssl_ptr = request ? (void *) request->native_handle() : nullptr;
    if (proc::proc.running() <= 0) {  // 與 xfer_gate_stream 相同的條件
      st->fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"no_active_stream"})", "gate_blocked");
      st->done = true;  // 沒有動到任何 transfer
      return st;
    }
    auto args = request->parse_query_string();
    st->token = get_arg(args, "token", "");
    auto t = file_transfer::manager::instance().get_transfer(st->token);
    if (st->token.empty() || !t) {
      st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", "404_unknown_token");
      st->done = true;
      return st;
    }
    if (t->dir != file_transfer::direction::from_client) {
      st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"wrong_direction"})", "400_wrong_dir");
      st->done = true;
      return st;
    }
    // §REVIEW-1215 R005：上傳同樣先核對 token 所屬的 client，避免別台裝置在 pick 綁定前就觸發 finalize
    if (t->client_uuid != xfer_caller(request)) {
      const char *tag = t->pick_mode ? (t->pick_bound ? "403_wrong_client (pick bound)" : "403_wrong_client (pick)")
                                     : "403_wrong_client";
      st->fail(SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})", tag);
      st->done = true;
      return st;
    }
    if (t->pick_mode && !t->pick_bound) {
      if (auto f = xfer_bind_pick(st->token, xfer_caller(request), args, " (pick)")) {
        st->fail(f->status, std::move(f->body), std::move(f->tag));
        st->done = true;
        return st;
      }
      // 重新取快照：local_path／total_bytes 剛決定
      t = file_transfer::manager::instance().get_transfer(st->token);
      if (!t || !t->pick_bound) {
        st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", "404_unbound (pick)");
        st->done = true;
        return st;
      }
    }
    st->t = t;
    if (!file_transfer::manager::instance().open_for_receive(st->token, st->out)) {
      st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"open_failed"})", "404_open_failed");
      st->done = true;
      return st;
    }
    st->opened = true;
    // §REVIEW-1127 web_sec #12：沒宣告大小（資料夾先壓 zip 再傳，事先不知道大小）時原本沒有上限。
    // 改用目的地磁碟的剩餘空間減 1 GB 當上限；有宣告大小的照舊用宣告值。查不到剩餘空間就維持原本行為。
    if (t->total_bytes == 0) {
      constexpr std::uint64_t k_reserve = 1ULL << 30;
      if (const auto space = file_transfer::manager::receive_space(*t)) {
        // 剩餘不到 2 GB 時改成「最多用掉一半」，小磁碟不至於完全不能傳
        const auto avail = *space;
        st->undeclared_cap = std::max<std::uint64_t>(avail > 2 * k_reserve ? avail - k_reserve : avail / 2, 1);
      }
    }
    return st;
  }

  // 本體的一段。回 false＝停止接收（失敗原因記在 st 裡，handler 會回）
  bool blob_upload_write(blob_upload_t &st, const char *data, std::size_t n) {
    if (st.failed || !st.opened) {
      return false;
    }
    if (n == 0) {
      return true;  // 本體開始前的空段：只用來確認 prepare 有沒有失敗
    }
    // §REVIEW-1103：Web UI／tray 取消後不再寫，刪掉寫一半的檔案
    if (file_transfer::manager::instance().is_canceled(st.token)) {
      st.fail(SimpleWeb::StatusCode::client_error_gone, R"({"error":"canceled"})", "410_canceled");
      st.abort_file("canceled");
      return false;
    }
    // §REVIEW-1111：本體比事先宣告的檔案大小還長就停——原本照單全收，可以把磁碟寫滿
    if ((st.t->total_bytes > 0 && st.total + n > st.t->total_bytes) ||
        (st.undeclared_cap > 0 && st.total + n > st.undeclared_cap)) {  // §REVIEW-1127 web_sec #12
      st.fail(SimpleWeb::StatusCode::client_error_payload_too_large, R"({"error":"too_large"})", "413_too_large");
      st.abort_file("too_large");
      return false;
    }
    st.out.write(data, static_cast<std::streamsize>(n));
    if (!st.out.good()) {
      // §REVIEW-1215 R005：token 只留前 8 碼
      BOOST_LOG(warning) << "[VIPLE-XFER] blob_post write failed mid-stream token="sv << xfer_log_token(st.token)
                         << " bytes_so_far=" << st.total << " ssl="sv << st.ssl_ptr;
      st.fail(SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"write_failed"})", "500_write_failed");
      st.abort_file("write_failed");
      return false;
    }
    file_transfer::manager::instance().report_progress(st.token, static_cast<std::uint64_t>(n));
    st.total += static_cast<std::uint64_t>(n);
    const std::uint64_t mb = st.total >> 20;
    if (mb > st.last_logged_mb) {
      st.last_logged_mb = mb;
      // §REVIEW-1215 R005：token 只留前 8 碼
      BOOST_LOG(debug) << "[VIPLE-XFER] blob_post progress token="sv << xfer_log_token(st.token)
                       << " bytes=" << st.total << " ssl="sv << st.ssl_ptr;
    }
    return true;
  }

  void xfer_blob_post(resp_https_t response, req_https_t request) {
    // §N.5.bug Scenario A diagnostic (v1.4.42) — full ENTER/EXIT/EXCEPTION
    // wrapping mirrors xfer_blob_get/xfer_poll pattern.
    void *ssl_ptr = request ? (void *) request->native_handle() : nullptr;
    BOOST_LOG(info) << "[VIPLE-XFER] blob_post ENTER ssl="sv << ssl_ptr
                    << " path="sv << (request ? request->path : std::string {})
                    << " query="sv << (request ? mask_xfer_token_query(request->query_string) : std::string {})  // §REVIEW-1127 web_sec #11
                    << " streamed="sv << (request && request->content_streamed);
    try {
      // §REVIEW-1213 H7：本體已經在讀的同時寫進檔案（body_sink），這裡拿當時的狀態；
      // 沒走串流（本體是空的）時在這裡做同一套準備，再把記憶體裡的本體寫進去
      std::shared_ptr<blob_upload_t> st = std::static_pointer_cast<blob_upload_t>(request->user_data);
      if (!st) {
        st = blob_upload_prepare(request);
        if (!st->failed) {
          auto &body = request->content;
          std::vector<char> buf(64 * 1024);
          while (body.good()) {
            body.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const auto n = body.gcount();
            if (n <= 0 || !blob_upload_write(*st, buf.data(), static_cast<std::size_t>(n))) {
              break;
            }
          }
        }
      }
      if (st->failed || request->content_aborted) {
        if (!st->failed) {
          st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"aborted"})", "400_aborted");
        }
        st->abort_file(st->fail_tag.c_str());
        response->close_connection_after_response = true;
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "application/json");
        response->write(st->fail_status, st->fail_body, headers);
        BOOST_LOG(info) << "[VIPLE-XFER] blob_post EXIT "sv << st->fail_tag << " bytes="sv << st->total << " ssl="sv << ssl_ptr;
        return;
      }
      st->out.flush();
      st->out.close();
      st->opened = false;
      // §REVIEW-1215 SV-R005：ofstream 有緩衝，最後一段要到 flush／close 才真的寫進磁碟；這裡失敗（磁碟滿、寫入錯誤）
      // 原本沒人看，截短的檔會被標成完成。比照 blob_upload_write 的 500_write_failed 出口：刪檔、標失敗、回 500。
      if (st->out.fail()) {
        file_transfer::manager::discard_received(*st->t);
        file_transfer::manager::instance().finalize(st->token, false, "write_failed");
        st->done = true;
        response->write(SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"write_failed"})");
        BOOST_LOG(warning) << "[VIPLE-XFER] blob_post EXIT 500_write_failed_at_close bytes=" << st->total << " ssl="sv << ssl_ptr;
        return;
      }
      // §REVIEW-1103：寫完才發現已取消（例如最後一個 chunk 期間）→ 不算完成，刪檔
      if (file_transfer::manager::instance().is_canceled(st->token)) {
        file_transfer::manager::discard_received(*st->t);
        file_transfer::manager::instance().finalize(st->token, false, "canceled");
        st->done = true;
        response->write(SimpleWeb::StatusCode::client_error_gone, R"({"error":"canceled"})");
        BOOST_LOG(info) << "[VIPLE-XFER] blob_post EXIT 410_canceled_at_end bytes=" << st->total << " ssl="sv << ssl_ptr;
        return;
      }
      // §REVIEW-1205 U005#2：有宣告大小、收到的卻比較少（連線提早結束、本體是空的）原本照樣標成完成，目的檔
      // 已經被截短，兩端都顯示成功。比宣告多的在寫入時就擋掉了；沒宣告大小（total_bytes＝0）的維持原樣。
      if (st->t->total_bytes > 0 && st->total != st->t->total_bytes) {
        file_transfer::manager::discard_received(*st->t);
        file_transfer::manager::instance().finalize(st->token, false, "short");
        st->done = true;
        response->write(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"short"})");
        BOOST_LOG(warning) << "[VIPLE-XFER] blob_post EXIT 400_short bytes=" << st->total << " declared=" << st->t->total_bytes << " ssl="sv << ssl_ptr;
        return;
      }
      file_transfer::manager::instance().finalize(st->token, true);
      st->done = true;
      // §REVIEW-1215 R005：token 只留前 8 碼
      BOOST_LOG(info) << "[VIPLE-XFER] /transfer/blob POST token="sv << xfer_log_token(st->token)
                      << " received=" << st->total;
      response->write(SimpleWeb::StatusCode::success_ok,
                      nlohmann::json {{"ok", true}, {"bytes", st->total}}.dump());
      BOOST_LOG(info) << "[VIPLE-XFER] blob_post EXIT 200_received bytes=" << st->total
                      << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] blob_post EXCEPTION ssl="sv << ssl_ptr
                         << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] blob_post EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  // ── §XFER-CHUNK：分段上傳（2026-12-18；協定在 xfer_chunk.h）──────────────────────────────
  // 一段＝一個 POST /transfer/chunk。本體跟 /transfer/blob 一樣邊收邊寫（body_sink，記憶體固定在 64 KB 一塊），
  // 寫進 manager 持有的暫存檔串流；連線中途斷掉時已寫入的照算（chunk_end），client 從回應的 next 接著送。
  struct chunk_upload_t {
    std::string token;
    void *ssl_ptr = nullptr;
    std::uint64_t offset = 0;
    std::uint64_t len = 0;
    std::uint64_t written = 0;  ///< 這一段成功寫入的量（給 log 與 written != len 判斷用）
    std::uint64_t next = 0;  ///< 失敗時回給 client 的 server 位置（offset_mismatch）
    std::uint32_t gen = 0;  ///< §XFER-TAKEOVER：這一段的世代
    bool begun = false;  ///< chunk_begin 成功、還沒 chunk_end
    bool first = false;
    bool failed = false;
    /// 失敗但本體照樣收完丟掉（409 offset_mismatch／busy）：連線可以繼續用，client 也一定讀得到回應裡的 next。
    /// 其他失敗提早停止讀本體，回應後關連線（沒讀完的本體不可以被當成下一個請求）
    bool drain = false;
    SimpleWeb::StatusCode fail_status = SimpleWeb::StatusCode::client_error_bad_request;
    std::string fail_body;
    std::string fail_tag;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    void fail(SimpleWeb::StatusCode status, std::string body, std::string tag) {
      failed = true;
      fail_status = status;
      fail_body = std::move(body);
      fail_tag = std::move(tag);
    }

    /// 結束這一段：把 flush 與收尾交給 manager（只在世代相同時動作，只做一次）
    void end(bool stream_ok = true) {
      if (!begun) {
        return;
      }
      begun = false;
      bool ok = stream_ok;
      next = file_transfer::manager::instance().chunk_end(token, gen, stream_ok, &ok);
      if (!ok && !failed) {
        fail(SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"write_failed"})", "500_write_failed");
      }
    }

    ~chunk_upload_t() {
      // 連線中途斷掉（handler 沒有跑）：已寫的照算，暫存檔留著等 client 續傳或閒置逾時
      end();
    }
  };

  std::shared_ptr<chunk_upload_t> chunk_upload_prepare(const req_https_t &request) {
    auto st = std::make_shared<chunk_upload_t>();
    st->ssl_ptr = request ? (void *) request->native_handle() : nullptr;
    if (proc::proc.running() <= 0) {  // 與 xfer_gate_stream 相同的條件
      st->fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"no_active_stream"})", "gate_blocked");
      return st;
    }
    auto &mgr = file_transfer::manager::instance();
    mgr.sweep_chunk_idle();
    auto args = request->parse_query_string();
    st->token = get_arg(args, "token", "");
    if (!xfer_chunk::parse_u64(get_arg(args, "offset", ""), st->offset)) {
      st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_offset"})", "400_bad_offset");
      return st;
    }
    if (auto cl = request->header.find("Content-Length"); cl != request->header.end()) {
      if (!xfer_chunk::parse_u64(cl->second, st->len)) {
        st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_length"})", "400_bad_length");
        return st;
      }
    }
    const auto caller = xfer_caller(request);
    auto t = mgr.get_transfer(st->token);
    if (st->token.empty() || !t) {
      st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", "404_unknown_token");
      return st;
    }
    if (t->client_uuid != caller) {
      st->fail(SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})", "403_wrong_client");
      return st;
    }
    if (t->dir != file_transfer::direction::from_client) {
      st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"wrong_direction"})", "400_wrong_dir");
      return st;
    }
    std::uint64_t cap = 0;
    if (t->pick_mode && !t->pick_bound) {
      // 第一段：決定目標（同 /transfer/blob）。只有 offset 0 可以
      if (st->offset != 0) {
        st->next = 0;
        st->fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"offset_mismatch","next":0})", "409_offset_mismatch (unbound)");
        return st;
      }
      if (auto f = xfer_bind_pick(st->token, caller, args, " (chunk)")) {
        st->fail(f->status, std::move(f->body), std::move(f->tag));
        return st;
      }
      t = mgr.get_transfer(st->token);
      if (!t || !t->pick_bound) {
        st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", "404_unbound (chunk)");
        return st;
      }
    }
    if (!t->chunked) {
      // 第一段才需要：先看磁碟空間。有宣告大小就要求放得下（不放得下現在就說，不必傳到一半才失敗）；
      // 沒宣告大小時同 /transfer/blob（§REVIEW-1127 web_sec #12）用剩餘空間減 1 GB 當上限
      if (const auto space = file_transfer::manager::receive_space(*t)) {
        if (t->total_bytes > 0 && t->total_bytes > *space) {
          BOOST_LOG(warning) << "[VIPLE-XFER] chunk start: not enough disk space token="sv << xfer_log_token(st->token)
                             << " size=" << t->total_bytes << " free=" << *space;
          mgr.finalize(st->token, false, "no_space");
          st->fail(SimpleWeb::StatusCode::server_error_insufficient_storage, R"({"error":"no_space"})", "507_no_space");
          return st;
        }
        if (t->total_bytes == 0) {
          constexpr std::uint64_t k_reserve = 1ULL << 30;
          const auto avail = *space;
          cap = std::max<std::uint64_t>(avail > 2 * k_reserve ? avail - k_reserve : avail / 2, 1);
        }
      }
    }
    auto b = mgr.chunk_begin(st->token, caller, st->offset, st->len, cap);
    st->next = b.next;
    switch (b.status) {
      case file_transfer::chunk_begin_status::ok:
        break;
      case file_transfer::chunk_begin_status::not_found:
        st->fail(SimpleWeb::StatusCode::client_error_not_found, R"({"error":"unknown_token"})", "404_unknown_token");
        return st;
      case file_transfer::chunk_begin_status::wrong_client:
        st->fail(SimpleWeb::StatusCode::client_error_forbidden, R"({"error":"wrong_client"})", "403_wrong_client");
        return st;
      case file_transfer::chunk_begin_status::wrong_mode:
        st->fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"wrong_mode"})", "409_wrong_mode");
        return st;
      case file_transfer::chunk_begin_status::gone:
        st->fail(SimpleWeb::StatusCode::client_error_gone, R"({"error":"canceled"})", "410_gone");
        return st;
      case file_transfer::chunk_begin_status::busy:
        st->fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"busy"})", "409_busy");
        st->drain = true;
        return st;
      case file_transfer::chunk_begin_status::offset_mismatch:
        st->fail(SimpleWeb::StatusCode::client_error_conflict, nlohmann::json {{"error", "offset_mismatch"}, {"next", b.next}}.dump(), "409_offset_mismatch");
        st->drain = true;
        return st;
      case file_transfer::chunk_begin_status::too_large:
        // 超過宣告大小或磁碟上限：這一筆不會成功了，現在就收掉（刪暫存檔），不要等閒置逾時
        mgr.finalize(st->token, false, "too_large");
        st->fail(SimpleWeb::StatusCode::client_error_payload_too_large, R"({"error":"too_large"})", "413_too_large");
        return st;
      case file_transfer::chunk_begin_status::open_failed:
        st->fail(SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"open_failed"})", "500_open_failed");
        return st;
    }
    st->gen = b.gen;
    st->first = b.first;
    st->begun = true;
    return st;
  }

  // 本體的一段。回 false＝停止接收（失敗原因記在 st 裡，handler 會回）
  bool chunk_upload_write(chunk_upload_t &st, const char *data, std::size_t n) {
    if (st.failed || !st.begun) {
      return st.failed && st.drain;  // 409：本體收完丟掉（上限已由 check_content 限在 16 MiB）
    }
    if (n == 0) {
      return true;  // 本體開始前的空段：只用來確認 prepare 有沒有失敗
    }
    if (st.written + n > st.len) {  // Content-Length 已經限定了，這裡只是保險
      st.fail(SimpleWeb::StatusCode::client_error_payload_too_large, R"({"error":"too_large"})", "413_too_large");
      st.end();
      return false;
    }
    switch (file_transfer::manager::instance().chunk_write(st.token, st.gen, data, n)) {
      case file_transfer::chunk_write_status::ok:
        st.written += static_cast<std::uint64_t>(n);
        return true;
      case file_transfer::chunk_write_status::superseded:
        // §XFER-TAKEOVER：已被新連線接手，不可以再呼叫 chunk_end，回應後關連線（drain 維持 false）
        st.fail(SimpleWeb::StatusCode::client_error_conflict, R"({"error":"superseded"})", "409_superseded");
        st.begun = false;
        return false;
      case file_transfer::chunk_write_status::canceled:
        st.fail(SimpleWeb::StatusCode::client_error_gone, R"({"error":"canceled"})", "410_canceled");
        st.end();  // chunk_end 看到已取消會刪暫存檔
        return false;
      case file_transfer::chunk_write_status::write_failed:
        st.fail(SimpleWeb::StatusCode::server_error_internal_server_error, R"({"error":"write_failed"})", "500_write_failed");
        st.end(false);  // stream_ok＝false：整筆失敗、刪暫存檔
        return false;
    }
    return false;
  }

  void xfer_chunk_post(resp_https_t response, req_https_t request) {
    void *ssl_ptr = request ? (void *) request->native_handle() : nullptr;
    try {
      std::shared_ptr<chunk_upload_t> st = std::static_pointer_cast<chunk_upload_t>(request->user_data);
      if (!st) {
        // 本體是空的（零位元組的檔只送一個空的第一段）：沒走 body_sink，在這裡準備
        st = chunk_upload_prepare(request);
        if (!st->failed && st->len > 0) {
          auto &body = request->content;
          std::vector<char> buf(64 * 1024);
          while (body.good()) {
            body.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const auto n = body.gcount();
            if (n <= 0 || !chunk_upload_write(*st, buf.data(), static_cast<std::size_t>(n))) {
              break;
            }
          }
        }
      }
      if (!st->failed && (request->content_aborted || st->written != st->len)) {
        st->fail(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"aborted"})", "400_aborted");
      }
      st->end();
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      if (st->failed) {
        if (!st->drain || request->content_aborted) {
          response->close_connection_after_response = true;  // 本體可能沒讀完，這條連線不可以再讀下一個請求
        }
        response->write(st->fail_status, st->fail_body, headers);
        // offset_mismatch／busy 是續傳的正常路徑，其他失敗才用 info
        BOOST_LOG(st->fail_tag.rfind("409_", 0) == 0 ? debug : info)
          << "[VIPLE-XFER] chunk EXIT "sv << st->fail_tag << " token="sv << xfer_log_token(st->token) << " offset="sv << st->offset
          << " len="sv << st->len << " written="sv << st->written << " next="sv << st->next << " ssl="sv << ssl_ptr;
        return;
      }
      response->write(SimpleWeb::StatusCode::success_ok, nlohmann::json {{"ok", true}, {"next", st->next}}.dump(), headers);
      BOOST_LOG(debug) << "[VIPLE-XFER] chunk EXIT 200 token="sv << xfer_log_token(st->token) << " offset="sv << st->offset
                       << " len="sv << st->len << " next="sv << st->next << " ms="sv
                       << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - st->started).count();
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk EXCEPTION ssl="sv << ssl_ptr << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  void xfer_chunk_finish(resp_https_t response, req_https_t request) {
    void *ssl_ptr = request ? (void *) request->native_handle() : nullptr;
    try {
      if (!xfer_gate_stream(response)) {
        BOOST_LOG(info) << "[VIPLE-XFER] chunk_finish EXIT gate_blocked ssl="sv << ssl_ptr;
        return;
      }
      auto args = request->parse_query_string();
      const auto token = get_arg(args, "token", "");
      std::uint64_t total = 0;
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      if (!xfer_chunk::parse_u64(get_arg(args, "size", ""), total)) {
        response->write(SimpleWeb::StatusCode::client_error_bad_request, R"({"error":"bad_size"})", headers);
        BOOST_LOG(info) << "[VIPLE-XFER] chunk_finish EXIT 400_bad_size token="sv << xfer_log_token(token);
        return;
      }
      const auto r = file_transfer::manager::instance().chunk_finish(token, xfer_caller(request), total);
      SimpleWeb::StatusCode status = SimpleWeb::StatusCode::success_ok;
      std::string body;
      const char *tag = "200_done";
      switch (r.status) {
        case file_transfer::chunk_finish_status::ok:
          body = nlohmann::json {{"ok", true}, {"bytes", r.bytes}}.dump();
          break;
        case file_transfer::chunk_finish_status::not_found:
          status = SimpleWeb::StatusCode::client_error_not_found;
          body = R"({"error":"unknown_token"})";
          tag = "404_unknown_token";
          break;
        case file_transfer::chunk_finish_status::wrong_client:
          status = SimpleWeb::StatusCode::client_error_forbidden;
          body = R"({"error":"wrong_client"})";
          tag = "403_wrong_client";
          break;
        case file_transfer::chunk_finish_status::wrong_mode:
          status = SimpleWeb::StatusCode::client_error_conflict;
          body = R"({"error":"wrong_mode"})";
          tag = "409_wrong_mode";
          break;
        case file_transfer::chunk_finish_status::gone:
          status = SimpleWeb::StatusCode::client_error_gone;
          body = R"({"error":"canceled"})";
          tag = "410_gone";
          break;
        case file_transfer::chunk_finish_status::busy:
          status = SimpleWeb::StatusCode::client_error_conflict;
          body = R"({"error":"busy"})";
          tag = "409_busy";
          break;
        case file_transfer::chunk_finish_status::length_mismatch:
          status = SimpleWeb::StatusCode::client_error_bad_request;
          body = nlohmann::json {{"error", "short"}, {"bytes", r.bytes}}.dump();
          tag = "400_short";
          break;
        case file_transfer::chunk_finish_status::write_failed:
          status = SimpleWeb::StatusCode::server_error_internal_server_error;
          body = R"({"error":"write_failed"})";
          tag = "500_write_failed";
          break;
        case file_transfer::chunk_finish_status::rename_failed:
          status = SimpleWeb::StatusCode::server_error_internal_server_error;
          body = R"({"error":"rename_failed"})";
          tag = "500_rename_failed";
          break;
      }
      response->write(status, body, headers);
      BOOST_LOG(info) << "[VIPLE-XFER] chunk_finish EXIT "sv << tag << " token="sv << xfer_log_token(token)
                      << " bytes="sv << r.bytes << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk_finish EXCEPTION ssl="sv << ssl_ptr << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] chunk_finish EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  void xfer_progress(resp_https_t response, req_https_t request) {
    // §N.5.bug Scenario A diagnostic (v1.4.42) — same wrap pattern as
    // other xfer endpoints so any exception during /transfer/progress
    // surfaces via WARN log. progress is called once per Android-client
    // FileTransferClient poll iteration, so this endpoint sees the most
    // traffic of all xfer endpoints during a live transfer.
    void *ssl_ptr = request ? (void *)request->native_handle() : nullptr;
    BOOST_LOG(debug) << "[VIPLE-XFER] progress ENTER ssl="sv << ssl_ptr;
    try {
      if (!xfer_gate_stream(response)) {
        BOOST_LOG(debug) << "[VIPLE-XFER] progress EXIT gate_blocked ssl="sv << ssl_ptr;
        return;
      }
      auto args = request->parse_query_string();
      // §REVIEW-1215 R005：沒有 token 參數時 get_arg 會丟例外，沒有 HTTP 回應；改用空字串落到 404
      auto token = get_arg(args, "token", "");
      auto t = file_transfer::manager::instance().get_transfer(token);
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      if (!t) {
        response->write(SimpleWeb::StatusCode::client_error_not_found,
                        R"({"error":"unknown_token"})", headers);
        BOOST_LOG(debug) << "[VIPLE-XFER] progress EXIT 404_unknown_token ssl="sv << ssl_ptr;
        return;
      }
      // §REVIEW-1215 R005：只回報 token 所屬 client 的傳輸（檔名、進度其他人不看得到）
      if (t->client_uuid != xfer_caller(request)) {
        response->write(SimpleWeb::StatusCode::client_error_forbidden,
                        R"({"error":"wrong_client"})", headers);
        BOOST_LOG(info) << "[VIPLE-XFER] progress EXIT 403_wrong_client token="sv << xfer_log_token(token) << " ssl="sv << ssl_ptr;
        return;
      }
      const char *state_str = "unknown";
      switch (t->st) {
        case file_transfer::state::pending: state_str = "pending"; break;
        case file_transfer::state::running: state_str = "running"; break;
        case file_transfer::state::done: state_str = "done"; break;
        case file_transfer::state::canceled: state_str = "canceled"; break;
        case file_transfer::state::failed: state_str = "failed"; break;
      }
      nlohmann::json out;
      out["token"] = t->token;
      out["state"] = state_str;
      out["bytes_done"] = t->bytes_done;
      out["total_bytes"] = t->total_bytes;
      out["filename"] = t->display_name;
      out["error"] = t->error_msg;
      response->write(SimpleWeb::StatusCode::success_ok, out.dump(), headers);
      BOOST_LOG(debug) << "[VIPLE-XFER] progress EXIT 200_ok state="sv << state_str
                       << " bytes=" << t->bytes_done << "/" << t->total_bytes
                       << " ssl="sv << ssl_ptr;
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] progress EXCEPTION ssl="sv << ssl_ptr
                         << " what="sv << e.what();
      throw;
    } catch (...) {
      BOOST_LOG(warning) << "[VIPLE-XFER] progress EXCEPTION_unknown ssl="sv << ssl_ptr;
      throw;
    }
  }

  void warm_capability_checks() {
    const auto t0 = std::chrono::steady_clock::now();
#ifdef _WIN32
    if (config::vr.pcvr != config::vr_t::pcvr_e::disabled && dual_gpu_enabled_in_config() &&
        ::vr::av1_allowed(config::vr.av1, video::active_av1_mode, video::active_encoder_is_nvenc(), ::vr::av1_capture_supported)) {
      bool usable = false;
      int dev0 = -1, dev1 = -1, av1_0 = -1, av1_1 = -1;
      platf::win_vr::av1_on_dual_gpus_cached(&usable, &dev0, &dev1, &av1_0, &av1_1);
    }
#endif
    pyrowave::is_available();
    BOOST_LOG(info) << "[VIPLE-WARMUP] capability checks for /serverinfo done ms="sv
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  }

  void start() {
    platf::set_thread_name("nvhttp");
    init_ssl_caller_uuid_idx();  // VipleStream §M.1 — must run before any SSL_set_ex_data
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];

    if (!clean_slate) {
      load_state();
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    auto add_cert = std::make_shared<safe::queue_t<crypto::x509_t>>(30);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;

    // Verify certificates after establishing connection
    https_server.verify = [add_cert](SSL *ssl) {
      // §N.5.bug diagnostic (2026-05-14) — entry log to detect whether
      // verify_callback fires at all on subsequent TLS handshakes
      // (client SSL TLSV1_ALERT_INTERNAL_ERROR on /transfer/* poll/blob).
      // Scenario differentiation:
      //   (A) verify_callback NOT fired → boost-asio rejected handshake
      //       earlier (before verify), e.g. cipher / TLS version mismatch
      //   (B) verify_callback fired + verified=1 → handler-level issue
      //       (SSL_get_ex_data NULL / set_caller_uuid_on_ssl race)
      //   (C) verify_callback fired + verified=0 → reject path triggered
      // §PERF-1113-R2（A12）：每條 TLS 連線（/serverinfo、輪詢、封面都是新連線）兩行 info 降成 debug；第一次與之後
      // 每 10 分鐘留一組 info 當「握手驗證還在運作」的證據（§N.5.bug 要逐條看時把 min_log_level 調成 debug）。
      // enter 與 OK 要一起降——只降一邊還是留一半。enter 這時還不知道是哪台 client，只能全域取樣；
      // OK 另外每台 client 各留一行（見下面）。各種 DENY 照舊。
      const bool verify_sampled = verify_sample_gate.should_log("verify"sv);
      BOOST_LOG(verify_sampled ? info : debug) << "[VIPLE-VERIFY] enter ssl="sv << (void *)ssl;

      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        BOOST_LOG(info) << "[VIPLE-VERIFY] DENY no_peer_cert ssl="sv << (void *)ssl;
        return 0;
      }

      int verified = 0;

      auto fg = util::fail_guard([&]() {
        char subject_name[256];

        X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << subject_name << " -- "sv << (verified ? "verified"sv : "denied"sv);
      });

      while (add_cert->peek()) {
        char subject_name[256];

        auto cert = add_cert->pop();
        X509_NAME_oneline(X509_get_subject_name(cert.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << "Added cert ["sv << subject_name << ']';
        std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
        cert_chain.add(std::move(cert));
      }

      // §CERT-EXACT：cert_chain 的檢查與配對清單的比對在同一次持鎖內完成（中間不會有人改清單）。
      // 兩邊都要求「和某一張已配對憑證完全相同」；不在清單裡的憑證一律拒絕。
      const char *err_str;
      paired_match_t match;
      {
        std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
        err_str = cert_chain.verify(x509.get());
        if (!err_str) {
          match = find_paired_client(x509.get());
        }
      }
      if (err_str) {
        BOOST_LOG(warning) << "[VIPLE-VERIFY] DENY chain_verify_fail ssl="sv << (void *)ssl
                           << " err="sv << err_str;
        return verified;
      }
      if (!match.found) {
        BOOST_LOG(warning) << "[VIPLE-VERIFY] DENY not_paired ssl="sv << (void *)ssl;
        return verified;
      }

      // Check if this client is enabled
      if (!match.enabled) {
        BOOST_LOG(info) << "[VIPLE-VERIFY] DENY client_disabled ssl="sv << (void *)ssl;
        return verified;
      }

      // VipleStream §M.1 — stash the caller's paired-device uuid on the SSL object
      // so handlers can later identify who is making this request without re-walking
      // the cert chain.  §CERT-EXACT 之後通過的連線一定對得到一筆配對紀錄。
      const auto &matched_uuid = match.uuid;
      set_caller_uuid_on_ssl(ssl, matched_uuid);

      verified = 1;

      // OK 另外照 uuid 各自取樣：每台 client 每 10 分鐘至少留一行（有 OK 就代表那條連線的 enter 也發生過）。
      // 先問再合併——短路掉的話，全域取樣到的那一台下一條連線又會被當成第一次。
      const bool ok_sampled = verify_ok_sample_gate.should_log(matched_uuid);
      BOOST_LOG((verify_sampled || ok_sampled) ? info : debug) << "[VIPLE-VERIFY] OK ssl="sv << (void *)ssl
                                                               << " uuid="sv << (matched_uuid.empty() ? "<unnamed>"sv : std::string_view {matched_uuid});
      return verified;
    };

    https_server.on_verify_failed = [](resp_https_t resp, req_https_t req) {
      pt::ptree tree;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        resp->write(data.str());
        resp->close_connection_after_response = true;
      });

      tree.put("root.<xmlattr>.status_code"s, 401);
      tree.put("root.<xmlattr>.query"s, req->path);
      tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);
    };

    // §REVIEW-1224 S2-2：握手時對照過憑證，之後每個請求再照 uuid 確認一次（規則同 relay_client_uuid）。
    // 不符合就整個請求拒絕，不可以只把身分清空再交給處理常式。瀏覽器閘道、relay 與 localhost 走 HTTP 埠，不經過這裡。
    const auto still_allowed = [](const req_https_t &req) {
      return client_allowed(caller_uuid_for(req));
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    https_server.resource["^/serverinfo$"]["GET"] = serverinfo<SunshineHTTPS>;
    https_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SunshineHTTPS>(add_cert, resp, req);
    };
    https_server.resource["^/applist$"]["GET"] = applist<SunshineHTTPS>;
    https_server.resource["^/appasset$"]["GET"] = appasset<SunshineHTTPS>;
    // §VR-PLAYER（V3）：沒有設定 media_dirs 時這些端點照樣存在，只是沒有資料夾可看（roots 回空清單、其他回 404）
    // §MEDIA-FILEOPS：op／opstatus／opcancel 跟 list 一樣只掛在 HTTPS（已配對的 client 憑證）
    https_server.resource["^/viple/media/roots$"]["GET"] = media_roots;
    https_server.resource["^/viple/media/list$"]["GET"] = media_list;
    https_server.resource["^/viple/media/file$"]["GET"] = media_file;
    https_server.resource["^/viple/media/thumb$"]["GET"] = media_thumb;  // §VR-PLAYER-THUMB
    https_server.resource["^/viple/media/stream$"]["GET"] = media_stream;  // §MEDIA-XCODE
    https_server.resource["^/viple/media/op$"]["GET"] = media_op;
    https_server.resource["^/viple/media/opstatus$"]["GET"] = media_opstatus;
    https_server.resource["^/viple/media/opcancel$"]["GET"] = media_opcancel;
    https_server.resource["^/viple/tspunch$"]["GET"] = tspunch;  // §TS-RELAY
    https_server.resource["^/viplevrhold$"]["GET"] = viplevrhold;  // §VR-HOST-ACTION
    https_server.resource["^/launch$"]["GET"] = [&host_audio](auto resp, auto req) {
      launch<SunshineHTTPS>(host_audio, resp, req);
    };
    https_server.resource["^/resume$"]["GET"] = [&host_audio](auto resp, auto req) {
      resume<SunshineHTTPS>(host_audio, resp, req);
    };
    https_server.resource["^/cancel$"]["GET"] = cancel<SunshineHTTPS>;

    // VipleStream §N — file transfer endpoints (paired HTTPS only, gated on
    // active stream).  Detailed semantics live above each handler.
    https_server.resource["^/transfer/poll$"]["GET"]     = xfer_poll;
    https_server.resource["^/transfer/result$"]["POST"]  = xfer_result;
    https_server.resource["^/transfer/blob$"]["GET"]     = xfer_blob_get;
    https_server.resource["^/transfer/blob$"]["POST"]    = xfer_blob_post;
    https_server.resource["^/transfer/progress$"]["GET"] = xfer_progress;
    https_server.resource["^/transfer/chunk$"]["POST"]   = xfer_chunk_post;    // §XFER-CHUNK
    https_server.resource["^/transfer/chunk/finish$"]["POST"] = xfer_chunk_finish;  // §XFER-CHUNK

    // VipleStream H.4 — Steam profiles + account switch.  Both behind
    // the standard paired-cert HTTPS auth.
    https_server.resource["^/steamprofiles$"]["GET"]       = steamprofiles<SunshineHTTPS>;
    https_server.resource["^/steamswitch$"]["GET"]         = steamswitch<SunshineHTTPS>;
    https_server.resource["^/steamswitch/status$"]["GET"]  = steamswitch_status<SunshineHTTPS>;

    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;
    // §HTTP-LIMIT：連線數上限（握手前就檢查）。這個埠只有通過配對憑證驗證的連線才會被讀本體；
    // 只有 /transfer/blob（檔案傳輸）需要大本體，其他請求本體上限 1 MB。
    https_server.config.max_connections = http::k_max_connections;
    https_server.config.max_connections_per_address = http::k_max_connections_per_address;
    https_server.on_connection_limit = [](const std::string &address, bool per_address) {
      http::log_connection_limit("nvhttp https", address, per_address);
    };
    // §REVIEW-1213 H7：/transfer/blob 的上傳本體邊收邊寫檔（見 blob_upload_prepare），不再整包放進記憶體
    https_server.body_sink = [still_allowed](const req_https_t &request) -> std::function<bool(const char *, std::size_t)> {
      if (!still_allowed(request)) {
        // §REVIEW-1224 S2-2：本體在處理常式之前就會收，所以這裡也要查；一個位元組都不收，由下面的 guard_handlers 回 401
        return [](const char *, std::size_t) {
          return false;
        };
      }
      if (request->path == "/transfer/chunk" && request->method == "POST") {
        // §XFER-CHUNK：分段上傳的一段同樣邊收邊寫，記憶體與段大小無關
        auto st = chunk_upload_prepare(request);
        request->user_data = st;
        return [st](const char *data, std::size_t n) {
          return chunk_upload_write(*st, data, n);
        };
      }
      if (request->path != "/transfer/blob" || request->method != "POST") {
        return {};
      }
      auto st = blob_upload_prepare(request);
      request->user_data = st;
      return [st](const char *data, std::size_t n) {
        return blob_upload_write(*st, data, n);
      };
    };
    https_server.check_content = [](const auto &request, unsigned long long content_length) {
      // §REVIEW-1213 H7：只有 POST /transfer/blob 走串流（body_sink），其他（含 GET /transfer/blob 帶本體）一律 1 MB 上限
      if ((request->path == "/transfer/blob" && request->method == "POST") || content_length <= 1024 * 1024) {
        return SimpleWeb::StatusCode::unknown;
      }
      // §XFER-CHUNK：一段最多 xfer_chunk::k_max_segment_bytes，要帶 Content-Length（chunked 傳輸編碼時這裡拿到的是最大值，一律 413）
      if (request->path == "/transfer/chunk" && request->method == "POST" && content_length <= xfer_chunk::k_max_segment_bytes) {
        return SimpleWeb::StatusCode::unknown;
      }
      return SimpleWeb::StatusCode::client_error_payload_too_large;
    };

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<SimpleWeb::HTTP>;
    http_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SimpleWeb::HTTP>(add_cert, resp, req);
    };

    // VipleStream: Expose authenticated endpoints on HTTP for relay proxy (localhost only).
    // Security: relay.cpp (same process) connects to localhost. External access is blocked.
    // §REVIEW-1103：/applist、/cancel 原本沒擋（未配對就能拿 app 清單、作廢 VR 預約），
    // 改成四個端點共用同一個 localhost 檢查；位址先 normalize——雙堆疊綁定時本機會是
    // ::ffff:127.0.0.1，舊的 to_string() 比對會誤擋。正式 client 一律走 HTTPS，不受影響。
    // §REVIEW-1127 web_sec #7：只看來源是 loopback 不夠——主機上瀏覽的任何網頁都能用 no-cors 的 <img>／fetch
    // 打 http://127.0.0.1:47989/launch?…（拿不到回應，但副作用會發生），同機的其他程式也能直接打。
    // 這四個端點唯一合法的呼叫者是同行程的 relay 代理（已用 Grep 確認：tray、VR orchestrator、正式 client 都不走
    // HTTP 的這幾個端點；client 一律 HTTPS＋配對憑證），所以另外要求 relay 帶的行程內 token（X-Viple-Relay）。
    auto http_localhost_only = [](const char *what, auto &resp, auto &req) {
      if (is_browser_gateway_request(req)) {
        return true;  // §BROWSER：來源是 loopback、token 正確都在裡面驗過
      }
      auto remote = net::addr_to_normalized_string(req->remote_endpoint().address());
      // §REVIEW-1215 R005：原本手寫 HTTP/1.0 403 沒設 close_connection_after_response，SimpleWeb 會在同一條連線
      // 繼續讀下一個請求，遵守規格的 client 則因沒有 Content-Length／未關連線而等到逾時。改用 Response::write 並關連線。
      if (remote != "127.0.0.1" && remote != "::1") {
        BOOST_LOG(warning) << "Rejected HTTP /" << what << " from non-localhost: " << remote;
        resp->write(SimpleWeb::StatusCode::client_error_forbidden);
        resp->close_connection_after_response = true;
        return false;
      }
      const auto tok = req->header.find("X-Viple-Relay");
      if (tok == req->header.end() || !http::local_proxy_token_matches(tok->second)) {
        BOOST_LOG(warning) << "[VIPLE-RELAY-TOKEN] Rejected HTTP /" << what << " from localhost without the relay token"sv;
        resp->write(SimpleWeb::StatusCode::client_error_forbidden);
        resp->close_connection_after_response = true;
        return false;
      }
      // §RELAY-AUTH：和 HTTPS 一樣要求已配對、未停用的 client——relay 代理只在簽章驗過時才帶這個身分
      if (relay_client_uuid(req).empty()) {
        BOOST_LOG(warning) << "[VIPLE-RELAY-AUTH] Rejected HTTP /" << what << " via relay without a paired client signature"sv;
        resp->write(SimpleWeb::StatusCode::client_error_forbidden);
        resp->close_connection_after_response = true;
        return false;
      }
      return true;
    };
    http_server.resource["^/applist$"]["GET"] = [http_localhost_only](auto resp, auto req) {
      if (!http_localhost_only("applist", resp, req)) {
        return;
      }
      applist<SimpleWeb::HTTP>(resp, req);
    };
    http_server.resource["^/cancel$"]["GET"] = [http_localhost_only](auto resp, auto req) {
      if (!http_localhost_only("cancel", resp, req)) {
        return;
      }
      cancel<SimpleWeb::HTTP>(resp, req);
    };
    http_server.resource["^/launch$"]["GET"] = [&host_audio, http_localhost_only](auto resp, auto req) {
      // Localhost guard: only relay.cpp (same machine) can call this
      if (!http_localhost_only("launch", resp, req)) {
        return;
      }
      launch<SimpleWeb::HTTP>(host_audio, resp, req);
    };
    http_server.resource["^/resume$"]["GET"] = [&host_audio, http_localhost_only](auto resp, auto req) {
      if (!http_localhost_only("resume", resp, req)) {
        return;
      }
      resume<SimpleWeb::HTTP>(host_audio, resp, req);
    };

    // §BROWSER：只給閘道的三個端點。其他人打過來的回應要和「沒有這個路徑」一樣（功能關閉時的行為完全不變）；
    // relay 代理也不行，它的 client 走 HTTPS 的 /appasset
    http_server.resource["^/appasset$"]["GET"] = [](auto resp, auto req) {
      if (!is_browser_gateway_request(req)) {
        not_found<SimpleWeb::HTTP>(resp, req);
        return;
      }
      appasset<SimpleWeb::HTTP>(resp, req);
    };
    http_server.resource["^/viple/browser/bitrate$"]["GET"] = [](auto resp, auto req) {
      if (!is_browser_gateway_request(req)) {
        not_found<SimpleWeb::HTTP>(resp, req);
        return;
      }
      const auto args = req->parse_query_string();
      const auto kbps = browser_policy::parse_kbps(get_arg(args, "kbps", ""));
      if (!kbps) {
        resp->write(SimpleWeb::StatusCode::client_error_bad_request);
      } else if (const auto r = stream::set_browser_bitrate(*kbps, browser_policy::parse_kbps(get_arg(args, "fps", "")).value_or(0))) {
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "application/json");
        resp->write(SimpleWeb::StatusCode::success_ok, std::format("{{\"kbps\":{},\"max\":{},\"fps\":{}}}", r->kbps, r->max_kbps, r->fps), headers);
      } else {
        resp->write(SimpleWeb::StatusCode::client_error_not_found);
      }
      resp->close_connection_after_response = true;
    };

    http_server.resource["^/viple/browser/otp$"]["GET"] = [](auto resp, auto req) {
      if (!is_browser_gateway_request(req)) {
        not_found<SimpleWeb::HTTP>(resp, req);
        return;
      }
      // 只回可以或不可以。沒設定、已停用、錯的、用過的都一樣，閘道也就沒有東西可以洩漏
      static const std::string header {browser_policy::k_otp_header};
      const auto code = req->header.find(header);
      const bool ok = code != req->header.end() && browser_stream::otp_verify(code->second);
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      resp->write(SimpleWeb::StatusCode::success_ok, ok ? "{\"ok\":true}" : "{\"ok\":false}", headers);
      resp->close_connection_after_response = true;
    };

    // 要不要輸入 6 位數（off｜on｜locked）。閘道在每個已配對瀏覽器的要求之前問，自己快取幾秒；不算「有人在用」
    http_server.resource["^/viple/browser/otp/state$"]["GET"] = [](auto resp, auto req) {
      if (!is_browser_gateway_request(req)) {
        not_found<SimpleWeb::HTTP>(resp, req);
        return;
      }
      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      resp->write(SimpleWeb::StatusCode::success_ok, "{\"state\":\"" + std::string {browser_stream::otp_state()} + "\"}", headers);
      resp->close_connection_after_response = true;
    };

    // §TS-ALWAYS（§BROWSER）：閘道自己看得到瀏覽器的位址（主機看到的都是 127.0.0.1），請主機對它走 keep_direct。
    // 只收合法的 IPv4 且在 100.64.0.0/10；其他一律 400、什麼都不做。只嘗試打洞，不算「有人在用」：
    // 不呼叫 keep_awake／touch_activity，也不碰場次狀態或擁有者。
    http_server.resource["^/viple/browser/keepdirect$"]["GET"] = [](auto resp, auto req) {
      if (!is_browser_gateway_request(req)) {
        not_found<SimpleWeb::HTTP>(resp, req);
        return;
      }
      const auto args = req->parse_query_string();
      const auto raw = get_arg(args, "ip", "");
      unsigned octets[4] {};
      std::size_t at = 0;
      bool valid = true;
      for (std::size_t i = 0; i < 4 && valid; ++i) {
        const auto begin = at;
        unsigned value = 0;
        while (at < raw.size() && raw[at] >= '0' && raw[at] <= '9') {
          if (at - begin >= 3) {
            valid = false;
            break;
          }
          value = value * 10 + static_cast<unsigned>(raw[at] - '0');
          if (value > 255) {
            valid = false;
            break;
          }
          ++at;
        }
        if (!valid || at == begin || (at - begin > 1 && raw[begin] == '0')) {
          valid = false;
          break;
        }
        octets[i] = value;
        if (i < 3) {
          if (at >= raw.size() || raw[at] != '.') {
            valid = false;
            break;
          }
          ++at;
        }
      }
      if (valid && (at != raw.size() || octets[0] != 100 || octets[1] < 64 || octets[1] > 127)) {
        valid = false;
      }
      if (!valid) {
        resp->write(SimpleWeb::StatusCode::client_error_bad_request);
      } else {
        const std::string ip = std::format("{}.{}.{}.{}", octets[0], octets[1], octets[2], octets[3]);
        tailscale_path::keep_direct(ip);
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "application/json");
        resp->write(SimpleWeb::StatusCode::success_ok, "{\"ok\":true}", headers);
      }
      resp->close_connection_after_response = true;
    };

    // §REVIEW-1111：這個埠不用配對就連得到，處理的全是 GET；請求本體原本沒有上限（先整段讀進記憶體才進 handler）。
    // §HTTP-LIMIT：最長的合法請求是 /pair 帶 hex 的用戶端憑證（約 3 KB），上限改 64 KB；帶本體的請求一律 400
    // （這個埠沒有收本體的端點）；收本體只給 10 秒（handler 之後仍是 timeout_content，配對等 PIN 不受影響）；連線數上限。
    http_server.config.max_request_streambuf_size = 64 * 1024;
    http_server.config.timeout_body = 10;
    http_server.config.max_connections = http::k_max_connections;
    http_server.config.max_connections_per_address = http::k_max_connections_per_address;
    http_server.on_connection_limit = [](const std::string &address, bool per_address) {
      http::log_connection_limit("nvhttp http", address, per_address);
    };
    http_server.check_content = [](const auto &, unsigned long long) {
      return SimpleWeb::StatusCode::client_error_bad_request;
    };
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    // §REVIEW-1204：沒配對的裝置送一個沒送完的請求就能讓整個行程結束（函式庫呼叫了沒設定的回呼）。函式庫已修，
    // 這裡再記下任何沒被接住的例外，伺服器繼續服務。
    http_server.on_exception = https_server.on_exception = [](const char *what) {
      BOOST_LOG(error) << "[VIPLE-HTTP] request handler threw: "sv << what;
    };

    auto accept_and_run = [&](auto *http_server, const std::function<void(unsigned short)> &listening) {
      try {
        std::string name = "nvhttp::" + std::to_string(http_server->config.port);
        platf::set_thread_name(name);
        http_server->start_exclusive([&]() {
          return shutdown_event->peek();
        }, listening);
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        // §REVIEW-1215 SV-R005：第二個原本也印 port_https，看不出 HTTP 埠；改印 port_http
        BOOST_LOG(fatal) << "Couldn't start http server on ports ["sv << port_https << ", "sv << port_http << "]: "sv << utf_utils::acp_to_utf8(err.what());
        shutdown_event->raise(true);
        return;
      }
    };
    // §MEDIA-XCODE：在背景探測轉檔器（沒開影片分享就不探測，第一次 /viple/media/roots 時才做）
    if (media_share::enabled()) {
      media_xcode::start_probe();
    }
    // §REVIEW-1224 S2-2：每個 HTTPS 請求都先確認裝置仍然可以用；不行就回和握手時一樣的 401 並關掉連線，
    // client 照舊改問 HTTP 的 /serverinfo，顯示成未配對
    http_gate::guard_handlers(https_server, still_allowed, [denied = https_server.on_verify_failed](resp_https_t resp, req_https_t req) {
      BOOST_LOG(info) << "[VIPLE-VERIFY] DENY no_longer_allowed uuid="sv << caller_uuid_for(req);
      denied(std::move(resp), std::move(req));
    });
    // §SHUTDOWN-BUSY（LD-018）：記住正在處理哪個端點，收尾卡在 join 時才查得出是誰
    http_busy::track_handlers(https_server, busy_slot::nvhttp_https);
    http_busy::track_handlers(http_server, busy_slot::nvhttp_http);
    std::thread ssl {accept_and_run, &https_server, nullptr};
    // HTTP 埠確定是自己的之後，relay 代理與瀏覽器閘道（§BROWSER）才可以把 token 送過來
    std::thread tcp {accept_and_run, &http_server, [](unsigned short) {
      http::local_http_listening = true;
      browser_stream::server_listening();
    }};

    // Wait for any event
    shutdown_event->view();

    // LD-018：這條執行緒與 confighttp、rtsp 平行收尾，各自記進度才分得出卡在哪一個 join
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] nvhttp: stopping servers"sv;
    cancel_media_file_sends();  // §MEDIA-RANGE-STREAM：先叫醒等 send() 的 worker，不讓 join 卡到逾時
    https_server.stop();
    http_server.stop();

    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] nvhttp: joining https"sv;
    ssl.join();
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] nvhttp: joining http"sv;
    tcp.join();
    // §REVIEW-1215 R005：在 HTTPS server 解構之前等所有縮圖 worker 結束，確保 response 的 deleter 不會用到已銷毀的 server
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] nvhttp: reaping workers"sv;
    reap_thumb_workers(true);
    media_range_tracker().stop();  // §MEDIA-RANGE-TIMING：印出還沒印的播放摘要
    media_xcode::shutdown();  // §MEDIA-XCODE：轉檔執行緒持有的回應物件同理
    // 這一行之後只剩兩個 server 物件的解構（handler_runner->stop() 會等執行中的處理常式）
    BOOST_LOG(info) << "[VIPLE-SHUTDOWN] nvhttp: threads joined"sv;
  }

  bool erase_all_clients() {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    client_t client;
    client_root = client;
    cert_chain.clear();
    return save_state();
  }

  client_change_e unpair_client(const std::string_view uuid) {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    bool removed = false;
    client_t &client = client_root;
    for (auto it = client.named_devices.begin(); it != client.named_devices.end();) {
      if ((*it).uuid == uuid) {
        it = client.named_devices.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }

    if (!removed) {
      return client_change_e::not_found;
    }
    const bool saved = save_state();
    // 不重新讀檔：存檔失敗時，舊檔會把剛移除的裝置讀回來
    rebuild_cert_chain(client);
    return saved ? client_change_e::saved : client_change_e::not_saved;
  }

  client_change_e set_client_enabled(const std::string_view uuid, bool enabled) {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      if (named_cert.uuid == uuid) {
        named_cert.enabled = enabled;
        return save_state() ? client_change_e::saved : client_change_e::not_saved;
      }
    }
    return client_change_e::not_found;
  }

  std::optional<bool> client_enabled(const std::string_view uuid) {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        return named_cert.enabled;
      }
    }
    return std::nullopt;
  }

  bool client_allowed(const std::string_view uuid) {
    return client_enabled(uuid).value_or(false);
  }

  std::string relay_signature_uuid(const std::string_view cert_fingerprint, const std::string_view message, const std::string_view signature, const char **reason) {
    const char *why = "not_paired";
    std::string uuid;
    {
      // 規則和 HTTPS 的 §CERT-EXACT 相同：同一張憑證的紀錄任何一筆停用就拒絕，uuid 取第一筆
      std::lock_guard<std::recursive_mutex> lg(client_root_mtx);
      crypto::x509_t matched;
      bool enabled = true;
      for (const auto &nc : client_root.named_devices) {
        auto stored = crypto::x509(nc.cert);
        if (!stored || relay_auth::cert_fingerprint(stored.get()) != cert_fingerprint) {
          continue;
        }
        if (!matched) {
          matched = std::move(stored);
          uuid = nc.uuid;
        }
        enabled = enabled && nc.enabled;
      }
      if (!matched) {
        uuid.clear();
      } else if (!enabled) {
        why = "client_disabled";
        uuid.clear();
      } else if (uuid.empty()) {
        why = "no_uuid";
      } else if (!crypto::verify256(matched, message, signature)) {
        why = "bad_signature";
        uuid.clear();
      }
    }
    if (reason) {
      *reason = uuid.empty() ? why : "ok";
    }
    return uuid;
  }

  /**
   * §RELAY-AUTH：這個 HTTP 請求是不是同行程的 relay 代理送來的（loopback＋行程內 token）。
   */
  static bool is_relay_proxy_request(const req_http_t &request) {
    if (!request) {
      return false;
    }
    const auto remote = net::addr_to_normalized_string(request->remote_endpoint().address());
    if (remote != "127.0.0.1" && remote != "::1") {
      return false;
    }
    const auto tok = request->header.find("X-Viple-Relay");
    return tok != request->header.end() && http::local_proxy_token_matches(tok->second);
  }

  /**
   * §BROWSER：這個 HTTP 請求是不是自己開的瀏覽器閘道送的（docs/specs/browser_streaming.md 第 3 節）。
   * 和 relay 代理並列的第二種本機身分，token 各用各的：relay 轉的是外面來的請求，兩者的權限不可以互通，
   * 所以帶了 X-Viple-Relay 的請求一律不算（relay 不會帶 X-Viple-Browser，這裡是防線）。
   * 閘道沒在跑時沒有有效的 token，永遠是 false。
   */
  static bool is_browser_gateway_request(const req_http_t &request) {
    if (!request) {
      return false;
    }
    static const std::string header {browser_policy::k_token_header};
    const auto tok = request->header.find(header);
    if (tok == request->header.end() || request->header.find("X-Viple-Relay") != request->header.end()) {
      return false;
    }
    const auto remote = net::addr_to_normalized_string(request->remote_endpoint().address());
    if (remote != "127.0.0.1" && remote != "::1") {
      return false;
    }
    return browser_stream::token_matches(tok->second);
  }

  /**
   * §RELAY-AUTH：relay 代理驗過簽章的配對裝置 uuid；不是 relay 代理的請求、沒有簽章、或裝置已不存在／停用時回空字串。
   * 標頭只有 relay.cpp 會加（它帶著行程內 token），而且送出前已經驗過簽章；這裡再確認一次裝置仍然有效。
   */
  static std::string relay_client_uuid(const req_http_t &request) {
    if (!is_relay_proxy_request(request)) {
      return {};
    }
    const auto it = request->header.find(std::string(relay_auth::kClientHeader));
    if (it == request->header.end() || it->second.empty()) {
      return {};
    }
    return client_allowed(it->second) ? it->second : std::string {};
  }

  client_change_e set_client_admin(const std::string_view uuid, bool is_admin) {
    std::lock_guard<std::recursive_mutex> lg(client_root_mtx);  // §REVIEW-1103
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      if (named_cert.uuid == uuid) {
        named_cert.is_admin = is_admin;
        BOOST_LOG(info) << "[VIPLE-MULTI] device "sv << named_cert.name
                        << " (uuid="sv << uuid << ") is_admin -> "sv << is_admin;
        return save_state() ? client_change_e::saved : client_change_e::not_saved;
      }
    }
    return client_change_e::not_found;
  }

  nlohmann::json get_current_session() {
    nlohmann::json out;
    // §QSV-OLD-DRIVER：顯示卡的編碼器都不能用、退回處理器編碼。使用者自己選處理器的不算
    out["cpu_encoding"] = video::active_encoder_is_software() && config::video.encoder != "software";
    auto app_id = proc::proc.running();
    if (app_id <= 0) {
      out["active"] = false;
      return out;
    }
    out["active"] = true;
    out["owner_uuid"] = proc::proc.running_owner_uuid();
    out["owner_name"] = proc::proc.running_owner_name();
    out["app_id"] = app_id;
    out["app_name"] = proc::proc.get_last_run_app_name();
    out["app_source"] = proc::proc.is_running_steam_source() ? "steam" : "";
    out["started_at_s"] = proc::proc.running_started_unix_s();
    return out;
  }

  bool force_cancel_current_session() {
    if (proc::proc.running() <= 0) {
      return false;
    }
    BOOST_LOG(info) << "[VIPLE-MULTI] /api/force_cancel admin force-disconnect, prior_owner="sv
                    << proc::proc.running_owner_name();
    rtsp_stream::terminate_sessions();
    ::vr::clear_reservation();  // §REVIEW-1111：同 /cancel——還沒建立 session 的 VR 預約一併作廢，否則之後的 /launch 會被當成 VR 忙碌
    proc::proc.terminate();
    display_device::revert_configuration();
    return true;
  }
}  // namespace nvhttp
