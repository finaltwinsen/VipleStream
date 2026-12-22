package com.limelight.vr;

import com.limelight.R;

import java.util.HashMap;

/**
 * §VR-NOTICE：host 的 S2C NOTICE（0x0A）文字對照與短時間去重。
 * 編號對齊 VipleVr.h 的 VIPLE_VR_NOTICE_*（Java 不能 include 標頭）；Quest 的 VrStreamActivity
 * 與一般串流（Game 的 vr_emulate／glasses_vr）共用同一份，不各自維護。
 * 不碰 Android API，JVM 單元測試可直接跑（只用 R.string 的資源編號）。
 */
public final class VrNotice {
    // VipleVr.h VIPLE_VR_NOTICE_*。
    public static final int CODE_PAD_ON_AUTO = 1;
    public static final int CODE_PAD_ON_MANUAL = 2;
    public static final int CODE_PAD_OFF_MANUAL = 3;
    public static final int CODE_PAD_UNAVAILABLE = 4;
    public static final int CODE_MIC_UNAVAILABLE = 5;
    public static final int CODE_DUAL_GPU_DEGRADED = 6;
    public static final int CODE_DUAL_GPU_UNAVAILABLE = 7;
    public static final int CODE_GAME_VIDEO_BLANK = 8;
    public static final int CODE_GAME_NOT_IN_VR = 9;
    public static final int CODE_STEAM_BUSY = 10;

    /** 同一則 code＋reason 在這段時間內只提示一次。 */
    public static final long DEFAULT_REPEAT_WINDOW_MS = 5000L;

    private VrNotice() {
    }

    /**
     * 主提示字串資源；不認得的 code 回 0（呼叫端只記 log，不顯示）。
     * code 6／7 的 %1$s 子句由 reasonRes() 取得。
     */
    public static int textRes(int code, int reason) {
        switch (code) {
            case CODE_PAD_ON_AUTO:
                return R.string.vr_notice_pad_on_auto;
            case CODE_PAD_ON_MANUAL:
                return R.string.vr_notice_pad_on_manual;
            case CODE_PAD_OFF_MANUAL:
                return R.string.vr_notice_pad_off_manual;
            case CODE_PAD_UNAVAILABLE:
                return R.string.vr_notice_pad_unavailable;
            case CODE_MIC_UNAVAILABLE:
                return R.string.vr_notice_mic_unavailable;
            case CODE_DUAL_GPU_DEGRADED:
                return R.string.vr_notice_dual_gpu_degraded;
            case CODE_DUAL_GPU_UNAVAILABLE:
                return R.string.vr_notice_dual_gpu_unavailable;
            case CODE_GAME_VIDEO_BLANK:
                return R.string.vr_notice_game_video_blank;
            case CODE_GAME_NOT_IN_VR:
                return R.string.vr_notice_game_not_in_vr;
            case CODE_STEAM_BUSY:
                return reason == 1
                        ? R.string.vr_notice_steam_busy_updating
                        : R.string.vr_notice_steam_busy_ready;
            default:
                return 0;
        }
    }

    /**
     * code 6／7 的 %1$s 子句資源；其他 code 回 0。
     * 不認得的 reason 仍回通用子句（不是不顯示整則提示）。
     */
    public static int reasonRes(int code, int reason) {
        switch (code) {
            case CODE_DUAL_GPU_DEGRADED:
                return dualGpuStoppedReasonRes(reason);
            case CODE_DUAL_GPU_UNAVAILABLE:
                return dualGpuUnavailableReasonRes(reason);
            default:
                return 0;
        }
    }

    // NOTICE 6 的 reason：DegradeReason 1～9，以及 host 自己判斷的 0x80 起。
    private static int dualGpuStoppedReasonRes(int reason) {
        switch (reason) {
            case 1:
                return R.string.vr_notice_dual_stopped_used_feature;
            case 2:
                return R.string.vr_notice_dual_stopped_memory_address;
            case 3:
                return R.string.vr_notice_dual_stopped_stereo_unknown;
            case 4:
                return R.string.vr_notice_dual_stopped_pictures_differ;
            case 5:
                return R.string.vr_notice_dual_stopped_test_injection;
            case 6:
                return R.string.vr_notice_dual_stopped_capture_unreachable;
            case 7:
                return R.string.vr_notice_dual_stopped_second_oom;
            case 8:
                return R.string.vr_notice_dual_stopped_second_error;
            case 9:
                return R.string.vr_notice_dual_stopped_second_hung;
            case 0x80:
                return R.string.vr_notice_dual_stopped_relaunch_one_gpu;
            case 0x81:
                return R.string.vr_notice_dual_stopped_second_gpu;
            case 0x82:
                return R.string.vr_notice_dual_stopped_no_picture;
            default:
                return R.string.vr_notice_dual_stopped_unknown;
        }
    }

    // NOTICE 7 的 reason：VIPLE_VR_DUAL_UNAVAIL_*（0＝其他）。
    private static int dualGpuUnavailableReasonRes(int reason) {
        switch (reason) {
            case 1:
                return R.string.vr_notice_dual_unavail_disabled;
            case 2:
                return R.string.vr_notice_dual_unavail_no_second_gpu;
            case 3:
                return R.string.vr_notice_dual_unavail_game_unsupported;
            case 4:
                return R.string.vr_notice_dual_unavail_failed_before;
            case 5:
                return R.string.vr_notice_dual_unavail_host_condition;
            case 6:
                return R.string.vr_notice_dual_unavail_close_steamvr;
            case 7:
                return R.string.vr_notice_dual_unavail_anticheat;
            case 8:
                return R.string.vr_notice_dual_unavail_graphics_api;
            case 9:
                return R.string.vr_notice_dual_unavail_pair;
            case 10:
                return R.string.vr_notice_dual_unavail_client_decoder;
            case 11:
                return R.string.vr_notice_dual_unavail_client_off;
            default:
                return R.string.vr_notice_dual_unavail_unknown;
        }
    }

    /** 同一則 code＋reason 在時間窗內不重複提示；不同 reason 視為不同訊息。 */
    public static final class Deduper {
        private final long windowMs;
        private final HashMap<Integer, Long> lastShownMs = new HashMap<>();

        public Deduper() {
            this(DEFAULT_REPEAT_WINDOW_MS);
        }

        public Deduper(long windowMs) {
            this.windowMs = Math.max(0L, windowMs);
        }

        public synchronized boolean accept(int code, int reason, long nowMs) {
            if (windowMs <= 0) {
                return true;
            }
            int key = ((code & 0xff) << 8) | (reason & 0xff);
            Long last = lastShownMs.get(key);
            if (last != null && nowMs >= last && nowMs - last < windowMs) {
                return false;
            }
            lastShownMs.put(key, nowMs);
            return true;
        }

        public synchronized void reset() {
            lastShownMs.clear();
        }
    }
}
