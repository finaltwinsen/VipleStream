package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class HostVersionTest {
    private static boolean outdated(String host, String app) {
        return HostVersion.isOutdated(true, true, host, app);
    }

    @Test
    public void comparesSegmentsAsNumbers() {
        assertTrue(outdated("2.1.9", "2.1.10"));
        assertFalse(outdated("2.1.10", "2.1.9"));
        assertTrue(outdated("2.1.195", "2.1.196"));
        assertTrue(outdated("1.9.999", "2.0.0"));
        assertFalse(outdated("2.1.196", "2.1.196"));
        assertFalse(outdated("2.1.197", "2.1.196"));
        assertFalse(outdated("2.1.0196", "2.1.196"));
    }

    @Test
    public void missingSegmentsAreZero() {
        assertFalse(outdated("2.1", "2.1.0"));
        assertFalse(outdated("2.1.0.0", "2.1"));
        assertTrue(outdated("2.1", "2.1.1"));
        assertTrue(outdated("2.1.196", "2.1.196.1"));
    }

    @Test
    public void trimsSpacesAndLeadingV() {
        assertTrue(outdated(" v2.1.195\n", "2.1.196"));
        assertFalse(outdated("V2.1.196", "v2.1.196 "));
        assertEquals("2.1.195", HostVersion.display(" v2.1.195\n"));
    }

    @Test
    public void onlyOnlineVipleStreamHosts() {
        assertFalse(HostVersion.isOutdated(false, true, "2.1.195", "2.1.196"));
        assertFalse(HostVersion.isOutdated(false, true, null, "2.1.196"));
        assertFalse(HostVersion.isOutdated(true, false, "2.1.195", "2.1.196"));
        assertFalse(HostVersion.isOutdated(true, false, null, "2.1.196"));
    }

    @Test
    public void hostWithoutVersionIsOld() {
        assertTrue(outdated(null, "2.1.196"));
        assertTrue(outdated("", "2.1.196"));
        assertTrue(outdated("  ", "2.1.196"));
        assertEquals("?", HostVersion.display(null));
        assertEquals("?", HostVersion.display(""));
    }

    @Test
    public void malformedVersionIsNeverFlaggedNorShown() {
        String[] bad = {
                "2", "v", "2.", ".1", "2..1", "2.1.x", "2.1.1.1.1", "2.1-beta", "2.1 .1", "-2.1", "vv2.1",
                "<b>1.0</b>", "1.0\n1.0", "1.9999999999", "\u0661.\u0662",
        };
        for (String v : bad) {
            assertFalse(v, outdated(v, "2.1.196"));
            assertEquals(v, "?", HostVersion.display(v));
        }
        assertFalse(outdated("1.0.0", "dev"));
        assertFalse(outdated(null, null));
    }

    @Test
    public void onlyHostsThatCanChangeTheRateMidStream() {
        assertTrue(HostVersion.canChangeRateMidStream("2.1.27"));
        assertTrue(HostVersion.canChangeRateMidStream("2.1.139"));
        assertTrue(HostVersion.canChangeRateMidStream("v2.1.196"));
        assertTrue(HostVersion.canChangeRateMidStream("3.0"));
        assertFalse(HostVersion.canChangeRateMidStream("2.1.26"));
        assertFalse(HostVersion.canChangeRateMidStream("2.1.1"));
        assertFalse(HostVersion.canChangeRateMidStream("2.1"));
        assertFalse(HostVersion.canChangeRateMidStream("1.9.999"));
        // 跟「主機比較舊」相反：不知道版號就當作不行
        assertFalse(HostVersion.canChangeRateMidStream(null));
        assertFalse(HostVersion.canChangeRateMidStream(""));
        assertFalse(HostVersion.canChangeRateMidStream("?"));
        assertFalse(HostVersion.canChangeRateMidStream("2.1.x"));
    }

    @Test
    public void longestSegmentsDoNotOverflow() {
        assertTrue(outdated("2.999999998", "2.999999999"));
        assertFalse(outdated("999999999.0", "2.1.196"));
    }
}
