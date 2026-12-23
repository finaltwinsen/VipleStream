// §REVIEW-1224 P5-3 的測試：把真的 RtpAudioQueue.c 連進來，用虛擬時間餵它缺包的音訊組（4 個資料包＋2 個同位包）。
//
//   湊滿 4 片的那一包剛好是「照順序的下一包」   → 當場還原，整組一起交出，不算放棄
//   見過亂序、另一條連線 25 ms 後才送到         → 還在等（每組 20 ms＋寬限 10 ms），收得到就不算放棄
//   超過 30 ms 還沒到                           → 照舊放棄，缺的位置補空包（播放端拿去做遺失隱藏）
//   沒見過亂序                                  → 照舊不等，下一組一到就放棄
//
// 每一步都檢查交出來的順序與內容。
#include "Limelight-internal.h"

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

static int g_gaveUp;
static void testLog(const char* fmt, ...) {
    if (strstr(fmt, "Unable to recover audio data block") != NULL) {
        g_gaveUp++;
    }
}

static int g_fail, g_checks;
#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define BLOCK_BYTES 80
#define FIRST_BLOCK 2  // 佇列從收到的第一組的下一組開始播

static RTP_AUDIO_QUEUE q;
static unsigned g_next;           // 下一個該交出的序號
static int g_played, g_blank, g_badOrder, g_badData;

static uint8_t dataByte(int seq, int j) { return (uint8_t)(seq * 31 + j * 7 + (seq >> 3)); }

static void take(PRTP_PACKET p, int length) {
    int j;
    if (length == 0) {
        g_blank++;
        g_next++;
        return;
    }
    if (length != (int)sizeof(RTP_PACKET) + BLOCK_BYTES || p->sequenceNumber != (uint16_t)g_next) {
        g_badOrder++;
    }
    for (j = 0; j < BLOCK_BYTES; j++) {
        if (((uint8_t*)(p + 1))[j] != dataByte(p->sequenceNumber, j)) {
            g_badData++;
            break;
        }
    }
    g_played++;
    g_next = p->sequenceNumber + 1u;
}

// shard 0～3＝資料、4～5＝同位
static void feed(int block, int shard) {
    static uint8_t buf[sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + BLOCK_BYTES];
    PRTP_PACKET p = (PRTP_PACKET)buf;
    int length, r, i, j;

    memset(buf, 0, sizeof(buf));
    p->header = 0x80;
    if (shard < RTPA_DATA_SHARDS) {
        const int seq = block * RTPA_DATA_SHARDS + shard;
        p->packetType = 97;
        p->sequenceNumber = (uint16_t)seq;
        p->timestamp = (uint32_t)(seq * AudioPacketDuration);
        for (j = 0; j < BLOCK_BYTES; j++) {
            buf[sizeof(RTP_PACKET) + j] = dataByte(seq, j);
        }
        length = sizeof(RTP_PACKET) + BLOCK_BYTES;
    }
    else {
        uint8_t shards[RTPA_TOTAL_SHARDS][BLOCK_BYTES];
        uint8_t* sp[RTPA_TOTAL_SHARDS];
        PAUDIO_FEC_HEADER h = (PAUDIO_FEC_HEADER)(p + 1);
        for (i = 0; i < RTPA_TOTAL_SHARDS; i++) {
            sp[i] = shards[i];
            for (j = 0; j < BLOCK_BYTES && i < RTPA_DATA_SHARDS; j++) {
                shards[i][j] = dataByte(block * RTPA_DATA_SHARDS + i, j);
            }
        }
        reed_solomon_encode(q.rs, sp, RTPA_TOTAL_SHARDS, BLOCK_BYTES);
        p->packetType = 127;
        p->sequenceNumber = (uint16_t)(block * RTPA_DATA_SHARDS + shard - RTPA_DATA_SHARDS);
        h->fecShardIndex = (uint8_t)(shard - RTPA_DATA_SHARDS);
        h->payloadType = 97;
        h->baseSequenceNumber = BE16((uint16_t)(block * RTPA_DATA_SHARDS));
        h->baseTimestamp = BE32((uint32_t)(block * RTPA_DATA_SHARDS * AudioPacketDuration));
        h->ssrc = 0;
        memcpy(h + 1, shards[shard], BLOCK_BYTES);
        length = sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + BLOCK_BYTES;
    }

    r = RtpaAddPacket(&q, p, (uint16_t)length);
    if (RTPQ_HANDLE_NOW(r)) {
        take(p, length);
    }
    else if (RTPQ_PACKET_READY(r)) {
        PRTP_PACKET o;
        uint16_t len;
        while ((o = RtpaGetQueuedPacket(&q, 0, &len)) != NULL) {
            take(o, len);
            free(o);
        }
    }
}

static void feedAll(int block) {
    int i;
    for (i = 0; i < RTPA_TOTAL_SHARDS; i++) {
        feed(block, i);
    }
}

// 開一場，播完第 FIRST_BLOCK 組。sawOos＝這一場已經見過亂序（多連線時另一條連線的重複封包就會造成）
static void begin(bool sawOos) {
    RtpaInitializeQueue(&q);
    g_gaveUp = g_played = g_blank = g_badOrder = g_badData = 0;
    feed(FIRST_BLOCK - 1, 0);
    g_next = FIRST_BLOCK * RTPA_DATA_SHARDS;
    feedAll(FIRST_BLOCK);
    if (sawOos) {
        feed(FIRST_BLOCK, 0);
    }
    CHECK(g_played == RTPA_DATA_SHARDS);
    CHECK(q.receivedOosData == sawOos);
    g_played = 0;
}

static void end(void) {
    CHECK(g_badOrder == 0);
    CHECK(g_badData == 0);
    RtpaCleanupQueue(&q);
}

int main(void) {
    const int B = FIRST_BLOCK + 1;
    int withOos;

    ListenerCallbacks.logMessage = testLog;

    // 湊滿的那一包剛好是照順序的下一包：兩個同位包先到，第 1 包才到，第 2、3 包沒到
    for (withOos = 0; withOos < 2; withOos++) {
        begin(withOos != 0);
        feed(B, 0);
        feed(B, 4);
        feed(B, 5);
        CHECK(g_played == 1);
        feed(B, 1);
        CHECK(g_played == 4);   // 當場還原，不必等下一組
        g_nowUs += 20000;
        feedAll(B + 1);
        CHECK(g_played == 8);
        CHECK(g_gaveUp == 0);
        CHECK(g_blank == 0);
        end();
    }

    // 一個同位包加上最後一個資料包：0、1、（2 掉了）、同位、3 不照順序，本來就會還原
    begin(false);
    feed(B, 0);
    feed(B, 1);
    feed(B, 4);
    feed(B, 3);
    CHECK(g_played == 4);
    CHECK(g_gaveUp == 0);
    end();

    // 只差一片時照舊走快路，一包一包交出
    begin(false);
    feed(B, 0);
    feed(B, 4);
    feed(B, 1);
    CHECK(g_played == 2);
    end();

    // 另一條連線慢 25 ms：下一組在第 20 ms 到，這一組還要再等
    begin(true);
    feed(B, 0);
    g_nowUs += 20000;
    feed(B + 1, 0);
    CHECK(g_gaveUp == 0);
    g_nowUs += 5000;
    feed(B, 1);
    feed(B, 2);
    feed(B, 3);
    CHECK(g_played >= 4);
    feed(B + 1, 1);
    CHECK(g_played == 6);
    CHECK(g_gaveUp == 0);
    CHECK(g_blank == 0);
    end();

    // 等到整組時間＋10 ms 還沒到：放棄，缺的補空包，下一組照常
    begin(true);
    feed(B, 0);
    g_nowUs += 20000;
    feed(B + 1, 0);
    g_nowUs += 9000;
    feed(B + 1, 1);
    CHECK(g_gaveUp == 0);
    g_nowUs += 2000;
    feed(B + 1, 2);
    CHECK(g_gaveUp == 1);
    CHECK(g_blank == 3);
    CHECK(g_played == 4);
    end();

    // 沒見過亂序（單一連線）：下一組一到就放棄，不多等
    begin(false);
    feed(B, 0);
    g_nowUs += 20000;
    feed(B + 1, 0);
    CHECK(g_gaveUp == 1);
    CHECK(g_blank == 3);
    end();

    printf("%s: %d checks, %d failed (audio FEC)\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
