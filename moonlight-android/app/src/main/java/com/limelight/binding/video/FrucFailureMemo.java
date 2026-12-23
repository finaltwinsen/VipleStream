package com.limelight.binding.video;

import android.content.Context;
import android.content.SharedPreferences;

import com.limelight.BuildConfig;

/**
 * §FRUC-FULLFPS-ANDROID（2026-12-14）：補幀在 /launch 之後才建立失敗時記下來，下一場送 /launch 前就要全幀。
 *
 * <p>為什麼要記：串流中途請 host 改送全幀（0x5504）畫面會跳一格，開場先試一次補幀也要時間；同一台裝置建不起來的
 * 話下一場多半也一樣（見 FrucStartupPolicy）。記錄綁 app 版本與裝置宣告的 GLES 版本：升版或換了 GPU 設定
 * （例如模擬器改用主機 GPU）就重新試；另外 3 天過期，暫時性的失敗不會把補幀一直關著。
 */
public final class FrucFailureMemo {
    private static final String PREFS_NAME = "vipleStream_fruc_init_fail";
    private static final String KEY_VERSION_CODE = "version_code";
    private static final String KEY_GLES_VERSION = "gles_version";
    private static final String KEY_RECORDED_AT_MS = "recorded_at_ms";
    // 失敗不一定是永久的（某個解析度配不到記憶體、Surface 一時被佔用）：記錄只管這麼久，過期就再試一次
    static final long VALID_MS = 3L * 24 * 60 * 60 * 1000;

    private FrucFailureMemo() {
    }

    public static void record(Context context, int glEsVersion) {
        if (context == null) {
            return;
        }
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putInt(KEY_VERSION_CODE, BuildConfig.VERSION_CODE)
                .putInt(KEY_GLES_VERSION, glEsVersion)
                .putLong(KEY_RECORDED_AT_MS, System.currentTimeMillis())
                .apply();
    }

    public static boolean failedEarlier(Context context, int glEsVersion) {
        if (context == null) {
            return false;
        }
        SharedPreferences sp = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        long age = System.currentTimeMillis() - sp.getLong(KEY_RECORDED_AT_MS, 0L);
        return sp.getInt(KEY_VERSION_CODE, -1) == BuildConfig.VERSION_CODE
                && sp.getInt(KEY_GLES_VERSION, -1) == glEsVersion
                && age >= 0 && age < VALID_MS;
    }

    /** 裝置宣告的 OpenGL ES 版本（ConfigurationInfo.reqGlEsVersion）；讀不到回 0。 */
    public static int deviceGlEsVersion(Context context) {
        try {
            android.app.ActivityManager am = (android.app.ActivityManager)
                    context.getSystemService(Context.ACTIVITY_SERVICE);
            android.content.pm.ConfigurationInfo info = am != null ? am.getDeviceConfigurationInfo() : null;
            return info != null ? info.reqGlEsVersion : 0;
        } catch (Throwable t) {
            return 0;
        }
    }
}
