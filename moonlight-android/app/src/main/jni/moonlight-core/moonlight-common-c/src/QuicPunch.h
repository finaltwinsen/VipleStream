// §Q-PUNCH：MP-QUIC 加開路徑打洞的純函式（訊息編解碼、STUN 解析、位址與限流判斷）。
// 這裡不碰 socket、不睡覺、不持有 picoquic 狀態；網路I/O 與等待由 QuicTransport.c 的復原執行緒做，
// host 端對應的純函式在 Sunshine/src/quic_punch_policy.h，兩份實作同一份線上格式。
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ── §Q-PUNCH 線上格式（兩端共用同一份說明，逐字相同）──────────────────
// Datagram 訊息走專用 flow QUIC_FLOW_PUNCH=5，payload 是 4-byte flow header 之後的內容：
//   MSG（30 bytes）：[0..3] magic "VPQP"、[4] version=1、[5] type（1=REQ、2=RSP）、
//     [6..7] 保留必為 0、[8..23] nonce（16 bytes，不可全 0）、
//     [24..27] IPv4 位址（網路位元組序）、[28..29] 埠（網路位元組序，不可為 0）。
//     REQ 的位址是 client 對外位址，RSP 的位址是 host 對外位址。
// 原始 UDP 探測封包（不是 QUIC datagram，28 bytes）：
//   [0]=0x00、[1..4] magic "VPQK"、[5] version=1、
//   [6] kind（1=host 探測、2=client 探測、3=ACK）、[7] 保留必為 0、
//   [8..23] nonce、[24..25] 序號（網路位元組序）、[26..27] 保留必為 0。
//   第一個 byte 0x00 讓前兩個 bit 是 00，不像 QUIC（合法 QUIC 第一個 byte 的 0x40 bit 為 1），
//   host 的 QUIC socket 收到時可先分辨、不可丟給 picoquic。
// STUN：RFC 5389 Binding Request／Success Response，cookie 0x2112A442，交易編號 12 bytes；
//   回應的對外位址讀 XOR-MAPPED-ADDRESS 或 MAPPED-ADDRESS（IPv4、屬性長度 8），
//   截斷、長度不符、交易編號不符一律拒絕。API 的 IPv4 一律用主機位元組序 uint32
//   （例如 203.0.113.7 是 0xCB007107）；上線位元組由編碼函式轉成網路位元組序。
// ────────────────────────────────────────────────────────────────

#define QUIC_PUNCH_FLOW_TYPE        5
#define QUIC_PUNCH_NONCE_LEN        16
#define QUIC_PUNCH_MSG_LEN          30
#define QUIC_PUNCH_PROBE_LEN        28
#define QUIC_PUNCH_VERSION          1
#define QUIC_PUNCH_MSG_REQ          1
#define QUIC_PUNCH_MSG_RSP          2
#define QUIC_PUNCH_PROBE_HOST       1
#define QUIC_PUNCH_PROBE_CLIENT     2
#define QUIC_PUNCH_PROBE_ACK        3

#define QUIC_PUNCH_HOST_PROBE_COUNT 20
#define QUIC_PUNCH_PROBE_INTERVAL_US 100000ULL
#define QUIC_PUNCH_REQ_RETRY_MS     300
#define QUIC_PUNCH_REQ_MAX_SENDS    5
#define QUIC_PUNCH_CLIENT_WAIT_US   3000000ULL
#define QUIC_PUNCH_STUN_WAIT_MS     1000
#define QUIC_PUNCH_STUN_SENDS       2  // 初送一次、重送一次
#define QUIC_PUNCH_EXT_CACHE_US     20000000ULL
#define QUIC_PUNCH_RATE_WINDOW_US   10000000ULL
#define QUIC_PUNCH_RATE_MAX_IN_WINDOW 2
#define QUIC_PUNCH_RATE_MAX_TOTAL   10

#define QUIC_PUNCH_STUN_COOKIE      0x2112A442u
#define QUIC_PUNCH_STUN_OK          0
#define QUIC_PUNCH_STUN_ERR_SHORT   (-1)
#define QUIC_PUNCH_STUN_ERR_HEADER  (-2)
#define QUIC_PUNCH_STUN_ERR_TXN     (-3)
#define QUIC_PUNCH_STUN_ERR_LENGTH  (-4)
#define QUIC_PUNCH_STUN_ERR_NOADDR  (-5)

#define QUIC_PUNCH_ADMIT_NEW          0
#define QUIC_PUNCH_ADMIT_RETRY        1
#define QUIC_PUNCH_REJECT_WINDOW      2
#define QUIC_PUNCH_REJECT_TOTAL       3

typedef struct _QUIC_PUNCH_MSG {
    uint8_t type;
    uint8_t nonce[QUIC_PUNCH_NONCE_LEN];
    uint32_t ipv4HostOrder;
    uint16_t portHostOrder;
} QUIC_PUNCH_MSG, *PQUIC_PUNCH_MSG;

typedef struct _QUIC_PUNCH_PROBE {
    uint8_t kind;
    uint16_t seq;
    uint8_t nonce[QUIC_PUNCH_NONCE_LEN];
} QUIC_PUNCH_PROBE, *PQUIC_PUNCH_PROBE;

typedef struct _QUIC_PUNCH_MAPPED {
    uint32_t ipv4HostOrder;
    uint16_t portHostOrder;
} QUIC_PUNCH_MAPPED, *PQUIC_PUNCH_MAPPED;

// host 端限流狀態（只在 host IO 執行緒碰）。重送同一 nonce＋位址的一次打洞不算新次數。
typedef struct _QUIC_PUNCH_LIMITER {
    uint64_t stampsUs[QUIC_PUNCH_RATE_MAX_TOTAL];
    int total;
    uint8_t lastNonce[QUIC_PUNCH_NONCE_LEN];
    uint32_t lastIpv4HostOrder;
    uint16_t lastPortHostOrder;
    int hasLast;
} QUIC_PUNCH_LIMITER, *PQUIC_PUNCH_LIMITER;

static inline uint16_t quicPunchRd16(const uint8_t* p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t quicPunchRd32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void quicPunchWr16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void quicPunchWr32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static inline int quicPunchNonceZero(const uint8_t* nonce)
{
    uint8_t acc = 0;
    int i;
    for (i = 0; i < QUIC_PUNCH_NONCE_LEN; i++) {
        acc |= nonce[i];
    }
    return acc == 0;
}

static inline int quicPunchEncodeMsg(uint8_t type, const uint8_t* nonce,
                                     uint32_t ipv4HostOrder, uint16_t portHostOrder,
                                     uint8_t* out, int outCap)
{
    if (out == NULL || nonce == NULL || outCap < QUIC_PUNCH_MSG_LEN) {
        return -1;
    }
    if (type != QUIC_PUNCH_MSG_REQ && type != QUIC_PUNCH_MSG_RSP) {
        return -1;
    }
    if (quicPunchNonceZero(nonce) || portHostOrder == 0) {
        return -1;
    }
    memset(out, 0, QUIC_PUNCH_MSG_LEN);
    out[0] = 'V'; out[1] = 'P'; out[2] = 'Q'; out[3] = 'P';
    out[4] = QUIC_PUNCH_VERSION;
    out[5] = type;
    memcpy(out + 8, nonce, QUIC_PUNCH_NONCE_LEN);
    quicPunchWr32(out + 24, ipv4HostOrder);
    quicPunchWr16(out + 28, portHostOrder);
    return QUIC_PUNCH_MSG_LEN;
}

static inline int quicPunchDecodeMsg(const uint8_t* data, int len, QUIC_PUNCH_MSG* out)
{
    if (data == NULL || out == NULL || len != QUIC_PUNCH_MSG_LEN) {
        return -1;
    }
    if (data[0] != 'V' || data[1] != 'P' || data[2] != 'Q' || data[3] != 'P') {
        return -1;
    }
    if (data[4] != QUIC_PUNCH_VERSION || data[6] != 0 || data[7] != 0) {
        return -1;
    }
    if (data[5] != QUIC_PUNCH_MSG_REQ && data[5] != QUIC_PUNCH_MSG_RSP) {
        return -1;
    }
    if (quicPunchNonceZero(data + 8)) {
        return -1;
    }
    if (quicPunchRd16(data + 28) == 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->type = data[5];
    memcpy(out->nonce, data + 8, QUIC_PUNCH_NONCE_LEN);
    out->ipv4HostOrder = quicPunchRd32(data + 24);
    out->portHostOrder = quicPunchRd16(data + 28);
    return 0;
}

static inline int quicPunchProbeKindValid(uint8_t kind)
{
    return kind == QUIC_PUNCH_PROBE_HOST || kind == QUIC_PUNCH_PROBE_CLIENT ||
           kind == QUIC_PUNCH_PROBE_ACK;
}

static inline int quicPunchEncodeProbe(uint8_t kind, const uint8_t* nonce, uint16_t seq,
                                       uint8_t* out, int outCap)
{
    if (out == NULL || nonce == NULL || outCap < QUIC_PUNCH_PROBE_LEN) {
        return -1;
    }
    if (!quicPunchProbeKindValid(kind) || quicPunchNonceZero(nonce)) {
        return -1;
    }
    memset(out, 0, QUIC_PUNCH_PROBE_LEN);
    out[0] = 0x00;
    out[1] = 'V'; out[2] = 'P'; out[3] = 'Q'; out[4] = 'K';
    out[5] = QUIC_PUNCH_VERSION;
    out[6] = kind;
    memcpy(out + 8, nonce, QUIC_PUNCH_NONCE_LEN);
    quicPunchWr16(out + 24, seq);
    return QUIC_PUNCH_PROBE_LEN;
}

static inline int quicPunchDecodeProbe(const uint8_t* data, int len, QUIC_PUNCH_PROBE* out)
{
    if (data == NULL || out == NULL || len != QUIC_PUNCH_PROBE_LEN) {
        return -1;
    }
    if (data[0] != 0x00 || data[1] != 'V' || data[2] != 'P' || data[3] != 'Q' ||
        data[4] != 'K' || data[5] != QUIC_PUNCH_VERSION || data[7] != 0 ||
        data[26] != 0 || data[27] != 0) {
        return -1;
    }
    if (!quicPunchProbeKindValid(data[6]) || quicPunchNonceZero(data + 8)) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->kind = data[6];
    out->seq = quicPunchRd16(data + 24);
    memcpy(out->nonce, data + 8, QUIC_PUNCH_NONCE_LEN);
    return 0;
}

// 只看外形（長度＋magic＋版號＋kind），不驗 nonce；給「這是不是打洞探測封包，要不要攔下不要丟 picoquic」用。
static inline int quicPunchLooksLikeProbe(const uint8_t* data, int len)
{
    if (data == NULL || len != QUIC_PUNCH_PROBE_LEN) {
        return 0;
    }
    return data[0] == 0x00 && data[1] == 'V' && data[2] == 'P' && data[3] == 'Q' &&
           data[4] == 'K' && data[5] == QUIC_PUNCH_VERSION &&
           quicPunchProbeKindValid(data[6]);
}

// 合法 QUIC 封包第一個 byte 的 fixed bit（0x40）必為 1；打洞探測封包第一個 byte 是 0x00，不像 QUIC。
static inline int quicPunchLooksLikeQuic(const uint8_t* data, int len)
{
    if (data == NULL || len <= 0) {
        return 0;
    }
    return (data[0] & 0x40u) != 0;
}

// §Q-PUNCH：任務列舉的不可達目的位址（私有、loopback、link-local、CGNAT、multicast、廣播、0/8、240/4）
// 之外才是公網單播 IPv4。入參是主機位元組序。
static inline int quicPunchIsPublicUnicastIPv4(uint32_t ipv4HostOrder)
{
    const uint32_t a = (ipv4HostOrder >> 24) & 0xFFu;
    const uint32_t b = (ipv4HostOrder >> 16) & 0xFFu;
    if (a == 0 || a == 10 || a == 127 || a >= 224) {
        return 0;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return 0;
    }
    if (a == 192 && b == 168) {
        return 0;
    }
    if (a == 100 && b >= 64 && b <= 127) {
        return 0;
    }
    if (a == 169 && b == 254) {
        return 0;
    }
    return 1;
}

// 兩台 STUN 的對外埠不同＝映射隨目的地變（symmetric），仍試一次只是成功率低，要記下來。
// 回傳 1=symmetric、0=不是、-1=資訊不足（任一台沒查到）。
static inline int quicPunchSymmetric(uint16_t port1, uint16_t port2, int have1, int have2)
{
    if (!have1 || !have2) {
        return -1;
    }
    return port1 != port2 ? 1 : 0;
}

// 失敗退避（µs）：第 1、2、3 次失敗後等 60、120、300 秒，第 4 次失敗起整場不再試（網路變動重置由呼叫端做）。
static inline uint64_t quicPunchBackoffUs(int fails)
{
    switch (fails) {
    case 1: return 60000000ULL;
    case 2: return 120000000ULL;
    case 3: return 300000000ULL;
    default:
        return fails <= 0 ? 0 : ~(uint64_t)0;
    }
}

// host 對外位址快取是否還新鮮（20 秒）。時鐘倒退視為不新鮮，重新查。
static inline int quicPunchExtCacheFresh(uint64_t cachedUs, uint64_t nowUs, int valid)
{
    if (!valid || nowUs < cachedUs) {
        return 0;
    }
    return (nowUs - cachedUs) < QUIC_PUNCH_EXT_CACHE_US;
}

// host 是否可回應這條連線的打洞要求：必須是場次登記表裡的連線、協商了打洞、已 ready；
// 綁了場次證明的還要證明已驗證。舊式登記（沒證明）靠 stream.cpp 的場次閘門安裝才會協商到打洞。
static inline int quicPunchHostMayServe(int inSessions, int proofBound, int proofVerified,
                                       int punchNegotiated, int ready)
{
    if (!inSessions || !punchNegotiated || !ready) {
        return 0;
    }
    if (proofBound && !proofVerified) {
        return 0;
    }
    return 1;
}

// host 限流：每場每 10 秒最多 2 次新的打洞交換、每場合計最多 10 次。
// 同一個 nonce＋位址的重送（client 沒等到回應時的重送）算同一次，不佔額度；新 nonce 才計數。
static inline int quicPunchHostAdmit(QUIC_PUNCH_LIMITER* st, uint64_t nowUs,
                                     const uint8_t* nonce, uint32_t ipv4HostOrder,
                                     uint16_t portHostOrder)
{
    int i;
    int inWindow = 0;

    if (st == NULL || nonce == NULL) {
        return QUIC_PUNCH_REJECT_WINDOW;
    }
    if (st->hasLast && st->lastIpv4HostOrder == ipv4HostOrder &&
        st->lastPortHostOrder == portHostOrder &&
        memcmp(st->lastNonce, nonce, QUIC_PUNCH_NONCE_LEN) == 0) {
        return QUIC_PUNCH_ADMIT_RETRY;
    }
    if (st->total >= QUIC_PUNCH_RATE_MAX_TOTAL) {
        return QUIC_PUNCH_REJECT_TOTAL;
    }
    for (i = 0; i < st->total; i++) {
        if (nowUs >= st->stampsUs[i] &&
            nowUs - st->stampsUs[i] < QUIC_PUNCH_RATE_WINDOW_US) {
            inWindow++;
        }
    }
    if (inWindow >= QUIC_PUNCH_RATE_MAX_IN_WINDOW) {
        return QUIC_PUNCH_REJECT_WINDOW;
    }
    st->stampsUs[st->total++] = nowUs;
    memcpy(st->lastNonce, nonce, QUIC_PUNCH_NONCE_LEN);
    st->lastIpv4HostOrder = ipv4HostOrder;
    st->lastPortHostOrder = portHostOrder;
    st->hasLast = 1;
    return QUIC_PUNCH_ADMIT_NEW;
}

static inline int quicPunchBuildStunRequest(const uint8_t* txn, uint8_t* out, int outCap)
{
    if (txn == NULL || out == NULL || outCap < 20) {
        return -1;
    }
    memset(out, 0, 20);
    quicPunchWr16(out, 0x0001);
    quicPunchWr16(out + 2, 0);
    quicPunchWr32(out + 4, QUIC_PUNCH_STUN_COOKIE);
    memcpy(out + 8, txn, 12);
    return 20;
}

// 只給單元測試模擬 STUN 伺服器回應（生產程式不呼叫）：用另一端的編碼函式產生回應資料，
// 避免兩端用同一個誤解自己手寫位元組互測。withUnknownAttr 時在對外位址屬性前塞一個未知屬性。
static inline int quicPunchBuildStunSuccessResponse(const uint8_t* txn,
                                                    uint32_t ipv4HostOrder, uint16_t portHostOrder,
                                                    int useXor, int withUnknownAttr,
                                                    uint8_t* out, int outCap)
{
    const int addrAttrLen = 12;
    const int unknownLen = withUnknownAttr ? 8 : 0;
    const int total = 20 + unknownLen + addrAttrLen;
    uint8_t* attr;
    if (txn == NULL || out == NULL || outCap < total || portHostOrder == 0) {
        return -1;
    }
    memset(out, 0, (size_t)total);
    quicPunchWr16(out, 0x0101);
    quicPunchWr16(out + 2, (uint16_t)(total - 20));
    quicPunchWr32(out + 4, QUIC_PUNCH_STUN_COOKIE);
    memcpy(out + 8, txn, 12);
    attr = out + 20;
    if (withUnknownAttr) {
        quicPunchWr16(attr, 0x8001);
        quicPunchWr16(attr + 2, 4);
        attr[4] = 'T'; attr[5] = 'E'; attr[6] = 'S'; attr[7] = 'T';
        attr += 8;
    }
    quicPunchWr16(attr, useXor ? 0x0020 : 0x0001);
    quicPunchWr16(attr + 2, 8);
    attr[4] = 0;
    attr[5] = 1;
    if (useXor) {
        quicPunchWr16(attr + 6, (uint16_t)(portHostOrder ^ (QUIC_PUNCH_STUN_COOKIE >> 16)));
        quicPunchWr32(attr + 8, ipv4HostOrder ^ QUIC_PUNCH_STUN_COOKIE);
    } else {
        quicPunchWr16(attr + 6, portHostOrder);
        quicPunchWr32(attr + 8, ipv4HostOrder);
    }
    return total;
}

// 前兩個 bit 是 00 且 cookie 正確，才可能是 STUN 回應（交易編號還要另外比對）。
static inline int quicPunchStunCandidate(const uint8_t* data, int len)
{
    if (data == NULL || len < 8) {
        return 0;
    }
    if ((data[0] & 0xC0u) != 0) {
        return 0;
    }
    return quicPunchRd32(data + 4) == QUIC_PUNCH_STUN_COOKIE;
}

static inline int quicPunchParseStunResponse(const uint8_t* data, int len,
                                             const uint8_t* expectedTxn,
                                             QUIC_PUNCH_MAPPED* out)
{
    int msgLen;
    int end;
    int off;

    if (data == NULL || expectedTxn == NULL || out == NULL) {
        return QUIC_PUNCH_STUN_ERR_SHORT;
    }
    if (len < 20) {
        return QUIC_PUNCH_STUN_ERR_SHORT;
    }
    if ((data[0] & 0xC0u) != 0 || quicPunchRd16(data) != 0x0101 ||
        quicPunchRd32(data + 4) != QUIC_PUNCH_STUN_COOKIE) {
        return QUIC_PUNCH_STUN_ERR_HEADER;
    }
    if (memcmp(data + 8, expectedTxn, 12) != 0) {
        return QUIC_PUNCH_STUN_ERR_TXN;
    }
    msgLen = quicPunchRd16(data + 2);
    if (msgLen > len - 20) {
        return QUIC_PUNCH_STUN_ERR_LENGTH;
    }
    end = 20 + msgLen;
    off = 20;
    while (off < end) {
        uint16_t atype;
        uint16_t alen;
        uint32_t padded;
        if (end - off < 4) {
            return QUIC_PUNCH_STUN_ERR_LENGTH;
        }
        atype = (uint16_t)(quicPunchRd16(data + off));
        alen = quicPunchRd16(data + off + 2);
        padded = ((uint32_t)alen + 3u) & ~3u;
        if ((uint32_t)(end - off - 4) < padded) {
            return QUIC_PUNCH_STUN_ERR_LENGTH;
        }
        if (atype == 0x0020 || atype == 0x0001) {
            uint16_t rawPort;
            uint32_t rawAddr;
            if (alen != 8 || data[off + 5] != 1) {
                return QUIC_PUNCH_STUN_ERR_LENGTH;
            }
            rawPort = quicPunchRd16(data + off + 6);
            rawAddr = quicPunchRd32(data + off + 8);
            if (atype == 0x0020) {
                out->ipv4HostOrder = rawAddr ^ QUIC_PUNCH_STUN_COOKIE;
                out->portHostOrder = (uint16_t)(rawPort ^ (QUIC_PUNCH_STUN_COOKIE >> 16));
            } else {
                out->ipv4HostOrder = rawAddr;
                out->portHostOrder = rawPort;
            }
            return QUIC_PUNCH_STUN_OK;
        }
        off += 4 + (int)padded;
    }
    return QUIC_PUNCH_STUN_ERR_NOADDR;
}

#ifdef __cplusplus
}  // extern "C"
#endif
