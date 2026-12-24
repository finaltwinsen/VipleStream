package com.limelight.utils;

/**
 * MotionEvent.FLAG_CANCELED 是 Android 13（API 33）才新增的旗標。
 * 常數本身會被編譯器內嵌，舊版不會因此找不到欄位；但舊版沒有這個旗標的語意，
 * 所以 API 32 以下一律不把 ACTION_UP／ACTION_POINTER_UP 當成取消。
 */
public final class TouchCancelPolicy {
    // 與 android.view.MotionEvent.FLAG_CANCELED（API 33）相同。
    private static final int MOTION_EVENT_FLAG_CANCELED = 0x20;
    private static final int API_TIRAMISU = 33;

    private TouchCancelPolicy() {
    }

    public static boolean isCanceled(int sdkInt, int motionEventFlags) {
        return sdkInt >= API_TIRAMISU && (motionEventFlags & MOTION_EVENT_FLAG_CANCELED) != 0;
    }
}
