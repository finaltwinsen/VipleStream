// §D3：跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑（不碰 Android API）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucPresentPacerTest {
    // 120 Hz 輸出（8.333 ms 一格），兩倍補幀：來源間隔 16.666 ms。
    private static final long PERIOD_NS = 8_333_333L;
    private static final long SOURCE_NS = PERIOD_NS * 2L;
    private static final long T0 = 1_000_000_000L;

    private static void runToNextReport(FrucPresentPacer pacer, long periodNs, int ratio,
                                        long gapNs, long startNs, long[] nowOut) {
        long now = startNs;
        while (!pacer.hasReport()) {
            now += gapNs;
            pacer.onFrame(now, periodNs, ratio, false);
        }
        nowOut[0] = now;
    }

    @Test
    public void stableArrivalFollowsCadenceAndReportsStats() {
        FrucPresentPacer pacer = new FrucPresentPacer();
        long[] now = { T0 };
        Assert.assertEquals(T0, pacer.onFrame(T0, PERIOD_NS, 2, true));

        long lastPresent = 0;
        int frames = 1;  // 上面重設節拍的那一張也算
        while (!pacer.hasReport()) {
            now[0] += SOURCE_NS;
            lastPresent = pacer.onFrame(now[0], PERIOD_NS, 2, false);
            frames++;
            Assert.assertEquals(now[0], lastPresent);
        }
        FrucPresentPacer.Report r = pacer.report();
        Assert.assertEquals(frames, r.src);
        Assert.assertEquals(0, r.late);
        Assert.assertEquals(0, r.slip);
        Assert.assertEquals(0.0, r.marginMs, 1e-6);
        Assert.assertEquals(SOURCE_NS / 1_000_000.0, r.gapP50Ms, 0.01);
        Assert.assertEquals(SOURCE_NS / 1_000_000.0, r.gapP95Ms, 0.01);
        Assert.assertEquals(SOURCE_NS / 1_000_000.0, r.gapMaxMs, 0.01);
    }

    @Test
    public void occasionalLateFrameSlipsOnceWithoutGrowingMargin() {
        // 用整數毫秒：輸出 8 ms 一格、來源 16 ms 一張（半格 4 ms）。
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        // 一張晚 2 ms（不到半格）→ 算 slip 但不算 late。
        now += source + 2_000_000L;
        Assert.assertEquals(now, pacer.onFrame(now, period, 2, false));
        // 之後照原節拍走，不再 slip；晚到只讓節拍相位偏移 2 ms。
        for (int i = 0; i < 10; i++) {
            now += source;
            pacer.onFrame(now, period, 2, false);
        }
        // 跑滿 10 秒視窗看累計值。
        while (!pacer.hasReport()) {
            now += source;
            pacer.onFrame(now, period, 2, false);
        }
        FrucPresentPacer.Report r = pacer.report();
        Assert.assertEquals(1, r.slip);
        Assert.assertEquals(0, r.late);
        Assert.assertEquals(0.0, r.marginMs, 1e-6);
    }

    @Test
    public void persistentLateArrivalRaisesMarginToCap() {
        // 來源每 22 ms 才到（比預期 16 ms 晚 6 ms，超過半格 4 ms）→ 每張都 slip/late。
        final long period = 8_000_000L;
        final long lateGap = 22_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        long[] end = { now };
        runToNextReport(pacer, period, 2, lateGap, now, end);
        FrucPresentPacer.Report r1 = pacer.report();
        Assert.assertTrue(r1.late > 3);
        Assert.assertTrue(r1.slip > 3);
        Assert.assertEquals(period / 2.0 / 1_000_000.0, r1.marginMs, 1e-6);
        pacer.clearReport();
        now = end[0];

        runToNextReport(pacer, period, 2, lateGap, now, end);
        FrucPresentPacer.Report r2 = pacer.report();
        Assert.assertEquals(period / 1_000_000.0, r2.marginMs, 1e-6);
        pacer.clearReport();
        now = end[0];

        // 再一個晚到視窗：緩衝上限是一格輸出間隔。
        runToNextReport(pacer, period, 2, lateGap, now, end);
        FrucPresentPacer.Report r3 = pacer.report();
        Assert.assertEquals(period / 1_000_000.0, r3.marginMs, 1e-6);
        Assert.assertEquals(period, pacer.marginNs());
    }

    @Test
    public void marginShrinksAfterThirtySecondsWithoutLateFrames() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        // 先拉到滿格 8 ms（兩個晚到視窗）。
        long[] end = { now };
        runToNextReport(pacer, period, 2, 22_000_000L, now, end);
        pacer.clearReport();
        now = end[0];
        runToNextReport(pacer, period, 2, 22_000_000L, now, end);
        pacer.clearReport();
        now = end[0];
        Assert.assertEquals(period, pacer.marginNs());

        // 穩定到達：連續 3 個 10 秒視窗 late=0 → 減半格。
        for (int w = 0; w < 3; w++) {
            runToNextReport(pacer, period, 2, source, now, end);
            pacer.clearReport();
            now = end[0];
        }
        Assert.assertEquals(period / 2, pacer.marginNs());

        // 再 3 個零 late 視窗 → 回到 0，不會變成負的。
        for (int w = 0; w < 6; w++) {
            runToNextReport(pacer, period, 2, source, now, end);
            pacer.clearReport();
            now = end[0];
        }
        Assert.assertEquals(0, pacer.marginNs());
    }

    @Test
    public void earlyArrivalPullsCadenceAtMostPointTwoMsPerFrame() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        // 連續 10 張都提早 0.05 ms 到達（還沒到 60 張門檻）：節拍不動。
        // 第 60 張時累計提早 3 ms（未超過兩個來源間隔），連續 60 張提早 → 只拉 0.2 ms。
        long present = 0;
        for (int i = 1; i <= 60; i++) {
            now = T0 + i * (source - 50_000L);
            present = pacer.onFrame(now, period, 2, false);
            if (i < 60) {
                Assert.assertEquals(T0 + i * source, present);
            }
        }
        final long expected = T0 + 60 * source;
        Assert.assertEquals(expected - 200_000L, present);
    }

    @Test
    public void bigEarlyArrivalPullsCadenceImmediatelyByAtMostPointTwoMs() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        // 時間不動，但節拍每張往前加一個來源間隔；第三張時 now 已比節拍早超過 2 個來源間隔。
        pacer.onFrame(now, period, 2, false); // cadence = T0 + 16ms
        pacer.onFrame(now, period, 2, false); // cadence = T0 + 32ms（等於 2 倍，不算超過）
        final long present = pacer.onFrame(now, period, 2, false); // 原 cadence = T0 + 48ms
        Assert.assertEquals(T0 + 3 * source - 200_000L, present);
    }

    @Test
    public void resetCadenceAnchorsAtNow() {
        final long period = 8_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        pacer.onFrame(T0, period, 2, true);
        pacer.onFrame(T0 + 16_000_000L, period, 2, false);

        // 重設：這一張直接以 now 為呈現基準，下一張才再接一個來源間隔。
        final long resetNow = T0 + 50_000_000L;
        Assert.assertEquals(resetNow, pacer.onFrame(resetNow, period, 2, true));
        Assert.assertEquals(resetNow, pacer.cadenceNs());
        Assert.assertEquals(resetNow + 16_000_000L,
                pacer.onFrame(resetNow + 16_000_000L, period, 2, false));
    }

    @Test
    public void presentLeadCoversGpuTimeAndCompositorDeadline() {
        // Pixel 5：補一張 6 ms、系統要提前 11.5 ms
        Assert.assertEquals(19_000_000L, FrucPresentPacer.presentLeadNs(6_000_000L, 11_500_000L));
        // 讀不到或不合理的提前量用預設值
        Assert.assertEquals(FrucPresentPacer.presentLeadNs(0L, FrucPresentPacer.DEFAULT_DEADLINE_NS),
                FrucPresentPacer.presentLeadNs(-1L, 0L));
        Assert.assertEquals(FrucPresentPacer.presentLeadNs(0L, FrucPresentPacer.DEFAULT_DEADLINE_NS),
                FrucPresentPacer.presentLeadNs(0L, 90_000_000L));
        // GPU 時間異常大也有上限
        Assert.assertTrue(FrucPresentPacer.presentLeadNs(500_000_000L, 11_500_000L) <= 30_000_000L);
    }

    @Test
    public void groupReadyWaitsForTheSlowerSecondPass() {
        final long p = 8_333_333L;
        Assert.assertEquals(5_000_000L, FrucPresentPacer.groupReadyNs(5_000_000L, 1, p));
        // 補一張比一格短：第二張趕得上，不用多等
        Assert.assertEquals(5_000_000L, FrucPresentPacer.groupReadyNs(5_000_000L, 2, p));
        // 補一張 11 ms：第二張 22 ms 才好，扣掉晚一格的 8.3 ms，第一張要等 13.7 ms
        Assert.assertEquals(22_000_000L - p, FrucPresentPacer.groupReadyNs(11_000_000L, 2, p));
    }
}
