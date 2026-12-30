// VipleStream 2.0 §VR M3a X2 — XrRenderer 實作。設計見 xrrenderer.h。

#include "xrrenderer.h"

#include "streaming/vr/vrdualpair.h"
#include "streaming/xr/xrcontext.h"
#include "streaming/xr/xrvideo.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#ifdef Q_OS_ANDROID
#include <libavcodec/mediacodec.h>
#endif
}

#ifdef Q_OS_ANDROID
#include <QJniEnvironment>
#include <android/hardware_buffer.h>
#include <android/native_window_jni.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#endif

#include <SDL.h>

#include <algorithm>
#include <chrono>

namespace {

// 軟體解碼常見輸出：這些都 map 不了就代表 libplacebo 在 XR device 上不可用
bool isSoftwareFormat(int format)
{
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(format));
    return d != nullptr && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL);
}

// §XR-HW-READBACK：要先搬到系統記憶體的 hwaccel 格式（DRM_PRIME 由 libplacebo 直接匯入，不搬）
bool needsReadback(const AVFrame* frame)
{
    return frame != nullptr && frame->hw_frames_ctx != nullptr && frame->format == AV_PIX_FMT_D3D11;
}

uint64_t nowUs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

}  // namespace

XrRenderer::XrRenderer(XrContext* xr, IFFmpegRenderer* backendRenderer)
    : IFFmpegRenderer(RendererType::Vulkan), m_Xr(xr), m_Backend(backendRenderer)
{
    // §FLAT-SYNTH：換螢幕重建 frontend 時沿用使用者目前的暫停狀態（實際狀態在 XrVideo 的 atomic）
    m_FRUCPaused.store(FlatMv::userPaused(), std::memory_order_relaxed);
}

XrRenderer::~XrRenderer() = default;

bool XrRenderer::canInterpolate() const
{
    return m_Xr != nullptr && m_Xr->video() != nullptr && m_Xr->video()->flatSynthAvailable();
}

bool XrRenderer::isFRUCActive() const
{
    return canInterpolate() && FlatMv::expected();
}

const char* XrRenderer::getFRUCBackendName() const
{
    return canInterpolate() ? "Flat headset (host vectors)" : "None";
}

void XrRenderer::toggleFRUC()
{
    if (m_Xr == nullptr) {
        return;
    }
    XrVideo* video = m_Xr->video();
    if (video == nullptr) {
        return;
    }
    // 只翻轉 XrVideo 的暫停旗標；請求主機改幀率、提示由下一張畫面的 FlatMv::evaluateFrame() 決定（§FRUC-SESSION）
    const bool paused = video->toggleFlatUserPaused();
    m_FRUCPaused.store(paused, std::memory_order_relaxed);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FLAT-SYNTH] interpolation %s via hotkey",
                paused ? "PAUSED" : "RESUMED");
}

bool XrRenderer::available(XrContext* xr)
{
    return xr != nullptr && xr->video() != nullptr && xr->video()->usable();
}

bool XrRenderer::initialize(PDECODER_PARAMETERS params)
{
    if (!available(m_Xr)) {
        return false;
    }
    m_TestFrameOnly = params->testFrameOnly;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] XrRenderer frontend (backend=%s, testFrameOnly=%d, %dx%d)",
                m_Backend != nullptr ? m_Backend->getRendererName() : "none",
                m_TestFrameOnly ? 1 : 0, params->width, params->height);
#ifdef Q_OS_ANDROID
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] XrRenderer frontend (backend=%s, test=%d, %dx%d)",
                m_Backend != nullptr ? m_Backend->getRendererName() : "none",
                m_TestFrameOnly ? 1 : 0, params->width, params->height);
#endif
    return true;
}

bool XrRenderer::prepareDecoderContext(AVCodecContext*, AVDictionary**)
{
    // frontend 不參與解碼器設定（backend 負責）
    return true;
}

AVFrame* XrRenderer::readbackIfNeeded(const AVFrame* frame, bool* failed)
{
    *failed = false;
    if (!needsReadback(frame)) {
        return nullptr;
    }
    AVFrame* sw = av_frame_alloc();
    if (sw == nullptr) {
        *failed = true;
        return nullptr;
    }
    const uint64_t t0 = nowUs();
    int err = av_hwframe_transfer_data(sw, frame, 0);
    if (err >= 0) {
        err = av_frame_copy_props(sw, frame);
    }
    // §VR-DUAL-EYE：copy_props 不會帶右眼過來（複製出來的那筆認不得），右眼要自己搬、重新掛上
    const AVFrame* const right = VrDualEye::rightOf(frame);
    if (err >= 0 && right != nullptr) {
        AVFrame* swRight = av_frame_alloc();
        err = swRight == nullptr ? AVERROR(ENOMEM) : 0;
        if (err >= 0 && right->hw_frames_ctx == nullptr) {
            err = av_frame_ref(swRight, right);  // 右眼是軟體解碼
        }
        else if (err >= 0 && (err = av_hwframe_transfer_data(swRight, right, 0)) >= 0) {
            err = av_frame_copy_props(swRight, right);
        }
        if (err < 0) {
            av_frame_free(&swRight);
        }
        else if (!VrDualEye::attachRight(sw, swRight)) {
            err = AVERROR(ENOMEM);
        }
    }
    const uint64_t t1 = nowUs();
    if (err < 0) {
        av_frame_free(&sw);
        *failed = true;
        m_ReadbackFailed++;
        return nullptr;
    }
    m_ReadbackCount++;
    m_ReadbackMs.push_back((t1 - t0) / 1000.0);
    if (m_ReadbackWindowStartUs == 0) {
        m_ReadbackWindowStartUs = t1;
    }
    else if (t1 - m_ReadbackWindowStartUs >= 10000000ull) {
        std::vector<double> v = m_ReadbackMs;
        std::sort(v.begin(), v.end());
        const double p50 = v.empty() ? 0.0 : v[v.size() / 2];
        const double p95 = v.empty() ? 0.0 : v[std::min(v.size() - 1, (v.size() * 95) / 100)];
        const char* swFmt = av_get_pix_fmt_name(static_cast<AVPixelFormat>(sw->format));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] 10s d3d11-readback frames=%llu failed=%llu p50=%.2f p95=%.2f ms (sw=%s %dx%d)",
                    static_cast<unsigned long long>(m_ReadbackCount), static_cast<unsigned long long>(m_ReadbackFailed),
                    p50, p95, swFmt ? swFmt : "?", sw->width, sw->height);
        m_ReadbackMs.clear();
        m_ReadbackCount = 0;
        m_ReadbackFailed = 0;
        m_ReadbackWindowStartUs = t1;
    }
    return sw;
}

void XrRenderer::renderFrame(AVFrame* frame)
{
    if (m_TestFrameOnly || !available(m_Xr)) {
        return;
    }
#ifdef Q_OS_ANDROID
    if (frame != nullptr && frame->format == AV_PIX_FMT_MEDIACODEC) {
        if (auto* ahb = dynamic_cast<XrAhbBackend*>(m_Backend)) {
            AVFrame* acquired = ahb->acquireImageFrame(frame);
            if (acquired == nullptr) {
                return;
            }
            m_Xr->video()->submit(acquired);
            av_frame_free(&acquired);
            m_Submitted++;
            return;
        }
    }
#endif
    bool failed = false;
    AVFrame* sw = readbackIfNeeded(frame, &failed);
    if (failed) {
        return;
    }
    m_Xr->video()->submit(sw != nullptr ? sw : frame);
    if (sw != nullptr) {
        av_frame_free(&sw);
    }
    m_Submitted++;
}

bool XrRenderer::testRenderFrame(AVFrame* frame)
{
    if (!available(m_Xr)) {
        return false;
    }
#ifdef Q_OS_ANDROID
    if (frame != nullptr && frame->format == AV_PIX_FMT_MEDIACODEC) {
        if (auto* ahb = dynamic_cast<XrAhbBackend*>(m_Backend)) {
            AVFrame* acquired = ahb->acquireImageFrame(frame);
            const bool ok = acquired != nullptr && m_Xr->video()->testMap(acquired);
            if (acquired != nullptr) {
                av_frame_free(&acquired);
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] test map MediaCodec AHB: %s", ok ? "ok" : "failed");
            return ok;
        }
    }
#endif
    if (needsReadback(frame)) {
        bool failed = false;
        AVFrame* sw = readbackIfNeeded(frame, &failed);
        const bool ok = sw != nullptr && m_Xr->video()->testMap(sw);
        if (sw != nullptr) {
            av_frame_free(&sw);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] test map via d3d11 readback: %s", ok ? "ok" : "failed");
        return ok;
    }
    if (m_Xr->video()->testMap(frame)) {
        return true;
    }
    if (isSoftwareFormat(frame->format)) {
        m_Xr->video()->markUnusable("software frame could not be mapped on the XR device");
    }
    return false;
}

bool XrRenderer::isPixelFormatSupported(int, AVPixelFormat pixelFormat)
{
    // libplacebo 能 map 的：系統記憶體格式與 DRM_PRIME（Linux／Frame）；D3D11／VAAPI 等 hwaccel
    // 格式不直接支援（testRenderFrame 會擋下）
    if (pixelFormat == AV_PIX_FMT_DRM_PRIME || pixelFormat == AV_PIX_FMT_D3D11
#ifdef Q_OS_ANDROID
        || pixelFormat == AV_PIX_FMT_MEDIACODEC
#endif
    ) {
        return true;  // D3D11：§XR-HW-READBACK 搬到系統記憶體後上傳；Android：MediaCodec → AHB
    }
    return isSoftwareFormat(pixelFormat);
}

XrSwBackend::XrSwBackend(XrContext* xr) : IFFmpegRenderer(RendererType::Unknown), m_Xr(xr) {}

bool XrSwBackend::initialize(PDECODER_PARAMETERS params)
{
    if (params->testFrameOnly || !XrRenderer::available(m_Xr)) {
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] XrSwBackend: software decode straight into XR (no flat-window GPU device) %dx%d",
                params->width, params->height);
    return true;
}

bool XrSwBackend::prepareDecoderContext(AVCodecContext*, AVDictionary**)
{
    return true;  // 軟體解碼，不設 hwaccel
}

void XrSwBackend::renderFrame(AVFrame*)
{
    // 平面視窗不畫；影像由 frontend（XrRenderer）送進 XR
}

bool XrSwBackend::isPixelFormatSupported(int, AVPixelFormat pixelFormat)
{
    return isSoftwareFormat(pixelFormat);
}

int XrRenderer::getRendererAttributes()
{
    // XR frame thread 自己跟著 runtime 的節拍送幀，Pacer 不需要 vsync 節拍
    return 0;
}

#ifdef Q_OS_ANDROID
struct AhbSurface::WaitState {
    std::mutex mu;
    std::condition_variable cv;
    AImageReader_ImageListener listener{};
    uint64_t availSeq = 0;
    bool stopping = false;
};

AhbSurface::AhbSurface() = default;

AhbSurface::~AhbSurface()
{
    teardown();
}

void AhbSurface::stopAndWake()
{
    if (m_Wait != nullptr) {
        std::lock_guard<std::mutex> lk(m_Wait->mu);
        m_Wait->stopping = true;
        m_Wait->cv.notify_all();
    }
}

void AhbSurface::teardown()
{
    stopAndWake();
    if (m_Reader != nullptr) {
        // §REVIEW-1215 R068：不修——下面 delete m_Wait 之前，進行中的 onImageAvailable 是否保證已經跑完，要看 NDK 的實作
        // （AOSP NdkImageReader.cpp 的 close() 會停掉回呼用的 looper）。手邊沒有 Quest 可以反覆開關場次確認，不改釋放順序。
        AImageReader_setImageListener(m_Reader, nullptr);
        AImageReader_delete(m_Reader);
        m_Reader = nullptr;
    }
    m_Window = nullptr;
    if (m_Surface != nullptr) {
        if (JavaVM* vm = QJniEnvironment::javaVM()) {
            JNIEnv* env = nullptr;
            bool attached = false;
            const jint rc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
            if (rc == JNI_EDETACHED && vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
                attached = true;
            }
            if (env != nullptr) {
                env->DeleteGlobalRef(reinterpret_cast<jobject>(m_Surface));
            }
            if (attached) {
                vm->DetachCurrentThread();
            }
        }
        m_Surface = nullptr;
    }
    delete m_Wait;
    m_Wait = nullptr;
}

bool AhbSurface::create(int32_t w, int32_t h, int32_t maxImages)
{
    if (ready()) {
        teardown();
    }
    const media_status_t st = AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_PRIVATE,
                                                        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, maxImages, &m_Reader);
    if (st != AMEDIA_OK || m_Reader == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-QUEST-XR] AImageReader_newWithUsage(%dx%d) failed: %d", w, h, static_cast<int>(st));
        teardown();
        return false;
    }

    m_Wait = new WaitState();
    m_Wait->listener.context = m_Wait;
    m_Wait->listener.onImageAvailable = [](void* ctx, AImageReader*) {
        auto* ws = static_cast<WaitState*>(ctx);
        if (ws == nullptr) return;
        {
            std::lock_guard<std::mutex> lk(ws->mu);
            if (!ws->stopping) {
                ws->availSeq++;
            }
        }
        ws->cv.notify_all();
    };
    if (AImageReader_setImageListener(m_Reader, &m_Wait->listener) != AMEDIA_OK) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AImageReader_setImageListener failed");
        teardown();
        return false;
    }
    if (AImageReader_getWindow(m_Reader, &m_Window) != AMEDIA_OK || m_Window == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] AImageReader_getWindow failed");
        teardown();
        return false;
    }

    JavaVM* vm = QJniEnvironment::javaVM();
    if (vm == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] JavaVM unavailable for ANativeWindow_toSurface");
        teardown();
        return false;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint envRc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envRc == JNI_EDETACHED && vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
        attached = true;
    }
    if (env != nullptr) {
        jobject localSurf = ANativeWindow_toSurface(env, m_Window);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            localSurf = nullptr;
        }
        if (localSurf != nullptr) {
            m_Surface = reinterpret_cast<void*>(env->NewGlobalRef(localSurf));
            env->DeleteLocalRef(localSurf);
        }
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
    if (m_Surface == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] ANativeWindow_toSurface failed");
        teardown();
        return false;
    }
    return true;
}

uint64_t AhbSurface::availableSeq() const
{
    if (m_Wait == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lk(m_Wait->mu);
    return m_Wait->availSeq;
}

bool AhbSurface::waitForAvailable(uint64_t sinceSeq, int timeoutMs)
{
    if (m_Wait == nullptr) {
        return false;
    }
    std::unique_lock<std::mutex> lk(m_Wait->mu);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    return m_Wait->cv.wait_until(lk, deadline, [&] {
        return m_Wait->availSeq != sinceSeq || m_Wait->stopping;
    });
}

AImage* AhbSurface::acquireNext()
{
    AImage* img = nullptr;
    if (m_Reader != nullptr && AImageReader_acquireNextImage(m_Reader, &img) == AMEDIA_OK) {
        return img;
    }
    return nullptr;
}

XrAhbBackend::XrAhbBackend() : IFFmpegRenderer(RendererType::Unknown) {}

XrAhbBackend::~XrAhbBackend() = default;

bool XrAhbBackend::initialize(PDECODER_PARAMETERS params)
{
    m_Xr = params->xr;
    m_TestFrameOnly = params->testFrameOnly;
    if (!m_TestFrameOnly && !XrRenderer::available(m_Xr)) {
        return false;
    }

    const int32_t w = std::max(16, params->width);
    const int32_t h = std::max(16, params->height);
    constexpr int32_t kMaxImages = 4;
    if (!m_Ahb.create(w, h, kMaxImages)) {
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] XrAhbBackend ready %dx%d test=%d",
                w, h, m_TestFrameOnly ? 1 : 0);
    return true;
}

bool XrAhbBackend::prepareDecoderContext(AVCodecContext* context, AVDictionary** /*options*/)
{
    AVMediaCodecContext* mc = av_mediacodec_alloc_context();
    if (mc == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] av_mediacodec_alloc_context failed");
        return false;
    }
    const int rc = av_mediacodec_default_init(context, mc, m_Ahb.surface());
    if (rc < 0) {
        // §REVIEW-1215 R068：不修——FFmpeg 的 av_mediacodec_default_init（libavcodec/mediacodec.c）只有成功時才把 mc 掛到
        // context->hwaccel_context，失敗時用 av_free 就對；repo 裡沒有 FFmpeg 原始碼，換 FFmpeg 版本時對一次那個函式。
        av_free(mc);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] av_mediacodec_default_init failed: %d", rc);
        return false;
    }
    // FFmpeg mediacodecdec.c 的 hevc_set_extradata / h264_set_extradata 會無條件把
    // avctx->extradata 傳進 bytestream2_init；建置時開了 assert (buf != nullptr) 會 abort。
    if (context->extradata == nullptr && context->extradata_size == 0) {
        context->extradata = static_cast<uint8_t*>(av_mallocz(AV_INPUT_BUFFER_PADDING_SIZE));
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] av_mediacodec_default_init ok");
    return true;
}

AImage* XrAhbBackend::pullNewestLocked()
{
    AImage* newest = nullptr;
    for (;;) {
        AImage* img = m_Ahb.acquireNext();
        if (img != nullptr) {
            if (newest != nullptr) {
                AImage_delete(newest);
            }
            newest = img;
            continue;
        }
        break;
    }
    return newest;
}

AVFrame* XrAhbBackend::acquireImageFrame(AVFrame* srcFrame)
{
    if (srcFrame == nullptr || srcFrame->format != AV_PIX_FMT_MEDIACODEC || srcFrame->data[3] == nullptr ||
        !m_Ahb.ready()) {
        return nullptr;
    }

    const uint64_t seqBefore = m_Ahb.availableSeq();

    auto* mcBuf = reinterpret_cast<AVMediaCodecBuffer*>(srcFrame->data[3]);
    if (av_mediacodec_release_buffer(mcBuf, 1) < 0) {
        return nullptr;
    }

    AImage* img = pullNewestLocked();
    if (img == nullptr) {
        m_Ahb.waitForAvailable(seqBefore, m_GotFirstImage ? 50 : 250);
        img = pullNewestLocked();
    }
    if (img == nullptr) {
        return nullptr;
    }
    m_GotFirstImage = true;

    AVFrame* out = av_frame_alloc();
    if (out == nullptr) {
        AImage_delete(img);
        return nullptr;
    }
    out->format = AV_PIX_FMT_MEDIACODEC;
    out->width = srcFrame->width;
    out->height = srcFrame->height;
    if (av_frame_copy_props(out, srcFrame) < 0) {
        AImage_delete(img);
        av_frame_free(&out);
        return nullptr;
    }
    out->buf[0] = av_buffer_create(
        reinterpret_cast<uint8_t*>(img), 0,
        [](void*, uint8_t* p) {
            if (p != nullptr) {
                AImage_delete(reinterpret_cast<AImage*>(p));
            }
        },
        nullptr, AV_BUFFER_FLAG_READONLY);
    if (out->buf[0] == nullptr) {
        AImage_delete(img);
        av_frame_free(&out);
        return nullptr;
    }
    out->data[0] = reinterpret_cast<uint8_t*>(img);
    return out;
}

void XrAhbBackend::renderFrame(AVFrame*)
{
    // 真串流由 frontend (XrRenderer) 取出 AImage 交給 XrVideo；此處不直接畫
}

bool XrAhbBackend::testRenderFrame(AVFrame* frame)
{
    AVFrame* acquired = acquireImageFrame(frame);
    if (acquired == nullptr) {
        return false;
    }
    auto* img = reinterpret_cast<AImage*>(acquired->data[0]);
    AHardwareBuffer* buf = nullptr;
    AHardwareBuffer_Desc desc = {};
    const bool ok = img != nullptr && AImage_getHardwareBuffer(img, &buf) == AMEDIA_OK && buf != nullptr &&
                    (AHardwareBuffer_describe(buf, &desc), desc.width > 0 && desc.height > 0);
    av_frame_free(&acquired);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] probe testRenderFrame AHB: %s (%ux%u)",
                ok ? "ok" : "failed", desc.width, desc.height);
    return ok;
}

bool XrAhbBackend::isDirectRenderingSupported()
{
    // 僅在無 XR session 的探測階段當作自己的 frontend；有 XR 時一律交由 XrRenderer
    return m_TestFrameOnly && m_Xr == nullptr;
}

bool XrAhbBackend::isPixelFormatSupported(int, AVPixelFormat pixelFormat)
{
    return pixelFormat == AV_PIX_FMT_MEDIACODEC;
}

enum AVPixelFormat XrAhbBackend::getPreferredPixelFormat(int)
{
    return AV_PIX_FMT_MEDIACODEC;
}
#endif
