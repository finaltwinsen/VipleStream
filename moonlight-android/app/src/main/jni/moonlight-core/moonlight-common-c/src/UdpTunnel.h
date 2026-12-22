/*
 * UdpTunnel.h — VipleStream relay UDP tunnel wire format (client side).
 *
 * Mirror of Sunshine/src/udp_tunnel.h. See that file for the motivation
 * and the full wire-format description. This C header exists so that
 * both moonlight-qt and moonlight-android can share the header
 * encode/decode and HMAC helpers without pulling in Sunshine's C++
 * implementation.
 *
 * Wire format (24-byte header + payload):
 *
 *   offset 0 : magic 'V' 'P'
 *   offset 2 : flow_id   (uint16 BE, relay-assigned)
 *   offset 4 : src_port  (uint16 BE)
 *   offset 6 : dst_port  (uint16 BE)
 *   offset 8 : HMAC-SHA256(token, header[0..7] || payload)[:16]
 *   offset 24: payload (RTP / ENet / ping / whatever)
 *
 * §RELAY-UDP-V2（32-byte header）——兩端都在 register 宣告 "udp-side-token-v2" 時 relay 才配置：
 *
 *   offset 0 : magic 'V' 'Q'
 *   offset 2 : version   = 0x02
 *   offset 3 : reserved  = 0（非 0 就丟）
 *   offset 4 : flow_id   (uint16 BE)
 *   offset 6 : src_port  (uint16 BE)
 *   offset 8 : dst_port  (uint16 BE)
 *   offset 10: seq       (uint48 BE；每一端每條 flow 從 1 起，0 不合法)
 *   offset 16: HMAC-SHA256(key, header[0..15] || payload)[:16]
 *   offset 32: payload
 *
 * 送出用自己的 send_token、接收用 recv_token；relay 換手時只重算 tag，seq 不變。
 * 一條 flow 的版本在配置時就固定，v1 flow 只收 'VP'、v2 flow 只收 'VQ'。
 */
#ifndef VIPLESTREAM_UDPTUNNEL_H
#define VIPLESTREAM_UDPTUNNEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VP_UDPTUNNEL_MAGIC_0   'V'
#define VP_UDPTUNNEL_MAGIC_1   'P'
#define VP_UDPTUNNEL_HEADER_LEN  24u
#define VP_UDPTUNNEL_HMAC_LEN    16u
#define VP_UDPTUNNEL_TOKEN_LEN   16u

typedef enum {
    VP_TUNNEL_MODE_AUTO         = 0,
    VP_TUNNEL_MODE_DIRECT_ONLY  = 1,
    VP_TUNNEL_MODE_UDP_TUNNEL   = 2,
    VP_TUNNEL_MODE_WS_TUNNEL    = 3
} VpTunnelMode;

typedef enum {
    VP_CARRIER_NONE      = 0,
    VP_CARRIER_DIRECT    = 1,
    VP_CARRIER_UDP_RELAY = 2,
    VP_CARRIER_WS_RELAY  = 3
} VpCarrier;

typedef struct VpTunnelFlow {
    uint16_t flow_id;                              /* 1..65535, 0 == invalid */
    uint8_t  token[VP_UDPTUNNEL_TOKEN_LEN];        /* shared HMAC key */
} VpTunnelFlow;

/* ---- §RELAY-UDP-V2 ---- */

/* register 訊息 "caps" 陣列裡的能力字串 */
#define VP_UDPTUNNEL_CAP_V2               "udp-side-token-v2"
#define VP_UDPTUNNEL_V2_MAGIC_1           'Q'
#define VP_UDPTUNNEL_V2_VERSION           0x02u
#define VP_UDPTUNNEL_V2_HEADER_LEN        32u
#define VP_UDPTUNNEL_V2_SIGNED_HEADER_LEN 16u   /* tag 之前、納入 HMAC 的標頭長度 */
#define VP_UDPTUNNEL_V2_SEQ_MAX           0xFFFFFFFFFFFFull
#define VP_UDPTUNNEL_REPLAY_WINDOW        2048u /* 重放視窗的序號數（bit） */

typedef struct VpTunnelFlowV2 {
    uint16_t flow_id;                              /* 1..65535, 0 == invalid */
    uint8_t  send_token[VP_UDPTUNNEL_TOKEN_LEN];   /* 這一端 → relay */
    uint8_t  recv_token[VP_UDPTUNNEL_TOKEN_LEN];   /* relay → 這一端 */
} VpTunnelFlowV2;

/* 滑動視窗：收過 (max_seq - 2048, max_seq] 裡的哪些序號。全部清 0 就是初始狀態。 */
typedef struct VpTunnelReplayWindow {
    uint64_t max_seq;                              /* 0 == 還沒收過 */
    uint64_t bits[VP_UDPTUNNEL_REPLAY_WINDOW / 64u];
} VpTunnelReplayWindow;

typedef enum {
    VP_TUNNEL_RX_OK          = 0,
    VP_TUNNEL_RX_NOT_TUNNEL  = 1,  /* 不是隧道封包（例如 WS 上的 JSON 文字訊框） */
    VP_TUNNEL_RX_WRONG_PROTO = 2,  /* 是隧道封包，但版本與這條 flow 不符 */
    VP_TUNNEL_RX_INVALID     = 3,  /* 長度、標頭、flow_id 或 HMAC 不對 */
    VP_TUNNEL_RX_REPLAY      = 4   /* HMAC 正確，但序號重複或已經落在視窗之外 */
} VpTunnelRxResult;

/*
 * 一條 flow 在這一端的完整狀態（版本、金鑰、送出序號、接收視窗）。
 * 沒有內部鎖：多執行緒共用時由呼叫端上鎖。
 */
typedef struct VpTunnelEndpoint {
    int                  proto;     /* 1 或 2；0 == 還沒初始化 */
    VpTunnelFlow         v1;
    VpTunnelFlowV2       v2;
    uint64_t             last_seq;  /* 最後一個用掉的送出序號（v2） */
    VpTunnelReplayWindow replay;    /* v2 */
} VpTunnelEndpoint;

/* Compute HMAC-SHA256(token, data[:len])[:16] into out. Thread-safe. */
void VpTunnel_hmac16(const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN],
                     const uint8_t *data, size_t len,
                     uint8_t out[VP_UDPTUNNEL_HMAC_LEN]);

/*
 * Fill `out` (caller-provided, at least VP_UDPTUNNEL_HEADER_LEN + payload_len
 * bytes) with one complete tunnel packet. Returns the number of bytes
 * written (always VP_UDPTUNNEL_HEADER_LEN + payload_len).
 */
size_t VpTunnel_encode(const VpTunnelFlow *flow,
                       uint16_t src_port, uint16_t dst_port,
                       const uint8_t *payload, size_t payload_len,
                       uint8_t *out, size_t out_capacity);

/*
 * Validate an inbound tunnel packet. On success fills the out pointers
 * (payload aliases `data`, caller owns the underlying buffer) and
 * returns 1. On any failure (bad magic, bad flow, bad HMAC) returns 0.
 */
int VpTunnel_parse(const VpTunnelFlow *flow,
                   const uint8_t *data, size_t len,
                   uint16_t *out_src_port, uint16_t *out_dst_port,
                   const uint8_t **out_payload, size_t *out_payload_len);

/*
 * §RELAY-UDP-V2：編一個 v2 封包（tag 用 send_token）。seq 要在 1..VP_UDPTUNNEL_V2_SEQ_MAX。
 * 回傳寫入的位元組數（VP_UDPTUNNEL_V2_HEADER_LEN + payload_len），失敗回 0。
 */
size_t VpTunnelV2_encode(const VpTunnelFlowV2 *flow, uint64_t seq,
                         uint16_t src_port, uint16_t dst_port,
                         const uint8_t *payload, size_t payload_len,
                         uint8_t *out, size_t out_capacity);

/*
 * §RELAY-UDP-V2：驗一個 v2 封包（tag 用 recv_token，固定時間比對）。成功回 1，out_payload 指進 `data`。
 * 這裡不查重放；呼叫端驗過之後再拿 out_seq 去問 VpTunnelReplay_accept。
 */
int VpTunnelV2_parse(const VpTunnelFlowV2 *flow,
                     const uint8_t *data, size_t len,
                     uint64_t *out_seq,
                     uint16_t *out_src_port, uint16_t *out_dst_port,
                     const uint8_t **out_payload, size_t *out_payload_len);

/*
 * 序號沒收過、也還在視窗內就記下並回 1；重複、太舊或 0 回 0（視窗不變）。
 * 只能拿 HMAC 驗過的序號來問，否則偽造的大序號會把視窗推走。
 */
int VpTunnelReplay_accept(VpTunnelReplayWindow *window, uint64_t seq);

/* 依版本初始化一條 flow（序號與視窗歸零）。 */
void VpTunnelEndpoint_initV1(VpTunnelEndpoint *ep, uint16_t flow_id,
                             const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN]);
void VpTunnelEndpoint_initV2(VpTunnelEndpoint *ep, uint16_t flow_id,
                             const uint8_t send_token[VP_UDPTUNNEL_TOKEN_LEN],
                             const uint8_t recv_token[VP_UDPTUNNEL_TOKEN_LEN]);

/* 依 flow 的版本編一個封包；v2 自動取下一個序號。失敗回 0（不耗用序號）。 */
size_t VpTunnelEndpoint_encode(VpTunnelEndpoint *ep,
                               uint16_t src_port, uint16_t dst_port,
                               const uint8_t *payload, size_t payload_len,
                               uint8_t *out, size_t out_capacity);

/* 依 flow 的版本驗一個封包；v2 含重放視窗。只有 VP_TUNNEL_RX_OK 時才填 out 參數。 */
VpTunnelRxResult VpTunnelEndpoint_parse(VpTunnelEndpoint *ep,
                                        const uint8_t *data, size_t len,
                                        uint16_t *out_src_port, uint16_t *out_dst_port,
                                        const uint8_t **out_payload, size_t *out_payload_len);

/*
 * Parse a 32-hex-char token string into a 16-byte raw token.
 * Returns 1 on success, 0 on any invalid input (length or non-hex char).
 */
int VpTunnel_hex_to_token(const char *hex,
                          uint8_t out[VP_UDPTUNNEL_TOKEN_LEN]);

/*
 * Hex-encode a 16-byte token into `out` (33 bytes including NUL).
 */
void VpTunnel_token_to_hex(const uint8_t token[VP_UDPTUNNEL_TOKEN_LEN],
                           char out[VP_UDPTUNNEL_TOKEN_LEN * 2 + 1]);

#ifdef __cplusplus
}
#endif

#endif /* VIPLESTREAM_UDPTUNNEL_H */
