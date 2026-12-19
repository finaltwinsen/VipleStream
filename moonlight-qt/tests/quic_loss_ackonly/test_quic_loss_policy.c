// §Q-LOSS-ACKONLY：QuicLossPolicy.h 的純函式測試（不需要 picoquic）。
#include <stdio.h>
#include <string.h>

#include "QuicLossPolicy.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

int main(void)
{
    float disp = -1.0f, win = -1.0f;
    QUIC_LOSS_WINDOW w;

    // 路徑有回應時純 ACK 到期＝不知道；連續兩次探測沒回應就算遺失
    CHECK(quicAckOnlyExpiryIsUnjudged(0));
    CHECK(quicAckOnlyExpiryIsUnjudged(1));
    CHECK(!quicAckOnlyExpiryIsUnjudged(2));
    CHECK(!quicAckOnlyExpiryIsUnjudged(9));

    // 沒丟包的區網：sim_picoquic_loss.c 第一個場景的累積值（lost 全部是純 ACK）→ 0%
    memset(&w, 0, sizeof(w));
    CHECK(quicLossWindowUpdate(&w, 1304, 647, 0, 647, &disp, &win) == 1);
    CHECK(win == 0.0f && disp == 0.0f);

    // 樣本不足不評估、不改顯示值；滿了才歸零重來
    memset(&w, 0, sizeof(w));
    disp = 7.0f;
    CHECK(quicLossWindowUpdate(&w, 19, 19, 0, 0, &disp, &win) == 0 && disp == 7.0f);
    CHECK(quicLossWindowUpdate(&w, 20, 20, 0, 0, &disp, &win) == 0 && disp == 100.0f);
    CHECK(quicLossWindowUpdate(&w, 50, 20, 0, 0, &disp, &win) == 1 && win == 40.0f && disp == 0.0f);
    CHECK(w.winSent == 0 && w.winLost == 0);

    // 真的丟 80%：照實算出來
    memset(&w, 0, sizeof(w));
    CHECK(quicLossWindowUpdate(&w, 100, 84, 0, 20, &disp, &win) == 1 && win == 80.0f);

    // 先判遺失、下一個 tick 才認成 spurious：扣得回來（舊算法逐 tick 夾 0，這裡會留下 40%）
    memset(&w, 0, sizeof(w));
    CHECK(quicLossWindowUpdate(&w, 10, 20, 0, 0, &disp, &win) == 0);
    CHECK(quicLossWindowUpdate(&w, 50, 20, 20, 0, &disp, &win) == 1 && win == 0.0f);

    // 封包在前一個 tick 送出、這個 tick 才判成不知道：差是負的，不可以繞成很大的正數
    memset(&w, 0, sizeof(w));
    CHECK(quicLossWindowUpdate(&w, 40, 0, 0, 0, &disp, &win) == 0);
    CHECK(quicLossWindowUpdate(&w, 42, 10, 0, 10, &disp, &win) == 0 && w.winSent == 32 && w.winLost == 0);

    // 路徑死掉時 lost 會大於 sent：夾在 100%
    memset(&w, 0, sizeof(w));
    w.prevSent = 1000;
    CHECK(quicLossWindowUpdate(&w, 1050, 300, 0, 0, &disp, &win) == 1 && win == 100.0f);

    // 換任期只清降級視窗，累積基準留著（不然下一個 tick 會把整場重算一次）
    memset(&w, 0, sizeof(w));
    CHECK(quicLossWindowUpdate(&w, 30, 30, 0, 0, &disp, &win) == 0);
    quicLossWindowRestart(&w);
    CHECK(w.winSent == 0 && w.prevSent == 30);
    CHECK(quicLossWindowUpdate(&w, 80, 30, 0, 0, &disp, &win) == 1 && win == 0.0f);

    printf(g_fail ? "FAILED %d\n" : "ALL OK\n", g_fail);
    return g_fail != 0;
}
