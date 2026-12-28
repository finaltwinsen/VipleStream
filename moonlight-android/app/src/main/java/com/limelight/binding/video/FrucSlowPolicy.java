package com.limelight.binding.video;

/**
 * §FRUC-SLOW：Android 補幀跟不上時的純判斷（不碰 Android API，單元測試見 FrucSlowPolicyTest）。
 *
 * <p>看補幀實際吃得下幾張：每個樣本的真實畫面張數相對於主機送出的張數，以及這段時間有多少在等
 * GPU／空貼圖。暖機 {@link #WARMUP_MS} 毫秒後，連續 {@link #BAD_SECONDS} 個一秒樣本都同時
 * 低於張數比例門檻、又花掉足夠的等待時間才會判定太慢。</p>
 *
 * <p>只憑張數比例會把網路掉包、解碼器慢、主機送得少誤判成補幀太慢：那些情況畫面少，但 GPU
 * 沒有被補幀卡住；只憑等待時間也無法分辨主機送得少的低負載。兩者同時成立才算。主機每秒送的
 * 張數太低（例如只送 10 張）時不判斷；樣本跨越暖機、太短或太長（過場停頓、重連）時重設連續
 * 次數。</p>
 */
public final class FrucSlowPolicy {
    /** 開場這段時間不看，等 GPU 升頻與管線穩定。 */
    static final long WARMUP_MS = 5000L;
    /** FrucRenderer 每滿這麼久取一次樣本。 */
    static final long SAMPLE_MS = 1000L;
    /** 太短的樣本不當一秒；暫停後拉長的樣本也不拿來判斷。 */
    static final long MIN_SAMPLE_MS = 500L;
    static final long MAX_SAMPLE_MS = 2500L;
    /** 連續幾個壞的一秒樣本才停補。 */
    static final int BAD_SECONDS = 3;
    /** 真實畫面少於主機送出張數的這個比例就算吃得下太少。 */
    static final double MAX_REAL_PER_HOST = 0.80;
    /** 等 GPU 的時間佔這個樣本的比例達到門檻才算被 GPU 卡住。 */
    static final double MIN_GPU_WAIT_FRAC = 0.25;
    /** 主機送得比這慢就不判斷（低幀率內容不是補幀跟不上）。 */
    static final double MIN_HOST_FPS = 15.0;

    private boolean started;
    private boolean triggered;
    private long warmupUntilMs;
    private int badSeconds;

    private double lastRealFps;
    private double lastHostFps;
    private double lastRatio = 1.0;
    private long lastGpuWaitMs;
    private double lastGpuWaitFrac;
    private int lastRealFrames;
    private int lastHostFrames;
    private long lastElapsedMs;

    /** 開始一場補幀判斷；暖機從 nowMs 起算。 */
    public void begin(long nowMs) {
        started = true;
        triggered = false;
        warmupUntilMs = nowMs + WARMUP_MS;
        badSeconds = 0;
        clearLast();
    }

    public void reset() {
        started = false;
        triggered = false;
        warmupUntilMs = 0L;
        badSeconds = 0;
        clearLast();
    }

    private void clearLast() {
        lastRealFps = 0.0;
        lastHostFps = 0.0;
        lastRatio = 1.0;
        lastGpuWaitMs = 0L;
        lastGpuWaitFrac = 0.0;
        lastRealFrames = 0;
        lastHostFrames = 0;
        lastElapsedMs = 0L;
    }

    /**
     * 餵進一段時間的統計。回傳 true 表示連續壞樣本數剛好達標，呼叫端要停用補幀；同一場只回一次。
     *
     * @param startMs    樣本開始的單調時鐘（毫秒）
     * @param endMs      樣本結束的單調時鐘（毫秒）
     * @param realFrames 這段時間實際處理完的真實畫面張數
     * @param hostFrames 這段時間主機送出的張數（含自家丟掉、以主機幀號補回來的）
     * @param gpuWaitMs  這段時間等 GPU／空貼圖的毫秒數
     */
    public boolean sample(long startMs, long endMs, int realFrames, int hostFrames, long gpuWaitMs) {
        if (!started || triggered) {
            return false;
        }
        final long elapsedMs = endMs - startMs;
        lastElapsedMs = elapsedMs > 0 ? elapsedMs : 0L;
        lastRealFrames = Math.max(0, realFrames);
        lastHostFrames = Math.max(0, hostFrames);
        lastGpuWaitMs = Math.max(0L, gpuWaitMs);
        if (elapsedMs <= 0) {
            lastRealFps = 0.0;
            lastHostFps = 0.0;
            lastRatio = 1.0;
            lastGpuWaitFrac = 0.0;
            badSeconds = 0;
            return false;
        }
        lastRealFps = lastRealFrames * 1000.0 / elapsedMs;
        lastHostFps = lastHostFrames * 1000.0 / elapsedMs;
        lastRatio = lastHostFrames > 0 ? lastRealFrames / (double) lastHostFrames : 1.0;
        lastGpuWaitFrac = lastGpuWaitMs / (double) elapsedMs;

        final boolean judgeable = startMs >= warmupUntilMs
                && elapsedMs >= MIN_SAMPLE_MS && elapsedMs <= MAX_SAMPLE_MS
                && lastHostFrames > 0 && lastHostFps >= MIN_HOST_FPS;
        if (!judgeable) {
            badSeconds = 0;
            return false;
        }
        final boolean bad = lastRatio < MAX_REAL_PER_HOST && lastGpuWaitFrac >= MIN_GPU_WAIT_FRAC;
        if (!bad) {
            badSeconds = 0;
            return false;
        }
        if (++badSeconds < BAD_SECONDS) {
            return false;
        }
        triggered = true;
        return true;
    }

    public boolean isTriggered() {
        return triggered;
    }

    public int badSeconds() {
        return badSeconds;
    }

    public double lastRealFps() {
        return lastRealFps;
    }

    public double lastHostFps() {
        return lastHostFps;
    }

    public double lastRatio() {
        return lastRatio;
    }

    public long lastGpuWaitMs() {
        return lastGpuWaitMs;
    }

    public double lastGpuWaitFraction() {
        return lastGpuWaitFrac;
    }

    public int lastRealFrames() {
        return lastRealFrames;
    }

    public int lastHostFrames() {
        return lastHostFrames;
    }

    public long lastElapsedMs() {
        return lastElapsedMs;
    }
}
