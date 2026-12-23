// §LOGFIX-1215 LD-038／LD-007：moonlight-common-c 的 src/AudioHeartbeat.h（server 音訊心跳 0x5512 的解析與分類）單元測試。
//   bash moonlight-qt/tests/audio_heartbeat/build.sh
#include "../../moonlight-common-c/moonlight-common-c/src/AudioHeartbeat.h"

#include <stdio.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

// 一則「擷取在跑、走 QUIC」的心跳，累計數由呼叫端填
static AUDIO_HB_REPORT mk(uint32_t encoded, uint32_t toQuic, uint32_t left)
{
    AUDIO_HB_REPORT r;
    memset(&r, 0, sizeof(r));
    r.version = 1;
    r.flags = AUDIO_HB_FLAG_QUIC;
    r.captureState = AUDIO_HB_CAPTURE_RUNNING;
    r.tickAgeMs = 5;
    r.encoded = encoded;
    r.toQuic = toQuic;
    r.quicLeft = left;
    return r;
}

static void testParse(void)
{
    uint8_t w[40];
    AUDIO_HB_REPORT r;
    memset(w, 0, sizeof(w));
    w[0] = 1; w[1] = 0x05; w[2] = 1;
    w[4] = 0x34; w[5] = 0x12;
    w[6] = 0xEF; w[7] = 0xBE;
    w[8] = 0x04; w[9] = 0x03; w[10] = 0x02; w[11] = 0x01;
    w[12] = 0x14; w[13] = 0x13; w[14] = 0x12; w[15] = 0x11;
    w[16] = 5; w[20] = 6; w[24] = 7;
    w[28] = 0xA4; w[29] = 0xA3; w[30] = 0xA2; w[31] = 0xA1;

    CHECK(audioHbParse(w, 32, &r) == 1);
    CHECK(r.version == 1 && r.flags == 0x05 && r.captureState == 1);
    CHECK(r.tickAgeMs == 0x1234 && r.lastRtpSeq == 0xBEEF);
    CHECK(r.encoded == 0x01020304u && r.toQuic == 0x11121314u);
    CHECK(r.quicRefused == 5 && r.udp == 6 && r.dropped == 7);
    CHECK(r.quicLeft == 0xA1A2A3A4u);

    // 以後的版本在後面加欄位：照樣解析前 32 位元組
    w[0] = 2;
    CHECK(audioHbParse(w, 40, &r) == 1);
    CHECK(r.version == 2 && r.encoded == 0x01020304u);

    // 太短、版本 0、空指標：不解析
    CHECK(audioHbParse(w, 31, &r) == 0);
    w[0] = 0;
    CHECK(audioHbParse(w, 32, &r) == 0);
    CHECK(audioHbParse(NULL, 32, &r) == 0);
}

// 主機靜音（Windows：擷取在轉、沒有封包）→ silent，馬上成立；有聲音且收得到 → ok
static void testSilentAndOk(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    memset(&st, 0, sizeof(st));

    r = mk(0, 0, 0);
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_SILENT);
    r = mk(600, 600, 590);
    CHECK(audioHbUpdate(&st, &r, 585, 1) == AUDIO_HB_CLASS_OK);
    CHECK(st.lastDelta.encoded == 600 && st.lastDelta.clientRecv == 585);
    // 又安靜了：累計數不動
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_SILENT);
    // 12-15 匿名 log 的型態：靜音很久之後恢復，仍是 ok
    r = mk(1200, 1200, 1190);
    CHECK(audioHbUpdate(&st, &r, 1195, 1) == AUDIO_HB_CLASS_OK);
    // 主機關掉音訊串流
    r = mk(1200, 1200, 1190);
    r.captureState = AUDIO_HB_CAPTURE_DISABLED;
    CHECK(audioHbUpdate(&st, &r, 1195, 1) == AUDIO_HB_CLASS_SILENT);
}

// 故障類要連續兩則才成立，一則 ok 就解除
static void testLostNeedsConfirm(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    memset(&st, 0, sizeof(st));

    r = mk(600, 600, 600);
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    // 主機照送、client 一個都沒收到：第一則先不判
    r = mk(1200, 1200, 1200);
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    r = mk(1800, 1800, 1800);
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_LOST);
    // 收到兩成以上就不算 lost（兩端取樣不同步、少量丟包）
    r = mk(2400, 2400, 2400);
    CHECK(audioHbUpdate(&st, &r, 600 + 130, 1) == AUDIO_HB_CLASS_OK);
    // 單一則湊巧沒收到：不成立
    r = mk(3000, 3000, 3000);
    CHECK(audioHbUpdate(&st, &r, 730, 1) == AUDIO_HB_CLASS_OK);
    r = mk(3600, 3600, 3600);
    CHECK(audioHbUpdate(&st, &r, 730 + 600, 1) == AUDIO_HB_CLASS_OK);

    // 沒有可比的接收數：不判 lost
    memset(&st, 0, sizeof(st));
    r = mk(600, 0, 0);
    r.flags = 0;
    r.udp = 600;
    CHECK(audioHbUpdate(&st, &r, 0, 0) == AUDIO_HB_CLASS_OK);
    r.encoded = 1200; r.udp = 1200;
    CHECK(audioHbUpdate(&st, &r, 0, 0) == AUDIO_HB_CLASS_OK);
}

// §AUDIO-HB-UDP：走 UDP 時拿 client 讀到的封包數比主機的 udp 計數
static void testLostUdp(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    memset(&st, 0, sizeof(st));

    r = mk(600, 0, 0);
    r.flags = 0;
    r.udp = 600;
    CHECK(audioHbUpdate(&st, &r, 580, 1) == AUDIO_HB_CLASS_OK);
    r.encoded = 1200; r.udp = 1200;
    CHECK(audioHbUpdate(&st, &r, 580, 1) == AUDIO_HB_CLASS_OK);  // 第一則：等確認
    r.encoded = 1800; r.udp = 1800;
    CHECK(audioHbUpdate(&st, &r, 580, 1) == AUDIO_HB_CLASS_LOST);
    CHECK(st.lastDelta.udp == 600 && st.lastDelta.clientRecv == 0);
    r.encoded = 2400; r.udp = 2400;
    CHECK(audioHbUpdate(&st, &r, 1180, 1) == AUDIO_HB_CLASS_OK);
    // 主機安靜：兩邊都不動，不是 lost
    CHECK(audioHbUpdate(&st, &r, 1180, 1) == AUDIO_HB_CLASS_SILENT);
    // QUIC（計數 5000）退到 UDP（計數 1300）：接不起來的那一則不成立，下一則正常
    r = mk(3000, 600, 600);
    r.udp = 2400;
    CHECK(audioHbUpdate(&st, &r, 5000, 1) == AUDIO_HB_CLASS_OK);
    r.flags = 0;
    r.encoded = 3600; r.udp = 3000;
    CHECK(audioHbUpdate(&st, &r, 1300, 1) == AUDIO_HB_CLASS_OK);
    r.encoded = 4200; r.udp = 3600;
    CHECK(audioHbUpdate(&st, &r, 1890, 1) == AUDIO_HB_CLASS_OK);
    CHECK(st.pendingCount == 0);
}

static void testSendDropAndQueueStarve(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    memset(&st, 0, sizeof(st));

    // 編了卻沒交給任何傳輸（QUIC 拒收）
    r = mk(600, 0, 0);
    r.quicRefused = 600;
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_NONE);  // 第一則就是故障類：等確認
    r = mk(1200, 0, 0);
    r.quicRefused = 1200;
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_SEND_DROP);
    CHECK(st.lastDelta.quicRefused == 600);

    // 不知道 client 連接埠（沒有 QUIC 旗標）
    memset(&st, 0, sizeof(st));
    r = mk(600, 0, 0);
    r.flags = 0;
    r.dropped = 600;
    audioHbUpdate(&st, &r, 0, 0);
    r.encoded = 1200; r.dropped = 1200;
    CHECK(audioHbUpdate(&st, &r, 0, 0) == AUDIO_HB_CLASS_SEND_DROP);

    // 進了 QUIC 佇列卻沒有離開
    memset(&st, 0, sizeof(st));
    r = mk(600, 600, 0);
    audioHbUpdate(&st, &r, 0, 1);
    r = mk(1200, 1200, 0);
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_HOST_QUEUE_STARVE);
    // server 自己的 §AUDIO-QSTARVE 旗標也算
    memset(&st, 0, sizeof(st));
    r = mk(600, 600, 20);
    r.flags |= AUDIO_HB_FLAG_QSTARVE;
    audioHbUpdate(&st, &r, 20, 1);
    r = mk(1200, 1200, 40);
    r.flags |= AUDIO_HB_FLAG_QSTARVE;
    CHECK(audioHbUpdate(&st, &r, 40, 1) == AUDIO_HB_CLASS_HOST_QUEUE_STARVE);
    // 少量音訊（不到門檻）不判去向
    memset(&st, 0, sizeof(st));
    r = mk(40, 0, 0);
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_OK);
}

static void testCaptureDead(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    int i;
    memset(&st, 0, sizeof(st));

    // 擷取結束
    r = mk(600, 600, 600);
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    r.captureState = AUDIO_HB_CAPTURE_EXITED;
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_CAPTURE_DEAD);

    // 重建中：短暫一則不算，持續才算；重建好了馬上回 silent／ok
    memset(&st, 0, sizeof(st));
    r = mk(0, 0, 0);
    audioHbUpdate(&st, &r, 0, 1);
    r.captureState = AUDIO_HB_CAPTURE_REINIT;
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_SILENT);
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_CAPTURE_DEAD);
    r.captureState = AUDIO_HB_CAPTURE_RUNNING;
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_SILENT);

    // Linux：擷取迴圈卡在阻塞讀（狀態仍是 running、迴圈 3 秒以上沒轉）
    memset(&st, 0, sizeof(st));
    r = mk(600, 600, 600);
    r.flags |= AUDIO_HB_FLAG_CONTINUOUS;
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    r.tickAgeMs = 2900;  // 還沒到門檻，但 Linux 不該有「沒有封包」的窗：一樣判擷取沒在運作
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_OK);
    r.tickAgeMs = 4900;
    CHECK(audioHbUpdate(&st, &r, 600, 1) == AUDIO_HB_CLASS_CAPTURE_DEAD);
    // Windows（沒有 continuous 旗標）靜音時迴圈照轉：是 silent 不是 capture-dead
    memset(&st, 0, sizeof(st));
    r = mk(0, 0, 0);
    r.tickAgeMs = 12;
    for (i = 0; i < 5; i++) {
        CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_SILENT);
    }
    // Windows 的迴圈也可能卡住
    r.tickAgeMs = 3000;
    audioHbUpdate(&st, &r, 0, 1);
    CHECK(audioHbUpdate(&st, &r, 0, 1) == AUDIO_HB_CLASS_CAPTURE_DEAD);

    // 一直沒開始擷取（等不到 client 的音訊 ping）：前 8 則當靜音，之後算沒在運作
    memset(&st, 0, sizeof(st));
    r = mk(0, 0, 0);
    r.flags = 0;
    r.captureState = AUDIO_HB_CAPTURE_NOT_STARTED;
    for (i = 0; i < 8; i++) {
        CHECK(audioHbUpdate(&st, &r, 0, 0) == AUDIO_HB_CLASS_SILENT);
    }
    CHECK(audioHbUpdate(&st, &r, 0, 0) == AUDIO_HB_CLASS_CAPTURE_DEAD);
}

static void testCounterWrapAndNames(void)
{
    AUDIO_HB_STATE st;
    AUDIO_HB_REPORT r;
    memset(&st, 0, sizeof(st));

    r = mk(0xFFFFFF00u, 0xFFFFFF00u, 0xFFFFFF00u);
    audioHbUpdate(&st, &r, 1000, 1);
    r = mk(0x00000158u, 0x00000158u, 0x00000158u);  // 繞回，增量 600
    CHECK(audioHbUpdate(&st, &r, 1600, 1) == AUDIO_HB_CLASS_OK);
    CHECK(st.lastDelta.encoded == 600 && st.lastDelta.quicLeft == 600);

    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_SILENT), "silent") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_OK), "ok") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_SEND_DROP), "send-drop") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_HOST_QUEUE_STARVE), "host-queue-starve") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_LOST), "lost") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_CAPTURE_DEAD), "capture-dead") == 0);
    CHECK(strcmp(audioHbClassName(AUDIO_HB_CLASS_NONE), "none") == 0);
}

int main(void)
{
    testParse();
    testSilentAndOk();
    testLostNeedsConfirm();
    testLostUdp();
    testSendDropAndQueueStarve();
    testCaptureDead();
    testCounterWrapAndNames();
    printf("audio_heartbeat: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
