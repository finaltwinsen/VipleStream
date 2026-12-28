package com.limelight.nvstream;

/**
 * §INPUT-OFF（2.1.235 起）：主機設定可以把鍵盤、滑鼠、手把的輸入各自關掉。關掉之後封包照收但不執行，在這一端看起來
 * 就像觸控或鍵盤壞了，所以開場要說。值來自 /serverinfo 的 VipleStreamInput；舊主機沒有這幾個位元，當成都開著。
 */
public final class HostInputPolicy {
    static final int KEYBOARD_OFF = 0x2;
    static final int MOUSE_OFF = 0x4;    // 觸控與筆也算在內
    static final int GAMEPAD_OFF = 0x8;

    private HostInputPolicy() {
    }

    /** 關掉的項目串成一句；都開著回空字串 */
    public static String turnedOff(int serverInput, String mouse, String keyboard, String gamepad, String separator) {
        StringBuilder out = new StringBuilder();
        append(out, (serverInput & MOUSE_OFF) != 0, mouse, separator);
        append(out, (serverInput & KEYBOARD_OFF) != 0, keyboard, separator);
        append(out, (serverInput & GAMEPAD_OFF) != 0, gamepad, separator);
        return out.toString();
    }

    private static void append(StringBuilder out, boolean off, String name, String separator) {
        if (off) {
            if (out.length() > 0) {
                out.append(separator);
            }
            out.append(name);
        }
    }
}
