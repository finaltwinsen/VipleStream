package com.limelight.binding.video;

/**
 * §ANDROID-VSYNC-SPACE：不補幀、偏好低延遲時，決定每張影像的送出時間戳（純邏輯，不碰 Android API）。
 *
 * <p>以前一律用「現在」。到達只差幾毫秒的兩張落在同一次螢幕更新，系統只亮後面那張，而 app 自己的統計兩張都算有畫：
 * Pixel 9 串 120 fps 顯示 118，螢幕實際只亮 89 張，每四張少一張（12-27 用 SurfaceFlinger 統計量到）。</p>
 *
 * <p>改成跟前一張至少隔一次螢幕更新。最多多等一次更新；等的時間每張收回一點。落後超過一次更新就不等，不累積延遲。</p>
 *
 * <p>時間戳是「想在什麼時候亮」，系統在亮之前 leadNs 就取走影像，時間戳不晚於那次更新的都算到期。所以要從
 * 「現在＋leadNs」（最快能亮的時刻）算起；只從「現在」隔開的話，兩張仍然一起到期，完全沒有用（2.1.217 實測過）。</p>
 */
final class VsyncSpacer {
    /** 系統說的提前量帶有餘裕（Pixel 9 說 11.5 ms，實測 10 ms）：照抄會讓剛好趕上的那幾張白等一次更新。 */
    static final long DEADLINE_SLACK_NS = 1_500_000L;

    private long periodNs;
    private long leadNs;
    private long lastNs;
    private boolean hasLast;

    /** panelHz 是螢幕現在的更新率。串流比螢幕快時本來就要丟，隔開只會白等，所以不做。 */
    void setRates(float panelHz, int streamFps, long deadlineNs) {
        leadNs = Math.max(0L, FrucPresentPacer.presentLeadNs(0L, deadlineNs) - FrucPresentPacer.READY_SLACK_NS - DEADLINE_SLACK_NS);
        periodNs = panelHz > 1f && streamFps > 0 && streamFps <= panelHz * 1.02f ? (long) (1_000_000_000.0 / panelHz) : 0L;
    }

    long next(long nowNs) {
        if (periodNs <= 0L) {
            hasLast = false;
            return nowNs;
        }
        final long soonest = nowNs + leadNs;
        long ts = soonest;
        if (hasLast) {
            // 每張收回 1/32：來源跟螢幕的更新率差一點點時，等待才不會一直掛著
            final long spaced = lastNs + periodNs - periodNs / 32L;
            if (spaced > soonest && spaced - soonest <= periodNs) {
                ts = spaced;
            }
        }
        lastNs = ts;
        hasLast = true;
        return ts;
    }
}
