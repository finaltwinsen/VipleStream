#include "Limelight-internal.h"

// §VIPLE-VR-LAT10：見 Limelight.h 的 LiSetVrFeedbackClockOffsetUs
static volatile int64_t VrFeedbackClockOffsetUs = 0;
void LiSetVrFeedbackClockOffsetUs(int64_t offsetUs) {
    VrFeedbackClockOffsetUs = offsetUs;
}
#include "VrMultiLink.h"
#include "HolePunch.h"  // VipleStream: for LocalControlPort (NAT-pinhole preservation)
#include "StreamGuards.h"
#include "ControlReplayWindow.h"  // §REVIEW-1214 U007#3'
#include "AudioHeartbeat.h"       // §LOGFIX-1215 LD-038／LD-007
#include "ViewPhase.h"            // §VIEW-PHASE
#include "ClientCursor.h"         // §CLIENT-CURSOR

// §CTRL-ALIVE-VIDEO：最近一次收到影像封包的時刻（VideoStream.c；0＝這一場還沒收過）
uint32_t videoStreamLastRxMs(void);

// §CTRL-LOCK-ONCE：只建一次、不刪的鎖與條件變數（Platform.c；不算進 debug 建置的 activeMutexes／activeCondVars）。
// 宣告放這裡而不是 PlatformThreads.h：那個標頭要和 Sunshine 那份逐位元組相同（check_commonc_sync.ps1）。
int PltCreatePersistentMutex(PLT_MUTEX* mutex);
int PltCreatePersistentConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex);

#ifdef VIPLE_MPQUIC
#include "QuicTransport.h"
#include "QuicRttPick.h"  // §Q-RTT-PICK
#endif

// This is a private header, but it just contains some time macros
#include <enet/time.h>

#ifndef MIN
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#endif

// NV control stream packet header for TCP
typedef struct _NVCTL_TCP_PACKET_HEADER {
    unsigned short type;
    unsigned short payloadLength;
} NVCTL_TCP_PACKET_HEADER, *PNVCTL_TCP_PACKET_HEADER;

typedef struct _NVCTL_ENET_PACKET_HEADER_V1 {
    unsigned short type;
} NVCTL_ENET_PACKET_HEADER_V1, *PNVCTL_ENET_PACKET_HEADER_V1;

typedef struct _NVCTL_ENET_PACKET_HEADER_V2 {
    unsigned short type;
    unsigned short payloadLength;
} NVCTL_ENET_PACKET_HEADER_V2, *PNVCTL_ENET_PACKET_HEADER_V2;

#define AES_GCM_TAG_LENGTH 16
typedef struct _NVCTL_ENCRYPTED_PACKET_HEADER {
    unsigned short encryptedHeaderType; // Always LE 0x0001
    unsigned short length; // sizeof(seq) + 16 byte tag + secondary header and data
    unsigned int seq; // Monotonically increasing sequence number (used as IV for AES-GCM)

    // encrypted NVCTL_ENET_PACKET_HEADER_V2 and payload data follow
} NVCTL_ENCRYPTED_PACKET_HEADER, *PNVCTL_ENCRYPTED_PACKET_HEADER;

typedef struct _QUEUED_REFERENCE_FRAME_CONTROL {
    uint32_t startFrame;
    uint32_t endFrame;
    bool invalidate; // true: RFI(startFrame, endFrame); false: LTR_ACK(startFrame)
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_REFERENCE_FRAME_CONTROL, *PQUEUED_REFERENCE_FRAME_CONTROL;

typedef struct _QUEUED_FRAME_FEC_STATUS {
    SS_FRAME_FEC_STATUS fecStatus;
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_FRAME_FEC_STATUS, *PQUEUED_FRAME_FEC_STATUS;

typedef struct _QUEUED_ASYNC_CALLBACK {
    int typeIndex;
    union {
        struct {
            uint16_t controllerNumber;
            uint16_t lowFreqRumble;
            uint16_t highFreqRumble;
        } rumble;
        struct {
            uint16_t controllerNumber;
            uint16_t leftTriggerMotor;
            uint16_t rightTriggerMotor;
        } rumbleTriggers;
        struct {
            uint16_t controllerNumber;
            uint16_t reportRateHz;
            uint8_t motionType;
        } setMotionEventState;
        struct {
            uint16_t controllerNumber;
            uint8_t r;
            uint8_t g;
            uint8_t b;
        } setControllerLed;
        struct {
            uint16_t controllerNumber;
            /**
             * 0x04 - Right trigger
             * 0x08 - Left trigger
             */
            uint8_t eventFlags;
            uint8_t typeLeft;
            uint8_t typeRight;
            // arrays of size DS_EFFECT_PAYLOAD_SIZE
            // this is an opaque payload that will be read directly from the joypad and set as is to the client controller
            // if you are curious about the actual data, there's some rationale in
            // https://gist.github.com/Nielk1/6d54cc2c00d2201ccb8c2720ad7538db
            uint8_t left[DS_EFFECT_PAYLOAD_SIZE];
            uint8_t right[DS_EFFECT_PAYLOAD_SIZE];
        } dsAdaptiveTrigger;
        struct {
            uint8_t reportId;
            uint8_t op;        // §SC-HID Phase 2C: 1=GET 2=SET
            uint8_t seq;
            uint8_t queryLen;
            uint8_t query[64];
        } scHidFeatureRequest;  // §SC-HID feature tunnel
        struct {
            uint8_t len;
            uint8_t buf[VIPLE_VR_MAX_CTRL_PAYLOAD];
        } vrS2C;  // §VR 0x5508：內嵌複製（佇列的每條釋放路徑都只 free 整個項目，不會洩漏）
    } data;
    LINKED_BLOCKING_QUEUE_ENTRY entry;
} QUEUED_ASYNC_CALLBACK, *PQUEUED_ASYNC_CALLBACK;

static SOCKET ctlSock = INVALID_SOCKET;
static ENetHost* client;
static ENetPeer* peer;
static PLT_MUTEX enetMutex;
// §CTRL-LOCK-ONCE：enetMutex 在行程期間只建一次、不刪（用 PltCreatePersistentMutex 建，不算進 debug 的
// activeMutexes）。公開 API（LiSendVrMessage、LiRequestFpsChange、輸入送出等）是別的執行緒在呼叫，結束串流的瞬間
// 可能已經過了閘門、正要上鎖：鎖被刪掉再上鎖（pthread 是未定義行為），下一場重建時又可能把別人握著的鎖洗掉。
// 鎖留著，晚到的人上得了鎖，接著看到 peer／encryptionCtx 是 NULL 就返回。
static bool enetMutexCreated;
static bool usePeriodicPing;

static PLT_THREAD lossStatsThread;
// §LOSSSTATS-RESTART (ultrareview #5)：lossStats 執行緒在 ENet 重連（Fix F）與
// 數個 grace 分支會自己結束，以前沒有任何地方重開 → 重連成功後整場沒有 FEC
// 狀態與 0x0200 定期 ping（host 的 ABR 失去回饋；以 ping 判逾時的 host 會在
// 使用者沒輸入時約 10 s 後結束 session）。結束時立旗標，重連成功後重開。
static volatile bool lossStatsExited;
static bool lossStatsJoined;  // 已 join 且重開失敗：stopControlStream 不可再 join
static void lossStatsThreadFunc(void* context);
static PLT_THREAD invalidateRefFramesThread;
static PLT_THREAD requestIdrFrameThread;
static PLT_THREAD controlReceiveThread;
static PLT_THREAD asyncCallbackThread;
static uint32_t lastGoodFrame;
static uint32_t lastSeenFrame;
static bool stopping;
// §REVIEW-1118：sendMessageEnet 在鎖內寫、控制接收執行緒在鎖外讀。沒有 volatile 時編譯器可以把讀值留在暫存器，斷線旗標會看不到。
static volatile bool disconnectPending;
static bool encryptedControlStream;
static bool hdrEnabled;
// §AUD-MON：server 回報的音訊擷取狀態（0x5510）。-1＝這場還沒收到（舊 server 或不支援的平台）。
// 控制接收執行緒寫、app 的主迴圈讀；seq 每收到一筆 +1，讓 app 分得出同一個狀態又來了一次。
#define VIPLE_AUDIO_STATUS_PTYPE 0x5510
static volatile int serverAudioStatus = -1;
static volatile uint32_t serverAudioStatusSeq;
// §LOGFIX-1215 LD-038／LD-007：server 音訊心跳（0x5512）。狀態只在控制接收執行緒讀寫；分類結果給其他執行緒讀。
#define VIPLE_AUDIO_HEARTBEAT_PTYPE 0x5512
#define AUDIO_HB_RELOG_MS 60000
static AUDIO_HB_STATE audioHbState;
static volatile int audioHbClass = AUDIO_HB_CLASS_NONE;
static uint64_t audioHbLastLogMs;
static int audioHbLoggedClass = AUDIO_HB_CLASS_NONE;
// §SRV-LIMIT（2026-12-13）：server 回報的 2D 擷取／編碼判定（0x5511，每 10 秒一則）。判定變了才記一行
// [VIPLE-SRV-CAP]，app 的 log 摘要讀這一行，把 SERVER_LIMITED 分成「新畫面不足」與「主機擷取／編碼慢」。
#define VIPLE_CAPTURE_STATUS_PTYPE 0x5511
static int serverCaptureVerdictLogged = -1;
// §BROWSER-CURSOR：主機的游標有沒有被程式藏起來（0x5514）。-1＝這場還沒收到。控制接收執行緒寫、app 輪詢
#define VIPLE_CURSOR_STATE_PTYPE 0x5514
static volatile int serverCursorState = -1;
// 最新一則的內容，給 LiGetServerCaptureStatus()（控制接收執行緒寫）。判定 4 位元＋新畫面 14 位元＋送出 14 位元擠在
// 一個 32 位元數裡，不會讀到半新半舊；0＝還沒收到，或主機不下結論
static volatile uint32_t serverCapturePacked;
static volatile uint32_t serverCaptureAtMs;
static int serverCaptureRepeatCount;  // 同一個非正常判定連續收到幾則（每 6 則＝約 60 秒重印一次，長場次被截斷的 log 才留得住）
// §HOTSPOT-ADAPT：server 最新一則 HOTSPOT_STATUS（控制接收執行緒寫、app 輪詢）。seq 是奇數＝正在寫
static volatile uint32_t hotspotStatusSeq;
static volatile uint32_t hotspotStatusWords[3];
static SS_HDR_METADATA hdrMetadata;

static int intervalGoodFrameCount;
static int intervalTotalFrameCount;
static uint64_t intervalStartTimeMs;
static int lastIntervalLossPercentage;
static int lastConnectionStatusUpdate;
static uint32_t currentEnetSequenceNumber;
// §REVIEW-1214 U007#3'：host→client 加密控制封包的防重放視窗（只在控制接收執行緒讀寫；每場在 initializeControlStream
// 重設，ENet 重連不重設——host 的 seq 整場不歸零）。規則與原因見 ControlReplayWindow.h
static CTL_REPLAY_WINDOW controlReplayWindow;
static uint32_t controlReplayDrops;
static uint64_t controlReplayLogMs;
static uint64_t firstFrameTimeMs;
#ifdef VIPLE_MPQUIC
static volatile int enetReconnectPending;
// §Q-BYPASS-LOG-RESET v1.5.197 Fix P.2：提升到 file-scope，
// ENet 重連時重置，讓下一次 failover 的 bypass 動作可見。
// §Q-REVIEW 2026-05-29：volatile — 由 sendMessageEnet（lossStats/控制 thread）
// 讀寫、由 reconnect 路徑歸零，跨執行緒。純診斷計數器，volatile 對齊同檔
// enetReconnectPending 的寫法，避免編譯器快取造成計數失準（非嚴格 atomic，
// 但對 log gate 足夠）。
static volatile int bypassLogCount;

// §Q-REMOTE Fix R.3 (v1.5.235)：「ENet 死、QUIC 活」韌性缺口修補。
// 實測（2026-06-12 port 級封 ENet 47999、QUIC 48010 健康）：所有
// §Q-ENET-GRACE / R.2 / Fix K / Fix P 的觸發鏈都閘在 quicIsFailoverActive()，
// QUIC 主路徑健康（無 failover）時 ENet 一斷就 connectionTerminated——
// 健康的 QUIC 通道沒被用來撐住 session。真實世界觸發：port-specific
// NAT/QoS/防火牆對 47999 與 48010 行為不同。
//
// 修法：控制平面的 fallback 條件統一改為「failover 進行中 *或* QUIC
// 傳輸活著」。MPQUIC 未啟用時 quicIsConnected() 恆 false，行為不變。
static bool quicControlFallbackAvailable(void) {
    return quicIsFailoverActive() || quicIsConnected();
}

// §VR-LINK-GRACE（2026-10-08）：VR 多連線還有連線活著（最近 1 s 內收過 PONG）。影像、音訊、追蹤與時間敏感的
// 控制訊息都在連線上送，ENet 那條斷了不該結束 session。和 QUIC 不同的是連線上沒有通用的控制通道——ENet 斷線期間
// 其他控制訊息（FEC 狀態、ping、server→client 的觸覺回饋等）就是不送，等 ENet 重連。
static bool vrLinksAlive(void) {
    // §FLAT-ML：平面場次的多連線同樣算
    // §CTRL-ALIVE-VIDEO（2026-12-05）：PONG 連掉幾個（1 秒）時每一條都會被判成不通，影像其實還在到。
    // 最近 1 秒收過影像封包也算活著——有影像進來就表示還有路通到 host。完全沒有連線的場次不適用（維持原本的行為）。
    const bool multilink = (VrFlags & VIPLE_VR_SF_ENABLED) != 0 || StreamConfig.flatMultilink != 0;
    const int nLinks = multilink ? vrmlLinkCount() : 0;
    if (nLinks <= 0) {
        return false;  // 平常的單一路徑場次：不讀時鐘
    }
    // §CTRL-LINKS-STALE（2026-12-06）：每一條連線都 15 秒以上沒有 PONG 時，影像封包不再算數（多半是 host 出口佇列裡的舊封包）
    const bool anyConfirmed = vrmlAnyAlive() != 0;
    return sgLinksAlive(multilink, nLinks, anyConfirmed,
                        sgVideoRecent(videoStreamLastRxMs(), (uint32_t)PltGetMillis(), SG_VIDEO_ALIVE_MS),
                        anyConfirmed ? 0 : vrmlLinksQuietMs());
}

// 壓住 connectionTerminated、改進 ENet 重連的條件：QUIC 可當控制通道，或多連線還活著，或單一路徑的 2D 寬限，
// 或 10 秒內還有影像／PONG（§CTRL-SENDFAIL-GRACE：兩條連線只是同時停頓）。
// §CTRL-FLAT-GRACE（2026-12-13）：第三項是新的；前兩項的行為不變。
static bool flatCtrlGraceAvailable(void) {
    const bool vr = (VrFlags & VIPLE_VR_SF_ENABLED) != 0;
    const bool multilink = vr || StreamConfig.flatMultilink != 0;
    return sgFlatCtrlSession(vr, multilink, quicControlFallbackAvailable());
}

// §CTRL-SENDFAIL-GRACE：距離最近一次「還有路可通」多久（影像封包或多連線 PONG，取較近的；
// UINT32_MAX＝這一場還沒收到任何東西）。送不出去的控制訊息用它決定是短暫停頓還是真的全斷。
static uint32_t ctrlSendFailQuietMs(void) {
    return sgCtrlQuietMs(sgAgeMs(videoStreamLastRxMs(), (uint32_t)PltGetMillis()), vrmlLinksQuietMs());
}

static bool controlGraceAvailable(void) {
    if (quicControlFallbackAvailable() || vrLinksAlive() || flatCtrlGraceAvailable()) {
        return true;
    }
    // §CTRL-SENDFAIL-GRACE（2026-12-13）：介面一瞬間消失時 ENet 的 socket 操作會直接失敗（不等 10 秒逾時），
    // 兩條連線只是同時停頓一兩秒也會走到這裡。10 秒內還有影像或 PONG 就不在這裡收場，改走重連迴圈；
    // 真的全斷時迴圈的「其他傳輸連續 2 秒不通」仍會照原本的時間收尾，不會多等這 10 秒。
    return sgSendFailGrace(false, false, ctrlSendFailQuietMs());
}

// §Q-ENET-GRACE 的 log 用：這一次撐住場次的是哪一種傳輸。2.0.441 實測平面多連線場次（沒有 QUIC）也印成
// 「QUIC transport alive」，判讀時會以為 QUIC 有開
static const char* controlGraceReason(void) {
    if (quicControlFallbackAvailable()) {
        return "QUIC transport alive";
    }
    if (vrLinksAlive()) {
        return "multi-link alive (PONG or video in the last second)";
    }
    if (flatCtrlGraceAvailable()) {
        return "single-path control reconnect grace (up to 10 s)";
    }
    return "video or link traffic within the transient outage grace";
}

// ENet 以外還有傳輸活著（重連迴圈用它決定要不要繼續等）
static bool altTransportAlive(void) {
    return quicIsConnected() || vrLinksAlive();
}

// §Q-REMOTE Fix R.3：整段 ENet 重連期間為 1（含每次 5 秒連線嘗試中
// peer 短暫非 NULL 的窗口），重連成功才歸零。若沒有這個旗標，IDR
// 恰落在嘗試窗口會經 sendMessageEnet 失敗路徑走 INPUT datagram
// （server 靜默丟棄）——Fix P 陷阱的 5 秒殘餘版本。
static volatile int enetReconnecting;

// §REVIEW-1118B：START A 與 START B 都從 ENet 送出且連線沒被拆掉之後才是 1。
// 在那之前 sendMessageEnet 若把控制訊息改走 QUIC INPUT datagram 並回成功，
// server 會丟掉這些 ptype，startControlStream 卻以為 host 已經看到 START。
static volatile int controlStreamStarted;
// 控制接收執行緒在啟動期走上失敗收尾（斷線、socket 錯誤、終止訊息）時設 1。
// startControlStream 看到就回失敗，不把這場當成已經開流。
static volatile int startupControlFailed;

static void noteStartupControlFailure(void) {
    // 已開流之後的斷線不記。下一場會在 initializeControlStream 把旗標清掉。
    if (!controlStreamStarted) {
        startupControlFailed = 1;
    }
}

// §Q-REMOTE Fix R.3：ENet 控制通道目前不可用（reconnect 進行中或
// peer 已銷毀）。peer 無鎖讀取與 lossStatsThread 既有寫法一致
// （指標讀取，做為路由提示足夠）。
static bool enetControlChannelDown(void) {
    return enetReconnectPending || enetReconnecting || peer == NULL;
}

// IDR 請求、RFI、LTR ACK 從 ENet 送不出去之後怎麼辦（SG_SENDFAIL_*）：見 StreamGuards.h 的
// §CTRL-RECONNECT-DROP 與 §CTRL-SENDFAIL-GRACE。多連線活著或重連中只丟掉這一則；兩條連線剛停頓一兩秒
// （ENet 還沒逾時）也一樣，影像／PONG 停了 SG_CTRL_SENDFAIL_GRACE_MS 才照原本結束整場。
static int ctrlSendFailAction(const char* what) {
    const bool reconnecting = enetReconnectPending || enetReconnecting;
    const bool linksAlive = vrLinksAlive();
    const uint32_t quietMs = ctrlSendFailQuietMs();
    const int action = sgCtrlSendFailAction(quicControlFallbackAvailable(), linksAlive, reconnecting, quietMs);
    if (action == SG_SENDFAIL_DROP && !linksAlive) {
        // 只有新加的這條路印（每秒最多一行）：多連線活著時丟掉是原本就有的行為，沒有印
        static uint32_t lastLogMs;
        const uint32_t nowMs = sgStampMs(PltGetMillis());
        if (lastLogMs == 0 || nowMs - lastLogMs >= 1000) {
            lastLogMs = nowMs;
            if (reconnecting) {
                Limelog("[VIPLE-CTRL] %s dropped: control connection is reconnecting and no link answered in the last second "
                        "(the reconnect loop decides whether the session ends)\n", what);
            }
            else {
                Limelog("[VIPLE-CTRL] %s dropped: control send failed while the session had traffic %u ms ago "
                        "(transient outage grace up to %u ms)\n", what, (unsigned int)quietMs,
                        (unsigned int)SG_CTRL_SENDFAIL_GRACE_MS);
            }
        }
    }
    return action;
}

// §M01-C：給 InputStream.c 用，與本檔 quicControlFallbackAvailable() 同義
//（failover 進行中 或 QUIC 傳輸活著）。舊版 InputStream 只看
// quicIsFailoverActive()，Wi-Fi-only 單一路徑的 failoverPromotedSlot 恆為
// -1，任何一次輸入送失敗都會 connectionTerminated + 輸入執行緒 return。
// 兩邊共用同一個判斷，避免條件各寫各的又漂移。
bool isQuicControlFallbackAvailable(void) {
    return quicControlFallbackAvailable();
}

// §REVIEW-1204 U089#1：給 InputStream.c 用，與其他控制訊息同一個條件（見 controlGraceAvailable 的註解）。
// 多連線沒有 QUIC，原本這時送一筆輸入失敗就直接結束整場，影像還在別的連線上好好地播。
// §CTRL-RECONNECT-DROP：控制連線正在重連時也一樣等（和 IDR 請求同一個道理：兩條連線剛好都停頓的那一兩秒，
// 一筆輸入送不出去不該結束整場；真的全斷由重連迴圈在 2 秒後結束，輸入執行緒看到 initialized 清掉就離開）。
bool isControlGraceAvailable(void) {
    // §CTRL-SENDFAIL-GRACE：controlGraceAvailable() 現在也包含「10 秒內還有影像或 PONG」的短暫停頓寬限。
    return controlGraceAvailable() || enetReconnectPending || enetReconnecting;
}

// §M01-C：LiGetEstimatedRttInfo() 的無鎖快照。上游「peer 永不消失」的
// 假設已被 §Q-ENET-RECONNECT 打破（重連會 enet_host_destroy 舊 client），
// 無鎖讀 peer 是 use-after-free 窗口；但也不能改成加
// enetMutex——呼叫端在 submitDecodeUnit 路徑（ffmpeg.cpp addVideoStats
// 每秒一次），而 controlReceiveThread 的 disconnectPending 分支會持鎖
// service 最長約 1.1 s（Windows SRWLock 不保證公平），等於拿視訊送解碼
// 去賭鎖。改由 controlReceiveThread 在已持鎖的 service 之後寫快照：
// peer 是 CONNECTED 才設 enetRttValid=1；銷毀／斷線前先清 0。
// rtt 與 var 可能來自相鄰兩次更新（撕裂），對統計顯示無害。
static volatile uint32_t enetRttSnap;
static volatile uint32_t enetRttVarSnap;
static volatile int enetRttValid;
// §Q-STALL-FALLBACK：ENet 最近一次收到 host 的 ACK 距今多久（ms；-1＝不是連線狀態或還沒收過）。
// 給 QUIC 的 IO 執行緒判斷「QUIC 停了但控制連線還通」，同樣只是無鎖快照
static volatile int enetAckQuietSnap = -1;
#endif

#ifdef VIPLE_MPQUIC
// §Q-STALL-FALLBACK：給 QuicTransport.c（IO 執行緒）讀；-1＝ENet 不在連線狀態
int ctrlEnetAckQuietMs(void) {
    return enetRttValid ? enetAckQuietSnap : -1;
}
#endif

static LINKED_BLOCKING_QUEUE referenceFrameControlQueue;
static LINKED_BLOCKING_QUEUE frameFecStatusQueue;
static LINKED_BLOCKING_QUEUE asyncCallbackQueue;
static PLT_EVENT idrFrameRequiredEvent;

// §IDR-RETRY：最近一次 LiRequestIdrFrame() 的時刻（PltGetMillis 截成 32 位元，差值用無號減法，迴繞無妨）。
// 任何執行緒都可能要 IDR（接收、解碼、控制），讀的是 VideoRecv 的計時重試：各自只有一個字的讀寫，
// 不加鎖；先寫時刻、VIPLE_RELEASE_FENCE、再寫 valid，讀的那邊先看 valid、VIPLE_ACQUIRE_FENCE、再讀時刻
//（§REVIEW-1120：只靠 volatile 在 arm64 擋不住 CPU 重排）。兩個請求同時寫時留下哪一個都可以（差不到 1 ms）。
static volatile uint32_t idrLastRequestMs;
static volatile int idrLastRequestValid;
// §STARTUP-SUM（2026-12-13）：這一場進了幾次 requestIdrFrame（含改走 QUIC 的），收場摘要用。
// 兩條控制執行緒都會呼叫，用原子遞增；主執行緒只讀。
static volatile long vipleIdrRequestCount;

static PPLT_CRYPTO_CONTEXT encryptionCtx;
static PPLT_CRYPTO_CONTEXT decryptionCtx;

#define CONN_IMMEDIATE_POOR_LOSS_RATE 30
#define CONN_CONSECUTIVE_POOR_LOSS_RATE 15
#define CONN_OKAY_LOSS_RATE 5
#define CONN_STATUS_SAMPLE_PERIOD 3000

#define IDX_START_A 0
#define IDX_REQUEST_IDR_FRAME 0
#define IDX_START_B 1
#define IDX_INVALIDATE_REF_FRAMES 2
#define IDX_LOSS_STATS 3
#define IDX_INPUT_DATA 5
#define IDX_RUMBLE_DATA 6
#define IDX_TERMINATION 7
#define IDX_HDR_INFO 8
#define IDX_RUMBLE_TRIGGER_DATA 9
#define IDX_SET_MOTION_EVENT 10
#define IDX_SET_RGB_LED 11
#define IDX_DS_ADAPTIVE_TRIGGERS 12
#define IDX_FPS_CHANGE 13  // VipleStream: dynamic FPS change (client→server)
#define IDX_SC_HID_FEATURE_REQ 14  // VipleStream §SC-HID: feature tunnel request (server→client)
// §VR：0x5508 VR_S2C 的偽 typeIndex。VR ptype 不進 packetTypes 表（不變式 3），
// 這個值只用在 QUEUED_ASYNC_CALLBACK.typeIndex，絕不可拿來索引 packetTypes[]、
// payloadLengths[]、preconstructedPayloads[]。
#define IDX_VIPLE_VR_S2C 0x100

#define CONTROL_STREAM_TIMEOUT_SEC 10
#define CONTROL_STREAM_LINGER_TIMEOUT_SEC 2

static const short packetTypesGen3[] = {
    0x1407, // Request IDR frame
    0x1410, // Start B
    0x1404, // Invalidate reference frames
    0x140c, // Loss Stats
    0x1417, // Frame Stats (unused)
    -1,     // Input data (unused)
    -1,     // Rumble data (unused)
    -1,     // Termination (unused)
    -1,     // HDR mode (unused)
    -1,     // Rumble triggers (unused)
    -1,     // Set motion event (unused)
    -1,     // Set RGB LED (unused)
    -1,     // Adaptive triggers (unused)
    -1,     // FPS change (unused)
    -1,     // SC-HID feature request (unused)
};
static const short packetTypesGen4[] = {
    0x0606, // Request IDR frame
    0x0609, // Start B
    0x0604, // Invalidate reference frames
    0x060a, // Loss Stats
    0x0611, // Frame Stats (unused)
    -1,     // Input data (unused)
    -1,     // Rumble data (unused)
    -1,     // Termination (unused)
    -1,     // HDR mode (unused)
    -1,     // Rumble triggers (unused)
    -1,     // Set motion event (unused)
    -1,     // Set RGB LED (unused)
    -1,     // Adaptive triggers (unused)
    -1,     // FPS change (unused)
    -1,     // SC-HID feature request (unused)
};
static const short packetTypesGen5[] = {
    0x0305, // Start A
    0x0307, // Start B
    0x0301, // Invalidate reference frames
    0x0201, // Loss Stats
    0x0204, // Frame Stats (unused)
    0x0207, // Input data
    -1,     // Rumble data (unused)
    -1,     // Termination (unused)
    -1,     // HDR mode (unknown)
    -1,     // Rumble triggers (unused)
    -1,     // Set motion event (unused)
    -1,     // Set RGB LED (unused)
    -1,     // Adaptive triggers (unused)
    -1,     // FPS change (unused)
    -1,     // SC-HID feature request (unused)
};
static const short packetTypesGen7[] = {
    0x0305, // Start A
    0x0307, // Start B
    0x0301, // Invalidate reference frames
    0x0201, // Loss Stats
    0x0204, // Frame Stats (unused)
    0x0206, // Input data
    0x010b, // Rumble data
    0x0100, // Termination
    0x010e, // HDR mode
    -1,     // Rumble triggers (unused)
    -1,     // Set motion event (unused)
    -1,     // Set RGB LED (unused)
    -1,     // Adaptive triggers (unused)
    -1,     // FPS change (unused)
    -1,     // SC-HID feature request (unused)
};
static const short packetTypesGen7Enc[] = {
    0x0302, // Request IDR frame
    0x0307, // Start B
    0x0301, // Invalidate reference frames
    0x0201, // Loss Stats
    0x0204, // Frame Stats (unused)
    0x0206, // Input data
    0x010b, // Rumble data
    0x0109, // Termination (extended)
    0x010e, // HDR mode
    0x5500, // Rumble triggers (Sunshine protocol extension)
    0x5501, // Set motion event (Sunshine protocol extension)
    0x5502, // Set RGB LED (Sunshine protocol extension)
    0x5503, // Set Adaptive Triggers (Sunshine protocol extension)
    0x5504, // FPS change (VipleStream protocol extension)
    0x5505, // SC-HID feature tunnel request (VipleStream §SC-HID)
};

static const char requestIdrFrameGen3[] = { 0, 0 };
static const int startBGen3[] = { 0, 0, 0, 0xa };

static const char requestIdrFrameGen4[] = { 0, 0 };
static const char startBGen4[] = { 0 };

static const char startAGen5[] = { 0, 0 };
static const char startBGen5[] = { 0 };

static const char requestIdrFrameGen7Enc[] = { 0, 0 };

static const short payloadLengthsGen3[] = {
    sizeof(requestIdrFrameGen3), // Request IDR frame
    sizeof(startBGen3), // Start B
    24, // Invalidate reference frames
    32, // Loss Stats
    64, // Frame Stats
    -1, // Input data
};
static const short payloadLengthsGen4[] = {
    sizeof(requestIdrFrameGen4), // Request IDR frame
    sizeof(startBGen4), // Start B
    24, // Invalidate reference frames
    32, // Loss Stats
    64, // Frame Stats
    -1, // Input data
};
static const short payloadLengthsGen5[] = {
    sizeof(startAGen5), // Start A
    sizeof(startBGen5), // Start B
    24, // Invalidate reference frames
    32, // Loss Stats
    80, // Frame Stats
    -1, // Input data
};
static const short payloadLengthsGen7[] = {
    sizeof(startAGen5), // Start A
    sizeof(startBGen5), // Start B
    24, // Invalidate reference frames
    32, // Loss Stats
    80, // Frame Stats
    -1, // Input data
};
static const short payloadLengthsGen7Enc[] = {
    sizeof(requestIdrFrameGen7Enc), // Request IDR frame
    sizeof(startBGen5), // Start B
    24, // Invalidate reference frames
    32, // Loss Stats
    80, // Frame Stats
    -1, // Input data
};

static const char* preconstructedPayloadsGen3[] = {
    requestIdrFrameGen3,
    (char*)startBGen3
};
static const char* preconstructedPayloadsGen4[] = {
    requestIdrFrameGen4,
    startBGen4
};
static const char* preconstructedPayloadsGen5[] = {
    startAGen5,
    startBGen5
};
static const char* preconstructedPayloadsGen7[] = {
    startAGen5,
    startBGen5
};
static const char* preconstructedPayloadsGen7Enc[] = {
    requestIdrFrameGen7Enc,
    startBGen5
};

static short* packetTypes;
static short* payloadLengths;
static char**preconstructedPayloads;
static bool supportsIdrFrameRequest;

#ifdef VIPLE_MPQUIC
// §Q-DUP-INPUT：輸入複製的送出端計數（10 秒彙總 log 用，只有 lossStats 執行緒歸零）。
// volatile 只是比照這支檔案既有的 g_ 計數寫法：讀到的數字可能少最後一兩筆，
// 只影響 log，不影響送出。
static volatile uint64_t dupInputEnetSent = 0;
static volatile uint64_t dupInputQuicCopies = 0;
static volatile uint64_t dupInputFallbacks = 0;
static uint64_t dupInputLogLastMs = 0;

// §Q-DUP-INPUT：這則加密控制訊息要不要額外送 QUIC 副本（每條可用路徑一份）。
// stream 開始之後才送：START A／B 在 controlStreamStarted 之後才算完成
// （startControlStream 在兩則都成功後才設旗標），所以開流前一律不複製。
// 斷線類照原路不送：0x5513 bye 與 termination 不走副本。
// VR tracking／C2S（0x5506／0x5507）也排除：host 對 0x5507 裡的
// LINK_HELLO subtype 明確只在 ENet 路徑處理（via_quic 時忽略），
// QUIC 先到會把那一則吞掉；且 dup 模式本來就只協商在非 VR 場次。
// 太大放不進 datagram 的由 quicSendDatagramAllPaths 回 -1，只走 ENet。
static bool dupCopyEnabledFor(short ptype) {
    if (!quicDupInputEnabled() || !controlStreamStarted) {
        return false;
    }
    if (ptype == (short)VIPLE_CTRL_BYE_PTYPE) {
        return false;
    }
    if (ptype == (short)VIPLE_VR_PTYPE_TRACKING || ptype == (short)VIPLE_VR_PTYPE_C2S) {
        return false;
    }
    if (packetTypes != NULL && packetTypes[IDX_TERMINATION] != -1 &&
        ptype == packetTypes[IDX_TERMINATION]) {
        return false;
    }
    return true;
}

// §Q-DUP-INPUT：訊息改走 QUIC 時的共用送出點（ENet 不可用／送失敗／failover 繞道三處）。
// dupCopyEnabledFor 為真就用逐路徑佇列在每條可用路徑各排一份（host 以同一個
// 加密 seq 去重只執行一次）；其餘情況維持原本的 quicSendDatagram 單選路徑，行為不變。
// 回 0＝至少一份排進去了、-1＝失敗（與 quicSendDatagram 相同的回傳語意）。
// 注意：呼叫端都已放掉 enetMutex 才呼叫這裡（鎖序：enetMutex 先放、picoquicMutex 後拿）。
static int quicSendDupAware(short ptype, unsigned char* data, int dataLen, bool isFallback) {
    if (dupCopyEnabledFor(ptype)) {
        int copies = quicSendDatagramAllPaths(QUIC_FLOW_INPUT, data, dataLen);
        if (copies > 0) {
            dupInputQuicCopies += (uint64_t)copies;
            if (isFallback) {
                dupInputFallbacks++;
            }
            return 0;
        }
        return -1;
    }
    return quicSendDatagram(QUIC_FLOW_INPUT, data, dataLen);
}

// §Q-DUP-INPUT 10 秒彙總（lossStats 執行緒每 100ms 呼叫一次）。
// client 看不到 host 的「先到」結果，這裡記的是送出端：
// enetSent＝已排進 ENet 且有做 QUIC 副本嘗試的訊息數（含非輸入控制訊息）、
// quicCopies＝QUIC 逐路徑排進去的副本總數、fallback＝ENet 不可用改走 QUIC 的訊息數。
// 不記按鍵內容。
static void dupInputLogTick(void) {
    uint64_t nowMs;
    uint64_t e, q, f;
    if (!quicDupInputEnabled()) {
        return;
    }
    nowMs = PltGetMillis();
    if (dupInputLogLastMs == 0) {
        dupInputLogLastMs = nowMs;
        return;
    }
    if (nowMs - dupInputLogLastMs < 10000) {
        return;
    }
    dupInputLogLastMs = nowMs;
    e = dupInputEnetSent; q = dupInputQuicCopies; f = dupInputFallbacks;
    if (e == 0 && q == 0 && f == 0) {
        return;
    }
    dupInputEnetSent = 0; dupInputQuicCopies = 0; dupInputFallbacks = 0;
    Limelog("[VIPLE-MPQUIC] §Q-DUP-INPUT 10s: enetSent=%llu quicCopies=%llu fallback=%llu\n",
            (unsigned long long)e, (unsigned long long)q, (unsigned long long)f);
}
#endif

#define LOSS_REPORT_INTERVAL_MS 50
#define PERIODIC_PING_INTERVAL_MS 100

// §VR 恢復狀態機（定義在 connectionDetectedFrameLoss 之前）
static void vrRecoveryInit(void);
static void vrRecoveryDestroy(void);
static void vrSendThreadFunc(void* context);
static void vrHandleS2CInline(const uint8_t* tlv, int length);
static void configureCtrlThrottle(ENetPeer* p);

// Initializes the control stream
// §VR-API-GATE (ultrareview #5)：VR 公開 API（LiSendVrMessage／Tracking／
// ReportVrLoss）的閘門。VrFlags 在 LiStartConnection 一開頭就設、在
// LiStopConnection 最後才清，比 enetMutex 與加密內容的生命週期寬：XR
// 執行緒每幀都在呼叫，重連建線那幾秒或收尾時會用到已刪除的 mutex 與
// 已釋放的 encryptionCtx。§REVIEW-1119：閘門改到 startControlStream 成功才開。
// initialize 之後 ENet 還在無鎖建立與失敗銷毀，這時放行會讓 XR 執行緒跟銷毀搶 peer。
// LiStopConnection 一進來就關。
static volatile bool vrApiReady = false;

void vrApiSetReady(bool ready) {
    vrApiReady = ready;
}

int initializeControlStream(void) {
    stopping = false;
    idrLastRequestValid = 0;  // §IDR-RETRY：上一場的請求時刻不可沿用
    idrLastRequestMs = 0;     // 時刻也一起清（這時還沒有其他執行緒在要 IDR）
    vipleIdrRequestCount = 0; // §STARTUP-SUM：每場重算
    PltCreateEvent(&idrFrameRequiredEvent);
    LbqInitializeLinkedBlockingQueue(&referenceFrameControlQueue, 20);
    LbqInitializeLinkedBlockingQueue(&frameFecStatusQueue, 8); // Limits number of frame status reports per periodic ping interval
    LbqInitializeLinkedBlockingQueue(&asyncCallbackQueue, 30);
    // §CTRL-LOCK-ONCE：只建一次（LiStartConnection 一次只有一條執行緒在跑，旗標不必加鎖）
    if (!enetMutexCreated) {
        PltCreatePersistentMutex(&enetMutex);
        enetMutexCreated = true;
    }
    vrRecoveryInit();

    encryptedControlStream = APP_VERSION_AT_LEAST(7, 1, 431);

    if (AppVersionQuad[0] == 3) {
        packetTypes = (short*)packetTypesGen3;
        payloadLengths = (short*)payloadLengthsGen3;
        preconstructedPayloads = (char**)preconstructedPayloadsGen3;
        supportsIdrFrameRequest = true;
    }
    else if (AppVersionQuad[0] == 4) {
        packetTypes = (short*)packetTypesGen4;
        payloadLengths = (short*)payloadLengthsGen4;
        preconstructedPayloads = (char**)preconstructedPayloadsGen4;
        supportsIdrFrameRequest = true;
    }
    else if (AppVersionQuad[0] == 5) {
        packetTypes = (short*)packetTypesGen5;
        payloadLengths = (short*)payloadLengthsGen5;
        preconstructedPayloads = (char**)preconstructedPayloadsGen5;
        supportsIdrFrameRequest = false;
    }
    else {
        if (encryptedControlStream) {
            packetTypes = (short*)packetTypesGen7Enc;
            payloadLengths = (short*)payloadLengthsGen7Enc;
            preconstructedPayloads = (char**)preconstructedPayloadsGen7Enc;
            supportsIdrFrameRequest = true;
        }
        else {
            packetTypes = (short*)packetTypesGen7;
            payloadLengths = (short*)payloadLengthsGen7;
            preconstructedPayloads = (char**)preconstructedPayloadsGen7;
            supportsIdrFrameRequest = false;
        }
    }

    lastGoodFrame = 0;
    lastSeenFrame = 0;
    disconnectPending = false;
    intervalGoodFrameCount = 0;
    intervalTotalFrameCount = 0;
    intervalStartTimeMs = 0;
    lastIntervalLossPercentage = 0;
    lastConnectionStatusUpdate = CONN_STATUS_OKAY;
    firstFrameTimeMs = 0;
    currentEnetSequenceNumber = 0;
    ctlReplayReset(&controlReplayWindow);  // §REVIEW-1214 U007#3'
    controlReplayDrops = 0;
    controlReplayLogMs = 0;
#ifdef VIPLE_MPQUIC
    enetReconnectPending = 0;
    enetReconnecting = 0; // §Q-REMOTE Fix R.3
    enetRttValid = 0;     // §M01-C：上一場 session 的 RTT 快照不可沿用
    enetAckQuietSnap = -1;
    controlStreamStarted = 0;
    startupControlFailed = 0;
    dupInputEnetSent = 0; dupInputQuicCopies = 0; dupInputFallbacks = 0;  // §Q-DUP-INPUT
    dupInputLogLastMs = 0;
#endif
    usePeriodicPing = APP_VERSION_AT_LEAST(7, 1, 415);
    encryptionCtx = PltCreateCryptoContext();
    decryptionCtx = PltCreateCryptoContext();
    hdrEnabled = false;
    serverCaptureVerdictLogged = -1;
    serverCursorState = -1;
    serverCaptureRepeatCount = 0;
    serverCapturePacked = 0;
    serverCaptureAtMs = 0;
    memset(&hdrMetadata, 0, sizeof(hdrMetadata));
    serverAudioStatus = -1;
    serverAudioStatusSeq = 0;
    memset(&audioHbState, 0, sizeof(audioHbState));
    audioHbClass = AUDIO_HB_CLASS_NONE;
    audioHbLastLogMs = 0;
    audioHbLoggedClass = AUDIO_HB_CLASS_NONE;
    hotspotStatusSeq = 0;
    memset((void*)hotspotStatusWords, 0, sizeof(hotspotStatusWords));

    return 0;
}

static void freeBasicLbqList(PLINKED_BLOCKING_QUEUE_ENTRY entry) {
    PLINKED_BLOCKING_QUEUE_ENTRY nextEntry;

    while (entry != NULL) {
        nextEntry = entry->flink;
        free(entry->data);
        entry = nextEntry;
    }
}

// Cleans up control stream
void destroyControlStream(void) {
    LC_ASSERT(stopping);
    vrApiReady = false;  // §VR-API-GATE
#ifdef VIPLE_MPQUIC
    // §REVIEW-1119：startControlStream 失敗不會走 stopControlStream。快照留著的話，
    // 銷毀之後 LiGetEstimatedRttInfo 仍回上一場的 RTT。
    enetRttValid = 0;
    enetAckQuietSnap = -1;
#endif
    // §REVIEW-1119：packetTypes 斷線後仍指著靜態表。LiRequestFpsChange 只看它，
    // 會在控制串流收掉之後上鎖。先清掉，這個公開 API 直接返回。
    packetTypes = NULL;
    payloadLengths = NULL;
    preconstructedPayloads = NULL;
    // §REVIEW-1118B：encryptControlMessage 只在已持 enetMutex 時使用 encryptionCtx。
    // 這裡先拿同一把鎖再銷毀，銷毀後立刻清成 NULL，後來的送出看到 NULL 就失敗，
    // 不會拿到已釋放的 context。mutex 不刪（§CTRL-LOCK-ONCE），這個時間點與之後都在。
    // 呼叫端是 LiStopConnection：stopControlStream 已 join 完控制、lossStats、
    // VrSend、IDR、async、RFI；啟動失敗時 startControlStream 也先 join 接收執行緒。
    // 這些路徑都先放鎖才返回。外部執行緒若還停在 sendMessageEnet，本鎖會等它放掉，
    // 它不會反過來等銷毀，所以不會死結。
    PltLockMutex(&enetMutex);
    if (encryptionCtx != NULL) {
        PltDestroyCryptoContext(encryptionCtx);
        encryptionCtx = NULL;
    }
    if (decryptionCtx != NULL) {
        PltDestroyCryptoContext(decryptionCtx);
        decryptionCtx = NULL;
    }
    PltUnlockMutex(&enetMutex);
    PltCloseEvent(&idrFrameRequiredEvent);
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&referenceFrameControlQueue));
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&frameFecStatusQueue));
    freeBasicLbqList(LbqDestroyLinkedBlockingQueue(&asyncCallbackQueue));

    vrRecoveryDestroy();
    // §CTRL-LOCK-ONCE：enetMutex 不刪，見宣告處
}

static void queueFrameInvalidationTuple(uint32_t startFrame, uint32_t endFrame) {
    // §F1-DBG-ASSERT（§FRZ-B3 同類）：上游原本在這裡
    // LC_ASSERT(startFrame <= endFrame)。反轉範圍只可能來自幀號狀態倒帶
    // （例：§FRZ-WATCHDOG 哨兵重置後採納了 failback 殘留的 stale 幀，
    // depacketizer 以舊的 startFrameNumber 回報較小的 frameIndex）。
    // Android 出貨的 native 是 NDK_DEBUG=1 建置、assert 生效，會在抵達
    // requestInvalidateReferenceFrames 的 §FRZ-B3 防衛之前就 SIGABRT；
    // release 版則把反轉 tuple 排進佇列、聚合後才被 §FRZ-B3 攔下改送 IDR。
    // 這裡直接改要 IDR，兩種建置行為一致，也不讓反轉 tuple 污染聚合範圍。
    // §REVIEW-1215 R078：不修——這裡、requestInvalidateReferenceFrames 與聚合處都用一般的無號比較，幀號跨過 2^32
    //（240 fps 要連續串流約 207 天）時合法範圍會被當成反轉而改送 IDR。改成 isBefore32 之後會把數值上 start > end 的
    // 範圍送上線，已發佈的 server 收到這種範圍怎麼處理沒有驗過；現況的後果只是多要一張 IDR。
    if (startFrame > endFrame) {
        static uint64_t lastInvalidTupleLogMs;
        uint64_t nowMs = PltGetMillis();
        if (lastInvalidTupleLogMs == 0 || nowMs - lastInvalidTupleLogMs >= 1000) {
            Limelog("[VIPLE-CTRL] Invalid frame loss range (%u to %u) — requesting IDR frame instead\n",
                    startFrame, endFrame);
            lastInvalidTupleLogMs = nowMs;
        }
        LiRequestIdrFrame();
        return;
    }

    if (isReferenceFrameInvalidationEnabled()) {
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        qfit = malloc(sizeof(*qfit));
        if (qfit != NULL) {
            *qfit = (QUEUED_REFERENCE_FRAME_CONTROL){
                .startFrame = startFrame,
                .endFrame = endFrame,
                .invalidate = true,
            };
            // §REVIEW-1215 R089：收場時佇列已經 shutdown，offer 回 LBQ_INTERRUPTED 而且不接管節點，這時也要 free
            int offerErr = LbqOfferQueueItem(&referenceFrameControlQueue, qfit, &qfit->entry);
            if (offerErr == LBQ_BOUND_EXCEEDED) {
                // Too many invalidation tuples, so we need an IDR frame now
                Limelog("RFI range list reached maximum size limit\n");
                free(qfit);
                LiRequestIdrFrame();
            }
            else if (offerErr != LBQ_SUCCESS) {
                free(qfit);
            }
        }
        else {
            LiRequestIdrFrame();
        }
    }
    else {
        LiRequestIdrFrame();
    }
}

// Request an IDR frame on demand by the decoder
void LiRequestIdrFrame(void) {
    // §PYROWAVE：每一幀都是 intra（server 每幀標 IDR），要 IDR 沒有意義；丟包時各條路徑
    // （frame loss、看門狗、解碼失敗）都會走到這裡，略過免得一直洗控制通道。
    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) {
        return;
    }

    // Any reference frame invalidation requests should be dropped now.
    // We require a full IDR frame to recover.
    freeBasicLbqList(LbqFlushQueueItems(&referenceFrameControlQueue));

    // §IDR-RETRY：記下時刻，depacketizer 的計時重試以「任何來源的上一次請求」為基準
    idrLastRequestMs = (uint32_t)PltGetMillis();
    VIPLE_RELEASE_FENCE();  // 時刻先可見，才公開 valid
    idrLastRequestValid = 1;

    // Request the IDR frame
    PltSetEvent(&idrFrameRequiredEvent);
}

// §IDR-RETRY：最近一次 IDR 請求的時刻（32 位元毫秒）。這一場還沒要過就回 false。
bool idrRequestLastTimeMs(uint32_t* lastMs) {
    if (!idrLastRequestValid) {
        return false;
    }
    VIPLE_ACQUIRE_FENCE();  // 看到 valid 之後才讀時刻
    *lastMs = idrLastRequestMs;
    return true;
}

// Forward declaration (defined later in this file)
static bool sendMessageAndForget(short ptype, short paylen, const void* payload, uint8_t channelId, uint32_t flags, bool moreData);

// VipleStream: Request dynamic FPS change from server
void LiRequestFpsChange(int newFps) {
    // §REVIEW-1119：packetTypes 不是 volatile，條件與送出各讀一次。銷毀把指標清成
    // NULL 的中間，第二次會解參考空指標。先抄到區域變數。vrApiReady 在開流成功前
    // 與 LiStopConnection 一進來就是關的，擋掉那兩段還去碰尚未持鎖的 ENet。
    short* types = packetTypes;
    if (!vrApiReady || stopping || types == NULL || types[IDX_FPS_CHANGE] == -1) {
        Limelog("FPS change not supported on this protocol version\n");
        return;
    }

    videoNoteRequestedFps(newFps);  // §RTP-FRAME-JUMP：要在送出之前

    uint32_t payload = LE32((uint32_t)newFps);
    if (!sendMessageAndForget(types[IDX_FPS_CHANGE],
                              sizeof(payload),
                              &payload,
                              CTRL_CHANNEL_GENERIC,
                              ENET_PACKET_FLAG_RELIABLE,
                              false)) {
        Limelog("FPS change request failed: %d\n", (int)LastSocketError());
        return;
    }

    Limelog("FPS change request sent: %d fps\n", newFps);
}

// §VIEW-PHASE：把 pacer 等垂直同步的等待彙總（p05／p50，約每秒一則）送給主機。
// 沒協商到（StreamConfig.viewPhase＝0，舊 host 或這一場沒談成）直接回 -1 不送任何東西；
// 串流結束中／還沒開始也回 -1。送不出去回 -1，呼叫端自己決定下一個窗再送（不要因此收場）。
int LiSendViewPhaseReport(bool enabled, uint32_t seq, uint32_t waitP05Us, uint32_t waitP50Us,
                          uint32_t screenPeriodUs, uint32_t streamFpsX100, uint16_t samples) {
    uint8_t payload[VIPLE_VIEW_PHASE_WIRE_SIZE];

    if (!vrApiReady || stopping || StreamConfig.viewPhase == 0) {
        return -1;
    }
    viewPhaseEncode(enabled, seq, waitP05Us, waitP50Us, screenPeriodUs, streamFpsX100, samples, payload);
    if (!sendMessageAndForget((short)VIPLE_VIEW_PHASE_PTYPE, (short)sizeof(payload), payload,
                              CTRL_CHANNEL_GENERIC, ENET_PACKET_FLAG_RELIABLE, false)) {
        return -1;
    }
    return 0;
}

// §CLIENT-CURSOR：告訴主機影像裡要不要畫游標（0x5517）。沒協商到（StreamConfig.clientCursor＝0）
// 直接回 -1 不送任何東西；串流結束中／還沒開始也回 -1。
int LiSendClientCursorDraw(bool clientDraws) {
    uint8_t payload[VIPLE_CC_C2S_SIZE];

    if (!vrApiReady || stopping || StreamConfig.clientCursor == 0) {
        return -1;
    }
    vipleCcEncodeDraw(clientDraws, payload);
    if (!sendMessageAndForget((short)VIPLE_CC_C2S_PTYPE, (short)sizeof(payload), payload,
                              CTRL_CHANNEL_GENERIC, ENET_PACKET_FLAG_RELIABLE, false)) {
        return -1;
    }
    return 0;
}

// ── §VR 恢復狀態機（docs/vr_architecture.md §2.3「VR 恢復」）──────────────
//
// recovery=intra 時掉幀不等 IDR：depacketizer 照常把後續幀送進 decoder（畫面
// 局部破圖、由 intra refresh 自癒），這裡送 0x5507/09 LOSS（VR channel
// UNSEQUENCED，一次送 2 份）請 server 開一波 intra refresh。degraded 期間：
//   • 收到 REFRESH_START 且 startFrame > lastLost → 等這一波帶 REFRESH_DONE
//     的那一幀，收到就結束 degraded；
//   • 2×RTT+20 ms 內沒收到 REFRESH_START → 重送 LOSS；
//   • 重送 3 次仍沒回應，或等了 500 ms → 退回 IDR；
//   • 任何晚於 lastLost 的 IDR 幀都結束 degraded。
// 狀態會被 VideoRecv、控制接收、decoder（LiReportVrLoss）、lossStats 四條
// 執行緒存取，一律持 vrRecMutex；送封包一律在鎖外做（不與 enetMutex 交錯）。

#define VR_LOSS_RESEND_MAX        3
#define VR_LOSS_RESEND_BASE_MS    20
#define VR_UNANSWERED_IDR_MS      500
#define VR_WAVE_TIMEOUT_MS        1000
#define VR_IDR_RETRY_MS           1000
#define VR_STATS_LOG_INTERVAL_MS  10000
#define VR_SEND_TICK_MS           2     // VrSend 執行緒等待的下限（期限已到或快到時）
// §PERF-1113：VrSend 改成「有事才醒」。等待上限：degraded／第二份 LOSS 待送時 20 ms（期限算漏的保險；
// §VR-LOSS-NO-IDR-PATH 那兩個分支看的是連線狀態、沒有期限可算，也靠這個上限），平常 100 ms（收包報告的週期）。
#define VR_SEND_WAIT_BUSY_MAX_MS  20
#define VR_SEND_WAIT_IDLE_MAX_MS  100
#define VR_LOSS_TWIN_DELAY_MS     5     // LOSS 第二份延後送（分開兩個 datagram，避開同一個 burst）
#define VR_TRACKING_FAIL_BACKOFF  3
#define VR_TRACKING_BACKOFF_MS    1000

typedef enum {
    VR_ACTION_NONE = 0,
    VR_ACTION_RESEND_LOSS,
    VR_ACTION_REQUEST_IDR,
} VR_RECOVERY_ACTION;

static PLT_MUTEX vrRecMutex;
static bool vrRecMutexCreated;  // §CTRL-LOCK-ONCE
static bool vrSessionAtInit;  // initializeControlStream 當下是否為 VR session（final 統計用）
static struct {
    bool degraded;
    bool refreshSeen;         // 已收到涵蓋 lastLost 的 REFRESH_START
    bool idrRequested;        // 已退回 IDR，等 IDR 幀
    uint32_t firstLost;
    uint32_t lastLost;
    uint32_t waveStart;
    uint32_t waveEnd;
    bool doneSeen;            // §VR-RFI-EARLY：這次 degraded 期間收過帶 REFRESH_DONE 的幀
    uint32_t lastDone;        // 最近一張
    uint64_t degradedSinceMs;
    uint64_t pendingSinceMs;  // 目前這個「還沒得到 REFRESH_START」的請求從何時開始
    uint64_t lastLossSendMs;
    uint64_t refreshSeenMs;
    uint64_t idrRequestedMs;
    int resendCount;
    // 待 VrSend 執行緒送出的 LOSS（視訊與 decoder 執行緒只登記，不碰 enetMutex）
    bool lossSendPending;
    uint8_t lossSendReason;
    // §FEC-STATUS-FAST：有收不齊的幀的 FEC 狀態剛排進佇列，請 VrSend 提早送（影像接收執行緒在鎖內設、VrSend 取走）
    bool fecFlushPending;
    // §REVIEW-1118B：兩格。新的 LOSS 若直接覆寫，還沒送的第二份會消失。
    struct {
        bool pending;
        uint64_t dueMs;
        uint32_t firstLost;
        uint32_t lastLost;
        uint8_t reason;
    } twin[2];
    // 統計（10 秒區間與整場）
    uint32_t lossEvents, lossSends, lossResends, refreshRx, refreshStale;
    uint32_t recovered, idrFallbacks;
    uint32_t rttSamples, rttMaxMs;
    uint64_t rttSumMs;
    uint32_t recoverSamples, recoverMaxMs;
    uint64_t recoverSumMs;
    uint32_t totalLossEvents, totalRecovered, totalIdrFallbacks, totalRefreshRx;
    uint64_t lastStatsLogMs;
} vrRec;
// §VR：LOSS 送出與重送／退回 IDR 的計時由這條執行緒負責（只在 VR session 建立）。
// §M01-C 規定視訊路徑不得碰 enetMutex（controlReceiveThread 的 disconnectPending
// 分支可能持鎖 service 將近 1 秒），而送 LOSS 要加密＋enet_host_service。
static PLT_THREAD vrSendThread;
static bool vrSendThreadStarted;
// §REVIEW-1119：lossStats 正在代跑 vrSendTick。跟 vrSendThreadStarted 同一把 vrRecMutex。
static int vrSendFallbackBusy;
// §PERF-1113：VrSend 在這個條件變數上等（配 vrRecMutex）；登記 LOSS 或結束串流時 signal
static PLT_COND vrSendCond;
// §ABR-ADAPT：下一則 FRAME_FEEDBACK 最早什麼時候送（隔 100 ms；VrSend 的等待逾時會對到這個時間）
static uint64_t vrFbDueMs;
// 送失敗的那一則留著下一輪先重送（失敗通常就是傳送緩衝滿了；丟掉的話 server 少算這段收到的位元組，會把它看成鏈路飽和）
static uint8_t vrFbPendingTlv[2 + sizeof(VIPLE_VR_TLV_FRAME_FEEDBACK_HDR) + VIPLE_VR_FRAME_FEEDBACK_MAX * sizeof(VIPLE_VR_FRAME_FEEDBACK_REC)];
static int vrFbPendingLen;
// §FEC-STATUS-FAST（2026-12-06）：外地的 VR 場次，收不齊的幀的 FEC 狀態不等 lossStats 每 100 ms 的那一批，由 VrSend
// 馬上送（限速與理由見 StreamGuards.h）。vrFecFastOn 在 vrRecoveryInit 決定、整場不變；vrFecFast 與兩個計數只有
// 跑 vrSendTick 的那條執行緒碰（和 vrFbPending* 一樣）。
static bool vrFecFastOn;
static SG_FECFAST vrFecFast;
static uint32_t vrFecFastFlushes, vrFecFastSent;
static volatile int vrTrackingConsecutiveFails;
static volatile uint64_t vrTrackingBackoffUntilMs;
static volatile uint32_t vrTrackingSent, vrTrackingDropped;
#ifdef VIPLE_MPQUIC
// §VR：QUIC keepalive（lossStats 執行緒每 100 ms 一輪，5 輪 = 500 ms 送一次）
#define VR_QUIC_KEEPALIVE_TICKS 5
static int vrQuicKeepaliveTicks;
#endif

static void vrRecoveryInit(void) {
    // §CTRL-LOCK-ONCE：vrRecMutex 與配它的條件變數在行程期間只建一次、不刪（理由同 enetMutex）：
    // 影像接收、解碼與 XR 執行緒都會進 vrRecovery*，結束串流的瞬間可能還有人正要上鎖。
    if (!vrRecMutexCreated) {
        PltCreatePersistentMutex(&vrRecMutex);
        PltCreatePersistentConditionVariable(&vrSendCond, &vrRecMutex);
        vrRecMutexCreated = true;
    }
    // 上一場可能還有晚到的人握著鎖在改 vrRec：歸零也要在鎖內
    PltLockMutex(&vrRecMutex);
    memset(&vrRec, 0, sizeof(vrRec));
    PltUnlockMutex(&vrRecMutex);
    vrSessionAtInit = (VrFlags & VIPLE_VR_SF_ENABLED) != 0;
    vrSendThreadStarted = false;
    vrSendFallbackBusy = 0;
    vrFbDueMs = 0;
    vrFbPendingLen = 0;
    // §FEC-STATUS-FAST：這時位址已經解析完（streamingRemotely 不會再是 AUTO）、VR 也協商完了
    vrFecFastOn = sgFecFastSession(vrSessionAtInit, StreamConfig.streamingRemotely == STREAM_CFG_REMOTE);
    sgFecFastReset(&vrFecFast);
    vrFecFastFlushes = 0;
    vrFecFastSent = 0;
    if (vrFecFastOn) {
        Limelog("[VIPLE-FEC-FAST] on (remote VR session): FEC status of a frame that cannot be rebuilt is sent at once, "
                "at least %u ms apart, up to %u per %u ms\n",
                SG_FECFAST_MIN_GAP_MS, SG_FECFAST_BURST, SG_FECFAST_REFILL_MS);
    }
    vrTrackingConsecutiveFails = 0;
    vrTrackingBackoffUntilMs = 0;
    vrTrackingSent = 0;
    vrTrackingDropped = 0;
#ifdef VIPLE_MPQUIC
    vrQuicKeepaliveTicks = 0;
#endif
}

static void vrRecoveryDestroy(void) {
    if (vrSessionAtInit) {
        Limelog("[VIPLE-VR-LOSS] (final) lossEvents=%u recovered=%u idrFallbacks=%u refreshRx=%u "
                "tracking sent=%u dropped=%u\n",
                vrRec.totalLossEvents, vrRec.totalRecovered, vrRec.totalIdrFallbacks,
                vrRec.totalRefreshRx, vrTrackingSent, vrTrackingDropped);
    }
    if (vrFecFastOn) {
        Limelog("[VIPLE-FEC-FAST] (final) early sends=%u statuses=%u\n", vrFecFastFlushes, vrFecFastSent);
    }
    vrFecFastOn = false;
    // §CTRL-LOCK-ONCE：vrRecMutex／vrSendCond 不刪，見 vrRecoveryInit
}

static bool vrIntraRecoveryActive(void) {
    return (VrFlags & VIPLE_VR_SF_ENABLED) && (VrFlags & VIPLE_VR_SF_RECOVERY_INTRA);
}

static uint32_t vrGetEnetRttMs(void) {
#ifdef VIPLE_MPQUIC
    // §REVIEW-1118B：degraded 時每拍鎖 enetMutex，會被斷線 service（最長約 1.1 秒）卡住，
    // LOSS 重送整段停住。快照是控制接收執行緒在持鎖 service 之後寫的，有快照就直接讀。
    // §REVIEW-1119：沒有快照就是 peer 已斷或正在拆（物件可能還在）。再去鎖會跟
    // disconnectPending 裡最長 1 秒的 service 互搶，VrSend 整段停住。這個窗口 RTT 當 0
    //（重送間隔落到 20 ms 下限），跟 LiGetEstimatedRttInfo 一樣不碰 peer。
    return enetRttValid ? enetRttSnap : 0;
#else
    uint32_t rtt = 0;
    PltLockMutex(&enetMutex);
    if (peer != NULL) {
        rtt = peer->roundTripTime;
    }
    PltUnlockMutex(&enetMutex);
    return rtt;
#endif
}

// 送一份 LOSS（只能在 VrSend 執行緒或退回路徑呼叫：會持 enetMutex）
static void vrSendLossOnce(uint32_t firstLost, uint32_t lastLost, uint8_t reason) {
    uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_LOSS)];
    VIPLE_VR_TLV_LOSS loss;

    loss.firstLost = firstLost;
    loss.lastLost = lastLost;
    loss.reason = reason;
    tlv[0] = VIPLE_VR_C2S_LOSS;
    tlv[1] = (uint8_t)sizeof(loss);
    memcpy(&tlv[2], &loss, sizeof(loss));

    // §VR-LINK-CTRL：server 同意的話，在每條已確認的連線各送一份，不走綁在 session 位址的 ENet——那條鏈路變弱時
    // 回報會掉或晚到（2026-10-07 頭盔實測：走到適配器收不到的位置後等不到回應，退回 IDR 花了 832 ms）。
    // 兩條路只走一條：server 的去重只認 50 ms 內的同一筆，晚到的那一份會白開一波。沒有可用連線時照舊走 ENet。
    if (vrmlSendCtrl(tlv, (int)sizeof(tlv)) > 0) {
        return;
    }

    sendMessageAndForget(VIPLE_VR_PTYPE_C2S, (short)sizeof(tlv), tlv,
                         VIPLE_VR_CTRL_CHANNEL, ENET_PACKET_FLAG_UNSEQUENCED, false);
}

// §PERF-1113（A33）：10 秒區間統計的那一行不在 vrRecMutex 內印——VideoRecv 每組好一幀都要拿這把鎖，
// VrSend、控制接收、decoder 也在等它。鎖內只把數字抄進這個結構並歸零，放鎖之後由呼叫端印（vrLogStats）。
typedef struct {
    bool due;
    bool degraded;
    uint32_t lossEvents, lossSends, lossResends, refreshRx, refreshStale;
    uint32_t recovered, idrFallbacks;
    uint32_t rttAvgMs, rttMaxMs;
    uint32_t recoverAvgMs, recoverMaxMs;
} VR_LOSS_STATS_SNAPSHOT;

// §REVIEW-1203（同 §Q-JITTER-CLOCK）：vrRec 的時間戳由好幾條執行緒（VideoRecv／decoder、VrSend、控制接收）
// 在鎖裡寫，各自的 now 卻是在拿鎖之前讀的。後拿到鎖的那條用比較早的 now 去減別人剛寫進去、比較晚的時間戳，
// 無號相減下溢成約 1.8e19 ms：VrSend 會把剛登記的 LOSS 當成「早就沒回應」立刻退回 IDR、或馬上重送，
// 剛收到的 REFRESH_START 也被當成逾時。時間差一律用這個飽和相減（還沒到＝0）。
static uint64_t vrElapsedMs(uint64_t now, uint64_t then) {
    return now > then ? now - then : 0;
}

// 持 vrRecMutex 呼叫：每 10 秒（有動靜時）把區間統計抄進 snap（snap->due）並歸零
static void vrTakeStatsLocked(uint64_t now, VR_LOSS_STATS_SNAPSHOT* snap) {
    snap->due = false;
    if (vrRec.lastStatsLogMs == 0) {
        vrRec.lastStatsLogMs = now;
        return;
    }
    if (vrElapsedMs(now, vrRec.lastStatsLogMs) < VR_STATS_LOG_INTERVAL_MS) {
        return;
    }
    if (vrRec.lossEvents || vrRec.refreshRx || vrRec.idrFallbacks || vrRec.degraded) {
        snap->due = true;
        snap->degraded = vrRec.degraded;
        snap->lossEvents = vrRec.lossEvents;
        snap->lossSends = vrRec.lossSends;
        snap->lossResends = vrRec.lossResends;
        snap->refreshRx = vrRec.refreshRx;
        snap->refreshStale = vrRec.refreshStale;
        snap->recovered = vrRec.recovered;
        snap->idrFallbacks = vrRec.idrFallbacks;
        snap->rttAvgMs = vrRec.rttSamples ? (uint32_t)(vrRec.rttSumMs / vrRec.rttSamples) : 0;
        snap->rttMaxMs = vrRec.rttMaxMs;
        snap->recoverAvgMs = vrRec.recoverSamples ? (uint32_t)(vrRec.recoverSumMs / vrRec.recoverSamples) : 0;
        snap->recoverMaxMs = vrRec.recoverMaxMs;
    }
    vrRec.lossEvents = vrRec.lossSends = vrRec.lossResends = vrRec.refreshRx = vrRec.refreshStale = 0;
    vrRec.recovered = vrRec.idrFallbacks = 0;
    vrRec.rttSamples = vrRec.rttMaxMs = 0;
    vrRec.rttSumMs = 0;
    vrRec.recoverSamples = vrRec.recoverMaxMs = 0;
    vrRec.recoverSumMs = 0;
    vrRec.lastStatsLogMs = now;
}

// 放掉 vrRecMutex 之後呼叫：印 vrTakeStatsLocked 抄出來的那一行（沒到期就什麼都不做）
static void vrLogStats(const VR_LOSS_STATS_SNAPSHOT* snap) {
    if (!snap->due) {
        return;
    }
    Limelog("[VIPLE-VR-LOSS] 10s: lossEvents=%u sends=%u resends=%u refreshRx=%u stale=%u "
            "recovered=%u idrFallback=%u lossToRefresh avg=%ums max=%ums recover avg=%ums max=%ums%s\n",
            snap->lossEvents, snap->lossSends, snap->lossResends, snap->refreshRx, snap->refreshStale,
            snap->recovered, snap->idrFallbacks,
            snap->rttAvgMs, snap->rttMaxMs,
            snap->recoverAvgMs, snap->recoverMaxMs,
            snap->degraded ? " (still degraded)" : "");
}

// 持 vrRecMutex 呼叫：決定逾時動作（實際送出由呼叫端在鎖外做）
static VR_RECOVERY_ACTION vrEvaluateTimersLocked(uint64_t now, uint32_t rttMs,
                                                 uint32_t* firstLost, uint32_t* lastLost) {
    if (!vrRec.degraded) {
        return VR_ACTION_NONE;
    }

    if (vrRec.idrRequested) {
#ifdef VIPLE_MPQUIC
        // §VR-LOSS-NO-IDR-PATH：IDR 鎖住之後 ENet 才斷——解鎖、回到走連線的 LOSS
        if (enetControlChannelDown() && !quicControlFallbackAvailable() && vrLinksAlive()) {
            vrRec.idrRequested = false;
            vrRec.refreshSeen = false;
            vrRec.pendingSinceMs = now;
            vrRec.resendCount = 0;
            vrRec.lossResends++;
            vrRec.lastLossSendMs = now;
            *firstLost = vrRec.firstLost;
            *lastLost = vrRec.lastLost;
            return VR_ACTION_RESEND_LOSS;
        }
#endif
        if (vrElapsedMs(now, vrRec.idrRequestedMs) >= VR_IDR_RETRY_MS) {
            vrRec.idrRequestedMs = now;
            return VR_ACTION_REQUEST_IDR;
        }
        return VR_ACTION_NONE;
    }

    if (vrRec.refreshSeen) {
        // 已收到 REFRESH_START，但這一波的 REFRESH_DONE 遲遲沒到（那一幀可能也掉了
        // 卻沒被偵測到）：當成沒回應，重新要一波
        if (vrElapsedMs(now, vrRec.refreshSeenMs) < VR_WAVE_TIMEOUT_MS) {
            return VR_ACTION_NONE;
        }
        vrRec.refreshSeen = false;
        vrRec.pendingSinceMs = now;
        vrRec.resendCount = 0;
    }

    if (vrRec.resendCount >= VR_LOSS_RESEND_MAX || vrElapsedMs(now, vrRec.pendingSinceMs) >= VR_UNANSWERED_IDR_MS) {
#ifdef VIPLE_MPQUIC
        // §VR-LOSS-NO-IDR-PATH (ultrareview #5)：ENet 斷、QUIC 不能當控制通道、只剩多連線
        // 活著（§VR-LINK-GRACE）時，IDR 請求一定被 requestIdrFrame 丟掉；照舊鎖進
        // idrRequested 會停掉唯一還送得到的 LOSS（走連線）並忽略 REFRESH_START，
        // 畫面一路花到 ENet 重連。改成重新開始這一輪 LOSS 重送。
        if (enetControlChannelDown() && !quicControlFallbackAvailable() && vrLinksAlive()) {
            vrRec.pendingSinceMs = now;
            vrRec.resendCount = 0;
            vrRec.lossResends++;
            vrRec.lastLossSendMs = now;
            *firstLost = vrRec.firstLost;
            *lastLost = vrRec.lastLost;
            return VR_ACTION_RESEND_LOSS;
        }
#endif
        vrRec.idrRequested = true;
        vrRec.idrRequestedMs = now;
        vrRec.idrFallbacks++;
        vrRec.totalIdrFallbacks++;
        // §REVIEW-1119：改走 IDR 後若還送排隊的 LOSS，server 會把上一波重開。
        vrRec.lossSendPending = false;
        vrRec.twin[0].pending = false;
        vrRec.twin[1].pending = false;
        return VR_ACTION_REQUEST_IDR;
    }

    if (vrElapsedMs(now, vrRec.lastLossSendMs) >= 2 * (uint64_t)rttMs + VR_LOSS_RESEND_BASE_MS) {
        vrRec.resendCount++;
        vrRec.lossResends++;
        vrRec.lastLossSendMs = now;
        *firstLost = vrRec.firstLost;
        *lastLost = vrRec.lastLost;
        return VR_ACTION_RESEND_LOSS;
    }

    return VR_ACTION_NONE;
}

// 持 vrRecMutex。把 LOSS 的第二份放進空格。兩格都還有沒送的，就把較早到期的那格交回呼叫端
//（放鎖後送），新的這一筆佔用空出來的格子。不能在這裡送：送封包會再拿 enetMutex。
static void vrStageTwinLocked(uint64_t now, uint32_t firstLost, uint32_t lastLost, uint8_t reason,
                              int* haveEvict, uint32_t* evictFirst, uint32_t* evictLast, uint8_t* evictReason) {
    int i;
    int freeSlot = -1;
    int oldest = 0;

    *haveEvict = 0;
    for (i = 0; i < 2; i++) {
        if (!vrRec.twin[i].pending) {
            freeSlot = i;
            break;
        }
        if (vrRec.twin[i].dueMs < vrRec.twin[oldest].dueMs) {
            oldest = i;
        }
    }
    if (freeSlot < 0) {
        *haveEvict = 1;
        *evictFirst = vrRec.twin[oldest].firstLost;
        *evictLast = vrRec.twin[oldest].lastLost;
        *evictReason = vrRec.twin[oldest].reason;
        freeSlot = oldest;
    }
    vrRec.twin[freeSlot].pending = true;
    vrRec.twin[freeSlot].dueMs = now + VR_LOSS_TWIN_DELAY_MS;
    vrRec.twin[freeSlot].firstLost = firstLost;
    vrRec.twin[freeSlot].lastLost = lastLost;
    vrRec.twin[freeSlot].reason = reason;
}

static void vrPerformAction(VR_RECOVERY_ACTION action, uint32_t firstLost, uint32_t lastLost) {
    switch (action) {
    case VR_ACTION_RESEND_LOSS:
        vrSendLossOnce(firstLost, lastLost, VIPLE_VR_LOSS_RESEND);
        break;
    case VR_ACTION_REQUEST_IDR:
        Limelog("[VIPLE-VR-LOSS] no refresh response — falling back to IDR (lost %u..%u)\n",
                firstLost, lastLost);
        LiRequestIdrFrame();
        break;
    default:
        break;
    }
}

// 呼叫端是 VideoRecv（depacketizer）或 decoder 執行緒：只更新狀態、登記待送的 LOSS，
// 實際送出交給 VrSend 執行緒（不碰 enetMutex）。
static void vrRecoveryReportLoss(uint32_t firstLost, uint32_t lastLost, uint8_t reason) {
    uint64_t now = PltGetMillis();
    bool send = false;
    bool sendNow = false;
    bool sendEvict = false;
    uint32_t sendFirst = 0, sendLast = 0;
    uint32_t evictFirst = 0, evictLast = 0;
    uint8_t evictReason = 0;

    if (isBefore32(lastLost, firstLost)) {
        // 反轉範圍只可能來自幀號狀態倒帶（見 queueFrameInvalidationTuple 的 §F1-DBG-ASSERT），
        // 只回報比較晚的那一端
        static uint64_t lastInvalidLogMs;
        if (lastInvalidLogMs == 0 || vrElapsedMs(now, lastInvalidLogMs) >= 1000) {
            Limelog("[VIPLE-VR-LOSS] invalid loss range %u..%u — using %u\n", firstLost, lastLost, firstLost);
            lastInvalidLogMs = now;
        }
        lastLost = firstLost;
    }

    PltLockMutex(&vrRecMutex);
    vrRec.lossEvents++;
    vrRec.totalLossEvents++;
    if (!vrRec.degraded) {
        vrRec.degraded = true;
        vrRec.refreshSeen = false;
        vrRec.idrRequested = false;
        vrRec.doneSeen = false;
        vrRec.firstLost = firstLost;
        vrRec.lastLost = lastLost;
        vrRec.degradedSinceMs = now;
        vrRec.pendingSinceMs = now;
        vrRec.resendCount = 0;
        send = true;
    }
    else if (isBefore32(vrRec.lastLost, lastLost)) {
        // 更晚的新掉幀：擴大範圍。如果已經收到的那一波是在新掉幀之前開始的，
        // 它不保證涵蓋新掉幀 → 重新要一波（server 端會重啟 wave）
        vrRec.lastLost = lastLost;
        if (vrRec.refreshSeen && !isBefore32(lastLost, vrRec.waveStart)) {
            vrRec.refreshSeen = false;
            vrRec.pendingSinceMs = now;
            vrRec.resendCount = 0;
        }
        // §REVIEW-1119：這一波的起點已經晚於新的掉幀，wave 涵蓋得到。再送 LOSS 會讓 server 重開一波，
        // refreshSeen 仍是 true，新的 REFRESH_START 會被當成過期丟掉，然後空等 VR_WAVE_TIMEOUT_MS。
        send = !vrRec.idrRequested && !vrRec.refreshSeen;
    }
    // §VR-AV1-RFI：已經因為網路丟幀在等恢復點，decoder 又回報更早的幀有錯。depacketizer 這時只認 IDR（vrHoldIdrOnly），
    // 要讓 server 也知道（reason=DECODE_ERROR → 改送 IDR），否則它送來的作廢參考幀會被一直扣下，等到逾時才恢復
    if (!send && reason == VIPLE_VR_LOSS_DECODE_ERROR && (VrFlags & VIPLE_VR_SF_HOLD_RFI) != 0 && !vrRec.idrRequested) {
        send = true;
    }
    // 其餘情況：範圍已涵蓋，交給逾時重送
    if (send) {
        vrRec.lastLossSendMs = now;
        vrRec.lossSends++;
        if (vrSendThreadStarted) {
            vrRec.lossSendPending = true;
            vrRec.lossSendReason = reason;
            // §PERF-1113：叫醒 VrSend 立刻送（原本要等它下一個 2 ms 的輪詢）
            PltSignalConditionVariable(&vrSendCond);
        }
        else {
            // §REVIEW-1118B：VrSend 執行緒沒起來時只同步送第一份。第二份放進 twin，
            // 等 lossStats 的 vrSendTick 送出。不在視訊執行緒上睡（那會卡住整幀）。
            // 兩格都滿就把較早的那份一起送走，不讓新的 loss 蓋掉它。
            int haveEvict = 0;
            sendNow = true;
            sendFirst = vrRec.firstLost;
            sendLast = vrRec.lastLost;
            vrStageTwinLocked(now, sendFirst, sendLast, reason,
                              &haveEvict, &evictFirst, &evictLast, &evictReason);
            sendEvict = haveEvict != 0;
        }
    }
    PltUnlockMutex(&vrRecMutex);

    if (sendEvict) {
        vrSendLossOnce(evictFirst, evictLast, evictReason);
    }
    if (sendNow) {
        vrSendLossOnce(sendFirst, sendLast, reason);
    }
}

// 呼叫端必須持有 vrRecMutex
static void vrMarkRecoveredLocked(uint64_t now) {
    uint32_t tookMs = (uint32_t)vrElapsedMs(now, vrRec.degradedSinceMs);
    vrRec.degraded = false;
    vrRec.refreshSeen = false;
    vrRec.idrRequested = false;
    // §REVIEW-1119：已經恢復。留下的 LOSS 會讓 server 再開一波。
    vrRec.lossSendPending = false;
    vrRec.twin[0].pending = false;
    vrRec.twin[1].pending = false;
    vrRec.recovered++;
    vrRec.totalRecovered++;
    vrRec.recoverSamples++;
    vrRec.recoverSumMs += tookMs;
    if (tookMs > vrRec.recoverMaxMs) {
        vrRec.recoverMaxMs = tookMs;
    }
}

static void vrRecoveryOnRefreshStart(uint32_t startFrame, uint8_t frameCnt) {
    uint64_t now = PltGetMillis();

    PltLockMutex(&vrRecMutex);
    if (vrRec.degraded && !vrRec.refreshSeen && !vrRec.idrRequested &&
            isBefore32(vrRec.lastLost, startFrame)) {
        uint32_t waitMs = (uint32_t)vrElapsedMs(now, vrRec.pendingSinceMs);
        vrRec.refreshSeen = true;
        vrRec.waveStart = startFrame;
        vrRec.waveEnd = startFrame + (frameCnt ? frameCnt : 1) - 1;
        vrRec.refreshSeenMs = now;
        // §REVIEW-1119：這一波已涵蓋 lastLost。還沒送的 LOSS 照送會讓 server 重開 wave，
        // 新的 REFRESH_START 又被當成過期丟掉。比 startFrame 更晚的 twin 留著。
        vrRec.lossSendPending = false;
        if (vrRec.twin[0].pending && isBefore32(vrRec.twin[0].lastLost, startFrame)) {
            vrRec.twin[0].pending = false;
        }
        if (vrRec.twin[1].pending && isBefore32(vrRec.twin[1].lastLost, startFrame)) {
            vrRec.twin[1].pending = false;
        }
        vrRec.refreshRx++;
        vrRec.totalRefreshRx++;
        vrRec.rttSamples++;
        vrRec.rttSumMs += waitMs;
        if (waitMs > vrRec.rttMaxMs) {
            vrRec.rttMaxMs = waitMs;
        }
        // §VR-RFI-EARLY：恢復點已經先到了，不會再來一張讓 vrRecoveryOnFrame 認
        if (sgVrRefreshAlreadyDone(vrRec.doneSeen, vrRec.lastDone, vrRec.waveEnd)) {
            vrMarkRecoveredLocked(now);
        }
    }
    else {
        // 第二份備援、或對應的是更早的掉幀
        vrRec.refreshStale++;
    }
    PltUnlockMutex(&vrRecMutex);
}

// VideoRecv 執行緒：每組好一幀呼叫一次。只判斷是否恢復，不做任何網路 I/O。
void vrRecoveryOnFrame(uint32_t frameIndex, uint8_t vrFrameFlags, bool isIdr) {
    uint64_t now;
    VR_LOSS_STATS_SNAPSHOT stats;

    if (!vrIntraRecoveryActive()) {
        return;
    }

    now = PltGetMillis();

    PltLockMutex(&vrRecMutex);
    if (vrRec.degraded) {
        bool recovered = false;
        if (isIdr && isBefore32(vrRec.lastLost, frameIndex)) {
            recovered = true;
        }
        // 下界用 waveEnd 而不是 waveStart：startFrame 是 server 的估計值（實際可能晚一幀），
        // 被重啟的舊 wave 的最後一幀也帶 REFRESH_DONE，只看 waveStart 會把它誤當成新 wave 完成
        else if (vrRec.refreshSeen && (vrFrameFlags & VIPLE_VR_FF_REFRESH_DONE) &&
                 !isBefore32(frameIndex, vrRec.waveEnd)) {
            recovered = true;
        }

        if (recovered) {
            vrMarkRecoveredLocked(now);
        }
        else if (vrFrameFlags & VIPLE_VR_FF_REFRESH_DONE) {
            vrRec.doneSeen = true;
            vrRec.lastDone = frameIndex;
        }
    }
    vrTakeStatsLocked(now, &stats);
    PltUnlockMutex(&vrRecMutex);
    vrLogStats(&stats);
}

// §ABR-ADAPT：每 100 ms 把這段收齊的幀組成 0x07（超過 18 筆就連送多則）。沒有收齊的幀就不送。
// 只在 vrApiReady 時取走，避免 API 還沒開就把紀錄清掉。

static void vrSendFrameFeedback(uint64_t nowMs) {
    int batches;

    if ((VrFlags & VIPLE_VR_SF_ENABLED) == 0 || !vrApiReady) {
        return;
    }
    if (vrFbDueMs != 0 && nowMs < vrFbDueMs) {
        return;
    }
    vrFbDueMs = nowMs + 100;

    if (vrFbPendingLen > 0) {
        if (LiSendVrMessage(vrFbPendingTlv, vrFbPendingLen, false) != 0) {
            return;  // 還是送不出去：留著，下一輪再試（新的紀錄留在環裡）
        }
        vrFbPendingLen = 0;
    }

    for (batches = 0; batches < 8; batches++) {
        VIPLE_VR_FRAME_FEEDBACK_REC recs[VIPLE_VR_FRAME_FEEDBACK_MAX];
        VIPLE_VR_TLV_FRAME_FEEDBACK_HDR hdr;
        uint8_t tlv[2 + sizeof(hdr) + VIPLE_VR_FRAME_FEEDBACK_MAX * sizeof(recs[0])];
        uint32_t baseFrame = 0;
        uint32_t baseTimeUs = 0;
        uint16_t dropped = 0;
        int n;
        int payload;

        n = rtpvTakeFrameFeedback(recs, VIPLE_VR_FRAME_FEEDBACK_MAX, &baseFrame, &baseTimeUs, &dropped);
        if (n <= 0) {
            break;
        }
        hdr.baseFrame = baseFrame;
        hdr.baseTimeUs = baseTimeUs + (uint32_t)VrFeedbackClockOffsetUs;  // §VIPLE-VR-LAT10：換成 tracking 的時鐘
        hdr.count = (uint8_t)n;
        hdr.flags = dropped != 0 ? (uint8_t)VIPLE_VR_FRAME_FEEDBACK_F_DROPPED : 0;
        hdr.droppedFrames = dropped;
        payload = (int)sizeof(hdr) + n * (int)sizeof(recs[0]);
        tlv[0] = VIPLE_VR_C2S_FRAME_FEEDBACK;
        tlv[1] = (uint8_t)payload;
        memcpy(&tlv[2], &hdr, sizeof(hdr));
        memcpy(&tlv[2 + sizeof(hdr)], recs, (size_t)n * sizeof(recs[0]));
        if (LiSendVrMessage(tlv, 2 + payload, false) != 0) {
            memcpy(vrFbPendingTlv, tlv, (size_t)(2 + payload));
            vrFbPendingLen = 2 + payload;
            break;
        }
    }
}

// §FEC-STATUS-FAST：把佇列裡的 FEC 狀態提早送出（VrSend 執行緒；request＝這一輪有新的「收不齊」登記）。
// 回傳：被限速擋下、還有東西等著送時＝最快幾毫秒後再來；其餘 -1。
// 只走 ENet。控制連線不通（重連中、改走 QUIC）時不碰佇列，留給 lossStats 那一批照它原本的規則處理；
// 送失敗也只是丟掉這一份——要不要結束場次由 lossStats 與接收執行緒決定，這裡不判斷。
// 佇列本身有鎖，和 lossStats 同時取不會重複送同一份。
static int vrFlushFecStatusFast(uint64_t nowMs, bool request) {
    PQUEUED_FRAME_FEC_STATUS queued;
    uint32_t budget;
    uint32_t sent = 0;
    uint32_t firstFrame = 0;
    int waitMs = -1;

    if (!vrFecFastOn) {
        return -1;
    }
    budget = sgFecFastBudget(&vrFecFast, request, nowMs, &waitMs);
    if (budget == 0) {
        return waitMs;
    }
#ifdef VIPLE_MPQUIC
    if (enetControlChannelDown()) {
        sgFecFastSpent(&vrFecFast, 0);
        return -1;
    }
#endif
    while (sent < budget && LbqPollQueueElement(&frameFecStatusQueue, (void**)&queued) == LBQ_SUCCESS) {
        const bool more = sent + 1 < budget && LbqGetItemCount(&frameFecStatusQueue) > 0;
        const bool ok = sendMessageAndForget(SS_FRAME_FEC_PTYPE, sizeof(queued->fecStatus), &queued->fecStatus,
                                             CTRL_CHANNEL_GENERIC, ENET_PACKET_FLAG_UNSEQUENCED, more);
        if (sent == 0) {
            firstFrame = BE32(queued->fecStatus.frameIndex);
        }
        free(queued);
        if (!ok) {
            break;
        }
        sent++;
    }
    sgFecFastSpent(&vrFecFast, sent);
    if (sent > 0) {
        if (vrFecFastFlushes == 0) {
            // 一場只印第一次；次數在結束時的 (final) 那一行
            Limelog("[VIPLE-FEC-FAST] first early send: %u status(es) from frame %u\n", sent, firstFrame);
        }
        vrFecFastFlushes++;
        vrFecFastSent += sent;
    }
    return -1;
}

// §PERF-1113：持 vrRecMutex 呼叫（在 vrEvaluateTimersLocked 之後）：離下一個要處理的期限還有幾毫秒。
// 回傳 -1＝恢復狀態機目前沒有期限（沒有 degraded、沒有待送的第二份 LOSS）。
// 期限的算法要和 vrEvaluateTimersLocked 的判斷式一一對應；算漏的後果由 VR_SEND_WAIT_BUSY_MAX_MS 擋住。
static int vrNextDeadlineMsLocked(uint64_t now, uint32_t rttMs) {
    uint64_t due = UINT64_MAX;
    uint64_t d;
    int i;

    if (vrRec.lossSendPending) {
        return 0;
    }
    for (i = 0; i < 2; i++) {
        if (vrRec.twin[i].pending && vrRec.twin[i].dueMs < due) {
            due = vrRec.twin[i].dueMs;
        }
    }
    if (vrRec.degraded) {
        if (vrRec.idrRequested) {
            d = vrRec.idrRequestedMs + VR_IDR_RETRY_MS;
        }
        else if (vrRec.refreshSeen) {
            d = vrRec.refreshSeenMs + VR_WAVE_TIMEOUT_MS;
        }
        else if (vrRec.resendCount >= VR_LOSS_RESEND_MAX) {
            // 複核（11-13）：對應 vrEvaluateTimersLocked 裡不看時間的那個條件——重送次數用完，下一輪就退回 IDR
            // （回 0 會被 VR_SEND_TICK_MS 的下限夾成 2 ms，和改成條件變數之前相同；漏了它會晚到 20 ms 才退回）
            d = now;
        }
        else {
            uint64_t resend = vrRec.lastLossSendMs + 2 * (uint64_t)rttMs + VR_LOSS_RESEND_BASE_MS;
            d = vrRec.pendingSinceMs + VR_UNANSWERED_IDR_MS;
            if (resend < d) {
                d = resend;
            }
        }
        if (d < due) {
            due = d;
        }
    }
    if (due == UINT64_MAX) {
        return -1;
    }
    if (due <= now) {
        return 0;
    }
    if (due - now > VR_SEND_WAIT_BUSY_MAX_MS) {
        return VR_SEND_WAIT_BUSY_MAX_MS;
    }
    return (int)(due - now);
}

// VrSend 執行緒的一輪：送出登記的 LOSS（第二份延後 VR_LOSS_TWIN_DELAY_MS），並推進
// 重送／退回 IDR 的逾時。這條執行緒可以持 enetMutex（讀 RTT、送封包）。
// §PERF-1113：回傳下一輪最晚幾毫秒後要再跑（VrSend 執行緒拿來當等待逾時；lossStats 的退路不看回傳值）。
static int vrSendTick(void) {
    VR_RECOVERY_ACTION action;
    int waitMs;
    int i;
    int outCount = 0;
    int fecWaitMs;
    bool fecFlush;
    uint32_t firstLost = 0, lastLost = 0;
    uint32_t rttMs = 0;
    uint64_t now;
    // 這一輪最多：兩格已到期的第二份、新 LOSS 的第一份、以及為了騰格子而提早送出的一格。
    uint32_t outFirst[4], outLast[4];
    uint8_t outReason[4];
    VR_LOSS_STATS_SNAPSHOT stats;

    // 鎖外讀 degraded 只當提示（讀到舊值的代價是這一輪用 RTT=0 算逾時）
    if (vrRec.degraded) {
        // §VR-LINK-CTRL：LOSS 走連線時，重送的計時也用連線的往返時間（ENet 那條變弱時 RTT 會被拉高）
        int linkRttMs = vrmlCtrlRttMs();
        rttMs = linkRttMs >= 0 ? (uint32_t)linkRttMs : vrGetEnetRttMs();
    }
    now = PltGetMillis();

    PltLockMutex(&vrRecMutex);
    // §REVIEW-1118B：先收下已到期的第二份。新的 loss 只能佔空格，蓋不掉還沒送的那份。
    for (i = 0; i < 2; i++) {
        if (vrRec.twin[i].pending && now >= vrRec.twin[i].dueMs) {
            outFirst[outCount] = vrRec.twin[i].firstLost;
            outLast[outCount] = vrRec.twin[i].lastLost;
            outReason[outCount] = vrRec.twin[i].reason;
            outCount++;
            vrRec.twin[i].pending = false;
        }
    }
    if (vrRec.lossSendPending) {
        int haveEvict = 0;
        uint32_t evictFirst = 0, evictLast = 0;
        uint8_t evictReason = 0;

        vrRec.lossSendPending = false;
        outFirst[outCount] = vrRec.firstLost;
        outLast[outCount] = vrRec.lastLost;
        outReason[outCount] = vrRec.lossSendReason;
        outCount++;
        vrStageTwinLocked(now, vrRec.firstLost, vrRec.lastLost, vrRec.lossSendReason,
                          &haveEvict, &evictFirst, &evictLast, &evictReason);
        if (haveEvict) {
            outFirst[outCount] = evictFirst;
            outLast[outCount] = evictLast;
            outReason[outCount] = evictReason;
            outCount++;
        }
    }
    action = vrEvaluateTimersLocked(now, rttMs, &firstLost, &lastLost);
    if (action == VR_ACTION_REQUEST_IDR) {
        firstLost = vrRec.firstLost;
        lastLost = vrRec.lastLost;
    }
    vrTakeStatsLocked(now, &stats);
    waitMs = vrNextDeadlineMsLocked(now, rttMs);
    fecFlush = vrRec.fecFlushPending;  // §FEC-STATUS-FAST
    vrRec.fecFlushPending = false;
    PltUnlockMutex(&vrRecMutex);

    for (i = 0; i < outCount; i++) {
        vrSendLossOnce(outFirst[i], outLast[i], outReason[i]);
    }
    fecWaitMs = vrFlushFecStatusFast(now, fecFlush);
    if (fecWaitMs >= 0 && (waitMs < 0 || fecWaitMs < waitMs)) {
        waitMs = fecWaitMs;  // 被限速擋下的那一批：到時候再醒來送
    }
    vrPerformAction(action, firstLost, lastLost);
    vrSendFrameFeedback(now);
    vrLogStats(&stats);  // LOSS、退回動作、收包報告都送出去之後才印

    // §PERF-1113：再併入收包報告的期限。vrFbDueMs 還沒設（VR API 還沒開、vrSendFrameFeedback 直接返回）時
    // 用 20 ms 輪詢，API 一開第一則報告最多晚 20 ms。
    {
        int fbWaitMs;
        if (vrFbDueMs > now) {
            uint64_t left = vrFbDueMs - now;
            fbWaitMs = left > VR_SEND_WAIT_IDLE_MAX_MS ? VR_SEND_WAIT_IDLE_MAX_MS : (int)left;
        }
        else {
            fbWaitMs = VR_SEND_WAIT_BUSY_MAX_MS;
        }
        if (waitMs < 0 || fbWaitMs < waitMs) {
            waitMs = fbWaitMs;
        }
    }
    // 下限：期限已到（這一輪剛處理完、或 RTT 是鎖外讀到的舊值）時不要空轉，維持原本 2 ms 的節奏
    if (waitMs < VR_SEND_TICK_MS) {
        waitMs = VR_SEND_TICK_MS;
    }
    return waitMs;
}

// §REVIEW-1119：lossStats 只在 VrSend 還沒起來時代跑。旗標與「正在代跑」要同一把鎖，
// 否則 VrSend 剛起來時兩條執行緒會一起改沒有鎖的 vrFbPending*。
static void vrSendTickIfNoSender(void) {
    int run = 0;

    if ((VrFlags & VIPLE_VR_SF_ENABLED) == 0) {
        return;
    }
    PltLockMutex(&vrRecMutex);
    if (!vrSendThreadStarted) {
        vrSendFallbackBusy = 1;
        run = 1;
    }
    PltUnlockMutex(&vrRecMutex);
    if (run) {
        vrSendTick();
        PltLockMutex(&vrRecMutex);
        vrSendFallbackBusy = 0;
        PltUnlockMutex(&vrRecMutex);
    }
}

static void vrSendThreadFunc(void* context) {
    while (!PltIsThreadInterrupted(&vrSendThread)) {
        int waitMs = vrSendTick();

        // §PERF-1113：原本固定每 2 ms 醒一次（每秒 500 次、沒丟包時幾乎全是空轉）。改成等到下一個期限，
        // 有 LOSS 登記（vrRecoveryReportLoss）或結束串流（stopControlStream）時被 signal 提早叫醒。
        // 條件在鎖內檢查，signal 的那一邊也在鎖內設旗標，不會漏掉喚醒；假喚醒只是多跑一輪 vrSendTick。
        PltLockMutex(&vrRecMutex);
        if (!vrRec.lossSendPending && !vrRec.fecFlushPending && !PltIsThreadInterrupted(&vrSendThread)) {
            PltWaitForConditionVariableTimed(&vrSendCond, &vrRecMutex, waitMs);
        }
        PltUnlockMutex(&vrRecMutex);
    }
}

// 控制接收執行緒：0x5508 裡的 REFRESH_START 立刻交給恢復狀態機，不等 async
// 執行緒（整則訊息之後仍照常排進 async 佇列給 client）。
static void vrHandleS2CInline(const uint8_t* tlv, int length) {
    int off = 0;
    while (off + 2 <= length) {
        uint8_t type = tlv[off];
        uint8_t len = tlv[off + 1];
        if (off + 2 + len > length) {
            break;  // 截斷的 TLV：丟棄其餘部分
        }
        if (type == VIPLE_VR_S2C_REFRESH_START && len >= sizeof(VIPLE_VR_TLV_REFRESH_START)) {
            VIPLE_VR_TLV_REFRESH_START rs;
            memcpy(&rs, &tlv[off + 2], sizeof(rs));
            vrRecoveryOnRefreshStart(rs.startFrame, rs.frameCnt);
        }
        off += 2 + len;
    }
}

void vrLinkS2C(const uint8_t* tlv, int length) {
    // 恢復狀態機自己有鎖（vrRecMutex），可以在影像接收執行緒直接呼叫
    vrHandleS2CInline(tlv, length);

    // §VR-HAPTIC-REDUNDANT：連線層鏡像送來的 HAPTIC 轉給 client（client 依 eventId 去重）。只轉 HAPTIC——同一條路上的
    // REFRESH_START 已在上面處理、REPAIR_GONE 由連線層自己處理，轉上去會被處理兩次
    if (ListenerCallbacks.vrMessage != NULL && tlv != NULL && length > 0 && length <= VIPLE_VR_MAX_CTRL_PAYLOAD &&
        tlv[0] == VIPLE_VR_S2C_HAPTIC) {
        ListenerCallbacks.vrMessage(tlv, length);
    }
}

// §F5／§REVIEW-1224 P5-1：ENet 依往返時間的變化調整 throttle（0～32），一有變大就往下調。throttle 低的時候 unreliable
// 封包（VR tracking、手把體感、丟包回報）在送出前就被依比例丟掉；可靠訊息同時在途的量也跟著縮，降到 0 時只剩約一個
// 封包，手把、鍵盤與 IDR 請求都要排隊等前面的確認。這條通道的流量很小，縮了也不會讓網路變好，所以 deceleration 設 0，
// throttle 只升不降（連上時就是最大值）。server 收到 THROTTLE_CONFIGURE 也會套用到它那端的 peer；這是標準的 ENet 命令，
// 舊版 host 與上游 Sunshine 都認得。GFE 沒有測過，維持 ENet 的預設。
// 呼叫端必須持有 enetMutex，或確定沒有其他執行緒碰 peer。
static void configureCtrlThrottle(ENetPeer* p) {
    if (p == NULL || !IS_SUNSHINE()) {
        return;
    }
    enet_peer_throttle_configure(p, VIPLE_VR_ENET_THROTTLE_INTERVAL,
                                 VIPLE_VR_ENET_THROTTLE_ACCELERATION,
                                 VIPLE_VR_ENET_THROTTLE_DECELERATION);
    Limelog("[VIPLE-CTRL-THROTTLE] ENet throttle configured (interval=%d accel=%d decel=%d)\n",
            VIPLE_VR_ENET_THROTTLE_INTERVAL, VIPLE_VR_ENET_THROTTLE_ACCELERATION,
            VIPLE_VR_ENET_THROTTLE_DECELERATION);
}

int LiGetVrFlags(void) {
    return VrFlags;
}

int LiGetVrLinkCount(void) {
    return vrmlLinkCount();
}

int LiVrLinkOnDedicated(void) {
    return vrmlDedicatedConfirmed();
}

int LiSendVrTracking(const VIPLE_VR_TRACKING* sample) {
    uint64_t now;

    if (!(VrFlags & VIPLE_VR_SF_ENABLED) || !vrApiReady || sample == NULL) {
        return -1;
    }

    // §VR-MULTILINK：有已確認的連線時，加密後在每條連線各送一份（server 以序號去重）；
    // 還沒建好或全部斷線時回 0，照舊走下面的 ENet。
    if (vrmlSendTracking(sample, (int)sizeof(*sample)) > 0) {
        vrTrackingConsecutiveFails = 0;
        vrTrackingBackoffUntilMs = 0;
        vrTrackingSent++;
        return 0;
    }

    // ENet 與 QUIC 都送不出去時（斷線中）暫停 1 秒，避免 2×Hz 的失敗洗 log
    now = PltGetMillis();
    if (vrTrackingBackoffUntilMs != 0 && now < vrTrackingBackoffUntilMs) {
        vrTrackingDropped++;
        return -2;
    }

    if (!sendMessageAndForget(VIPLE_VR_PTYPE_TRACKING, (short)sizeof(*sample), sample,
                              VIPLE_VR_CTRL_CHANNEL, ENET_PACKET_FLAG_UNSEQUENCED, false)) {
        vrTrackingDropped++;
        if (++vrTrackingConsecutiveFails >= VR_TRACKING_FAIL_BACKOFF) {
            vrTrackingConsecutiveFails = 0;
            vrTrackingBackoffUntilMs = now + VR_TRACKING_BACKOFF_MS;
            Limelog("[VIPLE-VR-POSE] tracking send failing — backing off %d ms (sent=%u dropped=%u)\n",
                    VR_TRACKING_BACKOFF_MS, vrTrackingSent, vrTrackingDropped);
        }
        return -3;
    }

    vrTrackingConsecutiveFails = 0;
    vrTrackingBackoffUntilMs = 0;
    vrTrackingSent++;
    return 0;
}

int LiSendVrMessage(const uint8_t* tlv, int length, bool reliable) {
    if (!vrApiReady || tlv == NULL || length <= 0 || length > VIPLE_VR_MAX_CTRL_PAYLOAD) {
        return -1;
    }
    // §HOTSPOT-FLAT：不是 VR 的場次只放行 HOTSPOT_INFO（reliable、走一般控制 channel）。呼叫端要先確認 server 有
    // VIPLE_VR_SERVER_CAP_HOTSPOT_FLAT——舊 server 在平面場次收到 0x5507 只會丟掉並記一行警告
    // §FLAT-ML：協商了平面多連線的場次另外放行 LINK_HELLO（其餘 subtype 會碰到 VR 的恢復狀態機，不放）
    if (!(VrFlags & VIPLE_VR_SF_ENABLED) &&
            !(reliable && length >= 2 && 2 + (int)tlv[1] == length &&
              (tlv[0] == VIPLE_VR_C2S_HOTSPOT_INFO ||
               tlv[0] == VIPLE_VR_C2S_HOTSPOT_STATE ||  // §HOTSPOT-ADAPT：呼叫端要先確認 VIPLE_VR_SERVER_CAP_HOTSPOT_STATUS
               (tlv[0] == VIPLE_VR_C2S_LINK_HELLO && StreamConfig.flatMultilink)))) {
        return -1;
    }

    // §VR-LINK-CTRL：LATCH（10 Hz 的節拍回授）與 FRAME_FEEDBACK（§ABR-ADAPT，收包報告）在 server 同意時走連線，
    // 理由同 LOSS。每條已確認的連線各一份、序號相同，server 用序號去重。其餘訊息照舊走 ENet。
    if (!reliable && length >= 2 &&
            (tlv[0] == VIPLE_VR_C2S_LATCH || tlv[0] == VIPLE_VR_C2S_FRAME_FEEDBACK) &&
            2 + (int)tlv[1] == length &&
            vrmlSendCtrl(tlv, length) > 0) {
        return 0;
    }

    // §VR-NETSEL-HOLD：切網路的通知另在每條已確認的連線各送一份——ENet 綁的那張網卡可能正是要被暫停的那張
    if (reliable && length >= 2 && tlv[0] == VIPLE_VR_C2S_NET_SWITCH && 2 + (int)tlv[1] == length) {
        (void)vrmlSendCtrl(tlv, length);
    }

    return sendMessageAndForget(VIPLE_VR_PTYPE_C2S, (short)length, tlv,
                                reliable ? CTRL_CHANNEL_GENERIC : VIPLE_VR_CTRL_CHANNEL,
                                reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED,
                                false) ? 0 : -1;
}

void LiReportVrLoss(uint32_t firstLost, uint32_t lastLost, uint8_t reason) {
    if (!(VrFlags & VIPLE_VR_SF_ENABLED) || !vrApiReady) {
        return;
    }
    if (!(VrFlags & VIPLE_VR_SF_RECOVERY_INTRA)) {
        LiRequestIdrFrame();
        return;
    }
    // §VR-AV1-LOSS：lossHold 的場次，decoder 回報錯誤之後的幀也不再送進去（它們參考的是壞掉的畫面），
    // 等 host 回應這則 LOSS 的那張 IDR
    videoDepacketizerHoldForIdr();
    vrRecoveryReportLoss(firstLost, lastLost, reason);
}

// Invalidate reference frames lost by the network
void connectionDetectedFrameLoss(uint32_t startFrame, uint32_t endFrame) {
    // §VR：recovery=intra 改送 LOSS，不走 RFI／IDR
    if (vrIntraRecoveryActive()) {
        vrRecoveryReportLoss(startFrame, endFrame, VIPLE_VR_LOSS_NETWORK);
        return;
    }
    queueFrameInvalidationTuple(startFrame, endFrame);
}

// When we receive a frame, update the number of our current frame
// and send ACK control message if the frame is LTR
void connectionReceivedCompleteFrame(uint32_t frameIndex, bool frameIsLTR) {
    lastGoodFrame = frameIndex;
    intervalGoodFrameCount++;

    if (frameIsLTR && IS_SUNSHINE() && isReferenceFrameInvalidationEnabled()) {
        // Queue LTR frame ACK control message
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        qfit = malloc(sizeof(*qfit));
        if (qfit != NULL) {
            *qfit = (QUEUED_REFERENCE_FRAME_CONTROL){
                .startFrame = frameIndex,
                .invalidate = false,
            };
            // §REVIEW-1215 R089：同 queueFrameInvalidationTuple，佇列 shutdown 之後 offer 不接管節點，要自己 free
            int offerErr = LbqOfferQueueItem(&referenceFrameControlQueue, qfit, &qfit->entry);
            if (offerErr == LBQ_BOUND_EXCEEDED) {
                // This shouldn't happen and indicates that something has gone wrong with the queue
                LC_ASSERT(false);
                Limelog("Couldn't queue LTR ACK because the list has reached maximum size limit\n");
                free(qfit);
                LiRequestIdrFrame();
            }
            else if (offerErr != LBQ_SUCCESS) {
                free(qfit);
            }
        }
    }
}

void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS fecStatus) {
    // This is a Sunshine protocol extension
    if (!IS_SUNSHINE()) {
        return;
    }

    // Queue a frame FEC status message. This is best-effort only.
    PQUEUED_FRAME_FEC_STATUS queuedFecStatus = malloc(sizeof(*queuedFecStatus));
    if (queuedFecStatus != NULL) {
        queuedFecStatus->fecStatus = *fecStatus;
        // §REVIEW-1215 R089：佇列滿或已經 shutdown（LBQ_INTERRUPTED）都沒被接管，一律 free 後返回，
        // 也不往下設 fecFlushPending（那一筆不在佇列裡）
        if (LbqOfferQueueItem(&frameFecStatusQueue, queuedFecStatus, &queuedFecStatus->entry) != LBQ_SUCCESS) {
            free(queuedFecStatus);
            return;
        }
    }
    else {
        return;
    }

    // §FEC-STATUS-FAST：外地的 VR 場次，收不齊的幀不等 lossStats 的下一批——叫醒 VrSend 馬上送（限速在它那邊）。
    // 這裡是影像接收執行緒：只拿 vrRecMutex 設旗標，不碰 enetMutex（§M01-C）。VrSend 沒起來時不設
    // （lossStats 代跑的那一輪本來就是每 100 ms 一次，提早不了）。區網與平面場次 vrFecFastOn 恆為 false。
    if (vrFecFastOn &&
            sgFecStatusShort(BE16(fecStatus->totalDataPackets), BE16(fecStatus->receivedDataPackets),
                             BE16(fecStatus->receivedParityPackets))) {
        PltLockMutex(&vrRecMutex);
        if (vrSendThreadStarted) {
            vrRec.fecFlushPending = true;
            PltSignalConditionVariable(&vrSendCond);
        }
        PltUnlockMutex(&vrRecMutex);
    }
}

void connectionSawFrame(uint32_t frameIndex) {
    // §F1-DBG-ASSERT（§FRZ-B1 同類）：上游原本在這裡
    // LC_ASSERT_VT(!isBefore16(frameIndex, lastSeenFrame))——拿 16-bit 迴繞
    // 比對 32-bit 幀號，跟 §FRZ-B1 是同一個錯。§FRZ-WATCHDOG 哨兵重置後
    // RtpVideoQueue 會採納下一個抵達的幀，若那是 failback 殘留的 stale 幀，
    // Android 出貨的 debug native（assert 生效）會在這裡 SIGABRT。
    // 改為 runtime 防衛：倒退的幀號不列入統計、也不改基準（release 版原本
    // 會讓 intervalTotalFrameCount 以無號相減溢位成天文數字）。
    if (lastSeenFrame != 0 && isBefore32(frameIndex, lastSeenFrame)) {
        static uint64_t lastStaleSawLogMs;
        uint64_t nowMs = PltGetMillis();
        if (lastStaleSawLogMs == 0 || nowMs - lastStaleSawLogMs >= 1000) {
            Limelog("[VIPLE-CTRL] connectionSawFrame: stale frame=%u (lastSeen=%u) — ignored\n",
                    frameIndex, lastSeenFrame);
            lastStaleSawLogMs = nowMs;
        }
        return;
    }

    uint64_t now = PltGetMillis();

    // Suppress connection status warnings for the first sampling period
    // to allow the network and host to settle.
    if (lastSeenFrame == 0) {
        lastSeenFrame = frameIndex;
        firstFrameTimeMs = now;
        return;
    }
    else if (now - firstFrameTimeMs < CONN_STATUS_SAMPLE_PERIOD) {
        lastSeenFrame = frameIndex;
        return;
    }

    if (now - intervalStartTimeMs >= CONN_STATUS_SAMPLE_PERIOD) {
        if (intervalTotalFrameCount != 0) {
            // Notify the client of connection status changes based on frame loss rate
            int frameLossPercent = 100 - (intervalGoodFrameCount * 100) / intervalTotalFrameCount;
            if (lastConnectionStatusUpdate != CONN_STATUS_POOR &&
                    (frameLossPercent >= CONN_IMMEDIATE_POOR_LOSS_RATE ||
                     (frameLossPercent >= CONN_CONSECUTIVE_POOR_LOSS_RATE && lastIntervalLossPercentage >= CONN_CONSECUTIVE_POOR_LOSS_RATE))) {
                // We require 2 consecutive intervals above CONN_CONSECUTIVE_POOR_LOSS_RATE or a single
                // interval above CONN_IMMEDIATE_POOR_LOSS_RATE to notify of a poor connection.
                ListenerCallbacks.connectionStatusUpdate(CONN_STATUS_POOR);
                lastConnectionStatusUpdate = CONN_STATUS_POOR;
            }
            else if (frameLossPercent <= CONN_OKAY_LOSS_RATE && lastConnectionStatusUpdate != CONN_STATUS_OKAY) {
                ListenerCallbacks.connectionStatusUpdate(CONN_STATUS_OKAY);
                lastConnectionStatusUpdate = CONN_STATUS_OKAY;
            }

            lastIntervalLossPercentage = frameLossPercent;
        }

        // Reset interval
        intervalStartTimeMs = now;
        intervalGoodFrameCount = intervalTotalFrameCount = 0;
    }

    intervalTotalFrameCount += frameIndex - lastSeenFrame;
    lastSeenFrame = frameIndex;
}

// Helper function for full TCP read (CWE-252 partial read prevention)
static bool recvExactTcp(SOCKET s, char* buf, int len) {
    int total = 0;
    while (total < len) {
        SOCK_RET err = recv(s, buf + total, len - total, 0);
        if (err <= 0) {
            return false;
        }
        total += err;
    }
    return true;
}

// Helper function for full TCP send (CWE-252 partial send prevention)
static bool sendExactTcp(SOCKET s, const char* buf, int len) {
    int total = 0;
    while (total < len) {
        SOCK_RET err = send(s, buf + total, len - total, 0);
        if (err <= 0) {
            return false;
        }
        total += err;
    }
    return true;
}

// Reads an NV control stream packet from the TCP connection
static PNVCTL_TCP_PACKET_HEADER readNvctlPacketTcp(void) {
    NVCTL_TCP_PACKET_HEADER staticHeader;
    PNVCTL_TCP_PACKET_HEADER fullPacket;

    if (!recvExactTcp(ctlSock, (char*)&staticHeader, sizeof(staticHeader))) {
        return NULL;
    }

    staticHeader.type = LE16(staticHeader.type);
    staticHeader.payloadLength = LE16(staticHeader.payloadLength);

    fullPacket = (PNVCTL_TCP_PACKET_HEADER)malloc(staticHeader.payloadLength + sizeof(staticHeader));
    if (fullPacket == NULL) {
        return NULL;
    }

    memcpy(fullPacket, &staticHeader, sizeof(staticHeader));
    if (staticHeader.payloadLength != 0) {
        if (!recvExactTcp(ctlSock, (char*)(fullPacket + 1), staticHeader.payloadLength)) {
            free(fullPacket);
            return NULL;
        }
    }

    return fullPacket;
}

static bool encryptControlMessage(PNVCTL_ENCRYPTED_PACKET_HEADER encPacket, PNVCTL_ENET_PACKET_HEADER_V2 packet) {
    unsigned char iv[16] = { 0 };
    int ivSize;
    int encryptedSize = sizeof(*packet) + packet->payloadLength;

    // §REVIEW-1118B：呼叫端已持 enetMutex。destroyControlStream 在同一把鎖裡銷毀並清成 NULL。
    // 這裡不再加鎖（這把鎖不可重入）。看到 NULL 就失敗，避免用到已釋放的 context。
    if (encryptionCtx == NULL) {
        return false;
    }

    // NB: Setting the IV must happen while encPacket->seq is still in native byte-order!
    if (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2) {
        // Populate the IV in little endian byte order
        iv[3] = (unsigned char)(encPacket->seq >> 24);
        iv[2] = (unsigned char)(encPacket->seq >> 16);
        iv[1] = (unsigned char)(encPacket->seq >> 8);
        iv[0] = (unsigned char)(encPacket->seq >> 0);

        // Set high bytes to something unique to ensure no IV collisions
        iv[10] = (unsigned char)'C'; // Client originated
        iv[11] = (unsigned char)'C'; // Control stream

        // Use 12-byte IV which is ideal for AES-GCM
        ivSize = 12;
    }
    else {
        // This is a truncating cast, but it's what Nvidia does, so we have to mimic it.
        iv[0] = (unsigned char)encPacket->seq;

        // Nvidia's old style encryption uses a 16-byte IV
        ivSize = 16;
    }

    encPacket->encryptedHeaderType = LE16(encPacket->encryptedHeaderType);
    encPacket->length = LE16(encPacket->length);
    encPacket->seq = LE32(encPacket->seq);

    packet->type = LE16(packet->type);
    packet->payloadLength = LE16(packet->payloadLength);

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    return PltEncryptMessage(encryptionCtx, ALGORITHM_AES_GCM, 0,
                             (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                             iv, ivSize,
                             (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // Write tag into the space after the encrypted header
                             (unsigned char*)packet, encryptedSize,
                             ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, &encryptedSize); // Write ciphertext after the GCM tag
}

// Caller must free() *packet on success!!!
static bool decryptControlMessageToV1(PNVCTL_ENCRYPTED_PACKET_HEADER encPacket, int encPacketLength, PNVCTL_ENET_PACKET_HEADER_V1* packet, int* packetLength) {
    unsigned char iv[16] = { 0 };
    int ivSize;

    *packet = NULL;

    // §REVIEW-1118B：接收執行緒在 destroyControlStream 之前就已 join，正常不會和銷毀並行。
    // context 建立失敗或已被清成 NULL 時直接失敗，不要把 NULL 傳進解密。
    if (decryptionCtx == NULL) {
        return false;
    }

    // It must be an encrypted packet to begin with
    LC_ASSERT(encPacket->encryptedHeaderType == 0x0001);

    // Make sure the host isn't lying to us about the packet length
    // §REVIEW-1119：長度來自尚未驗證的網路封包。Android 出貨 NDK_DEBUG=1，
    // 這裡的 LC_ASSERT 會在下面的比較之前直接中止程序。
    int expectedEncLength = encPacket->length + sizeof(encPacket->encryptedHeaderType) + sizeof(encPacket->length);
    if (encPacketLength < expectedEncLength) {
        Limelog("Length exceeds packet boundary (needed %d, got %d)\n", expectedEncLength, encPacketLength);
        return false;
    }

    // Check length first so we don't underflow
    if (encPacket->length < sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(NVCTL_ENET_PACKET_HEADER_V2)) {
        Limelog("Received runt packet (%d). Unable to decrypt.\n", encPacket->length);
        return false;
    }

    if (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2) {
        // Populate the IV in little endian byte order
        iv[3] = (unsigned char)(encPacket->seq >> 24);
        iv[2] = (unsigned char)(encPacket->seq >> 16);
        iv[1] = (unsigned char)(encPacket->seq >> 8);
        iv[0] = (unsigned char)(encPacket->seq >> 0);

        // Set high bytes to something unique to ensure no IV collisions
        iv[10] = (unsigned char)'H'; // Host originated
        iv[11] = (unsigned char)'C'; // Control stream

        // Use 12-byte IV which is ideal for AES-GCM
        ivSize = 12;
    }
    else {
        // This is a truncating cast, but it's what Nvidia does, so we have to mimic it.
        iv[0] = (unsigned char)encPacket->seq;

        // Nvidia's old style encryption uses a 16-byte IV
        ivSize = 16;
    }

    int plaintextLength = encPacket->length - sizeof(encPacket->seq) - AES_GCM_TAG_LENGTH;
    *packet = malloc(plaintextLength);
    if (*packet == NULL) {
        return false;
    }

    LC_ASSERT(ivSize <= (int)sizeof(iv));
    LC_ASSERT(ivSize == 12 || ivSize == 16);
    if (!PltDecryptMessage(decryptionCtx, ALGORITHM_AES_GCM, 0,
                           (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                           iv, ivSize,
                           (unsigned char*)(encPacket + 1), AES_GCM_TAG_LENGTH, // The tag is located right after the header
                           ((unsigned char*)(encPacket + 1)) + AES_GCM_TAG_LENGTH, plaintextLength, // The ciphertext is after the tag
                           (unsigned char*)*packet, &plaintextLength)) {
        free(*packet);
        return false;
    }

    // §REVIEW-1214 U007#3'（待確認項）：下面的 memmove 用 plaintextLength - 4；解密若回報的長度小於 4 會變成巨大的 size_t
    if (plaintextLength < 4) {
        free(*packet);
        return false;
    }

    // Now we do an in-place V2 to V1 header conversion, so our existing parsing code doesn't have to change.
    // All we need to do is eliminate the new length field in V2 by shifting everything by 2 bytes.
    memmove(((unsigned char*)*packet) + 2, ((unsigned char*)*packet) + 4, plaintextLength - 4);
    *packetLength = plaintextLength - 2;

    return true;
}

static void enetPacketFreeCb(ENetPacket* packet) {
    if (packet->userData) {
        // userData contains a bool that we will set when freed
        *(volatile bool*)packet->userData = true;
    }
}


// Must be called with enetMutex held
static bool isPacketSentWaitingForAck(ENetPacket* packet) {
    ENetOutgoingCommand* outgoingCommand = NULL;
    ENetListIterator currentCommand;

    // Look for our packet on the sent commands list
    for (currentCommand = enet_list_begin(&peer->sentReliableCommands);
         currentCommand != enet_list_end(&peer->sentReliableCommands);
         currentCommand = enet_list_next(currentCommand))
    {
        outgoingCommand = (ENetOutgoingCommand*)currentCommand;
        if (outgoingCommand->packet == packet) {
            return true;
        }
    }

    return false;
}

static bool sendMessageEnet(short ptype, short paylen, const void* payload, uint8_t channelId, uint32_t flags, bool moreData) {
    ENetPacket* enetPacket;
    int err;
#ifdef VIPLE_MPQUIC
    // §Q-DUP-INPUT：協商了去重時，在加密完成、還持 enetMutex 的那一刻把同一份已加密
    // bytes 複製一份（dupCopy）。必須在 enet_peer_send 之前複製：送進 ENet 後封包歸 ENet，
    // 可能在我們放鎖睡眠（可靠封包的等待迴圈）期間就被 ACK 釋放，之後再讀是 use-after-free。
    // QUIC 副本在 enet_peer_send 之後、等待迴圈之前送（enetMutex 已放掉才拿 picoquicMutex，
    // 鎖序不倒；送出只是排進 picoquic 記憶體佇列，不在輸入執行緒上阻塞）。
    // NULL＝這則不做副本（未協商、START 還沒完成、斷線類、VR 排除型、未加密或 malloc 失敗）。
    unsigned char* dupCopy = NULL;
    int dupCopyLen = 0;
#endif
    // §Q-DUP-INPUT：QUIC 副本已至少排進一條路徑（等待迴圈看到它就不再等 ENet）。
    // enetGoneAfterDupSend：放鎖送 QUIC 期間 peer/client 被重連路徑拆掉。
    bool dupQuicQueued = false;
    bool enetGoneAfterDupSend = false;

    LC_ASSERT(AppVersionQuad[0] >= 5);

    // Only send reliable packets to GFE
    if (!IS_SUNSHINE()) {
        flags = ENET_PACKET_FLAG_RELIABLE;
    }

    if (encryptedControlStream) {
        PNVCTL_ENCRYPTED_PACKET_HEADER encPacket;
        PNVCTL_ENET_PACKET_HEADER_V2 packet;
        char tempBuffer[256];

        // §F2（2.0 M0）：明文用固定 256 B 的 stack buffer 組裝，上游只靠
        // LC_ASSERT 把關——release 建置的 LC_ASSERT 是空巨集，超長 payload
        // 會直接 memcpy 溢位 stack。2.0 的 VR tracking（0x5506）加 V2 header
        // 共 236 B，已逼近上限，所以改成 runtime 檢查：超長就記 log、回傳
        // false、不送出。上限維持上游斷言的「嚴格小於」（payload ≤ 251 B），
        // 與 docs/vr_protocol.md §4.3／§4.5 的「上限 251 B」一致。
        //
        // 檢查刻意放在 enet_packet_create 與 currentEnetSequenceNumber++
        // 之前：拒送時不配置封包、不持 enetMutex、不消耗加密序號（IV），
        // 也不會落到下方的 QUIC datagram fallback（那條送的是已加密的
        // enetPacket->data，同樣受此檢查保護）。paylen 為負值一併擋下，
        // 避免轉成 size_t 後相加迴繞而繞過檢查。
        //
        // 呼叫端語意：false 一律代表「這則訊息沒送出」。現有呼叫端的
        // payload 長度都是編譯期固定且遠小於上限（最大是 input，
        // MAX_INPUT_PACKET_SIZE 128 + 4 B），此分支對它們不可達；2.0 新增的
        // VR 送出 API 必須把 false 當成「丟棄這筆樣本」，不可據此終止連線。
        if (paylen < 0 || sizeof(*packet) + (size_t)paylen >= sizeof(tempBuffer)) {
            // 節流：前 10 次都印，之後每 1000 次印一次（VR tracking 最高
            // 2×顯示 Hz，程式錯誤時不能每包都洗 log）。計數器跨執行緒
            // 無鎖，只影響 log 取樣，無害。
            static unsigned int f2OversizeCount;
            unsigned int count = ++f2OversizeCount;
            if (count <= 10 || count % 1000 == 0) {
                Limelog("[VIPLE-CTRL] §F2 payload too large (ptype=0x%04x len=%d) "
                        "— limit %d, dropped (count=%u)\n",
                        (unsigned int)(unsigned short)ptype, (int)paylen,
                        (int)(sizeof(tempBuffer) - sizeof(*packet) - 1), count);
            }
            return false;
        }

        enetPacket = enet_packet_create(NULL,
                                        sizeof(*encPacket) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen,
                                        flags);
        if (enetPacket == NULL) {
            return false;
        }

        // We (ab)use the enetMutex to protect currentEnetSequenceNumber and the cipherContext
        // used inside encryptControlMessage().
        PltLockMutex(&enetMutex);

        encPacket = (PNVCTL_ENCRYPTED_PACKET_HEADER)enetPacket->data;
        encPacket->encryptedHeaderType = 0x0001;
        encPacket->length = sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen;
        encPacket->seq = currentEnetSequenceNumber++;

        // Construct the plaintext data for encryption
        // §F2：長度已在函式前段做 runtime 檢查（原本只有 LC_ASSERT）。
        packet = (PNVCTL_ENET_PACKET_HEADER_V2)tempBuffer;
        packet->type = ptype;
        packet->payloadLength = paylen;
        memcpy(&packet[1], payload, paylen);

        // Encrypt the data into the final packet (and byteswap for BE machines)
        if (!encryptControlMessage(encPacket, packet)) {
            Limelog("Failed to encrypt control stream message\n");
            enet_packet_destroy(enetPacket);
            PltUnlockMutex(&enetMutex);
            return false;
        }

#ifdef VIPLE_MPQUIC
        // §Q-DUP-INPUT 快照：同一份密文（同一個 seq 決定 IV）之後原樣重送到每條 QUIC 路徑，
        // 沒有拿同一個 IV 去加密不同明文。只複製、不拿任何新鎖；malloc 失敗就跳過副本。
        // 涵蓋輸入與其他所有加密控制訊息（含 ping、loss stats、IDR 要求等）：
        // seq 是一起數的，只複製輸入會讓 host 永遠看到假缺號；資格與排除型別
        // 見 dupCopyEnabledFor（START 前與斷線類不送）。
        if (dupCopyEnabledFor(ptype)) {
            dupCopy = (unsigned char*)malloc(enetPacket->dataLength);
            if (dupCopy != NULL) {
                memcpy(dupCopy, enetPacket->data, enetPacket->dataLength);
                dupCopyLen = (int)enetPacket->dataLength;
            }
        }
#endif

        // enetMutex still locked here
    }
    else {
        PNVCTL_ENET_PACKET_HEADER_V1 packet;
        // §REVIEW-1119：加密分支已擋負長度。這裡負的 short 轉成 size_t 會把封包配太小，memcpy 寫過界。
        if (paylen < 0) {
            return false;
        }
        enetPacket = enet_packet_create(NULL, sizeof(*packet) + paylen,
                                        flags);
        if (enetPacket == NULL) {
            return false;
        }

        packet = (PNVCTL_ENET_PACKET_HEADER_V1)enetPacket->data;
        packet->type = LE16(ptype);
        memcpy(&packet[1], payload, paylen);

        PltLockMutex(&enetMutex);
    }

#ifdef VIPLE_MPQUIC
    // §Q-ENET-RECONNECT v1.5.183: peer/client 在 reconnect 等待期間
    // 被銷毀。其他 thread（lossStats 每 100ms、asyncCallback）仍會
    // 呼叫 sendMessageEnet，必須在解引用 peer 前檢查。
    //
    // §M01-C：再加上「重連流程進行中（Fix G 的 500 ms 窗口＋整段重連期）
    // 且 QUIC fallback 可用」。Fix G 窗口內 peer 仍非 NULL，但 ENet 已判死：
    //  - 從 socket-error GRACE 進來時 peer 仍是 CONNECTED，可能 packetQueued
    //    後 service 失敗（err<0）→ 下方 Fix K.2 只在 !packetQueued 才走 QUIC
    //    → 回 false → 舊 InputStream 在「沒有 failover」時直接
    //    connectionTerminated；
    //  - 從 disconnect-timeout GRACE 進來時封包會送進 zombie peer，peer
    //    reset 時整批遺失。
    // 兩種都改成直接走 QUIC flow 0x04（本體不變）。這裡已持 enetMutex，
    // 重連路徑持鎖銷毀 peer/client，讀到的旗標與 peer 一致。
    // IDR 不受影響：requestIdrFrame 在 enetControlChannelDown() 時先走
    // QUIC stream #0 的 'I' marker。
    bool enetObjectsNull = (!peer || !client);
    if (enetObjectsNull ||
        ((enetReconnectPending || enetReconnecting) && quicControlFallbackAvailable())) {
        PltUnlockMutex(&enetMutex);
        // §Q-INPUT-QUIC-FALLBACK v1.5.189 Fix K: ENet 不可用時
        // 改走 QUIC datagram。加密已在上方完成，enetPacket->data
        // 包含完整的 NVCTL encrypted header + AES-GCM tag + ciphertext。
        // §Q-REMOTE Fix R.3：放寬到「QUIC 活著」即可（不限 failover）。
        // §REVIEW-1118B：START 還沒完成不走這條。QUIC INPUT datagram 到不了 host 的 START 處理，回成功會讓開流變成假的。
        if (controlStreamStarted && quicControlFallbackAvailable()) {
            // Fix L.2 v1.5.193: diagnostic log（one-shot，避免每封包都印）
            static int nullGuardLogCount = 0;
            if (nullGuardLogCount < 3) {
                Limelog("[VIPLE-MPQUIC] §Q-INPUT-QUIC-FALLBACK: %s, sending "
                        "via QUIC datagram (count=%d)\n",
                        enetObjectsNull ? "peer/client NULL"
                                        : "ENet reconnect in progress (§M01-C)",
                        ++nullGuardLogCount);
            }
            int ret = quicSendDupAware(ptype, enetPacket->data,
                                         (int)enetPacket->dataLength, true);
            enet_packet_destroy(enetPacket);
            free(dupCopy);  // §Q-DUP-INPUT：已走 fallback 就不再多送一份變三份
            if (ret == 0) {
                return true;
            }
            // QUIC 也失敗 → fall through 到 return false
            Limelog("[VIPLE-MPQUIC] §Q-INPUT-QUIC-FALLBACK: QUIC send also "
                    "failed (ret=%d)\n", ret);
            return false;
        }
        enet_packet_destroy(enetPacket);
        free(dupCopy);
        return false;
    }
#endif

#ifdef VIPLE_MPQUIC
    // §Q-FAILOVER-BYPASS v1.5.192 Fix L：在 QUIC failover 期間，
    // ENet 可能處於 zombie 狀態（peer/client 非 NULL、enet_peer_send
    // 不報錯，但封包被 OS 靜默丟棄，永遠到不了 server）。
    // 直接走 QUIC datagram，不浪費時間嘗試 zombie ENet。
    // 涵蓋 IDR request、input、所有 control message。
    //
    // Fix M v1.5.194: 加入 quicIsPrimaryPathUnhealthy() 二次驗證。
    // DYN-STANDBY-ALIVE 可能在 primary 短暫 stale 時假性觸發 failover
    // （v1.5.193 regression），此時 primary path 實際上仍健康
    // （consecutiveTimeouts==0, active==true）→ 不應繞過 ENet。
    if (quicIsFailoverActive() && quicIsPrimaryPathUnhealthy()) {
        PltUnlockMutex(&enetMutex);
        // §REVIEW-1118B：同上，啟動期不能靠這條 bypass 回成功。
        if (!controlStreamStarted) {
            static int preStartBypassLog;
            if (preStartBypassLog < 3) {
                preStartBypassLog++;
                Limelog("[VIPLE-CTRL] QUIC control fallback suppressed before stream start\n");
            }
            enet_packet_destroy(enetPacket);
            free(dupCopy);  // §Q-DUP-INPUT
            return false;
        }
        // Fix L.2 v1.5.193: diagnostic log（one-shot，避免每封包都印）
        // bypassLogCount 已提升到 file-scope（Fix P.2），ENet 重連時重置
        if (bypassLogCount < 3) {
            Limelog("[VIPLE-MPQUIC] §Q-FAILOVER-BYPASS: Fix L active — "
                    "ENet zombie bypass, sending via QUIC datagram "
                    "(count=%d)\n", ++bypassLogCount);
        }
        int ret = quicSendDupAware(ptype, enetPacket->data,
                                     (int)enetPacket->dataLength, true);
        enet_packet_destroy(enetPacket);
        free(dupCopy);  // §Q-DUP-INPUT：已走 bypass 就不再多送一份變三份
        if (ret != 0) {
            Limelog("[VIPLE-MPQUIC] §Q-FAILOVER-BYPASS: QUIC send failed "
                    "(ret=%d)\n", ret);
        }
        return (ret == 0);
    }
#endif

    volatile bool packetFreed = false;

    // Set a callback to use to let us know if the packet has been freed.
    // Freeing can only happen when the packet is acked or send fails.
    enetPacket->userData = (void*)&packetFreed;
    enetPacket->freeCallback = enetPacketFreeCb;

    // Always use channel 0 for GFE and if the requested channel exceeds
    // the peer's supported channel count.
    if (!IS_SUNSHINE() || channelId >= peer->channelCount) {
        channelId = 0;
    }

    // Queue the packet to be sent
    err = enet_peer_send(peer, channelId, enetPacket);
    bool packetQueued = (err == 0);

#ifdef VIPLE_MPQUIC
    // §Q-DUP-INPUT：QUIC 副本排在「等待送出／ACK」的迴圈之前送。
    // 等待迴圈本來的用途是背壓：可靠封包排進 ENet 後，最多等 10 ms（放鎖
    // 睡 1 ms 再重試）直到封包離開本機佇列（送出中、等 ACK）或被 ACK 釋放，
    // 免得送出執行緒在 ENet 已死時把封包一直往死佇列裡塞、節奏整個失控。
    // 但副本若排在迴圈之後：ENet 那條路斷掉時輸入執行緒會先在這裡等滿
    // 每一則，QUIC 副本晚到，等於沒有複製的意義。所以先放掉 enetMutex
    // 把同一份密文在每條可用路徑各排一份（只取 picoquicMutex，不做 I/O、
    // 不睡覺），再用原本的鎖取回來；鎖序不倒（enetMutex 先放、picoquicMutex
    // 後拿，跟迴圈內放鎖睡眠是同一把鎖的放法）。
    // 順序不會亂：seq 在加密時已由 enetMutex 配發、ENet 佇列順序在
    // enet_peer_send 時已固定；放鎖期間另一條執行緒最多先配到下一個 seq
    // 並先把它的 QUIC 副本排進去，host 的 filter 會依 seq 重排。
    // 副本已排進去時，下面的迴圈直接跳過睡眠等待（dupQuicQueued）：
    // 這一則的 ENet 副本仍留在佇列裡由接收執行緒 flush，host 兩份只執行
    // 一次，輸入執行緒不必再為一條死掉的 ENet 久等。副本一份都排不進
    // （太長、沒有路徑）時 dupQuicQueued 維持 false，迴圈照舊背壓。
    if (packetQueued && dupCopy != NULL) {
        PltUnlockMutex(&enetMutex);
        int copies = quicSendDatagramAllPaths(QUIC_FLOW_INPUT, dupCopy, dupCopyLen);
        dupInputEnetSent++;
        if (copies > 0) {
            dupInputQuicCopies += (uint64_t)copies;
            dupQuicQueued = true;
        }
        free(dupCopy);
        dupCopy = NULL;
        PltLockMutex(&enetMutex);
        // 放鎖期間重連路徑可能在持鎖下銷毀 peer/client（同迴圈內的守衛）：
        // 記下來，下面不可再解參考它們（副本已送出時 err<0 分支回 true）。
        if (peer == NULL || client == NULL) {
            enetGoneAfterDupSend = true;
            err = -1;
        }
    }
#endif

    // If there is no more data coming soon, send the packet now
    if (!moreData && packetQueued && !enetGoneAfterDupSend) {
        err = enet_host_service(client, NULL, 0);

        // Wait until the packet is actually sent to provide backpressure on senders
        if (flags & ENET_PACKET_FLAG_RELIABLE) {
            // Don't wait longer than 10 milliseconds to avoid blocking callers for too long.
            // §Q-DUP-INPUT：QUIC 副本已排進去就不再等（dupQuicQueued）——
            // 這一則的背壓已由「副本上了每一條可用路徑」取代；一般封包照舊等。
            for (int i = 0; err >= 0 && i < 10 && !dupQuicQueued; i++) {
                // Break on disconnected, acked/freed, or sent (pending ack).
                if (peer->state != ENET_PEER_STATE_CONNECTED || packetFreed || isPacketSentWaitingForAck(enetPacket)) {
                    break;
                }

                // Release the lock before sleeping to allow another thread to send/receive
                PltUnlockMutex(&enetMutex);
                PltSleepMs(1);
                PltLockMutex(&enetMutex);

                // §Q-ENET-RECONNECT-GUARD (review)：放鎖睡眠期間
                // §Q-ENET-RECONNECT 路徑可能在持鎖下 enet_peer_reset(peer)
                // + enet_host_destroy(client) 並設 NULL。重取鎖後若資源已
                // 被銷毀，enet_host_service(NULL) 會立即 NULL 解參考、
                // 讀 peer->state 也是 NULL deref。入口 null-guard 只檢查一次、
                // 覆蓋不到迴圈內（對照 flushInputOnControlStream 的 Fix J）。
                if (!peer || !client) {
                    err = -1;
                    break;
                }

                // Try to send the packet again
                err = enet_host_service(client, NULL, 0);
            }

            if (!dupQuicQueued && peer && err >= 0 && peer->state == ENET_PEER_STATE_CONNECTED && !packetFreed && !isPacketSentWaitingForAck(enetPacket)) {
                Limelog("Control message took over 10 ms to send (net latency: %u ms | packet loss: %f%%)\n",
                        peer->roundTripTime, peer->packetLoss / (float)ENET_PEER_PACKET_LOSS_SCALE);
            }
        }
    }

    // Remove the free callback now that the packet was sent
    if (!packetFreed) {
        enetPacket->userData = NULL;
        enetPacket->freeCallback = NULL;
    }

#ifdef VIPLE_MPQUIC
    // §REVIEW-1119：peer／client 只在 enetMutex 裡改。解鎖之後再讀是資料競爭，
    // 啟動期可能把已經拆掉的連線看成送成功。
    bool startupFailed = false;
    if (!controlStreamStarted) {
        startupFailed = startupControlFailed || enetReconnectPending || enetReconnecting ||
                        disconnectPending || peer == NULL || client == NULL;
    }
#endif

    PltUnlockMutex(&enetMutex);

    if (err < 0) {
        Limelog("Failed to send ENet control packet\n");
#ifdef VIPLE_MPQUIC
        // §Q-INPUT-QUIC-FALLBACK v1.5.191 Fix K.2：enet_peer_send 失敗時
        // 也嘗試 QUIC datagram fallback。Fix K 只在 null guard 攔截，但
        // peer/client 在重連嘗試期間非 NULL（controlReceiveThread 已重建），
        // enet_peer_send 才是實際失敗點。enetMutex 已在上方 unlock。
        // §Q-REMOTE Fix R.3：放寬到「QUIC 活著」即可（不限 failover）。
        if (dupQuicQueued) {
            // §Q-DUP-INPUT：副本已在等待迴圈之前排進 QUIC（enet_peer_send 那份
            // 可能已被重連路徑釋放，不可再讀 enetPacket）。host 以 seq 去重，
            // 這裡回成功讓輸入執行緒繼續跑，不為死掉的 ENet 回失敗。
            free(dupCopy);  // 已在送副本時 freed 並設 NULL；free(NULL) 無害
            return true;
        }
        if (!packetQueued && controlStreamStarted && quicControlFallbackAvailable()) {
            int ret = quicSendDupAware(ptype, enetPacket->data,
                                         (int)enetPacket->dataLength, true);
            enet_packet_destroy(enetPacket);
            free(dupCopy);  // §Q-DUP-INPUT：已走 fallback 就不再多送一份變三份
            if (ret == 0) {
                return true;  // 走 QUIC 成功 → inputSendThread 繼續正常跑
            }
            return false;
        }
#endif
        if (!packetQueued) {
            enet_packet_destroy(enetPacket);
        }
#ifdef VIPLE_MPQUIC
        free(dupCopy);  // §Q-DUP-INPUT
#endif
        return false;
    }

#ifdef VIPLE_MPQUIC
    // §REVIEW-1118B：封包可能已經交給 ENet（由 teardown 釋放，這裡不銷毀）。
    // 啟動期只要重連已開始、連線已拆、或接收執行緒已走上斷線收尾，就不能回成功。
    if (startupFailed) {
        static int preStartDropLog;
        if (preStartDropLog < 3) {
            preStartDropLog++;
            Limelog("[VIPLE-CTRL] control send failed before stream start (ENet down)\n");
        }
        free(dupCopy);  // §Q-DUP-INPUT
        return false;
    }
#endif
#ifdef VIPLE_MPQUIC
    // §Q-DUP-INPUT：QUIC 副本已在 enet_peer_send 之後、等待迴圈之前送完
    // （見上方 packetQueued 後的送出點），這裡只剩防呆：packetQueued 為
    // false 的封包不會走到這裡（err<0 分支已 return），dupCopy 在那時已
    // freed 並設 NULL，不會再多送一份變三份。
    free(dupCopy);
#endif
    return true;
}

static bool sendMessageTcp(short ptype, short paylen, const void* payload) {
    PNVCTL_TCP_PACKET_HEADER packet;
    bool ret;

    LC_ASSERT(AppVersionQuad[0] < 5);

    // §REVIEW-1215 R078：不修——Gen 3／4 的 TCP 控制流沒有序列化（lossStats、IDR、RFI 各自寫同一個 ctlSock，
    // 要回覆的還會各自讀）。要修得用一把鎖包住「寫出＋讀回覆」，而讀回覆是阻塞的，收場時會卡住其他要送的執行緒；
    // 這一代的 host 已經找不到可以實測的，改了沒辦法確認沒有把它弄壞。

    // §REVIEW-1119：加密路徑已擋負的 paylen。這裡 short 轉成 size_t 會把 malloc 配太小，memcpy 寫過界。
    if (paylen < 0) {
        return false;
    }

    packet = malloc(sizeof(*packet) + paylen);
    if (packet == NULL) {
        return false;
    }

    packet->type = LE16(ptype);
    packet->payloadLength = LE16(paylen);
    memcpy(&packet[1], payload, paylen);

    ret = sendExactTcp(ctlSock, (char*) packet, sizeof(*packet) + paylen);
    free(packet);

    return ret;
}

static bool sendMessageAndForget(short ptype, short paylen, const void* payload, uint8_t channelId, uint32_t flags, bool moreData) {
    bool ret;

    // Unlike regular sockets, ENet sockets aren't safe to invoke from multiple
    // threads at once. We have to synchronize them with a lock.
    if (AppVersionQuad[0] >= 5) {
        ret = sendMessageEnet(ptype, paylen, payload, channelId, flags, moreData);
    }
    else {
        ret = sendMessageTcp(ptype, paylen, payload);
    }

    return ret;
}

static bool sendMessageAndDiscardReply(short ptype, short paylen, const void* payload, uint8_t channelId, uint32_t flags, bool moreData) {
    if (AppVersionQuad[0] >= 5) {
        if (!sendMessageEnet(ptype, paylen, payload, channelId, flags, moreData)) {
            return false;
        }
    }
    else {
        PNVCTL_TCP_PACKET_HEADER reply;

        if (!sendMessageTcp(ptype, paylen, payload)) {
            return false;
        }

        // Discard the response
        reply = readNvctlPacketTcp();
        if (reply == NULL) {
            return false;
        }

        free(reply);
    }

    return true;
}

// This intercept function drops disconnect events to allow us to process
// pending receives first. It works around what appears to be a bug in ENet
// where pending disconnects can cause loss of unprocessed received data.
//
// §ENET-DISC-PEER（上游 41cedb8＋e80a786）：這個 hook 在 ENet 驗證封包之前就會看到每一個收到的
// datagram，所以只認「單一 DISCONNECT 命令、peerID／sessionID 對得上這個 host 的 peer、來源位址
// 等於該 peer 目前的位址」的封包。其餘一律交給 ENet 自己處理：真正的斷線（例如從 host 的另一個
// 位址送來）仍會變成 DISCONNECT 事件或改變 peer 狀態，只是少了等待未處理資料的那段緩衝。
// 標頭有兩種長度（帶不帶 sentTime），有 checksum 時再多 4 bytes，和 enet/protocol.c 的算法相同。
// 本地調整：上游比對全域 peer；這裡改從 host->peers[] 找，因為 §Q-ENET-RECONNECT 的 probation
// 期間 newClient／newPeer 還沒發布（全域 peer 是 NULL），仍要靠這個 hook 辨識 host 的拒絕。
static int ignoreDisconnectIntercept(ENetHost* host, ENetEvent* event) {
    if (host->receivedDataLength >= sizeof(ENetProtocolCommandHeader)) {
        ENetProtocolHeader* protoHeader = (ENetProtocolHeader*)host->receivedData;
        enet_uint16 peerID = ENET_NET_TO_HOST_16(protoHeader->peerID);
        enet_uint8 sessionID = (peerID & ENET_PROTOCOL_HEADER_SESSION_MASK) >> ENET_PROTOCOL_HEADER_SESSION_SHIFT;
        size_t headerSize = (peerID & ENET_PROTOCOL_HEADER_FLAG_SENT_TIME) ?
                            sizeof(ENetProtocolHeader) :
                            sizeof(ENetProtocolHeader) - sizeof(protoHeader->sentTime);
        ENetProtocolDisconnect* disconnect;
        ENetPeer* targetPeer;

        // ENet 把 checksum 放在（可有可無的）sentTime 之後
        if (host->checksum != NULL) {
            headerSize += sizeof(enet_uint32);
        }

        // DISCONNECT datagram 只含一個 DISCONNECT 命令
        if (host->receivedDataLength != headerSize + sizeof(ENetProtocolDisconnect)) {
            return 0;
        }

        peerID &= ~(ENET_PROTOCOL_HEADER_FLAG_MASK | ENET_PROTOCOL_HEADER_SESSION_MASK);
        if (peerID >= host->peerCount) {
            return 0;
        }
        targetPeer = &host->peers[peerID];
        if (targetPeer->state == ENET_PEER_STATE_DISCONNECTED ||
            peerID != targetPeer->incomingPeerID ||
            sessionID != targetPeer->incomingSessionID ||
            !enet_address_equal(&host->receivedPeerAddress, &targetPeer->address)) {
            return 0;
        }

        disconnect = (ENetProtocolDisconnect*)(host->receivedData + headerSize);
        if ((disconnect->header.command & ENET_PROTOCOL_COMMAND_MASK) == ENET_PROTOCOL_COMMAND_DISCONNECT) {
            Limelog("ENet disconnect event pending\n");
            disconnectPending = true;
            if (event) {
                event->type = ENET_EVENT_TYPE_NONE;
            }
            return 1;
        }
    }

    return 0;
}

static void asyncCallbackThreadFunc(void* context) {
    PQUEUED_ASYNC_CALLBACK queuedCb, nextCb;

    while (LbqWaitForQueueElement(&asyncCallbackQueue, (void**)&queuedCb) == LBQ_SUCCESS) {
        switch (queuedCb->typeIndex) {
        case IDX_RUMBLE_DATA:
            // Look for another rumble packet to batch with
            while (LbqPeekQueueElement(&asyncCallbackQueue, (void**)&nextCb) == LBQ_SUCCESS) {
                // Don't batch with the next packet if it is a different type or controller number
                if (nextCb->typeIndex != queuedCb->typeIndex ||
                        nextCb->data.rumble.controllerNumber != queuedCb->data.rumble.controllerNumber) {
                    break;
                }

                // This entry is batchable, so pop it off the queue
                if (LbqPollQueueElement(&asyncCallbackQueue, (void**)&nextCb) != LBQ_SUCCESS) {
                    break;
                }

                // Replace the old entry with the new one
                free(queuedCb);
                queuedCb = nextCb;
            }

            ListenerCallbacks.rumble(queuedCb->data.rumble.controllerNumber,
                                     queuedCb->data.rumble.lowFreqRumble,
                                     queuedCb->data.rumble.highFreqRumble);
            break;
        case IDX_RUMBLE_TRIGGER_DATA:
            // Look for another rumble triggers packet to batch with
            while (LbqPeekQueueElement(&asyncCallbackQueue, (void**)&nextCb) == LBQ_SUCCESS) {
                // Don't batch with the next packet if it is a different type or controller number
                if (nextCb->typeIndex != queuedCb->typeIndex ||
                        nextCb->data.rumbleTriggers.controllerNumber != queuedCb->data.rumbleTriggers.controllerNumber) {
                    break;
                }

                // This entry is batchable, so pop it off the queue
                if (LbqPollQueueElement(&asyncCallbackQueue, (void**)&nextCb) != LBQ_SUCCESS) {
                    break;
                }

                // Replace the old entry with the new one
                free(queuedCb);
                queuedCb = nextCb;
            }

            ListenerCallbacks.rumbleTriggers(queuedCb->data.rumbleTriggers.controllerNumber,
                                             queuedCb->data.rumbleTriggers.leftTriggerMotor,
                                             queuedCb->data.rumbleTriggers.rightTriggerMotor);
            break;
        case IDX_SET_RGB_LED:
            // Look for another controller LED packet to batch with
            while (LbqPeekQueueElement(&asyncCallbackQueue, (void**)&nextCb) == LBQ_SUCCESS) {
                // Don't batch with the next packet if it is a different type or controller number
                if (nextCb->typeIndex != queuedCb->typeIndex ||
                        nextCb->data.setControllerLed.controllerNumber != queuedCb->data.setControllerLed.controllerNumber) {
                    break;
                }

                // This entry is batchable, so pop it off the queue
                if (LbqPollQueueElement(&asyncCallbackQueue, (void**)&nextCb) != LBQ_SUCCESS) {
                    break;
                }

                // Replace the old entry with the new one
                free(queuedCb);
                queuedCb = nextCb;
            }

            ListenerCallbacks.setControllerLED(queuedCb->data.setControllerLed.controllerNumber,
                                               queuedCb->data.setControllerLed.r,
                                               queuedCb->data.setControllerLed.g,
                                               queuedCb->data.setControllerLed.b);
            break;
        case IDX_HDR_INFO:
            // HDR state is maintained globally, so we just invoke the client callback here.
            // These events are stateless, so we can consume all of them now.
            while (LbqPeekQueueElement(&asyncCallbackQueue, (void**)&nextCb) == LBQ_SUCCESS && nextCb->typeIndex == queuedCb->typeIndex) {
                // This entry is batchable, so pop it off the queue
                if (LbqPollQueueElement(&asyncCallbackQueue, (void**)&nextCb) != LBQ_SUCCESS) {
                    break;
                }

                // Replace the old entry with the new one
                free(queuedCb);
                queuedCb = nextCb;
            }

            ListenerCallbacks.setHdrMode(hdrEnabled);
            break;

        case IDX_SET_MOTION_EVENT:
            // These events are infrequent and cannot be batched
            ListenerCallbacks.setMotionEventState(queuedCb->data.setMotionEventState.controllerNumber,
                                                  queuedCb->data.setMotionEventState.motionType,
                                                  queuedCb->data.setMotionEventState.reportRateHz);
            break;
        case IDX_DS_ADAPTIVE_TRIGGERS:
            ListenerCallbacks.setAdaptiveTriggers(queuedCb->data.dsAdaptiveTrigger.controllerNumber,
                                                  queuedCb->data.dsAdaptiveTrigger.eventFlags,
                                                  queuedCb->data.dsAdaptiveTrigger.typeLeft,
                                                  queuedCb->data.dsAdaptiveTrigger.typeRight,
                                                  queuedCb->data.dsAdaptiveTrigger.left,
                                                  queuedCb->data.dsAdaptiveTrigger.right);
            break;
        case IDX_SC_HID_FEATURE_REQ:
            // §SC-HID: forward to sc_hid.cpp to probe real SC and send response
            if (ListenerCallbacks.scHidFeatureRequest != NULL) {
                ListenerCallbacks.scHidFeatureRequest(queuedCb->data.scHidFeatureRequest.reportId,
                                                      queuedCb->data.scHidFeatureRequest.op,
                                                      queuedCb->data.scHidFeatureRequest.seq,
                                                      queuedCb->data.scHidFeatureRequest.query,
                                                      queuedCb->data.scHidFeatureRequest.queryLen);
            }
            break;
        case IDX_VIPLE_VR_S2C:
            // §VR：fixupMissingCallbacks 保證 vrMessage 非 NULL
            ListenerCallbacks.vrMessage(queuedCb->data.vrS2C.buf, queuedCb->data.vrS2C.len);
            break;
        default:
            // Unhandled packet type from queueAsyncCallback()
            LC_ASSERT(false);
            break;
        }

        free(queuedCb);
    }
}

static bool needsAsyncCallback(unsigned short packetType) {
    return packetType == packetTypes[IDX_RUMBLE_DATA] ||
           packetType == packetTypes[IDX_RUMBLE_TRIGGER_DATA] ||
           packetType == packetTypes[IDX_SET_MOTION_EVENT] ||
           packetType == packetTypes[IDX_SET_RGB_LED] ||
           packetType == packetTypes[IDX_HDR_INFO] ||
           packetType == packetTypes[IDX_DS_ADAPTIVE_TRIGGERS] ||
           (packetTypes[IDX_SC_HID_FEATURE_REQ] != -1 && packetType == packetTypes[IDX_SC_HID_FEATURE_REQ]) ||
           // §VR：只有協商過的 VR session 才收 0x5508；一般 session 照舊忽略
           ((VrFlags & VIPLE_VR_SF_ENABLED) && packetType == (unsigned short)VIPLE_VR_PTYPE_S2C);
}

static void queueAsyncCallback(PNVCTL_ENET_PACKET_HEADER_V1 ctlHdr, int packetLength) {
    BYTE_BUFFER bb;
    PQUEUED_ASYNC_CALLBACK queuedCb;
    int err;

    LC_ASSERT(needsAsyncCallback(ctlHdr->type));

    queuedCb = malloc(sizeof(*queuedCb));
    if (!queuedCb) {
        return;
    }

    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);

    if (ctlHdr->type == packetTypes[IDX_RUMBLE_DATA]) {
        // §REVIEW-1118：截斷封包時 BbAdvanceBuffer 失敗不會推進位置，後面的 BbGet* 會把前面的位元組讀成錯誤欄位。讀不齊就丟棄，不要送進回呼。
        if (!BbAdvanceBuffer(&bb, 4) ||
            !BbGet16(&bb, &queuedCb->data.rumble.controllerNumber) ||
            !BbGet16(&bb, &queuedCb->data.rumble.lowFreqRumble) ||
            !BbGet16(&bb, &queuedCb->data.rumble.highFreqRumble)) {
            free(queuedCb);
            return;
        }

        queuedCb->typeIndex = IDX_RUMBLE_DATA;
    }
    else if (ctlHdr->type == packetTypes[IDX_RUMBLE_TRIGGER_DATA]) {
        if (!BbGet16(&bb, &queuedCb->data.rumbleTriggers.controllerNumber) ||
            !BbGet16(&bb, &queuedCb->data.rumbleTriggers.leftTriggerMotor) ||
            !BbGet16(&bb, &queuedCb->data.rumbleTriggers.rightTriggerMotor)) {
            free(queuedCb);
            return;
        }

        queuedCb->typeIndex = IDX_RUMBLE_TRIGGER_DATA;
    }
    else if (ctlHdr->type == packetTypes[IDX_SET_MOTION_EVENT]) {
        if (!BbGet16(&bb, &queuedCb->data.setMotionEventState.controllerNumber) ||
            !BbGet16(&bb, &queuedCb->data.setMotionEventState.reportRateHz) ||
            !BbGet8(&bb, &queuedCb->data.setMotionEventState.motionType)) {
            free(queuedCb);
            return;
        }

        queuedCb->typeIndex = IDX_SET_MOTION_EVENT;
    }
    else if (ctlHdr->type == packetTypes[IDX_SET_RGB_LED]) {
        if (!BbGet16(&bb, &queuedCb->data.setControllerLed.controllerNumber) ||
            !BbGet8(&bb, &queuedCb->data.setControllerLed.r) ||
            !BbGet8(&bb, &queuedCb->data.setControllerLed.g) ||
            !BbGet8(&bb, &queuedCb->data.setControllerLed.b)) {
            free(queuedCb);
            return;
        }

        queuedCb->typeIndex = IDX_SET_RGB_LED;
    }
    else if (ctlHdr->type == packetTypes[IDX_HDR_INFO]) {
        queuedCb->typeIndex = IDX_HDR_INFO;
    }
    else if (ctlHdr->type == packetTypes[IDX_DS_ADAPTIVE_TRIGGERS]){
        if (!BbGet16(&bb, &queuedCb->data.dsAdaptiveTrigger.controllerNumber) ||
            !BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.eventFlags) ||
            !BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.typeLeft) ||
            !BbGet8(&bb, &queuedCb->data.dsAdaptiveTrigger.typeRight) ||
            !BbGetBytes(&bb, queuedCb->data.dsAdaptiveTrigger.left, DS_EFFECT_PAYLOAD_SIZE) ||
            !BbGetBytes(&bb, queuedCb->data.dsAdaptiveTrigger.right, DS_EFFECT_PAYLOAD_SIZE)) {
            free(queuedCb);
            return;
        }
        queuedCb->typeIndex = IDX_DS_ADAPTIVE_TRIGGERS;
    }
    else if (packetTypes[IDX_SC_HID_FEATURE_REQ] != -1 &&
             ctlHdr->type == packetTypes[IDX_SC_HID_FEATURE_REQ]) {
        // §SC-HID Phase 2C: host relays a Steam feature op (op + seq + Steam's query)
        // §REVIEW-1119：截斷封包的 BbGet8 失敗時不要照樣排進 scHidFeatureRequest。其他類型在 §REVIEW-1118 已經是讀不齊就丟。
        if (!BbGet8(&bb, &queuedCb->data.scHidFeatureRequest.reportId) ||
            !BbGet8(&bb, &queuedCb->data.scHidFeatureRequest.op) ||
            !BbGet8(&bb, &queuedCb->data.scHidFeatureRequest.seq) ||
            !BbGet8(&bb, &queuedCb->data.scHidFeatureRequest.queryLen)) {
            free(queuedCb);
            return;
        }
        // VipleStream REVIEW-1111 (round 2): queryLen comes from the wire (0..255) and the query buffer is 64 bytes;
        // a short packet also left the buffer unfilled. Clamp the length and zero the query when it cannot be read.
        if (!BbGetBytes(&bb, queuedCb->data.scHidFeatureRequest.query, 64)) {
            memset(queuedCb->data.scHidFeatureRequest.query, 0, 64);
            queuedCb->data.scHidFeatureRequest.queryLen = 0;
        }
        if (queuedCb->data.scHidFeatureRequest.queryLen > 64) {
            queuedCb->data.scHidFeatureRequest.queryLen = 64;
        }
        queuedCb->typeIndex = IDX_SC_HID_FEATURE_REQ;
    }
    else if ((VrFlags & VIPLE_VR_SF_ENABLED) && ctlHdr->type == (unsigned short)VIPLE_VR_PTYPE_S2C) {
        int len = packetLength - (int)sizeof(*ctlHdr);
        if (len <= 0 || len > VIPLE_VR_MAX_CTRL_PAYLOAD) {
            static uint64_t lastBadLenLogMs;
            uint64_t nowMs = PltGetMillis();
            if (lastBadLenLogMs == 0 || nowMs - lastBadLenLogMs >= 1000) {
                Limelog("[VIPLE-VR-SESSION] dropping VR_S2C with bad length %d\n", len);
                lastBadLenLogMs = nowMs;
            }
            free(queuedCb);
            return;
        }
        // §VR-MULTILINK：LINK_READY 由 common-c 自己處理（其餘 subtype 照舊交給 app）
        vrmlOnS2C((const unsigned char*)(ctlHdr + 1), len);
        queuedCb->data.vrS2C.len = (uint8_t)len;
        memcpy(queuedCb->data.vrS2C.buf, (const uint8_t*)(ctlHdr + 1), (size_t)len);
        queuedCb->typeIndex = IDX_VIPLE_VR_S2C;
    }
    else {
        // Unhandled packet type from needsAsyncCallback()
        LC_ASSERT(false);
        free(queuedCb);
        return;
    }

    err = LbqOfferQueueItem(&asyncCallbackQueue, queuedCb, &queuedCb->entry);
    if (err != LBQ_SUCCESS) {
        Limelog("Failed to queue async callback: %d\n", err);
        free(queuedCb);
    }
}

#ifdef VIPLE_MPQUIC
// §M01-C：比對兩個位址的 IP（不比 port——探測 socket 每次拿到的 port 都是
// OS 隨機分配的）。family 不同（含全 0 的初值）一律視為不同。
static bool enetReconnectSameIp(const struct sockaddr_storage* a, const struct sockaddr_storage* b) {
    if (a->ss_family != b->ss_family) {
        return false;
    }
    if (a->ss_family == AF_INET) {
        return ((const struct sockaddr_in*)a)->sin_addr.s_addr ==
               ((const struct sockaddr_in*)b)->sin_addr.s_addr;
    }
#ifdef AF_INET6
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6* a6 = (const struct sockaddr_in6*)a;
        const struct sockaddr_in6* b6 = (const struct sockaddr_in6*)b;
        return memcmp(&a6->sin6_addr, &b6->sin6_addr, sizeof(a6->sin6_addr)) == 0 &&
               a6->sin6_scope_id == b6->sin6_scope_id;
    }
#endif
    return false;
}

// §M01-C：ENet 重連前的路由探測。對 RemoteAddr:ControlPortNumber 做 UDP
// connect()+getsockname()，不綁定、不送封包，只問 OS「此刻會從哪個本機
// 位址去 host」——與 session 起點 Connection.c 決定 LocalAddr
//（getLocalAddressByUdpConnect）同一套語意，所以重連選到的介面就是「此刻
// 做初次連線會選的那張」（有線在就是有線；只剩 Wi-Fi 就是 Wi-Fi；換了 IP
// 就跟著換）。
// 不用 lcEnumNetInterfaces()：Android 那份是 session 起點的 JNI 快照、session
// 中永不更新；Linux 把 docker0／virbr0 等未知介面都分類成 ETHERNET；都不能
// 拿來判斷「網路回來了」。
// 回傳 0 = 有路由（*localOut 為實際本機位址）；非 0 = 沒有路由（socket 錯誤碼，
// 例如 WSAENETUNREACH 10051／ENETUNREACH；-1 = OS 給了未指定位址）。
// 不印 log（重連迴圈每秒呼叫；狀態轉換由呼叫端印）——所以直接用 socket()
// 而不是會印「socket() failed」的 createSocket()。
static int enetReconnectProbeRoute(const struct sockaddr_storage* remote,
                                   struct sockaddr_storage* localOut, SOCKADDR_LEN* localLenOut) {
    LC_SOCKADDR target;
    SOCKET s;
    int err;

    s = socket(remote->ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        err = LastSocketFail();
        return err;
    }

    memcpy(&target, remote, AddrLen);
    SET_PORT(&target, ControlPortNumber);
    if (connect(s, (struct sockaddr*)&target, AddrLen) < 0) {
        err = LastSocketFail();
        closeSocket(s);
        return err;
    }

    memset(localOut, 0, sizeof(*localOut));
    *localLenOut = sizeof(*localOut);
    if (getsockname(s, (struct sockaddr*)localOut, localLenOut) < 0) {
        err = LastSocketFail();
        closeSocket(s);
        return err;
    }
    closeSocket(s);

    // 未指定位址（0.0.0.0／::）視同沒有路由
    if (localOut->ss_family == AF_INET) {
        return ((struct sockaddr_in*)localOut)->sin_addr.s_addr != 0 ? 0 : -1;
    }
#ifdef AF_INET6
    if (localOut->ss_family == AF_INET6) {
        const unsigned char* b = (const unsigned char*)&((struct sockaddr_in6*)localOut)->sin6_addr;
        for (size_t i = 0; i < sizeof(struct in6_addr); i++) {
            if (b[i] != 0) {
                return 0;
            }
        }
        return -1;
    }
#endif
    return -1;
}

// §Q-RTT-PICK（2026-12-29）：控制連線原本只照 OS 路由連 session 位址，不看 QUIC 量到哪條路快。實例：影像因為 WARP 出事
// 換到 100 ms 的 Tailscale，控制連線重連卻又接回 WARP，整場停在 190 ms。這裡找 QUIC 正在用的最快那條，回傳它的 host 位址。
// 只在 OS 路由本來就會從那條路的本機位址出去時才用（不必綁網卡，各平台都成立）。
static bool enetPickFastPath(struct sockaddr_storage* peerOut, struct sockaddr_storage* localOut,
                             SOCKADDR_LEN* localLenOut, float* rttMsOut) {
    struct sockaddr_storage pathLocal;
    if (vrmlLinkCount() > 0 || !quicIsConnected() || !quicGetFastestPath(&pathLocal, peerOut, rttMsOut) ||
            peerOut->ss_family != RemoteAddr.ss_family) {
        return false;
    }
    return enetReconnectProbeRoute(peerOut, localOut, localLenOut) == 0 &&
           enetReconnectSameIp(localOut, &pathLocal);
}

// §M01-C：連線嘗試失敗後的指數退避（1→2→4→8→10 s）。host 連續拒絕 ≥20 次
//（stale peer 遲遲不清）時上限放寬到 30 s，降低 host「Rejected connection」
// 警告的 log 量。
static uint32_t enetReconnectNextBackoff(uint32_t curMs, int consecRejects) {
    uint32_t capMs = consecRejects >= 20 ? 30000 : 10000;
    uint32_t nextMs = curMs * 2;
    return nextMs > capMs ? capMs : nextMs;
}
#endif

static void controlReceiveThreadFunc(void* context) {
    int err;
#ifdef VIPLE_MPQUIC
    // §M01-C：重連成功 5 s 後在 control thread 持鎖讀一次 peer，印出
    // 「ENet healthy rtt=… inTransit=…」當作 ENet 雙向可用的正面證據
    //（periodic ping 0x0200 是 reliable，有 ack 才會更新 RTT）。0 = 不印。
    uint64_t enetHealthLogAtMs = 0;
    uint64_t enetHealthReconnectedAtMs = 0;
    // §VR-CTRL-ROUTE（2026-11-08）：ENet 目前連的 host 位址（re-home 之後就不是 RemoteAddr）與每 500 ms 的路由檢查
    struct sockaddr_storage enetPeerAddr;
    memcpy(&enetPeerAddr, &RemoteAddr, sizeof(enetPeerAddr));
    uint64_t ctrlRouteCheckMs = 0;
    int ctrlRouteFails = 0;
    uint64_t ctrlStaleCheckMs = 0;  // §CTRL-STALE-ENET：上一次檢查
    uint64_t ctrlStaleLastMs = 0;   // §CTRL-STALE-ENET：上一次因此重連（0＝還沒有）
    uint64_t ctrlFastCheckMs = 0;   // §Q-RTT-PICK：上一次檢查
    uint64_t ctrlSlowSinceMs = 0;   // §Q-RTT-PICK：控制連線從什麼時候起比別條路慢（0＝沒有）
    uint64_t ctrlFastMoveMs = 0;    // §Q-RTT-PICK：上一次因此搬動（0＝還沒有）
    uint64_t ctrlLagSinceMs = 0;    // §CTRL-LAG-ENET：連線正常而 ENet RTT 膨脹開始的時刻（0＝沒有）
    uint64_t ctrlGoneCheckMs = 0;   // §CTRL-HOST-GONE：上一次檢查
    uint64_t ctrlGoneLastMs = 0;    // §CTRL-HOST-GONE：上一次因此重連（0＝還沒有）
    // §CTRL-LINK-LOCAL：控制連線實際綁的本機位址（重連時指定了另一張網卡之後才有值；沒有值＝OS 路由選的那一張）
    struct sockaddr_storage ctrlLocal;
    bool ctrlLocalValid = false;
    uint64_t ctrlPrimaryGoodSinceMs = 0;  // §CTRL-REGAIN：控制連線在別張網卡上時，原本那張的連線從什麼時候起一直是通的
    memset(&ctrlLocal, 0, sizeof(ctrlLocal));
    // §REVIEW-1215 SV-R078：§VR-CTRL-ROUTE 探到的本機位址原本宣告在迴圈內、沒有初值，enetReconnectProbeRoute 在
    // socket()／connect() 失敗時不寫它，後面卻照樣拿去比對（讀未初始化的堆疊）。搬到這裡並清成 0：探測失敗時沿用上一次
    // 探到的位址（原本堆疊殘值實際上的效果），從來沒探到過就是 family 0，vrmlPickOtherAlive 回 0
    struct sockaddr_storage routeLocal;
    memset(&routeLocal, 0, sizeof(routeLocal));
#endif

    // This is only used for ENet
    if (AppVersionQuad[0] < 5) {
        return;
    }

#ifdef VIPLE_MPQUIC
enet_main_loop:
#endif
    while (!PltIsThreadInterrupted(&controlReceiveThread)) {
        ENetEvent event;
        enet_uint32 waitTimeMs;
#ifdef VIPLE_MPQUIC
        bool healthLogNow = false;
        enet_uint32 healthRtt = 0, healthRttVar = 0, healthInTransit = 0;
        int enetAckQuietMs = -1;  // §CTRL-LAG-ACK：ENet 最近一次收到 ACK 距今多久（-1＝還沒收過／不是連線狀態）
        int healthState = 0;
#endif

        PltLockMutex(&enetMutex);

        // Poll for new packets and process retransmissions
        err = serviceEnetHost(client, &event, 0);

        // Compute the next time we need to wake up to handle
        // the RTO timer or a ping.
        if (err == 0) {
            if (ENET_TIME_LESS(peer->nextTimeout, client->serviceTime)) {
                // This can happen when we have no unacked reliable messages
                waitTimeMs = 10;
            }
            else {
                // We add 1 ms just to ensure we're unlikely to undershoot the sleep() and have to
                // do a tiny sleep for another iteration before the timeout is ready to be serviced.
                waitTimeMs = ENET_TIME_DIFFERENCE(peer->nextTimeout, client->serviceTime) + 1;
            }

            // Ensure we don't sleep through a ping
            if (peer->lastReceiveTime && peer->lastSendTime) {
                enet_uint32 timeSinceLastRecv = ENET_TIME_DIFFERENCE(client->serviceTime, peer->lastReceiveTime);
                enet_uint32 timeSinceLastSend = ENET_TIME_DIFFERENCE(client->serviceTime, peer->lastSendTime);
                enet_uint32 timeSinceLastComm = MIN(timeSinceLastSend, timeSinceLastRecv);

                if (timeSinceLastComm >= peer->pingInterval) {
                    // Ping is due now for this peer
                    waitTimeMs = 0;
                } else {
                    waitTimeMs = MIN(waitTimeMs, peer->pingInterval - timeSinceLastComm);
                }
            }
            else {
                waitTimeMs = MIN(waitTimeMs, peer->pingInterval);
            }
        }

#ifdef VIPLE_MPQUIC
        // §M01-C：持鎖更新 LiGetEstimatedRttInfo() 的無鎖快照（語意同上游：
        // peer 是 CONNECTED 才算有效）。
        if (peer->state == ENET_PEER_STATE_CONNECTED) {
            enetRttSnap = peer->roundTripTime;
            enetRttVarSnap = peer->roundTripTimeVariance;
            enetRttValid = 1;
            if (peer->lastReceiveTime != 0) {
                const enet_uint32 ackQuiet = ENET_TIME_DIFFERENCE(client->serviceTime, peer->lastReceiveTime);
                enetAckQuietMs = ackQuiet > 60000 ? 60000 : (int)ackQuiet;
            }
            enetAckQuietSnap = enetAckQuietMs;
        }
        else {
            enetRttValid = 0;
            enetAckQuietSnap = -1;
        }
        // §M01-C：重連 5 s 後的一次性健康檢查（值在鎖內取、log 在鎖外印）
        if (enetHealthLogAtMs != 0 && PltGetMillis() >= enetHealthLogAtMs) {
            enetHealthLogAtMs = 0;
            healthLogNow = true;
            healthRtt = peer->roundTripTime;
            healthRttVar = peer->roundTripTimeVariance;
            healthInTransit = peer->reliableDataInTransit;
            healthState = (int)peer->state;
        }
#endif

        PltUnlockMutex(&enetMutex);

#ifdef VIPLE_MPQUIC
        // §VR-CTRL-ROUTE（2026-11-08）：VR 多連線時每 500 ms 看 ENet 連著的 host 位址還通不通：OS 沒有路由，或連到同一個
        // 位址的那條連線 1 s 收不到 PONG（頭盔暫停家用 Wi-Fi 後網卡位址還留著、路由也還在，只看路由抓不到——11-08 晚實測）。
        // ENet 自己要 10 秒逾時才發現（控制通道斷 18～25 秒、這段期間 host 也不送震動）。連著兩次不通、而另一條連線的
        // host 位址還通，就直接進重連——重連流程會立刻改連那個位址。只在這一圈沒有事件時做（err == 0），不丟掉收到的封包
        // §CTRL-LINK-LOCAL（2026-11-18）：每 250 ms 看一次（原本 500 ms），並且改看「控制連線那張網卡的那條連線」
        // 多久沒有 PONG（600 ms＝連掉兩個）。原本看的是「連到同一個 server 位址的任何一條連線」——桌機有線＋Wi-Fi 在同一個
        // 網段時兩條的 server 位址相同，有線那條路死了也看不出來，控制連線就一直卡在有線上。
        if (err == 0 && !disconnectPending && !ConnectionInterrupted && vrmlLinkCount() > 0 &&
                PltGetMillis() - ctrlRouteCheckMs >= 250) {
            struct sockaddr_storage other, otherLocal;
            SOCKADDR_LEN routeLocalLen = 0;
            int routeErr, quietMs;
            ctrlRouteCheckMs = PltGetMillis();
            routeErr = enetReconnectProbeRoute(&enetPeerAddr, &routeLocal, &routeLocalLen);
            quietMs = vrmlLinkQuietMsByLocal(ctrlLocalValid ? &ctrlLocal : &routeLocal);
            if (routeErr == 0 && (quietMs >= 0 ? quietMs < 600 : vrmlServerAddrState(&enetPeerAddr) != 0)) {
                ctrlRouteFails = 0;
                // §CTRL-REGAIN（2026-11-18）：控制連線被移到別張網卡（例：有線那條不通、改走 Wi-Fi）之後，原本那張的連線
                // 連續 15 秒都通，就移回去——有線的往返時間與抖動都比 Wi-Fi 小（實測 1 ms／0 對 14 ms／13）。
                // 現在這張是頭盔的專用熱點時不移（它本來就比家用 Wi-Fi 好）。只在平面多連線做：那種 host 一定會讓新連線接手
                if (StreamConfig.flatMultilink && ctrlLocalValid && !enetReconnectSameIp(&ctrlLocal, &LocalAddr) &&
                        !vrmlLocalIsDedicated(&ctrlLocal)) {
                    int pq = vrmlLinkQuietMsByLocal(&LocalAddr);
                    if (pq >= 0 && pq < 600) {
                        if (ctrlPrimaryGoodSinceMs == 0) {
                            ctrlPrimaryGoodSinceMs = ctrlRouteCheckMs;
                        }
                        else if (ctrlRouteCheckMs - ctrlPrimaryGoodSinceMs >= 15000) {
                            struct sockaddr_storage backLocal;
                            SOCKADDR_LEN backLen = 0;
                            // §REVIEW-1119：重連是從 session 位址重來，不是從現在這條（可能已改連別的 host）。
                            // OS 此刻若不會從 LocalAddr 出去，結果不是白拆一條還在用的連線，就是指到不通的網卡後
                            // 又被綁回現在這張，每 15 秒一次。路由還沒回來就把計時歸到現在，避免每 250 ms 探一次。
                            if (enetReconnectProbeRoute(&RemoteAddr, &backLocal, &backLen) == 0 &&
                                    enetReconnectSameIp(&backLocal, &LocalAddr)) {
                                Limelog("[VIPLE-VR-LINK] control connection: the session interface has been answering for 15 s - moving back to it\n");
                                ctrlPrimaryGoodSinceMs = 0;
                                ctrlRouteFails = 0;
                                enetReconnectPending = 1;
                                goto enet_reconnect_wait;
                            }
                            ctrlPrimaryGoodSinceMs = ctrlRouteCheckMs;
                        }
                    }
                    else {
                        ctrlPrimaryGoodSinceMs = 0;
                    }
                }
                else {
                    ctrlPrimaryGoodSinceMs = 0;
                }
            }
            else if (++ctrlRouteFails >= 2 && controlGraceAvailable() &&
                     (vrmlOtherAliveServer(&enetPeerAddr, &other) ||
                      vrmlPickOtherAlive(ctrlLocalValid ? &ctrlLocal : &routeLocal, &other, &otherLocal, NULL, 0))) {
                char fromStr[URLSAFESTRING_LEN], toStr[URLSAFESTRING_LEN];
                addrToUrlSafeString(&enetPeerAddr, fromStr, sizeof(fromStr));
                addrToUrlSafeString(&other, toStr, sizeof(toStr));
                Limelog("[VIPLE-VR-LINK] control route: lost %s (no route, or no answer on its link); reconnecting the control connection now (%s is up)\n",
                        fromStr, toStr);
                ctrlRouteFails = 0;
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
        }
        // §Q-RTT-PICK：控制連線持續比 QUIC 最快的路慢很多，而且那條路是另一個 host 位址 → 搬過去（重連期間輸入走 QUIC）
        if (err == 0 && !disconnectPending && !ConnectionInterrupted && enetRttValid &&
                PltGetMillis() - ctrlFastCheckMs >= 1000) {
            struct sockaddr_storage fastPeer, fastLocal;
            SOCKADDR_LEN fastLocalLen = 0;
            float fastRtt = 0;
            ctrlFastCheckMs = PltGetMillis();
            if (!enetPickFastPath(&fastPeer, &fastLocal, &fastLocalLen, &fastRtt) || enetReconnectSameIp(&fastPeer, &enetPeerAddr)) {
                ctrlSlowSinceMs = 0;
            }
            else if (quicCtrlShouldMove(fastRtt, (float)enetRttSnap, ctrlFastCheckMs, ctrlFastMoveMs, &ctrlSlowSinceMs)) {
                Limelog("[VIPLE-MPQUIC] §Q-RTT-PICK: control connection is at %u ms while another path is at %.0f ms - moving it there\n",
                        (unsigned int)enetRttSnap, fastRtt);
                ctrlFastMoveMs = ctrlFastCheckMs;
                ctrlSlowSinceMs = 0;
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
        }
        // §CTRL-HOST-GONE（2026-12-06）：host 在 PONG 說它那端的控制連線已經不在（peer 已清掉、或 ping 逾時被連線撐著），
        // 任一條連線連續 1 秒都這麼說（只算往返 < 1 s 的 PONG：出口阻塞還沒解除時不動）＝馬上重連，host 的 §CTRL-TAKEOVER
        // 或一般的 connect data 比對讓新連線接上。不看 ENet 自己的 RTT／ACK：那兩個會被 host 出口佇列裡遲到的舊封包刷新
        //（2.0.446 實測 §CTRL-LAG-ACK 從沒觸發、重連花 19～23 秒）。每 250 ms 看一次，兩次之間至少 5 秒。舊 host 不帶旗標，永遠不成立
        if (err == 0 && !disconnectPending && !ConnectionInterrupted && vrmlLinkCount() > 0 &&
                PltGetMillis() - ctrlGoneCheckMs >= 250) {
            const bool mlSession = (VrFlags & VIPLE_VR_SF_ENABLED) != 0 || StreamConfig.flatMultilink != 0;
            const int goneMs = vrmlCtrlGoneMs();
            ctrlGoneCheckMs = PltGetMillis();
            if (sgCtrlHostGone(mlSession, goneMs, ctrlGoneCheckMs, ctrlGoneLastMs)) {
                Limelog("[VIPLE-CTRL-GONE] host says the control connection is gone on its side (for %d ms; ENet RTT %u ms) - "
                        "reconnecting the control connection now\n",
                        goneMs, enetRttValid ? (unsigned int)enetRttSnap : 0u);
                ctrlGoneLastMs = ctrlGoneCheckMs;
                ctrlStaleLastMs = ctrlGoneCheckMs;  // 下面兩條規則不要緊接著再重連一次
                ctrlLagSinceMs = 0;
                vrmlCtrlGoneReset();
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
        }
        // §CTRL-STALE-ENET（2026-12-06）：多連線場次、沒有 QUIC，每一條連線 12 秒以上沒有 PONG，ENet 的 RTT 又膨脹到 5 秒以上
        // ＝ENet 只是被 host 出口佇列裡遲到的舊 ACK 撐著（每個 ACK 都讓 10 秒逾時重新起算）。主動走重連：host 還在就接回來，
        // 不在的話重連迴圈依存活判斷結束場次（§CTRL-LINKS-STALE 讓遲到的舊影像封包不再算活著）。每秒看一次，兩次之間至少隔 15 秒
        if (err == 0 && !disconnectPending && !ConnectionInterrupted && vrmlLinkCount() > 0 &&
                PltGetMillis() - ctrlStaleCheckMs >= 1000) {
            const bool mlSession = (VrFlags & VIPLE_VR_SF_ENABLED) != 0 || StreamConfig.flatMultilink != 0;
            const int pongQuietMs = vrmlLinksQuietMs();
            ctrlStaleCheckMs = PltGetMillis();
            if ((ctrlStaleLastMs == 0 || ctrlStaleCheckMs - ctrlStaleLastMs >= 15000) &&
                    sgCtrlEnetStale(mlSession, quicIsConnected(), pongQuietMs, enetRttValid != 0, enetRttSnap)) {
                Limelog("[VIPLE-CTRL-STALE] control connection looks stale: no link has answered for %d ms and the ENet RTT is %u ms "
                        "(late ACKs only) - reconnecting the control connection now\n",
                        pongQuietMs, (unsigned int)enetRttSnap);
                ctrlStaleLastMs = ctrlStaleCheckMs;
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
            // §CTRL-LAG-ENET：連線都有回應、ENet RTT 卻一直膨脹（§CTRL-LAG-ACK：或一直收不到 ACK）＝host 已經丟掉這條控制連線，
            // 主動重連讓它接手
            if (sgCtrlEnetLagging(mlSession, quicIsConnected(), pongQuietMs, enetRttValid != 0, enetRttSnap, enetAckQuietMs)) {
                if (ctrlLagSinceMs == 0) {
                    ctrlLagSinceMs = ctrlStaleCheckMs;
                }
                else if (ctrlStaleCheckMs - ctrlLagSinceMs >= SG_CTRL_LAG_HOLD_MS &&
                         (ctrlStaleLastMs == 0 || ctrlStaleCheckMs - ctrlStaleLastMs >= 15000)) {
                    Limelog("[VIPLE-CTRL-STALE] control connection lagging: links answer (quiet %d ms) but the ENet RTT is %u ms "
                            "(last ACK %d ms ago) for %llu ms - the host has likely dropped it; reconnecting the control connection now\n",
                            pongQuietMs, (unsigned int)enetRttSnap, enetAckQuietMs,
                            (unsigned long long)(ctrlStaleCheckMs - ctrlLagSinceMs));
                    ctrlStaleLastMs = ctrlStaleCheckMs;
                    ctrlLagSinceMs = 0;
                    enetReconnectPending = 1;
                    goto enet_reconnect_wait;
                }
            }
            else {
                ctrlLagSinceMs = 0;
            }
        }
        if (healthLogNow) {
            if (healthState == ENET_PEER_STATE_CONNECTED) {
                Limelog("[VIPLE-MPQUIC] §M01-C ENet healthy rtt=%u var=%u inTransit=%u "
                        "(%llu ms after reconnect)\n",
                        healthRtt, healthRttVar, healthInTransit,
                        (unsigned long long)(PltGetMillis() - enetHealthReconnectedAtMs));
            }
            else {
                Limelog("[VIPLE-MPQUIC] §M01-C ENet NOT healthy %llu ms after reconnect "
                        "(peer state=%d rtt=%u inTransit=%u)\n",
                        (unsigned long long)(PltGetMillis() - enetHealthReconnectedAtMs),
                        healthState, healthRtt, healthInTransit);
            }
        }
#endif

        if (err == 0) {
            // Handle a pending disconnect after unsuccessfully polling
            // for new events to handle.
            if (disconnectPending) {
                PltLockMutex(&enetMutex);
                // Wait 100 ms for pending receives after a disconnect and
                // 1 second for the pending disconnect to be processed after
                // removing the intercept callback.
                err = serviceEnetHost(client, &event, client->intercept ? 100 : 1000);
                if (err == 0) {
                    if (client->intercept) {
                        // Now that no pending receive events remain, we can
                        // remove our intercept hook and allow the server's
                        // disconnect to be processed as expected. We will wait
                        // 1 second for this disconnect to be processed before
                        // we tear down the connection anyway.
                        client->intercept = NULL;
                        PltUnlockMutex(&enetMutex);
                        continue;
                    }
                    else {
                        // The 1 second timeout has expired with no disconnect event
                        // retransmission after the first notification. We can only
                        // assume the server died tragically, so go ahead and tear down.
                        PltUnlockMutex(&enetMutex);
                        Limelog("Disconnect event timeout expired\n");
#ifdef VIPLE_MPQUIC
                        // §Q-REMOTE Fix R.3：failover 或 QUIC 健康都壓制；§VR-LINK-GRACE：多連線活著也壓制
                        if (controlGraceAvailable()) {
                            Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: ENet timeout while "
                                    "%s — suppressing connectionTerminated\n", controlGraceReason());
                            enetReconnectPending = 1;
                            goto enet_reconnect_wait;
                        }
#endif
#ifdef VIPLE_MPQUIC
                        noteStartupControlFailure();
#endif
                        ListenerCallbacks.connectionTerminated(ML_ERROR_CONTROL_STREAM_DISCONNECT);
                        return;
                    }
                }
                else {
                    PltUnlockMutex(&enetMutex);
                }
            }
            else {
                // No events ready - wait for readability or a local RTO timer to expire
                enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE;
                enet_socket_wait(client->socket, &condition, waitTimeMs);
                continue;
            }
        }

        if (err < 0) {
            // The error from serviceEnetHost() should be propagated via LastSocketError()
            LC_ASSERT(err == -1);

            err = LastSocketFail();
            // §LOG-TEARDOWN 2026-08-07：使用者主動退出時 input/audio 收線會先
            // 弄斷 ENet 等待（Windows 必現 err=10004 WSAEINTR），每次正常退出
            // 都印「connection failed」誤導事後 log 分析。teardown（連線層級
            // ConnectionInterrupted，LiStopConnection 一開始就設起）改印中性
            // 訊息；真錯誤（非 interrupted）維持原樣。
            if (ConnectionInterrupted) {
                Limelog("Control stream stopped (connection teardown)\n");
            }
            else {
                Limelog("Control stream connection failed: %d\n", err);
            }
#ifdef VIPLE_MPQUIC
            // §Q-ENET-GRACE 2026-05-27: ENet socket 綁在 primary interface
            // IP，failover 時 underlying interface 消失，socket 不能遷移所以
            // send/recv 直接失敗（typical WSAEWOULDBLOCK 10035）。
            // 不可彈 "Connection terminated" dialog——QUIC failover 已把
            // video/audio 轉到備援路徑，使用者只損失控制輸入。
            // §Q-REMOTE Fix R.3：failover 或 QUIC 健康都壓制
            // §FRZ-TEARDOWN 2026-07-06：使用者主動退出時 input/audio 收線
            // 會先弄斷 ENet 等待（err=10004，早於 controlReceiveThread 被
            // interrupt），原本誤入 grace/reconnect 流程（印「等介面恢復
            // 120s」的誤導 log）。用連線層級的 ConnectionInterrupted 判斷
            // ——它在 LiStopConnection 一開始就設起（Connection.c），
            // teardown 走原始收尾（connectionTerminated 此時本就 no-op）。
            if (controlGraceAvailable() &&  // §VR-LINK-GRACE：多連線活著也壓制
                !ConnectionInterrupted &&
                !PltIsThreadInterrupted(&controlReceiveThread)) {
                Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: control stream "
                        "connection failed (%d) while %s — "
                        "suppressing connectionTerminated\n", err, controlGraceReason());
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
#endif
#ifdef VIPLE_MPQUIC
            noteStartupControlFailure();
#endif
            ListenerCallbacks.connectionTerminated(err);
            return;
        }

        if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            PNVCTL_ENET_PACKET_HEADER_V1 ctlHdr;
            int packetLength;

            if (event.packet->dataLength < sizeof(*ctlHdr)) {
                Limelog("Discarding runt control packet: %d < %d\n", event.packet->dataLength, (int)sizeof(*ctlHdr));
                enet_packet_destroy(event.packet);
                continue;
            }

            ctlHdr = (PNVCTL_ENET_PACKET_HEADER_V1)event.packet->data;
            ctlHdr->type = LE16(ctlHdr->type);

            if (encryptedControlStream) {
                // V2 headers can be interpreted as V1 headers for the purpose of examining type,
                // so this check is safe.
                if (ctlHdr->type == 0x0001) {
                    PNVCTL_ENCRYPTED_PACKET_HEADER encHdr;

                    if (event.packet->dataLength < sizeof(NVCTL_ENCRYPTED_PACKET_HEADER)) {
                        Limelog("Discarding runt encrypted control packet: %d < %d\n", event.packet->dataLength, (int)sizeof(NVCTL_ENCRYPTED_PACKET_HEADER));
                        enet_packet_destroy(event.packet);
                        continue;
                    }

                    // encryptedHeaderType is already byteswapped by aliasing through ctlHdr above
                    encHdr = (PNVCTL_ENCRYPTED_PACKET_HEADER)event.packet->data;
                    encHdr->length = LE16(encHdr->length);
                    encHdr->seq = LE32(encHdr->seq);

                    // §REVIEW-1214 U007#3'：同一段密文原樣重放（換新的 ENet 序號）GCM 照樣會過，所以記下解密成功過的 seq，
                    // 看過的或比視窗還舊的丟掉。只對 Sunshine 的 V2 加密做（seq 整場遞增、不歸零）；GFE 的舊式加密不保證。
                    const bool replayGuard = (EncryptionFeaturesEnabled & SS_ENC_CONTROL_V2) != 0;
                    if (replayGuard && !ctlReplayCheck(&controlReplayWindow, encHdr->seq)) {
                        controlReplayDrops++;
                        uint64_t nowMs = PltGetMillis();
                        if (controlReplayLogMs == 0 || nowMs - controlReplayLogMs >= 1000) {
                            controlReplayLogMs = nowMs;
                            Limelog("[VIPLE-CTRL] dropped replayed or stale control packet (seq=%u, newest=%u, drops=%u)\n",
                                    encHdr->seq, controlReplayWindow.top, controlReplayDrops);
                        }
                        enet_packet_destroy(event.packet);
                        continue;
                    }

                    ctlHdr = NULL;
                    packetLength = (int)event.packet->dataLength;
                    if (!decryptControlMessageToV1(encHdr, packetLength, &ctlHdr, &packetLength)) {
                        Limelog("Failed to decrypt control packet of size %d\n", event.packet->dataLength);
                        enet_packet_destroy(event.packet);
                        continue;
                    }
                    if (replayGuard) {
                        ctlReplayMark(&controlReplayWindow, encHdr->seq);  // 解密（GCM 驗證）成功之後才記
                    }

                    // We need to byteswap the unsealed header too
                    ctlHdr->type = LE16(ctlHdr->type);
                }
                else {
                    LC_ASSERT_VT(false);
                    Limelog("Discarding unencrypted packet on encrypted control stream: %04x\n", ctlHdr->type);
                    enet_packet_destroy(event.packet);
                    continue;
                }
            }
            else {
                // Take ownership of the packet data directly for the non-encrypted case
                packetLength = (int)event.packet->dataLength;
                event.packet->data = NULL;
            }

            // We're done with the packet struct
            enet_packet_destroy(event.packet);

            // All below codepaths must free ctlHdr!!!

            // Process HDR data immediately to update global HDR enabled state and HDR metadata.
            // The actual client callback will be invoked in the async callback thread.
            if (ctlHdr->type == packetTypes[IDX_HDR_INFO]) {
                BYTE_BUFFER bb;
                uint8_t enableByte = 0;
                bool hdrOk;

                BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);

                // §REVIEW-1118B：先解析進區域變數，全部成功才一次發布。截斷的封包整包丟掉，
                // 既有 HDR 狀態不變（BbGet 失敗會把輸出清成 0，就地寫會把模式關掉或寫成半包）。
                // 不加鎖：LiGetHdrMetadata 可能在控制串流初始化之前或銷毀之後被呼叫，
                // 這個檔案的 mutex 活不過那段時間。發布是整份結構賦值。
                // §REVIEW-1215 R078／R089：不修——整份結構賦值不是不可分割的，解碼執行緒（每幀讀一次）可能在 HDR 資訊
                // 更新的那一幀讀到新舊欄位混合的 metadata。每個欄位是獨立的 16 位元值，不會出現半個值；下一幀就是完整的
                // 新值，setHdrMode callback 也排在發布之後才讀。改成 seqlock 要在每幀的讀取上加重試，只換掉那一幀的差異。
                hdrOk = BbGet8(&bb, &enableByte);
                if (hdrOk && IS_SUNSHINE()) {
                    SS_HDR_METADATA parsed;

                    memset(&parsed, 0, sizeof(parsed));
                    for (int i = 0; i < 3; i++) {
                        if (!BbGet16(&bb, &parsed.displayPrimaries[i].x) ||
                                !BbGet16(&bb, &parsed.displayPrimaries[i].y)) {
                            hdrOk = false;
                            break;
                        }
                    }
                    if (hdrOk &&
                            (!BbGet16(&bb, &parsed.whitePoint.x) ||
                             !BbGet16(&bb, &parsed.whitePoint.y) ||
                             !BbGet16(&bb, &parsed.maxDisplayLuminance) ||
                             !BbGet16(&bb, &parsed.minDisplayLuminance) ||
                             !BbGet16(&bb, &parsed.maxContentLightLevel) ||
                             !BbGet16(&bb, &parsed.maxFrameAverageLightLevel) ||
                             !BbGet16(&bb, &parsed.maxFullFrameLuminance))) {
                        hdrOk = false;
                    }
                    if (hdrOk) {
                        hdrMetadata = parsed;
                        hdrEnabled = (enableByte != 0);
                    }
                }
                else if (hdrOk) {
                    hdrEnabled = (enableByte != 0);
                }

                if (!hdrOk) {
                    static int hdrTruncLogCount;
                    if (hdrTruncLogCount < 3) {
                        hdrTruncLogCount++;
                        Limelog("[VIPLE-CTRL] discarding truncated HDR info (existing HDR state unchanged)\n");
                    }
                    // §REVIEW-1119：狀態沒改，下面仍會排 setHdrMode，app 會以為模式又變了一次。這包直接丟掉。
                    free(ctlHdr);
                    continue;
                }
            }

            // §AUD-MON：只記下狀態，app 自己輪詢（LiGetServerAudioStatus），不必經 async callback。
            if (IS_SUNSHINE() && ctlHdr->type == VIPLE_AUDIO_STATUS_PTYPE && packetLength >= (int)sizeof(*ctlHdr) + 2) {
                const uint8_t* p = (const uint8_t*)(ctlHdr + 1);
                // p[0]＝版本（目前 1），p[1]＝狀態
                serverAudioStatus = p[1];
                VIPLE_RELEASE_FENCE();  // §REVIEW-1120：狀態先可見，才把 seq 加一（讀端先讀 seq）
                serverAudioStatusSeq++;
                Limelog("[VIPLE-AUD-MON] server audio status %u (v%u)\n", (unsigned)p[1], (unsigned)p[0]);
            }

            // §LOGFIX-1215 LD-038／LD-007：音訊心跳。server 每 2 秒送主機端各階段的累計數，這裡跟自己收到的
            // QUIC 音訊 datagram 數比對後分類（AudioHeartbeat.h）。Windows 主機沒聲音時本來就不送音訊，
            // 所以要靠這個才分得出「主機靜音」和「音訊掉了」。只記錄與印 log，不影響串流。
            // 分類改變時印一行，之後每 60 秒重印一次（不洗版）。
            if (IS_SUNSHINE() && ctlHdr->type == VIPLE_AUDIO_HEARTBEAT_PTYPE) {
                AUDIO_HB_REPORT hbReport;
                if (audioHbParse((const uint8_t*)(ctlHdr + 1), packetLength - (int)sizeof(*ctlHdr), &hbReport)) {
                    uint64_t hbClientRecv = 0;
                    int hbClientRecvValid = 0;
                    int hbCls;
                    uint64_t hbNowMs;
#ifdef VIPLE_MPQUIC
                    if ((hbReport.flags & AUDIO_HB_FLAG_QUIC) && quicIsConnected()) {
                        hbClientRecv = quicGetAudioDgramsReceived();
                        hbClientRecvValid = 1;
                    }
#endif
                    // §AUDIO-HB-UDP：不走 QUIC 時拿接收執行緒讀到的封包數來比
                    if (!(hbReport.flags & AUDIO_HB_FLAG_QUIC)) {
                        hbClientRecv = getAudioPacketsReceived();
                        hbClientRecvValid = 1;
                    }
                    hbCls = audioHbUpdate(&audioHbState, &hbReport, hbClientRecv, hbClientRecvValid);
                    audioHbClass = hbCls;
                    hbNowMs = PltGetMillis();
                    if (hbCls != AUDIO_HB_CLASS_NONE &&
                        (hbCls != audioHbLoggedClass || hbNowMs - audioHbLastLogMs >= AUDIO_HB_RELOG_MS)) {
                        const AUDIO_HB_DELTA* hbD = &audioHbState.lastDelta;
                        audioHbLoggedClass = hbCls;
                        audioHbLastLogMs = hbNowMs;
                        Limelog("[VIPLE-AUDIO-HB] class=%s (host: capture=%u tickAgeMs=%u flags=0x%02x rtpSeq=%u; since last: encoded=%u toQuic=%u quicRefused=%u udp=%u dropped=%u quicLeft=%u clientRecv=%llu%s)\n",
                                audioHbClassName(hbCls),
                                (unsigned)hbReport.captureState, (unsigned)hbReport.tickAgeMs,
                                (unsigned)hbReport.flags, (unsigned)hbReport.lastRtpSeq,
                                (unsigned)hbD->encoded, (unsigned)hbD->toQuic, (unsigned)hbD->quicRefused,
                                (unsigned)hbD->udp, (unsigned)hbD->dropped, (unsigned)hbD->quicLeft,
                                (unsigned long long)hbD->clientRecv,
                                hbClientRecvValid ? "" : " n/a");
                    }
                }
            }

            // §SRV-LIMIT：p[0]＝版本、p[1]＝判定、p[2]＝旗標（bit0 事件驅動）、p[3] 保留，之後四個 u16（little-endian）：
            // 目標 fps、新畫面 fps×10、送出 fps×10、convert＋encode p95 毫秒×10。記 log，並留最新一則給 app 判斷低收的原因
            if (IS_SUNSHINE() && ctlHdr->type == VIPLE_CAPTURE_STATUS_PTYPE && packetLength >= (int)sizeof(*ctlHdr) + 12) {
                static const char* const capVerdictNames[] = { "unknown", "ok", "ok_dup", "content_slow", "encode_slow", "host_stall" };
                const uint8_t* p = (const uint8_t*)(ctlHdr + 1);
                const uint32_t capNewX10 = (uint32_t)p[6] | ((uint32_t)p[7] << 8);
                const uint32_t capSentX10 = (uint32_t)p[8] | ((uint32_t)p[9] << 8);
                serverCaptureAtMs = (uint32_t)PltGetMillis();
                VIPLE_RELEASE_FENCE();  // 讀的那一邊看到新的內容時，時間不會是舊的
                serverCapturePacked = (uint32_t)(p[1] <= LI_CAPTURE_VERDICT_HOST_STALL ? p[1] : LI_CAPTURE_VERDICT_UNKNOWN) |
                                      ((capNewX10 < 0x3FFF ? capNewX10 : 0x3FFF) << 4) |
                                      ((capSentX10 < 0x3FFF ? capSentX10 : 0x3FFF) << 18);
                const bool capChanged = (int)p[1] != serverCaptureVerdictLogged;
                // 判定不變時：非正常（content_slow 以上）每 6 則重印一次；ok／ok_dup 不重印
                const bool capRepeat = !capChanged && p[1] >= 3 && ++serverCaptureRepeatCount >= 6;
                if (capChanged || capRepeat) {
                    serverCaptureRepeatCount = 0;
                    const unsigned target = (unsigned)p[4] | ((unsigned)p[5] << 8);
                    const unsigned newX10 = (unsigned)p[6] | ((unsigned)p[7] << 8);
                    const unsigned sentX10 = (unsigned)p[8] | ((unsigned)p[9] << 8);
                    const unsigned busyX10 = (unsigned)p[10] | ((unsigned)p[11] << 8);
                    serverCaptureVerdictLogged = p[1];
                    Limelog("[VIPLE-SRV-CAP] verdict=%s newFps=%u.%u sentFps=%u.%u target=%u busyP95Ms=%u.%u eventDriven=%u\n",
                            p[1] < sizeof(capVerdictNames) / sizeof(capVerdictNames[0]) ? capVerdictNames[p[1]] : "unknown",
                            newX10 / 10, newX10 % 10, sentX10 / 10, sentX10 % 10, target, busyX10 / 10, busyX10 % 10,
                            (unsigned)(p[2] & 1));
                }
            }

            // §BROWSER-CURSOR：p[0]＝版本（目前 1），p[1]＝狀態。只記下最新一則，app 自己輪詢（LiGetServerCursorState）
            if (IS_SUNSHINE() && ctlHdr->type == VIPLE_CURSOR_STATE_PTYPE && packetLength >= (int)sizeof(*ctlHdr) + 2) {
                const uint8_t* p = (const uint8_t*)(ctlHdr + 1);
                serverCursorState = p[1] <= LI_CURSOR_STATE_HIDDEN ? p[1] : LI_CURSOR_STATE_UNKNOWN;
            }

            // §HOTSPOT-ADAPT：HOTSPOT_STATUS 由 common-c 自己認（VR 與平面場次都認），只記下最新一則，
            // app 自己輪詢（LiGetVrHotspotStatus）。VR 場次整則訊息之後仍照常轉給 app
            if (IS_SUNSHINE() && ctlHdr->type == (unsigned short)VIPLE_VR_PTYPE_S2C) {
                const uint8_t* hsTlv = (const uint8_t*)(ctlHdr + 1);
                int hsLen = packetLength - (int)sizeof(*ctlHdr);
                int hsOff = 0;
                while (hsLen <= VIPLE_VR_MAX_CTRL_PAYLOAD && hsOff + 2 <= hsLen) {
                    uint8_t hsType = hsTlv[hsOff];
                    uint8_t hsBody = hsTlv[hsOff + 1];
                    if (hsOff + 2 + hsBody > hsLen) {
                        break;
                    }
                    if (hsType == VIPLE_VR_S2C_HOTSPOT_STATUS && hsBody >= sizeof(VIPLE_VR_TLV_HOTSPOT_STATUS)) {
                        uint32_t words[3];
                        memcpy(words, &hsTlv[hsOff + 2], sizeof(words));
                        // §REVIEW-1120：seqlock 要有屏障，arm64（Frame）的 store-store 可以重排。
                        // Windows 的 MemoryBarrier 是 full fence；其他平台的 release fence 在 arm64 編成 dmb ish，
                        // 第一道同時擋住「奇數 seq」與後面三個字的順序。
                        hotspotStatusSeq++;  // 奇數：寫入中
                        VIPLE_RELEASE_FENCE();
                        hotspotStatusWords[0] = words[0];
                        hotspotStatusWords[1] = words[1];
                        hotspotStatusWords[2] = words[2];
                        VIPLE_RELEASE_FENCE();  // 三個字寫完才把 seq 變回偶數
                        hotspotStatusSeq++;
                    }
                    hsOff += 2 + hsBody;
                }
            }

            // §VR：REFRESH_START 由控制接收執行緒直接交給恢復狀態機
            if ((VrFlags & VIPLE_VR_SF_ENABLED) && ctlHdr->type == (unsigned short)VIPLE_VR_PTYPE_S2C) {
                vrHandleS2CInline((const uint8_t*)(ctlHdr + 1), packetLength - (int)sizeof(*ctlHdr));
            }
            // §FLAT-ML：平面多連線的 0x5508 只交給多連線（LINK_READY、LINK_ADDRS），不進 VR 的處理、不轉給 app
            else if (StreamConfig.flatMultilink && ctlHdr->type == (unsigned short)VIPLE_VR_PTYPE_S2C) {
                int flatLen = packetLength - (int)sizeof(*ctlHdr);
                if (flatLen > 0 && flatLen <= VIPLE_VR_MAX_CTRL_PAYLOAD) {
                    vrmlOnS2C((const unsigned char*)(ctlHdr + 1), flatLen);
                }
            }

            // §CLIENT-CURSOR：游標狀態與形狀（0x5516）解析好直接交給回呼（在這條接收執行緒上，
            // 回呼約定只能很快複製與轉送，不可碰慢的東西，所以不經 async 佇列：形狀一段
            // 1024 B、一張最多 64 段，佇列上限 30 裝不下，丟了形狀就永遠湊不齊）。
            // 沒協商到或長度不對直接丟棄，影像裡的游標照畫，行為跟以前一樣。
            if (StreamConfig.clientCursor != 0 && ListenerCallbacks.clientCursor != NULL &&
                    ctlHdr->type == (unsigned short)VIPLE_CC_S2C_PTYPE) {
                const uint8_t* ccPayload = (const uint8_t*)(ctlHdr + 1);
                const int ccLen = packetLength - (int)sizeof(*ctlHdr);
                bool ccBad = ccLen < 2;
                if (!ccBad && ccPayload[1] == VIPLE_CC_KIND_STATE) {
                    VipleCcState ccState;
                    if (vipleCcParseState(ccPayload, ccLen, &ccState)) {
                        ListenerCallbacks.clientCursor(&ccState, NULL);
                    }
                    else {
                        ccBad = true;
                    }
                }
                else if (!ccBad && ccPayload[1] == VIPLE_CC_KIND_SHAPE) {
                    VipleCcShapeChunk ccChunk;
                    if (vipleCcParseShape(ccPayload, ccLen, &ccChunk)) {
                        ListenerCallbacks.clientCursor(NULL, &ccChunk);
                    }
                    else {
                        ccBad = true;
                    }
                }
                else {
                    ccBad = true;
                }
                if (ccBad) {
                    static uint64_t ccBadLogMs;
                    const uint64_t ccBadNowMs = PltGetMillis();
                    if (ccBadLogMs == 0 || ccBadNowMs - ccBadLogMs >= 1000) {
                        ccBadLogMs = ccBadNowMs;
                        Limelog("[VIPLE-CLIENT-CURSOR] dropping a cursor message with bad length %d\n", ccLen);
                    }
                }
            }

            // Process client callbacks in a separate thread
            if (needsAsyncCallback(ctlHdr->type)) {
                queueAsyncCallback(ctlHdr, packetLength);
            }
            else if (ctlHdr->type == packetTypes[IDX_TERMINATION]) {
                BYTE_BUFFER bb;


                uint32_t terminationErrorCode;

                if (packetLength >= 6) {
                    // This is the extended termination message which contains a full HRESULT
                    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_BIG);
                    if (!BbGet32(&bb, &terminationErrorCode)) {
                        // §REVIEW-1118：payload 不足 4 bytes 時 BbGet32 把錯誤碼清成 0（正常結束）。讀不到就當成提早結束。
                        terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                    }

                    Limelog("Server notified termination reason: 0x%08x\n", terminationErrorCode);

                    // Normalize the termination error codes for specific values we recognize
                    switch (terminationErrorCode) {
                    case 0x800e9403: // NVST_DISCONN_SERVER_VIDEO_ENCODER_CONVERT_INPUT_FRAME_FAILED
                        terminationErrorCode = ML_ERROR_FRAME_CONVERSION;
                        break;
                    case 0x800e9302: // NVST_DISCONN_SERVER_VFP_PROTECTED_CONTENT
                        terminationErrorCode = ML_ERROR_PROTECTED_CONTENT;
                        break;
                    case 0x80030023: // NVST_DISCONN_SERVER_TERMINATED_CLOSED
                        if (lastSeenFrame != 0) {
                            // Pass error code 0 to notify the client that this was not an error
                            terminationErrorCode = ML_ERROR_GRACEFUL_TERMINATION;
                        }
                        else {
                            // We never saw a frame, so this is probably an error that caused
                            // NvStreamer to terminate prior to sending any frames.
                            terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                        }
                        break;
                    default:
                        break;
                    }
                }
                else {
                    uint16_t terminationReason;

                    // This is the short termination message
                    BbInitializeWrappedBuffer(&bb, (char*)ctlHdr, sizeof(*ctlHdr), packetLength - sizeof(*ctlHdr), BYTE_ORDER_LITTLE);
                    // §REVIEW-1118：讀不到原因時 BbGet16 會把值清成 0，而 0 就是 ML_ERROR_GRACEFUL_TERMINATION，截斷封包會被當成正常結束。
                    if (!BbGet16(&bb, &terminationReason)) {
                        terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                    }
                    else {
                    Limelog("Server notified termination reason: 0x%04x\n", terminationReason);

                    // SERVER_TERMINATED_INTENDED
                    if (terminationReason == 0x0100) {
                        if (lastSeenFrame != 0) {
                            // Pass error code 0 to notify the client that this was not an error
                            terminationErrorCode = ML_ERROR_GRACEFUL_TERMINATION;
                        }
                        else {
                            // We never saw a frame, so this is probably an error that caused
                            // NvStreamer to terminate prior to sending any frames.
                            terminationErrorCode = ML_ERROR_UNEXPECTED_EARLY_TERMINATION;
                        }
                    }
                    else {
                        // Otherwise pass the reason unmodified
                        terminationErrorCode = terminationReason;
                    }
                    }
                }

#ifdef VIPLE_MPQUIC
                // §REVIEW-1118B：先記失敗再拿鎖。startControlStream 可能正持著 enetMutex 在送 START，
                // 它放鎖後會看到這個旗標並回失敗。
                noteStartupControlFailure();
#endif
                // We used to wait for a ENET_EVENT_TYPE_DISCONNECT event, but since
                // GFE 3.20.3.63 we don't get one for 10 seconds after we first get
                // this termination message. The termination message should be reliable
                // enough to end the stream now, rather than waiting for an explicit
                // disconnect. The server will also not acknowledge our disconnect
                // message once it sends this message, so we mark the peer as fully
                // disconnected now to avoid delays waiting for an ack that will
                // never arrive.
                PltLockMutex(&enetMutex);
#ifdef VIPLE_MPQUIC
                enetRttValid = 0; // §M01-C：peer 即將斷線，RTT 快照作廢
                enetAckQuietSnap = -1;
#endif
                enet_peer_disconnect_now(peer, 0);
                PltUnlockMutex(&enetMutex);
                ListenerCallbacks.connectionTerminated((int)terminationErrorCode);
                free(ctlHdr);
                return;
            }

            free(ctlHdr);
        }
        else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
#ifdef VIPLE_MPQUIC
            // §Q-ENET-GRACE: 當 QUIC failover 正在進行中，ENet 斷線不立即
            // 終止串流。QUIC 已將 video/audio 切到備援路徑，串流仍然活著。
            // 控制輸入（滑鼠 / 鍵盤）暫時中斷，直到用戶重新串流。
            // §Q-REMOTE Fix R.3：failover 或 QUIC 健康都壓制；§VR-LINK-GRACE：多連線活著也壓制
            if (controlGraceAvailable()) {
                Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: ENet disconnected while "
                        "%s — suppressing connectionTerminated. "
                        "Stream continues (ENet reconnect pending)\n", controlGraceReason());
                enetReconnectPending = 1;
                goto enet_reconnect_wait;
            }
#endif
            Limelog("Control stream received unexpected disconnect event\n");
#ifdef VIPLE_MPQUIC
            noteStartupControlFailure();
#endif
            ListenerCallbacks.connectionTerminated(ML_ERROR_CONTROL_STREAM_DISCONNECT);
            return;
        }
    }

#ifdef VIPLE_MPQUIC
enet_reconnect_wait:
    // §Q-ENET-RECONNECT v1.5.182：ENet 斷線後自動重建 ENet 連線。加密
    // sequence number 不重置，重連後 AES-GCM IV 從斷點繼續遞增。
    //
    // §M01-C（v1.5.276）重寫等待條件與重試策略：
    //  - 舊版（v1.5.185 Fix H）等「OS 有 LC_NETIF_TYPE_ETHERNET 介面 UP」，再綁
    //    session 起點的 LocalAddr 重連。這是當初只在有線為主的桌機上測過的
    //    替代條件：Wi-Fi-only 裝置（Pixel 5 的 lcEnumNetInterfaces 是 session
    //    起點的 JNI 快照、只有 wlan0）條件永遠不成立，120 s 後放棄；桌機有線
    //    不回來、或 DHCP 換了 IP，bind 舊 LocalAddr 也永遠失敗。
    //  - 新版每秒問 OS「此刻有沒有路由到 host、會從哪個本機位址出去」
    //    （enetReconnectProbeRoute），有路由就綁那個位址重連。
    //  - 不再 120 s 放棄：QUIC 活著期間輸入走 flow 0x04 datagram（不可靠，
    //    server→client 控制訊息全斷），ENet 能回來就一直試（退避 1→10 s）。
    //    QUIC 死了（連續 ≥2 s !quicIsConnected()）就明確終止 session——串流
    //    開始後 VideoStream 沒有「影像停了」的 watchdog，不能靠它收尾，否則
    //    會留下畫面凍結、沒有對話框的殭屍 session。
    //  - CONNECT 之後在未發布狀態下多聽一段 probation，擋掉 host 還掛著
    //    stale peer 時的「連上又被踢」抖動。
    //  - 已知限制：沒有 re-home——ENet 經 Wi-Fi
    //    重連後，有線回來也留在 Wi-Fi，直到下次失效；server 重連時不補送任何
    //    東西（斷線期間切過 HDR，client 的 HDR 狀態會是舊的）；偵測窗口（10 s）
    //    送進 zombie peer 的 reliable 輸入（含 key-up）會遺失。
    // §INPUT-RECONNECT-RELEASE（SV-R078）：上面最後一項由 host 處理——接手重連的控制連線時，放開這一場經舊連線按著的
    // 鍵、滑鼠鍵與手把（Sunshine/src/held_inputs.h），斷線期間經 QUIC 按下的留著。重連完成後由 client 依 §INPUT-RESEND-HELD
    // 補送目前仍按著的輸入（見下方 inputResendHeld）。
    if (enetReconnectPending) {
        enetReconnecting = 1; // §Q-REMOTE Fix R.3：覆蓋整段重連期
        // 注意：這裡 *** 不 *** 立即把 enetReconnectPending 清零。
        // 保持 = 1 讓 lossStatsThread 偵測到並退出（Fix F）。
        // 清零在 500ms 等待後、銷毀 peer/client 前才做。

        Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: waiting for a route to host "
                "(§M01-C: any interface; input continues via QUIC datagram meanwhile)\n");

        // §Q-ENET-RECONNECT v1.5.183 Fix G: 給 lossStatsThread 時間
        // 偵測 enetReconnectPending 並退出（每 100ms 醒一次，500ms 足夠）。
        // 之後才安全銷毀 peer/client。Fix E 的 null guard 是額外防線。
        PltSleepMs(500);

        enetReconnectPending = 0;

        // 銷毀舊 ENet 資源（lossStatsThread 已退出，安全）
        PltLockMutex(&enetMutex);
        enetRttValid = 0; // §M01-C：舊 peer 即將銷毀，RTT 快照作廢
        enetAckQuietSnap = -1;
        if (peer) { enet_peer_reset(peer); peer = NULL; }
        if (client) { enet_host_destroy(client); client = NULL; }
        PltUnlockMutex(&enetMutex);

        // 上一次重連排定的健康檢查 log 屬於已銷毀的 peer，取消
        enetHealthLogAtMs = 0;

        uint64_t waitStartMs = PltGetMillis();
        // §CTRL-FLAT-GRACE（2026-12-13）：單一路徑的 2D 場次沒有 QUIC、沒有多連線，原本一斷線就直接結束整場。
        // 改成在 SG_FLAT_CTRL_GRACE_MS 內重試（host 出口阻塞解除就用同一組 connect data 接回來）；
        // 真的斷線就在期限到時照原本的 ML_ERROR_CONTROL_STREAM_DISCONNECT 結束。
        const bool flatGrace = flatCtrlGraceAvailable();
        if (flatGrace) {
            Limelog("[VIPLE-CTRL-GRACE] single-path control connection is down - retrying for up to %u ms before ending the session\n",
                    (unsigned int)SG_FLAT_CTRL_GRACE_MS);
        }
        uint64_t nextAttemptMs = waitStartMs;
        uint64_t quicDeadSinceMs = 0;
        uint32_t backoffMs = 1000;      // 連線嘗試失敗後指數退避 1→2→4→8→10 s
        int attempts = 0;
        int rejects = 0;
        int consecRejects = 0;
        // session 起點本來就有路由 → 初值 true，第一次探測失敗就會印 lost
        bool routeUp = true;
        bool longWaitLogged = false;
        struct sockaddr_storage lastLocal;
        memset(&lastLocal, 0, sizeof(lastLocal));
        // §VR-LINK-REHOME（2026-10-08）：這一輪重連的目標位址。先試 session 位址（RemoteAddr）；沒有路由、或連著
        // 兩次沒連上，而多連線裡有另一個 host 位址的連線還活著，就改連那個位址（再連著兩次失敗就換回來）。
        // server 以 connect data 認 session，不看來源位址。每一輪重連都從 session 位址開始。
        struct sockaddr_storage reconnTarget;
        bool reconnAlt = false;
        bool ctrlForceLogged = false;  // §CTRL-LINK-LOCAL
        bool fastTried = false;        // §Q-RTT-PICK：這一輪已經改連過最快那條路
        int targetTries = 0;
        memcpy(&reconnTarget, &RemoteAddr, sizeof(reconnTarget));

        int waitRounds = 0;
        while (!stopping && !ConnectionInterrupted &&
               !PltIsThreadInterrupted(&controlReceiveThread)) {
            // §REVIEW-1118B：第一次連線嘗試放在睡眠之前，失敗之後才退避。
            // 多連線還活著時，退避仍是先 100 ms、之後 250 ms（20 圈內），否則 1000 ms。
            // 迴圈上方那段不可中斷的 500 ms（等 lossStats 離開）不動。continue 仍會回到這裡睡，不會空轉。
            if (waitRounds > 0) {
                int sleepRound = waitRounds - 1;
                PltSleepMsInterruptible(&controlReceiveThread,
                                        vrLinksAlive() && sleepRound < 20 ? (sleepRound == 0 ? 100 : 250) : 1000);
            }
            waitRounds++;
            if (stopping || ConnectionInterrupted ||
                PltIsThreadInterrupted(&controlReceiveThread)) {
                break;
            }

            uint64_t nowMs = PltGetMillis();

            // (b) QUIC 存活出口：ENet 已斷、QUIC 也不在 ready（picoquic 一旦
            // 離開 ready 就不會回來；ioDead 也算），2 s debounce 後終止 session。
            // ClInternalConnectionTerminated 本身有去重，與 lossStats 的 ping
            // 失敗終止同時發生也無害。
            // §CTRL-FLAT-GRACE（2026-12-13）：單一路徑的 2D 場次沒有其他傳輸可等，改用固定寬限：
            // 期間照常重連（host 出口阻塞解除就會接回來），滿 SG_FLAT_CTRL_GRACE_MS 才結束。
            if (!altTransportAlive()) {  // §VR-LINK-GRACE：多連線活著也算
                if (!flatGrace) {
                    if (quicDeadSinceMs == 0) {
                        quicDeadSinceMs = nowMs;
                    }
                }
                else {
                    quicDeadSinceMs = 0;  // 單一路徑的寬限自己計時，不用 2 秒的 altTransport 規則
                }
                // §CTRL-FLAT-GRACE：真的斷線時影像也早就停了。ENet 逾時是 10 秒、出口阻塞只有 5～7 秒，
                // 阻塞解除後影像至少已經回來 3 秒；影像年齡超過 SG_FLAT_CTRL_NO_VIDEO_MS 就是真的斷線，不必等滿寬限。
                const uint32_t videoAgeMs = flatGrace ? sgAgeMs(videoStreamLastRxMs(), (uint32_t)nowMs) : UINT32_MAX;
                if (sgCtrlDownTerminate(flatGrace, waitStartMs, quicDeadSinceMs, nowMs, videoAgeMs)) {
                    if (flatGrace) {
                        Limelog("[VIPLE-CTRL-GRACE] single-path control connection did not come back within the grace "
                                "(ENet down %llu ms, video age %u ms) — terminating (attempts=%d rejects=%d)\n",
                                (unsigned long long)(nowMs - waitStartMs), (unsigned int)videoAgeMs, attempts, rejects);
                    }
                    else {
                        // §CTRL-LINKS-STALE：多連線場次也走這裡（原本一律印成 QUIC），附上連線多久沒有 PONG
                        Limelog("[VIPLE-MPQUIC] §M01-C: no other transport alive (QUIC %s, links quiet %d ms) while ENet down "
                                "— terminating (ENet down %llu ms, attempts=%d rejects=%d)\n",
                                quicIsConnected() ? "up" : "down", vrmlLinksQuietMs(),
                                (unsigned long long)(nowMs - waitStartMs), attempts, rejects);
                    }
                    ListenerCallbacks.connectionTerminated(ML_ERROR_CONTROL_STREAM_DISCONNECT);
                    return;
                }
            }
            else {
                quicDeadSinceMs = 0;
            }

            // (c) 長時間等待：只印一次，不放棄
            if (!longWaitLogged && nowMs - waitStartMs >= 120000) {
                longWaitLogged = true;
                Limelog("[VIPLE-MPQUIC] §M01-C: ENet still down after 120 s "
                        "(attempts=%d rejects=%d) — input via QUIC datagram "
                        "(unreliable), still retrying\n", attempts, rejects);
            }

            // (d) 每秒都探路由（不受退避限制），狀態轉換才印 log
            struct sockaddr_storage probeLocal;
            SOCKADDR_LEN probeLocalLen = 0;
            int probeErr = enetReconnectProbeRoute(&reconnTarget, &probeLocal, &probeLocalLen);
            bool haveRoute = (probeErr == 0);
            // §VR-CTRL-ROUTE：session 位址那條連線已經收不到 PONG，也不必等兩次失敗
            // §REVIEW-1119：切到備援位址之後若它沒有路由，targetTries 不會加（下面 !haveRoute 就 continue），
            // 條件又要求 !reconnAlt，於是再也切不回 session 位址。先確認 session 位址有路由才切，兩邊都沒有就不要互切。
            bool sessionRouteBack = false;
            // §Q-RTT-PICK：第一次就連 QUIC 正在用的最快那條路；連著兩次沒連上，下面的規則會換回 session 位址
            if (!fastTried && !reconnAlt) {
                struct sockaddr_storage fastPeer, fastLocal;
                SOCKADDR_LEN fastLocalLen = 0;
                float fastRtt = 0;
                if (enetPickFastPath(&fastPeer, &fastLocal, &fastLocalLen, &fastRtt)) {
                    fastTried = true;
                    if (!enetReconnectSameIp(&fastPeer, &RemoteAddr)) {
                        char toStr[URLSAFESTRING_LEN];
                        addrToUrlSafeString(&fastPeer, toStr, sizeof(toStr));
                        Limelog("[VIPLE-MPQUIC] §Q-RTT-PICK: control reconnect via %s (fastest live path, %.0f ms)\n", toStr, fastRtt);
                        memcpy(&reconnTarget, &fastPeer, sizeof(reconnTarget));
                        memcpy(&probeLocal, &fastLocal, sizeof(probeLocal));
                        probeLocalLen = fastLocalLen;
                        probeErr = 0;
                        haveRoute = true;
                        reconnAlt = true;
                        targetTries = 0;
                    }
                }
            }
            if (reconnAlt && !haveRoute) {
                struct sockaddr_storage backLocal;
                SOCKADDR_LEN backLen = 0;
                sessionRouteBack = enetReconnectProbeRoute(&RemoteAddr, &backLocal, &backLen) == 0;
            }
            if (targetTries >= 2 || (!haveRoute && !reconnAlt) ||
                    (!reconnAlt && vrmlServerAddrState(&reconnTarget) == 0) ||
                    sessionRouteBack) {
                struct sockaddr_storage other;
                bool haveOther;
                if (reconnAlt) {
                    if (!haveRoute && !sessionRouteBack) {
                        haveOther = false;
                    }
                    else {
                        memcpy(&other, &RemoteAddr, sizeof(other));
                        haveOther = true;
                    }
                }
                else {
                    haveOther = vrmlOtherAliveServer(&RemoteAddr, &other) != 0;
                    // §REVIEW-1119（Argon 複審）：備援位址沒有路由就不要切過去。切過去之後下一圈會因為
                    // sessionRouteBack 馬上切回來、把退避歸零，兩個位址每圈互換一次。
                    if (haveOther) {
                        struct sockaddr_storage altLocal;
                        SOCKADDR_LEN altLen = 0;
                        haveOther = enetReconnectProbeRoute(&other, &altLocal, &altLen) == 0;
                    }
                }
                if (haveOther) {
                    char fromStr[URLSAFESTRING_LEN], toStr[URLSAFESTRING_LEN];
                    addrToUrlSafeString(&reconnTarget, fromStr, sizeof(fromStr));
                    addrToUrlSafeString(&other, toStr, sizeof(toStr));
                    Limelog("[VIPLE-VR-LINK] control reconnect: %s after %d attempt(s) on %s - trying host address %s%s\n",
                            haveRoute ? "no answer" : "no route", targetTries, fromStr, toStr,
                            reconnAlt ? " (the session address again)" : " (another link's address)");
                    memcpy(&reconnTarget, &other, sizeof(reconnTarget));
                    reconnAlt = !reconnAlt;
                    targetTries = 0;
                    probeErr = enetReconnectProbeRoute(&reconnTarget, &probeLocal, &probeLocalLen);
                    haveRoute = (probeErr == 0);
                    // §REVIEW-1119：這是重連自己換了目標，出口 IP 跟著變不是 OS 改路由。
                    // 不先對齊 lastLocal 的話，下面步驟 (e) 會把退避和連續拒絕次數歸零，
                    // 兩個位址來回切時退避永遠停在 1～2 秒。第一次還沒試過（lastLocal 是空的）則留給 (e) 立刻試。
                    if (haveRoute && lastLocal.ss_family != 0) {
                        lastLocal = probeLocal;
                    }
                }
            }
            // §CTRL-LINK-LOCAL：路由選到的那張網卡，它的那條連線已經收不到 PONG，而另一張網卡的連線還活著：
            // 這一次直接綁那一張網卡、連它那條連線的 server 位址（兩張網卡同網段時 server 位址相同，只差在從哪張出去）
            char forceIf[32];
            bool forceBind = false;
            forceIf[0] = '\0';
            if (haveRoute && vrmlLinkQuietMsByLocal(&probeLocal) >= 600) {
                struct sockaddr_storage srv, loc;
                if (vrmlPickOtherAlive(&probeLocal, &srv, &loc, forceIf, sizeof(forceIf))) {
                    char fromStr[URLSAFESTRING_LEN], toStr[URLSAFESTRING_LEN];
                    addrToUrlSafeString(&probeLocal, fromStr, sizeof(fromStr));
                    addrToUrlSafeString(&loc, toStr, sizeof(toStr));
                    if (!ctrlForceLogged) {
                        ctrlForceLogged = true;
                        Limelog("[VIPLE-VR-LINK] control reconnect: the link on %s gets no answer - using the interface of another live link (%s '%s')\n",
                                fromStr, toStr, forceIf);
                    }
                    // §REVIEW-1119：目標真的換了位址才把次數歸零。同一個位址只是換網卡出去時（兩張網卡同網段）每圈都會走到這裡，
                    // 每圈歸零的話「試兩次就換另一個位址」永遠不會成立。
                    const bool forcedTargetChanged = !enetReconnectSameIp(&reconnTarget, &srv);
                    memcpy(&reconnTarget, &srv, sizeof(reconnTarget));
                    // §REVIEW-1119：srv 的 host 可能不是 RemoteAddr。不更新 reconnAlt 的話，
                    // 之後仍以為目標是 session 位址，這條失聯時切不回去。次數也要歸零，
                    // 否則下一圈 targetTries 已經夠大，立刻又切走並把退避清掉。
                    reconnAlt = !enetReconnectSameIp(&reconnTarget, &RemoteAddr);
                    if (forcedTargetChanged) {
                        targetTries = 0;
                    }
                    memcpy(&probeLocal, &loc, sizeof(probeLocal));
                    probeLocalLen = (SOCKADDR_LEN)sizeof(struct sockaddr_in);
                    forceBind = true;
                    // §REVIEW-1119：改綁另一張網卡也是自己決定的，不是 OS 路由變了。理由同上。
                    if (lastLocal.ss_family != 0) {
                        lastLocal = probeLocal;
                    }
                }
            }
            bool routeRegained = false;
            if (haveRoute != routeUp) {
                if (haveRoute) {
                    char addrStr[URLSAFESTRING_LEN];
                    addrToUrlSafeString(&probeLocal, addrStr, sizeof(addrStr));
                    Limelog("[VIPLE-MPQUIC] §M01-C: route to host available "
                            "(local=%s, %llu ms after ENet down)\n",
                            addrStr, (unsigned long long)(nowMs - waitStartMs));
                    routeRegained = true;
                }
                else {
                    Limelog("[VIPLE-MPQUIC] §M01-C: route to host lost "
                            "(err=%d, %llu ms after ENet down)\n",
                            probeErr, (unsigned long long)(nowMs - waitStartMs));
                }
                routeUp = haveRoute;
            }

            // (e) 路由剛回來，或出口位址變了（例：Wi-Fi 關掉時先經行動網路
            // 探到路由、嘗試一路退避；Wi-Fi 回來後位址改變）→ 退避歸零、立刻試
            if (haveRoute && (routeRegained || !enetReconnectSameIp(&probeLocal, &lastLocal))) {
                if (!routeRegained && lastLocal.ss_family != 0) {
                    char oldStr[URLSAFESTRING_LEN], newStr[URLSAFESTRING_LEN];
                    addrToUrlSafeString(&lastLocal, oldStr, sizeof(oldStr));
                    addrToUrlSafeString(&probeLocal, newStr, sizeof(newStr));
                    Limelog("[VIPLE-MPQUIC] §M01-C: route to host now via local=%s "
                            "(was %s) — backoff reset\n", newStr, oldStr);
                }
                backoffMs = 1000;
                nextAttemptMs = nowMs;
                lastLocal = probeLocal;
                consecRejects = 0;
            }

            // (f) 沒路由、QUIC 看起來已死（等上面的出口收尾）、或還在退避 → 不嘗試
            if (!haveRoute || quicDeadSinceMs != 0 || nowMs < nextAttemptMs) {
                continue;
            }

            // (g) 嘗試一次
            attempts++;
            targetTries++;
            {
                ENetAddress remoteAddress, localAddress;
                ENetEvent reconnEvent;
                // §Q-ENET-LOCAL-PUBLISH-FIX (review batch 2)：連線嘗試期間
                // 不發布全域 client/peer。物件在 CONNECT＋probation 完成前只有
                // 本執行緒看得到，無鎖 service 是安全的；其他執行緒這段期間
                // 看到 peer==NULL，照既有 Fix K / Fix R.2 路徑走 QUIC fallback。
                ENetHost* newClient = NULL;
                ENetPeer* newPeer;
                bool rejected = false;
                bool quicDiedDuringAttempt = false;
                int cErr = 0;
                unsigned short boundPort = 0;
                char localStr[URLSAFESTRING_LEN];

                memset(&reconnEvent, 0, sizeof(reconnEvent));
                addrToUrlSafeString(&probeLocal, localStr, sizeof(localStr));

                // §M01-C：綁「此刻路由選到的」本機位址，而不是 session 起點的
                // LocalAddr。全域 LocalAddr 不改（video/audio RTP socket、QUIC
                // 都不看它）。
                enet_address_set_address(&localAddress, (struct sockaddr*)&probeLocal, probeLocalLen);
                enet_address_set_address(&remoteAddress, (struct sockaddr*)&reconnTarget, AddrLen);
                enet_address_set_port(&remoteAddress, ControlPortNumber);

                // IP 沒變且 LiHolePunch 留下了 LocalControlPort：先綁回同一個
                // port（保留 NAT 打洞開出的 pinhole，同 startControlStream），
                // 綁不上再改用 OS 分配的 port。
                if (LocalControlPort != 0 && enetReconnectSameIp(&probeLocal, &LocalAddr)) {
                    enet_address_set_port(&localAddress, LocalControlPort);
                    newClient = enet_host_create(RemoteAddr.ss_family, &localAddress,
                                                 1, CTRL_CHANNEL_COUNT, 0, 0);
                    if (newClient) {
                        boundPort = LocalControlPort;
                    }
                }
                if (!newClient) {
                    enet_address_set_port(&localAddress, 0);  // OS 分配新 port
                    newClient = enet_host_create(RemoteAddr.ss_family, &localAddress,
                                                 1, CTRL_CHANNEL_COUNT, 0, 0);
                }
                if (!newClient) {
                    Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: enet_host_create failed "
                            "(§M01-C attempt=%d local=%s err=%d) — retry in %u ms\n",
                            attempts, localStr, (int)LastSocketError(), backoffMs);
                    nextAttemptMs = PltGetMillis() + backoffMs;
                    backoffMs = enetReconnectNextBackoff(backoffMs, consecRejects);
                    continue;
                }

                newClient->intercept = ignoreDisconnectIntercept;
                enet_socket_set_option(newClient->socket, ENET_SOCKOPT_QOS, 1);
#if defined(__linux__) && defined(SO_BINDTODEVICE)
                // §CTRL-LINK-LOCAL：Linux 只綁位址不保證從那張網卡出去（weak host），指定了網卡就綁裝置
                if (forceBind && forceIf[0] != '\0') {
                    if (setsockopt(newClient->socket, SOL_SOCKET, SO_BINDTODEVICE, forceIf, (socklen_t)strlen(forceIf) + 1) != 0) {
                        Limelog("[VIPLE-VR-LINK] control reconnect: SO_BINDTODEVICE '%s' failed (errno %d)\n", forceIf, (int)LastSocketError());
                    }
                }
#endif

                newPeer = enet_host_connect(newClient, &remoteAddress,
                                            CTRL_CHANNEL_COUNT, ControlConnectData);
                if (!newPeer) {
                    enet_host_destroy(newClient);
                    Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: enet_host_connect failed "
                            "(§M01-C attempt=%d local=%s) — retry in %u ms\n",
                            attempts, localStr, backoffMs);
                    nextAttemptMs = PltGetMillis() + backoffMs;
                    backoffMs = enetReconnectNextBackoff(backoffMs, consecRejects);
                    continue;
                }

                // 等 CONNECT（共 5 s）。切成 1 s 一段、段與段之間看 QUIC 是否還
                // 活著：QUIC 死掉時不必把這 5 s 等完，讓上面的存活出口及時收尾。
                // 分段呼叫與單次 5000 ms 等價（serviceEnetHost 本來就每 100 ms
                // 呼叫一次 enet_host_service 處理重傳）。
                for (int slice = 0; slice < 5; slice++) {
                    cErr = serviceEnetHost(newClient, &reconnEvent, 1000);
                    if (cErr != 0) {
                        break;
                    }
                    if (!altTransportAlive() && !flatGrace) {  // §VR-LINK-GRACE；§CTRL-FLAT-GRACE 要等完整的 5 秒嘗試
                        quicDiedDuringAttempt = true;
                        break;
                    }
                }

                if (cErr > 0 && reconnEvent.type == ENET_EVENT_TYPE_CONNECT) {
                    // 仍在未發布狀態下完成 flush 與 timeout 設定
                    enet_host_flush(newClient);
                    enet_peer_timeout(newPeer, 2, 10000, 10000);

                    // (h) §M01-C probation：server 若還掛著舊 peer（它的 ENet 逾時
                    // 可能比 client 晚，遠端高 RTT 時可達 ~16-30 s），get_session()
                    // 會拒絕並 enet_peer_disconnect_now()——但 client 已先拿到
                    // CONNECT。舊碼會把這個 peer 發布出去、~1.3 s 後才發現被拒
                    //（期間輸入全丟、約 3 s 一輪抖動）。
                    // 在未發布狀態下多聽一小段。event 傳 NULL → ENet 不 dispatch：
                    //  - RECEIVE 留在 dispatch queue，發布後主迴圈第一次
                    //    serviceEnetHost(client, &event, 0) 自然取出，不會掉；
                    //  - server 的 DISCONNECT 若被 ignoreDisconnectIntercept 吃掉
                    //    會設 disconnectPending，否則 peer 轉成 ZOMBIE 或
                    //    ACKNOWLEDGING_DISCONNECT（state 不再是 CONNECTED）。
                    enet_uint32 probationMs = 300 + 2 * newPeer->roundTripTime;
                    if (probationMs > 1500) {
                        probationMs = 1500;
                    }
                    // §CTRL-LINK-LOCAL：剛連上的 peer 還沒量過往返時間，roundTripTime 是 ENet 的初值 500 ms，上面等於固定等 1.3 秒
                    // （11-18 實測換路 1.4 秒裡這一段佔了大半）。多連線活著時用連線上量到的往返時間：被拒絕的通知只晚一趟往返
                    if (vrLinksAlive()) {
                        int linkRtt = vrmlCtrlRttMs();
                        enet_uint32 shortMs = 150 + 4 * (enet_uint32)(linkRtt > 0 ? linkRtt : 25);
                        if (shortMs < probationMs) {
                            probationMs = shortMs;
                        }
                    }
                    disconnectPending = false;
                    int pErr = serviceEnetHost(newClient, NULL, probationMs);
                    rejected = (pErr < 0) || disconnectPending ||
                               newPeer->state != ENET_PEER_STATE_CONNECTED;

                    if (!rejected) {
                        // (i) 連線完成 → 鎖內一次性發布給其他執行緒
                        PltLockMutex(&enetMutex);
                        client = newClient;
                        peer = newPeer;
                        // §Q-BYPASS-LOG-RESET v1.5.197 Fix P.2：ENet 重連後
                        // 重置 bypass log 計數器，讓下次 failover 的
                        // bypass 動作可見（診斷改善）。
                        bypassLogCount = 0;
                        // §Q-DISCONNECT-PENDING-FIX (review)：清掉重連前殘留的
                        // disconnectPending。若由 server DISCONNECT 觸發重連
                        //（timeout/DISCONNECT 事件路徑進入時旗標已為 true），
                        // 不歸零會讓重連成功後第一個安靜輪次立刻走 disconnect
                        // 分支 → 拆掉剛建好的連線 → 每 ~1s 重連活鎖、輸入脈衝震盪。
                        // pending disconnect 屬於已在上方銷毀的舊 peer；新連線
                        // 若真收到新 DISCONNECT，intercept hook 會重新設 true。
                        disconnectPending = false;
                        // §F5：重連後 peer 是新的，throttle 設定要重新套用
                        //（peer 已發布、enetReconnecting 尚未清除，持 enetMutex）
                        configureCtrlThrottle(peer);
                        // §Q-REMOTE Fix R.3：發布完成後才打開控制平面的 ENet 路徑
                        //（順序刻意：先讓 peer 非 NULL、再清 reconnecting；無鎖
                        // 讀者不論看到哪種交錯，至少一個條件成立都會安全走 QUIC）。
                        enetReconnecting = 0;
                        PltUnlockMutex(&enetMutex);

                        uint64_t doneMs = PltGetMillis();
                        Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: ENet reconnected! "
                                "(§M01-C after %llu ms, attempts=%d, rejects=%d, "
                                "local=%s port=%u, seq continues from %u)\n",
                                (unsigned long long)(doneMs - waitStartMs),
                                attempts, rejects, localStr, (unsigned int)boundPort,
                                currentEnetSequenceNumber);
                        // §INPUT-RESEND-HELD：host 在重連時會放開斷線前按著的鍵／滑鼠鍵／手把，補送這端仍按著的狀態
                        {
                            int resent = inputResendHeld();
                            if (resent > 0) {
                                Limelog("[VIPLE-INPUT] control reconnect: re-sent %d held input(s)\n", resent);
                            }
                        }
                        memcpy(&enetPeerAddr, &reconnTarget, sizeof(enetPeerAddr));  // §VR-CTRL-ROUTE
                        ctrlRouteFails = 0;
                        // §CTRL-HOST-GONE：重連之前送出的 PING 換回來的 PONG（可能還帶著旗標）不再算數
                        vrmlCtrlGoneReset();
                        // §REVIEW-1119：重連前累計的「原本那張已經通了多久」不能帶過重連。
                        // 回到主迴圈時 ctrlRouteCheckMs 還是舊的，15 秒條件會立刻成立，剛建好的連線馬上又被拆掉。
                        ctrlPrimaryGoodSinceMs = 0;
                        ctrlRouteCheckMs = doneMs;
                        // §CTRL-LINK-LOCAL：記下這條控制連線實際綁的本機位址（之後的檢查看這張網卡的連線）
                        memcpy(&ctrlLocal, &probeLocal, sizeof(ctrlLocal));
                        // §REVIEW-1119（G032-03#1，未改）：沒強制綁網卡的重連也綁了 probeLocal，但這裡維持只在 forceBind 時記成有效：
                        // 改成一律有效會讓 §CTRL-REGAIN 在「路由自己換了網卡」的情況也啟動，重連後若路由仍選同一張就每 15 秒重連一次。要三台機器實測才能改。
                        ctrlLocalValid = forceBind;
                        if (forceBind) {
                            Limelog("[VIPLE-VR-LINK] control connection now on interface '%s' (local=%s)\n", forceIf, localStr);
                        }
                        if (reconnAlt) {
                            char toStr[URLSAFESTRING_LEN];
                            addrToUrlSafeString(&reconnTarget, toStr, sizeof(toStr));
                            Limelog("[VIPLE-VR-LINK] control connection re-homed to host address %s (local=%s)\n", toStr, localStr);
                        }
                        enetHealthReconnectedAtMs = doneMs;
                        enetHealthLogAtMs = doneMs + 5000;
                        // §LOSSSTATS-RESTART：重連前 lossStats 執行緒已依 Fix F 結束
                        if (lossStatsExited && !lossStatsJoined && !stopping) {
                            PltJoinThread(&lossStatsThread);
                            lossStatsExited = false;
                            if (PltCreateThread("LossStats", lossStatsThreadFunc, NULL, &lossStatsThread) == 0) {
                                Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: lossStats thread restarted\n");
                            }
                            else {
                                lossStatsJoined = true;
                                Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: lossStats thread restart FAILED\n");
                            }
                        }
                        goto enet_main_loop;  // 回到主事件迴圈
                    }

                    rejects++;
                    consecRejects++;
                    disconnectPending = false;  // 屬於被拒的 newPeer，不可帶進下一輪
                }
                else if (cErr > 0 && reconnEvent.type == ENET_EVENT_TYPE_RECEIVE &&
                         reconnEvent.packet) {
                    // 防禦：理論上 verify-connect 前不會收到 RECEIVE，但若
                    // 發生，packet 不銷毀會洩漏
                    enet_packet_destroy(reconnEvent.packet);
                }

                // (j) 清理區域物件（未發布、僅本執行緒可見，無鎖即可；thread
                // 中斷時 serviceEnetHost 回 -1 也走這裡，無洩漏）。probation
                // 期間留在 dispatch queue 的封包由 enet_peer_reset 一併釋放。
                enet_peer_reset(newPeer);
                enet_host_destroy(newClient);

                if (stopping || ConnectionInterrupted ||
                    PltIsThreadInterrupted(&controlReceiveThread)) {
                    break;  // teardown：不印誤導的失敗 log
                }

                if (quicDiedDuringAttempt && quicDeadSinceMs == 0) {
                    quicDeadSinceMs = PltGetMillis();
                }
                if (!rejected) {
                    consecRejects = 0;  // 逾時／錯誤打斷「連續被拒」
                }

                nextAttemptMs = PltGetMillis() + backoffMs;
                if (rejected) {
                    Limelog("[VIPLE-MPQUIC] §M01-C: host rejected ENet reconnect "
                            "(stale peer?) (attempt=%d rejects=%d consecutive=%d "
                            "local=%s) — retry in %u ms\n",
                            attempts, rejects, consecRejects, localStr, backoffMs);
                }
                else {
                    Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: connect attempt failed "
                            "(err=%d event=%d%s, §M01-C attempt=%d local=%s) — retry in %u ms\n",
                            cErr, cErr > 0 ? (int)reconnEvent.type : 0,
                            quicDiedDuringAttempt ? ", QUIC not connected" : "",
                            attempts, localStr, backoffMs);
                }
                backoffMs = enetReconnectNextBackoff(backoffMs, consecRejects);
            }
        }
    }
#endif
}

static void lossStatsThreadMain(void* context);

static void lossStatsThreadFunc(void* context) {
    lossStatsThreadMain(context);
    lossStatsExited = true;  // §LOSSSTATS-RESTART
}

static void lossStatsThreadMain(void* context) {
    BYTE_BUFFER byteBuffer;

    if (usePeriodicPing) {
        // §REVIEW-1119：BbPut 只寫前 6 bytes。尾端 2 bytes 不先清成 0，會把堆疊內容送上網路。
        char periodicPingPayload[8] = { 0 };

        BbInitializeWrappedBuffer(&byteBuffer, periodicPingPayload, 0, sizeof(periodicPingPayload), BYTE_ORDER_LITTLE);
        BbPut16(&byteBuffer, 4); // Length of payload
        BbPut32(&byteBuffer, 0); // Timestamp?

        while (!PltIsThreadInterrupted(&lossStatsThread)) {
            // §VR-SEND-FALLBACK (ultrareview #5)：VrSend 執行緒沒起來時，恢復狀態機的
            // 逾時（重送 LOSS、500 ms 退回 IDR）只能在這裡跑，否則永遠不重試
            vrSendTickIfNoSender();
#ifdef VIPLE_MPQUIC
            dupInputLogTick();  // §Q-DUP-INPUT 10 秒彙總
#endif
            // For Sunshine servers, send the more detailed per-frame FEC messages
            if (IS_SUNSHINE()) {
                PQUEUED_FRAME_FEC_STATUS queuedFrameStatus;

#ifdef VIPLE_MPQUIC
                // §VR-LINK-GRACE：ENet 不通（重連中、peer 已銷毀）而且沒有 QUIC，但多連線還活著——這條執行緒留著
                // （重連後要繼續送 FEC 狀態與 ping），這段期間什麼都不送、不碰 peer，佇列裡的 FEC 狀態丟掉。
                if (enetControlChannelDown() && !quicIsConnected() && vrLinksAlive()) {
                    while (LbqPollQueueElement(&frameFecStatusQueue, (void**)&queuedFrameStatus) == LBQ_SUCCESS) {
                        free(queuedFrameStatus);
                    }
                    PltSleepMsInterruptible(&lossStatsThread, PERIODIC_PING_INTERVAL_MS);
                    continue;
                }
                // §Q-ENET-RECONNECT v1.5.183: peer/client 即將被銷毀。
                // 但如果 QUIC 還活著，改走 QUIC 送 FEC status，不退出。
                if (enetReconnectPending && !quicIsConnected()) {
                    Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: lossStats thread "
                            "exiting (reconnect pending, no QUIC)\n");
                    return;
                }
#endif

                // §Q-REMOTE Fix R.2: 決定送 FEC status 的方式
                // ENet 可用就走 ENet（低延遲）；ENet 不通改走 QUIC stream #0。
                while (LbqPollQueueElement(&frameFecStatusQueue, (void**)&queuedFrameStatus) == LBQ_SUCCESS) {
                    int sent = 0;
#ifdef VIPLE_MPQUIC
                    // §REVIEW-1119：只看 enetReconnectPending 會漏掉 enetReconnecting。
                    // pending 已清、peer 還沒 NULL 的窗口會誤走 ENet，送進即將銷毀的 peer。
                    if (enetControlChannelDown()) {
                        // ENet 確定不通 → 直接走 QUIC，不嘗試 ENet
                        if (quicIsConnected()) {
                            unsigned char buf[1 + sizeof(queuedFrameStatus->fecStatus)];
                            buf[0] = 0x55; // 'U' = FEC status marker
                            memcpy(buf + 1, &queuedFrameStatus->fecStatus,
                                   sizeof(queuedFrameStatus->fecStatus));
                            sent = (quicSendStream(buf, sizeof(buf)) == 0) ? 1 : 0;
                            if (sent) {
                                static int quicFecLogCount = 0;
                                if (quicFecLogCount < 3) {
                                    Limelog("[VIPLE-MPQUIC] §Q-REMOTE Fix R.2: FEC "
                                            "status sent via QUIC stream #0 "
                                            "(count=%d)\n", ++quicFecLogCount);
                                }
                            }
                        }
                    } else
#endif
                    {
                        // ENet path (original)
                        sent = sendMessageEnet(SS_FRAME_FEC_PTYPE,
                                     sizeof(queuedFrameStatus->fecStatus),
                                     &queuedFrameStatus->fecStatus,
                                     CTRL_CHANNEL_GENERIC,
                                     ENET_PACKET_FLAG_UNSEQUENCED,
                                     LbqGetItemCount(&frameFecStatusQueue) > 0) ? 1 : 0;
                    }

                    if (!sent) {
                        Limelog("Loss Stats: Sending frame FEC status message failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
                        if (quicIsConnected()) {
                            // QUIC 還活著 → 下輪再試，不終止 thread
                            free(queuedFrameStatus);
                            break;
                        }
                        // §VR-LINK-GRACE：ENet 送不出去但多連線還活著 → 這一輪不送了，等接收執行緒判定斷線、重連
                        // §CTRL-SENDFAIL-GRACE：ENet 還沒進重連、兩條連線只是同時停頓一兩秒（10 秒內還有影像或 PONG）
                        // 也一樣；真的全斷時 quietMs 會超過寬限，照原本結束。
                        if (sgSendFailGrace(vrLinksAlive(), enetReconnectPending || enetReconnecting,
                                            ctrlSendFailQuietMs())) {
                            free(queuedFrameStatus);
                            break;
                        }
                        if (quicIsFailoverActive()) {
                            free(queuedFrameStatus);
                            return;
                        }
                        // §REVIEW-1119：重連期間 ENet 已不可用。這裡若當成送失敗收掉整場，會跳過接收執行緒的 2 秒收尾。
                        if (enetReconnecting) {
                            free(queuedFrameStatus);
                            break;
                        }
#endif
                        ListenerCallbacks.connectionTerminated(LastSocketFail());
                        free(queuedFrameStatus);
                        return;
                    }

                    free(queuedFrameStatus);
                }
            }

            // §Q-REMOTE Fix R.2: periodic ping — 同樣加 QUIC fallback
            {
                int pingSent = 0;
#ifdef VIPLE_MPQUIC
                // §REVIEW-1119：同上面 FEC。漏看 enetReconnecting 時，定期 ping 會送進即將銷毀的 peer。
                if (enetControlChannelDown()) {
                    if (quicIsConnected()) {
                        static const unsigned char pingMarker = 0x50; // 'P'
                        pingSent = (quicSendStream(&pingMarker, 1) == 0) ? 1 : 0;
                        static int quicPingLogCount = 0;
                        if (pingSent && quicPingLogCount < 3) {
                            Limelog("[VIPLE-MPQUIC] §Q-REMOTE Fix R.2: periodic "
                                    "ping sent via QUIC stream #0 "
                                    "(count=%d)\n", ++quicPingLogCount);
                        }
                    }
                } else
#endif
                {
                    pingSent = sendMessageAndForget(0x0200,
                                          sizeof(periodicPingPayload),
                                          periodicPingPayload,
                                          CTRL_CHANNEL_GENERIC,
                                          ENET_PACKET_FLAG_RELIABLE,
                                          false) ? 1 : 0;
                }

                if (!pingSent) {
                    Limelog("Loss Stats: Transaction failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
                    // §REVIEW-1119：重連期間不要因為 ping 送不出去就結束整場（接收執行緒有 2 秒收尾）。
                    // §CTRL-SENDFAIL-GRACE：還沒進重連、只是兩條連線同時停頓 1～2 秒時也一樣，
                    // 10 秒內還有影像或 PONG 就繼續下一輪（真的全斷時 quietMs 超過寬限，照原本結束）。
                    if (quicIsConnected() ||
                            sgSendFailGrace(vrLinksAlive(), enetReconnectPending || enetReconnecting,
                                            ctrlSendFailQuietMs())) {
                        // QUIC still alive — continue loop, don't terminate（§VR-LINK-GRACE：多連線活著也一樣）
                    } else if (quicIsFailoverActive()) {
                        return;
                    } else
#endif
                    {
                        ListenerCallbacks.connectionTerminated(LastSocketFail());
                        return;
                    }
                }
            }

#ifdef VIPLE_MPQUIC
            // §VR：VR session 的視訊走 RTP/UDP，ENet 正常時 QUIC 上完全沒有流量。
            // QuicTransport 的 stall 偵測（任何路徑 3 秒沒收到封包就判 INACTIVE）會因此
            // 誤觸 failover，Fix L 再把控制訊息（含 tracking）全轉去 QUIC（M1a 實測：
            // 主路徑第 9 秒被判死、來回兩次）。每 500 ms 在 QUIC stream #0 送一個 'P'
            // 標記——server 只刷新 pingTimeout，ABR tick 在 server 端已節流到 500 ms
            // 一輪、不會和 ENet ping 重複計步——它的 ACK 讓主路徑維持「有收到東西」。
            // ENet 斷線時上面的分支本來就每 100 ms 送 'P'，這裡不重複送。
            // 一般 session 的 QUIC 上有視訊流量，不送（不變式 5）。
            if ((VrFlags & VIPLE_VR_SF_ENABLED) && !enetControlChannelDown() && quicIsConnected()) {
                if (++vrQuicKeepaliveTicks >= VR_QUIC_KEEPALIVE_TICKS) {
                    static const unsigned char vrKeepaliveMarker = 0x50; // 'P'
                    vrQuicKeepaliveTicks = 0;
                    quicSendStream(&vrKeepaliveMarker, 1);
                }
            }
#endif

            // Wait a bit
            PltSleepMsInterruptible(&lossStatsThread, PERIODIC_PING_INTERVAL_MS);
        }
    }
    else {
        char* lossStatsPayload;

        // Sunshine should use the newer codepath above
        LC_ASSERT(!IS_SUNSHINE());

        lossStatsPayload = malloc(payloadLengths[IDX_LOSS_STATS]);
        if (lossStatsPayload == NULL) {
            Limelog("Loss Stats: malloc() failed\n");
            ListenerCallbacks.connectionTerminated(-1);
            return;
        }

        while (!PltIsThreadInterrupted(&lossStatsThread)) {
            // §VR-SEND-FALLBACK (ultrareview #5)：VrSend 執行緒沒起來時，恢復狀態機的
            // 逾時（重送 LOSS、500 ms 退回 IDR）只能在這裡跑，否則永遠不重試
            vrSendTickIfNoSender();
            // Construct the payload
            BbInitializeWrappedBuffer(&byteBuffer, lossStatsPayload, 0, payloadLengths[IDX_LOSS_STATS], BYTE_ORDER_LITTLE);
            BbPut32(&byteBuffer, 0);
            BbPut32(&byteBuffer, LOSS_REPORT_INTERVAL_MS);
            BbPut32(&byteBuffer, 1000);
            BbPut64(&byteBuffer, lastGoodFrame);
            BbPut32(&byteBuffer, 0);
            BbPut32(&byteBuffer, 0);
            BbPut32(&byteBuffer, 0x14);

            // Send the message (and don't expect a response)
            if (!sendMessageAndForget(packetTypes[IDX_LOSS_STATS],
                                      payloadLengths[IDX_LOSS_STATS],
                                      lossStatsPayload,
                                      CTRL_CHANNEL_GENERIC,
                                      0,
                                      false)) {
                free(lossStatsPayload);
                Limelog("Loss Stats: Transaction failed: %d\n", (int)LastSocketError());
                // §REVIEW-1215 R078：不修——這條舊版分支（host 版本低於 7.1.415、不是 Sunshine）沒有像上面的定期 ping 分支
                // 那樣看 enetReconnectPending／sgSendFailGrace，控制連線重連期間送失敗會直接結束整場。只有這麼舊的
                // GFE 才走得到，沒有這種 host 可以實測；照上面的分支改寫會動到它結束場次的條件，驗不了就不動。
#ifdef VIPLE_MPQUIC
                if (!quicControlFallbackAvailable() && vrLinksAlive()) {
                    return;  // §VR-LINK-GRACE：多連線還活著，這則丟掉、不結束 session
                }
                if (quicControlFallbackAvailable()) { // §Q-REMOTE Fix R.3
                    Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: legacy loss stats "
                            "send failed while QUIC transport alive — stopping "
                            "lossStats thread (suppressing connectionTerminated)\n");
                    return;
                }
#endif
                ListenerCallbacks.connectionTerminated(LastSocketFail());
                return;
            }

            // Wait a bit
            PltSleepMsInterruptible(&lossStatsThread, LOSS_REPORT_INTERVAL_MS);
        }

        free(lossStatsPayload);
    }
}

#ifdef VIPLE_MPQUIC
// §FRZ-RFI-LIMIT 2026-07-06：failover 期間 depacketizer 每個 lost frame
// 都會排一筆 RFI/IDR 請求，QUIC 路徑原本無節流（事故實測一秒 100+ 筆
// 洪水，server 端全是同一個意圖「給我 IDR」）。200ms 節流對恢復延遲
// 無感（server 產出 IDR 本身要數十 ms），但把洪水壓掉。marker 對
// server 而言等效，被節流的請求直接視為已送出。
// §FRZ-ESCALATE 2026-08-07：去 static——VideoStream.c 的 watchdog 升級
// 處置也走這條（extern 宣告在該檔）。節流檢查跨執行緒 best-effort：
// control 與 video 接收執行緒可能同時通過 200ms 檢查各送一枚 marker，
// 實際送出有 picoquicMutex 保護、最壞多送一張等效 IDR request，無害。
void quicSendIdrMarkerRateLimited(const char* tag, const char* what) {
    static uint64_t lastMarkerSentMs;
    uint64_t nowMs = PltGetMillis();
    if (lastMarkerSentMs != 0 && nowMs - lastMarkerSentMs < 200) {
        return;
    }
    static const unsigned char idrMarker = 0x49; // 'I'
    // §REVIEW-1111（第二輪）：失敗也算一次。原本只在成功時記時間，送不出去的期間每一張掉的幀都試一次、印一行。
    lastMarkerSentMs = nowMs;
    if (quicSendStream(&idrMarker, 1) == 0) {
        Limelog("[VIPLE-MPQUIC] %s: %s request sent via QUIC stream\n",
                tag, what);
    } else {
        Limelog("[VIPLE-MPQUIC] %s: QUIC stream send failed — %s request "
                "dropped\n", tag, what);
    }
}
#endif

// §STARTUP-SUM：這一場要過幾次 IDR（requestIdrFrame 的進入次數）
int LiGetIdrRequestCount(void) {
    VIPLE_ACQUIRE_FENCE();
    return (int)vipleIdrRequestCount;
}

static void requestIdrFrame(void) {
#if defined(_WIN32)
    InterlockedIncrement(&vipleIdrRequestCount);
#else
    __atomic_fetch_add(&vipleIdrRequestCount, 1, __ATOMIC_RELAXED);
#endif
#ifdef VIPLE_MPQUIC
    // §Q-IDR-QUIC-FIRST v1.5.197 Fix P.1：在 QUIC failover 期間，
    // 直接走 QUIC stream #0 送 IDR request，跳過整條 ENet 路徑。
    //
    // 根因：sendMessageEnet() 的 early bypass（Fix L）把 raw ENet
    // control message 送成 QUIC_FLOW_INPUT datagram → server 的
    // INPUT handler 不認識 IDR → 靜默丟棄。bypass 回傳 true →
    // 上層以為成功 → §Q-IDR-VIA-QUIC fallback 永遠不觸發。
    // §Q-REMOTE Fix R.3：加入「ENet 控制通道不可用 + QUIC 活著」分支。
    // 不能交給 sendMessageEnet 的 null-guard——它會把 IDR 當 INPUT
    // datagram 送（server 靜默丟棄）且回報成功，fallback 永不觸發
    // （Fix P v1.5.197 的根因，勿重演）。
    if ((quicIsFailoverActive() && quicIsPrimaryPathUnhealthy()) ||
        (enetControlChannelDown() && quicIsConnected())) {
        quicSendIdrMarkerRateLimited("§Q-IDR-QUIC-FIRST", "IDR");
        return;
    }
#endif

    // If this server does not have a known IDR frame request
    // message, we'll accomplish the same thing by creating a
    // reference frame invalidation request.
    if (!supportsIdrFrameRequest) {
        int64_t payload[3];

        // Form the payload
        if (lastSeenFrame < 0x20) {
            payload[0] = 0;
            payload[1] = LE64(lastSeenFrame);
        }
        else {
            payload[0] = LE64(lastSeenFrame - 0x20);
            payload[1] = LE64(lastSeenFrame);
        }

        payload[2] = 0;

        // Send the reference frame invalidation request and read the response
        if (!sendMessageAndDiscardReply(packetTypes[IDX_INVALIDATE_REF_FRAMES],
                                        sizeof(payload),
                                        payload,
                                        CTRL_CHANNEL_URGENT,
                                        ENET_PACKET_FLAG_RELIABLE,
                                        false)) {
            Limelog("Request IDR Frame: Transaction failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
            switch (ctrlSendFailAction("IDR request")) {
            case SG_SENDFAIL_DROP:
                return;  // §VR-LINK-GRACE：多連線還活著；§CTRL-RECONNECT-DROP：或控制連線正在重連——這則丟掉、不結束 session
            case SG_SENDFAIL_QUIC: // §Q-REMOTE Fix R.3
                // §Q-IDR-VIA-QUIC v1.5.177：ENet 死了但 QUIC 還活著。
                // 改走 QUIC stream #0 送 IDR request 給 server，
                // 不再靜默丟棄（根因 D 修正）。
                quicSendIdrMarkerRateLimited("§Q-IDR-VIA-QUIC", "IDR");
                return;
            default:
                break;
            }
#endif
            ListenerCallbacks.connectionTerminated(LastSocketFail());
            return;
        }
    }
    else {
        // Send IDR frame request and read the response
        if (!sendMessageAndDiscardReply(packetTypes[IDX_REQUEST_IDR_FRAME],
                                        payloadLengths[IDX_REQUEST_IDR_FRAME],
                                        preconstructedPayloads[IDX_REQUEST_IDR_FRAME],
                                        CTRL_CHANNEL_URGENT,
                                        ENET_PACKET_FLAG_RELIABLE,
                                        false)) {
            Limelog("Request IDR Frame: Transaction failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
            switch (ctrlSendFailAction("IDR request")) {
            case SG_SENDFAIL_DROP:
                return;  // §VR-LINK-GRACE／§CTRL-RECONNECT-DROP：同上，這則丟掉、不結束 session
            case SG_SENDFAIL_QUIC: // §Q-REMOTE Fix R.3
                // §Q-IDR-VIA-QUIC v1.5.177：同上，改走 QUIC stream #0
                quicSendIdrMarkerRateLimited("§Q-IDR-VIA-QUIC", "IDR");
                return;
            default:
                break;
            }
#endif
            ListenerCallbacks.connectionTerminated(LastSocketFail());
            return;
        }
    }

    Limelog("IDR frame request sent\n");
}

static void requestInvalidateReferenceFrames(uint32_t startFrame, uint32_t endFrame) {
    // §FRZ-B3: 反轉範圍（start > end）只可能來自上游狀態毒化（release 版
    // LC_ASSERT 無效；毒化事故實測送出過 "(369149 to 328438)"）。與 server
    // 端 nvenc 防衛（invalid rfi → IDR）對稱：改送 IDR，不送無效範圍上線。
    // §F1-DBG-ASSERT: 上游原本在此之前 LC_ASSERT(startFrame <= endFrame)。
    // Android 出貨的 native 是 NDK_DEBUG=1 建置、assert 生效，assert 在前時
    // 這個防衛永遠執行不到（直接 SIGABRT）。防衛必須放在最前面，原 assert
    // 在防衛之後恆真，已拿掉。
    if (startFrame > endFrame) {
        Limelog("Invalid RFI range (%u to %u) — requesting IDR frame instead\n",
                startFrame, endFrame);
        requestIdrFrame();
        return;
    }

    LC_ASSERT(isReferenceFrameInvalidationEnabled());

#ifdef VIPLE_MPQUIC
    // §Q-IDR-QUIC-FIRST v1.5.197 Fix P.1：同 requestIdrFrame()，
    // failover 期間直接走 QUIC stream #0，不走 sendMessageEnet()
    // 的 early bypass（會把 RFI 當 INPUT datagram 送，server 不認識）。
    // §Q-REMOTE Fix R.3：同 requestIdrFrame()——ENet 控制通道不可用
    // 且 QUIC 活著時直接走 stream #0，避開 INPUT-datagram 陷阱。
    if ((quicIsFailoverActive() && quicIsPrimaryPathUnhealthy()) ||
        (enetControlChannelDown() && quicIsConnected())) {
        quicSendIdrMarkerRateLimited("§Q-IDR-QUIC-FIRST", "RFI");
        return;
    }
#endif

    SS_RFI_REQUEST payload = {
        .firstFrameIndex = LE32(startFrame),
        .lastFrameIndex = LE32(endFrame),
    };

    // Send the reference frame invalidation request and read the response
    if (!sendMessageAndDiscardReply(packetTypes[IDX_INVALIDATE_REF_FRAMES],
                                    sizeof(payload),
                                    &payload,
                                    CTRL_CHANNEL_URGENT,
                                    ENET_PACKET_FLAG_RELIABLE,
                                    false)) {
        Limelog("Request Invalidate Reference Frames: Transaction failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
        switch (ctrlSendFailAction("RFI request")) {
        case SG_SENDFAIL_DROP:
            return;  // §VR-LINK-GRACE／§CTRL-RECONNECT-DROP：這則丟掉、不結束 session
        case SG_SENDFAIL_QUIC: // §Q-REMOTE Fix R.3
            // §Q-IDR-VIA-QUIC v1.5.177：RFI 也走 QUIC fallback。
            // RFI 效果等同 IDR request，server 收到 0x49 就送 IDR。
            quicSendIdrMarkerRateLimited("§Q-IDR-VIA-QUIC", "RFI");
            return;
        default:
            break;
        }
#endif
        ListenerCallbacks.connectionTerminated(LastSocketFail());
        return;
    }

    // §LOG-RFI-AGG 2026-08-07：RFI 風暴時逐筆列印（事故單場 7,909 筆）淹沒
    // log。只節流 log、不動送出行為：每秒最多一筆，其餘合併為請求數+涵蓋區間。
    {
        static uint64_t lastRfiSentLogMs;
        static uint32_t rfiSentSuppressed, rfiSentFirstFrame, rfiSentLastFrame;
        uint64_t nowMs = PltGetMillis();

        if (lastRfiSentLogMs == 0 || nowMs - lastRfiSentLogMs >= 1000) {
            if (rfiSentSuppressed > 0) {
                Limelog("Invalidate reference frame request sent (%u to %u; +%u more since last log, frames %u..%u)\n",
                        startFrame, endFrame, rfiSentSuppressed, rfiSentFirstFrame, rfiSentLastFrame);
            }
            else {
                Limelog("Invalidate reference frame request sent (%d to %d)\n", startFrame, endFrame);
            }
            lastRfiSentLogMs = nowMs;
            rfiSentSuppressed = 0;
        }
        else {
            if (rfiSentSuppressed == 0) {
                rfiSentFirstFrame = startFrame;
            }
            rfiSentSuppressed++;
            rfiSentLastFrame = endFrame;
        }
    }
}

static void confirmLongtermReferenceFrame(uint32_t frameIndex) {
    LC_ASSERT(isReferenceFrameInvalidationEnabled());

    SS_LTR_FRAME_ACK payload = {
        .frameIndex = LE32(frameIndex),
    };

    // Send LTR frame ACK and don't wait for response
    if (!sendMessageAndForget(SS_LTR_FRAME_ACK_PTYPE,
                              sizeof(payload),
                              &payload,
                              CTRL_CHANNEL_URGENT,
                              ENET_PACKET_FLAG_RELIABLE,
                              false)) {
        Limelog("LTR frame ACK: Transaction failed: %d\n", (int)LastSocketError());
#ifdef VIPLE_MPQUIC
        switch (ctrlSendFailAction("LTR frame ACK")) {
        case SG_SENDFAIL_DROP:
            return;  // §VR-LINK-GRACE／§CTRL-RECONNECT-DROP：這則丟掉、不結束 session
        case SG_SENDFAIL_QUIC: // §Q-REMOTE Fix R.3
            Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: LTR ACK send "
                    "failed while QUIC transport alive — ACK dropped "
                    "(suppressing connectionTerminated)\n");
            return;
        default:
            break;
        }
#endif
        ListenerCallbacks.connectionTerminated(LastSocketFail());
        return;
    }
}

static void referenceFrameControlFunc(void* context) {
    LC_ASSERT(isReferenceFrameInvalidationEnabled());

    while (!PltIsThreadInterrupted(&invalidateRefFramesThread)) {
        PQUEUED_REFERENCE_FRAME_CONTROL qfit;
        uint32_t invalidateStartFrame;
        uint32_t invalidateEndFrame;
        bool invalidate = false;
        bool rangeRegressed = false;  // §F1-DBG-ASSERT

        // Wait for a reference frame control message or a request to shutdown
        if (LbqWaitForQueueElement(&referenceFrameControlQueue, (void**)&qfit) != LBQ_SUCCESS) {
            // Bail if we're stopping
            return;
        }

        do {
            if (qfit->invalidate) {
                if (!invalidate) {
                    invalidateStartFrame = qfit->startFrame;
                    invalidateEndFrame = qfit->endFrame;
                    invalidate = true;
                }
                else {
                    // Aggregate all lost frames into one range
                    //
                    // §F1-DBG-ASSERT: 上游原本 LC_ASSERT(qfit->endFrame >= invalidateEndFrame)。
                    // 後到 tuple 的 end 比已聚合的 end 小，代表 depacketizer 的
                    // 幀號狀態倒帶過（§FRZ-WATCHDOG 採納 stale 幀、完整幀又把
                    // startFrameNumber 拉回舊值），聚合出的範圍已不可信。Android
                    // 出貨的 debug native 會在 assert SIGABRT；改為標記，整批
                    // 改送 IDR（與 §FRZ-B3 相同的復原手段）。
                    // §REVIEW-1118：只看 endFrame 時，startFrame 倒退會漏掉一段卻不升級成 IDR，畫面會一直參考壞掉的範圍。
                    if (qfit->startFrame < invalidateStartFrame || qfit->endFrame < invalidateEndFrame) {
                        rangeRegressed = true;
                    }
                    invalidateEndFrame = qfit->endFrame;
                }
            }
            else {
                // Send LTR frame ACK
                confirmLongtermReferenceFrame(qfit->startFrame);
            }
            free(qfit);
        } while (LbqPollQueueElement(&referenceFrameControlQueue, (void**)&qfit) == LBQ_SUCCESS);

        if (invalidate) {
            if (rangeRegressed) {
                Limelog("[VIPLE-CTRL] Non-monotonic RFI ranges (start %u, last end %u) — requesting IDR frame instead\n",
                        invalidateStartFrame, invalidateEndFrame);
                requestIdrFrame();
            }
            else {
                // Send the reference frame invalidation request
                requestInvalidateReferenceFrames(invalidateStartFrame, invalidateEndFrame);
            }
        }
    }
}

static void requestIdrFrameFunc(void* context) {
    while (!PltIsThreadInterrupted(&requestIdrFrameThread)) {
        PltWaitForEvent(&idrFrameRequiredEvent);
        PltClearEvent(&idrFrameRequiredEvent);

        if (stopping) {
            // Bail if we're stopping
            return;
        }

        // Any pending RFI requests and LTR frame ACK messages are now redundant
        freeBasicLbqList(LbqFlushQueueItems(&referenceFrameControlQueue));

        // Request the IDR frame
        requestIdrFrame();
    }
}

#ifdef VIPLE_MPQUIC
// §CTRL-BYE：不碰 ENet、不重試、不等回應，直接將小型控制訊息以既有 V2/AES-GCM 格式送往 QUIC_FLOW_INPUT。
static bool sendEncryptedControlViaQuic(uint16_t ptype, const void* payload, uint16_t paylen) {
    unsigned char encBuf[sizeof(NVCTL_ENCRYPTED_PACKET_HEADER) + AES_GCM_TAG_LENGTH + sizeof(NVCTL_ENET_PACKET_HEADER_V2) + 16];
    unsigned char plainBuf[sizeof(NVCTL_ENET_PACKET_HEADER_V2) + 16];
    PNVCTL_ENCRYPTED_PACKET_HEADER encPacket = (PNVCTL_ENCRYPTED_PACKET_HEADER)encBuf;
    PNVCTL_ENET_PACKET_HEADER_V2 packet = (PNVCTL_ENET_PACKET_HEADER_V2)plainBuf;
    int totalLen;
    bool ok;

    if (!encryptedControlStream || paylen > 16) {
        return false;
    }

    totalLen = (int)(sizeof(*encPacket) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen);

    PltLockMutex(&enetMutex);
    encPacket->encryptedHeaderType = 0x0001;
    encPacket->length = (unsigned short)(sizeof(encPacket->seq) + AES_GCM_TAG_LENGTH + sizeof(*packet) + paylen);
    encPacket->seq = currentEnetSequenceNumber++;
    packet->type = ptype;
    packet->payloadLength = paylen;
    memcpy(&packet[1], payload, paylen);
    ok = encryptControlMessage(encPacket, packet);
    PltUnlockMutex(&enetMutex);

    if (!ok) {
        return false;
    }
    return quicSendDatagram(QUIC_FLOW_INPUT, encBuf, totalLen) == 0;
}

void sendControlByeFallback(enet_uint32 disconnectData) {
    const bool userStop = (disconnectData == VIPLE_ENET_BYE_USER);
    bool started;
    bool encrypted;
    bool enetConnected;
    bool quicFallback;
    bool quicBypassEnet;
    bool multilinkAlive;
    int route;

    if (!userStop) {
        return;
    }

    PltLockMutex(&enetMutex);
    started = (controlStreamStarted != 0);
    encrypted = encryptedControlStream && (encryptionCtx != NULL);
    enetConnected = !enetReconnectPending && !enetReconnecting &&
                    client != NULL && peer != NULL &&
                    peer->state == ENET_PEER_STATE_CONNECTED;
    PltUnlockMutex(&enetMutex);

    quicFallback = quicControlFallbackAvailable();
    quicBypassEnet = quicIsFailoverActive() && quicIsPrimaryPathUnhealthy();
    multilinkAlive = (vrmlAnyAlive() != 0);

    route = sgCtrlByeFallback(userStop, started, encrypted, enetConnected,
                              quicFallback, quicBypassEnet, multilinkAlive);
    if (route == SG_CTRL_BYE_QUIC) {
        uint32_t leReason = LE32(disconnectData);
        if (sendEncryptedControlViaQuic(VIPLE_CTRL_BYE_PTYPE, &leReason, (uint16_t)sizeof(leReason))) {
            Limelog("[VIPLE-CTRL-BYE] sent session-end notice via QUIC (enet down/bypassed)\n");
        }
    }
    else if (route == SG_CTRL_BYE_MLINK) {
        int sent = vrmlSendBye(disconnectData);
        if (sent > 0) {
            Limelog("[VIPLE-CTRL-BYE] sent session-end notice via multi-link (%d link(s), enet down)\n", sent);
        }
    }
}
#else
void sendControlByeFallback(enet_uint32 disconnectData) {
    (void)disconnectData;
}
#endif

// Stops the control stream
int stopControlStream(enet_uint32 disconnectData) {
#ifdef VIPLE_MPQUIC
    enetRttValid = 0; // §M01-C：peer 即將斷線／銷毀，RTT 快照作廢
    enetAckQuietSnap = -1;
#endif
    stopping = true;
    LbqSignalQueueShutdown(&referenceFrameControlQueue);
    LbqSignalQueueShutdown(&frameFecStatusQueue);
    LbqSignalQueueDrain(&asyncCallbackQueue);
    PltSetEvent(&idrFrameRequiredEvent);

    // This must be set to stop in a timely manner
    LC_ASSERT(ConnectionInterrupted);

    if (ctlSock != INVALID_SOCKET) {
        shutdownTcpSocket(ctlSock);
    }

    if (!lossStatsJoined) {
        PltInterruptThread(&lossStatsThread);
    }
    PltInterruptThread(&requestIdrFrameThread);
    PltInterruptThread(&controlReceiveThread);
    PltInterruptThread(&asyncCallbackThread);
    if (vrSendThreadStarted) {
        // §PERF-1113：VrSend 現在睡在條件變數上（最長 100 ms）；在鎖內設中斷旗標再 signal，它才會馬上醒來結束
        PltLockMutex(&vrRecMutex);
        PltInterruptThread(&vrSendThread);
        PltSignalConditionVariable(&vrSendCond);
        PltUnlockMutex(&vrRecMutex);
    }

    PltJoinThread(&requestIdrFrameThread);
    PltJoinThread(&controlReceiveThread);
    // §REVIEW-1103：lossStatsThread 要在 controlReceiveThread 之後才 join。ENet 重連成功的當下
    // controlReceiveThread 會 join 舊的 lossStats 並建新的（§LOSSSTATS-RESTART）；先 join 這裡會跟它
    // 雙重 join 同一條執行緒，新建的那條也沒人 join。controlReceiveThread 結束後 lossStatsThread
    // 只剩一個擁有者；它可能是剛重建、沒收到上面那次 interrupt 的，所以再 interrupt 一次。
    if (!lossStatsJoined) {
        PltInterruptThread(&lossStatsThread);
        PltJoinThread(&lossStatsThread);
    }
    PltJoinThread(&asyncCallbackThread);
    // §VR：一定要在下面銷毀 peer/client 之前 join（它會送 LOSS）；是否 join 看
    // vrSendThreadStarted（§M01-E 的教訓：不能漏 join）
    if (vrSendThreadStarted) {
        PltJoinThread(&vrSendThread);
        vrSendThreadStarted = false;
    }

    // We will only have an RFI thread if RFI is enabled
    if (isReferenceFrameInvalidationEnabled()) {
        PltInterruptThread(&invalidateRefFramesThread);
        PltJoinThread(&invalidateRefFramesThread);
    }

    // §REVIEW-1119：銷毀 peer／client 沒拿 enetMutex 的話，還在 sendMessageEnet 裡的執行緒會用到已釋放的 host。
    // 鎖內把指標摘下來並清成 NULL，鎖外再斷線與銷毀，linger 才不會卡住還在送的人。
    {
        ENetHost* hostToDestroy;
        ENetPeer* peerToDrop;

        PltLockMutex(&enetMutex);
        peerToDrop = peer;
        hostToDestroy = client;
        peer = NULL;
        client = NULL;
        // §REVIEW-1119（Argon 複審）：斷線與銷毀也留在鎖內（最多 linger 2 秒）。sendMessageEnet 的可靠封包等待會放鎖睡 1 ms，
        // 鎖外銷毀的話，它醒來時 host 正在釋放那個封包，free callback 會寫進它的堆疊變數、它也會去碰已釋放的封包。
        // 留在鎖內：等待的人要拿到鎖才會醒，那時 packetFreed 已經設好、peer 也是 NULL。內部執行緒這時都已經 join 完。
        if (peerToDrop != NULL) {
            // Gracefully disconnect to ensure the remote host receives all of our final
            // outbound traffic, including any key up events that might be sent.
            gracefullyDisconnectEnetPeer(hostToDestroy, peerToDrop, CONTROL_STREAM_LINGER_TIMEOUT_SEC * 1000, disconnectData);
        }
        if (hostToDestroy != NULL) {
            enet_host_destroy(hostToDestroy);
        }
        PltUnlockMutex(&enetMutex);
    }
#ifdef VIPLE_MPQUIC
    // §M01-C：開頭清過之後，controlReceiveThread 在被 join 前的最後一輪
    // 可能又把快照設回有效；peer 已銷毀，這裡再清一次。
    enetRttValid = 0;
    enetAckQuietSnap = -1;
#endif

    if (ctlSock != INVALID_SOCKET) {
        closeSocket(ctlSock);
        ctlSock = INVALID_SOCKET;
    }

    return 0;
}

// Called by the input stream to send a packet for Gen 5+ servers
int sendInputPacketOnControlStream(unsigned char* data, int length, uint8_t channelId, uint32_t flags, bool moreData) {
    LC_ASSERT(AppVersionQuad[0] >= 5);

    // Send the input data (no reply expected)
    if (sendMessageAndForget(packetTypes[IDX_INPUT_DATA], length, data, channelId, flags, moreData) == 0) {
        return -1;
    }

    return 0;
}

// Called by the input stream to flush queued packets before a batching wait
void flushInputOnControlStream(void) {
    if (AppVersionQuad[0] >= 5) {
        PltLockMutex(&enetMutex);
        // v1.5.186 Fix J: reconnect wait 銷毀 client 後，
        // inputSendThread 的 mouse batching 可能呼叫 flush。
        if (client) {
            enet_host_flush(client);
        }
        PltUnlockMutex(&enetMutex);
    }
}

#ifdef VIPLE_MPQUIC
// v1.5.186 Fix I: inputSendThread 用來等待 ENet 重連的查詢函數。
// 回傳 true 表示 peer 和 client 都已重建。
bool isEnetConnected(void) {
    bool ret;
    PltLockMutex(&enetMutex);
    ret = (peer != NULL && client != NULL);
    PltUnlockMutex(&enetMutex);
    return ret;
}
#endif

bool isControlDataInTransit(void) {
    bool ret = false;

    PltLockMutex(&enetMutex);
    if (peer != NULL && peer->state == ENET_PEER_STATE_CONNECTED) {
        if (peer->reliableDataInTransit != 0) {
            ret = true;
        }
    }
    PltUnlockMutex(&enetMutex);

    return ret;
}

bool LiGetEstimatedRttInfo(uint32_t* estimatedRtt, uint32_t* estimatedRttVariance) {
#ifdef VIPLE_MPQUIC
    // §M01-C：只讀 controlReceiveThread 寫的快照，完全不碰 peer。
    // 上游下方註解「peer 永不消失」的假設已被 §Q-ENET-RECONNECT 打破
    //（重連會 enet_host_destroy 舊 client）；也刻意不加 enetMutex——呼叫端
    // 在 submitDecodeUnit 路徑上（見 enetRttSnap 的說明）。
    if (!enetRttValid) {
        return false;
    }
    if (estimatedRtt != NULL) {
        *estimatedRtt = enetRttSnap;
    }
    if (estimatedRttVariance != NULL) {
        *estimatedRttVariance = enetRttVarSnap;
    }
    return true;
#else
    bool ret = false;

    // We do not acquire enetMutex here because we're just reading metrics
    // and observing a torn write every once in a while is totally fine.
    // The peer pointer points to memory reserved inside the client object,
    // so it's guaranteed that it will never go away underneath us.
    if (peer != NULL && peer->state == ENET_PEER_STATE_CONNECTED) {
        if (estimatedRtt != NULL) {
            *estimatedRtt = peer->roundTripTime;
        }

        if (estimatedRttVariance != NULL) {
            *estimatedRttVariance = peer->roundTripTimeVariance;
        }

        ret = true;
    }

    return ret;
#endif
}

// Starts the control stream
int startControlStream(void) {
    int err;

    if (AppVersionQuad[0] >= 5) {
        ENetAddress remoteAddress, localAddress;
        ENetEvent event;

        LC_ASSERT(ControlPortNumber != 0);

        enet_address_set_address(&localAddress, (struct sockaddr *)&LocalAddr, AddrLen);
#ifdef __3DS__
        // binding to wildcard port is broken on the 3DS, so we need to define a port manually
        enet_address_set_port(&localAddress, htons(n3ds_udp_port++));
#else
        // VipleStream: if LiHolePunch left us a local port, reuse it so the
        // NAT pinhole opened by the punch covers the ENet control stream.
        // Falls back to wildcard (0) when no punch was performed.
        enet_address_set_port(&localAddress, LocalControlPort);
#endif

        enet_address_set_address(&remoteAddress, (struct sockaddr *)&RemoteAddr, AddrLen);
        enet_address_set_port(&remoteAddress, ControlPortNumber);

        // Create a client
        client = enet_host_create(RemoteAddr.ss_family,
                                  LocalAddr.ss_family != 0 ? &localAddress : NULL,
                                  1, CTRL_CHANNEL_COUNT, 0, 0);
#ifndef __3DS__
        // §REVIEW-1103：打洞留下的埠被別人佔走時不要整場失敗——退回 OS 指派的埠再試一次
        //（只是少了 NAT 洞的好處；重連路徑本來就這樣退）。
        if (client == NULL && LocalControlPort != 0 && LocalAddr.ss_family != 0) {
            Limelog("[VIPLE-NAT] could not bind ENet to hole-punched port %u; retrying with an ephemeral port\n",
                    (unsigned int)LocalControlPort);
            enet_address_set_port(&localAddress, 0);
            client = enet_host_create(RemoteAddr.ss_family, &localAddress,
                                      1, CTRL_CHANNEL_COUNT, 0, 0);
        }
#endif
        if (client == NULL) {
            stopping = true;
            return -1;
        }

        client->intercept = ignoreDisconnectIntercept;

        // Enable high priority QoS marking on control stream traffic
        //
        // NB: It is important to do this before connecting because there's logic in the connect
        // retransmission code to detect QoS-intolerant routes and disable QoS marking for those.
        enet_socket_set_option (client->socket, ENET_SOCKOPT_QOS, 1);

        // Connect to the host
        peer = enet_host_connect(client, &remoteAddress, CTRL_CHANNEL_COUNT, ControlConnectData);
        if (peer == NULL) {
            stopping = true;
            enet_host_destroy(client);
            client = NULL;
            return -1;
        }

        // Wait for the connect to complete
        err = serviceEnetHost(client, &event, CONTROL_STREAM_TIMEOUT_SEC * 1000);
        if (err <= 0 || event.type != ENET_EVENT_TYPE_CONNECT) {
            if (err < 0) {
                Limelog("Failed to establish ENet connection on UDP port %u: error %d\n", ControlPortNumber, LastSocketFail());
            }
            else if (err == 0) {
                Limelog("Failed to establish ENet connection on UDP port %u: timed out\n", ControlPortNumber);
            }
            else {
                Limelog("Failed to establish ENet connection on UDP port %u: unexpected event %d (error: %d)\n", ControlPortNumber, (int)event.type, LastSocketError());
            }

            stopping = true;
            enet_peer_reset(peer);
            peer = NULL;
            enet_host_destroy(client);
            client = NULL;

            if (err == 0) {
                return ETIMEDOUT;
            }
            else if (err > 0 && event.type != ENET_EVENT_TYPE_CONNECT && LastSocketError() == 0) {
                // If we got an unexpected event type and have no other error to return, return the event type
                LC_ASSERT(event.type != ENET_EVENT_TYPE_NONE);
                return event.type != ENET_EVENT_TYPE_NONE ? (int)event.type : LastSocketFail();
            }
            else {
                return LastSocketFail();
            }
        }

        // Ensure the connect verify ACK is sent immediately
        enet_host_flush(client);

#ifdef __3DS__
        // Set the peer timeout to 1 minute and limit backoff to 2x RTT
        // The 3DS can take a bit longer to set up when starting fresh
        enet_peer_timeout(peer, 2, 60000, 60000);
#else
        // Set the peer timeout to 10 seconds and limit backoff to 2x RTT
        enet_peer_timeout(peer, 2, 10000, 10000);
#endif

#ifdef VIPLE_MPQUIC
        // §M01-C：連上當下先填一次 RTT 快照（上游此時就能回 true；之後由
        // controlReceiveThread 主迴圈持續更新）。controlReceiveThread 尚未
        // 建立，這裡是唯一碰 peer 的執行緒。
        enetRttSnap = peer->roundTripTime;
        enetRttVarSnap = peer->roundTripTimeVariance;
        enetRttValid = 1;
#endif

        // §F5：throttle 設定（controlReceiveThread 尚未建立，這裡是
        // 唯一碰 peer 的執行緒；命令會隨 START A 一起 flush 出去）
        configureCtrlThrottle(peer);
    }
    else {
        // NB: Do NOT use ControlPortNumber here. 47995 is correct for these old versions.
        LC_ASSERT(ControlPortNumber == 0);
        ctlSock = connectTcpSocket(&RemoteAddr, AddrLen,
            47995, CONTROL_STREAM_TIMEOUT_SEC);
        if (ctlSock == INVALID_SOCKET) {
            stopping = true;
            return LastSocketFail();
        }

        enableNoDelay(ctlSock);
    }

    err = PltCreateThread("ControlRecv", controlReceiveThreadFunc, NULL, &controlReceiveThread);
    if (err != 0) {
        stopping = true;
        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }
        return err;
    }

    // Send START A
    if (!sendMessageAndDiscardReply(packetTypes[IDX_START_A],
                                    payloadLengths[IDX_START_A],
                                    preconstructedPayloads[IDX_START_A],
                                    CTRL_CHANNEL_GENERIC,
                                    ENET_PACKET_FLAG_RELIABLE,
                                    false)
#ifdef VIPLE_MPQUIC
        // §REVIEW-1118B：送出途中接收執行緒已進重連或已走上斷線收尾，不能當成 START 成功。
        || startupControlFailed || enetReconnectPending || enetReconnecting ||
           disconnectPending || peer == NULL || client == NULL
#endif
        ) {
        Limelog("Start A failed: %d\n", (int)LastSocketError());
        err = LastSocketFail();
        stopping = true;

        if (ctlSock != INVALID_SOCKET) {
            shutdownTcpSocket(ctlSock);
        }
        else {
            ConnectionInterrupted = true;
        }

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }
        return err;
    }

    // Send START B
    if (!sendMessageAndDiscardReply(packetTypes[IDX_START_B],
                                    payloadLengths[IDX_START_B],
                                    preconstructedPayloads[IDX_START_B],
                                    CTRL_CHANNEL_GENERIC,
                                    ENET_PACKET_FLAG_RELIABLE,
                                    false)
#ifdef VIPLE_MPQUIC
        // §REVIEW-1118B：同 START A。兩則都成功之前不把斷線當成已經開流。
        || startupControlFailed || enetReconnectPending || enetReconnecting ||
           disconnectPending || peer == NULL || client == NULL
#endif
        ) {
        Limelog("Start B failed: %d\n", (int)LastSocketError());
        err = LastSocketFail();
        stopping = true;

        if (ctlSock != INVALID_SOCKET) {
            shutdownTcpSocket(ctlSock);
        }
        else {
            ConnectionInterrupted = true;
        }

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }
        return err;
    }

#ifdef VIPLE_MPQUIC
    // §REVIEW-1118B：兩則 START 都已送出且連線還在，之後才允許 QUIC fallback 把控制訊息當成送成功。
    controlStreamStarted = 1;
#endif
    lossStatsExited = false;
    lossStatsJoined = false;
    err = PltCreateThread("LossStats", lossStatsThreadFunc, NULL, &lossStatsThread);
    if (err != 0) {
        stopping = true;

        if (ctlSock != INVALID_SOCKET) {
            shutdownTcpSocket(ctlSock);
        }
        else {
            ConnectionInterrupted = true;
        }

        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);

        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }
        return err;
    }

    err = PltCreateThread("ReqIdrFrame", requestIdrFrameFunc, NULL, &requestIdrFrameThread);
    if (err != 0) {
        stopping = true;

        if (ctlSock != INVALID_SOCKET) {
            shutdownTcpSocket(ctlSock);
        }
        else {
            ConnectionInterrupted = true;
        }

        // §REVIEW-1119：跟 stopControlStream 同一順序。先 join lossStats 時，
        // 接收執行緒可能正在 §LOSSSTATS-RESTART 裡 join 同一條，兩邊互等。
        // 先打斷 lossStats，等接收執行緒結束（它可能剛重建一條）再 join。
        if (!lossStatsJoined) {
            PltInterruptThread(&lossStatsThread);
        }
        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);
        if (!lossStatsJoined) {
            PltInterruptThread(&lossStatsThread);
            PltJoinThread(&lossStatsThread);
        }

        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }

        return err;
    }

    err = PltCreateThread("CtrlAsyncCb", asyncCallbackThreadFunc, NULL, &asyncCallbackThread);
    if (err != 0) {
        stopping = true;
        PltSetEvent(&idrFrameRequiredEvent);

        if (ctlSock != INVALID_SOCKET) {
            shutdownTcpSocket(ctlSock);
        }
        else {
            ConnectionInterrupted = true;
        }

        // §REVIEW-1119：跟 stopControlStream 同一順序。先 join lossStats 時，
        // 接收執行緒可能正在 §LOSSSTATS-RESTART 裡 join 同一條，兩邊互等。
        // 先打斷 lossStats，等接收執行緒結束（它可能剛重建一條）再 join。
        if (!lossStatsJoined) {
            PltInterruptThread(&lossStatsThread);
        }
        PltInterruptThread(&controlReceiveThread);
        PltJoinThread(&controlReceiveThread);
        if (!lossStatsJoined) {
            PltInterruptThread(&lossStatsThread);
            PltJoinThread(&lossStatsThread);
        }

        PltInterruptThread(&requestIdrFrameThread);
        PltJoinThread(&requestIdrFrameThread);

        if (ctlSock != INVALID_SOCKET) {
            closeSocket(ctlSock);
            ctlSock = INVALID_SOCKET;
        }
        else {
            // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
            if (peer != NULL) {
                enet_peer_disconnect_now(peer, 0);
                peer = NULL;
            }
            if (client != NULL) {
                enet_host_destroy(client);
                client = NULL;
            }
        }

        return err;
    }

    // Only create the reference frame invalidation thread if RFI is enabled
    if (isReferenceFrameInvalidationEnabled()) {
        err = PltCreateThread("InvRefFrames", referenceFrameControlFunc, NULL, &invalidateRefFramesThread);
        if (err != 0) {
            stopping = true;
            PltSetEvent(&idrFrameRequiredEvent);
            LbqSignalQueueShutdown(&asyncCallbackQueue);

            if (ctlSock != INVALID_SOCKET) {
                shutdownTcpSocket(ctlSock);
            }
            else {
                ConnectionInterrupted = true;
            }

            // §REVIEW-1119：跟 stopControlStream 同一順序。先 join lossStats 時，
            // 接收執行緒可能正在 §LOSSSTATS-RESTART 裡 join 同一條，兩邊互等。
            // 先打斷 lossStats，等接收執行緒結束（它可能剛重建一條）再 join。
            if (!lossStatsJoined) {
                PltInterruptThread(&lossStatsThread);
            }
            PltInterruptThread(&controlReceiveThread);
            PltJoinThread(&controlReceiveThread);
            if (!lossStatsJoined) {
                PltInterruptThread(&lossStatsThread);
                PltJoinThread(&lossStatsThread);
            }

            PltInterruptThread(&requestIdrFrameThread);
            PltJoinThread(&requestIdrFrameThread);

            PltInterruptThread(&asyncCallbackThread);
            PltJoinThread(&asyncCallbackThread);

            if (ctlSock != INVALID_SOCKET) {
                closeSocket(ctlSock);
                ctlSock = INVALID_SOCKET;
            }
            else {
                // §REVIEW-1118：重連迴圈可能已把 peer／client 清成 NULL（接收執行緒已 join）。再解參考會崩潰。
                if (peer != NULL) {
                    enet_peer_disconnect_now(peer, 0);
                    peer = NULL;
                }
                if (client != NULL) {
                    enet_host_destroy(client);
                    client = NULL;
                }
            }

            return err;
        }
    }

    // §VR：其餘執行緒都成功之後才建立（失敗路徑因此不用管它）。建立失敗時
    // vrRecoveryReportLoss 會退回同步送 LOSS，功能不受影響。
    if (VrFlags & VIPLE_VR_SF_ENABLED) {
        // §REVIEW-1119：先在鎖內把旗標設上，並等 lossStats 的代跑離開，再建立 VrSend。
        // 反過來的話，VrSend 一跑起來 lossStats 還在 vrSendTick 裡，兩邊同時改 vrFbPending*。
        PltLockMutex(&vrRecMutex);
        vrSendThreadStarted = true;
        while (vrSendFallbackBusy) {
            PltUnlockMutex(&vrRecMutex);
            PltSleepMs(1);
            PltLockMutex(&vrRecMutex);
        }
        PltUnlockMutex(&vrRecMutex);
        if (PltCreateThread("VrSend", vrSendThreadFunc, NULL, &vrSendThread) != 0) {
            PltLockMutex(&vrRecMutex);
            vrSendThreadStarted = false;
            PltUnlockMutex(&vrRecMutex);
            Limelog("[VIPLE-VR-LOSS] failed to create VrSend thread — LOSS will be sent synchronously\n");
        }
    }

    // §REVIEW-1119：ENet 與附屬執行緒都起來之後才開閘門。失敗收尾會銷毀 peer，
    // 閘門維持關閉，XR 與 FPS 請求進不了 sendMessageEnet。
    vrApiReady = true;
    return 0;
}

bool LiGetCurrentHostDisplayHdrMode(void) {
    return hdrEnabled;
}

// §LOGFIX-1215 LD-038／LD-007：見 Limelight.h
int LiGetAudioHeartbeatClass(void) {
    return audioHbClass;
}

// §SRV-LIMIT：見 Limelight.h
int LiGetServerCaptureStatus(uint32_t* ageMs, int* newFpsX10, int* sentFpsX10) {
    const uint32_t packed = serverCapturePacked;
    VIPLE_ACQUIRE_FENCE();
    if (packed == 0) {
        return -1;
    }
    if (ageMs != NULL) {
        *ageMs = (uint32_t)PltGetMillis() - serverCaptureAtMs;
    }
    if (newFpsX10 != NULL) {
        *newFpsX10 = (int)((packed >> 4) & 0x3FFF);
    }
    if (sentFpsX10 != NULL) {
        *sentFpsX10 = (int)(packed >> 18);
    }
    return (int)(packed & 0xF);
}

// §BROWSER-CURSOR：見 Limelight.h
int LiGetServerCursorState(void) {
    return serverCursorState;
}

int LiGetServerAudioStatus(uint32_t* seq) {
    // §REVIEW-1215 R089：不修——回傳的狀態可能比 seq 新一版（兩次讀之間剛好有更新），呼叫端下一輪會把同一個狀態
    // 再報一次，不會漏報。要讓兩者同版得把寫端改成奇偶 seqlock，seq 的數值意義會變；多印一行不值得動它。
    if (seq != NULL) {
        *seq = serverAudioStatusSeq;
        VIPLE_ACQUIRE_FENCE();  // 看到新的 seq 之後讀到的狀態不會比它舊
    }
    return serverAudioStatus;
}

// §HOTSPOT-ADAPT：見 Limelight.h
int LiGetVrHotspotStatus(VIPLE_VR_TLV_HOTSPOT_STATUS* status, uint32_t* seq) {
    int tries;
    for (tries = 0; tries < 8; tries++) {
        uint32_t before = hotspotStatusSeq;
        uint32_t words[3];
        VIPLE_ACQUIRE_FENCE();  // §REVIEW-1120：先讀 seq 再讀內容（arm64 的 load-load 可以重排）
        words[0] = hotspotStatusWords[0];
        words[1] = hotspotStatusWords[1];
        words[2] = hotspotStatusWords[2];
        VIPLE_ACQUIRE_FENCE();  // 內容讀完才重讀 seq
        if ((before & 1) == 0 && before == hotspotStatusSeq) {
            VIPLE_VR_TLV_HOTSPOT_STATUS st;
            if (before == 0) {
                return -1;
            }
            memcpy(&st, words, sizeof(st));
            if (status != NULL) {
                *status = st;
            }
            if (seq != NULL) {
                *seq = before / 2;
            }
            return st.state;
        }
    }
    return -1;  // 一直撞到寫入（不該發生）：這一輪當作沒有，下一輪再讀
}

bool LiGetHdrMetadata(PSS_HDR_METADATA metadata) {
    if (!IS_SUNSHINE() || !hdrEnabled || metadata == NULL) {
        return false;
    }

    *metadata = hdrMetadata;
    return true;
}
