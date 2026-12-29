/**
 * @file src/quic_punch_policy.h
 * @brief §Q-PUNCH：MP-QUIC 加開路徑打洞的純邏輯（訊息編解碼、STUN 解析、位址與限流判斷，單元測試在 tests/unit/test_quic_punch_policy.cpp）。
 *
 * 這裡不碰 socket、不睡覺、不持有 picoquic 狀態；網路 I/O 與等待在 quic_server.cpp 的 IO 執行緒做，
 * client 端對應的純函式在 moonlight-common-c 的 QuicPunch.h，兩份實作同一份線上格式。
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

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

namespace quic_punch_policy {

  inline constexpr int kFlowPunch = 5;
  inline constexpr std::size_t kNonceLen = 16;
  inline constexpr std::size_t kMsgLen = 30;
  inline constexpr std::size_t kProbeLen = 28;
  inline constexpr std::uint8_t kVersion = 1;
  inline constexpr std::uint8_t kMsgReq = 1;
  inline constexpr std::uint8_t kMsgRsp = 2;
  inline constexpr std::uint8_t kProbeHost = 1;
  inline constexpr std::uint8_t kProbeClient = 2;
  inline constexpr std::uint8_t kProbeAck = 3;

  inline constexpr int kHostProbeCount = 20;
  inline constexpr std::uint64_t kProbeIntervalUs = 100000;
  inline constexpr int kReqRetryMs = 300;
  inline constexpr int kReqMaxSends = 5;
  inline constexpr std::uint64_t kClientWaitUs = 3000000;
  inline constexpr int kStunWaitMs = 1000;
  inline constexpr int kStunSends = 2;  // 初送一次、重送一次
  inline constexpr std::uint64_t kExtCacheUs = 20000000;
  inline constexpr std::uint64_t kRateWindowUs = 10000000;
  inline constexpr int kRateMaxInWindow = 2;
  inline constexpr int kRateMaxTotal = 10;

  inline constexpr std::uint32_t kStunCookie = 0x2112A442u;

  struct msg_t {
    std::uint8_t type = 0;
    std::array<std::uint8_t, kNonceLen> nonce{};
    std::uint32_t ipv4HostOrder = 0;
    std::uint16_t portHostOrder = 0;
  };

  struct probe_t {
    std::uint8_t kind = 0;
    std::uint16_t seq = 0;
    std::array<std::uint8_t, kNonceLen> nonce{};
  };

  struct mapped_t {
    std::uint32_t ipv4HostOrder = 0;
    std::uint16_t portHostOrder = 0;
  };

  enum class stun_status_e {
    ok,
    short_packet,
    bad_header,
    txn_mismatch,
    bad_length,
    no_address,
  };

  enum class admit_e {
    new_attempt,
    retry,
    reject_window,
    reject_total,
  };

  namespace detail {
    inline std::uint16_t rd16(const std::uint8_t *p) {
      return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                        static_cast<std::uint16_t>(p[1]));
    }
    inline std::uint32_t rd32(const std::uint8_t *p) {
      return (static_cast<std::uint32_t>(p[0]) << 24) |
             (static_cast<std::uint32_t>(p[1]) << 16) |
             (static_cast<std::uint32_t>(p[2]) << 8) |
             static_cast<std::uint32_t>(p[3]);
    }
    inline void wr16(std::uint8_t *p, std::uint16_t v) {
      p[0] = static_cast<std::uint8_t>(v >> 8);
      p[1] = static_cast<std::uint8_t>(v & 0xFFu);
    }
    inline void wr32(std::uint8_t *p, std::uint32_t v) {
      p[0] = static_cast<std::uint8_t>(v >> 24);
      p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
      p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
      p[3] = static_cast<std::uint8_t>(v & 0xFFu);
    }
    template <std::size_t N>
    inline bool nonce_zero(const std::array<std::uint8_t, N> &nonce) {
      std::uint8_t acc = 0;
      for (auto b : nonce) {
        acc |= b;
      }
      return acc == 0;
    }
    inline bool nonce_zero(std::span<const std::uint8_t> nonce) {
      std::uint8_t acc = 0;
      for (auto b : nonce) {
        acc |= b;
      }
      return acc == 0;
    }
  }  // namespace detail

  [[nodiscard]] inline int encode_msg(std::uint8_t type,
                                      const std::array<std::uint8_t, kNonceLen> &nonce,
                                      std::uint32_t ipv4HostOrder, std::uint16_t portHostOrder,
                                      std::span<std::uint8_t> out) {
    if (out.size() < kMsgLen) {
      return -1;
    }
    if (type != kMsgReq && type != kMsgRsp) {
      return -1;
    }
    if (detail::nonce_zero(nonce) || portHostOrder == 0) {
      return -1;
    }
    std::memset(out.data(), 0, kMsgLen);
    out[0] = 'V'; out[1] = 'P'; out[2] = 'Q'; out[3] = 'P';
    out[4] = kVersion;
    out[5] = type;
    std::memcpy(out.data() + 8, nonce.data(), kNonceLen);
    detail::wr32(out.data() + 24, ipv4HostOrder);
    detail::wr16(out.data() + 28, portHostOrder);
    return static_cast<int>(kMsgLen);
  }

  [[nodiscard]] inline bool decode_msg(std::span<const std::uint8_t> data, msg_t &out) {
    if (data.size() != kMsgLen) {
      return false;
    }
    if (data[0] != 'V' || data[1] != 'P' || data[2] != 'Q' || data[3] != 'P') {
      return false;
    }
    if (data[4] != kVersion || data[6] != 0 || data[7] != 0) {
      return false;
    }
    if (data[5] != kMsgReq && data[5] != kMsgRsp) {
      return false;
    }
    if (detail::nonce_zero(data.subspan(8, kNonceLen))) {
      return false;
    }
    if (detail::rd16(data.data() + 28) == 0) {
      return false;
    }
    out = msg_t{};
    out.type = data[5];
    std::memcpy(out.nonce.data(), data.data() + 8, kNonceLen);
    out.ipv4HostOrder = detail::rd32(data.data() + 24);
    out.portHostOrder = detail::rd16(data.data() + 28);
    return true;
  }

  [[nodiscard]] inline bool probe_kind_valid(std::uint8_t kind) {
    return kind == kProbeHost || kind == kProbeClient || kind == kProbeAck;
  }

  [[nodiscard]] inline int encode_probe(std::uint8_t kind,
                                        const std::array<std::uint8_t, kNonceLen> &nonce,
                                        std::uint16_t seq, std::span<std::uint8_t> out) {
    if (out.size() < kProbeLen) {
      return -1;
    }
    if (!probe_kind_valid(kind) || detail::nonce_zero(nonce)) {
      return -1;
    }
    std::memset(out.data(), 0, kProbeLen);
    out[0] = 0x00;
    out[1] = 'V'; out[2] = 'P'; out[3] = 'Q'; out[4] = 'K';
    out[5] = kVersion;
    out[6] = kind;
    std::memcpy(out.data() + 8, nonce.data(), kNonceLen);
    detail::wr16(out.data() + 24, seq);
    return static_cast<int>(kProbeLen);
  }

  [[nodiscard]] inline bool decode_probe(std::span<const std::uint8_t> data, probe_t &out) {
    if (data.size() != kProbeLen) {
      return false;
    }
    if (data[0] != 0x00 || data[1] != 'V' || data[2] != 'P' || data[3] != 'Q' ||
        data[4] != 'K' || data[5] != kVersion || data[7] != 0 ||
        data[26] != 0 || data[27] != 0) {
      return false;
    }
    if (!probe_kind_valid(data[6]) || detail::nonce_zero(data.subspan(8, kNonceLen))) {
      return false;
    }
    out = probe_t{};
    out.kind = data[6];
    out.seq = detail::rd16(data.data() + 24);
    std::memcpy(out.nonce.data(), data.data() + 8, kNonceLen);
    return true;
  }

  // 只看外形（長度＋magic＋版號＋kind），不驗 nonce；給「這是不是打洞探測封包，要不要攔下不要丟 picoquic」用。
  [[nodiscard]] inline bool looks_like_probe(std::span<const std::uint8_t> data) {
    if (data.size() != kProbeLen) {
      return false;
    }
    return data[0] == 0x00 && data[1] == 'V' && data[2] == 'P' && data[3] == 'Q' &&
           data[4] == 'K' && data[5] == kVersion && probe_kind_valid(data[6]);
  }

  // 合法 QUIC 封包第一個 byte 的 fixed bit（0x40）必為 1；打洞探測封包第一個 byte 是 0x00，不像 QUIC。
  [[nodiscard]] inline bool looks_like_quic(std::span<const std::uint8_t> data) {
    if (data.empty()) {
      return false;
    }
    return (data[0] & 0x40u) != 0;
  }

  // §Q-PUNCH：任務列舉的不可達目的位址（私有、loopback、link-local、CGNAT、multicast、廣播、0/8、240/4）
  // 之外才是公網單播 IPv4。入參是主機位元組序。
  [[nodiscard]] inline bool is_public_unicast_ipv4(std::uint32_t ipv4HostOrder) {
    const std::uint32_t a = (ipv4HostOrder >> 24) & 0xFFu;
    const std::uint32_t b = (ipv4HostOrder >> 16) & 0xFFu;
    if (a == 0 || a == 10 || a == 127 || a >= 224) {
      return false;
    }
    if (a == 172 && b >= 16 && b <= 31) {
      return false;
    }
    if (a == 192 && b == 168) {
      return false;
    }
    if (a == 100 && b >= 64 && b <= 127) {
      return false;
    }
    if (a == 169 && b == 254) {
      return false;
    }
    return true;
  }

  // 兩台 STUN 的對外埠不同＝映射隨目的地變（symmetric），仍試一次只是成功率低，要記下來。
  // 回傳 1=symmetric、0=不是、-1=資訊不足（任一台沒查到）。
  [[nodiscard]] inline int symmetric(std::uint16_t port1, std::uint16_t port2, bool have1, bool have2) {
    if (!have1 || !have2) {
      return -1;
    }
    return port1 != port2 ? 1 : 0;
  }

  // 失敗退避（µs）：第 1、2、3 次失敗後等 60、120、300 秒，第 4 次失敗起整場不再試（網路變動重置由呼叫端做）。
  [[nodiscard]] inline std::uint64_t backoff_us(int fails) {
    switch (fails) {
      case 1: return 60000000ULL;
      case 2: return 120000000ULL;
      case 3: return 300000000ULL;
      default:
        return fails <= 0 ? 0 : ~static_cast<std::uint64_t>(0);
    }
  }

  // host 對外位址快取是否還新鮮（20 秒）。時鐘倒退視為不新鮮，重新查。
  [[nodiscard]] inline bool ext_cache_fresh(std::uint64_t cachedUs, std::uint64_t nowUs, bool valid) {
    if (!valid || nowUs < cachedUs) {
      return false;
    }
    return (nowUs - cachedUs) < kExtCacheUs;
  }

  // host 是否可回應這條連線的打洞要求：必須是場次登記表裡的連線、協商了打洞、已 ready；
  // 綁了場次證明的還要證明已驗證。舊式登記（沒證明）靠 stream.cpp 的場次閘門安裝才會協商到打洞。
  [[nodiscard]] inline bool host_may_serve(bool inSessions, bool proofBound, bool proofVerified,
                                           bool punchNegotiated, bool ready) {
    if (!inSessions || !punchNegotiated || !ready) {
      return false;
    }
    if (proofBound && !proofVerified) {
      return false;
    }
    return true;
  }

  /// host 限流：每場每 10 秒最多 2 次新的打洞交換、每場合計最多 10 次。
  /// 同一個 nonce＋位址的重送（client 沒等到回應時的重送）算同一次，不佔額度；新 nonce 才計數。
  class host_limiter_t {
  public:
    [[nodiscard]] admit_e admit(std::uint64_t nowUs,
                                const std::array<std::uint8_t, kNonceLen> &nonce,
                                std::uint32_t ipv4HostOrder, std::uint16_t portHostOrder) {
      if (_hasLast && _lastIpv4HostOrder == ipv4HostOrder &&
          _lastPortHostOrder == portHostOrder && _lastNonce == nonce) {
        return admit_e::retry;
      }
      if (_total >= kRateMaxTotal) {
        return admit_e::reject_total;
      }
      int inWindow = 0;
      for (int i = 0; i < _total; i++) {
        if (nowUs >= _stampsUs[i] && nowUs - _stampsUs[i] < kRateWindowUs) {
          inWindow++;
        }
      }
      if (inWindow >= kRateMaxInWindow) {
        return admit_e::reject_window;
      }
      _stampsUs[_total++] = nowUs;
      _lastNonce = nonce;
      _lastIpv4HostOrder = ipv4HostOrder;
      _lastPortHostOrder = portHostOrder;
      _hasLast = true;
      return admit_e::new_attempt;
    }

    [[nodiscard]] int total() const {
      return _total;
    }

  private:
    std::array<std::uint64_t, kRateMaxTotal> _stampsUs{};
    int _total = 0;
    std::array<std::uint8_t, kNonceLen> _lastNonce{};
    std::uint32_t _lastIpv4HostOrder = 0;
    std::uint16_t _lastPortHostOrder = 0;
    bool _hasLast = false;
  };

  [[nodiscard]] inline int build_stun_request(const std::array<std::uint8_t, 12> &txn,
                                              std::span<std::uint8_t> out) {
    if (out.size() < 20) {
      return -1;
    }
    std::memset(out.data(), 0, 20);
    detail::wr16(out.data(), 0x0001);
    detail::wr16(out.data() + 2, 0);
    detail::wr32(out.data() + 4, kStunCookie);
    std::memcpy(out.data() + 8, txn.data(), 12);
    return 20;
  }

  // 只給單元測試模擬 STUN 伺服器回應（生產程式不呼叫）：用另一端的編碼函式產生回應資料，
  // 避免兩端用同一個誤解自己手寫位元組互測。withUnknownAttr 時在對外位址屬性前塞一個未知屬性。
  [[nodiscard]] inline int build_stun_success_response(const std::array<std::uint8_t, 12> &txn,
                                                       std::uint32_t ipv4HostOrder,
                                                       std::uint16_t portHostOrder,
                                                       bool useXor, bool withUnknownAttr,
                                                       std::span<std::uint8_t> out) {
    const int addrAttrLen = 12;
    const int unknownLen = withUnknownAttr ? 8 : 0;
    const int total = 20 + unknownLen + addrAttrLen;
    if (out.size() < static_cast<std::size_t>(total) || portHostOrder == 0) {
      return -1;
    }
    std::memset(out.data(), 0, static_cast<std::size_t>(total));
    detail::wr16(out.data(), 0x0101);
    detail::wr16(out.data() + 2, static_cast<std::uint16_t>(total - 20));
    detail::wr32(out.data() + 4, kStunCookie);
    std::memcpy(out.data() + 8, txn.data(), 12);
    std::uint8_t *attr = out.data() + 20;
    if (withUnknownAttr) {
      detail::wr16(attr, 0x8001);
      detail::wr16(attr + 2, 4);
      attr[4] = 'T'; attr[5] = 'E'; attr[6] = 'S'; attr[7] = 'T';
      attr += 8;
    }
    detail::wr16(attr, useXor ? 0x0020 : 0x0001);
    detail::wr16(attr + 2, 8);
    attr[4] = 0;
    attr[5] = 1;
    if (useXor) {
      detail::wr16(attr + 6, static_cast<std::uint16_t>(portHostOrder ^ (kStunCookie >> 16)));
      detail::wr32(attr + 8, ipv4HostOrder ^ kStunCookie);
    } else {
      detail::wr16(attr + 6, portHostOrder);
      detail::wr32(attr + 8, ipv4HostOrder);
    }
    return total;
  }

  // 前兩個 bit 是 00 且 cookie 正確，才可能是 STUN 回應（交易編號還要另外比對）。
  [[nodiscard]] inline bool stun_candidate(std::span<const std::uint8_t> data) {
    if (data.size() < 8) {
      return false;
    }
    if ((data[0] & 0xC0u) != 0) {
      return false;
    }
    return detail::rd32(data.data() + 4) == kStunCookie;
  }

  [[nodiscard]] inline stun_status_e parse_stun_response(std::span<const std::uint8_t> data,
                                                         const std::array<std::uint8_t, 12> &expectedTxn,
                                                         mapped_t &out) {
    if (data.size() < 20) {
      return stun_status_e::short_packet;
    }
    if ((data[0] & 0xC0u) != 0 || detail::rd16(data.data()) != 0x0101 ||
        detail::rd32(data.data() + 4) != kStunCookie) {
      return stun_status_e::bad_header;
    }
    if (std::memcmp(data.data() + 8, expectedTxn.data(), 12) != 0) {
      return stun_status_e::txn_mismatch;
    }
    const int msgLen = detail::rd16(data.data() + 2);
    if (msgLen > static_cast<int>(data.size()) - 20) {
      return stun_status_e::bad_length;
    }
    const int end = 20 + msgLen;
    int off = 20;
    while (off < end) {
      if (end - off < 4) {
        return stun_status_e::bad_length;
      }
      const std::uint16_t atype = static_cast<std::uint16_t>(detail::rd16(data.data() + off));
      const std::uint16_t alen = detail::rd16(data.data() + off + 2);
      const std::uint32_t padded = (static_cast<std::uint32_t>(alen) + 3u) & ~3u;
      if (static_cast<std::uint32_t>(end - off - 4) < padded) {
        return stun_status_e::bad_length;
      }
      if (atype == 0x0020 || atype == 0x0001) {
        if (alen != 8 || data[static_cast<std::size_t>(off) + 5] != 1) {
          return stun_status_e::bad_length;
        }
        const std::uint16_t rawPort = detail::rd16(data.data() + off + 6);
        const std::uint32_t rawAddr = detail::rd32(data.data() + off + 8);
        if (atype == 0x0020) {
          out.ipv4HostOrder = rawAddr ^ kStunCookie;
          out.portHostOrder = static_cast<std::uint16_t>(rawPort ^ (kStunCookie >> 16));
        } else {
          out.ipv4HostOrder = rawAddr;
          out.portHostOrder = rawPort;
        }
        return stun_status_e::ok;
      }
      off += 4 + static_cast<int>(padded);
    }
    return stun_status_e::no_address;
  }

}  // namespace quic_punch_policy
