package com.limelight.nvstream;

import java.util.ArrayList;
import java.util.List;

/**
 * §AUTO-RECONNECT：網路斷太久、場次結束之後要不要自動接回（純邏輯，不依賴 Android）。
 *
 * 影像與控制都斷滿 10 秒，場次就會結束。手機關開 Wi-Fi 或換基地台常要 5～9 秒才重新連上，差一點就得自己再點一次。
 * 主機在意外斷線後會把遊戲留約 60 秒，這段時間同一台裝置可以接回去。
 */
public final class AutoReconnect {
    /** 至少串流過這麼久才自動接回：剛開場就斷多半是別的問題，重試只會一直循環。 */
    public static final long MIN_STREAMED_SEC = 30;
    /** 等主機重新連得到的上限。主機留遊戲約 60 秒，再晚接回去就是重新啟動了。 */
    public static final long WAIT_LIMIT_MS = 30_000;
    public static final long PROBE_INTERVAL_MS = 1_000;
    /** 最多同時問幾個位址。主機有很多張虛擬網卡時，區網位址可以到十幾個。 */
    static final int MAX_ADDRESSES = 8;

    /** 主機還連不到、連得到而且同一個 app 還在跑、連得到但 app 已經不在（或換成別的）。 */
    public enum Probe { UNREACHABLE, SAME_APP, OTHER }

    public enum Step { WAIT, RECONNECT, GIVE_UP }

    private AutoReconnect() {
    }

    /**
     * 結束碼是不是「網路斷掉」。-1 是控制連線逾時；1～999 是送收時的系統錯誤碼（例如沒有路由）。
     * 0 是正常結束，-100 以下是影像或解碼的問題，主機主動結束時的代碼是很大的數。
     */
    public static boolean isNetworkLoss(int errorCode) {
        return errorCode == -1 || (errorCode > 0 && errorCode < 1000);
    }

    /** plainPhoneStream：畫面在手機或平板自己的螢幕上（不是外接螢幕、眼鏡、VR、子母畫面）。 */
    public static boolean shouldTry(int errorCode, long streamedSec, boolean plainPhoneStream) {
        return plainPhoneStream && streamedSec >= MIN_STREAMED_SEC && isNetworkLoss(errorCode);
    }

    /** 要問的位址：斷線當下那個排第一，其餘照原本的順序，重複與空的去掉。 */
    public static <T> List<T> addressesToAsk(T current, List<T> known) {
        ArrayList<T> out = new ArrayList<>();
        out.add(current);
        for (T address : known) {
            if (out.size() >= MAX_ADDRESSES) {
                break;
            }
            if (address != null && !out.contains(address)) {
                out.add(address);
            }
        }
        return out;
    }

    public static Step next(Probe probe, long waitedMs) {
        switch (probe) {
            case SAME_APP:
                return Step.RECONNECT;
            case OTHER:
                return Step.GIVE_UP;
            default:
                return waitedMs >= WAIT_LIMIT_MS ? Step.GIVE_UP : Step.WAIT;
        }
    }
}
