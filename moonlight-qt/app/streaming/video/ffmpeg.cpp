#include <Limelight.h>
#include <algorithm>
#include <atomic>
#include <chrono>  // §VR-DECPOLL2
#include <cstring>
#include <mutex>
#include <thread>  // §VR-DECPOLL2
#include <vector>
#include "ffmpeg.h"
#include "streaming/startupsummary.h"
#include "streaming/vr/vrdualeye.h"  // §VR-DUAL-EYE
#include "streaming/vr/vrlosshold.h"  // §VR-LOSS-HOLD-SHOW
#include "streaming/vr/vrdecstall.h"  // §VR-DEC-STALL
#include "streaming/vr/vrdechang.h"  // §VR-DEC-HANG
#include "streaming/vr/vrnetbench.h"  // §VR-NETBENCH
#include "streaming/xr/xrstatuslogic.h"  // §VR-HUD：每秒數字給頭盔的狀態面板（不依賴 OpenXR）
#include "bitstreamdump.h"
#include "flatmvstore.h"  // §FLAT-FRUC-SRV
#include "av1hwgate.h"  // §AV1-HW-GATE
#include "decabandonpolicy.h"  // §DEC-ABANDON-EXIT
#include "utils.h"
#include "streaming/session.h"
#include "backend/nvcomputer.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>  // §PERF-1113：每秒統計延到送完封包之後
#ifdef __linux__
#include <sys/prctl.h>  // §PERF-1113：PR_SET_TIMERSLACK（解碼執行緒的 100 µs 輪詢）
#endif

#ifdef VIPLE_MPQUIC
// common-c 的 PlatformSockets.h（經 QuicTransport.h／PlatformNetIf.h 帶入）在 Windows 會把
// EAGAIN、EINTR、EWOULDBLOCK 等 errno 巨集改成 WSA 的值。這個檔案後面拿 AVERROR(EAGAIN)
// 比對 FFmpeg 的回傳值（-11），被改成 -WSAEWOULDBLOCK 之後「暫時沒有輸出」就會落進
// avcodec_receive_frame 的錯誤分支：每次都要 IDR、累計 20 次還會重置 decoder（M1a 注入
// 吞幀時實測觸發；MPQUIC 自 1.5.276 起是 Windows 預設建置）。include 完就還原成 CRT 的定義。
#pragma push_macro("EAGAIN")
#pragma push_macro("EINTR")
#pragma push_macro("EWOULDBLOCK")
#pragma push_macro("EINPROGRESS")
#pragma push_macro("ETIMEDOUT")
#pragma push_macro("ECONNREFUSED")
extern "C" {
#include <QuicTransport.h>
#include <PlatformNetIf.h>
}
#pragma pop_macro("ECONNREFUSED")
#pragma pop_macro("ETIMEDOUT")
#pragma pop_macro("EINPROGRESS")
#pragma pop_macro("EWOULDBLOCK")
#pragma pop_macro("EINTR")
#pragma pop_macro("EAGAIN")
#endif

#include <h264_stream.h>

extern "C" {
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

#include "ffmpeg-renderers/sdlvid.h"
#ifdef HAVE_XR_VIDEO
#include "ffmpeg-renderers/xrrenderer.h"  // §VR M3a X2
#include "streaming/xr/xrcontext.h"  // §PYROWAVE-XR-ZC
#include "streaming/xr/xrvideo.h"
#endif
#include "ffmpeg-renderers/genhwaccel.h"

#ifdef Q_OS_WIN32
#include "ffmpeg-renderers/dxva2.h"
#include "ffmpeg-renderers/d3d11va.h"
#endif

#ifdef Q_OS_DARWIN
#include "ffmpeg-renderers/vt.h"
#endif

#ifdef HAVE_LIBVA
#include "ffmpeg-renderers/vaapi.h"
#endif

#ifdef HAVE_LIBVDPAU
#include "ffmpeg-renderers/vdpau.h"
#endif

#ifdef HAVE_MMAL
#include "ffmpeg-renderers/mmal.h"
#endif

#ifdef HAVE_DRM
#include "ffmpeg-renderers/drm.h"
#endif

#ifdef HAVE_EGL
#include "ffmpeg-renderers/eglvid.h"
#endif

#ifdef HAVE_CUDA
#include "ffmpeg-renderers/cuda.h"
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
#include "ffmpeg-renderers/plvk.h"
#include "ffmpeg-renderers/vkfruc.h"
#ifndef Q_OS_WIN32
#include <dlfcn.h>   // §K.4: dlopen/dlsym for Vulkan video decode queue probe
#endif
#else
// VipleStream: when the libplacebo/vkfruc renderer isn't compiled in
// (e.g. Android build), the decoder
// adaptive-throttle path below still writes to / reads from these
// atomics. Provide local storage so the values are inert (always 0)
// but the symbols resolve at link time.
std::atomic<double> g_VkFrucDecodeLatencyMs{0.0};
std::atomic<double> g_VkFrucChainMs{0.0};

#endif

#ifdef Q_OS_ANDROID
extern "C" {
#include <libavcodec/jni.h>
#include <libavcodec/mediacodec.h>
}
#endif

// §SF-FREEZE（2026-09-28，Steam Frame G-α 凍結調查）：頭盔顯示中串流幾秒後定格，
// 當下 FFDecoder 執行緒停在 V4L2 poll、不再出幀、也收不了尾；decode-bench 以連發 IDR、
// 掉參考幀、扣 buffer 都重現不出來。下面三樣儀器用來分辨「app 扣住／漏掉了 capture
// buffer（活幀數逼近 buffer 總數）」還是「iris 自己停了（活幀數很低）」：
//   1. 解碼執行緒相位＋開始時間；
//   2. 每張解出的幀掛一個參照計數標記（串在 opaque_ref 上，libplacebo 的 clone、renderer
//      扣著的都算），統計目前還活著的解碼幀；
//   3. watchdog 執行緒：超過 1.5 s 沒出幀就印兩端相位與活幀數，平常每 10 s 印活幀數峰值。
// 純診斷，不改變解碼或渲染行為。
// §FREEZE-WIN（LD-006）：Windows 也開 1 與 3，但只記錄：不掛標記（liveFrames 印 -1）、不重建解碼器、不印 beat。
// 匿名 log 有外部使用者（AMD 內顯、D3D11VA、AV1 4K）兩次在開場約 1.4 秒定格，結束時才發現解碼執行緒停不下來，
// 而 Windows 沒有這個看門狗，看不出是卡在送封包、等輸出、交給 Pacer 還是繪製端。Windows 不自動重建，是因為卡住的
// renderer 會留著同一個視窗的 swapchain，新的可能建不起來，會從定格變成整場中斷；沒有在實機確認過就不自動做。
namespace {
enum DecoderPhase : int {
    DP_IDLE = 0,
    DP_WAIT_INPUT = 1,   // LiWaitForNextVideoFrame
    DP_SUBMIT = 2,       // submitDecodeUnit（avcodec_send_packet）
    DP_RECEIVE = 3,      // avcodec_receive_frame
    DP_TO_PACER = 4,     // m_Pacer->submitFrame
};
std::atomic<int> s_DecPhase {DP_IDLE};
std::atomic<uint64_t> s_DecPhaseSinceUs {0};
std::atomic<uint64_t> s_LastFrameOutUs {0};
std::atomic<int> s_LiveDecodedFrames {0};
std::atomic<int> s_LiveDecodedMax {0};
// §DEC-STUCK-RESET（2026-11-11）：連續幾次因為解碼執行緒卡在送封包而重建解碼器（解出任何一張就歸零）
std::atomic<int> s_StuckResets {0};
std::atomic<uint64_t> s_LastStuckUs {0};  // 上一次判定卡住的時間；隔很久才又卡住＝另一場，不算連續
// §VR-DEC-HANG：要求重建之前先記一筆，兩條規則（送封包 1.5 秒、VR 沒有進展）共用次數上限。回傳連續第幾次
[[maybe_unused]] int noteStuckReset(uint64_t now)
{
    // §REVIEW-1111：計數是行程全域的。超過一分鐘沒卡過＝已經是另一段（另一場串流），重新算；
    // 否則某一場用完 4 次之後，同一個行程之後的串流第一次卡住就直接放棄。
    const uint64_t lastStuck = s_LastStuckUs.exchange(now, std::memory_order_relaxed);
    if (lastStuck != 0 && now > lastStuck && now - lastStuck > 60000000ull) {
        s_StuckResets.store(0, std::memory_order_relaxed);
    }
    return s_StuckResets.fetch_add(1, std::memory_order_relaxed) + 1;
}

// §DEC-ABANDON（2026-11-11，§REVIEW-1111）：解碼執行緒卡在硬體解碼器裡被放生之後，FFmpegVideoDecoder 物件會被刪掉。
// 那條執行緒如果之後從 avcodec_send_packet／avcodec_receive_frame 醒來，接下去碰的全是已經釋放的成員。
// 做法：每條解碼執行緒開跑時把「這個實例的放生旗標」（shared_ptr，獨立於物件）存進 thread_local；會卡住的 FFmpeg 呼叫
// 一返回就先看旗標，被放生了就在原地永遠睡下去，不再碰 this（執行緒本來就已經 detach，行程結束時跟著消失）。
// 不是解碼執行緒呼叫的（測試解碼在主執行緒）thread_local 是空的，什麼都不做。
thread_local std::shared_ptr<FFmpegVideoDecoder::DecThreadGate> t_DecAbandoned;
inline void parkIfAbandoned()
{
    if (t_DecAbandoned && t_DecAbandoned->abandoned.load()) {
        t_DecAbandoned->parked.store(true);  // §REVIEW-1119：告訴 reset() 這條執行緒不會再碰物件
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DEC] an abandoned decoder thread came back from the hardware decoder - parking it for good");
        for (;;) {
            SDL_Delay(60000);
        }
    }
}
// §REVIEW-1119：解碼執行緒進出「可能卡很久的 FFmpeg 呼叫」時的交接。兩邊都是先寫自己的旗標、再讀對方的（seq_cst），
// 所以 reset() 立起 abandoned 之後，要嘛看得到 inBlocking，要嘛這條執行緒下一次檢查一定看得到 abandoned 而停住。
// 每幀多幾次原子寫入，沒有鎖也沒有配置。不是解碼執行緒呼叫的（測試解碼）thread_local 是空的，什麼都不做。
inline void decEnterBlocking()
{
    if (t_DecAbandoned) {
        t_DecAbandoned->inBlocking.store(true);
        parkIfAbandoned();
    }
}
inline void decLeaveBlocking()
{
    if (t_DecAbandoned) {
        t_DecAbandoned->inBlocking.store(false);
        parkIfAbandoned();
    }
}
// §REVIEW-1213 H11：送幀給 Pacer 的前後。Pacer 不是「可以放著不管的 FFmpeg 呼叫」，所以不算 inBlocking：
// 進去前已被放生就直接停住；出來後馬上檢查一次，被放生就停住，不再往下碰成員。
// reset() 等不到 gate 時看 inPacer 判斷是不是卡在 Pacer 裡（是的話不刪 Pacer）
inline void decEnterPacer()
{
    if (t_DecAbandoned) {
        t_DecAbandoned->inPacer.store(true);
        if (t_DecAbandoned->abandoned.load()) {
            t_DecAbandoned->inPacer.store(false);
            parkIfAbandoned();
        }
    }
}
inline void decLeavePacer()
{
    if (t_DecAbandoned) {
        t_DecAbandoned->inPacer.store(false);
        parkIfAbandoned();
    }
}
// dev：--vr-inject-dec-stuck 已經觸發過（整個行程只卡一次，重建後的解碼器照常運作）
std::atomic<bool> s_InjectStuckDone {false};

inline void setDecPhase(int phase)
{
    s_DecPhase.store(phase, std::memory_order_relaxed);
    s_DecPhaseSinceUs.store(LiGetMicroseconds(), std::memory_order_relaxed);
}

// 相位開始到現在幾毫秒（另一條執行緒剛好在更新時不會繞成天文數字）
inline unsigned long long phaseAgeMs(uint64_t nowUs, uint64_t sinceUs)
{
    return sinceUs != 0 && nowUs > sinceUs ? (unsigned long long)((nowUs - sinceUs) / 1000) : 0ull;
}

const char* decPhaseName(int phase)
{
    switch (phase) {
    case DP_WAIT_INPUT: return "waitInput";
    case DP_SUBMIT: return "submitPacket";
    case DP_RECEIVE: return "receiveFrame";
    case DP_TO_PACER: return "toPacer";
    default: return "idle";
    }
}

#ifndef Q_OS_WIN32
// 標記 buffer 釋放時（這張幀的所有參照都放掉了）活幀數減一，並放掉串接的舊 opaque_ref
void liveFrameTagFree(void* opaque, uint8_t* data)
{
    AVBufferRef* chained = (AVBufferRef*)opaque;
    av_buffer_unref(&chained);
    av_free(data);
    s_LiveDecodedFrames.fetch_sub(1, std::memory_order_relaxed);
}

void tagLiveDecodedFrame(AVFrame* frame)
{
    uint8_t* data = (uint8_t*)av_mallocz(1);
    if (data == nullptr) {
        return;
    }
    AVBufferRef* tag = av_buffer_create(data, 1, liveFrameTagFree, frame->opaque_ref, 0);
    if (tag == nullptr) {
        av_free(data);
        return;
    }
    frame->opaque_ref = tag;
    int live = s_LiveDecodedFrames.fetch_add(1, std::memory_order_relaxed) + 1;
    int prevMax = s_LiveDecodedMax.load(std::memory_order_relaxed);
    while (live > prevMax && !s_LiveDecodedMax.compare_exchange_weak(prevMax, live, std::memory_order_relaxed)) {
    }
}
#endif
}

// This is gross but it allows us to use sizeof()
#include "ffmpeg_videosamples.cpp"

#if defined(_WIN32) && defined(WSAEWOULDBLOCK)
// 防回歸：這個檔案的 AVERROR(EAGAIN) 必須是 CRT 的 errno，不能是 common-c
// PlatformSockets.h 的 WSA 版（見檔頭 VIPLE_MPQUIC include 的 push/pop_macro）
static_assert(EAGAIN != WSAEWOULDBLOCK, "EAGAIN must keep its CRT value in ffmpeg.cpp");
#endif

#define MAX_DECODER_PASS 2

#define MAX_SPS_EXTRA_SIZE 16

// §REVIEW-1127 qt_stream #1：單幀位元流的上限（原本只寫在 submitDecodeUnit 的一般解碼路徑裡）。
// PyroWave 分支也要先過這個檢查，所以拉到檔案層級兩處共用。pyrowave_decoder_bridge.cpp 有同值的一份。
static constexpr int64_t kMaxPacketBufferBytes = 64ll * 1024 * 1024;

#define FAILED_DECODES_RESET_THRESHOLD 20

// §K.4 — 一次性 Vulkan video decode queue 探測（啟動延遲防護）
//
// 在 AMD Vega (RADV) 等無 VK_QUEUE_VIDEO_DECODE_BIT_KHR 的 GPU 上，
// §J.3.c.1 的 Vulkan-first decoder cascade 每次嘗試都要建立完整的
// VkFrucRenderer + FFmpeg VkDevice stack (~2.5s/次，含 swapchain +
// shader 編譯 + teardown）。4 次失敗 × ~2.5s = ~10s 啟動黑屏才回退
// 到 VAAPI。此探測只跑一次 (~3ms)，快取結果後讓所有 Vulkan hwaccel
// 嘗試在無 decode queue 時直接跳過，VAAPI 立即命中。
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
static bool hasVulkanVideoDecodeQueue()
{
    static std::atomic<int> s_cached{-1};
    int c = s_cached.load(std::memory_order_acquire);
    if (c >= 0) return c != 0;

    bool found = false;
    uint32_t pdCount = 0;

    // 動態載入 Vulkan 函式庫、取得 vkGetInstanceProcAddr
    PFN_vkGetInstanceProcAddr pfnGIPA = nullptr;
#ifdef Q_OS_WIN32
    // §REVIEW-1111（第二輪）：只從系統目錄載入
    HMODULE vkLib = LoadLibraryExA("vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (vkLib)
        pfnGIPA = (PFN_vkGetInstanceProcAddr)GetProcAddress(vkLib, "vkGetInstanceProcAddr");
#else
    void* vkLib = dlopen("libvulkan.so.1", RTLD_LAZY);
    if (vkLib)
        pfnGIPA = (PFN_vkGetInstanceProcAddr)dlsym(vkLib, "vkGetInstanceProcAddr");
#endif

    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkDestroyInstance pfnDI = nullptr;

    if (pfnGIPA) {
        auto pfnCI = (PFN_vkCreateInstance)pfnGIPA(VK_NULL_HANDLE, "vkCreateInstance");
        if (pfnCI) {
            VkApplicationInfo ai = {};
            ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            ai.apiVersion = VK_API_VERSION_1_0;
            VkInstanceCreateInfo ici = {};
            ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
            ici.pApplicationInfo = &ai;

            if (pfnCI(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
                pfnDI = (PFN_vkDestroyInstance)pfnGIPA(inst, "vkDestroyInstance");
                auto pfnEPD = (PFN_vkEnumeratePhysicalDevices)
                    pfnGIPA(inst, "vkEnumeratePhysicalDevices");
                auto pfnQFP = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
                    pfnGIPA(inst, "vkGetPhysicalDeviceQueueFamilyProperties");

                if (pfnEPD && pfnQFP) {
                    pfnEPD(inst, &pdCount, nullptr);
                    if (pdCount > 0) {
                        std::vector<VkPhysicalDevice> pds(pdCount);
                        pfnEPD(inst, &pdCount, pds.data());
                        for (uint32_t d = 0; d < pdCount && !found; d++) {
                            uint32_t qfCount = 0;
                            pfnQFP(pds[d], &qfCount, nullptr);
                            std::vector<VkQueueFamilyProperties> qfs(qfCount);
                            pfnQFP(pds[d], &qfCount, qfs.data());
                            for (uint32_t q = 0; q < qfCount; q++) {
                                if (qfs[q].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
                                    found = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (pfnDI && inst) pfnDI(inst, nullptr);
    // 不 unload vkLib — renderer 稍後會用到

    s_cached.store(found ? 1 : 0, std::memory_order_release);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-VIDEO] §K.4 Vulkan video decode queue probe: %s "
                "(%u physical device%s checked)",
                found ? "FOUND" : "NOT FOUND",
                pdCount, pdCount == 1 ? "" : "s");
    return found;
}
#else
static inline bool hasVulkanVideoDecodeQueue() { return false; }
#endif

// §AV1-HW-GATE（2.1.31）：整台機器「一定沒有」AV1 硬體解碼時回 true，讓呼叫端跳過整輪硬解嘗試。
// GTX 1660 Ti 這類卡上那一輪要把每種 renderer 建起來又拆掉二十幾次，每次按下開始都卡 11～13.5 秒。
// 目前只做 Linux（實測到問題的平台）；Windows 的 Vulkan 優先路徑會不會同樣慢還沒量過。結果整個行程只查一次。
// 判斷規則（證據不完整一律當成「不確定」、照舊實測）在 av1hwgate.h。
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && defined(HAVE_LIBPLACEBO_VULKAN)
static bool probeProvesNoAv1Hardware()
{
    // render node 的 vendor：有內顯但沒裝它的 Vulkan 驅動時，Vulkan 看不到、VAAPI 卻可能解得了 AV1
    std::vector<uint32_t> nodeVendors;
    const QDir drm(QStringLiteral("/sys/class/drm"));
    const QStringList nodes = drm.entryList({ QStringLiteral("renderD*") }, QDir::Dirs | QDir::System | QDir::NoDotAndDotDot);
    for (const QString& node : nodes) {
        uint32_t vendor = 0;
        QFile f(drm.filePath(node) + QStringLiteral("/device/vendor"));
        if (f.open(QIODevice::ReadOnly)) {
            vendor = QString::fromLatin1(f.readAll()).trimmed().toUInt(nullptr, 0);
        }
        nodeVendors.push_back(vendor);
    }

    std::vector<Av1HwGate::Gpu> gpus;
    void* vkLib = dlopen("libvulkan.so.1", RTLD_LAZY);
    auto gipa = vkLib ? (PFN_vkGetInstanceProcAddr)dlsym(vkLib, "vkGetInstanceProcAddr") : nullptr;
    auto createInstance = gipa ? (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance") : nullptr;
    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    VkInstance inst = VK_NULL_HANDLE;
    if (createInstance && createInstance(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
        auto destroyInstance = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
        auto enumDevices = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
        auto getProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
        auto enumExts = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
        uint32_t count = 0;
        if (enumDevices && getProps && enumExts && enumDevices(inst, &count, nullptr) == VK_SUCCESS && count > 0) {
            std::vector<VkPhysicalDevice> devices(count);
            if (enumDevices(inst, &count, devices.data()) != VK_SUCCESS) {
                count = 0;
            }
            for (uint32_t i = 0; i < count; i++) {
                VkPhysicalDeviceProperties props = {};
                getProps(devices[i], &props);
                if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                    continue;
                }
                Av1HwGate::Gpu gpu;
                gpu.vendor = props.vendorID;
                gpu.driverMajor = Av1HwGate::nvidiaDriverMajor(props.driverVersion);
                uint32_t extCount = 0;
                if (enumExts(devices[i], nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
                    std::vector<VkExtensionProperties> exts(extCount);
                    // 列不完整（VK_INCOMPLETE）時 decodesH265 留 false，判斷端就不下結論
                    if (enumExts(devices[i], nullptr, &extCount, exts.data()) == VK_SUCCESS) {
                        for (uint32_t e = 0; e < extCount; e++) {
                            if (strcmp(exts[e].extensionName, "VK_KHR_video_decode_h265") == 0) {
                                gpu.decodesH265 = true;
                            }
                            else if (strcmp(exts[e].extensionName, "VK_KHR_video_decode_av1") == 0) {
                                gpu.decodesAv1 = true;
                            }
                        }
                    }
                }
                gpus.push_back(gpu);
            }
        }
        if (destroyInstance) {
            destroyInstance(inst, nullptr);
        }
    }
    // 不 unload vkLib — renderer 稍後會用到

    const bool none = Av1HwGate::provesNoAv1(gpus, nodeVendors);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-AV1-GATE] gpus=%d renderNodes=%d -> %s",
                (int)gpus.size(), (int)nodeVendors.size(),
                none ? "no AV1 hardware decoder on this machine, skipping the hardware attempts"
                     : "AV1 hardware decoding possible or unknown, probing normally");
    return none;
}

static bool provesNoAv1Hardware()
{
    static const bool s_None = probeProvesNoAv1Hardware();
    return s_None;
}
#else
static inline bool provesNoAv1Hardware() { return false; }
#endif

// §FLAT-FRUC-SRV（2026-12-01）：使用者選了「server 協力」補幀而且 server 接受了：
// Windows 預設走 D3D11 渲染路徑（SrvAssistFRUC），渲染器選 Vulkan 時走 VkFrucRenderer；Linux 一律走 VkFrucRenderer。
static inline bool srvAssistWantsD3D11()
{
#ifdef Q_OS_WIN32
    auto* prefs = StreamingPreferences::get(nullptr);
    // §FRUC-SRV-VK-WIN（2.1.95）：使用者選了 Vulkan 渲染器時留在 Vulkan，由 VkFrucRenderer 做主機協力（與 Linux 同一條路）
    return FlatMv::expected() && prefs && prefs->enableFrameInterpolation &&
           prefs->rendererSelection != StreamingPreferences::RS_VULKAN &&
           (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST ||
            prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
#else
    return false;
#endif
}

static inline bool srvAssistWantsVkFruc()
{
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WIN32)
    auto* prefs = StreamingPreferences::get(nullptr);
    return prefs && prefs->enableFrameInterpolation &&
           !(LiGetVrFlags() & VIPLE_VR_SF_ENABLED) &&
           (prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST ||
            prefs->frucBackend == StreamingPreferences::FB_SERVER_ASSIST_LL);
#else
    return false;
#endif
}

// §J.3.f integration (2026-05-04) — fold three env-var gates into Settings:
// when user picked RS_VULKAN, we now default to the Vulkan hwaccel decoder
// cascade + VkFrucRenderer routing.  Env vars become explicit overrides.
//
// VIPLE_USE_VK_DECODER controls the cascade probe order.  Three states:
//   * unset (default): follow user's renderer preference (RS_VULKAN → on)
//   * "1"            : force on regardless of preference
//   * "0"            : force off (debug / fallback to D3D11 cascade order)
static inline bool shouldPreferVulkanDecoderCascade()
{
    const char* e = SDL_getenv("VIPLE_USE_VK_DECODER");
    if (e) {
        Utils::logDevEnvOverride("VIPLE_USE_VK_DECODER");  // §F6 dev-only
        return SDL_atoi(e) != 0;
    }
    auto* prefs = StreamingPreferences::get(nullptr);
    return prefs &&
           (prefs->rendererSelection == StreamingPreferences::RS_VULKAN || srvAssistWantsVkFruc()) &&
           !srvAssistWantsD3D11();
}

// VIPLE_VK_FRUC_GENERIC controls which renderer is returned for vulkan
// hwaccel — VkFrucRenderer (FRUC capable) vs PlVkRenderer (libplacebo,
// no FRUC).  Same 3-state logic; default-on for RS_VULKAN since FRUC is
// the reason a user picks the Vulkan renderer.
static inline bool shouldUseVkFrucRendererForVulkanHwaccel()
{
    const char* e = SDL_getenv("VIPLE_VK_FRUC_GENERIC");
    if (e) {
        Utils::logDevEnvOverride("VIPLE_VK_FRUC_GENERIC");  // §F6 dev-only
        return SDL_atoi(e) != 0;
    }
    auto* prefs = StreamingPreferences::get(nullptr);
    return prefs &&
           (prefs->rendererSelection == StreamingPreferences::RS_VULKAN || srvAssistWantsVkFruc()) &&
           !srvAssistWantsD3D11();
}

// (§B Phase B 重啟 — shouldUseVkFrucForD3D11Composite 已移除)
// D3D11VA HEVC composite path 現在 auto-detect：
// RS_VULKAN + HEVC 走到 D3D11VA case → 代表 Vulkan HEVC decode 失敗
// → 改用 VkFrucRenderer(D3D11_HEVC) composite，讓 HEVC 也走 FRUC。
// RS_D3D11 / RS_SW → shouldUseVkFrucRendererForVulkanHwaccel() false
// → 走原本的 D3D11VARenderer，行為不變。
// Debug ablation mode 仍走 VIPLE_VKFRUC_D3D11_HEVC_MODE env var（dev-only）。

bool FFmpegVideoDecoder::isHardwareAccelerated()
{
    // §J.3.e.2.i.8 Phase 3d.3 — backend renderer reports native decode at a
    // per-codec granularity now (acceptsNativeDecode is true even when the
    // current codec falls through to FFmpeg, e.g. AV1 with submit gated off).
    // Use the finer-grained probe so the SystemProperties HW probe only
    // reports HW when an actual GPU decode pipeline is producing frames.
    if (m_PyroWaveBridge) {
        return true;
    }
    if (m_BackendRenderer && m_BackendRenderer->isNativelyDecodingCurrentCodec()) {
        return true;
    }
    return m_HwDecodeCfg != nullptr ||
            (getAVCodecCapabilities(m_VideoDecoderCtx->codec) & AV_CODEC_CAP_HARDWARE) != 0;
}

std::atomic<bool> FFmpegVideoDecoder::s_HwDecoderNomemSeen{false};
std::atomic<uint32_t> FFmpegVideoDecoder::s_AbandonedDecoderCount{0};

uint32_t FFmpegVideoDecoder::abandonedDecoderCount()
{
    return s_AbandonedDecoderCount.load(std::memory_order_acquire);
}

bool FFmpegVideoDecoder::hardwareDecoderNomemSeen()
{
    return s_HwDecoderNomemSeen.load(std::memory_order_acquire);
}

void FFmpegVideoDecoder::clearHardwareDecoderNomemSeen()
{
    s_HwDecoderNomemSeen.store(false, std::memory_order_release);
}

void FFmpegVideoDecoder::noteProcessHardwareNomem(const char* phase)
{
    // 行程只記第一次。後面的實例沿用，直到有硬體解碼器真的交出一張。
    if (s_HwDecoderNomemSeen.exchange(true)) {
        return;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DEC-NOMEM] hardware decoder reported out of memory during %s",
                phase);
}

int FFmpegVideoDecoder::failedDecodesResetThreshold() const
{
    // 硬體、出現過 ENOMEM、一張都還沒交出才縮短。解出過一張就回到 20。
    if (m_NomemHw.load(std::memory_order_relaxed) &&
            m_SawDecodeEnomem.load(std::memory_order_relaxed) &&
            !m_DecodedAnyFrame.load(std::memory_order_relaxed)) {
        return 3;
    }
    return FAILED_DECODES_RESET_THRESHOLD;
}

void FFmpegVideoDecoder::noteHardwareDecodeEnomem(int frameNumber)
{
    // 測試解碼（1280x720）與軟體解碼不記。硬體旗標在解碼執行緒開頭設好，
    // 這裡不再呼叫 isHardwareAccelerated()：失敗路徑不要再碰 renderer。
    if (!m_NomemHw.load(std::memory_order_relaxed)) {
        return;
    }
    noteProcessHardwareNomem("decode");
    m_SawDecodeEnomem.store(true, std::memory_order_release);
    // 同一個實例只印第一次。後面多半變成 Device busy，不是新的資訊。
    if (m_NomemLogged.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    int attempt = 1;
    if (Session* session = Session::get()) {
        attempt = session->hardwareDecoderNomemAttempt();
    }
    const char* name = "?";
    int w = 0;
    int h = 0;
    if (m_VideoDecoderCtx != nullptr) {
        if (m_VideoDecoderCtx->codec != nullptr && m_VideoDecoderCtx->codec->name != nullptr) {
            name = m_VideoDecoderCtx->codec->name;
        }
        w = m_VideoDecoderCtx->width;
        h = m_VideoDecoderCtx->height;
    }
    if (w <= 0 || h <= 0) {
        w = m_OriginalVideoWidth;
        h = m_OriginalVideoHeight;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DEC-NOMEM] decoder out of memory on frame %d (decoder=%s %dx%d) attempt=%d",
                frameNumber, name, w, h, attempt);
}

void FFmpegVideoDecoder::noteDecodedFrame()
{
    // 每一張都會進來。已經記過就返回，避免每張都做一次帶鎖的寫入。
    if (m_DecodedAnyFrame.load(std::memory_order_relaxed)) {
        return;
    }
    // 這個實例已經交出過一張。Session 的連續「開不起來」歸零。
    if (m_DecodedAnyFrame.exchange(true, std::memory_order_release)) {
        return;
    }
    // 只有硬體解碼器交出的第一張才清行程層級的 ENOMEM。軟體解碼成功不算。
    if (m_NomemHw.load(std::memory_order_relaxed)) {
        clearHardwareDecoderNomemSeen();
    }
    // §REVIEW-1215 R069：不成立——連續「開不起來」的計數是「任何解碼器交出一張就歸零」（session.h 的註解與
    // hardwareDecoderNomemGiveUp 的 decodedAnyFrame 分支都是這個定義），軟體解碼成功也算；只有上面行程層級的旗標限硬體。
    if (Session* session = Session::get()) {
        session->clearHardwareDecoderNomemFailures();
    }
}

FFmpegVideoDecoder::NomemFacts FFmpegVideoDecoder::nomemFacts() const
{
    NomemFacts facts;
    facts.hardware = m_NomemHw.load(std::memory_order_acquire);
    facts.sawEnomem = m_SawDecodeEnomem.load(std::memory_order_acquire);
    facts.consistentFailureReset = m_ConsistentFailureReset.load(std::memory_order_acquire);
    facts.decodedAnyFrame = m_DecodedAnyFrame.load(std::memory_order_acquire);
    return facts;
}

bool FFmpegVideoDecoder::isAlwaysFullScreen()
{
    return m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_FULLSCREEN_ONLY;
}

bool FFmpegVideoDecoder::isHdrSupported()
{
    return m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_HDR_SUPPORT;
}

void FFmpegVideoDecoder::setHdrMode(bool enabled)
{
    m_FrontendRenderer->setHdrMode(enabled);
}

bool FFmpegVideoDecoder::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    return m_FrontendRenderer->notifyWindowChanged(info);
}

int FFmpegVideoDecoder::getDecoderCapabilities()
{
    int capabilities;

    if (Utils::getEnvironmentVariableOverride("DECODER_CAPS", &capabilities)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using decoder capability override: 0x%x",
                    capabilities);
    }
    else {
        // Start with the backend renderer's capabilities
        capabilities = m_BackendRenderer->getDecoderCapabilities();

        if (!isHardwareAccelerated()) {
            // Slice up to 4 times for parallel CPU decoding, once slice per core
            int slices = qMin(MAX_SLICES, SDL_GetCPUCount());
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Encoder configured for %d slices per frame",
                        slices);
            capabilities |= CAPABILITY_SLICES_PER_FRAME(slices);

            // Enable HEVC RFI when using the FFmpeg software decoder
            capabilities |= CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC;

            // Enable AV1 RFI when using the libdav1d software decoder
            capabilities |= CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
        }
        else if (m_PyroWaveBridge) {
            capabilities = m_BackendRenderer ? m_BackendRenderer->getDecoderCapabilities() : 0;
        }
        else if (m_HwDecodeCfg == nullptr) {
            // Note: This is NOT an exhaustive list of all decoders
            // that Moonlight could pick. It will pick any working
            // decoder that matches the codec ID and outputs one of
            // the pixel formats that we have a renderer for.
            static const QMap<QString, int> nonHwaccelCodecInfo = {
                // H.264
                {"h264_mmal", 0},
                {"h264_rkmpp", 0},
                {"h264_nvv4l2", 0},
                {"h264_nvmpi", 0},
                {"h264_v4l2m2m", 0},
                {"h264_omx", 0},

                // HEVC
                {"hevc_rkmpp", 0},
                {"hevc_nvv4l2", CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC},
                {"hevc_nvmpi", 0},
                {"hevc_v4l2m2m", 0},
                {"hevc_omx", 0},

                // AV1
            };

            // We have a non-hwaccel hardware decoder. This will always
            // be using SDLRenderer/DrmRenderer/PlVkRenderer so we will
            // pick decoder capabilities based on the decoder name.
            capabilities = nonHwaccelCodecInfo.value(m_VideoDecoderCtx->codec->name, 0);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Using capabilities table for decoder: %s -> %d",
                        m_VideoDecoderCtx->codec->name,
                        capabilities);
        }
    }

    // We use our own decoder thread with the "pull" model. This cannot
    // be overridden using the by the user because it is critical to
    // our operation.
    capabilities |= CAPABILITY_PULL_RENDERER;

    return capabilities;
}

int FFmpegVideoDecoder::getDecoderColorspace()
{
    if (m_PyroWaveBridge) {
        return (m_VideoFormat & VIDEO_FORMAT_MASK_10BIT) ? COLORSPACE_REC_2020 : COLORSPACE_REC_709;
    }
    return m_FrontendRenderer->getDecoderColorspace();
}

int FFmpegVideoDecoder::getDecoderColorRange()
{
    return m_FrontendRenderer->getDecoderColorRange();
}

QSize FFmpegVideoDecoder::getDecoderMaxResolution()
{
    if (m_BackendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_1080P_MAX) {
        return QSize(1920, 1080);
    }
    else {
        // No known maximum
        return QSize(0, 0);
    }
}

// §VR-DUAL-EYE：這條執行緒上左眼的解碼器最後選了什麼格式（右眼要一樣）。v4l2m2m 在 open 時選、hwaccel 在解第一張時選，
// 兩個解碼器都是同一條執行緒先左後右；放在 thread_local 就不必在這裡碰可能已經釋放的 this
static thread_local AVPixelFormat t_LastFormat = AV_PIX_FMT_NONE;

enum AVPixelFormat FFmpegVideoDecoder::ffGetFormat(AVCodecContext* context,
                                                   const enum AVPixelFormat* pixFmts)
{
    // §REVIEW-1119：放生之後 this 已經釋放，FFmpeg 仍可能在卡住的 avcodec_* 裡面呼叫 get_format。
    // 旗標在 thread_local，不靠 this。已經放生就回 NONE，不要再碰 renderer。
    // 只在入口看一次不夠：prepareDecoderContextInGetFormat 會建硬體幀，可能比 reset() 的等待還久，
    // 返回後若再讀 decoder 就是使用已釋放的物件。進來時先把要用的欄位抄出來。放生只把成員清成空指標，
    // renderer 與 codec context 刻意不刪，抄到的指標在那次呼叫返回後仍有效。
    const auto abandoned = []() {
        return t_DecAbandoned && t_DecAbandoned->abandoned.load();
    };
    if (abandoned()) {
        return AV_PIX_FMT_NONE;
    }

    // get_format 是在 avcodec_* 裡面被叫的（阻塞區）。讀 decoder 的欄位前先離開阻塞區：reset() 看到的就是
    // 「正在跑我們的程式」，會等這幾行讀完；已經放生的話在這裡停住。讀完再回到阻塞區。
    decLeaveBlocking();
    FFmpegVideoDecoder* decoder = (FFmpegVideoDecoder*)context->opaque;
    const auto* hwCfg = decoder->m_HwDecodeCfg;
    const auto requiredFmt = decoder->m_RequiredPixelFormat;
    const int videoFormat = decoder->m_VideoFormat;
    auto* frontend = decoder->m_FrontendRenderer;
    auto* backend = decoder->m_BackendRenderer;
    decEnterBlocking();
    if (abandoned() || backend == nullptr) {
        return AV_PIX_FMT_NONE;
    }

    const AVPixelFormat *p;
    AVPixelFormat desiredFmt;

    if (hwCfg) {
        desiredFmt = hwCfg->pix_fmt;
    }
    else if (requiredFmt != AV_PIX_FMT_NONE) {
        desiredFmt = requiredFmt;
    }
    else if (frontend == nullptr) {
        return AV_PIX_FMT_NONE;
    }
    else {
        desiredFmt = frontend->getPreferredPixelFormat(videoFormat);
    }

    for (p = pixFmts; *p != AV_PIX_FMT_NONE; p++) {
        // Only match our hardware decoding codec or preferred SW pixel
        // format (if not using hardware decoding). It's crucial
        // to override the default get_format() which will try
        // to gracefully fall back to software decode and break us.
        if (*p == desiredFmt && backend->prepareDecoderContextInGetFormat(context, *p)) {
            if (abandoned()) {
                return AV_PIX_FMT_NONE;
            }
            return t_LastFormat = *p;
        }
    }

    // Failed to match the preferred pixel formats. Try non-preferred pixel format options
    // for non-hwaccel decoders if we didn't have a required pixel format to use.
    if (hwCfg == nullptr && requiredFmt == AV_PIX_FMT_NONE && frontend != nullptr) {
        for (p = pixFmts; *p != AV_PIX_FMT_NONE; p++) {
            if (frontend->isPixelFormatSupported(videoFormat, *p) &&
                    backend->prepareDecoderContextInGetFormat(context, *p)) {
                if (abandoned()) {
                    return AV_PIX_FMT_NONE;
                }
                return t_LastFormat = *p;
            }
        }
    }

    return AV_PIX_FMT_NONE;
}

bool FFmpegVideoDecoder::getTestFrameData(int videoFormat, const uint8_t** data, size_t* length)
{
    if (data == nullptr || length == nullptr) {
        return false;
    }

    // sizeof 可用，是因為 ffmpeg_videosamples.cpp 直接 #include 進這個編譯單元
    switch (videoFormat) {
    case VIDEO_FORMAT_H264:
        *data = k_H264TestFrame;
        *length = sizeof(k_H264TestFrame);
        return true;
    case VIDEO_FORMAT_H265:
        *data = k_HEVCMainTestFrame;
        *length = sizeof(k_HEVCMainTestFrame);
        return true;
    case VIDEO_FORMAT_H265_MAIN10:
        *data = k_HEVCMain10TestFrame;
        *length = sizeof(k_HEVCMain10TestFrame);
        return true;
    case VIDEO_FORMAT_AV1_MAIN8:
        *data = k_AV1Main8TestFrame;
        *length = sizeof(k_AV1Main8TestFrame);
        return true;
    case VIDEO_FORMAT_AV1_MAIN10:
        *data = k_AV1Main10TestFrame;
        *length = sizeof(k_AV1Main10TestFrame);
        return true;
    case VIDEO_FORMAT_H264_HIGH8_444:
        *data = k_h264High_444TestFrame;
        *length = sizeof(k_h264High_444TestFrame);
        return true;
    case VIDEO_FORMAT_H265_REXT8_444:
        *data = k_HEVCRExt8_444TestFrame;
        *length = sizeof(k_HEVCRExt8_444TestFrame);
        return true;
    case VIDEO_FORMAT_H265_REXT10_444:
        *data = k_HEVCRExt10_444TestFrame;
        *length = sizeof(k_HEVCRExt10_444TestFrame);
        return true;
    case VIDEO_FORMAT_AV1_HIGH8_444:
        *data = k_AV1High8_444TestFrame;
        *length = sizeof(k_AV1High8_444TestFrame);
        return true;
    case VIDEO_FORMAT_AV1_HIGH10_444:
        *data = k_AV1High10_444TestFrame;
        *length = sizeof(k_AV1High10_444TestFrame);
        return true;
    default:
        *data = nullptr;
        *length = 0;
        return false;
    }
}

bool FFmpegVideoDecoder::isVrSession() const
{
    return ((LiGetVrFlags() & VIPLE_VR_SF_ENABLED) != 0) || (m_VrTracker != nullptr);
}

void FFmpegVideoDecoder::recordHostSample(double hostMs)
{
    if (isVrSession() || hostMs < 0.0) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_2DPerfMutex);
    if (m_2DPerfHostSamples.size() < 4096) {
        m_2DPerfHostSamples.push_back(hostMs);
    }
}

void FFmpegVideoDecoder::recordRttSample(double rttMs)
{
    if (isVrSession() || rttMs < 0.0) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_2DPerfMutex);
    if (m_2DPerfRttSamples.size() < 4096) {
        m_2DPerfRttSamples.push_back(rttMs);
    }
}

void FFmpegVideoDecoder::recordDecodeSample(double decodeMs)
{
    if (isVrSession() || decodeMs < 0.0) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_2DPerfMutex);
    if (m_2DPerfDecodeSamples.size() < 4096) {
        m_2DPerfDecodeSamples.push_back(decodeMs);
    }
}

void FFmpegVideoDecoder::recordPacerRenderSamples(double queueMs, double renderMs, double totalMs)
{
    if (isVrSession()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_2DPerfMutex);
    if (queueMs >= 0.0 && m_2DPerfQueueSamples.size() < 4096) {
        m_2DPerfQueueSamples.push_back(queueMs);
    }
    if (renderMs >= 0.0 && m_2DPerfRenderSamples.size() < 4096) {
        m_2DPerfRenderSamples.push_back(renderMs);
    }
    if (totalMs >= 0.0 && m_2DPerfTotalSamples.size() < 4096) {
        m_2DPerfTotalSamples.push_back(totalMs);
    }
}

void FFmpegVideoDecoder::onPacerRendered(uint64_t beforeRender, uint64_t afterRender, const AVFrame* frame)
{
    // §VIPLE-2D-PERF：pkt_dts＝進 Pacer 佇列的時間（與 Pacer 既有統計同一個欄位）。
    // 「收到→顯示」需要每幀的收到時間，AVFrame 的 reordered_opaque 在 FFmpeg 7 已移除，之後另找欄位再補（目前印 n/a）
    const uint64_t pktDts = (uint64_t)frame->pkt_dts;
    const uint64_t enqUs = 0;
    const double queueMs = (pktDts > 0 && beforeRender >= pktDts) ? (double)(beforeRender - pktDts) / 1000.0 : -1.0;
    const double renderMs = (afterRender >= beforeRender) ? (double)(afterRender - beforeRender) / 1000.0 : -1.0;
    const double totalMs = (enqUs > 0 && afterRender >= enqUs) ? (double)(afterRender - enqUs) / 1000.0 : -1.0;
    recordPacerRenderSamples(queueMs, renderMs, totalMs);
}

void FFmpegVideoDecoder::log2DPerfSummary(uint64_t nowUs)
{
    if (isVrSession()) {
        return;
    }

    std::vector<double> hostCopy;
    std::vector<double> rttCopy;
    std::vector<double> decodeCopy;
    std::vector<double> queueCopy;
    std::vector<double> renderCopy;
    std::vector<double> totalCopy;
    uint32_t framesCount = 0;
    uint32_t netDropCount = 0;
    uint32_t pacerDropCount = 0;
    uint64_t elapsedUs = 0;

    {
        std::lock_guard<std::mutex> lock(m_2DPerfMutex);
        hostCopy = m_2DPerfHostSamples;
        rttCopy = m_2DPerfRttSamples;
        decodeCopy = m_2DPerfDecodeSamples;
        queueCopy = m_2DPerfQueueSamples;
        renderCopy = m_2DPerfRenderSamples;
        totalCopy = m_2DPerfTotalSamples;

        m_2DPerfHostSamples.clear();
        m_2DPerfRttSamples.clear();
        m_2DPerfDecodeSamples.clear();
        m_2DPerfQueueSamples.clear();
        m_2DPerfRenderSamples.clear();
        m_2DPerfTotalSamples.clear();

        framesCount = m_2DPerfFrames;
        netDropCount = m_2DPerfNetDrop;
        pacerDropCount = m_2DPerfPacerDrop;
        m_2DPerfFrames = 0;
        m_2DPerfNetDrop = 0;
        m_2DPerfPacerDrop = 0;

        elapsedUs = (m_2DPerfWindowStartUs != 0 && nowUs > m_2DPerfWindowStartUs)
            ? (nowUs - m_2DPerfWindowStartUs) : 0;
        m_2DPerfWindowStartUs = nowUs;
    }

    const double fps = (elapsedUs > 0)
        ? ((double)framesCount * 1000000.0 / (double)elapsedUs) : 0.0;

    auto formatP50P95Max = [](std::vector<double>& v, char* buf, size_t bufSize) {
        if (v.empty()) {
            snprintf(buf, bufSize, "n/a");
            return;
        }
        std::sort(v.begin(), v.end());
        size_t idx50 = (size_t)(0.50 * (double)(v.size() - 1) + 0.5);
        size_t idx95 = (size_t)(0.95 * (double)(v.size() - 1) + 0.5);
        if (idx50 >= v.size()) idx50 = v.size() - 1;
        if (idx95 >= v.size()) idx95 = v.size() - 1;
        snprintf(buf, bufSize, "%.2f/%.2f/%.2f", v[idx50], v[idx95], v.back());
    };

    auto formatP50P95 = [](std::vector<double>& v, char* buf, size_t bufSize) {
        if (v.empty()) {
            snprintf(buf, bufSize, "n/a");
            return;
        }
        std::sort(v.begin(), v.end());
        size_t idx50 = (size_t)(0.50 * (double)(v.size() - 1) + 0.5);
        size_t idx95 = (size_t)(0.95 * (double)(v.size() - 1) + 0.5);
        if (idx50 >= v.size()) idx50 = v.size() - 1;
        if (idx95 >= v.size()) idx95 = v.size() - 1;
        snprintf(buf, bufSize, "%.2f/%.2f", v[idx50], v[idx95]);
    };

    char hostBuf[48];
    char rttBuf[48];
    char decodeBuf[48];
    char queueBuf[48];
    char renderBuf[48];
    char totalBuf[48];

    formatP50P95Max(hostCopy, hostBuf, sizeof(hostBuf));
    formatP50P95(rttCopy, rttBuf, sizeof(rttBuf));
    formatP50P95Max(decodeCopy, decodeBuf, sizeof(decodeBuf));
    formatP50P95Max(queueCopy, queueBuf, sizeof(queueBuf));
    formatP50P95Max(renderCopy, renderBuf, sizeof(renderBuf));
    formatP50P95Max(totalCopy, totalBuf, sizeof(totalBuf));

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-2D-PERF] 10s: frames=%u fps=%.1f | host %s | rtt %s | decode %s | queue %s | render %s | total(recv->present) %s | netDrop=%u pacerDrop=%u",
                framesCount, fps, hostBuf, rttBuf, decodeBuf, queueBuf, renderBuf, totalBuf, netDropCount, pacerDropCount);
}

FFmpegVideoDecoder::FFmpegVideoDecoder(bool testOnly)
    : m_Pkt(av_packet_alloc()),
      m_VideoDecoderCtx(nullptr),
      m_RequiredPixelFormat(AV_PIX_FMT_NONE),
      m_HwDecodeCfg(nullptr),
      m_BackendRenderer(nullptr),
      m_FrontendRenderer(nullptr),
      m_ConsecutiveFailedDecodes(0),
      m_Pacer(nullptr),
      m_BwTracker(6, 200),  // [6 samples / 200ms window: faster adaptation vs original 10/250ms]
      m_FramesIn(0),
      m_FramesOut(0),
      m_LastFrameNumber(0),
      m_StreamFps(0),
      m_VideoFormat(0),
      m_NeedsSpsFixup(false),
      m_TestOnly(testOnly),
      m_CurrentTestMode(TestMode::TestFrameOnly),
      m_DecoderThread(nullptr),
      m_VrConsecutiveDecodeErrors(0)
{
    SDL_zero(m_ActiveWndVideoStats);
    SDL_zero(m_LastWndVideoStats);
    SDL_zero(m_GlobalVideoStats);

    SDL_AtomicSet(&m_DecoderThreadShouldQuit, 0);
}

FFmpegVideoDecoder::~FFmpegVideoDecoder()
{
    // §REVIEW-1119：m_NetRing 是解碼執行緒在 submitDecodeUnit 裡寫的。
    // 先讓 reset() 把那條執行緒停掉再讀，否則解構同時寫入是資料競態。
    // 放生時它可能還在寫，不要碰。
    const bool abandoned = reset();
    if (!abandoned) {
        vrLogVerifyFinal();
        // §LOGHYG-NET10 — teardown flush：凍結中退出（quit-during-freeze）時
        // 視窗不再 flip，ring 內「進入凍結前」的秒級樣本不 flush 就永遠消失
        // ——那正是事故屍檢最需要的斜坡。testOnly decoder 無 ring 資料不印。
        for (int i = m_NetRingCount; i >= 1; i--) {
            const NetSecondSample& s =
                m_NetRing[(m_NetRingHead - i + 2 * k_NetRingSize) % k_NetRingSize];
            if (!s.flushed) {
                logNetSecondLine(s, "(tail) ", "");
            }
        }
        m_NetRingCount = 0;
    }

    // §SF-PROBE（M2a）：串流 decoder 解構時關掉 `--dump-bitstream` 的檔案（印 closed 行）。
    // reset() 已經 join decoder 執行緒，這裡不會和 writeAccessUnit() 並行。decoder 若之後
    // 重建（例如 SDL_RENDER_DEVICE_RESET），下一個 AU 會另開 <base>-<n> 新檔。
    if (!m_TestOnly && BitstreamDump::isEnabled()) {
        BitstreamDump::close();
    }

    // Set log level back to default.
    // NB: We don't do this in reset() because we want
    // to preserve the log level across reset() during
    // test initialization.
    av_log_set_level(AV_LOG_INFO);

    av_packet_free(&m_Pkt);
    // §PERF-1113：pool 本身有參照計數，還被解碼器扣著的緩衝區（例如被放生的解碼執行緒）歸還之後才真的釋放
    av_buffer_pool_uninit(&m_PktBufPool);
}

IFFmpegRenderer* FFmpegVideoDecoder::getBackendRenderer()
{
    return m_BackendRenderer;
}

// §VR-DEC-HANG（2026-12-23）：解碼器已知卡死時，關閉它（v4l2m2m 是對驅動停串流、放掉緩衝區）也可能不回來；在主執行緒上做
// 會連視窗、結束串流一起卡住。改在另一條執行緒關，等不到就留給它：那條執行緒只碰 job 裡的東西，不碰這個物件。
// 回 false＝還沒關完，呼叫端要把 renderer 留著（解碼器 context 還引用它的裝置），跟放生解碼執行緒時一樣。
bool FFmpegVideoDecoder::closeDecodersWithTimeout(int timeoutMs)
{
    struct Job {
        AVCodecContext* left;
        AVCodecContext* right;
        AVPacket* rightPkt;
        std::atomic<bool> done {false};
        void run()
        {
            avcodec_free_context(&left);
            avcodec_free_context(&right);
            av_packet_free(&rightPkt);
            done.store(true);
        }
    };
    auto job = std::make_shared<Job>();
    job->left = m_VideoDecoderCtx;
    job->right = m_RightCtx;
    job->rightPkt = m_RightPkt;
    m_VideoDecoderCtx = nullptr;
    m_RightCtx = nullptr;
    m_RightPkt = nullptr;

    auto* arg = new std::shared_ptr<Job>(job);  // 執行緒自己的一份參照，用完由它放掉
    SDL_ThreadFunction closeProc = [](void* p) -> int {
        std::unique_ptr<std::shared_ptr<Job>> own((std::shared_ptr<Job>*)p);
        (*own)->run();
        return 0;
    };
    SDL_Thread* closer = SDL_CreateThread(closeProc, "DecClose", arg);
    if (closer == nullptr) {
        delete arg;
        job->run();
        return true;
    }
    SDL_DetachThread(closer);
    for (int waited = 0; !job->done.load() && waited < timeoutMs; waited += 5) {
        SDL_Delay(5);
    }
    return job->done.load();
}

bool FFmpegVideoDecoder::reset()
{
    // Terminate the decoder thread before doing anything else.
    // It might be touching things we're about to free.
    // §DEC-JOIN-TIMEOUT（2026-11-09）：最多等 3 秒。11-09 頭盔實測：硬體解碼器（v4l2m2m／iris）整場 0 張解出時，解碼執行緒卡在
    // avcodec_receive_frame 裡的 v4l2 poll（FFmpeg 的 v4l2m2m 用無限等待），SDL_WaitThread 永遠不回來，串流結束不了、
    // 程式也關不掉。等不到就放生這條執行緒，並且留著它可能還會碰到的東西（解碼器 context、Pacer、renderer）不釋放
    bool abandoned = false;
    bool gateMissed = false;  // §REVIEW-1213 H11：放生了，但等不到那條執行緒停在安全的位置
    bool stuckInPacer = false;
    const bool closeMayHang = m_DecoderKnownStuck.load();  // §VR-DEC-HANG：下面 join 完就歸零，先留一份
    if (m_DecoderThread != nullptr) {
        SDL_AtomicSet(&m_DecoderThreadShouldQuit, 1);
        LiWakeWaitForVideoFrame();
        // §DEC-STUCK-RESET：看門狗已經確認它卡在送封包（1.5 秒沒回來）時不必再等 3 秒，給 200 ms 就放掉
        const int joinLimitMs = m_DecoderKnownStuck.load() ? 200 : 3000;
        for (int waited = 0; !m_DecoderThreadExited.load() && waited < joinLimitMs; waited += 10) {
            SDL_Delay(10);
        }
        if (m_DecoderThreadExited.load()) {
            SDL_WaitThread(m_DecoderThread, NULL);
        }
        else {
            abandoned = true;
            const uint64_t stuckNowUs = LiGetMicroseconds();
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DEC] decoder thread did not stop within %d ms (stuck in the hardware decoder) - leaving it and "
                        "its decoder objects behind (frames in=%d out=%d dec=%s %llu ms render=%s %llu ms renderQueue=%d lastOut=%llu ms ago)",
                        joinLimitMs, m_FramesIn, m_FramesOut,
                        decPhaseName(s_DecPhase.load(std::memory_order_relaxed)),
                        phaseAgeMs(stuckNowUs, s_DecPhaseSinceUs.load(std::memory_order_relaxed)),
                        FreezeDiag::renderPhaseName(FreezeDiag::renderPhase()),
                        phaseAgeMs(stuckNowUs, FreezeDiag::renderPhaseSinceUs()),
                        FreezeDiag::renderQueueDepth(),
                        phaseAgeMs(stuckNowUs, s_LastFrameOutUs.load(std::memory_order_relaxed)));
            // §DEC-ABANDON：那條執行緒之後醒來就原地停住，不會再碰這個物件；之後的執行緒用新的旗標
            // §REVIEW-1119：立起旗標之後，等它確定在 FFmpeg 裡（inBlocking）或已經停住（parked）才往下釋放。
            // 它若正在跑我們的程式（例如剛從 FFmpeg 回來、正要送幀給 Pacer），幾毫秒內就會走到下一個檢查點。
            // 最多再等 2 秒；還是等不到＝卡在別的地方，照舊往下做（log 會留一行）。這段期間它自己結束了就正常 join。
            m_AbandonFlag->abandoned.store(true);
            int gateWaitMs = 0;
            while (!m_AbandonFlag->inBlocking.load() && !m_AbandonFlag->parked.load() &&
                   !m_DecoderThreadExited.load() && gateWaitMs < 2000) {
                SDL_Delay(2);
                gateWaitMs += 2;
            }
            if (m_DecoderThreadExited.load()) {
                SDL_WaitThread(m_DecoderThread, NULL);
                abandoned = false;
            }
            else {
                if (!m_AbandonFlag->inBlocking.load() && !m_AbandonFlag->parked.load()) {
                    gateMissed = true;
                    stuckInPacer = m_AbandonFlag->inPacer.load();
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-DEC] abandoned decoder thread is neither inside FFmpeg nor parked after %d ms%s - "
                                "keeping the pacer, PyroWave bridge and frame queues alive",
                                gateWaitMs, stuckInPacer ? " (it is inside Pacer::submitFrame)" : "");
                }
                SDL_DetachThread(m_DecoderThread);
                s_AbandonedDecoderCount.fetch_add(1, std::memory_order_release);
            }
            m_AbandonFlag = std::make_shared<DecThreadGate>();
        }
        SDL_AtomicSet(&m_DecoderThreadShouldQuit, 0);
        m_DecoderThread = nullptr;
        m_DecoderKnownStuck.store(false);
    }

    // §SF-FREEZE：放在解碼執行緒 join 之後停，解碼執行緒卡住時 watchdog 會繼續回報
    if (m_FreezeWatchdogThread != nullptr) {
        SDL_AtomicSet(&m_FreezeWatchdogQuit, 1);
        SDL_SemPost(m_FreezeWatchdogWake);
        SDL_WaitThread(m_FreezeWatchdogThread, NULL);
        SDL_AtomicSet(&m_FreezeWatchdogQuit, 0);
        m_FreezeWatchdogThread = nullptr;
    }
    if (m_FreezeWatchdogWake != nullptr) {
        SDL_DestroySemaphore(m_FreezeWatchdogWake);
        m_FreezeWatchdogWake = nullptr;
    }

    m_FramesIn = m_FramesOut = 0;
    // §REVIEW-1213 H11：gate 失敗時那條執行緒可能正在讀寫佇列，不清（漏掉，物件解構時一起放）
    if (!gateMissed) {
        m_FrameInfoQueue.clear();
    }
    // §PERF-1113：正常情況 submitDecodeUnit 送完就放掉了；只有解碼執行緒卡在 avcodec_send_packet 裡被放生時這裡還留著
    // 一份參照（FFmpeg 進函式時已經自己加了參照，這裡放掉不影響它）。清掉，免得重用這個物件時測試幀帶著舊的 buf
    // §REVIEW-1119：放生時那條執行緒可能還在 avcodec_send_packet 裡。契約是返回前這顆 AVPacket 都要留著，
    // 所以不改欄位、也不 free。成員改指新的空 packet，舊的跟著那條執行緒漏掉。
    // 配置失敗也要改指空指標。留著舊指標的話，解構函式的 av_packet_free 會把還在用的那顆放掉。
    if (abandoned) {
        m_Pkt = av_packet_alloc();
    }
    else if (m_Pkt != nullptr && m_Pkt->buf != nullptr) {
        av_buffer_unref(&m_Pkt->buf);
        m_Pkt->data = nullptr;
        m_Pkt->size = 0;
    }
    if (!gateMissed) {
        while (!m_PyroWaveFrameQueue.isEmpty()) {
            AVFrame* pwFrame = m_PyroWaveFrameQueue.dequeue();
            av_frame_free(&pwFrame);
        }
    }
    if (abandoned) {
        // §REVIEW-1213 H11：放生的執行緒可能卡在 submitDecodeUnit 裡（inBlocking），bridge 留給它、刻意漏掉
        (void)m_PyroWaveBridge.release();
    }
    else {
        m_PyroWaveBridge.reset();
    }

    // §VR-DUAL-EYE：右眼跟著左眼一起拆。配到一半的影像現在放掉；解碼器本身在下面和左眼的一起釋放（Pacer 還可能拿著它的影像）
    // §REVIEW-1215 R069：不修——gate 失敗（放生的執行緒既不在 FFmpeg 裡也沒停住）時，這裡的 m_DualQueue、上面的
    // m_DecoderThreadShouldQuit 歸零與 bridge release、下面把各個 ctx／renderer 指標清空，那條執行緒理論上都還碰得到。
    // 只擋 m_DualQueue.clear() 會和緊接著歸零的 m_DualOutstanding 對不上；整段要改成「gate 失敗就什麼都不碰」，
    // 而這個物件之後可能被重用（renderer 挑選中途的 reset），得在頭盔與雙眼硬體上造出卡住的情況才驗得了。
    m_DualQueue.clear();
    m_DualPendingErr = 0;
    m_DualOutstanding[0] = m_DualOutstanding[1] = 0;
    m_DualStallTriggered = false;
    m_RightParamSets.clear();

    // §VR：m_VrTracker 刻意不在這裡清——reset() 也會在 initialize() 的 renderer
    // cascade 中途被呼叫（例如「Not reusing test decoder」），清掉會讓 VR 配對
    // 靜默失效。它只在 initialize() 開頭重建，decoder 解構時才釋放（印 final 統計）。
    m_VrConsecutiveDecodeErrors = 0;

    // §DEC-ABANDON：Pacer 只有我們自己的程式會用（submitFrame），放生的執行緒醒來就停住、不會再送幀，所以照常刪掉。
    // 原本放生時留著不刪，它的繪製執行緒還在跑、還會寫這個物件的統計並呼叫 onRendered（捕捉了 this）——物件隨後就被釋放。
    // 解碼器 context 與 renderer 仍然留著：卡在 FFmpeg 裡的那條執行緒返回前還會用到它們。
    // §REVIEW-1213 H11：gate 失敗而且它卡在 Pacer::submitFrame 裡（通常是繪製執行緒握著佇列鎖卡在 GPU）時不刪：
    // 刪了它回來就碰已釋放的 Pacer，而解構子也會等那條卡住的繪製執行緒。漏掉這個 Pacer
    // §REVIEW-1215 R069：不修——漏掉的 Pacer 仍拿著 &m_ActiveWndVideoStats 與捕捉 this 的 onRendered，解碼器隨後被釋放，
    // 它再畫出或丟掉一幀就寫到已釋放的記憶體。要讓 Pacer 自己持有統計並能原子地斷開回呼（pacer.h／pacer.cpp，
    // 繪製執行緒現在是不加鎖讀這兩個欄位）；這條路徑只在繪製執行緒卡在 GPU 超過 5 秒時才走到，沒有辦法重現來驗。
    if (m_Pacer != nullptr) {
        const DecAbandonPolicy::PacerTeardownAction pacerAction =
            DecAbandonPolicy::decidePacerTeardown(abandoned, stuckInPacer);
        if (pacerAction == DecAbandonPolicy::PacerTeardownAction::DetachAndLeak) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DEC] leaking the pacer: the abandoned decoder thread is still inside it");
            m_Pacer->stopForAbandonedDecoder(0, true);
        }
        else if (pacerAction == DecAbandonPolicy::PacerTeardownAction::StopWithTimeoutAndLeak) {
            // §DEC-ABANDON-EXIT：D3D11 繪製執行緒也會拿 m_ContextLock；解碼執行緒卡在硬體解碼器時
            // delete m_Pacer 會永久死鎖在 SDL_WaitThread(m_RenderThread)。改為先斷開統計／回呼並限時停止，一律不 delete
            const Pacer::AbandonStopResult pacerRes =
                m_Pacer->stopForAbandonedDecoder(DecAbandonPolicy::kPacerAbandonStopTimeoutMs, false);
            if (!pacerRes.vsyncStopped || !pacerRes.renderStopped) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-DEC] pacer thread(s) did not stop within %d ms (vsync=%s render=%s) - leaving the pacer behind",
                            DecAbandonPolicy::kPacerAbandonStopTimeoutMs,
                            pacerRes.vsyncStopped ? "stopped" : "stuck",
                            pacerRes.renderStopped ? "stopped" : "stuck");
            }
        }
        else {
            delete m_Pacer;
        }
    }
    m_Pacer = nullptr;

    {
        std::lock_guard<std::mutex> lock(m_2DPerfMutex);
        m_2DPerfHostSamples.clear();
        m_2DPerfRttSamples.clear();
        m_2DPerfDecodeSamples.clear();
        m_2DPerfQueueSamples.clear();
        m_2DPerfRenderSamples.clear();
        m_2DPerfTotalSamples.clear();
        m_2DPerfFrames = 0;
        m_2DPerfNetDrop = 0;
        m_2DPerfPacerDrop = 0;
        m_2DPerfWindowStartUs = 0;
    }

    // This must be called after deleting Pacer because it
    // may be holding AVFrames to free in its destructor.
    // However, it must be called before deleting the IFFmpegRenderer
    // since the codec context may be referencing objects that we
    // need to delete in the renderer destructor.
    if (!abandoned) {
#if defined(Q_OS_ANDROID) && defined(HAVE_XR_VIDEO)
        if (m_VideoDecoderCtx != nullptr &&
            m_VideoDecoderCtx->hwaccel_context != nullptr &&
            dynamic_cast<XrAhbBackend*>(m_BackendRenderer) != nullptr) {
            av_mediacodec_default_free(m_VideoDecoderCtx);
        }
#endif
        if (!closeMayHang) {
            avcodec_free_context(&m_VideoDecoderCtx);
            avcodec_free_context(&m_RightCtx);  // §VR-DUAL-EYE（平常是空的）
            av_packet_free(&m_RightPkt);
        }
        else if (!closeDecodersWithTimeout(1000)) {
            // §VR-DEC-HANG：從這裡起跟放生解碼執行緒同一種處理：renderer 不釋放、行程結束時跳過靜態解構
            abandoned = true;
            s_AbandonedDecoderCount.fetch_add(1, std::memory_order_release);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-DECHANG] closing the hung decoder did not finish within 1000 ms - leaving it behind");
        }
    }
    m_VideoDecoderCtx = nullptr;
    m_RightCtx = nullptr;  // 放生時和左眼一樣留給那條執行緒
    m_RightPkt = nullptr;

    if (m_CurrentTestMode != TestMode::TestFrameOnly) {
        Session::get()->getOverlayManager().setOverlayRenderer(nullptr);
    }

    // If we have a separate frontend renderer, free that first
    // §DEC-JOIN-TIMEOUT：放生的解碼執行緒解出影格時會交給 renderer，留著不釋放
    if (!abandoned) {
        if (m_FrontendRenderer != m_BackendRenderer) {
            delete m_FrontendRenderer;
        }

        delete m_BackendRenderer;
    }

    m_FrontendRenderer = m_BackendRenderer = nullptr;

    if (m_CurrentTestMode != TestMode::TestFrameOnly) {
        logVideoStats(m_GlobalVideoStats, "Global video stats");
    }
    else {
        // Test-only decoders can't have any frames submitted
        SDL_assert(m_GlobalVideoStats.totalFrames == 0);
    }
    return abandoned;
}

bool FFmpegVideoDecoder::initializeRendererInternal(IFFmpegRenderer* renderer, PDECODER_PARAMETERS params)
{
    if (renderer->getRendererType() != IFFmpegRenderer::RendererType::Unknown &&
            m_FailedRenderers.find(renderer->getRendererType()) != m_FailedRenderers.end()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Skipping '%s' due to prior failure",
                    renderer->getRendererName());
        return false;
    }

    if (!renderer->initialize(params)) {
        if (renderer->getInitFailureReason() == IFFmpegRenderer::InitFailureReason::NoSoftwareSupport) {
            m_FailedRenderers.insert(renderer->getRendererType());

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "'%s' failed to initialize. It will not be tried again.",
                        renderer->getRendererName());
        }

        return false;
    }

    return true;
}

bool FFmpegVideoDecoder::createFrontendRenderer(PDECODER_PARAMETERS params, bool useAlternateFrontend)
{
    bool glIsSlow;
    bool vulkanIsSlow;

    if (!Utils::getEnvironmentVariableOverride("GL_IS_SLOW", &glIsSlow)) {
#ifdef GL_IS_SLOW
        glIsSlow = true;
#else
        glIsSlow = WMUtils::isGpuSlow();
#endif
    }

    if (!Utils::getEnvironmentVariableOverride("VULKAN_IS_SLOW", &vulkanIsSlow)) {
#ifdef VULKAN_IS_SLOW
        vulkanIsSlow = true;
#else
        vulkanIsSlow = WMUtils::isGpuSlow();
#endif
    }

    Q_UNUSED(glIsSlow);
    Q_UNUSED(vulkanIsSlow);

#ifdef HAVE_XR_VIDEO
    // §VR M3a X2：XR 虛擬螢幕——有 XrContext 且影像路徑可用時先試 XrRenderer（backend 照常解碼，
    // frontend 把幀交給 XR frame thread）。initialize 失敗就照原本流程選平面 frontend；testRenderFrame
    // 失敗由 cascade 處理（軟體格式也 map 不了時 XrVideo 會被標成不可用，之後都走平面）。
    if (params->xr != nullptr && XrRenderer::available(params->xr)) {
        m_FrontendRenderer = new XrRenderer(params->xr, m_BackendRenderer);
        if (initializeRendererInternal(m_FrontendRenderer, params)) {
            return true;
        }
        delete m_FrontendRenderer;
        m_FrontendRenderer = nullptr;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] XrRenderer init failed - using the flat frontend");
    }
#endif

    // §F6 — Linux renderer 決策：linuxVideoFrontend（auto/vulkan/egl）只決定
    // frontend。preferPlVkFrontend 在非 Linux 平台恆為 false，x86_64 非 Zink
    // 的 AUTO 也是 false，所以下面所有以它為條件的分支在這些平台上都不會
    // 走到，順序與 1.5.276 以前完全相同。
    bool preferPlVkFrontend = false;
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    if (useAlternateFrontend && m_BackendRenderer->getRendererType() != IFFmpegRenderer::RendererType::Vulkan) {
        auto* lvfPrefs = StreamingPreferences::get(nullptr);
        preferPlVkFrontend = lvfPrefs && lvfPrefs->shouldPreferVulkanVideoFrontend();
    }
#endif
    Q_UNUSED(preferPlVkFrontend);

    // For cases where we're already using Vulkan Video decoding, always use the Vulkan renderer too.
    // The alternate frontend logic is primarily for cases where a different renderer like EGL or DRM
    // may provide additional performance or HDR capabilities. Neither of these are true for Vulkan.
    if (useAlternateFrontend && m_BackendRenderer->getRendererType() != IFFmpegRenderer::RendererType::Vulkan) {
        if (params->videoFormat & VIDEO_FORMAT_MASK_10BIT) {
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
            // §F6 — 決策為 PlVk 時，即使 GPU 被判定為慢也先試 PlVk（不先試 DRM）
            if (!vulkanIsSlow || preferPlVkFrontend) {
                // The Vulkan renderer can also handle HDR with a supported compositor. We prefer
                // rendering HDR with Vulkan if possible since it's more fully featured than DRM.
                m_FrontendRenderer = new PlVkRenderer(false, m_BackendRenderer);
                if (initializeRendererInternal(m_FrontendRenderer, params) && (m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_HDR_SUPPORT)) {
                    return true;
                }
                delete m_FrontendRenderer;
                m_FrontendRenderer = nullptr;
            }
#endif

#ifdef HAVE_DRM
            // If we're trying to stream HDR, we need to use the DRM renderer in direct
            // rendering mode so it can set the HDR metadata on the display. EGL does
            // not currently support this (and even if it did, Mesa and Wayland don't
            // currently have protocols to actually get that metadata to the display).
            if (m_BackendRenderer->canExportDrmPrime()) {
                m_FrontendRenderer = new DrmRenderer(AV_HWDEVICE_TYPE_NONE, m_BackendRenderer);
                if (initializeRendererInternal(m_FrontendRenderer, params) && (m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_HDR_SUPPORT)) {
                    return true;
                }
                delete m_FrontendRenderer;
                m_FrontendRenderer = nullptr;
            }
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
            // §F6 — preferPlVkFrontend 時上面已經試過同一個 PlVk，不重試
            if (vulkanIsSlow && !preferPlVkFrontend) {
                // Try Vulkan even if it's slow because we have no other renderer
                // that can display HDR properly on Linux.
                m_FrontendRenderer = new PlVkRenderer(false, m_BackendRenderer);
                if (initializeRendererInternal(m_FrontendRenderer, params) && (m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_HDR_SUPPORT)) {
                    return true;
                }
                delete m_FrontendRenderer;
                m_FrontendRenderer = nullptr;
            }
#endif
        }
        else
        {
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
            // PREFER_VULKAN=1 保留為 dev-only 覆寫（§F6）；正式設定改走
            // linuxVideoFrontend（preferPlVkFrontend）
            Utils::logDevEnvOverride("PREFER_VULKAN");
            if (qgetenv("PREFER_VULKAN") == "1" || preferPlVkFrontend) {
                m_FrontendRenderer = new PlVkRenderer(false, m_BackendRenderer);
                if (initializeRendererInternal(m_FrontendRenderer, params)) {
                    return true;
                }
                delete m_FrontendRenderer;
                m_FrontendRenderer = nullptr;
            }
#endif
        }

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §F6 — 10-bit 時上面只接受「可 HDR」的 PlVk / DRM。決策為 PlVk 時，
        // 在退回 EGL 之前再試一次不要求 HDR 的 PlVk（兩者都是 SDR 顯示，
        // 但 PlVk 才是 Frame 要走的 frontend）。
        if (preferPlVkFrontend && (params->videoFormat & VIDEO_FORMAT_MASK_10BIT)) {
            m_FrontendRenderer = new PlVkRenderer(false, m_BackendRenderer);
            if (initializeRendererInternal(m_FrontendRenderer, params)) {
                return true;
            }
            delete m_FrontendRenderer;
            m_FrontendRenderer = nullptr;
        }
#endif

#ifdef HAVE_EGL
        // Try EGLRenderer if GL is not slow on this platform
        if (!glIsSlow && m_BackendRenderer->canExportEGL()) {
            m_FrontendRenderer = new EGLRenderer(m_BackendRenderer);
            if (initializeRendererInternal(m_FrontendRenderer, params)) {
                return true;
            }
            delete m_FrontendRenderer;
            m_FrontendRenderer = nullptr;
        }
#endif

        // If we made it here, we failed to create the EGLRenderer
        return false;
    }

    if (m_BackendRenderer->isDirectRenderingSupported()) {
        // The backend renderer can render to the display
        m_FrontendRenderer = m_BackendRenderer;
    }
    else {
        // The backend renderer cannot directly render to the display, so
        // we will create an SDL or DRM renderer to draw the frames.

#ifdef HAVE_DRM
        if (glIsSlow || vulkanIsSlow) {
            // Try DrmRenderer first if we have a slow GPU
            m_FrontendRenderer = new DrmRenderer(AV_HWDEVICE_TYPE_NONE, m_BackendRenderer);
            if (initializeRendererInternal(m_FrontendRenderer, params)) {
                return true;
            }
            delete m_FrontendRenderer;
            m_FrontendRenderer = nullptr;
        }
#endif

#ifdef HAVE_EGL
        // We explicitly skipped EGL in the GL_IS_SLOW case above.
        // If DRM didn't work either, try EGL now.
        if (glIsSlow && m_BackendRenderer->canExportEGL()) {
            m_FrontendRenderer = new EGLRenderer(m_BackendRenderer);
            if (initializeRendererInternal(m_FrontendRenderer, params)) {
                return true;
            }
            delete m_FrontendRenderer;
            m_FrontendRenderer = nullptr;
        }
#endif

        m_FrontendRenderer = new SdlRenderer();
        if (!initializeRendererInternal(m_FrontendRenderer, params)) {
            return false;
        }
    }

    return true;
}

bool FFmpegVideoDecoder::completeInitialization(const AVCodec* decoder, enum AVPixelFormat requiredFormat, PDECODER_PARAMETERS params, TestMode testMode, bool useAlternateFrontend)
{
    // In test-only mode, we should only see test frames
    SDL_assert(!m_TestOnly || testMode != TestMode::NoTesting);
    m_TestDecodeHwFailed = false;  // §DEC-VERBOSE-RETEST

    // Create the frontend renderer based on the capabilities of the backend renderer
    if (!createFrontendRenderer(params, useAlternateFrontend)) {
        return false;
    }

    m_RequiredPixelFormat = requiredFormat;
    m_OriginalVideoWidth = params->width;
    m_OriginalVideoHeight = params->height;
    m_StreamFps = params->frameRate;
    m_VideoFormat = params->videoFormat;
    m_CurrentTestMode = testMode;
    // §REVIEW-1215 R069：不成立——只測試的實例也會走到這裡，但留不下後果：能力探測在 /launch 之前，就算上一場留下的
    // expected 還是 true 而被改到，/launch 前後的 setExpected() 會把 codec 與停用狀態整個重設；/launch 之後建立的
    // 測試實例（另建測試解碼器、重建解碼器）用的都是同一個協商好的 videoFormat。
    // §FLAT-FRUC-SRV：向量包裝方式跟 codec 有關（0=H.264、1=HEVC、2=AV1、-1=其他）
    FlatMv::setCodec((params->videoFormat & VIDEO_FORMAT_MASK_AV1)  ? 2 :
                     (params->videoFormat & VIDEO_FORMAT_MASK_H265) ? 1 :
                     (params->videoFormat & VIDEO_FORMAT_MASK_H264) ? 0 : -1);

    // Don't bother initializing Pacer if we're not actually going to render
    if (testMode != TestMode::TestFrameOnly) {
        m_Pacer = new Pacer(m_FrontendRenderer, &m_ActiveWndVideoStats);
        if (!isVrSession()) {
            m_Pacer->onRendered = [this](uint64_t b, uint64_t a, const AVFrame* f) { onPacerRendered(b, a, f); };
        }
        // §VR M3a X5（設計 §2.4 ⑥）：XR 模式的顯示節拍由 XR frame thread 決定，Pacer 只轉交幀、
        // 不取視窗的 vsync 來源（無頭 offscreen 時也取不到，舊寫法會讓整組 renderer 初始化失敗）
        const bool xrPacingOff = params->xr != nullptr;
        if (!m_Pacer->initialize(params->window, params->frameRate,
                                 !xrPacingOff &&
                                 (params->enableFramePacing || (params->enableVsync && (m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_FORCE_PACING))))) {
            return false;
        }
    }

    m_VideoDecoderCtx = avcodec_alloc_context3(decoder);
    if (!m_VideoDecoderCtx) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to allocate video decoder context");
        return false;
    }

    // Always request low delay decoding
    m_VideoDecoderCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;

    // Allow display of corrupt frames and frames missing references
    m_VideoDecoderCtx->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
    m_VideoDecoderCtx->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;

    // Report decoding errors to allow us to request a key frame
    //
    // With HEVC streams, FFmpeg can drop a frame (hwaccel->start_frame() fails)
    // without telling us. Since we have an infinite GOP length, this causes artifacts
    // on screen that persist for a long time. It's easy to cause this condition
    // by using NVDEC and delaying 100 ms randomly in the render path so the decoder
    // runs out of output buffers.
    m_VideoDecoderCtx->err_recognition = AV_EF_EXPLODE;

    // Multi-threading for software decoding.
    //
    // Historically Moonlight set FF_THREAD_SLICE + thread_count = min(MAX_SLICES,
    // CPU) — appropriate for H.264/HEVC where the server encodes N slices and
    // the client farms them across N worker threads.  AV1 fundamentally has no
    // "slices" in the same sense (tile_groups + frame-level parallelism) and
    // libdav1d's internal threading model manages its own workers (it carries
    // AV_CODEC_CAP_OTHER_THREADS — FF_THREAD_* flags are inert, only
    // thread_count is honored as the total worker pool).  Capping at 4 leaves
    // 1080p120 AV1 SW visibly thread-starved (verified by [VIPLE-VKFRUC-Stats]
    // p95=16.32ms vs HEVC's 12.50ms on the same baseline).  Give libdav1d more
    // cores so it can run frame-threading + tile-threading in parallel.
    if (!isHardwareAccelerated()) {
        const int cpus = SDL_GetCPUCount();
        if (m_VideoDecoderCtx->codec_id == AV_CODEC_ID_AV1) {
            // libdav1d carries AV_CODEC_CAP_OTHER_THREADS — FFmpeg's MT layer is
            // bypassed; libdav1d manages its own workers.  thread_count seeds
            // the worker pool size which it auto-splits between frame and tile
            // threads.  We cap at 8 (4 frame × 2 tile) for 1080p — empirically
            // the knee of the curve.  thread_type=FF_THREAD_FRAME is no-op for
            // OTHER_THREADS codecs but set for self-documentation.
            //
            // Critical for low-jitter output cadence: cap libdav1d's internal
            // frame queue with `max_frame_delay=1`.  Default (0=auto) lets
            // libdav1d batch up to N frames behind the dispatcher, which then
            // emits them in bursts from avcodec_receive_frame().  With
            // max_frame_delay=1 libdav1d holds at most 1 frame, so output
            // cadence matches input cadence (~8.33ms at 120fps).
            m_VideoDecoderCtx->thread_type  = FF_THREAD_FRAME;
            m_VideoDecoderCtx->thread_count = qMin(8, cpus);
            av_opt_set_int(m_VideoDecoderCtx->priv_data, "max_frame_delay", 1, 0);
        }
        else if (m_VideoDecoderCtx->codec_id == AV_CODEC_ID_HEVC) {
            // libavcodec HEVC SW decoder.  At 1440p120 the original
            // FF_THREAD_SLICE × MAX_SLICES=4 throttled to ~60fps because
            // server-side NVENC may emit fewer slices than we requested
            // and slice threads sit idle.  FF_THREAD_FRAME parallelizes
            // across frames (each decoded on its own pool thread) — total
            // throughput then limited by aggregate CPU, not per-frame
            // single-thread latency.  Adds ~thread_count frames of latency
            // (acceptable for streaming, Pacer already buffers).
            m_VideoDecoderCtx->thread_type  = FF_THREAD_FRAME;
            m_VideoDecoderCtx->thread_count = qMin(8, cpus);
        }
        else {
            // H.264 etc. — slice threading was sufficient at 1080p120 and
            // 1440p120 in measurement.  Keep status quo until proven needed.
            m_VideoDecoderCtx->thread_type  = FF_THREAD_SLICE;
            m_VideoDecoderCtx->thread_count = qMin(MAX_SLICES, cpus);
        }
        const char* threadTypeStr;
        switch (m_VideoDecoderCtx->thread_type) {
            case FF_THREAD_FRAME:                  threadTypeStr = "FRAME"; break;
            case FF_THREAD_SLICE:                  threadTypeStr = "SLICE"; break;
            case FF_THREAD_FRAME|FF_THREAD_SLICE:  threadTypeStr = "FRAME|SLICE"; break;
            default:                               threadTypeStr = "?"; break;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-SW-THREAD] codec=%s thread_type=%s thread_count=%d "
                    "max_frame_delay=%s (cpus=%d)",
                    decoder->name, threadTypeStr,
                    m_VideoDecoderCtx->thread_count,
                    m_VideoDecoderCtx->codec_id == AV_CODEC_ID_AV1 ? "1" : "default",
                    cpus);
    }
    else {
        // No threading for HW decode
        m_VideoDecoderCtx->thread_count = 1;
    }

    // Setup decoding parameters
    m_VideoDecoderCtx->width = params->width;
    m_VideoDecoderCtx->height = params->height;
    m_VideoDecoderCtx->get_format = ffGetFormat;
    m_VideoDecoderCtx->pkt_timebase.num = 1;
    // §VR：pts 帶的是 frameNumber。v4l2m2m 經 v4l2_buffer.timestamp（微秒）來回換算，
    // timebase 設 1/1000000 才是恆等換算（vr_architecture.md §2.3）
    m_VideoDecoderCtx->pkt_timebase.den = m_VrTracker ? 1000000 : 90000;

    // §J.3.f latency tune (round 1: 2026-05-03; round 3: 2026-05-09 §J.3.e.2.i.10b) —
    // FFmpeg's vulkan_decode.c puts the AV1 codec in `dedicated_dpb` mode
    // (separate output pool vs DPB pool), giving a pool size of
    // `max_ref + 1 + extra_hw_frames`.  Pacer downstream holds K frames,
    // so steady-state decode-ahead pipeline depth = pool_size − K.  At
    // 90 fps each frame in that depth = ~11 ms latency.
    //
    // Round 1 (2026-05-03) found AV1 at extra_hw_frames=4 (the default)
    // ran ~9 frames ahead → 75–100 ms decodeMeanMs observed.  Cutting
    // extra_hw_frames to 1 collapsed the depth → ~5 ms, 20× faster.
    // The same round annotated HEVC as "in-place decode (DPB == output),
    // 0.3 ms per frame" — assumption based on driver advertising
    // VK_VIDEO_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR.
    //
    // Round 3 (2026-05-09): live-stream telemetry on RTX 3060 Laptop
    // (NV driver 596.x) + 1080p HEVC + Vulkan path showed a stable
    // decodeMeanMs ≈ 100 ms regardless of FRUC chain time (chain 5 ms
    // at 128 dim or 19 ms at 256x256 — same 100 ms).  That rules out
    // GPU compute oversubscription, queue contention, slot count, and
    // FRUC chain.  The pattern (depth-bound latency independent of
    // chain) matches exactly what AV1 hit in round 1 — meaning HEVC is
    // ALSO running in dedicated_dpb mode on this driver/FFmpeg combo,
    // contradicting the round 1 assumption.
    //
    // Fix: apply the proven `extra_hw_frames = 1` setting to ALL codec
    // paths, not just AV1.  This collapses the decode-ahead depth from
    // ~9 frames → ~1 frame for any codec that ends up in dedicated_dpb
    // mode.  When the codec actually IS in-place (e.g. older drivers),
    // the smaller pool is harmless because in-place mode doesn't use
    // extra_hw_frames for pipeline depth.
    //
    // Round 2 attempts (kept for archival; round 3 supersedes):
    //   * extra_hw_frames=0 → 5→6.7ms steady + 78ms startup spike (pool
    //     starves Pacer on hold spike).
    //   * extra_hw_frames=2 + FLAG2_FAST → best moment 2.9ms but variance
    //     to 10ms; high jitter.
    //   * extra_hw_frames=1 + FLAG2_FAST → 5.3–6.3ms; FAST flag had no
    //     measurable effect.
    //   * EXPORT_DATA_FILM_GRAIN → unstable, no improvement.
    //
    // 5 ms is the architectural floor for dedicated_dpb on NV driver
    // (DPB→output copy cost).  To push lower needs either an ffmpeg
    // patch (force in-place when driver advertises COINCIDE) or a
    // different GPU.
    // §J.3.e.2.i.10b Round 3 (2026-05-09) — set to 1 for all codecs (was
    // PACER_MAX_OUTSTANDING_FRAMES=4).  Round 4 (extra_hw_frames=8) was
    // tried + reverted: bigger pool didn't lower decodeMeanMs because
    // consumer-bound (FRUC chain ~20ms vs server slot 11-25ms) means
    // pool just fills up + frames sit waiting in pool.  Round 3's
    // smaller pool keeps depth lower (less time-in-pool per frame),
    // even if it occasionally stalls.
    //
    // Real fix to decode latency is architectural (Path D: AVFrame
    // early-release after cmdCopyImageToBuffer, requires render-pass +
    // descriptor refactor so fragment shader doesn't sample vkf->img[0]
    // for real frame display; deferred).
    m_VideoDecoderCtx->extra_hw_frames = 1;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VK-VIDEO] §J.3.e.2.i.10b extra_hw_frames=1 (was %d) — "
                "all codecs.  Round 4 (=8) tried + reverted (no effect).",
                PACER_MAX_OUTSTANDING_FRAMES);

    // For non-hwaccel decoders, set the pix_fmt to hint to the decoder which
    // format should be used. This is necessary for certain decoders like the
    // out-of-tree nvv4l2dec decoders for L4T platforms. We do not do this
    // for hwaccel decoders because it causes the AV1 Vulkan video decoder in
    // FFmpeg 7.0-8.0 to incorrectly believe ff_get_format() was called.
    // See #1511.
    if (m_HwDecodeCfg == nullptr) {
        m_VideoDecoderCtx->pix_fmt = (requiredFormat != AV_PIX_FMT_NONE) ?
            requiredFormat : m_FrontendRenderer->getPreferredPixelFormat(params->videoFormat);
    }

    AVDictionary* options = nullptr;

    // Allow the backend renderer to attach data to this decoder
    if (!m_BackendRenderer->prepareDecoderContext(m_VideoDecoderCtx, &options)) {
        av_dict_free(&options);  // §REVIEW-1111（第二輪）
        return false;
    }

    // The V4L2M2M decoders are one of the rare non-hwaccel decoders that allocates
    // hardware frames under the hood. We need to adjust the number of buffers it
    // allocates to ensure it allocates enough for our use case, but not too many.
    // Normal hwaccel decoders will examine the codec/bitstream and the value we
    // set in extra_hw_frames to determine how many buffers are required.
    if (QString::fromUtf8(decoder->name).endsWith("_v4l2m2m", Qt::CaseInsensitive)) {
        // 2 buffers for incoming compressed video data
        av_dict_set_int(&options, "num_output_buffers", 2, 0);

        // 4 ref frames + what pacer holds + a working surface for each output
        //
        // NB: The reason we allocate 4 ref frames and not 16 (H.264 maximum)
        // is because V4L2M2M decoders have reference frame invalidation disabled
        // for compatibility, so we will never actually need 16 reference frames.
        av_dict_set_int(&options, "num_capture_buffers", 4 + PACER_MAX_OUTSTANDING_FRAMES + 2, 0);
    }

    QString optionVarName = QString("%1_AVOPTIONS").arg(decoder->name).toUpper();
    QByteArray optionVarValue = qgetenv(optionVarName.toUtf8());
    if (!optionVarValue.isNull()) {
        // §F6 — %s_AVOPTIONS 是 dev-only 覆寫
        Utils::logDevEnvOverride(optionVarName.toUtf8().constData());
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Applying FFmpeg option overrides for %s: %s",
                    decoder->name,
                    optionVarValue.constData());
        av_dict_parse_string(&options, optionVarValue, "=", ":", 0);
    }

    // Nobody must override our ffGetFormat
    SDL_assert(m_VideoDecoderCtx->get_format == ffGetFormat);

    // Stash a pointer to this object in the context
    SDL_assert(m_VideoDecoderCtx->opaque == nullptr);
    m_VideoDecoderCtx->opaque = this;

    // §DEC-NOMEM：先問硬體。avcodec_open2 失敗會把 ctx->codec 清掉；
    // v4l2m2m 沒有 m_HwDecodeCfg，失敗後再呼叫 isHardwareAccelerated() 會碰到空指標。
    const bool hwDecoderAtOpen = isHardwareAccelerated();
    // §VR-DUAL-EYE：右眼的解碼器用同一組選項（avcodec_open2 會把認得的拿走，所以先複製）
    AVDictionary* rightOptions = nullptr;
    const auto rightOptionsGuard = qScopeGuard([&rightOptions]() { av_dict_free(&rightOptions); });
    const bool openRight = m_VrDual && testMode != TestMode::TestFrameOnly;
    if (openRight) {
        av_dict_copy(&rightOptions, options, 0);
    }
    int err = avcodec_open2(m_VideoDecoderCtx, decoder, &options);
    av_dict_free(&options);
    if (err < 0) {
        if (err == AVERROR(ENOMEM) && hwDecoderAtOpen) {
            noteProcessHardwareNomem("open");
        }
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to open decoder for format: %x",
                     params->videoFormat);
        return false;
    }
    if (openRight && !vrDualOpenRight(decoder, &rightOptions)) {
        return false;
    }

    // FFMpeg doesn't completely initialize the codec until the codec
    // config data comes in. This would be too late for us to change
    // our minds on the selected video codec, so we'll do a trial run
    // now to see if things will actually work when the video stream
    // comes in.
    //
    // §J.3.e.2.i.8 Phase 3 — when the backend renderer can decode this codec
    // natively (skipping FFmpeg's libavcodec entirely), the FFmpeg test
    // packet path is irrelevant and may fail spuriously even when the real
    // streaming path will work fine (e.g. AV1 with our native VK decode +
    // libdav1d as a Pacer drive).  Bypass just the test packet body; do NOT
    // mutate testMode itself — TestFrameOnly probes rely on it staying
    // TestFrameOnly so the function returns BEFORE the "real init" block
    // (prepareToRender, setOverlayRenderer, etc.) at the bottom runs.
    const bool skipFFmpegTestPacket = (testMode != TestMode::NoTesting
        && m_BackendRenderer && m_BackendRenderer->acceptsNativeDecode());
#ifdef Q_OS_ANDROID
    // §P2-AV1（12-12）：Quest 的 c2.qti.av1.decoder 不吃我們的 160-byte 合成 AV1 測試幀
    // （送 5 次、每次等 100 ms 都沒有輸出，之後整批輸入緩衝被當成 unknown buffer 丟掉），
    // 但 MediaCodec 本身開得起來（raw.size 也從 sequence header 拿到 1280x720）。
    // 這裡只跳過合成幀的測試解碼，真正的串流幀照常走；第一次真實解碼失敗仍走既有錯誤路徑。
    const bool skipAndroidAv1MediacodecTest = testMode != TestMode::NoTesting &&
        (params->videoFormat & VIDEO_FORMAT_MASK_AV1) && m_VideoDecoderCtx->codec != nullptr &&
        QString::fromUtf8(m_VideoDecoderCtx->codec->name).contains(QStringLiteral("mediacodec"));
#else
    const bool skipAndroidAv1MediacodecTest = false;
#endif
#ifdef Q_OS_ANDROID
    // §VR-AV1-DEFAULT：跳過測試解碼之後，「開得起來」就等於「有硬體解碼」，所以開起來的必須真的是硬體。
    // isHardwareAccelerated() 在這裡分不出來（FFmpeg 的 *_mediacodec 一律標 AV_CODEC_CAP_HARDWARE）。分得出來的是 FFmpeg 自己：
    // 有 JavaVM 時它從 MediaCodecList 挑、略過 MediaCodecInfo.isSoftwareOnly() 的（mediacodec_wrapper.c 的
    // ff_AMediaCodecList_getCodecNameByType；Java 版 client 的 MediaCodecHelper 也是這個判斷），沒有硬體的就開不起來、
    // 走不到這裡。JavaVM 沒登記成功時它改用 NDK 的 createDecoderByType，可能拿到系統內附的軟體 AV1 解碼器而且看不出來
    // → 當成沒有硬體，不提 AV1（VR 用 HEVC）
    if (skipAndroidAv1MediacodecTest && av_jni_get_java_vm(nullptr) == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-QUEST-XR] no JavaVM registered with FFmpeg: cannot tell whether %s is a hardware decoder - not using AV1",
                    m_VideoDecoderCtx->codec->name);
        return false;
    }
#endif
    if (skipFFmpegTestPacket) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] Test decode SKIPPED — backend renderer "
                    "claims native decode (format=0x%x, testMode=%d)",
                    params->videoFormat, (int)testMode);
    }
#ifdef Q_OS_ANDROID
    else if (skipAndroidAv1MediacodecTest) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] Test decode SKIPPED — Android mediacodec AV1 (%s) does not take the synthetic frame; "
                    "the real stream is validated on the first decoded frame",
                    m_VideoDecoderCtx->codec->name);
    }
#endif
    if (testMode != TestMode::NoTesting && !skipFFmpegTestPacket && !skipAndroidAv1MediacodecTest) {
        switch (params->videoFormat) {
        case VIDEO_FORMAT_H264:
            m_Pkt->data = (uint8_t*)k_H264TestFrame;
            m_Pkt->size = sizeof(k_H264TestFrame);
            break;
        case VIDEO_FORMAT_H265:
            m_Pkt->data = (uint8_t*)k_HEVCMainTestFrame;
            m_Pkt->size = sizeof(k_HEVCMainTestFrame);
            break;
        case VIDEO_FORMAT_H265_MAIN10:
            m_Pkt->data = (uint8_t*)k_HEVCMain10TestFrame;
            m_Pkt->size = sizeof(k_HEVCMain10TestFrame);
            break;
        case VIDEO_FORMAT_AV1_MAIN8:
            m_Pkt->data = (uint8_t*)k_AV1Main8TestFrame;
            m_Pkt->size = sizeof(k_AV1Main8TestFrame);
            break;
        case VIDEO_FORMAT_AV1_MAIN10:
            m_Pkt->data = (uint8_t*)k_AV1Main10TestFrame;
            m_Pkt->size = sizeof(k_AV1Main10TestFrame);
            break;
        case VIDEO_FORMAT_H264_HIGH8_444:
            m_Pkt->data = (uint8_t*)k_h264High_444TestFrame;
            m_Pkt->size = sizeof(k_h264High_444TestFrame);
            break;
        case VIDEO_FORMAT_H265_REXT8_444:
            m_Pkt->data = (uint8_t*)k_HEVCRExt8_444TestFrame;
            m_Pkt->size = sizeof(k_HEVCRExt8_444TestFrame);
            break;
        case VIDEO_FORMAT_H265_REXT10_444:
            m_Pkt->data = (uint8_t*)k_HEVCRExt10_444TestFrame;
            m_Pkt->size = sizeof(k_HEVCRExt10_444TestFrame);
            break;
        case VIDEO_FORMAT_AV1_HIGH8_444:
            m_Pkt->data = (uint8_t*)k_AV1High8_444TestFrame;
            m_Pkt->size = sizeof(k_AV1High8_444TestFrame);
            break;
        case VIDEO_FORMAT_AV1_HIGH10_444:
            m_Pkt->data = (uint8_t*)k_AV1High10_444TestFrame;
            m_Pkt->size = sizeof(k_AV1High10_444TestFrame);
            break;
        default:
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "No test frame for format: %x",
                         params->videoFormat);
            return false;
        }

        AVFrame* frame = av_frame_alloc();
        if (!frame) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to allocate frame");
            return false;
        }

        // Some decoders won't output on the first frame, so we'll submit
        // a few test frames if we get an EAGAIN error.
        for (int retries = 0; retries < 5; retries++) {
            // Most FFmpeg decoders process input using a "push" model.
            // We'll see those fail here if the format is not supported.
            err = avcodec_send_packet(m_VideoDecoderCtx, m_Pkt);
            if (err < 0) {
                av_frame_free(&frame);
                char errorstring[512];
                av_strerror(err, errorstring, sizeof(errorstring));
                // open 已成功，codec 還在，這裡問硬體跟下面既有的 log 一樣安全。
                const bool hw = isHardwareAccelerated();
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-DIAG] Test decode FAILED (avcodec_send_packet): %s (format=0x%x hw=%d)",
                            errorstring, params->videoFormat, hw);
                if (err == AVERROR(ENOMEM) && hw) {
                    noteProcessHardwareNomem("test decode");  // §DEC-NOMEM
                }
                m_TestDecodeHwFailed = hw && err != AVERROR(ENOMEM);  // §DEC-VERBOSE-RETEST
                return false;
            }

            // A few FFmpeg decoders (h264_mmal) process here using a "pull" model.
            // Those decoders will fail here if the format is not supported.
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(62, 28, 100)
            err = avcodec_receive_frame_flags(m_VideoDecoderCtx, frame,
                                              AV_CODEC_RECEIVE_FRAME_FLAG_SYNCHRONOUS);
#else
            err = avcodec_receive_frame(m_VideoDecoderCtx, frame);
#endif
            if (err == AVERROR(EAGAIN)) {
                // Wait a little while to let the hardware work
                SDL_Delay(100);
            }
            else {
                // Done!
                break;
            }
        }

        if (err < 0) {
            char errorstring[512];
            av_strerror(err, errorstring, sizeof(errorstring));
            const bool hw = isHardwareAccelerated();
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] Test decode FAILED (avcodec_receive_frame): %s (format=0x%x hw=%d)",
                        errorstring, params->videoFormat, hw);
            if (err == AVERROR(ENOMEM) && hw) {
                noteProcessHardwareNomem("test decode");  // §DEC-NOMEM：open 已成功才會走到這裡
            }
            m_TestDecodeHwFailed = hw && err != AVERROR(ENOMEM);  // §DEC-VERBOSE-RETEST
            av_frame_free(&frame);
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] Test decode SUCCEEDED for format=0x%x hw=%d pixfmt=%d",
                    params->videoFormat, isHardwareAccelerated(), frame->format);

        // Allow the renderer to do any validation it wants on this frame
        if (!m_FrontendRenderer->testRenderFrame(frame)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Test decode failed (testRenderFrame)");
            av_frame_free(&frame);
            return false;
        }

        av_frame_free(&frame);

        // Flush the codec to prepare for the real stream if we're
        // going to use this decoder instance for streaming later
        if (testMode == TestMode::TestFrame) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Test decode successful");
            avcodec_flush_buffers(m_VideoDecoderCtx);
        }
    }

    if (testMode != TestMode::TestFrameOnly) {
        if ((params->videoFormat & VIDEO_FORMAT_MASK_H264) &&
                !(m_BackendRenderer->getDecoderCapabilities() & CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Using H.264 SPS fixup");
            m_NeedsSpsFixup = true;
        }
        else {
            m_NeedsSpsFixup = false;
        }

        // Tell overlay manager to use this frontend renderer
        Session::get()->getOverlayManager().setOverlayRenderer(m_FrontendRenderer);

        // Allow the renderer to perform final preparations for rendering
        m_FrontendRenderer->prepareToRender();

        // Only create the decoder thread when instantiating the decoder for real. It will use APIs from
        // moonlight-common-c that can only be legally called with an established connection.
        m_DecoderThreadExited.store(false);
        m_DecoderThread = SDL_CreateThread(FFmpegVideoDecoder::decoderThreadProcThunk, "FFDecoder", (void*)this);
        if (m_DecoderThread == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create decoder thread: %s", SDL_GetError());
            // §REVIEW-1111（第二輪）：這個 renderer 接下來會被釋放，別讓浮層管理器留著它的指標
            Session::get()->getOverlayManager().setOverlayRenderer(nullptr);
            return false;
        }

        // 上一個 decoder 實例的最後出幀時間與相位不能拿來判定這一個凍結
        s_LastFrameOutUs.store(0, std::memory_order_relaxed);
        setDecPhase(DP_IDLE);
        m_FreezeWatchdogWake = SDL_CreateSemaphore(0);
        if (m_FreezeWatchdogWake != nullptr) {
            m_FreezeWatchdogThread = SDL_CreateThread(FFmpegVideoDecoder::freezeWatchdogThunk, "FreezeWD", (void*)this);
        }

        if (m_FrontendRenderer->getRendererType() != m_BackendRenderer->getRendererType()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Renderer '%s' with '%s' backend chosen",
                        m_FrontendRenderer->getRendererName(),
                        m_BackendRenderer->getRendererName());
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Renderer '%s' chosen",
                        m_FrontendRenderer->getRendererName());
        }

#ifdef Q_OS_ANDROID
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-QUEST-XR] decoder=%s fmt=0x%x %dx%d@%d frontend=%s backend=%s",
                    decoder->name, params->videoFormat, params->width, params->height, params->frameRate,
                    m_FrontendRenderer->getRendererName(), m_BackendRenderer->getRendererName());
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §FRUC-444-NOTICE（2026-11-04）：開了補幀但串流是 4:4:4 時，D3D11VA 解不了（NVIDIA 回 Operation not permitted），
        // 會改由 Vulkan 解碼＋libplacebo 顯示，而這條路沒有補幀——原本默默不作用。通知 session 顯示提示
        {
            auto* frucPrefs = StreamingPreferences::get(nullptr);
            if (frucPrefs != nullptr && frucPrefs->enableFrameInterpolation &&
                    !(LiGetVrFlags() & VIPLE_VR_SF_ENABLED) &&
                    (params->videoFormat & VIDEO_FORMAT_MASK_YUV444) &&
                    dynamic_cast<PlVkRenderer*>(m_FrontendRenderer) != nullptr &&
                    Session::get() != nullptr) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC] frame interpolation unavailable: YUV 4:4:4 stream (format 0x%x) is rendered by libplacebo, which has no FRUC",
                            params->videoFormat);
                Session::get()->notifyInterpolation(FrucSession::Reason::Yuv444);
            }
        }
#endif

#ifdef Q_OS_LINUX
        // §F6 — G-α 驗收用摘要：decoder / 像素格式 / frontend / isGpuSlow
        // （fullscreenFlag 與 matchVideo 由 session.cpp 的 [VIPLE-LNXFE] 記錄）
        {
            const char* frontendName = m_FrontendRenderer->getRendererName();
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
            if (dynamic_cast<PlVkRenderer*>(m_FrontendRenderer) != nullptr) {
                frontendName = "PlVk";
            }
            else if (dynamic_cast<VkFrucRenderer*>(m_FrontendRenderer) != nullptr) {
                frontendName = "VkFruc";
            }
#endif
            AVPixelFormat fmt = (requiredFormat != AV_PIX_FMT_NONE) ? requiredFormat
                                                                    : m_VideoDecoderCtx->pix_fmt;
            const char* fmtName = av_get_pix_fmt_name(fmt);
            // 轉大寫以對齊 G-α 條件字樣（例如 fmt=DRM_PRIME）
            const QByteArray fmtUpper = QByteArray(fmtName ? fmtName : "auto").toUpper();
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-LNXFE] decoder=%s fmt=%s frontend=%s backend=%s isGpuSlow=%d",
                        decoder->name,
                        fmtUpper.constData(),
                        frontendName,
                        m_BackendRenderer->getRendererName(),
                        WMUtils::isGpuSlow() ? 1 : 0);
        }
#endif
    }

    return true;
}

void FFmpegVideoDecoder::addVideoStats(VIDEO_STATS& src, VIDEO_STATS& dst)
{
    dst.receivedFrames += src.receivedFrames;
    dst.decodedFrames += src.decodedFrames;
    dst.renderedFrames += src.renderedFrames;
    dst.totalFrames += src.totalFrames;
    dst.networkDroppedFrames += src.networkDroppedFrames;
    dst.pacerDroppedFrames += src.pacerDroppedFrames;
    dst.hostRepeatFrames += src.hostRepeatFrames;
    dst.totalReassemblyTimeUs += src.totalReassemblyTimeUs;
    dst.totalDecodeTimeUs += src.totalDecodeTimeUs;
    dst.totalPacerTimeUs += src.totalPacerTimeUs;
    dst.totalRenderTimeUs += src.totalRenderTimeUs;
    dst.frucInterpolatedFrames += src.frucInterpolatedFrames;

    if (dst.minHostProcessingLatency == 0) {
        dst.minHostProcessingLatency = src.minHostProcessingLatency;
    }
    else if (src.minHostProcessingLatency != 0) {
        dst.minHostProcessingLatency = qMin(dst.minHostProcessingLatency, src.minHostProcessingLatency);
    }
    dst.maxHostProcessingLatency = qMax(dst.maxHostProcessingLatency, src.maxHostProcessingLatency);
    dst.totalHostProcessingLatency += src.totalHostProcessingLatency;
    dst.framesWithHostProcessingLatency += src.framesWithHostProcessingLatency;

    if (!LiGetEstimatedRttInfo(&dst.lastRtt, &dst.lastRttVariance)) {
        dst.lastRtt = 0;
        dst.lastRttVariance = 0;
    }
    else {
        // Our logic to determine if RTT is valid depends on us never
        // getting an RTT of 0. ENet currently ensures RTTs are >= 1.
        SDL_assert(dst.lastRtt > 0);
    }

    // Initialize the measurement start point if this is the first video stat window
    if (!dst.measurementStartUs) {
        dst.measurementStartUs = src.measurementStartUs;
    }

    // The following code assumes the global measure was already started first
    SDL_assert(dst.measurementStartUs <= src.measurementStartUs);

    double timeDiffSecs = (double)(LiGetMicroseconds() - dst.measurementStartUs) / 1000000.0;
    if (timeDiffSecs <= 0.0) {
        timeDiffSecs = 1e-6;  // §REVIEW-1111（第二輪）：不除以 0
    }
    dst.totalFps        = (double)dst.totalFrames / timeDiffSecs;
    dst.receivedFps     = (double)dst.receivedFrames / timeDiffSecs;
    dst.decodedFps      = (double)dst.decodedFrames / timeDiffSecs;
    dst.renderedFps     = (double)dst.renderedFrames / timeDiffSecs;
}

void FFmpegVideoDecoder::stringifyVideoStats(VIDEO_STATS& stats, char* output, int length)
{
    // §REVIEW-1119：除錯浮層每秒進來一次，中間的位址探測會堵住。放生之後不能再碰 this。
    // 主執行緒的 thread_local 是空的，這裡什麼都不做。
    parkIfAbandoned();

    int offset = 0;
    const char* codecString;
    int ret;

    // §B1b-DIAG 2026-05-06 — one-shot diagnostic for "FRUC overlay says
    // 未啟用 even when stats log shows FRUC is running" investigation.
    // Print actual m_FrontendRenderer pointer + getRendererType + isFRUCActive
    // + getFRUCBackendName so we can compare to the active vkfruc instance.
    static std::atomic<bool> s_DiagPrinted{false};
    if (!s_DiagPrinted.exchange(true) && m_FrontendRenderer) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-DIAG-OVERLAY] stringifyVideoStats: frontend=%p backend=%p "
            "(same=%d) frontendType=%d isFRUCActive=%d backendName=%s "
            "FRUCPaused=%d renderedFrames=%u",
            (void*)m_FrontendRenderer, (void*)m_BackendRenderer,
            (m_FrontendRenderer == m_BackendRenderer) ? 1 : 0,
            (int)m_FrontendRenderer->getRendererType(),
            (int)m_FrontendRenderer->isFRUCActive(),
            m_FrontendRenderer->getFRUCBackendName(),
            (int)m_FrontendRenderer->m_FRUCPaused.load(),
            stats.renderedFrames);
    }

    // §REVIEW-1119：length <= 0 時下一行會寫出緩衝區。
    if (output == nullptr || length <= 0) {
        return;
    }

    // Start with an empty string
    output[offset] = 0;

    // §REVIEW-1119：截斷時若還從同一個 offset 繼續 snprintf，前一段會被蓋掉。
    // 中段原本 SDL_assert(false)，除錯建置會直接中止。緩衝區不夠就停在已經寫好的內容。
    const auto appendStats = [&](int n) -> bool {
        if (n >= 0 && n < length - offset) {
            offset += n;
            return true;
        }
        if (n < 0 && offset >= 0 && offset < length) {
            output[offset] = '\0';
        }
        return false;
    };

    switch (m_VideoFormat)
    {
    case VIDEO_FORMAT_H264:
        codecString = "H.264";
        break;

    case VIDEO_FORMAT_H264_HIGH8_444:
        codecString = "H.264 4:4:4";
        break;

    case VIDEO_FORMAT_H265:
        codecString = "HEVC";
        break;

    case VIDEO_FORMAT_H265_REXT8_444:
        codecString = "HEVC 4:4:4";
        break;

    case VIDEO_FORMAT_H265_MAIN10:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "HEVC 10-bit HDR";
        }
        else {
            codecString = "HEVC 10-bit SDR";
        }
        break;

    case VIDEO_FORMAT_H265_REXT10_444:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "HEVC 10-bit HDR 4:4:4";
        }
        else {
            codecString = "HEVC 10-bit SDR 4:4:4";
        }
        break;

    case VIDEO_FORMAT_AV1_MAIN8:
        codecString = "AV1";
        break;

    case VIDEO_FORMAT_AV1_HIGH8_444:
        codecString = "AV1 4:4:4";
        break;

    case VIDEO_FORMAT_AV1_MAIN10:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "AV1 10-bit HDR";
        }
        else {
            codecString = "AV1 10-bit SDR";
        }
        break;

    case VIDEO_FORMAT_AV1_HIGH10_444:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "AV1 10-bit HDR 4:4:4";
        }
        else {
            codecString = "AV1 10-bit SDR 4:4:4";
        }
        break;

    case VIDEO_FORMAT_PYROWAVE_MAIN8:
        codecString = "PyroWave 4:2:0";
        break;

    case VIDEO_FORMAT_PYROWAVE_444_8:
        codecString = "PyroWave 4:4:4";
        break;

    case VIDEO_FORMAT_PYROWAVE_MAIN10:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "PyroWave 10-bit HDR";
        }
        else {
            codecString = "PyroWave 10-bit SDR";
        }
        break;

    case VIDEO_FORMAT_PYROWAVE_444_10:
        if (LiGetCurrentHostDisplayHdrMode()) {
            codecString = "PyroWave 10-bit HDR 4:4:4";
        }
        else {
            codecString = "PyroWave 10-bit SDR 4:4:4";
        }
        break;

    default:
        SDL_assert(false);
        codecString = "UNKNOWN";
        break;
    }

    // VipleStream: Connection status section
    {
        Session* session = Session::get();
        if (session) {
            NvComputer* computer = session->getComputer();
            bool connPoor = session->isConnectionPoor();

            const char* connTypeStr = u8"\u672A\u77E5"; // 未知

            if (computer) {
                // §REVIEW-1111：getActiveAddressReachability 會對主機做一次 TCP 連線（最多等 3 秒）再列舉網卡，而這裡是
                // 解碼執行緒、每秒呼叫一次——浮層開著時每秒有一幀卡在這後面。連線類型只跟位址有關，位址沒變就用上次的結果。
                // 欄位先在讀鎖下複製出來（輪詢執行緒會改它們），之後只用複本
                QString activeAddr, stunAddrStr;
                bool stunNull = true;
                {
                    QReadLocker computerLock(&computer->lock);
                    activeAddr = computer->activeAddress.address();
                    stunNull = computer->stunAddress.isNull();
                    stunAddrStr = computer->stunAddress.address();
                }
                // §REVIEW-1119：這兩個 static 是整個行程共用的。放生的解碼執行緒和 reset()／下一場的
                // 解碼執行緒會同時進來，QString 無鎖讀寫是未定義行為。探測最多 800ms，不要佔著鎖。
                static QString s_ReachAddr;
                static NvComputer::ReachabilityType s_Reach = NvComputer::RI_UNKNOWN;
                static std::mutex s_ReachMu;
                NvComputer::ReachabilityType reach = NvComputer::RI_UNKNOWN;
                bool reachCached = false;
                {
                    std::lock_guard<std::mutex> reachLock(s_ReachMu);
                    if (s_ReachAddr == activeAddr) {
                        reach = s_Reach;
                        reachCached = true;
                    }
                }
                if (!reachCached) {
                    reach = computer->getActiveAddressReachability();
                    // §REVIEW-1119：探測最多 800ms，看門狗放生只等 200ms。返回時 this、computer、
                    // output 都可能已經釋放。先停住，不要寫快取，也不要再往下格式化。
                    parkIfAbandoned();
                    std::lock_guard<std::mutex> reachLock(s_ReachMu);
                    s_Reach = reach;
                    s_ReachAddr = activeAddr;
                }
                bool isStunAddr = (!stunNull && activeAddr == stunAddrStr);

                if (reach == NvComputer::RI_LAN) {
                    connTypeStr = u8"\u5340\u7DB2\u76F4\u9023"; // 區網直連
                } else if (reach == NvComputer::RI_VPN) {
                    connTypeStr = u8"VPN \u901A\u9053"; // VPN 通道
                } else if (isStunAddr) {
                    connTypeStr = u8"STUN \u7A7F\u900F"; // STUN 穿透
                } else {
                    connTypeStr = u8"\u516C\u7DB2\u9023\u7DDA"; // 公網連線
                }

                ret = snprintf(&output[offset], length - offset,
                    u8"--- \u9023\u7DDA\u72C0\u614B ---\n"          // --- 連線狀態 ---
                    u8"%s | %s | %s\n",                              // 類型 | addr | 品質（面板字型沒有表情符號）
                    connTypeStr,
                    qPrintable(activeAddr),
                    connPoor ? u8"\u4E0D\u7A69\u5B9A" :             // 不穩定
                               u8"\u6B63\u5E38");                    // 正常
            } else {
                ret = snprintf(&output[offset], length - offset,
                    u8"--- \u9023\u7DDA\u72C0\u614B ---\n"
                    u8"%s\n",
                    connTypeStr);
            }

            if (!appendStats(ret)) {
                return;
            }

            // STUN info (if available)
            QString stunText, stunNat;
            if (computer) {
                QReadLocker computerLock(&computer->lock);  // §REVIEW-1111：同上，先複製
                if (!computer->stunAddress.isNull() && !computer->stunAddress.address().isEmpty()) {
                    stunText = computer->stunAddress.address() + ":" + QString::number(computer->stunAddress.port());
                    stunNat = computer->stunNatType;
                }
            }
            if (!stunText.isEmpty()) {
                ret = snprintf(&output[offset], length - offset,
                    u8"STUN: %s (NAT: %s)\n",
                    qPrintable(stunText),
                    qPrintable(stunNat));
                if (!appendStats(ret)) {
                    return;
                }
            }

            // VipleStream: 移除原本連線狀態結尾的空行分隔，改靠下一段標題分節
        }
    }

    // VipleStream: All overlay strings in Traditional Chinese (繁體中文)
    if (stats.receivedFps > 0) {
        if (m_VideoDecoderCtx != nullptr) {
#ifdef DISPLAY_BITRATE
            double avgVideoMbps = m_BwTracker.GetAverageMbps();
            double peakVideoMbps = m_BwTracker.GetPeakMbps();
#endif

            // §J.3.e.2.i.8 Phase 3d.3 — 「原生 / HW / SW」per-codec accuracy:
            //   原生 = backend renderer is REALLY firing vkCmdDecodeVideoKHR
            //          for the current codec (H.265 always; AV1 only when
            //          VIPLE_VKFRUC_NATIVE_AV1_SUBMIT=1; H.264 never until Phase 2).
            //   HW   = FFmpeg 走 hwaccel (m_HwDecodeCfg != nullptr)
            //   SW   = FFmpeg 純軟解 (libdav1d / hevc / h264 等 SW codec)
            const char* decoderType =
                m_PyroWaveBridge
                    ? u8"Vulkan Wavelet"
                    : (m_BackendRenderer && m_BackendRenderer->isNativelyDecodingCurrentCodec())
                    ? u8"原生"
                    : (m_HwDecodeCfg != nullptr ? u8"HW" : u8"SW");

            ret = snprintf(&output[offset],
                           length - offset,
                           u8"\u5F71\u50CF: %dx%d %.2f FPS  \u7DE8\u78BC: %s, \u89E3\u78BC: %s\n"
#ifdef DISPLAY_BITRATE
                           u8"\u4F4D\u5143\u7387: %.1f Mbps, \u5CF0\u503C (%us): %.1f\n"
#endif
                           ,
                           m_VideoDecoderCtx->width,
                           m_VideoDecoderCtx->height,
                           stats.totalFps,
                           codecString,
                           decoderType
#ifdef DISPLAY_BITRATE
                           ,
                           avgVideoMbps,
                           m_BwTracker.GetWindowSeconds(),
                           peakVideoMbps
#endif
                           );
            if (!appendStats(ret)) {
                return;
            }

            // §UPSCALE-2D：讓使用者直接看到目前這一幀的放大方式（bilinear／
            // EWA Lanczos／Catmull-Rom ...），不用翻 log。
            if (m_FrontendRenderer != nullptr && m_FrontendRenderer->getUpscalerName() != nullptr) {
                ret = snprintf(&output[offset], length - offset,
                               u8"\u653E\u5927: %s\n",
                               m_FrontendRenderer->getUpscalerName());
                if (!appendStats(ret)) {
                    return;
                }
            }
        }

        ret = snprintf(&output[offset],
                       length - offset,
                       u8"\u5E40\u7387: \u63A5\u6536 %.2f / \u89E3\u78BC %.2f / \u7E6A\u88FD %.2f FPS\n",
                       stats.receivedFps,
                       stats.decodedFps,
                       stats.renderedFps);
        if (!appendStats(ret)) {
            return;
        }
    }

    if (stats.framesWithHostProcessingLatency > 0) {
        ret = snprintf(&output[offset],
                       length - offset,
                       u8"\u4E3B\u6A5F\u8655\u7406\u5EF6\u9072 \u6700\u5C0F/\u6700\u5927/\u5E73\u5747: %.1f/%.1f/%.1f ms\n",
                       (float)stats.minHostProcessingLatency / 10,
                       (float)stats.maxHostProcessingLatency / 10,
                       (float)stats.totalHostProcessingLatency / 10 / stats.framesWithHostProcessingLatency);
        if (!appendStats(ret)) {
            return;
        }
    }

    if (stats.renderedFrames != 0) {
        char rttString[64];

        if (stats.lastRtt != 0) {
            snprintf(rttString, sizeof(rttString), u8"%u ms (\u8b8a\u7570: %u ms)", stats.lastRtt, stats.lastRttVariance);
        }
        else {
            snprintf(rttString, sizeof(rttString), u8"\u7121\u8CC7\u6599");
        }

        ret = snprintf(&output[offset],
                       length - offset,
                       // VipleStream: \u7DB2\u8DEF\u4E09\u9805\u5408\u4E00\u884C (\u4E1F\u5E40/\u6296\u52D5/\u5EF6\u9072)
                       u8"\u7DB2\u8DEF: \u4E1F\u5E40 %.2f%% / \u6296\u52D5 %.2f%% / \u5EF6\u9072 %s\n"
                       // VipleStream: \u5E73\u5747\u6642\u9593\u4E09\u9805\u5408\u4E00\u884C (\u89E3\u78BC/\u4F47\u5217/\u7E6A\u88FD)
                       u8"\u5E73\u5747\u6642\u9593: \u89E3\u78BC %.2f / \u4F47\u5217 %.2f / \u7E6A\u88FD %.2f ms\n",
                       // §REVIEW-1119：renderedFrames 不為 0 時，totalFrames／decodedFrames 仍可能是 0。
                       stats.totalFrames > 0 ? (float)stats.networkDroppedFrames / stats.totalFrames * 100 : 0.0f,
                       stats.decodedFrames > 0 ? (float)stats.pacerDroppedFrames / stats.decodedFrames * 100 : 0.0f,
                       rttString,
                       stats.decodedFrames > 0 ? (double)(stats.totalDecodeTimeUs / 1000.0) / stats.decodedFrames : 0.0,
                       (double)(stats.totalPacerTimeUs / 1000.0) / stats.renderedFrames,
                       (double)(stats.totalRenderTimeUs / 1000.0) / stats.renderedFrames);
        if (!appendStats(ret)) {
            return;
        }
    }

    // VipleStream \u00A7ABR overlay
    {
        auto* session = Session::get();
        if (session) {
            int configuredBr = session->getConfiguredBitrateKbps();
            bool abrEnabled = session->getAutoAdjustBitrate();
            ret = snprintf(&output[offset], length - offset,
                           u8"ABR: %s (\u8A2D\u5B9A %d Mbps)\n",
                           abrEnabled ? u8"\u5DF2\u555F\u7528" : u8"\u672A\u555F\u7528",
                           configuredBr / 1000);
            if (!appendStats(ret)) {
                return;
            }
        }
    }

    // VipleStream FRUC overlay (v1.4.151 \u00A7R2-\u03B1-6 \u2014 always-on dual \u4E09\u614B).
    //   paused (Ctrl+Alt+Shift+F)  \u2192 \u5DF2\u66AB\u505C
    //   active + frucInterpolatedFrames>0 \u2192 \u5DF2\u555F\u7528, \u88DC\u5E40\u7D71\u8A08
    //   active \u4F46\u9084\u6C92\u5E40 \u2192 \u7B49\u5F85\u4E2D
    //   FRUC off \u2192 \u672A\u555F\u7528
    if (m_FrontendRenderer != nullptr) {
        const bool frucPaused = m_FrontendRenderer->m_FRUCPaused;
        const bool frucActive = m_FrontendRenderer->isFRUCActive();
        const char* backendName = m_FrontendRenderer->getFRUCBackendName();

        if (frucPaused) {
            ret = snprintf(&output[offset], length - offset,
                u8"--- \u88DC\u5E40 (FRUC) ---\n"
                u8"\u72C0\u614B: \u5DF2\u66AB\u505C (Ctrl+Alt+Shift+F \u6062\u5FA9)\n");
        } else if (frucActive && stats.renderedFrames > 0) {
            // v1.4.159 \u00A7R2-\u03B7: \u62FF\u6389 frucInterpolatedFrames > 0 gate, \u88AB\u52D5 1x
            // \u6A21\u5F0F (effRatio=1) interp \u8A08\u6578\u6B63\u78BA\u70BA 0, \u4E0D\u8A72\u6389\u5230\u300C\u7B49\u5F85\u4E2D\u300D\u5206\u652F.
            // \u88DC\u5E40\u6578 0/N + \u6BD4\u4F8B 0% + \u6709\u6548\u8F38\u51FA = renderedFps \u662F\u6B63\u78BA\u986F\u793A.
            double interpRatio  = (stats.renderedFrames > 0)
                ? ((double)stats.frucInterpolatedFrames / stats.renderedFrames * 100.0)
                : 0.0;
            // §REVIEW-1119：measurementStartUs 與現在同一微秒（或時鐘倒退）時分母是 0。
            // 補幀數也是 0 會得到 NaN，否則是 Inf。
            const uint64_t frucNowUs = LiGetMicroseconds();
            const double frucElapsedSec = frucNowUs > stats.measurementStartUs
                ? (double)(frucNowUs - stats.measurementStartUs) / 1000000.0
                : 0.0;
            double effectiveFps = stats.renderedFps;
            if (frucElapsedSec > 0.0) {
                effectiveFps += (double)stats.frucInterpolatedFrames / frucElapsedSec;
            }
            // v1.4.153 \u00A7R2-\u03B3-6: \u62FF\u6389\u6A19\u984C\u5C3E (Nx), \u6A21\u5F0F/ratio \u6539\u653E\u5167\u6587.
            // v1.4.156 \u00A7R2-\u03B6-3: \u6A21\u5F0F\u884C\u52A0\u4E0A autotier \u7576\u524D tier.
            const bool passive = m_FrontendRenderer && m_FrontendRenderer->isPassiveFrucMode();
            const int  curRatio = m_FrontendRenderer ? m_FrontendRenderer->effectiveFrucRatio() : 2;
            const int  curTier = m_FrontendRenderer ? m_FrontendRenderer->frucCurrentTier() : -2;
            const double recvRatio = (m_StreamFps > 0)
                ? (stats.receivedFps / (double)m_StreamFps) * 100.0
                : 0.0;
            // tier label: T-1=DISABLED, T0..T5 = \u5C0D\u61C9\u6578\u5B57; -2 = N/A (\u975E Vulkan renderer).
            char tierLabel[16] = {0};
            if (curTier == -1) snprintf(tierLabel, sizeof(tierLabel), "T-1");
            else if (curTier >= 0 && curTier <= 5) snprintf(tierLabel, sizeof(tierLabel), "T%d", curTier);
            else snprintf(tierLabel, sizeof(tierLabel), "N/A");
            ret = snprintf(&output[offset], length - offset,
                u8"--- \u88DC\u5E40 (FRUC) ---\n"
                u8"\u72C0\u614B: \u5DF2\u555F\u7528 (%s)\n"
                u8"\u6A21\u5F0F: %s (current %dx, autotier %s)\n"
                u8"\u88DC\u5E40\u6578: %u / %u (\u6BD4\u4F8B: %.0f%%)\n"
                u8"\u6709\u6548\u8F38\u51FA\u5E40\u7387: %.1f FPS\n"
                u8"\u4F3A\u670D\u5668 fps: %d (\u5BE6\u6536 %.0f, %.0f%%)\n"
                u8"(Ctrl+Alt+Shift+F \u5207\u63DB)\n",
                backendName,
                passive ? u8"\u88AB\u52D5" : u8"\u4E3B\u52D5",
                curRatio, tierLabel,
                stats.frucInterpolatedFrames, stats.renderedFrames,
                interpRatio, effectiveFps, m_StreamFps, stats.receivedFps, recvRatio);
        } else {
            ret = snprintf(&output[offset], length - offset,
                u8"--- \u88DC\u5E40 (FRUC) ---\n"
                u8"\u72C0\u614B: %s\n",
                frucActive ? u8"\u7B49\u5F85\u4E2D..." : u8"\u672A\u555F\u7528");
        }
        if (!appendStats(ret)) {
            return;
        }
    }

    // §FLAT-FRUC-SRV：每幀補幀成本（所有 D3D11 後端共用，方便並排比較）＋server 協力補幀的向量狀態（使用者遠端驗測時看這幾個數字）
    if (m_FrontendRenderer != nullptr && m_FrontendRenderer->isFRUCActive() && !m_FrontendRenderer->m_FRUCPaused &&
        FlatMv::frucGpuMs() > 0.0) {
        ret = snprintf(&output[offset], length - offset, u8"每幀補幀 GPU: %.2f ms\n", FlatMv::frucGpuMs());
        if (!appendStats(ret)) {
            return;
        }
    }
    if (FlatMv::expected()) {
        char srvLine[256];
        FlatMv::formatOverlay(srvLine, sizeof(srvLine));
        ret = snprintf(&output[offset], length - offset, "%s", srvLine);
        if (!appendStats(ret)) {
            return;
        }
    }
    else if (FlatMv::requestedButUnavailable() || FlatMv::unavailableReason() != FlatMv::UnavailableReason::None) {
        ret = snprintf(&output[offset], length - offset,
                       u8"主機協力: 已改用一般補幀（%s）\n",
                       FlatMv::unavailableReasonTextZh(FlatMv::unavailableReason()));
        if (!appendStats(ret)) {
            return;
        }
    }

#ifdef VIPLE_MPQUIC
    // MP-QUIC multipath subflow stats overlay.
    // Use quicGetSubflowStats() as the gate — it returns 0 when QUIC is
    // not active, so we don't need access to moonlight-common-c's
    // internal StreamConfig global.
    {
        QUIC_SUBFLOW_STATS sfStats[QUIC_MAX_SUBFLOWS];
        int sfCount = quicGetSubflowStats(sfStats, QUIC_MAX_SUBFLOWS);
        if (sfCount > 0) {
            ret = snprintf(&output[offset], length - offset,
                u8"--- 多路徑 (MPQUIC) ---\n");
            if (!appendStats(ret))
                return;

            for (int i = 0; i < sfCount && offset < length - 1; i++) {
                const char* stateStr = sfStats[i].active
                    ? u8"✔"   // ✔
                    : u8"✘";  // ✘
                // 優先顯示介面名稱（如「乙太網路」「Tailscale」），
                // 空名稱 fallback 到 type 名（Ethernet / VPN 等）
                const char* displayName = sfStats[i].interfaceName[0]
                    ? sfStats[i].interfaceName
                    : lcNetIfTypeName(sfStats[i].interfaceType);
                // §OVL-RXLOSS：這個百分比是本機送出（多半是 ACK）的遺失，標成「上行」；下行見下方
                ret = snprintf(&output[offset], length - offset,
                    u8"%s %s: %.1fms / %.1fMbps / 上行 %.1f%%\n",
                    stateStr, displayName,
                    sfStats[i].rttMs,
                    sfStats[i].throughputMbps,
                    sfStats[i].lossPercent);
                if (!appendStats(ret))
                    return;
            }

            ret = snprintf(&output[offset], length - offset,
                u8"活躍路徑: %d / %d\n",
                quicGetActiveSubflowCount(), sfCount);
            if (!appendStats(ret))
                return;

            // §OVL-RXLOSS（12-03）：影像下行的遺失（網路上掉的／FEC 之後仍遺失的）
            {
                static float s_RxRawPct = 0.0f, s_RxResidualPct = 0.0f;
                static bool s_RxHave = false;
                if (quicGetVideoRxLoss(&s_RxRawPct, &s_RxResidualPct) > 0) {
                    s_RxHave = true;
                }
                if (s_RxHave) {
                    ret = snprintf(&output[offset], length - offset,
                        u8"影像下行遺失: %.1f%%（FEC 後 %.1f%%）\n",
                        s_RxRawPct, s_RxResidualPct);
                    if (!appendStats(ret))
                        return;
                }
            }
        }
    }
#endif
}

void FFmpegVideoDecoder::logVideoStats(VIDEO_STATS& stats, const char* title)
{
    if (stats.renderedFps > 0 || stats.renderedFrames != 0) {
        char videoStatsStr[2048];
        stringifyVideoStats(stats, videoStatsStr, sizeof(videoStatsStr));

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "\n%s\n------------------\n%s",
                    title, videoStatsStr);
    }
}

// §REVIEW-1103：呼叫端一律傳 params->videoFormat。m_VideoFormat 要到 completeInitialization 才設定，
// 建 renderer 當下常常還是 0，原本會讓 D3D11VA HEVC 合成補幀走不到、Linux VAAPI 10-bit 擋不住（P010 崩潰組合）。
IFFmpegRenderer* FFmpegVideoDecoder::createHwAccelRenderer(const AVCodecHWConfig* hwDecodeCfg, int pass, int videoFormat)
{
    if (!(hwDecodeCfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
        return nullptr;
    }

    // First pass using our top-tier hwaccel implementations
    if (pass == 0) {
        switch (hwDecodeCfg->device_type) {
#ifdef Q_OS_WIN32
        // DXVA2 appears in the hwaccel list before D3D11VA, so we only check for D3D11VA
        // on the first pass to ensure we prefer D3D11VA over DXVA2.
        case AV_HWDEVICE_TYPE_D3D11VA:
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
            // §B Phase B 重啟 — auto-detect composite path for HEVC。
            // RS_VULKAN + HEVC 走到這裡 = Vulkan HEVC decode 失敗（cascade
            // 已先試過 Vulkan 但沒過），改走 VkFrucRenderer(D3D11_HEVC)：
            // D3D11VA HW decode → SHARED_NTHANDLE → Vulkan import → FRUC。
            // RS_D3D11 時 shouldUseVkFrucRendererForVulkanHwaccel() = false
            // → 走原本的 D3D11VARenderer，行為不變。
            // pass=1 retry 永遠走 D3D11VARenderer（下面 pass==1 block 處理）。
            // §REVIEW-1103：videoFormat 改傳 params->videoFormat 之前這裡一直拿到 0，這條 composite 路徑
            // 從來沒被走到過（v1.4.167 只是骨架，D3D11-import VkImage 在 NV driver 有 device lost 前科，
            // 見 Phase B 死路紀錄）。在實機驗過之前維持原本出貨行為＝一律 D3D11VARenderer。
            if (/* §REVIEW-1103 composite 未驗證，維持關閉 */ false && (videoFormat & VIDEO_FORMAT_MASK_H265) &&
                shouldUseVkFrucRendererForVulkanHwaccel() && pass == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-COMPOSITE] §B cascade: D3D11VA HEVC HW "
                            "decode → VkFrucRenderer composite (RS_VULKAN auto, pass=0)");
                return new VkFrucRenderer(pass,
                                          VkFrucRenderer::CompositeMode::D3D11_HEVC);
            }
#endif
            return new D3D11VARenderer(pass);
#endif
#ifdef Q_OS_DARWIN
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:
            // Prefer the Metal renderer if hardware is compatible
            return VTMetalRendererFactory::createRenderer(true);
#endif
#ifdef HAVE_LIBVA
        case AV_HWDEVICE_TYPE_VAAPI:
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WIN32)
            // §K.linux — VAAPI→Vulkan DMA-BUF bridge（僅在 FRUC 啟用時）：
            // RADV/Vega 10 沒 VK_KHR_video_decode_*，但 VAAPI HW decode 正常。
            // VkFrucRenderer VAAPI_VK composite mode 讓 VAAPI decode output
            // 透過 DMA-BUF import 進 Vulkan 走 FRUC chain。
            // FRUC 未啟用時改走 VAAPIRenderer（m_SwFrucNv12Buf 不會被配置，
            // 進 VAAPI_VK path 會 crash）。
            // §K.3b (v1.5.249) — 10-bit gate: VAAPI_VK 橋整條寫死 8-bit NV12
            // LINEAR（vaapi_vk_bridge.cpp:119 format G8_B8R8_2PLANE_420_UNORM
            // + :101 拒非-LINEAR modifier；§K.3 copy region + m_SwFrucNv12Buf
            // size + NV12→RGB shader 全 8-bit）。HEVC/AV1 Main10 → VA-API 回
            // P010（2 bytes/sample、常 tiled）→ 格式/stride/size 全不符 → crash。
            // 鏡像 createFrontendRenderer 的 HDR gate：10-bit 改走純 VAAPIRenderer
            // （能正確處理 P010）；代價是 10-bit 在 RADV 暫無 FRUC，但不再 crash。
            // §K.3c (v1.5.253) — VAAPI_VK 兩道 gate（缺一就退純 VAAPIRenderer）：
            //  (1) 10-bit：VAAPI_VK 橋整條寫死 8-bit NV12 LINEAR
            //      (vaapi_vk_bridge.cpp:119 G8_B8R8_2PLANE_420_UNORM + :101 拒非-LINEAR)。
            //      HEVC/AV1 Main10 → VA-API 回 P010（2 bytes/sample、常 tiled）→
            //      格式/stride/size 全不符 → crash。10-bit 改走純 VAAPIRenderer（能處理 P010）。
            //  (2) FRUC 關：VAAPI_VK 把 VAAPI NV12 import 進 m_SwFrucNv12Buf 餵 FRUC chain，
            //      但 m_SwFrucNv12Buf 只在 FRUC 啟用時 (createFrucComputeResources) 配置。
            //      enableFrameInterpolation=false 時它永遠 VK_NULL_HANDLE →
            //      renderFrameVAAPIImport 整片被 §K.3 守門跳過 → 黑畫面（此 GPU 無 Vulkan
            //      解碼佇列、硬解走 VAAPI 時必中；實機 2026-06-19 AMD Vega 確認）。上面註解
            //      (1465) 早寫明「FRUC 未啟用時改走 VAAPIRenderer」，但 gate 用的
            //      shouldUseVkFrucRendererForVulkanHwaccel() 只看 RS_VULKAN、沒看 FRUC → 漏掉。
            //  兩種情況都退純 VAAPIRenderer（= RS_AUTO 的 VAAPI 路徑，已實機確認可顯示，
            //  只是沒補幀），不再 crash／黑畫面。
            {
                auto* frucPrefs = StreamingPreferences::get(nullptr);
                const bool frucOn  = frucPrefs && frucPrefs->enableFrameInterpolation
                                     && !(LiGetVrFlags() & VIPLE_VR_SF_ENABLED);  // §VR
                const bool is10bit = (videoFormat & VIDEO_FORMAT_MASK_10BIT) != 0;
                if (shouldUseVkFrucRendererForVulkanHwaccel() && !is10bit && frucOn &&
                    !m_VaapiVkCompositeFailed) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VAAPI-VK] §K cascade: VAAPI → "
                                "VkFrucRenderer(VAAPI_VK) composite (pass=%d)", pass);
                    return new VkFrucRenderer(pass, VkFrucRenderer::CompositeMode::VAAPI_VK);
                }
                if (shouldUseVkFrucRendererForVulkanHwaccel()) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VAAPI-VK] §K.3c: VAAPI_VK 跳過 (10bit=%d frucOff=%d "
                                "initFailed=%d videoFormat=0x%x) → 純 VAAPIRenderer（避免 P010 crash / 無 "
                                "NV12 buffer 黑畫面）",
                                is10bit ? 1 : 0, frucOn ? 0 : 1,
                                m_VaapiVkCompositeFailed ? 1 : 0, videoFormat);
                }
            }
            return new VAAPIRenderer(pass);
#else
            return new VAAPIRenderer(pass);
#endif
#endif
#ifdef HAVE_LIBVDPAU
        case AV_HWDEVICE_TYPE_VDPAU:
            return new VDPAURenderer(pass);
#endif
#ifdef HAVE_DRM
        case AV_HWDEVICE_TYPE_DRM:
            return new DrmRenderer(hwDecodeCfg->device_type);
#endif
#if defined(Q_OS_ANDROID) && defined(HAVE_XR_VIDEO)
        case AV_HWDEVICE_TYPE_MEDIACODEC:
            return new XrAhbBackend();
#endif
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        case AV_HWDEVICE_TYPE_VULKAN:
            // §K.4: GPU 無 Vulkan video decode queue 時跳過（避免昂貴
            // 的 VkFrucRenderer + FFmpeg VkDevice 初始化失敗循環）
            if (!hasVulkanVideoDecodeQueue()) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §K.4: skipping Vulkan hwaccel — "
                            "no video decode queue on any GPU");
                return nullptr;
            }
            // v1.4.161 §R2-ι-1: R2-θ-1 AV1 codec gate 已 revert.
            // 真 root cause 是 VkFruc 本身的 native VkVideoSession 跟 ffmpeg's
            // av1_vulkan hwaccel session 衝突 (AMD APU concurrent-session bug).
            // 改成 lazy createVideoSession (§R2-ι-3) 解決, AV1+Vulkan path 恢復可用.
            (void)videoFormat;  // 參數保留, 暫無 codec-specific gate
            // §J.3.e.2.i — VkFrucRenderer (Android architecture port;
            // bypasses libplacebo) returned for Vulkan hwaccel when user
            // picked RS_VULKAN OR set VIPLE_VK_FRUC_GENERIC=1.  Pass=0
            // attempts FRUC; on init failure outer cascade retries with
            // pass=1 → fall back to PlVkRenderer (libplacebo, no FRUC)
            // so user still gets video.
            //
            // §J.3.f integration (2026-05-04): default-on for RS_VULKAN.
            // Env override hierarchy (see shouldUseVkFrucRendererForVulkanHwaccel):
            //   VIPLE_VK_FRUC_GENERIC=1 → force VkFrucRenderer
            //   VIPLE_VK_FRUC_GENERIC=0 → force PlVkRenderer (debug)
            //   unset                    → follow renderer preference.
            if (shouldUseVkFrucRendererForVulkanHwaccel() && pass == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC] §J.3.e.2.i cascade: VkFrucRenderer "
                            "selected (RS_VULKAN or VIPLE_VK_FRUC_GENERIC=1, pass=0)");
                return new VkFrucRenderer(pass);
            }
            return new PlVkRenderer(true);
#endif
        default:
            switch (hwDecodeCfg->pix_fmt) {
#ifdef HAVE_DRM
            case AV_PIX_FMT_DRM_PRIME:
                // Support out-of-tree non-DRM hwaccels that output DRM_PRIME frames
                // https://patchwork.ffmpeg.org/project/ffmpeg/list/?series=12604
                return new DrmRenderer(hwDecodeCfg->device_type);
#endif
            default:
                return nullptr;
            }
        }
    }
    // Second pass for our second-tier hwaccel implementations
    else if (pass == 1) {
        switch (hwDecodeCfg->device_type) {
#ifdef HAVE_CUDA
        case AV_HWDEVICE_TYPE_CUDA:
            // CUDA should only be used to cover the NVIDIA+Wayland case
            return new CUDARenderer();
#endif
#ifdef Q_OS_WIN32
        // This gives us another shot if D3D11VA failed in the first pass.
        // Since DXVA2 is in the hwaccel list first, we'll first try to fall back
        // to that before giving D3D11VA another try as a last resort.
        case AV_HWDEVICE_TYPE_DXVA2:
            return new DXVA2Renderer(pass);
        case AV_HWDEVICE_TYPE_D3D11VA:
            return new D3D11VARenderer(pass);
#endif
#ifdef Q_OS_DARWIN
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:
            // Use the older AVSampleBufferDisplayLayer if Metal cannot be used
            return VTRendererFactory::createRenderer();
#endif
#ifdef HAVE_LIBVA
        case AV_HWDEVICE_TYPE_VAAPI:
            return new VAAPIRenderer(pass);
#endif
#ifdef HAVE_LIBVDPAU
        case AV_HWDEVICE_TYPE_VDPAU:
            return new VDPAURenderer(pass);
#endif
        default:
            return nullptr;
        }
    }
    // Third pass for the generic hwaccel backend if we didn't have a specific renderer for
    // any supported hwaccel device type exposed by this decoder.
    else if (pass == 2) {
        switch (hwDecodeCfg->device_type) {
        case AV_HWDEVICE_TYPE_VDPAU:
        case AV_HWDEVICE_TYPE_CUDA:
        case AV_HWDEVICE_TYPE_VAAPI:
        case AV_HWDEVICE_TYPE_DXVA2:
        case AV_HWDEVICE_TYPE_QSV: // Covered by VAAPI and D3D11VA/DXVA2
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:
        case AV_HWDEVICE_TYPE_D3D11VA:
        case AV_HWDEVICE_TYPE_DRM:
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(56, 39, 100)
        case AV_HWDEVICE_TYPE_VULKAN:
#endif
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 36, 100)
        case AV_HWDEVICE_TYPE_D3D12VA: // Covered by D3D11VA
#endif
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(55, 0, 0)
        case AV_HWDEVICE_TYPE_MEDIACODEC: // Handled explicitly in pass 0 (XrAhbBackend)
#endif
            // If we have a specific renderer for this hwaccel device type, never allow it to fall back
            // to the GenericHwAccelRenderer.
            //
            // If we reach this path for a known device type that we support above, it means either:
            // a) The build was missing core hwaccel libraries and we should break loudly in that case.
            // b) The renderer rejected the device for some reason and we shouldn't second guess it.
            return nullptr;

        default:
            if (hwDecodeCfg->pix_fmt != AV_PIX_FMT_DRM_PRIME) {
                return new GenericHwAccelRenderer(hwDecodeCfg->device_type);
            }
            else {
                // We already handle unknown devices types that
                // output DRM_PRIME frames above in pass 0.
                return nullptr;
            }
        }
    }
    else {
        SDL_assert(false);
        return nullptr;
    }
}

bool FFmpegVideoDecoder::isSeparateTestDecoderRequired(const AVCodec* decoder)
{
    // We can generally reuse the test decoder for real rendering as long as
    // the decoder can handle a change in surface sizes while streaming.
    // We know v4l2m2m can't handle this (see comment below), so let's just
    // opt-out all non-hwaccel decoders just to be safe.
    bool value;
    if (Utils::getEnvironmentVariableOverride("SEPARATE_TEST_DECODER", &value)) {
        return value;
    }
    else if (getAVCodecCapabilities(decoder) & AV_CODEC_CAP_HARDWARE) {
        return true;
    }
    else if (strcmp(decoder->name, "av1") == 0) {
        // The core AV1 hwaccel decoding code (as of FFmpeg 8.0.1) does
        // not correctly reinitialize the codec context when the frame
        // size changes, so always use a separate test decoder for AV1
        // until this is fixed.
        return true;
    }

    return false;
}

bool FFmpegVideoDecoder::tryInitializeRenderer(const AVCodec* decoder,
                                               enum AVPixelFormat requiredFormat,
                                               PDECODER_PARAMETERS params,
                                               const AVCodecHWConfig* hwConfig,
                                               IFFmpegRenderer::InitFailureReason* failureReason, // Out - Optional
                                               std::function<IFFmpegRenderer*()> createRendererFunc)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-DIAG] tryInitializeRenderer: decoder=%s format=0x%x hwConfig=%s deviceType=%d",
                decoder->name, params->videoFormat,
                hwConfig ? "yes" : "no",
                hwConfig ? (int)hwConfig->device_type : -1);

    DECODER_PARAMETERS testFrameDecoderParams = *params;
    bool separateTestDecoder = isSeparateTestDecoderRequired(decoder);
    // §VR M3a X2（C20）：只解測試幀的實例不可把幀送進 XR mailbox
    testFrameDecoderParams.testFrameOnly = m_TestOnly || separateTestDecoder;

    if (separateTestDecoder) {
        // Setup the test decoder parameters using the dimensions for the test frame. These are
        // used to populate the AVCodecContext fields of the same names.
        //
        // While most decoders don't care what dimensions we specify here, V4L2M2M seems to puke
        // if we pass whatever the native stream resolution is then decode a 720p test frame.
        //
        // For qcom-venus, it seems to lead to failures allocating capture buffers (bug #1042).
        // For wave5 (VisionFive), it leads to an invalid pitch error when calling drmModeAddFB2().
        testFrameDecoderParams.width = 1280;
        testFrameDecoderParams.height = 720;
    }

    m_HwDecodeCfg = hwConfig;

    if (failureReason != nullptr) {
        *failureReason = IFFmpegRenderer::InitFailureReason::Unknown;
    }

    // i == 0 - Indirect via EGL or DRM frontend with zero-copy DMA-BUF passing
    // i == 1 - Direct rendering or indirect via SDL read-back
    bool backendInitFailure = false;
#ifdef HAVE_EGL
    for (int i = 0; i < 2 && !backendInitFailure; i++) {
#else
    for (int i = 1; i < 2 && !backendInitFailure; i++) {
#endif
        SDL_assert(m_BackendRenderer == nullptr);

        if ((m_BackendRenderer = createRendererFunc()) == nullptr) {
            // Out of memory
            break;
        }

        // §DEC-VERBOSE-RETEST：重跑測試幀時保留原本那次的失敗原因
        IFFmpegRenderer::InitFailureReason retestKeptReason = IFFmpegRenderer::InitFailureReason::Unknown;
        bool haveRetestKeptReason = false;

        // Initialize the backend renderer for testing
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-DIAG] tryInitializeRenderer: calling initializeRendererInternal (pass i=%d) for %s",
                    i, decoder->name);
        if (initializeRendererInternal(m_BackendRenderer, &testFrameDecoderParams)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] tryInitializeRenderer: initializeRendererInternal SUCCEEDED for %s, calling completeInitialization",
                        decoder->name);
            if (completeInitialization(decoder, requiredFormat, &testFrameDecoderParams,
                                       (m_TestOnly || separateTestDecoder) ? TestMode::TestFrameOnly : TestMode::TestFrame,
                                        i == 0 /* EGL/DRM */)) {
                if (m_TestOnly) {
                    // This decoder is only for testing capabilities, so don't bother
                    // creating a usable renderer
                    return true;
                }

                if (separateTestDecoder) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Not reusing test decoder for %s",
                                decoder->name);

                    // The test worked, so now let's initialize it for real
                    reset();

                    if ((m_BackendRenderer = createRendererFunc()) == nullptr) {
                        // Out of memory
                        break;
                    }

                    if (initializeRendererInternal(m_BackendRenderer, params) &&
                        completeInitialization(decoder, requiredFormat, params, TestMode::NoTesting, i == 0 /* EGL/DRM */)) {
                        return true;
                    }
                    else {
                        SDL_LogCritical(SDL_LOG_CATEGORY_APPLICATION,
                                        "Decoder failed to initialize after successful test");
                    }
                }
                else {
                    // The test decoder can be used for real decoding
                    return true;
                }
            }
#ifdef Q_OS_WIN32
            else if (m_TestDecodeHwFailed && hwConfig != nullptr) {
                // §DEC-VERBOSE-RETEST（12-06）：硬體解碼的測試幀失敗時，整個行程只有第一次會用 AV_LOG_VERBOSE 再跑一次同樣的測試，
                // 讓 FFmpeg 自己的原因（例如 dxva 的「No decoder device for codec found」、CreateVideoDecoder 的 hr）進 log；
                // 平常 INFO 會擋掉。結果只拿來記錄：就算這次成功也照舊當失敗，行為與原本相同。做完恢復原 log level。
                static std::atomic<bool> s_VerboseRetestDone { false };
                if (!s_VerboseRetestDone.exchange(true)) {
                    // 失敗原因沿用原本那次的（重跑若連 renderer 都初始化失敗，可能回報不同的原因而改變後面的 hwaccel 選擇）
                    retestKeptReason = m_BackendRenderer->getInitFailureReason();
                    haveRetestKeptReason = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-DEC-CAPS] hwaccel test decode failed (decoder=%s deviceType=%d format=0x%x): "
                                "re-running it once with FFmpeg verbose logging",
                                decoder->name, (int)hwConfig->device_type, testFrameDecoderParams.videoFormat);
                    reset();
                    m_BackendRenderer = createRendererFunc();
                    if (m_BackendRenderer == nullptr) {
                        // Out of memory
                        break;
                    }
                    DECODER_PARAMETERS retestParams = testFrameDecoderParams;
                    retestParams.testFrameOnly = true;  // 只解測試幀，不送 XR mailbox
                    bool retestOk = false;
                    if (initializeRendererInternal(m_BackendRenderer, &retestParams)) {
                        const int oldLevel = av_log_get_level();
                        av_log_set_level(qMax(oldLevel, AV_LOG_VERBOSE));
                        retestOk = completeInitialization(decoder, requiredFormat, &retestParams,
                                                          TestMode::TestFrameOnly, i == 0 /* EGL/DRM */);
                        av_log_set_level(oldLevel);
                    }
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-DEC-CAPS] verbose re-run of the hwaccel test decode %s",
                                retestOk ? "succeeded (still treated as a failure for this attempt)" : "failed again");
                }
            }
#endif
        }
        else {
            // If we failed to initialize the backend entirely, there's no sense in trying
            // a different frontend renderer as it won't make a difference.
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DIAG] tryInitializeRenderer: initializeRendererInternal FAILED for %s (pass i=%d)",
                        decoder->name, i);
            backendInitFailure = true;
#if defined(HAVE_LIBVA) && defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WIN32)
            // §REVIEW-1203 #41：VAAPI hwaccel 只會建 VkFrucRenderer(VAAPI_VK)（Vulkan 型別）或
            // VAAPIRenderer。前者初始化失敗時記住，下一個 decoder pass 改建純 VAAPIRenderer。
            if (hwConfig != nullptr && hwConfig->device_type == AV_HWDEVICE_TYPE_VAAPI &&
                m_BackendRenderer->getRendererType() == IFFmpegRenderer::RendererType::Vulkan) {
                m_VaapiVkCompositeFailed = true;
            }
#endif
        }

        auto backendFailureReason = haveRetestKeptReason ? retestKeptReason
                                                         : m_BackendRenderer->getInitFailureReason();

        if (failureReason != nullptr) {
            *failureReason = backendFailureReason;
        }

        reset();
    }

    // reset() must be called before we reach this point!
    SDL_assert(m_BackendRenderer == nullptr);
    return false;
}

#define TRY_PREFERRED_PIXEL_FORMAT(RENDERER_TYPE) \
    { \
        RENDERER_TYPE renderer; \
        if (renderer.getPreferredPixelFormat(params->videoFormat) == decoder_pix_fmts[i]) { \
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, \
                        "Trying " #RENDERER_TYPE " for codec %s due to preferred pixel format: 0x%x", \
                        decoder->name, decoder_pix_fmts[i]); \
            if (tryInitializeRenderer(decoder, decoder_pix_fmts[i], params, nullptr, nullptr, \
                                      []() -> IFFmpegRenderer* { return new RENDERER_TYPE(); })) { \
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, \
                            "Chose " #RENDERER_TYPE " for codec %s due to preferred pixel format: 0x%x", \
                            decoder->name, decoder_pix_fmts[i]); \
                return true; \
            } \
        } \
    }

#define TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(RENDERER_TYPE) \
    { \
        RENDERER_TYPE renderer; \
        if (decoder_pix_fmts[i] != renderer.getPreferredPixelFormat(params->videoFormat) && \
            renderer.isPixelFormatSupported(params->videoFormat, decoder_pix_fmts[i])) { \
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, \
                        "Trying " #RENDERER_TYPE " for codec %s due to compatible pixel format: 0x%x", \
                        decoder->name, decoder_pix_fmts[i]); \
            if (tryInitializeRenderer(decoder, decoder_pix_fmts[i], params, nullptr, nullptr, \
                                      []() -> IFFmpegRenderer* { return new RENDERER_TYPE(); })) { \
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, \
                            "Chose " #RENDERER_TYPE " for codec %s due to compatible pixel format: 0x%x", \
                            decoder->name, decoder_pix_fmts[i]); \
                return true; \
            } \
        } \
    }

bool FFmpegVideoDecoder::tryInitializeRendererForUnknownDecoder(const AVCodec* decoder,
                                                                PDECODER_PARAMETERS params,
                                                                bool tryHwAccel)
{
    if (!decoder) {
        return false;
    }

    // §AV1-HW-GATE：FFmpeg 內建的 av1 解碼器只有 hwaccel、沒有軟體解碼（送封包一律回 ENOSYS），不帶 hwaccel 時不必建 renderer 去試。
    // AV1 的軟體解碼是 libdav1d，不受影響
    const bool hwaccelOnlyDecoder = strcmp(decoder->name, "av1") == 0;
    if (hwaccelOnlyDecoder && !tryHwAccel) {
        return false;
    }

    bool glIsSlow;
    bool vulkanIsSlow;

    if (!Utils::getEnvironmentVariableOverride("GL_IS_SLOW", &glIsSlow)) {
#ifdef GL_IS_SLOW
        glIsSlow = true;
#else
        glIsSlow = WMUtils::isGpuSlow();
#endif
    }

    if (!Utils::getEnvironmentVariableOverride("VULKAN_IS_SLOW", &vulkanIsSlow)) {
#ifdef VULKAN_IS_SLOW
        vulkanIsSlow = true;
#else
        vulkanIsSlow = WMUtils::isGpuSlow();
#endif
    }

    Q_UNUSED(glIsSlow);
    Q_UNUSED(vulkanIsSlow);

    // §F6 — Linux frontend 決策為 PlVk 時，像素格式挑選把 PlVkRenderer 排在
    // DrmRenderer 之前（不先試 DrmRenderer）。非 Linux 與 x86_64 非 Zink 的
    // AUTO 恆為 false → 下面各處都照舊。DRM_PRIME 輸出（v4l2m2m）PlVk 單獨
    // 不支援，仍由 DrmRenderer 當 backend，frontend 在 createFrontendRenderer()
    // 依同一個決策選 PlVk。
    bool preferPlVkFrontend = false;
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    {
        auto* lvfPrefs = StreamingPreferences::get(nullptr);
        preferPlVkFrontend = lvfPrefs && lvfPrefs->shouldPreferVulkanVideoFrontend();
    }
#endif
    Q_UNUSED(preferPlVkFrontend);

    const AVPixelFormat* decoder_pix_fmts;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    if (avcodec_get_supported_config(nullptr, decoder, AV_CODEC_CONFIG_PIX_FORMAT, 0,
                                     (const void**)&decoder_pix_fmts, nullptr) < 0) {
        decoder_pix_fmts = nullptr;
    }
#else
    decoder_pix_fmts = decoder->pix_fmts;
#endif

    // §J.3.e.2.i.3.e-SW — force VkFrucRenderer SW path BEFORE HW cascade.
    //
    // 觸發條件 (任一即可)：
    //   1. 使用者在 Settings 下拉選 Vulkan 渲染器 (RS_VULKAN, v1.3.175 default)
    //   2. 環境變數 VIPLE_VKFRUC_SW=1 (legacy dev/CI 用)
    //
    // 跳過 VkFruc 的條件：
    //   • Settings 選 RS_D3D11（即使環境變數有設也跳過 —— 使用者意願優先）
    //
    // 當 VkFruc 路徑被觸發，會繞過所有 HW hwaccel options 直接試 VkFruc + NV12
    // software decode.  這是因為 FFmpeg-Vulkan hwcontext HW path 還會 crash
    // （docs/J.3.e.2.i_*.md known-broken）.
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    auto* vkPrefs = StreamingPreferences::get(nullptr);
    bool prefsForceD3D11 = (vkPrefs && vkPrefs->rendererSelection == StreamingPreferences::RS_D3D11) || srvAssistWantsD3D11();
    bool prefsWantVulkan = (vkPrefs && vkPrefs->rendererSelection == StreamingPreferences::RS_VULKAN) || srvAssistWantsVkFruc();
    // §B-DUMP — VIPLE_VKFRUC_DUMP_DIR implicitly forces VkFrucRenderer SW
    // path (overrides RS_D3D11 default).  Without this, dump code in
    // vkfruc.cpp never executes because D3D11 renderer is selected.
    bool envDumpDir      = !qgetenv("VIPLE_VKFRUC_DUMP_DIR").isEmpty();
    bool envForceVulkan  = qEnvironmentVariableIntValue("VIPLE_VKFRUC_SW") != 0 || envDumpDir;
    // §B-DUMP — when DUMP_DIR set, SUPPRESS the Vulkan hwaccel cascade
    // (RS_VULKAN normally triggers it).  hwaccel needs AVHWDeviceContext
    // which our VkFruc SW path doesn't provide → cascade fails over to
    // D3D11VA, where dump code doesn't live.  envDumpDir forces SW path.
    // §J.3.f override (2026-05-03) — when shouldPreferVulkanDecoderCascade()
    // is true, skip this short-circuit and let the standard cascade probe
    // Vulkan hwaccel via line 1620's §J.3.c.1 path.  ffmpeg 8.1 vulkan
    // hwaccel for h264/hevc/av1 verified working on this NV driver
    // (2026-05-03 ffmpeg CLI smoke test, full-power 2026-05-04 — H.264 92,
    // HEVC 100-104, AV1 120fps @ 4K120 + FRUC + DUAL).
    //
    // §J.3.f integration (2026-05-04) — RS_VULKAN now triggers this path
    // by default (no env var needed).  VIPLE_VKFRUC_SW=1 still forces SW
    // upload for debug.
    bool wantVkDecoderInner = tryHwAccel && shouldPreferVulkanDecoderCascade() && !envDumpDir;
    // §V1 2026-12-02 — Linux server 協力不再強制 CPU 解碼.  VkFrucRenderer 的
    // FFmpeg Vulkan hwaccel 路徑已修好（vkQueueSubmit2 NULL queue / 跨 device
    // 快取），硬解優先；真的大量失敗時 3930 行的軟體解碼迴圈仍會用
    // VkFrucRenderer(swUpload=true) 接手，等於「硬解失敗才退回 CPU」.
    // envDumpDir overrides prefsForceD3D11 (dump diagnostics has highest priority)
    if ((!prefsForceD3D11 || envDumpDir) && !wantVkDecoderInner &&
        (prefsWantVulkan || envForceVulkan)) {
        // SW h264/hevc/av1 decoders default to YUV420P output.  We try
        // YUV420P unconditionally — if decoder_pix_fmts list is missing
        // (newer FFmpeg returns NULL for some SW decoders), iterating
        // it would never enter.  Use AV_PIX_FMT_NONE arg to tryInitialize
        // to indicate "any compatible format works".
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SW] forcing VkFrucRenderer SW for codec %s "
                    "(pix_fmts list size unknown — trying with YUV420P preferred)",
                    decoder->name);
        if (tryInitializeRenderer(decoder, AV_PIX_FMT_YUV420P, params, nullptr, nullptr,
                                   []() -> IFFmpegRenderer* {
                                       return new VkFrucRenderer(0, VkFrucRenderer::CompositeMode::None, true);
                                   })) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] VkFrucRenderer SW chosen, skipping HW cascade");
            return true;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SW] VkFrucRenderer SW init failed — falling through");
    }
#endif

    // This might be a hwaccel decoder, so try any hw configs first
    if (tryHwAccel) {
        // §J.3.c.1 — Vulkan-first override.  ffmpeg returns hw_configs in
        // [D3D11VA, NONE, DXVA2, VULKAN, D3D12VA] order on Windows, so
        // D3D11VA succeeds at index 0 and Vulkan never gets tried.  When
        // shouldPreferVulkanDecoderCascade() (RS_VULKAN preference OR
        // VIPLE_USE_VK_DECODER=1 env), scan for AV_HWDEVICE_TYPE_VULKAN
        // first and try it before the regular cascade.  Falls through to
        // standard order if Vulkan path fails — keeps RS_D3D11 default
        // safe (D3D11VA still primary for those users).
        if (shouldPreferVulkanDecoderCascade() && hasVulkanVideoDecodeQueue()) {
            // §J.3.f recon — track whether we actually found a Vulkan
            // hw_config so we can distinguish "decoder doesn't expose
            // Vulkan hwaccel at all" (e.g. AV1 today via libdav1d
            // wrapper, or a minimal FFmpeg DLL build without Vulkan
            // codec support) from "Vulkan hwaccel exists but init
            // failed".  Both fall through to the standard cascade, but
            // only the latter is a real init bug; the former is a
            // build-time configuration limit.
            bool foundVulkanCfg = false;
            for (int i = 0; ; ++i) {
                const AVCodecHWConfig* cfg = avcodec_get_hw_config(decoder, i);
                if (!cfg) break;
                if (cfg->device_type != AV_HWDEVICE_TYPE_VULKAN) continue;
                foundVulkanCfg = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.c.1 VIPLE_USE_VK_DECODER=1 — "
                            "trying Vulkan hwaccel first (decoder=%s, hw_config[%d])",
                            decoder->name, i);
                IFFmpegRenderer::InitFailureReason failureReason;
                if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, cfg, &failureReason,
                                          [cfg, params, this]() -> IFFmpegRenderer* { return createHwAccelRenderer(cfg, 0, params->videoFormat); })) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VK-VIDEO] §J.3.c.1 Vulkan-first override SUCCESS");
                    return true;
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.c.1 Vulkan-first override failed (reason=%d) — "
                            "falling through to standard cascade",
                            (int)failureReason);
                break;  // Found Vulkan but it failed — stop scanning.
            }
            if (!foundVulkanCfg) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.c.1 VIPLE_USE_VK_DECODER=1 but decoder='%s' "
                            "exposes NO AV_HWDEVICE_TYPE_VULKAN hw_config — bundled FFmpeg DLL "
                            "wasn't built with Vulkan hwaccel for this codec.  Falling through "
                            "to standard cascade.  See docs/TODO.md §J.3.f for AV1 case.",
                            decoder->name);
            }
        }

        for (int pass = 0; pass <= MAX_DECODER_PASS; pass++) {
            for (int i = 0;; i++) {
                const AVCodecHWConfig *config = avcodec_get_hw_config(decoder, i);
                if (!config) {
                    // No remaining hwaccel options
                    break;
                }

                // Initialize the hardware codec and submit a test frame if the renderer needs it
                IFFmpegRenderer::InitFailureReason failureReason;
                if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, config, &failureReason,
                                          [config, pass, params, this]() -> IFFmpegRenderer* { return createHwAccelRenderer(config, pass, params->videoFormat); })) {
                    return true;
                }
                else if (failureReason == IFFmpegRenderer::InitFailureReason::NoHardwareSupport) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Skipping remaining hwaccels due lack of hardware support for specified codec");
                    return false;
                }
            }
        }
    }

    if (hwaccelOnlyDecoder) {
        return false;  // §AV1-HW-GATE：hwaccel 都試過了，後面只剩軟體輸出的路徑
    }

    if (decoder_pix_fmts == NULL) {
        // Supported output pixel formats are unknown. We'll just try DRM/SDL and hope it can cope.

#ifdef HAVE_XR_VIDEO
        // §VR M3a X3：XR 模式的真正串流 decoder 先試不建 GPU 物件的 backend（見 XrSwBackend）
        if (params->xr != nullptr && !params->testFrameOnly && XrRenderer::available(params->xr)) {
            XrContext* xr = params->xr;
            if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                      [xr]() -> IFFmpegRenderer* { return new XrSwBackend(xr); })) {
                return true;
            }
        }
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §J.3.e.2.i — RS_D3D11 設定下要跳過所有 Vulkan renderer，落到
        // SDL D3D11/OpenGL renderer.  否則 SW decode + libplacebo Vulkan
        // renderer 會被選到（PlVkRenderer 沒接 FRUC），效能 overlay 顯示
        // 「補幀 未啟用」就是這個原因.
        auto* prefsForVk = StreamingPreferences::get(nullptr);
        bool prefsForceD3D11ForVk = (prefsForVk && prefsForVk->rendererSelection == StreamingPreferences::RS_D3D11) || srvAssistWantsD3D11();

        // §F6 — frontend 決策為 PlVk：在 DrmRenderer 之前先試 PlVk
        if (preferPlVkFrontend && !prefsForceD3D11ForVk && tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                  []() -> IFFmpegRenderer* { return new PlVkRenderer(); })) {
            return true;
        }
#endif

#ifdef HAVE_DRM
        if ((glIsSlow || vulkanIsSlow) && tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                  []() -> IFFmpegRenderer* { return new DrmRenderer(); })) {
            return true;
        }
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §F6 — preferPlVkFrontend 時上面已試過，不重試
        if (!prefsForceD3D11ForVk && !vulkanIsSlow && !preferPlVkFrontend && tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                  []() -> IFFmpegRenderer* { return new PlVkRenderer(); })) {
            return true;
        }
#endif

#ifdef Q_OS_DARWIN
        if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                  []() -> IFFmpegRenderer* { return VTMetalRendererFactory::createRenderer(false); })) {
            return true;
        }
#endif

        if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, nullptr, nullptr,
                                  []() -> IFFmpegRenderer* { return new SdlRenderer(); })) {
            return true;
        }

        return false;
    }

    // HACK: Avoid using YUV420P on h264_mmal. It can cause a deadlock inside the MMAL libraries.
    // Even if it didn't completely deadlock us, the performance would likely be atrocious.
    if (strcmp(decoder->name, "h264_mmal") == 0) {
#ifdef HAVE_MMAL
        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_PREFERRED_PIXEL_FORMAT(MmalRenderer);
        }

        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(MmalRenderer);
        }
#endif

        // Give up if we can't use MmalRenderer for h264_mmal
        return false;
    }

    // Check if any of our decoders prefer any of the pixel formats first
    for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §F6 — PlVk frontend 優先：排在 DrmRenderer 之前
        if (preferPlVkFrontend) {
            TRY_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
#endif
#ifdef HAVE_DRM
        TRY_PREFERRED_PIXEL_FORMAT(DrmRenderer);
#endif
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        if (!vulkanIsSlow && !preferPlVkFrontend) {
            TRY_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
#endif
        if (!glIsSlow) {
            TRY_PREFERRED_PIXEL_FORMAT(SdlRenderer);
        }
    }

    // Nothing prefers any of them. Let's see if anyone will tolerate one.
    for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // §F6 — PlVk frontend 優先：排在 DrmRenderer 之前
        if (preferPlVkFrontend) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
#endif
#ifdef HAVE_DRM
        TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(DrmRenderer);
#endif
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        if (!vulkanIsSlow && !preferPlVkFrontend) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
#endif
        if (!glIsSlow) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(SdlRenderer);
        }
    }

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    // §F6 — preferPlVkFrontend 時兩個迴圈都已試過 PlVk，不再重試
    if (vulkanIsSlow && !preferPlVkFrontend) {
        // If we got here with VULKAN_IS_SLOW, DrmRenderer didn't work,
        // so we have to resort to PlVkRenderer.
        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(PlVkRenderer);
        }
    }
#endif

    if (glIsSlow) {
        // If we got here with GL_IS_SLOW, DrmRenderer didn't work, so we have
        // to resort to SdlRenderer.
        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_PREFERRED_PIXEL_FORMAT(SdlRenderer);
        }
        for (int i = 0; decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
            TRY_SUPPORTED_NON_PREFERRED_PIXEL_FORMAT(SdlRenderer);
        }
    }

    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "No renderer can handle output from decoder: %s",
                decoder->name);

    // If we made it here, we couldn't find anything
    return false;
}

int FFmpegVideoDecoder::getAVCodecCapabilities(const AVCodec *codec)
{
    int caps = codec->capabilities;

    // There are a bunch of out-of-tree OMX decoder implementations
    // from various SBC manufacturers that all seem to forget to set
    // AV_CODEC_CAP_HARDWARE (probably because the upstream OMX code
    // also doesn't set it). Avoid a false decoder warning on startup
    // by setting it ourselves.
    if (QString::fromUtf8(codec->name).endsWith("_omx", Qt::CaseInsensitive)) {
        caps |= AV_CODEC_CAP_HARDWARE;
    }

    return caps;
}

bool FFmpegVideoDecoder::isDecoderMatchForParams(const AVCodec *decoder, PDECODER_PARAMETERS params)
{
    SDL_assert(params->videoFormat & (VIDEO_FORMAT_MASK_H264 | VIDEO_FORMAT_MASK_H265 | VIDEO_FORMAT_MASK_AV1));

#if defined(HAVE_MMAL) && !defined(ALLOW_EGL_WITH_MMAL)
    // Only enable V4L2M2M by default on non-MMAL (RPi) builds. The performance
    // of the V4L2M2M wrapper around MMAL is not enough for 1080p 60 FPS, so we
    // would rather show the missing hardware acceleration warning when the user
    // is in Full KMS mode rather than try to use a poorly performing hwaccel.
    // See discussion on https://github.com/jc-kynesim/rpi-ffmpeg/pull/25
    if (strcmp(decoder->name, "h264_v4l2m2m") == 0) {
        return false;
    }
#endif

    return ((params->videoFormat & VIDEO_FORMAT_MASK_H264) && decoder->id == AV_CODEC_ID_H264) ||
           ((params->videoFormat & VIDEO_FORMAT_MASK_H265) && decoder->id == AV_CODEC_ID_HEVC) ||
           ((params->videoFormat & VIDEO_FORMAT_MASK_AV1)  && decoder->id == AV_CODEC_ID_AV1);
}

bool FFmpegVideoDecoder::tryInitializeHwAccelDecoder(PDECODER_PARAMETERS params, int pass, QSet<const AVCodec*>& terminallyFailedHardwareDecoders)
{
    const AVCodec* decoder;
    void* codecIterator;

    SDL_assert(pass <= MAX_DECODER_PASS);

    // Iterate through hwaccel decoders
    codecIterator = NULL;
    while ((decoder = av_codec_iterate(&codecIterator))) {
        // Skip codecs that aren't decoders
        if (!av_codec_is_decoder(decoder)) {
            continue;
        }

        // Skip decoders that don't match our decoding parameters
        if (!isDecoderMatchForParams(decoder, params)) {
            continue;
        }

        // Skip non-hwaccel hardware decoders
        if (getAVCodecCapabilities(decoder) & AV_CODEC_CAP_HARDWARE) {
            continue;
        }

        // Skip hardware decoders that have returned a terminal failure status
        if (terminallyFailedHardwareDecoders.contains(decoder)) {
            continue;
        }

        // §J.3.f — when shouldPreferVulkanDecoderCascade() (RS_VULKAN
        // preference OR VIPLE_USE_VK_DECODER=1 env), skip decoders that
        // don't advertise any Vulkan hwaccel.  Mainly to bypass libdav1d
        // (the AV1 default in our ffmpeg build) which has no hwaccel —
        // so the iteration falls through to the native `av1` decoder
        // which DOES have VK_KHR_video_decode_av1 in its hw_configs.
        // Without this skip, libdav1d wins decoder selection and Vulkan
        // path never gets tried.
        if (shouldPreferVulkanDecoderCascade() && hasVulkanVideoDecodeQueue()) {
            bool decoderHasVulkan = false;
            for (int j = 0; ; ++j) {
                const AVCodecHWConfig* cfg = avcodec_get_hw_config(decoder, j);
                if (!cfg) break;
                if (cfg->device_type == AV_HWDEVICE_TYPE_VULKAN) {
                    decoderHasVulkan = true;
                    break;
                }
            }
            if (!decoderHasVulkan) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.f skipping decoder=%s — no Vulkan hwaccel "
                            "(RS_VULKAN preference or VIPLE_USE_VK_DECODER=1 active)",
                            decoder->name);
                continue;
            }
        }

        // §J.3.c.1 — Vulkan-first override.  Same logic as the one in
        // tryInitializeRendererForUnknownDecoder; this is the primary
        // cascade path for known decoders (HEVC/H264).  When
        // shouldPreferVulkanDecoderCascade() (RS_VULKAN preference OR
        // VIPLE_USE_VK_DECODER=1 env), scan for AV_HWDEVICE_TYPE_VULKAN
        // first before the regular cascade order picks D3D11VA.  Only
        // kicks in on pass=0 to avoid double-trying on subsequent passes.
        if (pass == 0) {
            if (shouldPreferVulkanDecoderCascade() && hasVulkanVideoDecodeQueue()) {
                // v1.4.161 §R2-ι-2: R2-θ-2 AV1 skip 已 revert. AV1+Vulkan-first
                // path 恢復可用; 真 fix 在 §R2-ι-3 (lazy native VkVideoSession).
                for (int j = 0; ; ++j) {
                    const AVCodecHWConfig* cfg = avcodec_get_hw_config(decoder, j);
                    if (!cfg) break;
                    if (cfg->device_type != AV_HWDEVICE_TYPE_VULKAN) continue;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VK-VIDEO] §J.3.c.1 VIPLE_USE_VK_DECODER=1 — "
                                "trying Vulkan hwaccel first (decoder=%s, hw_config[%d])",
                                decoder->name, j);
                    IFFmpegRenderer::InitFailureReason failureReason;
                    if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, cfg, &failureReason,
                                              [cfg, params, this]() -> IFFmpegRenderer* { return createHwAccelRenderer(cfg, 0, params->videoFormat); })) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VK-VIDEO] §J.3.c.1 Vulkan-first override SUCCESS");
                        return true;
                    }
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VK-VIDEO] §J.3.c.1 Vulkan-first override failed (reason=%d) — "
                                "falling through to standard cascade",
                                (int)failureReason);
                    break;
                }
            }
        }

        // Look for the first matching hwaccel hardware decoder
        for (int i = 0;; i++) {
            const AVCodecHWConfig *config = avcodec_get_hw_config(decoder, i);
            if (!config) {
                // No remaining hwaccel options
                break;
            }

            // Initialize the hardware codec and submit a test frame if the renderer needs it
            IFFmpegRenderer::InitFailureReason failureReason;
            if (tryInitializeRenderer(decoder, AV_PIX_FMT_NONE, params, config, &failureReason,
                                      [config, pass, params, this]() -> IFFmpegRenderer* { return createHwAccelRenderer(config, pass, params->videoFormat); })) {
                return true;
            }
            else if (failureReason == IFFmpegRenderer::InitFailureReason::NoHardwareSupport) {
                terminallyFailedHardwareDecoders.insert(decoder);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Skipping remaining hwaccels due lack of hardware support for specified codec");
                break;
            }
        }
    }

    return false;
}

bool FFmpegVideoDecoder::isZeroCopyFormat(AVPixelFormat format)
{
    const AVPixFmtDescriptor* formatDesc = av_pix_fmt_desc_get(format);
    return (formatDesc && !!(formatDesc->flags & AV_PIX_FMT_FLAG_HWACCEL));
}

bool FFmpegVideoDecoder::tryInitializeNonHwAccelDecoder(PDECODER_PARAMETERS params, bool requireZeroCopyFormat, QSet<const AVCodec*>& terminallyFailedHardwareDecoders)
{
    const AVCodec* decoder;
    void* codecIterator;

    // Iterate through non-hwaccel and non-standard hwaccel hardware decoders that have AV_CODEC_CAP_HARDWARE set
    codecIterator = NULL;
    while ((decoder = av_codec_iterate(&codecIterator))) {
        // Skip codecs that aren't decoders
        if (!av_codec_is_decoder(decoder)) {
            continue;
        }

        // Skip decoders that don't match our decoding parameters
        if (!isDecoderMatchForParams(decoder, params)) {
            continue;
        }

        // Skip software/hybrid decoders and normal hwaccel decoders (which were handled in the loop above)
        if (!(getAVCodecCapabilities(decoder) & AV_CODEC_CAP_HARDWARE)) {
            continue;
        }

        // Skip decoders without zero-copy output formats if requested
        if (requireZeroCopyFormat) {
            const AVPixelFormat* decoder_pix_fmts;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
            if (avcodec_get_supported_config(nullptr, decoder, AV_CODEC_CONFIG_PIX_FORMAT, 0,
                                             (const void**)&decoder_pix_fmts, nullptr) < 0) {
                decoder_pix_fmts = nullptr;
            }
#else
            decoder_pix_fmts = decoder->pix_fmts;
#endif
            bool foundZeroCopyFormat = false;
            for (int i = 0; decoder_pix_fmts && decoder_pix_fmts[i] != AV_PIX_FMT_NONE; i++) {
                if (isZeroCopyFormat(decoder_pix_fmts[i])) {
                    foundZeroCopyFormat = true;
                    break;
                }
            }

            if (!foundZeroCopyFormat) {
                continue;
            }
        }

        // Skip hardware decoders that have returned a terminal failure status
        if (terminallyFailedHardwareDecoders.contains(decoder)) {
            continue;
        }

        // Try to initialize this decoder both as hwaccel and non-hwaccel
        if (tryInitializeRendererForUnknownDecoder(decoder, params, true)) {
            return true;
        }
    }

    return false;
}

// §LOGHYG-A5 — 記錄「真正的 decoder（非 test-only）前一次 initialize 是否
// 失敗」。跨 decoder 實例保留（Session 失敗重試會重建 decoder），成功即清除。
static bool s_LastInitializeFailed = false;

bool FFmpegVideoDecoder::initialize(PDECODER_PARAMETERS params)
{
    // §LOGHYG-A5 — 首次嘗試維持 INFO；只有「前一次真實 init 失敗」的重試
    // 才升 AV_LOG_DEBUG 直到首幀解碼（decoderThreadProc 首幀成功處會降回
    // INFO，與本旗標一致）。test-only 探測失敗是常態（本來就在試支援度），
    // 不列入旗標也不升級 —— 否則啟動期 codec cascade 每次都重灌 ~8000 行
    // GUID 表 DEBUG log。
    av_log_set_level((!m_TestOnly && s_LastInitializeFailed) ? AV_LOG_DEBUG
                                                             : AV_LOG_INFO);

    // §F6 — 把影響 decoder / renderer 選擇的 dev-only 環境變數覆寫（含散在
    // vkfruc.cpp 的 VIPLE_VKFRUC_*）在這裡各印一次；每個名稱整個行程只印一次
    Utils::logDevEnvOverrides();

    // §VR（M1a）：VR session 的串流 decoder 改用 pts 配對 0x81 metadata。
    // 串流 decoder 在 LiStartConnection 內的 drSetup 建立，那時 VrFlags 已經生效；
    // test decoder（codec 探測）一律不啟用。vrFlags==0 時行為完全不變（不變式 5）。
    vrLogVerifyFinal();
    m_VrTracker.reset();
    m_VrVerify.reset();
    m_VrNeedIdr = false;
    m_VrConsecutiveDecodeErrors = 0;
    m_VrDropOnMetaMiss = false;
    m_VrMetaMissDropped = 0;
    m_VrPendingMetaValid = false;
    m_VrLossHold.reset(0);
    m_VrPairHeld = false;
    m_VrLossHoldLogUs = 0;
    m_VrLossHoldLogged = VrLossHold::Gate::Stats();
    m_VrDecHang.configure(false);  // 解碼執行緒開跑時才知道要不要開
    if (!m_TestOnly && !params->testOnly && (LiGetVrFlags() & VIPLE_VR_SF_ENABLED)) {
        // M4a R1：幀要畫進 XR projection 才需要 render pose；--vr-emulate（平面）維持 M1a 只統計
        m_VrDropOnMetaMiss = (params->xr != nullptr);
        // §VR-LOSS-HOLD-SHOW：intra 恢復、而且不是 lossHold（AV1 那條是停送到 IDR）的場次才需要
        {
            const uint32_t vf = LiGetVrFlags();
            const bool intra = (vf & VIPLE_VR_SF_RECOVERY_INTRA) != 0 && (vf & VIPLE_VR_SF_LOSS_HOLD) == 0;
            m_VrLossHold.reset(intra ? VrLossHold::waveFrames() : 0);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LOSSHOLD] %s (intra=%d waveFrames=%d)",
                        m_VrLossHold.enabled() ? "on: frames decoded after a lost one are not shown until a clean refresh wave or IDR"
                                               : "off",
                        intra ? 1 : 0, VrLossHold::waveFrames());
        }
        VrRenderMetaRing::reset();
        VrDecodeTiming::reset();
        auto* vrPrefs = StreamingPreferences::get(nullptr);
        m_VrTracker = std::make_unique<VrFrameMetaTracker>(vrPrefs ? vrPrefs->vrInjectDropEvery : 0,
                                                           vrPrefs ? vrPrefs->vrInjectLossSec : 0);
    }
    else if (!m_TestOnly && !params->testOnly) {
        // §VIPLE-2D-PERF：預先配置 4096 筆樣本空間，避免串流期間 vector 重新配置
        std::lock_guard<std::mutex> lock(m_2DPerfMutex);
        m_2DPerfHostSamples.reserve(4096);
        m_2DPerfRttSamples.reserve(4096);
        m_2DPerfDecodeSamples.reserve(4096);
        m_2DPerfQueueSamples.reserve(4096);
        m_2DPerfRenderSamples.reserve(4096);
        m_2DPerfTotalSamples.reserve(4096);
        m_2DPerfFrames = 0;
        m_2DPerfNetDrop = 0;
        m_2DPerfPacerDrop = 0;
        m_2DPerfWindowStartUs = 0;
    }

    // §VR-DUAL-EYE／§VR-DUAL-AV1：協商到 dual=1 的場次，兩個解碼器各解半張（每眼一張），renderer 也照一隻眼的尺寸建
    m_VrDual = m_VrTracker != nullptr && VrDualEye::active() &&
               (params->videoFormat & (VIDEO_FORMAT_MASK_H265 | VIDEO_FORMAT_MASK_AV1)) != 0;
    m_DualStats.clear();
    m_DualTotal.clear();
    m_DualLogUs = 0;
    m_DualLoggedBad = false;
    DECODER_PARAMETERS eyeParams = *params;
    if (m_VrDual) {
        eyeParams.width /= 2;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] two pictures per frame: %dx%d per eye, one decoder each",
                    eyeParams.width, eyeParams.height);
    }

    bool ok = initializeInternal(m_VrDual ? &eyeParams : params);
    if (!m_TestOnly) {
        s_LastInitializeFailed = !ok;
    }
    return ok;
}

bool FFmpegVideoDecoder::initializePyroWave(PDECODER_PARAMETERS params)
{
    if (!PyroWaveDecoderBridge::isHardwareAvailable()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[PyroWave] Vulkan hardware decoder unavailable on this device");
        return false;
    }

    const AVPixelFormat requiredFormat = PyroWaveDecoderBridge::getOutputPixelFormat(params->videoFormat);

    auto tryInitBackend = [&](std::function<IFFmpegRenderer*()> createRendererFunc) -> bool {
        DECODER_PARAMETERS initParams = *params;
        initParams.testFrameOnly = m_TestOnly;

        m_HwDecodeCfg = nullptr;
        m_PyroWaveBridge = std::make_unique<PyroWaveDecoderBridge>();

        m_BackendRenderer = createRendererFunc();
        if (!m_BackendRenderer) {
            reset();
            return false;
        }

        // §PYROWAVE-ZC：libplacebo renderer 要在 initialize 之前就知道，建 device 時才會開
        // PyroWave 需要的 Vulkan 功能
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        // 開發／A/B 量測專用：VIPLE_PYROWAVE_FORCE_COPY=1 強制走拷貝版（同 VIPLE_VK_FRUC_PROBE 一類，非使用者設定）
        static const bool s_PwForceCopy = qEnvironmentVariableIntValue("VIPLE_PYROWAVE_FORCE_COPY") != 0;
        auto* pwPlVk = s_PwForceCopy ? nullptr : dynamic_cast<PlVkRenderer*>(m_BackendRenderer);
        if (pwPlVk) {
            pwPlVk->enablePyroWaveInterop();
        }
#endif

        if (!initializeRendererInternal(m_BackendRenderer, &initParams)) {
            reset();
            return false;
        }

        // 先試零複製（共用 renderer 的 VkDevice、直接解碼進 AVVkFrame），不行就退回拷貝版
        bool pwZeroCopy = false;
#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
        PyroWaveVkInterop pwInterop;
        if (pwPlVk && pwPlVk->getPyroWaveInterop(&pwInterop)) {
            pwZeroCopy = m_PyroWaveBridge->initializeZeroCopy(pwInterop, initParams.videoFormat,
                                                              initParams.width, initParams.height);
        }
#endif
#ifdef HAVE_XR_VIDEO
        // §PYROWAVE-XR-ZC：XR 串流（XrSwBackend）直接解碼進 XR 的 VkDevice，XrVideo 原地 map、不回讀 CPU
        if (!pwZeroCopy && initParams.xr != nullptr && dynamic_cast<XrSwBackend*>(m_BackendRenderer) != nullptr &&
            initParams.xr->video() != nullptr) {
            PyroWaveVkInterop xrInterop;
            if (initParams.xr->video()->pyroWaveInterop(&xrInterop)) {
                pwZeroCopy = m_PyroWaveBridge->initializeZeroCopy(xrInterop, initParams.videoFormat,
                                                                  initParams.width, initParams.height);
            }
        }
#endif
        if (!pwZeroCopy &&
            !m_PyroWaveBridge->initialize(initParams.videoFormat, initParams.width, initParams.height)) {
            reset();
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PYROWAVE-ZC] renderer '%s': %s path",
                    m_BackendRenderer->getRendererName(), pwZeroCopy ? "zero-copy" : "copy");

        if (!createFrontendRenderer(&initParams, false)) {
            reset();
            return false;
        }

        if (!m_FrontendRenderer->isPixelFormatSupported(initParams.videoFormat, requiredFormat)) {
            reset();
            return false;
        }

        m_RequiredPixelFormat = requiredFormat;
        m_OriginalVideoWidth = initParams.width;
        m_OriginalVideoHeight = initParams.height;
        m_StreamFps = initParams.frameRate;
        m_VideoFormat = initParams.videoFormat;
        m_CurrentTestMode = m_TestOnly ? TestMode::TestFrameOnly : TestMode::NoTesting;
        // §FLAT-FRUC-SRV：向量包裝方式跟 codec 有關（0=H.264、1=HEVC、2=AV1、-1=其他）
        FlatMv::setCodec((initParams.videoFormat & VIDEO_FORMAT_MASK_AV1)  ? 2 :
                         (initParams.videoFormat & VIDEO_FORMAT_MASK_H265) ? 1 :
                         (initParams.videoFormat & VIDEO_FORMAT_MASK_H264) ? 0 : -1);

        m_VideoDecoderCtx = avcodec_alloc_context3(nullptr);
        if (!m_VideoDecoderCtx) {
            reset();
            return false;
        }
        m_VideoDecoderCtx->width = initParams.width;
        m_VideoDecoderCtx->height = initParams.height;
        m_VideoDecoderCtx->pix_fmt = requiredFormat;

        AVDictionary* options = nullptr;
        bool prepOk = m_BackendRenderer->prepareDecoderContext(m_VideoDecoderCtx, &options);
        av_dict_free(&options);
        if (!prepOk) {
            reset();
            return false;
        }

        AVFrame* testFrame = av_frame_alloc();
        if (!testFrame) {
            reset();
            return false;
        }
        bool testOk = m_PyroWaveBridge->createTestFrame(testFrame) &&
                      m_FrontendRenderer->testRenderFrame(testFrame);
        av_frame_free(&testFrame);
        if (!testOk) {
            reset();
            return false;
        }

        if (!m_TestOnly) {
            m_Pacer = new Pacer(m_FrontendRenderer, &m_ActiveWndVideoStats);
            if (!isVrSession()) {
                m_Pacer->onRendered = [this](uint64_t b, uint64_t a, const AVFrame* f) { onPacerRendered(b, a, f); };
            }
            const bool xrPacingOff = initParams.xr != nullptr;
            if (!m_Pacer->initialize(initParams.window, initParams.frameRate,
                                     !xrPacingOff &&
                                     (initParams.enableFramePacing ||
                                      (initParams.enableVsync &&
                                       (m_FrontendRenderer->getRendererAttributes() & RENDERER_ATTRIBUTE_FORCE_PACING))))) {
                reset();
                return false;
            }

            m_NeedsSpsFixup = false;
            Session::get()->getOverlayManager().setOverlayRenderer(m_FrontendRenderer);
            m_FrontendRenderer->prepareToRender();

            m_DecoderThreadExited.store(false);
            m_DecoderThread = SDL_CreateThread(FFmpegVideoDecoder::decoderThreadProcThunk, "FFDecoder", (void*)this);
            if (!m_DecoderThread) {
                reset();
                return false;
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[PyroWave] Renderer '%s' chosen for PyroWave format 0x%x (%dx%d@%d)",
                        m_FrontendRenderer->getRendererName(),
                        initParams.videoFormat,
                        initParams.width,
                        initParams.height,
                        initParams.frameRate);
        }

        return true;
    };

#ifdef HAVE_XR_VIDEO
    if (params->xr != nullptr && !m_TestOnly && XrRenderer::available(params->xr)) {
        XrContext* xr = params->xr;
        if (tryInitBackend([xr]() -> IFFmpegRenderer* { return new XrSwBackend(xr); })) {
            return true;
        }
    }
#endif

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    auto* vkPrefs = StreamingPreferences::get(nullptr);
    bool prefsForceD3D11 = (vkPrefs && vkPrefs->rendererSelection == StreamingPreferences::RS_D3D11) || srvAssistWantsD3D11();
    bool prefsWantVulkan = (vkPrefs && vkPrefs->rendererSelection == StreamingPreferences::RS_VULKAN) || srvAssistWantsVkFruc();
    if (!prefsForceD3D11 && prefsWantVulkan &&
        !(params->videoFormat & (VIDEO_FORMAT_MASK_10BIT | VIDEO_FORMAT_MASK_YUV444))) {
        if (tryInitBackend([]() -> IFFmpegRenderer* { return new VkFrucRenderer(0); })) {
            return true;
        }
    }
    if (!prefsForceD3D11) {
        if (tryInitBackend([]() -> IFFmpegRenderer* { return new PlVkRenderer(); })) {
            return true;
        }
    }
#endif

#ifdef HAVE_DRM
    if (tryInitBackend([]() -> IFFmpegRenderer* { return new DrmRenderer(); })) {
        return true;
    }
#endif

    if (tryInitBackend([]() -> IFFmpegRenderer* { return new SdlRenderer(); })) {
        return true;
    }

#if defined(HAVE_LIBPLACEBO_VULKAN) && !defined(Q_OS_ANDROID)
    if (prefsForceD3D11 && (params->videoFormat & VIDEO_FORMAT_MASK_10BIT)) {
        if (tryInitBackend([]() -> IFFmpegRenderer* { return new PlVkRenderer(); })) {
            return true;
        }
    }
#endif

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "[PyroWave] No suitable renderer found for PyroWave format 0x%x",
                 params->videoFormat);
    return false;
}

bool FFmpegVideoDecoder::initializeInternal(PDECODER_PARAMETERS params)
{

    if (params->videoFormat & VIDEO_FORMAT_MASK_PYROWAVE) {
        return initializePyroWave(params);
    }

    // §J.3.e.2.i.3.e-SW — RS_VULKAN 設定 (default) 或 VIPLE_VKFRUC_SW=1
    // 觸發時，force SW h264/hevc/av1 decoder BEFORE HW cascade.  原因是
    // FFmpeg-Vulkan hwcontext HW path 還會 crash (docs/J.3.e.2.i_*.md
    // known-broken)，VkFruc 必須走 SW 上傳路徑.
    //
    // §J.3.f override (2026-05-03) — 當 VIPLE_USE_VK_DECODER=1 時，跳過
    // 這條 SW-force 短路，讓 cascade 走到 line 1620 的 Vulkan-first 分支
    // 並試 av1_vulkan / hevc_vulkan / h264_vulkan hwaccel.  ffmpeg 8.1 的
    // vulkan hwaccel 經 2026-05-03 雙端 ffmpeg CLI smoke test 確認在這台
    // NV driver 上對三種 codec 都能 init + decode（與 §J.3.e.2.i.8 Phase
    // 3d.6 raw integration grey 不同；ffmpeg 包裝多走 parser/DPB 程式碼
    // 路徑，避開了我們自製 nvvideoparser 的 9 個 bug）.  失敗會 fall
    // through 標準 cascade（D3D11VA/DXVA2）保底.
    auto* vkPrefs2 = StreamingPreferences::get(nullptr);
    bool prefsForceD3D11_2 = (vkPrefs2 && vkPrefs2->rendererSelection == StreamingPreferences::RS_D3D11) || srvAssistWantsD3D11();
    bool prefsWantVulkan_2 = (vkPrefs2 && vkPrefs2->rendererSelection == StreamingPreferences::RS_VULKAN) || srvAssistWantsVkFruc();
    // §B-DUMP — VIPLE_VKFRUC_DUMP_DIR implicitly forces VkFrucRenderer SW.
    bool envDumpDir_2      = !qgetenv("VIPLE_VKFRUC_DUMP_DIR").isEmpty();
    bool envForceVulkan_2  = qEnvironmentVariableIntValue("VIPLE_VKFRUC_SW") != 0 || envDumpDir_2;
    // §B-DUMP — same suppression as block 1.
    bool envWantVkDecoder  = shouldPreferVulkanDecoderCascade() && !envDumpDir_2;
    // §REVIEW-1118：強制軟體解碼時這段自動優先會直接載入 Vulkan 硬解並 return，使用者的設定不會生效
    if (params->vds == StreamingPreferences::VDS_FORCE_SOFTWARE) {
        envWantVkDecoder = false;
    }
    // §V1 2026-12-02 — Linux server 協力不再把 envWantVkDecoder 關掉.  先走
    // Vulkan hwaccel cascade（VkFrucRenderer 已修好 QueueSubmit2 的 NULL
    // queue 與跨 device 進入點快取問題），全部失敗才落到下面的軟體解碼
    // 迴圈，仍可用 VkFrucRenderer(swUpload=true) 做 CPU 解碼＋Vulkan 上傳.
    if (envWantVkDecoder) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SW] Vulkan decoder cascade active (RS_VULKAN "
                    "preference or VIPLE_USE_VK_DECODER=1) — skipping SW-force "
                    "block; standard cascade will probe Vulkan hwaccel first "
                    "(§J.3.f integration 2026-05-04)");
    }
    if ((!prefsForceD3D11_2 || envDumpDir_2) && !envWantVkDecoder && (prefsWantVulkan_2 || envForceVulkan_2)) {
        // §J.3.e.2.i.8 Phase 3 — for AV1 the FFmpeg-internal `av1` decoder in
        // our avcodec-62 build is a HW-only stub ("Your platform doesn't
        // support hardware accelerated AV1 decoding" / "Failed to get pixel
        // format" → test decode aborts).  Prefer `libdav1d` first (the
        // dav1d.dll-backed SW decoder is registered in our build); fall back
        // to `av1` only if libdav1d isn't available at runtime.
        const char* candidateNames[3] = { nullptr, nullptr, nullptr };
        if (params->videoFormat & VIDEO_FORMAT_MASK_H264) {
            candidateNames[0] = "h264";
        } else if (params->videoFormat & VIDEO_FORMAT_MASK_H265) {
            candidateNames[0] = "hevc";
        } else if (params->videoFormat & VIDEO_FORMAT_MASK_AV1) {
            candidateNames[0] = "libdav1d";
            candidateNames[1] = "av1";
        }
        for (int ci = 0; ci < 3 && candidateNames[ci]; ci++) {
            const char* swDecoderName = candidateNames[ci];
            const AVCodec* swDec = avcodec_find_decoder_by_name(swDecoderName);
            if (!swDec) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VKFRUC-SW] software decoder '%s' not registered, "
                            "trying next candidate", swDecoderName);
                continue;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] forcing software decoder '%s' "
                        "for VkFrucRenderer SW upload path", swDecoderName);
            if (tryInitializeRendererForUnknownDecoder(swDec, params, false)) {
                return true;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC-SW] SW decoder '%s' init failed", swDecoderName);
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-SW] all SW decoder candidates failed — falling "
                    "through to standard cascade");
    }

    // §J.3.f auto-prefer (2026-05-03) — when VIPLE_USE_VK_DECODER=1, force-try
    // the codec's native decoder by name (h264 / hevc / av1) BEFORE the standard
    // tryInitializeHwAccelDecoder cascade.  Mirrors the user-facing
    // HEVC/AV1_DECODER_HINT path but automatic.
    //
    // Why: tryInitializeHwAccelDecoder's av_codec_iterate() iteration somehow
    // doesn't reach native hevc/av1 in this build (likely libdav1d wrapper
    // registers as AV1's primary AVCodec and the iterator picks it before the
    // native decoder; for HEVC the symptom is similar even though there's no
    // wrapper, so probably some pre-condition skip we haven't traced yet).
    // Forcing by name guarantees we try the decoder with Vulkan hwaccel.
    //
    // tryInitializeRendererForUnknownDecoder(decoder, params, true /* tryHwAccel */)
    // routes to the line 1620 cascade where VIPLE_USE_VK_DECODER=1 picks up
    // and runs PlVkRenderer + hw_frames_ctx allocation (via the override in
    // plvk.cpp).  Failure falls through to the standard cascade unchanged.
    // §AV1-HW-GATE：確定沒有 AV1 硬解就不試（這裡與下面的 hwaccel 迴圈）。軟體解碼與 AV1_DECODER_HINT 照舊
    const bool skipAv1Hw = (params->videoFormat & VIDEO_FORMAT_MASK_AV1) != 0 &&
                           params->vds != StreamingPreferences::VDS_FORCE_SOFTWARE && provesNoAv1Hardware();
    if (envWantVkDecoder && !skipAv1Hw) {
        const char* candidateName = nullptr;
        if (params->videoFormat & VIDEO_FORMAT_MASK_H264) candidateName = "h264";
        else if (params->videoFormat & VIDEO_FORMAT_MASK_H265) candidateName = "hevc";
        else if (params->videoFormat & VIDEO_FORMAT_MASK_AV1)  candidateName = "av1";
        if (candidateName) {
            const AVCodec* nativeDec = avcodec_find_decoder_by_name(candidateName);
            if (nativeDec) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.f auto-prefer native '%s' decoder "
                            "for Vulkan hwaccel cascade", candidateName);
                if (tryInitializeRendererForUnknownDecoder(nativeDec, params, true)) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-VK-VIDEO] §J.3.f auto-prefer SUCCESS (decoder=%s)",
                                candidateName);
                    return true;
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VK-VIDEO] §J.3.f auto-prefer failed for '%s' — "
                            "falling through to standard cascade", candidateName);
            }
        }
    }

    // First try decoders that the user has manually specified via environment variables.
    // These must output surfaces in one of the formats that one of our renderers supports,
    // which is currently:
    // - AV_PIX_FMT_DRM_PRIME
    // - AV_PIX_FMT_MMAL
    // - AV_PIX_FMT_YUV420P
    // - AV_PIX_FMT_YUVJ420P
    // - AV_PIX_FMT_NV12
    // - AV_PIX_FMT_NV21
    // §F6 — *_DECODER_HINT 是 dev-only 覆寫（有設定時各印一次）
    Utils::logDevEnvOverride("H264_DECODER_HINT");
    Utils::logDevEnvOverride("HEVC_DECODER_HINT");
    Utils::logDevEnvOverride("AV1_DECODER_HINT");
    {
        QString h264DecoderHint = qgetenv("H264_DECODER_HINT");
        if (!h264DecoderHint.isEmpty() && (params->videoFormat & VIDEO_FORMAT_MASK_H264)) {
            QByteArray decoderString = h264DecoderHint.toUtf8();
            if (tryInitializeRendererForUnknownDecoder(avcodec_find_decoder_by_name(decoderString.constData()), params, true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Using custom H.264 decoder (H264_DECODER_HINT): %s",
                            decoderString.constData());
                return true;
            }
            else {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Custom H.264 decoder (H264_DECODER_HINT) failed to load: %s",
                             decoderString.constData());
            }
        }
    }
    {
        QString hevcDecoderHint = qgetenv("HEVC_DECODER_HINT");
        if (!hevcDecoderHint.isEmpty() && (params->videoFormat & VIDEO_FORMAT_MASK_H265)) {
            QByteArray decoderString = hevcDecoderHint.toUtf8();
            if (tryInitializeRendererForUnknownDecoder(avcodec_find_decoder_by_name(decoderString.constData()), params, true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Using custom HEVC decoder (HEVC_DECODER_HINT): %s",
                            decoderString.constData());
                return true;
            }
            else {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Custom HEVC decoder (HEVC_DECODER_HINT) failed to load: %s",
                             decoderString.constData());
            }
        }
    }
    {
        QString av1DecoderHint = qgetenv("AV1_DECODER_HINT");
        if (!av1DecoderHint.isEmpty() && (params->videoFormat & VIDEO_FORMAT_MASK_AV1)) {
            QByteArray decoderString = av1DecoderHint.toUtf8();
            if (tryInitializeRendererForUnknownDecoder(avcodec_find_decoder_by_name(decoderString.constData()), params, true)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Using custom AV1 decoder (AV1_DECODER_HINT): %s",
                            decoderString.constData());
                return true;
            }
            else {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Custom AV1 decoder (AV1_DECODER_HINT) failed to load: %s",
                             decoderString.constData());
            }
        }
    }

    const AVCodec* decoder;
    void* codecIterator;

    // Look for a hardware decoder first unless software-only
    if (params->vds != StreamingPreferences::VDS_FORCE_SOFTWARE && !skipAv1Hw) {
        QSet<const AVCodec*> terminallyFailedHardwareDecoders;

        // Try tier 1 hwaccel decoders first
        if (tryInitializeHwAccelDecoder(params, 0, terminallyFailedHardwareDecoders)) {
            return true;
        }

        // Iterate through non-hwaccel and non-standard hwaccel hardware decoders that have AV_CODEC_CAP_HARDWARE set.
        //
        // We first try to find decoders with a hwaccel format that can be rendered without CPU copyback.
        // Failing that, we will accept a decoder that only supports copyback (or one with unknown pixfmts).
        if (tryInitializeNonHwAccelDecoder(params, true /* zero copy */, terminallyFailedHardwareDecoders)) {
            return true;
        }
        if (tryInitializeNonHwAccelDecoder(params, false /* zero copy */, terminallyFailedHardwareDecoders)) {
            return true;
        }

        // Try the remaining tiers of hwaccel decoders
        for (int pass = 1; pass <= MAX_DECODER_PASS; pass++) {
            if (tryInitializeHwAccelDecoder(params, pass, terminallyFailedHardwareDecoders)) {
                return true;
            }
        }
    }

    // §DEC-NOSW：XR 場次自動選解碼器時，下列情況不退回軟體解碼、直接報錯：
    //  - 硬體解碼器這個行程回過 ENOMEM（頭盔核心的緩衝區洩漏吃滿了，重啟裝置才會好）；
    //  - 像素率超過 1080p120（PCVR 每眼 1440 以上）：頭盔的 CPU 解不動（2026-11-24 實測每眼 2304 的 144 fps，每張 8～65 ms），
    //    畫面不能用、又白白耗電，不如明講。
    // 低像素率的虛擬螢幕（硬體不支援的格式）照舊可以用軟體解碼；使用者明確選強制軟體解碼也照舊。
    // testOnly 探測在 chooseDecoder 把 params->xr 清成 nullptr，不受這段影響。
    // §VR-DUAL-EYE：params 是一隻眼的寬度，要解的是兩倍
    const int64_t pixelRate = (int64_t)params->width * (m_VrDual ? 2 : 1) * params->height * params->frameRate;
    if (params->xr != nullptr && params->vds == StreamingPreferences::VDS_AUTO &&
            (hardwareDecoderNomemSeen() || pixelRate > (int64_t)1920 * 1080 * 120)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-DEC-NOSW] no hardware decoder for an XR session (format=0x%x %dx%d@%d nomem=%d) - not falling back to software decoding",
                     params->videoFormat, params->width, params->height, params->frameRate,
                     hardwareDecoderNomemSeen() ? 1 : 0);
    }
    // Iterate through all software decoders if allowed
    else if (params->vds != StreamingPreferences::VDS_FORCE_HARDWARE) {
        codecIterator = NULL;
        while ((decoder = av_codec_iterate(&codecIterator))) {
            // Skip codecs that aren't decoders
            if (!av_codec_is_decoder(decoder)) {
                continue;
            }

            // Skip decoders that don't match our decoding parameters
            if (!isDecoderMatchForParams(decoder, params)) {
                continue;
            }

            // Skip hardware decoders
            //
            // NB: We can't skip hwaccel decoders here because they can be both
            // hardware and software depending on whether an hwaccel is supplied.
            // Instead, we tell tryInitializeRendererForUnknownDecoder() not to
            // try hwaccel for this decoder.
            if (getAVCodecCapabilities(decoder) & AV_CODEC_CAP_HARDWARE) {
                continue;
            }

            // Try this decoder without hwaccel
            if (tryInitializeRendererForUnknownDecoder(decoder, params, false)) {
                return true;
            }
        }
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Unable to find working decoder for format: %x",
                 params->videoFormat);
    return false;
}

void FFmpegVideoDecoder::writeBuffer(PLENTRY entry, int& offset)
{
    // §PERF-1113：寫入目標是 m_Pkt->buf（submitDecodeUnit 從 pool 取好、大小已經夠），不再是 m_DecodeBuffer
    // §REVIEW-1111：SPS 是從網路來的。找不到起始碼、解析失敗時原本照樣往下做（nalStart 留在 0 時寫入起點會跑到緩衝區
    // 前一個位元組；write_nal_unit 回 −1 時 offset 倒退），解析函式庫本身也有兩處沒有上限（已另外補）。
    // 任何一步不對就照原樣複製這個 SPS，不做修正。
    bool spsFixed = false;
    // §REVIEW-1119：長度來自網路。fullLength 對不上、或 SPS 修正後變長，都會寫過 pool。
    // 放不下就讓呼叫端丟這幀（offset < 0），不要 memcpy。
    if (entry->length < 0 || offset < 0 ||
            (int64_t)offset + entry->length >
                (int64_t)m_PktBufPoolSize - AV_INPUT_BUFFER_PADDING_SIZE) {
        offset = -1;
        return;
    }
    // §REVIEW-1119：SPS 修正會把同一段再送進 h264bitstream，它會另外配置一份約 3/4 大小。
    // 正常 SPS 只有幾百位元組。超過 4096 就照原樣複製，避免超大 SPS 把解析緩衝區拉大，
    // 也避開 write_nal_unit 的 size*3/4 有號乘法。h264_new 失敗回空指標時不要再解析或釋放。
    // §PERF-R3（2026-11-26）：跟上一次修正過的 SPS 逐位元組相同，就直接貼上次的修正結果（修正只看輸入位元組，
    // 結果必然相同）。放得下的條件沿用下面的 fixupFits（不放寬），放不下時退回原本路徑（它會原樣複製）
    if (m_NeedsSpsFixup && entry->bufferType == BUFFER_TYPE_SPS &&
            entry->length >= 5 && entry->length <= 4096 &&
            !m_SpsFixupOut.isEmpty() && m_SpsFixupIn.size() == entry->length &&
            memcmp(m_SpsFixupIn.constData(), entry->data, (size_t)entry->length) == 0 &&
            (int64_t)offset + entry->length + MAX_SPS_EXTRA_SIZE <=
                (int64_t)m_PktBufPoolSize - AV_INPUT_BUFFER_PADDING_SIZE &&
            (int64_t)offset + m_SpsFixupOut.size() <=
                (int64_t)m_PktBufPoolSize - AV_INPUT_BUFFER_PADDING_SIZE) {
        memcpy(&m_Pkt->buf->data[offset], m_SpsFixupOut.constData(), (size_t)m_SpsFixupOut.size());
        offset += (int)m_SpsFixupOut.size();
        return;
    }
    if (m_NeedsSpsFixup && entry->bufferType == BUFFER_TYPE_SPS &&
            entry->length >= 5 && entry->length <= 4096) {
        h264_stream_t* stream = h264_new();
        int nalStart = 0, nalEnd = 0;

        // Read the old NALU
        const int found = stream != nullptr
                              ? find_nal_unit((uint8_t*)entry->data, entry->length, &nalStart, &nalEnd)
                              : 0;
        const bool parsed = stream != nullptr && found > 0 && (nalStart == 3 || nalStart == 4) && nalEnd > nalStart && nalEnd <= entry->length &&
                            read_nal_unit(stream, (unsigned char *)&entry->data[nalStart], nalEnd - nalStart) >= 0;
        if (parsed) {

        // Fixup the SPS to what OS X needs to use hardware acceleration
        // This is also critical for decoding latency on the Pi 2.
        stream->sps->num_ref_frames = 1;
        stream->sps->vui.max_dec_frame_buffering = 1;

        // NVENC doesn't seem to add bitstream restrictions anymore (591.59),
        // so we need to add them ourselves if not present to ensure that
        // the max_dec_frame_buffering option actually takes effect.
        // We use the defaults for everything except max_dec_frame_buffering.
        if (!stream->sps->vui.bitstream_restriction_flag) {
            stream->sps->vui.bitstream_restriction_flag = 1;
            stream->sps->vui.motion_vectors_over_pic_boundaries_flag = 1;
            stream->sps->vui.max_bytes_per_pic_denom = 2;
            stream->sps->vui.max_bits_per_mb_denom = 1;
            stream->sps->vui.log2_max_mv_length_horizontal = 16;
            stream->sps->vui.log2_max_mv_length_vertical = 16;
            stream->sps->vui.num_reorder_frames = 0;
        }

        int initialOffset = offset;

        // Copy the modified NALU data. This clobbers byte 0 and starts NALU data at byte 1.
        // Since it prepended one extra byte, subtract one from the returned length.
        // §REVIEW-1119：修正後最多再長 MAX_SPS_EXTRA_SIZE。pool 沒留這段就不要寫，改走下面的原樣複製。
        const bool fixupFits = (int64_t)initialOffset + entry->length + MAX_SPS_EXTRA_SIZE <=
                               (int64_t)m_PktBufPoolSize - AV_INPUT_BUFFER_PADDING_SIZE;
        const int written = fixupFits
                                ? write_nal_unit(stream, &m_Pkt->buf->data[initialOffset + nalStart - 1],
                                                 MAX_SPS_EXTRA_SIZE + entry->length - nalStart)
                                : -1;
        if (written > 0) {
            const int64_t end = (int64_t)initialOffset + (written - 1) + nalStart;
            if (end <= (int64_t)m_PktBufPoolSize - AV_INPUT_BUFFER_PADDING_SIZE) {
                offset += written - 1;

                // Copy the NALU prefix over from the original SPS
                memcpy(&m_Pkt->buf->data[initialOffset], entry->data, nalStart);
                offset += nalStart;
                spsFixed = true;

                // §PERF-R3（2026-11-26）：記下這份輸入與修正後的完整輸出（[initialOffset, offset)），下一個相同的 SPS 直接貼
                m_SpsFixupIn = QByteArray(entry->data, entry->length);
                m_SpsFixupOut = QByteArray((const char*)&m_Pkt->buf->data[initialOffset], offset - initialOffset);
            }
        }
        }

        if (stream != nullptr) {
            h264_free(stream);
        }
    }
    if (!spsFixed) {
        // Write the buffer as-is
        memcpy(&m_Pkt->buf->data[offset],
               entry->data,
               entry->length);
        offset += entry->length;
    }
}

int FFmpegVideoDecoder::freezeWatchdogThunk(void* context)
{
    ((FFmpegVideoDecoder*)context)->freezeWatchdogProc();
    return 0;
}

void FFmpegVideoDecoder::freezeWatchdogProc()
{
    const uint64_t kFreezeUs = 1500000;
    const uint64_t kRepeatUs = 5000000;
    uint64_t lastReportUs = 0;
    uint64_t frozenSinceUs = 0;
#ifndef Q_OS_WIN32
    const uint64_t kBeatUs = 10000000;
    uint64_t lastBeatUs = LiGetMicroseconds();
    const uint64_t kStuckResetUs = 1500000;  // §DEC-STUCK-RESET
    const int kMaxStuckResets = 4;
    bool stuckResetAsked = false;  // 這個解碼器實例只要求重建一次（重建後是新的實例、新的看門狗）
#endif

    while (!SDL_AtomicGet(&m_FreezeWatchdogQuit)) {
        SDL_SemWaitTimeout(m_FreezeWatchdogWake, m_VrDecHang.enabled() ? 100 : 250);  // §VR-DEC-HANG 的門檻是 800 ms，看密一點
        if (SDL_AtomicGet(&m_FreezeWatchdogQuit)) {
            break;
        }
        const uint64_t now = LiGetMicroseconds();
        const uint64_t lastOut = s_LastFrameOutUs.load(std::memory_order_relaxed);
#ifndef Q_OS_WIN32
        const int live = s_LiveDecodedFrames.load(std::memory_order_relaxed);
#else
        const int live = -1;  // §FREEZE-WIN：Windows 不掛標記
#endif

#ifndef Q_OS_WIN32
        // §DEC-STUCK-RESET（2026-11-11）：解碼執行緒卡在「送封包」超過 1.5 秒就重建解碼器。
        // 頭盔的硬體解碼器（v4l2m2m／iris）偶爾在開場第二個封包卡住：FFmpeg 送完輸入後對驅動做不限時的 poll，驅動
        // 一直不回應，整場沒有畫面（11-09、11-11 各遇到一次；看門狗每 5 秒報一次「no first frame yet」但沒有動作）。
        // 送封包正常是幾毫秒，1.5 秒不回來就是卡死了。走既有的 SDL_RENDER_DEVICE_RESET：reset() 等不到執行緒結束會
        // 放掉它（§DEC-JOIN-TIMEOUT），再建一個新的解碼器並要 IDR。只看「送封包」這個相位——等輸出的相位在串流
        // 停住時本來就會久留。連續 4 次還是卡住就不再試（每次會留下一個放掉的執行緒與裝置代碼）。
        // §REVIEW-1215 R069：不修——沿用測試解碼器的路徑（不需要另建測試實例的 hwaccel，例如 VAAPI）m_CurrentTestMode 停在
        // TestFrame，這個條件不會成立，卡住時只印 log 不重建。改成 != TestFrameOnly 會讓這些解碼器第一次有自動重建，
        // 是看門狗行為的改變，要在 Linux VAAPI 與頭盔上確認不會在正常的慢封包上誤觸發；頭盔的 v4l2m2m 走的是 NoTesting，不受影響。
        if (!stuckResetAsked && m_CurrentTestMode == TestMode::NoTesting) {
            const int dp = s_DecPhase.load(std::memory_order_relaxed);
            const uint64_t since = s_DecPhaseSinceUs.load(std::memory_order_relaxed);
            if (dp == DP_SUBMIT && since != 0 && now > since && now - since >= kStuckResetUs) {
                stuckResetAsked = true;
                const int n = noteStuckReset(now);
                if (n <= kMaxStuckResets) {
                    m_DecoderKnownStuck.store(true);
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-FREEZE] decoder stuck submitting a packet for %llu ms (in=%d out=%d) - "
                                "recreating the decoder (attempt %d of %d)",
                                (unsigned long long)((now - since) / 1000), m_FramesIn, m_FramesOut, n, kMaxStuckResets);
                    SDL_Event event;
                    event.type = SDL_RENDER_DEVICE_RESET;
                    SDL_PushEvent(&event);
                }
                else {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                 "[VIPLE-FREEZE] decoder stuck submitting a packet again after %d recreations - giving up",
                                 kMaxStuckResets);
                }
            }
        }

        // §VR-DEC-HANG（2026-12-23）：頭盔的解碼器超過 800 ms 沒有進展（卡在一次呼叫裡，或吃得下、吐不出）就重建並要關鍵幀。
        // 判斷見 vrdechang.h。繪製端自己卡在 renderFrame 時不算解碼器的錯（它扣著的影像不還，解碼器也吐不出來），重建救不了
        if (!stuckResetAsked && m_CurrentTestMode == TestMode::NoTesting && m_VrDecHang.enabled()) {
            const int dp = s_DecPhase.load(std::memory_order_relaxed);
            const uint64_t since = s_DecPhaseSinceUs.load(std::memory_order_relaxed);
            // 收幀的迴圈每一圈都重設相位時刻，所以在 receiveFrame 停很久也是真的沒有回來
            const uint64_t inCallUs = (dp == DP_SUBMIT || dp == DP_RECEIVE) && since != 0 && now > since ? now - since : 0;
            const VrDecHang::Poll hang = m_VrDecHang.poll(now, inCallUs, s_LastStuckUs.load(std::memory_order_relaxed));
            const uint64_t renderSince = FreezeDiag::renderPhaseSinceUs();
            const bool rendererBusy = FreezeDiag::renderPhase() == FreezeDiag::RP_RENDER && now > renderSince &&
                                      now - renderSince >= VrDecHang::kHangUs / 2;
            if (hang.verdict == VrDecHang::Verdict::Rebuild && !rendererBusy) {
                stuckResetAsked = true;
                const int n = noteStuckReset(now);
                const bool retry = n <= kMaxStuckResets;
                const uint32_t total = retry ? VrDecHangStats::noteRebuild(now, hang.stallUs) : VrDecHangStats::rebuilds();
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-DECHANG] decoder hung: %s for %llu ms, inFlight=%d sent=%u queued=%d liveFrames=%d - %s "
                            "(attempt %d of %d, #%u this session)",
                            hang.inCall ? (dp == DP_SUBMIT ? "stuck submitting a packet" : "stuck receiving a frame")
                                        : "takes packets but outputs nothing",
                            (unsigned long long)(hang.stallUs / 1000),
                            m_FramesIn - m_FramesOut + (hang.inCall && dp == DP_SUBMIT ? 1 : 0), hang.sent,
                            LiGetPendingVideoFrames(), live,
                            retry ? "recreating the decoder and asking for a keyframe" : "giving up",
                            n, kMaxStuckResets, total);
                if (retry) {
                    m_DecoderKnownStuck.store(true);
                    xrstatus::live().noteDecoderStall();  // §VR-HUD
                    SDL_Event event;
                    event.type = SDL_RENDER_DEVICE_RESET;  // Session 重建解碼器之後會 LiRequestIdrFrame()
                    SDL_PushEvent(&event);
                }
            }
        }
#endif

        // 這個實例還沒出過任何一幀：只看相位——卡在送封包／收幀超過門檻也要報
        // （例如重建後的 decoder 在第一張 IDR 就卡住）
        if (lastOut == 0) {
            const int dp = s_DecPhase.load(std::memory_order_relaxed);
            const uint64_t since = s_DecPhaseSinceUs.load(std::memory_order_relaxed);
            if ((dp == DP_SUBMIT || dp == DP_RECEIVE) && since != 0 && now > since && now - since >= kFreezeUs &&
                    (lastReportUs == 0 || now - lastReportUs >= kRepeatUs)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FREEZE] no first frame yet: dec=%s %llu ms in=%d out=%d liveFrames=%d | "
                            "render=%s renderQueue=%d",
                            decPhaseName(dp), (unsigned long long)((now - since) / 1000),
                            m_FramesIn, m_FramesOut, live,
                            FreezeDiag::renderPhaseName(FreezeDiag::renderPhase()),
                            FreezeDiag::renderQueueDepth());
                lastReportUs = now;
            }
        }
        else if (now > lastOut && now - lastOut >= kFreezeUs) {
            const int dp = s_DecPhase.load(std::memory_order_relaxed);
#ifdef Q_OS_WIN32
            // 只是主機沒有送新的畫面（別家主機在靜止畫面時會這樣）：30 秒重印一次就夠
            const uint64_t repeatUs = dp == DP_WAIT_INPUT ? 6 * kRepeatUs : kRepeatUs;
#else
            const uint64_t repeatUs = kRepeatUs;
#endif
            if (frozenSinceUs == 0 || now - lastReportUs >= repeatUs) {
                const int rp = FreezeDiag::renderPhase();
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FREEZE] no decoded frame for %llu ms: dec=%s %llu ms in=%d out=%d "
                            "liveFrames=%d | render=%s %llu ms renderQueue=%d",
                            (unsigned long long)((now - lastOut) / 1000),
                            decPhaseName(dp),
                            (unsigned long long)((now - s_DecPhaseSinceUs.load(std::memory_order_relaxed)) / 1000),
                            m_FramesIn, m_FramesOut, live,
                            FreezeDiag::renderPhaseName(rp),
                            (unsigned long long)((now - FreezeDiag::renderPhaseSinceUs()) / 1000),
                            FreezeDiag::renderQueueDepth());
                lastReportUs = now;
            }
            if (frozenSinceUs == 0) {
                frozenSinceUs = lastOut;
            }
        }
        else if (frozenSinceUs != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FREEZE] recovered after %llu ms (liveFrames=%d)",
                        (unsigned long long)((now - frozenSinceUs) / 1000), live);
            frozenSinceUs = 0;
        }

#ifndef Q_OS_WIN32
        if (now - lastBeatUs >= kBeatUs) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FREEZE] beat liveFrames=%d max=%d in=%d out=%d",
                        live, s_LiveDecodedMax.exchange(live, std::memory_order_relaxed),
                        m_FramesIn, m_FramesOut);
            lastBeatUs = now;
        }
#endif
    }
}

// §PYROWAVE-SKIP-STALE（2026-10-29）：PyroWave 每幀都是 intra，跳過任何一幀都不影響後面的幀。解碼（拷貝版每眼 2160
// 時約 10 ms）跟不上 144 Hz 時，common-c 的 decode unit 佇列（上限 240）會一路堆、延遲累積到 1 秒以上（10-29 配戴實測）。
// 後面已經有更新的幀在等就不解這一幀：VR（XR 的 mailbox 只顯示最新的一張，這張解了也會被蓋掉）有 1 張就跳，
// 平面要 2 張以上（兩幀一起到是常態的網路抖動，交給 Pacer）。回 true＝已經丟掉並 complete，呼叫端不要再送。
bool FFmpegVideoDecoder::pyroWaveSkipStale(VIDEO_FRAME_HANDLE handle, PDECODE_UNIT du)
{
    const int pending = LiGetPendingVideoFrames();
    const int frameNumber = du->frameNumber;  // complete 之後 du 可能已釋放
    const int threshold = m_VrDropOnMetaMiss ? 1 : 2;
    const bool skip = pending >= threshold;
    if (skip) {
        m_ActiveWndVideoStats.receivedFrames++;
        m_ActiveWndVideoStats.totalFrames++;
        m_ActiveWndVideoStats.pacerDroppedFrames++;
        // §REVIEW-1103：跳過的幀也要推進 m_LastFrameNumber（照 submitDecodeUnit 的算法先補算中間的網路丟幀），
        // 否則下一幀會把這一幀再算成 networkDroppedFrames、totalFrames 重複計入，誤觸網路警告。
        // §REVIEW-1119：frameNumber 是網路上的 uint32，存成有號 int。last+1 在 INT_MAX 是未定義行為，
        // 倒退的負差值加進 uint32 統計會繞成超大丟幀。只計算往前且小於半圈的差距。
        if (!m_LastFrameNumber) {
            m_ActiveWndVideoStats.measurementStartUs = LiGetMicroseconds();
        }
        else {
            const uint32_t delta = (uint32_t)frameNumber - (uint32_t)m_LastFrameNumber;
            if (delta > 1u && delta < 0x80000000u) {
                const uint32_t dropped = delta - 1u;
                m_ActiveWndVideoStats.networkDroppedFrames += dropped;
                m_ActiveWndVideoStats.totalFrames += dropped;
            }
        }
        m_LastFrameNumber = frameNumber;
        m_PwStaleSkipped++;
        m_PwStaleMaxDepth = (std::max)(m_PwStaleMaxDepth, pending);
        LiCompleteVideoFrame(handle, DR_OK);
    }
    const uint64_t nowUs = LiGetMicroseconds();
    if (m_PwStaleWindowUs == 0) {
        m_PwStaleWindowUs = nowUs;
    }
    else if (nowUs - m_PwStaleWindowUs >= 10000000ull) {
        if (m_PwStaleSkipped > 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PYROWAVE] 10s skipped %u stale frame(s) (decode behind; queue depth max %d, threshold %d, last frame %d)",
                        m_PwStaleSkipped, m_PwStaleMaxDepth, threshold, frameNumber);
        }
        m_PwStaleSkipped = 0;
        m_PwStaleMaxDepth = 0;
        m_PwStaleWindowUs = nowUs;
    }
    return skip;
}

int FFmpegVideoDecoder::decoderThreadProcThunk(void *context)
{
    t_DecAbandoned = ((FFmpegVideoDecoder*)context)->m_AbandonFlag;  // §DEC-ABANDON
    ((FFmpegVideoDecoder*)context)->decoderThreadProc();
    parkIfAbandoned();
    ((FFmpegVideoDecoder*)context)->m_DecoderThreadExited.store(true);  // §DEC-JOIN-TIMEOUT
    return 0;
}

void FFmpegVideoDecoder::decoderThreadProc()
{
    // §VR-DECPOLL（量測，2026-10-11）：輸入交給解碼器之後多久才取到輸出。下面的迴圈在「沒有輸出、也沒有新輸入」時
    // 睡 1 ms 再問，所以取到輸出的時刻是 1 ms 一格的；先有這個數字，之後要動輪詢的間隔才有基準。
    // 只在 VR 走真 XR（m_VrDropOnMetaMiss）時統計，這條執行緒自己每 10 秒印一行；只量，流程不變。
    struct {
        uint64_t lastSubmitUs = 0;         // 最近一次 submitDecodeUnit() 返回的時刻（0＝還沒有）
        uint64_t windowStartUs = 0;        // 這個 10 秒視窗的起點（0＝還沒開始）
        std::vector<uint32_t> recvWaitUs;  // 這個視窗每一幀：取到輸出時，距最近一次送輸入多久
        uint32_t polls = 0;                // 這個視窗：沒有輸出也沒有新輸入、去睡了幾次
        // §VR-DECPOLL2（2026-10-29）：dec（重組完 → 取到輸出）3.5 ms 裡 recvWait 只有 1.07 ms，剩下的 2.4 ms 拆成
        // 「在解碼佇列等了多久」與「submitDecodeUnit 本身花多久」（v4l2m2m 的 send_packet 可能在裡面就等解碼）
        std::vector<uint32_t> queueWaitUs;
        std::vector<uint32_t> submitUs;
        // §PERF-1113（先睡一段再輪詢）：送進一張之後，解碼器要固定一段時間才有輸出；那段時間每 100 µs 問一次都是白問。
        // preSleepUs＝第一次睡多久（0＝不用，直接 100 µs 輪詢），由上一個 10 秒視窗的 recvWait p05 減保護量得出
        uint32_t preSleepUs = 0;
        bool freshSubmit = false;      // 剛送進一張、而且解碼器裡只有這一張：下一次等待可以用 preSleepUs
        bool preSlept = false;         // 上一次等待是 preSleepUs，之後還沒有再輪詢過
        uint32_t preSleepBackoffs = 0; // 這個視窗：睡完第一次問就有輸出（可能睡過頭）而縮短了幾次
        // §REVIEW-1127 qt_stream #4：最近一次取到輸出的時刻（0＝還沒有）。和 lastSubmitUs 一起判斷解碼器是不是停住了
        uint64_t lastOutputUs = 0;
    } vrPoll;
    // §VR-DECPOLL2：VR（真 XR）時「沒有輸出也沒有新輸入」改成每 100 µs 問一次（原本 SDL_Delay(1)：頭盔 HEVC 幾乎每幀都
    // 睡一次、recvWait p50 1065 µs＝等滿 1 ms 才拿到早就解好的幀）。
    // §PERF-1113：條件從「真 XR」放寬成「真 XR 或 v4l2m2m 解碼器」——v4l2m2m 的取幀是非同步的，頭盔的平面串流與
    // 其他 v4l2m2m 裝置原本還是等滿 1 ms 一格。D3D11VA／VAAPI 的取幀是同步的，走不到輪詢，維持 1 ms 不受影響。
    // 統計（[VIPLE-VR-DECPOLL]）跟著同一個條件一起印
    const bool v4l2m2mDecoder = m_VideoDecoderCtx != nullptr && m_VideoDecoderCtx->codec != nullptr &&
                                strstr(m_VideoDecoderCtx->codec->name, "_v4l2m2m") != nullptr;
    const bool pollStats = m_VrDropOnMetaMiss || v4l2m2mDecoder;
    // §DEC-NOMEM：沿用 isHardwareAccelerated()（hwaccel、AV_CODEC_CAP_HARDWARE；v4l2m2m 在這裡）。
    // 軟體解碼的 ENOMEM 不記。只在執行緒開頭讀一次，失敗路徑不再碰 renderer。
    if ((m_PyroWaveBridge || (m_VideoDecoderCtx != nullptr && m_VideoDecoderCtx->codec != nullptr)) &&
            isHardwareAccelerated()) {
        m_NomemHw.store(true, std::memory_order_relaxed);
    }
    const uint32_t vrPollUs = pollStats ? 100u : 0u;
    // §REVIEW-1119：這三個向量只在成功配對出幀後才清空。一直配對失敗就無上限成長。
    // 4096 蓋過 10 秒、360 fps 的正常視窗，平常不會碰到；超過就不再推，避免在送幀路徑上重新配置。
    const size_t kVrPollCap = 4096;
    const int vrInjectStuckAt = m_VrDropOnMetaMiss && StreamingPreferences::get(nullptr) != nullptr
                                    ? StreamingPreferences::get(nullptr)->vrInjectDecStuckAt : 0;
    // §VR-DEC-STALL（2026-12-07）：VR 的 AV1 在 v4l2m2m（頭盔 iris）偶爾卡約 200 ms，後面的幀堆在 common-c 佇列，
    // 恢復後被一口氣解完＝「頓一下再快轉」。卡住超過門檻、後面又有堆積時，回報 LOSS 並丟掉堆積直接等關鍵幀
    // （判斷見 vrdecstall.h）。HEVC 與其他解碼器不做
    VrDecStall decStall;
    bool decStallFlushPending = false;  // 下一張不送進解碼器，回 DR_NEED_IDR（common-c 清佇列、等 IDR）
    const uint32_t stallFps = m_StreamFps > 0 ? (uint32_t)m_StreamFps : 0u;
    const bool leftIsAv1V4l2 = m_VrTracker != nullptr && m_VideoDecoderCtx != nullptr &&
                               m_VideoDecoderCtx->codec != nullptr &&
                               strcmp(m_VideoDecoderCtx->codec->name, "av1_v4l2m2m") == 0;
    const bool rightIsAv1V4l2 = m_VrTracker != nullptr && m_RightCtx != nullptr &&
                                m_RightCtx->codec != nullptr &&
                                strcmp(m_RightCtx->codec->name, "av1_v4l2m2m") == 0;
    decStall.configure(!m_VrDual && leftIsAv1V4l2, stallFps);
    m_VrDualDecStall.configure(m_VrDual && (leftIsAv1V4l2 || rightIsAv1V4l2), stallFps);
    m_DualStallTriggered = false;
    if (m_VrTracker != nullptr) {
        VrDecStallStats::setMonitored(m_VrDual ? m_VrDualDecStall.enabled() : decStall.enabled());
    }
    // §VR-DEC-HANG：頭盔的硬體解碼器（HEVC 也算，才能跟 AV1 比短卡的發生率）。雙眼時以配好的一對計
    m_VrDecHang.configure(m_VrTracker != nullptr && v4l2m2mDecoder);
    VrDecHang::Recovered hangRecovered;  // 等這一張交出去之後（下一圈開頭）才印
    int hangFrame = 0;
    int hangQueued = 0;
    // §VR-DUAL-AV1：雙眼任一解碼器觸發卡住偵測時，統一在解碼執行緒收尾並丟掉堆積等待 IDR
    auto handleDualStallIfTriggered = [&](uint32_t lossReportsBefore) {
        if (!m_DualStallTriggered) {
            return;
        }
        m_DualStallTriggered = false;
        const bool alreadyReported = m_VrVerify.stats().lossReports != lossReportsBefore || m_VrNeedIdr;
        const uint32_t stallsThisSession = VrDecStallStats::note(m_DualStallAtUs, m_DualStallDecision.stallUs);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LOSS] decoder stall (eye %s): no output for %llu ms (threshold %llu ms) until frame %d, "
                    "%d frames queued behind it — %s, dropping them and waiting for a keyframe (#%u)",
                    m_DualStallDecision.eye == 1 ? "R" : "L",
                    (unsigned long long)(m_DualStallDecision.stallUs / 1000),
                    (unsigned long long)(m_DualStallDecision.thresholdUs / 1000),
                    m_DualStallFrame, m_DualStallPending,
                    alreadyReported ? "LOSS already reported" : "reporting LOSS",
                    stallsThisSession);
        if (!alreadyReported) {
            LiReportVrLoss((uint32_t)m_DualStallFrame + 1, (uint32_t)(m_DualStallFrame + m_DualStallPending),
                           VIPLE_VR_LOSS_DECODE_ERROR);
        }
        xrstatus::live().noteDecoderStall();  // §VR-HUD
        decStallFlushPending = true;
    };

    // §PERF-1113：解碼執行緒原本是一般優先權，一張影像從解出到交給 renderer 要經過它；被別的執行緒擋住一個排程片段
    // 就是一張晚到的影像。硬體解碼時這條執行緒只做「送封包、取幀、交出去」的短工作，比照 PacerRender 要求 HIGH。
    // 軟體解碼不提（slice threading 時這條執行緒自己就在解碼，是長時間吃 CPU 的工作）；PyroWave 也不提。
    // Flatpak 沙盒裡可能拿不到（沒有 rtkit、RLIMIT_NICE 不夠）：失敗就照原本的優先權跑，整個行程只印一次結果
    {
        bool prioWanted = false, prioOk = false;
        if (!m_PyroWaveBridge && (v4l2m2mDecoder || isHardwareAccelerated())) {
            prioWanted = true;
            prioOk = SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) == 0;
        }
        int slackState = -1;  // -1＝沒有設（不是 Linux 或不走細輪詢）、0＝失敗、1＝成功
#ifdef __linux__
        if (vrPollUs != 0) {
            // Linux 預設的 timer slack 是 50 µs，sleep_for(100 µs) 實際約 150 µs；這條執行緒改成 1 µs
            slackState = prctl(PR_SET_TIMERSLACK, 1000UL, 0UL, 0UL, 0UL) == 0 ? 1 : 0;
        }
#endif
        static std::atomic<bool> s_PrioLogged {false};
        if (!s_PrioLogged.exchange(true)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-DEC-PRIO] decoder thread: high priority %s, timer slack %s, pollUs=%u (logged once per process)",
                        !prioWanted ? "not requested" : prioOk ? "ok" : "refused (keeping default priority)",
                        slackState < 0 ? "unchanged" : slackState == 1 ? "1us" : "refused",
                        vrPollUs);
        }
    }

    // 送一個 decode unit 進解碼器，順便記佇列等待與送出本身的時間（VR 或 v4l2m2m 才記）
    auto vrTimedSubmit = [&](PDECODE_UNIT du) -> int {
        if (decStallFlushPending) {
            // §VR-DEC-STALL：卡住期間堆的幀不送進解碼器。回 DR_NEED_IDR 之後 common-c 清掉佇列裡其餘的幀、停送到 IDR
            // （LOSS 已經報過，host 的關鍵幀幾毫秒內就到）。剛好是關鍵幀就照常送，不必再等
            decStallFlushPending = false;
            if (du->frameType != FRAME_TYPE_IDR) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-LOSS] decoder stall: dropping the backlog from frame %d (%d queued) and waiting for a keyframe",
                            du->frameNumber, LiGetPendingVideoFrames() + 1);
                // 輸出核對同時要了 IDR（m_VrNeedIdr）的話，這一次 DR_NEED_IDR 已經做到了；不清掉的話它會留到
                // 關鍵幀送進去時才觸發，把關鍵幀之後的幀又清掉一次
                m_VrNeedIdr = false;
                return DR_NEED_IDR;
            }
        }
        if (!pollStats) {
            return submitDecodeUnit(du);
        }
        const int framesInBefore = m_FramesIn;
        const uint64_t t0 = LiGetMicroseconds();
        const uint64_t enq = du->enqueueTimeUs;
        // dev（--vr-inject-dec-stuck N）：第 N 個封包不送、這條執行緒永遠不回來，連結束要求也不理——跟真的卡在驅動裡
        // 一樣，用來驗 §DEC-STUCK-RESET 的重建與 §DEC-JOIN-TIMEOUT 的放生
        if (vrInjectStuckAt > 0 && m_FramesIn + 1 >= vrInjectStuckAt && !s_InjectStuckDone.exchange(true)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FREEZE] (dev) injected: decoder thread hangs on packet %d", m_FramesIn + 1);
            for (;;) {
                SDL_Delay(1000);
            }
        }
        const int st = submitDecodeUnit(du);
        const uint64_t t1 = LiGetMicroseconds();
        vrPoll.lastSubmitUs = t1;
        if (m_FramesIn > framesInBefore) {
            decStall.onSubmit(t0, framesInBefore == m_FramesOut);  // §VR-DEC-STALL：卡在送出這一步也要算
            m_VrDecHang.onSubmit(t0, t1);
        }
        // §PERF-1113：只有「這一張真的送進去了、而且解碼器裡只有它」才可以先睡一段；還有更早的一張在裡面時，
        // 先睡會把那一張的輸出一起拖晚
        vrPoll.freshSubmit = m_FramesIn == framesInBefore + 1 && m_FramesIn - m_FramesOut == 1;
        vrPoll.preSlept = false;
        if (m_VrDropOnMetaMiss) {
            // §VR-RATE-CAUSE：送進去的這張排在佇列尾，最舊的那張可能是它（佇列原本是空的）
            VrDecodeTiming::publishOldestPending(m_FrameInfoQueue.isEmpty() ? 0 : m_FrameInfoQueue.head().enqueueTimeUs);
        }
        if (vrPoll.queueWaitUs.size() < kVrPollCap) {
            vrPoll.queueWaitUs.push_back((uint32_t)(std::min<uint64_t>)(t0 > enq ? t0 - enq : 0, 0xffffffffu));
        }
        if (vrPoll.submitUs.size() < kVrPollCap) {
            vrPoll.submitUs.push_back((uint32_t)(std::min<uint64_t>)(t1 - t0, 0xffffffffu));
        }
        return st;
    };
    // nowUs＝剛取到的那一幀的時刻；那一幀已經交出去之後才呼叫，排序與印 log 不佔它的時間
    auto vrPollMaybeLog = [&vrPoll, vrPollUs](uint64_t nowUs) {
        if (vrPoll.windowStartUs == 0) {
            vrPoll.windowStartUs = nowUs;
            return;
        }
        if (nowUs - vrPoll.windowStartUs < 10000000ull) {
            return;
        }
        std::vector<uint32_t>& v = vrPoll.recvWaitUs;
        auto pctOf = [](std::vector<uint32_t>& w, double p) -> uint32_t {
            if (w.empty()) {
                return 0;
            }
            const size_t idx = (std::min)(w.size() - 1, (size_t)(p * (double)(w.size() - 1) + 0.5));
            std::nth_element(w.begin(), w.begin() + (std::ptrdiff_t)idx, w.end());
            return w[idx];
        };
        auto pct = [&](double p) -> uint32_t { return pctOf(v, p); };
        const uint32_t maxUs = v.empty() ? 0u : *std::max_element(v.begin(), v.end());
        const uint32_t usedPreSleepUs = vrPoll.preSleepUs;  // 這個視窗用的值（中途可能被縮短，印視窗結束時的）
        const uint32_t p05Us = pct(0.05);
#ifdef __linux__
        // §PERF-1113：下一個視窗第一次睡多久＝這個視窗 recvWait 的 p05 減 250 µs（排程喚醒的誤差＋解碼時間的抖動），
        // 上限 2 ms；樣本不到 200 筆就不用。同時有兩張在解碼器裡的幀 recvWait 很短，會把 p05 拉低，等於自動停用。
        // 只在 Linux 啟用：別的平台 sleep_for 的粒度是毫秒級，睡不準
        vrPoll.preSleepUs = (v.size() >= 200 && p05Us > 250u) ? (std::min)(p05Us - 250u, 2000u) : 0u;
#endif
        // pollUs＝輪詢的間隔（0＝SDL_Delay(1)）、mixed＝這個視窗裡間隔有沒有變過。§VR-DECPOLL2 的兩欄加在行尾；
        // §PERF-1113 再加 recvWait p05、這個視窗的 preSleep 與縮短次數、下一個視窗的 preSleep
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-DECPOLL] 10s frames=%u recvWait p50/p95/max=%u/%u/%u us polls=%u pollUs=%u mixed=0"
                    " queueWait p50/p95=%u/%u us submit p50/p95=%u/%u us"
                    " recvWait p05=%u us preSleep=%u us backoffs=%u nextPreSleep=%u us",
                    (unsigned)v.size(), pct(0.50), pct(0.95), maxUs, vrPoll.polls, vrPollUs,
                    pctOf(vrPoll.queueWaitUs, 0.50), pctOf(vrPoll.queueWaitUs, 0.95),
                    pctOf(vrPoll.submitUs, 0.50), pctOf(vrPoll.submitUs, 0.95),
                    p05Us, usedPreSleepUs, vrPoll.preSleepBackoffs, vrPoll.preSleepUs);
        vrPoll.windowStartUs = nowUs;
        v.clear();
        vrPoll.queueWaitUs.clear();
        vrPoll.submitUs.clear();
        vrPoll.polls = 0;
        vrPoll.preSleepBackoffs = 0;
    };
    if (pollStats) {
        // 一個 10 秒視窗（120 fps 是 1200 筆）先配好：每一筆是在把那一幀交出去之前推的，不讓它在那裡重新配置
        vrPoll.recvWaitUs.reserve(2048);
        vrPoll.queueWaitUs.reserve(2048);  // §VR-DECPOLL2
        vrPoll.submitUs.reserve(2048);
    }

    while (!SDL_AtomicGet(&m_DecoderThreadShouldQuit)) {
        if (hangRecovered.report) {
            const uint32_t n = VrDecHangStats::noteSelfRecovered(hangRecovered.stallUs);
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-DECHANG] decoder came back by itself after %llu ms (longest packet submit %llu ms, sent=%u, "
                        "queued=%d) at frame %d codec=%s (#%u this session)",
                        (unsigned long long)(hangRecovered.stallUs / 1000), (unsigned long long)(hangRecovered.longestCallUs / 1000),
                        hangRecovered.sent, hangQueued, hangFrame, m_VideoDecoderCtx->codec->name, n);
            hangRecovered = VrDecHang::Recovered();
        }
        if (m_FramesIn == m_FramesOut) {
            VIDEO_FRAME_HANDLE handle;
            PDECODE_UNIT du;

            // Waiting for input. All output frames have been received.
            // Block until we receive a new frame from the host.
            setDecPhase(DP_WAIT_INPUT);
            if (!LiWaitForNextVideoFrame(&handle, &du)) {
                // This might be a signal from the main thread to exit
                continue;
            }
            if (m_PyroWaveBridge && pyroWaveSkipStale(handle, du)) {
                continue;
            }

            setDecPhase(DP_SUBMIT);
            const uint32_t lossReportsBeforeSubmit = m_VrVerify.stats().lossReports;
            const int submitStatus = vrTimedSubmit(du);  // §VR-DECPOLL／DECPOLL2：VR 時記時刻
            LiCompleteVideoFrame(handle, submitStatus);
            if (m_VrDual) {
                handleDualStallIfTriggered(lossReportsBeforeSubmit);
            }
        }

        if (m_FramesIn != m_FramesOut) {
            SDL_assert(m_FramesIn > m_FramesOut);

            // We have output frames to receive. Let's poll until we get one,
            // and submit new input data if/when we get it.
            AVFrame* frame = av_frame_alloc();
            if (!frame) {
                // Failed to allocate a frame but we did submit,
                // so we can return DR_OK
                // §REVIEW-1119：這條執行緒是高優先權。配置失敗就立刻 continue 會緊迴圈，
                // 而且每一圈都印 log。歇 5 ms，同一秒只記一次。
                static uint32_t s_LastAllocFailLogMs = 0;
                const uint32_t nowMs = SDL_GetTicks();
                if (nowMs - s_LastAllocFailLogMs >= 1000) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Failed to allocate frame");
                    s_LastAllocFailLogMs = nowMs;
                }
                SDL_Delay(5);
                continue;
            }

            int err;
            do {
                setDecPhase(DP_RECEIVE);
                if (m_PyroWaveBridge) {
                    if (!m_PyroWaveFrameQueue.isEmpty()) {
                        AVFrame* pwFrame = m_PyroWaveFrameQueue.dequeue();
                        av_frame_move_ref(frame, pwFrame);
                        av_frame_free(&pwFrame);
                        err = 0;
                    }
                    else {
                        err = AVERROR(EAGAIN);
                    }
                }
                else if (m_VrDual) {
                    err = vrDualReceive(frame);
                }
                else {
                    decEnterBlocking();  // §REVIEW-1119
                    err = avcodec_receive_frame(m_VideoDecoderCtx, frame);
                    decLeaveBlocking();
                    parkIfAbandoned();  // §DEC-ABANDON
                }
                if (err == 0) {
                    SDL_assert(m_FrameInfoQueue.size() == m_FramesIn - m_FramesOut);
                    m_FramesOut++;
                    noteDecodedFrame();  // §DEC-NOMEM：解碼器交出過一張，連續「開不起來」歸零
                    if (m_VrDecHang.enabled()) {
                        // §VR-DEC-HANG：放在配對之前——查不到 meta 或暫停顯示而丟掉的那一張，也是解碼器真的交出來了
                        const uint64_t outUs = LiGetMicroseconds();
                        hangRecovered = m_VrDecHang.onOutput(outUs);
                        if (hangRecovered.report) {
                            hangFrame = frame->pts != AV_NOPTS_VALUE ? (int)frame->pts : -1;
                            hangQueued = LiGetPendingVideoFrames();
                        }
                        // 只看新實例的第一張：舊的在要求重建之後才吐出來的那一張不算
                        if (const uint64_t askedUs = m_FramesOut == 1 ? VrDecHangStats::takeRebuildAsked() : 0) {
                            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-VR-DECHANG] first frame after the rebuild request: %llu ms later",
                                        (unsigned long long)((outUs - askedUs) / 1000));
                        }
                    }

                    // §REVIEW-1119：平面串流也對齊一次。avcodec_receive_frame 回錯誤的那一張不會再出來，它的 FIFO
                    // 項目卻留著，之後每一張都配到前一張的資訊（幀號、延遲統計），佇列也只增不減。
                    // pts 就是送進去時的幀號：FIFO 後面找得到這一張才把前面的丟掉（找不到＝這個解碼器沒有原樣帶回 pts，不動）。
                    // 正常情況只多一次比較。
                    if (!m_VrTracker && frame->pts != AV_NOPTS_VALUE && m_FrameInfoQueue.size() > 1 &&
                            (int64_t)m_FrameInfoQueue.head().frameNumber != frame->pts) {
                        int at = -1;
                        for (int qi = 1; qi < m_FrameInfoQueue.size(); qi++) {
                            if ((int64_t)m_FrameInfoQueue.at(qi).frameNumber == frame->pts) {
                                at = qi;
                                break;
                            }
                        }
                        for (; at > 0; at--) {
                            m_FrameInfoQueue.dequeue();
                            m_FramesOut++;
                        }
                    }

                    // §VR-DEC-STALL：輸出核對在這一步報過 LOSS（或要了 IDR）就不再報一次
                    const uint32_t lossReportsBefore = m_VrVerify.stats().lossReports;
                    // §VR：pts 配對＋FIFO 對齊（見 vrPairDecodedFrame）
                    if (m_VrTracker && !vrPairDecodedFrame(frame)) {
                        if (m_VrPairMetaMiss || m_VrPairHeld) {
                            m_VrPairHeld = false;  // §VR-LOSS-HOLD-SHOW：暫停顯示的這一幀也真的出來了，處理同查不到 meta
                            // §REVIEW-1119：查不到 meta 而丟掉的這一幀是真的從解碼器出來了，跟下面「注入吞幀」不同：
                            // 它的 FIFO 項目要拿掉、m_FramesOut 也不退回。原本借用注入吞幀的路徑，帳會差一筆直到下一幀
                            // 才被補上；串流在這時停住的話，這條執行緒就一直以 100 µs 輪詢、回不到阻塞等待。
                            m_VrPairMetaMiss = false;
                            if (!m_FrameInfoQueue.isEmpty()) {
                                m_FrameInfoQueue.dequeue();
                            }
                            VrDecodeTiming::publishOldestPending(
                                m_FrameInfoQueue.isEmpty() ? 0 : m_FrameInfoQueue.head().enqueueTimeUs);
                            av_frame_free(&frame);
                            err = 0;
                            break;
                        }
                        // 注入的「decoder 吞幀」：這一幀當作沒出來，FIFO 項目留著，
                        // 下一幀配對時會被跳過（正是要驗證的情境）
                        m_FramesOut--;
                        av_frame_unref(frame);
                        err = AVERROR(EAGAIN);
                        continue;
                    }

                    // Attach HDR metadata to the frame if it's not already present. We will defer to
                    // any metadata contained in the bitstream itself since that is guaranteed to be
                    // correctly synchronized to each frame, unlike our async HDR metadata message.
                    SS_HDR_METADATA hdrMetadata;
                    if (LiGetHdrMetadata(&hdrMetadata)) {
                        if (av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) == nullptr) {
                            auto mdm = av_mastering_display_metadata_create_side_data(frame);
                            // §REVIEW-1118：配置失敗回空指標，解碼執行緒不能解參考；這一幀略過附加
                            if (mdm) {
                                mdm->display_primaries[0][0] = av_make_q(hdrMetadata.displayPrimaries[0].x, 50000);
                                mdm->display_primaries[0][1] = av_make_q(hdrMetadata.displayPrimaries[0].y, 50000);
                                mdm->display_primaries[1][0] = av_make_q(hdrMetadata.displayPrimaries[1].x, 50000);
                                mdm->display_primaries[1][1] = av_make_q(hdrMetadata.displayPrimaries[1].y, 50000);
                                mdm->display_primaries[2][0] = av_make_q(hdrMetadata.displayPrimaries[2].x, 50000);
                                mdm->display_primaries[2][1] = av_make_q(hdrMetadata.displayPrimaries[2].y, 50000);

                                mdm->white_point[0] = av_make_q(hdrMetadata.whitePoint.x, 50000);
                                mdm->white_point[1] = av_make_q(hdrMetadata.whitePoint.y, 50000);

                                mdm->min_luminance = av_make_q(hdrMetadata.minDisplayLuminance, 10000);
                                mdm->max_luminance = av_make_q(hdrMetadata.maxDisplayLuminance, 1);

                                mdm->has_luminance = hdrMetadata.maxDisplayLuminance != 0 ? 1 : 0;
                                mdm->has_primaries = hdrMetadata.displayPrimaries[0].x != 0 ? 1 : 0;
                            }
                        }

                        if ((hdrMetadata.maxContentLightLevel != 0 || hdrMetadata.maxFrameAverageLightLevel != 0) &&
                                av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL) == nullptr) {
                            auto clm = av_content_light_metadata_create_side_data(frame);
                            // §REVIEW-1118：同上，配置失敗就略過，不要解參考空指標
                            if (clm) {
                                clm->MaxCLL = hdrMetadata.maxContentLightLevel;
                                clm->MaxFALL = hdrMetadata.maxFrameAverageLightLevel;
                            }
                        }
                    }

                    // Some encoders (like RDNA3's AV1 encoder) include excess padding and expect us
                    // to crop it off. If we find our received frame looks close to our requested
                    // size (where "close" is arbitrarily defined as "within 64 pixels") then just
                    // crop the video to our requested size instead.
                    if (frame->width != m_OriginalVideoWidth || frame->height != m_OriginalVideoHeight) {
                        int cropWidth = frame->width - m_OriginalVideoWidth;
                        int cropHeight = frame->height - m_OriginalVideoHeight;

                        if (cropWidth >= 0 && cropWidth < 64 && cropHeight >= 0 && cropHeight < 64) {
                            if (m_FramesOut == 1) {
                                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                            "Cropping incoming frames from (%d, %d) to (%d, %d)",
                                            frame->width,
                                            frame->height,
                                            m_OriginalVideoWidth,
                                            m_OriginalVideoHeight);
                            }

                            // We assume that all padding is added to the right and bottom.
                            // This is true for the known affected encoders.
                            frame->crop_right = cropWidth;
                            frame->crop_bottom = cropHeight;
                            av_frame_apply_cropping(frame, 0);
                        }
                    }

                    // Reset failed decodes count if we reached this far
                    m_ConsecutiveFailedDecodes = 0;
                    m_VrConsecutiveDecodeErrors = 0;

                    // Restore default log level after a successful decode
                    av_log_set_level(AV_LOG_INFO);

                    // Capture a frame timestamp to measuring pacing delay
                    const uint64_t receivedAtUs = LiGetMicroseconds();
                    frame->pkt_dts = receivedAtUs;
                    if (pollStats) {
                        vrPoll.lastOutputUs = receivedAtUs;  // §REVIEW-1127 qt_stream #4：有進展，輪詢恢復 100 µs
                    }
                    if (pollStats && vrPoll.lastSubmitUs != 0 && vrPoll.recvWaitUs.size() < kVrPollCap) {
                        // §VR-DECPOLL：沿用上面那一次讀到的時鐘，不另外取
                        vrPoll.recvWaitUs.push_back((uint32_t)(std::min<uint64_t>)(
                            receivedAtUs > vrPoll.lastSubmitUs ? receivedAtUs - vrPoll.lastSubmitUs : 0, 0xffffffffu));
                    }
                    if (vrPoll.preSlept) {
                        // §PERF-1113：先睡的那一段一結束、第一次問就有輸出＝這一張可能早就好了（解碼變快，例如碼率降了）。
                        // 不等 10 秒視窗，立刻把先睡的長度縮 150 µs；連續幾張就會退到安全的長度或 0
                        vrPoll.preSleepUs = vrPoll.preSleepUs > 150u ? vrPoll.preSleepUs - 150u : 0u;
                        vrPoll.preSleepBackoffs++;
                        vrPoll.preSlept = false;
                    }

                    // §PERF-1113（A33）：[VIPLE-DEC-DEPTH] 只在這一幀已經晚了的時候印，印的成本不該再加在它身上——
                    // 值在原位置抄好，等這一幀交給 Pacer 之後才印（0＝不印、1＝事件、2＝heartbeat）
                    int decDepthLog = 0;
                    int decDepthQueue = 0;
                    long long decDepthLatencyUs = 0;
                    double decDepthRingMaxMs = 0.0;
                    // §VR-DEC-STALL：判斷在原位置做，log 與 LOSS 等這一幀交給 Pacer 之後才做
                    VrDecStall::Decision stallDecision;
                    int stallFrame = 0;
                    int stallPending = 0;

                    if (!m_FrameInfoQueue.isEmpty()) {
                        // Data buffers in the DU are not valid here!
                        DECODE_UNIT du = m_FrameInfoQueue.dequeue();
                        if (decStall.enabled()) {
                            stallPending = LiGetPendingVideoFrames();
                            stallDecision = decStall.onOutput(receivedAtUs, stallPending,
                                                              du.frameType == FRAME_TYPE_IDR, frame->width, frame->height);
                            stallFrame = du.frameNumber;
                        }
                        if (m_VrDropOnMetaMiss) {
                            // §VR-RATE-CAUSE：這張解出來了，換下一張最舊的（沒有＝0）
                            VrDecodeTiming::publishOldestPending(
                                m_FrameInfoQueue.isEmpty() ? 0 : m_FrameInfoQueue.head().enqueueTimeUs);
                        }

                        // Count time in avcodec_send_packet() and avcodec_receive_frame()
                        // as time spent decoding. Also count time spent in the decode unit
                        // queue because that's directly caused by decoder latency.
                        const uint64_t thisFrameDecodeUs =
                            LiGetMicroseconds() - du.enqueueTimeUs;
                        m_ActiveWndVideoStats.totalDecodeTimeUs += thisFrameDecodeUs;
                        if (!isVrSession()) {
                            recordDecodeSample((double)thisFrameDecodeUs / 1000.0);
                        }
                        if (m_VrDropOnMetaMiss) {
                            VrDecodeTiming::record(thisFrameDecodeUs);  // 2026-10-05：XR 模式的 CLIENT_TIMING decode 欄位
                        }

                        // §J.3.e.2.i.58 (v1.4.125) — per-frame decode latency publish
                        // 給 vkfruc 的 adaptive throttle 用. ring-max of last 8 frames
                        // (~130ms @ 60fps): 反應 spike 快 (vs 1s 平均要等下次 NET log),
                        // 又比 raw 單幀穩 (outlier 不會 mask 後續高 latency, max 抓住).
                        // Cost: 1 store + 7 max compares + 1 atomic store ≈ ~10 insns.
                        static double s_DecodeLatencyRingMs[8] = {};
                        static uint32_t s_DecodeLatencyRingIdx = 0;
                        s_DecodeLatencyRingMs[s_DecodeLatencyRingIdx] =
                            (double)thisFrameDecodeUs / 1000.0;
                        s_DecodeLatencyRingIdx = (s_DecodeLatencyRingIdx + 1) & 7u;
                        double maxLatMs = s_DecodeLatencyRingMs[0];
                        for (int _i = 1; _i < 8; ++_i) {
                            if (s_DecodeLatencyRingMs[_i] > maxLatMs)
                                maxLatMs = s_DecodeLatencyRingMs[_i];
                        }
                        g_VkFrucDecodeLatencyMs.store(maxLatMs, std::memory_order_relaxed);

                        // Store the presentation time (90 kHz timebase)
                        frame->pts = (int64_t)du.rtpTimestamp;
                        // M4a R1：renderer 端看到的是這個 pts，render pose 以它為 key 交給 XrVideo
                        if (m_VrPendingMetaValid) {
                            // 只給配對的那一幀（中途被丟的幀不可把 meta 留給下一幀）
                            if ((int64_t)du.frameNumber == m_VrPendingMetaFrame) {
                                VrRenderMetaRing::publish(frame->pts, m_VrPendingMeta);
                            }
                            m_VrPendingMetaValid = false;
                        }

                        // [VIPLE-DEC-DEPTH] §J.3.f recon — log queue depth at receive
                        // to understand whether decoder is pipeline-deep (HEVC ~1,
                        // AV1 ~12 expected) vs queue back-pressure.
                        // §LOGHYG-A4 — 舊 1/120 採樣制實測 41k 筆 100%
                        // queueDepth=0（零資訊量），改事件驅動：只在
                        // queueDepth>0（back-pressure）或 latRingMaxMs>8ms 時
                        // 印（同況最多 1 行/秒）。
                        // §LOGHYG-DECDEPTH（2026-11-27）：每 60 秒一筆的 heartbeat
                        // 已移除（一位使用者 7 小時印了 28 行、零資訊；沒有事件就代表
                        // 沒有背壓）。static 跨 decoder 實例共用（單一 decode thread，
                        // 無 race；沿用上面 latency ring 慣例）。
                        static uint32_t s_DecDepthLastEventMs = 0;
                        const uint32_t depthNowMs = SDL_GetTicks();
                        const bool depthAbnormal =
                            m_FrameInfoQueue.size() > 0 || maxLatMs > 8.0;
                        if (depthAbnormal &&
                                depthNowMs - s_DecDepthLastEventMs >= 1000) {
                            decDepthLog = 1;
                            s_DecDepthLastEventMs = depthNowMs;
                        }
                        if (decDepthLog != 0) {
                            decDepthQueue = (int)m_FrameInfoQueue.size();
                            decDepthLatencyUs = (long long)thisFrameDecodeUs;
                            decDepthRingMaxMs = maxLatMs;
                        }
                    }

                    m_ActiveWndVideoStats.decodedFrames++;

                    s_LastFrameOutUs.store(LiGetMicroseconds(), std::memory_order_relaxed);
#ifndef Q_OS_WIN32
                    tagLiveDecodedFrame(frame);
                    s_StuckResets.store(0, std::memory_order_relaxed);  // §DEC-STUCK-RESET：有解出東西就不算連續卡住
#endif

                    // Queue the frame for rendering (or render now if pacer is disabled)
                    setDecPhase(DP_TO_PACER);
                    decEnterPacer();  // §REVIEW-1213 H11
                    m_Pacer->submitFrame(frame);
                    decLeavePacer();
                    if (decDepthLog != 0) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-DEC-DEPTH] queueDepth=%d "
                                    "frameLatencyUs=%lld latRingMaxMs=%.2f",
                                    decDepthQueue, decDepthLatencyUs, decDepthRingMaxMs);
                    }
                    if (m_VrDual) {
                        handleDualStallIfTriggered(lossReportsBefore);
                    }
                    if (stallDecision.flush) {
                        // §VR-DEC-STALL：輸出核對這一步已經報過（吞幀）就不重報；沒有就報後面堆著的那幾張。
                        // 下一張送出時回 DR_NEED_IDR，堆積整批丟掉
                        const bool alreadyReported = m_VrVerify.stats().lossReports != lossReportsBefore || m_VrNeedIdr;
                        // 次數用整場的（狀態面板讀的是同一份）：decStall 自己的計數在解碼器重建後會歸零
                        const uint32_t stallsThisSession = VrDecStallStats::note(receivedAtUs, stallDecision.stallUs);
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-LOSS] decoder stall: no output for %llu ms (threshold %llu ms) until frame %d, "
                                    "%d frames queued behind it — %s, dropping them and waiting for a keyframe (#%u)",
                                    (unsigned long long)(stallDecision.stallUs / 1000),
                                    (unsigned long long)(stallDecision.thresholdUs / 1000),
                                    stallFrame, stallPending,
                                    alreadyReported ? "LOSS already reported" : "reporting LOSS",
                                    stallsThisSession);
                        if (!alreadyReported) {
                            LiReportVrLoss((uint32_t)stallFrame + 1, (uint32_t)(stallFrame + stallPending),
                                           VIPLE_VR_LOSS_DECODE_ERROR);
                        }
                        xrstatus::live().noteDecoderStall();  // §VR-HUD
                        decStallFlushPending = true;
                    }
                    if (pollStats) {
                        vrPollMaybeLog(receivedAtUs);  // §VR-DECPOLL：這一幀已經交出去了
                    }
                }
                else if (err == AVERROR(EAGAIN)) {
                    if (m_VrDual) {
                        handleDualStallIfTriggered(m_VrVerify.stats().lossReports);
                    }
                    VIDEO_FRAME_HANDLE handle;
                    PDECODE_UNIT du;

                    // No output data, so let's try to submit more input data,
                    // while we're waiting for this to frame to come back.
                    if (LiPollNextVideoFrame(&handle, &du)) {
                        // FIXME: Handle EAGAIN on avcodec_send_packet() properly?
                        setDecPhase(DP_SUBMIT);
                        const uint32_t lossReportsBeforePoll = m_VrVerify.stats().lossReports;
                        const int submitStatus = vrTimedSubmit(du);  // §VR-DECPOLL／DECPOLL2
                        LiCompleteVideoFrame(handle, submitStatus);
                        if (m_VrDual) {
                            handleDualStallIfTriggered(lossReportsBeforePoll);
                        }
                    }
                    else {
                        // No output data or input data. Let's wait a little bit.
                        // VIPLE §perf — was 2ms; 1ms halves EAGAIN polling latency
                        // at 120fps (8.3ms budget → 1ms = 12% vs 24%).
                        if (pollStats) {
                            vrPoll.polls++;  // §VR-DECPOLL
                        }
                        if (vrPollUs != 0) {
                            if (vrPoll.freshSubmit && vrPoll.preSleepUs != 0 && m_FramesIn - m_FramesOut == 1) {
                                // §PERF-1113：剛送進去的這一張至少要 preSleepUs 才會有輸出，一次睡過去，不要每 100 µs 白問。
                                // 這段時間到的下一張輸入要等睡完才送（上限 2 ms；正常情況下一張在一個幀週期之後才到）
                                std::this_thread::sleep_for(std::chrono::microseconds(vrPoll.preSleepUs));
                                vrPoll.preSlept = true;
                            }
                            else {
                                // §REVIEW-1127 qt_stream #4：解碼器手上有幀、卻超過 20 ms 沒有輸出也沒有新輸入（遠大於正常解碼時間）
                                // ＝停住了。原本會一直每 100 µs 空轉到有新輸入為止；這時改成 1 ms。有輸出或新輸入就回到 100 µs，
                                // 正常幀的延遲不變
                                const uint64_t progressUs = (std::max)(vrPoll.lastSubmitUs, vrPoll.lastOutputUs);
                                const uint64_t pollNowUs = LiGetMicroseconds();
                                const bool stalled = progressUs != 0 && pollNowUs > progressUs + 20000u;
                                std::this_thread::sleep_for(std::chrono::microseconds(stalled ? 1000u : vrPollUs));  // §VR-DECPOLL2
                                vrPoll.preSlept = false;
                            }
                            vrPoll.freshSubmit = false;
                        }
                        else {
                            SDL_Delay(1);
                        }
                    }
                }
                else {
                    char errorstring[512];

                    // FIXME: Should we pop an entry off m_FrameInfoQueue here?

                    av_strerror(err, errorstring, sizeof(errorstring));
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "avcodec_receive_frame() failed: %s (frame %d)",
                                errorstring,
                                !m_FrameInfoQueue.isEmpty() ? m_FrameInfoQueue.head().frameNumber : -1);

                    if (err == AVERROR(ENOMEM)) {
                        noteHardwareDecodeEnomem(!m_FrameInfoQueue.isEmpty()
                                                     ? m_FrameInfoQueue.head().frameNumber : -1);
                    }

                    // §DEC-NOMEM：門檻會在計數途中從 20 降到 3，用 == 會跳過。
                    // >= 之後每一次失敗都成立，exchange 只讓這個實例推一次重置事件。
                    ++m_ConsecutiveFailedDecodes;
                    const int resetThreshold = failedDecodesResetThreshold();
                    if (m_ConsecutiveFailedDecodes >= resetThreshold &&
                            !m_ConsistentFailureReset.exchange(true)) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "Resetting decoder due to consistent failure");
                        if (resetThreshold < FAILED_DECODES_RESET_THRESHOLD) {
                            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-DEC-NOMEM] early reset after %d failed decodes (no frame decoded yet)",
                                        m_ConsecutiveFailedDecodes);
                        }

                        SDL_Event event;
                        event.type = SDL_RENDER_DEVICE_RESET;
                        SDL_PushEvent(&event);

                        // Don't consume any additional data
                        SDL_AtomicSet(&m_DecoderThreadShouldQuit, 1);
                    }

                    // Just in case the error resulted in the loss of the frame,
                    // request an IDR frame to reset our decoder state.
                    // §VR：recovery=intra 先送 LOSS，連續 3 次才要 IDR
                    if (!vrHandleDecodeError(!m_FrameInfoQueue.isEmpty()
                                                 ? m_FrameInfoQueue.head().frameNumber
                                                 : (m_VrTracker ? (int)m_VrTracker->lastSubmittedFrame() : 0))) {
                        LiRequestIdrFrame();
                    }
                }
            } while (err == AVERROR(EAGAIN) && !SDL_AtomicGet(&m_DecoderThreadShouldQuit));

            if (err != 0) {
                // Free the frame if we failed to submit it
                av_frame_free(&frame);
            }
        }
    }
}

// §VR-LOSS-HOLD-SHOW：有暫停過才印，每 10 秒最多一行
void FFmpegVideoDecoder::vrLossHoldLogIfDue(uint64_t nowUs)
{
    if (m_VrLossHoldLogUs == 0) {
        m_VrLossHoldLogUs = nowUs;
        return;
    }
    if (nowUs - m_VrLossHoldLogUs < 10000000ull) {
        return;
    }
    m_VrLossHoldLogUs = nowUs;
    const VrLossHold::Gate::Stats& t = m_VrLossHold.stats();
    const VrLossHold::Gate::Stats& p = m_VrLossHoldLogged;
    if (t.holds == p.holds && t.held == p.held) {
        return;
    }
    const uint32_t ended = (t.releasedWave + t.releasedIdr + t.timeouts) - (p.releasedWave + p.releasedIdr + p.timeouts);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-LOSSHOLD] 10s: holds=%u held=%u frames | released wave=%u idr=%u timeout=%u | avg=%.1f ms max(total)=%.1f ms",
                t.holds - p.holds, t.held - p.held, t.releasedWave - p.releasedWave, t.releasedIdr - p.releasedIdr,
                t.timeouts - p.timeouts, ended > 0 ? (double)(t.heldUsSum - p.heldUsSum) / ended / 1000.0 : 0.0,
                (double)t.heldUsMax / 1000.0);
    m_VrLossHoldLogged = t;
}

bool FFmpegVideoDecoder::vrPairDecodedFrame(AVFrame* frame)
{
    if (m_VrTracker->shouldInjectDrop()) {
        return false;
    }

    const int fifoHead = m_FrameInfoQueue.isEmpty() ? -1 : m_FrameInfoQueue.head().frameNumber;
    if (frame->pts == AV_NOPTS_VALUE) {
        // decoder 沒帶回 pts：只能退回原本的 FIFO（下面照舊 dequeue）
        m_VrTracker->notePtsMissing();
        m_VrVerify.onOutputWithoutFrameNumber();
        return true;
    }

    // decoder 吞掉的幀永遠不會出來：丟掉 FIFO 裡比這一幀早的項目，並補計 m_FramesOut，
    // 讓 m_FrameInfoQueue.size() == m_FramesIn - m_FramesOut 的不變式維持成立。
    // 至少留一項（這一幀自己的），交給下面原本的 dequeue。
    int skipped = 0;
    uint32_t skippedFirst = 0, skippedLast = 0;
    while (m_FrameInfoQueue.size() > 1 && (int64_t)m_FrameInfoQueue.head().frameNumber < frame->pts) {
        skippedLast = (uint32_t)m_FrameInfoQueue.head().frameNumber;
        if (skipped == 0) {
            skippedFirst = skippedLast;
        }
        m_FrameInfoQueue.dequeue();
        m_FramesOut++;
        skipped++;
    }
    if (skipped > 0) {
        m_VrTracker->noteFifoSkipped(skipped);
        // §VR-AV1-LOSS：恢復點之後才被吞的幀＝恢復狀態機以為好了、decoder 其實還沒。
        // 先取結果再呼叫：寫在同一個呼叫式裡，引數的求值順序沒有規定，範圍會在填好之前就被讀走（變成 0..0）
        uint32_t lossFirst = 0, lossLast = 0;
        const VrDecodeVerify::Action verifyAction = m_VrVerify.onSwallowed(skippedFirst, skippedLast, &lossFirst, &lossLast);
        vrApplyVerifyAction(verifyAction, lossFirst, lossLast, "frames swallowed after the recovery point");
    }
    m_VrVerify.onDecoded((uint32_t)frame->pts);

    // M1a 只統計；M4a R1：XR projection 用 meta 的 render pose，以 pts 交給 XrVideo（VrRenderMetaRing）
    VIPLE_VR_FRAME_META meta;
    std::memset(&meta, 0, sizeof(meta));
    const bool hit = m_VrTracker->onDecoded(frame->pts, fifoHead, &meta);
    // §VR-LOSS-HOLD-SHOW：丟張之後、還沒乾淨的畫面不交給顯示端（頭盔停在上一張好的、照樣重投影）
    {
        const uint64_t nowUs = LiGetMicroseconds();
        const bool show = m_VrLossHold.shouldShow(frame->pts, nowUs);
        vrLossHoldLogIfDue(nowUs);
        if (!show) {
            m_VrPairHeld = true;
            return false;
        }
    }
    if (m_VrDropOnMetaMiss) {
        if (!hit || !meta.present) {
            if (m_VrMetaMissDropped++ < 20 || (m_VrMetaMissDropped % 300) == 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-FRAME] meta-miss: frame pts=%lld %s — dropped (total %u)",
                            (long long)frame->pts, hit ? "has no 0x81 VR header" : "not in the meta map",
                            m_VrMetaMissDropped);
            }
            m_VrPairMetaMiss = true;  // §REVIEW-1119：見呼叫端
            return false;
        }
        // 配對用的 pts（frameNumber）稍後會被改成 rtpTimestamp（呈現時間）；等改完再以最終 pts 發布
        m_VrPendingMeta = meta;
        m_VrPendingMetaFrame = frame->pts;
        m_VrPendingMetaValid = true;
    }
    return true;
}

// §VR-AV1-LOSS：恢復狀態機（common-c）在「組好」恢復點時就算恢復，不看 decoder。這裡是補上的那一段：
// VrDecodeVerify 發現恢復點之後 decoder 還在吞幀或不出畫面時，回報 LOSS（host 再給一個恢復點；lossHold 的場次
// LiReportVrLoss 會順便讓 depacketizer 停送到 IDR），連續幾次都沒用就直接要 IDR。
void FFmpegVideoDecoder::vrApplyVerifyAction(VrDecodeVerify::Action action, uint32_t first, uint32_t last, const char* why)
{
    if (action == VrDecodeVerify::Action::None) {
        return;
    }
    if (action == VrDecodeVerify::Action::RequestIdr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LOSS] decoder output check: still failing after %d recovery points (%s, frames %u..%u) — "
                    "holding the decoder until an IDR",
                    VrDecodeVerify::kStrikesBeforeIdr, why, first, last);
        // 只呼叫 LiRequestIdrFrame 不夠（2026-12-04 審查）：那個請求只走 ENet，只剩多連線時會丟；而且不會停送，
        // 壞掉的 decoder 在 IDR 到之前照樣吃缺參考的幀。所以：
        // (1) 照樣報一次 LOSS：走每條連線、有重送與退回 IDR 的機制；lossHold 的場次也會因此停送。
        // (2) 這一次 submitDecodeUnit 結束時回 DR_NEED_IDR：common-c 清掉佇列、停送到 IDR、發 IDR 請求，不分恢復模式。
        LiReportVrLoss(first, last, VIPLE_VR_LOSS_DECODE_ERROR);
        m_VrNeedIdr = true;
        return;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-LOSS] decoder output check: %s (frames %u..%u, recovery point %u) — reporting LOSS",
                why, first, last, m_VrVerify.recoveryPoint());
    LiReportVrLoss(first, last, VIPLE_VR_LOSS_DECODE_ERROR);
}

void FFmpegVideoDecoder::vrLogVerifyFinal()
{
    if (!m_VrTracker) {
        return;
    }
    if (m_VrDual) {
        m_DualTotal.add(m_DualStats);
        const VrDualEye::Stats& t = m_DualTotal;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-DUAL] (final) pairs=%u leftOnly=%u rightOnly=%u badTrailer=%u realigned=%u errL=%u errR=%u",
                    t.pairs, t.leftOnly, t.rightOnly, t.badTrailer, t.realigned, t.errors[0], t.errors[1]);
        m_DualStats.clear();
    }
    const VrDecodeVerify::Stats& vs = m_VrVerify.stats();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-LOSS] (final) decoder output check: swallowed=%u unexpected=%u stalls=%u lossReports=%u idrRequests=%u",
                vs.swallowed, vs.unexpected, vs.stalls, vs.lossReports, vs.idrRequests);
    if (VrDecHangStats::selfRecovered() != 0 || VrDecHangStats::rebuilds() != 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-DECHANG] session so far: came back by itself=%u rebuilds=%u longest=%u ms",
                    VrDecHangStats::selfRecovered(), VrDecHangStats::rebuilds(), VrDecHangStats::longestMs());
    }
}

bool FFmpegVideoDecoder::vrHandleDecodeError(int frameNumber)
{
    if (!m_VrTracker || !(LiGetVrFlags() & VIPLE_VR_SF_RECOVERY_INTRA)) {
        return false;
    }
    if (++m_VrConsecutiveDecodeErrors >= 3) {
        m_VrConsecutiveDecodeErrors = 0;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LOSS] 3 consecutive decode errors — requesting IDR (frame %d)",
                    frameNumber);
        return false;
    }
    LiReportVrLoss((uint32_t)frameNumber, (uint32_t)frameNumber, VIPLE_VR_LOSS_DECODE_ERROR);
    return true;
}

// ── §VR-DUAL-EYE（2026-12-05）：一幀兩張影像、兩個解碼器 ─────────────────────────────────────────────
// 對外仍然像一個解碼器：送一幀（m_FramesIn 加一）、兩隻眼都出來了才算出一張（m_FramesOut 加一）。少了一隻眼的那一幀
// 整張丟掉，後面的 pts 配對與 VrDecodeVerify 看到的就是「解碼器吞了一幀」，照既有的做法回報 LOSS／要 IDR——
// 丟幀恢復、重建、放生、IDR 等待都不必另外寫一套。

enum AVPixelFormat FFmpegVideoDecoder::ffGetFormatRight(AVCodecContext* context, const enum AVPixelFormat* pixFmts)
{
    // 跟左眼一樣的格式。不呼叫 backend 的 prepareDecoderContextInGetFormat：它會把 renderer 的資源綁到這個解碼器的影像池，
    // 左眼就畫不出來；沒有 hw_frames_ctx 時 FFmpeg 會自己建一個。opaque 是左眼的 context（放生時兩個都留著，不會懸空）
    const AVPixelFormat want = t_LastFormat != AV_PIX_FMT_NONE ? t_LastFormat : ((const AVCodecContext*)context->opaque)->pix_fmt;
    for (const AVPixelFormat* p = pixFmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == want) {
            return *p;
        }
    }
    return AV_PIX_FMT_NONE;
}

bool FFmpegVideoDecoder::vrDualOpenRight(const AVCodec* decoder, AVDictionary** options)
{
    const AVCodecContext* l = m_VideoDecoderCtx;
    m_RightPkt = av_packet_alloc();
    m_RightCtx = avcodec_alloc_context3(decoder);
    if (m_RightPkt == nullptr || m_RightCtx == nullptr) {
        return false;
    }
    m_RightCtx->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
    m_RightCtx->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;
    m_RightCtx->err_recognition = AV_EF_EXPLODE;
    m_RightCtx->thread_type = l->thread_type;
    m_RightCtx->thread_count = l->thread_count;
    m_RightCtx->width = m_OriginalVideoWidth;
    m_RightCtx->height = m_OriginalVideoHeight;
    m_RightCtx->pkt_timebase = l->pkt_timebase;
    m_RightCtx->extra_hw_frames = l->extra_hw_frames;
    if (m_HwDecodeCfg == nullptr) {
        m_RightCtx->pix_fmt = l->pix_fmt;
    }
    if (l->hw_device_ctx != nullptr && (m_RightCtx->hw_device_ctx = av_buffer_ref(l->hw_device_ctx)) == nullptr) {
        return false;
    }
    m_RightCtx->get_format = ffGetFormatRight;
    m_RightCtx->opaque = m_VideoDecoderCtx;
    if (!isHardwareAccelerated() && m_RightCtx->codec_id == AV_CODEC_ID_AV1 && m_RightCtx->priv_data != nullptr) {
        // §VR-DUAL-AV1：軟體 AV1 右眼與左眼一樣限制緩衝 1 張，避免兩眼輸出節奏不一致
        av_opt_set_int(m_RightCtx->priv_data, "max_frame_delay", 1, 0);
    }
    const int err = avcodec_open2(m_RightCtx, decoder, options);
    if (err < 0) {
        char errorstring[128];
        av_strerror(err, errorstring, sizeof(errorstring));
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] could not open the second decoder (%s): %s",
                     decoder->name, errorstring);
        if (err == AVERROR(ENOMEM) && isHardwareAccelerated()) {
            noteProcessHardwareNomem("open");
        }
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] second decoder open: %s %dx%d", decoder->name,
                m_RightCtx->width, m_RightCtx->height);
    return true;
}

int FFmpegVideoDecoder::vrDualSend(PDECODE_UNIT du)
{
    uint8_t* const frame = m_Pkt->data;
    const bool isAv1 = (m_VideoFormat & VIDEO_FORMAT_MASK_AV1) != 0;
    VrDualEye::Parts parts;
    if (m_RightCtx == nullptr || m_RightPkt == nullptr) {
        // 不該發生（串流用的實例一定開了右眼）；保險：照送包失敗處理，不要解參考空指標
        m_DualStats.errors[1]++;
        return AVERROR_INVALIDDATA;
    }
    if (!VrDualEye::split(frame, (uint32_t)m_Pkt->size, isAv1, &parts)) {
        m_DualStats.badTrailer++;
        if (!m_DualLoggedBad) {
            m_DualLoggedBad = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-DUAL] frame %d (%d bytes, %s) does not hold two pictures",
                        du->frameNumber, m_Pkt->size, isAv1 ? "av1" : "hevc");
        }
        return AVERROR_INVALIDDATA;
    }
    if (parts.realigned) {
        m_DualStats.realigned++;
    }

    // §SF-PARAMSETS：v4l2m2m 遇到參數集改變的 IDR 要重建，不能餵進舊實例。submitDecodeUnit 只看得到左眼的（右眼的在影像資料裡）
    // §VR-DUAL-AV1：僅限 HEVC（AV1 沒有 Annex-B 起始碼，不可用 HEVC NAL 解析器掃描）
    if (!isAv1 && du->frameType == FRAME_TYPE_IDR && strstr(m_RightCtx->codec->name, "_v4l2m2m") != nullptr) {
        // §REVIEW-1215 R069：不修——paramSetsLen 取的是第一個 slice 之前的全部（含 AUD、prefix SEI）。主機若在 IDR 前放內容
        // 會變的 SEI，這裡會每個 IDR 都重建；目前的雙眼場次沒有出現下面那行 log（有的話每個 IDR 都會印）。
        // 要改成只比 VPS／SPS／PPS 得在頭盔的 v4l2m2m 上驗，沒有機器。
        const uint32_t n = VrDualEye::paramSetsLen(frame + parts.rightOff, parts.rightLen);
        if (n > 0 && n <= 64 * 1024) {
            const QByteArray sets((const char*)frame + parts.rightOff, (int)n);
            if (!m_RightParamSets.isEmpty() && sets != m_RightParamSets) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-LNXFE] right eye parameter sets changed on IDR frame %d; recreating the decoders", du->frameNumber);
                SDL_Event event;
                event.type = SDL_RENDER_DEVICE_RESET;
                SDL_PushEvent(&event);
                SDL_AtomicSet(&m_DecoderThreadShouldQuit, 1);
                return AVERROR_EXIT;
            }
            m_RightParamSets = sets;
        }
    }

    // 右眼搬到自己的緩衝區：先複製右眼，再於左眼尾端補零（AV1 有 12 B 前綴標頭，左眼指標須跳過 parts.leftOff）
    m_RightPkt->buf = av_buffer_pool_get(m_PktBufPool);
    if (m_RightPkt->buf == nullptr) {
        return AVERROR_INVALIDDATA;  // 不回 ENOMEM：那會被記成「硬體解碼器沒有記憶體」
    }
    memcpy(m_RightPkt->buf->data, frame + parts.rightOff, parts.rightLen);
    memset(m_RightPkt->buf->data + parts.rightLen, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    m_RightPkt->data = m_RightPkt->buf->data;
    m_RightPkt->size = (int)parts.rightLen;
    m_RightPkt->flags = m_Pkt->flags;
    m_RightPkt->pts = m_Pkt->pts;
    memset(frame + parts.leftOff + parts.leftLen, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    m_Pkt->data = frame + parts.leftOff;
    m_Pkt->size = (int)parts.leftLen;

    DualSend& sent = m_DualSent[(uint32_t)du->frameNumber % SDL_arraysize(m_DualSent)];
    sent.pts = du->frameNumber;
    sent.keyframe = (du->frameType == FRAME_TYPE_IDR);
    m_DualLastSent = du->frameNumber;
    int result = 0;
    for (int eye = 0; eye < 2; eye++) {
        // 左眼失敗也照送右眼：它的參考鏈不必跟著斷
        const bool wasEmpty = m_DualOutstanding[eye] == 0;
        const uint64_t submitUs = LiGetMicroseconds();
        sent.us[eye] = submitUs;
        decEnterBlocking();
        const int err = avcodec_send_packet(eye == 0 ? m_VideoDecoderCtx : m_RightCtx, eye == 0 ? m_Pkt : m_RightPkt);
        decLeaveBlocking();
        if (err < 0) {
            m_DualStats.errors[eye]++;
            result = result < 0 ? result : err;
            continue;
        }
        if (m_VrDualDecStall.enabled()) {
            m_VrDualDecStall.onSubmit(eye, submitUs, wasEmpty);
        }
        m_DualOutstanding[eye]++;
        // v4l2m2m 的 send 會等到這一張快解完才回來，輸出通常已經好了：先搬出來，計時才是這隻眼自己的，也早點讓出它的緩衝區
        const int out = vrDualDrain(eye);
        if (out < 0 && out != AVERROR(EAGAIN) && m_DualPendingErr == 0) {
            m_DualPendingErr = out;
        }
    }
    av_buffer_unref(&m_RightPkt->buf);
    m_RightPkt->data = nullptr;
    m_RightPkt->size = 0;
    vrDualLogIfDue(LiGetMicroseconds());
    return result;
}

int FFmpegVideoDecoder::vrDualDrain(int eye)
{
    while (m_DualOutstanding[eye] > 0) {
        AVFrame* f = av_frame_alloc();
        if (f == nullptr) {
            return AVERROR(EAGAIN);
        }
        decEnterBlocking();
        const int err = avcodec_receive_frame(eye == 0 ? m_VideoDecoderCtx : m_RightCtx, f);
        decLeaveBlocking();
        if (err < 0) {
            av_frame_free(&f);
            if (err != AVERROR(EAGAIN)) {
                m_DualStats.errors[eye]++;
            }
            return err;
        }
        // 最後送的那一張出來了＝裡面沒有了（中間被吞掉的不會再出來）
        m_DualOutstanding[eye] = f->pts == m_DualLastSent ? 0 : m_DualOutstanding[eye] - 1;
        const uint64_t now = LiGetMicroseconds();
        bool isKf = false;
        if (f->pts != AV_NOPTS_VALUE) {
            const DualSend& sent = m_DualSent[(uint64_t)f->pts % SDL_arraysize(m_DualSent)];
            if (sent.pts == f->pts) {
                isKf = sent.keyframe;
                if (m_DualStats.decodeUs[eye].size() < 4096) {
                    m_DualStats.decodeUs[eye].push_back((uint32_t)(std::min<uint64_t>)(now > sent.us[eye] ? now - sent.us[eye] : 0, 0xffffffffu));
                }
            }
        }
        if (m_VrDualDecStall.enabled()) {
            const int pending = LiGetPendingVideoFrames();
            const VrDualDecStall::Decision sd = m_VrDualDecStall.onOutput(eye, now, pending, isKf, f->width, f->height);
            if (sd.flush && !m_DualStallTriggered) {
                m_DualStallTriggered = true;
                m_DualStallDecision = sd;
                m_DualStallFrame = f->pts != AV_NOPTS_VALUE ? (int)f->pts : (int)m_DualLastSent;
                m_DualStallPending = pending;
                m_DualStallAtUs = now;
            }
        }
        m_DualQueue.push(eye, f, &m_DualStats);
    }
    return AVERROR(EAGAIN);
}

int FFmpegVideoDecoder::vrDualReceive(AVFrame* frame)
{
    int err = m_DualPendingErr;
    m_DualPendingErr = 0;
    for (int eye = 0; eye < 2; eye++) {
        const int e = vrDualDrain(eye);
        if (e != AVERROR(EAGAIN) && err == 0) {
            err = e;
        }
    }
    AVFrame* left = nullptr;
    AVFrame* right = nullptr;
    if (!m_DualQueue.pop(&left, &right, &m_DualStats)) {
        return err != 0 ? err : AVERROR(EAGAIN);  // 兩隻眼同時失敗也只回報一次
    }
    m_DualPendingErr = err;  // 有一對可以交出去：錯誤下一次再報

    // 編碼器補邊的裁切（左眼在 decoderThreadProc 裡裁，這裡是右眼）
    const int cropW = right->width - m_OriginalVideoWidth, cropH = right->height - m_OriginalVideoHeight;
    if ((cropW != 0 || cropH != 0) && cropW >= 0 && cropW < 64 && cropH >= 0 && cropH < 64) {
        right->crop_right = cropW;
        right->crop_bottom = cropH;
        av_frame_apply_cropping(right, 0);
    }
#ifndef Q_OS_WIN32
    tagLiveDecodedFrame(right);
#endif
    av_frame_move_ref(frame, left);
    av_frame_free(&left);
    if (m_VrDropOnMetaMiss) {
        VrDualEye::attachRight(frame, right);  // XrVideo 用 rightOf() 取出來
    }
    else {
        av_frame_free(&right);  // 模擬頭盔只顯示左眼：不要扣著右眼解碼器的影像池
    }
    return 0;
}

void FFmpegVideoDecoder::vrDualLogIfDue(uint64_t nowUs)
{
    if (m_DualLogUs == 0) {
        m_DualLogUs = nowUs;
        return;
    }
    if (nowUs - m_DualLogUs < 10000000ull) {
        return;
    }
    m_DualLogUs = nowUs;
    VrDualEye::Stats& s = m_DualStats;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VR-DUAL] 10s pairs=%u leftOnly=%u rightOnly=%u decodeL p50/p95=%u/%u us decodeR p50/p95=%u/%u us "
                "badTrailer=%u realigned=%u errL=%u errR=%u",
                s.pairs, s.leftOnly, s.rightOnly, s.pct(0, 0.50), s.pct(0, 0.95), s.pct(1, 0.50), s.pct(1, 0.95),
                s.badTrailer, s.realigned, s.errors[0], s.errors[1]);
    m_DualTotal.add(s);
    s.clear();
}

// §LOGHYG-NET10 — 秒級 [VIPLE-NET] 行的統一印出點（暖機 / 異常 / pre-flush
// 共用），欄位與舊逐秒行相容；hostLat 無回報印 n/a 與真 0.00 區分。
void FFmpegVideoDecoder::logNetSecondLine(const NetSecondSample& s,
                                          const char* prefix,
                                          const char* suffix) const
{
    char hostBuf[32];
    if (s.hostLatAvgMs >= 0.0) {
        snprintf(hostBuf, sizeof(hostBuf), "%.2f", s.hostLatAvgMs);
    }
    else {
        snprintf(hostBuf, sizeof(hostBuf), "n/a");
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-NET] %sreceived=%u decoded=%u networkDropped=%u total=%u "
                "decodeMeanMs=%.2f hostLatencyAvgMs=%s%s",
                prefix,
                s.receivedFrames, s.decodedFrames, s.networkDroppedFrames,
                s.totalFrames, s.decodeMeanMs, hostBuf, suffix);
}

int FFmpegVideoDecoder::submitDecodeUnit(PDECODE_UNIT du)
{
    PLENTRY entry = du->bufferList;
    int err;

    SDL_assert(m_CurrentTestMode != TestMode::TestFrameOnly);

    // §STARTUP-SUM：這一場收到幾個 IDR、第一個是什麼時候（PyroWave 每幀都標 IDR，不算）
    if (du->frameType == FRAME_TYPE_IDR && !m_PyroWaveBridge) {
        StartupSummary::current().countIdrFrame(static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()));
    }

    // If this is the first frame, reject anything that's not an IDR frame
    if (m_FramesIn == 0 && du->frameType != FRAME_TYPE_IDR && !m_PyroWaveBridge) {
        return DR_NEED_IDR;
    }

    // §SF-PARAMSETS（2026-09-28，Steam Frame 凍結根因）：host 的 ABR 降碼會讓 NVENC 在下一個
    // IDR 改用別的 HEVC tier／level，VPS/SPS 跟著變。Qualcomm iris 看到就發 source change，
    // FFmpeg v4l2m2m 在解析度沒變時只送 DEC_CMD_START，iris 卻要 capture queue 重新
    // STREAMON，兩邊互等：decoder 執行緒永遠卡在 avcodec_send_packet 的 poll（或提早 EOF）。
    // v4l2m2m 遇到參數集改變的 IDR 時不餵進舊實例，改成重建 decoder 再要 IDR（和下面
    // 「consistent failure」同一條重置路徑）。其他 decoder 行為不變。
    // 已知限制：比對是逐 byte（哪些欄位會讓 iris 發 source change 沒有逐項驗過，寧可多重建）；
    // Linux host 走 FFmpeg hevc_nvenc 時 SPS 的 HRD 隨碼率變，每次 ABR 調整都會觸發重建
    // （server 的 level／tier 固定只做在 Windows nvenc_base）。被丟掉的 IDR 之後，新 decoder 要的
    // IDR 若落在 server 的 IDR cooldown 內會被壓掉，要等 §FRZ-WATCHDOG／連續丟幀上限才恢復。
    if (du->frameType == FRAME_TYPE_IDR && m_VideoDecoderCtx != nullptr &&
            m_VideoDecoderCtx->codec != nullptr &&
            strstr(m_VideoDecoderCtx->codec->name, "_v4l2m2m") != nullptr) {
        QByteArray paramSets;
        // §REVIEW-1119：這段在 fullLength 上限之前。length 是負的時，QByteArray::append 會改走 strlen。
        // 正常的 VPS／SPS／PPS 遠小於 64KB。超過就拒這幀，也不要留在 m_V4l2ParamSets。
        const int kMaxV4l2ParamSetBytes = 64 * 1024;
        bool paramSetsTooBig = false;
        for (PLENTRY e = du->bufferList; e != nullptr; e = e->next) {
            if (e->bufferType == BUFFER_TYPE_VPS || e->bufferType == BUFFER_TYPE_SPS ||
                    e->bufferType == BUFFER_TYPE_PPS) {
                if (e->length < 0 ||
                        (int64_t)paramSets.size() + e->length > kMaxV4l2ParamSetBytes) {
                    paramSetsTooBig = true;
                    break;
                }
                paramSets.append(e->data, e->length);
            }
        }
        if (paramSetsTooBig) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-LNXFE] parameter sets on IDR frame %d exceed %d bytes or have a bad length; dropping",
                        du->frameNumber, kMaxV4l2ParamSetBytes);
            return DR_NEED_IDR;
        }
        if (!paramSets.isEmpty()) {
            if (!m_V4l2ParamSets.isEmpty() && paramSets != m_V4l2ParamSets) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-LNXFE] parameter sets changed on IDR frame %d (%s, %d -> %d bytes); "
                            "recreating the decoder instead of feeding it to the running instance",
                            du->frameNumber, m_VideoDecoderCtx->codec->name,
                            (int)m_V4l2ParamSets.size(), (int)paramSets.size());

                SDL_Event event;
                event.type = SDL_RENDER_DEVICE_RESET;
                SDL_PushEvent(&event);

                // Don't consume any additional data
                SDL_AtomicSet(&m_DecoderThreadShouldQuit, 1);
                return DR_NEED_IDR;
            }
            m_V4l2ParamSets = paramSets;
        }
    }

    if (!m_LastFrameNumber) {
        m_ActiveWndVideoStats.measurementStartUs = LiGetMicroseconds();
        m_LastFrameNumber = du->frameNumber;
        if (m_2DPerfWindowStartUs == 0) {
            m_2DPerfWindowStartUs = m_ActiveWndVideoStats.measurementStartUs;
        }
    }
    else {
        // Any frame number greater than m_LastFrameNumber + 1 represents a dropped frame.
        // §REVIEW-1119：frameNumber 是網路上的 uint32，存成有號 int。last+1 在 INT_MAX 是未定義行為；
        // 幀號重對齊倒退時，負差值加進 uint32 統計會繞成超大丟幀。只計算往前且小於半圈的差距。
        const uint32_t delta = (uint32_t)du->frameNumber - (uint32_t)m_LastFrameNumber;
        if (delta > 1u && delta < 0x80000000u) {
            const uint32_t dropped = delta - 1u;
            m_ActiveWndVideoStats.networkDroppedFrames += dropped;
            m_ActiveWndVideoStats.totalFrames += dropped;
        }
        m_LastFrameNumber = du->frameNumber;
    }

    m_BwTracker.AddBytes(du->fullLength);

    // Flip stats windows roughly every second
    // §PERF-1113：每秒一次的視窗翻頁（排序、[VIPLE-NET10]、被動補幀控制器、overlay 文字）原本排在
    // avcodec_send_packet 之前，那一張的解碼因此晚開始幾十微秒（開著效能 overlay 時更多）。整段包成 scope guard，
    // 在這個函式返回時才跑——也就是封包已經送進解碼器之後；所有返回路徑（含送封包失敗）都會跑到，不會漏翻頁。
    // 差別只有：觸發翻頁的這一張的 received／host latency 等計數算在舊視窗而不是新視窗。
    // 被動補幀控制器看的「解碼器裡還有幾張」在這裡先取，維持「不含這一張」的原語意
    const bool statsFlipDue = LiGetMicroseconds() > m_ActiveWndVideoStats.measurementStartUs + 1000000;
    const int inFlightAtEntry = m_FramesIn - m_FramesOut;
    auto statsFlipGuard = qScopeGuard([&]() {
        if (!statsFlipDue) {
            return;
        }
        // §LOGHYG-NET10 — [VIPLE-NET]/[VIPLE-RATIO] 舊制每秒各 1 行佔 log
        // 37.6%。改為：每秒統計照算存 ring，正常時每 10 秒印 [VIPLE-NET10]
        // （+ [VIPLE-RATIO10]）彙總；異常秒立即用原格式印出並回補前 3 秒
        // (pre) 行，秒級斜坡診斷力不減。
        const double decodeMeanMsLocal = m_ActiveWndVideoStats.decodedFrames > 0
            ? (double)m_ActiveWndVideoStats.totalDecodeTimeUs / m_ActiveWndVideoStats.decodedFrames / 1000.0
            : 0.0;

        NetSecondSample sec = {};
        sec.receivedFrames = m_ActiveWndVideoStats.receivedFrames;
        sec.decodedFrames = m_ActiveWndVideoStats.decodedFrames;
        sec.networkDroppedFrames = m_ActiveWndVideoStats.networkDroppedFrames;
        sec.totalFrames = m_ActiveWndVideoStats.totalFrames;
        sec.hostRepeatFrames = m_ActiveWndVideoStats.hostRepeatFrames;
        sec.hostLatFrames = m_ActiveWndVideoStats.framesWithHostProcessingLatency;
        sec.pacerDroppedFrames = m_ActiveWndVideoStats.pacerDroppedFrames;
        sec.decodeMeanMs = decodeMeanMsLocal;
        // 無 host latency 回報記 -1（印 n/a），跟真的 0.00ms 區分。
        sec.hostLatAvgMs = m_ActiveWndVideoStats.framesWithHostProcessingLatency > 0
            ? (double)m_ActiveWndVideoStats.totalHostProcessingLatency / m_ActiveWndVideoStats.framesWithHostProcessingLatency / 10.0
            : -1.0;
        sec.flushed = false;

        m_NetWindowSeq++;
        if (m_NetWindowSeq <= 2) {
            // 暖機視窗：decodeMean 含 init 期佇列時間（實測 76-101ms 假值）。
            // 立即印出 + 標 warmup，不進 ring / 不計彙總，免得污染 NET10
            // 的 p50/max 與自動化門檻。
            logNetSecondLine(sec, "", " warmup");
        }
        else {
            // 異常判定：hostLat 突波門檻 = ring 近期中位數 ×3（至少 3 筆
            // 有效樣本才啟用）。
            double hostMedian = -1.0;
            {
                double vals[k_NetRingSize];
                int nVals = 0;
                for (int i = 0; i < m_NetRingCount; i++) {
                    if (m_NetRing[i].hostLatAvgMs >= 0.0) {
                        vals[nVals++] = m_NetRing[i].hostLatAvgMs;
                    }
                }
                if (nVals >= 3) {
                    std::sort(vals, vals + nVals);
                    hostMedian = vals[nVals / 2];
                }
            }
            const bool anomaly =
                (m_StreamFps > 0 &&
                 (double)sec.receivedFrames < 0.8 * (double)m_StreamFps)
                || sec.networkDroppedFrames > 0
                || sec.decodeMeanMs > 8.0
                || (sec.hostLatAvgMs >= 0.0 && hostMedian > 0.0 &&
                    sec.hostLatAvgMs > 3.0 * hostMedian);

            if (anomaly) {
                if (!m_NetAnomalyActive) {
                    // 進入異常：回補 ring 裡最近 3 秒還沒印過的行 (pre)。
                    for (int i = qMin(m_NetRingCount, 3); i >= 1; i--) {
                        NetSecondSample& prev =
                            m_NetRing[(m_NetRingHead - i + 2 * k_NetRingSize) % k_NetRingSize];
                        if (!prev.flushed) {
                            logNetSecondLine(prev, "(pre) ", "");
                            prev.flushed = true;
                        }
                    }
                }
                logNetSecondLine(sec, "", "");
                sec.flushed = true;
            }
            m_NetAnomalyActive = anomaly;

            m_NetRing[m_NetRingHead] = sec;
            m_NetRingHead = (m_NetRingHead + 1) % k_NetRingSize;
            if (m_NetRingCount < k_NetRingSize) {
                m_NetRingCount++;
            }

            if (++m_NetSecsSinceAggregate >= k_NetRingSize) {
                // 10 秒彙總 — 此刻 ring 正好是這一批的 10 秒。
                m_NetSecsSinceAggregate = 0;
                uint32_t sumRecv = 0, sumDec = 0, sumDrop = 0;
                uint32_t sumDup = 0, sumHostLat = 0, sumUnused = 0;
                double decVals[k_NetRingSize];
                double hostVals[k_NetRingSize];
                int nDec = 0, nHost = 0;
                double recvPctMin = 0.0, recvPctSum = 0.0;
                int nPct = 0;
                for (int i = 0; i < m_NetRingCount; i++) {
                    const NetSecondSample& s = m_NetRing[i];
                    sumRecv += s.receivedFrames;
                    sumDec += s.decodedFrames;
                    sumDrop += s.networkDroppedFrames;
                    sumDup += s.hostRepeatFrames;
                    sumHostLat += s.hostLatFrames;
                    sumUnused += s.pacerDroppedFrames;
                    decVals[nDec++] = s.decodeMeanMs;
                    if (s.hostLatAvgMs >= 0.0) {
                        hostVals[nHost++] = s.hostLatAvgMs;
                    }
                    if (m_StreamFps > 0) {
                        const double pctSec =
                            (double)s.receivedFrames / (double)m_StreamFps * 100.0;
                        if (nPct == 0 || pctSec < recvPctMin) {
                            recvPctMin = pctSec;
                        }
                        recvPctSum += pctSec;
                        nPct++;
                    }
                }
                std::sort(decVals, decVals + nDec);
                std::sort(hostVals, hostVals + nHost);
                char hostBuf[48];
                if (nHost > 0) {
                    snprintf(hostBuf, sizeof(hostBuf), "p50=%.2f max=%.2f",
                             hostVals[nHost / 2], hostVals[nHost - 1]);
                }
                else {
                    snprintf(hostBuf, sizeof(hostBuf), "n/a");
                }
                char pctBuf[48];
                if (nPct > 0) {
                    snprintf(pctBuf, sizeof(pctBuf), "min=%.0f avg=%.0f",
                             recvPctMin, recvPctSum / nPct);
                }
                else {
                    snprintf(pctBuf, sizeof(pctBuf), "n/a");
                }
                // §LOGHYG-NET10：dups＝host 重送上一張的幀（header 沒帶處理延遲＝0）。
                // 這一窗沒有非 0 延遲、這個 host 也從沒報過 → n/a（舊 host／不報延遲的擷取路徑整場都是 0，
                // 不能拿來當重複幀）。unused＝client 自己丟掉的幀（Pacer 追不上時的主動捨棄）。
                char dupBuf[32];
                if (sumHostLat > 0 || m_HostLatReported) {
                    snprintf(dupBuf, sizeof(dupBuf), "%u", sumDup);
                }
                else {
                    snprintf(dupBuf, sizeof(dupBuf), "n/a");
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-NET10] secs=%d received=%u decoded=%u "
                            "networkDropped=%u decodeMeanMs p50=%.2f max=%.2f "
                            "hostLatencyAvgMs %s recvPct %s fmt=0x%x dups=%s unused=%u",
                            m_NetRingCount, sumRecv, sumDec, sumDrop,
                            nDec > 0 ? decVals[nDec / 2] : 0.0,
                            nDec > 0 ? decVals[nDec - 1] : 0.0,
                            hostBuf, pctBuf, m_VideoFormat, dupBuf, sumUnused);
                if (m_StreamFps > 0) {
                    // §LOGHYG-A3 — mode 標籤跟實際 FRUC 狀態走：FRUC 全關時
                    // isPassiveFrucMode()/effectiveFrucRatio() 是 stub 預設值
                    // （恆 ACTIVE/2x 假標籤），改印 mode=OFF ratio=1x。
                    const bool frucOn10 =
                        m_FrontendRenderer && m_FrontendRenderer->isFRUCActive();
                    const bool passive10 =
                        frucOn10 && m_FrontendRenderer->isPassiveFrucMode();
                    const int ratio10 =
                        frucOn10 ? m_FrontendRenderer->effectiveFrucRatio() : 1;
                    // §LOGHYG-RATIO10：recvPct 與上面的 NET10 同一個數，這一行只剩模式有用——
                    // 模式、倍率或主機幀率變了就印，沒變每 60 秒一次
                    const int key10 = m_StreamFps * 100 + ratio10 * 10 + (frucOn10 ? (passive10 ? 2 : 1) : 0);
                    if (key10 != m_Ratio10LastKey || ++m_Ratio10Skipped >= 6) {
                        m_Ratio10LastKey = key10;
                        m_Ratio10Skipped = 0;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-RATIO10] mode=%s ratio=%dx server_fps=%d "
                                    "recvPct %s",
                                    frucOn10 ? (passive10 ? "PASSIVE" : "ACTIVE")
                                             : "OFF",
                                    ratio10, m_StreamFps, pctBuf);
                    }
                }
            }
        }

        // VipleStream v1.4.152 §R2-β-2 + v1.4.153 §R2-γ-5: FRUC ratio passive
        // controller（telemetry 行改 §LOGHYG-NET10 的 10 秒彙總，controller
        // 邏輯照舊每秒跑）.
        // §FRUC-3X-HOSTFPS：三倍場次中途請主機改過幀率時，收到比例要照新的算
        if (const int tripleFps = FlatMv::tripleHostFps();
            tripleFps > 0 && !(m_FrontendRenderer && m_FrontendRenderer->isPassiveFrucMode())) {
            m_StreamFps = tripleFps;
        }
        if (m_StreamFps > 0) {
            const double recvRatio = (double)m_ActiveWndVideoStats.receivedFrames / (double)m_StreamFps;
            const double recvPct = recvRatio * 100.0;

            // 取 renderer 端 passive mode + 當前 ratio 給 adaptive 用.
            const bool passive = m_FrontendRenderer && m_FrontendRenderer->isPassiveFrucMode();
            const int  curRatio = m_FrontendRenderer ? m_FrontendRenderer->effectiveFrucRatio() : 2;

            if (passive) {
                // v1.4.170 §R2-θ — PASSIVE 重寫. metric 從 recv/server_fps
                // 改成 recv/display_Hz；升降 ratio 同時呼 LiRequestFpsChange
                // 讓 server fps == display_Hz / ratio. 配合的話 target_fps =
                // received × ratio == display_Hz 永遠對齊, GPU autotier 不會
                // 像 v1.4.167 那樣升 2x 就爆 T0 (target 360fps on 180Hz panel).
                //
                // Trigger 表 (新):
                //   recv ≥ 95% of display, 連 10s, ratio > 1 → 降 ratio + req server_fps↑
                //   recv < 80% of display, 連 3s,  ratio < 2 → 升 2x   + req server_fps=display/2
                //   recv < 40% of display, 連 3s,  ratio < 3 → 升 3x   + req server_fps=display/3
                //   cooldown 5s 內任何切換都跳過 (encoder reconfig 需 100-500ms).
                const int displayHz = m_FrontendRenderer
                                      ? m_FrontendRenderer->getRendererDisplayHz()
                                      : 0;
                // recv against display.  Fallback to recv/server_fps when
                // display Hz unknown (renderer doesn't expose it on some
                // platforms) — preserves v1.4.169 behaviour.
                const double recvPctOfDisplay = (displayHz > 0)
                    ? ((double)m_ActiveWndVideoStats.receivedFrames / (double)displayHz * 100.0)
                    : recvPct;  // legacy fallback

                if (recvPctOfDisplay >= 95.0) {
                    m_RecvAbove80Seconds++;
                    m_RecvBelow70Seconds = 0;
                    m_RecvBelow40Seconds = 0;
                } else {
                    m_RecvAbove80Seconds = 0;
                    if (recvPctOfDisplay < 80.0) m_RecvBelow70Seconds++; else m_RecvBelow70Seconds = 0;
                    if (recvPctOfDisplay < 40.0) m_RecvBelow40Seconds++; else m_RecvBelow40Seconds = 0;
                }

                // Cooldown tick — block all transitions until 0.
                if (m_FpsChangeCooldownSec > 0) {
                    m_FpsChangeCooldownSec--;
                }

                // v1.5.6 §R2-ι — 升 ratio 必須 gate by client struggling 訊號.
                // 之前 controller 只看 recv/display 比例 → 誤把「host 送來的幀率
                // 本來就比較低」當成 client 跟不上，亂升 3x.
                // 更正（2026-11-14）：這裡原本寫 host 有「畫面不動就自動降幀率」的
                // static-frame mode，實際上預設（minimum_fps_target = 0）沒有——
                // 一般 2D 擷取在畫面靜止時，host 每等滿一個幀間隔沒有新畫面就把上一張
                // 再編一次送出（Sunshine video.cpp 的 encode_run），收到的幀率約是
                // 串流幀率的八成（每張重複幀多花一次編碼時間；60 fps 實測約 49）。
                // 收到的幀率會明顯偏低的情況只有：host 把 minimum_fps_target 設成
                // 非 0、事件驅動的擷取（Linux portal，下限 1 fps）、或 host 的擷取／
                // 編碼跟不上。這些都不是 client 跟不上，所以下面的 gate 照舊成立.
                // 真正的 struggling signal 必須是 client GPU/CPU 真的跟不上.
                //
                // §R2-κ (v1.5.6) — 三訊號 OR, 避免單一訊號在某 decoder path 失準:
                //   [H] g_VkFrucChainMs > budget*0.70 — VkFruc chain GPU 跑不動
                //       [VkFruc 自己用 VkQueryPool 量, 在 Vulkan path 最準]
                //   [F] m_FramesIn - m_FramesOut >= 3 — decoder queue 累積
                //       [所有 decoder 通用. >=3 in-flight 代表 receive 跟不上 send]
                //   [legacy] decodeMeanMs > budget*0.60 — 原 d3d11va path 仍適用
                //       [但 Vulkan path 算出來 <1ms 是 timer 假象, 加 >1ms
                //        reliability gate 避免誤升]
                // 降 ratio 不 gate, 因為降 ratio 只在 client 真的跑得起 95%
                // display 時才觸發, 沒有誤降風險.
                const double frameBudgetMs = (displayHz > 0)
                                             ? (1000.0 / (double)displayHz)
                                             : 8.33;  // assume 120Hz fallback
                const double chainMsLocal   = g_VkFrucChainMs.load(std::memory_order_relaxed);
                const int    inFlightFrames = inFlightAtEntry;  // §PERF-1113：這段延到送完封包才跑，用進函式時的值
                const bool   decodeTimerReliable = decodeMeanMsLocal > 1.0;
                const bool   strugglingChain  = (chainMsLocal > frameBudgetMs * 0.70);
                const bool   strugglingQueue  = (inFlightFrames >= 3);
                const bool   strugglingDecode = (decodeTimerReliable &&
                                                 decodeMeanMsLocal > frameBudgetMs * 0.60);
                const bool   clientStruggling = strugglingChain || strugglingQueue || strugglingDecode;

                int newRatio = curRatio;
                if (m_FpsChangeCooldownSec == 0) {
                    if (m_RecvBelow40Seconds >= 3 && curRatio < 3 && clientStruggling) {
                        newRatio = 3;
                    } else if (m_RecvBelow70Seconds >= 3 && curRatio < 2 && clientStruggling) {
                        newRatio = 2;
                    } else if (m_RecvAbove80Seconds >= 10 && curRatio > 1) {
                        newRatio = curRatio - 1;
                    }
                }

                if (newRatio != curRatio && m_FrontendRenderer) {
                    // §R2-θ — request server to push display_Hz / newRatio so
                    // target_fps stays aligned with display refresh.
                    int targetServerFps = (displayHz > 0)
                        ? (displayHz / newRatio)
                        : m_StreamFps;
                    // Clamp to LiRequestFpsChange's 10-360 range.
                    if (targetServerFps < 10) targetServerFps = 10;
                    if (targetServerFps > 360) targetServerFps = 360;

                    if (displayHz > 0 && targetServerFps != m_StreamFps) {
                        LiRequestFpsChange(targetServerFps);
                        // Sync local m_StreamFps so subsequent overlay /
                        // legacy recvRatio calculations show the new value.
                        // Server's actual encoder reconfig is async; cooldown
                        // covers the ~100-500ms transient.
                        m_StreamFps = targetServerFps;
                    }
                    m_FrontendRenderer->setEffectiveFrucRatio(newRatio);
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-RATIO] PASSIVE switch %dx → %dx "
                                "(recv_of_display=%.0f%%, below40s=%d below70s=%d "
                                "above95s=%d, display_Hz=%d, req server_fps=%d, "
                                "target_fps=%d, budget=%.2fms struggling=%d "
                                "[chain=%.2f queue=%d decode=%.2f reliable=%d])",
                                curRatio, newRatio, recvPctOfDisplay,
                                m_RecvBelow40Seconds, m_RecvBelow70Seconds,
                                m_RecvAbove80Seconds,
                                displayHz, targetServerFps,
                                targetServerFps * newRatio,
                                frameBudgetMs,
                                clientStruggling ? 1 : 0,
                                chainMsLocal, inFlightFrames,
                                decodeMeanMsLocal,
                                decodeTimerReliable ? 1 : 0);
                    // Reset counters + arm cooldown.
                    m_RecvAbove80Seconds = m_RecvBelow70Seconds = m_RecvBelow40Seconds = 0;
                    m_FpsChangeCooldownSec = 5;
                }
            } else {
                // §LOGHYG-WARN — ACTIVE 低收警告改 60 秒滑動視窗：recv%<80
                // 的秒數 ≥ 42/60 (70%) 才觸發。舊制「連續 5 秒 streak」單一
                // 好秒就歸零，長期 60-70% 低收永遠不觸發；m_RatioWarnedOnce
                // 永久靜音改 300 秒冷卻。並依視窗內 networkDropped 分流根因
                // —— 丟包 ≈0 代表 server 根本沒產那麼多幀（遊戲效能不足或
                // 靜態畫面省流），切被動補幀救不了（clientStruggling gate 會
                // 擋），訊息不再誤導使用者去改設定。
                m_WarnWndRecv[m_WarnWndIdx] = m_ActiveWndVideoStats.receivedFrames;
                m_WarnWndDrop[m_WarnWndIdx] = m_ActiveWndVideoStats.networkDroppedFrames;
                m_WarnWndDup[m_WarnWndIdx] = m_ActiveWndVideoStats.hostRepeatFrames;
                // §LOWRECV-HOST：主機這時候怎麼說（舊主機、太舊的判定＝None，行為與以前相同）
                uint32_t hostVerdictAgeMs = 0;
                int hostNewFpsX10 = 0, hostSentFpsX10 = 0;
                const int hostVerdict = LiGetServerCaptureStatus(&hostVerdictAgeMs, &hostNewFpsX10, &hostSentFpsX10);
                m_WarnWndHost[m_WarnWndIdx] = LowRecv::fromVerdict(hostVerdict, hostVerdictAgeMs);
                m_WarnWndIdx = (m_WarnWndIdx + 1) % 60;
                if (m_WarnWndFill < 60) {
                    m_WarnWndFill++;
                }
                m_LowRecvWindowBits = ((m_LowRecvWindowBits << 1) |
                                       (recvRatio < 0.80 ? 1u : 0u)) &
                                      ((1ULL << 60) - 1);
                if (m_RatioWarnCooldownSec > 0) {
                    m_RatioWarnCooldownSec--;
                }

                int lowSecs = 0;
                for (uint64_t b = m_LowRecvWindowBits; b != 0; b >>= 1) {
                    lowSecs += (int)(b & 1u);
                }

                if (lowSecs >= 42 && m_RatioWarnCooldownSec == 0) {
                    uint64_t recvSum = 0, dropSum = 0, dupSum = 0;
                    for (int i = 0; i < m_WarnWndFill; i++) {
                        recvSum += m_WarnWndRecv[i];
                        dropSum += m_WarnWndDrop[i];
                        dupSum += m_WarnWndDup[i];
                    }
                    const int avgRecvFps = m_WarnWndFill > 0
                        ? (int)(recvSum / (uint64_t)m_WarnWndFill) : 0;
                    // 丟包 < 0.5% ⇒ 不是網路；再看主機的判定分「內容本來就更新慢」與 SERVER_LIMITED（§LOWRECV-HOST）
                    const LowRecv::Tally hostTally = LowRecv::tally(m_LowRecvWindowBits, m_WarnWndHost, m_WarnWndIdx);
                    const LowRecv::Cause cause = LowRecv::classify(recvSum, dropSum, hostTally);
                    const bool contentSlow = cause == LowRecv::Cause::ContentSlow;
                    const bool serverLimited = cause == LowRecv::Cause::ServerLimited;
                    // §LOGHYG-NET10：host 重送上一張的幀（header 沒帶延遲＝0）占收到的比例。
                    // -1＝這個 host 不報延遲、無法分辨；≥50% ⇒ 靜態畫面省流，不是主機跟不上。
                    const int dupPct = (serverLimited && m_HostLatReported && recvSum > 0)
                        ? (int)(dupSum * 100 / recvSum) : -1;
                    const bool mostlyRepeat = dupPct >= 50;

                    char warnMsg[512];
                    if (contentSlow) {
                        snprintf(warnMsg, sizeof(warnMsg),
                                 "主機上的畫面本身更新慢：近 60 秒 %d 秒低收但丟包≈0，實收 ~%d fps（設定 %d fps），"
                                 "主機最近回報新畫面 %.1f fps、送出 %.1f fps。不是主機跟不上，也不是網路問題。",
                                 lowSecs, avgRecvFps, m_StreamFps, hostNewFpsX10 / 10.0, hostSentFpsX10 / 10.0);
                    }
                    else if (serverLimited && mostlyRepeat) {
                        snprintf(warnMsg, sizeof(warnMsg),
                                 "主機實際輸出僅 ~%d fps（設定 %d fps）："
                                 "近 60 秒 %d 秒低收但丟包≈0，其中約 %d%% 是主機重送上一張"
                                 "（靜態畫面省流）。這是正常的省流行為，不是網路問題。",
                                 avgRecvFps, m_StreamFps, lowSecs, dupPct);
                    }
                    else if (serverLimited) {
                        // §LOGHYG-NET10：分辨不出重複幀時不下結論（舊 host 不報延遲），
                        // 文案保持中性——「主機跟不上」只是其中一種可能。
                        snprintf(warnMsg, sizeof(warnMsg),
                                 "主機實際輸出僅 ~%d fps（設定 %d fps）："
                                 "近 60 秒 %d 秒低收但丟包≈0，%s"
                                 "與網路無關，切被動補幀也救不了。",
                                 avgRecvFps, m_StreamFps, lowSecs,
                                 dupPct >= 0
                                     ? "可能是主機擷取／編碼跟不上或遊戲本身更新慢；"
                                     : "可能是靜態畫面省流、主機擷取／編碼跟不上，或遊戲本身更新慢；");
                    }
                    else {
                        snprintf(warnMsg, sizeof(warnMsg),
                                 "網路收幀不足：近 60 秒 %d 秒 recv<80%%"
                                 "（server %d fps、實收 ~%d fps、丟包 %llu）。"
                                 "建議切到「被動補幀」模式 (Settings → Vulkan "
                                 "FRUC) 讓 client 動態 ratio。",
                                 lowSecs, m_StreamFps, avgRecvFps,
                                 (unsigned long long)dropSum);
                    }
                    // host＝低收的那些秒裡，主機說內容慢／主機慢／正常的各幾秒（其餘＝沒有判定或太舊）
                    SDL_LogMessage(SDL_LOG_CATEGORY_APPLICATION,
                                   contentSlow ? SDL_LOG_PRIORITY_INFO : SDL_LOG_PRIORITY_WARN,
                                   "[VIPLE-RATIO-WARN] cause=%s host=content:%d,slow:%d,ok:%d/%d %s",
                                   LowRecv::causeName(cause),
                                   hostTally.contentSlow, hostTally.hostSlow, hostTally.healthy, hostTally.low,
                                   warnMsg);
                    // 畫面通知：借既有 status overlay（session.cpp:1905 同款
                    // 用法），顯示數秒後由下方倒數自動收掉。
                    // gate：尊重使用者的 connectionWarnings 偏好與 mouse
                    // emulation 佔用（同 clConnectionStatusUpdate 的兩道檢
                    // 查）；SERVER_LIMITED 屬環境常態（靜態畫面省流也會低
                    // 收），overlay 每 session 只跳一次，log 照冷卻節奏記。
                    // §LOGHYG-NET10：已判定是多數為 host 重送幀（靜態畫面省流）時只記 log，不提示使用者。
                    const bool overlayAllowed = Session::get() &&
                        Session::get()->shouldShowStatusOverlayWarning() &&
                        !mostlyRepeat && !contentSlow &&  // §LOWRECV-HOST：內容本來就更新慢，使用者沒有要處理的事
                        (!serverLimited || !m_RatioWarnSrvLtdOverlayShown);
                    if (overlayAllowed) {
                        if (serverLimited) {
                            m_RatioWarnSrvLtdOverlayShown = true;
                        }
                        snprintf(m_RatioWarnLastMsg, sizeof(m_RatioWarnLastMsg),
                                 "%s", warnMsg);
                        Session::get()->getOverlayManager().updateOverlayText(
                            Overlay::OverlayStatusUpdate, warnMsg);
                        Session::get()->getOverlayManager().setOverlayState(
                            Overlay::OverlayStatusUpdate, true);
                        m_RatioWarnOverlayHideSec = 8;
                    }
                    m_RatioWarnCooldownSec = 300;
                }
            }
        }

        // §LOGHYG-WARN — RATIO-WARN 畫面通知倒數；歸零收掉 status overlay
        // （OverlayManager 本身沒有自動消失計時器，借每秒 flip 當 tick）。
        // slot 共用：倒數期間別的功能（POOR 連線、gamepad mouse mode）可能
        // 已改寫同一 slot，文字不再是自己的就不收（getOverlayText 與寫入方
        // 有理論上的讀寫 race，此處僅做字串比對決定收不收，屬良性）。
        if (m_RatioWarnOverlayHideSec > 0 && --m_RatioWarnOverlayHideSec == 0) {
            // §REVIEW-1127 qt_stream #3：比對文字與收掉改在 slot 鎖裡一起做（原本兩步之間可能被別的寫入者插進來）
            if (Session::get()) {
                Session::get()->getOverlayManager().hideOverlayIfText(
                    Overlay::OverlayStatusUpdate, m_RatioWarnLastMsg);
            }
        }

        // §VR-HUD：給頭盔「串流狀態」面板的實收碼率、掉幀，以及 T56 判斷不順原因用的訊號
        if (isVrSession()) {
            const uint64_t nowStatsUs = LiGetMicroseconds();
            const double winSec = nowStatsUs > m_ActiveWndVideoStats.measurementStartUs
                                      ? static_cast<double>(nowStatsUs - m_ActiveWndVideoStats.measurementStartUs) / 1000000.0
                                      : 1.0;
            const double receivedFps =
                winSec > 0.2 ? static_cast<double>(m_ActiveWndVideoStats.receivedFrames) / winSec
                             : static_cast<double>(m_ActiveWndVideoStats.receivedFrames);
            // 只有這個 host 報過非 0 延遲（才知道 0 代表重送上一張）才算比例，否則不知道
            const double repeatRatio =
                m_HostLatReported && m_ActiveWndVideoStats.receivedFrames > 0
                    ? static_cast<double>(m_ActiveWndVideoStats.hostRepeatFrames) / static_cast<double>(m_ActiveWndVideoStats.receivedFrames)
                    : -1.0;
            xrstatus::live().publishDecoder(m_BwTracker.GetAverageMbps(), m_ActiveWndVideoStats.networkDroppedFrames,
                                            xrstatus::Live::steadyMs(), sec.hostLatAvgMs, receivedFps, repeatRatio);
        }

        // Update overlay stats if it's enabled
        // §VR-HUD：影像交給 XR 時效能浮層沒有畫面（XrRenderer 不畫 overlay），不要每秒白組那一長串文字
        bool overlayHasPicture = true;
#ifdef HAVE_XR_VIDEO
        overlayHasPicture = dynamic_cast<XrRenderer*>(m_FrontendRenderer) == nullptr;
#endif
        if (overlayHasPicture && Session::get()->getOverlayManager().isOverlayEnabled(Overlay::OverlayDebug)) {
            VIDEO_STATS lastTwoWndStats = {};
            addVideoStats(m_LastWndVideoStats, lastTwoWndStats);
            addVideoStats(m_ActiveWndVideoStats, lastTwoWndStats);

            stringifyVideoStats(lastTwoWndStats,
                                Session::get()->getOverlayManager().getOverlayText(Overlay::OverlayDebug),
                                Session::get()->getOverlayManager().getOverlayMaxTextLength());
            Session::get()->getOverlayManager().setOverlayTextUpdated(Overlay::OverlayDebug);
        }

        // Accumulate these values into the global stats
        addVideoStats(m_ActiveWndVideoStats, m_GlobalVideoStats);

        // §VIPLE-2D-PERF：在 ActiveWnd 清空前累計幀數與丟幀數，採樣 RTT 並在滿 10 秒時印出摘要
        if (!isVrSession()) {
            m_2DPerfFrames += m_ActiveWndVideoStats.receivedFrames;
            m_2DPerfNetDrop += m_ActiveWndVideoStats.networkDroppedFrames;
            m_2DPerfPacerDrop += m_ActiveWndVideoStats.pacerDroppedFrames;

            uint32_t rtt = 0, variance = 0;
            if (LiGetEstimatedRttInfo(&rtt, &variance) && rtt > 0) {
                recordRttSample((double)rtt);
            }

            const uint64_t nowUs = LiGetMicroseconds();
            if (m_2DPerfWindowStartUs == 0) {
                m_2DPerfWindowStartUs = nowUs;
            }
            else if (nowUs - m_2DPerfWindowStartUs >= 10000000ull) {
                log2DPerfSummary(nowUs);
            }
        }

        // Move this window into the last window slot and clear it for next window
        // §REVIEW-1215 SV-R069：不修——Pacer 的繪製／vsync 執行緒同時在無鎖累加這個結構（renderedFrames、totalRenderTimeUs、
        // totalPacerTimeUs、pacerDroppedFrames、frucInterpolatedFrames），翻頁瞬間落進來的那一筆可能被丟掉或晚一窗才清。
        // 後果只有浮層與 log 的數字偶爾差一筆，不影響解碼與繪製；要修得把這些欄位改成 Pacer 自己的 atomic 計數
        // （動到 pacer.h 與統計結構、每幀路徑多數個 atomic 運算），代價大於好處
        SDL_memcpy(&m_LastWndVideoStats, &m_ActiveWndVideoStats, sizeof(m_ActiveWndVideoStats));
        SDL_zero(m_ActiveWndVideoStats);
        m_ActiveWndVideoStats.measurementStartUs = LiGetMicroseconds();
    });

    if (du->frameHostProcessingLatency != 0) {
        if (!isVrSession()) {
            recordHostSample((double)du->frameHostProcessingLatency / 10.0);
        }
        m_HostLatReported = true;  // §LOGHYG-NET10：這個 host 會報延遲，「0」才可信地代表重送幀
        if (m_ActiveWndVideoStats.minHostProcessingLatency != 0) {
            m_ActiveWndVideoStats.minHostProcessingLatency = qMin(m_ActiveWndVideoStats.minHostProcessingLatency, du->frameHostProcessingLatency);
        }
        else {
            m_ActiveWndVideoStats.minHostProcessingLatency = du->frameHostProcessingLatency;
        }
        m_ActiveWndVideoStats.framesWithHostProcessingLatency += 1;
    }
    else {
        // §LOGHYG-NET10：host 重送上一張時不帶 frame_timestamp，header 的處理延遲就是 0
        // （Sunshine stream.cpp 的 frame_is_dupe）。等 host 至少報過一次非 0 才把它當重複幀。
        m_ActiveWndVideoStats.hostRepeatFrames++;
    }
    m_ActiveWndVideoStats.maxHostProcessingLatency = qMax(m_ActiveWndVideoStats.maxHostProcessingLatency, du->frameHostProcessingLatency);
    m_ActiveWndVideoStats.totalHostProcessingLatency += du->frameHostProcessingLatency;

    m_ActiveWndVideoStats.receivedFrames++;
    m_ActiveWndVideoStats.totalFrames++;

    if (m_PyroWaveBridge) {
        // §REVIEW-1127 qt_stream #1：PyroWave 原本繞過下面的 fullLength 檢查，bridge 直接拿去 reserve。
        // 每幀都是 intra 幀，異常幀丟掉就好，不要 IDR（同 bridge 裡 push 失敗的處理）。
        if (du->fullLength < 0 || du->fullLength > kMaxPacketBufferBytes) {
            return DR_OK;
        }
        if (m_VrTracker) {
            m_VrTracker->onSubmit(du);
        }
        m_ActiveWndVideoStats.totalReassemblyTimeUs += (du->enqueueTimeUs - du->receiveTimeUs);

        AVFrame* decodedFrame = av_frame_alloc();
        if (!decodedFrame) {
            return DR_OK;
        }
        // §REVIEW-1213 H11：PyroWave 的 Vulkan submit 可能卡在 GPU 上，跟 avcodec_send_packet 一樣納入放生協定
        // （放生時 reset() 一律留著 bridge 不刪）
        decEnterBlocking();
        int status = m_PyroWaveBridge->submitDecodeUnit(du, decodedFrame);
        decLeaveBlocking();
        if (status != DR_OK || decodedFrame->data[0] == nullptr) {
            av_frame_free(&decodedFrame);
            return status;
        }
        if (m_VrTracker) {
            decodedFrame->pts = du->frameNumber;
        }
        m_PyroWaveFrameQueue.enqueue(decodedFrame);
        m_FrameInfoQueue.enqueue(*du);
        m_FramesIn++;
        return DR_OK;
    }

    // §REVIEW-1119：fullLength 與下面的加法都是有號 int。負值、或接近 INT_MAX 時再加 25%，
    // 會溢位成很小的數，pool 只配 1MB，後面的 memcpy 寫穿。
    if (du->fullLength < 0) {
        return DR_NEED_IDR;
    }
    int64_t required64 = du->fullLength;
    if (du->frameType == FRAME_TYPE_IDR) {
        // Add some extra space in case we need to do an SPS fixup
        // §REVIEW-1111（第二輪）：每個 SPS 各留一份。原本整幀只留一份，而每個 SPS 修正後都可能變長；
        // host 在一個 IDR 裡放好幾個 SPS 時，寫入會超過預留的空間（寫到緩衝區外面）。
        int spsCount = 0;
        for (PLENTRY e = du->bufferList; e != nullptr; e = e->next) {
            if (e->bufferType == BUFFER_TYPE_SPS) {
                spsCount++;
            }
        }
        required64 += (int64_t)MAX_SPS_EXTRA_SIZE * (spsCount > 0 ? spsCount : 1);
    }
    else if (m_NeedsSpsFixup) {
        // §REVIEW-1119：writeBuffer 不看是不是 IDR。P 幀後面若夾了 SPS，修正後一樣會變長，
        // 只在 IDR 預留的話，寫入會超過 pool。
        int spsCount = 0;
        for (PLENTRY e = du->bufferList; e != nullptr; e = e->next) {
            if (e->bufferType == BUFFER_TYPE_SPS && e->length >= 5) {
                spsCount++;
            }
        }
        required64 += (int64_t)MAX_SPS_EXTRA_SIZE * spsCount;
    }

    // Ensure the decoder buffer is large enough
    // §PERF-1113：從 pool 拿一塊有參照計數的緩衝區直接組封包。原本組在自己的 QByteArray、m_Pkt->buf 是空的，
    // avcodec_send_packet 內部的 av_packet_ref 因此每幀配置一塊同樣大小的記憶體再整包複製一次。
    // pool 的每一塊一樣大（起始 1 MB，與原本的緩衝區相同）；遇到更大的幀就換一個更大的 pool，
    // 舊 pool 等還在外面的緩衝區歸還後自己釋放
    const int64_t needed64 = required64 + AV_INPUT_BUFFER_PADDING_SIZE;
    // av_buffer_pool_init 的大小是 int。needed + 25% 溢位就不要配。
    // §REVIEW-1119：只擋有號溢位的話，單幀仍可到約 1.7GB。pool 被拉上去之後，
    // av_buffer_pool_get 失敗也不會縮回來，後面的正常幀一直向同一塊要不到的大小要緩衝區。
    // §REVIEW-1127 qt_stream #1：上限改用檔案層級的 kMaxPacketBufferBytes（PyroWave 分支共用）
    if (needed64 <= 0 || needed64 > kMaxPacketBufferBytes ||
            needed64 > 0x7fffffffLL - needed64 / 4) {
        return DR_NEED_IDR;
    }
    const int neededBufferSize = (int)needed64;
    if (m_PktBufPool == nullptr || neededBufferSize > m_PktBufPoolSize) {
        av_buffer_pool_uninit(&m_PktBufPool);
        m_PktBufPoolSize = qMax(neededBufferSize + neededBufferSize / 4, 1024 * 1024);
        m_PktBufPool = av_buffer_pool_init(m_PktBufPoolSize, nullptr);
    }
    av_buffer_unref(&m_Pkt->buf);  // 正常是空的（上一次送完就放了），保險
    m_Pkt->buf = m_PktBufPool != nullptr ? av_buffer_pool_get(m_PktBufPool) : nullptr;
    if (m_Pkt->buf == nullptr) {
        // 配置失敗：這一張沒有送進解碼器，比照送封包失敗要一張 IDR。
        // §REVIEW-1119：拆掉這顆 pool 並把大小歸零，下一張才會按自己的尺寸重建。
        av_buffer_pool_uninit(&m_PktBufPool);
        m_PktBufPoolSize = 0;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Failed to allocate a %d byte packet buffer (frame %d)", neededBufferSize, du->frameNumber);
        m_Pkt->data = nullptr;
        m_Pkt->size = 0;
        return DR_NEED_IDR;
    }

    int offset = 0;
    while (entry != nullptr && offset >= 0) {
        writeBuffer(entry, offset);
        entry = entry->next;
    }
    if (offset < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Rejecting frame %d: bitstream does not fit in the %d byte packet buffer",
                    du->frameNumber, m_PktBufPoolSize);
        av_buffer_unref(&m_Pkt->buf);
        m_Pkt->data = nullptr;
        m_Pkt->size = 0;
        return DR_NEED_IDR;
    }

    // FFmpeg 要求封包後面 AV_INPUT_BUFFER_PADDING_SIZE 個位元組是 0（SIMD 解析器會讀過頭）；
    // pool 給的記憶體沒有清零，那裡是堆積殘值（opt B050）
    memset(&m_Pkt->buf->data[offset], 0, AV_INPUT_BUFFER_PADDING_SIZE);
    m_Pkt->data = m_Pkt->buf->data;
    m_Pkt->size = offset;

    // §FLAT-FRUC-SRV（2026-12-01）：協商了 server 協力補幀時，AU 尾端有一個向量 SEI：剝掉（不送進解碼器）、解碼後存起來給繪製端。
    // 沒協商時 FlatMv::expected() 是 false，只多一次 relaxed load。雙眼封裝開頭不是純 OBU/NAL，防禦性排除 m_VrDual。
    if (FlatMv::expected() && !m_TestOnly && !m_VrDual) {
        // §REVIEW-1203（LOGFIX-H）：收幀間隔用網路端組好的時間（enqueueTimeUs；沒有時 receiveTimeUs）
        const uint64_t arrivalUs = du->enqueueTimeUs != 0 ? du->enqueueTimeUs : du->receiveTimeUs;
        const int newLen = FlatMv::stripAccessUnit(m_Pkt->data, m_Pkt->size, (uint32_t)du->frameNumber, du->rtpTimestamp,
                                                   arrivalUs);
        if (newLen != m_Pkt->size && newLen > 0) {
            m_Pkt->size = newLen;
            memset(&m_Pkt->buf->data[newLen], 0, AV_INPUT_BUFFER_PADDING_SIZE);
        }
    }

    if (du->frameType == FRAME_TYPE_IDR) {
        m_Pkt->flags = AV_PKT_FLAG_KEY;
    }
    else {
        m_Pkt->flags = 0;
    }

    // §SF-PROBE（M2a）：`stream --dump-bitstream` 錄下 decoder 實際收到的完整 AU（已含
    // SPS 修正），在 native decode 攔截與 avcodec_send_packet 之前。關閉時只多一次 relaxed
    // atomic load（不變式 5）。submitDecodeUnit 只在串流 decoder 的 decoder 執行緒跑；
    // test decoder 的測試幀在 completeInitialization() 直接送 avcodec，不經過這裡，
    // !m_TestOnly 只是保險。
    if (BitstreamDump::isEnabled() && !m_TestOnly) {
        if (m_VrDual && (m_VideoFormat & VIDEO_FORMAT_MASK_AV1)) {
            // §VR-DUAL-AV1：AV1 雙眼封裝開頭是 12 B "VDA1" 前綴而非 OBU；IVF 檔頭已是單眼尺寸，只寫剝除前綴後的左眼純 OBU
            VrDualEye::Parts dumpParts;
            if (VrDualEye::splitAv1(m_Pkt->data, (uint32_t)m_Pkt->size, &dumpParts)) {
                BitstreamDump::writeAccessUnit(m_Pkt->data + dumpParts.leftOff, (int)dumpParts.leftLen, m_VideoFormat,
                                               m_OriginalVideoWidth, m_OriginalVideoHeight,
                                               (uint32_t)du->frameNumber, du->rtpTimestamp);
            }
        }
        else {
            BitstreamDump::writeAccessUnit(m_Pkt->data, m_Pkt->size, m_VideoFormat,
                                           m_OriginalVideoWidth, m_OriginalVideoHeight,
                                           (uint32_t)du->frameNumber, du->rtpTimestamp);
        }
    }

    // §VR：pts 帶 frameNumber，解出來後用它查 0x81 metadata（不靠 FIFO）
    // §REVIEW-1203 #21：平面串流也帶。以前只有 VR 設，平面場次解出來的 frame->pts 一律是
    // AV_NOPTS_VALUE，§REVIEW-1119 的 FIFO 對齊永遠不觸發：解碼器吞掉一張之後，之後每一張都配到
    // 前一張 AU 的資訊，§FLAT-FRUC-SRV 的向量（以 rtpTimestamp 為 key）也一路錯一張。
    // 解碼器沒原樣帶回 pts 時對齊碼本來就不動；對齊之後 frame->pts 仍會被改寫成 rtpTimestamp，下游不受影響。
    m_Pkt->pts = du->frameNumber;
    if (m_VrTracker) {
        m_VrTracker->onSubmit(du);
        NetBench::Collector::get().addBytes(static_cast<uint32_t>(du->fullLength));  // §VR-NETBENCH：收包碼率（不是網路測試時不做事）
        // §VR-AV1-LOSS：恢復點＝IDR，或 intra refresh 波的最後一張。它送進 decoder 之後連續好幾張都沒有輸出＝沒有恢復
        {
            uint32_t lossFirst = 0, lossLast = 0;
            const bool recoveryPoint = du->frameType == FRAME_TYPE_IDR ||
                                       (du->vrMeta.present && (du->vrMeta.vrFlags & VIPLE_VR_FF_REFRESH_DONE) != 0);
            // 先取結果再呼叫（引數的求值順序沒有規定，見 vrPairDecodedFrame 的同一處）
            const VrDecodeVerify::Action verifyAction =
                m_VrVerify.onSubmit((uint32_t)du->frameNumber, recoveryPoint, &lossFirst, &lossLast);
            vrApplyVerifyAction(verifyAction, lossFirst, lossLast, "no output after the recovery point");
            // §VR-LOSS-HOLD-SHOW：幀號跳號＝中間那張沒進解碼器，之後解出來的先不顯示
            m_VrLossHold.onSubmit((uint32_t)du->frameNumber, du->frameType == FRAME_TYPE_IDR,
                                  du->vrMeta.present && (du->vrMeta.vrFlags & VIPLE_VR_FF_REFRESH_DONE) != 0,
                                  LiGetMicroseconds());
        }
    }

    m_ActiveWndVideoStats.totalReassemblyTimeUs += (du->enqueueTimeUs - du->receiveTimeUs);

    // §J.3.e.2.i.8 — VipleStream native VK_KHR_video_decode intercept.
    // 當 renderer 自己跑 decode (acceptsNativeDecode() == true) 就把 raw NAL
    // bytes 交給它，跳過 FFmpeg avcodec_send_packet.  目前只有
    // VkFrucRenderer (Phase 1.x ready) 走此路徑.
    //
    // m_BackendRenderer 跟 m_FrontendRenderer 多半是同一個 (D3D11VA、VkFruc
    // 等都是 backend=frontend).  這裡查 backend 才是真正在 decode 的那位.
    // §J.3.e.2.i.8 Phase 1.5 — native decode drives Pacer with a SYNTHETIC AVFrame.
    //
    // 流程:
    //   1. submitNativeDecodeUnit(NAL bytes) → parser → submitDecodeFrame →
    //      vkCmdDecodeVideoKHR + DPB→m_SwUploadImage copy on decode queue
    //   2. Allocate AVFrame stub with width/height/pts/format only (no data[]).
    //      VkFrucRenderer::renderFrameSw checks useNativeDecode (m_NewestDecodedSlot
    //      >= 0) and skips data[] access — samples m_SwUploadImage instead.
    //   3. m_Pacer->submitFrame(synth) → vsync thread pacing → SDL_USEREVENT
    //      (SDL_CODE_FRAME_READY) → main thread → renderFrame(synth).
    //
    // VIPLE_VKFRUC_NATIVE_DECODE_PARALLEL=1 (legacy debug) keeps FFmpeg also
    // decoding for direct comparison; default 0 = pure native (Phase 1.5).
    //
    // §J.3.e.2.i.8 Phase 1.7e (v1.3.302+) — ONLY mode env var rename.
    //
    // Old name `VIPLE_VKFRUC_NATIVE_DECODE_ONLY` is **disabled** (treated as
    // not set even if user has it `setx`'d).  Phase 1.7 series (1.7a–1.7d)
    // exhausted every reasonable client-side fix for the 24-78s NVDEC
    // device-lost in ONLY mode and none stuck — this is a NV driver 596.36
    // bug in the Vulkan video decode → NVDEC engine path that we can't
    // route around from the application layer.  See:
    //   - tools/aftermath_decode/DIAGNOSIS-1777691647.md  (root cause)
    //   - git log v1.3.298 .. v1.3.301                    (attempted fixes)
    //
    // To opt in for further driver / sync diagnosis, set the new name
    // `VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS=1`.  Renaming forces
    // anyone with the old `setx` value to make a deliberate choice rather
    // than silently flipping into a known-broken path on next launch.
    static const bool s_nativeDecodeOnly =
        qEnvironmentVariableIntValue("VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS") != 0;
    static std::once_flag s_onlyModeWarnOnce;
    if (s_nativeDecodeOnly) {
        std::call_once(s_onlyModeWarnOnce, []() {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VKFRUC] §J.3.e.2.i.8 Phase 1.7e — ONLY mode "
                        "DANGEROUS opt-in via VIPLE_VKFRUC_NATIVE_DECODE_ONLY_DANGEROUS=1; "
                        "expect NVDEC device-lost within seconds on NV driver 596.36 "
                        "(see tools/aftermath_decode/DIAGNOSIS notes). PARALLEL mode "
                        "(default, env unset) is the supported path.");
        });
    }
    if (!m_VrDual && m_BackendRenderer && m_BackendRenderer->acceptsNativeDecode()) {
        m_BackendRenderer->submitNativeDecodeUnit(
            reinterpret_cast<const uint8_t*>(m_Pkt->data), (size_t)m_Pkt->size);
        if (s_nativeDecodeOnly) {
            // §J.3.e.2.i.8 Phase 1.5 (experimental) — synthesize AVFrame to drive Pacer.
            AVFrame* synth = av_frame_alloc();
            if (synth) {
                synth->width  = m_VideoDecoderCtx ? m_VideoDecoderCtx->width  : 1920;
                synth->height = m_VideoDecoderCtx ? m_VideoDecoderCtx->height : 1080;
                synth->format = AV_PIX_FMT_NV12;
                synth->pts    = (int64_t)du->enqueueTimeUs;
                decEnterPacer();  // §REVIEW-1213 H11
                m_Pacer->submitFrame(synth);
                decLeavePacer();
            }
            // §PERF-1113：這條路不送 avcodec，自己的參照在這裡放掉
            av_buffer_unref(&m_Pkt->buf);
            m_Pkt->data = nullptr;
            m_Pkt->size = 0;
            m_FrameInfoQueue.enqueue(*du);
            m_FramesIn++;
            return DR_OK;
        }
        // Parallel (default): fall through to also call avcodec_send_packet →
        // ffmpeg produces AVFrames → renderFrame fires → renderFrameSw uses
        // the newest decoded slot from our native pipeline (m_SwUploadImage
        // populated by decode-queue cmd buffer).
    }

    if (m_VrDual) {
        err = vrDualSend(du);
        if (err == AVERROR_EXIT) {
            // 右眼的參數集變了，已經要求重建解碼器（同 §SF-PARAMSETS）：這一幀不算，等 IDR
            av_buffer_unref(&m_Pkt->buf);
            m_Pkt->data = nullptr;
            m_Pkt->size = 0;
            return DR_NEED_IDR;
        }
    }
    else {
        decEnterBlocking();  // §REVIEW-1119
        err = avcodec_send_packet(m_VideoDecoderCtx, m_Pkt);
        decLeaveBlocking();  // §DEC-ABANDON
    }
    // §PERF-1113：FFmpeg 已經自己加了參照（或失敗了沒有收），放掉我們這一份，緩衝區用完才會回 pool
    av_buffer_unref(&m_Pkt->buf);
    m_Pkt->data = nullptr;
    m_Pkt->size = 0;
    if (err < 0) {
        char errorstring[512];
        av_strerror(err, errorstring, sizeof(errorstring));
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "avcodec_send_packet() failed: %s (frame %d)",
                    errorstring,
                    du->frameNumber);

        if (err == AVERROR(ENOMEM)) {
            noteHardwareDecodeEnomem(du->frameNumber);  // §DEC-NOMEM
        }

        // §REVIEW-1223 U1（上游 127e1d24、cb36b6ad）：不修——上游在送出失敗後立刻清空解碼器。這裡清空會同時動到送出／取出的帳、
        // 等待中幀的時間表、VR 的逐幀追蹤與卡住判定，各種硬體解碼器的清空行為也不同；下面連續失敗就重建解碼器，已經會恢復
        // If we've failed a bunch of decodes in a row, the decoder/renderer is
        // clearly unhealthy, so let's generate a synthetic reset event to trigger
        // the event loop to destroy and recreate the decoder.
        // §DEC-NOMEM：門檻會在計數途中從 20 降到 3，用 == 會跳過。
        // >= 之後每一次失敗都成立，exchange 只讓這個實例推一次重置事件。
        ++m_ConsecutiveFailedDecodes;
        const int resetThreshold = failedDecodesResetThreshold();
        if (m_ConsecutiveFailedDecodes >= resetThreshold &&
                !m_ConsistentFailureReset.exchange(true)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Resetting decoder due to consistent failure");
            if (resetThreshold < FAILED_DECODES_RESET_THRESHOLD) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-DEC-NOMEM] early reset after %d failed decodes (no frame decoded yet)",
                            m_ConsecutiveFailedDecodes);
            }

            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);

            // Don't consume any additional data
            SDL_AtomicSet(&m_DecoderThreadShouldQuit, 1);
        }

        // §VR：recovery=intra 改送 LOSS，後續幀照常解碼（由 intra refresh 自癒）
        if (vrHandleDecodeError(du->frameNumber)) {
            return DR_OK;
        }

        return DR_NEED_IDR;
    }

    m_FrameInfoQueue.enqueue(*du);

    m_FramesIn++;
    // §VR-AV1-LOSS：輸出核對要求停送到 IDR（vrApplyVerifyAction）。這一幀已經送進去了，照常記帳；
    // 回 DR_NEED_IDR 讓 common-c 從下一幀起丟掉、等 IDR
    if (m_VrNeedIdr) {
        m_VrNeedIdr = false;
        return DR_NEED_IDR;
    }
    return DR_OK;
}

void FFmpegVideoDecoder::renderFrameOnMainThread()
{
    m_Pacer->renderOnMainThread();
}

