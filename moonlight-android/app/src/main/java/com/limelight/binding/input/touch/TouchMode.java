package com.limelight.binding.input.touch;

/** §TOUCH-MODE（2.1.235 起）：手指在串流畫面上的三種用法。值就是設定裡存的字串。 */
public final class TouchMode {
    /** 觸控板：滑動移動游標，點一下才按。小螢幕上比較好點準。 */
    public static final String TRACKPAD = "trackpad";
    /** 點哪裡就按哪裡，當成滑鼠送。只認滑鼠的遊戲用這個。 */
    public static final String MOUSE = "mouse";
    /** 每根手指原樣送給主機，跟直接摸那台電腦的觸控螢幕一樣。主機收不了就退回 {@link #MOUSE}。 */
    public static final String TOUCH = "touch";

    private TouchMode() {
    }

    /**
     * 第一次有這個設定時要填什麼。以前只有「當觸控板用」一個開關，而且預設開：開著的人分不出是自己選的還是沒動過，
     * 所以固定在一個地方的大觸控螢幕（電視、白板、車機）直接換成多點觸控，其他裝置照舊。關掉過的人維持當滑鼠送。
     */
    public static String initial(boolean trackpad, boolean fixedTouchScreen) {
        if (!trackpad) {
            return MOUSE;
        }
        return fixedTouchScreen ? TOUCH : TRACKPAD;
    }

    /** 看不懂的值（被別的版本寫過）當成觸控板。 */
    public static String sanitize(String stored) {
        return MOUSE.equals(stored) || TOUCH.equals(stored) ? stored : TRACKPAD;
    }
}
