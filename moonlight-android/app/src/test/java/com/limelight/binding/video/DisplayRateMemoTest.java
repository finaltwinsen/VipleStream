// §DISP-RATE-WATCH：記下的更新率上限有有效期（純邏輯，不需要 Android）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class DisplayRateMemoTest {
    private static final long NOW = 1_700_000_000_000L;

    @Test
    public void recentRecordIsUsed() {
        Assert.assertTrue(DisplayRateMemo.isFresh(NOW, NOW));
        Assert.assertTrue(DisplayRateMemo.isFresh(NOW - DisplayRateMemo.MAX_AGE_MS + 1, NOW));
    }

    @Test
    public void oldOrUndatedRecordExpires() {
        Assert.assertFalse(DisplayRateMemo.isFresh(NOW - DisplayRateMemo.MAX_AGE_MS, NOW));
        Assert.assertFalse(DisplayRateMemo.isFresh(0, NOW));        // 沒有時間的舊格式
        Assert.assertFalse(DisplayRateMemo.isFresh(NOW + 1, NOW));  // 時鐘被調回去
    }
}
