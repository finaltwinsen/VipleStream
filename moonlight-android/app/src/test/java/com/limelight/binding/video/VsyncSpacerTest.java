package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class VsyncSpacerTest {
    private static final long VSYNC = 8_333_333L;

    /** 逐張送出，回傳螢幕實際亮了幾張：每次更新只亮時間戳已到的最後一張。 */
    private static int shown(long[] ts) {
        int shown = 0;
        long lastSlot = Long.MIN_VALUE;
        for (long t : ts) {
            final long slot = (t + VSYNC - 1) / VSYNC;
            if (slot != lastSlot) {
                shown++;
            }
            lastSlot = slot;
        }
        return shown;
    }

    private static long[] arrivals(int frames, long source, long seed) {
        final java.util.Random r = new java.util.Random(seed);
        final long[] a = new long[frames];
        long last = 0;
        for (int i = 0; i < frames; i++) {
            // 解碼時間抖動約 0～6 ms（Pixel 9 的 p50 8、p95 13 ms）
            last = Math.max(last + 500_000L, 1_000_000_000L + i * source + (long) (Math.pow(r.nextDouble(), 2) * 7_000_000L));
            a[i] = last;
        }
        return a;
    }

    @Test
    public void framesThatArriveTogetherAreAllShown() {
        final long[] now = arrivals(2400, 8_310_000L, 7);
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(120f, 120);
        final long[] ts = new long[now.length];
        long waited = 0;
        for (int i = 0; i < now.length; i++) {
            ts[i] = s.next(now[i]);
            Assert.assertTrue(ts[i] >= now[i] && ts[i] - now[i] <= VSYNC);
            waited += ts[i] - now[i];
        }
        Assert.assertTrue("before " + shown(now), shown(now) < 2400 * 90 / 100);
        Assert.assertTrue("after " + shown(ts), shown(ts) > 2400 * 95 / 100);
        Assert.assertTrue("average wait " + waited / now.length, waited / now.length < 5_000_000L);
    }

    @Test
    public void evenFramesAreNotDelayed() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(120f, 60);
        for (int i = 0; i < 100; i++) {
            final long now = 1_000_000_000L + i * 16_666_667L;
            Assert.assertEquals(now, s.next(now));
        }
    }

    @Test
    public void aBurstCatchesUpInsteadOfQueueing() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(120f, 120);
        for (int i = 0; i < 20; i++) {
            final long now = 1_000_000_000L + i * 1_000_000L;
            Assert.assertTrue(s.next(now) - now <= VSYNC);
        }
    }

    @Test
    public void streamFasterThanThePanelIsLeftAlone() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(60f, 120);
        Assert.assertEquals(1_000L, s.next(1_000L));
        Assert.assertEquals(2_000L, s.next(2_000L));
    }
}
