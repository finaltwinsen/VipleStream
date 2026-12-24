// §VR-SYNTH-SHARED 的純邏輯測試（不連 Qt／OpenXR）：四條共用 swapchain 的 slot 選擇、
// 全速↔補幀原地切換、補幀遲到退回重複真幀、場次結束結算、重建失敗的切換統計。
// 建置與執行：tests/xr_synth_auto/build.sh（或見 REPORT）
#include "streaming/xr/xrswapring.h"

#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL line %d: %s | %s\n", __LINE__, #cond, msg);  \
            g_Fail++;                                                      \
        }                                                                  \
    } while (0)

int main()
{
    using namespace xrswap;

    // ---- 四條輪流：真的在 A、補幀在下一條 B，下一張從 C 開始；沒補幀只前進一條
    {
        int next = 0;
        const int r0 = realSlotFor(next);
        const int s0 = synthSlotFor(r0);
        CHECK(r0 == 0 && s0 == 1, "frame 0: real slot 0, synth slot 1");
        CHECK(nextSlotAfter(r0, true) == 2, "with synth published next frame starts at slot 2");
        const int r1 = realSlotFor(2);
        const int s1 = synthSlotFor(r1);
        CHECK(r1 == 2 && s1 == 3, "frame 1: real slot 2, synth slot 3");
        CHECK(nextSlotAfter(r1, true) == 0, "wraps back to slot 0 after two frames");
        // 補幀遲到／沒補：只有真的那一條 release，下一張往後一條，不會蓋掉剛發布的真的
        CHECK(nextSlotAfter(r0, false) == 1, "late synth: next frame starts at slot 1, not 2");
        CHECK(nextSlotAfter(r1, false) == 3, "late synth on frame 1: next starts at slot 3");
        CHECK(synthSlotFor(-1) == -1 && nextSlotAfter(-1, true) == -1, "invalid slot stays invalid");
        CHECK(realSlotFor(3, 3) == 0 && synthSlotFor(2, 3) == 0 && nextSlotAfter(2, true, 3) == 1,
              "slot arithmetic works for any ring size");
    }

    // ---- 切換：共用四條且尺寸相同 → 原地切換不重建；尺寸不同（注視點圖層等）→ 重建
    {
        CHECK(switchAction(false, false, true, true) == SwitchAction::None, "no change: no action");
        CHECK(switchAction(true, true, true, true) == SwitchAction::None, "no change while synth on");
        CHECK(switchAction(false, true, true, true) == SwitchAction::InPlace,
              "shared ring + same geometry: full rate to synth in place");
        CHECK(switchAction(true, false, true, true) == SwitchAction::InPlace,
              "shared ring + same geometry: synth to full rate in place");
        CHECK(switchAction(false, true, true, false) == SwitchAction::Rebuild,
              "geometry differs: keep the old rebuild path");
        CHECK(switchAction(false, true, false, true) == SwitchAction::Rebuild,
              "not a shared-ring session: keep the old rebuild path");
        CHECK(canShareSwapchain(2880, 2880, 2880, 2880) && !canShareSwapchain(2880, 2880, 2880, 4320) &&
                  !canShareSwapchain(2880, 2880, 1440, 2880) && !canShareSwapchain(0, 2880, 0, 2880),
              "same size shares; different size or empty does not");
    }

    // ---- 補幀遲到：決定略過／目標還太早／右眼不在都不畫補出的那一半，真的那一張已發布
    {
        CHECK(synthDecision(false, false, false, false) == SynthDecision::Draw, "normal frame draws synth half");
        CHECK(synthDecision(true, false, false, false) == SynthDecision::SkipBusy, "newer pending: skip busy");
        CHECK(synthDecision(true, true, false, false) == SynthDecision::Draw,
              "hold frame may still draw synth even with newer pending");
        CHECK(synthDecision(false, false, true, false) == SynthDecision::SkipReuse,
              "target image too early to rewrite: skip, repeat real");
        CHECK(synthDecision(false, false, false, true) == SynthDecision::SkipRightMissing,
              "right eye missing: skip, repeat real");
        CHECK(synthDecision(true, false, true, false) == SynthDecision::SkipBusy, "busy takes precedence");
        // 模型：frame 0 真的發布、補幀遲到；frame thread 重複顯示真的（hasSynth=false）；下一張 frame 1 用下一條
        bool hasSynth0 = false;
        int next = nextSlotAfter(0, false);
        CHECK(!hasSynth0 && next == 1 && realSlotFor(next) == 1 && synthSlotFor(1) == 2,
              "late synth: repeat real only, next frame uses next slot");
    }

    // ---- 場次結束：pending 的切換視窗要在結束時結算，不能跨場次
    {
        SwitchTracker t;
        t.beginSwitch();
        t.noteDropped();
        t.noteDropped();
        CHECK(t.pending() && t.windowMissed() == 2 && t.missed() == 0, "drops during pending window are counted");
        t.finish();
        CHECK(!t.pending() && t.missed() == 2 && t.windowMissed() == 0, "end of session closes pending window");
        t.finish();
        CHECK(t.missed() == 2, "finish twice does not double count");
        t.resetAll();
        CHECK(t.switches() == 0 && t.missed() == 0 && !t.pending(), "reset clears all");
    }

    // ---- 重建失敗：切換後 ensure/轉換失敗的影格計入切換遺漏，下一次成功發布才關視窗；成功切換漏 0 格
    {
        SwitchTracker ok;
        ok.beginSwitch();
        CHECK(ok.notePublished(), "first published frame closes the switch window");
        CHECK(ok.switches() == 1 && ok.missed() == 0 && !ok.pending(), "in-place switch loses zero frames");

        SwitchTracker fail;
        fail.beginSwitch();
        fail.noteDropped();  // ensureSwapchain 回 false：這一張丟掉
        fail.noteDropped();  // 轉換/map 失敗
        fail.noteDropped();
        CHECK(fail.pending() && fail.windowMissed() == 3, "failed frames accumulate while rebuild is pending");
        CHECK(fail.notePublished(), "later successful frame closes the window");
        CHECK(fail.switches() == 1 && fail.missed() == 3 && !fail.pending(), "rebuild failure reports three missed frames");
        fail.noteDropped();
        CHECK(fail.missed() == 3, "drops after window closed are not attributed to the switch");
    }

    if (g_Fail == 0) {
        std::printf("swap_ring_test: all checks passed\n");
        return 0;
    }
    std::printf("swap_ring_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
