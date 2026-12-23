package com.limelight.relay;

/**
 * 輪詢一台主機時的中繼查詢規則（每台一份）：什麼時候問中繼、答案可以沿用多久。間隔與桌面 client 的
 * computermanager.cpp 相同（kRelayLookupCacheOkMs 等三個）。
 *
 * <p>答案跟著 key 走：中繼網址、金鑰、這台裝置的網路，三個有一個變了就重問。主機那邊換了網路時，轉送失敗就不再用
 * 舊答案，轉送成功也最多沿用 {@link #LOOKUP_OK_MS}。
 */
public final class RelayPollState {
    static final long LOOKUP_OK_MS = 30000;
    static final long LOOKUP_FAIL_MS = 15000;
    static final long PROXY_INTERVAL_MS = 12000;

    private String key;                       // null＝沒有查過
    private RelayClient.LookupResult lookup;
    private long lookupAtMs;
    private boolean proxied;                  // 用這次查到的結果轉送成功過
    private long proxiedAtMs;

    /** 查詢之前先算好：查詢途中換了網路的話，結果記在舊的 key 底下，不會被拿來用。 */
    public static String key(int networkGeneration, String relayUrl, String relayPsk) {
        return networkGeneration + "|" + relayUrl + "|" + relayPsk;
    }

    /**
     * 直接連不到之後，這一輪要不要問中繼。原本不在線上或只走中繼的主機馬上問；原本直接連得到的，
     * 第二次連不到才問，不要因為漏了一次回應就把好好的直連主機改標成只能走中繼。
     */
    public static boolean shouldAsk(boolean wasOnlineDirectly, int failedRounds) {
        return !wasOnlineDirectly || failedRounds >= 1;
    }

    /** 還能沿用的查詢結果；null＝要重新查。failureCounts＝false 時不沿用「查不到」。 */
    public synchronized RelayClient.LookupResult cachedLookup(String key, long nowMs, boolean failureCounts) {
        if (!key.equals(this.key)) {
            return null;
        }
        if (!lookup.success && !failureCounts) {
            return null;
        }
        return nowMs - lookupAtMs < (lookup.success ? LOOKUP_OK_MS : LOOKUP_FAIL_MS) ? lookup : null;
    }

    public synchronized void lookedUp(String key, RelayClient.LookupResult result, long nowMs) {
        this.key = key;
        lookup = result;
        lookupAtMs = nowMs;
        proxied = false;  // 位址可能變了，下一次照常轉送
    }

    /** 剛剛才經中繼問到主機狀態，這一輪沿用就好。 */
    public synchronized boolean proxiedRecently(String key, long nowMs) {
        return key.equals(this.key) && proxied && nowMs - proxiedAtMs < PROXY_INTERVAL_MS;
    }

    /** 經中繼問到主機狀態了。 */
    public synchronized void proxied(long nowMs) {
        proxied = true;
        proxiedAtMs = nowMs;
    }

    /**
     * 查得到主機、但轉送失敗：當成查不到，隔一段時間再問。整個忘掉的話每一輪都會查詢加轉送兩次；主機一直拒絕這支手機時
     * 會沒完沒了。判離線之前本來就會重問（failureCounts＝false），偶爾失敗一次不會閃成離線。
     */
    public synchronized void proxyFailed(String key, long nowMs) {
        lookedUp(key, new RelayClient.LookupResult(), nowMs);
    }

    /** 忘掉查過的東西：使用者叫醒主機，或配對狀態變了。 */
    public synchronized void clear() {
        key = null;
        proxied = false;
    }
}
