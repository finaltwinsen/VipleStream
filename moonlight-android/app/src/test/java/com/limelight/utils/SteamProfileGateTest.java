package com.limelight.utils;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class SteamProfileGateTest {
    private static final String LAN = "192.0.2.1:47989";
    private static final String VPN = "198.51.100.1:47989";

    private final SteamProfileGate gate = new SteamProfileGate();

    @Test
    public void asksOnlyAReachablePeer() {
        assertFalse(gate.begin(false, true, LAN, 0));   // 上游的主機沒有這個功能
        assertFalse(gate.begin(true, false, LAN, 0));   // 還不知道在不在線上，或只能經中繼
        assertFalse(gate.begin(true, true, null, 0));
        assertTrue(gate.begin(true, true, LAN, 0));
    }

    @Test
    public void onlyOneRequestAtATime() {
        assertTrue(gate.begin(true, true, LAN, 0));
        assertFalse(gate.begin(true, true, VPN, 60000));
    }

    @Test
    public void anAnswerIsFinal() {
        assertTrue(gate.begin(true, true, LAN, 0));
        gate.finished(true);
        assertFalse(gate.begin(true, true, LAN, 3600000));
        assertFalse(gate.begin(true, true, VPN, 3600000));
    }

    @Test
    public void aNewAddressIsTriedRightAway() {
        assertTrue(gate.begin(true, true, LAN, 0));
        gate.finished(false);
        assertFalse(gate.begin(true, true, LAN, 1500));
        assertTrue(gate.begin(true, true, VPN, 1500));
        gate.finished(true);
        assertFalse(gate.begin(true, true, LAN, 60000));
    }

    @Test
    public void theSameAddressWaitsBeforeARetry() {
        assertTrue(gate.begin(true, true, LAN, 1000));
        gate.finished(false);
        assertFalse(gate.begin(true, true, LAN, 1000 + SteamProfileGate.RETRY_MS - 1));
        assertTrue(gate.begin(true, true, LAN, 1000 + SteamProfileGate.RETRY_MS));
    }
}
