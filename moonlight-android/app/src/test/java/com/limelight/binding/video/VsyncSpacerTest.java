package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class VsyncSpacerTest {
    private static final long VSYNC = 8_333_333L;

    /** Pixel 9 實測：系統在亮之前 10 ms 取走影像（latch2present）；API 回報 11.5 ms。 */
    private static final long LATCH = 10_000_000L;
    private static final long DEADLINE = 11_500_000L;

    /**
     * 逐張送出，回傳 {螢幕實際亮了幾張, 送出到亮的總時間}。每次更新在 LATCH 之前取影像：已經送到、而且時間戳不晚於
     * 這次更新的都到期，只亮最後一張。
     */
    private static long[] shown(long[] sent, long[] ts) {
        long shown = 0;
        long delay = 0;
        long lastSlot = Long.MIN_VALUE;
        for (int i = sent.length - 1; i >= 0; i--) {
            final long slot = (Math.max(ts[i], sent[i] + LATCH) + VSYNC - 1) / VSYNC;
            if (slot != lastSlot) {
                shown++;
                delay += slot * VSYNC - sent[i];
            }
            lastSlot = slot;
        }
        return new long[] {shown, delay / shown};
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
        s.setRates(120f, 120, DEADLINE);
        final long[] ts = new long[now.length];
        for (int i = 0; i < now.length; i++) {
            ts[i] = s.next(now[i]);
            Assert.assertTrue(ts[i] - now[i] <= DEADLINE + VSYNC);
        }
        final long[] before = shown(now, now);
        final long[] after = shown(now, ts);
        Assert.assertTrue("before " + before[0], before[0] < 2400 * 90 / 100);
        Assert.assertTrue("after " + after[0], after[0] > 2400 * 95 / 100);
        Assert.assertTrue("delay " + before[1] + " -> " + after[1], after[1] - before[1] < 6_000_000L);
    }

    @Test
    public void evenFramesAreShownAsSoonAsBefore() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(120f, 60, DEADLINE);
        final long[] now = new long[100];
        final long[] ts = new long[100];
        for (int i = 0; i < 100; i++) {
            now[i] = 1_000_000_000L + i * 16_666_667L;
            ts[i] = s.next(now[i]);
            Assert.assertTrue(ts[i] - now[i] <= LATCH);
        }
        Assert.assertEquals(shown(now, now)[1], shown(now, ts)[1]);
    }

    @Test
    public void aBurstCatchesUpInsteadOfQueueing() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(120f, 120, DEADLINE);
        for (int i = 0; i < 20; i++) {
            final long now = 1_000_000_000L + i * 1_000_000L;
            Assert.assertTrue(s.next(now) - now <= DEADLINE + VSYNC);
        }
    }

    @Test
    public void streamFasterThanThePanelIsLeftAlone() {
        final VsyncSpacer s = new VsyncSpacer();
        s.setRates(60f, 120, DEADLINE);
        Assert.assertEquals(1_000L, s.next(1_000L));
        Assert.assertEquals(2_000L, s.next(2_000L));
    }
}
