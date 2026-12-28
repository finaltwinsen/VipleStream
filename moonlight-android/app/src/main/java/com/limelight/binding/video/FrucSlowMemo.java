package com.limelight.binding.video;

import android.content.Context;
import android.content.SharedPreferences;

import com.limelight.BuildConfig;

/**
 * §FRUC-SLOW：記住這台裝置在什麼大小與張數補不動，之後同樣或更重的設定開場就不補幀。
 *
 * <p>為什麼要記：補幀跟不上時要等暖機再加連續幾秒才停，每一場都重演一次幻燈片不划算；
 * 開場前先看記錄，同樣或更重的設定直接請主機送完整張數，較輕的仍可再試。記錄綁 App 版本
 * （更新後重試）、{@link FrucSlowMemoPolicy#VALID_MS} 過期，使用者重新開關補幀設定時
 * {@link #clear(Context)} 清掉。規則在 {@link FrucSlowMemoPolicy}。</p>
 */
public final class FrucSlowMemo {
    private static final String PREFS_NAME = "vipleStream_fruc_slow";
    private static final String KEY_VERSION_CODE = "version_code";
    private static final String KEY_WIDTH = "width";
    private static final String KEY_HEIGHT = "height";
    private static final String KEY_FPS = "fps";
    private static final String KEY_RECORDED_AT_MS = "recorded_at_ms";

    private FrucSlowMemo() {
    }

    public static void record(Context context, int width, int height, int fps) {
        if (context == null || width <= 0 || height <= 0 || fps <= 0) {
            return;
        }
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putInt(KEY_VERSION_CODE, BuildConfig.VERSION_CODE)
                .putInt(KEY_WIDTH, width)
                .putInt(KEY_HEIGHT, height)
                .putInt(KEY_FPS, fps)
                .putLong(KEY_RECORDED_AT_MS, System.currentTimeMillis())
                .apply();
    }

    public static boolean blocksEarlier(Context context, int width, int height, int fps) {
        if (context == null) {
            return false;
        }
        SharedPreferences sp = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        long recordedAt = sp.getLong(KEY_RECORDED_AT_MS, 0L);
        if (!FrucSlowMemoPolicy.isFresh(recordedAt, System.currentTimeMillis())) {
            return false;
        }
        if (!FrucSlowMemoPolicy.versionMatches(sp.getInt(KEY_VERSION_CODE, -1), BuildConfig.VERSION_CODE)) {
            return false;
        }
        return FrucSlowMemoPolicy.blocks(sp.getInt(KEY_WIDTH, 0), sp.getInt(KEY_HEIGHT, 0),
                sp.getInt(KEY_FPS, 0), width, height, fps);
    }

    /** 給 log 用：記下的設定與年齡；沒有有效記錄回 "none"。 */
    public static String describe(Context context) {
        if (context == null) {
            return "none";
        }
        SharedPreferences sp = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        long now = System.currentTimeMillis();
        long recordedAt = sp.getLong(KEY_RECORDED_AT_MS, 0L);
        if (!FrucSlowMemoPolicy.isFresh(recordedAt, now)
                || !FrucSlowMemoPolicy.versionMatches(sp.getInt(KEY_VERSION_CODE, -1), BuildConfig.VERSION_CODE)) {
            return "none";
        }
        return sp.getInt(KEY_WIDTH, 0) + "x" + sp.getInt(KEY_HEIGHT, 0) + "@"
                + sp.getInt(KEY_FPS, 0) + "fps, age=" + (now - recordedAt) / 1000L + "s";
    }

    public static void clear(Context context) {
        if (context == null) {
            return;
        }
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().clear().apply();
    }
}
