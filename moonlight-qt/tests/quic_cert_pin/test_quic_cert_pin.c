// §REVIEW-1213 H4：QUIC server 憑證指紋的比對規則（使用者 12-13 決定）：
//   - host 沒給指紋（舊 host）：放行、不驗證；
//   - host 有給：一定要對上；格式不對、沒有憑證可比、對不上都拒絕；
//   - 有指紋卻沒有比對過（例如 TLS 續連沒送憑證）不算握手通過。
#include <stdio.h>
#include <string.h>
#include "QuicCertPin.h"

static int g_fail = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); g_fail++; } } while (0)

static const char* kHex = "00112233445566778899aabbccddeeff00112233445566778899AABBCCDDEEFF";

int main(void)
{
    unsigned char exp[QUIC_PIN_SHA256_LEN];
    unsigned char act[QUIC_PIN_SHA256_LEN];
    int i;

    // 解析
    CHECK(quicPinParseHex(NULL, exp) == QUIC_PIN_NONE, "NULL = no fingerprint");
    CHECK(quicPinParseHex("", exp) == QUIC_PIN_NONE, "empty = no fingerprint");
    CHECK(quicPinParseHex(kHex, exp) == QUIC_PIN_PARSED, "64 hex chars, mixed case");
    CHECK(exp[0] == 0x00 && exp[1] == 0x11 && exp[15] == 0xff && exp[31] == 0xff, "parsed bytes");
    CHECK(quicPinParseHex("0011", exp) == QUIC_PIN_BAD_FORMAT, "too short");
    {
        char longHex[80];
        memset(longHex, 'a', sizeof(longHex));
        longHex[65] = '\0';
        CHECK(quicPinParseHex(longHex, exp) == QUIC_PIN_BAD_FORMAT, "65 chars");
        longHex[64] = '\0';  // 64 個 'a'（合法），下面改一個字元
        longHex[10] = 'g';
        CHECK(quicPinParseHex(longHex, exp) == QUIC_PIN_BAD_FORMAT, "non-hex char");
        longHex[10] = ' ';
        CHECK(quicPinParseHex(longHex, exp) == QUIC_PIN_BAD_FORMAT, "space inside");
    }
    CHECK(quicPinParseHex("!", exp) == QUIC_PIN_BAD_FORMAT, "client marker for over-long value");

    // 比對
    quicPinParseHex(kHex, exp);
    memcpy(act, exp, sizeof(act));
    CHECK(quicPinCheck(QUIC_PIN_PARSED, exp, act) == QUIC_PIN_MATCH, "same digest matches");
    for (i = 0; i < QUIC_PIN_SHA256_LEN; i++) {
        memcpy(act, exp, sizeof(act));
        act[i] ^= 0x01;
        if (quicPinCheck(QUIC_PIN_PARSED, exp, act) != QUIC_PIN_MISMATCH) {
            printf("FAIL: one-bit difference at byte %d not detected\n", i);
            g_fail++;
        }
    }
    CHECK(quicPinCheck(QUIC_PIN_PARSED, exp, NULL) == QUIC_PIN_MISMATCH, "no certificate to check = reject");
    CHECK(quicPinCheck(QUIC_PIN_BAD_FORMAT, exp, act) == QUIC_PIN_MISMATCH, "malformed fingerprint = reject");
    CHECK(quicPinCheck(QUIC_PIN_NONE, exp, act) == QUIC_PIN_ACCEPT_UNVERIFIED, "old host = accept unverified");
    CHECK(quicPinCheck(QUIC_PIN_NONE, NULL, NULL) == QUIC_PIN_ACCEPT_UNVERIFIED, "old host, no cert = accept unverified");

    // 握手完成時
    CHECK(quicPinHandshakeAcceptable(QUIC_PIN_NONE, 0) == 1, "old host: handshake ok");
    CHECK(quicPinHandshakeAcceptable(QUIC_PIN_PARSED, 1) == 1, "pinned and verified: ok");
    CHECK(quicPinHandshakeAcceptable(QUIC_PIN_PARSED, 0) == 0, "pinned but never verified (resumption): reject");
    CHECK(quicPinHandshakeAcceptable(QUIC_PIN_BAD_FORMAT, 0) == 0, "malformed: reject");

    // §QUIC-PIN（T59）：經中繼拿到的指紋，通道有沒有驗證
    CHECK(quicPinChannel(0, 0) == QUIC_PIN_CHANNEL_DIRECT, "direct is always direct");
    CHECK(quicPinChannelTrusted(QUIC_PIN_CHANNEL_DIRECT) == 1, "direct channel is trusted");
    CHECK(quicPinChannel(1, 0) == QUIC_PIN_CHANNEL_RELAY_UNVERIFIED, "plain relay is unverified (a PSK does not change that)");
    CHECK(quicPinChannelTrusted(QUIC_PIN_CHANNEL_RELAY_UNVERIFIED) == 0, "unverified relay pin is not trusted");
    CHECK(quicPinChannel(1, 1) == QUIC_PIN_CHANNEL_RELAY_VERIFIED, "wss relay is verified");
    CHECK(quicPinChannelTrusted(QUIC_PIN_CHANNEL_RELAY_VERIFIED) == 1, "verified relay pin is trusted");

    if (g_fail == 0) {
        printf("quic_cert_pin PASS\n");
        return 0;
    }
    printf("quic_cert_pin FAIL (%d)\n", g_fail);
    return 1;
}
