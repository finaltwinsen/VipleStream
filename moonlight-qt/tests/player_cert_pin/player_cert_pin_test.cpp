// §VR-PLAYER-PIN：影片模式釘選主機憑證的 loopback TLS 測試（OpenSSL 3 以上，手動）。
// 模擬 FFmpeg 的 OpenSSL 後端對每一條連線做的事：ca_file 只放釘選的那張憑證當信任錨點、tls_verify=1；
// OpenSSL 4 相容路徑另外把 verifyhost 設成空字串（清掉名稱比對），舊路徑填憑證上的名稱（Sunshine 的 CN 有空白）。
// 驗：對的憑證通過、錯的拒絕、兩條連線同時跑互不影響、沒有釘選憑證時拒絕。金鑰與憑證都在執行時產生。
// 建置與執行：bash build.sh（結束碼＝失敗數）。
#include "streaming/player/certscope.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
static const socket_t kBadSocket = INVALID_SOCKET;
static void closeSocket(socket_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using socket_t = int;
static const socket_t kBadSocket = -1;
static void closeSocket(socket_t s) { close(s); }
#endif

namespace {

int g_Failed = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

const char* const kHostName = "Sunshine Gamestream Host";

std::string opensslError()
{
    char buf[256] = {};
    const unsigned long e = ERR_get_error();
    if (e == 0) {
        return "no OpenSSL error";
    }
    ERR_error_string_n(e, buf, sizeof(buf));
    return buf;
}

EVP_PKEY* newKey()
{
    EVP_PKEY* key = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (ctx != nullptr && EVP_PKEY_keygen_init(ctx) == 1 &&
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) == 1) {
        EVP_PKEY_keygen(ctx, &key);
    }
    EVP_PKEY_CTX_free(ctx);
    return key;
}

// 跟 Sunshine/src/crypto.cpp 產生的主機憑證一樣：v3、只有一個 CN、沒有擴充欄位、自簽
X509* newHostCert(EVP_PKEY* key, const char* cn, long serial)
{
    X509* cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 24 * 3600);
    X509_set_pubkey(cert, key);
    X509_NAME* name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);
    X509_sign(cert, key, EVP_sha256());
    return cert;
}

bool setSocketTimeout(socket_t s, int ms)
{
#ifdef _WIN32
    DWORD t = static_cast<DWORD>(ms);
    return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof(t)) == 0 &&
           setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof(t)) == 0;
#else
    timeval t = {};
    t.tv_sec = ms / 1000;
    t.tv_usec = (ms % 1000) * 1000;
    return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t)) == 0 &&
           setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t)) == 0;
#endif
}

struct Outcome {
    bool ok = false;
    std::string why;
};

// 一條連線的伺服器端：用指定的憑證接受 expected 條連線，每條連線握手成功就送一個位元組
class TlsServer
{
public:
    ~TlsServer()
    {
        finish();
        if (m_Ctx != nullptr) {
            SSL_CTX_free(m_Ctx);
        }
    }

    bool start(X509* cert, EVP_PKEY* key, int expected)
    {
        m_Expected = expected;
        m_Ctx = SSL_CTX_new(TLS_server_method());
        if (m_Ctx == nullptr || SSL_CTX_use_certificate(m_Ctx, cert) != 1 || SSL_CTX_use_PrivateKey(m_Ctx, key) != 1) {
            return false;
        }
        m_Listen = socket(AF_INET, SOCK_STREAM, 0);
        if (m_Listen == kBadSocket) {
            return false;
        }
        int one = 1;
        setsockopt(m_Listen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(m_Listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(m_Listen, 16) != 0) {
            return false;
        }
        socklen_t len = sizeof(addr);
        if (getsockname(m_Listen, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            return false;
        }
        m_Port = ntohs(addr.sin_port);
        m_Accept = std::thread([this] { acceptLoop(); });
        return true;
    }

    int port() const { return m_Port; }

    void finish()
    {
        if (m_Accept.joinable()) {
            m_Accept.join();
        }
        for (std::thread& t : m_Handlers) {
            if (t.joinable()) {
                t.join();
            }
        }
        m_Handlers.clear();
        if (m_Listen != kBadSocket) {
            closeSocket(m_Listen);
            m_Listen = kBadSocket;
        }
    }

private:
    void acceptLoop()
    {
        for (int i = 0; i < m_Expected; i++) {
            socket_t c = accept(m_Listen, nullptr, nullptr);
            if (c == kBadSocket) {
                break;
            }
            m_Handlers.emplace_back([this, c] { serve(c); });
        }
    }

    void serve(socket_t c)
    {
        setSocketTimeout(c, 5000);
        SSL* ssl = SSL_new(m_Ctx);
        if (ssl != nullptr) {
            SSL_set_fd(ssl, static_cast<int>(c));
            if (SSL_accept(ssl) == 1) {
                const char byte = 'x';
                SSL_write(ssl, &byte, 1);
            }
            SSL_free(ssl);
        }
        closeSocket(c);
    }

    SSL_CTX* m_Ctx = nullptr;
    socket_t m_Listen = kBadSocket;
    int m_Port = 0;
    int m_Expected = 0;
    std::thread m_Accept;
    std::vector<std::thread> m_Handlers;
};

// 模擬 FFmpeg OpenSSL 後端的用戶端。pin 是釘選的主機憑證（nullptr＝沒有釘選資訊）；
// verifyHost 是要傳給 X509_VERIFY_PARAM_set1_host 的字串（空字串＝清掉名稱比對，舊路徑填憑證上的名稱）。
Outcome connectOnce(int port, const X509* pin, const std::string& verifyHost)
{
    Outcome out;
    ERR_clear_error();
    socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kBadSocket) {
        out.why = "socket failed";
        return out;
    }
    setSocketTimeout(fd, 5000);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<unsigned short>(port));
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        out.why = "connect failed";
        closeSocket(fd);
        return out;
    }

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) {
        out.why = "SSL_CTX_new failed: " + opensslError();
        closeSocket(fd);
        return out;
    }
    // FFmpeg 的 ca_file 把釘選的那張憑證放進信任商店；這裡直接加進同一個地方。沒有釘選就不加，信任商店是空的
    const bool pinAdded = pin == nullptr ||
                          (SSL_CTX_get_cert_store(ctx) != nullptr &&
                           X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), const_cast<X509*>(pin)) == 1);
    if (!pinAdded) {
        out.why = "X509_STORE_add_cert failed: " + opensslError();
    }
    // 一定要在 SSL_new 之前設，SSL_new 才會帶到新連線
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL* ssl = out.why.empty() ? SSL_new(ctx) : nullptr;
    if (!out.why.empty()) {
        SSL_CTX_free(ctx);
        closeSocket(fd);
        return out;
    }
    if (ssl == nullptr) {
        out.why = "SSL_new failed: " + opensslError();
    }
    else {
        X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
        if (verifyHost.empty()) {
            // X509_VERIFY_PARAM_set1_host 的清空行為在 OpenSSL 3.x 與 4 都是公開行為
            if (X509_VERIFY_PARAM_set1_host(param, "", 0) != 1) {
                out.why = "clear verifyhost failed: " + opensslError();
            }
            else if (X509_VERIFY_PARAM_get0_host(param, 0) != nullptr) {
                out.why = "verifyhost was not cleared";
            }
        }
        else if (X509_VERIFY_PARAM_set1_host(param, verifyHost.c_str(), 0) != 1) {
            out.why = "set verifyhost failed: " + opensslError();
        }
        if (!out.why.empty()) {
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            closeSocket(fd);
            return out;
        }
        SSL_set_fd(ssl, static_cast<int>(fd));
        const int r = SSL_connect(ssl);
        if (r != 1) {
            const long verify = SSL_get_verify_result(ssl);
            out.why = "handshake failed: " + opensslError() + " verify=" + std::to_string(verify);
        }
        else {
            char b = 0;
            if (SSL_read(ssl, &b, 1) == 1 && b == 'x') {
                out.ok = true;
            }
            else {
                out.why = "server sent no byte: " + opensslError();
            }
        }
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    SSL_CTX_free(ctx);
    closeSocket(fd);
    return out;
}

}  // namespace

int main()
{
#ifdef _WIN32
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("FAIL WSAStartup\n");
        return 1;
    }
#endif
    std::printf("OpenSSL: %s\n", OpenSSL_version(OPENSSL_VERSION));

    {
        using namespace playercert;
        // 兩個後端各自拿到的 verifyhost：GnuTLS 用憑證上的名稱，OpenSSL 用空字串（相容 OpenSSL 4）
        CHECK(ffmpegVerifyHost(kHostName, true) == kHostName);
        CHECK(ffmpegVerifyHost(kHostName, false).empty());
        CHECK(ffmpegVerifyHost("pc.example.com", true) == "pc.example.com");
        CHECK(ffmpegVerifyHost("pc.example.com", false).empty());
        CHECK(isGnuTlsBackend("--enable-gnutls --enable-libx264"));
        CHECK(!isGnuTlsBackend("--enable-openssl --enable-libx264"));
        CHECK(!isGnuTlsBackend(nullptr));
        CHECK(!pinFileUsable(""));
        CHECK(pinFileUsable("player-host-cert-0.pem"));
    }

    EVP_PKEY* keyA = newKey();
    EVP_PKEY* keyB = newKey();
    X509* certA = newHostCert(keyA, kHostName, 1);
    X509* certB = newHostCert(keyB, kHostName, 1);  // 同名、不同金鑰：冒充的
#if OPENSSL_VERSION_NUMBER < 0x40000000L
    const int legacyA = 2;
#else
    const int legacyA = 0;  // OpenSSL 4 的 SSL_set1_host 不收含空白的名稱，舊路徑預期開不起來
#endif
    // 伺服器 A：OpenSSL 4 路徑 3 條（對的、錯的 pin、沒有 pin）＋同時兩條＝5，舊路徑 2 條
    // 伺服器 B：OpenSSL 4 路徑 2 條（對的、錯的 pin）＋同時兩條＝4
    TlsServer a;
    TlsServer b;
    CHECK(a.start(certA, keyA, 5 + legacyA));
    CHECK(b.start(certB, keyB, 4));

    // OpenSSL 4 相容路徑：verifyhost 空字串，只靠釘選的憑證
    Outcome o = connectOnce(a.port(), certA, "");
    CHECK(o.ok);
    if (!o.ok) {
        std::printf("  pinned A -> server A: %s\n", o.why.c_str());
    }
    o = connectOnce(b.port(), certA, "");
    CHECK(!o.ok);  // 對方不是那張憑證
    o = connectOnce(a.port(), certB, "");
    CHECK(!o.ok);  // 有釘選但釘到別台
    o = connectOnce(b.port(), certB, "");
    CHECK(o.ok);
    if (!o.ok) {
        std::printf("  pinned B -> server B: %s\n", o.why.c_str());
    }
    o = connectOnce(a.port(), nullptr, "");
    CHECK(!o.ok);  // 沒有釘選資訊：拒絕而不是放行

#if OPENSSL_VERSION_NUMBER < 0x40000000L
    // 舊路徑（目前 OpenSSL 3 的 verifyhost 填法）：OpenSSL 3 收含空白的名稱，結果與新路徑相同
    o = connectOnce(a.port(), certA, kHostName);
    CHECK(o.ok);
    if (!o.ok) {
        std::printf("  legacy verifyhost space -> server A: %s\n", o.why.c_str());
    }
    o = connectOnce(a.port(), certB, kHostName);
    CHECK(!o.ok);
#endif

    // 同時兩條連線：各自用自己的 SSL_CTX 與釘選憑證，互相不影響
    Outcome okA, okB, wrongB, wrongA;
    std::thread t1([&] { okA = connectOnce(a.port(), certA, ""); });
    std::thread t2([&] { okB = connectOnce(b.port(), certB, ""); });
    std::thread t3([&] { wrongB = connectOnce(b.port(), certA, ""); });
    std::thread t4([&] { wrongA = connectOnce(a.port(), certB, ""); });
    t1.join();
    t2.join();
    t3.join();
    t4.join();
    CHECK(okA.ok);
    CHECK(okB.ok);
    CHECK(!wrongB.ok);
    CHECK(!wrongA.ok);

    a.finish();
    b.finish();
    X509_free(certA);
    X509_free(certB);
    EVP_PKEY_free(keyA);
    EVP_PKEY_free(keyB);
#ifdef _WIN32
    WSACleanup();
#endif
    std::printf("player_cert_pin_test: %d failure(s)\n", g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
