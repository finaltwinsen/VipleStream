package com.limelight.binding.input.touch;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class TouchModeTest {
    @Test
    public void bigFixedScreensStartWithDirectTouch() {
        assertEquals(TouchMode.TOUCH, TouchMode.initial(true, true));
        assertEquals(TouchMode.TRACKPAD, TouchMode.initial(true, false));
    }

    @Test
    public void whoeverTurnedTheTrackpadOffKeepsTheMouse() {
        assertEquals(TouchMode.MOUSE, TouchMode.initial(false, false));
        assertEquals(TouchMode.MOUSE, TouchMode.initial(false, true));
    }

    @Test
    public void unknownValuesAreTheTrackpad() {
        assertEquals(TouchMode.TOUCH, TouchMode.sanitize("touch"));
        assertEquals(TouchMode.MOUSE, TouchMode.sanitize("mouse"));
        assertEquals(TouchMode.TRACKPAD, TouchMode.sanitize("trackpad"));
        assertEquals(TouchMode.TRACKPAD, TouchMode.sanitize("something else"));
        assertEquals(TouchMode.TRACKPAD, TouchMode.sanitize(null));
    }
}
