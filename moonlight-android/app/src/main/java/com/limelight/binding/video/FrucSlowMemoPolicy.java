package com.limelight.binding.video;

/**
 * §FRUC-SLOW：補幀太慢的裝置記憶規則（純邏輯，不碰 Android API，單元測試見 FrucSlowMemoPolicyTest）。
 *
 * <p>記住上次補不動的解析度與輸出張數：之後同樣或更重（像素數與張數都不低於上次）的設定直接
 * 不補幀、請主機送完整張數；較輕的仍可再試。記錄有期限，App 更新後版本代碼不同也不採用，
 * 使用者重新開關補幀設定時由呼叫端清掉。</p>
 */
final class FrucSlowMemoPolicy {
    /** 記錄有效期限：幾天後重新試一次。 */
    static final long VALID_MS = 3L * 24 * 60 * 60 * 1000L;

    private FrucSlowMemoPolicy() {
    }

    static boolean isFresh(long recordedAtMs, long nowMs) {
        return recordedAtMs > 0 && nowMs >= recordedAtMs && nowMs - recordedAtMs < VALID_MS;
    }

    static boolean versionMatches(int recordedVersionCode, int currentVersionCode) {
        return recordedVersionCode > 0 && recordedVersionCode == currentVersionCode;
    }

    static boolean blocks(int failedWidth, int failedHeight, int failedFps,
                          int width, int height, int fps) {
        if (failedWidth <= 0 || failedHeight <= 0 || failedFps <= 0
                || width <= 0 || height <= 0 || fps <= 0) {
            return false;
        }
        final long failedPixels = (long) failedWidth * failedHeight;
        final long pixels = (long) width * height;
        return pixels >= failedPixels && fps >= failedFps;
    }
}
