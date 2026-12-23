package com.limelight.binding.audio;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

// §REVIEW-1223 R8 L5：重建失敗之後要再試，但不可以每個封包都試
public class TrackRetryTest {
    @Test
    public void retriesOncePerIntervalUntilItWorks() {
        TrackRetry retry = new TrackRetry();
        assertTrue(retry.due(5_000));
        assertTrue(retry.failed(5_000));                       // 第一次失敗要記
        assertFalse(retry.due(5_999));
        assertTrue(retry.due(6_000));
        assertFalse(retry.failed(6_000));
        assertFalse(retry.due(6_500));
        assertEquals(2, retry.succeeded());
        assertTrue(retry.due(6_500));
        assertEquals(0, retry.succeeded());
    }

    @Test
    public void longOutageIsNotLoggedEverySecond() {
        TrackRetry retry = new TrackRetry();
        int logged = 0;
        for (int i = 0; i < 60; i++) {
            if (retry.failed(i * 1_000L)) {
                logged++;
            }
        }
        assertEquals(3, logged);
    }
}
