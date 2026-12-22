/**
 * @file src/quic_session_proof.h
 * @brief §Q-SESSION-TOKEN（R020）：MP-QUIC 連線綁到 RTSP 場次的「場次證明」純邏輯（不依賴 picoquic／OpenSSL）。
 *
 * 為什麼：QUIC listener 原本只要 TLS 握手成功就以來源 IP 登記成那個 IP 的場次連線，同一個 IP（NAT 後面的另一台、
 * 或能用同一個來源位址的人）可以搶走正在串流的場次。改成 client 在 QUIC 連上後的 stream #0 第一則送出證明，
 * server 驗過才登記、才送影像。
 *
 * 證明＝HMAC-SHA256(key = /launch 的 rikey（16 bytes，只在已配對的 HTTPS 裡傳過）,
 *                    msg = kLabel ‖ server 在 RTSP DESCRIBE 給的 16 bytes nonce)。
 * 不直接在 RTSP 發 token：區網預設不加密 RTSP（lan_encryption_mode=NEVER），明文 token 側錄就拿得到；rikey 不會出現在
 * RTSP 上，nonce 公開也無妨。client 端的對應實作是 moonlight-common-c 的 QuicSessionProof.h，兩邊的標籤與格式要一致。
 *
 * 能力協商（RTSP SDP）：
 *   - server DESCRIBE：`a=x-viple-quic-proof:<32 個十六進位字元的 nonce>`（listener 有在跑才給）
 *     ＋新版再加 `a=x-viple-quic-proof-v2:1`（宣告支援把 QUIC 憑證指紋納入證明；舊 client 會忽略這行）
 *   - client ANNOUNCE：`a=x-viple-quic-proof:1`（v1）或 `:2`（看到 v2 能力、會綁證明的 client）
 * 兩邊都有才要求證明；其餘組合照舊、不驗證（server log 標明「未驗證」）。
 * v1 的 HMAC 訊息是 kLabel ‖ nonce；v2 是 kLabelV2 ‖ nonce ‖ QUIC 葉憑證 DER 的 SHA-256（32 bytes），
 * 讓中間人就算把 v1 證明原封不動轉送，也對不上它那條 TLS 連線的憑證。舊 client／舊 server 走 v1 不變。
 *
 * stream #0 訊息：0x41（'A'）＋32 bytes 證明，固定 33 bytes，必須是這條 stream 的第一則（v1／v2 相同）。
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace quic_session_proof {

  constexpr std::uint8_t kMarker = 0x41;  // 'A'；舊 client 在 stream #0 只送 'I'／'P'／'U'
  constexpr std::size_t kProofLen = 32;
  constexpr std::size_t kMsgLen = 1 + kProofLen;
  constexpr std::size_t kNonceLen = 16;
  constexpr std::size_t kKeyLen = 16;  // rikey（AES-128）
  constexpr std::size_t kCertSha256Len = 32;
  // HMAC 的訊息前綴（ASCII，不含結尾 NUL）
  constexpr std::string_view kLabel = "VipleStream QUIC session proof v1";
  constexpr std::string_view kLabelV2 = "VipleStream QUIC session proof v2";
  // SDP 屬性名稱：不可是其他屬性的子字串（client 用 strstr 找）
  constexpr std::string_view kSdpAttr = "x-viple-quic-proof";
  // 新版能力宣告（值必須剛好是 "1"）；和 kSdpAttr 不同行，舊 client 只找 "x-viple-quic-proof:" 不會誤認
  constexpr std::string_view kSdpAttrV2 = "x-viple-quic-proof-v2";
  // 待驗證的連線最多等多久（握手完成起算）；新 client 握手一完成就送，經 Tailscale 中繼也只差幾百 ms
  constexpr std::uint64_t kPendingTimeoutUs = 10'000'000;
  // 待驗證連線的數量上限：超過就直接關掉新來的，避免沒有證明的連線佔住資源
  constexpr std::size_t kMaxPending = 32;
  // 驗證失敗關連線時用的應用層錯誤碼（client log 的 remote app error 看得到）
  constexpr std::uint64_t kCloseErrorCode = 0x5150;  // 'QP'

  using proof_t = std::array<std::uint8_t, kProofLen>;
  using nonce_t = std::array<std::uint8_t, kNonceLen>;
  using cert_sha256_t = std::array<std::uint8_t, kCertSha256Len>;

  /// HMAC 的訊息（v1）：kLabel ‖ nonce
  inline std::vector<std::uint8_t> hmac_input(const nonce_t &nonce) {
    std::vector<std::uint8_t> out(kLabel.begin(), kLabel.end());
    out.insert(out.end(), nonce.begin(), nonce.end());
    return out;
  }

  /// HMAC 的訊息（v2）：kLabelV2 ‖ nonce ‖ 憑證 SHA-256
  inline std::vector<std::uint8_t> hmac_input_v2(const nonce_t &nonce, const cert_sha256_t &cert_sha256) {
    std::vector<std::uint8_t> out(kLabelV2.begin(), kLabelV2.end());
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.insert(out.end(), cert_sha256.begin(), cert_sha256.end());
    return out;
  }

  /// 64 個十六進位字元轉 32 bytes（大小寫都收）；格式不對回 false
  inline bool parse_cert_sha256_hex(std::string_view hex, cert_sha256_t &out) {
    if (hex.size() != kCertSha256Len * 2) {
      return false;
    }
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    };
    for (std::size_t i = 0; i < kCertSha256Len; i++) {
      const int hi = nibble(hex[2 * i]);
      const int lo = nibble(hex[2 * i + 1]);
      if (hi < 0 || lo < 0) {
        return false;
      }
      out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
  }

  /// 常數時間比對（不因第一個不同的位元組提早結束）
  inline bool ct_equal(const std::uint8_t *a, const std::uint8_t *b, std::size_t n) {
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < n; i++) {
      diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
  }

  inline std::string to_hex(const std::uint8_t *data, std::size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; i++) {
      s.push_back(digits[data[i] >> 4]);
      s.push_back(digits[data[i] & 0xf]);
    }
    return s;
  }

  /// DESCRIBE 那一行的值（不含 "a=" 與屬性名稱）
  inline std::string nonce_sdp_value(const nonce_t &nonce) {
    return to_hex(nonce.data(), nonce.size());
  }

  enum class proof_version_e {
    none,
    v1,
    v2,
  };

  /// ANNOUNCE：client 宣告哪一版證明（"1"＝v1、"2"＝綁憑證的 v2）
  inline proof_version_e client_announced_version(std::string_view value) {
    if (value == "1") {
      return proof_version_e::v1;
    }
    if (value == "2") {
      return proof_version_e::v2;
    }
    return proof_version_e::none;
  }

  /// ANNOUNCE：client 有宣告會送證明嗎（值必須剛好是 "1" 或 "2"）
  inline bool client_announced(std::string_view value) {
    return client_announced_version(value) != proof_version_e::none;
  }

  /// 這個場次要不要求證明：server 有給 nonce、client 宣告會送、rikey 是完整的 16 bytes（被補零的 rikey 不能當祕密）
  inline bool session_requires_proof(bool server_offered_nonce, bool client_announced_proof, std::size_t rikey_len) {
    return server_offered_nonce && client_announced_proof && rikey_len == kKeyLen;
  }

  /// 連線 ready 時怎麼處理
  enum class admit_e {
    legacy_unverified,  ///< 這個 IP 沒有要求證明的場次：照舊直接登記（舊 client，或 QUIC 來源跟 RTSP 位址不同）
    wait_for_proof,  ///< 這個 IP 有要求證明的場次：先放待驗證，不登記、不送影像
    reject_full,  ///< 待驗證數已滿：直接關
  };

  /// @param proof_sessions_on_ip 這個 IP（RTSP 位址）上要求證明、還沒結束的場次數
  /// @param pending_count 目前待驗證的連線數
  /// 同一個 IP 上一新一舊兩台 client：只要有一場要求證明，這個 IP 的 QUIC 一律要證明，舊 client 的 QUIC 會逾時被關、
  /// 退回 UDP。反過來放行舊 client 就等於放行同 IP 的冒充者，那正是要修的洞。
  inline admit_e admit_on_ready(std::size_t proof_sessions_on_ip, std::size_t pending_count) {
    if (proof_sessions_on_ip == 0) {
      return admit_e::legacy_unverified;
    }
    if (pending_count >= kMaxPending) {
      return admit_e::reject_full;
    }
    return admit_e::wait_for_proof;
  }

  /// stream #0 開頭的解析結果
  enum class prefix_e {
    need_more,  ///< 還不夠判斷（stream 可能被切段），等下一段
    proof,  ///< 開頭是完整的證明訊息；consumed＝kMsgLen
    no_proof,  ///< 開頭不是證明（舊 client 的 I／P／U）；consumed＝0
  };

  struct prefix_t {
    prefix_e kind = prefix_e::need_more;
    proof_t proof {};
    std::size_t consumed = 0;
  };

  /// @param buf 這條 stream #0 到目前為止累積、還沒處理的位元組
  inline prefix_t parse_prefix(const std::uint8_t *buf, std::size_t len) {
    prefix_t r;
    if (len == 0) {
      return r;
    }
    if (buf[0] != kMarker) {
      r.kind = prefix_e::no_proof;
      return r;
    }
    if (len < kMsgLen) {
      return r;
    }
    r.kind = prefix_e::proof;
    for (std::size_t i = 0; i < kProofLen; i++) {
      r.proof[i] = buf[1 + i];
    }
    r.consumed = kMsgLen;
    return r;
  }

  enum class verdict_e {
    verified,  ///< 對上某個還在進行的場次
    mismatch,  ///< 有證明但對不上任何場次
  };

  /// 跟所有還在進行的場次的期望值比，每一個都完整比完（常數時間、不提早結束）
  inline verdict_e verify(const proof_t &got, const std::vector<proof_t> &expected) {
    std::uint8_t any = 0;
    for (const auto &e : expected) {
      any |= static_cast<std::uint8_t>(ct_equal(got.data(), e.data(), kProofLen) ? 1 : 0);
    }
    return any ? verdict_e::verified : verdict_e::mismatch;
  }

  struct match_t {
    verdict_e verdict = verdict_e::mismatch;
    std::size_t index = 0;  // verdict==verified 時對到第幾個期望值
  };

  /// 跟 verify 一樣完整比完；只有剛好對上一個場次才算 verified（兩個以上相同的期望值不猜）
  inline match_t verify_match(const proof_t &got, const std::vector<proof_t> &expected) {
    std::size_t matches = 0;
    std::size_t index = 0;
    for (std::size_t i = 0; i < expected.size(); i++) {
      if (ct_equal(got.data(), expected[i].data(), kProofLen)) {
        matches++;
        index = i;
      }
    }
    if (matches == 1) {
      return {verdict_e::verified, index};
    }
    return {verdict_e::mismatch, 0};
  }

  /// 查場次連線時這條連線看不看得到（getSession 與 stream.cpp 的 quic_session_for）。
  /// @param session_requires_proof 查詢的場次自己協商了證明（stream.cpp 才知道；listener 的 getSession 傳 false）
  /// @param key_has_expectation 這條連線的 key（來源 IP）上有要求證明的場次
  /// @param verified 這條連線已經出示過相符的證明
  /// 為什麼兩個條件都要：攻擊者可以在受害者開場「之前」從同一個 IP 連上（那時沒有期望值，照舊登記），之後要求證明的
  /// 場次用 IP 查到的就是它；QUIC／影像對端位址跟 RTSP 位址不同（例如 RTSP 經 relay 通道）時，期望值的 key 對不上，
  /// 要靠場次自己的條件擋。代價：同一個 IP 上舊 client 與新 client 同時串流時，舊 client 查不到自己的 QUIC 連線，
  /// 影像退回 UDP（同 IP 兩台本來就會互蓋，見 SV-R020）。
  inline bool lookup_visible(bool session_requires_proof, bool key_has_expectation, bool verified) {
    if (verified) {
      return true;
    }
    return !session_requires_proof && !key_has_expectation;
  }

  /// 待驗證的連線是否已逾時
  inline bool pending_expired(std::uint64_t now_us, std::uint64_t ready_us) {
    return now_us >= ready_us && now_us - ready_us >= kPendingTimeoutUs;
  }

}  // namespace quic_session_proof
