// §Q-PUNCH 純函式測試（client 端）：訊息與 STUN 編解碼兩端交叉對讀、位址檢查、限流、退避。
// 測試資料一律用 host 端真正的編碼函式（Sunshine/src/quic_punch_policy.h）產生，
// 不自己手寫位元組後兩邊用同一個誤解互測；負面案例是拿對端的編碼結果改壞一處。
#include "../../moonlight-common-c/moonlight-common-c/src/QuicPunch.h"
#include "../../../Sunshine/src/quic_punch_policy.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d  %s\n", __LINE__, #cond); } } while (0)

namespace {

using namespace quic_punch_policy;

std::array<std::uint8_t, kNonceLen> nonce_of(std::uint8_t seed)
{
    std::array<std::uint8_t, kNonceLen> n{};
    for (std::size_t i = 0; i < n.size(); i++) {
        n[i] = static_cast<std::uint8_t>(seed + i * 11);
    }
    return n;
}

constexpr std::uint32_t ip4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d)
{
    return (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(b) << 16) |
           (static_cast<std::uint32_t>(c) << 8) | static_cast<std::uint32_t>(d);
}

std::array<std::uint8_t, 12> txn_of()
{
    std::array<std::uint8_t, 12> t{};
    for (std::size_t i = 0; i < t.size(); i++) {
        t[i] = static_cast<std::uint8_t>(0xB0 + i * 3);
    }
    return t;
}

void test_host_req_decodes_on_client()
{
    const auto nonce = nonce_of(5);
    std::array<std::uint8_t, kMsgLen> buf{};
    CHECK(encode_msg(kMsgReq, nonce, ip4(203, 0, 113, 7), 54321, buf) == static_cast<int>(kMsgLen));
    QUIC_PUNCH_MSG msg{};
    CHECK(quicPunchDecodeMsg(buf.data(), static_cast<int>(buf.size()), &msg) == 0);
    CHECK(msg.type == QUIC_PUNCH_MSG_REQ);
    CHECK(std::memcmp(msg.nonce, nonce.data(), kNonceLen) == 0);
    CHECK(msg.ipv4HostOrder == ip4(203, 0, 113, 7));
    CHECK(msg.portHostOrder == 54321);
}

void test_client_rsp_decodes_on_host()
{
    const auto nonce = nonce_of(13);
    std::uint8_t buf[QUIC_PUNCH_MSG_LEN] = {};
    CHECK(quicPunchEncodeMsg(QUIC_PUNCH_MSG_RSP, nonce.data(), ip4(198, 51, 100, 22), 48010,
                             buf, sizeof(buf)) == QUIC_PUNCH_MSG_LEN);
    msg_t msg;
    CHECK(decode_msg(std::span<const std::uint8_t>(buf, sizeof(buf)), msg));
    CHECK(msg.type == kMsgRsp);
    CHECK(msg.nonce == nonce);
    CHECK(msg.ipv4HostOrder == ip4(198, 51, 100, 22));
    CHECK(msg.portHostOrder == 48010);
}

void test_probes_cross_decode()
{
    const auto nonce = nonce_of(31);
    // host 探測 → client 解，並確認不像 QUIC
    {
        std::array<std::uint8_t, kProbeLen> buf{};
        CHECK(encode_probe(kProbeHost, nonce, 3, buf) == static_cast<int>(kProbeLen));
        QUIC_PUNCH_PROBE probe{};
        CHECK(quicPunchDecodeProbe(buf.data(), static_cast<int>(buf.size()), &probe) == 0);
        CHECK(probe.kind == QUIC_PUNCH_PROBE_HOST);
        CHECK(probe.seq == 3);
        CHECK(std::memcmp(probe.nonce, nonce.data(), kNonceLen) == 0);
        CHECK(quicPunchLooksLikeQuic(buf.data(), static_cast<int>(buf.size())) == 0);
        CHECK(quicPunchLooksLikeProbe(buf.data(), static_cast<int>(buf.size())) == 1);
        CHECK(stun_candidate(std::span<const std::uint8_t>(buf.data(), buf.size())) == false);
    }
    // client 探測與 ACK → host 解
    for (const auto kind : {kProbeClient, kProbeAck}) {
        std::uint8_t buf[QUIC_PUNCH_PROBE_LEN] = {};
        const auto clientKind = kind == kProbeClient ? QUIC_PUNCH_PROBE_CLIENT : QUIC_PUNCH_PROBE_ACK;
        CHECK(quicPunchEncodeProbe(clientKind, nonce.data(), 8, buf, sizeof(buf)) ==
              QUIC_PUNCH_PROBE_LEN);
        probe_t probe;
        CHECK(decode_probe(std::span<const std::uint8_t>(buf, sizeof(buf)), probe));
        CHECK(probe.kind == kind);
        CHECK(probe.seq == 8);
        CHECK(probe.nonce == nonce);
        CHECK(looks_like_quic(std::span<const std::uint8_t>(buf, sizeof(buf))) == false);
    }
    // QUIC 外形的封包（fixed bit 為 1）不能被當探測
    const std::uint8_t quicLike[4] = {0xC0, 0x01, 0x02, 0x03};
    CHECK(quicPunchLooksLikeQuic(quicLike, sizeof(quicLike)) == 1);
    CHECK(quicPunchLooksLikeProbe(quicLike, sizeof(quicLike)) == 0);
}

void test_truncated_and_corrupt()
{
    const auto nonce = nonce_of(7);
    std::array<std::uint8_t, kMsgLen> buf{};
    CHECK(encode_msg(kMsgRsp, nonce, ip4(1, 2, 3, 4), 9999, buf) == static_cast<int>(kMsgLen));
    QUIC_PUNCH_MSG msg{};
    CHECK(quicPunchDecodeMsg(buf.data(), static_cast<int>(buf.size()) - 1, &msg) != 0);
    CHECK(quicPunchDecodeMsg(buf.data(), static_cast<int>(buf.size()) + 1, &msg) != 0);
    for (std::size_t off : {std::size_t{2}, std::size_t{4}, std::size_t{5}, std::size_t{6}}) {
        auto bad = std::vector<std::uint8_t>(buf.begin(), buf.end());
        bad[off] ^= 0xFF;
        CHECK(quicPunchDecodeMsg(bad.data(), static_cast<int>(bad.size()), &msg) != 0);
    }
    {
        std::array<std::uint8_t, kNonceLen> zero{};
        std::uint8_t out[QUIC_PUNCH_MSG_LEN] = {};
        CHECK(quicPunchEncodeMsg(QUIC_PUNCH_MSG_REQ, zero.data(), ip4(1, 2, 3, 4), 1234,
                                 out, sizeof(out)) == -1);
        CHECK(quicPunchEncodeProbe(QUIC_PUNCH_PROBE_HOST, zero.data(), 0, out, sizeof(out)) == -1);
        CHECK(quicPunchEncodeMsg(QUIC_PUNCH_MSG_REQ, nonce.data(), ip4(1, 2, 3, 4), 0,
                                 out, sizeof(out)) == -1);
    }
    {
        std::array<std::uint8_t, kProbeLen> pbuf{};
        CHECK(encode_probe(kProbeClient, nonce, 2, pbuf) == static_cast<int>(kProbeLen));
        QUIC_PUNCH_PROBE probe{};
        CHECK(quicPunchDecodeProbe(pbuf.data(), static_cast<int>(pbuf.size()) - 1, &probe) != 0);
        auto bad = std::vector<std::uint8_t>(pbuf.begin(), pbuf.end());
        bad[0] = 0x40;  // 變成 QUIC 外形
        CHECK(quicPunchDecodeProbe(bad.data(), static_cast<int>(bad.size()), &probe) != 0);
        CHECK(quicPunchLooksLikeProbe(bad.data(), static_cast<int>(bad.size())) == 0);
        bad = std::vector<std::uint8_t>(pbuf.begin(), pbuf.end());
        bad[1] = 'X';
        CHECK(quicPunchDecodeProbe(bad.data(), static_cast<int>(bad.size()), &probe) != 0);
    }
}

void test_stun_from_host_builder_parses()
{
    const auto txn = txn_of();
    const std::uint32_t mappedIp = ip4(203, 0, 113, 200);
    for (const bool useXor : {true, false}) {
        for (const bool unknown : {false, true}) {
            std::array<std::uint8_t, 64> buf{};
            const int len = build_stun_success_response(txn, mappedIp, 61000, useXor, unknown, buf);
            CHECK(len > 0);
            CHECK(quicPunchStunCandidate(buf.data(), len) == 1);
            QUIC_PUNCH_MAPPED mapped{};
            CHECK(quicPunchParseStunResponse(buf.data(), len, txn.data(), &mapped) ==
                  QUIC_PUNCH_STUN_OK);
            CHECK(mapped.ipv4HostOrder == mappedIp);
            CHECK(mapped.portHostOrder == 61000);
        }
    }
}

void test_stun_bad_responses()
{
    const auto txn = txn_of();
    std::array<std::uint8_t, 64> goodBuf{};
    const int len = build_stun_success_response(txn, ip4(203, 0, 113, 200), 61000, true, false,
                                                goodBuf);
    CHECK(len > 0);
    const std::vector<std::uint8_t> good(goodBuf.begin(), goodBuf.begin() + len);
    QUIC_PUNCH_MAPPED mapped{};
    auto parse = [&](const std::vector<std::uint8_t>& data) {
        return quicPunchParseStunResponse(data.data(), static_cast<int>(data.size()), txn.data(),
                                          &mapped);
    };
    CHECK(parse(std::vector<std::uint8_t>(good.begin(), good.begin() + 12)) ==
          QUIC_PUNCH_STUN_ERR_SHORT);
    CHECK(parse({}) == QUIC_PUNCH_STUN_ERR_SHORT);
    {
        auto bad = good;
        bad[9] ^= 0xFF;
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_TXN);
    }
    {
        auto bad = good;
        bad[5] ^= 0xFF;  // cookie
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_HEADER);
        CHECK(quicPunchStunCandidate(bad.data(), static_cast<int>(bad.size())) == 0);
    }
    {
        auto bad = good;
        bad[1] = 0x00;  // request 型別
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_HEADER);
    }
    {
        auto bad = good;
        bad[3] = static_cast<std::uint8_t>(bad[3] + 4);  // 長度比實際多
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_LENGTH);
    }
    {
        auto bad = good;  // 屬性長度在 offset 20 的 +2
        bad[23] = 4;
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_LENGTH);
    }
    {
        auto bad = good;  // 家族在 offset 20 的 +5
        bad[25] = 2;
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_LENGTH);
    }
    {
        // 只剩屬性表頭的一半
        auto bad = std::vector<std::uint8_t>(good.begin(), good.begin() + 22);
        CHECK(parse(bad) == QUIC_PUNCH_STUN_ERR_SHORT || parse(bad) == QUIC_PUNCH_STUN_ERR_LENGTH);
    }
}

void test_public_ip_ranges()
{
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(8, 8, 8, 8)) == 1);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(100, 64, 0, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(100, 128, 0, 1)) == 1);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(172, 16, 0, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(172, 32, 0, 1)) == 1);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(192, 168, 1, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(169, 254, 1, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(127, 0, 0, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(0, 1, 2, 3)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(224, 0, 0, 1)) == 0);
    CHECK(quicPunchIsPublicUnicastIPv4(ip4(255, 255, 255, 255)) == 0);
    CHECK(is_public_unicast_ipv4(ip4(100, 127, 0, 1)) == false);
    CHECK(is_public_unicast_ipv4(ip4(223, 1, 2, 3)) == true);
}

void test_limiter_backoff_cache_gate()
{
    QUIC_PUNCH_LIMITER lim{};
    const std::uint64_t t0 = 2000000000ULL;
    const auto n1 = nonce_of(1);
    const auto n2 = nonce_of(2);
    const auto n3 = nonce_of(3);
    const std::uint32_t ip = ip4(203, 0, 113, 7);
    CHECK(quicPunchHostAdmit(&lim, t0, n1.data(), ip, 5000) == QUIC_PUNCH_ADMIT_NEW);
    CHECK(quicPunchHostAdmit(&lim, t0 + 300000, n1.data(), ip, 5000) == QUIC_PUNCH_ADMIT_RETRY);
    CHECK(quicPunchHostAdmit(&lim, t0 + 1000, n2.data(), ip, 5000) == QUIC_PUNCH_ADMIT_NEW);
    CHECK(quicPunchHostAdmit(&lim, t0 + 2000, n3.data(), ip, 5000) == QUIC_PUNCH_REJECT_WINDOW);
    CHECK(quicPunchHostAdmit(&lim, t0 + QUIC_PUNCH_RATE_WINDOW_US, n3.data(), ip, 5000) ==
          QUIC_PUNCH_ADMIT_NEW);
    CHECK(lim.total == 3);

    CHECK(quicPunchBackoffUs(1) == 60000000ULL);
    CHECK(quicPunchBackoffUs(2) == 120000000ULL);
    CHECK(quicPunchBackoffUs(3) == 300000000ULL);
    CHECK(quicPunchBackoffUs(4) == ~(uint64_t)0);
    CHECK(backoff_us(3) == 300000000ULL);

    CHECK(quicPunchSymmetric(4000, 4001, 1, 1) == 1);
    CHECK(quicPunchSymmetric(4000, 4000, 1, 1) == 0);
    CHECK(quicPunchSymmetric(4000, 4001, 1, 0) == -1);

    CHECK(quicPunchExtCacheFresh(t0, t0 + QUIC_PUNCH_EXT_CACHE_US - 1, 1) == 1);
    CHECK(quicPunchExtCacheFresh(t0, t0 + QUIC_PUNCH_EXT_CACHE_US, 1) == 0);
    CHECK(ext_cache_fresh(t0, t0 + 1000, false) == false);

    CHECK(quicPunchHostMayServe(1, 1, 1, 1, 1) == 1);
    CHECK(quicPunchHostMayServe(1, 1, 0, 1, 1) == 0);
    CHECK(quicPunchHostMayServe(0, 0, 0, 1, 1) == 0);
    CHECK(host_may_serve(true, false, false, true, true) == true);
}

}  // namespace

int main()
{
    test_host_req_decodes_on_client();
    test_client_rsp_decodes_on_host();
    test_probes_cross_decode();
    test_truncated_and_corrupt();
    test_stun_from_host_builder_parses();
    test_stun_bad_responses();
    test_public_ip_ranges();
    test_limiter_backoff_cache_gate();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
