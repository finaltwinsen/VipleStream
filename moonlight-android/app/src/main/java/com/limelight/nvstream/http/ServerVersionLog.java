package com.limelight.nvstream.http;

import com.limelight.utils.VrLaunchPolicy;

/**
 * §VIPLE-SRV-VER：開場 log 的主機版本行，格式照桌面 streaming/session.cpp。
 * 只吃 /serverinfo 的字串與旗標，不依賴 Android API，方便 JVM 單元測試。
 */
public final class ServerVersionLog {
    private ServerVersionLog() {
    }

    /**
     * 回傳一行 [VIPLE-SRV-VER] ...。舊主機沒有版號時 viplestream=none；gfe 的點換成底線，
     * 避免匿名化時被當成 IPv4；兩個字串的控制字元換成空白，平台只印認得的固定字串。
     */
    public static String format(String vipleStreamVersion, String gfeVersion, String platform,
                                int vipleStreamVr, boolean displayModeSwitchable, boolean vipleStreamPeer) {
        final String viplestream;
        if (vipleStreamVersion == null || vipleStreamVersion.isEmpty()) {
            viplestream = "none";
        } else {
            viplestream = scrub(vipleStreamVersion);
        }

        final String gfe = scrub(gfeVersion).replace('.', '_');

        final String hostPlatform;
        if ("windows".equals(platform)) {
            hostPlatform = "windows";
        } else if ("linux".equals(platform)) {
            hostPlatform = "linux";
        } else if ("macos".equals(platform)) {
            hostPlatform = "macos";
        } else if (displayModeSwitchable) {
            hostPlatform = "windows";
        } else {
            hostPlatform = "unknown";
        }

        final int pcvr = (vipleStreamVr & VrLaunchPolicy.SERVER_CAP_PCVR) != 0 ? 1 : 0;
        return "[VIPLE-SRV-VER] viplestream=" + viplestream
                + " gfe=" + gfe
                + " platform=" + hostPlatform
                + " (pcvr=" + pcvr
                + " switchable=" + (displayModeSwitchable ? 1 : 0)
                + " viple=" + (vipleStreamPeer ? 1 : 0) + ")";
    }

    // 跟桌面 scrubServerLog 一樣：C0 控制字元與 DEL 換成空白，不另做其他過濾。
    private static String scrub(String text) {
        if (text == null || text.isEmpty()) {
            return "";
        }
        StringBuilder out = new StringBuilder(text.length());
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            out.append(c < 0x20 || c == 0x7F ? ' ' : c);
        }
        return out.toString();
    }
}
