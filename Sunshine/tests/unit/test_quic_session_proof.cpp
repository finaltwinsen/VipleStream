/**
 * @file tests/unit/test_quic_session_proof.cpp
 * @brief §Q-SESSION-TOKEN（R020）：MP-QUIC 場次證明的純邏輯（quic_session_proof.h）。
 *
 * 已知答案向量跟 client 的 moonlight-qt/tests/quic_session_proof 用同一組（rikey＝00..0f、nonce＝10..1f），
 * 兩邊算出同一個證明才能互通。
 */
#include "../tests_common.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <src/quic_session_proof.h>

namespace qsp = quic_session_proof;

namespace {
  // python: hmac.new(bytes(range(16)), b'VipleStream QUIC session proof v1' + bytes(range(16, 32)), sha256)
  constexpr const char *kKatProofHex = "bff10602efdfe36a408e7d7e1f7ce3d2890f0485de8ef29358a2ddb025bf69ae";
  // v2：msg = label v2 ‖ nonce(10..1f) ‖ cert sha256(20..3f)
  constexpr const char *kKatProofV2Hex = "da02566da2e4ee8e17f568b536f99f621d9650dd608b7708185e8a4f486ca1a5";

  qsp::nonce_t kat_nonce() {
    qsp::nonce_t n {};
    for (std::size_t i = 0; i < n.size(); i++) {
      n[i] = static_cast<std::uint8_t>(0x10 + i);
    }
    return n;
  }

  qsp::cert_sha256_t kat_cert() {
    qsp::cert_sha256_t c {};
    for (std::size_t i = 0; i < c.size(); i++) {
      c[i] = static_cast<std::uint8_t>(0x20 + i);
    }
    return c;
  }

  // rtsp.cpp 的 compute_quic_session_proof 同樣的算法
  qsp::proof_t hmac_proof(const std::vector<std::uint8_t> &key, const qsp::nonce_t &nonce,
                          const qsp::cert_sha256_t *cert = nullptr) {
    const auto msg = cert ? qsp::hmac_input_v2(nonce, *cert) : qsp::hmac_input(nonce);
    qsp::proof_t out {};
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), (int) key.size(), msg.data(), msg.size(), out.data(), &len);
    EXPECT_EQ(len, out.size());
    return out;
  }

  std::vector<std::uint8_t> message(const qsp::proof_t &p) {
    std::vector<std::uint8_t> m;
    m.push_back(qsp::kMarker);
    m.insert(m.end(), p.begin(), p.end());
    return m;
  }
}  // namespace

TEST(QuicSessionProof, KnownAnswerMatchesClient) {
  std::vector<std::uint8_t> key(16);
  for (std::size_t i = 0; i < key.size(); i++) {
    key[i] = static_cast<std::uint8_t>(i);
  }
  const auto p = hmac_proof(key, kat_nonce());
  EXPECT_EQ(qsp::to_hex(p.data(), p.size()), kKatProofHex);
}

TEST(QuicSessionProof, KnownAnswerV2MatchesClient) {
  std::vector<std::uint8_t> key(16);
  for (std::size_t i = 0; i < key.size(); i++) {
    key[i] = static_cast<std::uint8_t>(i);
  }
  const auto cert = kat_cert();
  const auto p = hmac_proof(key, kat_nonce(), &cert);
  EXPECT_EQ(qsp::to_hex(p.data(), p.size()), kKatProofV2Hex);
  // 換一張憑證（另一條 TLS 連線）同一把 rikey／nonce 也算出不同值：原封轉送對不上
  auto other = kat_cert();
  other[0] ^= 1;
  EXPECT_EQ(qsp::verify(p, {hmac_proof(key, kat_nonce(), &other)}), qsp::verdict_e::mismatch);
}

TEST(QuicSessionProof, HmacInputIsLabelThenNonce) {
  const auto in = qsp::hmac_input(kat_nonce());
  ASSERT_EQ(in.size(), qsp::kLabel.size() + qsp::kNonceLen);
  EXPECT_EQ(std::string(in.begin(), in.begin() + (std::ptrdiff_t) qsp::kLabel.size()), std::string(qsp::kLabel));
  EXPECT_EQ(in[qsp::kLabel.size()], 0x10);
  EXPECT_EQ(in.back(), 0x1f);
}

TEST(QuicSessionProof, HmacInputV2IsLabelNonceThenCert) {
  const auto in = qsp::hmac_input_v2(kat_nonce(), kat_cert());
  ASSERT_EQ(in.size(), qsp::kLabelV2.size() + qsp::kNonceLen + qsp::kCertSha256Len);
  EXPECT_EQ(std::string(in.begin(), in.begin() + (std::ptrdiff_t) qsp::kLabelV2.size()), std::string(qsp::kLabelV2));
  EXPECT_EQ(in[qsp::kLabelV2.size()], 0x10);
  EXPECT_EQ(in[qsp::kLabelV2.size() + qsp::kNonceLen - 1], 0x1f);
  EXPECT_EQ(in[qsp::kLabelV2.size() + qsp::kNonceLen], 0x20);
  EXPECT_EQ(in.back(), 0x3f);
}

TEST(QuicSessionProof, ParseCertSha256Hex) {
  qsp::cert_sha256_t c {};
  EXPECT_TRUE(qsp::parse_cert_sha256_hex(qsp::to_hex(kat_cert().data(), kat_cert().size()), c));
  EXPECT_EQ(c, kat_cert());
  EXPECT_FALSE(qsp::parse_cert_sha256_hex("", c));
  EXPECT_FALSE(qsp::parse_cert_sha256_hex("00", c));
  EXPECT_FALSE(qsp::parse_cert_sha256_hex(std::string(64, 'g'), c));
  EXPECT_FALSE(qsp::parse_cert_sha256_hex(std::string(63, 'a'), c));
}

TEST(QuicSessionProof, NonceSdpValueIsLowerHex32) {
  EXPECT_EQ(qsp::nonce_sdp_value(kat_nonce()), "101112131415161718191a1b1c1d1e1f");
  EXPECT_EQ(qsp::nonce_sdp_value(kat_nonce()).size(), 32u);
}

TEST(QuicSessionProof, ConstantTimeEqual) {
  std::uint8_t a[4] = {1, 2, 3, 4};
  std::uint8_t b[4] = {1, 2, 3, 4};
  EXPECT_TRUE(qsp::ct_equal(a, b, 4));
  b[0] = 9;  // 第一個位元組不同
  EXPECT_FALSE(qsp::ct_equal(a, b, 4));
  b[0] = 1;
  b[3] = 5;  // 最後一個位元組不同
  EXPECT_FALSE(qsp::ct_equal(a, b, 4));
  EXPECT_TRUE(qsp::ct_equal(a, b, 0));
}

TEST(QuicSessionProof, Negotiation) {
  EXPECT_TRUE(qsp::client_announced("1"));
  EXPECT_TRUE(qsp::client_announced("2"));
  EXPECT_FALSE(qsp::client_announced("0"));
  EXPECT_FALSE(qsp::client_announced(""));
  EXPECT_FALSE(qsp::client_announced("1 "));
  EXPECT_EQ(qsp::client_announced_version("1"), qsp::proof_version_e::v1);
  EXPECT_EQ(qsp::client_announced_version("2"), qsp::proof_version_e::v2);
  EXPECT_EQ(qsp::client_announced_version("3"), qsp::proof_version_e::none);
  EXPECT_EQ(qsp::client_announced_version(""), qsp::proof_version_e::none);

  // 新 server＋新 client
  EXPECT_TRUE(qsp::session_requires_proof(true, true, 16));
  // 新 server＋舊 client（沒宣告）
  EXPECT_FALSE(qsp::session_requires_proof(true, false, 16));
  // server 沒發 nonce（MP-QUIC 關）卻收到宣告：不要求
  EXPECT_FALSE(qsp::session_requires_proof(false, true, 16));
  // rikey 不是 16 bytes
  EXPECT_FALSE(qsp::session_requires_proof(true, true, 0));
  EXPECT_FALSE(qsp::session_requires_proof(true, true, 15));
}

TEST(QuicSessionProof, AdmitOnReady) {
  // 這個 IP 沒有要求證明的場次（舊 client、或 QUIC 來源跟 RTSP 不同）：照舊登記
  EXPECT_EQ(qsp::admit_on_ready(0, 0), qsp::admit_e::legacy_unverified);
  EXPECT_EQ(qsp::admit_on_ready(0, qsp::kMaxPending), qsp::admit_e::legacy_unverified);
  // 有：先等證明（同 IP 一新一舊也一樣：舊的會逾時被關、退回 UDP）
  EXPECT_EQ(qsp::admit_on_ready(1, 0), qsp::admit_e::wait_for_proof);
  EXPECT_EQ(qsp::admit_on_ready(2, qsp::kMaxPending - 1), qsp::admit_e::wait_for_proof);
  // 待驗證已滿
  EXPECT_EQ(qsp::admit_on_ready(1, qsp::kMaxPending), qsp::admit_e::reject_full);
}

TEST(QuicSessionProof, ParsePrefixWhole) {
  qsp::proof_t p {};
  p.fill(0xab);
  auto m = message(p);
  m.push_back(0x50);  // 後面接一個 'P'
  const auto r = qsp::parse_prefix(m.data(), m.size());
  ASSERT_EQ(r.kind, qsp::prefix_e::proof);
  EXPECT_EQ(r.consumed, qsp::kMsgLen);
  EXPECT_EQ(r.proof, p);
}

TEST(QuicSessionProof, ParsePrefixSegmented) {
  qsp::proof_t p {};
  for (std::size_t i = 0; i < p.size(); i++) {
    p[i] = static_cast<std::uint8_t>(i * 7);
  }
  const auto m = message(p);
  // 一個位元組一個位元組到：湊滿之前都是 need_more
  std::vector<std::uint8_t> acc;
  for (std::size_t i = 0; i < m.size(); i++) {
    acc.push_back(m[i]);
    const auto r = qsp::parse_prefix(acc.data(), acc.size());
    if (i + 1 < m.size()) {
      EXPECT_EQ(r.kind, qsp::prefix_e::need_more) << "at " << i;
    } else {
      ASSERT_EQ(r.kind, qsp::prefix_e::proof);
      EXPECT_EQ(r.proof, p);
    }
  }
  EXPECT_EQ(qsp::parse_prefix(nullptr, 0).kind, qsp::prefix_e::need_more);
}

TEST(QuicSessionProof, ParsePrefixOldClient) {
  // 舊 client 第一則是 I／P／U
  for (std::uint8_t m : {std::uint8_t {0x49}, std::uint8_t {0x50}, std::uint8_t {0x55}}) {
    const auto r = qsp::parse_prefix(&m, 1);
    EXPECT_EQ(r.kind, qsp::prefix_e::no_proof);
    EXPECT_EQ(r.consumed, 0u);
  }
}

TEST(QuicSessionProof, Verify) {
  std::vector<std::uint8_t> keyA(16, 0x11), keyB(16, 0x22);
  const auto nonce = kat_nonce();
  const auto pa = hmac_proof(keyA, nonce);
  const auto pb = hmac_proof(keyB, nonce);

  EXPECT_EQ(qsp::verify(pa, {}), qsp::verdict_e::mismatch);
  EXPECT_EQ(qsp::verify(pa, {pa}), qsp::verdict_e::verified);
  EXPECT_EQ(qsp::verify(pb, {pa}), qsp::verdict_e::mismatch);
  EXPECT_EQ(qsp::verify(pb, {pa, pb}), qsp::verdict_e::verified);

  // 換一個 nonce（另一次 DESCRIBE）同一把 rikey 算出來的不同
  auto nonce2 = nonce;
  nonce2[0] ^= 1;
  EXPECT_EQ(qsp::verify(hmac_proof(keyA, nonce2), {pa}), qsp::verdict_e::mismatch);

  // 差一個位元
  auto bad = pa;
  bad[31] ^= 0x01;
  EXPECT_EQ(qsp::verify(bad, {pa, pb}), qsp::verdict_e::mismatch);
}

TEST(QuicSessionProof, VerifyMatchBindsUniqueSession) {
  std::vector<std::uint8_t> keyA(16, 0x11), keyB(16, 0x22);
  const auto nonce = kat_nonce();
  const auto pa = hmac_proof(keyA, nonce);
  const auto pb = hmac_proof(keyB, nonce);

  auto m = qsp::verify_match(pa, {pb, pa});
  EXPECT_EQ(m.verdict, qsp::verdict_e::verified);
  EXPECT_EQ(m.index, 1u);
  EXPECT_EQ(qsp::verify_match(pa, {}).verdict, qsp::verdict_e::mismatch);
  // 兩個場次期望值相同時不猜（不能綁到錯的場次）
  EXPECT_EQ(qsp::verify_match(pa, {pa, pa}).verdict, qsp::verdict_e::mismatch);
}

TEST(QuicSessionProof, LookupVisible) {
  // 驗證過的連線誰都看得到
  EXPECT_TRUE(qsp::lookup_visible(true, true, true));
  EXPECT_TRUE(qsp::lookup_visible(false, false, true));
  // 舊行為：沒人要求證明的 IP、查詢的場次也沒協商 → 看得到未驗證的連線
  EXPECT_TRUE(qsp::lookup_visible(false, false, false));
  // 攻擊者在場次開始前先從同一個 IP 連上（照舊登記、未驗證），之後這個 IP 有了要求證明的場次 → getSession 不交出
  EXPECT_FALSE(qsp::lookup_visible(false, true, false));
  // 場次協商了證明、用跟 RTSP 不同的位址（影像對端）查，那個 key 上沒有期望值 → 場次自己的條件擋下
  EXPECT_FALSE(qsp::lookup_visible(true, false, false));
  EXPECT_FALSE(qsp::lookup_visible(true, true, false));
}

TEST(QuicSessionProof, PendingExpiry) {
  EXPECT_FALSE(qsp::pending_expired(1000, 1000));
  EXPECT_FALSE(qsp::pending_expired(1000 + qsp::kPendingTimeoutUs - 1, 1000));
  EXPECT_TRUE(qsp::pending_expired(1000 + qsp::kPendingTimeoutUs, 1000));
  // 時鐘倒退不當成逾時
  EXPECT_FALSE(qsp::pending_expired(500, 1000));
}

TEST(QuicSessionProof, SdpAttrNameDoesNotCollide) {
  // client 用 strstr 找；不可跟既有的 x-viple-mpquic／x-viple-mpquic-port 互為子字串
  const std::string attr(qsp::kSdpAttr);
  EXPECT_EQ(attr.find("x-viple-mpquic"), std::string::npos);
  EXPECT_EQ(std::string("x-viple-mpquic-port").find(attr), std::string::npos);
  EXPECT_EQ(std::string("x-viple-mpquic").find(attr), std::string::npos);
  // v2 能力屬性不可被舊 client 的 "x-viple-quic-proof:" 找到
  const std::string v2(qsp::kSdpAttrV2);
  EXPECT_EQ(v2.find(std::string(attr) + ":"), std::string::npos);
}
