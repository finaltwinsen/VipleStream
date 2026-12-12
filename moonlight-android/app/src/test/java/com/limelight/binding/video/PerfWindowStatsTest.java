package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

/** §PERF-1212：2D 效能視窗統計的 JVM 單元測試。 */
public class PerfWindowStatsTest {

    @Test
    public void fpsUsesMeasuredSpanInsteadOfNominalTenSeconds() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(1000);
        // 5 秒內送出 100 張：fps 應是 20，不是用名目 10 秒算出的 10。
        for (int i = 1; i <= 100; i++) {
            w.onFramePresented(i, 1000 + i * 50);
        }
        PerfWindowStats.Snapshot s = w.snapshot(6000);
        Assert.assertEquals(5000, s.elapsedMs);
        Assert.assertEquals(20.0, s.fps(), 0.001);
    }

    @Test
    public void duplicateFramesDoNotInflateFps() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(1000);
        // 同一張編號重送一次：144 Hz 的串流不該因此量到 288 fps。
        for (int i = 1; i <= 72; i++) {
            w.onFramePresented(i, 1000 + i * 10);
            w.onFramePresented(i, 1000 + i * 10);
        }
        PerfWindowStats.Snapshot s = w.snapshot(2000);
        Assert.assertEquals(144, s.renderedFrames);
        Assert.assertEquals(72, s.uniqueFrames);
        Assert.assertEquals(72, s.duplicateFrames);
        Assert.assertEquals(100.0, s.fps(), 0.001);
        Assert.assertEquals(200.0, s.renderedFps(), 0.001);
    }

    @Test
    public void unknownFrameNumberIsNeverTreatedAsDuplicate() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(0);
        w.onFramePresented(0, 10);
        w.onFramePresented(0, 20);
        PerfWindowStats.Snapshot s = w.snapshot(100);
        Assert.assertEquals(2, s.uniqueFrames);
        Assert.assertEquals(0, s.duplicateFrames);
    }

    @Test
    public void pacerDropsAreCountedSeparately() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(0);
        w.onFramePresented(1, 10);
        w.onPacerDrop();
        w.onPacerDrop();
        PerfWindowStats.Snapshot s = w.snapshot(100);
        Assert.assertEquals(2, s.pacerDrops);
        Assert.assertEquals(1, s.uniqueFrames);
    }

    @Test
    public void quietTailDoesNotLowerFps() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(1000);
        for (int i = 1; i <= 60; i++) {
            w.onFramePresented(i, 1000 + i * 16);
        }
        // 摘要晚到 3 秒才產生：分母仍是到最後一張影格的時間。
        PerfWindowStats.Snapshot s = w.snapshot(4000);
        Assert.assertEquals(960, s.elapsedMs);
        Assert.assertEquals(62.5, s.fps(), 0.001);
    }

    @Test
    public void snapshotResetsCountersAndStartsNextWindow() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(0);
        w.onFramePresented(1, 10);
        w.snapshot(1000);
        Assert.assertEquals(1000, w.windowStartMs());
        w.onFramePresented(2, 1010);
        PerfWindowStats.Snapshot s = w.snapshot(2000);
        Assert.assertEquals(1, s.uniqueFrames);
        Assert.assertEquals(10, s.elapsedMs);
    }

    @Test
    public void zeroLengthWindowFallsBackToNominalLength() {
        PerfWindowStats w = new PerfWindowStats();
        w.begin(500);
        w.onFramePresented(1, 500);
        PerfWindowStats.Snapshot s = w.snapshot(500);
        Assert.assertEquals(PerfWindowStats.DEFAULT_WINDOW_MS, s.elapsedMs);
    }
}
