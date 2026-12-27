package com.limelight.binding.video;

/**
 * §ANDROID-VSYNC-SPACE：不補幀、偏好低延遲時，決定每張影像的送出時間戳（純邏輯，不碰 Android API）。
 *
 * <p>以前一律用「現在」。到達只差幾毫秒的兩張落在同一次螢幕更新，系統只亮後面那張，而 app 自己的統計兩張都算有畫：
 * Pixel 9 串 120 fps 顯示 118，螢幕實際只亮 89 張，每四張少一張（12-27 用 SurfaceFlinger 統計量到）。</p>
 *
 * <p>改成跟前一張至少隔一次螢幕更新。最多多等一次更新；等的時間每張收回一點。落後超過一次更新就回到「現在」，
 * 不累積延遲。隔開的張數不受影響，仍是到了就送。</p>
 */
final class VsyncSpacer {
    private long periodNs;
    private long lastNs;
    private boolean hasLast;

    /** panelHz 是螢幕現在的更新率。串流比螢幕快時本來就要丟，隔開只會白等，所以不做。 */
    void setRates(float panelHz, int streamFps) {
        periodNs = panelHz > 1f && streamFps > 0 && streamFps <= panelHz * 1.02f ? (long) (1_000_000_000.0 / panelHz) : 0L;
    }

    long next(long nowNs) {
        long ts = nowNs;
        if (hasLast && periodNs > 0L) {
            // 每張收回 1/32：來源跟螢幕的更新率差一點點時，等待才不會一直掛著
            final long spaced = lastNs + periodNs - periodNs / 32L;
            if (spaced > nowNs && spaced - nowNs <= periodNs) {
                ts = spaced;
            }
        }
        lastNs = ts;
        hasLast = true;
        return ts;
    }
}
