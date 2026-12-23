package com.limelight.binding.video;

/**
 * §REVIEW-1224 P8-1：畫面沒有變（主機重送同一張）或信心不足時，補出來的那一張就是螢幕上正在顯示的上一張，
 * 不必再算、再送一次。連續好幾張都這樣才開始略過：遊戲幀率低於串流幀率時，每幾張就夾一張一樣的，
 * 只略過那一張會讓 GPU 負載忽高忽低、時脈往下掉，會動的那幾張反而趕不上。
 */
final class FrucStillGate {
    static final int STILL_FRAMES = 4;
    /** 剛開始動的那一小段，螢幕可能還沒回到原本的更新率。 */
    private static final long SETTLE_NS = 3_000_000_000L;

    private int run;
    private volatile long lastSkipNs = Long.MIN_VALUE;

    /**
     * 每張真實畫面呼叫一次。
     *
     * @param repeat 這一張補出來會等於上一張
     * @return 補幀那幾格不必算也不必送
     */
    boolean onFrame(boolean repeat) {
        run = repeat ? Math.min(run + 1, STILL_FRAMES) : 0;
        return run >= STILL_FRAMES;
    }

    void noteSkipped(long nowNs) {
        lastSkipNs = nowNs;
    }

    /** 正在略過，或剛停止略過不久。可以在別的執行緒呼叫。 */
    boolean recentlySkipped(long nowNs) {
        final long last = lastSkipNs;
        return last != Long.MIN_VALUE && nowNs - last < SETTLE_NS;
    }
}
