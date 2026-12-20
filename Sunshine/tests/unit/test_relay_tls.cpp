/**
 * @file tests/unit/test_relay_tls.cpp
 * @brief §RELAY-TLS：relay 的 wss 憑證驗證與同時讀寫（src/relay_tls.h）。
 *
 * 在 127.0.0.1 開假的 relay（測試自己產生憑證）：
 *   - 有效：測試 CA 簽的、名稱相符 → 通過，記一筆 system
 *   - 自簽：第一次釘選、第二次比對、換憑證拒絕；沒有釘選檔時拒絕
 *   - 主機名不符：CA 簽的但名稱是別台 → 拒絕，也不會被拿去釘選
 *   - 讀寫：一條執行緒送、一條執行緒收，對方不斷要求換金鑰（KeyUpdate），資料要一個位元組都不差
 *   - 對方不收：有一筆寫到一半時，收的那邊回逾時（不是斷線）；對方恢復、連線被關、對方不見時卡住的 send 都要回來
 *   - 分段讀取：照 relay.cpp 的 ws_recv_frame 那樣一段一段讀，一筆 frame 的中間不可以逾時
 *
 * DISABLED_ 的兩項要手動跑（--gtest_also_run_disabled_tests --gtest_filter=...）：
 *   - DISABLED_Soak10Min：同一個讀寫測試跑 10 分鐘
 *   - DISABLED_LivePublicHost：連一台公開網站，確認系統信任庫那條路在這台機器上是通的（要能上網）
 */
#include "../tests_common.h"

#include <src/relay_tls.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <thread>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/rand.h>

#ifndef _WIN32
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #define closesocket(fd) (::close(fd))
  #define INVALID_SOCKET (-1)
#endif

namespace {
  using relay_tls::socket_t;
  using relay_tls::verdict_e;

  struct NetInit {
    NetInit() {
#ifdef _WIN32
      WSADATA wsa;
      WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    }
  };
  NetInit g_net_init;

  // ---------- 憑證 ----------

  struct Identity {
    EVP_PKEY *key = nullptr;
    X509 *cert = nullptr;

    Identity() = default;
    Identity(const Identity &) = delete;
    Identity &operator=(const Identity &) = delete;
    ~Identity() {
      X509_free(cert);
      EVP_PKEY_free(key);
    }
  };

  void add_ext(X509 *cert, X509 *issuer, int nid, const char *value) {
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION *ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    ASSERT_NE(ext, nullptr) << "extension " << nid << " = " << value;
    X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
  }

  /// issuer 是 nullptr＝自簽。san 例如 "DNS:relay.test" 或 "IP:127.0.0.1"；空字串＝不加。
  std::unique_ptr<Identity> make_identity(const char *cn, const char *san, const Identity *issuer, bool is_ca) {
    auto id = std::make_unique<Identity>();
    id->key = EVP_EC_gen("P-256");
    id->cert = X509_new();
    EXPECT_NE(id->key, nullptr);
    X509_set_version(id->cert, 2);
    unsigned char serial[8];
    RAND_bytes(serial, sizeof(serial));
    serial[0] &= 0x7F;
    BIGNUM *bn = BN_bin2bn(serial, sizeof(serial), nullptr);
    BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(id->cert));
    BN_free(bn);
    X509_gmtime_adj(X509_getm_notBefore(id->cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(id->cert), 24 * 3600);
    X509_set_pubkey(id->cert, id->key);
    X509_NAME *name = X509_get_subject_name(id->cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(cn), -1, -1, 0);
    X509_set_issuer_name(id->cert, issuer ? X509_get_subject_name(issuer->cert) : name);
    X509 *issuer_cert = issuer ? issuer->cert : id->cert;
    add_ext(id->cert, issuer_cert, NID_basic_constraints, is_ca ? "critical,CA:TRUE" : "CA:FALSE");
    if (is_ca) {
      add_ext(id->cert, issuer_cert, NID_key_usage, "critical,keyCertSign,cRLSign");
    } else {
      add_ext(id->cert, issuer_cert, NID_ext_key_usage, "serverAuth");
    }
    if (san && *san) {
      add_ext(id->cert, issuer_cert, NID_subject_alt_name, san);
    }
    EXPECT_GT(X509_sign(id->cert, issuer ? issuer->key : id->key, EVP_sha256()), 0);
    return id;
  }

  // ---------- 假 relay ----------

  /**
   * 127.0.0.1 上的 TLS 伺服器，一次服務一條連線。握手完成後把收到的位元組原樣送回去；
   * key_update_every > 0 時每送回這麼多筆就要求對方換金鑰（對方的讀取端得回一筆 KeyUpdate）。
   * 解構時會關掉正在服務的連線。
   */
  class FakeRelay {
  public:
    FakeRelay(const Identity &id, int key_update_every = 0):
        _key_update_every(key_update_every) {
      _ctx = SSL_CTX_new(TLS_server_method());
      SSL_CTX_set_mode(_ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
      SSL_CTX_use_certificate(_ctx, id.cert);
      SSL_CTX_use_PrivateKey(_ctx, id.key);
      _listen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = 0;
      ::bind(_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
      ::listen(_listen, 4);
      socklen_t len = sizeof(addr);
      ::getsockname(_listen, reinterpret_cast<sockaddr *>(&addr), &len);
      _port = ntohs(addr.sin_port);
      _thread = std::thread([this] {
        serve();
      });
    }

    ~FakeRelay() {
      _stop = true;
      {
        // 正在服務的那條連線：關掉它，serve() 才會從 SSL_read 回來（Windows 上 shutdown 叫不醒阻塞中的 recv）
        std::lock_guard<std::mutex> l(_client_mtx);
        if (_client != INVALID_SOCKET) {
#ifdef _WIN32
          closesocket(_client);
          _client = INVALID_SOCKET;
#else
          // 只 shutdown，由 serve() 自己關：這裡先關的話，下面那個新 socket 會拿到同一個 fd 編號，
          // serve() 就讀到那條不會有資料的連線，整個測試程式停在 join()（12-20 實際卡住過）
          ::shutdown(_client, SHUT_RDWR);
#endif
        }
      }
      // 叫醒 accept：自己連一下
      socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(_port);
      ::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
      closesocket(s);
      _thread.join();
      closesocket(_listen);
      SSL_CTX_free(_ctx);
    }

    uint16_t port() const {
      return _port;
    }
    uint64_t key_updates() const {
      return _key_updates;
    }

    /// sndbuf > 0：把送出緩衝區縮小，讓 SSL_write 常常只寫得出一部分
    socket_t connect_client(int sndbuf = 0) const {
      socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      if (sndbuf > 0) {
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
      }
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(_port);
      if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
      }
      int on = 1;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof(on));
#ifdef _WIN32
      DWORD tv = 5000;
      setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#else
      timeval tv = {5, 0};
      setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
      return s;
    }

  private:
    void serve() {
#ifndef _WIN32
      // 連線被 shutdown 之後還可能送 TLS 結束訊息。只擋這條執行緒的 SIGPIPE，不設成整個行程忽略：
      // 產品端碰到斷線不可以被 SIGPIPE 結束，那是別的測試要驗的
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGPIPE);
      pthread_sigmask(SIG_BLOCK, &set, nullptr);
#endif
      while (!_stop) {
        socket_t c = ::accept(_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
          break;
        }
        if (_stop) {
          closesocket(c);
          break;
        }
        {
          std::lock_guard<std::mutex> l(_client_mtx);
          _client = c;
        }
        SSL *ssl = SSL_new(_ctx);
        SSL_set_fd(ssl, static_cast<int>(c));
        if (SSL_accept(ssl) > 0) {
          echo_loop(ssl, c);
          SSL_shutdown(ssl);
        }
        SSL_free(ssl);
        {
          std::lock_guard<std::mutex> l(_client_mtx);
          if (_client != INVALID_SOCKET) {
            closesocket(c);
            _client = INVALID_SOCKET;
          }
        }
      }
    }

    /// 回音：非阻塞、單執行緒。對方送得比收得快時先存著（上限 1 MB，超過就暫停讀），所以不會跟對方互相卡死。
    void echo_loop(SSL *ssl, socket_t c) {
#ifdef _WIN32
      u_long nb = 1;
      ioctlsocket(c, FIONBIO, &nb);
#else
      fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
#endif
      std::vector<unsigned char> queue;  // 等著送回去的位元組
      size_t off = 0;
      int retry_len = 0;  // 上一次 SSL_write 回 WANT_* 時的長度：重試要用同樣的長度
      int echoed = 0;
      std::vector<unsigned char> buf(16384);
      while (!_stop) {
        bool progress = false;
        while (off < queue.size()) {
          const int len = retry_len ? retry_len : static_cast<int>(std::min<size_t>(queue.size() - off, 4096));
          const int n = SSL_write(ssl, queue.data() + off, len);
          if (n > 0) {
            off += static_cast<size_t>(n);
            retry_len = 0;
            progress = true;
            if (_key_update_every > 0 && ++echoed % _key_update_every == 0 &&
                SSL_key_update(ssl, SSL_KEY_UPDATE_REQUESTED) == 1) {
              _key_updates++;
            }
            continue;
          }
          const int err = SSL_get_error(ssl, n);
          if (err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_WANT_READ) {
            return;
          }
          retry_len = len;
          break;
        }
        if (off == queue.size()) {
          queue.clear();
          off = 0;
        }
        if (queue.size() - off < 1024 * 1024) {
          const int n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
          if (n > 0) {
            queue.insert(queue.end(), buf.begin(), buf.begin() + n);
            continue;
          }
          const int err = SSL_get_error(ssl, n);
          if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
            return;
          }
        }
        if (!progress) {
          fd_set rd;
          fd_set wr;
          FD_ZERO(&rd);
          FD_ZERO(&wr);
          FD_SET(c, &rd);
          if (off < queue.size()) {
            FD_SET(c, &wr);
          }
          timeval tv = {0, 20000};
          ::select(static_cast<int>(c) + 1, &rd, &wr, nullptr, &tv);
        }
      }
    }

    int _key_update_every;
    SSL_CTX *_ctx = nullptr;
    socket_t _listen = INVALID_SOCKET;
    socket_t _client = INVALID_SOCKET;
    std::mutex _client_mtx;
    uint16_t _port = 0;
    std::atomic<bool> _stop {false};
    std::atomic<uint64_t> _key_updates {0};
    std::thread _thread;
  };

  // ---------- 共用 ----------

  class RelayTls: public ::testing::Test {
  protected:
    void SetUp() override {
      unsigned char rnd[6];
      RAND_bytes(rnd, sizeof(rnd));
      char name[64];
      std::snprintf(name, sizeof(name), "viple_relay_tls_%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
      dir = std::filesystem::temp_directory_path() / name;
      std::filesystem::create_directories(dir);
      pin_file = dir / "relay_tls_pins.txt";
      // §REVIEW-1215 R020 的「本行程內曾經系統信任」記在全域集合；每個測試都是新的開始，不能沿用前一個測試留下的
      {
        std::lock_guard<std::mutex> lock(relay_tls::pin_mutex());
        relay_tls::system_verified_keys().clear();
      }
      ca = make_identity("Viple Test CA", "", nullptr, true);
    }

    void TearDown() override {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }

    relay_tls::options_t options(const std::string &host) {
      relay_tls::options_t opt;
      opt.host = host;
      opt.port = 443;  // 釘選鍵用固定的埠：每個假 relay 的實際埠都不同，這樣才測得到「同一台換了憑證」
      opt.label = "<test>";
      opt.pin_file = pin_file;
      opt.use_system_roots = true;  // Windows 上也順便走一次系統憑證鏈引擎（測試 CA 不在裡面，要回「不信任」）
      opt.extra_roots = {ca->cert};
      opt.log = [this](bool warn, const std::string &msg) {
        std::lock_guard<std::mutex> l(log_mtx);  // 讀寫測試裡 log 可能來自兩條執行緒
        log += (warn ? "W:" : "I:") + msg + "\n";
      };
      return opt;
    }

    /// 連到假 relay 做握手＋驗證；回是否通過
    bool try_connect(const FakeRelay &relay, const relay_tls::options_t &opt) {
      socket_t s = relay.connect_client();
      if (s == INVALID_SOCKET) {
        ADD_FAILURE() << "connect to fake relay failed";
        return false;
      }
      bool ok;
      {
        relay_tls::Connection conn(s);
        ok = conn.handshake(opt);
        if (ok) {
          // 通過的連線要真的能用
          const char ping[] = "ping";
          EXPECT_EQ(conn.send(ping, 4), 4);
          char back[4] = {};
          int got = 0;
          while (got < 4) {
            const int n = conn.recv(back + got, 4 - got);
            if (n <= 0) {
              break;
            }
            got += n;
          }
          EXPECT_EQ(got, 4);
          EXPECT_EQ(std::memcmp(back, ping, 4), 0);
        }
      }
      closesocket(s);
      return ok;
    }

    std::map<std::string, std::string> pins() {
      std::lock_guard<std::mutex> lock(relay_tls::pin_mutex());
      return relay_tls::pins_load(pin_file);
    }

    void read_write(int seconds);

    std::filesystem::path dir;
    std::filesystem::path pin_file;
    std::unique_ptr<Identity> ca;
    std::string log;
    std::mutex log_mtx;
  };

  const std::string kFpA(64, 'a');
  const std::string kFpB(64, 'b');

  // ============================================================
  // 規則（不連線）
  // ============================================================

  TEST_F(RelayTls, RuleSystemTrustedNeedsMatchingHostName) {
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", true, false, kFpA, pin_file), verdict_e::reject_hostname);
    EXPECT_TRUE(pins().empty());  // 名稱不符的憑證不留任何記錄
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", true, true, kFpA, pin_file), verdict_e::trusted);
    EXPECT_EQ(pins()["relay.test:443"], "system");
  }

  TEST_F(RelayTls, RuleSelfSignedIsPinnedOnFirstUse) {
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", false, false, kFpA, pin_file), verdict_e::pinned_first_use);
    EXPECT_EQ(pins()["relay.test:443"], kFpA);
    // 釘選比的是憑證本身，名稱符不符合都不影響
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", false, true, kFpA, pin_file), verdict_e::pinned_match);
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", false, false, kFpB, pin_file), verdict_e::reject_pin_mismatch);
    EXPECT_EQ(pins()["relay.test:443"], kFpA);  // 被拒絕的不會蓋掉原本的
    // 別的埠、別的主機各自獨立
    EXPECT_EQ(relay_tls::evaluate("relay.test:8443", false, false, kFpB, pin_file), verdict_e::pinned_first_use);
    EXPECT_EQ(relay_tls::evaluate("other.test:443", false, false, kFpB, pin_file), verdict_e::pinned_first_use);
    EXPECT_EQ(pins().size(), 3u);
  }

  TEST_F(RelayTls, RuleNoDowngradeFromSystemTrust) {
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", true, true, kFpA, pin_file), verdict_e::trusted);
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", false, true, kFpB, pin_file), verdict_e::reject_downgrade);
    EXPECT_EQ(pins()["relay.test:443"], "system");
    // 反方向可以：原本自簽、後來換成公開憑證
    EXPECT_EQ(relay_tls::evaluate("self.test:443", false, false, kFpA, pin_file), verdict_e::pinned_first_use);
    EXPECT_EQ(relay_tls::evaluate("self.test:443", true, true, kFpB, pin_file), verdict_e::trusted);
    EXPECT_EQ(pins()["self.test:443"], "system");
  }

  TEST_F(RelayTls, RuleSelfSignedWithoutPinFileIsRejected) {
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", false, true, kFpA, {}), verdict_e::reject_no_store);
    // 系統信任的不需要釘選檔
    EXPECT_EQ(relay_tls::evaluate("relay.test:443", true, true, kFpA, {}), verdict_e::trusted);
    // 上面那行讓 relay.test:443 在這個行程裡記成系統信任過（§REVIEW-1215 R020），之後它驗不過一律是降級；
    // 下面換一個鍵，才測得到「沒有地方釘選」這條路
    // 釘選檔寫不進去（路徑是一個目錄）也一樣拒絕
    EXPECT_EQ(relay_tls::evaluate("self.test:443", false, true, kFpA, dir), verdict_e::reject_no_store);
    // 指紋不是 64 個十六進位字元（算不出來）也拒絕
    EXPECT_EQ(relay_tls::evaluate("self.test:443", false, true, "", pin_file), verdict_e::reject_no_store);
  }

  TEST_F(RelayTls, PinFileIgnoresBrokenLines) {
    {
      std::ofstream out(pin_file);
      out << "# comment\r\n"
          << "good.test:443 " << kFpA << "\r\n"
          << "sys.test:443 system\n"
          << "short.test:443 abcdef\n"
          << "upper.test:443 " << std::string(64, 'A') << "\n"
          << "nospace\n"
          << "\n";
    }
    auto p = pins();
    EXPECT_EQ(p.size(), 2u);
    EXPECT_EQ(p["good.test:443"], kFpA);
    EXPECT_EQ(p["sys.test:443"], "system");
    EXPECT_EQ(relay_tls::pin_key("Relay.TEST", 8443), "relay.test:8443");
  }

  // ============================================================
  // 三個假 relay
  // ============================================================

  TEST_F(RelayTls, ValidCertificateIsAccepted) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    FakeRelay relay(*leaf);
    EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
    EXPECT_EQ(pins()["relay.test:443"], "system");
    EXPECT_NE(log.find("certificate verified"), std::string::npos) << log;
    // 連第二次也一樣
    EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
  }

  TEST_F(RelayTls, ValidCertificateForIpAddress) {
    auto leaf = make_identity("relay", "IP:127.0.0.1", ca.get(), false);
    FakeRelay relay(*leaf);
    EXPECT_TRUE(try_connect(relay, options("127.0.0.1"))) << log;
    EXPECT_EQ(pins()["127.0.0.1:443"], "system");
  }

  TEST_F(RelayTls, HostNameMismatchIsRejected) {
    auto leaf = make_identity("other.test", "DNS:other.test", ca.get(), false);
    FakeRelay relay(*leaf);
    EXPECT_FALSE(try_connect(relay, options("relay.test"))) << log;
    EXPECT_TRUE(pins().empty());  // 沒有被拿去釘選
    EXPECT_NE(log.find("not issued for this host name"), std::string::npos) << log;
    // 重連也不會變成通過
    EXPECT_FALSE(try_connect(relay, options("relay.test"))) << log;
  }

  TEST_F(RelayTls, SelfSignedIsPinnedThenMustStayTheSame) {
    auto self_a = make_identity("my relay", "", nullptr, false);
    auto self_b = make_identity("my relay", "", nullptr, false);
    const std::string fp_a = relay_tls::cert_sha256_hex(self_a->cert);
    ASSERT_EQ(fp_a.size(), 64u);
    {
      FakeRelay relay(*self_a);
      EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
      EXPECT_NE(log.find("pinned on first use"), std::string::npos) << log;
      EXPECT_EQ(pins()["relay.test:443"], fp_a);
      log.clear();
      EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
      EXPECT_NE(log.find("matches the pinned fingerprint"), std::string::npos) << log;
    }
    {
      // 同一個 host:port 換了一張自簽憑證（＝有人冒充）
      FakeRelay imposter(*self_b);
      log.clear();
      EXPECT_FALSE(try_connect(imposter, options("relay.test"))) << log;
      EXPECT_NE(log.find("certificate changed"), std::string::npos) << log;
      EXPECT_EQ(pins()["relay.test:443"], fp_a);
    }
    {
      // 原本的憑證回來還是可以連
      FakeRelay relay(*self_a);
      EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
    }
  }

  TEST_F(RelayTls, SelfSignedWithoutPinFileIsRejected) {
    auto self = make_identity("my relay", "", nullptr, false);
    FakeRelay relay(*self);
    auto opt = options("relay.test");
    opt.pin_file.clear();
    EXPECT_FALSE(try_connect(relay, opt)) << log;
    EXPECT_NE(log.find("pin file is not usable"), std::string::npos) << log;
  }

  TEST_F(RelayTls, ImposterCannotReplaceTrustedRelay) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    auto self = make_identity("relay.test", "DNS:relay.test", nullptr, false);
    {
      FakeRelay relay(*leaf);
      EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
    }
    FakeRelay imposter(*self);
    log.clear();
    EXPECT_FALSE(try_connect(imposter, options("relay.test"))) << log;
    EXPECT_NE(log.find("used to present a publicly trusted certificate"), std::string::npos) << log;
    EXPECT_EQ(pins()["relay.test:443"], "system");
  }

  TEST_F(RelayTls, UntrustedCaIsTreatedAsSelfSigned) {
    // 別的 CA 簽的（不在信任清單）＝系統驗不過，走釘選；名稱不符也不影響（跟 Android 相同）
    auto other_ca = make_identity("Some Other CA", "", nullptr, true);
    auto leaf = make_identity("whatever", "DNS:whatever.test", other_ca.get(), false);
    FakeRelay relay(*leaf);
    EXPECT_TRUE(try_connect(relay, options("relay.test"))) << log;
    EXPECT_EQ(pins()["relay.test:443"], relay_tls::cert_sha256_hex(leaf->cert));
  }

  TEST_F(RelayTls, PlainTcpPeerFailsHandshake) {
    // 對方根本不是 TLS（直接關連線）：握手失敗、不當掉、有一行說明
    socket_t listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    ::listen(listener, 1);
    socklen_t len = sizeof(addr);
    ::getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len);
    std::thread closer([&] {
      socket_t c = ::accept(listener, nullptr, nullptr);
      closesocket(c);
    });
    socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_EQ(::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
    {
      relay_tls::Connection conn(s);
      EXPECT_FALSE(conn.handshake(options("relay.test")));
      EXPECT_EQ(conn.send("x", 1), -1);
      char c;
      EXPECT_EQ(conn.recv(&c, 1), -1);
      EXPECT_FALSE(conn.last_recv_timed_out());
    }
    closer.join();
    closesocket(s);
    closesocket(listener);
    EXPECT_NE(log.find("TLS handshake failed"), std::string::npos) << log;
  }

  // ============================================================
  // 逾時與斷線的分辨
  // ============================================================

  TEST_F(RelayTls, RecvTimeoutIsNotAClosedConnection) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    auto relay = std::make_unique<FakeRelay>(*leaf);
    socket_t s = relay->connect_client();
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;

      conn.set_recv_timeout(200);
      char c;
      const auto t0 = std::chrono::steady_clock::now();
      EXPECT_EQ(conn.recv(&c, 1), -1);
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      EXPECT_TRUE(conn.last_recv_timed_out());
      EXPECT_GE(waited, 150);
      EXPECT_LT(waited, 2000);

      // 逾時之後連線還能用
      EXPECT_EQ(conn.send("z", 1), 1);
      conn.set_recv_timeout(3000);
      EXPECT_EQ(conn.recv(&c, 1), 1);
      EXPECT_EQ(c, 'z');

      // 對方關掉：不是逾時
      relay.reset();
      const int n = conn.recv(&c, 1);
      EXPECT_LE(n, 0);
      EXPECT_FALSE(conn.last_recv_timed_out());
    }
    closesocket(s);
  }

  // ============================================================
  // 同時讀寫（對方不斷要求換金鑰）
  // ============================================================

  void RelayTls::read_write(int seconds) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    FakeRelay relay(*leaf, 20);  // 每送回 20 筆要求換一次金鑰
    socket_t s = relay.connect_client(2048);
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;
      conn.set_recv_timeout(100);  // 跟 RTSP 隧道期間一樣的短逾時：收的那邊大部分時間在等

      std::atomic<bool> stop {false};
      std::atomic<bool> failed {false};
      std::atomic<uint64_t> sent {0};
      std::atomic<uint64_t> received {0};
      std::atomic<uint64_t> frames {0};

      // 內容是位置的函式，收的那邊不必知道送的那邊怎麼切
      auto byte_at = [](uint64_t pos) {
        return static_cast<unsigned char>((pos * 131u + (pos >> 8) * 17u + (pos >> 16)) & 0xFF);
      };

      auto writer = [&](int id) {
        // 兩條送的執行緒搶同一條連線（串流的影像執行緒與 relay 執行緒）：每一筆要完整、不可交錯
        std::vector<unsigned char> frame;
        static std::mutex order;  // 位置要照送出的順序編號，所以「編號＋送」一起鎖
        uint64_t n = 0;
        while (!stop) {
          const size_t len = 1 + (static_cast<size_t>(id) * 977 + n * 389) % 1400;
          frame.resize(len);
          {
            std::lock_guard<std::mutex> l(order);
            const uint64_t base = sent.load();
            for (size_t i = 0; i < len; i++) {
              frame[i] = byte_at(base + i);
            }
            if (conn.send(frame.data(), static_cast<int>(len)) != static_cast<int>(len)) {
              failed = true;
              stop = true;
              return;
            }
            sent += len;
            frames++;
          }
          n++;
          // 不讓還沒收回來的量無限長大（假 relay 是單執行緒的回音）
          while (!stop && sent.load() - received.load() > 256 * 1024) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }
      };

      std::thread reader([&] {
        std::vector<unsigned char> buf(4096);
        for (;;) {
          const int n = conn.recv(buf.data(), static_cast<int>(buf.size()));
          if (n > 0) {
            const uint64_t base = received.load();
            for (int i = 0; i < n; i++) {
              if (buf[static_cast<size_t>(i)] != byte_at(base + static_cast<uint64_t>(i))) {
                failed = true;
                stop = true;
                return;
              }
            }
            received += static_cast<uint64_t>(n);
            continue;
          }
          if (n < 0 && conn.last_recv_timed_out()) {
            if (stop && received.load() >= sent.load()) {
              return;  // 送的都收回來了
            }
            continue;
          }
          failed = true;
          stop = true;
          return;
        }
      });
      std::thread w1(writer, 1);
      std::thread w2(writer, 2);

      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
      auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (!stop && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (std::chrono::steady_clock::now() >= next_report) {
          next_report += std::chrono::seconds(60);
          std::printf("  ... sent=%llu received=%llu frames=%llu key_updates=%llu\n",
                      static_cast<unsigned long long>(sent.load()), static_cast<unsigned long long>(received.load()),
                      static_cast<unsigned long long>(frames.load()), static_cast<unsigned long long>(relay.key_updates()));
          std::fflush(stdout);
        }
      }
      stop = true;
      w1.join();
      w2.join();
      reader.join();

      EXPECT_FALSE(failed.load()) << log;
      EXPECT_EQ(sent.load(), received.load());
      EXPECT_GT(frames.load(), 100u);
      EXPECT_GT(relay.key_updates(), 2u);
      // 「寫到一半時讀的那邊要等」這條路有走到（沒走到的話這個測試就沒有測到換金鑰與寫入相撞）
      EXPECT_GT(conn.deferred_reads(), 0u);
      std::printf("  read/write %d s: bytes=%llu frames=%llu key_updates=%llu deferred_reads=%llu\n", seconds,
                  static_cast<unsigned long long>(received.load()), static_cast<unsigned long long>(frames.load()),
                  static_cast<unsigned long long>(relay.key_updates()),
                  static_cast<unsigned long long>(conn.deferred_reads()));
    }
    closesocket(s);
  }

  TEST_F(RelayTls, ConcurrentReadWriteSurvivesKeyUpdates) {
    read_write(3);
  }

  TEST_F(RelayTls, DISABLED_Soak10Min) {
    read_write(600);
  }

  // ============================================================
  // 系統信任庫（要能上網；手動跑）
  // ============================================================

  TEST_F(RelayTls, DISABLED_LivePublicHost) {
    const char *host = "example.com";
    auto dial = [&]() -> socket_t {
      addrinfo hints = {};
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      addrinfo *res = nullptr;
      if (getaddrinfo(host, "443", &hints, &res) != 0 || !res) {
        return INVALID_SOCKET;
      }
      socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      const int rc = ::connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
      freeaddrinfo(res);
      if (rc != 0) {
        closesocket(s);
        return INVALID_SOCKET;
      }
      return s;
    };

    auto opt = options(host);
    opt.extra_roots.clear();
    {
      socket_t s = dial();
      ASSERT_NE(s, INVALID_SOCKET) << "no network?";
      relay_tls::Connection conn(s);
      EXPECT_TRUE(conn.handshake(opt)) << log;
      conn.close();
      closesocket(s);
      EXPECT_EQ(pins()[std::string(host) + ":443"], "system") << log;
    }
    {
      // 同一台、用別的名稱去驗：公開憑證但名稱不符 → 拒絕
      socket_t s = dial();
      ASSERT_NE(s, INVALID_SOCKET);
      auto wrong = opt;
      wrong.host = "relay.invalid";
      relay_tls::Connection conn(s);
      EXPECT_FALSE(conn.handshake(wrong)) << log;
      conn.close();
      closesocket(s);
      EXPECT_EQ(pins().count("relay.invalid:443"), 0u) << log;
    }
  }

  // ============================================================
  // 對方不收（TCP 送出緩衝區一直是滿的）與 WebSocket 式的分段讀取
  // ============================================================

  /// 127.0.0.1 上的 TLS 伺服器：握手後只收不送；paused 時連收都不收（對方的 SSL_write 會卡在一半）。
  class SinkRelay {
  public:
    explicit SinkRelay(const Identity &id) {
      _ctx = SSL_CTX_new(TLS_server_method());
      SSL_CTX_use_certificate(_ctx, id.cert);
      SSL_CTX_use_PrivateKey(_ctx, id.key);
      _listen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      ::bind(_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
      ::listen(_listen, 1);
      socklen_t len = sizeof(addr);
      ::getsockname(_listen, reinterpret_cast<sockaddr *>(&addr), &len);
      _port = ntohs(addr.sin_port);
      _thread = std::thread([this] {
        socket_t c = ::accept(_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
          return;
        }
        int rcvbuf = 4096;
        setsockopt(c, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&rcvbuf), sizeof(rcvbuf));
        SSL *ssl = SSL_new(_ctx);
        SSL_set_fd(ssl, static_cast<int>(c));
        if (SSL_accept(ssl) > 0) {
#ifdef _WIN32
          u_long nb = 1;
          ioctlsocket(c, FIONBIO, &nb);
#else
          fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) | O_NONBLOCK);
#endif
          std::vector<unsigned char> buf(16384);
          while (!_stop) {
            if (paused) {
              std::this_thread::sleep_for(std::chrono::milliseconds(5));
              continue;
            }
            const int n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
            if (n > 0) {
              received += static_cast<uint64_t>(n);
              continue;
            }
            const int err = SSL_get_error(ssl, n);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
              break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
          }
        }
        SSL_free(ssl);
        closesocket(c);
      });
    }

    ~SinkRelay() {
      stop();
      closesocket(_listen);
      SSL_CTX_free(_ctx);
    }

    /// 關掉連線（對方會看到連線斷了）
    void stop() {
      _stop = true;
      if (_thread.joinable()) {
        _thread.join();
      }
    }

    socket_t connect_client() const {
      socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      int sndbuf = 2048;
      setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(_port);
      if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
      }
      return s;
    }

    std::atomic<bool> paused {false};
    std::atomic<uint64_t> received {0};

  private:
    SSL_CTX *_ctx = nullptr;
    socket_t _listen = INVALID_SOCKET;
    uint16_t _port = 0;
    std::atomic<bool> _stop {false};
    std::thread _thread;
  };

  /// 一直送到 send() 卡住（對方不收）為止；回卡住之前送出的筆數
  struct StuckWriter {
    explicit StuckWriter(relay_tls::Connection &conn) {
      thread = std::thread([this, &conn] {
        std::vector<unsigned char> frame(1200, 0x5A);
        while (!quit) {
          const int n = conn.send(frame.data(), static_cast<int>(frame.size()));
          if (n != static_cast<int>(frame.size())) {
            failed = true;
            return;
          }
          sent++;
        }
      });
    }

    /// 等到 200 ms 內沒有任何一筆送完＝卡住了
    bool wait_until_stuck() {
      uint64_t last = sent;
      for (int i = 0; i < 100; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (failed) {
          return false;
        }
        if (sent == last) {
          return true;
        }
        last = sent;
      }
      return false;
    }

    std::atomic<bool> quit {false};
    std::atomic<bool> failed {false};
    std::atomic<uint64_t> sent {0};
    std::thread thread;
  };

  TEST_F(RelayTls, StuckSendDoesNotBreakRecvAndResumes) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    SinkRelay relay(*leaf);
    relay.paused = true;
    socket_t s = relay.connect_client();
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      relay.paused = false;
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;
      relay.paused = true;

      StuckWriter writer(conn);
      ASSERT_TRUE(writer.wait_until_stuck()) << log;

      // 有一筆寫到一半：收的那邊要回「逾時」（不是連線斷了），而且照設定的時間回來
      conn.set_recv_timeout(200);
      char c;
      for (int i = 0; i < 3; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        EXPECT_EQ(conn.recv(&c, 1), -1);
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_TRUE(conn.last_recv_timed_out()) << log;
        EXPECT_GE(waited, 150);
        EXPECT_LT(waited, 1500);
      }
      EXPECT_FALSE(writer.failed.load()) << log;

      // 對方恢復收：卡住的那一筆要送完，之後還能繼續送
      const uint64_t before = writer.sent;
      relay.paused = false;
      for (int i = 0; i < 100 && writer.sent < before + 50; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      EXPECT_GE(writer.sent.load(), before + 50) << log;
      EXPECT_FALSE(writer.failed.load()) << log;
      writer.quit = true;
      writer.thread.join();
      EXPECT_EQ(conn.recv(&c, 1), -1);
      EXPECT_TRUE(conn.last_recv_timed_out()) << log;
    }
    closesocket(s);
  }

  TEST_F(RelayTls, StuckSendIsReleasedByClose) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    SinkRelay relay(*leaf);
    socket_t s = relay.connect_client();
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;
      relay.paused = true;

      StuckWriter writer(conn);
      ASSERT_TRUE(writer.wait_until_stuck()) << log;

      // 另一條執行緒關連線：卡住的 send 要在兩秒內回來（失敗），不可以永遠卡著
      const auto t0 = std::chrono::steady_clock::now();
      conn.close();
      writer.thread.join();
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      EXPECT_TRUE(writer.failed.load());
      EXPECT_LT(waited, 2500);
      char c;
      EXPECT_EQ(conn.recv(&c, 1), -1);
      EXPECT_FALSE(conn.last_recv_timed_out());
    }
    closesocket(s);
  }

  TEST_F(RelayTls, StuckSendIsReleasedWhenPeerDies) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    auto relay = std::make_unique<SinkRelay>(*leaf);
    socket_t s = relay->connect_client();
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;
      relay->paused = true;

      StuckWriter writer(conn);
      ASSERT_TRUE(writer.wait_until_stuck()) << log;

      // 對方整個不見（連線被關）：卡住的 send 要失敗回來，收的那邊要回「斷了」而不是逾時
      const auto t0 = std::chrono::steady_clock::now();
      relay.reset();
      writer.thread.join();
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      EXPECT_TRUE(writer.failed.load());
      EXPECT_LT(waited, 3000);
      conn.set_recv_timeout(1000);
      char c;
      EXPECT_LE(conn.recv(&c, 1), 0);
      EXPECT_FALSE(conn.last_recv_timed_out());
    }
    closesocket(s);
  }

  // relay.cpp 的 ws_recv_frame 是分段讀的（1 位元組、再 1 位元組、長度、內容），而且只有「第一段」逾時才算逾時，
  // 後面任何一段逾時都當成連線斷了。這裡用同樣的讀法，在對方不斷換金鑰、送出緩衝區很小的情況下跑：
  // 一筆 frame 的中間不可以出現逾時。
  TEST_F(RelayTls, FramedReadsNeverTimeOutMidFrame) {
    auto leaf = make_identity("relay.test", "DNS:relay.test", ca.get(), false);
    FakeRelay relay(*leaf, 20);
    socket_t s = relay.connect_client(2048);
    ASSERT_NE(s, INVALID_SOCKET);
    {
      relay_tls::Connection conn(s);
      ASSERT_TRUE(conn.handshake(options("relay.test"))) << log;
      conn.set_recv_timeout(100);

      std::atomic<bool> stop {false};
      std::atomic<bool> failed {false};
      std::atomic<uint64_t> sent_frames {0};
      std::atomic<uint64_t> got_frames {0};
      std::atomic<uint64_t> mid_frame_timeouts {0};

      std::thread reader([&] {
        std::vector<unsigned char> payload;
        auto recv_exact = [&](unsigned char *p, int len) {
          int done = 0;
          while (done < len) {
            const int n = conn.recv(p + done, len - done);
            if (n <= 0) {
              if (n < 0 && conn.last_recv_timed_out()) {
                mid_frame_timeouts++;
                if (stop) {
                  return false;
                }
                continue;  // 只記數，繼續讀完這一筆（relay.cpp 在這裡會斷線）
              }
              return false;
            }
            done += n;
          }
          return true;
        };
        for (;;) {
          unsigned char hdr[2];
          const int n = conn.recv(hdr, 1);
          if (n < 0 && conn.last_recv_timed_out()) {
            if (stop && got_frames.load() >= sent_frames.load()) {
              return;
            }
            continue;
          }
          if (n != 1 || !recv_exact(hdr + 1, 1)) {
            failed = true;
            stop = true;
            return;
          }
          const int len = (hdr[0] << 8) | hdr[1];
          payload.resize(static_cast<size_t>(len));
          if (!recv_exact(payload.data(), len)) {
            failed = true;
            stop = true;
            return;
          }
          for (int i = 0; i < len; i++) {
            if (payload[static_cast<size_t>(i)] != static_cast<unsigned char>((len + i) & 0xFF)) {
              failed = true;
              stop = true;
              return;
            }
          }
          got_frames++;
        }
      });

      std::thread writer([&] {
        std::vector<unsigned char> frame;
        uint64_t n = 0;
        while (!stop) {
          const int len = 1 + static_cast<int>((n * 389) % 1400);
          frame.resize(static_cast<size_t>(len) + 2);
          frame[0] = static_cast<unsigned char>(len >> 8);
          frame[1] = static_cast<unsigned char>(len & 0xFF);
          for (int i = 0; i < len; i++) {
            frame[static_cast<size_t>(i) + 2] = static_cast<unsigned char>((len + i) & 0xFF);
          }
          if (conn.send(frame.data(), static_cast<int>(frame.size())) != static_cast<int>(frame.size())) {
            failed = true;
            stop = true;
            return;
          }
          sent_frames++;
          n++;
          while (!stop && sent_frames.load() - got_frames.load() > 200) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }
      });

      for (int i = 0; i < 60 && !stop; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      stop = true;
      writer.join();
      reader.join();

      EXPECT_FALSE(failed.load()) << log;
      EXPECT_EQ(sent_frames.load(), got_frames.load());
      EXPECT_GT(got_frames.load(), 100u);
      EXPECT_EQ(mid_frame_timeouts.load(), 0u);
      std::printf("  framed: frames=%llu key_updates=%llu deferred_reads=%llu mid_frame_timeouts=%llu\n",
                  static_cast<unsigned long long>(got_frames.load()),
                  static_cast<unsigned long long>(relay.key_updates()),
                  static_cast<unsigned long long>(conn.deferred_reads()),
                  static_cast<unsigned long long>(mid_frame_timeouts.load()));
    }
    closesocket(s);
  }
}  // namespace
