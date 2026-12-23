// VipleStream 2.0 §VR-AV1-LOSS：影像重組（VideoDepacketizer.c）的離線模擬器（模型，不是實測）。
//
// 把真的 VideoDepacketizer.c 接上假的時鐘與自己組出來的 RTP 影片封包，其餘相依（控制通道、解碼器、佇列、
// 時鐘、log）全部用替身，每一次呼叫都印成一行「軌跡」。測試（scen.py、diff.py、fuzz.py）只看這份軌跡。
//
// 封包的樣子照 Sunshine（AppVersionQuad＝7.1.431，IS_SUNSHINE）：RTP 表頭 12 B＋NV_VIDEO_PACKET 16 B＋酬載 64 B。
// 每一幀的第一個封包帶幀標頭：VR 場次是 24 B 的 0x81（VIPLE_VR_FRAME_HEADER），平面場次是 8 B 的 0x01；
// byte 3 是幀型別（1＝P、2＝IDR、4＝intra refresh、5＝參考已失效的 P），byte 4–5 是最後一個封包的酬載長度（固定 64）。
// AV1 不解析位元流，IDR 由幀標頭決定；HEVC 由位元流決定（IDR＝VPS／SPS／PPS／IDR_N_LP 切片，P＝TRAIL_R）。
// 解碼器是 direct-submit（CAPABILITY_DIRECT_SUBMIT），送進去的每一張都印 DEC。
//
// 假時鐘：每讀一次 PltGetMicroseconds 前進 1 µs（和 vr_repair_sim 一樣：程式在舊路徑上多讀一次時鐘，log 裡的毫秒數
// 就可能不同）。幀 n 的第一個封包在 n×幀間隔（預設 120 fps）送到，同一幀相鄰封包隔 50 µs；時鐘只往前走。
//
// 編譯開關：-DSIM_OLD＝連改動前的 VideoDepacketizer.c（沒有 videoDepacketizerHoldForIdr，指令 H 會直接結束）。
//
// 指令（從 stdin 讀，空白分隔；# 到行尾是註解）：
//   init vr=<旗標> fmt=av1|hevc rfi=0|1 [fps=120]   設定 VrFlags（十進位或 0x 十六進位）並呼叫 initializeVideoDepacketizer
//   f <n> <型> [k]     送第 n 幀，k 個封包（預設 3）。型：I＝IDR、P、R＝intra refresh（VR 標頭帶 REFRESH_DONE）、V＝參考已失效的 P（VR 標頭同樣帶 REFRESH_DONE）
//   c <n> <型> [k]     送第 n 幀但中間少一個封包（k≥3；FEC 沒發現、streamPacketIndex 對不上的那條路）
//   b <n> <型> [k]     送第 n 幀但最後酬載長度不合理（只對 AV1 有作用）
//   L <n> <0|1>        notifyFrameLost(n, speculative)
//   H                  videoDepacketizerHoldForIdr()
//   need               下一張送進解碼器的幀回 DR_NEED_IDR
//   t <ms>             時鐘往前走 ms
//   rtt <ms>           LiGetEstimatedRttInfo 回這個值（-1＝拿不到，預設）
//   x                  destroyVideoDepacketizer()
// 軌跡（stdout）：
//   EV …               收到的指令（原樣）
//   DEC <n> I|P        送進解碼器
//   IDRREQ             LiRequestIdrFrame()
//   LOSS <a> <b>       connectionDetectedFrameLoss(a, b)
//   RCV <n> <ltr>      connectionReceivedCompleteFrame
//   VRF <n> <旗標> <isIdr>   vrRecoveryOnFrame
//   KEY                notifyKeyFrameReceived()
//   LOG <內容>         Limelog
#include "Limelight-internal.h"
#include "VrMultiLink.h"
#include "VipleVr.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

int AppVersionQuad[4] = {7, 1, 431, -1};
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
int VrFlags = 0;
int NegotiatedVideoFormat = 0;

// ── 假時鐘 ──
static uint64_t g_now = 1000000000ull;  // 從 1000 秒開始（「上一次印 log 的時刻＝0」那幾個判斷才走得到）
uint64_t PltGetMicroseconds(void) {
    const uint64_t t = g_now;
    g_now += 1;
    return t;
}
uint64_t PltGetMillis(void) { return PltGetMicroseconds() / 1000; }

// ── 控制通道與其他相依的替身 ──
static bool g_rfi = false;
static int g_rttMs = -1;
static bool g_idrReqValid = false;
static uint32_t g_idrReqMs = 0;
static int g_needIdr = 0;

void LiRequestIdrFrame(void) {
    printf("IDRREQ\n");
    g_idrReqMs = (uint32_t) PltGetMillis();  // 同 ControlStream.c：記下時刻給 §IDR-RETRY
    g_idrReqValid = true;
}
bool idrRequestLastTimeMs(uint32_t* lastMs) {
    if (!g_idrReqValid) return false;
    *lastMs = g_idrReqMs;
    return true;
}
void connectionDetectedFrameLoss(uint32_t startFrame, uint32_t endFrame) { printf("LOSS %u %u\n", startFrame, endFrame); }
void connectionReceivedCompleteFrame(uint32_t frameIndex, bool frameIsLTR) { printf("RCV %u %d\n", frameIndex, (int) frameIsLTR); }
void vrRecoveryOnFrame(uint32_t frameIndex, uint8_t vrFrameFlags, bool isIdr) {
    printf("VRF %u 0x%02x %d\n", frameIndex, vrFrameFlags, (int) isIdr);
}
void notifyKeyFrameReceived(void) { printf("KEY\n"); }
bool isReferenceFrameInvalidationEnabled(void) { return g_rfi; }
bool LiGetCurrentHostDisplayHdrMode(void) { return false; }
bool LiGetEstimatedRttInfo(uint32_t* estimatedRtt, uint32_t* estimatedRttVariance) {
    if (g_rttMs < 0) return false;
    *estimatedRtt = (uint32_t) g_rttMs;
    if (estimatedRttVariance) *estimatedRttVariance = 0;
    return true;
}
int vrmlCtrlRttMsAt(uint64_t nowMs) { (void) nowMs; return -1; }
bool RtpvLossLogDropped(uint32_t frames, uint64_t nowUs) { (void) frames; (void) nowUs; return true; }

// direct-submit 時佇列只會被初始化、清空、銷毀
int LbqInitializeLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q, int sizeBound) { memset(q, 0, sizeof(*q)); q->sizeBound = sizeBound; return 0; }
int LbqOfferQueueItem(PLINKED_BLOCKING_QUEUE q, void* data, PLINKED_BLOCKING_QUEUE_ENTRY entry) {
    (void) q; (void) data; (void) entry;
    printf("ERROR LbqOfferQueueItem with a direct-submit decoder\n");
    exit(3);
}
int LbqWaitForQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) { (void) q; (void) data; return LBQ_INTERRUPTED; }
int LbqPollQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) { (void) q; (void) data; return LBQ_NO_ELEMENT; }
int LbqPeekQueueElement(PLINKED_BLOCKING_QUEUE q, void** data) { (void) q; (void) data; return LBQ_NO_ELEMENT; }
PLINKED_BLOCKING_QUEUE_ENTRY LbqDestroyLinkedBlockingQueue(PLINKED_BLOCKING_QUEUE q) { (void) q; return NULL; }
PLINKED_BLOCKING_QUEUE_ENTRY LbqFlushQueueItems(PLINKED_BLOCKING_QUEUE q) { (void) q; return NULL; }
void LbqSignalQueueShutdown(PLINKED_BLOCKING_QUEUE q) { (void) q; }
void LbqSignalQueueUserWake(PLINKED_BLOCKING_QUEUE q) { (void) q; }
int LbqGetItemCount(PLINKED_BLOCKING_QUEUE q) { (void) q; return 0; }

static void limelogCb(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    size_t n;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    printf("LOG %s\n", buf);
}

static int submitCb(PDECODE_UNIT du) {
    printf("DEC %d %c\n", du->frameNumber, du->frameType == FRAME_TYPE_IDR ? 'I' : 'P');
    if (g_needIdr) {
        g_needIdr = 0;
        return DR_NEED_IDR;
    }
    return DR_OK;
}

// ── 封包 ──
#define PAYLOAD 64
static uint32_t g_spi = 0;          // streamPacketIndex（server 每送一個封包加 1）
static uint16_t g_rtpSeq = 0;
static uint64_t g_frameUs = 8333;   // 幀間隔
static bool g_init = false;

static int typeByte(char t) {
    switch (t) {
    case 'I': return 2;
    case 'P': return 1;
    case 'R': return 4;
    case 'V': return 5;
    default: printf("ERROR bad frame type %c\n", t); exit(2);
    }
}

// 第一個封包的酬載（幀標頭＋位元流開頭）
static void fillFirst(uint8_t* p, char t, uint16_t lastLen) {
    const bool vr = (VrFlags & VIPLE_VR_SF_ENABLED) != 0;
    const int hs = vr ? VIPLE_VR_FRAME_HEADER_SIZE : 8;
    uint8_t* bs = p + hs;

    // §REVIEW-1215 R083：拿掉沒用到、卻被 (void) 讀取的未初始化區域變數 i
    memset(p, 0xAA, PAYLOAD);
    if (vr) {
        VIPLE_VR_FRAME_HEADER h;
        memset(&h, 0, sizeof(h));
        h.headerType = VIPLE_VR_FRAME_HEADER_TYPE;
        h.frameProcessingLatency = 30;
        h.frameType = (uint8_t) typeByte(t);
        h.lastPayloadLen = lastLen;
        h.vrFlags = VIPLE_VR_FF_POSE_VALID | (t == 'R' || t == 'V' ? VIPLE_VR_FF_REFRESH_DONE : 0);
        h.renderRot[0] = 0;
        memcpy(p, &h, sizeof(h));
    }
    else {
        p[0] = 0x01;
        p[1] = 30; p[2] = 0;
        p[3] = (uint8_t) typeByte(t);
        p[4] = (uint8_t) (lastLen & 0xFF); p[5] = (uint8_t) (lastLen >> 8);
        p[6] = 0; p[7] = 0;
    }
    if (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_H265) {
        static const uint8_t idr[] = {
            0, 0, 0, 1, 0x40, 0x01, 0x0C, 0x01,        // VPS
            0, 0, 0, 1, 0x42, 0x01, 0x01, 0x01,        // SPS
            0, 0, 0, 1, 0x44, 0x01, 0xC1,              // PPS
            0, 0, 0, 1, 0x28, 0x01, 0xAF               // IDR_N_LP（type 20）
        };
        static const uint8_t pf[] = {0, 0, 0, 1, 0x02, 0x01, 0xD0};  // TRAIL_R
        if (t == 'I') memcpy(bs, idr, sizeof(idr));
        else memcpy(bs, pf, sizeof(pf));
    }
}

static void sendFrame(uint32_t n, char t, int k, int mode /* 0 正常、1 中間少一個、2 長度不合理 */) {
    int i;
    uint64_t target = (uint64_t) 1000000000ull + (uint64_t) n * g_frameUs;
    if (g_now < target) g_now = target;
    for (i = 0; i < k; i++) {
        const size_t pktLen = sizeof(RTP_PACKET) + sizeof(NV_VIDEO_PACKET) + PAYLOAD;
        uint8_t* buf;
        PRTP_PACKET rtp;
        PNV_VIDEO_PACKET nv;
        PRTPV_QUEUE_ENTRY qe;
        uint8_t flags = FLAG_CONTAINS_PIC_DATA;
        uint32_t spi = g_spi++;

        if (mode == 1 && i == k / 2 && k >= 3) {
            continue;  // 在路上掉了，FEC 沒有發現
        }
        // 封包與佇列項目放在同一塊（同 RtpVideoQueue）：queueRtpPacket 會把項目的記憶體拿去當 NAL 串的節點，
        // 之後 free(packet) 一起釋放
        buf = calloc(1, pktLen + sizeof(RTPV_QUEUE_ENTRY) + 16);
        rtp = (PRTP_PACKET) buf;
        nv = (PNV_VIDEO_PACKET) (buf + sizeof(RTP_PACKET));
        qe = (PRTPV_QUEUE_ENTRY) (buf + ((pktLen + 15) & ~(size_t) 15));
        rtp->header = 0x80;
        rtp->packetType = 0x60;
        rtp->sequenceNumber = g_rtpSeq++;
        rtp->timestamp = n * 750;
        if (i == 0) flags |= FLAG_SOF;
        if (i == k - 1) flags |= FLAG_EOF;
        nv->streamPacketIndex = spi << 8;
        nv->frameIndex = n;
        nv->flags = flags;
        nv->extraFlags = 0;
        nv->multiFecFlags = 0x10;
        nv->multiFecBlocks = 0;
        nv->fecInfo = 0;
        if (i == 0) {
            fillFirst((uint8_t*) (nv + 1), t, (uint16_t) (mode == 2 ? 200 : PAYLOAD));
        }
        else {
            memset((uint8_t*) (nv + 1), 0xAA, PAYLOAD);
        }
        memset(qe, 0, sizeof(*qe));
        qe->packet = rtp;
        qe->length = (int) pktLen;
        qe->receiveTimeUs = g_now;
        qe->presentationTimeUs = (uint64_t) n * g_frameUs;
        qe->rtpTimestamp = rtp->timestamp;
        qe->isParity = false;
        queueRtpPacket(qe);
        g_now += 50;
    }
}

static uint32_t parseNum(const char* s) { return (uint32_t) strtoul(s, NULL, 0); }

int main(void) {
    char tok[64];
    VideoCallbacks.submitDecodeUnit = submitCb;
    VideoCallbacks.capabilities = CAPABILITY_DIRECT_SUBMIT;
    ListenerCallbacks.logMessage = limelogCb;
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);

    while (scanf("%63s", tok) == 1) {
        if (tok[0] == '#') {
            int ch;
            while ((ch = getchar()) != EOF && ch != '\n') {}
            continue;
        }
        if (!strcmp(tok, "init")) {
            char a[64];
            VrFlags = 0; NegotiatedVideoFormat = VIDEO_FORMAT_AV1_MAIN8; g_rfi = false; g_frameUs = 8333;
            printf("EV init");
            // 參數一直讀到下一個指令；這裡規定 init 一定是 4 個 key=value 以內，遇到不含 = 的字就停
            while (1) {
                int ch;
                while ((ch = getchar()) == ' ' || ch == '\t') {}
                if (ch == EOF || ch == '\n' || ch == '\r') break;
                ungetc(ch, stdin);
                if (scanf("%63s", a) != 1) break;
                printf(" %s", a);
                if (!strncmp(a, "vr=", 3)) VrFlags = (int) parseNum(a + 3);
                else if (!strcmp(a, "fmt=av1")) NegotiatedVideoFormat = VIDEO_FORMAT_AV1_MAIN8;
                else if (!strcmp(a, "fmt=hevc")) NegotiatedVideoFormat = VIDEO_FORMAT_H265;
                else if (!strncmp(a, "rfi=", 4)) g_rfi = parseNum(a + 4) != 0;
                else if (!strncmp(a, "fps=", 4)) g_frameUs = 1000000ull / parseNum(a + 4);
                else { printf("\nERROR bad init arg %s\n", a); return 2; }
            }
            printf("\n");
            g_spi = 0;
            initializeVideoDepacketizer(1024);
            g_init = true;
        }
        else if (!strcmp(tok, "f") || !strcmp(tok, "c") || !strcmp(tok, "b")) {
            char ns[32], ts[8];
            int k = 3;
            int ch;
            if (scanf("%31s %7s", ns, ts) != 2) { printf("ERROR bad %s\n", tok); return 2; }
            while ((ch = getchar()) == ' ' || ch == '\t') {}
            if (ch >= '0' && ch <= '9') { ungetc(ch, stdin); if (scanf("%d", &k) != 1) return 2; }
            else if (ch != EOF) ungetc(ch, stdin);
            printf("EV %s %s %s %d\n", tok, ns, ts, k);
            sendFrame(parseNum(ns), ts[0], k, tok[0] == 'f' ? 0 : (tok[0] == 'c' ? 1 : 2));
        }
        else if (!strcmp(tok, "L")) {
            char ns[32], ss[8];
            if (scanf("%31s %7s", ns, ss) != 2) return 2;
            printf("EV L %s %s\n", ns, ss);
            notifyFrameLost(parseNum(ns), atoi(ss) != 0);
        }
        else if (!strcmp(tok, "H")) {
            printf("EV H\n");
#ifdef SIM_OLD
            printf("ERROR H is not available in the old depacketizer\n");
            return 2;
#else
            videoDepacketizerHoldForIdr();
#endif
        }
        else if (!strcmp(tok, "need")) {
            printf("EV need\n");
            g_needIdr = 1;
        }
        else if (!strcmp(tok, "t")) {
            int ms;
            if (scanf("%d", &ms) != 1) return 2;
            printf("EV t %d\n", ms);
            g_now += (uint64_t) ms * 1000;
        }
        else if (!strcmp(tok, "rtt")) {
            if (scanf("%d", &g_rttMs) != 1) return 2;
            printf("EV rtt %d\n", g_rttMs);
        }
        else if (!strcmp(tok, "x")) {
            printf("EV x\n");
            destroyVideoDepacketizer();
            g_init = false;
        }
        else {
            printf("ERROR unknown command %s\n", tok);
            return 2;
        }
    }
    if (g_init) {
        printf("EV x (eof)\n");
        destroyVideoDepacketizer();
    }
    fflush(stdout);
    return 0;
}
