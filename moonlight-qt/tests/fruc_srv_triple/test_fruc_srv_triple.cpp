// §FRUC-SRV-3X：主機協力補幀三倍純邏輯（streaming/frucsrvtriple.h）的單元測試。
// 不依賴 Qt／SDL／Vulkan，以同目錄 build.sh 在 Git Bash 用 g++ 編譯執行。
#include "frucsrvtriple.h"

#include <cmath>
#include <cstdio>
#include <initializer_list>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((double)(a) - (double)(b)) <= (double)(eps))

int main()
{
    using namespace FrucSrvTriple;

    // 1. activeRatioForUiFps
    CHECK(activeRatioForUiFps(120, false) == 2);
    CHECK(activeRatioForUiFps(89, true) == 2);
    CHECK(activeRatioForUiFps(90, true) == 3);
    CHECK(activeRatioForUiFps(120, true) == 3);
    CHECK(activeRatioForUiFps(60, true) == 2);
    CHECK(activeRatioForUiFps(0, true) == 3);   // 未知 FPS 時保留 tripleWanted

    // 2. planSessionFps 與 effectiveBitrateFps 對齊
    {
        const auto p = planSessionFps(120, 120, true);
        CHECK(p.tripleActive && p.ratio == 3 && p.serverFps == 40);
        CHECK(p.reason == FrucFpsPolicy::Reason::TripleRequested);
        CHECK(effectiveBitrateFps(120, true) == 40);

        const auto p180 = planSessionFps(180, 180, true);
        CHECK(p180.tripleActive && p180.ratio == 3 && p180.serverFps == 60);
        CHECK(effectiveBitrateFps(180, true) == 60);

        // 90 fps＝三倍的下限（主機 30 fps），89 就退回兩倍
        const auto p90 = planSessionFps(90, 90, true);
        CHECK(p90.tripleActive && p90.ratio == 3 && p90.serverFps == 30);
        CHECK(effectiveBitrateFps(90, true) == 30);
        const auto p89 = planSessionFps(89, 120, true);
        CHECK(!p89.tripleActive && p89.ratio == 2 && p89.serverFps == 44);
        CHECK(p89.reason == FrucFpsPolicy::Reason::TripleFloor);
        CHECK(effectiveBitrateFps(89, true) == 44);

        const auto p240 = planSessionFps(240, 240, true);
        CHECK(p240.tripleActive && p240.ratio == 3 && p240.serverFps == 80);
        CHECK(effectiveBitrateFps(240, true) == 80);
        CHECK(planSessionFps(120, 144, true).serverFps == 40);

        const auto pd = planSessionFps(120, 120, false);
        CHECK(!pd.tripleActive && pd.ratio == 2 && pd.serverFps == 60);
        CHECK(effectiveBitrateFps(120, false) == 60);

        // DualFloorFullRate（例如 30 fps、螢幕 60 Hz）
        const auto pf = planSessionFps(30, 60, true);
        CHECK(!pf.tripleActive && pf.ratio == 1 && pf.serverFps == 30);
        CHECK(pf.reason == FrucFpsPolicy::Reason::DualFloorFullRate);
        CHECK(planSessionFps(30, 60, false).serverFps == 30);

        // 降級、停補、恢復時 LiRequestFpsChange 的目標幀率
        CHECK(serverFpsForRatio(120, 2) == 60);
        CHECK(serverFpsForRatio(120, 3) == 40);
        CHECK(serverFpsForRatio(120, 1) == 120);   // 停補：完整幀率
        CHECK(serverFpsForRatio(120, 0) == 120);
        CHECK(serverFpsForRatio(480, 1) == 360);   // 改幀率訊息的上限
        CHECK(serverFpsForRatio(0, 1) == 0);
        CHECK(serverFpsForRatio(0, 2) == 0);
        CHECK(serverFpsForRatio(-1, 3) == 0);
    }

    // 3. buildWarpPlan
    {
        // 內插 2x
        const auto w2i = buildWarpPlan(false, false, false, 0);
        CHECK(w2i.count == 1);
        CHECK_NEAR(w2i.pass[0].t, 0.5f, 1e-6);
        CHECK(w2i.pass[0].mode == SrvWarp::kModeInterp);

        // 內插 3x
        const auto w3i = buildWarpPlan(true, false, false, 0);
        CHECK(w3i.count == 2);
        CHECK_NEAR(w3i.pass[0].t, 1.0f / 3.0f, 1e-6);
        CHECK_NEAR(w3i.pass[1].t, 2.0f / 3.0f, 1e-6);
        CHECK(w3i.pass[0].mode == SrvWarp::kModeInterp);
        CHECK(w3i.pass[1].mode == SrvWarp::kModeInterp);

        // 外推 2x
        const auto w2e = buildWarpPlan(false, true, false, 0);
        CHECK(w2e.count == 1);
        CHECK_NEAR(w2e.pass[0].t, 0.5f, 1e-6);
        CHECK(w2e.pass[0].mode == SrvWarp::kModeExtrap);

        // 外推 3x
        const auto w3e = buildWarpPlan(true, true, false, 0);
        CHECK(w3e.count == 2);
        CHECK_NEAR(w3e.pass[0].t, 1.0f / 3.0f, 1e-6);
        CHECK_NEAR(w3e.pass[1].t, 2.0f / 3.0f, 1e-6);
        CHECK(w3e.pass[0].mode == SrvWarp::kModeExtrap);
        CHECK(w3e.pass[1].mode == SrvWarp::kModeExtrap);

        // 首幀內插 2x / 3x -> 直接輸出當前幀（t=0, kModeExtrap）
        const auto wf2 = buildWarpPlan(false, false, true, 0);
        CHECK(wf2.count == 1 && wf2.pass[0].t == 0.0f && wf2.pass[0].mode == SrvWarp::kModeExtrap);
        const auto wf3 = buildWarpPlan(true, false, true, 0);
        CHECK(wf3.count == 2);
        CHECK(wf3.pass[0].t == 0.0f && wf3.pass[0].mode == SrvWarp::kModeExtrap);
        CHECK(wf3.pass[1].t == 0.0f && wf3.pass[1].mode == SrvWarp::kModeExtrap);

        // 首幀外推維持正常外推位置
        const auto wfe = buildWarpPlan(true, true, true, 0);
        CHECK(wfe.count == 2 && wfe.pass[0].mode == SrvWarp::kModeExtrap);
        CHECK_NEAR(wfe.pass[0].t, 1.0f / 3.0f, 1e-6);
        CHECK_NEAR(wfe.pass[1].t, 2.0f / 3.0f, 1e-6);

        // 信心不足重複規則：內插兩張皆 repeat previous、外推兩張皆 repeat current
        const int repPrev = static_cast<int>(SrvWarp::repeatMode(false));
        const int repCurr = static_cast<int>(SrvWarp::repeatMode(true));
        const auto wr3i = buildWarpPlan(true, false, false, repPrev);
        CHECK(wr3i.count == 2);
        CHECK(wr3i.pass[0].mode == SrvWarp::kModeRepeatPrevious);
        CHECK(wr3i.pass[1].mode == SrvWarp::kModeRepeatPrevious);
        const auto wr3e = buildWarpPlan(true, true, false, repCurr);
        CHECK(wr3e.count == 2);
        CHECK(wr3e.pass[0].mode == SrvWarp::kModeRepeatCurrent);
        CHECK(wr3e.pass[1].mode == SrvWarp::kModeRepeatCurrent);

        // 3x 降級成 2x 時：effectiveTriple=false -> 補一張 t=0.5
        const auto wd = buildWarpPlan(false, false, false, 0);
        CHECK(wd.count == 1);
        CHECK_NEAR(wd.pass[0].t, 0.5f, 1e-6);
    }

    // 4. buildPresentOrder
    {
        const auto o1 = buildPresentOrder(false, false, false);
        CHECK(o1.count == 1 && o1.order[0] == PresentSlot::Real);

        const auto o2i = buildPresentOrder(true, false, false);
        CHECK(o2i.count == 2 && o2i.order[0] == PresentSlot::Interp1 && o2i.order[1] == PresentSlot::Real);

        const auto o2e = buildPresentOrder(true, false, true);
        CHECK(o2e.count == 2 && o2e.order[0] == PresentSlot::Real && o2e.order[1] == PresentSlot::Interp1);

        const auto o3i = buildPresentOrder(true, true, false);
        CHECK(o3i.count == 3
              && o3i.order[0] == PresentSlot::Interp1
              && o3i.order[1] == PresentSlot::Interp2
              && o3i.order[2] == PresentSlot::Real);

        const auto o3e = buildPresentOrder(true, true, true);
        CHECK(o3e.count == 3
              && o3e.order[0] == PresentSlot::Real
              && o3e.order[1] == PresentSlot::Interp1
              && o3e.order[2] == PresentSlot::Interp2);
    }

    // 5. evaluateDowngrade
    {
        const int streamFps = 40; // 120 Hz / 3
        const double downTh = downgradeThresholdMs(streamFps);
        const double upTh = upgradeThresholdMs(streamFps);
        CHECK_NEAR(outputFrameBudgetMs(streamFps, 3), 1000.0 / 120.0, 1e-6);
        CHECK(upTh < downTh);

        int above = 0, below = 0;
        // 連 29 幀超標 -> Keep；中間回落一次歸零
        for (int i = 0; i < 29; ++i) {
            CHECK(evaluateDowngrade(downTh + 0.5, streamFps, false, false, 10, above, below) == DowngradeAction::Keep);
        }
        CHECK(above == 29);
        CHECK(evaluateDowngrade(downTh, streamFps, false, false, 10, above, below) == DowngradeAction::Keep);
        CHECK(above == 0);

        // 連 30 幀超標 -> DowngradeToDual
        DowngradeAction last = DowngradeAction::Keep;
        for (int i = 0; i < 30; ++i) {
            last = evaluateDowngrade(downTh + 0.5, streamFps, false, false, 10, above, below);
            if (i < 29) CHECK(last == DowngradeAction::Keep);
        }
        CHECK(last == DowngradeAction::DowngradeToDual);
        CHECK(above == 0 && below == 0);

        // cooldown 期間即使低於 upTh 也不升回
        for (int i = 0; i < 15; ++i) {
            CHECK(evaluateDowngrade(upTh - 0.1, streamFps, true, true, 10, above, below) == DowngradeAction::Keep);
        }
        CHECK(below == 0);

        // 介於 upTh 與 downTh 之間不升回
        for (int i = 0; i < 15; ++i) {
            CHECK(evaluateDowngrade((upTh + downTh) * 0.5, streamFps, true, false, 10, above, below) == DowngradeAction::Keep);
        }
        CHECK(below == 0);

        // 連 10 幀低於 upTh（且無偶發超標）-> UpgradeToTriple
        for (int i = 0; i < 5; ++i) {
            CHECK(evaluateDowngrade(upTh - 0.1, streamFps, true, false, 10, above, below) == DowngradeAction::Keep);
        }
        CHECK(below == 5);
        CHECK(evaluateDowngrade(upTh, streamFps, true, false, 10, above, below) == DowngradeAction::Keep);
        CHECK(below == 0);
        for (int i = 0; i < 10; ++i) {
            last = evaluateDowngrade(upTh - 0.1, streamFps, true, false, 10, above, below);
            if (i < 9) CHECK(last == DowngradeAction::Keep);
        }
        CHECK(last == DowngradeAction::UpgradeToTriple);
        CHECK(above == 0 && below == 0);
    }

    // 門檻的分母是主機每張的間隔（40 fps＝25 ms）：小米平板補兩張約 9.2 ms，不該降級
    {
        const double down = downgradeThresholdMs(40), up = upgradeThresholdMs(40);
        CHECK_NEAR(down, 18.75, 1e-6);
        CHECK_NEAR(up, 7.0, 1e-6);
        CHECK(2 * 4.6 < down);
        CHECK(2 * up < down);
        CHECK(4.7 < up);                  // 平板補一張的時間要升得回去
        CHECK(autoOffBudgetFrac(true) > kSrvDowngradeBudgetFrac);
        CHECK(autoOffBudgetFrac(false) < autoOffBudgetFrac(true));
    }

    // 6. HostRatioTracker：降成兩倍請主機送 1/2、升回送 1/3，升回有上限
    {
        HostRatioTracker t;
        t.begin(120, 40, true);
        CHECK(t.triple);
        CHECK(t.change(3) == 0);          // 開場就是 1/3，不送
        CHECK(t.change(2) == 60);
        CHECK(t.change(2) == 0);          // 重複要求不送
        CHECK(t.mayReturnToTriple());
        for (int i = 0; i < kMaxTripleReturns; ++i) {
            CHECK(t.mayReturnToTriple());
            CHECK(t.change(3) == 40);
            CHECK(t.change(2) == 60);
        }
        CHECK(!t.mayReturnToTriple());    // 用完就留在兩倍（輸出仍是 120）
        t.gpuLimited = true;
        t.begin(120, 40, true);           // 新的一場重新起算
        CHECK(!t.gpuLimited && t.returns == 0 && t.hostFps == 40);
        t.begin(120, 60, true);           // 兩倍起算的場次沒有 1/3
        CHECK(!t.triple && t.change(3) == 0 && t.change(2) == 0 && t.hostFps == 60);
        t.begin(120, 40, false);          // 沒開補幀（40 是使用者自己設的幀率）
        CHECK(!t.triple && t.change(2) == 0);
        t.begin(60, 20, true);            // 1/3 低於下限，不會是三倍場次
        CHECK(!t.triple);
        t.begin(0, 0, true);
        CHECK(!t.triple && t.change(2) == 0);
    }

    // 7. HostRatioTracker：停補（ratio 1）改要完整幀率，兩倍起算的場次也要（§FRUC-SESSION）
    {
        HostRatioTracker t;
        t.begin(120, 60, true);
        CHECK(t.active && !t.triple);
        CHECK(t.change(1) == 120);
        CHECK(t.change(1) == 0);          // 重複要求不送
        CHECK(t.change(3) == 60);         // 要 1/3 也只給 1/2
        CHECK(t.change(2) == 0 && t.hostFps == 60 && t.returns == 0);
        t.begin(50, 25, true);            // 螢幕跟不上而維持 1/2 的低幀率場次
        CHECK(t.active && t.change(1) == 50 && t.change(2) == 25);

        t.begin(120, 40, true);           // 三倍場次：停補再恢復不消耗升回的次數
        for (int i = 0; i < kMaxTripleReturns + 2; ++i) {
            CHECK(t.change(1) == 120);
            CHECK(t.change(3) == 40);
        }
        CHECK(t.returns == 0 && t.mayReturnToTriple());
        CHECK(t.change(2) == 60 && t.change(3) == 40 && t.returns == 1);
        CHECK(t.change(1) == 120 && t.change(2) == 60 && t.change(3) == 40 && t.returns == 2);

        t.begin(30, 30, true);            // 主機開場就送完整幀率（DualFloorFullRate）
        CHECK(!t.active && t.change(1) == 0 && t.change(2) == 0 && t.hostFps == 30);
        t.begin(120, 60, false);          // 沒開補幀
        CHECK(!t.active && t.change(1) == 0 && t.hostFps == 60);
        t.begin(120, 0, true);
        CHECK(!t.active && t.change(1) == 0);
    }

    // 8. launchRatio
    {
        // /launch 帶的倍率要和實際要的幀率一致（除不盡的也是）
        for (int ui : { 30, 45, 60, 61, 75, 89, 90, 100, 119, 120, 144, 165, 240 }) {
            for (bool triple : { false, true }) {
                const auto p = planSessionFps(ui, 120, triple);
                CHECK(launchRatio(ui, p.serverFps) == (p.tripleActive ? 3 : 2));
            }
        }
        CHECK(launchRatio(120, 120) == 2 && launchRatio(120, 0) == 2);
    }

    // 9. §FLAT-SYNTH planHeadsetFps：頭盔平面補幀（面板更新率的一半，至少 45 fps，偶數面板）
    {
        const auto p144 = planHeadsetFps(144, 0, 0);
        CHECK(p144.interpolate && p144.hostFps == 72 && p144.fullFps == 144);
        const auto p120 = planHeadsetFps(120, 0, 0);
        CHECK(p120.interpolate && p120.hostFps == 60 && p120.fullFps == 120);
        const auto p90 = planHeadsetFps(90, 0, 0);
        CHECK(p90.interpolate && p90.hostFps == 45 && p90.fullFps == 90);

        // 低於 90 Hz 或奇數面板：收完整幀率（72 Hz 的一半 36 太低）
        const auto p80 = planHeadsetFps(80, 0, 0);
        CHECK(!p80.interpolate && p80.hostFps == 80 && p80.fullFps == 80);
        const auto p72 = planHeadsetFps(72, 0, 0);
        CHECK(!p72.interpolate && p72.hostFps == 72 && p72.fullFps == 72);
        const auto p60 = planHeadsetFps(60, 0, 0);
        CHECK(!p60.interpolate && p60.hostFps == 60 && p60.fullFps == 60);
        const auto p143 = planHeadsetFps(143, 0, 0);
        CHECK(!p143.interpolate && p143.hostFps == 143 && p143.fullFps == 143);

        // 量到的小數先四捨五入
        const auto p1439 = planHeadsetFps(143.9, 0, 0);
        CHECK(p1439.interpolate && p1439.hostFps == 72 && p1439.fullFps == 144);
        const auto p899 = planHeadsetFps(89.9, 0, 0);
        CHECK(p899.interpolate && p899.hostFps == 45 && p899.fullFps == 90);

        // 量不到：兩個都 0，呼叫端維持原值
        const auto p0 = planHeadsetFps(0, 0, 0);
        CHECK(!p0.interpolate && p0.hostFps == 0 && p0.fullFps == 0);
        const auto pNeg = planHeadsetFps(-1.0, 72, 120);
        CHECK(!pNeg.interpolate && pNeg.hostFps == 0 && pNeg.fullFps == 0);

        // 主機可切換的最高更新率
        const auto pHost60 = planHeadsetFps(144, 60, 0);
        CHECK(!pHost60.interpolate && pHost60.hostFps == 60 && pHost60.fullFps == 60);
        const auto pHost72 = planHeadsetFps(144, 72, 0);
        CHECK(pHost72.interpolate && pHost72.hostFps == 72 && pHost72.fullFps == 144);
        const auto pHost72At120 = planHeadsetFps(120, 72, 0);
        CHECK(pHost72At120.interpolate && pHost72At120.hostFps == 60 && pHost72At120.fullFps == 120);  // 72 >= 60

        // 手動幀率：低於一半就不補（照 userFps 收完整幀率），等於或高於一半就照面板
        const auto pUser60 = planHeadsetFps(144, 0, 60);
        CHECK(!pUser60.interpolate && pUser60.hostFps == 60 && pUser60.fullFps == 60);
        const auto pUser72 = planHeadsetFps(144, 0, 72);
        CHECK(pUser72.interpolate && pUser72.hostFps == 72 && pUser72.fullFps == 144);
        const auto pUser120 = planHeadsetFps(144, 0, 120);
        CHECK(pUser120.interpolate && pUser120.hostFps == 72 && pUser120.fullFps == 144);
        const auto pUser60At120 = planHeadsetFps(120, 0, 60);
        CHECK(pUser60At120.interpolate && pUser60At120.hostFps == 60 && pUser60At120.fullFps == 120);  // 60 >= 60
        const auto pUser60At72 = planHeadsetFps(72, 0, 60);
        CHECK(!pUser60At72.interpolate && pUser60At72.hostFps == 60 && pUser60At72.fullFps == 60);
        const auto pUser120At72 = planHeadsetFps(72, 0, 120);
        CHECK(!pUser120At72.interpolate && pUser120At72.hostFps == 120 && pUser120At72.fullFps == 120);
    }

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
