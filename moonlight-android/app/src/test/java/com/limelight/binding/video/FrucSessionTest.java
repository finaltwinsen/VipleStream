// 補幀狀態機：轉移表每一格一個案例。桌面版的測試在 moonlight-qt/tests/fruc_session，兩邊的表要一樣。
package com.limelight.binding.video;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.limelight.binding.video.FrucSession.Input;
import com.limelight.binding.video.FrucSession.Machine;
import com.limelight.binding.video.FrucSession.Output;
import com.limelight.binding.video.FrucSession.Reason;
import com.limelight.binding.video.FrucSession.State;

import org.junit.Test;

public class FrucSessionTest {
    private final Machine m = new Machine();
    private final Input in = new Input();
    private int notices;
    private Reason lastNotice = Reason.None;

    private Output step(long ms) {
        in.nowMs += ms;
        final Output o = m.step(in);
        if (o.notify != Reason.None) {
            notices++;
            lastNotice = o.notify;
        }
        return o;
    }

    /** 關掉一個 10 秒窗，bad 是它超標的原因。 */
    private Output window(Reason bad) {
        in.windowId++;
        in.windowBad = bad;
        final Output o = step(16);
        in.windowBad = Reason.None;
        return o;
    }

    private void check(State state, Reason reason, Output o, boolean interpolate, int hostRatio) {
        assertEquals(state, m.state());
        assertEquals(reason, m.reason());
        assertEquals(interpolate, o.interpolate);
        assertEquals(hostRatio, o.hostRatio);
    }

    private void toRunning(int playRatio) {
        m.begin(true);
        in.playRatio = playRatio;
        in.realGapMs = in.expectedGapMs = 16.6;
        in.gotVector = true;
        final Output o = step(16);
        assertTrue(o.changed);
        check(State.Running, Reason.None, o, true, playRatio);
    }

    private void toStoppedFull() {
        toRunning(2);
        in.hostOff = true;
        in.gotVector = false;
        check(State.StoppedFull, Reason.HostBusy, step(16), false, 1);
        in.hostOff = false;
    }

    private void toStoppedHalf() {
        toStoppedFull();
        window(Reason.RenderSlow);
        check(State.StoppedHalf, Reason.CannotKeepUp, window(Reason.RenderSlow), false, 2);
    }

    private void toResuming(int playRatio) {
        toRunning(playRatio);
        in.userPaused = true;
        step(16);
        in.userPaused = false;
        in.gotVector = false;
        check(State.Resuming, Reason.None, step(16), false, playRatio);
    }

    @Test
    public void notPlannedNeverInterpolates() {
        m.begin(false);
        in.gotVector = true;
        in.userPaused = true;
        in.resourcesOk = false;
        final Output o = step(5000);
        assertFalse(o.changed);
        check(State.NotPlanned, Reason.None, o, false, 1);
        m.stop(Reason.InitFailed, true);
        check(State.NotPlanned, Reason.None, step(16), false, 1);
        assertEquals(0, notices);
    }

    // ---- waiting

    @Test
    public void waitingInterpolatesWithoutVectorsUntilTheyArrive() {
        m.begin(true);
        final Output o = step(0);
        assertFalse(o.changed);
        check(State.Waiting, Reason.None, o, true, 2);
        in.playRatio = 3;
        check(State.Waiting, Reason.None, step(16), true, 3);
        in.gotVector = true;
        check(State.Running, Reason.None, step(16), true, 3);
        assertEquals(0, notices);
    }

    @Test
    public void waitingTimesOutAfterTwoSecondsAndTenFrames() {
        m.begin(true);
        in.nowMs = 1_000_000;  // 時間從第一張影像算，不是從開場算
        for (int i = 0; i < 12; i++) {
            step(i == 0 ? 0 : 180);  // 第 12 張是 1,980 ms
        }
        assertEquals(State.Waiting, m.state());
        final Output o = step(20);  // 2,000 ms
        assertTrue(o.changed);
        check(State.StoppedFull, Reason.NoVectors, o, false, 1);
        assertEquals(Reason.NoVectors, o.notify);
    }

    @Test
    public void waitingWithFewFramesGetsHalfASecondMore() {
        m.begin(true);
        step(0);
        for (int i = 0; i < 4; i++) {
            step(500);
        }
        step(499);
        assertEquals(State.Waiting, m.state());
        check(State.StoppedFull, Reason.NoVectors, step(1), false, 1);
    }

    @Test
    public void aGapWithoutPicturesIsNotTheHostHoldingVectorsBack() {
        m.begin(true);
        for (int i = 0; i < 4; i++) {
            step(16);
        }
        assertEquals(State.Waiting, m.state());
        step(3000);  // 斷線、解碼器重建：兩張之間最多算 500 ms
        assertEquals(State.Waiting, m.state());

        toResuming(2);
        step(3000);
        assertEquals(State.Resuming, m.state());
        step(-5000);  // 時間倒退當成沒有前進
        assertEquals(State.Resuming, m.state());
    }

    @Test
    public void retryingAfterATimeoutStartsTheClockAgain() {
        m.begin(true);
        for (int i = 0; i < 130; i++) {
            step(16);
        }
        assertEquals(Reason.NoVectors, m.reason());
        in.userPaused = true;
        step(16);
        in.userPaused = false;
        for (int i = 0; i < 61; i++) {
            step(16);
        }
        assertEquals(State.Resuming, m.state());
    }

    @Test
    public void waitingStopsWhenTheHostSaysItIsOff() {
        m.begin(true);
        in.hostOff = true;
        final Output o = step(16);
        check(State.StoppedFull, Reason.HostBusy, o, false, 1);
        assertEquals(Reason.HostBusy, o.notify);
    }

    // ---- running

    @Test
    public void runningStopsWhenTheHostSaysItIsOff() {
        toRunning(3);
        in.hostOff = true;
        final Output o = step(16);
        assertTrue(o.changed);
        assertEquals(Reason.HostBusy, o.notify);
        check(State.StoppedFull, Reason.HostBusy, o, false, 1);
    }

    @Test
    public void runningKeepsGoingWithoutVectorsForAFewFrames() {
        toRunning(2);
        in.gotVector = false;
        for (int i = 0; i < 300; i++) {
            step(16);
        }
        check(State.Running, Reason.None, step(16), true, 2);
    }

    @Test
    public void runningStopsAfterTwoSlowWarpWindowsInARow() {
        toRunning(2);
        window(Reason.WarpTooSlow);
        check(State.Running, Reason.None, window(Reason.None), true, 2);  // 中間好一窗就重新算
        window(Reason.WarpTooSlow);
        assertEquals(State.Running, m.state());
        check(State.StoppedFull, Reason.WarpTooSlow, window(Reason.WarpTooSlow), false, 1);
        assertEquals(Reason.WarpTooSlow, lastNotice);
    }

    @Test
    public void runningStopsAfterTwoWindowsWithoutVectors() {
        toRunning(2);
        window(Reason.VectorsMissing);
        check(State.StoppedFull, Reason.VectorsMissing, window(Reason.VectorsMissing), false, 1);
    }

    @Test
    public void twoBadWindowsStopEvenWhenTheReasonsDiffer() {
        toRunning(2);
        window(Reason.WarpTooSlow);
        check(State.StoppedFull, Reason.VectorsMissing, window(Reason.VectorsMissing), false, 1);

        toRunning(2);
        window(Reason.VectorsMissing);
        check(State.Observing, Reason.RenderSlow, window(Reason.RenderSlow), false, 2);  // 照最後一窗的原因
    }

    @Test
    public void aWindowIsJudgedOnlyOnce() {
        toRunning(2);
        in.windowId++;
        in.windowBad = Reason.WarpTooSlow;
        for (int i = 0; i < 100; i++) {
            step(16);  // 同一個窗編號
        }
        assertEquals(State.Running, m.state());
    }

    @Test
    public void changingTheHostRateRestartsTheCount() {
        toRunning(3);
        window(Reason.WarpTooSlow);
        m.clearWindows();
        in.playRatio = 2;
        check(State.Running, Reason.None, window(Reason.WarpTooSlow), true, 2);
        check(State.StoppedFull, Reason.WarpTooSlow, window(Reason.WarpTooSlow), false, 1);
    }

    // ---- observing

    @Test
    public void slowRenderingIsObservedForOneWindowBeforeAskingForMore() {
        toRunning(3);
        window(Reason.RenderSlow);
        final Output o = window(Reason.RenderSlow);
        assertTrue(o.changed);
        assertEquals(Reason.None, o.notify);
        check(State.Observing, Reason.RenderSlow, o, false, 3);
        in.hostOff = true;  // 觀察中不理主機停用
        in.playRatio = 2;   // 倍率停在進來的那一刻
        check(State.Observing, Reason.RenderSlow, step(16), false, 3);
        check(State.StoppedFull, Reason.RenderSlow, window(Reason.None), false, 1);
        assertEquals(Reason.RenderSlow, lastNotice);
    }

    @Test
    public void stillSlowWithoutInterpolationStaysAtHalf() {
        toRunning(3);
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        check(State.StoppedHalf, Reason.CannotKeepUp, window(Reason.RenderSlow), false, 3);
        assertEquals(1, notices);
    }

    // ---- stopped

    @Test
    public void stoppedFullDoesNotResumeByItself() {
        toStoppedFull();
        in.gotVector = true;  // 主機恢復送向量
        for (int i = 0; i < 1000; i++) {
            final Output o = step(16);
            assertFalse(o.changed);
            assertEquals(1, o.hostRatio);
            assertFalse(o.interpolate);
        }
        assertEquals(1, notices);
    }

    @Test
    public void stoppedFullIgnoresReasonsThatOnlyMatterWhileInterpolating() {
        toStoppedFull();
        window(Reason.WarpTooSlow);
        window(Reason.WarpTooSlow);
        window(Reason.VectorsMissing);
        window(Reason.VectorsMissing);
        check(State.StoppedFull, Reason.HostBusy, step(16), false, 1);
    }

    @Test
    public void stoppedFullFallsBackToHalfWhenTheDeviceCannotKeepUp() {
        toStoppedFull();
        window(Reason.RenderSlow);
        window(Reason.None);
        window(Reason.RenderSlow);
        assertEquals(State.StoppedFull, m.state());
        final Output o = window(Reason.RenderSlow);
        check(State.StoppedHalf, Reason.CannotKeepUp, o, false, 2);
        assertEquals(Reason.CannotKeepUp, o.notify);
        assertEquals(2, notices);
    }

    @Test
    public void fallingBackToHalfIsAnnouncedAfterTheRenderSlowNotice() {
        toRunning(2);
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        window(Reason.None);
        assertEquals(Reason.RenderSlow, lastNotice);
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        assertEquals(State.StoppedHalf, m.state());
        assertEquals(Reason.CannotKeepUp, lastNotice);
        assertEquals(2, notices);
    }

    @Test
    public void pausingAtHalfDoesNotAskForTheFullRate() {
        toRunning(3);
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        in.userPaused = true;
        check(State.UserPaused, Reason.UserPaused, step(16), false, 3);
        in.userPaused = false;
        check(State.Resuming, Reason.None, step(16), false, 3);

        toStoppedHalf();
        in.userPaused = true;
        step(16);
        m.stop(Reason.InitFailed, true);
        in.userPaused = false;
        check(State.StoppedHalf, Reason.CannotKeepUp, step(16), false, 2);
    }

    @Test
    public void stoppedHalfNeverChangesTheRateAgain() {
        toStoppedHalf();
        final Reason[] any = {Reason.None, Reason.RenderSlow, Reason.WarpTooSlow, Reason.VectorsMissing};
        for (int i = 0; i < 40; i++) {
            in.hostOff = i % 3 == 0;
            in.gotVector = !in.hostOff;
            in.playRatio = 2 + i % 2;
            in.resourcesOk = i < 20;
            final Output o = window(any[i % any.length]);
            assertFalse(o.changed);
            check(State.StoppedHalf, Reason.CannotKeepUp, o, false, 2);
        }
        m.stop(Reason.InitFailed, true);
        check(State.StoppedHalf, Reason.CannotKeepUp, step(16), false, 2);
    }

    // ---- 使用者暫停與恢復

    @Test
    public void theUserCanPauseInAnyState() {
        toRunning(3);
        in.userPaused = true;
        Output o = step(16);
        assertTrue(o.changed);
        check(State.UserPaused, Reason.UserPaused, o, false, 1);
        in.userPaused = false;

        toStoppedFull();
        in.userPaused = true;
        check(State.UserPaused, Reason.UserPaused, step(16), false, 1);
        in.userPaused = false;

        m.begin(true);
        in.gotVector = false;
        in.userPaused = true;
        check(State.UserPaused, Reason.UserPaused, step(16), false, 1);
        in.hostOff = true;  // 暫停中不理主機停用
        window(Reason.RenderSlow);
        window(Reason.RenderSlow);
        check(State.UserPaused, Reason.UserPaused, step(16), false, 1);
        assertEquals("only the host_busy stop is announced", 1, notices);
    }

    @Test
    public void resumingWaitsForTheHostToSlowDown() {
        toResuming(2);
        in.gotVector = true;
        in.expectedGapMs = 16.6;
        in.realGapMs = 8.3;  // 主機還在送全幀
        for (int i = 0; i < 20; i++) {
            step(8);
        }
        assertEquals(State.Resuming, m.state());
        in.realGapMs = 16.6;
        step(16);
        step(16);
        in.realGapMs = 8.3;  // 中斷就重新數
        step(8);
        in.realGapMs = 16.6;
        step(16);
        step(16);
        assertEquals(State.Resuming, m.state());
        final Output o = step(16);
        assertTrue(o.changed);
        check(State.Running, Reason.None, o, true, 2);
        assertEquals(0, notices);
    }

    @Test
    public void goingFromHalfToAThirdAlsoWaits() {
        toResuming(3);
        in.gotVector = true;
        in.expectedGapMs = 25;
        in.realGapMs = 16.7;  // 主機還在送 1/2
        for (int i = 0; i < 30; i++) {
            step(16);
        }
        assertEquals(State.Resuming, m.state());
        in.realGapMs = 25;
        step(25);
        step(25);
        step(25);
        assertEquals(State.Running, m.state());
    }

    @Test
    public void resumingGivesUpLikeWaiting() {
        toResuming(3);
        for (int i = 0; i < 19; i++) {
            step(100);
        }
        step(99);
        assertEquals(State.Resuming, m.state());
        check(State.StoppedFull, Reason.NoVectors, step(1), false, 1);

        toResuming(2);
        in.hostOff = true;
        check(State.StoppedFull, Reason.HostBusy, step(16), false, 1);
    }

    @Test
    public void permanentReasonsSurviveTheHotkey() {
        toRunning(2);
        in.resourcesOk = false;
        Output o = step(16);
        assertEquals(Reason.InitFailed, o.notify);
        check(State.StoppedFull, Reason.InitFailed, o, false, 1);
        in.resourcesOk = true;
        in.userPaused = true;
        check(State.UserPaused, Reason.UserPaused, step(16), false, 1);
        in.userPaused = false;
        check(State.StoppedFull, Reason.InitFailed, step(16), false, 1);
        assertEquals("announced once per session", 1, notices);

        // 暫停中才壞掉也一樣
        toRunning(2);
        in.userPaused = true;
        step(16);
        m.stop(Reason.RendererCannot, true);
        check(State.UserPaused, Reason.UserPaused, step(16), false, 1);
        in.userPaused = false;
        o = step(16);
        check(State.StoppedFull, Reason.RendererCannot, o, false, 1);
        assertEquals(Reason.RendererCannot, o.notify);
    }

    @Test
    public void stopReportsWithTheNextStep() {
        m.begin(true);
        m.stop(Reason.RendererCannot, true);
        Output o = step(16);
        assertTrue(o.changed);
        assertEquals(Reason.RendererCannot, o.notify);
        o = step(16);
        assertFalse(o.changed);
        assertEquals(Reason.None, o.notify);
    }

    @Test
    public void aNewSessionStartsClean() {
        toStoppedHalf();
        final int before = notices;
        m.begin(true);
        in.gotVector = false;
        check(State.Waiting, Reason.None, step(16), true, 2);
        in.hostOff = true;
        step(16);
        assertEquals("the same reason is announced again in a new session", before + 1, notices);
    }

    @Test
    public void logCodesMatchTheDesktopClient() {
        final String[] reasons = {"none", "user_paused", "host_unsupported", "host_too_old", "yuv444", "pyrowave",
                "headset_desktop", "client_platform", "host_refused", "renderer_cannot", "init_failed", "no_vectors",
                "vectors_missing", "host_busy", "warp_too_slow", "render_slow", "cannot_keep_up"};
        assertEquals(reasons.length, Reason.values().length);
        for (int i = 0; i < reasons.length; i++) {
            assertEquals(reasons[i], Reason.values()[i].code);
        }
        final String[] states = {"not_planned", "waiting", "running", "observing", "stopped_full", "stopped_half",
                "user_paused", "resuming"};
        assertEquals(states.length, State.values().length);
        for (int i = 0; i < states.length; i++) {
            assertEquals(states[i], State.values()[i].code);
        }
    }
}
