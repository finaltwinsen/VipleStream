// For D3D11_DECODER_PROFILE values
#include <initguid.h>

#include "d3d11va.h"
#include "dxutil.h"
#include "path.h"
#include "utils.h"

#include "streaming/streamutils.h"
#include "streaming/session.h"
#include "streaming/frucsrvtriple.h"  // §FRUC-SRV-3X

#include <SDL_syswm.h>

#include <dwmapi.h>
#include <direct.h>  // §B-DUMP-D3D11: _mkdir for dump directory tree
#include <chrono>
#include <cstring>          // §FRUC-SRV-3X：resetSrvTripleState 的 memset
#include <algorithm>         // §PERF-R3（2026-11-26）：std::nth_element
#include <initializer_list>

// §B-DUMP-D3D11: stb_image_write for BMP output (matching VkFruc §B-DUMP).
// IMPLEMENTATION already defined by vkfruc.cpp's TU; here we just use the
// declarations.  Link path satisfied at app scope.
#include "stb_image_write.h"
#include "nvofruc.h"
#include "genericfruc.h"
#include "srvfruc.h"
#include "../flatmvstore.h"
#include "../flatmvwire.h"
#include "settings/streamingpreferences.h"
#include "dxdecoderprofiles.h"  // §DEC-HEVC-GATE
#include "dxgiadaptermatch.h"   // §DXGI-ADAPTER-FALLBACK

using Microsoft::WRL::ComPtr;

// Standard DXVA GUIDs for HEVC RExt profiles (redefined for compatibility with pre-24H2 SDKs)
DEFINE_GUID(k_D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_444,   0x4008018f, 0xf537, 0x4b36, 0x98, 0xcf, 0x61, 0xaf, 0x8a, 0x2c, 0x1a, 0x33);
DEFINE_GUID(k_D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_444, 0x0dabeffa, 0x4458, 0x4602, 0xbc, 0x03, 0x07, 0x95, 0x65, 0x9d, 0x61, 0x7c);

typedef struct _VERTEX
{
    float x, y;
    float tu, tv;
} VERTEX, *PVERTEX;

#define CSC_MATRIX_RAW_ELEMENT_COUNT 9
#define CSC_MATRIX_PACKED_ELEMENT_COUNT 12
#define OFFSETS_ELEMENT_COUNT 3

typedef struct _CSC_CONST_BUF
{
    // CscMatrix value from above but packed and scaled
    float cscMatrix[CSC_MATRIX_PACKED_ELEMENT_COUNT];

    // YUV offset values
    float offsets[OFFSETS_ELEMENT_COUNT];

    // Padding float to end 16-byte boundary
    float padding;

    // Chroma offset values
    float chromaOffset[2];

    // Max UV coordinates to avoid sampling alignment padding
    float chromaUVMax[2];

    // §REVIEW-1203 #19：1／解碼貼圖寬高（含對齊 padding），給 YUV420 Catmull-Rom／CAS
    // 當來源 texel 大小；其他 shader 的 cbuffer 沒宣告這一欄，不受影響。
    float lumaTexel[2];

    // 亮度最後一個有效 texel 的中心。解碼貼圖有對齊 padding 時，線性取樣到畫面最右、最下一排會混到 padding
    float lumaTexMax[2];
} CSC_CONST_BUF, *PCSC_CONST_BUF;
static_assert(sizeof(CSC_CONST_BUF) % 16 == 0, "Constant buffer sizes must be a multiple of 16");

// §LOGHYG-FRUC-PACE：[VIPLE-FRUC-Pace] 只是單一幀的快照，原本每 120 幀一行；改成第 120 幀一次、之後每 1800 幀
// （60 fps 約 30 秒）。持續性的變慢看 [VIPLE-PRESENT-Stats] 的 call_mean／p95
static inline bool frucPaceLogDue(uint32_t frames)
{
    return frames == 120 || (frames != 0 && frames % 1800 == 0);
}

static const std::array<const char*, D3D11VARenderer::PixelShaders::_COUNT> k_VideoShaderNames =
{
    "d3d11_yuv420_pixel.fxc",
    "d3d11_ayuv_pixel.fxc",
    "d3d11_y410_pixel.fxc",
    "d3d11_yuv420_bicubic_pixel.fxc",      // §UPSCALE-2D
    "d3d11_yuv420_bicubic_cas_pixel.fxc",  // §UPSCALE-AUTO
};

D3D11VARenderer::D3D11VARenderer(int decoderSelectionPass)
    : IFFmpegRenderer(RendererType::D3D11VA),
      m_DecoderSelectionPass(decoderSelectionPass),
      m_DevicesWithFL11Support(0),
      m_DevicesWithCodecSupport(0),
      m_AdapterIndex(-1),
      m_LastColorTrc(AVCOL_TRC_UNSPECIFIED),
      m_AllowTearing(false),
      m_FrameLatencyWaitableObject(nullptr),
      m_OverlayLock(0),
      m_HwDeviceContext(nullptr)
{
    m_ContextLock = SDL_CreateMutex();
    m_RenderLock = SDL_CreateMutex();

    DwmEnableMMCSS(TRUE);

    // VipleStream: QPC frequency — cached once, never changes within
    // a process. Used by recordPresent() to convert QueryPerformanceCounter
    // deltas to milliseconds for the [VIPLE-PRESENT-Stats] log line.
    QueryPerformanceFrequency(&m_PresentQpcFreq);
}

// VipleStream: record a single Present() call into the given bucket.
// `callBegin` and `callEnd` bracket the Present() invocation itself;
// the delta is stored as the call wall-clock (how long Present blocked),
// and the gap from the previous Present's return is the inter-Present
// interval (the effective frame-time for that bucket).
// Called immediately after every m_SwapChain->Present() in renderFrame;
// the PRESENT-Stats log line consumes both series periodically.
void D3D11VARenderer::recordPresent(PresentBucket& b,
                                    LARGE_INTEGER callBegin,
                                    LARGE_INTEGER callEnd)
{
    if (m_PresentQpcFreq.QuadPart == 0) return;  // defensive; freq is non-zero on modern Windows
    const double freq = (double)m_PresentQpcFreq.QuadPart;
    // Present() call latency
    b.callLatMs.push_back(1000.0 * (double)(callEnd.QuadPart - callBegin.QuadPart) / freq);
    // Inter-Present interval (skip the first call where lastPresent is still zero)
    if (b.lastPresent.QuadPart != 0) {
        b.intervalMs.push_back(1000.0 * (double)(callEnd.QuadPart - b.lastPresent.QuadPart) / freq);
    }
    b.lastPresent = callEnd;
}

// §REVIEW-1224 P6-1：已經送出、還沒亮的張數；-1＝不知道（量到的成本 0.001 ms）。
// 視窗被蓋住、最小化、剛建立或剛換尺寸時 DXGI 不更新統計，拿舊的值會以為佇列很長，所以太久沒更新就不採用。
int D3D11VARenderer::queuedPresents()
{
    DXGI_FRAME_STATISTICS stats = {};
    UINT last = 0;
    if (!m_SwapChain || m_PresentQpcFreq.QuadPart == 0 ||
            FAILED(m_SwapChain->GetFrameStatistics(&stats)) ||
            FAILED(m_SwapChain->GetLastPresentCount(&last)) ||
            stats.PresentCount == 0 || stats.SyncQPCTime.QuadPart == 0) {
        return -1;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - stats.SyncQPCTime.QuadPart > m_PresentQpcFreq.QuadPart / 5) {
        return -1;
    }
    return static_cast<int>(last - stats.PresentCount);
}

// §REVIEW-1224 P6-2：這張來源畫面送出 presents 張時，最後一張以外每張要亮幾格更新（Present 的 SyncInterval）。
// realFirst＝外推，真幀最先送出，多亮幾格不會讓它晚。內插的真幀是最後一張，會晚 (k-1)×(presents-1) 格，所以最多 2，
// 使用者關掉 V-Sync（延遲優先）時不做。
UINT D3D11VARenderer::frucHoldRefreshes(int presents, bool realFirst)
{
    const uint64_t now = SDL_GetTicks64();
    if (m_FrucDisplayHzMs == 0 || now - m_FrucDisplayHzMs > 5000) {  // 只改更新率時不一定有視窗事件
        HWND hwnd = nullptr;
        m_FrucDisplayHzMs = now;
        m_FrucDisplayHz = SUCCEEDED(m_SwapChain->GetHwnd(&hwnd)) ? StreamUtils::getExactMonitorRefreshRate(hwnd) : 0.0;
    }
    // 算好的格數留了餘裕，佇列不該變長；還是墊高，代表這個螢幕不照格數走（動態更新率之類），這個視窗狀態下不再用
    if (m_FrucHoldTrips >= 2 || (!realFirst && !m_DecoderParams.enableVsync)) {
        return 1;
    }
    const int tripleFps = FlatMv::tripleHostFps();  // 三倍場次降成兩倍時主機會改送的幀率
    return static_cast<UINT>(FrucPresentPace::holdRefreshes(m_FrucDisplayHz, tripleFps > 0 ? tripleFps : m_StreamFps,
                                                            presents, realFirst ? 4 : 2));
}

// §B-DUMP-D3D11 2026-05-07 — in-renderer dump of swapchain backbuffer.
// Triggered by VIPLE_RENDERER_DUMP_DIR env var.  Writes BMP captured
// from the EXACT pixels that go to the screen (post-FRUC composite,
// before Present()), avoiding gdigrab's compositor / fullscreen / sync
// issues that produced duplicate captured frames.
void D3D11VARenderer::initFrameDump()
{
    QByteArray dirEnv = qgetenv("VIPLE_RENDERER_DUMP_DIR");
    if (dirEnv.isEmpty()) {
        m_FrameDumpEnabled = false;
        return;
    }
    m_FrameDumpDir = dirEnv.constData();
    int n = qEnvironmentVariableIntValue("VIPLE_RENDERER_DUMP_FRAMES");
    if (n > 0) m_FrameDumpFramesTotal = n;
    // §REVIEW-1215 R059：qEnvironmentVariableIntValue() 未設定時也回 0，要用 ok 區分，否則會把 8000ms 暖機延遲蓋成 0。
    bool delayOk = false;
    int delay = qEnvironmentVariableIntValue("VIPLE_RENDERER_DUMP_DELAY_MS", &delayOk);
    if (delayOk && delay >= 0) m_FrameDumpDelayMs = delay;
    using namespace std::chrono;
    m_FrameDumpSessionStartMs = duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count();

    // mkdir tolerating existence
    _mkdir(m_FrameDumpDir.c_str());

    // Query actual backbuffer format/dimensions so staging matches.
    // Swapchain may be R8G8B8A8 (typical 8bit) or R10G10B10A2 (HDR 10bit);
    // CopyResource requires matching format.
    DXGI_SWAP_CHAIN_DESC1 sc = {};
    if (m_SwapChain) {
        m_SwapChain->GetDesc1(&sc);
    }
    DXGI_FORMAT bbFormat = sc.Format;
    UINT bbWidth  = sc.Width  ? sc.Width  : (UINT)m_DisplayWidth;
    UINT bbHeight = sc.Height ? sc.Height : (UINT)m_DisplayHeight;

    // For BMP output we need 8-bit BGRA or RGBA.  R10G10B10A2 isn't
    // directly representable; downgrade to R8G8B8A8 staging and let
    // CopyResource fail if mismatch (we'll skip dump for 10-bit).
    bool fmtIs10Bit = (bbFormat == DXGI_FORMAT_R10G10B10A2_UNORM ||
                       bbFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS);
    if (fmtIs10Bit) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-D3D11-DUMP] swapchain is 10-bit (format=%d) — dump not supported, disabling",
                    (int)bbFormat);
        return;
    }
    m_FrameDumpStagingFormat = bbFormat;
    // R8G8B8A8 = bytes [R G B A], no swizzle for stbi.
    // B8G8R8A8 = bytes [B G R A], need swap.
    m_FrameDumpSwizzleBR = (bbFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                            bbFormat == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                            bbFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);

    // Allocate staging texture matching backbuffer.
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width            = bbWidth;
    desc.Height           = bbHeight;
    desc.MipLevels        = 1;
    desc.ArraySize        = 1;
    desc.Format           = bbFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage            = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
    HRESULT hr = m_RenderDevice->CreateTexture2D(&desc, nullptr, m_FrameDumpStaging.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-D3D11-DUMP] CreateTexture2D staging (format=%d %ux%u) failed hr=0x%x — disabling dump",
                    (int)bbFormat, bbWidth, bbHeight, hr);
        return;
    }

    // Spawn writer thread
    m_FrameDumpStop.store(false, std::memory_order_release);
    m_FrameDumpWriterThread = std::thread([this]() {
        for (;;) {
            FrameDumpJob job;
            {
                std::unique_lock<std::mutex> lk(m_FrameDumpQueueMutex);
                m_FrameDumpQueueCv.wait(lk, [&] {
                    return !m_FrameDumpQueue.empty()
                        || m_FrameDumpStop.load(std::memory_order_acquire);
                });
                if (m_FrameDumpQueue.empty()) break;
                job = std::move(m_FrameDumpQueue.front());
                m_FrameDumpQueue.pop();
            }
            int rc = stbi_write_bmp(job.path.c_str(),
                                    (int)job.width, (int)job.height, 4,
                                    job.rgba.data());
            if (rc == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-D3D11-DUMP] stbi_write_bmp failed for %s",
                            job.path.c_str());
            } else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-D3D11-DUMP] wrote %s",
                            job.path.c_str());
            }
            ++m_FrameDumpFramesWritten;
        }
    });

    m_FrameDumpEnabled = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-D3D11-DUMP] enabled — dir='%s' frames=%d delay=%lldms format=BMP "
                "(staging %dx%d BGRA8 = %d MB)",
                m_FrameDumpDir.c_str(), m_FrameDumpFramesTotal,
                (long long)m_FrameDumpDelayMs,
                m_DisplayWidth, m_DisplayHeight,
                (m_DisplayWidth * m_DisplayHeight * 4) / (1024 * 1024));
}

void D3D11VARenderer::teardownFrameDump()
{
    if (m_FrameDumpWriterThread.joinable()) {
        {
            // §REVIEW-1119：wait 的條件要在同一把 mutex 底下改。沒鎖就 notify，寫檔執行緒可能已經看過停止旗標是 false、還沒睡進 wait，喚醒會漏掉，join 就停住。
            std::lock_guard<std::mutex> lk(m_FrameDumpQueueMutex);
            m_FrameDumpStop.store(true, std::memory_order_release);
        }
        m_FrameDumpQueueCv.notify_all();
        m_FrameDumpWriterThread.join();
    }
    m_FrameDumpStaging.Reset();
    m_FrameDumpEnabled = false;
}

void D3D11VARenderer::dumpBackbufferIfActive(const char* slotLabel)
{
    if (!m_FrameDumpEnabled) return;
    if (m_FrameDumpFramesQueued >= m_FrameDumpFramesTotal) return;

    using namespace std::chrono;
    int64_t nowMs = duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count();
    if (nowMs - m_FrameDumpSessionStartMs < m_FrameDumpDelayMs) return;

    // Get backbuffer (texture index 0 of swapchain).
    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr)) return;

    // §REVIEW-1119：縮放後 staging 還是舊尺寸。CopyResource 對不上是靜默無效，接著 Map 會把沒寫過的內容存成 BMP。
    // 只在尺寸或格式變了才重建；正常傾印不多配置。10-bit 本來就不支援。
    if (!m_FrameDumpStaging) {
        return;
    }
    D3D11_TEXTURE2D_DESC bbDesc = {};
    backbuffer->GetDesc(&bbDesc);
    if (bbDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
            bbDesc.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
            bbDesc.Width == 0 || bbDesc.Height == 0) {
        return;
    }
    D3D11_TEXTURE2D_DESC stDesc = {};
    m_FrameDumpStaging->GetDesc(&stDesc);
    if (bbDesc.Width != stDesc.Width || bbDesc.Height != stDesc.Height || bbDesc.Format != stDesc.Format) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = bbDesc.Width;
        desc.Height = bbDesc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = bbDesc.Format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        hr = m_RenderDevice->CreateTexture2D(&desc, nullptr, &staging);
        if (FAILED(hr)) {
            return;
        }
        m_FrameDumpStaging = std::move(staging);
        m_FrameDumpStagingFormat = bbDesc.Format;
        m_FrameDumpSwizzleBR = (bbDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                bbDesc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                                bbDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    }

    // Copy backbuffer → staging.  CopyResource is on the render device
    // context (graphics queue).  m_FrameDumpStaging is sized to display.
    m_RenderDeviceContext->CopyResource(m_FrameDumpStaging.Get(), backbuffer.Get());

    // Map staging
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = m_RenderDeviceContext->Map(m_FrameDumpStaging.Get(), 0,
                                    D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return;

    // Backpressure: skip if writer queue full.
    {
        std::lock_guard<std::mutex> lk(m_FrameDumpQueueMutex);
        if (m_FrameDumpQueue.size() >= kFrameDumpQueueCap) {
            m_RenderDeviceContext->Unmap(m_FrameDumpStaging.Get(), 0);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-D3D11-DUMP] queue full (%zu) — dropping frame",
                m_FrameDumpQueue.size());
            return;
        }
    }

    // Build job from mapped pixels.  Use staging dimensions (== swapchain
    // size, may differ from m_DisplayWidth in resized window cases).
    m_FrameDumpStaging->GetDesc(&stDesc);
    FrameDumpJob job;
    job.width  = stDesc.Width;
    job.height = stDesc.Height;
    job.rgba.resize((size_t)job.width * job.height * 4);
    const uint8_t* src = (const uint8_t*)mapped.pData;
    uint8_t* dst = job.rgba.data();
    if (m_FrameDumpSwizzleBR) {
        // BGRA backbuffer → swap R/B to RGBA for stbi_write_bmp.
        for (uint32_t y = 0; y < job.height; ++y) {
            const uint8_t* srcRow = src + y * mapped.RowPitch;
            uint8_t* dstRow = dst + y * job.width * 4;
            for (uint32_t x = 0; x < job.width; ++x) {
                dstRow[x*4 + 0] = srcRow[x*4 + 2];  // R <- B
                dstRow[x*4 + 1] = srcRow[x*4 + 1];  // G
                dstRow[x*4 + 2] = srcRow[x*4 + 0];  // B <- R
                dstRow[x*4 + 3] = 0xFF;
            }
        }
    } else {
        // RGBA backbuffer → straight copy (stbi expects RGBA).
        for (uint32_t y = 0; y < job.height; ++y) {
            memcpy(dst + y * job.width * 4,
                   src + y * mapped.RowPitch,
                   (size_t)job.width * 4);
        }
    }
    m_RenderDeviceContext->Unmap(m_FrameDumpStaging.Get(), 0);

    // Path
    char nbuf[512];
    snprintf(nbuf, sizeof(nbuf), "%s/frame_%04d_%s.bmp",
             m_FrameDumpDir.c_str(), m_FrameDumpFramesQueued,
             slotLabel ? slotLabel : "any");
    job.path = nbuf;

    // Push to writer queue
    {
        std::lock_guard<std::mutex> lk(m_FrameDumpQueueMutex);
        m_FrameDumpQueue.push(std::move(job));
    }
    m_FrameDumpQueueCv.notify_one();

    if (!m_FrameDumpStarted) {
        m_FrameDumpStarted = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-D3D11-DUMP] capture started (elapsed %lldms ≥ delay %lldms)",
            (long long)(nowMs - m_FrameDumpSessionStartMs),
            (long long)m_FrameDumpDelayMs);
    }

    ++m_FrameDumpFramesQueued;

    if (m_FrameDumpFramesQueued == m_FrameDumpFramesTotal && !m_FrameDumpDoneLogged) {
        m_FrameDumpDoneLogged = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-D3D11-DUMP] capture complete — %d frames queued",
            m_FrameDumpFramesQueued);
    }
}

D3D11VARenderer::~D3D11VARenderer()
{
    // §B-DUMP-D3D11: tear down dump first (joins writer thread, frees staging).
    teardownFrameDump();

    // VipleStream: Cleanup FRUC
    SDL_AtomicLock(&m_FrucPubLock);
    m_FRUCPub.store(nullptr);         // §REVIEW-1119：先收回給其他執行緒看的副本
    m_GenericFRUCPub.store(nullptr);
    SDL_AtomicUnlock(&m_FrucPubLock);
    if (m_FRUC) {
        delete m_FRUC;
        m_FRUC = nullptr;
    }
    if (m_GenericFRUC) {
        delete m_GenericFRUC;
        m_GenericFRUC = nullptr;
    }
    m_SrvFruc = nullptr;

    if (m_FrameLatencyWaitableObject) {
        CloseHandle(m_FrameLatencyWaitableObject);
    }

    DwmEnableMMCSS(FALSE);

    SDL_DestroyMutex(m_ContextLock);
    SDL_DestroyMutex(m_RenderLock);

    m_VideoVertexBuffer.Reset();
    for (auto& shader : m_VideoPixelShaders) {
        shader.Reset();
    }

    for (auto& textureSrvs : m_VideoTextureResourceViews) {
        for (auto& srv : textureSrvs) {
            srv.Reset();
        }
    }

    m_VideoTexture.Reset();

    for (auto& buffer : m_OverlayVertexBuffers) {
        buffer.Reset();
    }

    for (auto& srv : m_OverlayTextureResourceViews) {
        srv.Reset();
    }

    for (auto& texture : m_OverlayTextures) {
        texture.Reset();
    }

    m_OverlayPixelShader.Reset();

    m_OverlayBlendState.Reset();
    m_VideoBlendState.Reset();

    m_DecodeD2RFence.Reset();
    m_DecodeR2DFence.Reset();
    m_RenderD2RFence.Reset();
    m_RenderR2DFence.Reset();

    m_RenderTargetView.Reset();
    m_SwapChain.Reset();

    m_RenderSharedTextureArray.Reset();

    av_buffer_unref(&m_HwDeviceContext);
    m_DecodeDevice.Reset();
    m_DecodeDeviceContext.Reset();

    // Force destruction of the swapchain immediately
    if (m_RenderDeviceContext != nullptr) {
        m_RenderDeviceContext->ClearState();
        m_RenderDeviceContext->Flush();
    }

    m_RenderDevice.Reset();
    m_RenderDeviceContext.Reset();
    m_Factory.Reset();
}

bool D3D11VARenderer::createSharedFencePair(UINT64 initialValue, ID3D11Device5* dev1, ID3D11Device5* dev2, ComPtr<ID3D11Fence>& dev1Fence, ComPtr<ID3D11Fence>& dev2Fence)
{
    HRESULT hr;
    D3D11_FENCE_FLAG flags;

    flags = D3D11_FENCE_FLAG_SHARED;
    if (m_FenceType == SupportedFenceType::NonMonitored) {
        flags |= D3D11_FENCE_FLAG_NON_MONITORED;
    }

    hr = dev1->CreateFence(initialValue, flags, IID_PPV_ARGS(&dev1Fence));
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device5::CreateFence() failed: %x",
                     hr);
        return false;
    }

    HANDLE fenceHandle;
    hr = dev1Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Fence::CreateSharedHandle() failed: %x",
                     hr);
        dev1Fence.Reset();
        return false;
    }

    hr = dev2->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&dev2Fence));
    CloseHandle(fenceHandle);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device5::OpenSharedFence() failed: %x",
                     hr);
        dev1Fence.Reset();
        return false;
    }

    return true;
}

bool D3D11VARenderer::setupSharedDevice(IDXGIAdapter1* adapter)
{
    const D3D_FEATURE_LEVEL supportedFeatureLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> deviceContext;
    bool success = false;

    // We don't support cross-device sharing without fences
    if (m_FenceType == SupportedFenceType::None) {
        return false;
    }

    // If we're going to use separate devices for decoding and rendering, create the decoding device
    hr = D3D11CreateDevice(adapter,
                           D3D_DRIVER_TYPE_UNKNOWN,
                           nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT
#ifdef QT_DEBUG
                               | D3D11_CREATE_DEVICE_DEBUG
#endif
                           ,
                           supportedFeatureLevels,
                           ARRAYSIZE(supportedFeatureLevels),
                           D3D11_SDK_VERSION,
                           &device,
                           &featureLevel,
                           &deviceContext);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11CreateDevice() failed: %x",
                     hr);
        return false;
    }

    hr = device.As(&m_DecodeDevice);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::QueryInterface(ID3D11Device1) failed: %x",
                     hr);
        goto Exit;
    }

    hr = deviceContext.As(&m_DecodeDeviceContext);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11DeviceContext::QueryInterface(ID3D11DeviceContext1) failed: %x",
                     hr);
        goto Exit;
    }

    // Create our decode->render fence
    m_D2RFenceValue = 1;
    if (!createSharedFencePair(0, m_DecodeDevice.Get(), m_RenderDevice.Get(), m_DecodeD2RFence, m_RenderD2RFence)) {
        goto Exit;
    }

    // Create our render->decode fence
    m_R2DFenceValue = 1;
    if (!createSharedFencePair(0, m_DecodeDevice.Get(), m_RenderDevice.Get(), m_DecodeR2DFence, m_RenderR2DFence)) {
        goto Exit;
    }

    success = true;
Exit:
    if (!success) {
        m_DecodeD2RFence.Reset();
        m_RenderD2RFence.Reset();
        m_DecodeR2DFence.Reset();
        m_RenderR2DFence.Reset();
        m_DecodeDeviceContext.Reset();  // §REVIEW-1111（第二輪）：裝置一起放掉，否則 context 還抓著它
        m_DecodeDevice.Reset();
    }

    return success;
}

bool D3D11VARenderer::createDeviceByAdapterIndex(int adapterIndex, bool* adapterNotFound)
{
    const D3D_FEATURE_LEVEL supportedFeatureLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    bool success = false;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc;
    D3D_FEATURE_LEVEL featureLevel;
    HRESULT hr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> deviceContext;

    SDL_assert(!m_RenderDevice);
    SDL_assert(!m_RenderDeviceContext);
    SDL_assert(!m_DecodeDevice);
    SDL_assert(!m_DecodeDeviceContext);

    hr = m_Factory->EnumAdapters1(adapterIndex, &adapter);
    if (hr == DXGI_ERROR_NOT_FOUND) {
        // Expected at the end of enumeration
        goto Exit;
    }
    else if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGIFactory::EnumAdapters1() failed: %x",
                     hr);
        goto Exit;
    }

    hr = adapter->GetDesc1(&adapterDesc);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGIAdapter::GetDesc() failed: %x",
                     hr);
        goto Exit;
    }

    if (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
        // Skip the WARP device. We know it will fail.
        goto Exit;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Detected GPU %d: %S (%x:%x)",
                adapterIndex,
                adapterDesc.Description,
                adapterDesc.VendorId,
                adapterDesc.DeviceId);

    hr = D3D11CreateDevice(adapter.Get(),
                           D3D_DRIVER_TYPE_UNKNOWN,
                           nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT
                       #ifdef QT_DEBUG
                               | D3D11_CREATE_DEVICE_DEBUG
                       #endif
                           ,
                           supportedFeatureLevels,
                           ARRAYSIZE(supportedFeatureLevels),
                           D3D11_SDK_VERSION,
                           &device,
                           &featureLevel,
                           &deviceContext);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11CreateDevice() failed: %x",
                     hr);
        goto Exit;
    }
    else if (adapterDesc.VendorId == 0x8086 && featureLevel <= D3D_FEATURE_LEVEL_11_0 && !qEnvironmentVariableIntValue("D3D11VA_ENABLED")) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Avoiding D3D11VA on old pre-FL11.1 Intel GPU. Set D3D11VA_ENABLED=1 to override.");
        goto Exit;
    }
    else if (featureLevel >= D3D_FEATURE_LEVEL_11_0) {
        // Remember that we found a non-software D3D11 devices with support for
        // feature level 11.0 or later (Fermi, Terascale 2, or Ivy Bridge and later)
        m_DevicesWithFL11Support++;
    }

    hr = device.As(&m_RenderDevice);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::QueryInterface(ID3D11Device1) failed: %x",
                     hr);
        goto Exit;
    }

    hr = deviceContext.As(&m_RenderDeviceContext);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11DeviceContext::QueryInterface(ID3D11DeviceContext1) failed: %x",
                     hr);
        goto Exit;
    }

    // Check which fence types are supported by this GPU
    {
        m_FenceType = SupportedFenceType::None;

        ComPtr<IDXGIAdapter4> adapter4;
        if (SUCCEEDED(adapter.As(&adapter4))) {
            DXGI_ADAPTER_DESC3 desc3;
            if (SUCCEEDED(adapter4->GetDesc3(&desc3))) {
                if (desc3.Flags & DXGI_ADAPTER_FLAG3_SUPPORT_MONITORED_FENCES) {
                    // Monitored fences must be used when they are supported
                    m_FenceType = SupportedFenceType::Monitored;
                }
                else if (desc3.Flags & DXGI_ADAPTER_FLAG3_SUPPORT_NON_MONITORED_FENCES) {
                    // Non-monitored fences must only be used when monitored fences are unsupported
                    m_FenceType = SupportedFenceType::NonMonitored;
                }
            }
        }
    }

    bool separateDevices;
    if (Utils::getEnvironmentVariableOverride("D3D11VA_FORCE_SEPARATE_DEVICES", &separateDevices)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using D3D11VA_FORCE_SEPARATE_DEVICES to override default logic");
    }
    else {
        D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11Options;

        // Check if cross-device sharing works for YUV textures and fences are supported
        hr = m_RenderDevice->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &d3d11Options, sizeof(d3d11Options));
        separateDevices = SUCCEEDED(hr) && d3d11Options.ExtendedResourceSharing && m_FenceType != SupportedFenceType::None;

        if (separateDevices) {
            // The Radon HD 5570 GPU drivers deadlock when decoding into shared texture arrays, so let's
            // limit usage of separate devices to FL 11.1+ GPUs to try to exclude old GPU drivers. We'll
            // exempt Intel GPUs because those have been confirmed to work properly (and the extra fence
            // that this device separation uses acts as a workaround for a bug in their old drivers where
            // they don't properly synchronize between decoder output usage and SRV usage).
            if (featureLevel < D3D_FEATURE_LEVEL_11_1 && adapterDesc.VendorId != 0x8086) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Avoiding texture sharing for old pre-FL11.1 GPU");
                separateDevices = false;
            }
            else if (adapterDesc.VendorId == 0x1ED5) { // Moore Threads (texture is all zero/green)
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Avoiding texture sharing on known broken GPU vendor");
                separateDevices = false;
            }
        }
    }

    // If we're going to use separate devices for decoding and rendering, create the decoding device
    if (!separateDevices || !setupSharedDevice(adapter.Get())) {
        m_DecodeDevice = m_RenderDevice;
        m_DecodeDeviceContext = m_RenderDeviceContext;
        separateDevices = false;
    }

    if (Utils::getEnvironmentVariableOverride("D3D11VA_FORCE_BIND", &m_BindDecoderOutputTextures)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using D3D11VA_FORCE_BIND to override default bind/copy logic");
    }
    else {
        // Skip copying to our own internal texture on Intel GPUs due to
        // significant performance impact of the extra copy. See:
        // https://github.com/moonlight-stream/moonlight-qt/issues/1304
        //
        // Also bind SRVs when using separate decoding and rendering
        // devices as this improves render times by about 2x on my
        // Ryzen 3300U system. The fences we use between decoding
        // and rendering contexts should hopefully avoid any of the
        // synchronization issues we've seen between decoder and SRVs.
        m_BindDecoderOutputTextures = adapterDesc.VendorId == 0x8086 || separateDevices;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Decoder texture access: %s (fence: %s)",
                m_BindDecoderOutputTextures ? "bind" : "copy",
                 m_FenceType == SupportedFenceType::Monitored ? "monitored" :
                    (m_FenceType == SupportedFenceType::NonMonitored ? "non-monitored" : "unsupported"));

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Using %s device for decoding and rendering",
                separateDevices ? "separate" : "shared");

    if (!checkDecoderSupport(adapter.Get())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] D3D11VA: checkDecoderSupport() FAILED for GPU %d: %S",
                    adapterIndex, adapterDesc.Description);
        goto Exit;
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] D3D11VA: checkDecoderSupport() PASSED for GPU %d: %S",
                    adapterIndex, adapterDesc.Description);
        // Remember that we found a device with support for decoding this codec
        m_DevicesWithCodecSupport++;
    }

    success = true;

Exit:
    if (adapterNotFound != nullptr) {
        *adapterNotFound = !adapter;
    }
    if (!success) {
        // §REVIEW-1111：共用 fence 是用這張顯示卡的 device 建的；不放掉的話，換下一張顯示卡試的時候，
        // 上一張的 D3D11 device 會被 fence 一直留到這場結束。
        m_DecodeD2RFence.Reset();
        m_RenderD2RFence.Reset();
        m_DecodeR2DFence.Reset();
        m_RenderR2DFence.Reset();
        m_RenderDeviceContext.Reset();
        m_RenderDevice.Reset();
        m_DecodeDeviceContext.Reset();
        m_DecodeDevice.Reset();
    }
    return success;
}

// §UPSCALE-AUTO：3 組 timestamp query ring。每次放大 draw 前後各記一次，
// 下一次輪到同一個 slot 時用 GetData(..., 0) 非阻塞讀回（資料還沒好就跳過）。
void D3D11VARenderer::createUpscaleTimer()
{
    D3D11_QUERY_DESC dj = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    D3D11_QUERY_DESC ts = { D3D11_QUERY_TIMESTAMP, 0 };
    for (int i = 0; i < kUsRing; i++) {
        if (FAILED(m_RenderDevice->CreateQuery(&dj, &m_UsDisjoint[i])) ||
            FAILED(m_RenderDevice->CreateQuery(&ts, &m_UsBegin[i])) ||
            FAILED(m_RenderDevice->CreateQuery(&ts, &m_UsEnd[i]))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] auto D3D11: CreateQuery failed; "
                        "adaptive probing disabled");
            for (int j = 0; j < kUsRing; j++) {
                m_UsDisjoint[j].Reset();
                m_UsBegin[j].Reset();
                m_UsEnd[j].Reset();
            }
            m_UsReady = false;
            return;
        }
    }
    m_UsReady = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-UPSCALE] auto D3D11: GPU timestamp timer ready");
}

void D3D11VARenderer::pollUpscaleTimer()
{
    if (!m_UsReady) {
        return;
    }
    const int slot = m_UsSlot;
    if (!m_UsPending[slot]) {
        return;
    }
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT djData = {};
    if (m_RenderDeviceContext->GetData(m_UsDisjoint[slot].Get(), &djData,
                                       sizeof(djData), 0) != S_OK) {
        return;  // 還沒好，下一次再讀
    }
    m_UsPending[slot] = false;
    if (djData.Disjoint || djData.Frequency == 0 || !m_UsWasActive[slot] ||
        m_UsTier[slot] != m_AutoUpscale.currentTier()) {
        return;
    }
    UINT64 begin = 0, end = 0;
    if (m_RenderDeviceContext->GetData(m_UsBegin[slot].Get(), &begin, sizeof(begin), 0) != S_OK ||
        m_RenderDeviceContext->GetData(m_UsEnd[slot].Get(), &end, sizeof(end), 0) != S_OK ||
        end <= begin) {
        return;
    }
    const uint64_t ns = (uint64_t)((double)(end - begin) * (1e9 / (double)djData.Frequency));
    m_AutoUpscale.reportCost(ns);
}

void D3D11VARenderer::beginUpscaleTimer()
{
    if (!m_UsReady) {
        return;
    }
    m_UsSlot = (m_UsSlot + 1) % kUsRing;
    pollUpscaleTimer();

    const int slot = m_UsSlot;
    m_RenderDeviceContext->Begin(m_UsDisjoint[slot].Get());
    m_RenderDeviceContext->End(m_UsBegin[slot].Get());
    m_UsWasActive[slot] = true;
    m_UsTier[slot] = m_AutoUpscale.currentTier();
}

void D3D11VARenderer::endUpscaleTimer()
{
    if (!m_UsReady) {
        return;
    }
    const int slot = m_UsSlot;
    m_RenderDeviceContext->End(m_UsEnd[slot].Get());
    m_RenderDeviceContext->End(m_UsDisjoint[slot].Get());
    m_UsPending[slot] = true;
}

const char* D3D11VARenderer::getUpscalerName() const
{
    if (!m_UpscaleActive.load(std::memory_order_relaxed)) {
        return "bilinear";
    }
    return m_AutoUpscale.displayText();
}

bool D3D11VARenderer::resolveAdapterForWindow(SDL_Window* window, int displayIndex, int* adapterIndex)
{
    std::wstring deviceNameW;
    std::string displayName = "unknown";

    if (window != nullptr) {
        SDL_SysWMinfo wmInfo;
        SDL_VERSION(&wmInfo.version);
        if (SDL_GetWindowWMInfo(window, &wmInfo) &&
                wmInfo.subsystem == SDL_SYSWM_WINDOWS &&
                wmInfo.info.win.window != nullptr) {
            HMONITOR monitor = MonitorFromWindow(wmInfo.info.win.window, MONITOR_DEFAULTTONEAREST);
            if (monitor != nullptr) {
                MONITORINFOEXW mi = {};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(monitor, &mi) && mi.szDevice[0] != L'\0') {
                    deviceNameW = mi.szDevice;
                    char utf8Buf[128] = {};
                    const int len = WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1,
                                                        utf8Buf, static_cast<int>(sizeof(utf8Buf)),
                                                        nullptr, nullptr);
                    if (len > 1) {
                        displayName = utf8Buf;
                    }
                }
            }
        }
    }

    int resolvedIndex = -1;
    const char* via = "unknown";

    int outputIndex = 0;
    if (displayIndex >= 0 &&
            SDL_DXGIGetOutputInfo(displayIndex, &resolvedIndex, &outputIndex)) {
        via = "sdl";
    }
    else {
        // 混合顯卡筆電上 DXGI 可能列不出外接螢幕的輸出，退回以 DisplayConfig 的 LUID 比對。
        resolvedIndex = -1;
        if (!deviceNameW.empty() && m_Factory != nullptr) {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> modes;
            LONG qdcResult = ERROR_INSUFFICIENT_BUFFER;
            for (int attempt = 0; attempt < 4; attempt++) {
                UINT32 pathCount = 0;
                UINT32 modeCount = 0;
                qdcResult = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
                if (qdcResult != ERROR_SUCCESS || pathCount == 0) {
                    paths.clear();
                    break;
                }
                paths.resize(pathCount);
                modes.resize(modeCount);
                qdcResult = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS,
                                               &pathCount, paths.data(),
                                               &modeCount, modes.data(),
                                               nullptr);
                if (qdcResult == ERROR_SUCCESS) {
                    paths.resize(pathCount);
                    break;
                }
                if (qdcResult != ERROR_INSUFFICIENT_BUFFER) {
                    paths.clear();
                    break;
                }
            }

            if (qdcResult == ERROR_SUCCESS && !paths.empty()) {
                std::vector<std::wstring> sourceNames;
                std::vector<DxgiAdapterMatch::Luid> sourceLuids;
                sourceNames.reserve(paths.size());
                sourceLuids.reserve(paths.size());

                for (const auto& path : paths) {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName = {};
                    srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    srcName.header.size = sizeof(srcName);
                    srcName.header.adapterId = path.sourceInfo.adapterId;
                    srcName.header.id = path.sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&srcName.header) == ERROR_SUCCESS &&
                            srcName.viewGdiDeviceName[0] != L'\0') {
                        sourceNames.emplace_back(srcName.viewGdiDeviceName);
                        sourceLuids.push_back({
                            static_cast<uint32_t>(path.sourceInfo.adapterId.LowPart),
                            static_cast<int32_t>(path.sourceInfo.adapterId.HighPart)
                        });
                    }
                }

                std::vector<DxgiAdapterMatch::DisplaySource> sources;
                sources.reserve(sourceNames.size());
                for (size_t i = 0; i < sourceNames.size(); i++) {
                    sources.push_back({ sourceNames[i].c_str(), sourceLuids[i] });
                }

                std::vector<DxgiAdapterMatch::Luid> adapterLuids;
                for (UINT i = 0; ; i++) {
                    ComPtr<IDXGIAdapter1> adapter;
                    const HRESULT enumHr = m_Factory->EnumAdapters1(i, &adapter);
                    if (enumHr == DXGI_ERROR_NOT_FOUND) {
                        break;
                    }
                    if (FAILED(enumHr) || !adapter) {
                        // 保留索引對齊，避免後面的顯示卡編號往左位移。
                        adapterLuids.push_back({});
                        continue;
                    }
                    DXGI_ADAPTER_DESC1 desc = {};
                    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                        adapterLuids.push_back({
                            static_cast<uint32_t>(desc.AdapterLuid.LowPart),
                            static_cast<int32_t>(desc.AdapterLuid.HighPart)
                        });
                    }
                    else {
                        adapterLuids.push_back({});
                    }
                }

                const int matched = DxgiAdapterMatch::matchDisplayAdapter(
                    sources.data(), sources.size(), deviceNameW.c_str(),
                    adapterLuids.data(), adapterLuids.size());
                if (matched >= 0) {
                    resolvedIndex = matched;
                    via = "displayconfig";
                }
            }
        }
    }

    if (adapterIndex != nullptr) {
        *adapterIndex = resolvedIndex;
    }

    char lineBuf[256];
    snprintf(lineBuf, sizeof(lineBuf),
             "[VIPLE-D3D11] display adapter: index=%d via=%s display=%s",
             resolvedIndex, via, displayName.c_str());
    bool shouldLog = false;
    {
        static std::mutex s_LastLogMutex;
        static std::string s_LastLog;
        std::lock_guard<std::mutex> lk(s_LastLogMutex);
        if (s_LastLog != lineBuf) {
            s_LastLog = lineBuf;
            shouldLog = true;
        }
    }
    if (shouldLog) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", lineBuf);
    }

    return resolvedIndex >= 0;
}

bool D3D11VARenderer::initialize(PDECODER_PARAMETERS params)
{
    HRESULT hr;

    m_DecoderParams = *params;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] D3D11VARenderer::initialize() called for videoFormat=0x%x %dx%d@%dfps vds=%d testOnly=%d",
                params->videoFormat, params->width, params->height, params->frameRate,
                params->vds, params->testOnly);

    if (qgetenv("D3D11VA_ENABLED") == "0") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "D3D11VA is disabled by environment variable");
        return false;
    }

    hr = CreateDXGIFactory2(
#ifdef QT_DEBUG
        DXGI_CREATE_FACTORY_DEBUG,
#else
        0,
#endif
        __uuidof(IDXGIFactory5),
        (void**)&m_Factory);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "CreateDXGIFactory() failed: %x",
                     hr);
        return false;
    }

    // DisplayConfig 備援需要透過 m_Factory 列舉 LUID，因此先建立 factory 再查詢。
    // 即使查不到（m_AdapterIndex == -1）也不放棄 D3D11，改走下方逐張試迴圈。
    resolveAdapterForWindow(params->window, SDL_GetWindowDisplayIndex(params->window), &m_AdapterIndex);

    // First try the adapter corresponding to the display where our window resides.
    // This will let us avoid a copy if the display GPU has the required decoder.
    if (m_AdapterIndex < 0 || !createDeviceByAdapterIndex(m_AdapterIndex)) {
        // If that didn't work, we'll try all GPUs in order until we find one
        // or run out of GPUs (DXGI_ERROR_NOT_FOUND from EnumAdapters())
        bool adapterNotFound = false;
        for (int i = 0; !adapterNotFound; i++) {
            if (i == m_AdapterIndex) {
                // Don't try the same GPU again
                continue;
            }

            if (createDeviceByAdapterIndex(i, &adapterNotFound)) {
                // This GPU worked! Continue initialization.
                break;
            }
        }

        if (adapterNotFound) {
            SDL_assert(!m_RenderDevice);
            SDL_assert(!m_RenderDeviceContext);
            return false;
        }
    }

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
    swapChainDesc.Stereo = FALSE;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.SampleDesc.Quality = 0;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.Scaling = DXGI_SCALING_STRETCH;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    swapChainDesc.Flags = 0;

    // Use waitable swap chain with frame latency = 1 for minimal present queue depth.
    // This allows waitToRender() to block until the GPU is ready for a new frame,
    // reducing render-to-display latency compared to buffering excess frames.
    //
    // Buffer count: 1 front (max frame latency) + 1 back + 1 DWM DirectFlip + 1 AMD safety = 4
    //
    // NB: DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT uses per-swapchain
    // latency control (IDXGISwapChain2::SetMaximumFrameLatency), which does NOT
    // cause SyncInterval 0 Present() calls to block like the per-device
    // IDXGIDevice1::SetMaximumFrameLatency() does.
    swapChainDesc.BufferCount = 1 + 1 + 1 + 1;
    swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    // Use the current window size as the swapchain size
    SDL_GetWindowSize(params->window, (int*)&swapChainDesc.Width, (int*)&swapChainDesc.Height);

    m_DisplayWidth = swapChainDesc.Width;
    m_DisplayHeight = swapChainDesc.Height;

    if (params->videoFormat & VIDEO_FORMAT_MASK_10BIT) {
        swapChainDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    }
    else {
        swapChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    // Use DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING with flip mode for non-vsync case, if possible.
    // NOTE: This is only possible in windowed or borderless windowed mode.
    if (!params->enableVsync) {
        BOOL allowTearing = FALSE;
        hr = m_Factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                            &allowTearing,
                                            sizeof(allowTearing));
        if (SUCCEEDED(hr)) {
            if (allowTearing) {
                // Use flip discard with allow tearing mode if possible.
                swapChainDesc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                m_AllowTearing = true;
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "OS/GPU doesn't support DXGI_FEATURE_PRESENT_ALLOW_TEARING");
            }
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "IDXGIFactory::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING) failed: %x",
                         hr);
            // Non-fatal
        }

        // DXVA2 may let us take over for FSE V-sync off cases. However, if we don't have DXGI_FEATURE_PRESENT_ALLOW_TEARING
        // then we should not attempt to do this unless there's no other option (HDR, DXVA2 failed in pass 1, etc).
        if (!m_AllowTearing && m_DecoderSelectionPass == 0 && !(params->videoFormat & VIDEO_FORMAT_MASK_10BIT) &&
                (SDL_GetWindowFlags(params->window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Defaulting to DXVA2 for FSE without DXGI_FEATURE_PRESENT_ALLOW_TEARING support");
            return false;
        }
    }

    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    // §REVIEW-1111（第二輪）：失敗時 info 沒有填，不能拿裡面的視窗代碼去建 swap chain
    if (!SDL_GetWindowWMInfo(params->window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_GetWindowWMInfo() failed: %s", SDL_GetError());
        return false;
    }

    // Always use windowed or borderless windowed mode.. SDL does mode-setting for us in
    // full-screen exclusive mode (SDL_WINDOW_FULLSCREEN), so this actually works out okay.
    ComPtr<IDXGISwapChain1> swapChain;
    hr = m_Factory->CreateSwapChainForHwnd(m_RenderDevice.Get(),
                                           info.info.win.window,
                                           &swapChainDesc,
                                           nullptr,
                                           nullptr,
                                           &swapChain);

    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGIFactory::CreateSwapChainForHwnd() failed: %x",
                     hr);
        return false;
    }

    hr = swapChain.As(&m_SwapChain);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGISwapChain::QueryInterface(IDXGISwapChain4) failed: %x",
                     hr);
        return false;
    }

    // Set maximum frame latency to 1 for minimal present queue depth
    hr = m_SwapChain->SetMaximumFrameLatency(1);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGISwapChain::SetMaximumFrameLatency(1) failed: %x",
                     hr);
        return false;
    }

    // Get the waitable object for GPU-ready signaling
    m_FrameLatencyWaitableObject = m_SwapChain->GetFrameLatencyWaitableObject();
    if (!m_FrameLatencyWaitableObject) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGISwapChain::GetFrameLatencyWaitableObject() returned null");
        return false;
    }

    // Disable Alt+Enter, PrintScreen, and window message snooping. This makes
    // it safe to run the renderer on a separate rendering thread rather than
    // requiring the main (message loop) thread.
    hr = m_Factory->MakeWindowAssociation(info.info.win.window, DXGI_MWA_NO_WINDOW_CHANGES);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGIFactory::MakeWindowAssociation() failed: %x",
                     hr);
        return false;
    }

    {
        m_HwDeviceContext = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!m_HwDeviceContext) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                        "Failed to allocate D3D11VA device context");
            return false;
        }

        AVHWDeviceContext* deviceContext = (AVHWDeviceContext*)m_HwDeviceContext->data;
        AVD3D11VADeviceContext* d3d11vaDeviceContext = (AVD3D11VADeviceContext*)deviceContext->hwctx;

        // FFmpeg will take ownership of these pointers, so we use CopyTo() to bump the ref count
        m_DecodeDevice.CopyTo(&d3d11vaDeviceContext->device);
        m_DecodeDeviceContext.CopyTo(&d3d11vaDeviceContext->device_context);

        // Set lock functions that we will use to synchronize with FFmpeg's usage of our device context
        d3d11vaDeviceContext->lock = lockContext;
        d3d11vaDeviceContext->unlock = unlockContext;
        d3d11vaDeviceContext->lock_ctx = this;

        int err = av_hwdevice_ctx_init(m_HwDeviceContext);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to initialize D3D11VA device context: %d",
                         err);
            return false;
        }
    }

    if (!setupRenderingResources()) {
        return false;
    }

    // §B-DUMP-D3D11: best-effort init.  No-op if VIPLE_RENDERER_DUMP_DIR
    // env var unset.  Must be after m_DisplayWidth/Height are set + render
    // device + swapchain are created.
    initFrameDump();

    return true;
}

bool D3D11VARenderer::prepareDecoderContext(AVCodecContext* context, AVDictionary**)
{
    context->hw_device_ctx = av_buffer_ref(m_HwDeviceContext);
    if (context->hw_device_ctx == nullptr) {  // §REVIEW-1111（第二輪）
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Using D3D11VA accelerated renderer");

    return true;
}

bool D3D11VARenderer::prepareDecoderContextInGetFormat(AVCodecContext *context, AVPixelFormat pixelFormat)
{
    // Create a new hardware frames context suitable for decoding our specified format
    av_buffer_unref(&context->hw_frames_ctx);
    int err = avcodec_get_hw_frames_parameters(context, m_HwDeviceContext, pixelFormat, &context->hw_frames_ctx);
    if (err < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to get hwframes context parameters: %d",
                     err);
        return false;
    }

    auto framesContext = (AVHWFramesContext*)context->hw_frames_ctx->data;
    auto d3d11vaFramesContext = (AVD3D11VAFramesContext*)framesContext->hwctx;

    // If we're binding output textures directly, we need to add the SRV bind flag
    if (m_BindDecoderOutputTextures) {
        d3d11vaFramesContext->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    }

    // If we're using separate decode and render devices, we need to create shared textures
    if (m_DecodeDevice != m_RenderDevice) {
        d3d11vaFramesContext->MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    }

    // §REVIEW-1119：av_hwframe_ctx_init 才會真的配置貼圖陣列。寬高或 pool 在那之後才擋，惡意 SPS 已經把 VRAM 吃掉。
    // 256 是編碼區塊對齊的寬容（HEVC CTU、AV1 superblock），不是另一組解析度。pool 上限留白給參考幀，正常串流遠低於它。
    const int pool = framesContext->initial_pool_size;
    int maxW = 16384;
    int maxH = 16384;
    if (m_DecoderParams.width > 0 && m_DecoderParams.width < 16384 - 256) {
        maxW = m_DecoderParams.width + 256;
    }
    if (m_DecoderParams.height > 0 && m_DecoderParams.height < 16384 - 256) {
        maxH = m_DecoderParams.height + 256;
    }
    if (framesContext->width <= 0 || framesContext->height <= 0 ||
            framesContext->width > maxW || framesContext->height > maxH ||
            pool <= 0 || pool > 128) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA hwframes rejected: %dx%d pool=%d (negotiated %dx%d)",
                     framesContext->width, framesContext->height, pool,
                     m_DecoderParams.width, m_DecoderParams.height);
        av_buffer_unref(&context->hw_frames_ctx);
        return false;
    }

    // Mimic the logic in ff_decode_get_hw_frames_ctx() which adds an extra 3 frames
    if (framesContext->initial_pool_size) {
        framesContext->initial_pool_size += 3;
    }

    err = av_hwframe_ctx_init(context->hw_frames_ctx);
    if (err < 0) {
        av_buffer_unref(&context->hw_frames_ctx);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed initialize hwframes context: %d",
                     err);
        return false;
    }

    if (!setupFrameRenderingResources(framesContext)) {
        av_buffer_unref(&context->hw_frames_ctx);
        return false;
    }

    return true;
}

void D3D11VARenderer::waitToRender()
{
    // Wait for the GPU to be ready to accept a new frame.
    // The waitable swap chain object is signaled when the present queue
    // has room, ensuring we don't start rendering too early and pile up
    // frames in the GPU pipeline (which adds display latency).
    if (m_FrameLatencyWaitableObject) {
        WaitForSingleObjectEx(m_FrameLatencyWaitableObject, 100, TRUE);
    }
}

void D3D11VARenderer::renderFrame(AVFrame* frame)
{
    // §REVIEW-1111：繪製整段持有 m_RenderLock。解碼與繪圖用不同裝置時（多數顯示卡的預設），下面不會拿 m_ContextLock，
    // 而主執行緒的 notifyWindowChanged 會在同一時間對同一個 immediate context 與 swapchain 做 Flush／ResizeBuffers——
    // immediate context 不能跨執行緒同時用，swapchain 在別的執行緒 Present 期間 ResizeBuffers 會裝置移除或當掉。
    // 順序固定：先 m_RenderLock、再 m_ContextLock。
    struct RenderLockGuard {
        SDL_mutex* m;
        explicit RenderLockGuard(SDL_mutex* mtx) : m(mtx) { SDL_LockMutex(m); }
        ~RenderLockGuard() { SDL_UnlockMutex(m); }
    } renderLockGuard(m_RenderLock);

    // Acquire the context lock for rendering to prevent concurrent
    // access from inside FFmpeg's decoding code
    if (m_DecodeDevice == m_RenderDevice) {
        lockContext(this);
    }

    // §REVIEW-1215 R059：每幀先清掉補幀旗標，只有補幀真的 Present 成功才設回 true；FRUC 暫停或走正常路徑時才不會把真實幀算成補幀。
    m_FRUCLastFrameInterpolated = false;
    m_FRUCLastFrameInterpCount = 0;

    // §REVIEW-1119：ResizeBuffers 失敗時 RTV 已經放掉，呼叫端要等解鎖後才重建解碼器。
    // 這段空窗不能把空指標交給 ClearRenderTargetView。正常情況只多一次比較。
    if (!m_RenderTargetView) {
        if (m_DecodeDevice == m_RenderDevice) {
            unlockContext(this);
        }
        return;
    }

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    UINT flags;
    if (m_AllowTearing) {
        SDL_assert(!m_DecoderParams.enableVsync);
        flags = DXGI_PRESENT_ALLOW_TEARING;
    }
    else {
        flags = 0;
    }

    HRESULT hr = S_OK;

    // Colorspace update (rare; only when HDR metadata changes)
    if (frame->color_trc != m_LastColorTrc) {
        if (frame->color_trc == AVCOL_TRC_SMPTE2084) {
            hr = m_SwapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "IDXGISwapChain::SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) failed: %x",
                             hr);
            }
        }
        else {
            hr = m_SwapChain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "IDXGISwapChain::SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) failed: %x",
                             hr);
            }
        }
        m_LastColorTrc = frame->color_trc;
    }

    // VipleStream: Apply deferred swap chain latency change (set by keyboard thread)
    int pendingLatency = m_PendingSwapChainLatency.exchange(0);
    if (pendingLatency > 0 && m_SwapChain) {
        m_SwapChain->SetMaximumFrameLatency(pendingLatency);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] SwapChain max frame latency set to %d", pendingLatency);
    }

    // VipleStream: Lazy-init FRUC on first frame (avoids CUDA context pollution from probing).
    // v1.2.56: removed `frameRate <= 180` cap — same rationale as the
    // matching cap removal in Session::initialize. m_DecoderParams.frameRate
    // here is the POST-FRUC-halving value (i.e. what server actually sends),
    // so for user-fps=244 it's 122, which used to slip through; for
    // user-fps=360 it's 180 (still <=); only user-fps>360 would have
    // tripped. Removing the gate future-proofs and makes the intent
    // explicit: if the user enabled FRUC, initialize FRUC regardless of
    // rate.
    // §REVIEW-1104（診斷）：CLI 開串流時 D3D11 補幀從沒初始化，印一次這個閘門的每個條件
    {
        static std::atomic<bool> s_FrucGateLogged{false};
        bool expected = false;
        if (s_FrucGateLogged.compare_exchange_strong(expected, true)) {
            // §REVIEW-1119：%p 會把堆積位址寫進一般日誌。這個閘門只需要知道指標在不在。
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] D3D11 gate (first frame): enable=%d vrFlags=0x%x fruc=%d generic=%d initFailed=%d hasPrefs=%d",
                        (int)StreamingPreferences::get(nullptr)->enableFrameInterpolation, (unsigned)LiGetVrFlags(),
                        (int)(m_FRUC != nullptr), (int)(m_GenericFRUC != nullptr), (int)m_FRUCInitFailed,
                        (int)(StreamingPreferences::get(nullptr) != nullptr));
        }
    }
    // §VR：VR session 不做 FRUC（幀與 0x81 pose 一一對應，補幀會破壞配對）
    // §PERF-R3（2026-11-26）：補幀關閉時這行每幀都會評到；get() 每次拿一次全域讀寫鎖。
    // 偏好設定物件是行程內唯一、建立後不釋放的單例，指標存一次即可；欄位仍每幀即時讀，行為不變
    static StreamingPreferences* const s_Prefs = StreamingPreferences::get(nullptr);
    if (!m_FRUC && !m_GenericFRUC && !m_FRUCInitFailed
        && s_Prefs->enableFrameInterpolation
        && !(LiGetVrFlags() & VIPLE_VR_SF_ENABLED)) {
        // v1.3.40: 1080p hard floor 移除（使用者明確要求）。
        // 過去把 streamW>=1920 && streamH>=1080 當成「FRUC 至少 1080p」
        // 的 minimum intent gate，但實務上：
        //   - 720p 串流 + 90 fps 也想要 client-side interp
        //   - Generic 後端不依賴 1080p（compute shader
        //     dispatch 維度跟 stream resolution 一致，dispatch 比 1080p
        //     小只會更快）
        //   - 真正會擋的是 GPU watchdog（4K iGPU TDR 已在 initFRUC 內部
        //     有 cap），不是 720p 太小
        // 直接呼叫 initFRUC()，讓 backend cascade 自己決定能不能跑。
        // 如果 initFRUC 失敗才顯示 overlay。
        if (!initFRUC()) {
            m_FRUCInitFailed = true;
            if (Session::get()) {
                Session::get()->getOverlayManager().updateOverlayText(
                    Overlay::OverlayStatusUpdate,
                    "Frame interpolation is not available on this device");
                Session::get()->getOverlayManager().setOverlayState(
                    Overlay::OverlayStatusUpdate, true);
                // Restore server FPS to original (we halved it at start for FRUC)
                if (Session::get()->getOriginalFps() > 0) {
                    LiRequestFpsChange(Session::get()->getOriginalFps());
                }
            }
        }
    }

    // §FLAT-FRUC-SRV（2026-12-01）：這一張的 server 向量（解碼執行緒從位元流剝出來的，key＝frame->pts）。
    // 每一張都要取（跳過補幀的那幾張也一樣），連續性才判斷得出來：上一張不是幀號 −1 時向量對不上，改用零向量（＝平均）。
    auto srvFeed = [&](bool use) {
        if (!m_SrvFruc) {
            return;
        }
        // §FRUC-SRV-3X：這一幀是否跑兩次 warp（降級成 2x 時只補一張 t=1/2）
        const bool srvEffTriple = m_SrvTripleRequested && !m_SrvTripleDowngraded;
        // §FRUC-VIDEO-RECT：補幀貼圖跟視窗一樣含黑邊（影片等比置中畫進去），向量只涵蓋影片的部分。renderVideo() 剛用這個
        // 範圍畫完這一張，直接由它換算，縮放、網格原點與取樣範圍都以它為準。
        const SrvWarp::Rect videoRect = SrvWarp::videoRectFromNdc(m_VideoNdcRect.x, m_VideoNdcRect.y,
                                                                 m_VideoNdcRect.w, m_VideoNdcRect.h,
                                                                 m_FrucTextureWidth, m_FrucTextureHeight);
        if (use) {
            m_SrvFruc->setEffectiveTriple(srvEffTriple);
            m_SrvFruc->setRepeat(false);  // 預設照向量位移；信心不足的那一張再改成重複
            m_SrvFruc->setVideoRect(videoRect);
            if (videoRect.left != m_SrvLoggedRect.left || videoRect.top != m_SrvLoggedRect.top ||
                    videoRect.right != m_SrvLoggedRect.right || videoRect.bottom != m_SrvLoggedRect.bottom) {
                m_SrvLoggedRect = videoRect;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] video area in the %dx%d interpolation texture: %.1f,%.1f - %.1f,%.1f "
                            "(window %dx%d, stream %dx%d)",
                            m_FrucTextureWidth, m_FrucTextureHeight,
                            videoRect.left, videoRect.top, videoRect.right, videoRect.bottom,
                            m_DisplayWidth, m_DisplayHeight, frame->width, frame->height);
            }
        }
        FlatMv::Field f;
        const bool got = frame->pts != AV_NOPTS_VALUE && FlatMv::take(frame->pts, f);
        bool ok = false;
        bool lowConf = false;
        if (got) {
            const bool contiguous = m_SrvHaveLast && f.frameNumber == m_SrvLastFrameNumber + 1;
            m_SrvLastFrameNumber = f.frameNumber;
            m_SrvHaveLast = true;
            lowConf = (f.flags & flat_mv_wire::k_flag_low_confidence) != 0;
            ok = contiguous && !f.xy.empty() && f.gridW > 0 && f.srcW > 0 && f.srcH > 0;
            if (use && ok && lowConf) {
                // §FLAT-FRUC-SRV-AUTO：信心不足（快甩／轉場）時重複上一張（內插）／這一張（外推），比錯位移好。
                // §REVIEW-1215 R067：這裡原本固定要求重複上一張；外推時 SrvAssistFRUC 兩張輸入都綁這一張，所以顯示出來
                // 剛好沒有倒退，但那是碰巧，改成明確指定。
                m_SrvFruc->setRepeat(true);
                m_SrvFruc->setField(nullptr, 0, 0, 0);
                static std::atomic<bool> s_RepeatLogged{false};
                if (!s_RepeatLogged.exchange(true)) {
                    const bool extrap = m_SrvFruc->mode() == SrvAssistFRUC::Mode::Extrap;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-SRV] low-confidence vectors: repeating the %s frame (D3D11, %s)",
                                extrap ? "current" : "previous", extrap ? "extrapolate" : "interpolate");
                }
            }
            else if (use && ok) {
                // 向量是 server 擷取解析度的像素：換算到補幀貼圖上的影片範圍（不是整張貼圖，四周可能是黑邊）。
                // §REVIEW-1203 #4：兩軸分開換算（補幀貼圖可能被夾成和擷取不同的長寬比）
                const SrvWarp::Scale scale = SrvWarp::fieldScale(videoRect, f.srcW, f.srcH);
                for (size_t i = 0; i + 1 < f.xy.size(); i += 2) {
                    f.xy[i] *= scale.x;
                    f.xy[i + 1] *= scale.y;
                }
                m_SrvFruc->setField(f.xy.data(), f.gridW, f.gridH, f.cell * scale.x, f.cell * scale.y);
            }
            else if (use && (f.flags & 0x01)) {
                ok = true;  // 靜止：零向量本來就對（算「用向量」，因為結果正確）
                m_SrvFruc->setField(nullptr, 0, 0, 0);
            }
            else if (use) {
                m_SrvFruc->setField(nullptr, 0, 0, 0);
            }
        }
        else {
            m_SrvHaveLast = false;
            if (use) {
                m_SrvFruc->setField(nullptr, 0, 0, 0);
            }
        }
        if (use) {
            auto& st = FlatMv::stats();
            if (ok && got && lowConf) {
                st.lowConfidence++;
            }
            else if (ok && got) {
                st.used++;
            }
            else {
                st.fallbackBlend++;
            }
            st.gpuUsX100.store((uint32_t)(m_SrvFruc->getLastWarpTimeMs() * 100.0));
            // §FRUC-SRV-3X：每幀更新有效倍率與實際補出的張數（3x +2、2x／降級 +1）
            FlatMv::setEffectiveRatio(srvEffTriple ? 3 : 2);
            st.interpFrames += srvEffTriple ? 2u : 1u;
        }
        m_SrvFramesSeen++;
        FlatMv::maybeLog();
    };

    // VipleStream: Frame gap detection - detect late/dropped frames.
    //
    // Earlier logic used the single-gap threshold `gap > expectedMs * 2`
    // which created a feedback loop with FRUC: one FRUC-added vsync wait
    // could push the next gap above 2x expected, triggering skipFrame, which
    // latched the system into 60 FPS (always skipping interp). PresentMon
    // confirmed all FRUC configs delivered only 60 presents/s vs 60 baseline.
    //
    // New policy: compare ROLLING-AVERAGE gap against a higher threshold
    // (2.5x expected). This tolerates isolated spikes from vsync waits while
    // still detecting sustained frame famine from a stalled connection.
    uint64_t now = SDL_GetTicks();
    uint64_t gap = (m_LastRenderTimeMs > 0) ? (now - m_LastRenderTimeMs) : 0;
    uint32_t expectedMs = (m_DecoderParams.frameRate > 0) ? (1000 / m_DecoderParams.frameRate) : 33;
    m_LastRenderTimeMs = now;
    m_RenderFrameCount++;
    // §FLAT-FRUC-SRV-AUTO：client 端體驗指標（真實出幀間隔、補幀 GPU 成本）交給共用的停用判斷
    if (FlatMv::expected()) {
        FlatMv::noteClientFrame((double)gap, (double)expectedMs, FlatMv::frucGpuMs(), m_SrvFruc != nullptr);
    }

    // Update rolling window of recent gaps (skip bootstrap frames).
    if (m_RenderFrameCount > 2) {
        m_RecentGapsMs[m_RecentGapsIdx] = gap;
        m_RecentGapsIdx = (m_RecentGapsIdx + 1) % FRUC_GAP_WINDOW;
    }

    // Average gap over the window (0 entries count as "haven't filled yet"
    // and are ignored, defaulting to expectedMs so we don't mis-flag boot).
    uint64_t gapSum = 0;
    int gapN = 0;
    for (int i = 0; i < FRUC_GAP_WINDOW; i++) {
        if (m_RecentGapsMs[i] > 0) { gapSum += m_RecentGapsMs[i]; gapN++; }
    }
    uint64_t gapAvg = (gapN > 0) ? (gapSum / gapN) : expectedMs;

    // `frameLate` latches when the sustained gap exceeds 2.5x expected.
    // 10-frame warm-up stays to avoid tripping during decoder init.
    bool frameLate = (m_RenderFrameCount > 10) && (gapAvg * 2 > expectedMs * 5);

    // §B-DUMP-BYPASS 2026-05-07 — when bypass-budget env is set (for ML
    // diagnostic dump comparison), force-disable the late-frame skip so
    // interp Present ALWAYS happens.  Without this, slow ML inference
    // (e.g. an ML backend at 87ms) keeps gapAvg > 2.5× expected → continuous
    // skip → BMP dump shows fewer interp frames than real frames, which
    // defeats the diagnostic purpose.  Trade: visual stutter is worse,
    // but user gets to SEE what each ML backend actually produces.
    static const bool s_bypassBudget =
        qEnvironmentVariableIntValue("VIPLE_FRUC_BYPASS_BUDGET") != 0;
    if (s_bypassBudget) {
        frameLate = false;
    }

    // VipleStream: Check connection quality (3C — pause FRUC on poor connection)
    bool connectionPoor = false;
    if (Session::get()) {
        connectionPoor = Session::get()->isConnectionPoor();
    }

    // §FLAT-FRUC-SRV-AV1（2026-12-01）：協商後若超過 2 秒仍未收到任何向量（例如舊 server 遇到 AV1 或不支援），
    // 自動熱切換為 GenericFRUC 並更新狀態原因，避免一直停在零向量混合。必須在 renderVideo() 之前切換，RTV 才會對。
    // §FLAT-FRUC-SRV-AUTO（2026-12-02）：主機自己量到太慢、或 client 量到體驗指標超標 → 平順切回 Generic。
    // 這裡不動串流、不重建解碼器；切換後由 shouldRetryServerAssist() 在 60/180/300 秒後再試。
    // §REVIEW-1215 R059：fallback 失敗時設定退避時間，避免每幀重建 GenericFRUC；成功切換後清除。
    const uint64_t autoNow = SDL_GetTicks64();
    if (m_SrvFruc && FlatMv::autoDisabled() && !m_FRUCPaused &&
            autoNow >= m_SrvFallbackRetryAtMs) {
        static uint64_t s_LastAutoLogMs = 0;
        if (s_LastAutoLogMs == 0 || autoNow - s_LastAutoLogMs > 5000) {
            s_LastAutoLogMs = autoNow;
            char detail[256];
            FlatMv::formatAutoOffDetail(detail, sizeof(detail));
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] auto-disabled (%s): %s - falling back to Generic interpolation without interrupting the stream",
                        FlatMv::autoOffReasonCode(), detail[0] ? detail : "measured thresholds exceeded");
        }
        if (fallbackSrvToGeneric()) {
            m_SrvFallbackRetryAtMs = 0;
            FlatMv::scheduleRetry(60000);
        }
        else {
            m_SrvFallbackRetryAtMs = autoNow + 60000;
        }
    }
    else if (!m_SrvFruc && FlatMv::expected() && !m_FRUCPaused && FlatMv::shouldRetryServerAssist()) {
        if (!retrySrvAssist()) {
            FlatMv::scheduleRetry(60000);
        }
    }

    if (m_SrvFruc && !m_SrvGotAnyVector && !m_FRUCPaused) {
        if (FlatMv::stats().auWith.load(std::memory_order_relaxed) > 0) {
            m_SrvGotAnyVector = true;
        }
        else {
            const uint64_t elapsedMs = SDL_GetTicks64() - m_SrvInitTimeMs;
            const bool alreadyUnavailable = FlatMv::unavailableReason() != FlatMv::UnavailableReason::None;
            if (alreadyUnavailable || (elapsedMs >= 2000 && (m_SrvFramesSeen >= 10 || elapsedMs >= 2500))) {
                if (!alreadyUnavailable) {
                    FlatMv::markFallbackToGeneric(FlatMv::UnavailableReason::NoVectorsTimeout);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] no motion vectors received after %llu ms (%d frames, codec=%d, auWithout=%u, reason=%s) - switching to Generic interpolation",
                            (unsigned long long)elapsedMs, m_SrvFramesSeen, FlatMv::codec(),
                            FlatMv::stats().auWithout.load(std::memory_order_relaxed),
                            FlatMv::unavailableReasonCode(FlatMv::unavailableReason()));
                fallbackSrvToGeneric();
            }
        }
    }

    // VipleStream: FRUC skip path — late frame or poor connection
    // Skip interpolation to reduce latency: present real frame ASAP
    if ((frameLate || connectionPoor) && m_GenericFRUC && m_GenericFRUC->isInitialized() && !m_FRUCPaused) {
        // Render to FRUC texture (updates internal state for next frame)
        ID3D11RenderTargetView* gfrucRTV = m_GenericFRUC->getRenderRTV();
        m_RenderDeviceContext->OMSetRenderTargets(1, &gfrucRTV, nullptr);
        m_RenderDeviceContext->ClearRenderTargetView(gfrucRTV, clearColor);
        setViewport(m_FrucTextureWidth, m_FrucTextureHeight);
        renderVideo(frame);

        m_FrucQueueGuard.clearWindow();  // §REVIEW-1224 P6-1：這張只送一張、不等更新，不能拿來看平常值

        // Skip ME/warp, just update prev frame
        srvFeed(false);  // §FLAT-FRUC-SRV：記下幀號（連續性）
        m_GenericFRUC->skipFrame(m_RenderDeviceContext.Get());
        m_FRUCLastFrameInterpolated = false;
        m_FrucSkipCount++;

        // Blit real frame directly to swapchain, present immediately (no V-sync)
        m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
        setViewport(m_DisplayWidth, m_DisplayHeight);
        blitFRUCTexture(m_GenericFRUC->getLastRenderSRV());
        for (int i = 0; i < Overlay::OverlayMax; i++) {
            renderOverlay((Overlay::OverlayType)i);
        }
        {
            dumpBackbufferIfActive("real");  // §B-DUMP-D3D11
            LARGE_INTEGER pBegin, pEnd;
            QueryPerformanceCounter(&pBegin);
            hr = m_SwapChain->Present(0, m_AllowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
            QueryPerformanceCounter(&pEnd);
            recordPresent(m_PresentReal, pBegin, pEnd);
            m_PresentRealTotal++;
        }
    }
    // VipleStream FRUC path (Tier 0: NvOFFRUC — NVIDIA hardware optical flow)
    else if (m_FRUC && m_FRUC->isInitialized() && !m_FRUCPaused) {
        // Render video directly into FRUC's registered render texture
        ID3D11RenderTargetView* frucRTV = m_FRUC->getCurrentRenderRTV();
        m_RenderDeviceContext->OMSetRenderTargets(1, &frucRTV, nullptr);
        m_RenderDeviceContext->ClearRenderTargetView(frucRTV, clearColor);
        setViewport(m_FrucTextureWidth, m_FrucTextureHeight);
        renderVideo(frame);

        // VipleStream v1.2.56: pass timestamp in SECONDS to NvOFRUCWrapper.
        // NvOFFRUC SDK samples use seconds as the `nTimeStamp` unit; our
        // previous ms value (SDL_GetTicks) gave NvOF inputs like 12345.0
        // and 12362.0 — delta interpreted as 17 seconds, which likely
        // triggered NvOFFRUC's "too much time between frames, repeat
        // instead of interpolate" safeguard and explained the observed
        // bRepeat=1 on every non-initial frame at 4K on RTX A1000.
        double frameTimestampSec = static_cast<double>(SDL_GetTicks()) / 1000.0;
        bool hasInterp = m_FRUC->submitFrame(m_RenderDeviceContext.Get(), frameTimestampSec);
        // §REVIEW-1103：晚到／連線差時原本只有 GenericFRUC 會跳過補幀，NvOFFRUC 照樣多 Present 一張補幀
        //（而且是 V-sync），反而加延遲。NvOF 仍照常 submit（保持它的參考幀連續），只是不顯示補幀、
        // 真實幀改成立即 Present，與 GenericFRUC 的跳過路徑一致。
        const bool nvofSkipInterp = frameLate || connectionPoor;
        if (nvofSkipInterp) {
            m_FrucSkipCount++;
        }
        hasInterp = hasInterp && !nvofSkipInterp;

        // Present interpolated frame first (if available)
        // VipleStream v1.2.56: removed WaitForSingleObjectEx(latency) stall
        // between interp/real Presents — see Generic path below for
        // rationale. Same regression: the wait was eating a full refresh
        // interval per real frame, halving achievable real fps at 4K120.
        if (hasInterp) {
            m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
            setViewport(m_DisplayWidth, m_DisplayHeight);
            m_FRUC->acquireOutputMutex();
            blitFRUCTexture(m_FRUC->getOutputSRV());
            m_FRUC->releaseOutputMutex();
            for (int i = 0; i < Overlay::OverlayMax; i++) {
                renderOverlay((Overlay::OverlayType)i);
            }
            // FRUC: Present interpolated frame with V-sync
            {
                dumpBackbufferIfActive("interp");  // §B-DUMP-D3D11
                LARGE_INTEGER pBegin, pEnd;
                QueryPerformanceCounter(&pBegin);
                hr = m_SwapChain->Present(1, 0);
                QueryPerformanceCounter(&pEnd);
                recordPresent(m_PresentInterp, pBegin, pEnd);
                m_PresentInterpTotal++;
            }
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-FRUC] Present(interp) failed: %x", hr);
                if (m_DecodeDevice == m_RenderDevice) unlockContext(this);
                SDL_Event event;
                event.type = SDL_RENDER_DEVICE_RESET;
                SDL_PushEvent(&event);
                return;
            }
            m_FRUCLastFrameInterpolated = true;  // §REVIEW-1215 R059：補幀確定 Present 成功才計數
            // NO WaitForSingleObjectEx stall here (see Generic path rationale).
        }

        // Present the real frame - blit from FRUC render texture (no re-render needed)
        m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
        setViewport(m_DisplayWidth, m_DisplayHeight);
        blitFRUCTexture(m_FRUC->getLastRenderSRV());
        for (int i = 0; i < Overlay::OverlayMax; i++) {
            renderOverlay((Overlay::OverlayType)i);
        }
        // FRUC requires V-sync to pace 2x presents across separate refresh intervals
        // §REVIEW-1103：跳過補幀時只有一張，照 GenericFRUC 跳過路徑立即 Present（不等 V-sync）
        {
            dumpBackbufferIfActive("real");  // §B-DUMP-D3D11
            LARGE_INTEGER pBegin, pEnd;
            QueryPerformanceCounter(&pBegin);
            hr = nvofSkipInterp ? m_SwapChain->Present(0, m_AllowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0)
                                : m_SwapChain->Present(1, 0);
            QueryPerformanceCounter(&pEnd);
            recordPresent(m_PresentReal, pBegin, pEnd);
            m_PresentRealTotal++;
        }
    }
    // VipleStream FRUC path (Tier 1: GenericFRUC — compute shader, cross-platform)
    else if (m_GenericFRUC && m_GenericFRUC->isInitialized() && !m_FRUCPaused) {
        // §REVIEW-1224 P6-1：網路停一下之後、或主機送得比螢幕快一點點時，送出佇列會墊高而且自己退不回來，之後每一張
        // 都多等好幾格更新。墊高時這一張少送一張補幀（三倍時少第一張），畫面晚出的時間就少一格。
        if (m_FrucPaceDirty.exchange(false)) {
            m_FrucQueueGuard.reset();
            m_FrucHoldTrips = 0;
            m_FrucDisplayHzMs = 0;
        }
        const int queued = queuedPresents();
        m_FrucQueueFrames++;
        if (queued >= 0) m_FrucQueueKnown++;
        const bool wantFewer = m_FrucQueueGuard.observe(queued, static_cast<double>(SDL_GetTicks64()));
        if (wantFewer && m_FrucHold > 1) m_FrucHoldTrips++;  // §REVIEW-1224 P6-2：見 frucHoldRefreshes()

        // Render video into GenericFRUC's render texture (same pattern as NvOFFRUC)
        ID3D11RenderTargetView* gfrucRTV = m_GenericFRUC->getRenderRTV();
        m_RenderDeviceContext->OMSetRenderTargets(1, &gfrucRTV, nullptr);
        m_RenderDeviceContext->ClearRenderTargetView(gfrucRTV, clearColor);
        setViewport(m_FrucTextureWidth, m_FrucTextureHeight);
        renderVideo(frame);

        // §FLAT-FRUC-SRV：外推模式先顯示真幀、再顯示往前推半格的那張（不多加延遲）
        const bool srvExtrapOrder = m_SrvFruc && m_SrvFruc->mode() == SrvAssistFRUC::Mode::Extrap;
        // 真幀（補幀貼圖裡那張）畫到 back buffer 並送出。補幀需要 V-sync，一次更新各亮一張
        LARGE_INTEGER realBlit0 = {}, realBlit1 = {}, realPres1 = {};
        auto presentReal = [&](ID3D11ShaderResourceView* srv, UINT refreshes) {
            m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
            setViewport(m_DisplayWidth, m_DisplayHeight);
            QueryPerformanceCounter(&realBlit0);
            blitFRUCTexture(srv);
            for (int i = 0; i < Overlay::OverlayMax; i++) {
                renderOverlay((Overlay::OverlayType)i);
            }
            QueryPerformanceCounter(&realBlit1);
            dumpBackbufferIfActive("real");  // §B-DUMP-D3D11
            LARGE_INTEGER pBegin;
            QueryPerformanceCounter(&pBegin);
            hr = m_SwapChain->Present(refreshes, 0);
            QueryPerformanceCounter(&realPres1);
            recordPresent(m_PresentReal, pBegin, realPres1);
            m_PresentRealTotal++;
        };
        // §REVIEW-1224 P6-2：240 Hz 螢幕、60 張補成 120 時，每張各亮兩格。原本每張都是 Present(1)，後面那張一來前面那張
        // 就下去：補幀亮一格、真幀亮三格，看起來仍像 60 張。最後一張照舊 Present(1)，網路抖動有餘裕可以吸收。
        const int plannedPresents = (m_SrvFruc && m_SrvTripleRequested && !m_SrvTripleDowngraded) ? 3 : 2;
        const UINT hold = m_FrucHold = frucHoldRefreshes(plannedPresents, srvExtrapOrder);
        // §REVIEW-1224 P6-5：外推時真幀先送出、再做位移。原本先派位移再畫真幀，顯示卡依序執行，真幀要等位移做完
        // 才畫得到（Intel 內顯約 1.1～1.6 ms，三倍時兩次），而外推本來就不需要等。
        if (srvExtrapOrder) {
            presentReal(m_SrvFruc->getRenderSRV(), plannedPresents - (wantFewer ? 1 : 0) > 1 ? hold : 1);
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-FRUC-Generic] Present(real) failed: %x", hr);
                if (m_DecodeDevice == m_RenderDevice) unlockContext(this);
                SDL_Event event;
                event.type = SDL_RENDER_DEVICE_RESET;
                SDL_PushEvent(&event);
                return;
            }
        }

        srvFeed(true);  // §FLAT-FRUC-SRV
        double frameTimestampMs = static_cast<double>(SDL_GetTicks());
        bool hasInterp = m_GenericFRUC->submitFrame(m_RenderDeviceContext.Get(), frameTimestampMs);
        // §FRUC-SRV-3X：三倍這一幀實際補兩張（Interp1、Interp2）
        const bool srvTripleFrame = m_SrvFruc && hasInterp && m_SrvFruc->lastInterpCount() >= 2;
        const bool oneFewer = wantFewer && hasInterp;  // 補幀照算（狀態要連續），只是不送出
        if (oneFewer) m_FrucFewerTotal++;
        m_FrucSubmitCount++;
        // §FLAT-FRUC-SRV：每幀補幀 GPU 時間給浮層（所有後端同一行，方便跟 server 協力比較）
        FlatMv::noteFrucGpuMs(m_GenericFRUC->getLastMeTimeMs() + m_GenericFRUC->getLastMedianTimeMs() +
                              m_GenericFRUC->getLastWarpTimeMs());
        // §FRUC-SRV-3X：兩次 srv_warp 的 GPU 時間超過預算時降成 2x，負載回落再升回 3x
        updateSrvTripleDowngrade();

        // Periodic telemetry: FRUC engagement ratio (skip vs submit) + gap avg.
        // A rising skip_ratio means connection/GPU is struggling to keep up.
        // Per-stage GPU time comes from D3D11 timestamp queries inside
        // GenericFRUC (EMA of the ME and warp dispatches). Reports in
        // ms so we can tell at a glance whether additions to either
        // stage are still in budget.
        // §LOGHYG-FRUC-STATS：前一分鐘照舊每 5 秒；之後一切正常（沒有新的 skip）就 30 秒一行，有 skip 立刻回到 5 秒
        if (now - m_FrucLastStatLogMs > 5000 &&
                (m_FrucStatLogCount < 12 || m_FrucSkipCount != m_FrucLastStatSkip || now - m_FrucLastStatLogMs > 30000)) {
            uint32_t tot = m_FrucSubmitCount + m_FrucSkipCount;
            if (tot > 0) {
                double me_ms     = m_GenericFRUC ? m_GenericFRUC->getLastMeTimeMs() : 0.0;
                double median_ms = m_GenericFRUC ? m_GenericFRUC->getLastMedianTimeMs() : 0.0;
                double warp_ms   = m_GenericFRUC ? m_GenericFRUC->getLastWarpTimeMs() : 0.0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-Stats] submit=%u skip=%u skip_ratio=%.1f%% "
                            "gapAvg=%llums (expected=%ums) "
                            "me_gpu=%.2fms median_gpu=%.2fms warp_gpu=%.2fms (total=%.2fms)",
                            m_FrucSubmitCount, m_FrucSkipCount,
                            100.0 * m_FrucSkipCount / tot,
                            (unsigned long long)gapAvg, (unsigned)expectedMs,
                            me_ms, median_ms, warp_ms,
                            me_ms + median_ms + warp_ms);
            }
            m_FrucLastStatLogMs = now;
            m_FrucLastStatSkip = m_FrucSkipCount;
            m_FrucStatLogCount++;
        }

        // Present interpolated frame first (if available)
        //
        // VipleStream 4K120 path analysis (v1.2.56):
        //   Previous code did: Present(1,0) → WaitForSingleObjectEx(latency)
        //   → Present(1,0). The waitable wait between the two Presents was
        //   added to guard against FLIP_DISCARD dropping the interp. But
        //   with a waitable swap chain + SetMaximumFrameLatency(3) the
        //   second Present(1,0) already vsync-paces itself; the extra
        //   wait only adds a full refresh-interval of CPU-side stall
        //   per real frame. At 244 Hz that was ~4 ms × 60 = 240 ms/s
        //   of pure latency-wait time, pushing FRUC into decoder
        //   backpressure and halving real fps to ~30 at 4K120.
        //
        //   New behaviour: just two vsynced Presents back-to-back.
        //   DXGI waitable-swap-chain semantics already ensure the
        //   in-flight frame count respects SetMaximumFrameLatency(3);
        //   there is no need to block on the waitable between the
        //   two Presents of the SAME input frame. If FLIP_DISCARD
        //   ever does eat the interp on some hardware we can add a
        //   minimal spin-wait on the swap chain's frame-latency
        //   counter instead of the blocking wait.
        if (srvTripleFrame) {
            // §FRUC-SRV-3X：三倍依 buildPresentOrder 的順序呈現三張（內插：補1→補2→真幀；外推：真幀→補1→補2），
            // 三次 Present(1,0) 各佔一個顯示更新，間隔是主機幀間隔的 1/3。
            const FrucSrvTriple::PresentOrder pOrd = FrucSrvTriple::buildPresentOrder(
                hasInterp, true, srvExtrapOrder);
            LARGE_INTEGER tripleBlit0 = realBlit0, triplePresLast = {};
            for (int i = 0; i < pOrd.count; ++i) {
                const FrucSrvTriple::PresentSlot slot = pOrd.order[i];
                if (slot == FrucSrvTriple::PresentSlot::Real && srvExtrapOrder) {
                    continue;  // 上面已經先送出
                }
                if (slot == FrucSrvTriple::PresentSlot::Interp1 && oneFewer) {
                    continue;
                }
                ID3D11ShaderResourceView* srv = nullptr;
                const char* dumpLabel = "interp";
                const char* slotName = "interp";
                if (slot == FrucSrvTriple::PresentSlot::Real) {
                    srv = m_GenericFRUC->getLastRenderSRV();
                    dumpLabel = "real";
                    slotName = "real";
                }
                else if (slot == FrucSrvTriple::PresentSlot::Interp1) {
                    srv = m_GenericFRUC->getOutputSRV();
                    dumpLabel = "interp";
                    slotName = "interp1";
                }
                else {
                    srv = m_SrvFruc->getOutputSRV2();
                    dumpLabel = "interp2";
                    slotName = "interp2";
                }
                m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
                setViewport(m_DisplayWidth, m_DisplayHeight);
                if (tripleBlit0.QuadPart == 0) {
                    QueryPerformanceCounter(&tripleBlit0);
                }
                blitFRUCTexture(srv);
                for (int o = 0; o < Overlay::OverlayMax; o++) {
                    renderOverlay((Overlay::OverlayType)o);
                }
                dumpBackbufferIfActive(dumpLabel);  // §B-DUMP-D3D11
                LARGE_INTEGER pBegin, pEnd;
                QueryPerformanceCounter(&pBegin);
                hr = m_SwapChain->Present(i < pOrd.count - 1 ? hold : 1, 0);
                QueryPerformanceCounter(&pEnd);
                triplePresLast = pEnd;
                if (slot == FrucSrvTriple::PresentSlot::Real) {
                    recordPresent(m_PresentReal, pBegin, pEnd);
                    m_PresentRealTotal++;
                }
                else {
                    recordPresent(m_PresentInterp, pBegin, pEnd);
                    m_PresentInterpTotal++;
                }
                if (FAILED(hr)) {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "[VIPLE-FRUC-Generic] Present(%s) failed: %x", slotName, hr);
                    if (m_DecodeDevice == m_RenderDevice) unlockContext(this);
                    SDL_Event event;
                    event.type = SDL_RENDER_DEVICE_RESET;
                    SDL_PushEvent(&event);
                    return;
                }
                if (slot != FrucSrvTriple::PresentSlot::Real) {
                    m_FRUCLastFrameInterpCount++;
                    m_FRUCLastFrameInterpolated = true;  // 補幀確定 Present 成功才計數
                }
            }
            if (frucPaceLogDue(m_FrucSubmitCount + m_FrucSkipCount)) {
                LARGE_INTEGER freq;
                QueryPerformanceFrequency(&freq);
                const uint64_t totalUs = (uint64_t)((triplePresLast.QuadPart - tripleBlit0.QuadPart) *
                                                    1000000 / freq.QuadPart);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-Pace] triple presents=%d total=%lluus",
                            pOrd.count - (oneFewer ? 1 : 0), (unsigned long long)totalUs);
            }
        }
        else {
        // §REVIEW-1215 R059：全部先歸零，並用 interpTimed 追蹤補幀是否真的完成 blit 與 Present；
        // 外推模式若真幀 Present 失敗就不會跑到補幀區塊，避免診斷 log 讀未初始化值。
        LARGE_INTEGER interpBlit0 = {}, interpBlit1 = {}, interpPres1 = {};
        bool interpTimed = false;
        if (hasInterp && !srvExtrapOrder && !oneFewer) {
            m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
            setViewport(m_DisplayWidth, m_DisplayHeight);
            QueryPerformanceCounter(&interpBlit0);
            blitFRUCTexture(m_GenericFRUC->getOutputSRV());
            for (int i = 0; i < Overlay::OverlayMax; i++) {
                renderOverlay((Overlay::OverlayType)i);
            }
            QueryPerformanceCounter(&interpBlit1);
            // FRUC: Present interpolated frame with V-sync
            {
                dumpBackbufferIfActive("interp");  // §B-DUMP-D3D11
                LARGE_INTEGER pBegin, pEnd;
                QueryPerformanceCounter(&pBegin);
                hr = m_SwapChain->Present(hold, 0);
                QueryPerformanceCounter(&pEnd);
                interpPres1 = pEnd;
                recordPresent(m_PresentInterp, pBegin, pEnd);
                m_PresentInterpTotal++;
            }
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-FRUC-Generic] Present(interp) failed: %x", hr);
                if (m_DecodeDevice == m_RenderDevice) unlockContext(this);
                SDL_Event event;
                event.type = SDL_RENDER_DEVICE_RESET;
                SDL_PushEvent(&event);
                return;
            }
            interpTimed = true;
            m_FRUCLastFrameInterpolated = true;  // §REVIEW-1215 R059：補幀確定 Present 成功才計數
            // NO WaitForSingleObjectEx here — vsync on the next Present
            // paces correctly and the waitable wait was double-counting.
        }

        // Present the real frame - blit from GenericFRUC's render texture
        if (!srvExtrapOrder) {
            presentReal(m_GenericFRUC->getLastRenderSRV(), 1);
        }
        // §FLAT-FRUC-SRV：外推模式——真幀之後才顯示外推的那張
        if (hasInterp && srvExtrapOrder && !oneFewer) {
            m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
            setViewport(m_DisplayWidth, m_DisplayHeight);
            QueryPerformanceCounter(&interpBlit0);
            blitFRUCTexture(m_GenericFRUC->getOutputSRV());
            for (int i = 0; i < Overlay::OverlayMax; i++) {
                renderOverlay((Overlay::OverlayType)i);
            }
            QueryPerformanceCounter(&interpBlit1);
            dumpBackbufferIfActive("interp");  // §B-DUMP-D3D11
            LARGE_INTEGER pBegin, pEnd;
            QueryPerformanceCounter(&pBegin);
            hr = m_SwapChain->Present(1, 0);
            QueryPerformanceCounter(&pEnd);
            interpPres1 = pEnd;
            recordPresent(m_PresentInterp, pBegin, pEnd);
            m_PresentInterpTotal++;
            if (SUCCEEDED(hr)) {
                interpTimed = true;
                m_FRUCLastFrameInterpolated = true;  // §REVIEW-1215 R059：補幀確定 Present 成功才計數
            }
        }
        // Per-frame timing diagnostics（單幀快照；頻率見 frucPaceLogDue）
        if (frucPaceLogDue(m_FrucSubmitCount + m_FrucSkipCount) && hasInterp && interpTimed) {
            LARGE_INTEGER freq;
            QueryPerformanceFrequency(&freq);
            auto us = [&](LARGE_INTEGER a, LARGE_INTEGER b) {
                return (uint64_t)((b.QuadPart - a.QuadPart) * 1000000 / freq.QuadPart);
            };
            // §REVIEW-1224 P6-5：外推時真幀在前、補幀在後；固定用「補幀起點到真幀終點」會減出負數（印成 18446744073709…us）
            const LARGE_INTEGER pairBegin = srvExtrapOrder ? realBlit0 : interpBlit0;
            const LARGE_INTEGER pairEnd = srvExtrapOrder ? interpPres1 : realPres1;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-Pace] interp blit=%lluus pres=%lluus | real blit=%lluus pres=%lluus | pair total=%lluus",
                        us(interpBlit0, interpBlit1),
                        us(interpBlit1, interpPres1),
                        us(realBlit0, realBlit1),
                        us(realBlit1, realPres1),
                        us(pairBegin, pairEnd));
        }
        }
    }
    else {
        // Normal rendering path (no FRUC)
        m_RenderDeviceContext->ClearRenderTargetView(m_RenderTargetView.Get(), clearColor);
        m_RenderDeviceContext->OMSetRenderTargets(1, m_RenderTargetView.GetAddressOf(), nullptr);
        renderVideo(frame);
        for (int i = 0; i < Overlay::OverlayMax; i++) {
            renderOverlay((Overlay::OverlayType)i);
        }
        {
            dumpBackbufferIfActive("real");  // §B-DUMP-D3D11
            LARGE_INTEGER pBegin, pEnd;
            QueryPerformanceCounter(&pBegin);
            hr = m_SwapChain->Present(0, flags);
            QueryPerformanceCounter(&pEnd);
            recordPresent(m_PresentReal, pBegin, pEnd);
            m_PresentRealTotal++;
        }
    }

    if (m_DecodeDevice == m_RenderDevice) {
        unlockContext(this);
    }

    // VipleStream: 5-second periodic Present-rate stats. Independent
    // from [VIPLE-FRUC-Stats] because this code path must also run
    // for non-FRUC ("off") configs and the FRUC skip path — FRUC-Stats
    // only fires inside the GenericFRUC branch. Buckets are sorted
    // and flushed in-place; cumulative totals persist.
    if (now - m_PresentLastLogMs > 5000) {
        auto flushBucket = [&](PresentBucket& b, const char* label) {
            if (b.intervalMs.empty()) {
                // Still emit a line so parsers see the config had this bucket
                // (possibly zero presents, useful to distinguish "FRUC off =
                // no interp" from "FRUC on but all interps dropped").
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PRESENT-Stats] %s n=0", label);
                return;
            }
            // §PERF-R3（2026-11-26）：只用到幾個百分位，不必整段排序。由小到大依序 nth_element，
            // 每次只處理上一個位置之後的區段，取到的值與完整排序相同；O(n log n) → O(n)，
            // 每 5 秒在繪製執行緒上少做一次排序。下面的加總與順序無關（只差最後一位的浮點捨入）
            auto selectPct = [](std::vector<double>& s, std::initializer_list<double> ps) {
                size_t from = 0;
                for (double p : ps) {
                    if (s.empty()) return;
                    size_t idx = (size_t)(p * s.size());
                    if (idx >= s.size()) idx = s.size() - 1;
                    if (idx >= from) {
                        std::nth_element(s.begin() + from, s.begin() + idx, s.end());
                        from = idx + 1;
                    }
                }
            };
            selectPct(b.intervalMs, { 0.50, 0.95, 0.99, 0.999 });
            selectPct(b.callLatMs, { 0.95 });
            const size_t n = b.intervalMs.size();
            double intSum = 0; for (auto v : b.intervalMs) intSum += v;
            double callSum = 0; for (auto v : b.callLatMs)  callSum += v;
            const double intMean  = intSum / n;
            const double callMean = b.callLatMs.empty() ? 0.0 : (callSum / b.callLatMs.size());
            auto pct = [&](const std::vector<double>& s, double p) {
                if (s.empty()) return 0.0;
                size_t idx = (size_t)(p * s.size());
                if (idx >= s.size()) idx = s.size() - 1;
                return s[idx];
            };
            const double p50  = pct(b.intervalMs, 0.50);
            const double p95  = pct(b.intervalMs, 0.95);
            const double p99  = pct(b.intervalMs, 0.99);
            const double p999 = pct(b.intervalMs, 0.999);
            const double effFps = (intMean > 0) ? (1000.0 / intMean) : 0.0;
            const double callP95 = pct(b.callLatMs, 0.95);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PRESENT-Stats] %s n=%zu fps=%.2f "
                        "ft_mean=%.3fms p50=%.3f p95=%.3f p99=%.3f p99.9=%.3f "
                        "call_mean=%.3fms p95=%.3f",
                        label, n, effFps, intMean, p50, p95, p99, p999,
                        callMean, callP95);
            b.intervalMs.clear();
            b.callLatMs.clear();
        };
        flushBucket(m_PresentReal,   "real");
        // §LOGHYG-A6 — FRUC 全關（interp 累計 0）時抑制恆零的 "interp n=0"
        // 行與 cumul 的 interp 欄位；session 內只要出現過任何 interp
        // present 就恢復完整輸出（沿用上面 flushBucket 的 n=0 佔位行為，
        // 讓 parser 仍能分辨「FRUC 開但這 5 秒沒 interp」）。
        // §LOGHYG-PRESENT-CUMUL：累計數第一次印、之後每 60 秒一次（每 5 秒的張數上面的 n= 就有）
        const bool logCumul = m_PresentStatFlushes++ % 12 == 0;
        if (m_PresentInterpTotal > 0 || !m_PresentInterp.intervalMs.empty()) {
            flushBucket(m_PresentInterp, "interp");
            if (logCumul) SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PRESENT-Stats] cumul real=%u interp=%u",
                        m_PresentRealTotal, m_PresentInterpTotal);
            // §REVIEW-1224 P6-1：跟累計數一起印（第一次、之後每 60 秒）
            if (logCumul && m_FrucQueueFrames > 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-QUEUE] skipped interp=%u, queued min=%d threshold=%d, stats known %u/%u frames, "
                            "display %.3f Hz, %u refresh(es) per frame%s",
                            m_FrucFewerTotal, m_FrucQueueGuard.lastMin(), m_FrucQueueGuard.threshold(),
                            m_FrucQueueKnown, m_FrucQueueFrames, m_FrucDisplayHz, m_FrucHold,
                            m_FrucHoldTrips >= 2 ? " (longer holds backed the queue up, off)" : "");
                m_FrucQueueFrames = m_FrucQueueKnown = 0;
            }
        }
        else if (logCumul) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PRESENT-Stats] cumul real=%u",
                        m_PresentRealTotal);
        }
        m_PresentLastLogMs = now;
    }

    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGISwapChain::Present() failed: %x",
                     hr);

        // The card may have been removed or crashed. Reset the decoder.
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
    }
}

void D3D11VARenderer::renderOverlay(Overlay::OverlayType type)
{
    // §REVIEW-1119：type 直接當浮層陣列索引。繪製迴圈本身有上限，這裡再擋一次越界。
    if (type < 0 || type >= Overlay::OverlayMax) {
        return;
    }
    if (!Session::get()->getOverlayManager().isOverlayEnabled(type)) {
        return;
    }

    // If the overlay is being updated, just skip rendering it this frame
    if (!SDL_AtomicTryLock(&m_OverlayLock)) {
        return;
    }

    // Reference these objects so they don't immediately go away if the
    // overlay update thread tries to release them.
    ComPtr<ID3D11Texture2D> overlayTexture = m_OverlayTextures[type];
    ComPtr<ID3D11Buffer> overlayVertexBuffer = m_OverlayVertexBuffers[type];
    ComPtr<ID3D11ShaderResourceView> overlayTextureResourceView = m_OverlayTextureResourceViews[type];
    SDL_AtomicUnlock(&m_OverlayLock);

    if (!overlayTexture) {
        return;
    }

    // §REVIEW-1118：頂點緩衝或 SRV 沒建起來就不要畫。release 版的 SDL_assert 擋不住，會把空指標送進 IASetVertexBuffers
    if (!overlayVertexBuffer || !overlayTextureResourceView) {
        return;
    }

    // Bind vertex buffer
    UINT stride = sizeof(VERTEX);
    UINT offset = 0;
    m_RenderDeviceContext->IASetVertexBuffers(0, 1, overlayVertexBuffer.GetAddressOf(), &stride, &offset);

    // Bind pixel shader and resources
    m_RenderDeviceContext->PSSetShader(m_OverlayPixelShader.Get(), nullptr, 0);
    m_RenderDeviceContext->PSSetShaderResources(0, 1, overlayTextureResourceView.GetAddressOf());

    // Draw the overlay with alpha blending
    m_RenderDeviceContext->OMSetBlendState(m_OverlayBlendState.Get(), nullptr, 0xffffffff);
    m_RenderDeviceContext->DrawIndexed(6, 0, 0);
    m_RenderDeviceContext->OMSetBlendState(m_VideoBlendState.Get(), nullptr, 0xffffffff);
}

void D3D11VARenderer::bindVideoVertexBuffer(bool frameChanged, AVFrame* frame)
{
    if (frameChanged || !m_VideoVertexBuffer) {
        // Scale video to the window size while preserving aspect ratio
        SDL_Rect src, dst;
        src.x = src.y = 0;
        src.w = frame->width;
        src.h = frame->height;
        dst.x = dst.y = 0;
        dst.w = m_DisplayWidth;
        dst.h = m_DisplayHeight;
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // Convert screen space to normalized device coordinates
        SDL_FRect renderRect;
        StreamUtils::screenSpaceToNormalizedDeviceCoords(&dst, &renderRect, m_DisplayWidth, m_DisplayHeight);

        // Don't sample from the alignment padding area
        auto framesContext = (AVHWFramesContext*)frame->hw_frames_ctx->data;
        float uMax = (float)frame->width / framesContext->width;
        float vMax = (float)frame->height / framesContext->height;

        VERTEX verts[] =
        {
            {renderRect.x, renderRect.y, 0, vMax},
            {renderRect.x, renderRect.y+renderRect.h, 0, 0},
            {renderRect.x+renderRect.w, renderRect.y, uMax, vMax},
            {renderRect.x+renderRect.w, renderRect.y+renderRect.h, uMax, 0},
        };

        D3D11_BUFFER_DESC vbDesc = {};
        vbDesc.ByteWidth = sizeof(verts);
        vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
        vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbDesc.CPUAccessFlags = 0;
        vbDesc.MiscFlags = 0;
        vbDesc.StructureByteStride = sizeof(VERTEX);

        D3D11_SUBRESOURCE_DATA vbData = {};
        vbData.pSysMem = verts;

        // §REVIEW-1119：ComPtr 的 operator& 會先放掉舊緩衝。先建在區域變數，成功才換上，失敗時上一張頂點緩衝還在。
        ComPtr<ID3D11Buffer> newVertexBuffer;
        HRESULT hr = m_RenderDevice->CreateBuffer(&vbDesc, &vbData, &newVertexBuffer);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateBuffer() failed: %x",
                         hr);
            // §REVIEW-1119：這裡直接 return 會跳過下面的 IASetVertexBuffers。上一幀的浮層或補幀
            // 已經把 IA slot 0 換成別的頂點緩衝；舊的視訊緩衝還在就要重新綁上，否則 DrawIndexed 用錯幾何。
        }
        else {
            m_VideoVertexBuffer = std::move(newVertexBuffer);
            m_VideoNdcRect = renderRect;  // §FRUC-VIDEO-RECT：跟實際在用的頂點緩衝一起換，兩邊才一致
        }
    }

    // §REVIEW-1119：第一次建立就失敗時沒有舊緩衝可綁，交給 renderVideo 跳過 DrawIndexed。
    if (!m_VideoVertexBuffer) {
        return;
    }

    // Bind video rendering vertex buffer
    UINT stride = sizeof(VERTEX);
    UINT offset = 0;
    m_RenderDeviceContext->IASetVertexBuffers(0, 1, m_VideoVertexBuffer.GetAddressOf(), &stride, &offset);
}

void D3D11VARenderer::bindColorConversion(bool frameChanged, AVFrame* frame)
{
    bool yuv444 = (m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_YUV444);
    auto framesContext = (AVHWFramesContext*)frame->hw_frames_ctx->data;

    if (yuv444) {
        // §REVIEW-1215 R059：4:4:4 shader 沒有放大，明確清掉旗標，避免沿用前一次 blit 留下的 true 去量測 1:1 中繼 draw。
        m_UpscaleActive.store(false, std::memory_order_relaxed);
        // We'll need to use one of the 4:4:4 shaders for this pixel format
        switch (m_TextureFormat)
        {
        case DXGI_FORMAT_AYUV:
            m_RenderDeviceContext->PSSetShader(m_VideoPixelShaders[PixelShaders::GENERIC_AYUV].Get(), nullptr, 0);
            break;
        case DXGI_FORMAT_Y410:
            m_RenderDeviceContext->PSSetShader(m_VideoPixelShaders[PixelShaders::GENERIC_Y410].Get(), nullptr, 0);
            break;
        default:
            SDL_assert(false);
        }
    }
    else {
        // §UPSCALE-2D／§UPSCALE-AUTO：串流比視窗／螢幕小時，用 Selector
        // 依實測成本選到的檔位；等比或縮小維持原本的雙線性 shader。
        const int srcW = frame->width  > 0 ? frame->width  : m_DecoderParams.width;
        const int srcH = frame->height > 0 ? frame->height : m_DecoderParams.height;
        const int dstW = m_ViewportWidth  > 0 ? m_ViewportWidth  : m_DisplayWidth;
        const int dstH = m_ViewportHeight > 0 ? m_ViewportHeight : m_DisplayHeight;
        const bool upscaling = m_UpscalingMode != StreamingPreferences::US_OFF &&
                               dstW > 0 && dstH > 0 &&
                               (srcW < dstW || srcH < dstH);
        m_UpscaleActive.store(upscaling, std::memory_order_relaxed);

        if (upscaling) {
            m_AutoUpscale.notifyGeometry(srcW, srcH, dstW, dstH);
            const int tier = m_AutoUpscale.currentTier();
            if (tier == UpscaleAuto::TIER_CATMULL_ROM_CAS && m_BicubicYuvCasPixelShader) {
                m_RenderDeviceContext->PSSetShader(
                    m_VideoPixelShaders[PixelShaders::GENERIC_YUV_420_BICUBIC_CAS].Get(), nullptr, 0);
            }
            else if (tier <= UpscaleAuto::TIER_CATMULL_ROM) {
                m_RenderDeviceContext->PSSetShader(
                    m_VideoPixelShaders[PixelShaders::GENERIC_YUV_420_BICUBIC].Get(), nullptr, 0);
            }
            else {
                m_RenderDeviceContext->PSSetShader(
                    m_VideoPixelShaders[PixelShaders::GENERIC_YUV_420].Get(), nullptr, 0);
            }
        }
        else {
            // We'll need to use the generic 4:2:0 shader for this colorspace and color range combo
            m_RenderDeviceContext->PSSetShader(m_VideoPixelShaders[PixelShaders::GENERIC_YUV_420].Get(), nullptr, 0);
        }

        if (!m_LoggedUpscaler) {
            m_LoggedUpscaler = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] D3D11 direct blit: mode=%d auto tier=%s (only when stream < display)",
                        (int)m_UpscalingMode, UpscaleAuto::tierName(m_AutoUpscale.currentTier()));
        }
    }

    // §REVIEW-1215 R059：hasFrameFormatChanged() 已先更新格式狀態；建立失敗時保留待重建旗標，下一幀繼續重試。
    if (frameChanged) {
        m_CscConstBufDirty = true;
    }
    // If nothing has changed since last frame, we're done
    if (!m_CscConstBufDirty) {
        return;
    }

    D3D11_BUFFER_DESC constDesc = {};
    constDesc.ByteWidth = sizeof(CSC_CONST_BUF);
    constDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constDesc.CPUAccessFlags = 0;
    constDesc.MiscFlags = 0;

    CSC_CONST_BUF constBuf = {};
    std::array<float, 9> cscMatrix;
    std::array<float, 3> yuvOffsets;
    getFramePremultipliedCscConstants(frame, cscMatrix, yuvOffsets);

    std::copy(yuvOffsets.cbegin(), yuvOffsets.cend(), constBuf.offsets);

    // We need to adjust our CSC matrix to be column-major and with float3 vectors
    // padded with a float in between each of them to adhere to HLSL requirements.
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            constBuf.cscMatrix[i * 4 + j] = cscMatrix[j * 3 + i];
        }
    }

    std::array<float, 2> chromaOffset;
    getFrameChromaCositingOffsets(frame, chromaOffset);
    constBuf.chromaOffset[0] = chromaOffset[0] / framesContext->width;
    constBuf.chromaOffset[1] = chromaOffset[1] / framesContext->height;

    // Limit chroma texcoords to avoid sampling from alignment texels
    constBuf.chromaUVMax[0] = frame->width != framesContext->width ?
                                  ((float)(frame->width - 1) / framesContext->width) : 1.0f;
    constBuf.chromaUVMax[1] = frame->height != (int)framesContext->height ?
                                  ((float)(frame->height - 1) / framesContext->height) : 1.0f;

    constBuf.lumaTexMax[0] = frame->width < framesContext->width ?
                                 ((float)frame->width - 0.5f) / framesContext->width : 1.0f;
    constBuf.lumaTexMax[1] = frame->height < framesContext->height ?
                                 ((float)frame->height - 0.5f) / framesContext->height : 1.0f;

    constBuf.lumaTexel[0] = framesContext->width > 0 ? 1.0f / (float)framesContext->width : 0.0f;
    constBuf.lumaTexel[1] = framesContext->height > 0 ? 1.0f / (float)framesContext->height : 0.0f;

    D3D11_SUBRESOURCE_DATA constData = {};
    constData.pSysMem = &constBuf;

    ComPtr<ID3D11Buffer> constantBuffer;
    HRESULT hr = m_RenderDevice->CreateBuffer(&constDesc, &constData, &constantBuffer);
    if (SUCCEEDED(hr)) {
        m_RenderDeviceContext->PSSetConstantBuffers(0, 1, constantBuffer.GetAddressOf());
        m_CscConstBufDirty = false;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateBuffer() failed: %x",
                     hr);
        return;
    }
}

void D3D11VARenderer::renderVideo(AVFrame* frame)
{
    // Insert a fence to force the render context to wait for the decode context to finish writing
    if (m_DecodeDevice != m_RenderDevice) {
        SDL_assert(m_DecodeD2RFence);
        SDL_assert(m_RenderD2RFence);

        lockContext(this);
        if (SUCCEEDED(m_DecodeDeviceContext->Signal(m_DecodeD2RFence.Get(), m_D2RFenceValue))) {
            m_RenderDeviceContext->Wait(m_RenderD2RFence.Get(), m_D2RFenceValue++);
        }
        unlockContext(this);
    }

    // §REVIEW-1119：後面的 bind 會直接用 hw_frames_ctx 的寬高當除數。缺這塊或寬高不是正數就不要畫。正常影格只多幾次比較。
    if (!frame->hw_frames_ctx || !frame->hw_frames_ctx->data ||
            frame->width <= 0 || frame->height <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA frame is missing hw_frames_ctx or has a non-positive size (%dx%d)",
                     frame->width, frame->height);
        return;
    }
    {
        auto hwFrames = (AVHWFramesContext*)frame->hw_frames_ctx->data;
        if (hwFrames->width <= 0 || hwFrames->height <= 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "D3D11VA hw frame pool size is non-positive (%dx%d)",
                         hwFrames->width, hwFrames->height);
            return;
        }
    }

    UINT srvIndex;
    if (m_BindDecoderOutputTextures) {
        // Our indexing logic depends on a direct mapping into m_VideoTextureResourceViews
        // based on the texture index provided by FFmpeg.
        // §REVIEW-1119：data[1] 在 64 位元是完整的 intptr 索引。先截成 32 位元再比大小，高位不是 0 的值可能撞進合法範圍。
        const uintptr_t rawIndex = (uintptr_t)frame->data[1];
        SDL_assert(rawIndex < m_VideoTextureResourceViews.size());
        if (rawIndex >= m_VideoTextureResourceViews.size()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Unexpected texture index: %llu",
                         (unsigned long long)rawIndex);
            return;
        }
        srvIndex = (UINT)rawIndex;
    }
    else {
        // Copy this frame into our video texture
        // §REVIEW-1111（第二輪）：和上面那個分支一樣先對過索引。重建解碼用的貼圖陣列之後，佇列裡還可能有
        // 舊陣列的影格，它的索引對新的陣列可能已經超出範圍。
        // §REVIEW-1119：重建失敗時這兩個貼圖會是空的。索引一樣先比完整的 uintptr，再轉成 UINT。
        if (!m_RenderSharedTextureArray || !m_VideoTexture) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "D3D11VA video texture is not ready");
            return;
        }
        D3D11_TEXTURE2D_DESC arrayDesc = {};
        m_RenderSharedTextureArray->GetDesc(&arrayDesc);
        const uintptr_t rawSlice = (uintptr_t)frame->data[1];
        if (rawSlice >= arrayDesc.ArraySize) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Frame slice index %llu is out of range for the texture array (%u)",
                         (unsigned long long)rawSlice, arrayDesc.ArraySize);
            return;
        }
        const UINT sliceIndex = (UINT)rawSlice;
        m_RenderDeviceContext->CopySubresourceRegion1(m_VideoTexture.Get(), 0, 0, 0, 0,
                                                      m_RenderSharedTextureArray.Get(),
                                                      sliceIndex,
                                                      nullptr, D3D11_COPY_DISCARD);

        // SRV 0 is always mapped to the video texture
        srvIndex = 0;
    }

    bool frameChanged = hasFrameFormatChanged(frame);

    // Bind our vertex buffer
    bindVideoVertexBuffer(frameChanged, frame);

    // Bind our CSC shader (and constant buffer, if required)
    bindColorConversion(frameChanged, frame);

    // §REVIEW-1119：頂點緩衝沒建起來，或 SRV 向量是空的，不要拿空指標去 DrawIndexed。複製已經做完，後面的 fence 仍要送。
    if (m_VideoVertexBuffer && srvIndex < m_VideoTextureResourceViews.size()) {
        // Bind SRVs for this frame
        ID3D11ShaderResourceView* frameSrvs[] = { m_VideoTextureResourceViews[srvIndex][0].Get(), m_VideoTextureResourceViews[srvIndex][1].Get() };
        m_RenderDeviceContext->PSSetShaderResources(0, 2, frameSrvs);

        // Draw the video（§UPSCALE-AUTO：只有放大時才量，量化的是這個 draw）
        const bool measure = m_UpscaleActive.load(std::memory_order_relaxed);
        if (measure) {
            beginUpscaleTimer();
        }
        m_RenderDeviceContext->DrawIndexed(6, 0, 0);
        if (measure) {
            endUpscaleTimer();
        }

        // Unbind SRVs for this frame
        ID3D11ShaderResourceView* nullSrvs[2] = {};
        m_RenderDeviceContext->PSSetShaderResources(0, 2, nullSrvs);
    }

    // Insert a fence to force the decode context to wait for the render context to finish reading
    if (m_DecodeDevice != m_RenderDevice) {
        SDL_assert(m_DecodeR2DFence);
        SDL_assert(m_RenderR2DFence);

        // Because Pacer keeps a reference to the current frame until the next frame is rendered,
        // we insert a wait for the previous frame's fence value rather than the current one.
        // This means the fence should generally not cause a pipeline bubble for the decoder
        // unless rendering is taking much longer than expected.
        if (SUCCEEDED(m_RenderDeviceContext->Signal(m_RenderR2DFence.Get(), m_R2DFenceValue))) {
            lockContext(this);
            SDL_assert(m_R2DFenceValue > 0);
            m_DecodeDeviceContext->Wait(m_DecodeR2DFence.Get(), m_R2DFenceValue - 1);
            unlockContext(this);
            m_R2DFenceValue++;
        }
    }
}

// VipleStream: set the D3D11 viewport. The swap chain and FRUC render targets
// can differ in size (display res vs stream res), so we must switch viewports
// as we change render targets — otherwise the vertex shader maps NDC to the
// old viewport, D3D clips to the new RT bounds, and we get a cropped render.
void D3D11VARenderer::setViewport(int width, int height)
{
    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = 0;
    vp.TopLeftY = 0;
    vp.Width = (FLOAT)width;
    vp.Height = (FLOAT)height;
    vp.MinDepth = 0;
    vp.MaxDepth = 1;
    m_RenderDeviceContext->RSSetViewports(1, &vp);
    m_ViewportWidth = width;
    m_ViewportHeight = height;
}

// VipleStream: Blit a BGRA SRV full-screen using the overlay shader + FRUC blit vertex buffer.
void D3D11VARenderer::blitFRUCTexture(ID3D11ShaderResourceView* srv)
{
    // §REVIEW-1119：CreateBuffer 失敗時這個緩衝是空的，照樣 DrawIndexed 會用未綁定的頂點。正常情況只多一次比較。
    if (!m_FRUCBlitVertexBuffer) {
        return;
    }

    // §UPSCALE-2D／§UPSCALE-AUTO：FRUC 在串流解析度運算，最後這一步才放大
    // 到顯示解析度。檔位由 Selector 依實測成本選；1:1 或縮小仍用原本 shader。
    ID3D11PixelShader* pixelShader = m_OverlayPixelShader.Get();
    bool upscaling = false;
    int srcW = 0, srcH = 0;
    const int dstW = m_ViewportWidth > 0 ? m_ViewportWidth : m_DisplayWidth;
    const int dstH = m_ViewportHeight > 0 ? m_ViewportHeight : m_DisplayHeight;
    if (srv != nullptr) {
        ComPtr<ID3D11Resource> resource;
        srv->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        if (resource && SUCCEEDED(resource.As(&texture))) {
            D3D11_TEXTURE2D_DESC desc = {};
            texture->GetDesc(&desc);
            srcW = (int)desc.Width;
            srcH = (int)desc.Height;
            upscaling = m_UpscalingMode != StreamingPreferences::US_OFF &&
                        dstW > 0 && dstH > 0 &&
                        (srcW < dstW || srcH < dstH);
        }
    }
    m_UpscaleActive.store(upscaling, std::memory_order_relaxed);

    if (upscaling) {
        m_AutoUpscale.notifyGeometry(srcW, srcH, dstW, dstH);
        const int tier = m_AutoUpscale.currentTier();
        if (tier == UpscaleAuto::TIER_CATMULL_ROM_CAS && m_BicubicBlitCasPixelShader) {
            pixelShader = m_BicubicBlitCasPixelShader.Get();
        }
        else if (tier <= UpscaleAuto::TIER_CATMULL_ROM && m_BicubicBlitPixelShader) {
            pixelShader = m_BicubicBlitPixelShader.Get();
        }
    }

    if (!m_LoggedBlitUpscaler) {
        m_LoggedBlitUpscaler = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-UPSCALE] D3D11 FRUC blit: mode=%d auto tier=%s (only when stream < display)",
                    (int)m_UpscalingMode, UpscaleAuto::tierName(m_AutoUpscale.currentTier()));
    }

    m_RenderDeviceContext->PSSetShader(pixelShader, nullptr, 0);
    UINT stride = sizeof(VERTEX);
    UINT offset = 0;
    m_RenderDeviceContext->IASetVertexBuffers(0, 1, m_FRUCBlitVertexBuffer.GetAddressOf(), &stride, &offset);
    m_RenderDeviceContext->PSSetShaderResources(0, 1, &srv);
    if (upscaling) {
        beginUpscaleTimer();
    }
    m_RenderDeviceContext->DrawIndexed(6, 0, 0);
    if (upscaling) {
        endUpscaleTimer();
    }
    ID3D11ShaderResourceView* nullSrv = nullptr;
    m_RenderDeviceContext->PSSetShaderResources(0, 1, &nullSrv);
}

// This function must NOT use any DXGI or ID3D11DeviceContext methods
// since it can be called on an arbitrary thread!
void D3D11VARenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    // §REVIEW-1119：type 直接當三個浮層陣列的索引，越界會碰到別的成員。
    if (type < 0 || type >= Overlay::OverlayMax) {
        return;
    }

    HRESULT hr;

    SDL_Surface* newSurface = Session::get()->getOverlayManager().getUpdatedOverlaySurface(type);
    bool overlayEnabled = Session::get()->getOverlayManager().isOverlayEnabled(type);
    if (newSurface == nullptr && overlayEnabled) {
        // The overlay is enabled and there is no new surface. Leave the old texture alone.
        return;
    }

    SDL_AtomicLock(&m_OverlayLock);
    ComPtr<ID3D11Texture2D> oldTexture = std::move(m_OverlayTextures[type]);
    ComPtr<ID3D11Buffer> oldVertexBuffer = std::move(m_OverlayVertexBuffers[type]);
    ComPtr<ID3D11ShaderResourceView> oldTextureResourceView = std::move(m_OverlayTextureResourceViews[type]);
    SDL_AtomicUnlock(&m_OverlayLock);

    // If the overlay is disabled, we're done
    if (!overlayEnabled) {
        SDL_FreeSurface(newSurface);
        return;
    }

    // Create a texture with our pixel data
    SDL_assert(!SDL_MUSTLOCK(newSurface));
    SDL_assert(newSurface->format->format == SDL_PIXELFORMAT_ARGB8888);

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = newSurface->w;
    texDesc.Height = newSurface->h;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    texDesc.CPUAccessFlags = 0;
    texDesc.MiscFlags = 0;

    D3D11_SUBRESOURCE_DATA texData = {};
    texData.pSysMem = newSurface->pixels;
    texData.SysMemPitch = newSurface->pitch;

    ComPtr<ID3D11Texture2D> newTexture;
    hr = m_RenderDevice->CreateTexture2D(&texDesc, &texData, &newTexture);
    if (FAILED(hr)) {
        SDL_FreeSurface(newSurface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateTexture2D() failed: %x",
                     hr);
        return;
    }

    ComPtr<ID3D11ShaderResourceView> newTextureResourceView;
    hr = m_RenderDevice->CreateShaderResourceView((ID3D11Resource*)newTexture.Get(), nullptr, &newTextureResourceView);
    if (FAILED(hr)) {
        SDL_FreeSurface(newSurface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateShaderResourceView() failed: %x",
                     hr);
        return;
    }

    // §REVIEW-1119：顯示尺寸在繪製鎖裡改。採樣和寫回頂點緩衝要同一段持鎖，
    // 否則視窗調整會在中間換尺寸，舊幾何會蓋掉新的。順序與 notifyWindowChanged 相同：先繪製鎖、再浮層鎖。
    // CreateTexture 留在鎖外，避免浮層更新卡住整幀。
    SDL_LockMutex(m_RenderLock);
    ComPtr<ID3D11Buffer> newVertexBuffer;
    if (!createOverlayVertexBuffer(type, newSurface->w, newSurface->h, newVertexBuffer)) {
        SDL_UnlockMutex(m_RenderLock);
        SDL_FreeSurface(newSurface);
        return;
    }

    // The surface is no longer required
    SDL_FreeSurface(newSurface);
    newSurface = nullptr;

    SDL_AtomicLock(&m_OverlayLock);
    m_OverlayVertexBuffers[type] = std::move(newVertexBuffer);
    m_OverlayTextures[type] = std::move(newTexture);
    m_OverlayTextureResourceViews[type] = std::move(newTextureResourceView);
    SDL_AtomicUnlock(&m_OverlayLock);
    SDL_UnlockMutex(m_RenderLock);
}

bool D3D11VARenderer::createOverlayVertexBuffer(Overlay::OverlayType type, int width, int height, ComPtr<ID3D11Buffer>& newVertexBuffer)
{
    SDL_FRect renderRect = {};

    // §REVIEW-1119：顯示尺寸只在繪製鎖裡寫。兩個呼叫端進來時都已經持有那把鎖，這裡再鎖會多一次重入。
    // 尺寸不是正數時 NDC 會除以 0。
    const int displayWidth = m_DisplayWidth;
    const int displayHeight = m_DisplayHeight;
    if (displayWidth <= 0 || displayHeight <= 0) {
        return false;
    }

    if (type == Overlay::OverlayStatusUpdate) {
        // Bottom Left
        renderRect.x = 0;
        renderRect.y = 0;
    }
    else if (type == Overlay::OverlayDebug) {
        // Top left
        renderRect.x = 0;
        renderRect.y = displayHeight - height;
    }

    renderRect.w = width;
    renderRect.h = height;

    // Convert screen space to normalized device coordinates
    StreamUtils::screenSpaceToNormalizedDeviceCoords(&renderRect, displayWidth, displayHeight);

    VERTEX verts[] =
    {
        {renderRect.x, renderRect.y, 0, 1},
        {renderRect.x, renderRect.y+renderRect.h, 0, 0},
        {renderRect.x+renderRect.w, renderRect.y, 1, 1},
        {renderRect.x+renderRect.w, renderRect.y+renderRect.h, 1, 0},
    };

    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = sizeof(verts);
    vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = 0;
    vbDesc.MiscFlags = 0;
    vbDesc.StructureByteStride = sizeof(VERTEX);

    D3D11_SUBRESOURCE_DATA vbData = {};
    vbData.pSysMem = verts;

    HRESULT hr = m_RenderDevice->CreateBuffer(&vbDesc, &vbData, &newVertexBuffer);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateBuffer() failed: %x",
                     hr);
        return false;
    }

    return true;
}

bool D3D11VARenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO stateInfo)
{
    if (stateInfo->stateChangeFlags & WINDOW_STATE_CHANGE_DISPLAY) {
        int adapterIndex = -1;
        resolveAdapterForWindow(stateInfo->window ? stateInfo->window : m_DecoderParams.window,
                                stateInfo->displayIndex, &adapterIndex);

        // If an adapter was added or removed, we can't trust that our
        // old indexes are still valid for comparison.
        if (!m_Factory->IsCurrent()) {
            return false;
        }

        // If the window moved to a different GPU, recreate the renderer
        // to see if we can use that new GPU for decoding.
        // 這次與上次都是 -1（查不到）且 factory 仍有效時視為沒變，避免反覆重建。
        if (adapterIndex != m_AdapterIndex) {
            return false;
        }

        m_FrucPaceDirty = true;  // §REVIEW-1224 P6-1／P6-2：同一張顯示卡的另一台螢幕

        // We've handled this state change
        stateInfo->stateChangeFlags &= ~WINDOW_STATE_CHANGE_DISPLAY;
    }

    if (stateInfo->stateChangeFlags & WINDOW_STATE_CHANGE_SIZE) {
        // §REVIEW-1118：0×0（最小化殘留的尺寸）不能拿去 ResizeBuffers，寫進顯示尺寸後繪製會 0 去除出 NaN
        if (stateInfo->width <= 0 || stateInfo->height <= 0) {
            stateInfo->stateChangeFlags &= ~WINDOW_STATE_CHANGE_SIZE;
            return stateInfo->stateChangeFlags == 0;
        }

        // Resize our swapchain and reconstruct size-dependent resources

        // §REVIEW-1118：GetDesc1 失敗時結構沒被填，Flags 是堆疊上的殘值，不能拿去 ResizeBuffers
        DXGI_SWAP_CHAIN_DESC1 swapchainDesc = {};
        if (FAILED(m_SwapChain->GetDesc1(&swapchainDesc))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "IDXGISwapChain::GetDesc1() failed");
            return false;
        }

        // Lock the context to avoid concurrent rendering
        SDL_LockMutex(m_RenderLock);  // §REVIEW-1111：見 renderFrame
        lockContext(this);

        // §REVIEW-1118：ResizeBuffers 或 RTV 重建失敗時尺寸要回到舊值，避免繪製用到半套的新尺寸
        const int oldDisplayWidth = m_DisplayWidth;
        const int oldDisplayHeight = m_DisplayHeight;
        m_DisplayWidth = stateInfo->width;
        m_DisplayHeight = stateInfo->height;

        // Release the video vertex buffer so we will upload a new one after resize
        m_VideoVertexBuffer.Reset();

        // §REVIEW-1119：immediate context 還綁著舊 RTV 時，ResizeBuffers 會失敗。先解綁再放掉。
        ID3D11RenderTargetView* unboundRtv = nullptr;
        m_RenderDeviceContext->OMSetRenderTargets(1, &unboundRtv, nullptr);
        // We must release all references to the back buffer
        m_RenderTargetView.Reset();
        m_RenderDeviceContext->Flush();

        HRESULT hr = m_SwapChain->ResizeBuffers(0, stateInfo->width, stateInfo->height, DXGI_FORMAT_UNKNOWN, swapchainDesc.Flags);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "IDXGISwapChain::ResizeBuffers() failed: %x",
                         hr);
            m_DisplayWidth = oldDisplayWidth;
            m_DisplayHeight = oldDisplayHeight;
            // §REVIEW-1119：失敗時 swapchain 維持舊尺寸，但 RTV 已經放掉。補建，避免解鎖後清畫面收到空指標。
            setupSwapchainDependentResources();
            unlockContext(this); SDL_UnlockMutex(m_RenderLock);
            return false;
        }

        // Reset swapchain-dependent resources (RTV, viewport, etc)
        if (!setupSwapchainDependentResources()) {
            m_DisplayWidth = oldDisplayWidth;
            m_DisplayHeight = oldDisplayHeight;
            // §REVIEW-1119：swapchain 可能已是新尺寸。再試一次只為了不要留空 RTV；還是失敗就靠 renderFrame 的空檢查。
            setupSwapchainDependentResources();
            unlockContext(this); SDL_UnlockMutex(m_RenderLock);
            return false;
        }

        // §REVIEW-1118：尺寸真的改成之後才換浮層頂點緩衝。直接把成員的位址傳進去時，ComPtr 會先放掉舊緩衝
        SDL_AtomicLock(&m_OverlayLock);
        for (size_t i = 0; i < m_OverlayVertexBuffers.size(); i++) {
            if (!m_OverlayTextures[i]) {
                continue;
            }

            D3D11_TEXTURE2D_DESC textureDesc;
            m_OverlayTextures[i]->GetDesc(&textureDesc);
            ComPtr<ID3D11Buffer> newVertexBuffer;
            if (!createOverlayVertexBuffer((Overlay::OverlayType)i, textureDesc.Width, textureDesc.Height, newVertexBuffer)) {
                continue;
            }
            m_OverlayVertexBuffers[i] = std::move(newVertexBuffer);
        }
        SDL_AtomicUnlock(&m_OverlayLock);
        m_FrucPaceDirty = true;  // §REVIEW-1224 P6-1／P6-2

        unlockContext(this); SDL_UnlockMutex(m_RenderLock);

        // We've handled this state change
        stateInfo->stateChangeFlags &= ~WINDOW_STATE_CHANGE_SIZE;
    }

    // Check if we've handled all state changes
    return stateInfo->stateChangeFlags == 0;
}

// §DEC-HEVC-GATE：列出 decode device 上驅動提供的全部解碼 profile。任何一個取不到就回 false（清單不可信，呼叫端照舊放行）
static bool enumerateD3D11DecoderProfiles(ID3D11VideoDevice* videoDevice, std::vector<GUID>& out)
{
    out.clear();
    const UINT count = videoDevice->GetVideoDecoderProfileCount();
    out.reserve(count);
    for (UINT i = 0; i < count; i++) {
        GUID profile;
        if (FAILED(videoDevice->GetVideoDecoderProfile(i, &profile))) {
            out.clear();
            return false;
        }
        out.push_back(profile);
    }
    return true;
}

// §DEC-CAPS：每張顯示卡（依 LUID）每個行程只印一次：硬體 ID、驅動版本、驅動列出的全部解碼 profile。
// 不印裝置描述以外的任何識別資訊（SubSysId 看得出 OEM，不會識別個人）。
static void logD3D11DecoderCapsOnce(IDXGIAdapter* adapter, const DXGI_ADAPTER_DESC& desc,
                                    ID3D11VideoDevice* videoDevice)
{
    static std::mutex s_Lock;
    static std::vector<LUID> s_Logged;
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        for (const LUID& luid : s_Logged) {
            if (luid.LowPart == desc.AdapterLuid.LowPart && luid.HighPart == desc.AdapterLuid.HighPart) {
                return;
            }
        }
        s_Logged.push_back(desc.AdapterLuid);
    }

    std::string driver = "unknown";
    LARGE_INTEGER umd = {};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)) && umd.QuadPart != 0) {
        driver = DxDecoderProfiles::driverVersionString(umd.QuadPart);
    }

    std::vector<GUID> profiles;
    const bool listOk = enumerateD3D11DecoderProfiles(videoDevice, profiles);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DEC-CAPS] D3D11 adapter %S VendorId=0x%04x DeviceId=0x%04x SubSysId=0x%08x Revision=0x%02x "
                "driver=%s decoderProfiles=%s%u hevc=%d",
                desc.Description, desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision,
                driver.c_str(), listOk ? "" : "(list failed) ", (unsigned)profiles.size(),
                DxDecoderProfiles::listHasHevc(profiles.data(), profiles.size()) ? 1 : 0);
    DxDecoderProfiles::forEachNameLine(profiles.data(), profiles.size(), 10, [](const std::string& line) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DEC-CAPS] D3D11 profiles: %s", line.c_str());
    });
}

// §DEC-HEVC-GATE：HEVC 的 CheckVideoDecoderFormat 失敗時，用驅動的 profile 清單確認 HEVC 是不是根本沒有。
// 回 true＝擋下（清單列得出來、裡面沒有任何 HEVC profile，而且錯誤碼是 E_INVALIDARG）。
static bool hevcProfileAbsent(ID3D11VideoDevice* videoDevice, HRESULT hrCheck, const char* what)
{
    if (hrCheck != E_INVALIDARG) {
        return false;
    }
    std::vector<GUID> profiles;
    const bool listOk = enumerateD3D11DecoderProfiles(videoDevice, profiles);
    const bool hasHevc = DxDecoderProfiles::listHasHevc(profiles.data(), profiles.size());
    if (DxDecoderProfiles::shouldRejectHevcD3D11(hrCheck, listOk, hasHevc)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DEC-CAPS] %s: driver lists %u decoder profiles and none is HEVC "
                    "(CheckVideoDecoderFormat hr=0x%x) - HEVC hardware decoding is not available on this GPU, skipping it",
                    what, (unsigned)profiles.size(), (unsigned)hrCheck);
        return true;
    }
    return false;
}

bool D3D11VARenderer::checkDecoderSupport(IDXGIAdapter* adapter)
{
    HRESULT hr;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> videoDevice;

    DXGI_ADAPTER_DESC adapterDesc;
    hr = adapter->GetDesc(&adapterDesc);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "IDXGIAdapter::GetDesc() failed: %x",
                     hr);
        return false;
    }

    // Derive a ID3D11VideoDevice from the decode device (not the render device).
    // On Windows, HEVC decoder profiles are only exposed on devices created with
    // D3D11_CREATE_DEVICE_VIDEO_SUPPORT when the HEVC Video Extensions are installed.
    // In separate-device mode, the render device and decode device may have different
    // video decoder capabilities, so we must check the decode device.
    auto& deviceToCheck = m_DecodeDevice ? m_DecodeDevice : m_RenderDevice;
    hr = deviceToCheck.As(&videoDevice);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::QueryInterface(ID3D11VideoDevice) failed: %x",
                     hr);
        return false;
    }

    // Check if the format is supported by this decoder
    // §REVIEW-1118：CheckVideoDecoderFormat 失敗時下面的 log 仍會印 supported，不能是未初始化的殘值
    BOOL supported = FALSE;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] D3D11VA: Checking codec support for videoFormat=0x%x on GPU %S (VendorId=0x%x DeviceId=0x%x) using %s device",
                m_DecoderParams.videoFormat,
                adapterDesc.Description,
                adapterDesc.VendorId,
                adapterDesc.DeviceId,
                (m_DecodeDevice && m_DecodeDevice != m_RenderDevice) ? "DECODE" : "SHARED");

    logD3D11DecoderCapsOnce(adapter, adapterDesc, videoDevice.Get());  // §DEC-CAPS

    switch (m_DecoderParams.videoFormat)
    {
    case VIDEO_FORMAT_H264:
        if (FAILED(videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_H264_VLD_NOFGT, DXGI_FORMAT_NV12, &supported))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-DIAG] GPU doesn't support H.264 decoding (CheckVideoDecoderFormat FAILED)");
            return false;
        }
        else if (!supported) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-DIAG] GPU doesn't support H.264 decoding to NV12 format (supported=FALSE)");
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] H.264 NV12 decode: SUPPORTED");
        break;

    case VIDEO_FORMAT_H264_HIGH8_444:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] H.264 HIGH8 444: Unsupported by DXVA");
        // Unsupported by DXVA
        return false;

    case VIDEO_FORMAT_H265: {
        HRESULT hrCheck = videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_HEVC_VLD_MAIN, DXGI_FORMAT_NV12, &supported);
        if (hevcProfileAbsent(videoDevice.Get(), hrCheck, "HEVC Main")) {
            return false;  // §DEC-HEVC-GATE：驅動清單裡根本沒有 HEVC，FFmpeg 也找不到 decoder GUID，不必白跑測試幀
        }
        if (FAILED(hrCheck) || !supported) {
            // On some systems, HEVC decoder profiles are hidden by Windows HEVC licensing
            // even though the GPU hardware fully supports HEVC. Rather than rejecting
            // immediately, log a warning and let the test frame decode determine actual support.
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] HEVC Main: CheckVideoDecoderFormat returned hr=0x%x supported=%d — "
                        "proceeding anyway (will be validated by test frame decode)",
                        hrCheck, (int)supported);
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-DIAG] HEVC Main NV12 decode: SUPPORTED");
        }
        break;
    }

    case VIDEO_FORMAT_H265_MAIN10: {
        HRESULT hrCheck = videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10, DXGI_FORMAT_P010, &supported);
        if (hevcProfileAbsent(videoDevice.Get(), hrCheck, "HEVC Main10")) {
            return false;  // §DEC-HEVC-GATE
        }
        if (FAILED(hrCheck) || !supported) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] HEVC Main10: CheckVideoDecoderFormat returned hr=0x%x supported=%d — "
                        "proceeding anyway (will be validated by test frame decode)",
                        hrCheck, (int)supported);
        }
        break;
    }

    case VIDEO_FORMAT_H265_REXT8_444: {
        HRESULT hrCheck = videoDevice->CheckVideoDecoderFormat(&k_D3D11_DECODER_PROFILE_HEVC_VLD_MAIN_444, DXGI_FORMAT_AYUV, &supported);
        if (hevcProfileAbsent(videoDevice.Get(), hrCheck, "HEVC RExt 444 8-bit")) {
            return false;  // §DEC-HEVC-GATE
        }
        if (FAILED(hrCheck) || !supported) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] HEVC RExt 444 8-bit: CheckVideoDecoderFormat returned hr=0x%x supported=%d — "
                        "proceeding anyway (will be validated by test frame decode)",
                        hrCheck, (int)supported);
        }
        break;
    }

    case VIDEO_FORMAT_H265_REXT10_444: {
        HRESULT hrCheck = videoDevice->CheckVideoDecoderFormat(&k_D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10_444, DXGI_FORMAT_Y410, &supported);
        if (hevcProfileAbsent(videoDevice.Get(), hrCheck, "HEVC RExt 444 10-bit")) {
            return false;  // §DEC-HEVC-GATE
        }
        if (FAILED(hrCheck) || !supported) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] HEVC RExt 444 10-bit: CheckVideoDecoderFormat returned hr=0x%x supported=%d — "
                        "proceeding anyway (will be validated by test frame decode)",
                        hrCheck, (int)supported);
        }
        break;
    }

    case VIDEO_FORMAT_AV1_MAIN8:
        if (FAILED(videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0, DXGI_FORMAT_NV12, &supported))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 decoding");
            return false;
        }
        else if (!supported) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 decoding to NV12 format");
            return false;
        }
        break;

    case VIDEO_FORMAT_AV1_MAIN10:
        if (FAILED(videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0, DXGI_FORMAT_P010, &supported))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 Main 10-bit decoding");
            return false;
        }
        else if (!supported) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 Main 10-bit decoding to P010 format");
            return false;
        }
        break;

    case VIDEO_FORMAT_AV1_HIGH8_444:
        if (FAILED(videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_AV1_VLD_PROFILE1, DXGI_FORMAT_AYUV, &supported))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 High 444 8-bit decoding");
            return false;
        }
        else if (!supported) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 High 444 8-bit decoding to AYUV format");
            return false;
        }
        break;

    case VIDEO_FORMAT_AV1_HIGH10_444:
        if (FAILED(videoDevice->CheckVideoDecoderFormat(&D3D11_DECODER_PROFILE_AV1_VLD_PROFILE1, DXGI_FORMAT_Y410, &supported))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 High 444 10-bit decoding");
            return false;
        }
        else if (!supported) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "GPU doesn't support AV1 High 444 10-bit decoding to Y410 format");
            return false;
        }
        break;

    default:
        SDL_assert(false);
        return false;
    }

    if (DXUtil::isFormatHybridDecodedByHardware(m_DecoderParams.videoFormat, adapterDesc.VendorId, adapterDesc.DeviceId)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] GPU decoding for format 0x%x is BLOCKED by hybrid decode blacklist (VendorId=0x%x DeviceId=0x%x)",
                    m_DecoderParams.videoFormat, adapterDesc.VendorId, adapterDesc.DeviceId);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] D3D11VA checkDecoderSupport: ALL CHECKS PASSED for format 0x%x",
                m_DecoderParams.videoFormat);
    return true;
}

int D3D11VARenderer::getRendererAttributes()
{
    int attributes = 0;

    // This renderer supports HDR
    attributes |= RENDERER_ATTRIBUTE_HDR_SUPPORT;

    // This renderer requires frame pacing to synchronize with VBlank when we're in full-screen.
    // In windowed mode, we will render as fast we can and DWM will grab whatever is latest at the
    // time unless the user opts for pacing. We will use pacing in full-screen mode and normal DWM
    // sequencing in full-screen desktop mode to behave similarly to the DXVA2 renderer.
    if ((SDL_GetWindowFlags(m_DecoderParams.window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
        attributes |= RENDERER_ATTRIBUTE_FORCE_PACING;
    }

    return attributes;
}

int D3D11VARenderer::getDecoderCapabilities()
{
    return CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC |
           CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
}

IFFmpegRenderer::InitFailureReason D3D11VARenderer::getInitFailureReason()
{
    // In the specific case where we found at least one D3D11 hardware device but none of the
    // enumerated devices have support for the specified codec, tell the FFmpeg decoder not to
    // bother trying other hwaccels. We don't want to try loading D3D9 if the device doesn't
    // even have hardware support for the codec.
    //
    // NB: We use feature level 11.0 support as a gate here because we want to avoid returning
    // this failure reason in cases where we might have an extremely old GPU with support for
    // DXVA2 on D3D9 but not D3D11VA on D3D11. I'm unsure if any such drivers/hardware exists,
    // but better be safe than sorry.
    //
    // NB2: We're also assuming that no GPU exists which lacks any D3D11 driver but has drivers
    // for non-DX APIs like Vulkan. I believe this is a Windows Logo requirement so it should be
    // safe to assume.
    //
    // NB3: Sigh, there *are* GPUs drivers with greater codec support available via Vulkan than
    // D3D11VA even when both D3D11 and Vulkan APIs are supported. This is the case for HEVC RExt
    // profiles that were not supported by Microsoft until the Windows 11 24H2 SDK. Don't report
    // that hardware support is missing for YUV444 profiles since the Vulkan driver may support it.
    if (m_DevicesWithFL11Support != 0 && m_DevicesWithCodecSupport == 0 && !(m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_YUV444)) {
        return InitFailureReason::NoHardwareSupport;
    }
    else {
        return InitFailureReason::Unknown;
    }
}

// VipleStream: FRUC init with NvOFFRUC → GenericFRUC fallback chain
bool D3D11VARenderer::initFRUC()
{
    // Helper: create blit vertex buffer (shared by both backends)
    // §REVIEW-1119：CreateBuffer 失敗仍回傳 true 的話，後面每幀 blit 會綁到空的頂點緩衝。
    auto createBlitVB = [this]() -> bool {
        VERTEX blitVerts[] = {
            {-1.f, -1.f, 0.f, 1.f},
            {-1.f,  1.f, 0.f, 0.f},
            { 1.f, -1.f, 1.f, 1.f},
            { 1.f,  1.f, 1.f, 0.f},
        };
        D3D11_BUFFER_DESC vbDesc = {};
        vbDesc.ByteWidth = sizeof(blitVerts);
        vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
        vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbDesc.StructureByteStride = sizeof(VERTEX);
        D3D11_SUBRESOURCE_DATA vbData = {};
        vbData.pSysMem = blitVerts;
        HRESULT hr = m_RenderDevice->CreateBuffer(&vbDesc, &vbData, &m_FRUCBlitVertexBuffer);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateBuffer() failed for FRUC blit VB: %x",
                         hr);
            return false;
        }
        return true;
    };

    // FRUC does 2x Present per input frame. Increase max frame latency from 1 to 2
    // so the second Present doesn't stall waiting for buffer recycle.
    // §PERF-1113：上面寫「2」但值從第一版（v1.1.65）就是 3，toggleFRUC() 與 v1.2.56 的 4K120 分析
    // 也都以 3 為前提，所以 3 不是筆誤、是這段註解沒跟上。降到 2 可能少排一格（8～17 ms），但要先用
    // PresentMon／[VIPLE-PRESENT-Stats] 量過 4K120 不會回到真實幀率減半，這裡不動值。
    auto boostLatency = [this]() {
        m_SwapChain->SetMaximumFrameLatency(3);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] SwapChain max frame latency raised to 3 for 2x Present");
    };

    auto prefs = StreamingPreferences::get(nullptr);
    const bool preferSrv = (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST ||
                            prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
    bool preferNvidia   = (prefs->frucBackend == StreamingPreferences::FB_NVIDIA_OF);

    // VipleStream: Cap FRUC texture resolution to the video stream resolution,
    // not the display window. This avoids GPU TDR watchdog timeouts on
    // integrated GPUs when Moonlight runs on a 4K monitor but streams 1080p.
    // A user's Intel UHD 630 iGPU with a 4K window was crashing with an
    // unhandled exception at FRUC Present time; dispatch of the motionest/
    // warp compute shaders at 3840x2160 exceeded the 2s GPU watchdog.
    //
    // The final upscale from FRUC output (stream resolution) to swap chain
    // (display resolution) is done by blitFRUCTexture using bilinear
    // sampling, so there's no visible artifact from operating at stream res.
    uint32_t fruW = m_DecoderParams.width  ? m_DecoderParams.width  : m_DisplayWidth;
    uint32_t fruH = m_DecoderParams.height ? m_DecoderParams.height : m_DisplayHeight;
    if (fruW > (uint32_t)m_DisplayWidth)  fruW = (uint32_t)m_DisplayWidth;
    if (fruH > (uint32_t)m_DisplayHeight) fruH = (uint32_t)m_DisplayHeight;

    // Additional safety cap for iGPUs: never exceed 1920x1080 for FRUC compute.
    // Known to TDR-crash at 4K on Intel UHD 630 and similar integrated GPUs.
    DXGI_ADAPTER_DESC adapterDesc = {};
    bool isIntegratedGPU = false;
    if (m_RenderDevice) {
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(m_RenderDevice.As(&dxgiDev))) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
                adapter->GetDesc(&adapterDesc);
                // Intel = 0x8086, Microsoft Basic Render = 0x1414, older AMD APU also
                isIntegratedGPU = (adapterDesc.VendorId == 0x8086) ||
                                  (adapterDesc.VendorId == 0x1414);
            }
        }
    }
    if (isIntegratedGPU && (fruW > 1920 || fruH > 1080)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] Integrated GPU detected (vendor 0x%04x) - capping FRUC at 1080p",
                    adapterDesc.VendorId);
        fruW = 1920;
        fruH = 1080;
    }

    // §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀。server 接受了（/launch 回 <VipleStreamFlatFrucSrv>1）才用；
    // 不接受（舊 server、非 Windows server、設定關掉）就照原本的順序退回 Generic。不依賴 NVIDIA：任何 D3D11 GPU 都能跑。
    if (preferSrv) {
        if (FlatMv::expected()) {
            if (FlatMv::codec() < 0) {
                FlatMv::markFallbackToGeneric(FlatMv::UnavailableReason::CodecUnsupported);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] active stream codec is not supported for server-assisted motion vectors - falling back to Generic");
            }
            else {
                const auto mode = prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL ? SrvAssistFRUC::Mode::Extrap
                                                                                                  : SrvAssistFRUC::Mode::Interp;
                auto* srv = new SrvAssistFRUC(mode);
                // §REVIEW-1224 P6-7：跟 swapchain 用同一個條件（10-bit 串流時 swapchain 是 R10G10B10A2）。
                // GenericFRUC 仍是 8-bit：一般補幀之後要退場，不另外改
                srv->setTenBit((m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_10BIT) != 0);
                if (srv->initialize(m_RenderDevice.Get(), fruW, fruH)) {
                    if (!createBlitVB()) {
                        delete srv;
                        return false;
                    }
                    m_GenericFRUC = srv;
                    m_SrvFruc = srv;
                    m_SrvHaveLast = false;
                    m_SrvFramesSeen = 0;
                    m_SrvInitTimeMs = SDL_GetTicks64();
                    m_SrvGotAnyVector = false;
                    // §FRUC-SRV-3X：倍率與 Vulkan 版一致，用設定＋activeRatioForUiFps 決定 3x／2x
                    const int desiredRatio = srvDesiredRatio();
                    m_SrvTripleRequested = (desiredRatio == 3);
                    // 這一場已經因為 GPU 太慢降過級：從兩倍接著跑，之後照原本的條件升回
                    m_SrvTripleDowngraded = m_SrvTripleRequested && FlatMv::gpuLimited();
                    const int srvRatio = m_SrvTripleDowngraded ? 2 : desiredRatio;
                    resetSrvTripleState();
                    if (m_SrvTripleDowngraded) {
                        m_SrvLastDowngradeMs = SDL_GetTicks64();
                    }
                    m_EffectiveFrucRatio.store(srvRatio);
                    FlatMv::setEffectiveRatio(srvRatio);
                    srv->setEffectiveTriple(srvRatio == 3);
                    // 恢復主機協力、或補幀中途重建而主機還停在 1/2 時，改回 1/3（主機已經是 1/3 就不送）
                    if (m_SrvTripleRequested) {
                        requestSrvFpsForRatio(srvRatio == 3, "server-assisted active");
                    }
                    SDL_AtomicLock(&m_FrucPubLock);
                    m_GenericFRUCPub.store(srv);
                    SDL_AtomicUnlock(&m_FrucPubLock);
                    boostLatency();
                    m_FrucTextureWidth = (int)fruW;
                    m_FrucTextureHeight = (int)fruH;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FRUC-SRV] using server-assisted interpolation (%s, ratio=%dx) %ux%u on adapter vendor 0x%04x",
                                mode == SrvAssistFRUC::Mode::Extrap ? "extrapolate, no added latency" : "interpolate",
                                srvRatio, fruW, fruH, adapterDesc.VendorId);
                    return true;
                }
                delete srv;
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] client backend init failed - falling back to Generic");
            }
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] server-assisted interpolation unavailable (reason=%s) - falling back to Generic",
                        FlatMv::unavailableReasonCode(FlatMv::unavailableReason()));
        }
    }

    // 匿名 log（12-21）：AMD 顯示卡的使用者存著 NVIDIA Optical Flow 的偏好，每場都載入 DLL、註冊資源失敗、
    // 印一行 Error 才退回。不是 NVIDIA 的卡直接跳過（VendorId 讀不到時是 0，照舊去試）。
    if (preferNvidia && adapterDesc.VendorId != 0 && adapterDesc.VendorId != 0x10de) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] NVIDIA Optical Flow skipped: adapter vendor 0x%04x is not NVIDIA - using Generic",
                    adapterDesc.VendorId);
        preferNvidia = false;
    }

    if (preferNvidia) {
        // User explicitly requested NVIDIA Optical Flow — try it first
        // §REVIEW-1119：解碼執行緒的統計浮層不拿繪製鎖就讀 m_FRUC。初始化或頂點緩衝失敗時若成員已指向這顆物件，delete 會釋放後使用。成功後才發布。
        auto* nv = new NvOFRUCWrapper();
        if (nv->initialize(m_RenderDevice.Get(), fruW, fruH)) {
            if (!createBlitVB()) {
                delete nv;
                return false;
            }
            m_FRUC = nv;
            m_FRUCPub.store(nv);
            boostLatency();
            m_FrucTextureWidth  = (int)fruW;
            m_FrucTextureHeight = (int)fruH;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] NVIDIA Optical Flow ready: %ux%u (display %dx%d)",
                        fruW, fruH, m_DisplayWidth, m_DisplayHeight);
            return true;
        }
        delete nv;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] NVIDIA Optical Flow unavailable, falling back to Generic");
    }

    // §NO-DML（2026-12-14）：DirectML（ONNX RIFE）後端已移除：模型下載點不存在、使用者 12-12 決定整個拿掉。
    // §NO-RIFE（2026-12-21）：NCNN-Vulkan RIFE 後端已移除：使用者 12-21 決定退場。
    // 舊設定的 DirectML（2）與 NCNN（3）由 StreamingPreferences::migrateFrucBackend() 轉成其他方式。

    // Default: GenericFRUC (D3D11 compute shader — low latency, cross-platform)
    auto* gen = new GenericFRUC();
    gen->setQualityLevel(static_cast<int>(prefs->frucQuality));
    if (gen->initialize(m_RenderDevice.Get(), fruW, fruH)) {
        // §REVIEW-1119：同上，頂點緩衝失敗時不要先發布再 delete。
        if (!createBlitVB()) {
            delete gen;
            return false;
        }
        m_GenericFRUC = gen;
        m_GenericFRUCPub.store(gen);
        boostLatency();
        m_FrucTextureWidth  = (int)fruW;
        m_FrucTextureHeight = (int)fruH;
        // §FRUC-SRV-3X：主機協力沒有成立／初始化失敗而用 D3D11 一般補幀時只補一張，
        // 若這一場原本以 3x 向主機要了 1/3 幀率，請主機改送 1/2 幀率。
        m_SrvTripleRequested = false;
        m_SrvTripleDowngraded = false;
        resetSrvTripleState();
        m_EffectiveFrucRatio.store(2);
        FlatMv::setEffectiveRatio(2);
        requestSrvFpsForRatio(false, "Generic fallback needs one interp per frame");
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] Generic compute shader ready: %ux%u (display %dx%d)",
                    fruW, fruH, m_DisplayWidth, m_DisplayHeight);
        return true;
    }
    delete gen;

    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] No FRUC backend available");
    return false;
}

// §FLAT-FRUC-SRV-AV1（2026-12-01）：協商後沒有收到向量時，熱切換回 GenericFRUC
bool D3D11VARenderer::fallbackSrvToGeneric()
{
    SrvAssistFRUC* oldSrv = m_SrvFruc;
    if (!oldSrv) {
        return false;
    }
    auto* prefs = StreamingPreferences::get(nullptr);
    auto* gen = new GenericFRUC();
    gen->setQualityLevel(static_cast<int>(prefs->frucQuality));
    if (!gen->initialize(m_RenderDevice.Get(), (uint32_t)m_FrucTextureWidth, (uint32_t)m_FrucTextureHeight)) {
        delete gen;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] GenericFRUC init failed during fallback; keeping SrvAssistFRUC");
        m_SrvGotAnyVector = true;
        return false;
    }
    SDL_AtomicLock(&m_FrucPubLock);
    m_GenericFRUCPub.store(gen);
    SDL_AtomicUnlock(&m_FrucPubLock);
    m_GenericFRUC = gen;
    m_SrvFruc = nullptr;
    delete oldSrv;
    // §FRUC-SRV-3X：一般補幀只補一張，若原本主機送 1/3 幀率，改成請主機送 1/2
    m_SrvTripleRequested = false;
    m_SrvTripleDowngraded = false;
    resetSrvTripleState();
    m_EffectiveFrucRatio.store(2);
    FlatMv::setEffectiveRatio(2);
    requestSrvFpsForRatio(false, "Generic fallback needs one interp per frame");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] switched to GenericFRUC (%dx%d)",
                m_FrucTextureWidth, m_FrucTextureHeight);
    return true;
}

// §FLAT-FRUC-SRV-AUTO：再試——把目前的 Generic 後端收掉，重新走一次帶 server 協力的初始化。
// 串流不用中斷：只有 FRUC 後端在這一個繪製執行緒內換掉，下一個 Present 就生效。
bool D3D11VARenderer::retrySrvAssist()
{
    if (m_SrvFruc || m_FRUC || !FlatMv::expected()) {
        return false;
    }
    if (FlatMv::hostAutoDisabled() || FlatMv::codec() < 0) {
        return false;
    }
    auto* oldGen = m_GenericFRUC;
    {
        SDL_AtomicLock(&m_FrucPubLock);
        m_GenericFRUCPub.store(nullptr);
        SDL_AtomicUnlock(&m_FrucPubLock);
    }
    m_GenericFRUC = nullptr;
    delete oldGen;
    m_FRUCInitFailed = false;
    if (!initFRUC() || !m_SrvFruc) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] retry of server-assisted interpolation failed; keeping Generic");
        return false;
    }
    m_SrvHaveLast = false;
    m_SrvFramesSeen = 0;
    m_SrvInitTimeMs = SDL_GetTicks64();
    m_SrvGotAnyVector = false;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] re-enabled server-assisted interpolation (%dx%d, ratio=%dx) after auto-disable",
                m_FrucTextureWidth, m_FrucTextureHeight, (m_SrvTripleRequested && !m_SrvTripleDowngraded) ? 3 : 2);
    return true;
}

// §FRUC-SRV-3X：這一場主機協力在三倍設定下原本應向主機要哪個倍率（3 或 2）。
int D3D11VARenderer::srvDesiredRatio() const
{
    auto* prefs = StreamingPreferences::get(nullptr);
    if (!prefs || !prefs->enableFrameInterpolation) {
        return 2;
    }
    const bool prefSrv = (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST ||
                          prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
    if (!prefSrv) {
        return 2;  // D3D11 一般補幀不支援三倍
    }
    Session* sess = Session::get();
    const int uiFps = (sess && sess->getOriginalFps() > 0) ? sess->getOriginalFps() : prefs->fps;
    const bool triplePref = qEnvironmentVariableIntValue("VIPLE_VKFRUC_TRIPLE") != 0 ||
                            prefs->vkfrucEnableTriple;
    return FrucSrvTriple::activeRatioForUiFps(uiFps, triplePref);
}

// §FRUC-3X-HOSTFPS：倍率換了就請主機改幀率（三倍＝1/3、兩倍＝1/2），輸出才維持在目標幀率。
// 不是三倍起算的場次、或主機已經是那個幀率時不送。
void D3D11VARenderer::requestSrvFpsForRatio(bool tripleActive, const char* why)
{
    const int target = FlatMv::changeHostRatio(tripleActive ? 3 : 2);
    if (target <= 0) {
        return;
    }
    LiRequestFpsChange(target);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] request host fps %d (ratio=%dx, %s)",
                target, tripleActive ? 3 : 2, why);
}

void D3D11VARenderer::resetSrvTripleState()
{
    m_SrvWarpMsRingIdx = 0;
    m_SrvWarpMsRingFilled = 0;
    m_SrvAboveThreshold = 0;
    m_SrvBelowThreshold = 0;
    m_SrvFramesBelowIdle = 0;
    m_SrvLastDowngradeMs = 0;
    memset(m_SrvWarpMsRing, 0, sizeof(m_SrvWarpMsRing));
}

// §FRUC-SRV-3X：用兩次 srv_warp 的 GPU 時間（SrvAssistFRUC 的 timestamp query 包住兩次 dispatch）做遲滯降級／升級。
void D3D11VARenderer::updateSrvTripleDowngrade()
{
    if (!m_SrvFruc || !m_SrvTripleRequested) {
        return;
    }
    const double warpMs = m_SrvFruc->getLastWarpTimeMs();
    if (!(warpMs > 0.0)) {
        return;
    }
    m_SrvWarpMsRing[m_SrvWarpMsRingIdx] = warpMs;
    m_SrvWarpMsRingIdx = (m_SrvWarpMsRingIdx + 1) % kSrvWarpRingSize;
    if (m_SrvWarpMsRingFilled < kSrvWarpRingSize) {
        m_SrvWarpMsRingFilled++;
    }
    if (m_SrvWarpMsRingFilled < kSrvWarpRingSize) {
        return;
    }
    double sumWarp = 0.0;
    for (int i = 0; i < kSrvWarpRingSize; ++i) {
        sumWarp += m_SrvWarpMsRing[i];
    }
    const double meanWarpMs = sumWarp / kSrvWarpRingSize;
    const bool currentlyDowngraded = m_SrvTripleDowngraded;
    const uint64_t now = SDL_GetTicks64();
    const uint64_t sinceDowngradeMs = m_SrvLastDowngradeMs > 0 && now >= m_SrvLastDowngradeMs
        ? now - m_SrvLastDowngradeMs : UINT64_MAX;
    if (meanWarpMs < 1.0) {
        if (m_SrvFramesBelowIdle < 600) m_SrvFramesBelowIdle++;
    }
    else {
        m_SrvFramesBelowIdle = 0;
    }
    const bool inCooldown = sinceDowngradeMs < 30000 && m_SrvFramesBelowIdle < 600;
    constexpr int kUpgradeFrames = 300;
    const FrucSrvTriple::DowngradeAction act = FrucSrvTriple::evaluateDowngrade(
        meanWarpMs, m_StreamFps, currentlyDowngraded, inCooldown,
        kUpgradeFrames, m_SrvAboveThreshold, m_SrvBelowThreshold);
    if (act == FrucSrvTriple::DowngradeAction::DowngradeToDual) {
        m_SrvTripleDowngraded = true;
        resetSrvTripleState();
        m_SrvLastDowngradeMs = now;
        m_EffectiveFrucRatio.store(2);
        FlatMv::setEffectiveRatio(2);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] TRIPLE -> DUAL (ratio=2x, srv_warp mean=%.2fms > %.2fms threshold, %d frames)",
                    meanWarpMs, FrucSrvTriple::downgradeThresholdMs(m_StreamFps),
                    FrucSrvTriple::kSrvDowngradeFrames);
        FlatMv::setGpuLimited(true);
        requestSrvFpsForRatio(false, "GPU fits one interp per frame");
    }
    else if (act == FrucSrvTriple::DowngradeAction::UpgradeToTriple && FlatMv::mayReturnToTriple()) {
        m_SrvTripleDowngraded = false;
        resetSrvTripleState();
        m_EffectiveFrucRatio.store(3);
        FlatMv::setEffectiveRatio(3);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] DUAL -> TRIPLE (ratio=3x, srv_warp mean=%.2fms < %.2fms threshold, %d frames)",
                    meanWarpMs, FrucSrvTriple::upgradeThresholdMs(m_StreamFps), kUpgradeFrames);
        FlatMv::setGpuLimited(false);
        requestSrvFpsForRatio(true, "GPU fits two interps per frame again");
    }
}

// VipleStream: FRUC stats for overlay
bool D3D11VARenderer::isFRUCActive() const
{
    // §REVIEW-1103：使用者暫停補幀時不算啟用（原本狀態顯示仍說補幀中）
    // §REVIEW-1119：解碼執行緒也會呼叫，讀原子副本（加自旋鎖避免熱切換 delete 時 UAF）
    SDL_AtomicLock(&m_FrucPubLock);
    auto* nv = m_FRUCPub.load();
    auto* gen = m_GenericFRUCPub.load();
    const bool active = !m_FRUCPaused.load() &&
                        ((nv && nv->isInitialized()) ||
                         (gen && gen->isInitialized()));
    SDL_AtomicUnlock(&m_FrucPubLock);
    return active;
}

bool D3D11VARenderer::lastFrameHadFRUCInterp() const
{
    return m_FRUCLastFrameInterpolated;
}

int D3D11VARenderer::lastFrameInterpolatedCount() const
{
    if (!m_FRUCLastFrameInterpolated) {
        return 0;
    }
    return m_FRUCLastFrameInterpCount >= 2 ? 2 : 1;
}

int D3D11VARenderer::effectiveFrucRatio() const
{
    return m_EffectiveFrucRatio.load(std::memory_order_relaxed);
}

void D3D11VARenderer::setEffectiveFrucRatio(int ratio)
{
    m_EffectiveFrucRatio.store(ratio >= 3 ? 3 : 2, std::memory_order_relaxed);
}

const char* D3D11VARenderer::getFRUCBackendName() const
{
    SDL_AtomicLock(&m_FrucPubLock);
    auto* nv = m_FRUCPub.load();   // §REVIEW-1119：同 isFRUCActive
    auto* gen = m_GenericFRUCPub.load();
    const char* name = "None";
    if (nv && nv->isInitialized()) {
        name = "NVIDIA Optical Flow";
    }
    else if (gen && gen->isInitialized()) {
        name = gen->backendName();
    }
    SDL_AtomicUnlock(&m_FrucPubLock);
    return name;
}

void D3D11VARenderer::toggleFRUC()
{
    bool paused = !m_FRUCPaused.load();
    m_FRUCPaused.store(paused);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] FRUC %s via hotkey", paused ? "PAUSED" : "RESUMED");

    // Defer swap chain latency update to render thread (DXGI is not thread-safe).
    // FRUC needs 3 (2x present per frame), normal needs 1.
    m_PendingSwapChainLatency.store(paused ? 1 : 3);
}

void D3D11VARenderer::lockContext(void *lock_ctx)
{
    auto me = (D3D11VARenderer*)lock_ctx;

    SDL_LockMutex(me->m_ContextLock);
}

void D3D11VARenderer::unlockContext(void *lock_ctx)
{
    auto me = (D3D11VARenderer*)lock_ctx;

    SDL_UnlockMutex(me->m_ContextLock);
}

bool D3D11VARenderer::setupRenderingResources()
{
    HRESULT hr;

    // §UPSCALE-2D：放大方式在使用者設定頁選擇，預設品質模式。
    {
        auto prefs = StreamingPreferences::get();
        m_UpscalingMode = prefs ? prefs->upscalingMode : StreamingPreferences::US_QUALITY;
    }

    m_RenderDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // We use a common vertex shader for all pixel shaders
    {
        QByteArray vertexShaderBytecode = Path::readDataFile("d3d11_vertex.fxc");

        ComPtr<ID3D11VertexShader> vertexShader;
        hr = m_RenderDevice->CreateVertexShader(vertexShaderBytecode.constData(), vertexShaderBytecode.length(), nullptr, &vertexShader);
        if (SUCCEEDED(hr)) {
            m_RenderDeviceContext->VSSetShader(vertexShader.Get(), nullptr, 0);
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateVertexShader() failed: %x",
                         hr);
            return false;
        }

        const D3D11_INPUT_ELEMENT_DESC vertexDesc[] =
        {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        ComPtr<ID3D11InputLayout> inputLayout;
        hr = m_RenderDevice->CreateInputLayout(vertexDesc, ARRAYSIZE(vertexDesc), vertexShaderBytecode.constData(), vertexShaderBytecode.length(), &inputLayout);
        if (SUCCEEDED(hr)) {
            m_RenderDeviceContext->IASetInputLayout(inputLayout.Get());
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateInputLayout() failed: %x",
                         hr);
            return false;
        }
    }

    {
        QByteArray overlayPixelShaderBytecode = Path::readDataFile("d3d11_overlay_pixel.fxc");

        hr = m_RenderDevice->CreatePixelShader(overlayPixelShaderBytecode.constData(), overlayPixelShaderBytecode.length(), nullptr, &m_OverlayPixelShader);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreatePixelShader() failed: %x",
                         hr);
            return false;
        }
    }

    // §UPSCALE-2D：FRUC 路徑的最終放大（串流解析度 → 顯示解析度）。
    // 這兩個 shader 是選用資源；缺少時退回 m_OverlayPixelShader（雙線性），
    // 不讓舊版安裝目錄或半套打包直接壞掉。
    {
        QByteArray bicubicBytecode = Path::readDataFile("d3d11_bicubic_blit_pixel.fxc");
        if (bicubicBytecode.isEmpty() ||
            FAILED(m_RenderDevice->CreatePixelShader(bicubicBytecode.constData(), bicubicBytecode.length(),
                                                     nullptr, &m_BicubicBlitPixelShader))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] d3d11_bicubic_blit_pixel.fxc unavailable; FRUC path stays bilinear");
            m_BicubicBlitPixelShader.Reset();
        }

        QByteArray casBytecode = Path::readDataFile("d3d11_bicubic_blit_cas_pixel.fxc");
        if (casBytecode.isEmpty() ||
            FAILED(m_RenderDevice->CreatePixelShader(casBytecode.constData(), casBytecode.length(),
                                                     nullptr, &m_BicubicBlitCasPixelShader))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] d3d11_bicubic_blit_cas_pixel.fxc unavailable; quality mode uses plain Catmull-Rom");
            m_BicubicBlitCasPixelShader.Reset();
        }

        // §UPSCALE-AUTO：YUV420 直繪路徑的 Catmull-Rom + CAS 變體。
        QByteArray yuvCasBytecode = Path::readDataFile("d3d11_yuv420_bicubic_cas_pixel.fxc");
        if (yuvCasBytecode.isEmpty() ||
            FAILED(m_RenderDevice->CreatePixelShader(yuvCasBytecode.constData(), yuvCasBytecode.length(),
                                                     nullptr, &m_BicubicYuvCasPixelShader))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-UPSCALE] d3d11_yuv420_bicubic_cas_pixel.fxc unavailable; "
                        "direct path uses plain Catmull-Rom when the selected tier wants CAS");
            m_BicubicYuvCasPixelShader.Reset();
        }
    }

    // §UPSCALE-AUTO：量測資源與選擇器。frameRate 已在 initialize() 存進
    // m_DecoderParams；設定頁決定上限（品質／平衡／關閉）。
    createUpscaleTimer();
    {
        auto prefs = StreamingPreferences::get();
        const int mode = prefs ? (int)prefs->upscalingMode : (int)StreamingPreferences::US_QUALITY;
        m_StreamFps = m_DecoderParams.frameRate > 0 ? m_DecoderParams.frameRate : 60;
        static const UpscaleAuto::Candidate kCands[] = {
            { UpscaleAuto::TIER_CATMULL_ROM_CAS, "Catmull-Rom + CAS" },
            { UpscaleAuto::TIER_CATMULL_ROM,     "Catmull-Rom" },
            { UpscaleAuto::TIER_BILINEAR,        "bilinear" },
        };
        // D3D11 只量放大 draw 本身，不含其他固定成本，因此不需要基線。
        m_AutoUpscale.configure(mode, m_StreamFps, kCands,
                                (int)(sizeof(kCands) / sizeof(kCands[0])),
                                "D3D11", m_UsReady, false);
        m_AutoConfigured = true;
    }

    for (int i = 0; i < PixelShaders::_COUNT; i++)
    {
        QByteArray videoPixelShaderBytecode = Path::readDataFile(k_VideoShaderNames[i]);

        hr = m_RenderDevice->CreatePixelShader(videoPixelShaderBytecode.constData(), videoPixelShaderBytecode.length(), nullptr, &m_VideoPixelShaders[i]);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreatePixelShader() failed: %x",
                         hr);
            return false;
        }
    }

    // We use a common sampler for all pixel shaders
    {
        D3D11_SAMPLER_DESC samplerDesc = {};
        samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.MaxAnisotropy = 1;
        samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.MipLODBias = 0.0f;
        samplerDesc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
        samplerDesc.MinLOD = 0.0f;
        samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;

        ComPtr<ID3D11SamplerState> sampler;
        hr = m_RenderDevice->CreateSamplerState(&samplerDesc,  &sampler);
        if (SUCCEEDED(hr)) {
            m_RenderDeviceContext->PSSetSamplers(0, 1, sampler.GetAddressOf());
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateSamplerState() failed: %x",
                         hr);
            return false;
        }
    }

    // We use a common index buffer for all geometry
    {
        const int indexes[] = {0, 1, 2, 3, 2, 1};
        D3D11_BUFFER_DESC indexBufferDesc = {};
        indexBufferDesc.ByteWidth = sizeof(indexes);
        indexBufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
        indexBufferDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        indexBufferDesc.CPUAccessFlags = 0;
        indexBufferDesc.MiscFlags = 0;
        indexBufferDesc.StructureByteStride = sizeof(int);

        D3D11_SUBRESOURCE_DATA indexBufferData = {};
        indexBufferData.pSysMem = indexes;
        indexBufferData.SysMemPitch = sizeof(int);

        ComPtr<ID3D11Buffer> indexBuffer;
        hr = m_RenderDevice->CreateBuffer(&indexBufferDesc, &indexBufferData, &indexBuffer);
        if (SUCCEEDED(hr)) {
            m_RenderDeviceContext->IASetIndexBuffer(indexBuffer.Get(), DXGI_FORMAT_R32_UINT, 0);
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateBuffer() failed: %x",
                         hr);
            return false;
        }
    }

    // Create our overlay blend state
    {
        D3D11_BLEND_DESC blendDesc = {};
        blendDesc.AlphaToCoverageEnable = FALSE;
        blendDesc.IndependentBlendEnable = FALSE;
        blendDesc.RenderTarget[0].BlendEnable = TRUE;
        blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

        hr = m_RenderDevice->CreateBlendState(&blendDesc, &m_OverlayBlendState);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateBlendState() failed: %x",
                         hr);
            return false;
        }
    }

    // Create and bind our video blend state
    {
        D3D11_BLEND_DESC blendDesc = {};
        blendDesc.AlphaToCoverageEnable = FALSE;
        blendDesc.IndependentBlendEnable = FALSE;
        blendDesc.RenderTarget[0].BlendEnable = FALSE;
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

        hr = m_RenderDevice->CreateBlendState(&blendDesc, &m_VideoBlendState);
        if (SUCCEEDED(hr)) {
            m_RenderDeviceContext->OMSetBlendState(m_VideoBlendState.Get(), nullptr, 0xffffffff);
        }
        else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateBlendState() failed: %x",
                         hr);
            return false;
        }
    }

    if (!setupSwapchainDependentResources()) {
        return false;
    }

    // VipleStream: FRUC init is deferred to first renderFrame() call.
    // Multiple init/destroy cycles during renderer probing poison the CUDA context,
    // causing NvOFFRUCProcess to return ERR_GENERIC on subsequent inits.

    return true;
}

bool D3D11VARenderer::setupSwapchainDependentResources()
{
    HRESULT hr;

    // Create our render target view
    {
        ComPtr<ID3D11Resource> backBufferResource;
        hr = m_SwapChain->GetBuffer(0, IID_PPV_ARGS(&backBufferResource));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "IDXGISwapChain::GetBuffer() failed: %x",
                         hr);
            return false;
        }

        hr = m_RenderDevice->CreateRenderTargetView(backBufferResource.Get(), nullptr, &m_RenderTargetView);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateRenderTargetView() failed: %x",
                         hr);
            return false;
        }
    }

    // Set a viewport that fills the window
    // §REVIEW-1215 R059：走 setViewport() 同步 m_ViewportWidth／m_ViewportHeight，避免視窗縮放後仍是 FRUC 的舊尺寸。
    setViewport(m_DisplayWidth, m_DisplayHeight);

    return true;
}

// NB: This can be called more than once (and with different frame dimensions!)
bool D3D11VARenderer::setupFrameRenderingResources(AVHWFramesContext* framesContext)
{
    // §REVIEW-1119：pool 不是正數時，setupTexturePoolViews 的 resize 會把負值轉成極大的 size_t。貼圖陣列是空的也不能往下解參考。
    // 寬或高不是正數時，後面轉成 UINT 會繞成極大值再拿去建貼圖。
    if (framesContext == nullptr || framesContext->hwctx == nullptr ||
            framesContext->initial_pool_size <= 0 ||
            framesContext->width <= 0 || framesContext->height <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA frames context has no usable texture pool (pool=%d size=%dx%d)",
                     framesContext ? framesContext->initial_pool_size : 0,
                     framesContext ? framesContext->width : 0,
                     framesContext ? framesContext->height : 0);
        return false;
    }
    auto d3d11vaFramesContext = (AVD3D11VAFramesContext*)framesContext->hwctx;
    if (d3d11vaFramesContext->texture_infos == nullptr ||
            d3d11vaFramesContext->texture_infos->texture == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA frames context is missing the decoder texture array");
        return false;
    }

    // §REVIEW-1119：renderVideo 在 m_RenderLock 裡讀共享貼圖與 SRV 向量。這裡不拿鎖就換掉，resize 會讓繪製執行緒釋放後使用。
    // 只在 av_hwframe_ctx_init 返回後進入，不拿 m_ContextLock，避免和 renderFrame「先 m_RenderLock、再 m_ContextLock」交叉。
    struct RenderLockGuard {
        SDL_mutex* m;
        explicit RenderLockGuard(SDL_mutex* mtx) : m(mtx) { SDL_LockMutex(m); }
        ~RenderLockGuard() { SDL_UnlockMutex(m); }
    } renderLockGuard(m_RenderLock);

    // §REVIEW-1119：OpenSharedResource1、Attach 與 CreateTexture2D 的 ComPtr::operator& 會先放掉舊資源。
    // 重建中途失敗就還原，避免共享貼圖、格式與 SRV 只換一半，繪製執行緒解鎖後拿到空貼圖。
    const ComPtr<ID3D11Texture2D> savedShared = m_RenderSharedTextureArray;
    const DXGI_FORMAT savedFormat = m_TextureFormat;
    const ComPtr<ID3D11Texture2D> savedVideo = m_VideoTexture;
    const auto savedSrvs = m_VideoTextureResourceViews;
    auto restoreFrameResources = [&]() {
        m_RenderSharedTextureArray = savedShared;
        m_TextureFormat = savedFormat;
        m_VideoTexture = savedVideo;
        m_VideoTextureResourceViews = savedSrvs;
    };

    // Open the decoder texture array on the renderer device if we're using separate devices
    if (m_DecodeDevice != m_RenderDevice) {
        ComPtr<IDXGIResource1> dxgiDecoderResource;

        HRESULT hr = d3d11vaFramesContext->texture_infos->texture->QueryInterface(IID_PPV_ARGS(&dxgiDecoderResource));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Texture2D::QueryInterface(IDXGIResource1) failed: %x",
                         hr);
            return false;
        }

        HANDLE sharedHandle;
        hr = dxgiDecoderResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &sharedHandle);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "IDXGIResource1::CreateSharedHandle() failed: %x",
                         hr);
            return false;
        }

        hr = m_RenderDevice->OpenSharedResource1(sharedHandle, IID_PPV_ARGS(&m_RenderSharedTextureArray));
        CloseHandle(sharedHandle);
        if (FAILED(hr)) {
            restoreFrameResources();
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device1::OpenSharedResource1() failed: %x",
                         hr);
            return false;
        }
    }
    else {
        d3d11vaFramesContext->texture_infos->texture->AddRef();
        m_RenderSharedTextureArray.Attach(d3d11vaFramesContext->texture_infos->texture);
    }

    // Query the format of the underlying texture array
    D3D11_TEXTURE2D_DESC textureDesc;
    m_RenderSharedTextureArray->GetDesc(&textureDesc);
    // §REVIEW-1119：直接綁定解碼貼圖時，pool 比陣列大，後面的 SRV 切片會超出範圍。
    if (m_BindDecoderOutputTextures &&
            textureDesc.ArraySize < (UINT)framesContext->initial_pool_size) {
        restoreFrameResources();
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA texture array (%u) is smaller than the frame pool (%d)",
                     textureDesc.ArraySize, framesContext->initial_pool_size);
        return false;
    }
    m_TextureFormat = textureDesc.Format;

    if (m_BindDecoderOutputTextures) {
        // Create SRVs for all textures in the decoder pool
        if (!setupTexturePoolViews(framesContext)) {
            restoreFrameResources();
            return false;
        }
    }
    else {
        // Create our internal texture to copy and render
        if (!setupVideoTexture(framesContext)) {
            restoreFrameResources();
            return false;
        }
    }

    return true;
}

std::vector<DXGI_FORMAT> D3D11VARenderer::getVideoTextureSRVFormats()
{
    if (m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_YUV444) {
        // YUV 4:4:4 formats don't use a second SRV
        return { (m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_10BIT) ?
                    DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM };
    }
    else if (m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_10BIT) {
        return { DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM };
    }
    else {
        return { DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM };
    }
}

bool D3D11VARenderer::setupVideoTexture(AVHWFramesContext* framesContext)
{
    SDL_assert(!m_BindDecoderOutputTextures);

    HRESULT hr;
    D3D11_TEXTURE2D_DESC texDesc = {};

    texDesc.Width = framesContext->width;
    texDesc.Height = framesContext->height;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = m_TextureFormat;
    texDesc.SampleDesc.Quality = 0;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    texDesc.CPUAccessFlags = 0;
    texDesc.MiscFlags = 0;

    hr = m_RenderDevice->CreateTexture2D(&texDesc, nullptr, &m_VideoTexture);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "ID3D11Device::CreateTexture2D() failed: %x",
                     hr);
        return false;
    }

    // We will only have one set of SRVs
    m_VideoTextureResourceViews.resize(1);

    // Create SRVs for the texture
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    size_t srvIndex = 0;
    for (DXGI_FORMAT srvFormat : getVideoTextureSRVFormats()) {
        SDL_assert(srvIndex < m_VideoTextureResourceViews[0].size());

        srvDesc.Format = srvFormat;
        hr = m_RenderDevice->CreateShaderResourceView(m_VideoTexture.Get(), &srvDesc, &m_VideoTextureResourceViews[0][srvIndex]);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "ID3D11Device::CreateShaderResourceView() failed: %x",
                         hr);
            return false;
        }

        srvIndex++;
    }

    // §REVIEW-1119：YUV444 只建一個 SRV。同一個 slot 若是上一輪 4:2:0 留下的，[1] 還指著舊貼圖。
    for (; srvIndex < m_VideoTextureResourceViews[0].size(); srvIndex++) {
        m_VideoTextureResourceViews[0][srvIndex].Reset();
    }

    return true;
}

bool D3D11VARenderer::setupTexturePoolViews(AVHWFramesContext* framesContext)
{
    // §REVIEW-1119：負的 initial_pool_size 轉成 size_t 會變成極大值，resize 會把程序撐爆。
    if (framesContext == nullptr || framesContext->hwctx == nullptr || framesContext->initial_pool_size <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "D3D11VA texture pool size is not usable (%d)",
                     framesContext ? framesContext->initial_pool_size : 0);
        return false;
    }

    AVD3D11VAFramesContext* d3d11vaFramesContext = (AVD3D11VAFramesContext*)framesContext->hwctx;

    SDL_assert(m_BindDecoderOutputTextures);

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    srvDesc.Texture2DArray.MostDetailedMip = 0;
    srvDesc.Texture2DArray.MipLevels = 1;
    srvDesc.Texture2DArray.ArraySize = 1;

    m_VideoTextureResourceViews.resize(framesContext->initial_pool_size);

    // Create luminance and chrominance SRVs for each texture in the pool
    for (int i = 0; i < framesContext->initial_pool_size; i++) {
        HRESULT hr;

        // Our rendering logic depends on the texture index working to map into our SRV array
        // §REVIEW-1119：release 版沒有 SDL_assert。索引對不上時，data[1] 會拿到別張切片的 SRV。
        if (d3d11vaFramesContext->texture_infos == nullptr ||
                d3d11vaFramesContext->texture_infos[i].index != (intptr_t)i) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "D3D11VA texture pool slot %d does not match its array index",
                         i);
            return false;
        }
        SDL_assert(i == d3d11vaFramesContext->texture_infos[i].index);

        srvDesc.Texture2DArray.FirstArraySlice = d3d11vaFramesContext->texture_infos[i].index;

        size_t srvIndex = 0;
        for (DXGI_FORMAT srvFormat : getVideoTextureSRVFormats()) {
            SDL_assert(srvIndex < m_VideoTextureResourceViews[i].size());

            srvDesc.Format = srvFormat;
            hr = m_RenderDevice->CreateShaderResourceView(m_RenderSharedTextureArray.Get(),
                                                          &srvDesc,
                                                          &m_VideoTextureResourceViews[i][srvIndex]);
            if (FAILED(hr)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "ID3D11Device::CreateShaderResourceView() failed: %x",
                             hr);
                return false;
            }

            srvIndex++;
        }

        // §REVIEW-1119：YUV444 只建一個 SRV。同一個 slot 若是上一輪 4:2:0 留下的，[1] 還指著舊貼圖。
        for (; srvIndex < m_VideoTextureResourceViews[i].size(); srvIndex++) {
            m_VideoTextureResourceViews[i][srvIndex].Reset();
        }
    }

    return true;
}
