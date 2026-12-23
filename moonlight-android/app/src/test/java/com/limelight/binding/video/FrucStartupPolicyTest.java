// §FRUC-FULLFPS-ANDROID：跟 StreamRefreshRateTest 一樣用 javac＋JUnit 4 直接跑（純邏輯，不需要 Android）。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FrucStartupPolicyTest {
    private static final int GLES_30 = 0x30000;   // SwiftShader 模擬器（ro.opengles.version=196608）
    private static final int GLES_31 = 0x30001;
    private static final int GLES_32 = 0x30002;   // 一般手機

    private static void check(FrucSession.Reason expected, int gles, boolean pyroWave, boolean probeSkipped,
                              boolean failedEarlier) {
        Assert.assertEquals(expected, FrucStartupPolicy.preLaunchBlocker(gles, pyroWave, probeSkipped, failedEarlier));
    }

    @Test
    public void glesBelow31Blocks() {
        check(FrucSession.Reason.ClientPlatform, GLES_30, false, false, false);
        check(FrucSession.Reason.ClientPlatform, 0x20000, false, false, false);
    }

    @Test
    public void gles31AndAboveCanTry() {
        check(FrucSession.Reason.None, GLES_31, false, false, false);
        check(FrucSession.Reason.None, GLES_32, false, false, false);
    }

    @Test
    public void unknownVersionOrSkippedProbeDoesNotBlock() {
        // 讀不到版本：不知道就不擋（維持原本行為）
        check(FrucSession.Reason.None, 0, false, false, false);
        // 偵錯旗標跳過
        check(FrucSession.Reason.None, GLES_30, false, true, false);
    }

    @Test
    public void earlierRuntimeFailureBlocksEvenWithGles31() {
        check(FrucSession.Reason.InitFailed, GLES_32, false, false, true);
        check(FrucSession.Reason.InitFailed, 0, false, false, true);
        // 偵錯旗標仍可跳過
        check(FrucSession.Reason.None, GLES_30, false, true, true);
    }

    @Test
    public void pyroWaveNeverInterpolates() {
        check(FrucSession.Reason.PyroWave, GLES_32, true, false, false);
        // 跟裝置能力無關，偵錯旗標不能跳過；同時成立時講使用者改得了的那一個
        check(FrucSession.Reason.PyroWave, GLES_30, true, true, true);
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
