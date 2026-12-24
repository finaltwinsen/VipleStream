#include "Limelight-internal.h"
#include "VrMultiLink.h"
#include "StreamGuards.h"
#include "OpeningIdrRetry.h"

#ifdef VIPLE_MPQUIC
#include "QuicTransport.h"
#endif

// Uncomment to test 3 byte Annex B start sequences with GFE
//#define FORCE_3_BYTE_START_SEQUENCES

// §VIDEO-REASM-CAP（上游 bf71226）：一張幀重組後的大小上限，與協商的碼率無關。
// DECODE_UNIT.fullLength 是 int，上限要遠低於 INT_MAX。這是單一 NAL chain 的上限，不是解碼佇列的總量。
// 本地調整：上游固定 32 MiB；這裡取 max(32 MiB, 線路格式能送的最大幀)。RtpVideoQueue 只交出整幀
// （PyroWave 搶救的部分幀更小），一幀最多 4 個 FEC block、每個 block 的封包序號是 10 bit（≤1024 個），
// 每個封包的負載不超過 packetSize，所以合法幀不會超過 4 × 1024 × packetSize。packetSize 1392 時是
// 約 5.4 MiB，下限 32 MiB 起作用；自訂的大封包（> 8 KiB）才會把上限往上推。
#define MAX_VIDEO_REASSEMBLED_FRAME_SIZE_FLOOR (32 * 1024 * 1024)
#define MAX_VIDEO_REASSEMBLED_FRAME_SIZE_CEIL (512 * 1024 * 1024)
#define MAX_VIDEO_FEC_BLOCKS_PER_FRAME 4
#define MAX_VIDEO_PACKETS_PER_FEC_BLOCK 1024
// 每幀的片段數上限，零長度或極小的封包也不會讓清單無限增長
#define MAX_VIDEO_REASSEMBLED_FRAGMENTS 65536u

static int maxReassembledFrameSize = MAX_VIDEO_REASSEMBLED_FRAME_SIZE_FLOOR;

static int computeMaxReassembledFrameSize(int pktSize) {
    int64_t wireMax = (int64_t)MAX_VIDEO_FEC_BLOCKS_PER_FRAME * MAX_VIDEO_PACKETS_PER_FEC_BLOCK *
                      (int64_t)(pktSize > 0 ? pktSize : 0);

    if (wireMax < MAX_VIDEO_REASSEMBLED_FRAME_SIZE_FLOOR) {
        return MAX_VIDEO_REASSEMBLED_FRAME_SIZE_FLOOR;
    }
    if (wireMax > MAX_VIDEO_REASSEMBLED_FRAME_SIZE_CEIL) {
        return MAX_VIDEO_REASSEMBLED_FRAME_SIZE_CEIL;
    }
    return (int)wireMax;
}

static inline bool canAppendVideoFrameFragment(int currentLength, int fragmentLength,
                                               unsigned int fragmentCount, int maxFrameSize) {
    return currentLength >= 0 &&
           currentLength <= maxFrameSize &&
           fragmentLength > 0 &&
           fragmentLength <= maxFrameSize - currentLength &&
           fragmentCount < MAX_VIDEO_REASSEMBLED_FRAGMENTS;
}

// 後續封包（非 SOF）必須屬於已經看到 SOF 的那一幀；上一幀還沒結束又來一個 SOF 也不合法。
// RtpVideoQueue 一次交出一整幀（或以 SOF 開頭、強制 EOF 結尾的 PyroWave 部分幀），合法串流兩條都成立。
static inline bool isValidVideoFramePacket(bool firstPacket, bool decodingFrame,
                                           uint32_t frameIndex, uint32_t nextFrameNumber) {
    return firstPacket ? !decodingFrame
                       : decodingFrame && frameIndex == nextFrameNumber;
}

static PLENTRY nalChainHead;
static PLENTRY nalChainTail;
static int nalChainDataLength;
static unsigned int nalChainFragmentCount;

static unsigned int nextFrameNumber;
static unsigned int startFrameNumber;
static bool waitingForNextSuccessfulFrame;
static bool waitingForIdrFrame;
static bool waitingForRefInvalFrame;
static unsigned int lastPacketInStream;
static bool decodingFrame;
static int frameType;
static uint16_t lastPacketPayloadLength;
static bool strictIdrFrameWait;
static uint64_t syntheticPtsBaseUs;
static uint16_t frameHostProcessingLatency;
static uint64_t firstPacketReceiveTimeUs;
static uint64_t firstPacketPresentationTime;
static uint32_t firstPacketRtpTimestamp;
static bool dropStatePending;
static bool idrFrameProcessed;
static bool currentFrameIsPartial;
// §VR：VR session 解析 0x81 header 的 VR 欄位；recovery=intra 時掉幀不等 IDR／RFI
static bool vrSession;
static bool vrIntraRecovery;
// §VR-AV1-LOSS：server 回了 lossHold=1（VrFlags 帶 VIPLE_VR_SF_LOSS_HOLD）。掉幀照樣回報 LOSS，但在 IDR 到達之前
// 不把幀送進 decoder：AV1 缺參考的幀解出來是壞的，還會留在 decoder 的參考裡（頭盔上會一路花到場次結束，
// intra refresh 波洗不掉），host 對這種場次的 LOSS 一律以 IDR 回應。只在 VideoRecv 執行緒讀寫。
static bool vrLossHold;
static bool vrHoldActive;           // 正在停送（等 host 的 IDR）
static uint64_t vrHoldSinceMs;
static uint32_t vrHoldFirstFrame;   // 這一輪第一張被扣下的幀
static uint32_t vrHoldWithheld;     // 這一輪扣下幾張
static uint32_t vrHoldEvents, vrHoldTotalWithheld, vrHoldMaxMs;  // 整場統計（(final) 行）
// §VR-AV1-RFI：server 回了 holdRfi=1：網路丟幀造成的停送，也可以由「作廢參考之後的第一張」（幀標頭 frameType=5）結束。
// 它只參考丟幀之前、decoder 確實解過的那張，所以扣下的幀不影響它。
static bool vrHoldRfi;
// 這一輪一定要等真的 IDR：decoder 自己回報過錯誤、整批清掉過佇列，或重新來過——它手上的參考不能算數。
// decoder 那邊的執行緒會設，VideoRecv 執行緒在收齊一張 IDR 時清掉
static volatile bool vrHoldIdrOnly;
static bool frameVrResume;          // 目前這一幀就是結束停送的 frameType=5
static VIPLE_VR_FRAME_META frameVrMeta;  // 目前這一幀（第一個封包解析、reassemble 時帶出）

// §K.10 diag: dropFrameState 呼叫次數（移到頂部避免前向參照）
static unsigned int dropFrameCallCount = 0;

// §FRZ-WATCHDOG (2026-07-06 凍結事故)：最近一次完整幀產出時刻與幀號
// 重對齊旗標。VideoStream 的斷糧 watchdog 使用；兩者皆只在 VideoRecv
// 執行緒觸碰，無競爭。
static uint64_t lastQueuedFrameTimeUs;
static bool resyncFrameNumberPending;

#define DR_CLEANUP -1000

#define CONSECUTIVE_DROP_LIMIT 120
static unsigned int consecutiveFrameDrops;

// §IDR-RETRY：等 IDR 期間的計時重試。原本送出一次請求後，要等連續丟滿 CONSECUTIVE_DROP_LIMIT 張
// （60 fps 是 2 秒）才再要一次；請求或 IDR 本身丟了就白等。改成距離上一次請求（任何來源，
// 時刻由 ControlStream 的 LiRequestIdrFrame 記）300 ms 沒等到 IDR 就再要一次，之後 600、1200 ms，
// 到 1200 ms 封頂；等到 IDR 重置。限流仍在 host（冷卻與延後補送），這裡保證的是計時重試之間
// 至少隔 IDR_RETRY_FIRST_MS。
// §IDR-RETRY-RTT：間隔另外有一個跟著控制通道往返時間走的下限 2×rtt＋100 ms（rtt 封頂 IDR_RETRY_RTT_CAP_MS）。
// 請求上行、IDR 下行各半趟，300 ms 內 IDR 根本到不了時重試只會讓 host 多送一張（新版 host 是延後補送，
// 一樣多一張）。rtt ≤ 100 ms 時下限不超過 300 ms，行為和原本完全相同；所有來源都沒有樣本時
// （見下面 §IDR-RETRY-RTT-FB）也是原本的 300／600／1200。下限是 rtt 的連續函數（ENet 的 rtt 本身是平滑值），沒有開關、不需要遲滯；
// 封頂 4000 ms 和 §FRZ-WD-RTT 同一個值，下限最多 8100 ms，那時 watchdog（最長 8 秒）本來就會接手。
// §IDR-RETRY-RTT-FB：ENet 的 rtt 拿不到（ENet 斷線或重連、控制改走 QUIC）時依序改用：多連線控制 PONG 的
// rtt（vrmlCtrlRttMs，只算已確認的連線）→ QUIC 目前 active 路徑裡最小的 smoothed rtt（取最小，避免壞掉那條
// 膨脹的值把重試拖到好幾秒）→ 這一場最後一個有效值（等 IDR 與 §FRZ-WD-RTT 的 watchdog 檢查時記，都沒跑過就沒有）。
// 都沒有才是原本的 300／600／1200。LiGetEstimatedRttInfo 的語意不動。
// §REVIEW-1120：這條後備鏈改成 vipleRecoveryRtt()（Limelight-internal.h），§FRZ-WD-RTT 的 watchdog 與連續丟幀上限的
// 後備請求也用它，三處對 RTT 的看法一致（原本 watchdog 只看 ENet，ENet 重連期間退回 2000／1000 ms）。
// 只在「等 IDR 中又收到一張完整幀」時檢查（跟第一次請求同一個時機：網路還通才要，
// 不在斷線時堆請求）；完全沒有完整幀時由 §FRZ-WATCHDOG 與「no video packets」那條路負責。
// VR session 不走這裡（它有自己的 LOSS／REFRESH 狀態機與逾時），PyroWave 每幀都是 intra 也不走。
// 狀態只在 VideoRecv 執行緒讀寫。
#define IDR_RETRY_FIRST_MS 300
#define IDR_RETRY_MAX_MS 1200
#define IDR_RETRY_RTT_CAP_MS 4000
static bool idrRetryTracking;         // 這一輪等待已經開始計時
static uint32_t idrRetryWaitStartMs;  // 這一輪等待第一次檢查的時刻（上一輪留下的請求時刻不算數）
static unsigned int idrRetryCount;    // 這一輪等待已經計時重試幾次
static uint32_t idrRetryLastRttMs;    // §IDR-RETRY-RTT-FB：這一場最後一個有效 rtt（0＝還沒有）；init 歸零

// §IDR-RETRY-OPEN：RtpVideoQueue.c 的接收 heartbeat（逾時／封包到達）會呼叫這裡。不經 Limelight-internal.h
// 宣告，改由 initializeVideoDepacketizer 註冊；沒連 depacketizer 的佇列測試 hook 是空的。
void RtpvSetOpeningPollHook(void (*hook)(bool gotPacket));
static bool openingPollArmed;
static bool openingPollSeen;
static bool openingPacketSeen;  // 這一場已經收到過影像封包
static uint32_t openingPollLastMs;

static bool idrRetryApplies(void) {
    return !vrSession && !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE);
}

// 等到 IDR（或重新初始化）：下一輪等待從 300 ms 重新開始
static void idrRetryReset(void) {
    idrRetryTracking = false;
    idrRetryCount = 0;
}

// §IDR-RETRY-RTT-FB：取重試下限用的 rtt。回傳來源標籤（log 用），都拿不到回 NULL。
// 只在 VideoRecv 執行緒呼叫（idrRetryLastRttMs 不加鎖）：IDR 重試、連續丟幀上限、§FRZ-WD-RTT 都在這條執行緒
const char* vipleRecoveryRtt(uint64_t nowMs, uint32_t* rttMs) {
    int linkRtt;

    if (LiGetEstimatedRttInfo(rttMs, NULL)) {
        // §RTT-LINK-MIN（2026-12-06）：ENet 的平滑 RTT 會被出口被掐過之後遲到的舊 ACK 拖住幾十秒，多連線有已確認的
        // PONG RTT 時取較小的那個（StreamGuards.h）
        const uint32_t enetRtt = *rttMs;
        *rttMs = sgRecoveryRttMin(enetRtt, vrmlCtrlRttMsAt(nowMs));
        idrRetryLastRttMs = *rttMs > 0 ? *rttMs : 1;
        return *rttMs < enetRtt ? "link" : "enet";
    }
    linkRtt = vrmlCtrlRttMsAt(nowMs);
    if (linkRtt >= 0) {
        *rttMs = (uint32_t)linkRtt;
        idrRetryLastRttMs = *rttMs > 0 ? *rttMs : 1;
        return "link";
    }
#ifdef VIPLE_MPQUIC
    // quicGetSubflowStats 不加鎖（跟 overlay 的讀法相同），這裡刻意不拿 picoquicMutex：IO 執行緒處理封包時會長時間
    // 持有它，VideoRecv 等鎖會卡收包；而且 teardown 會刪掉這個 mutex。不加鎖也安全：subflows[] 是 g_ctx 裡的固定陣列
    // （不會被釋放，subflowCount 不超過 QUIC_MAX_SUBFLOWS）；rttMs／active 是對齊的 32 位元與 bool，單一指令讀寫；
    // name 的最後一個位元組永遠是 0（新增時先 memset 再有長度上限地複製、移除時整筆結構複製），兩邊 buffer 都是
    // LC_NETIF_MAX_NAME，非 MSVC 的 strlen＋strcpy 不會越界。最壞是 slot 正在新增／回收時讀到舊的或別條路徑的 rtt，
    // 只影響這一次的重試下限，下一輪就更新
    if (quicIsConnected()) {
        QUIC_SUBFLOW_STATS st[QUIC_MAX_SUBFLOWS];
        float best = -1.0f;
        int n = quicGetSubflowStats(st, QUIC_MAX_SUBFLOWS);
        int i;

        for (i = 0; i < n; i++) {
            if (st[i].active && st[i].rttMs > 0.0f && (best < 0.0f || st[i].rttMs < best)) {
                best = st[i].rttMs;
            }
        }
        if (best > 0.0f) {
            *rttMs = (uint32_t)(best + 0.5f);
            idrRetryLastRttMs = *rttMs > 0 ? *rttMs : 1;
            return "quic";
        }
    }
#endif
    if (idrRetryLastRttMs > 0) {
        *rttMs = idrRetryLastRttMs;
        return "cached";
    }
    return NULL;
}

// 等 IDR 中、收到一張（要丟掉的）完整幀時呼叫。nowMs 是 PltGetMillis()
static void idrRetryPoll(uint64_t nowMs, uint32_t frameIndex) {
    uint32_t now32 = (uint32_t)nowMs;
    uint32_t baseMs;
    uint32_t lastReqMs = 0;
    uint32_t intervalMs;
    uint32_t rttMs = 0;
    const char* rttSrc;

    if (!idrRetryApplies()) {
        return;
    }

    if (!idrRetryTracking) {
        idrRetryTracking = true;
        idrRetryWaitStartMs = now32;
        idrRetryCount = 0;
    }

    // 基準＝這一輪等待開始之後的最近一次請求；這一輪還沒人要過就從等待開始起算
    baseMs = oidrBaseMs(idrRetryWaitStartMs, idrRequestLastTimeMs(&lastReqMs), lastReqMs);

    // §IDR-RETRY-RTT：往返時間的下限（ENet 是無鎖快照，這個執行緒可以讀；§FRZ-WD-RTT 也在同一條執行緒讀；
    // 後備來源見 vipleRecoveryRtt）
    rttSrc = vipleRecoveryRtt(nowMs, &rttMs);
    if (rttSrc != NULL && rttMs > IDR_RETRY_RTT_CAP_MS) {
        rttMs = IDR_RETRY_RTT_CAP_MS;
    }
    intervalMs = oidrIntervalMs(idrRetryCount, rttSrc != NULL, rttMs);

    // 有號比較：別的執行緒剛寫進來的請求時刻可能比 now32 晚 1 ms
    if (!oidrDue(now32, baseMs, idrRetryCount, rttSrc != NULL, rttMs)) {
        return;
    }

    idrRetryCount++;
    Limelog("[VIPLE-DEPACK] §IDR-RETRY: no IDR %u ms after last request — retry #%u (interval %u ms, frame %u, rtt %d ms %s)\n",
            (unsigned int)(now32 - baseMs), idrRetryCount, (unsigned int)intervalMs, (unsigned int)frameIndex,
            rttSrc != NULL ? (int)rttMs : -1, rttSrc != NULL ? rttSrc : "none");
    LiRequestIdrFrame();
}

// §IDR-RETRY-OPEN：開場還沒解出任何一張、又正在等 IDR 時，由 RtpVideoQueue.c 的 heartbeat 呼叫。
// 送出的規則完全沿用 idrRetryPoll（§IDR-RETRY 的 300／600／1200 與 RTT 下限）；正常開場在第一個
// 間隔內收到 IDR NAL（waitingForIdrFrame 變 false）或解碼成功（idrFrameProcessed 變 true）就不再輪詢。
// 最多每 10 ms 檢查一次，QUIC 每 1 ms 的輪詢不會常駐讀時鐘。
// 收到第一個影像封包才開始計時：主機開擷取與編碼常常超過 300 ms，還沒開始送就要關鍵幀，只會讓慢線路的開場多一張大圖。
static void videoDepacketizerOpeningPoll(bool gotPacket) {
    uint32_t nowMs;

    if (gotPacket) {
        openingPacketSeen = true;
    }
    if (!openingPollArmed || !openingPacketSeen) {
        return;
    }
    if (!oidrShouldPoll(idrRetryApplies(), idrFrameProcessed, waitingForIdrFrame)) {
        return;
    }
    nowMs = (uint32_t)PltGetMillis();
    if (openingPollSeen && (uint32_t)(nowMs - openingPollLastMs) < 10u) {
        return;
    }
    openingPollSeen = true;
    openingPollLastMs = nowMs;
    idrRetryPoll(nowMs, nextFrameNumber);
}

// 連續丟幀上限（後備）要送之前問：是不是剛剛才要過。是的話這一次不送，免得跟計時重試成對送出。
// §REVIEW-1120：「剛剛」＝IDR_RETRY_FIRST_MS 與 §IDR-RETRY-RTT 的下限 2×rtt＋100 取大的（rtt 來源同計時重試）。
// 原本固定 300 ms：往返 600 ms 時計時重試要等 1300 ms，後備請求卻每 0.5～1 秒（120 幀）就再要一張。
static bool idrRetryRequestedRecently(uint32_t* agoMs, uint32_t* windowMs) {
    const uint64_t nowMs = PltGetMillis();
    uint32_t lastReqMs;
    uint32_t ago;
    uint32_t rttMs = 0;
    uint32_t win = IDR_RETRY_FIRST_MS;

    *windowMs = win;
    if (!idrRetryApplies() || !idrRequestLastTimeMs(&lastReqMs)) {
        return false;
    }

    ago = (uint32_t)nowMs - lastReqMs;
    if ((int32_t)ago < 0) {
        ago = 0;
    }
    if (vipleRecoveryRtt(nowMs, &rttMs) != NULL) {
        const uint32_t floorMs = 2 * (rttMs > IDR_RETRY_RTT_CAP_MS ? IDR_RETRY_RTT_CAP_MS : rttMs) + 100;
        if (floorMs > win) {
            win = floorMs;
        }
    }
    *agoMs = ago;
    *windowMs = win;
    return ago < win;
}

static LINKED_BLOCKING_QUEUE decodeUnitQueue;

typedef struct _BUFFER_DESC {
    char* data;
    unsigned int offset;
    unsigned int length;
} BUFFER_DESC, *PBUFFER_DESC;

typedef struct _LENTRY_INTERNAL {
    LENTRY entry;
    void* allocPtr;
} LENTRY_INTERNAL, *PLENTRY_INTERNAL;

#define H264_NAL_TYPE(x) ((x) & 0x1F)
#define HEVC_NAL_TYPE(x) (((x) & 0x7E) >> 1)

#define H264_NAL_TYPE_SEI 6
#define H264_NAL_TYPE_SPS 7
#define H264_NAL_TYPE_PPS 8
#define H264_NAL_TYPE_AUD 9
#define H264_NAL_TYPE_FILLER 12
#define HEVC_NAL_TYPE_VPS 32
#define HEVC_NAL_TYPE_SPS 33
#define HEVC_NAL_TYPE_PPS 34
#define HEVC_NAL_TYPE_AUD 35
#define HEVC_NAL_TYPE_FILLER 38
#define HEVC_NAL_TYPE_SEI 39

// Init
void initializeVideoDepacketizer(int pktSize) {
    // §K.10 fix: QUIC 1ms 輪詢在解碼器初始化期間可瞬間灌入大量幀。
    // 原本 capacity=15 → overflow → IDR wait 死循環。
    // 240 幀 ≈ 4s @60fps / 8s @30fps，足以吸收 Vulkan 解碼器
    // 首幀初始化延遲（可達 200-500ms），之後解碼器追上後
    // 佇列自然排水。ring buffer (4096 entries ≈ 5s) 不做背壓，
    // 避免 ring 溢出導致的幀丟失。
    LbqInitializeLinkedBlockingQueue(&decodeUnitQueue, 240);

    maxReassembledFrameSize = computeMaxReassembledFrameSize(pktSize);  // §VIDEO-REASM-CAP
    nalChainFragmentCount = 0;
    nextFrameNumber = 1;
    startFrameNumber = 0;
    waitingForNextSuccessfulFrame = false;
    waitingForIdrFrame = true;
    waitingForRefInvalFrame = false;
    lastPacketInStream = UINT32_MAX;
    decodingFrame = false;
    syntheticPtsBaseUs = 0;
    frameHostProcessingLatency = 0;
    firstPacketReceiveTimeUs = 0;
    firstPacketPresentationTime = 0;
    firstPacketRtpTimestamp = 0;
    lastPacketPayloadLength = 0;
    dropStatePending = false;
    idrFrameProcessed = false;
    vrSession = (VrFlags & VIPLE_VR_SF_ENABLED) != 0;
    vrIntraRecovery = vrSession && (VrFlags & VIPLE_VR_SF_RECOVERY_INTRA) != 0;
    vrLossHold = vrIntraRecovery && (VrFlags & VIPLE_VR_SF_LOSS_HOLD) != 0;
    vrHoldRfi = vrLossHold && (VrFlags & VIPLE_VR_SF_HOLD_RFI) != 0;
    vrHoldIdrOnly = false;
    frameVrResume = false;
    vrHoldActive = false;
    vrHoldSinceMs = 0;
    vrHoldFirstFrame = 0;
    vrHoldWithheld = 0;
    vrHoldEvents = vrHoldTotalWithheld = vrHoldMaxMs = 0;
    memset(&frameVrMeta, 0, sizeof(frameVrMeta));
    // §VR：recovery=intra 時第一個 IDR 之後不再嚴格等 IDR（掉幀改送 LOSS）
    currentFrameIsPartial = false;
    strictIdrFrameWait = !isReferenceFrameInvalidationEnabled() && !vrIntraRecovery && !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE);
    dropFrameCallCount = 0;
    lastQueuedFrameTimeUs = 0;          // §FRZ-WATCHDOG
    resyncFrameNumberPending = false;   // §FRZ-WATCHDOG
    idrRetryReset();                    // §IDR-RETRY
    idrRetryLastRttMs = 0;              // §IDR-RETRY-RTT-FB：上一場的 rtt 不沿用
    openingPollArmed = true;            // §IDR-RETRY-OPEN
    openingPollSeen = false;
    openingPacketSeen = false;
    openingPollLastMs = 0;
    RtpvSetOpeningPollHook(videoDepacketizerOpeningPoll);
    Limelog("[VIPLE-DEPACK] init: strictIdrFrameWait=%d (RFI %s%s%s)\n",
            (int)strictIdrFrameWait,
            isReferenceFrameInvalidationEnabled() ? "enabled" : "disabled",
            vrIntraRecovery ? ", VR recovery=intra" : (vrSession ? ", VR recovery=idr" : ""),
            vrHoldRfi ? ", loss hold (IDR or RFI)" : (vrLossHold ? ", loss hold" : ""));
}

// §VR-AV1-LOSS：開始停送（已經在停送就沿用這一輪）。LOSS 由呼叫端回報。
static void vrLossHoldBegin(uint32_t frameIndex) {
    if (!vrLossHold || vrHoldActive) {
        return;
    }
    vrHoldActive = true;
    vrHoldSinceMs = PltGetMillis();
    vrHoldFirstFrame = frameIndex;
    vrHoldWithheld = 0;
    vrHoldEvents++;
    Limelog("[VIPLE-VR-LOSS] hold begin f=%u: nothing goes to the decoder until the next IDR%s\n", frameIndex,
            vrHoldRfi ? " or RFI frame" : "");
}

// §VR-AV1-LOSS：這一幀可以送進 decoder 了（它就是等的那張 IDR，或 §VR-AV1-RFI 作廢參考之後的第一張）：停送結束
static void vrLossHoldEnd(uint32_t recoveryFrame, const char* kind) {
    uint32_t tookMs;

    if (!vrHoldActive) {
        return;
    }
    vrHoldActive = false;
    tookMs = (uint32_t)(PltGetMillis() - vrHoldSinceMs);
    vrHoldTotalWithheld += vrHoldWithheld;
    if (tookMs > vrHoldMaxMs) {
        vrHoldMaxMs = tookMs;
    }
    Limelog("[VIPLE-VR-LOSS] hold end: %s f=%u after %u ms, %u frames withheld (from f=%u)\n",
            kind, recoveryFrame, tookMs, vrHoldWithheld, vrHoldFirstFrame);
}

// §VR-AV1-LOSS：decoder 回報錯誤（LiReportVrLoss）時由別的執行緒呼叫。和 requestDecoderRefresh 一樣只設旗標，
// 由接收執行緒在下一個幀邊界處理（dropFrameState 會進入停送）；LOSS 由呼叫端回報。
void videoDepacketizerHoldForIdr(void) {
    if (vrLossHold) {
        vrHoldIdrOnly = true;  // §VR-AV1-RFI：decoder 出過錯，它的參考不能算數，只認 IDR
        dropStatePending = true;
    }
}

// Free the NAL chain
static void cleanupFrameState(void) {
    PLENTRY_INTERNAL lastEntry;

    while (nalChainHead != NULL) {
        lastEntry = (PLENTRY_INTERNAL)nalChainHead;
        nalChainHead = lastEntry->entry.next;
        free(lastEntry->allocPtr);
    }

    nalChainTail = NULL;

    nalChainDataLength = 0;
    nalChainFragmentCount = 0;
}

// Cleanup frame state and set that we're waiting for an IDR Frame
// caller 參數用於診斷記錄（傳入 __LINE__）
static void dropFrameStateFrom(int caller) {
    // This may only be called at frame boundaries
    LC_ASSERT(!decodingFrame);

    // We're dropping frame state now
    // §REVIEW-1215 R082：不成立——這裡會清掉 decoder 執行緒剛用 videoDepacketizerHoldForIdr 設的旗標，但不會漏掉停送：
    // 那個要求只在 vrLossHold 的場次才設，而這一次呼叫在 vrLossHold 下一定進入等 IDR（下面的 holdForIdr／!idrFrameProcessed）
    dropStatePending = false;

    bool wasWaiting = waitingForIdrFrame;
    // §VR-AV1-LOSS：lossHold 的場次，第一張 IDR 之後任何丟幀都等 IDR（回報仍走 LOSS，見 reportFrameLossToHost）
    bool holdForIdr = vrLossHold && idrFrameProcessed;
    // §REVIEW-1223 U1（上游 be43885）：丟掉的是組到一半的 IDR，作廢參考救不回來，直接等下一張 IDR。
    // intra refresh 與 PyroWave 的場次本來就不靠 IDR 恢復，照舊
    bool droppingIdr = nalChainHead != NULL && frameType == FRAME_TYPE_IDR && !vrIntraRecovery &&
                       !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE);
    bool willWaitIdr = (strictIdrFrameWait || !idrFrameProcessed || waitingForIdrFrame || holdForIdr || droppingIdr);

    if (willWaitIdr) {
        waitingForIdrFrame = true;
        // 本來就在等 IDR（開場、app 要求重新整理、解碼佇列溢位）的不算停送：那些等待和 lossHold 無關，
        // 算進去的話 log 與統計分不出哪幾次是丟幀造成的
        if (holdForIdr && !wasWaiting) {
            vrLossHoldBegin(nextFrameNumber);
        }
    }
    else if (!vrIntraRecovery && !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE)) {
        waitingForRefInvalFrame = true;
    }
    // §VR：recovery=intra 不等 RFI 幀——server 以 intra refresh 恢復，後續幀照常送進 decoder

    // Count the number of consecutive frames dropped
    consecutiveFrameDrops++;

    // §K.10 diag: 每 30 次或狀態翻轉時記錄
    dropFrameCallCount++;
    if (dropFrameCallCount <= 5 || (dropFrameCallCount % 30) == 0 || (!wasWaiting && willWaitIdr)) {
        Limelog("[VIPLE-DEPACK] dropFrameState #%u from L%d: strict=%d idrProc=%d wasWait=%d → idr=%d rfi=%d consec=%u\n",
                dropFrameCallCount, caller,
                (int)strictIdrFrameWait, (int)idrFrameProcessed,
                (int)wasWaiting, (int)waitingForIdrFrame, (int)waitingForRefInvalFrame,
                consecutiveFrameDrops);
    }

    // If we reach our limit, immediately request an IDR frame and reset
    if (consecutiveFrameDrops == CONSECUTIVE_DROP_LIMIT) {
        uint32_t idrAgoMs = 0;
        uint32_t idrWindowMs = 0;

        // Restart the count
        consecutiveFrameDrops = 0;

        // Request an IDR frame
        waitingForIdrFrame = true;

        // §IDR-RETRY：次數上限留著當後備（沒有完整幀進來時計時重試不會跑）。
        // 重試間隔的下限內（300 ms 或 2×rtt＋100）已經要過就不再送：計時重試會接手，兩條路不成對送出。
        if (idrRetryRequestedRecently(&idrAgoMs, &idrWindowMs)) {
            Limelog("Reached consecutive drop limit (IDR requested %u ms ago, within %u ms, not requesting again)\n",
                    (unsigned int)idrAgoMs, (unsigned int)idrWindowMs);
        }
        else {
            Limelog("Reached consecutive drop limit\n");
            LiRequestIdrFrame();
        }
    }

    cleanupFrameState();
}
#define dropFrameState() dropFrameStateFrom(__LINE__)

// 丟掉一幀之後向 host 要恢復點（呼叫前已經 dropFrameState）。
// §VR-AV1-LOSS：lossHold 的場次雖然在等 IDR，仍然走 VR 的 LOSS（每條連線各送一份、host 調高 FEC、以 IDR 回應），
// 不走一般的 IDR 請求——那只經 ENet，鏈路變弱時會掉。第一張 IDR 之前沒有東西可回報，照舊要 IDR。
static void reportFrameLossToHost(uint32_t firstLost, uint32_t lastLost) {
    if (waitingForIdrFrame && !(vrLossHold && idrFrameProcessed)) {
        LiRequestIdrFrame();
    }
    else {
        connectionDetectedFrameLoss(firstLost, lastLost);
    }
}

// Cleanup the list of decode units
static void freeDecodeUnitList(PLINKED_BLOCKING_QUEUE_ENTRY entry) {
    PLINKED_BLOCKING_QUEUE_ENTRY nextEntry;

    while (entry != NULL) {
        nextEntry = entry->flink;

        // Complete this with a failure status
        LiCompleteVideoFrame(entry->data, DR_CLEANUP);

        entry = nextEntry;
    }
}

void stopVideoDepacketizer(void) {
    LbqSignalQueueShutdown(&decodeUnitQueue);
}

// Cleanup video depacketizer and free malloced memory
void destroyVideoDepacketizer(void) {
    if (vrLossHold) {
        // §VR-AV1-LOSS：整場停送了幾次、扣下幾張、最長一次多久
        Limelog("[VIPLE-VR-LOSS] (final) hold events=%u withheld=%u maxMs=%u%s\n",
                vrHoldEvents, vrHoldTotalWithheld + (vrHoldActive ? vrHoldWithheld : 0), vrHoldMaxMs,
                vrHoldActive ? " (ended while holding)" : "");
    }
    freeDecodeUnitList(LbqDestroyLinkedBlockingQueue(&decodeUnitQueue));
    cleanupFrameState();
    openingPollArmed = false;           // §IDR-RETRY-OPEN：收場後 heartbeat 不再碰 depacketizer
    RtpvSetOpeningPollHook(NULL);
}

// NB: This function also ensures an additional byte for the NALU type exists after the start sequence
static bool getAnnexBStartSequence(PBUFFER_DESC current, PBUFFER_DESC startSeq) {
    // We must not get called for other codecs
    LC_ASSERT(NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265));

    if (current->length <= 3) {
        return false;
    }

    if (current->data[current->offset] == 0 &&
        current->data[current->offset + 1] == 0) {
        if (current->data[current->offset + 2] == 0) {
            if (current->length > 4 && current->data[current->offset + 3] == 1) {
                // Frame start
                if (startSeq != NULL) {
                    startSeq->data = current->data;
                    startSeq->offset = current->offset;
                    startSeq->length = 4;
                }
                return true;
            }
        }
        else if (current->data[current->offset + 2] == 1) {
            // NAL start
            if (startSeq != NULL) {
                startSeq->data = current->data;
                startSeq->offset = current->offset;
                startSeq->length = 3;
            }
            return true;
        }
    }

    return false;
}

void validateDecodeUnitForPlayback(PDECODE_UNIT decodeUnit) {
    // Frames must always have at least one buffer
    LC_ASSERT(decodeUnit->bufferList != NULL);
    LC_ASSERT(decodeUnit->fullLength != 0);

    // Validate the buffers in the frame
    if (decodeUnit->frameType == FRAME_TYPE_IDR) {
        // IDR frames always start with codec configuration data
        if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
            // H.264 IDR frames should have an SPS, PPS, then picture data
            LC_ASSERT_VT(decodeUnit->bufferList->bufferType == BUFFER_TYPE_SPS);
            LC_ASSERT_VT(decodeUnit->bufferList->next != NULL);
            LC_ASSERT_VT(decodeUnit->bufferList->next->bufferType == BUFFER_TYPE_PPS);
            LC_ASSERT_VT(decodeUnit->bufferList->next->next != NULL);
        }
        else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
            // HEVC IDR frames should have an VPS, SPS, PPS, then picture data
            LC_ASSERT_VT(decodeUnit->bufferList->bufferType == BUFFER_TYPE_VPS);
            LC_ASSERT_VT(decodeUnit->bufferList->next != NULL);
            LC_ASSERT_VT(decodeUnit->bufferList->next->bufferType == BUFFER_TYPE_SPS);
            LC_ASSERT_VT(decodeUnit->bufferList->next->next != NULL);
            LC_ASSERT_VT(decodeUnit->bufferList->next->next->bufferType == BUFFER_TYPE_PPS);
            LC_ASSERT_VT(decodeUnit->bufferList->next->next->next != NULL);
        }
        else if (NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_PYROWAVE)) {
            // We don't parse the AV1 bitstream
            LC_ASSERT_VT(decodeUnit->bufferList->bufferType == BUFFER_TYPE_PICDATA);
        }
        else {
            LC_ASSERT(false);
        }
    }
    else {
        LC_ASSERT(decodeUnit->frameType == FRAME_TYPE_PFRAME);

        // P frames always start with picture data
        LC_ASSERT(decodeUnit->bufferList->bufferType == BUFFER_TYPE_PICDATA);

        // We must not dequeue a P frame before an IDR frame has been successfully processed
        LC_ASSERT(idrFrameProcessed);
    }
}

bool LiWaitForNextVideoFrame(VIDEO_FRAME_HANDLE* frameHandle, PDECODE_UNIT* decodeUnit) {
    PQUEUED_DECODE_UNIT qdu;

    int err = LbqWaitForQueueElement(&decodeUnitQueue, (void**)&qdu);
    if (err != LBQ_SUCCESS) {
        return false;
    }

    validateDecodeUnitForPlayback(&qdu->decodeUnit);

    *frameHandle = qdu;
    *decodeUnit = &qdu->decodeUnit;
    return true;
}

bool LiPollNextVideoFrame(VIDEO_FRAME_HANDLE* frameHandle, PDECODE_UNIT* decodeUnit) {
    PQUEUED_DECODE_UNIT qdu;

    int err = LbqPollQueueElement(&decodeUnitQueue, (void**)&qdu);
    if (err != LBQ_SUCCESS) {
        return false;
    }

    validateDecodeUnitForPlayback(&qdu->decodeUnit);

    *frameHandle = qdu;
    *decodeUnit = &qdu->decodeUnit;
    return true;
}

bool LiPeekNextVideoFrame(PDECODE_UNIT* decodeUnit) {
    PQUEUED_DECODE_UNIT qdu;

    int err = LbqPeekQueueElement(&decodeUnitQueue, (void**)&qdu);
    if (err != LBQ_SUCCESS) {
        return false;
    }

    validateDecodeUnitForPlayback(&qdu->decodeUnit);

    *decodeUnit = &qdu->decodeUnit;
    return true;
}

void LiWakeWaitForVideoFrame(void) {
    LbqSignalQueueUserWake(&decodeUnitQueue);
}

// Cleanup a decode unit by freeing the buffer chain and the holder
void LiCompleteVideoFrame(VIDEO_FRAME_HANDLE handle, int drStatus) {
    PQUEUED_DECODE_UNIT qdu = handle;
    PLENTRY_INTERNAL lastEntry;

    if (drStatus == DR_NEED_IDR) {
        Limelog("Requesting IDR frame on behalf of DR\n");
        requestDecoderRefresh();
    }
    else if (drStatus == DR_OK && qdu->decodeUnit.frameType == FRAME_TYPE_IDR) {
        // Remember that the IDR frame was processed. We can now use
        // reference frame invalidation.
        idrFrameProcessed = true;
    }

    while (qdu->decodeUnit.bufferList != NULL) {
        lastEntry = (PLENTRY_INTERNAL)qdu->decodeUnit.bufferList;
        qdu->decodeUnit.bufferList = lastEntry->entry.next;
        free(lastEntry->allocPtr);
    }

    // We will have stack-allocated entries iff we have a direct-submit decoder
    if ((VideoCallbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) == 0) {
        free(qdu);
    }
}

static bool isSeqReferenceFrameStart(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == 5;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        switch (HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length])) {
            case 16:
            case 17:
            case 18:
            case 19:
            case 20:
            case 21:
                return true;

            default:
                return false;
        }
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}

static bool isAccessUnitDelimiter(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == H264_NAL_TYPE_AUD;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        return HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == HEVC_NAL_TYPE_AUD;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}

static bool isSeiNal(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == H264_NAL_TYPE_SEI;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        return HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == HEVC_NAL_TYPE_SEI;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}

#ifdef LC_DEBUG
static bool isFillerDataNal(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == H264_NAL_TYPE_FILLER;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        return HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == HEVC_NAL_TYPE_FILLER;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}
#endif

static bool isPictureParameterSetNal(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == H264_NAL_TYPE_PPS;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        return HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == HEVC_NAL_TYPE_PPS;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}

// Advance the buffer descriptor to the start of the next NAL or end of buffer
static void skipToNextNalOrEnd(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    // If we're starting on a NAL boundary, skip to the next one
    if (getAnnexBStartSequence(buffer, &startSeq)) {
        buffer->offset += startSeq.length;
        buffer->length -= startSeq.length;
    }

    // Loop until we find an Annex B start sequence (3 or 4 byte)
    while (!getAnnexBStartSequence(buffer, NULL)) {
        if (buffer->length == 0) {
            // Reached the end of the buffer
            return;
        }

        buffer->offset++;
        buffer->length--;
    }
}

// Advance the buffer descriptor to the start of the next NAL
static void skipToNextNal(PBUFFER_DESC buffer) {
    skipToNextNalOrEnd(buffer);

    // If we skipped all the data, something has gone horribly wrong
    LC_ASSERT(buffer->length > 0);
}

static bool isIdrFrameStart(PBUFFER_DESC buffer) {
    BUFFER_DESC startSeq;

    if (!getAnnexBStartSequence(buffer, &startSeq)) {
        return false;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        return H264_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == H264_NAL_TYPE_SPS;
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        return HEVC_NAL_TYPE(startSeq.data[startSeq.offset + startSeq.length]) == HEVC_NAL_TYPE_VPS;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
}

// Reassemble the frame with the given frame number
static void reassembleFrame(int frameNumber, bool frameIsLTR) {
    if (nalChainHead != NULL) {
        QUEUED_DECODE_UNIT qduDS;
        PQUEUED_DECODE_UNIT qdu;

        // Use a stack allocation if we won't be queuing this
        if ((VideoCallbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) == 0) {
            qdu = (PQUEUED_DECODE_UNIT)malloc(sizeof(*qdu));
        }
        else {
            qdu = &qduDS;
        }

        if (qdu == NULL) {
            Limelog("Failed to allocate decode unit holder\n");
            dropFrameState();
            // §VIDEO-REASM-CAP（上游 bf71226）：這一幀丟了，照掉幀的方式要求恢復
            reportFrameLossToHost(startFrameNumber, (uint32_t)frameNumber);
            return;
        }

        if (qdu != NULL) {
            qdu->decodeUnit.bufferList = nalChainHead;
            qdu->decodeUnit.fullLength = nalChainDataLength;
            qdu->decodeUnit.frameType = frameType;
            qdu->decodeUnit.frameNumber = frameNumber;
            qdu->decodeUnit.frameHostProcessingLatency = frameHostProcessingLatency;
            qdu->decodeUnit.receiveTimeUs = firstPacketReceiveTimeUs;
            qdu->decodeUnit.presentationTimeUs = firstPacketPresentationTime;
            qdu->decodeUnit.rtpTimestamp = firstPacketRtpTimestamp;
            qdu->decodeUnit.enqueueTimeUs = PltGetMicroseconds();

            // These might be wrong for a few frames during a transition between SDR and HDR,
            // but the effects shouldn't very noticable since that's an infrequent operation.
            //
            // If we start sending this state in the frame header, we can make it 100% accurate.
            qdu->decodeUnit.hdrActive = LiGetCurrentHostDisplayHdrMode();
            qdu->decodeUnit.colorspace = (uint8_t)(qdu->decodeUnit.hdrActive ? COLORSPACE_REC_2020 : StreamConfig.colorSpace);
            qdu->decodeUnit.flags = currentFrameIsPartial ? DU_FLAG_PARTIAL_FRAME : 0;

            // Invoke the key frame callback if needed
            if (nalChainHead->bufferType != BUFFER_TYPE_PICDATA || qdu->decodeUnit.frameType == FRAME_TYPE_IDR) {
                qdu->decodeUnit.frameType = FRAME_TYPE_IDR;
                notifyKeyFrameReceived();
            }
            else {
                qdu->decodeUnit.frameType = FRAME_TYPE_PFRAME;
            }

            // §VR：一般 session 的 frameVrMeta 恆為全 0（present=0）。
            // qdu 送進佇列後可能被別的執行緒釋放，恢復狀態機要用的值先取出來。
            qdu->decodeUnit.vrMeta = frameVrMeta;
            uint8_t vrFrameFlags = frameVrMeta.vrFlags;
            bool vrFrameIsIdr = qdu->decodeUnit.frameType == FRAME_TYPE_IDR;

            nalChainHead = nalChainTail = NULL;
            nalChainDataLength = 0;
            nalChainFragmentCount = 0;

            if ((VideoCallbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) == 0) {
                if (LbqOfferQueueItem(&decodeUnitQueue, qdu, &qdu->entry) == LBQ_BOUND_EXCEEDED) {
                    Limelog("Video decode unit queue overflow\n");

                    // RFI recovery is not supported here
                    vrHoldIdrOnly = true;  // §VR-AV1-RFI：佇列裡的幀沒進 decoder 就丟了
                    waitingForIdrFrame = true;

                    // Clear NAL state for the frame that we failed to enqueue
                    nalChainHead = qdu->decodeUnit.bufferList;
                    nalChainDataLength = qdu->decodeUnit.fullLength;
                    dropFrameState();

                    // Free the DU we were going to queue
                    free(qdu);

                    // Free all frames in the decode unit queue
                    freeDecodeUnitList(LbqFlushQueueItems(&decodeUnitQueue));

                    // Request an IDR frame to recover
                    LiRequestIdrFrame();
                    return;
                }
            }
            else {
                // Submit the frame to the decoder
                validateDecodeUnitForPlayback(&qdu->decodeUnit);
                LiCompleteVideoFrame(qdu, VideoCallbacks.submitDecodeUnit(&qdu->decodeUnit));
            }

            // §FRZ-WATCHDOG: 任何完整幀產出（queued 或 direct-submit）
            // 都刷新，供斷糧 watchdog 判斷解碼管線是否還活著。
            lastQueuedFrameTimeUs = PltGetMicroseconds();

            // Notify the control connection
            connectionReceivedCompleteFrame(frameNumber, frameIsLTR);

            // Clear frame drops
            consecutiveFrameDrops = 0;

            // Move the start of our (potential) RFI window to the next frame
            startFrameNumber = nextFrameNumber;

            // §VR：REFRESH_DONE／IDR 結束 degraded，並推進 LOSS 重送逾時
            if (vrSession) {
                // §VR-AV1-RFI：結束停送的那一張和 IDR 一樣是完整的恢復點，不必等 REFRESH_START
                vrRecoveryOnFrame((uint32_t)frameNumber, vrFrameFlags, vrFrameIsIdr || frameVrResume);
            }
        }
    }
}

static int getBufferFlags(char* data, int length) {
    BUFFER_DESC buffer;
    BUFFER_DESC candidate;

    // We only parse H.264 and HEVC bitstreams
    if (!(NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265))) {
        return BUFFER_TYPE_PICDATA;
    }

    buffer.data = data;
    buffer.length = (unsigned int)length;
    buffer.offset = 0;

    if (!getAnnexBStartSequence(&buffer, &candidate)) {
        return BUFFER_TYPE_PICDATA;
    }

    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H264) {
        switch (H264_NAL_TYPE(candidate.data[candidate.offset + candidate.length])) {
        case H264_NAL_TYPE_SPS:
            return BUFFER_TYPE_SPS;

        case H264_NAL_TYPE_PPS:
            return BUFFER_TYPE_PPS;

        default:
            return BUFFER_TYPE_PICDATA;
        }
    }
    else if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        switch (HEVC_NAL_TYPE(candidate.data[candidate.offset + candidate.length])) {
            case HEVC_NAL_TYPE_SPS:
                return BUFFER_TYPE_SPS;

            case HEVC_NAL_TYPE_PPS:
                return BUFFER_TYPE_PPS;

            case HEVC_NAL_TYPE_VPS:
                return BUFFER_TYPE_VPS;

            default:
                return BUFFER_TYPE_PICDATA;
        }
    }
    else {
        LC_ASSERT(false);
        return BUFFER_TYPE_PICDATA;
    }
}

// As an optimization, we can cast the existing packet buffer to a PLENTRY and avoid
// a malloc() and a memcpy() of the packet data.
// 回傳 false＝這一幀不能再接（超過上限或配置失敗），呼叫端要丟掉整幀，不可把殘缺的幀交給解碼器。
static bool queueFragment(PLENTRY_INTERNAL* existingEntry, char* data, int offset, int length) {
    PLENTRY_INTERNAL entry;

    // §VIDEO-REASM-CAP：在配置記憶體與累加 int 長度之前檢查；多 NAL 的慢速路徑一個封包可能接好幾段，也走這裡
    if (length == 0) {
        // 空片段沒有資料，不為它配置清單節點
        return true;
    }
    if (!canAppendVideoFrameFragment(nalChainDataLength, length, nalChainFragmentCount, maxReassembledFrameSize)) {
        return false;
    }

    if (existingEntry == NULL || *existingEntry == NULL) {
        entry = (PLENTRY_INTERNAL)malloc(sizeof(*entry) + length);
    }
    else {
        entry = *existingEntry;
    }

    if (entry != NULL) {
        entry->entry.next = NULL;
        entry->entry.length = length;

        // If we had to allocate a new entry, we must copy the data. If not,
        // the data already resides within the LENTRY allocation.
        if (existingEntry == NULL || *existingEntry == NULL) {
            entry->allocPtr = entry;

            entry->entry.data = (char*)(entry + 1);
            memcpy(entry->entry.data, &data[offset], entry->entry.length);
        }
        else {
            entry->entry.data = &data[offset];

            // The caller should have already set this up for us
            LC_ASSERT(entry->allocPtr != NULL);

            // We now own the packet buffer and will manage freeing it
            *existingEntry = NULL;
        }

        entry->entry.bufferType = getBufferFlags(entry->entry.data, entry->entry.length);

        nalChainDataLength += entry->entry.length;
        nalChainFragmentCount++;

        if (nalChainTail == NULL) {
            LC_ASSERT(nalChainHead == NULL);
            nalChainHead = nalChainTail = (PLENTRY)entry;
        }
        else {
            LC_ASSERT(nalChainHead != NULL);
            nalChainTail->next = (PLENTRY)entry;
            nalChainTail = nalChainTail->next;
        }
        return true;
    }

    return false;  // 配置失敗：不交出截斷的幀
}

// Process an RTP Payload using the slow path that handles multiple NALUs per packet
static bool processAvcHevcRtpPayloadSlow(PBUFFER_DESC currentPos, PLENTRY_INTERNAL* existingEntry) {
    // We should not have any NALUs when processing the first packet in an IDR frame
    LC_ASSERT(nalChainHead == NULL);
    LC_ASSERT(nalChainTail == NULL);

    while (currentPos->length != 0) {
        // Skip through any padding bytes
        if (!getAnnexBStartSequence(currentPos, NULL)) {
            skipToNextNal(currentPos);
        }

        // Skip any prepended AUD or SEI NALUs. We may have padding between
        // these on IDR frames, so the check in processRtpPayload() is not
        // completely sufficient to handle that case.
        while (isAccessUnitDelimiter(currentPos) || isSeiNal(currentPos)) {
            skipToNextNal(currentPos);
        }

        int start = currentPos->offset;
        bool containsPicData = false;

#ifdef FORCE_3_BYTE_START_SEQUENCES
        start++;
#endif

        if (isSeqReferenceFrameStart(currentPos)) {
            // No longer waiting for an IDR frame
            if (waitingForIdrFrame) {
                Limelog("[VIPLE-DEPACK] IDR NAL → waitingForIdrFrame: 1→0\n");
            }
            waitingForIdrFrame = false;
            waitingForRefInvalFrame = false;
            idrRetryReset();  // §IDR-RETRY：等到 IDR

            // Cancel any pending IDR frame request
            waitingForNextSuccessfulFrame = false;

            // Use the cached LENTRY for this NALU since it will be
            // the bulk of the data in this packet.
            containsPicData = true;

            // This is an IDR frame
            frameType = FRAME_TYPE_IDR;
        }

        // Move to the next NALU
        skipToNextNalOrEnd(currentPos);

        // If this is the picture data, we expect it to extend to the end of the packet
        if (containsPicData) {
            while (currentPos->length != 0) {
                // Any NALUs we encounter on the way to the end of the packet must be
                // reference frame slices or filler data.
                LC_ASSERT_VT(isSeqReferenceFrameStart(currentPos) || isFillerDataNal(currentPos));
                skipToNextNalOrEnd(currentPos);
            }
        }

        // To minimize copies, we'll allocate for SPS, PPS, and VPS to allow
        // us to reuse the packet buffer for the picture data in the I-frame.
        if (!queueFragment(containsPicData ? existingEntry : NULL,
                           currentPos->data, start, currentPos->offset - start)) {
            return false;
        }
    }
    return true;
}

// Dumps the decode unit queue and ensures the next frame submitted to the decoder will be
// an IDR frame
void requestDecoderRefresh(void) {
    vrHoldIdrOnly = true;  // §VR-AV1-RFI：decoder 重新來過，作廢參考的 P 幀救不了它

    // Wait for the next IDR frame
    waitingForIdrFrame = true;

    // Flush the decode unit queue
    freeDecodeUnitList(LbqFlushQueueItems(&decodeUnitQueue));

    // Request the receive thread drop its state
    // on the next call. We can't do it here because
    // it may be trying to queue DUs and we'll nuke
    // the state out from under it.
    dropStatePending = true;

    // Request the IDR frame
    LiRequestIdrFrame();
}

// §FRZ-WATCHDOG: 供 VideoStream 的斷糧 watchdog 查詢最近一次完整幀
// 產出時刻，以及要求幀號重對齊（adopt-next：在下一個收到的封包上
// 直接採用其 frameIndex 為新基準）。
uint64_t videoDepacketizerLastFrameTimeUs(void) {
    return lastQueuedFrameTimeUs;
}

void videoDepacketizerRequestResync(void) {
    resyncFrameNumberPending = true;
}

// Return 1 if packet is the first one in the frame
static bool isFirstPacket(uint8_t flags, uint8_t fecBlockNumber) {
    // Clear the picture data flag
    flags &= ~FLAG_CONTAINS_PIC_DATA;

    // Check if it's just the start or both start and end of a frame
    return (flags == (FLAG_SOF | FLAG_EOF) || flags == FLAG_SOF) && fecBlockNumber == 0;
}

// 丟掉不合法的封包或不完整的幀，恢復方式和掉幀相同（上游 bf71226 的 discardCorruptFrame；
// 本地用 reportFrameLossToHost，保留 §VR-AV1-LOSS 的 lossHold 語意）
static void discardCorruptFrame(uint32_t frameIndex) {
    decodingFrame = false;
    nextFrameNumber = frameIndex + 1;
    dropFrameState();
    reportFrameLossToHost(startFrameNumber, frameIndex);
}

// Process an RTP Payload
// The caller will free *existingEntry unless we NULL it
static void processRtpPayload(PNV_VIDEO_PACKET videoPacket, int length,
                       uint64_t receiveTimeUs, uint64_t presentationTimeUs, uint32_t rtpTimestamp,
                       PLENTRY_INTERNAL* existingEntry) {
    BUFFER_DESC currentPos;
    uint32_t frameIndex;
    uint8_t flags;
    uint8_t extraFlags;
    bool firstPacket, lastPacket;
    uint32_t streamPacketIndex;
    uint8_t fecCurrentBlockNumber;
    uint8_t fecLastBlockNumber;

    // Mask the top 8 bits from the SPI
    videoPacket->streamPacketIndex >>= 8;
    videoPacket->streamPacketIndex &= 0xFFFFFF;

    currentPos.data = (char*)(videoPacket + 1);
    currentPos.offset = 0;
    currentPos.length = length - sizeof(*videoPacket);

    fecCurrentBlockNumber = (videoPacket->multiFecBlocks >> 4) & 0x3;
    fecLastBlockNumber = (videoPacket->multiFecBlocks >> 6) & 0x3;
    frameIndex = videoPacket->frameIndex;
    flags = videoPacket->flags;
    extraFlags = videoPacket->extraFlags;
    firstPacket = isFirstPacket(flags, fecCurrentBlockNumber);
    lastPacket = (flags & FLAG_EOF) && fecCurrentBlockNumber == fecLastBlockNumber;

    LC_ASSERT_VT((flags & ~(FLAG_SOF | FLAG_EOF | FLAG_CONTAINS_PIC_DATA)) == 0);

    streamPacketIndex = videoPacket->streamPacketIndex;

    // §FRZ-WATCHDOG: 斷糧 watchdog 要求重新對齊幀號——採用「下一個收到
    // 的幀」為新基準（adopt-next），避免直接賦值與下面的 isBefore32 防衛
    // 互咬；RFI 窗口（startFrameNumber）一併前移，防止產生反轉範圍。
    if (resyncFrameNumberPending) {
        resyncFrameNumberPending = false;
        Limelog("[VIPLE-DEPACK] §FRZ-WATCHDOG: frame number resync %u → %u\n",
                nextFrameNumber, frameIndex);
        nextFrameNumber = frameIndex;
        if (isBefore32(startFrameNumber, frameIndex))
            startFrameNumber = frameIndex;
    }

    // Drop packets from a previously corrupt frame
    if (isBefore32(frameIndex, nextFrameNumber)) {
        return;
    }

    // The FEC queue can sometimes recover corrupt frames (see comments in RtpFecQueue).
    // It almost always detects them before they get to us, but in case it doesn't
    // the streamPacketIndex not matching correctly should find nearly all of the rest.
    if (isBefore24(streamPacketIndex, U24(lastPacketInStream + 1)) ||
            (!(flags & FLAG_SOF) && streamPacketIndex != U24(lastPacketInStream + 1) &&
             !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE))) {
        Limelog("Depacketizer detected corrupt frame: %u\n", frameIndex);
        discardCorruptFrame(frameIndex);
        return;
    }

    // §VIDEO-REASM-CAP（上游 bf71226）：release 建置也要檢查「幀從 SOF 開始」。沒有 SOF、序號連續的
    // 後續封包原本會一路接到 NAL chain 上，跨幀也不會停。檢查放在 assert 之前（Android 的 native 帶
    // LC_DEBUG，assert 會生效），也放在 PyroWave 部分幀標記之前，被丟掉的封包不會改到目前這一幀的狀態。
    if (!isValidVideoFramePacket(firstPacket, decodingFrame, frameIndex, nextFrameNumber)) {
        Limelog("Depacketizer detected invalid frame start: %u\n", frameIndex);
        discardCorruptFrame(frameIndex);
        return;
    }

    if ((NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) &&
        !(flags & FLAG_SOF) && streamPacketIndex != U24(lastPacketInStream + 1)) {
        currentFrameIsPartial = true;
    }

    // Verify that we didn't receive an incomplete frame（上面已在執行期擋掉）
    LC_ASSERT(firstPacket ^ decodingFrame);

    // Check sequencing of this frame to ensure we didn't
    // miss one in between
    if (firstPacket) {
        // Make sure this is the next consecutive frame
        if (isBefore32(nextFrameNumber, frameIndex)) {
            // §PERF-1113 A32：路徑劣化時這一行每秒幾十筆，行數限流；次數與幀數由 [VIPLE-VIDEO] loss 10s 帶出
            if (RtpvLossLogDropped(frameIndex - nextFrameNumber, receiveTimeUs)) {
                if (nextFrameNumber + 1 == frameIndex) {
                    Limelog("Network dropped 1 frame (frame %d)\n", frameIndex - 1);
                }
                else {
                    Limelog("Network dropped %d frames (frames %d to %d)\n",
                            frameIndex - nextFrameNumber,
                            nextFrameNumber,
                            frameIndex - 1);
                }
            }

            if ((vrIntraRecovery || (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE)) && idrFrameProcessed &&
                    (!waitingForIdrFrame || vrLossHold)) {
                // §VR：recovery=intra 回報掉的範圍（送 LOSS）後照常組這一幀，
                // 破圖由 intra refresh 自癒；不等下一個完整幀、也不丟棄這一幀。
                uint32_t lostFirst = nextFrameNumber;
                nextFrameNumber = frameIndex;
                connectionDetectedFrameLoss(lostFirst, frameIndex - 1);
                if (vrLossHold) {
                    // §VR-AV1-LOSS：這一幀缺參考，和之後的幀一起扣下，等 host 回應 LOSS 的那張 IDR
                    // （這一幀自己就是 IDR 的話，下面讀到幀標頭就解除）。已經在停送時又掉幀也走這裡——
                    // 掉的可能就是那張 IDR，再回報一次，host 會再給一張。
                    if (!waitingForIdrFrame) {
                        vrLossHoldBegin(frameIndex);
                    }
                    waitingForIdrFrame = true;
                }
            }
            else {
                nextFrameNumber = frameIndex;

                // Wait until next complete frame
                waitingForNextSuccessfulFrame = true;
                dropFrameState();
            }
        }
        else {
            LC_ASSERT(nextFrameNumber == frameIndex);
        }

        // We're now decoding a frame
        decodingFrame = true;
        frameType = FRAME_TYPE_PFRAME;
        frameVrResume = false;
        firstPacketReceiveTimeUs = receiveTimeUs;
        currentFrameIsPartial = false;
        memset(&frameVrMeta, 0, sizeof(frameVrMeta));

        // Some versions of Sunshine don't send a valid PTS, so we will
        // synthesize one using the receive time as the time base.
        if (!syntheticPtsBaseUs) {
            syntheticPtsBaseUs = receiveTimeUs;
        }

        if (!presentationTimeUs && frameIndex > 0) {
            firstPacketPresentationTime = receiveTimeUs - syntheticPtsBaseUs;
        }
        else {
            firstPacketPresentationTime = presentationTimeUs;
        }

        firstPacketRtpTimestamp = rtpTimestamp;
    }

    lastPacketInStream = streamPacketIndex;

    // If this is the first packet, skip the frame header (if one exists)
    uint32_t frameHeaderSize;
    LC_ASSERT_VT(currentPos.length > 0);
    if (firstPacket && currentPos.length > 0) {
        // Parse the frame type from the header
        LC_ASSERT_VT(currentPos.length >= 4);
        if (APP_VERSION_AT_LEAST(7, 1, 350) && currentPos.length >= 4) {
            switch (currentPos.data[currentPos.offset + 3]) {
            case 1: // Normal P-frame
                break;
            case 2: // IDR frame
                // For other codecs, we trust the frame header rather than parsing the bitstream
                // to determine if a given frame is an IDR frame.
                if (!(NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265))) {
                    waitingForIdrFrame = false;
                    waitingForNextSuccessfulFrame = false;
                    idrRetryReset();  // §IDR-RETRY：等到 IDR
                    frameType = FRAME_TYPE_IDR;
                }
                // Fall-through
            case 4: // Intra-refresh
            case 5: // P-frame with reference frames invalidated
                if (vrHoldRfi && vrHoldActive && waitingForIdrFrame && !vrHoldIdrOnly &&
                        currentPos.data[currentPos.offset + 3] == 5) {
                    // §VR-AV1-RFI：它參考的是丟幀之前那張（host 從 LOSS 的第一張起全部作廢），停送到此為止
                    waitingForIdrFrame = false;
                    waitingForNextSuccessfulFrame = false;
                    frameVrResume = true;
                }
                if (waitingForRefInvalFrame) {
                    Limelog("Next post-invalidation frame is: %d (%s-frame)\n",
                            frameIndex,
                            currentPos.data[currentPos.offset + 3] == 5 ? "P" : "I");
                    waitingForRefInvalFrame = false;
                    waitingForNextSuccessfulFrame = false;
                }
                break;
            case 104: // Sunshine hardcoded header
                break;
            default:
                Limelog("Unrecognized frame type: %d", currentPos.data[currentPos.offset + 3]);
                LC_ASSERT_VT(false);
                break;
            }
        }
        else {
            // Hope for the best with older servers
            if (waitingForRefInvalFrame) {
                connectionDetectedFrameLoss(startFrameNumber, frameIndex - 1);
                waitingForRefInvalFrame = false;
                waitingForNextSuccessfulFrame = false;
            }
        }

        // Sunshine can provide host processing latency of the frame
        LC_ASSERT_VT(currentPos.length >= 3);
        if (IS_SUNSHINE() && currentPos.length >= 3) {
            BYTE_BUFFER bb;
            BbInitializeWrappedBuffer(&bb, currentPos.data, currentPos.offset + 1, 2, BYTE_ORDER_LITTLE);
            BbGet16(&bb, &frameHostProcessingLatency);
        }

        // Codecs like H.264 and HEVC handle the FEC trailing zero padding just fine, but other
        // codecs need the exact length encoded separately.
        LC_ASSERT_VT(currentPos.length >= 6);
        if (!(NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265)) && currentPos.length >= 6) {
            BYTE_BUFFER bb;
            BbInitializeWrappedBuffer(&bb, currentPos.data, currentPos.offset + 4, 2, BYTE_ORDER_LITTLE);
            BbGet16(&bb, &lastPacketPayloadLength);
        }

        if (APP_VERSION_AT_LEAST(7, 1, 450)) {
            // >= 7.1.450 uses 2 different header lengths based on the first byte:
            // 0x01 indicates an 8 byte header
            // 0x81 indicates a 44 byte header
            if (currentPos.data[0] == 0x01) {
                frameHeaderSize = 8;
            }
            else {
                LC_ASSERT_VT(currentPos.data[0] == (char)0x81);
                frameHeaderSize = 44;
            }
        }
        else if (APP_VERSION_AT_LEAST(7, 1, 446)) {
            // [7.1.446, 7.1.450) uses 2 different header lengths based on the first byte:
            // 0x01 indicates an 8 byte header
            // 0x81 indicates a 41 byte header
            if (currentPos.data[0] == 0x01) {
                frameHeaderSize = 8;
            }
            else {
                LC_ASSERT_VT(currentPos.data[0] == (char)0x81);
                frameHeaderSize = 41;
            }
        }
        else if (APP_VERSION_AT_LEAST(7, 1, 415)) {
            // §REVIEW-1215 R082：不修——VR 的 24 B（0x81）／32 B（0x82）表頭只在這個 appversion 區間解析，靠的是 server
            // 回報的版本固定落在這裡；server 把版本改到 7.1.446 以上時 VR 表頭會被當成 41／44 B。改成「VR 場次只看
            // 第一個位元組」是改 wire 的解析規則，已發佈的 server 與 client 都照現在的版本區間互通；server 要動
            // 回報的版本時必須連同這裡一起改
            // [7.1.415, 7.1.446) uses 2 different header lengths based on the first byte:
            // 0x01 indicates an 8 byte header
            // 0x81 indicates a 24 byte header
            // 0x82 indicates a 32 byte header with eye gaze foveation
            if (currentPos.data[0] == 0x01) {
                frameHeaderSize = 8;
            }
            else if (vrSession && currentPos.data[0] == (char)VIPLE_VR_FRAME_HEADER_TYPE_GAZE) {
                frameHeaderSize = VIPLE_VR_FRAME_HEADER_GAZE_SIZE;

                // §VR：VR session 的 32 B header 帶注視點中心（VipleVr.h VIPLE_VR_FRAME_HEADER_GAZE）
                if (currentPos.length >= VIPLE_VR_FRAME_HEADER_GAZE_SIZE) {
                    VIPLE_VR_FRAME_HEADER_GAZE hdr;
                    memcpy(&hdr, &currentPos.data[currentPos.offset], sizeof(hdr));
                    frameVrMeta.present = 1;
                    frameVrMeta.vrFlags = hdr.vrFlags;
                    frameVrMeta.layoutEpoch = hdr.layoutEpoch;
                    frameVrMeta.foveated = (hdr.vrFlags & VIPLE_VR_FF_FOVEATED) ? 1 : 0;
                    frameVrMeta.echoSampleId = hdr.echoSampleId;
                    VipleVrUnpackQuat48(hdr.renderRot, frameVrMeta.renderRot);
                    for (int i = 0; i < 3; i++) {
                        frameVrMeta.renderPos[i] = (float)hdr.renderPos[i] / VIPLE_VR_POS_UNITS_PER_M;
                    }
                    frameVrMeta.foveaCentre[0][0] = (float)hdr.foveaCxL / 65535.0f;
                    frameVrMeta.foveaCentre[0][1] = (float)hdr.foveaCyL / 65535.0f;
                    frameVrMeta.foveaCentre[1][0] = (float)hdr.foveaCxR / 65535.0f;
                    frameVrMeta.foveaCentre[1][1] = (float)hdr.foveaCyR / 65535.0f;
                }
            }
            else {
                LC_ASSERT_VT(currentPos.data[0] == (char)0x81);
                frameHeaderSize = 24;

                // §VR：VR session 的 24 B header 在 byte 6–23 帶 VR metadata
                //（VipleVr.h VIPLE_VR_FRAME_HEADER；前 6 B 與 short header 相同，上面已解析）
                if (vrSession && currentPos.length >= VIPLE_VR_FRAME_HEADER_SIZE) {
                    VIPLE_VR_FRAME_HEADER hdr;
                    memcpy(&hdr, &currentPos.data[currentPos.offset], sizeof(hdr));
                    frameVrMeta.present = 1;
                    frameVrMeta.vrFlags = hdr.vrFlags;
                    frameVrMeta.layoutEpoch = hdr.layoutEpoch;
                    frameVrMeta.foveated = 0;
                    frameVrMeta.echoSampleId = hdr.echoSampleId;
                    VipleVrUnpackQuat48(hdr.renderRot, frameVrMeta.renderRot);
                    for (int i = 0; i < 3; i++) {
                        frameVrMeta.renderPos[i] = (float)hdr.renderPos[i] / VIPLE_VR_POS_UNITS_PER_M;
                    }
                    frameVrMeta.foveaCentre[0][0] = 0.5f;
                    frameVrMeta.foveaCentre[0][1] = 0.5f;
                    frameVrMeta.foveaCentre[1][0] = 0.5f;
                    frameVrMeta.foveaCentre[1][1] = 0.5f;
                }
            }
        }
        else if (APP_VERSION_AT_LEAST(7, 1, 350)) {
            // [7.1.350, 7.1.415) should use the 8 byte header again
            frameHeaderSize = 8;
        }
        else if (APP_VERSION_AT_LEAST(7, 1, 320)) {
            // [7.1.320, 7.1.350) should use the 12 byte frame header
            frameHeaderSize = 12;
        }
        else if (APP_VERSION_AT_LEAST(5, 0, 0)) {
            // [5.x, 7.1.320) should use the 8 byte header
            frameHeaderSize = 8;
        }
        else {
            // Other versions don't have a frame header at all
            frameHeaderSize = 0;
        }

        LC_ASSERT_VT(currentPos.length >= frameHeaderSize);
        if (currentPos.length >= frameHeaderSize) {
            // Skip past the frame header
            currentPos.offset += frameHeaderSize;
            currentPos.length -= frameHeaderSize;
        }

        // We only parse H.264 and HEVC at the NALU level
        if (NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265)) {
            // The Annex B NALU start prefix must be next
            if (!getAnnexBStartSequence(&currentPos, NULL)) {
                // If we aren't starting on a start prefix, something went wrong.
                LC_ASSERT_VT(false);

                // For release builds, we will try to recover by searching for one.
                // This mimics the way most decoders handle this situation.
                skipToNextNal(&currentPos);
            }

            // If an AUD NAL is prepended to this frame data, remove it.
            // Other parts of this code are not prepared to deal with a
            // NAL of that type, so stripping it is the easiest option.
            if (isAccessUnitDelimiter(&currentPos)) {
                skipToNextNal(&currentPos);
            }

            // There may be one or more SEI NAL units prepended to the
            // frame data *after* the (optional) AUD.
            while (isSeiNal(&currentPos)) {
                skipToNextNal(&currentPos);
            }
        }
    }
    else {
        // There is no frame header on later packets
        frameHeaderSize = 0;
    }

    if (NegotiatedVideoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265)) {
        if (firstPacket && isIdrFrameStart(&currentPos)) {
            // SPS and PPS prefix is padded between NALs, so we must decode it with the slow path
            if (!processAvcHevcRtpPayloadSlow(&currentPos, existingEntry)) {
                goto corruptFrame;
            }
        }
        else {
            // Intel's H.264 Media Foundation encoder prepends a PPS to each P-frame.
            // Skip it to avoid confusing clients.
            if (firstPacket && isPictureParameterSetNal(&currentPos)) {
                skipToNextNal(&currentPos);
            }

#ifdef FORCE_3_BYTE_START_SEQUENCES
            if (firstPacket) {
                currentPos.offset++;
                currentPos.length--;
            }
#endif

            if (!queueFragment(existingEntry, currentPos.data, currentPos.offset, currentPos.length)) {
                goto corruptFrame;
            }
        }
    }
    else {
        // We fixup the length of the last packet for other codecs since they may not be tolerant
        // of trailing zero padding like H.264/HEVC Annex B bitstream parsers are.
        if (lastPacket && (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) &&
            (extraFlags & NV_VIDEO_PACKET_EXTRA_FLAG_PYROWAVE_PARTIAL)) {
            currentFrameIsPartial = true;
        }
        else if (lastPacket) {
            // The payload length includes the frame header, so it cannot be smaller than that
            LC_ASSERT_VT(lastPacketPayloadLength > frameHeaderSize);

            // The payload length cannot be smaller than the actual received payload
            // NB: currentPos.length is already adjusted to exclude the frameHeaderSize from above
            LC_ASSERT_VT(lastPacketPayloadLength - frameHeaderSize <= currentPos.length);

            // If the payload length is valid, truncate the packet. If not, discard this frame.
            if (lastPacketPayloadLength > frameHeaderSize && lastPacketPayloadLength - frameHeaderSize <= currentPos.length) {
                currentPos.length = lastPacketPayloadLength - frameHeaderSize;
            }
            else {
                if (lastPacketPayloadLength <= frameHeaderSize) {
                    Limelog("Invalid last payload length for header on frame %u: %u <= %u",
                            frameIndex, lastPacketPayloadLength, frameHeaderSize);
                }
                else {
                    Limelog("Invalid last payload length for packet size on frame %u: %u > %u",
                            frameIndex, lastPacketPayloadLength - frameHeaderSize, currentPos.length);
                }

                // Skip to the next frame and tell the host we lost this one
                decodingFrame = false;
                nextFrameNumber = frameIndex + 1;
                dropFrameState();
                reportFrameLossToHost(startFrameNumber, frameIndex);

                return;
            }
        }

        // Other codecs are just passed through as is.
        if (!queueFragment(existingEntry, currentPos.data, currentPos.offset, currentPos.length)) {
            goto corruptFrame;
        }
    }

    if (lastPacket) {
        // Move on to the next frame
        decodingFrame = false;
        nextFrameNumber = frameIndex + 1;

        // If we can't submit this frame due to a discontinuity in the bitstream,
        // inform the host (if needed) and drop the data.
        if (waitingForIdrFrame || waitingForRefInvalFrame) {
            // IDR wait takes priority over RFI wait (and an IDR frame will satisfy both)
            if (waitingForIdrFrame) {
                if (vrHoldActive) {
                    vrHoldWithheld++;  // §VR-AV1-LOSS：收齊了但扣下不送
                }
                // §LOG-IDR-AGG 2026-08-07：等待期內逐幀列印（單秒可 40+ 筆）
                // 淹沒 log。只節流 log、不動行為：每秒最多一筆 + 累計計數。
                static uint64_t lastIdrWaitLogMs;
                static uint32_t idrWaitSuppressed;
                uint64_t nowMs = PltGetMillis();
                if (lastIdrWaitLogMs == 0 || nowMs - lastIdrWaitLogMs >= 1000) {
                    if (idrWaitSuppressed > 0) {
                        Limelog("Waiting for IDR frame (frame %d, type=%d; %u frames since last log)\n",
                                frameIndex, frameType, idrWaitSuppressed);
                    }
                    else {
                        Limelog("Waiting for IDR frame (frame %d, type=%d)\n", frameIndex, frameType);
                    }
                    lastIdrWaitLogMs = nowMs;
                    idrWaitSuppressed = 0;
                }
                else {
                    idrWaitSuppressed++;
                }

                // We wait for the first fully received frame after a loss to approximate
                // detection of the recovery of the network. Requesting an IDR frame while
                // the network is unstable will just contribute to congestion collapse.
                if (waitingForNextSuccessfulFrame) {
                    LiRequestIdrFrame();
                }

                // §IDR-RETRY：上面剛送的話基準就是現在，這裡不會再送；否則距上一次請求
                // 滿 300／600／1200 ms 還沒等到 IDR 就再要一次（VR、PyroWave 在函式裡直接返回）
                idrRetryPoll(nowMs, frameIndex);
            }
            else {
                // If we need an RFI frame first, then drop this frame
                // and update the reference frame invalidation window.
                // §LOG-IDR-AGG：同上，每秒最多一筆 + 累計計數
                static uint64_t lastRfiWaitLogMs;
                static uint32_t rfiWaitSuppressed;
                uint64_t nowMs = PltGetMillis();
                if (lastRfiWaitLogMs == 0 || nowMs - lastRfiWaitLogMs >= 1000) {
                    if (rfiWaitSuppressed > 0) {
                        Limelog("Waiting for RFI frame (%u frames since last log)\n", rfiWaitSuppressed);
                    }
                    else {
                        Limelog("Waiting for RFI frame\n");
                    }
                    lastRfiWaitLogMs = nowMs;
                    rfiWaitSuppressed = 0;
                }
                else {
                    rfiWaitSuppressed++;
                }
                connectionDetectedFrameLoss(startFrameNumber, frameIndex);
            }

            waitingForNextSuccessfulFrame = false;
            dropFrameState();
            return;
        }

        LC_ASSERT(!waitingForNextSuccessfulFrame);

        // §VR-AV1-LOSS：這一幀不必再等 IDR＝它就是那張 IDR（或 §VR-AV1-RFI 的恢復幀），停送結束（沒有在停送時不做事）
        if (frameType == FRAME_TYPE_IDR) {
            vrHoldIdrOnly = false;
        }
        vrLossHoldEnd(frameIndex, frameVrResume ? "RFI" : "IDR");

        // Carry out any pending state drops. We can't just do this
        // arbitrarily in the middle of processing a frame because
        // may cause the depacketizer state to become corrupted. For
        // example, if we drop state after the first packet, the
        // depacketizer will next try to process a non-SOF packet,
        // and cause it to assert.
        if (dropStatePending) {
            if (nalChainHead && frameType == FRAME_TYPE_IDR) {
                // Don't drop the frame state if this frame is an IDR frame itself,
                // otherwise we'll lose this IDR frame without another in flight
                // and have to wait until we hit our consecutive drop limit to
                // request a new one (potentially several seconds).
                dropStatePending = false;
            }
            else {
                dropFrameState();
                return;
            }
        }

        reassembleFrame(frameIndex, extraFlags & NV_VIDEO_PACKET_EXTRA_FLAG_LTR_FRAME);
    }
    return;

corruptFrame:
    Limelog("Depacketizer rejected oversized or unallocatable frame: %u\n", frameIndex);
    discardCorruptFrame(frameIndex);
}

// §REVIEW-1223 U1：丟幀後不必等 IDR 就能恢復（作廢參考、VR 的 intra refresh、PyroWave）的場次才值得提早回報。
// 只給影像接收執行緒用，和 notifyFrameLost 相同
bool lossRecoversWithoutIdr(void) {
    return !strictIdrFrameWait;
}

// Called by the video RTP FEC queue to notify us of a lost frame
// if it determines the frame to be unrecoverable. This lets us
// avoid having to wait until the next received frame to determine
// that we lost a frame and submit an RFI request.
void notifyFrameLost(unsigned int frameNumber, bool speculative) {
    // We may not invalidate frames that we've already received
    //
    // §FRZ-B2: 上游原本在這裡 LC_ASSERT(frameNumber >= startFrameNumber)。
    // 毒化事故中 stale frame 編號（5 分鐘前的舊事故殘留）從這裡把
    // nextFrameNumber 倒帶 4 萬幀並送出反轉範圍 RFI。stale 通知直接忽略，
    // 不倒帶、不送 RFI。
    // §F1-DBG-ASSERT: 防衛必須放在任何 assert 之前，而且原 assert 整條拿掉。
    // Windows release 的 LC_ASSERT 是空巨集，但 Android 出貨的 native 是
    // NDK_DEBUG=1 建置（Android.mk 會加 -DLC_DEBUG），assert 實際生效：
    // assert 在前時 stale 輸入會直接 SIGABRT 閃退，防衛永遠執行不到。
    // 最常見的觸發點正是 §FRZ-WATCHDOG 哨兵重置後採納 failback 殘留的
    // stale 幀（RtpVideoQueue 對它呼叫 notifyFrameLost(frameIndex - 1)）。
    // 防衛之後原 assert 已恆真（32-bit 迴繞時反而誤判），沒有保留價值。
    if (isBefore32(frameNumber, startFrameNumber)) {
        Limelog("[VIPLE-DEPACK] notifyFrameLost: stale frame=%u (start=%u) — ignored\n",
                frameNumber, startFrameNumber);
        return;
    }

    // §LOG-NFL-AGG 2026-08-07：per-frame 列印（事故單場 3,001 筆）淹沒 log。
    // 只節流 log、不動行為：每秒最多一筆 + 區間彙總（首末幀號）。
    {
        static uint64_t lastNflLogMs;
        static uint32_t nflSuppressed, nflFirstFrame, nflLastFrame;
        uint64_t nowMs = PltGetMillis();
        if (lastNflLogMs == 0 || nowMs - lastNflLogMs >= 1000) {
            if (nflSuppressed > 0) {
                Limelog("[VIPLE-DEPACK] notifyFrameLost: frame=%u spec=%d (+%u more since last log, frames %u..%u)\n",
                        frameNumber, (int)speculative, nflSuppressed, nflFirstFrame, nflLastFrame);
            }
            else {
                Limelog("[VIPLE-DEPACK] notifyFrameLost: frame=%u spec=%d\n", frameNumber, (int)speculative);
            }
            lastNflLogMs = nowMs;
            nflSuppressed = 0;
        }
        else {
            if (nflSuppressed == 0) {
                nflFirstFrame = frameNumber;
            }
            nflSuppressed++;
            nflLastFrame = frameNumber;
        }
    }

    // Drop state and determine if we need an IDR frame or if RFI is okay
    dropFrameState();

    // If dropFrameState() determined that RFI was usable, issue it now
    // （§VR：recovery=intra 時 dropFrameState 不設 RFI 等待，改由
    //  connectionDetectedFrameLoss 送 LOSS）
    // §VR-AV1-LOSS：lossHold 的場次這時已經在等 IDR，LOSS 照樣要送（host 靠它送那張 IDR）
    if (!waitingForIdrFrame || (vrLossHold && idrFrameProcessed)) {
        // §REVIEW-1215 SV-R082：非 VR 的 PyroWave 場次不等 IDR 也不等 RFI 幀（dropFrameStateFrom 排除了它），原本的斷言在
        // 帶 LC_DEBUG 的建置必定中止；斷言補上 PyroWave，release 行為不變
        LC_ASSERT(waitingForRefInvalFrame || vrIntraRecovery || (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE));

        // §LOG-NFL-AGG：Sending RFI request 同法節流（speculative / 非
        // speculative 共用同一節流狀態；實際 RFI 送出行為不受影響）
        {
            static uint64_t lastRfiReqLogMs;
            static uint32_t rfiReqSuppressed;
            uint64_t nowMs = PltGetMillis();
            if (lastRfiReqLogMs == 0 || nowMs - lastRfiReqLogMs >= 1000) {
                if (vrIntraRecovery) {
                    Limelog("[VIPLE-VR-LOSS] %sframe %d unrecoverable — reporting LOSS (%u reports since last log)\n",
                            speculative ? "(speculative) " : "", frameNumber, rfiReqSuppressed + 1);
                }
                else if (speculative) {
                    Limelog("Sending speculative RFI request for predicted loss of frame %d (%u requests since last log)\n",
                            frameNumber, rfiReqSuppressed + 1);
                }
                else {
                    Limelog("Sending RFI request for unrecoverable frame %d (%u requests since last log)\n",
                            frameNumber, rfiReqSuppressed + 1);
                }
                lastRfiReqLogMs = nowMs;
                rfiReqSuppressed = 0;
            }
            else {
                rfiReqSuppressed++;
            }
        }

        // Advance the frame number since we won't be expecting this one anymore
        nextFrameNumber = frameNumber + 1;

        // Notify the host that we lost this one
        connectionDetectedFrameLoss(startFrameNumber, frameNumber);
    }
}

// Add an RTP Packet to the queue
void queueRtpPacket(PRTPV_QUEUE_ENTRY queueEntryPtr) {
    int dataOffset;
    RTPV_QUEUE_ENTRY queueEntry = *queueEntryPtr;

    LC_ASSERT(!queueEntry.isParity);
    LC_ASSERT(queueEntry.receiveTimeUs != 0);

    dataOffset = sizeof(*queueEntry.packet);
    if (queueEntry.packet->header & FLAG_EXTENSION) {
        dataOffset += 4; // 2 additional fields
    }

    // The packet length was validated by the RtpVideoQueue
    LC_ASSERT(queueEntry.length >= dataOffset + (int)sizeof(NV_VIDEO_PACKET));

    // Reuse the memory reserved for the RTPFEC_QUEUE_ENTRY to store the LENTRY_INTERNAL
    // now that we're in the depacketizer. We saved a copy of the real FEC queue entry
    // on the stack here so we can safely modify this memory in place.
    LC_ASSERT(sizeof(LENTRY_INTERNAL) <= sizeof(RTPV_QUEUE_ENTRY));
    PLENTRY_INTERNAL existingEntry = (PLENTRY_INTERNAL)queueEntryPtr;
    existingEntry->allocPtr = queueEntry.packet;

    processRtpPayload((PNV_VIDEO_PACKET)(((char*)queueEntry.packet) + dataOffset),
                      queueEntry.length - dataOffset,
                      queueEntry.receiveTimeUs,
                      queueEntry.presentationTimeUs,
                      queueEntry.rtpTimestamp,
                      &existingEntry);

    if (existingEntry != NULL) {
        // processRtpPayload didn't want this packet, so just free it
        free(existingEntry->allocPtr);
    }
}

int LiGetPendingVideoFrames(void) {
    return LbqGetItemCount(&decodeUnitQueue);
}
