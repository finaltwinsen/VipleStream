package com.limelight.preferences;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Build;
import android.preference.PreferenceManager;
import android.view.Display;

import com.limelight.binding.input.touch.TouchMode;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.utils.TouchScreenKind;

public class PreferenceConfiguration {
    public enum FormatOption {
        AUTO,
        FORCE_AV1,
        FORCE_HEVC,
        FORCE_H264,
        FORCE_PYROWAVE,
    };

    public enum AnalogStickForScrolling {
        NONE,
        RIGHT,
        LEFT
    }

    /**
     * VipleStream H Phase 2: app-list sort mode for the app picker.
     * Mirrors moonlight-qt's AppSortMode so the two clients behave the
     * same way against a Steam-auto-import-enabled Sunshine host.
     *
     *   DEFAULT  — host-supplied order (whatever Sunshine returned).
     *              Useful for users who curate apps.json by hand.
     *   RECENT   — by lastPlayed descending; never-played apps fall to
     *              the bottom alphabetically. The default — most users
     *              want their last game one tap away.
     *   PLAYTIME — by playtimeMinutes descending; favourite games top.
     *   NAME     — pure alphabetical, case-insensitive.
     *
     * Across ALL modes, manual (apps.json) entries — those with empty
     * `source` — sort before Steam-imported entries. So "Desktop" /
     * "Steam Big Picture" stay at the top even if the user picked
     * RECENT and last played a Steam game.
     */
    public enum AppSortMode {
        DEFAULT,
        RECENT,
        PLAYTIME,
        NAME
    }

    private static final String LEGACY_RES_FPS_PREF_STRING = "list_resolution_fps";
    private static final String LEGACY_ENABLE_51_SURROUND_PREF_STRING = "checkbox_51_surround";

    static final String RESOLUTION_PREF_STRING = "list_resolution";
    static final String FPS_PREF_STRING = "list_fps";
    static final String BITRATE_PREF_STRING = "seekbar_bitrate_kbps";
    private static final String BITRATE_PREF_OLD_STRING = "seekbar_bitrate";
    private static final String STRETCH_PREF_STRING = "checkbox_stretch_video";
    private static final String SOPS_PREF_STRING = "checkbox_enable_sops";
    private static final String DISABLE_TOASTS_PREF_STRING = "checkbox_disable_warnings";
    private static final String HOST_AUDIO_PREF_STRING = "checkbox_host_audio";
    private static final String DEADZONE_PREF_STRING = "seekbar_deadzone";
    private static final String OSC_OPACITY_PREF_STRING = "seekbar_osc_opacity";
    private static final String LANGUAGE_PREF_STRING = "list_languages";
    private static final String SMALL_ICONS_PREF_STRING = "checkbox_small_icon_mode";
    private static final String MULTI_CONTROLLER_PREF_STRING = "checkbox_multi_controller";
    static final String AUDIO_CONFIG_PREF_STRING = "list_audio_config";
    private static final String USB_DRIVER_PREF_SRING = "checkbox_usb_driver";
    private static final String VIDEO_FORMAT_PREF_STRING = "video_format";
    private static final String ONSCREEN_CONTROLLER_PREF_STRING = "checkbox_show_onscreen_controls";
    private static final String ONLY_L3_R3_PREF_STRING = "checkbox_only_show_L3R3";
    private static final String SHOW_GUIDE_BUTTON_PREF_STRING = "checkbox_show_guide_button";
    private static final String LEGACY_DISABLE_FRAME_DROP_PREF_STRING = "checkbox_disable_frame_drop";
    private static final String ENABLE_HDR_PREF_STRING = "checkbox_enable_hdr";
    private static final String ENABLE_FRUC_PREF_STRING = "checkbox_enable_fruc";
    private static final boolean DEFAULT_ENABLE_FRUC = false;
    // §FRUC-SRV-3X（2026-12-22）：三倍補幀（主機只送 1/3 幀率、每張補兩張）；預設兩倍。
    private static final String FRUC_SERVER_TRIPLE_PREF_STRING = "checkbox_fruc_server_triple";
    private static final boolean DEFAULT_FRUC_SERVER_TRIPLE = false;
    // 補幀設定的版本；2＝只剩「補幀」與「三倍」（一律用主機的向量）。見 migrateFrucPrefs()
    private static final String FRUC_PREFS_VERSION_PREF_STRING = "fruc_prefs_version";
    private static final int FRUC_PREFS_VERSION = 2;
    private static final String LEGACY_FRUC_SERVER_ASSIST_PREF_STRING = "checkbox_fruc_server_assist";
    private static final String LEGACY_FRUC_QUALITY_PREF_STRING = "list_fruc_quality";
    private static final String LEGACY_FRUC_BACKEND_VULKAN_PREF_STRING = "checkbox_fruc_backend_vulkan";
    // VipleStream editorial design variant toggle. false = Safe (quieter
    // editorial grid, smaller masthead), true = Bold (magazine-cover
    // energy, oversized display type). Mirrors the Qt-side
    // StreamingPreferences.designVariant.
    private static final String DESIGN_BOLD_PREF_STRING = "checkbox_design_bold";
    private static final boolean DEFAULT_DESIGN_BOLD = false;
    // §UI-DESKTOP-MODE（Android 版）：全域開關，點主機直接串流它的 Desktop，不進應用程式清單。預設關。
    private static final String DEFAULT_DESKTOP_MODE_PREF_STRING = "checkbox_default_desktop_mode";
    private static final boolean DEFAULT_DEFAULT_DESKTOP_MODE = false;
    // §Q MP-QUIC multipath transport
    private static final String ENABLE_MPQUIC_PREF_STRING = "checkbox_enable_mpquic";
    private static final boolean DEFAULT_ENABLE_MPQUIC = true;
    static final String MPQUIC_DEFAULT_MIGRATED_PREF_STRING = "mpquic_default_mig2309";
    private static final String MPQUIC_SCHEDULER_PREF_STRING = "list_mpquic_scheduler";
    private static final String DEFAULT_MPQUIC_SCHEDULER = "0";
    // §CELL-CAP：行動網路每場上限（MB 字串：200／500／1024，0＝不限），預設 500
    private static final String METERED_CAP_PREF_STRING = "list_cellular_cap";
    private static final String DEFAULT_METERED_CAP = "500";
    private static final String ENABLE_PIP_PREF_STRING = "checkbox_enable_pip";
    private static final String ENABLE_PERF_OVERLAY_STRING = "checkbox_enable_perf_overlay";
    private static final String BIND_ALL_USB_STRING = "checkbox_usb_bind_all";
    private static final String MOUSE_EMULATION_STRING = "checkbox_mouse_emulation";
    private static final String ANALOG_SCROLLING_PREF_STRING = "analog_scrolling";
    private static final String MOUSE_NAV_BUTTONS_STRING = "checkbox_mouse_nav_buttons";
    private static final String CAPTURE_SYSTEM_KEYS_STRING = "checkbox_capture_system_keys";
    static final String UNLOCK_FPS_STRING = "checkbox_unlock_fps";
    private static final String VIBRATE_OSC_PREF_STRING = "checkbox_vibrate_osc";
    private static final String VIBRATE_FALLBACK_PREF_STRING = "checkbox_vibrate_fallback";
    private static final String VIBRATE_FALLBACK_STRENGTH_PREF_STRING = "seekbar_vibrate_fallback_strength";
    private static final String FLIP_FACE_BUTTONS_PREF_STRING = "checkbox_flip_face_buttons";
    static final String TOUCH_MODE_PREF_STRING = "list_touch_mode";
    // 2.1.234 以前的「將觸控式螢幕作為觸控板使用」。見 migrateTouchMode()
    private static final String LEGACY_TOUCHSCREEN_TRACKPAD_PREF_STRING = "checkbox_touchscreen_trackpad";
    // 使用者自己選過觸控方式了（開場問的、串流中換的、或在設定裡改的）
    private static final String TOUCH_MODE_CHOSEN_PREF_STRING = "touch_mode_chosen";
    // §EXT-DISPLAY：預設關。接上 XR 眼鏡時 Game 會自己開；HDMI、DeX、無線投影維持畫在這台裝置上。
    private static final String EXTERNAL_DISPLAY_PREF_STRING = "checkbox_external_display";
    // §EXT-DISPLAY：取代上面的勾選框。舊值只用來遷移（勾過的人視為「一律」）。
    private static final String EXTERNAL_DISPLAY_MODE_PREF_STRING = "list_external_display_mode";
    private static final String EXTERNAL_DISPLAY_DIM_PREF_STRING = "checkbox_external_display_dim";
    // §VITURE-WARP：預設開。沒接眼鏡的裝置在設定頁拿掉，一般串流不讀它。
    private static final String GLASSES_TIMEWARP_PREF_STRING = "checkbox_glasses_timewarp";
    private static final boolean DEFAULT_EXTERNAL_DISPLAY = false;
    private static final boolean DEFAULT_EXTERNAL_DISPLAY_DIM = true;
    private static final boolean DEFAULT_GLASSES_TIMEWARP = true;
    private static final String LATENCY_TOAST_PREF_STRING = "checkbox_enable_post_stream_toast";
    private static final String FRAME_PACING_PREF_STRING = "frame_pacing";
    private static final String ABSOLUTE_MOUSE_MODE_PREF_STRING = "checkbox_absolute_mouse_mode";
    // §CLIENT-CURSOR：游標由這台裝置自己的指標顯示（預設開，桌面端同名設定預設也是開）
    private static final String CLIENT_CURSOR_PREF_STRING = "checkbox_client_cursor";
    private static final String ENABLE_AUDIO_FX_PREF_STRING = "checkbox_enable_audiofx";
    private static final String REDUCE_REFRESH_RATE_PREF_STRING = "checkbox_reduce_refresh_rate";
    private static final String FULL_RANGE_PREF_STRING = "checkbox_full_range";
    private static final String GAMEPAD_TOUCHPAD_AS_MOUSE_PREF_STRING = "checkbox_gamepad_touchpad_as_mouse";
    private static final String GAMEPAD_MOTION_SENSORS_PREF_STRING = "checkbox_gamepad_motion_sensors";
    private static final String GAMEPAD_MOTION_FALLBACK_PREF_STRING = "checkbox_gamepad_motion_fallback";
    private static final String RELAY_URL_PREF_STRING = "relay_url";
    private static final String RELAY_PSK_PREF_STRING = "relay_psk";

    // VipleStream §M.parity W4/W5/U7 (2026-05-20). Mirror three PC
    // (moonlight-qt) preferences that affect SDP / encoder negotiation
    // and resolution flexibility: packet MTU, 4:4:4 chroma opt-in, and
    // a free-form WxH escape hatch for the resolution dropdown.
    private static final String PACKET_SIZE_PREF_STRING = "seekbar_packet_size";
    private static final String ENABLE_YUV444_PREF_STRING = "checkbox_enable_yuv444";
    static final String CUSTOM_RESOLUTION_PREF_STRING = "text_custom_resolution";

    // VipleStream H Phase 2: app-list sort mode. Stored as the enum's
    // name() string ("DEFAULT" / "RECENT" / "PLAYTIME" / "NAME"). The
    // settings activity drives this via list_app_sort_mode in
    // preferences.xml.
    private static final String APP_SORT_MODE_PREF_STRING = "list_app_sort_mode";
    private static final String DEFAULT_APP_SORT_MODE = "RECENT";

    static final String DEFAULT_RESOLUTION = "1280x720";
    static final String DEFAULT_FPS = "60";
    private static final boolean DEFAULT_STRETCH = false;
    private static final boolean DEFAULT_SOPS = true;
    private static final boolean DEFAULT_DISABLE_TOASTS = false;
    private static final boolean DEFAULT_HOST_AUDIO = false;
    private static final int DEFAULT_DEADZONE = 7;
    private static final int DEFAULT_OPACITY = 90;
    public static final String DEFAULT_LANGUAGE = "default";
    private static final boolean DEFAULT_MULTI_CONTROLLER = true;
    private static final boolean DEFAULT_USB_DRIVER = true;
    private static final String DEFAULT_VIDEO_FORMAT = "auto";

    private static final boolean ONSCREEN_CONTROLLER_DEFAULT = false;
    private static final boolean ONLY_L3_R3_DEFAULT = false;
    private static final boolean SHOW_GUIDE_BUTTON_DEFAULT = true;
    private static final boolean DEFAULT_ENABLE_HDR = false;
    private static final boolean DEFAULT_ENABLE_PIP = false;
    private static final boolean DEFAULT_ENABLE_PERF_OVERLAY = false;
    private static final boolean DEFAULT_BIND_ALL_USB = false;
    private static final boolean DEFAULT_MOUSE_EMULATION = true;
    private static final String DEFAULT_ANALOG_STICK_FOR_SCROLLING = "right";
    private static final boolean DEFAULT_MOUSE_NAV_BUTTONS = false;
    private static final boolean DEFAULT_CAPTURE_SYSTEM_KEYS = true;
    private static final boolean DEFAULT_UNLOCK_FPS = false;
    private static final boolean DEFAULT_VIBRATE_OSC = true;
    private static final boolean DEFAULT_VIBRATE_FALLBACK = false;
    private static final int DEFAULT_VIBRATE_FALLBACK_STRENGTH = 100;
    private static final boolean DEFAULT_FLIP_FACE_BUTTONS = false;
    private static final String DEFAULT_AUDIO_CONFIG = "2"; // Stereo
    private static final boolean DEFAULT_LATENCY_TOAST = false;
    private static final String DEFAULT_FRAME_PACING = "latency";
    private static final boolean DEFAULT_ABSOLUTE_MOUSE_MODE = false;
    private static final boolean DEFAULT_CLIENT_CURSOR = true;  // §CLIENT-CURSOR
    private static final boolean DEFAULT_ENABLE_AUDIO_FX = false;
    private static final boolean DEFAULT_REDUCE_REFRESH_RATE = false;
    private static final boolean DEFAULT_FULL_RANGE = false;
    private static final boolean DEFAULT_GAMEPAD_TOUCHPAD_AS_MOUSE = false;
    private static final boolean DEFAULT_GAMEPAD_MOTION_SENSORS = true;
    private static final boolean DEFAULT_GAMEPAD_MOTION_FALLBACK = false;
    // VipleStream §M.parity W4/W5 defaults — 1392 matches the long-time
    // hardcoded value (1500-byte Ethernet MTU minus IP/UDP/ENet headers);
    // YUV444 stays opt-in to preserve current behaviour on mobile decoders
    // that do not advertise 4:4:4 profile support.
    private static final int DEFAULT_PACKET_SIZE = 1392;
    private static final boolean DEFAULT_ENABLE_YUV444 = false;

    public static final int FRAME_PACING_MIN_LATENCY = 0;
    public static final int FRAME_PACING_BALANCED = 1;
    public static final int FRAME_PACING_CAP_FPS = 2;
    public static final int FRAME_PACING_MAX_SMOOTHNESS = 3;

    public static final String RES_360P = "640x360";
    public static final String RES_480P = "854x480";
    public static final String RES_720P = "1280x720";
    public static final String RES_1080P = "1920x1080";
    public static final String RES_1440P = "2560x1440";
    public static final String RES_4K = "3840x2160";
    public static final String RES_NATIVE = "Native";
    // VipleStream §M.parity U7: sentinel value indicating the user wants
    // to use the value stored in CUSTOM_RESOLUTION_PREF_STRING instead of
    // a fixed dropdown option.
    public static final String RES_CUSTOM = "custom";

    public int width, height, fps;
    public int bitrate;
    public FormatOption videoFormat;
    public int deadzonePercentage;
    public int oscOpacity;
    public boolean stretchVideo, enableSops, playHostAudio, disableWarnings;
    public String language;
    public boolean smallIconMode, multiController, usbDriver, flipFaceButtons;
    public boolean onscreenController;
    public boolean onlyL3R3;
    public boolean showGuideButton;
    public boolean enableHdr;
    public boolean enableFruc;
    public boolean frucServerTriple;  // §FRUC-SRV-3X：三倍（只有 enableFruc 時才有意義）
    public boolean enableMpQuic;
    public int mpQuicScheduler;  // §Q-DUP：0=一次走一條（預設）、3=每條路同時送；舊的 1/2/4 讀取時歸 0
    public int meteredCapMb;  // §CELL-CAP：200／500（預設）／1024／0（不限）
    public boolean designBold; // false = Safe, true = Bold editorial
    public boolean defaultDesktopMode; // §UI-DESKTOP-MODE：點主機直接串流 Desktop
    public boolean enablePip;
    public boolean enablePerfOverlay;
    public boolean enableLatencyToast;
    public boolean bindAllUsb;
    public boolean mouseEmulation;
    public AnalogStickForScrolling analogStickForScrolling;
    public boolean mouseNavButtons;
    public boolean captureSystemKeys;
    public boolean unlockFps;
    public boolean vibrateOsc;
    public boolean vibrateFallbackToDevice;
    public int vibrateFallbackToDeviceStrength;
    public String touchMode;  // §TOUCH-MODE：TouchMode 的三個值之一
    public boolean touchscreenTrackpad;  // touchMode 是觸控板
    // §EXT-DISPLAY：沒讀到偏好時預設開啟。Game 還要真的找到外接顯示器才會改行為。
    /** 一律把畫面放到外接顯示器（模式「一律」，或 CLI／glasses_vr 強制）。 */
    public boolean externalDisplay;
    /** 接上 VITURE 眼鏡時自動開外接模式（模式「自動」）。 */
    public boolean externalDisplayAutoGlasses;
    public boolean externalDisplayDim;
    /** glasses_vr 轉頭時用最新姿態校正畫面。預設開。 */
    public boolean glassesTimewarp;
    public MoonBridge.AudioConfiguration audioConfiguration;
    public int framePacing;
    public boolean absoluteMouseMode;
    public boolean clientCursor;  // §CLIENT-CURSOR：這場要不要提 clientCursor=1（協商結果在 ConnectionContext）
    public boolean enableAudioFx;
    public boolean reduceRefreshRate;
    public boolean fullRange;
    public boolean gamepadMotionSensors;
    public boolean gamepadTouchpadAsMouse;
    public boolean gamepadMotionSensorsFallbackToDevice;
    public String relayUrl;
    public String relayPsk;
    public AppSortMode appSortMode;
    // VipleStream §M.parity W4/W5 (2026-05-20).
    public int packetSize;
    public boolean enableYuv444;

    public static boolean isNativeResolution(int width, int height) {
        // It's not a native resolution if it matches an existing resolution option
        if (width == 640 && height == 360) {
            return false;
        }
        else if (width == 854 && height == 480) {
            return false;
        }
        else if (width == 1280 && height == 720) {
            return false;
        }
        else if (width == 1920 && height == 1080) {
            return false;
        }
        else if (width == 2560 && height == 1440) {
            return false;
        }
        else if (width == 3840 && height == 2160) {
            return false;
        }

        return true;
    }

    // If we have a screen that has semi-square dimensions, we may want to change our behavior
    // to allow any orientation and vertical+horizontal resolutions.
    public static boolean isSquarishScreen(int width, int height) {
        float longDim = Math.max(width, height);
        float shortDim = Math.min(width, height);

        // We just put the arbitrary cutoff for a square-ish screen at 1.3
        return longDim / shortDim < 1.3f;
    }

    public static boolean isSquarishScreen(Display display) {
        int width, height;

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            width = display.getMode().getPhysicalWidth();
            height = display.getMode().getPhysicalHeight();
        }
        else {
            width = display.getWidth();
            height = display.getHeight();
        }

        return isSquarishScreen(width, height);
    }

    private static String convertFromLegacyResolutionString(String resString) {
        if (resString.equalsIgnoreCase("360p")) {
            return RES_360P;
        }
        else if (resString.equalsIgnoreCase("480p")) {
            return RES_480P;
        }
        else if (resString.equalsIgnoreCase("720p")) {
            return RES_720P;
        }
        else if (resString.equalsIgnoreCase("1080p")) {
            return RES_1080P;
        }
        else if (resString.equalsIgnoreCase("1440p")) {
            return RES_1440P;
        }
        else if (resString.equalsIgnoreCase("4K")) {
            return RES_4K;
        }
        else {
            // Should be unreachable
            return RES_720P;
        }
    }

    private static int getWidthFromResolutionString(String resString) {
        return Integer.parseInt(resString.split("x")[0]);
    }

    private static int getHeightFromResolutionString(String resString) {
        return Integer.parseInt(resString.split("x")[1]);
    }

    private static String getResolutionString(int width, int height) {
        switch (height) {
            case 360:
                return RES_360P;
            case 480:
                return RES_480P;
            default:
            case 720:
                return RES_720P;
            case 1080:
                return RES_1080P;
            case 1440:
                return RES_1440P;
            case 2160:
                return RES_4K;
        }
    }

    public static int getDefaultBitrate(String resString, String fpsString) {
        int width, height;
        try {
            width = getWidthFromResolutionString(resString);
            height = getHeightFromResolutionString(resString);
            if (width <= 0 || height <= 0) {
                throw new IllegalArgumentException();
            }
        } catch (Exception e) {
            // §REVIEW-1104：傳入 custom sentinel 或畸形解析度時退回預設解析度計算位元率，避免 NumberFormatException
            width = getWidthFromResolutionString(DEFAULT_RESOLUTION);
            height = getHeightFromResolutionString(DEFAULT_RESOLUTION);
        }
        int fps;
        try {
            fps = Integer.parseInt(fpsString);
            if (fps <= 0) {
                throw new IllegalArgumentException();
            }
        } catch (Exception e) {
            fps = Integer.parseInt(DEFAULT_FPS);
        }

        // This logic is shamelessly stolen from Moonlight Qt:
        // https://github.com/moonlight-stream/moonlight-qt/blob/master/app/settings/streamingpreferences.cpp

        // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
        // bitrate increase for frame rate once we get to values that high.
        double frameRateFactor = (fps <= 60 ? fps : (Math.sqrt(fps / 60.f) * 60.f)) / 30.f;

        // TODO: Collect some empirical data to see if these defaults make sense.
        // We're just using the values that the Shield used, as we have for years.
        int[] pixelVals = {
            640 * 360,
            854 * 480,
            1280 * 720,
            1920 * 1080,
            2560 * 1440,
            3840 * 2160,
            -1,
        };
        int[] factorVals = {
            1,
            2,
            5,
            10,
            20,
            40,
            -1
        };

        // Calculate the resolution factor by linear interpolation of the resolution table
        float resolutionFactor;
        int pixels = width * height;
        for (int i = 0; ; i++) {
            if (pixels == pixelVals[i]) {
                // We can bail immediately for exact matches
                resolutionFactor = factorVals[i];
                break;
            }
            else if (pixels < pixelVals[i]) {
                if (i == 0) {
                    // Never go below the lowest resolution entry
                    resolutionFactor = factorVals[i];
                }
                else {
                    // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                    resolutionFactor = ((float)(pixels - pixelVals[i-1]) / (pixelVals[i] - pixelVals[i-1])) * (factorVals[i] - factorVals[i-1]) + factorVals[i-1];
                }
                break;
            }
            else if (pixelVals[i] == -1) {
                // Never go above the highest resolution entry
                resolutionFactor = factorVals[i-1];
                break;
            }
        }

        return (int)Math.round(resolutionFactor * frameRateFactor) * 1000;
    }

    public static boolean getDefaultSmallMode(Context context) {
        PackageManager manager = context.getPackageManager();
        if (manager != null) {
            // TVs shouldn't use small mode by default
            if (manager.hasSystemFeature(PackageManager.FEATURE_TELEVISION)) {
                return false;
            }

            // API 21 uses LEANBACK instead of TELEVISION
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP_MR1) {
                if (manager.hasSystemFeature(PackageManager.FEATURE_LEANBACK)) {
                    return false;
                }
            }
        }

        // Use small mode on anything smaller than a 7" tablet
        return context.getResources().getConfiguration().smallestScreenWidthDp < 500;
    }

    public static int getDefaultBitrate(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        String res = prefs.getString(RESOLUTION_PREF_STRING, DEFAULT_RESOLUTION);
        if (RES_CUSTOM.equalsIgnoreCase(res)) {
            // §REVIEW-1104：偏好設定為 custom 時改讀自訂解析度字串，避免傳入 sentinel 導致解析崩潰
            res = prefs.getString(CUSTOM_RESOLUTION_PREF_STRING, DEFAULT_RESOLUTION);
        }
        return getDefaultBitrate(
                res,
                prefs.getString(FPS_PREF_STRING, DEFAULT_FPS));
    }

    private static FormatOption getVideoFormatValue(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);

        String str = prefs.getString(VIDEO_FORMAT_PREF_STRING, DEFAULT_VIDEO_FORMAT);
        if (str.equals("auto")) {
            return FormatOption.AUTO;
        }
        else if (str.equals("forceav1")) {
            return FormatOption.FORCE_AV1;
        }
        else if (str.equals("forceh265")) {
            return FormatOption.FORCE_HEVC;
        }
        else if (str.equals("neverh265")) {
            return FormatOption.FORCE_H264;
        }
        else if (str.equals("forcepyrowave")) {
            return FormatOption.FORCE_PYROWAVE;

        }
        else {
            // Should never get here
            return FormatOption.AUTO;
        }
    }

    private static int getFramePacingValue(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);

        // Migrate legacy never drop frames option to the new location
        if (prefs.contains(LEGACY_DISABLE_FRAME_DROP_PREF_STRING)) {
            boolean legacyNeverDropFrames = prefs.getBoolean(LEGACY_DISABLE_FRAME_DROP_PREF_STRING, false);
            prefs.edit()
                    .remove(LEGACY_DISABLE_FRAME_DROP_PREF_STRING)
                    .putString(FRAME_PACING_PREF_STRING, legacyNeverDropFrames ? "balanced" : "latency")
                    .apply();
        }

        return parseFramePacing(prefs.getString(FRAME_PACING_PREF_STRING, DEFAULT_FRAME_PACING));
    }

    // latency｜balanced｜cap-fps｜smoothness；認不得的當 latency
    public static int parseFramePacing(String str) {
        if ("balanced".equals(str)) {
            return FRAME_PACING_BALANCED;
        }
        else if ("cap-fps".equals(str)) {
            return FRAME_PACING_CAP_FPS;
        }
        else if ("smoothness".equals(str)) {
            return FRAME_PACING_MAX_SMOOTHNESS;
        }
        else {
            return FRAME_PACING_MIN_LATENCY;
        }
    }

    private static AnalogStickForScrolling getAnalogStickForScrollingValue(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);

        String str = prefs.getString(ANALOG_SCROLLING_PREF_STRING, DEFAULT_ANALOG_STICK_FOR_SCROLLING);
        if (str.equals("right")) {
            return AnalogStickForScrolling.RIGHT;
        }
        else if (str.equals("left")) {
            return AnalogStickForScrolling.LEFT;
        }
        else {
            return AnalogStickForScrolling.NONE;
        }
    }

    public static void resetStreamingSettings(Context context) {
        // We consider resolution, FPS, bitrate, HDR, and video format as "streaming settings" here
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        prefs.edit()
                .remove(BITRATE_PREF_STRING)
                .remove(BITRATE_PREF_OLD_STRING)
                .remove(LEGACY_RES_FPS_PREF_STRING)
                .remove(RESOLUTION_PREF_STRING)
                .remove(FPS_PREF_STRING)
                .remove(VIDEO_FORMAT_PREF_STRING)
                .remove(ENABLE_HDR_PREF_STRING)
                .remove(UNLOCK_FPS_STRING)
                .remove(FULL_RANGE_PREF_STRING)
                .apply();
    }

    public static void completeLanguagePreferenceMigration(Context context) {
        // Put our language option back to default which tells us that we've already migrated it
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        prefs.edit().putString(LANGUAGE_PREF_STRING, DEFAULT_LANGUAGE).apply();
    }

    public static boolean isShieldAtvFirmwareWithBrokenHdr() {
        // This particular Shield TV firmware crashes when using HDR
        // https://www.nvidia.com/en-us/geforce/forums/notifications/comment/155192/
        return Build.MANUFACTURER.equalsIgnoreCase("NVIDIA") &&
                Build.FINGERPRINT.contains("PPR1.180610.011/4079208_2235.1395");
    }

    /**
     * 補幀只剩主機算向量這一種，「主機協力」「品質」「Vulkan 後端」三個設定拿掉。只搬一次。
     * 「三倍」以前要先開「主機協力」才有作用：沒開的人就算留著三倍也沒在用，不能升級完突然變成三倍。
     */
    static void migrateFrucPrefs(SharedPreferences prefs) {
        if (prefs.getInt(FRUC_PREFS_VERSION_PREF_STRING, 0) >= FRUC_PREFS_VERSION) {
            return;
        }
        SharedPreferences.Editor edit = prefs.edit();
        if (!prefs.getBoolean(LEGACY_FRUC_SERVER_ASSIST_PREF_STRING, false)) {
            edit.putBoolean(FRUC_SERVER_TRIPLE_PREF_STRING, false);
        }
        edit.remove(LEGACY_FRUC_SERVER_ASSIST_PREF_STRING)
                .remove(LEGACY_FRUC_QUALITY_PREF_STRING)
                .remove(LEGACY_FRUC_BACKEND_VULKAN_PREF_STRING)
                .putInt(FRUC_PREFS_VERSION_PREF_STRING, FRUC_PREFS_VERSION)
                .apply();
    }

    /**
     * §TOUCH-MODE：「將觸控式螢幕作為觸控板使用」換成三選一的「觸控方式」。沒存過才填，只填一次。
     * 這個值不放在 preferences.xml 的 defaultValue：那樣第一次開 App 就會被寫成同一個值，看不出是什麼螢幕。
     */
    static void migrateTouchMode(SharedPreferences prefs, boolean fixedTouchScreen) {
        boolean trackpad = prefs.getBoolean(LEGACY_TOUCHSCREEN_TRACKPAD_PREF_STRING, true);
        prefs.edit()
                .putString(TOUCH_MODE_PREF_STRING, TouchMode.initial(trackpad, fixedTouchScreen))
                .putBoolean(TOUCH_MODE_CHOSEN_PREF_STRING, !trackpad) // 預設是開著，關掉的人是自己選的，不用再問
                .remove(LEGACY_TOUCHSCREEN_TRACKPAD_PREF_STRING)
                .apply();
    }

    /**
     * MP-QUIC 改成預設開。開過設定頁的人，舊的預設值「關」已經存進去了，分不出是不是自己關的：只轉換一次，之後照存的值。
     */
    static void migrateMpQuicDefault(SharedPreferences prefs) {
        if (prefs.getBoolean(MPQUIC_DEFAULT_MIGRATED_PREF_STRING, false)) {
            return;
        }
        prefs.edit()
                .putBoolean(ENABLE_MPQUIC_PREF_STRING, true)
                .putBoolean(MPQUIC_DEFAULT_MIGRATED_PREF_STRING, true)
                .apply();
    }

    /** 沒選過的話，第一次串流會問（Game.showTouchModePanel）。猜錯螢幕種類也不會讓人卡在「不能觸控」。 */
    public static boolean isTouchModeChosen(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context).getBoolean(TOUCH_MODE_CHOSEN_PREF_STRING, false);
    }

    public static void chooseTouchMode(Context context, String mode) {
        PreferenceManager.getDefaultSharedPreferences(context).edit()
                .putString(TOUCH_MODE_PREF_STRING, mode)
                .putBoolean(TOUCH_MODE_CHOSEN_PREF_STRING, true)
                .apply();
    }

    public static PreferenceConfiguration readPreferences(Context context) {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        PreferenceConfiguration config = new PreferenceConfiguration();

        migrateFrucPrefs(prefs);
        migrateMpQuicDefault(prefs);
        if (!prefs.contains(TOUCH_MODE_PREF_STRING)) {
            migrateTouchMode(prefs, TouchScreenKind.detect(context).fixed());
        }

        // Migrate legacy preferences to the new locations
        if (prefs.contains(LEGACY_ENABLE_51_SURROUND_PREF_STRING)) {
            if (prefs.getBoolean(LEGACY_ENABLE_51_SURROUND_PREF_STRING, false)) {
                prefs.edit()
                        .remove(LEGACY_ENABLE_51_SURROUND_PREF_STRING)
                        .putString(AUDIO_CONFIG_PREF_STRING, "51")
                        .apply();
            }
        }

        String str = prefs.getString(LEGACY_RES_FPS_PREF_STRING, null);
        if (str != null) {
            if (str.equals("360p30")) {
                config.width = 640;
                config.height = 360;
                config.fps = 30;
            }
            else if (str.equals("360p60")) {
                config.width = 640;
                config.height = 360;
                config.fps = 60;
            }
            else if (str.equals("720p30")) {
                config.width = 1280;
                config.height = 720;
                config.fps = 30;
            }
            else if (str.equals("720p60")) {
                config.width = 1280;
                config.height = 720;
                config.fps = 60;
            }
            else if (str.equals("1080p30")) {
                config.width = 1920;
                config.height = 1080;
                config.fps = 30;
            }
            else if (str.equals("1080p60")) {
                config.width = 1920;
                config.height = 1080;
                config.fps = 60;
            }
            else if (str.equals("4K30")) {
                config.width = 3840;
                config.height = 2160;
                config.fps = 30;
            }
            else if (str.equals("4K60")) {
                config.width = 3840;
                config.height = 2160;
                config.fps = 60;
            }
            else {
                // Should never get here
                config.width = 1280;
                config.height = 720;
                config.fps = 60;
            }

            prefs.edit()
                    .remove(LEGACY_RES_FPS_PREF_STRING)
                    .putString(RESOLUTION_PREF_STRING, getResolutionString(config.width, config.height))
                    .putString(FPS_PREF_STRING, ""+config.fps)
                    .apply();
        }
        else {
            // Use the new preference location
            String resStr = prefs.getString(RESOLUTION_PREF_STRING, PreferenceConfiguration.DEFAULT_RESOLUTION);

            // VipleStream §M.parity U7: when the dropdown sentinel is
            // RES_CUSTOM, fall through to the EditTextPreference value.
            // Malformed input (not "WxH" with positive ints) falls back
            // to DEFAULT_RESOLUTION so the user never gets stuck with a
            // launch that the server cannot honour.
            if (RES_CUSTOM.equalsIgnoreCase(resStr)) {
                String customStr = prefs.getString(CUSTOM_RESOLUTION_PREF_STRING, "").trim();
                boolean valid = false;
                if (customStr.matches("(?i)\\d+x\\d+")) {
                    try {
                        int w = PreferenceConfiguration.getWidthFromResolutionString(customStr);
                        int h = PreferenceConfiguration.getHeightFromResolutionString(customStr);
                        // §REVIEW-1104（使用者決策 B）：單邊超過 8192 沒有任何編碼器支援，跟其他無效值一樣退回預設
                        if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                            resStr = customStr.toLowerCase();
                            valid = true;
                        }
                    } catch (NumberFormatException ignored) {}
                }
                if (!valid) {
                    // §REVIEW-1104：自訂解析度為非正數或數值溢位時退回 DEFAULT_RESOLUTION，避免崩潰或啟動非法尺寸
                    resStr = PreferenceConfiguration.DEFAULT_RESOLUTION;
                }
            }

            // Convert legacy resolution strings to the new style
            if (!resStr.contains("x")) {
                resStr = PreferenceConfiguration.convertFromLegacyResolutionString(resStr);
                prefs.edit().putString(RESOLUTION_PREF_STRING, resStr).apply();
            }

            try {
                config.width = PreferenceConfiguration.getWidthFromResolutionString(resStr);
                config.height = PreferenceConfiguration.getHeightFromResolutionString(resStr);
                if (config.width <= 0 || config.height <= 0) {
                    throw new IllegalArgumentException();
                }
            } catch (Exception e) {
                // §REVIEW-1104：解析度異常時防禦退回 DEFAULT_RESOLUTION
                config.width = PreferenceConfiguration.getWidthFromResolutionString(PreferenceConfiguration.DEFAULT_RESOLUTION);
                config.height = PreferenceConfiguration.getHeightFromResolutionString(PreferenceConfiguration.DEFAULT_RESOLUTION);
            }
            try {
                config.fps = Integer.parseInt(prefs.getString(FPS_PREF_STRING, PreferenceConfiguration.DEFAULT_FPS));
                if (config.fps <= 0) {
                    throw new IllegalArgumentException();
                }
            } catch (Exception e) {
                config.fps = Integer.parseInt(PreferenceConfiguration.DEFAULT_FPS);
            }
        }

        if (!prefs.contains(SMALL_ICONS_PREF_STRING)) {
            // We need to write small icon mode's default to disk for the settings page to display
            // the current state of the option properly
            prefs.edit().putBoolean(SMALL_ICONS_PREF_STRING, getDefaultSmallMode(context)).apply();
        }

        if (!prefs.contains(GAMEPAD_MOTION_SENSORS_PREF_STRING) && Build.VERSION.SDK_INT == Build.VERSION_CODES.S) {
            // Android 12 has a nasty bug that causes crashes when the app touches the InputDevice's
            // associated InputDeviceSensorManager (just calling getSensorManager() is enough).
            // As a workaround, we will override the default value for the gamepad motion sensor
            // option to disabled on Android 12 to reduce the impact of this bug.
            // https://cs.android.com/android/_/android/platform/frameworks/base/+/8970010a5e9f3dc5c069f56b4147552accfcbbeb
            prefs.edit().putBoolean(GAMEPAD_MOTION_SENSORS_PREF_STRING, false).apply();
        }

        // This must happen after the preferences migration to ensure the preferences are populated
        config.bitrate = prefs.getInt(BITRATE_PREF_STRING, prefs.getInt(BITRATE_PREF_OLD_STRING, 0) * 1000);
        if (config.bitrate == 0) {
            config.bitrate = getDefaultBitrate(context);
        }

        String audioConfig = prefs.getString(AUDIO_CONFIG_PREF_STRING, DEFAULT_AUDIO_CONFIG);
        if (audioConfig.equals("71")) {
            config.audioConfiguration = MoonBridge.AUDIO_CONFIGURATION_71_SURROUND;
        }
        else if (audioConfig.equals("51")) {
            config.audioConfiguration = MoonBridge.AUDIO_CONFIGURATION_51_SURROUND;
        }
        else /* if (audioConfig.equals("2")) */ {
            config.audioConfiguration = MoonBridge.AUDIO_CONFIGURATION_STEREO;
        }

        config.videoFormat = getVideoFormatValue(context);
        config.framePacing = getFramePacingValue(context);

        config.analogStickForScrolling = getAnalogStickForScrollingValue(context);

        config.deadzonePercentage = prefs.getInt(DEADZONE_PREF_STRING, DEFAULT_DEADZONE);

        config.oscOpacity = prefs.getInt(OSC_OPACITY_PREF_STRING, DEFAULT_OPACITY);

        config.language = prefs.getString(LANGUAGE_PREF_STRING, DEFAULT_LANGUAGE);

        // Checkbox preferences
        config.disableWarnings = prefs.getBoolean(DISABLE_TOASTS_PREF_STRING, DEFAULT_DISABLE_TOASTS);
        config.enableSops = prefs.getBoolean(SOPS_PREF_STRING, DEFAULT_SOPS);
        config.stretchVideo = prefs.getBoolean(STRETCH_PREF_STRING, DEFAULT_STRETCH);
        config.playHostAudio = prefs.getBoolean(HOST_AUDIO_PREF_STRING, DEFAULT_HOST_AUDIO);
        config.smallIconMode = prefs.getBoolean(SMALL_ICONS_PREF_STRING, getDefaultSmallMode(context));
        config.multiController = prefs.getBoolean(MULTI_CONTROLLER_PREF_STRING, DEFAULT_MULTI_CONTROLLER);
        config.usbDriver = prefs.getBoolean(USB_DRIVER_PREF_SRING, DEFAULT_USB_DRIVER);
        config.onscreenController = prefs.getBoolean(ONSCREEN_CONTROLLER_PREF_STRING, ONSCREEN_CONTROLLER_DEFAULT);
        config.onlyL3R3 = prefs.getBoolean(ONLY_L3_R3_PREF_STRING, ONLY_L3_R3_DEFAULT);
        config.showGuideButton = prefs.getBoolean(SHOW_GUIDE_BUTTON_PREF_STRING, SHOW_GUIDE_BUTTON_DEFAULT);
        config.enableHdr = prefs.getBoolean(ENABLE_HDR_PREF_STRING, DEFAULT_ENABLE_HDR) && !isShieldAtvFirmwareWithBrokenHdr();
        config.enableFruc = prefs.getBoolean(ENABLE_FRUC_PREF_STRING, DEFAULT_ENABLE_FRUC);
        config.frucServerTriple = prefs.getBoolean(FRUC_SERVER_TRIPLE_PREF_STRING, DEFAULT_FRUC_SERVER_TRIPLE);
        config.enableMpQuic = prefs.getBoolean(ENABLE_MPQUIC_PREF_STRING, DEFAULT_ENABLE_MPQUIC);
        try {
            config.mpQuicScheduler = Integer.parseInt(prefs.getString(MPQUIC_SCHEDULER_PREF_STRING, DEFAULT_MPQUIC_SCHEDULER));
            // §Q-DUP：只剩 0（一次走一條）與 3（每條路同時送）兩個值；舊的 1/2/4 讀進來當 0
            if (config.mpQuicScheduler != 0 && config.mpQuicScheduler != 3) {
                config.mpQuicScheduler = 0;
            }
        } catch (Exception e) {
            config.mpQuicScheduler = Integer.parseInt(DEFAULT_MPQUIC_SCHEDULER);
        }
        try {
            config.meteredCapMb = Integer.parseInt(prefs.getString(METERED_CAP_PREF_STRING, DEFAULT_METERED_CAP));
            // §CELL-CAP：只認清單上的值，壞掉的值歸回預設 500
            if (config.meteredCapMb != 200 && config.meteredCapMb != 500 &&
                    config.meteredCapMb != 1024 && config.meteredCapMb != 0) {
                config.meteredCapMb = 500;
            }
        } catch (Exception e) {
            config.meteredCapMb = 500;
        }
        config.designBold = prefs.getBoolean(DESIGN_BOLD_PREF_STRING, DEFAULT_DESIGN_BOLD);
        config.defaultDesktopMode = prefs.getBoolean(DEFAULT_DESKTOP_MODE_PREF_STRING, DEFAULT_DEFAULT_DESKTOP_MODE);
        config.enablePip = prefs.getBoolean(ENABLE_PIP_PREF_STRING, DEFAULT_ENABLE_PIP);
        config.enablePerfOverlay = prefs.getBoolean(ENABLE_PERF_OVERLAY_STRING, DEFAULT_ENABLE_PERF_OVERLAY);
        config.bindAllUsb = prefs.getBoolean(BIND_ALL_USB_STRING, DEFAULT_BIND_ALL_USB);
        config.mouseEmulation = prefs.getBoolean(MOUSE_EMULATION_STRING, DEFAULT_MOUSE_EMULATION);
        config.mouseNavButtons = prefs.getBoolean(MOUSE_NAV_BUTTONS_STRING, DEFAULT_MOUSE_NAV_BUTTONS);
        config.captureSystemKeys = prefs.getBoolean(CAPTURE_SYSTEM_KEYS_STRING, DEFAULT_CAPTURE_SYSTEM_KEYS);
        config.unlockFps = prefs.getBoolean(UNLOCK_FPS_STRING, DEFAULT_UNLOCK_FPS);
        config.vibrateOsc = prefs.getBoolean(VIBRATE_OSC_PREF_STRING, DEFAULT_VIBRATE_OSC);
        config.vibrateFallbackToDevice = prefs.getBoolean(VIBRATE_FALLBACK_PREF_STRING, DEFAULT_VIBRATE_FALLBACK);
        config.vibrateFallbackToDeviceStrength = prefs.getInt(VIBRATE_FALLBACK_STRENGTH_PREF_STRING, DEFAULT_VIBRATE_FALLBACK_STRENGTH);
        config.flipFaceButtons = prefs.getBoolean(FLIP_FACE_BUTTONS_PREF_STRING, DEFAULT_FLIP_FACE_BUTTONS);
        config.touchMode = TouchMode.sanitize(prefs.getString(TOUCH_MODE_PREF_STRING, TouchMode.TRACKPAD));
        config.touchscreenTrackpad = TouchMode.TRACKPAD.equals(config.touchMode);
        String externalMode = prefs.getString(EXTERNAL_DISPLAY_MODE_PREF_STRING, null);
        if (externalMode == null) {
            externalMode = prefs.getBoolean(EXTERNAL_DISPLAY_PREF_STRING, DEFAULT_EXTERNAL_DISPLAY) ? "on" : "auto";
        }
        config.externalDisplay = "on".equals(externalMode);
        config.externalDisplayAutoGlasses = !"off".equals(externalMode);
        config.externalDisplayDim = prefs.getBoolean(EXTERNAL_DISPLAY_DIM_PREF_STRING, DEFAULT_EXTERNAL_DISPLAY_DIM);
        config.glassesTimewarp = prefs.getBoolean(GLASSES_TIMEWARP_PREF_STRING, DEFAULT_GLASSES_TIMEWARP);
        config.enableLatencyToast = prefs.getBoolean(LATENCY_TOAST_PREF_STRING, DEFAULT_LATENCY_TOAST);
        config.absoluteMouseMode = prefs.getBoolean(ABSOLUTE_MOUSE_MODE_PREF_STRING, DEFAULT_ABSOLUTE_MOUSE_MODE);
        config.clientCursor = prefs.getBoolean(CLIENT_CURSOR_PREF_STRING, DEFAULT_CLIENT_CURSOR);  // §CLIENT-CURSOR
        config.enableAudioFx = prefs.getBoolean(ENABLE_AUDIO_FX_PREF_STRING, DEFAULT_ENABLE_AUDIO_FX);
        config.reduceRefreshRate = prefs.getBoolean(REDUCE_REFRESH_RATE_PREF_STRING, DEFAULT_REDUCE_REFRESH_RATE);
        config.fullRange = prefs.getBoolean(FULL_RANGE_PREF_STRING, DEFAULT_FULL_RANGE);
        config.gamepadTouchpadAsMouse = prefs.getBoolean(GAMEPAD_TOUCHPAD_AS_MOUSE_PREF_STRING, DEFAULT_GAMEPAD_TOUCHPAD_AS_MOUSE);
        config.gamepadMotionSensors = prefs.getBoolean(GAMEPAD_MOTION_SENSORS_PREF_STRING, DEFAULT_GAMEPAD_MOTION_SENSORS);
        config.gamepadMotionSensorsFallbackToDevice = prefs.getBoolean(GAMEPAD_MOTION_FALLBACK_PREF_STRING, DEFAULT_GAMEPAD_MOTION_FALLBACK);

        config.relayUrl = prefs.getString(RELAY_URL_PREF_STRING, "");
        config.relayPsk = prefs.getString(RELAY_PSK_PREF_STRING, "");

        // VipleStream H Phase 2: parse the app-sort-mode preference.
        // String comes from the ListPreference; valueOf throws if the
        // user somehow gets a stale value into prefs storage so we
        // fall back to RECENT (the default).
        String sortModeStr = prefs.getString(APP_SORT_MODE_PREF_STRING, DEFAULT_APP_SORT_MODE);
        try {
            config.appSortMode = AppSortMode.valueOf(sortModeStr);
        } catch (IllegalArgumentException e) {
            config.appSortMode = AppSortMode.RECENT;
        }

        // VipleStream §M.parity W4/W5: packet MTU + YUV444 opt-in.
        // Packet size clamped to a sane range so a user fat-fingering a
        // sub-200 value cannot brick streaming.
        int rawPacketSize = prefs.getInt(PACKET_SIZE_PREF_STRING, DEFAULT_PACKET_SIZE);
        if (rawPacketSize < 256 || rawPacketSize > 1500) {
            rawPacketSize = DEFAULT_PACKET_SIZE;
        }
        config.packetSize = rawPacketSize;
        config.enableYuv444 = prefs.getBoolean(ENABLE_YUV444_PREF_STRING, DEFAULT_ENABLE_YUV444);

        return config;
    }
}
