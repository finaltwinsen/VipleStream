package com.limelight.binding.video;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;

import com.limelight.binding.video.FlatMvStore.FrameDecision;
import com.limelight.binding.video.FrucSession.Reason;
import com.limelight.binding.video.FrucSession.State;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;

import java.io.ByteArrayOutputStream;

/** 向量暫存＋10 秒窗＋狀態機接起來的行為；狀態表本身在 FrucSessionTest。 */
public class FlatMvStoreTest {
    private static final int HEVC = 1;
    private static final double HOST_60 = 1000.0 / 60;

    private long now;
    private long pts;

    @Before
    public void start() {
        FlatMvStore.reset();
        now = 1_000_000;
        pts = 0;
    }

    @After
    public void clear() {
        FlatMvStore.reset();
    }

    private static byte[] au(int flags) {
        final ByteArrayOutputStream o = new ByteArrayOutputStream();
        final byte[] body = {1, (byte) flags, 4, 8, 4, 1, 3, 1, (byte) 0x80, 7, 0x38, 4, 1, 1, 1, 1,
                9, 9, 9, 9, 9, 9, 50, FlatMvWire.HOST_OFF_REASON_COST};
        o.write(0);
        o.write(0);
        o.write(1);
        o.write(40 << 1);
        o.write(1);
        o.write(5);
        o.write(FlatMvWire.UUID.length + body.length);
        o.write(FlatMvWire.UUID, 0, FlatMvWire.UUID.length);
        o.write(body, 0, body.length);
        o.write(0x80);
        return o.toByteArray();
    }

    /** 一張主機畫面：解碼端剝向量，隔一個主機間隔後由繪製端取用。flags &lt; 0＝這一張沒有附向量。 */
    private FrameDecision frame(int flags, int playRatio) {
        pts++;
        if (flags >= 0) {
            final byte[] au = au(flags);
            FlatMvStore.stripAccessUnit(au, au.length, HEVC, pts, pts);
            FlatMvStore.decodePending();
        } else {
            FlatMvStore.stripAccessUnit(new byte[64], 64, HEVC, pts, pts);
        }
        now += 17;
        return FlatMvStore.evaluateFrame(now, FlatMvStore.take(pts), true, playRatio, HOST_60);
    }

    private static final int GRID_W = 5;
    private static final int GRID_H = 4;

    /** 帶真正向量的 AU（一格 16 像素、5×4 格）；dropBytes＞0 時截掉位元流尾端，解碼會失敗。 */
    private static byte[] vectorAu(int dx, int dropBytes) {
        final short[] qx = new short[GRID_W * GRID_H];
        final short[] qy = new short[GRID_W * GRID_H];
        for (int i = 0; i < qx.length; i++) {
            qx[i] = (short) (dx + i % 3);
            qy[i] = (short) -i;
        }
        byte[] body = FlatMvWireTest.encode(qx, qy, GRID_W, GRID_H);
        body = java.util.Arrays.copyOf(body, body.length - dropBytes);
        return FlatMvWireTest.hevcSeiAu(FlatMvWire.UUID, body);
    }

    private static void assertVectors(int dx, FlatMvStore.Field f) {
        assertTrue(f.hasField() && f.usable);
        assertEquals(GRID_W, f.gridW);
        for (int i = 0; i < GRID_W * GRID_H; i++) {
            assertEquals(dx + i % 3, f.qx[i]);
            assertEquals(-i, f.qy[i]);
        }
    }

    @Test
    public void vectorsAreDecodedAfterThePictureIsSubmitted() {
        FlatMvStore.markNegotiated(true, null);
        for (int i = 1; i <= 40; i++) {  // 繞環狀緩衝兩圈多
            final byte[] au = vectorAu(i, 0);
            final int hostFrame = i <= 20 ? i : i + 3;  // 中間路上少了三張，序號要照主機的跳
            assertEquals(0, FlatMvStore.stripAccessUnit(au, au.length, HEVC, i, hostFrame));
            FlatMvStore.decodePending();
            final FlatMvStore.Field f = FlatMvStore.take(i);
            assertVectors(i, f);
            assertEquals(hostFrame, f.seq);
        }
    }

    @Test
    public void aPictureThatArrivesBeforeItsVectorsGetsNone() {
        FlatMvStore.markNegotiated(true, null);
        final byte[] au = vectorAu(7, 0);
        FlatMvStore.stripAccessUnit(au, au.length, HEVC, 1, 1);
        final FlatMvStore.Field f = FlatMvStore.take(1);  // 等一下就放棄
        assertNotNull(f);
        assertFalse(f.hasField());
        assertTrue("the host did send vectors", f.usable);
        assertEquals(1, f.seq);
        assertEquals(0, f.flags);
        FlatMvStore.decodePending();
        assertFalse("must not change behind the renderer's back", f.hasField());
        // 下一張照常
        final byte[] next = vectorAu(3, 0);
        FlatMvStore.stripAccessUnit(next, next.length, HEVC, 2, 2);
        FlatMvStore.decodePending();
        assertVectors(3, FlatMvStore.take(2));
    }

    @Test
    public void pendingVectorsSurviveTheNextAccessUnit() {
        FlatMvStore.markNegotiated(true, null);
        final byte[] first = vectorAu(5, 0);
        final byte[] second = vectorAu(9, 0);
        FlatMvStore.stripAccessUnit(first, first.length, HEVC, 1, 1);
        FlatMvStore.stripAccessUnit(second, second.length, HEVC, 2, 2);
        FlatMvStore.decodePending();
        assertVectors(5, FlatMvStore.take(1));
        assertVectors(9, FlatMvStore.take(2));
    }

    @Test
    public void brokenVectorsCountAsReset() {
        FlatMvStore.markNegotiated(true, null);
        final byte[] au = vectorAu(5, 3);
        assertEquals(0, FlatMvStore.stripAccessUnit(au, au.length, HEVC, 1, 1));
        FlatMvStore.decodePending();
        final FlatMvStore.Field f = FlatMvStore.take(1);
        assertEquals(FlatMvWire.FLAG_RESET, f.flags);
        assertFalse(f.usable);
        assertFalse(f.hasField());
    }

    @Test
    public void nothingHappensWithoutNegotiation() {
        final FrameDecision d = frame(FlatMvWire.FLAG_STATIC, 2);
        assertFalse(d.interpolate);
        assertFalse(d.changed);
        assertEquals(1, d.hostRatio);
        final byte[] au = au(FlatMvWire.FLAG_STATIC);
        assertEquals(au.length, FlatMvStore.stripAccessUnit(au, au.length, HEVC, 99, 99));
    }

    @Test
    public void aBusyHostDoesNotStopTheNextSession() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(State.StoppedFull, frame(FlatMvWire.FLAG_STATIC | FlatMvWire.FLAG_HOST_OFF, 2).state);
        assertTrue(FlatMvStore.isStopped());
        FlatMvStore.reset();
        FlatMvStore.markNegotiated(true, null);
        assertFalse(FlatMvStore.isStopped());
        assertEquals(State.Waiting, frame(-1, 2).state);
    }

    @Test
    public void firstVectorStartsRunning() {
        FlatMvStore.markNegotiated(true, null);
        FrameDecision d = frame(-1, 3);
        assertTrue(d.interpolate);
        assertEquals(State.Waiting, d.state);
        assertEquals(3, d.hostRatio);
        d = frame(FlatMvWire.FLAG_RESET, 3);
        assertTrue(d.changed);
        assertEquals(State.Waiting, d.from);
        assertEquals(State.Running, d.state);
        assertFalse(FlatMvStore.isStopped());
    }

    @Test
    public void noVectorsAsksForTheFullRateOnce() {
        FlatMvStore.markNegotiated(true, null);
        FrameDecision stopped = null;
        for (int i = 0; i < 300; i++) {
            final FrameDecision d = frame(-1, 2);
            if (d.changed) {
                assertEquals("only one change", null, stopped);
                stopped = d;
                assertEquals(State.StoppedFull, d.state);
                assertEquals(Reason.NoVectors, d.reason);
                assertEquals(Reason.NoVectors, d.notify);
                assertEquals(1, d.hostRatio);
                assertTrue("about 2 s, was " + i, i >= 117 && i <= 120);
            }
        }
        assertNotNull(stopped);
        assertTrue(FlatMvStore.isStopped());
        // 從頭就沒有向量：之後連找都不找，AU 原樣交給解碼器
        final byte[] au = au(FlatMvWire.FLAG_STATIC);
        assertEquals(au.length, FlatMvStore.stripAccessUnit(au, au.length, HEVC, ++pts, pts));
    }

    @Test
    public void hostOffStopsAndDoesNotComeBack() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(State.Running, frame(FlatMvWire.FLAG_STATIC, 2).state);
        FrameDecision d = frame(FlatMvWire.FLAG_STATIC | FlatMvWire.FLAG_HOST_OFF, 2);
        assertEquals(State.StoppedFull, d.state);
        assertEquals(Reason.HostBusy, d.notify);
        assertEquals(1, d.hostRatio);
        for (int i = 0; i < 200; i++) {
            d = frame(FlatMvWire.FLAG_STATIC, 2);
            assertFalse(d.interpolate);
            assertFalse(d.changed);
            assertEquals(Reason.None, d.notify);
        }
        // 主機還在附向量：照樣剝掉，不要送進解碼器
        final byte[] au = au(FlatMvWire.FLAG_STATIC);
        assertEquals(0, FlatMvStore.stripAccessUnit(au, au.length, HEVC, ++pts, pts));
    }

    /** 每張補幀花 ms 毫秒跑 seconds 秒；回傳停補時過了幾秒（沒停是 -1）。 */
    private int runSlow(double ms, int seconds, int playRatio) {
        final long start = now;
        while (now - start < seconds * 1000L) {
            FlatMvStore.noteInterp(true);
            FlatMvStore.noteGpuMs(ms, false);
            final FrameDecision d = frame(FlatMvWire.FLAG_STATIC, playRatio);
            if (d.state == State.StoppedFull) {
                assertEquals(Reason.WarpTooSlow, d.reason);
                return (int) ((now - start) / 1000);
            }
        }
        return -1;
    }

    @Test
    public void slowWarpStopsAfterTwoWindows() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(20, runSlow(11.0, 40, 2));  // 主機間隔 16.7 ms 的 60% 是 10 ms
    }

    /** 畫面停著時沒有新的 GPU 時間；停下來之前那幾筆不可以每一窗都拿來再判一次。 */
    @Test
    public void oldGpuTimesAreNotJudgedAgainWhileThePictureIsStill() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(-1, runSlow(11.0, 10, 2));  // 第一個窗會是壞的，再一個就停
        for (int i = 0; i < 60 * 60; i++) {
            FlatMvStore.noteInterp(true);
            FlatMvStore.noteStill();
            assertEquals(State.Running, frame(FlatMvWire.FLAG_STATIC, 2).state);
        }
        assertTrue("moving again is still judged", runSlow(11.0, 60, 2) > 0);
    }

    @Test
    public void tripleHasAWiderBudget() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(-1, runSlow(11.0, 40, 3));
    }

    @Test
    public void hostRateChangeRestartsTheWindow() {
        FlatMvStore.markNegotiated(true, null);
        assertEquals(-1, runSlow(11.0, 15, 2));  // 已經有一個壞窗
        assertEquals(1, FlatMvStore.onHostRateChanged());
        assertEquals(20, runSlow(11.0, 40, 2));
        assertEquals(2, FlatMvStore.onHostRateChanged());
    }

    @Test
    public void brokenRendererStops() {
        FlatMvStore.markNegotiated(true, null);
        frame(FlatMvWire.FLAG_STATIC, 2);
        final FrameDecision d = FlatMvStore.evaluateFrame(now + 17, null, false, 2, HOST_60);
        assertEquals(State.StoppedFull, d.state);
        assertEquals(Reason.InitFailed, d.notify);
    }

    @Test
    public void nextSessionStartsClean() {
        FlatMvStore.markNegotiated(true, null);
        FlatMvStore.stop(Reason.InitFailed);
        assertTrue(FlatMvStore.isStopped());
        FlatMvStore.reset();
        assertFalse(FlatMvStore.isStopped());
        FlatMvStore.markNegotiated(true, null);
        assertEquals(State.Waiting, frame(-1, 2).state);
    }
}
