#pragma once

#include "Video.h"
#include "VrRepairRtt.h"

typedef struct _RTPV_QUEUE_ENTRY {
    struct _RTPV_QUEUE_ENTRY* next;
    struct _RTPV_QUEUE_ENTRY* prev;
    PRTP_PACKET packet;
    uint64_t receiveTimeUs;
    uint64_t presentationTimeUs;
    uint32_t rtpTimestamp;
    int length;
    bool isParity;
} RTPV_QUEUE_ENTRY, *PRTPV_QUEUE_ENTRY;

typedef struct _RTPV_QUEUE_LIST {
    PRTPV_QUEUE_ENTRY head;
    PRTPV_QUEUE_ENTRY tail;
    uint32_t count;
} RTPV_QUEUE_LIST, *PRTPV_QUEUE_LIST;

// §K.17: Max new-frame packets to defer while waiting for old frame's last shard
#define RTPV_MAX_GRACE_PACKETS 4
#define RTPV_GRACE_MAX_US 10000  // §K.17-GRACE-TIMEOUT：延後封包最多等 10 ms

// graceFlush 會把這個陣列整段 memcpy 出去，所以型別只有這一處。
typedef struct _RTPV_DEFERRED_PACKET {
    PRTP_PACKET packet;
    PRTPV_QUEUE_ENTRY entry;
    int length;
    uint64_t arrivalUs; // §ABR-ADAPT：延後當下的時刻，放行時不能改記成處理當下
} RTPV_DEFERRED_PACKET;

// §VR-LINK-REPAIR：逐條連線記進度的格數（＝VIPLE_VR_LINK_MAX；RtpVideoQueue.c 有編譯期檢查）
#define RTPV_ML_LINKS 4

// §VR-REPAIR-RTT（量測）：「放棄之後多久才到齊」同時追蹤幾個 block（說明見 RtpVideoQueue.c 的 msLate*）
#define RTPV_LATE_SLOTS 4

// §ABR-ADAPT：已收齊、還沒被 VrSend 取走的幀。容量 64；序號去重表蓋得住一幀（最多約 4 個 FEC block × 1024 shard）。
#define RTPV_FB_CAP 64
#define RTPV_FB_SEEN_BYTES 512
#define RTPV_FB_SEEN_BITS (RTPV_FB_SEEN_BYTES * 8)

typedef struct _RTPV_FB_SLOT {
    uint32_t frame;
    uint32_t gen;       // 這一筆推進環時的代數，尾端封包補記時用來確認格子還沒被覆寫
    uint64_t firstUs;
    uint64_t lastUs;
    uint32_t bytes;
} RTPV_FB_SLOT;

typedef struct _RTPV_LATE_SLOT {
    bool open;
    bool needEst;       // need 是估計值（放棄時這個 block 一個封包都沒收到）：第一個晚到的封包帶來真正的 data 數
    uint8_t block;
    uint16_t need;      // 還差幾個 shard 才夠還原
    uint16_t got;       // 放棄之後又到了幾個
    uint32_t frame;
    uint64_t gaveUpUs;  // 放棄的時刻
    uint8_t seen[32];   // 放棄之後到過哪些 shard（去重；256 bit）
} RTPV_LATE_SLOT;

// §VR-REPAIR-RTT（量測）：補包的累計數（整場累計、不歸零；VideoStream 取差值印 [VIPLE-VR-REPAIR] gate 10s）
typedef struct _RTPV_REPAIR_TOTALS {
    uint32_t nack;          // 送出的回報
    uint32_t repaired;      // 回報之後收齊的 block
    uint32_t repairedUsed;  // 其中補包真的用上的（收過「可能是補包」的封包）
    uint32_t used;          // 回報之後才到、可能是補包、而且被採用的封包
    uint32_t spurious;      // 多餘的回報：回報之後、補包還不可能到的時候，這個 block 自己的封包就到了
    uint32_t lost;          // 沒收齊就被跳過的幀（＝下面三類；照 §VR-REPAIR-RTT 的規則時另含「回報過、後來因為後面缺太多幀而放棄」的）
    uint32_t lostNacked;    // 其中：回報過、等到期限還是放棄
    uint32_t lostUnasked;   // 其中：收到一部分、沒回報過就放棄
    uint32_t lostWhole;     // 其中：一個封包都沒到、也沒回報過（含連續掉好幾幀時佇列沒等過就跳過的）
    uint32_t fixCount;      // 回報之後收齊的 block：從第一份回報到收齊的時間（個數、最大值、總和）
    uint32_t fixUsMax;
    uint64_t fixUsSum;
    uint32_t lateDone[5];   // 回報過才放棄的 block，放棄之後多久才到齊：≤5／≤10／≤20／≤33／>33 ms
    uint32_t lateNever;     // 同上，60 ms 內沒到齊
    uint32_t stall[5];      // 同一個 block 相鄰兩個封包的到達間隔：3～4／4～6／6～8／8～12／≥12 ms
    // 以下只有照 §VR-REPAIR-RTT 的規則時才會動
    uint32_t late;          // 沒回報就放棄：現在報也趕不上期限
    uint32_t afterLoss;     // 沒回報就放棄：剛放棄過前面的 block，intra refresh 還沒到
    uint32_t tooMany;       // 後面整幀沒到的幀多到補不完、直接放棄的次數
    uint32_t ahead;         // 預先替後面整幀沒到的幀送出的回報（已含在 nack 裡）
} RTPV_REPAIR_TOTALS;

typedef struct _RTP_VIDEO_QUEUE {
    RTPV_QUEUE_LIST pendingFecBlockList;
    RTPV_QUEUE_LIST completedFecBlockList;

    uint64_t bufferFirstRecvTimeUs;
    uint32_t bufferLowestSequenceNumber;
    uint32_t bufferHighestSequenceNumber;
    uint32_t bufferFirstParitySequenceNumber;
    uint32_t bufferDataPackets;
    uint32_t bufferParityPackets;
    uint32_t receivedDataPackets;
    uint32_t receivedParityPackets;
    uint32_t receivedHighestSequenceNumber;
    uint32_t fecPercentage;
    uint32_t nextContiguousSequenceNumber;
    uint32_t missingPackets; // # of holes behind receivedHighestSequenceNumber
    bool useFastQueuePath;
    bool reportedLostFrame;

    uint32_t currentFrameNumber;

    bool multiFecCapable;
    uint8_t multiFecCurrentBlockNumber;
    uint8_t multiFecLastBlockNumber;

    uint64_t lastOosFramePresentationTimestamp;
    bool receivedOosData;
    // §VR-MULTILINK：同一幀的封包會從多條連線各來一份，亂序補包是常態——不做「依目前缺包數提早判定這一幀
    // 救不回來」的推測（另一條連線的那一份可能幾毫秒後就到）。由 VideoStream 每次加封包前設定。
    bool multiLink;
    // §FLAT-SPEC-LOSS：多連線、但這個封包的當下沒有東西可等（2D 場次、補包關著、實際在送影像的連線不到兩條）——
    // 照沒有多連線的場次做提早判定。由 VideoStream 每次加封包前設定（sgFlatSpecLoss）；VR 場次恆為 false。
    bool mlSpecLoss;
    // §VR-MULTILINK-HOLD：超前的封包（下一幀、或同一幀的下一個 FEC block）先排著，等目前這個 block 收齊再放行，
    // 最多等 mlHoldMaxUs（0＝不等）。說明見 RtpVideoQueue.c。mlHoldMaxUs 由 VideoStream 每次加封包前設定。
    uint32_t mlHoldMaxUs;
    int mlRxLink;                       // 這個封包是哪條連線收到的（VideoStream 每次加封包前設定；統計用）
    struct _RTPV_HELD_PACKET* mlHold;   // 環狀佇列，第一次用到才配置
    int mlHoldHead;
    int mlHoldCount;
    bool mlWaiting;                     // 佇列最前面那個封包正在等
    bool mlSweptValid;                  // 以下兩個＝上一次把環掃過一遍時佇列等的對象
    uint8_t mlSweptBlock;
    uint32_t mlSweptFrame;
    uint64_t mlWaitStartUs;
    uint64_t mlProgressUs;              // 最近一次「等的 block 在等待中收齊」的時間（§VR-LINK-REPAIR 用來延長環頭的期限）
    uint64_t mlStatLogUs;               // 以下是 10 s 統計
    uint32_t mlStatTick;
    uint32_t mlStatWaits;
    uint32_t mlStatRecovered;
    uint32_t mlStatExpired;
    uint32_t mlStatHeld;
    uint32_t mlStatMaxWaitUs;

    // §VR-LINK-REPAIR：正在等的那個 FEC block 缺 shard 時回報給 server（NACK），由它補送。說明見 RtpVideoQueue.c。
    // 前五個由 VideoStream 每次加封包前設定。
    bool mlRepair;                      // server 同意補包，而且有已確認的連線可以送回報
    bool mlHoldDual;                    // 至少兩條連線實際在送影像（另一條的那一份可能正要到）
    uint32_t mlRepairRtoUs;             // 回報之後這麼久還沒補齊就再報一次
    uint8_t mlCarryMask;                // 哪幾條連線實際在送影像（bit i＝mlRxLink 為 i 的那條）
    uint32_t mlLinkLagUs[RTPV_ML_LINKS];// 每條連線平常比最先送到的那條晚多久（VrMultiLink 量的）
    // 每條連線送到哪裡了：最新的（幀, block），與它在那個 block 裡送到的最大 RTP 序號。兩條以上在送時用來判斷
    // 「這條連線已經走過佇列在等的那個 block」——走過了還缺的，那條就不會再送來
    bool mlLinkValid[RTPV_ML_LINKS];
    uint8_t mlLinkBlock[RTPV_ML_LINKS];
    uint16_t mlLinkSeq[RTPV_ML_LINKS];
    uint32_t mlLinkFrame[RTPV_ML_LINKS];
    uint64_t mlLinkRxUs[RTPV_ML_LINKS]; // 這條連線最近一次送來它目前那個（幀, block）的封包的時間
    bool nkValid;                       // 以下的狀態屬於（nkFrame, nkBlock）；佇列等的對象換了就重來
    bool nkGone;                        // server 說補不了（或回報根本送不出去）：不必再等
    bool nkTailSeen;                    // 這個 block 的最後一個 shard 到過（這一輪該到的都到了）
    bool nkPolling;                     // RtpvPollHold 執行中＝接收真的閒下來了（「一段時間沒有新封包」的規則只在這時觸發）
    uint8_t nkBlock;
    uint8_t nkCount;                    // 已經回報幾次
    uint32_t nkFrame;
    uint64_t nkLastUs;                  // 上一次回報的時間
    uint64_t nkTailUs;                  // 最後一個 shard 到的時間
    uint64_t nkLastRxUs;                // 這個 block 最近一次收進封包的時間
    uint64_t nkFirstRxUs;               // 這個 block 第一個被採用的封包到達的時刻（0＝還沒有；放棄時的 log 用）
    uint64_t nkFirstPassUs;             // 第一條連線走過這個 block 的時間（兩條以上在送時用；0＝還沒有）
    uint8_t nkRefunds;                  // 這個 block 退還過幾次回報次數（回報是在鏈路空檔裡送的）
    int8_t nkLastRxLink;                // 這個 block 最近一個被採用的封包是哪條連線送來的（−1＝還沒有，或來自原本的 socket）
    uint64_t nkAnyRxUs;                 // 最近一次有任何影像封包到的時間（不分 block；不跟著對象重設）
    uint32_t nkLogCount;                // 逐筆 log 的節流（整場累計）
    uint32_t nkGiveUpLogCount;          // 放棄的 log 另外節流（少數事件，要看得到）
    // §FLAT-REPAIR（§REVIEW-1120）：平面場次的往返門檻已經關了、只是沿用到「關之前已回報的那個 block」結束。
    // 這時佇列不對新的對象開始回報；新對象（還沒報過）的等待上限改成 mlCarryHoldUs（兩條在送＝一個幀週期，
    // 一條＝0 不等），和門檻關著時相同。由 VideoStream 每次加封包前設定（VR 場次恆為 false）。
    bool mlCarryOnly;
    uint32_t mlCarryHoldUs;
    uint32_t mlStatNack;                // 以下三個是 10 s 統計：回報次數、回報之後收齊的 block、server 回補不了的次數
    uint32_t mlStatRepaired;
    uint32_t mlStatGone;

    // §VR-REPAIR-RTT：補包的門檻、等待與重報跟著量到的往返時間走（說明見 VrRepairRtt.h 與 RtpVideoQueue.c）。
    // 前九個由 VideoStream 每次加封包前設定（RtpvSetRepairDecision：vrrrDecide 的結果）；mlRttMode＝false 時其餘都不看，
    // 行為與之前完全相同。
    bool mlRttMode;                     // 這個封包照新規則處理
    bool mlRttAhead;                    // 後面整幀沒到的幀一起回報
    uint8_t mlIdlePolicy;               // VRRR_IDLE_*（已經換成實際的做法）
    uint32_t mlRepairEtaUs;             // 回報送出後，補包最晚多久該到齊（等多久、多久重報）
    uint32_t mlRepairEtaTryUs;          // 第一份回報值不值得送（中位數）
    uint32_t mlRepairEtaFastUs;         // 再報一輪值不值得（最短往返）
    uint32_t mlHoldCapUs;               // 後面的封包最多被壓住多久
    uint32_t mlRttLoUs;                 // 最近的最短往返時間（判斷「這個封包不可能是補包」、放棄之後暫停多久）
    uint32_t mlFramePeriodUs;           // 串流的幀週期（不夾）
    // 以下由佇列自己維護
    VRRR_STALLS mlStalls;               // block 內的停頓樣本（VRRR_IDLE_LEARNED 用；不跟著對象重設）
    bool nkRttOwned;                    // 這個 block 是照 RTT 規則回報的（規則切換時沿用到它結束）
    bool nkTooMany;                     // 後面整幀沒到的幀多到補不完：不回報、不等
    bool mlAheadDirty;                  // 環裡最小的幀號可能變了：重新看後面有沒有整幀沒到的幀
    uint32_t mlLastHeldFrame;           // 最近排進環的封包是哪一幀的
    uint32_t nkPreFrame[VRRR_AHEAD_MAX];// 已經替哪幾幀預先報過
    uint64_t nkPreUs[VRRR_AHEAD_MAX];   // 什麼時候報的（0＝空格）
    bool nkPreGone[VRRR_AHEAD_MAX];     // server 對預先報的那一幀回了補不了
    uint8_t nkPrePos;
    uint32_t mlFramePkts;               // 最近收齊的一幀大約幾個封包（data＋parity）
    uint32_t mlPktGapUs;                // 同一個 block 相鄰封包的到達間隔（平滑過；0＝還沒量到）
    uint64_t mlDelayedReleaseUs;        // 最近一次「被補包機制拖晚的幀」放行的時刻（XR 那一側暫時不拿它當 LATCH 樣本）
    uint64_t mlLossHoldoffUs;           // 剛放棄一個 block（已經確定要走 intra refresh）：這個時刻之前，還沒報過的 block 不回報、不等（期間再放棄的不延長）
    bool mlStatRttSeen;                 // 以下是 10 s 統計（行尾的 rtt 那一段）：這 10 秒有沒有照 RTT 規則跑過
    bool mlStatRttEvt;                  // 這 10 秒有沒有只屬於 RTT 規則的事件（沒回報就放棄、後面缺太多幀）
    uint32_t mlStatLate;                // 沒回報就放棄（現在報也趕不上期限）
    uint32_t mlStatAfterLoss;           // 沒回報就放棄（剛放棄過前面的 block）
    uint32_t mlStatSpurious;            // 多餘的回報（見 nkSpurious）
    uint32_t mlStatRepairUsed;          // 回報之後才到、而且被採用的封包（補包真的用上的）
    uint32_t mlStatFixCount;            // 回報之後收齊的 block 數、從第一份回報到收齊的時間總和與最大值
    uint64_t mlStatFixUsSum;
    uint32_t mlStatFixUsMax;
    uint32_t mlStatFixHist[6];          // 第一份回報到收齊：≤8／≤12／≤16／≤20／≤25／>25 ms
    uint32_t mlStatHeldHist[6];         // 被壓住的幀從它第一個封包到達到放行：≤4／≤8／≤12／≤17／≤25／>25 ms
    uint32_t mlStatNackAhead;           // 預先替後面的幀送出的回報數
    uint32_t mlStatTooMany;             // 後面缺太多幀、直接放棄的次數

    // §VR-REPAIR-RTT（量測）：以下只記帳，不分規則、不影響任何判斷。mlMeas（協商了補包就開）與接著三個由 VideoStream
    // 每次加封包前設定（RtpvSetRepairMeas）。佇列不為了量測多讀時鐘：用交進來的時刻，與它本來就讀過的時刻。
    bool mlMeas;
    uint64_t mlMeasNowUs;               // 現在的時刻（這個封包到達的時刻；佇列等到逾時才處理時是那一刻）
    uint64_t mlMeasRxUs;                // 正在交給內部函式的封包當初到達的時刻（從等待環交出去的才設；0＝就是 mlMeasNowUs）
    uint32_t mlMeasLoUs;                // 正在送影像的連線最近的最短往返時間（0＝不知道）：分辨補包與晚到的封包用
    uint64_t nkFirstNackUs;             // 這個 block 第一份回報的時刻（0＝還沒報過）
    bool nkSpurious;                    // 這個 block 回報之後、補包還不可能到的時候自己的封包就到了（只算一次）
    bool nkUsedRepair;                  // 這個 block 收過「可能是補包」的封包
    bool msBlkValid;                    // 以下四個＝block 內停頓的量測：最近收下封包的是哪個（幀, block）、它上一個封包到達的時刻
    uint8_t msBlkBlock;
    uint32_t msBlkFrame;
    uint64_t msBlkLastRxUs;
    RTPV_LATE_SLOT msLate[RTPV_LATE_SLOTS];
    RTPV_REPAIR_TOTALS mlTot;

    RTP_VIDEO_STATS stats; // the above values are short-lived, this tracks stats for the life of the queue

    // VipleStream §K.17: Grace period for late-arriving final shard.
    // At 180fps (5.55ms frame interval), BBR pacing spreads frame data
    // across the entire interval, so the last shard often arrives after
    // the next frame's first shard. Instead of immediately discarding
    // the old frame, we defer up to RTPV_MAX_GRACE_PACKETS new-frame
    // packets to give the missing shard a chance to arrive.
    RTPV_DEFERRED_PACKET deferredPackets[RTPV_MAX_GRACE_PACKETS];
    int deferredCount;
    uint64_t deferredSinceUs;  // §K.17-GRACE-TIMEOUT：開始延後的時間
    uint32_t deferredFrameNumber; // The new frame whose packets are deferred

    // §M01-B：佇列重置後還沒用真實封包建立序號基準。只用來印 re-anchor log，
    // 正確性不靠這個旗標（見 RtpvAddPacketInternal 的序號檢查）。
    bool seqBaselinePending;
    uint32_t seqRejectStreak;   // §M01-B：進行中 block 連續序號拒收數（診斷用）
    uint32_t seqJumpLogCount;   // §M01-B：序號半窗跳躍 log 節流

    // §M01-D：-101（ML_ERROR_NO_VIDEO_FRAME）診斷用，只記錄、不參與任何判斷。
    // VideoStream.c 回報 -101 時印出，用來分辨「host 還在送上一個 session 的
    // 畫面」與一般網路問題。佇列重置（RtpvInitializeQueue 的 memset）時一併歸零。
    //
    // 注意：幀在 data shard 收齊時就完成並推進 currentFrameNumber（reconstructFrame
    // 不等 parity），之後才到的同幀 parity 一定會被 §FRZ-B1 的 isBefore32 拒收
    // （落後量 lag=1）。所以 diagStalePkts 在開了 FEC 的正常串流裡也很大，
    // 不能當判別依據。判別要看 lag 超過 RTPV_DIAG_FAR_STALE_LAG 的 far 組：
    // 殘留 session 的幀號（例如 69411）先把佇列帶到高幀號，新 session 的
    // 低幀號 IDR／P-frame 之後全被判過期，lag ≈ 殘留 session 已跑的幀數
    // （數千到數萬）；新 session 的封包先到也一樣——殘留幀號較高會被當成
    // 新幀採納，之後新 session 的封包同樣落進 far 組，與到達順序無關。
    bool diagFirstFrameSeen;
    uint32_t diagFirstFrameIndex;     // 佇列收到的第一個 frameIndex（次要線索，受到達順序影響）
    uint32_t diagStalePkts;           // 所有 isBefore32 拒收的封包，大多是已完成幀的尾端 FEC parity，屬正常
    uint32_t diagFarStalePkts;        // lag > RTPV_DIAG_FAR_STALE_LAG 的拒收封包
    uint32_t diagFarStaleFrames;      // 同上，以幀計（連續同幀號只算一次）
    uint32_t diagFarStaleLastFrame;   // 最近一個 far 拒收的幀號（去重用）
    uint32_t diagFarStaleMinFrame;    // far 拒收的最小幀號
    uint32_t diagFarStaleMaxFrame;    // far 拒收的最大幀號
    uint32_t diagFarStaleMaxLag;      // far 拒收的最大落後量（currentFrameNumber - frameIndex）

    // §ABR-ADAPT：只在 VR session 寫（VrFlags & VIPLE_VR_SF_ENABLED）。進行中的累計只有 RTP 接收執行緒碰；
    // ring／dropped 與 VrSend 的交接用 RtpVideoQueue.c 的 fbLock（不能放進這個 struct：RtpvInitializeQueue 會整塊 memset）。
    // 桌面 session 不進這些欄位。seen 以 RTP 序號 % 4096 去重：多連線的第二份、以及幀交出後才到的 FEC 都不重複計。
    struct {
        bool active;            // 正在記某一幀（含已推進環、還等尾端 FEC 的那一幀）
        bool pushed;            // 這一幀已經在 ring 裡
        bool useForceRx;        // grace 放行：到達時間用 forceRxUs，不讀當下時鐘
        uint8_t head;           // ring 裡最舊的一筆
        uint8_t count;
        uint16_t dropped;       // 上次取走之後放棄的幀數（無法重組；飽和 65535）
        uint32_t frame;
        uint32_t gen;
        uint32_t bytes;         // RTP payload（去掉 RTP 標頭；含 NV 標頭與 FEC parity；不含還原合成的封包）
        int slot;               // pushed 時這筆在 ring 的下標；−1＝還沒推進去
        uint64_t firstUs;
        uint64_t lastUs;
        uint64_t forceRxUs;
        uint8_t seen[RTPV_FB_SEEN_BYTES];
        RTPV_FB_SLOT ring[RTPV_FB_CAP];
    } fb;
} RTP_VIDEO_QUEUE, *PRTP_VIDEO_QUEUE;

// §M01-D：落後量（currentFrameNumber - frameIndex）超過這個值的拒收封包才算
// 「far」。正常尾端 parity 的 lag=1；多路徑亂序在 180 fps 下也只有十幾幀。
// 注意 bufferbloat 嚴重的慢路徑（秒級延遲）也可能產生 far，但 maxLag 只到
// 數百；殘留 session 的 maxLag 是它已跑的幀數，通常數千以上。
// VideoStream.c 解密前的落後丟棄也用同一個門檻。
#define RTPV_DIAG_FAR_STALE_LAG 64U

#define RTPF_RET_QUEUED    0
#define RTPF_RET_REJECTED  1
// §VR-MULTILINK-HOLD：封包先排著（所有權已交給佇列，和 QUEUED 一樣），還不知道會不會被採用
#define RTPF_RET_HELD      2

// §VR-MULTILINK-HOLD：沒有封包到的時候也要檢查等待的期限。RtpvHoldTimeoutMs 回傳最前面那個還能等幾毫秒
// （0＝沒有在等）；接收逾時後呼叫 RtpvPollHold 把到期的放行。
int RtpvHoldTimeoutMs(PRTP_VIDEO_QUEUE queue);
int RtpvHoldTimeoutUs(PRTP_VIDEO_QUEUE queue);  // §PERF-1113：同上，單位微秒（0＝沒有在等；已到期＝1）
void RtpvPollHold(PRTP_VIDEO_QUEUE queue);
void RtpvPollGrace(PRTP_VIDEO_QUEUE queue);  // §K.17-GRACE-TIMEOUT
// §VR-LINK-REPAIR：server 回了 REPAIR_GONE（這個 block 補不了）。只在影像接收執行緒呼叫。
void RtpvRepairGone(PRTP_VIDEO_QUEUE queue, uint32_t frame, uint8_t block);
// §VR-REPAIR-RTT：佇列正在等的 block（或它後面預先報過的幀）是照 RTT 規則回報的——這段期間規則不可以切回去
bool RtpvRepairLatched(PRTP_VIDEO_QUEUE queue);
// §FLAT-REPAIR：佇列正在等的 block 已經回報過、補包還可能在路上（server 沒說補不了）。只讀，不改狀態。
bool RtpvRepairNackPending(PRTP_VIDEO_QUEUE queue);
// §VR-REPAIR-RTT（量測）：影像有應用層加密時，比佇列目前的幀號舊的封包在解密前就被丟掉、進不了佇列。VideoStream
// 丟掉之前把幀號交進來，讓「放棄之後多久才到齊」的量測以幀為單位數（分不出 block、也去不了重，數字只能當參考）。
void RtpvMeasLateFrame(PRTP_VIDEO_QUEUE queue, uint32_t frame);

// §VR-REPAIR-RTT（量測）：每次加封包前設定量測用的輸入（VideoStream 的接收迴圈與模擬器共用）。
// on＝協商了補包；nowUs＝這個封包到達的時刻；rttLoUs＝正在送影像的連線最近的最短往返時間（0＝不知道）
VIPLE_VR_INLINE void RtpvSetRepairMeas(PRTP_VIDEO_QUEUE queue, bool on, uint64_t nowUs, uint32_t rttLoUs) {
    queue->mlMeas = on;
    queue->mlMeasNowUs = on ? nowUs : 0;
    queue->mlMeasLoUs = on ? rttLoUs : 0;
}

// §VR-REPAIR-RTT：每次加封包前，把這個封包的決定（vrrrDecide 的結果）填進佇列（VideoStream 的接收迴圈與模擬器共用）。
// framePeriodUs＝串流的幀週期（1e6／fps，不夾）；ahead＝後面整幀沒到的幀要不要一起回報。
// 各條連線平常晚多久（mlLinkLagUs）由呼叫端在這之後、out->mlRepair 為真時另外填。
// 協商了補包就一定要同時呼叫 RtpvSetRepairMeas(on＝true)：保險看的「回報過還是放棄」是量測那一邊數的。
VIPLE_VR_INLINE void RtpvSetRepairDecision(PRTP_VIDEO_QUEUE queue, const VRRR_OUT* out, uint32_t framePeriodUs, bool ahead) {
    queue->mlHoldDual = out->mlHoldDual;
    queue->mlRepair = out->mlRepair;
    if (out->mlRepair) {
        queue->mlRepairRtoUs = out->mlRepairRtoUs;
    }
    queue->mlHoldMaxUs = out->mlHoldMaxUs;
    queue->mlRttMode = out->mlRttMode;
    if (out->mlRttMode) {
        queue->mlRepairEtaUs = out->etaUs;
        queue->mlRepairEtaTryUs = out->etaTryUs;
        queue->mlRepairEtaFastUs = out->etaFastUs;
        queue->mlHoldCapUs = out->capUs;
        queue->mlRttLoUs = out->loUs;
        queue->mlFramePeriodUs = framePeriodUs;
        queue->mlIdlePolicy = out->idlePolicy;
        queue->mlRttAhead = ahead;
    }
}

void RtpvInitializeQueue(PRTP_VIDEO_QUEUE queue);
void RtpvShutdownFeedback(void);  // §ABR-ADAPT：連線拆除時刪掉收包報告的鎖
void RtpvCleanupQueue(PRTP_VIDEO_QUEUE queue);

// §ABR-ADAPT：VrSend 取走已收齊的幀。回傳筆數（0＝沒有收齊的幀；dropped 留著等下一則有幀的報告）。
// out 已換成相對這一則第一筆的差值。baseTimeUs＝第一筆「最後一個封包到達」的低 32 位元。
// dropped＝上次取走之後放棄的幀數，這次清成 0。佇列指標由 RtpvInitializeQueue 登記（VideoStream 的 rtpQueue 是 static）。
int rtpvTakeFrameFeedback(VIPLE_VR_FRAME_FEEDBACK_REC* out, int maxRecs,
                          uint32_t* baseFrame, uint32_t* baseTimeUs, uint16_t* dropped);
int RtpvAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry);
uint32_t RtpvGetCurrentFrameNumber(PRTP_VIDEO_QUEUE queue);
void RtpvSubmitQueuedPackets(PRTP_VIDEO_QUEUE queue);
