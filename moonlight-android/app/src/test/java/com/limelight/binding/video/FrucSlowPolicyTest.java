// §FRUC-SLOW：純邏輯，跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucSlowPolicyTest {
    private static final int HOST_30 = 30;

    /** 餵一秒樣本，回傳 policy 是否在這一步要求停用。 */
    private static boolean second(FrucSlowPolicy p, long startMs, int real, int host, long gpuWaitMs) {
        return p.sample(startMs, startMs + 1000L, real, host, gpuWaitMs);
    }

    /** 正常的一秒（暖機期間或恢復期）：主機 30、真實 30、等待很低。 */
    private static void goodSecond(FrucSlowPolicy p, long startMs) {
        Assert.assertFalse(second(p, startMs, HOST_30, HOST_30, 5));
    }

    /** 從 0 開始模擬到停用，回傳停用的時間（毫秒）；沒停回 -1。 */
    private static long runMeasured(int realFrames, int hostFrames, long gpuWaitMs, int seconds) {
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < seconds; s++) {
            if (second(p, s * 1000L, realFrames, hostFrames, gpuWaitMs)) {
                return (s + 1) * 1000L;
            }
        }
        return -1;
    }

    @Test
    public void measured1080pBoxStopsAfterWarmupAndThreeBadSeconds() {
        // 電視盒 1080p 實測：主機送 30 張，真實畫面只剩 22 張／秒，10 秒等空貼圖 8698 ms（每秒約 870 ms）
        final long stoppedAt = runMeasured(22, HOST_30, 870, 20);
        Assert.assertEquals(FrucSlowPolicy.WARMUP_MS + FrucSlowPolicy.BAD_SECONDS * 1000L, stoppedAt);
    }

    @Test
    public void measured4KBoxStopsAfterWarmupAndThreeBadSeconds() {
        // 電視盒 4K 實測：主機送 30 張，真實畫面只剩 12 張／秒，10 秒等空貼圖 9046 ms（每秒約 905 ms）
        final long stoppedAt = runMeasured(12, HOST_30, 905, 20);
        Assert.assertEquals(FrucSlowPolicy.WARMUP_MS + FrucSlowPolicy.BAD_SECONDS * 1000L, stoppedAt);
    }

    @Test
    public void normalPhoneDoesNotStop() {
        // 正常手機：真實畫面 60 張、主機也送 60 張，等 GPU 的時間很低
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 120; s++) {
            Assert.assertFalse(second(p, s * 1000L, 60, 60, 5));
        }
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(0, p.badSeconds());
    }

    @Test
    public void packetLossDoesNotStop() {
        // 線路掉包：主機送 30 張只收到 22 張，畫面少但 GPU 沒有被補幀卡住
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 60; s++) {
            Assert.assertFalse(second(p, s * 1000L, 22, HOST_30, 10));
        }
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(0, p.badSeconds());
    }

    @Test
    public void slowDecoderDoesNotStop() {
        // 解碼器慢：解出來的張數少，但補幀本身有餘裕，等 GPU 的時間很低
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 60; s++) {
            Assert.assertFalse(second(p, s * 1000L, 12, HOST_30, 10));
        }
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(0, p.badSeconds());
    }

    @Test
    public void hostSendingOnlyTenFramesDoesNotStop() {
        // 主機只送 10 張：不是補幀跟不上
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 60; s++) {
            Assert.assertFalse(second(p, s * 1000L, 10, 10, 5));
        }
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(0, p.badSeconds());
    }

    @Test
    public void veryLowHostRateIsNeverJudged() {
        // 主機只送 10 張時，即使畫面比例低、等待時間看起來高，也不該拿來判斷
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 60; s++) {
            Assert.assertFalse(second(p, s * 1000L, 6, 10, 400));
        }
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(0, p.badSeconds());
    }

    @Test
    public void warmupIsNotCounted() {
        // 暖機前幾秒都慢，但暖機結束前不應該累積壞秒數或停用
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        for (int s = 0; s < 5; s++) {
            Assert.assertFalse(second(p, s * 1000L, 22, HOST_30, 870));
            Assert.assertEquals(0, p.badSeconds());
        }
        for (int s = 5; s < 30; s++) {
            goodSecond(p, s * 1000L);
        }
        Assert.assertFalse(p.isTriggered());
    }

    @Test
    public void onlyOneOrTwoSlowSecondsDoNotStop() {
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        long t = 0;
        for (int s = 0; s < 5; s++, t += 1000L) {
            goodSecond(p, t);
        }
        // 連續慢兩秒就恢復，重複十次：每次壞秒數都要歸零，不會累積成停用
        for (int round = 0; round < 10; round++) {
            Assert.assertFalse(second(p, t, 22, HOST_30, 870));
            t += 1000L;
            Assert.assertFalse(second(p, t, 22, HOST_30, 870));
            t += 1000L;
            Assert.assertEquals(2, p.badSeconds());
            goodSecond(p, t);
            t += 1000L;
            Assert.assertEquals(0, p.badSeconds());
        }
        Assert.assertFalse(p.isTriggered());
    }

    @Test
    public void transitionPauseResetsTheStreak() {
        final FrucSlowPolicy p = new FrucSlowPolicy();
        p.begin(0);
        long t = 0;
        for (int s = 0; s < 5; s++, t += 1000L) {
            goodSecond(p, t);
        }
        Assert.assertFalse(second(p, t, 22, HOST_30, 870));
        t += 1000L;
        Assert.assertFalse(second(p, t, 22, HOST_30, 870));
        t += 1000L;
        Assert.assertEquals(2, p.badSeconds());
        // 過場停頓：下一步樣本橫跨三秒沒有畫面，不可以把前面的壞秒數接下去
        Assert.assertFalse(p.sample(t, t + 3000L, 0, 0, 0));
        t += 3000L;
        Assert.assertEquals(0, p.badSeconds());
        Assert.assertFalse(second(p, t, 22, HOST_30, 870));
        t += 1000L;
        Assert.assertFalse(second(p, t, 22, HOST_30, 870));
        Assert.assertFalse(p.isTriggered());
        Assert.assertEquals(2, p.badSeconds());
    }
}
