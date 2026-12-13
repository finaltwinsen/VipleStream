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
     * 解碼器一次吐出多張時只留最新一張、其餘丟掉（跟「偏好低延遲」同一段程式）。
     * 網路抖動大時補幀端偶爾會少一張輸入（那一格重複上一張），換來每張少等一次 vsync
     * （90 Hz 約 11 ms）。抖動下少掉的輸入有多少還沒量過（12-13 模擬器對照沒有注入網路抖動），要在實體手機確認。
     * 注意：這個結果在 start() 算一次；場次中途補幀重建失敗時節拍仍停在直接送出（等同低延遲模式）。
     */
    static boolean usesChoreographer(int framePacing, boolean frucActive) {
        return framePacing == PreferenceConfiguration.FRAME_PACING_BALANCED && !frucActive;
    }
}
