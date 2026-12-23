package com.limelight.binding.video;

import android.content.Context;
import android.graphics.SurfaceTexture;
import android.opengl.*;
import android.util.Log;
import android.view.Surface;

import com.limelight.nvstream.jni.MoonBridge;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * VipleStream: FRUC Frame Interpolation via OpenGL ES 3.1 compute shaders.
 * Intercepts MediaCodec output via SurfaceTexture, runs motion estimation + warping,
 * and renders interpolated + real frames to the display surface.
 */
public class FrucRenderer implements IFrucBackend {
    private static final String TAG = "FRUC";
    private static final String BACKEND = "gles";
    private static final int BLOCK_SIZE = 64; // Full-res block size

    @Override public String backendName() { return BACKEND; }
    @Override public boolean isServerAssistedActive() { return serverAssistedActive; }
    @Override public boolean isShowingStill() { return stillGate.recentlySkipped(System.nanoTime()); }
    private static final int DOWNSCALE = 8;

    // Quality presets: 0=Quality, 1=Balanced, 2=Performance
    public static final int QUALITY_QUALITY = 0;
    public static final int QUALITY_BALANCED = 1;
    public static final int QUALITY_PERFORMANCE = 2;
    private int qualityLevel = QUALITY_BALANCED;

    private final Context context;
    private int width, height;

    // EGL
    private EGLDisplay eglDisplay;
    private EGLContext eglContext;
    private EGLSurface eglSurface;
    private android.opengl.EGLConfig eglConfig;
    // §FRUC-ANDROID-PRESENTER：送上螢幕移到另一條執行緒；這條執行緒改用離屏 surface，視窗歸 presenter 用
    private EGLSurface offscreenSurface;
    private FrucPresenter presenter;
    private FrucTexturePool texPool;
    // §ASPECT-1610：blitToScreen 每幀查顯示 Surface 尺寸用（避免每幀配置陣列）；尺寸變了才印一行 log
    private final int[] eglSizeQuery = new int[2];
    private int lastBlitW = -1, lastBlitH = -1;

    // Input from MediaCodec
    private int oesTextureId;
    private SurfaceTexture surfaceTexture;
    private Surface inputSurface;
    // §PERF-1113：「影像到了」的通知改在專用執行緒收。建立 SurfaceTexture 的執行緒沒有 Looper 時，
    // 不帶 Handler 的 listener 會被丟到主執行緒；主執行緒忙（觸控、虛擬手把重繪、浮層）時每一幀都要
    // 多等，等超過 50 ms 那一幀就不顯示。
    private android.os.HandlerThread frameAvailThread;

    // GL textures
    private int prevFrameTex, currFrameTex;
    private int motionFieldTex;
    private int prevMotionFieldTex;  // VipleStream v17: temporal smoothing
    // VipleStream v1.1.136: median-filtered MV field. Warp reads
    // this one, not the raw motionFieldTex. Median CS runs between
    // motion estimation and warp to kill 1-block outliers that
    // would otherwise bleed into static neighbours via warp's
    // bilinear MV sampling.
    private int filteredMotionFieldTex;
    private int interpFrameTex;
    // §FRUC-SRV-3X：三倍時第二張補幀輸出（t=2/3）；與 interpFrameTex 成對建立／釋放。
    private int interpFrameTex2;

    // Shaders
    private int oesToRgbaProgram;
    private int[] motionEstPrograms = new int[3];  // [0]=quality [1]=balanced [2]=performance
    private int[] warpPrograms = new int[3];
    private int motionEstProgram;  // alias for active quality
    private int warpProgram;       // alias for active quality
    private int mvMedianProgram;   // v1.1.136: 3x3 median on the MV field
    private int blitProgram;

    // §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀——不跑 ME/median，只照 server 送來的向量位移＋混合。
    private int srvWarpProgram;
    private int srvU_FrameW, srvU_FrameH, srvU_GridW, srvU_GridH, srvU_GridCell, srvU_T, srvU_Sigma, srvU_Mode;
    private int srvWarpMode = 0;            // 0＝照向量內插、2＝低信心，重複上一張
    private boolean srvLowConf = false;
    private boolean srvFieldBroken = false;
    private final FrucStillGate stillGate = new FrucStillGate();
    private boolean srvStill = false;       // 補幀那幾格跟螢幕上的一樣，不必算也不必送
    private int srvTimerQuery = 0;
    private boolean srvTimerSupported = false;
    private boolean srvTimerPending = false;
    private int srvTimerMisses = 0;
    private int srvTimerZeros = 0;
    private boolean srvTimerBeginChecked = false;
    private boolean srvTimerRawLogged = false;
    private static final int GL_TIME_ELAPSED_EXT = 0x88BF;
    private static final int GL_QUERY_RESULT_AVAILABLE = 0x8867;
    private static final int GL_QUERY_RESULT = 0x8866;
    private static final int GL_GPU_DISJOINT_EXT = 0x8FBB;
    private int srvFieldTex = 0;
    private int srvFieldTexW = 0, srvFieldTexH = 0;
    private int srvZeroTex = 0;                 // 固定的 1×1 零向量（沒有向量、靜止時用）
    private int srvFieldInUse = 0;              // 這一張補幀要讀的是上面哪一張
    private int srvFieldW = 1, srvFieldH = 1;   // 這一張的向量網格尺寸
    private float srvGridCell = 16.0f;          // 這一張的每格輸出像素（x）
    private float srvGridCellY = 16.0f;         // §REVIEW-1203 #4：每格輸出像素（y），兩軸比例可能不同
    private boolean srvUseVector = false;       // 這一張有沒有用到 server 向量
    private boolean srvHaveLast = false;        // 上一張取到的向量序號（連續性判斷）
    private long srvLastSeq = 0;
    private boolean haveFrameSeq = false;       // 上一張畫面的主機幀號；停補時也照記
    private long lastFrameSeq = 0;
    private FloatBuffer srvFieldBuf;
    private float[] srvFieldArr = new float[0];
    // 畫面貼圖相對 server 擷取座標是否上下顛倒。預設 false；實機若看到垂直方向反了改成 true
    // （上傳向量時把 y 反向、列順序反轉）。詳見 fruc_srv_warp.comp 檔頭。
    private static final boolean SRV_FIELD_FLIP_Y = false;

    // §FRUC-SRV-3X：主機協力三倍狀態（規則在 FrucSrvTriple，跟桌面版 frucsrvtriple.h 一致）。
    // srvTripleSession：這一場 /launch 原本就向主機要 1/3 幀率（Game 用 activeRatioForUiFps 決定）。
    // srvOutputFps：畫面目標輸出幀率（停補時請主機改送的全幀）。
    private boolean srvTripleSession = false;
    private int srvOutputFps = 0;
    private boolean srvTripleDowngraded = false;   // 動態降級成兩倍；主機改送 1/2（§FRUC-3X-HOSTFPS）
    private final FrucSrvTriple.ReturnSettle srvReturnSettle = new FrucSrvTriple.ReturnSettle();
    private int paceSourceFps = 0;                // ＞0＝主機還沒換到新幀率，節拍照這個舊幀率走
    private int srvHostRatio = 3;                  // 主機目前送目標幀率的幾分之一（3、2，或停補後的 1）
    private FrucSrvTriple.WarpPlan srvPlan = new FrucSrvTriple.WarpPlan();
    private int srvTimerPasses = 1;                // timer query 那一筆對應的補幀張數
    private static final long UNMEASURED_READY_NS = 7_000_000L;  // 還沒量到補一張要多久之前的估計值
    private int presentStarved = 0;
    private long presentDeadlineNs = 0;            // §FRUC-ANDROID-LEAD：系統要在顯示前多久拿到影像
    private double srvPassMsAvg = 0.0;             // 補一張的平均 GPU 時間（毫秒）
    private int srvTripleReturns = 0;              // 降級後升回三倍的次數（上限 kMaxTripleReturns）
    private HostFpsListener hostFpsListener;
    private StopListener stopListener;
    private int srvRequestedHostFps = 0;           // 上次請主機改送的幀率（避免重複送 requestFpsChange）
    private int presentRatio = 2;                  // 目前呈現的實際倍率（2 或 3；停補後 1）
    private static final int SRV_WARP_RING = 60;
    private final double[] srvWarpMsRing = new double[SRV_WARP_RING];
    private int srvWarpMsRingIdx = 0;
    private int srvWarpMsRingFilled = 0;
    private final FrucSrvTriple.DowngradeState srvDowngradeState = new FrucSrvTriple.DowngradeState();
    private long srvLastDowngradeMs = 0;
    private int srvFramesBelowIdle = 0;
    private static final int SRV_UPGRADE_FRAMES = 300;
    private static final int SRV_UPGRADE_SAMPLES_STALL = 40;  // glFinish 取樣每 8 幀才一筆，40 筆約等於 300 幀
    /** 開場這段時間不判斷降級：GPU 剛開始有負載、還沒升頻，量到的時間偏長（Pixel 5 前 10 秒 12.1 ms，之後 9.3 ms）。 */
    private static final long SRV_SETTLE_MS = 8000L;
    private long srvFirstSampleMs = 0;
    private boolean srvSettled = false;
    private static final long SRV_COOLDOWN_MS = 30000L;
    private static final int SRV_IDLE_FRAMES = 600;

    // Cached uniform / attribute locations.
    // glGetUniformLocation does a string→int hash on every call; with the
    // double-swap pattern we used to do ~28 lookups per input frame at
    // ~45fps. Cache once after each program is linked, then reuse the int.
    private int oesU_TexMatrix, oesA_Position, oesA_TexCoord;
    private int blitU_TexMatrix, blitA_Position, blitA_TexCoord;
    private int mvmU_FrameW, mvmU_FrameH;
    private int[] meU_FrameW = new int[3];
    private int[] meU_FrameH = new int[3];
    private int[] meU_BlockSize = new int[3];
    private int[] warpU_FrameW = new int[3];
    private int[] warpU_FrameH = new int[3];
    private int[] warpU_MvBlockSize = new int[3];
    private int[] warpU_BlendFactor = new int[3];

    // FBO for OES→RGBA conversion
    private int conversionFbo;

    // Fullscreen quad
    private FloatBuffer quadVertices;

    // SurfaceTexture transform matrix
    private final float[] stMatrix = new float[16];
    private static final float[] IDENTITY_MATRIX = {
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
    };

    private int frameCount = 0;
    private int interpolatedCount = 0;
    private boolean initialized = false;
    private final AtomicBoolean frameAvailable = new AtomicBoolean(false);
    private final Object frameSyncLock = new Object();
    private java.io.PrintWriter logWriter;

    // §B-DUMP-ANDROID: optional cross-platform frame dump for cross-
    // checking interp quality with the PC engines via the same Python
    // analysis scripts. Null unless `debug.viplestream.frucdump.dir`
    // is set; see FrucDumpWriter for activation + output schema.
    private FrucDumpWriter frucDump;

    // FPS tracking
    private long fpsWindowStart = 0;
    private int fpsWindowPresents = 0;
    private float currentOutputFps = 0;

    // VipleStream §I.A1 spike: nominal vsync period for eglPresentationTimeANDROID
    // hints. Hardcoded ~90Hz target; refined per device in setVsyncPeriodNs().
    // The spike question is whether feeding the compositor explicit per-buffer
    // presentation times lets it schedule the dual swap without dropping the
    // interpolated frame, OR at least reduces the V-sync block penalty.
    private volatile long vsyncPeriodNs = 11_111_111L;  // 1e9 / 90（§DISP-RATE-WATCH：串流中可能被別的執行緒改）

    // §FRUC-RATE：向主機要的幀率（輸出是它的兩倍）。0＝不知道，節拍沿用面板最高更新率。
    private volatile int sourceFps = 0;
    // §FRUC-RATE：每 300 張印一次串流中的實際更新率；低於輸出時多印一行警告（只印一次）。
    private android.view.Display display;
    private boolean slowDisplayLogged = false;

    // VipleStream v17: frame gap detection + connection quality
    private long lastRenderTimeMs = 0;
    private int renderFrameCount = 0;
    private volatile boolean connectionPoor = false;  // set by Game.java

    // §D3：呈現節拍（平滑時鐘）＋來源到達間隔量測。每幀不配置物件。
    private final FrucPresentPacer presentPacer = new FrucPresentPacer();
    private boolean paceResetRequested = true;
    private int paceWidth = -1, paceHeight = -1;
    // §D3：overlay 標示用——正在用主機的向量補（還在等第一張向量、或已經停補時為 false）。
    private volatile boolean serverAssistedActive = false;

    public FrucRenderer(Context context) {
        this.context = context;
        // §REVIEW-1127 android #15：原本無條件寫到公開的 Downloads（別的 App 讀得到；同名檔被別的
        // App 佔住時 Android 11+ 開檔失敗、整份 log 消失）。改寫到 App 專屬的外部目錄
        // （Android/data/<pkg>/files/，adb pull 仍可取得）；同樣的內容也已經進 logcat。
        try {
            java.io.File logDir = context.getExternalFilesDir(null);
            if (logDir != null) {
                java.io.File logFile = new java.io.File(logDir, "fruc_log.txt");
                logWriter = new java.io.PrintWriter(new java.io.FileWriter(logFile, false));
                logWriter.println("FRUC log started: " + new java.util.Date());
                logWriter.flush();
                Log.i(TAG, "FRUC log: " + logFile.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.w(TAG, "Could not create FRUC log file: " + e.getMessage());
        }
    }

    @Override public int getInterpolatedCount() { return interpolatedCount; }
    @Override public float getOutputFps() { return currentOutputFps; }
    @Override public void setConnectionPoor(boolean poor) { this.connectionPoor = poor; }
    @Override public void setQualityLevel(int level) { this.qualityLevel = Math.max(0, Math.min(2, level)); }

    /** §FRUC-RATE：主機的出幀率，要在 initialize() 之前設。 */
    public void setSourceFrameRate(int fps) { this.sourceFps = Math.max(0, fps); }

    /**
     * §FRUC-SRV-3X：Game 決定這一場向主機要的倍率後，在 initialize() 之前設定。
     * tripleSession＝這一場原本以三倍起算（主機送 1/3 幀率）；outputFps＝畫面目標輸出幀率。
     */
    public void configureSrvTriple(boolean tripleSession, int outputFps) {
        this.srvTripleSession = tripleSession;
        this.srvOutputFps = Math.max(0, outputFps);
        // 補幀中途重建時主機可能已改送 1/2，那就從兩倍接著跑，不可以又當成三倍（輸出會變成 180）
        final int hostRatio = FrucSrvTriple.hostRatioFor(this.srvOutputFps, sourceFps);
        this.srvHostRatio = tripleSession ? hostRatio : Math.min(2, hostRatio);
        this.srvTripleDowngraded = tripleSession && srvHostRatio != 3;
        this.srvLastDowngradeMs = srvTripleDowngraded ? android.os.SystemClock.uptimeMillis() : 0;
        this.srvRequestedHostFps = sourceFps;
        this.presentRatio = srvHostRatio;
        if (tripleSession) {
            Log.i(TAG, "[VIPLE-FRUC-SRV] triple session configured (ratio=" + this.presentRatio + "x, output "
                    + this.srvOutputFps + " fps)");
        }
    }

    /** §FRUC-3X-HOSTFPS：在 initialize() 之前設。 */
    public void setHostFpsListener(HostFpsListener listener) {
        this.hostFpsListener = listener;
    }

    /** 在 initialize() 之前設。 */
    public void setStopListener(StopListener listener) {
        this.stopListener = listener;
    }

    /** 依實際倍率更新輸出每幀間隔（eglPresentationTimeANDROID 用）。 */
    private void updateVsyncPeriodForRatio(int ratio) {
        final int newRatio = ratio >= 1 ? ratio : 2;
        final int src = paceSourceFps > 0 ? paceSourceFps : sourceFps;
        final long newPeriodNs = src > 0
                ? 1_000_000_000L / ((long) newRatio * src)
                : vsyncPeriodNs;
        if (newRatio != presentRatio || newPeriodNs != vsyncPeriodNs) {
            // §D3：解析度或幀率／倍率改變時重設節拍。
            paceResetRequested = true;
        }
        presentRatio = newRatio;
        vsyncPeriodNs = newPeriodNs;
    }

    /** §DISP-RATE-WATCH：串流中主機幀率改了，補幀輸出的節拍跟著改（輸出＝主機幀率×實際倍率）。 */
    @Override
    public void onSourceFrameRateChanged(int fps) {
        if (fps <= 0) {
            return;
        }
        this.sourceFps = fps;
        srvReturnSettle.begin(0, 0, 0L);
        paceSourceFps = 0;
        // 主機送的是目標的 1/3、1/2 或（停補後）全部，輸出目標照目前的倍率算
        srvOutputFps = fps * srvHostRatio;
        srvRequestedHostFps = fps;
        FlatMvStore.onHostRateChanged();
        updateVsyncPeriodForRatio(presentRatio);
        this.slowDisplayLogged = false;
        Log.i(TAG, "[VIPLE-REFRESH] output now " + (presentRatio * fps) + " fps (host " + fps
                + "): present period " + vsyncPeriodNs + "ns");
    }

    /**
     * §I.A1 spike: derive the per-vsync period from the Context's default
     * Display so the eglPresentationTimeANDROID hint between the dual
     * interp+real swap is exactly one vsync apart. Falls back to the 90Hz
     * default if anything goes wrong — the compositor always rounds to the
     * nearest vsync, so a wrong value here just degrades the hint, not
     * crashes anything.
     *
     * Don't try to read this from MediaCodecDecoderRenderer.refreshRate:
     * that field is the stream/redraw rate (e.g. 22 for FRUC requesting
     * 45fps from server), not the Display's actual refresh.
     *
     * §FRUC-RATE（2026-12-04）：呼叫端用 setSourceFrameRate() 交了主機幀率時，節拍改用它的兩倍
     * （補幀的輸出幀），不是面板更新率；沒交才照上面用面板最高更新率。原因見下面 sourceFps 那段。
     */
    private void initVsyncPeriod() {
        try {
            android.view.WindowManager wm = (android.view.WindowManager)
                context.getSystemService(android.content.Context.WINDOW_SERVICE);
            if (wm != null) {
                android.view.Display d = wm.getDefaultDisplay();
                if (d != null) {
                    // Pixel 5 / Adreno 620 / LineageOS 22.1 puzzle: the
                    // panel runs at 90Hz under "smooth display" (and SF
                    // dumpsys confirms a frameRateOverride to 90 on our
                    // uid) but Display.getRefreshRate() and
                    // Display.getMode().getRefreshRate() both report 60.
                    // Walking getSupportedRefreshRates() and picking the
                    // max is the only reliable way to land on 90 on this
                    // device. If max == base mode, behaviour is the same
                    // as before this fix.
                    float hz = 0f;
                    float[] supported = d.getSupportedRefreshRates();
                    if (supported != null) {
                        for (float r : supported) if (r > hz) hz = r;
                    }
                    if (hz < 1f) {
                        android.view.Display.Mode mode = d.getMode();
                        hz = (mode != null) ? mode.getRefreshRate() : d.getRefreshRate();
                    }
                    display = d;
                    refreshPresentDeadline();
                    if (sourceFps > 0) {
                        // §FRUC-RATE：真影像排在補出來那張的下一個「輸出幀」，不是面板最高更新率的下一格。
                        // 指定了呈現時間的影像不受「一個 vsync 只收一張」的背壓限制（SurfaceFlinger 只對沒指定時間的
                        // 交易套用），兩張落在同一個 vsync 時，先到的補幀影像會被真影像取代。舊算法在主機 30 fps、
                        // 面板 60 Hz（Pixel 5 設 60）時用 90 Hz 的 11.1 ms，約三分之一的相位整段丟掉補幀影像；
                        // 120 Hz 面板則是補幀影像只停 8.3 ms、真影像停 25 ms。主機 45 fps 配 90 Hz 時兩種算法相同。
                        // §FRUC-SRV-3X：輸出間隔＝主機幀間隔 ÷ 實際倍率（兩倍 1/2、三倍 1/3）。
                        updateVsyncPeriodForRatio(presentRatio);
                        Log.i(TAG, "[VIPLE-REFRESH] interpolation output " + (presentRatio * sourceFps)
                                + " fps (host " + sourceFps
                                + "): present period " + vsyncPeriodNs + "ns; display now " + d.getRefreshRate()
                                + " Hz, panel max " + hz + " Hz");
                        return;
                    }
                    if (hz > 1f) {
                        this.vsyncPeriodNs = (long)(1_000_000_000.0 / hz);
                        Log.i(TAG, "vsync period set to " + vsyncPeriodNs + "ns (display=" + hz + "Hz, picked max from supported)");
                        return;
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "failed to read display refresh rate: " + t);
        }
        Log.i(TAG, "vsync period stays at default " + vsyncPeriodNs + "ns (90Hz)");
    }

    /**
     * Initialize the FRUC pipeline. Must be called from the GL thread.
     * @param displaySurface The Surface to render to (from SurfaceHolder)
     * @param w Video width
     * @param h Video height
     * @return The Surface that MediaCodec should output to
     */
    // §REVIEW-1215 R037：不修——initialize() 結束時 EGL context 仍綁在呼叫執行緒；現有裝置上每幀路徑重新綁定可用，放掉的時機要實機驗。
    @Override
    public Surface initialize(Surface displaySurface, int w, int h) {
        this.width = w;
        this.height = h;
        if (paceWidth != w || paceHeight != h) {
            paceWidth = w;
            paceHeight = h;
            paceResetRequested = true;
        }

        try {
            initEGL(displaySurface);
            initTextures();
            initShaders();
            initQuad();
            initVsyncPeriod();
            initPresenter();

            initialized = true;
            String msg = "FRUC initialized: " + w + "x" + h + " (GLES 3.1 compute)";
            Log.i(TAG, msg);
            logToFile(msg);
            logToFile("GL_RENDERER: " + GLES31.glGetString(GLES31.GL_RENDERER));
            logToFile("GL_VERSION: " + GLES31.glGetString(GLES31.GL_VERSION));

            // §B-DUMP-ANDROID: stand up the dump writer if the property
            // is set. Returns null when disabled — zero overhead path.
            int mvW = w / BLOCK_SIZE;
            int mvH = h / BLOCK_SIZE;
            frucDump = FrucDumpWriter.tryCreate(context, w, h, mvW, mvH,
                                                qualityLevel, vsyncPeriodNs);
            if (frucDump != null) {
                frucDump.initGlResources();
                logToFile("§B-DUMP active: " + frucDump.describe());
            }
        } catch (Exception e) {
            String msg = "FRUC init failed: " + e.getMessage();
            Log.e(TAG, msg, e);
            logToFile("INIT FAILED: " + msg);
            if (e.getCause() != null) logToFile("  Cause: " + e.getCause().getMessage());
            destroy();
            return null;
        }

        return inputSurface;
    }

    private void initEGL(Surface displaySurface) {
        eglDisplay = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        int[] version = new int[2];
        EGL14.eglInitialize(eglDisplay, version, 0, version, 1);

        int[] configAttribs = {
            EGL14.EGL_RED_SIZE, 8,
            EGL14.EGL_GREEN_SIZE, 8,
            EGL14.EGL_BLUE_SIZE, 8,
            EGL14.EGL_ALPHA_SIZE, 8,
            EGL14.EGL_RENDERABLE_TYPE, EGLExt.EGL_OPENGL_ES3_BIT_KHR,
            EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT | EGL14.EGL_PBUFFER_BIT,
            EGL14.EGL_NONE
        };
        EGLConfig[] configs = new EGLConfig[1];
        int[] numConfigs = new int[1];
        EGL14.eglChooseConfig(eglDisplay, configAttribs, 0, configs, 0, 1, numConfigs, 0);
        if (numConfigs[0] == 0) {
            // 沒有同時支援離屏的設定：只求視窗，initPresenter 建不起離屏 surface 就退回單執行緒
            configAttribs[configAttribs.length - 2] = EGL14.EGL_WINDOW_BIT;
            EGL14.eglChooseConfig(eglDisplay, configAttribs, 0, configs, 0, 1, numConfigs, 0);
        }

        int[] contextAttribs = { EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE };
        eglContext = EGL14.eglCreateContext(eglDisplay, configs[0], EGL14.EGL_NO_CONTEXT, contextAttribs, 0);

        int[] surfaceAttribs = { EGL14.EGL_NONE };
        eglConfig = configs[0];
        eglSurface = EGL14.eglCreateWindowSurface(eglDisplay, configs[0], displaySurface, surfaceAttribs, 0);

        EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext);

        // Force V-sync: each eglSwapBuffers blocks until the frame is displayed.
        // Critical for FRUC 2x: without this, both presents queue instantly
        // and the buffer queue discards the interpolated frame.
        EGL14.eglSwapInterval(eglDisplay, 1);
    }

    /** §FRUC-ANDROID-PRESENTER：任何一步失敗就照舊在同一條執行緒送出。 */
    private void initPresenter() {
        final int[] pbufferAttribs = {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE};
        offscreenSurface = EGL14.eglCreatePbufferSurface(eglDisplay, eglConfig, pbufferAttribs, 0);
        if (offscreenSurface == null || offscreenSurface == EGL14.EGL_NO_SURFACE
                || !EGL14.eglMakeCurrent(eglDisplay, offscreenSurface, offscreenSurface, eglContext)) {
            Log.w(TAG, "[VIPLE-FRUC-PRESENT] no offscreen surface (0x" + Integer.toHexString(EGL14.eglGetError())
                    + "): presenting on the interpolation thread");
            dropOffscreenSurface();
            return;
        }
        // 一組在算（上一張、這一張、補幀），其餘在等著顯示
        final int extra = (srvTripleSession ? 5 : 3) - ((long) width * height > 2560L * 1600L ? 1 : 0);
        final int[] ids = new int[4 + extra];
        ids[0] = prevFrameTex;
        ids[1] = currFrameTex;
        ids[2] = interpFrameTex;
        ids[3] = interpFrameTex2;
        for (int i = 4; i < ids.length; i++) {
            ids[i] = createRgbaTexture(width, height);
        }
        texPool = new FrucTexturePool(ids);
        GLES31.glFinish();  // 貼圖與 program 都建好了，另一個 context 才看得到
        presenter = new FrucPresenter(eglDisplay, eglConfig, eglContext, eglSurface, texPool,
                blitProgram, blitU_TexMatrix, blitA_Position, blitA_TexCoord, width, height);
        presenter.setPresentDeadline(presentDeadlineNs);
        if (!presenter.start()) {
            Log.w(TAG, "[VIPLE-FRUC-PRESENT] present thread unavailable: presenting on the interpolation thread");
            presenter.stop();
            presenter = null;
            texPool = null;
            EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext);
            dropOffscreenSurface();
            return;
        }
        prevFrameTex = texPool.acquire(0);
        currFrameTex = 0;
        interpFrameTex = 0;
        interpFrameTex2 = 0;
        Log.i(TAG, "[VIPLE-FRUC-PRESENT] separate present thread active (" + ids.length + " textures, "
                + (presenter.isHighPriority() ? "high" : "normal") + " GPU priority)");
    }

    private void dropOffscreenSurface() {
        if (offscreenSurface != null && offscreenSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext);
            EGL14.eglDestroySurface(eglDisplay, offscreenSurface);
        }
        offscreenSurface = null;
    }

    /** 這條執行緒目前該綁的 surface。 */
    private EGLSurface drawSurface() {
        return presenter != null ? offscreenSurface : eglSurface;
    }

    /** 拿一張可以寫的貼圖；顯示端最後一次讀它的指令還沒做完時，讓 GPU 先等。0＝一直沒有空的。 */
    private int acquireTexture() {
        final int tex = texPool.acquire(100);
        if (tex != 0) {
            final long fence = texPool.takeFence(tex);
            if (fence != 0L) {
                GLES30.glWaitSync(fence, 0, GLES30.GL_TIMEOUT_IGNORED);
                GLES30.glDeleteSync(fence);
            }
        }
        return tex;
    }

    /** 送一張到螢幕，排在 presentNs 顯示。scheduled＝false：不拿它來調提前量（見 FrucPresenter.submit）。 */
    private void present(int tex, long presentNs, boolean scheduled) {
        if (presenter != null) {
            presenter.submit(tex, presentNs, scheduled);
            return;
        }
        blitToScreen(tex);
        EGLExt.eglPresentationTimeANDROID(eglDisplay, eglSurface, presentNs);
        EGL14.eglSwapBuffers(eglDisplay, eglSurface);
    }

    private void initTextures() {
        // OES texture for MediaCodec input
        int[] texIds = new int[1];
        GLES31.glGenTextures(1, texIds, 0);
        oesTextureId = texIds[0];
        GLES31.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTextureId);
        GLES31.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_LINEAR);
        GLES31.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_LINEAR);

        surfaceTexture = new SurfaceTexture(oesTextureId);
        surfaceTexture.setDefaultBufferSize(width, height);
        // §PERF-1113：listener 本體只設旗標＋notifyAll、不碰 GL，換到專用 HandlerThread 沒有 context 問題
        frameAvailThread = new android.os.HandlerThread("FRUC-FrameAvail");
        frameAvailThread.start();
        surfaceTexture.setOnFrameAvailableListener(new SurfaceTexture.OnFrameAvailableListener() {
            @Override
            public void onFrameAvailable(SurfaceTexture st) {
                synchronized (frameSyncLock) {
                    frameAvailable.set(true);
                    frameSyncLock.notifyAll();
                }
            }
        }, new android.os.Handler(frameAvailThread.getLooper()));
        inputSurface = new Surface(surfaceTexture);

        // RGBA textures for prev/curr frames
        prevFrameTex = createRgbaTexture(width, height);
        currFrameTex = createRgbaTexture(width, height);

        // Motion field (RG16I)
        int mvW = width / BLOCK_SIZE;
        int mvH = height / BLOCK_SIZE;
        int[] tex = new int[1];
        GLES31.glGenTextures(1, tex, 0);
        motionFieldTex = tex[0];
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, motionFieldTex);
        GLES31.glTexStorage2D(GLES31.GL_TEXTURE_2D, 1, GLES31.GL_R32I, mvW, mvH);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_NEAREST);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_NEAREST);

        // VipleStream v17: Previous MV field for temporal smoothing
        {
            int[] tex2 = new int[1];
            GLES31.glGenTextures(1, tex2, 0);
            // §REVIEW-1215 R037：不修——第一張補幀的時間預測會讀到沒初始化的 prevMotionFieldTex；補零上傳在各家驅動的行為要實機驗。
            prevMotionFieldTex = tex2[0];
            GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, prevMotionFieldTex);
            GLES31.glTexStorage2D(GLES31.GL_TEXTURE_2D, 1, GLES31.GL_R32I, mvW, mvH);
            GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_NEAREST);
            GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_NEAREST);
        }

        // VipleStream v1.1.136: median-filtered MV field (warp reads this).
        {
            int[] tex3 = new int[1];
            GLES31.glGenTextures(1, tex3, 0);
            filteredMotionFieldTex = tex3[0];
            GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, filteredMotionFieldTex);
            GLES31.glTexStorage2D(GLES31.GL_TEXTURE_2D, 1, GLES31.GL_R32I, mvW, mvH);
            GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_NEAREST);
            GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_NEAREST);
        }

        // Interpolated output
        interpFrameTex = createRgbaTexture(width, height);
        // §FRUC-SRV-3X：三倍第二張補幀輸出（t=2/3），跟第一張一起建立。
        interpFrameTex2 = createRgbaTexture(width, height);

        // §FLAT-FRUC-SRV：向量貼圖（RG32F）在第一次上傳時才建立，尺寸那時才知道。
        createZeroField();

        // FBO for OES → RGBA conversion.
        // §PERF-1113：原本另外兩個給 copyTexture / copyMVTexture 用的 FBO 已隨每幀複製一起拿掉
        int[] fbos = new int[1];
        GLES31.glGenFramebuffers(1, fbos, 0);
        conversionFbo = fbos[0];

        Log.i(TAG, "Textures: " + width + "x" + height + ", MV " + mvW + "x" + mvH);
    }

    private int createRgbaTexture(int w, int h) {
        int[] tex = new int[1];
        GLES31.glGenTextures(1, tex, 0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, tex[0]);
        GLES31.glTexStorage2D(GLES31.GL_TEXTURE_2D, 1, GLES31.GL_RGBA8, w, h);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_LINEAR);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_LINEAR);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_WRAP_S, GLES31.GL_CLAMP_TO_EDGE);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_WRAP_T, GLES31.GL_CLAMP_TO_EDGE);
        return tex[0];
    }

    private void initShaders() {
        oesToRgbaProgram = loadProgram("shaders/fullscreen.vert", "shaders/oes_to_rgba.frag");
        blitProgram = loadProgram("shaders/fullscreen.vert", "shaders/blit.frag");

        // Compile 3 quality variants of each compute shader
        String[] qualityNames = {"Quality", "Balanced", "Performance"};
        for (int q = 0; q < 3; q++) {
            motionEstPrograms[q] = loadComputeProgramWithQuality("shaders/motionest_compute.glsl", q);
            warpPrograms[q] = loadComputeProgramWithQuality("shaders/warp_compute.glsl", q);
            Log.i(TAG, "Shader variant " + qualityNames[q] + " compiled OK");
        }
        // Set active shader pair
        motionEstProgram = motionEstPrograms[qualityLevel];
        warpProgram = warpPrograms[qualityLevel];
        Log.i(TAG, "Active quality: " + qualityNames[qualityLevel]);

        // VipleStream v1.1.136: single-variant MV-field median filter
        // (deterministic, no quality tiers).
        mvMedianProgram = loadComputeProgram("shaders/mv_median.glsl");
        Log.i(TAG, "Shader mv_median compiled OK");

        // §FLAT-FRUC-SRV：server 協力補幀的 warp。沒有它就補不了：失敗時 initialize() 回 null，解碼器請主機改送全幀。
        srvWarpProgram = loadComputeProgram("shaders/fruc_srv_warp.comp");
        int[] linked = new int[1];
        GLES31.glGetProgramiv(srvWarpProgram, GLES31.GL_LINK_STATUS, linked, 0);
        if (linked[0] == 0) {
            throw new RuntimeException("fruc_srv_warp link failed: " + GLES31.glGetProgramInfoLog(srvWarpProgram));
        }
        Log.i(TAG, "Shader fruc_srv_warp compiled OK");

        cacheUniformLocations();
    }

    private void cacheUniformLocations() {
        // OES→RGBA fragment program
        GLES31.glUseProgram(oesToRgbaProgram);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(oesToRgbaProgram, "sTexture"), 0);
        oesU_TexMatrix = GLES31.glGetUniformLocation(oesToRgbaProgram, "uTexMatrix");
        oesA_Position  = GLES31.glGetAttribLocation(oesToRgbaProgram, "aPosition");
        oesA_TexCoord  = GLES31.glGetAttribLocation(oesToRgbaProgram, "aTexCoord");

        // Blit fragment program
        GLES31.glUseProgram(blitProgram);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(blitProgram, "sTexture"), 0);
        blitU_TexMatrix = GLES31.glGetUniformLocation(blitProgram, "uTexMatrix");
        blitA_Position  = GLES31.glGetAttribLocation(blitProgram, "aPosition");
        blitA_TexCoord  = GLES31.glGetAttribLocation(blitProgram, "aTexCoord");

        // MV-field median filter compute program — sampler "mvIn" → unit 0
        GLES31.glUseProgram(mvMedianProgram);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(mvMedianProgram, "mvIn"), 0);
        mvmU_FrameW = GLES31.glGetUniformLocation(mvMedianProgram, "mvWidth");
        mvmU_FrameH = GLES31.glGetUniformLocation(mvMedianProgram, "mvHeight");

        // Per-quality compute programs.  Sampler-to-unit bindings are
        // persistent on a program once linked, so set them once here.
        for (int q = 0; q < 3; q++) {
            int me = motionEstPrograms[q];
            GLES31.glUseProgram(me);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(me, "prevFrame"), 0);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(me, "currFrame"), 1);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(me, "prevMotionField"), 2);
            meU_FrameW[q]    = GLES31.glGetUniformLocation(me, "frameWidth");
            meU_FrameH[q]    = GLES31.glGetUniformLocation(me, "frameHeight");
            meU_BlockSize[q] = GLES31.glGetUniformLocation(me, "blockSize");

            int wp = warpPrograms[q];
            GLES31.glUseProgram(wp);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(wp, "prevFrame"), 0);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(wp, "currFrame"), 1);
            GLES31.glUniform1i(GLES31.glGetUniformLocation(wp, "motionField"), 2);
            warpU_FrameW[q]      = GLES31.glGetUniformLocation(wp, "frameWidth");
            warpU_FrameH[q]      = GLES31.glGetUniformLocation(wp, "frameHeight");
            warpU_MvBlockSize[q] = GLES31.glGetUniformLocation(wp, "mvBlockSize");
            warpU_BlendFactor[q] = GLES31.glGetUniformLocation(wp, "blendFactor");
        }

        // §FLAT-FRUC-SRV：server 協力補幀的 warp program（sampler 單位同既有 warp）
        GLES31.glUseProgram(srvWarpProgram);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(srvWarpProgram, "prevFrame"), 0);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(srvWarpProgram, "currFrame"), 1);
        GLES31.glUniform1i(GLES31.glGetUniformLocation(srvWarpProgram, "fieldTex"), 2);
        srvU_FrameW   = GLES31.glGetUniformLocation(srvWarpProgram, "frameWidth");
        srvU_FrameH   = GLES31.glGetUniformLocation(srvWarpProgram, "frameHeight");
        srvU_GridW    = GLES31.glGetUniformLocation(srvWarpProgram, "gridW");
        srvU_GridH    = GLES31.glGetUniformLocation(srvWarpProgram, "gridH");
        srvU_GridCell = GLES31.glGetUniformLocation(srvWarpProgram, "gridCell");
        srvU_T        = GLES31.glGetUniformLocation(srvWarpProgram, "t");
        srvU_Sigma    = GLES31.glGetUniformLocation(srvWarpProgram, "sigma");
        srvU_Mode     = GLES31.glGetUniformLocation(srvWarpProgram, "mode");
        final String ext = GLES31.glGetString(GLES31.GL_EXTENSIONS);
        srvTimerSupported = ext != null && ext.contains("GL_EXT_disjoint_timer_query");
        if (srvTimerSupported) {
            int[] q = new int[1];
            GLES30.glGenQueries(1, q, 0);
            srvTimerQuery = q[0];
            Log.i(TAG, "[VIPLE-FRUC-SRV] GL_EXT_disjoint_timer_query available");
        } else {
            Log.i(TAG, "[VIPLE-FRUC-SRV] no disjoint timer query; GPU time will be a glFinish sample");
        }
        GLES31.glUseProgram(0);
    }

    private void initQuad() {
        float[] quad = {
            -1f, -1f, 0f, 1f,
            -1f,  1f, 0f, 0f,
             1f, -1f, 1f, 1f,
             1f,  1f, 1f, 0f,
        };
        quadVertices = ByteBuffer.allocateDirect(quad.length * 4)
            .order(ByteOrder.nativeOrder()).asFloatBuffer();
        quadVertices.put(quad).position(0);
    }

    /**
     * Process a new frame from MediaCodec. Call this after releaseOutputBuffer.
     * @return true if an interpolated frame was produced and presented
     */
    @Override
    public boolean onFrameAvailable() {
        if (!initialized) {
            if (frameCount == 0) logToFile("onFrameAvailable: not initialized");
            return false;
        }

        // Ensure our EGL context is current on the calling thread
        if (EGL14.eglGetCurrentContext() != eglContext) {
            EGL14.eglMakeCurrent(eglDisplay, drawSurface(), drawSurface(), eglContext);
        }

        // Wait for frame from MediaCodec (SurfaceTexture callback)
        synchronized (frameSyncLock) {
            if (!frameAvailable.get()) {
                try {
                    frameSyncLock.wait(50); // 50ms timeout
                } catch (InterruptedException e) {
                    return false;
                }
            }
            if (!frameAvailable.getAndSet(false)) {
                if (frameCount == 0) logToFile("onFrameAvailable: timeout waiting for frame");
                return false;
            }
        }

        try {
            surfaceTexture.updateTexImage();
        } catch (Exception e) {
            logToFile("updateTexImage failed: " + e.getMessage());
            return false;
        }
        frameCount++;
        // §D3：進入補幀流程的時刻，用來量到達間隔與驅動呈現節拍。
        final long frameArrivalNs = System.nanoTime();

        if (presenter != null) {
            currFrameTex = acquireTexture();
            if (currFrameTex == 0) {
                // 顯示端卡住（例如視窗正在收掉）：這一張不處理
                if (presentStarved++ == 0) {
                    Log.w(TAG, "[VIPLE-FRUC-PRESENT] no free texture: the screen is not taking frames");
                }
                return false;
            }
        }

        // Convert OES → RGBA into currFrameTex
        convertOesToRgba(currFrameTex);

        // §FLAT-FRUC-SRV：take 每一張都做，環狀緩衝才不會積著舊的。
        long ptsUs = FlatMvStore.consumeRenderPts();
        if (ptsUs == Long.MIN_VALUE) {
            // 沒人交 PTS（例如 balanced 節奏的呼叫端）：退回 SurfaceTexture 時間戳
            ptsUs = surfaceTexture.getTimestamp() / 1000L;
        }
        final FlatMvStore.Field srvField = FlatMvStore.take(ptsUs);
        final int lostFrames = noteFrameSeq(srvField);
        // 補不補由狀態機決定，每一張都要問（晚到、連線差的也算），停補時才會準時請主機改送全幀
        boolean interpolate = decideFrame(srvField);
        if (interpolate) {
            srvPrepare(srvField);
            interpolate = !srvFieldBroken;
        }
        if (!interpolate) {
            presentRealOnly(frameArrivalNs, lostFrames);
            return false;
        }

        // §B-DUMP-ANDROID: latch dump-active state once per cycle so all
        // hooks below see a consistent answer. Caller must always pair
        // a kick with the matching commit (or skip both); flipping mid-
        // cycle would desync the slot ring.
        final boolean shouldDump = (frucDump != null) && frucDump.shouldCapture();
        if (shouldDump) frucDump.kickReadbackReal(currFrameTex);

        if (frameCount <= 1) {
            consumePaceReset();
            final long presentNs = presentPacer.onFrame(frameArrivalNs, vsyncPeriodNs, presentRatio, true);
            present(currFrameTex, presentNs, false);
            swapFrameTextures();
            lastRenderTimeMs = android.os.SystemClock.elapsedRealtime();
            logToFile("frame=1: first frame stored, no interp");
            logPaceReport();
            // §B-DUMP-ANDROID: commit cycle 0 (real_0 only, no warp ran)
            if (shouldDump) frucDump.commitFirstCycleReal();
            return false;
        }

        // VipleStream v17: Frame gap detection
        long now = android.os.SystemClock.elapsedRealtime();
        long gap = now - lastRenderTimeMs;
        // §FRUC-SRV-3X：預期間隔由實際主機幀率推（原本寫死 33 只適合 30fps 輸入；三倍主機可能只送 30～80fps）。
        long expectedMs = sourceFps > 0 ? Math.max(1L, Math.round(1000.0 / sourceFps)) : 33L;
        boolean frameLate = (renderFrameCount > 10) && (gap > expectedMs * 2);
        lastRenderTimeMs = now;
        renderFrameCount++;

        // VipleStream v17: Skip FRUC on late frame or poor connection
        if (frameLate || connectionPoor) {
            // §REVIEW-1224 P8-2：這一張收到就顯示，但節拍照走、不重設。停一下之後後面幾張會整批補到，
            // 重設的話，那段時間會變成之後每一張都多等的延遲
            presentPacer.onFrame(frameArrivalNs, vsyncPeriodNs, presentRatio, consumePaceReset(), lostFrames);
            // Skip ME/warp, just present real frame immediately and update state
            present(currFrameTex, frameArrivalNs, false);
            // §PERF-1113：這條分支原本也只更新「上一張」影像、不動 MV 場，交換版照舊
            swapFrameTextures();
            if (frameLate && frameCount % 100 == 0) {
                logToFile("frame=" + frameCount + " SKIPPED (late=" + gap + "ms, poor=" + connectionPoor + ")");
            }
            logPaceReport();
            // §B-DUMP-ANDROID: drop the in-flight real readback — the
            // PBO will be overwritten on the next normal cycle. No commit
            // means counter doesn't advance, preserving 2N/2N+1 indexing.
            return false;
        }

        // 先收上一幀 warp 的計時並判斷升降級，這一幀的派送計畫才不會用舊狀態。
        pollSrvTimer();
        // 升回三倍之後，主機要過一小段時間才真的降到 1/3：還沒降下來之前照兩倍走，不然每張都多排一格、延遲一路加上去
        final int settlingFps = srvReturnSettle.onArrival(frameArrivalNs);
        final boolean srvTripleThisFrame = srvTripleSession && !srvTripleDowngraded && settlingFps == 0;
        paceSourceFps = settlingFps;
        // §FRUC-SRV-3X：呈現節拍跟著實際倍率（三倍 1/3、兩倍或降級後 1/2）。
        updateVsyncPeriodForRatio(srvTripleThisFrame ? 3 : 2);

        // §PERF-1113：glGetError 的結果只在開頭幾幀才印，之後不再每幀呼叫四次
        // （多執行緒 GL 驅動上每次都要跟驅動執行緒同步）。
        // 複核（11-13）：傾印那一幀也要查——FrucDumpWriter 之後用 glGetError 判斷讀回有沒有成功，旗標要先清乾淨
        final boolean checkGlErrors = frameCount <= 10 || shouldDump;

        // Check GL errors before compute
        if (checkGlErrors) {
            int glErr = GLES31.glGetError();
            if (glErr != GLES31.GL_NO_ERROR && frameCount <= 5) {
                logToFile("frame=" + frameCount + " GL error before compute: 0x" + Integer.toHexString(glErr));
            }
        }

        // §D3：改用平滑節拍時鐘，不再直接跟著這一張的到達時刻跑。
        final long paceBaseNs = presentPacer.onFrame(frameArrivalNs, vsyncPeriodNs,
                srvTripleThisFrame ? 3 : 2, consumePaceReset(), lostFrames);
        final boolean paceHeld = presentPacer.held();
        final boolean still = srvStill && !shouldDump && gpuTimeKnown();
        final int firstSlot;
        if (still) {
            // §REVIEW-1224 P8-1：螢幕上已經是這一張了；只送真實畫面，照原本那一格
            firstSlot = srvTripleThisFrame ? 2 : 1;
            stillGate.noteSkipped(frameArrivalNs);
            FlatMvStore.noteStill();
        } else {
            // §REVIEW-1224 P8-2：這一組前面已經過期的格子不算也不送，真實畫面才追得上原來的時刻
            firstSlot = shouldDump ? 0 : presentPacer.skipSlots();
        }
        logPaceReport();

        if (firstSlot == 0 && presenter != null) {
            interpFrameTex = acquireTexture();
            if (interpFrameTex == 0) {
                present(currFrameTex, frameArrivalNs, false);
                swapFrameTextures();
                return false;
            }
        }
        // §FLAT-FRUC-SRV：不跑 ME/median，只照 server 向量位移＋混合（向量已在 srvPrepare 上傳好）
        // §FRUC-SRV-3X：三倍時依 WarpPlan 跑兩次 warp（t=1/3、2/3），降級成兩倍跑一次（t=1/2）。
        planSrvWarp(srvTripleThisFrame);
        if (firstSlot == 0) {
            dispatchSrvPass(0);
        }

        if (checkGlErrors) {
            int glErr = GLES31.glGetError();
            if (glErr != GLES31.GL_NO_ERROR) {
                logToFile("frame=" + frameCount + " GL error after srvWarp: 0x" + Integer.toHexString(glErr));
            }
        }
        if (srvLowConf) {
            FlatMvStore.noteLowConf();
        } else {
            FlatMvStore.noteInterp(srvUseVector);
        }

        // §B-DUMP-ANDROID: snapshot the warp output before it's blitted.
        if (shouldDump) frucDump.kickReadbackInterp(interpFrameTex);

        // §I.A1: tell the compositor explicitly when each buffer is meant to
        // hit the screen. The dual-present pattern previously relied solely on
        // eglSwapInterval=1 to enforce ordering, which forces a full V-sync
        // block on every swap. With per-buffer presentation hints the
        // compositor can stage both swaps and only block when actually needed.
        final long presentBaseNs = paceBaseNs + presentLeadNs(srvTripleThisFrame ? 2 : 1)
                + (presenter != null ? presenter.extraLeadNs() : 0L);

        // §FRUC-SRV-3X：呈現順序由 FrucSrvTriple.buildPresentOrder 決定（Android 只有內插模式：
        // 2x = Interp1 → Real；3x = Interp1 → Interp2 → Real）。每張間隔 vsyncPeriodNs（主機幀間隔 ÷ 倍率）。
        final FrucSrvTriple.PresentOrder presentOrder =
                FrucSrvTriple.buildPresentOrder(true, srvTripleThisFrame, false);
        for (int i = firstSlot; i < presentOrder.count; i++) {
            final int tex;
            switch (presentOrder.order[i]) {
                case Interp1:
                    tex = interpFrameTex;
                    break;
                case Interp2:
                    if (presenter != null) {
                        interpFrameTex2 = acquireTexture();
                        if (interpFrameTex2 == 0) {
                            continue;
                        }
                    }
                    dispatchSrvPass(1);  // 第一張已經送出去顯示，才算第二張
                    tex = interpFrameTex2;
                    break;
                case Real:
                default:
                    tex = currFrameTex;
                    break;
            }
            // 靜止時只剩最不容易遲到的那一格，拿來調提前量會把學到的值收掉
            present(tex, Math.max(frameArrivalNs, presentBaseNs + i * vsyncPeriodNs), !paceHeld && !still);
            if (presenter != null && tex != currFrameTex) {
                texPool.release(tex);  // 補幀只顯示一次，這邊不再用
            }
        }

        // Save current as previous
        // §PERF-1113：交換貼圖 id，不搬像素。
        swapFrameTextures();

        // 三倍每張真實畫面補兩張；兩倍補一張（overlay 的補幀比例也跟著變 200%）。
        // 靜止時沒送的也算：螢幕上看到的跟送了一樣，效能視窗的幀率不該因為畫面停著就掉下去
        final int skipped = still ? 0 : firstSlot;
        interpolatedCount += presentOrder.count - 1 - skipped;

        // Track output FPS (2 or 3 presents per input frame)
        countPresents(presentOrder.count - skipped);

        if (frameCount <= 5 || frameCount % 300 == 0) {
            logToFile("frame=" + frameCount + " interpolated (total=" + interpolatedCount + ") fps=" + currentOutputFps);
        }
        if (frameCount % 300 == 0) {
            logDisplayRate();
        }

        // §B-DUMP-ANDROID: cycle complete — fence + drain ready slots.
        if (shouldDump) frucDump.commitCycleAndDrainReady();

        return true;
    }

    /**
     * 問狀態機這一張要不要補；主機該送的幀率跟現在不同就請它改（降成兩倍、停補改全幀都走這裡）。
     */
    private boolean decideFrame(FlatMvStore.Field field) {
        final int playRatio = srvTripleSession && !srvTripleDowngraded ? 3 : 2;
        final int fpsBefore = sourceFps;
        final double hostIntervalMs = fpsBefore > 0 ? 1000.0 / fpsBefore : 0.0;
        final FlatMvStore.FrameDecision d =
                FlatMvStore.evaluateFrame(field, !srvFieldBroken, playRatio, hostIntervalMs);
        serverAssistedActive = d.interpolate && d.state != FrucSession.State.Waiting;
        if (d.hostRatio != srvHostRatio) {
            requestHostFps(d.hostRatio, d.reason.code);
        }
        if (d.changed) {
            final int fpsNow = sourceFps;
            Log.i(TAG, "[VIPLE-FRUC-SRV] state " + d.from.code + " -> " + d.state.code + " (reason=" + d.reason.code
                    + ", host fps " + fpsBefore + (fpsNow != fpsBefore ? " -> " + fpsNow : "") + ")");
        }
        if (d.notify != FrucSession.Reason.None && stopListener != null) {
            stopListener.onInterpolationStopped(d.notify);
        }
        return d.interpolate;
    }

    /**
     * 不補幀：真實畫面直接顯示。節拍時鐘照走、不每張重設，不然來源的到達抖動會原封不動變成顯示抖動；
     * 主機還沒換到較低的幀率之前照舊幀率走（同升回三倍）。
     */
    private void presentRealOnly(long arrivalNs, int lostFrames) {
        paceSourceFps = srvReturnSettle.onArrival(arrivalNs);
        updateVsyncPeriodForRatio(1);
        final long presentNs = presentPacer.onFrame(arrivalNs, vsyncPeriodNs, 1, consumePaceReset(), lostFrames);
        present(currFrameTex, Math.max(arrivalNs, presentNs), false);
        swapFrameTextures();
        logPaceReport();
        countPresents(1);
        if (frameCount % 300 == 0) {
            logDisplayRate();
        }
    }

    private void countPresents(int presents) {
        final long now = System.nanoTime();
        fpsWindowPresents += presents;
        if (fpsWindowStart == 0) {
            fpsWindowStart = now;
            return;
        }
        final long elapsed = now - fpsWindowStart;
        if (elapsed >= 1_000_000_000L) { // 1 second window
            currentOutputFps = fpsWindowPresents * 1_000_000_000f / elapsed;
            fpsWindowPresents = 0;
            fpsWindowStart = now;
        }
    }

    /**
     * §D3：取出並清除一次性的節拍重設需求（解析度／幀率倍率改變）；同時回報尺寸是否變了。
     */
    private boolean consumePaceReset() {
        final boolean reset = paceResetRequested || width != paceWidth || height != paceHeight;
        paceResetRequested = false;
        paceWidth = width;
        paceHeight = height;
        return reset;
    }

    /** §D3：每 10 秒印一行到達間隔與 slip 統計（只有到視窗才格式化字串）。 */
    private void logPaceReport() {
        if (!presentPacer.hasReport()) {
            return;
        }
        final FrucPresentPacer.Report r = presentPacer.report();
        final String line = String.format(java.util.Locale.US,
                "[VIPLE-FRUC-PACE] 10s: src=%d gap_p50=%.2f gap_p95=%.2f gap_max=%.2f late=%d slip=%d margin_ms=%.2f"
                        + " held=%d offset_p50=%.2f offset_p95=%.2f",
                r.src, r.gapP50Ms, r.gapP95Ms, r.gapMaxMs, r.late, r.slip, r.marginMs, r.held, r.offsetP50Ms, r.offsetP95Ms);
        logToFile(line);
        presentPacer.clearReport();
    }

    /**
     * §FRUC-RATE：串流中這個 app 實際被允許的更新率（含省電模式、遊戲模式等系統限制），跟補幀輸出比對。
     * 低於輸出就表示補出來的影像有一部分會被系統丟掉。Display 的方法可以在別的執行緒呼叫，300 張才讀一次。
     */
    private void logDisplayRate() {
        if (display == null || sourceFps <= 0) {
            return;
        }
        if (!isShowingStill()) {
            // 提前量跟著目前的更新率變；靜止時系統可能放慢螢幕，那時讀到的值會用到畫面動起來之後
            refreshPresentDeadline();
        }
        final float displayHz = display.getRefreshRate();
        final int outputFps = presentRatio * sourceFps;
        Log.i(TAG, "[VIPLE-REFRESH] streaming: display " + displayHz + " Hz, "
                + (presentRatio > 1 ? "interpolation output " : "output without interpolation ") + outputFps
                + " fps, measured " + currentOutputFps + " fps");
        if (!slowDisplayLogged && displayHz > 1f && displayHz < outputFps * 0.9f && !isShowingStill()) {
            slowDisplayLogged = true;
            Log.w(TAG, "[VIPLE-REFRESH] display runs at " + displayHz + " Hz, below the " + outputFps
                    + " fps output: some frames are dropped (battery saver or a system limit changed after the stream started?)");
        }
    }

    private void convertOesToRgba(int targetTex) {
        GLES31.glBindFramebuffer(GLES31.GL_FRAMEBUFFER, conversionFbo);
        GLES31.glFramebufferTexture2D(GLES31.GL_FRAMEBUFFER, GLES31.GL_COLOR_ATTACHMENT0, GLES31.GL_TEXTURE_2D, targetTex, 0);
        GLES31.glViewport(0, 0, width, height);

        GLES31.glUseProgram(oesToRgbaProgram);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTextureId);

        // Apply SurfaceTexture transform matrix to fix orientation
        surfaceTexture.getTransformMatrix(stMatrix);
        GLES31.glUniformMatrix4fv(oesU_TexMatrix, 1, false, stMatrix, 0);

        drawQuad(oesA_Position, oesA_TexCoord);

        GLES31.glBindFramebuffer(GLES31.GL_FRAMEBUFFER, 0);
    }

    private void runMotionEstimation() {
        GLES31.glUseProgram(motionEstProgram);

        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, prevFrameTex);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE1);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, currFrameTex);
        // VipleStream v17: previous MV field for temporal predictor
        GLES31.glActiveTexture(GLES31.GL_TEXTURE2);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, prevMotionFieldTex);

        GLES31.glBindImageTexture(0, motionFieldTex, 0, false, 0, GLES31.GL_WRITE_ONLY, GLES31.GL_R32I);

        GLES31.glUniform1ui(meU_FrameW[qualityLevel], width);
        GLES31.glUniform1ui(meU_FrameH[qualityLevel], height);
        GLES31.glUniform1ui(meU_BlockSize[qualityLevel], BLOCK_SIZE);

        int mvW = width / BLOCK_SIZE;
        int mvH = height / BLOCK_SIZE;
        GLES31.glDispatchCompute((mvW + 7) / 8, (mvH + 7) / 8, 1);
        // §REVIEW-1104：後續階段使用 sampler 讀取紋理，需加入 GL_TEXTURE_FETCH_BARRIER_BIT 同步
        GLES31.glMemoryBarrier(GLES31.GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GLES31.GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // VipleStream v1.1.136: 3x3 median filter on the MV field.
    // Reads motionFieldTex (raw ME output), writes
    // filteredMotionFieldTex which warp then consumes. Edge-
    // preserving, kills 1-block outliers that would otherwise
    // bleed through warp's bilinear MV sampling into static
    // neighbours and cause shimmer.
    private void runMvMedian() {
        GLES31.glUseProgram(mvMedianProgram);

        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, motionFieldTex);

        GLES31.glBindImageTexture(0, filteredMotionFieldTex, 0, false, 0, GLES31.GL_WRITE_ONLY, GLES31.GL_R32I);

        int mvW = width / BLOCK_SIZE;
        int mvH = height / BLOCK_SIZE;
        GLES31.glUniform1ui(mvmU_FrameW, mvW);
        GLES31.glUniform1ui(mvmU_FrameH, mvH);

        GLES31.glDispatchCompute((mvW + 7) / 8, (mvH + 7) / 8, 1);
        // §REVIEW-1104：後續階段使用 sampler 讀取紋理，需加入 GL_TEXTURE_FETCH_BARRIER_BIT 同步
        GLES31.glMemoryBarrier(GLES31.GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GLES31.GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    private void runWarp() {
        GLES31.glUseProgram(warpProgram);

        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, prevFrameTex);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE1);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, currFrameTex);
        // Warp reads the *filtered* MV field — v1.1.136 port.
        GLES31.glActiveTexture(GLES31.GL_TEXTURE2);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, filteredMotionFieldTex);

        GLES31.glBindImageTexture(0, interpFrameTex, 0, false, 0, GLES31.GL_WRITE_ONLY, GLES31.GL_RGBA8);

        GLES31.glUniform1ui(warpU_FrameW[qualityLevel], width);
        GLES31.glUniform1ui(warpU_FrameH[qualityLevel], height);
        GLES31.glUniform1ui(warpU_MvBlockSize[qualityLevel], BLOCK_SIZE);
        GLES31.glUniform1f(warpU_BlendFactor[qualityLevel], 0.5f);

        GLES31.glDispatchCompute((width + 7) / 8, (height + 7) / 8, 1);
        // §REVIEW-1104：後續階段使用 sampler 讀取紋理，需加入 GL_TEXTURE_FETCH_BARRIER_BIT 同步
        GLES31.glMemoryBarrier(GLES31.GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GLES31.GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // ---------------------------------------------------------------- §FLAT-FRUC-SRV

    /**
     * 記下這一張的主機幀號，回傳前面少掉幾張（路上掉了，或這裡來不及處理）。沒有幀號時當成沒有少。
     * 每一張都要記，停補時也是：只在補幀時記的話，恢復後的第一張會看起來少了一大段。
     */
    private int noteFrameSeq(FlatMvStore.Field f) {
        if (f == null) {
            haveFrameSeq = false;
            return 0;
        }
        final long missing = haveFrameSeq ? f.seq - lastFrameSeq - 1 : 0;
        haveFrameSeq = true;
        lastFrameSeq = f.seq;
        return (int) Math.max(0, Math.min(30, missing));
    }

    /**
     * 決定這一張有沒有可用的 server 向量、並把對應的向量貼圖上傳好。
     * 連續性：上一張取到的序號必須剛好是前一張，否則當作沒有向量（退回平均）。
     * static（qx 為 null、位移全 0）與 reset 都當作沒有向量；解碼失敗也是。
     */
    private void srvPrepare(FlatMvStore.Field f) {
        srvUseVector = false;
        srvLowConf = false;
        srvWarpMode = 0;
        useZeroField();
        srvStill = stillGate.onFrame(prepareField(f));
    }

    /** srvPrepare 的內容；回傳補出來的影像是不是等於上一張（靜止、信心不足）。 */
    private boolean prepareField(FlatMvStore.Field f) {
        if (f == null) {
            srvHaveLast = false;
            return false;
        }
        final boolean contiguous = srvHaveLast && (f.seq == srvLastSeq + 1);
        srvLastSeq = f.seq;
        srvHaveLast = true;
        final boolean reset = (f.flags & FlatMvWire.FLAG_RESET) != 0;
        final boolean hostOff = (f.flags & FlatMvWire.FLAG_HOST_OFF) != 0;
        final boolean lowConf = (f.flags & FlatMvWire.FLAG_LOW_CONFIDENCE) != 0;
        final boolean stat = (f.flags & FlatMvWire.FLAG_STATIC) != 0;
        if (!contiguous || reset || hostOff) {
            return false;
        }
        // 信心不足：重複上一張。跟桌面 mode 2 相同，不把錯誤的位移畫出來。
        if (lowConf) {
            srvLowConf = true;
            // mode 2 不讀向量，但 sampler 仍要是完整貼圖，否則部分驅動在 uniform 分支下會報錯。
            srvWarpMode = 2;
            return true;
        }
        // 靜止的零向量本來就對，算「有用到向量」。
        srvUseVector = stat || (f.hasField() && f.srcW > 0 && f.srcH > 0 && uploadSrvField(f));
        return stat;
    }

    /**
     * 補一張要多久已經量夠了沒。還沒量夠就先不略過靜止畫面：量測要取樣好幾十張，
     * 沒有 timer query 的裝置每一筆都會卡住繪製執行緒，留到畫面開始動才量會看得出來。
     */
    private boolean gpuTimeKnown() {
        return srvTripleSession ? srvSettled && srvWarpMsRingFilled >= SRV_WARP_RING : srvPassMsAvg > 0.0;
    }

    /** 建立／重建向量貼圖（RG32F）。尺寸沒變就沿用，避免每幀重建。 */
    private void ensureSrvFieldTexture(int gw, int gh) {
        if (srvFieldTex != 0 && srvFieldTexW == gw && srvFieldTexH == gh) {
            return;
        }
        if (srvFieldTex != 0) {
            GLES31.glDeleteTextures(1, new int[] { srvFieldTex }, 0);
        }
        srvFieldTex = createFieldTexture(gw, gh);
        srvFieldTexW = gw;
        srvFieldTexH = gh;
    }

    private static int createFieldTexture(int gw, int gh) {
        int[] tex = new int[1];
        GLES31.glGenTextures(1, tex, 0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, tex[0]);
        GLES31.glTexImage2D(GLES31.GL_TEXTURE_2D, 0, GLES31.GL_RG32F, gw, gh, 0,
                GLES31.GL_RG, GLES31.GL_FLOAT, null);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MIN_FILTER, GLES31.GL_NEAREST);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_MAG_FILTER, GLES31.GL_NEAREST);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_WRAP_S, GLES31.GL_CLAMP_TO_EDGE);
        GLES31.glTexParameteri(GLES31.GL_TEXTURE_2D, GLES31.GL_TEXTURE_WRAP_T, GLES31.GL_CLAMP_TO_EDGE);
        return tex[0];
    }

    /** 確保浮點暫存夠大（直接緩衝；只在網格尺寸變大時重配）。 */
    private void ensureSrvFieldBuffer(int floats) {
        if (srvFieldBuf == null || srvFieldBuf.capacity() < floats) {
            srvFieldBuf = ByteBuffer.allocateDirect(floats * 4)
                    .order(ByteOrder.nativeOrder()).asFloatBuffer();
        }
    }

    /**
     * 固定的 1×1 零向量貼圖。跟真正的向量分開放：共用一張的話，靜止與會動交替時，向量貼圖每次都要整張重建。
     */
    private void createZeroField() {
        drainGlErrors();
        srvZeroTex = createFieldTexture(1, 1);
        ensureSrvFieldBuffer(2);
        srvFieldBuf.put(0, 0f);
        srvFieldBuf.put(1, 0f);
        GLES31.glTexSubImage2D(GLES31.GL_TEXTURE_2D, 0, 0, 0, 1, 1, GLES31.GL_RG, GLES31.GL_FLOAT, srvFieldBuf);
        srvTexOk();
        useZeroField();
    }

    /** 沒有向量：shader 的靜止快路徑會前後平均。 */
    private void useZeroField() {
        srvFieldInUse = srvZeroTex;
        srvFieldW = 1;
        srvFieldH = 1;
        srvGridCell = 16.0f;
        srvGridCellY = 16.0f;
    }

    private void drainGlErrors() {
        for (int i = 0; i < 8 && GLES31.glGetError() != GLES31.GL_NO_ERROR; i++) {
            // 清掉前面留下的錯誤，避免第一次上傳被誤判。
        }
    }

    /** 貼圖建立或重建後的第一次上傳才查 GL 錯誤，不每幀同步。 */
    private boolean srvTexOk() {
        final int err = GLES31.glGetError();
        if (err != GLES31.GL_NO_ERROR) {
            srvFieldBroken = true;
            Log.w(TAG, "[VIPLE-FRUC-SRV] vector texture failed (GL 0x" + Integer.toHexString(err)
                    + ") - switching to the full frame rate");
            return false;
        }
        return true;
    }

    /**
     * 把向量上傳到 RG32F 貼圖。數值＝q × step_q3/8（server 擷取解析度的像素）× (FRUC 貼圖 / src)，
     * 換算到補幀貼圖的像素座標；gridCell 的 x、y 各自乘上對應的比例（§REVIEW-1203 #4，跟 srvfruc.cpp／d3d11va.cpp 一致）。
     * 上傳失敗（例如這顆 GPU 不吃 RG32F）就停補，請主機改送全幀。
     */
    private boolean uploadSrvField(FlatMvStore.Field f) {
        final float sx = (float) width / (float) f.srcW;
        final float sy = (float) height / (float) f.srcH;
        final int gw = f.gridW;
        final int gh = f.gridH;
        final int n = gw * gh;
        final boolean check = srvFieldTexW != gw || srvFieldTexH != gh;
        if (check) {
            drainGlErrors();
        }
        ensureSrvFieldTexture(gw, gh);
        ensureSrvFieldBuffer(n * 2);
        if (srvFieldArr.length < n * 2) {
            srvFieldArr = new float[n * 2];
        }

        final float step = f.stepQ3 / 8.0f;
        final float ySign = SRV_FIELD_FLIP_Y ? -1.0f : 1.0f;
        for (int gy = 0; gy < gh; gy++) {
            final int dstRow = SRV_FIELD_FLIP_Y ? (gh - 1 - gy) : gy;
            final int srcBase = gy * gw;
            final int dstBase = dstRow * gw;
            for (int gx = 0; gx < gw; gx++) {
                srvFieldArr[(dstBase + gx) * 2] = f.qx[srcBase + gx] * step * sx;
                srvFieldArr[(dstBase + gx) * 2 + 1] = f.qy[srcBase + gx] * step * sy * ySign;
            }
        }
        // §REVIEW-1224 P8-3：先算進陣列再一次放進直接緩衝；逐格放每格都要檢查範圍，一萬多次很慢
        srvFieldBuf.clear();
        srvFieldBuf.put(srvFieldArr, 0, n * 2);
        srvFieldBuf.position(0).limit(n * 2);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, srvFieldTex);
        GLES31.glTexSubImage2D(GLES31.GL_TEXTURE_2D, 0, 0, 0, gw, gh, GLES31.GL_RG, GLES31.GL_FLOAT, srvFieldBuf);
        if (check && !srvTexOk()) {
            return false;
        }
        srvFieldInUse = srvFieldTex;
        srvFieldW = gw;
        srvFieldH = gh;
        srvGridCell = f.cell * sx;
        srvGridCellY = f.cell * sy;
        return true;
    }

    /**
     * §FRUC-SRV-3X：這一張真實畫面的派送計畫（2x 一張 t=0.5、3x 兩張 t=1/3、2/3；信心不足時都套同一個 repeat mode）。
     * 派送由 dispatchSrvPass 做；第二張等第一張送去顯示之後才派送：兩張一起算的話，第一張要等兩張都算完才亮得出來，
     * GPU 較慢時會跟第二張擠在同一次螢幕更新、被直接蓋掉。
     */
    private void planSrvWarp(boolean effectiveTriple) {
        // Android 目前是內插模式（extrapolate=false、首幀在 frameCount<=1 已直接顯示）。
        final int repeatMode = srvLowConf ? FrucSrvTriple.MODE_REPEAT_PREVIOUS : 0;
        srvPlan = FrucSrvTriple.buildWarpPlan(effectiveTriple, false, false, repeatMode);
        srvWarpMode = srvPlan.pass[0].mode;
    }

    private void dispatchSrvPass(int p) {
        GLES31.glUseProgram(srvWarpProgram);

        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, prevFrameTex);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE1);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, currFrameTex);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE2);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, srvFieldInUse);

        GLES31.glUniform1ui(srvU_FrameW, width);
        GLES31.glUniform1ui(srvU_FrameH, height);
        GLES31.glUniform1ui(srvU_GridW, srvFieldW);
        GLES31.glUniform1ui(srvU_GridH, srvFieldH);
        GLES31.glUniform2f(srvU_GridCell, srvGridCell, srvGridCellY);
        GLES31.glUniform1f(srvU_Sigma, 0.05f);

        // 只量第一張，合計時間＝它乘上張數（兩張的工作量相同）。
        final boolean measurable = p == 0 && srvPlan.pass[0].mode == FrucSrvTriple.MODE_INTERP;
        final boolean timeThis = measurable && srvTimerSupported && srvTimerQuery != 0 && !srvTimerPending;
        // §REVIEW-1224 P8-5：不修——glFinish 取樣會卡住繪製執行緒，但螢幕上看不出來。改成由顯示執行緒等 fence 再算時間，
        // 量到的值會偏長（那條執行緒常卡在 eglSwapBuffers），而它決定要不要從三倍降成兩倍，差一毫秒多就會誤降。
        // 沒有 timer query 時用 glFinish 取樣。三倍場次要先湊滿平均視窗、並在快要降級時連續確認，其餘每 8 幀一次
        // （glFinish 會卡住繪製執行緒）；兩倍場次維持每 300 幀一次。
        final boolean denseSample = srvTripleSession && !srvTimerSupported
                && (srvWarpMsRingFilled < SRV_WARP_RING || srvDowngradeState.aboveCount > 0 || frameCount % 8 == 0);
        final boolean finishSample = measurable && !timeThis && (frameCount % 300 == 0 || denseSample);
        long finishT0 = 0;
        if (finishSample) {
            GLES31.glFinish();
            finishT0 = System.nanoTime();
        }
        if (timeThis) {
            GLES30.glBeginQuery(GL_TIME_ELAPSED_EXT, srvTimerQuery);
            if (!srvTimerBeginChecked) {
                srvTimerBeginChecked = true;
                final int beginErr = GLES31.glGetError();
                if (beginErr != GLES31.GL_NO_ERROR) {
                    srvTimerSupported = false;
                    Log.w(TAG, "[VIPLE-FRUC-SRV] timer query begin failed (GL 0x"
                            + Integer.toHexString(beginErr) + ") - using glFinish samples");
                }
            }
        }

        // 輸出分別寫 interpFrameTex（第一張）／interpFrameTex2（第二張）。
        final int outTex = (p == 0) ? interpFrameTex : interpFrameTex2;
        GLES31.glBindImageTexture(0, outTex, 0, false, 0, GLES31.GL_WRITE_ONLY, GLES31.GL_RGBA8);
        GLES31.glUniform1f(srvU_T, srvPlan.pass[p].t);
        GLES31.glUniform1ui(srvU_Mode, srvPlan.pass[p].mode);
        GLES31.glDispatchCompute((width + 7) / 8, (height + 7) / 8, 1);
        GLES31.glMemoryBarrier(GLES31.GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GLES31.GL_TEXTURE_FETCH_BARRIER_BIT);

        if (timeThis && srvTimerSupported) {
            GLES30.glEndQuery(GL_TIME_ELAPSED_EXT);
            srvTimerPending = true;
            srvTimerPasses = srvPlan.count;
        }
        if (finishSample) {
            GLES31.glFinish();
            noteSrvPassMs((System.nanoTime() - finishT0) / 1_000_000.0, srvPlan.count, true);
        }
    }

    /** 一張補幀的 GPU 時間（毫秒）與這張真實畫面要補的張數。 */
    private void noteSrvPassMs(double passMs, int passes, boolean stalled) {
        if (!(passMs > 0.0) || passMs >= 1000.0) {
            return;
        }
        srvPassMsAvg = srvPassMsAvg > 0.0 ? srvPassMsAvg + (passMs - srvPassMsAvg) / 16.0 : passMs;
        FlatMvStore.noteGpuMs(passMs * passes, stalled);
        recordSrvWarpTimeSample(passMs * passes);
    }

    /** §FRUC-ANDROID-LEAD：這一張的顯示時間要往後排多少（見 FrucPresentPacer.presentLeadNs）。 */
    private long presentLeadNs(int passes) {
        final long readyNs = srvPassMsAvg > 0.0 ? (long) (srvPassMsAvg * 1_000_000.0) : UNMEASURED_READY_NS;
        return FrucPresentPacer.presentLeadNs(
                FrucPresentPacer.groupReadyNs(readyNs, passes, vsyncPeriodNs), presentDeadlineNs);
    }

    private void refreshPresentDeadline() {
        long deadline = 0;
        try {
            deadline = display != null ? display.getPresentationDeadlineNanos() : 0;
        } catch (RuntimeException ignored) {
        }
        if (deadline != presentDeadlineNs) {
            presentDeadlineNs = deadline;
            if (presenter != null) {
                presenter.setPresentDeadline(deadline);
            }
            Log.i(TAG, "[VIPLE-REFRESH] compositor needs frames " + deadline / 1_000_000.0 + " ms before display");
        }
    }

    /** 請主機改送目標幀率的 1/ratio（1＝全幀）。 */
    private void requestHostFps(int ratio, String why) {
        final int target;
        final int change;
        synchronized (FrucSrvTriple.HOST_FPS_LOCK) {
            target = FrucSrvTriple.serverFpsForRatio(srvOutputFps, ratio);
            if (target <= 0 || target == srvRequestedHostFps) {
                return;
            }
            if (target < FrucStartupPolicy.MIN_FPS_CHANGE || target > FrucStartupPolicy.MAX_FPS_CHANGE) {
                return;
            }
            try {
                MoonBridge.requestFpsChange(target);
            } catch (Throwable t) {
                Log.w(TAG, "[VIPLE-FRUC-SRV] request host fps " + target + " failed: " + t);
                return;
            }
            srvRequestedHostFps = target;
            srvHostRatio = ratio;
            // 主機要一小段時間才真的換過去；調低幀率時這段期間仍照舊幀率排，不然每張多超前幾毫秒、延遲累積
            srvReturnSettle.begin(sourceFps, target, System.nanoTime());
            sourceFps = target;
            change = FlatMvStore.onHostRateChanged();
            final HostFpsListener listener = hostFpsListener;
            if (listener != null) {
                listener.onHostFpsRequested(target, ratio);
            }
        }
        Log.i(TAG, "[VIPLE-FRUC-SRV] request host fps " + target + " (1/" + ratio + " of the output, " + why
                + ", change #" + change + ")");
    }

    /** 三倍時主機的幀率不低於下限才可以用（螢幕更新率中途被壓低時，1/3 可能只剩 20 幀）。 */
    private boolean tripleFitsOutput() {
        return srvOutputFps / 3 >= FrucSrvTriple.kMinServerFps;
    }

    private void resetSrvWarpRing() {
        srvWarpMsRingIdx = 0;
        srvWarpMsRingFilled = 0;
    }

    private void resetSrvTripleState() {
        resetSrvWarpRing();
        srvDowngradeState.aboveCount = 0;
        srvDowngradeState.belowCount = 0;
        srvFramesBelowIdle = 0;
    }

    /**
     * §FRUC-SRV-3X：一筆 srv_warp 時間（三倍時是兩次 dispatch 合計）進來，更新 60 幀 ring，
     * 滿了之後用 FrucSrvTriple.evaluateDowngrade 判斷要不要 TRIPLE ↔ DUAL。
     * 門檻與遲滯跟桌面版 frucsrvtriple.h／vkfruc.cpp 相同：30 幀降級、300 幀升回、30 秒或 600 幀 idle 冷卻。
     */
    private void recordSrvWarpTimeSample(double ms) {
        if (!srvTripleSession || !(ms > 0.0) || ms >= 1000.0) {
            return;
        }
        if (srvFirstSampleMs == 0) {
            srvFirstSampleMs = android.os.SystemClock.uptimeMillis();
        }
        srvWarpMsRing[srvWarpMsRingIdx] = ms;
        srvWarpMsRingIdx = (srvWarpMsRingIdx + 1) % SRV_WARP_RING;
        if (srvWarpMsRingFilled < SRV_WARP_RING) {
            srvWarpMsRingFilled++;
        }
        if (srvWarpMsRingFilled < SRV_WARP_RING) {
            return;
        }
        double sum = 0.0;
        for (int i = 0; i < SRV_WARP_RING; i++) {
            sum += srvWarpMsRing[i];
        }
        final double meanWarpMs = sum / SRV_WARP_RING;
        if (!srvSettled) {
            if (android.os.SystemClock.uptimeMillis() - srvFirstSampleMs < SRV_SETTLE_MS) {
                return;
            }
            srvSettled = true;
            Log.i(TAG, "[VIPLE-FRUC-SRV] warm-up over: srv_warp mean="
                    + String.format(java.util.Locale.US, "%.2f", meanWarpMs) + " ms, judging the ratio from now on");
            resetSrvTripleState();  // 開場的樣本不算
            return;
        }
        final boolean currentlyDowngraded = srvTripleDowngraded;
        final long now = android.os.SystemClock.uptimeMillis();
        final long sinceDowngradeMs = (srvLastDowngradeMs > 0 && now >= srvLastDowngradeMs)
                ? now - srvLastDowngradeMs : Long.MAX_VALUE;
        if (meanWarpMs < 1.0) {
            if (srvFramesBelowIdle < SRV_IDLE_FRAMES) {
                srvFramesBelowIdle++;
            }
        } else {
            srvFramesBelowIdle = 0;
        }
        final boolean inCooldown = sinceDowngradeMs < SRV_COOLDOWN_MS
                && srvFramesBelowIdle < SRV_IDLE_FRAMES;
        // 門檻一律以三倍時的主機幀率為準：降級後主機改送 1/2，sourceFps 會跟著變
        final int streamFps = srvOutputFps > 0 ? Math.max(1, srvOutputFps / 3) : 60;
        final int upgradeSamples = srvTimerSupported ? SRV_UPGRADE_FRAMES : SRV_UPGRADE_SAMPLES_STALL;
        final FrucSrvTriple.DowngradeAction act = FrucSrvTriple.evaluateDowngrade(
                meanWarpMs, streamFps, currentlyDowngraded, inCooldown,
                upgradeSamples, srvDowngradeState);
        if (act == FrucSrvTriple.DowngradeAction.DowngradeToDual) {
            srvTripleDowngraded = true;
            resetSrvTripleState();
            srvLastDowngradeMs = now;
            Log.i(TAG, "[VIPLE-FRUC-SRV] TRIPLE -> DUAL (ratio=2x, srv_warp mean="
                    + String.format(java.util.Locale.US, "%.2f", meanWarpMs) + "ms > "
                    + String.format(java.util.Locale.US, "%.2f", FrucSrvTriple.downgradeThresholdMs(streamFps))
                    + "ms threshold, " + FrucSrvTriple.kSrvDowngradeFrames + " frames)");
            // 主機改送 1/2，補一張仍是目標幀率；不改的話輸出只剩三分之二（120 變 80）
            requestHostFps(2, "GPU fits one interp per frame");
        } else if (act == FrucSrvTriple.DowngradeAction.UpgradeToTriple
                && srvTripleReturns < FrucSrvTriple.kMaxTripleReturns && tripleFitsOutput()) {
            srvTripleReturns++;
            srvTripleDowngraded = false;
            resetSrvTripleState();
            Log.i(TAG, "[VIPLE-FRUC-SRV] DUAL -> TRIPLE (ratio=3x, srv_warp mean="
                    + String.format(java.util.Locale.US, "%.2f", meanWarpMs) + "ms < "
                    + String.format(java.util.Locale.US, "%.2f", FrucSrvTriple.upgradeThresholdMs(streamFps))
                    + "ms threshold, " + upgradeSamples + " samples)");
            requestHostFps(3, "GPU fits two interps per frame again");
        }
    }

    /** 上一筆 TIME_ELAPSED 好了就收進來。連續讀到 0 代表這顆驅動的 32-bit 查詢沒有把奈秒交出來。 */
    private void pollSrvTimer() {
        if (!srvTimerPending || srvTimerQuery == 0) {
            return;
        }
        int[] avail = new int[1];
        GLES30.glGetQueryObjectuiv(srvTimerQuery, GL_QUERY_RESULT_AVAILABLE, avail, 0);
        if (avail[0] == 0) {
            if (++srvTimerMisses > 90) {
                srvTimerPending = false;
                srvTimerSupported = false;
                Log.w(TAG, "[VIPLE-FRUC-SRV] timer query never completed - using glFinish samples");
            }
            return;
        }
        srvTimerMisses = 0;
        int[] result = new int[1];
        GLES30.glGetQueryObjectuiv(srvTimerQuery, GL_QUERY_RESULT, result, 0);
        srvTimerPending = false;
        final long rawTicks = result[0] & 0xFFFFFFFFL;
        if (!srvTimerRawLogged) {
            srvTimerRawLogged = true;
            Log.i(TAG, "[VIPLE-FRUC-SRV] timer query raw ticks=" + rawTicks + " (GL_TIME_ELAPSED_EXT, expect nanoseconds)");
        }
        final double ms = rawTicks / 1_000_000.0;
        // 1080p 整張 warp 低於 0.05 ms 代表這顆驅動的查詢單位不是奈秒，或結果在工作完成前就回來。
        // 連續這樣就改用 glFinish 取樣（上限，含同步），不要把 0.00 寫進統計。
        if (!(ms >= 0.05) || ms >= 1000.0) {
            if (++srvTimerZeros > 30) {
                srvTimerSupported = false;
                Log.w(TAG, "[VIPLE-FRUC-SRV] timer query returned no usable time - using glFinish samples");
            }
            return;
        }
        srvTimerZeros = 0;
        noteSrvPassMs(ms, srvTimerPasses, false);
    }

    private void blitToScreen(int texId) {
        GLES31.glBindFramebuffer(GLES31.GL_FRAMEBUFFER, 0);
        // §ASPECT-1610：輸出 viewport 要用顯示 Surface 的實際尺寸，不是影片尺寸。延展時 Surface 固定成串流尺寸，
        // 兩者相同；沒勾延展時 Surface 跟 view 一樣大（例：3200x2000），用影片尺寸只會畫在左下角一塊，其餘是舊內容。
        // Vulkan 後端本來就用 swapchainExtent（vk_backend.c），這裡跟它對齊。
        int outW = width;
        int outH = height;
        if (eglDisplay != null && eglSurface != null) {
            EGL14.eglQuerySurface(eglDisplay, eglSurface, EGL14.EGL_WIDTH, eglSizeQuery, 0);
            EGL14.eglQuerySurface(eglDisplay, eglSurface, EGL14.EGL_HEIGHT, eglSizeQuery, 1);
            if (eglSizeQuery[0] > 0 && eglSizeQuery[1] > 0) {
                outW = eglSizeQuery[0];
                outH = eglSizeQuery[1];
            }
        }
        if (outW != lastBlitW || outH != lastBlitH) {
            lastBlitW = outW;
            lastBlitH = outH;
            Log.i(TAG, "[VIPLE-ASPECT] FRUC output surface " + outW + "x" + outH + " (video " + width + "x" + height + ")");
        }
        GLES31.glViewport(0, 0, outW, outH);

        GLES31.glUseProgram(blitProgram);
        GLES31.glActiveTexture(GLES31.GL_TEXTURE0);
        GLES31.glBindTexture(GLES31.GL_TEXTURE_2D, texId);
        GLES31.glUniformMatrix4fv(blitU_TexMatrix, 1, false, IDENTITY_MATRIX, 0);

        drawQuad(blitA_Position, blitA_TexCoord);
    }

    private void drawQuad(int posLoc, int texLoc) {
        quadVertices.position(0);
        GLES31.glVertexAttribPointer(posLoc, 2, GLES31.GL_FLOAT, false, 16, quadVertices);
        GLES31.glEnableVertexAttribArray(posLoc);

        quadVertices.position(2);
        GLES31.glVertexAttribPointer(texLoc, 2, GLES31.GL_FLOAT, false, 16, quadVertices);
        GLES31.glEnableVertexAttribArray(texLoc);

        GLES31.glDrawArrays(GLES31.GL_TRIANGLE_STRIP, 0, 4);

        GLES31.glDisableVertexAttribArray(posLoc);
        GLES31.glDisableVertexAttribArray(texLoc);
    }

    // §PERF-1113：「這張」變「上一張」改成交換兩個貼圖 id。兩張規格相同（createRgbaTexture），原本每張
    // 輸入影像都做一次全解析度 FBO blit（1080p 讀＋寫約 16 MB）。交換後的 currFrameTex 內容是更舊的
    // 一張，下一幀 convertOesToRgba 會整張覆寫；compute 的 sampler／image 綁定本來就每幀重綁。
    private void swapFrameTextures() {
        if (presenter != null) {
            // 上一張不再用（可能還在等著顯示，兩邊都放開才會被重寫）；下一張到了再拿新的
            texPool.release(prevFrameTex);
            prevFrameTex = currFrameTex;
            currFrameTex = 0;
            return;
        }
        int t = prevFrameTex;
        prevFrameTex = currFrameTex;
        currFrameTex = t;
    }

    // §PERF-1113：MV 場同理（v17 的時間預測只讀 prevMotionFieldTex）。下一幀 ME 會整張覆寫
    // motionFieldTex，讀寫之間有 runMotionEstimation 結尾的 barrier。
    private void swapMotionFieldTextures() {
        int t = prevMotionFieldTex;
        prevMotionFieldTex = motionFieldTex;
        motionFieldTex = t;
    }

    // §REVIEW-1215 R037：不修——destroy() 重複呼叫不是 idempotent；既有 GL 物件照舊不刪（§FRUC-SRV-3X 新增的第二張貼圖自行成對釋放）。
    @Override
    public void destroy() {
        logToFile("destroy: frames=" + frameCount + " interpolated=" + interpolatedCount);
        if (presenter != null) {
            // 先停顯示執行緒，視窗 surface 才能由這條執行緒收掉
            presenter.stop();
            presenter = null;
            interpFrameTex2 = 0;  // 屬於貼圖池，隨 context 一起釋放
        }
        if (eglDisplay != null && eglDisplay != EGL14.EGL_NO_DISPLAY &&
            eglContext != null && eglContext != EGL14.EGL_NO_CONTEXT &&
            eglSurface != null && eglSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext);
        }
        // §B-DUMP-ANDROID: flush + tear down dump GL resources before we
        // tear down the EGL context they were allocated against.
        if (frucDump != null) {
            try { frucDump.shutdown(); } catch (Throwable t) {
                Log.w(TAG, "frucDump.shutdown failed: " + t);
            }
            frucDump = null;
        }
        // §FRUC-SRV-3X：第二張補幀貼圖與 initTextures 的建立成對釋放（仍在同一個 EGL context 內）。
        if (interpFrameTex2 != 0) {
            GLES31.glDeleteTextures(1, new int[] { interpFrameTex2 }, 0);
            interpFrameTex2 = 0;
        }
        serverAssistedActive = false;
        if (logWriter != null) { logWriter.close(); logWriter = null; }
        if (inputSurface != null) { inputSurface.release(); inputSurface = null; }
        if (surfaceTexture != null) {
            // §PERF-1113：先摘掉 listener 再 release，之後才收通知執行緒
            surfaceTexture.setOnFrameAvailableListener(null);
            surfaceTexture.release();
            surfaceTexture = null;
        }
        if (frameAvailThread != null) {
            // §PERF-1113：listener 只會短暫拿 frameSyncLock，這裡沒有握著它，join 不會互等；
            // 加上逾時，萬一卡住也不拖住串流收尾。
            frameAvailThread.quitSafely();
            try {
                frameAvailThread.join(500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            frameAvailThread = null;
        }
        // §REVIEW-1104：銷毀 EGL 資源前確保解除 EGL Context 與 Surface 綁定
        if (eglDisplay != null && eglDisplay != EGL14.EGL_NO_DISPLAY) {
            EGL14.eglMakeCurrent(eglDisplay, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
        }
        if (eglSurface != null && eglSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglDestroySurface(eglDisplay, eglSurface);
        }
        if (offscreenSurface != null && offscreenSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglDestroySurface(eglDisplay, offscreenSurface);
            offscreenSurface = null;
        }
        if (eglContext != null && eglContext != EGL14.EGL_NO_CONTEXT) {
            EGL14.eglDestroyContext(eglDisplay, eglContext);
        }
        if (eglDisplay != null && eglDisplay != EGL14.EGL_NO_DISPLAY) {
            EGL14.eglTerminate(eglDisplay);
        }
        initialized = false;
    }

    private void logToFile(String msg) {
        Log.i(TAG, msg);
        if (logWriter != null) {
            logWriter.println(System.currentTimeMillis() + " " + msg);
            logWriter.flush();
        }
    }

    @Override
    public boolean isInitialized() { return initialized; }

    // --- Shader loading helpers ---

    // §REVIEW-1215 R037：不修——program 沒檢查 GL_LINK_STATUS；加檢查後任一品質等級 link 失敗就整個停用補幀，要實機確認各裝置都 link 得過。
    private int loadProgram(String vertAsset, String fragAsset) {
        String vertSrc = loadAsset(vertAsset);
        String fragSrc = loadAsset(fragAsset);
        int vert = compileShader(GLES31.GL_VERTEX_SHADER, vertSrc);
        int frag = compileShader(GLES31.GL_FRAGMENT_SHADER, fragSrc);
        int prog = GLES31.glCreateProgram();
        GLES31.glAttachShader(prog, vert);
        GLES31.glAttachShader(prog, frag);
        GLES31.glLinkProgram(prog);
        return prog;
    }

    private int loadComputeProgram(String asset) {
        return loadComputeProgramWithQuality(asset, -1);
    }

    private int loadComputeProgramWithQuality(String asset, int quality) {
        String src = loadAsset(asset);
        if (quality >= 0) {
            // Inject #define QUALITY_LEVEL after #version line
            int versionEnd = src.indexOf('\n');
            if (versionEnd > 0) {
                src = src.substring(0, versionEnd + 1)
                    + "#define QUALITY_LEVEL " + quality + "\n"
                    + src.substring(versionEnd + 1);
            }
        }
        int shader = compileShader(GLES31.GL_COMPUTE_SHADER, src);
        int prog = GLES31.glCreateProgram();
        GLES31.glAttachShader(prog, shader);
        GLES31.glLinkProgram(prog);
        return prog;
    }

    private int compileShader(int type, String source) {
        int shader = GLES31.glCreateShader(type);
        GLES31.glShaderSource(shader, source);
        GLES31.glCompileShader(shader);
        int[] status = new int[1];
        GLES31.glGetShaderiv(shader, GLES31.GL_COMPILE_STATUS, status, 0);
        if (status[0] == 0) {
            String log = GLES31.glGetShaderInfoLog(shader);
            Log.e(TAG, "Shader compile failed: " + log);
            GLES31.glDeleteShader(shader);
            throw new RuntimeException("Shader compile failed: " + log);
        }
        return shader;
    }

    private String loadAsset(String path) {
        try {
            InputStream is = context.getAssets().open(path);
            BufferedReader reader = new BufferedReader(new InputStreamReader(is));
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = reader.readLine()) != null) {
                sb.append(line).append('\n');
            }
            reader.close();
            return sb.toString();
        } catch (IOException e) {
            throw new RuntimeException("Failed to load asset: " + path, e);
        }
    }
}
