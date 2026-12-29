#pragma once

#ifdef VIPLE_MPQUIC

#include "Platform.h"
#include "PlatformSockets.h"
#include "PlatformNetIf.h"

#ifdef __cplusplus
extern "C" {
#endif

// ── Flow type tags for datagram framing ──────────────────────
// Each QUIC datagram carries a 4-byte header: [flow_type:1][reserved:1][seq:2]
// so the receiver can demux to the right stream handler.
#define QUIC_FLOW_VIDEO   0x01
#define QUIC_FLOW_AUDIO   0x02
#define QUIC_FLOW_CONTROL 0x03
#define QUIC_FLOW_INPUT   0x04  // §Q-INPUT-QUIC-FALLBACK: failover 時鍵鼠走 QUIC datagram
#define QUIC_FLOW_PUNCH   0x05  // §Q-PUNCH: 打洞交換（QuicPunch.h 的 QUIC_PUNCH_FLOW_TYPE，兩邊同一個值）
#define QUIC_FLOW_COUNT   6     // 0=default, 1-5=per flow（5 是打洞，callback 攔下不進 jitter buffer）

// ── Scheduler strategies ─────────────────────────────────────
#define QUIC_SCHED_AUTO       0  // Per-flow default (ECF video, redundant audio, min-RTT control)
#define QUIC_SCHED_MIN_RTT    1  // Always pick the lowest-RTT subflow
#define QUIC_SCHED_AGGREGATE  2  // Round-robin across all active subflows
#define QUIC_SCHED_REDUNDANT  3  // Duplicate on every subflow
#define QUIC_SCHED_ECF        4  // Earliest Completion First

// ── Congestion control algorithms ───────────────────────────
#define QUIC_CC_NEWRENO  0
#define QUIC_CC_BBR      1  // Bandwidth-based, preferred for low-latency streaming
#define QUIC_CC_CUBIC    2

// ── Subflow stats ────────────────────────────────────────────
#define QUIC_MAX_SUBFLOWS 8

typedef struct _QUIC_SUBFLOW_STATS {
    int interfaceIndex;
    char interfaceName[LC_NETIF_MAX_NAME];
    int interfaceType;
    float rttMs;
    float throughputMbps;
    float lossPercent;
    float reorderPercent;
    bool active;
} QUIC_SUBFLOW_STATS, *PQUIC_SUBFLOW_STATS;

// ── Connection parameters ────────────────────────────────────
typedef struct _QUIC_CONNECT_PARAMS {
    struct sockaddr_storage remoteAddr;
    SOCKADDR_LEN remoteAddrLen;

    // SNI for TLS 1.3 handshake (typically server UUID)
    const char* sni;

    // Port the QUIC server is listening on (negotiated via RTSP SDP)
    unsigned short quicPort;

    // TLS session ticket for 0-RTT resumption (NULL if none)
    const unsigned char* sessionTicket;
    int sessionTicketLen;

    // X.509 cert/key paths for mutual TLS (server uses these)
    const char* certPath;
    const char* keyPath;

    // §REVIEW-1213 H4：host 在已配對的 /launch、/resume 回應裡給的 QUIC 憑證指紋（葉憑證 DER 的 SHA-256，
    // 64 個十六進位字元）。NULL 或空字串＝host 沒給（舊 host），放行並記 log；有給就一定要對上，見 QuicCertPin.h
    const char* peerCertSha256Hex;
} QUIC_CONNECT_PARAMS, *PQUIC_CONNECT_PARAMS;

// ── Datagram frame header ────────────────────────────────────
// Prepended to every QUIC DATAGRAM frame payload.
// Total overhead: 4 bytes (vs. 24-byte relay tunnel header).
#pragma pack(push, 1)
typedef struct _QUIC_DGRAM_HEADER {
    unsigned char flowType;
    unsigned char reserved;
    unsigned short seq;       // big-endian sequence number (per-flow)
} QUIC_DGRAM_HEADER, *PQUIC_DGRAM_HEADER;
#pragma pack(pop)

#define QUIC_DGRAM_HEADER_SIZE 4

// ── Receive callback ─────────────────────────────────────────
// Called on the QUIC receive thread when a datagram or stream
// data arrives. `flowType` is one of QUIC_FLOW_*.
typedef void (*QuicRecvCallback)(unsigned char flowType,
                                 const unsigned char* data, int dataLen,
                                 void* context);

// ── Failover callback ────────────────────────────────────────
// Called when a subflow changes state (active ↔ inactive).
// `reactivated` is true when a dead path comes back alive.
typedef void (*QuicFailoverCallback)(int subflowId, int interfaceIndex,
                                     bool reactivated, void* context);

// ── Lifecycle ────────────────────────────────────────────────

// Initialize the QUIC transport subsystem (call once at startup).
// Returns 0 on success, -1 on failure.
int quicTransportInit(void);

// Tear down the subsystem (call once at shutdown).
void quicTransportCleanup(void);

// ── Client connection ────────────────────────────────────────

// Establish a QUIC connection to the server.
// Returns 0 on success, -1 on failure.
int quicConnect(const QUIC_CONNECT_PARAMS* params);

// Gracefully close the QUIC connection.
void quicDisconnect(void);

// True if a QUIC connection is established and at least one
// subflow is active.
bool quicIsConnected(void);

// Block up to `timeoutMs` waiting for the connection to reach
// picoquic_state_ready (i.e. TLS handshake complete, AEAD contexts
// installed).  Polls every 10 ms.  Returns 0 if ready, -1 on timeout,
// -2 if the connection does not exist.
//
// §Q-REVIEW-P2 (v1.5.25+1, dev/cli-quic-linux): added because
// quicAddSubflow's picoquic_probe_new_path used to fire before the
// initial path's crypto context existed.  picoquic queued the probe
// packet anyway, and the QuicIO thread crashed inside
// picoquic_aead_get_checksum_length (NULL `algo` pointer in the
// non-installed AEAD context) the moment it tried to prepare and
// protect the probe.  Gating quicAddSubflow on this readiness
// check eliminates the segfault.
int quicWaitReady(unsigned int timeoutMs);

// §REVIEW-1213 H4：這次 quicConnect 是不是因為 server 憑證指紋對不上（或有指紋卻沒有驗到）而失敗。
// 是的話呼叫端不可退回 UDP，整個連線要失敗（使用者 12-13 決定：有指紋就一定要對上）。
// 下一次 quicTransportInit() 清掉。
bool quicPeerCertRejected(void);

// §Q-SESSION-TOKEN（R020）：RTSP DESCRIBE 解析到 server 給的 nonce 時設定（NULL＝這台 server 沒給，舊 server）。
// performRtspHandshake 開頭先清成 NULL。
void quicSessionProofSetNonce(const unsigned char* nonce /* QUIC_SESSION_NONCE_LEN bytes 或 NULL */);
// §Q-SESSION-TOKEN v2：同時設定 server 有沒有廣告 x-viple-quic-proof-v2:1（1＝會把 TLS 憑證指紋納入證明）。
void quicSessionProofSetOffer(const unsigned char* nonce /* QUIC_SESSION_NONCE_LEN bytes 或 NULL */, int certBound);
// SdpGenerator 組 ANNOUNCE 時呼叫（只在這場要走 QUIC 時）：server 有給 nonce 就回傳 true 並記下「已宣告」，
// 呼叫端據此加上 a=x-viple-quic-proof:<版本>；之後 quicConnect 才會在連上時送出證明。
bool quicSessionProofAnnounce(void);
// ANNOUNCE 要填的值："1"＝v1、或看到 server 的 v2 能力時 "2"
const char* quicSessionProofAnnounceValue(void);

// ── Server listener ──────────────────────────────────────────
// (Used by Sunshine server — not called from moonlight-common-c
// client code, but declared here for API completeness.)

int quicServerStart(unsigned short port, const char* certPath,
                    const char* keyPath);
void quicServerStop(void);

// ── Subflow management ───────────────────────────────────────

// Add a new subflow bound to the given local interface.
// interfaceName / interfaceType are stored for overlay display.
// Returns subflow ID (>= 0) on success, -1 on failure.
int quicAddSubflow(int interfaceIndex,
                   const char* interfaceName,
                   int interfaceType,
                   const struct sockaddr_storage* localAddr,
                   SOCKADDR_LEN addrLen);

// Same as quicAddSubflow but with an optional peer-address override.
// When peerOverride is non-NULL, the routing reachability probe and the
// picoquic_probe_new_path call both use this addr instead of the global
// peerAddr cached in quicConnect.  This lets a single QUIC cnx span
// multiple server endpoints — e.g. path 0 = server LAN IP via the LAN
// NIC, path 1 = server Tailscale IP via the Tailscale tunnel, path 2 =
// server WAN IP via cellular.  picoquic routes both paths to the same
// cnx by connection ID, regardless of peer addr.
int quicAddSubflowEx(int interfaceIndex,
                     const char* interfaceName,
                     int interfaceType,
                     const struct sockaddr_storage* localAddr,
                     SOCKADDR_LEN localAddrLen,
                     const struct sockaddr_storage* peerOverride,
                     SOCKADDR_LEN peerOverrideLen);

// §CELL-BIND：同 quicAddSubflowEx，另外把 socket 綁到指定 Network（Android）並標記計量；
// netHandle=0／metered=false 時與 quicAddSubflowEx 完全相同（桌面端走這條的 0／false）。
int quicAddSubflowEx2(int interfaceIndex,
                      const char* interfaceName,
                      int interfaceType,
                      const struct sockaddr_storage* localAddr,
                      SOCKADDR_LEN localAddrLen,
                      const struct sockaddr_storage* peerOverride,
                      SOCKADDR_LEN peerOverrideLen,
                      uint64_t netHandle,
                      bool metered);

// Remove a subflow by ID. Returns 0 on success, -1 if not found.
int quicRemoveSubflow(int subflowId);

// §MP-ADV: 儲存伺服器的所有 alt peer 位址（供未來動態路徑管理用）。
// Connection.c Phase B 透過 quicAddSubflowEx 的 peerOverride 直接傳入，
// 這裡的儲存是為了 quicRecheckPaths 將來需要時可用。
// §HOTSPOT-FLAT：場次中途加一個 alt peer（已經有、或滿了就不動）。回傳 true＝新加的
bool quicAddAltPeer(const struct sockaddr_storage* addr, SOCKADDR_LEN addrLen);

void quicSetAltPeers(const struct sockaddr_storage* addrs,
                     const SOCKADDR_LEN* addrLens,
                     int count);

// §MP-ONLINK：回傳和本機位址（localAddr/prefixLen）同子網路的 server 位址：
// QUIC_ONLINK_PRIMARY（主 peer 同子網路）、alt peer 索引（>=0），
// 都沒有或 prefixLen 未知（<=0）時回 -1。必須在 quicSetAltPeers 之後呼叫。
// 同子網路的 peer 是這張網卡唯一對稱的對象（例：Steam Frame 無線適配器
// 的專用鏈路），此時不該再拿其他位址去配這張網卡。
#define QUIC_ONLINK_PRIMARY (-2)
int quicOnLinkAltPeerIndex(const struct sockaddr_storage* localAddr, int prefixLen);

// 取得第 idx 個 alt peer（供 Phase B 與 quicRecheckPaths 配對用）；越界回 NULL。
const struct sockaddr_storage* quicGetAltPeer(int idx, SOCKADDR_LEN* lenOut);

// Set the scheduling strategy for a specific flow type,
// or for all flows if flowType == 0.
int quicSetScheduler(unsigned char flowType, int strategy);

// §Q-DUP：設定 dup 模式（MPQUIC 內每條可用路徑各送一份）。在 quicTransportInit()
// 之後、quicConnect() 之前呼叫（Connection.c 照 StreamConfig.quicDup 設定，每場）。
// 開啟時第二條以後不再設 standby、不進 failover 狀態；關閉時行為與以往相同。
void quicSetDupMode(int on);

// §Q-DUP-INPUT：輸入複製模式開關，語意同 quicSetDupMode（每場在 quicConnect 前呼叫）。
// 開啟時輸入類訊息除了 ENet 也用 QUIC datagram 在每條可用路徑各送一份（同一份已加密 bytes、
// 同一個加密 seq，host 以 seq 去重只執行一次）；dupMode 沒開時自動當作關閉。
// 關閉（0）時行為與以往逐項相同（ENet 送失敗才走既有的 QUIC fallback）
void quicSetDupInputMode(int on);

// §Q-DUP-INPUT：目前輸入複製是否開啟（ControlStream 判斷要不要多送一份）
bool quicDupInputEnabled(void);

// §Q-PUNCH：打洞模式開關，語意同 quicSetDupMode（每場在 quicConnect 前呼叫）。
// 開啟時某張網卡所有位址都建不成路徑、主連線還通，會在復原執行緒經主連線打洞加路；
// 關閉（0，預設）時行為與以往逐項相同。不要求 dupMode。
void quicSetPunchMode(int on);

// §Q-PUNCH：開場（Connection.c Phase B）某張網卡所有位址都試過且沒建成一條時呼叫，只記錄不等待；
// 真正的打洞在復原執行緒做，開場時間不會因此變長。punchMode 沒開或本地位址不是 IPv4 時直接略過。
void quicNotePunchInterface(int interfaceIndex,
                            const char* interfaceName,
                            int interfaceType,
                            const struct sockaddr_storage* localAddr,
                            SOCKADDR_LEN addrLen,
                            uint64_t netHandle,
                            bool metered);

// §CELL-CAP：計量路徑每場位元組上限（收＋送，照 picoquic 的逐路徑 bytes_sent+bytes_received）。
// 在 quicTransportInit() 之後、quicConnect() 之前呼叫（Connection.c 照 StreamConfig.quicMeteredCapBytes，
// 每場）。0＝不限（預設，行為不變）。
void quicSetCellCapBytes(uint64_t capBytes);

// §Q-MISSED-ALT：開場的額外路徑都試過了；之後復原執行緒才重試探測逾時的位址。
void quicSubflowSetupDone(void);

// Set the congestion control algorithm. Must be called before
// quicConnect() or quicServerStart(). Default is QUIC_CC_BBR.
void quicSetCongestionAlgo(int algo);

// ── Datagram I/O ─────────────────────────────────────────────

// Send an unreliable datagram tagged with the given flow type.
// The QUIC_DGRAM_HEADER is prepended automatically.
// Returns 0 on success, -1 on failure.
int quicSendDatagram(unsigned char flowType,
                     const unsigned char* data, int dataLen);

// §Q-DUP-INPUT：同一份 datagram（同一個外層 seq、同樣的 bytes）在每條合格路徑
// （已驗證、未 demoted、未 backup、cwin≠0，與 host 端 §Q-DUP 複製集同一條規則）
// 各用 picoquic 的 per-path 佇列排一份。回傳實際排進去的副本數（>=1），
// 一份都排不進去回 -1；沒有合格路徑時退回連線層佇列排一份。
// 只取 picoquicMutex 一次、不做網路 I/O、不睡覺；呼叫端不可同時持有 enetMutex（鎖序見 ControlStream.c）
int quicSendDatagramAllPaths(unsigned char flowType,
                             const unsigned char* data, int dataLen);

// Register a callback for incoming datagrams (all flow types).
// Called on the QUIC I/O thread; must be non-blocking.
// 後向相容：設定所有 flow type 的 callback。新程式碼應用
// quicSetRecvCallbackForFlow 按 flow type 各別註冊。
void quicSetRecvCallback(QuicRecvCallback callback, void* context);

// Register a callback for a specific flow type (QUIC_FLOW_VIDEO,
// QUIC_FLOW_AUDIO, or QUIC_FLOW_CONTROL).  Each flow type has its
// own callback slot; datagrams are dispatched by flowType header.
void quicSetRecvCallbackForFlow(unsigned char flowType,
                                QuicRecvCallback callback, void* context);

// Register a callback for path failover events.
void quicSetFailoverCallback(QuicFailoverCallback callback, void* context);

// ── Reliable stream I/O (for control channel) ────────────────

// Send data on the reliable control stream (QUIC stream #0).
// Returns 0 on success, -1 on failure.
int quicSendStream(const unsigned char* data, int dataLen);

// ── Monitoring ───────────────────────────────────────────────

// Fill `out` with stats for up to `maxCount` subflows.
// Returns the number of active subflows, or -1 on error.
int quicGetSubflowStats(PQUIC_SUBFLOW_STATS out, int maxCount);

// §LOGFIX-1215 LD-038：這條 QUIC 連線到目前為止收到的音訊 datagram 數（資料與 FEC 都算）。
// ControlStream 拿來跟 server 音訊心跳（0x5512）的「已離開佇列」比對。
uint64_t quicGetAudioDgramsReceived(void);

// Return the number of currently active subflows.
int quicGetActiveSubflowCount(void);

// §Q-RTT-PICK：目前正在用、而且有在收資料的路徑裡 RTT 最小的那一條（給控制連線挑路用）。
// 沒有可用的回 false。localOut 的位址可能是未指定（path 0 沒綁定時）。
bool quicGetFastestPath(struct sockaddr_storage* localOut, struct sockaddr_storage* peerOut, float* rttMsOut);

// §OVL-RXLOSS（12-03）：影像下行的遺失率，從 jitter buffer 的計數推算（兩次呼叫之間的差）。
// rawPct＝網路上掉的（FEC 重建回來的＋最後仍被跳過的）；residualPct＝FEC 之後仍遺失的。
// 回傳這段期間的影像封包數（0＝沒有樣本，兩個輸出不動）。只給一個呼叫端（統計浮層）用。
int quicGetVideoRxLoss(float* rawPct, float* residualPct);

// ── Video ring buffer diagnostics ────────────────────────────
// Called by IO thread's §K.10 diagnostic to report ring depth/drops.
void quicVideoGetRingStats(int* depth, int* capacity, uint64_t* drops);

// ── Failover status ─────────────────────────────────────────

// §Q-MP-FAILBACK: 查詢是否正在進行 failover。
// ControlStream 用此判斷是否要延遲 connectionTerminated。
// Returns 1 if a failover is in progress (primary dead, standby active).
int quicIsFailoverActive(void);

// §Q-DUP：兩條路各送一份時，慢的那份通常晚多少（近窗 p95，微秒）。沒有同時送、或兩秒內沒有量到＝0。
uint32_t quicGetDupLagUs(void);

// Fix M v1.5.194: 查詢 primary path（slot 0）是否確認有問題。
// Returns 1 if primary is deleted/inactive/has timeouts; 0 if healthy.
// Fix L bypass 用此做二次驗證：只在 primary 確認壞掉時才繞過 ENet。
int quicIsPrimaryPathUnhealthy(void);

// ── Session ticket (0-RTT) ───────────────────────────────────

// Set the ticket store file path. picoquic auto-loads existing tickets
// at quicConnect() and auto-saves new ones at disconnect. The same file
// can hold tickets for many SNIs (picoquic keys them internally).
// Must be called BEFORE quicConnect() to take effect.
// Pass NULL or empty string to disable 0-RTT (default).
void quicSetTicketStorePath(const char* path);

// Deprecated: picoquic now persists tickets to disk via the file set by
// quicSetTicketStorePath(); the application no longer needs to extract
// the ticket blob manually. Kept for ABI compatibility — returns 0.
int quicGetSessionTicket(unsigned char* buf, int bufLen);

#ifdef __cplusplus
}
#endif

#endif // VIPLE_MPQUIC
