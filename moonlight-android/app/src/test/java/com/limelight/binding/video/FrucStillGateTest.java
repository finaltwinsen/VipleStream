package com.limelight.binding.video;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class FrucStillGateTest {
    private static final long MS = 1_000_000L;

    private final FrucStillGate gate = new FrucStillGate();

    @Test
    public void stillPictureIsSkippedFromTheFourthFrame() {
        for (int i = 1; i <= 100; i++) {
            assertEquals("frame " + i, i >= 4, gate.onFrame(true));
        }
    }

    @Test
    public void movementIsInterpolatedAtOnce() {
        for (int i = 0; i < 100; i++) {
            gate.onFrame(true);
        }
        assertFalse(gate.onFrame(false));
        assertFalse(gate.onFrame(true));
        assertFalse(gate.onFrame(true));
        assertFalse(gate.onFrame(true));
        assertTrue(gate.onFrame(true));
    }

    /** 30 fps 的遊戲用 45 fps 串流：每三張有一張跟前一張一樣，不可以略過。 */
    @Test
    public void gamesSlowerThanTheStreamAreNeverSkipped() {
        for (int i = 0; i < 300; i++) {
            assertFalse(gate.onFrame(i % 3 == 0));
        }
        // 15 fps 的遊戲用 60 fps 串流：連三張一樣
        for (int i = 0; i < 300; i++) {
            assertFalse(gate.onFrame(i % 4 != 0));
        }
    }

    @Test
    public void displayRateIsNotJudgedWhileShowingAStillPicture() {
        assertFalse(gate.recentlySkipped(-5L));
        assertFalse(gate.recentlySkipped(Long.MAX_VALUE));
        gate.noteSkipped(-10 * MS);  // System.nanoTime() 可以是負的
        assertTrue(gate.recentlySkipped(20 * MS));
        assertTrue(gate.recentlySkipped(2_900 * MS));
        assertFalse(gate.recentlySkipped(3_000 * MS));
    }
}
