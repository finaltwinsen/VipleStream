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
 *
 * <p>§REVIEW-1224 P8-2：held 是偶爾一張晚到（或停一下之後整批補到）時節拍不動，已經過期的格子不送
 * （{@link #skipSlots()}），真實畫面收到就顯示，下一張回到原來的時刻。slip 之後多等的時間由
 * 最近一段的最小提早量收回：以前每張只收 0.2 ms，一張晚 30 ms 之後，每張都多等，要好幾秒才回得來。
 * 路上真的少掉的張數（主機的幀號跳過去）要一起算進節拍，不然會先被當成偶爾晚到、下一張又晚一格。</p>
 *
 * <p>§FRUC-CALM：照最近 60 張裡最晚的那張排，等於為了那一張讓每一張都多等。線路平穩一陣子之後，60 張裡容許
 * {@link #CALM_LATE_FRAMES} 張趕不上（那一組過期的格子不送，節拍不動），其餘的就能早點顯示；一少掉畫面或晚到變多，
 * 就回到不容許。差的線路上也容許的話，螢幕每秒會少亮好幾張（用實機錄下的到達時間重播比過）。</p>
 */
public final class FrucPresentPacer {
    /** 10 秒視窗。 */
    static final long WINDOW_NS = 10_000_000_000L;
    /** 看最近這麼多張（都沒有晚到）裡最不提早的那一張，它提早多少就是每張白等多少。 */
    static final int EARLY_WINDOW_FRAMES = 60;
    /** 白等不到這個量就不收：再收只會讓下一次抖動又晚到。 */
    static final long EARLY_KEEP_NS = 300_000L;
    /** 每張收回白等的 1/20，最多 1 ms：慢慢移，不會看出跳格。 */
    static final int EARLY_PULL_DIVISOR = 20;
    static final long EARLY_PULL_MAX_NS = 1_000_000L;
    /** 前面這麼多張都沒有晚到，才算「偶爾一張」。來源本來就比較慢時每張都晚，要照它的步調走。 */
    static final int ISOLATED_FRAMES = 15;
    /** 連續這麼多張都太早，才算來源比說好的快。封包成批到時每一批的第一張不會太早，不可以每一批都跳回現在。 */
    static final int AHEAD_FRAMES = 8;
    /** 單一 10 秒視窗晚到超過這個次數（連續好幾張算一次）就加半格緩衝。 */
    static final int LATE_LIMIT_PER_WINDOW = 3;
    /** 連續這麼多個 10 秒視窗（30 秒）late＝0 就減半格緩衝。 */
    static final int ZERO_LATE_WINDOWS_TO_SHRINK = 3;
    /** 線路平穩時，最近 EARLY_WINDOW_FRAMES 張裡容許幾張趕不上。 */
    static final int CALM_LATE_FRAMES = 2;
    /** 最近 EARLY_WINDOW_FRAMES 張裡晚到這麼多張就不算平穩。比容許量多：節拍本來就停在容許量的邊上，偶爾多一張只要往後移一點。 */
    static final int CALM_BREAK_FRAMES = 8;
    /** 這麼多張沒有少掉畫面、晚到也不多，才算平穩。 */
    static final int CALM_AFTER_FRAMES = 300;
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

    /** 停這麼久（或四個來源間隔，取大的）才算真的斷過，那一張不補。 */
    static final long STALL_NS = 100_000_000L;

    /**
     * 離上一張這麼久，這一張還要不要補。以前超過兩個來源間隔（60 fps 時 34 ms）就不補、也不看節拍：
     * 線路抖一下就少一張，而排定的時間通常還沒到。過期的格子由 {@link #skipSlots()} 決定不送。
     */
    public static boolean isStall(long gapNs, long sourceIntervalNs) {
        return gapNs > Math.max(STALL_NS, 4L * sourceIntervalNs);
    }

    /**
     * 這一張要不要跳過補幀。連線差時以前整段不補，更新率直接剩一半：Pixel 9 走行動網路玩遊戲，10 秒內 453 張有
     * 381 張沒補，其實前後都收齊了。現在只有前面剛少掉畫面的那一張不補（位移是對上一張算的，跨過缺口就對不上）。
     */
    public static boolean skipInterpolation(boolean stalled, boolean connectionPoor, int lostFrames) {
        return stalled || (connectionPoor && lostFrames > 0);
    }

    /** 每 10 秒產出的統計（同一個物件重複使用，不每幀配置）。 */
    public static final class Report {
        public int src;
        public double gapP50Ms;
        public double gapP95Ms;
        public double gapMaxMs;
        public int late;
        public int slip;
        public int held;
        /** 過期而沒送的補幀格數。 */
        public int skipped;
        public double marginMs;
        /** 節拍讓畫面多等了多久（呈現基準 − 到達）。 */
        public double offsetP50Ms;
        public double offsetP95Ms;
        public double offsetMaxMs;
    }

    private boolean hasCadence;
    private long cadenceNs;
    private long marginNs;
    private int framesSinceLate = ISOLATED_FRAMES;
    private boolean lastLate;
    private boolean lastHeld;
    private int skipSlots;
    private int aheadRun;
    private final long[] earlyNs = new long[EARLY_WINDOW_FRAMES];
    private int earlyCount;
    private int earlyIdx;
    private final long[] earlySorted = new long[EARLY_WINDOW_FRAMES];
    private int calmFrames;
    /** 每次晚到之後過了幾張，最近的在前面；節拍移動時也不清掉。 */
    private final int[] sinceLate = new int[CALM_BREAK_FRAMES - 1];

    private boolean hasLastArrival;
    private long lastArrivalNs;

    private long windowStartNs;
    private int windowSrcCount;
    private int windowLateCount;
    private int windowLateEvents;
    private int windowSlipCount;
    private int windowHeldCount;
    private int windowSkippedCount;
    private int zeroLateWindows;

    private final long[] gapsNs = new long[GAP_CAPACITY];
    private final long[] sortScratch = new long[GAP_CAPACITY];
    private int gapCount;
    private final long[] offsetsNs = new long[GAP_CAPACITY];
    private int offsetCount;

    private boolean reportReady;
    private final Report report = new Report();

    /**
     * 處理一張來源畫面。
     *
     * @param nowNs           進入補幀流程的 System.nanoTime()
     * @param outputPeriodNs  目前輸出每張的間隔（FrucRenderer 的 vsyncPeriodNs）
     * @param ratio           實際倍率（2 或 3）
     * @param resetCadence    true＝這一張重設節拍（第一張、解析度／幀率改變）
     * @param lostFrames      這一張之前少掉幾張（主機的幀號跳過去的張數）
     * @return 這一張的第一個呈現基準（presentBaseNs）；{@link #held()} 時可能比現在早
     */
    public long onFrame(long nowNs, long outputPeriodNs, int ratio, boolean resetCadence, int lostFrames) {
        if (outputPeriodNs <= 0) {
            outputPeriodNs = 1_000_000_000L / 120L;
        }
        if (ratio < 1) {
            ratio = 1;
        }
        final long sourceIntervalNs = outputPeriodNs * (long) ratio;
        final long halfSlotNs = outputPeriodNs / 2;

        // 量測：相鄰兩張的到達間隔（固定陣列，滿了就只計數不配置）。
        long gap = sourceIntervalNs;
        if (!hasLastArrival) {
            hasLastArrival = true;
            windowStartNs = nowNs;
        } else {
            gap = nowNs - lastArrivalNs;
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

        skipSlots = 0;
        final long presentBaseNs;
        if (resetCadence || !hasCadence) {
            if (hasCadence && nowNs > cadenceNs + sourceIntervalNs + marginNs + halfSlotNs) {
                noteLate();
            }
            resetCadence(nowNs);
            presentBaseNs = nowNs;
        } else {
            final long stepNs = sourceIntervalNs * (1L + Math.max(0, lostFrames));
            // 少掉的張數最多補到「現在」再加一個來源間隔。等重傳、等恢復幀時，後面的畫面是擠在一起到的，那段時間有些已經過了；
            // 照張數全加會把這一張排到很久以後（Pixel 9 實測少 11 張就停住 190 ms），之後每張也跟著多等
            cadenceNs = Math.max(cadenceNs + sourceIntervalNs, Math.min(cadenceNs + stepNs, nowNs + sourceIntervalNs));
            final long behindNs = nowNs - (cadenceNs + marginNs);
            final int lateRecent = lateRecent();
            noteCalm(behindNs > 0, lostFrames > 0);
            final boolean tolerated = behindNs > 0 && lateRecent < lateAllowed();
            if (behindNs > 0) {
                aheadRun = 0;
            }
            if (behindNs > halfSlotNs) {
                noteLate();
                // 補到中：上一張也是這樣留下來的，而且這一張來得比來源間隔快（晚的量正在縮小）
                final boolean catchingUp = lastHeld && gap * 10L < stepNs * 9L;
                lastHeld = tolerated || (behindNs > outputPeriodNs && (framesSinceLate >= ISOLATED_FRAMES || catchingUp));
                framesSinceLate = 0;
                lastLate = true;
            } else {
                if (framesSinceLate < ISOLATED_FRAMES) {
                    framesSinceLate++;
                }
                lastLate = false;
                lastHeld = tolerated;
            }
            if (lastHeld) {
                // 節拍不動：過期的格子不送，下一張回到原來的時刻
                windowHeldCount++;
                skipSlots = (int) Math.min(ratio - 1L, Math.max(0L, (behindNs - halfSlotNs + outputPeriodNs - 1L) / outputPeriodNs));
                windowSkippedCount += skipSlots;
                noteEarly(cadenceNs - nowNs);
                presentBaseNs = cadenceNs + marginNs;
            } else if (behindNs > 0) {
                // 來不及：算一次 slip，節拍重設到現在（扣掉緩衝），不累積延遲。
                windowSlipCount++;
                cadenceNs = nowNs - marginNs;
                clearEarly();
                presentBaseNs = nowNs;
            } else {
                aheadRun = cadenceNs - nowNs > 2L * sourceIntervalNs ? aheadRun + 1 : 0;
                if (aheadRun >= AHEAD_FRAMES) {
                    // 來源比說好的快：再照原來的步調排，會一張比一張晚顯示
                    resetCadence(nowNs);
                } else {
                    pullBackWait(cadenceNs - nowNs);
                }
                presentBaseNs = Math.max(nowNs, cadenceNs + marginNs);
            }
        }
        if (offsetCount < GAP_CAPACITY) {
            offsetsNs[offsetCount++] = Math.max(0L, presentBaseNs - nowNs);
        }

        if (nowNs - windowStartNs >= WINDOW_NS) {
            finishWindow(nowNs, outputPeriodNs);
        }
        return presentBaseNs;
    }

    public long onFrame(long nowNs, long outputPeriodNs, int ratio, boolean resetCadence) {
        return onFrame(nowNs, outputPeriodNs, ratio, resetCadence, 0);
    }

    /** 重設節拍（不影響量測視窗與緩衝）。下一次 onFrame 會從這裡重新加一個來源幀間隔。 */
    public void resetCadence(long nowNs) {
        cadenceNs = nowNs;
        hasCadence = true;
        lastLate = false;
        lastHeld = false;
        aheadRun = 0;
        clearEarly();
    }

    /** 上一次 onFrame 的那一組前面有幾格已經過期、不必送（最多倍率 − 1，真實畫面一定要送）。 */
    public int skipSlots() {
        return skipSlots;
    }

    /** 上一次 onFrame 是不是「晚到但節拍不動」。這一組本來就趕不上排定的時間，不可以拿來調提前量。 */
    public boolean held() {
        return lastHeld;
    }

    /** 連續好幾張晚到是同一件事，只算一次；緩衝只該為一再發生的晚到加大。 */
    private void noteLate() {
        windowLateCount++;
        if (!lastLate) {
            windowLateEvents++;
        }
    }

    private void clearEarly() {
        earlyCount = 0;
        earlyIdx = 0;
    }

    /** 最近 EARLY_WINDOW_FRAMES 張裡現在容許幾張趕不上。 */
    private int lateAllowed() {
        return calmFrames >= CALM_AFTER_FRAMES ? CALM_LATE_FRAMES : 0;
    }

    private void noteCalm(boolean late, boolean lost) {
        calmFrames++;
        for (int i = 0; i < sinceLate.length; i++) {
            sinceLate[i]++;
        }
        if (late) {
            if (sinceLate[sinceLate.length - 1] < EARLY_WINDOW_FRAMES) {
                calmFrames = 0;
            }
            System.arraycopy(sinceLate, 0, sinceLate, 1, sinceLate.length - 1);
            sinceLate[0] = 0;
        }
        if (lost) {
            calmFrames = 0;
        }
    }

    /** 這一張之前的 EARLY_WINDOW_FRAMES − 1 張裡有幾張趕不上。 */
    private int lateRecent() {
        int n = 0;
        for (int i = 0; i < earlyCount; i++) {
            final boolean oldest = earlyCount == EARLY_WINDOW_FRAMES && i == earlyIdx;
            if (!oldest && earlyNs[i] + marginNs < 0) {
                n++;
            }
        }
        return n;
    }

    private void noteEarly(long early) {
        earlyNs[earlyIdx] = early;
        earlyIdx = (earlyIdx + 1) % EARLY_WINDOW_FRAMES;
        if (earlyCount < EARLY_WINDOW_FRAMES) {
            earlyCount++;
        }
    }

    /** 記下這一張提早多少；最近一段（扣掉容許趕不上的那幾張）每一張都提早的那個量是白等的，收回一點。 */
    private void pullBackWait(long early) {
        noteEarly(early);
        if (earlyCount < EARLY_WINDOW_FRAMES) {
            return;
        }
        System.arraycopy(earlyNs, 0, earlySorted, 0, EARLY_WINDOW_FRAMES);
        java.util.Arrays.sort(earlySorted);
        final long least = earlySorted[lateAllowed()];
        if (least <= EARLY_KEEP_NS) {
            return;
        }
        final long pull = Math.min(EARLY_PULL_MAX_NS, least / EARLY_PULL_DIVISOR);
        cadenceNs -= pull;
        for (int i = 0; i < EARLY_WINDOW_FRAMES; i++) {
            earlyNs[i] -= pull;
        }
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

        java.util.Arrays.sort(offsetsNs, 0, offsetCount);
        report.offsetP50Ms = offsetCount > 0 ? percentileSorted(offsetsNs, offsetCount, 0.50) / 1_000_000.0 : 0.0;
        report.offsetP95Ms = offsetCount > 0 ? percentileSorted(offsetsNs, offsetCount, 0.95) / 1_000_000.0 : 0.0;

        report.offsetMaxMs = offsetCount > 0 ? offsetsNs[offsetCount - 1] / 1_000_000.0 : 0.0;

        final int late = windowLateCount;
        final int slip = windowSlipCount;
        final long halfSlotNs = outputPeriodNs / 2;
        // 容許的晚到不算數，不然緩衝會為了它們加回來
        final int allowed = windowSrcCount * lateAllowed() / EARLY_WINDOW_FRAMES;
        if (windowLateEvents > Math.max(LATE_LIMIT_PER_WINDOW, allowed)) {
            marginNs = Math.min(outputPeriodNs, marginNs + halfSlotNs);
            zeroLateWindows = 0;
        } else if (windowLateEvents <= allowed) {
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
        report.held = windowHeldCount;
        report.skipped = windowSkippedCount;
        report.marginMs = marginNs / 1_000_000.0;
        reportReady = true;

        windowStartNs = nowNs;
        windowSrcCount = 0;
        windowLateCount = 0;
        windowLateEvents = 0;
        windowSlipCount = 0;
        windowHeldCount = 0;
        windowSkippedCount = 0;
        gapCount = 0;
        offsetCount = 0;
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
