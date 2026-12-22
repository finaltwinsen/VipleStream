// §Q-SESSION-TOKEN（R020）：client 端的場次證明（QuicSessionProof.h）：
//   - 從 RTSP DESCRIBE 的 SDP 解析 server 的 nonce（格式不對就當舊 server）；
//   - HMAC 的訊息與 stream #0 訊息的格式；
//   - 已知答案向量跟 server 測試相同（rikey＝00..0f、nonce＝10..1f），兩邊才互通；
//   - 送不送的決定。
#include <stdio.h>
#include <string.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include "QuicSessionProof.h"

static int g_fail = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_fail++; } } while (0)

// 跟 server 測試同一個值（python hmac 算的）
static const char* kKatProofHex = "bff10602efdfe36a408e7d7e1f7ce3d2890f0485de8ef29358a2ddb025bf69ae";
// v2：msg = label v2 ‖ nonce(10..1f) ‖ cert sha256(20..3f)
static const char* kKatProofV2Hex = "da02566da2e4ee8e17f568b536f99f621d9650dd608b7708185e8a4f486ca1a5";

static void toHex(const unsigned char* d, int n, char* out)
{
    static const char digits[] = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) {
        out[2 * i] = digits[d[i] >> 4];
        out[2 * i + 1] = digits[d[i] & 0xf];
    }
    out[2 * n] = '\0';
}

// 跟 QuicTransport.c 的 quicSessionProofPrepare 同樣的算法（PltHmac256 在 OpenSSL 建置就是 HMAC-SHA256）
static void proofFor(const unsigned char key[QUIC_SESSION_KEY_LEN], const unsigned char nonce[QUIC_SESSION_NONCE_LEN],
                     unsigned char proof[QUIC_SESSION_PROOF_LEN])
{
    unsigned char input[QUIC_SESSION_PROOF_INPUT_LEN];
    unsigned int len = 0;
    int inputLen = quicProofBuildHmacInput(nonce, input);
    HMAC(EVP_sha256(), key, QUIC_SESSION_KEY_LEN, input, (size_t)inputLen, proof, &len);
    CHECK(len == QUIC_SESSION_PROOF_LEN, "hmac length");
}

static void proofForV2(const unsigned char key[QUIC_SESSION_KEY_LEN], const unsigned char nonce[QUIC_SESSION_NONCE_LEN],
                       const unsigned char certSha256[QUIC_SESSION_CERT_SHA256_LEN],
                       unsigned char proof[QUIC_SESSION_PROOF_LEN])
{
    unsigned char input[QUIC_SESSION_PROOF_INPUT_V2_LEN];
    unsigned int len = 0;
    int inputLen = quicProofBuildHmacInputV2(nonce, certSha256, input);
    HMAC(EVP_sha256(), key, QUIC_SESSION_KEY_LEN, input, (size_t)inputLen, proof, &len);
    CHECK(len == QUIC_SESSION_PROOF_LEN, "hmac v2 length");
}

int main(void)
{
    unsigned char nonce[QUIC_SESSION_NONCE_LEN];
    unsigned char key[QUIC_SESSION_KEY_LEN];
    unsigned char proof[QUIC_SESSION_PROOF_LEN];
    unsigned char msg[QUIC_SESSION_PROOF_MSG_LEN];
    char hex[2 * QUIC_SESSION_PROOF_LEN + 1];
    int i;

    // ── SDP 解析 ──
    {
        const char* sdp =
            "a=x-ss-general.featureFlags:3\n"
            "a=x-ss-general.encryptionSupported:7\n"
            "a=x-viple-quic-proof:101112131415161718191A1B1C1D1E1F\n"
            "a=rtpmap:98 AV1/90000\n";
        memset(nonce, 0, sizeof(nonce));
        CHECK(quicProofParseSdp(sdp, nonce) == 1, "parse nonce (mixed case)");
        CHECK(nonce[0] == 0x10 && nonce[15] == 0x1f, "nonce bytes");
    }
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f\r\n", nonce) == 1, "CRLF");
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f", nonce) == 1, "end of string");
    CHECK(quicProofParseSdp(NULL, nonce) == 0, "NULL payload");
    CHECK(quicProofParseSdp("a=x-ss-general.featureFlags:3\n", nonce) == 0, "old server: no attribute");
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:1011\n", nonce) == 0, "too short");
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:", nonce) == 0, "empty value at end of string");
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f00\n", nonce) == 0, "too long");
    CHECK(quicProofParseSdp("a=x-viple-quic-proof:1011121314151617181g1a1b1c1d1e1f\n", nonce) == 0, "non-hex");
    // 名稱不是既有屬性的子字串、既有屬性也不會被誤認
    CHECK(quicProofParseSdp("a=x-viple-mpquic:1\na=x-viple-mpquic-port:48010\n", nonce) == 0, "mpquic attrs are not the proof attr");

    // ── v2 能力解析 ──
    {
        int certBound = 0;
        const char* v2only = "a=x-viple-quic-proof-v2:1\n";
        CHECK(quicProofParseSdpEx(v2only, nonce, &certBound) == 0, "v2 attr alone is not the nonce");
        const char* both =
            "a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f\n"
            "a=x-viple-quic-proof-v2:1\n";
        CHECK(quicProofParseSdpEx(both, nonce, &certBound) == 1, "old attr plus v2 capability");
        CHECK(certBound == 1, "v2 capability detected");
        CHECK(nonce[0] == 0x10 && nonce[15] == 0x1f, "nonce still parsed with v2");
        const char* oldonly = "a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f\r\n";
        CHECK(quicProofParseSdpEx(oldonly, nonce, &certBound) == 1, "old server parse");
        CHECK(certBound == 0, "old server has no v2 capability");
        const char* badv2 =
            "a=x-viple-quic-proof:101112131415161718191a1b1c1d1e1f\n"
            "a=x-viple-quic-proof-v2:10\n";
        CHECK(quicProofParseSdpEx(badv2, nonce, &certBound) == 1, "bad v2 value still parses nonce");
        CHECK(certBound == 0, "bad v2 value is ignored");
    }

    // ── HMAC 訊息 ──
    for (i = 0; i < QUIC_SESSION_NONCE_LEN; i++) nonce[i] = (unsigned char)(0x10 + i);
    {
        unsigned char input[QUIC_SESSION_PROOF_INPUT_LEN];
        int n = quicProofBuildHmacInput(nonce, input);
        CHECK(n == (int)strlen(QUIC_SESSION_PROOF_LABEL) + QUIC_SESSION_NONCE_LEN, "input length");
        CHECK(memcmp(input, "VipleStream QUIC session proof v1", 33) == 0, "label first");
        CHECK(input[n - 1] == 0x1f, "nonce last");
    }
    {
        unsigned char certSha256[QUIC_SESSION_CERT_SHA256_LEN];
        unsigned char input[QUIC_SESSION_PROOF_INPUT_V2_LEN];
        int n;
        for (i = 0; i < QUIC_SESSION_CERT_SHA256_LEN; i++) certSha256[i] = (unsigned char)(0x20 + i);
        n = quicProofBuildHmacInputV2(nonce, certSha256, input);
        CHECK(n == (int)strlen(QUIC_SESSION_PROOF_LABEL_V2) + QUIC_SESSION_NONCE_LEN + QUIC_SESSION_CERT_SHA256_LEN,
              "v2 input length");
        CHECK(memcmp(input, "VipleStream QUIC session proof v2", 33) == 0, "v2 label first");
        CHECK(input[n - QUIC_SESSION_CERT_SHA256_LEN - 1] == 0x1f, "v2 nonce before cert");
        CHECK(input[n - QUIC_SESSION_CERT_SHA256_LEN] == 0x20, "v2 cert starts after nonce");
        CHECK(input[n - 1] == 0x3f, "v2 cert last");
    }

    // ── 已知答案（跟 server 相同）──
    for (i = 0; i < QUIC_SESSION_KEY_LEN; i++) key[i] = (unsigned char)i;
    proofFor(key, nonce, proof);
    toHex(proof, QUIC_SESSION_PROOF_LEN, hex);
    CHECK(strcmp(hex, kKatProofHex) == 0, "known answer matches the server");
    {
        unsigned char certSha256[QUIC_SESSION_CERT_SHA256_LEN];
        unsigned char otherCert[QUIC_SESSION_CERT_SHA256_LEN];
        unsigned char otherProof[QUIC_SESSION_PROOF_LEN];
        for (i = 0; i < QUIC_SESSION_CERT_SHA256_LEN; i++) certSha256[i] = (unsigned char)(0x20 + i);
        proofForV2(key, nonce, certSha256, proof);
        toHex(proof, QUIC_SESSION_PROOF_LEN, hex);
        CHECK(strcmp(hex, kKatProofV2Hex) == 0, "known answer v2 matches the server");
        // 換一張憑證（中間人自己的 TLS 連線）算出來不同，原封轉送對不上
        memcpy(otherCert, certSha256, sizeof(otherCert));
        otherCert[0] ^= 1;
        proofForV2(key, nonce, otherCert, otherProof);
        CHECK(memcmp(proof, otherProof, QUIC_SESSION_PROOF_LEN) != 0, "v2 proof is bound to the TLS certificate");
    }

    // ── stream #0 訊息 ──
    quicProofBuildMessage(proof, msg);
    CHECK(msg[0] == 0x41, "marker A");
    CHECK(memcmp(msg + 1, proof, QUIC_SESSION_PROOF_LEN) == 0, "proof follows the marker");
    CHECK(QUIC_SESSION_PROOF_MSG_LEN == 33, "message is 33 bytes");
    // 舊 client 在 stream #0 只送 I／P／U，標記不可撞
    CHECK(QUIC_SESSION_PROOF_MARKER != 0x49 && QUIC_SESSION_PROOF_MARKER != 0x50 && QUIC_SESSION_PROOF_MARKER != 0x55,
          "marker does not collide with I/P/U");

    // ── 送不送 ──
    CHECK(quicProofShouldSend(1, 1, 1) == 1, "new host + announced + QUIC");
    CHECK(quicProofShouldSend(0, 0, 1) == 0, "old host: no nonce");
    CHECK(quicProofShouldSend(1, 0, 1) == 0, "not announced");
    CHECK(quicProofShouldSend(1, 1, 0) == 0, "QUIC off");

    if (g_fail == 0) {
        printf("quic_session_proof: all checks passed\n");
        return 0;
    }
    printf("quic_session_proof: %d check(s) failed\n", g_fail);
    return 1;
}
