package com.limelight.binding.input;

import org.junit.Test;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class KeyboardBackPolicyTest {
    private static final int SCAN_BACK = 158;

    @Test
    public void escKeyReportedAsBackIsAlwaysEscape() {
        assertTrue(KeyboardBackPolicy.isEscape(true, false, KeyboardBackPolicy.SCAN_ESC, false, false));
        assertTrue(KeyboardBackPolicy.isEscape(true, false, KeyboardBackPolicy.SCAN_ESC, true, true));
    }

    @Test
    public void backKeyOnKeyboardFollowsTheSetting() {
        assertTrue(KeyboardBackPolicy.isEscape(true, false, SCAN_BACK, true, true));
        assertFalse(KeyboardBackPolicy.isEscape(true, false, SCAN_BACK, false, true));
    }

    @Test
    public void tvRemoteWithKeyboardCanStillLeave() {
        assertFalse(KeyboardBackPolicy.isEscape(true, false, SCAN_BACK, true, false));
    }

    @Test
    public void gesturesRemotesAndPadsKeepBack() {
        assertFalse(KeyboardBackPolicy.isEscape(true, true, 0, true, true));
        assertFalse(KeyboardBackPolicy.isEscape(false, false, SCAN_BACK, true, true));
        assertFalse(KeyboardBackPolicy.isEscape(false, false, KeyboardBackPolicy.SCAN_ESC, true, true));
    }
}
