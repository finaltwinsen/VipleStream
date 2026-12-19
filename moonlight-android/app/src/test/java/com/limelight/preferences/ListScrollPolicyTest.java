package com.limelight.preferences;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class ListScrollPolicyTest {
    @Test
    public void touchUsesTheFirstVisibleRow() {
        assertEquals(40, ListScrollPolicy.anchorPosition(40, 12, -1));
    }

    @Test
    public void dpadKeepsTheSelectedRow() {
        assertEquals(45, ListScrollPolicy.anchorPosition(40, 12, 45));
        assertEquals(51, ListScrollPolicy.anchorPosition(40, 12, 51));
    }

    @Test
    public void offscreenSelectionFallsBackToTheFirstVisibleRow() {
        assertEquals(40, ListScrollPolicy.anchorPosition(40, 12, 39));
        assertEquals(40, ListScrollPolicy.anchorPosition(40, 12, 52));
    }

    @Test
    public void restoreIsClampedToTheNewList() {
        assertEquals(45, ListScrollPolicy.restorePosition(45, 62));
        assertEquals(19, ListScrollPolicy.restorePosition(45, 20));
        assertEquals(-1, ListScrollPolicy.restorePosition(-1, 62));
        assertEquals(-1, ListScrollPolicy.restorePosition(3, 0));
    }
}
