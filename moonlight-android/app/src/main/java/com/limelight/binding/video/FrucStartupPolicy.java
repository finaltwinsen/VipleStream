package com.limelight.binding.video;

/**
 * §FRUC-FULLFPS-ANDROID（2026-12-14）：補幀起不來時，向主機要全幀而不是一半。
 *
 * <p>Game.onCreate 在送 /launch 之前就把幀率砍半（補幀把它加倍顯示回去），但補幀真正建立是在
 * MediaCodecDecoderRenderer 設定解碼器的時候，那時 /launch 早已送出。12-13 模擬器實測：
 * SwiftShader 只有 GLES 3.0，GLES 補幀的 {@code #version 310 es} 編不過，結果是「主機只送一半、
 * 也沒有補幀」（90 Hz 設定只剩 45 fps）。做法跟 Qt 的 §FRUC-444-FULLFPS 一樣：補不了就請主機送完整幀率。
 *
 * <p>兩層：
 * <ol>
 *   <li>送 /launch 之前：裝置宣告的 GLES 版本不到 3.1、這一場又不會先試 Vulkan 後端時，補幀確定起不來，
 *       這一場直接關補幀、要全幀（{@link #preLaunchBlocker}）。</li>
 *   <li>送 /launch 之後才失敗（shader 編譯、EGL、Vulkan 建立失敗等）：串流起來時用 0x5504 FPS change
 *       請主機改送全幀（{@link #runtimeFullFps}）。這一場之後解碼器重設也不再試補幀，以免主機已經送全幀
 *       又被補成兩倍。</li>
 * </ol>
 * 12-14 實測第二層只救得了一半：host 收到 FPS change 後把編碼節拍改成 60，但 NVENC 的擷取節拍還是 /launch 的 30，
 * 結果是 60 fps 裡一半是重複幀（sunshine.log 的 [VIPLE-CAP] copied=300 dup=300）。所以第二層失敗時另外記下來
 * （FrucFailureMemo，綁 app 版本與 GLES 版本），下一場由第一層直接要全幀。
 * 只放純計算、不碰 Android 類別，單元測試見 FrucStartupPolicyTest。
 */
public final class FrucStartupPolicy {
    /** GLES 補幀的 compute shader 是 {@code #version 310 es}：要 OpenGL ES 3.1（reqGlEsVersion 的編碼是 major&lt;&lt;16 | minor）。 */
    public static final int MIN_GLES_VERSION = 0x30001;

    /** 主機接受的 FPS change 範圍（Sunshine stream.cpp 的 IDX_FPS_CHANGE：10～360）。 */
    public static final int MIN_FPS_CHANGE = 10;
    public static final int MAX_FPS_CHANGE = 360;

    private FrucStartupPolicy() {
    }

    /**
     * 送 /launch 之前判斷補幀是不是確定起不來。
     *
     * @param reqGlEsVersion ConfigurationInfo.reqGlEsVersion（0 表示讀不到，當成不知道、不擋）
     * @param vulkanWillBeTried 這一場會先試 Vulkan 後端（設定勾選或 vkprobe 覆寫，且沒有 SIGSEGV canary）
     * @param probeSkipped 偵錯用：跳過這一層（用來在 GLES 3.0 的模擬器上驗第二層）
     * @param failedEarlier 這個 app 版本、同樣的 GLES 版本下，之前的場次補幀在 /launch 之後建立失敗過
     * @return 起不來的原因（給 log 用）；可以試時回 null
     */
    public static String preLaunchBlocker(int reqGlEsVersion, boolean vulkanWillBeTried, boolean probeSkipped,
                                          boolean failedEarlier) {
        if (probeSkipped) {
            return null;
        }
        if (failedEarlier) {
            return "interpolation failed to start in an earlier session with this app version";
        }
        if (vulkanWillBeTried || reqGlEsVersion <= 0) {
            return null;
        }
        if (reqGlEsVersion < MIN_GLES_VERSION) {
            return "device OpenGL ES " + (reqGlEsVersion >>> 16) + "." + (reqGlEsVersion & 0xffff)
                    + " is below the 3.1 the GLES interpolation shaders need";
        }
        return null;
    }

    /**
     * 補幀在 /launch 之後才失敗時，要請主機改送多少 fps。
     *
     * @param frucRequested 這一場要了補幀（偏好開著，且沒被第一層關掉）
     * @param frucStarted 補幀真的建立了
     * @param requestedFps /launch 時向主機要的幀率（已砍半的值）
     * @param fullFps 不補幀時應該要的幀率（補幀的輸出幀率）
     * @return 要送的 fps；不需要改時回 0
     */
    public static int runtimeFullFps(boolean frucRequested, boolean frucStarted, int requestedFps, int fullFps) {
        if (!frucRequested || frucStarted) {
            return 0;
        }
        if (fullFps <= requestedFps) {
            return 0;
        }
        if (fullFps < MIN_FPS_CHANGE || fullFps > MAX_FPS_CHANGE) {
            return 0;
        }
        return fullFps;
    }
}
