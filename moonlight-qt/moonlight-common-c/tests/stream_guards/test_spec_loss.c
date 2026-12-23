// §FLAT-SPEC-LOSS 的測試：把真的 RtpVideoQueue.c 連進來，餵它缺一段的幀，看「提早判定這一幀救不回」
// （notifyFrameLost 的 speculative＝true）在哪些情況會發生。
//
//   沒有多連線                      → 會（上游原本的行為，對照組）
//   多連線、mlSpecLoss＝false        → 不會（VR 場次與「有東西可等」的 2D 場次：維持原狀）
//   多連線、mlSpecLoss＝true         → 會，而且同一幀只報一次；下一幀到的時候不重複報
//   收過亂序封包／判錯過一次          → 停用（亂序保護照舊）
//   缺的數量補得回來                  → 不會
//
//   丟幀只能靠 IDR 恢復的場次        → 不會（§REVIEW-1223 U1）
//
// 另外測回報的範圍（多個 FEC block 的幀丟掉之後，下一幀整個不見也要報；報到最後放棄的那一幀）與 host 送得比要求小時
// 補回來的封包長度（§REVIEW-1223 U1）。也看回報給 host 的缺包總數：同一次丟失不可以算兩次。
//
// mlSpecLoss 平常由 VideoStream.c 每個封包設定（sgFlatSpecLoss）；這裡直接設欄位。封包的組法照 vr_repair_sim/sim.c。
#include "Limelight-internal.h"
#include "VrMultiLink.h"
#include "rswrapper.h"
#include "StreamGuards.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int AppVersionQuad[4] = { 7, 1, 431, -1 };
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
int VrFlags = 0;
int NegotiatedVideoFormat = 0;

int PltCreateMutex(PLT_MUTEX* mutex) { (void)mutex; return 0; }
void PltDeleteMutex(PLT_MUTEX* mutex) { (void)mutex; }
void PltLockMutex(PLT_MUTEX* mutex) { (void)mutex; }
void PltUnlockMutex(PLT_MUTEX* mutex) { (void)mutex; }

static uint64_t g_now = 1000000;
uint64_t PltGetMicroseconds(void) { return g_now++; }

static void quietLog(const char* fmt, ...) { (void)fmt; }

static int g_fail;
static int g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

// ── 佇列的外部相依 ──
static int g_specCount, g_lostCount, g_fecStatusCount, g_doneCount;
static unsigned g_missingSum;  // 回報給 host 的缺包總數
static unsigned g_lastSpecFrame, g_lastDoneFrame, g_lastLostFrame;
static bool g_noIdrNeeded = true;
static int g_minLen, g_maxLen;

bool lossRecoversWithoutIdr(void) { return g_noIdrNeeded; }

void connectionSawFrame(uint32_t frameIndex) { (void)frameIndex; }
void vrmlNoteVideoUsed(int linkIdx) { (void)linkIdx; }
int vrmlSendCtrl(const unsigned char* tlv, int length) { (void)tlv; (void)length; return 0; }
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS s) {
    g_fecStatusCount++;
    g_missingSum += BE16(s->missingPacketsBeforeHighestReceived);
}

void notifyFrameLost(unsigned int frameNumber, bool speculative) {
    if (speculative) {
        g_specCount++;
        g_lastSpecFrame = frameNumber;
    }
    else {
        g_lostCount++;
        g_lastLostFrame = frameNumber;
    }
}

void queueRtpPacket(PRTPV_QUEUE_ENTRY e) {
    PRTP_PACKET p = e->packet;
    PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(((char*)p) + sizeof(*p) + 4);
    if (g_lastDoneFrame != nv->frameIndex) {
        g_lastDoneFrame = nv->frameIndex;
        g_doneCount++;
    }
    if (g_minLen == 0 || e->length < g_minLen) g_minLen = e->length;
    if (e->length > g_maxLen) g_maxLen = e->length;
    free(p);
}

// ── 封包：每幀一個 FEC block，6 個 data＋2 個 parity ──
#define T_D   6
#define T_P   2
#define T_BT  (T_D + T_P)
#define T_PCT 33  // 佇列用它算 parity 數：(6 x 33 + 99) / 100 = 2，要和 T_P 一致（34 會算成 3，還原出來的封包是錯的）
#define MAXF  16

static int g_blocksize;
static uint8_t* g_frame[MAXF + 1];
static RTP_VIDEO_QUEUE q;

static uint16_t lowSeq(int n) { return (uint16_t)(100 + (n - 1) * T_BT); }

// 一個 FEC block。size＝每個封包在線上的大小（host 可以送得比要求小），seq＝第一個封包的序號
static uint8_t* buildBlock(int n, int seq, int block, int lastBlock, int size) {
    uint8_t* sp[T_BT];
    uint8_t* mem = calloc((size_t)T_BT, (size_t)size);
    reed_solomon* rs;
    int x;

    for (x = 0; x < T_BT; x++) {
        sp[x] = mem + (size_t)x * (size_t)size;
    }
    for (x = 0; x < T_D; x++) {
        PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(sp[x] + 16);
        nv->frameIndex = (uint32_t)n;
        nv->streamPacketIndex = ((uint32_t)seq + (uint32_t)x) << 8;
        nv->multiFecFlags = 0x10;
        nv->flags = FLAG_CONTAINS_PIC_DATA | (block == 0 && x == 0 ? FLAG_SOF : 0) |
                    (block == lastBlock && x == T_D - 1 ? FLAG_EOF : 0);
        memset(sp[x] + 32, 0x40 + x, (size_t)size - 32);
    }
    rs = reed_solomon_new(T_D, T_P);
    reed_solomon_encode(rs, sp, T_BT, size);
    reed_solomon_release(rs);
    for (x = 0; x < T_BT; x++) {
        PRTP_PACKET rtp = (PRTP_PACKET)sp[x];
        PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(sp[x] + 16);
        nv->fecInfo = ((uint32_t)x << 12) | ((uint32_t)T_D << 22) | ((uint32_t)T_PCT << 4);
        rtp->header = 0x80 | FLAG_EXTENSION;
        rtp->sequenceNumber = (uint16_t)(seq + x);
        rtp->timestamp = (uint32_t)(n * 1500);  // 60 fps、90 kHz
        rtp->ssrc = 0;
        nv->multiFecFlags = 0x10;
        nv->multiFecBlocks = (uint8_t)(((lastBlock << 2) | block) << 4);
        nv->frameIndex = (uint32_t)n;
    }
    return mem;
}

static void buildFrame(int n) {
    g_frame[n] = buildBlock(n, lowSeq(n), 0, 0, g_blocksize);
}

static bool g_multiLink, g_specLoss;

static int deliverPacket(const uint8_t* packet, int size) {
    const int bufferSize = g_blocksize + (int)sizeof(RTPV_QUEUE_ENTRY);
    char* buffer = malloc((size_t)bufferSize);
    int st;

    memcpy(buffer, packet, (size_t)size);
    // 每個封包前設定，和 VideoStream.c 一樣（補包關著、只有一條連線在送：不等、不回報）
    q.multiLink = g_multiLink;
    q.mlSpecLoss = g_specLoss;
    q.mlRepair = false;
    q.mlHoldDual = false;
    q.mlHoldMaxUs = 0;
    q.mlRxLink = 0;
    st = RtpvAddPacket(&q, (PRTP_PACKET)buffer, size, (PRTPV_QUEUE_ENTRY)&buffer[g_blocksize]);
    if (st == RTPF_RET_REJECTED) {
        free(buffer);
    }
    g_now += 100;
    return st;
}

static int deliver(int n, int shard) {
    return deliverPacket(g_frame[n] + (size_t)shard * (size_t)g_blocksize, g_blocksize);
}

static void deliverAll(int n) {
    int x;
    for (x = 0; x < T_BT; x++) {
        deliver(n, x);
    }
}

static void reset(bool multiLink, bool specLoss) {
    RtpvCleanupQueue(&q);
    RtpvInitializeQueue(&q);
    g_multiLink = multiLink;
    g_specLoss = specLoss;
    g_specCount = g_lostCount = g_fecStatusCount = g_doneCount = 0;
    g_lastSpecFrame = g_lastDoneFrame = g_lastLostFrame = 0;
    g_noIdrNeeded = true;
    g_minLen = g_maxLen = 0;
    g_missingSum = 0;
    deliverAll(1);  // 第 1 幀完整：建立基準
    CHECK(g_doneCount == 1);
}

int main(void) {
    int n;

    StreamConfig.packetSize = 1024;
    StreamConfig.fps = 60;
    ListenerCallbacks.logMessage = quietLog;
    g_blocksize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    reed_solomon_init();
    for (n = 1; n <= MAXF; n++) {
        buildFrame(n);
    }
    RtpvInitializeQueue(&q);

    // 判斷式本身（VideoStream.c 用它設 mlSpecLoss）
    CHECK(sgFlatSpecLoss(true, false, false, false));
    CHECK(!sgFlatSpecLoss(false, false, false, false));  // 沒有多連線：這個欄位不適用（佇列走原本的路）
    CHECK(!sgFlatSpecLoss(true, true, false, false));    // VR 場次
    CHECK(!sgFlatSpecLoss(true, false, true, false));    // 補包開著
    CHECK(!sgFlatSpecLoss(true, false, false, true));    // 兩條連線在送
    CHECK(!sgFlatSpecLoss(true, true, true, true));

    // a. 沒有多連線（對照組）：第 2 幀只到第 0、5 個，中間缺 4 個 > 2 個 parity → 提早判定
    reset(false, false);
    deliver(2, 0);
    CHECK(g_specCount == 0);
    deliver(2, 5);
    CHECK(g_specCount == 1 && g_lastSpecFrame == 2);
    printf("  a no multi-link, 4 of 8 missing            -> early report: %d\n", g_specCount);

    // b. 多連線、mlSpecLoss＝false（VR、或 2D 有東西可等）：不提早判定，等下一幀到才報
    reset(true, false);
    deliver(2, 0);
    deliver(2, 5);
    deliver(2, 6);
    deliver(2, 7);
    CHECK(g_specCount == 0 && g_lostCount == 0);
    deliver(3, 0);
    CHECK(g_specCount == 0 && g_lostCount == 1);
    printf("  b multi-link, flag off (VR / repair on)    -> early report: %d, reported when next frame starts: %d\n",
           g_specCount, g_lostCount);

    // c. 多連線、mlSpecLoss＝true：和 a 相同的時刻提早判定；同一幀之後的封包不再報；下一幀到也不重複報
    reset(true, true);
    deliver(2, 0);
    CHECK(g_specCount == 0);
    deliver(2, 5);
    CHECK(g_specCount == 1 && g_lastSpecFrame == 2);
    deliver(2, 6);
    deliver(2, 7);
    CHECK(g_specCount == 1);
    CHECK(g_fecStatusCount == 0);
    deliverAll(3);
    CHECK(g_specCount == 1 && g_lostCount == 0);  // 已經報過，不重複
    CHECK(g_fecStatusCount == 1);                 // 這一幀最後的 FEC 狀態照送
    CHECK(g_doneCount == 2 && g_lastDoneFrame == 3);
    printf("  c multi-link, flag on (2D, nothing to wait) -> early report: %d, repeated at next frame: %d\n",
           g_specCount, g_lostCount);

    // d. 缺的數量補得回來（缺 2 個＝parity 數）：不報，之後補齊照常還原
    reset(true, true);
    deliver(2, 0);
    deliver(2, 3);
    CHECK(g_specCount == 0);
    deliver(2, 4);
    deliver(2, 5);
    deliver(2, 6);
    deliver(2, 7);
    CHECK(g_specCount == 0 && g_lostCount == 0);
    CHECK(g_doneCount == 2 && g_lastDoneFrame == 2);

    // e. 先收過亂序封包（第 2 幀的 1 比 2 晚到）：這一場的推測停用，第 3 幀缺一大段也不提早判定
    reset(true, true);
    deliver(2, 0);
    deliver(2, 2);
    deliver(2, 1);
    for (n = 3; n < T_BT; n++) {
        deliver(2, n);
    }
    CHECK(g_doneCount == 2);
    deliver(3, 0);
    deliver(3, 5);
    CHECK(g_specCount == 0);
    printf("  e multi-link, flag on, reordering seen     -> early report: %d\n", g_specCount);

    // f. 判錯：提早報了之後缺的封包才到（另一條連線剛開始送）。幀照常收齊、不可當掉，之後停用
    reset(true, true);
    deliver(2, 0);
    deliver(2, 5);
    CHECK(g_specCount == 1);
    deliver(2, 1);
    deliver(2, 2);
    deliver(2, 3);
    deliver(2, 4);
    CHECK(g_doneCount == 2 && g_lastDoneFrame == 2);
    deliver(3, 0);
    deliver(3, 5);
    CHECK(g_specCount == 1);  // 沒有再報
    printf("  f wrong guess, missing packets arrive late -> frame still completes: %s, further early reports: %d\n",
           g_lastDoneFrame == 2 ? "yes" : "NO", g_specCount - 1);

    // g. 旗標在幀的中途才打開（補包剛關掉）：下一個封包就判定
    reset(true, false);
    deliver(2, 0);
    deliver(2, 5);
    CHECK(g_specCount == 0);
    g_specLoss = true;
    deliver(2, 6);
    CHECK(g_specCount == 1 && g_lastSpecFrame == 2);

    // h. 丟幀只能靠 IDR 恢復的場次：和 a 相同的封包，不提早判定；下一幀到才報
    reset(false, false);
    g_noIdrNeeded = false;
    deliver(2, 0);
    deliver(2, 5);
    CHECK(g_specCount == 0);
    deliver(3, 0);
    CHECK(g_specCount == 0 && g_lostCount == 1 && g_lastLostFrame == 2);

    // i. 兩個 FEC block 的第 2 幀救不回，接著第 3 幀整個不見：第 3 幀也要報
    {
        const int seq2 = lowSeq(1) + T_BT;
        uint8_t* b0 = buildBlock(2, seq2, 0, 1, g_blocksize);
        uint8_t* b1 = buildBlock(2, seq2 + T_BT, 1, 1, g_blocksize);
        uint8_t* f4 = buildBlock(4, seq2 + 3 * T_BT, 0, 0, g_blocksize);

        reset(false, false);
        deliverPacket(b0, g_blocksize);
        deliverPacket(b1, g_blocksize);
        CHECK(g_lostCount == 1 && g_lastLostFrame == 2);
        deliverPacket(f4, g_blocksize);
        CHECK(g_lostCount == 2 && g_lastLostFrame == 3);
        printf("  i frame lost after a multi-block loss      -> reports: %d, last reported frame: %u\n",
               g_lostCount, g_lastLostFrame);
        free(b0);
        free(b1);
        free(f4);
    }

    // j. 第 2、3 幀不見，第 4 幀只到第二個 block：報到第 4 幀。第 2 幀已提早報過時，後面兩幀仍要報
    {
        const int seq4 = lowSeq(1) + 3 * T_BT;
        uint8_t* b1 = buildBlock(4, seq4 + T_BT, 1, 1, g_blocksize);

        reset(false, false);
        deliverPacket(b1, g_blocksize);
        CHECK(g_lostCount == 1 && g_lastLostFrame == 4);

        reset(false, false);
        deliver(2, 0);
        deliver(2, 5);
        CHECK(g_specCount == 1 && g_lastSpecFrame == 2);
        deliverPacket(b1, g_blocksize);
        CHECK(g_lostCount == 1 && g_lastLostFrame == 4);
        free(b1);
    }

    // k. host 送的封包比要求小：補回來的封包要和收到的一樣大
    {
        const int size = g_blocksize - 208;
        uint8_t* f2 = buildBlock(2, lowSeq(2), 0, 0, size);
        int x;

        reset(false, false);
        g_minLen = g_maxLen = 0;
        for (x = 0; x < T_BT; x++) {
            if (x != 2) {
                deliverPacket(f2 + (size_t)x * (size_t)size, size);
            }
        }
        CHECK(g_doneCount == 2 && g_lastDoneFrame == 2);
        CHECK(g_minLen == size && g_maxLen == size);
        printf("  k host sends %d-byte packets (%d requested) -> recovered packet: %d\n", size, g_blocksize, g_maxLen);
        free(f2);
    }

    // l. 回報給 host 的缺包數：同一次丟失只算一次，和這場能不能不靠 IDR 恢復無關（host 的自動碼率照這個數字降）
    for (n = 0; n < 2; n++) {
        const bool noIdr = n == 0;

        // 第 2 幀中間缺 4 個、下一幀接著到：只有真實的那 4 個
        reset(false, false);
        g_noIdrNeeded = noIdr;
        deliver(2, 0);
        deliver(2, 5);
        deliver(2, 6);
        deliver(2, 7);
        deliverAll(3);
        CHECK(g_specCount == (noIdr ? 1 : 0));
        CHECK(g_fecStatusCount == 1 && g_missingSum == 4);
        printf("  l 4 of 8 missing, %-15s         -> reports: %d, missing: %u\n",
               noIdr ? "RFI session" : "IDR-only session", g_fecStatusCount, g_missingSum);

        // 第 2 幀同上、第 3 幀整個不見：4 個，加上第 3 幀的 8 個
        reset(false, false);
        g_noIdrNeeded = noIdr;
        deliver(2, 0);
        deliver(2, 5);
        deliverAll(4);
        CHECK(g_fecStatusCount == 2 && g_missingSum == 4 + T_BT);

        // 缺的在幀尾（看不出中間少了什麼）：估一整幀，維持原狀
        reset(false, false);
        g_noIdrNeeded = noIdr;
        deliver(2, 0);
        deliver(2, 1);
        deliverAll(3);
        CHECK(g_fecStatusCount == 2 && g_missingSum == T_BT);
    }

    printf("%s: %d checks, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
