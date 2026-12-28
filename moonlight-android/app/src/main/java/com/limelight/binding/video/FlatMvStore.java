package com.limelight.binding.video;

import com.limelight.LimeLog;

/**
 * §FLAT-FRUC-SRV：server 協力補幀的向量暫存。
 *
 * 對應 moonlight-qt 的 flatmvstore.cpp：解碼執行緒（MediaCodecDecoderRenderer.submitDecodeUnit）
 * 每張 AU 剝掉尾端的向量（H.264／HEVC 的 SEI，或 AV1 的 OBU_PADDING）、存進固定 16 格的環狀緩衝
 * （key＝送進 MediaCodec 的 presentationTimeUs）；繪製執行緒（FrucRenderer.onFrameAvailable）用這一張的
 * presentationTimeUs 取用。取用時把比它舊的一律丟掉。
 *
 * 為什麼是 16 格：解碼（送幀）執行緒與繪製執行緒是不同執行緒，且兩者之間有解碼延遲；環狀緩衝
 * 讓「向量先到、影像後到」與「影像先到、向量後到」兩種抖動都不會互相踩到。實務上繪製端在
 * onFrameAvailable 內同步取用、上傳到 GL 後就結束，所以同一格要 16 幀之後才會被覆寫，安全。
 *
 * §REVIEW-1224 P8-3：剝的時候只讀標頭（旗標當場生效），向量等畫面交給解碼器之後才解（{@link #decodePending}）。
 * 向量要解零點幾到一兩毫秒，以前這段時間畫面都在等。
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

    /** 主機帶 host_off：它停用了向量。下一個不是 host_off 的向量會清掉。 */
    static volatile boolean hostAutoOff = false;

    /**
     * 這一場已經停補（狀態機在 StoppedFull／StoppedHalf，不會自己恢復）。解碼執行緒照樣剝掉向量，但不必再解；
     * 從頭就沒收過向量的連找都不用找（解碼器會自己跳過附加資料）。
     */
    private static volatile boolean stopped = false;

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
        /** 解得開、而且不是主機的停用通知（靜止與 reset 也算）。 */
        public boolean usable;
        /** 標頭已讀、向量還沒解完。 */
        private boolean pending;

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

    // 解碼執行緒暫存（只有一條送幀執行緒會呼叫 stripAccessUnit 與 decodePending）
    private static final FlatMvWire.Extract sExtract = new FlatMvWire.Extract();
    private static int pendingSlot = -1;  // sExtract 裡還沒解的向量屬於哪一格

    /** 影像先到、向量還在解時最多等多久。解碼器至少要好幾毫秒才吐得出畫面，正常不會等到。 */
    private static final long TAKE_WAIT_NS = 2_000_000L;
    /** 等不到向量時交給繪製端的替身：原本那一格還會被解碼執行緒寫入。 */
    private static final Field sNoVectors = new Field();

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
    private static int stStill;       // 畫面沒有變、補幀沒有算也沒有送的張數（也算在上面三項裡）
    private static int stVecWait;     // 影像到了向量還沒解完、等了一下的張數
    private static int stVecLate;     // 等到逾時、當作沒有向量的張數
    private static final double[] vecMs = new double[1024];  // 這一窗每張解向量花的時間
    private static int vecN;
    private static long logStartMs;
    private static long logBytes;
    private static int logWith;
    private static int logWithout;
    private static int logUsed;
    private static int logBlend;
    private static int logLowConf;
    private static int logStill;
    private static int logVecWait;
    private static int logVecLate;

    /** 至少成功剝到過一張（含 host_off／reset／靜止）。 */
    private static volatile boolean gotAnyExtract;
    private static boolean hostOffLogged;
    private static String hostOffReason = "none";

    // 補不補幀由狀態機決定。放在這裡而不是繪製端：解碼器或補幀後端中途重建時，狀態才接得上。
    private static final FrucSession.Machine machine = new FrucSession.Machine();
    private static final FrucSession.Input machineIn = new FrucSession.Input();
    private static final FrameDecision decision = new FrameDecision();
    private static long lastFrameMs;
    private static int windowId;
    private static int hostRateChanges;
    private static String slowWarpDetail = "";
    // §FRUC-SLOW：繪製端直接請狀態機停補時，下一步回報 change 之前的狀態（log 才不會從 stopped_full 變 stopped_full）
    private static FrucSession.State stopFromState = null;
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

    /** {@link #evaluateFrame} 的結果。同一個物件重複使用，只給繪製執行緒讀。 */
    public static final class FrameDecision {
        /** 這一張要不要補幀；false＝直接顯示真實畫面。 */
        public boolean interpolate;
        /** 主機該送目標幀率的幾分之一（1＝全幀）。 */
        public int hostRatio;
        public boolean changed;
        /** changed 時換之前的狀態。 */
        public FrucSession.State from = FrucSession.State.NotPlanned;
        public FrucSession.State state = FrucSession.State.NotPlanned;
        public FrucSession.Reason reason = FrucSession.Reason.None;
        /** 要告訴使用者的原因；None＝不提示。 */
        public FrucSession.Reason notify = FrucSession.Reason.None;
    }

    /**
     * 每次 /launch、/resume 前呼叫：清掉上一個場次的狀態，negotiated 也清成 false。
     * §REVIEW-1203 #10：以前不碰 negotiated，這一場沒提出要求（關掉補幀、主機沒有能力位元、VR 場次）時
     * 會沿用上一場的 true——每張 AU 都去剝向量、2 秒逾時也永遠不觸發。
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
            stWith = stWithout = stDecodeErr = stStatic = 0;
            stBytes = 0;
            stUsed = stBlend = stLowConf = stStill = stVecWait = stVecLate = 0;
            logStartMs = 0;
            logBytes = 0;
            logWith = logWithout = logUsed = logBlend = logLowConf = logStill = logVecWait = logVecLate = 0;
            vecN = 0;
            pendingSlot = -1;
            gotAnyExtract = false;
            hostOffLogged = false;
            hostOffReason = "none";
            gpuRingN = 0;
            gpuRingIdx = 0;
            lastGpuMs = -1;
            lastGpuStalled = false;
            lastFrameMs = 0;
            windowId = 0;
            hostRateChanges = 0;
            slowWarpDetail = "";
            stopFromState = null;
            machine.begin(false);
            hostAutoOff = false;
            stopped = false;
        }
        sPendingPts = PTS_NONE;
    }

    /** /launch 或 /resume 讀完回應後呼叫。沒接受時 reason 是 server 回的短字（可為空）。 */
    public static void markNegotiated(boolean accepted, String reason) {
        synchronized (LOCK) {
            machine.begin(accepted);
        }
        negotiated = accepted;
        if (!accepted) {
            final String why = (reason == null || reason.isEmpty()) ? "server_refused" : reason;
            LimeLog.info("[VIPLE-FRUC-SRV] server did not accept flatFrucSrv (reason=" + why
                    + ") - this session does not interpolate");
        } else {
            LimeLog.info("[VIPLE-FRUC-SRV] negotiated=true: waiting for motion vectors");
        }
    }

    /**
     * 繪製執行緒：每張真實畫面無條件呼叫一次，決定這一張要不要補、主機該送多少。
     *
     * @param field          這一張的向量（{@link #take} 的結果，可為 null）
     * @param resourcesOk    補幀需要的貼圖都還能用
     * @param playRatio      目前要補的倍率（三倍場次降級後是 2）
     * @param hostIntervalMs 主機每張的間隔；那段時間內要補完一張或兩張
     */
    public static FrameDecision evaluateFrame(Field field, boolean resourcesOk, int playRatio, double hostIntervalMs) {
        return evaluateFrame(android.os.SystemClock.uptimeMillis(), field, resourcesOk, playRatio, hostIntervalMs);
    }

    static FrameDecision evaluateFrame(long nowMs, Field field, boolean resourcesOk, int playRatio,
                                       double hostIntervalMs) {
        String why = null;
        synchronized (LOCK) {
            final FrucSession.State before = machine.state();
            final FrucSession.Input in = machineIn;
            in.nowMs = nowMs;
            in.resourcesOk = resourcesOk;
            in.hostOff = hostAutoOff;
            in.gotVector = field != null && field.usable;
            in.realGapMs = lastFrameMs != 0 ? nowMs - lastFrameMs : 0;
            in.expectedGapMs = hostIntervalMs;
            in.playRatio = playRatio;
            in.windowBad = rollWindow(nowMs, hostIntervalMs, playRatio);
            in.windowId = windowId;
            lastFrameMs = nowMs;

            final FrucSession.Output out = machine.step(in);
            decision.interpolate = out.interpolate;
            decision.hostRatio = out.hostRatio;
            decision.changed = out.changed;
            decision.from = before;
            decision.state = machine.state();
            decision.reason = machine.reason();
            decision.notify = out.notify;
            if (out.changed) {
                if (stopFromState != null) {
                    decision.from = stopFromState;
                    stopFromState = null;
                }
                stopped = isStopped(decision.state);
                if (decision.state == FrucSession.State.StoppedFull) {
                    if (decision.reason == FrucSession.Reason.NoVectors) {
                        why = "no motion vectors received (auWith=" + stWith + ", auWithout=" + stWithout + ")";
                    } else if (decision.reason == FrucSession.Reason.WarpTooSlow) {
                        why = slowWarpDetail;
                    }
                }
            }
        }
        if (why != null) {
            LimeLog.warning("[VIPLE-FRUC-SRV] " + why + " - switching to the full frame rate");
        }
        return decision;
    }

    private static boolean isStopped(FrucSession.State state) {
        return state == FrucSession.State.StoppedFull || state == FrucSession.State.StoppedHalf;
    }

    /** 這一場已經停補（效能視窗用）。 */
    public static boolean isStopped() {
        return stopped;
    }

    /** 補幀後端建不起來：整場不再補。主機要改送全幀由呼叫端負責（那時還沒有繪製執行緒）。 */
    public static void stop(FrucSession.Reason why) {
        synchronized (LOCK) {
            machine.stop(why, true);
            stopped = isStopped(machine.state());
        }
    }

    /**
     * §FRUC-SLOW：繪製執行緒判定補幀持續跟不上時，沿著既有的 WarpTooSlow 停補流程走：
     * 狀態機進 StoppedFull、下一步請主機改送完整幀率並提示使用者。
     */
    public static void stopSlow(String reasonDetail) {
        synchronized (LOCK) {
            if (machine.state() != FrucSession.State.Running) {
                return;
            }
            slowWarpDetail = reasonDetail != null ? reasonDetail : "";
            stopFromState = machine.state();
            machine.stop(FrucSession.Reason.WarpTooSlow, true);
            stopped = isStopped(machine.state());
        }
    }

    /**
     * 請主機改了幀率之後呼叫：間隔變了，算到一半的 10 秒窗與 GPU 時間不能跟新的混在一起。
     * 回傳這一場第幾次改。
     */
    public static int onHostRateChanged() {
        synchronized (LOCK) {
            gpuRingN = 0;
            gpuRingIdx = 0;
            machine.clearWindows();
            startWindow(0);
            return ++hostRateChanges;
        }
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
     * 解碼執行緒：AU 尾端若帶向量 SEI，剝掉、讀標頭、存起來。向量本身由 {@link #decodePending} 解，
     * 把這張 AU 交給解碼器之後（交不出去也一樣）一定要呼叫它。
     *
     * @param au    整張 AU（送進 MediaCodec 的內容）
     * @param len   AU 長度
     * @param codec 0＝H.264、1＝HEVC、2＝AV1
     * @param ptsUs 這一張送進 MediaCodec 的 presentationTimeUs（＝繪製端取用時的 key）
     * @param frameNumber 主機給的幀號。少掉的畫面要看得出來：向量是對主機的前一張算的，拿來移更早的畫面位移會不對
     * @return 送進 MediaCodec 的長度（剝掉向量之後；沒有向量時原樣回傳 len）
     */
    public static int stripAccessUnit(byte[] au, int len, int codec, long ptsUs, long frameNumber) {
        if (!negotiated || (stopped && !gotAnyExtract) || au == null || len <= 0) {
            return len;
        }
        if (codec != 0 && codec != 1 && codec != 2) {
            noteMissingVector();
            return len;
        }

        decodePending();  // 正常已經解掉了；sExtract 只有一份，不能蓋掉還沒解的
        FlatMvWire.findAndExtract(au, len, codec, sExtract);
        if (sExtract.cut < 0) {
            noteMissingVector();
            return len;
        }

        final int cut = sExtract.cut;
        final int nalBytes = len - cut;
        if (stopped) {
            synchronized (LOCK) {
                stWith++;
                stBytes += nalBytes;
            }
            return cut;
        }

        // §REVIEW-1215 R037：不修——環狀格 16 張後回繞時會原地覆寫繪製端可能還拿著的 Field 與陣列；改成每張複製會讓每幀路徑多出配置。
        final int slot = sNext;
        final Field f = sField[slot];
        final FlatMvWire.Decoded d = sDecoded[slot];
        final boolean ok = FlatMvWire.decodeHeader(sExtract.body, sExtract.bodyOff, sExtract.bodyLen, d);
        final boolean vectorsLater = ok && FlatMvWire.hasVectors(d.flags);

        final boolean hostOff = ok && (d.flags & FlatMvWire.FLAG_HOST_OFF) != 0;
        synchronized (LOCK) {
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
                f.qx = null;
                f.qy = null;
                f.usable = !hostOff;
                if (hostOff) {
                    noteHostOffLocked(sExtract.body, sExtract.bodyOff, sExtract.bodyLen);
                } else {
                    if (hostAutoOff) {
                        hostAutoOff = false;
                        hostOffLogged = false;
                        LimeLog.info("[VIPLE-FRUC-SRV] host resumed server-assisted interpolation - motion vectors are flowing again");
                    }
                }
            } else {
                noteUndecodableLocked(f);
            }
            f.pending = vectorsLater;
            f.seq = frameNumber;
            sKey[slot] = ptsUs;
            sValid[slot] = true;
            sNext = (slot + 1) % RING;
        }
        if (vectorsLater) {
            pendingSlot = slot;
        }
        return cut;
    }

    /**
     * 解碼執行緒：解剛才 {@link #stripAccessUnit} 剝下來的向量；沒有就立刻返回。
     * 解碼本身在鎖外做；環狀格要 16 幀之後才會被覆寫，繪製端早已取用完。
     */
    public static void decodePending() {
        final int slot = pendingSlot;
        if (slot < 0) {
            return;
        }
        pendingSlot = -1;
        final long t0 = System.nanoTime();
        final FlatMvWire.Decoded d = sDecoded[slot];
        final boolean ok = FlatMvWire.decodeVectors(sExtract.body, sExtract.bodyOff, sExtract.bodyLen, d);
        final double ms = (System.nanoTime() - t0) / 1_000_000.0;
        synchronized (LOCK) {
            final Field f = sField[slot];
            if (ok) {
                f.qx = d.qx;
                f.qy = d.qy;
            } else {
                noteUndecodableLocked(f);
            }
            f.pending = false;
            if (vecN < vecMs.length) {
                vecMs[vecN++] = ms;
            }
            LOCK.notifyAll();
        }
    }

    /** 解碼失敗：當作「沒有可用的上一張」，繪製端會退回平均。 */
    private static void noteUndecodableLocked(Field f) {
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
        f.usable = false;
    }

    /** 等向量解完；逾時就回傳一份沒有向量的（繪製端會退回平均）。 */
    private static Field awaitVectorsLocked(Field f) {
        stVecWait++;
        final long deadline = System.nanoTime() + TAKE_WAIT_NS;
        while (f.pending) {
            final long left = deadline - System.nanoTime();
            if (left <= 0) {
                break;
            }
            try {
                LOCK.wait(left / 1_000_000L, (int) (left % 1_000_000L));
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                break;
            }
        }
        if (!f.pending) {
            return f;
        }
        stVecLate++;
        sNoVectors.seq = f.seq;
        sNoVectors.flags = f.flags;
        sNoVectors.gridW = f.gridW;
        sNoVectors.gridH = f.gridH;
        sNoVectors.cell = f.cell;
        sNoVectors.srcW = f.srcW;
        sNoVectors.srcH = f.srcH;
        sNoVectors.stepQ3 = f.stepQ3;
        sNoVectors.usable = f.usable;
        return sNoVectors;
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
            if (found != null && found.pending) {
                found = awaitVectorsLocked(found);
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

    /** 繪製執行緒：這一張跟螢幕上的一樣，補幀沒有算也沒有送。 */
    public static void noteStill() {
        synchronized (LOCK) {
            stStill++;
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
     * 每 10 秒印一行統計、結束一個窗，回傳這一窗超標的原因（沒到 10 秒或沒超標都是 None）。
     * 每張真實畫面的 warp 合計時間 p95 超過主機間隔的 60%（三倍 120%）就算太慢。
     */
    private static FrucSession.Reason rollWindow(long now, double hostIntervalMs, int playRatio) {
        if (logStartMs == 0) {
            startWindow(now);
            return FrucSession.Reason.None;
        }
        if (now - logStartMs < 10000) {
            return FrucSession.Reason.None;
        }
        final double secs = (now - logStartMs) / 1000.0;
        final int dWith = stWith - logWith;
        final int dWithout = stWithout - logWithout;
        final double kbps = secs > 0 ? (stBytes - logBytes) * 8.0 / 1000.0 / secs : 0;
        final double gpuP95 = percentile(gpuRing, gpuRingN, 0.95);
        final boolean triple = playRatio == 3;
        final FrucSession.State state = machine.state();
        LimeLog.info("[VIPLE-FRUC-SRV] client 10s: vectors=" + dWith + "/" + (dWith + dWithout)
                + " kbps=" + Math.round(kbps)
                + " interp_used=" + (stUsed - logUsed)
                + " interp_lowconf=" + (stLowConf - logLowConf)
                + " interp_blend_fallback=" + (stBlend - logBlend)
                + " still_skip=" + (stStill - logStill)
                + " ratio=" + (stopped ? 1 : triple ? 3 : 2) + "x"
                + " gpu_ms=" + (lastGpuMs < 0 ? "-1" : String.format(java.util.Locale.US, "%.2f", lastGpuMs))
                + " gpu_sample=" + (lastGpuMs < 0 ? "none" : (lastGpuStalled ? "stall" : "timer"))
                + " gpu_p95=" + (gpuRingN == 0 ? "-1" : String.format(java.util.Locale.US, "%.2f", gpuP95))
                + " decode_err=" + stDecodeErr
                + " static=" + stStatic
                + " vec_ms=" + (vecN == 0 ? "-1" : String.format(java.util.Locale.US, "%.2f/%.2f",
                        percentile(vecMs, vecN, 0.5), percentile(vecMs, vecN, 0.95)))
                + " vec_wait=" + (stVecWait - logVecWait)
                + " vec_late=" + (stVecLate - logVecLate)
                + " host_off=" + hostAutoOff
                + " state=" + state.code
                + " reason=" + machine.reason().code);
        FrucSession.Reason bad = FrucSession.Reason.None;
        // 沒有算的不算：GPU 時間的紀錄還是之前的，不可以拿來一判再判
        final int active = (stUsed - logUsed) + (stBlend - logBlend) + (stLowConf - logLowConf) - (stStill - logStill);
        final double budgetFrac = FrucSrvTriple.autoOffBudgetFrac(triple);
        if (state == FrucSession.State.Running && gpuRingN >= 8 && hostIntervalMs > 1.0 && active >= 30
                && gpuP95 > hostIntervalMs * budgetFrac) {
            bad = FrucSession.Reason.WarpTooSlow;
            slowWarpDetail = "client warp GPU p95 " + String.format(java.util.Locale.US, "%.2f", gpuP95)
                    + " ms over " + Math.round(budgetFrac * 100.0) + "% of "
                    + String.format(java.util.Locale.US, "%.2f", hostIntervalMs) + " ms host frame interval";
        }
        windowId++;
        startWindow(now);
        return bad;
    }

    /** now＝0：從下一張畫面開始算。 */
    private static void startWindow(long now) {
        logStartMs = now;
        logWith = stWith;
        logWithout = stWithout;
        logUsed = stUsed;
        logBlend = stBlend;
        logLowConf = stLowConf;
        logStill = stStill;
        logVecWait = stVecWait;
        logVecLate = stVecLate;
        vecN = 0;
        logBytes = stBytes;
    }

    private static void noteMissingVector() {
        synchronized (LOCK) {
            stWithout++;
        }
    }

    private static void noteHostOffLocked(byte[] body, int off, int len) {
        hostAutoOff = true;
        final boolean haveStatus = FlatMvWire.readStatus(body, off, len, sStatus);
        hostOffReason = haveStatus && sStatus.reason == FlatMvWire.HOST_OFF_REASON_FPS ? "host_fps" : "host_cost";
        if (!hostOffLogged) {
            hostOffLogged = true;
            final String extra = haveStatus
                    ? (", gpu_ms=" + (sStatus.gpuMsX100 / 100.0)
                        + " cpu_ms=" + (sStatus.cpuMsX100 / 100.0)
                        + " budget_ms=" + (sStatus.budgetMsX100 / 100.0)
                        + " load_pct=" + sStatus.loadPct)
                    : "";
            LimeLog.warning("[VIPLE-FRUC-SRV] host disabled server-assisted interpolation (reason="
                    + hostOffReason + extra + ") - switching to the full frame rate");
        }
    }

    private static double percentile(double[] v, int n, double p) {
        if (n <= 0) {
            return -1;
        }
        final double[] copy = java.util.Arrays.copyOf(v, n);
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
