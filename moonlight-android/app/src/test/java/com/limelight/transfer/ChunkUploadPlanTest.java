// §XFER-CHUNK：跟 FramePacingPolicyTest 一樣，gradle 還沒掛 junit，這個檔用 javac＋JUnit 4 直接跑。
// 規則與 moonlight-qt/tests/xfer_chunk_policy 相同（兩邊的 ChunkUpload 規則要一致）。
package com.limelight.transfer;

import org.junit.Assert;
import org.junit.Test;

public class ChunkUploadPlanTest {
    private static final long MIB = 1024L * 1024;

    @Test
    public void capabilityNegotiation() {
        // 舊 server 不帶 chunk_size → 0＝照舊整檔上傳
        Assert.assertEquals(0, ChunkUploadPlan.segmentSizeFromCommand(0));
        Assert.assertEquals(0, ChunkUploadPlan.segmentSizeFromCommand(-1));
        Assert.assertEquals(0, ChunkUploadPlan.segmentSizeFromCommand(Double.NaN));
        Assert.assertEquals(8 * MIB, ChunkUploadPlan.segmentSizeFromCommand(8.0 * MIB));
        Assert.assertEquals(ChunkUploadPlan.MIN_SEGMENT, ChunkUploadPlan.segmentSizeFromCommand(10));
        Assert.assertEquals(ChunkUploadPlan.MAX_SEGMENT, ChunkUploadPlan.segmentSizeFromCommand(1e12));
    }

    @Test
    public void knownSizeSequential() {
        ChunkUploadPlan p = new ChunkUploadPlan(20 * MIB, 8 * MIB);
        Assert.assertEquals(8 * MIB, p.nextLength());
        Assert.assertEquals(ChunkUploadPlan.Action.SEND_NEXT, p.onAccepted(8 * MIB, 8 * MIB).action);
        Assert.assertEquals(ChunkUploadPlan.Action.SEND_NEXT, p.onAccepted(16 * MIB, 8 * MIB).action);
        Assert.assertEquals(4 * MIB, p.nextLength());
        Assert.assertEquals(ChunkUploadPlan.Action.FINISH, p.onAccepted(20 * MIB, 4 * MIB).action);
        Assert.assertEquals(3, p.segmentsSent());
    }

    @Test
    public void unknownSizeFinishesAtEndOfData() {
        ChunkUploadPlan p = new ChunkUploadPlan(-1, 8 * MIB);
        Assert.assertFalse(p.totalKnown());
        Assert.assertEquals(8 * MIB, p.nextLength());
        Assert.assertEquals(ChunkUploadPlan.Action.SEND_NEXT, p.onAccepted(8 * MIB, 8 * MIB).action);
        // 第二段只讀到 3 MiB＝到檔尾
        p.noteEndOfData(11 * MIB);
        Assert.assertTrue(p.totalKnown());
        Assert.assertEquals(ChunkUploadPlan.Action.FINISH, p.onAccepted(11 * MIB, 3 * MIB).action);
    }

    @Test
    public void zeroByteFileSendsOneEmptySegment() {
        ChunkUploadPlan p = new ChunkUploadPlan(0, 8 * MIB);
        Assert.assertEquals(0, p.nextLength());
        Assert.assertEquals(ChunkUploadPlan.Action.FINISH, p.onAccepted(0, 0).action);
    }

    @Test
    public void resumeFromServerOffset() {
        ChunkUploadPlan p = new ChunkUploadPlan(16 * MIB, 8 * MIB);
        p.onAccepted(8 * MIB, 8 * MIB);
        ChunkUploadPlan.Step r = p.onTransientError();
        Assert.assertEquals(ChunkUploadPlan.Action.RETRY_AFTER, r.action);
        Assert.assertEquals(1000, r.delayMs);
        Assert.assertEquals(ChunkUploadPlan.Action.SEND_NEXT, p.onOffsetMismatch(11 * MIB).action);
        Assert.assertEquals(11 * MIB, p.offset());
        Assert.assertEquals(ChunkUploadPlan.Action.FINISH, p.onAccepted(16 * MIB, 5 * MIB).action);
        Assert.assertEquals(ChunkUploadPlan.Action.FAIL, new ChunkUploadPlan(8 * MIB, 8 * MIB).onOffsetMismatch(9 * MIB).action);
    }

    @Test
    public void badNextFails() {
        ChunkUploadPlan p = new ChunkUploadPlan(16 * MIB, 8 * MIB);
        Assert.assertEquals(ChunkUploadPlan.Action.FAIL, p.onAccepted(4 * MIB, 8 * MIB).action);
    }

    @Test
    public void backoffAndGiveUp() {
        ChunkUploadPlan p = new ChunkUploadPlan(64 * MIB, 8 * MIB);
        int[] expect = {1000, 2000, 4000, 8000, 8000, 8000};
        int total = 0;
        for (int d : expect) {
            ChunkUploadPlan.Step s = p.onTransientError();
            Assert.assertEquals(ChunkUploadPlan.Action.RETRY_AFTER, s.action);
            Assert.assertEquals(d, s.delayMs);
            total += d;
        }
        Assert.assertEquals(ChunkUploadPlan.Action.FAIL, p.onTransientError().action);
        Assert.assertTrue("重試等待要在 server 的閒置上限（120 秒）內", total < 120000);

        ChunkUploadPlan q = new ChunkUploadPlan(64 * MIB, 8 * MIB);
        for (int i = 0; i < 5; i++) {
            q.onTransientError();
        }
        q.onAccepted(8 * MIB, 8 * MIB);
        Assert.assertEquals(1000, q.onTransientError().delayMs);  // 成功一段就歸零
    }

    @Test
    public void resyncLoopIsBounded() {
        ChunkUploadPlan p = new ChunkUploadPlan(64 * MIB, 8 * MIB);
        boolean failed = false;
        for (int i = 0; i < ChunkUploadPlan.MAX_RESYNCS + 2 && !failed; i++) {
            failed = p.onOffsetMismatch(0).action == ChunkUploadPlan.Action.FAIL;
        }
        Assert.assertTrue(failed);
    }

    @Test
    public void classify() {
        Assert.assertEquals(ChunkUploadPlan.Reply.ACCEPTED, ChunkUploadPlan.classify(200, false, false));
        Assert.assertEquals(ChunkUploadPlan.Reply.TRANSIENT, ChunkUploadPlan.classify(0, false, false));
        Assert.assertEquals(ChunkUploadPlan.Reply.OFFSET_MISMATCH, ChunkUploadPlan.classify(409, true, false));
        Assert.assertEquals(ChunkUploadPlan.Reply.TRANSIENT, ChunkUploadPlan.classify(409, false, true));
        Assert.assertEquals(ChunkUploadPlan.Reply.FATAL, ChunkUploadPlan.classify(409, false, false));
        Assert.assertEquals(ChunkUploadPlan.Reply.FATAL, ChunkUploadPlan.classify(410, false, false));
        Assert.assertEquals(ChunkUploadPlan.Reply.FATAL, ChunkUploadPlan.classify(507, false, false));
    }
}
