package com.limelight.binding.video;

/**
 * §D3：Android 補幀的呈現節拍＋到達間隔量測（純邏輯，不碰 Android API）。
 *
 * <p>補幀輸出原本用「這一張到達」的 System.nanoTime() 當呈現基準，解碼到達抖動一格
 * （120 Hz 輸出時 8.33 ms）那張補幀就跟著晚一格。這裡維護一個平滑的節拍時鐘
 * {@code cadenceNs}：每張來源畫面加一個來源幀間隔（輸出每幀間隔 × 實際倍率），
 * 呈現基準改成 {@code max(now, cadenceNs + marginNs)}。</p>
 *
 * <p>量測：相鄰兩次進入補幀流程的 nanoTime 間隔放進固定大小的陣列，每 10 秒產出一份
 * {@link Report}（由呼叫端印 log）。每幀路徑不配置任何物件。</p>
 *
 * <p>late 的「預期」是加過緩衝的呈現基準 {@code cadenceNs + marginNs}：晚超過半個輸出
 * 間隔（{@code outputPeriodNs / 2}）才算 late。slip 是 now 已經超過這個基準，被迫把
 * 呈現時間往後推、並把 cadenceNs 重設成 {@code now - marginNs}（不累積延遲）。</p>
 */
public final class FrucPresentPacer {
    /** 10 秒視窗。 */
    static final long WINDOW_NS = 10_000_000_000L;
    /** 提早時每張最多往前拉的量（0.2 ms）。 */
    static final long EARLY_PULL_MAX_NS = 200_000L;
    /** 連續這麼多張都提早超過 margin 才開始往前拉。 */
    static final int EARLY_STREAK_FRAMES = 60;
    /** 單一 10 秒視窗 late 超過這個張數就加半格緩衝。 */
    static final int LATE_LIMIT_PER_WINDOW = 3;
    /** 連續這麼多個 10 秒視窗（30 秒）late＝0 就減半格緩衝。 */
    static final int ZERO_LATE_WINDOWS_TO_SHRINK = 3;
    /** 固定大小的間隔陣列；10 秒內 240 fps 也只有 2400 張。 */
    static final int GAP_CAPACITY = 4096;

    /** 系統說的提前量讀不到或不合理時用的值（Pixel 5 90 Hz 實測 11.5 ms）。 */
    static final long DEFAULT_DEADLINE_NS = 11_500_000L;
    static final long MAX_DEADLINE_NS = 25_000_000L;
    /** 第一張補幀算好到交出去之間，CPU 與最後一次貼圖的餘裕。 */
    static final long READY_SLACK_NS = 1_500_000L;
    static final long MAX_READY_NS = 16_000_000L;

    /**
     * §FRUC-ANDROID-LEAD：第一張補幀要排在「進入流程」之後多久才亮得出來。
     *
     * <p>系統合成畫面要在顯示前 deadlineNs 就拿到影像（Display.getPresentationDeadlineNanos）。以前把第一張排在「現在」，
     * 等它算完、被系統取用時，緊接著的下一張也到期了，系統只留最新的一張：Pixel 5 送出 60 fps，實際只顯示約 32 fps，
     * 補出來的影像大半沒有亮過。</p>
     *
     * @param readyNs    第一張補幀從派送到算完的時間（量不到時給估計值）
     * @param deadlineNs 系統要求的提前量；0 或不合理時用預設值
     */
    public static long presentLeadNs(long readyNs, long deadlineNs) {
        final long deadline = deadlineNs > 0 && deadlineNs <= MAX_DEADLINE_NS ? deadlineNs : DEFAULT_DEADLINE_NS;
        final long ready = Math.max(0L, Math.min(MAX_READY_NS, readyNs));
        return deadline + ready + READY_SLACK_NS;
    }

    /**
     * 最晚完成的那一張補幀，換算成第一張要等多久。三倍時第二張在第一張之後才算（完成於 2×passNs），顯示時間晚一格；
     * 補一張比一格還久時，第二張會趕不上，整組要再往後排。
     */
    public static long groupReadyNs(long passNs, int passes, long outputPeriodNs) {
        long ready = passNs;
        for (int i = 2; i <= passes; i++) {
            ready = Math.max(ready, i * passNs - (i - 1) * outputPeriodNs);
        }
        return ready;
    }

    /** 每 10 秒產出的統計（同一個物件重複使用，不每幀配置）。 */
    public static final class Report {
        public int src;
        public double gapP50Ms;
        public double gapP95Ms;
        public double gapMaxMs;
        public int late;
        public int slip;
        public double marginMs;
    }

    private boolean hasCadence;
    private long cadenceNs;
    private long marginNs;
    private int earlyStreak;

    private boolean hasLastArrival;
    private long lastArrivalNs;

    private long windowStartNs;
    private int windowSrcCount;
    private int windowLateCount;
    private int windowSlipCount;
    private int zeroLateWindows;

    private final long[] gapsNs = new long[GAP_CAPACITY];
    private final long[] sortScratch = new long[GAP_CAPACITY];
    private int gapCount;

    private boolean reportReady;
    private final Report report = new Report();

    /**
     * 處理一張來源畫面。
     *
     * @param nowNs           進入補幀流程的 System.nanoTime()
     * @param outputPeriodNs  目前輸出每張的間隔（FrucRenderer 的 vsyncPeriodNs）
     * @param ratio           實際倍率（2 或 3）
     * @param resetCadence    true＝這一張重設節拍（第一張、略過分支、解析度／幀率改變）
     * @return 這一張的第一個呈現基準（presentBaseNs）
     */
    public long onFrame(long nowNs, long outputPeriodNs, int ratio, boolean resetCadence) {
        if (outputPeriodNs <= 0) {
            outputPeriodNs = 1_000_000_000L / 120L;
        }
        if (ratio < 1) {
            ratio = 1;
        }
        final long sourceIntervalNs = outputPeriodNs * (long) ratio;
        final long halfSlotNs = outputPeriodNs / 2;

        // 量測：相鄰兩張的到達間隔（固定陣列，滿了就只計數不配置）。
        if (!hasLastArrival) {
            hasLastArrival = true;
            windowStartNs = nowNs;
        } else {
            final long gap = nowNs - lastArrivalNs;
            if (gap >= 0 && gapCount < GAP_CAPACITY) {
                gapsNs[gapCount++] = gap;
            }
        }
        lastArrivalNs = nowNs;
        windowSrcCount++;

        // 輸出間隔縮小時，緩衝不能超過一格。
        if (marginNs > outputPeriodNs) {
            marginNs = outputPeriodNs;
        }

        final long presentBaseNs;
        if (resetCadence || !hasCadence) {
            if (hasCadence) {
                // 重設前仍量一下這一張是否明顯晚到（例如 frameLate 的略過分支）。
                final long oldTarget = cadenceNs + sourceIntervalNs + marginNs;
                if (nowNs > oldTarget + halfSlotNs) {
                    windowLateCount++;
                }
            }
            cadenceNs = nowNs;
            hasCadence = true;
            earlyStreak = 0;
            presentBaseNs = nowNs;
        } else {
            cadenceNs += sourceIntervalNs;
            final long expectedTarget = cadenceNs + marginNs;

            if (nowNs > expectedTarget + halfSlotNs) {
                windowLateCount++;
            }

            // 到達明顯提早：比 cadence 早超過兩個來源幀間隔，或連續 60 張都提早超過 margin。
            // 每張最多往前拉 0.2 ms，避免一次跳動又被看見。
            final boolean earlyOverMargin = nowNs < cadenceNs - marginNs;
            if (earlyOverMargin) {
                if (earlyStreak < Integer.MAX_VALUE) {
                    earlyStreak++;
                }
            } else {
                earlyStreak = 0;
            }
            final boolean bigEarly = nowNs < cadenceNs - 2L * sourceIntervalNs;
            if (bigEarly || earlyStreak >= EARLY_STREAK_FRAMES) {
                final long lead = cadenceNs - nowNs;
                if (lead > 0) {
                    cadenceNs -= Math.min(EARLY_PULL_MAX_NS, lead);
                }
            }

            final long target = cadenceNs + marginNs;
            if (nowNs > target) {
                // 來不及：算一次 slip，節拍重設到現在（扣掉緩衝），不累積延遲。
                windowSlipCount++;
                cadenceNs = nowNs - marginNs;
                presentBaseNs = nowNs;
            } else {
                presentBaseNs = target;
            }
        }

        if (nowNs - windowStartNs >= WINDOW_NS) {
            finishWindow(nowNs, outputPeriodNs);
        }
        return presentBaseNs;
    }

    public long onFrame(long nowNs, long outputPeriodNs, int ratio) {
        return onFrame(nowNs, outputPeriodNs, ratio, false);
    }

    /** 重設節拍（不影響量測視窗與緩衝）。下一次 onFrame 會從這裡重新加一個來源幀間隔。 */
    public void resetCadence(long nowNs) {
        cadenceNs = nowNs;
        hasCadence = true;
        earlyStreak = 0;
    }

    public boolean hasReport() {
        return reportReady;
    }

    /** 最近一份 10 秒統計（重複使用的物件）。 */
    public Report report() {
        return report;
    }

    public void clearReport() {
        reportReady = false;
    }

    public long marginNs() {
        return marginNs;
    }

    public long cadenceNs() {
        return cadenceNs;
    }

    private void finishWindow(long nowNs, long outputPeriodNs) {
        final int n = gapCount;
        long p50 = 0;
        long p95 = 0;
        long max = 0;
        if (n > 0) {
            System.arraycopy(gapsNs, 0, sortScratch, 0, n);
            java.util.Arrays.sort(sortScratch, 0, n);
            p50 = percentileSorted(sortScratch, n, 0.50);
            p95 = percentileSorted(sortScratch, n, 0.95);
            max = sortScratch[n - 1];
        }

        final int late = windowLateCount;
        final int slip = windowSlipCount;
        final long halfSlotNs = outputPeriodNs / 2;
        if (late > LATE_LIMIT_PER_WINDOW) {
            marginNs = Math.min(outputPeriodNs, marginNs + halfSlotNs);
            zeroLateWindows = 0;
        } else if (late == 0) {
            zeroLateWindows++;
            if (zeroLateWindows >= ZERO_LATE_WINDOWS_TO_SHRINK) {
                marginNs = Math.max(0, marginNs - halfSlotNs);
                zeroLateWindows = 0;
            }
        } else {
            zeroLateWindows = 0;
        }

        report.src = windowSrcCount;
        report.gapP50Ms = p50 / 1_000_000.0;
        report.gapP95Ms = p95 / 1_000_000.0;
        report.gapMaxMs = max / 1_000_000.0;
        report.late = late;
        report.slip = slip;
        report.marginMs = marginNs / 1_000_000.0;
        reportReady = true;

        windowStartNs = nowNs;
        windowSrcCount = 0;
        windowLateCount = 0;
        windowSlipCount = 0;
        gapCount = 0;
    }

    private static long percentileSorted(long[] sorted, int n, double p) {
        int idx = (int) Math.ceil(p * n) - 1;
        if (idx < 0) {
            idx = 0;
        } else if (idx >= n) {
            idx = n - 1;
        }
        return sorted[idx];
    }
}
