// §PERF-ANDROID：跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑（不碰 Android API）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class ChoreographerIdlePolicyTest {
    private static final long NS = 1_000_000_000L;

    @Test
    public void stopsAfterOneSecondWithoutPendingFrames() {
        ChoreographerIdlePolicy p = new ChoreographerIdlePolicy();
        final long t0 = 5_000_000_000L;
        Assert.assertFalse(p.shouldStop(false, t0));
        // 還沒滿一秒都要繼續排下一次 vsync
        Assert.assertFalse(p.shouldStop(false, t0 + 500_000_000L));
        Assert.assertFalse(p.shouldStop(false, t0 + NS - 1L));
        Assert.assertTrue(p.shouldStop(false, t0 + NS));
        // 停掉之後即使又有空回呼也不應再排
        Assert.assertTrue(p.shouldStop(false, t0 + 2L * NS));
    }

    @Test
    public void pendingFramesResetIdleWindow() {
        ChoreographerIdlePolicy p = new ChoreographerIdlePolicy();
        final long t0 = 1_000_000_000L;
        Assert.assertFalse(p.shouldStop(false, t0));
        Assert.assertFalse(p.shouldStop(false, t0 + 900_000_000L));
        // 有一張等著送，閒置重新起算
        Assert.assertFalse(p.shouldStop(true, t0 + 950_000_000L));
        Assert.assertFalse(p.shouldStop(false, t0 + 1_000_000_000L));
        Assert.assertFalse(p.shouldStop(false, t0 + 1_900_000_000L));
        Assert.assertTrue(p.shouldStop(false, t0 + 2_000_000_000L));
    }

    @Test
    public void pendingFrameRestartsAfterStop() {
        ChoreographerIdlePolicy p = new ChoreographerIdlePolicy();
        final long t0 = 1_000_000_000L;
        Assert.assertFalse(p.shouldStop(false, t0));
        Assert.assertTrue(p.shouldStop(false, t0 + NS));
        Assert.assertTrue(p.shouldStop(false, t0 + NS + 1L));
        // 新影像進來後要重新開始計時
        Assert.assertFalse(p.shouldStop(true, t0 + 3L * NS));
        Assert.assertFalse(p.shouldStop(false, t0 + 3L * NS));
        Assert.assertTrue(p.shouldStop(false, t0 + 4L * NS));
    }

    @Test
    public void resetStartsIdleWindowOver() {
        ChoreographerIdlePolicy p = new ChoreographerIdlePolicy();
        final long t0 = 1_000_000_000L;
        Assert.assertFalse(p.shouldStop(false, t0));
        Assert.assertTrue(p.shouldStop(false, t0 + NS));
        p.reset();
        Assert.assertFalse(p.shouldStop(false, t0 + 2L * NS));
        Assert.assertTrue(p.shouldStop(false, t0 + 3L * NS));
    }
}
