#pragma once

// 釘選憑證的比對規則（只用 OpenSSL，不連 Qt；單元測試在 tests/pinned_cert）。
// 四個 client 用同一套：憑證完全相同就接受；主機用同一把金鑰重發了自簽憑證也接受（呼叫端再把新憑證存回去）；其他一律不接受。
// 參考上游 moonlight-qt d75f0a6d（GPL-3.0）。Android 的對應在 nvstream/http/PinnedCert.java，改規則時兩邊一起改。

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <cstring>

namespace PinnedCert {

inline X509* parseDer(const unsigned char* der, long length)
{
    if (der == nullptr || length <= 0) {
        return nullptr;
    }
    const unsigned char* cursor = der;
    return d2i_X509(nullptr, &cursor, length);
}

// 簽發者就是自己、而且簽章真的由憑證裡那把金鑰簽的
inline bool isSelfSigned(X509* cert)
{
    if (cert == nullptr || X509_NAME_cmp(X509_get_subject_name(cert), X509_get_issuer_name(cert)) != 0) {
        return false;
    }
    EVP_PKEY* key = X509_get_pubkey(cert);
    if (key == nullptr) {
        return false;
    }
    const bool ok = X509_verify(cert, key) == 1;
    EVP_PKEY_free(key);
    return ok;
}

inline bool isSelfSigned(const unsigned char* der, long length)
{
    X509* cert = parseDer(der, length);
    const bool ok = isSelfSigned(cert);
    X509_free(cert);
    return ok;
}

inline bool samePublicKey(X509* a, X509* b)
{
    unsigned char* spkiA = nullptr;
    unsigned char* spkiB = nullptr;
    const int lengthA = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(a), &spkiA);
    const int lengthB = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(b), &spkiB);
    const bool same = lengthA > 0 && lengthA == lengthB && std::memcmp(spkiA, spkiB, static_cast<size_t>(lengthA)) == 0;
    OPENSSL_free(spkiA);
    OPENSSL_free(spkiB);
    return same;
}

// 對端的憑證是不是釘選那一張、或同一把金鑰重發的自簽憑證。兩張都要是自簽：CA 簽發的憑證不套用這條
inline bool matches(const unsigned char* pinnedDer, long pinnedLength, const unsigned char* peerDer, long peerLength)
{
    if (pinnedDer == nullptr || peerDer == nullptr || pinnedLength <= 0 || peerLength <= 0) {
        return false;
    }
    if (pinnedLength == peerLength && std::memcmp(pinnedDer, peerDer, static_cast<size_t>(pinnedLength)) == 0) {
        return true;
    }
    X509* pinned = parseDer(pinnedDer, pinnedLength);
    X509* peer = parseDer(peerDer, peerLength);
    const bool same = pinned != nullptr && peer != nullptr && samePublicKey(pinned, peer) &&
                      isSelfSigned(pinned) && isSelfSigned(peer);
    X509_free(pinned);
    X509_free(peer);
    return same;
}

}  // namespace PinnedCert
