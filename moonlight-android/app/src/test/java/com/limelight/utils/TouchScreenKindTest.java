package com.limelight.utils;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class TouchScreenKindTest {
    private static boolean fixed(boolean touch, boolean battery, boolean tv, int widthDp, double inches) {
        return new TouchScreenKind(touch, battery, tv, widthDp, inches).fixed();
    }

    @Test
    public void phonesAndTabletsKeepTheTrackpad() {
        assertFalse("phone", fixed(true, true, false, 411, 6.3));
        assertFalse("unfolded phone", fixed(true, true, false, 840, 8.0));
        assertFalse("largest tablet", fixed(true, true, false, 924, 14.6));
    }

    @Test
    public void panelsAreFixedEvenWhenTheFirmwareHidesPartOfIt() {
        assertTrue("no battery", fixed(true, false, false, 720, 9.2));
        assertTrue("reports a battery it does not have, 4K layout", fixed(true, true, false, 1080, 13.8));
        assertTrue("reports a battery, says its real size", fixed(true, true, false, 720, 65));
        assertTrue("television build with a touch frame", fixed(true, true, true, 540, 13.8));
    }

    @Test
    public void systemBarsDoNotMakeTheScreenSmaller() {
        assertEquals(1080, TouchScreenKind.shortSideDp(1920, 1080, 1f));
        assertEquals("portrait 4K", 1080, TouchScreenKind.shortSideDp(2160, 3840, 2f));
        assertEquals("largest tablet", 924, TouchScreenKind.shortSideDp(2960, 1848, 2f));
        assertEquals("no density reported", 0, TouchScreenKind.shortSideDp(1920, 1080, 0f));
    }

    @Test
    public void withoutTouchThereIsNothingToDecide() {
        assertFalse(fixed(false, false, true, 1080, 65));
    }

    @Test
    public void logLineSaysWhy() {
        assertEquals("touchscreen=1 battery=0 tv=0 sw=1080dp diag=65.0in fixed=1",
                new TouchScreenKind(true, false, false, 1080, 65).toString());
    }
}
