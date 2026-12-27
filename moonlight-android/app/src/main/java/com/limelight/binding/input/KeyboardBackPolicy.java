package com.limelight.binding.input;

/**
 * §KEY-BACK-ESC：有些實體鍵盤（或廠商的系統）把 Esc 送成「返回」。照系統的意思做會直接離開串流，使用者看到的是
 * Esc 被手機吃掉。這裡決定要不要把這顆返回鍵當成 Esc 送給主機。
 */
public final class KeyboardBackPolicy {
    /** Linux 的 KEY_ESC：掃描碼是 1 代表按下去的真的是 Esc 那顆鍵 */
    public static final int SCAN_ESC = 1;

    private KeyboardBackPolicy() {}

    /**
     * @param fullKeyboard     來自有字母鍵的實體鍵盤（不是遙控器、手把、滑鼠，也不是系統的虛擬裝置）
     * @param virtualHardKey   螢幕上的導覽鍵或返回手勢（FLAG_VIRTUAL_HARD_KEY）
     * @param scanCode         KeyEvent.getScanCode()
     * @param capture          設定「擷取系統鍵盤快速鍵」有開
     * @param otherWayOut      有觸控螢幕，還能用手勢離開串流。電視盒的鍵盤遙控器只有返回鍵可以離開，不可以拿走
     */
    public static boolean isEscape(boolean fullKeyboard, boolean virtualHardKey, int scanCode, boolean capture, boolean otherWayOut) {
        if (!fullKeyboard || virtualHardKey) {
            return false;
        }
        return scanCode == SCAN_ESC || (capture && otherWayOut);
    }
}
