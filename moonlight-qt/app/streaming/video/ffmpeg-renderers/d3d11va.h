#pragma once

#include "renderer.h"

#include <atomic>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <string>
#include <d3d11_4.h>
#include <dxgi1_6.h>

extern "C" {
#include <libavutil/hwcontext_d3d11va.h>
}

#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "srvwarp_layout.h"  // §FRUC-VIDEO-RECT：影片在補幀貼圖上的範圍
#include "../../frucresize.h"  // §REVIEW-1224 P6-8：補幀貼圖的大小
#include "../../frucpresentpace.h"  // §REVIEW-1224 P6-1／P6-2：補幀的送出節拍
#include "upscale_auto.h"  // §UPSCALE-AUTO：依實測成本選放大檔位

class D3D11VARenderer : public IFFmpegRenderer
{
public:
    D3D11VARenderer(int decoderSelectionPass);
    virtual ~D3D11VARenderer() override;
    virtual bool initialize(PDECODER_PARAMETERS params) override;
    virtual bool prepareDecoderContext(AVCodecContext* context, AVDictionary**) override;
    virtual bool prepareDecoderContextInGetFormat(AVCodecContext* context, AVPixelFormat pixelFormat) override;
    virtual void renderFrame(AVFrame* frame) override;
    virtual void notifyOverlayUpdated(Overlay::OverlayType) override;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO stateInfo) override;
    virtual void waitToRender() override;
    virtual int getRendererAttributes() override;
    virtual int getDecoderCapabilities() override;
    virtual InitFailureReason getInitFailureReason() override;

    // VipleStream: FRUC stats & control
    virtual bool isFRUCActive() const override;
    virtual bool lastFrameHadFRUCInterp() const override;
    virtual int lastFrameInterpolatedCount() const override;  // §FRUC-SRV-3X：三倍每真幀補 2 張
    virtual int effectiveFrucRatio() const override;          // §FRUC-SRV-3X：2x／3x 給浮層與 log 用
    virtual void setEffectiveFrucRatio(int ratio) override;
    virtual const char* getFRUCBackendName() const override;
    // §UPSCALE-2D／§UPSCALE-AUTO：效能浮層顯示目前放大方式與量到的成本。
    virtual const char* getUpscalerName() const override;
    virtual void toggleFRUC() override;
    // §FRUC-SESSION：會照主機的向量補幀。資源在第一張畫面才建，建不起來時由 renderFrame() 告訴狀態機
    virtual bool canInterpolate() const override { return true; }

    enum PixelShaders {
        GENERIC_YUV_420,
        GENERIC_AYUV,
        GENERIC_Y410,
        GENERIC_YUV_420_BICUBIC,      // §UPSCALE-2D：Catmull-Rom YUV420
        GENERIC_YUV_420_BICUBIC_CAS,  // §UPSCALE-AUTO：Catmull-Rom + CAS YUV420
        _COUNT
    };

private:
    static void lockContext(void* lock_ctx);
    static void unlockContext(void* lock_ctx);

    bool setupRenderingResources();
    std::vector<DXGI_FORMAT> getVideoTextureSRVFormats();
    bool setupFrameRenderingResources(AVHWFramesContext* framesContext);
    bool setupSwapchainDependentResources();
    bool setupVideoTexture(AVHWFramesContext* framesContext); // for !m_BindDecoderOutputTextures
    bool setupTexturePoolViews(AVHWFramesContext* framesContext); // for m_BindDecoderOutputTextures
    void renderOverlay(Overlay::OverlayType type);
    bool createOverlayVertexBuffer(Overlay::OverlayType type, int width, int height, Microsoft::WRL::ComPtr<ID3D11Buffer>& newVertexBuffer);
    void bindColorConversion(bool frameChanged, AVFrame* frame);
    void bindVideoVertexBuffer(bool frameChanged, AVFrame* frame);
    void renderVideo(AVFrame* frame);
    // VipleStream: resize the D3D11 viewport. Used to switch between
    // FRUC-RT-sized (stream res) and swap-chain-sized (display res)
    // rendering within a single frame.
    void setViewport(int width, int height);
    bool resolveAdapterForWindow(SDL_Window* window, int displayIndex, int* adapterIndex);
    bool checkDecoderSupport(IDXGIAdapter* adapter);
    bool createDeviceByAdapterIndex(int adapterIndex, bool* adapterNotFound = nullptr);
    bool setupSharedDevice(IDXGIAdapter1* adapter);
    bool createSharedFencePair(UINT64 initialValue,
                               ID3D11Device5* dev1, ID3D11Device5* dev2,
                               Microsoft::WRL::ComPtr<ID3D11Fence>& dev1Fence,
                               Microsoft::WRL::ComPtr<ID3D11Fence>& dev2Fence);

    int m_DecoderSelectionPass;
    int m_DevicesWithFL11Support;
    int m_DevicesWithCodecSupport;

    enum class SupportedFenceType {
        None,
        NonMonitored,
        Monitored,
    };

    Microsoft::WRL::ComPtr<IDXGIFactory5> m_Factory;
    int m_AdapterIndex;
    Microsoft::WRL::ComPtr<ID3D11Device5> m_RenderDevice, m_DecodeDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> m_RenderDeviceContext, m_DecodeDeviceContext;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_RenderSharedTextureArray;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> m_SwapChain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_RenderTargetView;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_VideoBlendState;
    Microsoft::WRL::ComPtr<ID3D11BlendState> m_OverlayBlendState;

    SupportedFenceType m_FenceType;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_DecodeD2RFence, m_RenderD2RFence;
    UINT64 m_D2RFenceValue;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_DecodeR2DFence, m_RenderR2DFence;
    UINT64 m_R2DFenceValue;
    SDL_mutex* m_ContextLock;
    SDL_mutex* m_RenderLock;  // REVIEW-1111: held for the whole of renderFrame and while the swapchain is resized
    bool m_BindDecoderOutputTextures;

    DECODER_PARAMETERS m_DecoderParams;
    DXGI_FORMAT m_TextureFormat;
    int m_DisplayWidth;
    int m_DisplayHeight;
    // §UPSCALE-2D：目前 viewport 的大小（FRUC 中間 RT 是串流解析度，
    // 直接輸出才是顯示解析度）。判斷要不要用高品質 shader 時要看這個，
    // 不能只看 m_DisplayWidth，否則 FRUC 的 1:1 中繼渲染會被多濾一次。
    int m_ViewportWidth = 0;
    int m_ViewportHeight = 0;
    // VipleStream: FRUC render targets live at stream resolution (fruW x fruH).
    // When rendering video into them, the D3D viewport must match the RT size —
    // otherwise D3D clips the vertex-shader output to the RT bounds and only
    // the top-left stream_res/display_res fraction of the video ends up in the
    // FRUC texture, which blitFRUCTexture then stretches to full-screen giving
    // the visible "zoomed upper-left corner" aspect bug.
    int m_FrucTextureWidth = 0;
    int m_FrucTextureHeight = 0;
    // §REVIEW-1224 P6-8：視窗放大後補幀貼圖跟著放大。只在繪製執行緒用
    bool m_FrucIntegratedGpu = false;
    FrucResize::Grower m_FrucGrower;
    FrucResize::Size frucTextureSize() const;
    void growFrucTextures();
    AVColorTransferCharacteristic m_LastColorTrc;
    // §REVIEW-1215 R059：CSC 常數緩衝建立失敗時保留 true，下一幀重試，成功才清除
    bool m_CscConstBufDirty = true;

    bool m_AllowTearing;
    HANDLE m_FrameLatencyWaitableObject;

    std::array<Microsoft::WRL::ComPtr<ID3D11PixelShader>, PixelShaders::_COUNT> m_VideoPixelShaders;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_VideoVertexBuffer;
    // §FRUC-VIDEO-RECT：m_VideoVertexBuffer 畫影片的範圍（NDC）。視窗比例跟串流不同時四周有黑邊，主機協力補幀的向量要對齊它
    SDL_FRect m_VideoNdcRect = {-1.0f, -1.0f, 2.0f, 2.0f};

    // Only valid if !m_BindDecoderOutputTextures
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_VideoTexture;

    // Only index 0 is valid if !m_BindDecoderOutputTextures
    std::vector<std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 2>> m_VideoTextureResourceViews;

    // VipleStream: Frame interpolation (lazy-init in renderFrame)
    // Tier 0: NvOFFRUC (NVIDIA hardware optical flow)
    class NvOFRUCWrapper* m_FRUC = nullptr;
    // Tier 1: any IFRUCBackend implementation (Generic compute shader,
    // or server-assisted). Name kept as m_GenericFRUC for minimal diff — the
    // backend concrete type is chosen at initFRUC() time per
    // prefs->frucBackend.
    class IFRUCBackend* m_GenericFRUC = nullptr;
    // §FLAT-FRUC-SRV：m_GenericFRUC 是 server 協力補幀時，同一顆物件的具體型別（不擁有；跟 m_GenericFRUC 一起清掉）
    class SrvAssistFRUC* m_SrvFruc = nullptr;
    uint32_t m_SrvLastFrameNumber = 0;
    bool m_SrvHaveLast = false;
    int m_SrvFramesSeen = 0;
    uint64_t m_SrvInitTimeMs = 0;
    bool m_SrvGotAnyVector = false;
    SrvWarp::Rect m_SrvLoggedRect;  // §FRUC-VIDEO-RECT：上次寫進 log 的影片範圍（變了才寫）
    // §FRUC-SRV-3X：D3D11 主機協力三倍狀態
    bool m_SrvTripleRequested = false;   // 這一場的畫面 fps 與設定原本決定用 3x
    bool m_SrvTripleDowngraded = false;  // GPU 跟不上時暫時降成 2x（主機改送 1/2 幀率）
    int  m_SrvAboveThreshold = 0;
    int  m_SrvBelowThreshold = 0;
    int  m_SrvFramesBelowIdle = 0;
    uint64_t m_SrvLastDowngradeMs = 0;
    static constexpr int kSrvWarpRingSize = 60;
    double m_SrvWarpMsRing[kSrvWarpRingSize] = {};
    int    m_SrvWarpMsRingIdx = 0;
    int    m_SrvWarpMsRingFilled = 0;
    int  m_SrvTripleBaseFps = 0;         // 三倍時主機送的幀率（畫面 fps ÷ 3）；降級與升回的門檻都以它為準
    std::atomic<int> m_EffectiveFrucRatio{2};
    // §FRUC-SESSION：這一張要不要補（FlatMv::evaluateFrame() 的決定）；false＝直接顯示真實畫面。
    // 繪製執行緒寫，解碼執行緒的統計浮層也會讀（isFRUCActive）
    std::atomic<bool> m_FrucInterpolate{false};
    void setInterpolating(bool on);
    void drainLatencyTokens();
    // 上一張的結果，下一張開頭交給 evaluateFrame()。只在繪製執行緒用
    bool m_FrucGotVector = false;
    bool m_FrucUsedVectors = false;
    double m_FrucWarpMs = 0.0;
    // §REVIEW-1119：上面兩個指標只給繪製執行緒用。解碼執行緒的統計浮層（isFRUCActive／getFRUCBackendName）
    // 不拿繪製鎖，改讀這兩份原子副本：初始化完全成功才寫入，解構時先清掉再 delete。
    mutable SDL_SpinLock m_FrucPubLock = 0;
    std::atomic<class NvOFRUCWrapper*> m_FRUCPub{nullptr};
    std::atomic<class IFRUCBackend*> m_GenericFRUCPub{nullptr};

    bool m_FRUCLastFrameInterpolated = false;
    int  m_FRUCLastFrameInterpCount = 0;  // §FRUC-SRV-3X：這一幀實際 Present 的補幀張數（三倍=2）
    bool m_FRUCInitFailed = false;
    bool m_FrucGateLogged = false;  // 只給繪製執行緒用

    // VipleStream: frame gap detection for FRUC drop concealment.
    // We use a rolling-window average of recent gaps rather than the last gap
    // alone so isolated spikes don't latch skipFrame on permanently.
    LARGE_INTEGER m_LastRenderQpc {};
    int m_RenderFrameCount = 0;
    static constexpr int FRUC_GAP_WINDOW = 8;
    double m_RecentGapsMs[FRUC_GAP_WINDOW] = {};
    int m_RecentGapsIdx = 0;
    // Counters to log how often FRUC was skipped vs interpolated
    uint32_t m_FrucSubmitCount = 0;
    uint32_t m_FrucSkipCount = 0;
    uint64_t m_FrucLastStatLogMs = 0;
    uint32_t m_FrucLastStatSkip = 0;   // §LOGHYG-FRUC-STATS
    uint32_t m_FrucStatLogCount = 0;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_FRUCBlitVertexBuffer;
    void blitFRUCTexture(ID3D11ShaderResourceView* srv);
    bool initFRUC(); // Lazy-init: try NvOFFRUC, fall back to GenericFRUC
    bool fallbackSrvToGeneric();
    // §FLAT-FRUC-SRV-AUTO：停用後再試（主機恢復或 client 條件解除時重建 SrvAssistFRUC）
    bool retrySrvAssist();
    // §FRUC-SRV-3X：主機協力三倍／退回一般補幀時的主機幀率與動態降級
    int  srvDesiredRatio();
    void requestSrvFpsForRatio(bool tripleActive, const char* why);
    void resetSrvTripleState();
    void restartSrvTripleStats();
    void dropSrvTriple(const char* when);
    void updateSrvTripleDowngrade();

    // VipleStream: in-process Present timing, independent of ETW/
    // PresentMon. Benchmark target displays may be indirect-display
    // drivers (e.g. a Virtual Display Driver at 4K@120Hz that the
    // user pushes Moonlight onto to bypass their physical 60Hz VBlank
    // ceiling); the DXGI ETW provider doesn't always emit flip events
    // for IDD flips, so PresentMon CSV comes out empty. Measuring
    // Present() return time inside renderFrame() is direct and
    // immune to that whole category of tooling issue.
    //
    // Tracked separately for real vs interpolated frames because
    // the FRUC path calls SwapChain->Present() twice per incoming
    // host frame; the gap between real and interp has different
    // pacing semantics than real-to-real (the latter follows host
    // frame arrival, the former follows the DXGI latency waitable).
    struct PresentBucket {
        LARGE_INTEGER lastPresent {};
        std::vector<double> intervalMs;  // inter-Present intervals (ms) in current stat window
        std::vector<double> callLatMs;   // Present() wall-clock (ms) in current stat window
    };
    PresentBucket m_PresentReal;
    PresentBucket m_PresentInterp;
    LARGE_INTEGER m_PresentQpcFreq {};
    uint32_t      m_PresentRealTotal = 0;    // cumulative, never cleared
    uint32_t      m_PresentInterpTotal = 0;  // cumulative, never cleared
    uint64_t      m_PresentLastLogMs = 0;    // SDL_GetTicks() of last flush
    uint32_t      m_PresentStatFlushes = 0;  // §LOGHYG-PRESENT-CUMUL
    void recordPresent(PresentBucket& b,
                       LARGE_INTEGER callBegin,
                       LARGE_INTEGER callEnd);

    // §REVIEW-1224 P6-1：送出佇列墊高時少送一張補幀（規則在 frucpresentpace.h）。都只在繪製執行緒用
    FrucPresentPace::QueueGuard m_FrucQueueGuard;
    uint32_t m_FrucQueueFrames = 0;   // 這一段 log 期間問了幾次
    uint32_t m_FrucQueueKnown = 0;    // 其中交換鏈統計可用的次數
    uint32_t m_FrucFewerTotal = 0;    // 整場少送的補幀張數
    int queuedPresents();
    std::atomic<bool> m_FrucPaceDirty { true };  // 視窗換了螢幕或尺寸、停補後重新開始：平常的佇列高度與更新率都可能不同，重新學

    // §REVIEW-1224 P6-2：螢幕更新比補幀後的張數快時，每張多亮幾格（規則在 frucpresentpace.h）
    double m_FrucDisplayHz = 0.0;      // 視窗所在螢幕的實際更新率；0＝不知道
    uint64_t m_FrucDisplayHzMs = 0;
    UINT m_FrucHold = 1;               // 上一張來源畫面用的值
    int m_FrucHoldTrips = 0;           // 多亮幾格時佇列還是墊高的次數
    UINT frucHoldRefreshes(int presents, bool realFirst);

    SDL_SpinLock m_OverlayLock;
    std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, Overlay::OverlayMax> m_OverlayVertexBuffers;
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, Overlay::OverlayMax> m_OverlayTextures;
    std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, Overlay::OverlayMax> m_OverlayTextureResourceViews;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_OverlayPixelShader;
    // §UPSCALE-2D（2026-12-02）：FRUC 輸出（串流解析度）放大到顯示解析度
    // 的專用 shader；平衡＝Catmull-Rom、品質＝Catmull-Rom + CAS。
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_BicubicBlitPixelShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_BicubicBlitCasPixelShader;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> m_BicubicYuvCasPixelShader;
    StreamingPreferences::UpscalingMode m_UpscalingMode = StreamingPreferences::US_QUALITY;
    bool m_LoggedUpscaler = false;
    bool m_LoggedBlitUpscaler = false;

    // §UPSCALE-AUTO：依實測 GPU 成本選檔位。D3D11 用 timestamp query 量
    // 每一次放大 draw 的時間；量不到時 Selector 會用保守的固定檔位。
    UpscaleAuto::Selector m_AutoUpscale;
    bool m_AutoConfigured = false;
    int m_StreamFps = 60;
    std::atomic<bool> m_UpscaleActive { false };
    static constexpr int kUsRing = 3;
    Microsoft::WRL::ComPtr<ID3D11Query> m_UsDisjoint[kUsRing];
    Microsoft::WRL::ComPtr<ID3D11Query> m_UsBegin[kUsRing];
    Microsoft::WRL::ComPtr<ID3D11Query> m_UsEnd[kUsRing];
    bool m_UsPending[kUsRing] = {};
    bool m_UsWasActive[kUsRing] = {};
    int m_UsTier[kUsRing] = { -1, -1, -1 };
    int m_UsSlot = 0;
    bool m_UsReady = false;
    void createUpscaleTimer();
    void beginUpscaleTimer();
    void endUpscaleTimer();
    void pollUpscaleTimer();

    AVBufferRef* m_HwDeviceContext;

    // §B-DUMP-D3D11 2026-05-07 — diagnostic frame dump that reads the
    // actual swapchain backbuffer (post-FRUC composite, immediately
    // before Present()) and saves to BMP via writer thread.  This gives
    // the EXACT same pixels the user sees on screen, unlike gdigrab
    // which has compositor / fullscreen / sync issues.
    //
    // Triggered by env VIPLE_RENDERER_DUMP_DIR.  Same suffix-naming as
    // VkFruc §B-DUMP — frame_NNNN.bmp sequential, directory pre-created.
    bool           m_FrameDumpEnabled       = false;
    std::string    m_FrameDumpDir;
    int            m_FrameDumpFramesTotal   = 30;
    int64_t        m_FrameDumpDelayMs       = 8000;
    int64_t        m_FrameDumpSessionStartMs = 0;
    int            m_FrameDumpFramesQueued  = 0;
    int            m_FrameDumpFramesWritten = 0;
    bool           m_FrameDumpStarted       = false;
    bool           m_FrameDumpDoneLogged    = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_FrameDumpStaging;
    DXGI_FORMAT    m_FrameDumpStagingFormat = DXGI_FORMAT_UNKNOWN;
    bool           m_FrameDumpSwizzleBR     = false;  // true if format is BGRA → swap R/B for stbi
    struct FrameDumpJob {
        std::vector<uint8_t> rgba;  // pre-swizzled BGRA->RGBA, ready for stbi
        uint32_t width = 0, height = 0;
        std::string path;
    };
    std::thread                    m_FrameDumpWriterThread;
    std::mutex                     m_FrameDumpQueueMutex;
    std::condition_variable        m_FrameDumpQueueCv;
    std::queue<FrameDumpJob>       m_FrameDumpQueue;
    std::atomic<bool>              m_FrameDumpStop{false};
    static constexpr size_t        kFrameDumpQueueCap = 30;
    void initFrameDump();
    void teardownFrameDump();
    // Reads backbuffer pixels (BGRA8) → swizzles → pushes to writer queue.
    // Called BEFORE each m_SwapChain->Present() so the staging copy
    // happens while command buffer's writes are visible.  No-op when
    // dump disabled or warmup not elapsed or quota reached.
    void dumpBackbufferIfActive(const char* slotLabel);
};

