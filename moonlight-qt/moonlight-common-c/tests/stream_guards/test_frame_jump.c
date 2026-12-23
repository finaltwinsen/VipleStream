// §RTP-FRAME-JUMP 的測試：把真的 RtpVideoQueue.c 連進來，照 VideoStream.c 的順序（先 sgFrameJumpOk、再交給佇列）餵封包，
// 數真的畫面有多少封包被佇列收下。每個情境跑兩次：有檢查與沒有檢查（＝原本的行為，對照組）。
//
// 時鐘是假的。封包都是每幀 4 個 data、沒有 parity，和影像一樣一幀接一幀。
#include "Limelight-internal.h"
#include "VrMultiLink.h"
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

static uint64_t g_now;
uint64_t PltGetMicroseconds(void) { return g_now++; }
static void quietLog(const char* fmt, ...) { (void)fmt; }

bool lossRecoversWithoutIdr(void) { return true; }
void connectionSawFrame(uint32_t frameIndex) { (void)frameIndex; }
void vrmlNoteVideoUsed(int linkIdx) { (void)linkIdx; }
int vrmlSendCtrl(const unsigned char* tlv, int length) { (void)tlv; (void)length; return 0; }
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS s) { (void)s; }
void notifyFrameLost(unsigned int frameNumber, bool speculative) { (void)frameNumber; (void)speculative; }
void queueRtpPacket(PRTPV_QUEUE_ENTRY e) { free(e->packet); }

static int g_fail, g_checks;
#define PKT    1040
#define SHARDS 4

static RTP_VIDEO_QUEUE q;
static SG_FRAME_JUMP jump;
static bool g_guard;
static uint16_t g_seq;
static int g_fps, g_ok, g_rej;

static bool feed(uint32_t frame, uint16_t seq, int idx, int data, uint8_t flags, int len) {
    char* buf = calloc(1, PKT + 16 + sizeof(RTPV_QUEUE_ENTRY));
    PRTP_PACKET p = (PRTP_PACKET)buf;
    PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(buf + sizeof(*p) + 4);

    p->header = 0x80 | FLAG_EXTENSION;
    p->sequenceNumber = seq;
    nv->frameIndex = frame;
    nv->flags = flags;
    nv->multiFecFlags = 0x10;
    nv->fecInfo = ((uint32_t)data << 22) | ((uint32_t)idx << 12);
    if ((g_guard && !sgFrameJumpOk(&jump, frame, g_fps, g_now)) ||
            RtpvAddPacket(&q, p, len, (PRTPV_QUEUE_ENTRY)(buf + PKT + 8)) == RTPF_RET_REJECTED) {
        free(buf);
        return false;
    }
    return true;
}

// 真的畫面 from..to，每幀隔一個幀週期
static void video(uint32_t from, uint32_t to, int shards, uint32_t gapUs) {
    uint32_t f;
    int i;
    for (f = from; f <= to; f++) {
        for (i = 0; i < SHARDS; i++, g_seq++) {
            if (i >= shards) {
                continue;  // 路上掉了
            }
            if (feed(f, g_seq, i, SHARDS, (uint8_t)(FLAG_CONTAINS_PIC_DATA | (i == 0 ? FLAG_SOF : 0) | (i == SHARDS - 1 ? FLAG_EOF : 0)), PKT)) {
                g_ok++;
            }
            else {
                g_rej++;
            }
        }
        g_now += gapUs;
    }
}

static void play(uint32_t from, uint32_t to) { video(from, to, SHARDS, 1000000u / (uint32_t)g_fps); }
static void stray(uint32_t frame) { feed(frame, 7, 0, 1, 0, 32); }
static void mark(void) { g_ok = g_rej = 0; }

typedef enum { FAR_JUMP, SMALL_JUMP, REPEATED, LADDER60, LADDER120, NEAR40, STATIC_DESKTOP,
               OUTAGE5, OUTAGE60, OUTAGE_OLD_FIRST, LOST20, LOST_1S, LOST_3S, BURST_AFTER_STALL, FIRST_9000, SENTINEL, RATE240, SCENARIOS } SCN;

static const struct { const char* name; int plainMax; int guardMin, guardMax; } EXPECT[SCENARIOS] = {
    // plainMax＝沒有檢查時最多收下幾個（960＝這個情境本來就沒事）；guardMin～guardMax＝有檢查時收下幾個
    [FAR_JUMP]          = { "stray packet far ahead",               0,   960, 960 },
    [SMALL_JUMP]        = { "stray packet 1000 frames ahead",       0,   960, 960 },
    [REPEATED]          = { "stray packet every 100 ms, 120 fps",   0,   1920, 1920 },
    [LADDER60]          = { "3600 strays, +60 frames each",         0,   700, 959 },
    [LADDER120]         = { "3900 strays, +110 frames each",        0,   480, 959 },
    [NEAR40]            = { "stray packet 40 frames ahead",         799, 790, 799 },
    [STATIC_DESKTOP]    = { "10 fps desktop, stray every frame",    0,   160, 160 },
    [OUTAGE5]           = { "5 s outage",                           960, 960, 960 },
    [OUTAGE60]          = { "60 s outage, 240 fps",                 960, 960, 960 },
    [OUTAGE_OLD_FIRST]  = { "5 s outage, 5 old frames come first",  960, 960, 960 },
    [LOST20]            = { "20 frames lost, 240 fps",              960, 960, 960 },
    [LOST_1S]           = { "1 s of frames missing at once",        960, 960, 960 },
    [LOST_3S]           = { "3 s of frames missing at once",        960, 880, 960 },
    [BURST_AFTER_STALL] = { "3 s stall, then every frame damaged",  540, 540, 540 },
    [FIRST_9000]        = { "first packet is frame 9000",           960, 960, 960 },
    [SENTINEL]          = { "queue was reset without a baseline",   960, 960, 960 },
    [RATE240]           = { "host sends twice the requested rate",  960, 960, 960 },
};

static void run(SCN s) {
    int k;
    uint32_t f;

    g_fps = s == REPEATED || s == LADDER120 ? 120 : (s == OUTAGE60 || s == LOST20 ? 240 : 60);
    StreamConfig.fps = g_fps;
    memset(&q, 0, sizeof(q));
    memset(&jump, 0, sizeof(jump));
    RtpvInitializeQueue(&q);
    q.multiFecCapable = true;
    g_seq = 100;
    g_now = 10000000;
    mark();
    if (s == FIRST_9000) {
        play(9000, 9239);
        return;
    }
    play(1, 200);
    mark();
    switch (s) {
    case FAR_JUMP:   stray(201u + 0x40000000u); play(201, 440); break;
    case SMALL_JUMP: stray(1201); play(201, 440); break;
    case REPEATED:
        for (k = 0; k < 40; k++) {
            stray(201u + 0x40000000u + (uint32_t)k);
            play(201u + 12u * (uint32_t)k, 212u + 12u * (uint32_t)k);
        }
        break;
    case LADDER60:   for (k = 1, f = 200; k <= 3600; k++) { stray(f += 60); }  play(201, 440); break;
    case LADDER120:  for (k = 1, f = 200; k <= 3900; k++) { stray(f += 110); } play(201, 440); break;
    case NEAR40:     stray(241); play(201, 440); break;
    case STATIC_DESKTOP:
        for (k = 0; k < 40; k++) {
            stray(201u + 5000u + (uint32_t)k * 100u);
            video(201u + (uint32_t)k, 201u + (uint32_t)k, SHARDS, 100000);
        }
        break;
    case OUTAGE5:    g_now += 5000000;  g_seq += 1200;  play(501, 740); break;
    case OUTAGE60:   g_now += 60000000; g_seq += 57600; play(14601, 14840); break;
    case OUTAGE_OLD_FIRST:
        g_now += 5000000;
        video(201, 205, SHARDS, 200);
        g_seq += 1180;
        mark();
        play(501, 740);
        break;
    case LOST20:     g_now += 83000; g_seq += 80; play(221, 460); break;
    case LOST_1S:    g_seq += 216; play(255, 494); break;
    case LOST_3S:    g_seq += 720; play(381, 620); break;
    case BURST_AFTER_STALL: g_now += 3000000; video(201, 380, SHARDS - 1, 100); break;
    case SENTINEL:
        RtpvInitializeQueue(&q);
        q.multiFecCapable = true;
        q.currentFrameNumber = 0;
        jump.valid = false;  // VideoStream.c 重設佇列時一起做
        play(5000, 5239);
        break;
    case RATE240:    video(201, 440, SHARDS, 1000000 / 120); break;
    default: break;
    }
}

// 補幀場次開場只要一半或三分之一的幀率，停補後主機改送完整幀率：播 120 秒，每一幀都要收下。
// noted＝檢查用的幀率有沒有跟著改（VideoStream.c 的 videoPeakFps）；沒有的話三倍與除不盡的幀率會一直誤擋（對照組）
static int fullRateAfter(int startFps, int fullFps, bool noted) {
    const uint32_t frames = (uint32_t)fullFps * 120;
    uint32_t f;
    int rejected = 0;

    memset(&jump, 0, sizeof(jump));
    g_now = 10000000;
    for (f = 1; f <= frames; f++) {
        if (f <= 200) {
            g_now += 1000000u / (uint32_t)startFps;
            rejected += !sgFrameJumpOk(&jump, f, startFps, g_now);
        }
        else {
            g_now = 10000000 + 200ull * (1000000u / (uint32_t)startFps) + (f - 200) * 1000000ull / (uint32_t)fullFps;
            rejected += !sgFrameJumpOk(&jump, f, noted ? fullFps : startFps, g_now);
        }
    }
    return rejected;
}

int main(void) {
    static const int RATES[][2] = { { 40, 120 }, { 30, 90 }, { 48, 144 }, { 80, 240 }, { 37, 75 }, { 47, 95 }, { 60, 120 } };
    size_t r;
    int s;
    ListenerCallbacks.logMessage = quietLog;
    for (s = 0; s < SCENARIOS; s++) {
        int plain, guarded;
        g_guard = false;
        run((SCN)s);
        plain = g_ok;
        g_guard = true;
        run((SCN)s);
        guarded = g_ok;
        g_checks++;
        if (plain > EXPECT[s].plainMax || guarded < EXPECT[s].guardMin || guarded > EXPECT[s].guardMax ||
                (EXPECT[s].plainMax == 960 && plain != 960)) {
            g_fail++;
            printf("FAIL ");
        }
        printf("  %-38s accepted %4d -> %4d of %d\n", EXPECT[s].name, plain, guarded, g_ok + g_rej);
    }
    for (r = 0; r < sizeof(RATES) / sizeof(RATES[0]); r++) {
        const int noted = fullRateAfter(RATES[r][0], RATES[r][1], true);
        g_checks++;
        if (noted != 0) {
            g_fail++;
            printf("FAIL ");
        }
        printf("  %3d -> %3d fps after interpolation stops   refused %d (%d if the rate was not noted)\n",
               RATES[r][0], RATES[r][1], noted, fullRateAfter(RATES[r][0], RATES[r][1], false));
    }
    printf("frame jump: %s: %d scenarios, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
