package com.limelight.utils;

/**
 * §FRUC-RATE（2026-12-04）：串流期間手機螢幕實際會用的更新率，以及送給主機的 clientRefreshRateX100。
 * 只放純計算、不碰 Android 類別，單元測試見 StreamRefreshRateTest。
 *
 * <p>為什麼要另外算：Android 15 起，系統對宣告為遊戲的 app（manifest 的 isGame／appCategory="game"）
 * 預設限 60 fps。SurfaceFlinger 把 60 換成目前面板更新率的約數，所以串流畫面出現之前，
 * Display.getRefreshRate() 在 90 Hz 面板回 45、120 Hz 回 60、144 Hz 回 48。串流 Surface 呼叫
 * setFrameRate() 之後，這一票的優先順序高於遊戲預設（android15-release 的
 * LayerHistory::partitionLayers：遊戲模式介入 &gt; setFrameRate &gt; 遊戲預設），面板與本 app 的上限都會跟著那一票。
 * 拿 onCreate 時讀到的 45 當上限，補幀再砍半，就只跟主機要 22 fps。
 *
 * <p>setFrameRate 蓋不過、真的會把畫面壓低的情況另外判斷：省電模式（render 上限 60）、使用者關掉高更新率
 * （peak_refresh_rate）、遊戲模式介入（讀值比遊戲預設還低）。
 */
public final class StreamRefreshRate {
    /** Build.VERSION_CODES.VANILLA_ICE_CREAM。compileSdk 34 沒有這個常數。 */
    public static final int SDK_ANDROID_15 = 35;

    /** 省電模式時系統給的 render 上限（DisplayModeDirector：Vote.forRenderFrameRates(0, 60)）。 */
    public static final float BATTERY_SAVER_MAX_HZ = 60f;

    /** 螢幕把補幀目標壓到這以下就不補幀。跟 Game 判斷 "Bogus refresh rate"（49 以下）用同一條線。 */
    public static final int MIN_INTERPOLATED_HZ = 50;

    // 遊戲預設的目標幀率（ro.surface_flinger.game_default_frame_rate_override 的預設值）
    private static final double GAME_DEFAULT_FPS = 60.0;
    // RefreshRateSelector 比較週期時的容差（MARGIN_FOR_PERIOD_CALCULATION，800 µs）
    private static final double PERIOD_MARGIN_S = 0.0008;
    // 面板回報的更新率常帶小數（60.000004、59.94），比大小時留 1 Hz
    private static final float HZ_TOLERANCE = 1f;

    private StreamRefreshRate() {}

    /** 算出來的更新率與原因（原因只給 log 用）。 */
    public static final class Result {
        public final float hz;
        public final String reason;

        Result(float hz, String reason) {
            this.hz = hz;
            this.reason = reason;
        }
    }

    /**
     * 面板跑在 panelHz 時，60 fps 的遊戲預設讓 app 看到的更新率。
     * 跟 SurfaceFlinger 一樣取「週期不短於 1/60 秒的最小倍數」：90 → 45、120 → 60、144 → 48、60 → 60。
     */
    public static float gameDefaultHz(float panelHz) {
        if (!(panelHz > 0f)) {
            return 0f;
        }
        int divisor = (int) Math.ceil(panelHz * (1.0 / GAME_DEFAULT_FPS - PERIOD_MARGIN_S));
        if (divisor < 1) {
            divisor = 1;
        }
        return panelHz / divisor;
    }

    /**
     * 使用者的高更新率設定換成上限。跟 DisplayModeDirector 相同：上限是 max(min_refresh_rate, peak_refresh_rate)，
     * peak 為 0（沒設）或無限大（要最高）時沒有上限。回傳 0 表示沒有上限。
     */
    public static float userPeakHz(float minSettingHz, float peakSettingHz) {
        if (!(peakSettingHz > 0f) || Float.isInfinite(peakSettingHz)) {
            return 0f;
        }
        if (Float.isInfinite(minSettingHz) || Float.isNaN(minSettingHz)) {
            return 0f;
        }
        return Math.max(minSettingHz, peakSettingHz);
    }

    /**
     * 串流畫面出現、setFrameRate 生效之後，這台螢幕實際會用的更新率。
     *
     * @param sdkInt     Build.VERSION.SDK_INT
     * @param selectedHz 挑好的顯示模式的更新率（串流 Surface 會投這一票）
     * @param panelHz    Display.getMode().getRefreshRate()：面板現在的實體更新率
     * @param appHz      Display.getRefreshRate()：本 app 現在被允許的更新率（含系統的限制）
     * @param powerSave  PowerManager.isPowerSaveMode()
     * @param userPeak   userPeakHz() 的結果，0＝沒有上限
     */
    public static Result expected(int sdkInt, float selectedHz, float panelHz, float appHz,
                                  boolean powerSave, float userPeak) {
        if (sdkInt < SDK_ANDROID_15) {
            // Android 14 以前沒有遊戲預設，照原本「目前更新率與選定模式取小」。省電模式之類的限制也由這裡反映。
            return new Result(Math.min(appHz, selectedHz), appHz < selectedHz ? "current" : "selected");
        }

        float hz = selectedHz;
        String reason = "selected";
        if (appHz > 0f && appHz < selectedHz - HZ_TOLERANCE) {
            if (appHz < gameDefaultHz(panelHz) - HZ_TOLERANCE) {
                // 比遊戲預設還低：遊戲模式介入之類，優先順序在 setFrameRate 之上，串流畫面也會被壓在這裡
                hz = appHz;
                reason = "locked";
            } else {
                // 讀值就是遊戲預設（或面板閒置）。串流 Surface 的 setFrameRate 會蓋過，不拿來當上限
                reason = "game-default";
            }
        }
        // 下面兩個上限只在面板現在沒有跑得比它快時才採信：跑得比它快就表示這台裝置沒有照這個值限制
        if (powerSave && hz > BATTERY_SAVER_MAX_HZ + HZ_TOLERANCE
                && panelHz <= BATTERY_SAVER_MAX_HZ + HZ_TOLERANCE) {
            hz = BATTERY_SAVER_MAX_HZ;
            reason = "battery-saver";
        }
        if (userPeak > 0f && hz > userPeak + HZ_TOLERANCE && panelHz <= userPeak + HZ_TOLERANCE) {
            hz = userPeak;
            reason = "user-peak";
        }
        return new Result(hz, reason);
    }

    /**
     * 螢幕（不是使用者的設定）把補幀目標壓到 MIN_INTERPOLATED_HZ 以下：補幀只會向主機要不到一半的幀率、畫面更抖，
     * 改成不補幀、直接要螢幕跑得到的幀率。
     */
    public static boolean tooSlowToInterpolate(int userFps, int displayHz) {
        return displayHz > 0 && displayHz < userFps && displayHz < MIN_INTERPOLATED_HZ;
    }

    /**
     * 送給主機的 clientRefreshRateX100。主機把它當成精確的擷取節拍（Windows 的 client_frame_rate_strict），
     * 不跟 maxFPS 比對；跟要求的幀率不一致時，60 fps 的串流會被擷取成 45 張再補重複畫面，或擷取成 120 張。
     * 只有跟要求的幀率差不到 0.3%（例如 59.94 配 60）才送螢幕更新率，其餘送要求的幀率。
     */
    public static int clientRefreshRateX100(int requestedFps, float displayHz) {
        if (requestedFps <= 0) {
            return displayX100(displayHz);
        }
        float ratio = displayHz / requestedFps;
        if (ratio > 0.997f && ratio < 1.003f) {
            return displayX100(displayHz);
        }
        return requestedFps * 100;
    }

    // 四捨五入：59.94f×100 在 float 是 5993.9998，截斷成 5993 主機就認不出 NTSC（它看 % 2997）
    private static int displayX100(float displayHz) {
        return Math.round(displayHz * 100);
    }
}
