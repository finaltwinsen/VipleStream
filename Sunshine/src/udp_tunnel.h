/**
 * @file src/udp_tunnel.h
 * @brief VipleStream UDP tunnel wire format and peer-side types.
 *
 * When direct peer-to-peer UDP and NAT hole punch both fail, Sunshine can
 * tunnel its streaming UDP traffic (video / audio / control / input) through
 * the signaling relay server. Two carriers are supported:
 *
 *  - UDP tunnel: send the datagram as a UDP packet to the relay's UDP port.
 *    Fast (single relay hop) but requires outbound UDP to the relay.
 *
 *  - WS tunnel:  send the datagram as a WebSocket binary frame (opcode 0x2)
 *    over the existing relay signaling WSS connection. Works anywhere the
 *    control WS already works (e.g. through Cloudflare Tunnel) but carries
 *    the TCP head-of-line-blocking cost.
 *
 * Both carriers share the same authenticated header. There are two versions; the
 * relay picks one per flow and they are never mixed on the same flow. Version 2
 * (magic 'VQ', 32-byte header, one key per direction, sequence number) is
 * described in udp_tunnel_v2.h. Version 1, still used when the relay or the
 * other peer is older:
 *
 *     offset 0 : magic 'VP'           (2 bytes)
 *     offset 2 : flow_id              (uint16, big-endian)
 *     offset 4 : src_port             (uint16, big-endian)
 *     offset 6 : dst_port             (uint16, big-endian)
 *     offset 8 : HMAC-SHA256(token, magic||flow_id||src_port||dst_port||payload)[:16]
 *     offset 24: payload (opaque UDP datagram: RTP, ENet frame, etc.)
 *
 * The HMAC covers everything except its own bytes — both peers share the
 * 16-byte token handed out by the relay at allocation, so either side can
 * verify without the relay re-signing on forward.
 *
 * src_port / dst_port carry the Sunshine/Moonlight logical port (e.g.
 * 47999 for ENet control, 47998 for video RTP) so a single tunnel flow
 * can multiplex all four streaming ports between the same pair of peers.
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "udp_tunnel_v2.h"

namespace udp_tunnel {

  // Wire-format constants.
  inline constexpr uint8_t MAGIC_0 = 'V';
  inline constexpr uint8_t MAGIC_1 = 'P';
  inline constexpr size_t HEADER_LEN = 24;   // magic(2) + flow(2) + src(2) + dst(2) + hmac(16)
  inline constexpr size_t HMAC_LEN = 16;
  inline constexpr size_t TOKEN_LEN = 16;

  /**
   * Per-session preference for how to carry streaming UDP traffic.
   * Populated from config::stream.udp_tunnel_mode.
   */
  enum class Mode : int {
    AUTO = 0,          // Try direct → UDP tunnel → WS tunnel (probe-based)
    DIRECT_ONLY = 1,   // Only direct P2P; no relay fallback
    UDP_TUNNEL = 2,    // Always use relay UDP tunnel
    WS_TUNNEL = 3,     // Always use relay WS tunnel (worst latency, but most reachable)
  };

  Mode parse_mode(const std::string &s);
  const char *mode_name(Mode m);

  /**
   * Transport actually in use for a given flow at the moment.
   * AUTO is only a preference — the live state is one of the three carriers
   * below (or NONE before handshake / on shutdown).
   */
  enum class Carrier : int {
    NONE = 0,
    DIRECT = 1,
    UDP_RELAY = 2,
    WS_RELAY = 3,
    QUIC_DIRECT = 4,   // VipleStream: MP-QUIC multipath (direct, no relay)
  };

  const char *carrier_name(Carrier c);

  /**
   * One allocated tunnel flow between this Sunshine server and a specific
   * remote peer (client UUID). Populated when the relay responds to an
   * `udp_tunnel_allocate` request. In version 1 `token` is a secret shared by
   * both peers; in version 2 (§RELAY-UDP-V2) this side signs with `send_token`
   * and verifies with `recv_token`, and `token` stays all-zero.
   */
  struct Flow {
    uint16_t flow_id = 0;                         // relay-assigned, 1..65535
    uint8_t proto = 1;                            // packet version of this flow: 1 or 2
    std::array<uint8_t, TOKEN_LEN> token{};       // proto 1: HMAC key
    std::array<uint8_t, TOKEN_LEN> send_token{};  // proto 2: this side -> relay
    std::array<uint8_t, TOKEN_LEN> recv_token{};  // proto 2: relay -> this side
    std::string relay_udp_host;                   // resolved by caller
    uint16_t relay_udp_port = 0;
    std::string remote_uuid;                      // peer on the other side
    bool is_side_a = false;                       // true if we requested allocate

    bool valid() const { return flow_id != 0; }
  };

  /**
   * Compute HMAC-SHA256(token, data)[:16].
   * Thread-safe; uses OpenSSL HMAC under the hood.
   */
  void compute_hmac16(const std::array<uint8_t, TOKEN_LEN> &token,
                      const uint8_t *data, size_t len,
                      uint8_t out[HMAC_LEN]);

  /**
   * Build one version 1 tunnel packet: [header][payload]. `out` is resized to
   * HEADER_LEN + payload_len bytes (left empty if the flow is not version 1).
   */
  void encode_packet(const Flow &flow,
                     uint16_t src_port, uint16_t dst_port,
                     const uint8_t *payload, size_t payload_len,
                     std::vector<uint8_t> &out);

  /**
   * Validate an inbound tunnel packet (check magic + HMAC under this flow's
   * token). On success fills the out parameters and returns true; on any
   * validation failure returns false without touching the out params.
   *
   * The returned pointer aliases the input buffer, so the caller must keep
   * the buffer alive while using the payload.
   */
  bool parse_packet(const Flow &flow,
                    const uint8_t *data, size_t len,
                    uint16_t &out_src_port, uint16_t &out_dst_port,
                    const uint8_t *&out_payload, size_t &out_payload_len);

  /**
   * §RELAY-UDP-V2：第二版封包（格式見 udp_tunnel_v2.h），用 flow.send_token 簽。
   * flow 不是第二版、seq 不合法（0 或超過 48 位元）、或總長超過 v2::MAX_PACKET_LEN 時回 false，out 清空。
   */
  bool encode_packet_v2(const Flow &flow, uint64_t seq,
                        uint16_t src_port, uint16_t dst_port,
                        const uint8_t *payload, size_t payload_len,
                        std::vector<uint8_t> &out);

  enum class parse_e {
    ok,
    not_ours,  // 別條 flow 的（WebSocket 載體會把每個封包交給每條隧道），不算丟棄
    rejected,  // 這條 flow 的，但版本不符、欄位不合法或 HMAC 不符
  };

  /**
   * §RELAY-UDP-V2：驗第二版封包（flow.recv_token）。只有 ok 時才填 out 參數。
   * 這裡不看重放：呼叫端拿 out_seq 去過 v2::replay_window_t。out_payload 指向輸入緩衝。
   */
  parse_e parse_packet_v2(const Flow &flow,
                          const uint8_t *data, size_t len,
                          uint64_t &out_seq,
                          uint16_t &out_src_port, uint16_t &out_dst_port,
                          const uint8_t *&out_payload, size_t &out_payload_len);

  /**
   * Convenience helpers to convert between the hex token used on the WS
   * signaling wire and the raw 16-byte form used for HMAC.
   */
  bool hex_to_token(const std::string &hex, std::array<uint8_t, TOKEN_LEN> &out);
  std::string token_to_hex(const std::array<uint8_t, TOKEN_LEN> &token);

}  // namespace udp_tunnel
