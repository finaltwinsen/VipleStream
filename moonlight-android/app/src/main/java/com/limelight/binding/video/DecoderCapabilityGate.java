package com.limelight.binding.video;

/**
 * §D3-1：解碼器能力探測與候選挑選的純邏輯，不碰 Android API，單元測試直接跑。
 * 每個查詢各自執行、各自攔例外：候選查詢失敗＝候選不可用；對照查詢失敗＝對照達不到效能點，不能否決候選。
 * getSupportedPerformancePoints() 失敗時照舊落到 Android M 的幀率範圍與最後的尺寸幀率查詢。
 */
final class DecoderCapabilityGate {
    enum Answer { MET, NOT_MET, NO_DATA }

    interface Question<T> {
        T ask();
    }

    private DecoderCapabilityGate() {}

    static boolean candidateFallsBack(Question<Boolean> candidate, Question<Boolean> reference) {
        boolean candidateMeets;
        try {
            candidateMeets = Boolean.TRUE.equals(candidate.ask());
        } catch (RuntimeException e) {
            return false;
        }
        if (!candidateMeets) {
            return false;
        }
        if (reference == null) {
            return true;
        }
        try {
            return !Boolean.TRUE.equals(reference.ask());
        } catch (RuntimeException e) {
            // 對照解碼器查不到能力時不能否決已達標的候選
            return true;
        }
    }

    static boolean meetsPerformancePoint(Question<Answer> perfPoints, Question<Answer> achievableFps, Question<Answer> sizeAndRate) {
        try {
            Answer a = perfPoints.ask();
            if (a == Answer.MET) {
                return true;
            }
            if (a == Answer.NOT_MET) {
                return false;
            }
        } catch (RuntimeException e) {
            // 舊廠商效能點查詢會丟例外，往 Android M／L 的既有退路走
        }
        try {
            Answer a = achievableFps.ask();
            if (a == Answer.MET) {
                return true;
            }
            if (a == Answer.NOT_MET) {
                return false;
            }
        } catch (RuntimeException e) {
            // 尺寸不支援或廠商查詢失敗：和原本 IllegalArgumentException 一樣回 false
            return false;
        }
        try {
            return sizeAndRate.ask() == Answer.MET;
        } catch (RuntimeException e) {
            return false;
        }
    }
}
