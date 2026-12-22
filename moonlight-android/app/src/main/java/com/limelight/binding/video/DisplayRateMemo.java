package com.limelight.binding.video;

import android.content.Context;
import android.content.SharedPreferences;

/**
 * §DISP-RATE-WATCH：記住「這台螢幕在串流中實際被系統壓到多少 Hz」，下一場開場就照這個值算幀率。
 *
 * 串流中途改主機幀率只改得了擷取與編碼，主機的顯示器模式還停在開場設的值（例如 144 Hz 配 60 fps 不是整數倍），
 * 所以真正修好要靠下一場一開始就要對。key 是面板的實體更新率（同一台機器換面板模式時分開記）。
 * 之後某一場看到螢幕回到原本的更新率就清掉（見 MediaCodecDecoderRenderer.checkRememberedCap）；另外過了 {@link #MAX_AGE_MS}
 * 就不再採用，省電或過熱時記到的低值不會永遠留著。
 */
public final class DisplayRateMemo {
    private static final String PREFS = "display_rate_memo";

    /** 記錄的有效期：過期就重新量（被壓低的螢幕約 20 秒內會再記一次）。 */
    static final long MAX_AGE_MS = 14L * 24 * 60 * 60 * 1000;

    private DisplayRateMemo() {}

    private static String timeKey(float panelHz) {
        return "at_" + Math.round(panelHz);
    }

    /** 純邏輯，單元測試直接跑。沒有時間（舊格式）或時鐘倒退都當成過期。 */
    static boolean isFresh(long recordedAtMs, long nowMs) {
        return recordedAtMs > 0 && nowMs >= recordedAtMs && nowMs - recordedAtMs < MAX_AGE_MS;
    }

    private static String key(float panelHz) {
        return "cap_" + Math.round(panelHz);
    }

    /** @return 記下來的上限（Hz），0＝沒有。 */
    public static int get(Context context, float panelHz) {
        if (context == null || !(panelHz > 1f)) {
            return 0;
        }
        SharedPreferences p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        if (!isFresh(p.getLong(timeKey(panelHz), 0), System.currentTimeMillis())) {
            return 0;
        }
        return p.getInt(key(panelHz), 0);
    }

    public static void record(Context context, float panelHz, int capHz) {
        if (context == null || !(panelHz > 1f) || capHz <= 0) {
            return;
        }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putInt(key(panelHz), capHz).putLong(timeKey(panelHz), System.currentTimeMillis()).apply();
    }

    public static void clear(Context context, float panelHz) {
        if (context == null || !(panelHz > 1f)) {
            return;
        }
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .remove(key(panelHz)).remove(timeKey(panelHz)).apply();
    }
}
