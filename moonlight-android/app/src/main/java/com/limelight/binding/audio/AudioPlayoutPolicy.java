package com.limelight.binding.audio;

/**
 * §AUDIO-PLAYOUT（Android）：網路停一下、聲音放完了才等到下一包，就會斷音。平常不加延遲；真的斷過一次之後，
 * 照那次停了多久先補一段靜音，讓後面的封包有時間排隊，同樣長的停頓下次就墊得住。很久沒再斷才一點一點還回去。
 * 規則跟桌面 client 的 playout_buffer.h 相同，只在播放執行緒上使用。
 */
final class AudioPlayoutPolicy {
    static final int MIN_GAP_MS = 30;     // 停不到這麼久的不管：一般抖動
    static final int SILENCE_MS = 500;    // 停超過這麼久＝主機本來就沒有聲音
    static final int MAX_TARGET_MS = 80;  // common-c 的佇列只有 150 ms，還要留位置給停頓後一次到齊的那一串
    static final int MARGIN_MS = 10;
    static final int HOPELESS_MS = MAX_TARGET_MS + 20;  // 停這麼久墊不住，多留只是多延遲
    static final long DECAY_AFTER_MS = 180000;
    static final int DECAY_STEP_MS = 20;
    static final int QUEUE_NEARLY_FULL_MS = 130;

    private final int packetMs;
    private int trackMs;        // AudioTrack 自己最多裝多少
    private boolean started;
    private long lastWrittenAt;
    private long playedOutAt;   // 已寫進去的聲音什麼時候放完（估計）
    private long lastTroubleAt;
    private int targetMs;
    private int underruns;

    AudioPlayoutPolicy(int packetMs, int trackMs) {
        this.packetMs = Math.max(1, packetMs);
        this.trackMs = Math.max(this.packetMs, trackMs);
    }

    /** 換了 AudioTrack：裡面是空的，等下一包重新起算，不當成斷音。 */
    void trackChanged(int newTrackMs) {
        trackMs = Math.max(packetMs, newTrackMs);
        started = false;
    }

    /** 寫一包之前呼叫，回傳要先補幾毫秒的靜音。pendingMs 是這一包後面還排著多少。 */
    int silenceBefore(int pendingMs, long nowMs) {
        if (!started) {
            return 0;
        }
        final long gap = nowMs - lastWrittenAt;
        if (gap >= MIN_GAP_MS && nowMs > playedOutAt) {
            if (gap < SILENCE_MS) {
                underruns++;
                if (gap <= HOPELESS_MS) {
                    targetMs = Math.min(MAX_TARGET_MS, Math.max(targetMs, (int) gap + MARGIN_MS));
                    lastTroubleAt = nowMs;
                }
            }
            return Math.max(0, targetMs - pendingMs);
        }
        if (targetMs != 0 && nowMs - lastTroubleAt >= DECAY_AFTER_MS) {
            targetMs = targetMs > DECAY_STEP_MS + MIN_GAP_MS ? targetMs - DECAY_STEP_MS : 0;
            lastTroubleAt = nowMs;
        }
        return 0;
    }

    /** 寫完之後呼叫（write 會等到寫得進去才回來）。writtenMs 含補的靜音。 */
    void written(int writtenMs, long nowMs) {
        playedOutAt = Math.min(nowMs + trackMs, Math.max(nowMs, playedOutAt) + writtenMs);
        lastWrittenAt = nowMs;
        started = true;
    }

    /** 給積壓規則看的量：刻意留的不算積壓，但佇列快滿時照實算，否則會整個被清掉。 */
    int excessMs(int pendingMs) {
        return pendingMs >= QUEUE_NEARLY_FULL_MS ? pendingMs : Math.max(0, pendingMs - targetMs);
    }

    int targetMs() {
        return targetMs;
    }

    int underruns() {
        return underruns;
    }
}
