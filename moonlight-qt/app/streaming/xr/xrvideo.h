// VipleStream 2.0 §VR M3a X2 — XrVideo：把解碼幀畫進 XR 影像 quad（libplacebo 共用 XrContext 的 VkDevice）。
// 只在 HAVE_OPENXR 且 HAVE_LIBPLACEBO_VULKAN 時編譯。設計：vr_architecture.md §2.4（XrRenderer 與
// 共用碼、C20 測試實例）。
//
// 執行緒模型（X3 起）：
//   - init()／destroy()：XrContext 的 bring-up／destroyAll（XR frame thread 未跑或已 join）。
//     init 起一條「影像 render thread」，destroy 先停它再放資源。
//   - submit()：decoder／render thread（XrRenderer::renderFrame）——只把 av_frame_clone 放進
//     mailbox（latest wins）並喚醒影像 render thread，不碰 GPU。
//   - testMap()：decoder thread（XrRenderer::testRenderFrame，C20）——用獨立的 pl_tex 組在同一個
//     pl_gpu 上真的 map 一次再 unmap；pl_gpu 本身執行緒安全，pl_tex 各執行緒不共用。
//   - 影像 render thread：唯一使用 pl_renderer 與影像 swapchain 的執行緒。有新幀就
//     acquire→pl_vulkan_release_ex→pl_map_avframe_ex→pl_render_image→pl_vulkan_hold_ex→
//     pl_gpu_finish（GPU 確定做完才放掉解碼幀）→pl_unmap_avframe→xrReleaseSwapchainImage。
//     X2 把這串放在 XR frame thread 上，每新幀阻塞約 8 ms、開場 shader 編譯造成漏幀；X3 移出。
//   - current()／frameEnded()：XR frame thread——只讀「最後一次 release 的影像」（swapchain 保留
//     最後一幀，就是 XrContext 自有的最後一幀複本：decoder 因 RENDER_DEVICE_RESET 重建時 XrVideo
//     不動，XR thread 繼續重送）。解析度改變時舊 swapchain 先退休，等 XR thread 用新一代送出
//     xrEndFrame（frameEnded）後才銷毀，避免 layer 引用已銷毀的 swapchain。
//   - 鎖的順序（§VR-LATCH-RELATCH，2026-10-08）：XrContext::queueMutex() 與 m_SwMutex 原本從不巢狀持有。
//     Config::atomicPublish 開著時，影像 render thread 在 queueMutex 內 release 之後接著拿 m_SwMutex 發布
//     （queueMutex → m_SwMutex）——這是唯一的巢狀，而且只在影像 render thread。其他執行緒不可以持著 m_SwMutex
//     再去拿 queueMutex：XR frame thread 的 current()／peek()／frameEnded()／drainPublished() 都在 queue 鎖外呼叫。
//
// swapchain 格式：libplacebo 的 pl_fmt 沒有 sRGB 格式，所以
//   1. runtime 有 *_SRGB 且接受 MUTABLE_FORMAT：以對應的 UNORM 包裝，libplacebo 直接寫 sRGB 編碼值
//      （target transfer = sRGB），runtime 依 sRGB 解讀——8-bit 精度在感知空間；
//   2. 否則 RGBA16F：輸出線性光；
//   3. 否則 UNORM8：輸出線性光（OpenXR 把非 sRGB 格式當線性）。

#pragma once

#include "xrtimeline.h"
#include "xrsynthguard.h"  // §VR-SWAP-REUSE：SwapchainSet 裡的 SwapReuse（header-only，只用標準函式庫）
#include "xrswapring.h"    // §VR-SYNTH-SHARED：四條共用 swapchain 的 slot／切換判斷（header-only）
#include "xrcontext.h"
#include "xrflight.h"      // §VR-LATCH-FLIGHT：xrflight::GpuTyp（GPU 時間的典型值；header-only）
#include "xrlatchstats.h"  // §VR-LDIAG：xrlatch::Jitter（dev 的到達抖動注入）
#include "xrvideostats.h"  // §VR-XRLOOP／§VR-PASS：RenderDiag（10s video 行尾那幾欄）、PassStats（header-only）
#include "streaming/video/flatmvstore.h"  // §FLAT-SYNTH：FlatMv::FrameDecision
#include "xrflatsynth.h"   // §FLAT-SYNTH：向量與內容節奏（header-only）
#include "streaming/video/ffmpeg-renderers/plvk_common.h"  // §SF-DMABUF-CACHE：DrmTexCache
#include "streaming/vr/vrgamemv.h"  // §VR-GAME-MV：外部遊戲 MV 的環（vrgamemv::Frame）

#include <deque>
#include <QImage>
#include <QString>

#include <algorithm>

#include "xrbufferauto.h"  // §VR-BUFFER-AUTO
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Limelight.h>

#include "xrsynthguard.h"  // §VR-SYNTH-DUAL：SynthBlock、TimeHist（header-only，只用標準函式庫）

#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>

struct AVFrame;
struct AVBufferRef;
struct PyroWaveVkInterop;

class XrVideo
{
public:
    struct Config {
        QString dumpPath;          // dev：第 dumpAfterFrames 幀讀回存 PNG（最長邊 ≤ 1280）
        int dumpAfterFrames = 300;
        // §VR-HUD（dev，.shot）：另外把左眼那一半原尺寸交出去（影像 render thread 呼叫），XrContext 把「串流狀態」面板
        // 照位置投影上去存檔。空＝不做
        std::function<void(const QImage& leftEye, const QString& path)> shotLeftEye;
        // dev：第一幀進來 20 s 後丟掉接下來 testStallMs 毫秒的幀（驗 stale 1 s／5 s 轉換），0＝不用
        int testStallMs = 0;
        // M4a R4（PCVR）：沒有 0x81 render pose 的幀在 acquire 之前就丟掉。OpenXR layer 參照整個
        // swapchain、runtime 顯示最後 release 的影像，畫進去就回不去上一張有 pose 的影像；R1 讓
        // XR thread 看到「目前影像無 meta」→ 當成 no-video 送 loading quad，頭盔裡閃一幀（S1 真 driver
        // 每 10 s 約 2 次）。
        bool requireMeta = false;
        // §VR-SYNTH：合成中間格（只在 PCVR 半速串流時開）。swapchain 高度加倍，下半是合成影像
        bool synth = false;
        // §VR-SYNTH-AUTO（2026-12-05）：synth 只是起始值，場次中途可以用 setSynthWanted() 開關（自動半速時開、升回全速時關）。
        // 開著時 XrVideo 自己把互斥的幾樣（atomicPublish、notifyPublish、buffer、bufferAuto）關掉，關掉時還原成這裡給的值，
        // 所以這幾欄一律填「補幀關著時」要用的值。gameMv 則是「補幀開著時」用不用外部 MV
        bool synthAuto = false;
        // §VR-GAME-MV（M-MV2）：合成那一格改用遊戲自己的動態向量與深度（host 有送時），拿不到或不可信就
        // 原封不動退回 synthFlow 的區塊比對。只在 synth 開著時有意義；關著時整條路徑（含 ring 查詢）都不執行
        bool gameMv = false;
        // §VR-FRUC-SRV：只用 server 協力 MV／遊戲 MV，不退回本地光流 synthFlow（失敗或 auto-off 時保留 runtime ATW）
        bool synthServerOnly = false;
        // §VR-GAME-MV（M-MV3）：外部 MV 帶深度時，物體邊緣用深度決定跟前景還是背景走（false＝M-MV2 的位移大小判斷）
        bool gameMvDepth = true;
        // §VR-GAMEMV-HOLD：重送的舊遊戲幀沿用上一筆外部遊戲 MV 續推（--vr-game-mv-hold off 關掉，A/B 用）
        bool gameMvHold = true;
        // §VR-LDIAG（dev，--vr-test-jitter）：畫每一張串流影像之前照這個字串延後（xrlatch::Jitter 的格式），空字串＝不注入
        QString testJitter;
        // §VR-LATCH-RELATCH：xrReleaseSwapchainImage 與發布放進同一段 queue 鎖。frame thread 在 queue 鎖內看到
        // releaseNo() 變了，就保證 peek() 拿到的已經是新的那一張。關著（預設）時照舊：先 release、放掉 queue 鎖再發布。
        // 不可以和 synth 一起開——§VR-SYNTH 的第二次發布不在 queue 鎖內，這個保證對它不成立（建構子會把它關掉）
        bool atomicPublish = false;
        // §VR-LATCH-WAIT：每發布一張新影像就叫醒 waitNewerThan()（frame thread 在等這一格的影像）。要和 atomicPublish
        // 一起開；同樣不可以和 synth 一起開（建構子會把它關掉）
        bool notifyPublish = false;
        // §VR-LATCH-FLIGHT：(1) 一張影像的 GPU 工作都送出去之後、發布之前，標出「有一張在途」（flightInfo()）；
        // (2) 第一次發布（seq 會變的那一次）一律叫醒 waitNewerThan()；(3) 估 GPU 時間的典型值（gpuTypUs()）。
        // 和上面兩個不同，synth 開著時也作用，建構子不會把它關掉：frame thread 等的是第一次發布，§VR-SYNTH 的第二次
        // 發布不改 seq，waitNewerThan() 的條件不會被它滿足。也不需要 atomicPublish——等到的那一格 frame thread 是先看到
        // 新的快照才往下走，而 release 一定排在發布之前。關著（預設）時這三件事都不做
        bool flightNotify = false;
        // §VR-PASS（量測）：把 libplacebo 每個 pass 的 GPU 計時接出來，影像 render thread 每 60 秒印一行
        // [VIPLE-VR-PASS]。只給 PCVR 開（VR 的 tag 不可以出現在一般 session）
        bool passTimers = false;
        // §VR-UNWARP-MAX（dev，2026-11-10）：注視點還原後 swapchain 對解碼影像的放大倍率上限（outputSize）
        float unwarpMax = 2.0f;
        // §VR-UNWARP-YUV（2026-11-10）：還原直接讀 YUV 平面（預設開；--vr-unwarp-rgb 關掉，給 A/B 用）
        bool unwarpYuv = true;
        // §VR-FOVEA-LAYERS（2026-11-10）：周邊用解碼原尺寸的 projection、中央區另交 quad layer（預設開；--vr-fovea-single-layer 關）
        bool fovLayers = true;
        // §VR-BUFFER（2026-10-29）：頭盔端多緩衝幾格（0＝關、1）。開著時影像輪流畫進 kRing 條 swapchain，frame thread
        // 每格顯示「上次顯示的下一張」與「最新的前一張」之中較新的一張（不超過最新）：平常晚一格顯示，某一張晚到時
        // 直接顯示最新的（不重複），晚到的那張和下一張一起到時馬上回到晚一格（不跳）。OpenXR 的 layer 用的是 swapchain
        // 「最後 release 的那張」，所以要顯示較舊的影像只能讓它待在另一條 swapchain。不可以和 synth 一起開
        int buffer = 0;
        // §VR-BUFFER-AUTO（2026-11-04）：buffer 是上限；實際深度從 1 起跳，重複幀多就加到上限，長時間用不到再退回 1
        bool bufferAuto = false;
        // §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕（平面桌面）用主機向量補幀；每張真實影像的決定交給 onFlatDecision
        bool flatSynth = false;
        std::function<void(const FlatMv::FrameDecision&)> onFlatDecision;
    };

    // §VR-LDIAG：每發布一張新影像記一筆（§VR-SYNTH 的第二次發布沿用同一個 seq，不另記）。時刻都是 steady 時鐘的微秒
    struct PubRec {
        uint64_t seq;       // 發布序號（＝Current::seq）
        int64_t pts90;      // 這張影像的 pts：host 的 Present 時刻，90 kHz
        uint64_t arriveUs;  // 影像 render thread 開始處理的時刻
        uint64_t gpuEndUs;  // GPU 做完的時刻
        uint64_t pubUs;     // xrReleaseSwapchainImage 返回的時刻（之後 frame thread 才挑得到）
        uint64_t submitUs;  // §VR-XRLOOP：pl_vulkan_hold_ex 返回的時刻（這張影像的每一筆 GPU 工作都送出去了）
    };

    // XR frame thread 讀取的「目前可顯示影像」
    struct Current {
        XrSwapchainSubImage subImage;
        float aspect = 0.0f;
        uint64_t generation = 0;
        uint64_t lastDrawnUs = 0;  // steady clock；最近一次畫出新幀的時間
        uint64_t seq = 0;          // M4a R3：發布序號（每畫出一張新影像 +1）
        uint32_t renderUs = 0;     // M4a R3：這張影像的 map＋render＋等 GPU 時間
        // M4a R1（PCVR）：這張影像的 0x81 render pose（FFmpegVideoDecoder 以 pts 查到後放進
        // VrRenderMetaRing，render 時以 frame->pts 取回）。hasMeta=false＝沒有 meta（β 或非 VR session）。
        bool hasMeta = false;
        VIPLE_VR_FRAME_META meta = {};
        // 2026-10-05（§VR 錯配計數）：這張影像 xrReleaseSwapchainImage 後的 release 序號
        uint64_t releaseNo = 0;
        // §VR-LATCH-WAIT：這張影像發布的時刻（steady 時鐘，µs；和 PubRec::pubUs 是同一個值）
        uint64_t publishedUs = 0;
        // §VR-MTP-SPLIT：這張影像解碼完成的時刻（steady µs；0＝沒有登記）。只用來拆 MTP，不影響呈現
        uint64_t decodedUs = 0;
        // §VR-RATE-CAUSE-HOST：到這張影像為止，host 累計少出了幾個顯示格（xrrate::HostCadence；32 bit 會繞回，只拿來相減）。
        // frame thread 用「這一張 − 上一張顯示的」當這一段重複裡 host 的份量
        uint32_t hostGapCum = 0;
        // §VR-SYNTH：這張 swapchain 影像的下半有合成影像時，它的範圍與姿態（current() 視情況換進 subImage／meta）
        bool hasSynth = false;
        XrRect2Di synthRect = {};
        VIPLE_VR_FRAME_META synthMeta = {};
        bool synthShown = false;  // current() 這次回傳的是合成那一格
        // §VR-SYNTH-SHARED：補出來的那一格在另一條 swapchain（普通高度，和真的同一組四條輪流）。
        // synthRect 是那條上的一格範圍（offset 0）；下面三個是 current() 回傳合成格時要換成的身分。
        XrSwapchain synthSwapchain = XR_NULL_HANDLE;
        uint64_t synthGeneration = 0;
        uint64_t synthReleaseNo = 0;
        int synthSlot = -1;
        // §VR-MODES：這一張已經顯示過、這次卻沒有合成的那一格可以回傳時，原因（xrsynth::NoSynth；其他情況＝0）
        uint8_t noSynthWhy = 0;
        // §VR-SYNTH-TIMELINE：內容時刻（顯示格；kNone＝不能用）與往前推了幾格（0＝真的那一張）
        int64_t at = xrtl::kNone;
        int step = 0;
        int slot = -1;            // §VR-BUFFER／§VR-SYNTH-RING：畫在第幾條 swapchain（-1＝沒有輪流）
        // §VR-BUFFER：給 host 節拍用的那一張（＝最新發布的）。開緩衝時顯示的是較舊的一張，LATCH 的 slack 要照
        // 「最新的那一張到得多早」算，host 的節拍才和沒開緩衝時一樣（照顯示的那張算會早一整格，host 會把出圖越調越晚，
        // 最後新影像剛好在挑選前才到、緩衝被吃光——10-29 nb1 實測後半場 lag0 100%）。current() 填；沒開緩衝時同 seq／lastDrawnUs
        uint64_t fbSeq = 0;
        uint64_t fbDrawnUs = 0;
        // §VR-LATCH-ONTIME：這張影像的 host 幀號（0x81 的 frameIndex；0＝拿不到）與 fbSeq 那一張的。LATCH 帶給 host
        uint32_t hostFrame = 0;
        uint32_t fbHostFrame = 0;
        // §VR-FOVEA-LAYERS（2026-11-10）：swapchain 下方另有兩眼的中央高密度區。insetRect＝兩眼各自在 swapchain 上的
        // 範圍；insetOut＝它蓋住的那一塊在每眼影像裡的範圍（正規化 x0, y0, x1, y1，y 由上往下）。frame thread 依這些放
        // 兩個 quad layer 蓋在 projection 上。來源有兩種：分段曲線裡 1:1 的那一塊（§VR-FOVEA-INSET），或
        // §VR-FOVEA-TILES 的注視點那塊（跟著視線移，位置逐幀由 host 帶來）
        bool hasInset = false;
        XrRect2Di insetRect[2] = {};
        float insetOut[2][4] = {};
    };

    // 2026-10-05：目前最後一次 xrReleaseSwapchainImage 的序號（呼叫端持 XrContext::queueMutex() 讀，與 release 互斥）。
    // runtime 在 xrEndFrame 用的是「最後 release 的影像」；它跟 current() 拿到的 releaseNo 不同，就代表 projection 用的
    // render pose 屬於前一張影像（錯配一幀）。
    uint64_t releaseNo() const
    {
        return m_ReleaseNo.load(std::memory_order_relaxed);
    }
    // §VR-BUFFER：cur 那條 swapchain 最後一次 release 的序號（沒開緩衝時同 releaseNo()）。錯配計數要比的是
    // xrEndFrame 會用的那張——開緩衝時顯示的不是最新的一張，比全域的序號會一直不相等
    uint64_t releaseNoFor(const Current& cur) const;
    // §VR-BUFFER-REFILL：開了緩衝時回傳 true 與累計的挑選結果（顯示「最新的前一張」／「最新的一張」的次數，不歸零）；
    // 沒開緩衝回 false。XR frame thread 每秒放進 CLIENT_TIMING 帶給 host
    bool bufferTotals(uint32_t* lag1, uint32_t* lag0) const;
    // §VR-RATE-AUTO：host 改了「每幾張送一張」（main thread 收到 S2C_RATE 時設）
    void setStreamDiv(int div) { m_StreamDiv.store(div >= 2 ? 2 : 1, std::memory_order_relaxed); }
    // §VR-SYNTH-AUTO（任何執行緒）：要不要補出中間那一格。只記下要求；影像 render thread 在下一張影像開始之前套用
    //（換 swapchain 的配置：補幀＝一條兩倍高的；不補＝原本的高度、照 buffer 的條數）。沒有 Config::synthAuto 也可以呼叫：
    // 開場選了「半速並補幀」、量到更新率才發現半速不成立時，Session 用它把補幀關掉
    void setSynthWanted(bool on) { m_SynthWant.store(on, std::memory_order_release); }
    // 補幀的配置還在用，或已經要求、還沒套用（XR frame thread 每格讀）。true 的期間 frame thread 不可以用
    // §VR-LATCH-RELATCH 與 §VR-LATCH-WAIT：補幀的配置下 atomicPublish／notifyPublish 是關的。
    // 要求是 frame thread 自己設的（setSynthWanted(true) 之後這裡馬上是 true）；關掉時要等 render thread 真的換回去才變 false
    bool synthBusy() const
    {
        return m_SynthWant.load(std::memory_order_acquire) || m_SynthOn.load(std::memory_order_acquire);
    }
    // 補幀的配置是不是正在用（log 用）
    bool synthOn() const { return m_SynthOn.load(std::memory_order_acquire); }
    // §VR-SYNTH-DUAL（任何執行緒）：這一場現在能不能補幀，不能的話是什麼原因（影像 render thread 每一張影像算一次，補幀關著也算）。
    // 只有某一張的原因（右眼不在）不放進來
    xrsynth::SynthBlock synthBlock() const { return static_cast<xrsynth::SynthBlock>(m_SynthBlock.load(std::memory_order_relaxed)); }
    // 一卡一眼、指定「只用主機的向量」而主機沒有同意送（main thread 在 /launch 之後設）。單顯卡的場次不看這個
    void setHostVectorsMissing(bool missing) { m_HostVectorsMissing.store(missing, std::memory_order_relaxed); }
    // §VR-SYNTH-LOADGUARD（XR frame thread）：補幀的負擔太重、暫時不補（xrrate::SynthLoadGuard 決定）
    void setSynthLoadOff(bool off) { m_SynthLoadOff.store(off, std::memory_order_relaxed); }
    // §VR-SYNTH-SLOTS（XR frame thread，每個統計視窗一次）：補幀那一批的時間、右眼不在而沒補的張數，拿走後歸零
    xrsynth::TimeHist::Summary takeSynthTimes() { return m_SynthTimes.take(); }
    uint32_t takeSynthRightMissing() { return m_SynthRightMissing.exchange(0, std::memory_order_relaxed); }
    // §VR-FRUC-SRV-COMPAT（2026-12-03）：host 有沒有同意送協力向量（main thread 在 /launch 回應之後設）。auto 模式下
    // host 沒同意（v2.0.338、沒有向量的 host、host 關掉這個功能、沒有多連線）時整場都不會有向量，「只用 server 向量」
    // 會變成完全沒有補幀，所以這時照舊允許本地補幀。預設 true＝還不知道時維持「只用 server 向量」。
    // 呼叫過之後（＝auto 模式）還要真的收過 host 的向量才「只用 server 向量」：host 同意了、但向量送不到的連線
    // （例如在外面不走 VPN、沒有多連線可走）整場收不到任何一筆，這時也要照舊允許本地補幀。
    void setServerMvAgreed(bool agreed)
    {
        m_SrvMvAgreed.store(agreed, std::memory_order_relaxed);
        m_SrvMvNeedsHit.store(true, std::memory_order_relaxed);
    }
    // §VR-RATE-CAUSE-HOST：顯示週期（µs；frame thread 每格設）。影像 render thread 用它把兩張影像的 Present 間隔換成格數；
    // 還沒設（0）之前不會有任何一格算成 host
    void setRatePeriodUs(uint32_t periodUs) { m_RatePeriodUs.store(periodUs, std::memory_order_relaxed); }
    // §VR-MODES（2026-12-05）：自動緩衝的深度上限（格；0＝照設定）。緩衝的格數是照開場的顯示週期定的（144 Hz 兩格＝13.9 ms）；
    // 自動更新率階梯把面板降到 90／72 Hz 之後同樣兩格就是 22／28 ms，內容年齡白白多出一格（12-05 實測 72 Hz：兩格 112 ms、
    // 一格 92 ms，重複格每 10 秒 3 → 14）。frame thread 每格設，只對自動緩衝（bufferAuto）有作用
    void setBufferDepthCap(int cap) { m_BufCap.store(cap, std::memory_order_relaxed); }
    // 幀號連號／不連號的組數（累計；log 用——不連號的比例很高＝幀號拿不到或不可信）
    void hostFrameNoStats(uint32_t* pairs, uint32_t* breaks) const
    {
        *pairs = m_HostFnPairs.load(std::memory_order_relaxed);
        *breaks = m_HostFnBreaks.load(std::memory_order_relaxed);
    }
#ifdef Q_OS_ANDROID
    // P1 統計視窗：自上次讀取以來送到 XrVideo 的解碼幀數與完成 AHB Vulkan 匯入的幀數
    void takeQuestStats(uint64_t* decoded, uint64_t* imported);
#endif

    XrVideo(XrContext* ctx, const Config& config);
    ~XrVideo();

    XrVideo(const XrVideo&) = delete;
    XrVideo& operator=(const XrVideo&) = delete;

    bool init(QString* error);
    // §XR-EXIT-ORDER：收尾拆兩步。先有期限地停 render thread（不等顯示卡、不釋放資源）；回 false 表示期限內
    // 停不下來，thread 已 detach，呼叫端必須把這個物件留著（不可 releaseResources／delete）。
    // 回 true 後才可呼叫 releaseResources()；destroy() 是一次做完的舊入口（init 失敗與解構子用）。
    bool stopRenderThread(uint64_t timeoutNs);
    bool renderThreadDetached() const { return m_RenderDetached.load(std::memory_order_acquire); }
    // 可重入；呼叫時 render thread 必須已停。gpuWedged＝XrContext 判定 GPU 工作等不到結果（runtime 串流中
    // 死掉）：跳過所有會等 GPU 的呼叫（pl_gpu_finish、pl_tex_destroy、pl_vulkan_destroy），刻意洩漏
    void releaseResources(bool gpuWedged = false);
    void destroy(bool gpuWedged = false);

    // 影像路徑是否可用（XrRenderer 的 SW 格式測試 map 失敗時標成不可用，之後的 decoder 嘗試改走平面）
    bool usable() const { return m_Usable.load(std::memory_order_acquire); }
    // §FLAT-SYNTH：這一場開了 flatSynth，而且補幀沒有失敗過（任何執行緒）
    bool flatSynthAvailable() const
    {
        return m_Config.flatSynth && !m_SynthFailed.load(std::memory_order_relaxed) &&
               !m_SynthUnavailable.load(std::memory_order_relaxed);
    }
    // §FLAT-SYNTH：使用者暫停補幀（快速鍵；XrRenderer::toggleFRUC）。任何執行緒；下一張 evaluateFrame 會看到
    bool flatUserPaused() const { return m_FlatUserPaused.load(std::memory_order_relaxed); }
    void setFlatUserPaused(bool paused) { m_FlatUserPaused.store(paused, std::memory_order_relaxed); }
    bool toggleFlatUserPaused()
    {
        const bool paused = !m_FlatUserPaused.load(std::memory_order_relaxed);
        m_FlatUserPaused.store(paused, std::memory_order_relaxed);
        return paused;
    }
    // §VR-RATE-CAUSE（2026-11-09）：解出來、交給這裡之後還沒發布的影格，最早那一張已經等了多久（µs，0＝沒有在等的）。
    // XR frame thread 在「預期外的重複格」讀：等超過一個顯示格＝頭盔端（轉換／算圖）跟不上，不是網路晚到
    uint64_t waitingAgeUs() const;
    void markUnusable(const char* why);

    pl_gpu gpu() const;

    // §PERF-1113（XR frame thread）：runtime 持續回報 shouldRender＝false（頭盔拿下、畫面沒在顯示）時設 true。
    // 設了之後影像 render thread 每 kIdleTakeIntervalUs 才從 mailbox 取一張來畫（原本每張都轉換、等 GPU、release，
    // 但沒有任何一格會引用它）；其餘的照舊留在 mailbox 被更新的蓋掉。解碼與 submit 完全不變（參考鏈不受影響），
    // mailbox 裡永遠是最新的一張；設回 false 時馬上叫醒 render thread 把它畫出來。保留低頻率的更新是為了恢復
    // 顯示的那一格手上的影像還夠新（PCVR 超過 500 ms 會變暗、2 s 會換成載入畫面）
    void setDisplayIdle(bool idle);
    // §VR-BUFFER-SHED（XR frame thread）：暫停送畫面（shouldRender＝false、殼層顯示等）時 current() 不會跑，
    // 把數到一半的「多排一張」視窗清掉；恢復後第一格才不會拿暫停前累積的比例觸發跳張
    void resetBufferShed();

    // decoder／render thread
    void submit(const AVFrame* frame);
    bool testMap(const AVFrame* frame);
    // §PYROWAVE-XR-ZC（decoder 初始化時呼叫）：讓 PyroWave 直接解碼進 XR 的 VkDevice 所需的共用資訊。第一次呼叫時
    // 在這個 device 上建 FFmpeg Vulkan device context（之後重用，XrVideo 銷毀時釋放）；XrContext 不是 pyroWaveReady
    // 或建立失敗時回 false，呼叫端走拷貝版
    bool pyroWaveInterop(PyroWaveVkInterop* out);

    // XR frame thread：有可顯示的影像（至少 release 過一次）就回 true。predNs／periodNs＝這一格的預測顯示時刻與顯示週期
    //（§VR-SYNTH-TIMELINE 數格子用；只看相鄰兩格的差，什麼時鐘都可以）
    bool current(Current* out, int64_t predNs = 0, int64_t periodNs = 0);
    // §VR-LATCH-RELATCH（XR frame thread）：current() 的無副作用版——只看目前發布的是哪一張，不算成「顯示過一次」
    // （不動 §VR-SYNTH 的輪替，回傳的一律是真的那一半）。不可以持著 queueMutex 呼叫
    bool peek(Current* out);
    // §VR-SYNTH-RACE（XR frame thread）：同 peek()，但先等「發布的快照」跟上最後一次 release（補幀時 release 與發布不在
    // 同一段鎖內，中間有幾微秒）；最多等 maxWaitUs 微秒，等不到就回當下的快照。不可以持著 queueMutex 呼叫
    // §VR-SYNTH-RING：slot ≥ 0＝看那一條 swapchain 最後發布的那一張（補幀輪流兩條時，錯配一定是 cur 那一條又 release 了；
    // 最新的一張可能在另一條）。*timedOut（可為 nullptr）＝等到期限都沒跟上（量測 guardStale 用）
    bool peekSettled(Current* out, uint32_t maxWaitUs, bool* timedOut = nullptr, int slot = -1);
    // §VR-SYNTH-RACE（XR frame thread）：seq 這一張已經以「真的那一半」顯示過一次（送出前才換成它的那一格）——
    // 下一格輪到它補出來的那一半。seq 不是目前發布的那一張就不動
    void markFirstShown(uint64_t seq);
    // §VR-LATCH-WAIT（XR frame thread）：目前發布的是哪一張、什麼時候發布的；還沒有影像回 false
    bool latest(uint64_t* seq, uint64_t* pubUs);
    // §VR-LATCH-WAIT（XR frame thread）：等到發布的影像不是 seq 這一張，或到了 deadlineUs（steady 時鐘，µs）。
    // true＝有新的一張。等的時候不持鎖；呼叫時不可以持 queueMutex（影像 render thread 要它才 release 得出去）。
    // 要 Config::notifyPublish 或 Config::flightNotify 才會被叫醒（否則只會等到逾時）。等不到的那一次多久才返回，
    // 取決於條件變數逾時的精度：Linux 預期數十微秒；Windows 是毫秒級，所以 XrContext 在 Windows 上不用它
    // （pcvrLatchWaitSupported）
    bool waitNewerThan(uint64_t seq, uint64_t deadlineUs);
    // §VR-LATCH-FLIGHT（XR frame thread）：目前發布的是哪一張（還沒有發布過＝0）、有沒有一張已經送進 GPU 還沒發布
    // （flightSeq＝它發布之後的序號，0＝沒有）、它送出的時刻（steady 時鐘，µs；flightSeq 是 0 時沒有意義）。
    // 沒有副作用（不算成「顯示過一次」）。要 Config::flightNotify，否則 flightSeq 恆為 0。不可以持著 queueMutex 呼叫
    void flightInfo(uint64_t* latestSeq, uint64_t* flightSeq, uint64_t* flightSubmitUs);
    // §VR-LATCH-FLIGHT（任何執行緒）：一張影像的 GPU 工作「送出 → 做完」的典型時間（µs），見 xrflight::GpuTyp。
    // 只有 Config::flightNotify 開著才會更新，否則一直是起始值
    uint32_t gpuTypUs() const { return m_GpuTypUs.load(std::memory_order_relaxed); }
    // XR frame thread：xrEndFrame 已送出引用 generation 這一代 swapchain 的 layer
    // §VR-SYNTH-RING（量測）：relNo＝送出時 runtime 會用的那一張的 release 序號（queue 鎖內讀的 releaseNoFor）、lower＝顯示的是
    // 補出的那一半；relNo＝0 不記（只給 reuseReal 用）
    void frameEnded(uint64_t generation, uint64_t relNo = 0, bool lower = false);
    // §VR-LDIAG（XR frame thread）：依序抄出序號大於 afterSeq、而且在 notAfterUs 之前（含）發布的紀錄，最多 max 筆；
    // 回傳筆數。只保留最近 64 筆，更舊的抄不到
    size_t drainPublished(uint64_t afterSeq, uint64_t notAfterUs, PubRec* out, size_t max);
    // §VR-SYNTH：一隻眼的水平／垂直視角（左右、上下兩個 tan 的和）；用來把頭部轉動換算成影像位移（XR thread 每幀設）
    void setEyeFovTan(float tanW, float tanH)
    {
        m_FovTanW.store(tanW, std::memory_order_relaxed);
        m_FovTanH.store(tanH, std::memory_order_relaxed);
    }
    // §VR-FOVEA：a＝正前方的斜率（1＝關）、cxL／cxR、cyL／cyR＝正前方在左右眼影像裡的位置（0–1，y 從上緣算）。
    // 兩眼的上下視角可以不同（Steam Frame 就是），host 是每眼照自己的中心壓縮的，所以垂直中心也要每眼各給一個。
    // XR thread 每幀設
    // §VR-FOVEA-INSET：u0 > 0＝分段曲線（中央段在編碼影像裡的範圍），0＝三次曲線
    // §REVIEW-1111（第二輪）：這幾個欄位是一組。寫的時候把 m_ParamSeq 變成奇數、寫完變回偶數；讀的那一邊
    // （loadFoveation／tilesFor）看到奇數或前後序號不同就重讀，不會拿到新舊各半的一組。只有 XR thread 會寫。
    void setFoveation(float a, float cxL, float cxR, float cyL, float cyR, float u0 = 0.0f)
    {
        // §PERF-1113：這一組值整場幾乎不變，但 XR thread 每格都設。值沒變就不寫——不必每格推兩次序號，
        // 讀的那一邊也不會剛好撞到「正在寫」而重讀。只有 XR thread 會寫，所以先比再寫沒有競爭
        if (m_FvA.load(std::memory_order_relaxed) == a && m_FvCxL.load(std::memory_order_relaxed) == cxL &&
            m_FvCxR.load(std::memory_order_relaxed) == cxR && m_FvCyL.load(std::memory_order_relaxed) == cyL &&
            m_FvCyR.load(std::memory_order_relaxed) == cyR && m_FvU0.load(std::memory_order_relaxed) == u0) {
            return;
        }
        m_ParamSeq.fetch_add(1);
        m_FvU0.store(u0, std::memory_order_relaxed);
        m_FvCxL.store(cxL, std::memory_order_relaxed);
        m_FvCxR.store(cxR, std::memory_order_relaxed);
        m_FvCyL.store(cyL, std::memory_order_relaxed);
        m_FvCyR.store(cyR, std::memory_order_relaxed);
        m_FvA.store(a, std::memory_order_relaxed);
        m_ParamSeq.fetch_add(1);
    }
    // §VR-FOVEA-TILES（2026-11-10）：server 協商出「每眼兩塊影像」時的每塊尺寸與每眼算圖尺寸（tw＝0＝沒有分塊）。
    // 解碼出來的畫面是 (2·tw)×(2·th)：上排左右眼的全視野、下排左右眼的注視點裁切。XR thread 每幀設
    void setTiles(int tw, int th, int rw, int rh)
    {
        // §PERF-1113：同 setFoveation，值沒變就不寫
        if (m_TileW.load(std::memory_order_relaxed) == tw && m_TileH.load(std::memory_order_relaxed) == th &&
            m_TileRW.load(std::memory_order_relaxed) == rw && m_TileRH.load(std::memory_order_relaxed) == rh) {
            return;
        }
        m_ParamSeq.fetch_add(1);
        m_TileH.store(th, std::memory_order_relaxed);
        m_TileRW.store(rw, std::memory_order_relaxed);
        m_TileRH.store(rh, std::memory_order_relaxed);
        m_TileW.store(tw, std::memory_order_relaxed);
        m_ParamSeq.fetch_add(1);
    }
    // §VR-XRLOOP（量測）：顯示格點——任何一格的預測顯示時刻（steady 時鐘，µs）與顯示週期（µs）。影像 render thread
    // 拿它把送出／GPU 做完的時刻換成相位，只進統計。PCVR 的 XR frame thread 每格設；periodUs＝0＝這一格沒有格點
    // （預測顯示時刻換算不出來），那時發布的影像不記相位。
    // 相位只看格點對週期的餘數，所以兩個值併成一個 atomic（高 32 bit＝週期、低 32 bit＝格點對週期的餘數）：影像
    // render thread 讀到的一定是同一次設定的一對
    void setDisplayGrid(uint64_t gridUs, uint32_t periodUs)
    {
        const uint64_t packed = periodUs == 0 ? static_cast<uint64_t>(0) : ((static_cast<uint64_t>(periodUs) << 32) | (gridUs % periodUs));
        m_Grid.store(packed, std::memory_order_relaxed);
    }
    // ── §VR-PLAYER（V2，180°／360°）──
    // 任何執行緒：開著時影像 render thread 不畫進影像 swapchain，改畫進自己的全景材質（兩張輪流）；XR frame thread
    // 每一格用 renderImmersive() 依兩眼這一格的姿態從它畫出投影影像（頭轉到哪裡就畫哪裡）
    void setImmersive(bool on)
    {
        m_Immersive.store(on, std::memory_order_release);
        if (!on) {
            // §REVIEW-1119：切回平面不清這個索引的話，下一次開全景、新的一幀還沒畫完，
            // immersiveReady() 仍為真，頭盔會先顯示上一部全景的最後一幀。
            std::lock_guard<std::mutex> lk(m_EquiMutex);
            m_EquiReady = -1;
        }
    }
    // 至少有一張全景影像
    bool immersiveReady();
    // XR frame thread：proj 1＝180°、2＝360°、3＝360° 等角立方體（EAC）；stereo 0 單眼、1 左右、2 上下；yawRad＝內容正前方的朝向（LOCAL 空間，
    // 置中時的頭部水平朝向）；eyeOffsetRad＝每一眼再往外轉多少（左眼 +、右眼 −；正值景物往遠處退）；views＝這一格
    // xrLocateViews（LOCAL 空間）的結果；eyeW×eyeH＝每眼的像素。成功時 out[0..1]
    // 是兩眼在投影 swapchain 裡的範圍（同一個 swapchain，左右各半）。projection layer 的 pose／fov 要用同一組 views
    bool renderImmersive(XrSession session, const XrView views[2], int proj, int stereo, float yawRad, float eyeOffsetRad, int eyeW,
                         int eyeH, XrSwapchainSubImage out[2]);

    // 暖機：XrContext bring-up 後、第一幀之前可呼叫（目前由 render thread 在第一幀自行處理）
    void setSession(XrSession session);

    // 10 s 統計（XrContext::maybeLogStats 呼叫）。§VR-LOGASYNC：同一行拆兩半——呼叫時（frame thread）只把視窗資料
    // 整包換出來並歸零，排序與組字串在回傳的函式裡做
    // （可以在別的執行緒呼叫、只能呼叫一次；不碰 XrVideo 本身，XrVideo 先銷毀也沒關係）
    std::function<std::string()> takeStatsDeferred();

private:
    enum class TargetMode { None, SrgbMutable, Float16Linear, Unorm8Linear };

    struct SwapchainSet {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        int width = 0;
        int height = 0;
        std::vector<pl_tex> wrapped;
        uint64_t generation = 0;
        // §REVIEW-1119：acquire 成功但 wait 還沒回到 XR_SUCCESS 的影像索引，-1＝沒有。
        // 留著讓下一張繼續等同一張；再 acquire 會拿到新索引，wait 卻等舊的那張，寫入和 release 就錯位。
        int pendingWait = -1;
        // §VR-SWAP-REUSE：每張影像最後一次可能被 xrEndFrame 引用的時刻（影像 render thread 專用；規則見 xrsynthguard.h）
        xrsynth::SwapReuse reuse;
    };

    bool ensureSwapchain(XrSession session, int width, int height);
    // §VR-SYNTH-SHARED：暫時把 m_Sw 換成 m_RingSets[slot] 再呼叫 ensureSwapchain，確保補幀那條也建好／換對尺寸
    bool ensureRingSlot(XrSession session, int slot, int width, int height);
    // §VR-SYNTH-SHARED：全速 ↔ 半速補幀時，真的高度會不會因注視點圖層而不同（不同就維持舊的重建路徑）
    bool synthGeometryStable() const;
    void noteSwitchDropped();  // 切換視窗內丟掉一張影格（m_SwitchStats，m_StatsMutex）
    void destroySwapchainSet(SwapchainSet& s);
    void destroyAllSwapchains();
    // §VR-SYNTH-AUTO：把 m_Config 換成補幀開／關的那一組（synth 與它互斥的幾欄）。建構子與 init 直接呼叫（還沒有別的
    // 執行緒）；之後只有 applySynthMode 在 m_StatsMutex＋m_SwMutex 內呼叫
    void setSynthConfig(bool on);
    // §VR-SYNTH-AUTO（影像 render thread，兩張影像之間）：m_SynthWant 和目前的配置不同就換。swapchain 全部退休
    //（兩種配置的高度、條數不同），下一張影像照新的配置重建；frame thread 手上那一張留到它用新的一代送出 xrEndFrame
    // 之後才銷毀，中間不會沒有畫面（同解析度改變的做法）
    void applySynthMode();
    // 呼叫端持 m_StatsMutex 與 m_SwMutex。空的那一組不動
    void retireSetLocked(SwapchainSet& s);
    // useCache：DRM_PRIME 走 dmabuf 匯入快取（只有影像 render thread 可以用）
    // right＝§VR-DUAL-EYE 的右眼那一張（用它自己的匯入快取／目標資源組）
    bool mapFrame(const AVFrame* frame, pl_frame* out, pl_tex* texSet, bool useCache, bool right = false);
    // 把解碼幀轉換後畫進 target（pl_render_image）。§VR-DUAL-EYE 時 mapped 只有左眼，這裡把左右眼各畫進 target 的一半
    bool drawVideo(const pl_frame* mapped, const pl_frame* target);
    bool renderSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                     bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool* synthOk,
                     VIPLE_VR_FRAME_META* synthMeta, int holdN = 0, pl_tex realTarget = nullptr);
    // §FLAT-SYNTH：平面桌面的補幀（主機 FlatMv 向量；mono shader）；和 renderSynth 共用 swapchain 與時間軸
    bool renderFlatSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                         bool* synthOk, VIPLE_VR_FRAME_META* synthMeta);
    // §FLAT-SYNTH：真實影像開頭（renderNewFrame 最早、任何提早返回之前）：取向量、評決定、設定本張插補狀態
    void flatBeginRealFrame(uint64_t t0, int64_t pts90, uint32_t frameNo, bool haveFrameNo, bool idle);
    // mboxUs＝這一幀在 mailbox 裡等了多久（只進統計）
    bool renderNewFrame(AVFrame* frame, uint32_t mboxUs, bool immersive);
    void bufferMaybeLog();  // §VR-BUFFER
    // §VR-PLAYER（V2）：全景模式下的 renderNewFrame（畫進 m_Equi，不碰影像 swapchain）
    bool renderEquiFrame(AVFrame* frame, uint64_t t0);
    // §VR-PLAYER（V2，XR frame thread）：投影 swapchain（兩眼並排）
    bool ensureProjSwapchain(XrSession session, int width, int height);
    // §VR-FOVEA：swapchain 裡一張影像的尺寸（還原後正前方的細節要有地方放，所以比解碼出來的影像大）
    void outputSize(int fw, int fh, int* ow, int* oh) const;
    // §VR-FOVEA-LAYERS：這一張要不要畫中央區、畫的話每眼的寬高（回傳 false＝不畫）
    bool insetSize(int fw, int fh, int* iw, int* ih) const;
    bool renderInsets(pl_frame* mapped, pl_tex swTex, int top, int iw, int ih, const float fv[4], float cyR, float u0);
    // §VR-FOVEA-TILES：這一張（fw×fh）是不是分塊的畫面；是的話回傳每塊尺寸與每眼算圖尺寸
    bool tilesFor(int fw, int fh, int* tw, int* th, int* rw, int* rh) const;
    // §VR-FOVEA-TILES：整張 1:1 轉進 swapchain（同樣的排法），注視點那兩塊的邊緣做 alpha 漸層（預乘、線性光）。
    // §VR-DUAL-TILES-YUV：m_DualRight 有值時每隻眼一趟
    // 直接讀解碼平面期間借用畫面（Vulkan 解碼的要 acquire／release），說明在 xrvideo.cpp
    class PlaneUse {
    public:
        PlaneUse(XrVideo* v, pl_frame* mapped);
        ~PlaneUse();
        PlaneUse(const PlaneUse&) = delete;
        PlaneUse& operator=(const PlaneUse&) = delete;

    private:
        XrVideo* m_V;
        pl_frame* m_Eyes[2];
        bool m_Held[2] = {false, false};
    };
    int m_PlaneUseDepth = 0;  // 只有影像 render thread 用
    bool m_LoggedForeignVk = false;  // 收到別的 VkDevice 解碼的影像，只印一次
    bool renderTiles(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int tw, int th, const char** why);
    // §VR-SYNTH＋§VR-FOVEA-TILES（2026-11-11）：分塊畫面的補幀（swapchain 兩倍高，下半是合成的那一張，同樣的排法）
    bool renderTilesSynth(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int tw, int th, int rw, int rh,
                          const float org[4], bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool* synthOk,
                          VIPLE_VR_FRAME_META* synthMeta);
    // §VR-SYNTH：估扣掉頭部轉動之後的位移場（m_Small／m_Mid → m_Flow）；renderSynth 與 renderTilesSynth 共用。
    // grayThumbs＝縮圖三個通道同值（分塊版從亮度平面縮的），比對時只讀一個通道
    bool synthFlow(bool smallOk, bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float fv[4], float fvCyR, float fvU0,
                   bool grayThumbs);
    // §VR-GAME-MV（M-MV2）：合成那一格的位移場。先試外部遊戲 MV（§5.3 的閘門，通過才用），不成立就退回 synthFlow。
    // 回傳 true＝m_Flow 可以用（外部 MV 或區塊比對算出來的都算）。
    bool synthFlowForFrame(bool smallOk, bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float fv[4],
                           float fvCyR, float fvU0, bool grayThumbs);
    // §VR-FRUC-SRV：server 協力無深度殘差 MV 直接上傳 RG16F（跳過 m_Small／m_Mid／synthFlow／kExtFlowBody／kFlowToUniformBody）
    // §VR-SYNTH-TEMPORAL：d＝q_prev⁻¹·q_cur、centre＝每眼正前方在影像裡的位置（cxL, cxR, cyL, cyR）、refW＝1/8 網格的寬度；
    // 三個都給而且上一份向量就是上一張影像的，才和上一份核對（見 xrsynthguard.h）
    // §VR-SYNTH-SRVREF：false 而且 *noRef＝這一份沒有主機前一張的向量可以核對，沒有上傳（這一張不補）
    bool uploadServerMv(const vrgamemv::Frame& f, const float d[4] = nullptr, const float centre[4] = nullptr, int refW = 0,
                        bool* noRef = nullptr);
    bool tryFastServerMv(bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, bool grayThumbs, bool* skipLocal,
                         const float centre[4] = nullptr, int refW = 0);
    // §VR-SYNTH-TEMPORAL：建立（或沿用）兩張未過濾的位移場 m_FlowRaw；false＝建不起來，這一張照舊不過濾
    bool ensureFlowRaw();
    // 兩張編碼幀之間能不能外插：連續幀（§5.3 F3）與轉頭角度（F4）。會更新 m_NominalDelta（和原本 synthFlow 同一段）。
    enum class PairVerdict { Ok, NotConsecutive, HeadTurn };
    PairVerdict synthPair(bool hasMeta, const VIPLE_VR_FRAME_META& meta, int64_t pts, float d[4]);
    // §VR-GAME-MV：用 m_ExtMvFrameIndex 查環（已經查到就不做事）。renderNewFrame 查一次，合成前再查一次接晚到的
    void extMvTryLookup();
    // 把 m_CurExtMv 上傳成貼圖、跑 kExtFlowBody 寫進 m_Flow。d＝q_prev⁻¹·q_cur（synthPair 算好的）；
    // 失敗時 *fail 帶回是上傳還是 shader（統計用）
    // devRerun（dev 連續傾印的同幀 A/B）：0＝正常；1＝同一份 MV 再跑一次、不看深度；2＝再跑一次、照設定（還原 m_Flow）。重跑不記統計
    bool extFlowToTexture(const float d[4], const float fv[4], float fvCyR, float fvU0, vrgamemv::Fallback* fail, int devRerun = 0);
    bool ensureFull(int fw, int fh);
    // §VR-YUV-DIRECT（xryuvdirect.h）：沒有注視點的影像直接從 YUV 畫。yuvPick＝這一張走哪一條路（每張影像取到時呼叫一次，結果放
    // m_YuvUse；第一張與換邊時印 log）；plain＝這一張不是分塊、也沒有注視點曲線
    void yuvPick(const pl_frame* mapped, const pl_frame* targetProto, bool plain);
    bool yuvReal(const pl_frame* mapped, const pl_frame* targetProto, pl_tex target);  // false＝失敗（已記下，這一場改回原路）
    void yuvFail(const char* pass, const char* why);
    void yuvCheck(const pl_frame* mapped, const pl_frame* targetProto);  // ab：兩條路各畫一張離屏的，讀回比對
    // fv＝(a, cxL, cxR, cyL)（shader 的 vec4 vs_fv）、*cyR＝右眼的垂直中心（shader 的 float vs_cyr）
    void loadFoveation(float fv[4], float* cyR, float* u0) const;
    bool renderUnwarpYuv(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, bool hasMeta,
                         const VIPLE_VR_FRAME_META& meta, const char** why);  // §VR-UNWARP-YUV
    bool renderUnwarp(pl_frame* mapped, const pl_frame* targetProto, pl_tex swTex, int fw, int fh,
                      bool hasMeta = false, const VIPLE_VR_FRAME_META& meta = {});
    void dumpTexture(pl_tex tex, const QString& path);
    // dev（--xr-dump-frame）：把 tex 讀回成縮過的影像（最長邊 ≤ 1280；失敗回空的影像）；saveDump 存檔並印一行。
    // 分成兩步是為了 §VR-SYNTH：第一次發布的那一張要在 hold 之前讀回，等確定這一幀有合成影像才存。
    QImage readbackTexture(pl_tex tex, bool forceRgba = false, int maxEdge = 1280);
    void saveDump(const QImage& img, const QString& path, int srcW, int srcH);
    // dev（--xr-dump-frame，補幀開著時）：把這一張估位移用到的東西也存下來——上一張與這一張的 1/8 縮圖（PNG）和位移場
    // （原始資料：寬×高×4 個 float16，xy＝剩餘位移（UV，上一張的位置 − 這一張的位置）、z＝這一格過濾時怎麼處理的
    // （§VR-SYNTH-TEMPORAL：0 原樣、0.25 和上一張不一致歸零、0.5 孤立歸零、0.75 補洞；2.0.430 以前是比對成本）；§VR-GAME-MV 用外部
    // 遊戲 MV 的那一張 z＝正規化逆深度、w＝2.0（區塊比對是 1.0），存下來的那一組
    // 影像只看得出「合成的那一張和真的差在哪」，看不出在動的東西是不是往對的方向、推了對的距離；有這三個檔才能離線核對。
    void dumpSynthInputs(const QString& prevPath, const QString& curPath, const QString& flowPath);
    void renderThreadMain();
    void reapRetired();
    // §VR-LDIAG（dev）：這一張串流影像要延後幾微秒（沒開注入時恆為 0）。只在影像 render thread 呼叫
    uint32_t jitterNextUs();
    // 等信箱有新影像、要停了或到 until 為止（呼叫端持 m_MailboxMutex）。wan 模式的抖動注入在這裡把到時間的影像放進信箱
    template <class Pred>
    bool mailboxWaitUntil(std::unique_lock<std::mutex>& lk, uint64_t untilUs, Pred pred);
    void jitterPromoteLocked();
    // §VR-SYNTH-TIMELINE（影像 render thread）：這一張影像照固定的時間軸顯示
    bool timelineOn() const;
    xrtl::Latch timelineLatch();
    // §VR-MV-WAIT：這一張的主機向量還沒到就等一下（最晚到 untilUs；有新影像就不等）。呼叫端不可以持送出鎖
    void waitServerMv(uint64_t untilUs);

    XrContext* m_Ctx;
    Config m_Config;
    std::atomic<bool> m_SrvMvAgreed{true};  // §VR-FRUC-SRV-COMPAT（見 setServerMvAgreed）
    std::atomic<bool> m_SrvMvNeedsHit{false};
    // 「只用 server／遊戲向量、不退回本地補幀」是否成立：模式允許、host 同意送，而且（auto 模式）最近的新影像幀
    // 夠多數有拿到主機向量（§VR-SRVMV-AUTO，規則在 xrsynth::HostMvAutoSwitch）；主機停用標記期間一律不成立。
    // 明確選 server 模式（m_SrvMvNeedsHit＝false）照舊直接成立，只留時間扭曲。影像 render thread 呼叫。
    bool serverMvOnly() const;
    // §VR-SRVMV-AUTO：auto 模式現在是否在自己估的期間（模式允許、host 同意、自動模式、且 serverMvOnly 不成立）。
    // 主機停用期間也回 true，但呼叫端在停用標記／RESET 分支之後才採用（見 tryFastServerMv／synthFlowForFrame）。影像 render thread 呼叫。
    bool srvAutoLocal() const;
    // §VR-SRVMV-AUTO：換下一張影像之前結算上一張（extMvTryLookup 一張會查很多次，向量可能在第一次之後才到；
    // 一張只在這裡記一次最後的結果）。切換時印一行 [VIPLE-VR-FRUC-SRV]（EventGate 每秒最多一筆）。影像 render thread 呼叫。
    void settleSrvAutoSample(uint64_t nowUs);
    std::atomic<bool> m_Usable{false};

    pl_log m_Log = nullptr;
    pl_vulkan m_Vulkan = nullptr;
    pl_renderer m_Renderer = nullptr;
    AVBufferRef* m_PwHwDeviceCtx = nullptr;  // §PYROWAVE-XR-ZC：XR device 的 FFmpeg Vulkan device context
    // §VR-SYNTH（都只在 render thread 用）
    pl_dispatch m_Dp = nullptr;
    pl_tex m_Full = nullptr;         // 這一張的 RGB（和寫進 swapchain 的值相同）
    pl_tex m_Small[2] = {};          // 1/8 尺寸，這一張與上一張（輪流）
    pl_tex m_Flow = nullptr;         // 1/8 尺寸的位移場（UV 單位）
    // §VR-GAME-MV（M-MV2，都只在影像 render thread 用）
    pl_tex m_ExtMvDummy[2] = {nullptr, nullptr};  // F6 關著時 vs_cur／vs_prev 的佔位（一個 pass 綁的物件要兩兩不同）
    pl_tex m_ExtMvTex = nullptr;    // gridW×gridH RGBA16F：x/y＝SBS UV 位移、z＝正規化逆深度、w＝1
    pl_tex m_SrvMvTex = nullptr;    // §VR-FRUC-SRV：gridW×gridH RG16F 均勻空間殘差 MV（跳過 kExtFlowBody／m_FlowU）
    std::vector<uint16_t> m_SrvMvStage;
    bool m_SrvTexValid = false;     // §VR-MV-WAIT：m_SrvMvTex 裡是幀號 m_SrvTexIndex 那一張核對過的向量
    uint32_t m_SrvTexIndex = 0;
    // §VR-SYNTH-TIMELINE（影像 render thread）
    xrtl::FrameIndex m_TlIndex;     // 每張影像的內容時刻
    int64_t m_TlAt = 0;             // 這一張的
    int m_SynthStep = 1;            // 現在要補的那一格往前推幾格
    bool m_SynthRedraw = false;     // 同一張再補一格：位移場、縮圖與上一張的紀錄都不動，只換推的量
    bool m_SynthLastFast = false;   // 這一張用的是主機向量那張貼圖
    uint32_t m_SynthTypUs = 3000;   // 補一格要多久（偏高的估計，見 noteSynthUs）
    std::shared_ptr<const vrgamemv::Frame> m_CurExtMv;  // 這一張查到的外部 MV（renderNewFrame 查一次，這一張用完就換）
    uint32_t m_ExtMvFrameIndex = 0;       // 這一張的 videoFrameIndex
    bool m_HaveExtMvFrameIndex = false;   // 拿得到幀號嗎（PyroWave 等拿不到）
    std::vector<uint16_t> m_ExtMvStage;   // 上傳用的 half 打包緩衝（每幀重填、重複使用）
    uint64_t m_ExtMvLastHitMs = 0;        // 上一次查到外部 MV 的時刻（SDL_GetTicks64）
    bool m_DualSeen = false;              // §VR-DUAL-MV：這一場畫過兩眼分開的影像（只給 log）
    bool m_SrvMvHostOff = false;          // §VR-SRVMV-PAUSE：最後收到的是主機的停用標記（之後有一張帶向量就清掉）
    // §VR-SRVMV-AUTO（都只在影像 render thread 用）：最近新影像幀拿到主機向量的命中率與「只用主機／自己估」模式、
    // 上一張等結算的旗標（renderNewFrame 開頭結算、每張新影像開始時設定）、切換 log 的頻率閘門
    xrsynth::HostMvAutoSwitch m_SrvAuto;
    bool m_SrvAutoPending = false;
    xrsynth::EventGate m_SrvAutoEv;
    uint32_t m_SrvMvLostRun = 0;          // §VR-DUAL-MV：向量不再來、改由頭盔自己估的連續張數（只給 log）
    uint32_t m_ExtMvRun = 0;              // 連續可用的張數（§8.3 穩定期：滿 30 才採用）
    uint16_t m_ExtMvGridW = 0, m_ExtMvGridH = 0;  // 上一次的網格（變了＝重新等穩定期）
    uint8_t m_ExtMvStep = 0;              // 上一次的 frameStep（變了同樣重新等）
    bool m_ExtMvFailed = false;           // 上傳或 shader 失敗過：這個 session 不再試
    bool m_FlowExternal = false;
    bool m_ExtHudGuard = false;           // F6 HUD 保護這一張開不開（synthFlowForFrame 設，extFlowToTexture 用）          // 這一張的 m_Flow 是外部遊戲 MV 寫的（dump 的 log 用）
    // §VR-GAMEMV-HOLD：重送的舊遊戲幀沿用上一筆外部遊戲 MV 續推（都在影像 render thread 用）
    bool m_CurIsRepeat = false;           // 這一張收到的是重送標記（m_CurExtMv 清成空）
    bool m_LastExtMvValid = false;        // m_Flow 裡仍是上一張新遊戲幀已採用的外部 MV（未被區塊比對覆寫）
    float m_LastExtMvGain = 0.0f;         // 上一筆已採用外部 MV 的 gain（串流週期／遊戲週期）
    float m_LastExtMvRot[4] = {0.0f, 0.0f, 0.0f, 1.0f};  // 上一張已採用外部 MV 的新遊戲幀 renderRot
    int m_ExtMvHoldCount = 0;             // 目前連續續推張數 n（1..2）
    uint32_t m_LastExtMvChainIndex = 0;   // §VR-GAMEMV-HOLD：上一張「新遊戲幀或續推幀」的 videoFrameIndex（續推必須緊接著它）
    bool m_LoggedExtMvHold = false;       // 第一次續推時印一行 [VIPLE-VR-GAMEMV] hold: ...
    pl_tex m_Mid[2] = {};            // 1/16 尺寸（位移估計的粗層），這一張與上一張
    pl_tex m_FlowC = nullptr;        // 1/16 尺寸的位移場（粗層的結果，給 1/8 那一層當起點）
    int m_SmallCur = 0;
    bool m_HavePrevSmall = false;
    bool m_PrevThumbsGray = false;   // 上一張的縮圖是不是灰階（分塊版）；和這一張不同種就不拿來比（見 synthFlow）
    bool m_HavePrevMeta = false;
    VIPLE_VR_FRAME_META m_PrevMeta = {};
    int64_t m_PrevPts = 0;
    int64_t m_NominalDelta = 0;  // §REVIEW-1104：補幀的幀間隔基準；原本是函式 static，換一場不會歸零
    // §VR-SYNTH-GAP（都只在影像 render thread 用）：synthPair 算的——這一組跨幾個串流週期（0＝不能補、1＝相鄰、約 2＝少一張）
    // 與它的 pts 差
    float m_PairSpan = 0.0f;
    int64_t m_PairPtsDelta = 0;
    // §VR-SYNTH-TEMPORAL（都只在影像 render thread 用）：區塊比對未過濾的結果，這一張／上一張輪流（索引同 m_Small）
    pl_tex m_FlowRaw[2] = {};
    bool m_RawValid = false;      // m_FlowRaw[m_RawIdx] 是 pts＝m_RawPts 那一張估的，跨 m_RawSpanPts
    int m_RawIdx = 0;
    int64_t m_RawPts = 0;
    int64_t m_RawSpanPts = 0;
    // 主機協力向量的上一份（未過濾），核對這一份用
    std::vector<int16_t> m_SrvPrevVx, m_SrvPrevVy;
    std::vector<uint8_t> m_SrvDrop;
    int m_SrvPrevW = 0, m_SrvPrevH = 0;
    float m_SrvPrevUnit = 0.0f;
    uint32_t m_SrvPrevIndex = 0;
    bool m_SrvPrevValid = false;
    // 統計（[VIPLE-XR] 10s video 行尾的 synth gap／gapNoRef／busySkip／tCheck／srvDrop）
    std::atomic<uint32_t> m_SynthGap{0}, m_SynthGapUnchecked{0}, m_SynthBusySkip{0}, m_SynthTemporal{0}, m_SrvTemporalDrop{0};
    std::atomic<uint32_t> m_SrvNoRef{0}, m_SrvRingRef{0};  // §VR-SYNTH-SRVREF：行尾的 srvNoRef／srvRingRef
    // §VR-MODES：最近發布的那一張為什麼（還）沒有補出來的那一半（xrsynth::NoSynth）。影像 render thread 寫、
    // current() 讀；只給 log 的分項用，兩邊差一張也無妨
    std::atomic<uint8_t> m_NoSynthWhy{0};
    std::atomic<uint32_t> m_ReuseEarly{0}, m_ReuseEarlyMaxUs{0}, m_ReuseSkip{0};  // §VR-SWAP-REUSE：行尾的 reuseSkip、reuseEarly（次數／最多還差幾 µs；只量測）
    std::atomic<uint32_t> m_ReuseGap[4] = {};  // 行尾的 reuseGap：重用間隔不到 0.5／0.75／1／1.25 個顯示週期的次數
    // §VR-SYNTH-RING：行尾的 reuseReal＝改寫的那一塊真的被 xrEndFrame 送出過、距離最後一次送出不到 0.5／0.75／1 個顯示週期
    // 的次數（m_SubLog 查的；不是上界）
    std::atomic<uint32_t> m_ReuseReal[3] = {};
    xrsynth::SubmitLog m_SubLog;          // frame thread 在 frameEnded 寫、影像 render thread 在 acquire 讀（m_SwMutex）
    xrsynth::EventGate m_ReuseEv;         // [VIPLE-VR-REUSE-EV]（影像 render thread）
    int m_FrameH = 0;                // 一張影像的高度（synth 時 swapchain 是它的兩倍）
    // shader 或材質建立失敗過：這個 session 不再試。
    // §REVIEW-1119：takeStatsDeferred 在 m_StatsMutex 裡讀。寫入（都在失敗路徑）也拿同一把鎖；
    // 影像 render thread 自己每幀讀，和寫入同一條執行緒，不必為了讀去拿鎖。
    std::atomic<bool> m_SynthFailed{false};
    // §VR-SYNTH-AUTO：m_SynthWant＝外面要不要補（任何執行緒設）；m_SynthOn＝補幀的配置是不是正在用（＝m_Config.synth，
    // 給別的執行緒讀；只有影像 render thread 在 applySynthMode 改）。m_Base*＝補幀關著時那幾欄要還原成的值（建構後不變）
    std::atomic<bool> m_SynthWant{false};
    std::atomic<bool> m_SynthOn{false};
    // §FLAT-SYNTH：使用者暫停（初值 FlatMv::userPaused()；XrRenderer::toggleFRUC 翻轉）
    std::atomic<bool> m_FlatUserPaused{false};
    // §FLAT-SYNTH：影像 render thread 用；每張真實影像開頭由 flatBeginRealFrame 填
    FlatMv::Field m_FlatField;
    bool m_FlatInterpolate = false;       // 這一張的 decision.interpolate
    bool m_FlatMvUploaded = false;        // 這一張的向量貼圖已上傳（redraw 不重傳）
    bool m_FlatFullValid = false;         // m_Full 是這一張畫的（redraw 不重畫）
    double m_FlatPrevSynthMs = 0.0;       // 上一次補幀那一批的時間（ms；沒補就 0）
    uint64_t m_FlatLastRealStartUs = 0;   // 上一張真實影像開始畫的時刻（0＝沒有或剛閒置）
    bool m_FlatPrevGotVector = false;
    bool m_FlatPrevUsedVector = false;
    bool m_FlatBgMoves = false;  // §FLAT-OCCLUDE：背景整片在動（鏡頭在轉），不動的是前景
    std::unique_ptr<xrflat::Cadence> m_FlatCadence;  // 內容的節奏（xrflatsynth.h）
    bool m_FlatDraw = false;               // 這一張要補
    int m_FlatBase = 0;                    // > 0：重複的影像，接著上一張有動的往前推
    float m_FlatLead = 0.0f;               // 真的那一格就要先推幾個向量
    std::atomic<float> m_FlatSlotK{0.5f};  // 一個顯示格推幾個向量（10 秒統計行尾也讀）
    bool m_FlatActiveState = false;       // 最近一次決定的 interpolate（停補／恢復 log）
    bool m_FlatLoggedActive = false;      // 開場第一次補成功印過 active 行
    // §FLAT-SYNTH 10 秒視窗的分項（影像 render thread 寫、takeStatsDeferred 換走）
    std::atomic<uint32_t> m_FlatVec{0}, m_FlatStatic{0}, m_FlatLow{0}, m_FlatNone{0}, m_FlatHold{0}, m_FlatSlow{0};
    // §VR-SYNTH-DUAL：現在能不能補幀（xrsynth::SynthBlock；影像 render thread 寫）
    std::atomic<uint8_t> m_SynthBlock{0};
    std::atomic<bool> m_HostVectorsMissing{false};
    std::atomic<bool> m_SynthLoadOff{false};
    std::atomic<uint32_t> m_SynthRightMissing{0};
    xrsynth::TimeHist m_SynthTimes;
    xrsynth::DualSwitch m_DualSwitch;  // 上一張有沒有右眼（影像 render thread）：換了就不能拿上一張的縮圖來比
    bool m_LoggedDualSynth = false;
    std::atomic<bool> m_SynthUnavailable{false};  // pl_dispatch 建不起來：這一場開不了補幀（影像 render thread）
    bool m_BaseAtomicPublish = false;
    bool m_BaseNotifyPublish = false;
    bool m_BaseBufferAuto = false;
    bool m_BaseGameMv = false;
    int m_BaseBuffer = 0;
    uint64_t m_FirstShownSeq = 0;    // XR thread（m_SwMutex 內）：已經顯示過一次的 seq
    uint64_t m_SynthDrawn = 0;       // m_StatsMutex
    std::atomic<uint64_t> m_SynthShown{0};
    std::atomic<float> m_FovTanW{3.2f};
    std::atomic<float> m_FovTanH{3.2f};
    std::atomic<uint32_t> m_ParamSeq{0};  // 注視點／分塊參數的一致性序號（見 setFoveation）
    std::atomic<float> m_FvA{1.0f};
    std::atomic<float> m_FvU0{0.0f};  // §VR-FOVEA-INSET
    std::atomic<float> m_FvCxL{0.5f};
    std::atomic<float> m_FvCxR{0.5f};
    std::atomic<float> m_FvCyL{0.5f};
    std::atomic<float> m_FvCyR{0.5f};
    bool m_UnwarpYuvFailed = false;  // §VR-UNWARP-YUV：直接讀 YUV 不適用或失敗過 → 這個 session 走原本的兩趟
    bool m_LoggedUnwarpYuv = false;
    // §VR-YUV-DIRECT（只有影像 render thread 用）
    bool m_YuvUse = false;       // 這一張直接從 YUV 畫（真幀與補幀那一批同一條路）
    bool m_YuvFailed = false;    // 畫失敗過 → 這一場都走原路
    std::string m_YuvWhy = "-";  // 上一次印的原因（有變才再印；空字串＝直接畫）
    bool m_YuvAbOld = false;     // ab：現在輪到原本那條路
    uint64_t m_YuvAbStartUs = 0;
    std::vector<uint32_t> m_YuvAbRealUs, m_YuvAbSynthUs;  // ab：這一段的 GPU 時間
    bool m_LoggedUnwarpYuvGeom = false;
    bool m_InsetFailed = false;   // §VR-FOVEA-LAYERS：中央區畫失敗過 → 這個 session 改回單一大圖
    bool m_LoggedInset = false;
    // §VR-FOVEA-LAYERS：這一張畫中央區時的參數（render thread 寫、發布時抄進 m_Published）
    bool m_PendInset = false;
    XrRect2Di m_PendInsetRect[2] = {};
    float m_PendInsetOut[2][4] = {};
    // §VR-FOVEA-TILES
    std::atomic<int> m_TileW{0};
    std::atomic<int> m_TileH{0};
    std::atomic<int> m_TileRW{0};
    std::atomic<int> m_TileRH{0};
    bool m_TilesFailed = false;   // 直接讀 YUV 的那一趟不適用或失敗過 → 這個 session 改用一般的轉換（注視點那塊沒有漸層）
    bool m_LoggedDualTiles = false;  // §VR-DUAL-TILES：一卡一眼＋分塊第一次畫的時候印一行
    bool m_LoggedTiles = false;
    bool m_TilesVaFailed = false; // §PERF-1113：取樣座標用頂點屬性的那一版畫失敗過（或拿不到頂點格式）→ 這個 session 改回每像素算座標
    bool m_LoggedTilesVa = false;
    // §SHARPEN-COST（2026-11-20）：真幀的亮度五點改用兩次 textureGather；不能 gather 或畫失敗過 → 這個 session 改回 textureOffset
    bool m_TilesGatherFailed = false;
    bool m_LoggedSharpen = false;
    int m_SharpenMode = -1;       // --vr-sharpen（dev）：0 開（預設）、1 固定 textureOffset、2 關；−1＝還沒讀（renderTiles 第一次用到時讀）
    bool m_UnwarpFailed = false;     // 還原的 shader 或材質失敗過：這個 session 改回直接畫（影像會是壓縮過的樣子）
    pl_tex m_Tex[4] = {};       // XR thread 的 map 材質
    // §VR-DUAL-EYE（只在影像 render thread 用）：這一張的右眼；renderNewFrame 期間有值，平常是 nullptr
    const pl_frame* m_DualRight = nullptr;
    pl_tex m_TexR[4] = {};
    pl_tex m_TestTex[4] = {};   // testMap 用（m_TestMutex）
#ifdef HAVE_DRM
    // §SF-DMABUF-CACHE（2026-10-03）：影像 render thread 的 DRM_PRIME 匯入快取。原本每幀 pl_map_avframe_ex
    // 都重新匯入 dmabuf（4320x2160@120、兩平面＝每秒 240 次），PCVR 第三輪第 6 分鐘踩到 SteamOS msm 匯入
    // 失敗路徑的 kernel Oops，頭盔卡死、只能重開機（G-α 平面路徑同一個問題）。testMap 不用（另一條執行緒、一次性）。
    PlvkCommon::DrmTexCache m_DrmCache{"[VIPLE-XR]"};
    // §VR-DUAL-EYE：右眼的解碼器有自己的緩衝區與 hw_frames_ctx。快取看到 hw_frames_ctx 換了就整批清掉，兩隻眼共用一個
    // 會每一張都重新匯入，所以分開
    PlvkCommon::DrmTexCache m_DrmCacheR{"[VIPLE-XR-R]"};
    bool m_LoggedCacheFallback = false;
#endif
#ifdef Q_OS_ANDROID
    struct AhbImporter;
    std::unique_ptr<AhbImporter> m_Ahb;
    std::atomic<uint64_t> m_QuestReceived{0};
    std::atomic<uint64_t> m_AhbImported{0};
    uint64_t m_QuestSnapDecoded = 0;
    uint64_t m_QuestSnapImported = 0;
#endif
    std::mutex m_TestMutex;
    VkSemaphore m_Sem = VK_NULL_HANDLE;
    uint64_t m_SemValue = 0;
    // M4a 收尾：render 後等 GPU 逾時時卡住的解碼幀（仍被 GPU 參照，不可 unmap／free——也讓 VAAPI surface
    // 不被回收，免得解碼器銷毀時卡在 dma-buf 的 fence 上）
    std::vector<AVFrame*> m_WedgedFrames;

    XrSession m_Session = XR_NULL_HANDLE;

    // 影像 swapchain（render thread 擁有；m_SwMutex 保護「目前」與「退休」清單給 XR thread 讀）
    SwapchainSet m_Sw;                     // render thread 正在畫的一代
    // §REVIEW-1207：建 swapchain 連續失敗幾張（render thread 專用）；到 kSwFailGiveUp 才停用影像
    int m_SwFailStreak = 0;
    static constexpr int kSwFailGiveUp = 90;
    int64_t m_SwFormat = 0;                // swapchain 的 VkFormat
    VkFormat m_ViewFormat = VK_FORMAT_UNDEFINED;  // libplacebo 包裝用的格式
    TargetMode m_Mode = TargetMode::None;
    bool m_LoggedFormat = false;
    std::atomic<bool> m_LoggedColor{false};  // mapFrame 由 render thread 與 testMap 呼叫
    uint64_t m_NextGeneration = 1;

    std::mutex m_SwMutex;
    std::condition_variable m_PubCv;       // §VR-LATCH-WAIT：發布了新影像（配 m_SwMutex）
    bool m_HavePublished = false;          // 至少 release 過一次
    Current m_Published;                   // XR thread 讀的快照
    std::atomic<uint64_t> m_ReleaseNo{0};  // 2026-10-05：xrReleaseSwapchainImage 次數（在 queueMutex 內遞增）
    // §VR-LATCH-FLIGHT：在途的標記。只有影像 render thread 寫，XR frame thread 經 flightInfo() 讀。兩個值是一對：
    // 寫的一側先存送出的時刻、再存序號；讀的一側先讀序號、再讀時刻、再讀一次序號，兩次序號相同才算數。
    // 這個讀法要全部的存取排得出一個先後順序，所以這兩個一律用預設的 memory order（seq_cst），不要改成 relaxed
    std::atomic<uint64_t> m_FlightSeq{0};       // 已經送進 GPU、還沒發布的那一張發布之後的序號；0＝沒有
    std::atomic<uint64_t> m_FlightSubmitUs{0};  // 它送出的時刻（pl_vulkan_hold_ex 返回；steady 時鐘，µs）
    // §VR-LATCH-FLIGHT：GPU 時間（送出 → 做完）的典型值。估計器只在影像 render thread 用，結果放 atomic 給 frame thread 讀
    xrflight::GpuTyp m_GpuTyp;
    std::atomic<uint32_t> m_GpuTypUs{xrflight::kGpuTypInitUs};
    std::vector<SwapchainSet> m_Retired;   // 等 XR thread 送出新一代後銷毀
    // §VR-BUFFER：輪流使用的 swapchain。影像 render thread 畫第 i 張之前把 m_RingSets[i % kRing] 換進 m_Sw（持
    // m_StatsMutex，takeStatsDeferred 會讀 m_Sw 的尺寸），畫完換回去。實際輪用 buffer+2 條（ringSize()）：寫入的永遠是
    // 第 buffer+2 新的那一條，frame thread 只會選最新的 buffer+1 張之一，所以不會撞到正要顯示的那一條。
    // 11-04：緩衝最多 2 格（遠端抖動大時的手動試驗），所以配 4 條
    static constexpr int kRing = 4;
    // §VR-SYNTH-RING（2026-12-06）：補幀時也輪流用這幾條（理由見 xrsynthguard.h 的 SubmitLog 上方）。
    // §VR-SYNTH-SHARED（2026-12-24）：補幀改成和全速共用四條普通高度 swapchain——每張串流影像真的寫一條、
    // 補出的那一格寫下一條（規則在 xrswapring.h）；全速↔半速只是要不要寫第二條，不重建、也不必把上半複製到
    // 下半。兩眼並排在同一條，四條共一份 pixel 記憶體和以前兩條兩倍高相同。
    static constexpr int kSynthRing = 2;  // 舊版兩倍高兩條；只留給 log/註解比對，不再配置
    bool synthCapable() const { return m_SynthCapable; }
    bool ringOn() const { return m_Config.buffer > 0 || m_Config.synth || m_SynthCapable; }
    int ringSize() const
    {
        if (m_SynthCapable) {
            return kRing;  // 共用四條：真的與補出的各佔一條，剩下兩條輪替才不會蓋到合成器手上的那條
        }
        return m_Config.buffer > 0 ? std::min(kRing, m_Config.buffer + 2) : 1;
    }
    SwapchainSet m_RingSets[kRing];
    int m_RingNext = 0;                    // 影像 render thread：下一張寫進哪一條
    int m_RingLastWriteSlot = 0;           // 影像 render thread：這一張最後一次 release 的 slot（真的或補出的）
    int m_CurSlot = -1;                    // 影像 render thread：正在畫的那一條（-1＝沒開緩衝）
    Current m_RingPub[kRing];              // 每一條最後顯示的那張（m_SwMutex）
    std::atomic<uint64_t> m_RingRel[kRing] = {};  // 每一條最後 release 的序號（queueMutex 內寫）
    // §VR-SYNTH-TIMELINE（m_SwMutex）：顯示格的時鐘、上一格顯示的是哪一張、給 render thread 算期限的那一格、節拍統計
    xrtl::Clock m_TlClock;
    xrtl::Latch m_TlLatch;
    xrtl::Cadence m_TlCad;
    int64_t m_TlLast = xrtl::kNone;
    uint64_t m_TlLastSeq = 0, m_TlSeen = 0;
    std::atomic<uint32_t> m_TlExtra{0};    // 多補的格數（第二格以後）
    std::atomic<uint32_t> m_MvWaitN{0}, m_MvWaitHit{0}, m_MvWaitMaxUs{0}, m_MvReuse{0};  // §VR-MV-WAIT
    uint64_t m_BufLastShown = 0;           // frame thread（m_SwMutex）：current() 上次回傳的 seq
    bool m_SynthCapable = false;           // §VR-SYNTH-SHARED：這一場建構時有補幀／自動補幀，四條共用
    xrswap::SwitchTracker m_SwitchStats;   // m_StatsMutex：切換次數與切換視窗內丟掉的影格
    uint32_t m_StatSwitchLast = 0;         // m_StatsMutex：上次 10 秒行印到哪（算視窗差）
    uint32_t m_StatMissedLast = 0;
    // §VR-BUFFER-AUTO（frame thread，m_SwMutex）：目前深度與切換判斷（邏輯在 xrbufferauto.h，離線模擬共用）
    int m_BufDepth = 0;                    // 0＝還沒初始化
    xrbuf::AutoDepth m_BufAuto;
    std::atomic<int> m_StreamDiv {1};      // §VR-RATE-AUTO：串流每張佔幾格（main thread 設、frame thread 讀）
    // §VR-RATE-CAUSE-HOST：m_HostCadence 只有影像 render thread 用；其餘是給別的執行緒讀寫的
    xrrate::HostCadence m_HostCadence;
    std::atomic<uint32_t> m_RatePeriodUs {0};
    std::atomic<int> m_BufCap {0};         // §VR-MODES：見 setBufferDepthCap
    std::atomic<uint32_t> m_HostFnPairs {0}, m_HostFnBreaks {0};
    uint32_t m_BufShownCount = 0;          // §VR-RATE-AUTO：m_BufLastShown 那一張已經顯示了幾格（m_SwMutex）
    std::atomic<int> m_BufDepthLog{0};     // 給 10 s log 讀
    std::atomic<uint32_t> m_BufLag2{0};  // 顯示的比最新的舊 2 張以上（m_BufLag1 是 1 張以上，含這些）
    std::atomic<uint32_t> m_BufUp{0}, m_BufDown{0}, m_BufShed{0};  // m_BufShed：§VR-BUFFER-SHED 讓掉的次數
    // §VR-BUFFER 量測（frame thread 寫、影像 render thread 每 10 s 印）：顯示「最新的前一張」／最新的一張（新的）／
    // 重複上一張／跳過的張數
    std::atomic<uint32_t> m_BufLag1{0}, m_BufLag0{0}, m_BufRepeat{0}, m_BufSkipped{0};
    // §VR-BUFFER-REFILL：前兩項的累計值（不歸零；見 bufferTotals）
    std::atomic<uint32_t> m_BufLag1Total{0}, m_BufLag0Total{0};
    uint64_t m_BufLogUs = 0;
    uint64_t m_XrAckGeneration = 0;        // XR thread 最近一次 xrEndFrame 引用的 generation
    // §VR-LDIAG：最近 kPubRing 筆發布紀錄（環狀；m_SwMutex 保護）
    static constexpr size_t kPubRing = 64;
    PubRec m_PubRing[kPubRing] = {};
    uint64_t m_PubHead = 0;                // 累計寫入筆數（下一筆寫在 m_PubHead % kPubRing）

    // mailbox（latest wins）
    std::mutex m_MailboxMutex;
    std::condition_variable m_MailboxCv;
    AVFrame* m_Pending = nullptr;
    struct JitHeld { AVFrame* f; uint64_t dueUs; };
    std::deque<JitHeld> m_JitHeld;         // dev（--vr-test-jitter wan）：還在「路上」的影像（m_MailboxMutex）
    uint64_t m_PendingAtUs = 0;            // §VR-XRLOOP：m_Pending 放進來的時刻（m_MailboxMutex）
    // §VR-RATE-CAUSE：最早一張還沒發布的影格交進來的時刻（0＝沒有）。寫在 m_MailboxMutex 內，frame thread 只讀
    std::atomic<uint64_t> m_WaitSinceUs {0};
    // §PERF-1113：畫面沒在顯示（見 setDisplayIdle）。frame thread 寫；render thread 在 m_MailboxMutex 內讀
    std::atomic<bool> m_DisplayIdle {false};
    std::atomic<uint64_t> m_IdleEndUs {0};  // 最近一次恢復顯示的時刻（us）；這之前畫的影像不拿來當緩衝的那一張
    uint64_t m_IdleLastTakeUs = 0;         // 閒置時上一次從 mailbox 取出的時刻（只有影像 render thread 用）
    static constexpr uint64_t kIdleTakeIntervalUs = 200000;  // 閒置時每 200 ms 畫一張
    bool m_StopThread = false;
    bool m_ThreadDone = false;             // m_MailboxMutex 保護：renderThreadMain 離開迴圈時設 true
    std::atomic<bool> m_RenderDetached{false};  // §XR-EXIT-ORDER：期限內停不下來，thread 已 detach（不可釋放）
    bool m_ResourcesReleased = false;      // releaseResources 已做過（解構子再呼叫 destroy 不再重做）
    std::thread m_Thread;
    uint64_t m_FirstSubmitUs = 0;          // stall 測試的起點（submit 端）
    // §REVIEW-1119：decoder 執行緒在 submit() 遞增，XR frame thread 在 takeStatsDeferred 讀。一般整數會資料競爭。
    std::atomic<uint64_t> m_TestStallDropped{0};
    uint64_t m_NoMetaDropped = 0;  // M4a R4：requireMeta 時丟掉的無 meta 幀（累計）
    bool m_TestStallLogged = false;
    xrlatch::Jitter m_Jitter;      // §VR-LDIAG（dev）：只在影像 render thread 用（init() 設定，之後不變）

    // 統計
    std::mutex m_StatsMutex;
    uint64_t m_Received = 0;
    uint64_t m_Overwritten = 0;
    uint64_t m_Drawn = 0;
    uint64_t m_RenderErrors = 0;
    std::vector<uint32_t> m_CpuUs;     // 本視窗每新幀 render thread 的 CPU 時間（不含等 GPU）
    std::vector<uint32_t> m_GpuUs;     // 本視窗每新幀等 GPU 做完的時間
    std::vector<uint32_t> m_SynthGpuUs;  // §VR-SYNTH：真的那一張發布之後，到合成那一張做完的時間
    std::vector<uint32_t> m_JitUs;     // §VR-LDIAG（dev）：本視窗被注入延後的影像各延後多久
    // §VR-XRLOOP（量測）：影像 render thread 這一側的 10 s 視窗（[VIPLE-XR] 10s video 行尾那幾欄）。結構本身——分位數
    // 怎麼取、字串怎麼組——在 xrvideostats.h（純邏輯、有自測）；這裡只管什麼時候推、拿哪把鎖
    using RenderDiag = xrvideostats::RenderDiag;
    RenderDiag m_Diag;       // m_StatsMutex
    // §VR-PASS（量測）：每個 pass 的 GPU 時間（結構在 xrvideostats.h）。libplacebo 每個 pass 本來就帶 GPU 計時器、每次
    // 執行都查結果，這裡只是掛 callback 把數字接出來，不會多任何 GPU 指令。callback 在 pl_render_image／
    // pl_dispatch_finish 裡同步被呼叫，所以這一包只在影像 render thread 用
    using PassStats = xrvideostats::PassStats;
    PassStats m_PassStats;
    pl_render_params m_RenderParams = {};  // pl_render_fast_params；passTimers 開著時多掛 info_callback（init() 設）
    static void passInfoCb(void* priv, const pl_dispatch_info* info);   // m_Dp 的 pass
    static void renderInfoCb(void* priv, const pl_render_info* info);   // pl_render_image 的 pass
    std::atomic<uint64_t> m_Grid{0};   // 見 setDisplayGrid：（週期 << 32）｜（格點對週期的餘數）；0＝沒有格點
    uint64_t m_TotalDrawn = 0;         // dump 用（XR thread）
    // §VR-PLAYER（V2）
    std::atomic<bool> m_Immersive{false};
    std::mutex m_EquiMutex;
    std::condition_variable m_EquiCv;
    pl_tex m_Equi[2] = {};             // 全景影像（render thread 寫；寫哪一張、讀哪一張由 m_EquiMutex 保護的兩個索引決定）
    int m_EquiReady = -1;              // m_EquiMutex：最新畫好的那一張；-1＝還沒有
    int m_EquiInUse = -1;              // m_EquiMutex：frame thread 正在取樣的那一張（render thread 不寫它）
    pl_dispatch m_DpFrame = nullptr;   // frame thread 專用（pl_dispatch 不能兩條執行緒共用）
    // 沉浸模式：render thread（畫全景材質）與 frame thread（畫投影）錄製／送出 libplacebo 工作時互斥。
    // 兩邊同時送，頭盔驅動的送出執行緒會在 tu_autotune::on_submit 讀到壞掉的 command buffer 而崩潰
    // （2026-11-02 無人重現：180-sbs＋每秒 seek 必當，平面模式、只調音量都不當）。等 GPU 的時候不持有
    std::mutex m_PlSubmitMutex;
    SwapchainSet m_Proj;               // frame thread：投影 swapchain
    bool m_ProjLinear = false;         // 投影 swapchain 是線性格式（要把 sRGB 值換回線性）
    bool m_ProjFailed = false;         // 建不起來或 shader 失敗過：這個 session 不再試
    VkSemaphore m_ProjSem = VK_NULL_HANDLE;  // frame thread 的 timeline semaphore（render thread 的是 m_Sem）
    uint64_t m_ProjSemValue = 0;
    uint64_t m_ImmFrames = 0;          // frame thread：畫過幾格全景（dev 讀回用）
    int m_DumpsDone = 0;               // dev：已經存了幾組
    // §VR-GAME-MV（dev，連續傾印）：帶 --xr-dump-frame <路徑> 時，<路徑>.burst 這個檔一出現（內容是張數）就從下一張起
    // 連續存「真幀＋合成那一格」的左眼（縮成一半），附加到 <路徑>-burst.raw，每張一行記在 <路徑>-burst.txt。
    // 給補幀前後的對照影片用；讀回會讓這幾秒的節拍變慢，不能拿來量時序。
    int m_BurstLeft = 0;
    int m_BurstDone = 0;
    uint64_t m_BurstNextCheck = 0;
    // dev（2026-12-08）：<路徑>.shot 這個檔一出現（內容＝名稱，只留英數與 - _）就把下一張畫面存成 <路徑去掉副檔名>-shot-<名稱>.png
    // （最長邊 1280）。無人場次搭配 --vr-puppet：送按鍵 → 截一張看遊戲走到哪個畫面。檢查的時機跟 .burst 同一拍
    QString m_ShotName;                // render thread：等著存的那一張的名稱（空＝沒有）
    void shotCheckFlag();
    void shotSaveIfPending(pl_tex tex, int eyeH);  // eyeH＝兩眼並排那一排的高度（左眼＝左上角 寬／2 × eyeH）
    void burstWrite(pl_tex tex, bool external, int64_t pts, bool single, bool abExtra = false, bool hold = false);
    pl_tex m_FlowU = nullptr;             // §SYNTH-FOV-FOLD：m_Flow 換成均勻空間單位（renderSynth 的合成讀這張）
    // dev 快速連續傾印（burstFlush）：每張的左眼小圖先留在 GPU，錄滿再一次讀回
    struct BurstRec { int tex; int kind; int64_t pts; };
    std::vector<pl_tex> m_BurstRing;
    std::vector<BurstRec> m_BurstRecs;
    int m_BurstCapLeft = 0;
    bool m_BurstFlush = false;
    bool m_BurstEyeOnly = false;
    int m_BurstKindOverride = -1;         // burstFlush 寫種類 6（續推幀的未續推版）時用
    void burstCheckFlag(bool fast);
    // dev（--vr-dump-slots，見 xrdevknobs.h）：render thread 專用。必須在 finishGpu 之前呼叫（要 libplacebo 仍持有影像）
    struct SlotRec { int64_t pts; int step; VIPLE_VR_FRAME_META meta; float push = 0.0f; FlatMv::Field field; };
    std::vector<pl_tex> m_SlotTex;
    std::vector<SlotRec> m_SlotRecs;
    uint64_t m_SlotT0Us = 0;
    bool m_SlotDone = false;
    void slotCapture(pl_tex tex, int eyeH, int64_t pts, int step, const VIPLE_VR_FRAME_META& meta);
    void slotFlush();
    void burstFlush();
    pl_tex m_BurstAbTex = nullptr;       // 同幀 A/B：同一份遊戲 MV 不看深度合成的那一張（只有連續傾印時才建）
    bool m_BurstAbReady = false;          // 這一張的 m_BurstAbTex 有畫好（renderSynth 設、呼叫端寫完清掉）
    float m_DbgMv[6] = {};                // dev：傾印那一張的 MV 平均／頭轉扣除量／倍數（extFlowToTexture 存、傾印時印）
    uint32_t m_DbgPoseSame = 0, m_DbgPoseN = 0;
    int64_t m_DbgPrevPts = 0;             // dev：合成時上一張的 pts（renderSynth 在更新 m_PrevPts 之前存）
    float m_LastExtD[4] = {};             // 這一張外部 MV 用的 d（synthFlowForFrame 存，A/B 重跑用）
    static constexpr int kSynthDumpPairs = 6;  // 補幀開著時 --xr-dump-frame 一共存幾組（每 480 張一組）
};
