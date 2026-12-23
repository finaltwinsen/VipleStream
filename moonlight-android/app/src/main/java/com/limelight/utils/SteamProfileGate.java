package com.limelight.utils;

/**
 * 遊戲頁什麼時候去問主機的 Steam 帳號清單。輪詢每次回報主機狀態都會來問一次，真的要送請求時才回 true。
 *
 * <p>只問直接連得到的 VipleStream 主機。有答案（包括「這台沒有」）就不再問；連不上的話，換了位址馬上再問，
 * 同一個位址隔 {@link #RETRY_MS} 再問——手機剛離開家裡的網路時，第一次問的常是已經連不到的位址。
 */
public final class SteamProfileGate {
    static final long RETRY_MS = 30000;

    private boolean answered;
    private boolean inFlight;
    private String triedAddress;
    private long triedAtMs;

    /** 回 true 之後一定要呼叫一次 {@link #finished}。 */
    public synchronized boolean begin(boolean viplePeer, boolean directlyOnline, String address, long nowMs) {
        if (answered || inFlight || !viplePeer || !directlyOnline || address == null) {
            return false;
        }
        if (address.equals(triedAddress) && nowMs - triedAtMs < RETRY_MS) {
            return false;
        }
        inFlight = true;
        triedAddress = address;
        triedAtMs = nowMs;
        return true;
    }

    /** gotAnswer＝主機有回應（有清單、空的、或它說沒有這個功能）；false＝連不上或讀到一半斷掉。 */
    public synchronized void finished(boolean gotAnswer) {
        inFlight = false;
        answered |= gotAnswer;
    }
}
