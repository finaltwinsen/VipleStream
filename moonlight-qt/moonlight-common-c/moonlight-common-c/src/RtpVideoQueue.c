#include "Limelight-internal.h"
#include "rswrapper.h"
#include "VrMultiLink.h"

#if defined(LC_DEBUG) && !defined(LC_FUZZING)
// This enables FEC validation mode with a synthetic drop
// and recovered packet checks vs the original input. It
// is on by default for debug builds.
#define FEC_VALIDATION_MODE
#define FEC_VERBOSE
#endif

// VipleStream: Reduced from 5 minutes to 60 seconds.
// VPN connections (Tailscale, WireGuard) have frequent OOS packets;
// 5-minute cooldown effectively disables speculative RFI for the entire session.
#define SPECULATIVE_RFI_COOLDOWN_PERIOD_US 60000000

// RTP packets use a 90 KHz presentation timestamp clock
#define PTS_DIVISOR 90

// §IDR-RETRY-OPEN：VideoDepacketizer.c 註冊的開場關鍵幀計時檢查（收包逾時與封包到達時各叫一次）。
// 用函式指標而不是直接呼叫，讓只連 RtpVideoQueue.c 的模擬器／測試不用另外提供替身。
// gotPacket＝這次是因為收到影像封包才叫的（false＝逾時）。
static void (*g_openingPollHook)(bool gotPacket);
void RtpvSetOpeningPollHook(void (*hook)(bool gotPacket)) {
    g_openingPollHook = hook;
}

// §ABR-ADAPT ────────────────────────────────────────────────────────────────
// 收齊的幀記在 queue->fb，VrSend 用 rtpvTakeFrameFeedback 取走。RTP 接收執行緒寫、VrSend 讀。
// 進行中的累計（first／last／bytes／seen）只有接收執行緒碰，不加鎖；ring 與 dropped 才用 fbLock。
// 鎖是檔案範圍的：RtpvInitializeQueue 會把整個 queue memset 掉（watchdog），鎖不能放在 struct 裡。
// 桌面 session（沒設 VIPLE_VR_SF_ENABLED）在函式入口就返回，不讀時鐘、不加鎖。

VIPLE_VR_STATIC_ASSERT(RTPV_FB_CAP == 64, fb_cap_64);
VIPLE_VR_STATIC_ASSERT(RTPV_FB_SEEN_BITS == 4096, fb_seen_4096);
VIPLE_VR_STATIC_ASSERT((RTPV_FB_SEEN_BITS & (RTPV_FB_SEEN_BITS - 1)) == 0, fb_seen_pow2);

static PLT_MUTEX fbLock;
static bool fbLockReady;
static PRTP_VIDEO_QUEUE fbQueue;

static void fbEnsureLock(void) {
    if (!fbLockReady) {
        if (PltCreateMutex(&fbLock) == 0) {
            fbLockReady = true;
        }
    }
}

// 這一幀已經見過這個 RTP 序號（多連線的第二份，或佇列拒收之後又碰到的同一份）。true＝這次才第一次看到。
static bool fbMarkNew(PRTP_VIDEO_QUEUE q, uint16_t seq) {
    unsigned bit = (unsigned)seq & (RTPV_FB_SEEN_BITS - 1);
    unsigned mask = 1u << (bit & 7);
    uint8_t* cell = &q->fb.seen[bit >> 3];

    if (*cell & mask) {
        return false;
    }
    *cell = (uint8_t)(*cell | mask);
    return true;
}

// grace 放行用開始延後的時刻。多連線從等待環交出來的封包用當初到達的時刻（mlMeasRxUs）。其餘才讀時鐘。
static uint64_t fbRxUs(PRTP_VIDEO_QUEUE q) {
    if (q->fb.useForceRx) {
        return q->fb.forceRxUs;
    }
    if (q->mlMeasRxUs != 0) {
        return q->mlMeasRxUs;
    }
    return PltGetMicroseconds();
}

static void fbTouch(PRTP_VIDEO_QUEUE q, uint64_t rxUs, uint32_t payload) {
    if (rxUs < q->fb.firstUs) {
        q->fb.firstUs = rxUs;
    }
    if (rxUs > q->fb.lastUs) {
        q->fb.lastUs = rxUs;
    }
    if (payload > UINT32_MAX - q->fb.bytes) {
        q->fb.bytes = UINT32_MAX;
    }
    else {
        q->fb.bytes += payload;
    }
}

static void fbBegin(PRTP_VIDEO_QUEUE q, uint32_t frame, uint16_t seq, uint32_t payload, uint64_t rxUs) {
    memset(q->fb.seen, 0, sizeof(q->fb.seen));
    q->fb.active = true;
    q->fb.pushed = false;
    q->fb.frame = frame;
    q->fb.gen++;
    if (q->fb.gen == 0) {
        q->fb.gen = 1;
    }
    q->fb.firstUs = rxUs;
    q->fb.lastUs = rxUs;
    q->fb.bytes = payload;
    q->fb.slot = -1;
    fbMarkNew(q, seq);
}

// 幀已經推進環之後才到的封包（多半是尾端 FEC）：格子還在、而且沒被覆寫，才補時間與位元組。
static void fbPatchSlot(PRTP_VIDEO_QUEUE q) {
    int idx;
    uint32_t gen, frame, bytes;
    uint64_t firstUs, lastUs;

    if (!q->fb.pushed || !fbLockReady) {
        return;
    }
    idx = q->fb.slot;
    gen = q->fb.gen;
    frame = q->fb.frame;
    bytes = q->fb.bytes;
    firstUs = q->fb.firstUs;
    lastUs = q->fb.lastUs;
    PltLockMutex(&fbLock);
    if (fbQueue == q && idx >= 0 && idx < RTPV_FB_CAP) {
        RTPV_FB_SLOT* s = &q->fb.ring[idx];
        if (s->gen == gen && s->frame == frame) {
            s->firstUs = firstUs;
            s->lastUs = lastUs;
            s->bytes = bytes;
        }
    }
    PltUnlockMutex(&fbLock);
}

static void fbDropFrames(PRTP_VIDEO_QUEUE q, uint32_t n) {
    uint32_t sum;

    if (n == 0 || (VrFlags & VIPLE_VR_SF_ENABLED) == 0 || !fbLockReady) {
        return;
    }
    PltLockMutex(&fbLock);
    if (fbQueue == q) {
        sum = (uint32_t)q->fb.dropped + n;
        q->fb.dropped = sum > 0xFFFFu ? (uint16_t)0xFFFF : (uint16_t)sum;
    }
    PltUnlockMutex(&fbLock);
}

// 還沒交出的這一幀不要進環。已經推進環的（等尾端 FEC）留著。
static void fbAbandon(PRTP_VIDEO_QUEUE q) {
    if (!q->fb.active || q->fb.pushed) {
        return;
    }
    q->fb.active = false;
}

// [from, until) 有幾幀要算進 dropped。handedOver＝from 那一幀已經交出，不要再算一次。超過 4096 夾住（幀號毒化）。
static uint32_t fbSpan(uint32_t fromInclusive, uint32_t untilExclusive, bool handedOver) {
    uint32_t n;

    if (untilExclusive <= fromInclusive) {
        return 0;
    }
    n = untilExclusive - fromInclusive;
    if (handedOver && n > 0) {
        n--;
    }
    if (n > 4096u) {
        n = 4096u;
    }
    return n;
}

static void fbOnAccepted(PRTP_VIDEO_QUEUE q, uint32_t frame, uint16_t seq, uint32_t payload) {
    uint64_t rxUs;

    if ((VrFlags & VIPLE_VR_SF_ENABLED) == 0) {
        return;
    }
    if (q->fb.active && q->fb.frame == frame) {
        if (!fbMarkNew(q, seq)) {
            return;
        }
        fbTouch(q, fbRxUs(q), payload);
        if (q->fb.pushed) {
            fbPatchSlot(q);
        }
        return;
    }
    // 上一幀還在記、卻沒交出就換幀：安全網，正常路徑會先 fbAbandon，這裡不會再算到。
    if (q->fb.active && !q->fb.pushed) {
        fbDropFrames(q, 1);
        q->fb.active = false;
    }
    rxUs = fbRxUs(q);
    fbBegin(q, frame, seq, payload, rxUs);
}

// 佇列拒收、但屬於正在記的那一幀（幀已交出後的尾端 FEC、或同一個 block 裡序號落後的那一份）。
static void fbOnLate(PRTP_VIDEO_QUEUE q, uint32_t frame, uint16_t seq, uint32_t payload) {
    if ((VrFlags & VIPLE_VR_SF_ENABLED) == 0) {
        return;
    }
    if (!q->fb.active || q->fb.frame != frame) {
        return;
    }
    if (!fbMarkNew(q, seq)) {
        return;
    }
    fbTouch(q, fbRxUs(q), payload);
    if (q->fb.pushed) {
        fbPatchSlot(q);
    }
}

static uint32_t fbPayloadLen(int length, int dataOffset) {
    if (length <= dataOffset) {
        return 0;
    }
    return (uint32_t)(length - dataOffset);
}

// 交給解碼器的那一刻推進環。同一幀只推一次；之後的尾端封包走 fbPatchSlot。
static void fbPush(PRTP_VIDEO_QUEUE q) {
    RTPV_FB_SLOT slot;
    int idx;

    if ((VrFlags & VIPLE_VR_SF_ENABLED) == 0 || !q->fb.active || q->fb.pushed || !fbLockReady) {
        return;
    }
    slot.frame = q->fb.frame;
    slot.gen = q->fb.gen;
    slot.firstUs = q->fb.firstUs;
    slot.lastUs = q->fb.lastUs;
    slot.bytes = q->fb.bytes;
    PltLockMutex(&fbLock);
    if (fbQueue == q) {
        if (q->fb.count == RTPV_FB_CAP) {
            q->fb.head = (uint8_t)((q->fb.head + 1) % RTPV_FB_CAP);
            q->fb.count--;
        }
        idx = (q->fb.head + q->fb.count) % RTPV_FB_CAP;
        q->fb.ring[idx] = slot;
        q->fb.count++;
        q->fb.slot = idx;
        q->fb.pushed = true;
    }
    PltUnlockMutex(&fbLock);
}

// 桌面 session 連函式都不呼叫。尾端 FEC 被拒收是常態，不能每包多付一次 call。
#define FB_ON_ACCEPTED(q, frame, seq, payload) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) fbOnAccepted((q), (frame), (seq), (payload)); } while (0)
#define FB_ON_LATE(q, frame, seq, payload) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) fbOnLate((q), (frame), (seq), (payload)); } while (0)
#define FB_PUSH(q) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) fbPush((q)); } while (0)

int rtpvTakeFrameFeedback(VIPLE_VR_FRAME_FEEDBACK_REC* out, int maxRecs,
                          uint32_t* baseFrame, uint32_t* baseTimeUs, uint16_t* dropped) {
    PRTP_VIDEO_QUEUE q;
    int i, n;
    uint32_t bFrame;
    uint64_t bLast;

    if (out == NULL || maxRecs <= 0 || baseFrame == NULL || baseTimeUs == NULL || dropped == NULL) {
        return 0;
    }
    *dropped = 0;
    if (!fbLockReady) {
        return 0;
    }
    PltLockMutex(&fbLock);
    q = fbQueue;
    if (q == NULL || q->fb.count == 0) {
        PltUnlockMutex(&fbLock);
        return 0;
    }
    n = maxRecs;
    if (n > (int)q->fb.count) {
        n = (int)q->fb.count;
    }
    bFrame = q->fb.ring[q->fb.head].frame;
    bLast = q->fb.ring[q->fb.head].lastUs;
    *baseFrame = bFrame;
    *baseTimeUs = (uint32_t)bLast;
    for (i = 0; i < n; i++) {
        RTPV_FB_SLOT* s = &q->fb.ring[(q->fb.head + i) % RTPV_FB_CAP];
        uint32_t dFrame = s->frame - bFrame;
        uint64_t spread = s->lastUs >= s->firstUs ? s->lastUs - s->firstUs : 0;
        uint64_t off = s->lastUs - bLast;

        out[i].frameDelta = dFrame > 0xFFFFu ? (uint16_t)0xFFFF : (uint16_t)dFrame;
        out[i].spreadUs = spread > 0xFFFFu ? (uint16_t)0xFFFF : (uint16_t)spread;
        out[i].lastArrOffUs = (uint32_t)off;
        out[i].bytes = s->bytes;
    }
    q->fb.head = (uint8_t)((q->fb.head + n) % RTPV_FB_CAP);
    q->fb.count = (uint8_t)(q->fb.count - n);
    *dropped = q->fb.dropped;
    q->fb.dropped = 0;
    PltUnlockMutex(&fbLock);
    return n;
}

// §PERF-1113 A32 ────────────────────────────────────────────────────────────
// 逐幀的丟失行（這裡的 Unrecoverable frame、VideoDepacketizer 的 Network dropped）在路徑劣化時每秒幾十行：頭盔的 log
// 一小時內寫滿，每一行還在接收執行緒上付一次 log 的成本。行數用 token bucket 限流（一口氣 20 行、之後每秒 5 行）；
// 事件照數，每 10 秒由 [VIPLE-VIDEO] loss 10s 帶出，被壓掉的行數也在那一行。
// 狀態是檔案範圍的：看門狗的 RtpvInitializeQueue 會把整個 queue memset 掉，放在 struct 裡等於每秒補滿。
// 只有影像接收執行緒會碰（RtpvShutdownFeedback 在它結束之後才呼叫），不加鎖。
// 不為了限流多讀時鐘：時刻用佇列本來就讀過的（block 第一個封包到達的時刻）；0＝沒有時刻，只扣不補。
#define RTPV_LL_BURST 20u
#define RTPV_LL_REFILL_US 200000u     // 每 200 ms 補一行＝每秒 5 行
#define RTPV_LL_WINDOW_US 10000000u

static struct {
    bool primed;                // 第一次用到時補滿
    uint32_t tokens;
    uint64_t refillUs;          // 上一次補的時刻
    uint64_t windowUs;          // 這一窗第一個事件的時刻（0＝還沒有帶時刻的事件）
    uint64_t lastUs;            // 最近一個事件的時刻
    uint32_t unrecFrame;        // 單一 block 的幀收到的不夠
    uint32_t unrecBlock;        // 多 block 的幀，其中一個 block 收到的不夠
    uint32_t unrecLostBlocks;   // 前面的 block 整個沒到
    uint32_t parityZero;        // unrecFrame 裡 parity 一個都沒到的
    uint32_t shardsHave;        // unrecFrame 各次收到的 shard 數合計（data＋parity）
    uint32_t shardsNeed;        // 同上，還原需要的 shard 數合計
    uint32_t minPct;            // unrecFrame 裡收到比例最低的一次（%）
    uint32_t dropEvents;        // Network dropped 的次數
    uint32_t dropFrames;        // 與幀數
    uint32_t recBlocks;         // 靠 FEC 救回來的 block 數（沒有逐筆行，只進彙總）
    uint32_t recShards;         // 與補回的 data shard 數
    uint32_t lines;             // 這一窗印出的逐筆行
    uint32_t suppressed;        // 被壓掉的
} ll;

// 印這一窗的彙總並開新的一窗（token 不動）。沒有事件就不印
static void llSummary(uint64_t nowUs, bool final) {
    const uint32_t unrec = ll.unrecFrame + ll.unrecBlock + ll.unrecLostBlocks;

    if (unrec != 0 || ll.dropEvents != 0 || ll.recBlocks != 0) {
        const uint32_t secs = ll.windowUs != 0 && nowUs > ll.windowUs ? (uint32_t)((nowUs - ll.windowUs + 500000u) / 1000000u) : 0;

        Limelog("[VIPLE-VIDEO] loss 10s: secs=%u unrecoverable=%u (frame=%u block=%u lostBlocks=%u) shards=%u/%u minPct=%u parity0=%u "
                "netDropped=%u/%u lines=%u suppressed=%u recovered=%u/%u%s\n",
                secs, unrec, ll.unrecFrame, ll.unrecBlock, ll.unrecLostBlocks, ll.shardsHave, ll.shardsNeed,
                ll.unrecFrame != 0 ? ll.minPct : 100u, ll.parityZero, ll.dropFrames, ll.dropEvents, ll.lines, ll.suppressed,
                ll.recBlocks, ll.recShards,
                final ? " (final)" : "");
    }
    ll.windowUs = 0;
    ll.lastUs = 0;
    ll.unrecFrame = ll.unrecBlock = ll.unrecLostBlocks = 0;
    ll.parityZero = ll.shardsHave = ll.shardsNeed = ll.minPct = 0;
    ll.dropEvents = ll.dropFrames = 0;
    ll.recBlocks = ll.recShards = 0;
    ll.lines = ll.suppressed = 0;
}

// 這一窗滿 10 秒就印。事件進來之前、每個 block 開始時各看一次（丟失停了也要印得出來）
static void llRoll(uint64_t nowUs) {
    if (ll.windowUs != 0 && nowUs > ll.windowUs && nowUs - ll.windowUs >= RTPV_LL_WINDOW_US) {
        llSummary(nowUs, false);
    }
}

// 一個事件的逐筆行能不能印（呼叫端已經把事件記進這一窗）
static bool llTake(uint64_t nowUs) {
    if (!ll.primed) {
        ll.primed = true;
        ll.tokens = RTPV_LL_BURST;
        ll.refillUs = nowUs;
    }
    else if (nowUs != 0) {
        if (ll.refillUs == 0) {
            ll.refillUs = nowUs;  // 之前沒有時刻（佇列剛被看門狗重設）：從這裡起算，不補
        }
        else if (nowUs > ll.refillUs) {
            const uint64_t n = (nowUs - ll.refillUs) / RTPV_LL_REFILL_US;
            if (n != 0) {
                ll.tokens = n >= RTPV_LL_BURST - ll.tokens ? RTPV_LL_BURST : ll.tokens + (uint32_t)n;
                ll.refillUs += n * RTPV_LL_REFILL_US;
            }
        }
    }
    if (nowUs != 0) {
        if (ll.windowUs == 0) {
            ll.windowUs = nowUs;
        }
        ll.lastUs = nowUs;
    }
    if (ll.tokens != 0) {
        ll.tokens--;
        ll.lines++;
        return true;
    }
    ll.suppressed++;
    return false;
}

// 一個 block 靠 FEC 救回來了（shards＝補回幾個 data shard）。只記進彙總：沒有這個數字時，log 看得到掉了什麼，
// 看不出 FEC 有沒有在救
static void llNoteRecovered(PRTP_VIDEO_QUEUE queue, uint32_t shards) {
    const uint64_t nowUs = queue->bufferFirstRecvTimeUs;

    llRoll(nowUs);
    ll.recBlocks++;
    ll.recShards += shards;
    if (nowUs != 0) {
        if (ll.windowUs == 0) {
            ll.windowUs = nowUs;
        }
        ll.lastUs = nowUs;
    }
}

// 佇列放棄了正在等的對象。kind：0＝單一 block 的幀、1＝多 block 幀的其中一個 block、2＝前面的 block 整個沒到。
// 要在佇列清掉收到的封包數之前呼叫。回傳 true＝這一筆的 Unrecoverable 行可以印
static bool llNoteUnrecoverable(PRTP_VIDEO_QUEUE queue, int kind) {
    const uint64_t nowUs = queue->bufferFirstRecvTimeUs;

    llRoll(nowUs);
    if (kind == 0) {
        // 這三個數字與那一行印的相同（分析腳本原本逐行算的 FEC shard 到達率改由彙總行算）
        const uint32_t have = queue->pendingFecBlockList.count;
        const uint32_t need = queue->bufferDataPackets;
        const uint32_t pct = need != 0 ? (uint32_t)((uint64_t)have * 100u / need) : 100u;

        if (ll.unrecFrame == 0 || pct < ll.minPct) {
            ll.minPct = pct;
        }
        ll.unrecFrame++;
        ll.shardsHave += have;
        ll.shardsNeed += need;
        if (queue->receivedParityPackets == 0) {
            ll.parityZero++;
        }
    }
    else if (kind == 1) {
        ll.unrecBlock++;
    }
    else {
        ll.unrecLostBlocks++;
    }
    return llTake(nowUs);
}

// VideoDepacketizer 的「Network dropped」行（frames＝這一次跳過幾幀；nowUs＝這一幀第一個封包到達的時刻，和上面同一個時鐘）。
// 回傳 true＝這一行可以印。原型在 Limelight-internal.h
bool RtpvLossLogDropped(uint32_t frames, uint64_t nowUs) {
    llRoll(nowUs);
    ll.dropEvents++;
    ll.dropFrames = frames > UINT32_MAX - ll.dropFrames ? UINT32_MAX : ll.dropFrames + frames;
    return llTake(nowUs);
}

// §PERF-1113 A48（量測）─────────────────────────────────────────────────────
// 只有一條連線在送影像的 VR session：救不回來的、與靠 FEC 還原的 block，缺的 data shard 落在哪裡、空白多長，每 10 秒印成
// [VIPLE-VR-FECGAP]。要回答的是「parity 晚一點送（§VR-FEC-SPREAD）值不值得做」：救不回來的 block 若多半是 data 尾段
// 連同後面的 parity 一起不見、或整幀整個 block 都沒到，延後才有用；缺在中段、parity 有到只是不夠的，延後沒有幫助。
// 只記帳，不影響任何判斷。狀態是檔案範圍的（理由同上面的 ll），只有影像接收執行緒會碰。
// 不多讀時鐘：時刻用 §ABR-ADAPT 替每個收下的封包記的（fb.lastUs，VR session 才有——量測也只在 VR session 做）。
#define RTPV_GS_WINDOW_US 10000000u
#define RTPV_GS_MAX_SHARDS 256u       // have 記得下的 block 大小（RS 的上限是 255）；更大的 block 不看

static struct {
    // 正在看的 block（佇列正在等的那一個）
    bool valid;
    bool fits;                  // have 記得下這個 block、而且可信（太大的、被佇列重設打斷的只記時刻，不分類）
    bool dual;                  // 期間有兩條以上的連線在送影像：不計
    uint8_t block;
    uint32_t frame;
    uint32_t data;              // data shard 數
    uint32_t total;             // data＋parity
    uint32_t top;               // 收到的最大 shard 序號
    uint32_t holeMaxUs;         // block 內跨過缺口的到達間隔（缺口前後兩個收到的封包隔多久），最大的一次
    uint64_t lastRxUs;          // 這個 block 最近一個收下的封包到達的時刻（0＝沒有時刻）
    uint8_t have[RTPV_GS_MAX_SHARDS / 8];
    // 不分 block
    uint64_t prevRxUs;          // 最近一個收下的封包到達的時刻
    uint64_t blackoutFromUs;    // 一段丟失之前最後一個收下的封包的時刻（0＝沒有待量的）
    // 10 秒統計
    uint64_t logUs;
    uint32_t failed;            // 救不回來的 block（收到一部分）
    uint32_t failedPos[5];      // 缺的 data shard 在哪裡：頭／中／尾（各只有一段）、不只一段、全部
    uint32_t failedIntoParity;  // 其中：最後一個 data 與第一個 parity 都沒到（缺口從 data 尾段連進 parity 區）
    uint32_t failedParity0;     // 其中：parity 一個都沒到
    uint32_t recovered;         // 靠 FEC 還原的 block
    uint32_t recoveredPos[5];
    uint32_t recoveredShards;   // 還原的 data shard 數合計
    uint32_t recoveredMax;      // 與最多的一次
    uint32_t wholeFrames;       // 一個封包都沒到的幀
    uint32_t wholeBlocks;       // 整個沒到的 block（同一幀的其他 block 有到）
    uint32_t hole[6];           // holeMaxUs：≤1／≤2／≤4／≤8／≤16／>16 ms（每個 failed／recovered 的 block 一筆）
    uint32_t blackout[6];       // 一段丟失之後第一個收下的封包，距離丟失之前最後一個多久：≤4／≤8／≤16／≤32／≤64／>64 ms
} gs;

static bool gsSingle(PRTP_VIDEO_QUEUE q) {
    return (q->mlCarryMask & (q->mlCarryMask - 1)) == 0;
}

static bool gsHave(uint32_t idx) {
    return (gs.have[idx >> 3] & (1u << (idx & 7))) != 0;
}

// 第一格的上限是 firstEdgeUs，之後每格加倍，共 6 格
static unsigned gsBucket(uint64_t us, uint32_t firstEdgeUs) {
    uint64_t edge = firstEdgeUs;
    unsigned b = 0;

    while (b < 5 && us > edge) {
        edge <<= 1;
        b++;
    }
    return b;
}

static void gsLog(bool final) {
    if (gs.failed + gs.recovered + gs.wholeFrames + gs.wholeBlocks != 0) {
        Limelog("[VIPLE-VR-FECGAP] 10s: failed=%u (head=%u mid=%u tail=%u multi=%u all=%u | intoParity=%u parity0=%u) "
                "recovered=%u (head=%u mid=%u tail=%u multi=%u all=%u | shards=%u max=%u) wholeFrames=%u wholeBlocks=%u "
                "| holeMs le1=%u le2=%u le4=%u le8=%u le16=%u gt16=%u | blackoutMs le4=%u le8=%u le16=%u le32=%u le64=%u gt64=%u%s\n",
                gs.failed, gs.failedPos[0], gs.failedPos[1], gs.failedPos[2], gs.failedPos[3], gs.failedPos[4],
                gs.failedIntoParity, gs.failedParity0,
                gs.recovered, gs.recoveredPos[0], gs.recoveredPos[1], gs.recoveredPos[2], gs.recoveredPos[3], gs.recoveredPos[4],
                gs.recoveredShards, gs.recoveredMax, gs.wholeFrames, gs.wholeBlocks,
                gs.hole[0], gs.hole[1], gs.hole[2], gs.hole[3], gs.hole[4], gs.hole[5],
                gs.blackout[0], gs.blackout[1], gs.blackout[2], gs.blackout[3], gs.blackout[4], gs.blackout[5],
                final ? " (final)" : "");
    }
    gs.failed = gs.failedIntoParity = gs.failedParity0 = 0;
    gs.recovered = gs.recoveredShards = gs.recoveredMax = 0;
    gs.wholeFrames = gs.wholeBlocks = 0;
    memset(gs.failedPos, 0, sizeof(gs.failedPos));
    memset(gs.recoveredPos, 0, sizeof(gs.recoveredPos));
    memset(gs.hole, 0, sizeof(gs.hole));
    memset(gs.blackout, 0, sizeof(gs.blackout));
}

// 佇列正在等的 block 收下一個封包（idx＝它在 block 裡的序號）。要在 FB_ON_ACCEPTED 之後呼叫：時刻取自 fb
static void gsOnAccepted(PRTP_VIDEO_QUEUE q, uint32_t idx) {
    const uint64_t rxUs = q->fb.active && q->fb.frame == q->currentFrameNumber ? q->fb.lastUs : 0;

    if (!gs.valid || gs.frame != q->currentFrameNumber || gs.block != q->multiFecCurrentBlockNumber) {
        // 換了一個 block：先收尾（10 秒行、待量的那一段丟失），再開始看這一個
        const uint32_t total = q->bufferDataPackets + q->bufferParityPackets;

        if (rxUs != 0) {
            if (gs.logUs == 0) {
                gs.logUs = rxUs;
            }
            else if (rxUs > gs.logUs && rxUs - gs.logUs >= RTPV_GS_WINDOW_US) {
                gsLog(false);
                gs.logUs = rxUs;
            }
            if (gs.blackoutFromUs != 0) {
                if (rxUs > gs.blackoutFromUs) {
                    gs.blackout[gsBucket(rxUs - gs.blackoutFromUs, 4000)]++;
                }
                gs.blackoutFromUs = 0;
            }
            gs.prevRxUs = rxUs;
        }
        gs.valid = true;
        gs.fits = total != 0 && total <= RTPV_GS_MAX_SHARDS && idx < total;
        gs.dual = !gsSingle(q);
        gs.block = q->multiFecCurrentBlockNumber;
        gs.frame = q->currentFrameNumber;
        gs.data = q->bufferDataPackets;
        gs.total = total;
        gs.top = idx;
        gs.holeMaxUs = 0;
        gs.lastRxUs = rxUs;
        memset(gs.have, 0, sizeof(gs.have));
        if (gs.fits) {
            gs.have[idx >> 3] |= (uint8_t)(1u << (idx & 7));
        }
        return;
    }
    if (!gsSingle(q)) {
        gs.dual = true;
    }
    if (gs.fits && idx < gs.total) {
        if (idx > gs.top) {
            if (idx > gs.top + 1 && rxUs > gs.lastRxUs && gs.lastRxUs != 0) {
                const uint64_t d = rxUs - gs.lastRxUs;
                if (d > gs.holeMaxUs) {
                    gs.holeMaxUs = d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
                }
            }
            gs.top = idx;
        }
        gs.have[idx >> 3] |= (uint8_t)(1u << (idx & 7));
    }
    if (rxUs != 0) {
        gs.lastRxUs = rxUs;
        gs.prevRxUs = rxUs;
    }
}

// 佇列正在等的 block 結束了：done＝收齊（true）或放棄（false）。要在佇列清掉它的封包、換對象之前呼叫
static void gsOnBlockEnd(PRTP_VIDEO_QUEUE q, bool done) {
    uint32_t lost = 0, runs = 0, first = 0, last = 0, i;
    unsigned pos;

    if (!gs.valid || gs.frame != q->currentFrameNumber || gs.block != q->multiFecCurrentBlockNumber) {
        gs.valid = false;
        return;
    }
    gs.valid = false;
    if (!gs.fits || gs.dual || !gsSingle(q)) {
        return;
    }
    if (done && q->receivedDataPackets == q->bufferDataPackets) {
        return;  // data 全到了，沒用到 FEC
    }
    for (i = 0; i < gs.data; i++) {
        if (!gsHave(i)) {
            if (lost == 0) {
                first = i;
            }
            if (lost == 0 || last + 1 != i) {
                runs++;
            }
            last = i;
            lost++;
        }
    }
    if (lost == 0) {
        return;  // 放棄時 data 其實都在（不支援 FEC 還原的舊 server）：不是缺片
    }
    pos = lost == gs.data ? 4u : runs > 1 ? 3u : first == 0 ? 0u : last + 1 == gs.data ? 2u : 1u;
    if (done) {
        gs.recovered++;
        gs.recoveredPos[pos]++;
        gs.recoveredShards += lost;
        if (lost > gs.recoveredMax) {
            gs.recoveredMax = lost;
        }
    }
    else {
        gs.failed++;
        gs.failedPos[pos]++;
        if (gs.total > gs.data) {
            uint32_t got = 0;
            for (i = gs.data; i < gs.total; i++) {
                if (gsHave(i)) {
                    got++;
                }
            }
            if (got == 0) {
                gs.failedParity0++;
            }
            if (!gsHave(gs.data - 1) && !gsHave(gs.data)) {
                gs.failedIntoParity++;
            }
        }
        // 尾端沒到：之後第一個收下的封包到的時候，量這一段丟失多長（已經有待量的就沿用更早的那個起點）
        if (!gsHave(gs.total - 1) && gs.blackoutFromUs == 0) {
            gs.blackoutFromUs = gs.lastRxUs;
        }
    }
    if (gs.holeMaxUs != 0) {
        gs.hole[gsBucket(gs.holeMaxUs, 1000)]++;
    }
}

// 佇列正在等的幀要跳到 newFrame。hadPending＝正在等的那個 block 收到過封包（它算救不回來的，gsOnBlockEnd 記過了）。
// 要在佇列改動 currentFrameNumber 與 block 號之前呼叫
static void gsOnSkip(PRTP_VIDEO_QUEUE q, uint32_t newFrame, bool hadPending) {
    bool any = false;
    uint32_t n;

    if (q->currentFrameNumber == 0 || !gsSingle(q)) {
        return;  // 0＝§FRZ-RESYNC-SENTINEL：沒有基準幀號，不是掉幀
    }
    n = newFrame - q->currentFrameNumber;
    if (n == 0 || n > 0x7FFFFFFFu) {
        return;
    }
    if (hadPending || q->multiFecCurrentBlockNumber != 0) {
        // 正在等的那一幀收到過東西，不算整幀沒到；它前面的 block 收齊了、剩下的一個封包都沒來＝整個 block 沒到
        n--;
        if (!hadPending) {
            gs.wholeBlocks++;
            any = true;
        }
    }
    if (n > 4096) {
        n = 4096;  // 和 §FRZ-GAP-FEC 的上限一致（幀號不可信時不讓計數爆掉）
    }
    if (n != 0) {
        gs.wholeFrames += n;
        any = true;
    }
    // 只有正在等的那一幀救不回來、後面沒有整幀不見的，丟失多長由 gsOnBlockEnd 決定要不要量
    if (any && gs.blackoutFromUs == 0) {
        gs.blackoutFromUs = gs.prevRxUs;
    }
}

// 這個封包所屬的幀，前面的 block 整個沒到（佇列印 lost FEC blocks 的那條路）
static void gsOnLostBlocks(PRTP_VIDEO_QUEUE q) {
    if (q->currentFrameNumber == 0 || !gsSingle(q)) {
        return;
    }
    gs.wholeBlocks++;
    if (gs.blackoutFromUs == 0) {
        gs.blackoutFromUs = gs.prevRxUs;
    }
}

// 桌面 session 連函式都不呼叫（和 FB_* 一樣）
#define GS_ON_ACCEPTED(q, idx) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) gsOnAccepted((q), (idx)); } while (0)
#define GS_ON_BLOCK_END(q, done) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) gsOnBlockEnd((q), (done)); } while (0)
#define GS_ON_SKIP(q, newFrame, hadPending) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) gsOnSkip((q), (newFrame), (hadPending)); } while (0)
#define GS_ON_LOST_BLOCKS(q) \
    do { if ((VrFlags & VIPLE_VR_SF_ENABLED) != 0) gsOnLostBlocks((q)); } while (0)

// §ABR-ADAPT（11-04 修）：fbLock 每場只建一次（RtpvInitializeQueue 會被 watchdog 重複呼叫），連線拆除時刪掉。
// 原本從沒刪，每場漏一個 mutex，debug 版在 cleanupPlatform 的 activeMutexes==0 斷言中止
void RtpvShutdownFeedback(void) {
    if (fbLockReady) {
        PltDeleteMutex(&fbLock);
        fbLockReady = false;
    }
    fbQueue = NULL;

    // §PERF-1113 A32／A48：這裡每場只來一次、所有執行緒都結束了——把還沒印的那一窗印出來，下一場從頭算
    llSummary(ll.lastUs, true);
    memset(&ll, 0, sizeof(ll));
    gsLog(true);
    memset(&gs, 0, sizeof(gs));
}

void RtpvInitializeQueue(PRTP_VIDEO_QUEUE queue) {
    reed_solomon_init();
    // watchdog 會在 VrSend 還活著的時候重設佇列。先拿 fbLock，避免取走讀到 memset 到一半的 ring。
    fbEnsureLock();
    if (fbLockReady) {
        PltLockMutex(&fbLock);
    }
    memset(queue, 0, sizeof(*queue));
    // §PERF-1113 A48：佇列收過的 shard 清掉了。正在看的那個 block 若還有封包來（看門狗保留幀號時會），它之後缺什麼是
    // 這次重設造成的、不是網路——位圖不再可信，不分類也不計（只有影像接收執行緒與連線建立時會到這裡）
    gs.fits = false;

    queue->currentFrameNumber = 1;
    queue->multiFecCapable = APP_VERSION_AT_LEAST(7, 1, 431);

    // §M01-B：memset 出來的 nextContiguousSequenceNumber=0 不代表「沒有基準」。
    // 舊版會把 isBefore16(seq,0) 為真（seq ≥ 32768）的封包全部判成過期，
    // 一直卡到 16-bit 序號繞回。基準改由第一個開新 FEC block 的封包重建。
    queue->seqBaselinePending = true;
    fbQueue = queue;
    if (fbLockReady) {
        PltUnlockMutex(&fbLock);
    }
}

static void purgeListEntries(PRTPV_QUEUE_LIST list) {
    while (list->head != NULL) {
        PRTPV_QUEUE_ENTRY entry = list->head;
        list->head = entry->next;
        free(entry->packet);
    }

    list->tail = NULL;
    list->count = 0;
}

// §VR-MULTILINK-HOLD：等待佇列的一格（說明在下面 mlAddPacket 前）
#define RTPV_ML_HOLD_MAX 2048

#if RTPV_ML_LINKS < VIPLE_VR_LINK_MAX
#error RTPV_ML_LINKS must cover VIPLE_VR_LINK_MAX
#endif

typedef struct _RTPV_HELD_PACKET {
    PRTP_PACKET packet;
    PRTPV_QUEUE_ENTRY entry;
    int length;
    int link;
    uint64_t arrivalUs;
} RTPV_HELD_PACKET;

static void mlFreeHold(PRTP_VIDEO_QUEUE queue) {
    while (queue->mlHoldCount > 0) {
        free(queue->mlHold[queue->mlHoldHead].packet);
        queue->mlHoldHead = (queue->mlHoldHead + 1) % RTPV_ML_HOLD_MAX;
        queue->mlHoldCount--;
    }
    free(queue->mlHold);
    queue->mlHold = NULL;
    queue->mlHoldHead = 0;
    queue->mlWaiting = false;
    queue->mlSweptValid = false;
}

void RtpvCleanupQueue(PRTP_VIDEO_QUEUE queue) {
    // 先把登記拿掉，VrSend 才不會在封包被釋放之後還來讀 ring。鎖本身留著（下一場 Initialize 還用）。
    if (fbLockReady) {
        PltLockMutex(&fbLock);
        if (fbQueue == queue) {
            fbQueue = NULL;
        }
        PltUnlockMutex(&fbLock);
    }
    purgeListEntries(&queue->pendingFecBlockList);
    purgeListEntries(&queue->completedFecBlockList);

    // §K.17: Free any deferred packets from grace period
    for (int i = 0; i < queue->deferredCount; i++) {
        free(queue->deferredPackets[i].packet);
    }
    queue->deferredCount = 0;

    // §VR-MULTILINK-HOLD：還在等的封包一併釋放
    mlFreeHold(queue);
}

static void insertEntryIntoList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry->prev == NULL);
    LC_ASSERT(entry->next == NULL);

    if (list->head == NULL) {
        LC_ASSERT(list->count == 0);
        LC_ASSERT(list->tail == NULL);
        list->head = list->tail = entry;
    }
    else {
        LC_ASSERT(list->count != 0);
        PRTPV_QUEUE_ENTRY oldTail = list->tail;
        entry->prev = oldTail;
        LC_ASSERT(oldTail->next == NULL);
        oldTail->next = entry;
        list->tail = entry;
    }

    list->count++;
}

static void removeEntryFromList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry != NULL);
    LC_ASSERT(list->count != 0);
    LC_ASSERT(list->head != NULL);
    LC_ASSERT(list->tail != NULL);

    if (list->head == entry) {
        list->head = entry->next;
    }
    if (list->tail == entry) {
        list->tail = entry->prev;
    }

    if (entry->prev != NULL) {
        LC_ASSERT(entry->prev->next == entry);
        entry->prev->next = entry->next;
    }
    if (entry->next != NULL) {
        LC_ASSERT(entry->next->prev == entry);
        entry->next->prev = entry->prev;
    }

    entry->next = NULL;
    entry->prev = NULL;

    list->count--;
}

static void reportFinalFrameFecStatus(PRTP_VIDEO_QUEUE queue) {
    SS_FRAME_FEC_STATUS fecStatus;

    fecStatus.frameIndex = BE32(queue->currentFrameNumber);
    fecStatus.highestReceivedSequenceNumber = BE16(queue->receivedHighestSequenceNumber);
    fecStatus.nextContiguousSequenceNumber = BE16(queue->nextContiguousSequenceNumber);
    fecStatus.missingPacketsBeforeHighestReceived = BE16(queue->missingPackets);
    fecStatus.totalDataPackets = BE16(queue->bufferDataPackets);
    fecStatus.totalParityPackets = BE16(queue->bufferParityPackets);
    fecStatus.receivedDataPackets = BE16(queue->receivedDataPackets);
    fecStatus.receivedParityPackets = BE16(queue->receivedParityPackets);
    fecStatus.fecPercentage = (uint8_t)queue->fecPercentage;
    fecStatus.multiFecBlockIndex = (uint8_t)queue->multiFecCurrentBlockNumber;
    fecStatus.multiFecBlockCount = (uint8_t)(queue->multiFecLastBlockNumber + 1);

    connectionSendFrameFecStatus(&fecStatus);
}

// newEntry is contained within the packet buffer so we free the whole entry by freeing entry->packet
static bool queuePacket(PRTP_VIDEO_QUEUE queue, PRTPV_QUEUE_ENTRY newEntry, PRTP_PACKET packet, int length, bool isParity, bool isFecRecovery) {
    PRTPV_QUEUE_ENTRY entry;
    bool outOfSequence;

    LC_ASSERT(!(isFecRecovery && isParity));
    LC_ASSERT(!isBefore16(packet->sequenceNumber, queue->nextContiguousSequenceNumber));

    // If the packet is in order, we can take the fast path and avoid having
    // to loop through the whole list. If we get an out of order or missing
    // packet, the fast path will stop working and we'll use the loop instead.
    //
    // NB: It's not enough to just check next contiguous sequence number because
    // it's possible that we hit the OOS path earlier which doesn't update the
    // next contiguous sequence number. If that happens, we need to use the slow
    // path for this entire frame to avoid possibly mishandling a duplicate packet.
    if (queue->useFastQueuePath && packet->sequenceNumber == queue->nextContiguousSequenceNumber) {
        queue->nextContiguousSequenceNumber = U16(packet->sequenceNumber + 1);
        outOfSequence = false;
    }
    else {
        outOfSequence = false;

        // Check for duplicates
        entry = queue->pendingFecBlockList.head;
        while (entry != NULL) {
            if (packet->sequenceNumber == entry->packet->sequenceNumber) {
                return false;
            }
            else if (isBefore16(packet->sequenceNumber, entry->packet->sequenceNumber)) {
                outOfSequence = true;
            }

            entry = entry->next;
        }

        // If we make it here, we cannot use the fast queue path for this frame because
        // we're about to queue a non-duplicate packet out of order. This will not update
        // nextContiguousSequenceNumber which the fast path relies on.
        queue->useFastQueuePath = false;
    }

    newEntry->packet = packet;
    newEntry->length = length;
    newEntry->isParity = isParity;
    newEntry->prev = NULL;
    newEntry->next = NULL;
    newEntry->presentationTimeUs = ((uint64_t)packet->timestamp * 1000) / PTS_DIVISOR;
    newEntry->rtpTimestamp = packet->timestamp;

    // FEC recovery packets are synthesized by us, so don't use them to determine OOS data
    if (!isFecRecovery) {
        if (outOfSequence) {
            // This packet was received after a higher sequence number packet, so note that we
            // received an out of order packet to disable our speculative RFI recovery logic.
            queue->lastOosFramePresentationTimestamp = newEntry->presentationTimeUs;
            if (!queue->receivedOosData) {
                Limelog("Leaving speculative RFI mode after OOS video data at frame %u\n",
                        queue->currentFrameNumber);
                queue->receivedOosData = true;
            }
        }
        else if (queue->receivedOosData && newEntry->presentationTimeUs > queue->lastOosFramePresentationTimestamp + SPECULATIVE_RFI_COOLDOWN_PERIOD_US) {
            Limelog("Entering speculative RFI mode after sequenced video data at frame %u\n",
                    queue->currentFrameNumber);
            queue->receivedOosData = false;
        }
    }

    insertEntryIntoList(&queue->pendingFecBlockList, newEntry);

    return true;
}

#define PACKET_RECOVERY_FAILURE()                     \
    ret = -1;                                         \
    Limelog("FEC recovery returned corrupt packet %d" \
            " (frame %d)", rtpPacket->sequenceNumber, \
            queue->currentFrameNumber);               \
    free(packets[i]);                                 \
    continue

// Returns 0 if the frame is completely constructed
static int reconstructFrame(PRTP_VIDEO_QUEUE queue) {
    unsigned int totalPackets = queue->bufferDataPackets + queue->bufferParityPackets;
    unsigned int neededPackets = queue->bufferDataPackets;
    int ret;

    LC_ASSERT(totalPackets == U16(queue->bufferHighestSequenceNumber - queue->bufferLowestSequenceNumber) + 1U);

#ifdef FEC_VALIDATION_MODE
    // We'll need an extra packet to run in FEC validation mode, because we will
    // be "dropping" one below and recovering it using parity. However, some frames
    // are so large that FEC is disabled entirely, so don't wait for parity on those.
    neededPackets += queue->fecPercentage ? 1 : 0;
#endif

    LC_ASSERT(totalPackets - neededPackets <= queue->bufferParityPackets);

    if (queue->pendingFecBlockList.count < neededPackets) {
        // If we've never received OOS data from this host, we can predict whether this frame will be recoverable
        // based on the packets we've received (or not) so far. If the number of missing shards exceeds the total
        // needed shards, there is no hope of recovering the data. The only way we could recover this frame is by
        // receiving OOS data, which is unlikely because we've not seen any recently from this host.
        // §FLAT-SPEC-LOSS：多連線的場次只有在 mlSpecLoss（2D、補包關著、沒有第二條連線在送）時才做這個推測
        // §REVIEW-1223 U1（上游 62e0663）：只能等 IDR 的場次不推測。那種場次推測只會讓這一幀注定作廢，要 IDR 的時機並不會提早
        if (lossRecoversWithoutIdr() && !queue->reportedLostFrame && !queue->receivedOosData &&
                (!queue->multiLink || queue->mlSpecLoss)) {
            // NB: We use totalPackets - neededPackets instead of just bufferParityPackets here because we require
            // one extra parity shard for recovery if we're in FEC validation mode.
            if (queue->missingPackets > totalPackets - neededPackets) {
                notifyFrameLost(queue->currentFrameNumber, true);
                queue->reportedLostFrame = true;
            }
            else {
                // Assert that there are enough remaining packets to possibly recover this frame.
                LC_ASSERT(neededPackets - queue->pendingFecBlockList.count <= U16(queue->bufferHighestSequenceNumber - queue->receivedHighestSequenceNumber));
            }
        }

        // Not enough data to recover yet
        return -1;
    }

    // If we make it here and reported a lost frame, we lied to the host. This can happen if we happen to get
    // unlucky and this particular frame happens to be the one with OOS data, but it should almost never happen.
    LC_ASSERT(queue->missingPackets <= queue->bufferParityPackets);
    LC_ASSERT(!queue->reportedLostFrame || queue->receivedOosData);
    if (queue->reportedLostFrame && !queue->receivedOosData) {
        // If it turns out that we lied to the host, stop further speculative RFI requests for a while.
        queue->receivedOosData = true;
        queue->lastOosFramePresentationTimestamp = queue->pendingFecBlockList.head->presentationTimeUs;
        Limelog("Leaving speculative RFI mode due to incorrect loss prediction of frame %u\n", queue->currentFrameNumber);
    }

#ifdef FEC_VALIDATION_MODE
    // If FEC is disabled or unsupported for this frame, we must bail early here.
    if ((queue->fecPercentage == 0 || AppVersionQuad[0] < 5) &&
            queue->receivedDataPackets == queue->bufferDataPackets) {
#else
    if (queue->receivedDataPackets == queue->bufferDataPackets) {
#endif
        // We've received a full frame with no need for FEC.
        return 0;
    }

    if (AppVersionQuad[0] < 5) {
        // Our FEC recovery code doesn't work properly until Gen 5
        Limelog("FEC recovery not supported on Gen %d servers\n",
                AppVersionQuad[0]);
        return -1;
    }

    reed_solomon* rs = NULL;
    unsigned char** packets = calloc(totalPackets, sizeof(unsigned char*));
    unsigned char* marks = calloc(totalPackets, sizeof(unsigned char));
    if (packets == NULL || marks == NULL) {
        ret = -2;
        goto cleanup;
    }

    rs = reed_solomon_new(queue->bufferDataPackets, queue->bufferParityPackets);

    // This could happen in an OOM condition, but it could also mean the FEC data
    // that we fed to reed_solomon_new() is bogus, so we'll assert to get a better look.
    // §REVIEW-1215 R081：拿掉這裡的 LC_ASSERT(rs != NULL)——shard 數來自封包的 fecInfo（網路輸入），data＋parity 超過
    // 255 時 reed_solomon_new 就回 NULL；帶 LC_DEBUG 的建置（Android 的 debug 版）assert 會直接中止。下面的 runtime 處理照舊
    if (rs == NULL) {
        ret = -3;
        goto cleanup;
    }

    memset(marks, 1, sizeof(char) * (totalPackets));

    int receiveSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    int packetBufferSize = receiveSize + sizeof(RTPV_QUEUE_ENTRY);

    // §REVIEW-1223 U1（上游 632b66f）：host 可以送比要求還小的封包（官方 Sunshine 有封包大小上限的選項）。同一個
    // FEC block 裡除了整幀最後一個資料封包，其餘都一樣大，所以補回來的封包長度用實際收到的最大值；用要求的大小會把
    // 解碼前補的 0 當成影像資料接進幀的中間。收到的長度在 VideoStream.c 已限制在 receiveSize 以內。
    int recoveredPacketLength = 0;

#ifdef FEC_VALIDATION_MODE
    // Choose a packet to drop
    unsigned int dropIndex = rand() % queue->bufferDataPackets;
    PRTP_PACKET droppedRtpPacket = NULL;
    int droppedRtpPacketLength = 0;
#endif

    PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;
    while (entry != NULL) {
        unsigned int index = U16(entry->packet->sequenceNumber - queue->bufferLowestSequenceNumber);

        if (index >= totalPackets) {
            ret = -5;
            goto cleanup;
        }

        if (entry->length > recoveredPacketLength) {
            recoveredPacketLength = entry->length;
        }

#ifdef FEC_VALIDATION_MODE
        if (index == dropIndex) {
            // If this was the drop choice, remember the original contents
            // and "drop" it.
            droppedRtpPacket = entry->packet;
            droppedRtpPacketLength = entry->length;
            entry = entry->next;
            continue;
        }
#endif

        // We should never have duplicate packets enqueued
        LC_ASSERT(packets[index] == NULL);
        LC_ASSERT(marks[index] != 0);

        packets[index] = (unsigned char*) entry->packet;
        marks[index] = 0;

        //Set padding to zero
        if (entry->length < receiveSize) {
            memset(&packets[index][entry->length], 0, receiveSize - entry->length);
        }

        entry = entry->next;
    }

    unsigned int i;
    for (i = 0; i < totalPackets; i++) {
        if (marks[i]) {
            packets[i] = malloc(packetBufferSize);
            if (packets[i] == NULL) {
                ret = -4;
                goto cleanup_packets;
            }
        }
    }

    ret = reed_solomon_decode(rs, packets, marks, totalPackets, receiveSize);

    // We should always provide enough parity to recover the missing data successfully.
    // If this fails, something is probably wrong with our FEC state.
    LC_ASSERT(ret == 0);

    if (ret == 0) {
        // 第一階段：校驗所有需恢復的 data shards 標頭與完整性，任一損毀即判定失敗（防止部分損毀封包污染佇列）
        for (i = 0; i < queue->bufferDataPackets; i++) {
            if (marks[i]) {
                PRTP_PACKET rtpPacket = (PRTP_PACKET)packets[i];
                rtpPacket->sequenceNumber = U16(i + queue->bufferLowestSequenceNumber);
                rtpPacket->header = queue->pendingFecBlockList.head->packet->header;
                rtpPacket->timestamp = queue->pendingFecBlockList.head->packet->timestamp;
                rtpPacket->ssrc = queue->pendingFecBlockList.head->packet->ssrc;

                int dataOffset = sizeof(*rtpPacket);
                if (rtpPacket->header & FLAG_EXTENSION) {
                    dataOffset += 4; // 2 additional fields
                }

                PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)rtpPacket) + dataOffset);
                nvPacket->frameIndex = queue->currentFrameNumber;
                nvPacket->multiFecBlocks =
                        ((queue->multiFecLastBlockNumber << 2) | queue->multiFecCurrentBlockNumber) << 4;

#ifdef FEC_VALIDATION_MODE
                if (i == dropIndex && droppedRtpPacket != NULL) {
                    // Check the packet contents if this was our known drop
                    PNV_VIDEO_PACKET droppedNvPacket = (PNV_VIDEO_PACKET)(((char*)droppedRtpPacket) + dataOffset);
                    int droppedDataLength = droppedRtpPacketLength - dataOffset - sizeof(*nvPacket);
                    int recoveredDataLength = recoveredPacketLength - dataOffset - sizeof(*nvPacket);
                    int j;
                    int recoveryErrors = 0;

                    LC_ASSERT_VT(droppedDataLength <= recoveredDataLength);
                    LC_ASSERT_VT(droppedDataLength == recoveredDataLength || (nvPacket->flags & FLAG_EOF));

                    // Check all NV_VIDEO_PACKET fields except FEC stuff which differs in the recovered packet
                    LC_ASSERT_VT(nvPacket->flags == droppedNvPacket->flags);
                    LC_ASSERT_VT(nvPacket->extraFlags == droppedNvPacket->extraFlags);
                    LC_ASSERT_VT(nvPacket->frameIndex == droppedNvPacket->frameIndex);
                    LC_ASSERT_VT(nvPacket->streamPacketIndex == droppedNvPacket->streamPacketIndex);
                    LC_ASSERT_VT(!queue->multiFecCapable || nvPacket->multiFecBlocks == droppedNvPacket->multiFecBlocks);

                    // Check the data itself - use memcmp() and only loop if an error is detected
                    if (memcmp(nvPacket + 1, droppedNvPacket + 1, droppedDataLength)) {
                        unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                        unsigned char* expectedData = (unsigned char*)(droppedNvPacket + 1);
                        for (j = 0; j < droppedDataLength; j++) {
                            if (actualData[j] != expectedData[j]) {
                                Limelog("Recovery error at %d: expected 0x%02x, actual 0x%02x\n",
                                        j, expectedData[j], actualData[j]);
                                recoveryErrors++;
                            }
                        }
                    }

                    // If this packet is at the end of the frame, the remaining data should be zeros.
                    for (j = droppedDataLength; j < recoveredDataLength; j++) {
                        unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                        if (actualData[j] != 0) {
                            Limelog("Recovery error at %d: expected 0x00, actual 0x%02x\n",
                                    j, actualData[j]);
                            recoveryErrors++;
                        }
                    }

                    LC_ASSERT_VT(recoveryErrors == 0);
                    continue;
                }
#endif

                // 檢查恢復封包健全性，任一不符則整幀放棄恢復
                if (i == 0 && !(nvPacket->flags & FLAG_SOF)) {
                    ret = -1;
                    Limelog("FEC recovery returned corrupt packet %d (frame %d): missing SOF\n",
                            rtpPacket->sequenceNumber, queue->currentFrameNumber);
                    break;
                }
                if (i == queue->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_EOF)) {
                    ret = -1;
                    Limelog("FEC recovery returned corrupt packet %d (frame %d): missing EOF\n",
                            rtpPacket->sequenceNumber, queue->currentFrameNumber);
                    break;
                }
                if (i > 0 && i < queue->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_CONTAINS_PIC_DATA)) {
                    ret = -1;
                    Limelog("FEC recovery returned corrupt packet %d (frame %d): missing PIC_DATA\n",
                            rtpPacket->sequenceNumber, queue->currentFrameNumber);
                    break;
                }
                if (nvPacket->flags & ~(FLAG_SOF | FLAG_EOF | FLAG_CONTAINS_PIC_DATA)) {
                    ret = -1;
                    Limelog("FEC recovery returned corrupt packet %d (frame %d): invalid flags 0x%x\n",
                            rtpPacket->sequenceNumber, queue->currentFrameNumber, nvPacket->flags);
                    break;
                }
            }
        }
    }

    if (ret == 0 && queue->bufferDataPackets != queue->receivedDataPackets) {
#ifdef FEC_VERBOSE
        Limelog("Recovered %d video data shards from frame %d\n",
                queue->bufferDataPackets - queue->receivedDataPackets,
                queue->currentFrameNumber);
#endif

        llNoteRecovered(queue, queue->bufferDataPackets - queue->receivedDataPackets);

        // Report the final FEC status if we needed to perform a recovery
        reportFinalFrameFecStatus(queue);
    }

cleanup_packets:
    for (i = 0; i < totalPackets; i++) {
        if (marks[i]) {
#ifdef FEC_VALIDATION_MODE
            if (i == dropIndex) {
                if (packets[i] != NULL) {
                    free(packets[i]);
                    packets[i] = NULL;
                }
                continue;
            }
#endif
            // 第二階段：唯有全部恢復封包均通過校驗時，才正式提交至佇列
            if (ret == 0 && i < queue->bufferDataPackets) {
                PRTPV_QUEUE_ENTRY queueEntry = (PRTPV_QUEUE_ENTRY)&packets[i][receiveSize];
                PRTP_PACKET rtpPacket = (PRTP_PACKET) packets[i];
                int dataOffset = sizeof(*rtpPacket);
                if (rtpPacket->header & FLAG_EXTENSION) {
                    dataOffset += 4;
                }
                LC_ASSERT(isBefore16(rtpPacket->sequenceNumber, queue->bufferFirstParitySequenceNumber));
                // §REVIEW-1127 commonc #10：被判為重複（回 false）時封包沒有入列，要自己釋放
                if (!queuePacket(queue, queueEntry, rtpPacket, recoveredPacketLength, false, true)) {
                    free(packets[i]);
                    packets[i] = NULL;
                }
            } else if (packets[i] != NULL) {
                free(packets[i]);
                packets[i] = NULL;
            }
        }
    }

cleanup:
    reed_solomon_release(rs);

    if (packets != NULL)
        free(packets);

    if (marks != NULL)
        free(marks);

    return ret;
}

static void stageCompleteFecBlock(PRTP_VIDEO_QUEUE queue) {
    unsigned int nextSeqNum = queue->bufferLowestSequenceNumber;

    while (queue->pendingFecBlockList.count > 0) {
        PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;

        unsigned int lowestRtpSequenceNumber = entry->packet->sequenceNumber;

        do {
            // We should never encounter a packet that's lower than our next seq num
            LC_ASSERT(!isBefore16(entry->packet->sequenceNumber, nextSeqNum));

            // Never return parity packets
            if (entry->isParity) {
                PRTPV_QUEUE_ENTRY parityEntry = entry;

                // Skip this entry
                entry = parityEntry->next;

                // Remove this entry
                removeEntryFromList(&queue->pendingFecBlockList, parityEntry);

                // Free the entry and packet
                free(parityEntry->packet);

                continue;
            }

            // Check for the next packet in sequence. This will be O(1) for non-reordered packet streams.
            if (entry->packet->sequenceNumber == nextSeqNum) {
                removeEntryFromList(&queue->pendingFecBlockList, entry);

                // To avoid having to sample the system time for each packet, we cheat
                // and use the first packet's receive time for all packets. This ends up
                // actually being better for the measurements that the depacketizer does,
                // since it properly handles out of order packets.
                LC_ASSERT(queue->bufferFirstRecvTimeUs != 0);
                entry->receiveTimeUs = queue->bufferFirstRecvTimeUs;

                // Move this packet to the completed FEC block list
                insertEntryIntoList(&queue->completedFecBlockList, entry);
                break;
            }
            else if (isBefore16(entry->packet->sequenceNumber, lowestRtpSequenceNumber)) {
                lowestRtpSequenceNumber = entry->packet->sequenceNumber;
            }

            entry = entry->next;
        } while (entry != NULL);

        if (entry == NULL) {
            // Start at the lowest we found last enumeration
            nextSeqNum = lowestRtpSequenceNumber;
        }
        else {
            // We found this packet so move on to the next one in sequence
            nextSeqNum = U16(nextSeqNum + 1);
        }
    }
}

static void submitCompletedFrame(PRTP_VIDEO_QUEUE queue) {
    // §ABR-ADAPT：這一幀交給解碼器。PyroWave 的部分搶救也走這裡，算交出、不算放棄。
    FB_PUSH(queue);
    while (queue->completedFecBlockList.count > 0) {
        PRTPV_QUEUE_ENTRY entry = queue->completedFecBlockList.head;

        // Parity packets should have been removed by stageCompleteFecBlock()
        LC_ASSERT(!entry->isParity);

        // Submit this packet for decoding. It will own freeing the entry now.
        removeEntryFromList(&queue->completedFecBlockList, entry);
        queueRtpPacket(entry);
    }
}

// §PYROWAVE：收不齊的那個 block 只交出「從 block 第一個封包起、序號連續」的那一段。
// stageCompleteFecBlock() 會跳過缺口把後面的封包接上；PyroWave 的位元流是連續的，一旦錯位，
// 後面的資料會被當成封包解析（可能解出垃圾）。只交連續前綴的話，缺的區塊在解碼端補 0，
// 畫面只是局部變糊。剩下沒交出去的封包由呼叫端的 purgeListEntries() 釋放。
static void stagePyroWaveContiguousPrefix(PRTP_VIDEO_QUEUE queue) {
    unsigned int nextSeqNum = queue->bufferLowestSequenceNumber;

    for (;;) {
        PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;
        while (entry != NULL && (entry->isParity || entry->packet->sequenceNumber != nextSeqNum)) {
            entry = entry->next;
        }
        if (entry == NULL) {
            break;
        }

        removeEntryFromList(&queue->pendingFecBlockList, entry);
        entry->receiveTimeUs = queue->bufferFirstRecvTimeUs;
        insertEntryIntoList(&queue->completedFecBlockList, entry);
        nextSeqNum = U16(nextSeqNum + 1);
    }
}

static bool salvagePartialPyroWaveFrame(PRTP_VIDEO_QUEUE queue) {
    if (!(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE)) {
        return false;
    }

    if (queue->pendingFecBlockList.count > 0) {
        stagePyroWaveContiguousPrefix(queue);
    }

    if (queue->completedFecBlockList.head == NULL) {
        return false;
    }

    PRTP_PACKET firstRtp = queue->completedFecBlockList.head->packet;
    int firstOffset = sizeof(*firstRtp) + ((firstRtp->header & FLAG_EXTENSION) ? 4 : 0);
    PNV_VIDEO_PACKET firstNv = (PNV_VIDEO_PACKET)(((char*)firstRtp) + firstOffset);
    uint8_t firstBlock = (firstNv->multiFecBlocks >> 4) & 0x3;
    if (!(firstNv->flags & FLAG_SOF) || firstBlock != 0) {
        return false;
    }

    PRTP_PACKET lastRtp = queue->completedFecBlockList.tail->packet;
    int lastOffset = sizeof(*lastRtp) + ((lastRtp->header & FLAG_EXTENSION) ? 4 : 0);
    PNV_VIDEO_PACKET lastNv = (PNV_VIDEO_PACKET)(((char*)lastRtp) + lastOffset);
    uint8_t lastBlock = (lastNv->multiFecBlocks >> 4) & 0x3;
    uint8_t origLastBlock = (lastNv->multiFecBlocks >> 6) & 0x3;
    bool isTrueEof = (lastNv->flags & FLAG_EOF) && (lastBlock == origLastBlock);

    if (!isTrueEof) {
        lastNv->flags |= FLAG_EOF;
        lastNv->extraFlags |= NV_VIDEO_PACKET_EXTRA_FLAG_PYROWAVE_PARTIAL;
        lastNv->multiFecBlocks = (uint8_t)((lastBlock << 6) | (lastBlock << 4) | (lastNv->multiFecBlocks & 0x0F));
    }

    Limelog("[PyroWave] Salvaging partial frame %u (%u packets)\n",
            queue->currentFrameNumber, queue->completedFecBlockList.count);

    submitCompletedFrame(queue);
    return true;
}

uint32_t RtpvGetCurrentFrameNumber(PRTP_VIDEO_QUEUE queue) {
    return queue->currentFrameNumber;
}

// §VR-REPAIR-RTT（量測）────────────────────────────────────────────────────────
// 以下只記帳、不影響任何判斷，queue->mlMeas（協商了補包）時才做；結果由 VideoStream 每 10 秒印成
// [VIPLE-VR-REPAIR] gate 10s。要回答的是「補包的時間預算該訂多少」：
//   - 沒收齊就被跳過的幀有幾張、其中回報過的佔多少（msNoteLost）；
//   - 回報過才放棄的 block，放棄之後多久才到齊（msLate*）——集中在幾毫秒內就是等得太短，一直沒到齊就是補包本身掉了；
//   - 同一個 block 相鄰兩個封包平常會隔多久（msNoteAccepted）——決定「多久沒有新封包才算尾端掉了」。
// 不為了量測多讀時鐘：時刻用 VideoStream 交進來的（mlMeasNowUs）與佇列本來就讀過的。
#define RTPV_LATE_WINDOW_US 60000   // 放棄之後追蹤這麼久，還沒到齊就算「沒到齊」

// 追蹤了超過 RTPV_LATE_WINDOW_US 的：算沒到齊
static void msLateExpire(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    int i;

    for (i = 0; i < RTPV_LATE_SLOTS; i++) {
        RTPV_LATE_SLOT* s = &queue->msLate[i];
        if (s->open && (nowUs < s->gaveUpUs || nowUs - s->gaveUpUs > RTPV_LATE_WINDOW_US)) {
            s->open = false;
            queue->mlTot.lateNever++;
        }
    }
}

// 佇列正在等的這個 block 手上有哪些 shard（bit i＝第 i 個；256 以後的不記）。要在清掉 pendingFecBlockList 之前呼叫
static void msHaveBitmap(PRTP_VIDEO_QUEUE queue, uint8_t have[32]) {
    PRTPV_QUEUE_ENTRY e;

    memset(have, 0, 32);
    for (e = queue->pendingFecBlockList.head; e != NULL; e = e->next) {
        const uint32_t idx = U16(e->packet->sequenceNumber - queue->bufferLowestSequenceNumber);
        if (idx < 256) {
            have[idx >> 3] |= (uint8_t)(1u << (idx & 7));
        }
    }
}

// 佇列正在等的這個 block 回報過、現在要放棄了：記下它還差幾個，之後看晚到的封包什麼時候湊滿。
// hadPending＝它收到過封包（還差幾個算得出來）；否則先用上一個 block 的 data 數估，第一個晚到的封包會帶來真正的數字。
// have＝放棄時手上已經有的 shard（msHaveBitmap；NULL＝一個都沒有）：這些再到一份（上一輪補包晚到、兩條連線各送
// 一份）不算進度，不然「還差的」會被重複的封包湊滿
static void msLateOpen(PRTP_VIDEO_QUEUE queue, bool hadPending, const uint8_t* have, uint64_t nowUs) {
    RTPV_LATE_SLOT* slot = NULL;
    uint32_t need = queue->bufferDataPackets;
    int i;

    if (nowUs == 0) {
        return;
    }
    if (hadPending) {
        const uint32_t recv = queue->receivedDataPackets + queue->receivedParityPackets;
        if (queue->bufferDataPackets <= recv) {
            return;  // 已經夠還原卻沒還原（不支援 FEC 還原的舊 server）：不是等得不夠久
        }
        need = queue->bufferDataPackets - recv;
    }
    msLateExpire(queue, nowUs);
    for (i = 0; i < RTPV_LATE_SLOTS; i++) {
        RTPV_LATE_SLOT* s = &queue->msLate[i];
        if (!s->open) {
            slot = s;
            break;
        }
        if (slot == NULL || s->gaveUpUs < slot->gaveUpUs) {
            slot = s;
        }
    }
    if (slot->open) {
        queue->mlTot.lateNever++;  // 格子用完了：最舊的那一個不再追蹤
    }
    memset(slot, 0, sizeof(*slot));
    if (hadPending && have != NULL) {
        memcpy(slot->seen, have, sizeof(slot->seen));
    }
    slot->open = true;
    slot->needEst = !hadPending;
    slot->frame = queue->currentFrameNumber;
    slot->block = (uint8_t)queue->multiFecCurrentBlockNumber;
    slot->need = (uint16_t)(need > 0xFFFF ? 0xFFFF : need);
    slot->gaveUpUs = nowUs;
}

// 追蹤中的 block 又到了一個封包（shard＝它在 block 裡的序號；255 以上不去重）。湊滿了就記「放棄之後多久才到齊」
static void msLateGot(PRTP_VIDEO_QUEUE queue, RTPV_LATE_SLOT* s, uint32_t shard, uint64_t nowUs) {
    if (shard < 256) {
        if (s->seen[shard >> 3] & (1u << (shard & 7))) {
            return;  // 重複的（兩條連線各送一份、或補了兩輪）
        }
        s->seen[shard >> 3] |= (uint8_t)(1u << (shard & 7));
    }
    s->got++;
    if (s->got >= (s->need != 0 ? s->need : 1)) {
        const uint64_t el = nowUs - s->gaveUpUs;
        queue->mlTot.lateDone[el <= 5000 ? 0 : el <= 10000 ? 1 : el <= 20000 ? 2 : el <= 33000 ? 3 : 4]++;
        s->open = false;
    }
}

// 一個封包因為「比佇列目前等的對象舊」被拒收：它若屬於追蹤中的 block 就算一個晚到的
static void msLateNote(PRTP_VIDEO_QUEUE queue, uint32_t frame, uint8_t block, uint32_t shard, uint32_t dataShards) {
    const uint64_t nowUs = queue->mlMeasNowUs;
    int i;

    if (nowUs == 0) {
        return;
    }
    msLateExpire(queue, nowUs);
    for (i = 0; i < RTPV_LATE_SLOTS; i++) {
        RTPV_LATE_SLOT* s = &queue->msLate[i];
        if (!s->open || s->frame != frame || s->block != block) {
            continue;
        }
        if (s->needEst) {
            s->need = (uint16_t)dataShards;
            s->needEst = false;
        }
        msLateGot(queue, s, shard, nowUs);
        return;
    }
}

void RtpvMeasLateFrame(PRTP_VIDEO_QUEUE queue, uint32_t frame) {
    int i;

    if (!queue->mlMeas) {
        return;
    }
    for (i = 0; i < RTPV_LATE_SLOTS; i++) {
        RTPV_LATE_SLOT* s = &queue->msLate[i];
        if (s->open && s->frame == frame) {
            // 只有對得上追蹤中的幀才讀時鐘（平常被丟掉的是已經收齊的幀剩下的 parity，走不到這裡）
            const uint64_t nowUs = PltGetMicroseconds();
            if (nowUs < s->gaveUpUs || nowUs - s->gaveUpUs > RTPV_LATE_WINDOW_US) {
                s->open = false;
                queue->mlTot.lateNever++;
            }
            else {
                msLateGot(queue, s, 256, nowUs);  // 序號在密文裡：不去重
            }
            return;
        }
    }
}

// 佇列正在等的那一幀沒收齊就要換幀了（newFrame＝之後改等哪一幀；hadPending＝正在等的那個 block 收到過封包；
// have＝它手上有哪些 shard，見 msLateOpen）。
// 正在等的那一幀照「回報過沒有」分類；它和 newFrame 之間的幀，佇列沒等過就跳過了。
// 要在佇列改動 currentFrameNumber、清掉收到的封包數之前呼叫
static void msNoteLost(PRTP_VIDEO_QUEUE queue, uint32_t newFrame, bool hadPending, const uint8_t* have) {
    uint32_t n;

    if (!queue->mlMeas || queue->currentFrameNumber == 0) {
        return;  // currentFrameNumber＝0：§FRZ-RESYNC-SENTINEL，沒有基準幀號，不是掉幀
    }
    n = newFrame - queue->currentFrameNumber;
    if (n == 0 || n > 0x7FFFFFFFu) {
        return;
    }
    if (n > 4096) {
        n = 4096;  // 和 §FRZ-GAP-FEC 合成回報的上限一致（幀號不可信時不讓計數爆掉）
    }
    queue->mlTot.lost += n;
    queue->mlTot.lostWhole += n - 1;
    if (queue->nkValid && queue->nkFrame == queue->currentFrameNumber && queue->nkBlock == queue->multiFecCurrentBlockNumber &&
            queue->nkCount + queue->nkRefunds > 0) {
        // §VR-REPAIR-RTT：因為後面缺太多幀而放棄的不算「等到期限還是放棄」（那不是補包沒趕上；保險看的是 lostNacked）
        if (!queue->nkTooMany) {
            queue->mlTot.lostNacked++;
            // server 說補不了（或回報根本送不出去）的不追蹤：不會再有補包來，算進「沒到齊」會被讀成補包在路上掉了
            if (!queue->nkGone) {
                msLateOpen(queue, hadPending, have, queue->mlMeasNowUs);
            }
        }
    }
    else if (hadPending) {
        queue->mlTot.lostUnasked++;
    }
    else {
        queue->mlTot.lostWhole++;
    }
}

// 佇列正在等的這個 block 剛收下一個封包：和它上一個封包隔了多久（block 內的停頓）。
// afterHole＝這個封包前面剛好缺了一段（序號跳號）：那段間隔是掉的那幾個封包佔的時間，不是鏈路自己的停頓，不記
static void msNoteAccepted(PRTP_VIDEO_QUEUE queue, bool afterHole) {
    const uint64_t rxUs = queue->mlMeasRxUs != 0 ? queue->mlMeasRxUs : queue->mlMeasNowUs;

    if (rxUs == 0) {
        return;
    }
    if (!queue->msBlkValid || queue->msBlkFrame != queue->currentFrameNumber || queue->msBlkBlock != queue->multiFecCurrentBlockNumber) {
        queue->msBlkValid = true;
        queue->msBlkFrame = queue->currentFrameNumber;
        queue->msBlkBlock = (uint8_t)queue->multiFecCurrentBlockNumber;
        queue->msBlkLastRxUs = rxUs;
        return;
    }
    if (rxUs > queue->msBlkLastRxUs) {
        const uint64_t gap = rxUs - queue->msBlkLastRxUs;
        if (gap >= VRRR_STALL_MIN_US && !afterHole) {
            // 回報過的 block：隔了一個往返才到的多半是補包，那不是鏈路自己的停頓
            const bool asked = queue->nkValid && queue->nkFrame == queue->currentFrameNumber &&
                               queue->nkBlock == queue->multiFecCurrentBlockNumber && queue->nkFirstNackUs != 0;
            if (!asked || vrrrCannotBeRepair(rxUs, queue->nkFirstNackUs, queue->mlMeasLoUs)) {
                queue->mlTot.stall[gap < 4000 ? 0 : gap < 6000 ? 1 : gap < 8000 ? 2 : gap < 12000 ? 3 : 4]++;
            }
        }
        queue->msBlkLastRxUs = rxUs;
    }
}

// §K.17: Internal implementation of RtpvAddPacket, used for recursive processing
// of deferred packets during grace period resolution.
static int RtpvAddPacketInternal(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry);

// §VR-MULTILINK-HOLD ─────────────────────────────────────────────────────────
// 多連線時每個封包會從每條連線各來一份，但各條連線的延遲不一樣。原本的做法是「看到下一幀（或同一幀的下一個
// FEC block）的封包就放棄還沒收齊的這一個」：領先那條連線剛好掉了一段時，落後那條稍後送到的同一段全被當成過期，
// 兩條合起來明明收得齊，這一幀還是掉了。
// 這裡改成：超前的封包照到達順序排著，目前這個 block 收齊就依序放行；最前面那個等超過 mlHoldMaxUs（VideoStream
// 設成一個幀週期）或排滿了，才照原本的方式放棄。期限只在有封包到的時候檢查——影像是連續的，下一個封包
// 幾毫秒內就會來。多連線時取代 §K.17 的寬限期（那個只處理差一個 shard、最多 4 個封包）。
//
// 佇列「正在等」的永遠是 (currentFrameNumber, multiFecCurrentBlockNumber)：一幀收齊後 currentFrameNumber 已經加一，
// 一個 block 收齊後 block 號已經加一。排著的封包還沒進過 RtpvAddPacketInternal，NV 標頭仍是線上的位元組序。
// 讀出封包屬於哪一幀的哪個 FEC block（不改封包內容）；太短讀不出來回 false
static bool mlPeek(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, uint32_t* frame, uint8_t* block) {
    int dataOffset = sizeof(*packet);
    PNV_VIDEO_PACKET nv;

    if (packet->header & FLAG_EXTENSION) {
        dataOffset += 4;
    }
    if (length < dataOffset + (int)sizeof(NV_VIDEO_PACKET)) {
        return false;
    }
    nv = (PNV_VIDEO_PACKET)(((char*)packet) + dataOffset);
    *frame = LE32(nv->frameIndex);
    *block = queue->multiFecCapable ? (uint8_t)((nv->multiFecBlocks >> 4) & 0x3) : 0;
    return true;
}

static bool mlIsAhead(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length) {
    uint32_t frame;
    uint8_t block;

    if (!mlPeek(queue, packet, length, &frame, &block)) {
        return false;  // 太短：交給內部函式拒收
    }
    if (queue->currentFrameNumber == 0) {
        return false;  // §FRZ-RESYNC-SENTINEL：重置後沒有基準幀號，下一個封包直接採納
    }
    if (frame != queue->currentFrameNumber) {
        return isBefore32(queue->currentFrameNumber, frame);
    }
    return block > queue->multiFecCurrentBlockNumber;
}

// §VR-LINK-REPAIR ────────────────────────────────────────────────────────────
// 佇列正在等的那個 FEC block 缺 shard、FEC 也補不回來時，回報給 server：「我在等哪個（幀, block）、手上有哪些 shard」。
// 補哪些、走哪條連線、補不補，全由 server 決定——它留著原封包，也看得到每條鏈路的狀況；頭盔這端只描述現況，
// 每一份回報都是完整的狀態，掉了或重複都無妨。補回來的封包和第一次送的位元組完全相同，走的就是平常的接收路徑。
//
// 什麼時候回報（第一份）——只有一條連線在送影像時：
//   - 這個 block 的最後一個 shard 到了卻還不夠（中間掉了一段）：立刻；
//   - 尾端掉了：這個 block 3 ms 沒有新封包（只在接收真的閒下來時才判定——手上還有封包在處理的時候，同一批裡排在
//     後面的可能就是這個 block 的）；
//   - 下一幀的封包都到了（跨幀等待開始）：立刻。
// 兩條以上在送時，缺的那一段多半會由另一條連線的那一份補上，太早回報只是讓 server 白送一輪（2026-10-07 S0：
// 落後 8 ms 的那條還沒送到就回報，補包全是多餘的，又被 ABR 算成丟包，位元率掉到三分之一）。所以看每條連線各自
// 送到哪裡了：
//   - 每條在送的連線都「走過」這個 block（送到了它的最後一個 shard，或更後面的封包）還是不夠：立刻——該來的
//     都來過了；
//   - 只有一部分走過：從第一條走過起算，等「還沒走過的那幾條平常比已經走過的晚多久，再多八分之一＋1 ms」
//     （VrMultiLink 逐條量的；至少 2 ms、最多一個幀週期）——那條要是斷了就不會再來，不能一直等它。還沒走過的若是
//     平常比較快的那條，它的那一份早該到了，只等下限。還沒走過的連線正在送這個 block（2 ms 內還有它的封包）時
//     不算逾時，等它送完：量到的時間差只看每一幀的第一個封包，速率低的那條頭差不多同時到、尾卻晚好幾毫秒；
//   - 都還沒走過，但這個 block 已經「3 ms＋其餘連線裡最慢那條的時間差」沒有新封包（送來最後一個封包的那條不算：
//     正在送這個 block 的若就是最慢的那條，其他連線的那一份早該到了）；
//   - 有後面的封包在排隊時，不管上面算出來多晚，最晚在「環頭的期限減一個重報間隔」回報——再晚補包就趕不上了
//     （整個 block 都沒到時只有這一條和「每條都走過」用得上）。代價：一幀有兩個以上的 block、或落後量接近幀週期時，
//     可能在落後那條送到之前多補一輪。
// 之後每隔 mlRepairRtoUs 還沒補齊就再報一次最新的狀態，最多 RTPV_NACK_MAX 次。
// 鏈路整個斷一小段時，空檔裡送出的回報多半落空——回報本身沒到，或 server 補的那一批掉在空檔裡。這幾次不該算：
// 鏈路一恢復就退還、馬上再報（每個 block 最多退 RTPV_NACK_REFUNDS 次）。否則三次都在空檔裡用完，恢復之後明明補得
// 回來卻沒得報（2026-10-07 S0：每 500 ms 斷 12 ms，30 秒掉 5 幀）。「落空」的判斷有兩種，見 nkNoteArrival。
//
// §VR-REPAIR-RTT（2026-10-10；queue->mlRttMode，只在一條連線送影像、server 與 client 都同意時由 VideoStream 設起來）：
// 上面這些時間都是用幀週期訂的——往返 10 ms 上下、120 Hz 時，等待上限（下一幀到了之後 8.3 ms）比一個往返還短，
// 補包多半在放棄之後才到。mlRttMode 為真時改成跟著量到的往返時間走（算式都在 VrRepairRtt.h）：
//   - 等待上限＝mlHoldCapUs（夠補一輪再重報一輪，最多 33 ms）；沒報過的 block 要「現在報還趕得上」才等，報過就等到上限；
//   - 第一份回報：時機的三條不變，但「多久沒有新封包」依 mlIdlePolicy（大的 block 改等下一幀，不對晚到的封包誤報），
//     而且照中位數的往返也趕不上期限就不報；
//   - 重報：上一份＋mlRepairEtaUs，照最短的往返也趕不上就不報；上一份之後一個封包都沒到（鏈路還是靜默的）不重報，
//     所以次數不會在空檔裡用完，不用退還；
//   - 後面整幀沒到的幀一起回報（nkAheadSend）；缺的幀多到補不完就整段不補、立刻放棄（nkAheadPlan）；
//   - 放棄一個 block 之後的一小段時間（mlLossHoldoffUs）不再替沒報過的 block 回報與等待：那幾幀本來就要等 intra refresh。
//     這一段只算一次——從這一輪第一次放棄起算，中間再放棄的不延長（見 mlDrain）。
// mlRttMode 為假時這一段完全不走，時間軸和之前逐步相同（moonlight-common-c/tests/vr_repair_sim 的 golden 守著）。
#define RTPV_NACK_MAX        3
#define RTPV_NACK_REFUNDS    2
#define RTPV_NACK_IDLE_US    3000
#define RTPV_NACK_DUAL_US    2000   // 兩條以上在送時，等較慢那條的時間下限

// 回報的狀態跟著佇列等的對象走：對象換了（收齊或被放棄）就重來
static void nkSync(PRTP_VIDEO_QUEUE queue) {
    if (!queue->nkValid || queue->nkFrame != queue->currentFrameNumber ||
            queue->nkBlock != queue->multiFecCurrentBlockNumber) {
        queue->nkValid = true;
        queue->nkFrame = queue->currentFrameNumber;
        queue->nkBlock = queue->multiFecCurrentBlockNumber;
        queue->nkCount = 0;
        queue->nkGone = false;
        queue->nkTailSeen = false;
        queue->nkLastUs = 0;
        queue->nkTailUs = 0;
        queue->nkLastRxUs = 0;
        queue->nkFirstPassUs = 0;
        queue->nkRefunds = 0;
        queue->nkLastRxLink = -1;
        queue->nkFirstRxUs = 0;
        queue->nkFirstNackUs = 0;
        queue->nkSpurious = false;
        queue->nkUsedRepair = false;
        queue->nkRttOwned = false;
        queue->nkTooMany = false;
        queue->mlAheadDirty = true;
        {
            // §VR-REPAIR-RTT：這一幀在它還排在後面的時候已經預先報過（整幀沒到）——當成第一份回報已經送出，
            // 之後照一般的規則重報、等待；不然一輪到它就會立刻再報一次，server 把整幀重送第二遍。
            // 已經過去的幀（收齊了、或被跳過）的紀錄順便清掉
            int i;
            for (i = 0; i < (int)VRRR_AHEAD_MAX; i++) {
                if (queue->nkPreUs[i] == 0) {
                    continue;
                }
                if (queue->nkPreFrame[i] == queue->nkFrame && queue->nkBlock == 0 && queue->mlRttMode) {
                    queue->nkCount = 1;
                    queue->nkLastUs = queue->nkPreUs[i];
                    queue->nkFirstNackUs = queue->nkPreUs[i];
                    queue->nkRttOwned = true;
                    queue->nkGone = queue->nkPreGone[i];
                    queue->nkPreUs[i] = 0;
                }
                else if (!isBefore32(queue->nkFrame, queue->nkPreFrame[i])) {
                    queue->nkPreUs[i] = 0;
                }
            }
        }
    }
}

// 有影像封包到（哪一條連線、哪一個 block 都算；ahead＝它是後面的封包，不是正在等的這個 block 的）。
// 上一份回報落空了就退還那一次、馬上再報。兩種情況算落空：
//   - 回報送出之後一路沒有任何封包，而現在第一個到的是後面的封包（不是補包）：鏈路剛才是斷的，回報或它換來的補包
//     掉在空檔裡。不看靜默了多久——真實鏈路上空檔前送出的封包會晚幾毫秒才到，量到的靜默比空檔本身短（頭盔實測：
//     12 ms 的空檔，只看「靜默滿一個幀週期」約有 1.5% 沒退還，三次回報全在空檔裡用完）。
//   - 隔了一個幀週期以上才又有封包（不管是哪個 block 的），而上一份回報是在那之前不久、或空檔裡送的。
static void nkNoteArrival(PRTP_VIDEO_QUEUE queue, uint64_t nowUs, bool ahead) {
    const uint64_t prev = queue->nkAnyRxUs;
    bool lost;

    queue->nkAnyRxUs = nowUs;
    if (queue->mlRttMode) {
        // §VR-REPAIR-RTT：往返時間比幀週期長時，「回報之後先到的是下一幀」「隔了一個幀週期才又有封包」都是常態，
        // 拿它們當「鏈路斷過」會每個事件多報一兩份。RTT 規則改用另一個辦法處理空檔：空檔裡根本不重報（見 nkNextDueUs），
        // 次數不會在空檔裡用完，也就不必退還
        return;
    }
    if (prev == 0 || !queue->nkValid || queue->nkFrame != queue->currentFrameNumber ||
            queue->nkBlock != queue->multiFecCurrentBlockNumber || queue->nkCount == 0 || queue->nkGone ||
            queue->nkRefunds >= RTPV_NACK_REFUNDS || queue->nkLastUs == 0) {
        return;
    }
    lost = ahead && queue->nkLastUs > prev;
    if (!lost && queue->mlHoldMaxUs != 0 && nowUs - prev >= queue->mlHoldMaxUs) {
        lost = queue->nkLastUs + queue->mlRepairRtoUs >= prev;
    }
    if (lost) {
        queue->nkCount--;
        queue->nkRefunds++;
        queue->nkLastUs = 0;  // 還有回報過（nkCount > 0）：下一次立刻到期；歸零了就照第一份回報的規則
    }
}

// 佇列剛收下一個封包（seq＝它的 RTP 序號，rxUs＝它到達的時刻）：是目前等的這個 block 的，就記下時刻；
// 這個 block 的最後一個 shard 到了也記。從等待環交出去的封包同樣要記（rxUs 是它當初到達的時刻）
static void nkNoteAccepted(PRTP_VIDEO_QUEUE queue, uint16_t seq, uint64_t rxUs, int link) {
    if (!queue->mlRepair || queue->pendingFecBlockList.count == 0) {
        return;  // count＝0：這個封包讓 block 收齊了，佇列已經改等下一個
    }
    if (U16(seq - queue->bufferLowestSequenceNumber) >
            U16(queue->bufferHighestSequenceNumber - queue->bufferLowestSequenceNumber)) {
        return;  // 不是這個 block 的
    }
    nkSync(queue);
    if (queue->nkFirstRxUs == 0 || rxUs < queue->nkFirstRxUs) {
        queue->nkFirstRxUs = rxUs;
    }
    if (rxUs > queue->nkLastRxUs) {
        queue->nkLastRxUs = rxUs;
        queue->nkLastRxLink = (link >= 0 && link < RTPV_ML_LINKS) ? (int8_t)link : -1;
    }
    if (seq == (uint16_t)queue->bufferHighestSequenceNumber && !queue->nkTailSeen) {
        queue->nkTailSeen = true;
        queue->nkTailUs = rxUs;
    }
}

// 記下這條連線送到哪裡了。每個進來的封包都記，不管它之後被採用、排隊還是被拒收
static void mlNoteLink(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, uint64_t nowUs) {
    const int l = queue->mlRxLink;
    uint32_t frame;
    uint8_t block;

    if (l < 0 || l >= RTPV_ML_LINKS || !mlPeek(queue, packet, length, &frame, &block)) {
        return;
    }
    if (!queue->mlLinkValid[l] || isBefore32(queue->mlLinkFrame[l], frame) ||
            (queue->mlLinkFrame[l] == frame && block > queue->mlLinkBlock[l])) {
        queue->mlLinkValid[l] = true;
        queue->mlLinkFrame[l] = frame;
        queue->mlLinkBlock[l] = block;
        queue->mlLinkSeq[l] = packet->sequenceNumber;
        queue->mlLinkRxUs[l] = nowUs;
    }
    else if (queue->mlLinkFrame[l] == frame && queue->mlLinkBlock[l] == block) {
        if (isBefore16(queue->mlLinkSeq[l], packet->sequenceNumber)) {
            queue->mlLinkSeq[l] = packet->sequenceNumber;
        }
        queue->mlLinkRxUs[l] = nowUs;
    }
}

// 哪幾條連線已經走過佇列正在等的這個 block：送到了它的最後一個 shard，或更後面的封包（bit i＝第 i 條）。
// 同一條連線上的封包照順序到，走過了還缺的，那條就不會再送來（補包除外）
static unsigned nkPassedMask(PRTP_VIDEO_QUEUE queue) {
    unsigned mask = 0;
    int l;

    if (queue->currentFrameNumber == 0) {
        return 0;  // §FRZ-RESYNC-SENTINEL：沒有基準幀號
    }
    for (l = 0; l < RTPV_ML_LINKS; l++) {
        bool passed;

        if (!queue->mlLinkValid[l]) {
            continue;
        }
        if (queue->mlLinkFrame[l] != queue->currentFrameNumber) {
            passed = isBefore32(queue->currentFrameNumber, queue->mlLinkFrame[l]);
        }
        else if (queue->mlLinkBlock[l] != queue->multiFecCurrentBlockNumber) {
            passed = queue->mlLinkBlock[l] > queue->multiFecCurrentBlockNumber;
        }
        else {
            // 還在同一個 block：要知道它的最後一個 shard 是幾號（至少收過這個 block 的一個封包）
            passed = queue->pendingFecBlockList.count != 0 &&
                     !isBefore16(queue->mlLinkSeq[l], (uint16_t)queue->bufferHighestSequenceNumber);
        }
        if (passed) {
            mask |= 1u << l;
        }
    }
    return mask;
}

// 每條在送影像的連線都走過了：除了補包，沒有別的可等
static bool nkAllPassed(PRTP_VIDEO_QUEUE queue) {
    const unsigned carry = queue->mlCarryMask;
    return carry != 0 && (nkPassedMask(queue) & carry) == carry;
}

// 兩條以上在送、還有連線沒走過這個 block：最多再等它多久。passed＝已經走過的（bit i＝第 i 條）。
// 等的是「還沒走過的那幾條平常比已經走過的晚多久」再多八分之一＋1 ms，至少 RTPV_NACK_DUAL_US、最多一個幀週期。
// 沒有任何一條走過時（passed＝0）就是在送的連線裡最慢那條的時間差。
static uint32_t nkLagWaitUs(PRTP_VIDEO_QUEUE queue, unsigned passed) {
    const unsigned carry = queue->mlCarryMask;
    uint32_t pendingMax = 0;
    uint32_t passedMin = UINT32_MAX;
    uint32_t lag;
    int l;

    for (l = 0; l < RTPV_ML_LINKS; l++) {
        if (!(carry & (1u << l))) {
            continue;
        }
        if (passed & (1u << l)) {
            if (queue->mlLinkLagUs[l] < passedMin) {
                passedMin = queue->mlLinkLagUs[l];
            }
        }
        else if (queue->mlLinkLagUs[l] > pendingMax) {
            pendingMax = queue->mlLinkLagUs[l];
        }
    }
    if (passedMin == UINT32_MAX) {
        lag = pendingMax;
    }
    else {
        lag = pendingMax > passedMin ? pendingMax - passedMin : 0;
    }
    lag += lag / 8 + 1000;
    if (lag < RTPV_NACK_DUAL_US) {
        lag = RTPV_NACK_DUAL_US;
    }
    if (queue->mlHoldMaxUs != 0 && lag > queue->mlHoldMaxUs) {
        lag = queue->mlHoldMaxUs;
    }
    return lag;
}

// 「這個 block 一段時間沒有新封包」這條規則要多等多久：其餘還沒走過的連線裡最慢那條的時間差（同樣再多八分之一＋1 ms、
// 夾在下限與一個幀週期之間）。送來最後一個封包的那條不算——等的是「別條連線的那一份」，它自己晚多久無關；
// 正在送這個 block 的若就是平常最慢的那條，其他連線的那一份早該到了，只等下限。
// 不用相減（nkLagWaitUs 的算法）：兩條輪流領先時兩條的估計值差不多，相減會變成 0。
static uint32_t nkIdleLagWaitUs(PRTP_VIDEO_QUEUE queue, unsigned passed) {
    const unsigned carry = queue->mlCarryMask;
    uint32_t lag = 0;
    int l;

    for (l = 0; l < RTPV_ML_LINKS; l++) {
        if ((carry & ~passed & (1u << l)) && l != queue->nkLastRxLink && queue->mlLinkLagUs[l] > lag) {
            lag = queue->mlLinkLagUs[l];
        }
    }
    lag += lag / 8 + 1000;
    if (lag < RTPV_NACK_DUAL_US) {
        lag = RTPV_NACK_DUAL_US;
    }
    if (queue->mlHoldMaxUs != 0 && lag > queue->mlHoldMaxUs) {
        lag = queue->mlHoldMaxUs;
    }
    return lag;
}

// 有超前的封包在排隊（下一幀已經到了），而且環已經對目前的對象掃過。沒掃過的時候，排著的可能就是新對象自己的
// 封包——拿它當「下一幀到了」會對一個其實快收齊的 block 送出「什麼都沒收到」的回報
static bool nkAheadWaiting(PRTP_VIDEO_QUEUE queue) {
    return queue->mlHoldCount > 0 && queue->mlSweptValid && queue->mlSweptFrame == queue->currentFrameNumber &&
           queue->mlSweptBlock == queue->multiFecCurrentBlockNumber;
}

// §VR-REPAIR-RTT：在 atUs 回報的話，等待的期限算到哪裡（有後面的封包在排隊＝它到達之後 mlHoldCapUs；還沒有＝估下一幀
// 最快什麼時候到，再加 mlHoldCapUs）
static uint64_t nkRttLimitUs(PRTP_VIDEO_QUEUE queue, uint64_t atUs) {
    const uint64_t head = nkAheadWaiting(queue) ? queue->mlHold[queue->mlHoldHead].arrivalUs : 0;
    return vrrrLimitUs(atUs, head, queue->nkFirstRxUs, queue->mlFramePeriodUs, queue->mlHoldCapUs);
}

// 環頭那個封包最晚等到什麼時候（不看補包的狀況）：到達後一個幀週期。
// 可以補包時，等待期間前面的 block 收齊過（補包救回來的，或另一條連線補上的）就從那一刻起再給一個幀週期，但從到達
// 起算不超過兩個幀週期：鏈路斷一小段、連續兩幀都沒到時，第一幀救回來已經用掉大半的時間，照原本的期限第二幀一定
// 趕不上（實機：每 0.5 s 斷 12 ms，等待最長 9.0 ms、上限 11.1 ms，只差一點）。沒有進展時期限不變。
static uint64_t mlHeadLimitUs(PRTP_VIDEO_QUEUE queue, const RTPV_HELD_PACKET* h) {
    uint64_t limit = h->arrivalUs + queue->mlHoldMaxUs;

    if (queue->mlRepair && queue->mlProgressUs > h->arrivalUs) {
        const uint64_t ext = queue->mlProgressUs + queue->mlHoldMaxUs;
        const uint64_t cap = h->arrivalUs + 2ull * queue->mlHoldMaxUs;
        limit = ext < cap ? ext : cap;
    }
    return limit;
}

// 下一次該回報的時刻（0＝不會再回報）。idleOk＝「一段時間沒有新封包」的規則算不算數：手上還有封包在處理時不算
// （同一批暫存裡排在後面的可能就是這個 block 的；從環裡交出去的封包記的又是它當初到達的時刻），要等接收真的
// 閒下來（RtpvPollHold）才判定。RtpvHoldTimeoutMs 算下一次醒來的時間時要算進去。
static uint64_t nkNextDueUs(PRTP_VIDEO_QUEUE queue, uint64_t nowUs, bool idleOk) {
    bool ahead;

    if (!queue->mlRepair) {
        return 0;
    }
    nkSync(queue);
    if (queue->nkGone || queue->nkCount >= RTPV_NACK_MAX) {
        return 0;
    }
    if (queue->mlCarryOnly && queue->nkCount + queue->nkRefunds == 0) {
        // §FLAT-REPAIR（§REVIEW-1120）：門檻已經關了，只沿用到關之前回報過的那個 block；換到新的對象就不再開始回報
        //（否則同一次加封包／接收逾時裡就先對下一個 block 送出回報，下一包又因為「已回報」沿用下去，一路傳下去）
        return 0;
    }
    if (queue->mlRttMode && queue->nkTooMany) {
        return 0;  // §VR-REPAIR-RTT：後面缺太多幀，這一輪整個不補
    }
    if (queue->mlRttMode && queue->nkCount + queue->nkRefunds == 0 && nowUs < queue->mlLossHoldoffUs) {
        // §VR-REPAIR-RTT：剛放棄過一個 block，LOSS 已經送出、intra refresh 還沒開始到——這段時間裡的幀本來就會帶著壞掉的
        // 參考解碼，為了補它們而壓住後面的幀只是把停頓拉長（連續好幾幀都缺的時候會一幀接一幀地等）
        return 0;
    }
    ahead = nkAheadWaiting(queue);
    if (queue->pendingFecBlockList.count == 0 && !ahead) {
        return 0;  // 一個封包都還沒到，也沒有後面的封包：這個 block 可能根本還沒送
    }
    if (queue->nkCount != 0) {
        if (queue->mlRttMode) {
            // §VR-REPAIR-RTT：上一輪該到了（eta）才重報；再報一輪照最短的往返也趕不上期限就不報（等待照舊）。
            // 上一份回報之後一個封包都沒到＝鏈路還是靜默的（回報或補包多半掉在空檔裡）：先不重報，等有封包到了再說
            uint64_t at = queue->nkLastUs != 0 ? queue->nkLastUs + queue->mlRepairEtaUs : nowUs;
            if (queue->nkLastUs != 0 && queue->nkAnyRxUs <= queue->nkLastUs) {
                return 0;
            }
            if (at < nowUs) {
                at = nowUs;
            }
            // §VR-REPAIR-WAN：再報一輪趕不趕得上照中位數的往返算（mlRepairEtaTryUs），不是最短的那一個
            return vrrrRetryAtUs(nowUs, queue->nkLastUs, queue->mlRepairEtaUs, queue->mlRepairEtaTryUs, nkRttLimitUs(queue, at),
                                 queue->nkCount, RTPV_NACK_MAX);
        }
        return queue->nkLastUs + queue->mlRepairRtoUs;
    }
    if (queue->mlHoldDual) {
        // 兩條以上在送：看每條連線各自送到哪裡了（見上面的說明）
        const unsigned carry = queue->mlCarryMask;
        const unsigned passed = nkPassedMask(queue) & (carry != 0 ? carry : ~0u);
        uint64_t due = 0;
        int l;

        if (carry != 0 && passed == carry) {
            return nowUs;
        }
        // 有超前的封包在排隊＝送它來的那條已經走過了（它若是從原本的 socket 來的，上面的遮罩看不到）
        if ((passed != 0 || ahead) && queue->nkFirstPassUs == 0) {
            queue->nkFirstPassUs = nowUs;
        }
        if (queue->nkFirstPassUs != 0) {
            due = queue->nkFirstPassUs + nkLagWaitUs(queue, passed);
        }
        if (idleOk && queue->nkLastRxUs != 0) {
            const uint64_t idle = queue->nkLastRxUs + RTPV_NACK_IDLE_US + nkIdleLagWaitUs(queue, passed);
            if (due == 0 || idle < due) {
                due = idle;
            }
        }
        if (ahead && queue->mlHoldMaxUs != 0) {
            // 有後面的封包在排隊：環頭最晚等到 mlHeadLimitUs()。回報再晚於「期限減一個重報間隔」，補包就趕不上了
            // ——整個 block 都沒到時（沒有尾端、也沒有「沒有新封包」可判斷），上面的時間差是從環頭到達才起算的。
            // 這是刻意的取捨（寧可多補一輪，不賭落後那條）：環頭是下一幀、落後量明顯小於幀週期時，落後那條的那一份在
            // 這個時刻之前就該開始到了，不會多報；環頭是同一幀的下一個 block，或落後量接近／超過幀週期時，這個時刻會
            // 早於落後那條開始送這個 block——它之後照常送到的話，這一輪補包就是多的（server 記成補包量、延後 FEC 回降，
            // 不算丟包）。不能改成等到「落後那條該到的時刻」才報：那時離期限已經不到一個重報間隔，它沒來（斷了但還在
            // carryMask 的遲滯期、兩條都掉了這個 block，或落後量比等待上限還長）這一幀就救不回來——實測那樣改會多掉幀。
            // ahead 為真時 nkFirstPassUs 一定設過。
            const uint64_t limit = mlHeadLimitUs(queue, &queue->mlHold[queue->mlHoldHead]);
            uint64_t latest = limit > queue->mlRepairRtoUs ? limit - queue->mlRepairRtoUs : 0;
            if (latest < queue->nkFirstPassUs + RTPV_NACK_DUAL_US) {
                latest = queue->nkFirstPassUs + RTPV_NACK_DUAL_US;
            }
            if (due == 0 || due > latest) {
                due = latest;
            }
        }
        if (due != 0) {
            // 還沒走過的連線正在送這個 block：不算逾時，等到它最後一個封包之後 RTPV_NACK_DUAL_US
            for (l = 0; l < RTPV_ML_LINKS; l++) {
                if ((carry & ~passed & (1u << l)) && queue->mlLinkValid[l] &&
                        queue->mlLinkFrame[l] == queue->currentFrameNumber &&
                        queue->mlLinkBlock[l] == queue->multiFecCurrentBlockNumber &&
                        queue->mlLinkRxUs[l] + RTPV_NACK_DUAL_US > due) {
                    due = queue->mlLinkRxUs[l] + RTPV_NACK_DUAL_US;
                }
            }
            // 延長有上限：從第一條走過起算一個幀週期（再晚回報，補包也趕不上等待的期限）
            if (queue->nkFirstPassUs != 0 && queue->mlHoldMaxUs != 0 && due > queue->nkFirstPassUs + queue->mlHoldMaxUs) {
                due = queue->nkFirstPassUs + queue->mlHoldMaxUs;
            }
        }
        return due;
    }
    if (queue->mlRttMode) {
        // §VR-REPAIR-RTT：時機的三條規則不變，只有「多久沒有新封包」依設定；照中位數的往返也趕不上期限就不報
        uint64_t due;
        if (ahead) {
            due = nowUs;
        }
        else if (queue->nkTailSeen) {
            due = queue->nkTailUs;
        }
        else {
            due = (idleOk && queue->nkLastRxUs != 0)
                      ? queue->nkLastRxUs + vrrrIdleUs(queue->mlIdlePolicy, &queue->mlStalls, nowUs, queue->mlFramePeriodUs,
                                                     queue->bufferDataPackets + queue->bufferParityPackets) : 0;
        }
        if (due != 0) {
            const uint64_t at = due > nowUs ? due : nowUs;
            if (!vrrrFeasible(at, queue->mlRepairEtaTryUs, nkRttLimitUs(queue, at))) {
                return 0;
            }
        }
        return due;
    }
    if (ahead) {
        return nowUs;
    }
    if (queue->nkTailSeen) {
        return queue->nkTailUs;
    }
    return (idleOk && queue->nkLastRxUs != 0) ? queue->nkLastRxUs + RTPV_NACK_IDLE_US : 0;
}

// §VR-REPAIR-RTT：10 s 統計（[VIPLE-VR-LINK] hold 10s）的視窗從第一個事件起算。「沒回報就放棄」「後面缺太多幀」可以在
// 沒有任何等待與回報的視窗裡發生，這種視窗也要印得出來
static void mlStatRttEvent(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    if (queue->mlStatWaits == 0 && queue->mlStatNack == 0 && !queue->mlStatRttEvt) {
        queue->mlStatLogUs = nowUs;
    }
    queue->mlStatRttEvt = true;
}

// §VR-REPAIR-RTT：下一幀到了才發現缺的時候，排在最前面的若不是「目前這一幀的下一幀」，中間那幾幀就是整幀沒到
// （同一條路徑上封包照順序到；有任何一個封包到過，它就會在環裡）。等輪到它們才一幀一幀報的話，每一幀都要多等一個
// 往返時間，後面幾幀一定超過等待上限——白等之後還是放棄。所以和目前這一幀一起報：total＝0（什麼都沒收到），
// server 用自己的紀錄整個 block 重送；補回來的封包在輪到之前先排在環裡。
// 但缺的幀太多（超過 vrrrAheadMaxFrames，或照量到的到達速率，那麼多封包在期限前到不齊）就整個不補、也不等：
// 這一段一定要走 intra refresh，越早放棄、越早恢復。
static bool nkPreNacked(PRTP_VIDEO_QUEUE queue, uint32_t frame) {
    int i;
    for (i = 0; i < (int)VRRR_AHEAD_MAX; i++) {
        if (queue->nkPreUs[i] != 0 && queue->nkPreFrame[i] == frame) {
            return true;
        }
    }
    return false;
}

// 環裡最小的幀號比目前這一幀大幾幀（中間整幀沒到的幀數）；環是空的、或最小的就是目前這一幀（同一幀的下一個 block）回 0。
// 只看正在送影像的連線送來的封包（mlCarryMask；0＝還不知道哪條在送，全部都看）：同一條路徑上封包才照順序到。另一條
// 連線剛開始送（還沒被算成「在送」）、或探測中的連線偶爾送來的那一幀可能先到，它前面的幀還在原本那條路上——拿它
// 當「中間整幀沒到」會白補好幾整幀，缺太多時還會把還在路上的幀整段放棄
static unsigned nkGapFrames(PRTP_VIDEO_QUEUE queue) {
    const unsigned carry = queue->mlCarryMask;
    uint32_t lowest = 0;
    bool have = false;
    int i;

    for (i = 0; i < queue->mlHoldCount; i++) {
        const RTPV_HELD_PACKET* e = &queue->mlHold[(queue->mlHoldHead + i) % RTPV_ML_HOLD_MAX];
        uint32_t frame;
        uint8_t block;
        if (carry != 0 && (e->link < 0 || e->link >= RTPV_ML_LINKS || !(carry & (1u << e->link)))) {
            continue;
        }
        if (mlPeek(queue, e->packet, e->length, &frame, &block) && (!have || isBefore32(frame, lowest))) {
            lowest = frame;
            have = true;
        }
    }
    if (!have || !isBefore32(queue->currentFrameNumber, lowest)) {
        return 0;
    }
    return lowest - queue->currentFrameNumber - 1;
}

// 後面整幀沒到的幀補不補得完（補不完就設 nkTooMany：這一輪不回報、不等）。環裡最小的幀號可能變了的時候才看
static void nkAheadPlan(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    unsigned gap, fresh = 0, k;

    queue->mlAheadDirty = false;
    if (!nkAheadWaiting(queue) || queue->nkTooMany) {
        return;
    }
    nkSync(queue);
    queue->mlAheadDirty = false;  // nkSync 可能剛把它設起來
    gap = nkGapFrames(queue);
    for (k = 1; k <= gap && k <= VRRR_AHEAD_MAX + 1; k++) {
        if (!nkPreNacked(queue, queue->currentFrameNumber + k)) {
            fresh++;
        }
    }
    if (fresh == 0) {
        return;  // 沒有新的缺幀（都報過了）
    }
    {
        const uint64_t limit = queue->mlHold[queue->mlHoldHead].arrivalUs + queue->mlHoldCapUs;
        const uint32_t need = queue->pendingFecBlockList.count != 0
                                  ? (queue->bufferDataPackets > queue->receivedDataPackets + queue->receivedParityPackets
                                         ? queue->bufferDataPackets - queue->receivedDataPackets - queue->receivedParityPackets : 0)
                                  : queue->mlFramePkts;
        if (vrrrGapTooMany(gap, nowUs, queue->mlRepairEtaTryUs, limit, queue->mlFramePeriodUs, need,
                           queue->mlFramePkts, queue->mlPktGapUs)) {
            queue->nkTooMany = true;
            mlStatRttEvent(queue, nowUs);
            queue->mlStatTooMany++;
            queue->mlTot.tooMany++;
            if (queue->nkGiveUpLogCount++ < 30 || (queue->nkGiveUpLogCount % 20) == 0) {
                Limelog("[VIPLE-VR-REPAIR] skipped frame=%u (+%u whole frames missing behind it: too many to repair in time): cap %.1f ms, "
                        "about %u pkts/frame, pkt gap %u us\n",
                        queue->currentFrameNumber, gap, queue->mlHoldCapUs / 1000.0, queue->mlFramePkts, queue->mlPktGapUs);
            }
        }
    }
}

// 目前這一幀報過之後，替後面每一個還沒報過的「整幀沒到」的幀各送一份 total＝0 的回報
static void nkAheadSend(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    unsigned gap, k;

    if (!nkAheadWaiting(queue) || queue->nkTooMany || queue->nkGone || !queue->nkValid ||
            queue->nkFrame != queue->currentFrameNumber || queue->nkBlock != queue->multiFecCurrentBlockNumber ||
            queue->nkCount + queue->nkRefunds == 0) {
        return;  // 目前這一幀沒有報（不值得試、或還沒到時候）：後面的也不報
    }
    gap = nkGapFrames(queue);
    for (k = 1; k <= gap && k <= VRRR_AHEAD_MAX; k++) {
        const uint32_t f = queue->currentFrameNumber + k;
        uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_NACK)];
        VIPLE_VR_TLV_NACK n;

        if (nkPreNacked(queue, f)) {
            continue;
        }
        memset(&n, 0, sizeof(n));
        n.frame = f;
        n.flags = vrrrNackFlags(queue->mlRepairEtaUs);
        n.attempt = 1;
        tlv[0] = VIPLE_VR_C2S_NACK;
        tlv[1] = (uint8_t)sizeof(n);
        memcpy(&tlv[2], &n, sizeof(n));
        if (vrmlSendCtrl(tlv, (int)sizeof(tlv)) <= 0) {
            return;
        }
        queue->nkPreFrame[queue->nkPrePos] = f;
        queue->nkPreUs[queue->nkPrePos] = nowUs;
        queue->nkPreGone[queue->nkPrePos] = false;
        queue->nkPrePos = (uint8_t)((queue->nkPrePos + 1) % VRRR_AHEAD_MAX);
        queue->mlStatNack++;
        queue->mlStatNackAhead++;
        queue->mlTot.nack++;
        queue->mlTot.ahead++;
        if (queue->nkLogCount++ < 12 || (queue->nkLogCount % 50) == 0) {
            Limelog("[VIPLE-VR-REPAIR] nack frame=%u block=0 have=0/0 (data 0) attempt=1 (whole frame missing behind frame %u) eta=%.1f\n",
                    f, queue->currentFrameNumber, queue->mlRepairEtaUs / 1000.0);
        }
    }
}

static void nkSend(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_NACK) + 32];
    VIPLE_VR_TLV_NACK n;
    int bytes = 0;

    memset(&n, 0, sizeof(n));
    memset(tlv, 0, sizeof(tlv));
    n.frame = queue->currentFrameNumber;
    n.block = (uint8_t)queue->multiFecCurrentBlockNumber;
    n.attempt = (uint8_t)(queue->nkCount + 1);
    n.flags = queue->mlRttMode ? vrrrNackFlags(queue->mlRepairEtaUs) : 0;  // §VR-REPAIR-RTT：server 照這個放寬年齡上限
    if (queue->pendingFecBlockList.count != 0) {
        uint32_t total = queue->bufferDataPackets + queue->bufferParityPackets;
        uint32_t recv = queue->receivedDataPackets + queue->receivedParityPackets;
        PRTPV_QUEUE_ENTRY e;

        if (total == 0 || total > 255) {
            // 不做 FEC 的超大幀（一個 block 可以到上千個 shard）：位元圖描述不了，不回報、也不等補包。
            // nkCount 不動：沒回報過就是沒回報過，之後收齊了不能算成「補包救回來的」
            queue->nkGone = true;
            return;
        }
        n.total = (uint8_t)total;
        n.need = (uint8_t)(queue->bufferDataPackets > recv ? queue->bufferDataPackets - recv : 0);
        for (e = queue->pendingFecBlockList.head; e != NULL; e = e->next) {
            uint32_t idx = U16(e->packet->sequenceNumber - queue->bufferLowestSequenceNumber);
            if (idx < total) {
                tlv[2 + sizeof(n) + (idx >> 3)] |= (uint8_t)(1u << (idx & 7));
            }
        }
        bytes = (int)((total + 7) / 8);
    }
    // 沒收到任何封包時 total＝0、不帶位元圖：server 用它自己的紀錄
    tlv[0] = VIPLE_VR_C2S_NACK;
    tlv[1] = (uint8_t)(sizeof(n) + bytes);
    memcpy(&tlv[2], &n, sizeof(n));

    queue->nkCount++;
    queue->nkLastUs = nowUs;
    if (queue->nkFirstNackUs == 0) {
        queue->nkFirstNackUs = nowUs;  // §VR-REPAIR-RTT（量測）：之後到的封包是不是補包，從第一份回報起算
    }
    if (queue->mlRttMode) {
        queue->nkRttOwned = true;  // §VR-REPAIR-RTT：這個 block 照 RTT 規則等到結束（見 RtpvRepairLatched）
    }
    queue->mlTot.nack++;
    if (queue->mlStatNack++ == 0 && queue->mlStatWaits == 0) {
        queue->mlStatLogUs = nowUs;
    }
    if (vrmlSendCtrl(tlv, 2 + (int)sizeof(n) + bytes) <= 0) {
        queue->nkGone = true;  // 沒有任何一條連線送得出去：等也沒有用
    }
    // 每場前 12 筆照印，之後每 50 筆一筆
    if (queue->nkLogCount++ < 12 || (queue->nkLogCount % 50) == 0) {
        const char* why;
        char rttInfo[64];
        if (n.attempt > 1) {
            why = " (retry)";
        }
        else if (queue->mlHoldDual) {
            why = nkAllPassed(queue) ? " (every link passed)" : " (slower link overdue)";
        }
        else {
            why = queue->mlHoldCount > 0 ? " (next frame waiting)" : (queue->nkTailSeen ? " (tail seen)" : " (idle)");
        }
        rttInfo[0] = 0;
        if (queue->mlRttMode) {
            // §VR-REPAIR-RTT：這份回報用的 eta，與這個 block「多久沒有新封包才回報」（新欄位加在行尾）
            snprintf(rttInfo, sizeof(rttInfo), " eta=%.1f idle=%.1f", queue->mlRepairEtaUs / 1000.0,
                     vrrrIdleUs(queue->mlIdlePolicy, &queue->mlStalls, nowUs, queue->mlFramePeriodUs,
                                queue->bufferDataPackets + queue->bufferParityPackets) / 1000.0);
        }
        Limelog("[VIPLE-VR-REPAIR] nack frame=%u block=%u have=%u/%u (data %u) attempt=%u%s%s%s\n",
                n.frame, (unsigned)n.block,
                queue->pendingFecBlockList.count != 0 ? queue->receivedDataPackets + queue->receivedParityPackets : 0,
                (unsigned)n.total, queue->pendingFecBlockList.count != 0 ? queue->bufferDataPackets : 0, (unsigned)n.attempt,
                why, queue->nkGone ? " SEND FAILED" : "", rttInfo);
    }
}

// 等不到補包、要放棄目前這個 block 了：留一筆 log（有自己的節流）。「first packet … ms ago」是這個 block 第一個被
// 採用的封包到達的時刻（在等待環裡排過的算它當初到的時候）——不能用 bufferFirstRecvTimeUs，那是佇列開這個 block
// 的時刻，排過隊的封包會被記成掃環的時候，數字固定偏短
static void nkLogGiveUp(PRTP_VIDEO_QUEUE queue, uint64_t nowUs, const char* why) {
    // 每場前 30 筆照印，之後每 20 筆一筆
    if (queue->mlRepair && queue->nkValid && queue->nkCount + queue->nkRefunds > 0 &&
            queue->nkFrame == queue->currentFrameNumber && queue->nkBlock == queue->multiFecCurrentBlockNumber &&
            (queue->nkGiveUpLogCount++ < 30 || (queue->nkGiveUpLogCount % 20) == 0)) {
        const bool any = queue->pendingFecBlockList.count != 0;
        Limelog("[VIPLE-VR-REPAIR] gave up frame=%u block=%u (%s): nacks=%u refunds=%u, %.1f ms since the last one (rto %.1f ms), "
                "have=%u/%u, first packet %.1f ms ago, gone=%d\n",
                queue->nkFrame, (unsigned)queue->nkBlock, why, (unsigned)queue->nkCount, (unsigned)queue->nkRefunds,
                queue->nkLastUs != 0 ? (nowUs - queue->nkLastUs) / 1000.0 : -1.0, queue->mlRepairRtoUs / 1000.0,
                any ? queue->receivedDataPackets + queue->receivedParityPackets : 0, any ? queue->bufferDataPackets : 0,
                queue->nkFirstRxUs != 0 && nowUs >= queue->nkFirstRxUs ? (nowUs - queue->nkFirstRxUs) / 1000.0 : -1.0,
                queue->nkGone ? 1 : 0);
    }
}

// 該回報了就回報
static void nkEvaluate(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    uint64_t due = nkNextDueUs(queue, nowUs, queue->nkPolling);
    if (due != 0 && nowUs >= due) {
        nkSend(queue, nowUs);
    }
}

// 回報過的 block 收齊了：記帳（10 s 統計與整場累計）。firstNackUs＝它第一份回報的時刻（0＝不知道）；
// usedRepair＝補包真的用上（不是它自己晚到的封包剛好湊齊），保險只把這種算成功
static void nkNoteRepaired(PRTP_VIDEO_QUEUE queue, uint64_t nowUs, uint64_t firstNackUs, bool usedRepair) {
    queue->mlStatRepaired++;
    queue->mlTot.repaired++;
    if (usedRepair) {
        queue->mlTot.repairedUsed++;
    }
    if (firstNackUs != 0 && nowUs >= firstNackUs) {
        const uint64_t fix = nowUs - firstNackUs;
        queue->mlTot.fixCount++;
        queue->mlTot.fixUsSum += fix;
        if (fix > queue->mlTot.fixUsMax) {
            queue->mlTot.fixUsMax = (uint32_t)(fix > UINT32_MAX ? UINT32_MAX : fix);
        }
        queue->mlStatFixCount++;
        queue->mlStatFixUsSum += fix;
        if (fix > queue->mlStatFixUsMax) {
            queue->mlStatFixUsMax = (uint32_t)(fix > UINT32_MAX ? UINT32_MAX : fix);
        }
        queue->mlStatFixHist[fix <= 8000 ? 0 : fix <= 12000 ? 1 : fix <= 16000 ? 2 : fix <= 20000 ? 3 : fix <= 25000 ? 4 : 5]++;
    }
}

// 把一個排過隊的封包交給佇列：被採用才算這條連線的「採用數」，被拒收（另一條先到了、或已經過期）就釋放。
// 回傳 true＝被採用
static bool mlSubmitHeld(PRTP_VIDEO_QUEUE queue, const RTPV_HELD_PACKET* h) {
    const uint16_t seq = h->packet->sequenceNumber;  // 內部函式可能把封包交出去，之後不能再碰它
    int ret;

    queue->mlMeasRxUs = h->arrivalUs;  // §VR-REPAIR-RTT（量測）：這個封包是更早到的，停頓要照它當初到達的時刻算
    ret = RtpvAddPacketInternal(queue, h->packet, h->length, h->entry);
    queue->mlMeasRxUs = 0;
    if (ret == RTPF_RET_QUEUED) {
        vrmlNoteVideoUsed(h->link);
        // §VR-LINK-REPAIR：從環裡交出去的也是「這個 block 收到的封包」。不記的話，掃完之後還缺 shard 的新對象
        // 沒有任何回報的計時，要等再下一幀的封包到了才會報
        nkNoteAccepted(queue, seq, h->arrivalUs, h->link);
        return true;
    }
    free(h->packet);
    return false;
}

// 等不到了（到期或排滿）：放行環裡「(幀, block) 最小」那個對象最早到的封包——不一定是最前面那一格。
// 最前面的可能是領先那條送來的更後面的幀；直接放行它，中間那一幀（落後那條已經送到、排在後面）就整個被跳過。
// 放行之後佇列改等這個最小的對象，其餘同對象的封包由 mlSweep 接著交出去。
static void mlSubmitLowest(PRTP_VIDEO_QUEUE queue) {
    const int n = queue->mlHoldCount;
    RTPV_HELD_PACKET h;
    uint32_t bestFrame = 0;
    uint8_t bestBlock = 0;
    int best = 0;
    int i;

    if (mlPeek(queue, queue->mlHold[queue->mlHoldHead].packet, queue->mlHold[queue->mlHoldHead].length, &bestFrame, &bestBlock)) {
        for (i = 1; i < n; i++) {
            const RTPV_HELD_PACKET* e = &queue->mlHold[(queue->mlHoldHead + i) % RTPV_ML_HOLD_MAX];
            uint32_t frame;
            uint8_t block;

            if (!mlPeek(queue, e->packet, e->length, &frame, &block)) {
                best = i;  // 讀不出來的：交出去讓內部函式拒收
                break;
            }
            if (isBefore32(frame, bestFrame) || (frame == bestFrame && block < bestBlock)) {
                best = i;
                bestFrame = frame;
                bestBlock = block;
            }
        }
    }

    h = queue->mlHold[(queue->mlHoldHead + best) % RTPV_ML_HOLD_MAX];
    for (i = best; i > 0; i--) {
        queue->mlHold[(queue->mlHoldHead + i) % RTPV_ML_HOLD_MAX] = queue->mlHold[(queue->mlHoldHead + i - 1) % RTPV_ML_HOLD_MAX];
    }
    queue->mlHoldHead = (queue->mlHoldHead + 1) % RTPV_ML_HOLD_MAX;
    queue->mlHoldCount--;
    mlSubmitHeld(queue, &h);
}

// 佇列等的對象換了（上一個 block 收齊或被放棄）：環裡排在後面的封包可能就有屬於新對象的——例如上一幀等到逾時，
// 這一幀有兩個 FEC block，領先那條的 block 1 排在前面、落後那條送來的 block 0 排在後面。只看最前面那個的話，
// 要等它到期才輪到後面的，而它一放行佇列就把 block 0 放棄了。所以對象一換就把整個環掃一遍，把不再超前的
// 照到達順序交出去，只留下仍然超前的；掃的過程中對象又前進就再掃一遍。
// nowUs 只有 §VR-REPAIR-RTT 的記帳用得到。
static void mlSweep(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    bool again;

    do {
        const uint32_t frame = queue->currentFrameNumber;
        const uint8_t block = queue->multiFecCurrentBlockNumber;
        const int n = queue->mlHoldCount;
        int kept = 0;
        int i;

        for (i = 0; i < n; i++) {
            RTPV_HELD_PACKET h = queue->mlHold[(queue->mlHoldHead + i) % RTPV_ML_HOLD_MAX];

            if (mlIsAhead(queue, h.packet, h.length)) {
                queue->mlHold[(queue->mlHoldHead + kept) % RTPV_ML_HOLD_MAX] = h;
                kept++;
            }
            else if (queue->mlRttMode && queue->mlRepair) {
                // §VR-REPAIR-RTT：預先報過的幀，補包可能在輪到它之前就排進環了（前面那一幀要補到第二輪的時候）——它在這裡、
                // 掃環的途中收齊。和直接收下封包時（mlAddPacket）一樣要結算，不然 repaired／used 少算，保險也看不到這次成功。
                // 先 nkSync：對象剛換的時候，回報的狀態還是上一個 block 的
                uint32_t f0;
                uint8_t b0;
                uint64_t firstNackUs;
                bool nacked;

                nkSync(queue);
                f0 = queue->currentFrameNumber;
                b0 = (uint8_t)queue->multiFecCurrentBlockNumber;
                nacked = queue->nkCount > 0 && queue->nkFirstNackUs != 0;
                firstNackUs = queue->nkFirstNackUs;
                if (mlSubmitHeld(queue, &h) && nacked) {
                    const bool usedNow = !vrrrCannotBeRepair(h.arrivalUs, firstNackUs, queue->mlRttLoUs);
                    if (usedNow) {
                        queue->mlStatRepairUsed++;
                        queue->mlTot.used++;
                    }
                    if (queue->currentFrameNumber != f0 || queue->multiFecCurrentBlockNumber != b0) {
                        nkNoteRepaired(queue, nowUs, firstNackUs, queue->nkUsedRepair || usedNow);
                    }
                    else if (usedNow) {
                        queue->nkUsedRepair = true;
                    }
                }
            }
            else {
                mlSubmitHeld(queue, &h);
            }
        }
        queue->mlHoldCount = kept;
        again = queue->currentFrameNumber != frame || queue->multiFecCurrentBlockNumber != block;
    } while (again && queue->mlHoldCount > 0);

    queue->mlSweptValid = true;
    queue->mlSweptFrame = queue->currentFrameNumber;
    queue->mlSweptBlock = queue->multiFecCurrentBlockNumber;
}

// 最前面那個封包最晚等到什麼時候。上限是到達後 mlHoldMaxUs（一個幀週期；等待中有進展時見 mlHeadLimitUs）。
// 只有一條連線在送影像時，等的不是另一條連線的那一份、而是補包：server 說補不了，或該報的都報了也等過一輪，
// 就不必等到上限。兩條以上在送、可以補包時也一樣——只要每條都已經走過這個 block（另一條的那一份不會再來了）。
// 不能補包時維持原樣：等滿上限。（VideoStream 只在「兩條在送」或「可以補包」時才把 mlHoldMaxUs 設成非 0。）
// nowUs 只有 §VR-REPAIR-RTT 那一支用得到。
static uint64_t mlHeadDeadlineUs(PRTP_VIDEO_QUEUE queue, const RTPV_HELD_PACKET* h, uint64_t nowUs) {
    uint64_t limit;

    if (queue->mlRttMode && !queue->mlHoldDual) {
        // §VR-REPAIR-RTT：值得試才等；報過之後等到「後面的封包到達之後 mlHoldCapUs」
        nkSync(queue);
        if (queue->nkCount + queue->nkRefunds == 0 && nowUs < queue->mlLossHoldoffUs) {
            return h->arrivalUs;  // 剛放棄過（見 nkNextDueUs）：不回報、不等
        }
        return vrrrHeadDeadlineUs(nowUs, h->arrivalUs, queue->mlHoldCapUs, queue->mlRepairEtaTryUs, queue->nkGone, queue->nkTooMany,
                                  queue->nkCount + queue->nkRefunds > 0);
    }
    limit = mlHeadLimitUs(queue, h);

    if (queue->mlCarryOnly) {
        // §FLAT-REPAIR（§REVIEW-1120）：沿用中、但佇列等的已經不是那個回報過的 block：照門檻關著的規則等
        //（一條在送＝不等；兩條在送＝等另一條那一份，上限一個幀週期）
        nkSync(queue);
        if (queue->nkCount + queue->nkRefunds == 0) {
            const uint64_t cap = h->arrivalUs + queue->mlCarryHoldUs;
            return limit < cap ? limit : cap;
        }
    }

    if (!queue->mlHoldDual || (queue->mlRepair && nkAllPassed(queue))) {
        if (!queue->mlRepair) {
            return h->arrivalUs;  // 沒有東西可等
        }
        nkSync(queue);
        if (queue->nkGone) {
            // 兩條以上在送、之前至少補過一輪：「補不了」是從快的那條先到的，慢的那條上前一輪的補包可能還在路上
            // （只有一條時它們走同一條連線、一定排在 GONE 前面）。等到它該到的時候再放行
            // （退還過的次數也算報過；nkLastUs＝0 是剛退還、還沒再報）
            if (queue->mlHoldDual && queue->nkCount + queue->nkRefunds > 1 && queue->nkLastUs != 0) {
                const uint64_t t = queue->nkLastUs + nkLagWaitUs(queue, 0);
                return t < limit ? t : limit;
            }
            return h->arrivalUs;
        }
        if (queue->nkCount >= RTPV_NACK_MAX && queue->nkLastUs + queue->mlRepairRtoUs < limit) {
            limit = queue->nkLastUs + queue->mlRepairRtoUs;
        }
    }
    return limit;
}

// §VR-REPAIR-RTT：等待結束了（等到了、或到期了），排在後面的幀現在才放行。記下這個時刻（XR 那一側暫時不拿這幾張
// 當 LATCH 的樣本，見 LiGetVrRepairQuietMs）與最前面那一幀從它第一個封包到達起被壓住多久（10 s 統計的 held hist）
static void mlNoteDelayedRelease(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    const uint64_t held = nowUs - queue->mlWaitStartUs;

    queue->mlDelayedReleaseUs = nowUs;
    queue->mlStatHeldHist[held <= 4000 ? 0 : held <= 8000 ? 1 : held <= 12000 ? 2 : held <= 17000 ? 3 : held <= 25000 ? 4 : 5]++;
}

// 把排著的封包能放行的都放行。mustPop＝排滿了，最前面那個不管等多久都要處理掉
static void mlDrain(PRTP_VIDEO_QUEUE queue, uint64_t nowUs, bool mustPop) {
    if (queue->mlMeas) {
        queue->mlMeasNowUs = nowUs;  // §VR-REPAIR-RTT（量測）：等到逾時才放棄時，VideoStream 交進來的是上一個封包的時刻
    }
    while (queue->mlHoldCount > 0) {
        RTPV_HELD_PACKET* h;

        // 對象換了：先結算上一次等待，再把環裡屬於新對象的挑出來（見 mlSweep）。最前面那個就算已經到期也要先掃——
        // 它一放行，新對象就被放棄了
        if (!queue->mlSweptValid || queue->mlSweptFrame != queue->currentFrameNumber ||
            queue->mlSweptBlock != queue->multiFecCurrentBlockNumber) {
            if (queue->mlWaiting) {
                // 等的那個 block 收齊了（逾時放棄的在下面已經把 mlWaiting 清掉）
                uint64_t waited = nowUs - queue->mlWaitStartUs;
                queue->mlWaiting = false;
                queue->mlProgressUs = nowUs;
                queue->mlStatRecovered++;
                if (waited > queue->mlStatMaxWaitUs) {
                    queue->mlStatMaxWaitUs = (uint32_t)(waited > UINT32_MAX ? UINT32_MAX : waited);
                }
                if (queue->mlRttMode) {
                    mlNoteDelayedRelease(queue, nowUs);  // §VR-REPAIR-RTT：後面被壓住的幀現在才放行
                }
            }
            mlSweep(queue, nowUs);
            if (queue->mlHoldCount < RTPV_ML_HOLD_MAX) {
                mustPop = false;
            }
            continue;
        }

        // 掃過之後，環裡剩下的對目前的對象而言都是超前的
        h = &queue->mlHold[queue->mlHoldHead];
        if (!mustPop && queue->mlRttMode && queue->mlRttAhead && queue->mlAheadDirty) {
            nkAheadPlan(queue, nowUs);  // §VR-REPAIR-RTT：後面缺太多幀就整個不補（下面的期限會變成「不等」，也不算一次等待）
        }
        if (!mustPop && nowUs < mlHeadDeadlineUs(queue, h, nowUs)) {
            if (!queue->mlWaiting) {
                queue->mlWaiting = true;
                queue->mlWaitStartUs = h->arrivalUs;
                if (queue->mlStatWaits++ == 0 && queue->mlStatNack == 0) {
                    queue->mlStatLogUs = nowUs;
                }
            }
            // §VR-LINK-REPAIR：下一幀都到了、這個 block 還沒收齊——該回報了就現在報（環剛掃過）
            nkEvaluate(queue, nowUs);
            if (queue->mlRttMode && queue->mlRttAhead) {
                nkAheadSend(queue, nowUs);  // §VR-REPAIR-RTT：後面整幀沒到的幀一起報
            }
            if (nowUs < mlHeadDeadlineUs(queue, h, nowUs)) {
                return;
            }
            // 回報送不出去（沒有可用的連線）：沒有東西可等了，往下走放棄的路
        }
        // 等不到（或排滿了）：放行一個封包，內部函式會照原本的方式放棄目前的 block
        if (queue->mlWaiting) {
            queue->mlWaiting = false;
            queue->mlStatExpired++;
            if (queue->mlRttMode) {
                mlNoteDelayedRelease(queue, nowUs);  // §VR-REPAIR-RTT：等到期限才放行
            }
        }
        nkLogGiveUp(queue, nowUs, mustPop ? "hold full" : "wait expired");
        if (queue->mlRttMode && queue->nkValid && queue->nkFrame == queue->currentFrameNumber &&
                queue->nkBlock == queue->multiFecCurrentBlockNumber) {
            // §VR-REPAIR-RTT：放棄了，接下來一小段時間不再替沒報過的 block 回報與等待（見 nkNextDueUs）。
            // 暫停從這一輪第一次放棄起算，暫停裡再放棄的（不管是因為暫停才跳過、還是報過等到期限）不重新起算：暫停比一個
            // 幀週期長，每放棄一次就重來的話，受損的幀一幀接一幀來的時候（成串掉包）第一次放棄之後就整段不再回報，連
            // intra refresh 那一波裡的幀也被跳過——server 對那一波裡的掉幀會重開一波，恢復跟著往後拖。暫停該涵蓋的只有
            // 「server 還不知道掉幀時就編好的那幾幀」，它們全在第一次放棄之後的這一段裡到。
            // 這個 block 自己若沒報過，記下是為什麼（回報過還是放棄的由 nkLogGiveUp 印；計數在 msNoteLost）
            const bool afterLoss = nowUs < queue->mlLossHoldoffUs;  // 前一次放棄之後的暫停還沒結束
            if (!afterLoss) {
                queue->mlLossHoldoffUs = nowUs + vrrrLossHoldoffUs(queue->mlRttLoUs, queue->mlFramePeriodUs);
            }
            if (queue->nkCount + queue->nkRefunds == 0 && !queue->nkGone && !queue->nkTooMany) {
                mlStatRttEvent(queue, nowUs);
                if (afterLoss) {
                    queue->mlStatAfterLoss++;
                    queue->mlTot.afterLoss++;
                }
                else {
                    queue->mlStatLate++;
                    queue->mlTot.late++;
                }
                if (queue->nkGiveUpLogCount++ < 30 || (queue->nkGiveUpLogCount % 20) == 0) {
                    Limelog("[VIPLE-VR-REPAIR] skipped frame=%u block=%u (%s): try %.1f ms, cap %.1f ms, have=%u/%u\n",
                            queue->nkFrame, (unsigned)queue->nkBlock, afterLoss ? "after a loss" : "too late to ask",
                            queue->mlRepairEtaTryUs / 1000.0, queue->mlHoldCapUs / 1000.0,
                            queue->pendingFecBlockList.count != 0 ? queue->receivedDataPackets + queue->receivedParityPackets : 0,
                            queue->pendingFecBlockList.count != 0 ? queue->bufferDataPackets : 0);
                }
            }
        }
        mustPop = false;
        mlSubmitLowest(queue);
    }
}

static void mlLogStats(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    if ((queue->mlStatWaits == 0 && queue->mlStatNack == 0 && !queue->mlStatRttEvt) || nowUs - queue->mlStatLogUs < 10000000) {
        return;
    }
    {
        char rttInfo[320];
        rttInfo[0] = 0;
        if (queue->mlRttMode || queue->mlStatRttSeen) {
            // §VR-REPAIR-RTT：這 10 秒照 RTT 規則跑過才印，新欄位加在行尾（舊的解析腳本不受影響）。eta／try／cap／idle 是
            // 最近一次用的值；hist＝第一份回報到收齊 ≤8／≤12／≤16／≤20／≤25／>25 ms，held hist＝被壓住的幀從它第一個封包
            // 到達到放行 ≤4／≤8／≤12／≤17／≤25／>25 ms
            snprintf(rttInfo, sizeof(rttInfo),
                     " | rtt eta=%.1f try=%.1f cap=%.1f idle=%.1f late=%u afterLoss=%u tooMany=%u spurious=%u used=%u ahead=%u"
                     " fixMs avg=%.1f max=%.1f hist=%u/%u/%u/%u/%u/%u held hist=%u/%u/%u/%u/%u/%u",
                     queue->mlRepairEtaUs / 1000.0, queue->mlRepairEtaTryUs / 1000.0, queue->mlHoldCapUs / 1000.0,
                     vrrrIdleUs(queue->mlIdlePolicy, &queue->mlStalls, nowUs, queue->mlFramePeriodUs, queue->mlFramePkts) / 1000.0,
                     queue->mlStatLate, queue->mlStatAfterLoss, queue->mlStatTooMany, queue->mlStatSpurious, queue->mlStatRepairUsed,
                     queue->mlStatNackAhead,
                     queue->mlStatFixCount != 0 ? queue->mlStatFixUsSum / 1000.0 / queue->mlStatFixCount : 0.0,
                     queue->mlStatFixUsMax / 1000.0, queue->mlStatFixHist[0], queue->mlStatFixHist[1], queue->mlStatFixHist[2],
                     queue->mlStatFixHist[3], queue->mlStatFixHist[4], queue->mlStatFixHist[5],
                     queue->mlStatHeldHist[0], queue->mlStatHeldHist[1], queue->mlStatHeldHist[2], queue->mlStatHeldHist[3],
                     queue->mlStatHeldHist[4], queue->mlStatHeldHist[5]);
        }
        Limelog("[VIPLE-VR-LINK] hold 10s: waits=%u recovered=%u expired=%u heldPkts=%u maxWaitMs=%.1f limitMs=%.1f"
                " | nack=%u repaired=%u gone=%u%s\n",
                queue->mlStatWaits, queue->mlStatRecovered, queue->mlStatExpired, queue->mlStatHeld,
                queue->mlStatMaxWaitUs / 1000.0, queue->mlHoldMaxUs / 1000.0,
                queue->mlStatNack, queue->mlStatRepaired, queue->mlStatGone, rttInfo);
    }
    queue->mlStatWaits = queue->mlStatRecovered = queue->mlStatExpired = queue->mlStatHeld = queue->mlStatMaxWaitUs = 0;
    queue->mlStatNack = queue->mlStatRepaired = queue->mlStatGone = 0;
    queue->mlStatRttSeen = queue->mlStatRttEvt = false;
    queue->mlStatLate = queue->mlStatAfterLoss = queue->mlStatSpurious = queue->mlStatRepairUsed = queue->mlStatFixCount = 0;
    queue->mlStatNackAhead = queue->mlStatTooMany = 0;
    queue->mlStatFixUsSum = 0;
    queue->mlStatFixUsMax = 0;
    memset(queue->mlStatFixHist, 0, sizeof(queue->mlStatFixHist));
    memset(queue->mlStatHeldHist, 0, sizeof(queue->mlStatHeldHist));
}

static int mlAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry) {
    uint64_t nowUs;

    const bool ahead = mlIsAhead(queue, packet, length);

    if (queue->mlRttMode) {
        queue->mlStatRttSeen = true;  // §VR-REPAIR-RTT：這 10 秒的統計行要印行尾的 rtt 那一段
    }
    if (queue->mlRepair) {
        const uint64_t t = PltGetMicroseconds();
        nkNoteArrival(queue, t, ahead);
        mlNoteLink(queue, packet, length, t);
    }
    if (!ahead) {
        // 正在等的那個 block 的封包（或過期、重複的）：照常處理，再看排著的能不能放行
        const uint32_t prevFrame = queue->currentFrameNumber;
        const uint8_t prevBlock = (uint8_t)queue->multiFecCurrentBlockNumber;
        const uint16_t seq = packet->sequenceNumber;  // 內部函式可能把封包交出去，之後不能再碰它
        const bool hadNack = queue->mlRepair && queue->nkValid && queue->nkCount > 0 &&
                             queue->nkFrame == prevFrame && queue->nkBlock == prevBlock;
        // §VR-REPAIR-RTT：這個 block 上一個被採用的封包什麼時候到的、第一份回報什麼時候送的（內部函式可能讓對象前進，
        // 先記下來）。nkMeas＝量測（不分規則）；nkCur＝會影響之後判斷的那幾樣，只在 RTT 規則下記
        const bool nkMeas = queue->mlRepair && queue->nkValid && queue->nkFrame == prevFrame && queue->nkBlock == prevBlock;
        const bool nkCur = nkMeas && queue->mlRttMode;
        const uint64_t prevRxUs = nkMeas ? queue->nkLastRxUs : 0;
        const uint64_t firstRxUs = nkCur ? queue->nkFirstRxUs : 0;
        const uint64_t firstNackUs = nkMeas ? queue->nkFirstNackUs : 0;
        const uint32_t prevData = queue->pendingFecBlockList.count != 0 ? queue->bufferDataPackets : 0;
        const uint32_t prevTotal = queue->pendingFecBlockList.count != 0 ? queue->bufferDataPackets + queue->bufferParityPackets : 0;
        const uint8_t prevLastBlock = queue->multiFecLastBlockNumber;
        int ret = RtpvAddPacketInternal(queue, packet, length, packetEntry);

        if (queue->mlRepair) {
            // §VR-LINK-REPAIR
            bool usedNow = false;
            nowUs = PltGetMicroseconds();
            if (nkMeas && ret == RTPF_RET_QUEUED) {
                // §VR-REPAIR-RTT：這個 block 又收下一個封包。回報過、而且離第一份回報已經有一個（最短的）往返：當成補包
                // 用上了。否則是它自己的封包（沒報過，或報了但補包還不可能到——原本就在路上、只是晚到的）：隔了一段時間
                // 才到就是鏈路自己的停頓，記下來決定「多久沒有新封包才算尾端掉了」；報過的話那份回報是多餘的（每個 block 只算一次）
                const uint32_t loUs = queue->mlRttMode ? queue->mlRttLoUs : queue->mlMeasLoUs;
                const bool cannot = firstNackUs != 0 && vrrrCannotBeRepair(nowUs, firstNackUs, loUs);
                if (firstNackUs != 0 && !cannot) {
                    usedNow = true;
                    queue->mlStatRepairUsed++;
                    queue->mlTot.used++;
                }
                else if (prevRxUs != 0 && nowUs > prevRxUs) {
                    if (nkCur) {
                        const uint64_t stall = nowUs - prevRxUs;
                        vrrrStallAdd(&queue->mlStalls, (uint32_t)(stall > UINT32_MAX ? UINT32_MAX : stall), nowUs);
                    }
                    if (firstNackUs != 0 && !queue->nkSpurious) {
                        queue->nkSpurious = true;  // 對象已經前進的話這個旗標屬於舊對象，nkSync 會清掉
                        queue->mlStatSpurious++;
                        queue->mlTot.spurious++;
                    }
                }
            }
            if (queue->currentFrameNumber != prevFrame || queue->multiFecCurrentBlockNumber != prevBlock) {
                if (hadNack) {
                    // 回報之後收齊了（非超前的封包不會讓佇列放棄 block，對象前進＝收齊）。
                    // usedRepair＝補包真的用上的（不是它自己晚到的封包剛好湊齊）
                    const bool usedRepair = queue->nkUsedRepair || usedNow;
                    nkNoteRepaired(queue, nowUs, firstNackUs, usedRepair);
                    if (nkCur && usedRepair) {
                        // §VR-REPAIR-RTT：這一幀是等補包才收齊的，它的到達時刻反映的是補包花的時間（見 mlNoteDelayedRelease）。
                        // 報了、補包沒用上就自己收齊的不算：那是幀內停頓，這一幀本來就這時候到——60 Hz 高位元率時這種誤報
                        // 每幾幀就有一次，算進去的話沒有任何掉包 LATCH 也有一大半的時間不取樣
                        queue->mlDelayedReleaseUs = nowUs;
                    }
                }
                else if (nkCur && firstNackUs == 0 && prevData >= 16 && firstRxUs != 0 && nowUs > firstRxUs) {
                    // §VR-REPAIR-RTT：沒報過、自己收齊的 block：量同一個 block 相鄰封包平常隔多久到（後面整幀沒到時，估那麼多
                    // 補包要多久到齊）
                    const uint32_t gapUs = (uint32_t)((nowUs - firstRxUs) / (prevData - 1));
                    queue->mlPktGapUs = queue->mlPktGapUs == 0 ? gapUs : (queue->mlPktGapUs * 7 + gapUs) / 8;
                }
                if (prevTotal != 0) {
                    queue->mlFramePkts = prevTotal * ((uint32_t)prevLastBlock + 1);
                }
            }
            else if (usedNow) {
                queue->nkUsedRepair = true;
            }
            if (ret == RTPF_RET_QUEUED) {
                nkNoteAccepted(queue, seq, nowUs, queue->mlRxLink);
            }
            // 先掃環、再評估回報。對象剛換的時候，環裡排的可能就是新對象自己的封包；順序反過來會在它們交出去之前
            // 就送出「什麼都沒收到」的回報，server 把整個 block 重送一次（還被 ABR 記成丟包）
            if (queue->mlHoldCount > 0) {
                mlDrain(queue, nowUs, false);
            }
            nkEvaluate(queue, nowUs);
            if ((queue->mlStatWaits | queue->mlStatNack | (uint32_t)queue->mlStatRttEvt) != 0 &&
                    (queue->mlHoldCount > 0 || (++queue->mlStatTick & 0xFF) == 0)) {
                mlLogStats(queue, nowUs);
            }
            return ret;
        }
        if (queue->mlHoldCount > 0) {
            nowUs = PltGetMicroseconds();
            mlDrain(queue, nowUs, false);
            mlLogStats(queue, nowUs);
        }
        else if (queue->mlStatWaits != 0 && (++queue->mlStatTick & 0xFF) == 0) {
            mlLogStats(queue, PltGetMicroseconds());
        }
        return ret;
    }

    if (queue->mlHold == NULL) {
        queue->mlHold = malloc(sizeof(RTPV_HELD_PACKET) * RTPV_ML_HOLD_MAX);
        if (queue->mlHold == NULL) {
            return RtpvAddPacketInternal(queue, packet, length, packetEntry);
        }
        queue->mlHoldHead = 0;
        queue->mlHoldCount = 0;
    }

    nowUs = PltGetMicroseconds();
    if (queue->mlHoldCount == RTPV_ML_HOLD_MAX) {
        mlDrain(queue, nowUs, true);
        if (!mlIsAhead(queue, packet, length)) {
            // 騰位置的時候對象前進了，這個封包已經不算超前：直接處理（排進去的話要等對象再換一次才輪得到它）
            int ret = RtpvAddPacketInternal(queue, packet, length, packetEntry);
            if (queue->mlHoldCount > 0) {
                mlDrain(queue, nowUs, false);
            }
            mlLogStats(queue, nowUs);
            return ret;
        }
    }
    {
        RTPV_HELD_PACKET* slot = &queue->mlHold[(queue->mlHoldHead + queue->mlHoldCount) % RTPV_ML_HOLD_MAX];
        slot->packet = packet;
        slot->entry = packetEntry;
        slot->length = length;
        slot->link = queue->mlRxLink;
        slot->arrivalUs = nowUs;
        queue->mlHoldCount++;
        queue->mlStatHeld++;
        if (queue->mlRttMode) {
            // §VR-REPAIR-RTT：新的一幀的封包排進環了——後面有沒有整幀沒到的幀要重新看（見 nkAheadPlan）
            uint32_t hf;
            uint8_t hb;
            if (mlPeek(queue, packet, length, &hf, &hb) && hf != queue->mlLastHeldFrame) {
                queue->mlLastHeldFrame = hf;
                queue->mlAheadDirty = true;
            }
        }
    }
    mlDrain(queue, nowUs, false);
    mlLogStats(queue, nowUs);
    return RTPF_RET_HELD;
}

// 下一個要處理的期限（等待到期、或該回報缺包了）還有幾毫秒；0＝沒有。每個期限到了之後 RtpvPollHold 一定會讓狀態
// 前進（放行、回報次數加一），不會一直回 1。
// §PERF-1113：算法搬到 RtpvHoldTimeoutUs（微秒）；這裡只做無條件進位，回傳值和原本完全相同（已到期＝1）。
int RtpvHoldTimeoutMs(PRTP_VIDEO_QUEUE queue) {
    const int us = RtpvHoldTimeoutUs(queue);
    return us == 0 ? 0 : (us + 999) / 1000;
}

// §PERF-1113：同上，單位是微秒（0＝沒有；已到期＝1）。原本只有毫秒版，傳給 poll 時無條件進位，到期的幀平均晚 0.5 ms、
// 最壞 1 ms 才放行或回報；多連線的接收迴圈在 Linux 上改用這個值配 ppoll。
int RtpvHoldTimeoutUs(PRTP_VIDEO_QUEUE queue) {
    uint64_t nowUs = PltGetMicroseconds();
    uint64_t due = 0;

    if (queue->deferredCount > 0) {
        due = queue->deferredSinceUs + RTPV_GRACE_MAX_US;  // §K.17-GRACE-TIMEOUT
    }

    if (queue->mlHoldCount > 0) {
        uint64_t hd = mlHeadDeadlineUs(queue, &queue->mlHold[queue->mlHoldHead], nowUs);
        if (hd == 0) {
            hd = 1;
        }
        if (due == 0 || hd < due) {
            due = hd;
        }
    }
    if (queue->mlRepair) {
        uint64_t nk = nkNextDueUs(queue, nowUs, true);
        if (nk != 0 && (due == 0 || nk < due)) {
            due = nk;
        }
    }
    if (due == 0) {
        return 0;
    }
    if (due <= nowUs) {
        return 1;
    }
    if (due - nowUs > 1000000000ull) {
        return 1000000000;  // 不會發生（期限都在幾十毫秒內）；只是不讓轉成 int 時溢位
    }
    return (int)(due - nowUs);
}

void RtpvPollHold(PRTP_VIDEO_QUEUE queue) {
    RtpvPollGrace(queue);
    if (queue->mlHoldCount > 0 || queue->mlRepair) {
        uint64_t nowUs = PltGetMicroseconds();
        queue->nkPolling = true;  // 接收逾時才會走到這裡：socket 與暫存都是空的
        if (queue->mlHoldCount > 0) {
            mlDrain(queue, nowUs, false);  // 先放行到期的（對象可能因此換掉），再看要不要回報
        }
        nkEvaluate(queue, nowUs);
        queue->nkPolling = false;
        mlLogStats(queue, nowUs);
    }
}

bool RtpvRepairLatched(PRTP_VIDEO_QUEUE queue) {
    int i;

    if (queue->nkValid && queue->nkRttOwned && !queue->nkGone && queue->nkFrame == queue->currentFrameNumber &&
            queue->nkBlock == queue->multiFecCurrentBlockNumber) {
        return true;
    }
    for (i = 0; i < (int)VRRR_AHEAD_MAX; i++) {
        if (queue->nkPreUs[i] != 0 && !queue->nkPreGone[i] && !isBefore32(queue->nkPreFrame[i], queue->currentFrameNumber)) {
            return true;
        }
    }
    return false;
}

// §FLAT-REPAIR：平面（2D）場次的往返門檻用（VideoStream.c）。已經回報過的 block 等到它結束，門檻中途關掉也不放棄。
// 只讀：不呼叫 nkSync（對象換了的話 nkFrame／nkBlock 對不上，回 false）。VR 場次不會呼叫這裡。
// 退還過也算報過（nkCount 被 nkNoteArrival 退回 0、nkLastUs=0＝剛退還、還沒再報），和 nkNextDueUs、
// mlHeadDeadlineUs 等處「報過」的定義一致；等待仍受 mlHoldMaxUs、RTPV_NACK_MAX 與 RTPV_NACK_REFUNDS 限制。
bool RtpvRepairNackPending(PRTP_VIDEO_QUEUE queue) {
    return queue->nkValid && !queue->nkGone && queue->nkCount + queue->nkRefunds > 0 &&
           queue->nkFrame == queue->currentFrameNumber &&
           queue->nkBlock == queue->multiFecCurrentBlockNumber;
}

void RtpvRepairGone(PRTP_VIDEO_QUEUE queue, uint32_t frame, uint8_t block) {
    if (!queue->mlRepair) {
        return;
    }
    if (block == 0) {
        // §VR-REPAIR-RTT：預先報過、還沒輪到的幀——輪到它的時候直接不等（見 nkSync）
        int i;
        for (i = 0; i < (int)VRRR_AHEAD_MAX; i++) {
            if (queue->nkPreUs[i] != 0 && queue->nkPreFrame[i] == frame) {
                queue->nkPreGone[i] = true;
            }
        }
    }
    nkSync(queue);
    if (queue->nkFrame == frame && queue->nkBlock == block && !queue->nkGone) {
        queue->nkGone = true;
        queue->mlStatGone++;
        if (queue->mlHoldCount > 0) {
            mlDrain(queue, PltGetMicroseconds(), false);  // 沒有別的可等了（見 mlHeadDeadlineUs）：照原本的方式放棄
        }
    }
}

// §K.17-GRACE-TIMEOUT (ultrareview #5)：延後的下一幀封包以前只在「再來一個
// 封包」時才放行——host 只在畫面變化時才送（靜態桌面、VR 沒變化時 100 ms
// 一幀）且下一幀 ≤4 包時，下一幀與上一幀的遺失回報都卡到 host 再送東西為止。
// 加時間上限，由接收逾時路徑（RtpvPollGrace）與下一個封包到達時檢查。
// 放行延後的封包（§K.17 兩個收尾分支共用）。recovered＝缺的那片到了
//（呼叫端先處理它、再呼叫這裡）；否則是放棄上一幀。
static void graceFlush(PRTP_VIDEO_QUEUE queue, bool recovered, const char* why) {
    int savedCount = queue->deferredCount;
    RTPV_DEFERRED_PACKET saved[RTPV_MAX_GRACE_PACKETS];
    memcpy(saved, queue->deferredPackets, sizeof(saved[0]) * savedCount);
    queue->deferredCount = 0;

    if (recovered) {
        Limelog("§K.17 grace: frame %u recovered — late shard arrived after %d deferred packet(s)\n",
                queue->currentFrameNumber, savedCount);
    }
    else {
        Limelog("§K.17 grace: frame %u NOT recovered after %d deferred packet(s), giving up (%s)\n",
                queue->currentFrameNumber, savedCount, why);
    }

    // 放棄時：第一個延後封包觸發舊幀丟棄＋新幀初始化
    for (int i = 0; i < savedCount; i++) {
        int dret;
        // §ABR-ADAPT：這包是更早到的，收齊時間要用延後當下，不能用現在。
        queue->fb.useForceRx = true;
        queue->fb.forceRxUs = saved[i].arrivalUs;
        dret = RtpvAddPacketInternal(queue, saved[i].packet, saved[i].length, saved[i].entry);
        queue->fb.useForceRx = false;
        if (dret != RTPF_RET_QUEUED) {
            free(saved[i].packet);
        }
    }
}

void RtpvPollGrace(PRTP_VIDEO_QUEUE queue) {
    if (g_openingPollHook != NULL) {
        g_openingPollHook(false);  // §IDR-RETRY-OPEN：沒有封包進來的逾時也要檢查開場的關鍵幀計時
    }
    if (queue->deferredCount > 0 &&
            PltGetMicroseconds() - queue->deferredSinceUs >= RTPV_GRACE_MAX_US) {
        graceFlush(queue, false, "timeout");
    }
}

int RtpvAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry) {
    if (g_openingPollHook != NULL) {
        g_openingPollHook(true);  // §IDR-RETRY-OPEN：封包一直進來、還沒湊成完整幀時也要檢查
    }
    // §VR-MULTILINK-HOLD：多連線走自己的等待邏輯（§K.17 還有延後中的封包時先讓它收尾）
    if (queue->deferredCount == 0) {
        if (queue->multiLink && queue->mlHoldMaxUs != 0) {
            return mlAddPacket(queue, packet, length, packetEntry);
        }
        if (queue->mlHoldCount > 0) {
            // 等待中途關掉（只剩一條連線在送影像）：排著的全部放行，順序和到期時一樣（先掃、再放行最小的對象）
            const uint32_t savedHoldUs = queue->mlHoldMaxUs;
            queue->mlHoldMaxUs = 0;
            mlDrain(queue, PltGetMicroseconds(), false);
            queue->mlHoldMaxUs = savedHoldUs;
        }
        queue->mlWaiting = false;
    }

    // §K.17: Handle deferred packets from grace period.
    // When we detect a new frame but the old frame is close to complete (missing ≤ 1
    // shard for FEC recovery), we defer up to RTPV_MAX_GRACE_PACKETS new-frame packets
    // to give the missing shard a chance to arrive. This is critical at 180fps where
    // BBR pacing spreads shards across the entire 5.55ms frame interval.
    if (queue->deferredCount > 0) {
        int dataOffset = sizeof(*packet);
        if (packet->header & FLAG_EXTENSION) {
            dataOffset += 4;
        }
        if (length < dataOffset + (int)sizeof(NV_VIDEO_PACKET)) {
            // Too short to peek — can't be a valid video packet.
            // Let RtpvAddPacketInternal handle rejection.
            return RtpvAddPacketInternal(queue, packet, length, packetEntry);
        }
        PNV_VIDEO_PACKET peekNv = (PNV_VIDEO_PACKET)(((char*)packet) + dataOffset);
        uint32_t peekFrame = LE32(peekNv->frameIndex);

        if (peekFrame == queue->currentFrameNumber) {
            // The missing shard arrived! Process it for the old frame first,
            // then all deferred packets (they belong to the next frame).
            // §REVIEW-1215 R081：不修——這裡只比幀號就放行延後的封包，重複封包、別的 FEC block 或 FEC 驗證失敗時舊幀
            // 其實還沒完成，會比寬限期早放棄。改成「舊幀真的前進才 flush」會改變 K.17 寬限與補包的時序；
            // tests/vr_repair_sim 的 golden 是逐字比對這個佇列的時間軸，要重產基準並在頭盔上實跑才知道有沒有副作用
            int ret = RtpvAddPacketInternal(queue, packet, length, packetEntry);
            graceFlush(queue, true, NULL);
            return ret;
        }
        else {
            // Not the missing shard. Could be more new-frame packets or even
            // a frame beyond the deferred one.
            if (peekFrame == queue->deferredFrameNumber &&
                queue->deferredCount < RTPV_MAX_GRACE_PACKETS) {
                uint64_t graceNowUs = PltGetMicroseconds();
                if (graceNowUs - queue->deferredSinceUs < RTPV_GRACE_MAX_US) {
                    // Same new frame, still within grace budget — defer this one too
                    queue->deferredPackets[queue->deferredCount].packet = packet;
                    queue->deferredPackets[queue->deferredCount].entry = packetEntry;
                    queue->deferredPackets[queue->deferredCount].length = length;
                    queue->deferredPackets[queue->deferredCount].arrivalUs = graceNowUs;
                    queue->deferredCount++;
                    return RTPF_RET_QUEUED;
                }
            }

            // Grace period exhausted (budget full, time limit, or different frame entirely).
            // Give up on the old frame and process all deferred + this packet.
            graceFlush(queue, false, "budget");

            // Fall through to process this packet normally
        }
    }

    // §K.17: Check if we should INITIATE grace period for the current frame.
    // This must be done here (in the wrapper, before RtpvAddPacketInternal)
    // because the internal function does in-place LE32 conversion on packet
    // fields. Doing the grace check after conversion would cause double
    // conversion when the deferred packet is later re-processed.
    if (queue->deferredCount == 0 &&
        queue->pendingFecBlockList.count != 0) {
        int peekOffset = sizeof(*packet);
        if (packet->header & FLAG_EXTENSION) {
            peekOffset += 4;
        }
        if (length >= peekOffset + (int)sizeof(NV_VIDEO_PACKET)) {
            PNV_VIDEO_PACKET peekNv = (PNV_VIDEO_PACKET)(((char*)packet) + peekOffset);
            uint32_t peekFrame = LE32(peekNv->frameIndex);

            // §FRZ-B1: frameIndex 是 32-bit 單調遞增，必須用 isBefore32。
            // isBefore16 在差距 >32768 幀時會迴繞誤判（毒化事故根因）。
            if (peekFrame != queue->currentFrameNumber &&
                !isBefore32(peekFrame, queue->currentFrameNumber)) {
                // New frame arriving while old frame is still pending.
                // Check if old frame is close to FEC-recoverable (deficit ≤ 1).
                uint32_t totalReceived = queue->receivedDataPackets + queue->receivedParityPackets;
                uint32_t totalNeeded = queue->bufferDataPackets;
                if (totalReceived + 1 >= totalNeeded && totalReceived < totalNeeded) {
                    // Only 1 more packet (data or parity) needed for FEC recovery.
                    queue->deferredPackets[0].packet = packet;
                    queue->deferredPackets[0].entry = packetEntry;
                    queue->deferredPackets[0].length = length;
                    queue->deferredCount = 1;
                    queue->deferredFrameNumber = peekFrame;
                    queue->deferredSinceUs = PltGetMicroseconds();
                    queue->deferredPackets[0].arrivalUs = queue->deferredSinceUs;
                    return RTPF_RET_QUEUED;
                }
            }
        }
    }

    return RtpvAddPacketInternal(queue, packet, length, packetEntry);
}

static int RtpvAddPacketInternal(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry) {
    // §M01-B：上游在這裡就用 nextContiguousSequenceNumber 拒收「落後」封包，
    // 已移到下方幀號／FEC block 檢查之後，只套用在要併入進行中 block 的封包。

    // FLAG_EXTENSION is required for all supported versions of GFE.
    LC_ASSERT_VT(packet->header & FLAG_EXTENSION);

    int dataOffset = sizeof(*packet);
    if (packet->header & FLAG_EXTENSION) {
        dataOffset += 4; // 2 additional fields
    }

    if (length < dataOffset + (int)sizeof(NV_VIDEO_PACKET)) {
        // Reject packets that are too small to fit a NV_VIDEO_PACKET header
        return RTPF_RET_REJECTED;
    }

    PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)packet) + dataOffset);

    nvPacket->streamPacketIndex = LE32(nvPacket->streamPacketIndex);
    nvPacket->frameIndex = LE32(nvPacket->frameIndex);
    nvPacket->fecInfo = LE32(nvPacket->fecInfo);

    // For legacy servers, we'll fixup the reserved data so that it looks like
    // it's a single FEC frame from a multi-FEC capable server. This allows us
    // to make our parsing logic simpler.
    if (!queue->multiFecCapable) {
        nvPacket->multiFecFlags = 0x10;
        nvPacket->multiFecBlocks = 0x00;
    }

    // §M01-D：-101 診斷，記下佇列收到的第一個幀號（只記錄，不影響判斷；
    // 受封包到達順序影響，只當次要線索，主要判別看 far 組）
    if (!queue->diagFirstFrameSeen) {
        queue->diagFirstFrameSeen = true;
        queue->diagFirstFrameIndex = nvPacket->frameIndex;
    }

#ifndef LC_FUZZING
    // §FRZ-B1: 原本用 isBefore16 —— frameIndex 是 32-bit 單調遞增，差距
    // >32768 幀的舊 datagram（path failback 時 server 端佇列殘留排出）會被
    // 迴繞誤判成「未來幀」接受，倒帶 currentFrameNumber 後所有新鮮幀反被
    // 判過期 REJECTED → 解碼器斷糧、畫面永久凍結。isBefore32 根治。
    // §M01-D：這道防線不可放寬（放寬會重開 §FRZ-B1 凍結）；這裡只加計數。
    if (isBefore32(nvPacket->frameIndex, queue->currentFrameNumber)) {
        // §M01-D：-101 診斷計數（只記錄，拒收行為不變）。lag ≤ 門檻的多半是
        // 已完成幀的尾端 FEC parity 或亂序，屬正常，只累加總數；超過門檻的
        // 才進 far 組（見 RtpVideoQueue.h 的說明）。
        {
            // isBefore32 成立保證 lag 介於 1 到 2^31 之間
            uint32_t lag = U32(queue->currentFrameNumber - nvPacket->frameIndex);

            queue->diagStalePkts++;
            if (lag > RTPV_DIAG_FAR_STALE_LAG) {
                queue->diagFarStalePkts++;
                if (lag > queue->diagFarStaleMaxLag) {
                    queue->diagFarStaleMaxLag = lag;
                }
                if (queue->diagFarStaleFrames == 0) {
                    queue->diagFarStaleFrames = 1;
                    queue->diagFarStaleLastFrame = nvPacket->frameIndex;
                    queue->diagFarStaleMinFrame = nvPacket->frameIndex;
                    queue->diagFarStaleMaxFrame = nvPacket->frameIndex;
                }
                else if (nvPacket->frameIndex != queue->diagFarStaleLastFrame) {
                    queue->diagFarStaleFrames++;
                    queue->diagFarStaleLastFrame = nvPacket->frameIndex;
                    if (nvPacket->frameIndex < queue->diagFarStaleMinFrame) {
                        queue->diagFarStaleMinFrame = nvPacket->frameIndex;
                    }
                    if (nvPacket->frameIndex > queue->diagFarStaleMaxFrame) {
                        queue->diagFarStaleMaxFrame = nvPacket->frameIndex;
                    }
                }
            }
        }

        if (queue->mlMeas) {
            // §VR-REPAIR-RTT（量測）：回報過才放棄的 block，之後晚到的封包（多半是補包）什麼時候湊滿
            msLateNote(queue, nvPacket->frameIndex, (nvPacket->multiFecBlocks >> 4) & 0x3,
                       (nvPacket->fecInfo & 0x3FF000) >> 12, (nvPacket->fecInfo & 0xFFC00000) >> 22);
        }

        // §ABR-ADAPT：正常 FEC 的尾端 parity 會在幀交出之後才到（lag＝1），這裡被拒收，但仍是這一幀收到的位元組。
        FB_ON_LATE(queue, nvPacket->frameIndex, packet->sequenceNumber, fbPayloadLen(length, dataOffset));

        // Reject frames behind our current frame number
        return RTPF_RET_REJECTED;
    }
#endif

    uint32_t fecIndex = (nvPacket->fecInfo & 0x3FF000) >> 12;
    uint8_t fecCurrentBlockNumber = (nvPacket->multiFecBlocks >> 4) & 0x3;

    if (nvPacket->frameIndex == queue->currentFrameNumber && fecCurrentBlockNumber < queue->multiFecCurrentBlockNumber) {
        // Reject FEC blocks behind our current block number
        // §ABR-ADAPT：同一個幀、前一個 block 收齊之後才到的封包（parity 或另一條連線的複本）。
        FB_ON_LATE(queue, nvPacket->frameIndex, packet->sequenceNumber, fbPayloadLen(length, dataOffset));
        return RTPF_RET_REJECTED;
    }

    // §M01-B：序號「落後」檢查只保護要併入進行中 FEC block 的封包。
    // 會開新 block 的封包（新幀、新 block、佇列為空）在下方初始化區會用
    // 自己的序號重建 nextContiguousSequenceNumber，舊基準對它們沒有保護作用。
    // 基準失效時，舊寫法會把所有新鮮封包判成過期，一路卡到序號繞回。
    // 基準失效的情況有三種：watchdog reset 後的 memset 0、stale 或 reinject
    // 封包成了基準、斷線期間 server 序號前進 ≥ 32768。
    // 合法流量裡，新 block 的序號一定在前半窗，所以行為和上游一樣。
    if (queue->pendingFecBlockList.count != 0 &&
        nvPacket->frameIndex == queue->currentFrameNumber &&
        fecCurrentBlockNumber == queue->multiFecCurrentBlockNumber &&
        isBefore16(packet->sequenceNumber, queue->nextContiguousSequenceNumber)) {
        queue->seqRejectStreak++;
        if (queue->seqRejectStreak == 1024 || (queue->seqRejectStreak % 16384) == 0) {
            Limelog("[VIPLE-VIDEO] §M01-B: %u consecutive in-block packets behind nextContig=%u (seq=%u frame=%u)\n",
                    queue->seqRejectStreak, queue->nextContiguousSequenceNumber,
                    (unsigned)packet->sequenceNumber, nvPacket->frameIndex);
        }
        // §ABR-ADAPT：序號落後、佇列不併入。第一次看到的仍算收到的位元組；複本由 seen 去掉。
        FB_ON_LATE(queue, nvPacket->frameIndex, packet->sequenceNumber, fbPayloadLen(length, dataOffset));
        return RTPF_RET_REJECTED;
    }
    queue->seqRejectStreak = 0;

    // Reinitialize the queue if it's empty after a frame delivery or
    // if we can't finish a frame before receiving the next one.
    if (queue->pendingFecBlockList.count == 0 || queue->currentFrameNumber != nvPacket->frameIndex ||
            queue->multiFecCurrentBlockNumber != fecCurrentBlockNumber) {
        bool fbHanded = false;
        // §VR-REPAIR-RTT（量測）：正在等的那個 block 收到過封包沒有、手上有哪些 shard（下面會清掉，msNoteLost 要用）
        const bool hadPending = queue->pendingFecBlockList.count != 0;
        uint8_t lateHave[32];
        const uint8_t* have = NULL;

        if (hadPending && queue->mlMeas) {
            msHaveBitmap(queue, lateHave);
            have = lateHave;
        }

        if (queue->pendingFecBlockList.count != 0) {
            // Report the final status of the FEC queue before dropping this frame
            reportFinalFrameFecStatus(queue);
            GS_ON_BLOCK_END(queue, false);  // §PERF-1113 A48（量測）：救不回來的 block 缺了哪些

            if (queue->multiFecLastBlockNumber != 0) {
                // §PERF-1113 A32：逐筆行限流；次數由 [VIPLE-VIDEO] loss 10s 帶出（下面兩處相同）
                if (llNoteUnrecoverable(queue, 1)) {
                    Limelog("Unrecoverable frame %d (block %d of %d): %d+%d=%d received < %d needed\n",
                            queue->currentFrameNumber, queue->multiFecCurrentBlockNumber+1,
                            queue->multiFecLastBlockNumber+1,
                            queue->receivedDataPackets,
                            queue->receivedParityPackets,
                            queue->pendingFecBlockList.count,
                            queue->bufferDataPackets);
                }

                // If we just missed a block of this frame rather than the whole thing,
                // we must manually advance the queue to the next frame. Parsing this
                // frame further is not possible.
                if (queue->currentFrameNumber == nvPacket->frameIndex) {
                    bool salvaged;
                    msNoteLost(queue, queue->currentFrameNumber + 1, hadPending, have);  // §VR-REPAIR-RTT（量測）
                    salvaged = salvagePartialPyroWaveFrame(queue);
                    // §ABR-ADAPT：搶救成功的部分幀已交出；否則整幀只計進 dropped，不進環。
                    if (salvaged) {
                        FB_ON_LATE(queue, nvPacket->frameIndex, packet->sequenceNumber, fbPayloadLen(length, dataOffset));
                    }
                    else {
                        fbAbandon(queue);
                    }
                    fbDropFrames(queue, fbSpan(queue->currentFrameNumber, queue->currentFrameNumber + 1, salvaged));

                    // Discard any unsubmitted buffers from the previous frame
                    purgeListEntries(&queue->pendingFecBlockList);
                    purgeListEntries(&queue->completedFecBlockList);

                    // Notify the host of the loss of this frame
                    if (!queue->reportedLostFrame) {
                        notifyFrameLost(queue->currentFrameNumber, false);
                    }

                    // §REVIEW-1223 U1（上游 d85371c）：這個旗標說的是「目前這一幀」已回報。換到下一幀就要清掉，
                    // 否則下一幀整個不見時會被當成回報過
                    queue->currentFrameNumber++;
                    queue->multiFecCurrentBlockNumber = 0;
                    queue->reportedLostFrame = false;
                    return RTPF_RET_REJECTED;
                }
            }
            else {
                if (llNoteUnrecoverable(queue, 0)) {
                    Limelog("Unrecoverable frame %d: %d+%d=%d received < %d needed\n",
                            queue->currentFrameNumber, queue->receivedDataPackets,
                            queue->receivedParityPackets,
                            queue->pendingFecBlockList.count,
                            queue->bufferDataPackets);
                }
            }
        }

        // We must either start on the current FEC block number for the current frame,
        // or block 0 of a new frame.
        uint8_t expectedFecBlockNumber = (queue->currentFrameNumber == nvPacket->frameIndex ? queue->multiFecCurrentBlockNumber : 0);
        if (fecCurrentBlockNumber != expectedFecBlockNumber) {
            // Report the final status of the FEC queue before dropping this frame
            reportFinalFrameFecStatus(queue);

            if (llNoteUnrecoverable(queue, 2)) {
                Limelog("Unrecoverable frame %d: lost FEC blocks %d to %d\n",
                        nvPacket->frameIndex,
                        expectedFecBlockNumber + 1,
                        fecCurrentBlockNumber);
            }
            GS_ON_LOST_BLOCKS(queue);  // §PERF-1113 A48（量測）

            // §VR-REPAIR-RTT（量測）：這個封包所屬的那一幀也救不回來了（前面的 block 沒到），之後改等它的下一幀
            msNoteLost(queue, nvPacket->frameIndex + 1, hadPending, have);
            {
                // §ABR-ADAPT：current==0 是 watchdog 哨兵，不要把 0..幀號 整段算成放棄。
                bool salvaged = salvagePartialPyroWaveFrame(queue);
                uint32_t from = queue->currentFrameNumber;
                if (salvaged) {
                    FB_ON_LATE(queue, nvPacket->frameIndex, packet->sequenceNumber, fbPayloadLen(length, dataOffset));
                }
                else {
                    fbAbandon(queue);
                }
                if (from == 0) {
                    fbDropFrames(queue, salvaged ? 0u : 1u);
                }
                else {
                    fbDropFrames(queue, fbSpan(from, nvPacket->frameIndex + 1, salvaged));
                }
            }

            // Discard any unsubmitted buffers from the previous frame
            purgeListEntries(&queue->pendingFecBlockList);
            purgeListEntries(&queue->completedFecBlockList);

            // Notify the host of the loss of this frame
            // §REVIEW-1223 U1（上游 d85371c）：放棄的是到 frameIndex 為止的每一幀，回報到這一幀；只報 currentFrameNumber
            // 的話，中間那幾幀 host 不知道要作廢。推測時已回報過的只有 currentFrameNumber，後面還有幀就要再報一次
            if (!queue->reportedLostFrame || queue->currentFrameNumber != nvPacket->frameIndex) {
                notifyFrameLost(nvPacket->frameIndex, false);
            }

            // We dropped a block of this frame, so we must skip to the next one.
            queue->currentFrameNumber = nvPacket->frameIndex + 1;
            queue->multiFecCurrentBlockNumber = 0;
            queue->reportedLostFrame = false;
            return RTPF_RET_REJECTED;
        }

        if (queue->currentFrameNumber != nvPacket->frameIndex) {
            fbHanded = salvagePartialPyroWaveFrame(queue);
        }

        // Discard any pending buffers from the previous FEC block
        purgeListEntries(&queue->pendingFecBlockList);

        // Discard any completed FEC blocks from the previous frame
        if (queue->currentFrameNumber != nvPacket->frameIndex) {
            purgeListEntries(&queue->completedFecBlockList);
        }

        // If the frame numbers are not contiguous, the network dropped an entire frame.
        // The check here looks weird, but that's because we increment the frame number
        // after successfully processing a frame.
        if (queue->currentFrameNumber != nvPacket->frameIndex) {
            LC_ASSERT_VT(queue->currentFrameNumber < nvPacket->frameIndex);

            // §ABR-ADAPT：跳過的幀只計進 dropped。current==0 與 §FRZ-RESYNC-SENTINEL 一樣不當成幾千幀。
            // 推測性 RFI（reportedLostFrame）當時幀還沒放棄，這裡才算一次；搶救成功的那一幀不計。
            if (!fbHanded) {
                fbAbandon(queue);
            }
            if (queue->currentFrameNumber != 0) {
                fbDropFrames(queue, fbSpan(queue->currentFrameNumber, nvPacket->frameIndex, fbHanded));
            }

            msNoteLost(queue, nvPacket->frameIndex, hadPending, have);  // §VR-REPAIR-RTT（量測）
            GS_ON_SKIP(queue, nvPacket->frameIndex, hadPending);  // §PERF-1113 A48（量測）

            // If the frame immediately preceding this one was lost, we may have already
            // reported it using our speculative RFI logic. Don't report it again.
            if (queue->currentFrameNumber + 1 != nvPacket->frameIndex || !queue->reportedLostFrame) {
                // NB: We only have to notify for the most recent lost frame, since
                // the depacketizer will report the RFI range starting at the last
                // frame it saw.
                notifyFrameLost(nvPacket->frameIndex - 1, false);
            }

            // §FRZ-GAP-FEC 2026-07-16：整幀消失也要向 server 回報 FEC status。
            // 舊行為只發 RFI——server 端 §Q-STALE 以整幀為單位丟棄時（窄路徑
            // 壅塞），client 收到的幀序跳號但手上沒有部分幀，07-15 事故 60s
            // 內 ~3000 幀消失只產生 16 份 FEC status，ABR 對 99% 丟失全盲、
            // ping-tick 誤判零丟包持續回升。這裡以「上一幀 shard 數 × 消失
            // 幀數」估算 missing 補發一份 synthetic status（0x5502 既有格式，
            // wire 不變；server 只讀 missingPacketsBeforeHighestReceived）。
            // 附帶效益：刷新 server 端 lastFecStatusTime → ping-tick 自動讓位。
            {
                // §REVIEW-1223 U1：上一幀的缺包數剛由 reportFinalFrameFecStatus() 送過，就不再當成整幀消失估一次。
                // 只能等 IDR 的場次不推測、不會設 reportedLostFrame，所以用同一組條件再判斷一次（這幾個欄位此刻還是上一幀的值）
                const bool counted = queue->reportedLostFrame ||
                    (hadPending && !queue->receivedOosData && (!queue->multiLink || queue->mlSpecLoss) &&
                     queue->missingPackets > queue->bufferParityPackets);
                uint32_t gap = nvPacket->frameIndex - queue->currentFrameNumber;
                if (queue->currentFrameNumber == 0) {
                    // §FRZ-RESYNC-SENTINEL 2026-07-20：watchdog 完整 reset
                    // 後的哨兵——無基準幀號，靜默採納本幀，不合成 gap 回報
                    //（07-20 事故：reset-to-1 讓每次 watchdog fire 都合成
                    // gap=4096 假回報，server AIMD 被釘死）。
                    gap = 0;
                }
                else if (queue->currentFrameNumber + 1 == nvPacket->frameIndex && counted) {
                    gap = 0;  // 唯一消失的幀已回報過
                }
                else if (counted) {
                    gap--;    // 扣掉已回報的那一幀，其餘照算
                }
                if (gap > 4096) {
                    gap = 4096;  // frameIndex 毒化防護（§FRZ-B3 同類教訓）
                }
                if (gap > 0) {
                    // 此刻 bufferDataPackets/bufferParityPackets 仍是上一幀的
                    // 值（下方才重設為本幀），是消失幀發送量最貼近的估計。
                    uint32_t shardsPerFrame = (uint32_t)queue->bufferDataPackets + queue->bufferParityPackets;
                    uint64_t estMissing;
                    SS_FRAME_FEC_STATUS fecStatus;

                    if (shardsPerFrame == 0) {
                        shardsPerFrame = 10;  // 首幀前無歷史資料時的保守估值
                    }
                    estMissing = (uint64_t)gap * shardsPerFrame;

                    memset(&fecStatus, 0, sizeof(fecStatus));
                    fecStatus.frameIndex = BE32(nvPacket->frameIndex - 1);
                    fecStatus.missingPacketsBeforeHighestReceived =
                        BE16((uint16_t)(estMissing > UINT16_MAX ? UINT16_MAX : estMissing));
                    fecStatus.totalDataPackets = BE16(queue->bufferDataPackets);
                    fecStatus.totalParityPackets = BE16(queue->bufferParityPackets);
                    fecStatus.fecPercentage = (uint8_t)queue->fecPercentage;
                    fecStatus.multiFecBlockCount = 1;
                    connectionSendFrameFecStatus(&fecStatus);
                }
            }
        }

        queue->currentFrameNumber = nvPacket->frameIndex;

        // Tell the control stream logic about this frame, even if we don't end up
        // being able to reconstruct a full frame from it.
        connectionSawFrame(queue->currentFrameNumber);

        queue->bufferFirstRecvTimeUs = PltGetMicroseconds();
        llRoll(queue->bufferFirstRecvTimeUs);  // §PERF-1113 A32：丟失彙總滿 10 秒就印（用剛讀到的時刻，不多讀時鐘）

        // §M01-B：這裡用本封包的序號重建基準。舊基準若在本封包「前半窗之外」，
        // 代表基準已失效（見上方 §M01-B 序號檢查的說明）；只印 log，不改行為。
        if (queue->seqBaselinePending) {
            queue->seqBaselinePending = false;
            Limelog("[VIPLE-VIDEO] §M01-B: RTP seq baseline re-anchored after queue reset (seq=%u lowest=%u frame=%u)\n",
                    (unsigned)packet->sequenceNumber, (unsigned)U16(packet->sequenceNumber - fecIndex),
                    nvPacket->frameIndex);
        }
        else if (isBefore16(packet->sequenceNumber, queue->nextContiguousSequenceNumber)) {
            // 舊寫法在函式開頭就會拒收這個封包，一直卡到序號繞回
            if (queue->seqJumpLogCount++ < 10 || (queue->seqJumpLogCount % 100) == 0) {
                Limelog("[VIPLE-VIDEO] §M01-B: seq jumped half-window (seq=%u nextContig=%u frame=%u) — re-anchored\n",
                        (unsigned)packet->sequenceNumber, queue->nextContiguousSequenceNumber,
                        nvPacket->frameIndex);
            }
        }

        queue->bufferLowestSequenceNumber = U16(packet->sequenceNumber - fecIndex);
        queue->nextContiguousSequenceNumber = queue->bufferLowestSequenceNumber;
        queue->receivedDataPackets = 0;
        queue->receivedParityPackets = 0;
        queue->receivedHighestSequenceNumber = 0;
        queue->missingPackets = 0;
        queue->useFastQueuePath = true;
        queue->reportedLostFrame = false;
        queue->bufferDataPackets = (nvPacket->fecInfo & 0xFFC00000) >> 22;
        queue->fecPercentage = (nvPacket->fecInfo & 0xFF0) >> 4;
        queue->bufferParityPackets = (queue->bufferDataPackets * queue->fecPercentage + 99) / 100;
        queue->bufferFirstParitySequenceNumber = U16(queue->bufferLowestSequenceNumber + queue->bufferDataPackets);
        queue->bufferHighestSequenceNumber = U16(queue->bufferFirstParitySequenceNumber + queue->bufferParityPackets - 1);
        queue->multiFecCurrentBlockNumber = fecCurrentBlockNumber;
        queue->multiFecLastBlockNumber = (nvPacket->multiFecBlocks >> 6) & 0x3;

        queue->stats.packetCountVideo += queue->bufferDataPackets;
        queue->stats.packetCountFec += queue->bufferParityPackets;
    }

    // Reject packets above our FEC queue valid sequence number range
    if (isBefore16(queue->bufferHighestSequenceNumber, packet->sequenceNumber)) {
        return RTPF_RET_REJECTED;
    }

    LC_ASSERT_VT(!queue->fecPercentage || U16(packet->sequenceNumber - fecIndex) == queue->bufferLowestSequenceNumber);
    LC_ASSERT_VT((nvPacket->fecInfo & 0xFF0) >> 4 == queue->fecPercentage);
    LC_ASSERT_VT((nvPacket->fecInfo & 0xFFC00000) >> 22 == queue->bufferDataPackets);

    // Verify that the legacy non-multi-FEC compatibility code works
    LC_ASSERT_VT(queue->multiFecCapable || fecCurrentBlockNumber == 0);
    LC_ASSERT_VT(queue->multiFecCapable || queue->multiFecLastBlockNumber == 0);

    // Multi-block FEC details must remain the same within a single frame
    LC_ASSERT_VT(fecCurrentBlockNumber == queue->multiFecCurrentBlockNumber);
    LC_ASSERT_VT(((nvPacket->multiFecBlocks >> 6) & 0x3) == queue->multiFecLastBlockNumber);

    LC_ASSERT_VT(length - dataOffset <= StreamConfig.packetSize);  // §REVIEW-1223 U1（上游 632b66f）：host 可以送小一點的
    if (!queuePacket(queue, packetEntry, packet, length, !isBefore16(packet->sequenceNumber, queue->bufferFirstParitySequenceNumber), false)) {
        return RTPF_RET_REJECTED;
    }
    else {
        // §ABR-ADAPT：queuePacket 回 false 的是複本，不會進到這裡。FEC 還原合成的封包不走這條。
        FB_ON_ACCEPTED(queue, queue->currentFrameNumber, packet->sequenceNumber, fbPayloadLen(length, dataOffset));
        GS_ON_ACCEPTED(queue, U16(packet->sequenceNumber - queue->bufferLowestSequenceNumber));  // §PERF-1113 A48（量測）
        if (queue->mlMeas) {
            // §VR-REPAIR-RTT（量測）：block 內的停頓。receivedHighestSequenceNumber 還是這個封包之前的值（下面才更新）
            msNoteAccepted(queue, queue->pendingFecBlockList.count > 1 &&
                                  isBefore16(U16(queue->receivedHighestSequenceNumber + 1), packet->sequenceNumber));
        }

        // Update total missing packet count
        if (queue->pendingFecBlockList.count == 1) {
            // Initialize counts and highest seqnum on the first packet
            LC_ASSERT(queue->missingPackets == 0);
            LC_ASSERT(queue->receivedHighestSequenceNumber == 0);
            queue->missingPackets += U16(packet->sequenceNumber - queue->bufferLowestSequenceNumber);
            queue->receivedHighestSequenceNumber = packet->sequenceNumber;
        }
        else if (isBefore16(queue->receivedHighestSequenceNumber, packet->sequenceNumber)) {
            // If we receive a packet above the highest sequence number,
            // adjust our missing packets count based on that new sequence number.
            queue->missingPackets += U16(packet->sequenceNumber - queue->receivedHighestSequenceNumber - 1);
            queue->receivedHighestSequenceNumber = packet->sequenceNumber;
        }
        else {
            // If we receive a packet behind the highest sequence number, but
            // queuePacket() accepted it, we must have received a missing packet.
            LC_ASSERT(queue->missingPackets > 0);
            queue->missingPackets--;
        }

        // We explicitly assert less-than because we know we received at least one packet (this one)
        LC_ASSERT(queue->missingPackets < queue->bufferDataPackets + queue->bufferParityPackets);

        if (isBefore16(packet->sequenceNumber, queue->bufferFirstParitySequenceNumber)) {
            queue->receivedDataPackets++;
            LC_ASSERT(queue->receivedDataPackets <= queue->bufferDataPackets);
        }
        else {
            queue->receivedParityPackets++;
            LC_ASSERT(queue->receivedParityPackets <= queue->bufferParityPackets);
        }

        // Try to submit this frame. If we haven't received enough packets,
        // this will fail and we'll keep waiting.
        if (reconstructFrame(queue) == 0) {
            GS_ON_BLOCK_END(queue, true);  // §PERF-1113 A48（量測）：靠 FEC 還原的 block 缺了哪些

            // Stage the complete FEC block for use once reassembly is complete
            stageCompleteFecBlock(queue);

            // stageCompleteFecBlock() should have consumed all pending FEC data
            LC_ASSERT(queue->pendingFecBlockList.head == NULL);
            LC_ASSERT(queue->pendingFecBlockList.tail == NULL);
            LC_ASSERT(queue->pendingFecBlockList.count == 0);

            // If we're not yet at the last FEC block for this frame, move on to the next block.
            // Otherwise, the frame is complete and we can move on to the next frame.
            if (queue->multiFecCurrentBlockNumber < queue->multiFecLastBlockNumber) {
                // Move on to the next FEC block for this frame
                queue->multiFecCurrentBlockNumber++;
            }
            else {
                // Submit all FEC blocks to the depacketizer
                submitCompletedFrame(queue);

                // submitCompletedFrame() should have consumed all completed FEC data
                LC_ASSERT(queue->completedFecBlockList.head == NULL);
                LC_ASSERT(queue->completedFecBlockList.tail == NULL);
                LC_ASSERT(queue->completedFecBlockList.count == 0);

                // Continue to the next frame
                queue->currentFrameNumber++;
                queue->multiFecCurrentBlockNumber = 0;
            }
        }

        return RTPF_RET_QUEUED;
    }
}

