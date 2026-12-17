/**
 * @file src/relay_tls.h
 * @brief relay 的 wss 連線：憑證驗證（§RELAY-TLS）與可以同時讀寫的 TLS 傳輸。
 *
 * 原本 relay.cpp 用 SSL_VERIFY_NONE：路徑上的人出示任意憑證就能冒充 relay，不必配對就能送
 * http_proxy_request（/launch、/resume、/cancel）與開 RTSP 隧道。規則跟 Android 的 RelayTls.java、
 * Qt client 的 backend/relaytls.h 一致：
 *   1. 系統信任庫驗得過（公開 CA，例如 Cloudflare 前置的 relay）→ 再驗主機名稱，名稱不符就拒絕。
 *   2. 系統驗不過（自架 relay 的自簽憑證）→ 釘選：第一次連到某個 host:port 記下葉憑證的 SHA-256，
 *      之後必須一模一樣，不同就拒絕（TOFU）。
 *   3. 曾經用系統信任庫驗過的 host:port 會記一筆 `system`；之後同一個 host:port 出示驗不過的憑證
 *      一律拒絕，不會退回釘選（否則公開憑證的 relay 隨時可以被自簽憑證頂替）。
 *   4. 沒有可寫的釘選檔時，自簽憑證一律拒絕，不退回全部信任。
 *
 * 釘選檔是純文字，一行一筆 `<host:port> <64 個十六進位字元 | system>`。自架 relay 換了自簽憑證、或
 * 公開憑證的 relay 改成自簽時，刪掉對應那一行（或整個檔）再重啟。
 *
 * 另外一件事（讀寫加鎖）：relay 執行緒在 SSL_read 的同時，串流執行緒會從別的執行緒 SSL_write
 * （tunnel 的 binary frame、allocate_flow）。同一個 SSL 物件不能同時被兩條執行緒使用——對方送
 * KeyUpdate 時讀的那一邊會動到寫的金鑰狀態。Connection 把 socket 設成非阻塞，每次 SSL_read／SSL_write
 * 都在同一把鎖裡做，等資料（select／poll）時不持鎖，所以讀的那邊等 5 秒逾時不會擋住寫的那邊。
 * 唯一的例外：有一筆寫到一半（TCP 送出緩衝區滿）時讀的那邊要等它寫完，原因寫在 Connection::recv()。
 *
 * 這個檔不相依 Sunshine 的其他部分（log 用呼叫端給的函式），單元測試可以獨立編譯。
 */
#pragma once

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
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <wincrypt.h>
  // wincrypt.h 的這幾個巨集跟 OpenSSL 的型別同名；OpenSSL 的標頭只在「它比 wincrypt.h 晚引入」時才會自己 #undef
  #undef X509_NAME
  #undef X509_EXTENSIONS
  #undef PKCS7_ISSUER_AND_SERIAL
  #undef PKCS7_SIGNER_INFO
  #undef OCSP_REQUEST
  #undef OCSP_RESPONSE
#else
  #include <fcntl.h>
  #include <csignal>
  #include <ctime>
  #include <poll.h>
  #include <pthread.h>
  #include <sys/socket.h>
  #include <unistd.h>
#endif

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace relay_tls {

#ifdef _WIN32
  using socket_t = SOCKET;
#else
  using socket_t = int;
#endif

  /// log 出口：warn=true 是警告，其餘是一般訊息。訊息本身不含 relay 的主機名稱（呼叫端給 label）。
  using log_fn = std::function<void(bool warn, const std::string &msg)>;

  /**
   * §RELAY-SIGPIPE：OpenSSL 用 write() 寫 socket，不帶 MSG_NOSIGNAL。對方已經關線時，寫入會送出 SIGPIPE，
   * 而 server 沒有忽略這個訊號（預設動作是結束整個行程）：relay 在握手或傳輸中斷線就會讓 Linux 的 server 消失。
   * 每次呼叫 SSL_* 的期間在這條執行緒擋下 SIGPIPE，結束時把擋下來的收掉再還原，寫入改成回 EPIPE 走一般的錯誤處理。
   * 不改整個行程的設定，主機啟動的遊戲等子行程照舊。Windows 沒有 SIGPIPE。
   */
  class sigpipe_guard_t {
  public:
#ifdef _WIN32
    sigpipe_guard_t() {}
#else
    sigpipe_guard_t() {
      sigset_t pipe_set;
      sigemptyset(&pipe_set);
      sigaddset(&pipe_set, SIGPIPE);
      sigset_t pending;
      sigemptyset(&pending);
      // 本來就有一個在等（不是這段期間產生的）：不收掉它，原樣留給原本的處理
      _was_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1;
      _blocked = pthread_sigmask(SIG_BLOCK, &pipe_set, &_old) == 0;
    }

    ~sigpipe_guard_t() {
      if (!_blocked) {
        return;
      }
      if (!_was_pending) {
        sigset_t pipe_set;
        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        const timespec zero {0, 0};
        while (sigtimedwait(&pipe_set, nullptr, &zero) == SIGPIPE) {
        }
      }
      pthread_sigmask(SIG_SETMASK, &_old, nullptr);
    }

  private:
    sigset_t _old {};
    bool _blocked = false;
    bool _was_pending = false;
#endif

  public:
    sigpipe_guard_t(const sigpipe_guard_t &) = delete;
    sigpipe_guard_t &operator=(const sigpipe_guard_t &) = delete;
  };

  // ============================================================
  // 釘選檔
  // ============================================================

  inline const char *const kSystemMarker = "system";

  inline std::mutex &pin_mutex() {
    static std::mutex m;
    return m;
  }

  // §REVIEW-1215 R020：行程內記錄曾通過系統信任庫驗證的 key，不依賴釘選檔寫入成功（規則 3 的記憶體版）
  inline std::set<std::string> &system_verified_keys() {
    static std::set<std::string> keys;
    return keys;
  }

  inline bool is_sha256_hex(const std::string &s) {
    if (s.size() != 64) {
      return false;
    }
    for (unsigned char c : s) {
      if (!std::isxdigit(c) || std::isupper(c)) {
        return false;
      }
    }
    return true;
  }

  /// 釘選用的鍵：小寫的主機名稱＋連接埠
  inline std::string pin_key(const std::string &host, uint16_t port) {
    std::string k;
    k.reserve(host.size() + 6);
    for (unsigned char c : host) {
      k.push_back(static_cast<char>(std::tolower(c)));
    }
    k.push_back(':');
    k += std::to_string(port);
    return k;
  }

  /// 讀釘選檔。檔案不存在或壞掉的行都略過。呼叫端要持有 pin_mutex()。
  inline std::map<std::string, std::string> pins_load(const std::filesystem::path &file) {
    std::map<std::string, std::string> out;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
      }
      if (line.empty() || line[0] == '#') {
        continue;
      }
      const auto sp = line.find(' ');
      if (sp == std::string::npos || sp == 0) {
        continue;
      }
      std::string key = line.substr(0, sp);
      std::string value = line.substr(line.find_first_not_of(' ', sp));
      if (value == kSystemMarker || is_sha256_hex(value)) {
        out[std::move(key)] = std::move(value);
      }
    }
    return out;
  }

  /// 寫釘選檔（先寫暫存檔再換名，寫到一半斷電不會留下半個檔）。呼叫端要持有 pin_mutex()。
  inline bool pins_save(const std::filesystem::path &file, const std::map<std::string, std::string> &pins) {
    std::error_code ec;
    if (file.has_parent_path()) {
      std::filesystem::create_directories(file.parent_path(), ec);
    }
    auto tmp = file;
    tmp += ".tmp";
    {
      std::ofstream out(tmp, std::ios::trunc);
      if (!out) {
        return false;
      }
      out << "# Relay TLS pins. One entry per line: <host:port> <sha256 of the relay certificate | system>.\n"
             "# Delete a line (and restart) after replacing a self-signed relay certificate.\n";
      for (const auto &[key, value] : pins) {
        out << key << ' ' << value << '\n';
      }
      out.flush();
      if (!out) {
        out.close();
        std::filesystem::remove(tmp, ec);
        return false;
      }
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) {
      // Windows 上目標存在時 rename 也會覆蓋；真的失敗（權限、被鎖）就放棄
      std::filesystem::remove(tmp, ec);
      return false;
    }
    return true;
  }

  // ============================================================
  // 判斷規則（純邏輯，單元測試直接測這一段）
  // ============================================================

  enum class verdict_e {
    trusted,  ///< 系統信任庫＋主機名稱都過
    pinned_first_use,  ///< 自簽，第一次連，已記下指紋
    pinned_match,  ///< 自簽，跟記下的指紋相同
    reject_hostname,  ///< 系統信任，但憑證不是發給這個主機名稱
    reject_pin_mismatch,  ///< 自簽，跟記下的指紋不同
    reject_downgrade,  ///< 這個 host:port 以前是系統信任的憑證，現在驗不過
    reject_no_store,  ///< 自簽，但沒有釘選檔可用（沒設定路徑或寫不進去）
  };

  inline bool accepted(verdict_e v) {
    return v == verdict_e::trusted || v == verdict_e::pinned_first_use || v == verdict_e::pinned_match;
  }

  inline const char *verdict_name(verdict_e v) {
    switch (v) {
      case verdict_e::trusted:
        return "trusted";
      case verdict_e::pinned_first_use:
        return "pinned_first_use";
      case verdict_e::pinned_match:
        return "pinned_match";
      case verdict_e::reject_hostname:
        return "reject_hostname";
      case verdict_e::reject_pin_mismatch:
        return "reject_pin_mismatch";
      case verdict_e::reject_downgrade:
        return "reject_downgrade";
      case verdict_e::reject_no_store:
        return "reject_no_store";
    }
    return "?";
  }

  /**
   * @param key pin_key(host, port)
   * @param system_trusted 憑證鏈通過系統信任庫
   * @param hostname_ok 葉憑證是發給這個主機名稱的（只在 system_trusted 時有意義；釘選比的是憑證本身，
   *                    自簽憑證的名稱常常跟連線用的名稱不同）
   * @param leaf_sha256 葉憑證 DER 的 SHA-256（小寫十六進位）
   * @param pin_file 釘選檔；空的＝沒有
   */
  inline verdict_e evaluate(const std::string &key, bool system_trusted, bool hostname_ok,
                            const std::string &leaf_sha256, const std::filesystem::path &pin_file) {
    std::lock_guard<std::mutex> lock(pin_mutex());
    if (system_trusted) {
      if (!hostname_ok) {
        return verdict_e::reject_hostname;
      }
      // §REVIEW-1215 R020：先記在記憶體，pins_save 失敗時下一次仍能拒絕退回自簽指紋
      system_verified_keys().insert(key);
      if (!pin_file.empty()) {
        auto pins = pins_load(pin_file);
        auto it = pins.find(key);
        if (it == pins.end() || it->second != kSystemMarker) {
          pins[key] = kSystemMarker;
          pins_save(pin_file, pins);  // 寫不進去不影響這次連線；記憶體已保留規則 3 的保護
        }
      }
      return verdict_e::trusted;
    }

    // §REVIEW-1215 R020：這個 key 曾在本次行程內通過系統信任驗證，之後驗不過一律視為降級（即使釘選檔沒寫成功）
    if (system_verified_keys().count(key)) {
      return verdict_e::reject_downgrade;
    }

    if (pin_file.empty() || !is_sha256_hex(leaf_sha256)) {
      return verdict_e::reject_no_store;
    }
    auto pins = pins_load(pin_file);
    auto it = pins.find(key);
    if (it == pins.end()) {
      pins[key] = leaf_sha256;
      if (!pins_save(pin_file, pins)) {
        return verdict_e::reject_no_store;
      }
      return verdict_e::pinned_first_use;
    }
    if (it->second == kSystemMarker) {
      return verdict_e::reject_downgrade;
    }
    return it->second == leaf_sha256 ? verdict_e::pinned_match : verdict_e::reject_pin_mismatch;
  }

  // ============================================================
  // 憑證工具
  // ============================================================

  inline std::string cert_sha256_hex(X509 *cert) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!cert || !X509_digest(cert, EVP_sha256(), md, &len) || len != 32) {
      return {};
    }
    static const char HEX[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned int i = 0; i < len; i++) {
      out.push_back(HEX[md[i] >> 4]);
      out.push_back(HEX[md[i] & 0xF]);
    }
    return out;
  }

  /// 葉憑證是不是發給 host 的（DNS 名稱或 IP 位址）
  inline bool cert_matches_host(X509 *cert, const std::string &host) {
    if (!cert || host.empty()) {
      return false;
    }
    if (X509_check_ip_asc(cert, host.c_str(), 0) == 1) {
      return true;
    }
    return X509_check_host(cert, host.c_str(), host.size(), 0, nullptr) == 1;
  }

#ifdef _WIN32
  /**
   * 用 Windows 的憑證鏈引擎驗（不驗主機名稱，那一項由 cert_matches_host 做）。不直接把 ROOT 憑證庫倒進
   * OpenSSL：Windows 的根憑證是用到才下載的，沒用過的根不在庫裡，倒進去會讓公開憑證被當成自簽而走釘選，
   * 憑證一換（Cloudflare 約三個月一次）就永遠連不上。
   */
  inline bool windows_chain_trusted(STACK_OF(X509) *chain) {
    if (!chain || sk_X509_num(chain) < 1) {
      return false;
    }
    HCERTSTORE mem = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (!mem) {
      return false;
    }
    PCCERT_CONTEXT leaf = nullptr;
    bool ok = true;
    for (int i = 0; ok && i < sk_X509_num(chain); i++) {
      unsigned char *der = nullptr;
      const int der_len = i2d_X509(sk_X509_value(chain, i), &der);
      if (der_len <= 0) {
        ok = false;
        break;
      }
      if (!CertAddEncodedCertificateToStore(mem, X509_ASN_ENCODING, der, static_cast<DWORD>(der_len),
                                            CERT_STORE_ADD_ALWAYS, i == 0 ? &leaf : nullptr)) {
        ok = false;
      }
      OPENSSL_free(der);
    }

    PCCERT_CHAIN_CONTEXT chain_ctx = nullptr;
    if (ok && leaf) {
      CERT_CHAIN_PARA para = {};
      para.cbSize = sizeof(para);
      char usage_server_auth[] = szOID_PKIX_KP_SERVER_AUTH;
      LPSTR usages[] = {usage_server_auth};
      para.RequestedUsage.dwType = USAGE_MATCH_TYPE_OR;
      para.RequestedUsage.Usage.cUsageIdentifier = 1;
      para.RequestedUsage.Usage.rgpszUsageIdentifier = usages;
      ok = CertGetCertificateChain(nullptr, leaf, nullptr, mem, &para, 0, nullptr, &chain_ctx) && chain_ctx;
    } else {
      ok = false;
    }

    if (ok) {
      SSL_EXTRA_CERT_CHAIN_POLICY_PARA extra = {};
      extra.cbSize = sizeof(extra);
      extra.dwAuthType = AUTHTYPE_SERVER;
      extra.fdwChecks = 0x00001000;  // SECURITY_FLAG_IGNORE_CERT_CN_INVALID：名稱另外驗
      extra.pwszServerName = nullptr;
      CERT_CHAIN_POLICY_PARA policy = {};
      policy.cbSize = sizeof(policy);
      policy.pvExtraPolicyPara = &extra;
      CERT_CHAIN_POLICY_STATUS status = {};
      status.cbSize = sizeof(status);
      ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain_ctx, &policy, &status) &&
           status.dwError == 0;
    }

    if (chain_ctx) {
      CertFreeCertificateChain(chain_ctx);
    }
    if (leaf) {
      CertFreeCertificateContext(leaf);
    }
    CertCloseStore(mem, 0);
    return ok;
  }
#endif

#ifndef _WIN32
  /**
   * 載入系統的根憑證。OpenSSL 的預設位置是編譯時寫死的（OPENSSLDIR）：靜態連結的可攜版拿到別的發行版跑時，
   * 那個位置可能不存在（例如在 Ubuntu 建的是 /usr/lib/ssl，Arch、Fedora 沒有這個目錄）。找不到根憑證的話
   * 公開憑證會被當成自簽而釘選指紋，憑證一換（約三個月一次）就永遠連不上，所以預設位置不存在時改找
   * 各發行版常見的位置。SSL_CERT_FILE／SSL_CERT_DIR 由 OpenSSL 自己處理，有設就不會走到後面。
   */
  inline void load_system_roots(SSL_CTX *ctx) {
    SSL_CTX_set_default_verify_paths(ctx);
    std::error_code ec;
    const char *env_file = std::getenv(X509_get_default_cert_file_env());
    const char *env_dir = std::getenv(X509_get_default_cert_dir_env());
    if ((env_file && *env_file) || (env_dir && *env_dir)) {
      return;
    }
    if (std::filesystem::is_regular_file(X509_get_default_cert_file(), ec) ||
        std::filesystem::is_directory(X509_get_default_cert_dir(), ec)) {
      return;
    }
    static const char *const kBundles[] = {
      "/etc/ssl/certs/ca-certificates.crt",  // Debian、Ubuntu、Arch
      "/etc/pki/tls/certs/ca-bundle.crt",  // Fedora、RHEL
      "/etc/ssl/ca-bundle.pem",  // openSUSE
      "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // CentOS、RHEL
      "/etc/ssl/cert.pem",  // Alpine、Arch
    };
    for (const char *bundle : kBundles) {
      if (std::filesystem::is_regular_file(bundle, ec) && SSL_CTX_load_verify_locations(ctx, bundle, nullptr) == 1) {
        return;
      }
    }
    if (std::filesystem::is_directory("/etc/ssl/certs", ec)) {
      SSL_CTX_load_verify_locations(ctx, nullptr, "/etc/ssl/certs");
    }
  }
#endif

  // ============================================================
  // 連線
  // ============================================================

  struct options_t {
    std::string host;  ///< relay 的主機名稱（SNI 與名稱驗證用）
    uint16_t port = 443;  ///< 釘選鍵的一部分
    std::string label;  ///< log 裡代表這台 relay 的字（呼叫端給遮過的名稱）
    std::filesystem::path pin_file;  ///< 釘選檔；空的＝自簽憑證一律拒絕
    bool use_system_roots = true;  ///< 測試可以關掉，只信任 extra_roots
    std::vector<X509 *> extra_roots;  ///< 額外信任的根憑證（單元測試用；不取得擁有權）
    log_fn log;
  };

  /**
   * 一條 TLS 連線。handshake() 之後 send() 與 recv() 可以各自在不同執行緒同時呼叫
   * （send 對 send、recv 對 recv 仍然要各自排隊：send 內部有鎖，recv 只能有一條執行緒）。
   * 不擁有 socket：關 socket 是呼叫端的事。
   */
  class Connection {
  public:
    explicit Connection(socket_t sock, int recv_timeout_ms = 5000):
        _sock(sock),
        _recv_timeout_ms(recv_timeout_ms) {}

    ~Connection() {
      close();
    }

    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;

    /// TLS 握手＋憑證驗證。socket 這時還是阻塞的（逾時用呼叫端設的 SO_RCVTIMEO）；成功後改成非阻塞。
    bool handshake(const options_t &opt) {
      const sigpipe_guard_t no_sigpipe;
      auto say = [&](bool warn, const std::string &msg) {
        if (opt.log) {
          opt.log(warn, msg);
        }
      };

      _log = opt.log;
      _ctx = SSL_CTX_new(TLS_client_method());
      if (!_ctx) {
        return false;
      }
      SSL_CTX_set_min_proto_version(_ctx, TLS1_2_VERSION);
      // 握手時不讓 OpenSSL 直接擋（自簽的要走釘選）；它仍然會驗，結果在握手後用 SSL_get_verify_result 讀
      SSL_CTX_set_verify(_ctx, SSL_VERIFY_NONE, nullptr);
      // 重試 SSL_write 時緩衝區位址可以不同（呼叫端的 thread_local 緩衝區不會動，但不必綁死這個前提）
      SSL_CTX_set_mode(_ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#ifndef _WIN32
      if (opt.use_system_roots) {
        load_system_roots(_ctx);
      }
#endif
      if (!opt.extra_roots.empty()) {
        X509_STORE *store = SSL_CTX_get_cert_store(_ctx);
        for (X509 *root : opt.extra_roots) {
          if (root) {
            X509_STORE_add_cert(store, root);
          }
        }
      }

      _ssl = SSL_new(_ctx);
      if (!_ssl) {
        free_ssl();
        return false;
      }
      SSL_set_fd(_ssl, static_cast<int>(_sock));
      SSL_set_tlsext_host_name(_ssl, opt.host.c_str());  // SNI（Cloudflare 需要）

      ERR_clear_error();
      const int connect_rc = SSL_connect(_ssl);
      if (connect_rc <= 0) {
        // 對方直接斷線（SSL_ERROR_SYSCALL）時錯誤佇列是空的，ERR_reason_error_string 回 NULL，不可直接印
        const int ssl_error = SSL_get_error(_ssl, connect_rc);
        const unsigned long err = ERR_get_error();
        const char *reason = err ? ERR_reason_error_string(err) : nullptr;
        char buf[64];
        std::snprintf(buf, sizeof(buf), " (ssl_error=%d, err=0x%lx)", ssl_error, err);
        say(true, std::string("TLS handshake failed: ") +
                    (reason ? reason : "no OpenSSL error (peer closed or socket error)") + buf);
        free_ssl();
        return false;
      }

      X509 *leaf = SSL_get1_peer_certificate(_ssl);
      if (!leaf) {
        say(true, "relay " + opt.label + " presented no certificate; rejecting");
        free_ssl();
        return false;
      }
      bool system_trusted = SSL_get_verify_result(_ssl) == X509_V_OK;
#ifdef _WIN32
      if (!system_trusted && opt.use_system_roots) {
        system_trusted = windows_chain_trusted(SSL_get_peer_cert_chain(_ssl));
      }
#endif
      const bool hostname_ok = cert_matches_host(leaf, opt.host);
      const std::string fingerprint = cert_sha256_hex(leaf);
      X509_free(leaf);

      const verdict_e verdict = evaluate(pin_key(opt.host, opt.port), system_trusted, hostname_ok,
                                         fingerprint, opt.pin_file);
      const std::string fp_short = fingerprint.substr(0, 16) + "..";
      switch (verdict) {
        case verdict_e::trusted:
          say(false, "relay " + opt.label + " certificate verified (system trust store, host name matches)");
          break;
        case verdict_e::pinned_first_use:
          say(true, "relay " + opt.label + " uses a non-public certificate; pinned on first use (sha256 " + fp_short + ")");
          break;
        case verdict_e::pinned_match:
          say(false, "relay " + opt.label + " certificate matches the pinned fingerprint (sha256 " + fp_short + ")");
          break;
        case verdict_e::reject_hostname:
          say(true, "relay " + opt.label + " certificate is not issued for this host name; rejecting");
          break;
        case verdict_e::reject_pin_mismatch:
          say(true, "relay " + opt.label + " certificate changed (sha256 " + fp_short +
                      " does not match the pinned one); rejecting. If the relay certificate was replaced on purpose, "
                      "delete its line from the pin file and restart");
          break;
        case verdict_e::reject_downgrade:
          say(true, "relay " + opt.label + " used to present a publicly trusted certificate and now presents one "
                      "that cannot be verified (sha256 " + fp_short + "); rejecting. If this is intended, delete its "
                      "line from the pin file and restart");
          break;
        case verdict_e::reject_no_store:
          say(true, "relay " + opt.label + " certificate is not trusted by the system and the pin file is not "
                      "usable; rejecting");
          break;
      }
      if (!accepted(verdict)) {
        SSL_shutdown(_ssl);
        free_ssl();
        return false;
      }

      set_nonblocking();
      return true;
    }

    /// 送完整個緩衝區才回來（回 len）；失敗回 ≤0。內部排隊，可以多條執行緒呼叫。
    int send(const void *data, int len) {
      const sigpipe_guard_t no_sigpipe;
      std::lock_guard<std::mutex> writer(_write_mtx);
      std::unique_lock<std::mutex> lock(_ssl_mtx);
      // 讀的那邊剛才因為「有一筆寫到一半」在等：先讓它讀一輪，連續送的時候才不會把它餓死
      _cv.wait(lock, [this] {
        return !_reader_blocked || !_ssl;
      });
      for (;;) {
        if (!_ssl) {
          end_pending_write();
          return -1;
        }
        ERR_clear_error();
        const int n = SSL_write(_ssl, data, len);
        if (n > 0) {
          end_pending_write();
          return n;  // 沒開 PARTIAL_WRITE：成功就是整個緩衝區
        }
        const int err = SSL_get_error(_ssl, n);
        if (err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_WANT_READ) {
          report_io_error("write", err);
          end_pending_write();
          return n < 0 ? n : -1;
        }
        // TCP 送出緩衝區滿了，這一筆只寫了一部分。等 socket 時不持鎖；這段時間讀的那邊不可以呼叫 SSL_read
        // （見 recv() 的說明），所以立旗標。一秒一輪只是為了看 close()。
        _write_pending = true;
        lock.unlock();
        const int rc = wait_socket(err == SSL_ERROR_WANT_WRITE, 1000);
        lock.lock();
        if (rc < 0) {
          end_pending_write();
          return -1;
        }
      }
    }

    /// 收到資料回 >0；對方正常關閉回 0；逾時或錯誤回 -1（用 last_recv_timed_out() 分辨）。只能一條執行緒呼叫。
    int recv(void *buf, int len) {
      const sigpipe_guard_t no_sigpipe;  // SSL_read 也會寫（KeyUpdate 的回應、警示）
      _recv_timed_out = false;
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(_recv_timeout_ms.load(std::memory_order_relaxed));
      std::unique_lock<std::mutex> lock(_ssl_mtx);
      for (;;) {
        // 有一筆寫到一半（等 TCP 送出緩衝區）的時候不可以 SSL_read：這時如果收到對方的 KeyUpdate，
        // OpenSSL 會在 SSL_read 裡面直接回一筆 KeyUpdate，跟寫到一半的那筆撞在一起（SSL_R_BAD_LENGTH），
        // 整條連線就壞了。等那一筆寫完再讀；逾時照算。
        if (_write_pending) {
          _reader_blocked = true;
          _deferred_reads.fetch_add(1, std::memory_order_relaxed);
          const bool ready = _cv.wait_until(lock, deadline, [this] {
            return !_write_pending || !_ssl;
          });
          if (!ready) {
            _reader_blocked = false;
            _cv.notify_all();
            _recv_timed_out = true;
            return -1;
          }
        }
        if (!_ssl) {
          _reader_blocked = false;
          _cv.notify_all();
          return -1;
        }
        ERR_clear_error();
        const int n = SSL_read(_ssl, buf, len);
        const int err = n > 0 ? SSL_ERROR_NONE : SSL_get_error(_ssl, n);
        if (_reader_blocked) {
          _reader_blocked = false;
          _cv.notify_all();
        }
        if (n > 0) {
          return n;
        }
        if (err == SSL_ERROR_ZERO_RETURN) {
          return 0;
        }
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
          report_io_error("read", err);
          return -1;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now()
        ).count();
        if (remaining <= 0) {
          _recv_timed_out = true;
          return -1;
        }
        lock.unlock();
        const int rc = wait_socket(err == SSL_ERROR_WANT_WRITE, static_cast<int>(remaining));
        lock.lock();
        if (rc < 0) {
          return -1;
        }
      }
    }

    /// 上一次 recv() 回 -1 是不是因為逾時（不是連線斷了）。跟 recv() 同一條執行緒呼叫。
    bool last_recv_timed_out() const {
      return _recv_timed_out;
    }

    void set_recv_timeout(int ms) {
      _recv_timeout_ms.store(ms, std::memory_order_relaxed);
    }

    /// 讀的那邊因為「有一筆寫到一半」而等待的次數（測試用來確認這條路有走到）
    uint64_t deferred_reads() const {
      return _deferred_reads.load(std::memory_order_relaxed);
    }

    /// 送 close_notify 並釋放 TLS 狀態（不關 socket）。之後 send／recv 都回 -1。
    void close() {
      const sigpipe_guard_t no_sigpipe;  // SSL_shutdown 會送 close_notify
      std::lock_guard<std::mutex> lock(_ssl_mtx);
      if (_ssl) {
        ERR_clear_error();
        SSL_shutdown(_ssl);
      }
      free_ssl();
      _cv.notify_all();
    }

  private:
    /// 一筆 send 結束（成功或失敗）：讓等著的 recv 繼續。持有 _ssl_mtx 時呼叫。
    void end_pending_write() {
      if (_write_pending) {
        _write_pending = false;
        _cv.notify_all();
      }
    }

    /// 連線壞掉時留一行原因（SSL_get_error 的值＋這條執行緒的 OpenSSL 錯誤佇列）。在出錯的那條執行緒呼叫。
    void report_io_error(const char *op, int ssl_error) {
      if (!_log) {
        return;
      }
      const unsigned long err = ERR_peek_error();
      const char *reason = err ? ERR_reason_error_string(err) : nullptr;
#ifdef _WIN32
      const int sock_err = WSAGetLastError();
#else
      const int sock_err = errno;
#endif
      char buf[96];
      std::snprintf(buf, sizeof(buf), " (ssl_error=%d, err=0x%lx, socket_error=%d)", ssl_error, err, sock_err);
      _log(true, std::string("TLS ") + op + " failed: " + (reason ? reason : "connection closed or socket error") + buf);
    }

    void free_ssl() {
      if (_ssl) {
        SSL_free(_ssl);
        _ssl = nullptr;
      }
      if (_ctx) {
        SSL_CTX_free(_ctx);
        _ctx = nullptr;
      }
    }

    void set_nonblocking() {
#ifdef _WIN32
      u_long on = 1;
      ioctlsocket(_sock, FIONBIO, &on);
#else
      const int flags = fcntl(_sock, F_GETFL, 0);
      if (flags >= 0) {
        fcntl(_sock, F_SETFL, flags | O_NONBLOCK);
      }
#endif
    }

    /// 等 socket 可讀（或可寫）。回 >0 可以了、0 逾時、<0 錯誤。
    int wait_socket(bool for_write, int timeout_ms) {
#ifdef _WIN32
      fd_set set;
      FD_ZERO(&set);
      FD_SET(_sock, &set);
      fd_set except;
      FD_ZERO(&except);
      FD_SET(_sock, &except);
      timeval tv;
      tv.tv_sec = timeout_ms / 1000;
      tv.tv_usec = (timeout_ms % 1000) * 1000;
      const int rc = ::select(0, for_write ? nullptr : &set, for_write ? &set : nullptr, &except, &tv);
      if (rc == SOCKET_ERROR) {
        return -1;
      }
      return rc;
#else
      pollfd pfd = {_sock, static_cast<short>(for_write ? POLLOUT : POLLIN), 0};
      const int rc = ::poll(&pfd, 1, timeout_ms);
      if (rc < 0) {
        return errno == EINTR ? 0 : -1;
      }
      return rc;
#endif
    }

    socket_t _sock;
    SSL_CTX *_ctx = nullptr;
    SSL *_ssl = nullptr;
    std::mutex _ssl_mtx;  ///< 每一次 SSL_* 呼叫都在這把鎖裡；等 socket 時不持有
    std::condition_variable _cv;  ///< 配 _ssl_mtx：_write_pending／_reader_blocked 變了、或連線關了
    bool _write_pending = false;  ///< 有一筆 SSL_write 回了 WANT_*、還沒重試完（_ssl_mtx 保護）
    bool _reader_blocked = false;  ///< recv 正因為 _write_pending 在等（_ssl_mtx 保護）
    std::atomic<uint64_t> _deferred_reads {0};
    std::mutex _write_mtx;  ///< 一次只有一個 send()：WANT_WRITE 之後必須由同一筆資料重試
    std::atomic<int> _recv_timeout_ms;
    log_fn _log;  ///< handshake() 時記下來，之後不再改
    bool _recv_timed_out = false;
  };

}  // namespace relay_tls
