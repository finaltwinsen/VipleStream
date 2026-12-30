package com.limelight.binding.video;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.atomic.AtomicInteger;

import org.jcodec.codecs.h264.H264Utils;
import org.jcodec.codecs.h264.io.model.SeqParameterSet;
import org.jcodec.codecs.h264.io.model.VUIParameters;

import com.limelight.BuildConfig;
import com.limelight.LimeLog;
import com.limelight.utils.CodecRequestNote;
import com.limelight.R;
import com.limelight.nvstream.av.video.VideoDecoderRenderer;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.preferences.PreferenceConfiguration;

import android.annotation.TargetApi;
import android.app.Activity;
import android.content.Context;
import android.hardware.display.DisplayManager;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaCodec.BufferInfo;
import android.media.MediaCodec.CodecException;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.SystemClock;
import android.util.Range;
import android.view.Choreographer;
import android.view.Surface;
import android.view.SurfaceHolder;

public class MediaCodecDecoderRenderer extends VideoDecoderRenderer implements Choreographer.FrameCallback {

    private static final boolean USE_FRAME_RENDER_TIME = false;
    private static final boolean FRAME_RENDER_TIME_ONLY = USE_FRAME_RENDER_TIME && false;

    // Used on versions < 5.0
    private ByteBuffer[] legacyInputBuffers;

    private MediaCodecInfo avcDecoder;
    private MediaCodecInfo hevcDecoder;
    private MediaCodecInfo av1Decoder;

    private final ArrayList<byte[]> vpsBuffers = new ArrayList<>();
    private final ArrayList<byte[]> spsBuffers = new ArrayList<>();
    private final ArrayList<byte[]> ppsBuffers = new ArrayList<>();
    private boolean submittedCsd;
    // §REVIEW-1119：為什麼 volatile——控制串流寫、解碼執行緒在重設時讀，沒有同步的話參考可能看不到最新值。
    private volatile byte[] currentHdrMetadata;

    private int nextInputBufferIndex = -1;
    private ByteBuffer nextInputBuffer;

    private Context context;
    private Activity activity;
    private MediaCodec videoDecoder;
    private Thread rendererThread;
    private boolean needsSpsBitstreamFixup, isExynos4;
    private boolean adaptivePlayback, directSubmit, fusedIdrFrame;
    private boolean constrainedHighProfile;
    private boolean refFrameInvalidationAvc, refFrameInvalidationHevc, refFrameInvalidationAv1;
    private byte optimalSlicesPerFrame;
    private boolean refFrameInvalidationActive;
    private int initialWidth, initialHeight;
    private int videoFormat;
    private SurfaceHolder renderTarget;
    // Quest OpenXR 把解碼器接到 AImageReader。null 時走原本的 SurfaceHolder。
    private Surface directOutputSurface;
    // §EXT-DISPLAY：setOutputSurface 不能跟任何 MediaCodec 方法同時呼叫。
    // 解碼執行緒、輸出迴圈、Choreographer 平常各自用 videoDecoder，只有復原時才靠 codecRecoveryMonitor 會合。
    // 這裡只計「正在呼叫」的人數，鎖不包住會阻塞的 dequeue。
    // outputSurfaceSwapArmed 為 false 時熱路徑完全不進這把鎖：一般串流不會換輸出 Surface，沒有人需要這個計數。
    // 只有外接模式與直接輸出會設成 true，而且要在任何 setOutputSurface 與解碼執行緒之前。
    // 從 true 改回 false 只發生在 cleanup：stopVideoStream 已先 stop() 並 join 送幀執行緒，沒有人還卡在 begin 與 end 之間。
    private final Object outputSurfaceLock = new Object();
    private int decoderCallers;
    private boolean outputSurfaceSwap;
    private volatile boolean outputSurfaceSwapArmed;
    // setOutputSurface 只允許 Executing。create 之後、stop/reset 之後到下一次 start 之前都是 false。
    private boolean decoderExecuting;
    // 熱切換成功後，重設解碼器要沿用這張，不能回到已經拆掉的 holder。null 代表還沒熱切換過。
    private Surface swappedOutputSurface;
    private static final int OUTPUT_SURFACE_SWAP_TIMEOUT_MS = 500;
    // VipleStream §FLAT-FRUC-SRV：主機算向量、這台貼圖位移與混合的補幀後端。
    // §REVIEW-1223 R8 L4：主執行緒也會讀（setConnectionPoor），所以用 volatile
    private volatile FrucRenderer frucRenderer;
    // §REVIEW-1104：保存 FRUC backend 回傳的 input Surface 供解碼器重啟時沿用
    private Surface frucInputSurface;
    private boolean frucEnabled = false;
    // §FRUC-FULLFPS-ANDROID：補幀在 /launch 之後才建立失敗時改請主機送全幀。frucFullFps 是不補幀時該要的幀率
    // （Game 在送 /launch 前交進來；0＝這一場沒砍半）。失敗一次就整場不再試，解碼器重設也一樣，
    // 否則主機已經改送全幀又被補成兩倍。pending 等串流起來（control stream 已連上）才送。
    private int frucFullFps;
    private volatile boolean frucInitFailed;
    private volatile FrucRenderer.StopListener frucStopListener;
    private boolean frucConnectionLive;
    private int frucPendingFullFps;
    // 這一場補幀曾經建立成功過（之後解碼器重設才失敗的不記到 FrucFailureMemo）
    private boolean frucEverStarted;
    // §FRUC-SRV-3X：這一場補幀向主機要的倍率（2＝1/2、3＝主機協力三倍 1/3）；Game 在 /launch 前設定。
    private volatile int frucActiveRatio = 2;
    // §FRUC-PACE：這一場是不是由 Choreographer 回呼送出影像。start() 設定，之後兩條執行緒只讀。
    private volatile boolean choreographerPacing;
    private boolean pyroWaveActive = false;

    // VipleStream v17: pass connection quality to FRUC renderer
    public void setConnectionPoor(boolean poor) {
        // §REVIEW-1223 R8 L4：停止執行緒可能在判空與呼叫之間把欄位清成 null，先抄一份
        final FrucRenderer fruc = frucRenderer;
        if (fruc != null) {
            fruc.setConnectionPoor(poor);
        }
    }
    private volatile boolean stopping;
    private CrashListener crashListener;
    private boolean reportedCrash;
    private int consecutiveCrashCount;
    private String glRenderer;
    private boolean foreground = true;
    private PerfOverlayListener perfListener;
    // §STATS-TOGGLE：效能浮層文字要不要產生，串流中可用 Ctrl+Alt+Shift+S 切換（Game.togglePerfOverlay）。
    // 原本直接讀 prefs.enablePerfOverlay，開場關著的話串流中打開也只會看到空的浮層。送幀執行緒讀、UI 執行緒寫，所以用 volatile。
    private volatile boolean perfOverlayEnabled;

    private static final int CR_MAX_TRIES = 10;
    private static final int CR_RECOVERY_TYPE_NONE = 0;
    private static final int CR_RECOVERY_TYPE_FLUSH = 1;
    private static final int CR_RECOVERY_TYPE_RESTART = 2;
    private static final int CR_RECOVERY_TYPE_RESET = 3;
    private AtomicInteger codecRecoveryType = new AtomicInteger(CR_RECOVERY_TYPE_NONE);
    private final Object codecRecoveryMonitor = new Object();

    // Each thread that touches the MediaCodec object or any associated buffers must have a flag
    // here and must call doCodecRecoveryIfRequired() on a regular basis.
    private static final int CR_FLAG_INPUT_THREAD = 0x1;
    private static final int CR_FLAG_RENDER_THREAD = 0x2;
    private static final int CR_FLAG_CHOREOGRAPHER = 0x4;
    private static final int CR_FLAG_ALL = CR_FLAG_INPUT_THREAD | CR_FLAG_RENDER_THREAD | CR_FLAG_CHOREOGRAPHER;
    private int codecRecoveryThreadQuiescedFlags = 0;
    private int codecRecoveryAttempts = 0;

    // §DEC-STALL：解碼器收了畫面卻不再輸出、也不丟例外時自己重啟（見 DecoderStallPolicy）
    private final DecoderStallPolicy stallPolicy = new DecoderStallPolicy();
    private volatile long renderLoopMs;           // 輸出執行緒最近一次轉完一圈
    private volatile boolean stallRecovery;       // 進行中的復原是停擺引起的：不計入例外的重試上限
    private long renderThreadStuckLogMs;          // 只有送幀執行緒碰
    private volatile int testStallAfterSec;       // 測試用：開始幾秒後假裝停擺（正＝吃掉輸出，負＝不取輸出讓輸入塞滿），0＝關
    private volatile long testStallAtMs;

    private MediaFormat inputFormat;
    private MediaFormat outputFormat;
    private MediaFormat configuredFormat;

    private boolean needsBaselineSpsHack;
    private SeqParameterSet savedSps;

    // §PERF-R3（2026-11-26）：H.264 SPS 修補結果快取（只在送幀執行緒使用），見 submitDecodeUnit
    private byte[] lastRawSps;
    private byte[] lastPatchedSps;
    private boolean lastSpsRfiActive;
    private int lastSpsRefreshRate;

    private static boolean spsBytesEqual(byte[] cached, byte[] data, int length) {
        if (cached == null || cached.length != length) {
            return false;
        }
        for (int i = 0; i < length; i++) {
            if (cached[i] != data[i]) {
                return false;
            }
        }
        return true;
    }

    private RendererException initialException;
    private long initialExceptionTimestamp;
    private static final int EXCEPTION_REPORT_DELAY_MS = 3000;

    private VideoStats activeWindowVideoStats;
    private VideoStats lastWindowVideoStats;
    private VideoStats globalVideoStats;

    private long lastTimestampUs;
    private int lastFrameNumber;
    // §FRUC-FULLFPS-ANDROID：補幀失敗改要全幀時會在串流中被改寫，Choreographer 與渲染執行緒每張都讀
    private volatile int refreshRate;
    private PreferenceConfiguration prefs;

    private LinkedBlockingQueue<Integer> outputBufferQueue = new LinkedBlockingQueue<>();
    /** 平衡節奏把輸出緩衝排進佇列時，一併記下 queueInputBuffer 的 PTS，繪製端才能對上向量。 */
    private final ConcurrentHashMap<Integer, Long> outputBufferPtsUs = new ConcurrentHashMap<>();
    private static final int OUTPUT_BUFFER_QUEUE_LIMIT = 2;
    // 補幀時還沒輪到的解碼輸出 {index, ptsUs}，見 FramePacingPolicy.backlogLimit。只有輸出執行緒用；
    // 解碼器重置時（那時輸出執行緒停著等）跟 outputBufferQueue 一起清掉
    private final java.util.ArrayDeque<long[]> frucBacklog = new java.util.ArrayDeque<>();
    private final VsyncSpacer vsyncSpacer = new VsyncSpacer();  // 只有輸出執行緒用
    private int vsyncSpacerFrames;
    private long lastRenderedFrameTimeNanos;
    private HandlerThread choreographerHandlerThread;
    private volatile Handler choreographerHandler;
    // §CHOREO-IDLE：平衡節拍在佇列連續空一秒後停掉下一次 vsync 回呼，有新影像才叫回來。
    // 排程狀態由 choreographerWakeLock 保護，避免影像剛好進來時和停止排程互相漏掉對方。
    private final Object choreographerWakeLock = new Object();
    private boolean choreographerCallbackSubmitted;
    private final ChoreographerIdlePolicy choreographerIdle = new ChoreographerIdlePolicy();
    private final Runnable ensureChoreographerCallback = new Runnable() {
        @Override
        public void run() {
            if (stopping || !choreographerPacing) {
                return;
            }
            Choreographer.getInstance().postFrameCallback(MediaCodecDecoderRenderer.this);
        }
    };

    private int numSpsIn;
    private int numPpsIn;
    private int numVpsIn;
    private int numFramesIn;
    private int numFramesOut;

    // =========================================================================
    // VipleStream [VIPLE-2D-PERF] 週期性 2D 延遲統計
    // =========================================================================
    private static final int PERF_RING_CAPACITY = 2048;
    private static final int IN_FLIGHT_CAPACITY = 256;
    private static final int MAX_OUT_BUFFERS = 128;

    /**
     * 預先配置的固定容量環狀緩衝區，避免每個影格產生記憶體配置 (GC 壓力)。
     * 採雙緩衝機制 (ring 與 snapshot)，在 synchronized 區塊內僅進行指標置換，
     * 實際的排序與分位數計算於鎖外執行，確保不阻塞解碼與渲染執行緒。
     */
    private static class PerfStageTracker {
        long[] ring = new long[PERF_RING_CAPACITY];
        long[] snapshot = new long[PERF_RING_CAPACITY];
        int count = 0;
        int head = 0;

        void add(long val) {
            ring[head] = val;
            head = (head + 1) % ring.length;
            count++;
        }

        int snapshotAndReset() {
            int valid = Math.min(count, ring.length);
            long[] tmp = ring;
            ring = snapshot;
            snapshot = tmp;
            count = 0;
            head = 0;
            return valid;
        }
    }

    private final Object perfLock = new Object();
    private final PerfStageTracker stageHost = new PerfStageTracker();
    private final PerfStageTracker stageRtt = new PerfStageTracker();
    private final PerfStageTracker stageDecode = new PerfStageTracker();
    private final PerfStageTracker stageQueue = new PerfStageTracker();
    private final PerfStageTracker stageTotal = new PerfStageTracker();

    // 飛行中 (in-flight) 輸入影格記錄，以 PTS 作為關聯鍵
    private final long[] inFlightPts = new long[IN_FLIGHT_CAPACITY];
    private final long[] inFlightRecvNs = new long[IN_FLIGHT_CAPACITY];
    private final long[] inFlightSubmitNs = new long[IN_FLIGHT_CAPACITY];
    private final int[] inFlightFrame = new int[IN_FLIGHT_CAPACITY];
    private int inFlightHead = 0;

    // §QUEST-VR：VR 的 PTS 是 frameNumber，不能拿來當牆上時鐘。64 格從最新往回找；
    // 超過這個視窗就略過這一筆，避免用幀號算出錯誤的解碼耗時。
    private volatile boolean vrSession;
    private static final int VR_SUBMIT_RING = 64;
    // PTS＝frameNumber×這個步距（微秒）。直接用幀號會讓相鄰兩幀只差 1 µs，有的硬體解碼器拿 PTS 間隔估幀率，
    // 行為無法預期；8 ms 相當於 125 fps，落在正常範圍。native 端用同一個常數除回幀號
    // （viple_vr_bridge.h 的 VIPLE_VR_BRIDGE_PTS_STEP_US，兩邊必須相同）。
    public static final long VR_PTS_STEP_US = 8000;
    private final int[] vrSubmitFrame = new int[VR_SUBMIT_RING];
    private final long[] vrSubmitUs = new long[VR_SUBMIT_RING];
    private int vrSubmitHead;
    private int vrSubmitFilled;

    // 依 MediaCodec 輸出緩衝區索引 (outIndex) 記錄出列與接收時間
    private final long[] outBufferDequeueNs = new long[MAX_OUT_BUFFERS];
    private final long[] outBufferRecvNs = new long[MAX_OUT_BUFFERS];
    // §PERF-1212：輸出緩衝區對應的串流影格編號，摘要用來分辨重複幀（0＝查不到）
    private final int[] outBufferFrame = new int[MAX_OUT_BUFFERS];

    // §PERF-1212：2D 摘要的視窗統計（只看送出不重複影格的 fps、重複幀與 pacer 丟棄）
    private final PerfWindowStats perfWindow = new PerfWindowStats();
    private int perfNetDrops = 0;

    // §PERF-1113：統計摘要與效能浮層的排序／字串格式化不再佔用送幀執行緒（direct submit 時就是
    // 收包執行緒，做完才把這一幀送進解碼器）。第一次用到才建，prepareForStop／stop 收掉。
    private final Object perfReportLock = new Object();
    private HandlerThread perfReportThread;
    private Handler perfReportHandler;
    private final java.util.concurrent.atomic.AtomicBoolean perfSummaryBusy =
            new java.util.concurrent.atomic.AtomicBoolean(false);
    // §PERF-1113：RTT 估計值只在收到 ping 回應時才變，改成每秒取樣一次（原本每幀一次 JNI，還在 perfLock 內）
    private long lastRttSampleNs = 0;
    // §PERF-1113：送幀執行緒（common-c 用 pthread 開的，nice 0）第一次進來時提高優先權
    private boolean submitThreadPriorityRaised = false;

    private boolean postPerfReportWork(Runnable work) {
        synchronized (perfReportLock) {
            if (stopping) {
                return false;
            }
            if (perfReportThread == null) {
                // 比預設略低、但留在前景排程群組，浮層更新不會被背景群組拖住
                perfReportThread = new HandlerThread("Video - PerfReport",
                        Process.THREAD_PRIORITY_DEFAULT + Process.THREAD_PRIORITY_LESS_FAVORABLE);
                perfReportThread.start();
                perfReportHandler = new Handler(perfReportThread.getLooper());
            }
            return perfReportHandler.post(work);
        }
    }

    // 呼叫前 stopping 必須已經是 true，postPerfReportWork 才不會在這之後又把執行緒建回來
    private void quitPerfReportThread() {
        synchronized (perfReportLock) {
            if (perfReportThread != null) {
                perfReportThread.quitSafely();
                perfReportThread = null;
                perfReportHandler = null;
            }
        }
    }

    // 記錄輸入緩衝區排入 MediaCodec (submit) 事件
    private void onInputBufferQueued(long timestampUs, long recvNs, long submitNs, char hostLatency, int frameNumber) {
        synchronized (perfLock) {
            int slot = inFlightHead & (IN_FLIGHT_CAPACITY - 1);
            inFlightPts[slot] = timestampUs;
            inFlightRecvNs[slot] = recvNs;
            inFlightSubmitNs[slot] = submitNs;
            inFlightFrame[slot] = frameNumber;
            inFlightHead++;

            if (hostLatency != 0) {
                // host latency 單位為 0.1 ms，轉為奈秒 (100,000 ns)
                stageHost.add((long) hostLatency * 100_000L);
            }

            if (lastRttSampleNs == 0 || submitNs - lastRttSampleNs >= 1_000_000_000L) {
                lastRttSampleNs = submitNs;
                long rttInfo = MoonBridge.getEstimatedRttInfo();
                if (rttInfo != -1) {
                    int rttMs = (int) (rttInfo >> 32);
                    if (rttMs >= 0) {
                        stageRtt.add((long) rttMs * 1_000_000L);
                    }
                }
            }
        }
    }

    // §QUEST-VR
    @Override
    public void setVrSession(boolean vrSession) {
        this.vrSession = vrSession;
        synchronized (perfLock) {
            // 為什麼清掉：上一場留下的 frameNumber 會讓這一場配到舊的送入時刻。
            vrSubmitHead = 0;
            vrSubmitFilled = 0;
        }
    }

    // 回傳值只由 frameNumber 決定：輸出端要靠 PTS 找回 0x81，不能為了單調再加 1。
    private long noteVrSubmit(int frameNumber) {
        long submitUs = System.nanoTime() / 1000;
        synchronized (perfLock) {
            int slot = vrSubmitHead & (VR_SUBMIT_RING - 1);
            vrSubmitFrame[slot] = frameNumber;
            vrSubmitUs[slot] = submitUs;
            vrSubmitHead++;
            if (vrSubmitFilled < VR_SUBMIT_RING) {
                vrSubmitFilled++;
            }
        }
        return frameNumber * VR_PTS_STEP_US;
    }

    // 查不到回 Long.MIN_VALUE。nanoTime()/1000 到不了這個值，不會和真的送入時刻撞上。
    private long lookupVrSubmitUs(int frameNumber) {
        synchronized (perfLock) {
            int n = vrSubmitFilled;
            for (int i = 0; i < n; i++) {
                int slot = (vrSubmitHead - 1 - i) & (VR_SUBMIT_RING - 1);
                if (vrSubmitFrame[slot] == frameNumber) {
                    return vrSubmitUs[slot];
                }
            }
        }
        return Long.MIN_VALUE;
    }

    // 記錄輸出緩衝區從 MediaCodec 取出 (dequeue) 事件
    private void onOutputBufferDequeued(int outIndex, long presentationTimeUs, long dequeueTimeNs) {
        long matchedSubmitNs = 0;
        long matchedRecvNs = 0;
        int matchedFrame = 0;
        synchronized (perfLock) {
            for (int i = 0; i < IN_FLIGHT_CAPACITY; i++) {
                int slot = (inFlightHead - 1 - i) & (IN_FLIGHT_CAPACITY - 1);
                if (inFlightPts[slot] == presentationTimeUs) {
                    matchedSubmitNs = inFlightSubmitNs[slot];
                    matchedRecvNs = inFlightRecvNs[slot];
                    matchedFrame = inFlightFrame[slot];
                    inFlightPts[slot] = 0; // 配對成功，清空該槽位避免重複使用
                    break;
                }
            }
            if (matchedSubmitNs > 0) {
                long decodeNs = dequeueTimeNs - matchedSubmitNs;
                if (decodeNs >= 0 && decodeNs < 1_000_000_000L) { // 排除異常離群值 (>1s)
                    stageDecode.add(decodeNs);
                }
            }
            if (outIndex >= 0 && outIndex < outBufferDequeueNs.length) {
                outBufferDequeueNs[outIndex] = dequeueTimeNs;
                outBufferRecvNs[outIndex] = matchedRecvNs;
                outBufferFrame[outIndex] = matchedFrame;
            }
        }
    }

    // 記錄輸出緩衝區釋放 (releaseOutputBuffer) 事件
    private void onOutputBufferReleased(int outIndex, boolean rendered) {
        if (outIndex >= 0 && outIndex < outBufferDequeueNs.length) {
            long dequeueNs;
            long recvNs;
            int frameNumber;
            synchronized (perfLock) {
                dequeueNs = outBufferDequeueNs[outIndex];
                recvNs = outBufferRecvNs[outIndex];
                frameNumber = outBufferFrame[outIndex];
                outBufferDequeueNs[outIndex] = 0;
                outBufferRecvNs[outIndex] = 0;
                outBufferFrame[outIndex] = 0;
            }
            recordOutputBufferReleased(dequeueNs, recvNs, frameNumber, rendered);
        }
    }

    private void recordOutputBufferReleased(long dequeueNs, long recvNs, int frameNumber, boolean rendered) {
        long releaseTimeNs = System.nanoTime();
        long releaseTimeMs = SystemClock.uptimeMillis();
        synchronized (perfLock) {
            if (rendered) {
                // §PERF-1212：重複幀只計數、不算進 fps；fps 的分子是實際不重複的影格。
                perfWindow.onFramePresented(frameNumber, releaseTimeMs);
                if (dequeueNs > 0 && recvNs > 0) {
                    long queueNs = releaseTimeNs - dequeueNs;
                    long totalNs = releaseTimeNs - recvNs;
                    if (queueNs >= 0 && queueNs < 1_000_000_000L) {
                        stageQueue.add(queueNs);
                    }
                    if (totalNs >= 0 && totalNs < 2_000_000_000L) {
                        stageTotal.add(totalNs);
                    }
                }
            }
            else {
                // 節拍器或佇列上限丟掉的輸出緩衝區（沒有送去顯示）
                perfWindow.onPacerDrop();
            }
        }
    }

    // 每 10 秒輸出 [VIPLE-2D-PERF] 統計摘要至 logcat
    // §PERF-1113：這裡（送幀執行緒）只做快照，五次排序＋格式化＋log 丟到 perfReportThread。
    // §PERF-1212：視窗統計移到 PerfWindowStats；fps 用不重複影格除以實測視窗長度。
    // 回傳 false 表示上一份摘要還沒處理完、這次沒有快照；呼叫端不要推進視窗起點，下一幀再試
    // （樣本留在環狀緩衝裡併入下一份）。
    private boolean emit2DPerfSummary(long nowMs) {
        // 快照陣列在背景執行緒用完之前不能再被 snapshotAndReset 換回去當 ring
        if (!perfSummaryBusy.compareAndSet(false, true)) {
            return false;
        }

        final PerfWindowStats.Snapshot win;
        final int netDrop;
        final int hostN, rttN, decN, qN, totN;
        final long[] hostArr, rttArr, decArr, qArr, totArr;

        synchronized (perfLock) {
            win = perfWindow.snapshot(nowMs);

            netDrop = perfNetDrops;
            perfNetDrops = 0;

            hostN = stageHost.snapshotAndReset();
            rttN = stageRtt.snapshotAndReset();
            decN = stageDecode.snapshotAndReset();
            qN = stageQueue.snapshotAndReset();
            totN = stageTotal.snapshotAndReset();

            // snapshot 欄位下次會被換掉，陣列參考要在鎖內先抄下來
            hostArr = stageHost.snapshot;
            rttArr = stageRtt.snapshot;
            decArr = stageDecode.snapshot;
            qArr = stageQueue.snapshot;
            totArr = stageTotal.snapshot;
        }

        Runnable work = new Runnable() {
            @Override
            public void run() {
                try {
                    final double fps = win.fps();
                    final double renderedFps = win.renderedFps();

                    Arrays.sort(hostArr, 0, hostN);
                    double hostP50 = hostN > 0 ? hostArr[Math.min((int) (hostN * 0.50), hostN - 1)] / 1_000_000.0 : 0.0;
                    double hostP95 = hostN > 0 ? hostArr[Math.min((int) (hostN * 0.95), hostN - 1)] / 1_000_000.0 : 0.0;
                    double hostMax = hostN > 0 ? hostArr[hostN - 1] / 1_000_000.0 : 0.0;

                    Arrays.sort(rttArr, 0, rttN);
                    double rttP50 = rttN > 0 ? rttArr[Math.min((int) (rttN * 0.50), rttN - 1)] / 1_000_000.0 : 0.0;
                    double rttP95 = rttN > 0 ? rttArr[Math.min((int) (rttN * 0.95), rttN - 1)] / 1_000_000.0 : 0.0;

                    Arrays.sort(decArr, 0, decN);
                    double decP50 = decN > 0 ? decArr[Math.min((int) (decN * 0.50), decN - 1)] / 1_000_000.0 : 0.0;
                    double decP95 = decN > 0 ? decArr[Math.min((int) (decN * 0.95), decN - 1)] / 1_000_000.0 : 0.0;
                    double decMax = decN > 0 ? decArr[decN - 1] / 1_000_000.0 : 0.0;

                    Arrays.sort(qArr, 0, qN);
                    double qP50 = qN > 0 ? qArr[Math.min((int) (qN * 0.50), qN - 1)] / 1_000_000.0 : 0.0;
                    double qP95 = qN > 0 ? qArr[Math.min((int) (qN * 0.95), qN - 1)] / 1_000_000.0 : 0.0;
                    double qMax = qN > 0 ? qArr[qN - 1] / 1_000_000.0 : 0.0;

                    Arrays.sort(totArr, 0, totN);
                    double totP50 = totN > 0 ? totArr[Math.min((int) (totN * 0.50), totN - 1)] / 1_000_000.0 : 0.0;
                    double totP95 = totN > 0 ? totArr[Math.min((int) (totN * 0.95), totN - 1)] / 1_000_000.0 : 0.0;
                    double totMax = totN > 0 ? totArr[totN - 1] / 1_000_000.0 : 0.0;

                    String logLine = String.format(Locale.US,
                            "[VIPLE-2D-PERF] %.1fs: frames=%d fps=%.1f | rendered=%d (%.1f fps) dup=%d pacerDrop=%d | host=%.2f/%.2f/%.2f | rtt p50/p95=%.2f/%.2f | decode(submit->output) p50/p95/max=%.2f/%.2f/%.2f | queue(output->release) p50/p95/max=%.2f/%.2f/%.2f | total(recv->release)=%.2f/%.2f/%.2f | netDrop=%d",
                            win.elapsedMs / 1000.0,
                            win.uniqueFrames, fps,
                            win.renderedFrames, renderedFps,
                            win.duplicateFrames, win.pacerDrops,
                            hostP50, hostP95, hostMax,
                            rttP50, rttP95,
                            decP50, decP95, decMax,
                            qP50, qP95, qMax,
                            totP50, totP95, totMax,
                            netDrop);

                    LimeLog.info(logLine);
                } finally {
                    perfSummaryBusy.set(false);
                }
            }
        };

        if (!postPerfReportWork(work)) {
            // 正在停止：這一份丟掉
            perfSummaryBusy.set(false);
        }
        return true;
    }

    private MediaCodecInfo findAvcDecoder() {
        MediaCodecInfo decoder = MediaCodecHelper.findProbableSafeDecoder("video/avc", MediaCodecInfo.CodecProfileLevel.AVCProfileHigh);
        if (decoder == null) {
            decoder = MediaCodecHelper.findFirstDecoder("video/avc");
        }
        return decoder;
    }

    @TargetApi(Build.VERSION_CODES.LOLLIPOP)
    private boolean decoderCanMeetPerformancePoint(MediaCodecInfo.VideoCapabilities caps, PreferenceConfiguration prefs) {
        return DecoderCapabilityGate.meetsPerformancePoint(
                () -> querySupportedPerformancePoint(caps, prefs),
                () -> queryAchievableFrameRates(caps, prefs),
                () -> {
                    try {
                        return caps.areSizeAndRateSupported(prefs.width, prefs.height, prefs.fps)
                                ? DecoderCapabilityGate.Answer.MET : DecoderCapabilityGate.Answer.NOT_MET;
                    } catch (RuntimeException e) {
                        LimeLog.warning("Failed to check decoder size and frame rate: " + e.getMessage());
                        throw e;
                    }
                });
    }

    @TargetApi(Build.VERSION_CODES.Q)
    private DecoderCapabilityGate.Answer querySupportedPerformancePoint(MediaCodecInfo.VideoCapabilities caps, PreferenceConfiguration prefs) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            return DecoderCapabilityGate.Answer.NO_DATA;
        }
        try {
            MediaCodecInfo.VideoCapabilities.PerformancePoint targetPerfPoint = new MediaCodecInfo.VideoCapabilities.PerformancePoint(prefs.width, prefs.height, prefs.fps);
            List<MediaCodecInfo.VideoCapabilities.PerformancePoint> perfPoints = caps.getSupportedPerformancePoints();
            if (perfPoints != null) {
                for (MediaCodecInfo.VideoCapabilities.PerformancePoint perfPoint : perfPoints) {
                    // If we find a performance point that covers our target, we're good to go
                    if (perfPoint.covers(targetPerfPoint)) {
                        return DecoderCapabilityGate.Answer.MET;
                    }
                }

                // We had performance point data but none met the specified streaming settings
                return DecoderCapabilityGate.Answer.NOT_MET;
            }
            return DecoderCapabilityGate.Answer.NO_DATA;
        } catch (RuntimeException e) {
            // Vendor decoders can throw runtime exceptions from performance point queries; fall through to the M path.
            LimeLog.warning("Failed to check decoder performance point: " + e.getMessage());
            throw e;
        }
    }

    @TargetApi(Build.VERSION_CODES.M)
    private DecoderCapabilityGate.Answer queryAchievableFrameRates(MediaCodecInfo.VideoCapabilities caps, PreferenceConfiguration prefs) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return DecoderCapabilityGate.Answer.NO_DATA;
        }
        try {
            // We'll ask the decoder what it can do for us at this resolution and see if our
            // requested frame rate falls below or inside the range of achievable frame rates.
            Range<Double> fpsRange = caps.getAchievableFrameRatesFor(prefs.width, prefs.height);
            if (fpsRange == null) {
                return DecoderCapabilityGate.Answer.NO_DATA;
            }
            return prefs.fps <= fpsRange.getUpper()
                    ? DecoderCapabilityGate.Answer.MET : DecoderCapabilityGate.Answer.NOT_MET;
        } catch (IllegalArgumentException e) {
            // Video size not supported at any frame rate
            return DecoderCapabilityGate.Answer.NOT_MET;
        } catch (RuntimeException e) {
            LimeLog.warning("Failed to check decoder achievable frame rates: " + e.getMessage());
            throw e;
        }
    }

    private boolean queryDecoderMeetsPerformancePoint(MediaCodecInfo decoderInfo, String mimeType, PreferenceConfiguration prefs) {
        try {
            return decoderCanMeetPerformancePoint(decoderInfo.getCapabilitiesForType(mimeType).getVideoCapabilities(), prefs);
        } catch (RuntimeException e) {
            LimeLog.warning("Failed to query capabilities of " + decoderInfo.getName() + " for " + mimeType + ": " + e.getMessage());
            throw e;
        }
    }

    private boolean decoderCanMeetPerformancePointWithHevcAndNotAvc(MediaCodecInfo hevcDecoderInfo, MediaCodecInfo avcDecoderInfo, PreferenceConfiguration prefs) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
            return DecoderCapabilityGate.candidateFallsBack(
                    () -> queryDecoderMeetsPerformancePoint(hevcDecoderInfo, "video/hevc", prefs),
                    () -> queryDecoderMeetsPerformancePoint(avcDecoderInfo, "video/avc", prefs));
        }
        else {
            // No performance data
            return false;
        }
    }

    private boolean decoderCanMeetPerformancePointWithAv1AndNotHevc(MediaCodecInfo av1DecoderInfo, MediaCodecInfo hevcDecoderInfo, PreferenceConfiguration prefs) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
            return DecoderCapabilityGate.candidateFallsBack(
                    () -> queryDecoderMeetsPerformancePoint(av1DecoderInfo, "video/av01", prefs),
                    () -> queryDecoderMeetsPerformancePoint(hevcDecoderInfo, "video/hevc", prefs));
        }
        else {
            // No performance data
            return false;
        }
    }

    private boolean decoderCanMeetPerformancePointWithAv1AndNotAvc(MediaCodecInfo av1DecoderInfo, MediaCodecInfo avcDecoderInfo, PreferenceConfiguration prefs) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
            // §REVIEW-1111（第二輪）：裝置沒有 H.264 解碼器時 avcDecoderInfo 是 null——當成「H.264 達不到」
            return DecoderCapabilityGate.candidateFallsBack(
                    () -> queryDecoderMeetsPerformancePoint(av1DecoderInfo, "video/av01", prefs),
                    avcDecoderInfo == null ? null
                            : () -> queryDecoderMeetsPerformancePoint(avcDecoderInfo, "video/avc", prefs));
        }
        else {
            // No performance data
            return false;
        }
    }

    private MediaCodecInfo findHevcDecoder(PreferenceConfiguration prefs, boolean meteredNetwork, boolean requestedHdr) {
        // Don't return anything if H.264 is forced
        if (prefs.videoFormat == PreferenceConfiguration.FormatOption.FORCE_H264) {
            return null;
        }

        // We don't try the first HEVC decoder. We'd rather fall back to hardware accelerated AVC instead
        //
        // We need HEVC Main profile, so we could pass that constant to findProbableSafeDecoder, however
        // some decoders (at least Qualcomm's Snapdragon 805) don't properly report support
        // for even required levels of HEVC.
        MediaCodecInfo hevcDecoderInfo = MediaCodecHelper.findProbableSafeDecoder("video/hevc", -1);
        if (hevcDecoderInfo != null) {
            if (!MediaCodecHelper.decoderIsWhitelistedForHevc(hevcDecoderInfo)) {
                LimeLog.info("Found HEVC decoder, but it's not whitelisted - "+hevcDecoderInfo.getName());

                // Force HEVC enabled if the user asked for it
                if (prefs.videoFormat == PreferenceConfiguration.FormatOption.FORCE_HEVC) {
                    LimeLog.info("Forcing HEVC enabled despite non-whitelisted decoder");
                }
                // HDR implies HEVC forced on, since HEVCMain10HDR10 is required for HDR.
                else if (requestedHdr) {
                    LimeLog.info("Forcing HEVC enabled for HDR streaming");
                }
                // > 4K streaming also requires HEVC, so force it on there too.
                else if (prefs.width > 4096 || prefs.height > 4096) {
                    LimeLog.info("Forcing HEVC enabled for over 4K streaming");
                }
                // Use HEVC if the H.264 decoder is unable to meet the performance point
                else if (avcDecoder != null && decoderCanMeetPerformancePointWithHevcAndNotAvc(hevcDecoderInfo, avcDecoder, prefs)) {
                    LimeLog.info("Using non-whitelisted HEVC decoder to meet performance point");
                }
                else {
                    return null;
                }
            }
        }

        return hevcDecoderInfo;
    }

    private MediaCodecInfo findAv1Decoder(PreferenceConfiguration prefs) {
        // For now, don't use AV1 unless explicitly requested
        if (prefs.videoFormat != PreferenceConfiguration.FormatOption.FORCE_AV1) {
            return null;
        }

        MediaCodecInfo decoderInfo = MediaCodecHelper.findProbableSafeDecoder("video/av01", -1);
        if (decoderInfo != null) {
            if (!MediaCodecHelper.isDecoderWhitelistedForAv1(decoderInfo)) {
                LimeLog.info("Found AV1 decoder, but it's not whitelisted - "+decoderInfo.getName());

                // Force HEVC enabled if the user asked for it
                if (prefs.videoFormat == PreferenceConfiguration.FormatOption.FORCE_AV1) {
                    LimeLog.info("Forcing AV1 enabled despite non-whitelisted decoder");
                }
                // Use AV1 if the HEVC decoder is unable to meet the performance point
                else if (hevcDecoder != null && decoderCanMeetPerformancePointWithAv1AndNotHevc(decoderInfo, hevcDecoder, prefs)) {
                    LimeLog.info("Using non-whitelisted AV1 decoder to meet performance point");
                }
                // Use AV1 if the H.264 decoder is unable to meet the performance point and we have no HEVC decoder
                else if (hevcDecoder == null && decoderCanMeetPerformancePointWithAv1AndNotAvc(decoderInfo, avcDecoder, prefs)) {
                    LimeLog.info("Using non-whitelisted AV1 decoder to meet performance point");
                }
                else {
                    return null;
                }
            }
        }

        return decoderInfo;
    }

    public void setRenderTarget(SurfaceHolder renderTarget) {
        this.renderTarget = renderTarget;
    }

    // 解碼器直接輸出到這張 Surface，不再讀 SurfaceHolder，也不包補幀。
    // 為什麼不包補幀：補幀會把解碼器改接到自己的輸入 Surface，呼叫端就拿不到 AHardwareBuffer。
    public void setDirectOutputSurface(Surface surface) {
        this.directOutputSurface = surface;
        if (surface != null) {
            // 直接輸出仍可能在解碼執行緒以外碰到輸出 Surface。要在那些執行緒開始前就開始計數。
            armOutputSurfaceSwap();
        }
    }

    // 外接模式也呼叫這支。必須在任何 setOutputSurface，以及解碼執行緒開始之前。
    public void armOutputSurfaceSwap() {
        outputSurfaceSwapArmed = true;
    }

    /**
     * §EXT-DISPLAY：串流中把解碼器輸出改到另一張 Surface。
     * holder 不是 null 時一併換掉 renderTarget，之後重設與 setFrameRate 的尺寸才不會還指著舊畫面。
     * 寬限期的暫存 Surface 沒有 holder，傳 null，renderTarget 維持原樣。
     * 必須在解碼執行緒以外呼叫。失敗回 false，呼叫端結束串流。
     */
    public boolean setOutputSurface(Surface surface, SurfaceHolder holder) {
        if (surface == null || !surface.isValid()) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface rejected an invalid surface");
            return false;
        }
        if (!outputSurfaceSwapArmed) {
            // 熱路徑沒在計數。這時換 Surface 會跟正在進行的 MediaCodec 呼叫重疊。
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface refused because output surface swap is not armed");
            return false;
        }
        // 解碼器實際畫到補幀的輸入 Surface，再由補幀畫到顯示 Surface。這階段不改那條鏈。
        if (frucRenderer != null || frucInputSurface != null) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface unsupported while FRUC owns the decoder output");
            return false;
        }
        // PyroWave 不走 MediaCodec 的輸出 Surface。directOutputSurface 重設時仍優先於 holder，換過去也會被改回來。
        if (pyroWaveActive || directOutputSurface != null) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface unsupported; decoder is not writing to the display holder");
            return false;
        }
        if (Thread.currentThread() == rendererThread) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface called on the renderer thread");
            return false;
        }
        synchronized (outputSurfaceLock) {
            if (stopping) {
                LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface aborted because the decoder is stopping");
                return false;
            }
            // 連線執行緒可能還沒 start，或正在 stop/reset。setOutputSurface 在那時候會丟 IllegalStateException。
            // 先把目標記下來，下次 configure 會在同一個鎖裡讀走。呼叫端仍握著 hold surface，切回或結束時才放。
            // 開了補幀就不能記：configure 看到這張就會跳過補幀初始化，這次串流的補幀就消失了。
            if (videoDecoder == null || !decoderExecuting) {
                if (!storeOutputSurfaceForConfigure(surface, holder)) {
                    return false;
                }
                LimeLog.info("[VIPLE-EXTDISP] decoder not executing; output surface stored for configure");
                return true;
            }
            outputSurfaceSwap = true;
            long deadline = SystemClock.uptimeMillis() + OUTPUT_SURFACE_SWAP_TIMEOUT_MS;
            try {
                while (decoderCallers > 0 && !stopping) {
                    long remain = deadline - SystemClock.uptimeMillis();
                    if (remain <= 0) {
                        LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface timed out waiting for decoder threads");
                        return false;
                    }
                    try {
                        outputSurfaceLock.wait(remain);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface interrupted");
                        return false;
                    }
                }
                if (stopping || videoDecoder == null) {
                    LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface aborted because the decoder is stopping");
                    return false;
                }
                if (!decoderExecuting) {
                    if (!storeOutputSurfaceForConfigure(surface, holder)) {
                        return false;
                    }
                    LimeLog.info("[VIPLE-EXTDISP] decoder left executing while waiting; output surface stored for configure");
                    return true;
                }
                videoDecoder.setOutputSurface(surface);
                swappedOutputSurface = surface;
                if (holder != null) {
                    renderTarget = holder;
                }
                LimeLog.info("[VIPLE-EXTDISP] decoder output surface switched");
                return true;
            } catch (RuntimeException e) {
                LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface failed: " + e);
                return false;
            } finally {
                outputSurfaceSwap = false;
                outputSurfaceLock.notifyAll();
            }
        }
    }

    private void beginDecoderExclusive() {
        if (!outputSurfaceSwapArmed) {
            return;
        }
        synchronized (outputSurfaceLock) {
            while (outputSurfaceSwap && !stopping) {
                try {
                    outputSurfaceLock.wait(50);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            decoderCallers++;
        }
    }

    private void endDecoderExclusive() {
        if (!outputSurfaceSwapArmed) {
            return;
        }
        synchronized (outputSurfaceLock) {
            decoderCallers--;
            // 沒有人在換 Surface，或還有別的呼叫在用解碼器時，沒有等待者。
            if (outputSurfaceSwap && decoderCallers == 0) {
                outputSurfaceLock.notifyAll();
            }
        }
    }

    private boolean storeOutputSurfaceForConfigure(Surface surface, SurfaceHolder holder) {
        if (prefs.enableFruc && !frucInitFailed && frucRenderer == null && frucInputSurface == null) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface unsupported before the decoder is executing while FRUC is enabled");
            return false;
        }
        if (frucRenderer != null || frucInputSurface != null) {
            LimeLog.warning("[VIPLE-EXTDISP] setOutputSurface unsupported while FRUC owns the decoder output");
            return false;
        }
        swappedOutputSurface = surface;
        if (holder != null) {
            renderTarget = holder;
        }
        return true;
    }

    private int dequeueOutputBufferSync(BufferInfo info, long timeoutUs) {
        beginDecoderExclusive();
        try {
            return videoDecoder.dequeueOutputBuffer(info, timeoutUs);
        } finally {
            endDecoderExclusive();
        }
    }

    private void releaseOutputBufferSync(int index, boolean render) {
        beginDecoderExclusive();
        try {
            videoDecoder.releaseOutputBuffer(index, render);
        } finally {
            endDecoderExclusive();
        }
    }

    private void releaseOutputBufferSync(int index, long renderTimestampNs) {
        beginDecoderExclusive();
        try {
            videoDecoder.releaseOutputBuffer(index, renderTimestampNs);
        } finally {
            endDecoderExclusive();
        }
    }

    private MediaFormat getOutputFormatSync() {
        beginDecoderExclusive();
        try {
            return videoDecoder.getOutputFormat();
        } finally {
            endDecoderExclusive();
        }
    }

    private int dequeueInputBufferSync(long timeoutUs) {
        beginDecoderExclusive();
        try {
            return videoDecoder.dequeueInputBuffer(timeoutUs);
        } finally {
            endDecoderExclusive();
        }
    }

    private ByteBuffer getInputBufferSync(int index) {
        beginDecoderExclusive();
        try {
            return videoDecoder.getInputBuffer(index);
        } finally {
            endDecoderExclusive();
        }
    }

    private void queueInputBufferSync(int index, int offset, int size, long presentationTimeUs, int flags) {
        beginDecoderExclusive();
        try {
            videoDecoder.queueInputBuffer(index, offset, size, presentationTimeUs, flags);
        } finally {
            endDecoderExclusive();
        }
    }

    // §STATS-TOGGLE：串流中開關效能浮層（Game.togglePerfOverlay 呼叫）
    public void setPerfOverlayEnabled(boolean enabled) {
        perfOverlayEnabled = enabled;
    }

    public MediaCodecDecoderRenderer(Activity activity, PreferenceConfiguration prefs,
                                     CrashListener crashListener, int consecutiveCrashCount,
                                     boolean meteredData, boolean requestedHdr,
                                     String glRenderer, PerfOverlayListener perfListener) {
        //dumpDecoders();

        this.context = activity;
        this.activity = activity;
        this.prefs = prefs;
        this.crashListener = crashListener;
        this.consecutiveCrashCount = consecutiveCrashCount;
        this.glRenderer = glRenderer;
        this.perfListener = perfListener;
        this.perfOverlayEnabled = prefs.enablePerfOverlay;  // §STATS-TOGGLE

        this.activeWindowVideoStats = new VideoStats();
        this.lastWindowVideoStats = new VideoStats();
        this.globalVideoStats = new VideoStats();

        avcDecoder = findAvcDecoder();
        if (avcDecoder != null) {
            LimeLog.info("Selected AVC decoder: "+avcDecoder.getName());
        }
        else {
            LimeLog.warning("No AVC decoder found");
        }

        hevcDecoder = findHevcDecoder(prefs, meteredData, requestedHdr);
        if (hevcDecoder != null) {
            LimeLog.info("Selected HEVC decoder: "+hevcDecoder.getName());
        }
        else {
            LimeLog.info("No HEVC decoder found");
        }

        av1Decoder = findAv1Decoder(prefs);
        if (av1Decoder != null) {
            LimeLog.info("Selected AV1 decoder: "+av1Decoder.getName());
        }
        else {
            LimeLog.info("No AV1 decoder found");
        }

        // Set attributes that are queried in getCapabilities(). This must be done here
        // because getCapabilities() may be called before setup() in current versions of the common
        // library. The limitation of this is that we don't know whether we're using HEVC or AVC.
        int avcOptimalSlicesPerFrame = 0;
        int hevcOptimalSlicesPerFrame = 0;
        if (avcDecoder != null) {
            directSubmit = MediaCodecHelper.decoderCanDirectSubmit(avcDecoder.getName());
            refFrameInvalidationAvc = MediaCodecHelper.decoderSupportsRefFrameInvalidationAvc(avcDecoder.getName(), prefs.height);
            avcOptimalSlicesPerFrame = MediaCodecHelper.getDecoderOptimalSlicesPerFrame(avcDecoder.getName());

            if (directSubmit) {
                LimeLog.info("Decoder "+avcDecoder.getName()+" will use direct submit");
            }
            if (refFrameInvalidationAvc) {
                LimeLog.info("Decoder "+avcDecoder.getName()+" will use reference frame invalidation for AVC");
            }
            LimeLog.info("Decoder "+avcDecoder.getName()+" wants "+avcOptimalSlicesPerFrame+" slices per frame");
        }

        if (hevcDecoder != null) {
            refFrameInvalidationHevc = MediaCodecHelper.decoderSupportsRefFrameInvalidationHevc(hevcDecoder);
            hevcOptimalSlicesPerFrame = MediaCodecHelper.getDecoderOptimalSlicesPerFrame(hevcDecoder.getName());

            if (refFrameInvalidationHevc) {
                LimeLog.info("Decoder "+hevcDecoder.getName()+" will use reference frame invalidation for HEVC");
            }

            LimeLog.info("Decoder "+hevcDecoder.getName()+" wants "+hevcOptimalSlicesPerFrame+" slices per frame");
        }

        if (av1Decoder != null) {
            refFrameInvalidationAv1 = MediaCodecHelper.decoderSupportsRefFrameInvalidationAv1(av1Decoder);

            if (refFrameInvalidationAv1) {
                LimeLog.info("Decoder "+av1Decoder.getName()+" will use reference frame invalidation for AV1");
            }
        }

        // Use the larger of the two slices per frame preferences
        optimalSlicesPerFrame = (byte)Math.max(avcOptimalSlicesPerFrame, hevcOptimalSlicesPerFrame);
        LimeLog.info("Requesting "+optimalSlicesPerFrame+" slices per frame");

        if (consecutiveCrashCount % 2 == 1) {
            refFrameInvalidationAvc = refFrameInvalidationHevc = false;
            LimeLog.warning("Disabling RFI due to previous crash");
        }
    }

    public boolean isHevcSupported() {
        return hevcDecoder != null;
    }

    public boolean isAvcSupported() {
        return avcDecoder != null;
    }

    // 為什麼自己查 profile：部分舊解碼器的 getCapabilitiesForType 會丟 IllegalArgumentException，
    // 探測必須回 false，讓呼叫端乾淨退回 H.264，不能讓 onCreate 或設定頁跟著崩潰。
    private static boolean decoderSupportsProfile(MediaCodecInfo decoder, String mimeType, int profile) {
        try {
            for (MediaCodecInfo.CodecProfileLevel profileLevel : decoder.getCapabilitiesForType(mimeType).profileLevels) {
                if (profileLevel.profile == profile) {
                    return true;
                }
            }
        } catch (RuntimeException e) {
            LimeLog.warning("Failed to query capabilities of " + decoder.getName() + " for " + mimeType + ": " + e.getMessage());
        }
        return false;
    }

    public boolean isHevcMain10Hdr10Supported() {
        if (hevcDecoder == null) {
            return false;
        }

        if (decoderSupportsProfile(hevcDecoder, "video/hevc", MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10HDR10)) {
            LimeLog.info("HEVC decoder "+hevcDecoder.getName()+" supports HEVC Main10 HDR10");
            return true;
        }

        return false;
    }

    public boolean isAv1Supported() {
        return av1Decoder != null;
    }

    public boolean isAv1Main10Supported() {
        if (av1Decoder == null) {
            return false;
        }

        if (decoderSupportsProfile(av1Decoder, "video/av01", MediaCodecInfo.CodecProfileLevel.AV1ProfileMain10HDR10)) {
            LimeLog.info("AV1 decoder "+av1Decoder.getName()+" supports AV1 Main 10 HDR10");
            return true;
        }

        return false;
    }

    public boolean isHevcRext8_444Supported() {
        if (hevcDecoder == null) {
            return false;
        }
        // HEVCProfileMain444_8 = 2048 (constant defined in API 31+, hardcoded for older API compat)
        if (decoderSupportsProfile(hevcDecoder, "video/hevc", 2048)) {
            LimeLog.info("HEVC decoder "+hevcDecoder.getName()+" supports HEVC Main 4:4:4 8-bit");
            return true;
        }
        return false;
    }

    public boolean isHevcRext10_444Supported() {
        if (hevcDecoder == null) {
            return false;
        }
        // HEVCProfileMain444_10 = 4096 (constant defined in API 31+, hardcoded for older API compat)
        if (decoderSupportsProfile(hevcDecoder, "video/hevc", 4096)) {
            LimeLog.info("HEVC decoder "+hevcDecoder.getName()+" supports HEVC Main 4:4:4 10-bit");
            return true;
        }
        return false;
    }

    public boolean isAv1High8_444Supported() {
        // Android CodecProfileLevel has no explicit AV1 High 4:4:4 profile constant
        // through API 35; return false until Android API surfaces it.
        return false;
    }

    public boolean isAv1High10_444Supported() {
        // Android CodecProfileLevel has no explicit AV1 High 4:4:4 10-bit profile
        // constant through API 35; return false until Android API surfaces it.
        return false;
    }

    public int getPreferredColorSpace() {
        // Default to Rec 709 which is probably better supported on modern devices.
        //
        // We are sticking to Rec 601 on older devices unless the device has an HEVC decoder
        // to avoid possible regressions (and they are < 5% of installed devices). If we have
        // an HEVC decoder, we will use Rec 709 (even for H.264) since we can't choose a
        // colorspace by codec (and it's probably safe to say a SoC with HEVC decoding is
        // plenty modern enough to handle H.264 VUI colorspace info).
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O || hevcDecoder != null || av1Decoder != null) {
            return MoonBridge.COLORSPACE_REC_709;
        }
        else {
            return MoonBridge.COLORSPACE_REC_601;
        }
    }

    public int getPreferredColorRange() {
        if (prefs.fullRange) {
            return MoonBridge.COLOR_RANGE_FULL;
        }
        else {
            return MoonBridge.COLOR_RANGE_LIMITED;
        }
    }

    public void notifyVideoForeground() {
        foreground = true;
    }

    public void notifyVideoBackground() {
        foreground = false;
    }

    public int getActiveVideoFormat() {
        return this.videoFormat;
    }

    private MediaFormat createBaseMediaFormat(String mimeType) {
        MediaFormat videoFormat = MediaFormat.createVideoFormat(mimeType, initialWidth, initialHeight);

        // Avoid setting KEY_FRAME_RATE on Lollipop and earlier to reduce compatibility risk
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            videoFormat.setInteger(MediaFormat.KEY_FRAME_RATE, refreshRate);
        }

        // Populate keys for adaptive playback
        if (adaptivePlayback) {
            videoFormat.setInteger(MediaFormat.KEY_MAX_WIDTH, initialWidth);
            videoFormat.setInteger(MediaFormat.KEY_MAX_HEIGHT, initialHeight);
        }

        // Android 7.0 adds color options to the MediaFormat
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            videoFormat.setInteger(MediaFormat.KEY_COLOR_RANGE,
                    getPreferredColorRange() == MoonBridge.COLOR_RANGE_FULL ?
                    MediaFormat.COLOR_RANGE_FULL : MediaFormat.COLOR_RANGE_LIMITED);

            // If the stream is HDR-capable, the decoder will detect transitions in color standards
            // rather than us hardcoding them into the MediaFormat.
            if ((getActiveVideoFormat() & MoonBridge.VIDEO_FORMAT_MASK_10BIT) == 0) {
                // Set color format keys when not in HDR mode, since we know they won't change
                videoFormat.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
                switch (getPreferredColorSpace()) {
                    case MoonBridge.COLORSPACE_REC_601:
                        videoFormat.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT601_NTSC);
                        break;
                    case MoonBridge.COLORSPACE_REC_709:
                        videoFormat.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709);
                        break;
                    case MoonBridge.COLORSPACE_REC_2020:
                        videoFormat.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT2020);
                        break;
                }
            }
        }

        return videoFormat;
    }

    private void configureAndStartDecoder(MediaFormat format) {
        // Set HDR metadata if present
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            // §REVIEW-1119：為什麼先抄出來——setHdrMode 可能在判空之後把欄位清成 null。
            // 再讀一次的話 ByteBuffer.wrap 會丟出沒人接的 NullPointerException，復原流程就跳過 notifyAll()。
            byte[] hdrMetadataBytes = currentHdrMetadata;
            if (hdrMetadataBytes != null) {
                ByteBuffer hdrStaticInfo = ByteBuffer.allocate(25).order(ByteOrder.LITTLE_ENDIAN);
                ByteBuffer hdrMetadata = ByteBuffer.wrap(hdrMetadataBytes).order(ByteOrder.LITTLE_ENDIAN);

                // Create a HDMI Dynamic Range and Mastering InfoFrame as defined by CTA-861.3
                hdrStaticInfo.put((byte) 0); // Metadata type
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // RX
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // RY
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // GX
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // GY
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // BX
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // BY
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // White X
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // White Y
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // Max mastering luminance
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // Min mastering luminance
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // Max content luminance
                hdrStaticInfo.putShort(hdrMetadata.getShort()); // Max frame average luminance

                hdrStaticInfo.rewind();
                format.setByteBuffer(MediaFormat.KEY_HDR_STATIC_INFO, hdrStaticInfo);
            }
            else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                format.removeKey(MediaFormat.KEY_HDR_STATIC_INFO);
            }
        }

        LimeLog.info("Configuring with format: "+format);

        // VipleStream §FLAT-FRUC-SRV：補幀走 GLES 的 FrucRenderer（主機提供向量）。
        // directOutputSurface 為 null 時，下面這行與補幀條件和改之前相同（Game 沒設這張 Surface）。
        Surface decoderOutputSurface = directOutputSurface != null
                ? directOutputSurface
                : renderTarget.getSurface();
        // §EXT-DISPLAY：已經熱切換過才會進這裡。沒切過時 swappedOutputSurface 是 null，補幀條件與改之前相同。
        // 重設時若又去建補幀，會抓到寬限期裡已經拆掉的 holder。
        // §FRUC-FULLFPS-ANDROID：這一場補幀已經失敗過就不再試（見 frucInitFailed）
        if (directOutputSurface == null && swappedOutputSurface == null && context != null && prefs.enableFruc
                && !frucInitFailed) {
            // §REVIEW-1104：MediaFormat.getInteger(String, int) 為 API 29+，改用相容 API 16 的 getInteger(String) 避免 NoSuchMethodError
            int w = format.containsKey(MediaFormat.KEY_WIDTH) ? format.getInteger(MediaFormat.KEY_WIDTH) : 1920;
            int h = format.containsKey(MediaFormat.KEY_HEIGHT) ? format.getInteger(MediaFormat.KEY_HEIGHT) : 1080;

            if (frucRenderer != null && frucInputSurface != null && frucRenderer.isInitialized()) {
                // §REVIEW-1104：解碼器重啟時沿用既有 FRUC backend 與 input Surface，避免打到已被佔用的顯示 Surface
                decoderOutputSurface = frucInputSurface;
            }
            else if (frucRenderer != null || frucInputSurface != null) {
                    // §REVIEW-1215 R038：統一走 releaseFrucBackend()，一次清掉 renderer、input Surface 與啟用旗標。
                    releaseFrucBackend();
                }

            if (frucRenderer == null) {
                try {
                    FrucRenderer gles = new FrucRenderer(context);
                    // §FRUC-RATE：refreshRate 是主機目前的幀率（setup 先設好才會走到這裡；三倍場次中途可能已改成 1/2）
                    gles.setSourceFrameRate(refreshRate);
                    // §FRUC-SRV-3X：主機協力三倍時輸出是主機幀率的 3 倍；畫面目標幀率就是 frucFullFps
                    int outputFps;
                    synchronized (frucFallbackLock) {
                        outputFps = frucFullFps;
                    }
                    if (outputFps <= 0) {
                        outputFps = refreshRate * frucActiveRatio;
                    }
                    gles.configureSrvTriple(frucActiveRatio == 3, outputFps);
                    gles.setStopListener(this::notifyFrucStopped);
                    // §FRUC-3X-HOSTFPS：主機幀率改了，「到期才放行」的節拍與螢幕更新率監看要一起換
                    gles.setHostFpsListener((hostFps, ratio) -> {
                        refreshRate = hostFps;
                        final DisplayRateWatch watch = displayRateWatch;
                        if (watch != null) {
                            watch.onRatioChanged(ratio, hostFps);
                        }
                    });
                    Surface frucInput = gles.initialize(renderTarget.getSurface(), w, h);
                    if (frucInput != null) {
                        frucRenderer = gles;
                        frucInputSurface = frucInput;
                        decoderOutputSurface = frucInput;
                        frucEnabled = true;
                        frucEverStarted = true;
                        LimeLog.info("FRUC enabled (host-assisted, GLES)");
                    }
                    else {
                        LimeLog.info("FRUC init failed, using direct rendering");
                    }
                } catch (Exception e) {
                    LimeLog.warning("FRUC not available: " + e.getMessage());
                    frucInputSurface = null;
                    this.frucRenderer = null;
                }
            }

            if (frucRenderer == null) {
                onFrucInitFailed(FrucSession.Reason.InitFailed, true, "backend init failed");
            }
        }
        else if (directOutputSurface != null && prefs.enableFruc && !frucInitFailed && frucRenderer == null) {
            // §FRUC-FULLFPS-ANDROID：解碼器直接輸出到別的 Surface（眼鏡 timewarp、QXR 測試）時不會建補幀，
            // Game 卻已經砍半，一樣改要全幀。這不是裝置的問題，不記到 FrucFailureMemo。
            onFrucInitFailed(FrucSession.Reason.RendererCannot, false, "decoder output goes to a direct surface");
        }

        // §EXT-DISPLAY：跟 setOutputSurface 同一個計數。重設進行到一半不能讓另一條執行緒把輸出換走，
        // 也不能在換完之後還 configure 到換之前讀到的那張 Surface。
        beginDecoderExclusive();
        try {
            decoderExecuting = false;
            if (directOutputSurface == null && swappedOutputSurface != null) {
                decoderOutputSurface = swappedOutputSurface;
            }
            videoDecoder.configure(format, decoderOutputSurface, null, 0);

            configuredFormat = format;

            // After reconfiguration, we must resubmit CSD buffers
            submittedCsd = false;
            vpsBuffers.clear();
            spsBuffers.clear();
            ppsBuffers.clear();
            // §PERF-R3（2026-11-26）：解碼器重新設定後，修補條件可能不同，SPS 快取作廢
            lastRawSps = null;
            lastPatchedSps = null;

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                // This will contain the actual accepted input format attributes
                inputFormat = videoDecoder.getInputFormat();
                LimeLog.info("Input format: "+inputFormat);
            }

            videoDecoder.setVideoScalingMode(MediaCodec.VIDEO_SCALING_MODE_SCALE_TO_FIT);

            // Start the decoder
            videoDecoder.start();
            decoderExecuting = true;

            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.LOLLIPOP) {
                legacyInputBuffers = videoDecoder.getInputBuffers();
            }
        } finally {
            endDecoderExclusive();
        }
    }

    private boolean tryConfigureDecoder(MediaCodecInfo selectedDecoderInfo, MediaFormat format, boolean throwOnCodecError) {
        boolean configured = false;
        try {
            videoDecoder = MediaCodec.createByCodecName(selectedDecoderInfo.getName());
            configureAndStartDecoder(format);
            LimeLog.info("Using codec " + selectedDecoderInfo.getName() + " for hardware decoding " + format.getString(MediaFormat.KEY_MIME));
            configured = true;
        } catch (IllegalArgumentException e) {
            e.printStackTrace();
            if (throwOnCodecError) {
                throw e;
            }
        } catch (IllegalStateException e) {
            e.printStackTrace();
            if (throwOnCodecError) {
                throw e;
            }
        } catch (IOException e) {
            e.printStackTrace();
            if (throwOnCodecError) {
                throw new RuntimeException(e);
            }
        } finally {
            if (!configured && videoDecoder != null) {
                beginDecoderExclusive();
                try {
                    if (videoDecoder != null) {
                        decoderExecuting = false;
                        videoDecoder.release();
                        videoDecoder = null;
                    }
                } finally {
                    endDecoderExclusive();
                }
            }
        }
        return configured;
    }

    public int initializeDecoder(boolean throwOnCodecError) {
        String mimeType;
        MediaCodecInfo selectedDecoderInfo;

        if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H264) != 0) {
            mimeType = "video/avc";
            selectedDecoderInfo = avcDecoder;

            if (avcDecoder == null) {
                LimeLog.severe("No available AVC decoder!");
                return -1;
            }

            if (initialWidth > 4096 || initialHeight > 4096) {
                LimeLog.severe("> 4K streaming only supported on HEVC");
                return -1;
            }

            // These fixups only apply to H264 decoders
            needsSpsBitstreamFixup = MediaCodecHelper.decoderNeedsSpsBitstreamRestrictions(selectedDecoderInfo.getName());
            needsBaselineSpsHack = MediaCodecHelper.decoderNeedsBaselineSpsHack(selectedDecoderInfo.getName());
            constrainedHighProfile = MediaCodecHelper.decoderNeedsConstrainedHighProfile(selectedDecoderInfo.getName());
            isExynos4 = MediaCodecHelper.isExynos4Device();
            if (needsSpsBitstreamFixup) {
                LimeLog.info("Decoder "+selectedDecoderInfo.getName()+" needs SPS bitstream restrictions fixup");
            }
            if (needsBaselineSpsHack) {
                LimeLog.info("Decoder "+selectedDecoderInfo.getName()+" needs baseline SPS hack");
            }
            if (constrainedHighProfile) {
                LimeLog.info("Decoder "+selectedDecoderInfo.getName()+" needs constrained high profile");
            }
            if (isExynos4) {
                LimeLog.info("Decoder "+selectedDecoderInfo.getName()+" is on Exynos 4");
            }

            refFrameInvalidationActive = refFrameInvalidationAvc;
        }
        else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H265) != 0) {
            mimeType = "video/hevc";
            selectedDecoderInfo = hevcDecoder;

            if (hevcDecoder == null) {
                LimeLog.severe("No available HEVC decoder!");
                return -2;
            }

            refFrameInvalidationActive = refFrameInvalidationHevc;
        }
        else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_AV1) != 0) {
            mimeType = "video/av01";
            selectedDecoderInfo = av1Decoder;

            if (av1Decoder == null) {
                LimeLog.severe("No available AV1 decoder!");
                return -2;
            }

            refFrameInvalidationActive = refFrameInvalidationAv1;
        }
        else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_PYROWAVE) != 0) {
            int err = MoonBridge.pyroWaveInit(
                    directOutputSurface != null ? directOutputSurface : renderTarget.getSurface(),
                    videoFormat,
                    initialWidth,
                    initialHeight,
                    getPreferredColorSpace(),
                    getPreferredColorRange());
            if (err != 0) {
                LimeLog.severe("PyroWave Vulkan decoder initialization failed: " + err);
                return err;
            }
            pyroWaveActive = true;
            LimeLog.info("Initialized PyroWave (Vulkan GPU) decoder for " + initialWidth + "x" + initialHeight);
            if (prefs.enableFruc && !frucInitFailed) {
                // §FRUC-FULLFPS-ANDROID：PyroWave 直接由 Vulkan 顯示、沒有補幀，Game 已經砍半就改要全幀（不記 memo）
                onFrucInitFailed(FrucSession.Reason.PyroWave, false, "PyroWave renders without interpolation");
            }
            return 0;
        }
        else {
            // Unknown format
            LimeLog.severe("Unknown format");
            return -3;
        }

        adaptivePlayback = MediaCodecHelper.decoderSupportsAdaptivePlayback(selectedDecoderInfo, mimeType);
        fusedIdrFrame = MediaCodecHelper.decoderSupportsFusedIdrFrame(selectedDecoderInfo, mimeType);

        for (int tryNumber = 0;; tryNumber++) {
            LimeLog.info("Decoder configuration try: "+tryNumber);

            MediaFormat mediaFormat = createBaseMediaFormat(mimeType);

            // This will try low latency options until we find one that works (or we give up).
            boolean newFormat = MediaCodecHelper.setDecoderLowLatencyOptions(mediaFormat, selectedDecoderInfo, tryNumber);

            // Throw the underlying codec exception on the last attempt if the caller requested it
            if (tryConfigureDecoder(selectedDecoderInfo, mediaFormat, !newFormat && throwOnCodecError)) {
                // Success!
                break;
            }

            if (!newFormat) {
                // We couldn't even configure a decoder without any low latency options
                // 複核（11-13）：這條路徑不會走到 stop()／cleanup()，補幀 renderer 的專用執行緒要在這裡收掉
                if (frucRenderer != null || frucInputSurface != null) {
                    // §REVIEW-1215 R038：FRUC 已建立後才在 configure 失敗時，也要清 frucInputSurface／frucEnabled 並通知回退，否則 Surface 參照清不掉、frucFullFps 回退也送不出去。
                    releaseFrucBackend();
                    onFrucInitFailed(FrucSession.Reason.InitFailed, false, "decoder configuration failed after FRUC init");
                }
                return -5;
            }
        }

        if (USE_FRAME_RENDER_TIME && Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            videoDecoder.setOnFrameRenderedListener(new MediaCodec.OnFrameRenderedListener() {
                @Override
                public void onFrameRendered(MediaCodec mediaCodec, long presentationTimeUs, long renderTimeNanos) {
                    long delta = (renderTimeNanos / 1000000L) - (presentationTimeUs / 1000);
                    if (delta >= 0 && delta < 1000) {
                        if (USE_FRAME_RENDER_TIME) {
                            activeWindowVideoStats.totalTimeMs += delta;
                        }
                    }
                }
            }, null);
        }

        return 0;
    }

    // §FRUC-FULLFPS-ANDROID：Game 在送 /launch 前交進來。fullFps＝補幀的輸出幀率（不補幀時該向主機要的值）。
    // §DISP-RATE-WATCH（2026-12-18）：串流中螢幕實際更新率比開場預期低（系統之後才套上限，例如小米平板 144 Hz 面板被壓在
    // 120 Hz）時請主機降幀率，回升後恢復。規則在 DisplayRateWatch；null＝不看（外接螢幕、刻意串得比螢幕快）。
    private volatile DisplayRateWatch displayRateWatch;
    private volatile android.view.Display watchedDisplay;

    public void setDisplayRateWatch(android.view.Display display, int hostFps, boolean interpolating) {
        setDisplayRateWatch(display, hostFps, interpolating ? 2 : 1);
    }

    /** §FRUC-SRV-3X：ratio＝輸出是主機幀率的幾倍（2 或主機協力三倍 3；沒補幀 1）。 */
    public void setDisplayRateWatch(android.view.Display display, int hostFps, int ratio) {
        if (display == null || hostFps <= 0) {
            displayRateWatch = null;
            watchedDisplay = null;
            return;
        }
        watchedDisplay = display;
        displayRateWatch = new DisplayRateWatch(hostFps, ratio);
        LimeLog.info("[VIPLE-REFRESH] watching display rate: host " + hostFps + " fps, output "
                + displayRateWatch.outputFps() + " fps");
    }

    // 開場套用了 DisplayRateMemo 時，沒套之前的更新率（0＝沒套）。這一場的 DisplayRateWatch 是照壓過的值建的，看不出螢幕已經
    // 恢復，所以另外看；不補幀、沒有建立 watch 的場次也要看。
    private volatile float rememberedUncappedHz;
    private volatile android.view.Display rememberedDisplay;
    private int rememberedFastCount;

    public void setRememberedCapProbe(android.view.Display display, float uncappedHz) {
        rememberedDisplay = display;
        rememberedUncappedHz = display != null ? uncappedHz : 0f;
    }

    private void checkRememberedCap() {
        final float uncapped = rememberedUncappedHz;
        final android.view.Display display = rememberedDisplay;
        if (!(uncapped > 1f) || display == null) {
            return;
        }
        try {
            if (display.getRefreshRate() < uncapped * DisplayRateWatch.RECOVER_RATIO) {
                rememberedFastCount = 0;
                return;
            }
            if (++rememberedFastCount < DisplayRateWatch.CONFIRM_SAMPLES) {
                return;
            }
            android.view.Display.Mode mode = display.getMode();
            DisplayRateMemo.clear(context, mode != null ? mode.getRefreshRate() : 0f);
        } catch (RuntimeException e) {
            return;
        }
        rememberedUncappedHz = 0f;
        LimeLog.info("[VIPLE-REFRESH] the display is back at " + uncapped + " Hz: the next stream uses the full rate again");
    }

    // 省電模式壓低的更新率是暫時的，不記到下一場
    private boolean isPowerSaveMode() {
        try {
            android.os.PowerManager pm = context == null ? null
                    : (android.os.PowerManager) context.getSystemService(Context.POWER_SERVICE);
            return pm != null && pm.isPowerSaveMode();
        } catch (RuntimeException e) {
            return false;
        }
    }

    // 每 10 秒（跟 [VIPLE-2D-PERF] 同一個時間點）在收包執行緒呼叫一次。
    private void checkDisplayRate() {
        checkRememberedCap();
        final DisplayRateWatch watch = displayRateWatch;
        final android.view.Display display = watchedDisplay;
        if (watch == null || display == null) {
            return;
        }
        final FrucRenderer backend = frucRenderer;
        if (backend != null && backend.isShowingStill()) {
            return;  // §REVIEW-1224 P8-1：送出的張數本來就少，這時的更新率不算
        }
        final float displayHz;
        try {
            displayHz = display.getRefreshRate();
        } catch (RuntimeException e) {
            return;
        }
        final int oldFps;
        final int newFps;
        // §FRUC-3X-HOSTFPS：取樣到送出整段互斥，補幀倍率同時改變時才不會用舊倍率算出的幀率蓋掉新的
        synchronized (FrucSrvTriple.HOST_FPS_LOCK) {
            oldFps = watch.hostFps();
            newFps = watch.onSample(displayHz);
            if (newFps <= 0 || newFps == oldFps) {
                return;
            }
            refreshRate = newFps;
            final FrucRenderer fruc = frucRenderer;
            if (fruc != null && frucEnabled) {
                fruc.onSourceFrameRateChanged(newFps);
                // 之後停補、或補幀後端重建時，全幀也以螢幕跑得到的為準
                setFrucFullFps(watch.outputFps());
            }
            MoonBridge.requestFpsChange(newFps);
        }
        LimeLog.info("[VIPLE-REFRESH] display runs at " + displayHz + " Hz for "
                + (DisplayRateWatch.CONFIRM_SAMPLES * PerfWindowStats.DEFAULT_WINDOW_MS / 1000) + " s: host "
                + oldFps + " -> " + newFps + " fps, output " + watch.outputFps() + " fps");
        // 下一場開場就照這個值算（中途改不了主機的顯示器模式）；回到原本的幀率就清掉
        float panelHz = 0f;
        try {
            android.view.Display.Mode mode = display.getMode();
            panelHz = mode != null ? mode.getRefreshRate() : 0f;
        } catch (RuntimeException ignored) {
        }
        if (newFps < oldFps) {
            if (!isPowerSaveMode()) {
                DisplayRateMemo.record(context, panelHz, Math.round(displayHz));
            }
        } else {
            DisplayRateMemo.clear(context, panelHz);
        }
    }

    /**
     * 送 /launch 前後就確定這一場不補幀、主機直接送 fullFps：不要建立補幀後端，也不用再請主機改幀率。
     * 要在 setup() 之前呼叫。
     */
    public void disableInterpolation(int fullFps) {
        synchronized (frucFallbackLock) {
            frucInitFailed = true;
            frucFullFps = fullFps;
        }
        if (displayRateWatch != null) {
            setDisplayRateWatch(watchedDisplay, fullFps, 1);
        }
    }

    /** 補幀中途停了（或起不來）時通知，用來提示使用者。要在 setup() 之前設。 */
    public void setFrucStopListener(FrucRenderer.StopListener listener) {
        frucStopListener = listener;
    }

    private void notifyFrucStopped(FrucSession.Reason reason) {
        // §FRUC-SLOW：這一場這個大小與張數補不動，記起來讓下一場同樣或更重的設定開場直接要全幀
        if (reason == FrucSession.Reason.WarpTooSlow && context != null) {
            final int fps;
            synchronized (frucFallbackLock) {
                fps = frucFullFps;
            }
            if (initialWidth > 0 && initialHeight > 0 && fps > 0) {
                FrucSlowMemo.record(context, initialWidth, initialHeight, fps);
                LimeLog.info("[VIPLE-FRUC] remembered " + initialWidth + "x" + initialHeight + "@" + fps
                        + " fps as too slow for interpolation: next session with the same or heavier settings asks for the full frame rate");
            }
        }
        final FrucRenderer.StopListener listener = frucStopListener;
        if (listener != null) {
            listener.onInterpolationStopped(reason);
        }
    }

    public void setFrucFullFps(int fullFps) {
        synchronized (frucFallbackLock) {
            frucFullFps = fullFps;
        }
    }

    /** §FRUC-SRV-3X：Game 依 FrucSrvTriple.activeRatioForUiFps 決定這一場向主機要的倍率（2 或 3）。 */
    public void setFrucActiveRatio(int ratio) {
        this.frucActiveRatio = ratio == 3 ? 3 : 2;
    }

    // §FRUC-FULLFPS-ANDROID：串流起來（connectionStarted）時呼叫。補幀在那之前已經失敗的話現在才送全幀要求：
    // 解碼器設定時還在 LiStartConnection 裡，送出的時機交給連線完成之後比較確定。
    public void notifyConnectionStarted() {
        synchronized (frucFallbackLock) {
            frucConnectionLive = true;
        }
        sendPendingFrucFallback();
    }

    private final Object frucFallbackLock = new Object();

    // deviceFailure：補幀後端真的建立失敗（記到 FrucFailureMemo）；false＝這一場的路徑本來就不補幀
    // §REVIEW-1215 R038：收掉 FRUC 後端時三個欄位要一起清，否則殘留的 frucInputSurface 會讓 setOutputSurface 永久拒絕切換。
    private void releaseFrucBackend() {
        FrucRenderer renderer = frucRenderer;
        // 先清三個欄位再 destroy，destroy 若拋例外也不會留下半清的狀態。
        frucRenderer = null;
        frucInputSurface = null;
        frucEnabled = false;
        if (renderer != null) {
            renderer.destroy();
        }
    }

    private void onFrucInitFailed(FrucSession.Reason reason, boolean deviceFailure, String why) {
        final boolean alreadyStopped = FlatMvStore.isStopped();  // 這一場停過、講過了，不再講一次別的原因
        FlatMvStore.stop(reason);
        if (!alreadyStopped) {
            notifyFrucStopped(reason);
        }
        int fps;
        synchronized (frucFallbackLock) {
            frucInitFailed = true;
            frucEnabled = false;
            fps = FrucStartupPolicy.runtimeFullFps(true, false, refreshRate, frucFullFps);
            if (fps > 0) {
                frucPendingFullFps = fps;
            }
        }
        if (fps > 0) {
            LimeLog.warning("[VIPLE-FRUC] interpolation failed to start after /launch (" + why + "): host was asked for "
                    + refreshRate + " fps, switching this session to the full " + fps
                    + " fps (interpolation stays off for this session)");
            // 裝置建不起補幀，下一場在送 /launch 前就要全幀，不必再中途改一次
            if (deviceFailure && !frucEverStarted && context != null) {
                int glEs = FrucFailureMemo.deviceGlEsVersion(context);
                FrucFailureMemo.record(context, glEs);
                LimeLog.info("[VIPLE-FRUC] remembered the failure (GLES=0x" + Integer.toHexString(glEs)
                        + "): the next session asks the host for full fps before /launch");
            }
            sendPendingFrucFallback();
        }
        else {
            LimeLog.warning("[VIPLE-FRUC] interpolation failed to start (" + why + "); host fps " + refreshRate
                    + " left unchanged (full fps " + frucFullFps + ")");
        }
    }

    private void sendPendingFrucFallback() {
        int fps;
        synchronized (frucFallbackLock) {
            if (!frucConnectionLive || frucPendingFullFps <= 0) {
                return;
            }
            fps = frucPendingFullFps;
            frucPendingFullFps = 0;
        }
        // 主機改送全幀之後，節拍（每張 80% 週期才放行）與 overlay 的 FPS target 都跟著改
        synchronized (FrucSrvTriple.HOST_FPS_LOCK) {
            refreshRate = fps;
            final DisplayRateWatch watch = displayRateWatch;
            if (watch != null) {
                watch.onRatioChanged(1, fps);  // §DISP-RATE-WATCH：改送全幀之後照樣跟著螢幕降
            }
            MoonBridge.requestFpsChange(fps);
        }
        LimeLog.info("[VIPLE-FRUC] requested full frame rate from host: " + fps + " fps (interpolation unavailable)");
    }

    @Override
    public int setup(int format, int width, int height, int redrawRate) {
        this.initialWidth = width;
        this.initialHeight = height;
        this.videoFormat = format;
        this.refreshRate = redrawRate;

        // §CODEC-LOG：總檢查。談出來的格式不是使用者指定的那一種編碼就講一行（平面與 VR 場次都經過這裡）。只記錄
        if (prefs != null && prefs.videoFormat != null) {
            final String codecNote = CodecRequestNote.describeNegotiated(
                    CodecRequestNote.requestedMask(prefs.videoFormat.name()), format);
            if (codecNote != null) {
                LimeLog.warning(codecNote);
            }
        }

        return initializeDecoder(false);
    }

    // All threads that interact with the MediaCodec instance must call this function regularly!
    private boolean doCodecRecoveryIfRequired(int quiescenceFlag) {
        // NB: We cannot check 'stopping' here because we could end up bailing in a partially
        // quiesced state that will cause the quiesced threads to never wake up.
        if (codecRecoveryType.get() == CR_RECOVERY_TYPE_NONE) {
            // Common case
            return false;
        }
        // 平衡節拍的 Choreographer 回呼可能已因閒置停掉；復原需要它也來 quiesce，先把回呼叫回來。
        if (quiescenceFlag != CR_FLAG_CHOREOGRAPHER && choreographerPacing) {
            requestChoreographerFrame();
        }

        // We need some sort of recovery, so quiesce all threads before starting that
        synchronized (codecRecoveryMonitor) {
            if (choreographerHandlerThread == null) {
                // If we have no choreographer thread, we can just mark that as quiesced right now.
                codecRecoveryThreadQuiescedFlags |= CR_FLAG_CHOREOGRAPHER;
            }

            codecRecoveryThreadQuiescedFlags |= quiescenceFlag;

            // This is the final thread to quiesce, so let's perform the codec recovery now.
            if (codecRecoveryThreadQuiescedFlags == CR_FLAG_ALL) {
                // Input and output buffers are invalidated by stop() and reset().
                nextInputBuffer = null;
                nextInputBufferIndex = -1;
                outputBufferQueue.clear();
                frucBacklog.clear();
                outputBufferPtsUs.clear();
                synchronized (perfLock) {
                    inFlightHead = 0;
                    Arrays.fill(inFlightPts, 0);
                    Arrays.fill(inFlightFrame, 0);
                    Arrays.fill(outBufferDequeueNs, 0);
                    Arrays.fill(outBufferRecvNs, 0);
                    Arrays.fill(outBufferFrame, 0);
                }

                // If we just need a flush, do so now with all threads quiesced.
                if (codecRecoveryType.get() == CR_RECOVERY_TYPE_FLUSH) {
                    LimeLog.warning("Flushing decoder");
                    try {
                        beginDecoderExclusive();
                        try {
                            videoDecoder.flush();
                        } finally {
                            endDecoderExclusive();
                        }
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalStateException e) {
                        e.printStackTrace();

                        // Something went wrong during the restart, let's use a bigger hammer
                        // and try a reset instead.
                        codecRecoveryType.set(CR_RECOVERY_TYPE_RESTART);
                    }
                }

                // We don't count flushes as codec recovery attempts
                if (codecRecoveryType.get() != CR_RECOVERY_TYPE_NONE) {
                    if (!stallRecovery) {
                        codecRecoveryAttempts++;
                    }
                    LimeLog.info("Codec recovery attempt: "+codecRecoveryAttempts);
                }

                // For "recoverable" exceptions, we can just stop, reconfigure, and restart.
                if (codecRecoveryType.get() == CR_RECOVERY_TYPE_RESTART) {
                    LimeLog.warning("Trying to restart decoder after CodecException");
                    try {
                        beginDecoderExclusive();
                        try {
                            decoderExecuting = false;
                            videoDecoder.stop();
                        } finally {
                            endDecoderExclusive();
                        }
                        configureAndStartDecoder(configuredFormat);
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalArgumentException e) {
                        e.printStackTrace();

                        // Our Surface is probably invalid, so just stop
                        stopping = true;
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalStateException e) {
                        e.printStackTrace();

                        // Something went wrong during the restart, let's use a bigger hammer
                        // and try a reset instead.
                        codecRecoveryType.set(CR_RECOVERY_TYPE_RESET);
                    }
                }

                // For "non-recoverable" exceptions on L+, we can call reset() to recover
                // without having to recreate the entire decoder again.
                if (codecRecoveryType.get() == CR_RECOVERY_TYPE_RESET && Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                    LimeLog.warning("Trying to reset decoder after CodecException");
                    try {
                        beginDecoderExclusive();
                        try {
                            decoderExecuting = false;
                            videoDecoder.reset();
                        } finally {
                            endDecoderExclusive();
                        }
                        configureAndStartDecoder(configuredFormat);
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalArgumentException e) {
                        e.printStackTrace();

                        // Our Surface is probably invalid, so just stop
                        stopping = true;
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalStateException e) {
                        e.printStackTrace();

                        // Something went wrong during the reset, we'll have to resort to
                        // releasing and recreating the decoder now.
                    }
                }

                // If we _still_ haven't managed to recover, go for the nuclear option and just
                // throw away the old decoder and reinitialize a new one from scratch.
                if (codecRecoveryType.get() == CR_RECOVERY_TYPE_RESET) {
                    LimeLog.warning("Trying to recreate decoder after CodecException");
                    beginDecoderExclusive();
                    try {
                        decoderExecuting = false;
                        videoDecoder.release();
                        videoDecoder = null;
                    } finally {
                        endDecoderExclusive();
                    }

                    try {
                        int err = initializeDecoder(true);
                        if (err != 0) {
                            throw new IllegalStateException("Decoder reset failed: " + err);
                        }
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalArgumentException e) {
                        e.printStackTrace();

                        // Our Surface is probably invalid, so just stop
                        stopping = true;
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    } catch (IllegalStateException e) {
                        // If we failed to recover after all of these attempts, just crash
                        if (!reportedCrash) {
                            reportedCrash = true;
                            crashListener.notifyCrash(e);
                        }
                        // VipleStream §REVIEW-1111: release the other two threads before leaving. They wait in the
                        // else-branch below for the recovery type to go back to NONE; throwing from here used to skip
                        // the notifyAll(), so they woke up once a second forever and the picture stayed frozen.
                        stopping = true;
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                        codecRecoveryThreadQuiescedFlags = 0;
                        codecRecoveryMonitor.notifyAll();
                        throw new RendererException(this, e);
                    } catch (RuntimeException e) {
                        // VipleStream §REVIEW-1111: the decoder could not be created at all (createByCodecName threw
                        // an IOException, which arrives here wrapped). Same situation as an invalid surface: stop.
                        e.printStackTrace();
                        stopping = true;
                        codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
                    }
                }

                // §DEC-STALL：新的解碼器從頭算
                stallRecovery = false;
                testStallAtMs = 0;
                stallPolicy.onRecovered();

                // Wake all quiesced threads and allow them to begin work again
                codecRecoveryThreadQuiescedFlags = 0;
                codecRecoveryMonitor.notifyAll();
            }
            else {
                // If we haven't quiesced all threads yet, wait to be signalled after recovery.
                // The final thread to be quiesced will handle the codec recovery.
                while (codecRecoveryType.get() != CR_RECOVERY_TYPE_NONE) {
                    try {
                        LimeLog.info("Waiting to quiesce decoder threads: "+codecRecoveryThreadQuiescedFlags);
                        codecRecoveryMonitor.wait(1000);
                    } catch (InterruptedException e) {
                        e.printStackTrace();

                        // InterruptedException clears the thread's interrupt status. Since we can't
                        // handle that here, we will re-interrupt the thread to set the interrupt
                        // status back to true.
                        Thread.currentThread().interrupt();

                        break;
                    }
                }
            }
        }

        return true;
    }

    // §DEC-STALL：只由送幀執行緒呼叫。停擺時安排重啟，真正的重啟照原本的流程等各執行緒都停好才做。
    private void checkDecoderStall() {
        // VR 的輸出由另一端取走，那端停住會讓解碼器跟著停，重啟解碼器沒有用
        if (vrSession || stopping || codecRecoveryType.get() != CR_RECOVERY_TYPE_NONE) {
            return;
        }
        final long nowMs = SystemClock.uptimeMillis();
        final Thread renderer = rendererThread;
        if (renderer == null || nowMs - renderLoopMs > 1000) {
            // 輸出執行緒自己卡住：它不會來配合復原，送幀執行緒等它只會一起卡。留下位置供查。
            if (renderer != null && renderLoopMs != 0 && nowMs - renderThreadStuckLogMs > 10_000) {
                renderThreadStuckLogMs = nowMs;
                final StackTraceElement[] st = renderer.getStackTrace();
                LimeLog.warning("[VIPLE-DEC-STALL] output thread has not looped for " + (nowMs - renderLoopMs) + " ms at " +
                        (st.length > 0 ? st[0] : "?") + (st.length > 1 ? " < " + st[1] : "") + (st.length > 2 ? " < " + st[2] : ""));
            }
            return;
        }
        final int attempt = stallPolicy.shouldRecover(nowMs);
        if (attempt == 0) {
            return;
        }
        // 第一次停掉重開就好；還是沒有畫面就整個重設
        stallRecovery = true;
        if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_NONE,
                attempt == 1 ? CR_RECOVERY_TYPE_RESTART : CR_RECOVERY_TYPE_RESET)) {
            LimeLog.warning("[VIPLE-DEC-STALL] decoder accepted frames but returned no picture for " +
                    stallPolicy.waitedMs(nowMs) + " ms (in=" + numFramesIn + " out=" + numFramesOut + "); restarting it, attempt " + attempt);
        }
        else {
            stallRecovery = false;
        }
    }

    /** 測試用（命令列串流的 testDecoderStall）：見 testStallAfterSec。 */
    public void setTestDecoderStall(int afterSec) {
        testStallAfterSec = afterSec;
    }

    /** 輸出執行緒：測試用的假停擺是否進行中。只發生一次，重啟後恢復正常。 */
    private boolean testStallActive() {
        if (testStallAfterSec == 0 || testStallAtMs == 0) {
            return false;
        }
        return SystemClock.uptimeMillis() >= testStallAtMs;
    }

    // §REVIEW-1119：為什麼當成已經清掉——prepareForStop 與復原成功都會把類型設回 NONE。
    // CAS 都失敗後讀到 NONE 是這場競爭，不是壞狀態；這裡丟 IllegalStateException 會穿透 JNI。
    private boolean recoveryTypeCleared() {
        return stopping || codecRecoveryType.get() == CR_RECOVERY_TYPE_NONE;
    }

    // Returns true if the exception is transient
    private boolean handleDecoderException(IllegalStateException e) {
        // Eat decoder exceptions if we're in the process of stopping
        if (stopping) {
            return false;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP && e instanceof CodecException) {
            CodecException codecExc = (CodecException) e;

            if (codecExc.isTransient()) {
                // We'll let transient exceptions go
                LimeLog.warning(codecExc.getDiagnosticInfo());
                return true;
            }

            LimeLog.severe(codecExc.getDiagnosticInfo());

            // We can attempt a recovery or reset at this stage to try to start decoding again
            if (codecRecoveryAttempts < CR_MAX_TRIES) {
                // If the exception is non-recoverable or we already require a reset, perform a reset.
                // If we have no prior unrecoverable failure, we will try a restart instead.
                if (codecExc.isRecoverable()) {
                    if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_NONE, CR_RECOVERY_TYPE_RESTART)) {
                        LimeLog.info("Decoder requires restart for recoverable CodecException");
                        e.printStackTrace();
                    }
                    else if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_FLUSH, CR_RECOVERY_TYPE_RESTART)) {
                        LimeLog.info("Decoder flush promoted to restart for recoverable CodecException");
                        e.printStackTrace();
                    }
                    else if (codecRecoveryType.get() != CR_RECOVERY_TYPE_RESET && codecRecoveryType.get() != CR_RECOVERY_TYPE_RESTART) {
                        if (recoveryTypeCleared()) {
                            return false;
                        }
                        throw new IllegalStateException("Unexpected codec recovery type: " + codecRecoveryType.get());
                    }
                }
                else if (!codecExc.isRecoverable()) {
                    if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_NONE, CR_RECOVERY_TYPE_RESET)) {
                        LimeLog.info("Decoder requires reset for non-recoverable CodecException");
                        e.printStackTrace();
                    }
                    else if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_FLUSH, CR_RECOVERY_TYPE_RESET)) {
                        LimeLog.info("Decoder flush promoted to reset for non-recoverable CodecException");
                        e.printStackTrace();
                    }
                    else if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_RESTART, CR_RECOVERY_TYPE_RESET)) {
                        LimeLog.info("Decoder restart promoted to reset for non-recoverable CodecException");
                        e.printStackTrace();
                    }
                    else if (codecRecoveryType.get() != CR_RECOVERY_TYPE_RESET) {
                        if (recoveryTypeCleared()) {
                            return false;
                        }
                        throw new IllegalStateException("Unexpected codec recovery type: " + codecRecoveryType.get());
                    }
                }

                // The recovery will take place when all threads reach doCodecRecoveryIfRequired().
                return false;
            }
        }
        else {
            // IllegalStateException was primarily used prior to the introduction of CodecException.
            // Recovery from this requires a full decoder reset.
            //
            // NB: CodecException is an IllegalStateException, so we must check for it first.
            if (codecRecoveryAttempts < CR_MAX_TRIES) {
                if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_NONE, CR_RECOVERY_TYPE_RESET)) {
                    LimeLog.info("Decoder requires reset for IllegalStateException");
                    e.printStackTrace();
                }
                else if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_FLUSH, CR_RECOVERY_TYPE_RESET)) {
                    LimeLog.info("Decoder flush promoted to reset for IllegalStateException");
                    e.printStackTrace();
                }
                else if (codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_RESTART, CR_RECOVERY_TYPE_RESET)) {
                    LimeLog.info("Decoder restart promoted to reset for IllegalStateException");
                    e.printStackTrace();
                }
                else if (codecRecoveryType.get() != CR_RECOVERY_TYPE_RESET) {
                    if (recoveryTypeCleared()) {
                        return false;
                    }
                    throw new IllegalStateException("Unexpected codec recovery type: " + codecRecoveryType.get());
                }

                return false;
            }
        }

        // Only throw if we're not in the middle of codec recovery
        if (codecRecoveryType.get() == CR_RECOVERY_TYPE_NONE) {
            //
            // There seems to be a race condition with decoder/surface teardown causing some
            // decoders to to throw IllegalStateExceptions even before 'stopping' is set.
            // To workaround this while allowing real exceptions to propagate, we will eat the
            // first exception. If we are still receiving exceptions 3 seconds later, we will
            // throw the original exception again.
            //
            if (initialException != null) {
                // This isn't the first time we've had an exception processing video
                if (SystemClock.uptimeMillis() - initialExceptionTimestamp >= EXCEPTION_REPORT_DELAY_MS) {
                    // It's been over 3 seconds and we're still getting exceptions. Throw the original now.
                    if (!reportedCrash) {
                        reportedCrash = true;
                        crashListener.notifyCrash(initialException);
                    }
                    throw initialException;
                }
            }
            else {
                // This is the first exception we've hit
                initialException = new RendererException(this, e);
                initialExceptionTimestamp = SystemClock.uptimeMillis();
            }
        }

        // Not transient
        return false;
    }

    @Override
    public void doFrame(long frameTimeNanos) {
        // Do nothing if we're stopping
        if (stopping) {
            return;
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
            // §PERF-R3（2026-11-26）：每個 vsync（90～144 Hz）都查一次 app vsync offset，在 Android 9／10
            // 是一次 binder。值只隨顯示模式變，改成快取、DisplayListener 回報變更時才重抓（同執行緒，數值相同）。
            long offsetNs = cachedAppVsyncOffsetNs;
            if (offsetNs == Long.MIN_VALUE) {
                offsetNs = activity.getWindowManager().getDefaultDisplay().getAppVsyncOffsetNanos();
                cachedAppVsyncOffsetNs = offsetNs;
            }
            frameTimeNanos -= offsetNs;
        }

        // Don't render unless a new frame is due. This prevents microstutter when streaming
        // at a frame rate that doesn't match the display (such as 60 FPS on 120 Hz).
        long actualFrameTimeDeltaNs = frameTimeNanos - lastRenderedFrameTimeNanos;
        // §REVIEW-1119：為什麼看更新率——redrawRate 為 0（例如補幀把 1Hz 再除以 2）時這行整數除零，
        // Choreographer 執行緒會直接死掉。不是正數就不擋幀，也不改記下來的更新率。
        long expectedFrameTimeDeltaNs = refreshRate > 0 ? 800000000 / refreshRate : 0; // within 80% of the next frame
        if (actualFrameTimeDeltaNs >= expectedFrameTimeDeltaNs) {
            // Render up to one frame when in frame pacing mode.
            //
            // NB: Since the queue limit is 2, we won't starve the decoder of output buffers
            // by holding onto them for too long. This also ensures we will have that 1 extra
            // frame of buffer to smooth over network/rendering jitter.
            Integer nextOutputBuffer = outputBufferQueue.poll();
            if (nextOutputBuffer != null) {
                // §REVIEW-1215 R038：releaseOutputBuffer 前先取出記帳資料並清空；buffer 一釋放 renderer 執行緒就可能立刻重用同一個 index 覆寫陣列，晚一步讀會套錯影格。PTS 也一起先移除，避免刪到新影格的 PTS。
                long dequeuedNs = 0;
                long recvNs = 0;
                int frameNumber = 0;
                if (nextOutputBuffer >= 0 && nextOutputBuffer < outBufferDequeueNs.length) {
                    synchronized (perfLock) {
                        dequeuedNs = outBufferDequeueNs[nextOutputBuffer];
                        recvNs = outBufferRecvNs[nextOutputBuffer];
                        frameNumber = outBufferFrame[nextOutputBuffer];
                        outBufferDequeueNs[nextOutputBuffer] = 0;
                        outBufferRecvNs[nextOutputBuffer] = 0;
                        outBufferFrame[nextOutputBuffer] = 0;
                    }
                }
                Long ptsUs = outputBufferPtsUs.remove(nextOutputBuffer);
                try {
                    if (directOutputSurface != null) {
                        // 時間戳多載會把 AImage 的時間戳改成呈現時間，native 就除不回 frameNumber。
                        releaseOutputBufferSync(nextOutputBuffer, true);
                    }
                    else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                        releaseOutputBufferSync(nextOutputBuffer, frameTimeNanos);
                    }
                    else {
                        releaseOutputBufferSync(nextOutputBuffer, true);
                    }

                    // VipleStream: Run FRUC interpolation after frame is sent to SurfaceTexture
                    if (frucEnabled && frucRenderer != null && frucRenderer.isInitialized()) {
                        // 這條路徑用 releaseOutputBuffer(index, frameTimeNanos)，SurfaceTexture 時間戳不是 PTS。
                        if (FlatMvStore.negotiated) {
                            FlatMvStore.setRenderPts(ptsUs != null ? ptsUs : Long.MIN_VALUE);
                        }
                        frucRenderer.onFrameAvailable();
                    }

                    recordOutputBufferReleased(dequeuedNs, recvNs, frameNumber, true);
                    lastRenderedFrameTimeNanos = frameTimeNanos;
                    activeWindowVideoStats.totalFramesRendered++;
                } catch (IllegalStateException ignored) {
                    try {
                        // Try to avoid leaking the output buffer by releasing it without rendering
                        recordOutputBufferReleased(dequeuedNs, recvNs, frameNumber, false);
                        releaseOutputBufferSync(nextOutputBuffer, false);
                    } catch (IllegalStateException e) {
                        // This will leak nextOutputBuffer, but there's really nothing else we can do
                        e.printStackTrace();
                        handleDecoderException(e);
                    }
                }
            }
        }

        // Attempt codec recovery even if we have nothing to render right now. Recovery can still
        // be required even if the codec died before giving any output.
        doCodecRecoveryIfRequired(CR_FLAG_CHOREOGRAPHER);

        finishChoreographerFrame();
    }

    /** 平衡節拍每格 vsync 結束時決定要不要排下一次；佇列連續空一秒後就停，等新影像再叫回來。 */
    private void finishChoreographerFrame() {
        final boolean stop;
        synchronized (choreographerWakeLock) {
            final boolean recoveryPending = codecRecoveryType.get() != CR_RECOVERY_TYPE_NONE;
            stop = stopping || (!recoveryPending
                    && choreographerIdle.shouldStop(!outputBufferQueue.isEmpty(), System.nanoTime()));
            if (stop) {
                choreographerCallbackSubmitted = false;
            }
        }
        if (!stop) {
            Choreographer.getInstance().postFrameCallback(this);
        }
    }

    /** 影像排進平衡佇列後呼叫；回呼已排著時不做任何事，只有停掉後的第一張才叫 Choreographer 執行緒。 */
    private void requestChoreographerFrame() {
        if (!choreographerPacing || stopping) {
            return;
        }
        final Handler handler;
        synchronized (choreographerWakeLock) {
            // 閒置從最後一張影像進來起算：回呼收尾時佇列多半剛被取空，只看佇列的話正常串流一秒後也會被當成閒置
            choreographerIdle.reset();
            if (choreographerCallbackSubmitted) {
                return;
            }
            handler = choreographerHandler;
            if (handler == null) {
                return;
            }
            choreographerCallbackSubmitted = true;
        }
        handler.post(ensureChoreographerCallback);
    }

    private void startChoreographerThread() {
        if (!choreographerPacing) {
            // Not using Choreographer in this pacing mode
            return;
        }

        // We use a separate thread to avoid any main thread delays from delaying rendering
        choreographerHandlerThread = new HandlerThread("Video - Choreographer", Process.THREAD_PRIORITY_DEFAULT + Process.THREAD_PRIORITY_MORE_FAVORABLE);
        choreographerHandlerThread.start();

        // Start the frame callbacks
        choreographerHandler = new Handler(choreographerHandlerThread.getLooper());
        // §PERF-R3（2026-11-26）：vsync offset 快取的作廢通知，回呼跑在 Choreographer 執行緒（與 doFrame 同一條）
        cachedAppVsyncOffsetNs = Long.MIN_VALUE;
        vsyncOffsetDisplayManager = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
        if (vsyncOffsetDisplayManager != null) {
            vsyncOffsetDisplayManager.registerDisplayListener(vsyncOffsetInvalidator, choreographerHandler);
        }
        requestChoreographerFrame();
    }

    // §PERF-R3（2026-11-26）：見 doFrame；Long.MIN_VALUE＝尚未讀取或顯示已變更
    private long cachedAppVsyncOffsetNs = Long.MIN_VALUE;
    private DisplayManager vsyncOffsetDisplayManager;
    private final DisplayManager.DisplayListener vsyncOffsetInvalidator = new DisplayManager.DisplayListener() {
        @Override
        public void onDisplayAdded(int displayId) {}

        @Override
        public void onDisplayRemoved(int displayId) {}

        @Override
        public void onDisplayChanged(int displayId) {
            cachedAppVsyncOffsetNs = Long.MIN_VALUE;
        }
    };

    private void startRendererThread()
    {
        rendererThread = new Thread() {
            @Override
            public void run() {
                BufferInfo info = new BufferInfo();
                while (!stopping) {
                    renderLoopMs = SystemClock.uptimeMillis();
                    try {
                        if (testStallAfterSec != 0 && testStallActive()) {
                            if (testStallAfterSec < 0) {
                                SystemClock.sleep(20);
                                continue;
                            }
                            final int eaten = dequeueOutputBufferSync(info, 50000);
                            if (eaten >= 0) {
                                releaseOutputBufferSync(eaten, false);
                            }
                            continue;
                        }
                        // Try to output a frame
                        final long[] waiting = frucBacklog.pollFirst();
                        int outIndex = waiting != null ? (int) waiting[0] : dequeueOutputBufferSync(info, 50000);
                        if (outIndex >= 0) {
                            long presentationTimeUs = waiting != null ? waiting[1] : info.presentationTimeUs;
                            int lastIndex = outIndex;
                            if (waiting == null) {
                                onOutputBufferDequeued(outIndex, presentationTimeUs, System.nanoTime());

                                numFramesOut++;
                                final long stalledMs = stallPolicy.onOutput(SystemClock.uptimeMillis());
                                if (stalledMs >= 0) {
                                    LimeLog.info("[VIPLE-DEC-STALL] picture is back after " + stalledMs + " ms");
                                }
                            }

                            // Render the latest frame now if frame pacing isn't in balanced mode
                            // §FRUC-PACE：「平衡」加補幀也走這裡（見 FramePacingPolicy）
                            if (!choreographerPacing) {
                                // 不補幀：只留最新一張。補幀：照順序送，積太多才丟最舊的（FramePacingPolicy.backlogLimit）
                                final int backlogLimit = FramePacingPolicy.backlogLimit(
                                        frucEnabled && frucRenderer != null && frucRenderer.isServerAssistedActive());
                                while ((outIndex = dequeueOutputBufferSync(info, 0)) >= 0) {
                                    numFramesOut++;
                                    onOutputBufferDequeued(outIndex, info.presentationTimeUs, System.nanoTime());
                                    frucBacklog.addLast(new long[] {outIndex, info.presentationTimeUs});
                                }
                                while (frucBacklog.size() >= backlogLimit) {
                                    onOutputBufferReleased(lastIndex, false);
                                    releaseOutputBufferSync(lastIndex, false);

                                    final long[] newer = frucBacklog.pollFirst();
                                    lastIndex = (int) newer[0];
                                    presentationTimeUs = newer[1];
                                }

                                if (directOutputSurface != null) {
                                    // 同 doFrame：保留 queueInputBuffer 寫進去的 PTS。
                                    releaseOutputBufferSync(lastIndex, true);
                                }
                                else if (prefs.framePacing == PreferenceConfiguration.FRAME_PACING_MAX_SMOOTHNESS ||
                                        prefs.framePacing == PreferenceConfiguration.FRAME_PACING_CAP_FPS) {
                                    // In max smoothness or cap FPS mode, we want to never drop frames
                                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                                        // Use a PTS that will cause this frame to never be dropped
                                        releaseOutputBufferSync(lastIndex, 0);
                                    }
                                    else {
                                        releaseOutputBufferSync(lastIndex, true);
                                    }
                                }
                                else {
                                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                                        // 補幀端與 VR 自己排時間；其餘跟前一張隔開一次螢幕更新（§ANDROID-VSYNC-SPACE）
                                        if (frucEnabled || vrSession) {
                                            releaseOutputBufferSync(lastIndex, System.nanoTime());
                                        }
                                        else {
                                            if ((vsyncSpacerFrames++ & 255) == 0) {
                                                final android.view.Display panel = activity.getWindowManager().getDefaultDisplay();
                                                vsyncSpacer.setRates(panel.getRefreshRate(), refreshRate, panel.getPresentationDeadlineNanos());
                                            }
                                            releaseOutputBufferSync(lastIndex, vsyncSpacer.next(System.nanoTime()));
                                        }
                                    }
                                    else {
                                        releaseOutputBufferSync(lastIndex, true);
                                    }
                                }

                                // VipleStream: Run FRUC interpolation after frame is sent to SurfaceTexture
                                if (frucEnabled && frucRenderer != null && frucRenderer.isInitialized()) {
                                    // §FLAT-FRUC-SRV：這條路徑用 releaseOutputBuffer(index, System.nanoTime())，
                                    // SurfaceTexture 的時間戳會是釋放時刻而不是 PTS；把真正的 PTS 直接交給補幀端。
                                    if (FlatMvStore.negotiated) {
                                        FlatMvStore.setRenderPts(presentationTimeUs);
                                    }
                                    frucRenderer.onFrameAvailable();
                                }

                                onOutputBufferReleased(lastIndex, true);
                                activeWindowVideoStats.totalFramesRendered++;
                            }
                            else {
                                // For balanced frame pacing case, the Choreographer callback will handle rendering.
                                // We just put all frames into the output buffer queue and let it handle things.

                                // Discard the oldest buffer if we've exceeded our limit.
                                //
                                // NB: We have to do this on the producer side because the consumer may not
                                // run for a while (if there is a huge mismatch between stream FPS and display
                                // refresh rate).
                                if (outputBufferQueue.size() == OUTPUT_BUFFER_QUEUE_LIMIT) {
                                    // §REVIEW-1215 SV-R038：take() 改 poll()。size() 與取出之間繪製端（Choreographer 執行緒）可能已經把
                                    // 佇列取空，而放東西進去的只有這條執行緒，take() 會永遠等、影像凍結；取不到就代表不必丟。
                                    Integer droppedBuffer = outputBufferQueue.poll();
                                    if (droppedBuffer != null) {
                                        outputBufferPtsUs.remove(droppedBuffer);
                                        onOutputBufferReleased(droppedBuffer, false);
                                        releaseOutputBufferSync(droppedBuffer, false);
                                    }
                                }

                                // Add this buffer. PTS 要先放進 map，繪製端 poll 到時才對得到。
                                outputBufferPtsUs.put(lastIndex, presentationTimeUs);
                                outputBufferQueue.add(lastIndex);
                                requestChoreographerFrame();
                            }

                            // Add delta time to the totals (excluding probable outliers).
                            // v1.2.150: PTS now stamped in queueNextInputBuffer with
                            // System.nanoTime()/1000 (us). Computing delta in µs
                            // gives us sub-millisecond resolution for hardware
                            // decoders that finish a frame in < 1 ms (was always
                            // 0 in the old ms-truncated form).
                            long deltaUs;
                            if (vrSession) {
                                // §QUEST-VR：PTS 是 frameNumber。用送入當下記下的牆上時鐘；查不到就不計。
                                long submitUs = lookupVrSubmitUs((int) (presentationTimeUs / VR_PTS_STEP_US));
                                deltaUs = submitUs == Long.MIN_VALUE ? -1L : (System.nanoTime() / 1000) - submitUs;
                            }
                            else {
                                deltaUs = (System.nanoTime() / 1000) - presentationTimeUs;
                            }
                            if (deltaUs >= 0 && deltaUs < 1_000_000) {
                                activeWindowVideoStats.decoderTimeUs += deltaUs;
                                if (!USE_FRAME_RENDER_TIME) {
                                    activeWindowVideoStats.totalTimeMs += deltaUs / 1000;
                                }
                            }
                        }
                        else {
                            switch (outIndex) {
                                case MediaCodec.INFO_TRY_AGAIN_LATER:
                                    break;
                                case MediaCodec.INFO_OUTPUT_FORMAT_CHANGED:
                                    LimeLog.info("Output format changed");
                                    outputFormat = getOutputFormatSync();
                                    LimeLog.info("New output format: " + outputFormat);
                                    break;
                                default:
                                    break;
                            }
                        }
                    } catch (IllegalStateException e) {
                        handleDecoderException(e);
                    } finally {
                        doCodecRecoveryIfRequired(CR_FLAG_RENDER_THREAD);
                        // §REVIEW-1104：渲染執行緒退出前解除當前執行緒的 EGL Context 綁定
                        if (stopping && android.opengl.EGL14.eglGetCurrentContext() != android.opengl.EGL14.EGL_NO_CONTEXT) {
                            android.opengl.EGL14.eglMakeCurrent(android.opengl.EGL14.eglGetDisplay(android.opengl.EGL14.EGL_DEFAULT_DISPLAY),
                                    android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_CONTEXT);
                        }
                    }
                }
            }
        };
        rendererThread.setName("Video - Renderer (MediaCodec)");
        rendererThread.setPriority(Thread.NORM_PRIORITY + 2);
        rendererThread.start();
    }

    private boolean fetchNextInputBuffer() {
        long startTime;
        boolean codecRecovered;

        if (nextInputBuffer != null) {
            // We already have an input buffer
            return true;
        }

        startTime = SystemClock.uptimeMillis();

        try {
            // If we don't have an input buffer index yet, fetch one now
            while (nextInputBufferIndex < 0 && !stopping) {
                nextInputBufferIndex = dequeueInputBufferSync(10000);
                if (nextInputBufferIndex < 0) {
                    checkDecoderStall();
                    // §DEC-STALL：有人要求復原就先出去配合；留在這裡等，那邊會一直等不到這條執行緒
                    if (codecRecoveryType.get() != CR_RECOVERY_TYPE_NONE) {
                        break;
                    }
                }
            }

            // Get the backing ByteBuffer for the input buffer index
            if (nextInputBufferIndex >= 0) {
                // Using the new getInputBuffer() API on Lollipop allows
                // the framework to do some performance optimizations for us
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                    nextInputBuffer = getInputBufferSync(nextInputBufferIndex);
                    if (nextInputBuffer == null) {
                        // According to the Android docs, getInputBuffer() can return null "if the
                        // index is not a dequeued input buffer". I don't think this ever should
                        // happen but if it does, let's try to get a new input buffer next time.
                        nextInputBufferIndex = -1;
                    }
                }
                else {
                    nextInputBuffer = legacyInputBuffers[nextInputBufferIndex];

                    // Clear old input data pre-Lollipop
                    nextInputBuffer.clear();
                }
            }
        } catch (IllegalStateException e) {
            handleDecoderException(e);
            return false;
        } finally {
            codecRecovered = doCodecRecoveryIfRequired(CR_FLAG_INPUT_THREAD);
        }

        // If codec recovery is required, always return false to ensure the caller will request
        // an IDR frame to complete the codec recovery.
        if (codecRecovered) {
            return false;
        }

        int deltaMs = (int)(SystemClock.uptimeMillis() - startTime);

        if (deltaMs >= 20) {
            LimeLog.warning("Dequeue input buffer ran long: " + deltaMs + " ms");
        }

        if (nextInputBuffer == null) {
            // We've been hung for 5 seconds and no other exception was reported,
            // so generate a decoder hung exception
            // 使用者正在離開時不算：停擺中按離開，不該變成當掉
            if (deltaMs >= 5000 && initialException == null && !stopping) {
                DecoderHungException decoderHungException = new DecoderHungException(deltaMs);
                if (!reportedCrash) {
                    reportedCrash = true;
                    crashListener.notifyCrash(decoderHungException);
                }
                throw new RendererException(this, decoderHungException);
            }

            return false;
        }

        return true;
    }

    @Override
    public void start() {
        if (pyroWaveActive) {
            return;
        }
        // §FRUC-PACE：兩條執行緒啟動前定好，這一場不再變（frucEnabled 在 setup 階段就決定了）
        choreographerPacing = FramePacingPolicy.usesChoreographer(prefs.framePacing, frucEnabled);
        // §PERF-1212：上一場的視窗與計數不要帶進來（同一個 renderer 可能被重複 start）
        synchronized (perfLock) {
            perfWindow.begin(0);
            perfNetDrops = 0;
        }
        if (frucEnabled && prefs.framePacing == PreferenceConfiguration.FRAME_PACING_BALANCED) {
            LimeLog.info("[VIPLE-FRUC-PACE] balanced pacing with frame interpolation: presenting from the decoder output thread (no Choreographer wait)");
        }
        testStallAtMs = testStallAfterSec == 0 ? 0 : SystemClock.uptimeMillis() + Math.abs(testStallAfterSec) * 1000L;
        startRendererThread();
        startChoreographerThread();
    }

    // !!! May be called even if setup()/start() fails !!!
    public void prepareForStop() {
        // Let the decoding code know to ignore codec exceptions now
        stopping = true;
        synchronized (outputSurfaceLock) {
            // §EXT-DISPLAY：換 Surface 若正卡在等待，這裡不叫醒的話 stop() 的 join 會一直停著。
            outputSurfaceLock.notifyAll();
        }

        // §PERF-1113：收掉統計／浮層的背景執行緒（已排入的工作會跑完；不 join）
        quitPerfReportThread();

        // Halt the rendering thread
        if (rendererThread != null) {
            rendererThread.interrupt();
        }

        // Stop any active codec recovery operations
        synchronized (codecRecoveryMonitor) {
            codecRecoveryType.set(CR_RECOVERY_TYPE_NONE);
            codecRecoveryMonitor.notifyAll();
        }

        // Post a quit message to the Choreographer looper (if we have one)
        if (choreographerHandler != null) {
            choreographerHandler.post(new Runnable() {
                @Override
                public void run() {
                    // Don't allow any further messages to be queued
                    // §REVIEW-1104：Choreographer 執行緒退出前解除 EGL Context 綁定
                    if (android.opengl.EGL14.eglGetCurrentContext() != android.opengl.EGL14.EGL_NO_CONTEXT) {
                        android.opengl.EGL14.eglMakeCurrent(android.opengl.EGL14.eglGetDisplay(android.opengl.EGL14.EGL_DEFAULT_DISPLAY),
                                android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_CONTEXT);
                    }
                    choreographerHandlerThread.quit();
                    if (vsyncOffsetDisplayManager != null) {
                        vsyncOffsetDisplayManager.unregisterDisplayListener(vsyncOffsetInvalidator);
                    }

                    // Deregister the frame callback (if registered)
                    Choreographer.getInstance().removeFrameCallback(MediaCodecDecoderRenderer.this);
                }
            });
        }
    }

    @Override
    public void stop() {
        // VipleStream: Cleanup FRUC
        if (pyroWaveActive) {
            stopping = true;
            // §PERF-1113：PyroWave 路徑不一定會先經過 prepareForStop
            quitPerfReportThread();
            return;
        }
        if (frucRenderer != null) {
            // §REVIEW-1104：destroy 延後至 join 完成後執行
            // §REVIEW-1104：先關閉 FRUC 旗標並通知各執行緒停止，待 Choreographer 與渲染執行緒 join 結束後再釋放 FRUC 資源
            frucEnabled = false;
        }

        // May be called already, but we'll call it now to be safe
        prepareForStop();

        // Wait for the Choreographer looper to shut down (if we have one)
        if (choreographerHandlerThread != null) {
            try {
                choreographerHandlerThread.join();
            } catch (InterruptedException e) {
                e.printStackTrace();

                // InterruptedException clears the thread's interrupt status. Since we can't
                // handle that here, we will re-interrupt the thread to set the interrupt
                // status back to true.
                Thread.currentThread().interrupt();
            }
        }

        // Wait for the renderer thread to shut down
        try {
            try {
                if (rendererThread != null) {
                    rendererThread.join();
                }
            } finally {
                // §REVIEW-1104：待執行緒結束後在當前執行緒解除 Context 綁定並釋放 FRUC 資源
                if (android.opengl.EGL14.eglGetCurrentContext() != android.opengl.EGL14.EGL_NO_CONTEXT) {
                    android.opengl.EGL14.eglMakeCurrent(android.opengl.EGL14.eglGetDisplay(android.opengl.EGL14.EGL_DEFAULT_DISPLAY),
                            android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_SURFACE, android.opengl.EGL14.EGL_NO_CONTEXT);
                }
                // §REVIEW-1215 R038：共用統一的釋放路徑，一併清掉 frucInputSurface 與 frucEnabled。
                releaseFrucBackend();
            }
        } catch (InterruptedException e) {
            e.printStackTrace();

            // InterruptedException clears the thread's interrupt status. Since we can't
            // handle that here, we will re-interrupt the thread to set the interrupt
            // status back to true.
            Thread.currentThread().interrupt();
        }
    }

    @Override
    public void cleanup() {
        if (pyroWaveActive) {
            MoonBridge.pyroWaveCleanup();
            pyroWaveActive = false;
            // stopVideoStream 會先 join 送幀執行緒才進來。這時改旗標不會讓 begin 與 end 一個進鎖、一個不進。
            outputSurfaceSwapArmed = false;
            return;
        }
        // VipleStream §REVIEW-1111: a failed decoder reset leaves videoDecoder null; release() on it threw a
        // NullPointerException out of the JNI cleanup callback, which aborts the process.
        if (videoDecoder != null) {
            beginDecoderExclusive();
            try {
                if (videoDecoder != null) {
                    decoderExecuting = false;
                    videoDecoder.release();
                    videoDecoder = null;
                }
            } finally {
                endDecoderExclusive();
            }
        }
        outputSurfaceSwapArmed = false;
    }

    @Override
    public void setHdrMode(boolean enabled, byte[] hdrMetadata) {
        // HDR metadata is only supported in Android 7.0 and later, so don't bother
        if (pyroWaveActive) {
            return;
        }
        // restarting the codec on anything earlier than that.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
            if (currentHdrMetadata != null && (!enabled || hdrMetadata == null)) {
                currentHdrMetadata = null;
            }
            else if (enabled && hdrMetadata != null && !Arrays.equals(currentHdrMetadata, hdrMetadata)) {
                currentHdrMetadata = hdrMetadata;
            }
            else {
                // Nothing to do
                return;
            }

            // If we reach this point, we need to restart the MediaCodec instance to
            // pick up the HDR metadata change. This will happen on the next input
            // or output buffer.

            // HACK: Reset codec recovery attempt counter, since this is an expected "recovery"
            codecRecoveryAttempts = 0;

            // Promote None/Flush to Restart and leave Reset alone
            if (!codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_NONE, CR_RECOVERY_TYPE_RESTART)) {
                codecRecoveryType.compareAndSet(CR_RECOVERY_TYPE_FLUSH, CR_RECOVERY_TYPE_RESTART);
            }
        }
    }

    private boolean queueNextInputBuffer(long timestampUs, int codecFlags) {
        boolean codecRecovered;

        try {
            queueInputBufferSync(nextInputBufferIndex,
                    0, nextInputBuffer.position(),
                    timestampUs, codecFlags);

            // We need a new buffer now
            nextInputBufferIndex = -1;
            nextInputBuffer = null;
            if ((codecFlags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                stallPolicy.onQueued(SystemClock.uptimeMillis());
                checkDecoderStall();
            }
        } catch (IllegalStateException e) {
            if (handleDecoderException(e)) {
                // We encountered a transient error. In this case, just hold onto the buffer
                // (to avoid leaking it), clear it, and keep it for the next frame. We'll return
                // false to trigger an IDR frame to recover.
                nextInputBuffer.clear();
            }
            else {
                // We encountered a non-transient error. In this case, we will simply leak the
                // buffer because we cannot be sure we will ever succeed in queuing it.
                nextInputBufferIndex = -1;
                nextInputBuffer = null;
            }
            return false;
        } finally {
            codecRecovered = doCodecRecoveryIfRequired(CR_FLAG_INPUT_THREAD);
        }

        // If codec recovery is required, always return false to ensure the caller will request
        // an IDR frame to complete the codec recovery.
        if (codecRecovered) {
            return false;
        }

        // Fetch a new input buffer now while we have some time between frames
        // to have it ready immediately when the next frame arrives.
        //
        // We must propagate the return value here in order to properly handle
        // codec recovery happening in fetchNextInputBuffer(). If we don't, we'll
        // never get an IDR frame to complete the recovery process.
        return fetchNextInputBuffer();
    }

    private void doProfileSpecificSpsPatching(SeqParameterSet sps) {
        // Some devices benefit from setting constraint flags 4 & 5 to make this Constrained
        // High Profile which allows the decoder to assume there will be no B-frames and
        // reduce delay and buffering accordingly. Some devices (Marvell, Exynos 4) don't
        // like it so we only set them on devices that are confirmed to benefit from it.
        if (sps.profileIdc == 100 && constrainedHighProfile) {
            LimeLog.info("Setting constraint set flags for constrained high profile");
            sps.constraintSet4Flag = true;
            sps.constraintSet5Flag = true;
        }
        else {
            // Force the constraints unset otherwise (some may be set by default)
            sps.constraintSet4Flag = false;
            sps.constraintSet5Flag = false;
        }
    }

    @SuppressWarnings("deprecation")
    @Override
    public int submitDecodeUnit(byte[] decodeUnitData, int decodeUnitLength, int decodeUnitType,
                                int frameNumber, int frameType, char frameHostProcessingLatency,
                                long receiveTimeMs, long enqueueTimeMs) {
        if (stopping) {
            // Don't bother if we're stopping
            return MoonBridge.DR_OK;
        }

        long recvTimeNs = System.nanoTime();

        // §PERF-1113：送幀執行緒是整條管線的入口（direct submit 時＝common-c 的影像收包執行緒），
        // 預設 nice 0、跟檔案傳輸輪詢、OkHttp、GC 輔助同級。第一次進來時提到 DISPLAY（−4），
        // 跟輸出執行緒（Java 優先權 7）同一級距。
        if (!submitThreadPriorityRaised) {
            submitThreadPriorityRaised = true;
            try {
                Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY);
                LimeLog.info("[VIPLE-THREAD-PRIO] video submit thread tid=" + Process.myTid() + " -> THREAD_PRIORITY_DISPLAY");
            } catch (Throwable t) {
                LimeLog.warning("[VIPLE-THREAD-PRIO] video submit thread priority not changed: " + t);
            }
        }

        if (lastFrameNumber == 0) {
            activeWindowVideoStats.measurementStartTimestamp = SystemClock.uptimeMillis();
        } else if (frameNumber != lastFrameNumber && frameNumber != lastFrameNumber + 1) {
            // We can receive the same "frame" multiple times if it's an IDR frame.
            // In that case, each frame start NALU is submitted independently.
            activeWindowVideoStats.framesLost += frameNumber - lastFrameNumber - 1;
            activeWindowVideoStats.totalFrames += frameNumber - lastFrameNumber - 1;
            activeWindowVideoStats.frameLossEvents++;
            int lostFrames = frameNumber - lastFrameNumber - 1;
            if (lostFrames > 0) {
                synchronized (perfLock) {
                    perfNetDrops += lostFrames;
                }
            }
        }

        // Reset CSD data for each IDR frame
        if (lastFrameNumber != frameNumber && frameType == MoonBridge.FRAME_TYPE_IDR) {
            vpsBuffers.clear();
            spsBuffers.clear();
            ppsBuffers.clear();
        }

        lastFrameNumber = frameNumber;

        // Flip stats windows roughly every second
        if (SystemClock.uptimeMillis() >= activeWindowVideoStats.measurementStartTimestamp + 1000) {
            if (perfOverlayEnabled) {  // §STATS-TOGGLE：跟著串流中的開關，不再只看偏好設定
                // §PERF-1113：數值在這裡（送幀執行緒）取好，十來次 getString 格式化與 StringBuilder
                // 丟到 perfReportThread 做；onPerfUpdate 本來就會再轉到 UI 執行緒。
                final VideoStats lastTwo = new VideoStats();
                lastTwo.add(lastWindowVideoStats);
                lastTwo.add(activeWindowVideoStats);
                final VideoStatsFps fps = lastTwo.getFps();
                final String decoder;

                if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H264) != 0) {
                    decoder = avcDecoder.getName();
                } else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H265) != 0) {
                    decoder = hevcDecoder.getName();
                } else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_AV1) != 0) {
                    decoder = av1Decoder.getName();
                } else if ((videoFormat & MoonBridge.VIDEO_FORMAT_MASK_PYROWAVE) != 0) {
                    decoder = "PyroWave (Vulkan GPU)";
                }
                else {
                    decoder = "(unknown)";
                }

                final float decodeTimeMs = (float)lastTwo.decoderTimeUs / 1000.0f / lastTwo.totalFramesReceived;
                final long rttInfo = MoonBridge.getEstimatedRttInfo();

                // VipleStream: FRUC status in performance overlay (PC-style layout).
                // Always emits the separator + a status line so the section is
                // visually consistent regardless of FRUC state. When active,
                // adds count (with PC-style ratio = interp / session-rendered)
                // and effective output FPS (the actual present rate).
                final FrucRenderer overlayFruc = frucRenderer;
                // §D3：還在等主機的第一張向量＝Waiting，停補或起不來＝Off
                final boolean frucActive = frucEnabled && overlayFruc != null && overlayFruc.isServerAssistedActive();
                final boolean frucWaiting = !frucActive && prefs.enableFruc && !frucInitFailed && !FlatMvStore.isStopped();
                final String frucBackendName = frucActive ? overlayFruc.backendName() : null;
                final int interp = frucActive ? overlayFruc.getInterpolatedCount() : 0;
                final float frucOutputFps = frucActive ? overlayFruc.getOutputFps() : 0f;
                final int sessionRendered = globalVideoStats.totalFramesRendered
                                          + activeWindowVideoStats.totalFramesRendered;

                postPerfReportWork(new Runnable() {
                    @Override
                    public void run() {
                        StringBuilder sb = new StringBuilder();
                        sb.append(context.getString(R.string.perf_overlay_streamdetails, initialWidth + "x" + initialHeight, fps.totalFps)).append('\n');
                        sb.append(context.getString(R.string.perf_overlay_decoder, decoder)).append('\n');
                        sb.append(context.getString(R.string.perf_overlay_incomingfps, fps.receivedFps)).append('\n');
                        sb.append(context.getString(R.string.perf_overlay_renderingfps, fps.renderedFps)).append('\n');
                        sb.append(context.getString(R.string.perf_overlay_netdrops,
                                (float)lastTwo.framesLost / lastTwo.totalFrames * 100)).append('\n');
                        sb.append(context.getString(R.string.perf_overlay_netlatency,
                                (int)(rttInfo >> 32), (int)rttInfo)).append('\n');
                        if (lastTwo.framesWithHostProcessingLatency > 0) {
                            sb.append(context.getString(R.string.perf_overlay_hostprocessinglatency,
                                    (float)lastTwo.minHostProcessingLatency / 10,
                                    (float)lastTwo.maxHostProcessingLatency / 10,
                                    (float)lastTwo.totalHostProcessingLatency / 10 / lastTwo.framesWithHostProcessingLatency)).append('\n');
                        }
                        sb.append(context.getString(R.string.perf_overlay_dectime, decodeTimeMs)).append('\n');

                        sb.append(context.getString(R.string.perf_overlay_fruc_separator)).append('\n');
                        if (frucActive) {
                            sb.append(context.getString(R.string.perf_overlay_fruc_active,
                                      frucBackendName)).append('\n');
                            float ratio = sessionRendered > 0
                                        ? (float) interp / sessionRendered * 100f
                                        : 0f;
                            sb.append(context.getString(R.string.perf_overlay_fruc_count,
                                      interp, sessionRendered, ratio)).append('\n');
                            sb.append(context.getString(R.string.perf_overlay_fruc_effective_fps,
                                      frucOutputFps)).append('\n');
                        } else if (frucWaiting) {
                            sb.append(context.getString(R.string.perf_overlay_fruc_pending)).append('\n');
                        }
                        else {
                            sb.append(context.getString(R.string.perf_overlay_fruc_off)).append('\n');
                        }

                        perfListener.onPerfUpdate(sb.toString());
                    }
                });
            }

            globalVideoStats.add(activeWindowVideoStats);
            lastWindowVideoStats.copy(activeWindowVideoStats);
            activeWindowVideoStats.clear();
            activeWindowVideoStats.measurementStartTimestamp = SystemClock.uptimeMillis();
        }

        // 每 10 秒輸出一次 [VIPLE-2D-PERF] 效能統計至 logcat
        long currentUptimeMs = SystemClock.uptimeMillis();
        if (!perfWindow.started()) {
            perfWindow.begin(currentUptimeMs);
        } else if (currentUptimeMs >= perfWindow.windowStartMs() + PerfWindowStats.DEFAULT_WINDOW_MS) {
            emit2DPerfSummary(currentUptimeMs);
            checkDisplayRate();  // §DISP-RATE-WATCH
        }

        boolean csdSubmittedForThisFrame = false;

        // IDR frames require special handling for CSD buffer submission
        if (frameType == MoonBridge.FRAME_TYPE_IDR) {
            // H264 SPS
            if (decodeUnitType == MoonBridge.BUFFER_TYPE_SPS && (videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H264) != 0) {
                // §REVIEW-1119：為什麼限縮長度——decodeUnitData 是跨幀共用、不歸零的緩衝區，只覆寫前面那段。
                // 整段包進去的話，截斷的 SPS 會把上一幀殘留解析進去；畸形位元流的例外也沒人接，會穿透 JNI。
                if (decodeUnitData == null || decodeUnitLength < 5 || decodeUnitLength > decodeUnitData.length) {
                    return MoonBridge.DR_NEED_IDR;
                }
                int startSeqLen = decodeUnitData[2] == 0x01 ? 3 : 4;
                if (decodeUnitLength <= startSeqLen + 1) {
                    return MoonBridge.DR_NEED_IDR;
                }

                numSpsIn++;

                // §PERF-R3（2026-11-26）：每個 IDR（丟包恢復時會連發）都重新解析＋重寫 SPS、配置新陣列並寫
                // 好幾行 logcat，全在送幀執行緒上。修補只取決於原始 SPS 位元組與本場固定的解碼器條件，
                // 所以原始位元組（含起始碼的整段 NAL）與修補條件都跟上一次相同時，直接沿用上次修補結果。
                // baseline hack 會動 savedSps／needsBaselineSpsHack，那條路徑不走快取。
                if (!needsBaselineSpsHack && lastPatchedSps != null
                        && lastSpsRfiActive == refFrameInvalidationActive
                        && lastSpsRefreshRate == refreshRate
                        && spsBytesEqual(lastRawSps, decodeUnitData, decodeUnitLength)) {
                    if (spsBuffers.size() >= 8) { spsBuffers.clear(); }
                    spsBuffers.add(lastPatchedSps);
                    return MoonBridge.DR_OK;
                }

                ByteBuffer spsBuf = ByteBuffer.wrap(decodeUnitData, 0, decodeUnitLength);

                // Skip to the start of the NALU data
                spsBuf.position(startSeqLen + 1);

                // The H264Utils.readSPS function safely handles
                // Annex B NALUs (including NALUs with escape sequences)
                final SeqParameterSet sps;
                try {
                    sps = H264Utils.readSPS(spsBuf);
                } catch (RuntimeException ignored) {
                    return MoonBridge.DR_NEED_IDR;
                }

                // Some decoders rely on H264 level to decide how many buffers are needed
                // Since we only need one frame buffered, we'll set the level as low as we can
                // for known resolution combinations. Reference frame invalidation may need
                // these, so leave them be for those decoders.
                if (!refFrameInvalidationActive) {
                    if (initialWidth <= 720 && initialHeight <= 480 && refreshRate <= 60) {
                        // Max 5 buffered frames at 720x480x60
                        LimeLog.info("Patching level_idc to 31");
                        sps.levelIdc = 31;
                    }
                    else if (initialWidth <= 1280 && initialHeight <= 720 && refreshRate <= 60) {
                        // Max 5 buffered frames at 1280x720x60
                        LimeLog.info("Patching level_idc to 32");
                        sps.levelIdc = 32;
                    }
                    else if (initialWidth <= 1920 && initialHeight <= 1080 && refreshRate <= 60) {
                        // Max 4 buffered frames at 1920x1080x64
                        LimeLog.info("Patching level_idc to 42");
                        sps.levelIdc = 42;
                    }
                    else {
                        // Leave the profile alone (currently 5.0)
                    }
                }

                // TI OMAP4 requires a reference frame count of 1 to decode successfully. Exynos 4
                // also requires this fixup.
                //
                // I'm doing this fixup for all devices because I haven't seen any devices that
                // this causes issues for. At worst, it seems to do nothing and at best it fixes
                // issues with video lag, hangs, and crashes.
                //
                // It does break reference frame invalidation, so we will not do that for decoders
                // where we've enabled reference frame invalidation.
                if (!refFrameInvalidationActive) {
                    LimeLog.info("Patching num_ref_frames in SPS");
                    sps.numRefFrames = 1;
                }

                // GFE 2.5.11 changed the SPS to add additional extensions. Some devices don't like these
                // so we remove them here on old devices unless these devices also support HEVC.
                // See getPreferredColorSpace() for further information.
                if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O &&
                        sps.vuiParams != null &&
                        hevcDecoder == null &&
                        av1Decoder == null) {
                    sps.vuiParams.videoSignalTypePresentFlag = false;
                    sps.vuiParams.colourDescriptionPresentFlag = false;
                    sps.vuiParams.chromaLocInfoPresentFlag = false;
                }

                // Some older devices used to choke on a bitstream restrictions, so we won't provide them
                // unless explicitly whitelisted. For newer devices, leave the bitstream restrictions present.
                if (needsSpsBitstreamFixup || isExynos4 || Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    // The SPS that comes in the current H264 bytestream doesn't set bitstream_restriction_flag
                    // or max_dec_frame_buffering which increases decoding latency on Tegra.

                    // If the encoder didn't include VUI parameters in the SPS, add them now
                    if (sps.vuiParams == null) {
                        LimeLog.info("Adding VUI parameters");
                        sps.vuiParams = new VUIParameters();
                    }

                    // GFE 2.5.11 started sending bitstream restrictions
                    if (sps.vuiParams.bitstreamRestriction == null) {
                        LimeLog.info("Adding bitstream restrictions");
                        sps.vuiParams.bitstreamRestriction = new VUIParameters.BitstreamRestriction();
                        sps.vuiParams.bitstreamRestriction.motionVectorsOverPicBoundariesFlag = true;
                        sps.vuiParams.bitstreamRestriction.maxBytesPerPicDenom = 2;
                        sps.vuiParams.bitstreamRestriction.maxBitsPerMbDenom = 1;
                        sps.vuiParams.bitstreamRestriction.log2MaxMvLengthHorizontal = 16;
                        sps.vuiParams.bitstreamRestriction.log2MaxMvLengthVertical = 16;
                        sps.vuiParams.bitstreamRestriction.numReorderFrames = 0;
                    }
                    else {
                        LimeLog.info("Patching bitstream restrictions");
                    }

                    // Some devices throw errors if maxDecFrameBuffering < numRefFrames
                    sps.vuiParams.bitstreamRestriction.maxDecFrameBuffering = sps.numRefFrames;

                    // These values are the defaults for the fields, but they are more aggressive
                    // than what GFE sends in 2.5.11, but it doesn't seem to cause picture problems.
                    // We'll leave these alone for "modern" devices just in case they care.
                    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) {
                        sps.vuiParams.bitstreamRestriction.maxBytesPerPicDenom = 2;
                        sps.vuiParams.bitstreamRestriction.maxBitsPerMbDenom = 1;
                    }

                    // log2_max_mv_length_horizontal and log2_max_mv_length_vertical are set to more
                    // conservative values by GFE 2.5.11. We'll let those values stand.
                }
                else if (sps.vuiParams != null) {
                    // Devices that didn't/couldn't get bitstream restrictions before GFE 2.5.11
                    // will continue to not receive them now
                    sps.vuiParams.bitstreamRestriction = null;
                }

                // If we need to hack this SPS to say we're baseline, do so now
                if (needsBaselineSpsHack) {
                    LimeLog.info("Hacking SPS to baseline");
                    sps.profileIdc = 66;
                    savedSps = sps;
                }

                // Patch the SPS constraint flags
                doProfileSpecificSpsPatching(sps);

                // The H264Utils.writeSPS function safely handles
                // Annex B NALUs (including NALUs with escape sequences)
                // §REVIEW-1119：為什麼接住——重寫失敗（緩衝區不夠或畸形 SPS）以前會穿透 JNI 把行程打死。
                final ByteBuffer escapedNalu;
                try {
                    escapedNalu = H264Utils.writeSPS(sps, decodeUnitLength);
                } catch (RuntimeException ignored) {
                    return MoonBridge.DR_NEED_IDR;
                }

                // Construct the patched SPS
                byte[] naluBuffer = new byte[startSeqLen + 1 + escapedNalu.limit()];
                System.arraycopy(decodeUnitData, 0, naluBuffer, 0, startSeqLen + 1);
                escapedNalu.get(naluBuffer, startSeqLen + 1, escapedNalu.limit());

                // Batch this to submit together with other CSD per AOSP docs
                // VipleStream REVIEW-1111 (round 2): keep the list bounded. Every IDR appends a copy and nothing
                // trimmed it for the whole session; the whole list is also what gets written into one input buffer.
                if (spsBuffers.size() >= 8) { spsBuffers.clear(); }
                spsBuffers.add(naluBuffer);
                // §PERF-R3（2026-11-26）：記下這次的原始 SPS 與修補結果，下一個相同的 IDR 直接沿用
                // （spsBuffers 裡的陣列只會被讀出寫進輸入緩衝，不會被改，可以共用同一份）
                if (!needsBaselineSpsHack) {
                    lastRawSps = Arrays.copyOf(decodeUnitData, decodeUnitLength);
                    lastPatchedSps = naluBuffer;
                    lastSpsRfiActive = refFrameInvalidationActive;
                    lastSpsRefreshRate = refreshRate;
                }
                return MoonBridge.DR_OK;
            }
            else if (decodeUnitType == MoonBridge.BUFFER_TYPE_VPS) {
                // §REVIEW-1119：為什麼先看長度——負值會讓 new byte[len] 丟出沒人接的 NegativeArraySizeException。
                if (!decodeUnitBytesOk(decodeUnitData, decodeUnitLength)) {
                    return MoonBridge.DR_NEED_IDR;
                }
                numVpsIn++;

                // Batch this to submit together with other CSD per AOSP docs
                byte[] naluBuffer = new byte[decodeUnitLength];
                System.arraycopy(decodeUnitData, 0, naluBuffer, 0, decodeUnitLength);
                // VipleStream REVIEW-1111 (round 2): keep the list bounded. Every IDR appends a copy and nothing
                // trimmed it for the whole session; the whole list is also what gets written into one input buffer.
                if (vpsBuffers.size() >= 8) { vpsBuffers.clear(); }
                vpsBuffers.add(naluBuffer);
                return MoonBridge.DR_OK;
            }
            // Only the HEVC SPS hits this path (H.264 is handled above)
            else if (decodeUnitType == MoonBridge.BUFFER_TYPE_SPS) {
                // §REVIEW-1119：為什麼先看長度——同上，負長度或超過陣列都會在複製時丟出沒人接的例外。
                if (!decodeUnitBytesOk(decodeUnitData, decodeUnitLength)) {
                    return MoonBridge.DR_NEED_IDR;
                }
                numSpsIn++;

                // Batch this to submit together with other CSD per AOSP docs
                byte[] naluBuffer = new byte[decodeUnitLength];
                System.arraycopy(decodeUnitData, 0, naluBuffer, 0, decodeUnitLength);
                // VipleStream REVIEW-1111 (round 2): keep the list bounded. Every IDR appends a copy and nothing
                // trimmed it for the whole session; the whole list is also what gets written into one input buffer.
                if (spsBuffers.size() >= 8) { spsBuffers.clear(); }
                spsBuffers.add(naluBuffer);
                return MoonBridge.DR_OK;
            }
            else if (decodeUnitType == MoonBridge.BUFFER_TYPE_PPS) {
                // §REVIEW-1119：為什麼先看長度——同上，負長度或超過陣列都會在複製時丟出沒人接的例外。
                if (!decodeUnitBytesOk(decodeUnitData, decodeUnitLength)) {
                    return MoonBridge.DR_NEED_IDR;
                }
                numPpsIn++;

                // Batch this to submit together with other CSD per AOSP docs
                byte[] naluBuffer = new byte[decodeUnitLength];
                System.arraycopy(decodeUnitData, 0, naluBuffer, 0, decodeUnitLength);
                // VipleStream REVIEW-1111 (round 2): keep the list bounded. Every IDR appends a copy and nothing
                // trimmed it for the whole session; the whole list is also what gets written into one input buffer.
                if (ppsBuffers.size() >= 8) { ppsBuffers.clear(); }
                ppsBuffers.add(naluBuffer);
                return MoonBridge.DR_OK;
            }
            else if ((videoFormat & (MoonBridge.VIDEO_FORMAT_MASK_H264 | MoonBridge.VIDEO_FORMAT_MASK_H265)) != 0) {
                // If this is the first CSD blob or we aren't supporting fused IDR frames, we will
                // submit the CSD blob in a separate input buffer for each IDR frame.
                if (!submittedCsd || !fusedIdrFrame) {
                    if (!fetchNextInputBuffer()) {
                        return MoonBridge.DR_NEED_IDR;
                    }

                    // Submit all CSD when we receive the first non-CSD blob in an IDR frame
                    ensureCsdFits();
                    for (byte[] vpsBuffer : vpsBuffers) {
                        nextInputBuffer.put(vpsBuffer);
                    }
                    for (byte[] spsBuffer : spsBuffers) {
                        nextInputBuffer.put(spsBuffer);
                    }
                    for (byte[] ppsBuffer : ppsBuffers) {
                        nextInputBuffer.put(ppsBuffer);
                    }

                    if (!queueNextInputBuffer(0, MediaCodec.BUFFER_FLAG_CODEC_CONFIG)) {
                        return MoonBridge.DR_NEED_IDR;
                    }

                    // Remember that we already submitted CSD for this frame, so we don't do it
                    // again in the fused IDR case below.
                    csdSubmittedForThisFrame = true;

                    // Remember that we submitted CSD globally for this MediaCodec instance
                    submittedCsd = true;

                    if (needsBaselineSpsHack) {
                        needsBaselineSpsHack = false;

                        if (!replaySps()) {
                            return MoonBridge.DR_NEED_IDR;
                        }

                        LimeLog.info("SPS replay complete");
                    }
                }
            }
        }

        if (frameHostProcessingLatency != 0) {
            if (activeWindowVideoStats.minHostProcessingLatency != 0) {
                activeWindowVideoStats.minHostProcessingLatency = (char) Math.min(activeWindowVideoStats.minHostProcessingLatency, frameHostProcessingLatency);
            }
            else {
                activeWindowVideoStats.minHostProcessingLatency = frameHostProcessingLatency;
            }
            activeWindowVideoStats.framesWithHostProcessingLatency += 1;
        }
        activeWindowVideoStats.maxHostProcessingLatency = (char) Math.max(activeWindowVideoStats.maxHostProcessingLatency, frameHostProcessingLatency);
        activeWindowVideoStats.totalHostProcessingLatency += frameHostProcessingLatency;

        activeWindowVideoStats.totalFramesReceived++;
        activeWindowVideoStats.totalFrames++;

        if (!FRAME_RENDER_TIME_ONLY) {
            // Count time from first packet received to enqueue time as receive time
            // We will count DU queue time as part of decoding, because it is directly
            // caused by a slow decoder.
            activeWindowVideoStats.totalTimeMs += enqueueTimeMs - receiveTimeMs;
        }

        if (pyroWaveActive) {
            if (decodeUnitType != MoonBridge.BUFFER_TYPE_PICDATA) {
                return MoonBridge.DR_OK;
            }
            long startNs = System.nanoTime();
            int res = MoonBridge.pyroWaveDecodeAndRender(decodeUnitData, decodeUnitLength, frameType);
            long deltaUs = (System.nanoTime() - startNs) / 1000;
            if (deltaUs >= 0 && deltaUs < 1_000_000) {
                activeWindowVideoStats.decoderTimeUs += deltaUs;
                if (!USE_FRAME_RENDER_TIME) {
                    activeWindowVideoStats.totalTimeMs += deltaUs / 1000;
                }
            }
            if (res == MoonBridge.DR_OK) {
                numFramesIn++;
                numFramesOut++;
                activeWindowVideoStats.totalFramesRendered++;
            }
            return res;
        }

        // §REVIEW-1119：為什麼在這裡擋——負長度會讓下面的有號容量比較直接通過，put 才丟出沒人接的例外。
        // PyroWave 不讀這份 Java 陣列（長度可以大於陣列），所以要放在它 return 之後。
        if (!decodeUnitBytesOk(decodeUnitData, decodeUnitLength)) {
            return MoonBridge.DR_NEED_IDR;
        }

        if (!fetchNextInputBuffer()) {
            return MoonBridge.DR_NEED_IDR;
        }

        int codecFlags = 0;

        if (frameType == MoonBridge.FRAME_TYPE_IDR) {
            codecFlags |= MediaCodec.BUFFER_FLAG_SYNC_FRAME;

            // If we are using fused IDR frames, submit the CSD with each IDR frame
            if (fusedIdrFrame && !csdSubmittedForThisFrame) {
                ensureCsdFits();
                for (byte[] vpsBuffer : vpsBuffers) {
                    nextInputBuffer.put(vpsBuffer);
                }
                for (byte[] spsBuffer : spsBuffers) {
                    nextInputBuffer.put(spsBuffer);
                }
                for (byte[] ppsBuffer : ppsBuffers) {
                    nextInputBuffer.put(ppsBuffer);
                }
            }
        }

        // v1.2.150: PTS sourced from System.nanoTime()/1000 (microsecond
        // precision) instead of enqueueTimeMs * 1000. Old form lost any
        // sub-millisecond timing — combined with the dequeue-side
        // SystemClock.uptimeMillis() the decoder time average pinned to
        // 0 ms on fast hardware decoders. PTS is preserved verbatim by
        // MediaCodec and read back in BufferInfo.presentationTimeUs;
        // it's NOT used for releaseOutputBuffer renderTimestamp here, so
        // changing the source is safe.
        long timestampUs;
        if (vrSession) {
            // §QUEST-VR：對齊 vrframemeta.h，輸出端用 PTS 查回 0x81。加 1 會讓那次查詢落空。
            timestampUs = noteVrSubmit(frameNumber);
        }
        else {
            timestampUs = System.nanoTime() / 1000;
            if (timestampUs <= lastTimestampUs) {
                // We can't submit multiple buffers with the same timestamp
                // so bump it up by one before queuing
                timestampUs = lastTimestampUs + 1;
            }
            lastTimestampUs = timestampUs;
        }

        // §FLAT-FRUC-SRV：協商成立時，server 在每張影像 AU 的尾端接向量（H.264／HEVC 是 SEI，AV1 是 OBU_PADDING）。
        // 在把 AU 交給 MediaCodec 之前剝掉——縮短送進去的長度，不另外複製整張 AU。只有 PICDATA 尾端才有。
        // 沒協商、或主機從頭沒送就停補時，strip 立刻返回。解碼器本來就會跳過這兩種附加資料，剝失敗不會讓畫面解不出來。
        if (FlatMvStore.negotiated && decodeUnitType == MoonBridge.BUFFER_TYPE_PICDATA) {
            final int srvCodec = (videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H264) != 0 ? 0
                    : (videoFormat & MoonBridge.VIDEO_FORMAT_MASK_H265) != 0 ? 1
                    : (videoFormat & MoonBridge.VIDEO_FORMAT_MASK_AV1) != 0 ? 2 : -1;
            if (srvCodec >= 0) {
                decodeUnitLength = FlatMvStore.stripAccessUnit(decodeUnitData, decodeUnitLength, srvCodec, timestampUs,
                        frameNumber);
            }
        }

        numFramesIn++;

        try {
            if (decodeUnitLength > nextInputBuffer.limit() - nextInputBuffer.position()) {
                IllegalArgumentException exception = new IllegalArgumentException(
                        "Decode unit length "+decodeUnitLength+" too large for input buffer "+nextInputBuffer.limit());
                if (!reportedCrash) {
                    reportedCrash = true;
                    crashListener.notifyCrash(exception);
                }
                throw new RendererException(this, exception);
            }

            // Copy data from our buffer list into the input buffer
            nextInputBuffer.put(decodeUnitData, 0, decodeUnitLength);

            long submitTimeNs = System.nanoTime();
            if (!queueNextInputBuffer(timestampUs, codecFlags)) {
                return MoonBridge.DR_NEED_IDR;
            }

            onInputBufferQueued(timestampUs, recvTimeNs, submitTimeNs, frameHostProcessingLatency, frameNumber);

            return MoonBridge.DR_OK;
        } finally {
            // §REVIEW-1224 P8-3：畫面先交給解碼器，才解剛才剝下來的向量。交不出去的那幾條路也要解掉，
            // 繪製端才不會等一張永遠不會好的
            FlatMvStore.decodePending();
        }
    }

    // §REVIEW-1119：為什麼擋下——負長度或超過共用緩衝區的長度，arraycopy／put 會丟出沒人接的例外。
    private static boolean decodeUnitBytesOk(byte[] data, int length) {
        return data != null && length >= 0 && length <= data.length;
    }

    // §REVIEW-1119：為什麼先量——CSD 直接 put 進輸入緩衝區，放不下會丟出沒人接的 BufferOverflowException，
    // JNI 看到未處理例外會拆掉解碼執行緒。影格資料下面有檢查，這裡以前沒有。
    private void ensureCsdFits() {
        long total = 0;
        for (int i = 0, n = vpsBuffers.size(); i < n; i++) {
            total += vpsBuffers.get(i).length;
        }
        for (int i = 0, n = spsBuffers.size(); i < n; i++) {
            total += spsBuffers.get(i).length;
        }
        for (int i = 0, n = ppsBuffers.size(); i < n; i++) {
            total += ppsBuffers.get(i).length;
        }
        if (total > nextInputBuffer.remaining()) {
            IllegalArgumentException exception = new IllegalArgumentException(
                    "CSD length "+total+" too large for input buffer "+nextInputBuffer.limit());
            if (!reportedCrash) {
                reportedCrash = true;
                crashListener.notifyCrash(exception);
            }
            throw new RendererException(this, exception);
        }
    }

    private boolean replaySps() {
        if (!fetchNextInputBuffer()) {
            return false;
        }

        // Write the Annex B header
        nextInputBuffer.put(new byte[]{0x00, 0x00, 0x00, 0x01, 0x67});

        // Switch the H264 profile back to high
        savedSps.profileIdc = 100;

        // Patch the SPS constraint flags
        doProfileSpecificSpsPatching(savedSps);

        // The H264Utils.writeSPS function safely handles
        // Annex B NALUs (including NALUs with escape sequences)
        ByteBuffer escapedNalu = H264Utils.writeSPS(savedSps, 128);
        nextInputBuffer.put(escapedNalu);

        // No need for the SPS anymore
        savedSps = null;

        // Queue the new SPS
        return queueNextInputBuffer(0, MediaCodec.BUFFER_FLAG_CODEC_CONFIG);
    }

    @Override
    public int getCapabilities() {
        int capabilities = 0;

        // Request the optimal number of slices per frame for this decoder
        capabilities |= MoonBridge.CAPABILITY_SLICES_PER_FRAME(optimalSlicesPerFrame);

        // Enable reference frame invalidation on supported hardware
        if (refFrameInvalidationAvc) {
            capabilities |= MoonBridge.CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC;
        }
        if (refFrameInvalidationHevc) {
            capabilities |= MoonBridge.CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC;
        }
        if (refFrameInvalidationAv1) {
            capabilities |= MoonBridge.CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
        }

        // Enable direct submit on supported hardware
        // PyroWave 的 Vulkan 解碼＋present 會阻塞（acquire／submit／present），不能跑在
        // 收 RTP 的執行緒上，所以一律走 common-c 的 decode queue。
        if (directSubmit && prefs.videoFormat != PreferenceConfiguration.FormatOption.FORCE_PYROWAVE) {
            capabilities |= MoonBridge.CAPABILITY_DIRECT_SUBMIT;
        }

        return capabilities;
    }

    public int getAverageEndToEndLatency() {
        if (globalVideoStats.totalFramesReceived == 0) {
            return 0;
        }
        return (int)(globalVideoStats.totalTimeMs / globalVideoStats.totalFramesReceived);
    }

    public int getAverageDecoderLatency() {
        if (globalVideoStats.totalFramesReceived == 0) {
            return 0;
        }
        // v1.2.150: decoderTimeUs is microseconds; this method returns ms.
        return (int)(globalVideoStats.decoderTimeUs / 1000 / globalVideoStats.totalFramesReceived);
    }

    static class DecoderHungException extends RuntimeException {
        private int hangTimeMs;

        DecoderHungException(int hangTimeMs) {
            this.hangTimeMs = hangTimeMs;
        }

        public String toString() {
            String str = "";

            str += "Hang time: "+hangTimeMs+" ms"+ RendererException.DELIMITER;
            str += super.toString();

            return str;
        }
    }

    static class RendererException extends RuntimeException {
        private static final long serialVersionUID = 8985937536997012406L;
        protected static final String DELIMITER = BuildConfig.DEBUG ? "\n" : " | ";

        private String text;

        RendererException(MediaCodecDecoderRenderer renderer, Exception e) {
            this.text = generateText(renderer, e);
        }

        public String toString() {
            return text;
        }

        private String generateText(MediaCodecDecoderRenderer renderer, Exception originalException) {
            String str;

            if (renderer.numVpsIn == 0 && renderer.numSpsIn == 0 && renderer.numPpsIn == 0) {
                str = "PreSPSError";
            }
            else if (renderer.numSpsIn > 0 && renderer.numPpsIn == 0) {
                str = "PrePPSError";
            }
            else if (renderer.numPpsIn > 0 && renderer.numFramesIn == 0) {
                str = "PreIFrameError";
            }
            else if (renderer.numFramesIn > 0 && renderer.outputFormat == null) {
                str = "PreOutputConfigError";
            }
            else if (renderer.outputFormat != null && renderer.numFramesOut == 0) {
                str = "PreOutputError";
            }
            else if (renderer.numFramesOut <= renderer.refreshRate * 30) {
                str = "EarlyOutputError";
            }
            else {
                str = "ErrorWhileStreaming";
            }

            str += "Format: "+String.format("%x", renderer.videoFormat)+DELIMITER;
            str += "AVC Decoder: "+((renderer.avcDecoder != null) ? renderer.avcDecoder.getName():"(none)")+DELIMITER;
            str += "HEVC Decoder: "+((renderer.hevcDecoder != null) ? renderer.hevcDecoder.getName():"(none)")+DELIMITER;
            str += "AV1 Decoder: "+((renderer.av1Decoder != null) ? renderer.av1Decoder.getName():"(none)")+DELIMITER;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP && renderer.avcDecoder != null) {
                try {
                    Range<Integer> avcWidthRange = renderer.avcDecoder.getCapabilitiesForType("video/avc").getVideoCapabilities().getSupportedWidths();
                    str += "AVC supported width range: "+avcWidthRange+DELIMITER;
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                        try {
                            Range<Double> avcFpsRange = renderer.avcDecoder.getCapabilitiesForType("video/avc").getVideoCapabilities().getAchievableFrameRatesFor(renderer.initialWidth, renderer.initialHeight);
                            str += "AVC achievable FPS range: "+avcFpsRange+DELIMITER;
                        } catch (IllegalArgumentException e) {
                            str += "AVC achievable FPS range: UNSUPPORTED!"+DELIMITER;
                        }
                    }
                } catch (RuntimeException e) {
                    str += "AVC capabilities unavailable: "+e.getMessage()+DELIMITER;
                }
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP && renderer.hevcDecoder != null) {
                try {
                    Range<Integer> hevcWidthRange = renderer.hevcDecoder.getCapabilitiesForType("video/hevc").getVideoCapabilities().getSupportedWidths();
                    str += "HEVC supported width range: "+hevcWidthRange+DELIMITER;
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                        try {
                            Range<Double> hevcFpsRange = renderer.hevcDecoder.getCapabilitiesForType("video/hevc").getVideoCapabilities().getAchievableFrameRatesFor(renderer.initialWidth, renderer.initialHeight);
                            str += "HEVC achievable FPS range: " + hevcFpsRange + DELIMITER;
                        } catch (IllegalArgumentException e) {
                            str += "HEVC achievable FPS range: UNSUPPORTED!"+DELIMITER;
                        }
                    }
                } catch (RuntimeException e) {
                    str += "HEVC capabilities unavailable: "+e.getMessage()+DELIMITER;
                }
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP && renderer.av1Decoder != null) {
                try {
                    Range<Integer> av1WidthRange = renderer.av1Decoder.getCapabilitiesForType("video/av01").getVideoCapabilities().getSupportedWidths();
                    str += "AV1 supported width range: "+av1WidthRange+DELIMITER;
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                        try {
                            Range<Double> av1FpsRange = renderer.av1Decoder.getCapabilitiesForType("video/av01").getVideoCapabilities().getAchievableFrameRatesFor(renderer.initialWidth, renderer.initialHeight);
                            str += "AV1 achievable FPS range: " + av1FpsRange + DELIMITER;
                        } catch (IllegalArgumentException e) {
                            str += "AV1 achievable FPS range: UNSUPPORTED!"+DELIMITER;
                        }
                    }
                } catch (RuntimeException e) {
                    str += "AV1 capabilities unavailable: "+e.getMessage()+DELIMITER;
                }
            }
            str += "Configured format: "+renderer.configuredFormat+DELIMITER;
            str += "Input format: "+renderer.inputFormat+DELIMITER;
            str += "Output format: "+renderer.outputFormat+DELIMITER;
            str += "Adaptive playback: "+renderer.adaptivePlayback+DELIMITER;
            str += "GL Renderer: "+renderer.glRenderer+DELIMITER;
            //str += "Build fingerprint: "+Build.FINGERPRINT+DELIMITER;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                str += "SOC: "+Build.SOC_MANUFACTURER+" - "+Build.SOC_MODEL+DELIMITER;
                str += "Performance class: "+Build.VERSION.MEDIA_PERFORMANCE_CLASS+DELIMITER;
                /*str += "Vendor params: ";
                List<String> params = renderer.videoDecoder.getSupportedVendorParameters();
                if (params.isEmpty()) {
                    str += "NONE";
                }
                else {
                    for (String param : params) {
                        str += param + " ";
                    }
                }
                str += DELIMITER;*/
            }
            str += "Consecutive crashes: "+renderer.consecutiveCrashCount+DELIMITER;
            str += "RFI active: "+renderer.refFrameInvalidationActive+DELIMITER;
            str += "Using modern SPS patching: "+(Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)+DELIMITER;
            str += "Fused IDR frames: "+renderer.fusedIdrFrame+DELIMITER;
            str += "Video dimensions: "+renderer.initialWidth+"x"+renderer.initialHeight+DELIMITER;
            str += "FPS target: "+renderer.refreshRate+DELIMITER;
            str += "Bitrate: "+renderer.prefs.bitrate+" Kbps"+DELIMITER;
            str += "CSD stats: "+renderer.numVpsIn+", "+renderer.numSpsIn+", "+renderer.numPpsIn+DELIMITER;
            str += "Frames in-out: "+renderer.numFramesIn+", "+renderer.numFramesOut+DELIMITER;
            str += "Total frames received: "+renderer.globalVideoStats.totalFramesReceived+DELIMITER;
            str += "Total frames rendered: "+renderer.globalVideoStats.totalFramesRendered+DELIMITER;
            str += "Frame losses: "+renderer.globalVideoStats.framesLost+" in "+renderer.globalVideoStats.frameLossEvents+" loss events"+DELIMITER;
            str += "Average end-to-end client latency: "+renderer.getAverageEndToEndLatency()+"ms"+DELIMITER;
            str += "Average hardware decoder latency: "+renderer.getAverageDecoderLatency()+"ms"+DELIMITER;
            str += "Frame pacing mode: "+renderer.prefs.framePacing+DELIMITER;

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                if (originalException instanceof CodecException) {
                    CodecException ce = (CodecException) originalException;

                    str += "Diagnostic Info: "+ce.getDiagnosticInfo()+DELIMITER;
                    str += "Recoverable: "+ce.isRecoverable()+DELIMITER;
                    str += "Transient: "+ce.isTransient()+DELIMITER;

                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                        str += "Codec Error Code: "+ce.getErrorCode()+DELIMITER;
                    }
                }
            }

            str += originalException.toString();

            return str;
        }
    }
}
