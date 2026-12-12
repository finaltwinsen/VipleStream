package com.limelight.binding.video;

/**
 * §PERF-1212：2D 串流每 10 秒一次的效能視窗統計。
 *
 * <p>只用 Java 基本型別，不碰 Android API，可直接在 JVM 單元測試（app/src/test）跑。
 * MediaCodecDecoderRenderer 在 {@code perfLock} 內呼叫，所以這裡不再另外加鎖。
 *
 * <p>為什麼 fps 的分子只算「不重複的影格」：輸出端每釋放一張 buffer 就記一次，但同一張
 * 影格可能被重送（IDR 的 CSD／slice 分多次送、主機重送）或在節拍器佇列裡重複出現；
 * 這些重複幀若一起算進 fps，144 Hz 的手機會出現 189 fps 這種高於更新率的矛盾數字。
 * 重複幀另外計數（dup），pacer 丟掉的 buffer 也另外計數（pacerDrop）。
 *
 * <p>分母用「視窗起點到最後一張實際送出的影格」的實測時間，而不是名目上的 10 秒或
 * 摘要當下的時間：視窗被截短時名目 10 秒會把 fps 算高，畫面停住後才產出摘要則會算低。
 */
public final class PerfWindowStats {
    /** 預設視窗長度（毫秒）。 */
    public static final long DEFAULT_WINDOW_MS = 10000;

    private long windowStartMs;
    private long lastFrameMs;
    private int renderedFrames;
    private int uniqueFrames;
    private int duplicateFrames;
    private int pacerDrops;
    private int lastFrameNumber;

    /** 開新視窗（串流開始或每次摘要之後）。 */
    public void begin(long nowMs) {
        windowStartMs = nowMs;
        lastFrameMs = 0;
        renderedFrames = 0;
        uniqueFrames = 0;
        duplicateFrames = 0;
        pacerDrops = 0;
        lastFrameNumber = 0;
    }

    public boolean started() {
        return windowStartMs != 0;
    }

    public long windowStartMs() {
        return windowStartMs;
    }

    /**
     * 一張輸出緩衝區真的送去顯示。
     *
     * @param frameNumber 這張影格在串流裡的編號；0 或負數代表查不到（算一張，不做重複判定）。
     * @param nowMs       {@code SystemClock.uptimeMillis()}。
     */
    public void onFramePresented(int frameNumber, long nowMs) {
        if (windowStartMs == 0) {
            windowStartMs = nowMs;
        }
        renderedFrames++;
        if (frameNumber > 0 && frameNumber == lastFrameNumber) {
            duplicateFrames++;
        }
        else {
            uniqueFrames++;
        }
        if (frameNumber > 0) {
            lastFrameNumber = frameNumber;
        }
        lastFrameMs = nowMs;
    }

    /** 節拍器／佇列為了跟上下一次 vsync 而丟掉的輸出緩衝區（沒有送去顯示）。 */
    public void onPacerDrop() {
        pacerDrops++;
    }

    /**
     * 取出這一窗的統計並歸零。呼叫端要保留 {@code nowMs} 當下一窗的起點。
     */
    public Snapshot snapshot(long nowMs) {
        final long endMs = lastFrameMs > windowStartMs ? lastFrameMs : nowMs;
        long elapsedMs = endMs - windowStartMs;
        if (elapsedMs <= 0) {
            elapsedMs = DEFAULT_WINDOW_MS;
        }
        Snapshot s = new Snapshot(uniqueFrames, renderedFrames, duplicateFrames, pacerDrops, elapsedMs);
        begin(nowMs);
        return s;
    }

    /** 一次摘要的唯讀結果。 */
    public static final class Snapshot {
        public final int uniqueFrames;
        public final int renderedFrames;
        public final int duplicateFrames;
        public final int pacerDrops;
        public final long elapsedMs;

        Snapshot(int uniqueFrames, int renderedFrames, int duplicateFrames, int pacerDrops, long elapsedMs) {
            this.uniqueFrames = uniqueFrames;
            this.renderedFrames = renderedFrames;
            this.duplicateFrames = duplicateFrames;
            this.pacerDrops = pacerDrops;
            this.elapsedMs = elapsedMs;
        }

        /** 不重複影格除以實測視窗長度。 */
        public double fps() {
            return uniqueFrames * 1000.0 / elapsedMs;
        }

        /** 所有送出（含重複）的影格率，只看得出輸出端實際做了多少事。 */
        public double renderedFps() {
            return renderedFrames * 1000.0 / elapsedMs;
        }
    }
}
