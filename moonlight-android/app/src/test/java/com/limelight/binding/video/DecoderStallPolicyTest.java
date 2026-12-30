// §DEC-STALL：純邏輯，用 javac＋JUnit 4 直接跑。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class DecoderStallPolicyTest {
    private static final long FRAME = 16;

    /** 從 from 起每 16 ms 送一張、都沒有輸出，回傳要求重啟的時間；到 until 都沒有就回 -1。 */
    private static long feedSilent(DecoderStallPolicy p, long from, long until) {
        for (long t = from; t < until; t += FRAME) {
            p.onQueued(t);
            if (p.shouldRecover(t) > 0) {
                return t;
            }
        }
        return -1;
    }

    private static void running(DecoderStallPolicy p) {
        p.onQueued(0);
        Assert.assertEquals(-1, p.onOutput(10));
    }

    @Test
    public void normalStreamNeverRecovers() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        for (long t = 0; t < 60_000; t += FRAME) {
            p.onQueued(t);
            Assert.assertEquals(0, p.shouldRecover(t));
            Assert.assertEquals(-1, p.onOutput(t + 15));
        }
    }

    @Test
    public void silentDecoderIsRestartedAndReportsHowLong() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        running(p);
        final long at = feedSilent(p, 1000, 10_000);
        Assert.assertTrue(at >= 1000 + DecoderStallPolicy.STALL_MS && at < 1000 + DecoderStallPolicy.STALL_MS + 2 * FRAME);
        p.onRecovered();
        p.onQueued(2600);
        Assert.assertEquals(1700, p.onOutput(2700));
        Assert.assertEquals(-1, p.onOutput(2716));
    }

    @Test
    public void hostPauseIsNotAStall() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        running(p);
        Assert.assertEquals(0, p.shouldRecover(30_000));  // 主機很久沒送
        p.onQueued(30_000);                                // 久停之後的第一張
        Assert.assertEquals(0, p.shouldRecover(30_001));
        p.onQueued(30_016);
        Assert.assertEquals(0, p.shouldRecover(40_000));  // 只送兩張就又停
    }

    @Test
    public void fullInputQueueIsAStall() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        running(p);
        for (int i = 0; i < 4; i++) {
            p.onQueued(1000 + i * FRAME);  // 之後拿不到輸入緩衝區，不會再有 onQueued
        }
        Assert.assertEquals(0, p.shouldRecover(2000));
        Assert.assertEquals(1, p.shouldRecover(2500));
    }

    @Test
    public void startupGetsMoreTime() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        Assert.assertTrue(feedSilent(p, 0, 20_000) >= DecoderStallPolicy.STARTUP_MS);
    }

    @Test
    public void hopelessDecoderBacksOff() {
        final DecoderStallPolicy p = new DecoderStallPolicy();
        running(p);
        long t = 1000;
        for (int i = 0; i < DecoderStallPolicy.QUICK_TRIES; i++) {
            t = feedSilent(p, t, t + 10_000);
            Assert.assertTrue(t > 0);
            p.onRecovered();
        }
        final long next = feedSilent(p, t, t + 60_000);
        Assert.assertTrue(next - t >= DecoderStallPolicy.BACKOFF_MS);
        p.onRecovered();
        p.onOutput(next + 100);  // 恢復之後次數歸零
        Assert.assertTrue(feedSilent(p, next + 200, next + 5000) > 0);
    }
}
