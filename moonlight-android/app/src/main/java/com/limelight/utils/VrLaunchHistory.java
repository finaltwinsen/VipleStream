package com.limelight.utils;

import android.content.Context;
import android.content.SharedPreferences;

/**
 * §VR-LAUNCH：記住可選（optional）遊戲上次用 VR 還是平面開，接續時照上次的方式，
 * 對齊頭盔版 AppModel 的 setLaunchChoice／notedRunningMode。
 *
 * <p>只記成功的選擇（VR／FLAT）；ASK 取消或 BLOCKED 不寫入。Key 含主機 UUID 與 appId，
 * 同名遊戲在不同主機不會互相影響。</p>
 */
public final class VrLaunchHistory {
    private static final String PREFS_NAME = "vr_launch_history";
    private static final String PREFIX = "last:";

    private VrLaunchHistory() {
    }

    private static String key(String uuid, int appId) {
        String host = (uuid == null || uuid.isEmpty()) ? "unknown" : uuid;
        return PREFIX + host + ":" + appId;
    }

    public static VrLaunchPolicy.LastMode get(Context context, String uuid, int appId) {
        if (context == null) {
            return VrLaunchPolicy.LastMode.UNKNOWN;
        }
        String value;
        try {
            value = prefs(context).getString(key(uuid, appId), null);
        } catch (RuntimeException error) {
            return VrLaunchPolicy.LastMode.UNKNOWN;
        }
        if ("vr".equals(value)) {
            return VrLaunchPolicy.LastMode.VR;
        }
        if ("flat".equals(value)) {
            return VrLaunchPolicy.LastMode.FLAT;
        }
        return VrLaunchPolicy.LastMode.UNKNOWN;
    }

    public static void remember(Context context, String uuid, int appId, boolean vr) {
        if (context == null) {
            return;
        }
        try {
            prefs(context).edit().putString(key(uuid, appId), vr ? "vr" : "flat").apply();
        } catch (RuntimeException ignored) {
            // 記不住上次的選擇不該擋住啟動；下一輪最多再問一次。
        }
    }

    private static SharedPreferences prefs(Context context) {
        return context.getApplicationContext()
                .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }
}
