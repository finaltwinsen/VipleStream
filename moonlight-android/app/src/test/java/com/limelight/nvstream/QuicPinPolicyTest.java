package com.limelight.nvstream;

import org.junit.Assert;
import org.junit.Test;

/** §QUIC-PIN（T59）：經中繼取得的 QUIC 憑證指紋可信度（規則同 QuicCertPin.h 的 C 測試）。 */
public class QuicPinPolicyTest {
    private static final String PIN = "00112233445566778899aabbccddeeff00112233445566778899AABBCCDDEEFF";

    @Test
    public void directChannelIsAlwaysTrusted() {
        Assert.assertTrue(QuicPinPolicy.channelTrusted(false, false));
        Assert.assertEquals(PIN, QuicPinPolicy.selectPin("  " + PIN + "\n", false, false));
    }

    @Test
    public void relayNeedsTlsOrPsk() {
        Assert.assertFalse(QuicPinPolicy.channelTrusted(true, false));
        Assert.assertTrue(QuicPinPolicy.channelTrusted(true, true));
    }

    @Test
    public void unverifiedRelayPinIsIgnored() {
        Assert.assertNull(QuicPinPolicy.selectPin(PIN, true, false));
        Assert.assertEquals(PIN, QuicPinPolicy.selectPin(PIN, true, true));
    }

    @Test
    public void missingOrBlankFingerprintStaysNull() {
        Assert.assertNull(QuicPinPolicy.selectPin(null, true, true));
        Assert.assertNull(QuicPinPolicy.selectPin("", true, true));
        Assert.assertNull(QuicPinPolicy.selectPin(" \r\n\t ", true, true));
    }
}
