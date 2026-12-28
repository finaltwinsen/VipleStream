// §FRUC-SLOW：純邏輯，跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucSlowMemoPolicyTest {
    private static final long NOW = 1_700_000_000_000L;

    @Test
    public void freshRecordExpiresAfterValidity() {
        Assert.assertTrue(FrucSlowMemoPolicy.isFresh(NOW, NOW));
        Assert.assertTrue(FrucSlowMemoPolicy.isFresh(NOW - FrucSlowMemoPolicy.VALID_MS + 1, NOW));
        Assert.assertFalse(FrucSlowMemoPolicy.isFresh(NOW - FrucSlowMemoPolicy.VALID_MS, NOW));
        Assert.assertFalse(FrucSlowMemoPolicy.isFresh(0, NOW));
        Assert.assertFalse(FrucSlowMemoPolicy.isFresh(NOW + 1, NOW));
    }

    @Test
    public void appUpdateDoesNotReuseTheRecord() {
        Assert.assertTrue(FrucSlowMemoPolicy.versionMatches(21246, 21246));
        Assert.assertFalse(FrucSlowMemoPolicy.versionMatches(21246, 21247));
        Assert.assertFalse(FrucSlowMemoPolicy.versionMatches(0, 0));
    }

    @Test
    public void sameOrHeavierSettingsAreBlockedLighterCanRetry() {
        // 1080p60 補不動：同樣與更重的（4K60、1080p120）先不補；較輕的（720p60、1080p30）仍可試
        Assert.assertTrue(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 1920, 1080, 60));
        Assert.assertTrue(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 3840, 2160, 60));
        Assert.assertTrue(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 1920, 1080, 120));
        Assert.assertTrue(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 1920, 1200, 60));
        Assert.assertFalse(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 1280, 720, 60));
        Assert.assertFalse(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 1920, 1080, 30));
        // 無效的記錄不擋
        Assert.assertFalse(FrucSlowMemoPolicy.blocks(0, 0, 0, 1920, 1080, 60));
        Assert.assertFalse(FrucSlowMemoPolicy.blocks(1920, 1080, 60, 0, 0, 0));
    }
}
