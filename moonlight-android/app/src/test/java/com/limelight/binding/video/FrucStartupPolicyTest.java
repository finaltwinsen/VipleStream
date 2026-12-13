// §FRUC-FULLFPS-ANDROID：跟 StreamRefreshRateTest 一樣用 javac＋JUnit 4 直接跑（純邏輯，不需要 Android）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucStartupPolicyTest {
    private static final int GLES_30 = 0x30000;   // SwiftShader 模擬器（ro.opengles.version=196608）
    private static final int GLES_31 = 0x30001;
    private static final int GLES_32 = 0x30002;   // 一般手機

    @Test
    public void glesBelow31BlocksWhenVulkanIsNotTriedFirst() {
        Assert.assertNotNull(FrucStartupPolicy.preLaunchBlocker(GLES_30, false, false, false));
        Assert.assertNotNull(FrucStartupPolicy.preLaunchBlocker(0x20000, false, false, false));
        Assert.assertTrue(FrucStartupPolicy.preLaunchBlocker(GLES_30, false, false, false).contains("3.0"));
    }

    @Test
    public void gles31AndAboveCanTry() {
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(GLES_31, false, false, false));
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(GLES_32, false, false, false));
    }

    @Test
    public void vulkanFirstOrUnknownOrSkippedDoesNotBlock() {
        // 會先試 Vulkan 時交給 /launch 之後那一層
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(GLES_30, true, false, false));
        // 讀不到版本：不知道就不擋（維持原本行為）
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(0, false, false, false));
        // 偵錯旗標跳過
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(GLES_30, false, true, false));
    }

    @Test
    public void earlierRuntimeFailureBlocksEvenWithGles31OrVulkan() {
        // 中途改幀率救不完整（host 擷取停在半幀），下一場直接要全幀
        Assert.assertNotNull(FrucStartupPolicy.preLaunchBlocker(GLES_32, false, false, true));
        Assert.assertNotNull(FrucStartupPolicy.preLaunchBlocker(GLES_32, true, false, true));
        Assert.assertNotNull(FrucStartupPolicy.preLaunchBlocker(0, false, false, true));
        // 偵錯旗標仍可跳過
        Assert.assertNull(FrucStartupPolicy.preLaunchBlocker(GLES_30, false, true, true));
    }

    @Test
    public void runtimeFailureAsksForFullFps() {
        // 12-13 模擬器：90 Hz 目標、/launch 要 45，補幀失敗 → 改要 90
        Assert.assertEquals(90, FrucStartupPolicy.runtimeFullFps(true, false, 45, 90));
        Assert.assertEquals(60, FrucStartupPolicy.runtimeFullFps(true, false, 30, 60));
    }

    @Test
    public void runtimeNoChangeWhenNotNeeded() {
        // 補幀起來了
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(true, true, 45, 90));
        // 沒要補幀
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(false, false, 60, 0));
        // 沒砍半（Game 沒交 fullFps）或已經是全幀
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(true, false, 60, 0));
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(true, false, 60, 60));
        // 超出主機接受的範圍
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(true, false, 4, 8));
        Assert.assertEquals(0, FrucStartupPolicy.runtimeFullFps(true, false, 240, 480));
    }
}
