// §FRUC-PACE：跟 LogRedactorTest 一樣，gradle 還沒掛 junit，這個檔用 javac＋JUnit 4 直接跑。
package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Test;

public class FramePacingPolicyTest {
    // PreferenceConfiguration.FRAME_PACING_* 的值（設定檔存的就是這些數字，不會改）
    private static final int MIN_LATENCY = 0;
    private static final int BALANCED = 1;
    private static final int CAP_FPS = 2;
    private static final int MAX_SMOOTHNESS = 3;

    @Test
    public void constantsMatchThePreferenceValues() {
        // 編譯期常數，不會載入 PreferenceConfiguration（它用到 Android 類別）
        Assert.assertEquals(com.limelight.preferences.PreferenceConfiguration.FRAME_PACING_MIN_LATENCY, MIN_LATENCY);
        Assert.assertEquals(com.limelight.preferences.PreferenceConfiguration.FRAME_PACING_BALANCED, BALANCED);
        Assert.assertEquals(com.limelight.preferences.PreferenceConfiguration.FRAME_PACING_CAP_FPS, CAP_FPS);
        Assert.assertEquals(com.limelight.preferences.PreferenceConfiguration.FRAME_PACING_MAX_SMOOTHNESS, MAX_SMOOTHNESS);
    }

    @Test
    public void balancedWithoutInterpolationUsesChoreographer() {
        Assert.assertTrue(FramePacingPolicy.usesChoreographer(BALANCED, false));
    }

    @Test
    public void balancedWithInterpolationPresentsDirectly() {
        // 補幀端自己等 vsync；再等 Choreographer 就是兩段等待疊在一起
        Assert.assertFalse(FramePacingPolicy.usesChoreographer(BALANCED, true));
    }

    @Test
    public void otherModesNeverUseChoreographer() {
        for (int mode : new int[] {MIN_LATENCY, CAP_FPS, MAX_SMOOTHNESS}) {
            Assert.assertFalse(FramePacingPolicy.usesChoreographer(mode, false));
            Assert.assertFalse(FramePacingPolicy.usesChoreographer(mode, true));
        }
    }

    @Test
    public void interpolationKeepsAShortBacklog() {
        // 不補幀只留最新一張；補幀時擠在一起的影像照順序送，但不可以無限積下去
        Assert.assertEquals(1, FramePacingPolicy.backlogLimit(false));
        Assert.assertEquals(3, FramePacingPolicy.backlogLimit(true));
    }
}
