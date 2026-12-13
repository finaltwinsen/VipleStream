// §REVIEW-1214 U007#3'：moonlight-common-c 的 src/ControlReplayWindow.h 的單元測試（純邏輯）。
//   pwsh moonlight-qt\tests\control_replay_window\run_tests.ps1
#include "../../moonlight-common-c/moonlight-common-c/src/ControlReplayWindow.h"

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

// 收一則：能收就記下並回 true
static bool accept(CTL_REPLAY_WINDOW* w, uint32_t seq)
{
    if (!ctlReplayCheck(w, seq)) {
        return false;
    }
    ctlReplayMark(w, seq);
    return true;
}

static void testInOrderAndReplay(void)
{
    CTL_REPLAY_WINDOW w;
    ctlReplayReset(&w);
    // 第一則（任意起點）一定收
    CHECK(accept(&w, 1000));
    CHECK(accept(&w, 1001));
    CHECK(accept(&w, 1002));
    // 重放
    CHECK(!accept(&w, 1000));
    CHECK(!accept(&w, 1001));
    CHECK(!accept(&w, 1002));
    CHECK(accept(&w, 1003));
}

static void testReorder(void)
{
    CTL_REPLAY_WINDOW w;
    ctlReplayReset(&w);
    CHECK(accept(&w, 10));
    CHECK(accept(&w, 15));  // 跳號
    CHECK(accept(&w, 12));  // 晚到的收
    CHECK(accept(&w, 11));
    CHECK(!accept(&w, 12)); // 晚到的那則再來一次＝重放
    CHECK(accept(&w, 13));
    CHECK(accept(&w, 14));
    CHECK(!accept(&w, 15));
}

static void testWindowEdge(void)
{
    CTL_REPLAY_WINDOW w;
    ctlReplayReset(&w);
    CHECK(accept(&w, 0));
    CHECK(accept(&w, 5000));
    // 5000-4095＝905 還在視窗內（沒看過）：收
    CHECK(accept(&w, 905));
    // 5000-4096＝904 比視窗舊：丟
    CHECK(!accept(&w, 904));
    CHECK(!accept(&w, 0));
    // 視窗往前移時，環上同一格代表的舊 seq 要清掉：905+4096＝5001 不可被誤判成重放
    CHECK(accept(&w, 5001));
    // 大跳號（超過整個視窗）：整個清掉
    CHECK(accept(&w, 100000));
    CHECK(accept(&w, 100000 - 4095));
    CHECK(!accept(&w, 5001));
}

static void testWrap(void)
{
    CTL_REPLAY_WINDOW w;
    ctlReplayReset(&w);
    CHECK(accept(&w, 0xFFFFFFFEu));
    CHECK(accept(&w, 0xFFFFFFFFu));
    CHECK(accept(&w, 0u));      // 迴繞
    CHECK(accept(&w, 1u));
    CHECK(!accept(&w, 0xFFFFFFFFu));
    CHECK(!accept(&w, 0u));
    CHECK(w.top == 1u);
}

static void testCheckDoesNotMark(void)
{
    CTL_REPLAY_WINDOW w;
    ctlReplayReset(&w);
    CHECK(accept(&w, 7));
    // 只 check、解密失敗沒 mark：之後真的那則仍要能收
    CHECK(ctlReplayCheck(&w, 9));
    CHECK(ctlReplayCheck(&w, 9));
    CHECK(accept(&w, 9));
    CHECK(accept(&w, 8));
}

int main(void)
{
    testInOrderAndReplay();
    testReorder();
    testWindowEdge();
    testWrap();
    testCheckDoesNotMark();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
