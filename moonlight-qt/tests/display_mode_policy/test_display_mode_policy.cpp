// §STALL-MODESET 單元測試：streaming/displaymodepolicy.h（純邏輯，不依賴 Qt／SDL）。
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：
//   pwsh moonlight-qt\tests\display_mode_policy\run_tests.ps1
#include "../../app/streaming/displaymodepolicy.h"

#include <cstdio>

using namespace DisplayModePolicy;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static bool expectPick(const Pick& p, int w, int h, int hz, Reason r)
{
    return p.mode.width == w && p.mode.height == h && p.mode.refreshHz == hz && p.reason == r;
}

int main()
{
    // 現場機器（KKYG47WFBH）：2560x1440 面板，180／120／90／60 Hz 都被回報
    const Mode panel[] = {
        { 2560, 1440, 180 },
        { 2560, 1440, 120 },
        { 2560, 1440, 90 },
        { 2560, 1440, 60 },
        { 1920, 1080, 240 },
        { 1920, 1080, 120 },
    };
    const int panelCount = (int)(sizeof(panel) / sizeof(panel[0]));

    // 1. 一般情況：桌面同解析度、Hz 可被 fps 整除 → 最高 Hz
    {
        Pick p = pickBestMode({ 2560, 1440, 180 }, panel, panelCount, 1920, 1080, 30, false);
        CHECK(expectPick(p, 2560, 1440, 180, Reason::DesktopResolution));
    }

    // 2. fps 整除不到 180，退到 120
    {
        Pick p = pickBestMode({ 2560, 1440, 180 }, panel, panelCount, 1920, 1080, 40, false);
        CHECK(expectPick(p, 2560, 1440, 120, Reason::DesktopResolution));
    }

    // 3. matchVideo（慢 GPU）：找不小於畫面、Hz 被 fps 整除的最高 Hz
    //    （1920x1080@240 與桌面同長寬比且 Hz 更高，會取代 2560x1440@180）
    {
        Pick p = pickBestMode({ 2560, 1440, 180 }, panel, panelCount, 1920, 1080, 60, true);
        CHECK(expectPick(p, 1920, 1080, 240, Reason::VideoResolution));
    }

    // 4. 完全沒有整除的模式（120 fps 串流在 60 Hz 螢幕）→ 沿用桌面模式
    {
        const Mode sixty[] = { { 2560, 1440, 60 }, { 1920, 1080, 60 } };
        Pick p = pickBestMode({ 2560, 1440, 60 }, sixty, 2, 1920, 1080, 100, false);
        CHECK(p.reason == Reason::Fallback);
        CHECK(expectPick(p, 2560, 1440, 60, Reason::Fallback));
    }

    // 5. 桌面比畫面小（縮放桌面）→ 先取面板原生（面積最大）再套規則
    {
        Pick p = pickBestMode({ 1280, 720, 60 }, panel, panelCount, 1920, 1080, 60, false);
        CHECK(expectPick(p, 2560, 1440, 180, Reason::DesktopResolution));
    }

    // 6. 沒有模式清單可用 → 桌面模式
    {
        Pick p = pickBestMode({ 1920, 1080, 60 }, nullptr, 0, 1920, 1080, 60, false);
        CHECK(expectPick(p, 1920, 1080, 60, Reason::Fallback));
    }

    // 7. 模式清單裡有無效項目（0 Hz、0 寬）不會被挑到，也不會除以零
    {
        const Mode dirty[] = { { 0, 0, 0 }, { 2560, 1440, 0 }, { 2560, 1440, 120 } };
        Pick p = pickBestMode({ 2560, 1440, 120 }, dirty, 3, 1920, 1080, 60, false);
        CHECK(expectPick(p, 2560, 1440, 120, Reason::DesktopResolution));
    }

    // 8. fps<=0 不會除以零，直接沿用桌面模式
    {
        Pick p = pickBestMode({ 2560, 1440, 120 }, panel, panelCount, 1920, 1080, 0, false);
        CHECK(expectPick(p, 2560, 1440, 120, Reason::Fallback));
    }

    // 9. sameMode
    {
        CHECK(sameMode({ 1920, 1080, 60 }, { 1920, 1080, 60 }));
        CHECK(!sameMode({ 1920, 1080, 60 }, { 1920, 1080, 120 }));
        CHECK(!sameMode({ 1920, 1080, 60 }, { 1920, 1200, 60 }));
        CHECK(!isValid({ 0, 1080, 60 }));
    }

    // 10. ModeSetGate：同一個目標不重換（斷開 WM_DISPLAYCHANGE 回授）
    {
        ModeSetGate gate;
        const Mode want { 2560, 1440, 180 };
        CHECK(gate.evaluate(want, want, 10000, 0) == ModeSetGate::Decision::SkipSameMode);
    }

    // 10b. §REVIEW-1224：補幀的場次用補完之後的張數挑更新率
    {
        CHECK(shownFps(120, 120, false) == 120);  // 沒補幀、主機拒絕、VR
        CHECK(shownFps(120, 60, true) == 120);    // 兩倍
        CHECK(shownFps(180, 60, true) == 180);    // 三倍
        CHECK(shownFps(75, 37, true) == 75);      // 除不盡：不能用 37×2
        CHECK(shownFps(30, 30, true) == 60);      // 主機照送完整幀率、補成兩倍
        CHECK(shownFps(120, 120, true) == 240);
        CHECK(shownFps(0, 60, true) == 60);

        const Mode desktop { 2560, 1440, 165 };
        const Mode modes[] = { { 2560, 1440, 60 }, { 2560, 1440, 144 }, { 2560, 1440, 165 } };
        // 原本拿主機送的 60 去挑，會換成 60 Hz，120 張亮不完
        CHECK(pickBestMode(desktop, modes, 3, 2560, 1440, 60, false).mode.refreshHz == 60);
        CHECK(pickBestMode(desktop, modes, 3, 2560, 1440, shownFps(120, 60, true), false).mode.refreshHz == 165);
        // 補幀中、渲染器補不了、中途停補（主機改送 120）、主機拒絕：都是同一個更新率
        const Mode multi[] = { { 2560, 1440, 60 }, { 2560, 1440, 120 }, { 2560, 1440, 180 } };
        CHECK(pickBestMode(desktop, multi, 3, 2560, 1440, shownFps(120, 60, true), false).mode.refreshHz == 120);
        CHECK(pickBestMode(desktop, multi, 3, 2560, 1440, shownFps(120, 120, false), false).mode.refreshHz == 120);
    }

    // 11. 剛有輸入 → 等使用者手停下來
    {
        ModeSetGate gate;
        const Mode want { 2560, 1440, 120 };
        const Mode current { 2560, 1440, 180 };
        CHECK(gate.evaluate(want, current, 10000, 9900) == ModeSetGate::Decision::SkipNotQuiet);
        CHECK(gate.evaluate(want, current, 10399, 10000) == ModeSetGate::Decision::SkipNotQuiet);
        // 安靜超過 400 ms 才換
        CHECK(gate.evaluate(want, current, 10400, 10000) == ModeSetGate::Decision::Apply);
    }

    // 12. 換過之後 2 秒內不再換（拓撲變化成串到達）
    {
        ModeSetGate gate;
        const Mode want { 2560, 1440, 120 };
        const Mode current { 2560, 1440, 180 };
        CHECK(gate.evaluate(want, current, 20000, 0) == ModeSetGate::Decision::Apply);
        gate.noteApplied(20000);
        CHECK(gate.hasApplied());
        CHECK(gate.lastApplyMs() == 20000);
        // 目標已經變成 current（換成功了）→ 去重優先於節流
        CHECK(gate.evaluate(want, want, 20001, 0) == ModeSetGate::Decision::SkipSameMode);
        // 又想要另一個模式，但還在 2 秒內 → 先不換
        CHECK(gate.evaluate({ 2560, 1440, 90 }, want, 20100, 0) == ModeSetGate::Decision::SkipTooSoon);
        CHECK(gate.evaluate({ 2560, 1440, 90 }, want, 21999, 0) == ModeSetGate::Decision::SkipTooSoon);
        CHECK(gate.evaluate({ 2560, 1440, 90 }, want, 22000, 0) == ModeSetGate::Decision::Apply);
    }

    // 13. reset() 之後不會再被上一次的紀錄擋住
    {
        ModeSetGate gate;
        const Mode want { 2560, 1440, 90 };
        const Mode current { 2560, 1440, 180 };
        gate.noteApplied(30000);
        CHECK(gate.evaluate(want, current, 30010, 0) == ModeSetGate::Decision::SkipTooSoon);
        gate.reset();
        CHECK(!gate.hasApplied());
        CHECK(gate.evaluate(want, current, 30010, 0) == ModeSetGate::Decision::Apply);
    }

    // 14. 32 位元無號時間戳繞回（49.7 天）不會誤判
    {
        ModeSetGate gate;
        const Mode want { 1920, 1080, 60 };
        const Mode current { 1920, 1080, 120 };
        gate.noteApplied(0xFFFFFF00u);
        // §REVIEW-1215 R092：註解原本寫反了（斷言沒動）。繞回後過了 0x1100 ms（4352 ms），超過 2 秒 → 可換；
        // 下一行只過了 0x110 ms（272 ms），還在 2 秒內 → 不換
        CHECK(gate.evaluate(want, current, 0x00001000u, 0) == ModeSetGate::Decision::Apply);
        CHECK(gate.evaluate(want, current, 0x00000010u, 0) == ModeSetGate::Decision::SkipTooSoon);
    }

    printf("%s: %d checks, %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
