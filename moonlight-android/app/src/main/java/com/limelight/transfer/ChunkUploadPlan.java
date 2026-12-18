package com.limelight.transfer;

/**
 * §XFER-CHUNK：client → host 分段上傳的決策（純邏輯，不碰 Android API）。
 *
 * 與 moonlight-qt 的 streaming/transfer/chunkuploadplan.h 是同一套規則，改一邊要改另一邊；協定在 server 的
 * Sunshine/src/xfer_chunk.h。和 Qt 版的差別只有一個：Android 的部分提供者不給檔案大小，總長可以是「不知道」，
 * 讀到檔尾（{@link #noteEndOfData}）才確定。
 */
final class ChunkUploadPlan {
    static final long MIN_SEGMENT = 64L * 1024;
    /** server 的單段上限（xfer_chunk::k_max_segment_bytes） */
    static final long MAX_SEGMENT = 16L * 1024 * 1024;
    /** 連續失敗幾次就放棄（成功一段就歸零）。退避 1、2、4、8、8、8 秒，合計約 31 秒，在 server 的閒置上限（120 秒）內 */
    static final int MAX_CONSECUTIVE_RETRIES = 6;
    /** 409 offset_mismatch 最多接受幾次（一直對不上＝兩邊有問題，不要無限循環） */
    static final int MAX_RESYNCS = 64;
    /** 一段的讀寫閒置逾時（毫秒） */
    static final int SEGMENT_IDLE_TIMEOUT_MS = 60000;

    enum Action { SEND_NEXT, FINISH, RETRY_AFTER, FAIL }

    static final class Step {
        final Action action;
        final int delayMs;
        final String reason;

        Step(Action action, int delayMs, String reason) {
            this.action = action;
            this.delayMs = delayMs;
            this.reason = reason;
        }
    }

    /** server 宣告的段大小 → 這次要用的段大小；0＝不分段（舊 server 沒宣告） */
    static long segmentSizeFromCommand(double announced) {
        if (!(announced > 0) || Double.isNaN(announced)) {
            return 0;
        }
        if (announced < MIN_SEGMENT) {
            return MIN_SEGMENT;
        }
        if (announced > MAX_SEGMENT) {
            return MAX_SEGMENT;
        }
        return (long) announced;
    }

    /** HTTP 回應的歸類（status＝0：沒有 HTTP 回應，連線失敗或逾時） */
    enum Reply { ACCEPTED, OFFSET_MISMATCH, TRANSIENT, FATAL }

    static Reply classify(int httpStatus, boolean errorIsOffsetMismatch, boolean errorIsBusy) {
        if (httpStatus == 200) return Reply.ACCEPTED;
        if (httpStatus == 0) return Reply.TRANSIENT;
        if (httpStatus == 409 && errorIsOffsetMismatch) return Reply.OFFSET_MISMATCH;
        if (httpStatus == 409 && errorIsBusy) return Reply.TRANSIENT;
        // 其他：server 已經自己收掉這一筆（取消、長度不符、磁碟滿、寫入失敗…）
        return Reply.FATAL;
    }

    private long total;  // < 0＝還不知道
    private final long segment;
    private long offset = 0;
    private int segments = 0;
    private int consecutiveFailures = 0;
    private int totalRetries = 0;
    private int resyncs = 0;

    ChunkUploadPlan(long total, long segment) {
        this.total = total;
        this.segment = segment > 0 ? segment : MIN_SEGMENT;
    }

    long offset() { return offset; }
    long total() { return total; }
    boolean totalKnown() { return total >= 0; }
    int segmentsSent() { return segments; }
    int retries() { return totalRetries; }
    int resyncs() { return resyncs; }

    /** 下一段最多讀多少（總長不知道時就是一整段，讀到的比較少＝到檔尾了） */
    long nextLength() {
        if (total < 0) return segment;
        return Math.min(segment, Math.max(0, total - offset));
    }

    /** 讀到檔尾：總長＝目前讀到的位置 */
    void noteEndOfData(long endOffset) {
        if (total < 0) {
            total = endOffset;
        }
    }

    /** 200 {"ok":true,"next":N}：N 一定是 offset＋這段長度，不是就是兩邊不同步 */
    Step onAccepted(long serverNext, long sentLength) {
        if (serverNext != offset + sentLength || (total >= 0 && serverNext > total)) {
            return new Step(Action.FAIL, 0, "bad_next");
        }
        offset = serverNext;
        consecutiveFailures = 0;
        segments++;
        return afterProgress();
    }

    /** 409 {"error":"offset_mismatch","next":N}：server 已經有 N 位元組，從 N 接著送 */
    Step onOffsetMismatch(long serverNext) {
        if (serverNext < 0 || (total >= 0 && serverNext > total)) {
            return new Step(Action.FAIL, 0, "bad_next");
        }
        if (++resyncs > MAX_RESYNCS) {
            return new Step(Action.FAIL, 0, "resync_loop");
        }
        offset = serverNext;
        return afterProgress();
    }

    /** 連線斷了、逾時、409 busy：退避後重送這一段（收尾請求也一樣） */
    Step onTransientError() {
        if (++consecutiveFailures > MAX_CONSECUTIVE_RETRIES) {
            return new Step(Action.FAIL, 0, "upload_failed");
        }
        totalRetries++;
        int shift = Math.min(consecutiveFailures - 1, 3);
        return new Step(Action.RETRY_AFTER, 1000 << shift, "");
    }

    private Step afterProgress() {
        if (total >= 0 && offset >= total) {
            return new Step(Action.FINISH, 0, "");
        }
        return new Step(Action.SEND_NEXT, 0, "");
    }
}
