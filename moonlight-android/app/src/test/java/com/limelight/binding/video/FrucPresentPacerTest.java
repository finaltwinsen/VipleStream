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

    /** 一個 10 秒視窗：每 20 張有一張晚 30 ms，下一張緊接著到。 */
    private static long runWithRepeatedLate(FrucPresentPacer pacer, long period, long source, long start) {
        long due = start;
        for (int i = 1; !pacer.hasReport() || i % 20 < 2; i++) {
            due += source;
            pacer.onFrame(due + (i % 20 == 0 ? 30_000_000L : i % 20 == 1 && i > 1 ? 15_000_000L : 0L), period, 2, false);
        }
        return due;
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
    public void repeatedLateFramesRaiseMarginToCap() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);
        for (int w = 1; w <= 3; w++) {
            now = runWithRepeatedLate(pacer, period, source, now);
            Assert.assertTrue(pacer.report().late > 3);
            Assert.assertTrue(pacer.report().held > 3);
            // 第一窗加半格、第二窗到一格，之後不再加
            Assert.assertEquals(Math.min(2, w) * period / 2, pacer.marginNs());
            pacer.clearReport();
        }
    }

    @Test
    public void slowSourceFollowsItsOwnPaceAndCountsAsOneLateEvent() {
        // 來源每 22 ms 才到（說好的是 16 ms）：每張都晚，加緩衝沒有用，節拍要跟著它走
        final long period = 8_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);
        while (!pacer.hasReport()) {
            now += 22_000_000L;
            Assert.assertEquals(now, pacer.onFrame(now, period, 2, false));
            Assert.assertFalse(pacer.held());
            Assert.assertEquals(0, pacer.skipSlots());
        }
        Assert.assertTrue(pacer.report().late > 400);
        Assert.assertEquals(0, pacer.marginNs());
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
        for (int w = 0; w < 2; w++) {
            now = runWithRepeatedLate(pacer, period, source, now);
            pacer.clearReport();
        }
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
    public void constantWaitIsPulledBackGradually() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        final long early = 5_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        pacer.onFrame(T0, period, 2, true);
        long wait = 0;
        for (int i = 1; i <= 180; i++) {
            final long now = T0 + i * source - early;
            final long before = wait;
            wait = pacer.onFrame(now, period, 2, false) - now;
            if (i < FrucPresentPacer.EARLY_WINDOW_FRAMES) {
                Assert.assertEquals(early, wait);  // 還看不出是不是每一張都提早
            } else if (i == FrucPresentPacer.EARLY_WINDOW_FRAMES) {
                Assert.assertEquals(early - early / FrucPresentPacer.EARLY_PULL_DIVISOR, wait);
            } else {
                Assert.assertTrue(wait <= before);
            }
        }
        Assert.assertTrue("wait " + wait, wait <= FrucPresentPacer.EARLY_KEEP_NS);
    }

    @Test
    public void oneFrameThatIsNotEarlyStopsThePull() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        pacer.onFrame(T0, period, 2, true);
        for (int i = 1; i < FrucPresentPacer.CALM_AFTER_FRAMES; i++) {
            // 每 50 張有一張剛好準時，其他都提早 5 ms：那是抖動，不是白等
            final long now = T0 + i * source - (i % 50 == 0 ? 0 : 5_000_000L);
            Assert.assertEquals(T0 + i * source, pacer.onFrame(now, period, 2, false));
        }
        Assert.assertEquals(0, pacer.report().slip);
    }

    /** 準時的 30 張之後，第 31 張起照 lateNs 晚到，再準時 10 張；回傳每一張的「呈現基準 − 該到的時刻」。 */
    private static long[] offsetsAfterLate(FrucPresentPacer pacer, long period, int ratio, long... lateNs) {
        final long source = period * ratio;
        pacer.onFrame(T0, period, ratio, true);
        for (int i = 1; i <= 30; i++) {
            pacer.onFrame(T0 + i * source, period, ratio, false);
        }
        final long[] out = new long[lateNs.length + 10];
        for (int i = 0; i < out.length; i++) {
            final long due = T0 + (31 + i) * source;
            out[i] = pacer.onFrame(due + (i < lateNs.length ? lateNs[i] : 0L), period, ratio, false) - due;
        }
        return out;
    }

    @Test
    public void oneLateFrameDoesNotMoveTheCadence() {
        // 一張晚 30 ms，下一張跟著晚 14.5 ms（緊接著到），之後都準時：節拍一直是原來的時刻，沒有哪一張多等
        for (int ratio = 1; ratio <= 2; ratio++) {
            FrucPresentPacer pacer = new FrucPresentPacer();
            for (long off : offsetsAfterLate(pacer, 16_000_000L / ratio, ratio, 30_000_000L, 14_500_000L * ratio / 2)) {
                Assert.assertTrue("ratio " + ratio + " offset " + off, off <= 14_500_000L * ratio / 2 && (ratio == 1 || off == 0));
            }
        }
    }

    @Test
    public void lateFrameSkipsOnlyTheSlotsThatExpired() {
        final long period = 8_000_000L;
        final long source = 3 * period;
        // 三倍、晚 10 ms：第一格過期，第二格還來得及；晚 30 ms：只剩真實畫面
        final long[] late = { 10_000_000L, 30_000_000L };
        for (int c = 0; c < late.length; c++) {
            FrucPresentPacer pacer = new FrucPresentPacer();
            pacer.onFrame(T0, period, 3, true);
            for (int i = 1; i <= 20; i++) {
                pacer.onFrame(T0 + i * source, period, 3, false);
                Assert.assertEquals(0, pacer.skipSlots());
            }
            Assert.assertEquals(T0 + 21 * source, pacer.onFrame(T0 + 21 * source + late[c], period, 3, false));
            Assert.assertTrue(pacer.held());
            Assert.assertEquals(c + 1, pacer.skipSlots());
        }
    }

    @Test
    public void framesArrivingTogetherAfterAStallKeepTheCadence() {
        final long period = 8_000_000L;
        // 停 120 ms，之後每 8 ms 到一張，直到追上（來源間隔 16 ms）
        final long[] late = new long[15];
        for (int i = 0; i < late.length; i++) {
            late[i] = 120_000_000L - i * 8_000_000L;
        }
        FrucPresentPacer pacer = new FrucPresentPacer();
        final long[] off = offsetsAfterLate(pacer, period, 2, late);
        // 晚超過一格的那些都不動節拍；最後剛好晚一格的那張讓節拍移最多一格，不是 120 ms
        for (long o : off) {
            Assert.assertTrue("offset " + o, o <= period);
        }
    }

    @Test
    public void lastingDelayMovesTheCadenceOnTheSecondFrame() {
        final long period = 8_000_000L;
        final long d = 20_000_000L;  // 換一條路，之後每張都多 20 ms
        FrucPresentPacer pacer = new FrucPresentPacer();
        final long[] off = offsetsAfterLate(pacer, period, 2, d, d, d, d, d);
        Assert.assertEquals(0, off[0]);
        for (int i = 1; i < 5; i++) {
            Assert.assertEquals(d, off[i]);
        }
    }

    @Test
    public void cadenceFarAheadReturnsToNow() {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, period, 2, true);

        // 時間不動，節拍每張往前加一個來源間隔；連續 8 張都超過兩個來源間隔就是來源比說好的快，回到現在
        for (int i = 1; i <= 2 + FrucPresentPacer.AHEAD_FRAMES - 1; i++) {
            Assert.assertEquals(T0 + i * source, pacer.onFrame(now, period, 2, false));
        }
        Assert.assertEquals(T0, pacer.onFrame(now, period, 2, false));
    }

    @Test
    public void framesInBatchesNeverGoBackwards() {
        // 60 fps 直通，封包每 5 張一批、批內隔 3 ms：後面幾張很早到，但排出去的時刻不可以比前一張早，間隔也要穩
        final long source = 16_666_666L;
        FrucPresentPacer pacer = new FrucPresentPacer();
        pacer.onFrame(T0, source, 1, true);
        long last = 0;
        for (int i = 1; i <= 600; i++) {
            final long now = T0 + (i / 5 * 5) * source + (i % 5) * 3_000_000L;
            final long present = pacer.onFrame(now, source, 1, false);
            if (i > 60) {
                Assert.assertTrue("frame " + i + " step " + (present - last), present - last >= source / 2);
                Assert.assertTrue("frame " + i + " step " + (present - last), present - last <= source * 3 / 2);
            }
            last = present;
        }
    }

    @Test
    public void lostFramesMoveTheCadenceAtOnce() {
        // 路上少掉一張：這一張照自己的時刻走，不算晚到，也不會先當成偶爾晚到、下一張再晚一格
        final long period = 8_000_000L;
        for (int ratio = 1; ratio <= 3; ratio++) {
            final long source = period * ratio;
            FrucPresentPacer pacer = new FrucPresentPacer();
            pacer.onFrame(T0, period, ratio, true);
            for (int i = 1; i <= 60; i++) {
                if (i == 40) {
                    continue;
                }
                final long now = T0 + i * source;
                Assert.assertEquals(now, pacer.onFrame(now, period, ratio, false, i == 41 ? 1 : 0));
                Assert.assertFalse(pacer.held());
                Assert.assertEquals(0, pacer.skipSlots());
            }
        }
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

    @Test
    public void shortGapIsStillInterpolated() {
        // 60 fps 來源晚到 35～90 ms：顯示時間已經提早排好，照補；真的停住才不補
        Assert.assertFalse(FrucPresentPacer.isStall(35_000_000L, SOURCE_NS));
        Assert.assertFalse(FrucPresentPacer.isStall(90_000_000L, SOURCE_NS));
        Assert.assertTrue(FrucPresentPacer.isStall(120_000_000L, SOURCE_NS));
        // 來源本來就慢（24 fps）：四個間隔以上才算停
        Assert.assertFalse(FrucPresentPacer.isStall(150_000_000L, 41_666_667L));
        Assert.assertTrue(FrucPresentPacer.isStall(170_000_000L, 41_666_667L));
    }

    @Test
    public void burstsInOrderKeepTheOutputNearFullRate() {
        // 線路抖動：每 10 張有一張晚 40 ms，後面兩張跟著擠在一起到。照順序全部交給節拍器：
        // 過期不送的格子很少，而且每張的等待不會一路加上去
        final FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        long due = T0;
        long maxOffset = 0;
        int skipped = 0;
        int frames = 0;
        pacer.onFrame(T0, PERIOD_NS, 2, true);
        for (int i = 1; i <= 600; i++) {
            due += SOURCE_NS;
            now = Math.max(now + 1_500_000L, due + (i % 10 == 0 ? 40_000_000L : 0L));
            final long base = pacer.onFrame(now, PERIOD_NS, 2, false);
            skipped += pacer.skipSlots();
            frames++;
            if (i > 60) {
                maxOffset = Math.max(maxOffset, base - now);
            }
        }
        Assert.assertTrue("skipped " + skipped, skipped <= frames / 20);
        Assert.assertTrue("wait " + maxOffset, maxOffset <= 60_000_000L);
    }

    @Test
    public void lostFramesDoNotPushTheNextOneFarAhead() {
        // 少 11 張（等恢復幀），但下一張只隔 60 ms 就到：不可以排到 120 ms 以後
        final FrucPresentPacer pacer = new FrucPresentPacer();
        long now = T0;
        pacer.onFrame(now, PERIOD_NS, 2, true);
        for (int i = 0; i < 60; i++) {
            now += SOURCE_NS;
            pacer.onFrame(now, PERIOD_NS, 2, false);
        }
        now += 60_000_000L;
        final long base = pacer.onFrame(now, PERIOD_NS, 2, false, 11);
        Assert.assertTrue("wait " + (base - now), base - now <= SOURCE_NS + PERIOD_NS);
        // 之後照常前進，不倒退
        final long next = pacer.onFrame(now + SOURCE_NS, PERIOD_NS, 2, false);
        Assert.assertTrue(next > base);
    }

    @Test
    public void poorConnectionStillInterpolatesCompleteFrames() {
        Assert.assertFalse(FrucPresentPacer.skipInterpolation(false, true, 0));
        Assert.assertTrue(FrucPresentPacer.skipInterpolation(false, true, 2));
        Assert.assertTrue(FrucPresentPacer.skipInterpolation(true, false, 0));
        Assert.assertFalse(FrucPresentPacer.skipInterpolation(false, false, 1));
    }

    /** 每 60 張有 lateCount 張準時，其他都提早 6 ms；回傳最後 60 張平均多等多久。 */
    private static long averageWait(FrucPresentPacer pacer, int lateCount, int lostEvery) {
        final long period = 8_000_000L;
        final long source = 16_000_000L;
        pacer.onFrame(T0, period, 2, true);
        long sum = 0;
        for (int i = 1; i <= 1200; i++) {
            final long now = T0 + i * source - (i % 60 < lateCount * 20 && i % 20 == 0 ? 0 : 6_000_000L);
            final long wait = Math.max(0, pacer.onFrame(now, period, 2, false, i % lostEvery == 0 ? 1 : 0) - now);
            sum += i > 1140 ? wait : 0;
        }
        return sum / 60;
    }

    @Test
    public void calmLineStopsWaitingForTheRareLateFrame() {
        FrucPresentPacer pacer = new FrucPresentPacer();
        final long wait = averageWait(pacer, 2, 100_000);
        Assert.assertTrue("wait " + wait, wait < 1_000_000L);
        Assert.assertEquals(0, pacer.report().slip);  // 晚到的那兩張不動節拍
        Assert.assertEquals(0, pacer.marginNs());     // 也不為它們加緩衝
    }

    @Test
    public void frequentLateFramesKeepTheFullWait() {
        // 60 張有 3 張晚：超過容許量
        Assert.assertTrue(averageWait(new FrucPresentPacer(), 3, 100_000) >= 5_000_000L);
    }

    @Test
    public void lossEndsTheTolerance() {
        FrucPresentPacer pacer = new FrucPresentPacer();
        averageWait(pacer, 2, 100_000);
        final long period = 8_000_000L;
        long now = pacer.cadenceNs() + 16_000_000L;
        pacer.onFrame(now + 16_000_000L, period, 2, false, 1);
        now = pacer.cadenceNs() + 16_000_000L + 3_000_000L;  // 晚 3 ms：不再容許，節拍移到現在
        Assert.assertEquals(now, pacer.onFrame(now, period, 2, false));
        Assert.assertFalse(pacer.held());
        Assert.assertEquals(now, pacer.cadenceNs() + pacer.marginNs());
    }
}
