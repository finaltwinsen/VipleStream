package com.limelight.binding.audio;

/**
 * §AUDIO-BACKLOG：決定積壓的聲音封包要播還是丟。
 *
 * 原本固定留 40 ms。行動網路常常停一下再一次來一大串，每次都切掉超過 40 ms 的部分，聲音就一直少一塊；
 * 而且切完又只剩 40 ms 可以墊，下一次停頓照樣斷。短時間內又滿一次就放寬上限，讓留下來的聲音墊住下一次停頓。
 * 平穩一陣子之後每次只收回一個封包，延遲慢慢回到原本的大小，不會一次少掉一段。
 *
 * 只在播放執行緒上使用。
 */
final class AudioBacklogPolicy {
    static final int MIN_LIMIT_MS = 40;
    static final int MAX_LIMIT_MS = 120;  // common-c 的佇列是 30 包（5 ms 一包＝150 ms），要留餘裕給下一串
    private static final int RAISE_STEP_MS = 20;
    private static final long SAME_BURST_MS = 500;     // 這麼近的丟包算同一串
    private static final long RAISE_WITHIN_MS = 10000; // 這段時間內又滿一次才放寬：偶發一次不必多背延遲
    private static final long CALM_MS = 30000;
    private static final long LOWER_EVERY_MS = 500;

    private final int packetMs;
    private int limitMs = MIN_LIMIT_MS;
    private boolean overflowed;
    private long lastOverflowAt;
    private long lastLoweredAt;
    private int previousPendingMs;
    private int burstMs;          // 最近 30 秒內最大的一串：網路還在一陣一陣就不收回，否則墊得住反而會被當成平穩
    private long burstAt;
    private boolean trimPending;  // 剛收回一個封包：接下來丟的那一包是收回造成的，不是又滿了

    AudioBacklogPolicy(int packetMs) {
        this.packetMs = Math.max(1, packetMs);
    }

    int limitMs() {
        return limitMs;
    }

    /** 這個封包要播回 true；要丟回 false。pendingMs 是它後面還排著多少。 */
    boolean shouldPlay(int pendingMs, long nowMs) {
        final int jumpMs = pendingMs - previousPendingMs + packetMs;
        previousPendingMs = pendingMs;
        if (jumpMs >= burstMs || nowMs - burstAt >= CALM_MS) {
            burstMs = jumpMs;
            burstAt = nowMs;
        }
        if (limitMs > Math.max(MIN_LIMIT_MS, burstMs + packetMs) && nowMs - lastOverflowAt >= CALM_MS && nowMs - lastLoweredAt >= LOWER_EVERY_MS) {
            limitMs = Math.max(MIN_LIMIT_MS, limitMs - packetMs);
            lastLoweredAt = nowMs;
            trimPending = true;
        }
        if (pendingMs < limitMs) {
            return true;
        }
        if (trimPending && pendingMs < limitMs + packetMs) {
            trimPending = false;
            return false;
        }
        trimPending = false;
        final boolean newBurst = !overflowed || nowMs - lastOverflowAt >= SAME_BURST_MS;
        if (newBurst && overflowed && nowMs - lastOverflowAt < RAISE_WITHIN_MS) {
            // 直接放到裝得下這一串，不要一次一階地丟好幾輪
            limitMs = Math.min(MAX_LIMIT_MS, Math.max(limitMs + RAISE_STEP_MS, pendingMs + packetMs));
        }
        overflowed = true;
        lastOverflowAt = nowMs;
        return pendingMs < limitMs;
    }
}
