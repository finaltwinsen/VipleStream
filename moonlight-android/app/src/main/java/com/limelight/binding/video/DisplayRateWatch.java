package com.limelight.binding.video;

/**
 * §DISP-RATE-WATCH（2026-12-18）：串流中螢幕實際的更新率比開場算好的輸出低時，請主機降幀率；回升後再恢復。
 *
 * 起因：小米平板（Android 16、144 Hz 面板）開場預期 144 Hz，串流中系統卻把這個 app 壓在 120 Hz。補幀照 144 fps 輸出，
 * 每秒 24 張補出來的影像被丟、而且丟的位置不平均，看起來就是跳格；不補幀時直接收 144 fps，pacer 每 10 秒丟 300 多張。
 * 開場前讀到的值不可靠（系統之後才套限制），所以改在串流中定期看，連續兩次低於輸出 90% 才動作（偶發的跳動不算）。
 *
 * 純邏輯、不碰 Android API，單元測試直接跑。呼叫端每 10 秒交一次讀值。
 */
public final class DisplayRateWatch {
    /** 連續幾次讀值低於（或回到）門檻才動作。 */
    static final int CONFIRM_SAMPLES = 2;
    /** 實際更新率低於輸出的這個比例才算跟不上（120 對 144 是 0.83）。 */
    static final float SLOW_RATIO = 0.9f;
    /** 回升判斷：螢幕更新率到原本輸出的這個比例以上才恢復。 */
    static final float RECOVER_RATIO = 0.95f;
    /** 向主機要的幀率下限；再低就不動，維持原狀。 */
    static final int MIN_HOST_FPS = 25;
    /** 一場最多調幾次，避免系統反覆切換更新率時來回改主機幀率。 */
    static final int MAX_CHANGES = 6;

    private int ratio;
    private int originalHostFps;
    private int hostFps;
    private int slowCount;
    private int recoverCount;
    private int changes;

    /**
     * @param hostFps       開場向主機要的幀率。
     * @param interpolating 補幀開著時輸出是主機幀率的兩倍。
     */
    public DisplayRateWatch(int hostFps, boolean interpolating) {
        this(hostFps, interpolating ? 2 : 1);
    }

    /**
     * §FRUC-SRV-3X：補幀輸出是主機幀率的 ratio 倍（兩倍 2、主機協力三倍 3；沒補幀 1）。
     *
     * @param hostFps 開場向主機要的幀率。
     * @param ratio   輸出倍率（>= 1）。
     */
    public DisplayRateWatch(int hostFps, int ratio) {
        this.ratio = ratio >= 1 ? ratio : 1;
        this.originalHostFps = Math.max(0, hostFps);
        this.hostFps = this.originalHostFps;
    }

    public synchronized int hostFps() { return hostFps; }

    public synchronized int outputFps() { return ratio * hostFps; }

    /**
     * §FRUC-3X-HOSTFPS：補幀倍率中途換了（三倍 ↔ 兩倍，或停補改收全幀＝1），主機幀率已改成 newHostFps。輸出幀率不變，只換基準；
     * 還原時要回到的主機幀率照新倍率換算。不算一次調整。
     */
    public synchronized void onRatioChanged(int newRatio, int newHostFps) {
        if (newRatio < 1 || newHostFps <= 0) {
            return;
        }
        originalHostFps = Math.max(newHostFps, originalOutputFps() / newRatio);
        ratio = newRatio;
        hostFps = newHostFps;
        slowCount = 0;
        recoverCount = 0;
    }

    private int originalOutputFps() { return ratio * originalHostFps; }

    /**
     * @param displayHz 這次讀到的螢幕更新率（Display.getRefreshRate()）。
     * @return 要改成的主機幀率；0＝不用改。
     */
    public synchronized int onSample(float displayHz) {
        if (originalHostFps <= 0 || !(displayHz > 1f) || changes >= MAX_CHANGES) {
            return 0;
        }
        final int output = outputFps();
        if (displayHz < output * SLOW_RATIO) {
            recoverCount = 0;
            if (++slowCount < CONFIRM_SAMPLES) {
                return 0;
            }
            slowCount = 0;
            final int displayFps = Math.round(displayHz);
            final int target = displayFps / ratio;
            if (target < MIN_HOST_FPS || target >= hostFps) {
                return 0;
            }
            hostFps = target;
            changes++;
            return target;
        }
        slowCount = 0;
        if (hostFps < originalHostFps && displayHz >= originalOutputFps() * RECOVER_RATIO) {
            if (++recoverCount < CONFIRM_SAMPLES) {
                return 0;
            }
            recoverCount = 0;
            hostFps = originalHostFps;
            changes++;
            return hostFps;
        }
        recoverCount = 0;
        return 0;
    }
}
