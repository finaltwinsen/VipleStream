#pragma once

// §Q-SESSION-TOKEN（R020）：MP-QUIC 場次證明的純邏輯（不依賴 picoquic／OpenSSL，單元測試直接 include）。
//
// 為什麼：server 的 QUIC listener 原本只看來源 IP 把連線綁到場次，同一個 IP 的別人可以搶走正在串流的場次。
// 現在 server 在 RTSP DESCRIBE 給一個 nonce（a=x-viple-quic-proof:<32 個十六進位字元>），client 在 ANNOUNCE 回
// a=x-viple-quic-proof:1，QUIC 連上後在 stream #0 的第一則送出：
//     0x41（'A'）＋ HMAC-SHA256(key = rikey（StreamConfig.remoteInputAesKey，16 bytes）, msg = 標籤 ‖ nonce)
// rikey 只在已配對的 HTTPS /launch 傳過，不出現在 RTSP（區網的 RTSP 預設不加密），nonce 公開也無妨。
// server 端的對應實作是 Sunshine/src/quic_session_proof.h，兩邊的標籤與格式要一致。
//
// v2（SV-R020）：server 另外在 DESCRIBE 廣告 `a=x-viple-quic-proof-v2:1` 時，client 在 ANNOUNCE 改回
// a=x-viple-quic-proof:2，並把這條 TLS 連線收到的 server 葉憑證 SHA-256 納入 HMAC：
//     msg = 標籤 v2 ‖ nonce ‖ 憑證 SHA-256（32 bytes）
// 中間人就算把證明原封不動轉送，也對不上另一條 TLS 連線的憑證。舊 server 沒廣告 → 走 v1 不變。
//
// 相容：舊 server 不給 nonce → client 不宣告、不送（舊 server 會把不認得的 stream #0 標記整段丟掉）；
//       舊 client 不認得那一行 → 不宣告、不送（或只走 v1），server 照舊不驗證。

#include <stddef.h>
#include <string.h>

#define QUIC_SESSION_PROOF_MARKER   0x41  // 'A'
#define QUIC_SESSION_PROOF_LEN      32
#define QUIC_SESSION_PROOF_MSG_LEN  (1 + QUIC_SESSION_PROOF_LEN)
#define QUIC_SESSION_NONCE_LEN      16
#define QUIC_SESSION_KEY_LEN        16
// HMAC 訊息的前綴（ASCII，不含結尾 NUL）
#define QUIC_SESSION_PROOF_LABEL    "VipleStream QUIC session proof v1"
#define QUIC_SESSION_PROOF_LABEL_V2 "VipleStream QUIC session proof v2"
#define QUIC_SESSION_CERT_SHA256_LEN 32
// SDP 屬性名稱：不可是其他屬性的子字串（這裡用 strstr 找）
#define QUIC_SESSION_PROOF_SDP_ATTR    "x-viple-quic-proof"
#define QUIC_SESSION_PROOF_V2_SDP_ATTR "x-viple-quic-proof-v2"
// HMAC 訊息長度（標籤＋nonce；v2 再加憑證 SHA-256）
#define QUIC_SESSION_PROOF_INPUT_LEN    (sizeof(QUIC_SESSION_PROOF_LABEL) - 1 + QUIC_SESSION_NONCE_LEN)
#define QUIC_SESSION_PROOF_INPUT_V2_LEN (sizeof(QUIC_SESSION_PROOF_LABEL_V2) - 1 + QUIC_SESSION_NONCE_LEN + QUIC_SESSION_CERT_SHA256_LEN)

static inline int quicProofHexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 從 RTSP DESCRIBE 的 SDP 找 a=x-viple-quic-proof:<32 hex>，並看有沒有 a=x-viple-quic-proof-v2:1。
// 回傳 1＝找到 nonce 且格式正確（寫入 nonce；certBound 寫 1＝server 支援 v2 憑證綁定）；0＝沒有或格式不對
// （當成舊 server，不宣告、不送證明）。值後面只能接行尾、空白或字串結尾。
static inline int quicProofParseSdpEx(const char* payload, unsigned char nonce[QUIC_SESSION_NONCE_LEN], int* certBound)
{
    const char* p;
    int i;
    if (certBound != NULL) {
        *certBound = 0;
    }
    if (payload == NULL) {
        return 0;
    }
    p = strstr(payload, QUIC_SESSION_PROOF_SDP_ATTR ":");
    if (p == NULL) {
        return 0;
    }
    p += sizeof(QUIC_SESSION_PROOF_SDP_ATTR ":") - 1;
    for (i = 0; i < QUIC_SESSION_NONCE_LEN; i++) {
        int hi = quicProofHexNibble(p[2 * i]);
        int lo;
        if (hi < 0) {
            return 0;
        }
        lo = quicProofHexNibble(p[2 * i + 1]);
        if (lo < 0) {
            return 0;
        }
        nonce[i] = (unsigned char)((hi << 4) | lo);
    }
    p += 2 * QUIC_SESSION_NONCE_LEN;
    if (*p != '\0' && *p != '\r' && *p != '\n' && *p != ' ' && *p != '\t') {
        return 0;
    }
    if (certBound != NULL) {
        const char* v2 = strstr(payload, QUIC_SESSION_PROOF_V2_SDP_ATTR ":");
        if (v2 != NULL) {
            v2 += sizeof(QUIC_SESSION_PROOF_V2_SDP_ATTR ":") - 1;
            if (v2[0] == '1' &&
                (v2[1] == '\0' || v2[1] == '\r' || v2[1] == '\n' || v2[1] == ' ' || v2[1] == '\t')) {
                *certBound = 1;
            }
        }
    }
    return 1;
}

static inline int quicProofParseSdp(const char* payload, unsigned char nonce[QUIC_SESSION_NONCE_LEN])
{
    return quicProofParseSdpEx(payload, nonce, NULL);
}

// HMAC 的訊息（v1）：標籤 ‖ nonce。out 至少 QUIC_SESSION_PROOF_INPUT_LEN bytes；回傳長度
static inline int quicProofBuildHmacInput(const unsigned char nonce[QUIC_SESSION_NONCE_LEN], unsigned char* out)
{
    const size_t labelLen = sizeof(QUIC_SESSION_PROOF_LABEL) - 1;
    memcpy(out, QUIC_SESSION_PROOF_LABEL, labelLen);
    memcpy(out + labelLen, nonce, QUIC_SESSION_NONCE_LEN);
    return (int)(labelLen + QUIC_SESSION_NONCE_LEN);
}

// HMAC 的訊息（v2）：標籤 v2 ‖ nonce ‖ 憑證 SHA-256。out 至少 QUIC_SESSION_PROOF_INPUT_V2_LEN bytes；回傳長度
static inline int quicProofBuildHmacInputV2(const unsigned char nonce[QUIC_SESSION_NONCE_LEN],
                                            const unsigned char certSha256[QUIC_SESSION_CERT_SHA256_LEN],
                                            unsigned char* out)
{
    const size_t labelLen = sizeof(QUIC_SESSION_PROOF_LABEL_V2) - 1;
    memcpy(out, QUIC_SESSION_PROOF_LABEL_V2, labelLen);
    memcpy(out + labelLen, nonce, QUIC_SESSION_NONCE_LEN);
    memcpy(out + labelLen + QUIC_SESSION_NONCE_LEN, certSha256, QUIC_SESSION_CERT_SHA256_LEN);
    return (int)(labelLen + QUIC_SESSION_NONCE_LEN + QUIC_SESSION_CERT_SHA256_LEN);
}

// stream #0 的第一則：0x41 ‖ 證明
static inline void quicProofBuildMessage(const unsigned char proof[QUIC_SESSION_PROOF_LEN],
                                         unsigned char msg[QUIC_SESSION_PROOF_MSG_LEN])
{
    msg[0] = QUIC_SESSION_PROOF_MARKER;
    memcpy(msg + 1, proof, QUIC_SESSION_PROOF_LEN);
}

// 這次 QUIC 連線要不要送證明：server 有給 nonce、client 在 ANNOUNCE 宣告了、這場真的走 QUIC
static inline int quicProofShouldSend(int serverOffered, int announced, int useQuic)
{
    return serverOffered && announced && useQuic;
}
