package com.limelight.nvstream;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.Collections;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

// §RELEASE-GATE：上一場的 /cancel 沒送完之前，新場次不可以對同一台主機送 /launch
public class SessionReleaseGateTest {
    private final SessionReleaseGate gate = new SessionReleaseGate();

    private SessionReleaseGate.Outcome await(Object host, long ms) throws InterruptedException {
        return gate.await(host, ms, () -> false);
    }

    @Test
    public void nothingPendingDoesNotWait() throws Exception {
        assertEquals(SessionReleaseGate.Outcome.CLEAR, await("a", 5000));
    }

    @Test
    public void launchComesAfterTheCancel() throws Exception {
        final List<String> order = Collections.synchronizedList(new ArrayList<>());
        final SessionReleaseGate.Ticket t = gate.open("a", 7);
        Thread cancel = new Thread(() -> {
            try {
                Thread.sleep(250);
            } catch (InterruptedException ignored) {
            }
            assertTrue(t.beginSend());
            order.add("cancel");
            t.close();
        });
        cancel.start();
        assertEquals(SessionReleaseGate.Outcome.RELEASED, await("a", 5000));
        order.add("launch");
        cancel.join();
        assertEquals("[cancel, launch]", order.toString());
    }

    @Test
    public void everyPendingCancelIsWaitedFor() throws Exception {
        // conn.stop() 期間多開的第二張票（/launch 還沒回來就離開）也要等
        SessionReleaseGate.Ticket first = gate.open("a", 7);
        gate.open("a", 7);
        first.close();
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, await("a", 50));
    }

    @Test
    public void otherHostsAndUnknownHostsDoNotBlock() throws Exception {
        gate.open("b", 7);
        gate.open(null, 7);
        assertEquals(SessionReleaseGate.Outcome.CLEAR, await("a", 5000));
        assertEquals(SessionReleaseGate.Outcome.CLEAR, await(null, 5000));
    }

    @Test
    public void timeoutLetsTheNewSessionGoAndVoidsTheLateCancel() throws Exception {
        SessionReleaseGate.Ticket t = gate.open("a", 7);
        assertTrue(t.beginSend());
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, await("a", 50));
        assertFalse(t.beginSend());
        // 等滿過一次就不再等第二次
        assertEquals(SessionReleaseGate.Outcome.CLEAR, await("a", 5000));
        t.close();
        // 之後的場次照常運作
        SessionReleaseGate.Ticket next = gate.open("a", 7);
        assertTrue(next.beginSend());
    }

    @Test
    public void leavingWhileWaitingStopsTheWait() throws Exception {
        SessionReleaseGate.Ticket t = gate.open("a", 7);
        final AtomicBoolean left = new AtomicBoolean(false);
        Thread user = new Thread(() -> {
            try {
                Thread.sleep(150);
            } catch (InterruptedException ignored) {
            }
            left.set(true);
        });
        user.start();
        long start = System.nanoTime();
        assertEquals(SessionReleaseGate.Outcome.ABORTED, gate.await("a", 10000, left::get));
        assertTrue((System.nanoTime() - start) / 1000000L < 5000);
        // 離開的人沒有把上一場的 /cancel 作廢
        assertTrue(t.beginSend());
        user.join();
    }

    @Test
    public void closingTwiceIsHarmless() throws Exception {
        SessionReleaseGate.Ticket t = gate.open("a", 7);
        SessionReleaseGate.Ticket other = gate.open("a", 7);
        t.close();
        t.close();
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, await("a", 50));
        other.close();
    }

    @Test
    public void ownSessionBeingEndedIsRecognised() throws Exception {
        assertFalse(gate.isEnding("a", 7));
        SessionReleaseGate.Ticket t = gate.open("a", 7);
        assertTrue(gate.isEnding("a", 7));
        // 別的 app、別台主機、沒有東西在跑：照舊
        assertFalse(gate.isEnding("a", 8));
        assertFalse(gate.isEnding("b", 7));
        assertFalse(gate.isEnding(null, 7));
        assertFalse(gate.isEnding("a", 0));
        // 主機確認結束後，清單的快取還沒更新的那幾秒也算
        t.markReleased();
        t.close();
        assertTrue(gate.isEnding("a", 7));
        // 新場次開始之後，在跑的就是新場次了
        assertEquals(SessionReleaseGate.Outcome.CLEAR, await("a", 5000));
        assertFalse(gate.isEnding("a", 7));
    }

    @Test
    public void afterATimeoutTheRunningAppIsTheNewSession() throws Exception {
        // 一張已確認結束、另一張卡住：等滿之後開始的新場次可能就是同一個 app，清單不可以再當成「剛結束的」
        SessionReleaseGate.Ticket done = gate.open("a", 7);
        done.markReleased();
        done.close();
        SessionReleaseGate.Ticket stuck = gate.open("a", 7);
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, await("a", 50));
        assertFalse(gate.isEnding("a", 7));
        // 卡住的那一個後來才回來，也一樣
        stuck.markReleased();
        stuck.close();
        assertFalse(gate.isEnding("a", 7));
    }

    @Test
    public void theEndedSessionIsForgottenAfterAWhile() throws Exception {
        // 之後主機再回報同一個 app 在跑，就是別台裝置開的
        SessionReleaseGate shortGate = new SessionReleaseGate(100, 60000, 0);
        SessionReleaseGate.Ticket t = shortGate.open("a", 7);
        t.markReleased();
        t.close();
        Thread.sleep(200);
        assertFalse(shortGate.isEnding("a", 7));
    }

    @Test
    public void aRelayCancelIsWaitedForLonger() throws Exception {
        SessionReleaseGate relayGate = new SessionReleaseGate(100, 100, 60000);
        final SessionReleaseGate.Ticket t = relayGate.open("a", 7);
        t.markViaRelay();
        Thread cancel = new Thread(() -> {
            try {
                Thread.sleep(300);
            } catch (InterruptedException ignored) {
            }
            // 比一般上限久，但還沒有新場次：照常送得出去
            assertTrue(t.beginSend());
            t.close();
        });
        cancel.start();
        assertEquals(SessionReleaseGate.Outcome.RELEASED, relayGate.await("a", 50, () -> false));
        cancel.join();
    }

    @Test
    public void theRelayIsNoticedWhileWaiting() throws Exception {
        // 連線執行緒還在開場時不知道會走中繼，等的途中才標上
        SessionReleaseGate relayGate = new SessionReleaseGate(100, 100, 60000);
        final SessionReleaseGate.Ticket t = relayGate.open("a", 7);
        Thread cancel = new Thread(() -> {
            try {
                Thread.sleep(100);
                t.markViaRelay();
                Thread.sleep(600);
            } catch (InterruptedException ignored) {
            }
            t.close();
        });
        cancel.start();
        assertEquals(SessionReleaseGate.Outcome.RELEASED, relayGate.await("a", 400, () -> false));
        cancel.join();
    }

    @Test
    public void aRelayCancelIsVoidedInTheEndToo() throws Exception {
        SessionReleaseGate relayGate = new SessionReleaseGate(100, 100, 100);
        SessionReleaseGate.Ticket t = relayGate.open("a", 7);
        t.markViaRelay();
        long start = System.nanoTime();
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, relayGate.await("a", 50, () -> false));
        assertTrue((System.nanoTime() - start) / 1000000L >= 149);
        assertFalse(t.beginSend());
    }

    @Test
    public void anotherHostsRelayCancelDoesNotExtendTheWait() throws Exception {
        SessionReleaseGate relayGate = new SessionReleaseGate(100, 100, 60000);
        relayGate.open("b", 7).markViaRelay();
        relayGate.open("a", 7);
        assertEquals(SessionReleaseGate.Outcome.TIMED_OUT, relayGate.await("a", 50, () -> false));
    }

    @Test
    public void theEndedSessionIsRememberedLongerViaRelay() throws Exception {
        // 只能走中繼的主機，狀態隔比較久才問一次
        SessionReleaseGate relayGate = new SessionReleaseGate(100, 60000, 0);
        SessionReleaseGate.Ticket t = relayGate.open("a", 7);
        t.markViaRelay();
        t.markReleased();
        t.close();
        Thread.sleep(200);
        assertTrue(relayGate.isEnding("a", 7));
    }

    @Test
    public void failedCancelLeavesTheAppRunning() {
        SessionReleaseGate.Ticket t = gate.open("a", 7);
        t.close();
        assertFalse(gate.isEnding("a", 7));
    }

    @Test
    public void unknownAppIdNeverMatches() {
        gate.open("a", 0);
        assertFalse(gate.isEnding("a", 0));
        assertFalse(gate.isEnding("a", 7));
    }
}
