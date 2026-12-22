/**
 * @file src/udp_tunnel.cpp
 * @brief Wire-format encode/decode for the VipleStream relay UDP tunnel.
 *
 * This module is intentionally free of any I/O or asio dependency — it only
 * manipulates buffers and crypto. The actual socket / websocket carriers are
 * wired up in stream.cpp and relay.cpp in later phases.
 */
#include "udp_tunnel.h"
#include "thread_scratch.h"

#include <cstring>

#include <openssl/hmac.h>
#include <openssl/evp.h>

namespace udp_tunnel {

  Mode parse_mode(const std::string &s) {
    if (s == "direct" || s == "direct_only") return Mode::DIRECT_ONLY;
    if (s == "udp" || s == "udp_tunnel")     return Mode::UDP_TUNNEL;
    if (s == "ws"  || s == "ws_tunnel")      return Mode::WS_TUNNEL;
    // "auto", empty, and anything unknown fall back to AUTO.
    return Mode::AUTO;
  }

  const char *mode_name(Mode m) {
    switch (m) {
      case Mode::AUTO:        return "auto";
      case Mode::DIRECT_ONLY: return "direct_only";
      case Mode::UDP_TUNNEL:  return "udp_tunnel";
      case Mode::WS_TUNNEL:   return "ws_tunnel";
    }
    return "?";
  }

  const char *carrier_name(Carrier c) {
    switch (c) {
      case Carrier::NONE:      return "none";
      case Carrier::DIRECT:    return "direct";
      case Carrier::UDP_RELAY: return "udp-relay";
      case Carrier::WS_RELAY:  return "ws-relay";
    }
    return "?";
  }

  void compute_hmac16(const std::array<uint8_t, TOKEN_LEN> &token,
                      const uint8_t *data, size_t len,
                      uint8_t out[HMAC_LEN]) {
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    HMAC(EVP_sha256(), token.data(), static_cast<int>(token.size()),
         data, len, mac, &mac_len);
    // Truncate to first 16 bytes. Truncating HMAC is standard practice —
    // see RFC 2104 §5 and TLS 1.2 CBC-HMAC constructions.
    std::memcpy(out, mac, HMAC_LEN);
  }

  /**
   * [VIPLE-PERF] Two-part HMAC-SHA256-128 — computes HMAC over two
   * non-contiguous buffers without allocating an intermediate copy.
   * Uses a thread_local HMAC_CTX to avoid per-call ctx allocation.
   */
  static void compute_hmac16_2part(
      const std::array<uint8_t, TOKEN_LEN> &token,
      const uint8_t *part1, size_t len1,
      const uint8_t *part2, size_t len2,
      uint8_t out[HMAC_LEN]) {
    // Thread-local context reused across calls — avoids per-packet heap alloc.
    struct hmac_ctx_holder {
      HMAC_CTX *ctx = HMAC_CTX_new();
      ~hmac_ctx_holder() {
        if (ctx) {
          HMAC_CTX_free(ctx);
        }
      }
    };
    // §TLS-EXIT（2026-12-09）：原本是 static thread_local hmac_ctx_holder。MinGW 上帶解構子的 thread_local 在執行緒
    // 結束、儲存區已被 emutls 釋放之後才解構（HMAC_CTX_free 拿到的是已釋放記憶體裡的指標），改用 util::thread_scratch。
    // 下面的 s_key／s_keyed 是平凡型別，留在 thread_local 沒問題。
    auto &s_holder = util::thread_scratch<hmac_ctx_holder>();
    HMAC_CTX *s_ctx = s_holder.ctx;

    // §PERF-R3（2026-11-26）：同一條 flow 的 token 不變，每包重新帶 key 呼叫 HMAC_Init_ex 會重算 ipad／opad
    // （每包多兩次 SHA-256 壓縮）。這個執行緒上一次用的就是同一把 key 時傳 key＝NULL、md＝NULL，OpenSSL 沿用已展開的
    // key 狀態重新開始一次 HMAC（文件記載的重用方式），算出的值完全相同。換 key 或初始化失敗就照原本帶 key 重設。
    static thread_local std::array<uint8_t, TOKEN_LEN> s_key {};
    static thread_local bool s_keyed = false;
    if (s_keyed && s_key == token) {
      if (HMAC_Init_ex(s_ctx, nullptr, 0, nullptr, nullptr) != 1) {
        s_keyed = false;
      }
    }
    if (!s_keyed || s_key != token) {
      s_keyed = HMAC_Init_ex(s_ctx, token.data(), static_cast<int>(token.size()),
                             EVP_sha256(), nullptr) == 1;
      s_key = token;
    }
    HMAC_Update(s_ctx, part1, len1);
    if (len2 > 0) {
      HMAC_Update(s_ctx, part2, len2);
    }

    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    HMAC_Final(s_ctx, mac, &mac_len);
    std::memcpy(out, mac, HMAC_LEN);
  }

  static void write_be16(std::vector<uint8_t> &buf, size_t offset, uint16_t v) {
    buf[offset]     = static_cast<uint8_t>((v >> 8) & 0xFF);
    buf[offset + 1] = static_cast<uint8_t>(v & 0xFF);
  }

  static uint16_t read_be16(const uint8_t *p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
  }

  // Constant-time compare to avoid timing leaks on mismatch.
  static bool mac_equal(const uint8_t *a, const uint8_t *b) {
    unsigned diff = 0;
    for (size_t i = 0; i < HMAC_LEN; ++i) {
      diff |= static_cast<unsigned>(a[i] ^ b[i]);
    }
    return diff == 0;
  }

  void encode_packet(const Flow &flow,
                     uint16_t src_port, uint16_t dst_port,
                     const uint8_t *payload, size_t payload_len,
                     std::vector<uint8_t> &out) {
    if (flow.proto != 1) {
      out.clear();
      return;
    }
    out.resize(HEADER_LEN + payload_len);
    // magic, flow, src, dst — fill the first 8 bytes.
    out[0] = MAGIC_0;
    out[1] = MAGIC_1;
    write_be16(out, 2, flow.flow_id);
    write_be16(out, 4, src_port);
    write_be16(out, 6, dst_port);
    // HMAC slot (offset 8..23) is filled below; append payload first so the
    // HMAC input layout is exactly [fixed header 8B][payload] (i.e. the HMAC
    // bytes are excluded from the HMAC input).
    if (payload_len) {
      std::memcpy(out.data() + HEADER_LEN, payload, payload_len);
    }
    // [VIPLE-PERF] Compute HMAC directly over the two non-contiguous parts
    // (8-byte header + payload) without allocating an intermediate buffer.
    uint8_t hmac[HMAC_LEN];
    compute_hmac16_2part(flow.token, out.data(), 8, payload, payload_len, hmac);
    std::memcpy(out.data() + 8, hmac, HMAC_LEN);
  }

  bool parse_packet(const Flow &flow,
                    const uint8_t *data, size_t len,
                    uint16_t &out_src_port, uint16_t &out_dst_port,
                    const uint8_t *&out_payload, size_t &out_payload_len) {
    if (flow.proto != 1) return false;  // 第二版的 flow 沒有共用 token，不可以拿全 0 的去驗
    if (len < HEADER_LEN) return false;
    if (data[0] != MAGIC_0 || data[1] != MAGIC_1) return false;

    const uint16_t flow_id  = read_be16(data + 2);
    if (flow_id != flow.flow_id) return false;
    const uint16_t src_port = read_be16(data + 4);
    const uint16_t dst_port = read_be16(data + 6);
    const uint8_t *recv_mac = data + 8;
    const uint8_t *payload  = data + HEADER_LEN;
    const size_t   payload_len = len - HEADER_LEN;

    // [VIPLE-PERF] Two-part HMAC avoids per-packet heap allocation.
    uint8_t expected[HMAC_LEN];
    compute_hmac16_2part(flow.token, data, 8, payload, payload_len, expected);
    if (!mac_equal(expected, recv_mac)) return false;

    out_src_port = src_port;
    out_dst_port = dst_port;
    out_payload = payload;
    out_payload_len = payload_len;
    return true;
  }

  bool encode_packet_v2(const Flow &flow, uint64_t seq,
                        uint16_t src_port, uint16_t dst_port,
                        const uint8_t *payload, size_t payload_len,
                        std::vector<uint8_t> &out) {
    if (flow.proto != 2 || seq == 0 || seq > v2::SEQ_MAX ||
        payload_len > v2::MAX_PAYLOAD_LEN) {
      out.clear();
      return false;
    }
    out.resize(v2::HEADER_LEN + payload_len);
    v2::write_header(out.data(), {flow.flow_id, src_port, dst_port, seq});
    if (payload_len) {
      std::memcpy(out.data() + v2::HEADER_LEN, payload, payload_len);
    }
    compute_hmac16_2part(flow.send_token, out.data(), v2::TAG_OFFSET,
                         payload, payload_len, out.data() + v2::TAG_OFFSET);
    return true;
  }

  parse_e parse_packet_v2(const Flow &flow,
                          const uint8_t *data, size_t len,
                          uint64_t &out_seq,
                          uint16_t &out_src_port, uint16_t &out_dst_port,
                          const uint8_t *&out_payload, size_t &out_payload_len) {
    if (flow.proto != 2) return parse_e::not_ours;
    v2::header_t h;
    const auto hr = v2::read_header(data, len, h);
    if (hr == v2::header_result_e::not_v2) {
      // 第一版格式、但寫著這條 flow 的編號：版本不符要算丟棄；其他的是別條 flow 或雜訊
      const bool v1_for_us = len >= HEADER_LEN && data[0] == MAGIC_0 && data[1] == MAGIC_1 &&
                             read_be16(data + 2) == flow.flow_id;
      return v1_for_us ? parse_e::rejected : parse_e::not_ours;
    }
    if (h.flow_id != flow.flow_id) return parse_e::not_ours;
    if (hr != v2::header_result_e::ok) return parse_e::rejected;

    const uint8_t *payload = data + v2::HEADER_LEN;
    const size_t payload_len = len - v2::HEADER_LEN;
    uint8_t expected[HMAC_LEN];
    compute_hmac16_2part(flow.recv_token, data, v2::TAG_OFFSET, payload, payload_len, expected);
    if (!mac_equal(expected, data + v2::TAG_OFFSET)) return parse_e::rejected;

    out_seq = h.seq;
    out_src_port = h.src_port;
    out_dst_port = h.dst_port;
    out_payload = payload;
    out_payload_len = payload_len;
    return parse_e::ok;
  }

  bool hex_to_token(const std::string &hex, std::array<uint8_t, TOKEN_LEN> &out) {
    if (hex.size() != TOKEN_LEN * 2) return false;
    auto nibble = [](char c, uint8_t &v) {
      if (c >= '0' && c <= '9') { v = static_cast<uint8_t>(c - '0'); return true; }
      if (c >= 'a' && c <= 'f') { v = static_cast<uint8_t>(c - 'a' + 10); return true; }
      if (c >= 'A' && c <= 'F') { v = static_cast<uint8_t>(c - 'A' + 10); return true; }
      return false;
    };
    for (size_t i = 0; i < TOKEN_LEN; ++i) {
      uint8_t hi, lo;
      if (!nibble(hex[2 * i], hi) || !nibble(hex[2 * i + 1], lo)) return false;
      out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
  }

  std::string token_to_hex(const std::array<uint8_t, TOKEN_LEN> &token) {
    static const char *const H = "0123456789abcdef";
    std::string s;
    s.resize(TOKEN_LEN * 2);
    for (size_t i = 0; i < TOKEN_LEN; ++i) {
      s[2 * i]     = H[(token[i] >> 4) & 0x0F];
      s[2 * i + 1] = H[token[i] & 0x0F];
    }
    return s;
  }

}  // namespace udp_tunnel
