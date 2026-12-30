#include "pacer.h"
#include "present_skip.h"
#include "streaming/streamutils.h"
#include "settings/streamingpreferences.h"
#include "ViewPhase.h"  // §VIEW-PHASE

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "dxvsyncsource.h"
#endif

#ifdef HAS_WAYLAND
#include "waylandvsyncsource.h"
#endif

#include <SDL_syswm.h>

#include <QDeadlineTimer>

#include <algorithm>
#include <atomic>
#include <chrono>

// Limit the number of queued frames to prevent excessive memory consumption
// if the V-Sync source or renderer is blocked for a while. It's important
// that the sum of all queued frames between both pacing and rendering queues
// must not exceed the number buffer pool size to avoid running the decoder
// out of available decoding surfaces.
// [Reduced from 3→2: saves ~1 frame of display-side latency (~8-16ms at 60-120fps)]
#define MAX_QUEUED_FRAMES 2
static_assert(PACER_MAX_OUTSTANDING_FRAMES == 2 * MAX_QUEUED_FRAMES + 2,  // §REVIEW-1104：兩條佇列＋正在畫＋deferred
              "PACER_MAX_OUTSTANDING_FRAMES and MAX_QUEUED_FRAMES must agree");

// We may be woken up slightly late so don't go all the way
// up to the next V-sync since we may accidentally step into
// the next V-sync period. It also takes some amount of time
// to do the render itself, so we can't render right before
// V-sync happens.
// [Reduced from 3→2ms: 1ms closer to vsync deadline]
#define TIMER_SLACK_MS 2

namespace FreezeDiag {
static std::atomic<int> s_RenderPhase {RP_IDLE};
static std::atomic<uint64_t> s_RenderPhaseSinceUs {0};
static std::atomic<int> s_RenderQueueDepth {0};

void setRenderPhase(int phase)
{
    s_RenderPhase.store(phase, std::memory_order_relaxed);
    s_RenderPhaseSinceUs.store(LiGetMicroseconds(), std::memory_order_relaxed);
}

int renderPhase()
{
    return s_RenderPhase.load(std::memory_order_relaxed);
}

uint64_t renderPhaseSinceUs()
{
    return s_RenderPhaseSinceUs.load(std::memory_order_relaxed);
}

int renderQueueDepth()
{
    return s_RenderQueueDepth.load(std::memory_order_relaxed);
}

const char* renderPhaseName(int phase)
{
    switch (phase) {
    case RP_WAIT_TO_RENDER: return "waitToRender";
    case RP_WAIT_QUEUE: return "waitQueue";
    case RP_RENDER: return "renderFrame";
    default: return "idle";
    }
}
}

Pacer::Pacer(IFFmpegRenderer* renderer, PVIDEO_STATS videoStats) :
    m_RenderThread(nullptr),
    m_VsyncThread(nullptr),
    m_DeferredFreeFrame(nullptr),
    m_Stopping(false),
    m_VsyncSource(nullptr),
    m_VsyncRenderer(renderer),
    m_MaxVideoFps(0),
    m_DisplayFps(0),
    m_VideoStats(videoStats)
{

}

Pacer::~Pacer()
{
    // §REVIEW-1215 R061：m_Stopping 的寫入與條件變數 wakeAll 都要在 m_FrameQueueLock 內做，
    // 否則 renderThread 在「檢查完 predicate、尚未進入 wait」之間會錯過喚醒而永久睡眠。
    m_FrameQueueLock.lock();
    m_Stopping = true;
    m_PacingQueueNotEmpty.wakeAll();
    m_VsyncSignalled.wakeAll();
    m_RenderQueueNotEmpty.wakeAll();
    m_FrameQueueLock.unlock();

    // Stop the V-sync thread
    if (m_VsyncThread != nullptr) {
        SDL_WaitThread(m_VsyncThread, nullptr);
    }

    // Stop V-sync callbacks
    delete m_VsyncSource;
    m_VsyncSource = nullptr;

    // Stop the render thread
    if (m_RenderThread != nullptr) {
        SDL_WaitThread(m_RenderThread, nullptr);
    }
    else {
        // Notify the renderer that it is being destroyed soon
        // NB: This must happen on the same thread that calls renderFrame().
        m_VsyncRenderer->cleanupRenderContext();
    }

    // Delete any remaining unconsumed frames
    while (!m_RenderQueue.isEmpty()) {
        AVFrame* frame = m_RenderQueue.dequeue();
        av_frame_free(&frame);
    }
    while (!m_PacingQueue.isEmpty()) {
        AVFrame* frame = m_PacingQueue.dequeue();
        av_frame_free(&frame);
    }
    av_frame_free(&m_DeferredFreeFrame);
    FreezeDiag::s_RenderQueueDepth.store(0, std::memory_order_relaxed);
}

void Pacer::renderOnMainThread()
{
    // Ignore this call for renderers that work on a dedicated render thread
    if (m_RenderThread != nullptr) {
        return;
    }

    m_FrameQueueLock.lock();

    if (!m_RenderQueue.isEmpty()) {
        AVFrame* frame = m_RenderQueue.dequeue();
        FreezeDiag::s_RenderQueueDepth.store(m_RenderQueue.count(), std::memory_order_relaxed);
        m_FrameQueueLock.unlock();

        FreezeDiag::setRenderPhase(FreezeDiag::RP_RENDER);
        renderFrame(frame);
        FreezeDiag::setRenderPhase(FreezeDiag::RP_IDLE);
    }
    else {
        m_FrameQueueLock.unlock();
    }
}

int Pacer::vsyncThread(void *context)
{
    Pacer* me = reinterpret_cast<Pacer*>(context);

#if SDL_VERSION_ATLEAST(2, 0, 9)
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);
#else
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#endif

    bool async = me->m_VsyncSource->isAsync();
    while (!me->m_Stopping) {
        if (async) {
            // Wait for the VSync source to invoke signalVsync() or 100ms to elapse
            // §REVIEW-1215 R061：以受鎖保護的 pending 旗標搭配 predicate 等待，避免 frame callback
            // 在處理上一格期間抵達時 wakeOne 遺失、要等 100ms timeout。
            me->m_FrameQueueLock.lock();
            if (!me->m_VsyncPending && !me->m_Stopping) {
                QDeadlineTimer deadline(100);
                while (!me->m_VsyncPending && !me->m_Stopping && !deadline.hasExpired()) {
                    me->m_VsyncSignalled.wait(&me->m_FrameQueueLock, deadline);
                }
            }
            me->m_VsyncPending = false;
            me->m_FrameQueueLock.unlock();
        }
        else {
            // Let the VSync source wait in the context of our thread
            me->m_VsyncSource->waitForVsync();
        }

        if (me->m_Stopping) {
            break;
        }

        // §PERF-1113：週期改用微秒。整數毫秒在 144 Hz 得到 6 ms（實際 6.94）、240 Hz 得到 4 ms（實際 4.17），
        // 「來不及趕上這個 vblank」的區間因此比設計的 TIMER_SLACK_MS 多出將近 1 ms
        me->handleVsync(1000000 / me->m_DisplayFps);
    }

    me->m_VsyncThreadExited.store(true, std::memory_order_release);
    return 0;
}

int Pacer::renderThread(void* context)
{
    Pacer* me = reinterpret_cast<Pacer*>(context);

    if (SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Unable to set render thread to high priority: %s",
                    SDL_GetError());
    }

    while (!me->m_Stopping) {
        // Wait for the renderer to be ready for the next frame
        FreezeDiag::setRenderPhase(FreezeDiag::RP_WAIT_TO_RENDER);
        me->m_VsyncRenderer->waitToRender();

        // Acquire the frame queue lock to protect the queue and
        // the not empty condition
        me->m_FrameQueueLock.lock();

        // Wait for a frame to be ready to render
        FreezeDiag::setRenderPhase(FreezeDiag::RP_WAIT_QUEUE);
        while (!me->m_Stopping && me->m_RenderQueue.isEmpty()) {
            me->m_RenderQueueNotEmpty.wait(&me->m_FrameQueueLock);
        }

        if (me->m_Stopping) {
            // Exit this thread
            me->m_FrameQueueLock.unlock();
            break;
        }

        AVFrame* frame = me->m_RenderQueue.dequeue();
        FreezeDiag::s_RenderQueueDepth.store(me->m_RenderQueue.count(), std::memory_order_relaxed);
        me->m_FrameQueueLock.unlock();

        FreezeDiag::setRenderPhase(FreezeDiag::RP_RENDER);
        me->renderFrame(frame);
    }
    FreezeDiag::setRenderPhase(FreezeDiag::RP_IDLE);

    // Notify the renderer that it is being destroyed soon
    // NB: This must happen on the same thread that calls renderFrame().
    if (!me->m_SkipCleanupOnExit.load(std::memory_order_acquire)) {
        me->m_VsyncRenderer->cleanupRenderContext();
    }

    me->m_RenderThreadExited.store(true, std::memory_order_release);
    return 0;
}

void Pacer::enqueueFrameForRenderingAndUnlock(AVFrame *frame)
{
    frame->duration = (int64_t)LiGetMicroseconds();  // §PACER-DIAG：交到繪製佇列的時間（這個欄位沒有別人用）
    dropFrameForEnqueue(m_RenderQueue);
    m_RenderQueue.enqueue(frame);
    FreezeDiag::s_RenderQueueDepth.store(m_RenderQueue.count(), std::memory_order_relaxed);

    m_FrameQueueLock.unlock();

    if (m_RenderThread != nullptr) {
        m_RenderQueueNotEmpty.wakeOne();
    }
    else {
        SDL_Event event;

        // For main thread rendering, we'll push an event to trigger a callback
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_FRAME_READY;
        SDL_PushEvent(&event);
    }
}

// Called in an arbitrary thread by the IVsyncSource on V-sync
// or an event synchronized with V-sync
void Pacer::handleVsync(int timeUntilNextVsyncUs)
{
    // Make sure initialize() has been called
    SDL_assert(m_MaxVideoFps != 0);

    m_FrameQueueLock.lock();

    // If the queue length history entries are large, be strict
    // about dropping excess frames.
    int frameDropTarget = 1;

    // If we may get more frames per second than we can display, use
    // frame history to drop frames only if consistently above the
    // one queued frame mark.
    if (m_MaxVideoFps >= m_DisplayFps) {
        for (int queueHistoryEntry : std::as_const(m_PacingQueueHistory)) {
            if (queueHistoryEntry <= 1) {
                // Be lenient as long as the queue length
                // resolves before the end of frame history
                frameDropTarget = 3;
                break;
            }
        }

        // Keep a rolling 500 ms window of pacing queue history
        if (m_PacingQueueHistory.count() == m_DisplayFps / 2) {
            m_PacingQueueHistory.dequeue();
        }

        m_PacingQueueHistory.enqueue(m_PacingQueue.count());
    }

    // Catch up if we're several frames ahead
    while (m_PacingQueue.count() > frameDropTarget) {
        AVFrame* frame = m_PacingQueue.dequeue();

        // §REVIEW-1215 R061：pacerDroppedFrames 在 decoder.h 是 plain uint32_t，
        // 兩條執行緒的遞增都放在 m_FrameQueueLock 內序列化。
        {
            QMutexLocker ownerLock(&m_OwnerLock);
            if (m_VideoStats != nullptr) {
                m_VideoStats->pacerDroppedFrames++;
            }
        }
        // Drop the lock while we call av_frame_free()
        m_FrameQueueLock.unlock();
        av_frame_free(&frame);
        m_FrameQueueLock.lock();
    }

    {
        const int depth = m_PacingQueue.count();  // §PACER-DIAG
        (depth == 0 ? m_DiagVsEmpty : depth == 1 ? m_DiagVsOne : m_DiagVsMore).fetch_add(1, std::memory_order_relaxed);
    }

    if (m_PacingQueue.isEmpty()) {
        // Wait for a frame to arrive or for V-Sync to elapse. If V-Sync
        // elapses without a frame, just render the next image again.
        // §PERF-1113：等到「下一個 vblank 前 TIMER_SLACK_MS」為止，以微秒計算。slack 本身沒有改。
        const int slackUs = TIMER_SLACK_MS * 1000;
        const int waitUs = SDL_max(timeUntilNextVsyncUs, slackUs) - slackUs;
        // §REVIEW-1215 R061：條件變數可能虛假喚醒，醒來後要重查 PacingQueue 非空才能 dequeue。
        bool gotFrame = false;
        do {
#ifdef Q_OS_WIN32
            // Windows 的 QWaitCondition 只有毫秒精度，而且 QDeadlineTimer 換算成毫秒時是無條件進位（會吃掉最多 1 ms 的
            // slack）。這裡自己換算成毫秒、無條件捨去——和改成微秒之前在每個更新率都相同（複核 11-13：原本寫成
            // 「讓出 0.1 ms」會讓 144 Hz 多等 1 ms，留給繪製的時間從 2.9 ms 剩 1.9 ms）
            gotFrame = m_PacingQueueNotEmpty.wait(&m_FrameQueueLock, (unsigned long)(waitUs / 1000));
#else
            gotFrame = m_PacingQueueNotEmpty.wait(&m_FrameQueueLock,
                                                  QDeadlineTimer(std::chrono::microseconds(waitUs), Qt::PreciseTimer));
#endif
            if (m_Stopping) {
                m_FrameQueueLock.unlock();
                return;
            }
            if (!gotFrame) {
                if (m_PacingQueue.isEmpty()) {
                    m_FrameQueueLock.unlock();
                    return;
                }
                break;
            }
        } while (m_PacingQueue.isEmpty());

        m_DiagVsLate.fetch_add(1, std::memory_order_relaxed);  // §PACER-DIAG
    }

    if (m_Stopping) {
        m_FrameQueueLock.unlock();
        return;
    }
    // Place the first frame on the render queue
    enqueueFrameForRenderingAndUnlock(m_PacingQueue.dequeue());
}


void Pacer::setMaxVideoFps(int maxVideoFps)
{
    if (maxVideoFps > 0) {
        m_MaxVideoFps = maxVideoFps;
    }
}

bool Pacer::initialize(SDL_Window* window, int maxVideoFps, bool enablePacing)
{
    m_MaxVideoFps = maxVideoFps;
    m_Window = window;
    m_DisplayFps = StreamUtils::getDisplayRefreshRate(window);
    m_RendererAttributes = m_VsyncRenderer->getRendererAttributes();

    if (enablePacing) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame pacing: target %d Hz with %d FPS stream",
                    m_DisplayFps, maxVideoFps);

        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (!SDL_GetWindowWMInfo(window, &info)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_GetWindowWMInfo() failed: %s",
                         SDL_GetError());
            return false;
        }

        switch (info.subsystem) {
    #ifdef Q_OS_WIN32
        case SDL_SYSWM_WINDOWS:
            m_VsyncSource = new DxVsyncSource(this);
            break;
    #endif

    #if defined(SDL_VIDEO_DRIVER_WAYLAND) && defined(HAS_WAYLAND)
        case SDL_SYSWM_WAYLAND:
            m_VsyncSource = new WaylandVsyncSource(this);
            break;
    #endif

        default:
            // Platforms without a VsyncSource will just render frames
            // immediately like they used to.
            break;
        }

        SDL_assert(m_VsyncSource != nullptr || !(m_RendererAttributes & RENDERER_ATTRIBUTE_FORCE_PACING));

        if (m_VsyncSource != nullptr && !m_VsyncSource->initialize(window, m_DisplayFps)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Vsync source failed to initialize. Frame pacing will not be available!");
            delete m_VsyncSource;
            m_VsyncSource = nullptr;
        }
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame pacing disabled: target %d Hz with %d FPS stream",
                    m_DisplayFps, maxVideoFps);
    }

    if (m_VsyncSource != nullptr) {
        m_VsyncThreadExited.store(false, std::memory_order_relaxed);
        m_VsyncThread = SDL_CreateThread(Pacer::vsyncThread, "PacerVsync", this);
    }

    if (m_VsyncRenderer->isRenderThreadSupported()) {
        m_RenderThreadExited.store(false, std::memory_order_relaxed);
        m_RenderThread = SDL_CreateThread(Pacer::renderThread, "PacerRender", this);
    }

    return true;
}

void Pacer::signalVsync()
{
    // §REVIEW-1215 R061：在鎖內設定 pending 再 wakeOne，vsyncThread 醒來以 predicate 確認並清除。
    m_FrameQueueLock.lock();
    m_VsyncPending = true;
    m_VsyncSignalled.wakeOne();
    m_FrameQueueLock.unlock();
}

void Pacer::renderFrame(AVFrame* frame)
{
    // §FRUC-SESSION：D3D11／Vulkan 最小化時不呈現；這段時間的畫面不能算成已呈現或產生 recv→present 樣本。
    const bool minimized = m_Window != nullptr && (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) != 0;
    const IFFmpegRenderer::RendererType rendererType = m_VsyncRenderer->getRendererType();
    const bool rendererSkipsHidden = rendererType == IFFmpegRenderer::RendererType::D3D11VA ||
                                     rendererType == IFFmpegRenderer::RendererType::Vulkan;
    // 被別的視窗完全蓋住（D3D11）也一樣。看的是上一張的狀態，進出各差一張
    const bool hidden = minimized || m_VsyncRenderer->isPresentationHidden();
    const bool presented = PresentSkip::countsAsPresented(hidden, rendererSkipsHidden);

    // Count time spent in Pacer's queues
    uint64_t beforeRender = LiGetMicroseconds();
    if (presented) {
        QMutexLocker ownerLock(&m_OwnerLock);
        if (m_VideoStats != nullptr) {
            m_VideoStats->totalPacerTimeUs += (beforeRender - (uint64_t)frame->pkt_dts);
        }
    }

    // §PACER-DIAG（2026-11-11）：把「佇列」拆成兩段——等垂直同步交接（pace）、交接後等繪製執行緒（rend）——
    // 並記交接當下 pacing 佇列裡還剩幾張、這一張是不是「垂直同步到了才來」的（late＝佇列是空的、等到它才交）。
    if (presented) {
        const uint64_t handoff = (uint64_t)frame->duration;
        if (handoff >= (uint64_t)frame->pkt_dts && beforeRender >= handoff && m_DiagN < kDiagMax) {
            m_DiagPaceUs[m_DiagN] = (uint32_t)(handoff - (uint64_t)frame->pkt_dts);
            m_DiagRendUs[m_DiagN] = (uint32_t)(beforeRender - handoff);
            m_DiagN++;
        }
        // §VIEW-PHASE：同一筆 pace 樣本另存一份給 1 秒窗（PACER10 的 10 秒窗不動）
        if (handoff >= (uint64_t)frame->pkt_dts && beforeRender >= handoff && m_ViewPhaseN < kViewPhaseMax) {
            m_ViewPhaseUs[m_ViewPhaseN++] = (uint32_t)(handoff - (uint64_t)frame->pkt_dts);
            if (m_ViewPhaseWindowStartUs == 0) {
                m_ViewPhaseWindowStartUs = beforeRender;
            }
        }
        if (m_DiagStartUs == 0) {
            m_DiagStartUs = beforeRender;
        }
    }
    else {
        // 最小化不是節拍變差：這兩段不留樣本，還原後從乾淨的窗重新量
        m_DiagN = 0;
        m_DiagStartUs = beforeRender;
        m_ViewPhaseN = 0;
        m_ViewPhaseWindowStartUs = beforeRender;
    }

#ifdef Q_OS_WIN32
    // dev（--inject-render-stuck N）：第 N 張卡在繪製裡，整個行程只卡一次
    {
        static std::atomic<int> s_Drawn {0};
        static const int injectAt = StreamingPreferences::get(nullptr) ? StreamingPreferences::get(nullptr)->injectRenderStuckAt : 0;
        if (injectAt > 0 && s_Drawn.fetch_add(1) + 1 == injectAt) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RESCUE] (dev) injected: drawing frame %d hangs", injectAt);
            for (;;) {
                SDL_Delay(60000);
            }
        }
    }
#endif

    // Render it
    m_VsyncRenderer->renderFrame(frame);
    uint64_t afterRender = LiGetMicroseconds();

    // §DEC-ABANDON-EXIT：放生後萬一從卡住處醒來，立刻撤離，不再碰統計、回呼、佇列或 AVFrame
    if (m_SkipCleanupOnExit.load(std::memory_order_acquire)) {
        return;
    }

    uint32_t droppedSnapshot = 0;
    if (presented) {
        QMutexLocker ownerLock(&m_OwnerLock);
        if (m_VideoStats != nullptr) {
            m_VideoStats->totalRenderTimeUs += (afterRender - beforeRender);
        }
        if (onRendered) {
            onRendered(beforeRender, afterRender, frame);  // §VIPLE-2D-PERF
        }
        if (m_VideoStats != nullptr) {
            m_VideoStats->renderedFrames++;

            // VipleStream: Track FRUC interpolated frames.
            // §B2 2026-05-06 — TRIPLE 模式 1 server frame 推 2 張 interp，必須 +2
            // 才能讓 ffmpeg.cpp effectiveFps 算出正確「有效輸出幀率」.  接口
            // lastFrameInterpolatedCount() 預設行為兼容 DUAL (回傳 1).
            m_VideoStats->frucInterpolatedFrames += m_VsyncRenderer->lastFrameInterpolatedCount();
            droppedSnapshot = m_VideoStats->pacerDroppedFrames;
        }
    }

    // §PERF-1113：每 10 秒一次的彙總（240 次 snprintf、兩次排序、兩行 log）原本排在 renderFrame 之前，
    // 那一幀因此晚交 0.1～0.3 ms；搬到這一幀交出去之後。上面只留每幀兩筆樣本的記錄
    {
        if (beforeRender - m_DiagStartUs >= 10000000ull && m_DiagN > 0) {
            // §LOGHYG-PACER-SEQ：這一行一次約 1 KB，占外部報告一成以上的篇幅，而七成的視窗每一張都準時、看不出東西。
            // 只在這一窗有幀等超過一個來源幀間隔、或 Pacer 丟過幀時才印；下面的 PACER10 照舊每窗都印
            const int maxVideoFps = m_MaxVideoFps;
            const uint32_t frameUs = 1000000u / (uint32_t)(maxVideoFps > 0 ? maxVideoFps : 60);
            const bool dropped = droppedSnapshot > 0;
            if (dropped || std::any_of(m_DiagPaceUs, m_DiagPaceUs + m_DiagN, [frameUs](uint32_t us) { return us > frameUs; })) {
                // 這一窗最後 240 張的逐幀等待（0.1 ms 為單位），看多排的那一格怎麼來、怎麼走
                char seq[240 * 4 + 8];
                size_t o = 0;
                for (uint32_t i = m_DiagN > 240 ? m_DiagN - 240 : 0; i < m_DiagN && o + 5 < sizeof(seq); i++) {
                    // §REVIEW-1215 SV-R061：樣本 ≥ 1 秒（5 位數以上）時剩餘空間不夠，snprintf 截斷但回傳完整長度，
                    // o 會超過陣列、下面的 seq[o] = 0 寫到陣列外；截斷就丟掉這一筆並停止
                    const int n = snprintf(seq + o, sizeof(seq) - o, "%u ", (m_DiagPaceUs[i] + 50) / 100);
                    if (n < 0 || (size_t)n >= sizeof(seq) - o) {
                        break;
                    }
                    o += (size_t)n;
                }
                seq[o] = 0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PACER-SEQ] drops=%u %s", (unsigned)droppedSnapshot, seq);
            }
            // §PERF-R3（2026-11-26）：只用到 p05／p50／p95 三個順序統計量，不必整段排序。
            // 由小到大依序 nth_element，每次只處理上一個位置之後的區段（之後的元素都 >= 上一個），
            // 取到的值與完整排序後同一位置的值完全相同；O(n log n) → O(n)。這兩個陣列之後不再被讀
            auto selectQuantiles = [this](uint32_t* v) {
                const double ps[3] = { 0.05, 0.5, 0.95 };
                size_t from = 0;
                for (double p : ps) {
                    const size_t k = (size_t)(p * (m_DiagN - 1));
                    if (k >= from) {
                        std::nth_element(v + from, v + k, v + m_DiagN);
                        from = k + 1;
                    }
                }
            };
            selectQuantiles(m_DiagPaceUs);
            selectQuantiles(m_DiagRendUs);
            auto q = [this](const uint32_t* v, double p) { return v[(size_t)(p * (m_DiagN - 1))] / 1000.0; };
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PACER10] n=%u pace p05/p50/p95=%.2f/%.2f/%.2f ms rend p05/p50/p95=%.2f/%.2f/%.2f ms | at vsync: empty=%u one=%u more=%u late=%u | display=%d Hz stream=%d fps",
                        m_DiagN, q(m_DiagPaceUs, 0.05), q(m_DiagPaceUs, 0.5), q(m_DiagPaceUs, 0.95),
                        q(m_DiagRendUs, 0.05), q(m_DiagRendUs, 0.5), q(m_DiagRendUs, 0.95),
                        m_DiagVsEmpty.exchange(0), m_DiagVsOne.exchange(0), m_DiagVsMore.exchange(0), m_DiagVsLate.exchange(0),
                        m_DisplayFps, maxVideoFps);
            m_DiagN = 0;
            m_DiagStartUs = beforeRender;
        }
    }

    viewPhaseTick(beforeRender);  // §VIEW-PHASE：滿 1 秒才送，沒滿直接返回（不持有任何鎖）

    // Wait until after next frame to free this one to ensure the GPU
    // doesn't stall or read garbage if the backing buffer gets returned
    // to the pool and the decoder tries to write a new frame into it
    std::swap(frame, m_DeferredFreeFrame);
    av_frame_free(&frame);

    // Drop frames if we have too many queued up for a while
    m_FrameQueueLock.lock();

    int frameDropTarget;

    if (m_RendererAttributes & RENDERER_ATTRIBUTE_NO_BUFFERING) {
        // Renderers that don't buffer any frames but don't support waitToRender() need us to buffer
        // an extra frame to ensure they don't starve while waiting to present.
        frameDropTarget = 1;
    }
    else {
        frameDropTarget = 0;
        for (int queueHistoryEntry : std::as_const(m_RenderQueueHistory)) {
            if (queueHistoryEntry == 0) {
                // Be lenient as long as the queue length
                // resolves before the end of frame history
                frameDropTarget = 2;
                break;
            }
        }

        // Keep a rolling 500 ms window of render queue history
        // §FRUC-SESSION：用 while 與 >=，中途改成較低的幀率時多出來的紀錄才會丟掉（原本的 == 會永遠對不上、一直累積）
        const int maxVideoFps = m_MaxVideoFps;
        const int historyLimit = maxVideoFps >= 2 ? maxVideoFps / 2 : 1;
        while (m_RenderQueueHistory.count() >= historyLimit) {
            m_RenderQueueHistory.dequeue();
        }

        m_RenderQueueHistory.enqueue(m_RenderQueue.count());
    }

    // Catch up if we're several frames ahead
    while (m_RenderQueue.count() > frameDropTarget) {
        AVFrame* frame = m_RenderQueue.dequeue();

        // §REVIEW-1215 R061：與 handleVsync 相同，遞增放在 m_FrameQueueLock 內避免兩條執行緒同時寫同一欄位。
        {
            QMutexLocker ownerLock(&m_OwnerLock);
            if (m_VideoStats != nullptr) {
                m_VideoStats->pacerDroppedFrames++;
            }
        }
        // Drop the lock while we call av_frame_free()
        m_FrameQueueLock.unlock();
        av_frame_free(&frame);
        m_FrameQueueLock.lock();
    }
    FreezeDiag::s_RenderQueueDepth.store(m_RenderQueue.count(), std::memory_order_relaxed);

    m_FrameQueueLock.unlock();
}

void Pacer::dropFrameForEnqueue(QQueue<AVFrame*>& queue)
{
    SDL_assert(queue.size() <= MAX_QUEUED_FRAMES);
    // §REVIEW-1104：持鎖呼叫 av_frame_free 會占住 pool mutex；比照同檔另外兩處先解鎖，回來後重查佇列是否仍滿
    while (queue.size() >= MAX_QUEUED_FRAMES) {
        AVFrame* frame = queue.dequeue();
        // §REVIEW-1223 U1（上游 dd795e35）：這裡丟的也要算進丟幀數。寫法與另外兩處相同
        {
            QMutexLocker ownerLock(&m_OwnerLock);
            if (m_VideoStats != nullptr) {
                m_VideoStats->pacerDroppedFrames++;
            }
        }
        m_FrameQueueLock.unlock();
        av_frame_free(&frame);
        m_FrameQueueLock.lock();
    }
}

void Pacer::submitFrame(AVFrame* frame)
{
    // Make sure initialize() has been called
    SDL_assert(m_MaxVideoFps != 0);

    // Queue the frame and possibly wake up the render thread
    m_FrameQueueLock.lock();
    if (m_VsyncSource != nullptr) {
        dropFrameForEnqueue(m_PacingQueue);
        m_PacingQueue.enqueue(frame);
        m_FrameQueueLock.unlock();
        m_PacingQueueNotEmpty.wakeOne();
    }
    else {
        enqueueFrameForRenderingAndUnlock(frame);
    }
}

void Pacer::detachOwner()
{
    m_SkipCleanupOnExit.store(true, std::memory_order_release);
    QMutexLocker ownerLock(&m_OwnerLock);
    m_VideoStats = nullptr;
    onRendered = nullptr;
}

Pacer::AbandonStopResult Pacer::stopForAbandonedDecoder(int timeoutMs, bool skipQueueLock)
{
    AbandonStopResult res;
    detachOwner();
    m_Stopping.store(true, std::memory_order_release);

    // §DEC-ABANDON-EXIT：skipQueueLock 代表解碼執行緒卡在 submitFrame 裡可能握著佇列鎖，絕對不可鎖它
    if (!skipQueueLock && m_FrameQueueLock.tryLock(200)) {
        m_PacingQueueNotEmpty.wakeAll();
        m_VsyncSignalled.wakeAll();
        m_RenderQueueNotEmpty.wakeAll();
        m_FrameQueueLock.unlock();
    }

    if (!skipQueueLock && timeoutMs > 0) {
        int waited = 0;
        while (waited < timeoutMs) {
            const bool vsyncDone = (m_VsyncThread == nullptr) || m_VsyncThreadExited.load(std::memory_order_acquire);
            const bool renderDone = (m_RenderThread == nullptr) || m_RenderThreadExited.load(std::memory_order_acquire);
            if (vsyncDone && renderDone) {
                break;
            }
            SDL_Delay(10);
            waited += 10;
        }
    }

    if (m_VsyncThread != nullptr) {
        if (m_VsyncThreadExited.load(std::memory_order_acquire)) {
            SDL_WaitThread(m_VsyncThread, nullptr);
            m_VsyncThread = nullptr;
            delete m_VsyncSource;
            m_VsyncSource = nullptr;
        }
        else {
            SDL_DetachThread(m_VsyncThread);
            m_VsyncThread = nullptr;
            res.vsyncStopped = false;
        }
    }

    if (m_RenderThread != nullptr) {
        if (m_RenderThreadExited.load(std::memory_order_acquire)) {
            SDL_WaitThread(m_RenderThread, nullptr);
            m_RenderThread = nullptr;
        }
        else {
            SDL_DetachThread(m_RenderThread);
            m_RenderThread = nullptr;
            res.renderStopped = false;
        }
    }

    return res;
}

void Pacer::setViewPhaseEnabled(bool enabled)
{
    m_ViewPhaseEnabled.store(enabled, std::memory_order_relaxed);
}

// §VIEW-PHASE：每約 1 秒把 pacer 等待的 p05／p50 送給主機（主機據此微調擷取節拍）。
// 只在 pacer 真的等垂直同步（有 vsync 來源）、沒開補幀、螢幕與串流幀率差 1% 內時送啟用；
// 條件不成立送一次停用就停（主機會把微調平滑收回 0）。協商沒成立時整段不做；
// VR 與協商成功在建立 Pacer 時已先把關（params->viewPhase 與 !isVrSession()）。
void Pacer::viewPhaseTick(uint64_t nowUs)
{
    if (!m_ViewPhaseEnabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (m_ViewPhaseWindowStartUs == 0 || nowUs < m_ViewPhaseWindowStartUs ||
        nowUs - m_ViewPhaseWindowStartUs < 1000000) {
        return;
    }

    const int streamFps = m_MaxVideoFps.load(std::memory_order_relaxed);
    const int displayFps = m_DisplayFps;
    const uint32_t periodUs = displayFps > 0 ? (uint32_t)(1000000 / displayFps) : 0;
    const bool eligible = m_VsyncSource != nullptr && displayFps > 0 && streamFps > 0 &&
                          viewPhaseFpsWithin1Percent(displayFps, streamFps) &&
                          !m_VsyncRenderer->isFRUCActive() && m_ViewPhaseN >= 10;

    if (eligible) {
        // 與 PACER10 相同的選法（nth_element 依序取）；這一窗之後就丟棄，直接在陣列上選。
        const double ps[2] = { 0.05, 0.5 };
        size_t from = 0;
        for (double p : ps) {
            const size_t k = (size_t)(p * (m_ViewPhaseN - 1));
            if (k >= from) {
                std::nth_element(m_ViewPhaseUs + from, m_ViewPhaseUs + k, m_ViewPhaseUs + m_ViewPhaseN);
                from = k + 1;
            }
        }
        const uint32_t p05 = m_ViewPhaseUs[(size_t)(0.05 * (m_ViewPhaseN - 1))];
        const uint32_t p50 = m_ViewPhaseUs[(size_t)(0.5 * (m_ViewPhaseN - 1))];
        if (LiSendViewPhaseReport(true, ++m_ViewPhaseSeq, p05, p50, periodUs,
                                  (uint32_t)(streamFps * 100), (uint16_t)m_ViewPhaseN) == 0) {
            m_ViewPhaseLastSent = 1;
        }
    }
    else if (m_ViewPhaseLastSent != 0) {
        // 條件不成立只送一次停用；送不出去（重連中）不記，下一個窗再試。
        if (LiSendViewPhaseReport(false, ++m_ViewPhaseSeq, 0, 0, periodUs,
                                  streamFps > 0 ? (uint32_t)(streamFps * 100) : 0, 0) == 0) {
            m_ViewPhaseLastSent = 0;
        }
    }

    m_ViewPhaseN = 0;
    m_ViewPhaseWindowStartUs = nowUs;
}
