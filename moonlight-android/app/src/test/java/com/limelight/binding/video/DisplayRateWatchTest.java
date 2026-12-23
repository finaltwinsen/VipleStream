// §DISP-RATE-WATCH：純邏輯，javac＋JUnit 4 直接跑（不需要 Android）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class DisplayRateWatchTest {
    @Test
    public void interpolationOn120HzDisplayDropsHostTo60() {
        // 平板實況：開場 72×2＝144，螢幕一直是 120
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        Assert.assertEquals(0, w.onSample(120.00001f));   // 第一次不動
        Assert.assertEquals(60, w.onSample(120.00001f));  // 連續第二次才改
        Assert.assertEquals(120, w.outputFps());
        Assert.assertEquals(0, w.onSample(120f));         // 已經跟得上，不再動
    }

    @Test
    public void directStreamFollowsDisplay() {
        DisplayRateWatch w = new DisplayRateWatch(144, false);
        w.onSample(120f);
        Assert.assertEquals(120, w.onSample(120f));
    }

    @Test
    public void singleDipDoesNothing() {
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        Assert.assertEquals(0, w.onSample(60f));
        Assert.assertEquals(0, w.onSample(144f));
        Assert.assertEquals(0, w.onSample(60f));
        Assert.assertEquals(72, w.hostFps());
    }

    @Test
    public void smallGapIsIgnored() {
        // 141 Hz 對 144 輸出：差不到 10%，不改
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        w.onSample(141f);
        Assert.assertEquals(0, w.onSample(141f));
    }

    @Test
    public void recoversWhenDisplayComesBack() {
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        w.onSample(120f);
        Assert.assertEquals(60, w.onSample(120f));
        Assert.assertEquals(0, w.onSample(144f));
        Assert.assertEquals(72, w.onSample(144f));
        Assert.assertEquals(144, w.outputFps());
    }

    @Test
    public void doesNotGoBelowFloor() {
        // 螢幕被壓到 48 Hz：補幀要主機 24，低於下限 → 不動
        DisplayRateWatch w = new DisplayRateWatch(60, true);
        w.onSample(48f);
        Assert.assertEquals(0, w.onSample(48f));
        Assert.assertEquals(60, w.hostFps());
    }

    @Test
    public void changeCountIsCapped() {
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        int changes = 0;
        for (int i = 0; i < 40; i++) {
            float hz = (i / 2) % 2 == 0 ? 120f : 144f;
            if (w.onSample(hz) != 0) {
                changes++;
            }
        }
        Assert.assertEquals(DisplayRateWatch.MAX_CHANGES, changes);
    }

    @Test
    public void unknownInputsDoNothing() {
        Assert.assertEquals(0, new DisplayRateWatch(0, true).onSample(60f));
        DisplayRateWatch w = new DisplayRateWatch(72, true);
        Assert.assertEquals(0, w.onSample(0f));
        Assert.assertEquals(0, w.onSample(Float.NaN));
    }

    @Test
    public void ratioChangeKeepsOutputAndRecoverTarget() {
        // §FRUC-3X-HOSTFPS：40x3 降成 60x2，輸出仍是 120，不會被當成螢幕跟不上
        DisplayRateWatch w = new DisplayRateWatch(40, 3);
        w.onRatioChanged(2, 60);
        Assert.assertEquals(120, w.outputFps());
        for (int i = 0; i < 5; i++) {
            Assert.assertEquals(0, w.onSample(120f));
        }
        Assert.assertEquals(0, w.onSample(90f));
        Assert.assertEquals(45, w.onSample(90f));
        // 壓低期間升回三倍：30x3＝90，螢幕恢復後回到 40
        w.onRatioChanged(3, 30);
        Assert.assertEquals(90, w.outputFps());
        Assert.assertEquals(0, w.onSample(120f));
        Assert.assertEquals(40, w.onSample(120f));
    }

    @Test
    public void stoppingInterpolationKeepsWatchingTheFullRate() {
        // 144 的目標被螢幕壓在 120：主機 72 → 60；停補後收 120 全幀，螢幕再變慢或恢復都要跟
        DisplayRateWatch w = new DisplayRateWatch(72, 2);
        Assert.assertEquals(0, w.onSample(120f));
        Assert.assertEquals(60, w.onSample(120f));
        w.onRatioChanged(1, 120);
        Assert.assertEquals(120, w.outputFps());
        for (int i = 0; i < 5; i++) {
            Assert.assertEquals(0, w.onSample(120f));
        }
        Assert.assertEquals(0, w.onSample(90f));
        Assert.assertEquals(90, w.onSample(90f));
        Assert.assertEquals(0, w.onSample(144f));
        Assert.assertEquals(144, w.onSample(144f));
    }

    @Test
    public void tripleRatioUsesThreeTimesHostFps() {
        // §FRUC-SRV-3X：主機送 1/3（40 fps）→ 輸出 120 fps；螢幕被壓在 90 Hz 時主機改要 90/3=30。
        DisplayRateWatch w = new DisplayRateWatch(40, 3);
        Assert.assertEquals(120, w.outputFps());
        Assert.assertEquals(0, w.onSample(90f));
        Assert.assertEquals(30, w.onSample(90f));
        Assert.assertEquals(90, w.outputFps());
        Assert.assertEquals(0, w.onSample(120f));
        Assert.assertEquals(40, w.onSample(120f));
    }
}
