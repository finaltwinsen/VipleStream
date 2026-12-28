package com.limelight.nvstream;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class HostInputPolicyTest {
    private static String off(int serverInput) {
        return HostInputPolicy.turnedOff(serverInput, "mouse", "keyboard", "gamepad", ", ");
    }

    @Test
    public void nothingToSayWhenEverythingIsOn() {
        assertEquals("an older host sends 1", "", off(1));
        assertEquals("a host that says nothing", "", off(0));
    }

    @Test
    public void namesWhatTheHostIgnores() {
        assertEquals("mouse", off(1 | 4));
        assertEquals("keyboard", off(1 | 2));
        assertEquals("mouse, keyboard, gamepad", off(1 | 2 | 4 | 8));
    }
}
