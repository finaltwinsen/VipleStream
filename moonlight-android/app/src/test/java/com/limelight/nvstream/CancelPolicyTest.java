package com.limelight.nvstream;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

// §REVIEW-1223 R8 M1：連線失敗不可以把接續中的遊戲關掉
public class CancelPolicyTest {
    @Test
    public void userLeavingWithoutAFailureStillCancels() {
        assertTrue(CancelPolicy.sendOnLeave(false, -1));
        assertTrue(CancelPolicy.sendOnLeave(false, 1_000));
        assertTrue(CancelPolicy.sendOnLeave(false, 3_600_000));
    }

    @Test
    public void failedConnectionKeepsAnAppWeDidNotStart() {
        assertFalse(CancelPolicy.sendOnLeave(true, -1));
    }

    @Test
    public void failedConnectionReleasesTheAppWeJustStarted() {
        assertTrue(CancelPolicy.sendOnLeave(true, 0));
        assertTrue(CancelPolicy.sendOnLeave(true, 20_000));
        // 主機這時已經自己放掉了，在跑的可能是別的場次
        assertFalse(CancelPolicy.sendOnLeave(true, CancelPolicy.FRESH_LAUNCH_MS));
    }
}
