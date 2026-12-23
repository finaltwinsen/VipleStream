package com.limelight.binding.audio;

/**
 * §REVIEW-1223 R8 L5：AudioTrack 重建失敗之後的重試節奏（純邏輯）。原本失敗一次就再也不試，這一場之後都沒有聲音。
 * 重建在播放執行緒上做，失敗會卡一下，所以要限制頻率。只在播放執行緒上用。
 */
final class TrackRetry {
    static final long INTERVAL_MS = 1_000;
    /** 失敗這麼多次才再記一行 log。 */
    static final int LOG_EVERY = 30;

    private int failures;
    private long nextAtMs;

    /** 現在可不可以試（還沒失敗過也算可以）。 */
    boolean due(long nowMs) {
        return failures == 0 || nowMs >= nextAtMs;
    }

    /** @return 這次失敗要不要記 log。 */
    boolean failed(long nowMs) {
        failures++;
        nextAtMs = nowMs + INTERVAL_MS;
        return failures == 1 || failures % LOG_EVERY == 0;
    }

    /** @return 之前失敗過幾次（0＝沒有）。 */
    int succeeded() {
        int before = failures;
        failures = 0;
        return before;
    }
}
