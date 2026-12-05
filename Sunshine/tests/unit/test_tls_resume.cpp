/**
 * @file tests/unit/test_tls_resume.cpp
 * @brief §TLS-RESUME：要求 client 憑證的 TLS server 上，TLS session 重用的行為。
 *
 * 用記憶體裡的 BIO pair 把一個 OpenSSL server 與一個 client 接起來握手，不開連接埠。server 的設定照
 * nvhttp 的 GameStream HTTPS：要求 client 憑證、OpenSSL 的 verify callback 一律放行、真正的檢查在握手完成之後。
 *
 * 獨立編譯（只依賴 OpenSSL 與標頭 src/tls_resume.h）：用 MinGW 的 g++ 連 -lssl -lcrypto；
 * scripts/ut/ut_build.cmd 用的 MSVC 沒有 OpenSSL。
 */
#include "../tests_common.h"

#include <memory>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <src/tls_resume.h>
#include <string>

namespace {
  struct identity_t {
    EVP_PKEY *key = nullptr;
    X509 *cert = nullptr;

    explicit identity_t(const char *cn) {
      key = EVP_EC_gen("P-256");
      cert = X509_new();
      X509_set_version(cert, 2);
      ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
      X509_gmtime_adj(X509_getm_notBefore(cert), -60);
      X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
      X509_set_pubkey(cert, key);
      auto *name = X509_get_subject_name(cert);
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *) cn, -1, -1, 0);
      X509_set_issuer_name(cert, name);
      X509_sign(cert, key, EVP_sha256());
    }

    ~identity_t() {
      X509_free(cert);
      EVP_PKEY_free(key);
    }

    identity_t(const identity_t &) = delete;
    identity_t &operator=(const identity_t &) = delete;
  };

  int g_verify_cb_calls = 0;

  // 跟 nvhttp 的一樣：一律放行，讓握手完成，之後才回 401
  int verify_always_ok(int, X509_STORE_CTX *) {
    ++g_verify_cb_calls;
    return 1;
  }

  struct ctx_deleter_t {
    void operator()(SSL_CTX *p) const {
      SSL_CTX_free(p);
    }
  };

  using ctx_t = std::unique_ptr<SSL_CTX, ctx_deleter_t>;

  ctx_t make_server_ctx(const identity_t &id, bool want_client_cert, int tls_version, bool tickets) {
    ctx_t ctx {SSL_CTX_new(TLS_server_method())};
    SSL_CTX_set_min_proto_version(ctx.get(), tls_version);
    SSL_CTX_set_max_proto_version(ctx.get(), tls_version);
    SSL_CTX_use_certificate(ctx.get(), id.cert);
    SSL_CTX_use_PrivateKey(ctx.get(), id.key);
    if (!tickets) {
      SSL_CTX_set_options(ctx.get(), SSL_OP_NO_TICKET);
    }
    if (want_client_cert) {
      SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT | SSL_VERIFY_CLIENT_ONCE, verify_always_ok);
    }
    return ctx;
  }

  ctx_t make_client_ctx(const identity_t *id, int tls_version) {
    ctx_t ctx {SSL_CTX_new(TLS_client_method())};
    SSL_CTX_set_min_proto_version(ctx.get(), tls_version);
    SSL_CTX_set_max_proto_version(ctx.get(), tls_version);
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
    SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
    if (id) {
      SSL_CTX_use_certificate(ctx.get(), id->cert);
      SSL_CTX_use_PrivateKey(ctx.get(), id->key);
    }
    return ctx;
  }

  struct result_t {
    bool ok = false;  // 兩邊都握手完成
    bool server_reused = false;
    bool client_reused = false;
    int server_err_reason = 0;  // server 端握手失敗時 OpenSSL 的錯誤原因
    int verify_cb_calls = 0;  // 這次握手 OpenSSL 的 verify callback 被呼叫幾次
    X509 *peer = nullptr;  // server 看到的 client 憑證（握手完成後取，呼叫端要 X509_free）
    SSL_SESSION *session = nullptr;  // client 拿到的 session（呼叫端要 SSL_SESSION_free）
  };

  result_t handshake(SSL_CTX *server_ctx, SSL_CTX *client_ctx, SSL_SESSION *resume = nullptr) {
    result_t r;
    ERR_clear_error();
    g_verify_cb_calls = 0;

    SSL *server = SSL_new(server_ctx);
    SSL *client = SSL_new(client_ctx);
    BIO *server_bio = nullptr;
    BIO *client_bio = nullptr;
    BIO_new_bio_pair(&server_bio, 0, &client_bio, 0);
    SSL_set_bio(server, server_bio, server_bio);
    SSL_set_bio(client, client_bio, client_bio);
    SSL_set_accept_state(server);
    SSL_set_connect_state(client);
    if (resume) {
      SSL_set_session(client, resume);
    }

    bool server_done = false;
    bool client_done = false;
    bool failed = false;
    for (int i = 0; i < 40 && !failed && !(server_done && client_done); ++i) {
      if (!client_done) {
        int rc = SSL_do_handshake(client);
        if (rc == 1) {
          client_done = true;
        } else if (int e = SSL_get_error(client, rc); e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
          failed = true;
        }
      }
      if (!server_done) {
        int rc = SSL_do_handshake(server);
        if (rc == 1) {
          server_done = true;
        } else if (int e = SSL_get_error(server, rc); e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
          r.server_err_reason = ERR_GET_REASON(ERR_peek_error());
          failed = true;
        }
      }
    }

    r.ok = server_done && client_done && !failed;
    r.verify_cb_calls = g_verify_cb_calls;
    if (r.ok) {
      // TLS 1.3 的 session ticket 在握手之後才送，client 要讀一次才收得到
      char buf[8];
      SSL_read(client, buf, sizeof(buf));
      r.server_reused = SSL_session_reused(server) == 1;
      r.client_reused = SSL_session_reused(client) == 1;
      r.peer = SSL_get1_peer_certificate(server);
      r.session = SSL_get1_session(client);
    }

    // 正常關閉：沒有關閉就釋放的連線，OpenSSL 會把它的 session 當成壞的、不給重用
    SSL_shutdown(client);
    SSL_shutdown(server);
    SSL_shutdown(client);
    SSL_free(server);
    SSL_free(client);
    ERR_clear_error();
    return r;
  }
}  // namespace

struct tls_case_t {
  int version;
  bool tickets;
};

namespace {
  class TlsResume: public ::testing::TestWithParam<tls_case_t> {
  protected:
    identity_t host {"host"};
    identity_t paired {"NVIDIA GameStream Client"};
  };
}  // namespace

// 根因：要求 client 憑證、沒設 session id context，帶著 session ticket 回來的握手就失敗
TEST_P(TlsResume, ClientCertServerWithoutContextRejectsResumedSession) {
  auto server = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  auto client = make_client_ctx(&paired, GetParam().version);

  auto first = handshake(server.get(), client.get());
  ASSERT_TRUE(first.ok);
  ASSERT_NE(first.session, nullptr);
  EXPECT_FALSE(first.server_reused);

  auto second = handshake(server.get(), client.get(), first.session);
  if (GetParam().tickets) {
    // 預設（有 session ticket）：ticket 解得開、卻沒有 context 可以比對，握手直接失敗
    EXPECT_FALSE(second.ok);
    EXPECT_EQ(second.server_err_reason, SSL_R_SESSION_ID_CONTEXT_UNINITIALIZED);
  } else {
    // 關掉 ticket 之後 OpenSSL 根本不把這種 session 放進快取，等於沒有重用：握手成功，但每次都是完整握手
    EXPECT_TRUE(second.ok);
    EXPECT_FALSE(second.server_reused);
    EXPECT_GT(second.verify_cb_calls, 0);
  }

  X509_free(first.peer);
  X509_free(second.peer);
  SSL_SESSION_free(first.session);
  SSL_SESSION_free(second.session);
}

// 修正：設了 session id context，重用成功，而且 server 還是拿得到 client 憑證
TEST_P(TlsResume, ClientCertServerWithContextResumesAndKeepsPeerCert) {
  auto server = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  ASSERT_TRUE(tls_resume::set_session_id_context(server.get(), "viple-gamestream-https"));
  auto client = make_client_ctx(&paired, GetParam().version);

  auto first = handshake(server.get(), client.get());
  ASSERT_TRUE(first.ok);
  ASSERT_NE(first.session, nullptr);
  ASSERT_NE(first.peer, nullptr);
  EXPECT_FALSE(first.server_reused);
  EXPECT_GT(first.verify_cb_calls, 0);

  auto second = handshake(server.get(), client.get(), first.session);
  ASSERT_TRUE(second.ok);
  EXPECT_TRUE(second.server_reused);
  EXPECT_TRUE(second.client_reused);
  // 重用的握手不會再呼叫 OpenSSL 的 verify callback：配對與停用的檢查不可以放在那裡
  EXPECT_EQ(second.verify_cb_calls, 0);
  // 握手完成後的檢查（nvhttp 的 verify）靠這張憑證認人
  ASSERT_NE(second.peer, nullptr);
  EXPECT_EQ(X509_cmp(second.peer, paired.cert), 0);

  X509_free(first.peer);
  X509_free(second.peer);
  SSL_SESSION_free(first.session);
  SSL_SESSION_free(second.session);
}

// 一台 client 的 session 不會變成另一台的身分：別人帶自己的憑證、不帶 session，就是完整握手
TEST_P(TlsResume, OtherClientGetsItsOwnIdentity) {
  identity_t other {"NVIDIA GameStream Client"};
  auto server = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  ASSERT_TRUE(tls_resume::set_session_id_context(server.get(), "viple-gamestream-https"));
  auto client_a = make_client_ctx(&paired, GetParam().version);
  auto client_b = make_client_ctx(&other, GetParam().version);

  auto a = handshake(server.get(), client_a.get());
  ASSERT_TRUE(a.ok);
  auto b = handshake(server.get(), client_b.get());
  ASSERT_TRUE(b.ok);
  EXPECT_FALSE(b.server_reused);
  ASSERT_NE(b.peer, nullptr);
  EXPECT_EQ(X509_cmp(b.peer, other.cert), 0);
  EXPECT_NE(X509_cmp(b.peer, paired.cert), 0);

  // B 帶著 A 的 session 來：重用成功的話，身分是 session 裡的 A（session 的金鑰只有 A 有，這在 TLS 是正常的）；
  // 無論如何不會出現「憑證是 B、卻被當成重用」以外的組合
  auto c = handshake(server.get(), client_b.get(), a.session);
  ASSERT_TRUE(c.ok);
  ASSERT_NE(c.peer, nullptr);
  if (c.server_reused) {
    EXPECT_EQ(X509_cmp(c.peer, paired.cert), 0);
  } else {
    EXPECT_EQ(X509_cmp(c.peer, other.cert), 0);
  }

  X509_free(a.peer);
  X509_free(b.peer);
  X509_free(c.peer);
  SSL_SESSION_free(a.session);
  SSL_SESSION_free(b.session);
  SSL_SESSION_free(c.session);
}

// server 重啟（新的 SSL_CTX、新的 ticket 金鑰與空的 session 快取）：舊 session 不能用，要乾淨地改走完整握手
TEST_P(TlsResume, StaleSessionFallsBackToFullHandshake) {
  auto server1 = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  auto server2 = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  ASSERT_TRUE(tls_resume::set_session_id_context(server1.get(), "viple-gamestream-https"));
  ASSERT_TRUE(tls_resume::set_session_id_context(server2.get(), "viple-gamestream-https"));
  auto client = make_client_ctx(&paired, GetParam().version);

  auto first = handshake(server1.get(), client.get());
  ASSERT_TRUE(first.ok);
  auto second = handshake(server2.get(), client.get(), first.session);
  ASSERT_TRUE(second.ok);
  EXPECT_FALSE(second.server_reused);
  EXPECT_GT(second.verify_cb_calls, 0);
  ASSERT_NE(second.peer, nullptr);
  EXPECT_EQ(X509_cmp(second.peer, paired.cert), 0);

  X509_free(first.peer);
  X509_free(second.peer);
  SSL_SESSION_free(first.session);
  SSL_SESSION_free(second.session);
}

// 不要求 client 憑證的 server（設定網頁那一種）本來就不需要 session id context
TEST_P(TlsResume, ServerWithoutClientCertResumesWithoutContext) {
  auto server = make_server_ctx(host, false, GetParam().version, GetParam().tickets);
  auto client = make_client_ctx(nullptr, GetParam().version);

  auto first = handshake(server.get(), client.get());
  ASSERT_TRUE(first.ok);
  ASSERT_NE(first.session, nullptr);
  auto second = handshake(server.get(), client.get(), first.session);
  ASSERT_TRUE(second.ok);
  EXPECT_TRUE(second.server_reused);

  SSL_SESSION_free(first.session);
  SSL_SESSION_free(second.session);
}

INSTANTIATE_TEST_SUITE_P(
  Versions,
  TlsResume,
  ::testing::Values(
    tls_case_t {TLS1_2_VERSION, true},  // session ticket
    tls_case_t {TLS1_2_VERSION, false},  // session id（server 端快取）
    tls_case_t {TLS1_3_VERSION, true},
    tls_case_t {TLS1_3_VERSION, false}  // TLS 1.3 的有狀態 ticket
  ),
  [](const ::testing::TestParamInfo<tls_case_t> &info) {
    return std::string(info.param.version == TLS1_3_VERSION ? "Tls13" : "Tls12") + (info.param.tickets ? "Ticket" : "NoTicket");
  }
);

// 只設 session id context 的副作用：不帶 ticket 的握手一完成，session（連同 client 的憑證）就留在 server 端的快取，
// 這時握手後的配對檢查還沒跑——未配對的人也存得進去。所以 nvhttp 用的是下面的 allow_ticket_resumption
TEST(TlsResumeServerCache, ContextAloneKeepsSessionsOfUnverifiedClients) {
  identity_t host {"host"};
  identity_t stranger {"NVIDIA GameStream Client"};
  auto server = make_server_ctx(host, true, TLS1_2_VERSION, false);
  ASSERT_TRUE(tls_resume::set_session_id_context(server.get(), "viple-gamestream-https"));
  auto client = make_client_ctx(&stranger, TLS1_2_VERSION);

  auto first = handshake(server.get(), client.get());
  ASSERT_TRUE(first.ok);
  EXPECT_EQ(SSL_CTX_sess_number(server.get()), 1);

  X509_free(first.peer);
  SSL_SESSION_free(first.session);
}

// nvhttp 的設定：server 端不留任何 session；帶 ticket 的 client 照樣重用、身分照樣拿得到，
// 不帶 ticket 的 client 乾淨地走完整握手
TEST_P(TlsResume, TicketOnlyResumptionKeepsNoServerState) {
  auto server = make_server_ctx(host, true, GetParam().version, GetParam().tickets);
  ASSERT_TRUE(tls_resume::allow_ticket_resumption(server.get(), "viple-gamestream-https"));
  auto client = make_client_ctx(&paired, GetParam().version);

  auto first = handshake(server.get(), client.get());
  ASSERT_TRUE(first.ok);
  ASSERT_NE(first.session, nullptr);
  EXPECT_EQ(SSL_CTX_sess_number(server.get()), 0);

  auto second = handshake(server.get(), client.get(), first.session);
  ASSERT_TRUE(second.ok);
  EXPECT_EQ(SSL_CTX_sess_number(server.get()), 0);
  ASSERT_NE(second.peer, nullptr);
  EXPECT_EQ(X509_cmp(second.peer, paired.cert), 0);
  if (GetParam().tickets) {
    EXPECT_TRUE(second.server_reused);
    EXPECT_TRUE(second.client_reused);
    EXPECT_EQ(second.verify_cb_calls, 0);
  } else {
    EXPECT_FALSE(second.server_reused);
    EXPECT_GT(second.verify_cb_calls, 0);
  }

  X509_free(first.peer);
  X509_free(second.peer);
  SSL_SESSION_free(first.session);
  SSL_SESSION_free(second.session);
}

TEST(TlsResumeHelper, TicketOnlyRejectsEmptyInput) {
  identity_t host {"host"};
  auto server = make_server_ctx(host, true, TLS1_3_VERSION, true);
  EXPECT_FALSE(tls_resume::allow_ticket_resumption(nullptr, "x"));
  EXPECT_FALSE(tls_resume::allow_ticket_resumption(server.get(), ""));
  // 設不了 context 時 server 端快取也已經關掉
  EXPECT_EQ(SSL_CTX_get_session_cache_mode(server.get()), SSL_SESS_CACHE_OFF);
}

TEST(TlsResumeHelper, RejectsEmptyInput) {
  identity_t host {"host"};
  auto server = make_server_ctx(host, true, TLS1_3_VERSION, true);
  EXPECT_FALSE(tls_resume::set_session_id_context(nullptr, "x"));
  EXPECT_FALSE(tls_resume::set_session_id_context(server.get(), ""));
}

TEST(TlsResumeHelper, LongTagIsTruncatedNotRejected) {
  identity_t host {"host"};
  auto server = make_server_ctx(host, true, TLS1_3_VERSION, true);
  // OpenSSL 對超過 32 bytes 的 context 會直接回錯；截掉之後要設得進去
  EXPECT_TRUE(tls_resume::set_session_id_context(server.get(), std::string(100, 'a')));
}
