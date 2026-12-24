// §FRUC-SRV-3X：跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑（不碰 Android API）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucSrvTripleTest {
    private static final float EPS = 1e-6f;

    @Test
    public void activeRatioForUiFpsMatchesDesktopRules() {
        Assert.assertEquals(2, FrucSrvTriple.activeRatioForUiFps(120, false));
        Assert.assertEquals(2, FrucSrvTriple.activeRatioForUiFps(89, true));
        Assert.assertEquals(3, FrucSrvTriple.activeRatioForUiFps(90, true));
        Assert.assertEquals(3, FrucSrvTriple.activeRatioForUiFps(120, true));
        Assert.assertEquals(2, FrucSrvTriple.activeRatioForUiFps(60, true));
        Assert.assertEquals(3, FrucSrvTriple.activeRatioForUiFps(0, true));
    }

    @Test
    public void hostRatioForRebuiltRenderer() {
        Assert.assertEquals(3, FrucSrvTriple.hostRatioFor(120, 40));
        Assert.assertEquals(2, FrucSrvTriple.hostRatioFor(120, 60));
        Assert.assertEquals(3, FrucSrvTriple.hostRatioFor(144, 48));
        Assert.assertEquals(2, FrucSrvTriple.hostRatioFor(144, 72));
        // 螢幕更新率被壓過：144 的目標、主機 40（三倍）或 60（兩倍）
        Assert.assertEquals(3, FrucSrvTriple.hostRatioFor(144, 40));
        Assert.assertEquals(2, FrucSrvTriple.hostRatioFor(144, 60));
        // 停補之後主機送全幀（螢幕更新率被壓過時是 120）
        Assert.assertEquals(1, FrucSrvTriple.hostRatioFor(120, 120));
        Assert.assertEquals(1, FrucSrvTriple.hostRatioFor(144, 120));
        Assert.assertEquals(1, FrucSrvTriple.hostRatioFor(60, 60));
        Assert.assertEquals(2, FrucSrvTriple.hostRatioFor(60, 30));
        Assert.assertEquals(3, FrucSrvTriple.hostRatioFor(0, 40));
        Assert.assertEquals(3, FrucSrvTriple.hostRatioFor(120, 0));
    }

    @Test
    public void serverFpsForRatio() {
        Assert.assertEquals(60, FrucSrvTriple.serverFpsForRatio(120, 2));
        Assert.assertEquals(40, FrucSrvTriple.serverFpsForRatio(120, 3));
        Assert.assertEquals(120, FrucSrvTriple.serverFpsForRatio(120, 1));
        Assert.assertEquals(360, FrucSrvTriple.serverFpsForRatio(480, 1));
        Assert.assertEquals(0, FrucSrvTriple.serverFpsForRatio(0, 1));
        Assert.assertEquals(0, FrucSrvTriple.serverFpsForRatio(0, 2));
        Assert.assertEquals(0, FrucSrvTriple.serverFpsForRatio(-1, 3));
    }

    @Test
    public void buildWarpPlanInterpolated() {
        // 2x 內插：t=0.5、mode=Interp
        FrucSrvTriple.WarpPlan p2 = FrucSrvTriple.buildWarpPlan(false, false, false, 0);
        Assert.assertEquals(1, p2.count);
        Assert.assertEquals(0.5f, p2.pass[0].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_INTERP, p2.pass[0].mode);

        // 3x 內插：t=1/3、2/3
        FrucSrvTriple.WarpPlan p3 = FrucSrvTriple.buildWarpPlan(true, false, false, 0);
        Assert.assertEquals(2, p3.count);
        Assert.assertEquals(1.0f / 3.0f, p3.pass[0].t, EPS);
        Assert.assertEquals(2.0f / 3.0f, p3.pass[1].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_INTERP, p3.pass[0].mode);
        Assert.assertEquals(FrucSrvTriple.MODE_INTERP, p3.pass[1].mode);
    }

    @Test
    public void buildWarpPlanExtrapolatedAndFirstFrame() {
        // 2x / 3x 外推
        FrucSrvTriple.WarpPlan p2 = FrucSrvTriple.buildWarpPlan(false, true, false, 0);
        Assert.assertEquals(1, p2.count);
        Assert.assertEquals(0.5f, p2.pass[0].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, p2.pass[0].mode);

        FrucSrvTriple.WarpPlan p3 = FrucSrvTriple.buildWarpPlan(true, true, false, 0);
        Assert.assertEquals(2, p3.count);
        Assert.assertEquals(1.0f / 3.0f, p3.pass[0].t, EPS);
        Assert.assertEquals(2.0f / 3.0f, p3.pass[1].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, p3.pass[0].mode);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, p3.pass[1].mode);

        // 首幀內插：直接拷貝當前幀（t=0、mode=Extrap）
        FrucSrvTriple.WarpPlan f2 = FrucSrvTriple.buildWarpPlan(false, false, true, 0);
        Assert.assertEquals(1, f2.count);
        Assert.assertEquals(0.0f, f2.pass[0].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, f2.pass[0].mode);

        FrucSrvTriple.WarpPlan f3 = FrucSrvTriple.buildWarpPlan(true, false, true, 0);
        Assert.assertEquals(2, f3.count);
        Assert.assertEquals(0.0f, f3.pass[0].t, EPS);
        Assert.assertEquals(0.0f, f3.pass[1].t, EPS);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, f3.pass[0].mode);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, f3.pass[1].mode);

        // 首幀外推維持正常外推位置
        FrucSrvTriple.WarpPlan fe = FrucSrvTriple.buildWarpPlan(true, true, true, 0);
        Assert.assertEquals(2, fe.count);
        Assert.assertEquals(FrucSrvTriple.MODE_EXTRAP, fe.pass[0].mode);
        Assert.assertEquals(1.0f / 3.0f, fe.pass[0].t, EPS);
        Assert.assertEquals(2.0f / 3.0f, fe.pass[1].t, EPS);
    }

    @Test
    public void buildWarpPlanRepeatsBothPassesForLowConfidence() {
        // 內插兩張都重複前幀
        FrucSrvTriple.WarpPlan pi = FrucSrvTriple.buildWarpPlan(
                true, false, false, FrucSrvTriple.repeatMode(false));
        Assert.assertEquals(2, pi.count);
        Assert.assertEquals(FrucSrvTriple.MODE_REPEAT_PREVIOUS, pi.pass[0].mode);
        Assert.assertEquals(FrucSrvTriple.MODE_REPEAT_PREVIOUS, pi.pass[1].mode);

        // 外推兩張都重複現幀
        FrucSrvTriple.WarpPlan pe = FrucSrvTriple.buildWarpPlan(
                true, true, false, FrucSrvTriple.repeatMode(true));
        Assert.assertEquals(2, pe.count);
        Assert.assertEquals(FrucSrvTriple.MODE_REPEAT_CURRENT, pe.pass[0].mode);
        Assert.assertEquals(FrucSrvTriple.MODE_REPEAT_CURRENT, pe.pass[1].mode);

        // 降級成 2x：只補一張 t=0.5
        FrucSrvTriple.WarpPlan d = FrucSrvTriple.buildWarpPlan(false, false, false, 0);
        Assert.assertEquals(1, d.count);
        Assert.assertEquals(0.5f, d.pass[0].t, EPS);
    }

    @Test
    public void buildPresentOrder() {
        FrucSrvTriple.PresentOrder one = FrucSrvTriple.buildPresentOrder(false, false, false);
        Assert.assertEquals(1, one.count);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Real, one.order[0]);

        // 2x 內插：補幀 → 真幀
        FrucSrvTriple.PresentOrder i2 = FrucSrvTriple.buildPresentOrder(true, false, false);
        Assert.assertEquals(2, i2.count);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp1, i2.order[0]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Real, i2.order[1]);

        // 2x 外推：真幀 → 補幀
        FrucSrvTriple.PresentOrder e2 = FrucSrvTriple.buildPresentOrder(true, false, true);
        Assert.assertEquals(2, e2.count);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Real, e2.order[0]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp1, e2.order[1]);

        // 3x 內插：補1 → 補2 → 真
        FrucSrvTriple.PresentOrder i3 = FrucSrvTriple.buildPresentOrder(true, true, false);
        Assert.assertEquals(3, i3.count);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp1, i3.order[0]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp2, i3.order[1]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Real, i3.order[2]);

        // 3x 外推：真 → 補1 → 補2
        FrucSrvTriple.PresentOrder e3 = FrucSrvTriple.buildPresentOrder(true, true, true);
        Assert.assertEquals(3, e3.count);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Real, e3.order[0]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp1, e3.order[1]);
        Assert.assertEquals(FrucSrvTriple.PresentSlot.Interp2, e3.order[2]);
    }

    @Test
    public void thresholdsUseTheHostFrameInterval() {
        // 小米平板（2026-12-22）：主機 40、補一張 3～4.6 ms。兩張約 9.2 ms，主機每張間隔 25 ms，不該降級
        final double down = FrucSrvTriple.downgradeThresholdMs(40);
        final double up = FrucSrvTriple.upgradeThresholdMs(40);
        Assert.assertEquals(25.0, down, 1e-6);
        Assert.assertEquals(11.25, up, 1e-6);
        Assert.assertTrue(4.7 < up);  // 平板補一張的時間要升得回去
        Assert.assertTrue(2 * 4.6 < down);
        // 升回之後兩張的時間要留在降級門檻之下，否則會來回切
        Assert.assertTrue(2 * up < down);
        // 整個停用的門檻比降級寬
        Assert.assertTrue(FrucSrvTriple.autoOffBudgetFrac(true) > FrucSrvTriple.kSrvDowngradeBudgetFrac);
        Assert.assertTrue(FrucSrvTriple.autoOffBudgetFrac(false) < FrucSrvTriple.autoOffBudgetFrac(true));
    }

    @Test
    public void downgradeThresholdsAndHysteresis() {
        final int streamFps = 40; // 120 Hz / 3
        final double downTh = FrucSrvTriple.downgradeThresholdMs(streamFps);
        final double upTh = FrucSrvTriple.upgradeThresholdMs(streamFps);
        Assert.assertEquals(1000.0 / 120.0, FrucSrvTriple.outputFrameBudgetMs(streamFps, 3), 1e-6);
        Assert.assertTrue(upTh < downTh);

        FrucSrvTriple.DowngradeState st = new FrucSrvTriple.DowngradeState();

        // 連 29 幀超標 -> Keep；中間回落一次歸零
        for (int i = 0; i < 29; i++) {
            Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                    FrucSrvTriple.evaluateDowngrade(downTh + 0.5, streamFps, false, false, 10, st));
        }
        Assert.assertEquals(29, st.aboveCount);
        Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                FrucSrvTriple.evaluateDowngrade(downTh, streamFps, false, false, 10, st));
        Assert.assertEquals(0, st.aboveCount);

        // 連 30 幀超標 -> DowngradeToDual
        FrucSrvTriple.DowngradeAction last = FrucSrvTriple.DowngradeAction.Keep;
        for (int i = 0; i < 30; i++) {
            last = FrucSrvTriple.evaluateDowngrade(downTh + 0.5, streamFps, false, false, 10, st);
            if (i < 29) {
                Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep, last);
            }
        }
        Assert.assertEquals(FrucSrvTriple.DowngradeAction.DowngradeToDual, last);
        Assert.assertEquals(0, st.aboveCount);
        Assert.assertEquals(0, st.belowCount);

        // cooldown 期間即使低於 upTh 也不升回
        for (int i = 0; i < 15; i++) {
            Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                    FrucSrvTriple.evaluateDowngrade(upTh - 0.1, streamFps, true, true, 10, st));
        }
        Assert.assertEquals(0, st.belowCount);

        // 介於 upTh 與 downTh 之間不升回
        for (int i = 0; i < 15; i++) {
            Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                    FrucSrvTriple.evaluateDowngrade((upTh + downTh) * 0.5, streamFps,
                            true, false, 10, st));
        }
        Assert.assertEquals(0, st.belowCount);

        // 連 10 幀低於 upTh -> UpgradeToTriple
        for (int i = 0; i < 5; i++) {
            Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                    FrucSrvTriple.evaluateDowngrade(upTh - 0.1, streamFps, true, false, 10, st));
        }
        Assert.assertEquals(5, st.belowCount);
        Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep,
                FrucSrvTriple.evaluateDowngrade(upTh, streamFps, true, false, 10, st));
        Assert.assertEquals(0, st.belowCount);
        last = FrucSrvTriple.DowngradeAction.Keep;
        for (int i = 0; i < 10; i++) {
            last = FrucSrvTriple.evaluateDowngrade(upTh - 0.1, streamFps, true, false, 10, st);
            if (i < 9) {
                Assert.assertEquals(FrucSrvTriple.DowngradeAction.Keep, last);
            }
        }
        Assert.assertEquals(FrucSrvTriple.DowngradeAction.UpgradeToTriple, last);
        Assert.assertEquals(0, st.aboveCount);
        Assert.assertEquals(0, st.belowCount);
    }

    /** 重用呼叫端物件時，每一種組合的內容都要跟原本 new 一份相同。 */
    @Test
    public void buildWarpPlanAndPresentOrderFillCallerObjects() {
        final FrucSrvTriple.WarpPlan reuse = new FrucSrvTriple.WarpPlan();
        final FrucSrvTriple.PresentOrder reuseOrder = new FrucSrvTriple.PresentOrder();
        for (boolean triple : new boolean[] {false, true}) {
            for (boolean extrap : new boolean[] {false, true}) {
                for (boolean first : new boolean[] {false, true}) {
                    for (int repeat : new int[] {0, FrucSrvTriple.MODE_REPEAT_PREVIOUS}) {
                        FrucSrvTriple.WarpPlan fresh =
                                FrucSrvTriple.buildWarpPlan(triple, extrap, first, repeat);
                        Assert.assertSame(reuse, FrucSrvTriple.buildWarpPlan(triple, extrap, first, repeat, reuse));
                        Assert.assertEquals(fresh.count, reuse.count);
                        for (int i = 0; i < 2; i++) {
                            Assert.assertEquals(fresh.pass[i].t, reuse.pass[i].t, EPS);
                            Assert.assertEquals(fresh.pass[i].mode, reuse.pass[i].mode);
                        }
                    }
                }
            }
        }
        for (boolean dual : new boolean[] {false, true}) {
            for (boolean triple : new boolean[] {false, true}) {
                for (boolean extrap : new boolean[] {false, true}) {
                    FrucSrvTriple.PresentOrder fresh =
                            FrucSrvTriple.buildPresentOrder(dual, triple, extrap);
                    Assert.assertSame(reuseOrder,
                            FrucSrvTriple.buildPresentOrder(dual, triple, extrap, reuseOrder));
                    Assert.assertEquals(fresh.count, reuseOrder.count);
                    for (int i = 0; i < 3; i++) {
                        Assert.assertEquals(fresh.order[i], reuseOrder.order[i]);
                    }
                }
            }
        }
    }

    /** 升回三倍：主機還在送 60 fps 時照舊節拍，變成 40 fps 之後兩張就換；一直沒變也只等一秒。 */
    @Test
    public void returnSettleWaitsForHostRate() {
        final FrucSrvTriple.ReturnSettle g = new FrucSrvTriple.ReturnSettle();
        long t = 1_000_000_000L;
        Assert.assertEquals(0, g.onArrival(t));
        g.begin(60, 40, t);
        for (int i = 0; i < 6; i++) {
            t += 16_666_667L;
            Assert.assertEquals(60, g.onArrival(t));
        }
        t += 25_000_000L;
        Assert.assertEquals(60, g.onArrival(t));
        t += 25_000_000L;
        Assert.assertEquals(0, g.onArrival(t));

        g.begin(60, 40, t);
        final long end = t + FrucSrvTriple.ReturnSettle.TIMEOUT_NS;
        while (t + 16_666_667L < end) {
            t += 16_666_667L;
            Assert.assertEquals(60, g.onArrival(t));
        }
        Assert.assertEquals(0, g.onArrival(end));
        g.begin(40, 60, t);
        Assert.assertEquals(0, g.onArrival(t));
    }
}
