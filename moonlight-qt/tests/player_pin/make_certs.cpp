// §VR-PLAYER-PIN 測試用的憑證。host-a／host-b 照 Sunshine/src/crypto.cpp 的 gen_creds 產生：v3、只有一個 CN、沒有任何擴充欄位、
// 自簽——openssl 命令列做出來的會多帶 CA 與金鑰識別的擴充，驗起來不一樣，所以自己寫。
// 用法：make_certs <輸出資料夾>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <string>

static EVP_PKEY* newKey()
{
    return EVP_RSA_gen(2048);
}

struct Spec {
    const char* cn;
    long notBefore = 0;                       // 秒，相對於現在
    long notAfter = 20L * 365 * 24 * 3600;
    const char* san = nullptr;
    bool ca = false;
};

static void addExt(X509* x, X509* issuer, int nid, const char* value)
{
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, x, nullptr, nullptr, 0);
    X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    X509_add_ext(x, e, -1);
    X509_EXTENSION_free(e);
}

static X509* make(const Spec& s, EVP_PKEY* key, X509* issuer, EVP_PKEY* issuerKey)
{
    X509* x = X509_new();
    X509_set_version(x, 2);
    BIGNUM* serial = BN_new();
    BN_rand(serial, 159, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY);
    BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(x));
    BN_free(serial);
    ASN1_TIME* t = ASN1_TIME_new();
    X509_gmtime_adj(t, s.notBefore);
    X509_set1_notBefore(x, t);
    X509_gmtime_adj(t, s.notAfter);
    X509_set1_notAfter(x, t);
    ASN1_TIME_free(t);
    X509_set_pubkey(x, key);
    X509_NAME* name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(s.cn), -1, -1, 0);
    X509_set_subject_name(x, name);
    X509_set_issuer_name(x, issuer != nullptr ? X509_get_subject_name(issuer) : name);
    X509_NAME_free(name);
    if (s.ca) {
        addExt(x, issuer != nullptr ? issuer : x, NID_basic_constraints, "critical,CA:TRUE");
    }
    if (s.san != nullptr) {
        addExt(x, issuer != nullptr ? issuer : x, NID_subject_alt_name, s.san);
    }
    X509_sign(x, issuerKey != nullptr ? issuerKey : key, EVP_sha256());
    return x;
}

static void write(const std::string& dir, const char* name, X509* x, EVP_PKEY* key)
{
    const std::string base = dir + "/" + name;
    FILE* f = std::fopen((base + ".crt").c_str(), "wb");
    PEM_write_X509(f, x);
    std::fclose(f);
    f = std::fopen((base + ".key").c_str(), "wb");
    PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: make_certs <dir>\n");
        return 1;
    }
    const std::string dir = argv[1];
    const char* const host = "Sunshine Gamestream Host";
    const long day = 24 * 3600;
    const struct {
        const char* name;
        Spec spec;
    } selfSigned[] = {
        {"host-a", {host}},                                  // 配對過的主機
        {"host-b", {host}},                                  // 冒充的：名稱一樣、金鑰不同
        {"host-early", {host, 8 * 3600}},                    // 主機時鐘快 8 小時時產生的
        {"host-expired", {host, -400 * day, -10 * day}},
        {"host-san", {"ignored", 0, 3650 * day, "DNS:pc.example.com,IP:192.0.2.10"}},  // 使用者自己產生的
        {"client", {"NVIDIA GameStream Client"}},
    };
    for (const auto& c : selfSigned) {
        EVP_PKEY* key = newKey();
        write(dir, c.name, make(c.spec, key, nullptr, nullptr), key);
    }
    EVP_PKEY* caKey = newKey();
    X509* ca = make({"Test CA", 0, 3650 * day, nullptr, true}, caKey, nullptr, nullptr);
    write(dir, "ca", ca, caKey);
    EVP_PKEY* leafKey = newKey();
    write(dir, "host-issued", make({"pc.example.com", 0, 90 * day, "DNS:pc.example.com"}, leafKey, ca, caKey), leafKey);
    return 0;
}
