// VipleStream 2.0 §VR-MULTILINK：VR session 的多連線（client 端）。說明見 VrMultiLink.h。
//
// 執行緒：
//   - 影像接收執行緒：vrmlRecvVideo／vrmlNoteVideoUsed（收封包、PONG、每條連線的接收統計）
//   - 音訊接收執行緒：vrmlRecvAudio
//   - ping 執行緒：每 250 ms 在每條連線送 PING、每 10 s 印統計、LINK_READY 沒回來時重送 LINK_HELLO
//   - control 接收執行緒：vrmlOnS2C（LINK_READY）
//   - 追蹤執行緒：vrmlSendTracking；VrSend 執行緒與 XR 執行緒：vrmlSendCtrl（LOSS、LATCH）
// 每個統計欄位只有一條執行緒寫，其他執行緒讀到稍舊的值也無妨，所以不加鎖；加密用的 context 有自己的鎖。

// §PERF-1113：recvmmsg／ppoll 在 glibc 要有 _GNU_SOURCE 才宣告，而且要在第一個系統標頭之前定義（Android 的 bionic 不需要，定義了也無妨）
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "Limelight-internal.h"
#include "VrMultiLink.h"
#include "VrMultiLinkPair.h"

#ifdef VIPLE_MPQUIC

#include "PlatformNetIf.h"
#include "StreamGuards.h"

// §VR-MULTILINK-HOTADD：linkCount 與新 slot 的欄位由 ping 執行緒先寫、再以 release 屏障公開；
// 兩條接收執行緒以 acquire 屏障讀 linkCount，之後才碰新 slot 的 socket。volatile 不保證這個順序。
#if defined(_WIN32)
#define VRML_ACQUIRE_FENCE() MemoryBarrier()
#define VRML_RELEASE_FENCE() MemoryBarrier()
#else
#define VRML_ACQUIRE_FENCE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define VRML_RELEASE_FENCE() __atomic_thread_fence(__ATOMIC_RELEASE)
#endif

// 與 VideoStream.c 的 RTP_RECV_PACKETS_BUFFERED 相同：每條連線的影像 socket 要能裝下同樣多的封包
#define VRML_RECV_PACKETS_BUFFERED 8192
#define VRML_PING_INTERVAL_MS     250
#define VRML_CONFIRM_TIMEOUT_MS   1000   // 這麼久沒收到 PONG 就不算已確認（PING 不再帶 CONFIRMED）；實測的空檔 50～170 ms，1 s 夠寬
#define VRML_RUN_MIN_DUR_US       300    // 一幀的到達時間差小於這個值：快到量不出來（同一個聚合框交上來），回報 65535
#define VRML_CARRY_WINDOW_US      200000 // 「這條連線有沒有在送影像」的統計視窗
#define VRML_CARRY_KEEP_WINDOWS   5      // 曾經有兩條在送之後，連續這麼多個視窗都不足才算「只剩一條」（一條連線停頓 150～200 ms 是常態）
#define VRML_HELLO_RETRY_MS       2000
#define VRML_HELLO_MAX_TRIES      5
// §VR-MULTILINK-HOTADD：每 8 個 ping 迴圈（約 2 s）掃一次網卡；同一組候選要連續兩次（約 4 s）都成立才動手。
// 被 server 拒絕後 10 s 再試，最多 3 次（之後等介面狀態改變、或整場不再試）。
#define VRML_HOTADD_SCAN_EVERY    8
#define VRML_HOTADD_STABLE_SCANS  2
#define VRML_HOTADD_REFUSE_MS     10000
#define VRML_HOTADD_REFUSE_MAX    3
#define VRML_HOTADD_ACK_MS        1000
#define VRML_PEND_PUB_VIDEO       1u  // §REVIEW-1118B：pendPub 的影像 bit。接收執行緒換檔時設上，abort 看到就不得關
#define VRML_PEND_PUB_AUDIO       2u
// §ML-PAIR：優先配到不同 server 位址的連線，等這麼久還沒收到 PONG 就退回舊配法（不影響主連線開場）。
#define VRML_PAIR_FALLBACK_MS     1500
#define VRML_STATS_INTERVAL_MS    10000
#define VRML_REPOLL_EVERY         16     // 連續收這麼多個封包就重新看一次其他 socket，免得一條連線的積壓擋住另一條
#define VRML_RUN_IDLE_US          20000  // 這麼久沒有下一個封包：這一幀在這條連線算結束了（約兩個幀週期，server 也只留這麼久）
#define VRML_RUN_MIN_PKTS         32     // 至少這麼多個才算一次速率量測
#define VRML_STAGE_MAX            256    // 一次最多暫存、排序的影像封包數（約一幀）
// §PERF-1113：Linux（含 Android）一次 recvmmsg 最多收幾個。16＝和 VRML_REPOLL_EVERY 同一個量級：一條連線連續收這麼多個
// 就換下一條，輪流讀的公平性和原本一樣（之後本來就會依幀號排序）
#define VRML_MMSG_MAX             16
#define VRML_LEAD_RING            8      // 記最近幾幀「最先送到的那一份」的到達時刻（量各條連線晚多久用）
#define VRML_LAG_MAX_US           50000  // 一次取樣的上限
#define VRML_LAG_HIST             4      // 上升時看最近幾個樣本（取第二大：單一離群值不採用）
#define VRML_LEAD_JUMP_MAX        4096   // 幀號比目前最新的大超過這麼多：不可信（影像加密時幀號取自還沒驗證的標頭）
#define VRML_LEAD_STALE_RESET     64     // 連續這麼多次遇到「比最新的舊太多」：紀錄多半被壞封包帶歪了，整個重來
#define VRML_DUP_SLOTS            8192   // §PERF-1113 A46：以封包序號取模；每條連線每秒約 9,000 個封包，一格大約留一秒（要是 2 的次方）

// §CTRL-HOST-GONE（2026-12-06）：控制連線每重連一次（vrmlCtrlGoneReset），控制執行緒先寫 epoch 再把 gen 加一（release）；
// 影像接收執行緒看到 gen 變了就把那條連線的狀態歸零，並且不看 epoch 之前送出的 PING 換回來的 PONG。
// epoch 只在重連後 VRML_CTRL_GONE_EPOCH_MS 內有意義（遲到的舊 PONG 不會晚這麼久；32 位元微秒時戳約 71 分鐘迴繞一次，
// 有號比較只在 ±35 分鐘內可靠，過了這段就不再看）
#define VRML_CTRL_GONE_EPOCH_MS   10000
static uint32_t radioSigLogged;  // §VR-LINK-RADIO：上一次記下的「哪幾條共用無線電」（只在控制／ping 執行緒的 sendHello 存取）
static volatile uint32_t ctrlGoneEpochUs;
static volatile uint64_t ctrlGoneEpochMs;  // 0＝這一場還沒重連過
static volatile uint32_t ctrlGoneGen;

typedef struct _VRML_LINK {
    uint8_t id;
    bool primary;                 // session 本身連線的那一組位址
    char ifName[LC_NETIF_MAX_NAME];
    struct sockaddr_in local;     // 本機位址（埠由系統配）
    struct sockaddr_in serverV;   // server 位址＋影像埠（LINK_READY 之前埠是 0）
    struct sockaddr_in serverA;
    SOCKET videoSock;
    SOCKET audioSock;
    uint16_t localVideoPort;
    uint16_t localAudioPort;
    volatile bool ready;          // LINK_READY 回了 OK
    volatile bool refused;
    // §VR-MULTILINK-HOTADD：重綁狀態。pendingVideoSock／AudioSock 是新路徑的 socket，LINK_READY OK 之後由
    // 兩條接收執行緒各自換進 poll set（ackVideo／ackAudio），ping 執行緒等到兩邊都換完才把舊的關掉。
    uint8_t epoch;                // LINK_HELLO 尾端的防重放值（重綁時 +1，不繞回 0）
    volatile bool ifGone;         // 這張網卡已不在（或 IP 變了）：停止送 PING，等新的候選來重綁
    uint64_t ifGoneAtMs;          // 開始 ifGone 的時間（重綁要等 server 的 2 s 死亡判定真的過）
    uint64_t lastHelloMs;         // 這一條自己的 LINK_HELLO 重送時間（初始與重綁共用）
    int helloTries;               // 這一條自己的重送次數（上限 VRML_HELLO_MAX_TRIES）
    volatile uint64_t refusedAtMs;  // 最近一次被拒絕的時間（熱插拔重試的 10 s 門檻）
    volatile int refuseTries;       // 被拒絕的次數（上限 VRML_HOTADD_REFUSE_MAX）

    volatile bool pending;        // 正在等 LINK_READY／接收執行緒換 fd（ping 執行緒寫，control 執行緒讀）
    SOCKET pendingVideoSock;
    SOCKET pendingAudioSock;
    struct sockaddr_in pendingLocal;
    struct sockaddr_in pendingServerV;
    struct sockaddr_in pendingServerA;
    uint16_t pendingLocalVideoPort;
    uint16_t pendingLocalAudioPort;
    char pendingIfName[LC_NETIF_MAX_NAME]; // §REVIEW-1103：重綁目標網卡名稱，commit 時寫回 ifName
    volatile uint32_t fallbackServerBe;    // §ML-PAIR：新配對失效時要退回的舊配法 server 位址（網路位元組序；0＝沒有）
    uint64_t pairAtMs;            // §ML-PAIR：這一場開始送 HELLO／PING 的時刻（退回逾時從這裡算）
    VRMLP_FALLBACK pairFallback;  // §ML-PAIR-RETRY：退回舊配法的靜默等待與重試（只在 ping 執行緒）
    uint64_t lastPingSentMs;      // §ML-PAIR-RETRY：最後一次送出這個位址的 PING（等主機靜默門檻用；ping 執行緒）
    volatile uint32_t pendingGen; // 這次重綁的世代（ping 執行緒寫，control 執行緒讀）
    uint64_t activateAtMs;        // READY OK、activateGen 已設定的時間（ack 的等待從這裡算）
    bool ackWarned;
    volatile uint32_t activateGen;  // control 執行緒寫：接收執行緒要把 pending socket 換進來
    volatile uint32_t ackVideo;     // 影像接收執行緒寫：已換到哪一代
    volatile uint32_t ackAudio;     // 音訊接收執行緒寫
    // §REVIEW-1118B：bit0 影像、bit1 音訊已把 pending fd 抄進自己的 poll set。跟 activateGen 一起在 pendMutex 裡看；
    // 設上之後 abort／晚到的 REFUSED 不得再關那個 fd（poll 裡那份沒有第二個擁有者）。
    volatile uint8_t pendPub;

    // §VR-LINK-STANDBY（2026-11-08）：走 Tailscale 的這條在有區網直連時待命——PING 不帶 CONFIRMED（server 就不在上面送影像、
    // 也不算它活著），追蹤與控制訊息也不在上面送。直連都斷了（1 s 收不到 PONG）就自動回來。ping 執行緒寫、其他執行緒讀
    volatile bool standby;

    // ping／pong
    uint32_t pingSeq;
    volatile uint64_t lastPongMs; // 影像接收執行緒寫
    volatile uint16_t rttMs10;
    // §CTRL-HOST-GONE：host 在 PONG 說控制連線已經不在（影像接收執行緒寫、控制執行緒讀）。ctrlGoneGen 跟不上全域的
    // ctrlGoneGen（控制連線重連過）時先歸零
    SG_CTRL_GONE ctrlGone;
    uint32_t ctrlGoneGen;
    bool ctrlGoneLogged;

    // §VR-REPAIR-RTT：最近 VRRR_RTT_WIN 筆往返時間與它的最小／中位數／第二大（只在影像接收執行緒存取；每收到一個 PONG 重算）
    VRRR_RTT_WINDOW rttWin;
    VRRR_RTT_STATS rttStats;
    bool rttHave;
    // 10 s 統計用（影像接收執行緒寫、ping 執行緒印）：樣本數與總和是累計值，最小／最大每印一次重來（0xFFFF＝還沒有樣本），
    // 另外留一份上面那組統計的快照（0.1 ms）
    volatile uint32_t rttSampleCount;
    volatile uint32_t rttSampleSumMs10;
    volatile uint16_t rttMinMs10Stats;
    volatile uint16_t rttMaxMs10Stats;
    volatile uint16_t rttWinLoMs10, rttWinMidMs10, rttWinHiMs10;
    uint32_t rttSampleCountPrev;
    uint32_t rttSampleSumPrev;

    // 接收統計（影像接收執行緒寫）
    volatile uint32_t rxPkts;
    volatile uint32_t rxUsed;
    uint64_t lastRxUs;
    volatile uint32_t gapMaxUsPing;   // 上一個 PING 以來
    volatile uint32_t gapMaxUsStats;  // 上一次統計以來
    uint32_t rxPktsPrev;
    uint32_t rxUsedPrev;

    // 到達速率量測（影像接收執行緒寫）：同一幀在這條連線到達的封包＝一次量測（從第一個到最後一個花了多久）。
    // 不以封包間的空檔分段：鏈路被擠到一小撮一小撮送時，分段會把每一小撮都量成「很快」
    uint32_t runFrame;
    uint32_t winPkts;        // 這個統計視窗收到的影像封包數（判斷有沒有在送影像）
    uint32_t runCount;
    uint32_t runBytes;
    uint64_t runStartTsUs;   // 這一串第一個／最後一個封包的到達時刻（有核心時戳就用它）
    uint64_t runLastTsUs;
    uint64_t runLastUs;      // 最後一個封包的本機時刻（判斷這一串結束了沒）
    volatile uint16_t burstMbps;
    volatile uint8_t burstSeq;

    // 這條連線平常比最先送到的那條晚多久（影像接收執行緒寫）：每一幀取一次樣，快升慢降
    bool lagValid;
    uint8_t lagHistPos;
    uint8_t lagHistCount;
    uint32_t lagFrame;       // 最近取樣的幀
    uint32_t lagHist[VRML_LAG_HIST];
    volatile uint32_t lagUs;

    // §PERF-1113 A46（量測）：這條連線送來的那一份有多少是「只有它送到」（影像接收執行緒寫、ping 執行緒印；說明見 dupNote）
    volatile uint32_t dupFirst;    // 這條送來第一份的封包
    volatile uint32_t dupPaired;   // 其中，別條在一個幀週期內也送到的
    volatile uint32_t dupLate;     // 這條送來的那一份比第一份晚超過一個幀週期（對佇列來說等於沒到）
    volatile uint32_t leadFrames;  // 這條最先送到的幀
    volatile uint32_t soloFrames;  // 其中，一個幀週期內沒有別條送到同一幀的
    uint32_t dupFirstPrev;
    uint32_t dupPairedPrev;
    uint32_t dupLatePrev;
    uint32_t leadFramesPrev;
    uint32_t soloFramesPrev;

    // 追蹤（追蹤執行緒寫）
    volatile uint32_t trkSent;
    volatile uint32_t trkDrop;
    uint32_t trkSentPrev;
    uint32_t trkDropPrev;
} VRML_LINK;

typedef struct _VRML_RXSET {
    SOCKET socks[VIPLE_VR_LINK_MAX + 1];
    int8_t link[VIPLE_VR_LINK_MAX + 1];   // -1＝原本的 socket
    bool readable[VIPLE_VR_LINK_MAX + 1];
    bool dead[VIPLE_VR_LINK_MAX + 1];
    uint64_t deadAtMs[VIPLE_VR_LINK_MAX + 1];  // §VR-LINK-RX-RETRY：停收的時間，過 VRML_DEAD_RETRY_MS 再試
    int deadLogs;
    int count;
    int next;
    int sincePoll;
    uint64_t lastTsUs;   // 最近收到的那個封包的核心時戳（us）；0＝這個平台或這個 socket 沒有
    struct sockaddr_in lastSrc; // §REVIEW-1118：剛剛那一包的來源。PONG 與影音封包（§RTP-PEER-GATE）要比對
    bool lastSrcOk;             // 來源是 IPv4 才算數；拿不到就不擋，避免把真的 PONG 丟掉
    bool checkMediaSrc;         // §RTP-PEER-GATE：這一組的影音封包要比對來源
    SG_PEER_GATE gate[VIPLE_VR_LINK_MAX + 1];
    int legacyErr;       // 批次收時原本的 socket 出的錯，留給下一次 recvRxSet 回報（0＝沒有）
} VRML_RXSET;

static VRML_LINK links[VIPLE_VR_LINK_MAX];
static volatile int linkCount;
static bool started;
static PLT_THREAD pingThread;
static PLT_MUTEX trkMutex;
static bool trkMutexCreated;  // 只建立一次、不刪除：追蹤執行緒可能在 session 收尾時還握著它
// §VR-MULTILINK-HOTADD：rebind 收尾會在 ping 執行緒關掉舊 socket；PING／追蹤／控制訊息可能正從別條執行緒送出。
// 這把鎖只包住單一次非阻塞 sendto 與 fd 的交換，不包加解密。
static PLT_MUTEX sockMutex;
static bool sockMutexCreated;
// §REVIEW-1118B：熱插拔 pending fd 的擁有權（abort、OK／REFUSED、接收執行緒換進 poll set）。
// 跟 sockMutex 的順序寫死成「絕不同時拿」：要兩把的地方都是先 pendMutex、放開，之後才 sockMutex。
// 不在 vrmlStop 刪。vrmlStop 比 stopControlStream 早，控制執行緒還可能在 vrmlOnS2C；刪了再鎖就是用到已銷毀的 mutex。
// 和 trkMutex 一樣留到行程結束（debug 的 activeMutexes 會因此多一個，理由相同）。
static PLT_MUTEX pendMutex;
static bool pendMutexCreated;
static PPLT_CRYPTO_CONTEXT trkCrypto;
static uint32_t dataSeq;
static VRML_RXSET videoSet;
static VRML_RXSET audioSet;

// §VR-MULTILINK-HOTADD：候選的 server 位址（/serverinfo 的介面通告＋session 位址，之後由 LINK_ADDRS 整個覆蓋）。
// 只由 control 接收執行緒寫、ping 執行緒讀；count 最後寫，兩邊以屏障排序。
static uint32_t serverAddrs[VIPLE_VR_LINK_ADDR_MAX];
static volatile int serverAddrCount;
// 同一組候選要連續 VRML_HOTADD_STABLE_SCANS 次掃描都成立才動手（USB 列舉的瞬間會冒出假介面）
typedef struct _VRML_CAND {
    bool valid;
    char ifName[LC_NETIF_MAX_NAME];
    uint32_t localBe;
    uint32_t serverBe;
    int strikes;
} VRML_CAND;
static VRML_CAND scanCand;
static uint32_t scanFailBe; // §REVIEW-1118：熱插拔時開不起 socket 的本機位址。下一輪先跳過，沒有別張再清掉重試
static uint32_t hotaddGen;             // pending 世代的來源（只由 ping 執行緒遞增）
static int hotaddScans;
static int hotaddRebinds;
static int hotaddRefusals;
// §PERF-1113：單位從毫秒改成微秒（Linux 用 ppoll 等到期限當下；原本無條件進位到毫秒，到期的幀平均晚 0.5 ms 才放行）
static int videoPollUs = UDP_RECV_POLL_TIMEOUT_MS * 1000;  // 影像這一次 poll 最多等多久（影像接收執行緒寫）
static uint64_t carryWinStartUs;
static int carryKeep;
static volatile int carryLinks;
static volatile uint8_t carryMask;         // 哪幾條在送影像（bit i＝links[i]；遲滯期間留著上一次的）
static struct {
    bool valid;
    bool paired;     // 已經有另一條連線也送到這一幀（領先那條的樣本算過了）
    int8_t link;     // 最先送到的是哪一條
    uint8_t seenMask;  // §PERF-1113 A46：不晚於最先讀到的那一份一個幀週期送到這一幀的連線（bit i＝links[i]）；0＝不結算
    uint32_t frame;
    uint64_t us;
} leadRing[VRML_LEAD_RING];                // 每一幀最先送到的那一份的到達時刻（只在影像接收執行緒存取）
static bool leadAny;
static uint32_t leadNewest;
static int leadStale;
// §PERF-1113 A46（量測）：每個影像封包「第一份什麼時候到、期限內哪幾條送到」（只在影像接收執行緒存取）
typedef struct _VRML_DUP_SLOT {
    uint32_t frame;
    uint32_t seq;
    uint32_t firstUs;  // 第一份到達的時刻（低 32 bit）
    uint8_t mask;      // 第一份到達後一個幀週期內送到這個封包的連線（bit i＝links[i]）；0＝空格
    uint8_t lateMask;  // 超過期限才送到的連線（每條只算一次）
    uint8_t first;     // 第一份是哪一條
} VRML_DUP_SLOT;
VIPLE_VR_STATIC_ASSERT((VRML_DUP_SLOTS & (VRML_DUP_SLOTS - 1)) == 0, vrml_dup_slots_pow2);
VIPLE_VR_STATIC_ASSERT(VIPLE_VR_LINK_MAX <= 8, vrml_dup_mask_8bit);
static VRML_DUP_SLOT dupRing[VRML_DUP_SLOTS];
static uint32_t dupWindowUs;              // 「同到」的期限＝一個幀週期（夾在 4～14 ms，和佇列等另一條連線的上限同一個算法）
static volatile uint32_t legacyRxPkts;

// §VR-LINK-CTRL
static volatile uint8_t hubCaps;           // server 同意啟用的 VIPLE_VR_LINK_F_*（control 接收執行緒寫）
static PPLT_CRYPTO_CONTEXT s2cCrypto;      // T_S2C 的解密（只在影像接收執行緒用）
static bool s2cAny;                        // 以下三個＝T_S2C 的去重視窗（只在影像接收執行緒存取）
static uint32_t s2cTop;
static uint64_t s2cMask;
static volatile uint32_t ctlSent, ctlDrop; // 送出的 0x5507（則數）／沒有任何一條連線送得出去的
static bool gonePending;                   // §VR-LINK-REPAIR：有沒有待交出的 REPAIR_GONE（只在影像接收執行緒存取）
// §REVIEW-1103：原本只存最近一則，同一批收進兩則 GONE 時前一則被蓋掉、只能等佇列期限才放棄。
// 改成小環狀佇列；滿了就丟最舊的（那個 block 最晚也會在佇列期限放棄）。
#define VRML_GONE_RING 8
static uint32_t goneFrameRing[VRML_GONE_RING];
static uint8_t goneBlockRing[VRML_GONE_RING];
static int goneHead, goneCount;
static volatile uint32_t s2cRx, s2cDup, s2cBad;
static uint32_t ctlSentPrev, ctlDropPrev, s2cRxPrev, s2cDupPrev, s2cBadPrev;

// §VR-GAME-MV（2026-11-27，M-MV2）：app 註冊的交付 sink 與收包組包狀態（VipleVr.h 的 T_MV 分片）。
// sink 與 ctx 在連線開始前設好、之後不再變；組包狀態只在影像接收執行緒存取；統計由 ping 執行緒每 10 秒印一次，
// 所以計數用 volatile（和其他統計同一個寫法）。
#define VRML_MV_SLOTS        4      // 同時組幾幀（§8.2：最多 4 幀）
#define VRML_MV_STALE_FRAMES 8      // 比最新已交付的幀舊這麼多幀以上的半成品直接丟
#define VRML_MV_BUF_MAX      (VIPLE_VR_MV_MAX_CHUNKS * VIPLE_VR_MV_CHUNK_MAX)
static LiVrGameMvSink mvSink;
static void* mvSinkCtx;
typedef struct _VRML_MV_SLOT {
    bool used;
    uint32_t frame;
    uint32_t totalLen;
    uint8_t step;
    uint8_t chunkTotal;
    uint16_t gainQ10;               // §VR-GAME-MV-GAIN：分片頭帶的換算倍數（0＝未知）
    uint64_t mask;                  // bit i＝第 i 塊已收到（chunkTotal ≤ 64）
    uint8_t data[VRML_MV_BUF_MAX];  // 第 i 塊放在 i * VIPLE_VR_MV_CHUNK_MAX：湊齊後整段就是壓縮流
} VRML_MV_SLOT;
static VRML_MV_SLOT mvSlots[VRML_MV_SLOTS];
static bool mvHaveDelivered;
static uint32_t mvLastDelivered;
static uint64_t mvDeliveredMask;  // bit d＝幀 lastDelivered − d 已交付（d < VRML_MV_STALE_FRAMES）
static volatile uint32_t mvRxChunks, mvRxDup, mvRxBad, mvFrames, mvDropped;
static uint32_t mvRxChunksPrev, mvRxDupPrev, mvRxBadPrev, mvFramesPrev, mvDroppedPrev;

// 影像封包的暫存（只在影像接收執行緒存取）
typedef struct _VRML_STAGED {
    uint32_t frame;
    uint32_t seq;    // 未加密：RTP 序號（16 bit）；加密：IV 計數器的低 32 bit
    uint16_t slot;   // 在 stageBuf 裡的格子
    uint16_t len;
    int8_t link;     // -1＝原本的 socket
} VRML_STAGED;
static char* stageBuf;
static int stageSlotSize;
static VRML_STAGED stageIdx[VRML_STAGE_MAX];
static int stageCount;
static int stageNext;
static uint32_t legacyRxPktsPrev;

static bool sameSubnet4(uint32_t aBe, uint32_t bBe, int prefixLen) {
    uint32_t mask;
    if (prefixLen <= 0 || prefixLen > 32) {
        return false;
    }
    mask = prefixLen == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefixLen);
    return ((ntohl(aBe) ^ ntohl(bBe)) & mask) == 0;
}

static bool isConfirmed(const VRML_LINK* L, uint64_t nowMs) {
    uint64_t t = L->lastPongMs;
    // t 可能比 nowMs 新（另一條執行緒剛更新）：無號相減會下溢，要先比大小
    return L->ready && t != 0 && (t >= nowMs || nowMs - t < VRML_CONFIRM_TIMEOUT_MS);
}

// §VR-LINK-STANDBY：server 位址在 Tailscale 的 CGNAT 範圍（100.64.0.0/10）＝走 VPN 隧道的那一條
static bool isVpnLink(const VRML_LINK* L) {
    return (ntohl(L->serverV.sin_addr.s_addr) & 0xFFC00000u) == 0x64400000u;
}

// 有沒有一條不走 VPN、兩個方向都通的連線（區網直連或轉接器熱點）
static bool directLinkConfirmed(uint64_t nowMs) {
    for (int i = 0; i < linkCount; i++) {
        if (!links[i].ifGone && !isVpnLink(&links[i]) && isConfirmed(&links[i], nowMs)) {
            return true;
        }
    }
    return false;
}

// §VR-LINK-DEDICATED：頭盔自己的串流轉接器熱點（SteamOS 的 softap 介面叫 wlanap，專用 6 GHz）
static bool isDedicatedIf(const char* ifName) {
    return ifName != NULL && strncmp(ifName, "wlanap", 6) == 0;
}

// §VR-LINK-RADIO（2026-12-07）：這張網卡走哪一顆 Wi-Fi 無線電（1～255；0＝不知道或不是 Wi-Fi）。同一顆無線電上的兩條連線
// 共用空中時間：頭盔的家用 Wi-Fi（wlan0）與串流轉接器熱點（wlanap）是同一個 phy，兩條各送一份影像時上行（手把姿態）
// 每秒停頓一次 40～150 ms（2026-12-07 配戴）。Linux（含 Android）看 /sys/class/net/<網卡>/phy80211 指到哪個 phyN；
// 其他平台、或讀不到（例如 Android 的 SELinux 擋 sysfs）回 0＝照舊。
static uint8_t linkRadioId(const char* ifName) {
#if defined(__linux__)
    char path[96];
    char target[256];
    const char* base;
    char* end;
    unsigned long idx;
    ssize_t n;

    if (ifName == NULL || ifName[0] == 0 || strchr(ifName, '/') != NULL) {
        return 0;
    }
    snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", ifName);
    n = readlink(path, target, sizeof(target) - 1);
    if (n <= 0) {
        return 0;
    }
    target[n] = 0;
    base = strrchr(target, '/');
    base = base != NULL ? base + 1 : target;
    if (strncmp(base, "phy", 3) != 0) {
        return 0;
    }
    idx = strtoul(base + 3, &end, 10);
    if (end == base + 3 || *end != 0) {
        return 0;
    }
    return (uint8_t)(idx % 255 + 1);
#else
    (void)ifName;
    return 0;
#endif
}

static void closeLinkSockets(VRML_LINK* L) {
    if (L->videoSock != INVALID_SOCKET) {
        closeSocket(L->videoSock);
        L->videoSock = INVALID_SOCKET;
    }
    if (L->audioSock != INVALID_SOCKET) {
        closeSocket(L->audioSock);
        L->audioSock = INVALID_SOCKET;
    }
}

static uint16_t boundPort(SOCKET s) {
    struct sockaddr_in sa;
    SOCKADDR_LEN len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    if (getsockname(s, (struct sockaddr*)&sa, &len) != 0) {
        return 0;
    }
    return ntohs(sa.sin_port);
}

static SOCKET openLinkSocket(uint32_t localBe, const char* ifName, bool primary, int bufferSize, int qosType) {
    struct sockaddr_storage ss;
    SOCKET s;

    memset(&ss, 0, sizeof(ss));
    ((struct sockaddr_in*)&ss)->sin_family = AF_INET;
    ((struct sockaddr_in*)&ss)->sin_addr.s_addr = localBe;
    s = bindUdpSocket(AF_INET, &ss, sizeof(struct sockaddr_in), bufferSize, qosType);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }
#if defined(__linux__) && defined(SO_BINDTODEVICE)
    // Linux 是 weak host 模型：只 bind 位址不保證封包從那張網卡出去。主連線維持和原本的 socket 一樣（不綁裝置）。
    if (!primary && ifName != NULL && ifName[0] != '\0') {
        if (setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, ifName, (socklen_t)strlen(ifName) + 1) != 0) {
            Limelog("[VIPLE-VR-LINK] SO_BINDTODEVICE '%s' failed (errno %d); relying on routing\n", ifName, (int)LastSocketError());
        }
    }
#endif
#if defined(__linux__) && defined(SO_TIMESTAMPNS)
    {
        // 影像封包的到達時間用核心收到的時刻（量每條連線的到達速率用）：在 user space 讀取的時刻會把
        // 已經排在 socket 裡的封包擠成同一瞬間，量出來的是讀取速度
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof(one));
    }
#endif
    setSocketNonBlocking(s, true);
    return s;
}

static bool addLink(uint32_t localBe, uint32_t serverBe, const char* ifName, bool primary) {
    VRML_LINK* L;
    char localStr[INET_ADDRSTRLEN], serverStr[INET_ADDRSTRLEN];

    if (linkCount >= VIPLE_VR_LINK_MAX) {
        return false;
    }
    L = &links[linkCount];
    memset(L, 0, sizeof(*L));
    L->id = (uint8_t)(linkCount + 1);
    L->primary = primary;
    L->videoSock = INVALID_SOCKET;
    L->audioSock = INVALID_SOCKET;
    L->rttMs10 = VIPLE_VR_LINK_RTT_UNKNOWN;
    L->rttMinMs10Stats = 0xFFFF;
    L->pendingVideoSock = INVALID_SOCKET;
    L->pendingAudioSock = INVALID_SOCKET;
    if (ifName != NULL) {
        snprintf(L->ifName, sizeof(L->ifName), "%s", ifName);
    }
    L->local.sin_family = AF_INET;
    L->local.sin_addr.s_addr = localBe;
    L->serverV.sin_family = AF_INET;
    L->serverV.sin_addr.s_addr = serverBe;
    L->serverA = L->serverV;

    L->videoSock = openLinkSocket(localBe, L->ifName, primary, VRML_RECV_PACKETS_BUFFERED * (StreamConfig.packetSize + MAX_RTP_HEADER_SIZE), SOCK_QOS_TYPE_VIDEO);
    L->audioSock = openLinkSocket(localBe, L->ifName, primary, 0, SOCK_QOS_TYPE_AUDIO);
    if (L->videoSock == INVALID_SOCKET || L->audioSock == INVALID_SOCKET) {
        Limelog("[VIPLE-VR-LINK] could not open sockets for link on '%s' (error %d)\n", L->ifName, (int)LastSocketError());
        closeLinkSockets(L);
        return false;
    }
    L->localVideoPort = boundPort(L->videoSock);
    L->localAudioPort = boundPort(L->audioSock);
    if (L->localVideoPort == 0 || L->localAudioPort == 0) {
        closeLinkSockets(L);
        return false;
    }

    inet_ntop(AF_INET, &L->local.sin_addr, localStr, sizeof(localStr));
    inet_ntop(AF_INET, &L->serverV.sin_addr, serverStr, sizeof(serverStr));
    Limelog("[VIPLE-VR-LINK] link %d: '%s' %s <-> server %s%s\n", (int)L->id, L->ifName, localStr, serverStr,
            primary ? " (session address)" : "");
    // §VR-MULTILINK-HOTADD：先讓新 slot 的每個欄位都可見，再公開 linkCount
    VRML_RELEASE_FENCE();
    linkCount++;
    return true;
}

int vrmlPrepare(void) {
    LC_NET_INTERFACE ifs[LC_NETIF_MAX_COUNT];
    uint32_t localBe, serverBe;
    uint32_t candidates[QUIC_MAX_ALT_PEERS + 1];
    int candidateCount = 0;
    int ifCount, i, c;
    const char* primaryIf = NULL;

    linkCount = 0;
    started = false;
    radioSigLogged = 0;
    dataSeq = 0;
    legacyRxPkts = 0;
    legacyRxPktsPrev = 0;
    hubCaps = 0;
    // §CTRL-HOST-GONE：上一場的 epoch 不帶進來；gen 加一，各條連線留著的上一場狀態在第一個 PONG 就歸零
    ctrlGoneEpochMs = 0;
    ctrlGoneGen = ctrlGoneGen + 1;
    gonePending = false;
    goneHead = 0;
    goneCount = 0;
    s2cAny = false;
    s2cTop = 0;
    s2cMask = 0;
    ctlSent = ctlDrop = s2cRx = s2cDup = s2cBad = 0;
    ctlSentPrev = ctlDropPrev = s2cRxPrev = s2cDupPrev = s2cBadPrev = 0;
    memset(&videoSet, 0, sizeof(videoSet));
    memset(&audioSet, 0, sizeof(audioSet));
    videoPollUs = UDP_RECV_POLL_TIMEOUT_MS * 1000;
    carryWinStartUs = 0;
    carryKeep = 0;
    carryLinks = 0;
    carryMask = 0;
    memset(leadRing, 0, sizeof(leadRing));
    leadAny = false;
    leadNewest = 0;
    leadStale = 0;
    stageCount = 0;
    stageNext = 0;
    serverAddrCount = 0;
    memset(serverAddrs, 0, sizeof(serverAddrs));
    memset(&scanCand, 0, sizeof(scanCand));
    scanFailBe = 0;
    hotaddGen = 0;
    hotaddScans = hotaddRebinds = hotaddRefusals = 0;
    // §REVIEW-1204 U088#1：host 每場的幀號都從 1 開始；同一個行程開第二場（頭盔的 VR 介面）時，上一場記住的
    // 「已交付到第幾張」會讓新場次的動態向量全部被當成過期丟掉，直到幀號追上上一場為止
    mvHaveDelivered = false;
    mvLastDelivered = 0;
    mvDeliveredMask = 0;
    memset(mvSlots, 0, sizeof(mvSlots));

    // §FLAT-ML：VR 協商了多連線，或平面場次協商了多連線
    // §REVIEW-1215 R082：不成立——這裡看 StreamConfig.vrFlags、別處看 VrFlags，兩者只在大端平台（VrFlags 被清成 0）
    // 才不同；支援的平台（Windows、Linux、Android、macOS）都是小端，而且這裡已經要求 ENABLED
    if (!((StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED) && (StreamConfig.vrFlags & VIPLE_VR_SF_MULTILINK)) &&
            !StreamConfig.flatMultilink) {
        return 0;
    }
    if (RemoteAddr.ss_family != AF_INET || LocalAddr.ss_family != AF_INET) {
        Limelog("[VIPLE-VR-LINK] multi-link needs an IPv4 session; staying on the single path\n");
        return 0;
    }
    if (!(EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2)) {
        Limelog("[VIPLE-VR-LINK] multi-link needs the encrypted control stream; staying on the single path\n");
        return 0;
    }
    if (!sockMutexCreated) {
        if (PltCreateMutex(&sockMutex) != 0) {
            Limelog("[VIPLE-VR-LINK] could not create the socket mutex; staying on the single path\n");
            return 0;
        }
        sockMutexCreated = true;
    }
    // §REVIEW-1118B：要在 addLink 之前建好。之後 linkCount > 0 就一定有這把鎖，接收路徑才敢直接拿。
    if (!pendMutexCreated) {
        if (PltCreateMutex(&pendMutex) != 0) {
            Limelog("[VIPLE-VR-LINK] could not create the hot-add mutex; staying on the single path\n");
            return 0;
        }
        pendMutexCreated = true;
    }

    // §PERF-1113 A46：只有多連線的 VR session 會用到這張表，非 VR 的 session 不去碰它（128 KB）
    memset(dupRing, 0, sizeof(dupRing));
    dupWindowUs = StreamConfig.fps > 0 ? 1000000u / (uint32_t)StreamConfig.fps : 11111u;
    if (dupWindowUs < 4000) {
        dupWindowUs = 4000;
    }
    if (dupWindowUs > 14000) {
        dupWindowUs = 14000;
    }

    localBe = ((struct sockaddr_in*)&LocalAddr)->sin_addr.s_addr;
    serverBe = ((struct sockaddr_in*)&RemoteAddr)->sin_addr.s_addr;

    ifCount = lcEnumNetInterfaces(ifs, LC_NETIF_MAX_COUNT);
    if (ifCount < 0) {
        ifCount = 0;
    }
    for (i = 0; i < ifCount; i++) {
        if (ifs[i].family == AF_INET && ((struct sockaddr_in*)&ifs[i].addr)->sin_addr.s_addr == localBe) {
            primaryIf = ifs[i].name;
        }
    }

    // 主連線：session 本身用的那一組位址（已經證明通，不要求同子網路）
    if (!addLink(localBe, serverBe, primaryIf, true)) {
        Limelog("[VIPLE-VR-LINK] could not set up the primary link; staying on the single path\n");
        linkCount = 0;
        return 0;
    }

    // 其他網卡：只配「和這張網卡同子網路」的 server 位址（清單來自 /serverinfo 的介面通告）
    candidates[candidateCount++] = serverBe;
    for (c = 0; c < StreamConfig.quicAltPeerCount && c < QUIC_MAX_ALT_PEERS; c++) {
        struct in_addr a;
        if (inet_pton(AF_INET, StreamConfig.quicAltPeers[c], &a) == 1) {
            candidates[candidateCount++] = a.s_addr;
        }
    }

    // §VR-MULTILINK-HOTADD：熱插拔掃描要比對的 server 位址（之後由 LINK_ADDRS 整個覆蓋）
    for (c = 0; c < candidateCount; c++) {
        int k, dup = 0;
        for (k = 0; k < serverAddrCount; k++) {
            if (serverAddrs[k] == candidates[c]) {
                dup = 1;
                break;
            }
        }
        if (!dup && serverAddrCount < VIPLE_VR_LINK_ADDR_MAX) {
            serverAddrs[serverAddrCount++] = candidates[c];
        }
    }
    VRML_RELEASE_FENCE();

    // §ML-PAIR：其他網卡只配「和這張網卡同子網路」的 server 位址；同一子網路優先挑還沒被其他連線
    // 用掉的 server 位址（主連線的配對不動）。選到不同位址時記下舊配法，連不到再退回（見 pairFallbackService）。
    {
        VRMLP_IFACE pairIfs[VRMLP_MAX_IFACES];
        int pairIfaceIdx[VRMLP_MAX_IFACES];
        uint32_t serversHost[VRMLP_MAX_SERVERS];
        VRMLP_PAIR pairs[VRMLP_MAX_IFACES];
        int pairIfCount = 0;
        int serverHostCount = 0;
        int p;

        for (i = 0; i < ifCount && pairIfCount < VRMLP_MAX_IFACES; i++) {
            uint32_t ifBe;
            if (!ifs[i].up || ifs[i].family != AF_INET || ifs[i].type == LC_NETIF_TYPE_LOOPBACK) {
                continue;
            }
#ifdef __linux__
            // USB 網路 gadget（usb0／rndis0／ncm0）目前一有 UDP 流量就卡死、要實體重插（docs/steam_frame_client.md §8.7），
            // 觸發條件定位之前不拿來當連線
            if (strncmp(ifs[i].name, "usb", 3) == 0 || strncmp(ifs[i].name, "rndis", 5) == 0 || strncmp(ifs[i].name, "ncm", 3) == 0) {
                Limelog("[VIPLE-VR-LINK] skipping '%s' (USB network link is not used for multi-link)\n", ifs[i].name);
                continue;
            }
#endif
            ifBe = ((struct sockaddr_in*)&ifs[i].addr)->sin_addr.s_addr;
            if (ifBe == localBe) {
                continue;
            }
            pairIfaceIdx[pairIfCount] = i;
            pairIfs[pairIfCount].addr = ntohl(ifBe);
            pairIfs[pairIfCount].prefix_len = ifs[i].prefixLen;
            pairIfCount++;
        }
        for (c = 0; c < candidateCount && serverHostCount < VRMLP_MAX_SERVERS; c++) {
            serversHost[serverHostCount++] = ntohl(candidates[c]);
        }
        vrmlp_plan_pairs(pairIfs, pairIfCount, serversHost, serverHostCount, ntohl(serverBe), pairs);
        for (p = 0; p < pairIfCount; p++) {
            uint32_t ifBe;
            uint32_t chosenBe;
            if (pairs[p].iface < 0) {
                continue;
            }
            // 主機沒宣告能中途換位址：新配法連不到時退不回來，這條就整場廢掉，所以直接用原本的配法
            pairs[p].server = vrmlp_server_for_host(HostMultilinkRebind, pairs[p].server, pairs[p].fallback);
            i = pairIfaceIdx[p];
            ifBe = ((struct sockaddr_in*)&ifs[i].addr)->sin_addr.s_addr;
            chosenBe = htonl(pairs[p].server);
            if (!addLink(ifBe, chosenBe, ifs[i].name, false)) {
                continue;
            }
            if (pairs[p].fallback != pairs[p].server) {
                char chosenStr[INET_ADDRSTRLEN];
                char fallbackStr[INET_ADDRSTRLEN];
                struct in_addr chosenAddr;
                struct in_addr fallbackAddr;
                links[linkCount - 1].fallbackServerBe = htonl(pairs[p].fallback);
                chosenAddr.s_addr = chosenBe;
                fallbackAddr.s_addr = links[linkCount - 1].fallbackServerBe;
                inet_ntop(AF_INET, &chosenAddr, chosenStr, sizeof(chosenStr));
                inet_ntop(AF_INET, &fallbackAddr, fallbackStr, sizeof(fallbackStr));
                Limelog("[VIPLE-VR-LINK] link %d: '%s' paired to a different server address %s (old pairing %s); falls back if unreachable\n",
                        (int)links[linkCount - 1].id, ifs[i].name, chosenStr, fallbackStr);
            }
        }
    }

    // 開發用：只有一張網卡時在同一張網卡再開一條，驗複製與去重
    if ((StreamConfig.vrFlags & VIPLE_VR_SF_MULTILINK_SELFTEST) && linkCount == 1) {
        addLink(localBe, serverBe, primaryIf, false);
    }

    Limelog("[VIPLE-VR-LINK] %d link(s) prepared (interfaces=%d, server addresses=%d)\n", linkCount, ifCount, candidateCount);
    return linkCount;
}

int vrmlLinkCount(void) {
    return linkCount;
}

// §FLAT-REPAIR：這一場是平面（2D）場次的多連線（§FLAT-ML），不是 VR
static bool flatSession(void) {
    return StreamConfig.flatMultilink != 0 && !(StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED);
}

static void sendHello(void) {
    // §VR-MULTILINK-HOTADD：尾端多 count 個 epoch（舊 server 只檢查最小長度，會自然忽略）
    // §VR-LINK-RADIO：epoch 之後再多 count 個無線電編號（同上，舊 server 不讀）
    uint8_t tlv[2 + 1 + VIPLE_VR_LINK_MAX * sizeof(VIPLE_VR_LINK_DESC) + 2 * VIPLE_VR_LINK_MAX];
    uint8_t radio[VIPLE_VR_LINK_MAX];
    const int count = linkCount;
    int i, j;

    tlv[0] = VIPLE_VR_C2S_LINK_HELLO;
    tlv[2] = (uint8_t)count;
    for (i = 0; i < count; i++) {
        VRML_LINK* L = &links[i];
        VIPLE_VR_LINK_DESC d;
        memset(&d, 0, sizeof(d));
        d.linkId = L->id;
        // 我們支援的；要不要啟用由 server 決定（LINK_READY 的 hubCaps）。§VR-REPAIR-RTT 另外看 client 這一端要不要用
        // （設定或 --vr-repair-rtt off 可以不提，那就整場照原本的規則）
        d.flags = VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_HOTADD |
                  // §VR-REPAIR-WAN：提 RTT 規則的同時也表示認得「只用在遠端路徑」的限制（server 預設只給這一種）
                  ((StreamConfig.vrFlags & VIPLE_VR_SF_REPAIR_RTT) ? (VIPLE_VR_LINK_F_REPAIR_RTT | VIPLE_VR_LINK_F_REPAIR_FAR) : 0) |
                  // §FLAT-REPAIR：平面（2D）場次才提（VR 場次送出的位元組不變）
                  (flatSession() ? VIPLE_VR_LINK_F_REPAIR_FLAT : 0) |
                  // §VR-GAME-MV：app 註冊了 sink（這一場會用到）而且真的是 VR 場次才提；不提就一個位元組都不變
                  ((mvSink != NULL && (StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED)) ? VIPLE_VR_LINK_F_GAME_MV : 0) |
                  (isDedicatedIf(L->pending ? L->pendingIfName : L->ifName) ? VIPLE_VR_LINK_F_DEDICATED : 0);
        // §VR-MULTILINK-HOTADD：重綁中要送的是新路徑的埠與位址（LINK_READY 之後才會換掉 L->videoSock）
        if (L->pending) {
            d.clientVideoPort = LE16(L->pendingLocalVideoPort);
            d.clientAudioPort = LE16(L->pendingLocalAudioPort);
            memcpy(d.clientAddr, &L->pendingLocal.sin_addr.s_addr, 4);
            memcpy(d.serverAddr, &L->pendingServerV.sin_addr.s_addr, 4);
        }
        else {
            d.clientVideoPort = LE16(L->localVideoPort);
            d.clientAudioPort = LE16(L->localAudioPort);
            memcpy(d.clientAddr, &L->local.sin_addr.s_addr, 4);
            memcpy(d.serverAddr, &L->serverV.sin_addr.s_addr, 4);
        }
        memcpy(&tlv[3 + i * sizeof(d)], &d, sizeof(d));
    }
    for (i = 0; i < count; i++) {
        tlv[3 + count * sizeof(VIPLE_VR_LINK_DESC) + i] = links[i].epoch;
    }
    // §VR-LINK-RADIO：每條連線的無線電編號。開發用的 selftest（同一張網卡開兩條，就是要驗複製）不報
    for (i = 0; i < count; i++) {
        radio[i] = (StreamConfig.vrFlags & VIPLE_VR_SF_MULTILINK_SELFTEST) ? 0 :
                   linkRadioId(links[i].pending ? links[i].pendingIfName : links[i].ifName);
        tlv[3 + count * sizeof(VIPLE_VR_LINK_DESC) + count + i] = radio[i];
    }
    tlv[1] = (uint8_t)(1 + count * sizeof(VIPLE_VR_LINK_DESC) + 2 * count);
    {
        // 同一顆無線電上有兩條以上連線：記一次（內容變了才再記；HELLO 會重送）
        char line[160];
        size_t off = 0;
        uint32_t sig = 0;
        line[0] = 0;
        for (i = 0; i < count; i++) {
            for (j = 0; j < i; j++) {
                if (radio[i] != 0 && radio[i] == radio[j]) {
                    sig = sig * 31u + (uint32_t)links[j].id * 8u + links[i].id + ((uint32_t)radio[i] << 16);
                    if (off < sizeof(line)) {
                        int w = snprintf(line + off, sizeof(line) - off, "%s%d+%d(phy%u)", off ? " " : "", (int)links[j].id,
                                         (int)links[i].id, (unsigned)radio[i] - 1);
                        off += w > 0 ? (size_t)w : 0;
                    }
                    break;
                }
            }
        }
        if (sig != radioSigLogged) {
            radioSigLogged = sig;
            if (sig != 0) {
                // §VR-ML-ADAPTER-1214：server（2.1.14 起）在同一顆無線電上有串流轉接器那條時兩條都送影像，差的那條依實測停送；
                // 兩條一起拖垮上行才暫時只走較好的一條、之後再試。沒有轉接器那條才是「只走一條」
                Limelog("[VIPLE-VR-LINK] links on one Wi-Fi radio: %s - told the server (if one of them is the streaming adapter's "
                        "hotspot it sends video on both and stops a weak one by measured delivery, or falls back to the better one "
                        "for a while when both together stall the uplink; otherwise video goes on one of them only, picked by "
                        "measured link state, and the others carry tracking and control)\n", line);
            }
            else {
                Limelog("[VIPLE-VR-LINK] no two links share a Wi-Fi radio\n");
            }
        }
    }
    if (LiSendVrMessage(tlv, 2 + tlv[1], true) != 0) {
        Limelog("[VIPLE-VR-LINK] LINK_HELLO could not be sent\n");
    }
}

static void logStats(uint64_t nowMs) {
    char line[1600];  // §PERF-1113 A46：行尾多一段 dup10s（四條連線約 350 個字元）
    int off = 0;
    int i;
    uint32_t lg = legacyRxPkts;

    off += snprintf(line + off, sizeof(line) - off, "legacy rx=%u", lg - legacyRxPktsPrev);
    legacyRxPktsPrev = lg;
    // 每條連線約 150 個字元，四條連線加上行尾的 ctl 與 rtt10s 兩段要留得下（下面兩段各有自己的檢查）
    for (i = 0; i < linkCount && off < (int)sizeof(line) - 560; i++) {
        VRML_LINK* L = &links[i];
        uint32_t rx = L->rxPkts, used = L->rxUsed, ts = L->trkSent, td = L->trkDrop;
        uint32_t gap = L->gapMaxUsStats;
        uint16_t rtt = L->rttMs10;
        char rttStr[16];

        L->gapMaxUsStats = 0;
        if (rtt == VIPLE_VR_LINK_RTT_UNKNOWN) {
            snprintf(rttStr, sizeof(rttStr), "-");
        }
        else {
            snprintf(rttStr, sizeof(rttStr), "%.1f", rtt / 10.0);
        }
        off += snprintf(line + off, sizeof(line) - off,
                        " | L%d %s %s rx=%u used=%u gapMaxMs=%.1f rttMs=%s burstMbps=%u lagMs=%.1f trk=%u drop=%u epoch=%u",
                        (int)L->id, L->ifName[0] ? L->ifName : "?",
                        L->ifGone ? "ifgone" : (L->pending ? "rebind" :
                                                (L->refused ? "refused" : (isConfirmed(L, nowMs) ? (L->standby ? "standby" : "up") : (L->ready ? "unconfirmed" : "pending")))),
                        rx - L->rxPktsPrev, used - L->rxUsedPrev, gap / 1000.0, rttStr, (unsigned)L->burstMbps,
                        L->lagUs / 1000.0, ts - L->trkSentPrev, td - L->trkDropPrev, (unsigned)L->epoch);
        L->rxPktsPrev = rx;
        L->rxUsedPrev = used;
        L->trkSentPrev = ts;
        L->trkDropPrev = td;
    }
    if (hubCaps != 0 && off < (int)sizeof(line) - 96) {
        uint32_t cs = ctlSent, cd = ctlDrop, sr = s2cRx, sd = s2cDup, sb = s2cBad;
        off += snprintf(line + off, sizeof(line) - off, " | ctl tx=%u drop=%u s2c rx=%u dup=%u bad=%u",
                        cs - ctlSentPrev, cd - ctlDropPrev, sr - s2cRxPrev, sd - s2cDupPrev, sb - s2cBadPrev);
        ctlSentPrev = cs;
        ctlDropPrev = cd;
        s2cRxPrev = sr;
        s2cDupPrev = sd;
        s2cBadPrev = sb;
    }
    if ((hubCaps & VIPLE_VR_LINK_F_HOTADD) && off < (int)sizeof(line) - 72) {
        off += snprintf(line + off, sizeof(line) - off, " | hotadd scans=%d rebinds=%d refused=%d",
                        hotaddScans, hotaddRebinds, hotaddRefusals);
    }
    // §VR-REPAIR-RTT（量測）：每條連線這 10 秒的往返時間——樣本數、最小／平均／最大，與最近 VRRR_RTT_WIN 筆的
    // 最小／中位數／第二大（補包的時間預算看的是後面這一組）。上面的 rttMs 只是最近一筆。新欄位加在行尾
    for (i = 0; i < linkCount && off < (int)sizeof(line) - 112; i++) {
        VRML_LINK* L = &links[i];
        const uint32_t count = L->rttSampleCount, sum = L->rttSampleSumMs10;
        const uint32_t n = count - L->rttSampleCountPrev;
        const uint16_t mn = L->rttMinMs10Stats, mx = L->rttMaxMs10Stats;

        L->rttMinMs10Stats = 0xFFFF;
        L->rttMaxMs10Stats = 0;
        off += snprintf(line + off, sizeof(line) - off, "%s L%d n=%u", i == 0 ? " | rtt10s" : "", (int)L->id, n);
        if (n != 0 && mn != 0xFFFF) {
            off += snprintf(line + off, sizeof(line) - off, " min=%.1f avg=%.1f max=%.1f win=%.1f/%.1f/%.1f",
                            mn / 10.0, (sum - L->rttSampleSumPrev) / 10.0 / n, mx / 10.0,
                            L->rttWinLoMs10 / 10.0, L->rttWinMidMs10 / 10.0, L->rttWinHiMs10 / 10.0);
        }
        L->rttSampleCountPrev = count;
        L->rttSampleSumPrev = sum;
    }
    // §PERF-1113 A46（量測）：第二份副本的貢獻（記法見 dupNote、noteLag）。first＝這條送來第一份的封包；uniq＝其中別條在
    // 一個幀週期內沒送到的；late＝這條送來的那一份比第一份晚超過一個幀週期；solo＝這條最先送到的幀（斜線後）裡，
    // 一個幀週期內沒有別條送到同一幀的。最近 8 幀還沒結算、10 秒邊界上的封包可能算到隔壁，數字是近似值。只有一條連線時不印
    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        const uint32_t df = L->dupFirst, dp = L->dupPaired, dl = L->dupLate, lf = L->leadFrames, sf = L->soloFrames;
        const uint32_t first = df - L->dupFirstPrev, paired = dp - L->dupPairedPrev;

        if (linkCount >= 2 && off < (int)sizeof(line) - 104) {
            off += snprintf(line + off, sizeof(line) - off, "%s L%d first=%u uniq=%u late=%u solo=%u/%u", i == 0 ? " | dup10s" : "",
                            (int)L->id, first, first > paired ? first - paired : 0, dl - L->dupLatePrev, sf - L->soloFramesPrev,
                            lf - L->leadFramesPrev);
        }
        // 沒印也要跟上：之後才多出第二條連線時，第一次印的不能是整場的累計
        L->dupFirstPrev = df;
        L->dupPairedPrev = dp;
        L->dupLatePrev = dl;
        L->leadFramesPrev = lf;
        L->soloFramesPrev = sf;
    }
    Limelog("[VIPLE-VR-LINK] 10s: %s\n", line);

    // §VR-GAME-MV：遊戲內 MV 的收包與組包（只有協商了 F_GAME_MV 的場次才印）。chunks／dup 是多連線各一份、
    // 去重之後的塊數；bad＝GCM 驗證失敗（含驗證通過但標頭不合理）；frames＝交給 sink 的幀；dropped＝丟掉的半成品幀。
    if (hubCaps & VIPLE_VR_LINK_F_GAME_MV) {
        const uint32_t chunks = mvRxChunks, dup = mvRxDup, bad = mvRxBad, frames = mvFrames, dropped = mvDropped;
        Limelog("[VIPLE-VR-MV-RX] 10s: chunks=%u dup=%u bad=%u frames=%u dropped=%u\n",
                chunks - mvRxChunksPrev, dup - mvRxDupPrev, bad - mvRxBadPrev, frames - mvFramesPrev, dropped - mvDroppedPrev);
        mvRxChunksPrev = chunks;
        mvRxDupPrev = dup;
        mvRxBadPrev = bad;
        mvFramesPrev = frames;
        mvDroppedPrev = dropped;
    }
}

// §REVIEW-1118B：呼叫端已持有 pendMutex。把 pending 欄位換成 INVALID_SOCKET，回傳換出來的值。
// 1＝這次拿走了至少一個 fd（呼叫端解鎖之後才能 close）；-1＝欄位已經是 INVALID，沒有東西可關。
// 不在這裡 close：close 可能堵住，不能佔著這把鎖讓接收執行緒換檔等。
static int pendTake(VRML_LINK* L, SOCKET* video, SOCKET* audio) {
    *video = INVALID_SOCKET;
    *audio = INVALID_SOCKET;
    if (L->pendingVideoSock == INVALID_SOCKET && L->pendingAudioSock == INVALID_SOCKET) {
        // 別人已經換走了。pending 還留著會讓後面的熱插拔一直看到「有人在重綁」。
        L->pending = false;
        L->pendingGen = 0;
        L->activateGen = 0;
        L->pendPub = 0;
        return -1;
    }
    *video = L->pendingVideoSock;
    L->pendingVideoSock = INVALID_SOCKET;
    *audio = L->pendingAudioSock;
    L->pendingAudioSock = INVALID_SOCKET;
    L->pending = false;
    L->pendingGen = 0;
    L->activateGen = 0;
    L->activateAtMs = 0;
    L->ackWarned = false;
    L->pendPub = 0;
    return 1;
}

static void pendFinishClose(VRML_LINK* L, SOCKET video, SOCKET audio, const char* why, bool fromServer, int tries) {
    // 解鎖之後才關。同一個 fd 值只會被一個呼叫端從欄位換走，這裡不會關到第二遍。
    closeSocket(video);
    closeSocket(audio);
    if (fromServer) {
        Limelog("[VIPLE-VR-LINK] hot-add link %d refused by the server (try %d/%d)\n", (int)L->id,
                tries, VRML_HOTADD_REFUSE_MAX);
    }
    Limelog("[VIPLE-VR-LINK] hot-add link %d %s; will retry after %d ms\n", (int)L->id, why, VRML_HOTADD_REFUSE_MS);
}

// vrmlStop 用。接收執行緒已經結束，poll set 不會再讀，所以連已經標進 pendPub 的 fd 也要關，否則沒 commit 的重綁會漏 fd。
// 跟還在 vrmlOnS2C 裡的 REFUSED 搶的是欄位裡的值：先換成 INVALID_SOCKET 的那個才 close。
static void hotaddClosePending(VRML_LINK* L) {
    SOCKET vs;
    SOCKET as;

    if (!pendMutexCreated) {
        if (L->pendingVideoSock != INVALID_SOCKET) {
            closeSocket(L->pendingVideoSock);
            L->pendingVideoSock = INVALID_SOCKET;
        }
        if (L->pendingAudioSock != INVALID_SOCKET) {
            closeSocket(L->pendingAudioSock);
            L->pendingAudioSock = INVALID_SOCKET;
        }
        return;
    }
    PltLockMutex(&pendMutex);
    vs = L->pendingVideoSock;
    L->pendingVideoSock = INVALID_SOCKET;
    as = L->pendingAudioSock;
    L->pendingAudioSock = INVALID_SOCKET;
    L->pending = false;
    L->pendingGen = 0;
    L->activateGen = 0;
    L->pendPub = 0;
    PltUnlockMutex(&pendMutex);
    closeSocket(vs);
    closeSocket(as);
}

// HELLO 重送用完，這次重綁作廢。已經啟動（activateGen）或已經進 poll set（pendPub）就不關：
// fd 已經交出去了，在這裡 close 會讓 poll 拿到已關閉的 handle。refuseTries 只在真的拿走 fd 時加，
// 跟控制執行緒的 REFUSED 不會各加一次。
static void hotaddAbortPending(VRML_LINK* L, const char* why, uint64_t nowMs) {
    SOCKET vs = INVALID_SOCKET;
    SOCKET as = INVALID_SOCKET;
    int took = -1;
    int tries = 0;

    if (!pendMutexCreated) {
        return;
    }
    PltLockMutex(&pendMutex);
    if (L->ready || L->activateGen != 0 || L->pendPub != 0) {
        PltUnlockMutex(&pendMutex);
        Limelog("[VIPLE-VR-LINK] hot-add link %d %s after activation; keeping the new sockets until stop\n", (int)L->id, why);
        return;
    }
    if (L->pending && L->helloTries >= VRML_HELLO_MAX_TRIES) {
        took = pendTake(L, &vs, &as);
        if (took == 1) {
            L->refusedAtMs = nowMs;
            if (L->refuseTries < 255) {
                L->refuseTries++;
            }
            tries = L->refuseTries;
        }
    }
    PltUnlockMutex(&pendMutex);
    if (took == 1) {
        pendFinishClose(L, vs, as, why, false, tries);
    }
}

// 控制執行緒收到 REFUSED。activateGen 已經非 0、或 fd 已經進 poll set、或 commit 已經把 ready 設上：
// 這筆是晚到的拒絕，忽略，不要 abort，也不要動 refuseTries（間隔與次數都留給還沒啟動的那次）。
static void noteLinkRefused(VRML_LINK* L, uint64_t nowMs) {
    SOCKET vs = INVALID_SOCKET;
    SOCKET as = INVALID_SOCKET;
    int took = -1;
    int tries = 0;
    bool late = false;
    bool plainLog = false;

    if (!pendMutexCreated) {
        if (!L->refused) {
            Limelog("[VIPLE-VR-LINK] link %d refused by the server\n", (int)L->id);
        }
        L->refused = true;
        return;
    }
    PltLockMutex(&pendMutex);
    if (L->ready || L->activateGen != 0 || L->pendPub != 0) {
        // ready 已經設上、而且 pending 也清了：commit 或一般的 OK 贏了，這筆拒絕沒有熱插拔可收。
        late = (L->activateGen != 0) || (L->pendPub != 0) || L->pending;
        PltUnlockMutex(&pendMutex);
        if (late) {
            Limelog("[VIPLE-VR-LINK] hot-add link %d refused by the server after activation; ignoring the late refusal\n",
                    (int)L->id);
        }
        return;
    }
    if (L->pending && L->pendingGen != 0) {
        took = pendTake(L, &vs, &as);
        if (took == 1) {
            L->refused = true;
            L->refusedAtMs = nowMs;
            if (L->refuseTries < 255) {
                L->refuseTries++;
            }
            tries = L->refuseTries;
            hotaddRefusals++;
        }
        PltUnlockMutex(&pendMutex);
        if (took == 1) {
            pendFinishClose(L, vs, as, "was refused by the server", true, tries);
        }
        return;
    }
    // §REVIEW-1215 R091：不修——熱插拔「新增」的連線（addLink，不是重綁，pending 是 false）被拒或 HELLO 重送用完時
    // 走這裡：只設 refused，沒有 refusedAtMs／refuseTries，之後不重試也不回收，佔著名額直到那張介面再消失一次。
    // 把它納入重試與回收是改連線狀態機（哪時候再送 HELLO、何時關 socket、和兩條接收執行緒換 fd 的順序），
    // 要在頭盔上拔插網路實跑才驗得了
    plainLog = !L->refused;
    L->refused = true;
    PltUnlockMutex(&pendMutex);
    if (plainLog) {
        Limelog("[VIPLE-VR-LINK] link %d refused by the server\n", (int)L->id);
    }
}

// 兩條接收執行緒都換好 fd 之後才由 ping 執行緒收尾：舊 socket 已經不在任何 poll set 裡，可以安全關閉。
static void hotaddCommitPending(VRML_LINK* L, uint64_t nowMs) {
    SOCKET vs;
    SOCKET as;
    struct sockaddr_in local;
    struct sockaddr_in serverV;
    struct sockaddr_in serverA;
    uint16_t vp;
    uint16_t ap;
    const bool hadPairFallback = vrmlp_fallback_active(&L->pairFallback);
    const uint32_t pairFallbackTarget = L->pairFallback.target;

    // §REVIEW-1118B：先在 pendMutex 裡把 fd 讀出來，先不要清欄位。清太早的話，音訊執行緒
    // 正要換檔會看到 INVALID，poll set 留在舊 fd 上，下面又把舊 fd 關掉。abort 在 activateGen
    // 還不是 0 時不會關，所以這段期間欄位留著是安全的。不跟 sockMutex 同時拿。
    PltLockMutex(&pendMutex);
    vs = L->pendingVideoSock;
    as = L->pendingAudioSock;
    local = L->pendingLocal;
    serverV = L->pendingServerV;
    serverA = L->pendingServerA;
    vp = L->pendingLocalVideoPort;
    ap = L->pendingLocalAudioPort;
    PltUnlockMutex(&pendMutex);
    if (vs == INVALID_SOCKET || as == INVALID_SOCKET) {
        return;
    }

    PltLockMutex(&sockMutex);
    if (L->videoSock != INVALID_SOCKET) {
        closeSocket(L->videoSock);
    }
    if (L->audioSock != INVALID_SOCKET) {
        closeSocket(L->audioSock);
    }
    L->videoSock = vs;
    L->audioSock = as;
    L->local = local;
    L->serverV = serverV;
    L->serverA = serverA;
    L->localVideoPort = vp;
    L->localAudioPort = ap;
    PltUnlockMutex(&sockMutex);
    // §REVIEW-1103：重綁到名稱不同的網卡時一定要更新 ifName，否則下一輪 hotaddScan
    // 用舊名稱比對，判定介面消失（ifGone）而整場停用這條連線。
    if (L->pendingIfName[0] != '\0') {
        snprintf(L->ifName, sizeof(L->ifName), "%s", L->pendingIfName);
        L->pendingIfName[0] = '\0';
    }
    // §REVIEW-1119：位址與 ifName 都寫完再 release，然後才把 ready 設上、ifGone 清掉。
    // 沒有這道屏障時，ARM 上別的執行緒可能先看到 ready，snprintf 還寫到一半，%s 會讀過緩衝區。
    VRML_RELEASE_FENCE();
    // 擁有權已經在 videoSock／audioSock。這裡只把 pending 欄位換成 INVALID，不 close；
    // 跟 activateGen 清成 0 放在同一把鎖裡，abort 才不會看到「已結束」但又讀到舊的 fd 值。
    PltLockMutex(&pendMutex);
    if (L->pendingVideoSock == vs) {
        L->pendingVideoSock = INVALID_SOCKET;
    }
    if (L->pendingAudioSock == as) {
        L->pendingAudioSock = INVALID_SOCKET;
    }
    L->pending = false;
    L->pendingGen = 0;
    L->activateGen = 0;
    L->activateAtMs = 0;
    L->ackWarned = false;
    L->pendPub = 0;
    L->fallbackServerBe = vrmlp_fallback_kept(L->fallbackServerBe, false, false, true);
    vrmlp_fallback_clear(&L->pairFallback);
    L->lastPingSentMs = 0;
    L->pairAtMs = 0;
    L->ready = true;
    L->refused = false;
    L->ifGone = false;
    L->ifGoneAtMs = 0;
    L->refusedAtMs = 0;
    L->refuseTries = 0;
    L->helloTries = 0;
    L->lastHelloMs = nowMs;
    PltUnlockMutex(&pendMutex);

    if (hadPairFallback) {
        Limelog("[VIPLE-VR-LINK] link %d: fallback to old pairing %08x succeeded\n", (int)L->id,
                (unsigned)ntohl(pairFallbackTarget));
    }
    // §REVIEW-1118：接收統計改在影像執行緒換上新 socket 時清（replaceRxSet）。留在這裡會由 ping 執行緒跨執行緒把 runCount 寫成 0，finishRun 可能除到零。
    hotaddRebinds++;
    Limelog("[VIPLE-VR-LINK] hot-add link %d rebound to %s (video:%u audio:%u, epoch=%u)\n", (int)L->id, L->ifName,
            (unsigned)ntohs(L->serverV.sin_port), (unsigned)ntohs(L->serverA.sin_port), (unsigned)L->epoch);
}

// 在既有的 slot 上重綁：先開好新 socket 放進 pending，HELLO 送出去之後由接收執行緒換 fd。
// keepPairFallback＝這次是 §ML-PAIR 的退回重綁（由 pairFallbackService 發起）：保留 pairFallback 狀態給失敗重試；
// 正常熱插拔重綁則清掉舊的退回狀態。
static bool hotaddStartRebind(VRML_LINK* L, const VRML_CAND* cand, uint64_t nowMs, bool keepPairFallback) {
    SOCKET vs, as;
    uint16_t vp, ap;

    if (L->pending) {
        return false;
    }
    if (!keepPairFallback) {
        L->fallbackServerBe = vrmlp_fallback_kept(L->fallbackServerBe, false, true, false);
        vrmlp_fallback_clear(&L->pairFallback);
    }
    L->pairAtMs = 0;
    vs = openLinkSocket(cand->localBe, cand->ifName, false,
                        VRML_RECV_PACKETS_BUFFERED * (StreamConfig.packetSize + MAX_RTP_HEADER_SIZE), SOCK_QOS_TYPE_VIDEO);
    as = openLinkSocket(cand->localBe, cand->ifName, false, 0, SOCK_QOS_TYPE_AUDIO);
    if (vs == INVALID_SOCKET || as == INVALID_SOCKET) {
        Limelog("[VIPLE-VR-LINK] hot-add link %d: could not open the new sockets (error %d)\n", (int)L->id, (int)LastSocketError());
        if (vs != INVALID_SOCKET) {
            closeSocket(vs);
        }
        if (as != INVALID_SOCKET) {
            closeSocket(as);
        }
        return false;
    }
    vp = boundPort(vs);
    ap = boundPort(as);
    if (vp == 0 || ap == 0) {
        closeSocket(vs);
        closeSocket(as);
        return false;
    }

    // §REVIEW-1118B：新 fd 跟 pending=true 要在同一把鎖裡公開。否則 abort 可能先看到 pending，
    // 鎖裡卻還讀到上一輪留下的 INVALID，把這次重綁當成已經收掉。sendHello 是網路傳送，放在鎖外面。
    PltLockMutex(&pendMutex);
    memset(&L->pendingLocal, 0, sizeof(L->pendingLocal));
    L->pendingLocal.sin_family = AF_INET;
    L->pendingLocal.sin_addr.s_addr = cand->localBe;
    L->pendingServerV = L->pendingLocal;
    L->pendingServerV.sin_addr.s_addr = cand->serverBe;
    L->pendingServerA = L->pendingServerV;
    L->pendingVideoSock = vs;
    L->pendingAudioSock = as;
    L->pendingLocalVideoPort = vp;
    L->pendingLocalAudioPort = ap;
    snprintf(L->pendingIfName, sizeof(L->pendingIfName), "%s", cand->ifName);
    L->pendingGen = ++hotaddGen;
    if (L->pendingGen == 0) {
        L->pendingGen = ++hotaddGen;
    }
    L->ackVideo = 0;
    L->ackAudio = 0;
    L->activateGen = 0;
    L->activateAtMs = 0;
    L->ackWarned = false;
    L->pendPub = 0;
    VRML_RELEASE_FENCE();  // 先讓 pending 的 fd／位址／埠都可見，再公開 pending
    L->pending = true;
    L->ready = false;
    L->refused = false;
    PltUnlockMutex(&pendMutex);
    L->epoch = (uint8_t)(L->epoch + 1);
    if (L->epoch == 0) {
        L->epoch = 1;  // 0 在 server 是「舊 client」的預設值；不要繞回去
    }
    L->lastHelloMs = nowMs;
    L->helloTries = 1;
    Limelog("[VIPLE-VR-LINK] hot-add link %d: rebinding to '%s' %08x -> server %08x/%u (epoch=%u)\n", (int)L->id,
            cand->ifName, (unsigned)ntohl(cand->localBe), (unsigned)ntohl(cand->serverBe), (unsigned)vp, (unsigned)L->epoch);
    sendHello();
    return true;
}

static bool hotaddPendingAny(void) {
    int i;
    for (i = 0; i < linkCount; i++) {
        if (links[i].pending) {
            return true;
        }
    }
    return false;
}

static bool ifUsable(const LC_NET_INTERFACE* it) {
    if (!it->up || it->family != AF_INET || it->type == LC_NETIF_TYPE_LOOPBACK) {
        return false;
    }
#ifdef __linux__
    // 和 vrmlPrepare 相同：USB 網路 gadget 目前會卡死
    if (strncmp(it->name, "usb", 3) == 0 || strncmp(it->name, "rndis", 5) == 0 || strncmp(it->name, "ncm", 3) == 0) {
        return false;
    }
#endif
    return true;
}

static bool hotaddApplyCandidate(const VRML_CAND* cand, uint64_t nowMs) {
    int n = linkCount;
    int i;

    // 先找一個已消失的非主連線 slot 就地重綁（沿用索引與 linkId）
    for (i = 0; i < n; i++) {
        VRML_LINK* L = &links[i];
        if (L->primary || !L->ifGone || L->pending) {
            continue;
        }
        if (nowMs - L->ifGoneAtMs < 2500) {
            continue;  // 讓 server 的 2 s 死亡判定真的過，免得白吃一次 REFUSED
        }
        if (L->refuseTries >= VRML_HOTADD_REFUSE_MAX) {
            continue;
        }
        // §REVIEW-1111（第二輪）：refusedAtMs 是另一條執行緒寫的，可能比這一輪的 nowMs 晚；相減會下溢成很大的數、冷卻期被跳過
        if (L->refusedAtMs != 0 && (nowMs < L->refusedAtMs || nowMs - L->refusedAtMs < VRML_HOTADD_REFUSE_MS)) {
            continue;
        }
        return hotaddStartRebind(L, cand, nowMs, false);
    }

    // 還有死掉的 slot（重試次數用完或還在 10 s 的等待期）就不再新增連線：先讓它回來，避免 id 越長越多
    for (i = 0; i < n; i++) {
        if (links[i].ifGone) {
            return false;
        }
    }

    if (n >= VIPLE_VR_LINK_MAX) {
        return false;
    }
    if (!addLink(cand->localBe, cand->serverBe, cand->ifName, false)) {
        return false;
    }
    links[n].lastHelloMs = nowMs;
    links[n].helloTries = 1;
    sendHello();
    Limelog("[VIPLE-VR-LINK] hot-add link %d created on '%s' <-> server %08x\n", (int)links[n].id, cand->ifName,
            (unsigned)ntohl(cand->serverBe));
    return true;
}

// 每 2 s 掃一次：先標記消失的介面，再找「尚未綁定、且能在 server 位址清單裡找到同子網路」的新介面。
// 候選要連續 VRML_HOTADD_STABLE_SCANS 次都成立才動手；一次最多新增或重綁一條。
static void hotaddScan(uint64_t nowMs) {
    LC_NET_INTERFACE ifs[LC_NETIF_MAX_COUNT];
    uint32_t addrs[VIPLE_VR_LINK_ADDR_MAX];
    int addrCount, ifCount;
    int i, c, k;

    hotaddScans++;
    ifCount = lcEnumNetInterfaces(ifs, LC_NETIF_MAX_COUNT);
    if (ifCount < 0) {
        ifCount = 0;
    }
    addrCount = serverAddrCount;
    VRML_ACQUIRE_FENCE();
    if (addrCount > VIPLE_VR_LINK_ADDR_MAX) {
        addrCount = VIPLE_VR_LINK_ADDR_MAX;
    }
    memcpy(addrs, serverAddrs, (size_t)addrCount * sizeof(addrs[0]));

    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        bool present = false;

        // 主連線是 session 本身那條，換掉會讓 ENet 與 primary 模式失去意義。
        // §REVIEW-1118：重綁進行中 local 仍是舊網卡。舊網卡短暫回來不能把進行中的重綁狀態清掉。
        if (L->primary || L->pending) {
            continue;
        }
        for (c = 0; c < ifCount; c++) {
            if (!ifUsable(&ifs[c])) {
                continue;
            }
            if (((struct sockaddr_in*)&ifs[c].addr)->sin_addr.s_addr != L->local.sin_addr.s_addr) {
                continue;
            }
            if (L->ifName[0] != '\0' && strncmp(ifs[c].name, L->ifName, sizeof(L->ifName)) != 0) {
                continue;
            }
            present = true;
            break;
        }
        if (!present) {
            if (!L->ifGone) {
                L->ifGone = true;
                L->ifGoneAtMs = nowMs;
                // 介面不見了：進行中的退回先取消，目標位址留著等介面回來再重新計時。
                L->fallbackServerBe = vrmlp_fallback_resume_on_if_gone(L->fallbackServerBe, &L->pairFallback);
                L->pairAtMs = 0;
                L->lastPingSentMs = 0;
                Limelog("[VIPLE-VR-LINK] hot-add link %d: interface '%s' is gone; PING paused\n", (int)L->id, L->ifName);
            }
        }
        else if (L->ifGone) {
            // 同一個位址回來了：伺服器若還留著這個 slot 會回原埠，不會重建
            L->ifGone = false;
            L->ifGoneAtMs = 0;
            L->ready = false;
            L->refused = false;
            L->refuseTries = 0;
            L->refusedAtMs = 0;
            L->helloTries = 0;
            L->lastHelloMs = 0;
            Limelog("[VIPLE-VR-LINK] hot-add link %d: interface '%s' is back; asking for its ports again\n", (int)L->id, L->ifName);
        }
    }

    if (hotaddPendingAny()) {
        scanCand.valid = false;
        return;
    }

    for (c = 0; c < ifCount; c++) {
        uint32_t localBe;
        bool used = false;
        uint32_t serverBe = 0;

        if (!ifUsable(&ifs[c])) {
            continue;
        }
        localBe = ((struct sockaddr_in*)&ifs[c].addr)->sin_addr.s_addr;
        for (i = 0; i < linkCount; i++) {
            if (links[i].local.sin_addr.s_addr == localBe) {
                used = true;
                break;
            }
        }
        if (used) {
            continue;
        }
        // §REVIEW-1118：上一輪這張開 socket 失敗。先跳過，讓排在後面的介面進得了這個迴圈。
        if (scanFailBe != 0 && localBe == scanFailBe) {
            continue;
        }
        for (k = 0; k < addrCount; k++) {
            if (sameSubnet4(localBe, addrs[k], ifs[c].prefixLen)) {
                serverBe = addrs[k];
                break;
            }
        }
        if (serverBe == 0) {
            continue;  // 這張網卡找不到同子網路的 server 位址（例如 prefixLen 未知）
        }
        if (scanCand.valid && scanCand.localBe == localBe && scanCand.serverBe == serverBe &&
            strncmp(scanCand.ifName, ifs[c].name, sizeof(scanCand.ifName)) == 0) {
            scanCand.strikes++;
        }
        else {
            memset(&scanCand, 0, sizeof(scanCand));
            scanCand.valid = true;
            scanCand.localBe = localBe;
            scanCand.serverBe = serverBe;
            snprintf(scanCand.ifName, sizeof(scanCand.ifName), "%s", ifs[c].name);
            scanCand.strikes = 1;
        }
        if (scanCand.strikes >= VRML_HOTADD_STABLE_SCANS) {
            if (!hotaddApplyCandidate(&scanCand, nowMs)) {
                // §REVIEW-1118：這張開不起 socket。記下來並改看下一張，否則排在前面的壞網卡會讓後面的整場掃不到。
                scanFailBe = localBe;
                scanCand.valid = false;
                continue;
            }
            scanFailBe = 0;
            scanCand.valid = false;
        }
        return;
    }
    scanCand.valid = false;
    // §REVIEW-1118：沒有別張可試。清掉失敗記號，下一輪再給那張一次機會（暫時開不起來的錯誤才回得來）。
    scanFailBe = 0;
}

// 已經 READY OK、等兩條接收執行緒換好 fd 的連線：兩邊都 ack 才收尾（關舊 socket）。
static void hotaddServicePending(uint64_t nowMs) {
    int i;
    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        if (!L->pending || L->activateGen == 0 || L->activateGen != L->pendingGen) {
            continue;
        }
        // §REVIEW-1118：音訊接收沒在用這個 set（例如音訊走 QUIC、從來沒進 vrmlRecvAudio）時 ackAudio 永遠等不到，
        // 這條連線與之後的熱插拔會一直卡在 pending。有人在收才等音訊那側。
        if (L->ackVideo == L->activateGen && (audioSet.count == 0 || L->ackAudio == L->activateGen)) {
            VRML_ACQUIRE_FENCE();
            hotaddCommitPending(L, nowMs);
        }
        else if (!L->ackWarned && L->activateAtMs != 0 && nowMs > L->activateAtMs && nowMs - L->activateAtMs >= VRML_HOTADD_ACK_MS) {
            L->ackWarned = true;
            Limelog("[VIPLE-VR-LINK] hot-add link %d: receive threads have not switched yet; keeping both socket sets\n",
                    (int)L->id);
        }
    }
}

static bool hotaddHelloEligible(const VRML_LINK* L, uint64_t nowMs) {
    if (L->ready || L->refused || !started) {
        return false;
    }
    if (!L->pending && L->ifGone) {
        return false;  // 介面不見了，等掃描找到新位址再重綁
    }
    if (L->pending && L->activateGen != 0) {
        return false;  // READY OK，正在等接收執行緒
    }
    if (L->helloTries >= VRML_HELLO_MAX_TRIES) {
        return false;
    }
    return nowMs - L->lastHelloMs >= VRML_HELLO_RETRY_MS;
}

// 每條連線自己的 HELLO 重送（初始與重綁共用）。整份清單一次送，所以一輪最多一則。
static void hotaddHelloRetries(uint64_t nowMs) {
    bool need = false;
    int i;

    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        // §REVIEW-1119：最後一則 HELLO 也要等滿一個重送間隔才算逾時。原本送完第 5 則、下一圈（約 250 ms）就放棄，
        // 回覆稍慢（控制通道重傳一次）就被當成失敗；三次之後這條連線整場不再重綁。
        if (L->pending && L->activateGen == 0 && L->helloTries >= VRML_HELLO_MAX_TRIES &&
            nowMs >= L->lastHelloMs && nowMs - L->lastHelloMs >= VRML_HELLO_RETRY_MS) {
            // §REVIEW-1118B：refuseTries 改在鎖裡、而且只有真的拿走 fd 才加。這裡先加的話，跟 REFUSED 會各算一次。
            hotaddAbortPending(L, "got no LINK_READY after the HELLO retries", nowMs);
            continue;
        }
        if (hotaddHelloEligible(L, nowMs)) {
            need = true;
        }
    }
    if (!need) {
        return;
    }
    sendHello();
    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        if (hotaddHelloEligible(L, nowMs)) {
            L->lastHelloMs = nowMs;
            L->helloTries++;
        }
    }
}

// §ML-PAIR：新配對選了和舊規則不同的 server 位址時，先照新位址直接連。等滿 VRML_PAIR_FALLBACK_MS 還沒收到
// 任何 PONG（或 server 直接拒絕）就停送這條舊位址的 PING，等主機的靜默門檻過了才經既有熱插拔重綁回舊配法。
// §ML-PAIR-RETRY：被拒絕或沒成功時依 VrMultiLinkPair.h 的排程加長間隔重試（有次數上限）；主連線不經過這裡。
static void pairFallbackService(uint64_t nowMs) {
    int i;

    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];

        // 停送 PING 等待退回期間收到 PONG：原路其實還通，取消退回並恢復送 PING。
        if (L->pairFallback.phase == VRMLP_FB_SILENCE && L->lastPongMs != 0) {
            vrmlp_fallback_clear(&L->pairFallback);
            Limelog("[VIPLE-VR-LINK] link %d: PONG arrived while waiting to fall back; keeping the paired address\n",
                    (int)L->id);
            continue;
        }
        if (L->pairFallback.phase == VRMLP_FB_IDLE) {
            if (L->fallbackServerBe == 0) {
                continue;
            }
            if (!vrmlp_should_fallback(L->fallbackServerBe != 0, L->primary, L->pending, L->ready,
                                       L->lastPongMs != 0, L->refused, (hubCaps & VIPLE_VR_LINK_F_HOTADD) != 0,
                                       L->ifGone, nowMs, L->pairAtMs, (uint64_t)VRML_PAIR_FALLBACK_MS)) {
                continue;
            }
            {
                const uint32_t targetBe = L->fallbackServerBe;
                L->fallbackServerBe = 0;  // 交給 pairFallback 狀態；不再由 should_fallback 重入
                vrmlp_fallback_begin(&L->pairFallback, targetBe, nowMs, L->lastPingSentMs);
                Limelog("[VIPLE-VR-LINK] link %d: server %08x unreachable; PING paused, fallback to old pairing %08x after %llu ms\n",
                        (int)L->id, (unsigned)ntohl(L->serverV.sin_addr.s_addr), (unsigned)ntohl(targetBe),
                        (unsigned long long)(L->pairFallback.atMs > nowMs ? L->pairFallback.atMs - nowMs : 0));
            }
        }
        if (L->pairFallback.phase == VRMLP_FB_IDLE) {
            continue;
        }
        {
            const uint32_t targetBe = L->pairFallback.target;
            const uint8_t tries = L->pairFallback.tries;
            const VRMLP_FB_STEP step = vrmlp_fallback_step(&L->pairFallback, nowMs, L->pending, L->ready);
            if (step == VRMLP_FB_STEP_LAUNCH) {
                VRML_CAND cand;
                const unsigned attempt = (unsigned)L->pairFallback.tries;
                memset(&cand, 0, sizeof(cand));
                cand.valid = true;
                cand.localBe = L->local.sin_addr.s_addr;
                cand.serverBe = targetBe;
                snprintf(cand.ifName, sizeof(cand.ifName), "%s", L->ifName);
                if (hotaddStartRebind(L, &cand, nowMs, true)) {
                    Limelog("[VIPLE-VR-LINK] link %d: fallback to old pairing %08x attempt %u/%u (epoch=%u)\n", (int)L->id,
                            (unsigned)ntohl(targetBe), attempt, (unsigned)VRMLP_FALLBACK_MAX_TRIES, (unsigned)L->epoch);
                }
                else {
                    const VRMLP_FB_STEP after = vrmlp_fallback_launch_failed(&L->pairFallback, nowMs);
                    Limelog("[VIPLE-VR-LINK] link %d: could not start fallback rebind to old pairing %08x (attempt %u/%u)%s\n",
                            (int)L->id, (unsigned)ntohl(targetBe), attempt, (unsigned)VRMLP_FALLBACK_MAX_TRIES,
                            after == VRMLP_FB_STEP_GIVE_UP ? "; giving up" : "; will retry");
                }
            }
            else if (step == VRMLP_FB_STEP_RETRY) {
                Limelog("[VIPLE-VR-LINK] link %d: fallback attempt %u/%u to old pairing %08x failed; retrying in %llu ms\n",
                        (int)L->id, (unsigned)tries, (unsigned)VRMLP_FALLBACK_MAX_TRIES, (unsigned)ntohl(targetBe),
                        (unsigned long long)(L->pairFallback.atMs > nowMs ? L->pairFallback.atMs - nowMs : 0));
            }
            else if (step == VRMLP_FB_STEP_GIVE_UP) {
                Limelog("[VIPLE-VR-LINK] link %d: giving up fallback to old pairing %08x after %u attempt(s)\n", (int)L->id,
                        (unsigned)ntohl(targetBe), (unsigned)tries);
            }
        }
    }
}

static void PingThreadProc(void* context) {
    uint64_t lastStatsMs = PltGetMillis();
    int scanTick = 0;
    (void)context;

    while (!PltIsThreadInterrupted(&pingThread)) {
        uint64_t nowMs = PltGetMillis();
        int i;

        hotaddServicePending(nowMs);
        hotaddHelloRetries(nowMs);
        pairFallbackService(nowMs);
        if ((hubCaps & VIPLE_VR_LINK_F_HOTADD) && ++scanTick >= VRML_HOTADD_SCAN_EVERY) {
            scanTick = 0;
            hotaddScan(nowMs);
        }

        const bool directUp = directLinkConfirmed(nowMs);
        for (i = 0; i < linkCount; i++) {
            VRML_LINK* L = &links[i];
            struct {
                VIPLE_VR_LINK_HDR hdr;
                VIPLE_VR_LINK_PING ping;
            } pkt;
            uint32_t gapUs;

            if (!L->ready || L->ifGone || L->pending || vrmlp_fallback_active(&L->pairFallback)) {
                continue;
            }
            memset(&pkt, 0, sizeof(pkt));
            pkt.hdr.magic[0] = VIPLE_VR_LINK_MAGIC0;
            pkt.hdr.magic[1] = VIPLE_VR_LINK_MAGIC1;
            pkt.hdr.type = VIPLE_VR_LINK_T_PING;
            pkt.hdr.linkId = L->id;
            pkt.hdr.seq = LE32(++L->pingSeq);
            pkt.hdr.arg = LE32((uint32_t)PltGetMicroseconds());  // PONG 原樣帶回，用來算往返時間
            {
                const bool conf = isConfirmed(L, nowMs);
                const bool sb = conf && isVpnLink(L) && directUp;
                if (sb != L->standby) {
                    L->standby = sb;
                    Limelog("[VIPLE-VR-LINK] link %d '%s' %s\n", (int)L->id, L->ifName[0] ? L->ifName : "?",
                            sb ? "on standby: a direct link to the host is up, no video over the VPN"
                               : "back in use: no direct link to the host");
                }
                pkt.ping.flags = conf && !sb ? VIPLE_VR_LINK_PING_F_CONFIRMED : 0;
            }
            pkt.ping.rttMs10 = LE16(L->rttMs10);
            pkt.ping.rxPkts = LE32(L->rxPkts);
            pkt.ping.rxUsed = LE32(L->rxUsed);
            gapUs = L->gapMaxUsPing;
            L->gapMaxUsPing = 0;
            pkt.ping.maxGapMs = LE16((uint16_t)(gapUs / 1000 > 0xFFFF ? 0xFFFF : gapUs / 1000));
            pkt.ping.burstSeq = L->burstSeq;
            pkt.ping.burstMbps = LE16(L->burstMbps);
            // §ML-PAIR：退回逾時從這條連線第一次 ready 之後送出第一個 PING 起算，不是從開場送 HELLO 算。
            L->pairAtMs = vrmlp_pair_timer_on_ping(L->pairAtMs, L->ready, L->lastPongMs != 0, nowMs);
            // §ML-PAIR-RETRY：記下最後一次送舊位址 PING 的時刻，退回等待要從這裡算主機的靜默門檻。
            L->lastPingSentMs = nowMs;
            // 送不出去（網卡忙或斷線）就算了，下一輪再送
            PltLockMutex(&sockMutex);  // rebind 收尾會在另一個執行緒關舊 fd
            sendto(L->videoSock, (char*)&pkt, sizeof(pkt), 0, (struct sockaddr*)&L->serverV, sizeof(L->serverV));
            sendto(L->audioSock, (char*)&pkt.hdr, sizeof(pkt.hdr), 0, (struct sockaddr*)&L->serverA, sizeof(L->serverA));
            PltUnlockMutex(&sockMutex);
        }

        if (nowMs - lastStatsMs >= VRML_STATS_INTERVAL_MS) {
            logStats(nowMs);
            lastStatsMs = nowMs;
        }

        PltSleepMsInterruptible(&pingThread, VRML_PING_INTERVAL_MS);
    }
}

void vrmlStart(void) {
    if (linkCount == 0 || started) {
        return;
    }
    if (!trkMutexCreated) {
        if (PltCreateMutex(&trkMutex) != 0) {
            return;
        }
        trkMutexCreated = true;
    }
    PltLockMutex(&trkMutex);
    trkCrypto = PltCreateCryptoContext();
    PltUnlockMutex(&trkMutex);
    s2cCrypto = PltCreateCryptoContext();
    sendHello();
    {
        // §VR-MULTILINK-HOTADD：每條連線自己的 HELLO 重送計數從這一則開始算
        const uint64_t nowMs = PltGetMillis();
        int i;
        for (i = 0; i < linkCount; i++) {
            links[i].lastHelloMs = nowMs;
            links[i].helloTries = 1;
            links[i].pairAtMs = 0;  // §ML-PAIR：等這條連線 first ready 後送出第一個 PING 才開始計時
        }
    }
    if (PltCreateThread("VrLinkPing", PingThreadProc, NULL, &pingThread) != 0) {
        PltLockMutex(&trkMutex);
        PltDestroyCryptoContext(trkCrypto);
        trkCrypto = NULL;
        PltUnlockMutex(&trkMutex);
        if (s2cCrypto != NULL) {  // §REVIEW-1111（第二輪）
            PltDestroyCryptoContext(s2cCrypto);
            s2cCrypto = NULL;
        }
        return;
    }
    started = true;
}

void vrmlStop(void) {
    int i;

    if (started) {
        PltInterruptThread(&pingThread);
        PltJoinThread(&pingThread);
        // 追蹤執行緒這時可能還在送：拿到鎖之後才釋放加密 context，之後的 vrmlSendTracking 看到 linkCount==0 直接返回
        PltLockMutex(&trkMutex);
        started = false;
        if (trkCrypto != NULL) {
            PltDestroyCryptoContext(trkCrypto);
            trkCrypto = NULL;
        }
        PltUnlockMutex(&trkMutex);
    }
    for (i = 0; i < linkCount; i++) {
        // 接收執行緒已經結束：還沒換進 poll set 的 pending fd 也可以安全關掉
        hotaddClosePending(&links[i]);
        if (sockMutexCreated) {
            PltLockMutex(&sockMutex);
        }
        closeLinkSockets(&links[i]);
        if (sockMutexCreated) {
            PltUnlockMutex(&sockMutex);
        }
    }
    linkCount = 0;
    hubCaps = 0;
    // §REVIEW-1103（11-04 補）：sockMutex 在 vrmlPrepare 建立，原本從沒刪，debug 版結束時 activeMutexes 斷言中止
    if (sockMutexCreated) {
        PltDeleteMutex(&sockMutex);
        sockMutexCreated = false;
    }
    if (s2cCrypto != NULL) {
        // 影像接收執行緒已經結束（呼叫端保證），沒有人在用了
        PltDestroyCryptoContext(s2cCrypto);
        s2cCrypto = NULL;
    }
    free(stageBuf);
    stageBuf = NULL;
    stageSlotSize = 0;
    stageCount = 0;
    stageNext = 0;
}

void vrmlOnS2C(const unsigned char* tlv, int len) {
    int off = 0;
    // §REVIEW-1118：先把 linkCount 讀進區域變數再 acquire，之後才碰 slot。這支檔案其他讀取點都有屏障，這裡漏了；ARM 上可能看到 count 已增加、欄位還是舊的。
    const int nLinks = linkCount;

    if (nLinks == 0) {
        return;
    }
    VRML_ACQUIRE_FENCE();
    while (off + 2 <= len) {
        uint8_t type = tlv[off];
        uint8_t blen = tlv[off + 1];
        const unsigned char* body = tlv + off + 2;
        if (off + 2 + blen > len) {
            break;
        }
        if (type == VIPLE_VR_S2C_LINK_READY && blen >= 1) {
            int count = body[0];
            int i, k;
            for (i = 0; i < count && 1 + (i + 1) * (int)sizeof(VIPLE_VR_LINK_PORTS) <= blen; i++) {
                VIPLE_VR_LINK_PORTS p;
                memcpy(&p, body + 1 + i * sizeof(p), sizeof(p));
                for (k = 0; k < nLinks; k++) {
                    VRML_LINK* L = &links[k];
                    if (L->id != p.linkId) {
                        continue;
                    }
                    if (p.status == VIPLE_VR_LINK_READY_OK && p.serverVideoPort != 0 && p.serverAudioPort != 0) {
                        if (L->pending && L->pendingGen != 0) {
                            // §VR-MULTILINK-HOTADD：先只記下新埠，等兩條接收執行緒都換好 fd 才由 ping 執行緒接手
                            // §REVIEW-1118B：activateGen 從 0 變成這一代要跟 abort 的檢查在同一把鎖裡。
                            // 否則 abort 看過 0 之後這裡才寫上，接收執行緒會把即將被關掉的 fd 抄進 poll set。
                            // §REVIEW-1215 R091：不修——LINK_READY 沒有帶世代，重綁前那一則 HELLO 的回覆若在重綁之後才到，
                            // 會被當成這一代的。只有 server 對同一個連線編號在兩次 HELLO 之間換了埠才會記到舊埠；要確認得看
                            // server 端的埠是不是每條連線固定。要分辨新舊回覆得在 LINK_READY 加欄位，是 wire 變更
                            const uint64_t actMs = PltGetMillis();
                            uint32_t gen;
                            PltLockMutex(&pendMutex);
                            gen = L->pendingGen;
                            if (L->pending && gen != 0 && L->activateGen != gen) {
                                L->pendingServerV.sin_port = htons(LE16(p.serverVideoPort));
                                L->pendingServerA.sin_port = htons(LE16(p.serverAudioPort));
                                L->activateAtMs = actMs;
                                VRML_RELEASE_FENCE();
                                L->activateGen = gen;
                            }
                            PltUnlockMutex(&pendMutex);
                        }
                        else {
                            L->serverV.sin_port = htons(LE16(p.serverVideoPort));
                            L->serverA.sin_port = htons(LE16(p.serverAudioPort));
                            if (!L->ready) {
                                Limelog("[VIPLE-VR-LINK] link %d ready (server video:%u audio:%u)\n", (int)L->id,
                                        (unsigned)LE16(p.serverVideoPort), (unsigned)LE16(p.serverAudioPort));
                            }
                            L->ready = true;
                        }
                    }
                    else if (!L->ready) {
                        // §REVIEW-1118B：熱插拔跟一般拒絕都進這裡再重看。外面這次讀到的 pending／ready 可能已經過期。
                        noteLinkRefused(L, PltGetMillis());
                    }
                }
            }
            {
                // §VR-LINK-CTRL：陣列之後多一個 byte＝server 同意啟用的功能（舊 server 不附，used == blen）
                int used = 1 + count * (int)sizeof(VIPLE_VR_LINK_PORTS);
                // §REVIEW-1118：count 比這段放得下的多時，後面沒有 caps。不能把它當成 0，否則已經談好的連線層功能會被清掉且回不來。
                // used == blen 是舊 server 不附這個 byte（功能就是 0），維持原樣。count 是一個 byte，乘上 6 不會溢位。
                uint8_t caps = (used < blen) ? body[used] : 0;
                if (used > blen) {
                    caps = hubCaps;
                }
                // §FLAT-REPAIR：平面場次的 F_CTRL／F_REPAIR 只為補包而存在，要連同 F_REPAIR_FLAT 三個一起回才算數；
                // 少一個就整組不用（退回原本的行為：不等、不回報）。VR 場次不認這個位元
                if (flatSession()) {
                    const uint8_t need = VIPLE_VR_LINK_F_CTRL | VIPLE_VR_LINK_F_REPAIR | VIPLE_VR_LINK_F_REPAIR_FLAT;
                    if ((caps & need) != need) {
                        caps &= (uint8_t)~need;
                    }
                }
                else {
                    caps &= (uint8_t)~VIPLE_VR_LINK_F_REPAIR_FLAT;
                }
                // §VR-REPAIR-RTT：我們沒提的（設定或 --vr-repair-rtt off）、或補包本身沒成立的，server 就算回了也不用
                if (!(StreamConfig.vrFlags & VIPLE_VR_SF_REPAIR_RTT) || !(caps & VIPLE_VR_LINK_F_REPAIR)) {
                    caps &= (uint8_t)~VIPLE_VR_LINK_F_REPAIR_RTT;
                }
                // §VR-REPAIR-WAN：「只用在遠端路徑」是 RTT 規則的限制，RTT 規則沒成立就沒有意義
                if (!(caps & VIPLE_VR_LINK_F_REPAIR_RTT)) {
                    caps &= (uint8_t)~VIPLE_VR_LINK_F_REPAIR_FAR;
                }
                // §VR-GAME-MV：沒有 sink（不會用）或不是 VR 場次，就算 server 回了也不收
                if (mvSink == NULL || !(StreamConfig.vrFlags & VIPLE_VR_SF_ENABLED)) {
                    caps &= (uint8_t)~VIPLE_VR_LINK_F_GAME_MV;
                }
                if ((caps ^ hubCaps) & VIPLE_VR_LINK_F_GAME_MV) {
                    Limelog("[VIPLE-VR-MV-RX] game motion vectors: %s\n",
                            (caps & VIPLE_VR_LINK_F_GAME_MV) ? "on" : "off");
                }
                if (caps != hubCaps) {
                    Limelog("[VIPLE-VR-LINK] link features agreed by the server: ctrl=%s repair=%s repairRtt=%s\n",
                            (caps & VIPLE_VR_LINK_F_CTRL) ? "on" : "off", (caps & VIPLE_VR_LINK_F_REPAIR) ? "on" : "off",
                            !(caps & VIPLE_VR_LINK_F_REPAIR_RTT) ? "off" : ((caps & VIPLE_VR_LINK_F_REPAIR_FAR) ? "far paths only" : "on"));
                    if (flatSession()) {
                        Limelog("[VIPLE-FLAT-REPAIR] loss repair for this flat (2D) session: %s\n",
                                (caps & VIPLE_VR_LINK_F_REPAIR_FLAT) ? "on (missing packets are requested again before asking for an IDR frame)"
                                                                     : "off (the server did not agree)");
                    }
                }
                hubCaps = caps;
            }
        }
        else if (type == VIPLE_VR_S2C_LINK_ADDRS && blen >= 1) {
            // §VR-MULTILINK-HOTADD：server 目前可廣告位址的完整快照；直接覆蓋候選清單。是否真的拿來掃描由
            // ping 執行緒的 hubCaps & F_HOTADD 把關，所以這裡先照收（LINK_ADDRS 可能比 LINK_READY 先到）。
            int count = body[0];
            if (count <= VIPLE_VR_LINK_ADDR_MAX && 1 + count * 4 <= blen) {
                int k;
                for (k = 0; k < count; k++) {
                    memcpy(&serverAddrs[k], body + 1 + k * 4, 4);
                }
                VRML_RELEASE_FENCE();
                serverAddrCount = count;
                Limelog("[VIPLE-VR-LINK] hot-add: server advertised %d address(es)\n", count);
            }
        }
        off += 2 + blen;
    }
}

// ── 接收 ──────────────────────────────────────────────────────────

// §VR-MULTILINK-HOTADD：把新加入的連線 append 進 poll set。只由擁有這個 set 的執行緒呼叫。
static void appendRxSet(VRML_RXSET* set, bool video) {
    int i;
    if (set->count == 0) {
        return;
    }
    VRML_ACQUIRE_FENCE();
    for (i = set->count - 1; i < linkCount && set->count <= VIPLE_VR_LINK_MAX; i++) {
        set->socks[set->count] = video ? links[i].videoSock : links[i].audioSock;
        set->link[set->count] = (int8_t)i;
        set->readable[set->count] = false;
        set->dead[set->count] = false;
        set->deadAtMs[set->count] = 0;
        set->count++;
    }
}

static void initRxSet(VRML_RXSET* set, SOCKET legacy, bool video) {
    memset(set, 0, sizeof(*set));
    set->socks[0] = legacy;
    set->link[0] = -1;
    set->count = 1;
    // §RTP-PEER-GATE（§REVIEW-1224 S3-2）：影像有加密時解密就驗過了；聲音就算加密也沒有完整性檢查
    set->checkMediaSrc = !(video && (EncryptionFeaturesEnabled & SS_ENC_VIDEO)) && isLanOrLoopbackAddress(&RemoteAddr);
    appendRxSet(set, video);
    // 原本的 socket 也改成非阻塞（一次只等一個 socket 的 SO_RCVTIMEO 不適用了）
    setSocketNonBlocking(legacy, true);
}

// 重綁：把 pending fd 換進 set。只由擁有這個 set 的執行緒呼叫；換完才寫 ack，ping 執行緒看到兩邊 ack 才會關舊 fd。
static void replaceRxSet(VRML_RXSET* set, bool video) {
    int i;
    for (i = 0; i + 1 < set->count && i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        const uint32_t gen = L->activateGen;
        uint32_t genHeld;
        SOCKET sock;
        const uint8_t pubBit = video ? (uint8_t)VRML_PEND_PUB_VIDEO : (uint8_t)VRML_PEND_PUB_AUDIO;
        // §REVIEW-1118B：沒有要換的 fd 就停在這裡，不拿 pendMutex。這條路每輪收包都會走。
        if (gen == 0 || (video ? L->ackVideo : L->ackAudio) == gen) {
            continue;
        }
        PltLockMutex(&pendMutex);
        genHeld = L->activateGen;
        if (genHeld == 0 || (video ? L->ackVideo : L->ackAudio) == genHeld) {
            PltUnlockMutex(&pendMutex);
            continue;
        }
        sock = video ? L->pendingVideoSock : L->pendingAudioSock;
        // 鎖裡決定這次換檔算數：標上 pendPub 之後，abort 與晚到的 REFUSED 不得再關這個 fd。
        if (sock == INVALID_SOCKET || (L->pendPub & pubBit) != 0) {
            PltUnlockMutex(&pendMutex);
            continue;
        }
        set->socks[i + 1] = sock;
        set->readable[i + 1] = false;
        set->dead[i + 1] = false;
        set->deadAtMs[i + 1] = 0;
        L->pendPub = (uint8_t)(L->pendPub | pubBit);
        PltUnlockMutex(&pendMutex);
        if (video) {
            // §REVIEW-1118：這些欄位只由影像接收執行緒寫。在換上新 socket 的當下、公開 ack 之前清，新路徑才不會沿用舊的 PONG、
            // 速率與 lag 歷史；也不會讓 ping 執行緒事後把 runCount 寫成 0，finishRun 除到零。屏障在清完之後，ping 執行緒看到 ack 時這些值已經是 0。
            L->lastPongMs = 0;
            sgCtrlGoneReset(&L->ctrlGone);  // §CTRL-HOST-GONE
            L->rttMs10 = VIPLE_VR_LINK_RTT_UNKNOWN;
            vrrrRttReset(&L->rttWin);
            L->rttHave = false;
            L->lagValid = false;
            L->lagUs = 0;
            L->lagHistCount = 0;
            L->lagHistPos = 0;
            L->runCount = 0;
            L->runBytes = 0;
            L->winPkts = 0;
            L->lastRxUs = 0;
            L->burstMbps = 0;
        }
        VRML_RELEASE_FENCE();  // fd 與統計都換好之後才公開 ack；ping 執行緒看到兩個 ack 才會關舊 fd
        if (video) {
            L->ackVideo = genHeld;
        }
        else {
            L->ackAudio = genHeld;
        }
        Limelog("[VIPLE-VR-LINK] link %d: %s receive side switched to the new socket (gen %u)\n", (int)L->id,
                video ? "video" : "audio", (unsigned)genHeld);
    }
}

static void syncRxSet(VRML_RXSET* set, bool video) {
    appendRxSet(set, video);
    replaceRxSet(set, video);
}


static bool wouldBlock(int err) {
    return err == EWOULDBLOCK || err == EAGAIN || err == EINTR
#if defined(LC_WINDOWS)
           || err == WSA_IO_PENDING
#endif
        ;
}

// §VR-LINK-RX-RETRY (ultrareview #4)：其他錯誤只停收這麼久，之後重新加回 poll。
// 以前是整場永久停收：一次暫時性錯誤（ICMP TTL 逾時、介面短暫斷線）就讓這條
// 連線的 PONG 再也讀不到 → 永遠「未確認」、影像副本被忽略，備援整場消失。
#define VRML_DEAD_RETRY_MS 2000

static bool icmpNoise(int err) {
    // 之前送出的封包換來 ICMP port unreachable／TTL 逾時、過大的資料報、
    // 介面短暫斷線：都是暫時的，忽略，繼續收
#if defined(LC_WINDOWS)
    return err == WSAECONNRESET || err == WSAENETRESET || err == WSAEMSGSIZE ||
           err == WSAENETDOWN || err == WSAENETUNREACH || err == WSAEHOSTUNREACH;
#else
    return err == ECONNREFUSED || err == ENETDOWN || err == ENETUNREACH || err == EHOSTUNREACH;
#endif
}

// recvfrom，另外取核心的接收時戳（有的話）。src 可為 NULL；有的話寫入來源位址（PONG 要比對）。
static int recvWithTs(SOCKET s, char* buffer, int size, uint64_t* tsUs, struct sockaddr_in* src) {
    *tsUs = 0;
    if (src != NULL) {
        memset(src, 0, sizeof(*src));
    }
#if defined(__linux__) && defined(SO_TIMESTAMPNS)
    {
        struct msghdr msg;
        struct iovec iov;
        char ctrl[64];
        struct cmsghdr* cm;
        int n;

        memset(&msg, 0, sizeof(msg));
        iov.iov_base = buffer;
        iov.iov_len = (size_t)size;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrl;
        msg.msg_controllen = sizeof(ctrl);
        // §REVIEW-1118：把來源留著。多出來的只是核心填一個 sockaddr，沒有加鎖、配置或 log。
        msg.msg_name = src;
        msg.msg_namelen = src != NULL ? (SOCKADDR_LEN)sizeof(*src) : 0;
        n = (int)recvmsg(s, &msg, 0);
        if (n > 0) {
            for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_TIMESTAMPNS) {
                    struct timespec ts;
                    memcpy(&ts, CMSG_DATA(cm), sizeof(ts));
                    *tsUs = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
                }
            }
        }
        return n;
    }
#else
    {
        SOCKADDR_LEN srcLen = src != NULL ? (SOCKADDR_LEN)sizeof(*src) : 0;
        return (int)recvfrom(s, buffer, size, 0,
                             src != NULL ? (struct sockaddr*)src : NULL,
                             src != NULL ? &srcLen : NULL);
    }
#endif
}

// 收包出錯時的分類，recvRxSet 與批次收共用。回傳 true＝原本的 socket 出錯（和單一路徑時一樣要交給呼叫端處理）。
// UDP socket 上的錯誤讀一次就清掉，所以誰讀到誰就要處理，不能指望下一次再讀到
static bool rxSetOnError(VRML_RXSET* set, int i, int err) {
    if (wouldBlock(err)) {
        set->readable[i] = false;
        return false;
    }
    if (icmpNoise(err)) {
        return false;  // 留著 readable，下一輪再讀
    }
    if (set->link[i] < 0) {
        return true;
    }
    if (set->deadLogs < 20) {
        set->deadLogs++;
        Limelog("[VIPLE-VR-LINK] link %d socket error %d - pausing this link's receive side for %d ms\n",
                (int)links[set->link[i]].id, err, VRML_DEAD_RETRY_MS);
    }
    set->dead[i] = true;
    set->deadAtMs[i] = PltGetMillis();
    set->readable[i] = false;
    return false;
}

#if defined(__linux__) && defined(SO_TIMESTAMPNS)
#define VRML_HAVE_RECVMMSG 1
// §REVIEW-1118：批次收的每一包來源。只有影像執行緒會進來（音訊不走 recvmmsg），所以用檔案內的陣列，不在每幀配置。
static struct sockaddr_in batchSrc[VRML_MMSG_MAX];
// §PERF-1113：一次系統呼叫把 set 第 slot 個 socket 上已經到的資料報收進 base 起連續的幾格（每格 slotSize），不等待。
// 回傳收到幾個（0＝現在沒有，或出錯）；lens[i]／tsUs[i] 是第 i 個的長度與核心接收時戳（沒有時戳＝0），和 recvWithTs 相同。
// 收到的比要求的少＝這個 socket 空了，直接清掉 readable，省掉原本靠一次 EAGAIN 的 recvmsg 才知道的那個系統呼叫。
// EAGAIN 以外的錯誤這裡不處理也不清 readable：下一輪 recvRxSet 會再讀到同一個狀況，照它原本的規則處理（忽略、停收、回報）。
static int recvBatchWithTs(VRML_RXSET* set, int slot, char* base, int slotSize, int maxN, int* lens, uint64_t* tsUs) {
    struct mmsghdr msgs[VRML_MMSG_MAX];
    struct iovec iovs[VRML_MMSG_MAX];
    union {
        char buf[64];
        struct cmsghdr align;  // 讓每一格對齊到 cmsghdr 的要求
    } ctrl[VRML_MMSG_MAX];
    int i, n;

    if (maxN > VRML_MMSG_MAX) {
        maxN = VRML_MMSG_MAX;
    }
    if (maxN <= 0) {
        return 0;
    }
    memset(msgs, 0, sizeof(msgs[0]) * (size_t)maxN);
    for (i = 0; i < maxN; i++) {
        iovs[i].iov_base = base + (size_t)i * (size_t)slotSize;
        iovs[i].iov_len = (size_t)slotSize;
        msgs[i].msg_hdr.msg_iov = &iovs[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
        msgs[i].msg_hdr.msg_control = ctrl[i].buf;
        msgs[i].msg_hdr.msg_controllen = sizeof(ctrl[i].buf);
        memset(&batchSrc[i], 0, sizeof(batchSrc[i]));
        msgs[i].msg_hdr.msg_name = &batchSrc[i];
        msgs[i].msg_hdr.msg_namelen = (SOCKADDR_LEN)sizeof(batchSrc[i]);
    }
    n = (int)recvmmsg(set->socks[slot], msgs, (unsigned int)maxN, MSG_DONTWAIT, NULL);
    if (n <= 0) {
        if (n < 0) {
            // 複核（11-13）：錯誤要在這裡分類處理（讀一次就清掉了）；原本的 socket 出錯就記下來，下一次 recvRxSet 回報
            const int err = LastSocketError();
            if (rxSetOnError(set, slot, err)) {
                set->legacyErr = err;
            }
        }
        return 0;
    }
    for (i = 0; i < n; i++) {
        struct cmsghdr* cm;

        lens[i] = (int)msgs[i].msg_len;
        tsUs[i] = 0;
        for (cm = CMSG_FIRSTHDR(&msgs[i].msg_hdr); cm != NULL; cm = CMSG_NXTHDR(&msgs[i].msg_hdr, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_TIMESTAMPNS) {
                struct timespec ts;
                memcpy(&ts, CMSG_DATA(cm), sizeof(ts));
                tsUs[i] = (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
            }
        }
    }
    if (n < maxN) {
        set->readable[slot] = false;
    }
    set->sincePoll += n;
    return n;
}
#endif

// §PERF-1113：timeoutUs 是微秒（0＝不等）。Linux 用 ppoll 照微秒等；其他平台照舊進位到毫秒走 pollSockets。
static int pollRxSet(VRML_RXSET* set, int timeoutUs) {
    struct pollfd pfds[VIPLE_VR_LINK_MAX + 1];
    int map[VIPLE_VR_LINK_MAX + 1];
    int n = 0;
    int i, err;

    for (i = 0; i < set->count; i++) {
        if (set->dead[i]) {
            if (PltGetMillis() - set->deadAtMs[i] < VRML_DEAD_RETRY_MS) {
                continue;
            }
            set->dead[i] = false;  // §VR-LINK-RX-RETRY：再試一次
        }
        pfds[n].fd = set->socks[i];
        pfds[n].events = POLLIN;
        pfds[n].revents = 0;
        map[n] = i;
        n++;
    }
#if defined(__linux__)
    if (timeoutUs > 0) {
        // 多等 20 us：ppoll 用 CLOCK_MONOTONIC 計時，佇列的期限用 PltGetMicroseconds（CLOCK_MONOTONIC_RAW）算，
        // 兩個時鐘的速率差一點點；剛好提早幾微秒醒來的話，呼叫端會發現期限還沒到、再多繞一圈
        const int us = timeoutUs + 20;
        struct timespec ts;
        ts.tv_sec = us / 1000000;
        ts.tv_nsec = (long)(us % 1000000) * 1000L;
        err = ppoll(pfds, (nfds_t)n, &ts, NULL);
    }
    else {
        err = pollSockets(pfds, n, 0);
    }
#else
    err = pollSockets(pfds, n, timeoutUs > 0 ? (timeoutUs + 999) / 1000 : 0);
#endif
    if (err <= 0) {
        return err;
    }
    for (i = 0; i < n; i++) {
        if (pfds[i].revents != 0) {
            set->readable[map[i]] = true;
        }
    }
    return err;
}

// 回傳 > 0＝資料長度（*slot 是 set 裡的位置）、0＝逾時（wait=false 時是「現在沒有資料」）、< 0＝原本的 socket 出錯
static int recvRxSet(VRML_RXSET* set, char* buffer, int size, int* slot, bool wait) {
    bool polledNoWait = false;

    if (set->legacyErr != 0) {
        // 上一次批次收時原本的 socket 出的錯
        const int e = set->legacyErr;
        set->legacyErr = 0;
        SetLastSocketError(e);
        return -1;
    }

    for (;;) {
        int n, err;
        bool any = false;

        if (set->sincePoll >= VRML_REPOLL_EVERY) {
            set->sincePoll = 0;
            pollRxSet(set, 0);
        }

        for (n = 0; n < set->count; n++) {
            int i = (set->next + n) % set->count;
            if (!set->readable[i] || set->dead[i]) {
                continue;
            }
            any = true;
            err = recvWithTs(set->socks[i], buffer, size, &set->lastTsUs, &set->lastSrc);
            if (err > 0) {
                set->lastSrcOk = set->lastSrc.sin_family == AF_INET;
                set->next = (i + 1) % set->count;  // 輪流，兩條連線同時有資料時不偏袒任何一條
                set->sincePoll++;
                *slot = i;
                return err;
            }
            if (err == 0) {
                continue;  // 空資料報：當沒收到
            }
            err = LastSocketError();
            if (rxSetOnError(set, i, err)) {
                SetLastSocketError(err);
                return -1;  // 原本的 socket 出錯：和單一路徑時一樣交給呼叫端處理
            }
        }
        if (any) {
            continue;
        }

        set->sincePoll = 0;
        if (!wait) {
            // 不等：再看一次有沒有剛到的，沒有就返回
            if (polledNoWait || pollRxSet(set, 0) <= 0) {
                return 0;
            }
            polledNoWait = true;
            continue;
        }
        err = pollRxSet(set, set == &videoSet ? videoPollUs : UDP_RECV_POLL_TIMEOUT_MS * 1000);
        if (err < 0) {
            if (wouldBlock(LastSocketError())) {
                continue;
            }
            return err;
        }
        if (err == 0) {
            return 0;
        }
    }
}

// T_S2C 的去重視窗（64 則）：同一則訊息在每條連線各來一份，seq 相同；也擋重放
static bool s2cFresh(uint32_t seq) {
    int32_t d;
    if (!s2cAny) {
        return true;
    }
    d = (int32_t)(seq - s2cTop);
    if (d > 0) {
        return true;
    }
    if (d <= -64) {
        return false;
    }
    return (s2cMask & (1ull << (-d))) == 0;
}

static void s2cMark(uint32_t seq) {
    int32_t d;
    if (!s2cAny) {
        s2cAny = true;
        s2cTop = seq;
        s2cMask = 1;
        return;
    }
    d = (int32_t)(seq - s2cTop);
    if (d > 0) {
        s2cMask = d >= 64 ? 0 : (s2cMask << d);
        s2cMask |= 1;
        s2cTop = seq;
    }
    else if (d > -64) {
        s2cMask |= 1ull << (-d);
    }
}

// ── §VR-GAME-MV：T_MV 分片的驗證與組包（只在影像接收執行緒）──────────────
// 資料報＝VIPLE_VR_LINK_HDR(12)＋GCM tag(16)＋密文(16 B CHUNK_HDR＋chunkLen)。IV 尾端是 'H','M'（與 T_S2C 的 'H','L' 分開），
// 金鑰同 T_S2C。只有 GCM 驗證通過才算是 MV；驗證失敗或形狀不對一律回 false，呼叫端照原本的影像路徑處理。

// 這一幀是不是已經交付過（多連線的每一塊都會重複送到；湊齊之後又來的那一份要當重複丟掉）
static bool mvAlreadyDelivered(uint32_t frame) {
    int32_t d;
    if (!mvHaveDelivered) {
        return false;
    }
    d = (int32_t)(mvLastDelivered - frame);
    return d >= 0 && d < VRML_MV_STALE_FRAMES && (mvDeliveredMask & (1ull << d)) != 0;
}

static void mvMarkDelivered(uint32_t frame) {
    int32_t d;
    if (!mvHaveDelivered) {
        mvHaveDelivered = true;
        mvLastDelivered = frame;
        mvDeliveredMask = 1;
        return;
    }
    d = (int32_t)(frame - mvLastDelivered);
    if (d > 0) {
        // 只留 VRML_MV_STALE_FRAMES 位（挪出去的直接視為太舊）
        mvDeliveredMask = d >= VRML_MV_STALE_FRAMES ? 0 : ((mvDeliveredMask << d) & ((1ull << VRML_MV_STALE_FRAMES) - 1ull));
        mvDeliveredMask |= 1;
        mvLastDelivered = frame;
    }
    else if (d > -VRML_MV_STALE_FRAMES) {
        mvDeliveredMask |= 1ull << (-d);
    }
}

// 交付了新的一幀之後，把比它舊 VRML_MV_STALE_FRAMES 幀以上的半成品掃掉（計入 dropped）
static void mvDropStale(void) {
    int i;
    for (i = 0; i < VRML_MV_SLOTS; i++) {
        if (mvSlots[i].used && (int32_t)(mvLastDelivered - mvSlots[i].frame) >= VRML_MV_STALE_FRAMES) {
            mvSlots[i].used = false;
            mvDropped++;
        }
    }
}

static VRML_MV_SLOT* mvSlotFind(uint32_t frame) {
    int i;
    for (i = 0; i < VRML_MV_SLOTS; i++) {
        if (mvSlots[i].used && mvSlots[i].frame == frame) {
            return &mvSlots[i];
        }
    }
    return NULL;
}

// 取一個空格來組新的幀；四格都在組時丟掉最舊的半成品（計入 dropped）
static VRML_MV_SLOT* mvSlotTake(uint32_t frame) {
    VRML_MV_SLOT* pick = NULL;
    int i;
    for (i = 0; i < VRML_MV_SLOTS; i++) {
        if (!mvSlots[i].used) {
            pick = &mvSlots[i];
            break;
        }
        if (pick == NULL || (int32_t)(mvSlots[i].frame - pick->frame) < 0) {
            pick = &mvSlots[i];
        }
    }
    if (pick->used) {
        mvDropped++;
    }
    pick->used = true;
    pick->frame = frame;
    pick->totalLen = 0;
    pick->step = 0;
    pick->chunkTotal = 0;
    pick->mask = 0;
    return pick;
}

// 回傳 true＝這是一則（GCM 驗證通過的）T_MV，呼叫端不要把它當影像；false＝不是 MV，照原本的路徑處理。
static bool mvHandle(const VRML_LINK* L, const char* buffer, int len) {
    VIPLE_VR_LINK_HDR hdr;
    VIPLE_VR_MV_CHUNK_HDR ch;
    unsigned char plain[sizeof(VIPLE_VR_MV_CHUNK_HDR) + VIPLE_VR_MV_CHUNK_MAX];
    unsigned char iv[12];
    uint32_t seq;
    int cipherLen;
    int plainLen = 0;
    VRML_MV_SLOT* s;
    uint64_t bit;
    uint64_t full;
    // 收尾時 app 可能把 sink 拿掉：整支函式只認進來那一刻的值，交付時不會讀到 NULL
    const LiVrGameMvSink sink = mvSink;
    void* const sinkCtx = mvSinkCtx;

    if (!(hubCaps & VIPLE_VR_LINK_F_GAME_MV) || s2cCrypto == NULL) {
        return false;
    }
    if (len < (int)sizeof(hdr) + 16 + (int)sizeof(ch) || len > VIPLE_VR_MV_DGRAM_MAX) {
        return false;  // 這種長度不可能是 MV；不碰，照原本的路徑（絕不因為辨識而丟掉影像封包）
    }
    memcpy(&hdr, buffer, sizeof(hdr));
    // §REVIEW-1215 R091：不修——magic、類型、連線編號不在 GCM 的 AAD 裡，路徑上能改封包的人改掉這 4 B，分片就會被
    // 當成影像排進暫存（亂數幀號污染到達統計，沒有記憶體問題；他直接丟包也做得到一樣的事）。把表頭納入 AAD、或
    // 表頭不符也試著解密，都是改 wire 的驗證規則，已發佈的 server 送的分片會解不開
    if (hdr.magic[0] != VIPLE_VR_LINK_MAGIC0 || hdr.magic[1] != VIPLE_VR_LINK_MAGIC1 ||
            hdr.type != VIPLE_VR_LINK_T_MV || hdr.linkId != L->id) {
        return false;
    }
    cipherLen = len - (int)sizeof(hdr) - 16;
    if (cipherLen > (int)sizeof(plain)) {
        return false;
    }
    seq = LE32(hdr.seq);
    memset(iv, 0, sizeof(iv));
    iv[0] = (unsigned char)(seq);
    iv[1] = (unsigned char)(seq >> 8);
    iv[2] = (unsigned char)(seq >> 16);
    iv[3] = (unsigned char)(seq >> 24);
    iv[10] = (unsigned char)'H';
    iv[11] = (unsigned char)'M';  // Host Motion-vector（與 T_S2C 的 'H','L' 分開）
    if (!PltDecryptMessage(s2cCrypto, ALGORITHM_AES_GCM, 0,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, sizeof(iv),
                           (unsigned char*)buffer + sizeof(hdr), 16,
                           (unsigned char*)buffer + sizeof(hdr) + 16, cipherLen,
                           plain, &plainLen)) {
        mvRxBad++;
        // §VR-MV-TRUNC（2026-12-05）：表頭對得上（magic、類型、連線編號共 4 B）但驗證失敗＝幾乎一定是切斷的向量封包。未加密的
        // 影像封包第一個位元組是 0x80／0x90，不可能長這樣；加密的影像封包是計數器，約四十億包才會撞一次（FEC 補得回來）。
        // 交給影像路徑會被當成亂數幀號，後果遠比少一包嚴重
        // §REVIEW-1215 R082：不修——這和 VipleVr.h「相容性與分流安全」寫的「驗證失敗一律退回影像路徑」不一致，是
        // §VR-MV-TRUNC 實測後刻意的取捨（退回去整場會被 LOSS／IDR 打爛）。要改的是 VipleVr.h 的說明文字；那個檔
        // 和 server 那份逐位元組相同，要三處一起改
        return true;
    }

    // 到這裡已經通過 GCM：確定是 server 送的 T_MV，之後的檢查不通過就只能丟掉這一塊，不再交給影像路徑
    if (sink == NULL) {
        return true;  // 收尾時 app 先拿掉 sink，server 還在送：丟掉就好。交給影像路徑會被當成亂數幀號的封包，多送一次丟幀回報
    }
    if (plainLen < (int)sizeof(ch)) {
        mvRxBad++;
        return true;
    }
    memcpy(&ch, plain, sizeof(ch));
    if (ch.chunkTotal == 0 || ch.chunkTotal > VIPLE_VR_MV_MAX_CHUNKS || ch.chunkIdx >= ch.chunkTotal ||
            ch.totalLen == 0 || ch.totalLen > (uint32_t)VRML_MV_BUF_MAX ||
            ch.chunkLen == 0 || ch.chunkLen > VIPLE_VR_MV_CHUNK_MAX ||
            (uint32_t)ch.chunkIdx * VIPLE_VR_MV_CHUNK_MAX + ch.chunkLen > ch.totalLen ||
            plainLen != (int)sizeof(ch) + (int)ch.chunkLen) {
        mvRxBad++;
        return true;
    }

    if (mvAlreadyDelivered(ch.videoFrameIndex)) {
        mvRxDup++;  // 另一條連線較晚送到、或湊齊後才到的那一份
        return true;
    }
    // 比最新已交付的幀舊太多：不必再組（半成品也會在下面被掃掉）
    if (mvHaveDelivered && (int32_t)(mvLastDelivered - ch.videoFrameIndex) >= VRML_MV_STALE_FRAMES) {
        return true;
    }

    s = mvSlotFind(ch.videoFrameIndex);
    if (s == NULL) {
        s = mvSlotTake(ch.videoFrameIndex);
        s->chunkTotal = ch.chunkTotal;
        s->totalLen = ch.totalLen;
        s->step = ch.frameStep;
        s->gainQ10 = ch.gainQ10;
    }
    else if (s->chunkTotal != ch.chunkTotal || s->totalLen != ch.totalLen || s->step != ch.frameStep) {
        // 同一幀的兩塊描述不同：整幀不可信，丟掉（之後的塊會重新開一格）
        s->used = false;
        mvDropped++;
        mvRxBad++;
        return true;
    }

    bit = 1ull << ch.chunkIdx;
    if (s->mask & bit) {
        mvRxDup++;
        return true;
    }
    memcpy(s->data + (size_t)ch.chunkIdx * VIPLE_VR_MV_CHUNK_MAX, plain + sizeof(ch), ch.chunkLen);
    s->mask |= bit;
    mvRxChunks++;

    full = s->chunkTotal >= 64 ? ~0ull : ((1ull << s->chunkTotal) - 1ull);
    if ((s->mask & full) == full) {
        const uint32_t frame = s->frame;
        const uint8_t step = s->step;
        const uint16_t gainQ10 = s->gainQ10;
        const uint32_t total = s->totalLen;
        uint8_t* data = s->data;

        s->used = false;  // 先讓出格子，sink 裡若剛好又有封包進來也不會撞到同一格
        mvMarkDelivered(frame);
        mvDropStale();
        mvFrames++;
        sink(frame, step, gainQ10, data, total, sinkCtx);  // 在接收執行緒呼叫：sink 要快，app 自己丟到別的執行緒
    }
    return true;
}

// §VR-LINK-CTRL：server 經連線送來的 0x5508 TLV（加密；每條連線各一份）
static void onLinkS2C(const VIPLE_VR_LINK_HDR* hdr, const char* buffer, int len) {
    unsigned char plain[VIPLE_VR_LINK_CTRL_MAX_LEN];
    unsigned char iv[12];
    uint32_t seq = LE32(hdr->seq);
    int cipherLen = len - (int)sizeof(*hdr) - 16;
    int plainLen = 0;

    // 至少要有 ptype（2）＋一個 TLV 標頭（2）；沒協商這個功能就不收
    if (cipherLen < 4 || cipherLen > (int)sizeof(plain) || s2cCrypto == NULL || !(hubCaps & VIPLE_VR_LINK_F_CTRL)) {
        s2cBad++;
        return;
    }
    if (!s2cFresh(seq)) {
        s2cDup++;  // 另一條連線已經送到
        return;
    }
    memset(iv, 0, sizeof(iv));
    iv[0] = (unsigned char)(seq);
    iv[1] = (unsigned char)(seq >> 8);
    iv[2] = (unsigned char)(seq >> 16);
    iv[3] = (unsigned char)(seq >> 24);
    iv[10] = (unsigned char)'H';
    iv[11] = (unsigned char)'L';
    if (!PltDecryptMessage(s2cCrypto, ALGORITHM_AES_GCM, 0,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, sizeof(iv),
                           (unsigned char*)buffer + sizeof(*hdr), 16,
                           (unsigned char*)buffer + sizeof(*hdr) + 16, cipherLen,
                           plain, &plainLen) || plainLen < 4) {
        s2cBad++;
        return;
    }
    s2cMark(seq);  // 驗證通過才記（解密前不動任何狀態）
    if ((uint16_t)(plain[0] | (plain[1] << 8)) != VIPLE_VR_PTYPE_S2C) {
        return;
    }
    s2cRx++;
    {
        // §VR-LINK-REPAIR：REPAIR_GONE 留給影像佇列（同一條執行緒，回到 VideoStream 之後由 vrmlTakeGone 取走）
        int off = 2;
        while (off + 2 <= plainLen) {
            uint8_t type = plain[off];
            uint8_t blen = plain[off + 1];
            if (off + 2 + blen > plainLen) {
                break;
            }
            if (type == VIPLE_VR_S2C_REPAIR_GONE && blen >= sizeof(VIPLE_VR_TLV_REPAIR_GONE)) {
                VIPLE_VR_TLV_REPAIR_GONE g;
                memcpy(&g, &plain[off + 2], sizeof(g));
                if (goneCount == VRML_GONE_RING) {
                    goneHead = (goneHead + 1) % VRML_GONE_RING;
                    goneCount--;
                }
                {
                    const int idx = (goneHead + goneCount) % VRML_GONE_RING;
                    goneFrameRing[idx] = g.frame;
                    goneBlockRing[idx] = g.block;
                    goneCount++;
                }
                gonePending = true;
            }
            off += 2 + blen;
        }
    }
    vrLinkS2C(plain + 2, plainLen - 2);
}

// set 剛收到的那一包是不是這條連線已知的 host 送的（重綁中新位址在 pendingServerV，commit 才寫回 serverV）。
// L＝NULL 是原本的 socket。拿不到來源時當成是，避免平台差異把真的封包丟掉。不加鎖、不記 log。
static bool lastFromHost(const VRML_RXSET* set, const VRML_LINK* L) {
    uint32_t src;

    if (!set->lastSrcOk) {
        return true;
    }
    src = set->lastSrc.sin_addr.s_addr;
    if (L == NULL) {
        if (RemoteAddr.ss_family != AF_INET || src == ((const struct sockaddr_in*)&RemoteAddr)->sin_addr.s_addr) {
            return true;
        }
    }
    else if (src == L->serverV.sin_addr.s_addr) {
        return true;
    }
    else if (L->pending) {
        VRML_ACQUIRE_FENCE();
        if (src == L->pendingServerV.sin_addr.s_addr) {
            return true;
        }
    }
    // host 有多張網卡在同一個網段時，回程封包的來源位址由 host 的路由決定，不一定是我們送去的那一個：
    // 只要是 host 自己報過的位址就算數（只認 serverV 會把真的 PONG 丟掉，整條連線被判成斷線）。
    {
        const int n = serverAddrCount;
        int k;
        // §REVIEW-1119：和 hotaddScan 一樣，讀完 count 再 acquire，才看得到 vrmlOnS2C 在 release 之前寫好的位址。
        VRML_ACQUIRE_FENCE();
        for (k = 0; k < n && k < VIPLE_VR_LINK_ADDR_MAX; k++) {
            if (serverAddrs[k] == src) {
                return true;
            }
        }
    }
    return false;
}

// §REVIEW-1118：PONG 是明文。來源不符就丟掉，區網上別人不能把斷掉的連線釘成還活著。
static bool pongFromHost(const VRML_LINK* L) {
    return lastFromHost(&videoSet, L);
}

// §RTP-PEER-GATE（§REVIEW-1224 S3-2）：set 第 slot 個 socket 剛收到的影音封包要不要。只由擁有這個 set 的執行緒呼叫。
static bool mediaFromHost(VRML_RXSET* set, int slot) {
    SG_PEER_GATE* g = &set->gate[slot];

    if (!set->checkMediaSrc) {
        return true;
    }
    if (lastFromHost(set, set->link[slot] < 0 ? NULL : &links[set->link[slot]])) {
        sgPeerGateKnown(g);
        return true;
    }
    if (sgPeerGateUnknown(g, PltGetMicroseconds())) {
        return true;
    }
    if ((g->dropped & (g->dropped - 1)) == 0) {
        Limelog("[VIPLE-RTP-GUARD] ignored %u %s packet(s) that did not come from the host (link %d)\n",
                (unsigned int)g->dropped, set == &videoSet ? "video" : "audio", (int)set->link[slot]);
    }
    return false;
}

// 影像接收執行緒：一個（來源已驗證的）PONG 的 CTRL_GONE 旗標
static void ctrlGoneOnPong(VRML_LINK* L, const VIPLE_VR_LINK_HDR* hdr, const char* buffer, int len, uint32_t rttUs, uint64_t nowMs) {
    const uint32_t gen = ctrlGoneGen;
    bool flagged = false;
    bool before;
    VRML_ACQUIRE_FENCE();
    if (L->ctrlGoneGen != gen) {
        sgCtrlGoneReset(&L->ctrlGone);
        L->ctrlGoneGen = gen;
        L->ctrlGoneLogged = false;
    }
    // 舊 host 的 PONG 只有 12 B 標頭：沒有本體＝沒有旗標
    if (len >= (int)(sizeof(*hdr) + sizeof(VIPLE_VR_LINK_PONG))) {
        VIPLE_VR_LINK_PONG body;
        memcpy(&body, buffer + sizeof(*hdr), sizeof(body));
        flagged = (body.flags & VIPLE_VR_LINK_PONG_F_CTRL_GONE) != 0;
    }
    {
        const uint64_t epochMs = ctrlGoneEpochMs;
        before = epochMs != 0 && nowMs >= epochMs && nowMs - epochMs < VRML_CTRL_GONE_EPOCH_MS &&
                 !sgUs32AtOrAfter(LE32(hdr->arg), ctrlGoneEpochUs);
    }
    sgCtrlGoneOnPong(&L->ctrlGone, flagged, rttUs, before, nowMs);
    if (flagged && !before && !L->ctrlGoneLogged) {
        L->ctrlGoneLogged = true;
        Limelog("[VIPLE-CTRL-GONE] link %d: host says the control connection is gone on its side (PONG rtt %.1f ms)\n",
                (int)L->id, rttUs / 1000.0);
    }
}

static void onVideoCtrl(VRML_LINK* L, const char* buffer, int len) {
    VIPLE_VR_LINK_HDR hdr;

    if (len < (int)sizeof(hdr)) {
        return;
    }
    memcpy(&hdr, buffer, sizeof(hdr));
    if (hdr.magic[0] != VIPLE_VR_LINK_MAGIC0 || hdr.magic[1] != VIPLE_VR_LINK_MAGIC1 || hdr.linkId != L->id) {
        return;
    }
    if (hdr.type == VIPLE_VR_LINK_T_PONG) {
        uint32_t rttUs;
        if (!pongFromHost(L)) {
            return;
        }
        L->fallbackServerBe = vrmlp_fallback_kept(L->fallbackServerBe, true, false, false);
        rttUs = (uint32_t)PltGetMicroseconds() - LE32(hdr.arg);
        const uint64_t nowMs = PltGetMillis();
        if (rttUs < 2000000) {
            const uint16_t ms10 = (uint16_t)(rttUs / 100 >= VIPLE_VR_LINK_RTT_UNKNOWN ? VIPLE_VR_LINK_RTT_UNKNOWN - 1 : rttUs / 100);
            L->rttMs10 = ms10;
            // §VR-REPAIR-RTT：留最近幾筆。這條連線剛斷過（超過 VRML_CONFIRM_TIMEOUT_MS 沒有 PONG）就重來——斷線前的樣本
            // 說的是另一段時間的路徑
            if (L->lastPongMs != 0 && nowMs - L->lastPongMs > VRML_CONFIRM_TIMEOUT_MS) {
                vrrrRttReset(&L->rttWin);
            }
            vrrrRttAdd(&L->rttWin, ms10);
            L->rttHave = vrrrRttStats(&L->rttWin, &L->rttStats);
            L->rttWinLoMs10 = (uint16_t)(L->rttStats.loUs / 100);
            L->rttWinMidMs10 = (uint16_t)(L->rttStats.midUs / 100);
            L->rttWinHiMs10 = (uint16_t)(L->rttStats.hiUs / 100);
            L->rttSampleCount++;
            L->rttSampleSumMs10 += ms10;
            if (ms10 < L->rttMinMs10Stats) {
                L->rttMinMs10Stats = ms10;
            }
            if (ms10 > L->rttMaxMs10Stats) {
                L->rttMaxMs10Stats = ms10;
            }
        }
        if (L->lastPongMs == 0) {
            Limelog("[VIPLE-VR-LINK] link %d confirmed (first PONG, rtt %.1f ms)\n", (int)L->id, rttUs / 1000.0);
        }
        // §REVIEW-1215 R091：不修——往返超過 2 秒的舊 PONG 不進 RTT 統計，卻照樣刷新存活時間（host 已停、路上排著的
        // 舊 PONG 陸續到達時，控制連線重連與場次結束會被延後到佇列排空）。把這一行移進上面的門檻會改存活判定的
        // 時序：外地高延遲、上行塞住的連線 PONG 本來就晚到，可能被判成斷線而反覆重連；要在外地連線上實測才能定門檻
        L->lastPongMs = nowMs;
        ctrlGoneOnPong(L, &hdr, buffer, len, rttUs, nowMs);  // §CTRL-HOST-GONE
    }
    else if (hdr.type == VIPLE_VR_LINK_T_S2C) {
        onLinkS2C(&hdr, buffer, len);
    }
    else if (hdr.type == VIPLE_VR_LINK_T_MV) {
        // §VR-GAME-MV：一幀的最後一塊可能短於 64 B（不足 CHUNK_MAX 的尾巴），走的是短封包這條路。magic／type／linkId
        // 已經對上；驗證或形狀不對就照舊丟掉（短封包原本就不是影像，不會因此少收任何影像封包）
        mvHandle(L, buffer, len);
    }
}

// 一幀在這條連線結束了（下一幀的封包到了，或超過 VRML_RUN_IDLE_US 沒有下一個）：夠多就算出到達速率
static void finishRun(VRML_LINK* L) {
    // 核心時戳是牆上時鐘：被校時往回撥的那一幀不算
    if (L->runCount >= VRML_RUN_MIN_PKTS && L->runLastTsUs >= L->runStartTsUs) {
        uint64_t durUs = L->runLastTsUs - L->runStartTsUs;
        if (durUs >= VRML_RUN_MIN_DUR_US) {
            // 第一個封包的長度不算（量的是「之後這些位元組花了多久到」）
            uint64_t bits = (uint64_t)(L->runBytes - L->runBytes / L->runCount) * 8;
            uint64_t mbps = bits / durUs;
            L->burstMbps = (uint16_t)(mbps > 65534 ? 65534 : (mbps == 0 ? 1 : mbps));
        }
        else {
            // 整幀（至少 32 個封包）同一瞬間交上來＝一個聚合框就送完：鏈路夠快，但量不出數字。
            // 一定要回報：不回報的話 server 等不到新的量測，這條連線會一直停在探測
            L->burstMbps = 65535;
        }
        L->burstSeq++;
    }
    L->runCount = 0;
    L->runBytes = 0;
}

static void finishIdleRuns(void) {
    uint64_t nowUs = PltGetMicroseconds();
    int i;
    for (i = 0; i < linkCount; i++) {
        if (links[i].runCount > 0 && nowUs - links[i].runLastUs > VRML_RUN_IDLE_US) {
            finishRun(&links[i]);
        }
    }
}

// 統計視窗結束：收到的影像封包數達到最多那條的四分之一，才算「在送影像」（探測中的連線每秒一幀，遠低於這個比例）
static void rollCarryWindow(uint64_t nowUs) {
    uint32_t most = 0;
    uint8_t mask = 0;
    int carrying = 0;
    int i;
    for (i = 0; i < linkCount; i++) {
        if (links[i].winPkts > most) {
            most = links[i].winPkts;
        }
    }
    for (i = 0; i < linkCount; i++) {
        if (links[i].winPkts != 0 && links[i].winPkts * 4 >= most) {
            carrying++;
            mask |= (uint8_t)(1u << i);
        }
        links[i].winPkts = 0;
    }
    if (carrying >= 2) {
        carryKeep = VRML_CARRY_KEEP_WINDOWS;
        carryMask = mask;
    }
    else if (carryKeep > 0 && --carryKeep > 0) {
        carrying = 2;  // 遲滯：一條連線短暫停頓不算「只剩一條」（carryMask 留著上一次的）
    }
    else {
        carryMask = mask;
    }
    carryLinks = carrying;
    carryWinStartUs = nowUs;
}

int vrmlVideoCarrying(void) {
    return carryLinks;
}

// §VR-LINK-GRACE：有沒有任何一條連線「已確認」（最近 VRML_CONFIRM_TIMEOUT_MS 內收過 PONG）
int vrmlAnyAlive(void) {
    const uint64_t nowMs = PltGetMillis();
    // §REVIEW-1119：先讀 linkCount 再 acquire。addLink 是 release 之後才加條數，ARM 上不然會看到新條數、欄位還是上一場的。
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        if (isConfirmed(&links[i], nowMs)) {
            return 1;
        }
    }
    return 0;
}

// §VR-LINK-REHOME
int vrmlOtherAliveServer(const struct sockaddr_storage* exclude, struct sockaddr_storage* out) {
    const uint64_t nowMs = PltGetMillis();
    if (exclude == NULL || out == NULL || exclude->ss_family != AF_INET) {
        return 0;
    }
    const struct sockaddr_in* ex = (const struct sockaddr_in*)exclude;
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    // §VR-LINK-STANDBY：先找不走 VPN 的（區網直連、轉接器）；VPN 隧道多半跟著同一張網卡，那張斷了它也斷
    for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < nLinks; i++) {
        if (!isConfirmed(&links[i], nowMs) || links[i].serverV.sin_addr.s_addr == ex->sin_addr.s_addr ||
                isVpnLink(&links[i]) != (pass == 1)) {
            continue;
        }
        // §REVIEW-1119：看過 ready 之後才複製重綁後的位址（寫端在公開 ready 前有 release）。
        VRML_ACQUIRE_FENCE();
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr = links[i].serverV.sin_addr;
        memset(out, 0, sizeof(*out));
        memcpy(out, &a, sizeof(a));
        return 1;
    }
    return 0;
}

int vrmlLinkQuietMsByLocal(const struct sockaddr_storage* local) {
    const uint64_t nowMs = PltGetMillis();
    if (local == NULL || local->ss_family != AF_INET) {
        return -1;
    }
    const struct sockaddr_in* a = (const struct sockaddr_in*)local;
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        uint64_t t;
        if (!links[i].ready || links[i].ifGone) {
            continue;
        }
        VRML_ACQUIRE_FENCE();
        if (links[i].local.sin_addr.s_addr != a->sin_addr.s_addr) {
            continue;
        }
        t = links[i].lastPongMs;
        if (t == 0) {
            return 60000;  // 這條連線從來沒通過
        }
        return t >= nowMs ? 0 : (nowMs - t > 60000 ? 60000 : (int)(nowMs - t));
    }
    return -1;
}

// §CTRL-LINKS-STALE／§CTRL-STALE-ENET（2026-12-06）：所有連線裡最近一次 PONG 距今多久（毫秒，封頂 60000）。
// 沒有任何一條收過 PONG（或沒有連線）回 -1。
int vrmlLinksQuietMs(void) {
    const uint64_t nowMs = PltGetMillis();
    const int nLinks = linkCount;
    int best = -1;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        uint64_t t;
        int q;
        if (!links[i].ready || links[i].ifGone) {
            continue;
        }
        VRML_ACQUIRE_FENCE();
        t = links[i].lastPongMs;
        if (t == 0) {
            continue;
        }
        q = t >= nowMs ? 0 : (nowMs - t > 60000 ? 60000 : (int)(nowMs - t));
        if (best < 0 || q < best) {
            best = q;
        }
    }
    return best;
}

// §CTRL-HOST-GONE（2026-12-06）：各條連線「host 在 PONG 說控制連線不在」已經連續多久的最大值（毫秒）；沒有任何一條在說回 -1
int vrmlCtrlGoneMs(void) {
    const uint64_t nowMs = PltGetMillis();
    const int nLinks = linkCount;
    const uint32_t gen = ctrlGoneGen;
    int best = -1;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        SG_CTRL_GONE s;
        int h;
        if (!links[i].ready || links[i].ifGone) {
            continue;
        }
        VRML_ACQUIRE_FENCE();
        if (links[i].ctrlGoneGen != gen) {
            continue;  // 還是重連之前的狀態：接收執行緒下一個 PONG 才歸零
        }
        s = links[i].ctrlGone;
        h = sgCtrlGoneHeldMs(&s, nowMs);
        if (h > best) {
            best = h;
        }
    }
    return best;
}

// §CTRL-HOST-GONE：控制連線剛重連（或這一刻決定要重連）。之前送出的 PING 換回來的 PONG 不再算數，各條連線的狀態歸零
void vrmlCtrlGoneReset(void) {
    const uint64_t nowMs = PltGetMillis();
    ctrlGoneEpochUs = (uint32_t)PltGetMicroseconds();
    ctrlGoneEpochMs = nowMs != 0 ? nowMs : 1;
    VRML_RELEASE_FENCE();
    ctrlGoneGen = ctrlGoneGen + 1;
}

int vrmlLocalIsDedicated(const struct sockaddr_storage* local) {
    if (local == NULL || local->ss_family != AF_INET) {
        return 0;
    }
    const struct sockaddr_in* a = (const struct sockaddr_in*)local;
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        if (!links[i].ready) {
            continue;
        }
        // §REVIEW-1119：看到 ready 再讀 ifName。重綁的 snprintf 與 ready 中間有 release，不然 %s 可能讀過緩衝區。
        VRML_ACQUIRE_FENCE();
        if (links[i].local.sin_addr.s_addr == a->sin_addr.s_addr) {
            return isDedicatedIf(links[i].ifName) ? 1 : 0;
        }
    }
    return 0;
}

int vrmlDedicatedConfirmed(void) {
    const uint64_t nowMs = PltGetMillis();
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        if (!links[i].ready) {
            continue;
        }
        VRML_ACQUIRE_FENCE();  // 同 vrmlLocalIsDedicated：看到 ready 再讀 ifName
        if (isDedicatedIf(links[i].ifName) && isConfirmed(&links[i], nowMs)) {
            return 1;
        }
    }
    return 0;
}

int vrmlPickOtherAlive(const struct sockaddr_storage* excludeLocal, struct sockaddr_storage* serverOut,
                       struct sockaddr_storage* localOut, char* ifNameOut, int ifNameLen) {
    const uint64_t nowMs = PltGetMillis();
    if (excludeLocal == NULL || serverOut == NULL || localOut == NULL || excludeLocal->ss_family != AF_INET) {
        return 0;
    }
    const struct sockaddr_in* ex = (const struct sockaddr_in*)excludeLocal;
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < nLinks; i++) {
        struct sockaddr_in a;
        if (links[i].ifGone || !isConfirmed(&links[i], nowMs) || links[i].local.sin_addr.s_addr == ex->sin_addr.s_addr ||
                isVpnLink(&links[i]) != (pass == 1)) {
            continue;
        }
        VRML_ACQUIRE_FENCE();
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr = links[i].serverV.sin_addr;
        memset(serverOut, 0, sizeof(*serverOut));
        memcpy(serverOut, &a, sizeof(a));
        a.sin_addr = links[i].local.sin_addr;
        memset(localOut, 0, sizeof(*localOut));
        memcpy(localOut, &a, sizeof(a));
        if (ifNameOut != NULL && ifNameLen > 0) {
            snprintf(ifNameOut, (size_t)ifNameLen, "%s", links[i].ifName);
        }
        return 1;
    }
    return 0;
}

int vrmlServerAddrState(const struct sockaddr_storage* addr) {
    const uint64_t nowMs = PltGetMillis();
    int state = -1;
    if (addr == NULL || addr->ss_family != AF_INET) {
        return -1;
    }
    const struct sockaddr_in* a = (const struct sockaddr_in*)addr;
    const int nLinks = linkCount;
    VRML_ACQUIRE_FENCE();
    for (int i = 0; i < nLinks; i++) {
        if (!links[i].ready) {
            continue;
        }
        VRML_ACQUIRE_FENCE();
        if (links[i].serverV.sin_addr.s_addr != a->sin_addr.s_addr) {
            continue;
        }
        if (isConfirmed(&links[i], nowMs)) {
            return 1;
        }
        state = 0;
    }
    return state;
}

int vrmlVideoCarryMask(void) {
    return carryMask;
}

uint32_t vrmlVideoLinkLagUs(int linkIdx) {
    return linkIdx >= 0 && linkIdx < linkCount ? links[linkIdx].lagUs : 0;
}

// 一個新樣本。估計值往「最近 VRML_LAG_HIST 個樣本的第二大」靠：比它小就立刻升上去，比它大就每次降十六分之一。
// 取第二大：單一離群值（例如這條連線把某一幀整批掉了，補包成了它那一幀的第一個封包）不採用；兩條輪流領先、
// 樣本在 0 與實際的時間差之間交替時仍然跟得上。
static void lagSample(VRML_LINK* L, uint32_t sample) {
    uint32_t top = 0, second = 0, target;
    int i;

    L->lagHist[L->lagHistPos] = sample;
    L->lagHistPos = (uint8_t)((L->lagHistPos + 1) % VRML_LAG_HIST);
    if (L->lagHistCount < VRML_LAG_HIST) {
        L->lagHistCount++;
    }
    for (i = 0; i < L->lagHistCount; i++) {
        const uint32_t v = L->lagHist[i];
        if (v > top) {
            second = top;
            top = v;
        }
        else if (v > second) {
            second = v;
        }
    }
    target = L->lagHistCount >= 2 ? second : top;
    if (target >= L->lagUs) {
        L->lagUs = target;
    }
    else {
        L->lagUs -= (L->lagUs - target) >> 4;
    }
}

// 這條連線送來某一幀的第一個封包：和「最先送到這一幀的那條」差多久。最先到的那條記進 leadRing；它自己的樣本（0）
// 要等另一條也送到同一幀才算——只有它一條在送的那幾幀（另一條正好斷訊）不是「它比較快」的證據，照算的話
// 平常落後的那條會在快的那條斷訊時被量成 0，快的那條一回來就等得太短
static void noteLag(VRML_LINK* L, uint32_t frame, uint64_t arriveUs) {
    const int idx = (int)(L - links);
    int slot = (int)(frame % VRML_LEAD_RING);
    int i;

    if (leadAny && isBefore32(leadNewest, frame) && frame - leadNewest > VRML_LEAD_JUMP_MAX) {
        return;  // 幀號跳太遠：不採用（這個封包多半也過不了解密）
    }
    L->lagValid = true;
    L->lagFrame = frame;
    if (!leadAny || isBefore32(leadNewest, frame)) {
        // 這一幀第一次出現。只有正在送影像的連線能當「最先送到的」：探測中的連線每秒只送一幀，和它比沒有意義
        if (!(carryMask & (1u << idx))) {
            return;
        }
        // §PERF-1113 A46（量測）：這一格要被覆寫了，結算原本那一幀（同一格的上一幀至少是 8 幀之前，落後的那條早該到了）：
        // 一個幀週期內只有最先那條送到＝這一幀靠它一條。不在幀收齊的當下算——那時落後的那條還沒到，只量得出「誰先到」
        if (leadRing[slot].seenMask != 0) {
            VRML_LINK* lead = &links[leadRing[slot].link];
            lead->leadFrames++;
            if ((leadRing[slot].seenMask & (leadRing[slot].seenMask - 1)) == 0) {
                lead->soloFrames++;
            }
        }
        leadAny = true;
        leadNewest = frame;
        leadStale = 0;
        leadRing[slot].valid = true;
        leadRing[slot].paired = false;
        leadRing[slot].link = (int8_t)idx;
        leadRing[slot].seenMask = (uint8_t)(1u << idx);
        leadRing[slot].frame = frame;
        leadRing[slot].us = arriveUs;
    }
    else if (leadRing[slot].valid && leadRing[slot].frame == frame && arriveUs >= leadRing[slot].us &&
             arriveUs - leadRing[slot].us < 1000000) {
        const uint64_t d = arriveUs - leadRing[slot].us;
        leadStale = 0;
        lagSample(L, d > VRML_LAG_MAX_US ? VRML_LAG_MAX_US : (uint32_t)d);
        if (!leadRing[slot].paired) {
            leadRing[slot].paired = true;
            lagSample(&links[leadRing[slot].link], 0);
        }
    }
    else if (leadNewest - frame > VRML_LEAD_RING && ++leadStale >= VRML_LEAD_STALE_RESET) {
        // 一直對不上：最新幀號的紀錄多半是被一個壞封包帶歪的（第一個封包就是壞的時候沒有東西可比）。整個重來
        leadAny = false;
        leadStale = 0;
        for (i = 0; i < linkCount; i++) {
            links[i].lagValid = false;
        }
        for (i = 0; i < VRML_LEAD_RING; i++) {
            leadRing[i].seenMask = 0;  // §PERF-1113 A46：重來之前的紀錄不可信，不結算
            leadRing[i].valid = false;  // §REVIEW-1119：seenMask 清了但 valid 還在時，新基準若撞上舊幀號，會用重置前的到達時刻算 lag。
        }
    }
    // 其餘：那一幀的紀錄已經被覆寫（落後超過 VRML_LEAD_RING 幀），或時戳對不上——不取樣

    // §PERF-1113 A46（量測）：這條也送到了這一幀。不能掛在上面取樣的那個分支裡：Linux 的時戳是核心收到的時刻，讀 socket
    // 卻是輪流、一次一批，兩條都有資料時後讀到的那條時戳可能比較早（差值為負）——它不取樣，但確實送到了，和 dupNote
    // 一樣當成同到（否則這一幀會被算成先讀到的那條獨力送到）。晚超過一個幀週期的不算送到
    if (leadRing[slot].valid && leadRing[slot].frame == frame && leadRing[slot].seenMask != 0 &&
        (arriveUs <= leadRing[slot].us || arriveUs - leadRing[slot].us <= dupWindowUs)) {
        leadRing[slot].seenMask |= (uint8_t)(1u << idx);
    }
}

// §PERF-1113 A46（量測）：這條連線送來一個影像封包（解密之前；frame／seq＝stageKey 讀到的，兩條連線送的是同一份密文，
// 兩個值都相同）。第一份記下到達時刻；別條在一個幀週期內送到同一個封包才算「同到」，更晚的對佇列來說等於沒到
// （佇列最多只等那麼久）。每條的「唯一到達」＝它送來的第一份減掉被別條配到的，由 logStats 算。
// 只記帳：不讀時鐘、不影響收包；同一條重送的（補包）不重複算
static void dupNote(VRML_LINK* L, int idx, uint32_t frame, uint32_t seq, uint64_t arriveUs) {
    VRML_DUP_SLOT* s = &dupRing[seq & (VRML_DUP_SLOTS - 1)];
    const uint8_t bit = (uint8_t)(1u << idx);

    if (s->mask != 0 && s->frame == frame && s->seq == seq) {
        // 核心時戳是牆上時鐘：往回跳（差值為負）的當成同到，不製造假的「唯一到達」
        const int32_t d = (int32_t)((uint32_t)arriveUs - s->firstUs);

        if ((s->mask | s->lateMask) & bit) {
            return;
        }
        if (d > 0 && (uint32_t)d > dupWindowUs) {
            s->lateMask |= bit;
            L->dupLate++;
            return;
        }
        if ((s->mask & (s->mask - 1)) == 0) {
            links[s->first].dupPaired++;  // 第一份第一次被別條配到
        }
        s->mask |= bit;
        return;
    }
    s->frame = frame;
    s->seq = seq;
    s->firstUs = (uint32_t)arriveUs;
    s->mask = bit;
    s->lateMask = 0;
    s->first = (uint8_t)idx;
    L->dupFirst++;
}

// ── 影像：暫存與排序 ──────────────────────────────────────────────
//
// 兩個 socket 各自是先進先出，但「先讀哪一個」會把順序打亂：連線 A 還留著第 N 幀的尾巴、連線 B 已經有第 N+1 幀
// 的開頭時，先讀到 B 就會讓佇列以為第 N 幀結束了而放棄它（S0 互補空檔實測：server 端每一批都確實送出了一份，
// client 仍然每 10 秒掉 2～3 幀）。所以每次等到有封包之後，把所有 socket 上「已經到了」的封包一次收進暫存
// （不等待，不增加延遲），依幀號（未加密時再依 RTP 序號）排好，再一個一個交給呼叫端。
// 真的晚到（另一條連線慢了幾毫秒）的封包不在這裡處理。

static bool ensureStage(int size) {
    if (stageBuf != NULL && stageSlotSize >= size) {
        return true;
    }
    free(stageBuf);
    stageBuf = (char*)malloc((size_t)VRML_STAGE_MAX * (size_t)size);
    stageSlotSize = stageBuf != NULL ? size : 0;
    return stageBuf != NULL;
}

static void stageKey(const char* pkt, int len, uint32_t* frame, uint32_t* seq) {
    const unsigned char* p = (const unsigned char*)pkt;

    *frame = 0;
    *seq = 0;
    if (EncryptionFeaturesEnabled & SS_ENC_VIDEO) {
        // ENC_VIDEO_HEADER：iv[12]、frameNumber（LE32）、tag[16]。RTP 序號在密文裡，但 IV 的前 8 byte 是 server 每送
        // 一個封包就加一的計數器（LE64），拿低 32 bit 當同一幀內的順序
        if (len >= 16) {
            *frame = (uint32_t)p[12] | ((uint32_t)p[13] << 8) | ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
            *seq = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        }
    }
    else {
        // RTP_PACKET（12 B，有 extension 再 4 B）之後是 NV_VIDEO_PACKET：streamPacketIndex、frameIndex（LE32）
        int off = (int)sizeof(RTP_PACKET) + ((p[0] & FLAG_EXTENSION) ? 4 : 0);
        if (len >= off + 8) {
            *frame = (uint32_t)p[off + 4] | ((uint32_t)p[off + 5] << 8) | ((uint32_t)p[off + 6] << 16) | ((uint32_t)p[off + 7] << 24);
            *seq = (uint32_t)(((uint32_t)p[2] << 8) | p[3]);
        }
    }
}

// a 是否應該排在 b 前面（幀號、序號都以有號差值比較，繞回也正確；其餘維持到達順序）
static bool stagedBefore(const VRML_STAGED* a, const VRML_STAGED* b) {
    if (a->frame != b->frame) {
        return (int32_t)(a->frame - b->frame) < 0;
    }
    if (a->seq != b->seq) {
        if (EncryptionFeaturesEnabled & SS_ENC_VIDEO) {
            return (int32_t)(a->seq - b->seq) < 0;
        }
        return (int16_t)(uint16_t)(a->seq - b->seq) < 0;
    }
    return false;
}

// 把剛收進 stageBuf 第 n 格的封包登記進排序表；回傳 false＝是連線控制資料報（已處理），或不是 host 送的，不佔格子
// §PERF-1113：batchNowUs≠0＝呼叫端替這一批（同一次 recvmmsg 收進來的）讀好的時刻，整批共用，不必每個封包讀一次時鐘；
// 0＝自己讀（原本的行為）。這個時刻只用在連線的間隔統計、閒置判斷與 200 ms 視窗；到達時刻的量測用的是核心時戳，不受影響。
static bool stageAccept(int n, int len, int rxSlot, uint64_t batchNowUs) {
    char* pkt = stageBuf + (size_t)n * stageSlotSize;
    int idx = videoSet.link[rxSlot];
    VRML_STAGED e;
    int k;

    if (idx < 0) {
        if (!mediaFromHost(&videoSet, rxSlot)) {
            return false;
        }
        legacyRxPkts++;
        stageKey(pkt, len, &e.frame, &e.seq);
        if (linkCount > 0) {
            // 影像退回原本的 socket 時（所有連線都不通）也要結算，否則「幾條在送」會停在最後一次的值
            uint64_t nowUs = batchNowUs != 0 ? batchNowUs : PltGetMicroseconds();
            if (nowUs - carryWinStartUs >= VRML_CARRY_WINDOW_US) {
                rollCarryWindow(nowUs);
            }
        }
    }
    else {
        VRML_LINK* L = &links[idx];
        uint64_t nowUs;

        // 影像封包一定比這個長（同一場的影像封包等長，由 FEC 決定）；短的是連線控制（PONG），格式不對的由 onVideoCtrl 丟掉。
        // 2026-11-18 審查 G034-03#2 建議改成「magic 對得上才算控制、其餘當影像」：不採用——那會讓任意的短封包進到影像暫存。
        if (len < VIPLE_VR_LINK_CTRL_MAX_LEN) {
            onVideoCtrl(L, pkt, len);
            return false;
        }
        // §VR-GAME-MV：協商了 F_GAME_MV 時先看是不是 T_MV 分片。長度或表頭（magic、類型、連線編號）對不上的回 false，
        // 照原本的影像路徑排進暫存。
        // §REVIEW-1215 R082：原註解寫「驗證失敗一律回 false」，和 mvHandle 的實作相反，已改成現況——表頭 4 B 對得上但
        // GCM 驗證失敗的也會被吃掉（§VR-MV-TRUNC，2026-12-05 的決定，理由在 mvHandle 裡）
        if (mvHandle(L, pkt, len) || !mediaFromHost(&videoSet, rxSlot)) {
            return false;
        }
        stageKey(pkt, len, &e.frame, &e.seq);
        nowUs = batchNowUs != 0 ? batchNowUs : PltGetMicroseconds();
        if (L->lastRxUs != 0) {
            uint64_t gap = nowUs - L->lastRxUs;
            uint32_t g = gap > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)gap;
            if (g > L->gapMaxUsPing) {
                L->gapMaxUsPing = g;
            }
            if (g > L->gapMaxUsStats) {
                L->gapMaxUsStats = g;
            }
        }
        L->lastRxUs = nowUs;
        L->rxPkts++;
        L->winPkts++;
        if (nowUs - carryWinStartUs >= VRML_CARRY_WINDOW_US) {
            rollCarryWindow(nowUs);
        }

        {
            uint64_t arriveUs = videoSet.lastTsUs != 0 ? videoSet.lastTsUs : nowUs;
            // §VR-LINK-REPAIR：這條連線每送來新的一幀就取一次「比最先送到的那條晚多久」（補包是舊幀，不取）
            if (e.frame != 0 && (!L->lagValid || isBefore32(L->lagFrame, e.frame))) {
                noteLag(L, e.frame, arriveUs);
            }
            // §PERF-1113 A46（量測）：只有一條連線時沒有第二份可比，不記
            if (linkCount > 1 && e.frame != 0) {
                dupNote(L, idx, e.frame, e.seq, arriveUs);
            }
            // §VR-LINK-REPAIR：補回來的是比較舊的幀的封包，夾在目前這一幀中間到——不算進量測，也不拿它來切段
            if (!(L->runCount > 0 && isBefore32(e.frame, L->runFrame))) {
                // 換幀就結算上一幀。時戳往回跳（校時、或這個封包沒有核心時戳）或隔了很久也當成新的一次
                if (L->runCount > 0 && (e.frame != L->runFrame || arriveUs < L->runLastTsUs ||
                                        arriveUs - L->runLastTsUs > VRML_RUN_IDLE_US)) {
                    finishRun(L);
                }
                if (L->runCount == 0) {
                    L->runStartTsUs = arriveUs;
                    L->runFrame = e.frame;
                }
                L->runCount++;
                L->runBytes += (uint32_t)len;
                L->runLastTsUs = arriveUs;
                L->runLastUs = nowUs;
            }
        }
    }

    e.slot = (uint16_t)n;
    e.len = (uint16_t)len;
    e.link = (int8_t)idx;
    // 插入排序：資料本來就大致有序，平均只比較一兩次
    for (k = stageCount; k > 0 && stagedBefore(&e, &stageIdx[k - 1]); k--) {
        stageIdx[k] = stageIdx[k - 1];
    }
    stageIdx[k] = e;
    stageCount++;
    return true;
}

// 等待途中收到連線控制資料報（PONG、T_S2C）之後呼叫：回傳 true＝之後只把已經到的收完、不再等。
// （原本寫在 vrmlRecvVideo 的迴圈裡；§PERF-1113 批次收的那一段也要用，抽出來共用，邏輯不變）
static bool stageAfterCtrl(uint64_t deadlineUs) {
    // 連線控制資料報不是影像。REPAIR_GONE 要盡快交給呼叫端（它返回後就會取走）；其餘的
    // 不能讓這一次的等待從頭算起——每條連線每秒 4 個 PONG，佇列等待的期限會一再被往後推。
    // 兩種情況都不直接返回：先把其他 socket 上已經到的收進來（不等待）。GONE 和另一條連線上的補包同時到的
    // 時候，先讀到哪一個只是輪流順序的巧合——補包要排在 GONE 前面處理（vrmlTakeGone 會等這一批交完）
    if (gonePending) {
        return true;
    }
    else {
        const uint64_t nowUs = PltGetMicroseconds();
        if (nowUs >= deadlineUs) {
            return true;
        }
        videoPollUs = (int)(deadlineUs - nowUs);
        return false;
    }
}

int vrmlRecvVideo(SOCKET legacy, char* buffer, int size, int* linkIdx, int timeoutUs, char** direct) {
    uint64_t deadlineUs = 0;  // 這一次最晚等到什麼時候（開始等之前才算，手上有暫存封包可交時不必讀時鐘）

    if (videoSet.count == 0) {
        initRxSet(&videoSet, legacy, true);
    }
    videoPollUs = timeoutUs > 0 && timeoutUs < UDP_RECV_POLL_TIMEOUT_MS * 1000 ? timeoutUs : UDP_RECV_POLL_TIMEOUT_MS * 1000;
    if (!ensureStage(size)) {
        // 記憶體不足：退回不排序的收法。§VR-GAME-MV：收到 T_MV 分片就處理掉再收下一個（最高 16 個，
        // 避免 MV 一直來時回不去；都在這條執行緒，不會交給呼叫端當影像）
        int slot = 0;
        int err = 0;
        int tries;
        for (tries = 0; tries < 16; tries++) {
            syncRxSet(&videoSet, true);
            err = recvRxSet(&videoSet, buffer, size, &slot, true);
            // §REVIEW-1215 R091：短的資料報是連線控制（PONG、T_S2C、短的 T_MV），和 stageAccept 用同一條規則交給
            // onVideoCtrl，不要當成影像交回去；有 REPAIR_GONE 待交時先返回讓呼叫端取走
            if (err > 0 && videoSet.link[slot] >= 0 && err < VIPLE_VR_LINK_CTRL_MAX_LEN) {
                onVideoCtrl(&links[videoSet.link[slot]], buffer, err);
                err = 0;
                if (gonePending) {
                    break;
                }
                continue;
            }
            if (err > 0 && ((videoSet.link[slot] >= 0 && mvHandle(&links[videoSet.link[slot]], buffer, err)) ||
                            !mediaFromHost(&videoSet, slot))) {
                err = 0;
                continue;
            }
            break;
        }
        *linkIdx = err > 0 ? videoSet.link[slot] : -1;
        if (direct != NULL) {
            *direct = buffer;
        }
        return err;
    }

    for (;;) {
        int used = 0;  // stageBuf 已使用的格數（控制資料報不佔格子；§PERF-1113 批次收進來的控制資料報會留下空格，無妨）
        int shortDrain = 0;  // §REVIEW-1119：這一輪的短封包數。它們不佔 used，不能拿 used 當迴圈上限。
        bool drainOnly = false;  // 已經決定要返回了（GONE 要交出去、或等到期了）：只把各 socket 上已經到的收完，不再等

        if (stageNext < stageCount) {
            const VRML_STAGED* e = &stageIdx[stageNext++];
            char* src = stageBuf + (size_t)e->slot * stageSlotSize;
            if (direct != NULL) {
                // §PERF-1113：呼叫端要的是指標（影像有加密時，它接著就把這一格解密到自己的緩衝）：省一次複製
                *direct = src;
            }
            else {
                memcpy(buffer, src, e->len);
            }
            *linkIdx = e->link;
            return e->len;
        }

        // §VR-MULTILINK-HOTADD：暫存空了才換 fd／append 新連線（手上還有包時不動 poll set）
        syncRxSet(&videoSet, true);

        // 暫存用完了：等到有封包，再把已經到的全部收進來
        stageCount = 0;
        stageNext = 0;
        finishIdleRuns();
        while (used < VRML_STAGE_MAX) {
            const bool wait = stageCount == 0 && !drainOnly;
            int slot = 0;
            int err;

            if (wait && deadlineUs == 0) {
                deadlineUs = PltGetMicroseconds() + (uint64_t)videoPollUs;
            }
            err = recvRxSet(&videoSet, stageBuf + (size_t)used * stageSlotSize, stageSlotSize, &slot, wait);
            if (err < 0) {
                if (stageCount > 0) {
                    break;  // 先把手上的交出去，錯誤下一輪再回報
                }
                *linkIdx = -1;
                return err;
            }
            if (err == 0) {
                if (stageCount > 0) {
                    break;
                }
                finishIdleRuns();
                *linkIdx = -1;
                return 0;  // 逾時
            }
            if (stageAccept(used, err, slot, 0)) {
                used++;
            }
            else {
                if (stageCount == 0 && !drainOnly) {
                    drainOnly = stageAfterCtrl(deadlineUs);
                }
                // §REVIEW-1119：短於 64 B 的資料報不增加 used。已經有影像封包就先交出去；
                // 還沒有時累積到暫存上限就當這一次沒有影像封包。否則短封包一直來，
                // while (used < VRML_STAGE_MAX) 不會結束，接收執行緒回不去看中斷，stop 會卡在 join。
                // 平常的 PONG 每秒只有幾個，到不了。
                if (++shortDrain >= VRML_STAGE_MAX) {
                    if (stageCount > 0) {
                        break;
                    }
                    finishIdleRuns();
                    *linkIdx = -1;
                    return 0;
                }
            }
#ifdef VRML_HAVE_RECVMMSG
            // §PERF-1113：剛才那個 socket 上多半還有同一批到的封包——用一次 recvmmsg 直接收進接下來的幾格，
            // 不必每個封包各一次 recvmsg（兩條連線各 8,900 封包／秒時約每秒少一萬多次系統呼叫）。
            // 每個資料報仍然各有自己的核心時戳，處理方式和上面單獨收的那一個完全相同。
            if (used < VRML_STAGE_MAX && videoSet.readable[slot] && !videoSet.dead[slot]) {
                int lens[VRML_MMSG_MAX];
                uint64_t tss[VRML_MMSG_MAX];
                const int got = recvBatchWithTs(&videoSet, slot, stageBuf + (size_t)used * stageSlotSize, stageSlotSize,
                                                VRML_STAGE_MAX - used, lens, tss);
                if (got > 0) {
                    const uint64_t batchNowUs = PltGetMicroseconds();
                    int j;
                    for (j = 0; j < got; j++) {
                        if (lens[j] <= 0) {
                            continue;  // 空資料報：當沒收到（那一格留空）
                        }
                        videoSet.lastTsUs = tss[j];
                        videoSet.lastSrc = batchSrc[j];
                        videoSet.lastSrcOk = batchSrc[j].sin_family == AF_INET;
                        if (!stageAccept(used + j, lens[j], slot, batchNowUs) && stageCount == 0 && !drainOnly) {
                            drainOnly = stageAfterCtrl(deadlineUs);
                        }
                    }
                    used += got;  // 控制資料報與空資料報佔掉的格子不回收：stageIdx 記的是格號，中間有空格不影響
                }
            }
#endif
        }
        // §REVIEW-1119：recvmmsg 會把短封包也算進 used。used 滿了但沒有影像封包時，外層 for 會把
        // drainOnly 清掉再收，短封包持續湧入就一直不返回。控制資料報在 stageAccept 裡已經處理過。
        if (stageCount == 0) {
            finishIdleRuns();
            *linkIdx = -1;
            return 0;
        }
    }
}

void vrmlNoteVideoUsed(int linkIdx) {
    if (linkIdx >= 0 && linkIdx < linkCount) {
        links[linkIdx].rxUsed++;
    }
}

int vrmlRecvAudio(SOCKET legacy, char* buffer, int size) {
    int slot = 0;
    int tries, err;

    if (audioSet.count == 0) {
        initRxSet(&audioSet, legacy, false);
    }
    // §VR-MULTILINK-HOTADD：每 100 ms 的 poll 回來就看一次有沒有新連線／要換的 fd
    syncRxSet(&audioSet, false);
    // 不是 host 送的跳過再收；一直都是的話當這一次沒有封包，讓呼叫端看中斷旗標
    for (tries = 0; tries < 64; tries++) {
        err = recvRxSet(&audioSet, buffer, size, &slot, true);
        if (err <= 0 || mediaFromHost(&audioSet, slot)) {
            return err;
        }
    }
    return 0;
}

// ── 追蹤 ──────────────────────────────────────────────────────────

// 把一則控制訊息加密後在每條已確認的連線各送一份（seq 相同，server 以它去重並防重放）。回傳送出的份數。
static int sendC2S(uint16_t ptype, const void* sample, int length, bool tracking) {
    // 標頭 12＋tag 16＋ptype 2＋payload
    unsigned char pkt[sizeof(VIPLE_VR_LINK_HDR) + 16 + 2 + VIPLE_VR_MAX_CTRL_PAYLOAD];
    unsigned char plain[2 + VIPLE_VR_MAX_CTRL_PAYLOAD];
    unsigned char iv[12];
    VIPLE_VR_LINK_HDR hdr;
    uint64_t nowMs;
    uint32_t seq;
    int cipherLen = 0;
    int sent = 0;
    int rc;
    int i;
    bool anyConfirmed = false;

    if (linkCount == 0 || !started || length <= 0 || length > VIPLE_VR_MAX_CTRL_PAYLOAD) {
        return 0;
    }
    nowMs = PltGetMillis();
    for (i = 0; i < linkCount; i++) {
        anyConfirmed = anyConfirmed || isConfirmed(&links[i], nowMs);
    }
    if (!anyConfirmed) {
        return 0;
    }

    PltLockMutex(&trkMutex);
    if (!started || trkCrypto == NULL) {
        PltUnlockMutex(&trkMutex);
        return 0;
    }
    seq = ++dataSeq;

    plain[0] = (unsigned char)(ptype & 0xFF);
    plain[1] = (unsigned char)(ptype >> 8);
    memcpy(&plain[2], sample, (size_t)length);

    // IV＝seq（LE32）＋6 個 0＋'C'＋'L'：和控制通道（'C','C'）、影像（'V'）的 IV 不會重複
    memset(iv, 0, sizeof(iv));
    iv[0] = (unsigned char)(seq);
    iv[1] = (unsigned char)(seq >> 8);
    iv[2] = (unsigned char)(seq >> 16);
    iv[3] = (unsigned char)(seq >> 24);
    iv[10] = (unsigned char)'C';
    iv[11] = (unsigned char)'L';

    if (!PltEncryptMessage(trkCrypto, ALGORITHM_AES_GCM, 0,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, sizeof(iv),
                           &pkt[sizeof(hdr)], 16,
                           plain, 2 + length,
                           &pkt[sizeof(hdr) + 16], &cipherLen)) {
        PltUnlockMutex(&trkMutex);
        return 0;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic[0] = VIPLE_VR_LINK_MAGIC0;
    hdr.magic[1] = VIPLE_VR_LINK_MAGIC1;
    hdr.type = VIPLE_VR_LINK_T_DATA;
    hdr.seq = LE32(seq);
    for (i = 0; i < linkCount; i++) {
        VRML_LINK* L = &links[i];
        if (!isConfirmed(L, nowMs) || L->standby) {
            continue;
        }
        hdr.linkId = L->id;
        memcpy(pkt, &hdr, sizeof(hdr));
        // 非阻塞：這條連線的送出佇列滿了就丟這一份（另一條還有一份）
        PltLockMutex(&sockMutex);  // rebind 收尾會在 ping 執行緒關舊 fd
        rc = sendto(L->videoSock, (char*)pkt, (int)sizeof(hdr) + 16 + cipherLen, 0, (struct sockaddr*)&L->serverV, sizeof(L->serverV));
        PltUnlockMutex(&sockMutex);
        if (rc > 0) {
            if (tracking) {
                L->trkSent++;
            }
            sent++;
        }
        else if (tracking) {
            L->trkDrop++;
        }
    }
    if (!tracking) {
        if (sent > 0) {
            ctlSent++;
        }
        else {
            ctlDrop++;
        }
    }
    PltUnlockMutex(&trkMutex);
    return sent;
}

int vrmlSendTracking(const void* sample, int length) {
    return sendC2S(VIPLE_VR_PTYPE_TRACKING, sample, length, true);
}

int vrmlSendCtrl(const unsigned char* tlv, int length) {
    if (!(hubCaps & VIPLE_VR_LINK_F_CTRL)) {
        return 0;
    }
    return sendC2S(VIPLE_VR_PTYPE_C2S, tlv, length, false);
}

int vrmlSendBye(uint32_t reason) {
    uint32_t leReason = LE32(reason);
    return sendC2S(VIPLE_CTRL_BYE_PTYPE, &leReason, (int)sizeof(leReason), false);
}

int vrmlCtrlRttMs(void) {
    return vrmlCtrlRttMsAt(0);
}

// §PERF-1113：nowMs≠0＝呼叫端已經讀過的時刻（影像接收執行緒每個封包只讀一次時鐘）；0＝自己讀
int vrmlCtrlRttMsAt(uint64_t nowMs) {
    uint32_t best = VIPLE_VR_LINK_RTT_UNKNOWN;
    int i;

    if (!(hubCaps & VIPLE_VR_LINK_F_CTRL) || linkCount == 0) {
        return -1;
    }
    if (nowMs == 0) {
        nowMs = PltGetMillis();
    }
    for (i = 0; i < linkCount; i++) {
        uint16_t rtt = links[i].rttMs10;
        if (isConfirmed(&links[i], nowMs) && rtt < best) {
            best = rtt;
        }
    }
    return best == VIPLE_VR_LINK_RTT_UNKNOWN ? -1 : (int)((best + 9) / 10);
}

int vrmlFeatures(void) {
    return hubCaps;
}

// §VR-GAME-MV：見 Limelight.h。sink 要在開始連線之前設好（LINK_HELLO 依它決定提不提出 F_GAME_MV）。
// §REVIEW-1215 R091：不成立——sink 與 ctx 分兩次寫，接收執行緒可能拿到不同世代的一對；但所有呼叫端的 ctx 都是 NULL
//（Qt 的 session.cpp 三處；Android 沒有呼叫端）。之後有人傳非空的 ctx 並在串流中更換時，要改成一次換一組
void LiSetVrGameMvSink(LiVrGameMvSink sink, void* ctx) {
    mvSink = sink;
    mvSinkCtx = ctx;
}

int LiVrGameMvNegotiated(void) {
    return (hubCaps & VIPLE_VR_LINK_F_GAME_MV) ? 1 : 0;
}

bool vrmlRepairRtt(unsigned mask, VRRR_RTT_STATS* out) {
    return vrmlRepairRttAt(mask, out, 0);
}

// §PERF-1113：nowMs 同 vrmlCtrlRttMsAt
bool vrmlRepairRttAt(unsigned mask, VRRR_RTT_STATS* out, uint64_t nowMs) {
    VRRR_RTT_STATS per[VIPLE_VR_LINK_MAX];
    unsigned have = 0;
    int i;

    if (linkCount == 0) {
        return false;
    }
    memset(per, 0, sizeof(per));
    if (nowMs == 0) {
        nowMs = PltGetMillis();
    }
    for (i = 0; i < linkCount; i++) {
        if (links[i].rttHave && isConfirmed(&links[i], nowMs)) {
            per[i] = links[i].rttStats;
            have |= 1u << i;
        }
    }
    return vrrrRttCombine(per, linkCount, mask, have, out);
}

bool vrmlTakeGone(uint32_t* frame, uint8_t* block) {
    // 和它同一批收進來的影像封包還沒全部交出去時先不給：GONE 是在暫存階段就解出來的，但同一批裡排在後面交出去
    // 的補包可能就讓那個 block 收齊了；先套用 GONE 會放棄一個其實救得回來的 block
    if (!gonePending || stageNext < stageCount) {
        return false;
    }
    *frame = goneFrameRing[goneHead];
    *block = goneBlockRing[goneHead];
    goneHead = (goneHead + 1) % VRML_GONE_RING;
    goneCount--;
    gonePending = goneCount > 0;
    return true;
}

#else // !VIPLE_MPQUIC

int vrmlPrepare(void) { return 0; }
void vrmlStart(void) {}
void vrmlStop(void) {}
int vrmlLinkCount(void) { return 0; }
void vrmlOnS2C(const unsigned char* tlv, int len) { (void)tlv; (void)len; }
int vrmlRecvVideo(SOCKET legacy, char* buffer, int size, int* linkIdx, int timeoutUs, char** direct) { (void)legacy; (void)size; (void)timeoutUs; *linkIdx = -1; if (direct != NULL) { *direct = buffer; } return -1; }
void vrmlNoteVideoUsed(int linkIdx) { (void)linkIdx; }
int vrmlVideoCarrying(void) { return 0; }
int vrmlAnyAlive(void) { return 0; }
int vrmlOtherAliveServer(const struct sockaddr_storage* exclude, struct sockaddr_storage* out) { (void)exclude; (void)out; return 0; }
int vrmlServerAddrState(const struct sockaddr_storage* addr) { (void)addr; return -1; }
int vrmlLinkQuietMsByLocal(const struct sockaddr_storage* local) { (void)local; return -1; }
int vrmlLinksQuietMs(void) { return -1; }
int vrmlCtrlGoneMs(void) { return -1; }
void vrmlCtrlGoneReset(void) {}
int vrmlLocalIsDedicated(const struct sockaddr_storage* local) { (void)local; return 0; }
int vrmlDedicatedConfirmed(void) { return 0; }
int vrmlPickOtherAlive(const struct sockaddr_storage* excludeLocal, struct sockaddr_storage* serverOut,
                       struct sockaddr_storage* localOut, char* ifNameOut, int ifNameLen) {
    (void)excludeLocal; (void)serverOut; (void)localOut; (void)ifNameOut; (void)ifNameLen; return 0;
}
int vrmlVideoCarryMask(void) { return 0; }
uint32_t vrmlVideoLinkLagUs(int linkIdx) { (void)linkIdx; return 0; }
int vrmlRecvAudio(SOCKET legacy, char* buffer, int size) { (void)legacy; (void)buffer; (void)size; return -1; }
int vrmlSendTracking(const void* sample, int length) { (void)sample; (void)length; return 0; }
int vrmlSendCtrl(const unsigned char* tlv, int length) { (void)tlv; (void)length; return 0; }
int vrmlSendBye(uint32_t reason) { (void)reason; return 0; }
int vrmlCtrlRttMs(void) { return -1; }
int vrmlCtrlRttMsAt(uint64_t nowMs) { (void)nowMs; return -1; }
int vrmlFeatures(void) { return 0; }
// §VR-GAME-MV：沒編多連線時沒有 T_MV 可收；介面照樣存在（app 不必依建置選項改程式）
void LiSetVrGameMvSink(LiVrGameMvSink sink, void* ctx) { (void)sink; (void)ctx; }
int LiVrGameMvNegotiated(void) { return 0; }
bool vrmlRepairRtt(unsigned mask, VRRR_RTT_STATS* out) { (void)mask; (void)out; return false; }
bool vrmlRepairRttAt(unsigned mask, VRRR_RTT_STATS* out, uint64_t nowMs) { (void)mask; (void)out; (void)nowMs; return false; }
bool vrmlTakeGone(uint32_t* frame, uint8_t* block) { (void)frame; (void)block; return false; }

#endif
