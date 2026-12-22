package com.limelight.binding.video;

/**
 * §FRUC-ANDROID-PRESENTER：依「畫好的時候已經趕不上排定時間」的比例，調整要多排多少提前量。
 *
 * <p>提前量是用平均時間估的，GPU 降頻或同時有別的工作時會不夠，影像就被系統跳過；一律排得很寬又會白白增加延遲。
 * 每 240 張看一次：超過 2% 就加 1 ms（最多 8 ms），連續三次不到 0.5% 才退 0.5 ms。</p>
 */
final class FrucLeadTuner {
    static final int WINDOW = 240;
    static final long STEP_UP_NS = 1_000_000L;
    static final long STEP_DOWN_NS = 500_000L;
    static final long MAX_NS = 8_000_000L;
    static final int GOOD_WINDOWS = 3;

    private int seen = 0;
    private int late = 0;
    private int good = 0;
    private volatile long extra = 2_000_000L;  // 開場先留一點，好的話自己會退

    void note(boolean isLate) {
        if (isLate) {
            late++;
        }
        if (++seen < WINDOW) {
            return;
        }
        final double frac = late / (double) seen;
        seen = 0;
        late = 0;
        if (frac > 0.02) {
            good = 0;
            extra = Math.min(MAX_NS, extra + STEP_UP_NS);
        } else if (frac < 0.005) {
            if (++good >= GOOD_WINDOWS) {
                good = 0;
                extra = Math.max(0L, extra - STEP_DOWN_NS);
            }
        } else {
            good = 0;
        }
    }

    long extraNs() {
        return extra;
    }
}
