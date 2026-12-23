// 釘選憑證比對規則的測試。金鑰與憑證都在執行時產生，不碰任何檔案。結束碼＝失敗數
#include "backend/pinnedcert.h"

#include <openssl/ec.h>
#include <openssl/obj_mac.h>

#include <cstdio>
#include <vector>

static int failures = 0;

static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

static EVP_PKEY* newKey()
{
    EVP_PKEY* key = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    EVP_PKEY_keygen_init(ctx);
    EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1);
    EVP_PKEY_keygen(ctx, &key);
    EVP_PKEY_CTX_free(ctx);
    return key;
}

static std::vector<unsigned char> makeCert(EVP_PKEY* key, const char* subject, const char* issuer, EVP_PKEY* signer, long serial)
{
    X509* cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);
    X509_NAME* name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(subject), -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_NAME_free(name);
    name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(issuer), -1, -1, 0);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);
    X509_sign(cert, signer, EVP_sha256());
    unsigned char* der = nullptr;
    const int length = i2d_X509(cert, &der);
    std::vector<unsigned char> out(der, der + length);
    OPENSSL_free(der);
    X509_free(cert);
    return out;
}

static bool matches(const std::vector<unsigned char>& pinned, const std::vector<unsigned char>& peer)
{
    return PinnedCert::matches(pinned.data(), static_cast<long>(pinned.size()), peer.data(), static_cast<long>(peer.size()));
}

int main()
{
    EVP_PKEY* host = newKey();
    EVP_PKEY* other = newKey();
    const auto pinned = makeCert(host, "host", "host", host, 1);
    const auto renewed = makeCert(host, "host", "host", host, 2);
    const auto renamed = makeCert(host, "host-new", "host-new", host, 3);
    const auto stranger = makeCert(other, "host", "host", other, 1);
    const auto caIssued = makeCert(host, "host", "ca", other, 4);
    const auto wrongSigner = makeCert(host, "host", "host", other, 5);  // 名稱看起來自簽，簽章不是那把金鑰簽的

    check(matches(pinned, pinned), "same certificate");
    check(matches(caIssued, caIssued), "same certificate, issued by a CA");
    check(matches(pinned, renewed), "reissued with the same key");
    check(matches(pinned, renamed), "reissued with the same key and another name");
    check(!matches(pinned, stranger), "same name, different key");
    check(!matches(pinned, caIssued), "same key but not self-signed (peer)");
    check(!matches(caIssued, pinned), "same key but not self-signed (pinned)");
    check(!matches(pinned, wrongSigner), "same key but signed by another key");
    check(!matches(pinned, {}), "empty peer");
    check(!matches({}, pinned), "empty pin");
    auto broken = renewed;
    broken.resize(broken.size() / 2);
    check(!matches(pinned, broken), "truncated peer");

    const auto pairing = [](const std::vector<unsigned char>& pin, const std::vector<unsigned char>& answered) {
        return PinnedCert::acceptableForPairing(pin.data(), static_cast<long>(pin.size()), answered.data(), static_cast<long>(answered.size()));
    };
    check(pairing({}, stranger), "pairing: first time, nothing to compare");
    check(pairing(pinned, pinned) && pairing(pinned, renewed), "pairing: same host again");
    check(!pairing(pinned, stranger), "pairing: another self-signed host");
    check(pairing(pinned, caIssued), "pairing: the host moved to a CA certificate");
    check(pairing(caIssued, stranger), "pairing: pinned certificate was issued by a CA");
    check(pairing(pinned, broken), "pairing: unreadable answer is left to the later steps");

    const auto selfSigned = [](const std::vector<unsigned char>& der) {
        return PinnedCert::isSelfSigned(der.data(), static_cast<long>(der.size()));
    };
    check(selfSigned(pinned), "self-signed");
    check(!selfSigned(caIssued), "issued by a CA is not self-signed");
    check(!selfSigned(wrongSigner), "wrong signer is not self-signed");
    check(!selfSigned({}), "empty is not self-signed");

    EVP_PKEY_free(host);
    EVP_PKEY_free(other);
    std::printf("%d failure(s)\n", failures);
    return failures;
}
