package com.limelight.nvstream;

import java.util.ArrayList;
import java.util.List;

/**
 * §TIPS（2.1.188 起）：串流轉場（按下程式到第一張畫面、自動重新連線的等待）時隨機顯示的一條操作說明。
 * 這裡是純邏輯，不依賴 Android；文字與裝置偵測在 utils.StreamTipText。
 *
 * 只列程式裡真的有的操作：鍵盤是 Game.handleSpecialKeys、手把是 ControllerHandler、觸控是 Game 的三指手勢與
 * RelativeTouchContext／AbsoluteTouchContext、設定的「觸控方式」（TouchMode）、Quest 是 viple-openxr 的 qxr_xr_input。改了那邊要回來改這裡。
 */
public final class StreamTips {
    public enum Tip {
        QUIT_GAMEPAD, QUIT_KEYBOARD, QUIT_BACK_GESTURE, QUIT_BACK_KEY, QUIT_EXTERNAL_BUTTON, QUIT_GLASSES_BUTTON, QUIT_QUEST_MENU,
        KEY_STATS, KEY_GRAB, KEY_CURSOR,
        PAD_MOUSE,
        TOUCH_KEYBOARD, TRACKPAD_TAP, TRACKPAD_SCROLL, TRACKPAD_DRAG, TOUCH_MODE, DIRECT_TAP, NATIVE_TOUCH,
        OSC_LAYOUT, PIP,
        GLASSES_RECENTER, GLASSES_TRIGGER,
        QUEST_DASHBOARD
    }

    /** 這一場的裝置與設定。沒填的就是沒有。 */
    public static final class Device {
        public boolean touch;            // 有觸控螢幕（Quest 的 2D 面板不算）
        public boolean keyboard;         // 接著實體鍵盤
        public boolean gamepad;          // 接著實體手把
        public boolean padMouse;         // 設定「手把當滑鼠」開著
        public boolean trackpad;         // 觸控當觸控板用
        public boolean nativeTouch;      // 手指原樣送給主機（多點觸控）
        public boolean onscreenPad;      // 螢幕上的虛擬手把開著
        public boolean pip;              // 回主畫面會進子母畫面
        public boolean externalDisplay;  // 畫面在外接顯示器或眼鏡上，手機當觸控板
        public boolean glassesVr;        // 眼鏡上看 VR，手機當控制器
        public boolean questImmersive;   // Quest 的沉浸式串流（VrStreamActivity）
        public boolean pcvr;             // 同上，而且是 PC VR（2D 影像那一種沒有輸入）
    }

    private StreamTips() {
    }

    /** 可以列的清單。「怎麼結束串流」放兩次，出現的機會加倍；一個裝置只列一種結束方式。 */
    public static List<Tip> candidates(Device d) {
        List<Tip> out = new ArrayList<>();
        Tip quit = quitTip(d);
        out.add(quit);
        out.add(quit);

        if (d.questImmersive) {
            if (d.pcvr) {
                out.add(Tip.QUEST_DASHBOARD);
            }
            return out;
        }
        if (d.glassesVr) {
            // 手機畫面是控制器按鈕，觸控手勢與鍵盤滑鼠的操作在這裡都用不到
            out.add(Tip.GLASSES_RECENTER);
            out.add(Tip.GLASSES_TRIGGER);
            return out;
        }

        if (d.keyboard) {
            out.add(Tip.KEY_STATS);
            out.add(Tip.KEY_GRAB);
            out.add(Tip.KEY_CURSOR);
        }
        if (d.gamepad && d.padMouse) {
            out.add(Tip.PAD_MOUSE);
        }
        if (d.touch) {
            out.add(Tip.TOUCH_KEYBOARD);
            if (d.trackpad || d.externalDisplay) {
                out.add(Tip.TRACKPAD_TAP);
                out.add(Tip.TRACKPAD_SCROLL);
                out.add(Tip.TRACKPAD_DRAG);
                if (!d.externalDisplay) {
                    out.add(Tip.TOUCH_MODE);
                }
            }
            else if (d.nativeTouch) {
                out.add(Tip.NATIVE_TOUCH);
            }
            else {
                out.add(Tip.DIRECT_TAP);
            }
            if (d.onscreenPad) {
                out.add(Tip.OSC_LAYOUT);
            }
        }
        if (d.pip && !d.externalDisplay) {
            out.add(Tip.PIP);
        }
        return out;
    }

    private static Tip quitTip(Device d) {
        if (d.questImmersive) {
            return Tip.QUIT_QUEST_MENU;
        }
        if (d.glassesVr) {
            return Tip.QUIT_GLASSES_BUTTON;
        }
        if (d.externalDisplay) {
            return Tip.QUIT_EXTERNAL_BUTTON;
        }
        if (d.gamepad) {
            return Tip.QUIT_GAMEPAD;
        }
        if (d.keyboard) {
            return Tip.QUIT_KEYBOARD;
        }
        return d.touch ? Tip.QUIT_BACK_GESTURE : Tip.QUIT_BACK_KEY;
    }

    /** r＝[0, 1) 的亂數；超出範圍也不會讀到外面。清單是空的回 null。 */
    public static Tip pick(List<Tip> list, double r) {
        if (list.isEmpty()) {
            return null;
        }
        int at = (int) (r * list.size());
        return list.get(Math.max(0, Math.min(at, list.size() - 1)));
    }

    /** 一條操作說明至少要看得到多久才讀得完；跟桌面、頭盔的 LoadingGate::kMinReadMs 一樣。 */
    public static final long MIN_READ_MS = 4000;

    /** 那一條出現過、但還沒看滿 {@link #MIN_READ_MS}。shownAt＝0 是還沒出現過：沒看到開頭的就不補了。 */
    public static boolean unread(String tip, long shownAt, long now) {
        return tip != null && !tip.isEmpty() && shownAt != 0 && now - shownAt < MIN_READ_MS;
    }

    /** 等待對話框的內文：階段文字會一直換，操作說明固定在下面。 */
    public static String compose(String message, String tip) {
        if (tip == null || tip.isEmpty()) {
            return message;
        }
        return message == null || message.isEmpty() ? tip : message + "\n\n" + tip;
    }
}
