// 經中繼結束 app 之後怎麼判斷結果（RelayQuit）的單元測試。純 Java，不需要 Android。
package com.limelight.relay;

import static org.junit.Assert.assertEquals;

import org.junit.Test;

public class RelayQuitTest {
    private static final String OK =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root status_code=\"200\"><cancel>1</cancel></root>";
    private static final String OTHER_OWNER =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root status_code=\"403\" status_message=\"Cannot cancel session\">"
                    + "<cancel>0</cancel></root>";

    private static String info(String state, String game) {
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root status_code=\"200\"><hostname>pc</hostname>"
                + "<currentgame>" + game + "</currentgame><state>" + state + "</state></root>";
    }

    private static final String FREE = info("SUNSHINE_SERVER_FREE", "0");
    private static final String BUSY = info("SUNSHINE_SERVER_BUSY", "7");

    @Test
    public void nothingRunningAfterwardsMeansItQuit() {
        assertEquals(RelayQuit.Result.QUIT, RelayQuit.judge(OK, FREE));
        // 別台裝置的那一場剛好也結束了：反正已經沒有東西在跑
        assertEquals(RelayQuit.Result.QUIT, RelayQuit.judge(OTHER_OWNER, FREE));
    }

    @Test
    public void stillRunningBelongsToAnotherDevice() {
        // 舊版主機不是開 app 的那台來送也回成功
        assertEquals(RelayQuit.Result.STILL_RUNNING, RelayQuit.judge(OK, BUSY));
        assertEquals(RelayQuit.Result.STILL_RUNNING, RelayQuit.judge(OTHER_OWNER, BUSY));
    }

    @Test
    public void withoutTheHostStateTheCancelAnswerDecides() {
        assertEquals(RelayQuit.Result.QUIT, RelayQuit.judge(OK, null));
        assertEquals(RelayQuit.Result.QUIT, RelayQuit.judge(OK, ""));
        assertEquals(RelayQuit.Result.STILL_RUNNING, RelayQuit.judge(OTHER_OWNER, null));
    }

    @Test
    public void noAnswerIsAFailureWhateverTheHostIsRunning() {
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge(null, null));
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge("", BUSY));
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge(null, FREE));
    }

    @Test
    public void anUnusableAnswerIsNotASuccess() {
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge("not xml", null));
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge("not xml", BUSY));
        assertEquals(RelayQuit.Result.FAILED, RelayQuit.judge("<root status_code=\"500\"/>", BUSY));
        assertEquals(RelayQuit.Result.QUIT, RelayQuit.judge("<root status_code=\"500\"/>", FREE));
    }

    @Test
    public void readsTheStatusCode() {
        assertEquals(200, RelayQuit.statusCode(OK));
        assertEquals(403, RelayQuit.statusCode(OTHER_OWNER));
        assertEquals(RelayQuit.UNKNOWN, RelayQuit.statusCode("<root/>"));
        assertEquals(RelayQuit.UNKNOWN, RelayQuit.statusCode("<root status_code=\"99999999999\"/>"));
    }

    @Test
    public void readsTheRunningApp() {
        assertEquals(7, RelayQuit.currentGame(BUSY));
        assertEquals(0, RelayQuit.currentGame(FREE));
        // GFE 結束後 currentgame 可能還留著舊的，要看 state
        assertEquals(0, RelayQuit.currentGame(info("MJOLNIR_STATE_SERVER_AVAILABLE", "7")));
        assertEquals(RelayQuit.UNKNOWN, RelayQuit.currentGame(null));
        assertEquals(RelayQuit.UNKNOWN, RelayQuit.currentGame("<root><currentgame>7</currentgame></root>"));
        assertEquals(RelayQuit.UNKNOWN, RelayQuit.currentGame(info("SUNSHINE_SERVER_BUSY", "x")));
    }
}
