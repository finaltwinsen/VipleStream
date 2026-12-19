package com.limelight.binding.input.driver;

/**
 * §SC-HID-NOREPLY：feature SET 之後要等回應等多久（純邏輯）。
 * 規則與理由同桌面端 moonlight-qt/app/streaming/input/scfeaturepolicy.h，兩邊要一起改：
 * USB 直連時設定類請求（0x87、0x81）裝置只回 ACK、沒有資料可讀，等滿 100 ms 只會卡住
 * control stream 的 callback 執行緒；經接收器時同一個 type 卻有回應，所以由執行期學、不寫死名單。
 */
final class ScFeatureReplyTracker {
    static final int LEARN_MISSES = 2;
    static final int SHORT_MIN_MS = 8;
    static final int SHORT_MAX_MS = 40;
    static final long REPROBE_MS = 60000;

    private final boolean[] answered = new boolean[256];
    private final int[] misses = new int[256];
    private final long[] lastFullMs = new long[256];
    private long maxReplyMs;

    /** 本場有過回應：之後等不到就是回應掉了，不是「只有 ACK」。 */
    boolean answered(int type) {
        return answered[type & 0xFF];
    }

    /** 短等時間＝本場最久回應時間的兩倍，有上下限。 */
    int shortBudgetMs() {
        return (int) Math.max(SHORT_MIN_MS, Math.min(SHORT_MAX_MS, maxReplyMs * 2));
    }

    boolean noReplyExpected(int type) {
        type &= 0xFF;
        return !answered[type] && misses[type] >= LEARN_MISSES;
    }

    int budgetMs(int type, int fullBudgetMs, long nowMs) {
        if (!noReplyExpected(type) || nowMs - lastFullMs[type & 0xFF] >= REPROBE_MS) {
            return fullBudgetMs;
        }
        return Math.min(fullBudgetMs, shortBudgetMs());
    }

    void onReply(int type, long latencyMs) {
        maxReplyMs = Math.max(maxReplyMs, latencyMs);
        answered[type & 0xFF] = true;
        misses[type & 0xFF] = 0;
    }

    /**
     * SET 成功但等不到回應。fullWait＝這次等的是完整時間；awake＝等待期間控制器有在送手把狀態
     * （睡著時的沒有回應不算數）。回傳 true＝這一次讓它被認定為「裝置不回資料」。
     */
    boolean onNoReply(int type, boolean fullWait, boolean awake, long nowMs) {
        type &= 0xFF;
        if (!fullWait || !awake) {
            return false;
        }
        lastFullMs[type] = nowMs;
        if (answered[type] || misses[type] >= LEARN_MISSES) {
            return false;
        }
        return ++misses[type] == LEARN_MISSES;
    }
}
