package com.limelight.binding.video;

import com.limelight.LimeLog;

/**
 * §FLAT-FRUC-SRV：server 協力補幀的向量暫存。
 *
 * 對應 moonlight-qt 的 flatmvstore.cpp：解碼執行緒（MediaCodecDecoderRenderer.submitDecodeUnit）
 * 每張 AU 剝掉尾端的向量（H.264／HEVC 的 SEI，或 AV1 的 OBU_PADDING）、解碼後存進固定 16 格的環狀緩衝
 * （key＝送進 MediaCodec 的 presentationTimeUs）；繪製執行緒（FrucRenderer.onFrameAvailable）用這一張的
 * presentationTimeUs 取用。取用時把比它舊的一律丟掉。
 *
 * 為什麼是 16 格：解碼（送幀）執行緒與繪製執行緒是不同執行緒，且兩者之間有解碼延遲；環狀緩衝
 * 讓「向量先到、影像後到」與「影像先到、向量後到」兩種抖動都不會互相踩到。實務上繪製端在
 * onFrameAvailable 內同步取用、上傳到 GL 後就結束，所以同一格要 16 幀之後才會被覆寫，安全。
 *
 * presentationTimeUs 的對應：解碼端存的 key 是「queueInputBuffer 用的 timestampUs」；繪製端理論上
 * 可用 surfaceTexture.getTimestamp()/1000，但本專案 2D 補幀走的是
 * releaseOutputBuffer(index, System.nanoTime()) 的長整數多載（見 MediaCodecDecoderRenderer 的
 * rendererThread），SurfaceTexture 的時間戳會被改成釋放時刻而不是 PTS。因此解碼／輸出端在呼叫
 * onFrameAvailable 之前會先 {@link #setRenderPts} 把真正的 PTS 交過來（同一條執行緒、不會有競爭）。
 */
public final class FlatMvStore {

    /** /serverinfo 的 <VipleStreamVR> bit：server 支援平面串流 server 協力補幀。 */
    public static final int SERVER_CAP_FLAT_FRUC_SRV = 0x1000;

    /**
     * 協商成立（/launch 帶 flatFrucSrv=1 且 server 回 <VipleStreamFlatFrucSrv>1）才為 true。
     * 每次 /launch、/resume 前先 {@link #reset()} 清成 false。
     */
    public static volatile boolean negotiated = false;

    /**
     * 至少收到過一個可用向量（不含 host_off）。繪製端在這變成 true 之前維持原本的 ME，
     * 不要退化成純平均。超過 2 秒仍沒有就 {@link #fallbackToGeneric}，之後不再切過去。
     */
    public static volatile boolean sawVectors = false;

    /** 主機帶 host_off：這一場先改回一般補幀。下一個不是 host_off 的向量會清掉。 */
    public static volatile boolean hostAutoOff = false;

    /** 本機 warp 太慢，連續兩個 10 秒窗口超標。清不掉，這一場留在一般補幀。 */
    public static volatile boolean clientAutoOff = false;

    /**
     * 協商成功但從頭就沒有任何向量：熱切回一般補幀，並停止再剝（解碼器會自己跳過附加資料）。
     * 跟桌面一樣，只在第一張向量出現之前判斷；中途空窗不鎖死，主機恢復才看得到。
     */
    public static volatile boolean fallbackToGeneric = false;

    /** 給 log 用的短原因：no_vectors_timeout／host_cost／host_fps／client_overload／none。 */
    public static volatile String fallbackReason = "none";

    private static final int RING = 16;
    private static final long PTS_NONE = Long.MIN_VALUE;

    /** 一張影像的向量（qx／qy 指向環狀格內重用的陣列；static／reset 時為 null）。 */
    public static final class Field {
        public long seq;          // 遞增序號：繪製端用來判斷「上一張是不是剛好前一張」
        public int flags;
        public int gridW;
        public int gridH;
        public int cell;          // 每格像素（以 srcW×srcH 為準）
        public int srcW;
        public int srcH;
        public int stepQ3;        // 量化步距 × 8
        public short[] qx;
        public short[] qy;

        public boolean hasField() {
            return qx != null && qy != null && gridW > 0 && gridH > 0;
        }
    }

    private static final Object LOCK = new Object();
    private static final Field[] sField = new Field[RING];
    private static final FlatMvWire.Decoded[] sDecoded = new FlatMvWire.Decoded[RING];
    private static final boolean[] sValid = new boolean[RING];
    private static final long[] sKey = new long[RING];
    private static int sNext = 0;
    private static long sSeq = 0;

    // 解碼執行緒暫存（只有一條送幀執行緒會呼叫 stripAccessUnit）
    private static final FlatMvWire.Extract sExtract = new FlatMvWire.Extract();

    // 繪製端這一幀的 presentationTimeUs（輸出端在 onFrameAvailable 前設定）
    private static volatile long sPendingPts = PTS_NONE;

    // 10 秒統計（解碼端的部分在 LOCK 內累加，繪製端的部分由 noteInterp 累加）
    private static int stWith;        // 帶向量的 AU
    private static int stWithout;     // 沒帶向量的 AU
    private static int stDecodeErr;
    private static int stStatic;
    private static long stBytes;      // 向量 SEI 位元組（含包裝）
    private static int stUsed;        // 用向量補出來的幀
    private static int stBlend;       // 沒有向量、退回平均的幀
    private static int stLowConf;     // 信心不足、重複上一張
    private static long logStartMs;
    private static long logBytes;
    private static int logWith;
    private static int logWithout;
    private static int logUsed;
    private static int logBlend;
    private static int logLowConf;

    private static long negotiateMs;
    private static int auSeen;
    /** 至少成功剝到過一張（含 host_off／reset／靜止）。桌面用 auWith>0 擋掉初始逾時。 */
    private static boolean gotAnyExtract;
    private static boolean timeoutLogged;
    private static boolean hostOffLogged;
    private static int badGpuWindows;
    private static final int GPU_RING = 32;
    private static final double[] gpuRing = new double[GPU_RING];
    private static int gpuRingN;
    private static int gpuRingIdx;
    private static double lastGpuMs = -1;
    private static boolean lastGpuStalled;
    private static final FlatMvWire.Status sStatus = new FlatMvWire.Status();

    static {
        for (int i = 0; i < RING; i++) {
            sField[i] = new Field();
            sDecoded[i] = new FlatMvWire.Decoded();
        }
    }

    private FlatMvStore() {
    }

    /**
     * 每次 /launch、/resume 前呼叫：清掉上一個場次的狀態，negotiated 也清成 false。
     * §REVIEW-1203 #10：以前不碰 negotiated，這一場沒提出要求（關掉協力、主機沒有能力位元、VR 場次）時
     * 會沿用上一場的 true——Vulkan 後端被改成 GLES、每張 AU 都去剝向量、2 秒逾時也永遠不觸發。
     * 要求成立時由 NvHTTP 在讀完回應後呼叫 {@link #markNegotiated} 設回 true。
     */
    public static void reset() {
        negotiated = false;
        synchronized (LOCK) {
            for (int i = 0; i < RING; i++) {
                sValid[i] = false;
                sKey[i] = 0;
            }
            sNext = 0;
            sSeq = 0;
            stWith = stWithout = stDecodeErr = stStatic = 0;
            stBytes = 0;
            stUsed = stBlend = stLowConf = 0;
            logStartMs = 0;
            logBytes = 0;
            logWith = logWithout = logUsed = logBlend = logLowConf = 0;
            negotiateMs = 0;
            auSeen = 0;
            gotAnyExtract = false;
            timeoutLogged = false;
            hostOffLogged = false;
            badGpuWindows = 0;
            gpuRingN = 0;
            gpuRingIdx = 0;
            lastGpuMs = -1;
            lastGpuStalled = false;
        }
        sPendingPts = PTS_NONE;
        sawVectors = false;
        hostAutoOff = false;
        clientAutoOff = false;
        fallbackToGeneric = false;
        fallbackReason = "none";
    }

    /** /launch 或 /resume 讀完回應後呼叫。沒接受時 reason 是 server 回的短字（可為空）。 */
    public static void markNegotiated(boolean accepted, String reason) {
        negotiated = accepted;
        negotiateMs = android.os.SystemClock.uptimeMillis();
        if (!accepted) {
            final String why = (reason == null || reason.isEmpty()) ? "server_refused" : reason;
            fallbackReason = why;
            LimeLog.info("[VIPLE-FRUC-SRV] server did not accept flatFrucSrv (reason=" + why
                    + ") - the client interpolates on its own");
        } else {
            LimeLog.info("[VIPLE-FRUC-SRV] negotiated=true: waiting for motion vectors");
        }
    }

    /**
     * 繪製端要不要走 server warp。向量還沒到、主機停用、2 秒逾時、或本機 warp 太慢時維持一般 ME。
     */
    public static boolean useServerWarp() {
        return negotiated && sawVectors && !fallbackToGeneric && !hostAutoOff && !clientAutoOff;
    }

    /** 輸出端在呼叫 FrucRenderer.onFrameAvailable 之前，把這一張真正的 presentationTimeUs 交過來。 */
    public static void setRenderPts(long ptsUs) {
        sPendingPts = ptsUs;
    }

    /** 繪製端取用：回傳輸出端設定、還沒被取用的 PTS；沒有就回 Long.MIN_VALUE（改用 SurfaceTexture 時間戳）。 */
    public static long consumeRenderPts() {
        final long p = sPendingPts;
        sPendingPts = PTS_NONE;
        return p;
    }

    /**
     * 解碼執行緒：AU 尾端若帶向量 SEI，剝掉、解碼、存起來。
     *
     * @param au    整張 AU（送進 MediaCodec 的內容）
     * @param len   AU 長度
     * @param codec 0＝H.264、1＝HEVC、2＝AV1
     * @param ptsUs 這一張送進 MediaCodec 的 presentationTimeUs（＝繪製端取用時的 key）
     * @return 送進 MediaCodec 的長度（剝掉向量之後；沒有向量時原樣回傳 len）
     */
    public static int stripAccessUnit(byte[] au, int len, int codec, long ptsUs) {
        if (!negotiated || fallbackToGeneric || au == null || len <= 0) {
            return len;
        }
        if (codec != 0 && codec != 1 && codec != 2) {
            noteMissingVector();
            return len;
        }

        FlatMvWire.findAndExtract(au, len, codec, sExtract);
        if (sExtract.cut < 0) {
            noteMissingVector();
            return len;
        }

        final int cut = sExtract.cut;
        final int nalBytes = len - cut;

        // §REVIEW-1215 R037：不修——環狀格 16 張後回繞時會原地覆寫繪製端可能還拿著的 Field 與陣列；改成每張複製會讓每幀路徑多出配置。
        // 在環狀格上解碼（解碼本身在鎖外做；環狀格要 16 幀之後才會被覆寫，繪製端早已取用完）
        final int slot = sNext;
        final Field f = sField[slot];
        final FlatMvWire.Decoded d = sDecoded[slot];
        final boolean ok = FlatMvWire.decode(sExtract.body, sExtract.bodyOff, sExtract.bodyLen, d);

        final boolean hostOff = ok && (d.flags & FlatMvWire.FLAG_HOST_OFF) != 0;
        synchronized (LOCK) {
            auSeen++;
            gotAnyExtract = true;
            stWith++;
            stBytes += nalBytes;
            if (ok) {
                if ((d.flags & FlatMvWire.FLAG_STATIC) != 0) {
                    stStatic++;
                }
                f.flags = d.flags;
                f.gridW = d.gridW;
                f.gridH = d.gridH;
                f.cell = 1 << d.cellLog2;
                f.srcW = d.srcW;
                f.srcH = d.srcH;
                f.stepQ3 = d.stepQ3;
                f.qx = d.qx;
                f.qy = d.qy;
                if (hostOff) {
                    noteHostOffLocked(sExtract.body, sExtract.bodyOff, sExtract.bodyLen);
                } else {
                    if (hostAutoOff) {
                        hostAutoOff = false;
                        hostOffLogged = false;
                        LimeLog.info("[VIPLE-FRUC-SRV] host resumed server-assisted interpolation - motion vectors are flowing again");
                    }
                    // reset 也算「有收到向量訊息」，避免第一張就把 2 秒逾時誤觸
                    sawVectors = true;
                }
            } else {
                // 解碼失敗：當作「沒有可用的上一張」，繪製端會退回平均
                stDecodeErr++;
                f.flags = FlatMvWire.FLAG_RESET;
                f.gridW = 0;
                f.gridH = 0;
                f.cell = 16;
                f.srcW = 0;
                f.srcH = 0;
                f.stepQ3 = 0;
                f.qx = null;
                f.qy = null;
            }
            f.seq = ++sSeq;
            sKey[slot] = ptsUs;
            sValid[slot] = true;
            sNext = (slot + 1) % RING;
        }
        return cut;
    }

    /**
     * 繪製執行緒：取 pts 那一張的向量；同時丟掉比它舊的。找不到（或舊的已清掉）回傳 null。
     */
    public static Field take(long ptsUs) {
        Field found = null;
        synchronized (LOCK) {
            for (int i = 0; i < RING; i++) {
                if (!sValid[i]) {
                    continue;
                }
                if (sKey[i] == ptsUs) {
                    found = sField[i];
                    sValid[i] = false;
                } else if (sKey[i] < ptsUs) {
                    // 比這一張舊：不會再用到
                    sValid[i] = false;
                }
            }
        }
        return found;
    }

    /** 繪製執行緒：記一張補幀是用向量還是退回平均。 */
    public static void noteInterp(boolean usedVector) {
        synchronized (LOCK) {
            if (usedVector) {
                stUsed++;
            } else {
                stBlend++;
            }
        }
    }

    /** 繪製執行緒：這一張信心不足，重複上一張。 */
    public static void noteLowConf() {
        synchronized (LOCK) {
            stLowConf++;
        }
    }

    /**
     * 繪製執行緒：一筆 warp 的 GPU 時間（毫秒）。timer query 的結果才拿來判斷要不要停用；
     * glFinish 取样（stalled=true）只寫進 log，不觸發停用（同步本身會把數字墊高）。
     */
    public static void noteGpuMs(double ms, boolean stalled) {
        if (!(ms > 0.0) || ms >= 1000.0) {
            return;
        }
        synchronized (LOCK) {
            lastGpuMs = ms;
            lastGpuStalled = stalled;
            if (!stalled) {
                gpuRing[gpuRingIdx] = ms;
                gpuRingIdx = (gpuRingIdx + 1) % GPU_RING;
                if (gpuRingN < GPU_RING) {
                    gpuRingN++;
                }
            }
        }
    }

    /**
     * 繪製執行緒：每 10 秒印一行統計。hostIntervalMs 是主機每張的間隔（那段時間內要補完一張或兩張），
     * 每張真實畫面的 warp 合計時間 p95 超過它的 60% 連續兩窗就停用。effectiveRatio 是目前實際呈現倍率（2 或 3）。
     */
    public static void maybeLog(double hostIntervalMs, int effectiveRatio) {
        final long now = android.os.SystemClock.uptimeMillis();
        synchronized (LOCK) {
            if (logStartMs == 0) {
                logStartMs = now;
                return;
            }
            if (now - logStartMs < 10000) {
                return;
            }
            final double secs = (now - logStartMs) / 1000.0;
            final int dWith = stWith - logWith;
            final int dWithout = stWithout - logWithout;
            final double kbps = secs > 0 ? (stBytes - logBytes) * 8.0 / 1000.0 / secs : 0;
            final double gpuP95 = gpuPercentile(0.95);
            final int ratio = Math.max(2, effectiveRatio);
            LimeLog.info("[VIPLE-FRUC-SRV] client 10s: vectors=" + dWith + "/" + (dWith + dWithout)
                    + " kbps=" + Math.round(kbps)
                    + " interp_used=" + (stUsed - logUsed)
                    + " interp_lowconf=" + (stLowConf - logLowConf)
                    + " interp_blend_fallback=" + (stBlend - logBlend)
                    + " ratio=" + ratio + "x"
                    + " gpu_ms=" + (lastGpuMs < 0 ? "-1" : String.format(java.util.Locale.US, "%.2f", lastGpuMs))
                    + " gpu_sample=" + (lastGpuMs < 0 ? "none" : (lastGpuStalled ? "stall" : "timer"))
                    + " gpu_p95=" + (gpuRingN == 0 ? "-1" : String.format(java.util.Locale.US, "%.2f", gpuP95))
                    + " decode_err=" + stDecodeErr
                    + " static=" + stStatic
                    + " host_off=" + hostAutoOff
                    + " reason=" + fallbackReason);
            final int active = (stUsed - logUsed) + (stBlend - logBlend) + (stLowConf - logLowConf);
            if (!clientAutoOff && !hostAutoOff && !fallbackToGeneric && useServerWarp()
                    && gpuRingN >= 8 && hostIntervalMs > 1.0 && active >= 30
                    && gpuP95 > hostIntervalMs * FrucSrvTriple.autoOffBudgetFrac(effectiveRatio == 3)) {
                badGpuWindows++;
                if (badGpuWindows >= 2) {
                    clientAutoOff = true;
                    fallbackReason = "client_overload";
                    LimeLog.warning("[VIPLE-FRUC-SRV] client warp GPU p95 " + String.format(java.util.Locale.US, "%.2f", gpuP95)
                            + " ms over " + Math.round(FrucSrvTriple.autoOffBudgetFrac(effectiveRatio == 3) * 100.0) + "% of " + String.format(java.util.Locale.US, "%.2f", hostIntervalMs)
                            + " ms host frame interval - switching to Generic interpolation");
                }
            } else if (!clientAutoOff) {
                badGpuWindows = 0;
            }
            logStartMs = now;
            logWith = stWith;
            logWithout = stWithout;
            logUsed = stUsed;
            logBlend = stBlend;
            logLowConf = stLowConf;
            logBytes = stBytes;
        }
    }

    private static void noteMissingVector() {
        final long now = android.os.SystemClock.uptimeMillis();
        boolean fire = false;
        long elapsed = 0;
        int seen = 0;
        int without = 0;
        synchronized (LOCK) {
            stWithout++;
            auSeen++;
            seen = auSeen;
            without = stWithout;
            // 桌面（d3d11va／vkfruc）：auWith>0 之後就不再做 2 秒逾時。host_off 也算有收到，
            // 之後保持剝除，主機恢復送向量才切得回來。中途空窗維持協力路徑的零向量混合，不鎖死。
            if (fallbackToGeneric || timeoutLogged || gotAnyExtract) {
                return;
            }
            elapsed = negotiateMs == 0 ? 0 : now - negotiateMs;
            fire = elapsed >= 2000 && (seen >= 10 || elapsed >= 2500);
            if (fire) {
                timeoutLogged = true;
                fallbackToGeneric = true;
                fallbackReason = "no_vectors_timeout";
            }
        }
        if (fire) {
            LimeLog.warning("[VIPLE-FRUC-SRV] no motion vectors received after " + elapsed
                    + " ms (frames=" + seen + ", auWithout=" + without
                    + ", reason=no_vectors_timeout) - switching to Generic interpolation");
        }
    }

    private static void noteHostOffLocked(byte[] body, int off, int len) {
        hostAutoOff = true;
        final boolean haveStatus = FlatMvWire.readStatus(body, off, len, sStatus);
        fallbackReason = haveStatus && sStatus.reason == FlatMvWire.HOST_OFF_REASON_FPS ? "host_fps" : "host_cost";
        if (!hostOffLogged) {
            hostOffLogged = true;
            final String extra = haveStatus
                    ? (", gpu_ms=" + (sStatus.gpuMsX100 / 100.0)
                        + " cpu_ms=" + (sStatus.cpuMsX100 / 100.0)
                        + " budget_ms=" + (sStatus.budgetMsX100 / 100.0)
                        + " load_pct=" + sStatus.loadPct)
                    : "";
            LimeLog.warning("[VIPLE-FRUC-SRV] host disabled server-assisted interpolation (reason="
                    + fallbackReason + extra + ") - switching to Generic interpolation");
        }
    }

    private static double gpuPercentile(double p) {
        if (gpuRingN <= 0) {
            return -1;
        }
        final double[] copy = new double[gpuRingN];
        System.arraycopy(gpuRing, 0, copy, 0, gpuRingN);
        java.util.Arrays.sort(copy);
        int idx = (int) Math.floor(p * (copy.length - 1));
        if (idx < 0) {
            idx = 0;
        }
        if (idx >= copy.length) {
            idx = copy.length - 1;
        }
        return copy[idx];
    }
}
