package com.limelight.utils;

import android.content.Context;
import android.content.pm.PackageManager;
import android.hardware.input.InputManager;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.view.InputDevice;

import com.limelight.R;
import com.limelight.binding.input.driver.UsbDriverService;
import com.limelight.binding.input.touch.TouchMode;
import com.limelight.nvstream.StreamTips;
import com.limelight.nvstream.StreamTips.Tip;
import com.limelight.preferences.PreferenceConfiguration;

/** §TIPS（2.1.188 起）：看這台裝置有什麼、把挑到的那一條換成介面語言。要列哪些在 {@link StreamTips}。 */
public final class StreamTipText {
    private StreamTipText() {
    }

    /** 隨機挑一條，回「提示：……」。 */
    public static String random(Context context, StreamTips.Device device) {
        Tip tip = StreamTips.pick(StreamTips.candidates(device), Math.random());
        return tip == null ? "" : context.getString(R.string.stream_tip_format, text(context, tip));
    }

    /** 一般串流（Game）的裝置狀態；外接顯示器與眼鏡由呼叫端補。 */
    public static StreamTips.Device detect(Context context, PreferenceConfiguration pref) {
        StreamTips.Device d = new StreamTips.Device();
        boolean quest = QuestSupport.isQuest(context);
        d.touch = !quest && context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_TOUCHSCREEN);
        d.padMouse = pref.mouseEmulation;
        d.trackpad = pref.touchscreenTrackpad;
        d.nativeTouch = TouchMode.TOUCH.equals(pref.touchMode);
        d.onscreenPad = pref.onscreenController;
        d.pip = pref.enablePip && !quest;

        InputManager im = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (im != null) {
            for (int id : im.getInputDeviceIds()) {
                InputDevice dev = im.getInputDevice(id);
                if (dev == null || dev.isVirtual()) {
                    continue;
                }
                // 不用 ControllerHandler.isGameControllerDevice：它把手機的電源鍵這類非字母鍵盤也當成手把
                boolean pad = has(dev, InputDevice.SOURCE_GAMEPAD) || has(dev, InputDevice.SOURCE_JOYSTICK);
                if (pad) {
                    d.gamepad = true;
                }
                else if (has(dev, InputDevice.SOURCE_KEYBOARD) && dev.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC) {
                    d.keyboard = true;
                }
            }
        }
        if (!d.gamepad && pref.usbDriver) {
            // 由 app 自己驅動的 USB 手把不會出現在 InputDevice 裡
            UsbManager usb = (UsbManager) context.getSystemService(Context.USB_SERVICE);
            if (usb != null) {
                for (UsbDevice dev : usb.getDeviceList().values()) {
                    if (UsbDriverService.shouldClaimDevice(dev, false)) {
                        d.gamepad = true;
                        break;
                    }
                }
            }
        }
        return d;
    }

    private static boolean has(InputDevice dev, int source) {
        return (dev.getSources() & source) == source;
    }

    private static String text(Context c, Tip tip) {
        switch (tip) {
            case QUIT_GAMEPAD:
                return c.getString(R.string.stream_tip_quit_combo, "Start+Select+L1+R1");
            case QUIT_KEYBOARD:
                return c.getString(R.string.stream_tip_quit_combo, "Ctrl+Alt+Shift+Q");
            case QUIT_BACK_GESTURE:
                return c.getString(R.string.stream_tip_quit_back_gesture);
            case QUIT_BACK_KEY:
                return c.getString(R.string.stream_tip_quit_back_key);
            case QUIT_EXTERNAL_BUTTON:
                return c.getString(R.string.stream_tip_quit_phone_button, c.getString(R.string.external_display_exit));
            case QUIT_GLASSES_BUTTON:
                return c.getString(R.string.stream_tip_quit_phone_button, c.getString(R.string.glasses_vr_end));
            case QUIT_QUEST_MENU:
                return c.getString(R.string.stream_tip_quit_quest);
            case KEY_STATS:
                return c.getString(R.string.stream_tip_key_stats, "Ctrl+Alt+Shift+S");
            case KEY_GRAB:
                return c.getString(R.string.stream_tip_key_grab, "Ctrl+Alt+Shift+Z");
            case KEY_CURSOR:
                return c.getString(R.string.stream_tip_key_cursor, "Ctrl+Alt+Shift+C");
            case PAD_MOUSE:
                return c.getString(R.string.stream_tip_pad_mouse);
            case TOUCH_KEYBOARD:
                return c.getString(R.string.stream_tip_touch_keyboard);
            case TRACKPAD_TAP:
                return c.getString(R.string.stream_tip_trackpad_tap);
            case TRACKPAD_SCROLL:
                return c.getString(R.string.stream_tip_trackpad_scroll);
            case TRACKPAD_DRAG:
                return c.getString(R.string.stream_tip_trackpad_drag);
            case TOUCH_MODE:
                return c.getString(R.string.stream_tip_touch_mode, c.getString(R.string.title_touch_mode));
            case NATIVE_TOUCH:
                return c.getString(R.string.stream_tip_native_touch);
            case DIRECT_TAP:
                return c.getString(R.string.stream_tip_direct_tap);
            case OSC_LAYOUT:
                return c.getString(R.string.stream_tip_osc_layout);
            case PIP:
                return c.getString(R.string.stream_tip_pip);
            case GLASSES_RECENTER:
                return c.getString(R.string.stream_tip_glasses_recenter, c.getString(R.string.glasses_vr_recenter));
            case GLASSES_TRIGGER:
                return c.getString(R.string.stream_tip_glasses_trigger, c.getString(R.string.glasses_vr_trigger));
            case QUEST_DASHBOARD:
                return c.getString(R.string.stream_tip_quest_dashboard);
            default:
                return "";
        }
    }
}
