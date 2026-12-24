package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;

import org.junit.Test;

public class ServerVersionLogTest {
    private static final int PCVR = 0x02;

    private static String format(String viple, String gfe, String platform,
                                 int vrCaps, boolean switchable, boolean viplePeer) {
        return ServerVersionLog.format(viple, gfe, platform, vrCaps, switchable, viplePeer);
    }

    @Test
    public void printsTheDesktopFormatWithHostFlags() {
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe=7_1_431_-1 platform=windows (pcvr=1 switchable=1 viple=1)",
                format("2.1.198", "7.1.431.-1", "windows", PCVR, true, true));
    }

    @Test
    public void oldHostWithoutVersionPrintsNoneAndEmptyGfe() {
        assertEquals("[VIPLE-SRV-VER] viplestream=none gfe= platform=unknown (pcvr=0 switchable=0 viple=0)",
                format(null, null, null, 0, false, false));
        assertEquals("[VIPLE-SRV-VER] viplestream=none gfe= platform=unknown (pcvr=0 switchable=0 viple=0)",
                format("", "", "", 0, false, false));
    }

    @Test
    public void platformComesFromThePlatformFieldOrSwitchableFallback() {
        // 新版 /serverinfo 直接給平台，蓋過能力推測
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=linux (pcvr=0 switchable=1 viple=1)",
                format("2.1.198", "", "linux", 0, true, true));
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=macos (pcvr=0 switchable=0 viple=1)",
                format("2.1.198", "", "macos", 0, false, true));
        // 2.1.141 以前沒有平台欄位：只有 Windows 會宣告 DisplayModeSwitchable
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.140 gfe= platform=windows (pcvr=1 switchable=1 viple=1)",
                format("2.1.140", "", null, PCVR, true, true));
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.140 gfe= platform=unknown (pcvr=1 switchable=0 viple=1)",
                format("2.1.140", "", null, PCVR, false, true));
    }

    @Test
    public void unknownPlatformTextIsNotPrinted() {
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=unknown (pcvr=0 switchable=0 viple=1)",
                format("2.1.198", "", "Windows\nignore", 0, false, true));
    }

    @Test
    public void pcvrIsBitTwoOnly() {
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=windows (pcvr=1 switchable=0 viple=1)",
                format("2.1.198", "", "windows", PCVR, false, true));
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=windows (pcvr=0 switchable=0 viple=1)",
                format("2.1.198", "", "windows", 0x01, false, true));
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 gfe= platform=windows (pcvr=1 switchable=0 viple=1)",
                format("2.1.198", "", "windows", 0x03, false, true));
    }

    @Test
    public void scrubsControlCharactersAndReplacesGfeDots() {
        String line = format("2.1.198\nfake", "7.1.431.-1\tonly", "linux", 0, false, true);
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 fake gfe=7_1_431_-1 only platform=linux (pcvr=0 switchable=0 viple=1)",
                line);
        assertFalse(line.contains("\n"));
        assertFalse(line.contains("\t"));
        assertEquals("[VIPLE-SRV-VER] viplestream=2.1.198 x gfe=a b platform=windows (pcvr=0 switchable=0 viple=0)",
                format("2.1.198\u0001x", "a\u007Fb", "windows", 0, false, false));
    }
}
