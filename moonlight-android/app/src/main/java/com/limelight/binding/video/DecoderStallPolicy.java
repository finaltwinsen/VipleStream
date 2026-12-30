package com.limelight.binding.video;

/**
 * §DEC-STALL：硬體解碼器收了畫面卻不再吐出畫面、也不丟例外時，判斷該不該重啟它。
 *
 * 為什麼需要：Amlogic 電視的 H.264 解碼器會無聲停擺（2026-12-30 的匿名 log：網路與主機都正常，
 * 畫面停 67 秒到使用者自己離開）。原本的復原只認例外，這種情況永遠不會觸發。
 *
 * 送幀執行緒呼叫 onQueued／shouldRecover，輸出執行緒呼叫 onOutput，復原完成後呼叫 onRecovered。
 */
final class DecoderStallPolicy {
    /** 有畫面輸出過之後，送進去的畫面多久沒有任何輸出算停擺。解碼慢的裝置每張也只要幾十毫秒。 */
    static final long STALL_MS = 1500;
    /** 剛開始或剛重啟：第一張要等 IDR 與解碼器暖機，放寬。 */
    static final long STARTUP_MS = 4000;
    /** 連續重啟都救不回來時，之後每隔這麼久才再試一次。 */
    static final long BACKOFF_MS = 15000;
    static final int QUICK_TRIES = 3;
    /** 只送一兩張就沒下文（主機暫停送）不算。 */
    static final int MIN_QUEUED = 3;

    private boolean hadOutput;
    private int queued;
    private long firstQueuedMs;
    private int tries;
    private long stalledSinceMs = -1;

    synchronized void onQueued(long nowMs) {
        if (queued++ == 0) {
            firstQueuedMs = nowMs;
        }
    }

    /** 有畫面輸出。剛從停擺恢復時回傳總共停了多久（毫秒），平常回 -1。 */
    synchronized long onOutput(long nowMs) {
        hadOutput = true;
        queued = 0;
        tries = 0;
        if (stalledSinceMs < 0) {
            return -1;
        }
        final long stalled = nowMs - stalledSinceMs;
        stalledSinceMs = -1;
        return stalled;
    }

    /** 該重啟就回傳這是連續第幾次（從 1 起），不用就回 0。回非 0 之後要等 onRecovered 才會再判。 */
    synchronized int shouldRecover(long nowMs) {
        if (queued < MIN_QUEUED) {
            return 0;
        }
        final long limit = tries >= QUICK_TRIES ? BACKOFF_MS : hadOutput ? STALL_MS : STARTUP_MS;
        if (nowMs - firstQueuedMs < limit) {
            return 0;
        }
        if (stalledSinceMs < 0) {
            stalledSinceMs = firstQueuedMs;
        }
        queued = 0;
        return ++tries;
    }

    synchronized void onRecovered() {
        hadOutput = false;
        queued = 0;
    }

    synchronized long waitedMs(long nowMs) {
        return stalledSinceMs < 0 ? 0 : nowMs - stalledSinceMs;
    }
}
