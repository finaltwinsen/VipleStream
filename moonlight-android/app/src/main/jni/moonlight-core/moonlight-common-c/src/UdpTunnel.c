/*
 * UdpTunnel.c — VipleStream relay UDP tunnel wire format (client side).
 * See UdpTunnel.h for the wire layout and full documentation.
 */
#include "UdpTunnel.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "PlatformCrypto.h"

/*
 * Platform-agnostic HMAC-SHA256 via PlatformCrypto. moonlight-common-c
 * already wraps openssl's HMAC in PlatformCrypto_hmac256 (or an
 * equivalent mbedtls path on Android), so this file avoids including
 * openssl/hmac.h directly.
 *
 * The first 16 bytes of the full 32-byte HMAC are used; truncating HMAC
 * is standard practice (RFC 2104 §5).
 */
void VpTunnel_hmac16(const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN],
                     const uint8_t *data, size_t len,
                     uint8_t out[VP_UDPTUNNEL_HMAC_LEN]) {
    uint8_t full[32];
    PltHmac256(token, VP_UDPTUNNEL_TOKEN_LEN, data, len, full);
    memcpy(out, full, VP_UDPTUNNEL_HMAC_LEN);
}

static void write_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFF);
    p[1] = (uint8_t)(v & 0xFF);
}

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

size_t VpTunnel_encode(const VpTunnelFlow *flow,
                       uint16_t src_port, uint16_t dst_port,
                       const uint8_t *payload, size_t payload_len,
                       uint8_t *out, size_t out_capacity) {
    /* §REVIEW-1215 R081：HMAC 的長度參數是 int（PltHmac256），簽章長度 8 + payload_len 超過 INT_MAX 會被截斷成負數 */
    if (payload_len > (size_t)INT_MAX - 8) return 0;
    size_t total = VP_UDPTUNNEL_HEADER_LEN + payload_len;
    if (out_capacity < total) return 0;

    /* Fixed 8-byte prefix: magic + flow + src + dst. */
    out[0] = VP_UDPTUNNEL_MAGIC_0;
    out[1] = VP_UDPTUNNEL_MAGIC_1;
    write_be16(out + 2, flow->flow_id);
    write_be16(out + 4, src_port);
    write_be16(out + 6, dst_port);

    /* Append payload now so HMAC input is [fixed 8][payload]. */
    if (payload_len > 0 && payload != NULL) {
        memcpy(out + VP_UDPTUNNEL_HEADER_LEN, payload, payload_len);
    }

    /*
     * Build HMAC input on the stack when small; fall back to
     * chunked HMAC via a heap buffer only if the payload is large.
     * Moonlight packets are typically under 1500 bytes so the stack
     * path is the common case.
     */
    uint8_t stackbuf[2048];
    size_t signed_len = 8 + payload_len;
    uint8_t *signbuf = stackbuf;
    uint8_t *heapbuf = NULL;
    if (signed_len > sizeof(stackbuf)) {
        heapbuf = (uint8_t *)malloc(signed_len);
        if (!heapbuf) return 0;
        signbuf = heapbuf;
    }
    memcpy(signbuf, out, 8);
    if (payload_len > 0 && payload != NULL) {
        memcpy(signbuf + 8, payload, payload_len);
    }

    uint8_t mac[VP_UDPTUNNEL_HMAC_LEN];
    VpTunnel_hmac16(flow->token, signbuf, signed_len, mac);
    if (heapbuf) free(heapbuf);

    memcpy(out + 8, mac, VP_UDPTUNNEL_HMAC_LEN);
    return total;
}

int VpTunnel_parse(const VpTunnelFlow *flow,
                   const uint8_t *data, size_t len,
                   uint16_t *out_src_port, uint16_t *out_dst_port,
                   const uint8_t **out_payload, size_t *out_payload_len) {
    if (len < VP_UDPTUNNEL_HEADER_LEN) return 0;
    /* §REVIEW-1215 R081：同 VpTunnel_encode，簽章長度不可超過 PltHmac256 的 int 上限 */
    if (len - VP_UDPTUNNEL_HEADER_LEN > (size_t)INT_MAX - 8) return 0;
    if (data[0] != VP_UDPTUNNEL_MAGIC_0 || data[1] != VP_UDPTUNNEL_MAGIC_1) return 0;

    uint16_t flow_id  = read_be16(data + 2);
    if (flow_id != flow->flow_id) return 0;
    uint16_t src_port = read_be16(data + 4);
    uint16_t dst_port = read_be16(data + 6);
    const uint8_t *recv_mac    = data + 8;
    const uint8_t *payload     = data + VP_UDPTUNNEL_HEADER_LEN;
    size_t         payload_len = len - VP_UDPTUNNEL_HEADER_LEN;

    uint8_t stackbuf[2048];
    size_t signed_len = 8 + payload_len;
    uint8_t *signbuf = stackbuf;
    uint8_t *heapbuf = NULL;
    if (signed_len > sizeof(stackbuf)) {
        heapbuf = (uint8_t *)malloc(signed_len);
        if (!heapbuf) return 0;
        signbuf = heapbuf;
    }
    memcpy(signbuf, data, 8);
    if (payload_len > 0) memcpy(signbuf + 8, payload, payload_len);

    uint8_t expected[VP_UDPTUNNEL_HMAC_LEN];
    VpTunnel_hmac16(flow->token, signbuf, signed_len, expected);
    if (heapbuf) free(heapbuf);

    /* Constant-time compare to avoid timing leaks. */
    unsigned diff = 0;
    for (size_t i = 0; i < VP_UDPTUNNEL_HMAC_LEN; i++) {
        diff |= (unsigned)(expected[i] ^ recv_mac[i]);
    }
    if (diff != 0) return 0;

    if (out_src_port) *out_src_port = src_port;
    if (out_dst_port) *out_dst_port = dst_port;
    if (out_payload) *out_payload = payload;
    if (out_payload_len) *out_payload_len = payload_len;
    return 1;
}

/* ---- §RELAY-UDP-V2 ---- */

/*
 * HMAC-SHA256(key, hdr16 || payload)[:16]。一般封包（總長 2048 以內）用堆疊緩衝，更大的才配置。
 * 配置失敗回 0。呼叫端要先確認長度不超過 PltHmac256 的 int 上限。
 */
static int v2_tag(const uint8_t key[VP_UDPTUNNEL_TOKEN_LEN], const uint8_t *hdr16,
                  const uint8_t *payload, size_t payload_len,
                  uint8_t out[VP_UDPTUNNEL_HMAC_LEN]) {
    uint8_t stackbuf[2048];
    uint8_t *signbuf = stackbuf;
    uint8_t *heapbuf = NULL;
    size_t signed_len = VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN + payload_len;
    if (signed_len > sizeof(stackbuf)) {
        heapbuf = (uint8_t *)malloc(signed_len);
        if (!heapbuf) return 0;
        signbuf = heapbuf;
    }
    memcpy(signbuf, hdr16, VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN);
    if (payload_len > 0) {
        memcpy(signbuf + VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN, payload, payload_len);
    }
    VpTunnel_hmac16(key, signbuf, signed_len, out);
    if (heapbuf) free(heapbuf);
    return 1;
}

size_t VpTunnelV2_encode(const VpTunnelFlowV2 *flow, uint64_t seq,
                         uint16_t src_port, uint16_t dst_port,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *out, size_t out_capacity) {
    if (seq == 0 || seq > VP_UDPTUNNEL_V2_SEQ_MAX) return 0;
    if (payload_len > 0 && payload == NULL) return 0;
    /* 同 §REVIEW-1215 R081：PltHmac256 的長度參數是 int */
    if (payload_len > (size_t)INT_MAX - VP_UDPTUNNEL_V2_HEADER_LEN) return 0;
    size_t total = VP_UDPTUNNEL_V2_HEADER_LEN + payload_len;
    if (out_capacity < total) return 0;

    out[0] = VP_UDPTUNNEL_MAGIC_0;
    out[1] = VP_UDPTUNNEL_V2_MAGIC_1;
    out[2] = VP_UDPTUNNEL_V2_VERSION;
    out[3] = 0;
    write_be16(out + 4, flow->flow_id);
    write_be16(out + 6, src_port);
    write_be16(out + 8, dst_port);
    for (int i = 0; i < 6; i++) {
        out[10 + i] = (uint8_t)((seq >> (8 * (5 - i))) & 0xFF);
    }

    uint8_t tag[VP_UDPTUNNEL_HMAC_LEN];
    if (!v2_tag(flow->send_token, out, payload, payload_len, tag)) return 0;
    memcpy(out + VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN, tag, VP_UDPTUNNEL_HMAC_LEN);
    if (payload_len > 0) {
        memcpy(out + VP_UDPTUNNEL_V2_HEADER_LEN, payload, payload_len);
    }
    return total;
}

int VpTunnelV2_parse(const VpTunnelFlowV2 *flow,
                     const uint8_t *data, size_t len,
                     uint64_t *out_seq,
                     uint16_t *out_src_port, uint16_t *out_dst_port,
                     const uint8_t **out_payload, size_t *out_payload_len) {
    if (len < VP_UDPTUNNEL_V2_HEADER_LEN || len > (size_t)INT_MAX) return 0;
    if (data[0] != VP_UDPTUNNEL_MAGIC_0 || data[1] != VP_UDPTUNNEL_V2_MAGIC_1 ||
        data[2] != VP_UDPTUNNEL_V2_VERSION || data[3] != 0) return 0;
    if (read_be16(data + 4) != flow->flow_id) return 0;

    uint64_t seq = 0;
    for (int i = 0; i < 6; i++) {
        seq = (seq << 8) | data[10 + i];
    }
    if (seq == 0) return 0;

    const uint8_t *payload = data + VP_UDPTUNNEL_V2_HEADER_LEN;
    size_t payload_len = len - VP_UDPTUNNEL_V2_HEADER_LEN;
    uint8_t expected[VP_UDPTUNNEL_HMAC_LEN];
    if (!v2_tag(flow->recv_token, data, payload, payload_len, expected)) return 0;

    /* 固定時間比對 */
    unsigned diff = 0;
    for (size_t i = 0; i < VP_UDPTUNNEL_HMAC_LEN; i++) {
        diff |= (unsigned)(expected[i] ^ data[VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN + i]);
    }
    if (diff != 0) return 0;

    if (out_seq) *out_seq = seq;
    if (out_src_port) *out_src_port = read_be16(data + 6);
    if (out_dst_port) *out_dst_port = read_be16(data + 8);
    if (out_payload) *out_payload = payload;
    if (out_payload_len) *out_payload_len = payload_len;
    return 1;
}

int VpTunnelReplay_accept(VpTunnelReplayWindow *window, uint64_t seq) {
    if (seq == 0) return 0;

    if (seq > window->max_seq) {
        /* bits 以 seq % 2048 當環狀索引：往前推時把跳過的位置清掉（那裡還留著 2048 之前的紀錄） */
        if (seq - window->max_seq >= VP_UDPTUNNEL_REPLAY_WINDOW) {
            memset(window->bits, 0, sizeof(window->bits));
        }
        else {
            for (uint64_t s = window->max_seq + 1; s < seq; s++) {
                window->bits[(s % VP_UDPTUNNEL_REPLAY_WINDOW) / 64u] &= ~(1ull << (s % 64u));
            }
        }
        window->max_seq = seq;
    }
    else {
        if (window->max_seq - seq >= VP_UDPTUNNEL_REPLAY_WINDOW) return 0;
        if (window->bits[(seq % VP_UDPTUNNEL_REPLAY_WINDOW) / 64u] & (1ull << (seq % 64u))) return 0;
    }

    window->bits[(seq % VP_UDPTUNNEL_REPLAY_WINDOW) / 64u] |= 1ull << (seq % 64u);
    return 1;
}

void VpTunnelEndpoint_initV1(VpTunnelEndpoint *ep, uint16_t flow_id,
                             const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN]) {
    memset(ep, 0, sizeof(*ep));
    ep->proto = 1;
    ep->v1.flow_id = flow_id;
    memcpy(ep->v1.token, token, VP_UDPTUNNEL_TOKEN_LEN);
}

void VpTunnelEndpoint_initV2(VpTunnelEndpoint *ep, uint16_t flow_id,
                             const uint8_t send_token[VP_UDPTUNNEL_TOKEN_LEN],
                             const uint8_t recv_token[VP_UDPTUNNEL_TOKEN_LEN]) {
    memset(ep, 0, sizeof(*ep));
    ep->proto = 2;
    ep->v2.flow_id = flow_id;
    memcpy(ep->v2.send_token, send_token, VP_UDPTUNNEL_TOKEN_LEN);
    memcpy(ep->v2.recv_token, recv_token, VP_UDPTUNNEL_TOKEN_LEN);
}

size_t VpTunnelEndpoint_encode(VpTunnelEndpoint *ep,
                               uint16_t src_port, uint16_t dst_port,
                               const uint8_t *payload, size_t payload_len,
                               uint8_t *out, size_t out_capacity) {
    if (ep->proto == 1) {
        return VpTunnel_encode(&ep->v1, src_port, dst_port, payload, payload_len,
                               out, out_capacity);
    }
    if (ep->proto != 2) return 0;
    size_t total = VpTunnelV2_encode(&ep->v2, ep->last_seq + 1, src_port, dst_port,
                                     payload, payload_len, out, out_capacity);
    if (total > 0) ep->last_seq++;
    return total;
}

VpTunnelRxResult VpTunnelEndpoint_parse(VpTunnelEndpoint *ep,
                                        const uint8_t *data, size_t len,
                                        uint16_t *out_src_port, uint16_t *out_dst_port,
                                        const uint8_t **out_payload, size_t *out_payload_len) {
    int packet_proto = 0;
    if (len >= 2 && data[0] == VP_UDPTUNNEL_MAGIC_0) {
        if (data[1] == VP_UDPTUNNEL_MAGIC_1) packet_proto = 1;
        else if (data[1] == VP_UDPTUNNEL_V2_MAGIC_1) packet_proto = 2;
    }
    if (packet_proto == 0) return VP_TUNNEL_RX_NOT_TUNNEL;
    if (packet_proto != ep->proto) return VP_TUNNEL_RX_WRONG_PROTO;

    if (packet_proto == 1) {
        return VpTunnel_parse(&ep->v1, data, len, out_src_port, out_dst_port,
                              out_payload, out_payload_len)
                   ? VP_TUNNEL_RX_OK : VP_TUNNEL_RX_INVALID;
    }

    uint64_t seq;
    uint16_t src_port, dst_port;
    const uint8_t *payload;
    size_t payload_len;
    if (!VpTunnelV2_parse(&ep->v2, data, len, &seq, &src_port, &dst_port,
                          &payload, &payload_len)) {
        return VP_TUNNEL_RX_INVALID;
    }
    if (!VpTunnelReplay_accept(&ep->replay, seq)) return VP_TUNNEL_RX_REPLAY;

    if (out_src_port) *out_src_port = src_port;
    if (out_dst_port) *out_dst_port = dst_port;
    if (out_payload) *out_payload = payload;
    if (out_payload_len) *out_payload_len = payload_len;
    return VP_TUNNEL_RX_OK;
}

static int hex_nibble(char c, uint8_t *v) {
    if (c >= '0' && c <= '9') { *v = (uint8_t)(c - '0'); return 1; }
    if (c >= 'a' && c <= 'f') { *v = (uint8_t)(c - 'a' + 10); return 1; }
    if (c >= 'A' && c <= 'F') { *v = (uint8_t)(c - 'A' + 10); return 1; }
    return 0;
}

int VpTunnel_hex_to_token(const char *hex, uint8_t out[VP_UDPTUNNEL_TOKEN_LEN]) {
    if (!hex || strlen(hex) != VP_UDPTUNNEL_TOKEN_LEN * 2) return 0;
    for (size_t i = 0; i < VP_UDPTUNNEL_TOKEN_LEN; i++) {
        uint8_t hi, lo;
        if (!hex_nibble(hex[2 * i], &hi) || !hex_nibble(hex[2 * i + 1], &lo)) {
            return 0;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

void VpTunnel_token_to_hex(const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN],
                           char out[VP_UDPTUNNEL_TOKEN_LEN * 2 + 1]) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < VP_UDPTUNNEL_TOKEN_LEN; i++) {
        out[2 * i]     = H[(token[i] >> 4) & 0x0F];
        out[2 * i + 1] = H[token[i] & 0x0F];
    }
    out[VP_UDPTUNNEL_TOKEN_LEN * 2] = '\0';
}
