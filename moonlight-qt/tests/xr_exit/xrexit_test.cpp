// VipleStream 2.0 §XR-EXIT-PREP：xrexit.h 的判斷純邏輯測試（不連 Qt／SDL／OpenXR）。
#include "xrexit.h"

#include <cstdio>
#include <cstring>

static int g_Fail = 0;
#define CHECK(c)                                                                 \
    do {                                                                         \
        if (!(c)) {                                                              \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);              \
            g_Fail++;                                                            \
        }                                                                        \
    } while (0)

int main()
{
    using namespace xrexit;

    {
        // 正常由程式要求結束：啟用、最多 3 幀、總預算不超過 150 ms、GPU 閒置等待有上限。
        Input in;
        in.sessionBegun = true;
        in.emptyLayersAllowed = true;
        const Plan p = decide(in);
        CHECK(p.enabled);
        CHECK(p.skip == SkipReason::None);
        CHECK(p.frames == kMaxEmptyFrames);
        CHECK(p.frames == 3);
        CHECK(p.budgetUs == kTotalBudgetUs);
        CHECK(p.budgetUs <= 150000);
        CHECK(p.gpuIdleWaitUs == kGpuIdleWaitUs);
        CHECK(p.gpuIdleWaitUs > 0 && p.gpuIdleWaitUs < p.budgetUs);
        CHECK(std::strcmp(skipName(p.skip), "none") == 0);
    }

    {
        // 各種必須跳過的情況；frames／預算都要是 0，呼叫端才不會多等。
        const auto skipped = [](Input in, SkipReason want) {
            const Plan p = decide(in);
            CHECK(!p.enabled);
            CHECK(p.skip == want);
            CHECK(p.frames == 0);
            CHECK(p.budgetUs == 0);
            CHECK(p.gpuIdleWaitUs == 0);
            CHECK(skipName(p.skip) != nullptr);
        };
        Input base;
        base.sessionBegun = true;

        { Input in = base; in.enabled = false; skipped(in, SkipReason::Disabled); }
        { Input in = base; in.emptyLayersAllowed = false; skipped(in, SkipReason::EmptyLayersDisallowed); }
        { Input in = base; in.forced = true; skipped(in, SkipReason::Forced); }
        { Input in = base; in.handingBack = true; skipped(in, SkipReason::HandingBack); }
        { Input in = base; in.lost = true; skipped(in, SkipReason::Lost); }
        { Input in = base; in.runtimeStopping = true; skipped(in, SkipReason::RuntimeStopping); }
        { Input in = base; in.sessionBegun = false; skipped(in, SkipReason::NoSession); }
        { Input in = base; in.alreadyBlank = true; skipped(in, SkipReason::AlreadyBlank); }
        { Input in = base; in.sessionPaused = true; skipped(in, SkipReason::Paused); }

        // 同時多個條件時，強制／遺失／runtime 已停一律優先於「還在做」的判斷。
        { Input in = base; in.forced = true; in.lost = true; in.runtimeStopping = true; skipped(in, SkipReason::Forced); }
        { Input in = base; in.lost = true; in.runtimeStopping = true; skipped(in, SkipReason::Lost); }
        { Input in = base; in.runtimeStopping = true; skipped(in, SkipReason::RuntimeStopping); }
    }

    {
        // 幀數與總時間上限：正常 144 Hz（6.9 ms）可送滿 3 幀，並留空間等 GPU 閒置。
        Plan p = decide(Input{true, true, false, false, false, false, false, true});
        CHECK(p.enabled);
        Progress pr;
        pr.framePeriodUs = 6944;
        pr.elapsedUs = 0;
        pr.sent = 0;
        CHECK(shouldSendAnother(p, pr));
        pr.elapsedUs = 6944;
        pr.sent = 1;
        CHECK(shouldSendAnother(p, pr));
        pr.elapsedUs = 13888;
        pr.sent = 2;
        CHECK(shouldSendAnother(p, pr));
        pr.elapsedUs = 20832;
        pr.sent = 3;
        CHECK(!shouldSendAnother(p, pr));  // 送滿 3 幀就停
        CHECK(gpuIdleWaitLeftUs(p, 20832) == p.gpuIdleWaitUs);
    }

    {
        // 20 Hz（50 ms 一幀）時 3 幀加 GPU 閒置會超過 150 ms：只能再送 2 幀。
        Plan p = decide(Input{true, true, false, false, false, false, false, true});
        Progress pr;
        pr.framePeriodUs = 50000;
        CHECK(shouldSendAnother(p, pr));       // 0 + 50 + 30 <= 150
        pr.elapsedUs = 50000;
        pr.sent = 1;
        CHECK(shouldSendAnother(p, pr));       // 50 + 50 + 30 <= 150
        pr.elapsedUs = 100000;
        pr.sent = 2;
        CHECK(!shouldSendAnother(p, pr));      // 100 + 50 + 30 > 150
        CHECK(pr.sent < p.frames);
    }

    {
        // 未知週期（0）：送過一幀後用平均間隔估，慢幀不會讓總時間爆掉；第一幀可以送。
        Plan p = decide(Input{true, true, false, false, false, false, false, true});
        Progress pr;
        pr.elapsedUs = 0;
        pr.sent = 0;
        CHECK(shouldSendAnother(p, pr));
        pr.elapsedUs = 80000;
        pr.sent = 1;  // 平均值 80 ms，80 + 80 + 30 + 2 > 150
        CHECK(!shouldSendAnother(p, pr));
    }

    {
        // 剩餘預算低於 GPU 閒置＋餘裕時不再送；stopped 一律不送。
        Plan p = decide(Input{true, true, false, false, false, false, false, true});
        Progress pr;
        pr.elapsedUs = p.budgetUs - p.gpuIdleWaitUs - kFrameReserveUs;
        CHECK(!shouldSendAnother(p, pr));
        pr.elapsedUs = 0;
        pr.stopped = true;
        CHECK(!shouldSendAnother(p, pr));
        pr.stopped = false;
        p.frames = 0;
        CHECK(!shouldSendAnother(p, pr));
    }

    {
        // GPU 閒置等待：不超過 plan 的上限，也不會超過剩餘總預算。
        Plan p = decide(Input{true, true, false, false, false, false, false, true});
        CHECK(gpuIdleWaitLeftUs(p, 0) == p.gpuIdleWaitUs);
        CHECK(gpuIdleWaitLeftUs(p, p.budgetUs - 1000) == 1000);
        CHECK(gpuIdleWaitLeftUs(p, p.budgetUs) == 0);
        CHECK(gpuIdleWaitLeftUs(p, p.budgetUs + 5000) == 0);
        Plan off;
        CHECK(gpuIdleWaitLeftUs(off, 0) == 0);
        CHECK(gpuIdleWaitLeftUs(off, 1) == 0);
        CHECK(!shouldSendAnother(off, Progress{}));
    }

    {
        // §XR-EXIT-ORDER：停完 render thread、第一次探測閒置 → 正常釋放，釋放後再探一次。
        TeardownInput in;
        in.renderThreadStopped = true;
        in.videoPresent = true;
        in.canProbeQueue = true;
        in.queueProbeResult = 1;
        CHECK(probeBeforeRelease(in));
        TeardownPlan p = decideTeardown(in);
        CHECK(p.video == VideoTeardown::ReleaseNormal);
        CHECK(!p.markGpuWedged);
        CHECK(p.runProbeBefore == false);  // 呼叫端另外看 probeBeforeRelease()
        CHECK(p.runProbeAfter);
        CHECK(!p.abandonRuntime);
        CHECK(!postReleaseProbeWedged(true, 0));
        CHECK(!postReleaseProbeWedged(true, 1));
        CHECK(postReleaseProbeWedged(true, 2));
        CHECK(postReleaseProbeWedged(true, 3));
        CHECK(!postReleaseProbeWedged(false, 2));
    }

    {
        // 第一次探測逾時／失敗 → 標 GPU 卡住、跳過 GPU 等待、不再探第二次。
        TeardownInput in;
        in.videoPresent = true;
        in.canProbeQueue = true;
        for (int r = 2; r <= 3; r++) {
            in.queueProbeResult = r;
            TeardownPlan p = decideTeardown(in);
            CHECK(p.video == VideoTeardown::ReleaseWedged);
            CHECK(p.markGpuWedged);
            CHECK(!p.runProbeAfter);
            CHECK(!p.abandonRuntime);
        }
        // 進來前已經 wedged：不探測、直接走跳過 GPU 等待的釋放。
        in.gpuWedgedBefore = true;
        in.queueProbeResult = 0;
        CHECK(!probeBeforeRelease(in));
        TeardownPlan p = decideTeardown(in);
        CHECK(p.video == VideoTeardown::ReleaseWedged);
        CHECK(!p.markGpuWedged);
        CHECK(!p.runProbeAfter);
        CHECK(!p.abandonRuntime);
    }

    {
        // render thread 有期限內停不下來：整個留著（不再碰 video／runtime），標 GPU 卡住。
        TeardownInput in;
        in.renderThreadStopped = false;
        in.videoPresent = true;
        in.canProbeQueue = true;
        CHECK(!probeBeforeRelease(in));
        TeardownPlan p = decideTeardown(in);
        CHECK(p.video == VideoTeardown::LeakDetached);
        CHECK(p.markGpuWedged);
        CHECK(!p.runProbeAfter);
        CHECK(p.abandonRuntime);
    }

    {
        // 沒有影像路徑：可以探測，但沒有 video 要收，也不必探第二次。
        TeardownInput in;
        in.videoPresent = false;
        in.canProbeQueue = true;
        in.queueProbeResult = 1;
        CHECK(probeBeforeRelease(in));
        TeardownPlan p = decideTeardown(in);
        CHECK(p.video == VideoTeardown::None);
        CHECK(!p.runProbeAfter);
        CHECK(!p.markGpuWedged);
        // 探測函式不存在（0）時不誤判卡住，照正常路徑走。
        in.videoPresent = true;
        in.canProbeQueue = false;
        in.queueProbeResult = 0;
        CHECK(!probeBeforeRelease(in));
        p = decideTeardown(in);
        CHECK(p.video == VideoTeardown::ReleaseNormal);
        CHECK(!p.runProbeAfter);
        CHECK(!p.markGpuWedged);
    }

    {
        // §XR-OWNER：擁有者處置。共用別人的 XrContext 不刪；正常收尾與一般 bringUp 失敗可刪；
        // 有執行緒被放生（含 bringUp 失敗前影像 render thread 已起跑）只能洩漏、不可重用、要提示。
        {
            OwnerInput in;
            in.ownsContext = false;
            in.threadDetached = false;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::LeaveAlone);
            CHECK(!p.deleteContext);
            CHECK(!p.keepLeaked);
            CHECK(!p.reportUser);
            CHECK(p.allowNewXr);
            in.threadDetached = true;  // 共用者不因別人的 detached 自行決定
            const OwnerPlan q = planOwner(in);
            CHECK(q.action == OwnerAction::LeaveAlone);
            CHECK(!q.deleteContext);
            CHECK(!q.keepLeaked);
        }
        {
            OwnerInput in;  // 正常 shutdown 完
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::Delete);
            CHECK(p.deleteContext);
            CHECK(!p.keepLeaked);
            CHECK(p.allowNewXr);
            CHECK(!p.reportUser);
        }
        {
            OwnerInput in;  // bringUp 失敗，執行緒都已收好（例如 frame thread 還沒起跑）
            in.bringUpSucceeded = false;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::Delete);
            CHECK(p.deleteContext);
            CHECK(!p.keepLeaked);
            CHECK(p.allowNewXr);
        }
        {
            OwnerInput in;  // bringUp 成功但呼叫端忘了 shutdown：先收尾，不可直接刪
            in.shutdownDone = false;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::ShutdownFirst);
            CHECK(!p.deleteContext);
            CHECK(!p.keepLeaked);
            CHECK(!p.allowNewXr);
            CHECK(!p.reportUser);
        }
        {
            OwnerInput in;  // frame thread 或影像 render thread 被放生
            in.threadDetached = true;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::KeepLeaked);
            CHECK(!p.deleteContext);
            CHECK(p.keepLeaked);
            CHECK(!p.allowNewXr);
            CHECK(p.reportUser);
        }
        {
            OwnerInput in;  // bringUp 失敗，但影像 render thread 在破壞性收尾時被放生
            in.bringUpSucceeded = false;
            in.threadDetached = true;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::KeepLeaked);
            CHECK(!p.deleteContext);
            CHECK(p.keepLeaked);
            CHECK(!p.allowNewXr);
            CHECK(p.reportUser);
        }
        {
            OwnerInput in;  // 已經 detached 時即使 shutdownDone 標錯也不可刪
            in.shutdownDone = false;
            in.threadDetached = true;
            const OwnerPlan p = planOwner(in);
            CHECK(p.action == OwnerAction::KeepLeaked);
            CHECK(!p.deleteContext);
            CHECK(p.keepLeaked);
        }
    }

    if (g_Fail != 0) {
        std::printf("FAILED (%d failure(s))\n", g_Fail);
        return 1;
    }
    std::printf("PASSED (xrexit)\n");
    return 0;
}
