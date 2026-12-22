#pragma once

// §REVIEW-1213 H4：QUIC 連線的 server 憑證指紋比對規則（純邏輯，單元測試在 moonlight-qt/tests/quic_cert_pin/）。
//
// 背景：host 的 QUIC 用另一張自簽 ECDSA 憑證（quic_cert_ec.pem），client 原本用 picoquic 的 null verifier，
// 路徑上的人可以冒充 server。2.1.14 起 host 在已配對的 /launch、/resume 回應裡帶
// <VipleStreamQuicCertSha256>（葉憑證 DER 的 SHA-256，64 個十六進位字元），client 交給 common-c 比對。
//
// 使用者決定的規則（12-13）：
//   - host 沒回指紋（舊 host）：放行，記 log（不驗證）。
//   - host 有回指紋：一定要對上；對不上（或回的格式不對、TLS 沒給憑證）就拒絕連線。

#include <stddef.h>

#define QUIC_PIN_SHA256_LEN 32
#define QUIC_PIN_HEX_LEN    64

typedef enum {
    QUIC_PIN_NONE = 0,        // host 沒給指紋（NULL 或空字串）
    QUIC_PIN_PARSED = 1,      // 64 個十六進位字元，已轉成 32 bytes
    QUIC_PIN_BAD_FORMAT = 2,  // 有給、但不是 64 個十六進位字元：當成對不上，不可當成「沒有」
} QUIC_PIN_STATE;

typedef enum {
    QUIC_PIN_ACCEPT_UNVERIFIED = 0,  // 沒有指紋：放行（不驗證）
    QUIC_PIN_MATCH = 1,              // 對上
    QUIC_PIN_MISMATCH = 2,           // 對不上、格式不對、或沒有憑證可比：拒絕
} QUIC_PIN_RESULT;

static inline int quicPinHexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 把 host 回的十六進位字串轉成 32 bytes。大小寫都收；前後不准有空白或其他字元。
static inline QUIC_PIN_STATE quicPinParseHex(const char* hex, unsigned char out[QUIC_PIN_SHA256_LEN])
{
    size_t n = 0;
    size_t i;

    if (hex == NULL || hex[0] == '\0') {
        return QUIC_PIN_NONE;
    }
    while (hex[n] != '\0' && n <= QUIC_PIN_HEX_LEN) {
        n++;
    }
    if (n != QUIC_PIN_HEX_LEN) {
        return QUIC_PIN_BAD_FORMAT;
    }
    for (i = 0; i < QUIC_PIN_SHA256_LEN; i++) {
        const int hi = quicPinHexNibble(hex[2 * i]);
        const int lo = quicPinHexNibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return QUIC_PIN_BAD_FORMAT;
        }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return QUIC_PIN_PARSED;
}

// actual：TLS 收到的葉憑證 DER 的 SHA-256；NULL＝沒有憑證可比（例如 server 沒送 Certificate）。
// 比對不提早跳出（固定時間），雖然指紋不是祕密，習慣上照做。
static inline QUIC_PIN_RESULT quicPinCheck(QUIC_PIN_STATE state,
                                           const unsigned char expected[QUIC_PIN_SHA256_LEN],
                                           const unsigned char* actual)
{
    unsigned char diff = 0;
    size_t i;

    if (state == QUIC_PIN_NONE) {
        return QUIC_PIN_ACCEPT_UNVERIFIED;
    }
    if (state != QUIC_PIN_PARSED || expected == NULL || actual == NULL) {
        return QUIC_PIN_MISMATCH;
    }
    for (i = 0; i < QUIC_PIN_SHA256_LEN; i++) {
        diff |= (unsigned char)(expected[i] ^ actual[i]);
    }
    return diff == 0 ? QUIC_PIN_MATCH : QUIC_PIN_MISMATCH;
}

// 握手完成時再確認一次：有指紋卻沒有跑過比對（例如 TLS 用 ticket 續連，server 不送憑證）就不算通過。
static inline int quicPinHandshakeAcceptable(QUIC_PIN_STATE state, int verifiedMatch)
{
    return state == QUIC_PIN_NONE || verifiedMatch != 0;
}

// §QUIC-PIN（T59）：指紋是從哪條通道拿到的、能不能採信。
// 直連的 /launch、/resume 走已配對的雙向 TLS，一定可信；經中繼時指紋在 relay 轉回的回應裡，
// 只有那條通道是驗證過的 wss（RelayTls 的系統信任或釘選）才可信。relay PSK 不算：它只驗證註冊的身分，
// 明文 ws 上的人照樣能改回應裡的指紋。
typedef enum {
    QUIC_PIN_CHANNEL_DIRECT = 0,
    QUIC_PIN_CHANNEL_RELAY_VERIFIED = 1,
    QUIC_PIN_CHANNEL_RELAY_UNVERIFIED = 2,
} QUIC_PIN_CHANNEL;

static inline QUIC_PIN_CHANNEL quicPinChannel(int viaRelay, int relayTlsVerified)
{
    if (!viaRelay) {
        return QUIC_PIN_CHANNEL_DIRECT;
    }
    return relayTlsVerified
               ? QUIC_PIN_CHANNEL_RELAY_VERIFIED
               : QUIC_PIN_CHANNEL_RELAY_UNVERIFIED;
}

static inline int quicPinChannelTrusted(QUIC_PIN_CHANNEL channel)
{
    return channel != QUIC_PIN_CHANNEL_RELAY_UNVERIFIED;
}
