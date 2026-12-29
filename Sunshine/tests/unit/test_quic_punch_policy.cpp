/**
 * @file tests/unit/test_quic_punch_policy.cpp
 * @brief §Q-PUNCH：訊息與 STUN 編解碼兩端交叉對讀、公開位址檢查、host 限流、退避與快取。
 *
 * 測試資料一律用另一端真正的編碼函式產生（client 在 moonlight-common-c 的 QuicPunch.h），
 * 不自己手寫位元組後兩邊用同一個誤解互測；負面案例是拿對端的編碼結果改壞一處。
 */
#include "../tests_common.h"

#include <src/quic_punch_policy.h>

// client 端真正的編碼函式（相對路徑，同一工作樹內）。
#include "../../../moonlight-qt/moonlight-common-c/moonlight-common-c/src/QuicPunch.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

  using namespace quic_punch_policy;

  std::array<std::uint8_t, kNonceLen> nonce_of(std::uint8_t seed) {
    std::array<std::uint8_t, kNonceLen> n{};
    for (std::size_t i = 0; i < n.size(); i++) {
      n[i] = static_cast<std::uint8_t>(seed + i * 7);
    }
    return n;
  }

  constexpr std::uint32_t ip4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(b) << 16) |
           (static_cast<std::uint32_t>(c) << 8) | static_cast<std::uint32_t>(d);
  }

  std::array<std::uint8_t, 12> txn_of() {
    std::array<std::uint8_t, 12> t{};
    for (std::size_t i = 0; i < t.size(); i++) {
      t[i] = static_cast<std::uint8_t>(0xA0 + i);
    }
    return t;
  }

}  // namespace

TEST(QuicPunchPolicyTest, ClientReqDecodesOnHost) {
  const auto nonce = nonce_of(3);
  const std::uint32_t clientIp = ip4(203, 0, 113, 7);
  std::uint8_t buf[QUIC_PUNCH_MSG_LEN] = {};
  const int len = quicPunchEncodeMsg(QUIC_PUNCH_MSG_REQ, nonce.data(), clientIp, 54321,
                                     buf, sizeof(buf));
  ASSERT_EQ(len, static_cast<int>(kMsgLen));

  msg_t msg;
  ASSERT_TRUE(decode_msg(std::span<const std::uint8_t>(buf, static_cast<std::size_t>(len)), msg));
  EXPECT_EQ(msg.type, kMsgReq);
  EXPECT_EQ(msg.nonce, nonce);
  EXPECT_EQ(msg.ipv4HostOrder, clientIp);
  EXPECT_EQ(msg.portHostOrder, 54321);
}

TEST(QuicPunchPolicyTest, HostRspDecodesOnClient) {
  const auto nonce = nonce_of(9);
  const std::uint32_t hostIp = ip4(198, 51, 100, 22);
  std::array<std::uint8_t, kMsgLen> buf{};
  const int len = encode_msg(kMsgRsp, nonce, hostIp, 48010, buf);
  ASSERT_EQ(len, static_cast<int>(kMsgLen));

  QUIC_PUNCH_MSG msg{};
  ASSERT_EQ(quicPunchDecodeMsg(buf.data(), len, &msg), 0);
  EXPECT_EQ(msg.type, QUIC_PUNCH_MSG_RSP);
  EXPECT_EQ(std::memcmp(msg.nonce, nonce.data(), kNonceLen), 0);
  EXPECT_EQ(msg.ipv4HostOrder, hostIp);
  EXPECT_EQ(msg.portHostOrder, 48010);
}

TEST(QuicPunchPolicyTest, ProbesCrossDecode) {
  const auto nonce = nonce_of(21);
  // client 探測 → host 解
  std::uint8_t cbuf[QUIC_PUNCH_PROBE_LEN] = {};
  ASSERT_EQ(quicPunchEncodeProbe(QUIC_PUNCH_PROBE_CLIENT, nonce.data(), 7, cbuf, sizeof(cbuf)),
            static_cast<int>(kProbeLen));
  probe_t probe;
  ASSERT_TRUE(decode_probe(std::span<const std::uint8_t>(cbuf, sizeof(cbuf)), probe));
  EXPECT_EQ(probe.kind, kProbeClient);
  EXPECT_EQ(probe.seq, 7);
  EXPECT_EQ(probe.nonce, nonce);
  EXPECT_FALSE(looks_like_quic(std::span<const std::uint8_t>(cbuf, sizeof(cbuf))));
  EXPECT_TRUE(looks_like_probe(std::span<const std::uint8_t>(cbuf, sizeof(cbuf))));
  EXPECT_FALSE(stun_candidate(std::span<const std::uint8_t>(cbuf, sizeof(cbuf))));

  // host 探測與 ACK → client 解
  for (const auto kind : {kProbeHost, kProbeAck}) {
    std::array<std::uint8_t, kProbeLen> hbuf{};
    ASSERT_EQ(encode_probe(kind, nonce, 19, hbuf), static_cast<int>(kProbeLen));
    QUIC_PUNCH_PROBE decoded{};
    ASSERT_EQ(quicPunchDecodeProbe(hbuf.data(), static_cast<int>(hbuf.size()), &decoded), 0);
    EXPECT_EQ(decoded.kind, kind);
    EXPECT_EQ(decoded.seq, 19);
    EXPECT_EQ(std::memcmp(decoded.nonce, nonce.data(), kNonceLen), 0);
    EXPECT_EQ(quicPunchLooksLikeQuic(hbuf.data(), static_cast<int>(hbuf.size())), 0);
  }
}

TEST(QuicPunchPolicyTest, TruncatedAndCorruptMessagesRejected) {
  const auto nonce = nonce_of(4);
  std::uint8_t buf[QUIC_PUNCH_MSG_LEN] = {};
  ASSERT_EQ(quicPunchEncodeMsg(QUIC_PUNCH_MSG_REQ, nonce.data(), ip4(1, 2, 3, 4), 1234,
                               buf, sizeof(buf)),
            QUIC_PUNCH_MSG_LEN);

  msg_t msg;
  EXPECT_FALSE(decode_msg(std::span<const std::uint8_t>(buf, QUIC_PUNCH_MSG_LEN - 1), msg));
  EXPECT_FALSE(decode_msg(std::span<const std::uint8_t>{}, msg));
  {
    auto bad = std::vector<std::uint8_t>(buf, buf + QUIC_PUNCH_MSG_LEN);
    bad.push_back(0);  // 多一 byte 也不收
    EXPECT_FALSE(decode_msg(bad, msg));
  }
  for (std::size_t off : {std::size_t {0}, std::size_t {1}, std::size_t {4}, std::size_t {5},
                         std::size_t {6}, std::size_t {7}}) {
    auto bad = std::vector<std::uint8_t>(buf, buf + QUIC_PUNCH_MSG_LEN);
    bad[off] ^= 0xFF;
    EXPECT_FALSE(decode_msg(bad, msg)) << "off=" << off;
  }
  {
    auto bad = std::vector<std::uint8_t>(buf, buf + QUIC_PUNCH_MSG_LEN);
    bad[28] = 0;
    bad[29] = 0;  // 埠 0
    EXPECT_FALSE(decode_msg(bad, msg));
  }
  {
    std::array<std::uint8_t, kNonceLen> zero{};
    std::array<std::uint8_t, kMsgLen> out{};
    EXPECT_EQ(encode_msg(kMsgReq, zero, ip4(1, 2, 3, 4), 1234, out), -1);
    EXPECT_EQ(encode_msg(9, nonce, ip4(1, 2, 3, 4), 1234, out), -1);
    EXPECT_EQ(encode_msg(kMsgReq, nonce, ip4(1, 2, 3, 4), 0, out), -1);
  }

  std::uint8_t pbuf[QUIC_PUNCH_PROBE_LEN] = {};
  ASSERT_EQ(quicPunchEncodeProbe(QUIC_PUNCH_PROBE_HOST, nonce.data(), 1, pbuf, sizeof(pbuf)),
            QUIC_PUNCH_PROBE_LEN);
  probe_t probe;
  EXPECT_FALSE(decode_probe(std::span<const std::uint8_t>(pbuf, QUIC_PUNCH_PROBE_LEN - 1), probe));
  EXPECT_FALSE(looks_like_probe(std::span<const std::uint8_t>(pbuf, QUIC_PUNCH_PROBE_LEN - 1)));
  for (std::size_t off : {std::size_t {0}, std::size_t {1}, std::size_t {5}, std::size_t {6},
                         std::size_t {7}, std::size_t {26}}) {
    auto bad = std::vector<std::uint8_t>(pbuf, pbuf + QUIC_PUNCH_PROBE_LEN);
    bad[off] ^= 0xFF;
    EXPECT_FALSE(decode_probe(bad, probe)) << "off=" << off;
  }
  // 外形像探測但 nonce 全 0：嚴格解碼拒絕，外形檢查（給 IO 攔截用）仍認得要攔下
  {
    auto bad = std::vector<std::uint8_t>(pbuf, pbuf + QUIC_PUNCH_PROBE_LEN);
    std::memset(bad.data() + 8, 0, kNonceLen);
    EXPECT_TRUE(looks_like_probe(bad));
    EXPECT_FALSE(decode_probe(bad, probe));
  }
}

TEST(QuicPunchPolicyTest, StunResponseFromClientBuilderParses) {
  const auto txn = txn_of();
  const std::uint32_t mappedIp = ip4(203, 0, 113, 99);
  for (const bool useXor : {true, false}) {
    for (const bool unknown : {false, true}) {
      std::uint8_t buf[64] = {};
      const int len = quicPunchBuildStunSuccessResponse(txn.data(), mappedIp, 62000, useXor,
                                                        unknown, buf, sizeof(buf));
      ASSERT_GT(len, 0);
      EXPECT_TRUE(stun_candidate(std::span<const std::uint8_t>(buf, static_cast<std::size_t>(len))));
      mapped_t mapped;
      ASSERT_EQ(parse_stun_response(std::span<const std::uint8_t>(buf, static_cast<std::size_t>(len)),
                                    txn, mapped),
                stun_status_e::ok);
      EXPECT_EQ(mapped.ipv4HostOrder, mappedIp);
      EXPECT_EQ(mapped.portHostOrder, 62000);
    }
  }
}

TEST(QuicPunchPolicyTest, StunRequestCrossBuildsIdentical) {
  const auto txn = txn_of();
  std::array<std::uint8_t, 20> hostBuf{};
  std::uint8_t clientBuf[20] = {};
  ASSERT_EQ(build_stun_request(txn, hostBuf), 20);
  ASSERT_EQ(quicPunchBuildStunRequest(txn.data(), clientBuf, sizeof(clientBuf)), 20);
  EXPECT_EQ(std::memcmp(hostBuf.data(), clientBuf, 20), 0);
}

TEST(QuicPunchPolicyTest, StunBadResponsesRejected) {
  const auto txn = txn_of();
  std::vector<std::uint8_t> good(64);
  const int len = quicPunchBuildStunSuccessResponse(txn.data(), ip4(203, 0, 113, 99), 62000, 1, 0,
                                                    good.data(), static_cast<int>(good.size()));
  ASSERT_GT(len, 0);
  good.resize(static_cast<std::size_t>(len));

  mapped_t mapped;
  auto parse = [&](std::span<const std::uint8_t> data) {
    return parse_stun_response(data, txn, mapped);
  };
  // 截斷表頭
  EXPECT_EQ(parse(std::span<const std::uint8_t>(good.data(), 10)), stun_status_e::short_packet);
  EXPECT_EQ(parse(std::span<const std::uint8_t>{}), stun_status_e::short_packet);
  {
    auto bad = good;
    bad[8] ^= 0xFF;  // 交易編號不符
    EXPECT_EQ(parse(bad), stun_status_e::txn_mismatch);
  }
  {
    auto bad = good;
    bad[4] ^= 0xFF;  // cookie 錯
    EXPECT_EQ(parse(bad), stun_status_e::bad_header);
    EXPECT_FALSE(stun_candidate(bad));
  }
  {
    auto bad = good;
    bad[1] = 0x00;  // 型別變成 request（0x0001）
    EXPECT_EQ(parse(bad), stun_status_e::bad_header);
  }
  {
    auto bad = good;
    bad[0] = 0x40;  // 像 QUIC（fixed bit）
    EXPECT_FALSE(stun_candidate(bad));
    EXPECT_EQ(parse(bad), stun_status_e::bad_header);
  }
  {
    // 訊息長度說的比實際多（截斷屬性）
    auto bad = good;
    bad[3] = static_cast<std::uint8_t>(bad[3] + 8);
    EXPECT_EQ(parse(bad), stun_status_e::bad_length);
  }
  {
    // 對外位址屬性長度錯：屬性在 offset 20，長度欄在 +2
    auto bad = good;
    bad[22] = 0;
    bad[23] = 7;
    EXPECT_EQ(parse(bad), stun_status_e::bad_length);
  }
  {
    // 地址家族錯（不是 IPv4）
    auto bad = good;
    bad[25] = 2;
    EXPECT_EQ(parse(bad), stun_status_e::bad_length);
  }
  {
    // 屬性值越界：屬性長度拉大到超過訊息尾巴
    auto bad = good;
    bad[22] = 0xFF;
    bad[23] = 0xFF;
    EXPECT_EQ(parse(bad), stun_status_e::bad_length);
  }
}

TEST(QuicPunchPolicyTest, PublicUnicastIPv4Ranges) {
  const struct {
    std::uint32_t ip;
    bool ok;
  } cases[] = {
      {ip4(0, 0, 0, 0), false},          {ip4(0, 255, 255, 255), false},
      {ip4(9, 255, 255, 255), true},     {ip4(10, 0, 0, 1), false},
      {ip4(100, 63, 255, 255), true},   {ip4(100, 64, 0, 1), false},
      {ip4(100, 127, 255, 255), false}, {ip4(100, 128, 0, 1), true},
      {ip4(127, 0, 0, 1), false},        {ip4(169, 253, 0, 1), true},
      {ip4(169, 254, 1, 1), false},      {ip4(172, 15, 255, 255), true},
      {ip4(172, 16, 0, 1), false},       {ip4(172, 31, 255, 255), false},
      {ip4(172, 32, 0, 1), true},        {ip4(192, 167, 255, 255), true},
      {ip4(192, 168, 0, 1), false},      {ip4(192, 169, 0, 1), true},
      {ip4(223, 255, 255, 255), true},   {ip4(224, 0, 0, 1), false},
      {ip4(239, 255, 255, 255), false},  {ip4(240, 0, 0, 1), false},
      {ip4(255, 255, 255, 255), false},  {ip4(203, 0, 113, 7), true},
  };
  for (const auto &c : cases) {
    EXPECT_EQ(is_public_unicast_ipv4(c.ip), c.ok) << std::hex << c.ip;
    EXPECT_EQ(quicPunchIsPublicUnicastIPv4(c.ip), c.ok ? 1 : 0) << std::hex << c.ip;
  }
}

TEST(QuicPunchPolicyTest, HostRateLimiter) {
  host_limiter_t lim;
  const std::uint64_t t0 = 1000000000ULL;
  const auto n1 = nonce_of(1);
  const auto n2 = nonce_of(2);
  const auto n3 = nonce_of(3);
  const std::uint32_t ip = ip4(203, 0, 113, 7);

  EXPECT_EQ(lim.admit(t0, n1, ip, 5000), admit_e::new_attempt);
  // 同 nonce＋位址重送不佔額度（client 每 300ms 的重送）
  EXPECT_EQ(lim.admit(t0 + 300000, n1, ip, 5000), admit_e::retry);
  EXPECT_EQ(lim.admit(t0 + 600000, n1, ip, 5000), admit_e::retry);
  EXPECT_EQ(lim.total(), 1);
  // 第 2 次新交換在窗內可放行，第 3 次同窗被拒
  EXPECT_EQ(lim.admit(t0 + 1000000, n2, ip, 5000), admit_e::new_attempt);
  EXPECT_EQ(lim.admit(t0 + 2000000, n3, ip, 5000), admit_e::reject_window);
  // 10 秒窗滑出後可再放行；拒絕的那次不佔額度
  EXPECT_EQ(lim.admit(t0 + kRateWindowUs, n3, ip, 5000), admit_e::new_attempt);
  // 同 nonce 換位址算是新的一次（映射換了）；前面兩次新的都滑出窗外後放行
  EXPECT_EQ(lim.admit(t0 + kRateWindowUs + 2000000, n3, ip4(198, 51, 100, 9), 5000),
            admit_e::new_attempt);

  // 每場合計 10 次上限：新 limiter 湊滿 10 次新交換（每次間隔 11 秒避開窗限制）
  host_limiter_t lim2;
  for (int i = 0; i < kRateMaxTotal; i++) {
    EXPECT_EQ(lim2.admit(t0 + static_cast<std::uint64_t>(i) * (kRateWindowUs + 1000000),
                         nonce_of(static_cast<std::uint8_t>(30 + i)), ip, 6000),
              admit_e::new_attempt)
        << i;
  }
  EXPECT_EQ(lim2.admit(t0 + 20ULL * kRateWindowUs, nonce_of(99), ip, 6000),
            admit_e::reject_total);
  // client 端同一個函式的行為也要一樣（兩份實作對讀）
  QUIC_PUNCH_LIMITER clim{};
  EXPECT_EQ(quicPunchHostAdmit(&clim, t0, n1.data(), ip, 5000), QUIC_PUNCH_ADMIT_NEW);
  EXPECT_EQ(quicPunchHostAdmit(&clim, t0 + 300000, n1.data(), ip, 5000), QUIC_PUNCH_ADMIT_RETRY);
  EXPECT_EQ(quicPunchHostAdmit(&clim, t0 + 1000000, n2.data(), ip, 5000), QUIC_PUNCH_ADMIT_NEW);
  EXPECT_EQ(quicPunchHostAdmit(&clim, t0 + 2000000, n3.data(), ip, 5000), QUIC_PUNCH_REJECT_WINDOW);
  EXPECT_EQ(clim.total, 2);
}

TEST(QuicPunchPolicyTest, BackoffSymmetricCacheAndServeGate) {
  EXPECT_EQ(backoff_us(0), 0ULL);
  EXPECT_EQ(backoff_us(1), 60000000ULL);
  EXPECT_EQ(backoff_us(2), 120000000ULL);
  EXPECT_EQ(backoff_us(3), 300000000ULL);
  EXPECT_EQ(backoff_us(4), ~0ULL);
  EXPECT_EQ(backoff_us(9), ~0ULL);
  EXPECT_EQ(quicPunchBackoffUs(2), 120000000ULL);

  EXPECT_EQ(symmetric(5000, 5000, true, true), 0);
  EXPECT_EQ(symmetric(5000, 6000, true, true), 1);
  EXPECT_EQ(symmetric(5000, 6000, true, false), -1);
  EXPECT_EQ(symmetric(5000, 6000, false, false), -1);
  EXPECT_EQ(quicPunchSymmetric(5000, 6000, 1, 0), -1);

  const std::uint64_t at = 5000000000ULL;
  EXPECT_TRUE(ext_cache_fresh(at, at, true));
  EXPECT_TRUE(ext_cache_fresh(at, at + kExtCacheUs - 1, true));
  EXPECT_FALSE(ext_cache_fresh(at, at + kExtCacheUs, true));
  EXPECT_FALSE(ext_cache_fresh(at, at + 1000, false));
  EXPECT_FALSE(ext_cache_fresh(at, at - 1000, true));

  EXPECT_TRUE(host_may_serve(true, true, true, true, true));
  EXPECT_FALSE(host_may_serve(true, true, false, true, true));   // 證明未驗證
  EXPECT_TRUE(host_may_serve(true, false, false, true, true));   // 舊式登記＋場次閘門已安裝
  EXPECT_FALSE(host_may_serve(false, false, false, true, true)); // 不在登記表（待驗證）
  EXPECT_FALSE(host_may_serve(true, false, false, false, true));  // 沒協商打洞
  EXPECT_FALSE(host_may_serve(true, false, false, true, false));  // 還沒 ready
  EXPECT_EQ(quicPunchHostMayServe(1, 1, 0, 1, 1), 0);
  EXPECT_EQ(quicPunchHostMayServe(1, 0, 0, 1, 1), 1);
}

TEST(QuicPunchPolicyTest, TimingConstantsMatchClient) {
  EXPECT_EQ(kFlowPunch, QUIC_PUNCH_FLOW_TYPE);
  EXPECT_EQ(kMsgLen, static_cast<std::size_t>(QUIC_PUNCH_MSG_LEN));
  EXPECT_EQ(kProbeLen, static_cast<std::size_t>(QUIC_PUNCH_PROBE_LEN));
  EXPECT_EQ(kHostProbeCount, QUIC_PUNCH_HOST_PROBE_COUNT);
  EXPECT_EQ(kProbeIntervalUs, QUIC_PUNCH_PROBE_INTERVAL_US);
  EXPECT_EQ(kReqRetryMs, QUIC_PUNCH_REQ_RETRY_MS);
  EXPECT_EQ(kReqMaxSends, QUIC_PUNCH_REQ_MAX_SENDS);
  EXPECT_EQ(kClientWaitUs, QUIC_PUNCH_CLIENT_WAIT_US);
  EXPECT_EQ(kStunWaitMs, QUIC_PUNCH_STUN_WAIT_MS);
  EXPECT_EQ(kStunSends, QUIC_PUNCH_STUN_SENDS);
  EXPECT_EQ(kExtCacheUs, QUIC_PUNCH_EXT_CACHE_US);
  EXPECT_EQ(kRateWindowUs, QUIC_PUNCH_RATE_WINDOW_US);
  EXPECT_EQ(kRateMaxInWindow, QUIC_PUNCH_RATE_MAX_IN_WINDOW);
  EXPECT_EQ(kRateMaxTotal, QUIC_PUNCH_RATE_MAX_TOTAL);
  EXPECT_EQ(kStunCookie, QUIC_PUNCH_STUN_COOKIE);
}
