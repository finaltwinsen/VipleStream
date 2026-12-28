package com.limelight.utils;

import android.app.UiModeManager;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.hardware.input.InputManager;
import android.os.BatteryManager;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.InputDevice;
import android.view.WindowManager;

import java.util.Locale;

/**
 * §TOUCH-MODE：這台是不是「固定在一個地方的觸控螢幕」（電視、白板、廣告機、車機），拿來決定觸控預設怎麼用。
 * 只看規格，不認機型。看的是有沒有電池、是不是電視、螢幕多大——韌體常常少報其中一兩項，任何一項成立就算。
 */
public final class TouchScreenKind {
    /** 比最大的平板還大（目前最大約 14.6 吋） */
    static final double BIG_INCHES = 17;
    /** 很多電視與白板的韌體不報真正的尺寸，只報得出版面有多寬；平板直拿最多約 920 */
    static final int BIG_WIDTH_DP = 1000;

    public final boolean touch;
    public final boolean battery;
    public final boolean tv;
    public final int widthDp;
    public final double inches;

    TouchScreenKind(boolean touch, boolean battery, boolean tv, int widthDp, double inches) {
        this.touch = touch;
        this.battery = battery;
        this.tv = tv;
        this.widthDp = widthDp;
        this.inches = inches;
    }

    public boolean fixed() {
        return touch && (!battery || tv || widthDp >= BIG_WIDTH_DP || inches >= BIG_INCHES);
    }

    @Override
    public String toString() {
        return String.format(Locale.US, "touchscreen=%d battery=%d tv=%d sw=%ddp diag=%.1fin fixed=%d",
                touch ? 1 : 0, battery ? 1 : 0, tv ? 1 : 0, widthDp, inches, fixed() ? 1 : 0);
    }

    public static TouchScreenKind detect(Context context) {
        PackageManager pm = context.getPackageManager();
        Configuration config = context.getResources().getConfiguration();

        // App 開在外接螢幕上（DeX、桌面模式）時，尺寸是那台螢幕的、手指卻在手機上，不能拿來判斷。
        // Quest 的雷射另外處理（Game.handleQuestFingerHover），也不算
        WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
        Display display = wm == null ? null : wm.getDefaultDisplay();
        boolean own = display != null && display.getDisplayId() == Display.DEFAULT_DISPLAY && !QuestSupport.isQuest(context);

        // 電視類韌體不一定宣告有觸控螢幕，外加的觸控框也不會；有觸控輸入裝置就算
        boolean touch = own && (pm.hasSystemFeature(PackageManager.FEATURE_TOUCHSCREEN)
                || config.touchscreen == Configuration.TOUCHSCREEN_FINGER || hasTouchDevice(context));

        UiModeManager ui = (UiModeManager) context.getSystemService(Context.UI_MODE_SERVICE);
        boolean tv = pm.hasSystemFeature(PackageManager.FEATURE_LEANBACK)
                || (ui != null && ui.getCurrentModeType() == Configuration.UI_MODE_TYPE_TELEVISION);

        // 沒有電池時系統會明講 present=false；問不到就當有，寧可維持原本的觸控板
        Intent state = context.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        boolean battery = state == null || state.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true);

        double inches = 0;
        int shortDp = config.smallestScreenWidthDp;
        if (display != null) {
            DisplayMetrics dm = new DisplayMetrics();
            display.getRealMetrics(dm);
            shortDp = Math.max(shortDp, shortSideDp(dm.widthPixels, dm.heightPixels, dm.density));
            if (dm.xdpi > 0 && dm.ydpi > 0) {
                inches = Math.hypot(dm.widthPixels / dm.xdpi, dm.heightPixels / dm.ydpi);
            }
        }
        return new TouchScreenKind(touch, battery, tv, shortDp, inches);
    }

    /** 整塊螢幕的短邊。系統給 App 的寬度會先扣掉狀態列與導覽列，1080 的螢幕只剩 984，會掉到門檻以下 */
    static int shortSideDp(int widthPx, int heightPx, float density) {
        return density > 0 ? Math.round(Math.min(widthPx, heightPx) / density) : 0;
    }

    private static boolean hasTouchDevice(Context context) {
        InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (im == null) {
            return false;
        }
        for (int id : im.getInputDeviceIds()) {
            InputDevice dev = im.getInputDevice(id);
            if (dev != null && !dev.isVirtual()
                    && (dev.getSources() & InputDevice.SOURCE_TOUCHSCREEN) == InputDevice.SOURCE_TOUCHSCREEN) {
                return true;
            }
        }
        return false;
    }
}
