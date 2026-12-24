package com.limelight.binding.video;

/**
 * §FRUC-SRV-3X：主機協力補幀三倍的純邏輯（Android 端）。
 *
 * 規則刻意跟桌面版 moonlight-qt/app/streaming/frucsrvtriple.h 一致：
 * 倍率決定、主機幀率、warp 時間位置、呈現順序、降級門檻與遲滯。
 * 這一類不碰 Android API，單元測試見 FrucSrvTripleTest。
 */
public final class FrucSrvTriple {
    /** 主機最少要送的幀率（低於此值不用三倍）。 */
    public static final int kMinServerFps = 30;

    /** srv_warp shader 的 mode 值（跟 fruc_srv_warp.comp、桌面版 SrvWarp 相同）。 */
    public static final int MODE_INTERP = 0;           // 內插：上一張與這一張之間
    public static final int MODE_EXTRAP = 1;           // 外推：這一張往未來推
    public static final int MODE_REPEAT_PREVIOUS = 2;  // 信心不足（內插）：重複上一張
    public static final int MODE_REPEAT_CURRENT = 3;   // 信心不足（外推）：重複這一張

    /**
     * 3x 主機協力動態降級門檻。分母是主機每張的間隔：那段時間內要補完兩張（三倍）或一張（兩倍），做得完就不該降級。
     * 降級看兩張合計（100%），升回看補一張（45%），之間留遲滯。
     * 比桌面版（frucsrvtriple.h，75%／28%）寬：行動 GPU 忙到八成左右才會升頻，負載輕時同樣的工作量到的時間長五成
     * （Pixel 5 開場 18 ms、之後 12 ms；小米平板 40→120 順暢，但兩張合計在 16.5～22.5 ms 之間飄），
     * 門檻訂得低，跑得動的裝置會被判成太慢（2.1.134 用 50%，平板開場 3 秒就降級）。
     */
    public static final double kSrvDowngradeBudgetFrac = 1.00;
    public static final double kSrvUpgradeBudgetFrac = 0.45;
    public static final int kSrvDowngradeFrames = 30;
    /** 補幀整個停掉（改收全幀）的門檻，同一個分母。三倍要比降級的寬，太慢時才會先降成兩倍。 */
    public static final double kSrvAutoOffBudgetFrac = 0.60;
    public static final double kSrvAutoOffBudgetFracTriple = 1.20;

    public static double autoOffBudgetFrac(boolean triple) {
        return triple ? kSrvAutoOffBudgetFracTriple : kSrvAutoOffBudgetFrac;
    }

    /**
     * 請主機改幀率有兩個來源：補幀倍率改變（繪製執行緒）與螢幕更新率監看（收包執行緒）。「算出新幀率、套用、送出」
     * 要整段互斥，否則舊倍率算出的幀率會蓋掉新的，輸出就對不上。
     */
    static final Object HOST_FPS_LOCK = new Object();

    private FrucSrvTriple() {
    }

    /**
     * 依畫面目標幀率決定主動倍率：要求三倍但 uiFps / 3 &lt; 30（即低於 90 fps）時退回兩倍。
     * uiFps &lt;= 0（未知或測試）時尊重 tripleWanted 回 3。
     */
    public static int activeRatioForUiFps(int uiFps, boolean tripleWanted) {
        if (!tripleWanted) {
            return 2;
        }
        if (uiFps > 0 && uiFps / 3 < kMinServerFps) {
            return 2;
        }
        return 3;
    }

    /** 要求主機改送的幀率（畫面目標 fps ÷ ratio）。ratio 1＝不補幀，收全幀；上限是主機接受的 360。 */
    public static int serverFpsForRatio(int uiFps, int ratio) {
        if (uiFps <= 0) {
            return 0;
        }
        if (ratio <= 1) {
            return Math.min(uiFps, FrucStartupPolicy.MAX_FPS_CHANGE);
        }
        return ratio >= 3 ? uiFps / 3 : uiFps / 2;
    }

    /**
     * §FRUC-3X-HOSTFPS：補幀後端（重新）建立時，主機目前送的是目標幀率的幾分之一。
     * 開場是 1/3；中途降成兩倍後主機送 1/2，停補後送全幀，這時重建不可以又從三倍起算。
     */
    public static int hostRatioFor(int outputFps, int hostFps) {
        if (outputFps <= 0 || hostFps <= 0) {
            return 3;
        }
        if (outputFps * 2 < hostFps * 3) {
            return 1;
        }
        return outputFps * 2 < hostFps * 5 ? 2 : 3;
    }

    /** 降成兩倍後最多升回三倍幾次（主機換幀率要送一次關鍵幀）；用完就留在兩倍，輸出仍是目標幀率。 */
    public static final int kMaxTripleReturns = 3;

    /** 信心不足時要重複哪一張：內插重複上一張，外推重複這一張。 */
    public static int repeatMode(boolean extrapolate) {
        return extrapolate ? MODE_REPEAT_CURRENT : MODE_REPEAT_PREVIOUS;
    }

    public static final class WarpPass {
        public float t = 0.5f;
        public int mode = MODE_INTERP;
    }

    public static final class WarpPlan {
        public int count = 1;
        public final WarpPass[] pass = { new WarpPass(), new WarpPass() };
    }

    /**
     * 主機協力 srv_warp 每一張真實畫面的派送計畫：
     *   - 內插：3x 取 t=1/3、2/3；2x 或降級成 2x 取 t=1/2。
     *   - 外推：3x 取 +1/3、+2/3；2x 取 +1/2。
     *   - 信心不足（repeatMode != 0）：兩張補幀都套用同一個 repeatMode。
     *   - 首幀內插（firstFrame && !extrapolate）：沒有前一張可內插，維持直接拷貝（t=0、mode=Extrap）。
     */
    public static WarpPlan buildWarpPlan(boolean effectiveTriple, boolean extrapolate,
                                         boolean firstFrame, int repeatMode) {
        return buildWarpPlan(effectiveTriple, extrapolate, firstFrame, repeatMode, new WarpPlan());
    }

    /**
     * 同上前一組參數，但把結果填進呼叫端重複使用的 plan（每張真實畫面都呼叫，
     * 避免在繪製執行緒上每幀配置 WarpPlan 與它的 WarpPass）。
     */
    public static WarpPlan buildWarpPlan(boolean effectiveTriple, boolean extrapolate,
                                         boolean firstFrame, int repeatMode, WarpPlan plan) {
        final boolean firstInterpDirect = firstFrame && !extrapolate;
        final int mode = (repeatMode != 0)
                ? repeatMode
                : ((extrapolate || firstInterpDirect) ? MODE_EXTRAP : MODE_INTERP);

        if (effectiveTriple) {
            plan.count = 2;
            plan.pass[0].t = firstInterpDirect ? 0.0f : (1.0f / 3.0f);
            plan.pass[0].mode = mode;
            plan.pass[1].t = firstInterpDirect ? 0.0f : (2.0f / 3.0f);
            plan.pass[1].mode = mode;
        } else {
            plan.count = 1;
            plan.pass[0].t = firstInterpDirect ? 0.0f : 0.5f;
            plan.pass[0].mode = mode;
            // 清掉上一張三倍計畫留在第二格的數值，保持重用前後內容一致。
            plan.pass[1].t = 0.5f;
            plan.pass[1].mode = MODE_INTERP;
        }
        return plan;
    }

    public enum PresentSlot {
        Real,
        Interp1,
        Interp2,
    }

    public static final class PresentOrder {
        public int count = 1;
        public final PresentSlot[] order = {
                PresentSlot.Real, PresentSlot.Real, PresentSlot.Real
        };
    }

    /**
     * 呈現順序：
     *   - 內插：補幀在真幀之前（2x: Interp1 → Real；3x: Interp1 → Interp2 → Real）
     *   - 外推：真幀先出再接往未來外推的補幀（2x: Real → Interp1；3x: Real → Interp1 → Interp2）
     */
    public static PresentOrder buildPresentOrder(boolean dualPresent, boolean triplePresent,
                                                 boolean extrapolate) {
        return buildPresentOrder(dualPresent, triplePresent, extrapolate, new PresentOrder());
    }

    /**
     * 同上，把結果填進呼叫端重複使用的 ord（每張真實畫面都呼叫，不每幀配置 PresentOrder）。
     */
    public static PresentOrder buildPresentOrder(boolean dualPresent, boolean triplePresent,
                                                 boolean extrapolate, PresentOrder ord) {
        if (!dualPresent) {
            ord.count = 1;
            ord.order[0] = PresentSlot.Real;
            ord.order[1] = PresentSlot.Real;
            ord.order[2] = PresentSlot.Real;
            return ord;
        }
        if (triplePresent) {
            ord.count = 3;
            if (extrapolate) {
                ord.order[0] = PresentSlot.Real;
                ord.order[1] = PresentSlot.Interp1;
                ord.order[2] = PresentSlot.Interp2;
            } else {
                ord.order[0] = PresentSlot.Interp1;
                ord.order[1] = PresentSlot.Interp2;
                ord.order[2] = PresentSlot.Real;
            }
            return ord;
        }
        ord.count = 2;
        if (extrapolate) {
            ord.order[0] = PresentSlot.Real;
            ord.order[1] = PresentSlot.Interp1;
        } else {
            ord.order[0] = PresentSlot.Interp1;
            ord.order[1] = PresentSlot.Real;
        }
        ord.order[2] = PresentSlot.Real;
        return ord;
    }

    /** 輸出每幀預算（毫秒）。streamFps 是主機（真實畫面）幀率。 */
    public static double outputFrameBudgetMs(int streamFps, int ratio) {
        final int fps = streamFps > 0 ? streamFps : 60;
        final int r = ratio >= 1 ? ratio : 2;
        return 1000.0 / (double) (fps * r);
    }

    public static double downgradeThresholdMs(int streamFps) {
        return outputFrameBudgetMs(streamFps, 1) * kSrvDowngradeBudgetFrac;
    }

    public static double upgradeThresholdMs(int streamFps) {
        return outputFrameBudgetMs(streamFps, 1) * kSrvUpgradeBudgetFrac;
    }

    /**
     * §FRUC-PACE：升回三倍時等主機真的把幀率降下來。看到達間隔連兩張都比較接近新的，或等滿一秒就算到了。
     */
    public static final class ReturnSettle {
        static final long TIMEOUT_NS = 1_000_000_000L;
        private int oldFps;
        private long midNs;
        private long untilNs;
        private long lastNs;
        private int hits;

        public void begin(int fromFps, int toFps, long nowNs) {
            if (fromFps <= 0 || toFps <= 0 || toFps >= fromFps) {
                oldFps = 0;
                return;
            }
            oldFps = fromFps;
            midNs = (1_000_000_000L / fromFps + 1_000_000_000L / toFps) / 2;
            untilNs = nowNs + TIMEOUT_NS;
            lastNs = 0;
            hits = 0;
        }

        /** 每張來源畫面呼叫一次。回傳還在用的舊幀率；0＝已經換到新的（或沒有在等）。 */
        public int onArrival(long nowNs) {
            if (oldFps == 0) {
                return 0;
            }
            if (lastNs != 0 && nowNs - lastNs > midNs) {
                hits++;
            } else {
                hits = 0;
            }
            lastNs = nowNs;
            if (hits >= 2 || nowNs >= untilNs) {
                oldFps = 0;
            }
            return oldFps;
        }
    }

    public enum DowngradeAction {
        Keep,
        DowngradeToDual,
        UpgradeToTriple,
    }

    /** evaluateDowngrade 的計數狀態（對應桌面版傳參考的 aboveCount／belowCount）。 */
    public static final class DowngradeState {
        public int aboveCount;
        public int belowCount;
    }

    /**
     * 3x 主機協力動態降級判斷：
     *   - 未降級且平均值連續超過 downgradeThresholdMs，滿 kSrvDowngradeFrames 次降成兩倍。
     *   - 已降級、不在冷卻且平均值連續低於 upgradeThresholdMs，滿 upgradeFramesNeeded 次升回三倍。
     */
    public static DowngradeAction evaluateDowngrade(double meanWarpMs, int streamFps,
                                                    boolean currentlyDowngraded, boolean inCooldown,
                                                    int upgradeFramesNeeded, DowngradeState state) {
        final double downThresh = downgradeThresholdMs(streamFps);
        final double upThresh = upgradeThresholdMs(streamFps);

        if (!currentlyDowngraded && meanWarpMs > downThresh) {
            state.belowCount = 0;
            if (++state.aboveCount >= kSrvDowngradeFrames) {
                state.aboveCount = 0;
                return DowngradeAction.DowngradeToDual;
            }
            return DowngradeAction.Keep;
        }

        if (currentlyDowngraded && !inCooldown && meanWarpMs < upThresh) {
            state.aboveCount = 0;
            final int need = upgradeFramesNeeded > 0 ? upgradeFramesNeeded : 1;
            if (++state.belowCount >= need) {
                state.belowCount = 0;
                return DowngradeAction.UpgradeToTriple;
            }
            return DowngradeAction.Keep;
        }

        if (meanWarpMs <= downThresh) {
            state.aboveCount = 0;
        }
        if (meanWarpMs >= upThresh) {
            state.belowCount = 0;
        }
        return DowngradeAction.Keep;
    }
}
