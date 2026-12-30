#include "Limelight-internal.h"

#ifdef VIPLE_MPQUIC

#include "QuicTransport.h"
#include "VrMultiLink.h"  // §Q-STALL-DGRAM
#include "QuicFailoverPolicy.h"  // §REVIEW-1213 H25
#include "QuicLossPolicy.h"      // §Q-LOSS-ACKONLY
#include "QuicRttPick.h"         // §Q-RTT-PICK
#include "QuicDup.h"             // §Q-DUP
#include "QuicPunch.h"           // §Q-PUNCH
#if QUIC_FLOW_PUNCH != QUIC_PUNCH_FLOW_TYPE
#error "§Q-PUNCH flow type mismatch between QuicTransport.h and QuicPunch.h"
#endif
#include "AudioHeartbeat.h"      // §LOGFIX-1215 LD-038／LD-007
#include "QuicSessionProof.h"    // §Q-SESSION-TOKEN（R020）

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>

#include <picoquic.h>
#include <picoquic_internal.h>
#include <picoquic_utils.h>
#include "QuicAckOnlyWatch.h"    // §Q-LOSS-ACKONLY（要排在 picoquic 標頭後面）
#include <picosocks.h>
// Congestion algorithm pointers live in their own headers in picoquic.
#include <picoquic_bbr.h>
#include <picoquic_cubic.h>
#include <picoquic_newreno.h>
// §REVIEW-1213 H4：server 憑證指紋比對。用 picotls-openssl 的憑證驗證器＋override：指紋由我們判斷，
// CertificateVerify 的簽章仍由 picotls 用憑證公鑰驗（只比雜湊不驗簽章的話，拿公開憑證就能冒充）。
// 放在 picoquic 標頭之後：Windows 上 picotls.h 會 include "wincompat.h"，由 INCLUDEPATH 的 picoquic 那份提供。
#include "QuicCertPin.h"
#include <picotls.h>
#include <picotls/openssl.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#ifdef LC_WINDOWS
#include <icmpapi.h>
// iphlpapi.lib 已在 PlatformNetIf.c 連結
#endif

#ifdef __ANDROID__
// §CELL-BIND：android_setsocknetwork 把 socket 綁到指定 Network（API 23 起，libandroid 已連結）
#include <android/multinetwork.h>
#endif

// ── Internal constants ──────────────────────────────────────

#define PROBE_TIMEOUT_THRESHOLD  2     // consecutive stall checks → inactive
                                      // (2 × 500ms health check = 1s after first stall;
                                      //  first stall at stallThreshold ≥ 3s → failover
                                      //  triggers at ~4s, well before ENet 10s timeout)
#define HEALTH_CHECK_INTERVAL_US 500000 // 500ms between health checks
#define STATS_UPDATE_INTERVAL_US 100000 // 100ms between stats refresh
#define PATH_RECHECK_INTERVAL_US 30000000 // 30s between interface re-enumeration
#define MISSED_ALT_PROBE_MS      1000     // §Q-MISSED-ALT：重試時多等一點，VPN 閒置後第一個封包要先重新交握
#define MISSED_ALT_FAST_TRIES    3        // 前幾次跟著復原週期重試，之後放慢
#define MISSED_ALT_SLOW_US       60000000ULL
#define ICMP_PROBE_TIMEOUT_MS    200      // ICMP probe timeout for reachability check
#define PROBE_LOG_EVERY 20                // 一直探不到的網卡：每幾輪才寫一次 log
#define RECOVERY_POLL_INTERVAL_S 10       // §Q.path-recovery: seconds between recovery checks
#define RECOVERY_POLL_DUP_S 5             // §Q-DUP：每條路同時送時，斷掉的那條要快點補回來，這段時間沒有保護
#define RECOVERY_INITIAL_DELAY_DUP_S 10
#define RECOVERY_INITIAL_DELAY_S 30       // §Q.path-recovery: let Phase B finish before first check

// §Q-PATH-BUDGET：每條連線最多建幾條新路徑。picoquic 處理「MAX_PATH_ID 已被確認」時少跳過 frame type，
// 框裡的值等於 0x19（RETIRE_CONNECTION_ID 的 type）就會把 path 0 正在用的 CID 釋放掉，之後主路徑的 ACK 對方全部解不開，
// 影像停約 30 秒。值＝已刪除的路徑數＋initial_max_path_id，所以第 21 次刪除必中。我們的 picoquic 已修，但對端可能是
// 舊版、Android 連結的是較早的預編檔，所以 client 這裡把路徑數壓在碰不到的範圍。改 QUIC_INITIAL_MAX_PATH_ID 時
// quic_server.cpp 的同一個設定要一起改（兩端的值都跟著刪除數走）
#define QUIC_INITIAL_MAX_PATH_ID 4
#define QUIC_MAX_NEW_PATHS (0x19 - QUIC_INITIAL_MAX_PATH_ID - 1)

// §Q-DEAD-IF：反覆建不起來的網卡要退避。這條連線裡從沒收到過封包的：10、20、40、80、160 秒後各再試一次，之後停到
// 網卡或位址改變；曾經通過的：第一次馬上重建，之後 10、20、40、60 秒，不停用
#define DEAD_IF_RETRY_BASE_S  10
#define DEAD_IF_MAX_TRIES     5
#define DEAD_IF_LIVE_MAX_S    60
#define DEAD_IF_FORGET_S      300   // 隔這麼久才又斷一次，當成新的事件重新計數
#define QUIC_MAX_DEAD_IFS     16

// §Q-MP-STANDBY: 延遲路徑降級閾值。
// 如果新路徑的 ICMP RTT（Phase B 階段測得）超過 path 0 的 RTT 加
// 此閾值，path_available callback 不會把它升級為 available，而是
// 維持 backup 作為 failover 備用。這防止 server 的 multipath
// scheduler 把 video datagram 分到高延遲路徑上，造成 depacketizer
// 因延遲差異而組裝失敗。
// 值 10ms：LAN RTT ~1ms + 10ms = 11ms 閾值。Tailscale 同 LAN
// 通常 <5ms 能通過；跨 ISP 的 Tailscale relay 通常 >30ms 會被擋。
#define STANDBY_RTT_EXCESS_MS     10

// §Q-MP-DYN-STANDBY: 動態 RTT 監測閾值（毫秒）。
// 推導：jitter buffer timeout = QUIC_JITTER_MAX_WAIT_US（10ms）。
// 若跨路徑 RTT excess > timeout/3（~3ms），WiFi OWD 抖動就可能讓
// 部分封包突破 timeout 導致 timedOut → drop。
// v1.5.141 實測 WiFi RTT=5.0ms excess=4.3ms 未觸發 5ms 閾值；
// 降為 3ms 讓 LAN WiFi（典型 3-8ms RTT）更早進 standby。
// 回復閾值 = threshold / 2 = 1.5ms（50% 遲滯防止震盪）。
// （STANDBY_RTT_EXCESS_MS=10 留給初始 ICMP probe 的靜態判斷，
//   不動；DYN_STANDBY_RTT_EXCESS_MS 只用在 live QUIC RTT 動態監測）
#define DYN_STANDBY_RTT_EXCESS_MS  3

// §Q-PATH-RECOVERY-STANDBY: 恢復路徑的 standby 寬限期（秒）。
// 路徑恢復後，立即標為 standby 不讓 server 切影片過去。寬限期內
// DYN-STANDBY 不會 promote，讓 server 繼續用已穩定的路徑。
// 5 秒 ≈ picoquic slow-start 需要的 warm-up 時間。
#define RECOVERY_STANDBY_GRACE_S   5

// §Q-STANDBY-REGAIN 2026-07-02: 恢復路徑的自動回歸。
// 2026-07-01 事故：乙太網路瞬斷 → §Q-MP-EMERGENCY-PROMOTE 升 VPN →
// 乙太 2 秒後恢復，但被 §Q-PATH-RECOVERY-STANDBY 放進 standby 後再也
// 沒有機制升回——standby 路徑在 health check 第一關就 continue，
// §Q-INTERFACE-FAILBACK 又要求 !keepAsStandby——視訊在高 loss 的 VPN
// 上困 86 分鐘、ABR 被持續 loss 壓死在 ~11Mbps。
// 機制：standby 路徑健康駐留 REGAIN_HEALTH_S 後，若所有健康 available
// 路徑的介面 rank（ETHERNET < WIFI < VPN）都嚴格比它差，把它升回
// available、把 rank 較差者降回 standby。REGAIN_FLAP_WINDOW_S 內同介面
// 再死視為 flap，駐留時間指數退避（10→20→40→80s）。
#define REGAIN_HEALTH_S        10
#define REGAIN_FLAP_WINDOW_S   60
#define REGAIN_FLAP_MAX        3

// §Q-LOSS-DEMOTE 2026-07-06 凍結事故：zombie 路徑的 loss 降級準則。
// 事故：乙太鏈路劣化成「ICMP 通、UDP 大流量 77~100% 丟包」，slot 0 卡在
// ACTIVE 十二分鐘不降級——stall 偵測只看 lastRecvTime，而 IO 迴圈收到
// 任一 UDP 封包（含 ACK/控制面零星封包）就刷新它。補 loss 準則：合格
// 樣本（§Q-LOSS-WINDOW：判得出結果的封包累積滿 QUIC_LOSS_WINDOW_SENT 個）的
// loss 連續 ≥ LOSS_DEMOTE_PCT 達 LOSS_DEMOTE_HOLD_US、且存在替代路徑
// （健康 available 或 probe 新鮮的 standby）→ 走既有 INACTIVE 序列降級。
// 40% 門檻遠高於 ABR 較勁的典型 loss（<20%、亞秒級），不會誤殺。
#define LOSS_DEMOTE_PCT        40.0f
#define LOSS_DEMOTE_HOLD_US    4000000ull   // 4s（promote 後 probation 內 2s）
// §Q-LOSS-ACKONLY：視窗大小與 loss 的算法在 QuicLossPolicy.h。
// §Q-LOSS-RXCHECK（2026-11-03）：下行還正常就不因上行（ACK）loss 降級，見統計迴圈
#define LOSS_RX_MIN_PPS        50.0f   // 基準低於這個＝不是影像路徑，照舊規則
#define LOSS_RX_HEALTHY_FRAC   0.5f
#define LOSS_PROBATION_US      10000000ull  // 促升後 10s probation

// ── Internal state ──────────────────────────────────────────

typedef struct _QUIC_SUBFLOW {
    int id;
    int interfaceIndex;
    SOCKET sock;
    struct sockaddr_storage localAddr;
    SOCKADDR_LEN addrLen;
    bool active;
    bool picoquicDeleted;  // path permanently deleted by picoquic;
                           // eligible for re-probe on next recheck cycle
    // picoquic's per-path identifier (uint64 in picoquic API). Set when we
    // probe a new path; -1 (UINT64_MAX) before that. Note: picoquic creates
    // path 0 automatically for the initial connection, so the first subflow
    // we add via probe_new_path gets id 1.
    uint64_t picoquicPathId;

    // §Q-PERF.2: 上次經 quicSetPathStatusTracked 設定的 path status
    // （+1 編碼；0 = 未設定/slot 回收後未知）。picoquic_set_path_status
    // 不去重——每次呼叫都排一個 PATH_AVAILABLE/BACKUP frame 上線路
    // （frames.c picoquic_queue_path_available_or_backup_frame 無條件
    // queue_misc_frame），§5c guard 每 ~1ms 重設一次 → 多路徑時每秒
    // 數千個冗餘控制 frame。所有 set_path_status 改走 wrapper 快取去重。
    uint8_t lastSetStatusPlus1;

    // Which peer address this subflow was probed against (may differ from
    // the connection's primary peerAddr when alt-peer is used).
    struct sockaddr_storage peerUsed;
    SOCKADDR_LEN peerUsedLen;

    // Per-subflow stats (updated from picoquic path stats via
    // picoquic_get_path_quality)
    float rttMs;
    float throughputMbps;
    float lossPercent;
    float reorderPercent;
    // §K.19／§Q-LOSS-WINDOW：loss% 的累積基準與視窗（降級判斷與顯示各一個）
    QUIC_LOSS_WINDOW lossWin;
    // §Q-LOSS-ACKONLY：被 picoquic 當成遺失、其實不知道有沒有送到的純 ACK 封包（累積）
    uint64_t ackOnlyUnjudged;
    // §Q-LOSS-RXCHECK：視窗起點（時刻、pktsRecv）與這條路徑收影像的基準速率（封包／秒）
    uint64_t lossWinStartUs;
    uint64_t lossWinRxStart;
    float rxRateBase;
    uint64_t lossRxSkipLogUs;  // 「下行正常、不降級」的 log 節流
    // §Q-LOSS-DIAG：picoquic 累積值（§K.10 診斷用）
    uint64_t pqSentTotal;
    uint64_t pqLostTotal;
    uint64_t pqTimerLosses;
    uint64_t pqSpuriousLosses;
    char name[LC_NETIF_MAX_NAME];
    int type;
    uint64_t netHandle;  // §CELL-BIND：建立時給的 Android Network handle（0＝沒綁）
    bool metered;        // §CELL-BIND：建立時給的計量旗標（桌面端恆 false）
    bool meteredStandby; // §CELL-BIND：dup 場次裡的計量路徑（標 backup，host 只送關鍵幀與聲音）
    bool cellCapClosed;  // §CELL-CAP：已達用量上限被關掉，這場不再復活／重連
    bool cellCapNotified;// §CELL-CAP：只剩這條活著時的「只提示一次」已提示過

    // Path health tracking
    int consecutiveTimeouts;
    uint64_t lastProbeTime;
    uint64_t lastRecvTime;
    uint64_t bytesSent;
    uint64_t bytesRecv;
    uint64_t pktsRecv;   // §Q-ACCT：IO 執行緒 recvfrom 取得的原始 UDP 封包數

    // §Q-MP-STANDBY: Phase B 的 ICMP RTT（毫秒）。path 0 不做 ICMP
    // 所以 icmpRttMs=0。path_available callback 比較此值和 path 0 的
    // RTT 來決定是否保持 backup。
    unsigned int icmpRttMs;
    // 若為 true，path_available 不升級此路徑（維持 backup failover）
    bool keepAsStandby;
    // §Q-DYN-STANDBY-RECOVER (ultrareview #4)：這次 standby 是 §Q-MP-DYN-STANDBY
    // 因 RTT 短暫超標降的（只有這種才走 RTT 滯後恢復）；設成 available 時清掉。
    bool dynRttStandby;
    // §Q-PATH-RECOVERY-STANDBY 2026-05-27: 恢復的路徑以 standby 加入，
    // 設寬限期（5 秒）讓 cwnd warm up，防止 server 端 bestVideoPath
    // 立即切回低 RTT 但 cwnd 冷的恢復路徑導致震盪。
    // DYN-STANDBY promotion 在此時間前不執行。0 = 不受限。
    uint64_t recoveryStandbyUntil;

    // §Q-STANDBY-REGAIN: 此 standby 路徑可被升回 available 的最早時刻
    // （健康駐留期滿）。0 = 尚未武裝（進入 standby 或第一次評估時設定）。
    uint64_t regainEligibleAt;
    // §Q-STANDBY-REGAIN liveness（review 補強）：recovery thread 對武裝
    // 中的 regain 候選做 ICMP + 介面 up 檢查，成功時蓋章。standby 路徑
    // 無應用流量且跳過 stall 偵測，光靠計時器無法證明路徑活著——REGAIN
    // 要求此章新鮮（<25s）才升級。0 = 尚未通過或最近一次探測失敗。
    uint64_t lastStandbyProbeOk;
    // §Q-RTT-PICK：standby 探測連續幾次都明顯比目前載影像的路快（同等級的路徑靠這個歸隊）
    int fasterProbes;

    // §Q-LOSS-DEMOTE (2026-07-06 凍結事故)：瞬時 loss 首次越檻
    // （LOSS_DEMOTE_PCT）的時刻；0 = 目前不超標。合格樣本
    // （視窗滿 QUIC_LOSS_WINDOW_SENT）低於門檻即歸零 → 等效
    // 「連續超標」，天然濾掉 ABR/BBR 探測造成的秒級 loss 尖峰。
    uint64_t lossBadSinceUs;
    // §Q-LOSS-DEMOTE：最近一次 picoquic_get_path_quality 成功時刻。
    // 查詢失敗時 rttMs/lossPercent 凍結為舊值（事故中 zombie 路徑 RTT
    // 卡在 570ms 十二分鐘），此欄位供 stats 過期診斷。0 = 從未成功。
    uint64_t statsUpdatedUs;
    // §Q-LOSS-DEMOTE：最近一次被促升為 available 的時刻。促升後
    // LOSS_PROBATION_US 內 loss 越檻的降級 hold 減半（4s → 2s），
    // 讓 REGAIN 促升到壞路徑的停格更短。
    uint64_t lastPromotedAtUs;
    // §MP-FAST-STALL：最近一次被標成 INACTIVE 的時刻；10 s 內不憑舊的 ICMP 探測
    // 被當成替代路徑（M22：被黑洞的適配器因 25 s 內的探測紀錄被當成活的）。
    uint64_t lastInactiveAtUs;
} QUIC_SUBFLOW;

// §Q-PUNCH：一張網卡「所有位址都建不成路徑」的打洞紀錄（key 是網卡＋本機位址；present=false 是空槽）。
typedef struct _QUIC_PUNCH_IF_ENTRY {
    int ifIndex;
    char name[LC_NETIF_MAX_NAME];
    int type;
    struct sockaddr_storage localAddr;
    SOCKADDR_LEN len;
    uint64_t netHandle;  // §CELL-BIND
    bool metered;        // §CELL-BIND
    int fails;           // 已失敗的打洞次數（退避與最多 4 次用）
    uint64_t nextTryUs;  // 下次可試的時刻（µs，UINT64_MAX 全 1＝等網路變動）
    bool inProgress;     // 復原執行緒正在打洞中（避免開場執行緒重複記錄）
    bool present;
} QUIC_PUNCH_IF_ENTRY;

typedef struct _QUIC_TRANSPORT_CTX {
    picoquic_quic_t* quic;
    picoquic_cnx_t* cnx;

    QUIC_SUBFLOW subflows[QUIC_MAX_SUBFLOWS];
    int subflowCount;
    int nextSubflowId;

    int scheduler[QUIC_FLOW_COUNT]; // index 0 = default, 1..4 = per QUIC_FLOW_*
    int aggregateRRIndex; // round-robin index for AGGREGATE

    // Per-flow receive callbacks (index = flow type: 0=unused,
    // 1=VIDEO, 2=AUDIO, 3=CONTROL). 各 flow 獨立註冊，
    // QUIC datagram 到達時根據 header 的 flowType 分派。
    QuicRecvCallback recvCallbacks[QUIC_FLOW_COUNT];
    void*            recvContexts[QUIC_FLOW_COUNT];

    // Failover callback
    QuicFailoverCallback failoverCallback;
    void* failoverContext;

    // Per-flow sequence counters (for datagram header)
    unsigned short seqCounters[QUIC_FLOW_COUNT];

    // I/O thread
    PLT_THREAD ioThread;
    bool ioRunning;
    // §Q-K13-ZOMBIE-FIX (review)：§K.13 bail（picoquic 0 alive path 或
    // cnx>=disconnecting）讓 IO thread 永久退出，但 cnx 沒被 close、
    // state 凍結在 ready → quicIsConnected() 仍回 true → ControlStream
    // 的 quicControlFallbackAvailable 永遠判 QUIC 可用，control/input
    // 走一條沒有 IO thread 在送收的死管道，recovery thread 也照常 probe
    // 但封包永遠送不出 → 不可自癒殭屍態。bail 時設此旗標，
    // 讓 quicIsConnected() 立即回 false、recovery thread 退出。
    volatile int ioDead;

    // Server mode
    bool isServer;
    unsigned short serverPort;

    // Health check timing
    uint64_t lastHealthCheck;
    // §Q-STALL-FALLBACK：這條 QUIC 連線從什麼時候開始是 ready（0＝不是）
    uint64_t stallReadySinceUs;
    // §Q-STALL-DGRAM：最近一次收到 QUIC datagram（影像／音訊）的時間。cnx->latest_receive_time 也會被 ACK、PING
    // 這類控制封包更新，路徑只剩控制封包在動、媒體已經停了時看不出來（12-18 Pixel 9 經 Tailscale 實測：影像停了
    // 50 秒都沒觸發）。IO 執行緒寫、同一條執行緒的健康檢查讀
    uint64_t stallLastDgramUs;
    uint64_t stallLastDiagUs;
    uint64_t lastStatsUpdate;
    uint64_t lastPathRecheck; // periodic interface re-enumeration

    // Congestion control algorithm
    int congestionAlgo; // QUIC_CC_*

    // Peer address (cached from quicConnect params; picoquic doesn't expose
    // a public way to read it back after create_cnx, and the internal
    // cnx->path[0]->peer_addr is an opaque struct).
    struct sockaddr_storage peerAddr;
    SOCKADDR_LEN peerAddrLen;

    // §MP-ADV: 伺服器的所有 alt peer 位址（供動態路徑管理用）。
    struct sockaddr_storage altPeerAddrs[QUIC_MAX_ALT_PEERS];
    SOCKADDR_LEN altPeerAddrLens[QUIC_MAX_ALT_PEERS];
    int altPeerCount;

    // Path id counter for unique_path_id assignment. Picoquic path 0 is the
    // initial cnx path created by create_cnx; subsequent probes get
    // ids 1, 2, 3... in the order they're probed.
    uint64_t nextPicoquicPathId;
    bool pathBudgetLogged;   // §Q-PATH-BUDGET：用完時每條連線只記一行

    // §Q-DEAD-IF：各（網卡＋本機位址＋peer）建路徑失敗的紀錄。只有復原執行緒讀寫（quicConnect 在它啟動前清空）
    struct {
        int ifIndex;
        struct sockaddr_storage localAddr;
        struct sockaddr_storage peer;
        int lastDeadId;        // 已經計過的那條 subflow
        int fails;
        bool everRecv;         // 這條連線裡這張網卡收到過封包
        uint64_t lastDeathUs;
        uint64_t nextTryUs;    // UINT64_MAX＝停到網卡或位址改變
    } deadIfs[QUIC_MAX_DEAD_IFS];
    int deadIfCount;
    int peakLivePaths;      // 這一場同時能用的路最多有幾條（只有 recovery thread 用）
    uint64_t rejectWatchSinceUs;

    // §Q-MP-FAILBACK: failover 時記錄被升級的 standby subflow slot index。
    // -1 = 沒有 failover 進行中。當原 primary（slot 0）恢復時，用此
    // index 把 failover 路徑降級回 backup。
    int failoverPromotedSlot;

    // §Q-STANDBY-REGAIN: flap 退避狀態。lastRegainIf 介面在 regain 後
    // REGAIN_FLAP_WINDOW_S 內死亡 → regainFlapCount++（cap
    // REGAIN_FLAP_MAX），下次駐留時間 ×2^count；存活滿視窗歸零。
    int regainFlapCount;
    int lastRegainIf;       // -1 = 尚無 regain 紀錄
    uint64_t lastRegainTime;
    // §Q-REGAIN-BREAKER 2026-07-02（round 4 IDR 風暴教訓）：flap 達
    // REGAIN_FLAP_MAX → 暫停 REGAIN 與 INACTIVE-REVIVE 五分鐘。ICMP 通
    // 不代表 QUIC 通（例如剛升級路徑踩 picoquic per-path queue 排程
    // 缺陷），持續重升只會製造 PATH-SWITCH + IDR 風暴；斷路後留在
    // 當前可用路徑，五分鐘後（狀態沉澱）再試。0 = 未斷路。
    uint64_t regainSuspendedUntil;

    // §Q-BREAKER-ESC (2026-07-06 凍結事故)：斷路器遞增。原本 300s 到期
    // flapCount 歸零，同一顆壞介面每 5-6 分鐘重演「3 次 flap（= 3 次
    // 停格）→ 斷路」。改為同介面重複跳閘 → 暫停 300s×4^(n-1)、上限
    // 1800s；期滿 regainFlapCount 照舊歸零但 tripCount 保留，單次 flap
    // 即再斷路（不必再付 3 次停格）。forgiveness：斷路之後真的有一次
    // regain 且存活滿 flap 視窗才全赦（見 quicMaybeRegainStandby）。
    int breakerTripCount;
    int lastBreakerIf;       // -1 = 尚無跳閘紀錄
    uint64_t lastBreakerTripTime;
    // §Q-BREAKER-FORGIVE-PROMOTE (ultrareview #4)：只記「真的 REGAIN 升回
    // available」的那一次。lastRegainTime 也被 §Q-REVIVE-STANDBY 蓋章（revive
    // 進 standby、還沒載過流量），拿它判 forgiveness 會在 revive 60 s 後就大赦。
    int lastPromoteRegainIf; // -1 = 尚無
    uint64_t lastPromoteRegainTime;

    // §Q-FAILOVER-SETTLED (Fix A6)：failover 承載者連續健康的起算時刻。
    // 連續健康 30s → failoverPromotedSlot=-1 宣告新常態（不切路徑）。
    uint64_t failoverHealthySinceUs;

    // §Q-DYN-PATH ICMP 拒絕快取。Phase B（IO 執行緒啟動前）的 ICMP 探測
    // 如果判定某介面不可達，記錄其 interfaceIndex。quicRecheckPaths 在 IO
    // 執行緒上不能做 ICMP（200ms 阻塞會造成掉幀），用這個快取提供診斷資訊。
    int icmpRejectedIfs[QUIC_MAX_SUBFLOWS];
    int icmpRejectedCount;

    // §MP-ADV-MUTEX 2026-05-24 — 保護 picoquic 狀態 + subflow 陣列。
    // picoquic 不是 thread-safe；Connection thread 的 Phase B
    // (picoquic_probe_new_path) 和 IO thread (incoming_packet /
    // prepare_next_packet) 同時存取會破壞內部狀態，導致 ACK 路由
    // 錯誤→假性 loss→畫面靜止。
    PLT_MUTEX picoquicMutex;
    bool picoquicMutexCreated;

    // §Q.path-recovery: 背景復原執行緒。IO thread 不能做 ICMP（200ms
    // 阻塞掉幀），此執行緒每 10 秒掃描介面，對 deleted/新介面做
    // ICMP + quicAddSubflowEx（已 thread-safe via picoquicMutex）。
    PLT_THREAD recoveryThread;
    bool recoveryRunning;
    // §Q-MISSED-ALT：開場時路由有通、只是探測逾時的（網卡，替代位址）。沒有建成 subflow，原本的復原清單
    // 看不到它，整場不會再試（VPN 閒置後第一次要重新交握＋走中繼，常超過 200 ms）。讀寫都持 picoquicMutex
    struct {
        int ifIndex;
        struct sockaddr_storage peer;
        SOCKADDR_LEN len;
        int tries;
        uint64_t nextTryUs;
    } missedAlt[QUIC_MAX_SUBFLOWS];
    int missedAltCount;
    // §Q-PUNCH：打洞紀錄與進行中交換的暫存（entries 只由開場執行緒記錄、復原執行緒執行，picoquicMutex 保護）
    QUIC_PUNCH_IF_ENTRY punchIfs[QUIC_MAX_SUBFLOWS];
    uint32_t punchIfFingerprint;  // 上一輪介面集合指紋（變了就重置退避計數）
    volatile bool subflowSetupDone;  // Connection.c 的開場建路徑跑完了
    volatile bool probeQuiet;        // 只有復原執行緒設：同一批網卡一直探不到時不再每次都寫 log
    bool probePatient;               // 只有復原執行緒重試 missedAlt 時設，探測用較長的逾時
    // §M01-E：復原執行緒已建立、尚未 join。recoveryRunning 只代表「請繼續跑」，
    // §K.13 bail 會把它設成 false 卻不 join，所以是否需要 join 要另外記。
    bool recoveryThreadStarted;

    // §5a.r3 v1.5.198 Fix Q：代表性 active-path RTT（微秒），供 jitter
    // buffer 做 RTT 自適應 reorder timeout。在 quicUpdatePathStats 更新
    // rttMs 的同回圈寫入（取所有 active non-deleted subflow 的最大 RTT）。
    // 讀寫都在單一 IO thread，volatile 即可（比照 g_dgramsRecvByFlow）。
    volatile uint32_t jitterReorderRttUs;

    // §Q-DUP：dup 模式狀態（quicSetDupMode 設定，每場在連線前決定，不中途切換）。
    bool dupMode;
    // §Q-DUP-INPUT：輸入複製狀態（quicSetDupInputMode 設定，dupMode 沒開時自動關閉）
    bool dupInputMode;
    // §Q-PUNCH：打洞開關（quicSetPunchMode 設定，每場在連線前決定，不中途切換；不要求 dupMode）
    bool punchMode;
    // §Q-PUNCH：進行中那次交換的 nonce 與回應暫存。寫入端是復原執行緒（pending）與
    // IO 執行緒的 datagram callback（rsp，只在 callback 裡寫、欄位先寫旗標後寫）；讀端在復原執行緒。
    volatile uint64_t punchPendingAttempt;  // 0＝沒有進行中的交換
    unsigned char punchPendingNonce[QUIC_PUNCH_NONCE_LEN];
    volatile uint64_t punchRspAttempt;      // callback 已填好回應的那次交換編號（0＝還沒有）
    uint32_t punchRspIpv4Host;
    unsigned short punchRspPortHost;
    uint64_t punchAttemptCounter;  // 只由復原執行緒遞增的交換編號來源（uint64_t 溢位回繞時跳過 0）
    uint32_t dupLagP95Us;    // 近窗 lag p95 快取（微秒），dupLagHave=0 時無效
    int dupLagHave;
    uint64_t dupLagP95AtUs;  // 快取時刻（250ms 重算一次，p95 計算不便宜）
    // §Q-DUP 10s 彙總 log 的上次基準（IO thread，與 tracker 同一執行緒讀寫）
    uint64_t dupLogLastUs;
    uint64_t dupLogPrevFirst[QUIC_DUP_MAX_PATHS];
    uint64_t dupLogPrevDup;
    uint64_t dupLogPrevLateFill;
    uint64_t dupLogPrevTimedOut;
    // §CELL-BIND：私有位址經行動網路的略過只記一行（復原執行緒每輪都會再試同一個組合）
    bool cellPrivateSkipLogged;
    // §CELL-CAP：計量路徑上限與本場已關閉的介面（quicSetCellCapBytes 每場重設）
    uint64_t cellCapBytes;
    bool cellHadNonMetered;  // 這場建過非計量路徑（§C3：整場只有計量路徑時不套用上限）
    int cappedIfs[QUIC_MAX_SUBFLOWS];
    int cappedIfCount;
} QUIC_TRANSPORT_CTX;

static QUIC_TRANSPORT_CTX g_ctx;
static bool g_initialized = false;

// §K.10 diag: per-flow 接收計數器（全域，IO thread + callback thread 共用）
// index: 0=unused, 1=VIDEO, 2=AUDIO, 3=CONTROL, 4=INPUT
static volatile uint64_t g_dgramsRecvByFlow[QUIC_FLOW_COUNT] = {};
static volatile uint64_t g_bytesRecvByFlow[QUIC_FLOW_COUNT] = {};
static uint64_t g_prevBytesRecvByFlow[QUIC_FLOW_COUNT] = {};
static uint64_t g_lastDiagLogTime = 0;
// §LOGRATE-1212：原本 5 秒印 ~10 行（一場 1 小時 41 分 3.6 MB）。改成 30 秒一行摘要。
#define DIAG_LOG_INTERVAL_US 30000000  // 30 秒

// §VIPLE-AUDIO-RX（2026-12-12）：client 連續 10 秒一個音訊 datagram 都沒收到就警告一次，
// 恢復時再印一行。計數器由 picoquic callback 寫、IO thread 讀，所以用 volatile。
#define AUDIO_RX_STALL_US 10000000ULL
static uint64_t g_audioRxLastCount = 0;
static uint64_t g_audioRxLastChangeUs = 0;
static uint64_t g_audioRxStallStartUs = 0;
static int g_audioRxStarved = 0;

// §LOGRATE-1212：把多行診斷併成一行時的安全 append（超過緩衝就截斷，不越界）。
static void quicDiagAppend(char *buf, size_t cap, int *off, const char *fmt, ...) {
    va_list ap;
    int n;
    if (*off < 0 || (size_t) *off >= cap) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(buf + *off, cap - (size_t) *off, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *off += n;
        if ((size_t) *off >= cap) {
            *off = (int) cap - 1;
        }
    }
}

// ── §5a Jitter buffer ───────────────────────────────────────
// Sliding-window reorder buffer for multipath QUIC datagrams.
// When paths have different RTTs, datagrams arrive out of order.
// The jitter buffer holds early arrivals and delivers in seq order.
// In single-path (§MP-PRIMARY) mode, packets arrive in order and
// the fast path (seq == deliverNextSeq) adds near-zero overhead.

// §Q-DUP：格數改走配置後的 slots（影像 flow 在 dup 模式 1024 格、其餘 256 格，
// 見 quicDupJitterSlotCount）；舊寫死 256 在高碼率＋長 lag 時缺口期間會爆。
#define QUIC_JITTER_MAX_PKT     1500  // max datagram size
// §Q-IDR-JITTER-RELAX v1.5.177：正常 10ms，failover 期間 200ms。
// WiFi cwnd 冷啟動只有 ~0.45 Mbps（根因 E），IDR shard 到達間距
// 可能 >> 10ms。放寬 timeout 讓 jitter buffer 等更久，讓 IDR 的
// 所有 shard 有機會到齊。failover 結束後自動回到 10ms。
#define QUIC_JITTER_MAX_WAIT_NORMAL_US   10000  // 10ms 正常（floor）
#define QUIC_JITTER_MAX_WAIT_FAILOVER_US 200000 // 200ms failover
// §5a.r3 v1.5.198 Fix Q：正常模式改成 RTT 自適應（1.5×RTT，夾在
// floor 10ms ~ cap）。寫死 10ms 在 ~30ms RTT 遠端路徑會把「會晚到
// 的重排封包」過早跳過 → 過早 unrecoverable frame + lag。
//
// §5a-CAP-REMOTE 2026-07-20：cap 40ms → 250ms。07-17/07-20 遠端事故
// （RTT 89-300ms）實證：40ms cap 把 1.5×RTT 應有的 130-450ms 等待窗
// 截斷，3-31% 的遲到/重排 shard 被人工判丟 → 幀組不齊 → 凍結。
// cap 只在「有缺口等待時」才生效（LAN 1.5×RTT≈10ms floor 不受影響）；
// 遠端寧可多等一個 RTT 也不要把可用 shard 丟掉——凍結比延遲糟。
#define QUIC_JITTER_MAX_WAIT_CAP_US      250000  // 250ms 上限

typedef struct _QUIC_JITTER_SLOT {
    unsigned char data[QUIC_JITTER_MAX_PKT];
    int len;            // 0 = empty
    uint64_t arrivalUs;
    int pathKey;        // §Q-DUP：這格由哪條路徑先到（subflow slot；FEC 重建為 -1）
} QUIC_JITTER_SLOT;

typedef struct _QUIC_JITTER_BUF {
    // §Q-DUP：配置的格子陣列（大小見 slotCount，2 的次方）。NULL＝尚未配置，
    // quicJitterEnsureSlots 在第一封包進來時配置；自由由 quicJitterFreeAll 負責。
    QUIC_JITTER_SLOT* slots;
    int slotCount;
    int slotMask;
    uint16_t deliverNextSeq;
    int initialized;
    uint64_t lastDeliverUs;
    uint64_t delivered;
    uint64_t reordered;  // arrived ahead of expected seq
    uint64_t dropped;    // arrived after already delivered
    uint64_t timedOut;   // skipped due to timeout（封包數）
    // §5a.r3 v1.5.198 Fix Q 診斷：
    uint32_t lastJitterMaxWait; // 當前實際採用的 reorder timeout（us）
    uint32_t maxReorderDist;    // 觀察到的最大 reorder 距離（diff 峰值）
    uint64_t timeoutEvents;     // timeout 跳過「事件」次數（與 timedOut 封包數分開）
    uint64_t lateAfterSkip;     // 真的被 timeout 跳過的 seq 又遲到（timeout 太激進訊號，應 ~0）
    // §5a.r4 v1.5.202 Fix Q.5：把「FEC 冗餘遲到」從 lateAfterSkip 分離。
    // FEC 重建 shard 後推進 deliverNextSeq，該 shard 的真實封包稍後遲到 →
    // diff<0。這在有損路徑很常見且良性，不該汙染「timeout 太激進」訊號。
    uint64_t fecRedundantLate;  // FEC 已重建、真實封包稍後遲到的良性丟棄數
    uint16_t lastSkipFrom;      // 最近一次 timeout 跳過的起始 seq
    int      lastSkipCount;     // 最近一次 timeout 跳過的 seq 數量（範圍 [from, from+count)）
    uint64_t lastSkipUs;        // 最近一次 timeout 跳過的時戳（過期窗用）
    // §Q-PERF.4: 目前佔用的 slot 數。quicJitterPoll 每 IO tick 都會被
    // 呼叫，用這個計數讓「buffer 為空」的常見情況 O(1) 提前返回。
    // 只在 IO thread 讀寫（insert/deliver/flush 全在 IO thread）。
    int      bufferedCount;
    // §Q-PERF.7 診斷：timeout 想跳過但缺口屬於仍可重建的 FEC 群組而
    // 延後的次數（每 tick 計一次）。
    uint64_t fecDeferred;
    // §Q-PERF.8 診斷：FEC 重建完成但該 seq 已被跳過/交付的次數——
    // 與 lateAfterSkip（真實封包遲到）分開，T2 實測 906/910 全是這類，
    // 混在一起會誤判 timeout 過於激進。
    uint64_t fecRecoveredLate;
    // §Q-DUP：缺口由另一條路徑補上的數量（彙總 log 用）與最後交付封包的路徑
    //（gapOpen 時來的首到若 pathKey 不同才算 lateFill）。只在影像 flow 計數。
    uint64_t dupLateFill;
    int lastDeliverPathKey;
} QUIC_JITTER_BUF;

static QUIC_JITTER_BUF g_jitterBufs[QUIC_FLOW_COUNT]; // per flow type

// ── §5b FEC decoder (video only, RS 4+2) ────────────────────
#include "rswrapper.h"

#define QUIC_FEC_DATA_SHARDS   4
#define QUIC_FEC_PARITY_SHARDS 2
#define QUIC_FEC_TOTAL_SHARDS  6
// §Q-PERF.3: 8 → 32。舊值搭配 gi = baseSeq % 8 且 baseSeq stride=4
// （server 端 parity 不消耗 seq）→ gcd(4,8)=4，8 個 bucket 實際只用 2 個，
// 高碼率下晚到 >1 群組時間（~0.5ms）的 shard 就會發現群組已被驅逐。
// 32 群組 × ~9KB ≈ 290KB 靜態記憶體，換 128 個 data shard 的 in-flight 窗。
// §Q-DUP：群組改配置（上限 QUIC_FEC_GROUPS_CAP），實際生效數 g_fecGroupCount
// 跟等待時間成比例往上放大（quicDupFecGroupCount）、只放大不縮小（避免在飛
// 群組換 bucket），非 dup 維持 32。
#define QUIC_FEC_GROUPS_CAP    256
#define QUIC_FEC_SHARD_MAX     1500
#define QUIC_FEC_PARITY_FLAG   0x80
#define QUIC_FEC_META_SIZE     (QUIC_FEC_DATA_SHARDS * 2) // 4 × uint16_t BE

typedef struct _QUIC_FEC_GROUP {
    uint16_t baseSeq;
    int active;
    uint64_t createTimeUs;
    uint8_t dataPresent;   // bitmask bits 0-3
    uint8_t parityPresent; // bitmask bits 0-1
    unsigned char shardBufs[QUIC_FEC_TOTAL_SHARDS][QUIC_FEC_SHARD_MAX];
    int shardLens[QUIC_FEC_TOTAL_SHARDS];
    uint16_t originalLens[QUIC_FEC_DATA_SHARDS]; // actual lengths from parity metadata
    int maxShardLen;
    uint64_t recovered;
} QUIC_FEC_GROUP;

static QUIC_FEC_GROUP* g_fecGroups = NULL; // 配置 QUIC_FEC_GROUPS_CAP 個；NULL＝尚未配置
static int g_fecGroupCount = QUIC_DUP_FEC_GROUPS_NORMAL; // 目前生效的 bucket 數（<= CAP）
// §Q-DUP：複本首到／第二份到達的 tracker（只在 dup 模式餵資料；欄位給 QuicDup.h）
static QUIC_DUP_TRACKER g_dupTracker;
static reed_solomon* g_fecRs = NULL;
static uint64_t g_fecRecovered = 0;
static uint64_t g_fecFailed = 0;
// §Q-PERF.3 診斷：群組未湊齊（dataPresent != 0xF）就被新群組驅逐或過期
// 的次數。修復 bucket 碰撞前這個值在高碼率有損路徑會快速累積。
static uint64_t g_fecEvictedIncomplete = 0;
// §Q-PERF.8: 標記「目前的 quicJitterInsert 來自 FEC 重建」，讓 diff<0
// 分支把重建遲到與真實封包遲到分開計數。只在 IO thread 讀寫。
static int g_fecInsertingRecovered = 0;

// ── Forward declarations ────────────────────────────────────

static void quicIoThreadProc(void* context);
static void quicRecoveryThreadProc(void* context);
static int quicDgramCallback(picoquic_cnx_t* cnx,
    uint64_t stream_id, uint8_t* bytes, size_t length,
    picoquic_call_back_event_t fin_or_event, void* callback_ctx,
    void* stream_ctx);
static int quicSelectPath(unsigned char flowType, int dataLen);
static void quicUpdatePathStats(void);
static void quicCheckPathHealth(void);
static void quicApplyCongestionAlgo(picoquic_quic_t* quic);
static void quicJitterDeliver(QUIC_TRANSPORT_CTX* ctx, QUIC_JITTER_BUF* jb, unsigned char ft);
static void quicJitterFlush(QUIC_TRANSPORT_CTX* ctx, QUIC_JITTER_BUF* jb, unsigned char ft);
// §Q-DUP：pathKey＝收到的路徑識別（subflow slot）；FEC 重建插入傳 -1（不進 tracker）。
static void quicJitterInsert(QUIC_TRANSPORT_CTX* ctx, unsigned char ft, uint8_t* bytes, size_t length, int pathKey);
static int quicJitterEnsureSlots(QUIC_JITTER_BUF* jb, unsigned char ft);
static void quicJitterResetAll(void);
static void quicJitterFreeAll(void);
static int  quicJitterComputeMaxWait(QUIC_TRANSPORT_CTX* ctx);
static void quicJitterCheckTimeout(QUIC_TRANSPORT_CTX* ctx, QUIC_JITTER_BUF* jb,
    unsigned char ft, uint64_t now);
static void quicJitterPoll(QUIC_TRANSPORT_CTX* ctx);
static void quicFecOnShard(QUIC_TRANSPORT_CTX* ctx, unsigned char ft, uint8_t fecInfo,
    uint16_t seq, uint8_t* payload, int payloadLen);
static void quicFecTryRecover(QUIC_TRANSPORT_CTX* ctx, unsigned char ft, QUIC_FEC_GROUP* grp);
static int  quicFecGapStillCompletable(uint16_t startSeq, int count,
    uint64_t now, int jitterMaxWaitUs);

// §Q-PERF.2: picoquic_set_path_status 的去重 wrapper。picoquic 端每次
// 呼叫都無條件排一個 PATH_AVAILABLE/PATH_BACKUP misc frame（sequence
// 遞增）上線路；§5c guard 每 ~1ms 重設全部 subflow → 多路徑串流時
// 每秒數千個冗餘 frame + 配置。快取上次設定值，相同即跳過。
// 所有 picoquic_set_path_status 呼叫一律走這裡，確保快取一致——
// 漏掉的直呼叫會讓快取 stale，§5c 可能跳過必要的重設。
// 呼叫端必須持 picoquicMutex（與原本直呼叫的前提相同）。
static int quicSetPathStatusTracked(QUIC_SUBFLOW* sf, picoquic_path_status_enum st) {
    if (st == picoquic_path_status_available)
        sf->dynRttStandby = false;  // §Q-DYN-STANDBY-RECOVER
    uint8_t plus1 = (uint8_t)(st + 1);
    if (sf->lastSetStatusPlus1 == plus1)
        return 0;
    int ret = picoquic_set_path_status(g_ctx.cnx, sf->picoquicPathId, st);
    if (ret == 0)
        sf->lastSetStatusPlus1 = plus1;
    return ret;
}

// §Q-LOSS-DEMOTE: 促升點統一重置健康欄位。五個促升處（REGAIN /
// MP-FAILOVER / SECONDARY / EMERGENCY / DYN-STANDBY-ALIVE）原本各自
// 重複 lastRecvTime/consecutiveTimeouts 兩行，抽 helper 統一追加
// loss 計時歸零與 probation 起算，避免日後新增促升點漏改。
static void quicResetSubflowHealthOnPromote(QUIC_SUBFLOW* sf, uint64_t now) {
    sf->lastRecvTime = now;        // §Q-MP-FAILOVER-GRACE: 防立即 stall 誤判
    sf->consecutiveTimeouts = 0;
    sf->lossBadSinceUs = 0;        // 舊任期的 loss 帳不帶入新任期
    quicLossWindowRestart(&sf->lossWin);  // §Q-LOSS-WINDOW
    sf->lossWinStartUs = 0;        // §Q-LOSS-RXCHECK：新任期重建基準
    sf->rxRateBase = 0.0f;
    sf->lastPromotedAtUs = now;    // §Q-LOSS-DEMOTE probation 起算
}

// §Q Phase 5 (5f): 0-RTT ticket store path. picoquic auto-loads/saves
// session tickets to this file across runs.  Set via
// quicSetTicketStorePath() before the first quicConnect(); empty = off.
static char s_ticketStorePath[512] = {0};

// ── §REVIEW-1213 H4：QUIC server 憑證指紋 ───────────────────
// 每次 quicConnect 重設。驗證器在 QuicIO 執行緒（TLS 握手）裡寫，呼叫端在 quicWaitReady／quicPeerCertRejected 讀。
static QUIC_PIN_STATE s_pinState = QUIC_PIN_NONE;
static unsigned char s_pinExpected[QUIC_PIN_SHA256_LEN];
static volatile int s_pinVerified = 0;
static volatile int s_pinRejected = 0;
// §Q-SESSION-TOKEN v2：這條 TLS 連線收到的 server 葉憑證 SHA-256（沒 pin 時也記，供憑證綁定證明使用）
static unsigned char s_peerCertSha256[QUIC_SESSION_CERT_SHA256_LEN];
static volatile int s_peerCertDigestValid = 0;

typedef struct {
    ptls_openssl_verify_certificate_t base;  // 必須在最前面：picoquic 拿到的是 &base.super，釋放時轉回來
    ptls_openssl_override_verify_certificate_t override;
} VIPLE_QUIC_PIN_VERIFIER;

static void quicPinLogHexPrefix(const char* what, const unsigned char* d)
{
    Limelog("[VIPLE-QUIC-PIN]   %s sha256=%02x%02x%02x%02x%02x%02x%02x%02x...\n", what,
            d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
}

static int quicPinOverrideCb(ptls_openssl_override_verify_certificate_t* self, ptls_t* tls, int ret, int ossl_ret,
                             X509* cert, STACK_OF(X509)* chain)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLen = 0;
    int haveDigest;
    QUIC_PIN_RESULT r;

    (void)self;
    (void)tls;
    (void)ret;       // host 的 QUIC 憑證是自簽的，鏈驗證一定失敗，不採用；只看葉憑證的指紋
    (void)ossl_ret;
    (void)chain;
    haveDigest = cert != NULL && X509_digest(cert, EVP_sha256(), digest, &digestLen) == 1 &&
                 digestLen == QUIC_PIN_SHA256_LEN;
    if (haveDigest) {
        memcpy(s_peerCertSha256, digest, sizeof(s_peerCertSha256));
        s_peerCertDigestValid = 1;
    }
    r = quicPinCheck(s_pinState, s_pinExpected, haveDigest ? digest : NULL);
    if (r == QUIC_PIN_MATCH) {
        s_pinVerified = 1;
        Limelog("[VIPLE-QUIC-PIN] verified: the server certificate matches the fingerprint from the host\n");
        return 0;  // picotls 接著用這張憑證的公鑰驗 CertificateVerify 簽章
    }
    if (r == QUIC_PIN_ACCEPT_UNVERIFIED) {
        return 0;  // host 沒給指紋：照舊放行；憑證雜湊已記下給 v2 場次證明用
    }
    s_pinRejected = 1;
    Limelog("[VIPLE-QUIC-PIN] mismatch: the server certificate %s the fingerprint from the host - refusing the QUIC connection\n",
            haveDigest ? "does not match" : "is missing, cannot check");
    quicPinLogHexPrefix("expected", s_pinExpected);
    if (haveDigest) {
        quicPinLogHexPrefix("received", digest);
    }
    return PTLS_ALERT_BAD_CERTIFICATE;
}

static void quicPinFreeVerifier(ptls_verify_certificate_t* v)
{
    VIPLE_QUIC_PIN_VERIFIER* pv = (VIPLE_QUIC_PIN_VERIFIER*)v;
    if (pv != NULL) {
        ptls_openssl_dispose_verify_certificate(&pv->base);
        free(pv);
    }
}

// 要在 picoquic_create_cnx 之前呼叫：create_cnx 看到沒有設驗證器會自己換成 null verifier
static int quicPinInstallVerifier(picoquic_quic_t* quic)
{
    VIPLE_QUIC_PIN_VERIFIER* v = (VIPLE_QUIC_PIN_VERIFIER*)calloc(1, sizeof(*v));
    X509_STORE* store;

    if (v == NULL) {
        return -1;
    }
    // 空的憑證庫：不信任任何 CA，也不載入系統憑證庫（傳 NULL 會載），結果全交給 override 判斷
    store = X509_STORE_new();
    if (store == NULL || ptls_openssl_init_verify_certificate(&v->base, store) != 0) {
        if (store != NULL) {
            X509_STORE_free(store);
        }
        free(v);
        return -1;
    }
    X509_STORE_free(store);  // init 已經 up_ref 一份
    v->override.cb = quicPinOverrideCb;
    v->base.override_callback = &v->override;
    picoquic_set_verify_certificate_callback(quic, &v->base.super, quicPinFreeVerifier);
    return 0;
}

bool quicPeerCertRejected(void)
{
    return s_pinRejected != 0;
}

// ── §Q-SESSION-TOKEN（R020）：場次證明 ──────────────────────
// RTSP 執行緒寫 nonce／宣告旗標（DESCRIBE、ANNOUNCE），quicConnect 在同一條連線流程裡之後才讀，不會同時發生。
// 送出用的訊息在 quicConnect 算好，由 IO 執行緒在 picoquic_callback_ready 送出（那時已持有 picoquicMutex）。
static int s_proofOffered = 0;
static int s_proofAnnounced = 0;
static int s_proofCertBound = 0;
static unsigned char s_proofNonce[QUIC_SESSION_NONCE_LEN];
static int s_proofPending = 0;  // 1＝這條連線 ready 時要送
static unsigned char s_proofMsg[QUIC_SESSION_PROOF_MSG_LEN];

void quicSessionProofSetNonce(const unsigned char* nonce)
{
    quicSessionProofSetOffer(nonce, 0);
}

void quicSessionProofSetOffer(const unsigned char* nonce, int certBound)
{
    s_proofAnnounced = 0;
    s_proofCertBound = 0;
    if (nonce == NULL) {
        s_proofOffered = 0;
        memset(s_proofNonce, 0, sizeof(s_proofNonce));
        return;
    }
    memcpy(s_proofNonce, nonce, sizeof(s_proofNonce));
    s_proofOffered = 1;
    s_proofCertBound = certBound ? 1 : 0;
}

bool quicSessionProofAnnounce(void)
{
    if (!s_proofOffered) {
        return false;
    }
    s_proofAnnounced = 1;
    return true;
}

const char* quicSessionProofAnnounceValue(void)
{
    return s_proofCertBound ? "2" : "1";
}

// quicConnect 呼叫：決定這條連線要不要送證明；v1 先算好訊息，v2 等握手拿到這條 TLS 連線的憑證指紋再算
static void quicSessionProofPrepare(void)
{
    s_proofPending = 0;
    memset(s_proofMsg, 0, sizeof(s_proofMsg));
    if (!quicProofShouldSend(s_proofOffered, s_proofAnnounced, StreamConfig.useQuicTransport)) {
        Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: %s - QUIC connection stays unverified on the host\n",
                s_proofOffered ? "session proof was not announced in RTSP" : "host did not offer a session proof (older host)");
        return;
    }
    if (s_proofCertBound) {
        s_proofPending = 1;
        Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: will present the certificate-bound session proof on stream #0 once the handshake completes\n");
        return;
    }
    {
        unsigned char input[QUIC_SESSION_PROOF_INPUT_LEN];
        unsigned char proof[QUIC_SESSION_PROOF_LEN];
        int inputLen = quicProofBuildHmacInput(s_proofNonce, input);
        PltHmac256((const unsigned char*)StreamConfig.remoteInputAesKey, QUIC_SESSION_KEY_LEN, input, inputLen, proof);
        quicProofBuildMessage(proof, s_proofMsg);
        memset(proof, 0, sizeof(proof));
        memset(input, 0, sizeof(input));
    }
    s_proofPending = 1;
    Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: will present the session proof on stream #0 once the handshake completes\n");
}

// ── Lifecycle ───────────────────────────────────────────────

int quicTransportInit(void) {
    // §REVIEW-1213 H4：新的一場不可沿用上一場的「憑證被拒」（init 失敗時 quicConnect 不會被叫到、不會重設）
    s_pinRejected = 0;
    s_pinVerified = 0;
    if (g_initialized)
        return 0;

    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.nextSubflowId = 1;
    g_ctx.failoverPromotedSlot = -1; // §Q-MP-FAILBACK: 無 failover 進行中
    g_ctx.lastRegainIf = -1;         // §Q-STANDBY-REGAIN: 尚無 regain 紀錄
    g_ctx.lastBreakerIf = -1;        // §Q-BREAKER-ESC: 尚無跳閘紀錄
    g_ctx.lastPromoteRegainIf = -1;  // §Q-BREAKER-FORGIVE-PROMOTE

    // Default scheduler per flow type
    g_ctx.scheduler[0] = QUIC_SCHED_AUTO;
    g_ctx.scheduler[QUIC_FLOW_VIDEO] = QUIC_SCHED_ECF;
    g_ctx.scheduler[QUIC_FLOW_AUDIO] = QUIC_SCHED_REDUNDANT;
    g_ctx.scheduler[QUIC_FLOW_CONTROL] = QUIC_SCHED_MIN_RTT;
    g_ctx.scheduler[QUIC_FLOW_INPUT] = QUIC_SCHED_MIN_RTT;

    g_ctx.congestionAlgo = QUIC_CC_BBR;

    // §K.10 diag: 重置 per-flow 計數器
    memset((void*)g_dgramsRecvByFlow, 0, sizeof(g_dgramsRecvByFlow));
    memset((void*)g_bytesRecvByFlow, 0, sizeof(g_bytesRecvByFlow));
    memset(g_prevBytesRecvByFlow, 0, sizeof(g_prevBytesRecvByFlow));
    g_lastDiagLogTime = 0;

    // §VIPLE-AUDIO-RX：新連線重新計時
    g_audioRxLastCount = 0;
    g_audioRxLastChangeUs = 0;
    g_audioRxStallStartUs = 0;
    g_audioRxStarved = 0;

    // §5a: reset jitter buffers（格子配置保留，只清內容與計數；大小在首封包時依 dup 模式定）
    quicJitterResetAll();

    // §Q-DUP：tracker 每場重新開始（dupMode 由稍後的 quicSetDupMode 決定）
    quicDupTrackerInit(&g_dupTracker);

    // §5b: init FEC decoder（群組配置保留、只清內容；生效bucket數回到 32）
    if (!g_fecGroups)
        g_fecGroups = (QUIC_FEC_GROUP*)calloc(QUIC_FEC_GROUPS_CAP, sizeof(QUIC_FEC_GROUP));
    if (g_fecGroups)
        memset(g_fecGroups, 0, QUIC_FEC_GROUPS_CAP * sizeof(QUIC_FEC_GROUP));
    g_fecGroupCount = QUIC_DUP_FEC_GROUPS_NORMAL;
    g_fecRecovered = 0;
    g_fecFailed = 0;
    if (!g_fecRs) {
        g_fecRs = reed_solomon_new(QUIC_FEC_DATA_SHARDS, QUIC_FEC_PARITY_SHARDS);
    }

    g_initialized = true;
    Limelog("[VIPLE-MPQUIC] Transport subsystem initialized\n");
    return 0;
}

void quicTransportCleanup(void) {
    if (!g_initialized)
        return;

    quicDisconnect();

    if (g_ctx.quic) {
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
    }

    // Wipe transport context so a subsequent quicTransportInit() starts
    // from a clean slate (avoids stale subflowCount / seqCounters /
    // sessionTicket carrying over into the next session).
    memset(&g_ctx, 0, sizeof(g_ctx));
    quicJitterFreeAll();

    // §5b: release FEC decoder
    free(g_fecGroups);
    g_fecGroups = NULL;
    g_fecGroupCount = QUIC_DUP_FEC_GROUPS_NORMAL;
    quicDupTrackerInit(&g_dupTracker);
    if (g_fecRs) {
        reed_solomon_release(g_fecRs);
        g_fecRs = NULL;
    }

    g_initialized = false;
    Limelog("[VIPLE-MPQUIC] Transport subsystem cleaned up\n");
}

void quicSetTicketStorePath(const char* path) {
    if (path && *path) {
        size_t len = strlen(path);
        if (len >= sizeof(s_ticketStorePath))
            len = sizeof(s_ticketStorePath) - 1;
        memcpy(s_ticketStorePath, path, len);
        s_ticketStorePath[len] = '\0';
        Limelog("[VIPLE-MPQUIC] Ticket store: %s\n", s_ticketStorePath);
    } else {
        s_ticketStorePath[0] = '\0';
        Limelog("[VIPLE-MPQUIC] Ticket store disabled\n");
    }
}

// ── Client connection ───────────────────────────────────────

int quicConnect(const QUIC_CONNECT_PARAMS* params) {
    struct sockaddr_storage serverAddr;
    uint64_t currentTime;
    int ret;
    const char* ticketFile;

    // §REVIEW-1213 H4：每次都先清掉上一場的結果（下面提早 return 時也不可殘留「拒絕」）
    s_pinVerified = 0;
    s_pinRejected = 0;
    s_pinState = QUIC_PIN_NONE;
    s_peerCertDigestValid = 0;
    memset(s_peerCertSha256, 0, sizeof(s_peerCertSha256));

    if (!g_initialized)
        return -1;
    if (g_ctx.cnx)
        return -1;

    currentTime = picoquic_current_time();

    // §REVIEW-1213 H4：先決定這次要不要比對指紋。有指紋時不用 0-RTT ticket：PSK 續連時 server 不送憑證，
    // 驗證器根本不會被叫到；升級前在 null verifier 下拿到的 ticket（可能是冒充者發的）會直接通過
    s_pinState = quicPinParseHex(params->peerCertSha256Hex, s_pinExpected);
    // §Q-SESSION-TOKEN v2：要送憑證綁定證明時也不用 ticket（續連可能不送 server 憑證，拿不到這條連線的指紋）
    ticketFile = (s_pinState == QUIC_PIN_NONE && !s_proofCertBound && s_ticketStorePath[0]) ? s_ticketStorePath : NULL;

    quicSessionProofPrepare();  // §Q-SESSION-TOKEN

    // picoquic_create takes 15 args. 0-RTT support: pass a ticket_file_name
    // for picoquic to auto-load/save session tickets across runs. The actual
    // path lives in the connect params now; passing NULL disables 0-RTT
    // resumption silently (handshake still works).
    g_ctx.quic = picoquic_create(
        1,                                          // max_nb_connections
        NULL, NULL, NULL,                           // cert / key / root (client)
        "viplestream",                              // default ALPN
        quicDgramCallback, &g_ctx,                  // default callback
        NULL, NULL, NULL,                           // cnx_id_cb, reset_seed (NULL → random)
        currentTime,
        NULL,                                       // simulated_time
        ticketFile,                                 // ticket_file_name (0-RTT, §5f；有指紋時不用)
        NULL, 0                                     // ticket_encryption_key (server side only)
    );

    if (!g_ctx.quic) {
        Limelog("[VIPLE-MPQUIC] Failed to create QUIC context\n");
        return -1;
    }

    // Enable DATAGRAM frames by advertising a non-zero max_datagram_frame_size
    // transport parameter. Picoquic gates the datagram extension on this TP;
    // there is no separate "set_default_datagram_option" API.
    picoquic_set_default_tp_value(g_ctx.quic,
        picoquic_tp_max_datagram_frame_size, 65535);
    picoquic_set_default_multipath_option(g_ctx.quic, 1);
    // §HOTSPOT-FLAT：picoquic 開多路徑時把 initial_max_path_id 設成 2（最多 3 個 path ID）。頭盔在家時 wlan0 一條、
    // Tailscale 介面兩條就用完，熱點那條落得 PATH_ID_BLOCKED（1088）。兩端都提高到 4；對端是舊版時仍是它的 2
    picoquic_set_default_tp_value(g_ctx.quic, picoquic_tp_initial_max_path_id, QUIC_INITIAL_MAX_PATH_ID);
    // §Q-MP-FIX 2026-05-24: 必須啟用 path callbacks，否則
    // picoquic_callback_path_available / path_suspended / path_deleted
    // 永遠不會觸發。picoquic 預設 are_path_callbacks_enabled=0。
    picoquic_enable_path_callbacks_default(g_ctx.quic, 1);
    quicApplyCongestionAlgo(g_ctx.quic);

    // §REVIEW-1213 H4：原本一律 null verifier（§Q-REVIEW-P4 的理由是 HTTPS 已經 pin 了配對憑證，但 QUIC 用的是
    // 另一張 ECDSA 憑證，HTTPS 的 pin 管不到這條連線，路徑上的人可以冒充 server）。改成：
    //   - host 沒給指紋（舊 host）：照舊 null verifier，放行並記 log；
    //   - host 給了指紋：裝驗證器，葉憑證 SHA-256 要對上，否則握手失敗、整個連線失敗（Connection.c）。
    if (s_pinState == QUIC_PIN_NONE) {
        Limelog("[VIPLE-QUIC-PIN] no fingerprint from host, not verified\n");
        // §Q-SESSION-TOKEN v2：即使沒有 pin 也要記下這條 TLS 連線的憑證指紋供場次證明綁定；
        // 驗證器對 QUIC_PIN_NONE 一律放行（見 quicPinCheck），不改變原本不驗證的行為。
        if (quicPinInstallVerifier(g_ctx.quic) != 0) {
            Limelog("[VIPLE-QUIC-PIN] warning: could not install the certificate observer - the QUIC connection stays unverified\n");
            picoquic_set_null_verifier(g_ctx.quic);
        }
    } else {
        const char* why = NULL;
        if (s_pinState != QUIC_PIN_PARSED) {
            why = "the host sent a malformed fingerprint";
        } else if (quicPinInstallVerifier(g_ctx.quic) != 0) {
            why = "the certificate verifier could not be set up";
        }
        if (why != NULL) {
            s_pinRejected = 1;
            Limelog("[VIPLE-QUIC-PIN] mismatch: %s - refusing the QUIC connection\n", why);
            picoquic_free(g_ctx.quic);
            g_ctx.quic = NULL;
            return -1;
        }
        Limelog("[VIPLE-QUIC-PIN] checking the server certificate against the fingerprint from the host (0-RTT tickets not used)\n");
    }

    // Copy server address with negotiated QUIC port
    memcpy(&serverAddr, &params->remoteAddr, params->remoteAddrLen);
    if (serverAddr.ss_family == AF_INET) {
        ((struct sockaddr_in*)&serverAddr)->sin_port = htons(params->quicPort);
    } else {
        ((struct sockaddr_in6*)&serverAddr)->sin6_port = htons(params->quicPort);
    }

    // Cache peer addr for subsequent probe_new_path calls (picoquic has no
    // public getter for the cnx's initial peer addr).
    memcpy(&g_ctx.peerAddr, &serverAddr, params->remoteAddrLen);
    g_ctx.peerAddrLen = params->remoteAddrLen;

    g_ctx.cnx = picoquic_create_cnx(
        g_ctx.quic,
        picoquic_null_connection_id,
        picoquic_null_connection_id,
        (struct sockaddr*)&serverAddr,
        currentTime,
        0,                                          // preferred version
        params->sni,
        "viplestream",                              // ALPN
        1                                           // client mode
    );

    if (!g_ctx.cnx) {
        Limelog("[VIPLE-MPQUIC] Failed to create QUIC connection\n");
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
        return -1;
    }

    // §Q-REVIEW-P3 (dev/cli-quic-linux): picoquic_create_cnx only
    // *allocates* the connection — it does not queue the Client
    // Hello.  Without picoquic_start_client_cnx, the cnx stays in
    // picoquic_state_client_init forever and the QuicIO thread's
    // picoquic_prepare_next_packet returns sendLen=0 every time,
    // so no Initial packet ever hits the wire.  All upstream
    // sample/*.c clients call this immediately after create_cnx.
    {
        int startRet = picoquic_start_client_cnx(g_ctx.cnx);
        if (startRet != 0) {
            Limelog("[VIPLE-MPQUIC] picoquic_start_client_cnx failed: %d\n", startRet);
            picoquic_delete_cnx(g_ctx.cnx);
            g_ctx.cnx = NULL;
            picoquic_free(g_ctx.quic);
            g_ctx.quic = NULL;
            return -1;
        }
    }

    // Multipath is enabled per-quic-context via the default option set
    // above; there's no per-cnx multipath toggle in picoquic.
    // Datagram-ready is signalled in the picoquic_callback_ready path
    // (we can't mark ready until the connection has actually reached the
    // ready state).

    // Path 0 (the initial cnx path) belongs to the first subflow that we
    // bind via quicAddSubflow — we account for that in nextPicoquicPathId.
    g_ctx.nextPicoquicPathId = 0;
    g_ctx.pathBudgetLogged = false;
    g_ctx.deadIfCount = 0;
    g_ctx.peakLivePaths = 0;
    g_ctx.rejectWatchSinceUs = 0;
    memset(g_ctx.punchIfs, 0, sizeof(g_ctx.punchIfs));  // §Q-PUNCH：每條連線重新計數
    g_ctx.punchIfFingerprint = 0;
    g_ctx.punchPendingAttempt = 0;
    g_ctx.punchRspAttempt = 0;
    g_ctx.punchAttemptCounter = 0;
    g_ctx.lastHealthCheck = currentTime;
    g_ctx.lastStatsUpdate = currentTime;
    g_ctx.lastPathRecheck = currentTime;  // 避免 IO thread 立刻觸發重掃，
                                          // 讓 Connection.c Phase B 先完成

    // §MP-ADV-MUTEX: 在 IO thread 啟動前初始化 mutex
    if (PltCreateMutex(&g_ctx.picoquicMutex) != 0) {
        Limelog("[VIPLE-MPQUIC] Failed to create picoquic mutex\n");
        picoquic_delete_cnx(g_ctx.cnx);
        g_ctx.cnx = NULL;
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
        return -1;
    }

    g_ctx.picoquicMutexCreated = true;

    // Start the I/O thread
    g_ctx.ioRunning = true;
    g_ctx.ioDead = 0; // §Q-K13-ZOMBIE-FIX：新連線清除殭屍旗標
    ret = PltCreateThread("QuicIO", quicIoThreadProc, &g_ctx, &g_ctx.ioThread);
    if (ret != 0) {
        Limelog("[VIPLE-MPQUIC] Failed to create I/O thread\n");


        if (g_ctx.picoquicMutexCreated) {
            PltDeleteMutex(&g_ctx.picoquicMutex);
            g_ctx.picoquicMutexCreated = false;
        }
        picoquic_delete_cnx(g_ctx.cnx);
        g_ctx.cnx = NULL;
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
        return -1;
    }

    // §Q.path-recovery: 啟動背景復原執行緒（ICMP 探測在此執行緒安全）
    g_ctx.recoveryRunning = true;
    ret = PltCreateThread("QuicRecovery", quicRecoveryThreadProc, &g_ctx,
                          &g_ctx.recoveryThread);
    if (ret != 0) {
        Limelog("[VIPLE-MPQUIC] §Q.path-recovery: failed to create thread "
                "(non-fatal, path recovery disabled)\n");
        g_ctx.recoveryRunning = false;
    }
    else {
        g_ctx.recoveryThreadStarted = true;
    }

    Limelog("[VIPLE-MPQUIC] Connection initiated to port %u\n", params->quicPort);
    return 0;
}

void quicDisconnect(void) {
    // §Q.path-recovery: 先停復原執行緒（它可能正在 quicAddSubflowEx
    // 裡持有 mutex，需要 cnx 存活），再停 IO thread。
    //
    // §M01-E：是否要 join 看 recoveryThreadStarted，不看 recoveryRunning。
    // QUIC 閒置逾時或 path 全滅時，§K.13 IO loop bail 會先把 recoveryRunning
    // 設成 false（叫執行緒停下），舊寫法因此跳過 join：執行緒從沒被 join，
    // debug 建置在 cleanupPlatform 的 activeThreads==0 assert 中止（2026-09-23
    // Pixel 5 兩次 SIGABRT），release 建置則洩漏執行緒。
    //
    // §REVIEW-1215 R090：不修——這裡沒有和其他執行緒的 quicSend*／quicGetSubflowStats 互斥就清 cnx、刪 mutex。
    // 呼叫端只有連線階段退回 UDP（串流執行緒還沒起來）與 LiStopConnection 的收尾（影像／音訊／控制都已停掉）；
    // 擋不到的是 app 自己的執行緒同時呼叫查詢類 API。要從這裡擋住就得讓 mutex 活過斷線（改生命週期）並讓
    // 每個入口多一層檢查，沒有實機重跑斷線與重連就驗不了。取鎖後 cnx 已是 NULL 的那一半已在 quicSendOnPath 補上
    g_ctx.recoveryRunning = false;
    if (g_ctx.recoveryThreadStarted) {
        PltJoinThread(&g_ctx.recoveryThread);
        g_ctx.recoveryThreadStarted = false;
        Limelog("[VIPLE-MPQUIC] §Q.path-recovery: thread joined\n");
    }
    g_ctx.punchPendingAttempt = 0;  // §Q-PUNCH：復原執行緒已停，之後的 RSP 不再收（IO 還沒停）

    if (g_ctx.cnx) {
        // §K.13 UAF fix 2026-05-26 — stop and JOIN the IO thread BEFORE
        // touching picoquic state.  Previously picoquic_close(cnx, 0) ran
        // before the join, racing with the IO thread that was still inside
        // its mutex region calling picoquic_incoming_packet /
        // picoquic_prepare_next_packet on the same cnx.  When an OS-level
        // adapter disable forced picoquic into mass path-deletion, the
        // half-modified cnx state observed by the IO thread post-close
        // dereferenced a freed picoquic_path_t → 0xC0000005.
        //
        // The mutex inside the IO loop only protects READS / WRITES of
        // picoquic state from one direction; calling picoquic_close from
        // a different thread bypasses that protection.  Real fix is to
        // make sure no other thread is in picoquic at all when we close.
        g_ctx.ioRunning = false;
        PltInterruptThread(&g_ctx.ioThread);
        PltJoinThread(&g_ctx.ioThread);

        // Safe now — the IO thread has fully exited.
        picoquic_close(g_ctx.cnx, 0);
        g_ctx.cnx = NULL;
    }

    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].sock != INVALID_SOCKET) {
            closeSocket(g_ctx.subflows[i].sock);
            g_ctx.subflows[i].sock = INVALID_SOCKET;
        }
    }
    g_ctx.subflowCount = 0;

    if (g_ctx.quic) {
        // §5f: save 0-RTT session tickets before freeing context
        if (s_ticketStorePath[0]) {
            int saveRet = picoquic_save_session_tickets(g_ctx.quic, s_ticketStorePath);
            Limelog("[VIPLE-MPQUIC] §5f ticket save: %s (ret=%d)\n",
                    saveRet == 0 ? "OK" : "FAILED", saveRet);
        }

        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
    }

    if (g_ctx.picoquicMutexCreated) {
        PltDeleteMutex(&g_ctx.picoquicMutex);
        g_ctx.picoquicMutexCreated = false;
    }
}

bool quicIsConnected(void) {
    // §Q-K13-ZOMBIE-FIX：IO thread §K.13 bail 後 cnx state 凍結在 ready，
    // 但已無人收送封包——ioDead 讓上層（ControlStream fallback 閘門、
    // VideoStream/AudioStream 路由）正確判定 QUIC 已死。
    // §REVIEW-1215 R090：不修——這裡（與 quicWaitReady）不取 picoquicMutex 讀 cnx 狀態，形式上是 data race，但只讀一個
    // 列舉值。每個影像／音訊／輸入封包都會問一次，取鎖就要排在 IO 執行緒整輪收送之後，串流延遲會變差；要改得換成
    // IO 執行緒在鎖內更新的原子快照，並重跑網路回歸
    return g_ctx.cnx != NULL && !g_ctx.ioDead &&
           picoquic_get_cnx_state(g_ctx.cnx) == picoquic_state_ready;
}

int quicWaitReady(unsigned int timeoutMs) {
    if (!g_ctx.cnx || g_ctx.ioDead) {
        return -2;
    }
    if (!g_ctx.cnx) {
        return -2;
    }
    // Poll picoquic state from the caller thread.  10 ms granularity
    // keeps wakeup latency low and total wall-clock work negligible
    // (handshake on LAN is typically 30-60 ms; over Tailscale ~150 ms).
    unsigned int elapsed = 0;
    picoquic_state_enum lastSt = -1;
    while (elapsed < timeoutMs) {
        if (!g_ctx.cnx || g_ctx.ioDead) {
            return -2;
        }
        picoquic_state_enum st = picoquic_get_cnx_state(g_ctx.cnx);
        if (st != lastSt) {
            Limelog("[VIPLE-MPQUIC] handshake state -> %d (after %u ms)\n",
                    (int)st, elapsed);
            lastSt = st;
        }
        if (st == picoquic_state_ready) {
            // §REVIEW-1213 H4：有指紋卻沒有比對過（例如續連沒送憑證）不算通過
            if (!quicPinHandshakeAcceptable(s_pinState, s_pinVerified)) {
                s_pinRejected = 1;
                Limelog("[VIPLE-QUIC-PIN] mismatch: the handshake finished without checking the server certificate - "
                        "refusing the QUIC connection\n");
                return -1;
            }
            return 0;
        }
        if (st == picoquic_state_disconnected) {
            return -1;
        }
        // §REVIEW-1103：使用者取消連線（LiInterruptConnection）時不要再等滿 5 秒。
        if (ConnectionInterrupted) {
            Limelog("[VIPLE-MPQUIC] handshake wait aborted: connection interrupted\n");
            return -1;
        }
        PltSleepMs(10);
        elapsed += 10;
    }
    Limelog("[VIPLE-MPQUIC] handshake stalled at state %d after %u ms\n",
            (int)lastSt, elapsed);
    return -1;
}

// ── Server ──────────────────────────────────────────────────

// §REVIEW-1215 R080／R090：不修——quicServerStart／quicServerStop 是沒有任何呼叫端的死碼（實際的 server 是 Sunshine 另一套
// 實作）。已知這條路不能用：沒建 picoquicMutex、IO 迴圈第一輪就因 cnx==NULL 走 §K.13 bail、quicTransportCleanup 不會 join
// server 的 IO 執行緒。只補其中一項還是不能用，要整條重做並有呼叫端才驗得了；要啟用 server 模式前先處理這三項
int quicServerStart(unsigned short port, const char* certPath,
                    const char* keyPath) {
    uint64_t currentTime;

    if (!g_initialized)
        return -1;

    currentTime = picoquic_current_time();

    g_ctx.quic = picoquic_create(
        128,
        certPath, keyPath, NULL,                    // cert / key / root
        "viplestream",
        quicDgramCallback, &g_ctx,
        NULL, NULL, NULL,                           // cnx_id_cb, reset_seed
        currentTime,
        NULL,                                       // simulated_time
        NULL,                                       // ticket_file_name
        NULL, 0                                     // ticket_encryption_key
    );

    if (!g_ctx.quic) {
        Limelog("[VIPLE-MPQUIC] Failed to create server QUIC context\n");
        return -1;
    }

    // Enable DATAGRAM via transport parameter; multipath via default option.
    picoquic_set_default_tp_value(g_ctx.quic,
        picoquic_tp_max_datagram_frame_size, 65535);
    picoquic_set_default_multipath_option(g_ctx.quic, 1);
    // §HOTSPOT-FLAT：picoquic 開多路徑時把 initial_max_path_id 設成 2（最多 3 個 path ID）。頭盔在家時 wlan0 一條、
    // Tailscale 介面兩條就用完，熱點那條落得 PATH_ID_BLOCKED（1088）。兩端都提高到 4；對端是舊版時仍是它的 2
    picoquic_set_default_tp_value(g_ctx.quic, picoquic_tp_initial_max_path_id, QUIC_INITIAL_MAX_PATH_ID);
    picoquic_enable_path_callbacks_default(g_ctx.quic, 1);
    quicApplyCongestionAlgo(g_ctx.quic);

    g_ctx.isServer = true;
    g_ctx.serverPort = port;

    g_ctx.ioRunning = true;
    int ret = PltCreateThread("QuicSrvIO", quicIoThreadProc, &g_ctx, &g_ctx.ioThread);
    if (ret != 0) {
        Limelog("[VIPLE-MPQUIC] Failed to create server I/O thread\n");
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
        return -1;
    }

    Limelog("[VIPLE-MPQUIC] Server listening on port %u\n", port);
    return 0;
}

void quicServerStop(void) {
    g_ctx.ioRunning = false;
    if (g_ctx.quic) {
        PltInterruptThread(&g_ctx.ioThread);
        PltJoinThread(&g_ctx.ioThread);
        picoquic_free(g_ctx.quic);
        g_ctx.quic = NULL;
    }
    g_ctx.isServer = false;
}

// ── Scheduler: path selection ───────────────────────────────
// Returns the index into g_ctx.subflows[] for the best path,
// or -1 if no active subflow exists.

static int quicSelectPath(unsigned char flowType, int dataLen) {
    // §5c: client 出站（input/control）走 MIN_RTT — 回傳第一個
    // active subflow。視訊/音訊是 server→client，由 server 端
    // picoquic ECF scheduler 選路。
    // §REVIEW-1215 R090：不修——這裡刻意不看 quicSetScheduler 的設定、也不會回 -2，quicSendDatagram 的 REDUNDANT
    // 分支因此走不到。照設定選路會改變 client 出站封包走哪條路徑（多路徑選路不在這次可動的範圍），quicSetScheduler
    // 目前也沒有呼叫端
    (void)flowType;
    (void)dataLen;

    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].active)
            return i;
    }
    return -1;
}

// ── Subflow management ──────────────────────────────────────

// §CELL-BIND：Android 把 socket 綁到指定 Network。SO_BINDTODEVICE 在一般 app 沒有權限、
// bind() 本機位址在 policy routing 下也不保證出口，Android 上只有 android_setsocknetwork
//（multinetwork API 23）能保證這條 socket 從那個 Network 出去。netHandle=0 或非 Android
// 直接放行（桌面行為不變）。失敗回 -1 並記 errno，呼叫端不可再用這條 socket（綁不到還硬送
// 會從 Wi-Fi 出去，變成假的第二條路）。logSuccess 只給真的 subflow socket 用，
// 每輪重試的探測 socket 成功不記（失敗照記，避免假陽性探測結果）。
static int quicBindSocketToNetwork(SOCKET sock, uint64_t netHandle, const char* ifName, bool metered, bool logSuccess) {
#ifdef __ANDROID__
    if (netHandle == 0) {
        return 0;
    }
    if (android_setsocknetwork(netHandle, (int)sock) != 0) {
        int e = errno;
        Limelog("[VIPLE-MPQUIC] §CELL-BIND: '%s' failed errno=%d\n", ifName != NULL ? ifName : "(probe)", e);
        errno = e;
        return -1;
    }
    if (logSuccess) {
        Limelog("[VIPLE-MPQUIC] §CELL-BIND: '%s' bound to network metered=%d\n",
                ifName != NULL ? ifName : "?", metered ? 1 : 0);
    }
    return 0;
#else
    (void)sock; (void)netHandle; (void)ifName; (void)metered; (void)logSuccess;
    return 0;
#endif
}

int quicAddSubflow(int interfaceIndex,
                   const char* interfaceName,
                   int interfaceType,
                   const struct sockaddr_storage* localAddr,
                   SOCKADDR_LEN addrLen) {
    return quicAddSubflowEx(interfaceIndex, interfaceName, interfaceType,
                            localAddr, addrLen, NULL, 0);
}

// §Q-DYN-PATH ICMP reachability probe.
// picoquic_probe_new_path() 一旦被呼叫，server 端的 picoquic 就會把
// 新 path 加入 multipath scheduler 並開始往上面送 video datagram。如
// 果該 path 實際上是死路（例如 UsbNcm → cellular → private LAN IP），
// ~50% 的 datagram 會消失，造成 IDR frame 永遠無法組裝。
//
// 這個函式在呼叫 picoquic_probe_new_path 之前，用 Windows ICMP API
// (IcmpSendEcho2Ex) 從指定介面 ping 目標 IP。如果 ping 成功（雙向
// 連通），才允許進入 picoquic；如果 timeout（單向或完全不通），就擋
// 下來。
//
// 限制：只支援 IPv4，IPv6 需要 Icmp6SendEcho2 另外處理。
// 回傳值：0 = 失敗/不可達，>0 = 成功的 ICMP RTT（毫秒）。
// §Q-MP-STANDBY: RTT 用於 path_available 判斷是否保持 standby。
static unsigned int quicIcmpProbeReachable(
    const struct sockaddr_storage* localAddr,
    const struct sockaddr_storage* peerAddr,
    unsigned int timeoutMs,
    uint64_t netHandle) {
    (void)netHandle;  // 只有 Linux 分支用到；其餘分支 netHandle 恆 0（桌面）
#ifdef LC_WINDOWS
    if (localAddr->ss_family != AF_INET || peerAddr->ss_family != AF_INET)
        return 1;  // 非 IPv4：不擋，回傳假 RTT=1ms

    const struct sockaddr_in* src = (const struct sockaddr_in*)localAddr;
    const struct sockaddr_in* dst = (const struct sockaddr_in*)peerAddr;

    HANDLE hIcmp = IcmpCreateFile();
    if (hIcmp == INVALID_HANDLE_VALUE) {
        Limelog("[VIPLE-MPQUIC] IcmpCreateFile failed (%lu); skipping probe\n",
                GetLastError());
        return 1;  // 無法建立 ICMP handle → 不阻擋，假 RTT=1ms
    }

    char sendData[] = "VIPLE";
    char replyBuf[sizeof(ICMP_ECHO_REPLY) + sizeof(sendData) + 16];
    memset(replyBuf, 0, sizeof(replyBuf));

    DWORD ret = IcmpSendEcho2Ex(hIcmp,
        NULL, NULL, NULL,         // event / apc routine / apc context
        src->sin_addr.s_addr,     // source IP（綁定介面）
        dst->sin_addr.s_addr,     // destination IP
        sendData, (WORD)sizeof(sendData),
        NULL,                     // no IP options
        replyBuf, (DWORD)sizeof(replyBuf),
        timeoutMs);

    IcmpCloseHandle(hIcmp);

    if (ret > 0) {
        PICMP_ECHO_REPLY reply = (PICMP_ECHO_REPLY)replyBuf;
        if (reply->Status == IP_SUCCESS) {
            unsigned int rtt = (unsigned int)reply->RoundTripTime;
            if (rtt == 0) rtt = 1;  // 0ms 保留給失敗
            Limelog("[VIPLE-MPQUIC] ICMP probe OK: %u.%u.%u.%u → %u.%u.%u.%u "
                    "(RTT=%u ms)\n",
                    (src->sin_addr.s_addr) & 0xFF,
                    (src->sin_addr.s_addr >> 8) & 0xFF,
                    (src->sin_addr.s_addr >> 16) & 0xFF,
                    (src->sin_addr.s_addr >> 24) & 0xFF,
                    (dst->sin_addr.s_addr) & 0xFF,
                    (dst->sin_addr.s_addr >> 8) & 0xFF,
                    (dst->sin_addr.s_addr >> 16) & 0xFF,
                    (dst->sin_addr.s_addr >> 24) & 0xFF,
                    rtt);
            return rtt;
        }
    }
    if (!g_ctx.probeQuiet) Limelog("[VIPLE-MPQUIC] ICMP probe FAILED: %u.%u.%u.%u → %u.%u.%u.%u "
            "(timeout=%u ms)\n",
            (src->sin_addr.s_addr) & 0xFF,
            (src->sin_addr.s_addr >> 8) & 0xFF,
            (src->sin_addr.s_addr >> 16) & 0xFF,
            (src->sin_addr.s_addr >> 24) & 0xFF,
            (dst->sin_addr.s_addr) & 0xFF,
            (dst->sin_addr.s_addr >> 8) & 0xFF,
            (dst->sin_addr.s_addr >> 16) & 0xFF,
            (dst->sin_addr.s_addr >> 24) & 0xFF,
            timeoutMs);
    return 0;  // 失敗
#elif defined(__linux__)
    // §Q-ICMP-LINUX (ultrareview #4)：Linux／Android（含 Steam Frame）以前
    // 一律回 1，REGAIN 存活章、INACTIVE-REVIVE「ICMP 通兩次」與 Phase B 的
    // 可達性／RTT standby 判斷在這些平台全部形同虛設——介面沒斷但到不了
    // server 的路徑照樣被升回 available。改用免 root 的 ICMP datagram socket
    // （net.ipv4.ping_group_range；kernel 填 id 與 checksum）。開不了 socket
    // （ping_group_range 不含本使用者）才退回舊行為「不擋、RTT=1」。
    // 只有「kernel 明確說到不了」（送出就回 ENETUNREACH 等）才判失敗；
    // 單純收不到回應仍當可達——Windows host 預設防火牆不回 echo（實測 .226
    // 區網 ping 全丟、QUIC 照通），逾時就擋會把能通的路徑全部拒掉。
    if (localAddr->ss_family != AF_INET || peerAddr->ss_family != AF_INET)
        return 1;

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            Limelog("[VIPLE-MPQUIC] ICMP datagram socket unavailable (errno %d); "
                    "reachability probe skipped\n", errno);
        }
        return 1;
    }
    struct sockaddr_in src = *(const struct sockaddr_in*)localAddr;
    src.sin_port = 0;
    if (quicBindSocketToNetwork(fd, netHandle, NULL, false, false) != 0) {
        close(fd);
        return 0;  // 綁不到指定網路，探測結果不可信（和建路徑失敗同一條路）
    }
    if (bind(fd, (const struct sockaddr*)&src, sizeof(src)) != 0) {
        close(fd);
        return 1;
    }
    static uint16_t icmpSeq = 0;
    uint16_t seq = ++icmpSeq;
    unsigned char req[16] = { 8 /* echo request */, 0 };
    req[6] = (unsigned char)(seq >> 8);
    req[7] = (unsigned char)(seq & 0xFF);
    memcpy(req + 8, "VIPLEPRB", 8);
    const struct sockaddr_in* dst = (const struct sockaddr_in*)peerAddr;
    uint64_t t0 = PltGetMillis();
    unsigned int rtt = 0;
    bool hardFail = false;
    if (sendto(fd, (const char*)req, sizeof(req), 0,
               (const struct sockaddr*)dst, sizeof(*dst)) != (ssize_t)sizeof(req)) {
        int e = errno;
        hardFail = (e == ENETUNREACH || e == EHOSTUNREACH || e == ENETDOWN ||
                    e == EADDRNOTAVAIL);
    }
    else {
        for (;;) {
            uint64_t el = PltGetMillis() - t0;
            if (el >= timeoutMs)
                break;
            struct pollfd pfd = { fd, POLLIN, 0 };
            if (poll(&pfd, 1, (int)(timeoutMs - el)) <= 0)
                break;
            unsigned char rep[64];
            ssize_t n = recv(fd, (char*)rep, sizeof(rep), 0);
            // datagram ICMP socket 收到的是不含 IP 標頭的 ICMP 訊息
            if (n >= 8 && rep[0] == 0 /* echo reply */ &&
                rep[6] == req[6] && rep[7] == req[7]) {
                rtt = (unsigned int)(PltGetMillis() - t0);
                if (rtt == 0) rtt = 1;  // 0 保留給失敗
                break;
            }
        }
    }
    close(fd);
    Limelog("[VIPLE-MPQUIC] ICMP probe %s: %u.%u.%u.%u -> %u.%u.%u.%u (RTT=%u ms, timeout=%u ms)\n",
            rtt ? "OK" : (hardFail ? "FAILED" : "no reply (treated as reachable)"),
            (src.sin_addr.s_addr) & 0xFF, (src.sin_addr.s_addr >> 8) & 0xFF,
            (src.sin_addr.s_addr >> 16) & 0xFF, (src.sin_addr.s_addr >> 24) & 0xFF,
            (dst->sin_addr.s_addr) & 0xFF, (dst->sin_addr.s_addr >> 8) & 0xFF,
            (dst->sin_addr.s_addr >> 16) & 0xFF, (dst->sin_addr.s_addr >> 24) & 0xFF,
            rtt, timeoutMs);
    if (rtt == 0 && !hardFail)
        return 1;  // 不知道：照舊放行、假 RTT=1
    return rtt;
#else
    // macOS: 暫不實作 ICMP probe，預設允許，假 RTT=1ms
    (void)localAddr; (void)peerAddr; (void)timeoutMs;
    return 1;
#endif
}

// §Q-PROBE-TCP（2026-10-23）：ICMP 被擋時的後備可達性探測。
// Windows host 預設防火牆不回 ICMP echo（實測 .226 重灌後區網 ping 全丟、
// QUIC 照通）→ Windows client 的 Phase B 把能通的第二路徑全拒掉，REGAIN
// 存活章永遠蓋不到，failover 到 VPN 後整場回不了乙太網路。改從同一個本地
// 位址對 server 的 RTSP TCP 埠做非阻塞 connect：三向交握完成（或被 RST
// 拒絕——封包也到了）就算可達，耗時當 RTT。
// 回傳值同 quicIcmpProbeReachable：0＝不可達，>0＝RTT（毫秒）。
static unsigned int quicTcpProbeReachable(
    const struct sockaddr_storage* localAddr,
    const struct sockaddr_storage* peerAddr,
    unsigned int timeoutMs,
    uint64_t netHandle) {
    if (localAddr->ss_family != peerAddr->ss_family ||
        (peerAddr->ss_family != AF_INET && peerAddr->ss_family != AF_INET6))
        return 0;
    unsigned short port = RtspPortNumber != 0 ? RtspPortNumber : 48010;
    SOCKET s = socket(peerAddr->ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return 0;

    struct sockaddr_storage src, dst;
    SOCKADDR_LEN len = peerAddr->ss_family == AF_INET ?
                       (SOCKADDR_LEN)sizeof(struct sockaddr_in) :
                       (SOCKADDR_LEN)sizeof(struct sockaddr_in6);
    memcpy(&src, localAddr, len);
    memcpy(&dst, peerAddr, len);
    if (src.ss_family == AF_INET) {
        ((struct sockaddr_in*)&src)->sin_port = 0;
        ((struct sockaddr_in*)&dst)->sin_port = htons(port);
    } else {
        ((struct sockaddr_in6*)&src)->sin6_port = 0;
        ((struct sockaddr_in6*)&dst)->sin6_port = htons(port);
    }
    if (quicBindSocketToNetwork(s, netHandle, NULL, false, false) != 0) {
        closeSocket(s);
        return 0;
    }
    if (bind(s, (struct sockaddr*)&src, len) != 0) {
        closeSocket(s);
        return 0;
    }
    setSocketNonBlocking(s, true);

    uint64_t t0 = PltGetMillis();
    bool reached = false;
    int err = connect(s, (struct sockaddr*)&dst, len);
    if (err == 0) {
        reached = true;
    } else {
#if !defined(LC_WINDOWS)
        // §REVIEW-1215 SV-R090：POSIX 的 fd_set 只有 FD_SETSIZE 位元，fd 號超過時 FD_SET 會寫到堆疊上的集合之外
        //（bionic 開 FORTIFY 時直接 abort）；這種 socket 不探測，當成不可達
        if ((int)s >= (int)FD_SETSIZE) {
            closeSocket(s);
            return 0;
        }
#endif
        fd_set wr, ex;
        struct timeval tv;
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(s, &wr);
        FD_SET(s, &ex);
        tv.tv_sec = (long)(timeoutMs / 1000);
        tv.tv_usec = (long)((timeoutMs % 1000) * 1000);
        if (select((int)(s + 1), NULL, &wr, &ex, &tv) > 0) {
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &soLen);
#if defined(LC_WINDOWS)
            reached = soErr == 0 || soErr == WSAECONNREFUSED;
#else
            reached = soErr == 0 || soErr == ECONNREFUSED;
#endif
        }
    }
    closeSocket(s);
    if (!reached)
        return 0;
    unsigned int rtt = (unsigned int)(PltGetMillis() - t0);
    return rtt == 0 ? 1 : rtt;  // 0 保留給失敗
}

// §CELL-BIND：RFC1918 與 IPv6 ULA 位址。家裡區網位址從行動網路（電信業者 NAT 後面）到不了，
// 先判掉就不用探測／重試（§Q-MISSED-ALT 每 60 秒、§Q-DEAD-IF 退避的那一輪）。
static bool quicIsPrivateAddr(const struct sockaddr_storage* a) {
    if (a == NULL) {
        return false;
    }
    if (a->ss_family == AF_INET) {
        const uint8_t* b = (const uint8_t*)&((const struct sockaddr_in*)a)->sin_addr;
        if (b[0] == 10) return true;
        if (b[0] == 172 && (b[1] & 0xF0) == 16) return true;
        if (b[0] == 192 && b[1] == 168) return true;
        return false;
    }
    if (a->ss_family == AF_INET6) {
        const uint8_t* b = (const uint8_t*)&((const struct sockaddr_in6*)a)->sin6_addr;
        return (b[0] & 0xFE) == 0xFC;  // fc00::/7
    }
    return false;
}

// ICMP 優先（舊行為與 RTT 語意不變）；ICMP 判失敗時改用 TCP 再確認一次。
// §Q-VPN-ONLY-PEER：Tailscale 配的位址（IPv4 的 CGNAT 段 100.64.0.0/10、IPv6 的 fd7a:115c:a1e0::/48，含 IPv4-mapped）
static bool quicIsVpnOnlyAddr(const struct sockaddr_storage* a) {
    if (a == NULL)
        return false;
    if (a->ss_family == AF_INET) {
        const uint8_t* b = (const uint8_t*)&((const struct sockaddr_in*)a)->sin_addr;
        return b[0] == 100 && (b[1] & 0xC0) == 64;
    }
    if (a->ss_family == AF_INET6) {
        const uint8_t* b = (const uint8_t*)&((const struct sockaddr_in6*)a)->sin6_addr;
        static const uint8_t ts6[6] = { 0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0 };
        static const uint8_t mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
        if (memcmp(b, ts6, sizeof(ts6)) == 0)
            return true;
        if (memcmp(b, mapped, sizeof(mapped)) == 0)
            return b[12] == 100 && (b[13] & 0xC0) == 64;
    }
    return false;
}

static unsigned int quicProbeReachable(
    const struct sockaddr_storage* localAddr,
    const struct sockaddr_storage* peerAddr,
    unsigned int timeoutMs,
    uint64_t netHandle,
    unsigned int* measuredMs) {
    unsigned int rtt = quicIcmpProbeReachable(localAddr, peerAddr, timeoutMs, netHandle);
    if (measuredMs != NULL)
        *measuredMs = rtt;
    if (rtt > 0)
        return rtt;
    rtt = quicTcpProbeReachable(localAddr, peerAddr, timeoutMs, netHandle);
    // §Q-RTT-PICK：TCP 交握時間只會比真的 RTT 大，當上限用（拿來證明「比較快」是安全的）
    if (measuredMs != NULL)
        *measuredMs = rtt;
    // TCP 三向交握的時間不等於路徑 RTT（實測 LAN 0.2 ms 的路徑量到 12 ms），
    // 拿去套 §Q-MP-STANDBY 的「比 path0 慢 10 ms」會把好路徑誤放 standby。
    // 只用它判斷通不通（回 1＝RTT 不明）；實際延遲交給 QUIC 的 RTT（§Q-MP-DYN-STANDBY）。
    if (rtt > 0 || !g_ctx.probeQuiet) Limelog("[VIPLE-MPQUIC] §Q-PROBE-TCP: ICMP failed, TCP probe %s (connect=%u ms, reported as RTT unknown)\n",
            rtt ? "OK" : "FAILED", rtt);
    if (rtt > 0)
        rtt = 1;
    return rtt;
}

#if defined(__linux__) && !defined(__ANDROID__)
// §MP-ROUTECHK：/proc/net/route 裡是否有 Iface==ifname 且涵蓋 peerNet（網路位元組序）
// 的路由（含 0.0.0.0/0）。欄位是 16 進位、與記憶體同位元組序，可直接和
// s_addr 比對。讀不到檔案時回 true（不擋）。
static bool quicLinuxIfHasRoute(const char* ifname, uint32_t peerNet) {
    FILE* f = fopen("/proc/net/route", "r");
    char line[256];
    bool found = false;

    if (f == NULL)
        return true;
    if (fgets(line, sizeof(line), f) == NULL) {  // 表頭
        fclose(f);
        return true;
    }
    while (!found && fgets(line, sizeof(line), f) != NULL) {
        char iface[64];
        unsigned int dst, gw, flags, refcnt, use, metric, mask;
        if (sscanf(line, "%63s %x %x %x %u %u %u %x",
                   iface, &dst, &gw, &flags, &refcnt, &use, &metric, &mask) != 8)
            continue;
        if (strcmp(iface, ifname) != 0 || !(flags & 0x1))  // RTF_UP
            continue;
        if ((peerNet & mask) == (dst & mask))
            found = true;
    }
    fclose(f);
    return found;
}
#endif

// §Q-PATH-BUDGET：這條連線的新路徑額度用完了沒有。只計成功建立的路徑（nextPicoquicPathId）。
// path 0 已經刪掉的連線不設限：會被誤放的只有 path 0 的 CID，那時兩端都已經清掉它了
static bool quicPathBudgetSpent(void) {
    bool path0Alive = false;
    if (g_ctx.subflowCount == 0 || g_ctx.nextPicoquicPathId < QUIC_MAX_NEW_PATHS)
        return false;
    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].picoquicPathId == 0 && !g_ctx.subflows[i].picoquicDeleted)
            path0Alive = true;
    }
    if (!path0Alive)
        return false;
    if (!g_ctx.pathBudgetLogged) {
        g_ctx.pathBudgetLogged = true;
        Limelog("[VIPLE-MPQUIC] §Q-PATH-BUDGET: %d extra paths used on this connection; "
                "no new backup paths while the first path is alive\n", QUIC_MAX_NEW_PATHS);
    }
    return true;
}

// §Q-PUNCH：開場（Connection.c Phase B）或復原執行緒那一輪，某張網卡所有位址都建不成路徑時呼叫。
// 只記錄（刷指紋／退避由復原執行緒的 quicProcessPunchAttempts 處理），真正的打洞不在呼叫端等，
// 所以開場時間不會變長。punchMode 沒開、或本地位址不是 IPv4（打洞只做 IPv4）直接略過。
void quicNotePunchInterface(int interfaceIndex,
                            const char* interfaceName,
                            int interfaceType,
                            const struct sockaddr_storage* localAddr,
                            SOCKADDR_LEN addrLen,
                            uint64_t netHandle,
                            bool metered) {
    if (!g_ctx.punchMode || localAddr == NULL ||
        addrLen != (SOCKADDR_LEN)sizeof(struct sockaddr_in) ||
        localAddr->ss_family != AF_INET) {
        return;
    }
    {
        const uint32_t ip = ntohl(((const struct sockaddr_in*)localAddr)->sin_addr.s_addr);
        if ((ip & 0xFFFF0000u) == 0xA9FE0000u) {
            return;  // link-local：quicAddSubflowImpl 本來就拒絕，不必記
        }
    }
    if (!g_ctx.picoquicMutexCreated) {
        return;  // quicConnect 建好 mutex 之前沒有路徑可言（開場呼叫都在握手就緒後）
    }
    PltLockMutex(&g_ctx.picoquicMutex);
    QUIC_PUNCH_IF_ENTRY* slot = NULL;
    for (int i = 0; i < QUIC_MAX_SUBFLOWS; i++) {
        QUIC_PUNCH_IF_ENTRY* e = &g_ctx.punchIfs[i];
        if (e->present && e->ifIndex == interfaceIndex &&
            e->localAddr.ss_family == AF_INET &&
            ((const struct sockaddr_in*)&e->localAddr)->sin_addr.s_addr ==
                ((const struct sockaddr_in*)localAddr)->sin_addr.s_addr) {
            slot = e;  // 更新欄位，保留失敗次數與下次時刻（網路變動重置由復原執行緒掃指紋處理）
            break;
        }
        if (slot == NULL && !e->present) {
            slot = e;
        }
    }
    if (slot != NULL) {
        const bool wasPresent = slot->present;
        const int fails = wasPresent ? slot->fails : 0;
        const uint64_t nextTryUs = wasPresent ? slot->nextTryUs : 0;
        const bool inProgress = wasPresent ? slot->inProgress : false;
        memset(slot, 0, sizeof(*slot));
        slot->present = true;
        slot->ifIndex = interfaceIndex;
        if (interfaceName)
            PltSafeStrcpy(slot->name, sizeof(slot->name), interfaceName);
        slot->type = interfaceType;
        memcpy(&slot->localAddr, localAddr, addrLen);
        slot->len = addrLen;
        slot->netHandle = netHandle;
        slot->metered = metered;
        slot->fails = fails;
        slot->nextTryUs = nextTryUs;
        slot->inProgress = inProgress;
    }
    PltUnlockMutex(&g_ctx.picoquicMutex);
}

// §Q-MISSED-ALT：記下路由有通、探測逾時的替代位址，給復原執行緒重試
static void quicNoteMissedAlt(int ifIndex, const struct sockaddr_storage* peer, SOCKADDR_LEN len) {
    PltLockMutex(&g_ctx.picoquicMutex);
    if (g_ctx.missedAltCount < QUIC_MAX_SUBFLOWS && len > 0 && len <= (SOCKADDR_LEN)sizeof(*peer)) {
        memset(&g_ctx.missedAlt[g_ctx.missedAltCount], 0, sizeof(g_ctx.missedAlt[0]));
        g_ctx.missedAlt[g_ctx.missedAltCount].ifIndex = ifIndex;
        memcpy(&g_ctx.missedAlt[g_ctx.missedAltCount].peer, peer, len);
        g_ctx.missedAlt[g_ctx.missedAltCount].len = len;
        g_ctx.missedAltCount++;
    }
    PltUnlockMutex(&g_ctx.picoquicMutex);
}

static int quicAddSubflowImpl(int interfaceIndex,
                              const char* interfaceName,
                              int interfaceType,
                              const struct sockaddr_storage* localAddr,
                              SOCKADDR_LEN addrLen,
                              const struct sockaddr_storage* peerOverride,
                              SOCKADDR_LEN peerOverrideLen,
                              uint64_t netHandle,
                              bool metered,
                              SOCKET premadeSock,
                              bool skipProbes) {
    // §Q-PUNCH：premadeSock 不為 INVALID_SOCKET 時，這條 socket 的所有權從呼叫起移交給本函式
    //（成功變 subflow 的 socket；任何失敗路徑都由本函式關掉，呼叫端不可再用、不可重複關）。
    // skipProbes=true 時略過 connect 路由檢查與 ICMP/TCP 探測（打洞已證明雙向通 reachability）。
    QUIC_SUBFLOW* sf;
    SOCKET sock = premadeSock;
    const bool premade = premadeSock != INVALID_SOCKET;
    unsigned int icmpRtt = 0;  // §Q-MP-STANDBY: 記錄 ICMP RTT 供 standby 判斷

    if (!g_ctx.cnx) {
        if (premade) closeSocket(premadeSock);
        return -1;
    }
    // §CELL-CAP：這場用量到頂被關掉的介面不再重連（開場建路徑列表是空的，不受影響；
    // 擋在 slot 選擇之前，死 slot 回收也不會把 capped 旗標洗掉——旗標在 g_ctx 層）
    for (int i = 0; i < g_ctx.cappedIfCount; i++) {
        if (g_ctx.cappedIfs[i] == interfaceIndex) {
            if (premade) closeSocket(premadeSock);
            return -1;
        }
    }
    if (quicPathBudgetSpent()) {
        if (premade) closeSocket(premadeSock);
        return -1;
    }

    // §Q.link-local: WiFi enabled 但未連接 AP 時，Windows 分配 APIPA
    // 169.254.x.x。connect() 路由檢查和 ICMP 探測都會透過 Ethernet NIC
    // 成功，但 WiFi 實際上不通——picoquic 分配封包到該 path 後封包被丟棄，
    // 造成嚴重的輸入延遲（滑鼠慢好幾秒）。
    if (localAddr->ss_family == AF_INET) {
        const struct sockaddr_in* sin = (const struct sockaddr_in*)localAddr;
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        if ((ip & 0xFFFF0000) == 0xA9FE0000) {
            if (!g_ctx.probeQuiet) Limelog("[VIPLE-MPQUIC] Rejecting if %d: link-local 169.254.x.x "
                    "(no real connectivity)\n", interfaceIndex);
            if (premade) closeSocket(premadeSock);
            return -1;
        }
    }

    // §Q-SLOT-CLEANUP: 找可用 slot。優先順序：
    //   1. 同介面的死 slot（path-recovery 重建時最常見，避免陣列堆積
    //      重複 interfaceIndex 造成 overlay 顯示兩筆同名條目）
    //   2. 任意死 slot（不同介面，回收空間）
    //   3. 陣列尾端（容量未滿時 append）
    int slotIdx = -1;

    // Pass 1: 同介面的死 slot
    // §Q-SLOT0-FAILBACK-FIX (review)：跳過 slot 0。slot 0 是初始 primary，
    // 若被回收重生會被 §Q-PATH-RECOVERY-STANDBY 強制 keepAsStandby，而所有
    // 把 standby promote 回 available 的 health-check 分支都以 i>0 排除
    // slot 0 → primary 物理恢復後永久卡 standby、failoverPromotedSlot 永不
    // 清除（quicIsFailoverActive 永久成立 → 200ms jitter timeout 鎖死、
    // video 永走次優路徑）。讓恢復落在新 slot，§Q-INTERFACE-FAILBACK
    //（i>0 + interfaceIndex 匹配 slot 0）才能 promote 新 slot 並清 failover。
    for (int i = 1; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].picoquicDeleted &&
            g_ctx.subflows[i].interfaceIndex == interfaceIndex) {
            if (g_ctx.subflows[i].sock != INVALID_SOCKET) {
                closeSocket(g_ctx.subflows[i].sock);
                g_ctx.subflows[i].sock = INVALID_SOCKET; // §Q-SLOT-HANDLE-FIX
            }
            slotIdx = i;
            Limelog("[VIPLE-MPQUIC] Recycling dead slot %d for same interface "
                    "if %d\n", i, interfaceIndex);
            break;
        }
    }

    // Pass 2: 任意死 slot 或 append
    if (slotIdx < 0) {
        if (g_ctx.subflowCount < QUIC_MAX_SUBFLOWS) {
            slotIdx = g_ctx.subflowCount;
        } else {
            // 容量已滿才回收任意死 slot（含 slot 0——耗盡保護優先於
            // 上述 slot0-failback 偏好，避免直接 return -1 失敗）。
            for (int i = 0; i < g_ctx.subflowCount; i++) {
                if (g_ctx.subflows[i].picoquicDeleted) {
                    if (g_ctx.subflows[i].sock != INVALID_SOCKET) {
                        closeSocket(g_ctx.subflows[i].sock);
                        g_ctx.subflows[i].sock = INVALID_SOCKET; // §Q-SLOT-HANDLE-FIX
                    }
                    slotIdx = i;
                    break;
                }
            }
        }
    }
    if (slotIdx < 0) {
        if (premade) closeSocket(premadeSock);
        return -1;  // all slots occupied by live paths
    }

    // Resolve effective peer for reachability probe + probe_new_path.
    // Caller-supplied override takes precedence (path 1+ on alternate
    // server endpoint); otherwise fall back to the global peerAddr that
    // quicConnect cached for path 0.
    const struct sockaddr_storage* effPeer =
        (peerOverride && peerOverrideLen > 0) ? peerOverride : &g_ctx.peerAddr;
    SOCKADDR_LEN effPeerLen =
        (peerOverride && peerOverrideLen > 0) ? peerOverrideLen : g_ctx.peerAddrLen;

    // §CELL-BIND：目的地是私有位址（家用區網這類）時行動網路到不了——不用先建 socket
    // 再探測失敗、之後被 §Q-MISSED-ALT／§Q-DEAD-IF 每隔一段重試，只記一次就略過。
    // 只略過替代路徑（已經有第一條）：整場只有行動網路、目的地又是私有位址時不略過，
    // 那是唯一能試的路（使用者關了 Wi-Fi 的情況），成敗交給探測。
    if (g_ctx.subflowCount > 0 && effPeer != NULL && effPeerLen > 0 &&
        interfaceType == LC_NETIF_TYPE_CELLULAR && quicIsPrivateAddr(effPeer)) {
        if (!g_ctx.cellPrivateSkipLogged) {
            g_ctx.cellPrivateSkipLogged = true;
            Limelog("[VIPLE-MPQUIC] §CELL-BIND: if %d '%s' is cellular but the peer is a "
                    "private address; skipping path (logged once)\n",
                    interfaceIndex, interfaceName ? interfaceName : "");
        }
        if (premade) closeSocket(premadeSock);
        return -1;
    }

    // §Q-VPN-ONLY-PEER（12-18）：第一條路徑走 VPN、目的地又是 Tailscale 的位址（100.64.0.0/10、fd7a:115c:a1e0::/48）
    // 時，其他實體網卡到不了那個位址。Android 收不到 ICMP 回覆會當成可達，於是在行動網路上建了一條到 100.x 的
    // 路徑（12-18 Pixel 9 經 Tailscale）：那條路徑從沒收到任何封包、統計一直停滯，§Q-DEAD-IF 每 20 秒重建一次、
    // 消耗路徑額度。這是可達性判斷（位址只存在於 VPN 裡），不是選路偏好：這種組合不建路徑，到 host 其他位址
    // （公網、區網）的路徑照舊
    if (interfaceType != LC_NETIF_TYPE_VPN && g_ctx.subflowCount > 0 &&
        g_ctx.subflows[0].type == LC_NETIF_TYPE_VPN && quicIsVpnOnlyAddr(effPeer)) {
        static int vpnOnlyLogged = 0;
        if (vpnOnlyLogged < 4) {
            vpnOnlyLogged++;
            Limelog("[VIPLE-MPQUIC] §Q-VPN-ONLY-PEER: if %d '%s' is not the VPN and the host address is only "
                    "reachable through it; skipping path\n",
                    interfaceIndex, interfaceName ? interfaceName : "");
        }
        if (premade) closeSocket(premadeSock);
        return -1;
    }

    if (!premade)
        sock = createSocket(localAddr->ss_family, SOCK_DGRAM, IPPROTO_UDP, true);  // §Q-PUNCH：打洞 socket 已建好（含綁定），不重建
    if (sock == INVALID_SOCKET) {
        Limelog("[VIPLE-MPQUIC] Failed to create subflow socket for if %d\n",
                interfaceIndex);
        return -1;
    }
#if !defined(LC_WINDOWS)
    // §REVIEW-1215 SV-R090：IO 執行緒每一輪都把 subflow socket 放進 fd_set（select）。行程開的 fd 超過 FD_SETSIZE 時
    // 新 socket 的編號會超出 fd_set，FD_SET 寫到集合之外。subflow 的 socket 只從這裡來，所以在這裡擋：當成這條路徑
    // 建立失敗（和上面 createSocket 失敗同一條路），IO 迴圈就不會看到超出範圍的 fd。log 只印一次
    if ((int)sock >= (int)FD_SETSIZE) {
        static bool fdRangeWarned = false;
        if (!fdRangeWarned) {
            fdRangeWarned = true;
            Limelog("[VIPLE-MPQUIC] Subflow socket fd %d is beyond FD_SETSIZE (%d); "
                    "cannot be polled with select(), skipping path (if %d)\n",
                    (int)sock, (int)FD_SETSIZE, interfaceIndex);
        }
        closeSocket(sock);
        return -1;
    }
#endif

    // §Q-DYN-PATH: 給 subflow socket 足夠大的 recv buffer。
    // Windows UDP 預設只有 8 KB（~5 個 datagram），IO thread 在呼叫
    // GetAdaptersAddresses / picoquic_probe_new_path 時會短暫停滯，
    // 如果 buffer 太小就會溢出丟封包。2 MB 足以容納 >1400 個
    // 1412-byte datagram，能撐過 >1 秒的 IO 停滯。
    if (!premade) {
        int rcvBufSize = 2 * 1024 * 1024; // 2 MB
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF,
                   (const char*)&rcvBufSize, sizeof(rcvBufSize));
    }

    // §CELL-BIND：Android 先把 socket 綁到指定 Network 再 bind 本機位址，失敗就放棄這條路
    //（綁不到還硬送會從預設網路出去，變成假的第二條）。
    if (!premade && quicBindSocketToNetwork(sock, netHandle, interfaceName, metered, true) != 0) {
        closeSocket(sock);
        return -1;
    }

    if (!premade && bind(sock, (const struct sockaddr*)localAddr, addrLen) != 0) {
        Limelog("[VIPLE-MPQUIC] Failed to bind subflow socket to if %d\n",
                interfaceIndex);
        closeSocket(sock);
        return -1;
    }

#if defined(__linux__) && !defined(__ANDROID__)
    // §MP-ROUTECHK：主路由表裡這張網卡完全沒有通往 peer 的路由（連預設路由都沒有）
    // 就不建路徑。SO_BINDTODEVICE 之後 Linux 對無路由目的地會假設 on-link，
    // connect() 照樣成功，於是「wlanap → server 的 LAN 位址」這類死路會被
    // 建成路徑、吃掉 path ID；Steam Frame 在 host 適配器沒連上時就是這樣。
    // 只看 main table（/proc/net/route）：VPN 介面（Tailscale 用 table 52）不套用；
    // Android 讀不到 /proc/net/route 且用 policy routing，整段排除；讀檔失敗也放行。
    if (!premade && interfaceName && interfaceName[0] &&
        interfaceType != LC_NETIF_TYPE_VPN &&
        effPeer && effPeer->ss_family == AF_INET &&
        !quicLinuxIfHasRoute(interfaceName,
                             ((const struct sockaddr_in*)effPeer)->sin_addr.s_addr)) {
        Limelog("[VIPLE-MPQUIC] §MP-ROUTECHK: if %d '%s' has no route to peer in main "
                "table; skipping path\n", interfaceIndex, interfaceName);
        closeSocket(sock);
        return -1;
    }
#endif

#if defined(__linux__)
    // §MP-BINDDEV：Linux 是 weak host 模型，bind() 本機位址不會限制出口
    // 網卡——底下的 connect() 路由檢查只看目的位址，於是「Steam Frame 的
    // wlanap（10.35.78.1）→ server 的 LAN 位址」也會通過，實際卻從 wlan0
    // 出去，形成上行走家用 Wi-Fi、下行走適配器的不對稱路徑，還吃掉
    // picoquic 有限的 path ID，讓真正對稱的 alt peer 落得 PATH_ID_BLOCKED。
    // SO_BINDTODEVICE 把路由查詢限定在這張網卡上，沒有經由它的路由就在
    // connect() 回 ENETUNREACH。失敗（名稱對不上核心介面、權限）時保留
    // 原本行為，只記一行。
    if (!premade && interfaceName && interfaceName[0]) {
        if (setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE,
                       interfaceName, (socklen_t)strlen(interfaceName) + 1) != 0) {
            Limelog("[VIPLE-MPQUIC] §MP-BINDDEV: SO_BINDTODEVICE '%s' failed (errno %d); "
                    "route check falls back to weak-host semantics\n",
                    interfaceName, errno);
        }
    }
#endif

    // §Q-MP-REACH 2026-05-23 — Routing reachability probe.  UDP connect()
    // doesn't put any bytes on the wire; it just walks the routing table
    // and ARP/ND state for the destination, returning ENETUNREACH /
    // EHOSTUNREACH if no route exists from this NIC.  Without this filter
    // we accept every up NIC (Tailscale 100.x, WSL 172.28.x, Hyper-V
    // default switch 172.20.x) into the subflow list, and the IO thread's
    // first-IPv4-family-match sendto in quicIoThreadProc later happily
    // hands picoquic-prepared packets to e.g. the Tailscale socket — which
    // silently drops them because the destination 192.168.51.x isn't in
    // any Tailscale subnet.  Probe against the EFFECTIVE peer (peerOverride
    // for cross-endpoint subflows, otherwise the global path-0 peer).
    // Server-mode subflows skip this check (effPeer family will be 0).
    // §Q-PUNCH：略過探測——打洞成功本身已證明那條路雙向通（收到正確 nonce 的封包）。
    if (!skipProbes && effPeer && effPeer->ss_family != 0 && effPeerLen > 0) {
        if (connect(sock, (const struct sockaddr*)effPeer, effPeerLen) != 0) {
            if (!g_ctx.probeQuiet) Limelog("[VIPLE-MPQUIC] Subflow on if %d cannot reach peer "
                    "(route check failed); skipping path\n",
                    interfaceIndex);
            closeSocket(sock);
            return -1;
        }
        // Disconnect (connect to AF_UNSPEC) so the socket falls back to
        // unconnected-UDP semantics — sendto with arbitrary dest, recvfrom
        // with arbitrary source.  picoquic uses sendto/recvfrom, not
        // send/recv, so we MUST detach the connected state.
        struct sockaddr_storage unspec;
        memset(&unspec, 0, sizeof(unspec));
        unspec.ss_family = AF_UNSPEC;
        connect(sock, (const struct sockaddr*)&unspec, sizeof(unspec));

        // §Q-DYN-PATH ICMP 連通性探測 — path 1+ 專用。
        // UDP connect() 只檢查路由表，不驗證端對端連通性。擁有 default
        // route 的介面（如 UsbNcm）永遠通過 connect()，但目的地可能根本
        // 不可達。如果讓 picoquic_probe_new_path 在一條死路上執行，
        // server 端的 picoquic 會把 ~50% video datagram 分到該死路，
        // 造成 IDR frame 永遠無法組裝。
        //
        // ICMP ping 確認雙向連通：封包能到達 server 且 server 能回來。
        // path 0 不做此檢查（它是 handshake 用的初始路徑）。
        if (g_ctx.subflowCount > 0) {
            icmpRtt = quicProbeReachable(localAddr, effPeer,
                                         g_ctx.probePatient ? MISSED_ALT_PROBE_MS : ICMP_PROBE_TIMEOUT_MS,
                                         netHandle, NULL);
            if (icmpRtt == 0) {
                if (peerOverride != NULL && !g_ctx.subflowSetupDone)
                    quicNoteMissedAlt(interfaceIndex, peerOverride, peerOverrideLen);
                if (!g_ctx.probeQuiet) Limelog("[VIPLE-MPQUIC] Subflow on if %d cannot reach peer "
                        "(ICMP probe failed); skipping path\n",
                        interfaceIndex);
                // 記入 ICMP 拒絕快取，quicRecheckPaths 可據此跳過
                if (g_ctx.icmpRejectedCount < QUIC_MAX_SUBFLOWS) {
                    bool alreadyCached = false;
                    for (int r = 0; r < g_ctx.icmpRejectedCount; r++) {
                        if (g_ctx.icmpRejectedIfs[r] == interfaceIndex) {
                            alreadyCached = true;
                            break;
                        }
                    }
                    if (!alreadyCached) {
                        g_ctx.icmpRejectedIfs[g_ctx.icmpRejectedCount++] = interfaceIndex;
                    }
                }
                closeSocket(sock);
                return -1;
            }
        }
    }

    // §MP-ADV-MUTEX: 保護 picoquic 狀態 + subflow 陣列。
    // socket 建立 / bind / ICMP probe 已在上面完成（不碰 picoquic），
    // 只有 probe_new_path + set_path_status + subflow 陣列寫入需要
    // 和 IO thread 互斥。
    PltLockMutex(&g_ctx.picoquicMutex);

    // 上面的探測在鎖外，期間可能有別的執行緒用掉最後的額度
    if (quicPathBudgetSpent()) {
        PltUnlockMutex(&g_ctx.picoquicMutex);
        closeSocket(sock);
        return -1;
    }

    sf = &g_ctx.subflows[slotIdx];
    memset(sf, 0, sizeof(*sf));
    sf->id = g_ctx.nextSubflowId++;
    sf->interfaceIndex = interfaceIndex;
    if (interfaceName)
        PltSafeStrcpy(sf->name, sizeof(sf->name), interfaceName);
    sf->type = interfaceType;
    sf->netHandle = netHandle;  // §CELL-BIND
    sf->metered = metered;      // §CELL-BIND
    if (!metered) {
        g_ctx.cellHadNonMetered = true;  // §CELL-CAP：這場有過非計量路徑，上限才套用（見 C3）
    }
    sf->sock = sock;
    memcpy(&sf->localAddr, localAddr, addrLen);
    sf->addrLen = addrLen;
    sf->picoquicDeleted = false;
    memcpy(&sf->peerUsed, effPeer, effPeerLen);
    sf->peerUsedLen = effPeerLen;

    if (g_ctx.subflowCount == 0) {
        sf->active = true;
        sf->lastRecvTime = picoquic_current_time();
        sf->picoquicPathId = 0;
    } else {
        sf->active = false;
        sf->lastRecvTime = 0;
        int ret = picoquic_probe_new_path(g_ctx.cnx,
            (const struct sockaddr*)effPeer,
            (const struct sockaddr*)localAddr,
            picoquic_current_time());
        if (ret != 0) {
            Limelog("[VIPLE-MPQUIC] probe_new_path failed (%d) for if %d\n",
                    ret, interfaceIndex);
            closeSocket(sock);
            // §Q-PROBE-FAIL-SLOT (ultrareview #4)：回收的死 slot 已被上面
            // memset 成「活的」並指向剛關掉的 socket；不還原的話 IO thread
            // 每輪把失效 handle 放進 select()，select 直接失敗 → 所有路徑都收
            // 不到封包。標回 deleted＋INVALID_SOCKET，slot 保持可回收。
            sf->sock = INVALID_SOCKET;
            sf->picoquicDeleted = true;
            sf->peerUsedLen = 0;  // §Q-DEAD-IF：沒有真的建成，不要被記成一次路徑死亡
            PltUnlockMutex(&g_ctx.picoquicMutex);
            return -1;
        }
        g_ctx.nextPicoquicPathId++;
        sf->picoquicPathId = g_ctx.nextPicoquicPathId;

        quicSetPathStatusTracked(sf, picoquic_path_status_backup);
    }

    // §CELL-BIND：dup 場次裡計量路徑標 standby（backup）——host 收到後只送關鍵幀與聲音，
    // 永遠不當主載（規則在 host 的 quic_dup_policy）。只在協商了 quicDup 時做：沒協商的場次
    // （含舊 host）這條路徑維持原本的 standby 分類與行為，逐項不變。
    // 主機要有同一版的規則（看 dupInputMode）：更早的主機會把備援整條排除。
    if (g_ctx.dupMode && g_ctx.dupInputMode && metered) {
        sf->meteredStandby = true;
    }

    sf->icmpRttMs = icmpRtt;
    sf->keepAsStandby = false;

    // §Q-DUP：dup 模式第二條以後不設 standby（每條可用路徑都要載複本）——
    // 下面 VPN／Wi-Fi／ICMP RTT 的 standby 分類整段跳過，keepAsStandby 維持 false。
    if (!g_ctx.dupMode && interfaceType == LC_NETIF_TYPE_VPN &&
        g_ctx.subflowCount > 0 &&
        g_ctx.subflows[0].type != LC_NETIF_TYPE_VPN) {
        sf->keepAsStandby = true;
        Limelog("[VIPLE-MPQUIC] §Q-MP-STANDBY: subflow %d (if %d) "
                "marked standby (VPN path, primary is non-VPN)\n",
                sf->id, interfaceIndex);
    } else if (!g_ctx.dupMode && interfaceType == LC_NETIF_TYPE_WIFI &&
               g_ctx.subflowCount > 0 &&
               g_ctx.subflows[0].type == LC_NETIF_TYPE_ETHERNET) {
        // §Q-MP-WIFI-STANDBY v1.5.179: WiFi 在 Ethernet primary 存在時
        // 一律標 standby。WiFi jitter 變異量不可控（beacon、interference、
        // driver delay），即使 RTT 低（1.9ms），突發 spike 仍超過 jitter
        // buffer 的 10ms timeout → 跨路徑 shard timeout → frame 無法
        // FEC 重建 → IDR wait → 凍結。
        // WiFi 的價值在 failover 備援，不是正常操作分流。
        sf->keepAsStandby = true;
        Limelog("[VIPLE-MPQUIC] §Q-MP-WIFI-STANDBY: subflow %d (if %d) "
                "marked standby (WiFi path, primary is Ethernet — "
                "WiFi jitter risk exceeds 10ms timeout)\n",
                sf->id, interfaceIndex);
    } else if (!g_ctx.dupMode && icmpRtt > 0 && g_ctx.subflows[0].rttMs > 0.0f) {
        if ((float)icmpRtt - g_ctx.subflows[0].rttMs >
            (float)STANDBY_RTT_EXCESS_MS) {
            sf->keepAsStandby = true;
            Limelog("[VIPLE-MPQUIC] §Q-MP-STANDBY: subflow %d (if %d) "
                    "marked standby (ICMP RTT=%u ms, path0 RTT=%.1f ms, "
                    "excess > %d ms)\n",
                    sf->id, interfaceIndex, icmpRtt,
                    g_ctx.subflows[0].rttMs, STANDBY_RTT_EXCESS_MS);
        }
    } else if (!g_ctx.dupMode && icmpRtt > (unsigned int)STANDBY_RTT_EXCESS_MS) {
        sf->keepAsStandby = true;
        Limelog("[VIPLE-MPQUIC] §Q-MP-STANDBY: subflow %d (if %d) "
                "marked standby (ICMP RTT=%u ms > %d ms absolute)\n",
                sf->id, interfaceIndex, icmpRtt, STANDBY_RTT_EXCESS_MS);
    }

    if (slotIdx == g_ctx.subflowCount)
        g_ctx.subflowCount++;
    Limelog("[VIPLE-MPQUIC] Added subflow %d on interface %d (path %llu, "
            "slot %d, standby=%s)\n",
            sf->id, interfaceIndex, (unsigned long long)sf->picoquicPathId,
            slotIdx, sf->keepAsStandby ? "YES" : "no");

    // §Q-MP-DYN-STANDBY: 訂閱此路徑的 RTT quality update。
    // 當 RTT 變化超過 DYN_STANDBY_RTT_EXCESS_MS/2（2.5ms → 取整為 2ms）
    // 時，picoquic 觸發 picoquic_callback_path_quality_changed。
    // 這讓我們在下一次 health check（500ms）之前就能偵測 RTT 惡化。
    if (g_ctx.cnx) {
        uint64_t rttDeltaUs = (uint64_t)(DYN_STANDBY_RTT_EXCESS_MS) * 500; // 2.5ms in µs
        picoquic_subscribe_to_quality_update_per_path(
            g_ctx.cnx, sf->picoquicPathId, 0, rttDeltaUs);
    }

    PltUnlockMutex(&g_ctx.picoquicMutex);
    return sf->id;
}

int quicAddSubflowEx(int interfaceIndex,
                     const char* interfaceName,
                     int interfaceType,
                     const struct sockaddr_storage* localAddr,
                     SOCKADDR_LEN addrLen,
                     const struct sockaddr_storage* peerOverride,
                     SOCKADDR_LEN peerOverrideLen) {
    return quicAddSubflowImpl(interfaceIndex, interfaceName, interfaceType, localAddr, addrLen,
                             peerOverride, peerOverrideLen, 0, false, INVALID_SOCKET, false);
}

int quicAddSubflowEx2(int interfaceIndex,
                      const char* interfaceName,
                      int interfaceType,
                      const struct sockaddr_storage* localAddr,
                      SOCKADDR_LEN addrLen,
                      const struct sockaddr_storage* peerOverride,
                      SOCKADDR_LEN peerOverrideLen,
                      uint64_t netHandle,
                      bool metered) {
    return quicAddSubflowImpl(interfaceIndex, interfaceName, interfaceType, localAddr, addrLen,
                             peerOverride, peerOverrideLen, netHandle, metered,
                             INVALID_SOCKET, false);
}

// §Q-PUNCH：打洞成功後把同一個 socket 交進來（不可重建，NAT 映射會變），略過 ICMP/TCP 探測，
// peer 用打洞封包實際收到的來源位址。其餘處理（slot、standby 分類、計量旗標）跟一般建路徑完全相同。
static int quicAddSubflowWithSocket(int interfaceIndex,
                                    const char* interfaceName,
                                    int interfaceType,
                                    const struct sockaddr_storage* localAddr,
                                    SOCKADDR_LEN addrLen,
                                    const struct sockaddr_storage* peerAddr,
                                    SOCKADDR_LEN peerAddrLen,
                                    uint64_t netHandle,
                                    bool metered,
                                    SOCKET sock) {
    return quicAddSubflowImpl(interfaceIndex, interfaceName, interfaceType, localAddr, addrLen,
                             peerAddr, peerAddrLen, netHandle, metered, sock, true);
}

int quicRemoveSubflow(int subflowId) {
    // §REVIEW-1215 R080：不修——沒有呼叫端的死碼。已知它不取 picoquicMutex 就關 socket、搬 slot，也沒通知 picoquic
    // 放棄那條 path、沒修正 failoverPromotedSlot 等以 slot 編號記的狀態；串流中移除路徑一律走健康檢查與復原執行緒。
    // 要開放使用得照 quicAddSubflowEx 的鎖序重寫並重跑多路徑回歸
    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].id == subflowId) {
            Limelog("[VIPLE-MPQUIC] Removing subflow %d (if %d)\n",
                    subflowId, g_ctx.subflows[i].interfaceIndex);
            if (g_ctx.subflows[i].sock != INVALID_SOCKET) {
                closeSocket(g_ctx.subflows[i].sock);
            }
            for (int j = i; j < g_ctx.subflowCount - 1; j++) {
                g_ctx.subflows[j] = g_ctx.subflows[j + 1];
            }
            g_ctx.subflowCount--;
            return 0;
        }
    }
    return -1;
}

int quicSetScheduler(unsigned char flowType, int strategy) {
    if (flowType >= QUIC_FLOW_COUNT || strategy < 0 || strategy > QUIC_SCHED_ECF)
        return -1;
    g_ctx.scheduler[flowType] = strategy;
    Limelog("[VIPLE-MPQUIC] Scheduler for flow %d set to %d\n",
            flowType, strategy);
    return 0;
}

// §Q-DUP：dup 模式開關。每場在 quicTransportInit 後、quicConnect 前由 Connection.c
// 照 StreamConfig.quicDup 設定。開啟時：第二條以後不設 standby、健康檢查不因 RTT／
// loss 把路徑降級、不進 failover 狀態；真的死掉的路徑照舊標 INACTIVE，恢復後直接
// available。關閉（0）時 tracker 清空、不餵資料，行為與以往相同。
void quicSetDupMode(int on)
{
    g_ctx.dupMode = on != 0;
    quicDupTrackerInit(&g_dupTracker);
    g_ctx.dupLagHave = 0;
    g_ctx.dupLagP95Us = 0;
    g_ctx.dupLagP95AtUs = 0;
    g_ctx.dupLogLastUs = 0;
    memset(g_ctx.dupLogPrevFirst, 0, sizeof(g_ctx.dupLogPrevFirst));
    g_ctx.dupLogPrevDup = 0;
    g_ctx.dupLogPrevLateFill = 0;
    g_ctx.dupLogPrevTimedOut = 0;
    if (g_ctx.dupMode)
        Limelog("[VIPLE-MPQUIC] §Q-DUP: on\n");
}

// §Q-DUP-INPUT：輸入複製開關。每場在 quicSetDupMode 之後、quicConnect 前呼叫（Connection.c
// 照 StreamConfig.quicDupInput 設定）。輸入複製要跟影音 dup 同一場協商才有意義（每條路徑
// 都在載複本的前提），所以 dupMode 沒開時一律當關閉；關閉時行為與以往逐項相同。
void quicSetDupInputMode(int on)
{
    g_ctx.dupInputMode = on != 0 && g_ctx.dupMode;
    if (g_ctx.dupInputMode)
        Limelog("[VIPLE-MPQUIC] §Q-DUP-INPUT: on\n");
}

bool quicDupInputEnabled(void)
{
    return g_ctx.dupInputMode && g_ctx.dupMode;
}

// §Q-PUNCH：打洞開關。每場在 quicDupInputMode 之後、quicConnect 前呼叫（Connection.c
// 照 StreamConfig.quicPunch 設定）。不要求 dupMode：備援模式的第二條路也要能打洞。
void quicSetPunchMode(int on)
{
    g_ctx.punchMode = on != 0;
    if (g_ctx.punchMode)
        Limelog("[VIPLE-MPQUIC] §Q-PUNCH: on\n");
}

// §CELL-CAP：上限設定（每場在 quicConnect 前呼叫，含桌面端——桌面介面不標 metered，
// 上限不會觸發，行為不變）。重設「這場有過非計量路徑」與已關閉介面清單。
void quicSetCellCapBytes(uint64_t capBytes)
{
    g_ctx.cellCapBytes = capBytes;
    g_ctx.cellHadNonMetered = false;
    g_ctx.cappedIfCount = 0;
    if (capBytes != 0) {
        Limelog("[VIPLE-MPQUIC] §CELL-CAP: metered path cap %llu bytes per session\n",
                (unsigned long long)capBytes);
    }
}

void quicSetCongestionAlgo(int algo) {
    if (algo < QUIC_CC_NEWRENO || algo > QUIC_CC_CUBIC)
        algo = QUIC_CC_BBR;
    g_ctx.congestionAlgo = algo;
}

static void quicApplyCongestionAlgo(picoquic_quic_t* quic) {
    const char* algoName;
    switch (g_ctx.congestionAlgo) {
    case QUIC_CC_NEWRENO:
        picoquic_set_default_congestion_algorithm(quic, picoquic_newreno_algorithm);
        algoName = "NewReno";
        break;
    case QUIC_CC_CUBIC:
        picoquic_set_default_congestion_algorithm(quic, picoquic_cubic_algorithm);
        algoName = "Cubic";
        break;
    case QUIC_CC_BBR:
    default:
        picoquic_set_default_congestion_algorithm(quic, picoquic_bbr_algorithm);
        algoName = "BBR";
        break;
    }
    Limelog("[VIPLE-MPQUIC] Congestion algorithm: %s\n", algoName);
}

// ── Datagram I/O ────────────────────────────────────────────

// §Q-INPUT-DIAG v1.5.195 Fix N: QUIC input datagram 排隊統計。
// quicCheckPathHealth 每 5 秒彙總一次，診斷 failover 期間 input
// 是否成功經由 QUIC 送出。
static volatile int g_quicInputQueued = 0;
static volatile int g_quicInputFailed = 0;

static int quicSendOnPath(int pathIdx, unsigned char flowType,
                          const unsigned char* data, int dataLen) {
    unsigned char frame[2048];
    QUIC_DGRAM_HEADER hdr;
    int frameLen;

    if (!quicIsConnected())
        return -1;

    // §REVIEW-1215 R080：flowType 是 seqCounters[] 的索引、dataLen 是 memcpy 的長度，先擋不合法的值
    if (flowType >= QUIC_FLOW_COUNT || dataLen < 0)
        return -1;

    frameLen = QUIC_DGRAM_HEADER_SIZE + dataLen;
    if (frameLen > (int)sizeof(frame))
        return -1;

    memcpy(frame + QUIC_DGRAM_HEADER_SIZE, data, dataLen);

    // §MP-ADV-MUTEX: picoquic_queue_datagram_frame 修改 picoquic
    // 內部狀態，需和 IO thread 互斥。
    //
    // §MP-PRIMARY 2026-05-24: 不再 per-datagram 切換 path_status。
    // picoquic_set_path_status 是長期路徑管理 API（available vs
    // backup），不是 per-packet 路由提示。每次送 datagram 都遍歷
    // 所有路徑切換狀態會造成：
    //   (a) picoquic 排程器無法收斂（連續 datagram 偏好相反）
    //   (b) per-path PN space 下 ACK 路由混亂→假性 62% loss
    //   (c) IDR frame 封包分散到不同 RTT 路徑→depacketizer 超時
    // 改為 primary-path 模式：path 0 = available，其餘 = backup。
    // picoquic 自動把所有 datagram 送到唯一 available 路徑。
    PltLockMutex(&g_ctx.picoquicMutex);

    // §REVIEW-1215 R090：鎖前檢查與取鎖之間可能被斷線清掉（比照 quicSendStream）
    if (g_ctx.cnx == NULL) {
        PltUnlockMutex(&g_ctx.picoquicMutex);
        return -1;
    }

    // §REVIEW-1215 R080：序號改在鎖內配發。輸入、控制心跳等執行緒會同時送，鎖外遞增會讓兩包拿到同一個序號
    //（收端 jitter buffer 把後到的當重複丟掉），配發順序也可能和排進 picoquic 的順序相反。表頭內容與格式不變
    hdr.flowType = flowType;
    hdr.reserved = 0;
    hdr.seq = htons(g_ctx.seqCounters[flowType]++);
    memcpy(frame, &hdr, QUIC_DGRAM_HEADER_SIZE);

    int ret = picoquic_queue_datagram_frame(g_ctx.cnx, frameLen, frame);
    if (ret == 0 && pathIdx >= 0 && pathIdx < g_ctx.subflowCount) {
        g_ctx.subflows[pathIdx].bytesSent += dataLen;
    }

    // §Q-INPUT-DIAG: 追蹤 input datagram 排隊成功/失敗
    if (flowType == QUIC_FLOW_INPUT) {
        if (ret == 0) g_quicInputQueued++;
        else g_quicInputFailed++;
    }

    PltUnlockMutex(&g_ctx.picoquicMutex);
    return (ret == 0) ? 0 : -1;
}

int quicSendDatagram(unsigned char flowType,
                     const unsigned char* data, int dataLen) {
    int pathIdx;

    if (!quicIsConnected())
        return -1;

    pathIdx = quicSelectPath(flowType, dataLen);

    if (pathIdx == -2) {
        // REDUNDANT: picoquic's queue_datagram_frame is per-cnx and dedups,
        // so we can't actually duplicate on-wire from here. We rotate the
        // preferred-path hint round-robin across active subflows, which at
        // least diversifies which physical path picoquic picks frame-to-frame.
        // Real redundancy needs picoquic per-path queue API (not yet
        // upstream — tracked in §Q Phase 5 backlog).
        static int rrIdx = 0;
        int activeCount = quicGetActiveSubflowCount();
        if (activeCount == 0)
            return -1;
        int target = rrIdx++ % activeCount;
        int chosen = -1;
        int seen = 0;
        for (int i = 0; i < g_ctx.subflowCount; i++) {
            if (g_ctx.subflows[i].active) {
                if (seen == target) { chosen = i; break; }
                seen++;
            }
        }
        if (chosen < 0) chosen = 0;
        return quicSendOnPath(chosen, flowType, data, dataLen);
    }

    if (pathIdx < 0) {
        // No active path — try first subflow as last resort
        if (g_ctx.subflowCount > 0)
            pathIdx = 0;
        else
            return -1;
    }

    return quicSendOnPath(pathIdx, flowType, data, dataLen);
}

// §Q-DUP-INPUT：同一份 datagram（同一個外層 seq、同樣的 bytes）在每條合格路徑各排一份，
// 與 host 端影像／聲音的逐路徑複製（quic_server.cpp 的 dupHandled 分支）對稱。
// 合格路徑的條件逐項對照 host 的複製集規則（quic_dup_policy.h 的 eligible）：
// 已驗證（index 0 除外）、沒有 demoted、沒有 backup、cwin 不是 0。
// 只取 picoquicMutex 一次；queue 只是把 frame 排進 picoquic 的路徑佇列（記憶體操作），
// 不做網路 I/O、不等待，輸入執行緒不會因此卡住。呼叫端不可同時持有 enetMutex
// （鎖序：先放 enetMutex 再進這裡，見 ControlStream.c 的 §Q-DUP-INPUT 送出點）。
// 叫醒 IO 執行緒：對照 quicSendOnPath——它排進佇列後也沒有額外的喚醒動作，
// 靠的是 picoquic_queue_misc_or_dg_frame 入列時 picoquic_reinsert_by_wake_time
// 把連線以「現在」插回喚醒清單，加上 IO 迴圈本來就是 1 ms 的 select 輪詢
// (見 quicIoThreadFunc)，下一輪 prepare_next_packet 就會把排好的 frame 送出。
// 這裡每一份複本都走同一個 picoquic_queue_datagram_frame_on_path（連線層
// fallback 走 picoquic_queue_datagram_frame），入列時同樣會 reinsert，
// 所以不需要在這裡另外叫醒、不另外加鎖或事件。
int quicSendDatagramAllPaths(unsigned char flowType,
                             const unsigned char* data, int dataLen) {
    unsigned char frame[2048];
    QUIC_DGRAM_HEADER hdr;
    int frameLen;
    int queued = 0;
    int eligible = 0;

    if (!quicIsConnected())
        return -1;

    if (flowType >= QUIC_FLOW_COUNT || dataLen < 0)
        return -1;

    frameLen = QUIC_DGRAM_HEADER_SIZE + dataLen;
    if (frameLen > (int)sizeof(frame))
        return -1;

    memcpy(frame + QUIC_DGRAM_HEADER_SIZE, data, dataLen);

    PltLockMutex(&g_ctx.picoquicMutex);

    if (g_ctx.cnx == NULL) {
        PltUnlockMutex(&g_ctx.picoquicMutex);
        return -1;
    }

    hdr.flowType = flowType;
    hdr.reserved = 0;
    hdr.seq = htons(g_ctx.seqCounters[flowType]++);
    memcpy(frame, &hdr, QUIC_DGRAM_HEADER_SIZE);

    for (int i = 0; i < g_ctx.cnx->nb_paths; i++) {
        picoquic_path_t* path = g_ctx.cnx->path[i];
        if (path == NULL) {
            continue;
        }
        // challenge_verified 在 path 的 first_tuple 上（與 host 端複製集的 candidate.verified
        // 讀法相同：quic_server.cpp 讀 p->first_tuple->challenge_verified）
        if (!((i == 0 || (path->first_tuple != NULL && path->first_tuple->challenge_verified)) &&
              !path->path_is_demoted && !path->path_is_backup && path->cwin > 0)) {
            continue;
        }
        eligible++;
        if (picoquic_queue_datagram_frame_on_path(g_ctx.cnx, i, frameLen, frame) == 0) {
            queued++;
            for (int j = 0; j < g_ctx.subflowCount; j++) {
                if (g_ctx.subflows[j].picoquicPathId == path->unique_path_id) {
                    g_ctx.subflows[j].bytesSent += dataLen;
                    break;
                }
            }
        }
    }

    if (eligible == 0) {
        // 沒有合格路徑（開場競態）時退回連線層佇列排一份，與 quicSendOnPath 同一條路
        if (picoquic_queue_datagram_frame(g_ctx.cnx, frameLen, frame) == 0) {
            queued = 1;
        }
    }

    PltUnlockMutex(&g_ctx.picoquicMutex);

    // §Q-INPUT-DIAG: 與 quicSendOnPath 同一組計數（這裡以實際排進去的副本數計）
    if (flowType == QUIC_FLOW_INPUT) {
        if (queued > 0) g_quicInputQueued += queued;
        else g_quicInputFailed++;
    }

    return queued > 0 ? queued : -1;
}

void quicSetRecvCallback(QuicRecvCallback callback, void* context) {
    // 後向相容：不帶 flow type 的呼叫設定所有 flow 的 callback。
    // 新程式碼應改用 quicSetRecvCallbackForFlow。
    for (int i = 0; i < QUIC_FLOW_COUNT; i++) {
        g_ctx.recvCallbacks[i] = callback;
        g_ctx.recvContexts[i] = context;
    }
}

void quicSetRecvCallbackForFlow(unsigned char flowType,
                                QuicRecvCallback callback, void* context) {
    if (flowType < QUIC_FLOW_COUNT) {
        g_ctx.recvCallbacks[flowType] = callback;
        g_ctx.recvContexts[flowType] = context;
    }
}

void quicSetFailoverCallback(QuicFailoverCallback callback, void* context) {
    g_ctx.failoverCallback = callback;
    g_ctx.failoverContext = context;
}

// ── Reliable stream I/O ─────────────────────────────────────

int quicSendStream(const unsigned char* data, int dataLen) {
    if (!quicIsConnected())
        return -1;

    // §Q-PERF.1: picoquic_add_to_stream 修改 picoquic 內部 stream 佇列，
    // 必須與 IO thread 互斥（同 quicSendOnPath 的 §MP-ADV-MUTEX）。
    // 此函式由 lossStatsThread（§Q-REMOTE Fix R.2 的 FEC status/ping，
    // ENet 斷線期間每 100ms）與 ControlStream 的 IDR request 路徑呼叫
    // ——failover 期間 path churn 最劇烈時與 prepare_next_packet 併發，
    // 無鎖會破壞內部狀態（ACK 路由錯亂/假性 loss/隨機斷線）。
    PltLockMutex(&g_ctx.picoquicMutex);
    if (g_ctx.cnx == NULL) { // 鎖前檢查與取鎖之間可能被斷線清掉
        PltUnlockMutex(&g_ctx.picoquicMutex);
        return -1;
    }
    int ret = picoquic_add_to_stream(g_ctx.cnx, 0, data, dataLen, 0);
    PltUnlockMutex(&g_ctx.picoquicMutex);
    return (ret == 0) ? 0 : -1;
}

// ── Path stats update ───────────────────────────────────────
// Pull RTT / throughput / loss from picoquic path objects

static void quicUpdatePathStats(void) {
    uint64_t now;

    if (!g_ctx.cnx)
        return;

    now = picoquic_current_time();
    if (now - g_ctx.lastStatsUpdate < STATS_UPDATE_INTERVAL_US)
        return;
    g_ctx.lastStatsUpdate = now;

    // §5a.r5 v1.5.204 優化：取「吞吐量最高的 active path」(= 實際載 video
    // 的路徑) 的 RTT 給 jitter reorder timeout，而非所有 active subflow 的
    // MAX。實測 6 場串流發現：閒置 standby（WiFi 29ms / Tailscale）會把 MAX
    // 拉到 25-40ms，即使 video 全走 1.7ms 的 Ethernet → reorder 等待被不必要
    // 拉長。改用 video 路徑 RTT 後多路徑回到 floor；單路徑該路徑即最高吞吐，
    // 行為不變（遠端 WARP/Tailscale 單路徑仍得 ~40ms 自適應）。
    float videoPathRttMs = 0.0f;
    float maxThroughputMbps = -1.0f;

    for (int i = 0; i < g_ctx.subflowCount; i++) {
        picoquic_path_quality_t pq;
        memset(&pq, 0, sizeof(pq));

        // picoquic_get_path_quality returns 0 on success, non-zero if the
        // path id is invalid (e.g., path got deleted out from under us).
        if (picoquic_get_path_quality(g_ctx.cnx,
                g_ctx.subflows[i].picoquicPathId, &pq) != 0) {
            // §Q-LOSS-DEMOTE: 查詢失敗時 rttMs/lossPercent 凍結為舊值
            // （2026-07-06 事故中 zombie 的 RTT 卡在 570ms 十二分鐘）。
            // 首次越過 3s 過期線時印一次診斷（100ms tick，窗口判斷即可）。
            if (g_ctx.subflows[i].statsUpdatedUs != 0 &&
                (now - g_ctx.subflows[i].statsUpdatedUs) > 3000000 &&
                (now - g_ctx.subflows[i].statsUpdatedUs) <
                    3000000 + STATS_UPDATE_INTERVAL_US * 2) {
                Limelog("[VIPLE-MPQUIC] §Q-LOSS-DEMOTE: subflow %d (if %d) "
                        "path quality stats stale >3s (query failing) — "
                        "rtt/loss values frozen\n",
                        g_ctx.subflows[i].id,
                        g_ctx.subflows[i].interfaceIndex);
            }
            continue;
        }
        g_ctx.subflows[i].statsUpdatedUs = now;

        // pq.rtt is in microseconds (smoothed estimate)
        g_ctx.subflows[i].rttMs = (float)pq.rtt / 1000.0f;

        // Receive rate estimate is bytes/sec → Mbps (×8 bits, ÷1e6).
        // Uses receive_rate_estimate (measured incoming throughput) instead
        // of pacing_rate (BBR's theoretical send rate, unreliable on LAN).
        g_ctx.subflows[i].throughputMbps =
            (float)((double)pq.receive_rate_estimate * 8.0 / 1e6);

        // §5a.r5：選吞吐量最高的 active non-deleted path（= 實際載 video
        // 的路徑），記其 RTT 供 jitter reorder timeout 使用。
        if (g_ctx.subflows[i].active && !g_ctx.subflows[i].picoquicDeleted &&
            g_ctx.subflows[i].throughputMbps > maxThroughputMbps) {
            maxThroughputMbps = g_ctx.subflows[i].throughputMbps;
            videoPathRttMs = g_ctx.subflows[i].rttMs;
        }

        // §K.19: loss% 用 delta（本次 - 上次）而非累積值。
        // 累積值包含連線初期的暫態丟包，長期趨近穩定值但不反映
        // 當前路徑品質。每 STATS_UPDATE_INTERVAL_US（100ms）累積一次，
        // 夠多封包才換算成百分比（算法在 QuicLossPolicy.h）：
        //   §Q-LOSS-SPURIOUS：扣掉「判遺失後又被 ACK」的假丟包。
        //   §Q-LOSS-ACKONLY：純 ACK 封包等不到確認是正常的，分子分母都扣掉。
        {
            // §Q-LOSS-DEMOTE: 合格樣本（§Q-LOSS-WINDOW）的越檻
            // 計時。任一合格樣本低於門檻即歸零 → 等效「連續超標」，天然
            // 濾掉 ABR/BBR 探測造成的秒級 loss 尖峰；樣本不足不改判。
            QUIC_SUBFLOW* lw = &g_ctx.subflows[i];
            if (lw->lossWinStartUs == 0) {
                lw->lossWinStartUs = now;
                lw->lossWinRxStart = lw->pktsRecv;
            }
            float winPct = 0.0f;
            if (quicLossWindowUpdate(&lw->lossWin, pq.sent, pq.lost, pq.spurious_losses,
                                     lw->ackOnlyUnjudged, &lw->lossPercent, &winPct)) {
                // §Q-LOSS-RXCHECK（2026-11-03）：這裡的 loss 是 client「送出」的封包。當時量到的 40～70%，封包其實都到了
                // （server 的 pqRecv 與 client 的 pqSent 幾乎一樣）；純 ACK 被記成遺失的部分由 §Q-LOSS-ACKONLY 從算式排除。結果每 10～40 秒把好好的乙太網路降級、影像換到 Wi-Fi，
                // server 每次換路都連發 10 秒 IDR（§Q-FAILOVER-IDR-LOOP），畫面「糊→清晰→糊」不停。
                // 真正的 zombie（2026-07-06：大流量 UDP 77～100% 丟）下行一定跟著垮；所以這條路徑收影像的
                // 速率還在基準的一半以上，上行的 loss 就不影響影像、不武裝降級。基準太小（不是影像
                // 路徑、或剛促升還沒建立）時照舊規則。
                uint64_t winUs = now - lw->lossWinStartUs;
                float rxRate = winUs > 0
                    ? (float)((double)(lw->pktsRecv - lw->lossWinRxStart) * 1e6 / (double)winUs)
                    : 0.0f;
                bool rxHealthy = lw->rxRateBase >= LOSS_RX_MIN_PPS &&
                                 rxRate >= lw->rxRateBase * LOSS_RX_HEALTHY_FRAC;
                bool lossHigh = winPct >= LOSS_DEMOTE_PCT;
                if (lossHigh && !rxHealthy) {
                    if (lw->lossBadSinceUs == 0)
                        lw->lossBadSinceUs = now;
                } else {
                    if (lossHigh && (lw->lossRxSkipLogUs == 0 || now - lw->lossRxSkipLogUs >= 10000000ull)) {
                        lw->lossRxSkipLogUs = now;
                        Limelog("[VIPLE-MPQUIC] §Q-LOSS-RXCHECK: subflow %d (if %d) send loss=%.1f%% but "
                                "downstream healthy (rx %.0f pkt/s, base %.0f) — not demoting\n",
                                lw->id, lw->interfaceIndex, winPct, rxRate, lw->rxRateBase);
                    }
                    lw->lossBadSinceUs = 0;
                }
                // 基準只用「沒有疑似壞掉」的視窗更新，避免被垮掉的下行拉低
                if (!lossHigh || rxHealthy) {
                    lw->rxRateBase = lw->rxRateBase <= 0.0f
                        ? rxRate
                        : lw->rxRateBase * 0.7f + rxRate * 0.3f;
                }
                lw->lossWinStartUs = 0;
            }

            g_ctx.subflows[i].pqSentTotal = pq.sent;
            g_ctx.subflows[i].pqLostTotal = pq.lost;
            g_ctx.subflows[i].pqTimerLosses = pq.timer_losses;
            g_ctx.subflows[i].pqSpuriousLosses = pq.spurious_losses;
        }

        // Surface byte counters too so health monitor can see fresh activity
        g_ctx.subflows[i].bytesSent = pq.bytes_sent;
        g_ctx.subflows[i].bytesRecv = pq.bytes_received;
    }

    // §5a.r5：只在有實際載 video 的 path（吞吐 > 1 Mbps）時，用該路徑 RTT
    // 更新 jitter reorder timeout；否則保留前值（從未設定時 quicJitterInsert
    // fallback 到 10ms floor）。避免閒置 standby 的高 RTT 污染 reorder 等待。
    if (maxThroughputMbps > 1.0f) {
        g_ctx.jitterReorderRttUs = (uint32_t)(videoPathRttMs * 1000.0f);
    }

    // §Q-PERF.6: reorderPercent 從未被寫入（overlay 恆顯示 0）。reorder
    // 是 flow 級訊號（jitter buffer 量到的），無法歸因單一 path——掛在
    // 實際載 video 的路徑上（其餘 path 維持 0），用 delta 算瞬時值。
    {
        static uint64_t prevReordered = 0, prevDelivered = 0;
        QUIC_JITTER_BUF* vjb = &g_jitterBufs[QUIC_FLOW_VIDEO];
        uint64_t dReordered = vjb->reordered - prevReordered;
        uint64_t dDelivered = vjb->delivered - prevDelivered;
        prevReordered = vjb->reordered;
        prevDelivered = vjb->delivered;
        if (maxThroughputMbps > 1.0f && dDelivered > 0) {
            float rp = (float)((double)dReordered / (double)dDelivered * 100.0);
            for (int i = 0; i < g_ctx.subflowCount; i++) {
                bool isVideoPath = (g_ctx.subflows[i].active &&
                                    !g_ctx.subflows[i].picoquicDeleted &&
                                    g_ctx.subflows[i].throughputMbps >= maxThroughputMbps);
                g_ctx.subflows[i].reorderPercent = isVideoPath ? rp : 0.0f;
            }
        }
    }
}

// §CELL-CAP：計量路徑用量上限（IO 執行緒、持 picoquicMutex，排在 quicUpdatePathStats 之後——
// bytesSent/bytesRecv 已被 picoquic 的逐路徑累計值更新過）。到上限就關掉那條路：
// 先走既有 INACTIVE 序列（active=false＋backup＋failoverCallback），再 picoquic_abandon_path
// 讓 picoquic 把路徑退場（host 收到 PATH_ABANDON 就不再往這條送；只標 backup 的話 dup 場次
// 會被 host latch 成 standby 繼續送關鍵幀與聲音，上限關不乾淨）。這場不再重連靠
// g_ctx.cappedIfs（quicAddSubflowImpl 開頭擋）＋ cellCapClosed（復活迴圈跳過）。
// 只剩這條活著時不關（串流會斷），改只提示一次。判斷本身在 QuicDup.h 的 quicCellCapAction。
static void quicEnforceCellCaps(void) {
    if (g_ctx.cellCapBytes == 0 || g_ctx.cnx == NULL) {
        return;
    }
    for (int i = 0; i < g_ctx.subflowCount; i++) {
        QUIC_SUBFLOW* sf = &g_ctx.subflows[i];
        if (!sf->metered || sf->cellCapClosed || sf->picoquicDeleted || !sf->active) {
            continue;
        }
        uint64_t used = sf->bytesSent + sf->bytesRecv;
        if (used < sf->bytesSent) {
            used = UINT64_MAX;  // 加法溢位飽和（理論上到不了）
        }
        bool onlyLive = true;
        for (int j = 0; j < g_ctx.subflowCount; j++) {
            const QUIC_SUBFLOW* other = &g_ctx.subflows[j];
            if (j != i && other->active && !other->picoquicDeleted && !other->cellCapClosed) {
                onlyLive = false;
                break;
            }
        }
        const int action = quicCellCapAction(used, g_ctx.cellCapBytes, onlyLive,
                                             g_ctx.cellHadNonMetered);
        if (action == QUIC_CELL_CAP_ACTION_NONE) {
            continue;
        }
        if (action == QUIC_CELL_CAP_ACTION_NOTIFY_ONLY) {
            if (!sf->cellCapNotified) {
                sf->cellCapNotified = true;
                Limelog("[VIPLE-MPQUIC] §CELL-CAP: '%s' (if %d) used %llu bytes at the cap %llu "
                        "but it is the only live path - not closing, notifying once\n",
                        sf->name, sf->interfaceIndex,
                        (unsigned long long)used, (unsigned long long)g_ctx.cellCapBytes);
                if (ListenerCallbacks.displayTransientMessage != NULL) {
                    ListenerCallbacks.displayTransientMessage(
                        "cellcap_only_path");
                }
            }
            continue;
        }
        // 到上限且還有別條活著：關掉這條、這場不再重連
        sf->cellCapClosed = true;
        if (g_ctx.cappedIfCount < QUIC_MAX_SUBFLOWS) {
            g_ctx.cappedIfs[g_ctx.cappedIfCount++] = sf->interfaceIndex;
        }
        Limelog("[VIPLE-MPQUIC] §CELL-CAP: '%s' (if %d) reached the cap "
                "(%llu/%llu bytes) - closing this path for the rest of the session\n",
                sf->name, sf->interfaceIndex,
                (unsigned long long)used, (unsigned long long)g_ctx.cellCapBytes);
        if (ListenerCallbacks.displayTransientMessage != NULL) {
            ListenerCallbacks.displayTransientMessage(
                "cellcap_closed");
        }
        sf->active = false;
        sf->lastInactiveAtUs = picoquic_current_time();
        quicSetPathStatusTracked(sf, picoquic_path_status_backup);
        if (g_ctx.failoverCallback != NULL) {
            g_ctx.failoverCallback(sf->id, sf->interfaceIndex, false, g_ctx.failoverContext);
        }
        // path 0 的 abandon 在 picoquic 內部會先找替代路徑頂 slot 0（quicctx.c picoquic_demote_path），
        // 找不到會直接關連線——只在別條 picoquic 路徑查得到時才 abandon 它，其餘直接 abandon。
        bool abandonOk = true;
        if (sf->picoquicPathId == 0) {
            abandonOk = false;
            for (int j = 0; j < g_ctx.subflowCount && !abandonOk; j++) {
                const QUIC_SUBFLOW* other = &g_ctx.subflows[j];
                picoquic_path_quality_t pq;
                if (j != i && other->active && !other->picoquicDeleted && !other->cellCapClosed &&
                    picoquic_get_path_quality(g_ctx.cnx, other->picoquicPathId, &pq) == 0) {
                    abandonOk = true;
                }
            }
        }
        if (abandonOk) {
            const int r = picoquic_abandon_path(g_ctx.cnx, sf->picoquicPathId, 0, picoquic_current_time());
            if (r != 0) {
                Limelog("[VIPLE-MPQUIC] §CELL-CAP: abandon path %llu failed (%d); "
                        "path stays inactive\n",
                        (unsigned long long)sf->picoquicPathId, r);
            }
        }
    }
}

// ── Path health monitoring ──────────────────────────────────
// Detect dead paths via increasing RTT or missing responses

// §Q-STANDBY-REGAIN: 介面優先等級（越小越優先載視訊）。
// 沿用 §Q-VPN-LAST 哲學：實體有線 > WiFi > 其他 > VPN(overlay)。
static int quicIfTypeRank(int type) {
    switch (type) {
        case LC_NETIF_TYPE_ETHERNET: return 0;
        case LC_NETIF_TYPE_WIFI:     return 1;
        case LC_NETIF_TYPE_VPN:      return 3;
        default:                     return 2;  // cellular/other
    }
}

// §Q-STANDBY-REGAIN: 剛 regain 的介面在 flap 視窗內又死亡 → 退避計數，
// 下次駐留時間加倍，防止不穩介面造成 regain/failover ping-pong。
// §Q-REGAIN-BREAKER：達 REGAIN_FLAP_MAX → 斷路 5 分鐘（REGAIN 與
// INACTIVE-REVIVE 都停），防止「ICMP 通但 QUIC 不通」的路徑被反覆
// 重升造成 server 端 PATH-SWITCH + IDR 風暴（round 4 實測）。
static void quicNoteRegainFlap(int ifIdx, uint64_t now) {
    if (g_ctx.lastRegainIf >= 0 && ifIdx == g_ctx.lastRegainIf &&
        g_ctx.lastRegainTime > 0 &&
        (now - g_ctx.lastRegainTime) <
            (uint64_t)REGAIN_FLAP_WINDOW_S * 1000000 &&
        g_ctx.regainFlapCount < REGAIN_FLAP_MAX) {
        g_ctx.regainFlapCount++;
        Limelog("[VIPLE-MPQUIC] §Q-STANDBY-REGAIN: if %d died %.1fs after "
                "regain — flap backoff %d (next dwell %ds)\n",
                ifIdx, (float)(now - g_ctx.lastRegainTime) / 1e6f,
                g_ctx.regainFlapCount,
                REGAIN_HEALTH_S << g_ctx.regainFlapCount);

        // §Q-BREAKER-ESC 2026-07-06：曾跳閘過的同一介面，單次 flap 即再
        // 斷路（期滿後不必再付 3 次停格才重新斷路）；暫停時長 300s×4^(n-1)
        // 上限 1800s。原本 300s 到期 flapCount 歸零，同一顆壞介面每 5-6
        // 分鐘重演「3 次 flap = 3 次停格 → 斷路」無限循環。
        {
            bool trip = (g_ctx.regainFlapCount >= REGAIN_FLAP_MAX) ||
                        (g_ctx.breakerTripCount > 0 &&
                         ifIdx == g_ctx.lastBreakerIf);
            bool suspended = (g_ctx.regainSuspendedUntil != 0 &&
                              now < g_ctx.regainSuspendedUntil);
            if (trip && !suspended) {
                g_ctx.breakerTripCount =
                    (ifIdx == g_ctx.lastBreakerIf)
                        ? g_ctx.breakerTripCount + 1 : 1;
                g_ctx.lastBreakerIf = ifIdx;
                g_ctx.lastBreakerTripTime = now;
                uint64_t suspendS = 300;
                for (int t = 1; t < g_ctx.breakerTripCount && suspendS < 1800; t++)
                    suspendS *= 4;
                if (suspendS > 1800) suspendS = 1800;
                g_ctx.regainSuspendedUntil = now + suspendS * 1000000ull;
                Limelog("[VIPLE-MPQUIC] §Q-REGAIN-BREAKER: if %d flapped "
                        "(flapCount=%d, trip #%d) — suspending regain/revive "
                        "for %llus (staying on current path)\n",
                        ifIdx, g_ctx.regainFlapCount, g_ctx.breakerTripCount,
                        (unsigned long long)suspendS);
            }
        }
    }
}

// §Q-STANDBY-REGAIN 2026-07-02: standby 路徑的自動回歸評估。
// 前提：呼叫端已確認 sf->keepAsStandby、sf->active（2026-07-06 起含
// slot 0——復活統一走 standby 之後 primary 也可能以 standby 身份回歸），
// 且存在至少一條健康 available 參考路徑（anyAliveRef）——即「failover
// 後恢復的路徑躺在 standby、次佳路徑載著視訊」的情境。
// 觸發條件（全部成立才動作）：
//   1. 健康駐留期滿（regainEligibleAt；flap 退避 ×2^regainFlapCount）
//   2. 所有健康 available 路徑的介面 rank 都嚴格比 sf 差
//      （同級或更優者存在 → 不動，避免同級雙網卡 ping-pong）
// 動作：升 sf 為 available、把 rank 較差的健康 available 路徑降回
// standby、清 failoverPromotedSlot（failover 結束，preferred path 回歸）。
// server 端收到 PATH_BACKUP frame 後（picoquic frames.c 無條件翻轉
// path_is_backup），§Q-PATH-SWITCH-STICKY 的健康檢查會判當前路徑
// backup=dead 而放行切換 → 視訊回到本路徑。單邊部署（新 client +
// 舊 server）即有效。
static void quicMaybeRegainStandby(QUIC_SUBFLOW* sf, int slot, uint64_t now) {
    // §Q-DUP：dup 路徑沒有 standby 身份（恢復直接 available），REGAIN 的
    // 「升自己、降別人」整組動作不適用——其他載著複本的路徑不可被降級。
    if (g_ctx.dupMode)
        return;
    // §Q-REGAIN-BREAKER：斷路中不評估
    if (g_ctx.regainSuspendedUntil != 0) {
        if (now < g_ctx.regainSuspendedUntil)
            return;
        g_ctx.regainSuspendedUntil = 0;   // 斷路期滿，重新開放
        g_ctx.regainFlapCount = 0;
        // §Q-BREAKER-ESC：breakerTripCount 刻意不歸零——期滿後同介面
        // 單次 flap 即再斷路，且暫停時長遞增（見 quicNoteRegainFlap）。
    }

    // flap 計數在最近一次 regain 存活滿視窗後歸零
    if (g_ctx.regainFlapCount > 0 && g_ctx.lastRegainTime > 0 &&
        (now - g_ctx.lastRegainTime) >
            (uint64_t)REGAIN_FLAP_WINDOW_S * 1000000) {
        g_ctx.regainFlapCount = 0;
    }

    // §Q-BREAKER-ESC forgiveness：斷路「之後」真的有一次 regain 且存活
    // 滿 flap 視窗才全赦。沒有 lastRegainTime > lastBreakerTripTime 這個
    // 條件，斷路期間沒有任何 regain、lastRegainTime 陳舊，會被視窗條件
    // 誤當「存活滿視窗」而立刻大赦。
    // §Q-BREAKER-FORGIVE-PROMOTE：只認跳閘介面本身的真 REGAIN 升級。
    if (g_ctx.breakerTripCount > 0 && g_ctx.lastPromoteRegainTime > 0 &&
        g_ctx.lastPromoteRegainIf == g_ctx.lastBreakerIf &&
        g_ctx.lastPromoteRegainTime > g_ctx.lastBreakerTripTime &&
        (now - g_ctx.lastPromoteRegainTime) >
            (uint64_t)REGAIN_FLAP_WINDOW_S * 1000000) {
        Limelog("[VIPLE-MPQUIC] §Q-BREAKER-ESC: if %d survived full flap "
                "window after breaker — forgiving trip history\n",
                g_ctx.lastBreakerIf);
        g_ctx.breakerTripCount = 0;
        g_ctx.lastBreakerIf = -1;
    }

    // 駐留武裝：進 standby 後第一次評估時設定（涵蓋 path-recovery 之外
    // 的 standby 來源，例如啟動時的 §Q-MP-STANDBY）。
    if (sf->regainEligibleAt == 0) {
        int backoff = g_ctx.regainFlapCount;
        // §Q-BREAKER-ESC：斷路期滿後的第一次嘗試直接用最大 dwell（80s）
        if (g_ctx.breakerTripCount > 0) backoff = REGAIN_FLAP_MAX;
        if (backoff > REGAIN_FLAP_MAX) backoff = REGAIN_FLAP_MAX;
        sf->regainEligibleAt = now +
            ((uint64_t)REGAIN_HEALTH_S << backoff) * 1000000;
        return;
    }
    if (now < sf->regainEligibleAt)
        return;

    // liveness（review 補強）：standby 路徑無應用流量、health check 跳過
    // stall 偵測，駐留計時器本身無法證明路徑活著——介面在駐留期內第二次
    // 斷線不會留下任何痕跡。要求 recovery thread 的 ICMP + 介面 up 檢查
    // 蓋章新鮮（掃描週期 10s，容忍漏一輪 → 25s），否則不升級，避免把死
    // 路徑升回 available 又把健康路徑降掉。
    if (sf->lastStandbyProbeOk == 0 ||
        (now - sf->lastStandbyProbeOk) > 25000000)
        return;

    // 所有健康 available 路徑的 rank 必須嚴格比 sf 差，且至少有一條
    // （全滅情境交給既有 §Q-DYN-STANDBY-ALIVE / §Q-MP-FAILOVER）。
    // 健康定義與呼叫端 anyAliveRef 一致：active、非 standby、未刪除、
    // 無連續 timeout、lastRecvTime 在 stall 門檻內。
    // §Q-RTT-PICK（2026-12-29）：同等級的路徑（例如兩條都是 VPN）原本永遠不歸隊，出事後就整場留在慢的那條。
    // 連續幾次探測都明顯比較快時，同等級也可以換回來。
    int myRank = quicIfTypeRank(sf->type);
    bool fasterPeer = sf->fasterProbes >= QUIC_RTT_PICK_PROBES;
    int worseRefs = 0;
    for (int j = 0; j < g_ctx.subflowCount; j++) {
        QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
        if (ref == sf || !ref->active || ref->keepAsStandby ||
            ref->picoquicDeleted)
            continue;
        if (ref->consecutiveTimeouts > 0 || ref->lastRecvTime == 0)
            continue;   // 不健康的 available 路徑不擋 regain，也不算
                        // worseRefs——死路徑交給 failover 邏輯處理
        uint64_t refStall = (uint64_t)(ref->rttMs * 5000.0f);
        if (refStall < 3000000) refStall = 3000000;
        if ((now - ref->lastRecvTime) >= refStall)
            continue;
        int refRank = quicIfTypeRank(ref->type);
        if (refRank < myRank || (refRank == myRank && !fasterPeer))
            return;     // 存在更優、或同級但沒有比較慢的健康 available 路徑 → 不動
        worseRefs++;
    }
    if (worseRefs == 0)
        return;

    // 升級自己回 available
    sf->keepAsStandby = false;
    sf->recoveryStandbyUntil = 0;
    sf->regainEligibleAt = 0;
    sf->fasterProbes = 0;
    quicResetSubflowHealthOnPromote(sf, now);
    quicSetPathStatusTracked(sf, picoquic_path_status_available);

    // 把 rank 較差的健康 available 路徑降回 standby
    int demoted = 0;
    for (int j = 0; j < g_ctx.subflowCount; j++) {
        QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
        if (ref == sf || !ref->active || ref->keepAsStandby ||
            ref->picoquicDeleted)
            continue;
        if (quicIfTypeRank(ref->type) > myRank ||
            (fasterPeer && quicIfTypeRank(ref->type) == myRank)) {
            ref->keepAsStandby = true;
            ref->regainEligibleAt = 0;
            ref->fasterProbes = 0;
            ref->lastStandbyProbeOk = 0;  // 新 standby episode，章重蓋
            quicSetPathStatusTracked(ref, picoquic_path_status_backup);
            demoted++;
        }
    }

    // failover 結束：同時解除 quicIsFailoverActive() 的 200ms jitter
    // timeout 鎖與 Fix L 的 ENet 繞道
    g_ctx.failoverPromotedSlot = -1;
    g_ctx.lastRegainTime = now;
    g_ctx.lastRegainIf = sf->interfaceIndex;
    g_ctx.lastPromoteRegainTime = now;
    g_ctx.lastPromoteRegainIf = sf->interfaceIndex;

    Limelog("[VIPLE-MPQUIC] §Q-STANDBY-REGAIN: subflow %d (if %d, slot %d, "
            "%s, RTT=%.1fms) promoted after healthy dwell — demoted %d "
            "lower-rank path(s), failover cleared (flapCount=%d)\n",
            sf->id, sf->interfaceIndex, slot,
            lcNetIfTypeName(sf->type),
            (sf->rttMs > 0) ? sf->rttMs : (float)sf->icmpRttMs,
            demoted, g_ctx.regainFlapCount);

    if (g_ctx.failoverCallback) {
        g_ctx.failoverCallback(sf->id, sf->interfaceIndex,
                               true, g_ctx.failoverContext);
    }
}

// §Q-DYN-STANDBY-RECOVER (ultrareview #4)：§Q-MP-DYN-STANDBY 因 RTT 超標降成
// standby 的路徑，RTT 降回 best + 一半門檻內就重新 available。原本這段寫在
// 健康檢查後段，但 active 的 standby 路徑在前面就 continue 了、到不了 →
// 同等級路徑（兩張乙太網路、Wi-Fi 配 Wi-Fi）一次 RTT 尖峰就整場卡 standby。
// 回傳 true＝已升回。
static bool quicDynStandbyTryRecover(QUIC_SUBFLOW* sf, int i, uint64_t now) {
    if (!sf->dynRttStandby || !sf->active || sf->rttMs <= 0 || i == 0)
        return false;
    float bestRttMs = -1.0f;
    for (int j = 0; j < g_ctx.subflowCount; j++) {
        QUIC_SUBFLOW* best = &g_ctx.subflows[j];
        if (j != i && best->active && !best->keepAsStandby &&
            !best->picoquicDeleted && best->rttMs > 0 &&
            best->consecutiveTimeouts == 0 &&
            best->lastRecvTime > 0 &&
            (now - best->lastRecvTime) < 2000000) {
            if (bestRttMs < 0 || best->rttMs < bestRttMs)
                bestRttMs = best->rttMs;
        }
    }
    if (bestRttMs <= 0)
        return false;
    float excess = sf->rttMs - bestRttMs;
    if (excess > ((float)DYN_STANDBY_RTT_EXCESS_MS / 2.0f))
        return false;
    // §Q-MP-WIFI-STANDBY guard v1.5.179: WiFi 在 Ethernet primary 仍活躍時不 promote。
    if (sf->type == LC_NETIF_TYPE_WIFI &&
        g_ctx.subflowCount > 0 &&
        g_ctx.subflows[0].type == LC_NETIF_TYPE_ETHERNET &&
        g_ctx.subflows[0].active && !g_ctx.subflows[0].keepAsStandby &&
        !g_ctx.subflows[0].picoquicDeleted &&
        g_ctx.subflows[0].consecutiveTimeouts == 0)
        return false;
    // §Q-PATH-RECOVERY-STANDBY: 寬限期內不 promote
    if (sf->recoveryStandbyUntil > 0 && now < sf->recoveryStandbyUntil)
        return false;
    // §REVIEW-1215 R090：不修——這裡沒有像其他升級點呼叫 quicResetSubflowHealthOnPromote。升回之後會不會被
    // 舊的 lastRecvTime 再判成停滯，要看 standby 期間這條路徑多久收到一次封包（IO 迴圈收到任何封包都會更新它；
    // 停滯門檻最低 3 秒）——要確認得抓一場有 §Q-MP-DYN-STANDBY 降級再升回的 log，看升回後有沒有緊接著 INACTIVE。
    // 補上重置會連帶清掉丟包觀察與 probation，改變 failover 的判定時序，要重跑網路回歸才知道有沒有副作用
    sf->keepAsStandby = false;
    sf->recoveryStandbyUntil = 0;
    quicSetPathStatusTracked(sf, picoquic_path_status_available);
    Limelog("[VIPLE-MPQUIC] §Q-MP-DYN-STANDBY: subflow %d (if %d) "
            "-> active (QUIC RTT=%.1fms, best=%.1fms, excess=%.1f recovered)\n",
            sf->id, sf->interfaceIndex, sf->rttMs, bestRttMs, excess);
    return true;
}

// §Q-STALL-FALLBACK（12-18）：一個方向的 QUIC 封包停住（例：某個方向只擋了 QUIC 的埠）時，picoquic 要等 30 秒的
// 閒置逾時才放棄，這段時間影像與輸入都卡在 QUIC 上。控制連線（ENet，另一個埠）還在收 host 的 ACK＝網路是通的、
// 只有 QUIC 死了：QUIC 連線滿 10 秒之後，6 秒完全沒收到 QUIC 封包、而 ENet 的
// ACK 在 2 秒內，就主動關掉 QUIC。關掉之後輸入與控制走 ENet；host 收到關閉（或自己用同一條規則判斷）就改用 UDP 送影像。
// ENet 也收不到 ACK＝整條網路斷了，交給原本的斷線流程
// §Q-STALL-DGRAM（12-18）：「沒收到 QUIC 封包」改成「沒收到 QUIC datagram」——見 stallLastDgramUs 的說明。
// 實際上靠的是影像：host 在靜止畫面也照幀率送（重複幀），音訊在沒有聲音時不送。已知限制：host 的影像真的停 6 秒以上
// （擷取或編碼器重建拖太久）而 ENet 還通時也會退回 UDP——串流照常、只是這場不再用 QUIC
#define QUIC_STALL_ARM_US        10000000
#define QUIC_STALL_FALLBACK_US    6000000
#define QUIC_STALL_ENET_FRESH_MS     2000
int ctrlEnetAckQuietMs(void);  // ControlStream.c

static bool quicCheckStallFallback(uint64_t now) {
    // 多連線場次（VR／2D §FLAT-ML）的影像不走 QUIC datagram，沒收到 datagram 不代表 QUIC 停了；server 端同樣排除
    if (g_ctx.isServer || g_ctx.ioDead || vrmlLinkCount() > 0 ||
        picoquic_get_cnx_state(g_ctx.cnx) != picoquic_state_ready) {
        g_ctx.stallReadySinceUs = 0;
        return false;
    }
    if (g_ctx.stallReadySinceUs == 0) {
        g_ctx.stallReadySinceUs = now;
        return false;
    }
    if (now - g_ctx.stallReadySinceUs < QUIC_STALL_ARM_US)
        return false;
    // 還沒收過 datagram 就從 ready 起算
    const uint64_t lastRx = g_ctx.stallLastDgramUs != 0 ? g_ctx.stallLastDgramUs : g_ctx.stallReadySinceUs;
    if (now <= lastRx || now - lastRx < QUIC_STALL_FALLBACK_US)
        return false;
    const int enetQuietMs = ctrlEnetAckQuietMs();
    if (enetQuietMs < 0 || enetQuietMs > QUIC_STALL_ENET_FRESH_MS) {
        // 媒體停了卻沒有退回：記下是哪個條件擋住（每 10 秒最多一行）
        if (now - g_ctx.stallLastDiagUs > 10000000) {
            g_ctx.stallLastDiagUs = now;
            Limelog("[VIPLE-MPQUIC] §Q-STALL-FALLBACK: no QUIC datagram for %llu ms but the ENet control connection "
                    "is quiet too (last ACK %d ms ago) - not falling back\n",
                    (unsigned long long)((now - lastRx) / 1000), enetQuietMs);
        }
        return false;
    }
    Limelog("[VIPLE-MPQUIC] §Q-STALL-FALLBACK: no QUIC datagram from the host for %llu ms while the ENet control "
            "connection is answering (last ACK %d ms ago) - closing QUIC, the stream continues over UDP\n",
            (unsigned long long)((now - lastRx) / 1000), enetQuietMs);
    g_ctx.stallReadySinceUs = 0;
    picoquic_close(g_ctx.cnx, 0);
    return true;
}

static void quicCheckPathHealth(void) {
    uint64_t now;

    if (!g_ctx.cnx)
        return;

    // §REVIEW-1215 R090：不修——健康檢查與統計（本函式、quicUpdatePathStats、REGAIN／loss 的各個時間戳）仍用
    // now - then 的無號相減，Windows 校時倒退時會把路徑誤判成停滯。全部換成 quicElapsedUs 不是單純更安全：例如這一行
    // 改成飽和相減後，時鐘大幅回撥會讓健康檢查整個停到時鐘追上為止；每一處都是 failover 門檻的一部分，要逐處決定
    // 回撥時的行為並重跑網路回歸。jitter buffer／FEC 那一半已經在 §Q-JITTER-CLOCK 處理
    now = picoquic_current_time();
    if (now - g_ctx.lastHealthCheck < HEALTH_CHECK_INTERVAL_US)
        return;
    g_ctx.lastHealthCheck = now;

    if (quicCheckStallFallback(now))
        return;

    // §Q-INPUT-DIAG: 彙總 QUIC input datagram 統計。每 5 秒看一次，有送失敗馬上寫，否則 30 秒一行
    {
        static uint64_t lastInputDiag = 0;
        const uint64_t sinceDiag = now - lastInputDiag;
        if ((sinceDiag > 30000000 && g_quicInputQueued > 0) || (sinceDiag > 5000000 && g_quicInputFailed > 0)) {
            int q = g_quicInputQueued;
            int f = g_quicInputFailed;
            g_quicInputQueued = 0;
            g_quicInputFailed = 0;
            Limelog("[VIPLE-MPQUIC] §Q-INPUT-DIAG: QUIC input queued=%d "
                    "failed=%d (last %us)\n", q, f,
                    lastInputDiag != 0 ? (unsigned)(sinceDiag / 1000000) : 0u);
            lastInputDiag = now;
        } else if (sinceDiag > 30000000) {
            lastInputDiag = now;
        }
    }

    for (int i = 0; i < g_ctx.subflowCount; i++) {
        QUIC_SUBFLOW* sf = &g_ctx.subflows[i];

        // 被 picoquic 永久刪除的 slot 不需要 health check
        if (sf->picoquicDeleted)
            continue;

        // §Q-MP-STANDBY: standby 路徑故意不接收應用資料，
        // 不做 stall 偵測（否則會被誤判為 inactive）。
        // 只要 picoquic 沒刪它，它就是活的。
        //
        // §Q-DYN-STANDBY-ALIVE 2026-05-27: 但要先檢查所有非 standby
        // 參考路徑是否都已死亡。若是，此 standby 路徑是唯一存活者，
        // 必須 promote 為 available，否則 server 無法送 video 到它。
        //
        // §Q-VPN-LAST 2026-05-27 (v1.5.171 實測修正)：VPN 路徑（Tailscale
        // 等）物理上常依賴主介面的網路堆疊。主介面死掉時，VPN 跟著失效，
        // 直到 VPN daemon 切到 WiFi 才恢復。所以 promote 順序：
        //   1. 先找非 VPN 的 standby（WiFi 等）
        //   2. 都沒有才促升 VPN standby
        // 若此 path 是 VPN，先掃描有沒有非 VPN 的 standby 候選，有 → skip。
        if (sf->keepAsStandby) {
            // §Q-REVIVE-STANDBY (Fix A4): 原本排除 slot 0（i > 0）——但復活
            // 統一走 standby 之後，slot 0 也可能以 standby 身份存在，全滅
            // 時必須能被促升，否則 last-resort 復活的 primary 永遠閒置。
            if (sf->active) {
                bool anyAliveRef = false;
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
                    if (j != i && ref->active && !ref->keepAsStandby &&
                        !ref->picoquicDeleted &&
                        ref->consecutiveTimeouts == 0 &&
                        ref->lastRecvTime > 0) {
                        // Fix M v1.5.194: 門檻對齊 stall detection 的
                        // stallThreshold（max(3s, 5×RTT)），而非 hardcoded
                        // 2 秒。2 秒在 LAN 上太激進，正常 jitter 就會觸發
                        // 假性 failover。
                        uint64_t refStallThreshold = (uint64_t)(ref->rttMs * 5000.0f);
                        if (refStallThreshold < 3000000) refStallThreshold = 3000000;
                        if ((now - ref->lastRecvTime) < refStallThreshold) {
                            anyAliveRef = true;
                            break;
                        }
                    }
                }
                // §Q-VPN-LAST：若此 path 是 VPN，先看有沒有非 VPN standby
                bool deferToNonVpn = false;
                if (!anyAliveRef && sf->type == LC_NETIF_TYPE_VPN) {
                    for (int j = 0; j < g_ctx.subflowCount; j++) {
                        QUIC_SUBFLOW* alt = &g_ctx.subflows[j];
                        if (j != i && alt->active && alt->keepAsStandby &&
                            !alt->picoquicDeleted &&
                            alt->type != LC_NETIF_TYPE_VPN) {
                            deferToNonVpn = true;
                            break;
                        }
                    }
                }
                if (!anyAliveRef && !deferToNonVpn) {
                    // 所有參考路徑都死了 → promote
                    sf->keepAsStandby = false;
                    sf->recoveryStandbyUntil = 0;
                    quicResetSubflowHealthOnPromote(sf, now);
                    quicSetPathStatusTracked(sf, picoquic_path_status_available);
                    // §Q-REVIVE-STANDBY (Fix A4): slot 0 本身是 preferred
                    // primary——促升自己不算 failover（設 0 會讓
                    // §Q-FALSE-POSITIVE-FAILBACK 與 quicIsFailoverActive()
                    // 語意錯亂）。
                    // §Q-DUP：一條斷、另一條還在收時不可進 failover 狀態
                    if (i > 0 && !g_ctx.dupMode)
                        g_ctx.failoverPromotedSlot = i;
                    Limelog("[VIPLE-MPQUIC] §Q-DYN-STANDBY-ALIVE: subflow %d "
                            "(if %d, slot %d, %s) → active (no valid reference "
                            "path — all others dead/stale, RTT=%.1fms)\n",
                            sf->id, sf->interfaceIndex, i,
                            (sf->type == LC_NETIF_TYPE_VPN) ? "VPN-fallback" : "non-VPN",
                            sf->rttMs);
                    // 不 continue — fall through 到正常 health check
                } else {
                    // §Q-STANDBY-REGAIN 2026-07-02: 有健康 available 參考
                    // 路徑存在時，standby 路徑原本到此直接 continue——
                    // 導致 failover 後恢復的 preferred path 永遠躺在
                    // standby（§Q-INTERFACE-FAILBACK 要求 !keepAsStandby、
                    // DYN-STANDBY 的 promote 分支也到不了）。2026-07-01
                    // 事故：視訊因此在高 loss VPN 上困 86 分鐘。
                    if (!quicDynStandbyTryRecover(sf, i, now))
                        quicMaybeRegainStandby(sf, i, now);
                    continue;
                }
            } else {
                // §Q-REVIVE-STANDBY (Fix A5): inactive 的 standby 路徑不再
                // continue——fall through 到下面的 re-activate 區塊
                // （lastRecvTime 新鮮時復活，維持 standby 身份）。
                // 其餘區塊皆以 sf->active 為閘，inactive 路徑不受影響。
            }
        }

        // Check if path has stalled (no data received for > 5x RTT or 3 seconds)
        uint64_t stallThreshold = (uint64_t)(sf->rttMs * 5000.0f);
        if (stallThreshold < 3000000) stallThreshold = 3000000; // min 3s

        bool stalled = sf->active && sf->lastRecvTime > 0 &&
                       (now - sf->lastRecvTime) > stallThreshold;

        // §MP-FAST-STALL 2026-09-30：正在大量收資料的路徑（上個統計週期
        // ≥ 1 Mbps，即載影像的那條）完全收不到 max(5×RTT, 1 s) 就算停滯，
        // 但只在有替代路徑時才縮短——60 fps 影像斷 1 s 已是明確的斷線證據，
        // 3 s 門檻讓 Steam Frame 斷路接手要 3.9～4.8 s。閒置／備援路徑與
        // 單路徑維持 3 s，避免 Wi-Fi 短暫空檔誤判。
        // 剛升級的路徑 3 s 內不套用（切換過渡期的短暫空檔不算斷線；M22 兩條
        // 路徑因此互相判死來回切了 30 s）。
        if (!stalled && sf->active && sf->lastRecvTime > 0 &&
            sf->throughputMbps >= 1.0f &&
            (sf->lastPromotedAtUs == 0 || (now - sf->lastPromotedAtUs) >= 3000000)) {
            uint64_t fastThreshold = (uint64_t)(sf->rttMs * 5000.0f);
            if (fastThreshold < 1000000) fastThreshold = 1000000;
            if ((now - sf->lastRecvTime) > fastThreshold) {
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    QUIC_SUBFLOW* alt = &g_ctx.subflows[j];
                    if (j == i || alt->picoquicDeleted)
                        continue;
                    // 替代路徑：3 s 內有收的活躍路徑，或 ICMP 探測新鮮的 standby
                    // （含已被降成 INACTIVE 的——斷線時 §Q-MP-FAILOVER 正是升級它；
                    // 備援路徑平常幾乎沒流量，只看收包會永遠不成立；M21 反向測試
                    // 因此退回 3 s 規則、接手 3.55 s）。
                    bool altAlive = (alt->active && alt->lastRecvTime > 0 &&
                                     (now - alt->lastRecvTime) < 3000000) ||
                        (alt->keepAsStandby && alt->lastStandbyProbeOk != 0 &&
                         (now - alt->lastStandbyProbeOk) < 25000000 &&
                         (alt->lastInactiveAtUs == 0 || (now - alt->lastInactiveAtUs) >= 10000000));
                    if (altAlive) {
                        stalled = true;
                        if (sf->consecutiveTimeouts == 0) {
                            Limelog("[VIPLE-MPQUIC] §MP-FAST-STALL: subflow %d (if %d) "
                                    "carried %.1f Mbps, nothing received for %.1fs while "
                                    "subflow %d is alive\n",
                                    sf->id, sf->interfaceIndex, sf->throughputMbps,
                                    (float)(now - sf->lastRecvTime) / 1e6f, alt->id);
                        }
                        break;
                    }
                }
            }
        }

        // §Q-LOSS-DEMOTE (2026-07-06 凍結事故)：zombie 準則。stall 偵測
        // 只看 lastRecvTime，而 IO 迴圈收到任一 UDP 封包（含 ACK/控制面
        // 零星封包）就刷新它——「ICMP 通、UDP 大流量死」的半死鏈路永遠
        // 不 INACTIVE（事故中 slot 0 卡 ACTIVE loss=100% 十二分鐘）。
        // loss 持續越檻（hold 4s；促升後 probation 內 2s）且存在替代路徑
        // （健康 available 或 probe 章新鮮的 standby——後者必含，否則
        // 「zombie primary + 只剩 standby」的事故場景永遠不降級）→ 走
        // 同一個 INACTIVE 序列。無替代路徑不降（爛路徑也比沒路徑好）。
        bool lossCritical = false;
        // §Q-DUP：loss 降級動作跳過（lossBadSinceUs 的武裝仍由統計迴圈做，
        // quicIsPrimaryPathUnhealthy 的控制面判定不受影響）。真的收不到才由
        // stall 準則標 INACTIVE，不因上行 loss 把還在載影像的路徑踢掉。
        if (!g_ctx.dupMode && sf->active && !stalled && sf->lossBadSinceUs != 0) {
            uint64_t hold = LOSS_DEMOTE_HOLD_US;
            if (sf->lastPromotedAtUs != 0 &&
                (now - sf->lastPromotedAtUs) < LOSS_PROBATION_US)
                hold /= 2;
            if ((now - sf->lossBadSinceUs) >= hold) {
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    QUIC_SUBFLOW* alt = &g_ctx.subflows[j];
                    if (j == i || alt->picoquicDeleted || !alt->active)
                        continue;
                    bool healthyAvail = !alt->keepAsStandby &&
                        alt->consecutiveTimeouts == 0 &&
                        alt->lastRecvTime > 0 &&
                        (now - alt->lastRecvTime) < 3000000;
                    bool freshStandby = alt->keepAsStandby &&
                        alt->lastStandbyProbeOk != 0 &&
                        (now - alt->lastStandbyProbeOk) < 25000000;
                    if (healthyAvail || freshStandby) {
                        lossCritical = true;
                        break;
                    }
                }
            }
        }

        if (stalled || lossCritical) {
            sf->consecutiveTimeouts++;
            if (lossCritical && !stalled && sf->consecutiveTimeouts == 1) {
                Limelog("[VIPLE-MPQUIC] §Q-LOSS-DEMOTE: subflow %d (if %d) "
                        "loss=%.1f%% sustained %.1fs with alternative path "
                        "available — demoting\n",
                        sf->id, sf->interfaceIndex, sf->lossPercent,
                        (float)(now - sf->lossBadSinceUs) / 1e6f);
            }

            if (sf->consecutiveTimeouts >= PROBE_TIMEOUT_THRESHOLD) {
                sf->active = false;
                sf->lastInactiveAtUs = now;  // §MP-FAST-STALL
                Limelog("[VIPLE-MPQUIC] Subflow %d (if %d) marked INACTIVE "
                        "(%d consecutive timeouts, last recv %.1fs ago)\n",
                        sf->id, sf->interfaceIndex,
                        sf->consecutiveTimeouts,
                        (float)(now - sf->lastRecvTime) / 1e6f);

                // §Q-STANDBY-REGAIN: 剛 regain 的介面又死 → flap 退避
                quicNoteRegainFlap(sf->interfaceIndex, now);

                if (g_ctx.failoverCallback) {
                    g_ctx.failoverCallback(sf->id, sf->interfaceIndex,
                                           false, g_ctx.failoverContext);
                }

                // §Q-MP-FAILBACK: 失效路徑降級為 backup，避免
                // picoquic 繼續往死路徑排程。
                quicSetPathStatusTracked(sf, picoquic_path_status_backup);

                // §Q-REVIVE-STANDBY (Fix A1): 狀態與旗標一致化——上面已把
                // picoquic status 設成 backup，但 keepAsStandby 原本留在
                // false：復活後 §5c guard 每 ~1ms 就把 status 翻回
                // available、§Q-INTERFACE-FAILBACK 也隨即放行，dwell 與
                // cwnd 暖身全被繞過（2026-07-06 三次停格事故根因）。補上
                // 旗標，讓復活統一走 §Q-STANDBY-REGAIN 的 dwell+liveness。
                // §Q-DUP：INACTIVE 後不再強制 standby——恢復收包時直接 available 回複本集。
                if (!g_ctx.dupMode) {
                    sf->keepAsStandby = true;
                    sf->regainEligibleAt = 0;     // 新 standby episode
                    sf->lastStandbyProbeOk = 0;   // 章重蓋
                }
                sf->lossBadSinceUs = 0;       // §Q-LOSS-DEMOTE 計時歸零

                // §Q-MP-FAILOVER: 主路徑失效 → 升級 standby 路徑頂上。
                //
                // §Q-FAILOVER-VPN-LAST 2026-05-27 (使用者洞察)：VPN 路徑
                // （Tailscale 等）物理上常依賴主介面的網路堆疊。主介面
                // 死掉時，VPN 也會跟著失效一段時間直到 VPN daemon 切到
                // 另一個底層介面（WiFi）才恢復。
                //
                // 所以升級優先順序：
                //   1. 非 VPN standby（WiFi 等）裡 RTT 最低的
                //   2. 若沒有非 VPN，才升級 VPN standby

                // §Q-MP-FAILOVER-DEDUP v1.5.196 Fix O：§Q-DYN-STANDBY-ALIVE
                // 可能在前一次 health check 就已 promote 了非 VPN 路徑
                // （例如 WiFi）。此時再 promote 另一條（尤其是 VPN）會
                // 導致 picoquic multipath scheduler 把 datagram 分流到
                // 死路徑上，造成 video frame shard 遺失 → 畫面凍結。
                //
                // 實測：v1.5.195 DYN-STANDBY-ALIVE promote WiFi 後，
                // FAILOVER 又 promote VPN（依賴已死 Ethernet 的 Tailscale）
                // → VPN shard 全丟 → IDR 無法組裝 → 畫面凍結 31 秒。
                bool alreadyHaveBackup = false;
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    if (j == i) continue;  // 跳過正在失效的 primary
                    QUIC_SUBFLOW* alt = &g_ctx.subflows[j];
                    if (alt->active && !alt->keepAsStandby &&
                        !alt->picoquicDeleted &&
                        alt->consecutiveTimeouts == 0) {
                        alreadyHaveBackup = true;
                        Limelog("[VIPLE-MPQUIC] §Q-MP-FAILOVER-DEDUP: "
                                "skip standby promotion — subflow %d "
                                "(if %d, slot %d) already active and "
                                "available\n",
                                alt->id, alt->interfaceIndex, j);
                        break;
                    }
                }

                int bestJ = -1;
                if (!alreadyHaveBackup) {
                float bestRttMs = 1e9f;
                bool preferNonVpn = true;

                for (int pass = 0; pass < 2 && bestJ < 0; pass++) {
                    for (int j = 0; j < g_ctx.subflowCount; j++) {
                        QUIC_SUBFLOW* candidate = &g_ctx.subflows[j];
                        if (!candidate->keepAsStandby ||
                            !candidate->active ||
                            candidate->picoquicDeleted)
                            continue;
                        bool isVpn = (candidate->type == LC_NETIF_TYPE_VPN);
                        // Pass 0: only non-VPN; Pass 1: VPN-fallback
                        if (preferNonVpn && pass == 0 && isVpn) continue;
                        if (pass == 1 && !isVpn) continue;

                        float effRtt = (candidate->rttMs > 0)
                            ? candidate->rttMs
                            : (float)candidate->icmpRttMs;
                        if (effRtt < bestRttMs) {
                            bestRttMs = effRtt;
                            bestJ = j;
                        }
                    }
                }

                if (bestJ >= 0) {
                    QUIC_SUBFLOW* candidate = &g_ctx.subflows[bestJ];
                    candidate->keepAsStandby = false;
                    candidate->recoveryStandbyUntil = 0; // failover 覆蓋 recovery grace

                    // §Q-MP-FAILOVER-GRACE: 重置 health check 計時器，
                    // 給新升級路徑足夠時間（≥ stallThreshold 3 秒）開始
                    // 接收 server 資料，避免下次 health check 因為
                    // lastRecvTime 來自路徑建立時（~250 秒前）而立即
                    // 判定 INACTIVE。
                    quicResetSubflowHealthOnPromote(candidate, now);

                    quicSetPathStatusTracked(candidate,
                                             picoquic_path_status_available);
                    // §REVIEW-1213 H25：促升的是 slot 0（primary 回歸）就清成
                    // -1，不記成 failover，見 QuicFailoverPolicy.h。
                    // §Q-DUP：健康路徑都在載複本，不進 failover 狀態。
                    if (!g_ctx.dupMode)
                        g_ctx.failoverPromotedSlot =
                            quicFailoverSlotAfterPromote(bestJ);
                    Limelog("[VIPLE-MPQUIC] §Q-MP-FAILOVER: promoted "
                            "standby subflow %d (if %d, slot %d, %s, "
                            "RTT=%.1fms) to available (primary if %d "
                            "failed)\n",
                            candidate->id,
                            candidate->interfaceIndex, bestJ,
                            (candidate->type == LC_NETIF_TYPE_VPN)
                                ? "VPN-fallback" : "non-VPN",
                            bestRttMs,
                            sf->interfaceIndex);
                    if (g_ctx.failoverCallback) {
                        g_ctx.failoverCallback(
                            candidate->id,
                            candidate->interfaceIndex,
                            true, g_ctx.failoverContext);
                    }
                }
                } // §Q-MP-FAILOVER-DEDUP: end of !alreadyHaveBackup

                // §Q-MP-SECONDARY-FAILOVER v1.5.196 Fix O：非 primary 的
                // 已 promote 路徑也可能失效（例如 WiFi 在 failover 後停
                // 止接收資料）。若所有 non-standby 路徑都死了，嘗試
                // promote 剩餘的 standby（如果有的話）。
                //
                // 注意：這是安全網。§Q-MP-FAILOVER（上面）只搜尋
                // keepAsStandby 候選；§Q-MP-EMERGENCY-PROMOTE 只在
                // picoquic 刪除 path 時觸發。當 health check 把一條
                // 已 promote 的非 primary 路徑標記 INACTIVE 時，兩者
                // 都不會觸發二次 failover。
                if (i > 0 && bestJ < 0 && !alreadyHaveBackup) {
                    int activeAvailCount = 0;
                    for (int j = 0; j < g_ctx.subflowCount; j++) {
                        QUIC_SUBFLOW* alt = &g_ctx.subflows[j];
                        if (alt->active && !alt->keepAsStandby &&
                            !alt->picoquicDeleted)
                            activeAvailCount++;
                    }
                    if (activeAvailCount == 0) {
                        // 所有 available 路徑都死了 → 嘗試 promote standby
                        int secBestJ = -1;
                        float secBestRtt = 1e9f;
                        for (int pass = 0; pass < 2 && secBestJ < 0; pass++) {
                            for (int j = 0; j < g_ctx.subflowCount; j++) {
                                QUIC_SUBFLOW* cand = &g_ctx.subflows[j];
                                if (!cand->keepAsStandby || !cand->active ||
                                    cand->picoquicDeleted)
                                    continue;
                                bool isVpn = (cand->type == LC_NETIF_TYPE_VPN);
                                if (pass == 0 && isVpn) continue;
                                if (pass == 1 && !isVpn) continue;
                                float eff = (cand->rttMs > 0)
                                    ? cand->rttMs : (float)cand->icmpRttMs;
                                if (eff < secBestRtt) {
                                    secBestRtt = eff;
                                    secBestJ = j;
                                }
                            }
                        }
                        if (secBestJ >= 0) {
                            QUIC_SUBFLOW* cand = &g_ctx.subflows[secBestJ];
                            cand->keepAsStandby = false;
                            cand->recoveryStandbyUntil = 0;
                            quicResetSubflowHealthOnPromote(cand, now);
                            quicSetPathStatusTracked(cand,
                                picoquic_path_status_available);
                            // §REVIEW-1213 H25：slot 0 回歸不算 failover。
                            // §Q-DUP：同上，不進 failover 狀態。
                            if (!g_ctx.dupMode)
                                g_ctx.failoverPromotedSlot =
                                    quicFailoverSlotAfterPromote(secBestJ);
                            Limelog("[VIPLE-MPQUIC] §Q-MP-SECONDARY-"
                                    "FAILOVER: all available paths dead"
                                    " — promoting standby subflow %d "
                                    "(if %d, slot %d, %s, RTT=%.1fms)"
                                    "\n",
                                    cand->id, cand->interfaceIndex,
                                    secBestJ,
                                    (cand->type == LC_NETIF_TYPE_VPN)
                                        ? "VPN" : "non-VPN",
                                    secBestRtt);
                        }
                    }
                }
            }
        } else if (sf->active) {
            sf->consecutiveTimeouts = 0;
        }

        // §Q-MP-DYN-STANDBY: 動態 RTT 監測——若某路徑 QUIC RTT 超過
        // 最快路徑 + STANDBY_RTT_EXCESS_MS，改為 standby 避免 jitter
        // buffer timeout（10ms）被高 RTT 路徑拖垮。
        // 恢復條件：RTT 降回閾值 50% 以下（滯後，防抖動）。
        // §Q-DUP：整段（含 Wi-Fi re-demote、VPN re-demote）跳過——dup 的等待窗
        // 改由量到的雙路 lag 決定，慢的那條不降級、照樣載複本先到先用。
        if (!g_ctx.dupMode && sf->active && sf->rttMs > 0 && i > 0) {
            // 找最快的 non-standby active path（通常是 slot 0）
            // §Q-DYN-STANDBY-ALIVE 2026-05-27: 排除已超時或近期無收到
            // 資料的路徑。死亡路徑保留快取的低 RTT（如乙太網路 0.5ms），
            // 會把存活的 WiFi 路徑（5.3ms）誤判為「excess > 3ms」而踢成
            // standby，導致 failover 時唯一存活路徑被停用 → 影像凍結。
            // 加入 consecutiveTimeouts==0 + lastRecvTime 2 秒新鮮度檢查。
            float bestRttMs = -1.0f;
            for (int j = 0; j < g_ctx.subflowCount; j++) {
                QUIC_SUBFLOW* best = &g_ctx.subflows[j];
                if (j != i && best->active && !best->keepAsStandby &&
                    !best->picoquicDeleted && best->rttMs > 0 &&
                    best->consecutiveTimeouts == 0 &&
                    best->lastRecvTime > 0 &&
                    (now - best->lastRecvTime) < 2000000) {
                    if (bestRttMs < 0 || best->rttMs < bestRttMs)
                        bestRttMs = best->rttMs;
                }
            }
            if (bestRttMs > 0) {
                float excess = sf->rttMs - bestRttMs;
                if (!sf->keepAsStandby &&
                    excess > (float)DYN_STANDBY_RTT_EXCESS_MS) {
                    // §Q-DYN-STANDBY-FAILOVER-GUARD v1.5.181: Ethernet primary
                    // dead/stale → 不降級任何 active path。failover 期間所有
                    // active path 都珍貴，即使 RTT 較高也保留冗餘。避免 server
                    // 收到 PATH_STATUS=backup 後失去 fallback path →
                    // §Q-STALE 死亡螺旋 → video 永久停止。
                    int ethernetDead = 0;
                    if (g_ctx.subflowCount > 0 &&
                        g_ctx.subflows[0].type == LC_NETIF_TYPE_ETHERNET &&
                        (!g_ctx.subflows[0].active ||
                         g_ctx.subflows[0].consecutiveTimeouts > 0 ||
                         g_ctx.subflows[0].picoquicDeleted ||
                         (g_ctx.subflows[0].lastRecvTime > 0 &&
                          (now - g_ctx.subflows[0].lastRecvTime) > 2000000))) {
                        ethernetDead = 1;
                        // §REVIEW-1103：slot 0 掉過之後永遠不會復活（failback 會在別的 slot 重建同一張網卡），
                        // 只看 slot 0 會讓 ethernetDead 整場成立、動態 standby 降級整場停用。
                        // 同一張乙太網卡在別的 slot 有活的路徑，就當乙太網路還活著。
                        for (int ei = 1; ei < g_ctx.subflowCount; ei++) {
                            const QUIC_SUBFLOW* es = &g_ctx.subflows[ei];
                            if (es->interfaceIndex == g_ctx.subflows[0].interfaceIndex &&
                                es->active && !es->picoquicDeleted &&
                                es->consecutiveTimeouts == 0 &&
                                es->lastRecvTime > 0 &&
                                (now - es->lastRecvTime) <= 2000000) {
                                ethernetDead = 0;
                                break;
                            }
                        }
                    }
                    // Fix N v1.5.195: state-transition log。failover 期間
                    // 每 500ms 重複印同一訊息無意義，改為只在狀態變化時印。
                    {
                        static int prevGuardState = -1;
                        if (ethernetDead != prevGuardState) {
                            if (ethernetDead) {
                                Limelog("[VIPLE-MPQUIC] §Q-DYN-STANDBY-FAILOVER-GUARD: "
                                        "Ethernet primary dead — suppressing non-primary "
                                        "standby demotion (subflow %d, if %d, "
                                        "RTT=%.1fms, best=%.1fms, excess=%.1f)\n",
                                        sf->id, sf->interfaceIndex,
                                        sf->rttMs, bestRttMs, excess);
                            } else {
                                Limelog("[VIPLE-MPQUIC] §Q-DYN-STANDBY-FAILOVER-GUARD: "
                                        "Ethernet primary alive — resuming normal "
                                        "standby demotion\n");
                            }
                            prevGuardState = ethernetDead;
                        }
                    }
                    if (ethernetDead) {
                        // 不降級：保留所有 active path
                    } else {
                    sf->keepAsStandby = true;
                    quicSetPathStatusTracked(sf, picoquic_path_status_backup);
                    sf->dynRttStandby = true;  // §Q-DYN-STANDBY-RECOVER
                    Limelog("[VIPLE-MPQUIC] §Q-MP-DYN-STANDBY: subflow %d (if %d) "
                            "→ standby (QUIC RTT=%.1fms, best=%.1fms, "
                            "excess=%.1f > %dms)\n",
                            sf->id, sf->interfaceIndex,
                            sf->rttMs, bestRttMs, excess,
                            DYN_STANDBY_RTT_EXCESS_MS);
                    }
                }
                // RTT 恢復（50% 滯後）改在前面 standby 分支的
                // quicDynStandbyTryRecover() 做——這裡 keepAsStandby 的 active
                // 路徑永遠到不了（§Q-DYN-STANDBY-RECOVER）。
            }

            // §Q-MP-WIFI-STANDBY re-demote v1.5.179: Failover 曾升級 WiFi 為 active，
            // 但 Ethernet primary 已復原 → 把 WiFi 重新降為 standby。
            // 條件：WiFi 目前是 active（keepAsStandby==false）、Ethernet primary 活躍
            // 且最近 2 秒內有收到封包（確認是真的活著不是剛 re-activate 的空殼）。
            if (!sf->keepAsStandby &&
                sf->type == LC_NETIF_TYPE_WIFI &&
                g_ctx.subflowCount > 0 &&
                g_ctx.subflows[0].type == LC_NETIF_TYPE_ETHERNET &&
                g_ctx.subflows[0].active && !g_ctx.subflows[0].keepAsStandby &&
                !g_ctx.subflows[0].picoquicDeleted &&
                g_ctx.subflows[0].consecutiveTimeouts == 0 &&
                g_ctx.subflows[0].lastRecvTime > 0 &&
                (now - g_ctx.subflows[0].lastRecvTime) < 2000000) {
                sf->keepAsStandby = true;
                quicSetPathStatusTracked(sf, picoquic_path_status_backup);
                Limelog("[VIPLE-MPQUIC] §Q-MP-WIFI-STANDBY: subflow %d (if %d) "
                        "→ re-standby (WiFi, Ethernet primary recovered)\n",
                        sf->id, sf->interfaceIndex);
            }

            // §Q-VPN-REDEMOTE 2026-07-02: §Q-MP-WIFI-STANDBY re-demote 的
            // 一般化。failover 曾把 VPN 升為 available，但健康的非 VPN
            // available 路徑已存在——可能在任意 slot（2026-07-01 事故中
            // 乙太網路恢復在新 slot，只看 slot 0 的規則管不到）→ 把 VPN
            // 降回 standby，恢復「VPN 只當備援」不變式。這是
            // §Q-STANDBY-REGAIN 的 safety net。
            if (!sf->keepAsStandby && sf->type == LC_NETIF_TYPE_VPN) {
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
                    if (j != i && ref->active && !ref->keepAsStandby &&
                        !ref->picoquicDeleted &&
                        ref->type != LC_NETIF_TYPE_VPN &&
                        ref->consecutiveTimeouts == 0 &&
                        ref->lastRecvTime > 0 &&
                        (now - ref->lastRecvTime) < 2000000) {
                        sf->keepAsStandby = true;
                        sf->regainEligibleAt = 0;
                        sf->lastStandbyProbeOk = 0;  // 新 standby episode
                        quicSetPathStatusTracked(sf, picoquic_path_status_backup);
                        if (g_ctx.failoverPromotedSlot == i)
                            g_ctx.failoverPromotedSlot = -1;
                        Limelog("[VIPLE-MPQUIC] §Q-VPN-REDEMOTE: subflow %d "
                                "(if %d) → re-standby (VPN, healthy non-VPN "
                                "path if %d available)\n",
                                sf->id, sf->interfaceIndex,
                                ref->interfaceIndex);
                        break;
                    }
                }
            }
        }

        // Re-activate a previously dead path if picoquic reports it alive.
        // §Q-REVIVE-STANDBY (Fix A5): 復活一律以 standby 身份回歸。原
        // §Q-MP-FAILBACK「slot 0 復活即立刻降級 failover 路徑、自己升回
        // available」已移除——那條路完全不查 dwell/breaker/cwnd 暖身，
        // 半死鏈路（ICMP 通、UDP 大量丟包）每 ~10s 就被切回一次，每次
        // 3 秒視訊斷糧（2026-07-06 三次停格事故）。回歸統一由
        // quicMaybeRegainStandby 的 dwell + liveness 決定。這裡同時是
        // 「inactive 但旗標為 false」漏網來源（如 IO 迴圈封包驅動復活）
        // 的防禦網。
        // 停用之後要真的又收到東西才算。§MP-FAST-STALL 約 1 秒就停用，這裡看的是 3 秒：
        // 只看新不新的話，每一輪檢查都會停用、馬上又啟用，一直翻到滿 3 秒為止。
        if (!sf->active && sf->lastRecvTime > sf->lastInactiveAtUs &&
            (now - sf->lastRecvTime) < stallThreshold) {
            sf->active = true;
            sf->consecutiveTimeouts = 0;
            // §Q-DUP：恢復路徑直接 available（不經 standby dwell），立即回複本集。
            if (!sf->keepAsStandby && !g_ctx.dupMode) {
                sf->keepAsStandby = true;
                sf->regainEligibleAt = 0;
                sf->lastStandbyProbeOk = 0;
            }
            quicSetPathStatusTracked(sf, (g_ctx.dupMode && !sf->meteredStandby)
                    ? picoquic_path_status_available
                    : picoquic_path_status_backup);
            Limelog("[VIPLE-MPQUIC] Subflow %d (if %d) re-activated %s\n",
                    sf->id, sf->interfaceIndex,
                    g_ctx.dupMode ? (sf->meteredStandby ? "directly standby (§CELL-BIND)"
                                                        : "directly available (§Q-DUP)")
                                  : "into standby (promotion gated by REGAIN)");

            if (g_ctx.failoverCallback) {
                g_ctx.failoverCallback(sf->id, sf->interfaceIndex,
                                       true, g_ctx.failoverContext);
            }
        }

        // §Q-FALSE-POSITIVE-FAILBACK v1.5.194 Fix M：
        // DYN-STANDBY-ALIVE 可能在 primary 短暫 stale 時觸發假性
        // failover（設定 failoverPromotedSlot），但 primary 實際上仍然
        // 健康（active、無 timeout、lastRecvTime 新鮮）。此時 §Q-MP-FAILBACK
        // 不會觸發（因為 slot 0 從未變成 !active），failover 狀態永遠
        // 不清除 → Fix L 永久繞過正常 ENet。
        //
        // 修正：在 slot 0 的 health check 中，若 failoverPromotedSlot 已
        // 設定但 slot 0 仍然健康，就清除 failover 狀態並還原 promoted
        // 路徑為 standby。
        if (i == 0 && !g_ctx.dupMode && g_ctx.failoverPromotedSlot >= 0 &&
            sf->active && !sf->keepAsStandby &&
            sf->consecutiveTimeouts == 0 &&
            sf->lastRecvTime > 0 &&
            (now - sf->lastRecvTime) < stallThreshold) {
            int fslot = g_ctx.failoverPromotedSlot;
            // §REVIEW-1213 H25：fslot == 0 時 promoted 就是 slot 0 自己，
            // 原本會把剛促升的 primary 降回 backup。只清 failover 狀態。
            QUIC_SUBFLOW* promoted =
                quicFalsePositiveShouldDemote(fslot, g_ctx.subflowCount)
                    ? &g_ctx.subflows[fslot] : NULL;
            if (promoted != NULL && !promoted->picoquicDeleted) {
                promoted->keepAsStandby = true;
                quicSetPathStatusTracked(promoted, picoquic_path_status_backup);
                Limelog("[VIPLE-MPQUIC] §Q-FALSE-POSITIVE-FAILBACK: primary "
                        "if %d still healthy (RTT=%.1fms, lastRecv %.1fs ago"
                        "), demoting failover subflow %d (if %d, slot %d) "
                        "back to backup\n",
                        sf->interfaceIndex, sf->rttMs,
                        (float)(now - sf->lastRecvTime) / 1e6f,
                        promoted->id, promoted->interfaceIndex, fslot);
            }
            g_ctx.failoverPromotedSlot = -1;
        }

        // §Q-INTERFACE-FAILBACK（v1.5.195 Fix N）已於 2026-07-06 移除：
        // 它在 revive 的介面匹配 primary 時「立刻」清 failover 並促升，
        // 不查 dwell/breaker/暖身——正是三次停格事故的 failback 引擎。
        // 其正當情境（primary 介面在新 slot 恢復）已由 path-recovery →
        // §Q-PATH-RECOVERY-STANDBY → §Q-STANDBY-REGAIN 完整覆蓋。
    }

    // §Q-FAILOVER-SETTLED (Fix A6)：failover 承載者連續健康 30 秒 →
    // 宣告新常態（failoverPromotedSlot=-1，不切路徑）。解決兩個殘留：
    // 1) 同 rank 情境 REGAIN 刻意不動（防 ping-pong）→ failover 旗標
    //    永掛，200ms jitter relax 與 Fix L ENet 繞道永久生效；
    // 2) dwell/breaker 期間 failover 狀態掛著的持續時間上界。
    // 復活的同級路徑留在 standby 當備援。
    if (g_ctx.failoverPromotedSlot >= 0 &&
        g_ctx.failoverPromotedSlot < g_ctx.subflowCount) {
        QUIC_SUBFLOW* pf = &g_ctx.subflows[g_ctx.failoverPromotedSlot];
        uint64_t pfStall = (uint64_t)(pf->rttMs * 5000.0f);
        if (pfStall < 3000000) pfStall = 3000000;
        bool pfHealthy = pf->active && !pf->keepAsStandby &&
                         !pf->picoquicDeleted &&
                         pf->consecutiveTimeouts == 0 &&
                         pf->lastRecvTime > 0 &&
                         (now - pf->lastRecvTime) < pfStall;
        if (!pfHealthy) {
            g_ctx.failoverHealthySinceUs = 0;
        } else if (g_ctx.failoverHealthySinceUs == 0) {
            g_ctx.failoverHealthySinceUs = now;
        } else if (now - g_ctx.failoverHealthySinceUs > 30000000) {
            Limelog("[VIPLE-MPQUIC] §Q-FAILOVER-SETTLED: promoted subflow "
                    "%d (if %d, slot %d) healthy for 30s — declaring new "
                    "normal, failover state cleared (no path switch)\n",
                    pf->id, pf->interfaceIndex, g_ctx.failoverPromotedSlot);
            g_ctx.failoverPromotedSlot = -1;
            g_ctx.failoverHealthySinceUs = 0;
        }
    } else {
        g_ctx.failoverHealthySinceUs = 0;
    }

    // §Q-DUP 10s 彙總：first 依路徑計首到數、dup 計第二份、lateFill 計缺口由
    // 另一條補上、lagP95／wait 是這一刻的等待依據、timedOut 是影像逾時跳過數。
    // 數字全是這 10 秒的增量（lagP95/wait 除外）。tracker 與 jb 計數只在 IO
    // thread 讀寫（callback 也在 IO thread 觸發），不用加鎖。
    if (g_ctx.dupMode) {
        if (g_ctx.dupLogLastUs == 0) {
            g_ctx.dupLogLastUs = now;
        } else if (now - g_ctx.dupLogLastUs >= 10000000ull) {
            char firstBuf[160];
            int foff = 0;
            firstBuf[0] = '\0';
            for (int p = 0; p < QUIC_DUP_MAX_PATHS; p++) {
                uint64_t d = g_dupTracker.firstByPath[p] - g_ctx.dupLogPrevFirst[p];
                if (d > 0) {
                    int w = snprintf(firstBuf + foff, sizeof(firstBuf) - (size_t)foff,
                                     "%s%d:%llu", foff ? " " : "", p,
                                     (unsigned long long)d);
                    if (w > 0)
                        foff += w;
                    if (foff < 0 || (size_t)foff >= sizeof(firstBuf))
                        break;
                }
            }
            QUIC_JITTER_BUF* vjb = &g_jitterBufs[QUIC_FLOW_VIDEO];
            uint32_t lagP95Us = 0;
            int lagHave = quicDupLagP95(&g_dupTracker, now, &lagP95Us);
            Limelog("[VIPLE-MPQUIC] §Q-DUP 10s: first=[%s] dup=%llu lateFill=%llu "
                    "lagP95=%ums wait=%dms timedOut=%llu\n",
                    firstBuf,
                    (unsigned long long)(g_dupTracker.dupCount - g_ctx.dupLogPrevDup),
                    (unsigned long long)(vjb->dupLateFill - g_ctx.dupLogPrevLateFill),
                    (unsigned)(lagHave ? lagP95Us / 1000 : 0),
                    quicJitterComputeMaxWait(&g_ctx) / 1000,
                    (unsigned long long)(vjb->timedOut - g_ctx.dupLogPrevTimedOut));
            for (int p = 0; p < QUIC_DUP_MAX_PATHS; p++)
                g_ctx.dupLogPrevFirst[p] = g_dupTracker.firstByPath[p];
            g_ctx.dupLogPrevDup = g_dupTracker.dupCount;
            g_ctx.dupLogPrevLateFill = vjb->dupLateFill;
            g_ctx.dupLogPrevTimedOut = vjb->timedOut;
            g_ctx.dupLogLastUs = now;
        }
    }
}

// ── §Q-DYN-PATH: 定期路徑重掃（v1.5.54+ 僅診斷模式） ─────────
// 每 30 秒重新列舉系統網路介面，記錄異動但 **不做任何探測或加入**。
//
// 設計理由（v1.5.50~v1.5.53 系列實測）：
//   • picoquic_probe_new_path() 一旦執行，server 端 picoquic 立刻把
//     新路徑加入 multipath scheduler 並往上面送 ~50% 的 video datagram。
//     若該路徑是死路，IDR frame 永遠無法組裝 → 畫面凍結。
//   • 唯一可靠的預檢是 ICMP 探測（IcmpSendEcho2Ex），但 200ms timeout
//     會阻塞 IO 執行緒 → depacketizer 收不到資料 → dropFrameState。
//   • 安全策略：所有 picoquic_probe_new_path 只在 Phase B（IO 執行緒
//     啟動前）呼叫，那裡可以安全做 ICMP。IO thread 上的 recheck 只做
//     介面掃描 + 診斷日誌。

// §Q-PERF.5: quicRecheckPaths 已移除——它每 30 秒在 picoquicMutex 鎖內
// 做整套 lcEnumNetInterfaces（GetAdaptersAddresses，可阻塞數 ms~數十 ms），
// 造成週期性輸入/收包停滯；其介面異動診斷功能已由 recovery thread
//（quicRecoveryThreadProc，每 10s、鎖外列舉 + ICMP 探測 + 自帶日誌）取代。

// §Q.path-recovery — 背景復原：掃描介面，對 deleted / 新介面做
// ICMP 探測 + quicAddSubflowEx。只在 recovery thread 呼叫（安全
// 做 200ms ICMP），不在 IO thread。
//
// rejectedIfs / rejectedCount：route-check 或 ICMP 失敗的介面快取。
// 避免每 10 秒重複探測永遠到不了 server 的介面（如 Tailscale 100.x
// 只能透過 alt peer 連）。當介面集合變動時清空快取重試。
// 恢復的路徑：強制 standby＋寬限期＋武裝 REGAIN 駐留（§Q.path-recovery 共用）
static void quicArmRecoveredStandby(int subflowId) {
    // §Q-PATH-RECOVERY-STANDBY 2026-05-27: 恢復的路徑強制以
    // standby 加入，設 5 秒寬限期。防止 server 端 bestVideoPath
    // 立即切到 cwnd 冷的恢復路徑，造成震盪 + IDR 風暴。
    // v1.5.161 實測：Ethernet 恢復後 cwin=72KB 勉強過 64KB 門檻，
    // 但 RTT 與 WiFi 相近（都 ~1ms），server 每 3-8ms 在兩者間
    // 切換 bestVideoPath → 每次都觸發 IDR → 影像永久凍結。
    PltLockMutex(&g_ctx.picoquicMutex);
    for (int s = 0; s < g_ctx.subflowCount; s++) {
        if (g_ctx.subflows[s].id == subflowId) {
            // §Q-DUP：恢復路徑不經 standby 寬限，直接 available 回複本集。
            // §CELL-BIND：meteredStandby 路徑例外，恢復後仍是 backup（host 只送精簡內容）
            if (g_ctx.dupMode) {
                g_ctx.subflows[s].keepAsStandby = false;
                g_ctx.subflows[s].recoveryStandbyUntil = 0;
                g_ctx.subflows[s].regainEligibleAt = 0;
                if (g_ctx.cnx) {
                    quicSetPathStatusTracked(&g_ctx.subflows[s],
                                             g_ctx.subflows[s].meteredStandby
                                                 ? picoquic_path_status_backup
                                                 : picoquic_path_status_available);
                }
                Limelog("[VIPLE-MPQUIC] §Q-DUP: subflow %d recovered — "
                        "%s\n",
                        subflowId,
                        g_ctx.subflows[s].meteredStandby ? "directly standby (§CELL-BIND)"
                                                         : "directly available");
                break;
            }
            g_ctx.subflows[s].keepAsStandby = true;
            g_ctx.subflows[s].recoveryStandbyUntil =
                picoquic_current_time() +
                (uint64_t)RECOVERY_STANDBY_GRACE_S * 1000000;
            // §Q-STANDBY-REGAIN: 武裝回歸駐留計時——grace 之後再
            // 觀察 REGAIN_HEALTH_S（flap 退避 ×2^count）才有資格
            // 升回 available。
            {
                int backoff = g_ctx.regainFlapCount;
                // §Q-BREAKER-ESC：跳閘史存在 → 直接用最大 dwell
                if (g_ctx.breakerTripCount > 0)
                    backoff = REGAIN_FLAP_MAX;
                if (backoff > REGAIN_FLAP_MAX)
                    backoff = REGAIN_FLAP_MAX;
                g_ctx.subflows[s].regainEligibleAt =
                    picoquic_current_time() +
                    (uint64_t)(RECOVERY_STANDBY_GRACE_S +
                               (REGAIN_HEALTH_S << backoff)) * 1000000;
            }
            if (g_ctx.cnx) {
                quicSetPathStatusTracked(&g_ctx.subflows[s],
                                         picoquic_path_status_backup);
            }
            Limelog("[VIPLE-MPQUIC] §Q-PATH-RECOVERY-STANDBY: "
                    "subflow %d forced standby for %d seconds "
                    "(cwnd warm-up grace)\n",
                    subflowId, RECOVERY_STANDBY_GRACE_S);
            break;
        }
    }
    PltUnlockMutex(&g_ctx.picoquicMutex);
}

// §Q-RECOVER-ALT-PEER：同一個位址＋埠
// §REVIEW-1215 R090：不修——IPv6 沒有比 sin6_scope_id，兩個介面上相同的 link-local 位址會被當成同一個 peer。
// 加進比對會改變 alt peer 的去重結果（位址來源有的帶 scope、有的不帶，可能變成重複探測同一台），屬於選路行為；
// 目前 alt peer 的兩個來源（Connection.c 的 quicAltPeers 與 LiAddQuicAltPeer）都只解析 IPv4，走不到這個分支的問題
static bool quicSamePeer(const struct sockaddr_storage* a, const struct sockaddr_storage* b) {
    if (a->ss_family != b->ss_family)
        return false;
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in* x = (const struct sockaddr_in*)a;
        const struct sockaddr_in* y = (const struct sockaddr_in*)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6* x = (const struct sockaddr_in6*)a;
        const struct sockaddr_in6* y = (const struct sockaddr_in6*)b;
        return x->sin6_port == y->sin6_port && memcmp(&x->sin6_addr, &y->sin6_addr, 16) == 0;
    }
    return false;
}

// 只比位址、不比埠（subflow 的本機位址可能帶埠，網卡列舉的沒有）
static bool quicSameIp(const struct sockaddr_storage* a, const struct sockaddr_storage* b) {
    if (a->ss_family != b->ss_family)
        return false;
    if (a->ss_family == AF_INET)
        return ((const struct sockaddr_in*)a)->sin_addr.s_addr == ((const struct sockaddr_in*)b)->sin_addr.s_addr;
    if (a->ss_family == AF_INET6)
        return memcmp(&((const struct sockaddr_in6*)a)->sin6_addr, &((const struct sockaddr_in6*)b)->sin6_addr, 16) == 0;
    return false;
}

// §Q-DEAD-IF：把這一輪看到的死路徑記到帳上，每個（網卡＋本機位址＋peer）一筆。要在建立任何新路徑之前整批做完：
// 建立時會回收死 slot，晚一步就看不到那次失敗。例：手機同時有行動網路與 Tailscale、主機位址是 100.x 時，行動網路有
// 預設路由但到不了主機，原本每 10 秒建一條、2.5 秒後死一條
static void quicNoteDeadPaths(void) {
    uint64_t now = picoquic_current_time();

    PltLockMutex(&g_ctx.picoquicMutex);
    for (int s = 0; s < g_ctx.subflowCount; s++) {
        const QUIC_SUBFLOW* sf = &g_ctx.subflows[s];
        if (!sf->picoquicDeleted || sf->peerUsedLen == 0)
            continue;
        // 同一組可能有好幾個死 slot：只用編號最大的那個計次，收過包的記號則全部合計
        bool newest = true, recv = sf->pktsRecv > 0;
        for (int j = 0; j < g_ctx.subflowCount; j++) {
            const QUIC_SUBFLOW* o = &g_ctx.subflows[j];
            if (j == s || !o->picoquicDeleted || o->interfaceIndex != sf->interfaceIndex ||
                !quicSamePeer(&o->peerUsed, &sf->peerUsed) || !quicSameIp(&o->localAddr, &sf->localAddr))
                continue;
            if (o->id > sf->id)
                newest = false;
            if (o->pktsRecv > 0)
                recv = true;
        }
        if (!newest)
            continue;

        int e = 0, oldest = 0;
        for (; e < g_ctx.deadIfCount; e++) {
            if (g_ctx.deadIfs[e].ifIndex == sf->interfaceIndex &&
                quicSamePeer(&g_ctx.deadIfs[e].peer, &sf->peerUsed) &&
                quicSameIp(&g_ctx.deadIfs[e].localAddr, &sf->localAddr))
                break;
            if (g_ctx.deadIfs[e].lastDeathUs < g_ctx.deadIfs[oldest].lastDeathUs)
                oldest = e;
        }
        if (e == g_ctx.deadIfCount) {
            if (g_ctx.deadIfCount < QUIC_MAX_DEAD_IFS)
                g_ctx.deadIfCount++;
            else
                e = oldest;
            memset(&g_ctx.deadIfs[e], 0, sizeof(g_ctx.deadIfs[e]));
            g_ctx.deadIfs[e].ifIndex = sf->interfaceIndex;
            g_ctx.deadIfs[e].localAddr = sf->localAddr;
            g_ctx.deadIfs[e].peer = sf->peerUsed;
            g_ctx.deadIfs[e].lastDeadId = -1;
        }
        if (recv)
            g_ctx.deadIfs[e].everRecv = true;
        if (sf->id <= g_ctx.deadIfs[e].lastDeadId)
            continue;

        if (g_ctx.deadIfs[e].lastDeathUs != 0 &&
            now - g_ctx.deadIfs[e].lastDeathUs > (uint64_t)DEAD_IF_FORGET_S * 1000000)
            g_ctx.deadIfs[e].fails = 0;
        g_ctx.deadIfs[e].lastDeadId = sf->id;
        g_ctx.deadIfs[e].lastDeathUs = now;
        g_ctx.deadIfs[e].fails++;

        int fails = g_ctx.deadIfs[e].fails;
        int wait;
        if (g_ctx.deadIfs[e].everRecv)
            wait = fails < 2 ? 0 : (fails > 4 ? DEAD_IF_LIVE_MAX_S : DEAD_IF_RETRY_BASE_S << (fails - 2));
        else
            wait = fails > DEAD_IF_MAX_TRIES ? -1 : DEAD_IF_RETRY_BASE_S << (fails - 1);
        g_ctx.deadIfs[e].nextTryUs = wait < 0 ? UINT64_MAX : now + (uint64_t)wait * 1000000;
        // Limelog 是沒有大括號的 if 巨集，這裡的大括號不能省
        if (wait < 0) {
            Limelog("[VIPLE-MPQUIC] §Q-DEAD-IF: if %d '%s' never reached the host in %d tries; "
                    "waiting for a network change\n", sf->interfaceIndex, sf->name, fails);
        } else if (wait > 0) {
            Limelog("[VIPLE-MPQUIC] §Q-DEAD-IF: if %d '%s' path died (%d in a row, received=%s); "
                    "next try in %d s\n", sf->interfaceIndex, sf->name, fails,
                    g_ctx.deadIfs[e].everRecv ? "yes" : "no", wait);
        }
    }
    PltUnlockMutex(&g_ctx.picoquicMutex);
}

// 重新給機會：清計次與等待，保留 lastDeadId（舊的死 slot 不會被重算）與 everRecv
static void quicResetDeadIf(int e) {
    g_ctx.deadIfs[e].fails = 0;
    g_ctx.deadIfs[e].nextTryUs = 0;
}

static bool quicDeadIfShouldWait(const LC_NET_INTERFACE* iface, const struct sockaddr_storage* peer) {
    for (int e = 0; e < g_ctx.deadIfCount; e++) {
        if (g_ctx.deadIfs[e].ifIndex == iface->index &&
            quicSamePeer(&g_ctx.deadIfs[e].peer, peer) &&
            quicSameIp(&g_ctx.deadIfs[e].localAddr, &iface->addr))
            return picoquic_current_time() < g_ctx.deadIfs[e].nextTryUs;
    }
    return false;
}

// §Q-MISSED-ALT：重試開場時探測逾時的替代位址。只在復原執行緒跑
static void quicRetryMissedAlt(void) {
    LC_NET_INTERFACE interfaces[LC_NETIF_MAX_COUNT];
    int ifCount = -1;

    if (!g_ctx.cnx || g_ctx.missedAltCount == 0)
        return;
    for (int k = 0; k < QUIC_MAX_SUBFLOWS; k++) {
        struct sockaddr_storage peer;
        SOCKADDR_LEN len;
        int ifIndex;
        bool covered = false;
        PltLockMutex(&g_ctx.picoquicMutex);
        if (k >= g_ctx.missedAltCount || g_ctx.missedAlt[k].len == 0 ||
            picoquic_current_time() < g_ctx.missedAlt[k].nextTryUs) {
            PltUnlockMutex(&g_ctx.picoquicMutex);
            continue;
        }
        ifIndex = g_ctx.missedAlt[k].ifIndex;
        peer = g_ctx.missedAlt[k].peer;
        len = g_ctx.missedAlt[k].len;
        const int tries = ++g_ctx.missedAlt[k].tries;
        const bool quiet = tries > MISSED_ALT_FAST_TRIES && tries % PROBE_LOG_EVERY != 0;
        if (tries >= MISSED_ALT_FAST_TRIES)
            g_ctx.missedAlt[k].nextTryUs = picoquic_current_time() + MISSED_ALT_SLOW_US;
        for (int s = 0; s < g_ctx.subflowCount; s++) {
            if (g_ctx.subflows[s].interfaceIndex == ifIndex && !g_ctx.subflows[s].picoquicDeleted &&
                quicSamePeer(&g_ctx.subflows[s].peerUsed, &peer))
                covered = true;
        }
        PltUnlockMutex(&g_ctx.picoquicMutex);

        int ret = -1;
        if (!covered) {
            if (ifCount < 0)
                ifCount = lcEnumNetInterfaces(interfaces, LC_NETIF_MAX_COUNT);
            for (int i = 0; i < ifCount; i++) {
                if (interfaces[i].index != ifIndex || !interfaces[i].up || interfaces[i].family != peer.ss_family)
                    continue;
                g_ctx.probePatient = true;
                g_ctx.probeQuiet = quiet;
                ret = quicAddSubflowEx2(interfaces[i].index, interfaces[i].name, interfaces[i].type,
                                        &interfaces[i].addr, interfaces[i].addrLen, &peer, len,
                                        interfaces[i].netHandle, interfaces[i].metered);  // §CELL-BIND
                g_ctx.probePatient = false;
                g_ctx.probeQuiet = false;
                if (ret >= 0 || !quiet) Limelog("[VIPLE-MPQUIC] §Q-MISSED-ALT: retry if %d '%s' to an address that did not answer at start: %s\n",
                        interfaces[i].index, interfaces[i].name, ret >= 0 ? "joined" : "still no answer");
                if (ret >= 0)
                    quicArmRecoveredStandby(ret);
                else
                    quicNotePunchInterface(interfaces[i].index, interfaces[i].name,
                                           interfaces[i].type, &interfaces[i].addr,
                                           interfaces[i].addrLen, interfaces[i].netHandle,
                                           interfaces[i].metered);  // §Q-PUNCH：這個位址也試完了，記下讓復原執行緒打洞
                break;
            }
        }
        if (covered || ret >= 0) {
            // 建成之後斷線由原本的復原清單接手（收過包的才重建）
            PltLockMutex(&g_ctx.picoquicMutex);
            g_ctx.missedAlt[k].len = 0;
            PltUnlockMutex(&g_ctx.picoquicMutex);
        }
    }
}

void quicSubflowSetupDone(void) {
    g_ctx.subflowSetupDone = true;
}

static void quicTryRecoverPaths(int* rejectedIfs, int* rejectedCount) {
    static int quietRounds = 0;       // 只有復原執行緒碰；沒有路不見時連續重試了幾輪
    static bool probeQuiet = false;
    if (!g_ctx.cnx)
        return;

    LC_NET_INTERFACE interfaces[LC_NETIF_MAX_COUNT];
    int ifCount = lcEnumNetInterfaces(interfaces, LC_NETIF_MAX_COUNT);
    if (ifCount <= 0)
        return;

    int serverFamily = g_ctx.peerAddr.ss_family;
    int recovered = 0;

    // 比較目前介面集合與上一輪——若有新增或消失，清空拒絕快取
    // （網路拓撲變化可能讓之前不通的介面變通）
    {
        static uint32_t lastIfFingerprint = 0;
        // 只算會拿來建路徑的網卡：不相干的虛擬網卡來來去去，不該讓不通的那張一直重新計數
        uint32_t fp = 1;
        for (int i = 0; i < ifCount; i++) {
            if (interfaces[i].up && interfaces[i].family == serverFamily &&
                interfaces[i].type != LC_NETIF_TYPE_LOOPBACK &&
                interfaces[i].type != LC_NETIF_TYPE_VIRTUAL &&
                interfaces[i].type != LC_NETIF_TYPE_UNKNOWN)
                fp = fp * 31 + (uint32_t)interfaces[i].index;
        }

        quicNoteDeadPaths();
        for (int e = 0; e < g_ctx.deadIfCount; e++) {
            bool present = false;
            for (int i = 0; i < ifCount && !present; i++)
                present = interfaces[i].up && interfaces[i].index == g_ctx.deadIfs[e].ifIndex &&
                          quicSameIp(&interfaces[i].addr, &g_ctx.deadIfs[e].localAddr);
            // 網卡或位址不見了（回來時馬上試），或網路環境變了
            if (!present || (lastIfFingerprint != 0 && fp != lastIfFingerprint))
                quicResetDeadIf(e);
        }

        if (fp != lastIfFingerprint) {
            if (lastIfFingerprint != 0 && *rejectedCount > 0) {
                Limelog("[VIPLE-MPQUIC] §Q.path-recovery: interface set changed, "
                        "clearing %d rejected cache entries\n", *rejectedCount);
                *rejectedCount = 0;
                quietRounds = 0;
                probeQuiet = false;
            }
            lastIfFingerprint = fp;
        }
    }

    // §Q-REJECT-CACHE-TTL 2026-07-02（failover_regain_test round 3 補洞）：
    // rejected 快取原本只在「介面集合變動」時清空——防火牆級/交換器級
    // 瞬斷不改變介面集合，block 期間被 ICMP 拒絕的介面（乙太網路）在
    // 恢復後永遠不再重試，subflow 永遠不重建（事故 bug 類變體 #3：
    // 探測時機恰好落在斷線視窗內就永久卡死）。給快取加 30 秒 TTL：
    // 到期整批清空重試。最壞成本 = 每個 rejected 介面每 30s 一次
    // 200ms ICMP（在 recovery thread 上，不影響 IO thread）。
    {
        static uint64_t lastRejectPurge = 0;
        uint64_t nowR = picoquic_current_time();
        // §Q-DUP 的 4 秒是為了讓斷掉的路快點回來。能用的路都還在時，剩下的是本來就到不了主機的網卡
        // （虛擬交換器、擷取用的迴路網卡），每 4 秒試一次沒有意義，還會把 log 洗掉
        int live = 0;
        for (int i = 0; i < g_ctx.subflowCount; i++)
            live += g_ctx.subflows[i].active && !g_ctx.subflows[i].picoquicDeleted;
        if (live > g_ctx.peakLivePaths)
            g_ctx.peakLivePaths = live;
        if (g_ctx.rejectWatchSinceUs == 0) {  // 新的一場
            g_ctx.rejectWatchSinceUs = nowR;
            quietRounds = 0;
            probeQuiet = false;
        }
        // 剛開場的 30 秒也算：閒置的 VPN 要叫幾次才會醒
        bool pathMissing = g_ctx.dupMode && (live < g_ctx.peakLivePaths ||
                                             nowR - g_ctx.rejectWatchSinceUs < 30000000u);
        if (*rejectedCount == 0) {
            lastRejectPurge = nowR;  // 快取空 → 滑動基準
        } else if (lastRejectPurge != 0 &&
                   (nowR - lastRejectPurge) > (pathMissing ? 4000000u : 30000000u)) {
            // 到不了主機的虛擬網卡每 30 秒重試一次、每次 9 行，一小時就把匿名 log 的前半場擠掉。
            // 前兩輪照寫，之後約 10 分鐘寫一輪；有路不見時照常每輪都寫
            quietRounds = pathMissing ? 0 : quietRounds + 1;
            probeQuiet = quietRounds > 2 && quietRounds % PROBE_LOG_EVERY != 0;
            if (!probeQuiet) Limelog("[VIPLE-MPQUIC] §Q-REJECT-CACHE-TTL: purging %d rejected "
                    "interface(s) for periodic re-probe (round %d)\n", *rejectedCount, quietRounds);
            *rejectedCount = 0;
            lastRejectPurge = nowR;
        }
    }

    // §Q-STANDBY-REGAIN liveness 掃描 2026-07-02（review 補強）：
    // standby 路徑無應用流量、health check 跳過 stall 偵測——REGAIN 的
    // 駐留計時器本身無法證明路徑活著（介面在駐留期內第二次斷線不會留
    // 下任何痕跡）。recovery thread 可以安全做 200ms ICMP：對每個武裝
    // 中的 regain 候選做「介面仍在且 up + ICMP 可達」檢查，成功才蓋
    // lastStandbyProbeOk 章（REGAIN 要求 <25s 新鮮）；失敗則清章 + 駐留
    // 重新武裝，死路徑永遠拿不到新鮮章、不會被升級。
    //
    // §Q-INACTIVE-REVIVE 2026-07-02（failover_regain_test 實測補洞）：
    // 同 bug 類的第二個變體——路徑被 health check 標 INACTIVE 但 picoquic
    // 沒刪它（例如防火牆級瞬斷，RTO 還沒殺滿）：slot 卡在 inactive+
    // backup，復活條件是「收到封包」，但 backup 路徑上 server 不會送任
    // 何東西 → 永遠不復活（recovery thread 的 alreadyActive 檢查也會跳
    // 過同介面未刪除的 slot）。這裡對 inactive 未刪除的 subflow（含
    // slot 0）做同一套 ICMP 檢查。
    //
    // §Q-REVIVE-STANDBY 2026-07-06（三次停格+凍結事故）：復活方式改為
    // 「直接以 standby 身份復活」。原本只刷 lastRecvTime 讓 health check
    // 的 re-activate → §Q-INTERFACE-FAILBACK 鏈接手——那條鏈完全不查
    // dwell/breaker/cwnd 暖身，「ICMP 通、UDP 大量丟包」的半死鏈路每
    // ~10s 就被切回 primary 一次、3 秒斷糧後又死，dwell 20s/40s 形同虛設。
    // 改為 standby 復活後，促升唯一出口是 quicMaybeRegainStandby
    // （dwell + liveness + rank）；全滅 last-resort 時單輪 ICMP OK 即
    // 復活並交給 §Q-DYN-STANDBY-ALIVE 立即促升（無 dwell）。
    for (int s = 0; s < g_ctx.subflowCount; s++) {
        QUIC_SUBFLOW* sf = &g_ctx.subflows[s];
        if (sf->picoquicDeleted)
            continue;
        if (sf->cellCapClosed) {
            continue;  // §CELL-CAP：用量到頂關掉的路徑這場不再復活（探測也不做）
        }
        bool armedStandby = sf->active && sf->keepAsStandby &&
                            sf->regainEligibleAt != 0;
        bool inactiveRevivable = !sf->active;  // §Q-INACTIVE-REVIVE
        if (!armedStandby && !inactiveRevivable)
            continue;

        bool ifUp = false;
        for (int i = 0; i < ifCount; i++) {
            if (interfaces[i].index == sf->interfaceIndex && interfaces[i].up) {
                ifUp = true;
                break;
            }
        }
        unsigned int rtt = 0;
        unsigned int measuredMs = 0;
        if (ifUp) {
            rtt = quicProbeReachable(&sf->localAddr, &sf->peerUsed, 200, sf->netHandle, &measuredMs);  // §CELL-BIND
        }

        uint64_t nowP = picoquic_current_time();
        PltLockMutex(&g_ctx.picoquicMutex);
        if (ifUp && rtt > 0) {
            uint64_t prevOk = sf->lastStandbyProbeOk;
            sf->lastStandbyProbeOk = nowP;
            // §Q-RTT-PICK：每一條正在用的路都明顯比較慢才算一次
            {
                int refs = 0;
                bool faster = true;
                for (int j = 0; j < g_ctx.subflowCount; j++) {
                    QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
                    if (j == s || !ref->active || ref->keepAsStandby || ref->picoquicDeleted)
                        continue;
                    refs++;
                    if (!quicRttClearlyFaster((float)measuredMs, ref->rttMs))
                        faster = false;
                }
                sf->fasterProbes = (refs > 0 && faster) ? sf->fasterProbes + 1 : 0;
            }

            // §Q-REVIVE-STANDBY last-resort (Fix A3)：若不存在任何健康的
            // available 路徑（全滅），跳過「連續兩輪 OK」與斷路器——
            // 爛路徑也比沒路徑好。促升交給 ≤500ms 後 health check 的
            // §Q-DYN-STANDBY-ALIVE 全滅分支（無 dwell）。
            bool anyAliveRef = false;
            for (int j = 0; j < g_ctx.subflowCount; j++) {
                QUIC_SUBFLOW* ref = &g_ctx.subflows[j];
                if (j != s && ref->active && !ref->keepAsStandby &&
                    !ref->picoquicDeleted &&
                    ref->consecutiveTimeouts == 0 &&
                    ref->lastRecvTime > 0) {
                    uint64_t refStall = (uint64_t)(ref->rttMs * 5000.0f);
                    if (refStall < 3000000) refStall = 3000000;
                    if ((nowP - ref->lastRecvTime) < refStall) {
                        anyAliveRef = true;
                        break;
                    }
                }
            }

            if (inactiveRevivable &&
                (!anyAliveRef ||
                 (prevOk != 0 && (nowP - prevOk) < 15000000 &&
                  // §Q-REGAIN-BREAKER：斷路中不 revive（ICMP 通不代表
                  // QUIC 通；round 4 實測反覆 revive 造成 IDR 風暴）
                  (g_ctx.regainSuspendedUntil == 0 ||
                   nowP >= g_ctx.regainSuspendedUntil)))) {
                // §Q-REVIVE-STANDBY (Fix A2)：以 standby 身份復活。
                // §Q-DUP：改直接 available——dup 路徑沒有 standby 階段，
                // dwell 只會讓這條白白閒置（host 端複本集也跟著少一條）。
                sf->active = true;
                sf->keepAsStandby = !g_ctx.dupMode;
                sf->consecutiveTimeouts = 0;
                sf->lastRecvTime = nowP;
                sf->regainEligibleAt = 0;  // REGAIN 第一次評估時武裝 dwell
                if (g_ctx.cnx) {
                    quicSetPathStatusTracked(sf, (g_ctx.dupMode && !sf->meteredStandby)
                            ? picoquic_path_status_available
                            : picoquic_path_status_backup);  // §CELL-BIND：計量路徑恢復後仍 standby
                }
                // revive 也計入 flap 帳（若它稍後又死，quicNoteRegainFlap
                // 才有基準；純 revive 循環也要能觸發斷路器）
                g_ctx.lastRegainTime = nowP;
                g_ctx.lastRegainIf = sf->interfaceIndex;
                Limelog("[VIPLE-MPQUIC] §Q-REVIVE-STANDBY: subflow %d "
                        "(if %d, slot %d) ICMP OK %s (RTT=%ums) — revived %s\n",
                        sf->id, sf->interfaceIndex, s,
                        anyAliveRef ? "twice" : "once (no alive ref — last resort)",
                        rtt,
                        g_ctx.dupMode ? (sf->meteredStandby ? "directly standby (§CELL-BIND)"
                                                            : "directly available (§Q-DUP)")
                                      : "into standby, promotion gated by REGAIN");
            }
        } else {
            sf->lastStandbyProbeOk = 0;
            sf->fasterProbes = 0;
            if (armedStandby) {
                sf->regainEligibleAt = nowP +
                    (uint64_t)REGAIN_HEALTH_S * 1000000;  // 健康觀察歸零重來
                Limelog("[VIPLE-MPQUIC] §Q-STANDBY-REGAIN: liveness probe "
                        "failed for subflow %d (if %d, up=%d) — dwell "
                        "re-armed\n",
                        sf->id, sf->interfaceIndex, ifUp ? 1 : 0);
            }
        }
        PltUnlockMutex(&g_ctx.picoquicMutex);
    }

    // §Q-PATH-BUDGET：以下都是建立新路徑。上面的存活檢查與復活不花額度，額度用完也要照跑
    if (quicPathBudgetSpent())
        return;

    // 正在等待重試的 alt 路徑所在的網卡：主迴圈這一輪要跳過，否則會回收掉那個死 slot，之後就不知道要重建它
    int altWait[QUIC_MAX_SUBFLOWS], altWaitCount = 0;
    // §Q-RECOVER-ALT-PEER (ultrareview #4)：Phase B 會在跟 server 不同子網路
    // 的網卡上建「網卡 → alt peer」路徑（手機行動網路、USB 共享走 Tailscale／
    // WAN 位址）。下面的主迴圈只會往 primary／on-link peer 重建，而且同網卡上
    // 只要還有一條沒刪的路徑（例如死掉的 primary 路徑）就整張跳過 → 唯一能通
    // 的路徑永遠回不來。這裡先依 (網卡, 原本的 peer) 重建；要在主迴圈之前做，
    // 因為主迴圈的 quicAddSubflowEx 會回收同網卡的死 slot、把 peerUsed 洗掉。
    {
        struct { int ifIndex; struct sockaddr_storage peer; SOCKADDR_LEN len; } alt[QUIC_MAX_SUBFLOWS];
        int altCount = 0;
        PltLockMutex(&g_ctx.picoquicMutex);
        for (int s = 0; s < g_ctx.subflowCount && altCount < QUIC_MAX_SUBFLOWS; s++) {
            const QUIC_SUBFLOW* sf = &g_ctx.subflows[s];
            if (!sf->picoquicDeleted || sf->peerUsedLen == 0 ||
                quicSamePeer(&sf->peerUsed, &g_ctx.peerAddr))
                continue;
            // §HOTSPOT-FLAT：從來沒收到過任何封包的那一種不重建。例：Tailscale 介面配 server 的公網位址，建了 2 秒就死；
            // 以前 path ID 用完（PATH_ID_BLOCKED）所以重建一直失敗、看不出來，上限提高後變成每 10 秒建一條、死一條。
            // 通過、之後才斷的路徑（pktsRecv > 0）照舊每輪重建
            if (sf->pktsRecv == 0)
                continue;
            bool dup = false;
            for (int k = 0; k < altCount; k++) {
                if (alt[k].ifIndex == sf->interfaceIndex && quicSamePeer(&alt[k].peer, &sf->peerUsed)) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;
            alt[altCount].ifIndex = sf->interfaceIndex;
            memcpy(&alt[altCount].peer, &sf->peerUsed, sizeof(alt[altCount].peer));
            alt[altCount].len = sf->peerUsedLen;
            altCount++;
        }
        // §Q-RECOVER-DEADIF（12-18）：死 slot 會被回收——同一張網卡往兩個替代位址的路徑輪流斷線時，重建 A 用掉的
        // 正好是 B 的死 slot，B 的紀錄（peerUsed）跟著不見，之後整場不再重建。失敗紀錄 deadIfs 不跟 slot 走，
        // 收過包的（everRecv）一律補進清單；等待時間照舊由 quicDeadIfShouldWait 決定
        for (int e = 0; e < g_ctx.deadIfCount && altCount < QUIC_MAX_SUBFLOWS; e++) {
            const struct sockaddr_storage* dp = &g_ctx.deadIfs[e].peer;
            if (!g_ctx.deadIfs[e].everRecv || dp->ss_family == 0 || quicSamePeer(dp, &g_ctx.peerAddr))
                continue;
            bool dup = false;
            for (int k = 0; k < altCount; k++) {
                if (alt[k].ifIndex == g_ctx.deadIfs[e].ifIndex && quicSamePeer(&alt[k].peer, dp)) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;
            alt[altCount].ifIndex = g_ctx.deadIfs[e].ifIndex;
            memcpy(&alt[altCount].peer, dp, sizeof(alt[altCount].peer));
            alt[altCount].len = dp->ss_family == AF_INET ? (SOCKADDR_LEN)sizeof(struct sockaddr_in)
                                                          : (SOCKADDR_LEN)sizeof(struct sockaddr_in6);
            altCount++;
        }
        PltUnlockMutex(&g_ctx.picoquicMutex);

        for (int k = 0; k < altCount; k++) {
            int ii = -1;
            for (int i = 0; i < ifCount; i++) {
                if (interfaces[i].index == alt[k].ifIndex && interfaces[i].up &&
                    interfaces[i].family == alt[k].peer.ss_family) {
                    ii = i;
                    break;
                }
            }
            if (ii < 0)
                continue;
            bool covered = false;
            for (int s = 0; s < g_ctx.subflowCount; s++) {
                if (g_ctx.subflows[s].interfaceIndex == alt[k].ifIndex &&
                    !g_ctx.subflows[s].picoquicDeleted &&
                    quicSamePeer(&g_ctx.subflows[s].peerUsed, &alt[k].peer)) {
                    covered = true;
                    break;
                }
            }
            if (covered)
                continue;
            if (quicDeadIfShouldWait(&interfaces[ii], &alt[k].peer)) {
                altWait[altWaitCount++] = alt[k].ifIndex;
                continue;
            }
            int ret = quicAddSubflowEx2(interfaces[ii].index, interfaces[ii].name,
                                        interfaces[ii].type, &interfaces[ii].addr,
                                        interfaces[ii].addrLen, &alt[k].peer, alt[k].len,
                                        interfaces[ii].netHandle, interfaces[ii].metered);  // §CELL-BIND
            if (ret >= 0) {
                recovered++;
                Limelog("[VIPLE-MPQUIC] §Q.path-recovery: recovered alt-peer subflow %d "
                        "on if %d '%s'\n", ret, interfaces[ii].index, interfaces[ii].name);
                quicArmRecoveredStandby(ret);
            } else {
                quicNotePunchInterface(interfaces[ii].index, interfaces[ii].name,
                                       interfaces[ii].type, &interfaces[ii].addr,
                                       interfaces[ii].addrLen, interfaces[ii].netHandle,
                                       interfaces[ii].metered);  // §Q-PUNCH
            }
        }
    }

    for (int i = 0; i < ifCount; i++) {
        if (!interfaces[i].up)
            continue;
        if (interfaces[i].type == LC_NETIF_TYPE_LOOPBACK ||
            interfaces[i].type == LC_NETIF_TYPE_VIRTUAL ||
            interfaces[i].type == LC_NETIF_TYPE_UNKNOWN)
            continue;
        if (interfaces[i].family != serverFamily)
            continue;

        bool alreadyActive = false;
        for (int s = 0; s < g_ctx.subflowCount; s++) {
            if (g_ctx.subflows[s].interfaceIndex == interfaces[i].index &&
                !g_ctx.subflows[s].picoquicDeleted) {
                alreadyActive = true;
                break;
            }
        }
        if (alreadyActive)
            continue;
        bool waiting = false;
        for (int k = 0; k < altWaitCount; k++)
            waiting |= altWait[k] == interfaces[i].index;
        if (waiting)
            continue;

        // 跳過已知不可達的介面
        bool rejected = false;
        for (int r = 0; r < *rejectedCount; r++) {
            if (rejectedIfs[r] == interfaces[i].index) {
                rejected = true;
                break;
            }
        }
        if (rejected)
            continue;

        // §MP-ONLINK：同子網路的 alt peer 才是這張網卡的對稱對象，復原也用它。
        SOCKADDR_LEN olLen = 0;
        const struct sockaddr_storage* ol = quicGetAltPeer(
            quicOnLinkAltPeerIndex(&interfaces[i].addr, interfaces[i].prefixLen), &olLen);

        if (quicDeadIfShouldWait(&interfaces[i], ol ? ol : &g_ctx.peerAddr))
            continue;

        g_ctx.probeQuiet = probeQuiet;
        if (!probeQuiet) Limelog("[VIPLE-MPQUIC] §Q.path-recovery: probing if %d '%s' (%s)\n",
                interfaces[i].index, interfaces[i].name,
                lcNetIfTypeName(interfaces[i].type));

        int ret = quicAddSubflowEx2(
            interfaces[i].index,
            interfaces[i].name,
            interfaces[i].type,
            &interfaces[i].addr,
            interfaces[i].addrLen,
            ol, ol ? olLen : 0,
            interfaces[i].netHandle, interfaces[i].metered);  // §CELL-BIND
        g_ctx.probeQuiet = false;

        if (ret >= 0) {
            recovered++;
            Limelog("[VIPLE-MPQUIC] §Q.path-recovery: recovered subflow %d "
                    "on if %d '%s'\n",
                    ret, interfaces[i].index, interfaces[i].name);

            quicArmRecoveredStandby(ret);

            for (int r = 0; r < g_ctx.icmpRejectedCount; r++) {
                if (g_ctx.icmpRejectedIfs[r] == interfaces[i].index) {
                    for (int j = r; j < g_ctx.icmpRejectedCount - 1; j++)
                        g_ctx.icmpRejectedIfs[j] = g_ctx.icmpRejectedIfs[j + 1];
                    g_ctx.icmpRejectedCount--;
                    break;
                }
            }
        } else {
            // §Q-PUNCH：這一輪所有位址都沒建成（on-link 的那個也失敗），記下讓後面的打洞處理接手
            quicNotePunchInterface(interfaces[i].index, interfaces[i].name, interfaces[i].type,
                                   &interfaces[i].addr, interfaces[i].addrLen,
                                   interfaces[i].netHandle, interfaces[i].metered);
            if (*rejectedCount < QUIC_MAX_SUBFLOWS) {
                rejectedIfs[(*rejectedCount)++] = interfaces[i].index;
                if (!probeQuiet) Limelog("[VIPLE-MPQUIC] §Q.path-recovery: if %d '%s' rejected, "
                        "cached (%d total)\n",
                        interfaces[i].index, interfaces[i].name, *rejectedCount);
            }
        }
    }

    if (recovered > 0) {
        Limelog("[VIPLE-MPQUIC] §Q.path-recovery: %d path(s) recovered this cycle\n",
                recovered);
    }
}

// ── §Q-PUNCH（只在復原執行緒執行；等待都不持有 picoquicMutex、都在 50ms 切片裡看停止旗標）──

#define QPUNCH_OUT_JOINED   0
#define QPUNCH_OUT_FAILED   1
#define QPUNCH_OUT_ABORTED  2

static bool quicPunchShouldStop(void) {
    // quicDisconnect 先把 recoveryRunning 設 false 再 join，join 要在 2 秒內回來：
    // 所有等待都以 50ms 切片輪詢，看到停止旗標就立刻放棄（DNS 本身無法打斷，見 quicPunchStunQuery）。
    return !g_ctx.recoveryRunning || g_ctx.cnx == NULL || g_ctx.ioDead != 0;
}

static int quicPunchPollReadable(SOCKET sock, int timeoutMs) {
    fd_set readSet;
    struct timeval tv;
    if (sock == INVALID_SOCKET) {
        return -1;
    }
    FD_ZERO(&readSet);
    FD_SET(sock, &readSet);
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    int ret = select((int)(sock + 1), &readSet, NULL, NULL, &tv);
    return (ret > 0 && FD_ISSET(sock, &readSet)) ? 1 : 0;
}

// 用打洞 socket 本身（已綁網卡）向一台 STUN 查對外位址：等最多 1 秒、重送一次。
static int quicPunchStunQuery(SOCKET sock, const char* stunHost, unsigned short stunPort,
                              QUIC_PUNCH_MAPPED* outMapped) {
    struct addrinfo hints, *res = NULL;
    char portStr[8];
    uint8_t txn[12];
    int attempt;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    snprintf(portStr, sizeof(portStr), "%u", stunPort);
    if (getaddrinfo(stunHost, portStr, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    PltGenerateRandomData(txn, (int)sizeof(txn));
    for (attempt = 0; attempt < QUIC_PUNCH_STUN_SENDS; attempt++) {
        uint8_t req[20];
        uint64_t attemptStartMs;
        int sent = 0;
        struct addrinfo* current;
        if (quicPunchShouldStop()) {
            break;
        }
        if (quicPunchBuildStunRequest(txn, req, (int)sizeof(req)) < 0) {
            break;
        }
        for (current = res; current != NULL; current = current->ai_next) {
            if (sendto(sock, (const char*)req, (int)sizeof(req), 0,
                       current->ai_addr, (SOCKADDR_LEN)current->ai_addrlen) >= 0) {
                sent++;
            }
        }
        if (sent == 0) {
            continue;
        }
        attemptStartMs = PltGetMillis();
        while (PltGetMillis() - attemptStartMs < (uint64_t)QUIC_PUNCH_STUN_WAIT_MS) {
            uint8_t buf[2048];
            struct sockaddr_storage src;
            SOCKADDR_LEN srcLen = sizeof(src);
            SOCK_RET n;
            if (quicPunchShouldStop()) {
                freeaddrinfo(res);
                return -1;
            }
            if (quicPunchPollReadable(sock, 50) <= 0) {
                continue;
            }
            n = recvfrom(sock, (char*)buf, (int)sizeof(buf), 0,
                         (struct sockaddr*)&src, &srcLen);
            if (n <= 0) {
                continue;
            }
            if (quicPunchParseStunResponse(buf, (int)n, txn, outMapped) == QUIC_PUNCH_STUN_OK) {
                freeaddrinfo(res);
                return 0;
            }
        }
    }
    freeaddrinfo(res);
    return -1;
}

// 照既有 subflow socket 的順序建打洞 socket：綁 Network → bind 本機位址 → 選項（recv 緩衝、Linux 綁定裝置）。
static int quicPunchCreateSocket(const QUIC_PUNCH_IF_ENTRY* entry, SOCKET* outSock) {
    SOCKET sock = createSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP, true);
    if (sock == INVALID_SOCKET) {
        return -1;
    }
#if !defined(LC_WINDOWS)
    if ((int)sock >= (int)FD_SETSIZE) {
        closeSocket(sock);
        return -1;
    }
#endif
    if (quicBindSocketToNetwork(sock, entry->netHandle, entry->name, entry->metered, true) != 0) {
        closeSocket(sock);
        return -1;
    }
    if (bind(sock, (const struct sockaddr*)&entry->localAddr, entry->len) != 0) {
        Limelog("[VIPLE-MPQUIC] §Q-PUNCH: failed to bind socket to if %d '%s'\n",
                entry->ifIndex, entry->name);
        closeSocket(sock);
        return -1;
    }
    {
        int rcvBufSize = 2 * 1024 * 1024;  // 2 MB（和 subflow socket 相同，交棒後不變）
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvBufSize, sizeof(rcvBufSize));
    }
#if defined(__linux__)
    if (entry->name[0] != '\0') {
        // 和建一般路徑時相同：把出口限定在這張網卡（失敗只記一行，STUN 送不出去自然失敗）
        if (setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE,
                       entry->name, (socklen_t)strlen(entry->name) + 1) != 0) {
            Limelog("[VIPLE-MPQUIC] §Q-PUNCH: SO_BINDTODEVICE '%s' failed (errno %d)\n",
                    entry->name, errno);
        }
    }
#endif
    *outSock = sock;
    return 0;
}

static void quicPunchLogDone(const QUIC_PUNCH_IF_ENTRY* entry, bool joined, const char* reason,
                             int symmetric, int mappedKnown, uint64_t startMs) {
    const uint64_t elapsedMs = PltGetMillis() - startMs;
    const char* symText = symmetric > 0 ? "yes" : symmetric == 0 ? "no" : "unknown";
    if (joined) {
        Limelog("[VIPLE-MPQUIC] §Q-PUNCH: if '%s' joined mapped=%s symmetric=%s elapsed=%llu ms\n",
                entry->name[0] != '\0' ? entry->name : "?",
                mappedKnown ? "yes" : "none", symText,
                (unsigned long long)elapsedMs);
    } else {
        Limelog("[VIPLE-MPQUIC] §Q-PUNCH: if '%s' failed reason=%s mapped=%s symmetric=%s elapsed=%llu ms\n",
                entry->name[0] != '\0' ? entry->name : "?",
                reason != NULL ? reason : "unknown",
                mappedKnown ? "yes" : "none", symText,
                (unsigned long long)elapsedMs);
    }
}

// 一次完整的打洞嘗試（復原執行緒專用）。log 不印任何 IP 位址。
static int quicPunchAttempt(const QUIC_PUNCH_IF_ENTRY* entry) {
    // client 找現有用的那一台（computermanager 的 stun.moonlight-stream.org），
    // 另一台用 host 端 stun.cpp 的預設第二台（stun1.l.google.com:19302）。
    static const char* const kStunHost1 = "stun.moonlight-stream.org";
    static const unsigned short kStunPort1 = 3478;
    static const char* const kStunHost2 = "stun1.l.google.com";
    static const unsigned short kStunPort2 = 19302;

    SOCKET sock = INVALID_SOCKET;
    const uint64_t startMs = PltGetMillis();
    int outcome = QPUNCH_OUT_FAILED;
    const char* reason = "unknown";
    int symmetric = -1;
    int mappedKnown = 0;
    QUIC_PUNCH_MAPPED mapped1 = {0, 0}, mapped2 = {0, 0};
    uint32_t clientIpHost = 0;
    uint16_t clientPortHost = 0;
    int have1 = 0, have2 = 0;
    unsigned char nonce[QUIC_PUNCH_NONCE_LEN];
    uint64_t attemptId;
    bool gotRsp = false;
    uint32_t hostIpHost = 0;
    uint16_t hostPortHost = 0;
    int sendIdx;

    Limelog("[VIPLE-MPQUIC] §Q-PUNCH: if '%s' start\n",
            entry->name[0] != '\0' ? entry->name : "?");

    if (quicPunchCreateSocket(entry, &sock) != 0) {
        reason = "socket";
        goto done;
    }
    have1 = quicPunchStunQuery(sock, kStunHost1, kStunPort1, &mapped1) == 0;
    if (quicPunchShouldStop()) {
        outcome = QPUNCH_OUT_ABORTED;
        reason = "aborted";
        goto done;
    }
    have2 = quicPunchStunQuery(sock, kStunHost2, kStunPort2, &mapped2) == 0;
    symmetric = quicPunchSymmetric(mapped1.portHostOrder, mapped2.portHostOrder, have1, have2);
    if (!have1 && !have2) {
        reason = "stun";
        goto done;
    }
    if (have1) {
        clientIpHost = mapped1.ipv4HostOrder;
        clientPortHost = mapped1.portHostOrder;
    } else {
        clientIpHost = mapped2.ipv4HostOrder;
        clientPortHost = mapped2.portHostOrder;
    }
    mappedKnown = 1;

    do {
        PltGenerateRandomData(nonce, (int)sizeof(nonce));
    } while (quicPunchNonceZero(nonce));
    attemptId = ++g_ctx.punchAttemptCounter;
    if (attemptId == 0) {
        attemptId = ++g_ctx.punchAttemptCounter;
    }
    g_ctx.punchRspAttempt = 0;
    memcpy(g_ctx.punchPendingNonce, nonce, QUIC_PUNCH_NONCE_LEN);
    g_ctx.punchPendingAttempt = attemptId;  // 最後才設旗標（callback 以此認領回應）

    for (sendIdx = 0; sendIdx < QUIC_PUNCH_REQ_MAX_SENDS && !gotRsp; sendIdx++) {
        uint8_t req[QUIC_PUNCH_MSG_LEN];
        uint64_t waitStartMs;
        int reqLen;
        if (quicPunchShouldStop()) {
            outcome = QPUNCH_OUT_ABORTED;
            reason = "aborted";
            goto done;
        }
        reqLen = quicPunchEncodeMsg(QUIC_PUNCH_MSG_REQ, nonce, clientIpHost, clientPortHost,
                                    req, (int)sizeof(req));
        if (reqLen < 0) {
            reason = "encode";
            goto done;
        }
        (void) quicSendDatagram(QUIC_FLOW_PUNCH, req, reqLen);
        waitStartMs = PltGetMillis();
        while (PltGetMillis() - waitStartMs < (uint64_t)QUIC_PUNCH_REQ_RETRY_MS) {
            if (quicPunchShouldStop()) {
                outcome = QPUNCH_OUT_ABORTED;
                reason = "aborted";
                goto done;
            }
            if (g_ctx.punchRspAttempt == attemptId) {
                hostIpHost = g_ctx.punchRspIpv4Host;
                hostPortHost = g_ctx.punchRspPortHost;
                gotRsp = true;
                break;
            }
            PltSleepMs(50);
        }
    }
    g_ctx.punchPendingAttempt = 0;
    if (!gotRsp) {
        reason = "no_response";
        goto done;
    }
    if (!quicPunchIsPublicUnicastIPv4(hostIpHost) || hostPortHost == 0) {
        reason = "bad_response_address";
        goto done;
    }
    {
        struct sockaddr_in hostAddr;
        uint64_t probeStartMs = PltGetMillis();
        uint16_t seq = 0;
        bool punched = false;
        struct sockaddr_storage peerActual;
        SOCKADDR_LEN peerActualLen = 0;

        memset(&hostAddr, 0, sizeof(hostAddr));
        memset(&peerActual, 0, sizeof(peerActual));
        hostAddr.sin_family = AF_INET;
        hostAddr.sin_addr.s_addr = htonl(hostIpHost);
        hostAddr.sin_port = htons(hostPortHost);

        while (!punched &&
               PltGetMillis() - probeStartMs < QUIC_PUNCH_CLIENT_WAIT_US / 1000ULL) {
            uint8_t probe[QUIC_PUNCH_PROBE_LEN];
            int probeLen;
            uint64_t sliceEndMs;
            if (quicPunchShouldStop()) {
                outcome = QPUNCH_OUT_ABORTED;
                reason = "aborted";
                goto done;
            }
            probeLen = quicPunchEncodeProbe(QUIC_PUNCH_PROBE_CLIENT, nonce, seq++,
                                            probe, (int)sizeof(probe));
            if (probeLen >= 0) {
                (void) sendto(sock, (const char*)probe, probeLen, 0,
                              (const struct sockaddr*)&hostAddr, (SOCKADDR_LEN)sizeof(hostAddr));
            }
            sliceEndMs = PltGetMillis() + QUIC_PUNCH_PROBE_INTERVAL_US / 1000ULL;
            while (!punched && PltGetMillis() < sliceEndMs) {
                uint8_t buf[2048];
                struct sockaddr_storage src;
                SOCKADDR_LEN srcLen = sizeof(src);
                SOCK_RET n;
                if (quicPunchShouldStop()) {
                    outcome = QPUNCH_OUT_ABORTED;
                    reason = "aborted";
                    goto done;
                }
                if (quicPunchPollReadable(sock, 50) <= 0) {
                    continue;
                }
                n = recvfrom(sock, (char*)buf, (int)sizeof(buf), 0,
                             (struct sockaddr*)&src, &srcLen);
                if (n <= 0 || src.ss_family != AF_INET) {
                    continue;
                }
                {
                    QUIC_PUNCH_PROBE decoded;
                    if (quicPunchDecodeProbe(buf, (int)n, &decoded) != 0) {
                        continue;
                    }
                    if ((decoded.kind == QUIC_PUNCH_PROBE_HOST ||
                         decoded.kind == QUIC_PUNCH_PROBE_ACK) &&
                        memcmp(decoded.nonce, nonce, QUIC_PUNCH_NONCE_LEN) == 0) {
                        peerActual = src;  // 來源位址以實際收到的為準（可能跟 RSP 的埠不同）
                        peerActualLen = (SOCKADDR_LEN)sizeof(struct sockaddr_in);
                        punched = true;
                    }
                }
            }
        }
        if (!punched) {
            reason = "probe_timeout";
            goto done;
        }
        {
            const int subflowId = quicAddSubflowWithSocket(entry->ifIndex, entry->name, entry->type,
                                                           &entry->localAddr, entry->len,
                                                           &peerActual, peerActualLen,
                                                           entry->netHandle, entry->metered, sock);
            sock = INVALID_SOCKET;  // 不管成敗都已移交（失敗時建路徑程序已關掉它）
            if (subflowId < 0) {
                reason = "path_add_failed";
                goto done;
            }
            quicArmRecoveredStandby(subflowId);  // 跟其他復原路徑一樣：dup 直接可用、計量 standby、其餘 standby 寬限
            quicPunchLogDone(entry, true, "ok", symmetric, mappedKnown, startMs);
            return QPUNCH_OUT_JOINED;
        }
    }

done:
    g_ctx.punchPendingAttempt = 0;
    if (sock != INVALID_SOCKET) {
        closeSocket(sock);
    }
    quicPunchLogDone(entry, false, reason, symmetric, mappedKnown, startMs);
    return outcome;
}

// 掃描到期（且主連線還通、這張網卡還沒有路徑）的打洞紀錄，逐張做完。只在復原執行緒呼叫。
static void quicProcessPunchAttempts(void) {
    LC_NET_INTERFACE interfaces[LC_NETIF_MAX_COUNT];
    int ifCount;
    uint32_t fingerprint = 1;
    int serverFamily;
    int k;

    if (!g_ctx.punchMode || !g_ctx.cnx) {
        return;
    }
    // 網路變動（介面集合改變）時退避重新起算：一場最多 4 次的上限也跟著重置。
    serverFamily = g_ctx.peerAddr.ss_family;
    ifCount = lcEnumNetInterfaces(interfaces, LC_NETIF_MAX_COUNT);
    for (int i = 0; i < ifCount; i++) {
        if (interfaces[i].up && interfaces[i].family == serverFamily &&
            interfaces[i].type != LC_NETIF_TYPE_LOOPBACK &&
            interfaces[i].type != LC_NETIF_TYPE_VIRTUAL &&
            interfaces[i].type != LC_NETIF_TYPE_UNKNOWN) {
            fingerprint = fingerprint * 31 + (uint32_t)interfaces[i].index;
        }
    }
    if (ifCount > 0 && fingerprint != g_ctx.punchIfFingerprint) {
        const bool hadFingerprint = g_ctx.punchIfFingerprint != 0;
        g_ctx.punchIfFingerprint = fingerprint;
        if (hadFingerprint) {
            PltLockMutex(&g_ctx.picoquicMutex);
            for (int i = 0; i < QUIC_MAX_SUBFLOWS; i++) {
                if (g_ctx.punchIfs[i].present && !g_ctx.punchIfs[i].inProgress) {
                    g_ctx.punchIfs[i].fails = 0;
                    g_ctx.punchIfs[i].nextTryUs = 0;
                }
            }
            PltUnlockMutex(&g_ctx.picoquicMutex);
        }
    }

    for (k = 0; k < QUIC_MAX_SUBFLOWS; k++) {
        QUIC_PUNCH_IF_ENTRY entry;
        bool covered = false;
        bool capped = false;
        bool budgetSpent = false;
        int outcome;

        if (quicPunchShouldStop()) {
            return;
        }
        PltLockMutex(&g_ctx.picoquicMutex);
        if (!g_ctx.punchIfs[k].present || g_ctx.punchIfs[k].inProgress ||
            picoquic_current_time() < g_ctx.punchIfs[k].nextTryUs) {
            PltUnlockMutex(&g_ctx.picoquicMutex);
            continue;
        }
        entry = g_ctx.punchIfs[k];
        g_ctx.punchIfs[k].inProgress = true;
        for (int s = 0; s < g_ctx.subflowCount; s++) {
            if (g_ctx.subflows[s].interfaceIndex == entry.ifIndex &&
                !g_ctx.subflows[s].picoquicDeleted) {
                covered = true;
            }
        }
        for (int c = 0; c < g_ctx.cappedIfCount; c++) {
            if (g_ctx.cappedIfs[c] == entry.ifIndex) {
                capped = true;
            }
        }
        budgetSpent = quicPathBudgetSpent();
        PltUnlockMutex(&g_ctx.picoquicMutex);

        if (covered || capped) {
            PltLockMutex(&g_ctx.picoquicMutex);
            g_ctx.punchIfs[k].present = false;
            g_ctx.punchIfs[k].inProgress = false;
            PltUnlockMutex(&g_ctx.picoquicMutex);
            continue;
        }
        if (budgetSpent) {
            PltLockMutex(&g_ctx.picoquicMutex);
            g_ctx.punchIfs[k].nextTryUs = picoquic_current_time() + 60000000ULL;
            g_ctx.punchIfs[k].inProgress = false;
            PltUnlockMutex(&g_ctx.picoquicMutex);
            continue;
        }
        if (!quicIsConnected()) {
            // 主連線還沒通（或已斷）不打洞：5 秒後再看，不計失敗次數
            PltLockMutex(&g_ctx.picoquicMutex);
            g_ctx.punchIfs[k].nextTryUs = picoquic_current_time() + 5000000ULL;
            g_ctx.punchIfs[k].inProgress = false;
            PltUnlockMutex(&g_ctx.picoquicMutex);
            continue;
        }

        outcome = quicPunchAttempt(&entry);

        PltLockMutex(&g_ctx.picoquicMutex);
        if (g_ctx.punchIfs[k].present && g_ctx.punchIfs[k].ifIndex == entry.ifIndex) {
            g_ctx.punchIfs[k].inProgress = false;
            if (outcome == QPUNCH_OUT_JOINED) {
                g_ctx.punchIfs[k].present = false;
                g_ctx.punchIfs[k].fails = 0;
                g_ctx.punchIfs[k].nextTryUs = 0;
            } else if (outcome == QPUNCH_OUT_FAILED) {
                const uint64_t backoffUs = quicPunchBackoffUs(++g_ctx.punchIfs[k].fails);
                g_ctx.punchIfs[k].nextTryUs =
                    backoffUs == ~(uint64_t)0 ? ~(uint64_t)0
                                              : picoquic_current_time() + backoffUs;
            }
            // ABORTED（串流正在停）：不計次、不排下次，執行緒馬上退出
        }
        PltUnlockMutex(&g_ctx.picoquicMutex);
        if (outcome == QPUNCH_OUT_ABORTED) {
            return;
        }
    }
}

static void quicRecoveryThreadProc(void* context) {
    QUIC_TRANSPORT_CTX* ctx = (QUIC_TRANSPORT_CTX*)context;
    int rejectedIfs[QUIC_MAX_SUBFLOWS];
    int rejectedCount = 0;

    const int initialDelayS = ctx->dupMode ? RECOVERY_INITIAL_DELAY_DUP_S : RECOVERY_INITIAL_DELAY_S;
    const int pollS = ctx->dupMode ? RECOVERY_POLL_DUP_S : RECOVERY_POLL_INTERVAL_S;

    bool missedRetried = false;
    for (int i = 0; i < initialDelayS && ctx->recoveryRunning; i++) {
        // §Q-MISSED-ALT：開場的探測已經把 VPN 叫醒，建完路徑後隔一秒就重試，不必等整段復原延遲
        const bool setupDone = ctx->subflowSetupDone;
        PltSleepMs(1000);
        if (setupDone && ctx->recoveryRunning && !missedRetried) {
            missedRetried = true;
            quicRetryMissedAlt();
            quicProcessPunchAttempts();  // §Q-PUNCH：開場沒建成的網卡在這裡打洞（不在開場等）
        }
    }

    Limelog("[VIPLE-MPQUIC] §Q.path-recovery: thread started "
            "(poll every %d s)\n", pollS);

    while (ctx->recoveryRunning) {
        quicRetryMissedAlt();
        quicTryRecoverPaths(rejectedIfs, &rejectedCount);
        quicProcessPunchAttempts();  // §Q-PUNCH：這一輪所有位址都失敗的網卡（或退避到期的）在這裡打洞

        for (int i = 0; i < pollS && ctx->recoveryRunning; i++)
            PltSleepMs(1000);
    }

    Limelog("[VIPLE-MPQUIC] §Q.path-recovery: thread exiting\n");
}

void quicSetAltPeers(const struct sockaddr_storage* addrs,
                     const SOCKADDR_LEN* addrLens,
                     int count) {
    if (count > QUIC_MAX_ALT_PEERS)
        count = QUIC_MAX_ALT_PEERS;

    g_ctx.altPeerCount = 0;
    if (addrs && addrLens && count > 0) {
        for (int i = 0; i < count; i++) {
            memcpy(&g_ctx.altPeerAddrs[i], &addrs[i], addrLens[i]);
            g_ctx.altPeerAddrLens[i] = addrLens[i];
        }
        g_ctx.altPeerCount = count;
    }
}

// §HOTSPOT-FLAT：只在尾端加一筆、最後才把筆數加一——復原執行緒同時在讀也只會看到加之前或加之後的清單
// §REVIEW-1215 R090：不修——altPeerCount／altPeerAddrs 沒有鎖也沒有記憶體屏障，嚴格說弱序 CPU 上讀端可能先看到新筆數；
// 兩個執行緒同時加也可能互蓋。讀端是每 10 秒才掃一次的復原執行緒、寫端只有開場與熱點偵測，讀到半筆位址的後果是
// 那一輪探測失敗、下一輪恢復。加鎖要連 quicTryRecoverPaths 的讀取一起包（它在鎖外做網路探測），得重排鎖序
bool quicAddAltPeer(const struct sockaddr_storage* addr, SOCKADDR_LEN addrLen) {
    if (!addr || addrLen <= 0 || addrLen > (SOCKADDR_LEN)sizeof(struct sockaddr_storage))
        return false;
    if (g_ctx.peerAddrLen > 0 && quicSamePeer(addr, &g_ctx.peerAddr))
        return false;
    int n = g_ctx.altPeerCount;
    for (int i = 0; i < n; i++) {
        if (quicSamePeer(addr, &g_ctx.altPeerAddrs[i]))
            return false;
    }
    if (n >= QUIC_MAX_ALT_PEERS)
        return false;
    memset(&g_ctx.altPeerAddrs[n], 0, sizeof(g_ctx.altPeerAddrs[n]));
    memcpy(&g_ctx.altPeerAddrs[n], addr, addrLen);
    g_ctx.altPeerAddrLens[n] = addrLen;
    g_ctx.altPeerCount = n + 1;
    return true;
}

// §MP-ONLINK：前 prefixLen 位元相同即同子網路。
static bool quicSameSubnet(const struct sockaddr_storage* a,
                           const struct sockaddr_storage* b, int prefixLen) {
    const unsigned char* pa;
    const unsigned char* pb;
    int maxBits;

    if (a->ss_family != b->ss_family || prefixLen <= 0)
        return false;
    if (a->ss_family == AF_INET) {
        pa = (const unsigned char*)&((const struct sockaddr_in*)a)->sin_addr;
        pb = (const unsigned char*)&((const struct sockaddr_in*)b)->sin_addr;
        maxBits = 32;
    } else if (a->ss_family == AF_INET6) {
        pa = (const unsigned char*)&((const struct sockaddr_in6*)a)->sin6_addr;
        pb = (const unsigned char*)&((const struct sockaddr_in6*)b)->sin6_addr;
        maxBits = 128;
    } else {
        return false;
    }
    if (prefixLen > maxBits)
        prefixLen = maxBits;
    for (int bit = 0; bit < prefixLen; bit += 8) {
        int n = prefixLen - bit;
        unsigned char mask = (unsigned char)(n >= 8 ? 0xFF : (0xFF << (8 - n)));
        if ((pa[bit / 8] & mask) != (pb[bit / 8] & mask))
            return false;
    }
    return true;
}

int quicOnLinkAltPeerIndex(const struct sockaddr_storage* localAddr, int prefixLen) {
    if (!localAddr || prefixLen <= 0)
        return -1;
    if (g_ctx.peerAddrLen > 0 && quicSameSubnet(localAddr, &g_ctx.peerAddr, prefixLen))
        return QUIC_ONLINK_PRIMARY;
    for (int i = 0; i < g_ctx.altPeerCount; i++) {
        if (quicSameSubnet(localAddr, &g_ctx.altPeerAddrs[i], prefixLen))
            return i;
    }
    return -1;
}

const struct sockaddr_storage* quicGetAltPeer(int idx, SOCKADDR_LEN* lenOut) {
    if (idx < 0 || idx >= g_ctx.altPeerCount)
        return NULL;
    if (lenOut)
        *lenOut = g_ctx.altPeerAddrLens[idx];
    return &g_ctx.altPeerAddrs[idx];
}

// ── Monitoring ──────────────────────────────────────────────

// §LOGFIX-1215 LD-038：見 QuicTransport.h。計數在收包執行緒遞增，這裡只讀（差幾個不影響分類）
uint64_t quicGetAudioDgramsReceived(void) {
    return g_dgramsRecvByFlow[QUIC_FLOW_AUDIO];
}

int quicGetSubflowStats(PQUIC_SUBFLOW_STATS out, int maxCount) {
    // §Q-SLOT-CLEANUP: 跳過 picoquicDeleted 的死 slot。
    // path-recovery 會在同介面重建新 subflow，舊 slot 標記 deleted
    // 但仍留在陣列裡等回收。不過濾的話 overlay 會出現兩筆同名條目
    // （例如「乙太網路」出現兩次——一個 ✘ 一個 ✔）。
    int outIdx = 0;

    for (int i = 0; i < g_ctx.subflowCount && outIdx < maxCount; i++) {
        QUIC_SUBFLOW* sf = &g_ctx.subflows[i];
        if (sf->picoquicDeleted)
            continue;  // 死 slot，跳過
        out[outIdx].interfaceIndex = sf->interfaceIndex;
        // 審查 11-21：這裡不加鎖。LC_DEBUG 的 PltSafeStrcpy 會先把目的緩衝區填 0xFE，寫入端 quicAddSubflow()
        // 回收 slot 時也用它寫 sf->name；讀端若先 strlen，可能讀到沒有結尾 0 的字串而越界。
        // 固定複製 LC_NETIF_MAX_NAME 個位元組後強制結尾，不再對共享字串做 strlen。
        memcpy(out[outIdx].interfaceName, sf->name, LC_NETIF_MAX_NAME);
        out[outIdx].interfaceName[LC_NETIF_MAX_NAME - 1] = '\0';
        out[outIdx].interfaceType = sf->type;
        out[outIdx].rttMs = sf->rttMs;
        out[outIdx].throughputMbps = sf->throughputMbps;
        out[outIdx].lossPercent = sf->lossPercent;
        out[outIdx].reorderPercent = sf->reorderPercent;
        out[outIdx].active = sf->active;
        outIdx++;
    }

    return outIdx;
}

bool quicGetFastestPath(struct sockaddr_storage* localOut, struct sockaddr_storage* peerOut, float* rttMsOut) {
    bool found = false;
    uint64_t now = picoquic_current_time();

    PltLockMutex(&g_ctx.picoquicMutex);
    if (g_ctx.cnx != NULL) {
        for (int i = 0; i < g_ctx.subflowCount; i++) {
            QUIC_SUBFLOW* sf = &g_ctx.subflows[i];
            // 沒在收資料、或統計太舊的路徑，RTT 是凍結的舊值，不能拿來比
            if (!sf->active || sf->keepAsStandby || sf->picoquicDeleted || sf->consecutiveTimeouts > 0 ||
                    sf->rttMs <= 0 || sf->peerUsed.ss_family == 0 ||
                    sf->lastRecvTime == 0 || now - sf->lastRecvTime > 3000000 ||
                    sf->statsUpdatedUs == 0 || now - sf->statsUpdatedUs > 3000000)
                continue;
            if (!found || sf->rttMs < *rttMsOut) {
                memcpy(localOut, &sf->localAddr, sizeof(*localOut));
                memcpy(peerOut, &sf->peerUsed, sizeof(*peerOut));
                *rttMsOut = sf->rttMs;
                found = true;
            }
        }
    }
    PltUnlockMutex(&g_ctx.picoquicMutex);
    return found;
}

int quicGetActiveSubflowCount(void) {
    int count = 0;
    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].active)
            count++;
    }
    return count;
}

// §OVL-RXLOSS（12-03）：匿名 log 裡統計浮層顯示的「丟包」是每條路徑上 client 送出的封包
// （幾乎都是 ACK）被判遺失的比例，不是使用者關心的下行。這裡用影像 jitter buffer 的計數
// 算下行：交付＋逾時跳過＝這段期間該收到的封包，FEC 重建回來的與跳過的＝網路上掉的。
// 計數由 IO 執行緒寫、這裡（繪製執行緒）讀，只做統計顯示，不加鎖。
int quicGetVideoRxLoss(float* rawPct, float* residualPct) {
    static uint64_t prevDelivered, prevTimedOut, prevRecovered;
    const QUIC_JITTER_BUF* jb = &g_jitterBufs[QUIC_FLOW_VIDEO];
    const uint64_t delivered = jb->delivered;
    const uint64_t timedOut = jb->timedOut;
    const uint64_t recovered = g_fecRecovered;
    if (delivered < prevDelivered || timedOut < prevTimedOut || recovered < prevRecovered) {
        // 新的一場（quicTransportCleanup 清掉了 jitter 計數）：只重設基準
        prevDelivered = delivered;
        prevTimedOut = timedOut;
        prevRecovered = recovered;
        return 0;
    }
    const uint64_t dDelivered = delivered - prevDelivered;
    const uint64_t dTimedOut = timedOut - prevTimedOut;
    const uint64_t dRecovered = recovered - prevRecovered;
    prevDelivered = delivered;
    prevTimedOut = timedOut;
    prevRecovered = recovered;
    const uint64_t total = dDelivered + dTimedOut;
    if (total == 0)
        return 0;
    if (rawPct)
        *rawPct = (float)((double)(dTimedOut + dRecovered) * 100.0 / (double)total);
    if (residualPct)
        *residualPct = (float)((double)dTimedOut * 100.0 / (double)total);
    return total > 0x7fffffff ? 0x7fffffff : (int)total;
}

// ── Failover status ──────────────────────────────────────────

// 只讀快取（IO thread 每 250 ms 更新一次），讀到舊一拍的值不影響用途
uint32_t quicGetDupLagUs(void)
{
    uint64_t now = PltGetMicroseconds();
    if (!g_ctx.dupMode || !g_ctx.dupLagHave || now < g_ctx.dupLagP95AtUs || now - g_ctx.dupLagP95AtUs > 2000000)
        return 0;
    return g_ctx.dupLagP95Us;
}

int quicIsFailoverActive(void) {
    // §Q-NOQUIC-STALE-FLAG-FIX (review batch 2 驗測發現)：QUIC 從未連線
    // （--no-quic、或 quicConnect 還沒跑）時 g_ctx 是零值初始化——
    // failoverPromotedSlot 的「無 failover」哨兵值是 -1，但只在
    // quicConnect 內設定；零值 0 會被當成「slot 0 已 promote」→
    // quicIsFailoverActive() 誤回 1，配上 subflowCount==0 讓
    // quicIsPrimaryPathUnhealthy() 也回 1 → Fix L bypass 在 --no-quic
    // 模式的第一個 control 訊息就走 QUIC（必失敗）→ 連線啟動即死。
    // v1.5.192 Fix L 以來 --no-quic 一直壞在這裡（驗測都走 QUIC 沒踩到）。
    if (g_ctx.cnx == NULL)
        return 0;
    // §Q-K13-ZOMBIE-FIX：IO thread 已 §K.13 bail 時，QUIC 整體已廢，
    // 不可再讓 control fallback 閘門（quicControlFallbackAvailable）
    // 因殘留的 failoverPromotedSlot 而繼續 suppress connectionTerminated。
    if (g_ctx.ioDead)
        return 0;
    // §Q-DUP：影像不進 failover 狀態（等待時間不看這裡），但鍵盤滑鼠與控制訊息仍走一條：主路徑死了、
    // 還有別條活著時要回 1，它們才會改走 QUIC，不會卡到 ENet 重連完
    if (g_ctx.dupMode) {
        if (g_ctx.subflowCount < 2 ||
            (g_ctx.subflows[0].active && !g_ctx.subflows[0].picoquicDeleted))
            return 0;
        for (int i = 1; i < g_ctx.subflowCount; i++) {
            if (g_ctx.subflows[i].active && !g_ctx.subflows[i].picoquicDeleted)
                return 1;
        }
        return 0;
    }
    // §REVIEW-1215 R090：不修——被升級的那條路徑之後又被降成 standby（§Q-MP-DYN-STANDBY、WIFI re-demote）或被 picoquic
    // 刪掉時，failoverPromotedSlot 沒有跟著清，slot 0 又一直不健康的話這裡會持續回 1（jitter 等待維持 failover 的值，
    // 直到 REGAIN 或連線結束）。在降級點或這裡清旗標等於改 failover 狀態機的轉移，新的副作用也要放進 isRealFailover
    // 區塊；要用網路回歸（拔線、換路）驗過才能改
    return (g_ctx.failoverPromotedSlot >= 0) ? 1 : 0;
}

// Fix M v1.5.194: 查詢 primary path（slot 0）是否確認有問題。
// Fix L bypass 用此做二次驗證，防止假性 failover 時繞過正常 ENet。
// Returns 1 if primary path is deleted/inactive/has timeouts.
int quicIsPrimaryPathUnhealthy(void) {
    if (g_ctx.subflowCount <= 0) return 1;
    QUIC_SUBFLOW* sf = &g_ctx.subflows[0];
    if (sf->picoquicDeleted || !sf->active) return 1;
    if (sf->consecutiveTimeouts > 0) return 1;
    // §Q-REVIVE-STANDBY: slot 0 復活後躺在 standby（dwell 未滿）期間，
    // 視訊仍在備援路徑上——control 面應維持 failover 行為（Fix L bypass
    // / §Q-IDR-QUIC-FIRST）。
    if (sf->keepAsStandby) return 1;
    // §Q-LOSS-DEMOTE: zombie 判定——loss 持續越檻即視為不健康，即使
    // lastRecvTime 被零星控制面封包保鮮（2026-07-06 事故中此函式被
    // zombie 騙過 → 凍結期間 RFI 沒有 QUIC 備援管道）。
    if (sf->lossBadSinceUs != 0) {
        uint64_t nowU = picoquic_current_time();
        if (nowU - sf->lossBadSinceUs >= LOSS_DEMOTE_HOLD_US) return 1;
    }
    return 0;
}

// ── Session ticket (0-RTT) ──────────────────────────────────

int quicGetSessionTicket(unsigned char* buf, int bufLen) {
    // §5f: 0-RTT ticket persistence is handled by picoquic file I/O:
    // - Load: picoquic_create() auto-loads from s_ticketStorePath
    // - Save: quicDisconnect() calls picoquic_save_session_tickets()
    // This stub remains for the legacy API surface.
    (void)buf; (void)bufLen;
    return 0;
}

// ── §5a Jitter buffer implementation ────────────────────────

// §Q-JITTER-CLOCK：jitter buffer／FEC 的時間差一律用這個飽和相減。
// picoquic_current_time() 在 Windows 是 GetSystemTimePreciseAsFileTime
// （牆鐘，校時會倒退），而且呼叫端常拿「先取的 now」去減「之後才寫入
// 的時間戳」（例如 quicJitterDeliver 把 lastDeliverUs 設成更晚的時間）。
// 無號相減下溢會變成 1.8e19 µs，讓所有「還沒等夠」的檢查一律判成
// 「早就逾時」。12-03 匿名 log：sinceDeliver=18446744073709551613us、
// timedOut==lateAfterSkip（每個被跳過的封包後來都到了）。
static uint64_t quicElapsedUs(uint64_t now, uint64_t then) {
    return now > then ? now - then : 0;
}

// §Q-DUP：jitter 格數配置。配置只在第一封包進來時發生（dupMode 已由
// quicSetDupMode 定好）；之後不會變（重配置只在格數需求與現有不同時，多半是
// 換場的 dupMode 不同，那時 bufs 已在 init 裡 ResetAll 清過）。
static int quicJitterEnsureSlots(QUIC_JITTER_BUF* jb, unsigned char ft)
{
    int want = quicDupJitterSlotCount(g_ctx.dupMode ? 1 : 0,
                                      ft == QUIC_FLOW_VIDEO ? 1 : 0);
    if (jb->slots != NULL && jb->slotCount == want)
        return 1;
    free(jb->slots);
    jb->slots = (QUIC_JITTER_SLOT*)calloc((size_t)want, sizeof(QUIC_JITTER_SLOT));
    if (jb->slots == NULL) {
        jb->slotCount = 0;
        jb->slotMask = 0;
        return 0;
    }
    jb->slotCount = want;
    jb->slotMask = want - 1;
    jb->lastDeliverPathKey = -1;
    return 1;
}

// §Q-DUP：重置所有 jitter buf 的內容與計數，但保留已配置的格子（避免每場
// 反覆配置 1.5MB）。lastDeliverPathKey 回到 -1（尚無交付）。
static void quicJitterResetAll(void)
{
    for (int ft = 0; ft < QUIC_FLOW_COUNT; ft++) {
        QUIC_JITTER_BUF* jb = &g_jitterBufs[ft];
        QUIC_JITTER_SLOT* keepSlots = jb->slots;
        int keepCount = jb->slotCount;
        int keepMask = jb->slotMask;
        memset(jb, 0, sizeof(*jb));
        jb->slots = keepSlots;
        jb->slotCount = keepCount;
        jb->slotMask = keepMask;
        jb->lastDeliverPathKey = -1;
        if (keepSlots != NULL)
            memset(keepSlots, 0, (size_t)keepCount * sizeof(QUIC_JITTER_SLOT));
    }
}

static void quicJitterFreeAll(void)
{
    for (int ft = 0; ft < QUIC_FLOW_COUNT; ft++) {
        QUIC_JITTER_BUF* jb = &g_jitterBufs[ft];
        free(jb->slots);
        jb->slots = NULL;
        jb->slotCount = 0;
        jb->slotMask = 0;
    }
    memset(g_jitterBufs, 0, sizeof(g_jitterBufs));
    for (int ft = 0; ft < QUIC_FLOW_COUNT; ft++)
        g_jitterBufs[ft].lastDeliverPathKey = -1;
}

static void quicJitterDeliver(QUIC_TRANSPORT_CTX* ctx,
                              QUIC_JITTER_BUF* jb,
                              unsigned char ft) {
    if (jb->slots == NULL)
        return;
    while (1) {
        int idx = jb->deliverNextSeq & jb->slotMask;
        if (jb->slots[idx].len == 0)
            break;

        uint8_t* pkt = jb->slots[idx].data;
        int pktLen = jb->slots[idx].len;
        int pktPathKey = jb->slots[idx].pathKey; // §Q-DUP：交付路徑（lateFill 判斷用）

        if (pktLen >= QUIC_DGRAM_HEADER_SIZE && ft < QUIC_FLOW_COUNT && ctx->recvCallbacks[ft]) {
            ctx->recvCallbacks[ft](
                ft,
                pkt + QUIC_DGRAM_HEADER_SIZE,
                pktLen - QUIC_DGRAM_HEADER_SIZE,
                ctx->recvContexts[ft]);
        }

        jb->delivered++;
        jb->slots[idx].len = 0;
        jb->lastDeliverPathKey = pktPathKey; // §Q-DUP
        if (jb->bufferedCount > 0) jb->bufferedCount--; // §Q-PERF.4
        jb->lastDeliverUs = picoquic_current_time();
        jb->deliverNextSeq++;
    }
}

static void quicJitterFlush(QUIC_TRANSPORT_CTX* ctx,
                            QUIC_JITTER_BUF* jb,
                            unsigned char ft) {
    if (jb->slots == NULL)
        return;
    for (int i = 0; i < jb->slotCount; i++) {
        uint16_t trySeq = (uint16_t)(jb->deliverNextSeq + i);
        int idx = trySeq & jb->slotMask;
        if (jb->slots[idx].len > 0) {
            uint8_t* pkt = jb->slots[idx].data;
            int pktLen = jb->slots[idx].len;
            if (pktLen >= QUIC_DGRAM_HEADER_SIZE && ft < QUIC_FLOW_COUNT && ctx->recvCallbacks[ft]) {
                ctx->recvCallbacks[ft](
                    ft,
                    pkt + QUIC_DGRAM_HEADER_SIZE,
                    pktLen - QUIC_DGRAM_HEADER_SIZE,
                    ctx->recvContexts[ft]);
            }
            jb->delivered++;
            jb->slots[idx].len = 0;
            if (jb->bufferedCount > 0) jb->bufferedCount--; // §Q-PERF.4
        }
    }
}

static void quicJitterInsert(QUIC_TRANSPORT_CTX* ctx,
                             unsigned char ft,
                             uint8_t* bytes, size_t length, int pathKey) {
    // §REVIEW-1215 R080：不成立——ft >= 4 排除 QUIC_FLOW_INPUT 不會丟鍵鼠：flow 4 只有 client 往 server 送，收端是
    // Sunshine 自己的實作（不經過這裡）；server 往 client 只送影像與音訊，client 也沒替 flow 4 註冊接收 callback
    if (ft >= 4 || length < QUIC_DGRAM_HEADER_SIZE || length > QUIC_JITTER_MAX_PKT)
        return;

    // §5a.r2: Video 不再繞過 jitter buffer。之前的 bypass 造成多路徑
    // 封包亂序直送 depacketizer，導致 97% 幀丟失（depacketizer 看到
    // 後續幀封包就宣告當前幀不可恢復）。先前 jitter buffer 73% drop
    // 的根因是 link-local 169.254.x.x 死路徑丟失 ~40% 封包（已在
    // §Q.link-local 修復），不是 buffer 設計問題。
    // 研究支持：IETF draft-amend-iccrg-multipath-reordering 推薦
    // adaptive expiration reorder buffer 處理即時串流的多路徑亂序。

    QUIC_JITTER_BUF* jb = &g_jitterBufs[ft];
    if (!quicJitterEnsureSlots(jb, ft))
        return; // 配置失敗（OOM）：丟棄本包，不讓 NULL 格子往下走
    PQUIC_DGRAM_HEADER hdr = (PQUIC_DGRAM_HEADER)bytes;
    uint16_t seq = ntohs(hdr->seq);
    uint64_t now = picoquic_current_time();

    if (!jb->initialized) {
        jb->deliverNextSeq = seq;
        jb->initialized = 1;
        jb->lastDeliverUs = now;
    }

    int16_t diff = (int16_t)(seq - jb->deliverNextSeq);

    // §Q-JITTER-RESYNC (ultrareview #4)：中斷期間 server 的 seq 前進超過
    // 32768（200 Mbps 約 1.8 s）時，恢復後每個新封包的 int16 diff 都是負的，
    // 會被當遲到全丟，要等 seq 再繞回來才恢復（凍結時間最多加倍）。真正的
    // 遲到封包只會落在最近交付附近；距離超過整個 buffer、且已經
    // QUIC_JITTER_MAX_WAIT_CAP_US 沒交付任何東西，就視為中斷後重新對齊。
    if (diff <= -jb->slotCount &&
        quicElapsedUs(now, jb->lastDeliverUs) >= (uint64_t)QUIC_JITTER_MAX_WAIT_CAP_US) {
        Limelog("[VIPLE-MPQUIC] jitter resync flow=%u expected=%u got=%u idle=%llums\n",
                (unsigned)ft, (unsigned)jb->deliverNextSeq, (unsigned)seq,
                (unsigned long long)(quicElapsedUs(now, jb->lastDeliverUs) / 1000));
        quicJitterFlush(ctx, jb, ft);
        jb->deliverNextSeq = seq;
        jb->lastSkipCount = 0;
        diff = 0;
    }

    // §Q-DUP：複本判斷與 lag 量測。tracker 記每個 seq 的首到路徑與時刻（見
    // QuicDup.h）：第二份到時回報複本並量兩份到達差（只對影像取樣本）；首到
    // 若正好補上前方 buffered 的缺口且來自另一條路徑，計一次 lateFill。
    // FEC 重建的插入不是網路封包（pathKey=-1），不進 tracker。
    int dupCopy = 0;
    if (ctx->dupMode && !g_fecInsertingRecovered) {
        uint32_t dupLagUs = 0;
        dupCopy = quicDupTrackerObserve(&g_dupTracker, ft, seq, pathKey, now,
                                        ft == QUIC_FLOW_VIDEO ? 1 : 0, &dupLagUs);
        if (!dupCopy && ft == QUIC_FLOW_VIDEO && diff == 0 &&
            jb->bufferedCount > 0 &&
            jb->slots[jb->deliverNextSeq & jb->slotMask].len == 0 &&
            jb->lastDeliverPathKey >= 0 && pathKey != jb->lastDeliverPathKey) {
            jb->dupLateFill++;
        }
    }

    if (diff < 0) {
        // §Q-DUP：已交付的 seq 又由另一條路徑送到一份是正常複本——不計
        // dropped、不計 lateAfterSkip／fecRedundantLate。
        if (dupCopy)
            return;
        jb->dropped++;
        // §Q-PERF.8：FEC 重建插入但該 seq 已被跳過/交付——獨立計數，
        // 不汙染 lateAfterSkip（「timeout 過於激進」訊號）。
        if (g_fecInsertingRecovered) {
            jb->fecRecoveredLate++;
            return;
        }
        // §5a.r4 v1.5.202 Fix Q.5：區分兩種「已交付過的遲到封包」：
        //  (a) 真的被 timeout 跳過的 seq 又遲到 → lateAfterSkip（timeout 太
        //      激進的訊號，應 ~0）。判定：seq 落在最近一次 timeout 跳過的
        //      範圍 [lastSkipFrom, +lastSkipCount) 內，且在 100ms 過期窗內
        //      （避免 uint16 seq 繞回誤判舊範圍）。
        //  (b) 其餘小距離遲到 → fecRedundantLate（多為 FEC 已重建、真實封包
        //      稍後遲到；良性，有損路徑常見）。
        int16_t sinceFrom = (int16_t)(seq - jb->lastSkipFrom);
        if (jb->lastSkipCount > 0 &&
            sinceFrom >= 0 && sinceFrom < jb->lastSkipCount &&
            quicElapsedUs(now, jb->lastSkipUs) < 100000 /* 100ms */) {
            jb->lateAfterSkip++;
        } else if (diff > -32) {
            jb->fecRedundantLate++;
        }
        return;
    }

    if (diff >= jb->slotCount) {
        quicJitterFlush(ctx, jb, ft);
        jb->deliverNextSeq = seq;
    }

    int idx = seq & jb->slotMask;
    if (jb->slots[idx].len == 0) {
        memcpy(jb->slots[idx].data, bytes, length);
        jb->slots[idx].len = (int)length;
        jb->slots[idx].arrivalUs = now;
        jb->slots[idx].pathKey = pathKey; // §Q-DUP（FEC 重建為 -1）
        jb->bufferedCount++; // §Q-PERF.4
    }

    // §Q-DUP：緩衝中的複本（slot 已佔）不計 reordered——它是另一條路徑的
    // 正常第二份，不是亂序。
    if (diff > 0 && !dupCopy) {
        jb->reordered++;
        // §5a.r3 Fix Q 診斷：記錄最大 reorder 距離（diff 峰值）
        if ((uint32_t)diff > jb->maxReorderDist)
            jb->maxReorderDist = (uint32_t)diff;
    }

    quicJitterDeliver(ctx, jb, ft);

    quicJitterCheckTimeout(ctx, jb, ft, now);
}

// §Q-IDR-JITTER-RELAX v1.5.177：failover 期間放寬 jitter timeout
// §5a.r3 v1.5.198 Fix Q：正常模式改成 RTT 自適應（1.5×RTT，夾在
// 10ms floor ~ 40ms cap）。寫死 10ms 在 ~30ms RTT 遠端路徑會把會晚到
// 的重排封包過早跳過 → 過早 unrecoverable frame + lag。
// §Q-PERF.4：從 quicJitterInsert 抽出共用——FEC 群組過期窗（§Q-PERF.3）
// 與 quicJitterPoll 也需要同一個自適應值。
static int quicJitterComputeMaxWait(QUIC_TRANSPORT_CTX* ctx) {
    if (!ctx->dupMode && quicIsFailoverActive())
        return QUIC_JITTER_MAX_WAIT_FAILOVER_US;
    uint32_t rttUs = ctx->jitterReorderRttUs;
    uint64_t normalW = QUIC_JITTER_MAX_WAIT_NORMAL_US;
    if (rttUs != 0) {
        normalW = (uint64_t)rttUs * 3 / 2; // 1.5× RTT
        if (normalW < QUIC_JITTER_MAX_WAIT_NORMAL_US) normalW = QUIC_JITTER_MAX_WAIT_NORMAL_US;
        if (normalW > QUIC_JITTER_MAX_WAIT_CAP_US)    normalW = QUIC_JITTER_MAX_WAIT_CAP_US;
    }
    if (!ctx->dupMode)
        return (int)normalW;

    // §Q-DUP：還有兩條以上路徑在送時，等待改由量到的雙路 lag 決定（p95＋餘裕）；
    // 還沒樣本時用兩條 smoothed RTT 的整個差。只剩一條在送時退回正常等待——
    // 那條的複本不會再來，等它只是白等。這裡的等待只在有缺口時生效（見
    // quicJitterCheckTimeout），乾淨依序到達完全不受影響、不加延遲。
    uint64_t now = picoquic_current_time();
    int sending = 0;
    float minRttMs = 0.0f, maxRttMs = 0.0f;
    for (int i = 0; i < ctx->subflowCount; i++) {
        QUIC_SUBFLOW* sf = &ctx->subflows[i];
        if (!sf->active || sf->picoquicDeleted || sf->rttMs <= 0.0f ||
            !quicDupPathStillSending(now, sf->lastRecvTime, (uint32_t)(sf->rttMs * 1000.0f)))
            continue; // §Q-DUP-CUT：靜默超過 max(3×RTT, 60ms) 的路等它的複本只是白等（舊版固定 1 秒，主路斷掉時缺口還要等滿雙路 lag 才跳；存活路的正常複本間隔遠小於門檻，不受影響）
        if (sending == 0 || sf->rttMs < minRttMs)
            minRttMs = sf->rttMs;
        if (sending == 0 || sf->rttMs > maxRttMs)
            maxRttMs = sf->rttMs;
        sending++;
    }
    if (sending < 2)
        return (int)normalW;
    if (!ctx->dupLagHave || now < ctx->dupLagP95AtUs ||
        now - ctx->dupLagP95AtUs >= 250000) {
        uint32_t p95Us = 0;
        ctx->dupLagHave = quicDupLagP95(&g_dupTracker, now, &p95Us);
        ctx->dupLagP95Us = p95Us;
        ctx->dupLagP95AtUs = now;
    }
    uint32_t rttDiffUs = (uint32_t)((maxRttMs - minRttMs) * 1000.0f);
    uint32_t dupWait = quicDupWaitUs(ctx->dupLagHave, ctx->dupLagP95Us, rttDiffUs);
    return dupWait > (uint32_t)normalW ? (int)dupWait : (int)normalW;
}

static void quicJitterCheckTimeout(QUIC_TRANSPORT_CTX* ctx, QUIC_JITTER_BUF* jb,
                                   unsigned char ft, uint64_t now) {
    int jitterMaxWait = quicJitterComputeMaxWait(ctx);
    jb->lastJitterMaxWait = (uint32_t)jitterMaxWait; // §5a.r3 診斷
    if (jb->bufferedCount == 0)
        return;
    // §Q-JITTER-CLOCK：quicJitterInsert 先取 now、接著 quicJitterDeliver
    // 把 lastDeliverUs 設成更晚的時間，再用舊的 now 呼叫這裡。舊版拿舊的
    // now 去減更晚的時間戳，無號下溢讓外層閘門、缺口年齡、FEC 延後三個
    // 檢查全部判成「早就逾時」→ 只要有亂序就立刻跳過（重排等待＝0）。
    // 把 now 夾到不早於 lastDeliverUs，下面的相減就不會下溢。
    if (now < jb->lastDeliverUs)
        now = jb->lastDeliverUs;
    for (int i = 0; i < jb->slotCount; i++) {
        uint16_t trySeq = (uint16_t)(jb->deliverNextSeq + i);
        int tidx = trySeq & jb->slotMask;
        if (jb->slots[tidx].len > 0) {
            // §Q-JITTER-GAP-AGE (ultrareview #4)：等待從缺口後第一個
            // 封包到達（＝缺口被看見）起算。只看 lastDeliverUs 的話，
            // 幀間空檔（60 fps 16.7 ms）已超過 10 ms floor，下一幀頭兩包
            // 只要在兩條路徑間亂序就立刻被跳過，晚 1 ms 到的那包變遺失。
            // §Q-JITTER-CLOCK（12-03）：不再取 max(arrivalUs, lastDeliverUs)，
            // 也拿掉「距上次投遞滿 jitterMaxWait」的外層閘門。那兩者讓每個
            // 缺口都要等「上一個缺口被跳過之後」再一整段 maxWait——連續
            // 丟包時等待串成一列、延遲一路累積。用實際的插入／投遞／逾時
            // 程式碼模擬（60 fps、每幀 30 包、5～10% 亂序 0.5～3 ms），只修
            // 下溢、保留這兩者時丟包 3% 交付延遲 p99＝37 ms；改成這樣＝14 ms
            // （修前 36 ms）；丟包 5% 時 114 → 15 ms，遲到被跳過的封包都是 0。
            // 每個缺口仍各自有一整段 jitterMaxWait 的等待。
            uint64_t gapBase = jb->slots[tidx].arrivalUs;
            uint64_t gapAge = quicElapsedUs(now, gapBase);
            if (gapAge < (uint64_t)jitterMaxWait)
                return;
            // §Q-PERF.7: 跳過前先看缺口是否屬於「仍有機會重建」的
            // FEC 群組——是的話讓一拍（quicJitterPoll 每 ~1ms 再來），
            // 否則 timeout 把馬上能重建的封包跳掉，重建變 late 插入
            // 白做工（T2 實測 8% 丟包下 906 次輸給 10ms floor）。
            // 絕對上限 3×maxWait 防止 parity 也全丟時卡住交付。
            if (ft == QUIC_FLOW_VIDEO &&
                gapAge < (uint64_t)jitterMaxWait * 3 &&
                quicFecGapStillCompletable(jb->deliverNextSeq, i, now,
                                           jitterMaxWait)) {
                jb->fecDeferred++;
                return;
            }
            // §5a.fix: i 是正確的跳過距離（uint16_t 模加法保證正）。
            // 舊寫法 (uint64_t)(trySeq - deliverNextSeq) 在 uint16_t
            // 邊界繞回時，int 升型導致負值轉 uint64_t 造成溢位。
            // §Q-ACCT：跳過的序號範圍（和 server 端送出紀錄對帳用；每行程最多 30 行）
            {
                static int acctSkipLogs = 0;
                if (ft == QUIC_FLOW_VIDEO && acctSkipLogs < 30) {
                    acctSkipLogs++;
                    Limelog("[VIPLE-MPQUIC] §Q-ACCT skip seq=%u count=%d sinceDeliver=%lluus gapAge=%lluus buffered=%d\n",
                            (unsigned)jb->deliverNextSeq, i,
                            (unsigned long long)quicElapsedUs(now, jb->lastDeliverUs),
                            (unsigned long long)gapAge,
                            jb->bufferedCount);
                }
            }
            jb->timedOut += (uint64_t)i;
            jb->timeoutEvents++; // §5a.r3 診斷：timeout 事件次數
            // §5a.r4 Fix Q.5：記錄這次 timeout 跳過的 seq 範圍
            // [deliverNextSeq, +i)，供 diff<0 分支判定遲到封包是否真的
            // 被 timeout 跳過（vs FEC 冗餘遲到）。i 必 >=1（slot 空才會
            // 進到 timeout 跳過）。
            jb->lastSkipFrom = jb->deliverNextSeq;
            jb->lastSkipCount = i;
            jb->lastSkipUs = now;
            jb->deliverNextSeq = (uint16_t)(jb->deliverNextSeq + i);
            quicJitterDeliver(ctx, jb, ft);
            break;
        }
    }
}

// §Q-PERF.4: 由 IO 迴圈每輪呼叫。舊行為 timeout 只在「同 flow 下一個
// datagram 到達」時（quicJitterInsert 尾端）才檢查——frame 尾包遺失後
// 若流量暫停（BBR pacing 間隙、低 fps、failover 縫隙、缺口後只到 FEC
// parity），已緩衝的封包會一直卡到下一包才放行，最壞多等一整個 frame
// interval。輪詢讓交付延遲有上界（= jitterMaxWait + 1 個 IO tick）。
// bufferedCount==0 時 O(1) 返回，常態（順序到達、buffer 空）零成本。
static void quicJitterPoll(QUIC_TRANSPORT_CTX* ctx) {
    uint64_t now = picoquic_current_time();
    for (int ft = 1; ft < QUIC_FLOW_COUNT && ft < 4; ft++) {
        QUIC_JITTER_BUF* jb = &g_jitterBufs[ft];
        if (!jb->initialized || jb->bufferedCount == 0)
            continue;
        quicJitterCheckTimeout(ctx, jb, (unsigned char)ft, now);
    }
}

// ── §5b FEC decoder ────────────────────────────────────────

// §Q-PERF.7: timeout 跳過前的 FEC 完成度檢查。skip 範圍 [startSeq,
// startSeq+count) 內任一缺漏 data seq 若屬於 active、年齡 ≤ 2×maxWait、
// 且尚未湊滿 4 個 shard 的群組 → 回傳 1（該再等，重建可能馬上發生）。
// 群組的 6 個 shard 在線路上只跨 ~1ms，年齡超過 2×maxWait 還沒湊齊
// 就是真的丟了不值得等。已湊滿（含已重建）的群組不影響 skip。
static int quicFecGapStillCompletable(uint16_t startSeq, int count,
                                      uint64_t now, int jitterMaxWaitUs) {
    uint64_t ageCap = (uint64_t)jitterMaxWaitUs * 2;
    if (g_fecGroups == NULL)
        return 0; // 配置失敗：沒有群組可等
    for (int g = 0; g < g_fecGroupCount; g++) {
        QUIC_FEC_GROUP* grp = &g_fecGroups[g];
        if (!grp->active || quicElapsedUs(now, grp->createTimeUs) > ageCap)
            continue;
        int have = 0;
        for (int b = 0; b < QUIC_FEC_DATA_SHARDS; b++)
            if (grp->dataPresent & (1 << b)) have++;
        if (have == QUIC_FEC_DATA_SHARDS)
            continue; // 完整或已重建
        for (int b = 0; b < QUIC_FEC_PARITY_SHARDS; b++)
            if (grp->parityPresent & (1 << b)) have++;
        if (have >= QUIC_FEC_DATA_SHARDS)
            continue; // 已達重建門檻（quicFecOnShard 會立即重建）
        for (int b = 0; b < QUIC_FEC_DATA_SHARDS; b++) {
            if (grp->dataPresent & (1 << b)) continue;
            uint16_t missSeq = (uint16_t)(grp->baseSeq + b);
            if ((uint16_t)(missSeq - startSeq) < (uint16_t)count)
                return 1;
        }
    }
    return 0;
}

static void quicFecTryRecover(QUIC_TRANSPORT_CTX* ctx, unsigned char ft, QUIC_FEC_GROUP* grp) {
    if (!g_fecRs || grp->maxShardLen <= 0)
        return;

    uint8_t padBufs[QUIC_FEC_TOTAL_SHARDS][QUIC_FEC_SHARD_MAX];
    uint8_t* shards[QUIC_FEC_TOTAL_SHARDS];
    uint8_t marks[QUIC_FEC_TOTAL_SHARDS];
    memset(padBufs, 0, sizeof(padBufs));

    for (int i = 0; i < QUIC_FEC_DATA_SHARDS; i++) {
        shards[i] = padBufs[i];
        if (grp->dataPresent & (1 << i)) {
            memcpy(padBufs[i], grp->shardBufs[i], grp->shardLens[i]);
            marks[i] = 0;
        } else {
            marks[i] = 1;
        }
    }
    for (int i = 0; i < QUIC_FEC_PARITY_SHARDS; i++) {
        int si = QUIC_FEC_DATA_SHARDS + i;
        shards[si] = padBufs[si];
        if (grp->parityPresent & (1 << i)) {
            memcpy(padBufs[si], grp->shardBufs[si], grp->shardLens[si]);
            marks[si] = 0;
        } else {
            marks[si] = 1;
        }
    }

    int ret = reed_solomon_decode(g_fecRs, shards, marks,
                                  QUIC_FEC_TOTAL_SHARDS, grp->maxShardLen);
    if (ret != 0) {
        g_fecFailed++;
        return;
    }

    for (int i = 0; i < QUIC_FEC_DATA_SHARDS; i++) {
        if (!(grp->dataPresent & (1 << i))) {
            int origLen = (int)grp->originalLens[i];
            if (origLen <= 0 || origLen > QUIC_FEC_SHARD_MAX)
                origLen = grp->maxShardLen;

            uint8_t recoveredPkt[QUIC_DGRAM_HEADER_SIZE + QUIC_FEC_SHARD_MAX];
            QUIC_DGRAM_HEADER recHdr;
            recHdr.flowType = ft;
            recHdr.reserved = (uint8_t)(i + 1);
            recHdr.seq = htons((uint16_t)(grp->baseSeq + i));
            memcpy(recoveredPkt, &recHdr, QUIC_DGRAM_HEADER_SIZE);
            memcpy(recoveredPkt + QUIC_DGRAM_HEADER_SIZE, shards[i], origLen);

            g_fecInsertingRecovered = 1; // §Q-PERF.8
            quicJitterInsert(ctx, ft, recoveredPkt,
                             QUIC_DGRAM_HEADER_SIZE + origLen, -1); // §Q-DUP：重建封包無路徑
            g_fecInsertingRecovered = 0;
            g_fecRecovered++;
            grp->recovered++;
            grp->dataPresent |= (1 << i);
        }
    }
}

static void quicFecOnShard(QUIC_TRANSPORT_CTX* ctx, unsigned char ft,
    uint8_t fecInfo, uint16_t seq, uint8_t* payload, int payloadLen) {

    int isParity = (fecInfo & QUIC_FEC_PARITY_FLAG) != 0;
    int shardNum = (int)(fecInfo & 0x7F);
    if (shardNum < 1)
        return;
    int shardIndex;
    uint16_t baseSeq;

    if (isParity) {
        shardIndex = QUIC_FEC_DATA_SHARDS + (fecInfo & 0x7F) - 1;
        baseSeq = seq;
    } else {
        shardIndex = (fecInfo & 0x7F) - 1;
        // §REVIEW-1103：資料分片編號超過資料槽數時不可落進 parity 槽（只會讓 RS 用錯資料）
        if (shardIndex >= QUIC_FEC_DATA_SHARDS)
            return;
        baseSeq = (uint16_t)(seq - shardIndex);
    }

    if (shardIndex < 0 || shardIndex >= QUIC_FEC_TOTAL_SHARDS)
        return;

    // §Q-PERF.3: 舊式 gi = baseSeq % 8 在 baseSeq stride=4（server 端
    // parity 用 baseSeq、不消耗 seq）下 gcd(4,8)=4 → 只用到 2 個 bucket，
    // in-flight 窗僅 8 個封包。改 (baseSeq >> 2) 讓相鄰群組必落不同
    // bucket、32 槽全用上。reinject 造成的 baseSeq 偏移不影響（僅 hash）。
    // §Q-DUP：群組數跟等待成比例放大（只放大不縮小：縮小會讓在飛群組換
    // bucket）。等待由 quicJitterComputeMaxWait 決定（dup 時是雙路 lag），
    // 所以慢路徑複本要等多久，群組就先放大到撐得住。
    int fecWaitUs = quicJitterComputeMaxWait(ctx);
    if (g_ctx.dupMode) {
        int wantGroups = quicDupFecGroupCount(1, (uint32_t)fecWaitUs);
        if (wantGroups > g_fecGroupCount)
            g_fecGroupCount = wantGroups;
    }
    if (g_fecGroups == NULL)
        return; // 配置失敗：本 shard 不進 FEC（data shard 仍會由 jitter 那條路進去）
    int gi = (int)((uint16_t)(baseSeq >> 2) % (uint16_t)g_fecGroupCount);
    QUIC_FEC_GROUP* grp = &g_fecGroups[gi];
    uint64_t now = picoquic_current_time();

    // §Q-PERF.3: 過期窗從寫死 50ms 改為跟隨 §5a 自適應 jitter timeout
    // （2×，下限 50ms）。failover 期間 jitter 願意等 200ms，FEC 群組卻
    // 50ms 就作廢——WiFi 冷啟動 IDR shard 間距 >50ms 時 FEC 完全幫不上。
    // §Q-DUP：dup 的等待本就跟著 lag 走，過期窗自動放大到 2×lag 等待。
    {
        uint64_t expiryUs = (uint64_t)fecWaitUs * 2;
        if (expiryUs < 50000) expiryUs = 50000;
        if (grp->active && (grp->baseSeq != baseSeq ||
                            quicElapsedUs(now, grp->createTimeUs) > expiryUs)) {
            if ((grp->dataPresent & 0x0F) != 0x0F)
                g_fecEvictedIncomplete++; // §Q-PERF.3 診斷
            grp->active = 0;
        }
    }

    if (!grp->active) {
        memset(grp, 0, sizeof(*grp));
        grp->baseSeq = baseSeq;
        grp->active = 1;
        grp->createTimeUs = now;
    }

    if (isParity) {
        int pi = shardIndex - QUIC_FEC_DATA_SHARDS;
        if (pi >= 0 && pi < QUIC_FEC_PARITY_SHARDS &&
            !(grp->parityPresent & (1 << pi)) &&
            payloadLen > QUIC_FEC_META_SIZE) {
            for (int i = 0; i < QUIC_FEC_DATA_SHARDS; i++) {
                uint16_t origLen;
                memcpy(&origLen, payload + i * 2, 2);
                grp->originalLens[i] = ntohs(origLen);
            }
            int parityDataLen = payloadLen - QUIC_FEC_META_SIZE;
            if (parityDataLen > QUIC_FEC_SHARD_MAX)
                parityDataLen = QUIC_FEC_SHARD_MAX;
            memcpy(grp->shardBufs[shardIndex],
                   payload + QUIC_FEC_META_SIZE, parityDataLen);
            grp->shardLens[shardIndex] = parityDataLen;
            if (parityDataLen > grp->maxShardLen)
                grp->maxShardLen = parityDataLen;
            grp->parityPresent |= (1 << pi);
        }
    } else {
        if (!(grp->dataPresent & (1 << shardIndex))) {
            int copyLen = payloadLen;
            if (copyLen > QUIC_FEC_SHARD_MAX)
                copyLen = QUIC_FEC_SHARD_MAX;
            memcpy(grp->shardBufs[shardIndex], payload, copyLen);
            grp->shardLens[shardIndex] = copyLen;
            if (copyLen > grp->maxShardLen)
                grp->maxShardLen = copyLen;
            grp->dataPresent |= (1 << shardIndex);
        }
    }

    int dataCount = 0, parityCount = 0;
    for (int i = 0; i < QUIC_FEC_DATA_SHARDS; i++)
        if (grp->dataPresent & (1 << i)) dataCount++;
    for (int i = 0; i < QUIC_FEC_PARITY_SHARDS; i++)
        if (grp->parityPresent & (1 << i)) parityCount++;

    if (dataCount < QUIC_FEC_DATA_SHARDS &&
        (dataCount + parityCount) >= QUIC_FEC_DATA_SHARDS) {
        quicFecTryRecover(ctx, ft, grp);
    }
}

// ── picoquic callbacks ──────────────────────────────────────

// §Q-DUP：datagram 的 stream_id 在啟用 path callbacks 時是 picoquic 的
// unique_path_id（frames.c 的 datagram frame 解碼把 path_x->unique_path_id
// 放在 stream_id 欄位；本檔在 quicConnect／quicServerStart 都呼叫了
// picoquic_enable_path_callbacks_default）。對應到 subflow slot 當 pathKey。
// 對不到（路徑已刪／slot 回收）時用 picoquic id 加偏移保持可分辨；若哪天
// path callbacks 被關，全部會對到 path 0，lag 量不到就退回 RTT 差（不猜測）。
static int quicDupPathKeyFor(uint64_t picoquicPathId)
{
    for (int i = 0; i < g_ctx.subflowCount; i++) {
        if (g_ctx.subflows[i].picoquicPathId == picoquicPathId &&
            !g_ctx.subflows[i].picoquicDeleted)
            return i;
    }
    return 64 + (int)(picoquicPathId & 0x3f);
}

static int quicDgramCallback(picoquic_cnx_t* cnx,
    uint64_t stream_id, uint8_t* bytes, size_t length,
    picoquic_call_back_event_t fin_or_event, void* callback_ctx,
    void* stream_ctx) {
    QUIC_TRANSPORT_CTX* ctx = (QUIC_TRANSPORT_CTX*)callback_ctx;
    (void)stream_ctx;

    switch (fin_or_event) {
    case picoquic_callback_datagram:
        if (length >= QUIC_DGRAM_HEADER_SIZE) {
            PQUIC_DGRAM_HEADER hdr = (PQUIC_DGRAM_HEADER)bytes;
            unsigned char ft = hdr->flowType;
            g_ctx.stallLastDgramUs = picoquic_current_time();  // §Q-STALL-DGRAM
            // §K.10 diag: per-flow 接收計數
            {
                if (ft < QUIC_FLOW_COUNT) {
                    g_dgramsRecvByFlow[ft]++;
                    g_bytesRecvByFlow[ft] += (uint64_t)length;
                }
                // 首筆 datagram 記錄
                static int firstLogCount = 0;
                if (firstLogCount < 3) {
                    firstLogCount++;
                    Limelog("[VIPLE-MPQUIC] §K.10 recv dgram flow=%d len=%d seq=%u\n",
                            (int)ft, (int)length, (unsigned)ntohs(hdr->seq));
                }
            }
            // §Q-DUP：這封包從哪條路徑來（stream_id＝unique_path_id，見上方 helper）
            int dupPathKey = ctx->dupMode ? quicDupPathKeyFor(stream_id) : -1;
            // §5b FEC + §5a jitter buffer dispatch（§Q-PUNCH 的 RSP 在這之前攔下，不進 jitter）
            if (ft == QUIC_FLOW_PUNCH) {
                // §Q-PUNCH：只收進行中那次交換的 RSP（nonce 對上才算），欄位先寫、旗標（attempt）最後寫。
                // 這裡在 IO 執行緒、持 picoquicMutex，不呼叫任何會等或取鎖的函式。
                QUIC_PUNCH_MSG punchMsg;
                if (ctx->punchPendingAttempt != 0 &&
                    length >= QUIC_DGRAM_HEADER_SIZE &&
                    quicPunchDecodeMsg(bytes + QUIC_DGRAM_HEADER_SIZE,
                                       (int)(length - QUIC_DGRAM_HEADER_SIZE),
                                       &punchMsg) == 0 &&
                    punchMsg.type == QUIC_PUNCH_MSG_RSP &&
                    memcmp(punchMsg.nonce, ctx->punchPendingNonce, QUIC_PUNCH_NONCE_LEN) == 0) {
                    ctx->punchRspIpv4Host = punchMsg.ipv4HostOrder;
                    ctx->punchRspPortHost = punchMsg.portHostOrder;
                    ctx->punchRspAttempt = ctx->punchPendingAttempt;
                }
            } else if (hdr->reserved == 0 || ft != QUIC_FLOW_VIDEO) {
                quicJitterInsert(ctx, ft, bytes, (int)length, dupPathKey);
            } else if (hdr->reserved & QUIC_FEC_PARITY_FLAG) {
                uint8_t* payload = bytes + QUIC_DGRAM_HEADER_SIZE;
                int payloadLen = (int)(length - QUIC_DGRAM_HEADER_SIZE);
                quicFecOnShard(ctx, ft, hdr->reserved,
                               ntohs(hdr->seq), payload, payloadLen);
            } else {
                uint8_t* payload = bytes + QUIC_DGRAM_HEADER_SIZE;
                int payloadLen = (int)(length - QUIC_DGRAM_HEADER_SIZE);
                quicFecOnShard(ctx, ft, hdr->reserved,
                               ntohs(hdr->seq), payload, payloadLen);
                quicJitterInsert(ctx, ft, bytes, (int)length, dupPathKey);
            }
        }
        // Per-subflow lastRecvTime is updated by the I/O thread directly
        // when recvfrom returns on a given socket (the I/O thread knows
        // which subflow socket fired). §Q-DUP 的路徑身分走 callback 的
        // stream_id（unique_path_id，見 quicDupPathKeyFor）。這裡另 bump
        // 全域存活訊號當粗略的「連線還活著」判據。
        break;

    case picoquic_callback_stream_data:
    case picoquic_callback_stream_fin:
        if (stream_id == 0 && ctx->recvCallbacks[QUIC_FLOW_CONTROL]) {
            ctx->recvCallbacks[QUIC_FLOW_CONTROL](
                QUIC_FLOW_CONTROL, bytes, (int)length,
                ctx->recvContexts[QUIC_FLOW_CONTROL]);
        }
        break;

    case picoquic_callback_ready:
        // Handshake complete — now we can enable datagram sends.
        // picoquic_mark_datagram_ready signals to the stack that the
        // application has datagrams to send; without it, the callback
        // path is never asked for outbound datagrams.
        Limelog("[VIPLE-MPQUIC] Connection ready (handshake complete)\n");
        picoquic_mark_datagram_ready(cnx, 1);
        // §Q-SESSION-TOKEN（R020）：場次證明必須是 stream #0 的第一則。這裡在 IO 執行緒、已持有 picoquicMutex
        // （不可呼叫 quicSendStream，會重複取鎖）；其他執行緒的 quicSendStream 要等這一輪放鎖，所以一定排在後面。
        // 不在握手前預先排入：沒有指紋時可能用 0-RTT，early data 會被重送攻擊
        if (s_proofPending) {
            s_proofPending = 0;
            int canSendProof = 1;
            if (s_proofCertBound) {
                if (!s_peerCertDigestValid) {
                    canSendProof = 0;
                    Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: cannot present the certificate-bound session proof: "
                            "no server certificate digest after the handshake - the host will close this QUIC connection\n");
                } else {
                    unsigned char input[QUIC_SESSION_PROOF_INPUT_V2_LEN];
                    unsigned char proof[QUIC_SESSION_PROOF_LEN];
                    int inputLen = quicProofBuildHmacInputV2(s_proofNonce, s_peerCertSha256, input);
                    PltHmac256((const unsigned char*)StreamConfig.remoteInputAesKey, QUIC_SESSION_KEY_LEN,
                               input, inputLen, proof);
                    quicProofBuildMessage(proof, s_proofMsg);
                    memset(proof, 0, sizeof(proof));
                    memset(input, 0, sizeof(input));
                }
            }
            if (canSendProof && picoquic_add_to_stream(cnx, 0, s_proofMsg, sizeof(s_proofMsg), 0) == 0) {
                Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: session proof sent on stream #0 (server certificate %s)%s\n",
                        s_pinVerified ? "pinned" : "not pinned",
                        s_proofCertBound ? " [certificate-bound]" : "");
            } else if (canSendProof) {
                Limelog("[VIPLE-MPQUIC] §Q-SESSION-TOKEN: queuing the session proof failed - the host will close this QUIC connection\n");
            }
            memset(s_proofMsg, 0, sizeof(s_proofMsg));
        }
        break;

    case picoquic_callback_close:
    case picoquic_callback_application_close:
        // §MP-CLOSE-DIAG 2026-09-29：記錄關閉原因（Frame 雙路徑實測：主路徑被刪後
        // 1 s 連線就關，log 看不出是本端逾時、協定錯誤還是對端關閉）。
        Limelog("[VIPLE-MPQUIC] Connection closed (%s) local=0x%llx remote=0x%llx app=0x%llx paths=%d\n",
                fin_or_event == picoquic_callback_close ? "transport" : "application",
                (unsigned long long)picoquic_get_local_error(cnx),
                (unsigned long long)picoquic_get_remote_error(cnx),
                (unsigned long long)picoquic_get_application_error(cnx),
                cnx->nb_paths);
        break;

    case picoquic_callback_path_available: {
        // picoquic passes the unique_path_id in stream_id for path events.
        // Mark the corresponding subflow active (it may have been pending
        // since quicAddSubflow probed it before the path validated).
        Limelog("[VIPLE-MPQUIC] Path available: id=%llu\n",
                (unsigned long long)stream_id);
        for (int i = 0; i < ctx->subflowCount; i++) {
            if (ctx->subflows[i].picoquicPathId == stream_id) {
                if (!ctx->subflows[i].active) {
                    ctx->subflows[i].active = true;
                    ctx->subflows[i].lastRecvTime = picoquic_current_time();

                    // §5c: jitter buffer + FEC 就位後允許多路徑 available。
                    // keepAsStandby 路徑（cellular 等）仍維持 standby。
                    // §CELL-BIND：meteredStandby（dup 場次的計量路徑）也維持 backup。
                    if (ctx->subflows[i].keepAsStandby || ctx->subflows[i].meteredStandby) {
                        if (ctx->subflows[i].meteredStandby) {
                            // 建路徑時那次 PATH_BACKUP 可能在對方還不知道這條路徑時就被丟掉，
                            // 驗證通過後強制重送一次（清 wrapper 快取才不會被去重掉），
                            // 否則 host 端 latch 不到這條是 standby。
                            ctx->subflows[i].lastSetStatusPlus1 = 0;
                        }
                        quicSetPathStatusTracked(&ctx->subflows[i],
                                                 picoquic_path_status_backup);
                    } else {
                        quicSetPathStatusTracked(&ctx->subflows[i],
                                                 picoquic_path_status_available);
                    }

                    if (ctx->subflows[i].keepAsStandby || ctx->subflows[i].meteredStandby) {
                        Limelog("[VIPLE-MPQUIC] Path %llu validated, "
                                "backup/standby (if %d, ICMP RTT=%u ms)\n",
                                (unsigned long long)stream_id,
                                ctx->subflows[i].interfaceIndex,
                                ctx->subflows[i].icmpRttMs);
                    } else {
                        Limelog("[VIPLE-MPQUIC] Path %llu validated, "
                                "backup/failover-ready (if %d)\n",
                                (unsigned long long)stream_id,
                                ctx->subflows[i].interfaceIndex);
                    }

                    if (ctx->failoverCallback) {
                        ctx->failoverCallback(ctx->subflows[i].id,
                            ctx->subflows[i].interfaceIndex,
                            true, ctx->failoverContext);
                    }
                }
                break;
            }
        }
        break;
    }

    case picoquic_callback_path_quality_changed: {
        // §Q-MP-DYN-STANDBY: picoquic 偵測到路徑 RTT 變化超過訂閱閾值。
        // 強制 health check 立即重跑（重設計時器），讓 dynamic standby
        // 邏輯在下一個 IO tick 中及早執行，不等固定 500ms 週期。
        ctx->lastHealthCheck = 0;
        break;
    }

    case picoquic_callback_path_suspended:
    case picoquic_callback_path_deleted: {
        Limelog("[VIPLE-MPQUIC] Path %s: id=%llu\n",
                fin_or_event == picoquic_callback_path_deleted
                    ? "deleted" : "suspended",
                (unsigned long long)stream_id);
        bool wasNonStandbyActive = false;
        int killedIfIdx = -1;
        for (int i = 0; i < ctx->subflowCount; i++) {
            if (ctx->subflows[i].picoquicPathId == stream_id) {
                // 紀錄這個被刪/暫停的路徑是不是 non-standby 活躍路徑——
                // 若是，下面要做緊急 standby 升級。
                wasNonStandbyActive = ctx->subflows[i].active &&
                                      !ctx->subflows[i].keepAsStandby;
                killedIfIdx = ctx->subflows[i].interfaceIndex;

                ctx->subflows[i].active = false;
                if (fin_or_event == picoquic_callback_path_deleted) {
                    // §Q-DYN-PATH: 標記為 picoquic 永久刪除。slot 會在
                    // 下一次 quicRecheckPaths() 週期中被回收（重新探測
                    // 同一介面）或讓出給新介面使用。
                    ctx->subflows[i].picoquicDeleted = true;
                }
                else {
                    // §Q-REVIVE-STANDBY (Fix A5): suspended（未刪除）的
                    // 路徑之後可能復活——與 INACTIVE 標記一致，先進
                    // standby，促升走 REGAIN 的 dwell + liveness。
                    // §Q-DUP：不進 standby，復活時 path_available 直接回 available。
                    if (!ctx->dupMode) {
                        ctx->subflows[i].keepAsStandby = true;
                        ctx->subflows[i].regainEligibleAt = 0;
                        ctx->subflows[i].lastStandbyProbeOk = 0;
                    }
                }
                // §Q-STANDBY-REGAIN: 剛 regain 的介面被 picoquic 判死
                // → flap 退避
                quicNoteRegainFlap(ctx->subflows[i].interfaceIndex,
                                   picoquic_current_time());
                if (ctx->failoverCallback) {
                    ctx->failoverCallback(ctx->subflows[i].id,
                        ctx->subflows[i].interfaceIndex,
                        false, ctx->failoverContext);
                }
                break;
            }
        }

        // §Q-MP-EMERGENCY-PROMOTE 2026-05-27:
        // picoquic 直接刪除一個 non-standby active 路徑時，繞過了 health
        // check 的 5-timeout failover 邏輯。檢查是否還有其他 non-standby
        // 活躍路徑；若沒有，立即升級任意 standby 路徑頂上。
        //
        // 歷史教訓：v1.5.143 1080p180 串流，主路徑（Ethernet）被 picoquic
        // 刪除後，Tailscale standby 路徑始終閒置（rx=1KB 整場），
        // 串流陷入 "Waiting for IDR frame" 死亡螺旋 1 分鐘以上。
        if (wasNonStandbyActive) {
            int activeNonStandbyCount = 0;
            for (int j = 0; j < ctx->subflowCount; j++) {
                QUIC_SUBFLOW* sf = &ctx->subflows[j];
                if (sf->active && !sf->keepAsStandby && !sf->picoquicDeleted)
                    activeNonStandbyCount++;
            }
            if (activeNonStandbyCount == 0) {
                // §Q-MP-EMERGENCY-PROMOTE v3 (2026-05-27)：兩階段挑選——
                // 先在「非 VPN」standby 裡挑 best-RTT；若無，再 fallback
                // 到 VPN standby。
                //
                // 使用者洞察：VPN（Tailscale 等）物理上常走主介面的網路
                // 堆疊。主介面死掉時 VPN 也會跟著失效一段時間。所以
                // EMERGENCY-PROMOTE 不該優先挑 VPN，即使其 RTT 較低
                // （那個 RTT 是底層健康時測到的，已經失效）。
                int bestJ = -1;
                float bestRttMs = 1e9f;

                for (int pass = 0; pass < 2 && bestJ < 0; pass++) {
                    for (int j = 0; j < ctx->subflowCount; j++) {
                        QUIC_SUBFLOW* candidate = &ctx->subflows[j];
                        if (!candidate->keepAsStandby ||
                            !candidate->active ||
                            candidate->picoquicDeleted)
                            continue;
                        bool isVpn = (candidate->type == LC_NETIF_TYPE_VPN);
                        if (pass == 0 && isVpn) continue;       // 跳過 VPN
                        if (pass == 1 && !isVpn) continue;      // 只看 VPN

                        float effRtt = (candidate->rttMs > 0)
                            ? candidate->rttMs
                            : (float)candidate->icmpRttMs;
                        if (effRtt < bestRttMs) {
                            bestRttMs = effRtt;
                            bestJ = j;
                        }
                    }
                }

                if (bestJ >= 0) {
                    QUIC_SUBFLOW* candidate = &ctx->subflows[bestJ];
                    int j = bestJ;
                    candidate->keepAsStandby = false;
                    candidate->recoveryStandbyUntil = 0; // emergency 覆蓋 recovery grace
                    quicResetSubflowHealthOnPromote(candidate,
                                                    picoquic_current_time());
                    quicSetPathStatusTracked(candidate,
                                             picoquic_path_status_available);
                    // §REVIEW-1213 H25：slot 0 回歸不算 failover。
                    // §Q-DUP：不進 failover 狀態。
                    if (!ctx->dupMode)
                        ctx->failoverPromotedSlot =
                            quicFailoverSlotAfterPromote(j);
                    Limelog("[VIPLE-MPQUIC] §Q-MP-EMERGENCY-PROMOTE: "
                            "primary if %d killed by picoquic, no other "
                            "active non-standby paths — promoting "
                            "standby subflow %d (if %d, slot %d, %s, "
                            "RTT=%.1fms) to available\n",
                            killedIfIdx,
                            candidate->id,
                            candidate->interfaceIndex, j,
                            (candidate->type == LC_NETIF_TYPE_VPN)
                                ? "VPN-fallback" : "non-VPN",
                            bestRttMs);
                    if (ctx->failoverCallback) {
                        ctx->failoverCallback(
                            candidate->id,
                            candidate->interfaceIndex,
                            true, ctx->failoverContext);
                    }
                }
            }
        }
        break;
    }

    default:
        break;
    }

    return 0;
}

// ── I/O thread ──────────────────────────────────────────────

static void quicIoThreadProc(void* context) {
    QUIC_TRANSPORT_CTX* ctx = (QUIC_TRANSPORT_CTX*)context;
    unsigned char recvBuf[2048];
    unsigned char sendBuf[2048];
    SOCKET serverSock = INVALID_SOCKET;

    // In server mode, bind the listening socket
    if (ctx->isServer) {
        struct sockaddr_in6 listenAddr;
        memset(&listenAddr, 0, sizeof(listenAddr));
        listenAddr.sin6_family = AF_INET6;
        listenAddr.sin6_port = htons(ctx->serverPort);
        listenAddr.sin6_addr = in6addr_any;

        serverSock = createSocket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP, false);
        if (serverSock == INVALID_SOCKET) {
            Limelog("[VIPLE-MPQUIC] Failed to create server socket\n");
            return;
        }

        int v6only = 0;
        setsockopt(serverSock, IPPROTO_IPV6, IPV6_V6ONLY,
                   (const char*)&v6only, sizeof(v6only));

        if (bind(serverSock, (struct sockaddr*)&listenAddr,
                 sizeof(listenAddr)) != 0) {
            Limelog("[VIPLE-MPQUIC] Failed to bind server socket\n");
            closeSocket(serverSock);
            return;
        }
    }

    while (ctx->ioRunning) {
        struct sockaddr_storage peerAddr;
        SOCKADDR_LEN peerLen = sizeof(peerAddr);
        uint64_t currentTime = picoquic_current_time();

        // Build fd_set for all subflow sockets + server socket
        fd_set readSet;
        struct timeval tv;
        tv.tv_sec = 0;
        // §REVIEW-1224 P5-7：不修——這裡與影像、音訊接收執行緒的 1 ms 輪詢平均各多約 1 ms，閒置時每秒醒約 1500 次
        //（單核不到 1%）。MP-QUIC 在桌面與 Android 都預設關閉，而這個迴圈的節拍同時推動多路徑的探測與復原，改了要整套重驗。
        // 要預設開啟時再做，先只讓環形緩衝有資料時叫醒接收執行緒，不動這個迴圈。
        tv.tv_usec = 1000; // 1ms poll
        FD_ZERO(&readSet);

        SOCKET maxSock = INVALID_SOCKET;

        if (ctx->isServer && serverSock != INVALID_SOCKET) {
            FD_SET(serverSock, &readSet);
            maxSock = serverSock;
        }

        // Poll ALL subflow sockets (multipath: each path has its own socket)
        // §REVIEW-1215 R090：不修——這裡在 picoquicMutex 外讀 subflowCount 與 sock，復原執行緒的 quicAddSubflowEx 也在
        // 取鎖前關掉死 slot 的 socket。後果是那一輪 select 失敗或多一次空收（§Q-SELECT-GUARD-FIX 已處理），POSIX 上
        // fd 號被重用的那一半沒有找到實際走得到的順序。把 fd_set 快照與關閉都移進鎖內會動到每毫秒一輪的 IO 迴圈
        // 與多路徑復原的時序，要重跑網路回歸
        for (int i = 0; i < ctx->subflowCount; i++) {
            if (ctx->subflows[i].sock != INVALID_SOCKET) {
                FD_SET(ctx->subflows[i].sock, &readSet);
                if (ctx->subflows[i].sock > maxSock || maxSock == INVALID_SOCKET) {
                    maxSock = ctx->subflows[i].sock;
                }
            }
        }

        int selRet = 0;
        if (maxSock != INVALID_SOCKET) {
            selRet = select((int)(maxSock + 1), &readSet, NULL, NULL, &tv);
            // §Q-SELECT-GUARD-FIX (review)：select() 若集合含無效 fd 會立即
            // 回 SOCKET_ERROR（Windows WSAENOTSOCK）且不消耗 timeout——下方
            // recv 區塊被 selRet>0 gate 住全部跳過、迴圈無延遲空轉燒滿一核。
            // 主因（回收死 slot 留壞 handle）已於 quicAddSubflowEx 修掉，此處
            // 為防禦縱深：select 失敗時睡 1ms 避免 busy-spin（下一輪 fd_set
            // 重建，瞬時一次失敗無害）。
            if (selRet < 0) {
                PltSleepMs(1);
            }
        } else {
            PltSleepMs(1);
        }

        // §MP-ADV-MUTEX: picoquic 不是 thread-safe。Connection thread
        // 的 Phase B (quicAddSubflowEx → picoquic_probe_new_path) 和
        // 送出 thread (quicSendOnPath → picoquic_queue_datagram_frame)
        // 可能同時存取 picoquic 內部狀態。Lock 涵蓋所有 picoquic 呼叫：
        // incoming_packet、prepare_next_packet、get_path_quality 等。
        // select() 和 fd_set 建構在 lock 外（不碰 picoquic 狀態）。
        PltLockMutex(&g_ctx.picoquicMutex);

        // §K.13 UAF fix 2026-05-26 — 防 picoquic 內部 mass path-deletion
        // 期間 cnx->path[0]->first_tuple-> ... NULL deref（sender.c:826
        // picoquic_predict_packet_header_length 已實證命中）。兩道 bail：
        //
        // (a) cnx state 已進 disconnecting/disconnected — picoquic 自己
        //     在 close 流程，再 prepare_next_packet 一定踩雷。
        // (b) cnx state 還是 ready 但所有 subflow path 都被 picoquic 刪
        //     完了——這時 picoquic 內部 cnx->path[0] 可能 transient 為
        //     NULL/half-freed（callback 已 fire，但 array shift 還沒
        //     原子完成）。用 picoquic_get_path_quality 對任一未刪 subflow
        //     的 unique_path_id 查一次：成功表示 picoquic 真的還持有它，
        //     全部都 fail 表示 picoquic 已沒可用 path 但 cnx 還來不及變
        //     disconnecting，我們就主動 bail。
        if (ctx->cnx == NULL ||
            picoquic_get_cnx_state(ctx->cnx) >= picoquic_state_disconnecting) {
            PltUnlockMutex(&g_ctx.picoquicMutex);
            Limelog("[VIPLE-MPQUIC] §K.13 IO loop bail: cnx state >= "
                    "disconnecting, stopping cleanly\n");
            ctx->ioRunning = false;
            ctx->ioDead = 1;          // §Q-K13-ZOMBIE-FIX：通知上層 QUIC 已死
            ctx->recoveryRunning = false; // 停掉 recovery thread 的無效 probe
            break;
        }
        {
            int alivePaths = 0;
            for (int i = 0; i < ctx->subflowCount; i++) {
                if (ctx->subflows[i].picoquicDeleted) continue;
                picoquic_path_quality_t pq;
                memset(&pq, 0, sizeof(pq));
                if (picoquic_get_path_quality(ctx->cnx,
                        ctx->subflows[i].picoquicPathId, &pq) == 0) {
                    alivePaths = 1;
                    break;
                }
                // get_path_quality fail 表示 picoquic 已不認 unique_path_id
                // (路徑被刪但 callback 還沒 fire / 我們 picoquicDeleted 旗
                // 標還沒設)。標起來避免下次 iteration 再查。
                ctx->subflows[i].picoquicDeleted = true;
            }
            if (alivePaths == 0 && ctx->subflowCount > 0) {
                PltUnlockMutex(&g_ctx.picoquicMutex);
                Limelog("[VIPLE-MPQUIC] §K.13 IO loop bail: picoquic has 0 "
                        "alive paths but cnx state=%d, stopping before "
                        "next picoquic_prepare_next_packet hits a NULL "
                        "path[0]\n",
                        (int)picoquic_get_cnx_state(ctx->cnx));
                ctx->ioRunning = false;
                ctx->ioDead = 1;          // §Q-K13-ZOMBIE-FIX：通知上層 QUIC 已死
                ctx->recoveryRunning = false; // 停掉 recovery thread 的無效 probe
                break;
            }
        }

        if (selRet > 0) {
            // Check server socket
            if (ctx->isServer && serverSock != INVALID_SOCKET &&
                FD_ISSET(serverSock, &readSet)) {
                peerLen = sizeof(peerAddr);
                SOCK_RET recvLen = recvfrom(serverSock, (char*)recvBuf,
                    sizeof(recvBuf), 0,
                    (struct sockaddr*)&peerAddr, &peerLen);
                // §QUIC-MAXPKT（對應上游 picoquic 06c9eebe／132ba611）：picoquic 能處理的封包上限是
                // PICOQUIC_MAX_PACKET_SIZE，更大的 datagram 不交給它。
                if (recvLen > 0 && recvLen <= (SOCK_RET)PICOQUIC_MAX_PACKET_SIZE) {
                    picoquic_incoming_packet(ctx->quic,
                        recvBuf, (size_t)recvLen,
                        (struct sockaddr*)&peerAddr,
                        (struct sockaddr*)&((struct sockaddr_in6){
                            .sin6_family = AF_INET6,
                            .sin6_port = htons(ctx->serverPort),
                            .sin6_addr = in6addr_any
                        }),
                        0, 0, currentTime);
                }
            }

            // Check each subflow socket — drain pending packets.
            // Sockets are non-blocking; the inner loop exits on
            // EWOULDBLOCK. Reading multiple packets per select
            // reduces the overhead of mutex unlock → fd_set rebuild
            // → select → mutex lock per packet. After each batch,
            // picoquic_prepare_next_packet sends ACKs promptly.
            for (int i = 0; i < ctx->subflowCount; i++) {
                SOCKET sf = ctx->subflows[i].sock;
                if (sf != INVALID_SOCKET && FD_ISSET(sf, &readSet)) {
                    int pktsThisSocket = 0;
                    while (pktsThisSocket < 16) {
                        peerLen = sizeof(peerAddr);
                        SOCK_RET recvLen = recvfrom(sf, (char*)recvBuf,
                            sizeof(recvBuf), 0,
                            (struct sockaddr*)&peerAddr, &peerLen);
                        if (recvLen <= 0)
                            break;
                        pktsThisSocket++;
                        // §QUIC-MAXPKT：同上；太大的 datagram 也不算進這條路徑的統計與存活時間
                        if (recvLen > (SOCK_RET)PICOQUIC_MAX_PACKET_SIZE)
                            continue;
                        // §Q-PUNCH：交棒給 subflow 後 host 可能還會送幾包探測（共 20 包），那不是 QUIC，不丟 picoquic。
                        // 只在打洞場次啟用（沒協商的場次收包路徑逐項不變）。
                        if (ctx->punchMode && quicPunchLooksLikeProbe(recvBuf, (int)recvLen))
                            continue;
                        ctx->subflows[i].lastRecvTime = currentTime;
                        ctx->subflows[i].bytesRecv += (uint64_t)recvLen;
                        ctx->subflows[i].pktsRecv++;  // §Q-ACCT
                        if (!ctx->subflows[i].active) {
                            ctx->subflows[i].active = true;
                            ctx->subflows[i].consecutiveTimeouts = 0;
                        }
                        picoquic_incoming_packet(ctx->quic,
                            recvBuf, (size_t)recvLen,
                            (struct sockaddr*)&peerAddr,
                            (struct sockaddr*)&ctx->subflows[i].localAddr,
                            ctx->subflows[i].interfaceIndex,
                            0, currentTime);
                    }
                }
            }
        }

        // §5c: 多路徑 available guard — 所有 active non-standby 路徑
        // 設為 available，讓 picoquic ECF scheduler 自行選路。
        // §K.13 UAF fix: 使用 API 而非直接 access cnx->path[]。
        // §Q-PERF.2: 改走 quicSetPathStatusTracked 去重——舊版每 ~1ms
        // 對每條 path 無條件重設，每次都排一個 PATH_AVAILABLE/BACKUP
        // frame 上線路（picoquic 不去重）。
        if (ctx->cnx != NULL && ctx->subflowCount > 1 &&
            picoquic_get_cnx_state(ctx->cnx) < picoquic_state_disconnecting) {
            for (int i = 0; i < ctx->subflowCount; i++) {
                if (ctx->subflows[i].picoquicDeleted) continue;
                picoquic_path_status_enum st;
                // §CELL-BIND：meteredStandby 路徑維持 backup（host latch 後在它那邊升回 available
                // 讓佇列送出；我們的 wrapper 快取會去重，不會來回打架）
                if (!ctx->subflows[i].active || ctx->subflows[i].keepAsStandby ||
                    ctx->subflows[i].meteredStandby) {
                    st = picoquic_path_status_backup;
                } else {
                    st = picoquic_path_status_available;
                }
                (void)quicSetPathStatusTracked(&ctx->subflows[i], st);
            }
        }

        // Process picoquic state machine.
        // picoquic_prepare_next_packet takes the QUIC context (not a cnx)
        // and walks the wake queue internally; the lastCnx output tells us
        // which connection it sent for.
        while (true) {
            struct sockaddr_storage destAddr, localAddr;
            int ifIndex = 0;
            size_t sendLen = 0;
            picoquic_connection_id_t logCid;
            picoquic_cnx_t* lastCnx = NULL;

            // §Q-LOSS-ACKONLY：遺失判定都在 prepare 裡做，前後各數一次純 ACK 封包（全程握著 picoquicMutex）
            QUIC_ACKONLY_SNAP ackSnap;
            quicAckOnlySnapshot(ctx->cnx, &ackSnap);

            int ret = picoquic_prepare_next_packet(ctx->quic,
                picoquic_current_time(),
                sendBuf, sizeof(sendBuf), &sendLen,
                &destAddr, &localAddr,
                &ifIndex, &logCid, &lastCnx);

            for (int k = 0; ctx->cnx != NULL && k < ackSnap.count; k++) {
                uint64_t unjudged = quicAckOnlyUnjudged(ctx->cnx, &ackSnap, k);
                if (unjudged == 0)
                    continue;
                for (int i = 0; i < ctx->subflowCount; i++) {
                    if (!ctx->subflows[i].picoquicDeleted &&
                        ctx->subflows[i].picoquicPathId == ackSnap.path[k].pathId) {
                        ctx->subflows[i].ackOnlyUnjudged += unjudged;
                        break;
                    }
                }
            }

            if (ret != 0 || sendLen == 0)
                break;

            // Find matching subflow socket for the local address picoquic
            // chose. Picoquic populates `localAddr` with the local endpoint
            // it wants to send from when multipath is active.
            SOCKADDR_LEN destLen = (destAddr.ss_family == AF_INET)
                ? (SOCKADDR_LEN)sizeof(struct sockaddr_in)
                : (SOCKADDR_LEN)sizeof(struct sockaddr_in6);

            // §Q-MP-DISPATCH 2026-05-23 — Pick the right subflow socket for
            // the packet picoquic prepared.  Old logic was "first IPv4-or-
            // IPv6-family socket wins" which always selected subflows[0]
            // even when picoquic's chosen path was on a different NIC.
            // That's how every multipath packet ended up funnelled through
            // (e.g.) the Tailscale socket and silently dropped en route to
            // a LAN destination.  New priority order:
            //   1. ifIndex exact match — picoquic populates this with the
            //      OS interface index of the path it scheduled
            //   2. localAddr exact IP match — picoquic populates this with
            //      the path's local endpoint when multipath is active
            //   3. destination-family match — fallback for the initial
            //      packet where path 0 is unvalidated and picoquic gives
            //      INADDR_ANY / 0-ifIndex
            //   4. subflows[0] — last resort to keep the cnx alive
            // §Q-DISPATCH-SKIP-DELETED (ultrareview #4)：1～3 跳過 picoquic
            // 已刪除的 slot。slot 0 刪除後不回收（§Q-SLOT0-FAILBACK-FIX）、
            // socket 仍開著；同介面恢復的新路徑若被派到舊 socket，回包也落在
            // 舊 slot，新 slot 的 lastRecvTime 不前進 → REGAIN 後 3 s 被判停滯。
            SOCKET outSock = INVALID_SOCKET;

            // 1. ifIndex match (most precise; populated for established paths)
            if (ifIndex != 0) {
                for (int i = 0; i < ctx->subflowCount; i++) {
                    if (ctx->subflows[i].sock != INVALID_SOCKET &&
                        !ctx->subflows[i].picoquicDeleted &&
                        ctx->subflows[i].interfaceIndex == ifIndex) {
                        outSock = ctx->subflows[i].sock;
                        break;
                    }
                }
            }

            // 2. localAddr exact IP match (multipath per-path local endpoint)
            if (outSock == INVALID_SOCKET && localAddr.ss_family != 0) {
                for (int i = 0; i < ctx->subflowCount; i++) {
                    if (ctx->subflows[i].sock == INVALID_SOCKET) continue;
                    if (ctx->subflows[i].picoquicDeleted) continue;
                    if (ctx->subflows[i].localAddr.ss_family != localAddr.ss_family) continue;
                    if (localAddr.ss_family == AF_INET) {
                        const struct sockaddr_in* sa = (const struct sockaddr_in*)&ctx->subflows[i].localAddr;
                        const struct sockaddr_in* sb = (const struct sockaddr_in*)&localAddr;
                        if (sb->sin_addr.s_addr == 0) continue; // INADDR_ANY = no preference
                        if (sa->sin_addr.s_addr == sb->sin_addr.s_addr) {
                            outSock = ctx->subflows[i].sock;
                            break;
                        }
                    } else if (localAddr.ss_family == AF_INET6) {
                        const struct sockaddr_in6* sa = (const struct sockaddr_in6*)&ctx->subflows[i].localAddr;
                        const struct sockaddr_in6* sb = (const struct sockaddr_in6*)&localAddr;
                        // Treat all-zero IPv6 addr as unspecified
                        static const uint8_t zero16[16] = {0};
                        if (memcmp(&sb->sin6_addr, zero16, 16) == 0) continue;
                        if (memcmp(&sa->sin6_addr, &sb->sin6_addr, 16) == 0) {
                            outSock = ctx->subflows[i].sock;
                            break;
                        }
                    }
                }
            }

            // 3. Destination-family match (legacy fallback; uses destAddr now
            //    that the reachability probe in quicAddSubflow has already
            //    pruned subflows whose interface can't reach the peer)
            if (outSock == INVALID_SOCKET) {
                for (int i = 0; i < ctx->subflowCount; i++) {
                    if (ctx->subflows[i].sock != INVALID_SOCKET &&
                        !ctx->subflows[i].picoquicDeleted &&
                        ctx->subflows[i].localAddr.ss_family == destAddr.ss_family) {
                        outSock = ctx->subflows[i].sock;
                        break;
                    }
                }
            }
            if (outSock == INVALID_SOCKET && ctx->isServer) {
                outSock = serverSock;
            }
            if (outSock == INVALID_SOCKET && ctx->subflowCount > 0) {
                outSock = ctx->subflows[0].sock;
            }

            if (outSock != INVALID_SOCKET) {
                if (sendto(outSock, (const char*)sendBuf, (int)sendLen, 0,
                           (struct sockaddr*)&destAddr, destLen) < 0) {
                    // §Q-SEND-ERR（12-18）：送出失敗原本完全沒有紀錄；一個方向的 QUIC 停住時要能看出是不是本機就送不出去。
                    // 第一次與之後每 5 秒印一行（含這段期間的失敗次數）
                    static uint64_t sendErrLastLogUs = 0;
                    static unsigned int sendErrCount = 0;
                    const int sendErr = LastSocketError();
                    const uint64_t nowErr = picoquic_current_time();
                    sendErrCount++;
                    if (sendErrLastLogUs == 0 || nowErr - sendErrLastLogUs > 5000000) {
                        Limelog("[VIPLE-MPQUIC] §Q-SEND-ERR: sendto failed (error %d, len=%d, if %lu, %u failure(s) since the last line)\n",
                                sendErr, (int)sendLen, (unsigned long)ifIndex, sendErrCount);
                        sendErrLastLogUs = nowErr;
                        sendErrCount = 0;
                    }
                }
            }
        }

        // Periodic maintenance
        quicUpdatePathStats();
        quicEnforceCellCaps();  // §CELL-CAP：趁 bytesSent/bytesRecv 新鮮時判用量上限
        quicCheckPathHealth();
        // §Q-PERF.5: 移除 quicRecheckPaths()——它每 30 秒在 picoquicMutex
        // 鎖內做整套 lcEnumNetInterfaces（GetAdaptersAddresses，可阻塞數 ms
        // 到數十 ms），期間 input/control 送出全被擋 → 週期性輸入延遲尖峰。
        // 其功能（介面異動診斷）已由 recovery thread（每 10s、鎖外列舉、
        // §Q.path-recovery 自帶日誌）完整取代。
        quicJitterPoll(ctx); // §Q-PERF.4: jitter timeout 上界輪詢

        // §VIPLE-AUDIO-RX：client 端音訊餓死偵測。音訊封包數連續 10 秒沒變就警告一次，
        // 恢復時印一行（含停了多久）。server 端沒有要收的音訊，跳過。
        if (!ctx->isServer) {
            const uint64_t nowAudio = picoquic_current_time();
            const uint64_t audioCount = g_dgramsRecvByFlow[QUIC_FLOW_AUDIO];
            if (g_audioRxLastChangeUs == 0) {
                g_audioRxLastChangeUs = nowAudio;
                g_audioRxLastCount = audioCount;
            } else if (audioCount != g_audioRxLastCount) {
                if (g_audioRxStarved) {
                    g_audioRxStarved = 0;
                    Limelog("[VIPLE-AUDIO-RX] audio datagrams resumed after %.1f s (total=%llu)\n",
                            (double)(nowAudio - g_audioRxStallStartUs) / 1e6,
                            (unsigned long long)audioCount);
                }
                g_audioRxLastCount = audioCount;
                g_audioRxLastChangeUs = nowAudio;
            } else if (!g_audioRxStarved && nowAudio - g_audioRxLastChangeUs >= AUDIO_RX_STALL_US) {
                g_audioRxStarved = 1;
                g_audioRxStallStartUs = g_audioRxLastChangeUs;
                // §LOGFIX-1215 LD-038／LD-007：Windows 主機沒聲音時本來就不送音訊封包，10 秒沒收到不等於故障。
                // server 音訊心跳（0x5512）的分類是 silent 時只留一行說明、不當警告；舊 server 沒有心跳，照舊警告並註明分不出來。
                {
                    const int hbClass = LiGetAudioHeartbeatClass();
                    const char* verdict;
                    if (hbClass == AUDIO_HB_CLASS_SILENT)
                        verdict = "host reports no audio to send (heartbeat class=silent), not a fault";
                    else if (hbClass == AUDIO_HB_CLASS_NONE)
                        verdict = "WARNING: no audio heartbeat from this host, cannot tell host silence from lost audio";
                    else if (hbClass == AUDIO_HB_CLASS_OK)
                        verdict = "WARNING: host heartbeat said audio was flowing (class=ok)";
                    else
                        verdict = "WARNING: audio fault, see [VIPLE-AUDIO-HB]";
                    Limelog("[VIPLE-AUDIO-RX] no audio datagrams for %.0f s (total=%llu, audio bytes=%llu, hb=%s) - %s\n",
                            (double)(nowAudio - g_audioRxLastChangeUs) / 1e6,
                            (unsigned long long)audioCount,
                            (unsigned long long)g_bytesRecvByFlow[QUIC_FLOW_AUDIO],
                            audioHbClassName(hbClass), verdict);
                }
            }
        }

        // §K.10 diag / §LOGRATE-1212：每 30 秒印一行 per-flow 接收統計 + per-path 品質
        {
            uint64_t nowDiag = picoquic_current_time();
            if (g_lastDiagLogTime == 0) g_lastDiagLogTime = nowDiag;
            if (nowDiag - g_lastDiagLogTime >= DIAG_LOG_INTERVAL_US) {
                double dtSec = (double)(nowDiag - g_lastDiagLogTime) / 1e6;
                char line[3072];
                int off = 0;
                int ringDepth = 0, ringCap = 0;
                uint64_t ringDrops = 0;
                if (dtSec < 0.1) dtSec = 0.1;

                quicVideoGetRingStats(&ringDepth, &ringCap, &ringDrops);
                quicDiagAppend(line, sizeof(line), &off,
                               "[VIPLE-MPQUIC] §K.10 30s summary: VIDEO %llu dgrams %llu B %.1f Mbps | "
                               "AUDIO %llu dgrams %.1f Mbps | CTRL %llu | INPUT %llu | ring %d/%d drops=%llu",
                               (unsigned long long)g_dgramsRecvByFlow[1],
                               (unsigned long long)g_bytesRecvByFlow[1],
                               (double)(g_bytesRecvByFlow[1] - g_prevBytesRecvByFlow[1]) * 8.0 / dtSec / 1e6,
                               (unsigned long long)g_dgramsRecvByFlow[2],
                               (double)(g_bytesRecvByFlow[2] - g_prevBytesRecvByFlow[2]) * 8.0 / dtSec / 1e6,
                               (unsigned long long)g_dgramsRecvByFlow[3],
                               (unsigned long long)g_dgramsRecvByFlow[4],
                               ringDepth, ringCap, (unsigned long long)ringDrops);

                // §5a Jitter buffer 摘要（只印有活動的 flow；累計值與 timeout 訊號保留）
                {
                    static const char* flowNames[] = {"(none)", "VIDEO", "AUDIO", "CTRL", "INPUT", "PUNCH"};  // §Q-PUNCH
                    for (int ji = 1; ji < QUIC_FLOW_COUNT; ji++) {
                        QUIC_JITTER_BUF* jb = &g_jitterBufs[ji];
                        if (jb->delivered || jb->reordered || jb->dropped || jb->timedOut) {
                            quicDiagAppend(line, sizeof(line), &off,
                                           " | jitter[%s] d=%llu r=%llu x=%llu to=%llu maxWait=%uus late=%llu",
                                           flowNames[ji],
                                           (unsigned long long)jb->delivered,
                                           (unsigned long long)jb->reordered,
                                           (unsigned long long)jb->dropped,
                                           (unsigned long long)jb->timedOut,
                                           jb->lastJitterMaxWait,
                                           (unsigned long long)jb->lateAfterSkip);
                        }
                    }
                }

                // §5b FEC 摘要（evictedIncomplete 是 bucket 碰撞與過期窗調參依據）
                if (g_fecRecovered || g_fecFailed || g_fecEvictedIncomplete) {
                    quicDiagAppend(line, sizeof(line), &off,
                                   " | FEC rec=%llu fail=%llu evict=%llu",
                                   (unsigned long long)g_fecRecovered,
                                   (unsigned long long)g_fecFailed,
                                   (unsigned long long)g_fecEvictedIncomplete);
                }

                // Per-path 摘要（路徑數上限 8，整行仍在緩衝內）
                for (int pi = 0; pi < ctx->subflowCount; pi++) {
                    QUIC_SUBFLOW* sf = &ctx->subflows[pi];
                    quicDiagAppend(line, sizeof(line), &off,
                                   " | path[%d] if=%d %s rtt=%.1f mbps=%.1f loss=%.1f tx=%lluKB rx=%lluKB rxPkts=%llu sent=%llu lost=%llu timerLost=%llu spur=%llu ackOnly=%llu",
                                   pi, sf->interfaceIndex,
                                   sf->active ? "ACTIVE" : "DEAD",
                                   sf->rttMs, sf->throughputMbps, sf->lossPercent,
                                   (unsigned long long)(sf->bytesSent / 1024),
                                   (unsigned long long)(sf->bytesRecv / 1024),
                                   (unsigned long long)sf->pktsRecv,
                                   (unsigned long long)sf->pqSentTotal,
                                   (unsigned long long)sf->pqLostTotal,
                                   (unsigned long long)sf->pqTimerLosses,
                                   (unsigned long long)sf->pqSpuriousLosses,
                                   (unsigned long long)sf->ackOnlyUnjudged);
                }
                // §Q-ACCT 2026-09-29：和 server 的 pqSent 對帳。Σ rxPkts（socket 取得）
                // 與 pqRecv（picoquic 成功處理）的差＝client picoquic 丟掉的封包
                //（解密失敗、未知 CID、重複）；server pqSent − Σ rxPkts ＝ 網路／OS 遺失。
                if (ctx->cnx != NULL) {
                    quicDiagAppend(line, sizeof(line), &off,
                                   " | pqRecv=%llu pqSent=%llu",
                                   (unsigned long long)ctx->cnx->nb_packets_received,
                                   (unsigned long long)ctx->cnx->nb_packets_sent);
                }
                quicDiagAppend(line, sizeof(line), &off, "\n");
                Limelog("%s", line);

                for (int bi = 1; bi < QUIC_FLOW_COUNT; bi++) {
                    g_prevBytesRecvByFlow[bi] = g_bytesRecvByFlow[bi];
                }
                g_lastDiagLogTime = nowDiag;
            }
        }

        PltUnlockMutex(&g_ctx.picoquicMutex);
    }

    if (serverSock != INVALID_SOCKET) {
        closeSocket(serverSock);
    }
}

#endif // VIPLE_MPQUIC
