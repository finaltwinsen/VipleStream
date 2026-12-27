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
     *
     * §REVIEW-1213 取捨：直接送出這條路沒有「平衡」原本那兩格的輸出佇列（抖動緩衝），
     * 換來每張少等一次 vsync（90 Hz 約 11 ms）。解碼器一次吐出多張時照順序補，見 {@link #backlogLimit}。
     * 注意：這個結果在 start() 算一次；場次中途補幀重建失敗時節拍仍停在直接送出（等同低延遲模式）。
     */
    static boolean usesChoreographer(int framePacing, boolean frucActive) {
        return framePacing == PreferenceConfiguration.FRAME_PACING_BALANCED && !frucActive;
    }

    /**
     * 解碼器一次吐出多張時最多留幾張依序送出（含正要送的那張），再多就丟最舊的。
     * 不補幀時只留最新一張。補幀時少一張輸入就少兩次顯示，而且兩張之間的位移對不上；Pixel 9 走抖動大的線路，
     * 每 10 秒丟 27～72 張（12-27 實測），這些影像其實都到了。補幀端本來就提早排好顯示時間，晚一點交給它趕得上。
     */
    static int backlogLimit(boolean frucActive) {
        return frucActive ? 3 : 1;
    }
}
