// StreamGuards.h 的單元測試，加上一個「控制連線重連中、兩條連線同時停頓」的時間軸模型。
//
// 模型不是實測：它把 ControlStream.c 裡三個決定點照程式的寫法排在同一條時間軸上，判斷本身呼叫的是
// StreamGuards.h 的真函式——
//   (1) 多連線存活 vrLinksAlive()                      ＝ sgLinksAlive(PONG 1 秒內、影像 1 秒內)
//   (2) IDR 請求送不出去 ctrlSendFailAction()          ＝ sgCtrlSendFailAction
//   (3) 重連迴圈的收尾（別的傳輸連續 2 秒不通就結束）  ＝ 這裡的 reconnLoopTick，照 controlReceiveThreadFunc 的寫法
// 沒有 ENet、沒有真的 socket；端到端要用模擬頭盔＋host 的 vr_multilink_fault 驗。
#include "StreamGuards.h"

#include <stdio.h>
#include <string.h>

static int g_fail;
static int g_checks;

#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

// ── sgStampMs／sgVideoRecent ──
static void testVideoRecent(void) {
    CHECK(sgStampMs(0) == 1);
    CHECK(sgStampMs(0x100000000ull) == 1);       // 低 32 位元剛好是 0
    CHECK(sgStampMs(12345) == 12345);
    CHECK(sgStampMs(0x1FFFFFFFFull) == 0xFFFFFFFFu);

    CHECK(!sgVideoRecent(0, 5000, 1000));        // 沒收過
    CHECK(sgVideoRecent(5000, 5000, 1000));      // 同一毫秒
    CHECK(sgVideoRecent(4001, 5000, 1000));      // 999 ms 前
    CHECK(!sgVideoRecent(4000, 5000, 1000));     // 剛好 1000 ms：不算
    CHECK(!sgVideoRecent(1, 5000, 1000));
    CHECK(sgVideoRecent(5003, 5000, 1000));      // 另一條執行緒剛寫入、比 now 新
    CHECK(sgVideoRecent(0xFFFFFF00u, 0x00000010u, 1000));   // 計時器迴繞：0x110 ms 前
    CHECK(!sgVideoRecent(0xFFFFF000u, 0x00000010u, 1000));  // 迴繞：0x1010 ms 前
    CHECK(!sgVideoRecent(5000, 5000, 0));        // 視窗 0：永遠不算
}

// ── sgLinksAlive ──
static void testLinksAlive(void) {
    CHECK(!sgLinksAlive(false, 2, true, true));  // 不是多連線場次
    CHECK(!sgLinksAlive(true, 0, true, true));   // 沒有連線（單一路徑的 VR）：影像不算
    CHECK(!sgLinksAlive(true, 2, false, false));
    CHECK(sgLinksAlive(true, 2, true, false));   // 原本的規則
    CHECK(sgLinksAlive(true, 2, false, true));   // 新加的：PONG 都掉了但影像還在到
    CHECK(sgLinksAlive(true, 1, true, true));
}

// ── sgCtrlSendFailAction ──
static void testSendFail(void) {
    // QUIC 可用：一律改走 QUIC（原本的行為）
    CHECK(sgCtrlSendFailAction(true, false, false) == SG_SENDFAIL_QUIC);
    CHECK(sgCtrlSendFailAction(true, true, false) == SG_SENDFAIL_QUIC);
    CHECK(sgCtrlSendFailAction(true, false, true) == SG_SENDFAIL_QUIC);
    CHECK(sgCtrlSendFailAction(true, true, true) == SG_SENDFAIL_QUIC);
    // 沒有 QUIC、多連線活著：丟掉（原本的行為）
    CHECK(sgCtrlSendFailAction(false, true, false) == SG_SENDFAIL_DROP);
    CHECK(sgCtrlSendFailAction(false, true, true) == SG_SENDFAIL_DROP);
    // 沒有 QUIC、連線看起來都不通，但控制連線正在重連：丟掉（新加的；原本是結束整場）
    CHECK(sgCtrlSendFailAction(false, false, true) == SG_SENDFAIL_DROP);
    // 都沒有、也不是重連中：結束（原本的行為；一般單一路徑場次走這條）
    CHECK(sgCtrlSendFailAction(false, false, false) == SG_SENDFAIL_TERMINATE);
}

// ── sgFirstFrameTimedOut ──
static void testFirstFrame(void) {
    CHECK(!sgFirstFrameTimedOut(false, false, 0, 99999, 10000));     // 還沒收過封包：另一個計時（-100）管
    CHECK(!sgFirstFrameTimedOut(true, true, 1000, 99999, 10000));    // 已經有完整畫面
    CHECK(!sgFirstFrameTimedOut(true, false, 1000, 10999, 10000));   // 9999 ms
    CHECK(sgFirstFrameTimedOut(true, false, 1000, 11000, 10000));    // 剛好 10 秒
    CHECK(sgFirstFrameTimedOut(true, false, 1000, 60000, 10000));
    CHECK(!sgFirstFrameTimedOut(true, false, 5000, 4000, 10000));    // 時鐘比起點早（不該發生）：不結束
}

// ── §MOUSE-ABS-EDGE ──
// 改動前的算法（InputStream.c 原文）：存入除以 ref-1，還原乘 ref，夾在 0～ref
static int oldMove(float frac, int delta, int ref) {
    short oldPos = (short)(frac * ref);
    int pos = oldPos + delta;
    return pos < 0 ? 0 : (pos > ref ? ref : pos);
}
static float oldStore(int x, int ref) {
    int c = x < 0 ? 0 : (x > ref - 1 ? ref - 1 : x);
    return ref > 1 ? c / (float)(ref - 1) : 0.0f;
}

static void testMouse(void) {
    static const int refs[] = { 2, 3, 100, 720, 1080, 1920, 2560, 3840, 7680, 32767 };
    unsigned r;
    int x;

    // 退化的參考尺寸
    CHECK(sgAbsToFraction(5, 0) == 0.0f);
    CHECK(sgAbsToFraction(5, 1) == 0.0f);
    CHECK(sgAbsToFraction(5, -3) == 0.0f);
    CHECK(sgAbsFromFraction(0.5f, 1) == 0);
    CHECK(sgAbsFromFraction(0.5f, 0) == 0);
    CHECK(sgAbsMove(0.5f, 10, 1) == 0);
    CHECK(sgAbsMove(0.5f, -10, 0) == 0);

    for (r = 0; r < sizeof(refs) / sizeof(refs[0]); r++) {
        const int ref = refs[r];
        int bad = 0;

        // 每一個座標：存入再還原要回到原位（不漂移）
        for (x = 0; x < ref; x++) {
            if (sgAbsFromFraction(sgAbsToFraction(x, ref), ref) != x) {
                bad++;
            }
        }
        CHECK(bad == 0);

        // 範圍外的座標夾到邊
        CHECK(sgAbsFromFraction(sgAbsToFraction(-5, ref), ref) == 0);
        CHECK(sgAbsFromFraction(sgAbsToFraction(ref + 5, ref), ref) == ref - 1);

        // 貼右緣之後往回移 1 格：要離得開
        {
            float f = sgAbsToFraction(ref - 1, ref);
            int pos = sgAbsMove(f, -1, ref);
            CHECK(pos == ref - 2 || ref == 2);
            if (ref == 2) {
                CHECK(pos == 0);
            }
            // 再往右推超過邊界：停在最後一格，不會是 ref
            CHECK(sgAbsMove(f, 1, ref) == ref - 1);
            CHECK(sgAbsMove(f, 30000, ref) == ref - 1);
        }
        // 貼左緣
        CHECK(sgAbsMove(sgAbsToFraction(0, ref), -1, ref) == 0);
        CHECK(sgAbsMove(sgAbsToFraction(0, ref), 1, ref) == 1);

        // 從右緣連續往左每次 1 格，走 ref-1 步要到 0（每一步都剛好 1 格）
        {
            float f = sgAbsToFraction(ref - 1, ref);
            int steps, pos = ref - 1, exact = 1;
            for (steps = 0; steps < ref - 1; steps++) {
                int next = sgAbsMove(f, -1, ref);
                if (next != pos - 1) {
                    exact = 0;
                }
                pos = next;
                f = sgAbsToFraction(pos, ref);
            }
            CHECK(exact);
            CHECK(pos == 0);
        }
    }

    // 確認這個測試抓得到原本的問題：舊算法在 1920 寬貼右緣、每次往左 1 格，永遠停在 1919
    {
        float f = oldStore(1919, 1920);
        int i, pos = 1919;
        for (i = 0; i < 50; i++) {
            pos = oldMove(f, -1, 1920);
            f = oldStore(pos, 1920);
        }
        CHECK(pos == 1919);
    }
}

// ── 時間軸模型 ──
// 一場平面多連線（兩條連線、沒有 QUIC），控制連線在 t=0 進入重連（peer 已銷毀）。
// 每 1 ms 一步：
//   連線通的時候，每 100 ms 收一次 PONG、每 8 ms 收一個影像封包；
//   [downFromMs, downToMs) 兩條連線都不通：PONG 與影像都沒有；
//   pongOnlyDown：這段期間只有 PONG 掉，影像照到；
//   影像接收端每 100 ms 要一次 IDR（最壞情況：每一次都送不出去，因為控制連線還沒連回來）；
//   控制連線在 reconnectAtMs 連回來（-1＝一直連不回來）。
// 回傳結束場次的時刻（毫秒），沒有結束回 -1。useNewRules＝0 時用改動前的規則（存活只看 PONG、重連中照樣結束）。
typedef struct {
    int downFromMs, downToMs;
    int pongOnlyDown;
    int reconnectAtMs;
    int runMs;
    int useNewRules;
} SCEN;

static int runScenario(const SCEN* s, const char** why) {
    uint32_t lastPongMs = 0, lastVideoMs = 0;
    uint64_t altDeadSinceMs = 0;
    int reconnecting = 1;
    int t;
    const uint64_t base = 100000;  // 起點不是 0（0 是「沒收過」）

    *why = "";
    for (t = 0; t < s->runMs; t++) {
        const uint64_t nowMs = base + (uint64_t)t;
        const int down = t >= s->downFromMs && t < s->downToMs;
        bool anyConfirmed, videoRecent, alive;

        if ((!down) && t % 100 == 0) {
            lastPongMs = sgStampMs(nowMs);
        }
        if ((!down || s->pongOnlyDown) && t % 8 == 0) {
            lastVideoMs = sgStampMs(nowMs);
        }
        if (reconnecting && s->reconnectAtMs >= 0 && t >= s->reconnectAtMs && !down) {
            reconnecting = 0;
        }

        // vrmlAnyAlive()：最近 1 秒內收過 PONG
        anyConfirmed = sgVideoRecent(lastPongMs, (uint32_t)nowMs, 1000);
        videoRecent = s->useNewRules && sgVideoRecent(lastVideoMs, (uint32_t)nowMs, SG_VIDEO_ALIVE_MS);
        alive = sgLinksAlive(true, 2, anyConfirmed, videoRecent);

        // (3) 重連迴圈：每圈看一次（模型裡每 100 ms），別的傳輸連續 2 秒不通就結束
        if (reconnecting && t % 100 == 0) {
            if (!alive) {
                if (altDeadSinceMs == 0) {
                    altDeadSinceMs = nowMs;
                }
                if (nowMs - altDeadSinceMs >= 2000) {
                    *why = "reconnect loop: no transport for 2 s";
                    return t;
                }
            }
            else {
                altDeadSinceMs = 0;
            }
        }

        // (2) IDR 請求：控制連線沒連回來就送不出去
        if (reconnecting && t % 100 == 50) {
            const int action = sgCtrlSendFailAction(false, alive, s->useNewRules ? reconnecting != 0 : false);
            if (action == SG_SENDFAIL_TERMINATE) {
                *why = "IDR request could not be sent";
                return t;
            }
        }
    }
    return -1;
}

static void testTimeline(void) {
    const char* why;
    int end;

    // A. 兩條同斷 1.5 秒（1000～2500 ms），控制連線 3 秒時連回來：不可結束
    {
        SCEN s = { 1000, 2500, 0, 3000, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  A new: both links down 1.5 s            -> %s%s\n", end < 0 ? "session survives" : "TERMINATED: ", end < 0 ? "" : why);
        CHECK(end < 0);
        // 改動前同一個情境會結束（確認模型抓得到原本的問題）
        s.useNewRules = 0;
        end = runScenario(&s, &why);
        printf("  A old: both links down 1.5 s            -> %s (t=%d ms, %s)\n", end < 0 ? "session survives" : "terminated", end, why);
        CHECK(end >= 0 && end < 2500);
        CHECK(strcmp(why, "IDR request could not be sent") == 0);
    }
    // B. 真的全斷（1000 ms 之後再也沒有封包）：要結束，而且在斷線後 4 秒內
    {
        SCEN s = { 1000, 1000000, 0, -1, 20000, 1 };
        end = runScenario(&s, &why);
        printf("  B new: everything down for good         -> terminated at t=%d ms (%s)\n", end, why);
        CHECK(end >= 1000 + 2000);       // 至少撐過「PONG 逾時」的 1 秒
        CHECK(end <= 1000 + 4000);       // 1 秒判定不通＋2 秒收尾，加上輪詢的零頭
        CHECK(strcmp(why, "reconnect loop: no transport for 2 s") == 0);
    }
    // C. 只有 PONG 掉了 5 秒，影像照到，控制連線一直連不回來：不可結束（存活加計影像）
    {
        SCEN s = { 1000, 6000, 1, -1, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  C new: PONGs lost 5 s, video still flows -> %s%s\n", end < 0 ? "session survives" : "TERMINATED: ", end < 0 ? "" : why);
        CHECK(end < 0);
        s.useNewRules = 0;
        end = runScenario(&s, &why);
        CHECK(end >= 0);
    }
    // D. 兩條同斷 2.5 秒：模型上還撐得住（1 秒判定＋2 秒收尾），3.5 秒就要結束
    {
        SCEN s = { 1000, 3500, 0, 5000, 10000, 1 };
        end = runScenario(&s, &why);
        printf("  D new: both links down 2.5 s            -> %s\n", end < 0 ? "session survives" : "terminated");
        CHECK(end < 0);
        s.downToMs = 4500;
        end = runScenario(&s, &why);
        printf("  D new: both links down 3.5 s            -> %s (t=%d ms)\n", end < 0 ? "session survives" : "terminated", end);
        CHECK(end >= 0);
    }
    // E. 沒有任何中斷：不結束
    {
        SCEN s = { 0, 0, 0, 500, 10000, 1 };
        end = runScenario(&s, &why);
        CHECK(end < 0);
    }
}

int main(void) {
    testVideoRecent();
    testLinksAlive();
    testSendFail();
    testFirstFrame();
    testMouse();
    printf("timeline model:\n");
    testTimeline();
    printf("%s: %d checks, %d failed\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
