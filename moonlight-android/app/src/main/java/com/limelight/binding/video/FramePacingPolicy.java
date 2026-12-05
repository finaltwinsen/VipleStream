package com.limelight.binding.video;

import com.limelight.preferences.PreferenceConfiguration;

/**
 * §FRUC-PACE：決定解碼輸出由誰送去顯示。不碰 Android API，單元測試直接跑。
 */
final class FramePacingPolicy {
    private FramePacingPolicy() {}

    /**
     * 「平衡」節拍平常把解碼好的影像排進佇列，等 Choreographer 的 vsync 回呼才送出。
     * 補幀開著時，補幀端每張輸入都自己送兩張（補的一張＋真的一張），而且各等一次 vsync；
     * 再從 Choreographer 回呼裡叫它，就是先等一次 vsync 才開始、接著又被它自己的 vsync 卡住，
     * 兩段等待疊在一起，回呼還會被卡到錯過下一次 vsync。
     * 所以補幀開著時不走 Choreographer：解碼輸出迴圈一拿到影像就交給補幀端，節拍由它的送出決定。
     */
    static boolean usesChoreographer(int framePacing, boolean frucActive) {
        return framePacing == PreferenceConfiguration.FRAME_PACING_BALANCED && !frucActive;
    }
}
