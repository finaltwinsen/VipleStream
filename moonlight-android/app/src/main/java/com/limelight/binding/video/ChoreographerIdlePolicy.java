package com.limelight.binding.video;

/**
 * §PERF-ANDROID：平衡節拍用 Choreographer 每格 vsync 送出佇列裡的影像；沒有影像時原本也每格都被叫醒。
 * 連續沒有待送影像達 IDLE_NS 就停掉下一次回呼，有新影像或解碼器復原時再重新排；活動中的串流照舊每格排。
 * 不碰 Android API，單元測試直接跑。
 */
final class ChoreographerIdlePolicy {
    static final long IDLE_NS = 1_000_000_000L;

    private boolean idle;
    private boolean stopped;
    private long idleSinceNs;

    void reset() {
        idle = false;
        stopped = false;
        idleSinceNs = 0L;
    }

    /**
     * 每次 Choreographer 回呼結束時呼叫。
     *
     * @param hasPendingFrames 佇列裡還有等著送出的輸出緩衝
     * @param nowNs            System.nanoTime()
     * @return true＝這一格之後不要再排下一次回呼
     */
    boolean shouldStop(boolean hasPendingFrames, long nowNs) {
        if (hasPendingFrames) {
            idle = false;
            stopped = false;
            return false;
        }
        if (stopped) {
            return true;
        }
        if (!idle) {
            idle = true;
            idleSinceNs = nowNs;
            return false;
        }
        if (nowNs - idleSinceNs >= IDLE_NS) {
            stopped = true;
            return true;
        }
        return false;
    }
}
