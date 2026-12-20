// §LOGFIX-1215 LD-040 單元測試：streaming/inputstallpolicy.h（純邏輯，不依賴 Qt／SDL／Win32）。
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：
//   pwsh moonlight-qt\tests\input_stall_policy\run_tests.ps1
#include "../../app/streaming/inputstallpolicy.h"

#include <cstdio>

using namespace InputStallPolicy;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

// beat：節拍最後前進的時刻；stale：之後停滯多久；inputAfterBeat：輸入在節拍之後多久進來（負值＝之前）
static Sample make(uint32_t beat, uint32_t stale, int32_t phase, uint32_t waitCap, int32_t inputAfterBeat,
                   bool foreground = true, bool haveInput = true)
{
    Sample s;
    s.lastBeatChangeMs = beat;
    s.nowMs = beat + stale;
    s.phase = phase;
    s.waitCapMs = waitCap;
    s.haveLastInput = haveInput;
    s.lastInputMs = beat + (uint32_t)inputAfterBeat;
    s.foreground = foreground;
    return s;
}

int main()
{
    const uint32_t T = 1000000;

    // 1. 門檻：等待相位＝等待上限＋50；其他相位＝50（不可變鬆）
    CHECK(stallThresholdMs(kPhaseWait, 16) == 66);
    CHECK(stallThresholdMs(kPhaseWait, 1000) == 1050);
    CHECK(stallThresholdMs(kPhaseLoopTop, 16) == 50);
    CHECK(stallThresholdMs(0x200, 16) == 50);
    CHECK(stallThresholdMs(0x10000 | 106, 1000) == 50);

    // 2. 匿名 log 的誤報樣本（舊版等待上限 1000 ms，等待相位，游標沒被擷取）：
    //    觸發值 78～968 ms、總長最長到逾時的 1015 ms，全部不該報
    {
        const uint32_t stales[] = { 78, 94, 125, 156, 297, 407, 593, 734, 875, 968, 1000, 1015, 1049 };
        for (uint32_t st : stales) {
            CHECK(!isStall(make(T, st, kPhaseWait, 1000, 10)));
        }
        // 真的超過等待上限才回來＝卡在 SDL 裡
        CHECK(isStall(make(T, 1050, kPhaseWait, 1000, 10)));
        CHECK(isStall(make(T, 2016, kPhaseWait, 1000, 10)));
    }

    // 3. 現行等待上限 16 ms：閒置最多停滯到 16＋計時粒度，不報；卡在 SDL 泵裡（換顯示模式那類）照報
    CHECK(!isStall(make(T, 50, kPhaseWait, 16, 0 + 1)));
    CHECK(!isStall(make(T, 65, kPhaseWait, 16, 1)));
    CHECK(isStall(make(T, 66, kPhaseWait, 16, 1)));
    CHECK(isStall(make(T, 203, kPhaseWait, 16, 60)));    // DPT3PCR9VF
    CHECK(isStall(make(T, 1313, kPhaseWait, 16, 94)));   // KKYG47WFBH

    // 4. 處理相位（迴圈開頭、事件處理、SDL_USEREVENT）：門檻與舊版完全相同
    {
        const int32_t phases[] = { kPhaseLoopTop, 0x200, 0x300, 0x10000 | 106 };
        for (int32_t ph : phases) {
            CHECK(!isStall(make(T, 49, ph, 16, 1)));
            CHECK(isStall(make(T, 50, ph, 16, 0 + 1)) == false);  // 輸入才等了 49 ms
            CHECK(isStall(make(T, 51, ph, 16, 1)));               // 輸入等滿 50 ms
            CHECK(isStall(make(T, 407, ph, 16, 100)));
            CHECK(isStall(make(T, 407, ph, 1000, 100)));          // 等待上限不影響處理相位
        }
    }

    // 5. 沒有輸入、輸入在節拍停滯之前或同一刻：不報（純閒置、長時間處理但沒人在操作）
    CHECK(!isStall(make(T, 500, 0x200, 16, -1)));
    CHECK(!isStall(make(T, 500, 0x200, 16, 0)));
    CHECK(!isStall(make(T, 500, 0x200, 16, -100000)));
    // 輸入剛進來、還沒等滿 50 ms：不報
    CHECK(!isStall(make(T, 500, 0x200, 16, 451)));
    CHECK(isStall(make(T, 500, 0x200, 16, 450)));

    // 6. 下溢（§REVIEW-1203）：輸入時刻比 now 晚（now 先讀）不可被當成「等了很久」
    CHECK(!isStall(make(T, 300, 0x200, 16, 301)));
    CHECK(!isStall(make(T, 300, 0x200, 16, 316)));
    CHECK(!isStall(make(T, 1100, kPhaseWait, 1000, 1101)));

    // 7. 49.7 天繞回：節拍在繞回前、輸入與 now 在繞回後
    {
        Sample s = make(0xFFFFFF00u, 0x200, 0x200, 16, 0x110);
        CHECK(s.nowMs < s.lastBeatChangeMs);
        CHECK(isStall(s));
        s = make(0xFFFFFF00u, 0x200, 0x200, 16, 0x1F0);   // 輸入才等 16 ms
        CHECK(!isStall(s));
    }

    // 8. 不是前景：不報；拿不到最後輸入時刻：保守照報（與舊版相同）
    CHECK(!isStall(make(T, 500, 0x200, 16, 100, false)));
    CHECK(isStall(make(T, 500, 0x200, 16, 0, true, false)));
    CHECK(!isStall(make(T, 500, 0x200, 16, 0, false, false)));
    CHECK(!isStall(make(T, 60, kPhaseWait, 16, 0, true, false)));

    // 9. late wake：只有逾時回來才算；兩種來源各自一個位元
    CHECK(lateWakeKinds(false, 3, 12, true) == 0);
    CHECK(lateWakeKinds(true, 0, 0, false) == 0);
    CHECK(lateWakeKinds(true, 1, 9, false) == kLateSdlQueue);
    CHECK(lateWakeKinds(true, 1, 2, false) == kLateSdlQueue);
    CHECK(lateWakeKinds(true, 1, 1, false) == 0);    // 等待返回到查佇列之間剛好推進來的，不算晚
    CHECK(lateWakeKinds(true, 1, 0, false) == 0);
    CHECK(lateWakeKinds(true, 0, 0, true) == kLateWinQueue);
    CHECK(lateWakeKinds(true, 2, 16, true) == (kLateSdlQueue | kLateWinQueue));
    CHECK(lateWakeKinds(true, 3, 0, true) == kLateWinQueue);
    CHECK(lateWakeKinds(true, -1, 50, false) == 0);  // SDL_PeepEvents 失敗回 -1

    // 10. log 限量
    CHECK(printsOwnLine(1));
    CHECK(printsOwnLine(10));
    CHECK(!printsOwnLine(11));
    CHECK(isIdleWaitSymbol("NtUserMsgWaitForMultipleObjectsEx"));
    CHECK(isIdleWaitSymbol("MsgWaitForMultipleObjects"));
    CHECK(!isIdleWaitSymbol("NtUserPeekMessage"));
    CHECK(!isIdleWaitSymbol("NtGdiDdDDIGetDisplayModeList"));
    CHECK(!isIdleWaitSymbol(nullptr));
    CHECK(!isIdleWaitSymbol(""));
    CHECK(isQtModule("Qt6Core.dll"));
    CHECK(isQtModule("Qt6Gui.dll"));
    CHECK(isQtModule("qt6quick.dll"));
    CHECK(!isQtModule("SDL3.dll"));
    CHECK(!isQtModule("VipleStream.exe"));
    CHECK(!isQtModule("Qtz.dll"));
    CHECK(!isQtModule("Q"));
    CHECK(!isQtModule(nullptr));

    // 11. 螢幕變更停頓（§INPUT-STALL-DISPLAY）
    CHECK(!hadDisplayChange(false, T + 100, T));
    CHECK(!hadDisplayChange(true, T - 1, T));
    CHECK(hadDisplayChange(true, T, T));
    CHECK(hadDisplayChange(true, T + 250, T));
    // 49.7 天繞回前後
    CHECK(hadDisplayChange(true, 0x00000020u, 0xFFFFFFF0u));
    CHECK(!hadDisplayChange(true, 0xFFFFFFE0u, 0x00000020u));
    // 摘要計數：螢幕變更停頓不計入 summary
    CHECK(countsInSummary(false));
    CHECK(!countsInSummary(true));

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
