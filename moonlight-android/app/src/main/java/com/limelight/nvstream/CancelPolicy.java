package com.limelight.nvstream;

/**
 * 離開串流畫面時要不要送 /cancel（純邏輯）。主機收到 /cancel 會把正在跑的遊戲關掉。
 *
 * §REVIEW-1223 R8 M1：連線階段失敗不是使用者要結束，接續中的遊戲要留著（桌面 client 也不送）。
 * 例外是這一場的遊戲就是我們剛用 /launch 開起來的：不送的話它會空掛在主機上，別台裝置要等主機自己放掉。
 */
public final class CancelPolicy {
    /**
     * /launch 成功後多久以內還算「我們剛開的」。主機沒有人連大約 60～90 秒會放掉這一場的擁有者，
     * 之後主機上在跑的可能已經是別的場次，不可以再送。
     * 一般的 app 那時會一起關掉；還在跑的 Steam 遊戲主機會留著（跟意外斷線一樣），之後可以接回去或從選單結束。
     */
    public static final long FRESH_LAUNCH_MS = 50_000;

    private CancelPolicy() {
    }

    /**
     * @param connectFailed    連線階段失敗過（使用者自己離開的不算）。
     * @param freshLaunchAgeMs 這一場的 /launch 成功到現在多久；負數＝不是新開的（/resume，或主機沒有回成功）。
     */
    public static boolean sendOnLeave(boolean connectFailed, long freshLaunchAgeMs) {
        return !connectFailed || (freshLaunchAgeMs >= 0 && freshLaunchAgeMs < FRESH_LAUNCH_MS);
    }
}
