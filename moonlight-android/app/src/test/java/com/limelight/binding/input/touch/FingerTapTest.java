package com.limelight.binding.input.touch;

import static com.limelight.binding.input.touch.FingerTap.Step.CANCEL;
import static com.limelight.binding.input.touch.FingerTap.Step.DROP;
import static com.limelight.binding.input.touch.FingerTap.Step.KEYBOARD;
import static com.limelight.binding.input.touch.FingerTap.Step.SEND;
import static com.limelight.binding.input.touch.FingerTap.Step.TOUCH_MODE;
import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class FingerTapTest {
    private final FingerTap tap = new FingerTap(300, 16);

    private void threeDown(long at) {
        assertEquals(SEND, tap.down(1, 0, 100, 100, at));
        assertEquals(SEND, tap.down(2, 1, 300, 100, at + 20));
        assertEquals(SEND, tap.down(3, 2, 500, 100, at + 40));
    }

    @Test
    public void quickTapOpensTheKeyboardAndLeavesNothingOnTheHost() {
        threeDown(1000);
        assertEquals(CANCEL, tap.up(3, 1120));
        assertEquals("the rest of the gesture never reaches the host", DROP, tap.move(1, 340, 100));
        assertEquals(DROP, tap.up(2, 1130));
        assertEquals(KEYBOARD, tap.up(1, 1140));
    }

    @Test
    public void nextGestureIsSentAgain() {
        threeDown(1000);
        tap.up(3, 1100);
        tap.up(2, 1110);
        tap.up(1, 1120);
        assertEquals(SEND, tap.down(1, 0, 10, 10, 2000));
        assertEquals(SEND, tap.move(0, 90, 90));
        assertEquals(SEND, tap.up(1, 2100));
    }

    @Test
    public void oneAndTwoFingersAlwaysGoThrough() {
        assertEquals(SEND, tap.down(1, 0, 10, 10, 0));
        assertEquals(SEND, tap.up(1, 40));
        assertEquals(SEND, tap.down(1, 0, 10, 10, 100));
        assertEquals(SEND, tap.down(2, 1, 60, 10, 110));
        assertEquals(SEND, tap.up(2, 150));
        assertEquals(SEND, tap.up(1, 160));
    }

    @Test
    public void slidingThreeFingersIsNotATap() {
        threeDown(0);
        assertEquals(SEND, tap.move(2, 500, 140));
        assertEquals(SEND, tap.up(3, 120));
        assertEquals(SEND, tap.up(2, 130));
        assertEquals(SEND, tap.up(1, 140));
    }

    @Test
    public void aLittleWobbleIsStillATap() {
        threeDown(0);
        assertEquals(SEND, tap.move(0, 108, 106));
        assertEquals(CANCEL, tap.up(3, 120));
    }

    @Test
    public void holdingIsNotATap() {
        threeDown(0);
        assertEquals(SEND, tap.up(3, 400));
        assertEquals(SEND, tap.up(1, 500));
    }

    @Test
    public void aThirdFingerLateInAPinchIsNotATap() {
        tap.down(1, 0, 100, 100, 0);
        tap.down(2, 1, 300, 100, 20);
        assertEquals(SEND, tap.down(3, 2, 500, 100, 900));
        assertEquals(SEND, tap.up(3, 960));
    }

    @Test
    public void fourFingersOpenTheTouchModePanel() {
        threeDown(0);
        assertEquals(SEND, tap.down(4, 3, 700, 100, 60));
        assertEquals(CANCEL, tap.up(4, 160));
        assertEquals(DROP, tap.up(3, 170));
        assertEquals(DROP, tap.up(2, 180));
        assertEquals(TOUCH_MODE, tap.up(1, 190));
    }

    @Test
    public void theFourthFingerCountsWhenItSlides() {
        threeDown(0);
        tap.down(4, 3, 700, 100, 60);
        assertEquals(SEND, tap.move(3, 700, 160));
        assertEquals(SEND, tap.up(4, 160));
        assertEquals(SEND, tap.up(1, 190));
    }

    @Test
    public void aFourthFingerTooLateIsNotATap() {
        threeDown(0);
        assertEquals(SEND, tap.down(4, 3, 700, 100, 400));
        assertEquals(SEND, tap.up(4, 450));
        assertEquals("three left, but there were four", SEND, tap.up(3, 460));
        assertEquals(SEND, tap.up(1, 480));
    }

    @Test
    public void fiveFingersGoToTheHost() {
        threeDown(0);
        assertEquals(SEND, tap.down(4, 3, 700, 100, 50));
        assertEquals(SEND, tap.down(5, 4, 900, 100, 60));
        assertEquals(SEND, tap.up(5, 100));
        assertEquals("four left, but there were five", SEND, tap.up(4, 110));
        assertEquals(SEND, tap.up(3, 120));
        assertEquals(SEND, tap.up(1, 130));
    }

    @Test
    public void cancelledGestureLeavesNoTrace() {
        threeDown(0);
        tap.up(3, 50);
        tap.reset();
        assertEquals(SEND, tap.down(1, 7, 10, 10, 60));
        assertEquals(SEND, tap.up(1, 90));
    }
}
