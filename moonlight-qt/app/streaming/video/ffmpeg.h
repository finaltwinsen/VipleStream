#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <QQueue>
#include <set>
#include <vector>

#include "../bandwidth.h"
#include "../frucsession.h"  // §FRUC-SESSION
#include "lowrecvcause.h"  // §LOWRECV-HOST
#include "decoder.h"
#include "../vr/vrframemeta.h"
#include "../vr/vrdecodeverify.h"
#include "../vr/vrdualpair.h"  // §VR-DUAL-EYE
#include "../vr/vrdecstall.h"  // §VR-DUAL-AV1
#include "../vr/vrdechang.h"  // §VR-DEC-HANG
#include "../vr/vrlosshold.h"  // §VR-LOSS-HOLD-SHOW

#include <memory>
#include "ffmpeg-renderers/renderer.h"
#include "ffmpeg-renderers/pacer/pacer.h"
#include "pyrowave_decoder_bridge.h"

extern "C" {
#include <libavcodec/avcodec.h>
}


class FFmpegVideoDecoder : public IVideoDecoder {
public:
    FFmpegVideoDecoder(bool testOnly);
    virtual ~FFmpegVideoDecoder() override;
    virtual bool initialize(PDECODER_PARAMETERS params) override;
    virtual bool isHardwareAccelerated() override;
    virtual bool isAlwaysFullScreen() override;
    virtual bool isHdrSupported() override;
    virtual int getDecoderCapabilities() override;
    virtual int getDecoderColorspace() override;
    virtual int getDecoderColorRange() override;
    virtual QSize getDecoderMaxResolution() override;
    virtual int submitDecodeUnit(PDECODE_UNIT du) override;
    virtual void renderFrameOnMainThread() override;
    virtual void setHdrMode(bool enabled) override;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info) override;

    virtual IFFmpegRenderer* getBackendRenderer();

    // §DEC-NOMEM：主執行緒在刪掉這個實例之前讀。解碼執行緒寫。
    struct NomemFacts {
        bool hardware = false;               // isHardwareAccelerated()，解碼執行緒一開始記下來
        bool sawEnomem = false;              // 這一輪送出或取出失敗出現過 AVERROR(ENOMEM)
        bool consistentFailureReset = false; // 連續失敗達到門檻，已要求重建
        bool decodedAnyFrame = false;        // 解碼器交出過至少一張
    };
    NomemFacts nomemFacts() const;

    // §DEC-NOMEM：這個行程有沒有硬體解碼器回過 ENOMEM（跨實例）。
    // 有硬體解碼器交出第一張才清掉。主執行緒在重建失敗時讀。
    static bool hardwareDecoderNomemSeen();
    // §VR-DUAL-AV1：探測雙 AV1 硬解失敗時還原，避免汙染後續單路解碼器狀態
    static void clearHardwareDecoderNomemSeen();

    // §DEC-ABANDON-EXIT：這個行程放生過幾條卡在硬體解碼器的執行緒（跨實例）。
    // 行程離開時 main.cpp 讀它決定要不要跳過會碰到它們的解構路徑。
    static uint32_t abandonedDecoderCount();

    // §SF-PROBE（M2a）：借出啟動測試用的單一 IDR 測試幀（全部 720p，見
    // ffmpeg_videosamples.cpp），給 v4l2-probe 的 header-test 用。videoFormat 是
    // Limelight.h 的 VIDEO_FORMAT_*；沒有對應測試幀時回 false、*data／*length 清零。
    // 回傳的指標指向靜態資料，呼叫端不可釋放、不可修改。
    static bool getTestFrameData(int videoFormat, const uint8_t** data, size_t* length);

private:
    enum class TestMode {
        // No test frame and prepare for rendering
        NoTesting,

        // Submit only the test frame and do not prepare for rendering
        TestFrameOnly,

        // Submit the test frame and prepare for rendering
        TestFrame
    };

    // §LOGHYG-A5 — initialize() 本體；public initialize() 變薄殼，
    // 負責依「前次是否失敗」決定 av_log level 再轉呼叫這裡。
    bool initializeInternal(PDECODER_PARAMETERS params);

    bool initializePyroWave(PDECODER_PARAMETERS params);

    bool completeInitialization(const AVCodec* decoder,
                                enum AVPixelFormat requiredFormat,
                                PDECODER_PARAMETERS params,
                                TestMode testMode,
                                bool useAlternateFrontend);

    void stringifyVideoStats(VIDEO_STATS& stats, char* output, int length);

    void logVideoStats(VIDEO_STATS& stats, const char* title);

    void addVideoStats(VIDEO_STATS& src, VIDEO_STATS& dst);

    bool createFrontendRenderer(PDECODER_PARAMETERS params, bool useAlternateFrontend);

    static
    bool isDecoderMatchForParams(const AVCodec *decoder, PDECODER_PARAMETERS params);

    static
    bool isZeroCopyFormat(AVPixelFormat format);

    static
    int getAVCodecCapabilities(const AVCodec *codec);

    bool tryInitializeHwAccelDecoder(PDECODER_PARAMETERS params,
                                     int pass,
                                     QSet<const AVCodec*>& terminallyFailedHardwareDecoders);

    bool tryInitializeNonHwAccelDecoder(PDECODER_PARAMETERS params,
                                        bool requireZeroCopyFormat,
                                        QSet<const AVCodec*>& terminallyFailedHardwareDecoders);

    bool tryInitializeRendererForUnknownDecoder(const AVCodec* decoder,
                                                PDECODER_PARAMETERS params,
                                                bool tryHwAccel);

    bool tryInitializeRenderer(const AVCodec* decoder,
                               enum AVPixelFormat requiredFormat,
                               PDECODER_PARAMETERS params,
                               const AVCodecHWConfig* hwConfig,
                               IFFmpegRenderer::InitFailureReason* failureReason,
                               std::function<IFFmpegRenderer*()> createRendererFunc);

    IFFmpegRenderer* createHwAccelRenderer(const AVCodecHWConfig* hwDecodeCfg, int pass, int videoFormat);

    bool initializeRendererInternal(IFFmpegRenderer* renderer, PDECODER_PARAMETERS params);

    static bool isSeparateTestDecoderRequired(const AVCodec* decoder);

    // §REVIEW-1119：回傳 true 代表解碼執行緒被放生。呼叫端不要再讀它還可能寫入的成員。
    bool reset();

    void writeBuffer(PLENTRY entry, int& offset);

    static
    enum AVPixelFormat ffGetFormat(AVCodecContext* context,
                                   const enum AVPixelFormat* pixFmts);

    void decoderThreadProc();

    // §VR：以 pts 配對解出的幀與 0x81 metadata，並讓 m_FrameInfoQueue 對齊到同一幀。
    // 回傳 false 代表這一幀被注入的「decoder 吞幀」丟掉。
    bool vrPairDecodedFrame(AVFrame* frame);
    // §VR：recovery=intra 時解碼錯誤先送 LOSS（連續 3 次才退回 IDR）。回傳 true
    // 表示已送 LOSS、呼叫端不必要 IDR。
    bool vrHandleDecodeError(int frameNumber);
    // §VR-AV1-LOSS：恢復點送進 decoder 之後還吞幀／不出畫面時，照 VrDecodeVerify 的決定回報 LOSS 或要 IDR
    void vrApplyVerifyAction(VrDecodeVerify::Action action, uint32_t first, uint32_t last, const char* why);
    void vrLogVerifyFinal();

    // ── §VR-DUAL-EYE（2026-12-05）：一幀兩張影像，左眼走 m_VideoDecoderCtx、右眼走 m_RightCtx。m_VrDual 是 false 時這一段都不執行 ──
    // 照左眼的設定開第二個解碼器（completeInitialization 在左眼那個開好之後呼叫；options 是左眼那一份的副本）
    bool vrDualOpenRight(const AVCodec* decoder, AVDictionary** options);
    // 把 m_Pkt（整幀）切成兩段，各送進一個解碼器。回傳值同 avcodec_send_packet：任何一隻眼失敗就是失敗
    int vrDualSend(PDECODE_UNIT du);
    // 取代 avcodec_receive_frame：兩隻眼都出來了才回 0，frame＝左眼、右眼掛在它上面
    int vrDualReceive(AVFrame* frame);
    // 把一個解碼器裡已經好的輸出搬進 m_DualQueue；回傳最後的狀態（平常是 AVERROR(EAGAIN)）
    int vrDualDrain(int eye);
    void vrDualLogIfDue(uint64_t nowUs);
    static
    enum AVPixelFormat ffGetFormatRight(AVCodecContext* context, const enum AVPixelFormat* pixFmts);

    // §DEC-NOMEM：硬體解碼器這一輪第一次 ENOMEM 印一行，並記下「出現過 ENOMEM」。
    void noteHardwareDecodeEnomem(int frameNumber);
    // §DEC-NOMEM：解出過任何一張，通知 Session 把連續「開不起來」歸零。
    void noteDecodedFrame();
    // §DEC-NOMEM：一張都沒交出且出現過 ENOMEM 時門檻是 3，否則是 20。
    // 失敗被 IDR 間隔卡住（約 0.85 秒一次），20 次要約 17 秒。
    int failedDecodesResetThreshold() const;
    // §DEC-NOMEM：行程層級。第一次設成 true 才印 phase（open／test decode／decode）。
    static void noteProcessHardwareNomem(const char* phase);

    static int decoderThreadProcThunk(void* context);

    // §SF-FREEZE：凍結診斷 watchdog（Windows 只記錄、不重建）。解碼執行緒可能卡在 FFmpeg 裡出不來，
    // 所以另開一條執行緒定時檢查「多久沒出幀」並印出解碼／render 兩端的相位。
    static int freezeWatchdogThunk(void* context);
    void freezeWatchdogProc();
    SDL_Thread* m_FreezeWatchdogThread = nullptr;
    SDL_atomic_t m_FreezeWatchdogQuit {};
    SDL_sem* m_FreezeWatchdogWake = nullptr;   // reset() 立刻叫醒，不必等輪詢間隔

    AVPacket* m_Pkt;
    AVCodecContext* m_VideoDecoderCtx;
    enum AVPixelFormat m_RequiredPixelFormat;
    // §PERF-1113：位元流直接組進有參照計數的緩衝區（m_Pkt->buf），avcodec_send_packet 就只加參照、不再整包配置＋複製。
    // 緩衝區在 FFmpeg 還扣著時不能重寫，所以從 pool 拿、送完就放掉自己的參照（原本是一塊 QByteArray 重複用）
    AVBufferPool* m_PktBufPool = nullptr;
    int m_PktBufPoolSize = 0;
    // §SF-PARAMSETS：v4l2m2m decoder 目前這個實例吃過的 VPS/SPS/PPS（見 submitDecodeUnit）
    QByteArray m_V4l2ParamSets;
    const AVCodecHWConfig* m_HwDecodeCfg;
    // §REVIEW-1203 #41：VkFrucRenderer(VAAPI_VK) 這次初始化失敗（FRUC 資源沒建起來）→
    // 之後同一個解碼器實例的 VAAPI hwaccel 改用純 VAAPIRenderer，不再選會黑畫面的 VAAPI_VK。
    bool m_VaapiVkCompositeFailed = false;
    IFFmpegRenderer* m_BackendRenderer;
    IFFmpegRenderer* m_FrontendRenderer;
    int m_ConsecutiveFailedDecodes;
    // §DEC-NOMEM：這個實例的紀錄。解碼執行緒寫、主執行緒在刪除前讀。
    std::atomic<bool> m_NomemHw{false};
    std::atomic<bool> m_SawDecodeEnomem{false};
    std::atomic<bool> m_ConsistentFailureReset{false};
    std::atomic<bool> m_DecodedAnyFrame{false};
    std::atomic<bool> m_NomemLogged{false};
    // §DEC-NOMEM：行程層級，不跟這個實例一起死。定義在 ffmpeg.cpp。
    static std::atomic<bool> s_HwDecoderNomemSeen;
    // §DEC-ABANDON-EXIT：行程層級，不跟這個實例一起死。定義在 ffmpeg.cpp。
    static std::atomic<uint32_t> s_AbandonedDecoderCount;
    Pacer* m_Pacer;
    BandwidthTracker m_BwTracker;
    VIDEO_STATS m_ActiveWndVideoStats;
    VIDEO_STATS m_LastWndVideoStats;
    VIDEO_STATS m_GlobalVideoStats;
    std::set<IFFmpegRenderer::RendererType> m_FailedRenderers;

    // §REVIEW-1215 R069：不修——看門狗執行緒只拿這兩個數去印 log（不參與判斷），解碼執行緒在寫，嚴格說是資料競爭。
    // 改成 std::atomic 就不能直接傳給 SDL_Log 的可變參數，十幾處都要改成 .load()，換來的只是診斷數字。
    int m_FramesIn;
    int m_FramesOut;

    int m_LastFrameNumber;
    int m_StreamFps;
    FrucSession::FullRateWatch m_FullRateWatch;  // 每秒統計那條執行緒用
    int m_OriginalVideoWidth;
    int m_OriginalVideoHeight;
    int m_VideoFormat;

    // §LOGHYG-NET10 (v1.5.268) — [VIPLE-NET]/[VIPLE-RATIO] 每秒 2 行改為
    // 每 10 秒 1-2 行彙總。每秒統計照算並存入 ring；異常秒（低收/丟包/
    // 慢解碼/hostLat 突波）立即用原格式印出，並在進入異常時回補前 3 秒
    // (pre) 行，保留秒級斜坡診斷力。
    struct NetSecondSample {
        uint32_t receivedFrames;
        uint32_t decodedFrames;
        uint32_t networkDroppedFrames;
        uint32_t totalFrames;
        uint32_t hostRepeatFrames;  // §LOGHYG-NET10：host 沒附時戳＝重送上一張的幀
        uint32_t hostLatFrames;       // 這一秒有附處理延遲的幀（判斷「0」可不可解讀）
        uint32_t pacerDroppedFrames;  // 這一秒 client 主動丟掉的幀（解碼後沒呈現）
        double decodeMeanMs;
        double hostLatAvgMs;   // < 0 = 該秒無 host latency 回報（印 n/a）
        bool flushed;          // 已印過秒級行（pre-flush 不重印）
    };
    static constexpr int k_NetRingSize = 10;
    NetSecondSample m_NetRing[k_NetRingSize] = {};
    int m_NetRingHead = 0;             // 下一寫入位置
    int m_NetRingCount = 0;            // 有效格數（<= k_NetRingSize）
    int m_Ratio10LastKey = -1;         // §LOGHYG-RATIO10：上次印的模式＋倍率＋主機幀率
    int m_Ratio10Skipped = 0;
    int m_NetSecsSinceAggregate = 0;   // 距上次 [VIPLE-NET10] 的非暖機秒數
    uint64_t m_NetWindowSeq = 0;       // stream (re)start 起算的視窗序號
    bool m_NetAnomalyActive = false;   // 連續異常期間每秒照印

    void logNetSecondLine(const NetSecondSample& s,
                          const char* prefix, const char* suffix) const;

    // VipleStream v1.4.152 §R2-β-2 + v1.4.153 §R2-γ-5: recv-ratio adaptive controller.
    // ACTIVE: §LOGHYG-WARN 60 秒滑動視窗警告（見下方 m_LowRecvWindowBits 區塊）。
    // PASSIVE: above80 / below70 / below40 hysteresis counters drive ratio switch.
    // v1.4.170 §R2-θ: metric changed from recv/server_fps to recv/display_Hz so
    // the controller actually targets display refresh alignment (server fps may
    // not equal display Hz — see plan 167-128-2x-1x-wiggly-lantern).  Counters
    // reused, semantics now "recv against display × X%".
    // §LOGHYG-WARN (v1.5.268) — 取代舊的「連續 5 秒 streak + 永久靜音」：
    // 近 60 秒內 recv%<80 的秒數 ≥ 42 才警告、冷卻 300 秒可重警，並依視窗
    // 內 networkDropped 分流 SERVER_LIMITED（伺服器產幀不足）vs 網路型；主機有回報判定時再分出 CONTENT_SLOW（§LOWRECV-HOST）。
    uint64_t m_LowRecvWindowBits = 0;  // 每秒 1 bit：該秒 recv% < 80
    uint32_t m_WarnWndRecv[60] = {};   // 該秒 receivedFrames
    uint32_t m_WarnWndDrop[60] = {};   // 該秒 networkDroppedFrames
    LowRecv::HostSays m_WarnWndHost[60] = {};  // §LOWRECV-HOST：該秒主機自己的判定（0x5511）
    uint32_t m_WarnWndDup[60] = {};    // §LOGHYG-NET10：該秒 host 重送幀（hostRepeatFrames）
    // §LOGHYG-NET10：這個 session 的 host 至少回報過一次非 0 的處理延遲。只有這樣，
    // 「延遲 = 0」才能解讀成「重送上一張」；舊 host／不報延遲的擷取路徑整場都是 0。
    bool m_HostLatReported = false;
    int m_WarnWndIdx = 0;
    int m_WarnWndFill = 0;
    int m_RatioWarnCooldownSec = 0;    // > 0 遞減；歸零才可再警
    int m_RatioWarnOverlayHideSec = 0; // > 0 遞減；歸零時收掉畫面通知
    // SERVER_LIMITED 常見於靜態畫面省流（damage-based 擷取），overlay 每
    // session 最多一次，之後只記 log，避免每次冷卻到期就跳畫面通知。
    bool m_RatioWarnSrvLtdOverlayShown = false;
    // OverlayStatusUpdate 是多方共用的單一 slot；倒數收掉前先比對文字仍是
    // 自己寫的那份，避免誤關別人的常駐通知（如 gamepad mouse mode）。
    char m_RatioWarnLastMsg[512] = {};
    int m_RecvAbove80Seconds = 0;  // recv ≥ 95% of display_Hz → step ratio down
    int m_RecvBelow70Seconds = 0;  // recv < 80% of display_Hz → bump to 2x
    int m_RecvBelow40Seconds = 0;  // recv < 40% of display_Hz → bump to 3x
    // v1.4.170 §R2-θ — cooldown after LiRequestFpsChange.  Server encoder
    // reconfig takes ~100-500ms; during that window received_fps will dip
    // briefly even though the request landed.  We block further ratio
    // transitions for 5s to avoid encoder-reconfig oscillation.
    int m_FpsChangeCooldownSec = 0;
    bool m_NeedsSpsFixup;
    // §PERF-R3（2026-11-26）：H.264 SPS 修正的結果快取。修正是輸入位元組的確定性函式，
    // 同一份 SPS（整段逐位元組相同）就直接貼上次的輸出，省掉每個 IDR 的 h264_new／解析／重寫。只在 writeBuffer（送解碼單元的那條執行緒）存取
    QByteArray m_SpsFixupIn;
    QByteArray m_SpsFixupOut;
    bool m_TestOnly;
    TestMode m_CurrentTestMode;
    // §DEC-VERBOSE-RETEST（12-06）：最近一次 completeInitialization 的測試幀在硬體解碼時失敗（不含 ENOMEM）
    bool m_TestDecodeHwFailed = false;
    SDL_Thread* m_DecoderThread;
    SDL_atomic_t m_DecoderThreadShouldQuit;
    // §DEC-JOIN-TIMEOUT（2026-11-09）：解碼執行緒已經結束（reset() 等它最多 3 秒，卡在硬體解碼器裡就放生）
    std::atomic<bool> m_DecoderThreadExited{false};
    // §DEC-STUCK-RESET（2026-11-11）：看門狗已確認解碼執行緒卡在送封包，reset() 不必等滿 3 秒
    // §VR-DEC-HANG：「吃得下、吐不出」時執行緒停得下來，但關閉解碼器一樣可能卡在驅動裡——也立這個旗標，reset() 才會限時關閉
    std::atomic<bool> m_DecoderKnownStuck{false};
    bool closeDecodersWithTimeout(int timeoutMs);  // §VR-DEC-HANG
    // §DEC-ABANDON：這個實例的解碼執行緒被放生了沒有（獨立於物件的生命期，見 ffmpeg.cpp 的 parkIfAbandoned）
    // §REVIEW-1119：改成三個旗標的交接（見 ffmpeg.cpp 的 decEnterBlocking）。只看「放生了沒」不夠：旗標立起來的當下
    // 那條執行緒可能正在跑我們自己的程式（剛過檢查、正要送幀），reset() 接著刪 Pacer、清佇列就是釋放後使用。
    // inBlocking＝它正在 avcodec_send_packet／avcodec_receive_frame 裡；parked＝它已經看到放生、原地停住了。
    // reset() 最多等 2 秒讓這兩者之一成立。
    // §REVIEW-1213 H11：原註解寫「只在兩者之一成立才釋放」，實際是等不到也照樣往下做。inBlocking 也涵蓋 PyroWave 的
    // submitDecodeUnit（放生時 bridge 一律留著不刪）；inPacer＝它正在 m_Pacer->submitFrame 裡。等不到（gate 失敗）時
    // reset() 不刪 Pacer、不刪 PyroWave bridge、不清兩個佇列，寧可漏掉，也不讓那條執行緒回來碰已釋放的物件。
public:
    struct DecThreadGate {
        std::atomic<bool> abandoned{false};
        std::atomic<bool> inBlocking{false};
        std::atomic<bool> parked{false};
        std::atomic<bool> inPacer{false};  // §REVIEW-1213 H11
    };
private:
    std::shared_ptr<DecThreadGate> m_AbandonFlag = std::make_shared<DecThreadGate>();

    // Data buffers in the queued DU are not valid
    QQueue<DECODE_UNIT> m_FrameInfoQueue;

    std::unique_ptr<PyroWaveDecoderBridge> m_PyroWaveBridge;
    QQueue<AVFrame*> m_PyroWaveFrameQueue;
    // §PYROWAVE-SKIP-STALE（2026-10-29）：解碼跟不上時跳過已經有更新幀在後面等的舊幀（decoder thread 專用）
    bool pyroWaveSkipStale(VIDEO_FRAME_HANDLE handle, PDECODE_UNIT du);
    uint32_t m_PwStaleSkipped = 0;
    int m_PwStaleMaxDepth = 0;
    uint64_t m_PwStaleWindowUs = 0;

    // §VR（M1a）：VR session 的串流 decoder 才建立（test decoder 永遠是 nullptr）
    std::unique_ptr<VrFrameMetaTracker> m_VrTracker;
    int m_VrConsecutiveDecodeErrors;
    // §VR-AV1-LOSS：恢復之後 decoder 有沒有真的出畫面（只在有 m_VrTracker 的 decoder 上用；decoder 執行緒專用）
    VrDecodeVerify m_VrVerify;
    // §VR-AV1-LOSS：輸出核對升級成「要 IDR」了，下一次 submitDecodeUnit 結束時回 DR_NEED_IDR（common-c 清掉佇列、停送到 IDR、
    // 發 IDR 請求）。只在 decoder 執行緒讀寫
    bool m_VrNeedIdr = false;

    // §VR-DUAL-EYE（除了建立與 reset()，都只在 decoder 執行緒用）
    bool m_VrDual = false;                  // 這個 decoder 收的是一幀兩張影像
    AVCodecContext* m_RightCtx = nullptr;
    AVPacket* m_RightPkt = nullptr;
    QByteArray m_RightParamSets;            // 同 m_V4l2ParamSets，右眼那一段的
    VrDualEye::PairQueue m_DualQueue;
    VrDualEye::Stats m_DualStats;           // 10 秒視窗
    VrDualEye::Stats m_DualTotal;           // 整場
    uint64_t m_DualLogUs = 0;
    int m_DualPendingErr = 0;               // 送的途中就取到的錯誤，留給下一次 vrDualReceive 回報
    int64_t m_DualLastSent = -1;            // 最後送進去的幀號
    int m_DualOutstanding[2] = {};          // 每隻眼送進去、還沒出來的張數（0 就不問輸出）
    struct DualSend { int64_t pts; uint64_t us[2]; bool keyframe; };
    DualSend m_DualSent[32] = {};           // 最近幾張送進去的時刻（以幀號為索引）
    VrDualDecStall m_VrDualDecStall;        // §VR-DUAL-AV1：雙眼解碼器卡住偵測
    VrDecHang m_VrDecHang;                  // §VR-DEC-HANG：長時間沒有進展就重建（解碼執行緒記、看門狗判斷）
    bool m_DualStallTriggered = false;      // vrDualDrain 觸發、待解碼執行緒處理的旗標
    VrDualDecStall::Decision m_DualStallDecision {};
    int m_DualStallFrame = 0;
    int m_DualStallPending = 0;
    uint64_t m_DualStallAtUs = 0;
    bool m_DualLoggedBad = false;
    // M4a R1：PCVR 走 XR projection 時，查不到 0x81 meta 的幀要丟（沒有 render pose 就無法正確投影）
    bool m_VrDropOnMetaMiss = false;
    uint32_t m_VrMetaMissDropped = 0;
    // §REVIEW-1119：vrPairDecodedFrame 回 false 的原因是「查不到 meta」（這一幀真的出來了）而不是測試用的注入吞幀。只有解碼執行緒讀寫
    bool m_VrPairMetaMiss = false;
    // §VR-LOSS-HOLD-SHOW：丟張後解出來、還沒乾淨的畫面不顯示（見 vrlosshold.h）。只有解碼執行緒讀寫
    VrLossHold::Gate m_VrLossHold;
    bool m_VrPairHeld = false;
    void vrLossHoldLogIfDue(uint64_t nowUs);     // vrPairDecodedFrame 回 false 的原因是暫停顯示（這一幀真的出來了，同 m_VrPairMetaMiss 的處理）
    uint64_t m_VrLossHoldLogUs = 0;
    VrLossHold::Gate::Stats m_VrLossHoldLogged {};
    VIPLE_VR_FRAME_META m_VrPendingMeta {};
    bool m_VrPendingMetaValid = false;
    int64_t m_VrPendingMetaFrame = 0;

    // §VIPLE-2D-PERF：平面非 VR 串流每 10 秒印出延遲摘要
    bool isVrSession() const;
    void recordHostSample(double hostMs);
    void recordRttSample(double rttMs);
    void recordDecodeSample(double decodeMs);
    void onPacerRendered(uint64_t beforeRender, uint64_t afterRender, const AVFrame* frame);  // §VIPLE-2D-PERF
    void recordPacerRenderSamples(double queueMs, double renderMs, double totalMs);
    void log2DPerfSummary(uint64_t nowUs);

    std::mutex m_2DPerfMutex;
    std::vector<double> m_2DPerfHostSamples;
    std::vector<double> m_2DPerfRttSamples;
    std::vector<double> m_2DPerfDecodeSamples;
    std::vector<double> m_2DPerfQueueSamples;
    std::vector<double> m_2DPerfRenderSamples;
    std::vector<double> m_2DPerfTotalSamples;
    uint32_t m_2DPerfFrames = 0;
    uint32_t m_2DPerfNetDrop = 0;
    uint32_t m_2DPerfPacerDrop = 0;
    uint64_t m_2DPerfWindowStartUs = 0;

    static const uint8_t k_H264TestFrame[];
    static const uint8_t k_HEVCMainTestFrame[];
    static const uint8_t k_HEVCMain10TestFrame[];
    static const uint8_t k_AV1Main8TestFrame[];
    static const uint8_t k_AV1Main10TestFrame[];
    static const uint8_t k_h264High_444TestFrame[];
    static const uint8_t k_HEVCRExt8_444TestFrame[];
    static const uint8_t k_HEVCRExt10_444TestFrame[];
    static const uint8_t k_AV1High8_444TestFrame[];
    static const uint8_t k_AV1High10_444TestFrame[];

};
