// §RELAY-UDP-V2：中繼 UDP 隧道封包（moonlight-common-c 的 src/UdpTunnel.c）的單元測試。
// 用法：bash moonlight-qt/tests/relay_udp_token/build.sh
#include "UdpTunnel.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

// UdpTunnel.c 只用到 PlatformCrypto 的這一個函式；PlatformCrypto.c 會帶進整個 common-c，這裡照它的 OpenSSL 版實作
extern "C" void PltHmac256(const unsigned char* key, int keyLength,
                           const unsigned char* data, int dataLength,
                           unsigned char out[32])
{
    unsigned int outLen = 0;
    HMAC(EVP_sha256(), key, keyLength, data, (size_t)dataLength, out, &outLen);
}

static const uint8_t kPayload[5] = {'v', 'i', 'p', 'l', 'e'};
static const uint64_t kVectorSeq = 0x010203040506ull;

// tag 用 Python 的 hmac/hashlib 另外算出來寫死：HMAC-SHA256(00..0f, bytes[0:16] || "viple")[:16]
static const uint8_t kVector[37] = {
    'V', 'Q', 0x02, 0x00, 0x12, 0x34, 0xbb, 0x7e, 0xc3, 0x50, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
    0x1a, 0xe6, 0xb5, 0x34, 0x06, 0x38, 0x48, 0x52, 0xe8, 0x43, 0x5a, 0x6c, 0x41, 0x79, 0x79, 0x06,
    'v', 'i', 'p', 'l', 'e'};

static void fillKey(uint8_t key[16], uint8_t first)
{
    for (int i = 0; i < 16; i++) {
        key[i] = (uint8_t)(first + i);
    }
}

// relay 的角色：驗送出端的 tag，換成接收端的 key 重簽，seq 不變
static std::vector<uint8_t> relayForward(const VpTunnelFlowV2& relaySide, const std::vector<uint8_t>& in)
{
    uint64_t seq = 0;
    uint16_t src = 0, dst = 0;
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    if (!VpTunnelV2_parse(&relaySide, in.data(), in.size(), &seq, &src, &dst, &payload, &payloadLen)) {
        return {};
    }
    std::vector<uint8_t> out(in.size());
    CHECK(VpTunnelV2_encode(&relaySide, seq, src, dst, payload, payloadLen, out.data(), out.size()) == out.size());
    return out;
}

static void testVector()
{
    VpTunnelFlowV2 flow = {};
    flow.flow_id = 0x1234;
    fillKey(flow.send_token, 0);
    fillKey(flow.recv_token, 0);

    uint8_t out[64];
    CHECK(VpTunnelV2_encode(&flow, kVectorSeq, 47998, 50000, kPayload, sizeof(kPayload), out, sizeof(out)) == sizeof(kVector));
    CHECK(memcmp(out, kVector, sizeof(kVector)) == 0);

    uint64_t seq = 0;
    uint16_t src = 0, dst = 0;
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    CHECK(VpTunnelV2_parse(&flow, kVector, sizeof(kVector), &seq, &src, &dst, &payload, &payloadLen) == 1);
    CHECK(seq == kVectorSeq);
    CHECK(src == 47998);
    CHECK(dst == 50000);
    CHECK(payload == kVector + 32);
    CHECK(payloadLen == 5);

    // 任何一個位元改掉都不能過（標頭、tag、payload）
    int accepted = 0;
    for (size_t bit = 0; bit < sizeof(kVector) * 8; bit++) {
        uint8_t bad[sizeof(kVector)];
        memcpy(bad, kVector, sizeof(bad));
        bad[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        accepted += VpTunnelV2_parse(&flow, bad, sizeof(bad), &seq, &src, &dst, &payload, &payloadLen);
    }
    CHECK(accepted == 0);

    // 截短、加長
    for (size_t len = 0; len < sizeof(kVector); len++) {
        accepted += VpTunnelV2_parse(&flow, kVector, len, &seq, &src, &dst, &payload, &payloadLen);
    }
    CHECK(accepted == 0);
    uint8_t longer[sizeof(kVector) + 1] = {};
    memcpy(longer, kVector, sizeof(kVector));
    CHECK(VpTunnelV2_parse(&flow, longer, sizeof(longer), &seq, &src, &dst, &payload, &payloadLen) == 0);
}

// tag 正確但欄位不合法的封包也要丟
static void testSignedButIllegalHeader()
{
    VpTunnelFlowV2 flow = {};
    flow.flow_id = 0x1234;
    fillKey(flow.send_token, 0);
    fillKey(flow.recv_token, 0);
    auto accepts = [&](size_t offset, uint8_t value, size_t count) {
        uint8_t pkt[sizeof(kVector)];
        uint8_t signedPart[16 + 5];
        memcpy(pkt, kVector, sizeof(pkt));
        memset(pkt + offset, value, count);
        memcpy(signedPart, pkt, 16);
        memcpy(signedPart + 16, pkt + 32, 5);
        VpTunnel_hmac16(flow.send_token, signedPart, sizeof(signedPart), pkt + 16);
        return VpTunnelV2_parse(&flow, pkt, sizeof(pkt), nullptr, nullptr, nullptr, nullptr, nullptr) == 1;
    };
    CHECK(accepts(6, 0x55, 2));    // 對照組：只改 src_port 重簽就會過
    CHECK(!accepts(2, 0x01, 1));   // version
    CHECK(!accepts(2, 0x03, 1));
    CHECK(!accepts(3, 0x01, 1));   // reserved
    CHECK(!accepts(4, 0x99, 2));   // 別條 flow
    CHECK(!accepts(10, 0x00, 6));  // seq 0
}

static void testEncodeLimits()
{
    VpTunnelFlowV2 flow = {};
    flow.flow_id = 7;
    std::vector<uint8_t> payload(5000, 0xA5);
    std::vector<uint8_t> out(6000);
    CHECK(VpTunnelV2_encode(&flow, 0, 1, 2, payload.data(), 10, out.data(), out.size()) == 0);
    CHECK(VpTunnelV2_encode(&flow, VP_UDPTUNNEL_V2_SEQ_MAX + 1, 1, 2, payload.data(), 10, out.data(), out.size()) == 0);
    CHECK(VpTunnelV2_encode(&flow, VP_UDPTUNNEL_V2_SEQ_MAX, 1, 2, payload.data(), 10, out.data(), out.size()) == 42);
    uint64_t seq = 0;
    CHECK(VpTunnelV2_parse(&flow, out.data(), 42, &seq, nullptr, nullptr, nullptr, nullptr) == 1);
    CHECK(seq == VP_UDPTUNNEL_V2_SEQ_MAX);
    CHECK(VpTunnelV2_encode(&flow, 1, 1, 2, nullptr, 10, out.data(), out.size()) == 0);
    // 空 payload 可以
    CHECK(VpTunnelV2_encode(&flow, 1, 1, 2, nullptr, 0, out.data(), 32) == 32);
    CHECK(VpTunnelV2_parse(&flow, out.data(), 32, &seq, nullptr, nullptr, nullptr, nullptr) == 1);
    // 總長 2048：payload 2016 剛好、2017 塞不下
    CHECK(VpTunnelV2_encode(&flow, 1, 1, 2, payload.data(), 2016, out.data(), 2048) == 2048);
    CHECK(VpTunnelV2_encode(&flow, 1, 1, 2, payload.data(), 2017, out.data(), 2048) == 0);
    // 超過堆疊緩衝（改走 heap）也要對
    CHECK(VpTunnelV2_encode(&flow, 9, 1, 2, payload.data(), 5000, out.data(), out.size()) == 5032);
    CHECK(VpTunnelV2_parse(&flow, out.data(), 5032, &seq, nullptr, nullptr, nullptr, nullptr) == 1);
    CHECK(seq == 9);
}

static void testReplayWindow()
{
    VpTunnelReplayWindow w = {};
    CHECK(!VpTunnelReplay_accept(&w, 0));
    CHECK(VpTunnelReplay_accept(&w, 1));
    CHECK(!VpTunnelReplay_accept(&w, 1));
    CHECK(VpTunnelReplay_accept(&w, 3));
    CHECK(VpTunnelReplay_accept(&w, 2));  // 亂序晚到
    CHECK(!VpTunnelReplay_accept(&w, 2));
    CHECK(w.max_seq == 3);

    // 視窗邊界：max=5000 時可收的最舊是 5000-2047
    w = {};
    CHECK(VpTunnelReplay_accept(&w, 5000));
    CHECK(!VpTunnelReplay_accept(&w, 5000 - 2048));
    CHECK(VpTunnelReplay_accept(&w, 5000 - 2047));
    CHECK(!VpTunnelReplay_accept(&w, 5000 - 2047));
    CHECK(w.max_seq == 5000);
    CHECK(VpTunnelReplay_accept(&w, 5001));
    CHECK(!VpTunnelReplay_accept(&w, 5000 - 2047));  // 現在在視窗外

    // 往前推 2047／2048／2049：環狀索引繞一圈後不可殘留舊紀錄
    for (uint64_t jump : {2047ull, 2048ull, 2049ull, 100000ull}) {
        w = {};
        CHECK(VpTunnelReplay_accept(&w, 10));
        CHECK(VpTunnelReplay_accept(&w, 11));
        CHECK(VpTunnelReplay_accept(&w, 11 + jump));
        CHECK(VpTunnelReplay_accept(&w, 11 + jump - 1));
        CHECK(VpTunnelReplay_accept(&w, 11 + jump - 2046));
        // 剛好落在視窗最舊的位置：jump=2047 時是收過的 11，其餘沒收過
        CHECK(VpTunnelReplay_accept(&w, 11 + jump - 2047) == (jump != 2047));
        CHECK(!VpTunnelReplay_accept(&w, 11));
        CHECK(!VpTunnelReplay_accept(&w, 10));
    }

    // 上限附近
    CHECK(VpTunnelReplay_accept(&w, VP_UDPTUNNEL_V2_SEQ_MAX));
    CHECK(VpTunnelReplay_accept(&w, VP_UDPTUNNEL_V2_SEQ_MAX - 2047));
    CHECK(!VpTunnelReplay_accept(&w, VP_UDPTUNNEL_V2_SEQ_MAX - 2048));

    // 和直接照定義寫的對照模型比對（固定種子的偽隨機序列）
    w = {};
    std::set<uint64_t> seen;
    uint64_t maxSeq = 0, base = 1;
    uint32_t rng = 12345;
    int mismatches = 0, accepted = 0, rejected = 0;
    for (int i = 0; i < 200000; i++) {
        rng = rng * 1664525u + 1013904223u;
        const uint32_t r = rng >> 8;
        base += (r % 4000 == 0) ? 3000 : (r % 3);
        const uint64_t back = (r >> 4) % 2300;
        const uint64_t seq = base > back ? base - back : 1;
        const bool expected = !seen.count(seq) && (seq > maxSeq || maxSeq - seq < 2048);
        if (expected) {
            seen.insert(seq);
            if (seq > maxSeq) maxSeq = seq;
        }
        const bool got = VpTunnelReplay_accept(&w, seq) == 1;
        mismatches += got != expected;
        (got ? accepted : rejected)++;
    }
    CHECK(mismatches == 0);
    CHECK(accepted > 1000);
    CHECK(rejected > 1000);
}

static void testEndpointV2()
{
    uint8_t a2r[16], r2b[16], b2r[16], r2a[16];
    fillKey(a2r, 0x10);
    fillKey(r2b, 0x30);
    fillKey(b2r, 0x50);
    fillKey(r2a, 0x70);
    VpTunnelEndpoint a, b;
    VpTunnelEndpoint_initV2(&a, 321, a2r, r2a);
    VpTunnelEndpoint_initV2(&b, 321, b2r, r2b);
    CHECK(a.proto == 2);
    // relay 對 A→B 方向：用 a2r 驗、用 r2b 重簽
    VpTunnelFlowV2 relayAtoB = {};
    relayAtoB.flow_id = 321;
    memcpy(relayAtoB.recv_token, a2r, 16);
    memcpy(relayAtoB.send_token, r2b, 16);

    std::vector<uint8_t> pkt(37);
    uint16_t src = 0, dst = 0;
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    std::vector<uint8_t> first;
    for (uint64_t i = 1; i <= 3; i++) {
        CHECK(VpTunnelEndpoint_encode(&a, 50000, 47998, kPayload, 5, pkt.data(), pkt.size()) == 37);
        CHECK(a.last_seq == i);
        CHECK(pkt[15] == i);
        std::vector<uint8_t> fwd = relayForward(relayAtoB, pkt);
        CHECK(fwd.size() == 37);
        CHECK(memcmp(fwd.data(), pkt.data(), 16) == 0);
        CHECK(memcmp(fwd.data() + 16, pkt.data() + 16, 16) != 0);
        // 沒經過 relay 重簽的封包，B 不收，也不會推進視窗
        CHECK(VpTunnelEndpoint_parse(&b, pkt.data(), pkt.size(), &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_INVALID);
        CHECK(b.replay.max_seq == i - 1);
        CHECK(VpTunnelEndpoint_parse(&b, fwd.data(), fwd.size(), &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_OK);
        CHECK(src == 50000);
        CHECK(dst == 47998);
        CHECK(payloadLen == 5 && memcmp(payload, "viple", 5) == 0);
        CHECK(VpTunnelEndpoint_parse(&b, fwd.data(), fwd.size(), &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_REPLAY);
        if (i == 1) first = fwd;
    }
    CHECK(VpTunnelEndpoint_parse(&b, first.data(), first.size(), &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_REPLAY);
    // A 收到自己送出的封包（反射）也不收
    CHECK(VpTunnelEndpoint_parse(&a, pkt.data(), pkt.size(), &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_INVALID);
    // 塞不下時不耗用序號
    CHECK(VpTunnelEndpoint_encode(&a, 1, 2, kPayload, 5, pkt.data(), 36) == 0);
    CHECK(a.last_seq == 3);
}

static void testNoVersionMixing()
{
    uint8_t key[16];
    fillKey(key, 0);
    VpTunnelEndpoint v1, v2;
    VpTunnelEndpoint_initV1(&v1, 0x1234, key);
    VpTunnelEndpoint_initV2(&v2, 0x1234, key, key);  // 金鑰故意相同：擋下來的只能是版本
    uint8_t p1[64], p2[64];
    const size_t n1 = VpTunnelEndpoint_encode(&v1, 47998, 50000, kPayload, 5, p1, sizeof(p1));
    const size_t n2 = VpTunnelEndpoint_encode(&v2, 47998, 50000, kPayload, 5, p2, sizeof(p2));
    CHECK(n1 == 29);
    CHECK(n2 == 37);
    CHECK(p1[1] == 'P');
    CHECK(p2[1] == 'Q');
    CHECK(v1.last_seq == 0);

    uint16_t src = 0, dst = 0;
    const uint8_t* payload = nullptr;
    size_t payloadLen = 0;
    CHECK(VpTunnelEndpoint_parse(&v2, p1, n1, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_WRONG_PROTO);
    CHECK(VpTunnelEndpoint_parse(&v1, p2, n2, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_WRONG_PROTO);
    CHECK(payload == nullptr);
    CHECK(VpTunnelEndpoint_parse(&v1, p1, n1, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_OK);
    // v1 沒有序號，重送照舊會收
    CHECK(VpTunnelEndpoint_parse(&v1, p1, n1, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_OK);
    CHECK(VpTunnelEndpoint_parse(&v2, p2, n2, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_OK);

    // v1 的線上格式不可以變：24 bytes 標頭、tag = HMAC(token, 前 8 bytes || payload)[:16]（Python 另外算的）
    static const uint8_t v1Vector[29] = {
        'V', 'P', 0x12, 0x34, 0xbb, 0x7e, 0xc3, 0x50,
        0xe9, 0x6b, 0xd7, 0x43, 0x99, 0xef, 0x09, 0x8e, 0xe4, 0xe2, 0x6d, 0x70, 0x2a, 0x9a, 0xa6, 0x87,
        'v', 'i', 'p', 'l', 'e'};
    CHECK(memcmp(p1, v1Vector, sizeof(v1Vector)) == 0);

    // WS 上的 JSON 文字訊框、空訊框、沒初始化的 flow
    const char json[] = "{\"type\":\"udp_tunnel_closed\",\"flow_id\":1}";
    CHECK(VpTunnelEndpoint_parse(&v2, (const uint8_t*)json, sizeof(json) - 1, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_NOT_TUNNEL);
    CHECK(VpTunnelEndpoint_parse(&v2, p2, 0, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_NOT_TUNNEL);
    VpTunnelEndpoint none = {};
    CHECK(VpTunnelEndpoint_encode(&none, 1, 2, kPayload, 5, p2, sizeof(p2)) == 0);
    CHECK(VpTunnelEndpoint_parse(&none, p1, n1, &src, &dst, &payload, &payloadLen) == VP_TUNNEL_RX_WRONG_PROTO);
}

int main()
{
    CHECK(strcmp(VP_UDPTUNNEL_CAP_V2, "udp-side-token-v2") == 0);
    testVector();
    testSignedButIllegalHeader();
    testEncodeLimits();
    testReplayWindow();
    testEndpointV2();
    testNoVersionMixing();
    printf("relay_udp_token: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
