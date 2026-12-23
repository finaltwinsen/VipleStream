package com.limelight.binding.video;

import android.view.Surface;

/**
 * VipleStream — abstract interface for FRUC (frame interpolation) backends.
 *
 * <p>Introduced as part of the §I Vulkan migration (see docs/TODO.md):
 * the existing GLES 3.1 compute-shader implementation lives behind this
 * interface as {@link FrucRenderer} (backendName = "gles"), and Phase B+
 * grow a Vulkan-based sibling alongside. {@code MediaCodecDecoderRenderer}
 * holds a reference of this type so it can swap implementations without
 * structural change.</p>
 *
 * <p>Method contract is intentionally identical to the original
 * {@code FrucRenderer} public surface — this commit is a pure refactor,
 * no behavior change.</p>
 */
public interface IFrucBackend {

    /** Quality preset (0 = Quality, 1 = Balanced, 2 = Performance). */
    void setQualityLevel(int level);

    /** Hint that the network is currently degraded; backend may skip work
     *  for late frames so the user gets the real frame promptly. */
    void setConnectionPoor(boolean poor);

    /**
     * Initialize the backend, attach to {@code displaySurface}, and return
     * the {@link Surface} that should be handed to {@code MediaCodec} as
     * its decoder output. Returns {@code null} on init failure — caller
     * MUST treat that as "FRUC unavailable, fall back".
     */
    Surface initialize(Surface displaySurface, int w, int h);

    boolean isInitialized();

    /**
     * Called from the MediaCodec output thread after a decoded frame has
     * been released into the input Surface chain. The backend reads,
     * processes, and presents.
     *
     * @return {@code true} if an interpolated frame was actually produced
     *         and presented (purely for stats/log usage).
     */
    boolean onFrameAvailable();

    /** Release all GPU / window resources. Idempotent. */
    void destroy();

    // ---------- stats for perf overlay / fruc_log.txt ----------

    int getInterpolatedCount();
    float getOutputFps();

    /**
     * Short identifier of the backend (e.g. {@code "gles"}, {@code "vulkan"}).
     * Used in logcat tags and perf overlay so it's unambiguous which path
     * actually ran for a given streaming session.
     */
    String backendName();

    /**
     * §D3：現在是不是正在用主機的向量補幀（效能視窗標示用）。還在等第一張向量、或已經停補時是 false。
     */
    default boolean isServerAssistedActive() {
        return false;
    }

    /**
     * §REVIEW-1224 P8-1：現在（或剛才）畫面沒有變，補幀那幾格沒有送。系統這時可能把螢幕更新率放低，
     * 讀到的值不代表跟不上。可以在別的執行緒呼叫。
     */
    default boolean isShowingStill() {
        return false;
    }

    /**
     * §DISP-RATE-WATCH：串流中主機幀率被改掉（螢幕實際更新率比開場預期低）。輸出節拍照新的幀率算；
     * 沒有自己節拍的後端不用處理。
     */
    default void onSourceFrameRateChanged(int fps) {}

    /**
     * §FRUC-3X-HOSTFPS：補幀後端自己請主機改了幀率（三倍降成兩倍、升回、停補改全幀；ratio 1＝不補幀）。
     * 解碼端的出幀節拍與螢幕更新率監看都要跟著改，否則會照舊的幀率丟掉多出來的影像。在繪製執行緒呼叫。
     */
    interface HostFpsListener {
        void onHostFpsRequested(int hostFps, int ratio);
    }

    /**
     * 補幀中途停了，要告訴使用者。
     * 在繪製執行緒或連線執行緒呼叫。
     */
    interface StopListener {
        void onInterpolationStopped(FrucSession.Reason reason);
    }
}
