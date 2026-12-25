// §AUDIO-FEC-DELAY：聲音同位包延後送的單元測試。
//   bash moonlight-qt/tests/audio_fec_delay/build.sh
//
// 用真的 moonlight-common-c 的 RtpAudioQueue.c 與真的 reed-solomon（nanors）驅動，虛擬時間
// 模擬主機把上一組同位包延後到下一組第 2 包（5 ms 封包）或第 1 包（10 ms 封包）之後送，
// 也直接驗 Sunshine/src/audio_fec_delay.h 的純函式。音訊封包一律不加密、每片 80 bytes。
#include "../../moonlight-common-c/moonlight-common-c/src/Limelight-internal.h"
#include "../../../Sunshine/src/audio_fec_delay.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int AppVersionQuad[4] = { 7, 1, 431, -1 };
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
bool AudioEncryptionEnabled = false;
int AudioPacketDuration = 5;

static uint64_t g_nowUs = 1000000;
uint64_t PltGetMicroseconds(void) { return g_nowUs; }
uint64_t PltGetMillis(void) { return g_nowUs / 1000; }

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

static int g_gaveUp;
static int g_oosLog;
static void testLog(const char* fmt, ...) {
    if (strstr(fmt, "Unable to recover audio data block") != NULL) {
        g_gaveUp++;
    }
    if (strstr(fmt, "OOS audio data") != NULL) {
        g_oosLog++;
    }
}

#define BLOCK_BYTES 80

static RTP_AUDIO_QUEUE g_queue;
static uint16_t g_next;
static int g_played;
static int g_blank;
static int g_badOrder;
static int g_badData;

static uint8_t dataByte(uint16_t seq, int j) {
    return (uint8_t)((uint32_t)seq * 31u + (uint32_t)j * 7u + (seq >> 3));
}

static void take(PRTP_PACKET p, uint16_t length) {
    int j;
    if (length == 0) {
        g_blank++;
        g_next++;
        return;
    }
    if (length != (uint16_t)(sizeof(RTP_PACKET) + BLOCK_BYTES) || p->sequenceNumber != g_next) {
        g_badOrder++;
    }
    for (j = 0; j < BLOCK_BYTES; j++) {
        if (((uint8_t*) (p + 1))[j] != dataByte(p->sequenceNumber, j)) {
            g_badData++;
            break;
        }
    }
    g_played++;
    g_next = (uint16_t)(p->sequenceNumber + 1u);
}

static int deliver(int r, PRTP_PACKET packet, uint16_t length) {
    if (RTPQ_HANDLE_NOW(r)) {
        take(packet, length);
    }
    else if (RTPQ_PACKET_READY(r)) {
        PRTP_PACKET queued;
        uint16_t queuedLength;
        while ((queued = RtpaGetQueuedPacket(&g_queue, 0, &queuedLength)) != NULL) {
            take(queued, queuedLength);
            free(queued);
        }
    }
    return r;
}

static uint16_t makeData(uint8_t* buf, uint16_t seq) {
    PRTP_PACKET p = (PRTP_PACKET)buf;
    int j;
    memset(buf, 0, sizeof(RTP_PACKET) + BLOCK_BYTES);
    p->header = 0x80;
    p->packetType = 97;
    p->sequenceNumber = seq;
    p->timestamp = (uint32_t)seq * (uint32_t)AudioPacketDuration;
    p->ssrc = 0;
    for (j = 0; j < BLOCK_BYTES; j++) {
        ((uint8_t*) (p + 1))[j] = dataByte(seq, j);
    }
    return (uint16_t)(sizeof(RTP_PACKET) + BLOCK_BYTES);
}

static uint16_t makeParity(uint8_t* buf, uint16_t blockBase, int index) {
    uint8_t shards[RTPA_TOTAL_SHARDS][BLOCK_BYTES];
    uint8_t* shardsPtr[RTPA_TOTAL_SHARDS];
    PRTP_PACKET p = (PRTP_PACKET)buf;
    PAUDIO_FEC_HEADER fecHeader;
    int i, j;

    for (i = 0; i < RTPA_TOTAL_SHARDS; i++) {
        shardsPtr[i] = shards[i];
        if (i < RTPA_DATA_SHARDS) {
            const uint16_t seq = (uint16_t)(blockBase + i);
            for (j = 0; j < BLOCK_BYTES; j++) {
                shards[i][j] = dataByte(seq, j);
            }
        }
    }
    reed_solomon_encode(g_queue.rs, shardsPtr, RTPA_TOTAL_SHARDS, BLOCK_BYTES);

    memset(buf, 0, sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + BLOCK_BYTES);
    p->header = 0x80;
    p->packetType = 127;
    p->sequenceNumber = (uint16_t)(blockBase + RTPA_DATA_SHARDS + index);
    p->timestamp = 0;
    p->ssrc = 0;

    fecHeader = (PAUDIO_FEC_HEADER)(p + 1);
    fecHeader->fecShardIndex = (uint8_t)index;
    fecHeader->payloadType = 97;
    fecHeader->baseSequenceNumber = BE16(blockBase);
    fecHeader->baseTimestamp = BE32((uint32_t)blockBase * (uint32_t)AudioPacketDuration);
    fecHeader->ssrc = 0;
    memcpy(fecHeader + 1, shards[RTPA_DATA_SHARDS + index], BLOCK_BYTES);
    return (uint16_t)(sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + BLOCK_BYTES);
}

static int feedData(uint16_t seq) {
    uint8_t buf[256];
    uint16_t length = makeData(buf, seq);
    int r = RtpaAddPacket(&g_queue, (PRTP_PACKET)buf, length);
    return deliver(r, (PRTP_PACKET)buf, length);
}

static int feedParity(uint16_t blockBase, int index) {
    uint8_t buf[256];
    uint16_t length = makeParity(buf, blockBase, index);
    int r = RtpaAddPacket(&g_queue, (PRTP_PACKET)buf, length);
    return deliver(r, (PRTP_PACKET)buf, length);
}

// 開一場，先把 playedBlock 這一組完整播出並釋放（同步完成、receivedOosData=false），
// 之後測試從 playedBlock+1 這一組（target）開始。negotiated=true 才模擬主機回覆成功；
// 初始化會先把檔內 static 重設為 false，所以 false 不需再設。
static void begin(bool negotiated, int playedBlock) {
    const uint16_t playedBase = (uint16_t)((uint32_t)playedBlock * RTPA_DATA_SHARDS);
    const uint16_t targetBase = (uint16_t)(playedBase + RTPA_DATA_SHARDS);
    int i;

    RtpaInitializeQueue(&g_queue);
    if (negotiated) {
        RtpaSetAudioFecDelayNegotiated(true);
    }

    g_nowUs = 1000000;
    g_gaveUp = g_oosLog = 0;
    g_played = g_blank = g_badOrder = g_badData = 0;

    // 第一個封包讓佇列同步到 playedBlock 的下一組起點（該包本身不播出）
    g_next = (uint16_t)(playedBase - RTPA_DATA_SHARDS);
    CHECK(feedData(g_next) == 0);

    g_next = playedBase;
    for (i = 0; i < RTPA_DATA_SHARDS; i++) {
        CHECK(feedData((uint16_t)(playedBase + i)) == RTPQ_RET_HANDLE_NOW);
    }
    CHECK(g_played == RTPA_DATA_SHARDS);
    CHECK(g_blank == 0 && g_badOrder == 0 && g_badData == 0);
    CHECK(g_gaveUp == 0);

    g_played = g_blank = g_badOrder = g_badData = 0;
    CHECK(g_next == targetBase);
    CHECK(g_queue.synchronizing == false);
    CHECK(g_queue.receivedOosData == false);
}

static void finish(void) {
    CHECK(g_badOrder == 0);
    CHECK(g_badData == 0);
    RtpaCleanupQueue(&g_queue);
}

static void testHostPureFunction(void) {
    // 5 ms：第 1 個跟著下一組第 1 包（晚 5 ms）、第 2 個跟著第 2 包（晚 10 ms）
    CHECK(audio_fec_delay_follow_index(0, 5) == 0 && audio_fec_delay_follow_index(1, 5) == 1);
    CHECK(audio_fec_delay_ms(0, 5) == 5 && audio_fec_delay_ms(1, 5) == 10);
    // 10 ms 以上：第 1 個立刻送、第 2 個跟著下一組第 1 包
    CHECK(audio_fec_delay_follow_index(0, 10) == -1 && audio_fec_delay_follow_index(1, 10) == 0);
    CHECK(audio_fec_delay_ms(0, 10) == 0 && audio_fec_delay_ms(1, 10) == 10);
    CHECK(audio_fec_delay_ms(1, 20) == 20);
    // 缺值當 5 ms
    CHECK(audio_fec_delay_ms(0, 0) == 5 && audio_fec_delay_ms(1, 0) == 10);
}

// 依主機實際的送出順序（用 audio_fec_delay.h 的規則排）走完整的一段，回傳補不回來的包數
static int runHostOrder(int packetMs, const char* lost, int groups) {
    const uint16_t B = 12;
    int slot = 0;
    AudioPacketDuration = packetMs;
    begin(true, 2);
    g_nowUs = 2000000;
    // lost 是送出順序上每個時刻（一個資料包＋跟著它的同位包）掉不掉
    for (int g = 0; g < groups; g++) {
        for (int d = 0; d < RTPA_DATA_SHARDS; d++, slot++) {
            const bool drop = slot < (int)strlen(lost) && lost[slot] == 'x';
            const uint16_t base = (uint16_t)(B + g * RTPA_DATA_SHARDS);
            if (!drop) {
                feedData((uint16_t)(base + d));
            }
            for (int x = 0; g > 0 && x < RTPA_FEC_SHARDS; x++) {
                if (audio_fec_delay_follow_index(x, packetMs) == d && !drop) {
                    feedParity((uint16_t)(base - RTPA_DATA_SHARDS), x);
                }
            }
            // 不延後的同位包緊跟在組尾，跟第 4 包同時掉
            for (int x = 0; d == RTPA_DATA_SHARDS - 1 && x < RTPA_FEC_SHARDS; x++) {
                if (audio_fec_delay_follow_index(x, packetMs) < 0 && !drop) {
                    feedParity(base, x);
                }
            }
            g_nowUs += (uint64_t)packetMs * 1000;
        }
    }
    CHECK(g_badOrder == 0 && g_badData == 0);
    CHECK(g_queue.receivedOosData == false && g_queue.stats.packetCountOOS == 0);
    CHECK(g_played + g_blank == groups * RTPA_DATA_SHARDS);  // 沒有卡住、沒有少交
    const int blank = g_blank;
    finish();
    return blank;
}

static void testHostOrderBursts(void) {
    for (int ms = 5; ms <= 10; ms += 5) {
        CHECK(runHostOrder(ms, "", 4) == 0);
        CHECK(runHostOrder(ms, "....x", 4) == 0);    // 只掉第 1 包
        CHECK(runHostOrder(ms, ".......x", 4) == 0);  // 只掉組尾那一刻：舊的送法連兩個同位包一起掉
        CHECK(runHostOrder(ms, "....xx", 5) == 0);
        CHECK(runHostOrder(ms, ".....xx", 5) == 0);
    }
    CHECK(runHostOrder(5, "......xx", 4) == 0);   // 組尾 2 包：舊的送法補不回來
    // 10 ms 封包掉組尾 2 包（20 ms）：第 1 個同位包一起掉，只剩 3 個，補不回來
    CHECK(runHostOrder(10, "......xx", 4) == 2);
    // 跨組（d4＋下一組 d1）：5 ms 時第 1 個同位包也掉，靠第 2 個補；下一組靠自己的同位包補
    CHECK(runHostOrder(5, ".......xx", 5) == 0);
    // 掉 3 包本來就超過補得回來的量：要放棄、不可以卡住（runHostOrder 內檢查）
    CHECK(runHostOrder(5, "....xxx", 5) == 3);
}

static void testNoLossLateParity(void) {
    const uint16_t B = 12;
    int i;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_nowUs = 2000000;

    // 每個資料包都立刻交出、順序正確、沒有失敗計數
    for (i = 0; i < RTPA_DATA_SHARDS; i++) {
        CHECK(feedData((uint16_t)(B + i)) == RTPQ_RET_HANDLE_NOW);
        CHECK(g_played == i + 1);
        CHECK(g_blank == 0);
    }
    CHECK(g_badOrder == 0 && g_badData == 0);
    CHECK(g_queue.stats.packetCountFecFailed == 0);

    // 下一組前兩個資料包先到，之後上一組的同位包才到（新主機的正常順序）
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(B + 4)) == RTPQ_RET_HANDLE_NOW);
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(B + 5)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 6);

    // 這一組已完整收齊並釋放：晚到的同位包安靜丟掉，不記錯誤、不重建、不影響下一組
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == 0);
    CHECK(g_played == 6 && g_blank == 0 && g_gaveUp == 0);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.stats.packetCountFecRecovered == 0);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    CHECK(g_queue.stats.packetCountOOS == 0);
    CHECK(g_queue.receivedOosData == false);
    CHECK(g_oosLog == 0);

    // 下一組剩下兩包照舊立刻交出、順序正確
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(B + 6)) == RTPQ_RET_HANDLE_NOW);
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(B + 7)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 8);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    finish();
}

static void testTailTwoLostRecovered(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_nowUs = 2000000;

    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 2);

    // B 的 d2、d3（組尾 2 包）連同舊主機立刻送的同位包一起掉了
    g_nowUs += 20000;  // C 的 d0 到
    CHECK(feedData(C) == 0);
    CHECK(g_played == 2 && g_gaveUp == 0);
    CHECK(g_queue.receivedOosData == false);

    g_nowUs += 5000;  // C 的 d1 到，主機接著送 B 的兩個同位包
    CHECK(feedData((uint16_t)(C + 1)) == 0);
    CHECK(g_played == 2 && g_gaveUp == 0);
    CHECK(feedParity(B, 0) == 0);  // 2 data + 1 parity = 3，不夠還原 2 包
    CHECK(g_played == 2 && g_gaveUp == 0);
    CHECK(feedParity(B, 1) == RTPQ_RET_PACKET_READY);

    // 補回 B 的 d2、d3，接著才交出早到的 C d0、d1，順序完整
    CHECK(g_played == 6);
    CHECK(g_blank == 0 && g_gaveUp == 0);
    CHECK(g_queue.stats.packetCountFecRecovered == 2);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    CHECK(g_queue.stats.packetCountOOS == 0);
    CHECK(g_queue.receivedOosData == false);
    CHECK(g_oosLog == 0);
    finish();
}

static void testTailLostPlusNextSecondLost(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;
    const uint16_t D = C + RTPA_DATA_SHARDS;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_nowUs = 2000000;

    // 連掉 B 的 d4（組尾最後一包）與 C 的 d1（下一組第 2 包）
    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 2)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 3);
    // B 的 d3 掉了

    g_nowUs += 20000;
    CHECK(feedData(C) == 0);  // C 的 d0 到，B 還在等
    CHECK(g_played == 3 && g_gaveUp == 0);

    g_nowUs += 5000;  // 主機送 C 的 d1（掉了）之後送 B 的兩個同位包
    CHECK(feedParity(B, 0) == RTPQ_RET_PACKET_READY);
    // B 的 d3 還原出來了，接著 C 的 d0 也交出
    CHECK(g_played == 5);
    CHECK(g_blank == 0 && g_gaveUp == 0);
    CHECK(feedParity(B, 1) == 0);  // B 已釋放，第二個同位包安靜丟掉
    CHECK(g_played == 5);

    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(C + 2)) == 0);  // C 還在等 d1
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(C + 3)) == 0);
    CHECK(g_played == 5);

    g_nowUs += 5000;
    CHECK(feedData(D) == 0);  // D 的 d0 到，C 還在等 d1（有第二組可等了）
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(D + 1)) == 0);  // D 的 d1 到，接著送 C 的同位包
    CHECK(feedParity(C, 0) == RTPQ_RET_PACKET_READY);

    // 補回 C 的 d1，接著 C 的 d2、d3、D 的 d0、d1 依序交出
    CHECK(g_played == 10);
    CHECK(g_blank == 0 && g_gaveUp == 0);
    CHECK(feedParity(C, 1) == 0);  // C 已釋放，晚到的第二個同位包安靜丟掉
    CHECK(g_played == 10);
    CHECK(g_queue.stats.packetCountFecRecovered == 2);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    CHECK(g_queue.stats.packetCountOOS == 0);
    CHECK(g_queue.receivedOosData == false);
    CHECK(g_oosLog == 0);
    finish();
}

static void testNotNegotiatedGivesUpAtNextBlock(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;

    AudioPacketDuration = 5;
    // 上一場若談成 true，初始化必須重設回 false（這裡不呼叫 setter）
    RtpaSetAudioFecDelayNegotiated(true);
    begin(false, 2);
    g_nowUs = 2000000;

    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 2);

    g_nowUs += 20000;
    // 沒協商成功：下一組第一個資料包一到就放棄，和舊行為完全一樣（不等延後的同位包）
    CHECK(feedData(C) == RTPQ_RET_PACKET_READY);
    CHECK(g_gaveUp == 1);
    CHECK(g_queue.stats.packetCountFecFailed == 1);
    CHECK(g_blank == 2);
    CHECK(g_played == 3);
    CHECK(g_queue.receivedOosData == false);
    CHECK(g_queue.stats.packetCountFecRecovered == 0);

    // 之後才到的同位包也救不回已放棄的那一組
    g_nowUs += 5000;
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == 0);
    CHECK(g_played == 3 && g_gaveUp == 1);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    finish();
}

static void testWaitLimitAndTimeout(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;
    const uint64_t blockStartUs = 2000000;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_nowUs = blockStartUs;

    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 2);

    // C 的 d0 在整組時間 20 ms 時到，還在等 B 的同位包
    g_nowUs = blockStartUs + 20000;
    CHECK(feedData(C) == 0);
    CHECK(g_played == 2 && g_gaveUp == 0);

    // 晚到但還沒輪到同位包（C 的 d1 是最後一個同位包跟著的那一包）：上限 20＋10＋10＝40 ms，剛好 40 ms 還不放棄
    g_nowUs = blockStartUs + 40000;
    CHECK(feedData((uint16_t)(C + 1)) == 0);
    CHECK(g_played == 2 && g_gaveUp == 0);
    CHECK(g_queue.stats.packetCountFecFailed == 0);

    // C 的 d2 到了＝同位包該到的時間已過：不管時間都放棄；缺的兩包補空包，下一組照常交出（不會卡住）
    CHECK(feedData((uint16_t)(C + 2)) == RTPQ_RET_PACKET_READY);
    CHECK(g_gaveUp == 1);
    CHECK(g_queue.stats.packetCountFecFailed == 1);
    CHECK(g_blank == 2);
    CHECK(g_played == 5);

    // 已放棄並釋放的組，之後才到的同位包安靜丟掉，不影響後續
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == 0);
    CHECK(g_played == 5 && g_gaveUp == 1);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);

    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(C + 3)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 6);
    CHECK(g_queue.stats.packetCountFecFailed == 1);
    finish();
}

static void testTenMsPackets(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;

    AudioPacketDuration = 10;
    begin(true, 2);
    g_nowUs = 2000000;

    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    g_nowUs += 10000;
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 2);
    // B 的 d2、d3 掉了

    // 10 ms 封包：10 ms 後就是下一組（C）的 d0，主機在 C 的 d0 之後立刻送 B 的同位包
    g_nowUs += 30000;  // C 的 d0（距 B 第一包 40 ms）
    CHECK(feedData(C) == 0);
    CHECK(g_played == 2 && g_gaveUp == 0);
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == RTPQ_RET_PACKET_READY);
    CHECK(g_played == 5);
    CHECK(g_blank == 0 && g_gaveUp == 0);
    CHECK(g_queue.stats.packetCountFecRecovered == 2);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.receivedOosData == false);
    finish();
}

static void testSequenceWrap(void) {
    const uint16_t B = 65532;  // 16383 組：65532、65533、65534、65535
    const uint16_t C = 0;      // 下一組跨回繞：0、1、2、3

    AudioPacketDuration = 5;
    begin(true, 16382);
    g_nowUs = 2000000;
    CHECK(g_next == B);

    CHECK(feedData((uint16_t)(B + 0)) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    CHECK(g_played == 2);
    // 掉 B 的 65534、65535

    g_nowUs += 20000;
    CHECK(feedData(C) == 0);  // 0 到了，B 還在等
    CHECK(g_played == 2 && g_gaveUp == 0);
    g_nowUs += 5000;
    CHECK(feedData((uint16_t)(C + 1)) == 0);  // 1 到了
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == RTPQ_RET_PACKET_READY);

    // 65534、65535 還原後接著交出 0、1（65535 -> 0 的順序正確）
    CHECK(g_played == 6);
    CHECK(g_blank == 0 && g_gaveUp == 0);
    CHECK(g_queue.stats.packetCountFecRecovered == 2);
    CHECK(g_queue.stats.packetCountFecFailed == 0);
    CHECK(g_queue.stats.packetCountOOS == 0);
    CHECK(g_queue.stats.packetCountFecInvalid == 0);
    CHECK(g_queue.receivedOosData == false);
    CHECK(g_oosLog == 0);
    CHECK(g_next == 2);
    finish();
}

// 時間上限本身：C 的 d1 太晚到（超過 40 ms）就直接放棄
static void testTimeLimit(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_nowUs = 2000000;
    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    g_nowUs += 20000;
    CHECK(feedData(C) == 0);
    g_nowUs += 20001;
    CHECK(feedData((uint16_t)(C + 1)) == RTPQ_RET_PACKET_READY);
    CHECK(g_gaveUp == 1 && g_blank == 2 && g_played == 4);
    finish();
}

// 看過亂序的場次（多連線）：同位包可能被後面的資料包超前，不套「該過了」的規則，照舊等到時間上限
static void testOosWaitsForTime(void) {
    const uint16_t B = 12;
    const uint16_t C = B + RTPA_DATA_SHARDS;

    AudioPacketDuration = 5;
    begin(true, 2);
    g_queue.receivedOosData = true;
    g_nowUs = 2000000;
    CHECK(feedData(B) == RTPQ_RET_HANDLE_NOW);
    CHECK(feedData((uint16_t)(B + 1)) == RTPQ_RET_HANDLE_NOW);
    g_nowUs += 20000;
    CHECK(feedData(C) == 0);
    CHECK(feedData((uint16_t)(C + 1)) == 0);
    CHECK(feedData((uint16_t)(C + 2)) == 0);
    CHECK(g_gaveUp == 0);
    CHECK(feedParity(B, 0) == 0);
    CHECK(feedParity(B, 1) == RTPQ_RET_PACKET_READY);
    CHECK(g_blank == 0 && g_played == 7);
    finish();
}

int main(void) {
    ListenerCallbacks.logMessage = testLog;

    testHostPureFunction();
    testHostOrderBursts();
    testTimeLimit();
    testOosWaitsForTime();
    testNoLossLateParity();
    testTailTwoLostRecovered();
    testTailLostPlusNextSecondLost();
    testNotNegotiatedGivesUpAtNextBlock();
    testWaitLimitAndTimeout();
    testTenMsPackets();
    testSequenceWrap();

    printf("audio_fec_delay: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
