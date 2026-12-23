package com.limelight.relay;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * 經中繼結束主機上的 app 之後，看主機的兩份回應判斷結果（純邏輯；送出在 {@link RelayClient#quitApp}）。
 *
 * <p>只看 /cancel 不夠：舊版主機對不是開 app 的那台裝置也回成功，所以要再問一次 /serverinfo
 * （直連的 NvHTTP.quitApp() 同一條規則）。
 */
public final class RelayQuit {
    public enum Result {
        /** 主機上已經沒有 app 在跑（或 /cancel 成功、之後問不到狀態）。 */
        QUIT,
        /** 主機有回應，但 app 還在跑：不是這台裝置開的。 */
        STILL_RUNNING,
        /** 沒有結束：中繼或主機沒有回應、主機不收，或決定不送。 */
        FAILED
    }

    static final int UNKNOWN = -1;

    private static final Pattern STATUS_CODE = Pattern.compile("status_code=\"(\\d{1,9})\"");

    private RelayQuit() {
    }

    /**
     * @param cancelResponse /cancel 的回應；null 或空字串＝沒有回應。
     * @param serverInfo     之後問到的 /serverinfo；null 或空字串＝問不到。
     */
    public static Result judge(String cancelResponse, String serverInfo) {
        if (cancelResponse == null || cancelResponse.isEmpty()) {
            return Result.FAILED;
        }
        int current = currentGame(serverInfo);
        if (current == 0) {
            return Result.QUIT;
        }
        switch (statusCode(cancelResponse)) {
            case 200:
                return current == UNKNOWN ? Result.QUIT : Result.STILL_RUNNING;
            case 403:  // 主機明說是別台裝置開的
                return Result.STILL_RUNNING;
            default:
                return Result.FAILED;
        }
    }

    /** 主機在 XML 裡給的結果代碼；沒有就是 {@link #UNKNOWN}。 */
    static int statusCode(String response) {
        Matcher m = STATUS_CODE.matcher(response);
        return m.find() ? Integer.parseInt(m.group(1)) : UNKNOWN;
    }

    /** 主機上在跑的 app；0＝沒有，{@link #UNKNOWN}＝看不出來。規則同 NvHTTP.getCurrentGame()。 */
    static int currentGame(String serverInfo) {
        String state = RelayClient.xmlString(serverInfo, "state");
        if (state == null) {
            return UNKNOWN;
        }
        if (!state.endsWith("_SERVER_BUSY")) {
            return 0;
        }
        String game = RelayClient.xmlString(serverInfo, "currentgame");
        try {
            return game == null ? UNKNOWN : Integer.parseInt(game);
        } catch (NumberFormatException e) {
            return UNKNOWN;
        }
    }
}
