// VipleStream 2.0 §VR M3a X1 — XrContext 實作。設計見 xrcontext.h。

#include "xrcontext.h"
#include "toastimage.h"
#include "xrstatuspanel.h"  // §VR-HUD：.shot 的合成圖
#include "xrhotkeyspanel.h"
#include "backend/sfenv.h"  // §XR-HMD-WAIT：isSteamFrame()
#include "xrdesktopscreen.h"
#include "xrphase.h"  // §VR-XRLOOP：相位換算、延遲鏈（header-only）
#include "xrmtpsplit.h"  // §VR-MTP-SPLIT：MTP 的五段拆解（header-only）
#include "xrposeguard.h"  // §REVIEW-1213 H26：頭部姿態有效性（header-only）
#include "xrkbdrag.h"  // §XR-KBD-DRAG：VR 介面與桌面串流的鍵盤用白條拖動（header-only）
#include "xrdevknobs.h"  // §VR-FOVEA-REPROJ：圖層的做法（header-only，不依賴 OpenXR）
#include "xrsynthguard.h"  // §VR-SYNTH-RACE：補幀時送出前又多一次 release 的補救規則（header-only）
#include <Limelight.h>  // M4a R2：VIPLE_VR_TRACKING（sampleControllers）
#include "streaming/vr/vrtracking.h"  // M4a R3：VrSampleHistory（MTP）
#include "streaming/vr/vrframemeta.h"  // 2026-10-05：VrDecodeTiming（CLIENT_TIMING decode 欄位）
#include "streaming/vr/vrnetbench.h"  // §VR-NETBENCH
#include "streaming/vr/vrdualeye.h"   // VrDualEye::active()：這一場是不是一幀兩張影像（一卡一眼）
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include "backend/xrappkeyenv.h"  // §XR-APPKEY：main() 換 SteamVR app key 的結果（log 與逾時警告）
#endif

#ifdef HAVE_XR_VIDEO
#include "xrvideo.h"
#include <libplacebo/vulkan.h>
#endif

#include <QCoreApplication>
#include <QGuiApplication>
#include <QPainter>
#include <QPainterPath>
#include <QJsonArray>
#include <QtGlobal>
#ifdef Q_OS_ANDROID
#include <QJniEnvironment>
#include <QJniObject>
#include <QtCore/qcoreapplication_platform.h>
#endif

#include <SDL.h>

#include <algorithm>
#include <memory>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#if defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>  // §PERF-1113：PR_SET_TIMERSLACK（frame thread 的定時等待）
#endif

namespace {

// §XR-KBD-DRAG：VR 介面與桌面串流的鍵盤被拖到哪（相對螢幕擺放那一刻的頭部）。放在行程層級：介面每次交出再拿回 XR 都重建
// XrContext，位置要留著；重置視角才清掉。只有 frame thread 碰，而且同一個時間只有一個 XrContext 在跑
xrkbdrag::Placement s_FlatKbPlace;

// §XR-OWNER：已放生執行緒的 XrContext 數（整個行程共用，只增不減）。bringUp() 看到它 >0 就拒絕新場次，
// main() 離開時也靠它跳過一般收尾，避免還有執行緒卡在 runtime／驅動裡時去拆 Qt、SDL 或跑驅動的 DllMain。
std::atomic<uint32_t> s_XrDetachedContexts{0};

const char* const kExtVulkan2 = "XR_KHR_vulkan_enable2";
const char* const kExtVulkan1 = "XR_KHR_vulkan_enable";
const char* const kExtRefresh = "XR_FB_display_refresh_rate";
const char* const kExtCylinder = "XR_KHR_composition_layer_cylinder";
const char* const kExtLocalFloor = "XR_EXT_local_floor";
// X4：Steam Frame 控制器（1.1.59 registry 未收錄；SteamVR 2.17.10 提供）
const char* const kExtFrameController = "XR_VALVE_frame_controller_interaction";
// M4a R1：XrTime ↔ client 單調時鐘（tracking thread 模式）
const char* const kExtTimespec = "XR_KHR_convert_timespec_time";
const char* const kExtQpc = "XR_KHR_win32_convert_performance_counter_time";
const char* const kExtEyeGaze = "XR_EXT_eye_gaze_interaction";
#ifdef Q_OS_ANDROID
const char* const kExtAndroidCreateInstance = "XR_KHR_android_create_instance";
const char* const kExtTouchControllerPlus = "XR_META_touch_controller_plus";
// §VIPLE-QUEST-P3：Quest 的「有沒有戴」事件（XR_EXT_user_presence）。沒有這個擴充時用 session state／view flags 推測
const char* const kExtUserPresence = "XR_EXT_user_presence";

// XR loader 初始化只做一次（整個行程留著 Application context global ref）
std::mutex g_XrAndroidLoaderMu;
bool g_XrAndroidLoaderReady = false;
jobject g_XrAndroidLoaderAppCtx = nullptr;

jobject getAndroidApplicationContext(JavaVM* vm, jobject activity, QString* error)
{
    if (g_XrAndroidLoaderAppCtx != nullptr) {
        return g_XrAndroidLoaderAppCtx;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint envRc = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envRc == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            if (error) *error = QStringLiteral("AttachCurrentThread failed while reading application context");
            return nullptr;
        }
        attached = true;
    }
    else if (envRc != JNI_OK || env == nullptr) {
        if (error) *error = QStringLiteral("GetEnv failed while reading application context");
        return nullptr;
    }
    jobject global = nullptr;
    if (jclass cls = env->GetObjectClass(activity)) {
        jmethodID mid = env->GetMethodID(cls, "getApplicationContext", "()Landroid/content/Context;");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            mid = nullptr;
        }
        if (mid != nullptr) {
            jobject local = env->CallObjectMethod(activity, mid);
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                local = nullptr;
            }
            if (local != nullptr) {
                global = env->NewGlobalRef(local);
                env->DeleteLocalRef(local);
            }
        }
        env->DeleteLocalRef(cls);
    }
    else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
    if (global == nullptr) {
        if (error) *error = QStringLiteral("activity.getApplicationContext failed");
        return nullptr;
    }
    g_XrAndroidLoaderAppCtx = global;
    return global;
}
#endif
// XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR（1.1 核心／XR_EXT_local_floor 同值）；舊標頭沒有這個列舉值
const XrReferenceSpaceType kRefSpaceLocalFloor = static_cast<XrReferenceSpaceType>(1000426000);
// §VR-GAZE-FOVEA：XrEyeGazeSampleTimeEXT 的同佈局版本（XR_EXT_eye_gaze_interaction）。用自己的名字：新標頭已有同名型別，
// 舊標頭（Windows 建置）沒有；兩邊都能編
struct VipleEyeGazeSampleTime {
    XrStructureType type;
    void* next;
    XrTime time;
};
// §REVIEW-1215 SV-R072：不修——這個值其實是 XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR，XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT
// 是 1000030001，所以 runtime 現在不會填 sample time（sampleAgeMs 恆為 0、VIPLE_VR_GAZE_F_SAMPLE_TIME 不設）。改對之後 host
// 會第一次收到真實的樣本年齡，「年齡 < 250 ms 才採用」的門檻開始生效：年齡是用預測顯示時間減出來的，runtime 給的時間
// 偏舊或基準不一致時注視點會整場被關掉。要在有眼動追蹤的頭盔上看過 m_GazeStats 的年齡分布再改，手邊沒有機器
const XrStructureType kXrTypeEyeGazeSampleTime = static_cast<XrStructureType>(1000031001);  // XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT
// 自訂函式指標型別：避免為了 XR_USE_TIMESPEC／XR_USE_PLATFORM_WIN32 在標頭拉進 <time.h>／<windows.h>
typedef XrResult(XRAPI_PTR* PfnConvTimespec)(XrInstance, const struct timespec*, XrTime*);
typedef XrResult(XRAPI_PTR* PfnConvQpc)(XrInstance, const void* /* LARGE_INTEGER* */, XrTime*);

template <typename T>
T xrStruct(XrStructureType type)
{
    T s;
    std::memset(&s, 0, sizeof(s));
    s.type = type;
    return s;
}

template <typename T>
T vkStruct(VkStructureType type)
{
    T s;
    std::memset(&s, 0, sizeof(s));
    s.sType = type;
    return s;
}

template <typename PFN>
PFN xrProc(XrInstance instance, const char* name)
{
    PFN_xrVoidFunction fn = nullptr;
    if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &fn))) {
        return nullptr;
    }
    return reinterpret_cast<PFN>(fn);
}

QString xrResultStr(XrInstance instance, XrResult r)
{
    if (instance != XR_NULL_HANDLE) {
        char buf[XR_MAX_RESULT_STRING_SIZE] = {};
        if (XR_SUCCEEDED(xrResultToString(instance, r, buf))) {
            return QString::fromLatin1(buf);
        }
    }
    return QStringLiteral("XrResult(%1)").arg(static_cast<int>(r));
}

uint32_t vkApiFromXr(XrVersion v)
{
    const uint32_t major = static_cast<uint32_t>(XR_VERSION_MAJOR(v));
    const uint32_t minor = static_cast<uint32_t>(XR_VERSION_MINOR(v));
    return VK_MAKE_API_VERSION(0, major, minor, 0);
}

uint64_t steadyNowNs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count());
}

double radToDeg(float r)
{
    return static_cast<double>(r) * 180.0 / 3.14159265358979323846;
}

// §VR M3a X2：Vulkan feature 結構除了 sType／pNext 表頭之外全是 VkBool32。依 sType 對齊後逐欄位
// 合併「want（libplacebo 的 required／recommended）∩ supported」到 enable，不必逐一列舉欄位名。
struct FeatureSlot {
    VkStructureType type;
    VkBaseOutStructure* enable;
    const VkBaseOutStructure* supported;
    size_t size;
};

void mergeFeatureChain(const VkBaseInStructure* want, FeatureSlot* featSlots, int featSlotCount, int* missingRequired)
{
    // pNext 對齊到 8：x64 上表頭是 16 bytes（不是 4+8）
    const size_t header = offsetof(VkBaseOutStructure, pNext) + sizeof(void*);
    for (const VkBaseInStructure* w = want; w != nullptr; w = w->pNext) {
        for (int i = 0; i < featSlotCount; i++) {
            if (featSlots[i].type != w->sType) {
                continue;
            }
            // VkPhysicalDeviceFeatures2 的 features 成員也全是 VkBool32，同樣處理
            const size_t count = (featSlots[i].size - header) / sizeof(VkBool32);
            auto wantB = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(w) + header);
            auto supB = reinterpret_cast<const VkBool32*>(reinterpret_cast<const char*>(featSlots[i].supported) + header);
            auto enB = reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(featSlots[i].enable) + header);
            for (size_t f = 0; f < count; f++) {
                if (wantB[f]) {
                    if (supB[f]) {
                        enB[f] = VK_TRUE;
                    }
                    else if (missingRequired) {
                        (*missingRequired)++;
                    }
                }
            }
        }
    }
}

}  // namespace

// ── Vulkan 函式表（instance／device 建立後填入）──
struct XrContextVk {
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkGetDeviceQueue GetDeviceQueue = nullptr;
    PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdClearColorImage CmdClearColorImage = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkCreateFence CreateFence = nullptr;
    PFN_vkDestroyFence DestroyFence = nullptr;
    PFN_vkWaitForFences WaitForFences = nullptr;
    PFN_vkWaitSemaphores WaitSemaphores = nullptr;  // M4a 收尾：有上限的 GPU 等待（1.2 core 或 KHR）
    PFN_vkResetFences ResetFences = nullptr;
    // 虛擬鍵盤貼圖上傳（staging buffer）
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateBuffer CreateBuffer = nullptr;
    PFN_vkDestroyBuffer DestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory AllocateMemory = nullptr;
    PFN_vkFreeMemory FreeMemory = nullptr;
    PFN_vkBindBufferMemory BindBufferMemory = nullptr;
    PFN_vkMapMemory MapMemory = nullptr;
    PFN_vkUnmapMemory UnmapMemory = nullptr;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
};

static XrContextVk s_Vk;  // 函式指標與 instance／device 無關的部分；每次 createVulkan 重填

XrContext::XrContext() : XrContext(Options()) {}

XrContext::XrContext(const Options& options)
    : m_Options(options), m_Screen(new XrDesktopScreen(options.quadDistanceM, options.quadFovDeg))
{
    setPcvrStreamDiv(options.pcvrStreamDiv);  // §VR-LATCH-WAIT：起始值；協商完由 Session 再設一次
}

void XrContext::requestRecenter()
{
    m_Screen->requestRecenter();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] recenter requested");
}

void XrContext::setPcvrServerMvAgreed(bool agreed)
{
#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr) {
        m_Video->setServerMvAgreed(agreed);
    }
#else
    (void) agreed;
#endif
}

void XrContext::setPcvrSynthEnabled(bool on)
{
#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr && m_Options.pcvrSynth) {
        m_SynthOffBySession.store(!on, std::memory_order_relaxed);  // 之後 pcvrSynthSlot 不可以自己再打開
        m_Video->setSynthWanted(on);
    }
#else
    (void) on;
#endif
}

void XrContext::setPcvrHostVectorsMissing(bool missing)
{
#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr) {
        m_Video->setHostVectorsMissing(missing);
    }
#else
    (void) missing;
#endif
}

bool XrContext::pcvrSynthNow() const
{
#ifdef HAVE_XR_VIDEO
    if (!m_Options.pcvrSynth && !m_Options.pcvrSynthAuto) {
        return false;  // 這一場不會補幀：不必問 XrVideo
    }
    // 沒有影像路徑時照設定回答（和原本直接看 pcvrSynth 一樣）
    return m_Video != nullptr ? m_Video->synthBusy() : m_Options.pcvrSynth;
#else
    return m_Options.pcvrSynth;
#endif
}

void XrContext::setPlayerLayout(int projection, int stereo, float frameAspect)
{
    m_PlayerProj.store(projection, std::memory_order_relaxed);
    m_PlayerStereo.store(stereo, std::memory_order_relaxed);
    m_PlayerAspect.store(frameAspect, std::memory_order_relaxed);
}

void XrContext::setPlayerScreen(float distanceM, float fovDeg)
{
    m_PlayerDistM.store(distanceM, std::memory_order_relaxed);
    m_PlayerFovDeg.store(fovDeg, std::memory_order_relaxed);
    m_PlayerScreenDirty.store(true, std::memory_order_release);
}

void XrContext::setDesktopScreenScale(int pct)
{
    const float fov = xrhotkeys::fovForScale(m_Options.quadFovDeg, pct);
    m_PlayerDistM.store(m_Options.quadDistanceM, std::memory_order_relaxed);
    m_PlayerFovDeg.store(fov, std::memory_order_relaxed);
    m_PlayerScreenDirty.store(true, std::memory_order_release);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] screen size %d%% (%.1f deg at %.2f m)", xrhotkeys::clampScalePct(pct),
                static_cast<double>(fov), static_cast<double>(m_Options.quadDistanceM));
}

void XrContext::setHelpPanel(const QImage& img, bool visible)
{
    {
        std::lock_guard<std::mutex> lk(m_HelpMutex);
        if (!img.isNull()) {
            m_HelpImg = img;
            m_HelpDirty = true;
        }
    }
    m_HelpVisible.store(visible, std::memory_order_release);
}

uint32_t XrContext::controllerActivityMs() const
{
    return m_Input != nullptr ? m_Input->activityMs() : 0;
}

void XrContext::setPlayerPanel(const QImage& img, bool visible)
{
    {
        std::lock_guard<std::mutex> lk(m_PanelMutex);
        if (!img.isNull()) {
            m_PanelImg = img;
            m_PanelDirty = true;
        }
    }
    m_PanelVisible.store(visible, std::memory_order_release);
}

void XrContext::setPlayerSubtitle(const QImage& img)
{
    {
        std::lock_guard<std::mutex> lk(m_SubMutex);
        if (!img.isNull()) {
            m_SubImg = img;
            m_SubDirty = true;
        }
    }
    m_SubVisible.store(!img.isNull(), std::memory_order_release);
}

void XrContext::showToast(const QString& text, int durationMs)
{
    // §REVIEW-1215 R072：QPainter 畫字需要 QGuiApplication（同虛擬鍵盤；xr-probe 沒有），沒有就不顯示，不讓 Qt 直接 abort
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return;
    }
    // 深色半透明圓角底、白字置中；格式跟 swapchain 對齊，frame thread 上傳時不必轉換
    ToastFit fit;
    const QImage img = renderToastImage(text, kToastW, kToastH, shellImageFormat(), &fit);
    if (fit.fontPx < 52) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-TOAST] fitted font=%d lines=%d fits=%d len=%lld",
                    fit.fontPx, fit.lines, fit.fits ? 1 : 0, static_cast<long long>(text.size()));
    }
    {
        std::lock_guard<std::mutex> lk(m_ToastMutex);
        m_ToastImg = img;
        m_ToastDirty = true;
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    m_ToastUntilMs.store(now + (durationMs > 0 ? durationMs : 3000), std::memory_order_release);
}

void XrContext::setLoadingTip(const QString& text)
{
    // 沒有 QGuiApplication 就不畫（同 showToast）
    if (text.isEmpty() || m_TipState.load(std::memory_order_acquire) != kTipOff || !m_TipImg.isNull() ||
        qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return;
    }
    m_TipText = text;
    m_TipImg = renderToastImage(text, kToastW, kToastH, shellImageFormat());
    m_TipState.store(kTipWaiting, std::memory_order_release);
}

void XrContext::endLoadingTip()
{
    int expected = kTipWaiting;
    m_TipState.compare_exchange_strong(expected, kTipContentUp, std::memory_order_acq_rel);
}

// ── §VR-DUAL-INTRO ──────────────────────────────────────────────────────────────────────────────────────────────
static int64_t introNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void XrContext::startDualIntro(const QString& gpuName, int eyeWidth, int eyeHeight, int hz, bool chinese)
{
    // QPainter 畫字需要 QGuiApplication（同虛擬鍵盤）；面板的 swapchain 只在 PCVR 建
    const bool haveGuiApp = qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr;
    if (!m_Options.pcvr || m_IntroSwapchain == XR_NULL_HANDLE || !haveGuiApp || m_IntroRunning.load(std::memory_order_acquire) ||
        m_IntroThread.joinable()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] not shown (pcvr=%d panel=%d gui=%d running=%d)", m_Options.pcvr ? 1 : 0,
                    m_IntroSwapchain != XR_NULL_HANDLE ? 1 : 0, haveGuiApp ? 1 : 0, m_IntroThread.joinable() ? 1 : 0);
        return;
    }
    m_IntroInfo.gpuName = gpuName;
    m_IntroInfo.eyeWidth = eyeWidth;
    m_IntroInfo.eyeHeight = eyeHeight;
    m_IntroInfo.hz = hz;
    m_IntroInfo.chinese = chinese;
    // §TIPS：過場面板就在提示的位置，這一條改畫在面板裡
    if (m_TipState.exchange(kTipOff, std::memory_order_acq_rel) != kTipOff) {
        m_IntroInfo.tip = m_TipText;
    }
    m_IntroStop.store(false, std::memory_order_release);
    m_IntroStartMs.store(introNowMs(), std::memory_order_release);
    // ACTIVE 與退成單卡的通知可能比這裡早到（接回已經在跑的遊戲）：已經記下的時刻不清掉
    m_IntroRunning.store(true, std::memory_order_release);
    m_IntroThread = std::thread(&XrContext::introThreadMain, this);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] one GPU per eye: intro started (%dx%d per eye, %d Hz, text=%s)", eyeWidth, eyeHeight,
                hz, chinese ? "zh" : "en");
}

void XrContext::dualIntroHostActive()
{
    int64_t expected = -1;
    if (m_IntroActiveAtMs.compare_exchange_strong(expected, introNowMs()) && m_IntroRunning.load(std::memory_order_acquire)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] the game is up on the host - finishing the intro");
    }
}

void XrContext::dualIntroDegraded()
{
    int64_t expected = -1;
    if (m_IntroDegradedAtMs.compare_exchange_strong(expected, introNowMs()) && m_IntroRunning.load(std::memory_order_acquire)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] one GPU per eye was turned off - the intro shows a single GPU");
    }
}

void XrContext::introThreadMain()
{
    const int64_t start = m_IntroStartMs.load(std::memory_order_acquire);
    const QImage::Format fmt = shellImageFormat();
    int frames = 0;
    int64_t drawMsSum = 0, drawMsMax = 0;
    // 遊戲一直沒接上（host 出錯會另外結束串流）也不會永遠畫下去
    constexpr int64_t kMaxMs = 15 * 60 * 1000;
    auto next = std::chrono::steady_clock::now();
    while (!m_IntroStop.load(std::memory_order_acquire)) {
        const int64_t now = introNowMs();
        XrIntro::Timeline tl;
        tl.t = static_cast<double>(now - start) / 1000.0;
        const int64_t act = m_IntroActiveAtMs.load(std::memory_order_acquire);
        const int64_t deg = m_IntroDegradedAtMs.load(std::memory_order_acquire);
        tl.activeAt = act < 0 ? -1.0 : std::max(0.0, static_cast<double>(act - start) / 1000.0);
        tl.degradedAt = deg < 0 ? -1.0 : std::max(0.0, static_cast<double>(deg - start) / 1000.0);
        if (XrIntro::finished(tl) || now - start > kMaxMs) {
            break;
        }
        QImage img = XrIntro::render(m_IntroInfo, tl, fmt);
        const int64_t took = introNowMs() - now;
        drawMsSum += took;
        drawMsMax = std::max(drawMsMax, took);
        frames++;
        {
            std::lock_guard<std::mutex> lk(m_IntroMutex);
            m_IntroImg = std::move(img);
            m_IntroDirty = true;
        }
        next += std::chrono::milliseconds(33);
        const auto nowTp = std::chrono::steady_clock::now();
        if (next < nowTp) {
            next = nowTp;  // 畫得比 33 ms 慢：不追趕
        }
        std::this_thread::sleep_until(next);
    }
    {
        std::lock_guard<std::mutex> lk(m_IntroMutex);
        m_IntroImg = QImage();
        m_IntroDirty = false;
    }
    m_IntroRunning.store(false, std::memory_order_release);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] ended after %.1f s: %d frames drawn, draw avg=%.1f ms max=%lld ms%s",
                static_cast<double>(introNowMs() - start) / 1000.0, frames, frames ? static_cast<double>(drawMsSum) / frames : 0.0,
                static_cast<long long>(drawMsMax), m_IntroStop.load(std::memory_order_acquire) ? " (stopped with the session)" : "");
}

void XrContext::stopIntroThread()
{
    if (m_IntroThread.joinable()) {
        m_IntroStop.store(true, std::memory_order_release);
        m_IntroThread.join();
    }
    m_IntroRunning.store(false, std::memory_order_release);
}

void XrContext::setBatteryIcon(int pct)
{
    if (pct < 0) {
        m_BattVisible.store(false, std::memory_order_release);
        return;
    }
    // §REVIEW-1215 R072：同 showToast，沒有 QGuiApplication 就不畫（畫字會讓 Qt abort）
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return;
    }
    // 半透明深色圓角底＋紅色電池外框（剩一小格）＋百分比
    QImage img(kBattW, kBattH, shellImageFormat());
    img.fill(Qt::transparent);
    {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        QPainterPath bg;
        bg.addRoundedRect(QRectF(2, 2, kBattW - 4, kBattH - 4), 26, 26);
        p.fillPath(bg, QColor(20, 20, 24, 200));
        const QColor red(235, 64, 52);
        QPen pen(red);
        pen.setWidthF(7.0);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        const QRectF body(22, 30, 104, 52);
        p.drawRoundedRect(body, 9, 9);
        p.fillRect(QRectF(body.right() + 3, body.center().y() - 11, 9, 22), red);
        p.fillRect(QRectF(body.left() + 9, body.top() + 9, 18, body.height() - 18), red);
        QFont f = p.font();
        f.setPixelSize(50);
        f.setBold(true);
        p.setFont(f);
        p.setPen(Qt::white);
        p.drawText(QRectF(140, 0, kBattW - 146, kBattH), Qt::AlignVCenter | Qt::AlignLeft, QString::number(pct) + "%");
    }
    {
        std::lock_guard<std::mutex> lk(m_BattMutex);
        m_BattImg = img;
        m_BattDirty = true;
    }
    m_BattVisible.store(true, std::memory_order_release);
}

void XrContext::setStatusPanel(const QImage& img, bool visible)
{
    if (!img.isNull()) {
        // 面板是預乘 ARGB32；swapchain 是 RGBA 時在這裡（呼叫端的執行緒）先換好，frame thread 上傳時就不必轉換
        const QImage ready = shellImageFormat() == QImage::Format_RGBA8888 ? img.convertToFormat(QImage::Format_RGBA8888_Premultiplied) : img;
        std::lock_guard<std::mutex> lk(m_HudMutex);
        m_HudImg = ready;
        m_HudDirty = true;
    }
    m_HudVisible.store(visible, std::memory_order_release);
}

// dev（.shot）：頭盔合成之後的畫面抓不到，所以把最近一張面板照它的位置投影到左眼影像上，看得出內容、大小與擋到哪裡
//（不含合成器的重投影）。影像 render thread 呼叫
void XrContext::saveStatusShot(const QImage& leftEye, const QString& path)
{
    QImage panel;
    {
        std::lock_guard<std::mutex> lk(m_HudMutex);
        panel = m_HudImg;
    }
    XrFovf fov;
    XrPosef eye;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        if (!m_HaveEyeToHead) {
            return;
        }
        fov = m_Fov[0];
        eye = m_EyeToHead[0];
    }
    if (panel.isNull()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HUD] shot: no panel picture yet");
        return;
    }
    const float tans[4] = {std::tan(fov.angleLeft), std::tan(fov.angleRight), std::tan(fov.angleUp), std::tan(fov.angleDown)};
    const float pos[3] = {eye.position.x, eye.position.y, eye.position.z};
    const float quat[4] = {eye.orientation.x, eye.orientation.y, eye.orientation.z, eye.orientation.w};
    const QImage out = xrstatus::composeOnEye(leftEye, panel, tans, pos, quat).scaled(QSize(1920, 1920), Qt::KeepAspectRatio, Qt::SmoothTransformation);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HUD] shot: %s (%dx%d, panel %s in the headset right now) %s", qUtf8Printable(path), out.width(),
                out.height(), m_HudVisible.load(std::memory_order_relaxed) && statusPanelAllowed() ? "shown" : "not shown",
                out.save(path, "PNG") ? "ok" : "FAILED");
}

XrContext::DisplayTiming XrContext::displayTiming() const
{
    std::lock_guard<std::mutex> lk(m_TimingMutex);
    return m_DisplayTiming;
}

void XrContext::requestKeyboardToggle()
{
    if (m_Input != nullptr) {
        m_Input->requestKeyboardToggle();
    }
    if (m_VrCtl != nullptr) {
        m_VrCtl->requestKeyboardToggle();  // §VR-KBD
    }
}

void XrContext::requestKeyboard(bool open)
{
    if (m_Input != nullptr) {
        m_Input->requestKeyboardOpen(open);
    }
}

XrContext::KbPlaceChange XrContext::takeVrKeyboardPlacement(xrkbplace::Offset* out)
{
    std::lock_guard<std::mutex> lk(m_VrKbSaveMutex);
    const KbPlaceChange c = m_VrKbSaveChange;
    if (c == KbPlaceChange::Save && out != nullptr) {
        *out = m_VrKbSaveOff;
    }
    m_VrKbSaveChange = KbPlaceChange::None;
    return c;
}

void XrContext::setShellImage(const QImage& img, bool bottomUp, double scrollPos, bool queued)
{
    if (img.isNull()) {
        return;
    }
    std::lock_guard<std::mutex> lk(m_ShellMutex);
    if (!queued) {
        m_ShellQueue.clear();
    }
    else if (m_ShellQueue.size() >= kShellQueueMax) {
        m_ShellQueue.pop_front();
    }
    m_ShellQueue.push_back(ShellPic{img, bottomUp, scrollPos});
}

QImage::Format XrContext::shellImageFormat() const
{
    // uploadImage 的對照：BGRA swapchain 用 ARGB32（little-endian 記憶體裡是 B,G,R,A），其他用 RGBA8888
    return m_QuadFormat == VK_FORMAT_B8G8R8A8_SRGB || m_QuadFormat == VK_FORMAT_B8G8R8A8_UNORM ? QImage::Format_ARGB32
                                                                                                : QImage::Format_RGBA8888;
}

XrContext::~XrContext()
{
    shutdown();
    // §REVIEW-1215 R072／§XR-OWNER：frame thread 或影像 render thread 被放生時它回來還可能讀這個物件，不刪（洩漏）。
    // 不修——物件本身的成員照樣會解構，這裡擋不住：擁有者要先 shutdown()、frameThreadDetached() 為真就不 delete
    //（Session、XrShell、PlayerSession、xr-probe 都照 xrexit::planOwner 做，含 bringUp() 失敗前影像執行緒就已起跑的路徑）。
    if (m_FrameThreadDetached.load(std::memory_order_acquire) || m_VideoThreadDetached.load(std::memory_order_acquire)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-WATCHDOG] XR context destroyed while a thread is detached - the owner should have kept it alive");
        return;
    }
    delete m_Screen;
    m_Screen = nullptr;
}

uint32_t XrContext::detachedContextCount()
{
    return s_XrDetachedContexts.load(std::memory_order_acquire);
}

PFN_vkGetInstanceProcAddr XrContext::loadVulkanLoader(QString* error)
{
#if defined(Q_OS_WIN)
    HMODULE lib = ::GetModuleHandleW(L"vulkan-1.dll");
    if (lib == nullptr) {
        // §REVIEW-1111（第二輪）：只從系統目錄載入。不指定搜尋範圍時，目前工作目錄與 PATH 上的同名檔也會被載入
        lib = ::LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (lib == nullptr) {
        if (error) *error = QStringLiteral("LoadLibrary(vulkan-1.dll) failed (%1)").arg(::GetLastError());
        return nullptr;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(::GetProcAddress(lib, "vkGetInstanceProcAddr"));
#else
    // 不 dlclose：runtime 建的 VkInstance 與它自己的 Vulkan 用途都還靠這份 loader
    static void* s_Lib = nullptr;
    if (s_Lib == nullptr) {
#ifdef Q_OS_ANDROID
        const char* const kVkLoaderName = "libvulkan.so";
#else
        const char* const kVkLoaderName = "libvulkan.so.1";
#endif
        s_Lib = dlopen(kVkLoaderName, RTLD_NOW | RTLD_LOCAL);
        if (s_Lib == nullptr) {
            const char* e = dlerror();
            if (error) *error = QStringLiteral("dlopen(%1): %2").arg(QLatin1String(kVkLoaderName), QString::fromLocal8Bit(e ? e : "failed"));
            return nullptr;
        }
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(s_Lib, "vkGetInstanceProcAddr"));
#endif
    if (gipa == nullptr && error) {
        *error = QStringLiteral("vkGetInstanceProcAddr not found in the Vulkan loader");
    }
    return gipa;
}

const char* XrContext::sessionStateName(int state)
{
    switch (state) {
    case XR_SESSION_STATE_IDLE: return "IDLE";
    case XR_SESSION_STATE_READY: return "READY";
    case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
    case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
    case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
    case XR_SESSION_STATE_STOPPING: return "STOPPING";
    case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
    case XR_SESSION_STATE_EXITING: return "EXITING";
    default: return "UNKNOWN";
    }
}

// §VR-SHELL-VIS（frame thread）：餵一格給 m_ShellVis，變了就印一行並通知 XrShell（onShellVisibility 只推事件，不阻塞）。
// 介面的 session 不是 PCVR，沒有延後挑影像那種要避開的格；這一行只在狀態變的時候印，直接 SDL_LogInfo（同 [VIPLE-XR-IDLE]）
void XrContext::shellVisUpdate(const xrshellvis::Gate::In& vin, int state)
{
    if (!m_ShellVis.update(vin, steadyNowNs())) {
        return;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-SHELL-VIS] UI panel %s (why=%s, state=%s, focused=%d, offAxis=%.0f deg, panelHalf=%.0f, viewHalf=%.0f; hidden %u times)",
                m_ShellVis.visible() ? "visible - UI redraw resumes" : "not visible - UI redraw paused",
                xrshellvis::whyName(m_ShellVis.why()), sessionStateName(state), m_ShellVis.focused() ? 1 : 0,
                vin.haveAngle ? static_cast<double>(vin.offAxisDeg) : -1.0, static_cast<double>(vin.panelHalfDeg),
                static_cast<double>(vin.viewHalfDeg), m_ShellVis.hides());
    if (m_Options.onShellVisibility) {
        m_Options.onShellVisibility(m_ShellVis.visible(), m_ShellVis.focused());
    }
}

// ── bringUp ──

bool XrContext::bringUp(int timeoutMs, QString* error)
{
    if (m_Options.testFailBringUp) {
        // X5（dev）：--xr-test-fail bringup／loss3 的重建嘗試
        const QString err = QStringLiteral("test injection (--xr-test-fail)");
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] bring-up failed: %s", qUtf8Printable(err));
        if (error) *error = err;
        return false;
    }
    // §XR-OWNER：同一個行程裡已經有執行緒被放生在舊的 runtime／GPU 上，不再開新場次（避免再卡一次、默默黑畫面）。
    if (s_XrDetachedContexts.load(std::memory_order_acquire) > 0) {
        const QString err =
            QStringLiteral("a previous XR session left a thread stuck in the runtime - restart VipleStream to use VR again");
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] bring-up refused: %s", qUtf8Printable(err));
        if (error) *error = err;
        return false;
    }
    shutdown();  // 重入：清掉前一次
    // §XR-EXIT-LOG：新的一場重新收尾紀錄（上一場 shutdown 已印過它的摘要）
    m_ExitTrace = ExitTrace();
    m_ExitLogged = false;
    // §REVIEW-1119：上一場留下的中斷／GPU 卡住旗標要在這裡清（shutdown 已經照舊旗標收完舊資源）。原本等到 READY 之後才清：
    // waitForReadyAndBegin 第一圈的 pollEvents 就會因為 m_Lost 還是 true 而失敗，同一個物件永遠起不來；這一次建立失敗時
    // destroyAll 也會把新的 device 當成卡住的而不釋放。目前三個呼叫端都是新建物件，這是讓標頭寫的「可直接再呼叫」成立。
    // §VRDUAL-11A：上一場若看門狗認定卡住，shutdown 已把舊 runtime 留下。旗標留到這裡才清，destructor 的第二次
    // shutdown 才不會去銷毀還卡在 xrWaitFrame 裡的 runtime。新的這場要能正常銷毀。
    // 先把世代加一，已 detach 的舊 frame thread 一返回就離開，不會清掉新執行緒的 m_FrameThreadRunning，也不會呼叫新的 session。
    m_FrameEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_OffTracker = xroff::Tracker();  // §XR-OFF-TIME：這一場重新算。要在舊 frame thread 停下之後，它還會寫這個
    m_Lost.store(false);
    m_LostByGpu.store(false, std::memory_order_release);
    m_GpuWedged.store(false, std::memory_order_release);
    m_XrApiStuck.store(false, std::memory_order_release);
    m_XrStuckPhase.store(0, std::memory_order_release);
    m_XrLeakLogged = false;
    m_ShutdownStarted.store(false, std::memory_order_release);
    m_WatchdogStop.store(false, std::memory_order_release);
    m_XrPhase.store(0, std::memory_order_release);
    m_XrPhaseSinceNs.store(0, std::memory_order_relaxed);
    m_XrPhaseEpoch.store(0, std::memory_order_relaxed);

    QString err;
    // [VIPLE-STARTUP]（A44，量測）：log 的時間戳只到秒，開場的時間點自己帶毫秒。t 是 steady clock 的絕對值，和 session.cpp
    // 印的是同一個時鐘（同一台機器上跨行程也一樣），可以直接相減。放在 t0 之前：這一行自己的耗時不算進下面的 stages
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-STARTUP] t=%lld xr bring-up begin",
                static_cast<long long>(steadyNowNs() / 1000000ull));
    const auto t0 = std::chrono::steady_clock::now();
    // §VR-EXIT-FAST（量測）：bring-up 各段花多久（頭盔介面在串流結束後重開 XR 約 2.7 秒，要知道是哪一段）
    long long stageMs[6] = {0, 0, 0, 0, 0, 0};  // instance、system＋vulkan、video、session、swapchain＋actions、等 READY
    auto sinceMs = [&]() {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    };
    // §VR-RATE-HZ-SETTING：上一次沒還原就結束（被強制結束、當掉）留下的標記 → 先把 SteamVR 的設定改回去，
    // 這一場才會用使用者原本的面板更新率開場。沒有標記時只是一次 stat
    if (const std::string recovered = xrrate::PanelSetting::recoverStale(); !recovered.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HZ] %s", recovered.c_str());
    }
    // §VR-LATCH-HZ／§VR-SHELL-VIS：frame thread 的狀態，新的一場從頭來（frame thread 還沒起跑；下面 pcvrLatchWaitEffUs()
    // 要讀到「還不知道更新率」＝設定值，不是上一場留下的）
    m_DisplayHz.reset();
    m_LatchDelayEffUs = m_Options.pcvrLatchDelayUs;
    m_ShellVis = xrshellvis::Gate();
    for (float& c : m_EyeCentreLogged) {
        c = -1.0f;  // §VR-SYNTH-EYE-CENTRE：新的一場再印一次
    }
    bool ok = createInstance(&err);
    stageMs[0] = sinceMs();
    // §XR-HMD-WAIT：等頭盔的時間以呼叫端給的 timeoutMs 為限（Session 在 main thread 上給 5 s），和後面等 READY 各算各的
    // 只在頭盔上等：桌機「SteamVR 開著但沒接頭盔」是常態，那裡等只會讓每次開串流多卡一段才退回平面
#ifdef Q_OS_ANDROID
    const bool waitForHmd = true;
#else
    const bool waitForHmd = SfEnv::isSteamFrame();
#endif
    ok = ok && createSystem(waitForHmd ? timeoutMs : 0, &err) && createVulkan(&err);
    stageMs[1] = sinceMs();
#ifdef HAVE_XR_VIDEO
    if (ok && m_Options.enableVideo) {
        // X2：影像路徑失敗不影響 session（XrRenderer 會看到 video()==nullptr 而退回平面）
        XrVideo::Config vc;
        vc.dumpPath = m_Options.dumpFramePath;
        if (m_Options.pcvr && !m_Options.dumpFramePath.isEmpty()) {
            vc.shotLeftEye = [this](const QImage& leftEye, const QString& path) { saveStatusShot(leftEye, path); };  // §VR-HUD（dev）
        }
        vc.dumpAfterFrames = m_Options.dumpAfterFrames;
        vc.testStallMs = m_Options.testStallMs;
        vc.requireMeta = m_Options.pcvr;  // M4a R4：PCVR 不發布無 render pose 的影像
        // §FLAT-SYNTH：平面桌面（非 PCVR、非播放器）也用同一套影像環與時間軸補幀；gameMv、buffer、passTimers 照舊關
        vc.flatSynth = m_Options.flatSynth && !m_Options.pcvr && !m_Options.player;
        vc.synth = (m_Options.pcvr && m_Options.pcvrSynth) || vc.flatSynth;  // §VR-SYNTH
        // §VR-SYNTH-AUTO：自動半速的場次中途才開（frame thread 經 setSynthWanted）；開場就選半速並補幀的不必
        vc.synthAuto = (m_Options.pcvr && m_Options.pcvrSynthAuto && !m_Options.pcvrSynth) || vc.flatSynth;
        // §VR-GAME-MV（M-MV2）：只有補幀開著才需要外部 MV；關著時 XrVideo 連 ring 都不查（零成本）。
        // 這裡給的是「補幀開著時用不用」，XrVideo 在補幀關著的時候自己當成不用
        vc.gameMv = !vc.flatSynth && (vc.synth || vc.synthAuto) && m_Options.pcvrGameMv;
        vc.synthServerOnly = !vc.flatSynth && m_Options.pcvrSynthServerOnly;
        vc.gameMvDepth = m_Options.pcvrGameMvDepth;  // §VR-GAME-MV（M-MV3）
        vc.gameMvHold = m_Options.pcvrGameMvHold;    // §VR-GAMEMV-HOLD
        vc.onFlatDecision = m_Options.onFlatDecision;
        // §VR-BUFFER：和補幀互斥（都用 swapchain 的配置）。這裡給「補幀關著時」的值，補幀開著的時候 XrVideo 自己當成 0
        //（§VR-SYNTH-AUTO：補幀會在場次中途開關；開場選了半速並補幀、半速卻不成立而關掉補幀時，緩衝也要回來）
        vc.buffer = m_Options.pcvr ? m_Options.pcvrBufferFrames : 0;
        vc.bufferAuto = vc.buffer > 1 && m_Options.pcvrBufferAuto;                    // §VR-BUFFER-AUTO
        vc.testJitter = m_Options.testJitter;
        vc.unwarpMax = m_Options.unwarpMax;  // §VR-UNWARP-MAX（dev）
        vc.unwarpYuv = m_Options.unwarpYuv;  // §VR-UNWARP-YUV
        vc.fovLayers = m_Options.fovLayers;  // §VR-FOVEA-LAYERS  // §VR-LDIAG（dev）：--vr-test-jitter
        vc.passTimers = m_Options.pcvr;        // §VR-PASS：每個 pass 的 GPU 時間（[VIPLE-VR-PASS]；VR 的 tag，XR 桌面不開）
        // §VR-LATCH-RELATCH／§VR-LATCH-WAIT：整場維持（A/B 切換只切 frame thread 那一側，發布的方式不跟著變）
        vc.notifyPublish = pcvrLatchWaitEffUs() > 0;
        vc.atomicPublish = (m_Options.pcvr && m_Options.pcvrLatchRelatch && !m_Options.pcvrSynth) || vc.notifyPublish;
        if (!pcvrLatchWaitSupported() && m_Options.pcvr && !m_Options.pcvrSynth && m_Options.pcvrLatchWaitUs > 0) {
            // §VR-LATCH-WAIT：這個平台不等（見 pcvrLatchWaitSupported）。設定了卻沒作用，要讓看 log 的人知道
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-LDIAG] latch wait %.2f ms ignored on this platform: its timed waits are too coarse to keep delay + wait within 6 ms",
                        m_Options.pcvrLatchWaitUs / 1000.0);
        }
        // §VR-LATCH-FLIGHT：一樣整場維持（同場切換只切 frame thread 那一側）。補幀開著時也開——等的是第一次發布
        vc.flightNotify = pcvrLatchFlightEffUs() > 0;
        if (m_Options.pcvr && m_Options.pcvrLatchFlightUs > 0) {
            if (!vc.flightNotify) {
                // 設定了卻整場不作用，要讓看 log 的人知道原因（顯示不是 120 Hz 的那一種要跑起來才知道，見 pcvrFlightWait）
                char why[112];
                if (!pcvrLatchWaitSupported()) {
                    std::snprintf(why, sizeof(why), "timed waits on this platform are too coarse");
                }
                else {
                    std::snprintf(why, sizeof(why), "the latch delay of %.1f ms leaves no room before the %.1f ms limit",
                                  m_Options.pcvrLatchDelayUs / 1000.0, kLatchSpanMaxUs / 1000.0);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] latch flight %.2f ms ignored: %s",
                            m_Options.pcvrLatchFlightUs / 1000.0, why);
            }
            if (!m_Options.pcvrSynth && m_Options.pcvrLatchWaitUs > 0) {
                // 兩種等待不疊加：設了 flight，§VR-LATCH-WAIT 就不作用（pcvrLatchWaitEffUs() 回 0）
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] latch wait ignored: latch flight is set");
            }
        }
        m_Video = new XrVideo(this, vc);
        QString verr;
        if (!m_Video->init(&verr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video path unavailable: %s", qUtf8Printable(verr));
            m_Video->destroy();
            delete m_Video;
            m_Video = nullptr;
        }
    }
#endif
    stageMs[2] = sinceMs();
    ok = ok && createSession(&err);
    stageMs[3] = sinceMs();
    ok = ok && createQuadSwapchain(&err) && createActions(&err);
    stageMs[4] = sinceMs();
    ok = ok && waitForReadyAndBegin(timeoutMs, &err);
    stageMs[5] = sinceMs();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] bring-up stages (ms since start): instance=%lld vulkan=%lld video=%lld session=%lld swapchain+actions=%lld ready=%lld",
                stageMs[0], stageMs[1], stageMs[2], stageMs[3], stageMs[4], stageMs[5]);
    if (!ok) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] bring-up failed: %s", qUtf8Printable(err));
        destroyAll();
        if (error) *error = err;
        return false;
    }

#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr) {
        m_Video->setSession(m_Session);  // X3：影像 render thread 用
    }
#endif
    // §REVIEW-1215 R072：不修——同一個物件 shutdown() 後再 bringUp() 時，m_Stats、m_LastDisplayTime、m_LastPeriod、m_PcvrTiming、
    // m_PcvrNewFrames、m_HaveViews 等每場狀態沒有在這裡重置。現有呼叫端（Session、XrShell、PlayerSession、xr-probe）每場都 new 一個新物件，
    // 走不到；重置 m_PcvrTiming 會動到送給 host 的 LATCH／CLIENT_TIMING，m_Stats.highestState 由事件處理寫入（session 建立途中就可能開始），重置點放錯會清掉這一場的值，
    // 沒有頭盔驗不了。要重用物件時再補。
    m_StopRequested.store(false);
    m_Lost.store(false);
    // §REVIEW-1111（第二輪）：上一次是因為 GPU 卡住而結束的話，這兩個旗標還留著——新的 session 第一格就會被當成
    // 「GPU 造成的中斷」直接結束，新的 device 收尾時也會被當成卡住的而不銷毀。
    m_LostByGpu.store(false, std::memory_order_release);
    m_GpuWedged.store(false, std::memory_order_release);
    m_WarmupEndNs = steadyNowNs() + 2000000000ull;
    m_BringUpNs = steadyNowNs();
    m_TestRecenterDone = false;
    m_TestFailFired = false;
    m_SimExit.store(false);
    m_MissEventsLogged = 0;
    m_QuadReady = false;
    m_StatusReady = false;
    m_PointerReady = false;
    m_StaleState = 0;
    m_LoggedLayerKind = false;
    m_FadeReady = false;
    m_LoggedProjection = false;
    m_PcvrStale = 0;
    m_PredictAheadNs = 0;
    m_LatchDiag = LatchDiag();  // §VR-LDIAG：XrVideo 是新的，發布序號從頭算
    m_LoopDiag = LoopDiag();    // §VR-XRLOOP
    m_Flight = FlightState();   // §VR-LATCH-FLIGHT：顯示紀錄跟著新的發布序號從頭算；防護的基準也重新量
    m_SynthGate = xrrate::SynthGate();  // §VR-SYNTH-AUTO：XrVideo 是新的（補幀關著），判斷也從頭來
    m_SynthManual = xrsynth::ManualGate();
    m_SynthOffBySession.store(false, std::memory_order_relaxed);
    m_SynthBlockLogged = xrsynth::SynthBlock::None;
    m_SynthSlots = xrsynth::SlotWindow();
    m_SynthGuard = xrrate::SynthLoadGuard();
    m_Flight.guard.start(m_BringUpNs);
    if (m_Options.pcvr) {
        m_LoopDiag.reserveWindow();
        // §REVIEW-1111（第二輪）：這三個也是 frame thread 每格 push 的 10 秒統計，先配好，第一個視窗不在熱路徑上長大
        m_XrCpuUs.reserve(2048);
        m_PoseErrPosMm.reserve(2048);
        m_PoseErrRotDeg.reserve(2048);
        // §REVIEW-1215 R072：挑影像到 xrEndFrame 之間 push 的量測 vector 也先配好（視窗結束只 clear，容量留著），開場不在那一段長大
        m_PcvrTiming.slack1s.reserve(256);
        m_PcvrTiming.render1s.reserve(256);
        m_PcvrTiming.mtp1sUs.reserve(256);
        m_PcvrTiming.mtp10sUs.reserve(2048);
        for (std::vector<uint32_t>* v : {&m_PcvrTiming.segS2dUs, &m_PcvrTiming.segD2rUs, &m_PcvrTiming.segR2gUs,
                                         &m_PcvrTiming.segG2lUs, &m_PcvrTiming.segL2pUs}) {
            v->reserve(2048);
        }
        m_LatchDiag.render1s.reserve(256);
        m_LatchDiag.pubLag.reserve(2048);
        m_LatchDiag.wake2latch.reserve(2048);
        m_LatchDiag.latchPhase.reserve(2048);
        m_LatchDiag.age10s.reserve(2048);
    }
    if (pcvrLatchFlightEffUs() > 0) {
        m_Flight.win.reserveWindow();  // 等過的那一格在 xrBeginFrame 之前記帳，那裡不可以配置記憶體
    }
    {
        std::lock_guard<std::mutex> lk(m_HmdMutex);
        m_Hmd = HmdSample();
    }
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_HaveEyeToHead = false;
        m_StablePeriodFrames = 0;
        m_PeriodSettled = false;
        m_LateRefreshTries = 0;
        m_ProjFrames = 0;
        m_ProjNoMeta = 0;
    }
    if (m_Options.pcvr && m_Options.pcvrLatchAbSec > 0) {
        // §VR-LATCH A/B：會跟著切換的開關有哪幾個。兩個以上一起切就分不出是誰的效果——要比哪一個就只開那一個
        QStringList armed;
        if (m_Options.pcvrLatchRelatch && !m_Options.pcvrSynth) {
            armed << QStringLiteral("latchRelatch");
        }
        if (pcvrLatchWaitEffUs() > 0) {
            armed << QStringLiteral("latchWait");
        }
        if (pcvrLatchFlightEffUs() > 0) {
            armed << QStringLiteral("latchFlight");  // §VR-LATCH-FLIGHT（設了它 latchWait 就不會在名單裡）
        }
        if (armed.size() >= 2) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] ab: %d switches are armed and will toggle together: %s",
                        static_cast<int>(armed.size()), qUtf8Printable(armed.join(QStringLiteral(", "))));
        }
    }
    pcvrApplyAb();  // §VR-LATCH A/B：起始的那一邊（切換從「關」開始）；frame thread 還沒起跑
    m_FrameThreadRunning.store(true, std::memory_order_release);
    m_FrameThread = std::thread(&XrContext::frameThreadMain, this);
    // §VRDUAL-11A：看門狗與 frame thread 一起起。shutdown 先把它停掉，再決定 join 或 detach frame thread。
    m_WatchdogStop.store(false, std::memory_order_release);
    m_XrPhase.store(0, std::memory_order_release);
    m_XrPhaseSinceNs.store(0, std::memory_order_relaxed);
    m_XrPhaseEpoch.store(0, std::memory_order_relaxed);
    if (!m_WatchdogThread.joinable()) {
        m_WatchdogThread = std::thread(&XrContext::watchdogThreadMain, this);
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    // 虛擬鍵盤貼圖：背景執行緒先畫無修飾鍵版本（暖字型，不阻塞 bring-up 與 XR thread）。
    // QPainter 畫字需要 QGuiApplication：xr-probe 在 QCoreApplication 下派發（M2a），沒有它就不畫鍵盤，
    // 否則 Qt Fatal「Must construct a QGuiApplication before accessing QFontDatabase」→ SIGABRT
    // （M4a R4 發現：xr-probe --session 自鍵盤 commit 起一律 rc=134）。
    const bool haveGuiApp = qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr;
    if (!haveGuiApp && (m_Input != nullptr || m_VrCtl != nullptr) && m_KbSwapchain != XR_NULL_HANDLE) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] keyboard disabled (no QGuiApplication, e.g. xr-probe)");
    }
    // §VR-KBD：VR 串流（m_VrCtl）也有鍵盤
    if (haveGuiApp && (m_Input != nullptr || m_VrCtl != nullptr) && m_KbSwapchain != XR_NULL_HANDLE &&
        !m_KbRenderThread.joinable()) {
        {
            std::lock_guard<std::mutex> lk(m_KbRenderMutex);
            m_KbRenderCancel = false;
            m_KbRenderRequest = 0;
        }
        m_KbReadyMask.store(0);
        m_KbRenderThread = std::thread(&XrContext::keyboardRenderThreadMain, this);
    }
    // §REVIEW-1215 R072：frame thread 已經起跑、可能正在改 m_RefreshHz，在 m_StatsMutex 內抄一份再印
    float refreshHzNow = 0.0f;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        refreshHzNow = m_RefreshHz;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] bring-up OK in %lld ms: session begun, frame thread started (quad %ux%u fmt=%lld, refresh=%.1f Hz%s%s%s)",
                static_cast<long long>(ms), m_Options.quadWidth, m_Options.quadHeight,
                static_cast<long long>(m_QuadFormat), static_cast<double>(refreshHzNow),
                m_Options.pcvr ? ", pcvr space=" : "", m_Options.pcvr ? qUtf8Printable(m_TrackSpaceName) : "",
                m_Options.pcvr ? (m_TimeConv != nullptr ? " tracking=thread" : " tracking=frameloop") : "");
    return true;
}

bool XrContext::createInstance(QString* error)
{
#ifdef Q_OS_ANDROID
    JavaVM* androidVm = QJniEnvironment::javaVM();
    QJniObject androidActObj = QNativeInterface::QAndroidApplication::context();
    jobject androidActivity = androidActObj.isValid() ? androidActObj.object<jobject>() : nullptr;
    if (androidVm == nullptr || androidActivity == nullptr) {
        *error = QStringLiteral("Android JavaVM or Activity context unavailable");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_XrAndroidLoaderMu);
        if (!g_XrAndroidLoaderReady) {
            PFN_xrInitializeLoaderKHR pfnInitLoader = nullptr;
            XrResult ir = xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                                reinterpret_cast<PFN_xrVoidFunction*>(&pfnInitLoader));
            if (XR_FAILED(ir) || pfnInitLoader == nullptr) {
                *error = QStringLiteral("xrGetInstanceProcAddr(xrInitializeLoaderKHR): %1")
                             .arg(xrResultStr(XR_NULL_HANDLE, ir));
                return false;
            }
            jobject appCtx = getAndroidApplicationContext(androidVm, androidActivity, error);
            if (appCtx == nullptr) {
                return false;
            }
            XrLoaderInitInfoAndroidKHR lii = xrStruct<XrLoaderInitInfoAndroidKHR>(XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR);
            lii.applicationVM = androidVm;
            lii.applicationContext = appCtx;
            ir = pfnInitLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&lii));
            if (XR_FAILED(ir)) {
                *error = QStringLiteral("xrInitializeLoaderKHR: %1").arg(xrResultStr(XR_NULL_HANDLE, ir));
                return false;
            }
            g_XrAndroidLoaderReady = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] xrInitializeLoaderKHR ok");
        }
    }
#endif
    uint32_t count = 0;
    XrResult r = xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrEnumerateInstanceExtensionProperties: %1 (no OpenXR runtime?)").arg(xrResultStr(XR_NULL_HANDLE, r));
        return false;
    }
    std::vector<XrExtensionProperties> props(count, xrStruct<XrExtensionProperties>(XR_TYPE_EXTENSION_PROPERTIES));
    r = xrEnumerateInstanceExtensionProperties(nullptr, count, &count, props.data());
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrEnumerateInstanceExtensionProperties: %1").arg(xrResultStr(XR_NULL_HANDLE, r));
        return false;
    }
    auto has = [&](const char* name) {
        return std::any_of(props.begin(), props.end(), [&](const XrExtensionProperties& p) {
            return std::strcmp(p.extensionName, name) == 0;
        });
    };

    std::vector<const char*> enable;
    if (!has(kExtVulkan2)) {
        // TODO(M3a)：XR_KHR_vulkan_enable（舊式）備援。設計允許，但 Frame 與 S1／S2 都有 enable2。
        *error = QStringLiteral("runtime lacks %1 (vulkan_enable fallback=%2, not implemented yet)")
                     .arg(QLatin1String(kExtVulkan2)).arg(has(kExtVulkan1) ? 1 : 0);
        return false;
    }
    enable.push_back(kExtVulkan2);
#ifdef Q_OS_ANDROID
    if (!has(kExtAndroidCreateInstance)) {
        *error = QStringLiteral("runtime lacks %1").arg(QLatin1String(kExtAndroidCreateInstance));
        return false;
    }
    enable.push_back(kExtAndroidCreateInstance);
    for (const char* opt : {kExtRefresh, kExtCylinder, kExtLocalFloor, kExtTouchControllerPlus, kExtUserPresence}) {
        if (has(opt)) {
            enable.push_back(opt);
        }
    }
#else
    for (const char* opt : {kExtRefresh, kExtCylinder, kExtLocalFloor, kExtFrameController, kExtEyeGaze}) {
        if (has(opt)) {
            enable.push_back(opt);
        }
    }
#endif
    // M4a R1：tracking thread 模式要把 client 單調時鐘換成 XrTime
#if defined(Q_OS_WIN)
    const char* const timeExt = kExtQpc;
#else
    const char* const timeExt = kExtTimespec;
#endif
    // §FLAT-SYNTH 的時間軸也要顯示格點，沒有換算就只能猜每張佔兩格
    const bool wantTime = (m_Options.pcvr || m_Options.flatSynth) && has(timeExt);
    if (wantTime) {
        enable.push_back(timeExt);
    }

    XrInstanceCreateInfo ci = xrStruct<XrInstanceCreateInfo>(XR_TYPE_INSTANCE_CREATE_INFO);
#ifdef Q_OS_ANDROID
    XrInstanceCreateInfoAndroidKHR aci = xrStruct<XrInstanceCreateInfoAndroidKHR>(XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR);
    aci.applicationVM = androidVm;
    aci.applicationActivity = androidActivity;
    ci.next = &aci;
#endif
    qstrncpy(ci.applicationInfo.applicationName, m_Options.applicationName, sizeof(ci.applicationInfo.applicationName));
    qstrncpy(ci.applicationInfo.engineName, "VipleStream", sizeof(ci.applicationInfo.engineName));
    ci.applicationInfo.applicationVersion = 2;
    ci.applicationInfo.engineVersion = 2;
    ci.enabledExtensionCount = static_cast<uint32_t>(enable.size());
    ci.enabledExtensionNames = enable.data();

    // API 1.1 → 1.0（SteamVR 2.17 只支援 1.0；loader 會在 stderr 印一次 1.1 被拒）
#if defined(XR_API_VERSION_1_1)
    const XrVersion apiTry[] = {XR_API_VERSION_1_1, XR_API_VERSION_1_0};
#elif defined(XR_API_VERSION_1_0)
    const XrVersion apiTry[] = {XR_API_VERSION_1_0};
#else
    const XrVersion apiTry[] = {XR_MAKE_VERSION(1, 0, XR_VERSION_PATCH(XR_CURRENT_API_VERSION))};
#endif
    r = XR_ERROR_RUNTIME_UNAVAILABLE;
    // §PERF-1113（A45，量測）：每次嘗試各花多久。SteamVR 每次 bring-up 都先被拒一次 1.1，那一次佔 instance 這一段的多少
    // 要有數字（只計時、不改嘗試的順序）
    std::string attempts;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // §XR-APPKEY：這個行程的 SteamVR app 識別是怎麼來的（main() 最前面決定；子行程多半是從 GUI 繼承）
    {
        const xrappkey::State& st = xrappkey::state();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-APPKEY] %s",
                    st.decided ? xrappkey::describe(st.plan).c_str() : "not decided (main() did not run the check)");
    }
    double createTotalMs = 0.0;
#endif
    for (XrVersion v : apiTry) {
        ci.applicationInfo.apiVersion = v;
        const auto a0 = std::chrono::steady_clock::now();
        r = xrCreateInstance(&ci, &m_Instance);
        const double attemptMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a0).count();
        char one[112];
        std::snprintf(one, sizeof(one), "%sapi %d.%d -> %s in %.1f ms", attempts.empty() ? "" : ", ",
                      static_cast<int>(XR_VERSION_MAJOR(v)), static_cast<int>(XR_VERSION_MINOR(v)),
                      r == XR_SUCCESS ? "OK"
                      : r == XR_ERROR_API_VERSION_UNSUPPORTED ? "API_VERSION_UNSUPPORTED"
                                                              : qUtf8Printable(xrResultStr(XR_NULL_HANDLE, r)),
                      attemptMs);
        attempts += one;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
        createTotalMs += attemptMs;
#endif
        if (r != XR_ERROR_API_VERSION_UNSUPPORTED) {
            m_ApiVersion = v;
            break;
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] instance attempts: %s", attempts.c_str());
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // §XR-APPKEY：換了 app key 之後 Frame 上是 0.2～0.3 秒；超過 1.5 秒多半是又在等 SteamVR 的 app key 逾時
    if (createTotalMs > 1500.0) {
        const xrappkey::State& st = xrappkey::state();
        const bool switched = st.plan.outcome == xrappkey::Outcome::Applied || st.plan.outcome == xrappkey::Outcome::AlreadySet;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-APPKEY] xrCreateInstance took %.0f ms (%s)", createTotalMs,
                    switched ? "with STEAMVR_APPKEY set; SteamVR may have changed how it identifies apps"
                             : "the SteamVR app key switch was not applied; SteamVR waits for the app key when SteamAppId is set");
    }
#endif
    if (XR_FAILED(r) || m_Instance == XR_NULL_HANDLE) {
        m_Instance = XR_NULL_HANDLE;
        *error = QStringLiteral("xrCreateInstance: %1").arg(xrResultStr(XR_NULL_HANDLE, r));
        return false;
    }

    m_EnabledExtensions.clear();
    for (const char* e : enable) {
        m_EnabledExtensions << QString::fromLatin1(e);
    }
    m_HasRefreshRate = has(kExtRefresh);
    m_TimeConv = nullptr;
    m_TimeConvQpc = false;
    if (wantTime) {
#if defined(Q_OS_WIN)
        m_TimeConv = reinterpret_cast<void*>(xrProc<PfnConvQpc>(m_Instance, "xrConvertWin32PerformanceCounterToTimeKHR"));
        m_TimeConvQpc = true;
#else
        m_TimeConv = reinterpret_cast<void*>(xrProc<PfnConvTimespec>(m_Instance, "xrConvertTimespecTimeToTimeKHR"));
#endif
    }

    XrInstanceProperties ip = xrStruct<XrInstanceProperties>(XR_TYPE_INSTANCE_PROPERTIES);
    xrGetInstanceProperties(m_Instance, &ip);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] instance: runtime=\"%s\" %u.%u.%u api=%u.%u enabled=[%s]",
                ip.runtimeName,
                static_cast<unsigned>(XR_VERSION_MAJOR(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_MINOR(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_PATCH(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_MAJOR(m_ApiVersion)),
                static_cast<unsigned>(XR_VERSION_MINOR(m_ApiVersion)),
                qUtf8Printable(m_EnabledExtensions.join(QLatin1Char(','))));
#ifdef Q_OS_ANDROID
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] instance: runtime=\"%s\" %u.%u.%u api=%u.%u",
                ip.runtimeName,
                static_cast<unsigned>(XR_VERSION_MAJOR(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_MINOR(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_PATCH(ip.runtimeVersion)),
                static_cast<unsigned>(XR_VERSION_MAJOR(m_ApiVersion)),
                static_cast<unsigned>(XR_VERSION_MINOR(m_ApiVersion)));
    // §VIPLE-QUEST-P3：cylinder 有沒有得用、有沒有 user_presence 擴充（沒有的話「有沒有戴」只能用 state／flags 推測）
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-P3] extensions: cylinder=%d user_presence=%d",
                m_EnabledExtensions.contains(QLatin1String(kExtCylinder)) ? 1 : 0,
                m_EnabledExtensions.contains(QLatin1String(kExtUserPresence)) ? 1 : 0);
#endif
    return true;
}

bool XrContext::createSystem(int waitBudgetMs, QString* error)
{
    XrSystemGetInfo gi = xrStruct<XrSystemGetInfo>(XR_TYPE_SYSTEM_GET_INFO);
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    // §XR-HMD-WAIT（2026-11-20）：XR_ERROR_FORM_FACTOR_UNAVAILABLE＝runtime 在、頭盔還沒準備好（SteamVR 還在啟動、頭盔剛喚醒）。
    // 規格允許之後再問同一個 instance，所以每 500 ms 重試一次，最多 10 s、也不超過呼叫端的 bring-up 逾時；其他錯誤碼
    // 照舊立刻失敗。這一段在呼叫 bringUp 的執行緒上睡（Session 的首次建立與重建都在 main thread，逾時給 5 s），
    // 所以上限跟著 waitBudgetMs 走，不是固定 10 s。
    constexpr int kRetryIntervalMs = 500;
    constexpr int kRetryMaxMs = 10000;
    const int budgetMs = std::clamp(waitBudgetMs, 0, kRetryMaxMs);
    const auto waitStart = std::chrono::steady_clock::now();
    auto waitedMs = [&]() {
        return static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - waitStart).count());
    };
    int attempts = 1;
    XrResult r = xrGetSystem(m_Instance, &gi, &m_SystemId);
    while (r == XR_ERROR_FORM_FACTOR_UNAVAILABLE && waitedMs() + kRetryIntervalMs <= budgetMs) {
        if (attempts == 1) {
            // 只印一次（不是每次重試都印）
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR] xrGetSystem: HMD not available yet, retrying every %d ms for up to %d ms", kRetryIntervalMs,
                        budgetMs);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kRetryIntervalMs));
        r = xrGetSystem(m_Instance, &gi, &m_SystemId);
        attempts++;
    }
    if (XR_FAILED(r)) {
        *error = attempts > 1 ? QStringLiteral("xrGetSystem(HMD): %1 (after %2 attempts over %3 ms)")
                                    .arg(xrResultStr(m_Instance, r)).arg(attempts).arg(waitedMs())
                              : QStringLiteral("xrGetSystem(HMD): %1").arg(xrResultStr(m_Instance, r));
        return false;
    }
    if (attempts > 1) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] xrGetSystem: HMD became available after %lld ms (%d attempts)",
                    waitedMs(), attempts);
    }
    XrSystemProperties sp = xrStruct<XrSystemProperties>(XR_TYPE_SYSTEM_PROPERTIES);
    XrSystemEyeGazeInteractionPropertiesEXT eyeGaze =
        xrStruct<XrSystemEyeGazeInteractionPropertiesEXT>(XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT);
    if (m_EnabledExtensions.contains(QLatin1String(kExtEyeGaze))) {
        sp.next = &eyeGaze;
    }
    xrGetSystemProperties(m_Instance, m_SystemId, &sp);
    m_EyeGazeSupported = false;  // §REVIEW-1111（第二輪）：重建 session 後新的 instance 沒有這個擴充時，不要沿用上一次的 true
    if (m_EnabledExtensions.contains(QLatin1String(kExtEyeGaze))) {
        m_EyeGazeSupported = (eyeGaze.supportsEyeGazeInteraction != XR_FALSE);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] system: \"%s\" vendor=0x%x layers=%u eyeGaze=%d",
                sp.systemName, sp.vendorId, sp.graphicsProperties.maxLayerCount, m_EyeGazeSupported ? 1 : 0);
#ifdef Q_OS_ANDROID
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] system: \"%s\" vendor=0x%x maxSwapchain=%ux%u layers=%u",
                sp.systemName, sp.vendorId,
                sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight,
                sp.graphicsProperties.maxLayerCount);
#endif
    return true;
}

bool XrContext::createVulkan(QString* error)
{
    m_PyroWaveVk13 = false;
    if (m_Options.pyroWaveInterop) {
        QString err13;
        if (createVulkanAt(&err13, true)) {
            return true;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PYROWAVE-ZC] XR Vulkan 1.3 device failed (%s) - retrying at the runtime's version; "
                    "PyroWave will use the copy path",
                    qUtf8Printable(err13));
        destroyVulkanObjects();
    }
    return createVulkanAt(error, false);
}

void XrContext::destroyVulkanObjects()
{
    if (m_VkDevice != VK_NULL_HANDLE) {
        // §VRDUAL-2B：兩組 fence。command buffer 跟著 pool 一起銷毀。
        if (s_Vk.DestroyFence) {
            for (UploadSlot& u : m_Upload) {
                if (u.fence != VK_NULL_HANDLE) {
                    s_Vk.DestroyFence(m_VkDevice, u.fence, nullptr);
                }
            }
        }
        if (m_CmdPool != VK_NULL_HANDLE && s_Vk.DestroyCommandPool) s_Vk.DestroyCommandPool(m_VkDevice, m_CmdPool, nullptr);
        if (s_Vk.DestroyDevice) s_Vk.DestroyDevice(m_VkDevice, nullptr);
    }
    for (UploadSlot& u : m_Upload) {
        u.fence = VK_NULL_HANDLE;
        u.cmd = VK_NULL_HANDLE;
        u.pending = false;
    }
    m_CmdPool = VK_NULL_HANDLE;
    m_VkDevice = VK_NULL_HANDLE;
    m_Queue = VK_NULL_HANDLE;
    if (m_VkInstance != VK_NULL_HANDLE && s_Vk.DestroyInstance) {
        s_Vk.DestroyInstance(m_VkInstance, nullptr);
    }
    m_VkInstance = VK_NULL_HANDLE;
    m_VkPhysicalDevice = VK_NULL_HANDLE;
    m_PyroWaveVk13 = false;
}

bool XrContext::createVulkanAt(QString* error, bool pyroWave13)
{
    auto pfnReq = xrProc<PFN_xrGetVulkanGraphicsRequirements2KHR>(m_Instance, "xrGetVulkanGraphicsRequirements2KHR");
    auto pfnCreateInst = xrProc<PFN_xrCreateVulkanInstanceKHR>(m_Instance, "xrCreateVulkanInstanceKHR");
    auto pfnGetDev = xrProc<PFN_xrGetVulkanGraphicsDevice2KHR>(m_Instance, "xrGetVulkanGraphicsDevice2KHR");
    auto pfnCreateDev = xrProc<PFN_xrCreateVulkanDeviceKHR>(m_Instance, "xrCreateVulkanDeviceKHR");
    if (!pfnReq || !pfnCreateInst || !pfnGetDev || !pfnCreateDev) {
        *error = QStringLiteral("vulkan_enable2 entry points missing");
        return false;
    }

    XrGraphicsRequirementsVulkan2KHR req = xrStruct<XrGraphicsRequirementsVulkan2KHR>(XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR);
    XrResult r = pfnReq(m_Instance, m_SystemId, &req);
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrGetVulkanGraphicsRequirements2KHR: %1").arg(xrResultStr(m_Instance, r));
        return false;
    }

    m_Gipa = loadVulkanLoader(error);
    if (m_Gipa == nullptr) {
        return false;
    }

    // Vulkan 1.2（libplacebo 需要 timeline semaphore 等 1.2 功能），受 runtime 上限約束
    // §PYROWAVE-XR-ZC：pyroWave13 時固定要 1.3（不受 runtime 標的上限約束；loader 不到 1.3 就失敗、由呼叫端退回）
    uint32_t api = pyroWave13 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
    const uint32_t maxApi = vkApiFromXr(req.maxApiVersionSupported);
    const uint32_t minApi = vkApiFromXr(req.minApiVersionSupported);
    if (!pyroWave13 && maxApi != 0 && api > maxApi) api = maxApi;
    if (api < minApi) api = minApi;
    auto pfnEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(m_Gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    uint32_t loaderApi = VK_API_VERSION_1_0;
    if (pfnEnumVer) pfnEnumVer(&loaderApi);
    if (pyroWave13 && loaderApi < VK_API_VERSION_1_3) {
        *error = QStringLiteral("Vulkan loader is below 1.3");
        return false;
    }
    if (api > loaderApi) api = loaderApi;

    VkApplicationInfo ai = vkStruct<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    ai.pApplicationName = m_Options.applicationName;
    ai.pEngineName = "VipleStream";
    ai.apiVersion = api;
    VkInstanceCreateInfo vci = vkStruct<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    vci.pApplicationInfo = &ai;

    XrVulkanInstanceCreateInfoKHR xci = xrStruct<XrVulkanInstanceCreateInfoKHR>(XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR);
    xci.systemId = m_SystemId;
    xci.pfnGetInstanceProcAddr = m_Gipa;
    xci.vulkanCreateInfo = &vci;
    VkResult vr = VK_SUCCESS;
    r = pfnCreateInst(m_Instance, &xci, &m_VkInstance, &vr);
    if (XR_FAILED(r) || vr != VK_SUCCESS) {
        m_VkInstance = VK_NULL_HANDLE;
        *error = QStringLiteral("xrCreateVulkanInstanceKHR: %1 vk=%2").arg(xrResultStr(m_Instance, r)).arg(static_cast<int>(vr));
        return false;
    }
    m_VkApiVersion = api;

    s_Vk = XrContextVk();
#define LOAD_INST(name) s_Vk.name = reinterpret_cast<PFN_vk##name>(m_Gipa(m_VkInstance, "vk" #name))
    LOAD_INST(GetDeviceProcAddr);
    LOAD_INST(DestroyInstance);
    LOAD_INST(GetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(GetPhysicalDeviceProperties);
    LOAD_INST(GetPhysicalDeviceFeatures2);
    LOAD_INST(EnumerateDeviceExtensionProperties);
    LOAD_INST(GetPhysicalDeviceMemoryProperties);
#undef LOAD_INST

    XrVulkanGraphicsDeviceGetInfoKHR dgi = xrStruct<XrVulkanGraphicsDeviceGetInfoKHR>(XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR);
    dgi.systemId = m_SystemId;
    dgi.vulkanInstance = m_VkInstance;
    r = pfnGetDev(m_Instance, &dgi, &m_VkPhysicalDevice);
    if (XR_FAILED(r) || m_VkPhysicalDevice == VK_NULL_HANDLE) {
        *error = QStringLiteral("xrGetVulkanGraphicsDevice2KHR: %1").arg(xrResultStr(m_Instance, r));
        return false;
    }

    uint32_t qfCount = 0;
    s_Vk.GetPhysicalDeviceQueueFamilyProperties(m_VkPhysicalDevice, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    s_Vk.GetPhysicalDeviceQueueFamilyProperties(m_VkPhysicalDevice, &qfCount, qfs.data());
    bool found = false;
    for (uint32_t i = 0; i < qfCount; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            m_QueueFamily = i;
            found = true;
            break;
        }
    }
    if (!found) {
        *error = QStringLiteral("no graphics queue family on the runtime's GPU");
        return false;
    }

    VkPhysicalDeviceProperties pdp;
    std::memset(&pdp, 0, sizeof(pdp));
    s_Vk.GetPhysicalDeviceProperties(m_VkPhysicalDevice, &pdp);
    if (pyroWave13 && (pdp.apiVersion < VK_API_VERSION_1_3 || s_Vk.GetPhysicalDeviceFeatures2 == nullptr)) {
        *error = QStringLiteral("GPU is below Vulkan 1.3");
        return false;
    }

    // X2：device 擴充與 features 依 libplacebo（pl_vulkan_import）需求啟用——required 必須全開，
    // recommended 有支援就開；外部記憶體擴充給 Linux／Frame 的 DRM_PRIME 匯入。只在 Vulkan 1.2
    // 以上掛 Vulkan11／12 feature 結構（libplacebo 最低 1.2，不足時 XrVideo 會失敗並退回平面）。
    const bool use12 = api >= VK_API_VERSION_1_2 && pdp.apiVersion >= VK_API_VERSION_1_2 && s_Vk.GetPhysicalDeviceFeatures2 != nullptr;
    VkPhysicalDeviceFeatures2 sup2 = vkStruct<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    VkPhysicalDeviceVulkan11Features sup11 = vkStruct<VkPhysicalDeviceVulkan11Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
    VkPhysicalDeviceVulkan12Features sup12 = vkStruct<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    m_EnFeat2 = vkStruct<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    m_EnF11 = vkStruct<VkPhysicalDeviceVulkan11Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
    m_EnF12 = vkStruct<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    VkPhysicalDeviceVulkan13Features sup13 = vkStruct<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    m_EnF13 = vkStruct<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    m_HaveFeatureChain = false;
    int missingRequired = 0;
    if (use12) {
        sup2.pNext = &sup11;
        sup11.pNext = &sup12;
        if (pyroWave13) {
            sup12.pNext = &sup13;
        }
        s_Vk.GetPhysicalDeviceFeatures2(m_VkPhysicalDevice, &sup2);
        m_EnFeat2.pNext = &m_EnF11;
        m_EnF11.pNext = &m_EnF12;
        FeatureSlot featSlots[] = {
            {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, reinterpret_cast<VkBaseOutStructure*>(&m_EnFeat2),
             reinterpret_cast<const VkBaseOutStructure*>(&sup2), sizeof(VkPhysicalDeviceFeatures2)},
            {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, reinterpret_cast<VkBaseOutStructure*>(&m_EnF11),
             reinterpret_cast<const VkBaseOutStructure*>(&sup11), sizeof(VkPhysicalDeviceVulkan11Features)},
            {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, reinterpret_cast<VkBaseOutStructure*>(&m_EnF12),
             reinterpret_cast<const VkBaseOutStructure*>(&sup12), sizeof(VkPhysicalDeviceVulkan12Features)},
        };
#ifdef HAVE_XR_VIDEO
        mergeFeatureChain(reinterpret_cast<const VkBaseInStructure*>(&pl_vulkan_required_features), featSlots, 3, &missingRequired);
        mergeFeatureChain(reinterpret_cast<const VkBaseInStructure*>(&pl_vulkan_recommended_features), featSlots, 3, nullptr);
#endif
        // X1 已開的兩項（沒有 libplacebo 的建置也保留）
        if (sup12.timelineSemaphore) m_EnF12.timelineSemaphore = VK_TRUE;
        if (sup12.hostQueryReset) m_EnF12.hostQueryReset = VK_TRUE;
#ifdef Q_OS_ANDROID
        if (sup11.samplerYcbcrConversion) m_EnF11.samplerYcbcrConversion = VK_TRUE;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-QUEST-XR] Vulkan version: min=%u.%u max=%u.%u loader=%u.%u chosen=%u.%u device=\"%s\" devApi=%u.%u ycbcr=%d",
                    VK_VERSION_MAJOR(minApi), VK_VERSION_MINOR(minApi),
                    VK_VERSION_MAJOR(maxApi), VK_VERSION_MINOR(maxApi),
                    VK_VERSION_MAJOR(loaderApi), VK_VERSION_MINOR(loaderApi),
                    VK_VERSION_MAJOR(api), VK_VERSION_MINOR(api),
                    pdp.deviceName, VK_VERSION_MAJOR(pdp.apiVersion), VK_VERSION_MINOR(pdp.apiVersion),
                    sup11.samplerYcbcrConversion ? 1 : 0);
#endif
        m_HaveFeatureChain = true;
        if (pyroWave13) {
            // §PYROWAVE-XR-ZC：PyroWave 解碼器（compute path）與 FFmpeg Vulkan 幀要的功能，同 PlVkRenderer 的 pwFeatures。
            // 不支援的不開；少任何一項就不標 ready，PyroWave 走拷貝版（device 照用）
            m_EnF12.pNext = &m_EnF13;
            int pwMissing = 0;
            auto want = [&pwMissing](VkBool32 sup, VkBool32& en) {
                if (sup) en = VK_TRUE; else pwMissing++;
            };
            want(sup13.subgroupSizeControl, m_EnF13.subgroupSizeControl);
            want(sup13.computeFullSubgroups, m_EnF13.computeFullSubgroups);
            want(sup13.synchronization2, m_EnF13.synchronization2);
            want(sup12.storageBuffer8BitAccess, m_EnF12.storageBuffer8BitAccess);
            want(sup12.shaderFloat16, m_EnF12.shaderFloat16);
            want(sup12.timelineSemaphore, m_EnF12.timelineSemaphore);
            want(sup11.storageBuffer16BitAccess, m_EnF11.storageBuffer16BitAccess);
            want(sup2.features.shaderInt16, m_EnFeat2.features.shaderInt16);
            want(sup2.features.shaderStorageImageExtendedFormats, m_EnFeat2.features.shaderStorageImageExtendedFormats);
            want(sup2.features.shaderStorageImageWriteWithoutFormat, m_EnFeat2.features.shaderStorageImageWriteWithoutFormat);
            m_PyroWaveVk13 = pwMissing == 0;
            if (pwMissing != 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PYROWAVE-ZC] XR GPU lacks %d PyroWave feature(s) - PyroWave will use the copy path", pwMissing);
            }
        }
    }

    // device 擴充：固定清單 ∩ 裝置支援（刻意不照抄 pl_vulkan_recommended_extensions——其中有些依賴
    // swapchain／video 擴充，沒一起開會讓 device 建立失敗）
    m_DevExts.clear();
    {
        static const char* const kWantDevExts[] = {
            "VK_KHR_push_descriptor",
            "VK_EXT_external_memory_host",
            "VK_KHR_external_memory_fd",
#ifdef Q_OS_ANDROID
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
#else
            "VK_EXT_external_memory_dma_buf",
            "VK_EXT_image_drm_format_modifier",
            "VK_EXT_physical_device_drm",
#endif
            "VK_KHR_external_semaphore_fd",
            "VK_KHR_image_format_list",
        };
        uint32_t extCount = 0;
        std::vector<VkExtensionProperties> avail;
        if (s_Vk.EnumerateDeviceExtensionProperties != nullptr &&
            s_Vk.EnumerateDeviceExtensionProperties(m_VkPhysicalDevice, nullptr, &extCount, nullptr) == VK_SUCCESS) {
            avail.resize(extCount);
            s_Vk.EnumerateDeviceExtensionProperties(m_VkPhysicalDevice, nullptr, &extCount, avail.data());
        }
        for (const char* want : kWantDevExts) {
            for (const VkExtensionProperties& e : avail) {
                if (std::strcmp(e.extensionName, want) == 0) {
                    m_DevExts.push_back(want);
                    break;
                }
            }
        }
    }

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = vkStruct<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qci.queueFamilyIndex = m_QueueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = vkStruct<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(m_DevExts.size());
    dci.ppEnabledExtensionNames = m_DevExts.empty() ? nullptr : m_DevExts.data();
    if (m_HaveFeatureChain) {
        dci.pNext = &m_EnFeat2;  // features 走 pNext（pEnabledFeatures 必須為 null）
    }

    XrVulkanDeviceCreateInfoKHR xdci = xrStruct<XrVulkanDeviceCreateInfoKHR>(XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR);
    xdci.systemId = m_SystemId;
    xdci.pfnGetInstanceProcAddr = m_Gipa;
    xdci.vulkanPhysicalDevice = m_VkPhysicalDevice;
    xdci.vulkanCreateInfo = &dci;
    // §VR-GPU-PRIO（2026-10-29，dev）：影像的 GPU 工作（轉色約 0.64 ms）在頭盔上實際要 2.3 ms 才做完——送出的相位剛好在
    // SteamVR 合成器用 GPU 的時候（送出 5.7 ms／做完 1.05 ms，週期 6.94），排在它後面。試著把這個 queue 的全域優先權拉高。
    // 驅動不給（VK_ERROR_NOT_PERMITTED，msm 的高優先權 submitqueue 可能要 CAP_SYS_NICE）就照原本的建
    VkDeviceQueueGlobalPriorityCreateInfoEXT qprio = vkStruct<VkDeviceQueueGlobalPriorityCreateInfoEXT>(
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT);
    bool prioOn = false;
    if (m_Options.gpuQueuePriority > 0 && s_Vk.EnumerateDeviceExtensionProperties != nullptr) {
        uint32_t n = 0;
        std::vector<VkExtensionProperties> exts;
        if (s_Vk.EnumerateDeviceExtensionProperties(m_VkPhysicalDevice, nullptr, &n, nullptr) == VK_SUCCESS) {
            exts.resize(n);
            s_Vk.EnumerateDeviceExtensionProperties(m_VkPhysicalDevice, nullptr, &n, exts.data());
        }
        for (const VkExtensionProperties& e : exts) {
            if (std::strcmp(e.extensionName, VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME) == 0) {
                prioOn = true;
                break;
            }
        }
        if (prioOn) {
            qprio.globalPriority = m_Options.gpuQueuePriority >= 2 ? VK_QUEUE_GLOBAL_PRIORITY_REALTIME_EXT
                                                                   : VK_QUEUE_GLOBAL_PRIORITY_HIGH_EXT;
            qci.pNext = &qprio;
            m_DevExts.push_back(VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME);
            dci.enabledExtensionCount = static_cast<uint32_t>(m_DevExts.size());
            dci.ppEnabledExtensionNames = m_DevExts.data();
        }
    }
    // §XR-FEATCHAIN（2026-11-14）：xrCreateVulkanDeviceKHR 會改我們交給它的 feature 鏈。Frame 上的 SteamVR 把它自己
    // stack 上的一個結構接在鏈尾（m_EnF12.pNext 從 null 變成一個 stack 位址），返回後不拿掉。這條鏈之後還要交給
    // libplacebo（pl_vulkan_import 會一路走到鏈尾）與 FFmpeg 的 Vulkan hwcontext，走到那個已經失效的節點時讀到什麼，
    // 全看那塊 stack 後來被誰用過：2.0.187 之前碰巧都讀到「鏈結束」，2.0.188 dev 讀到一段 log 文字，XR 啟動時就當掉
    // （core：下一個節點的位址＝0x6e726157，"Warn"）。所以每次呼叫返回都照我們自己的四個結構重新串一次——重試之前
    // 也要，runtime 會再走一次這條鏈。runtime 改過的各個 VkBool32 留著（device 實際開了什麼就回報什麼）
    bool featChainTouched = false;
    const auto relinkFeatureChain = [&]() {
        if (!m_HaveFeatureChain) {
            return;
        }
        void* const f12Next = pyroWave13 ? static_cast<void*>(&m_EnF13) : nullptr;
        if (m_EnFeat2.pNext != &m_EnF11 || m_EnF11.pNext != &m_EnF12 || m_EnF12.pNext != f12Next || m_EnF13.pNext != nullptr) {
            featChainTouched = true;
        }
        m_EnFeat2.pNext = &m_EnF11;
        m_EnF11.pNext = &m_EnF12;
        m_EnF12.pNext = f12Next;
        m_EnF13.pNext = nullptr;
    };
    r = pfnCreateDev(m_Instance, &xdci, &m_VkDevice, &vr);
    relinkFeatureChain();
    if (prioOn && (XR_FAILED(r) || vr != VK_SUCCESS)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] GPU queue priority %s refused (xr=%d vk=%d) - creating the device at the default priority",
                    m_Options.gpuQueuePriority >= 2 ? "realtime" : "high", static_cast<int>(r), static_cast<int>(vr));
        prioOn = false;
        qci.pNext = nullptr;
        m_DevExts.pop_back();
        dci.enabledExtensionCount = static_cast<uint32_t>(m_DevExts.size());
        dci.ppEnabledExtensionNames = m_DevExts.empty() ? nullptr : m_DevExts.data();
        m_VkDevice = VK_NULL_HANDLE;
        vr = VK_SUCCESS;
        r = pfnCreateDev(m_Instance, &xdci, &m_VkDevice, &vr);
        relinkFeatureChain();
    }
    if (XR_FAILED(r) || vr != VK_SUCCESS) {
        m_VkDevice = VK_NULL_HANDLE;
        *error = QStringLiteral("xrCreateVulkanDeviceKHR: %1 vk=%2").arg(xrResultStr(m_Instance, r)).arg(static_cast<int>(vr));
        return false;
    }
    if (featChainTouched) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] vulkan: the runtime changed the device feature chain it was given - restored to our own structures");
    }
    if (prioOn) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] GPU queue priority: %s",
                    m_Options.gpuQueuePriority >= 2 ? "realtime" : "high");
    }

#define LOAD_DEV(name) s_Vk.name = reinterpret_cast<PFN_vk##name>(s_Vk.GetDeviceProcAddr(m_VkDevice, "vk" #name))
    LOAD_DEV(DestroyDevice);
    LOAD_DEV(GetDeviceQueue);
    LOAD_DEV(DeviceWaitIdle);
    LOAD_DEV(CreateCommandPool);
    LOAD_DEV(DestroyCommandPool);
    LOAD_DEV(AllocateCommandBuffers);
    LOAD_DEV(BeginCommandBuffer);
    LOAD_DEV(EndCommandBuffer);
    LOAD_DEV(ResetCommandBuffer);
    LOAD_DEV(CmdPipelineBarrier);
    LOAD_DEV(CmdClearColorImage);
    LOAD_DEV(QueueSubmit);
    LOAD_DEV(CreateFence);
    LOAD_DEV(DestroyFence);
    LOAD_DEV(WaitForFences);
    s_Vk.WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(s_Vk.GetDeviceProcAddr(m_VkDevice, "vkWaitSemaphores"));
    if (s_Vk.WaitSemaphores == nullptr) {
        s_Vk.WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(s_Vk.GetDeviceProcAddr(m_VkDevice, "vkWaitSemaphoresKHR"));
    }
    LOAD_DEV(ResetFences);
    LOAD_DEV(CreateBuffer);
    LOAD_DEV(DestroyBuffer);
    LOAD_DEV(GetBufferMemoryRequirements);
    LOAD_DEV(AllocateMemory);
    LOAD_DEV(FreeMemory);
    LOAD_DEV(BindBufferMemory);
    LOAD_DEV(MapMemory);
    LOAD_DEV(UnmapMemory);
    LOAD_DEV(CmdCopyBufferToImage);
#undef LOAD_DEV

    s_Vk.GetDeviceQueue(m_VkDevice, m_QueueFamily, 0, &m_Queue);

    VkCommandPoolCreateInfo pci = vkStruct<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = m_QueueFamily;
    if (s_Vk.CreateCommandPool(m_VkDevice, &pci, nullptr, &m_CmdPool) != VK_SUCCESS) {
        *error = QStringLiteral("vkCreateCommandPool failed");
        return false;
    }
    VkCommandBufferAllocateInfo cai = vkStruct<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    cai.commandPool = m_CmdPool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kUploadSlots;  // §VRDUAL-2B
    VkCommandBuffer cmds[kUploadSlots] = {};
    if (s_Vk.AllocateCommandBuffers(m_VkDevice, &cai, cmds) != VK_SUCCESS) {
        *error = QStringLiteral("vkAllocateCommandBuffers failed");
        return false;
    }
    VkFenceCreateInfo fci = vkStruct<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    for (int i = 0; i < kUploadSlots; i++) {
        m_Upload[i].cmd = cmds[i];
        m_Upload[i].pending = false;
        if (s_Vk.CreateFence(m_VkDevice, &fci, nullptr, &m_Upload[i].fence) != VK_SUCCESS) {
            *error = QStringLiteral("vkCreateFence failed");
            return false;
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] vulkan: gpu=\"%s\" api=%u.%u (runtime %u.%u-%u.%u) queueFamily=%u timeline=%d devExts=%d missingRequiredFeatures=%d pyroWave=%d",
                pdp.deviceName, VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api),
                VK_API_VERSION_MAJOR(minApi), VK_API_VERSION_MINOR(minApi),
                VK_API_VERSION_MAJOR(maxApi), VK_API_VERSION_MINOR(maxApi),
                m_QueueFamily, m_HaveFeatureChain ? static_cast<int>(m_EnF12.timelineSemaphore) : 0,
                static_cast<int>(m_DevExts.size()), missingRequired, m_PyroWaveVk13 ? 1 : 0);
    return true;
}

bool XrContext::createSession(QString* error)
{
    XrGraphicsBindingVulkan2KHR binding = xrStruct<XrGraphicsBindingVulkan2KHR>(XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR);
    binding.instance = m_VkInstance;
    binding.physicalDevice = m_VkPhysicalDevice;
    binding.device = m_VkDevice;
    binding.queueFamilyIndex = m_QueueFamily;
    binding.queueIndex = 0;

    XrSessionCreateInfo sci = xrStruct<XrSessionCreateInfo>(XR_TYPE_SESSION_CREATE_INFO);
    sci.next = &binding;
    sci.systemId = m_SystemId;
    XrResult r = xrCreateSession(m_Instance, &sci, &m_Session);
    if (XR_FAILED(r)) {
        m_Session = XR_NULL_HANDLE;
        *error = QStringLiteral("xrCreateSession: %1").arg(xrResultStr(m_Instance, r));
        return false;
    }

    uint32_t n = 0;
    xrEnumerateReferenceSpaces(m_Session, 0, &n, nullptr);
    std::vector<XrReferenceSpaceType> spaces(n);
    xrEnumerateReferenceSpaces(m_Session, n, &n, spaces.data());
    m_ReferenceSpaces.clear();
    for (XrReferenceSpaceType t : spaces) {
        switch (t) {
        case XR_REFERENCE_SPACE_TYPE_VIEW: m_ReferenceSpaces << QStringLiteral("VIEW"); break;
        case XR_REFERENCE_SPACE_TYPE_LOCAL: m_ReferenceSpaces << QStringLiteral("LOCAL"); break;
        case XR_REFERENCE_SPACE_TYPE_STAGE: m_ReferenceSpaces << QStringLiteral("STAGE"); break;
        case kRefSpaceLocalFloor: m_ReferenceSpaces << QStringLiteral("LOCAL_FLOOR"); break;
        default: m_ReferenceSpaces << QStringLiteral("0x%1").arg(static_cast<int>(t), 0, 16); break;
        }
    }

    // X1 一律 LOCAL（STAGE／LOCAL_FLOOR 的優先順序在 X3／M4a 決定，這裡只記錄支援清單）
    XrReferenceSpaceCreateInfo rci = xrStruct<XrReferenceSpaceCreateInfo>(XR_TYPE_REFERENCE_SPACE_CREATE_INFO);
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rci.poseInReferenceSpace.orientation.w = 1.0f;
    r = xrCreateReferenceSpace(m_Session, &rci, &m_LocalSpace);
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrCreateReferenceSpace(LOCAL): %1").arg(xrResultStr(m_Instance, r));
        return false;
    }
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (XR_FAILED(xrCreateReferenceSpace(m_Session, &rci, &m_ViewSpace))) {
        m_ViewSpace = XR_NULL_HANDLE;  // head-locked quad 用；X1 不強制
    }

    // M4a R1：PCVR 的追蹤／投影參考空間 STAGE → LOCAL_FLOOR → LOCAL（設計「參考空間」）
    m_TrackSpaceName.clear();
    m_HavePlayArea = false;
    m_PlayAreaWidthM = 0.0f;
    m_PlayAreaHeightM = 0.0f;
    m_BoundsCheckedAt = 0;
    m_BoundsW = m_BoundsH = 0.0f;
    m_HeadOutside = false;
    m_BoundsKind = 0xff;
    m_HeadTrack.reset();
    m_InsetsFocusOff = false;
    if (m_Options.pcvr) {
        if (m_ViewSpace == XR_NULL_HANDLE) {
            *error = QStringLiteral("PCVR needs the VIEW reference space");
            return false;
        }
        const bool haveStage = std::find(spaces.begin(), spaces.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != spaces.end();
        const bool haveFloor = std::find(spaces.begin(), spaces.end(), kRefSpaceLocalFloor) != spaces.end();
        struct Cand { XrReferenceSpaceType t; const char* name; bool ok; };
        const Cand cands[] = {{XR_REFERENCE_SPACE_TYPE_STAGE, "STAGE", haveStage},
                              {kRefSpaceLocalFloor, "LOCAL_FLOOR", haveFloor},
                              {XR_REFERENCE_SPACE_TYPE_LOCAL, "LOCAL", true}};
        for (const Cand& c : cands) {
            if (!c.ok) {
                continue;
            }
            rci.referenceSpaceType = c.t;
            if (XR_SUCCEEDED(xrCreateReferenceSpace(m_Session, &rci, &m_TrackSpace))) {
                m_TrackSpaceName = QString::fromLatin1(c.name);
                if (c.t == XR_REFERENCE_SPACE_TYPE_STAGE) {
                    XrExtent2Df extent = {};
                    const XrResult rExt = xrGetReferenceSpaceBoundsRect(m_Session, XR_REFERENCE_SPACE_TYPE_STAGE, &extent);
                    if (rExt == XR_SUCCESS &&
                        extent.width >= (VIPLE_VR_PLAYAREA_MIN_MM / 1000.0f) &&
                        extent.width <= (VIPLE_VR_PLAYAREA_MAX_MM / 1000.0f) &&
                        extent.height >= (VIPLE_VR_PLAYAREA_MIN_MM / 1000.0f) &&
                        extent.height <= (VIPLE_VR_PLAYAREA_MAX_MM / 1000.0f)) {
                        m_HavePlayArea = true;
                        m_PlayAreaWidthM = extent.width;
                        m_PlayAreaHeightM = extent.height;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-XR] STAGE play area bounds: %.2f x %.2f m",
                                    extent.width, extent.height);
                    } else {
                        m_HavePlayArea = false;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-XR] STAGE play area bounds unavailable or out of range (res=%d, w=%.2f, h=%.2f)",
                                    static_cast<int>(rExt), extent.width, extent.height);
                    }
                }
                break;
            }
            m_TrackSpace = XR_NULL_HANDLE;
        }
        if (m_TrackSpace == XR_NULL_HANDLE) {
            *error = QStringLiteral("PCVR: no usable tracking reference space");
            return false;
        }
        uint32_t vc = 0;
        xrEnumerateViewConfigurationViews(m_Instance, m_SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vc, nullptr);
        if (vc >= 2) {
            std::vector<XrViewConfigurationView> v(vc, xrStruct<XrViewConfigurationView>(XR_TYPE_VIEW_CONFIGURATION_VIEW));
            if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(m_Instance, m_SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                              vc, &vc, v.data()))) {
                m_RecW = v[0].recommendedImageRectWidth;
                m_RecH = v[0].recommendedImageRectHeight;
            }
        }
    }

    m_RequestedHz = 0.0f;
    if (m_HasRefreshRate) {
        auto pfnRate = xrProc<PFN_xrGetDisplayRefreshRateFB>(m_Instance, "xrGetDisplayRefreshRateFB");
        if (pfnRate) {
            float hz = 0.0f;
            pfnRate(m_Session, &hz);
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_RefreshHz = hz;
        }
        // M4a 收尾（Frame 實測）：xrGetDisplayRefreshRateFB 回 120、實際 predictedDisplayPeriod 卻是 13.89 ms
        // （72 Hz），/launch 照 120 要、server 白做工。這裡明確要求一個可用值（最接近 preferredRefreshHz），
        // waitViews 再以量到的週期把關。
        auto pfnEnum = xrProc<PFN_xrEnumerateDisplayRefreshRatesFB>(m_Instance, "xrEnumerateDisplayRefreshRatesFB");
        auto pfnReq = xrProc<PFN_xrRequestDisplayRefreshRateFB>(m_Instance, "xrRequestDisplayRefreshRateFB");
        uint32_t n = 0;
        if (m_Options.preferredRefreshHz != 0.0f && pfnEnum && pfnReq && XR_SUCCEEDED(pfnEnum(m_Session, 0, &n, nullptr)) &&
            n > 0) {
            std::vector<float> rates(n, 0.0f);
            if (XR_SUCCEEDED(pfnEnum(m_Session, n, &n, rates.data())) && n > 0) {
                rates.resize(n);
                const bool wantHighest = m_Options.preferredRefreshHz < 0.0f;
                float best = rates[0];
                QStringList names;
                for (float r : rates) {
                    names << QString::number(static_cast<double>(r), 'f', 1);
                    if (wantHighest) {
                        best = std::max(best, r);
                    }
                    else {
                        const float want = m_Options.preferredRefreshHz;
                        const float dr = std::fabs(r - want), db = std::fabs(best - want);
                        if (dr < db || (dr == db && r > best)) {
                            best = r;
                        }
                    }
                }
                // 「最高」換成實際值：之後的週期把關、§XR-REFRESH-LATE 重新要求、更新率階梯都照這個數字走
                if (wantHighest) {
                    m_Options.preferredRefreshHz = best;
                }
                const float want = m_Options.preferredRefreshHz;
                const XrResult rr = pfnReq(m_Session, best);
                if (XR_SUCCEEDED(rr)) {
                    m_RequestedHz = best;
                }
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-XR] display refresh rates=[%s] current=%.1f Hz -> requested %.1f Hz (want %s): %s",
                            qUtf8Printable(names.join(QLatin1Char(','))), static_cast<double>(m_RefreshHz),
                            static_cast<double>(best),
                            wantHighest ? "highest" : qUtf8Printable(QString::number(static_cast<double>(want), 'f', 1)),
                            qUtf8Printable(xrResultStr(m_Instance, rr)));
            }
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] session created: spaces=[%s] refresh=%.1f Hz",
                qUtf8Printable(m_ReferenceSpaces.join(QLatin1Char(','))), static_cast<double>(m_RefreshHz));
    return true;
}

bool XrContext::createQuadSwapchain(QString* error)
{
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(m_Session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    xrEnumerateSwapchainFormats(m_Session, n, &n, formats.data());
    const int64_t preferred[] = {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB,
                                 VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
    m_QuadFormat = 0;
    for (int64_t want : preferred) {
        if (std::find(formats.begin(), formats.end(), want) != formats.end()) {
            m_QuadFormat = want;
            break;
        }
    }
    if (m_QuadFormat == 0) {
        if (formats.empty()) {
            *error = QStringLiteral("runtime offers no swapchain formats");
            return false;
        }
        m_QuadFormat = formats[0];
    }

    XrSwapchainCreateInfo ci = xrStruct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = m_QuadFormat;
    ci.sampleCount = 1;
    ci.width = m_Options.quadWidth;
    ci.height = m_Options.quadHeight;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrResult r = xrCreateSwapchain(m_Session, &ci, &m_QuadSwapchain);
    if (XR_FAILED(r)) {
        m_QuadSwapchain = XR_NULL_HANDLE;
        *error = QStringLiteral("xrCreateSwapchain(quad %1x%2 fmt=%3): %4")
                     .arg(ci.width).arg(ci.height).arg(m_QuadFormat).arg(xrResultStr(m_Instance, r));
        return false;
    }
    xrEnumerateSwapchainImages(m_QuadSwapchain, 0, &m_QuadImageCount, nullptr);
    std::vector<XrSwapchainImageVulkan2KHR> imgs(m_QuadImageCount,
                                                 xrStruct<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
    r = xrEnumerateSwapchainImages(m_QuadSwapchain, m_QuadImageCount, &m_QuadImageCount,
                                   reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    // §REVIEW-1215 R075：第一次列舉失敗（張數留在 0）時第二次是容量 0 的查詢、會成功並回報實際張數；比配好的多就當失敗，不讀空的 imgs
    if (XR_FAILED(r) || m_QuadImageCount == 0 || m_QuadImageCount > imgs.size()) {
        *error = QStringLiteral("xrEnumerateSwapchainImages: %1").arg(xrResultStr(m_Instance, r));
        return false;
    }
    m_QuadImages = new VkImage[m_QuadImageCount];
    for (uint32_t i = 0; i < m_QuadImageCount; i++) {
        m_QuadImages[i] = imgs[i].image;
    }

    // X3：stale 狀態 quad（小色條）。建不起來不影響 session，只是沒有 stale 提示
    ci.width = kStatusW;
    ci.height = kStatusH;
    r = xrCreateSwapchain(m_Session, &ci, &m_StatusSwapchain);
    if (XR_SUCCEEDED(r)) {
        xrEnumerateSwapchainImages(m_StatusSwapchain, 0, &m_StatusImageCount, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> simgs(m_StatusImageCount,
                                                      xrStruct<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
        r = xrEnumerateSwapchainImages(m_StatusSwapchain, m_StatusImageCount, &m_StatusImageCount,
                                       reinterpret_cast<XrSwapchainImageBaseHeader*>(simgs.data()));
        if (XR_SUCCEEDED(r) && m_StatusImageCount > 0 && m_StatusImageCount <= simgs.size()) {  // §REVIEW-1215 R075：同上，不讀空的 simgs
            m_StatusImages = new VkImage[m_StatusImageCount];
            for (uint32_t i = 0; i < m_StatusImageCount; i++) {
                m_StatusImages[i] = simgs[i].image;
            }
        }
        else {
            xrDestroySwapchain(m_StatusSwapchain);
            m_StatusSwapchain = XR_NULL_HANDLE;
            m_StatusImageCount = 0;
        }
    }
    else {
        m_StatusSwapchain = XR_NULL_HANDLE;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] status quad swapchain unavailable: %s",
                    xrResultStr(m_Instance, r).toUtf8().constData());
    }

    // X4：指標 quad（黑白棋盤格小方塊）。建不起來只是沒有指標，輸入照常
    ci.width = kPointerPx;
    ci.height = kPointerPx;
    r = xrCreateSwapchain(m_Session, &ci, &m_PointerSwapchain);
    if (XR_SUCCEEDED(r)) {
        xrEnumerateSwapchainImages(m_PointerSwapchain, 0, &m_PointerImageCount, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> pimgs(m_PointerImageCount,
                                                      xrStruct<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
        r = xrEnumerateSwapchainImages(m_PointerSwapchain, m_PointerImageCount, &m_PointerImageCount,
                                       reinterpret_cast<XrSwapchainImageBaseHeader*>(pimgs.data()));
        if (XR_SUCCEEDED(r) && m_PointerImageCount > 0 && m_PointerImageCount <= pimgs.size()) {  // §REVIEW-1215 R075：同上，不讀空的 pimgs
            m_PointerImages = new VkImage[m_PointerImageCount];
            for (uint32_t i = 0; i < m_PointerImageCount; i++) {
                m_PointerImages[i] = pimgs[i].image;
            }
        }
        else {
            xrDestroySwapchain(m_PointerSwapchain);
            m_PointerSwapchain = XR_NULL_HANDLE;
            m_PointerImageCount = 0;
        }
    }
    else {
        m_PointerSwapchain = XR_NULL_HANDLE;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] pointer quad swapchain unavailable: %s",
                    xrResultStr(m_Instance, r).toUtf8().constData());
    }

    // §VR-LOWBATT：低電量圖示（每種 XR 模式都有）。建不起來只是看不到圖示
    createSolidSwapchain(static_cast<uint32_t>(kBattW), static_cast<uint32_t>(kBattH), &m_BattSwapchain, &m_BattImages,
                         &m_BattImageCount, "battery icon");

    // §VR-PADMODE：提示（§XR-PADMODE 起 2D 串流也用）。建不起來只是看不到提示
    createSolidSwapchain(static_cast<uint32_t>(kToastW), static_cast<uint32_t>(kToastH), &m_ToastSwapchain, &m_ToastImages,
                         &m_ToastImageCount, "notice");

    // §VR-DUAL-INTRO：一卡一眼的過場面板（只有 PCVR；建不起來只是沒有過場）
    if (m_Options.pcvr) {
        createSolidSwapchain(static_cast<uint32_t>(XrIntro::kWidth), static_cast<uint32_t>(XrIntro::kHeight), &m_IntroSwapchain, &m_IntroImages,
                             &m_IntroImageCount, "dual-GPU intro");
        // §VR-HUD：「串流狀態」面板。建不起來只是看不到面板（每 10 秒的 [VIPLE-VR-HUD] 照印）
        createSolidSwapchain(static_cast<uint32_t>(xrstatus::kImageW), static_cast<uint32_t>(xrstatus::kImageH), &m_HudSwapchain, &m_HudImages,
                             &m_HudImageCount, "stream status");
    }

    // 虛擬鍵盤：貼圖（尺寸同 XrKeyboard）＋hover／按下高亮。建不起來只是沒有鍵盤，其他照常
    {
        const XrKeyboard kb;
        createSolidSwapchain(static_cast<uint32_t>(kb.width()), static_cast<uint32_t>(kb.height()), &m_KbSwapchain,
                             &m_KbImages, &m_KbImageCount, "keyboard");
        createSolidSwapchain(8, 8, &m_KbHoverSwapchain, &m_KbHoverImages, &m_KbHoverImageCount, "keyboard hover");
        createSolidSwapchain(8, 8, &m_KbPressSwapchain, &m_KbPressImages, &m_KbPressImageCount, "keyboard press");
    }
    // §VR-PLAYER：控制列
    if (m_Options.player) {
        createSolidSwapchain(static_cast<uint32_t>(kPanelW), static_cast<uint32_t>(kPanelH), &m_PanelSwapchain, &m_PanelImages,
                             &m_PanelImageCount, "player panel");
        createSolidSwapchain(static_cast<uint32_t>(kSubW), static_cast<uint32_t>(kSubH), &m_SubSwapchain, &m_SubImages,
                             &m_SubImageCount, "player subtitle");
    }
    // §XR-HOTKEYS：XR 桌面（2D 串流）的快捷鍵說明面板。建不起來只是看不到說明
    if (!m_Options.pcvr && !m_Options.player && m_Options.shellWidth == 0) {
        createSolidSwapchain(static_cast<uint32_t>(xrhotkeys::kPanelW), static_cast<uint32_t>(xrhotkeys::kPanelH), &m_HelpSwapchain,
                             &m_HelpImages, &m_HelpImageCount, "hotkey help");
    }
    // §VR-SHELL：介面面板
    if (m_Options.shellWidth > 0 && m_Options.shellHeight > 0) {
        createSolidSwapchain(m_Options.shellWidth, m_Options.shellHeight, &m_ShellSwapchain, &m_ShellImages, &m_ShellImageCount,
                             "shell");
    }
    // M4a R1：PCVR stale 淡出（head-locked 半透明黑，預乘 alpha）
    if (m_Options.pcvr) {
        createSolidSwapchain(8, 8, &m_FadeSwapchain, &m_FadeImages, &m_FadeImageCount, "pcvr fade");
    }
#ifdef Q_OS_ANDROID
    // §VIPLE-QUEST-P3：沒有影像時的全視野黑（8×8 純色，頭部鎖定）
    createSolidSwapchain(8, 8, &m_QuestBlackSwapchain, &m_QuestBlackImages, &m_QuestBlackImageCount, "quest blank");
#endif
    return true;
}

bool XrContext::createSolidSwapchain(uint32_t w, uint32_t h, XrSwapchain* sc, VkImage** images, uint32_t* count,
                                     const char* what)
{
    XrSwapchainCreateInfo ci = xrStruct<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = m_QuadFormat;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrResult r = xrCreateSwapchain(m_Session, &ci, sc);
    if (XR_FAILED(r)) {
        *sc = XR_NULL_HANDLE;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] %s swapchain unavailable: %s", what,
                    xrResultStr(m_Instance, r).toUtf8().constData());
        return false;
    }
    xrEnumerateSwapchainImages(*sc, 0, count, nullptr);
    std::vector<XrSwapchainImageVulkan2KHR> imgs(*count, xrStruct<XrSwapchainImageVulkan2KHR>(XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR));
    r = xrEnumerateSwapchainImages(*sc, *count, count, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    if (XR_FAILED(r) || *count == 0 || *count > imgs.size()) {  // §REVIEW-1215 R075：同上，不讀空的 imgs
        xrDestroySwapchain(*sc);
        *sc = XR_NULL_HANDLE;
        *count = 0;
        return false;
    }
    *images = new VkImage[*count];
    for (uint32_t i = 0; i < *count; i++) {
        (*images)[i] = imgs[i].image;
    }
    return true;
}

bool XrContext::createActions(QString* error)
{
    if (m_Options.pcvr) {
        // M4a R2：PCVR 的控制器（grip pose、按鍵、haptic）→ 0x5506
        m_VrCtl = new XrVrControllers(m_Options.testVrInput, m_Options.inputSink.exitCombo);
        m_VrCtl->setWheel(m_Options.vrWheel, m_Options.inputSink.wheelToggled);  // §VR-WHEEL
        m_VrCtl->setStatusToggle(m_Options.inputSink.statusToggle);             // §VR-HUD
        // §VR-KBD：沒有 QGuiApplication（xr-probe）就畫不了鍵盤貼圖，不開這個功能
        if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) != nullptr) {
            m_VrCtl->setKeyboard(m_Options.inputSink.key, m_Options.testKeyboardText);
        }
        if (!m_VrCtl->create(m_Instance, m_Session, m_EnabledExtensions, error)) {
            return false;
        }
        m_ActionSet = m_VrCtl->actionSet();
        return true;
    }
    // X4：action set、actions、各 profile 綁定、attach 與 aim space 全交給 XrInput
    XrInputSink sink = m_Options.inputSink;
    if (!sink.recenter) {
        sink.recenter = [this]() { requestRecenter(); };  // §VR-RECENTER：長按選單鍵
    }
    m_Input = new XrInput(sink, m_Options.testPointer, m_Options.testKeyboardText);
    if (!m_Input->create(m_Instance, m_Session, m_EnabledExtensions, error)) {
        return false;
    }
    m_ActionSet = m_Input->actionSet();
    // §XR-PADMODE：2D 串流的方向盤模式沿用 VR 的設定（VIPLE_VR_WHEEL_ON | 轉向範圍/10）
    m_Input->setWheel((m_Options.vrWheel & 0x80) != 0, (m_Options.vrWheel & 0x7F) * 10);
    return true;
}

bool XrContext::waitForReadyAndBegin(int timeoutMs, QString* error)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!m_SessionBegun.load()) {
        if (!pollEvents()) {
            *error = QStringLiteral("session lost before READY (state=%1)").arg(QLatin1String(sessionStateName(m_State.load())));
            return false;
        }
        if (m_SessionBegun.load()) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            *error = QStringLiteral("timed out after %1 ms waiting for READY (state=%2)")
                         .arg(timeoutMs).arg(QLatin1String(sessionStateName(m_State.load())));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// ── 事件與狀態機（bringUp 期間在呼叫端執行緒，之後只在 frame thread）──

bool XrContext::pollEvents()
{
    for (;;) {
        XrEventDataBuffer ev = xrStruct<XrEventDataBuffer>(XR_TYPE_EVENT_DATA_BUFFER);
        XrResult r = xrPollEvent(m_Instance, &ev);
        if (r != XR_SUCCESS) {
            break;  // XR_EVENT_UNAVAILABLE 或錯誤
        }
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] instance loss pending");
            m_Lost.store(true);
            return false;
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            handleStateChange(sc->state);
            break;
        }
        case XR_TYPE_EVENT_DATA_EVENTS_LOST:
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] runtime event queue overflowed");
            break;
        case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
            auto* rc = reinterpret_cast<XrEventDataDisplayRefreshRateChangedFB*>(&ev);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] display refresh rate changed %.1f -> %.1f Hz",
                        static_cast<double>(rc->fromDisplayRefreshRate), static_cast<double>(rc->toDisplayRefreshRate));
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_RefreshHz = rc->toDisplayRefreshRate;
            break;
        }
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
            // §VR-RECENTER（2026-11-09）：SteamVR 的重新置中（長按 Steam 鍵等）會改參考空間的原點。面板固定在 LOCAL 空間裡，
            // 原點換了它不一定會跟著到眼前（11-09 使用者：主畫面怎樣都調不到正中間）——收到就照「重新置中」重擺一次
            auto* sc = reinterpret_cast<XrEventDataReferenceSpaceChangePending*>(&ev);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] reference space %d changed (poseValid=%d) - recentering the screen",
                        static_cast<int>(sc->referenceSpaceType), sc->poseValid ? 1 : 0);
            m_Screen->requestRecenter();
            break;
        }
        case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
            if (m_Input != nullptr) {
                m_Input->onProfileChanged();
            }
            if (m_VrCtl != nullptr) {
                m_VrCtl->onProfileChanged();
            }
            break;
#ifdef Q_OS_ANDROID
        case XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT: {
            // §VIPLE-QUEST-P3：頭盔戴上／拿下（XR_EXT_user_presence）
            auto* up = reinterpret_cast<XrEventDataUserPresenceChangedEXT*>(&ev);
            const int now = up->isUserPresent ? 1 : 0;
            const int prev = m_UserPresent.exchange(now, std::memory_order_relaxed);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-QUEST-P3] headset %s: user presence %d -> %d (XR_EXT_user_presence)",
                        now ? "worn" : "taken off", prev, now);
            // §XR-OFF-TIME：拿下是離開事件；戴上代表恢復，取消還沒走到降速的那一次
            if (now == 0 && prev != 0) {
                m_OffTracker.noteLeave(steadyNowNs(), xroff::Source::Presence);
            }
            else if (now == 1) {
                m_OffTracker.noteResumed(steadyNowNs());
            }
            break;
        }
#endif
        default:
            break;
        }
    }
    const int s = m_State.load();
    return !m_Lost.load() && s != XR_SESSION_STATE_EXITING && s != XR_SESSION_STATE_LOSS_PENDING;
}

void XrContext::handleStateChange(XrSessionState state)
{
    const int oldState = m_State.load();
    const uint64_t nowNs = steadyNowNs();
    // §XR-OFF-TIME：session 離開可見／聚焦進入 IDLE 或 SYNCHRONIZED 是頭盔離開的訊號；
    // 回到可見／聚焦同樣算恢復。STOPPING 不算（那是使用者自己結束或 runtime 收回）。
    if ((state == XR_SESSION_STATE_VISIBLE || state == XR_SESSION_STATE_FOCUSED) &&
        oldState != XR_SESSION_STATE_VISIBLE && oldState != XR_SESSION_STATE_FOCUSED) {
        m_OffTracker.noteResumed(nowNs);
    }
    else if ((state == XR_SESSION_STATE_IDLE || state == XR_SESSION_STATE_SYNCHRONIZED) &&
             (oldState == XR_SESSION_STATE_VISIBLE || oldState == XR_SESSION_STATE_FOCUSED)) {
        m_OffTracker.noteLeave(nowNs, xroff::Source::State);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] session state %s -> %s",
                sessionStateName(m_State.load()), sessionStateName(state));
#ifdef Q_OS_ANDROID
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-XR] session state %s -> %s",
                sessionStateName(m_State.load()), sessionStateName(state));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-P3] session state %s -> %s userPresent=%d viewFlags=0x%llx",
                sessionStateName(m_State.load()), sessionStateName(state),
                m_UserPresent.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(m_LastViewFlags.load(std::memory_order_relaxed)));
    if (state == XR_SESSION_STATE_FOCUSED) {
        if (m_VrCtl != nullptr) {
            m_VrCtl->onProfileChanged();
        }
        if (m_Input != nullptr) {
            m_Input->onProfileChanged();
        }
    }
#endif
    if (state == XR_SESSION_STATE_VISIBLE || state == XR_SESSION_STATE_FOCUSED) {
        // §VR-LAUNCHER：GUI（父行程）讀 stderr，知道 VR 畫面什麼時候接手（決定主視窗什麼時候讓開）
        fprintf(stderr, "VIPLE-XR-STATE %s\n", sessionStateName(state));
        fflush(stderr);
    }
    m_State.store(state);
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_Stats.currentState = state;
        if (state <= XR_SESSION_STATE_FOCUSED && state > m_Stats.highestState) {
            m_Stats.highestState = state;
        }
    }
    switch (state) {
    case XR_SESSION_STATE_READY: {
        XrSessionBeginInfo bi = xrStruct<XrSessionBeginInfo>(XR_TYPE_SESSION_BEGIN_INFO);
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        XrResult r = xrBeginSession(m_Session, &bi);
        if (XR_SUCCEEDED(r)) {
            m_SessionBegun.store(true);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] xrBeginSession: %s",
                        qUtf8Printable(xrResultStr(m_Instance, r)));
        }
        break;
    }
    case XR_SESSION_STATE_STOPPING:
        // §XR-EXIT-LOG：STOPPING 到 xrEndSession 的時刻（正常結束與 runtime 發起的結束都記）
        m_ExitTrace.stoppingNs = steadyNowNs();
        if (m_SessionBegun.load()) {
            m_ExitTrace.endSessionStartNs = steadyNowNs();
            xrEndSession(m_Session);
            m_ExitTrace.endSessionReturnNs = steadyNowNs();
            m_ExitTrace.endSessionForced = false;
            m_SessionBegun.store(false);
        }
        break;
    case XR_SESSION_STATE_LOSS_PENDING:
        m_Lost.store(true);
        break;
    default:
        break;
    }
}

// §XR-EXIT-PREP：送一個空的 VkQueueSubmit 帶 fence，最多等 timeoutNs，確認之前的 GPU 工作都做完。
// 用同一個 m_QueueMutex 序列化 submit；WaitForFences 在外面等，不擋住別的執行緒拿鎖。
// 回傳值見標頭；失敗時 fence 刻意不 destroy（可能仍被 GPU 參照，同 destroyAll 的處理）。
int XrContext::probeQueueIdle(uint64_t timeoutNs, uint64_t* waitedNs)
{
    if (waitedNs != nullptr) {
        *waitedNs = 0;
    }
    if (m_VkDevice == VK_NULL_HANDLE || m_Queue == VK_NULL_HANDLE || !s_Vk.CreateFence || !s_Vk.QueueSubmit ||
        !s_Vk.WaitForFences || !s_Vk.DestroyFence) {
        return 0;
    }
    const uint64_t t0 = steadyNowNs();
    VkFenceCreateInfo fci = vkStruct<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    VkFence idle = VK_NULL_HANDLE;
    if (s_Vk.CreateFence(m_VkDevice, &fci, nullptr, &idle) != VK_SUCCESS) {
        if (waitedNs != nullptr) {
            *waitedNs = steadyNowNs() - t0;
        }
        return 0;
    }
    VkResult sr;
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        sr = s_Vk.QueueSubmit(m_Queue, 0, nullptr, idle);
    }
    const VkResult wr = sr == VK_SUCCESS ? s_Vk.WaitForFences(m_VkDevice, 1, &idle, VK_TRUE, timeoutNs) : sr;
    if (waitedNs != nullptr) {
        *waitedNs = steadyNowNs() - t0;
    }
    if (wr == VK_SUCCESS) {
        s_Vk.DestroyFence(m_VkDevice, idle, nullptr);
        // 佇列已閒置：先前逾時留下的 idle fence 也確定做完了，一起收掉（§XR-EXIT-ORDER）。
        for (VkFence f : m_ExitPendingFences) {
            if (f != VK_NULL_HANDLE) {
                s_Vk.DestroyFence(m_VkDevice, f, nullptr);
            }
        }
        m_ExitPendingFences.clear();
        // 佇列已經閒下來，先前逾時沒等到的那一批也做完了；不清掉的話下面會因為 pending 跳過 staging 的釋放
        // fence 要一起重設：acquireUploadSlot 靠「pending＝false 時 fence 一定未 signaled」。結束前的收尾之後 frame thread
        // 還可能再上傳一次，帶著已 signaled 的 fence 送出不合法，下一次也會在 GPU 還在讀時就重用 staging
        for (UploadSlot& u : m_Upload) {
            if (!u.pending) {
                continue;
            }
            if (u.fence != VK_NULL_HANDLE && (s_Vk.ResetFences == nullptr || s_Vk.ResetFences(m_VkDevice, 1, &u.fence) != VK_SUCCESS)) {
                continue;  // 重設不了就留著 pending：之後的等待會立刻成功，照原本的路徑處理
            }
            u.pending = false;  // §VRDUAL-2B
        }
        return 1;
    }
    // 逾時或失敗：idle fence 可能仍被 GPU 參照，先記在成員裡，之後確認完成或裝置銷毀前再收。
    if (idle != VK_NULL_HANDLE) {
        m_ExitPendingFences.push_back(idle);
    }
    return wr == VK_TIMEOUT ? 2 : 3;
}

// §XR-EXIT-LOG：frame thread 每格 xrEndFrame 之後呼叫一次，留下最後幾個 layerCount 與最後一次送畫面的時刻
void XrContext::noteExitFrame(uint32_t layerCount, bool ok, uint64_t endNs)
{
    ExitTrace& t = m_ExitTrace;
    t.lastFrameEndNs = endNs;
    if (ok && layerCount > 0) {
        t.lastLayeredFrameEndNs = endNs;
    }
    t.recentLayers[t.recentHead] = ok ? static_cast<int32_t>(layerCount) : -1;
    t.recentHead = (t.recentHead + 1) % static_cast<uint32_t>(ExitTrace::kRecentFrames);
    if (t.recentCount != 0xffffffffu) {
        t.recentCount++;
    }
}

// ── frame thread ──

namespace {
// §VRDUAL-5A：兩邊都 8 對齊、長度是 8 的倍數才用 uint64 比；否則 memcmp（QImage 的 scanline 不一定 8 對齊）。
bool vipleSpanDiffers(const void* a, const void* b, size_t n)
{
    const auto pa = reinterpret_cast<uintptr_t>(a);
    const auto pb = reinterpret_cast<uintptr_t>(b);
    if (((pa | pb) & 7u) == 0 && (n & 7u) == 0) {
        const auto* wa = static_cast<const uint64_t*>(a);
        const auto* wb = static_cast<const uint64_t*>(b);
        const size_t words = n / 8;
        for (size_t i = 0; i < words; i++) {
            if (wa[i] != wb[i]) {
                return true;
            }
        }
        return false;
    }
    return n != 0 && std::memcmp(a, b, n) != 0;
}

// 相位數字與 XrContext::kXrPhaseBegin／kXrPhaseEnd 相同（那兩個是 private，這裡不能引用）。
const char* vipleXrApiName(int phase)
{
    if (phase == 2) {
        return "xrBeginFrame";
    }
    if (phase == 3) {
        return "xrEndFrame";
    }
    return "xrWaitFrame";
}
}  // namespace

// §VRDUAL-2B：兩組上傳槽。上一組送出的沒確認完成就重錄／重設 fence，頭盔驅動（turnip）的送出執行緒之後讀到被重設的
// command buffer 會在 tu_autotune::on_submit 崩潰（2026-11-02）。兩組都還 pending 才跳過上傳；有一組空的就用那一組，
// 不再每次送出後在 CPU 上等最多 1 秒。字串維持原本的 [VIPLE-XR] upload command buffer still pending，方便舊 log 搜尋。
bool XrContext::peekUploadSlot(uint64_t timeoutNs)
{
    bool anyFree = false;
    int firstPending = -1;
    for (int i = 0; i < kUploadSlots; i++) {
        const UploadSlot& u = m_Upload[i];
        if (u.cmd == VK_NULL_HANDLE || u.fence == VK_NULL_HANDLE) {
            continue;
        }
        if (!u.pending) {
            anyFree = true;
        }
        else if (firstPending < 0) {
            firstPending = i;
        }
    }
    if (anyFree) {
        if (m_CmdTimeoutLogged) {
            m_CmdTimeoutLogged = false;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] upload command buffer completed, uploads resume");
        }
        return true;
    }
    if (firstPending < 0 || s_Vk.WaitForFences == nullptr) {
        return false;
    }
    const uint64_t t0 = steadyNowNs();
    VkResult last = VK_TIMEOUT;
    bool sawFail = false;
    for (int n = 0; n < kUploadSlots; n++) {
        const int i = (firstPending + n) % kUploadSlots;
        UploadSlot& u = m_Upload[i];
        if (!u.pending || u.fence == VK_NULL_HANDLE) {
            continue;
        }
        const uint64_t wait = sawFail ? 0 : timeoutNs;
        const VkResult r = s_Vk.WaitForFences(m_VkDevice, 1, &u.fence, VK_TRUE, wait);
        if (r == VK_SUCCESS) {
            if (m_CmdTimeoutLogged) {
                m_CmdTimeoutLogged = false;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] upload command buffer completed, uploads resume");
            }
            return true;  // 不 ResetFences、不改 pending：acquireUploadSlot 才佔用
        }
        sawFail = true;
        last = r;
        if (r == VK_ERROR_DEVICE_LOST) {
            markGpuWedged("upload fence wait returned VK_ERROR_DEVICE_LOST");
            break;
        }
    }
    if (!m_CmdTimeoutLogged) {
        m_CmdTimeoutLogged = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] upload command buffer still pending after %.0f ms (vk=%d) - not reusing it, uploads skipped until it completes",
                    static_cast<double>(steadyNowNs() - t0) / 1e6, static_cast<int>(last));
    }
    return false;
}

int XrContext::acquireUploadSlot(uint64_t timeoutNs)
{
    bool usedTimeout = false;
    VkResult last = VK_TIMEOUT;
    const uint64_t t0 = steadyNowNs();
    for (int n = 0; n < kUploadSlots; n++) {
        const int i = (m_UploadCursor + n) % kUploadSlots;
        UploadSlot& u = m_Upload[i];
        if (u.cmd == VK_NULL_HANDLE || u.fence == VK_NULL_HANDLE) {
            continue;
        }
        if (u.pending) {
            if (s_Vk.WaitForFences == nullptr) {
                continue;
            }
            const uint64_t wait = usedTimeout ? 0 : timeoutNs;
            usedTimeout = true;
            const VkResult r = s_Vk.WaitForFences(m_VkDevice, 1, &u.fence, VK_TRUE, wait);
            if (r == VK_ERROR_DEVICE_LOST) {
                markGpuWedged("upload fence wait returned VK_ERROR_DEVICE_LOST");
                m_ActiveUpload = -1;
                return -1;
            }
            if (r != VK_SUCCESS) {
                last = r;
                continue;
            }
            // fence 已 signaled 才能重設再送。沒有 ResetFences 就不能重用這一槽。
            if (s_Vk.ResetFences == nullptr) {
                last = r;
                continue;
            }
            // 重設失敗時 fence 還是 signaled，拿去送出會違反規定：這一槽留著 pending，下次再試
            const VkResult reset = s_Vk.ResetFences(m_VkDevice, 1, &u.fence);
            if (reset != VK_SUCCESS) {
                last = reset;
                continue;
            }
            u.pending = false;
            if (m_CmdTimeoutLogged) {
                m_CmdTimeoutLogged = false;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] upload command buffer completed, uploads resume");
            }
        }
        m_UploadCursor = (i + 1) % kUploadSlots;
        m_ActiveUpload = i;
        return i;
    }
    if (!m_CmdTimeoutLogged) {
        m_CmdTimeoutLogged = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] upload command buffer still pending after %.0f ms (vk=%d) - not reusing it, uploads skipped until it completes",
                    static_cast<double>(steadyNowNs() - t0) / 1e6, static_cast<int>(last));
    }
    m_ActiveUpload = -1;
    return -1;
}

bool XrContext::ensureUploadStaging(int slot, VkDeviceSize bytes)
{
    if (slot < 0 || slot >= kUploadSlots || bytes == 0 || s_Vk.CreateBuffer == nullptr) {
        return false;
    }
    UploadSlot& u = m_Upload[slot];
    // 另一槽可能還 pending；只改這一槽（acquire 保證它沒在 GPU 上）。
    if (u.pending) {
        return false;
    }
    if (u.staging != VK_NULL_HANDLE && u.stagingPtr != nullptr && u.stagingSize >= bytes) {
        return true;
    }
    if (u.staging != VK_NULL_HANDLE) {
        s_Vk.UnmapMemory(m_VkDevice, u.stagingMem);
        s_Vk.DestroyBuffer(m_VkDevice, u.staging, nullptr);
        s_Vk.FreeMemory(m_VkDevice, u.stagingMem, nullptr);
        u.staging = VK_NULL_HANDLE;
        u.stagingMem = VK_NULL_HANDLE;
        u.stagingPtr = nullptr;
        u.stagingSize = 0;
    }
    VkBufferCreateInfo bci = vkStruct<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (s_Vk.CreateBuffer(m_VkDevice, &bci, nullptr, &u.staging) != VK_SUCCESS) {
        u.staging = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements req = {};
    s_Vk.GetBufferMemoryRequirements(m_VkDevice, u.staging, &req);
    VkPhysicalDeviceMemoryProperties mp = {};
    s_Vk.GetPhysicalDeviceMemoryProperties(m_VkPhysicalDevice, &mp);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
        if ((req.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want) {
            type = t;
            break;
        }
    }
    VkMemoryAllocateInfo mai = vkStruct<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (type == UINT32_MAX || s_Vk.AllocateMemory(m_VkDevice, &mai, nullptr, &u.stagingMem) != VK_SUCCESS ||
        s_Vk.BindBufferMemory(m_VkDevice, u.staging, u.stagingMem, 0) != VK_SUCCESS ||
        s_Vk.MapMemory(m_VkDevice, u.stagingMem, 0, VK_WHOLE_SIZE, 0, &u.stagingPtr) != VK_SUCCESS) {
        if (u.stagingMem != VK_NULL_HANDLE) {
            s_Vk.FreeMemory(m_VkDevice, u.stagingMem, nullptr);
        }
        s_Vk.DestroyBuffer(m_VkDevice, u.staging, nullptr);
        u.staging = VK_NULL_HANDLE;
        u.stagingMem = VK_NULL_HANDLE;
        u.stagingPtr = nullptr;
        return false;
    }
    u.stagingSize = bytes;
    return true;
}

bool XrContext::cmdIdle(uint64_t timeoutNs)
{
    return peekUploadSlot(timeoutNs);
}

void XrContext::cmdSubmitted()
{
    // §VRDUAL-2B：不再在這裡等 fence。runtime 在 xrReleaseSwapchainImage 之後自己等這條 queue 上的工作。
    if (m_ActiveUpload >= 0 && m_ActiveUpload < kUploadSlots) {
        m_Upload[m_ActiveUpload].pending = true;
    }
}

bool XrContext::clearImage(VkImage img, float r, float g, float b, float a)
{
    // §VRDUAL-2B：整張清色仍走 UNDEFINED（舊內容丟掉）。槽由 acquire 挑，不重設還在飛的那一組。
    const int slot = acquireUploadSlot(0);
    if (slot < 0) {
        return false;
    }
    UploadSlot& u = m_Upload[slot];
    s_Vk.ResetCommandBuffer(u.cmd, 0);
    VkCommandBufferBeginInfo bi = vkStruct<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    s_Vk.BeginCommandBuffer(u.cmd, &bi);

    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // XR_KHR_vulkan_enable：acquire 後影像在 COLOR_ATTACHMENT_OPTIMAL，release 前也要回到這個 layout
    VkImageMemoryBarrier bar = vkStruct<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    bar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = img;
    bar.subresourceRange = range;
    s_Vk.CmdPipelineBarrier(u.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &bar);

    VkClearColorValue gray;
    std::memset(&gray, 0, sizeof(gray));
    gray.float32[0] = r;
    gray.float32[1] = g;
    gray.float32[2] = b;
    gray.float32[3] = a;
    s_Vk.CmdClearColorImage(u.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &gray, 1, &range);

    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    s_Vk.CmdPipelineBarrier(u.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &bar);
    s_Vk.EndCommandBuffer(u.cmd);

    VkSubmitInfo si = vkStruct<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &u.cmd;
    VkResult vr;
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        vr = s_Vk.QueueSubmit(m_Queue, 1, &si, u.fence);
    }
    if (vr != VK_SUCCESS) {
        return false;
    }
    cmdSubmitted();
    return true;
}

// X3 的狀態條：影像超過 1 秒沒更新時疊在螢幕上緣。橘底深色字，說明畫面為什麼停住。
bool XrContext::ensureStatusLabel()
{
    if (m_StatusReady) {
        return true;  // runtime 沿用最後 release 的影像
    }
    if (m_StatusSwapchain == XR_NULL_HANDLE || m_StatusImages == nullptr) {
        return false;
    }
    // §REVIEW-1215 R072：同 showToast，沒有 QGuiApplication（xr-probe）就沒有狀態條，不讓畫字把 Qt abort 掉
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return false;
    }
    QImage img(static_cast<int>(kStatusW), static_cast<int>(kStatusH), shellImageFormat());
    img.fill(QColor(236, 150, 40));
    {
        QPainter p(&img);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        QFont f = p.font();
        f.setPixelSize(44);
        f.setBold(true);
        p.setFont(f);
        p.setPen(QColor(24, 18, 8));
        p.drawText(QRect(16, 0, static_cast<int>(kStatusW) - 32, static_cast<int>(kStatusH)), Qt::AlignCenter,
                   QCoreApplication::translate("Session", "Waiting for video from the host"));
    }
    m_StatusReady = uploadImage(m_StatusSwapchain, m_StatusImages, m_StatusImageCount, img);
    return m_StatusReady;
}

bool XrContext::ensureSolidQuad(XrSwapchain sc, VkImage* images, uint32_t count, bool* ready,
                                float r, float g, float b, float a)
{
    if (*ready) {
        return true;  // runtime 沿用最後 release 的影像
    }
    if (sc == XR_NULL_HANDLE || images == nullptr || !cmdIdle(0)) {
        return false;
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = xrStruct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    XrSwapchainImageWaitInfo swi = xrStruct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    swi.timeout = 100000000;  // 100 ms
    XrSwapchainImageReleaseInfo ri = xrStruct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    XrResult ar;
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        ar = xrAcquireSwapchainImage(sc, &ai, &idx);
    }
    if (XR_FAILED(ar)) {
        return false;
    }
    // §REVIEW-1119：XR_TIMEOUT_EXPIRED 是「成功類」的回傳值（XR_FAILED 為 false），但影像還在合成器手上，不可以寫。
    // 逾時時影像仍是 acquired 狀態，照規格再等；最多再等 2 秒（這裡不是每幀路徑）。
    XrResult swr = xrWaitSwapchainImage(sc, &swi);
    for (int tries = 0; swr == XR_TIMEOUT_EXPIRED && tries < 20; tries++) {
        swr = xrWaitSwapchainImage(sc, &swi);
    }
    if (swr != XR_SUCCESS) {
        // §REVIEW-1111：acquire 成功之後就算 wait 失敗也要 release，否則這個 swapchain 每失敗一次就少一張可用的影像
        XrSwapchainImageReleaseInfo failedRi = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        xrReleaseSwapchainImage(sc, &failedRi);
        return false;
    }
    const bool drawn = idx < count && clearImage(images[idx], r, g, b, a);
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        xrReleaseSwapchainImage(sc, &ri);
    }
    // §REVIEW-1104：fence 回 device lost 時純色沒畫完，不要設 *ready；submit 已成功仍回傳 true，避免圖層被藏
    // §VRDUAL-2B：cmdSubmitted 不再等 fence，device lost 是 acquire 當下標的。
    if (drawn && gpuWedged()) {
        return true;
    }
    *ready = drawn;
    return drawn;
}

void XrContext::keyboardRenderThreadMain()
{
    const XrKeyboard kb;
    bool first = true;
    for (;;) {
        int m = -1;
        {
            std::unique_lock<std::mutex> lk(m_KbRenderMutex);
            m_KbRenderCv.wait(lk, [this]() { return m_KbRenderCancel || m_KbRenderRequest >= 0; });
            if (m_KbRenderCancel) {
                return;
            }
            m = m_KbRenderRequest;
            m_KbRenderRequest = -1;
        }
        if (m_KbReadyMask.load(std::memory_order_acquire) & (1ull << m)) {
            continue;
        }
        const uint64_t t0 = steadyNowNs();
        m_KbCache[m] = kb.render(static_cast<uint8_t>(m));
        m_KbReadyMask.fetch_or(1ull << m, std::memory_order_release);
        if (first) {
            first = false;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] keyboard texture ready in %.0f ms (first render warms up fonts)",
                        static_cast<double>(steadyNowNs() - t0) / 1e6);
        }
    }
}

void XrContext::noteShellUpload(int kind, uint32_t rows)
{
    // §VRDUAL-5A：約 10 秒一行。uploads＝full＋partial＋skipped；rows 是實際抄進 staging 的列（整張算全部列）。
    const uint64_t now = steadyNowNs();
    if (m_ShellUpNs == 0) {
        m_ShellUpNs = now;
    }
    m_ShellUpN++;
    if (kind == 0) {
        m_ShellUpFull++;
    }
    else if (kind == 1) {
        m_ShellUpPart++;
    }
    else {
        m_ShellUpSkip++;
    }
    m_ShellUpRows += rows;
    if (now - m_ShellUpNs < 10000000000ull) {
        return;
    }
    const uint32_t uploads = m_ShellUpFull + m_ShellUpPart + m_ShellUpSkip;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR-SHELLUP] uploads=%u full=%u partial=%u skipped=%u rows=%llu",
                uploads, m_ShellUpFull, m_ShellUpPart, m_ShellUpSkip,
                static_cast<unsigned long long>(m_ShellUpRows));
    m_ShellUpNs = now;
    m_ShellUpN = m_ShellUpFull = m_ShellUpPart = m_ShellUpSkip = 0;
    m_ShellUpRows = 0;
}

bool XrContext::uploadImage(XrSwapchain sc, VkImage* images, uint32_t count, const QImage& src, bool bottomUp,
                            bool shellIncremental)
{
    const bool bgra = m_QuadFormat == VK_FORMAT_B8G8R8A8_SRGB || m_QuadFormat == VK_FORMAT_B8G8R8A8_UNORM;
    const bool rgba = m_QuadFormat == VK_FORMAT_R8G8B8A8_SRGB || m_QuadFormat == VK_FORMAT_R8G8B8A8_UNORM;
    if (sc == XR_NULL_HANDLE || images == nullptr || (!bgra && !rgba) || s_Vk.CreateBuffer == nullptr) {
        return false;
    }
    // Format_ARGB32 在記憶體裡是 B,G,R,A（little-endian）；UNORM 格式會被 runtime 當線性值（稍亮），SRGB 正確
    // §REVIEW-1104：來源已是預乘 ARGB32 時維持預乘，避免 SOURCE_ALPHA 把半透明邊緣除回成發白
    // §REVIEW-1215 SV-R072：不修——直線 alpha 的圖（shellImageFormat() 畫的提示、電量、過場、快捷鍵說明）搭配只設
    // BLEND_TEXTURE_SOURCE_ALPHA 的圖層，照規格會被當成預乘，半透明邊緣可能偏亮。改成一律預乘或加 UNPREMULTIPLIED_ALPHA
    // 都會改變所有半透明圖層的合成結果，目標 runtime 有沒有照旗標處理要戴頭盔看過才知道，沒有機器
    const bool srcPremul = src.format() == QImage::Format_ARGB32_Premultiplied || src.format() == QImage::Format_RGBA8888_Premultiplied;  // 後者：§VR-HUD
    const QImage img = src.convertToFormat(bgra ? (srcPremul ? QImage::Format_ARGB32_Premultiplied : QImage::Format_ARGB32)
                                                 : (srcPremul ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGBA8888));
    const uint32_t w = static_cast<uint32_t>(img.width());
    const uint32_t h = static_cast<uint32_t>(img.height());
    const VkDeviceSize size = static_cast<VkDeviceSize>(w) * h * 4;
    if (w == 0 || h == 0 || img.isNull() || size == 0) {
        return false;
    }
    // §PERF-R3（2026-11-26）：bottomUp 的來源在這裡倒著抄（staging 第 y 列＝畫面由上數第 y 列）
    auto srcAt = [&](uint32_t y) -> const uint8_t* {
        const int srcRow = bottomUp ? static_cast<int>(h - 1 - y) : static_cast<int>(y);
        return img.constScanLine(srcRow);
    };
    // §VRDUAL-2B：鍵盤、字幕等整張上傳先佔一槽。兩槽都還在 GPU 上就不 acquire swapchain。
    // shell 要等知道「哪一張 image、有沒有變」才佔槽：沒變時兩槽都忙也要能成功。
    int slot = -1;
    if (!shellIncremental) {
        slot = acquireUploadSlot(0);
        if (slot < 0 || !ensureUploadStaging(slot, size)) {
            return false;
        }
        uint8_t* dstBytes = static_cast<uint8_t*>(m_Upload[slot].stagingPtr);
        for (uint32_t y = 0; y < h; y++) {
            std::memcpy(dstBytes + static_cast<size_t>(y) * w * 4, srcAt(y), static_cast<size_t>(w) * 4);
        }
    }

    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai = xrStruct<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
    XrSwapchainImageWaitInfo swi = xrStruct<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
    swi.timeout = 100000000;  // 100 ms
    XrSwapchainImageReleaseInfo ri = xrStruct<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
    XrResult ar;
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        ar = xrAcquireSwapchainImage(sc, &ai, &idx);
    }
    if (XR_FAILED(ar)) {
        return false;
    }
    // §REVIEW-1119：XR_TIMEOUT_EXPIRED 是「成功類」的回傳值（XR_FAILED 為 false），但影像還在合成器手上，不可以寫。
    // 逾時時影像仍是 acquired 狀態，照規格再等；最多再等 2 秒（這裡不是每幀路徑）。
    XrResult swr = xrWaitSwapchainImage(sc, &swi);
    for (int tries = 0; swr == XR_TIMEOUT_EXPIRED && tries < 20; tries++) {
        swr = xrWaitSwapchainImage(sc, &swi);
    }
    if (swr != XR_SUCCESS) {
        // §REVIEW-1111：acquire 成功之後就算 wait 失敗也要 release，否則這個 swapchain 每失敗一次就少一張可用的影像
        XrSwapchainImageReleaseInfo failedRi = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        xrReleaseSwapchainImage(sc, &failedRi);
        return false;
    }
    auto releaseSc = [&]() {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        xrReleaseSwapchainImage(sc, &ri);
    };
    if (idx >= count) {
        releaseSc();
        return false;
    }

    // §VRDUAL-5A：快照是這一張 swapchain image 上次寫進去的像素（由上往下、沒有 padding）。
    // 超過 4 張或這張的索引 >= 4 就每次整張複製、不記快照。條帶 32 列；整張都變則一筆 UNDEFINED。
    bool full = true;
    uint32_t copiedRows = h;
    struct Strip {
        uint32_t y;
        uint32_t rows;
    };
    std::vector<Strip> strips;
    const bool track = shellIncremental && count <= kShellSnapImages && idx < kShellSnapImages;
    if (shellIncremental) {
        if (sc != m_ShellSnapSc || w != m_ShellSnapW || h != m_ShellSnapH) {
            m_ShellSnapSc = sc;
            m_ShellSnapW = w;
            m_ShellSnapH = h;
            for (auto& snap : m_ShellSnap) {
                snap.clear();
            }
        }
        const bool haveSnap = track && m_ShellSnap[idx].size() * sizeof(uint64_t) >= static_cast<size_t>(size);
        if (haveSnap) {
            const uint8_t* snapBase = reinterpret_cast<const uint8_t*>(m_ShellSnap[idx].data());
            uint32_t dirtyRows = 0;
            for (uint32_t y = 0; y < h;) {
                const uint32_t stripH = (std::min)(kShellStripRows, h - y);
                bool dirty = false;
                for (uint32_t row = 0; row < stripH; row++) {
                    const uint32_t yy = y + row;
                    if (vipleSpanDiffers(snapBase + static_cast<size_t>(yy) * w * 4, srcAt(yy), static_cast<size_t>(w) * 4)) {
                        dirty = true;
                        break;
                    }
                }
                if (dirty) {
                    strips.push_back(Strip{y, stripH});
                    dirtyRows += stripH;
                }
                y += stripH;
            }
            if (strips.empty()) {
                releaseSc();
                noteShellUpload(2, 0);
                return true;
            }
            if (dirtyRows < h) {
                full = false;
                copiedRows = dirtyRows;
            }
            else {
                strips.clear();
            }
        }
        slot = acquireUploadSlot(0);
        if (slot < 0 || !ensureUploadStaging(slot, size)) {
            releaseSc();
            return false;
        }
        uint8_t* dstBytes = static_cast<uint8_t*>(m_Upload[slot].stagingPtr);
        if (full) {
            for (uint32_t y = 0; y < h; y++) {
                std::memcpy(dstBytes + static_cast<size_t>(y) * w * 4, srcAt(y), static_cast<size_t>(w) * 4);
            }
            copiedRows = h;
        }
        else {
            for (const Strip& s : strips) {
                for (uint32_t row = 0; row < s.rows; row++) {
                    const uint32_t yy = s.y + row;
                    std::memcpy(dstBytes + static_cast<size_t>(yy) * w * 4, srcAt(yy), static_cast<size_t>(w) * 4);
                }
            }
        }
    }
    if (slot < 0) {
        releaseSc();
        return false;
    }

    const VkImage dst = images[idx];
    UploadSlot& u = m_Upload[slot];
    std::vector<VkBufferImageCopy> regions;
    if (full) {
        VkBufferImageCopy region = {};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {w, h, 1};
        regions.push_back(region);
    }
    else {
        regions.reserve(strips.size());
        for (const Strip& s : strips) {
            VkBufferImageCopy region = {};
            region.bufferOffset = static_cast<VkDeviceSize>(s.y) * w * 4;
            region.bufferRowLength = 0;
            region.bufferImageHeight = 0;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageOffset = {0, static_cast<int32_t>(s.y), 0};
            region.imageExtent = {w, s.rows, 1};
            regions.push_back(region);
        }
    }
    s_Vk.ResetCommandBuffer(u.cmd, 0);
    VkCommandBufferBeginInfo bi = vkStruct<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    s_Vk.BeginCommandBuffer(u.cmd, &bi);
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier bar = vkStruct<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    bar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    // §VRDUAL-5A：部分列用 COLOR_ATTACHMENT_OPTIMAL（acquire 之後的 layout），沒複製的列才留得住。
    // 第一次寫入與整張重寫用 UNDEFINED，跟改之前一樣把其餘內容丟掉。
    bar.oldLayout = full ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = dst;
    bar.subresourceRange = range;
    s_Vk.CmdPipelineBarrier(u.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &bar);
    s_Vk.CmdCopyBufferToImage(u.cmd, u.staging, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              static_cast<uint32_t>(regions.size()), regions.data());
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    s_Vk.CmdPipelineBarrier(u.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &bar);
    s_Vk.EndCommandBuffer(u.cmd);
    VkSubmitInfo si = vkStruct<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &u.cmd;
    VkResult vr;
    {
        std::lock_guard<std::mutex> lk(m_QueueMutex);
        vr = s_Vk.QueueSubmit(m_Queue, 1, &si, u.fence);
    }
    const bool ok = vr == VK_SUCCESS;
    if (ok) {
        cmdSubmitted();
    }
    releaseSc();
    if (shellIncremental && ok) {
        // 超過 4 張就不記快照，但仍算進 10 秒彙總（整張複製）。
        if (track) {
            auto& snap = m_ShellSnap[idx];
            const size_t bytes = static_cast<size_t>(size);
            if (full || snap.size() * sizeof(uint64_t) < bytes) {
                snap.assign((bytes + 7) / 8, 0);
                uint8_t* packed = reinterpret_cast<uint8_t*>(snap.data());
                for (uint32_t y = 0; y < h; y++) {
                    std::memcpy(packed + static_cast<size_t>(y) * w * 4, srcAt(y), static_cast<size_t>(w) * 4);
                }
            }
            else {
                // §REVIEW-1215 SV-R072：部分列上傳時快照只更新有變的條帶（其餘在比對時已確認和快照相同），不再整張清零重抄
                uint8_t* packed = reinterpret_cast<uint8_t*>(snap.data());
                for (const Strip& s : strips) {
                    for (uint32_t row = 0; row < s.rows; row++) {
                        const uint32_t yy = s.y + row;
                        std::memcpy(packed + static_cast<size_t>(yy) * w * 4, srcAt(yy), static_cast<size_t>(w) * 4);
                    }
                }
            }
        }
        noteShellUpload(full ? 0 : 1, copiedRows);
    }
    else if (shellIncremental && track) {
        m_ShellSnap[idx].clear();  // 這張可能沒寫完，下次整張重寫
    }
    return ok;
}

void XrContext::asyncLogSink(const std::string& line)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line.c_str());
}

bool XrContext::maybeLogStats(uint64_t nowNs, bool deferPrint)
{
    if (m_StatsWindowStartNs == 0) {
        m_StatsWindowStartNs = nowNs;
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_StatsAtWindowStart = m_Stats;
        return false;
    }
    // §VR-LATCH A/B：這個函式每一格呼叫一次。下面 10s video 那一行的 10 s 視窗是這裡自己計時的，所以另外數這個視窗裡
    // 「開」「關」兩邊各跑了幾格（行尾的 ab= 照它標）
    if (m_Options.pcvr && m_Options.pcvrLatchAbSec > 0) {
        if (m_PcvrTiming.abOn) {
            m_PcvrTiming.abVideoOnFrames++;
        }
        else {
            m_PcvrTiming.abVideoOffFrames++;
        }
    }
    if (nowNs - m_StatsWindowStartNs < kStatsWindowNs || deferPrint) {
        return false;
    }
    // §VR-LOGASYNC（量測）：四段各花多久（m_LoopDiag.statsByUs，下一次的 XRLOOP 行印）
    uint64_t byMark = steadyNowNs();
    auto byLap = [&](int i) {
        const uint64_t t = steadyNowNs();
        m_LoopDiag.statsByUs[i] = static_cast<uint32_t>((std::min<uint64_t>)((t - byMark) / 1000ull, 0xffffffffu));
        byMark = t;
    };
    Stats cur, prev;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        cur = m_Stats;
        prev = m_StatsAtWindowStart;
        m_StatsAtWindowStart = m_Stats;
    }
    m_StatsWindowStartNs = nowNs;
    // §VR-LATCH A/B：這個視窗兩邊各跑了幾格（沒有影像路徑的建置用不到）
    [[maybe_unused]] const uint32_t abOnFrames = m_PcvrTiming.abVideoOnFrames, abOffFrames = m_PcvrTiming.abVideoOffFrames;
    m_PcvrTiming.abVideoOnFrames = 0;
    m_PcvrTiming.abVideoOffFrames = 0;
    Stats d;
    d.frames = cur.frames - prev.frames;
    d.missed = cur.missed - prev.missed;
    double cpuP50 = 0.0, cpuP95 = 0.0;
    if (!m_XrCpuUs.empty()) {
        // §PERF-1113：原本 swap 到區域變數，m_XrCpuUs 的容量跟著歸零，下一個視窗的 push_back 要重新配置十來次。
        // 只有 frame thread 讀寫它，直接原地排序再 clear()（容量留著）
        std::vector<uint32_t>& v = m_XrCpuUs;
        std::sort(v.begin(), v.end());
        cpuP50 = v[v.size() / 2] / 1000.0;
        cpuP95 = v[(std::min)(v.size() - 1, (v.size() * 95) / 100)] / 1000.0;
        v.clear();
    }
    m_AsyncLog.postf(
                     "[VIPLE-XR] 10s frames=%llu missed=%llu (%.2f%%) notRendered=%llu endFrameErr=%llu state=%s period=%.2f ms "
                     "xrThread cpu p50=%.2f p95=%.2f ms stale=%d discarded=%llu",
                     static_cast<unsigned long long>(d.frames), static_cast<unsigned long long>(d.missed), d.missPercent(),
                     static_cast<unsigned long long>(cur.notRendered - prev.notRendered),
                     static_cast<unsigned long long>(cur.endFrameErrors - prev.endFrameErrors),
                     sessionStateName(cur.currentState), static_cast<double>(m_LastPeriod) / 1e6,
                     cpuP50, cpuP95, m_StaleState,
                     // xrBeginFrame 回 XR_FRAME_DISCARDED 的次數（這個視窗的增量；正常是 0）
                     static_cast<unsigned long long>(cur.discarded - prev.discarded));
    byLap(0);
#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr) {
        // §VR-LATCH A/B：開了切換時在行尾標這個視窗是哪一邊。這一行的 10 s 視窗是這個函式自己的計時，但它和
        // [VIPLE-VR-MTP10]／[VIPLE-VR-LDIAG] 的視窗都是從第一格起算的，整場只差幾格；換邊發生在那兩行的 10 s 區塊裡，
        // 多半就是這一行要印的同一格（比這裡早）。所以不能用「上一次印之後換過邊沒有」來標：那樣每一邊的最後一個
        // 視窗——幾乎整段都在換邊之前——會被標成混合，換邊之後還沒穩下來的那一個反而標成乾淨的。照這個視窗實際跑在
        // 哪一邊的格數標（xrphase::abWindowSide）：99% 以上的格在同一邊就標那一邊，否則 m（兩邊混在一起，不拿來比）
        char ab[8] = "";
        if (m_Options.pcvr && m_Options.pcvrLatchAbSec > 0) {
            std::snprintf(ab, sizeof(ab), " ab=%c", xrphase::abWindowSide(abOnFrames, abOffFrames));
        }
        // §VR-LOGASYNC：這裡只把視窗資料換出來，排序與組字串在 log 執行緒做（見 XrVideo::takeStatsDeferred）
        m_AsyncLog.postTask([fmt = m_Video->takeStatsDeferred(), tail = std::string(ab)]() {
            return "[VIPLE-XR] 10s video " + fmt() + tail;
        });
    }
#endif
#ifdef Q_OS_ANDROID
    {
        uint64_t qDecoded = 0;
        uint64_t qImported = 0;
#ifdef HAVE_XR_VIDEO
        if (m_Video != nullptr) {
            m_Video->takeQuestStats(&qDecoded, &qImported);
        }
#endif
        m_AsyncLog.postf("[VIPLE-QUEST-XR] 10s decoded=%llu imported=%llu submitted=%llu state=%s",
                         static_cast<unsigned long long>(qDecoded),
                         static_cast<unsigned long long>(qImported),
                         static_cast<unsigned long long>(d.frames),
                         sessionStateName(cur.currentState));
        // §VIPLE-QUEST-P3：有沒有戴（user presence）與 viewStateFlags 的觀察；姿態被擋下的次數有變化才印
        const uint32_t rejected = m_QuestPoseRejected.load(std::memory_order_relaxed);
        const uint32_t accepted = m_QuestPoseAccepted.load(std::memory_order_relaxed);
        const int present = m_UserPresent.load(std::memory_order_relaxed);
        const uint64_t flags = m_LastViewFlags.load(std::memory_order_relaxed);
        const uint64_t spaceFlags = m_LastSpaceFlags.load(std::memory_order_relaxed);
        if (rejected != m_QuestPoseRejectedLogged || accepted != m_QuestPoseAcceptedLogged) {
            m_QuestPoseRejectedLogged = rejected;
            m_QuestPoseAcceptedLogged = accepted;
            m_AsyncLog.postf(
                "[VIPLE-QUEST-P3] 10s poseRejected=%u (%.2f%% of %u) userPresent=%d viewFlags=0x%llx spaceFlags=0x%llx state=%s",
                rejected, (rejected + accepted) > 0 ? 100.0 * rejected / (rejected + accepted) : 0.0, rejected + accepted,
                present, static_cast<unsigned long long>(flags), static_cast<unsigned long long>(spaceFlags),
                sessionStateName(cur.currentState));
        }
    }
#endif
    byLap(1);
    if (m_Options.pcvr) {
        uint64_t proj = 0, noMeta = 0;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            proj = m_ProjFrames;
            noMeta = m_ProjNoMeta;
            m_ProjFrames = 0;
            m_ProjNoMeta = 0;
        }
        HmdSample h;
        {
            std::lock_guard<std::mutex> lk(m_HmdMutex);
            h = m_Hmd;
        }
        m_AsyncLog.postf(
                         "[VIPLE-XR] 10s pcvr projection=%llu noMeta=%llu state=%d space=%s tracking=%s predictAhead=%.1f ms "
                         "hmd=(%.3f, %.3f, %.3f | %.3f, %.3f, %.3f, %.3f)",
                         static_cast<unsigned long long>(proj), static_cast<unsigned long long>(noMeta), m_PcvrStale,
                         qUtf8Printable(m_TrackSpaceName), m_TimeConv != nullptr ? "thread" : "frameloop",
                         static_cast<double>(m_PredictAheadNs) / 1e6, static_cast<double>(h.pos[0]),
                         static_cast<double>(h.pos[1]), static_cast<double>(h.pos[2]), static_cast<double>(h.rot[0]),
                         static_cast<double>(h.rot[1]), static_cast<double>(h.rot[2]), static_cast<double>(h.rot[3]));
        // §VR-POSEERR：pcvrPoseErr 與這裡都在 frame thread。§VR-LOGASYNC：三組樣本整包換給 log 執行緒算分位數
        // （頭盔上在這裡算要 220～280 µs）；換進來的是配好空間的新容器
        if (!m_PoseErrPosMm.empty()) {
            struct PoseSnap {
                std::vector<float> pos, rot, lag;
                float ov = 0.0f;
                bool synthRef = false;
            };
            auto ps = std::make_shared<PoseSnap>();
            const size_t cap = (std::max)(m_PoseErrPosMm.capacity(), static_cast<size_t>(2048));
            for (std::vector<float>* v : {&ps->pos, &ps->rot, &ps->lag}) {
                v->reserve(cap);
            }
            ps->pos.swap(m_PoseErrPosMm);
            ps->rot.swap(m_PoseErrRotDeg);
            ps->lag.swap(m_PoseLagMs);
            ps->ov = m_Options.pcvrOverscanDeg;
            ps->synthRef = m_PoseRefSynth;  // dev（--vr-synthetic-hmd）：這一行是對合成的頭部軌跡量的（見 setPcvrSyntheticPoseRef）
            m_AsyncLog.postTask([ps]() {
                auto pq = [](std::vector<float>& v, double p) -> double {
                    if (v.empty()) {
                        return 0.0;
                    }
                    std::sort(v.begin(), v.end());
                    return v[(std::min)(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
                };
                // 2026-10-05：露邊比例＝旋轉誤差超過 overscan 的幀（重投影會露出沒畫面的邊；overscan 0 時任何誤差都會露）
                auto above = [](const std::vector<float>& v, float x) -> double {
                    size_t k = 0;
                    for (float a : v) {
                        k += a > x ? 1 : 0;
                    }
                    return v.empty() ? 0.0 : 100.0 * static_cast<double>(k) / static_cast<double>(v.size());
                };
                char buf[512];
                std::snprintf(buf, sizeof(buf),
                              "[VIPLE-VR-POSEERR] 10s n=%zu pos p50=%.1f p95=%.1f mm rot p50=%.2f p95=%.2f deg | "
                              "lag n=%zu p05=%.1f p50=%.1f p95=%.1f ms (+behind/-ahead, head moving) | "
                              "rot>1deg=%.1f%% >3deg=%.1f%% edge(>%.1fdeg overscan)=%.1f%%%s",
                              ps->pos.size(), pq(ps->pos, 0.5), pq(ps->pos, 0.95), pq(ps->rot, 0.5), pq(ps->rot, 0.95),
                              ps->lag.size(), pq(ps->lag, 0.05), pq(ps->lag, 0.5), pq(ps->lag, 0.95), above(ps->rot, 1.0f),
                              above(ps->rot, 3.0f), static_cast<double>(ps->ov), above(ps->rot, ps->ov),
                              ps->synthRef ? " ref=synthetic" : "");
                return std::string(buf);
            });
        }
    }
    byLap(2);
    if (!m_Options.pcvr && m_Input != nullptr) {
        m_AsyncLog.postf("[VIPLE-XR-INPUT] 10s %s", qUtf8Printable(m_Input->takeStatsLine()));
    }
    if (m_VrCtl != nullptr) {
        m_AsyncLog.postf("[VIPLE-VR-INPUT] 10s %s", qUtf8Printable(m_VrCtl->takeStatsLine()));
#ifdef Q_OS_ANDROID
        m_AsyncLog.postf("[VIPLE-QUEST-INPUT] 10s %s",
                         qUtf8Printable(m_VrCtl->takeQuestStatsLine(m_QuestHapticRx.exchange(0, std::memory_order_relaxed))));
#endif
    }
    byLap(3);
    return true;
}

namespace {
// §REVIEW-1119：網路來的算圖姿態。NaN、Inf，或四元數長度是 0，都不能拿去建 projection。
// 這裡只比較有限值與長度，不加鎖、不配置、不寫 log。
bool renderPoseUsable(const float renderRot[4], const float renderPos[3])
{
    float rotLen2 = 0.0f;
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(renderRot[i])) {
            return false;
        }
        rotLen2 += renderRot[i] * renderRot[i];
    }
    if (!(rotLen2 > 1e-6f) || !std::isfinite(rotLen2)) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        if (!std::isfinite(renderPos[i])) {
            return false;
        }
    }
    return true;
}
}  // namespace

#ifdef Q_OS_ANDROID
// §VIPLE-QUEST-P3：Quest 的合成器在 subImage.imageRect 貼齊 swapchain 邊緣時，取樣會吃到邊緣外的像素
// （細線／閃邊）。照 WiVRn 的行為四邊各內縮 1 px。只在 Android 生效；Frame（Linux）維持原本的 rect。
XrRect2Di questInsetSubRect(const XrRect2Di& r)
{
    XrRect2Di out = r;
    if (out.extent.width > 4 && out.extent.height > 4) {
        out.offset.x += 1;
        out.offset.y += 1;
        out.extent.width -= 2;
        out.extent.height -= 2;
    }
    return out;
}
#endif

// §VRDUAL-11A：friend。只包住 xrWaitFrame／xrBeginFrame／xrEndFrame 本體，返回（含例外）就清相位。
struct XrPhaseScope {
    XrContext* self;
    uint32_t epoch;
    bool armed;
    explicit XrPhaseScope(XrContext* ctx, int phase)
        : self(ctx), epoch(ctx->m_FrameEpoch.load(std::memory_order_acquire)), armed(false) {
        // 世代已經換了就不寫相位，避免蓋掉新的 frame thread。
        if (self->m_FrameEpoch.load(std::memory_order_acquire) != epoch) {
            return;
        }
        self->noteXrPhase(phase, epoch);
        armed = self->m_FrameEpoch.load(std::memory_order_acquire) == epoch;
    }
    ~XrPhaseScope() {
        // 只清自己這一代的相位。bringUp 重入之後，新的執行緒可能已經在等下一個 OpenXR 呼叫。
        if (armed && self->m_FrameEpoch.load(std::memory_order_acquire) == epoch) {
            self->clearXrPhase();
        }
    }
    XrPhaseScope(const XrPhaseScope&) = delete;
    XrPhaseScope& operator=(const XrPhaseScope&) = delete;
};

void XrContext::noteXrPhase(int phase, uint32_t epoch)
{
    // vipleXrApiName 在類別外面，用 1／2／3 對這三個相位。改了數字兩邊要一起改。
    static_assert(kXrPhaseWait == 1 && kXrPhaseBegin == 2 && kXrPhaseEnd == 3, "xr phase ids");
    // 先寫時刻與世代、再 release 相位。看門狗 acquire 到非 0 之後讀到的才是這一次。
    m_XrPhaseSinceNs.store(steadyNowNs(), std::memory_order_relaxed);
    m_XrPhaseEpoch.store(epoch, std::memory_order_relaxed);
    m_XrPhase.store(phase, std::memory_order_release);
}

void XrContext::clearXrPhase()
{
    m_XrPhase.store(0, std::memory_order_release);
}

void XrContext::watchdogThreadMain()
{
    while (!m_WatchdogStop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (m_WatchdogStop.load(std::memory_order_acquire)) {
            break;
        }
        const int phase = m_XrPhase.load(std::memory_order_acquire);
        // 相位屬於上一場（已 detach）的話略過，避免新的這場剛起來就被看成卡住。
        if (phase == 0 || m_XrPhaseEpoch.load(std::memory_order_relaxed) != m_FrameEpoch.load(std::memory_order_acquire) ||
            m_XrApiStuck.load(std::memory_order_acquire)) {
            continue;
        }
        // 2026-11-26 審：只在頭盔正在顯示（VISIBLE／FOCUSED）時判卡死。拿下頭盔、待機（Frame 的
        // pauseCompositorOnStandby）、SYNCHRONIZED／IDLE 時 runtime 可以合法地讓 xrWaitFrame 等很久，
        // 那時結束串流＝使用者拿下頭盔就斷線。門檻 5 秒（配戴實測最長的正常停頓遠小於 1 秒）
        const int st = static_cast<int>(m_State.load());
        if (st != XR_SESSION_STATE_VISIBLE && st != XR_SESSION_STATE_FOCUSED) {
            continue;
        }
        const uint64_t since = m_XrPhaseSinceNs.load(std::memory_order_relaxed);
        const uint64_t now = steadyNowNs();
        if (since == 0 || now < since || now - since < 5000000000ull) {
            continue;
        }
        if (m_XrApiStuck.exchange(true, std::memory_order_acq_rel)) {
            continue;
        }
        m_XrStuckPhase.store(phase, std::memory_order_release);
        m_Lost.store(true, std::memory_order_release);
        m_StopRequested.store(true, std::memory_order_release);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-WATCHDOG] %s has not returned for %llu ms - ending the stream (no process restart)",
                    vipleXrApiName(phase), static_cast<unsigned long long>((now - since) / 1000000ull));
        // onEnded 只推進 SDL 事件，不在這裡銷毀 runtime、也不重啟行程。shutdown 進行中或正在交還頭盔就不再叫。
        if (!m_ShutdownStarted.load(std::memory_order_acquire) &&
            !m_ExitRequested.load(std::memory_order_acquire) &&
            !m_HandingBack.load(std::memory_order_acquire) && m_Options.onEnded) {
            m_Options.onEnded(kEndedLoss);
        }
    }
}

void XrContext::frameThreadMain()
{
#ifdef __linux__
    // §PERF-1113：一般排程類別的執行緒，核心預設把定時器到期放寬 50 µs 以便合併喚醒。這條執行緒的定時等待
    // （延後挑影像的 sleep_for、§VR-LATCH-WAIT／FLIGHT 的 wait_until）都吃到它。只影響呼叫的這條執行緒、
    // 不需要權限（Flatpak 沙箱裡也能用）；失敗就維持預設，不必處理
    prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
#endif
    XrEnvironmentBlendMode blend = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    {
        uint32_t n = 0;
        xrEnumerateEnvironmentBlendModes(m_Instance, m_SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr);
        if (n > 0) {
            std::vector<XrEnvironmentBlendMode> modes(n);
            xrEnumerateEnvironmentBlendModes(m_Instance, m_SystemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, modes.data());
            if (std::find(modes.begin(), modes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == modes.end()) {
                blend = modes[0];
            }
        }
    }

    bool exitRequested = false;
    bool exitBlank = false;  // §XR-EXIT-PREP：已經送過空畫面，要求結束到 STOPPING 之間也不再送有內容的
    uint64_t lastViewLocateNs = 0;
    // §VRDUAL-11A：這條執行緒所屬的世代。bringUp 重入會加一，舊的（已 detach）執行緒返回後只准離開。
    const uint32_t epoch = m_FrameEpoch.load(std::memory_order_acquire);
    const auto epochLive = [this, epoch]() {
        return m_FrameEpoch.load(std::memory_order_acquire) == epoch;
    };
#ifdef HAVE_XR_VIDEO
    // §PERF-1113：畫面沒在顯示的偵測（見迴圈裡 xrWaitFrame 之後）。idleSinceNs＝第一個 shouldRender＝false 的時刻（0＝沒有）
    uint64_t idleSinceNs = 0;
    bool displayIdle = false;
    bool videoHidden = false;  // 這一格沒有呼叫 current()（shouldRender＝false、殼層等）：第一次清掉多排一張視窗
#endif
    while (true) {
        m_LoopDiag.loopNo++;  // §VR-XRLOOP（量測）：第幾圈——[VIPLE-VR-XRLOOP] 的 tail 只算緊鄰的兩圈，見 pcvrLoopDiag
        if (m_StopRequested.load() || !epochLive()) {
            break;
        }
        if (!pollEvents()) {
            break;  // EXITING／LOSS_PENDING／instance loss
        }
        // X5（dev）：--xr-test-fail loss／loss3／exit
        if (m_Options.testFailAfterSec > 0 && !m_TestFailFired &&
            steadyNowNs() - m_BringUpNs > static_cast<uint64_t>(m_Options.testFailAfterSec) * 1000000000ull) {
            m_TestFailFired = true;
            if (m_Options.testFailKind == kEndedLoss) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] test: simulating LOSS_PENDING (--xr-test-fail)");
                m_Lost.store(true);
                break;
            }
            if (m_Options.testFailKind == kTestGpuWedge) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] test: simulating a GPU wait timeout (--xr-test-fail gpuwedge)");
                markGpuWedged("test injection (--xr-test-fail gpuwedge)");
                m_Lost.store(true);
                break;
            }
            if (m_Options.testFailKind == kEndedExit && m_SessionBegun.load()) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] test: simulating a runtime-initiated exit (--xr-test-fail)");
                m_SimExit.store(true);
                xrRequestExitSession(m_Session);
            }
        }
        const int state = m_State.load();
        if (m_SimExit.load() && !m_SessionBegun.load() &&
            (state == XR_SESSION_STATE_IDLE || state == XR_SESSION_STATE_EXITING)) {
            break;
        }
        if (exitRequested && !m_SessionBegun.load() &&
            (state == XR_SESSION_STATE_IDLE || state == XR_SESSION_STATE_EXITING)) {
            break;
        }
        if (!exitRequested && m_ExitRequested.load()) {
            // §XR-EXIT-PREP：由程式要求結束時，先送幾個空的 xrEndFrame（layerCount＝0），在 150 ms 總預算內
            // 確認 GPU 佇列做完，才呼叫 xrRequestExitSession；判斷在 xrexit.h（純函式）。runtime 已經要求停止、
            // session 遺失、強制關閉、交還頭盔介面、Quest 或已經在送空畫面時一律跳過，照原本流程直接要求結束。
            exitRequested = true;
            m_ExitTrace.stateAtReq = state;
            xrexit::Input xin;
            xin.sessionBegun = m_SessionBegun.load(std::memory_order_acquire);
            xin.lost = m_Lost.load(std::memory_order_acquire) || m_LostByGpu.load(std::memory_order_acquire) ||
                       m_GpuWedged.load(std::memory_order_acquire);
            xin.runtimeStopping = state == XR_SESSION_STATE_STOPPING || state == XR_SESSION_STATE_EXITING ||
                                  state == XR_SESSION_STATE_LOSS_PENDING || state == XR_SESSION_STATE_IDLE ||
                                  state == XR_SESSION_STATE_READY || m_SimExit.load(std::memory_order_acquire);
            xin.forced = m_StopRequested.load(std::memory_order_acquire) || m_XrApiStuck.load(std::memory_order_acquire) ||
                         m_GpuWedged.load(std::memory_order_acquire) || m_LostByGpu.load(std::memory_order_acquire) ||
                         m_SimExit.load(std::memory_order_acquire);
            xin.handingBack = m_HandingBack.load(std::memory_order_acquire);
            xin.alreadyBlank = m_Blank.load(std::memory_order_acquire);
            // 頭盔拿下／待機時 runtime 可以合法讓 xrWaitFrame 等很久（見看門狗的註解），不要在前置收尾多叫一次
            xin.sessionPaused = state == XR_SESSION_STATE_SYNCHRONIZED;
#ifdef Q_OS_ANDROID
            // §VIPLE-QUEST-P3：Quest 的收尾用全視野黑 quad，不是 0 個 layer（空畫面會露出系統環境）
            xin.emptyLayersAllowed = false;
#endif
            const xrexit::Plan plan = xrexit::decide(xin);
            m_ExitTrace.prepSkip = static_cast<uint8_t>(plan.skip);
            m_ExitTrace.prepTarget = plan.frames;
            bool prepEndMain = false;
            if (plan.enabled) {
                const uint64_t prepStart = steadyNowNs();
                m_ExitTrace.prepStartNs = prepStart;
                uint32_t lastPeriodUs = 0;
                {
                    std::lock_guard<std::mutex> lk(m_StatsMutex);
                    lastPeriodUs = static_cast<uint32_t>((std::min<uint64_t>)(m_LastPeriod / 1000ull, 0xffffffffu));
                }
                uint32_t sent = 0;
                bool stopPrep = false;
                for (;;) {
                    if (m_StopRequested.load(std::memory_order_acquire) || m_XrApiStuck.load(std::memory_order_acquire) ||
                        !epochLive()) {
                        stopPrep = true;
                        prepEndMain = m_XrApiStuck.load(std::memory_order_acquire) || !epochLive();
                        break;
                    }
                    if (!pollEvents()) {
                        stopPrep = true;
                        prepEndMain = true;
                        break;
                    }
                    const int st = m_State.load();
                    if (m_Lost.load(std::memory_order_acquire) || m_LostByGpu.load(std::memory_order_acquire) ||
                        m_GpuWedged.load(std::memory_order_acquire) || !m_SessionBegun.load(std::memory_order_acquire) ||
                        st == XR_SESSION_STATE_STOPPING || st == XR_SESSION_STATE_EXITING ||
                        st == XR_SESSION_STATE_LOSS_PENDING || st == XR_SESSION_STATE_IDLE || st == XR_SESSION_STATE_READY ||
                        st == XR_SESSION_STATE_SYNCHRONIZED) {
                        stopPrep = true;
                        break;
                    }
                    xrexit::Progress pr;
                    const uint64_t nowPrepNs = steadyNowNs();
                    pr.elapsedUs = nowPrepNs > prepStart ? (nowPrepNs - prepStart) / 1000ull : 0;
                    pr.sent = sent;
                    pr.framePeriodUs = lastPeriodUs;
                    pr.stopped = m_StopRequested.load(std::memory_order_acquire) || m_XrApiStuck.load(std::memory_order_acquire);
                    if (!xrexit::shouldSendAnother(plan, pr)) {
                        break;
                    }
                    XrFrameState pfs = xrStruct<XrFrameState>(XR_TYPE_FRAME_STATE);
                    XrFrameWaitInfo pwi = xrStruct<XrFrameWaitInfo>(XR_TYPE_FRAME_WAIT_INFO);
                    XrResult pwr;
                    {
                        XrPhaseScope phase(this, kXrPhaseWait);
                        pwr = epochLive() ? xrWaitFrame(m_Session, &pwi, &pfs) : XR_ERROR_SESSION_LOST;
                    }
                    if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
                        stopPrep = true;
                        prepEndMain = true;
                        break;
                    }
                    if (pwr == XR_ERROR_SESSION_LOST || pwr == XR_ERROR_INSTANCE_LOST) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-XR] xrWaitFrame (exit prep): %s - treating as session loss",
                                    qUtf8Printable(xrResultStr(m_Instance, pwr)));
                        m_Lost.store(true);
                        stopPrep = true;
                        prepEndMain = true;
                        break;
                    }
                    if (XR_FAILED(pwr)) {
                        stopPrep = true;
                        break;
                    }
                    if (pfs.predictedDisplayPeriod > 0) {
                        lastPeriodUs = static_cast<uint32_t>((std::min<uint64_t>)(static_cast<uint64_t>(pfs.predictedDisplayPeriod) / 1000ull,
                                                                                0xffffffffu));
                    }
                    XrFrameBeginInfo pbfi = xrStruct<XrFrameBeginInfo>(XR_TYPE_FRAME_BEGIN_INFO);
                    XrResult pbr;
                    {
                        std::lock_guard<std::mutex> lk(m_QueueMutex);
                        XrPhaseScope phase(this, kXrPhaseBegin);
                        pbr = epochLive() ? xrBeginFrame(m_Session, &pbfi) : XR_ERROR_SESSION_LOST;
                    }
                    if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
                        stopPrep = true;
                        prepEndMain = true;
                        break;
                    }
                    if (XR_FAILED(pbr)) {
                        stopPrep = true;
                        break;
                    }
                    XrFrameEndInfo pei = xrStruct<XrFrameEndInfo>(XR_TYPE_FRAME_END_INFO);
                    pei.displayTime = pfs.predictedDisplayTime;
                    pei.environmentBlendMode = blend;
                    pei.layerCount = 0;
                    pei.layers = nullptr;
                    XrResult per;
                    uint64_t pendNs = 0;
                    {
                        std::lock_guard<std::mutex> lk(m_QueueMutex);
                        XrPhaseScope phase(this, kXrPhaseEnd);
                        per = epochLive() ? xrEndFrame(m_Session, &pei) : XR_ERROR_SESSION_LOST;
                        pendNs = steadyNowNs();
                    }
                    if (epochLive() && !m_XrApiStuck.load(std::memory_order_acquire)) {
                        noteExitFrame(0, XR_SUCCEEDED(per), pendNs);
                    }
                    if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
                        stopPrep = true;
                        prepEndMain = true;
                        break;
                    }
                    if (XR_SUCCEEDED(per)) {
                        sent++;
                    }
                    else {
                        stopPrep = true;
                        break;
                    }
                }
                const int stAfterLoop = m_State.load();
                const bool stillActive = epochLive() && !m_StopRequested.load(std::memory_order_acquire) &&
                                         !m_XrApiStuck.load(std::memory_order_acquire) && !m_Lost.load(std::memory_order_acquire) &&
                                         !m_LostByGpu.load(std::memory_order_acquire) && !m_GpuWedged.load(std::memory_order_acquire) &&
                                         m_SessionBegun.load(std::memory_order_acquire) && stAfterLoop != XR_SESSION_STATE_STOPPING &&
                                         stAfterLoop != XR_SESSION_STATE_EXITING && stAfterLoop != XR_SESSION_STATE_LOSS_PENDING &&
                                         stAfterLoop != XR_SESSION_STATE_IDLE && stAfterLoop != XR_SESSION_STATE_READY &&
                                         stAfterLoop != XR_SESSION_STATE_SYNCHRONIZED;
                exitBlank = sent > 0;
                if (!stopPrep && sent > 0 && stillActive) {
                    const uint64_t nowPrepNs = steadyNowNs();
                    const uint64_t elapsedUs = nowPrepNs > prepStart ? (nowPrepNs - prepStart) / 1000ull : 0;
                    const uint64_t waitUs = xrexit::gpuIdleWaitLeftUs(plan, elapsedUs);
                    if (waitUs > 0) {
                        uint64_t waitedNs = 0;
                        m_ExitTrace.prepIdleStartNs = steadyNowNs();
                        m_ExitTrace.prepIdleResult = probeQueueIdle(waitUs * 1000ull, &waitedNs);
                        m_ExitTrace.prepIdleEndNs = steadyNowNs();
                    }
                }
                // 等 GPU 的這一下之後可能剛好收到 runtime 的 STOPPING／EXITING：先收事件，已停就不再要求結束
                if (!prepEndMain && !stopPrep) {
                    if (!pollEvents()) {
                        prepEndMain = true;
                    }
                    else if (!m_SessionBegun.load(std::memory_order_acquire)) {
                        stopPrep = true;
                    }
                }
                if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
                    prepEndMain = true;
                }
                else {
                    m_ExitTrace.prepSent = sent;
                    m_ExitTrace.prepStopped = stopPrep;
                    m_ExitTrace.prepEndNs = steadyNowNs();
                }
            }
            if (prepEndMain) {
                break;
            }
            // 前置收尾期間 runtime 可能已經要求停止／session 已被 xrEndSession；這時不再重複要求
            const int stAfter = m_State.load();
            const bool stoppingNow = stAfter == XR_SESSION_STATE_STOPPING || stAfter == XR_SESSION_STATE_EXITING ||
                                     stAfter == XR_SESSION_STATE_LOSS_PENDING || stAfter == XR_SESSION_STATE_IDLE ||
                                     stAfter == XR_SESSION_STATE_READY;
            if (m_SessionBegun.load(std::memory_order_acquire) && !m_Lost.load(std::memory_order_acquire) &&
                !m_LostByGpu.load(std::memory_order_acquire) && !m_GpuWedged.load(std::memory_order_acquire) &&
                !m_StopRequested.load(std::memory_order_acquire) && !stoppingNow &&
                !m_XrApiStuck.load(std::memory_order_acquire)) {
                m_ExitTrace.stateAtReq = stAfter;
                m_ExitTrace.reqCallNs = steadyNowNs();
                m_ExitTrace.reqResult = static_cast<int>(xrRequestExitSession(m_Session));
                m_ExitTrace.reqReturnNs = steadyNowNs();
            }
        }
        if (!m_SessionBegun.load()) {
            // §XR-OFF-TIME：頭盔離開後 runtime 直接停掉 session（不是走顯示閒置）也算停止全速送畫面
            xroff::Result offResult;
            if (m_OffTracker.noteStopped(steadyNowNs(), &offResult)) {
                char line[160];
                xroff::formatLine(offResult, sessionStateName(m_State.load()), line, sizeof(line));
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line);
            }
            // §VR-SHELL-VIS：session 停了（IDLE／STOPPING 之後，例如頭盔待機）時這條迴圈不會走到下面送圖層的地方，
            // 在這裡一樣餵「看不到」，介面才會在 1 秒後停止重畫（session 回來、第一格看得到時立刻恢復）
            if (m_Options.onShellVisibility && m_ShellSwapchain != XR_NULL_HANDLE && m_ShellActive.load(std::memory_order_acquire)) {
                xrshellvis::Gate::In vin;
                vin.shouldRender = false;
                vin.sessionVisible = false;
                vin.focused = false;
                shellVisUpdate(vin, static_cast<int>(m_State.load()));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        // SteamVR 要 app 每幀 sync actions 才會給輸入焦點（FOCUSED）；未 FOCUSED 時回
        // XR_SESSION_NOT_FOCUSED（成功碼），不影響 frame loop
        if (m_ActionSet != XR_NULL_HANDLE) {
            XrActiveActionSet active = {m_ActionSet, XR_NULL_PATH};
            XrActionsSyncInfo syi = xrStruct<XrActionsSyncInfo>(XR_TYPE_ACTIONS_SYNC_INFO);
            syi.countActiveActionSets = 1;
            syi.activeActionSets = &active;
            xrSyncActions(m_Session, &syi);
        }
        if (m_Options.pcvr && m_VrCtl != nullptr) {
            // §PERF-1113：按鍵快照緊接在 xrSyncActions 後面發布。action state 只在 sync 那一刻更新，原本要等
            // xrWaitFrame 放行＋延後挑影像之後才讀出來（144 Hz 約晚 6.7 ms），tracking 送出執行緒在那之前送的都是
            // 上一格的按鍵。這裡是回到 xrWaitFrame 之前的空檔；haptic 也一併移過來，不佔「延後睡完 → 挑影像」那一段。
            // 握把姿態要這一格的 predictedDisplayTime，留在下面原位置（updateGripPose）
            m_VrCtl->updateButtons(m_State.load() == XR_SESSION_STATE_FOCUSED, steadyNowNs());
            m_VrCtl->applyPendingHaptics();
        }

        XrFrameState fs = xrStruct<XrFrameState>(XR_TYPE_FRAME_STATE);
        XrFrameWaitInfo wi = xrStruct<XrFrameWaitInfo>(XR_TYPE_FRAME_WAIT_INFO);
        const uint64_t tw0 = steadyNowNs();
        XrResult wr;
        {
            XrPhaseScope phase(this, kXrPhaseWait);  // §VRDUAL-11A：不含前面的 sync／按鍵
            if (!epochLive()) {
                wr = XR_ERROR_SESSION_LOST;
            }
            else {
                wr = xrWaitFrame(m_Session, &wi, &fs);
            }
        }
        if (const int paceHz = xrdev::testPaceHz.load(std::memory_order_relaxed); paceHz > 0 && XR_SUCCEEDED(wr)) {
            // dev（--xr-test-pace）：睡到下一個格點，預測顯示時刻與週期也照格點給
            const uint64_t per = 1000000000ull / static_cast<uint64_t>(paceHz);
            static uint64_t s_Next = 0;
            uint64_t now = steadyNowNs();
            s_Next = s_Next + per > now && s_Next < now + per ? s_Next + per : now + per - now % per;
            while ((now = steadyNowNs()) < s_Next) {
                if (s_Next - now > 2500000ull) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                else {
                    std::this_thread::yield();
                }
            }
            XrTime xrNow = 0;
            if (nowXrTime(&xrNow)) {
                fs.predictedDisplayTime = xrNow - static_cast<XrTime>(now - s_Next) + static_cast<XrTime>(2 * per);
                fs.predictedDisplayPeriod = static_cast<XrDuration>(per);
            }
        }
        m_DiagWaitNs = steadyNowNs() - tw0;
        if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
            break;  // §VRDUAL-11A：看門狗已結束串流，或這條執行緒已經被新的 bringUp 取代
        }
        const uint64_t wakeNs = tw0 + m_DiagWaitNs;  // §VR-LDIAG：xrWaitFrame 返回的時刻
        if (wr == XR_ERROR_SESSION_LOST || wr == XR_ERROR_INSTANCE_LOST) {
            // X5：runtime 已失效（例如 SteamVR 崩潰）——與 LOSS_PENDING 同樣處理
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] xrWaitFrame: %s - treating as session loss",
                        qUtf8Printable(xrResultStr(m_Instance, wr)));
            m_Lost.store(true);
            break;
        }
        if (XR_FAILED(wr)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (m_LostByGpu.load(std::memory_order_acquire)) {
            // M4a 收尾：影像 render thread 的 GPU 等待逾時——runtime 多半已死或卡住，同 session loss 處理
            m_Lost.store(true);
            break;
        }
        // §XR-OFF-TIME：這一格畫不畫（shouldRender）是降速前的最後訊號；true 只恢復 active，
        // 保留 presence／state 已記下的較早離開時刻
        if (fs.shouldRender) {
            m_OffTracker.noteRendering(wakeNs);
        }
        else {
            m_OffTracker.noteShouldRenderFalse(wakeNs);
        }
#ifdef HAVE_XR_VIDEO
        if (m_Video != nullptr) {
            // §PERF-1113：runtime 連續 1 秒都回 shouldRender＝false（頭盔拿下、畫面沒在顯示）就告訴影像路徑不必每張
            // 都畫（XrVideo::setDisplayIdle：只影響顯示端，解碼照舊）。第一個 shouldRender＝true 的格馬上恢復——
            // 在延後挑影像之前就叫醒 render thread。1 秒的門檻是避開開場與狀態切換時零星的幾格；log 只在切換時印
            if (fs.shouldRender) {
                idleSinceNs = 0;
                if (displayIdle) {
                    displayIdle = false;
                    m_Video->setDisplayIdle(false);
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-IDLE] display visible again - video path back to every frame");
                }
            }
            else if (idleSinceNs == 0) {
                idleSinceNs = wakeNs;
            }
            else if (!displayIdle && wakeNs - idleSinceNs >= 1000000000ull) {
                displayIdle = true;
                m_Video->setDisplayIdle(true);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-XR-IDLE] shouldRender=false for 1 s (state=%d) - video path drawing one frame per 200 ms",
                            m_State.load());
                // §XR-OFF-TIME：從使用者離開／session 狀態離開（或第一個 shouldRender=false）到真正降速的毫秒數，每場一行
                xroff::Result offResult;
                if (m_OffTracker.noteSlowdown(wakeNs, &offResult)) {
                    char line[160];
                    xroff::formatLine(offResult, sessionStateName(m_State.load()), line, sizeof(line));
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line);
                }
            }
        }
#endif
        if (m_Options.player && fs.predictedDisplayPeriod > 0) {
            // §VR-PLAYER：播放器照這一格的挑影像時刻與預測顯示時刻排每一張影片幀（playersync.h）
            const uint64_t wake = tw0 + m_DiagWaitNs;
            const uint64_t per = static_cast<uint64_t>(fs.predictedDisplayPeriod);
            XrTime xrNow = 0;
            DisplayTiming dt;
            dt.wakeNs = wake;
            dt.periodNs = per;
            if (nowXrTime(&xrNow) && fs.predictedDisplayTime > xrNow) {
                dt.displayNs = steadyNowNs() + static_cast<uint64_t>(fs.predictedDisplayTime - xrNow);
                dt.exact = true;
            }
            else {
                dt.displayNs = wake + 2 * per;
            }
            std::lock_guard<std::mutex> lk(m_TimingMutex);
            m_DisplayTiming = dt;
        }
        if (!m_Options.pcvr && !m_Options.player && m_Options.flatSynth) {
            // §FLAT-SYNTH：平面桌面補幀也要顯示格點（時間軸與 slotK 都要）；和 pcvrAfterWaitFrame 同一套算法
            const uint64_t periodNs = fs.predictedDisplayPeriod > 0 ? static_cast<uint64_t>(fs.predictedDisplayPeriod) : 0ull;
            const DisplayGridTiming dgt = calcDisplayGrid(fs.predictedDisplayTime, periodNs);
            applyVideoDisplayGrid(dgt, periodNs);
        }
        if (m_Options.pcvr) {
            pcvrAfterWaitFrame(fs.predictedDisplayTime, static_cast<uint64_t>(fs.predictedDisplayPeriod));
            // §VR-LATCH-HZ（2026-12-18）：延後量是 120 Hz 時的值，照穩定的顯示更新率換算（比 120 Hz 高才等比縮短；120 Hz 與更低
            // 時就是設定值，見 xrdisplayhz.h）。更新率第一次穩定下來、或場次中途換了（§VR-RATE-HZ）時重算並印一行
            // （StableHz 只在差超過 1％ 時才算變，一場通常只有一兩行）
            if (m_DisplayHz.update(fs.predictedDisplayPeriod > 0 ? static_cast<uint64_t>(fs.predictedDisplayPeriod) : 0ull) &&
                m_Options.pcvrLatchDelayUs > 0) {
                const uint32_t eff = xrdisp::latchScaledUs(m_Options.pcvrLatchDelayUs, m_DisplayHz.hz());
                m_AsyncLog.postf("[VIPLE-VR-LATCH-HZ] latch delay %.2f ms at %.1f Hz (setting %.2f ms is the 120 Hz value; was %.2f ms)",
                                 eff / 1000.0, static_cast<double>(m_DisplayHz.hz()), m_Options.pcvrLatchDelayUs / 1000.0,
                                 m_LatchDelayEffUs / 1000.0);
                m_LatchDelayEffUs = eff;
            }
            if (m_LatchDelayEffUs > 0) {
                // §VR-LATE-LATCH：晚一點才挑影像（預測顯示時間已在上面記下，不受這段等待影響）
                std::this_thread::sleep_for(std::chrono::microseconds(m_LatchDelayEffUs));
            }
            if (m_VrCtl != nullptr) {
                // M4a R2：frameloop 的 grip pose（thread 模式 locate 失敗時的後備）
                // §PERF-1113：按鍵快照與 haptic 已經移到 xrSyncActions 後面，這裡只剩要用這一格預測顯示時間的姿態
                m_VrCtl->updateGripPose(fs.predictedDisplayTime, m_TrackSpace);
            }
#ifdef HAVE_XR_VIDEO
            // §VR-LATCH-FLIGHT：有一張串流影像已經送進 GPU、只差一點就做完的話多等它一下（見 pcvrFlightWait）。和下面的
            // §VR-LATCH-WAIT 一樣不持任何鎖。關著（預設）時 flightUs 是 0，整段跳過；設了它，下面的 waitUs 一定是 0
            // （pcvrLatchWaitEffUs），所以兩段不會在同一格都等
            const uint32_t flightUs = pcvrLatchFlightEffUs();
            if (flightUs > 0 && fs.shouldRender && m_Video != nullptr) {
                pcvrFlightWait(wakeNs, fs.predictedDisplayPeriod > 0 ? static_cast<uint64_t>(fs.predictedDisplayPeriod) : 0ull, flightUs);
            }
            // §VR-LATCH-WAIT：這一格該有的新影像還沒到就等它，最晚等到「xrWaitFrame 返回＋延後＋等待」。準時的影像
            // 照舊在延後那一點被挑，只有差一點沒趕上的才多等。這裡不持任何鎖——絕對不可以持 m_QueueMutex 等，
            // 影像 render thread 要它才 release 得出去。關著（預設）時 waitUs 是 0，整段跳過。
            // §VR-SYNTH-AUTO：補幀的配置下（或正要換過去）不等——那時 XrVideo 不會叫醒 waitNewerThan()
            const uint32_t waitUs = pcvrLatchWaitEffUs();
            if (waitUs > 0 && fs.shouldRender && m_Video != nullptr && !pcvrSynthNow() &&
                (m_Options.pcvrLatchAbSec == 0 || m_PcvrTiming.abOn) && steadyNowNs() >= m_PcvrTiming.waitOffUntilNs) {
                const uint64_t deadlineUs = wakeNs / 1000ull + m_LatchDelayEffUs + waitUs;  // §VR-LATCH-HZ：換算後的延後量
                uint64_t latestSeq = 0, latestPubUs = 0;
                // 最新那一張已經顯示過，才有「等下一張」這回事
                if (steadyNowNs() / 1000ull < deadlineUs && m_Video->latest(&latestSeq, &latestPubUs) &&
                    latestSeq == m_PcvrTiming.lastLatchedSeq) {
                    // 串流一幀的長度（半速＝兩個顯示格）。下一張照節拍會在截止時間之前發布，才是「這一格該有新影像」
                    // （半速串流沒有新影像的那一格不等）；最新那一張太舊（超過三幀）＝串流停了，也不等
                    const uint64_t streamPeriodUs =
                        (fs.predictedDisplayPeriod > 0 ? static_cast<uint64_t>(fs.predictedDisplayPeriod) / 1000ull : 0ull) *
                        static_cast<uint64_t>(m_PcvrStreamDiv.load(std::memory_order_relaxed));
                    if (streamPeriodUs > 0 && latestPubUs + streamPeriodUs <= deadlineUs &&
                        latestPubUs + 3 * streamPeriodUs >= deadlineUs) {
                        m_PcvrTiming.waited10s++;
                        if (m_Video->waitNewerThan(latestSeq, deadlineUs)) {
                            m_PcvrTiming.waitSaved10s++;
                        }
                        else {
                            m_PcvrTiming.waitTimeout10s++;
                        }
                    }
                }
            }
#endif
        }
        XrFrameBeginInfo bfi = xrStruct<XrFrameBeginInfo>(XR_TYPE_FRAME_BEGIN_INFO);
        XrResult br;
        {
            const uint64_t tl0 = steadyNowNs();
            std::lock_guard<std::mutex> lk(m_QueueMutex);  // runtime 可能在 xrBeginFrame 用 queue
            const uint64_t tl1 = steadyNowNs();
            {
                XrPhaseScope phase(this, kXrPhaseBegin);  // §VRDUAL-11A：不含等 queue 鎖的時間
                if (!epochLive()) {
                    br = XR_ERROR_SESSION_LOST;
                }
                else {
                    br = xrBeginFrame(m_Session, &bfi);
                }
            }
            m_DiagLockNs = tl1 - tl0;
            m_DiagBeginNs = steadyNowNs() - tl1;
        }
        if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
            break;  // §VRDUAL-11A：看門狗已結束串流，或這條執行緒已經被新的 bringUp 取代
        }
        if (br == XR_FRAME_DISCARDED) {
            // 成功碼：前一格 begin 之後沒有 xrEndFrame 就又 begin，runtime 把前一格作廢。原本只檢查 XR_FAILED，
            // 這個結果看不到。流程照常，只計數（正常是 0）；一場最多印 10 行
            uint64_t n = 0;
            {
                std::lock_guard<std::mutex> lk(m_StatsMutex);
                n = ++m_Stats.discarded;
            }
            if (n <= 10) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] xrBeginFrame returned XR_FRAME_DISCARDED (%llu so far)",
                            static_cast<unsigned long long>(n));
            }
        }
        if (XR_FAILED(br)) {
            continue;
        }

        const uint64_t cpuT0 = steadyNowNs();

        // X3：擺放。第一次 FOCUSED 依頭部水平朝向擺到正前方；recenter 要求（熱鍵／dev）下一幀重擺
        if (fs.shouldRender) {
            if (m_Options.testRecenterSec > 0 && !m_TestRecenterDone &&
                cpuT0 - m_BringUpNs > static_cast<uint64_t>(m_Options.testRecenterSec) * 1000000000ull) {
                m_TestRecenterDone = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev test recenter (--xr-test-recenter-sec %d)",
                            m_Options.testRecenterSec);
                m_Screen->requestRecenter();
            }
            const XrDesktopScreen::Reason why = m_Screen->takePendingPlacement(m_State.load() == XR_SESSION_STATE_FOCUSED);
            if (why != XrDesktopScreen::Reason::None) {
                XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
                const XrResult lr = xrLocateSpace(m_ViewSpace, m_LocalSpace, fs.predictedDisplayTime, &loc);
                // §REVIEW-1215 SV-R073：valid bit 有設但數值是 NaN／Inf 的姿態不拿來擺（會寫進螢幕姿態且不會自動重擺）；
                // 走下面原有的「下一幀再試」。只查有限值，不套 hmdPoseUsable 的全零／零長度規則，模擬頭盔的姿態照舊能擺
                const bool poseFinite = std::isfinite(loc.pose.position.x) && std::isfinite(loc.pose.position.y) &&
                                        std::isfinite(loc.pose.position.z) && std::isfinite(loc.pose.orientation.x) &&
                                        std::isfinite(loc.pose.orientation.y) && std::isfinite(loc.pose.orientation.z) &&
                                        std::isfinite(loc.pose.orientation.w);
                if (XR_SUCCEEDED(lr) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                    (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && poseFinite) {
                    m_Screen->place(loc.pose);
                    const XrPosef qp = m_Screen->quadPose();
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-XR] placement (%s): yaw=%.1f deg head=(%.2f, %.2f, %.2f) screen=(%.2f, %.2f, %.2f) layer=%s",
                                why == XrDesktopScreen::Reason::Initial ? "initial" : "recenter",
                                static_cast<double>(m_Screen->yawRad() * 180.0f / 3.14159265f),
                                static_cast<double>(loc.pose.position.x), static_cast<double>(loc.pose.position.y),
                                static_cast<double>(loc.pose.position.z), static_cast<double>(qp.position.x),
                                static_cast<double>(qp.position.y), static_cast<double>(qp.position.z),
                                m_EnabledExtensions.contains(QLatin1String(kExtCylinder)) ? "cylinder" : "quad");
                    // §XR-KBD-DRAG：重置視角＝拖過的鍵盤也回到螢幕下方
                    if (why == XrDesktopScreen::Reason::Recenter && s_FlatKbPlace.moved()) {
                        s_FlatKbPlace.reset();
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] keyboard back under the screen (recenter)");
                    }
                }
                else if (why == XrDesktopScreen::Reason::Recenter) {
                    m_Screen->requestRecenter();  // head pose 暫時無效：下一幀再試
                }
            }
        }

        const XrCompositionLayerBaseHeader* layers[16];  // §VR-FOVEA-LAYERS：PCVR 多兩個中央區 quad；§VR-FOVEA-REPROJ 再多兩個全視野 quad
        uint32_t layerCount = 0;
        // M4a R1（PCVR）：projection＋淡出 quad（結構體要活到 xrEndFrame）
        XrCompositionLayerProjection proj = xrStruct<XrCompositionLayerProjection>(XR_TYPE_COMPOSITION_LAYER_PROJECTION);
        XrCompositionLayerProjectionView projViews[2] = {
            xrStruct<XrCompositionLayerProjectionView>(XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW),
            xrStruct<XrCompositionLayerProjectionView>(XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW)};
        XrCompositionLayerQuad fade = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad quad = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
#ifdef Q_OS_ANDROID
        // §VIPLE-QUEST-P3：沒有影像時的全視野黑（頭部鎖定）
        XrCompositionLayerQuad questBlack = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
#endif
        XrCompositionLayerCylinderKHR cyl = xrStruct<XrCompositionLayerCylinderKHR>(XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR);
        XrCompositionLayerQuad status = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad quadEye2 = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §VR-PLAYER 右眼
        XrCompositionLayerQuad panelLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad subLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad toastLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §VR-PADMODE
        XrCompositionLayerQuad introLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §VR-DUAL-INTRO
        XrCompositionLayerQuad battLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §VR-LOWBATT
        XrCompositionLayerQuad hudLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §VR-HUD
        // §XR-HUD-ORDER（2026-11-13）：合成層是照送出的順序疊的（後送的在上面），不看遠近。PCVR 的影像在這之前就送了，
        // 提示與低電量圖示可以馬上接在後面；2D 串流、影片、介面的螢幕是後面才送的 quad，這兩層要等螢幕、鍵盤、指標
        // 都送完再接，不然整片被螢幕蓋住（2D 的手把模式提示就是這樣看不到）。
        bool toastPending = false, battPending = false;
        XrCompositionLayerQuad insetQ[2] = {xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD),
                                            xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD)};  // §VR-FOVEA-LAYERS
        XrCompositionLayerQuad fullQ[2] = {xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD),
                                           xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD)};  // §VR-FOVEA-REPROJ
        // §REVIEW-1119：送出前重建 projection（relatch／synthGuard）時要照同一套做法重建，所以記下這一格用的設定
        bool pcvrInsetsOn = false;      // 這一格有疊注視點 quad（insetQ 已在 layers[] 裡）
        bool pcvrFullQuadsOn = false;   // 這一格有疊全視野 quad（fullQ 已在 layers[] 裡）
        int pcvrLayersMode = 0;
        float playerEyeAspect = 0.0f;  // §VR-PLAYER：這一格每眼的畫面比例（螢幕高度＝寬÷它）
        if (m_BaseScreenW <= 0.0f) {
            m_BaseScreenW = m_Screen->quadWidthM();  // §XR-SCREEN-SIZE：第一格時還沒有改過大小
        }
        // §XR-SCREEN-SIZE：XR 桌面也用同一組要求（setDesktopScreenScale）
        if ((m_Options.player || !m_Options.pcvr) && m_PlayerScreenDirty.exchange(false, std::memory_order_acq_rel)) {
            m_Screen->setGeometry(m_PlayerDistM.load(std::memory_order_relaxed), m_PlayerFovDeg.load(std::memory_order_relaxed));
            if (!m_Options.player) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] screen geometry applied: %.2f m wide at %.2f m (%.0f%% of %.2f m)",
                            static_cast<double>(m_Screen->quadWidthM()), static_cast<double>(m_Screen->distanceM()),
                            m_BaseScreenW > 0.0f ? 100.0 * m_Screen->quadWidthM() / m_BaseScreenW : 0.0, static_cast<double>(m_BaseScreenW));
            }
        }
        // §VR-PLAYER：一律 quad（控制列擺在螢幕下緣、射線求交照 quad 算）
        const bool useCylinder = !m_Options.player && m_EnabledExtensions.contains(QLatin1String(kExtCylinder));
        // §VR-SHELL：顯示介面時螢幕的位置改放介面畫面，不碰影像（影片模式結束後留下的最後一張也不顯示）
        const bool shellOn = m_ShellSwapchain != XR_NULL_HANDLE && m_ShellActive.load(std::memory_order_acquire);
        bool shellLayer = false;
        const float screenW = m_Screen->quadWidthM();
        bool videoLayer = false;
        bool loadingLayer = false;
        bool questBlackLayer = false;  // §VIPLE-QUEST-P3：這一格送的是全視野黑（Android）
        float screenAspect = static_cast<float>(m_Options.quadWidth) / static_cast<float>(m_Options.quadHeight);
        uint64_t videoGen = 0;
#ifdef HAVE_XR_VIDEO
        // X3：影像由 XrVideo 的 render thread 畫，這裡只引用最後 release 的影像（沒有新幀時就是
        // 自有的最後一幀複本）。> 1 s 沒更新疊狀態條；> 5 s 改回 loading quad。
        XrVideo::Current vcur;
        // §VR-LDIAG：這一格的顯示週期（µs），算每個顯示格的內容年齡用
        const uint32_t periodUs = fs.predictedDisplayPeriod > 0
                                      ? static_cast<uint32_t>((std::min<uint64_t>)(static_cast<uint64_t>(fs.predictedDisplayPeriod) / 1000ull, 0xffffffffu))
                                      : 0u;
        if (m_Video != nullptr && m_Options.pcvr) {
            // §VR-FOVEA：正前方（tangent 0）在每隻眼影像裡的位置，和 host 合成器用同一組視角算。水平、垂直都是每眼
            // 各自算（host 也是）：垂直原本只用左眼的上下視角，兩眼的上下視角不同時右眼會還原錯位置
            // （見 xrvideo.cpp 的 kFovHeader）
            // §VR-FOVEA-TILES：分塊的畫面沒有幾何變形（server 這時不回 fovea=，下面走「不還原」那一支）
            m_Video->setTiles(m_PcvrTileW.load(std::memory_order_relaxed), m_PcvrTileH.load(std::memory_order_relaxed),
                              m_PcvrTileRW.load(std::memory_order_relaxed), m_PcvrTileRH.load(std::memory_order_relaxed));
            const int fpct = m_PcvrFoveaPct.load(std::memory_order_relaxed);
            // §REVIEW-1111（第二輪）：第一次 xrLocateViews 之前 m_Fov 全是 0，l/(l+r) 是 0/0＝NaN，而 std::clamp 對 NaN
            // 原樣放行，NaN 就進了注視點的中心。視角還沒有值時用正中央。
            const auto fovCentre = [](float a, float b) {
                return (a + b) > 1e-6f ? std::clamp(a / (a + b), 0.05f, 0.95f) : 0.5f;
            };
            if (fpct > 100 && fpct <= 250) {
                const float l0 = std::tan(-m_Fov[0].angleLeft), r0 = std::tan(m_Fov[0].angleRight);
                const float l1 = std::tan(-m_Fov[1].angleLeft), r1 = std::tan(m_Fov[1].angleRight);
                const float u0 = std::tan(m_Fov[0].angleUp), d0 = std::tan(-m_Fov[0].angleDown);
                const float u1 = std::tan(m_Fov[1].angleUp), d1 = std::tan(-m_Fov[1].angleDown);
                const int insetU0 = m_PcvrFoveaInsetU0.load(std::memory_order_relaxed);
                m_Video->setFoveation(100.0f / static_cast<float>(fpct), fovCentre(l0, r0),
                                      fovCentre(l1, r1), fovCentre(u0, d0),
                                      fovCentre(u1, d1),
                                      insetU0 >= 1000 && insetU0 <= 9000 ? static_cast<float>(insetU0) / 10000.0f : 0.0f);
            }
            else if (m_PcvrTileW.load(std::memory_order_relaxed) > 0) {
                // §VR-FOVEA-TILES：不還原（a＝1），但補幀估位移時要知道每眼正前方在影像裡的位置（扣掉頭部轉動用）
                const float l0 = std::tan(-m_Fov[0].angleLeft), r0 = std::tan(m_Fov[0].angleRight);
                const float l1 = std::tan(-m_Fov[1].angleLeft), r1 = std::tan(m_Fov[1].angleRight);
                const float u0 = std::tan(m_Fov[0].angleUp), d0 = std::tan(-m_Fov[0].angleDown);
                const float u1 = std::tan(m_Fov[1].angleUp), d1 = std::tan(-m_Fov[1].angleDown);
                m_Video->setFoveation(1.0f, fovCentre(l0, r0), fovCentre(l1, r1),
                                      fovCentre(u0, d0), fovCentre(u1, d1));
            }
            else {
                // §VR-SYNTH-EYE-CENTRE（2026-12-18）：注視點關、沒有分塊（一卡一眼的雙路場次也走這裡）。不還原（a＝1，vs_unwarp
                // 直接返回、不看中心），但補幀把頭部轉動換算成每個像素的位移時要用正前方在影像裡的位置——原本寫死 0.5，
                // 每眼投影不對稱時整張的頭部轉動補償偏一點，補出來的那一格有小偏移。改用每眼投影真正的中心（xreyecentre.h；
                // 視角還沒有值時仍是 0.5）。沒開補幀的場次沒有任何路徑讀這組中心，畫面不變；雙路場次
                // 補幀時（§VR-SYNTH-DUAL）讀的也是這一組
                const xreye::Centre c0 = xreye::fromAngles(m_Fov[0].angleLeft, m_Fov[0].angleRight, m_Fov[0].angleUp, m_Fov[0].angleDown);
                const xreye::Centre c1 = xreye::fromAngles(m_Fov[1].angleLeft, m_Fov[1].angleRight, m_Fov[1].angleUp, m_Fov[1].angleDown);
                m_Video->setFoveation(1.0f, c0.x, c1.x, c0.y, c1.y);
                const float now4[4] = {c0.x, c1.x, c0.y, c1.y};
                // 視角有值之後，值變了才印（§VR-VIEWS-LOCK 之後一場通常只有一行）
                bool differs = false;
                for (int i = 0; i < 4; i++) {
                    differs = differs || std::fabs(now4[i] - m_EyeCentreLogged[i]) > 1e-4f;
                }
                if (differs && m_Fov[0].angleRight - m_Fov[0].angleLeft > 1e-3f && m_Fov[1].angleRight - m_Fov[1].angleLeft > 1e-3f) {
                    for (int i = 0; i < 4; i++) {
                        m_EyeCentreLogged[i] = now4[i];
                    }
                    m_AsyncLog.postf("[VIPLE-VR-SYNTH] eye centre (fovea off): L=(%.4f,%.4f) R=(%.4f,%.4f) from each eye's fov "
                                     "(used by frame synthesis when it is on; dual=%d)",
                                     c0.x, c0.y, c1.x, c1.y, VrDualEye::active() ? 1 : 0);
                }
            }
        }
        if (m_Video != nullptr && (m_Options.pcvrSynth || m_Options.pcvrSynthAuto) && m_Fov[0].angleRight - m_Fov[0].angleLeft > 1e-3f) {
            // §VR-SYNTH：串流用的每眼視角（含 overscan），合成時把頭部轉動換算成影像位移用
            m_Video->setEyeFovTan(std::tan(-m_Fov[0].angleLeft) + std::tan(m_Fov[0].angleRight),
                                  std::tan(m_Fov[0].angleUp) + std::tan(-m_Fov[0].angleDown));
        }
        bool haveVideo = !shellOn && fs.shouldRender && m_Video != nullptr &&
                         m_Video->current(&vcur, static_cast<int64_t>(fs.predictedDisplayTime), static_cast<int64_t>(fs.predictedDisplayPeriod));
#ifdef Q_OS_ANDROID
        // §VIPLE-QUEST-P3：收尾要求（shutdown 已等過黑畫面）時這一格不送串流影像，改送全視野黑
        if (m_ExitBlankRequested.load(std::memory_order_acquire)) {
            haveVideo = false;
        }
#endif
        if (m_Video != nullptr && !haveVideo) {
            // §VR-BUFFER-SHED：沒有呼叫 current() 的格（短暫拿下頭盔、殼層蓋住畫面等）也要從第一次就清掉
            // 數到一半的視窗；只靠 display idle 要等 1 秒，短於 1 秒的暫停不會觸發
            if (!videoHidden) {
                videoHidden = true;
                m_Video->resetBufferShed();
            }
        }
        else {
            videoHidden = false;
        }
        int stale = 0;
        if (haveVideo) {
            const uint64_t nowUs = cpuT0 / 1000ull;
            const uint64_t ageMs = nowUs > vcur.lastDrawnUs ? (nowUs - vcur.lastDrawnUs) / 1000ull : 0;
            // §VR-PLAYER：暫停時同一張停多久都正常，一律當成 live
            stale = m_Options.player ? 1 : (ageMs < 1000 ? 1 : (ageMs < 5000 ? 2 : 3));
        }
        if (m_Options.pcvr && fs.shouldRender) {
            // M4a R1：projection。pose＝0x81 帶回的 renderPose∘eyeToHead；>500 ms 沒新幀疊半透明黑、
            // >2000 ms 改 loading quad（下面 β 的 loading 分支，因為 videoLayer 維持 false）。
            // §VR-STALE（2026-10-03，Frame 實測）：原本是 100／250 ms。Wi-Fi 上一次短暫斷訊就超過 100 ms
            // （10 分鐘 22 次變暗），258 ms 的那一次直接切到 loading 環境——使用者看到的是「畫面丟失」。
            // 最後一幀由 runtime 依頭部轉動重投影，短暫凍結比變暗或換場景不突兀；真的斷了（>2 s）才換。
            uint64_t ageMs = 0;
            if (haveVideo) {
                const uint64_t nowUs = cpuT0 / 1000ull;
                ageMs = nowUs > vcur.lastDrawnUs ? (nowUs - vcur.lastDrawnUs) / 1000ull : 0;
            }
            int ps = 0;
            // §REVIEW-1119：姿態不是有限值，或四元數長度是 0，就跟沒有 meta 一樣：不建 projection、不記姿態誤差，
            // 這一格改走載入畫面。不然 NaN 會送進 xrEndFrame，runtime 可能連續拒收、畫面變黑。
            if (haveVideo && vcur.hasMeta && renderPoseUsable(vcur.meta.renderRot, vcur.meta.renderPos)) {
                ps = ageMs < 500 ? 1 : (ageMs < 2000 ? 2 : 3);
            }
            else if (haveVideo) {
                std::lock_guard<std::mutex> lk(m_StatsMutex);
                m_ProjNoMeta++;
                m_PcvrTiming.metaMissTotal++;
            }
            if (ps != m_PcvrStale) {
                static const char* const kPcvrName[] = {"no-video", "live", "fade", "loading"};
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] pcvr video state %s -> %s (age %llu ms)",
                            kPcvrName[m_PcvrStale], kPcvrName[ps], static_cast<unsigned long long>(ageMs));
                m_PcvrStale = ps;
            }
            if (ps == 1 || ps == 2) {
                if (buildProjection(vcur.subImage.swapchain, vcur.subImage.imageRect, vcur.meta.renderRot,
                                    vcur.meta.renderPos, vcur.meta.echoSampleId, &proj, projViews)) {
                    // §VR-FOVEA-BOUNDS（2026-11-11，使用者配戴回報）：走出遊玩範圍時，頭盔的系統會把場景（projection 層）
                    // 換成外界景物，但疊在上面的 quad 層不會跟著換——注視點那一塊還留著遊戲畫面。
                    // 頭在遊玩範圍外時不疊那一塊（只剩全視野那一層，交給系統處理）。
                    // §VR-FOVEA-FOCUS（2026-12-07）：session 不是 FOCUSED（系統畫面蓋在上面）時也不疊。
                    // 範圍矩形是 runtime 沒有邊界時的預設值（1.00 x 1.00 m）時不拿來判斷，見 xrfoveabounds.h。
                    const bool focused = m_State.load() == XR_SESSION_STATE_FOCUSED;
                    if (vcur.hasInset && focused == m_InsetsFocusOff) {
                        m_InsetsFocusOff = !focused;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FOVEA] session %s: centre quads %s",
                                    focused ? "is focused again" : sessionStateName(m_State.load()), focused ? "on" : "off");
                    }
                    const bool insets = xrfoveabounds::insetQuadsAllowed(
                        vcur.hasInset, focused, vcur.hasInset && headOutsidePlayArea(projViews, fs.predictedDisplayTime));
                    // §VR-FOVEA-REPROJ（2026-11-15）：有注視點 quad 時，兩種圖層對頭部平移的補償要一致（見 xrdevknobs.h）
                    int layersMode = insets ? xrdev::effectiveLayersMode() : 0;
                    if (const int cyc = xrdev::effectiveCycleSec(); insets && cyc > 0) {
                        // 同一場內輪流三種做法，換的時候在畫面上標 A／B／C（見 xrdevknobs.h 的 cycleSec）
                        if (m_LayersCycleStartNs == 0) {
                            m_LayersCycleStartNs = cpuT0;
                        }
                        const int phase = static_cast<int>(((cpuT0 - m_LayersCycleStartNs) / (static_cast<uint64_t>(cyc) * 1000000000ull)) % 3ull);
                        layersMode = phase;
                        if (phase != m_LayersCyclePhase) {
                            m_LayersCyclePhase = phase;
                            showToast(QString(QChar(QLatin1Char(static_cast<char>('A' + phase)))), 2500);
                        }
                    }
                    else if (const int ncyc = xrdev::effectiveNoInsetCycleSec(); !vcur.hasInset && ncyc > 0) {
                        // 實驗（見 xrdevknobs.h 的 kNoInsetCycleDefaultSec）：沒開注視點時在 A＝原本、B＝只補轉動 之間切換
                        if (m_LayersCycleStartNs == 0) {
                            m_LayersCycleStartNs = cpuT0;
                        }
                        const int phase = static_cast<int>(((cpuT0 - m_LayersCycleStartNs) / (static_cast<uint64_t>(ncyc) * 1000000000ull)) % 2ull);
                        layersMode = phase;
                        if (phase != m_LayersCyclePhase) {
                            m_LayersCyclePhase = phase;
                            showToast(QString(QChar(QLatin1Char(static_cast<char>('A' + phase)))), 2500);
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FOVEA] layers (no gaze quads): mode %d (%s)", phase,
                                        phase == 0 ? "projection keeps the eye positions it was rendered from" :
                                                     "projection uses the eye positions at display time, so only rotation is reprojected");
                        }
                    }
                    if (layersMode != m_LoggedLayersMode && insets) {
                        m_LoggedLayersMode = layersMode;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-VR-FOVEA] layers: mode %d (%s)", layersMode,
                                    layersMode == 0 ? "projection keeps the eye positions it was rendered from" :
                                    layersMode == 1 ? "projection uses the eye positions at display time, so only rotation is reprojected - same as the gaze quads" :
                                                      "as mode 1, plus the whole view is also drawn as quads on the same path as the gaze quads");
                    }
                    if (layersMode >= 1) {
                        relocateViewsToDisplay(projViews);
                    }
                    pcvrLayersMode = layersMode;
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                    if (insets) {
                        if (layersMode >= 2 && buildFullQuads(projViews, fullQ)) {
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fullQ[0]);
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fullQ[1]);
                            pcvrFullQuadsOn = true;
                        }
                        if (buildInsetQuads(vcur.subImage.swapchain, vcur.insetRect, vcur.insetOut, projViews, insetQ)) {
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&insetQ[0]);
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&insetQ[1]);
                            pcvrInsetsOn = true;
                        }
                    }
                    videoLayer = true;
                    videoGen = vcur.generation;
                    m_RateSynthShown = vcur.synthShown;  // §VR-MODES：pcvrRateSlot 要知道這一格有沒有補幀可顯示
                    m_RateNoSynthWhy = vcur.noSynthWhy;
                    pcvrTimingOnLatch(vcur.seq, vcur.lastDrawnUs, vcur.renderUs, vcur.hasMeta,
                                      vcur.meta.echoSampleId, cpuT0, periodUs, vcur.fbSeq, vcur.fbDrawnUs, true, vcur.hostGapCum,
                                      vcur.fbHostFrame, vcur.decodedUs);
                    pcvrPoseErr(vcur.meta.renderRot, vcur.meta.renderPos, vcur.seq != m_PoseErrLastSeq);
                    m_PoseErrLastSeq = vcur.seq;
#ifdef Q_OS_ANDROID
                    // §VIPLE-QUEST-P3：projection 每眼的 subImage（已內縮 1 px）。一場一次
                    if (!m_LoggedQuestInset) {
                        m_LoggedQuestInset = true;
                        const XrRect2Di& l = projViews[0].subImage.imageRect;
                        const XrRect2Di& r = projViews[1].subImage.imageRect;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-QUEST-P3] video layer=projection subImage L=(%d,%d %dx%d) R=(%d,%d %dx%d) (android 1 px inset)",
                                    l.offset.x, l.offset.y, l.extent.width, l.extent.height, r.offset.x, r.offset.y,
                                    r.extent.width, r.extent.height);
                    }
#endif
                    std::lock_guard<std::mutex> lk(m_StatsMutex);
                    m_ProjFrames++;
                }
            }
            if (videoLayer && ps == 2 &&
                ensureSolidQuad(m_FadeSwapchain, m_FadeImages, m_FadeImageCount, &m_FadeReady, 0.0f, 0.0f, 0.0f, 0.6f)) {
                fade.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                fade.space = m_ViewSpace;
                fade.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                fade.subImage.swapchain = m_FadeSwapchain;
                fade.subImage.imageRect.offset = {0, 0};
                fade.subImage.imageRect.extent = {8, 8};
                fade.subImage.imageArrayIndex = 0;
                fade.pose.orientation.w = 1.0f;
                fade.pose.position = {0.0f, 0.0f, -0.3f};
                fade.size = {3.0f, 3.0f};  // 0.3 m 前方 3 m 寬：蓋住整個視野
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&fade);
            }
        }
        if (m_Options.pcvr) {
            pcvrTimingTick(cpuT0, static_cast<uint64_t>(fs.predictedDisplayPeriod));  // M4a R3
        }
        // §VR-DUAL-INTRO：一卡一眼的過場面板——固定在空間裡（開始那一刻的正前方 2.2 m、和眼睛同高、只照水平朝向擺），
        // 寬 2.6 m（約 61°）。半透明，疊在遊戲畫面上：等待時後面是黑的，遊戲接上之後面板淡出、遊戲露出來。
        if (m_Options.pcvr && m_IntroSwapchain != XR_NULL_HANDLE) {
            if (!m_IntroRunning.load(std::memory_order_acquire)) {
                m_IntroUploaded = false;
                m_IntroPlaced = false;
            }
            else if (fs.shouldRender && m_ViewSpace != XR_NULL_HANDLE && m_TrackSpace != XR_NULL_HANDLE && layerCount < 14) {
                QImage img;
                {
                    std::lock_guard<std::mutex> lk(m_IntroMutex);
                    if (m_IntroDirty) {
                        img = m_IntroImg;
                        m_IntroDirty = false;
                    }
                }
                if (!img.isNull() && uploadImage(m_IntroSwapchain, m_IntroImages, m_IntroImageCount, img)) {
                    if (!m_IntroUploaded) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] first picture uploaded (%dx%d)", img.width(), img.height());
                    }
                    m_IntroUploaded = true;
                }
                if (!m_IntroPlaced) {
                    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
                    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                    if (XR_SUCCEEDED(xrLocateSpace(m_ViewSpace, m_TrackSpace, fs.predictedDisplayTime, &loc)) &&
                        (loc.locationFlags & need) == need) {
                        const XrRay::Vec3 f = XrRay::rotate(loc.pose.orientation, {0.0f, 0.0f, -1.0f});
                        const float yaw = (std::fabs(f.x) + std::fabs(f.z)) > 1e-3f ? std::atan2(-f.x, -f.z) : 0.0f;
                        const float dist = 2.2f;
                        m_IntroPose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
                        m_IntroPose.position = {loc.pose.position.x - std::sin(yaw) * dist, loc.pose.position.y,
                                                loc.pose.position.z - std::cos(yaw) * dist};
                        m_IntroPlaced = true;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-INTRO] panel placed %.1f m ahead (yaw %.0f deg, eye height %.2f m)",
                                    static_cast<double>(dist), static_cast<double>(yaw) * 57.29578, static_cast<double>(loc.pose.position.y));
                    }
                }
                if (m_IntroUploaded && m_IntroPlaced) {
                    const float w = 2.6f;
                    introLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    introLayer.space = m_TrackSpace;
                    introLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    introLayer.subImage.swapchain = m_IntroSwapchain;
                    introLayer.subImage.imageRect.offset = {0, 0};
                    introLayer.subImage.imageRect.extent = {XrIntro::kWidth, XrIntro::kHeight};
                    introLayer.subImage.imageArrayIndex = 0;
                    introLayer.pose = m_IntroPose;
                    introLayer.size = {w, w * static_cast<float>(XrIntro::kHeight) / static_cast<float>(XrIntro::kWidth)};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&introLayer);
                }
            }
        }
        // §VR-HUD：「串流狀態」面板——跟著頭（view space），固定於視野水平正中、中心偏下約 13.5°、深度 1.8 m
        // （常數集中在 xrstatuslogic.h）。只要畫面在渲染且 session 為 VISIBLE／FOCUSED 就顯示，避免短暫系統提示閃掉。
        // 過場還在播、虛擬鍵盤開著時不疊；主執行緒看 statusPanelAllowed()／statusPanelBlockReason()。
        // 排在提示之前：萬一重疊，短暫的提示在上面
        if (m_Options.pcvr) {
            const XrSessionState st = static_cast<XrSessionState>(m_State.load());
            xrstatus::BlockReason blockReason = xrstatus::BlockReason::None;
            if (m_HudSwapchain == XR_NULL_HANDLE || m_ViewSpace == XR_NULL_HANDLE) {
                blockReason = xrstatus::BlockReason::NoSwapchain;
            }
            else if (!fs.shouldRender) {
                blockReason = xrstatus::BlockReason::NotRendering;
            }
            else if (st != XR_SESSION_STATE_FOCUSED && st != XR_SESSION_STATE_VISIBLE) {
                blockReason = xrstatus::BlockReason::NotVisible;
            }
            else if (m_IntroRunning.load(std::memory_order_acquire)) {
                blockReason = xrstatus::BlockReason::IntroRunning;
            }
            else if (m_VrCtl != nullptr && m_VrCtl->keyboardOpen()) {
                blockReason = xrstatus::BlockReason::KeyboardOpen;
            }
            const bool allowed = (blockReason == xrstatus::BlockReason::None);
            m_HudBlockReason.store(static_cast<uint8_t>(blockReason), std::memory_order_relaxed);
            m_HudAllowed.store(allowed, std::memory_order_relaxed);
            if (allowed && m_HudVisible.load(std::memory_order_acquire) && layerCount < 9) {
                QImage img;
                {
                    std::lock_guard<std::mutex> lk(m_HudMutex);
                    if (m_HudDirty) {
                        // 前 30 次每格重試；超過後每 60 格（約 0.5 秒）仍繼續重試，不永久放棄上傳
                        if (m_HudUploadRetries < 30 || (m_HudUploadRetries % 60) == 0) {
                            img = m_HudImg;
                            m_HudDirty = false;
                        }
                        else {
                            ++m_HudUploadRetries;
                        }
                    }
                }
                if (!img.isNull() && img.width() == xrstatus::kImageW && img.height() == xrstatus::kImageH) {
                    if (uploadImage(m_HudSwapchain, m_HudImages, m_HudImageCount, img)) {
                        if (m_HudUploadRetries > 0) {
                            m_AsyncLog.postf("[VIPLE-VR-HUD] panel texture upload recovered after %d failed attempt(s)", m_HudUploadRetries);
                        }
                        m_HudUploaded = true;
                        m_HudUploadRetries = 0;
                    }
                    else {
                        const int prev = m_HudUploadRetries++;
                        if (prev == 0) {
                            m_AsyncLog.postf("[VIPLE-VR-HUD] panel texture upload failed; retrying");
                        }
                        std::lock_guard<std::mutex> lk(m_HudMutex);
                        m_HudDirty = true;
                    }
                }
                if (m_HudUploaded) {
                    hudLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    hudLayer.space = m_ViewSpace;
                    hudLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    hudLayer.subImage.swapchain = m_HudSwapchain;
                    hudLayer.subImage.imageRect.offset = {0, 0};
                    hudLayer.subImage.imageRect.extent = {xrstatus::kImageW, xrstatus::kImageH};
                    hudLayer.subImage.imageArrayIndex = 0;
                    hudLayer.pose.orientation.w = 1.0f;
                    hudLayer.pose.position = {xrstatus::kPosX, xrstatus::kPosY, xrstatus::kPosZ};
                    hudLayer.size = {xrstatus::kWidthM, xrstatus::kHeightM};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hudLayer);
                }
            }
        }
        // §VR-PADMODE：PCVR 提示——跟著頭（view space），正前方 1 m、往下 0.18 m、寬 0.62 m，蓋在遊戲畫面上
        // （§VR-HUD：提示、電量、鍵盤的圖層門檻都比原本多 1，留給前面的狀態面板；陣列與 runtime 的上限是 16）
        if (fs.shouldRender && m_ToastSwapchain != XR_NULL_HANDLE && m_ViewSpace != XR_NULL_HANDLE && layerCount < 10) {
            const int64_t until = m_ToastUntilMs.load(std::memory_order_acquire);
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool toastOn = until != 0 && nowMs < until;
            // §TIPS：載入中的操作說明。2D 串流有影像就算載入完成
            if (haveVideo && !m_Options.pcvr) {
                endLoadingTip();
            }
            const int tipState = m_TipState.load(std::memory_order_acquire);
            const bool tipOn = tipState != kTipOff && m_TipGate.visible(nowMs, tipState == kTipContentUp);
            if (tipState != kTipOff && !tipOn) {
                m_TipState.store(kTipOff, std::memory_order_release);
            }
            if (toastOn || tipOn) {
                QImage img;
                if (!toastOn) {
                    if (!m_ToastTexIsTip && m_TipUploadRetries <= 30) {
                        if (uploadImage(m_ToastSwapchain, m_ToastImages, m_ToastImageCount, m_TipImg)) {
                            m_ToastTexIsTip = true;
                            m_ToastUploaded = true;
                            m_TipUploadRetries = 0;
                        }
                        else {
                            m_TipUploadRetries++;
                        }
                    }
                }
                else {
                    std::lock_guard<std::mutex> lk(m_ToastMutex);
                    if (m_ToastDirty) {
                        img = m_ToastImg;
                        m_ToastDirty = false;
                    }
                }
                if (!img.isNull() && img.width() == kToastW && img.height() == kToastH) {
                    // §REVIEW-1111（第二輪）：同低電量圖示——上傳失敗就下一格再試，否則這一則提示不會出現
                    if (uploadImage(m_ToastSwapchain, m_ToastImages, m_ToastImageCount, img)) {
                        m_ToastUploaded = true;
                        m_ToastTexIsTip = false;
                        m_ToastUploadRetries = 0;
                    }
                    else if (++m_ToastUploadRetries <= 30) {
                        std::lock_guard<std::mutex> lk(m_ToastMutex);
                        m_ToastDirty = true;
                    }
                    else {
                        m_ToastUploadRetries = 0;
                    }
                }
                if (m_ToastUploaded && m_ToastTexIsTip == !toastOn) {
                    if (!toastOn) {
                        m_TipGate.shown(nowMs);
                    }
                    const float w = 0.62f;
                    toastLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    toastLayer.space = m_ViewSpace;
                    toastLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    toastLayer.subImage.swapchain = m_ToastSwapchain;
                    toastLayer.subImage.imageRect.offset = {0, 0};
                    toastLayer.subImage.imageRect.extent = {kToastW, kToastH};
                    toastLayer.subImage.imageArrayIndex = 0;
                    toastLayer.pose.orientation.w = 1.0f;
                    toastLayer.pose.position = {0.0f, -0.18f, -1.0f};
                    toastLayer.size = {w, w * static_cast<float>(kToastH) / static_cast<float>(kToastW)};
                    // 沒有影像時後面會放一塊不透明的載入 quad，圖層照順序疊：這時提示也要排到最後，不然整條被蓋住
                    if (m_Options.pcvr && videoLayer) {
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&toastLayer);
                    }
                    else {
                        toastPending = true;
                    }
                }
            }
        }
        // §VR-LOWBATT：低電量圖示——跟著頭（view space），前方 1 m、右 0.30 m、上 0.22 m，寬 0.13 m（約 7.4°）
        if (fs.shouldRender && m_BattSwapchain != XR_NULL_HANDLE && m_ViewSpace != XR_NULL_HANDLE &&
            m_BattVisible.load(std::memory_order_acquire) && layerCount < 10) {
            QImage img;
            {
                std::lock_guard<std::mutex> lk(m_BattMutex);
                if (m_BattDirty) {
                    img = m_BattImg;
                    m_BattDirty = false;
                }
            }
            if (!img.isNull() && img.width() == kBattW && img.height() == kBattH) {
                // §REVIEW-1111：上傳失敗（上一筆上傳還沒做完、等不到影像）就下一格再試。原本失敗了也把「要更新」清掉，
                // 而電量百分比不變就不會再送圖——聽得到提示音、圖示卻整場都不出現。最多試 30 次，免得一直失敗時拖住每一格。
                if (uploadImage(m_BattSwapchain, m_BattImages, m_BattImageCount, img)) {
                    m_BattUploaded = true;
                    m_BattUploadRetries = 0;
                }
                else if (++m_BattUploadRetries <= 30) {
                    std::lock_guard<std::mutex> lk(m_BattMutex);
                    m_BattDirty = true;  // m_BattImg 還在（或已經被更新的圖換掉），下一格再傳
                }
                else {
                    m_BattUploadRetries = 0;
                }
            }
            if (m_BattUploaded) {
                const float w = 0.13f;
                battLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                battLayer.space = m_ViewSpace;
                battLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                battLayer.subImage.swapchain = m_BattSwapchain;
                battLayer.subImage.imageRect.offset = {0, 0};
                battLayer.subImage.imageRect.extent = {kBattW, kBattH};
                battLayer.subImage.imageArrayIndex = 0;
                battLayer.pose.orientation.w = 1.0f;
                battLayer.pose.position = {0.30f, 0.22f, -1.0f};
                battLayer.size = {w, w * static_cast<float>(kBattH) / static_cast<float>(kBattW)};
                if (m_Options.pcvr) {
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&battLayer);
                }
                else {
                    battPending = true;
                }
            }
        }
        // §VR-PLAYER（V2）：180°／360°——影像 render thread 改畫進全景材質，這裡每一格依兩眼的姿態畫投影影像
        const int playerProj = m_Options.player ? m_PlayerProj.load(std::memory_order_relaxed) : 0;
        bool immersiveShown = false;
        if (m_Options.player && m_Video != nullptr && !shellOn) {
            m_Video->setImmersive(playerProj != 0);
            if (playerProj != 0 && fs.shouldRender && m_Video->immersiveReady()) {
                XrViewLocateInfo li = xrStruct<XrViewLocateInfo>(XR_TYPE_VIEW_LOCATE_INFO);
                li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                li.displayTime = fs.predictedDisplayTime;
                li.space = m_LocalSpace;
                XrViewState vs = xrStruct<XrViewState>(XR_TYPE_VIEW_STATE);
                XrView views[2] = {xrStruct<XrView>(XR_TYPE_VIEW), xrStruct<XrView>(XR_TYPE_VIEW)};
                uint32_t vc = 0;
                if (XR_SUCCEEDED(xrLocateViews(m_Session, &li, &vs, 2, &vc, views)) && vc == 2 &&
                    (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
                    // 每眼的像素：照 runtime 建議的尺寸，最大 2048（全景影像的細節本來就不多，畫太大只是多耗 GPU）
                    const uint32_t rw = m_RecW > 0 ? m_RecW : 1600, rh = m_RecH > 0 ? m_RecH : 1600;
                    const float sc = std::min(1.0f, 2048.0f / static_cast<float>(std::max(rw, rh)));
                    const int eyeW = std::max(256, static_cast<int>(static_cast<float>(rw) * sc));
                    const int eyeH = std::max(256, static_cast<int>(static_cast<float>(rh) * sc));
                    XrSwapchainSubImage sub[2] = {};
                    if (m_Video->renderImmersive(m_Session, views, playerProj, m_PlayerStereo.load(std::memory_order_relaxed),
                                                 m_Screen->yawRad(), m_PlayerEyeOffRad.load(std::memory_order_relaxed), eyeW, eyeH,
                                                 sub)) {
                        for (int e = 0; e < 2; e++) {
                            projViews[e].pose = views[e].pose;
                            // §REVIEW-1104：POSITION_VALID 沒設時 position 不可用，歸零；方向有效仍照送全景層
                            if ((vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0) {
                                projViews[e].pose.position = {0.0f, 0.0f, 0.0f};
                            }
                            projViews[e].fov = views[e].fov;
                            projViews[e].subImage = sub[e];
                        }
                        proj.layerFlags = 0;
                        proj.space = m_LocalSpace;
                        proj.viewCount = 2;
                        proj.views = projViews;
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                        videoLayer = true;
                        immersiveShown = true;
                        if (!m_LoggedLayerKind) {
                            m_LoggedLayerKind = true;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video layer: projection (immersive %d) %dx%d per eye",
                                        playerProj, eyeW, eyeH);
                        }
                    }
                }
            }
        }
        if (!m_Options.pcvr && fs.shouldRender && stale != m_StaleState) {
            static const char* const kStaleName[] = {"no-video", "live", "stale", "lost"};
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video state %s -> %s",
                        kStaleName[m_StaleState], kStaleName[stale]);
            m_StaleState = stale;
        }
        if (!m_Options.pcvr && haveVideo && stale != 3 && playerProj == 0) {
            const float screenH = (useCylinder ? m_Screen->cylinderRadiusM() * m_Screen->cylinderAngleRad() : screenW) /
                                  vcur.aspect;
#ifdef Q_OS_ANDROID
            // §VIPLE-QUEST-P3：2D／vr_screen 走的是 cylinder 還是 quad，以及 subImage 內縮前後的值（一場一次）
            if (!m_LoggedQuestInset) {
                m_LoggedQuestInset = true;
                const XrRect2Di src = vcur.subImage.imageRect;
                const XrRect2Di ins = questInsetSubRect(src);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-QUEST-P3] video layer=%s (cylinder ext=%d) subImage src=(%d,%d %dx%d) inset=(%d,%d %dx%d)",
                            useCylinder ? "cylinder" : "quad", m_EnabledExtensions.contains(QLatin1String(kExtCylinder)) ? 1 : 0,
                            src.offset.x, src.offset.y, src.extent.width, src.extent.height, ins.offset.x, ins.offset.y,
                            ins.extent.width, ins.extent.height);
            }
#endif
            if (useCylinder) {
                cyl.layerFlags = 0;
                cyl.space = m_LocalSpace;
                cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                cyl.subImage = vcur.subImage;
#ifdef Q_OS_ANDROID
                cyl.subImage.imageRect = questInsetSubRect(cyl.subImage.imageRect);
#endif
                cyl.pose = m_Screen->cylinderPose();
                cyl.radius = m_Screen->cylinderRadiusM();
                cyl.centralAngle = m_Screen->cylinderAngleRad();
                cyl.aspectRatio = vcur.aspect;
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cyl);
            }
            else if (m_Options.player) {
                // §VR-PLAYER：單眼一個 quad；左右／上下並排時左右眼各一個 quad，各取影像的一半（eyeVisibility）。
                // 每眼比例的規則同 playerfmt::eyeAspect（全寬／全高並排每一眼是半張，半寬／半高還原成整張的比例）
                const int st = m_PlayerStereo.load(std::memory_order_relaxed);
                const float fa = m_PlayerAspect.load(std::memory_order_relaxed);
                const float frameAspect = fa > 0.0f ? fa : vcur.aspect;
                playerEyeAspect = frameAspect;
                if (st == 1) {
                    playerEyeAspect = frameAspect > 2.5f ? frameAspect * 0.5f : frameAspect;
                }
                else if (st == 2) {
                    playerEyeAspect = frameAspect < 1.2f ? frameAspect * 2.0f : frameAspect;
                }
                const XrRect2Di full = vcur.subImage.imageRect;
                for (int e = 0; e < (st == 0 ? 1 : 2); e++) {
                    XrCompositionLayerQuad& q = e == 0 ? quad : quadEye2;
                    q.layerFlags = 0;
                    q.space = m_LocalSpace;
                    q.eyeVisibility = st == 0 ? XR_EYE_VISIBILITY_BOTH : (e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT);
                    q.subImage = vcur.subImage;
                    if (st == 1) {
                        q.subImage.imageRect.extent.width = full.extent.width / 2;
                        q.subImage.imageRect.offset.x = full.offset.x + (e == 0 ? 0 : full.extent.width / 2);
                    }
                    else if (st == 2) {
                        q.subImage.imageRect.extent.height = full.extent.height / 2;
                        q.subImage.imageRect.offset.y = full.offset.y + (e == 0 ? 0 : full.extent.height / 2);
                    }
#ifdef Q_OS_ANDROID
                    q.subImage.imageRect = questInsetSubRect(q.subImage.imageRect);
#endif
                    q.pose = m_Screen->quadPose();
                    q.size = {screenW, screenW / playerEyeAspect};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
                }
            }
            else {
                quad.layerFlags = 0;
                quad.space = m_LocalSpace;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage = vcur.subImage;
#ifdef Q_OS_ANDROID
                quad.subImage.imageRect = questInsetSubRect(quad.subImage.imageRect);
#endif
                quad.pose = m_Screen->quadPose();
                quad.size = {screenW, screenW / vcur.aspect};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
            }
            if (!m_LoggedLayerKind) {
                m_LoggedLayerKind = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] video layer: %s %.2f x %.2f m at %.2f m",
                            useCylinder ? "cylinder" : "quad",
                            static_cast<double>(useCylinder ? m_Screen->cylinderRadiusM() * m_Screen->cylinderAngleRad() : screenW),
                            static_cast<double>(screenH), static_cast<double>(m_Options.quadDistanceM));
            }
            videoLayer = true;
            videoGen = vcur.generation;
            screenAspect = playerEyeAspect > 0.0f ? playerEyeAspect : vcur.aspect;
            if (stale == 2 && ensureStatusLabel()) {
                const float statusW = screenW * 0.36f;
                const float statusH = statusW * static_cast<float>(kStatusH) / static_cast<float>(kStatusW);
                status.layerFlags = 0;
                status.space = m_LocalSpace;
                status.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                status.subImage.swapchain = m_StatusSwapchain;
                status.subImage.imageRect.offset = {0, 0};
                status.subImage.imageRect.extent = {static_cast<int32_t>(kStatusW), static_cast<int32_t>(kStatusH)};
                status.subImage.imageArrayIndex = 0;
                status.pose = m_Screen->statusPose(screenH, statusH);
                status.size = {statusW, statusH};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&status);
            }
        }
#endif
        if (shellOn && m_Options.onShellVisibility) {
            // §VR-SHELL-VIS（2026-12-18）：介面現在有沒有人看得到（規則與遲滯在 xrshellvis.h）。變了才通知 XrShell，
            // 看不到時它停止重畫、看得到時立刻補畫一張最新的。影片蓋著介面（shellOn＝false）時不判斷：那段由 XrShell
            // 自己放慢（§PERF-1113 的 kCoveredFrameNs），狀態維持進影片前的樣子
            const int st = m_State.load();
            xrshellvis::Gate::In vin;
            vin.shouldRender = fs.shouldRender;
            vin.sessionVisible = st == XR_SESSION_STATE_VISIBLE || st == XR_SESSION_STATE_FOCUSED;
            vin.focused = st == XR_SESSION_STATE_FOCUSED;
            if (fs.shouldRender && m_ViewSpace != XR_NULL_HANDLE && m_Screen->placed()) {
                // 面板整個在視野外：頭的姿態每格查一次（一次 xrLocateSpace，只有介面的 session 才做）
                XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
                const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                if (XR_SUCCEEDED(xrLocateSpace(m_ViewSpace, m_LocalSpace, fs.predictedDisplayTime, &loc)) &&
                    (loc.locationFlags & need) == need) {
                    float fx = 0.0f, fy = 0.0f, fz = -1.0f;
                    xrshellvis::forwardOf(loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z,
                                          loc.pose.orientation.w, &fx, &fy, &fz);
                    const XrPosef qp = m_Screen->quadPose();
                    const float dx = qp.position.x - loc.pose.position.x;
                    const float dy = qp.position.y - loc.pose.position.y;
                    const float dz = qp.position.z - loc.pose.position.z;
                    const float off = xrshellvis::angleDeg(fx, fy, fz, dx, dy, dz);
                    if (off >= 0.0f) {
                        const float aspect = static_cast<float>(m_Options.shellWidth) / static_cast<float>((std::max)(1u, m_Options.shellHeight));
                        vin.haveAngle = true;
                        vin.offAxisDeg = off;
                        vin.panelHalfDeg = xrshellvis::panelHalfDeg(screenW, screenW / aspect, std::sqrt(dx * dx + dy * dy + dz * dz));
                        vin.viewHalfDeg = (std::max)(xrshellvis::viewHalfDeg(m_Fov[0].angleLeft, m_Fov[0].angleRight, m_Fov[0].angleUp, m_Fov[0].angleDown),
                                                     xrshellvis::viewHalfDeg(m_Fov[1].angleLeft, m_Fov[1].angleRight, m_Fov[1].angleUp, m_Fov[1].angleDown));
                    }
                }
            }
            shellVisUpdate(vin, st);
        }
        if (shellOn && fs.shouldRender) {
            // §VR-SHELL：介面畫面（不透明 quad，位置與寬同影像螢幕；高＝寬÷面板比例）
            ShellPic pic;
            {
                std::lock_guard<std::mutex> lk(m_ShellMutex);
                if (!m_ShellQueue.empty()) {
                    pic = std::move(m_ShellQueue.front());
                    m_ShellQueue.pop_front();
                }
            }
            if (!pic.img.isNull() && static_cast<uint32_t>(pic.img.width()) == m_Options.shellWidth &&
                static_cast<uint32_t>(pic.img.height()) == m_Options.shellHeight) {
                // §REVIEW-1111（第二輪）：介面的最後一次重畫上傳失敗時，畫面會停在舊的那一張直到下一次重畫；下一格再試
                // §VRDUAL-5A：依這一張 swapchain image 的快照，只上傳有變的列
                if (uploadImage(m_ShellSwapchain, m_ShellImages, m_ShellImageCount, pic.img, pic.bottomUp, true)) {
                    m_ShellUploaded = true;
                    m_ShellShownScroll = pic.scroll;
                    m_ShellUploadRetries = 0;
                }
                else if (++m_ShellUploadRetries <= 30) {
                    std::lock_guard<std::mutex> lk(m_ShellMutex);
                    if (m_ShellQueue.empty()) {
                        m_ShellQueue.push_back(std::move(pic));  // 已經有更新的就直接用新的
                    }
                }
                else {
                    m_ShellUploadRetries = 0;
                }
            }
            if (m_ShellUploaded && m_Screen->placed()) {
                screenAspect = static_cast<float>(m_Options.shellWidth) / static_cast<float>(m_Options.shellHeight);
                quad.layerFlags = 0;
                quad.space = m_LocalSpace;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage.swapchain = m_ShellSwapchain;
                quad.subImage.imageRect.offset = {0, 0};
                quad.subImage.imageRect.extent = {static_cast<int32_t>(m_Options.shellWidth),
                                                  static_cast<int32_t>(m_Options.shellHeight)};
                quad.subImage.imageArrayIndex = 0;
                quad.pose = m_Screen->quadPose();
                quad.size = {screenW, screenW / screenAspect};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
                shellLayer = true;
                if (!m_ShellLogged) {
                    m_ShellLogged = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] shell layer: quad %ux%u, %.2f x %.2f m",
                                m_Options.shellWidth, m_Options.shellHeight, static_cast<double>(screenW),
                                static_cast<double>(screenW / screenAspect));
#ifdef Q_OS_ANDROID
                    // §VIPLE-QUEST-SHELL：面板第一次真的送進 compositor（log 驗收要看這一行）
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-QUEST-SHELL] panel layer submitted to the runtime (%ux%u)", m_Options.shellWidth,
                                m_Options.shellHeight);
#endif
                }
            }
        }
        if (fs.shouldRender && !videoLayer && !shellLayer) {
#ifdef Q_OS_ANDROID
            // §VIPLE-QUEST-P3：沒有影像可顯示的空檔（開場第一張之前、斷線、解碼器重建、收尾）一律送一個
            // 頭部鎖定的全視野黑 quad（眼前 0.3 m、3 m × 3 m）。Quest 收到 0 個 layer 會退回系統載入畫面／殘影。
            if (m_ViewSpace != XR_NULL_HANDLE &&
                ensureSolidQuad(m_QuestBlackSwapchain, m_QuestBlackImages, m_QuestBlackImageCount, &m_QuestBlackReady,
                                0.0f, 0.0f, 0.0f, 1.0f)) {
                questBlack.layerFlags = 0;
                questBlack.space = m_ViewSpace;
                questBlack.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                questBlack.subImage.swapchain = m_QuestBlackSwapchain;
                questBlack.subImage.imageRect.offset = {0, 0};
                questBlack.subImage.imageRect.extent = {8, 8};
                questBlack.subImage.imageArrayIndex = 0;
                questBlack.pose.orientation.w = 1.0f;
                questBlack.pose.position = {0.0f, 0.0f, -0.3f};
                questBlack.size = {3.0f, 3.0f};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&questBlack);
                questBlackLayer = true;
            }
#endif
            if (!questBlackLayer &&
                ensureSolidQuad(m_QuadSwapchain, m_QuadImages, m_QuadImageCount, &m_QuadReady, 0.08f, 0.08f, 0.08f)) {
                // loading 環境：深灰 quad（只清一次色）
                quad.layerFlags = 0;
                quad.space = m_LocalSpace;
                quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quad.subImage.swapchain = m_QuadSwapchain;
                quad.subImage.imageRect.offset = {0, 0};
                quad.subImage.imageRect.extent = {static_cast<int32_t>(m_Options.quadWidth),
                                                  static_cast<int32_t>(m_Options.quadHeight)};
                quad.subImage.imageArrayIndex = 0;
                quad.pose = m_Screen->quadPose();
                quad.size = {screenW, screenW * static_cast<float>(m_Options.quadHeight) / static_cast<float>(m_Options.quadWidth)};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
                loadingLayer = true;
            }
        }

        // 虛擬鍵盤：影像螢幕下方 6 cm、往使用者拉近 30 cm、後仰 30°（像筆電鍵盤），寬為螢幕 62%。
        // §XR-KBD-DRAG：用白條拖過就改擺在記住的位置（xrkbdrag.h）
        XrCompositionLayerQuad kbLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad kbHi = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        XrCompositionLayerQuad kbBarLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);  // §XR-KBD-DRAG
        bool kbShown = false;
        XrPosef kbPose = {};
        float kbW = 0.0f, kbH = 0.0f;
        // 鍵盤貼圖：要的那一種修飾鍵組合還沒畫好就請背景執行緒畫，畫好了而 swapchain 裡不是它就上傳。回傳 swapchain 裡
        // 有沒有可以顯示的貼圖（XR 桌面與 §VR-KBD 共用）
        auto kbTexture = [&](int wantMods) -> bool {
            const bool ready = (m_KbReadyMask.load(std::memory_order_acquire) & (1ull << wantMods)) != 0;
            if (!ready) {
                std::lock_guard<std::mutex> lk(m_KbRenderMutex);
                if (m_KbRenderRequest != wantMods) {
                    m_KbRenderRequest = wantMods;
                    m_KbRenderCv.notify_one();
                }
            }
            if (ready && (wantMods != m_KbUploadedMods || !m_KbUploaded)) {
                const QImage& img = m_KbCache[wantMods];
                // §REVIEW-1119：換修飾鍵版面時上傳失敗，swapchain 裡原本那一張還在、可以繼續顯示；不要把整塊鍵盤收掉。
                // m_KbUploadedMods 留著舊值，下一格條件仍成立會再試。第一次（還沒有任何一張）失敗才算沒有。
                const bool kbHadImage = m_KbUploaded;
                if (uploadImage(m_KbSwapchain, m_KbImages, m_KbImageCount, img)) {
                    m_KbUploaded = true;
                    m_KbUploadedMods = wantMods;
                }
                else if (!kbHadImage) {
                    m_KbUploaded = false;
                    m_KbUploadedMods = -1;
                }
                if (!m_KbUploaded && !m_KbUnsupportedLogged) {
                    m_KbUnsupportedLogged = true;
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] keyboard texture upload failed (format %lld)",
                                static_cast<long long>(m_QuadFormat));
                }
                if (m_KbUploaded && m_KbUploadedMods == wantMods && !(m_KbDumpedMask & (1ull << wantMods)) &&
                    !m_Options.dumpKeyboardPath.isEmpty()) {
                    // 每一種狀態第一次上傳時各存一張：基本版面存到指定的檔名，其餘（黏滯修飾鍵、Caps、數字鍵盤頁）
                    // 在檔名後面加 ".sXX.png"（XX＝狀態位元組，0x10 Caps、0x20 數字鍵盤頁）
                    m_KbDumpedMask |= 1ull << wantMods;
                    const QString dumpPath = wantMods == 0 ? m_Options.dumpKeyboardPath
                                                           : m_Options.dumpKeyboardPath +
                                                                 QStringLiteral(".s%1.png").arg(wantMods, 2, 16, QLatin1Char('0'));
                    const QImage out = img.width() > 1280 || img.height() > 1280
                                           ? img.scaled(QSize(1280, 1280), Qt::KeepAspectRatio, Qt::SmoothTransformation)
                                           : img;
                    const bool saved = out.save(dumpPath, "PNG");
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] dev keyboard dump state=0x%02x %dx%d -> %s (%s)",
                                static_cast<unsigned>(wantMods), out.width(), out.height(), qUtf8Printable(dumpPath),
                                saved ? "ok" : "FAILED");
                }
            }
            return m_KbUploaded;
        };
        if (!m_Options.pcvr && m_Input != nullptr && fs.shouldRender && m_Input->keyboardOpen() && m_Screen->placed() &&
            (videoLayer || loadingLayer || shellLayer) && m_KbSwapchain != XR_NULL_HANDLE) {
            const XrKeyboard& kb = m_Input->keyboard();
            m_Input->takeKeyboardDirty();
            if (kbTexture(m_Input->keyboardRenderState())) {
                const XrPosef sp = m_Screen->quadPose();
                const float scrH = (useCylinder && videoLayer ? m_Screen->cylinderRadiusM() * m_Screen->cylinderAngleRad() : screenW) /
                                   screenAspect;
                // §XR-SCREEN-SIZE：螢幕放大時鍵盤不跟著放大（300% 時會變成 3 m 寬）
                kbW = (m_Options.player || m_BaseScreenW <= 0.0f ? screenW : std::min(screenW, m_BaseScreenW)) * 0.62f;
                kbH = kbW / kb.aspect();
                const float tilt = -30.0f * 3.14159265f / 180.0f;
                const XrQuaternionf qx = {std::sin(tilt * 0.5f), 0.0f, 0.0f, std::cos(tilt * 0.5f)};
                const XrQuaternionf& q = sp.orientation;
                const XrQuaternionf qt = {q.w * qx.x + q.x * qx.w + q.y * qx.z - q.z * qx.y,
                                          q.w * qx.y - q.x * qx.z + q.y * qx.w + q.z * qx.x,
                                          q.w * qx.z + q.x * qx.y - q.y * qx.x + q.z * qx.w,
                                          q.w * qx.w - q.x * qx.x - q.y * qx.y - q.z * qx.z};
                const XrRay::Vec3 top = XrRay::rotate(q, {0.0f, -scrH * 0.5f - 0.06f, 0.30f});
                const XrRay::Vec3 down = XrRay::rotate(qt, {0.0f, -kbH * 0.5f, 0.0f});
                kbPose.orientation = qt;
                kbPose.position = {sp.position.x + top.x + down.x, sp.position.y + top.y + down.y, sp.position.z + top.z + down.z};
                const XrVector3f hp = m_Screen->headPosition();
                xrkbdrag::Pose placed;
                if (s_FlatKbPlace.pose({hp.x, hp.y, hp.z}, m_Screen->yawRad(), &placed)) {
                    kbPose.orientation = {placed.q.x, placed.q.y, placed.q.z, placed.q.w};
                    kbPose.position = {placed.p.x, placed.p.y, placed.p.z};
                }
                kbLayer.layerFlags = 0;
                kbLayer.space = m_LocalSpace;
                kbLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                kbLayer.subImage.swapchain = m_KbSwapchain;
                kbLayer.subImage.imageRect.offset = {0, 0};
                kbLayer.subImage.imageRect.extent = {kb.width(), kb.height()};
                kbLayer.subImage.imageArrayIndex = 0;
                kbLayer.pose = kbPose;
                kbLayer.size = {kbW, kbH};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&kbLayer);
                kbShown = true;
            }
        }

        // §VR-KBD（2026-11-13）：VR 串流的虛擬鍵盤。打開的那一刻擺在頭部前方 0.55 m、比眼睛低 0.32 m、後仰 30°、寬 0.56 m，
        // 之後固定在追蹤空間裡（不跟著頭動），蓋在遊戲畫面上。開關、射線與按鍵在 XrVrControllers。
        // §VR-KBD-REMEMBER（2026-12-19）：使用者拖過（這一場或之前的場次存的）就改擺在記住的位置——相對打開那一刻頭部
        // 水平朝向的右／上／前偏移（xrkbplace.h），朝向轉成正對頭部；不合理的值回上面的預設擺法。
        XrCompositionLayerQuad vrKbPointer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        // §VR-KBD-DRAG（2026-11-13 使用者要求，仿系統介面視窗下方的白條）：鍵盤下緣外 2.8 cm 一條白條，指著它按住扳機就拖著鍵盤走，
        // 放開停住；拖到哪裡鍵盤都轉成正對頭部（開啟時的後仰 30° 也是這個角度）。
        XrCompositionLayerQuad vrKbBar = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        if (m_Options.pcvr && m_VrCtl != nullptr) {
            if (!m_VrCtl->keyboardOpen()) {
                m_VrKbPlaced = false;
            }
            else if (fs.shouldRender && m_KbSwapchain != XR_NULL_HANDLE && m_ViewSpace != XR_NULL_HANDLE && layerCount < 10) {
                const XrKeyboard& kb = m_VrCtl->keyboard();
                if (!m_VrKbPlaced) {
                    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
                    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
                    if (XR_SUCCEEDED(xrLocateSpace(m_ViewSpace, m_TrackSpace, fs.predictedDisplayTime, &loc)) &&
                        (loc.locationFlags & need) == need) {
                        const XrRay::Vec3 f = XrRay::rotate(loc.pose.orientation, {0.0f, 0.0f, -1.0f});
                        const float yaw = xrkbplace::yawFromForward(f.x, f.z);
                        const xrkbplace::Vec3 head = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
                        // §VR-KBD-REMEMBER：這一場拖過的優先，其次是之前場次存的
                        // （這一場拖到不合理的地方＝使用者要回預設，之前存的也不用）
                        const bool haveSaved = m_VrKbLearned ? !m_VrKbLearnedReset : m_Options.vrKbPlaceSaved;
                        const xrkbplace::Result want =
                            xrkbplace::sanitize(m_VrKbLearned ? m_VrKbLearnedOff : m_Options.vrKbPlace);
                        float faceYaw = 0.0f, faceTilt = 0.0f;
                        const xrkbplace::Vec3 c = xrkbplace::toWorld(head, yaw, want.off);
                        if (haveSaved && want.verdict != xrkbplace::Verdict::Reset && xrkbplace::faceHead(head, c, &faceYaw, &faceTilt)) {
                            const XrQuaternionf qy = {0.0f, std::sin(faceYaw * 0.5f), 0.0f, std::cos(faceYaw * 0.5f)};
                            const XrQuaternionf qx = {std::sin(faceTilt * 0.5f), 0.0f, 0.0f, std::cos(faceTilt * 0.5f)};
                            m_VrKbPose.orientation = {qy.w * qx.x, qy.y * qx.w, -qy.y * qx.x, qy.w * qx.w};
                            m_VrKbPose.position = {c.x, c.y, c.z};
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-VR-KBD] keyboard placed at the remembered spot (%s: right %.2f, up %.2f, forward %.2f m; yaw %.0f deg)%s",
                                        m_VrKbLearned ? "this session" : "saved", static_cast<double>(want.off.right),
                                        static_cast<double>(want.off.up), static_cast<double>(want.off.fwd),
                                        static_cast<double>(yaw) * 57.29578,
                                        want.verdict == xrkbplace::Verdict::Clamped ? " (clamped into range)" : "");
                        }
                        else {
                            const float tilt = -30.0f * 3.14159265f / 180.0f;
                            const XrQuaternionf qy = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
                            const XrQuaternionf qx = {std::sin(tilt * 0.5f), 0.0f, 0.0f, std::cos(tilt * 0.5f)};
                            // qy∘qx（qy 只有 y、w；qx 只有 x、w）
                            m_VrKbPose.orientation = {qy.w * qx.x, qy.y * qx.w, -qy.y * qx.x, qy.w * qx.w};
                            const xrkbplace::Vec3 d = xrkbplace::toWorld(head, yaw, xrkbplace::defaultOffset());
                            m_VrKbPose.position = {d.x, d.y, d.z};
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-KBD] keyboard placed (yaw %.0f deg, %.2f m below the eyes)%s%s",
                                        static_cast<double>(yaw) * 57.29578, 0.32,
                                        haveSaved ? " - remembered spot ignored: " : "", haveSaved ? want.reason : "");
                        }
                        m_VrKbOpenYaw = yaw;
                        m_VrKbPlaced = true;
                    }
                }
                if (m_VrKbPlaced && kbTexture(m_VrCtl->keyboardRenderState())) {
                    kbW = 0.56f;
                    kbH = kbW / kb.aspect();
                    kbPose = m_VrKbPose;
                    kbLayer.layerFlags = 0;
                    kbLayer.space = m_TrackSpace;
                    kbLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    kbLayer.subImage.swapchain = m_KbSwapchain;
                    kbLayer.subImage.imageRect.offset = {0, 0};
                    kbLayer.subImage.imageRect.extent = {kb.width(), kb.height()};
                    kbLayer.subImage.imageArrayIndex = 0;
                    kbLayer.pose = kbPose;
                    kbLayer.size = {kbW, kbH};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&kbLayer);
                    kbShown = true;
                }
            }
            XrPosef barPose = kbPose;
            if (kbShown) {
                const XrRay::Vec3 down = XrRay::rotate(kbPose.orientation, {0.0f, -(kbH * 0.5f + 0.028f), 0.0f});
                barPose.position = {kbPose.position.x + down.x, kbPose.position.y + down.y, kbPose.position.z + down.z};
            }
            m_VrCtl->updateKeyboard(fs.predictedDisplayTime, m_TrackSpace, kbShown, kbPose, kbW, kbH, barPose, kbShown ? 0.30f : 0.0f,
                                    0.06f);
            XrVector3f moved;
            if (kbShown && m_VrKbPlaced && m_VrCtl->takeKeyboardMove(&moved) && std::isfinite(moved.x) && std::isfinite(moved.y) &&
                std::isfinite(moved.z)) {
                m_VrKbPose.position = moved;
                XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
                if (XR_SUCCEEDED(xrLocateSpace(m_ViewSpace, m_TrackSpace, fs.predictedDisplayTime, &loc)) &&
                    (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                    // 鍵盤的正面（+Z）朝向頭部：水平方向決定 yaw，高低差決定後仰（頭在上方＝往後仰），限制在 -80°～+30°
                    const xrkbplace::Vec3 head = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
                    const xrkbplace::Vec3 c = {moved.x, moved.y, moved.z};
                    float yaw = 0.0f, tilt = 0.0f;
                    if (xrkbplace::faceHead(head, c, &yaw, &tilt)) {
                        const XrQuaternionf qy = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
                        const XrQuaternionf qx = {std::sin(tilt * 0.5f), 0.0f, 0.0f, std::cos(tilt * 0.5f)};
                        m_VrKbPose.orientation = {qy.w * qx.x, qy.y * qx.w, -qy.y * qx.x, qy.w * qx.w};
                    }
                    // §VR-KBD-REMEMBER：記下相對頭部水平朝向的位置（拖動中每格都更新，放開那一格就是最後的值）。
                    // 不合理的位置（背後、丟到遠處……）＝不要記，下次回預設
                    // 偏移相對打開那一刻的頭部 yaw（和擺放同一個座標系，xrkbplace::learn）；打開後轉了身才拖時退回當下的 yaw
                    {
                        const bool nowYawValid = (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
                        float headYaw = 0.0f;
                        if (nowYawValid) {
                            const XrRay::Vec3 hf = XrRay::rotate(loc.pose.orientation, {0.0f, 0.0f, -1.0f});
                            headYaw = xrkbplace::yawFromForward(hf.x, hf.z);
                        }
                        const xrkbplace::Result r = xrkbplace::learn(head, m_VrKbOpenYaw, headYaw, nowYawValid, c);
                        m_VrKbLearned = true;
                        m_VrKbLearnedReset = r.verdict == xrkbplace::Verdict::Reset;
                        m_VrKbLearnedOff = r.off;
                        std::lock_guard<std::mutex> lk(m_VrKbSaveMutex);
                        m_VrKbSaveChange = m_VrKbLearnedReset ? KbPlaceChange::Reset : KbPlaceChange::Save;
                        m_VrKbSaveOff = r.off;
                    }
                }
            }
            if (kbShown && m_VrCtl->keyboardOpen() && layerCount < 11) {
                // 白條：平常白色，指著或拖動中換成按鍵按下的顏色
                const int barState = m_VrCtl->keyboardBarState();
                if (!m_PointerReady && m_PointerSwapchain != XR_NULL_HANDLE && m_PointerImages != nullptr) {
                    ensureSolidQuad(m_PointerSwapchain, m_PointerImages, m_PointerImageCount, &m_PointerReady, 1.0f, 1.0f, 1.0f);
                }
                const bool hiReady = barState != 0 &&
                                     ensureSolidQuad(m_KbPressSwapchain, m_KbPressImages, m_KbPressImageCount, &m_KbPressReady,
                                                     0.10f * 0.55f, 0.45f * 0.55f, 1.0f * 0.55f, 0.55f) &&
                                     m_KbPressSwapchain != XR_NULL_HANDLE;
                if (hiReady || m_PointerReady) {
                    vrKbBar.layerFlags = hiReady ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
                    vrKbBar.space = m_TrackSpace;
                    vrKbBar.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    vrKbBar.subImage.swapchain = hiReady ? m_KbPressSwapchain : m_PointerSwapchain;
                    vrKbBar.subImage.imageRect.offset = {0, 0};
                    const int32_t px = hiReady ? 8 : static_cast<int32_t>(kPointerPx);
                    vrKbBar.subImage.imageRect.extent = {px, px};
                    vrKbBar.subImage.imageArrayIndex = 0;
                    vrKbBar.pose = barPose;
                    vrKbBar.size = {barState == 2 ? 0.24f : 0.20f, 0.012f};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&vrKbBar);
                }
            }
            if (kbShown && m_VrCtl->keyboardOpen()) {
                // 高亮：射線指著的鍵（按住時換色），貼在鍵盤面前 2 mm；指標：命中點上的小方塊
                bool hiPressed = false;
                const int hover = m_VrCtl->keyboardHover(&hiPressed);
                if (hover >= 0 && layerCount < 12) {
                    XrSwapchain hsc = hiPressed ? m_KbPressSwapchain : m_KbHoverSwapchain;
                    const bool ready = hiPressed
                                           ? ensureSolidQuad(m_KbPressSwapchain, m_KbPressImages, m_KbPressImageCount, &m_KbPressReady,
                                                             0.10f * 0.55f, 0.45f * 0.55f, 1.0f * 0.55f, 0.55f)
                                           : ensureSolidQuad(m_KbHoverSwapchain, m_KbHoverImages, m_KbHoverImageCount, &m_KbHoverReady,
                                                             0.30f, 0.30f, 0.30f, 0.30f);
                    if (ready && hsc != XR_NULL_HANDLE) {
                        float cu = 0.0f, cv = 0.0f, du = 0.0f, dv = 0.0f;
                        m_VrCtl->keyboard().keyUv(hover, &cu, &cv, &du, &dv);
                        const XrRay::Vec3 c = XrRay::quadPoint(kbPose, kbW, kbH, cu, cv);
                        const XrRay::Vec3 nrm = XrRay::rotate(kbPose.orientation, {0.0f, 0.0f, 0.002f});
                        kbHi.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        kbHi.space = m_TrackSpace;
                        kbHi.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        kbHi.subImage.swapchain = hsc;
                        kbHi.subImage.imageRect.offset = {0, 0};
                        kbHi.subImage.imageRect.extent = {8, 8};
                        kbHi.subImage.imageArrayIndex = 0;
                        kbHi.pose.orientation = kbPose.orientation;
                        kbHi.pose.position = {c.x + nrm.x, c.y + nrm.y, c.z + nrm.z};
                        kbHi.size = {du * kbW, dv * kbH};
                        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&kbHi);
                    }
                }
                XrPosef pp;
                if (!m_PointerReady && m_PointerSwapchain != XR_NULL_HANDLE && m_PointerImages != nullptr) {
                    ensureSolidQuad(m_PointerSwapchain, m_PointerImages, m_PointerImageCount, &m_PointerReady, 1.0f, 1.0f, 1.0f);
                }
                if (m_PointerReady && m_VrCtl->keyboardPointer(&pp) && layerCount < 13) {
                    vrKbPointer.layerFlags = 0;
                    vrKbPointer.space = m_TrackSpace;
                    vrKbPointer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    vrKbPointer.subImage.swapchain = m_PointerSwapchain;
                    vrKbPointer.subImage.imageRect.offset = {0, 0};
                    vrKbPointer.subImage.imageRect.extent = {static_cast<int32_t>(kPointerPx), static_cast<int32_t>(kPointerPx)};
                    vrKbPointer.subImage.imageArrayIndex = 0;
                    vrKbPointer.pose = pp;
                    vrKbPointer.size = {0.006f, 0.006f};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&vrKbPointer);
                }
            }
        }

        // §VR-PLAYER：字幕（2026-11-02 使用者要求 YouTube 的字幕）。平面螢幕：寬為螢幕的 80%、貼在螢幕下緣內側、往使用者拉近 2 cm；
        // 180°／360°：置中時的頭部前方 1.5 m、比眼睛低 0.28 m、寬 1.1 m、後仰 10 度。畫在控制列與指標底下
        if (m_Options.player && !shellOn && fs.shouldRender && m_SubSwapchain != XR_NULL_HANDLE && m_Screen->placed() &&
            m_SubVisible.load(std::memory_order_acquire)) {
            QImage img;
            {
                std::lock_guard<std::mutex> lk(m_SubMutex);
                if (m_SubDirty) {
                    img = m_SubImg;
                    m_SubDirty = false;
                }
            }
            if (!img.isNull() && img.width() == kSubW && img.height() == kSubH) {
                // §REVIEW-1119：上傳失敗（指令緩衝區還在忙、swapchain 等不到）時原本就把這次更新丟了，畫面停在上一句字幕。
                // 把 dirty 設回去下一格再試；期間有更新的內容進來也沒關係，下一格拿到的就是最新的。
                if (uploadImage(m_SubSwapchain, m_SubImages, m_SubImageCount, img)) {
                    m_SubUploaded = true;
                    m_SubUploadRetries = 0;
                }
                else if (++m_SubUploadRetries <= 30) {
                    std::lock_guard<std::mutex> lk(m_SubMutex);
                    m_SubDirty = true;
                }
                else {
                    m_SubUploadRetries = 0;
                }
            }
            if (m_SubUploaded && layerCount < 6) {
                XrPosef sp = m_Screen->quadPose();
                float subW = screenW * 0.8f;
                float lift = 0.0f;     // 字幕中心相對螢幕下緣往上
                float tiltDeg = 0.0f;
                float towardUser = 0.02f;
                float scrH = screenW / screenAspect;
                if (immersiveShown || playerProj != 0) {
                    const XrVector3f head = m_Screen->headPosition();
                    const float yaw = m_Screen->yawRad();
                    sp.position = {head.x - std::sin(yaw) * 1.5f, head.y - 0.28f, head.z - std::cos(yaw) * 1.5f};
                    scrH = 0.0f;
                    subW = 1.1f;
                    tiltDeg = -10.0f;
                    towardUser = 0.0f;
                }
                const float subH = subW * static_cast<float>(kSubH) / static_cast<float>(kSubW);
                if (scrH > 0.0f) {
                    lift = subH * 0.5f + scrH * 0.03f;
                }
                const float tilt = tiltDeg * 3.14159265f / 180.0f;
                const XrQuaternionf qx = {std::sin(tilt * 0.5f), 0.0f, 0.0f, std::cos(tilt * 0.5f)};
                const XrQuaternionf& q = sp.orientation;
                const XrQuaternionf qt = {q.w * qx.x + q.x * qx.w + q.y * qx.z - q.z * qx.y,
                                          q.w * qx.y - q.x * qx.z + q.y * qx.w + q.z * qx.x,
                                          q.w * qx.z + q.x * qx.y - q.y * qx.x + q.z * qx.w,
                                          q.w * qx.w - q.x * qx.x - q.y * qx.y - q.z * qx.z};
                const XrRay::Vec3 off = XrRay::rotate(q, {0.0f, -scrH * 0.5f + lift, towardUser});
                subLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                subLayer.space = m_LocalSpace;
                subLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                subLayer.subImage.swapchain = m_SubSwapchain;
                subLayer.subImage.imageRect.offset = {0, 0};
                subLayer.subImage.imageRect.extent = {kSubW, kSubH};
                subLayer.subImage.imageArrayIndex = 0;
                subLayer.pose.orientation = qt;
                subLayer.pose.position = {sp.position.x + off.x, sp.position.y + off.y, sp.position.z + off.z};
                subLayer.size = {subW, subH};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&subLayer);
            }
        }

        // §VR-PLAYER：控制列——螢幕下緣再往下 4 cm、往使用者拉近 15 cm、後仰 20 度；寬為螢幕的 55%（最寬 1.1 m）
        bool panelShown = false;
        XrPosef panelPose = {};
        float panelW = 0.0f, panelH = 0.0f;
        if (m_Options.player && !shellOn && fs.shouldRender && m_PanelSwapchain != XR_NULL_HANDLE && m_Screen->placed() &&
            m_PanelVisible.load(std::memory_order_acquire)) {
            QImage img;
            {
                std::lock_guard<std::mutex> lk(m_PanelMutex);
                if (m_PanelDirty) {
                    img = m_PanelImg;
                    m_PanelDirty = false;
                }
            }
            if (!img.isNull() && img.width() == kPanelW && img.height() == kPanelH) {
                // §REVIEW-1119：同字幕，失敗時下一格再試
                if (uploadImage(m_PanelSwapchain, m_PanelImages, m_PanelImageCount, img)) {
                    m_PanelUploaded = true;
                    m_PanelUploadRetries = 0;
                }
                else if (++m_PanelUploadRetries <= 30) {
                    std::lock_guard<std::mutex> lk(m_PanelMutex);
                    m_PanelDirty = true;
                }
                else {
                    m_PanelUploadRetries = 0;
                }
            }
            if (m_PanelUploaded && layerCount < 7) {
                XrPosef sp = m_Screen->quadPose();
                float scrH = screenW / screenAspect;
                panelW = std::min(screenW * 0.55f, 1.1f);
                if (immersiveShown || playerProj != 0) {
                    // 180°／360°：沒有螢幕。控制列擺在置中時的頭部前方 1.2 m、往下 0.35 m（當成一面高 0 的「螢幕」的下緣）
                    const XrVector3f head = m_Screen->headPosition();
                    const float yaw = m_Screen->yawRad();
                    sp.position = {head.x - std::sin(yaw) * 1.2f, head.y - 0.31f, head.z - std::cos(yaw) * 1.2f};
                    scrH = 0.0f;
                    panelW = 0.9f;
                }
                panelH = panelW * static_cast<float>(kPanelH) / static_cast<float>(kPanelW);
                const float tilt = -20.0f * 3.14159265f / 180.0f;
                const XrQuaternionf qx = {std::sin(tilt * 0.5f), 0.0f, 0.0f, std::cos(tilt * 0.5f)};
                const XrQuaternionf& q = sp.orientation;
                const XrQuaternionf qt = {q.w * qx.x + q.x * qx.w + q.y * qx.z - q.z * qx.y,
                                          q.w * qx.y - q.x * qx.z + q.y * qx.w + q.z * qx.x,
                                          q.w * qx.z + q.x * qx.y - q.y * qx.x + q.z * qx.w,
                                          q.w * qx.w - q.x * qx.x - q.y * qx.y - q.z * qx.z};
                const XrRay::Vec3 top = XrRay::rotate(q, {0.0f, -scrH * 0.5f - 0.04f, 0.15f});
                const XrRay::Vec3 down = XrRay::rotate(qt, {0.0f, -panelH * 0.5f, 0.0f});
                panelPose.orientation = qt;
                panelPose.position = {sp.position.x + top.x + down.x, sp.position.y + top.y + down.y, sp.position.z + top.z + down.z};
                panelLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                panelLayer.space = m_LocalSpace;
                panelLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                panelLayer.subImage.swapchain = m_PanelSwapchain;
                panelLayer.subImage.imageRect.offset = {0, 0};
                panelLayer.subImage.imageRect.extent = {kPanelW, kPanelH};
                panelLayer.subImage.imageArrayIndex = 0;
                panelLayer.pose = panelPose;
                panelLayer.size = {panelW, panelH};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&panelLayer);
                panelShown = true;
            }
        }

        // §XR-HOTKEYS：快捷鍵說明——貼在螢幕下緣之下 3 cm、同一平面同一朝向（跟著螢幕固定在空間裡，不跟著頭）。
        // 寬＝螢幕的 80%（0.7～1.3 m）。虛擬鍵盤開著時不畫（同一個位置），介面／影片模式沒有這一層
        XrCompositionLayerQuad helpLayer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        if (!m_Options.pcvr && !m_Options.player && !shellOn && fs.shouldRender && m_HelpSwapchain != XR_NULL_HANDLE &&
            m_Screen->placed() && videoLayer && !kbShown && m_HelpVisible.load(std::memory_order_acquire) && layerCount < 11) {
            QImage img;
            {
                std::lock_guard<std::mutex> lk(m_HelpMutex);
                if (m_HelpDirty) {
                    img = m_HelpImg;
                    m_HelpDirty = false;
                }
            }
            if (!img.isNull() && img.width() == xrhotkeys::kPanelW && img.height() == xrhotkeys::kPanelH) {
                if (uploadImage(m_HelpSwapchain, m_HelpImages, m_HelpImageCount, img)) {
                    m_HelpUploaded = true;
                    m_HelpUploadRetries = 0;
                }
                else if (++m_HelpUploadRetries <= 30) {
                    std::lock_guard<std::mutex> lk(m_HelpMutex);
                    m_HelpDirty = true;
                }
                else {
                    m_HelpUploadRetries = 0;
                }
            }
            if (m_HelpUploaded) {
                const XrPosef sp = m_Screen->quadPose();
                const float scrH = (useCylinder ? m_Screen->cylinderRadiusM() * m_Screen->cylinderAngleRad() : screenW) / screenAspect;
                const float hw = std::clamp(screenW * 0.8f, 0.7f, 1.3f);
                const float hh = hw * static_cast<float>(xrhotkeys::kPanelH) / static_cast<float>(xrhotkeys::kPanelW);
                const XrRay::Vec3 off = XrRay::rotate(sp.orientation, {0.0f, -scrH * 0.5f - 0.03f - hh * 0.5f, 0.0f});
                helpLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                helpLayer.space = m_LocalSpace;
                helpLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                helpLayer.subImage.swapchain = m_HelpSwapchain;
                helpLayer.subImage.imageRect.offset = {0, 0};
                helpLayer.subImage.imageRect.extent = {xrhotkeys::kPanelW, xrhotkeys::kPanelH};
                helpLayer.subImage.imageArrayIndex = 0;
                helpLayer.pose.orientation = sp.orientation;
                helpLayer.pose.position = {sp.position.x + off.x, sp.position.y + off.y, sp.position.z + off.z};
                helpLayer.size = {hw, hh};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&helpLayer);
                if (!m_HelpLogged) {
                    m_HelpLogged = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-HOTKEYS] help panel shown: %.2f x %.2f m under the screen",
                                static_cast<double>(hw), static_cast<double>(hh));
                }
            }
        }

        // X4：射線滑鼠。螢幕（影像或 loading quad）在畫面上才求交；失去 FOCUSED 時 XrInput 送全部放開
        XrCompositionLayerQuad pointer = xrStruct<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        if (!m_Options.pcvr && m_Input != nullptr && fs.shouldRender) {
            XrInput::Screen scr;
            scr.kbValid = kbShown;
            scr.kbPose = kbPose;
            scr.kbWidthM = kbW;
            scr.kbHeightM = kbH;
            scr.panelValid = panelShown;
            scr.panelPose = panelPose;
            scr.panelWidthM = panelW;
            scr.panelHeightM = panelH;
            scr.valid = m_Screen->placed() && (videoLayer || loadingLayer || shellLayer) && !immersiveShown;
            scr.cylinder = videoLayer && useCylinder;
            scr.pose = scr.cylinder ? m_Screen->cylinderPose() : m_Screen->quadPose();
            scr.widthM = screenW;
            scr.heightM = screenW / screenAspect;
            scr.radiusM = m_Screen->cylinderRadiusM();
            scr.angleRad = m_Screen->cylinderAngleRad();
            scr.aspect = screenAspect;
            m_Input->update(fs.predictedDisplayTime, m_LocalSpace, m_ViewSpace, scr,
                            m_State.load() == XR_SESSION_STATE_FOCUSED, steadyNowNs());
            // §XR-KBD-DRAG：拖動中的新位置。這一格的圖層還是舊的，下一格才畫在新位置（命中也用同一個姿態，兩者一致）
            XrVector3f kbMoved;
            if (m_Input->takeKeyboardMove(&kbMoved)) {
                const XrVector3f hp = m_Screen->headPosition();
                s_FlatKbPlace.set({hp.x, hp.y, hp.z}, m_Screen->yawRad(), {kbMoved.x, kbMoved.y, kbMoved.z}, m_Screen->distanceM());
            }
            // §VR-SHELL-SMOOTH：每個顯示格一次的重畫節拍（只有捲動中介面才會照著畫）。原本限在約 72 次／秒（144 Hz 時每兩格
            // 一張）：同一張顯示兩格，眼睛跟著內容移動時看到兩個影子，就是「抖」。一定要排在 update() 之後：介面收到時，
            // 這一格的捲動已經套用了
            if (shellOn && m_Options.onShellTick && fs.predictedDisplayPeriod > 0) {
                m_Options.onShellTick(static_cast<uint64_t>(fs.predictedDisplayPeriod), fs.predictedDisplayTime, m_ShellShownScroll);
            }
            // §XR-KBD-DRAG：白條，平常白色、指著或拖動中換成按鍵按下的顏色。白色用指標貼圖（黑白棋盤格）左上角那一格的內側，
            // 退回純白方塊時同一塊也是白的
            if (kbShown && m_Input->keyboardOpen() && layerCount < 7) {
                const int barState = m_Input->keyboardBarState();
                const bool hiReady = barState != 0 && m_KbPressSwapchain != XR_NULL_HANDLE &&
                                     ensureSolidQuad(m_KbPressSwapchain, m_KbPressImages, m_KbPressImageCount, &m_KbPressReady,
                                                     0.10f * 0.55f, 0.45f * 0.55f, 1.0f * 0.55f, 0.55f);
                if (hiReady || m_PointerReady) {
                    const xrkbdrag::Bar bar = xrkbdrag::barFor(kbW);
                    const xrkbdrag::Pose bp = xrkbdrag::barPose({{kbPose.orientation.x, kbPose.orientation.y, kbPose.orientation.z,
                                                                  kbPose.orientation.w},
                                                                 {kbPose.position.x, kbPose.position.y, kbPose.position.z}},
                                                                kbW, kbH);
                    constexpr int32_t kCell = static_cast<int32_t>(kPointerPx) / 4;
                    static_assert(kCell >= 4, "the white cell of the pointer texture is too small to crop");
                    kbBarLayer.layerFlags = hiReady ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
                    kbBarLayer.space = m_LocalSpace;
                    kbBarLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    kbBarLayer.subImage.swapchain = hiReady ? m_KbPressSwapchain : m_PointerSwapchain;
                    kbBarLayer.subImage.imageRect.offset = hiReady ? XrOffset2Di{0, 0} : XrOffset2Di{1, 1};
                    kbBarLayer.subImage.imageRect.extent = hiReady ? XrExtent2Di{8, 8} : XrExtent2Di{kCell - 2, kCell - 2};
                    kbBarLayer.subImage.imageArrayIndex = 0;
                    kbBarLayer.pose.orientation = kbPose.orientation;
                    kbBarLayer.pose.position = {bp.p.x, bp.p.y, bp.p.z};
                    kbBarLayer.size = {barState == 2 ? bar.visW * 1.2f : bar.visW, bar.visH};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&kbBarLayer);
                }
            }
            // 鍵盤高亮：射線指著的鍵（按住時換色），貼在鍵盤面前 2 mm
            bool hiPressed = false;
            const int hover = kbShown ? m_Input->keyboardHover(&hiPressed) : -1;
            if (hover >= 0 && layerCount < 8) {
                XrSwapchain hsc = hiPressed ? m_KbPressSwapchain : m_KbHoverSwapchain;
                const bool ready = hiPressed
                                       ? ensureSolidQuad(m_KbPressSwapchain, m_KbPressImages, m_KbPressImageCount, &m_KbPressReady,
                                                         0.10f * 0.55f, 0.45f * 0.55f, 1.0f * 0.55f, 0.55f)
                                       : ensureSolidQuad(m_KbHoverSwapchain, m_KbHoverImages, m_KbHoverImageCount, &m_KbHoverReady,
                                                         0.30f, 0.30f, 0.30f, 0.30f);
                if (ready && hsc != XR_NULL_HANDLE) {
                    float cu = 0.0f, cv = 0.0f, du = 0.0f, dv = 0.0f;
                    m_Input->keyboard().keyUv(hover, &cu, &cv, &du, &dv);
                    const XrRay::Vec3 c = XrRay::quadPoint(kbPose, kbW, kbH, cu, cv);
                    const XrRay::Vec3 nrm = XrRay::rotate(kbPose.orientation, {0.0f, 0.0f, 0.002f});
                    kbHi.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    kbHi.space = m_LocalSpace;
                    kbHi.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    kbHi.subImage.swapchain = hsc;
                    kbHi.subImage.imageRect.offset = {0, 0};
                    kbHi.subImage.imageRect.extent = {8, 8};
                    kbHi.subImage.imageArrayIndex = 0;
                    kbHi.pose.orientation = kbPose.orientation;
                    kbHi.pose.position = {c.x + nrm.x, c.y + nrm.y, c.z + nrm.z};
                    kbHi.size = {du * kbW, dv * kbH};
                    layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&kbHi);
                }
            }
            XrPosef pp;
            if (!m_PointerReady && m_PointerSwapchain != XR_NULL_HANDLE && m_PointerImages != nullptr) {
                // 黑白棋盤格（4×4 格）：純白方塊在白底網頁上完全看不到（2026-11-02 使用者回報），
                // 棋盤格在白底、黑底、彩色畫面上都至少有一半格子跟背景反差
                QImage chk(static_cast<int>(kPointerPx), static_cast<int>(kPointerPx), QImage::Format_ARGB32);
                const int cell = static_cast<int>(kPointerPx) / 4;
                for (int y = 0; y < chk.height(); y++) {
                    for (int x = 0; x < chk.width(); x++) {
                        chk.setPixel(x, y, ((x / cell + y / cell) & 1) ? 0xFF000000u : 0xFFFFFFFFu);
                    }
                }
                // 格式不支援上傳時退回原本的純白方塊
                // §REVIEW-1104：device lost 時 ensureSolidQuad 回 true 但不設 *ready，不能用回傳值把指標記成完成
                if (uploadImage(m_PointerSwapchain, m_PointerImages, m_PointerImageCount, chk)) {
                    m_PointerReady = true;
                }
                else {
                    ensureSolidQuad(m_PointerSwapchain, m_PointerImages, m_PointerImageCount, &m_PointerReady,
                                    1.0f, 1.0f, 1.0f);
                }
            }
            if (m_PointerReady && m_Input->pointerPose(&pp) && layerCount < 9) {
                const float size = screenW * 0.008f;  // 1080p 螢幕上約 16 px
                pointer.layerFlags = 0;
                pointer.space = m_LocalSpace;
                pointer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                pointer.subImage.swapchain = m_PointerSwapchain;
                pointer.subImage.imageRect.offset = {0, 0};
                pointer.subImage.imageRect.extent = {static_cast<int32_t>(kPointerPx), static_cast<int32_t>(kPointerPx)};
                pointer.subImage.imageArrayIndex = 0;
                pointer.pose = pp;
                pointer.size = {size, size};
                layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&pointer);
            }
        }
        // §XR-HUD-ORDER：不是 PCVR 時，提示與低電量圖示疊在最上面（PCVR 還沒有影像時的提示也是，§TIPS）
        if (toastPending && layerCount < 12) {
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&toastLayer);
        }
        if (battPending && layerCount < 12) {
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&battLayer);
        }
        if (fs.shouldRender) {
            // FOV／眼位：每秒 locate 一次即可（X1 只做量測）
            const uint64_t nowNs = steadyNowNs();
            if (nowNs - lastViewLocateNs > 1000000000ull || (m_Options.pcvr && lastViewLocateNs == 0)) {
                lastViewLocateNs = nowNs;
                XrViewLocateInfo li = xrStruct<XrViewLocateInfo>(XR_TYPE_VIEW_LOCATE_INFO);
                li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                li.displayTime = fs.predictedDisplayTime;
                li.space = m_LocalSpace;
                XrViewState vs = xrStruct<XrViewState>(XR_TYPE_VIEW_STATE);
                XrView views[2] = {xrStruct<XrView>(XR_TYPE_VIEW), xrStruct<XrView>(XR_TYPE_VIEW)};
                uint32_t vc = 0;
                if (XR_SUCCEEDED(xrLocateViews(m_Session, &li, &vs, 2, &vc, views)) && vc == 2) {
                    std::lock_guard<std::mutex> lk(m_StatsMutex);
                    for (int e = 0; e < 2; e++) {
                        if (!m_Options.pcvr) {
                            m_Fov[e] = views[e].fov;  // PCVR 的 FOV 只取下面 VIEW space 那次（含 --vr-overscan）
                        }
                        m_EyePose[e] = views[e].pose;
                    }
                    m_HaveViews = true;
#ifdef Q_OS_ANDROID
                    // §VIPLE-QUEST-P3：最近一次 xrLocateViews 的 viewStateFlags（10 s 行與「有沒有戴」的推測用）
                    m_LastViewFlags.store(static_cast<uint64_t>(vs.viewStateFlags), std::memory_order_relaxed);
#endif
                }
                if (m_Options.pcvr && m_ViewSpace != XR_NULL_HANDLE) {
                    // M4a R1：eyeToHead（每眼相對頭）＝以 VIEW space locate
                    li.space = m_ViewSpace;
                    XrView hv[2] = {xrStruct<XrView>(XR_TYPE_VIEW), xrStruct<XrView>(XR_TYPE_VIEW)};
                    uint32_t hc = 0;
                    XrViewState hs = xrStruct<XrViewState>(XR_TYPE_VIEW_STATE);
                    if (XR_SUCCEEDED(xrLocateViews(m_Session, &li, &hs, 2, &hc, hv)) && hc == 2 &&
                        (hs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                        (hs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
                        bool first = false;
                        // dev --vr-overscan：四邊各放大 δ（左、下是負角度）；/launch 與 projection 都讀 m_Fov
                        const float ov = m_Options.pcvrOverscanDeg * 0.017453293f;
                        // §VR-VIEWS-LOCK（2026-11-13）：只有第一次量到的那一組寫進 m_Fov／m_EyeToHead——它就是 /launch 協商給
                        // host 的值，host 整場都照它算繪。原本每秒用新量到的值蓋掉：runtime 回報的每眼視角或眼位只要有一點
                        // 變動，projection 宣告的視角就和影像實際算繪的視角不一樣，整個畫面每秒跟著挪一下（使用者配戴回報
                        // 「每 1～2 秒像重新定位、位移很小」的嫌疑之一）。之後量到的值只比對、記下差距。
                        float dFov = 0.0f, dPos = 0.0f, dRot = 0.0f;
                        {
                            std::lock_guard<std::mutex> lk(m_StatsMutex);
                            first = !m_HaveEyeToHead;
                            for (int e = 0; e < 2; e++) {
                                XrFovf fv = hv[e].fov;
                                if (ov > 0.0f) {
                                    fv.angleLeft -= ov;
                                    fv.angleRight += ov;
                                    fv.angleUp += ov;
                                    fv.angleDown -= ov;
                                }
                                if (first) {
                                    m_EyeToHead[e] = hv[e].pose;
                                    m_Fov[e] = fv;
                                    continue;
                                }
                                dFov = (std::max)({dFov, std::fabs(fv.angleLeft - m_Fov[e].angleLeft),
                                                   std::fabs(fv.angleRight - m_Fov[e].angleRight),
                                                   std::fabs(fv.angleUp - m_Fov[e].angleUp),
                                                   std::fabs(fv.angleDown - m_Fov[e].angleDown)});
                                const XrVector3f& a = hv[e].pose.position;
                                const XrVector3f& b = m_EyeToHead[e].position;
                                dPos = (std::max)(dPos, std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) +
                                                                  (a.z - b.z) * (a.z - b.z)));
                                const XrQuaternionf& qa = hv[e].pose.orientation;
                                const XrQuaternionf& qb = m_EyeToHead[e].orientation;
                                const float dot = std::fabs(qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w);
                                dRot = (std::max)(dRot, 2.0f * std::acos((std::min)(dot, 1.0f)));
                            }
                            m_HaveEyeToHead = true;
                        }
                        if (first) {
                            m_ViewsCv.notify_all();
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                        "[VIPLE-VR-VIEWS] per-eye views locked for this session: L fov %.2f/%.2f/%.2f/%.2f R fov "
                                        "%.2f/%.2f/%.2f/%.2f deg (left/right/up/down), eye separation %.1f mm",
                                        m_Fov[0].angleLeft * 57.29578, m_Fov[0].angleRight * 57.29578, m_Fov[0].angleUp * 57.29578,
                                        m_Fov[0].angleDown * 57.29578, m_Fov[1].angleLeft * 57.29578, m_Fov[1].angleRight * 57.29578,
                                        m_Fov[1].angleUp * 57.29578, m_Fov[1].angleDown * 57.29578,
                                        static_cast<double>(hv[1].pose.position.x - hv[0].pose.position.x) * 1000.0);
                        }
                        else {
                            ViewDrift& vd = m_ViewDrift;
                            vd.checks++;
                            if (vd.havePrev) {
                                float mFov = 0.0f, mRot = 0.0f;
                                for (int e = 0; e < 2; e++) {
                                    mFov = (std::max)({mFov, std::fabs(hv[e].fov.angleLeft - vd.prevFov[e].angleLeft),
                                                       std::fabs(hv[e].fov.angleRight - vd.prevFov[e].angleRight),
                                                       std::fabs(hv[e].fov.angleUp - vd.prevFov[e].angleUp),
                                                       std::fabs(hv[e].fov.angleDown - vd.prevFov[e].angleDown)});
                                    const XrQuaternionf& qa = hv[e].pose.orientation;
                                    const XrQuaternionf& qb = vd.prevRot[e];
                                    const float dot = std::fabs(qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w);
                                    mRot = (std::max)(mRot, 2.0f * std::acos((std::min)(dot, 1.0f)));
                                }
                                if (mFov * 57.29578f > 0.005f || mRot * 57.29578f > 0.005f) {
                                    vd.moved++;
                                    vd.movedFovDeg = (std::max)(vd.movedFovDeg, mFov * 57.29578f);
                                }
                            }
                            for (int e = 0; e < 2; e++) {
                                vd.prevFov[e] = hv[e].fov;
                                vd.prevRot[e] = hv[e].pose.orientation;
                            }
                            vd.havePrev = true;
                            // 門檻：視角 0.005°、眼位 0.05 mm、眼睛朝向 0.005°（浮點雜訊以上）
                            if (dFov * 57.29578f > 0.005f || dPos * 1000.0f > 0.05f || dRot * 57.29578f > 0.005f) {
                                vd.changed++;
                                vd.fovDeg = (std::max)(vd.fovDeg, dFov * 57.29578f);
                                vd.posMm = (std::max)(vd.posMm, dPos * 1000.0f);
                                vd.rotDeg = (std::max)(vd.rotDeg, dRot * 57.29578f);
                            }
                            if (vd.changed > 0 && (!vd.everLogged || nowNs - vd.lastLogNs >= 10000000000ull)) {
                                // §PERF-1113（A33）：這裡在組 XrFrameEndInfo、xrEndFrame 之前（差異一直在的頭盔每 10 秒一次），
                                // 交給 log 執行緒印，不佔 latch 到 xrEndFrame 的那一段
                                m_AsyncLog.postf(
                                            "[VIPLE-VR-VIEWS] runtime now reports different per-eye views than the locked ones: "
                                            "fov %.3f deg, eye position %.2f mm, eye rotation %.3f deg (largest; %u of %u checks); "
                                            "moved between checks %u times (up to %.3f deg) - projection keeps the locked values",
                                            static_cast<double>(vd.fovDeg), static_cast<double>(vd.posMm),
                                            static_cast<double>(vd.rotDeg), vd.changed, vd.checks, vd.moved,
                                            static_cast<double>(vd.movedFovDeg));
                                vd.everLogged = true;
                                vd.lastLogNs = nowNs;
                                vd.checks = vd.changed = vd.moved = 0;
                                vd.fovDeg = vd.posMm = vd.rotDeg = vd.movedFovDeg = 0.0f;
                            }
                        }
                    }
                }
            }
        }

        XrFrameEndInfo ei = xrStruct<XrFrameEndInfo>(XR_TYPE_FRAME_END_INFO);
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = blend;
        if (m_Blank.load(std::memory_order_acquire) || exitBlank) {
            layerCount = 0;  // §VR-SHELL、§XR-EXIT-PREP：結束前清空畫面
        }
        ei.layerCount = layerCount;
        ei.layers = layerCount ? layers : nullptr;
        XrResult er;
        // §VR-XRLOOP：xrEndFrame 這個呼叫的前、後（te0 只有量測在用，沒有影像路徑的建置用不到）
        [[maybe_unused]] uint64_t te0 = 0;
        uint64_t te1 = 0;
#ifdef HAVE_XR_VIDEO
        // §VR-SYNTH-RING（量測）：這一格送出的是哪一張（runtime 會用的 release 序號，queue 鎖內讀）、顯示的是不是補出的那一半。
        // frameEnded 記下來，影像 render thread 改寫前拿來查 reuseReal
        uint64_t subRelNo = 0;
        bool subTop = false;  // 原本要顯示補出的那一半，§VR-SYNTH-RACE 改指回上半了
#endif
        {
            const uint64_t tl0 = steadyNowNs();
            std::unique_lock<std::mutex> lk(m_QueueMutex);  // runtime 可能在 xrEndFrame 用 queue
            const uint64_t tl1 = steadyNowNs();
#ifdef HAVE_XR_VIDEO
            // 2026-10-05（§VR 錯配計數）：release 也在這把鎖內，所以這裡讀到的就是 xrEndFrame 會用的那張
            // §VR-BUFFER：開緩衝時比的是顯示的那一條 swapchain 自己的序號（releaseNoFor）
            if (m_Options.pcvr && videoLayer && m_Video != nullptr && m_Video->releaseNoFor(vcur) != vcur.releaseNo) {
                // §VR-LATCH-RELATCH：開著時試一次——放掉 queue 鎖，看新發布的那一張（XrVideo 的 atomicPublish 保證
                // 快照已經是它），把 projection 原地改成它自己的姿態（proj 已經在 layers[] 裡，存的是指標；
                // buildProjection 只會在寫入 views 之前失敗，不會留下半套），再拿回 queue 鎖。重建只拿 m_StatsMutex。
                // 關著時 fixed 恆為 false，下面就是原本的計數。
                bool fixed = false;
                // §VR-SYNTH（2026-10-10）：這一格原本要顯示合成的那一半（swapchain 影像的下半），但 render thread 又
                // release 了一張。runtime 用的是最新 release 的那一張，而它如果是下一張影像「第一次發布」的那一張，
                // 下半不是我們要的合成畫面（那一半沒有重畫，是更早的內容）。改成顯示上半——任何一張影像的上半都是真的；
                // 姿態用新發布的那一張（快照已經換成它的話），還沒換就沿用原本的。放掉 queue 鎖再重建，做法同下面的 relatch。
                // §VR-SYNTH-RACE（2026-12-05，規則與三種情況見 xrsynthguard.h）：
                //   - 上面那一種（情況 A）原本只把全視野那一層指回上半，注視點的 quad 還指著下半（current() 已經把它的列位置
                //     加上補幀那一半的起點）＝那一格畫面中央是更早以前補出來的影像。現在一起指回上半；新的那一張已經發布的話
                //     連裁切與位置都用它自己的。
                //   - 這一格要顯示真的那一半、進來的卻是下一張影像（情況 B）：原本不處理（補幀時 relatch 是關的），實際顯示
                //     下一張、姿態卻是這一張的。現在改用下一張的姿態與注視點位置，並記成顯示了它。
                //   - release 與發布之間有幾微秒的空窗（補幀時不是同一段鎖）：peekSettled 等快照跟上這次 release 再判斷。
                if ((m_Options.pcvrSynth || m_Options.pcvrSynthAuto) && (vcur.synthShown || pcvrSynthNow())) {
                    lk.unlock();
                    XrVideo::Current v2;
                    // §VR-SYNTH-RING：補幀輪流兩條時，錯配一定是 vcur 那一條又 release 了——看那一條最後發布的那張
                    //（最新的一張可能在另一條，世代不同，拿來也用不了）
                    bool settleTimeout = false;
                    const bool peeked = m_Video->peekSettled(&v2, 150, &settleTimeout, vcur.slot);
                    const bool haveNew = peeked && v2.seq != vcur.seq && v2.hasMeta && v2.generation == vcur.generation;
                    // §VR-SYNTH-RING（量測）guardStale：runtime 會顯示比這一格描述的更新的內容、姿態與注視點位置卻來不及換——
                    // (1) 150 µs 內快照沒跟上這次 release（timeout；含少數其實是同一張第二次 release 的無害情況），或
                    // (2) 跟上了、卻是別的世代或沒有姿態的那張（unusable）
                    const bool unusable = peeked && !settleTimeout && v2.seq != vcur.seq && !haveNew;
                    if (settleTimeout || unusable) {
                        (settleTimeout ? m_PcvrTiming.guardTimeout10s : m_PcvrTiming.guardUnusable10s)++;
                        uint32_t evSkipped = 0;
                        const uint64_t evUs = steadyNowNs() / 1000ull;
                        if (m_GuardEv.due(evUs, &evSkipped)) {
                            m_AsyncLog.postf("[VIPLE-VR-GUARD-EV] t=%llu kind=%s shownSeq=%llu newSeq=%llu lower=%d slot=%d (+%u not printed)",
                                             static_cast<unsigned long long>(evUs), settleTimeout ? "timeout" : "unusable",
                                             static_cast<unsigned long long>(vcur.seq), static_cast<unsigned long long>(v2.seq),
                                             vcur.synthShown ? 1 : 0, vcur.slot, evSkipped);
                        }
                    }
                    const xrsynth::RaceFix fx = xrsynth::raceFix(vcur.synthShown, haveNew, haveNew && v2.hasInset, pcvrInsetsOn);
                    XrRect2Di top = vcur.subImage.imageRect;
                    const int synthTop = vcur.synthShown ? top.offset.y : 0;
                    top.offset.y = 0;
                    const VIPLE_VR_FRAME_META& gm = fx.poseFromNew ? v2.meta : vcur.meta;
                    if (fx.rebuild &&
                        buildProjection(vcur.subImage.swapchain, top, gm.renderRot, gm.renderPos, gm.echoSampleId, &proj, projViews)) {
                        if (fx.countGuard) {
                            m_PcvrTiming.synthGuard10s++;
                        }
                        subTop = true;
                        // §REVIEW-1119：重建後眼睛位置回到算圖當時的值，要再換成顯示時的（同上面第一次建立）；
                        // 全視野 quad 跟著新的 projection 重算。
                        if (pcvrLayersMode >= 1) {
                            relocateViewsToDisplay(projViews);
                        }
                        if (pcvrFullQuadsOn) {
                            buildFullQuads(projViews, fullQ);
                        }
                        if (pcvrInsetsOn) {
                            XrRect2Di topInset[2] = {vcur.insetRect[0], vcur.insetRect[1]};
                            for (XrRect2Di& r : topInset) {
                                r.offset.y = xrsynth::topHalfY(r.offset.y, synthTop);
                            }
                            buildInsetQuads(vcur.subImage.swapchain, fx.insetFromNew ? v2.insetRect : topInset,
                                            fx.insetFromNew ? v2.insetOut : vcur.insetOut, projViews, insetQ);
                        }
                        if (fx.relatch) {
                            // peek 的快照沒有 current() 補上的那兩欄（host 節拍照最新的一張）
                            v2.fbSeq = v2.seq;
                            v2.fbDrawnUs = v2.lastDrawnUs;
                            pcvrTimingRelatch(v2.seq, v2.lastDrawnUs, v2.renderUs, v2.hasMeta, v2.meta.echoSampleId,
                                              v2.meta.renderRot, v2.meta.renderPos, steadyNowNs(), periodUs, v2.fbSeq, v2.fbDrawnUs,
                                              v2.hostGapCum, v2.hostFrame, v2.decodedUs);
                            vcur = v2;
                            videoGen = v2.generation;
                            fixed = true;
                            m_PcvrTiming.synthRaceFix10s++;
                        }
                        if (fx.markShown) {
                            m_Video->markFirstShown(v2.seq);
                        }
                    }
                    lk.lock();
                }
                const bool relatchOn = m_Options.pcvrLatchRelatch && !m_Options.pcvrSynth && !pcvrSynthNow() &&
                                       (m_Options.pcvrLatchAbSec == 0 || m_PcvrTiming.abOn);
                if (relatchOn) {
                    lk.unlock();
                    XrVideo::Current v2;
                    // §REVIEW-1119：注視點 quad 已經在 layers[] 裡時，新的那一張也要有注視點那一塊才換（沒有的話 quad 會貼到
                    // 不存在的區域）；換了之後 projection 的眼睛位置、全視野 quad、注視點 quad 的裁切與姿態都照新的那一張重算，
                    // 否則周邊是新影像、注視點那一塊還是舊影像的裁切位置與姿態。
                    if (m_Video->peek(&v2) && v2.seq != vcur.seq && v2.hasMeta && v2.generation == vcur.generation &&
                        (!pcvrInsetsOn || v2.hasInset) &&
                        buildProjection(v2.subImage.swapchain, v2.subImage.imageRect, v2.meta.renderRot, v2.meta.renderPos,
                                        v2.meta.echoSampleId, &proj, projViews)) {
                        if (pcvrLayersMode >= 1) {
                            relocateViewsToDisplay(projViews);
                        }
                        if (pcvrFullQuadsOn) {
                            buildFullQuads(projViews, fullQ);
                        }
                        if (pcvrInsetsOn) {
                            buildInsetQuads(v2.subImage.swapchain, v2.insetRect, v2.insetOut, projViews, insetQ);
                        }
                        pcvrTimingRelatch(v2.seq, v2.lastDrawnUs, v2.renderUs, v2.hasMeta, v2.meta.echoSampleId,
                                          v2.meta.renderRot, v2.meta.renderPos, steadyNowNs(), periodUs, v2.fbSeq, v2.fbDrawnUs,
                                          v2.hostGapCum, v2.hostFrame, v2.decodedUs);
                        vcur = v2;
                        videoGen = v2.generation;
                        fixed = true;
                    }
                    lk.lock();
                }
                if (m_Video->releaseNoFor(vcur) != vcur.releaseNo) {
                    m_PcvrTiming.mismatch10s++;  // 沒修到，或放掉鎖的這一小段又 release 了一張
                }
                else if (fixed) {
                    m_PcvrTiming.relatch10s++;
                }
            }
#endif
#ifdef HAVE_XR_VIDEO
            if (m_Options.pcvr && videoLayer && m_Video != nullptr) {
                subRelNo = m_Video->releaseNoFor(vcur);  // §VR-SYNTH-RING（量測）：xrEndFrame 會用的那一張
            }
#endif
            te0 = steadyNowNs();
            {
                XrPhaseScope phase(this, kXrPhaseEnd);  // §VRDUAL-11A：不含 relatch 與等 queue 鎖
                if (!epochLive()) {
                    er = XR_ERROR_SESSION_LOST;
                }
                else {
                    er = xrEndFrame(m_Session, &ei);
                }
            }
            te1 = steadyNowNs();
            m_DiagLockNs += tl1 - tl0;
            m_DiagEndNs = te1 - tl1;
        }
        if (epochLive() && !m_XrApiStuck.load(std::memory_order_acquire)) {
            noteExitFrame(layerCount, XR_SUCCEEDED(er), te1);  // §XR-EXIT-LOG
        }
        if (m_XrApiStuck.load(std::memory_order_acquire) || !epochLive()) {
            break;  // §VRDUAL-11A：這一格已經送出，或這條執行緒已經被新的 bringUp 取代
        }
#ifdef Q_OS_ANDROID
        {
            // §VIPLE-QUEST-P3：黑畫面狀態的進入／離開（開場到第一張影像、斷線、收尾），附這一格的 layer 數
            const bool blankNow = (questBlackLayer || loadingLayer) && XR_SUCCEEDED(er);
            if (blankNow != m_QuestBlackShown) {
                m_QuestBlackShown = blankNow;
                const char* why = blankNow ? (m_ExitBlankRequested.load(std::memory_order_acquire) ? "session-end"
                                                                                                 : "no-video")
                                           : "video";
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-QUEST-P3] black-screen %s: reason=%s layers=%u state=%s pcvrVideo=%d",
                            blankNow ? "on" : "off", why, layerCount, sessionStateName(m_State.load()), m_PcvrStale);
            }
            if (blankNow && m_ExitBlankRequested.load(std::memory_order_acquire)) {
                m_ExitBlankShown.store(true, std::memory_order_release);
            }
        }
#endif
#ifdef HAVE_XR_VIDEO
        if (videoLayer && XR_SUCCEEDED(er) && m_Video != nullptr) {
            m_Video->frameEnded(videoGen, subRelNo, vcur.synthShown && !subTop);
        }
#endif
        {
            const uint64_t cpuUs = (steadyNowNs() - cpuT0) / 1000ull;
            m_XrCpuUs.push_back(static_cast<uint32_t>(std::min<uint64_t>(cpuUs, 0xffffffffu)));
        }
#ifdef HAVE_XR_VIDEO
        if (m_Options.pcvr && m_Video != nullptr) {
            // §VR-LDIAG：這一格送出去之後才記帳（抄發布紀錄、分類），不佔 latch 到 xrEndFrame 的那一段
            pcvrLatchDiag(haveVideo && videoLayer, vcur.seq, cpuT0, wakeNs, fs.predictedDisplayTime,
                          static_cast<uint64_t>(fs.predictedDisplayPeriod));
            // §VR-XRLOOP：這一格的時刻（返回、挑影像、交幀）一樣等送出去之後才記
            pcvrLoopDiag(wakeNs, cpuT0, te0, te1, static_cast<uint64_t>(fs.predictedDisplayPeriod));
            // §VR-LATCH-FLIGHT：這一格顯示了哪一張（空格閘門用；開關關著也照記）。只有真的送出串流影像的 projection、
            // 而且 xrEndFrame 成功的格才算；用的是最後送出的那一張（relatch 成功時 vcur 已經換成新的那一張；
            // synthGuard 那一支沒有換 vcur，照帳面記，和 XrVideo::current() 的輪替一致）
            pcvrFlightAfterFrame(haveVideo && videoLayer && XR_SUCCEEDED(er), vcur.seq);
        }
#endif
        // §VR-LOGSPLIT（2026-10-18）：印 10 s 行的那一格在 xrEndFrame 之後要多做 0.7～1.4 ms（2026-10-17 頭盔 B1 的 tail max；
        // 排序、組字串、每一行 log 兩次 regex 再丟給 log 執行緒），回到 xrWaitFrame 最晚。兩組 10 s 行原本多半擠在同一格
        // （[VIPLE-VR-LDIAG]／[VIPLE-VR-XRLOOP] 這一組與 maybeLogStats 那一組各自計時），改成這一格印了前一組，
        // maybeLogStats 滿了也留到下一格。各組花多久記在 m_LoopDiag，下一次的 XRLOOP 行印出來（logCost）
        // §VR-LOGASYNC（2026-10-18）：錯開之後 maybeLogStats 那一組仍要 0.6～1.1 ms，大半是 log 本身（regex、丟進 thread pool），
        // 10 s 行改成只在這裡組字串、交給 m_AsyncLog 的執行緒印；logCost 量的就只剩排序與組字串
        // （§PERF-1113 A28 之後 main.cpp 的 log callback 在呼叫端只抄欄位與入列，組行在 log 執行緒、regex 只在含 rikey 的行跑；
        // 上面兩組數字是那之前量的）
        bool diagLoggedNow = false;
        if (m_LatchDiag.logDue) {
            // §VR-LDIAG：pcvrTimingTick 在這一格印了 [VIPLE-VR-MTP10]，同一個視窗的逐張量測接著印。排序與組字串
            // 放在這裡（這一格已經送出去），不放在挑影像到 xrEndFrame 之間
            m_LatchDiag.logDue = false;
            diagLoggedNow = true;
            const uint64_t l0 = steadyNowNs();
            pcvrLatchDiagLog();
            const uint64_t l1 = steadyNowNs();
            m_LoopDiag.logCostLdiagUs = static_cast<uint32_t>((std::min<uint64_t>)((l1 - l0) / 1000ull, 0xffffffffu));
            pcvrLoopDiagLog();  // §VR-XRLOOP：同一個視窗，接在 LDIAG 的那一行（或兩行）後面印
            m_LoopDiag.logCostLoopUs = static_cast<uint32_t>((std::min<uint64_t>)((steadyNowNs() - l1) / 1000ull, 0xffffffffu));
        }

        double lateRefreshMeasuredHz = 0.0;  // > 0：鎖外呼叫 requestRefreshLate()
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            if (XR_SUCCEEDED(er)) {
                m_Stats.frames++;
            }
            else {
                m_Stats.endFrameErrors++;
            }
            if (!fs.shouldRender) {
                m_Stats.notRendered++;
            }
            const uint64_t pdt = static_cast<uint64_t>(fs.predictedDisplayTime);
            const uint64_t period = static_cast<uint64_t>(fs.predictedDisplayPeriod);
            if (m_LastDisplayTime != 0 && period > 0 && pdt > m_LastDisplayTime) {
                const uint64_t delta = pdt - m_LastDisplayTime;
                if (delta > period + period / 2) {
                    const uint64_t lost = (delta + period / 2) / period - 1;
                    if (steadyNowNs() < m_WarmupEndNs) {
                        m_Stats.warmupMissed += lost;
                    }
                    else {
                        m_Stats.missed += lost;
                    }
                    // X3 診斷：開場前 30 次漏幀逐次記錄（時間點＋影像狀態），定位開場卡頓來源
                    if (m_MissEventsLogged < 30) {
                        m_MissEventsLogged++;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "[VIPLE-XR] missed %llu frame(s) at +%llu ms (video=%d prevCpu=%.2f waitFrame=%.1f lock=%.1f begin=%.1f end=%.1f ms)",
                                    static_cast<unsigned long long>(lost),
                                    static_cast<unsigned long long>((steadyNowNs() - m_BringUpNs) / 1000000ull),
                                    m_StaleState, m_XrCpuUs.empty() ? 0.0 : m_XrCpuUs.back() / 1000.0,
                                    m_DiagWaitNs / 1e6, m_DiagLockNs / 1e6, m_DiagBeginNs / 1e6, m_DiagEndNs / 1e6);
                    }
                }
            }
            m_LastDisplayTime = pdt;
            // M4a 收尾：週期穩定度（waitViews 用）。穩定 20 幀且符合要求（±3%）就算定下；有要求但一直不符合時，
            // 穩定 60 幀（72～90 Hz 約 0.7～0.8 s）後接受量到的週期（waitViews 會 log 警告）。
            // 門檻由 10／45 幀放寬：Frame 上 app 變成 scene app 約 0.1 s 後 SteamVR 才把顯示器切到該 app 的
            // 更新率，太早定下會把切換前的週期當真。
            const uint64_t pd = period > m_LastPeriod ? period - m_LastPeriod : m_LastPeriod - period;
            m_StablePeriodFrames = (period > 0 && m_LastPeriod > 0 && pd <= m_LastPeriod / 100) ? m_StablePeriodFrames + 1 : 0;
            m_LastPeriod = period;
            if (!m_PeriodSettled && period > 0) {
                const double periodHz = 1e9 / static_cast<double>(period);
                const bool matches = m_RequestedHz <= 0.0f ||
                                     std::fabs(periodHz - m_RequestedHz) <= 0.03 * static_cast<double>(m_RequestedHz);
                // §XR-REFRESH-LATE：週期穩定在「不是想要的更新率」→ 鎖外重新列舉並再要求一次（最多 2 次）
                const double want = static_cast<double>(m_Options.preferredRefreshHz);
                if (m_StablePeriodFrames == 20 && m_HasRefreshRate && want > 0.0 && m_LateRefreshTries < 2 &&
                    std::fabs(periodHz - want) > 0.03 * want) {
                    lateRefreshMeasuredHz = periodHz;
                }
                else if ((m_StablePeriodFrames >= 20 && matches) || m_StablePeriodFrames >= 60) {
                    m_PeriodSettled = true;
                    m_ViewsCv.notify_all();
                }
            }
        }
        // §VR-SHELL：執行期換想要的更新率（影片模式開始／結束）：當成「量到的不是想要的」，馬上要求一次
        const float newWantHz = m_PendingRefreshHz.exchange(-1.0f, std::memory_order_acq_rel);
        if (newWantHz >= 0.0f && newWantHz != m_Options.preferredRefreshHz) {
            m_Options.preferredRefreshHz = newWantHz;
            m_LateRefreshTries = 0;
            if (newWantHz > 0.0f && m_LastPeriod > 0 && m_HasRefreshRate) {
                lateRefreshMeasuredHz = 1e9 / static_cast<double>(m_LastPeriod);
            }
        }
        if (lateRefreshMeasuredHz > 0.0) {
            requestRefreshLate(lateRefreshMeasuredHz);
        }
        {
            const uint64_t s0 = steadyNowNs();
            if (maybeLogStats(s0, m_Options.pcvr && diagLoggedNow)) {
                m_LoopDiag.logCostStatsUs = static_cast<uint32_t>((std::min<uint64_t>)((steadyNowNs() - s0) / 1000ull, 0xffffffffu));
            }
        }
    }

    if (epochLive() && !m_XrApiStuck.load(std::memory_order_acquire) &&
        !m_FrameThreadDetached.load(std::memory_order_acquire)) {
        m_ExitTrace.threadExitNs = steadyNowNs();  // §XR-EXIT-LOG
        if (m_ExitTrace.stateAtReq < 0) {
            m_ExitTrace.stateAtReq = m_State.load();
        }
    }
    const Stats s = stats();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] frame thread exit: frames=%llu missed=%llu (%.2f%%) warmupMissed=%llu highest=%s state=%s lost=%d",
                static_cast<unsigned long long>(s.frames), static_cast<unsigned long long>(s.missed), s.missPercent(),
                static_cast<unsigned long long>(s.warmupMissed),
                sessionStateName(s.highestState), sessionStateName(s.currentState), m_Lost.load() ? 1 : 0);

    // X5：不是 shutdown() 要求的結束 → 通知 Session（β：重建或退回平面）。交還給 VR 介面時 runtime 結束 session 是預期的
    // §VRDUAL-11A：看門狗已經呼叫 onEnded，並設了 m_StopRequested。這裡再看 m_XrApiStuck，避免晚返回的執行緒再叫一次。
    // 世代不合＝bringUp 已經開了下一場，不能再通知舊的結束（那會把新的 session 關掉）。
    const bool epochStale = !epochLive();
    if (!epochStale && !m_ExitRequested.load() && !m_StopRequested.load() && !m_HandingBack.load() &&
        !m_XrApiStuck.load(std::memory_order_acquire)) {
        int reason = 0;
        if (m_Lost.load()) {
            reason = kEndedLoss;
        }
        else if (m_SimExit.load() || m_State.load() == XR_SESSION_STATE_EXITING) {
            reason = kEndedExit;
        }
        if (reason != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] session ended by the runtime: %s",
                        reason == kEndedLoss ? "loss" : "exit");
            if (m_Options.onEnded) {
                m_Options.onEnded(reason);
            }
        }
    }
    // §REVIEW-1119：waitViews／waitRefreshHz 在 m_StatsMutex 裡等這面旗標。這裡若沒拿同一把鎖就改值、也不 notify，
    // 等的人可能已經看過舊值，接著要睡滿 timeout（呼叫端是 3 秒）才返回。
    // §VRDUAL-11A：世代已換＝新的 frame thread 擁有這面旗標，舊執行緒不能把它清成 false。
    if (!epochStale) {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_FrameThreadRunning.store(false, std::memory_order_release);
        m_ViewsCv.notify_all();
    }
}

// ── M4a R1（PCVR）──

namespace {
inline XrQuaternionf quatMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
inline XrVector3f quatRotate(const XrQuaternionf& q, const XrVector3f& v)
{
    // v' = v + 2w(q×v) + 2(q×(q×v))
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}
}  // namespace

bool XrContext::nowXrTime(XrTime* out) const
{
    if (m_TimeConv == nullptr || m_Instance == XR_NULL_HANDLE) {
        return false;
    }
#if defined(Q_OS_WIN)
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    return XR_SUCCEEDED(reinterpret_cast<PfnConvQpc>(m_TimeConv)(m_Instance, &qpc, out));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return XR_SUCCEEDED(reinterpret_cast<PfnConvTimespec>(m_TimeConv)(m_Instance, &ts, out));
#endif
}

namespace {
// §REVIEW-1215 R072：不修——以值接收（複製一份給 nth_element 排），每秒與每 10 秒視窗到期時在 xrBeginFrame～xrEndFrame 之間
// 配置數次。改成不配置要換成預留的暫存區（RankScan），動的是 frame thread 每格路徑上的量測碼，沒有頭盔量不出有沒有變慢或算錯。
template <typename T>
T pctOf(std::vector<T> v, double p)
{
    if (v.empty()) {
        return T{};
    }
    const size_t idx = (std::min)(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(idx), v.end());
    return v[idx];
}
uint16_t sat16u(uint64_t v) { return static_cast<uint16_t>((std::min<uint64_t>)(v, 0xffff)); }
int16_t sat16s(int64_t v) { return static_cast<int16_t>((std::max<int64_t>)(-32768, (std::min<int64_t>)(v, 32767))); }

// §VR-LDIAG：[VIPLE-VR-LDIAG] 10s 行尾「不看 Classifier 基準」的那一段（各計數的定義見 xrlatch::Counters）。
//   events＝多出來的重複顯示格數（lateShift＋early＋stride×(late＋gap)）。基準把同一種事件貼成 early 還是 lateShift，
//           這個總和都一樣，流暢度看它；
//   waitNew／waitBy／waitSlots＝有等待格之後才顯示的新影像：幾張、比最後一個等待格的 latch 晚多久才發布、等了幾格；
//   resc／rescBy＝其中在那個 latch 當下已經送出的（那一格就發布的話顯示得到）與它們晚多久；
//   flip＝沒有等待格、但上一格的 latch 當下已經送出的（一送出就發布的話會搶掉前一張的格）。
std::string latchWaitTail(const xrlatch::Counters& c)
{
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  " | events=%u stride=%u waitNew=%u waitBy(us<250,500,750,1000,1500,2500,4000,+)=%u,%u,%u,%u,%u,%u,%u,%u"
                  " waitSlots(1,2,3+)=%u,%u,%u resc=%u rescBy(us<250,500,750,1000,1500,+)=%u,%u,%u,%u,%u,%u flip=%u",
                  xrphase::eventsTotal(c.late, c.lateShift, c.gap, c.early, c.stride), c.stride, c.waitNew, c.waitBy[0],
                  c.waitBy[1], c.waitBy[2], c.waitBy[3], c.waitBy[4], c.waitBy[5], c.waitBy[6], c.waitBy[7], c.waitSlots[0],
                  c.waitSlots[1], c.waitSlots[2], c.resc, c.rescBy[0], c.rescBy[1], c.rescBy[2], c.rescBy[3], c.rescBy[4],
                  c.rescBy[5], c.flip);
    return buf;
}
}  // namespace

// §VR-RATE-AUTO（2026-11-08）：main thread 收到 host 的 S2C_RATE。照 host 實際的狀態換分頻（就算不是這一場判斷器
// 現在等的那一筆也照換：host 已經照它送了），判斷器的狀態交給 frame thread 下一格更新。
void XrContext::onPcvrRateApplied(int div, bool accepted, uint16_t seq)
{
    div = div >= 2 ? 2 : 1;
    if (accepted) {
        setPcvrStreamDiv(div);
        LiVrSetStreamDiv(static_cast<uint32_t>(div));
        if (m_Video != nullptr) {
            m_Video->setStreamDiv(div);
        }
        m_RateDiv.store(div, std::memory_order_relaxed);
    }
    m_RateReply.store(0x80000000u | (accepted ? 0x01000000u : 0u) | (static_cast<uint32_t>(div) << 16) | seq,
                      std::memory_order_release);
    // 2026-12-19：半速那一段會不會補幀要照實寫（原本一律印「each frame shown twice」，自動補幀的場次看起來像沒補）。
    // §VR-SYNTH-DUAL：一卡一眼的場次照此刻能不能補決定，不能的話把原因寫出來
    const char *halfText = "half rate, each frame shown twice";
    const char *why = "";
    if (div == 2 && (m_Options.pcvrSynth || m_Options.pcvrSynthAuto)) {
        const xrsynth::SynthBlock block =
            (VrDualEye::active() && m_Video != nullptr) ? m_Video->synthBlock() : xrsynth::SynthBlock::None;
        if (block == xrsynth::SynthBlock::None) {
            halfText = "half rate, the frame in between is synthesized";
        }
        else {
            halfText = "half rate, each frame shown twice - no frame synthesis: ";
            why = xrsynth::synthBlockText(block);
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-RATE] host %s div=%d (seq=%u): stream %s%s",
                accepted ? "applied" : "refused", div, seq, div == 2 ? halfText : "full rate", why);
}

void XrContext::resetPcvrRate(float rateHzLaunch)
{
    // §VR-RATE-HZ：先放這一場的更新率、再設重設旗標（frame thread 看到旗標時值已經在）
    m_RateHzArm.store(m_Options.pcvrRateHz ? rateHzLaunch : 0.0f, std::memory_order_relaxed);
    m_RateDiv.store(1, std::memory_order_relaxed);
    m_RateReply.store(0, std::memory_order_relaxed);
    m_RateResetReq.store(true, std::memory_order_release);
    if (m_Video != nullptr) {
        m_Video->setStreamDiv(1);
    }
}

// §VR-SYNTH-DUAL／§VR-SYNTH-SLOTS：frame thread，每個顯示格一次（自動與手動的場次都跑）
void XrContext::pcvrSynthSlot(bool newFrame, uint64_t nowUs, uint32_t periodUs)
{
    if (m_Video == nullptr || !(m_Options.pcvrSynth || m_Options.pcvrSynthAuto)) {
        return;
    }
    const bool dual = VrDualEye::active();
    if (m_SynthGuard.poll(nowUs) && xrsynth::loadGuardActs(dual)) {
        m_Video->setSynthLoadOff(false);
        m_AsyncLog.postf("[VIPLE-VR-SYNTH] load guard: on - trying again after %d s (trips=%u)", m_SynthGuard.retrySec(), m_SynthGuard.trips());
    }
    const xrsynth::SynthBlock block = m_Video->synthBlock();
    // 負擔太重的那一種由 load guard 自己的那兩行說明，這裡不重複印
    if (block != m_SynthBlockLogged && block != xrsynth::SynthBlock::Load) {
        m_SynthBlockLogged = block;
        if (block == xrsynth::SynthBlock::None) {
            m_AsyncLog.postf("[VIPLE-VR-SYNTH] available again (dual=%d)", dual ? 1 : 0);
        }
        else {
            m_AsyncLog.postf("[VIPLE-VR-SYNTH] unavailable in this session: %s (dual=%d)", xrsynth::synthBlockText(block), dual ? 1 : 0);
        }
    }
    // 開場就選「半速並補幀」的場次不經過 SynthGate，原本補不了的一卡一眼場次整場用兩倍高的 swapchain 空跑。
    // 單顯卡不動：失敗之後的配置維持原樣。註：relatch 與等待看的是開場的設定，這裡只換回影像的配置與緩衝
    if (dual && m_Options.pcvrSynth && !m_SynthOffBySession.load(std::memory_order_relaxed) &&
        m_SynthManual.update(!xrsynth::synthAllowed(dual, block), nowUs)) {
        m_Video->setSynthWanted(!m_SynthManual.off());
        m_AsyncLog.postf("[VIPLE-VR-SYNTH] manual: frame synthesis %s (dual=1)%s%s", m_SynthManual.off() ? "off" : "on",
                         m_SynthManual.off() ? ": " : "", m_SynthManual.off() ? xrsynth::synthBlockText(block) : "");
    }
    if (m_ModesOn && !xrsynth::loadGuardActs(dual)) {
        // 更新率階梯的場次：同樣的分項在 [VIPLE-VR-MODE] 那一行，補不補也由它決定。階梯中途停用時視窗從頭起算，
        // 不可以把階梯開著那一整段的時間樣本當成一個 5 秒視窗。
        // §VR-RT-PACE：一卡一眼的場次照常往下走——階梯不看補幀的 GPU 時間，頭盔負擔不起時還是要靠 load guard 關掉
        m_SynthSlots = xrsynth::SlotWindow();
        return;
    }
    const xrsynth::SlotWindow::Ev ev = m_SynthSlots.onSlot(m_Video->synthOn(), newFrame, m_RateSynthShown,
                                                           static_cast<xrsynth::NoSynth>(m_RateNoSynthWhy), periodUs, nowUs);
    if (ev == xrsynth::SlotWindow::Ev::None) {
        return;
    }
    const xrsynth::TimeHist::Summary times = m_Video->takeSynthTimes();
    const uint32_t rightMissing = m_Video->takeSynthRightMissing();
    if (ev != xrsynth::SlotWindow::Ev::Full) {
        m_SynthGuard.onRestart();
        return;  // 剛開始：上一段留下的樣本丟掉
    }
    const xrsynth::SlotWindow::Window& w = m_SynthSlots.last();
    xrrate::SynthLoadGuard::Window lw;
    lw.due = w.due;
    lw.pending = w.why.pending;  // 向量沒到、自己決定不補的（reuse）都不是負擔的問題
    lw.skipped = w.why.skipped;
    lw.samples = times.n;
    lw.typUs = times.p50Us;
    lw.p95Us = times.p95Us;
    lw.periodUs = w.periodUs;
    const bool tripped = m_SynthGuard.onWindow(lw, nowUs);
    m_AsyncLog.postf("[VIPLE-VR-SYNTH] slots 5s: due=%u filled=%u missed pending=%u skipped=%u vectors=%u other=%u reuse=%u | "
                     "synth gpu n=%u p50=%.2f ms p95=%.2f ms period=%.2f ms | dual=%d rightMissing=%u load=%s",
                     w.due, w.filled, w.why.pending, w.why.skipped, w.why.vectors, w.why.other, w.why.reuse, times.n,
                     times.p50Us / 1000.0, times.p95Us / 1000.0, w.periodUs / 1000.0, dual ? 1 : 0, rightMissing,
                     xrrate::SynthLoadGuard::text(m_SynthGuard.verdict()));
    if (tripped) {
        // 單顯卡的場次（舊主機、Linux 主機、手動半速）第一版只印：先看門檻在那些場次準不準，再決定要不要真的關
        const bool acts = xrsynth::loadGuardActs(dual);
        if (acts) {
            m_Video->setSynthLoadOff(true);
        }
        m_AsyncLog.postf("[VIPLE-VR-SYNTH] load guard: %s (%s: late=%u/%u slots, synth gpu typ=%.2f ms p95=%.2f ms, period=%.2f ms, "
                         "retry in %d s, dual=%d)",
                         acts ? "off" : "would turn off", xrrate::SynthLoadGuard::text(m_SynthGuard.verdict()), lw.late(), lw.due,
                         lw.typUs / 1000.0, lw.p95Us / 1000.0, lw.periodUs / 1000.0, m_SynthGuard.retrySec(), dual ? 1 : 0);
    }
}

// §VR-RATE-AUTO：frame thread，每個顯示格一次。newFrame＝這一格顯示的是新影像
void XrContext::pcvrRateSlot(bool newFrame, uint64_t nowUs, uint32_t periodUs, uint32_t hostGapCum)
{
    if (!m_Options.pcvrRateAuto) {
        return;
    }
    // §VR-RATE-QUEST（2026-12-13 決定）：Quest 先不依顯示週期縮放門檻（setSlotThresholdScale 維持 1.0）。
    // 縮小門檻會讓 72 Hz 更容易降速，跟要解決的「72 Hz 誤判降速」方向相反；72／90／120 Hz 實測都沒碰到門檻，
    // 也重現不出誤判。之後有降速的實測證據再決定要不要縮放、往哪個方向。
    if (m_RateResetReq.exchange(false, std::memory_order_acquire)) {
        m_RateAuto = xrrate::AutoRate();
        m_RateDisabledLogged = false;
        m_RateHostCumValid = false;
        m_RateHostEpisode = false;
        // §VR-RATE-HZ：新的一場。階梯等顯示週期穩定後在 pcvrRateHzSlot() 設定
        m_RateHz = xrrate::HzLadder();
        m_RateHzStart = m_RateHzArm.load(std::memory_order_relaxed);
        m_RateHzConfigured = false;
        m_RateHzLastPeriodUs = 0;
        m_RateHzStableSlots = 0;
        m_RateHzOffLogged = 0;
        m_RateHzRuntimePath = false;
        m_RateHzHeld = 0;
        m_RateHzAskUs = 0;
        m_TestPanelPlan.clear();
        m_TestPanelNext = 0;
        m_Modes = xrrate::ModeLadder();
        m_ModesOn = false;
        m_ModesPinned = false;
        m_ModesMvLive = false;
        m_ModesBareBy = xrsynth::BareBy();
        m_RateNoSynthWhy = 0;
        {
            std::lock_guard<std::mutex> lk(m_RateHzMsgMutex);
            m_RateHzMsgN = 0;
            m_RateHzMsgPending.store(0, std::memory_order_relaxed);
        }
        // §VR-SYNTH-AUTO：新的一場從全速、不補幀開始（上一場可能停在自動半速、正在補）
        m_SynthGate = xrrate::SynthGate();
        m_SynthSlots = xrsynth::SlotWindow();
        m_SynthGuard = xrrate::SynthLoadGuard();
        if (m_Video != nullptr) {
            m_Video->setSynthLoadOff(false);
        }
        if (m_Options.pcvrSynthAuto && m_Video != nullptr) {
            m_Video->setSynthWanted(false);
        }
    }
    // §VR-RATE-CAUSE-HOST：這一張新影像與上一張顯示的影像之間 host 少出了幾格（XrVideo 跟著影像發布的累計值相減；
    // 中間有影像被跳過也對得上）。第一張、或累計值倒退（影像路徑重建）時不算
    uint32_t hostSlots = 0;
    if (newFrame) {
        if (m_RateHostCumValid) {
            const uint32_t d = hostGapCum - m_RateHostCum;
            hostSlots = d < 0x40000000u ? d : 0u;
        }
        m_RateHostCum = hostGapCum;
        m_RateHostCumValid = true;
    }
    if (m_Video != nullptr) {
        m_Video->setRatePeriodUs(periodUs);  // 影像 render thread 把 Present 間隔換成格數要用
        // §VR-MODES：自動階梯把面板降到比開場低時，自動緩衝的上限照時間換算——開場更新率的 N 格換成現在的幾格
        // （四捨五入、至少 1：144 Hz 開場的 2 格在 120 Hz 還是 2、90／72 Hz 是 1）。沒有降（或不是自動階梯的場次）＝0，不設限
        int bufCap = 0;
        if (m_Options.pcvrRateHz && m_Options.pcvrBufferAuto && m_RateHzStart > 0.0f && periodUs > 0) {
            const double startUs = 1e6 / static_cast<double>(m_RateHzStart);
            if (static_cast<double>(periodUs) > startUs * 1.05) {
                bufCap = (std::max)(1, static_cast<int>(std::lround(m_Options.pcvrBufferFrames * startUs / static_cast<double>(periodUs))));
            }
        }
        m_Video->setBufferDepthCap(bufCap);
    }
    const uint32_t reply = m_RateReply.exchange(0, std::memory_order_acquire);
    if (reply & 0x80000000u) {
        const uint16_t replySeq = static_cast<uint16_t>(reply & 0xffffu);
        const int replyDiv = static_cast<int>((reply >> 16) & 0xffu);
        const bool replyAccepted = (reply & 0x01000000u) != 0;
        const bool wasPendingDown = m_RateAuto.pending() && m_RateAuto.div() == 1;
        const bool wasHalf = m_RateAuto.div() == 2;
        m_RateAuto.onApplied(replyDiv, replyAccepted, nowUs, replySeq);
        if (m_ModesOn) {
            if (replyAccepted && replyDiv == 1 && replySeq == 0 && !wasPendingDown && wasHalf) {
                m_Modes.onActual(m_RateHz.hostHz(), 1, false, nowUs);
                m_Modes.onHostRateReset(nowUs);
            }
            else if (replyAccepted && replyDiv == 1 && wasPendingDown) {
                m_Modes.onDivIgnored(nowUs);
            }
        }
    }
    // §VR-SYNTH-AUTO：半速的那一段補出中間那一格，升回全速就停（規則與遲滯在 xrrate::SynthGate）。看的是 host 實際套用的
    // 分頻（m_RateDiv，onPcvrRateApplied 設），不是判斷器想要的。
    // §VR-SYNTH-DUAL：一卡一眼的場次有整場的原因不能補時不開（原因消失再開）。單顯卡照舊只看分頻：補不了的時候
    // XrVideo::applySynthMode 自己不換配置
    // 只在這裡（frame thread）改要求：這一格後面的 relatch／等待判斷讀到的 pcvrSynthNow() 就已經是新的
    if (m_Options.pcvrSynthAuto && m_Video != nullptr) {
        const int appliedDiv = m_RateDiv.load(std::memory_order_relaxed);
        const bool allowed = xrsynth::synthAllowed(VrDualEye::active(), m_Video->synthBlock());
        if (m_SynthGate.update(allowed, appliedDiv, nowUs)) {
            m_Video->setSynthWanted(m_SynthGate.on());
            m_AsyncLog.postf("[VIPLE-VR-SYNTH] auto: frame synthesis %s (stream div=%d, dual=%d; on %u / off %u this session)",
                             m_SynthGate.on() ? "on - the stream is at half rate"
                             : appliedDiv >= 2 ? "off - the stream stays at half rate"
                                               : "off - the stream is back at full rate",
                             appliedDiv, VrDualEye::active() ? 1 : 0, m_SynthGate.ons(), m_SynthGate.offs());
        }
    }
    // §VR-RATE-CAUSE：沒有新影像的這一格，是影格還沒到（網路），還是到了卻卡在頭盔端：
    //   解碼器裡有一張已經收齊超過兩個顯示格還沒解出（正常解碼約 5～6 ms），或
    //   解出來交給影像 render thread 之後超過一個顯示格還沒發布（正常轉換約 2～3 ms）
    // 11-09 每眼 2304：host 量到送達頭盔的時間（p95 約 9 ms）和 2016 一樣、解碼平均也一樣，跳格卡在解出之後
    bool headsetLate = false;
    if (!newFrame && periodUs > 0) {
        const uint64_t oldest = VrDecodeTiming::oldestPending();
        const uint64_t now = LiGetMicroseconds();
        headsetLate = oldest != 0 && now > oldest && now - oldest > 2ull * periodUs;
        if (!headsetLate && m_Video != nullptr) {
            headsetLate = m_Video->waitingAgeUs() > periodUs;
        }
    }
    // §VR-REPAIR-WAN：這一張新影像是被補包拖晚、剛放行的（放行到顯示約 20～30 ms）→ 它前面那段重複是等補包，不是斷流
    const bool repairReleased = newFrame && LiGetVrRepairQuietMs() < 50u;
    // §VR-MODES：正在補幀（自動半速的那一段）、這一格不是新影像、也沒有補出來的影像可顯示（這一張沒補成、或補幀運算
    // 趕不上）＝同一張真的影像再顯示一格。補出來的那一格多停一格（影像晚一格到）不算在這裡
    const bool bare = !newFrame && m_SynthGate.on() && !m_RateSynthShown;
    // §VR-SWAP-REUSE 自己決定不補的那一格不算進判斷（2.0.437；理由見 xrsynth::bareJudged），另外記在 Window::bareReuse
    const bool bareCounts = bare && xrsynth::bareJudged(static_cast<xrsynth::NoSynth>(m_RateNoSynthWhy));
    if (bare) {
        // 分原因給 [VIPLE-VR-MODE] 每 10 秒那一行用；判斷看 Window::bareRep（reuse 以外的都算，不再細分）。這裡每一格
        // 都數，長停頓裡 bareRep 只數前幾格，所以兩個數字不會完全相同
        m_ModesBareBy.add(static_cast<xrsynth::NoSynth>(m_RateNoSynthWhy));
    }
    // §VR-RATE-GAMEHALF：這一場補幀在半速時可不可用（自動場次才會走到這裡，pcvrRateAuto 在上面擋）：
    // 補幀設定是自動（pcvrSynthAuto）、雙卡整場補不了時不成立（和模式表的 Caps.synth 同一條 synthInLadder）、
    // 面板沒有切換中。模式表接手的場次裡 AutoRate 自己不做決定，這個旗標只給沒有模式表的那一條路（舊 host、
    // 更新率階梯停用）用；模式表那一邊用表上有沒有半速＋補幀那一列判斷，同一場不會兩邊同時決定
#ifdef HAVE_XR_VIDEO
    const bool gameHalfSynth = m_Options.pcvrSynthAuto &&
                               (m_Video == nullptr || xrsynth::synthInLadder(VrDualEye::active(), m_Video->synthBlock())) &&
                               m_RateHz.state() == xrrate::HzLadder::State::Idle;
#else
    const bool gameHalfSynth = false;
#endif
    m_RateAuto.setGameHalfSynth(gameHalfSynth);
    m_RateAuto.onSlot(newFrame, nowUs, headsetLate, repairReleased, hostSlots, bareCounts, bare && !bareCounts);
    // §VR-RATE-CAUSE-HOST：host 持續沒出畫格的那一段，開始與結束各印一行（不降半速，只記錄）。
    // 開始：最近 15 秒 host 的格數達到降速門檻、而且佔預期外重複的七成以上；結束：降到門檻的一半以下（遲滯）
    if (newFrame) {
        const uint32_t host15 = m_RateAuto.recentHostSum(3);
        const uint32_t other15 = m_RateAuto.recentSum(3);
        if (!m_RateHostEpisode && host15 >= m_RateAuto.downSumThreshold() &&
            static_cast<double>(host15) >= xrrate::AutoRate::kHeadsetShare * static_cast<double>(host15 + other15)) {
            m_RateHostEpisode = true;
            m_AsyncLog.postf("[VIPLE-VR-RATE] host is not producing frames (lateHost %u slots in 15 s, network+headset %u): "
                             "not counted as network trouble, rate stays at div=%d",
                             host15, other15, m_RateAuto.div());
        }
        else if (m_RateHostEpisode && m_RateAuto.hostHistoryReady(3) && host15 < m_RateAuto.downSumThreshold() / 2) {
            // §REVIEW-1120 第三輪 C48：換分頻會清掉歷史視窗，那時的 0 是「還沒有資料」，要等 3 個新視窗才判斷結束
            m_RateHostEpisode = false;
            m_AsyncLog.postf("[VIPLE-VR-RATE] host is producing frames again (lateHost %u slots in 15 s, total %llu)", host15,
                             static_cast<unsigned long long>(m_RateAuto.totalHostSlots()));
        }
    }
    // §VR-RATE-HZ：還有更低的面板更新率可以降時，「該降半速」的決定在這裡被接手（那一筆不送）
    pcvrRateHzSlot(nowUs, periodUs);
    const xrrate::AutoRate::Request r = m_RateAuto.poll(nowUs);
    if (r.div != 0) {
        VIPLE_VR_TLV_RATE req{};
        req.div = static_cast<uint8_t>(r.div);
        req.reason = r.reason == xrrate::AutoRate::Reason::Up ? VIPLE_VR_RATE_REASON_AUTO_UP : VIPLE_VR_RATE_REASON_AUTO_DOWN;
        req.seq = m_RateAuto.seq();
        uint8_t tlv[2 + sizeof(req)];
        tlv[0] = VIPLE_VR_C2S_RATE;
        tlv[1] = sizeof(req);
        memcpy(tlv + 2, &req, sizeof(req));
        const int rc = LiSendVrMessage(tlv, sizeof(tlv), true);
        const char* why = m_ModesOn ? "mode table, see [VIPLE-VR-MODE]"
                        : r.reason == xrrate::AutoRate::Reason::Up ? "network stable, trying full rate"
                        : r.reason == xrrate::AutoRate::Reason::ProbeFail ? "full rate did not hold, back to half"
                        // 數的是「影像到了、但趕不上自己那一格顯示」，解碼之後卡住也算（12-04：量測場次存圖就被算進來）
                        : r.reason == xrrate::AutoRate::Reason::HeadsetDown ? "headset cannot keep up (frames arrive but are shown late)"
                        // §VR-RATE-GAMEHALF：送給 host 的 reason 欄位照舊是 AUTO_DOWN（host 的 rate_guard 只看這一值，
                        // 遊戲畫面正常時不會被忽略；讀取畫面／等待畫面期間被忽略是既有行為，client 收到維持全速的回覆後重設視窗）
                        : r.reason == xrrate::AutoRate::Reason::GameHalf ? "the game itself is running at half the panel rate (stable new frames at 42-58% for 10 s, mostly 2 slots apart), synthesizing the missing slots"
                        : r.reason == xrrate::AutoRate::Reason::GameHalfProbeFail ? "full rate is still at half the panel rate, back to half with synthesis (retry waits longer each time)"
                                                                            : "network unstable";
        // §PERF-1113（A33）：pcvrRateSlot 在 frame thread 每個顯示格都跑；這一行交給 log 執行緒印
        m_AsyncLog.postf(
                    "[VIPLE-VR-RATE] request div=%d seq=%u%s (%s): short repeats last 15 s=%u (headset %u), last 5 s=%u stalls=%u lateHost=%u (15 s, not counted); next try after %llu s%s",
                    r.div, req.seq, r.retry ? " (resend)" : "", why, m_RateAuto.recentSum(3), m_RateAuto.recentHeadsetSum(3),
                    m_RateAuto.lastWindow().shortRep,
                    m_RateAuto.lastWindow().stalls, m_RateAuto.recentHostSum(3),
                    static_cast<unsigned long long>(m_RateAuto.upDwellAfter(r.reason) / 1000000ull),
                    rc == 0 ? "" : " - send failed");
    }
    if (!m_RateAuto.disabled() && m_RateDisabledLogged) {
        m_RateDisabledLogged = false;
        m_AsyncLog.postf("[VIPLE-VR-RATE] the host answered after all (stream div=%d) - automatic frame rate is back on", m_RateAuto.div());
    }
    if (m_RateAuto.disabled() && !m_RateDisabledLogged) {
        m_RateDisabledLogged = true;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-RATE] host did not answer the rate request - automatic frame rate is off for this session (host too old?)");
    }
}

// ── §VR-RATE-HZ（2026-12-05）：自動降頭盔面板的更新率（規則在 xrratehz.h 的 HzLadder）────────────────────────
namespace {
const char* rateHzReasonName(xrrate::HzLadder::Reason r)
{
    switch (r) {
        case xrrate::HzLadder::Reason::Query: return "query";
        case xrrate::HzLadder::Reason::QualityDown: return "picture quality too low at this frame rate";
        case xrrate::HzLadder::Reason::Up: return "picture quality has headroom, trying a higher rate";
        case xrrate::HzLadder::Reason::Follow: return "panel refresh rate was changed on the headset";
        case xrrate::HzLadder::Reason::Revert: return "change did not go through, going back";
        case xrrate::HzLadder::Reason::RepeatDown: return "repeated frames (network unstable or headset cannot keep up)";
        case xrrate::HzLadder::Reason::FloorDown: return "repeated frames at the lowest step: back to the session rate, then half rate";
        case xrrate::HzLadder::Reason::Test: return "dev schedule";
    }
    return "?";
}

// host 只認得 VipleVr.h 的那幾個原因（只用來印 log）：新的兩個對到最接近的
uint8_t rateHzWireReason(xrrate::HzLadder::Reason r)
{
    switch (r) {
        case xrrate::HzLadder::Reason::FloorDown: return VIPLE_VR_HZ_REASON_REPEAT_DOWN;
        case xrrate::HzLadder::Reason::Test: return VIPLE_VR_HZ_REASON_FOLLOW;
        default: return static_cast<uint8_t>(r);
    }
}

const char* rateHzStateName(xrrate::HzLadder::State s)
{
    switch (s) {
        case xrrate::HzLadder::State::Idle: return "idle";
        case xrrate::HzLadder::State::PanelPending: return "waiting-panel";
        case xrrate::HzLadder::State::HostPending: return "waiting-host";
        case xrrate::HzLadder::State::Reverting: return "reverting";
    }
    return "?";
}
}  // namespace

// 任何執行緒：host 的 S2C_HZ。frame thread 沒在收（還沒有影像）時只留最近幾則
void XrContext::onPcvrHzStatus(uint16_t hzX10, uint16_t seq, uint8_t result, uint8_t flags, uint8_t div, uint16_t qpX10,
                               uint32_t targetKbps)
{
    std::lock_guard<std::mutex> lk(m_RateHzMsgMutex);
    const uint32_t cap = static_cast<uint32_t>(sizeof(m_RateHzMsgs) / sizeof(m_RateHzMsgs[0]));
    if (m_RateHzMsgN >= cap) {
        // 滿了：丟掉最舊的「每秒狀態」，回覆（result≠0）留著；全是回覆時丟最舊的那一則
        uint32_t drop = 0;
        for (uint32_t i = 0; i < m_RateHzMsgN; ++i) {
            if (m_RateHzMsgs[i].result == VIPLE_VR_HZ_RESULT_STATUS) {
                drop = i;
                break;
            }
        }
        for (uint32_t i = drop; i + 1 < m_RateHzMsgN; ++i) {
            m_RateHzMsgs[i] = m_RateHzMsgs[i + 1];
        }
        --m_RateHzMsgN;
    }
    RateHzMsg& m = m_RateHzMsgs[m_RateHzMsgN++];
    m.hzX10 = hzX10;
    m.seq = seq;
    m.result = result;
    m.flags = flags;
    m.div = div;
    m.qpX10 = qpX10;
    m.targetKbps = targetKbps;
    m_RateHzMsgPending.store(m_RateHzMsgN, std::memory_order_release);
}

bool XrContext::pcvrRequestPanelHz(float hz, const char* why, xrrate::HzLadder::PanelPath path)
{
    if (path == xrrate::HzLadder::PanelPath::Settings) {
        // §VR-RATE-HZ-SETTING：改 SteamVR 的每個程式設定（自己的執行緒執行，結果在 pcvrRateHzSlot 收）。合成器幾秒後才換面板
        m_PanelSetting.request(hz, ++m_PanelSettingTicket);
        m_AsyncLog.postf("[VIPLE-VR-HZ] panel: setting this app's preferred refresh rate in SteamVR to %.1f Hz (%s); "
                         "the compositor switches the panel a few seconds later (ticket %u)",
                         static_cast<double>(hz), why, m_PanelSettingTicket);
        return true;
    }
    XrResult rr = XR_ERROR_FUNCTION_UNSUPPORTED;
    if (m_HasRefreshRate) {
        auto pfnReq = xrProc<PFN_xrRequestDisplayRefreshRateFB>(m_Instance, "xrRequestDisplayRefreshRateFB");
        if (pfnReq) {
            rr = pfnReq(m_Session, hz);
        }
    }
    const bool ok = XR_SUCCEEDED(rr);
    if (ok) {
        // 面板不在開場的值上：結束時要換回去（shutdown()）
        // §REVIEW-1215 SV-R072：不修——shutdown() 在這個要求送出之後、這一行之前取走還原值時，新的還原值沒有人送，面板留在
        // 降過的更新率（到下一個程式自己要求為止）。要修得改「先寫還原值再送要求」並在送之前再查 m_ShutdownStarted，兩邊的
        // 要求到 runtime 的先後、runtime 怎麼處理連續兩個要求要在頭盔上確認；時間窗只有切換那一格，沒有機器
        m_RateHzRestore.store(xrrate::HzLadder::sameHz(hz, m_RateHzStart) ? 0.0f : m_RateHzStart, std::memory_order_release);
    }
    m_AsyncLog.postf("[VIPLE-VR-HZ] panel: asked the headset runtime for %.1f Hz (%s): %s%s", static_cast<double>(hz), why,
                     qUtf8Printable(xrResultStr(m_Instance, rr)),
                     m_HasRefreshRate ? "" : " (runtime has no XR_FB_display_refresh_rate)");
    return ok;
}

void XrContext::pcvrRateHzSlot(uint64_t nowUs, uint32_t periodUs)
{
    // 一幀兩張影像（§VR-DUAL-EYE）的場次 2026-12-20 起也用：host 的 runtime 會跟著換（§VR-RT-PACE）。能不能換看 hostCanSwitch
    // 結束中（shutdown 已經把面板的設定還原）不再判斷、不再切換
    if (!(m_RateHzStart > 0.0f) || m_ShutdownStarted.load(std::memory_order_acquire)) {
        return;
    }
    // 面板現在的更新率：predictedDisplayPeriod 連續 20 格不變（±1%）才算數（切換的那幾格週期會跳）
    if (periodUs > 0) {
        const uint32_t last = m_RateHzLastPeriodUs;
        const uint32_t d = periodUs > last ? periodUs - last : last - periodUs;
        m_RateHzStableSlots = (last > 0 && d * 100u <= last) ? m_RateHzStableSlots + 1 : 0;
        m_RateHzLastPeriodUs = periodUs;
    }
    const float panelHz = (periodUs > 0 && m_RateHzStableSlots >= 20) ? 1e6f / static_cast<float>(periodUs) : 0.0f;

    if (!m_RateHzConfigured) {
        if (!(panelHz > 0.0f)) {
            return;
        }
        // runtime 列舉的更新率。Steam Frame 的 SteamVR 只列目前的那一個（2026-10-02 實測），那時階梯用面板的標準值、
        // 第一次要求被拒絕就整場停用
        float rates[16] = {};
        uint32_t n = 0;
        if (m_HasRefreshRate) {
            auto pfnEnum = xrProc<PFN_xrEnumerateDisplayRefreshRatesFB>(m_Instance, "xrEnumerateDisplayRefreshRatesFB");
            if (!pfnEnum || XR_FAILED(pfnEnum(m_Session, 16, &n, rates)) || n > 16) {
                n = 0;
            }
        }
        // dev 的時間表（格式在 commandlineparser.cpp 驗過）
        m_TestPanelPlan.clear();
        m_TestPanelNext = 0;
        m_TestPanelStartUs = nowUs;
        for (const QString& item : m_Options.pcvrTestPanelHz.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QStringList kv = item.split(QLatin1Char('@'));
            if (kv.size() == 2) {
                const bool halfStep = kv[0].endsWith(QLatin1Char('s'));
                m_TestPanelPlan.push_back(TestPanelStep {kv[1].toDouble(),
                                                         kv[0] == QLatin1String("floor") ? 0.0f
                                                         : (halfStep ? kv[0].left(kv[0].size() - 1).toFloat() : kv[0].toFloat()),
                                                         halfStep});
            }
        }
        std::sort(m_TestPanelPlan.begin(), m_TestPanelPlan.end(),
                  [](const TestPanelStep& x, const TestPanelStep& y) { return x.atSec < y.atSec; });
        // §VR-RATE-HZ-SETTING：第二條面板途徑（SteamVR 的每個程式設定）可不可用；只查檔案與環境變數。
        // 2026-12-07 起只給 dev 時間表（--vr-test-panel-hz）用、一般場次不啟用：SteamVR 合成器幾次被看門狗中止
        // （InitCVPOpticalFlow）都發生在這條途徑換面板之後，使用者決定這條途徑不釋出
        std::string settingWhy = "only with the dev schedule (--vr-test-panel-hz)";
        const bool settingPath = !m_TestPanelPlan.empty() && m_PanelSetting.probe(panelHz, &settingWhy);
        // §VR-MODES：什麼時候換、換到哪裡由模式表決定（下面 m_Modes）；HzLadder 一律 manual，只負責查詢與執行切換
        m_RateHz.configure(rates, static_cast<int>(n), m_RateHzStart, nowUs, settingPath, true);
        m_RateHz.onPanel(panelHz, nowUs);
        m_RateHzConfigured = true;
        m_RateHzLogUs = nowUs;
        m_AsyncLog.postf("[VIPLE-VR-HZ] panel paths: runtime request %s; SteamVR per-app setting %s (%s); first choice: %s%s",
                         m_HasRefreshRate ? "present" : "absent", settingPath ? "available" : "not available", settingWhy.c_str(),
                         m_RateHz.panelPath() == xrrate::HzLadder::PanelPath::Settings ? "setting" : "runtime",
                         m_TestPanelPlan.empty() ? "; decisions come from the mode table ([VIPLE-VR-MODE])"
                                                 : qUtf8Printable(QString("; dev schedule with %1 step(s) - automatic decisions are off")
                                                                           .arg(m_TestPanelPlan.size())));
        char rungs[96] = "";
        char listed[160] = "";
        size_t ro = 0, lo = 0;
        for (int i = 0; i < m_RateHz.rungCount() && ro + 8 < sizeof(rungs); ++i) {
            ro += static_cast<size_t>(std::snprintf(rungs + ro, sizeof(rungs) - ro, "%s%.0f", i ? "," : "", static_cast<double>(m_RateHz.rung(i))));
        }
        for (uint32_t i = 0; i < n && lo + 8 < sizeof(listed); ++i) {
            lo += static_cast<size_t>(std::snprintf(listed + lo, sizeof(listed) - lo, "%s%.1f", i ? "," : "", static_cast<double>(rates[i])));
        }
        m_AsyncLog.postf("[VIPLE-VR-HZ] refresh-rate ladder armed: session %.1f Hz, panel measured %.1f Hz, steps=[%s] Hz "
                         "(runtime lists [%s]%s)",
                         static_cast<double>(m_RateHzStart), static_cast<double>(panelHz), rungs, listed,
                         n <= 1 ? " - only the current rate, so the standard panel rates are assumed" : "");
    }

    // §VR-RATE-HZ-SETTING：設定途徑的結果（另一條執行緒寫的）。寫不進去＝這一次面板不會換
    {
        xrrate::PanelSetting::Result pr;
        if (m_PanelSetting.takeResult(&pr)) {
            m_AsyncLog.postf("[VIPLE-VR-HZ] panel: SteamVR setting write %s for %.1f Hz in %d ms (ticket %u, reads back %.1f; value before "
                             "this session %.1f Hz, restored when the session ends)",
                             pr.ok ? "ok" : "FAILED", static_cast<double>(pr.hz), pr.tookMs, pr.ticket, pr.readBack,
                             m_PanelSetting.originalHz());
            if (!pr.ok && pr.ticket == m_PanelSettingTicket) {
                m_RateHz.onPanelRequestResult(false, nowUs);
            }
        }
    }

    // host 的回覆與每秒的狀態
    if (m_RateHzMsgPending.load(std::memory_order_acquire) != 0) {
        RateHzMsg msgs[16];
        uint32_t count = 0;
        {
            std::lock_guard<std::mutex> lk(m_RateHzMsgMutex);
            count = m_RateHzMsgN;
            for (uint32_t i = 0; i < count; ++i) {
                msgs[i] = m_RateHzMsgs[i];
            }
            m_RateHzMsgN = 0;
            m_RateHzMsgPending.store(0, std::memory_order_relaxed);
        }
        for (uint32_t i = 0; i < count; ++i) {
            const RateHzMsg& m = msgs[i];
            const bool runtimePath = (m.flags & VIPLE_VR_HZ_F_RUNTIME) != 0;
            const bool capable = xrrate::hostCanSwitch((m.flags & VIPLE_VR_HZ_F_CAPABLE) != 0, runtimePath, VrDualEye::active());
            m_RateHzRuntimePath = runtimePath;
            const float hostHz = static_cast<float>(m.hzX10) / 10.0f;
            if (m.result == VIPLE_VR_HZ_RESULT_STATUS) {
                m_RateHz.onHostStatus(hostHz, capable, m.qpX10, nowUs);
                if (capable && runtimePath && m_RateHz.hostBecameCapable(nowUs)) {
                    m_RateHzOffLogged &= ~1u;  // 之後若又停用，原因要再說一次
                    m_AsyncLog.postf("[VIPLE-VR-HZ] the game is now connected to the host's OpenXR runtime: the host can change the "
                                     "refresh rate mid-session (dual=%d)", VrDualEye::active() ? 1 : 0);
                }
                m_RateHzTargetKbps = m.targetKbps;
                m_Modes.onQp(m.qpX10, nowUs);
                m_ModesMvLive = (m.flags & VIPLE_VR_HZ_F_MV_LIVE) != 0;
            }
            else {
                const bool applied = m.result == VIPLE_VR_HZ_RESULT_APPLIED;
                m_RateHz.onHostReply(m.seq, applied, hostHz, capable, nowUs);
                m_AsyncLog.postf("[VIPLE-VR-HZ] host %s seq=%u: host stream %.1f Hz div=%u, can change mid-session=%d",
                                 applied ? "applied" : "refused", m.seq, static_cast<double>(hostHz), m.div, capable ? 1 : 0);
            }
        }
    }

    if (panelHz > 0.0f) {
        m_RateHz.onPanel(panelHz, nowUs);
    }
    // 顯示端平不平靜：AutoRate 最近一個視窗（5 秒）的預期外重複不超過它升回全速的門檻、沒有斷流
    const xrrate::Window& w = m_RateAuto.lastWindow();
    m_RateHz.setStreamState(m_RateDiv.load(std::memory_order_relaxed), w.shortRep <= xrrate::AutoRate::kUpMax && w.stalls == 0);

    // §VR-MODES：模式表。host 回了查詢、而且可以中途換更新率之後接手（舊 host、遊戲還沒接上 runtime 時不會走到這裡：
    // HzLadder 停用，AutoRate 照原本的規則自己全速 ↔ 半速）
    const int appliedDiv = m_RateDiv.load(std::memory_order_relaxed);
    if (m_RateHz.queried() && !m_RateHz.disabled()) {
        xrrate::ModeLadder::Caps caps;
        caps.startHz = m_RateHzStart;
        caps.nRungs = (std::min)(m_RateHz.rungCount(), static_cast<int>(xrrate::ModeLadder::kMaxRungs));
        for (int i = 0; i < caps.nRungs; ++i) {
            caps.rungs[static_cast<size_t>(i)] = m_RateHz.rung(i);
        }
        caps.panelSwitch = m_RateHz.usable() && !m_ModesPinned;
        caps.fixedHz = m_RateHz.hostHz();
        caps.synth = m_Options.pcvrSynthAuto &&
                     (m_Video == nullptr || xrsynth::synthInLadder(VrDualEye::active(), m_Video->synthBlock()));
        caps.half = !m_RateAuto.disabled() && !m_RateAuto.downRefused();
        caps.synthLow = m_ModesMvLive;
        bool listModes = false;
        // 先給實際的狀態（能力變了要重建時，以實際的更新率與分頻為準）
        m_Modes.onActual(m_RateHz.hostHz(), appliedDiv, m_RateHz.state() != xrrate::HzLadder::State::Idle || m_RateAuto.pending(), nowUs);
        if (!m_ModesOn) {
            m_ModesOn = true;
            m_ModesLogUs = nowUs;
            m_Modes.configure(caps, m_RateHz.hostHz(), appliedDiv, nowUs, !m_TestPanelPlan.empty());
            m_RateAuto.setExternal(true);
            listModes = true;
        }
        else if (m_RateHz.state() == xrrate::HzLadder::State::Idle || !caps.panelSwitch) {
            // 切換中 fixedHz 還在變；能力少了（面板換不了、host 拒絕）隨時重建
            listModes = m_Modes.setCaps(caps, nowUs);
        }
        if (listModes) {
            char chain[200];
            m_Modes.describe(chain, sizeof(chain));
            m_AsyncLog.postf("[VIPLE-VR-MODE] modes for this session (best first): %s | session %.1f Hz, panel can switch=%d, "
                             "frame synthesis=%d, host half rate=%d, host vectors follow the refresh rate=%d, dual=%d%s",
                             chain, static_cast<double>(m_RateHzStart), caps.panelSwitch ? 1 : 0, caps.synth ? 1 : 0, caps.half ? 1 : 0,
                             caps.synthLow ? 1 : 0, VrDualEye::active() ? 1 : 0, m_Modes.manual() ? "; dev schedule - automatic decisions are off" : "");
        }
        xrrate::Window win;
        if (m_RateAuto.takeWindow(&win)) {
            m_Modes.onWindow(win, nowUs);
        }
        // dev 的時間表：到點就切（上一步還沒做完就等它做完）
        if (m_TestPanelNext < m_TestPanelPlan.size() && !m_Modes.inFlight() &&
            static_cast<double>(nowUs - m_TestPanelStartUs) / 1e6 >= m_TestPanelPlan[m_TestPanelNext].atSec) {
            const TestPanelStep step = m_TestPanelPlan[m_TestPanelNext];
            const float hz = step.hz > 0.0f ? step.hz : m_RateHzStart;
            const int div = (step.half || step.hz <= 0.0f) ? 2 : 1;
            const bool began = m_Modes.forceTarget(hz, div, nowUs);
            ++m_TestPanelNext;
            m_AsyncLog.postf("[VIPLE-VR-MODE] dev schedule step %zu/%zu at %.0f s: %.0f Hz div=%d -> %s (host %.1f Hz, panel %.1f Hz, div=%d)",
                             m_TestPanelNext, m_TestPanelPlan.size(), step.atSec, static_cast<double>(hz), div,
                             began ? "started" : "skipped (already there)", static_cast<double>(m_RateHz.hostHz()),
                             static_cast<double>(m_RateHz.panelHz()), appliedDiv);
        }
        const xrrate::ModeLadder::Step st = m_Modes.poll(nowUs);
        if (st.kind == xrrate::ModeLadder::Step::Kind::Hz) {
            // QualityBack（畫質往下沒有用、回原模式）在 [VIPLE-VR-HZ] 那幾行會寫成「trying a higher rate」：HzLadder 與
            // host 只認得這幾個原因；真正的原因看同一刻的 [VIPLE-VR-MODE]
            const xrrate::HzLadder::Reason why =
                st.cause == xrrate::ModeLadder::Cause::Dev ? xrrate::HzLadder::Reason::Test
                : !st.down ? xrrate::HzLadder::Reason::Up
                : st.cause == xrrate::ModeLadder::Cause::Quality ? xrrate::HzLadder::Reason::QualityDown
                                                                 : xrrate::HzLadder::Reason::RepeatDown;
            const bool began = m_RateHz.modeSwitch(st.hz, nowUs, why);
            m_AsyncLog.postf("[VIPLE-VR-MODE] step: refresh rate %.1f -> %.1f Hz at div=%d (towards %s)%s", static_cast<double>(m_RateHz.hostHz()),
                             static_cast<double>(st.hz), appliedDiv, xrrate::ModeLadder::name(m_Modes.target()).s,
                             began ? "" : " - not started (busy or not possible); will retry");
        }
        else if (st.kind == xrrate::ModeLadder::Step::Kind::Div) {
            const bool queued = st.div == 2 ? m_RateAuto.forceDown(false) : m_RateAuto.forceUp();
            m_AsyncLog.postf("[VIPLE-VR-MODE] step: stream divider %d -> %d at %.1f Hz (towards %s)%s", appliedDiv, st.div,
                             static_cast<double>(m_RateHz.hostHz()), xrrate::ModeLadder::name(m_Modes.target()).s,
                             queued ? "" : " - not queued (busy or refused); will retry");
        }
        while (const char* msg = m_Modes.takeMsg()) {
            m_AsyncLog.postf("[VIPLE-VR-MODE] %s", msg);
        }
        if (nowUs - m_ModesLogUs >= 10000000ull) {
            m_ModesLogUs = nowUs;
            // win5s＝AutoRate 最近一個 5 秒視窗：rep＝預期外的重複格（1:1 的模式看這個）、holds＝一張影像多停 ≥4 格的段數、
            // bare＝沒有補幀可顯示的格（補幀的模式看後兩個）
            const xrrate::Window& w5 = m_RateAuto.lastWindow();
            // bareBy＝最近 10 秒沒有補幀可顯示的格，分原因：vectors＝host 的協力向量沒到（這一張的、或前一張的所以沒得核對）、
            // pending＝補幀那一批還沒做完、skipped＝下一張已經在等所以這一張決定不補（§VR-SYNTH-BUSY）、other＝其餘。
            // 行尾的 reuse＝§VR-SWAP-REUSE 自己決定不補的格（2.0.436 以前算在 skipped 裡）：不進模式表的判斷，win5s 的
            // bare 與往下／試升那幾行的數字都不含它；bareReuse5s＝最近一個 5 秒視窗裡的那一種（和 win5s bare 同一個算法）。
            // 新欄位一律加在行尾（既有的解析工具照欄位名稱找）
            const xrsynth::BareBy by = m_ModesBareBy;
            m_ModesBareBy = xrsynth::BareBy();
            m_AsyncLog.postf("[VIPLE-VR-MODE] 10s mode=%s (%d of %d)%s actual=%.1f Hz div=%d qp5s=%.1f win5s rep=%u holds=%u bare=%u stalls=%u | "
                             "downs=%u ups=%u probeFails=%u "
                             "bottomHolds=%u panelSwitches=%u cheapSwitches=%u stepFails=%u lastSwitch=%u ms probing=%d | "
                             "bareBy10s vectors=%u pending=%u skipped=%u other=%u | panelSkips=%u qualityDown=%s qualityReverts=%u | "
                             "reuse=%u bareReuse5s=%u",
                             xrrate::ModeLadder::name(m_Modes.target()).s, m_Modes.index() + 1, m_Modes.count(),
                             m_Modes.inFlight() ? " (switching)" : "", static_cast<double>(m_RateHz.hostHz()), appliedDiv,
                             m_Modes.lastWindowQpX10() / 10.0, w5.shortRep, w5.holds, w5.bareRep, w5.stalls, m_Modes.downs(), m_Modes.ups(), m_Modes.probeFails(), m_Modes.bottomHolds(),
                             m_Modes.panelSwitches(), m_Modes.cheapSwitches(), m_Modes.stepFails(), m_Modes.lastSwitchMs(),
                             m_Modes.probing(nowUs) ? 1 : 0, by.vectors, by.pending, by.skipped, by.other, m_Modes.panelSkips(),
                             m_Modes.qualityDownOff() ? "off" : (m_Modes.qualityCheckPending() ? "checking" : "on"),
                             m_Modes.qualityReverts(), by.reuse, w5.bareReuse);
        }
    }
    else if (m_ModesOn) {
        // host 之後才被判定不支援（不會發生在查詢完成之後；保險）：交還給 AutoRate
        m_ModesOn = false;
        m_RateAuto.setExternal(false);
    }
    if (!m_ModesOn && m_RateHz.holdsDown()) {
        // 模式表還沒接手的那幾秒：AutoRate 自己判的「該降半速」不送（接手之後 AutoRate 不再自己判，排著的是模式表
        // 指定的分頻，不可以取走——12-05 第一次頭盔場次就是被這裡取走，分頻一直換不成）
        if (m_RateAuto.takeDownDecision() != xrrate::AutoRate::Reason::None) {
            ++m_RateHzHeld;
        }
    }

    const uint32_t panelFailsBefore = m_RateHz.panelFails();
    const uint32_t hostRefusalsBefore = m_RateHz.hostRefusals();
    const xrrate::HzLadder::Action a = m_RateHz.poll(nowUs);
    if (a.kind == xrrate::HzLadder::Action::Kind::SendHost) {
        VIPLE_VR_TLV_HZ req{};
        req.hzX10 = static_cast<uint16_t>(std::lround(static_cast<double>(a.hz) * 10.0));
        req.reason = rateHzWireReason(a.reason);
        req.seq = a.seq;
        uint8_t tlv[2 + sizeof(req)];
        tlv[0] = VIPLE_VR_C2S_HZ;
        tlv[1] = sizeof(req);
        memcpy(tlv + 2, &req, sizeof(req));
        const int rc = LiSendVrMessage(tlv, sizeof(tlv), true);
        if (a.reason == xrrate::HzLadder::Reason::Query) {
            m_AsyncLog.postf("[VIPLE-VR-HZ] asking the host whether it can change the refresh rate mid-session (seq=%u%s)%s", a.seq,
                             a.retry ? ", resend" : "", rc == 0 ? "" : " - send failed");
        }
        else {
            // 面板換好了（或本來就是這個值）：要 host 的 SteamVR 與串流跟上
            // 「跟上面板」不是我們要求面板換的，沒有切換時間可以報
            const bool timed = m_RateHzAskUs != 0 && nowUs > m_RateHzAskUs && a.reason != xrrate::HzLadder::Reason::Follow;
            const unsigned long long panelMs = timed ? (nowUs - m_RateHzAskUs) / 1000ull : 0ull;
            m_AsyncLog.postf("[VIPLE-VR-HZ] request host %.1f Hz seq=%u%s (%s): panel is at %.1f Hz%s%s", static_cast<double>(a.hz), a.seq,
                             a.retry ? " (resend)" : "", rateHzReasonName(a.reason), static_cast<double>(m_RateHz.panelHz()),
                             timed ? qUtf8Printable(QString(" (panel took %1 ms to settle)").arg(panelMs)) : "",
                             rc == 0 ? "" : " - send failed");
        }
    }
    else if (a.kind == xrrate::HzLadder::Action::Kind::RequestPanel) {
        if (a.reason != xrrate::HzLadder::Reason::Revert) {
            m_RateHzAskUs = nowUs;
            m_AsyncLog.postf("[VIPLE-VR-HZ] switching %.1f -> %.1f Hz (%s): last 5 s encoder QP %.1f, bitrate target %u kbps",
                             static_cast<double>(m_RateHz.hostHz()), static_cast<double>(a.hz), rateHzReasonName(a.reason),
                             m_RateHz.lastWindowQpX10() / 10.0, m_RateHzTargetKbps);
        }
        m_RateHz.onPanelRequestResult(pcvrRequestPanelHz(a.hz, rateHzReasonName(a.reason), a.path), nowUs);
    }

    if (m_RateHz.takeSwitched()) {
        // 串流的更新率換了：AutoRate 在舊更新率量到的視窗不能拿來判斷新的
        m_RateAuto.noteRateChanged(nowUs);
        if (m_RateHz.cause() == xrrate::HzLadder::Reason::Follow && m_ModesOn && !m_ModesPinned) {
            // 使用者在頭盔上改了這個程式的更新率：這一場照他的，不再自己換面板（只在這個更新率上全速 ↔ 半速）
            m_ModesPinned = true;
            m_Modes.onExternalChange(nowUs);
            m_AsyncLog.postf("[VIPLE-VR-MODE] the panel refresh rate was changed on the headset to %.1f Hz: keeping it for this session",
                             static_cast<double>(m_RateHz.hostHz()));
        }
        const bool timed = m_RateHzAskUs != 0 && nowUs > m_RateHzAskUs && m_RateHz.cause() != xrrate::HzLadder::Reason::Follow;
        const unsigned long long totalMs = timed ? (nowUs - m_RateHzAskUs) / 1000ull : 0ull;
        m_AsyncLog.postf("[VIPLE-VR-HZ] switched %.1f -> %.1f Hz (%s)%s: panel and host refresh rate match again; this session downs=%u "
                         "ups=%u follows=%u upFails=%u; next try upward after %llu s",
                         static_cast<double>(m_RateHz.fromHz()), static_cast<double>(m_RateHz.hostHz()), rateHzReasonName(m_RateHz.cause()),
                         timed ? qUtf8Printable(QString(" in %1 ms").arg(totalMs)) : "", m_RateHz.downs(), m_RateHz.ups(),
                         m_RateHz.follows(), m_RateHz.upFails(), static_cast<unsigned long long>(m_RateHz.upDwellUs() / 1000000ull));
        m_RateHzAskUs = 0;
    }
    // 停用或換不了：每個原因只說一次（之後就是原本的 144／半速行為）
    const auto offOnce = [this](uint32_t bit, const char* text) {
        if ((m_RateHzOffLogged & bit) == 0) {
            m_RateHzOffLogged |= bit;
            m_AsyncLog.postf("[VIPLE-VR-HZ] %s - refresh rate stays as it is; only full rate and half rate remain", text);
        }
    };
    if (m_RateHz.disabled()) {
        offOnce(1u, m_RateHz.queried() && m_RateHzRuntimePath
                        ? "the game is not connected to the host's OpenXR runtime yet (or it loaded an older runtime); this starts later if the "
                          "host reports that it can"
                    : m_RateHz.queried() ? "host cannot change the refresh rate mid-session (its SteamVR driver is older, or it is not a Windows PCVR host)"
                                       : "host did not answer the refresh-rate query (host too old?)");
    }
    if (m_RateHz.panelFails() != panelFailsBefore) {
        offOnce(2u, m_RateHz.settingsPathAvailable()
                        ? "the panel refresh rate did not change (runtime request refused or ignored, and the display period did not follow the "
                          "SteamVR setting within 20 s)"
                        : "the headset runtime did not change the panel refresh rate (request refused, or the display period did not follow "
                          "within 4 s) and the SteamVR per-app setting is not available");
    }
    if (m_RateHz.hostRefusals() != hostRefusalsBefore && m_RateHz.hostRefused()) {
        offOnce(4u, "host refused or did not confirm the new refresh rate; panel asked to go back");
    }

    // 每 10 秒一行現況（停用之後不印）
    if (!m_RateHz.disabled() && nowUs - m_RateHzLogUs >= 10000000ull) {
        m_RateHzLogUs = nowUs;
        m_AsyncLog.postf("[VIPLE-VR-HZ] 10s panel=%.1f host=%.1f Hz (session %.1f) state=%s usable=%d qp5s=%.1f target=%u kbps div=%d | "
                         "downs=%u ups=%u follows=%u upFails=%u panelFails=%u hostRefusals=%u heldDowns=%u upDwell=%llus | path=%s floor=%d "
                         "floors=%u flaps=%u",
                         static_cast<double>(m_RateHz.panelHz()), static_cast<double>(m_RateHz.hostHz()), static_cast<double>(m_RateHzStart),
                         rateHzStateName(m_RateHz.state()), m_RateHz.usable() ? 1 : 0, m_RateHz.lastWindowQpX10() / 10.0, m_RateHzTargetKbps,
                         m_RateDiv.load(std::memory_order_relaxed), m_RateHz.downs(), m_RateHz.ups(), m_RateHz.follows(), m_RateHz.upFails(),
                         m_RateHz.panelFails(), m_RateHz.hostRefusals(), m_RateHzHeld,
                         static_cast<unsigned long long>(m_RateHz.upDwellUs() / 1000000ull),
                         m_RateHz.panelPath() == xrrate::HzLadder::PanelPath::Settings ? "setting" : "runtime", m_RateHz.onFloor() ? 1 : 0,
                         m_RateHz.floors(), m_RateHz.floorFlaps());
    }
}

// M4a R3：frame thread，新的一張串流影像第一次被 latch 進 projection layer 時呼叫。
// slack＝latch 時刻 − 影像就緒時刻（正值＝幀比 latch 早到）；MTP_content＝本幀預測顯示時間 −
// echoSampleId 的 sampleTime（兩者都是 client steady 時鐘）。
// §VR-LDIAG：另外記每個顯示格的內容年齡——新影像＝它的 MTP，重複的格＝那張影像的 MTP＋重複格數×顯示週期（periodUs）。
// 上面的 MTP 統計不含重複的格，拿它驗收會漏掉重複與晚一格。
// 補幀（§VR-SYNTH）開著時，同一張影像第二次顯示的是合成的那一半，這裡照樣走「重複」那一支：那一格的年齡記成
// 真的那一張＋一個週期（它的內容來自那一張，外插補回來的部分不算）。所以拿 age 比補幀開／關會低估補幀。
void XrContext::pcvrTimingOnLatch(uint64_t seq, uint64_t lastDrawnUs, uint32_t renderUs, bool hasMeta,
                                  uint32_t echoSampleId, uint64_t latchNs, uint32_t periodUs,
                                  uint64_t fbSeq, uint64_t fbDrawnUs, bool feedRate, uint32_t hostGapCum,
                                  uint32_t fbHostFrame, uint64_t decodedUs)
{
    auto& t = m_PcvrTiming;
    t.lastAgePushed = false;
    t.windowRolled = false;
    if (seq == 0) {
        return;
    }
    if (feedRate) {
        pcvrRateSlot(seq != t.lastLatchedSeq, latchNs / 1000ull, periodUs, hostGapCum);  // §VR-RATE-AUTO：每個顯示格餵一次
        pcvrSynthSlot(seq != t.lastLatchedSeq, latchNs / 1000ull, periodUs);             // §VR-SYNTH-DUAL／SLOTS
    }
    else if (seq != t.lastLatchedSeq) {
        // §VR-RATE-CAUSE-HOST：這一格已經餵過（pcvrTimingRelatch 換了一張），不再餵，但「上一張顯示的影像」要跟著換，
        // 否則下一張新影像會把這一張之前 host 少出的格數也算進去
        m_RateHostCum = hostGapCum;
        m_RateHostCumValid = true;
    }
    if (seq == t.lastLatchedSeq) {
        t.repeat10s++;  // 同一張影像重送（沒有新幀）：只計數
        t.lastWasRepeat = true;
        ++t.repStreak;  // §VR-REPAIR-RTT 的量測：連續重複幾格（和下面的 repRun 不同，沒量到 MTP 的影像也算）
        if (t.lastMtpUs != 0) {
            ++t.repRun;
            m_LatchDiag.age10s.push_back(static_cast<uint32_t>(
                (std::min<uint64_t>)(t.lastMtpUs + static_cast<uint64_t>(t.repRun) * periodUs, 0xffffffffu)));
            t.lastAgePushed = true;
        }
        return;
    }
    if (t.lastLatchedSeq != 0 && seq > t.lastLatchedSeq + 1) {
        t.skip10s += static_cast<uint32_t>((std::min<uint64_t>)(seq - t.lastLatchedSeq - 1, 0xffffu));  // XrVideo 每發布一張 seq+1
    }
    t.new10s++;
    m_PcvrNewFrames.fetch_add(1, std::memory_order_relaxed);  // §VR-NETSEL
    t.lastWasRepeat = false;
    t.lastLatchedSeq = seq;
    t.presentedTotal++;
    // §VR-REPAIR-RTT 的量測：上一張影像連續重複的那一段到這裡結束，結算進這個 10 s 視窗
    t.repRunMax10s = (std::max)(t.repRunMax10s, t.repStreak);
    t.repRunGe3 += t.repStreak >= 3u ? 1u : 0u;
    t.repRunGe5 += t.repStreak >= 5u ? 1u : 0u;
    t.repStreak = 0;
    t.lastMtpUs = 0;  // 這一張的 MTP 還沒量到；下面量到才記
    t.repRun = 0;
    // §VR-BUFFER：slack 照「最新發布的那一張」算（沒開緩衝時就是顯示的這一張）。開緩衝時這一格顯示的雖然是新的，
    // 最新的那一張卻可能上一格就到了（這一格沒有新影像到）——那等於沒開緩衝時的重複格，不更新要送給 host 的樣本
    const uint64_t fbS = fbSeq != 0 ? fbSeq : seq;
    const uint64_t fbUs = fbSeq != 0 ? fbDrawnUs : lastDrawnUs;
    const bool fbNew = fbS != t.lastFbSeq;
    t.lastFbSeq = fbS;
    const int64_t slackUs = static_cast<int64_t>(latchNs / 1000ull) - static_cast<int64_t>(fbUs);
    const int32_t slack32 = static_cast<int32_t>((std::max<int64_t>)(INT32_MIN, (std::min<int64_t>)(slackUs, INT32_MAX)));
    if (!fbNew) {
        // §VR-BUFFER：沒有新影像到——上一筆照送（host 丟重複的 frameId）
    }
    else if (LiGetVrRepairQuietMs() < 60u) {
        // §VR-REPAIR-RTT：被補包機制拖晚的幀剛放行（60 ms 內）。這幾張的到達時刻反映的是補包花的時間、不是 host 的節拍，
        // 不拿來更新要送給 host 的 LATCH 樣本——上一筆照送（host 的控制器本來就丟重複的 frameId）。只有照
        // §VR-REPAIR-RTT 的規則等過才會走到這裡，其餘情況那個函式恆回 UINT32_MAX
        t.latchSkip10s++;
    }
    else {
        t.lastSlackUs = slack32;
        t.lastFrameId = static_cast<uint32_t>(fbS);
        t.lastHostFrame = fbHostFrame;
        t.haveLatch = true;
    }
    // §VR-BUFFER：slack／render 的統計只記有新影像到的格（同沒開緩衝時的重複格）；顯示的這一張的 MTP 照常在下面量
    if (fbNew) {
        t.slack1s.push_back(slack32);
        t.render1s.push_back(renderUs);
        // §VR-XRLOOP：延遲鏈的 10 s 版（和上面是同一組值）。這裡在挑影像到 xrEndFrame 之間，量測不可以在這一段配置記憶體：
        // 空間在 bringUp 配好了（一個視窗 2048 筆，120 Hz 的 10 秒是 1200 筆），真的滿了就不記這一筆——只少統計的樣本
        if (m_LoopDiag.slack10s.size() < m_LoopDiag.slack10s.capacity() && m_LoopDiag.render10s.size() < m_LoopDiag.render10s.capacity()) {
            m_LoopDiag.slack10s.push_back(slack32);
            m_LoopDiag.render10s.push_back(renderUs);
        }
    }
    if (hasMeta) {
        uint64_t sampleNs = 0;
        if (VrSampleHistory::lookup(echoSampleId, &sampleNs) && t.predictedDisplayClientNs > sampleNs) {
            const uint64_t mtpUs = (t.predictedDisplayClientNs - sampleNs) / 1000ull;
            if (mtpUs < 2000000ull) {  // > 2 s 視為樣本對不上（不列入）
                t.mtp1sUs.push_back(static_cast<uint32_t>(mtpUs));
                t.mtp10sUs.push_back(static_cast<uint32_t>(mtpUs));
                t.lastMtpUs = static_cast<uint32_t>(mtpUs);
                m_LatchDiag.age10s.push_back(t.lastMtpUs);
                t.lastAgePushed = true;
                // §VR-MTP-SPLIT：同一張影像的 MTP 拆成五段（和 mtp10sUs 同一個樣本集合）。decodedUs 是解碼完成時刻；
                // render thread 開始時刻＝GPU 做完 − renderUs。只記錄，不影響呈現
                if (decodedUs != 0 && renderUs <= lastDrawnUs) {
                    const xrmtpsplit::Stages st = xrmtpsplit::decompose(
                        sampleNs, decodedUs * 1000ull, (lastDrawnUs - renderUs) * 1000ull, lastDrawnUs * 1000ull, latchNs,
                        t.predictedDisplayClientNs);
                    if (st.valid) {
                        t.segS2dUs.push_back(st.s2dUs);
                        t.segD2rUs.push_back(st.d2rUs);
                        t.segR2gUs.push_back(st.r2gUs);
                        t.segG2lUs.push_back(st.g2lUs);
                        t.segL2pUs.push_back(st.l2pUs);
                    }
                }
            }
        }
        else {
            t.mtpNoSample++;
        }
    }
}

// §VR-LATCH-RELATCH：frame thread。這一格原本挑的那張影像沒有真的顯示——xrEndFrame 之前影像 render thread 又 release
// 了一張，runtime 顯示的是新的那一張，projection 也已經改用它的姿態。把 pcvrTimingOnLatch 對原本那張記的帳改過來，
// 再照「這一格挑到新的那一張」記一次（參數都是新的那一張）。改的只有計數：原本那一張已經記進 MTP／slack／render
// 統計與 pcvrPoseErr 的樣本不拿掉，10 Hz 的 LATCH 在這之前若剛好輪到送出，帶的也是原本那一張（每 10 s 不到兩次）。
void XrContext::pcvrTimingRelatch(uint64_t seq, uint64_t lastDrawnUs, uint32_t renderUs, bool hasMeta, uint32_t echoSampleId,
                                  const float renderRot[4], const float renderPos[3], uint64_t nowNs, uint32_t periodUs,
                                  uint64_t fbSeq, uint64_t fbDrawnUs, uint32_t hostGapCum, uint32_t fbHostFrame, uint64_t decodedUs)
{
    auto& t = m_PcvrTiming;
    // pcvrTimingTick 排在 pcvrTimingOnLatch 與這裡之間：10 s 視窗若剛好在這一格印出並歸零，原本那一筆已經印在上一個
    // 視窗，新視窗裡沒有它可以扣，這一格也不再算進新視窗（一個顯示格只算一次，new＋repeat 才等於送出影像的格數）
    const bool rolled = t.windowRolled;
    if (t.lastWasRepeat) {
        // 原本算成「重複上一張」的這一格，其實顯示了新影像
        if (!rolled && t.repeat10s > 0) {
            t.repeat10s--;
        }
        if (t.repStreak > 0) {
            t.repStreak--;  // 連續重複的那一段少算這一格（還沒結算，下面的 pcvrTimingOnLatch 才結算）
        }
    }
    else {
        // 原本挑的是一張新影像，但它沒有顯示過：改算成被跳過
        if (!rolled && t.new10s > 0) {
            t.new10s--;
        }
        t.skip10s++;
        if (t.presentedTotal > 0) {
            t.presentedTotal--;
        }
        // §REVIEW-1119：§VR-NETSEL 的新影像計數也要扣回來，下面的 pcvrTimingOnLatch 會替新的那一張再加一次
        if (m_PcvrNewFrames.load(std::memory_order_relaxed) > 0) {
            m_PcvrNewFrames.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    // §REVIEW-1119：自動半速（AutoRate）每個顯示格只能餵一次。這一格原本已經以「新影像」餵過就不再餵；原本是「重複」的
    // 才補餵一次新影像（那一筆重複收不回來，但至少連續重複的計數會在這裡結束）。
    const bool feedRate = t.lastWasRepeat;
    if (t.lastAgePushed && !m_LatchDiag.age10s.empty()) {
        m_LatchDiag.age10s.pop_back();  // §VR-LDIAG：這一格的內容年齡改記新的那一張
    }
    // §VR-MTP-SPLIT：五段樣本和 mtp10sUs 一樣不拿掉原本那張（見函式開頭），兩邊才是同一批樣本
    // 序號剛好是上一張 +1：算成新影像，不會再加 skip
    // §REVIEW-1119：fbSeq／fbDrawnUs 也要帶新的那一張的；少了它們，開緩衝時 lastFbSeq 會被改回顯示的那一張，下一格的 LATCH slack 就量錯
    pcvrTimingOnLatch(seq, lastDrawnUs, renderUs, hasMeta, echoSampleId, nowNs, periodUs, fbSeq, fbDrawnUs, feedRate, hostGapCum,
                      fbHostFrame, decodedUs);
    if (rolled && t.new10s > 0) {
        t.new10s--;
    }
    pcvrPoseErr(renderRot, renderPos, true);
    m_PoseErrLastSeq = seq;
}

// §VR-TRACK-LOCK：每秒一次，依這一秒的 MTP 調整追蹤樣本的相位（判斷邏輯在 xrphase.h，這一段只接狀態與印 log）。
// 樣本往後送（phase 加大）→ host 那一幀用到的樣本比較新 → MTP 等量變小；晚到趕不上 host 讀姿態的時刻，host 就改用
// 前一筆，MTP 一次跳高一個樣本間隔 T。所以 MTP 對相位是鋸齒。
//  - 搜尋：每秒往後移 0.25 ms。只有 p50 跳動接近一個 T 才當成樣本邊界；約一個顯示週期 P（4T）的跳動是影片晚一格，
//    不是樣本邊界，不拿來鎖（原本只看「變高」會把影片晚一格誤判成邊界，鎖到任意相位）。
//  - 鎖定：從邊界前那一步往後退 T/6，等一秒確認 p50 仍在低水位（基準＋退後量＋T/2 內）；不是就依序退 T/8、T/12
//    共 3 個候選點，都超過時停在實測最低的那一點，不立刻重找（有次數上限、不震盪）。為什麼不固定退 2 ms：144 Hz 的
//    T 只有 1.736 ms，2 ms 繞過 T 只剩 0.264 ms 的退後量；太大的退後量也會跨過 host 取樣點另一側，所以驗證失敗時
//    往退少的方向重試。
//  - 維持：host 的虛擬 vsync 本來就鎖在顯示的節拍上，樣本也鎖上去之後兩者的相位差固定，不必一直找。連 3 秒的
//    中位數都比基準高過半個 T（例如換了網路路徑）才重新搜尋。
void XrContext::pcvrTrackPhaseStep(std::vector<uint32_t>& mtpUs, uint64_t periodNs)
{
    if (!m_Options.pcvrTrackLock || m_TimeConv == nullptr || periodNs < 2000000ull || mtpUs.size() < 30) {
        return;
    }
    auto& t = m_PcvrTiming;
    struct Inner {
        const void* owner = nullptr;
        xrphase::TrackPhaseLockState st;
    };
    static thread_local Inner s_Lock;
    if (s_Lock.owner != this || (t.trkWarm == 0 && t.trkLocks == 0 && s_Lock.st.warm != 0)) {
        s_Lock.owner = this;
        s_Lock.st = xrphase::TrackPhaseLockState{};
    }
    auto& st = s_Lock.st;
    // 10 s 區塊會把累計的比例清掉（MTP10 行印完歸零），這裡承接 frame thread 的欄位。
    st.lateSum = t.trkLateSum;
    st.lateN = t.trkLateN;
    st.prevSum = t.trkPrevSum;
    const xrphase::TrackLockStepResult res =
        xrphase::trackPhaseLockStep(st, mtpUs, periodNs, VIPLE_VR_TRACKING_RATE_MUL, m_Options.pcvrTrackRelock);
    t.trkMode = st.mode == 0 ? 0 : 1;  // MTP10 的 trk 欄位只有 search／hold 兩種
    t.trkPhaseNs = st.phaseNs;
    t.trkLastGoodNs = st.lastGoodNs;
    t.trkPrevMtpUs = st.prevMtpUs;
    t.trkSettle = st.settle;
    t.trkClean = st.clean;
    t.trkWarm = st.warm;
    t.trkLocks = st.locks;
    t.trkBackoffs = st.backoffs;
    t.trkLateSum = st.lateSum;
    t.trkLateN = st.lateN;
    t.trkPrevSum = st.prevSum;
    t.trkMixRun = st.mixRun;
    if (res.applyPhase) {
        VrTrackingSender::setPhaseNs(t.trkPhaseNs);
    }
    const auto& ev = res.event;
    const int64_t sampleNs = static_cast<int64_t>(periodNs) / VIPLE_VR_TRACKING_RATE_MUL;
    auto mtpMs = [](uint32_t us) { return us == 0xffffffffu ? -1.0 : static_cast<double>(us) / 1000.0; };
    switch (ev.kind) {
    case xrphase::TrackLockEventKind::MixedRelock:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE] tracking phase: %.0f%% of frames use the previous sample at the locked phase - searching again",
                    ev.frac * 100.0);
        break;
    case xrphase::TrackLockEventKind::AboveRelock:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE] tracking phase: MTP %.1f ms is above the locked level %.1f ms - searching again",
                    ev.measuredMtpUs / 1000.0, ev.baseMtpUs / 1000.0);
        break;
    case xrphase::TrackLockEventKind::CandidateFailed:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE] tracking phase candidate: phase=%.2f ms MTP %.1f ms is above the low level %.1f ms "
                    "(base %.1f ms) - trying next point",
                    ev.phaseNs / 1e6, ev.measuredMtpUs / 1000.0, ev.limitMtpUs / 1000.0, ev.baseMtpUs / 1000.0);
        break;
    case xrphase::TrackLockEventKind::Locked:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE] tracking phase locked: phase=%.2f ms (sample interval %.2f ms, MTP %.1f -> %.1f ms at "
                    "the edge, locked MTP %.1f ms, candidates %.2f/%.2f/%.2f ms -> %.1f/%.1f/%.1f ms, tried=%d) #%u",
                    ev.phaseNs / 1e6, sampleNs / 1e6, ev.baseMtpUs / 1000.0, ev.edgeMtpUs / 1000.0,
                    ev.lockedMtpUs / 1000.0, ev.candPhaseNs[0] / 1e6, ev.candPhaseNs[1] / 1e6, ev.candPhaseNs[2] / 1e6,
                    mtpMs(ev.candMtpUs[0]), mtpMs(ev.candMtpUs[1]), mtpMs(ev.candMtpUs[2]), ev.candTried, t.trkLocks);
        break;
    case xrphase::TrackLockEventKind::LockFailed:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-POSE] tracking phase: all 3 candidates are above the low level (lowest MTP %.1f ms at "
                    "phase=%.2f ms, base %.1f ms) - holding the lowest",
                    ev.lockedMtpUs / 1000.0, ev.phaseNs / 1e6, ev.baseMtpUs / 1000.0);
        break;
    default:
        break;
    }
}

// §VIPLE-VR-LAT10：收包報告的時刻由 PltGetMicroseconds 換成 steady_clock，開場設過一次（session.cpp）。Linux 上前者是
// CLOCK_MONOTONIC_RAW、後者是 CLOCK_MONOTONIC，NTP 校正讓兩者差幾十 ppm：2026-12-20 真頭盔 11 分鐘，host 印的 to-client
// 從 7.5 ms 假漲到 28 ms。每秒跟著 CLIENT_TIMING 重新換算；兩次讀數之間被切走的那一次不用。每次只差幾十 µs，
// host 的 ABR 看最近 10 秒的變化，不會當成壅塞。
static void refreshFeedbackClockOffset() {
    const uint64_t before = LiGetMicroseconds();
    const int64_t steadyUs = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t after = LiGetMicroseconds();
    if (after - before <= 20) {
        LiSetVrFeedbackClockOffsetUs(steadyUs - static_cast<int64_t>(before + (after - before) / 2));
    }
}

// M4a R3：frame thread 每幀呼叫。10 Hz 送 LATCH、1 Hz 送 CLIENT_TIMING、10 s 印 [VIPLE-VR-MTP10]。
// LiSendVrMessage 在沒有 VR session 時回 -1（例如 bring-up 後、/launch 前），直接忽略。
void XrContext::pcvrTimingTick(uint64_t nowNs, uint64_t periodNs)
{
    auto& t = m_PcvrTiming;
    if (t.mtpWindowStartNs == 0) {
        t.mtpWindowStartNs = nowNs;
        t.lastTimingSendNs = nowNs;
    }
    t.rrSeen10s |= LiGetVrRepairRules() == 1 ? 2u : 1u;  // §VR-REPAIR-RTT：[VIPLE-VR-MTP10] 的 rr=

    // 以固定截止時間排程（下一次＝上一次截止＋間隔），frame thread 每幀呼叫一次時不會因為幀間隔
    // 抖動而把 10 Hz 拖成 8 Hz；落後超過一個間隔就重新對齊到現在。
    auto due = [nowNs](uint64_t& next, uint64_t interval) {
        if (nowNs < next) {
            return false;
        }
        next = (nowNs - next >= interval) ? nowNs + interval : next + interval;
        return true;
    };
    if (t.haveLatch && due(t.lastLatchSendNs, 100000000ull)) {
        uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_LATCH)];
        VIPLE_VR_TLV_LATCH l{};
        l.frameId = t.lastFrameId;
        l.hostFrame = t.lastHostFrame;
        l.slackUs = t.lastSlackUs;
        l.displayPeriodNs = static_cast<uint32_t>((std::min<uint64_t>)(periodNs, 0xffffffffu));
        tlv[0] = VIPLE_VR_C2S_LATCH;
        tlv[1] = sizeof(l);
        memcpy(tlv + 2, &l, sizeof(l));
        if (LiSendVrMessage(tlv, sizeof(tlv), false) == 0) {
            t.latchSent++;
        }
    }

    if (due(t.lastTimingSendNs, 1000000000ull)) {
        VIPLE_VR_TLV_CLIENT_TIMING ct{};
        ct.framesPresented = t.presentedTotal;
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            ct.xrMissed = static_cast<uint32_t>((std::min<uint64_t>)(m_Stats.missed, 0xffffffffu));
        }
        ct.metaMiss = t.metaMissTotal;
        ct.displayPeriodNs = static_cast<uint32_t>((std::min<uint64_t>)(periodNs, 0xffffffffu));
        // 2026-10-05：decoder 執行緒記的單幀解碼延遲（DU 進佇列到解出；沒有樣本時 0）
        uint32_t dec50 = 0, dec95 = 0;
        // §VR-XRLOOP：延遲鏈的 dec（這一秒有樣本才記）。一樣不在這一段配置記憶體：預留 16 筆（10 秒最多 11 筆），滿了不記
        const bool haveDec = VrDecodeTiming::take(&dec50, &dec95);
        if (haveDec && m_LoopDiag.dec1s.size() < m_LoopDiag.dec1s.capacity()) {
            m_LoopDiag.dec1s.push_back(dec50);
        }
        const uint32_t render50 = pctOf(t.render1s, 0.50);
        ct.decodeP50Us = sat16u(dec50);
        ct.decodeP95Us = sat16u(dec95);
        ct.renderP50Us = sat16u(render50);
        ct.renderP95Us = sat16u(pctOf(t.render1s, 0.95));
        ct.slackP50Us = sat16s(pctOf(t.slack1s, 0.50));
        ct.slackP05Us = sat16s(pctOf(t.slack1s, 0.05));
        ct.mtpP50_100us = sat16u(pctOf(t.mtp1sUs, 0.50) / 100u);
        ct.mtpP95_100us = sat16u(pctOf(t.mtp1sUs, 0.95) / 100u);
        // §VR-PREDICT：姿態落後中位數（0.1 ms；正值＝落後）。樣本不足時 server 依 count 忽略
        if (!m_PoseLag1s.empty()) {
            const double lag100us = static_cast<double>(pctOf(m_PoseLag1s, 0.50)) * 10.0;
            ct.poseLagP50_100us = static_cast<int16_t>((std::max)(-32767.0, (std::min)(32766.0, std::round(lag100us))));
            ct.poseLagCount = static_cast<uint16_t>((std::min)(m_PoseLag1s.size(), static_cast<size_t>(0xffff)));
        }
        else {
            ct.poseLagP50_100us = VIPLE_VR_POSE_LAG_NONE;
            ct.poseLagCount = 0;
        }
        m_PoseLag1s.clear();
        // §VR-BUFFER-REFILL：緩衝的累計挑選結果（沒開緩衝是 0）。host 看到一直空著，就把相位提前一整格、多送一張補回來
        uint32_t bufLag1 = 0, bufLag0 = 0;
        if (m_Video != nullptr && m_Video->bufferTotals(&bufLag1, &bufLag0)) {
            ct.bufLag1Total = bufLag1;
            ct.bufLag0Total = bufLag0;
        }
        refreshFeedbackClockOffset();
        uint8_t tlv[2 + sizeof(VIPLE_VR_TLV_CLIENT_TIMING)];
        tlv[0] = VIPLE_VR_C2S_CLIENT_TIMING;
        tlv[1] = sizeof(ct);
        memcpy(tlv + 2, &ct, sizeof(ct));
        if (LiSendVrMessage(tlv, sizeof(tlv), false) == 0) {
            t.timingSent++;
        }
        if (pcvrLatchWaitEffUs() > 0) {
            pcvrWaitGuard(nowNs, periodNs, ct.xrMissed);  // §VR-LATCH-WAIT：runtime 防護（等待開著才做）
        }
        if (pcvrLatchFlightEffUs() > 0 && m_Video != nullptr) {
            // §VR-LATCH-FLIGHT 的 runtime 防護（規則同上面那一個，見 xrguard.h）。同場切換的兩邊都要呼叫：基準與上一次的
            // 漏幀總數在另一邊也照樣更新，只是那幾秒發生的事不算在它頭上。觸發時那一行等這一格送出去之後才印
            // （這裡在挑影像到 xrEndFrame 之間）
            const uint64_t aheadNs = m_PredictAheadNs > 0 ? static_cast<uint64_t>(m_PredictAheadNs) : 0ull;
            if (m_Flight.guard.tick(nowNs, pcvrAbActive(), aheadNs, periodNs, ct.xrMissed) != xrguard::Trip::NoTrip) {
                m_Flight.pauseLogDue = true;
            }
        }
        pcvrTrackPhaseStep(t.mtp1sUs, periodNs);
        {
            // §VR-HUD：把這一秒算好的值發布給狀態面板（主執行緒讀）。用上面那一次算出來的，不可以再呼叫一次
            // VrDecodeTiming::take——它會清空樣本，送給 host 的 CLIENT_TIMING 就少了一秒
            xrstatus::Live::Xr x;
            // 單格漏幀時 runtime 這一格的 predictedDisplayPeriod 可能是兩倍；用連續 20 格穩定後的更新率，
            // 真的換面板更新率也只要約 0.14～0.28 秒就反映（最多晚一次每秒取樣）
            x.panelHz = m_DisplayHz.hz();
            x.div = (std::max)(1, m_PcvrStreamDiv.load(std::memory_order_relaxed));
#ifdef HAVE_XR_VIDEO
            x.synth = m_Video != nullptr && m_Video->synthOn();
            // §VR-SYNTH-LOADGUARD：真的關了才說（單顯卡只印 log）。沒有要補幀的場次 m_SynthGuard 不會動
            x.synthPaused = xrsynth::pausedByLoad(x.div, x.synth, VrDualEye::active(), m_SynthGuard.off());
#endif
            x.latencyUs = static_cast<uint32_t>(ct.mtpP50_100us) * 100u;
            // §VR-HUD T56：判斷不順原因用的訊號
            x.decodeMs = haveDec ? static_cast<int>((dec50 + 500) / 1000) : -1;
            x.renderMs = !t.render1s.empty() ? static_cast<int>((render50 + 500) / 1000) : -1;
            if (m_RateAuto.hostHistoryReady(3)) {
                x.slotsValid = true;
                x.hostSlots15s = static_cast<int>(m_RateAuto.recentHostSum(3));
                x.headsetSlots15s = static_cast<int>(m_RateAuto.recentHeadsetSum(3));
                const uint32_t allSlots = m_RateAuto.recentSum(3);
                x.networkSlots15s = static_cast<int>(allSlots > m_RateAuto.recentHeadsetSum(3)
                                                         ? allSlots - m_RateAuto.recentHeadsetSum(3)
                                                         : 0u);
            }
            xrstatus::live().publishXr(x, nowNs / 1000000ull);
        }
        t.slack1s.clear();
        t.render1s.clear();
        t.mtp1sUs.clear();
    }

    if (nowNs - t.mtpWindowStartNs >= kStatsWindowNs) {
        const double secs = static_cast<double>(nowNs - t.mtpWindowStartNs) / 1e9;
        t.mtpWindowStartNs = nowNs;
        const size_t n = t.mtp10sUs.size();
        // §VR-NETBENCH：網路測試的子行程把這個視窗交給 Collector（不是網路測試時 pushWindow 什麼都不做）
        if (NetBench::Collector::get().enabled()) {
            NetBench::Window w;
            w.secs = secs;
            w.newFrames = t.new10s;
            w.repeats = t.repeat10s;
            w.maxRun = (std::max)(t.repRunMax10s, t.repStreak);
            w.mtp50 = n ? pctOf(t.mtp10sUs, 0.50) / 1000.0 : 0.0;
            w.mtp95 = n ? pctOf(t.mtp10sUs, 0.95) / 1000.0 : 0.0;
            w.rateDiv = m_RateDiv.load(std::memory_order_relaxed);
            w.lateNet = m_RateAuto.totalNetSlots();
            w.lateHeadset = m_RateAuto.totalHeadsetSlots();
            NetBench::Collector::get().pushWindow(w, nowNs / 1000ull);
        }
        uint32_t rateFnPairs = 0, rateFnBreaks = 0;  // §VR-RATE-CAUSE-HOST
        if (m_Video != nullptr) {
            m_Video->hostFrameNoStats(&rateFnPairs, &rateFnBreaks);
        }
        // §VR-MTP-SPLIT：這一格的緩衝挑選（lag1＝顯示的不是最新那一張）與五段 MTP 中位數，和上面的 MTP10 同一個
        // 樣本視窗。緩衝的累計值由 XrVideo 保存（含補幀暫停時不動），這裡取兩次差；buffer 關著時兩欄都是 0
        uint32_t bufLag1Win = 0, bufLag0Win = 0;
        if (m_Video != nullptr) {
            uint32_t lag1Tot = 0, lag0Tot = 0;
            if (m_Video->bufferTotals(&lag1Tot, &lag0Tot)) {
                bufLag1Win = lag1Tot >= t.bufLag1Seen ? lag1Tot - t.bufLag1Seen : 0u;
                bufLag0Win = lag0Tot >= t.bufLag0Seen ? lag0Tot - t.bufLag0Seen : 0u;
                t.bufLag1Seen = lag1Tot;
                t.bufLag0Seen = lag0Tot;
            }
        }
        uint32_t segS2d = 0, segD2r = 0, segR2g = 0, segG2l = 0, segL2p = 0;
        {
            xrphase::RankScan rank;
            auto med = [&rank](const std::vector<uint32_t>& v) {
                if (v.empty()) {
                    return 0u;
                }
                rank.scan(v);
                return static_cast<uint32_t>(rank.at(0.50));
            };
            segS2d = med(t.segS2dUs);
            segD2r = med(t.segD2rUs);
            segR2g = med(t.segR2gUs);
            segG2l = med(t.segG2lUs);
            segL2p = med(t.segL2pUs);
        }
        const QString segTail = QStringLiteral(" | seg p50 s2d/d2r/r2g/g2l/l2p=%1/%2/%3/%4/%5 ms | buf lag1=%6 lag0=%7")
                                    .arg(segS2d / 1000.0, 0, 'f', 2)
                                    .arg(segD2r / 1000.0, 0, 'f', 2)
                                    .arg(segR2g / 1000.0, 0, 'f', 2)
                                    .arg(segG2l / 1000.0, 0, 'f', 2)
                                    .arg(segL2p / 1000.0, 0, 'f', 2)
                                    .arg(bufLag1Win)
                                    .arg(bufLag0Win);
        // 2026-10-05：尾端加 frames new／repeat／skip（前段欄位順序不變）
        m_AsyncLog.postf(
                         "[VIPLE-VR-MTP10] n=%zu p50=%.1f p95=%.1f p99=%.1f ms noSample=%u | latch sent=%u (%.1f/s) lastSlack=%d us | timing sent=%u%s"
                         " | frames new=%u repeat=%u skip=%u mismatch=%u%s%s%s%s"
                         " | repRun max=%u ge3=%u ge5=%u latchSkip=%u rr=%s%s%s",
                         n, pctOf(t.mtp10sUs, 0.50) / 1000.0, pctOf(t.mtp10sUs, 0.95) / 1000.0,
                         pctOf(t.mtp10sUs, 0.99) / 1000.0, t.mtpNoSample, t.latchSent,
                         secs > 0 ? t.latchSent / secs : 0.0, t.lastSlackUs, t.timingSent,
                         m_TimeConv != nullptr ? "" : " (mtp approx: no time conversion ext)", t.new10s, t.repeat10s, t.skip10s,
                         t.mismatch10s,
                         // §VR-LATCH-RELATCH：錯配時改用新影像的姿態救回來的次數（救回來的不算進 mismatch；開著才印）
                         m_Options.pcvrLatchRelatch && !m_Options.pcvrSynth
                             ? qUtf8Printable(QString(" relatch=%1").arg(t.relatch10s))
                             : "",
                         // §VR-TRACK-LOCK：相位、這 10 s 用到前一筆樣本的比例、重新搜尋的次數
                         m_Options.pcvrTrackLock
                             ? qUtf8Printable(QString(" | trk %1 phase=%2 ms late=%3% researches=%4%5")
                                                  .arg(t.trkMode == 0 ? "search" : "hold")
                                                  .arg(t.trkPhaseNs / 1e6, 0, 'f', 2)
                                                  .arg(t.trkLateN ? 100.0 * t.trkLateSum / t.trkLateN : 0.0, 0, 'f', 1)
                                                  .arg(t.trkBackoffs)
                                                  // §VR-TRACK-RELOCK：這 10 s 用到前一筆樣本的幀（不含晚一格顯示的）
                                                  .arg(m_Options.pcvrTrackRelock
                                                           ? QString(" prev=%1%").arg(t.trkLateN ? 100.0 * t.trkPrevSum / t.trkLateN : 0.0, 0, 'f', 1)
                                                           : QString()))
                             : "",
                         // §VR-LATCH A/B：這個視窗是哪一邊
                         m_Options.pcvrLatchAbSec > 0 ? (t.abOn ? " ab=1" : " ab=0") : "",
                         // §VR-SYNTH：要顯示合成那一半時最新的影像已經換掉、改顯示上半的次數（開著合成才印）
                         // §VR-SYNTH-RING（量測）：guardStale＝錯配時快照 150 µs 內沒跟上／跟上了卻用不了的次數（那一格新內容配舊姿態）
                         m_Options.pcvrSynth ? qUtf8Printable(QString(" synthGuard=%1 guardStale=%2/%3")
                                                                  .arg(t.synthGuard10s)
                                                                  .arg(t.guardTimeout10s)
                                                                  .arg(t.guardUnusable10s))
                                             : "",
                         // §VR-REPAIR-RTT 的量測：同一張影像連續重複幾格——這 10 s 的最大值（還沒結束的那一段也算）、
                         // 達到 3 格與 5 格的段數。半速＋補幀時每張真的影像平常就重複 1 格，判讀時要扣掉
                         (std::max)(t.repRunMax10s, t.repStreak), t.repRunGe3, t.repRunGe5,
                         // §VR-REPAIR-RTT：latchSkip＝沒有拿來更新 LATCH 樣本的新影像張數；rr＝這 10 s 補包照哪一套規則
                         // （0 原本的、1 跟著往返時間走的、m 兩種都有）
                         t.latchSkip10s, t.rrSeen10s == 3u ? "m" : (t.rrSeen10s == 2u ? "1" : "0"),
                         // §VR-RATE-AUTO：目前的分頻與判斷器的統計（自動開著才印）
                         m_Options.pcvrRateAuto
                             ? qUtf8Printable(QString(" | rate div=%1 short15s=%2 downs=%3 ups=%4 probeFails=%5 outageSkips=%7%6 lateNet=%8 lateHeadset=%9 lateHost=%10 fnBreaks=%11/%12 hostSkips=%13")
                                                  .arg(m_RateDiv.load(std::memory_order_relaxed))
                                                  .arg(m_RateAuto.recentSum(3))
                                                  .arg(m_RateAuto.downs())
                                                  .arg(m_RateAuto.ups())
                                                  .arg(m_RateAuto.probeFails())
                                                  .arg(m_RateAuto.disabled() ? " off" : "")
                                                  .arg(m_RateAuto.outageSkips())
                                                  // §VR-RATE-CAUSE：整場累計的預期外重複格（網路晚到／頭盔端解碼晚）
                                                  .arg(m_RateAuto.totalNetSlots())
                                                  .arg(m_RateAuto.totalHeadsetSlots())
                                                  // §VR-RATE-CAUSE-HOST：host 沒出畫格造成的重複格（整場累計，不進判斷）；
                                                  // fnBreaks＝幀號不連號的組數／全部組數（累計）。不連號佔大多數＝幀號
                                                  // 拿不到或不可信，lateHost 會一直是 0
                                                  .arg(m_RateAuto.totalHostSlots())
                                                  .arg(rateFnBreaks)
                                                  .arg(static_cast<quint64>(rateFnPairs) + rateFnBreaks)
                                                  .arg(m_RateAuto.hostDominantSkips())  // §VR-RATE-HOST-DOMINANT
                                                  // §VR-SYNTH-AUTO（行尾新增，前面的欄位不動）：現在有沒有在補幀、整場開關了幾次、
                                                  // 這 10 s 要顯示合成那一半卻改顯示上半的次數（同手動補幀的 synthGuard）
                                                  + (m_Options.pcvrSynthAuto
                                                         ? QString(" synthAuto=%1 ons=%2 offs=%3 guard=%4 raceFix=%5 guardStale=%6/%7")
                                                               .arg(m_SynthGate.on() ? 1 : 0)
                                                               .arg(m_SynthGate.ons())
                                                               .arg(m_SynthGate.offs())
                                                               .arg(t.synthGuard10s)
                                                               // §VR-SYNTH-RACE：送出前換成下一張影像、姿態跟著改對的次數
                                                               .arg(t.synthRaceFix10s)
                                                               // §VR-SYNTH-RING（量測）：同手動補幀的 guardStale
                                                               .arg(t.guardTimeout10s)
                                                               .arg(t.guardUnusable10s)
                                                         : QString())
                                                  // §RATE-UP-WHY-1214（行尾新增）：半速時最近一個視窗為什麼還沒試升（全速是 -）
                                                  + QString(" upBlock=%1").arg(QLatin1String(xrrate::AutoRate::upBlockName(m_RateAuto.lastUpBlock())))
                                                  + QString(" upDwell=%1").arg(static_cast<quint64>(m_RateAuto.upDwellUs() / 1000000ull)))
                             : "",
                         qUtf8Printable(segTail));
        t.repRunMax10s = t.repRunGe3 = t.repRunGe5 = 0;
        t.latchSkip10s = 0;
        t.rrSeen10s = 0;
        t.trkLateSum = 0.0;
        t.trkPrevSum = 0.0;
        t.trkLateN = 0;
        t.mtp10sUs.clear();
        t.segS2dUs.clear();
        t.segD2rUs.clear();
        t.segR2gUs.clear();
        t.segG2lUs.clear();
        t.segL2pUs.clear();
        t.mtpNoSample = 0;
        t.latchSent = 0;
        t.timingSent = 0;
        t.new10s = t.repeat10s = t.skip10s = t.mismatch10s = 0;
        t.relatch10s = 0;
        t.synthGuard10s = 0;
        t.synthRaceFix10s = 0;
        t.guardTimeout10s = t.guardUnusable10s = 0;
        t.windowRolled = true;  // §VR-LATCH-RELATCH：這一格記的那一筆已經印在上面那一行（見 pcvrTimingRelatch）
        // §VR-LDIAG：同一個視窗的逐張量測接在 MTP10 後面印，但等這一格送出去（xrEndFrame 之後，見 frameThreadMain）
        // 才算、才印。A/B 是哪一邊先記下來（下面可能換邊）
        m_LatchDiag.logDue = true;
        m_LatchDiag.logAb = t.abOn;
        if (m_Options.pcvrLatchAbSec > 0) {
            // §VR-LATCH A/B：這一邊跑滿了就換邊（[VIPLE-VR-MTP10] 與 [VIPLE-VR-LDIAG] 印的都是剛結束的視窗用的那一邊）。
            // 視窗是 10 s 一個，所以實際的切換間隔是 10 s 的整數倍
            t.abElapsedSec += secs;
            if (t.abElapsedSec >= static_cast<double>(m_Options.pcvrLatchAbSec)) {
                t.abElapsedSec = 0.0;
                t.abOn = !t.abOn;
                pcvrApplyAb();
            }
        }
    }
}

// §VR-LATCH A/B：把「受切換控制的開關這一刻開不開」（pcvrAbActive）推給別的執行緒的唯一出口。bringUp 成功後、
// frame thread 起跑前呼叫一次，之後每次換邊（上面的 10 s 區塊）在 frame thread 呼叫一次。frame thread 自己的功能
// （relatch、等待）在用到的地方直接讀那個條件，不經這裡。decoder 與影像 render thread 那一側的開關之後接在這裡：
// 寫各自的 atomic，那一側每張串流影像開頭讀一次、整張沿用。目前還沒有這種開關，所以沒有東西要推。
void XrContext::pcvrApplyAb()
{
}

// §VR-LATCH-WAIT 的 runtime 防護：frame thread，每秒一次（等待開著才呼叫）。「等這一格的影像」讓 frame thread 每一格
// 的長短不一；runtime 不接受的話會把提前量加大、整幀往後排（延後 8 ms 那一場：predictAhead 在 26～37 ms 之間跳，
// 開始漏幀）。predictAhead 連 2 秒比基準（bring-up 3 s 之後看過的最小值）高過半個週期，或最近 10 s XR 漏了 3 幀以上，
// 就把等待暫停一段時間；冷卻由 60 s 起每次加倍、上限 480 s，結束後自動恢復，沒有整場停用。
void XrContext::pcvrWaitGuard(uint64_t nowNs, uint64_t periodNs, uint32_t xrMissedTotal)
{
    auto& t = m_PcvrTiming;
    if (nowNs - m_BringUpNs >= 3000000000ull && m_PredictAheadNs > 0 &&
        (t.waitPaBaseNs == 0 || m_PredictAheadNs < t.waitPaBaseNs)) {
        t.waitPaBaseNs = m_PredictAheadNs;  // 等待關著的那一邊、冷卻期間也照樣更新
    }
    const uint32_t missedDelta = t.waitMissedInit ? xrMissedTotal - t.waitMissedLast : 0u;
    t.waitMissedLast = xrMissedTotal;
    t.waitMissedInit = true;
    auto clearWindow = [&t]() {
        std::fill(std::begin(t.waitMissed), std::end(t.waitMissed), 0u);
        t.waitPaHighRun = 0;
    };
    const bool active = (m_Options.pcvrLatchAbSec == 0 || t.abOn) && nowNs >= t.waitOffUntilNs;
    if (!active) {
        clearWindow();  // 沒在等的時候（A/B 的另一邊、冷卻中）發生的事不算在等待頭上
        return;
    }
    t.waitMissed[t.waitMissedIdx++ % 10u] = missedDelta;
    uint32_t missed10 = 0;
    for (uint32_t m : t.waitMissed) {
        missed10 += m;
    }
    const bool paHigh = t.waitPaBaseNs > 0 && m_PredictAheadNs > t.waitPaBaseNs + static_cast<int64_t>(periodNs / 2);
    t.waitPaHighRun = paHigh ? t.waitPaHighRun + 1 : 0;
    if (t.waitPaHighRun >= 2 || missed10 >= 3) {
        t.waitOffUntilNs = nowNs + static_cast<uint64_t>(t.waitCooldownSec) * 1000000000ull;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] wait paused %d s (predictAhead %.1f ms, missed %u)",
                    static_cast<int>(t.waitCooldownSec), static_cast<double>(m_PredictAheadNs) / 1e6, missed10);
        t.waitCooldownSec = (std::min)(t.waitCooldownSec * 2u, 480u);
        clearWindow();
    }
}

// §VR-LDIAG：10 s 一行，每 6 個視窗另印一行 gpu-by-phase。pcvrTimingTick 的 10 s 區塊（印 [VIPLE-VR-MTP10] 的那一格）
// 設 logDue，frame thread 在那一格送出（xrEndFrame）之後呼叫：兩行的視窗相同，都含那一格。
//  - late／lateShift／gap／early／catchup：見 xrlatchstats.h 檔頭與 xrlatch::Counters。late、gap 是串流幀數，其餘是
//    顯示格數（半速時一張佔兩格）；gap 也包含到了 client 卻沒發布的影像（對 10s video 的 overwritten 等）；
//    frame thread 自己漏格不會產生計數。
//  - held／heldMiss：render 時間比典型值（上一秒的 p25，rtyp）多 1 ms 以上的張數＝被頭盔 GPU 的忙碌期卡住；
//    其中差不到 1.5 ms 就趕得上前一個 latch 的是 heldMiss。
//  - age：每個顯示格的內容年齡（含重複的格；補幀開著時合成的那一格也算成重複，見 pcvrTimingOnLatch）。
//  - slackPub：每張影像（含被跳過的）發布到「第一個挑得到它的 latch」還有多久，250 µs 一格；第 0 格附近＝險過，
//    接近一個週期的那幾格＝剛錯過上一個 latch。尾端的 0 省略。
//  - events 起的那一段：不看 Classifier 基準的晚到計數，見 latchWaitTail。late／lateShift／early 的分法靠基準，
//    而基準在每場開頭與事件多的場次會停在另一邊（那時晚到的影像全記成 early、lateMax 是 0）；這一段不受影響。
void XrContext::pcvrLatchDiagLog()
{
    auto& d = m_LatchDiag;
    const xrlatch::Counters c = d.cls.take();
    QString hist;
    int last = 63;
    while (last >= 0 && d.hist[last] == 0) {
        last--;
    }
    for (int i = 0; i <= last; i++) {
        if (i > 0) {
            hist += QLatin1Char(',');
        }
        hist += QString::number(d.hist[i]);
    }
    if (hist.isEmpty()) {
        hist = QStringLiteral("-");
    }
    uint32_t wakeMax = 0;
    for (uint32_t v : d.wake2latch) {
        wakeMax = (std::max)(wakeMax, v);
    }
    // §VR-LATCH-WAIT：設定了等待才印——實際生效的上限（延後＋等待 ≤ 6 ms，可能是 0）、這 10 s 等了幾格、
    // 其中等到新影像的、等到逾時的
    auto& t = m_PcvrTiming;
    const QByteArray waitTail =
        m_Options.pcvr && !m_Options.pcvrSynth && m_Options.pcvrLatchWaitUs > 0
            ? QString(" wait=%1 ms waited=%2 saved=%3 timeout=%4")
                  .arg(pcvrLatchWaitEffUs() / 1000.0, 0, 'f', 2)
                  .arg(t.waited10s)
                  .arg(t.waitSaved10s)
                  .arg(t.waitTimeout10s)
                  .toUtf8()
            : QByteArray();
    t.waited10s = 0;
    t.waitSaved10s = 0;
    t.waitTimeout10s = 0;
    // 不看 Classifier 基準的那一段（events 起）接在最後面，既有欄位的位置不動
    const std::string lateTail = latchWaitTail(c);
    // §VR-LATCH-FLIGHT：設定了才印（沒設定時這一行和原本逐字相同）——實際生效的上限（整場不作用時 0.00）、這 10 s
    // 等了幾格、等到的、逾時的、有一張在途卻沒等的各種原因、每次等了多久、防護是不是暫停中、GPU 時間的典型值
    // （組字串在 xrflight.h，有自測）
    std::string flightTail;
    if (m_Options.pcvr && m_Options.pcvrLatchFlightUs > 0) {
        // 顯示不是 120 Hz 時一格都不等（spanMax 給 0），上限照「不作用」印 0.00
        flightTail = m_Flight.win.tail(m_Flight.rate120 ? pcvrLatchFlightEffUs() : 0u, m_Flight.guard.paused(steadyNowNs()),
                                       m_Flight.gTypUs);
    }
    m_Flight.win.clear();
    m_AsyncLog.postf(
                     "[VIPLE-VR-LDIAG] 10s late=%u lateShift=%u gap=%u early=%u catchup=%u lateMax=%u us | held=%u heldMiss=%u rtyp=%u us "
                     "pubLag p50/p95=%u/%u us | wake2latch p50/p95/max=%u/%u/%u us latchPhase p50=%u us | "
                     "age p50/p95/p99=%.1f/%.1f/%.1f ms | slackPub(250us)=%s%s%s%s%s",
                     c.late, c.lateShift, c.gap, c.early, c.catchup, c.lateMaxUs, d.held10s, d.heldMiss10s, d.rtypUs,
                     pctOf(d.pubLag, 0.50), pctOf(d.pubLag, 0.95), pctOf(d.wake2latch, 0.50), pctOf(d.wake2latch, 0.95), wakeMax,
                     pctOf(d.latchPhase, 0.50), pctOf(d.age10s, 0.50) / 1000.0, pctOf(d.age10s, 0.95) / 1000.0,
                     pctOf(d.age10s, 0.99) / 1000.0, qUtf8Printable(hist), waitTail.constData(), lateTail.c_str(), flightTail.c_str(),
                     // §VR-LATCH A/B：這個視窗是哪一邊（和同一輪的 [VIPLE-VR-MTP10] 相同；10 s 區塊在換邊之前記下來的）
                     m_Options.pcvrLatchAbSec > 0 ? (d.logAb ? " ab=1" : " ab=0") : "");
    std::fill(std::begin(d.hist), std::end(d.hist), 0u);
    d.pubLag.clear();
    d.wake2latch.clear();
    d.latchPhase.clear();
    d.age10s.clear();
    d.held10s = 0;
    d.heldMiss10s = 0;
    if (++d.windows % 6 == 0) {
        // 到達相位＝影像 render thread 開始處理這一張的時刻，落在顯示格點之後多久（對週期取餘）。某一段相位的平均
        // render 時間明顯比其他段長，就是頭盔 GPU 的忙碌期；那幾格的 max 是被卡住的影像最晚多久做完
        QString s;
        for (int b = 0; b < 64; b++) {
            if (d.phN[b] == 0) {
                continue;
            }
            s += QStringLiteral(" %1:%2/%3/%4")
                     .arg(b * 0.25, 0, 'f', 2)
                     .arg(d.phN[b])
                     .arg(d.phSum[b] / d.phN[b])
                     .arg(d.phMax[b]);
        }
        m_AsyncLog.postf(
                         "[VIPLE-VR-LDIAG] 60s gpu-by-phase (250 us bins after the display grid; n/avgUs/maxUs)%s",
                         s.isEmpty() ? " -" : qUtf8Printable(s));
        std::fill(std::begin(d.phN), std::end(d.phN), 0u);
        std::fill(std::begin(d.phSum), std::end(d.phSum), static_cast<uint64_t>(0));
        std::fill(std::begin(d.phMax), std::end(d.phMax), 0u);
    }
}

// §VR-XRLOOP：10 s 一行，和 [VIPLE-VR-LDIAG] 10s 同一格印、排在它後面（同一個視窗、同一個 ab=；每第 6 個視窗中間
// 隔著 pcvrLatchDiagLog 印的那一行 60s gpu-by-phase，所以配對要找「前一行 LDIAG 10s」）。frame loop 每一格的時刻；
// 相位都是 LDIAG 的座標（原點是預測顯示時刻的格點；換成距 vblank 多久見 xrphase.h）。
//  - wakePhase：xrWaitFrame 返回的相位（p50 是環狀的中位數；p95、max 從 p50 往晚的方向數，晚到繞過格點的那一格會
//    超過一個週期）。latchLead／endLead：挑影像／xrEndFrame 返回的那一刻到這一格的預測顯示時刻
//    還有多久；p05 與 min 是最晚的那幾格。span：xrWaitFrame 返回 → xrEndFrame 返回（runtime 自己記的
//    ApplicationTime CPU 最貼近這一段）。
//  - beginCall／endCall：xrBeginFrame、xrEndFrame 這兩個呼叫本身花多久。
//  - ahead：這一格的預測顯示時刻 − xrWaitFrame 返回當下的 XrTime，逐格的值（[VIPLE-XR] 10s pcvr 的 predictAhead 是
//    平滑過的）；runtime 把預測往後推一格時 max 會直接多一個週期。沒有時間換算擴充時是估計值，行尾標 (approx)。
//  - waitShort：相鄰兩次 xrWaitFrame 返回的間隔不到半格的次數（正常是 0）。
//  - chain：延遲鏈——dec（解碼：DU 進佇列到解出，每秒中位數的中位數）＋render（影像 render thread 開始處理到 GPU
//    做完）＋slack（GPU 做完到挑影像）＋lead（挑影像到預測顯示時刻），各項的 p50 與四項的和。每一項都是微秒解析度、
//    可以相加；沒有含的只有解碼幀轉手與在 mailbox 裡等的時間。同一場裡比延遲看它，不看 [VIPLE-VR-MTP10] 的 p50——
//    鎖相（--vr-track-lock）開著時追蹤樣本取在顯示格點上，那個數字只會一次跳半個週期。這個視窗沒有樣本的那一項
//    印 -，少任何一項和也印 -。
//  - tail：上一格的 xrEndFrame 返回 → 這一格呼叫 xrWaitFrame，frame thread 在兩格之間花多久（見 pcvrLoopDiag）。
//    每 10 s 印這幾行的那一格工作最多，而它的 tail 要到下一格才量得到，所以算在下一個視窗（下一行）的 max 裡。
//    量測本身有沒有擠到下一次放行就看它：max 接近頭盔上的餘裕（約 1.7 ms）＝那一格會晚放行。
void XrContext::pcvrLoopDiagLog()
{
    auto& d = m_LoopDiag;
    // 一個視窗掃一遍、要幾個分位數就取幾個（位置和 pctOf 相同）。這裡一共十幾個，逐一 nth_element 太久，見 RankScan
    xrphase::RankScan& r = d.rank;
    auto u32 = [](int64_t v) { return static_cast<uint32_t>((std::max<int64_t>)(0, (std::min<int64_t>)(v, 0xffffffffll))); };
    // wakePhase 是相位，相位是環（見 xrphase::phaseCut）：p50 取環狀的中位數、折回 [0, 週期)；p95 與 max 接在 p50 後面
    // 往晚的方向數、不折回——晚到繞過格點的那一格會讓 max 超過一個週期，不會折成一個很小的數字而看不出來
    r.scan(d.wakePhaseUs);
    const xrphase::PhaseCut wakeCut = xrphase::phaseCut(d.wakePhaseUs, d.phasePeriodUs);
    const int64_t wake50 = xrphase::phaseAtFromCut(r, wakeCut, d.phasePeriodUs, 0.50);
    const int64_t wakeFolded = d.phasePeriodUs != 0 ? wake50 % static_cast<int64_t>(d.phasePeriodUs) : wake50;
    const uint32_t wakeP50 = u32(wakeFolded);
    const uint32_t wakeP95 = u32(wakeFolded + (xrphase::phaseAtFromCut(r, wakeCut, d.phasePeriodUs, 0.95) - wake50));
    const uint32_t wakeMax = u32(wakeFolded + (xrphase::phaseAtFromCut(r, wakeCut, d.phasePeriodUs, 1.0) - wake50));
    r.scan(d.latchLeadUs);
    const uint32_t leadP50 = u32(r.at(0.50)), leadP05 = u32(r.at(0.05));
    r.scan(d.endLeadUs);
    const uint32_t endLeadP50 = u32(r.at(0.50)), endLeadP05 = u32(r.at(0.05)), endLeadMin = u32(r.minValue());
    r.scan(d.spanUs);
    const uint32_t spanP50 = u32(r.at(0.50)), spanP95 = u32(r.at(0.95)), spanMax = u32(r.maxValue());
    r.scan(d.endCallUs);
    const uint32_t endCallP50 = u32(r.at(0.50)), endCallP95 = u32(r.at(0.95)), endCallMax = u32(r.maxValue());
    r.scan(d.aheadUs);
    const uint32_t aheadP50 = u32(r.at(0.50)), aheadMin = u32(r.minValue()), aheadMax = u32(r.maxValue());
    r.scan(d.render10s);
    const uint32_t renderP50 = u32(r.at(0.50));
    r.scan(d.slack10s);
    const int32_t slackP50 = static_cast<int32_t>(r.at(0.50));
    r.scan(d.tailUs);
    const uint32_t tailP50 = u32(r.at(0.50)), tailMax = u32(r.maxValue());
    // §PERF-1113（量測）：挑影像 → 呼叫 xrEndFrame。每 100 ms／每秒／每 10 秒的記帳與送訊息還排在這一段裡，
    // 要不要搬到 xrEndFrame 之後先看這一欄的 p95／max 比 p50 多多少
    r.scan(d.latch2endUs);
    const uint32_t l2eP50 = u32(r.at(0.50)), l2eP95 = u32(r.at(0.95)), l2eMax = u32(r.maxValue());
    // 延遲鏈：這個視窗沒有樣本的那一項印 -（不印 0.00，免得被當成一條正常、只是比較短的鏈）——解碼計時沒有樣本的
    // dec；一張新影像都沒挑到（影像停住、全被丟掉）時的 render 與 slack；每一格的預測顯示時刻都換算不出來時的 lead。
    // 少任何一項，總和就沒有意義，也印 -
    char decText[24] = "-", renderText[24] = "-", slackText[24] = "-", leadText[24] = "-", sumText[24] = "-";
    const bool haveDec = !d.dec1s.empty();
    const bool haveRender = !d.render10s.empty() && !d.slack10s.empty();  // 這兩個是成對推的
    const bool haveLead = !d.latchLeadUs.empty();
    uint32_t decP50 = 0;
    if (haveDec) {
        r.scan(d.dec1s);
        decP50 = u32(r.at(0.50));
        std::snprintf(decText, sizeof(decText), "%.2f", decP50 / 1000.0);
    }
    if (haveRender) {
        std::snprintf(renderText, sizeof(renderText), "%.2f", renderP50 / 1000.0);
        std::snprintf(slackText, sizeof(slackText), "%.2f", slackP50 / 1000.0);
    }
    if (haveLead) {
        std::snprintf(leadText, sizeof(leadText), "%.2f", leadP50 / 1000.0);
    }
    if (haveDec && haveRender && haveLead) {
        std::snprintf(sumText, sizeof(sumText), "%.2f",
                      static_cast<double>(xrphase::chainSumUs(decP50, renderP50, slackP50, leadP50)) / 1000.0);
    }
    m_AsyncLog.postf(
                     "[VIPLE-VR-XRLOOP] 10s order=legacy | wakePhase p50/p95/max=%u/%u/%u us | latchLead p50/p05=%.2f/%.2f ms "
                     "endLead p50/p05/min=%.2f/%.2f/%.2f ms | span p50/p95/max=%u/%u/%u us | beginCall max=%u us "
                     "endCall p50/p95/max=%u/%u/%u us | ahead p50/min/max=%.2f/%.2f/%.2f ms%s | waitShort=%u | "
                     "chain dec/render/slack/lead p50=%s/%s/%s/%s ms sum=%s ms | tail p50/max=%u/%u us"
                     " logCost ldiag/loop/stats=%u/%u/%u us statsBy xr/video/pcvr/input=%u/%u/%u/%u us"
                     " | latch2end p50/p95/max=%u/%u/%u us%s",
                     wakeP50, wakeP95, wakeMax, leadP50 / 1000.0, leadP05 / 1000.0, endLeadP50 / 1000.0, endLeadP05 / 1000.0,
                     endLeadMin / 1000.0, spanP50, spanP95, spanMax, d.beginCallMaxUs, endCallP50, endCallP95, endCallMax,
                     aheadP50 / 1000.0, aheadMin / 1000.0, aheadMax / 1000.0, m_TimeConv != nullptr ? "" : " (approx)", d.waitShort,
                     decText, renderText, slackText, leadText, sumText, tailP50, tailMax,
                     // §VR-LOGSPLIT：ldiag 是這一次量的（已經印完），loop、stats 是上一次的
                     d.logCostLdiagUs, d.logCostLoopUs, d.logCostStatsUs, d.statsByUs[0], d.statsByUs[1], d.statsByUs[2],
                     d.statsByUs[3], l2eP50, l2eP95, l2eMax,
                     // §VR-LATCH A/B：和同一輪的 [VIPLE-VR-LDIAG] 相同（10 s 區塊在換邊之前記下來的那一邊）
                     m_Options.pcvrLatchAbSec > 0 ? (m_LatchDiag.logAb ? " ab=1" : " ab=0") : "");
    d.wakePhaseUs.clear();
    d.latchLeadUs.clear();
    d.endLeadUs.clear();
    d.spanUs.clear();
    d.endCallUs.clear();
    d.aheadUs.clear();
    d.render10s.clear();
    d.slack10s.clear();
    d.dec1s.clear();
    d.tailUs.clear();
    d.latch2endUs.clear();
    d.beginCallMaxUs = 0;
    d.waitShort = 0;
}

#ifdef HAVE_XR_VIDEO
// §VR-LDIAG：frame thread，每一格在 xrEndFrame 與 frameEnded 之後呼叫。只量測：抄這一格之前發布的影像紀錄、
// 把這一格挑到的影像交給 xrlatch::Classifier 分類、記 latch 時刻本身的抖動。
//   latched＝這一格送出了串流影像的 projection layer，seq 是那張影像；latchNs＝挑影像的時刻（cpuT0）；
//   wakeNs＝xrWaitFrame 返回的時刻。
void XrContext::pcvrLatchDiag(bool latched, uint64_t seq, uint64_t latchNs, uint64_t wakeNs, XrTime predictedDisplayTime,
                              uint64_t periodNs)
{
    if (periodNs < 1000000ull || periodNs > 100000000ull) {
        return;  // 週期還沒有合理的值
    }
    auto& d = m_LatchDiag;
    const double T = static_cast<double>(periodNs) / 1000.0;
    const uint64_t latchUs = latchNs / 1000ull;
    // 顯示格點：這一格的預測顯示時刻（client steady 時鐘），其他時刻對它取相位
    const double gridUs = static_cast<double>(m_PcvrTiming.predictedDisplayClientNs / 1000ull);
    auto posmod = [T](double x) {
        x = std::fmod(x, T);
        return x < 0.0 ? x + T : x;
    };

    // 顯示格序號：用相鄰兩格預測顯示時間的差累加（差幾個週期就進幾格，frame thread 沒跑到的格也算）。
    // 不直接拿預測顯示時間除以週期：runtime 回報的週期是名目值，和實際的格距差幾十 ppm，直接除的商每隔幾分鐘
    // 會多進或少進一格，在邊界附近還會來回跳。
    const int64_t pdt = static_cast<int64_t>(predictedDisplayTime);
    if (d.lastPdt != 0) {
        const int64_t adv = static_cast<int64_t>(std::llround(static_cast<double>(pdt - d.lastPdt) / static_cast<double>(periodNs)));
        d.dispTick += (std::max)(adv, static_cast<int64_t>(1));
    }
    d.lastPdt = pdt;

    // 這一格「挑得到」的發布紀錄：有送影像層時＝序號不超過挑到的那一張（之後才發布的留給下一格）；沒有影像層時
    // 以時刻為準。一次最多抄 8 筆，平常只有 1 筆；frame thread 停過才會多，分幾次抄完。
    for (;;) {
        XrVideo::PubRec recs[8];
        const size_t n = m_Video->drainPublished(d.drainedSeq, latched ? UINT64_MAX : latchUs, recs, 8);
        size_t used = 0;
        for (; used < n; used++) {
            const XrVideo::PubRec& r = recs[used];
            if (latched && r.seq > seq) {
                break;
            }
            d.drainedSeq = r.seq;
            d.cls.onPublished(r.seq, r.pts90, r.pubUs, r.submitUs);
            const uint32_t render = static_cast<uint32_t>(
                (std::min<uint64_t>)(r.gpuEndUs > r.arriveUs ? r.gpuEndUs - r.arriveUs : 0, 0xffffffffu));
            // 在 latch 與 current() 之間發布的那一張也被挑到了：餘裕算 0
            const uint64_t slackPub = latchUs > r.pubUs ? latchUs - r.pubUs : 0;
            d.hist[(std::min<uint64_t>)(slackPub / 250ull, 63)]++;
            d.pubLag.push_back(static_cast<uint32_t>((std::min<uint64_t>)(r.pubUs > r.gpuEndUs ? r.pubUs - r.gpuEndUs : 0, 0xffffffffu)));
            const int b = static_cast<int>(posmod(static_cast<double>(r.arriveUs) - gridUs) / 250.0) % 64;
            d.phN[b]++;
            d.phSum[b] += render;
            d.phMax[b] = (std::max)(d.phMax[b], render);
            if (d.rtypUs != 0 && render > d.rtypUs + 1000u) {
                d.held10s++;
                if (static_cast<double>(slackPub) + 1500.0 >= T) {
                    d.heldMiss10s++;
                }
            }
            d.render1s.push_back(render);
        }
        if (used < 8) {
            break;  // 抄完了，或後面的還沒輪到
        }
    }
    if (latched) {
        xrlatch::Tick tick;
        tick.dispTick = d.dispTick;
        tick.latchUs = latchUs;
        tick.seq = seq;
        tick.periodUs = T;
        d.cls.onTick(tick);
    }
    d.wake2latch.push_back(static_cast<uint32_t>((std::min<uint64_t>)(latchNs > wakeNs ? (latchNs - wakeNs) / 1000ull : 0, 0xffffffffu)));
    d.latchPhase.push_back(static_cast<uint32_t>(posmod(static_cast<double>(latchUs) - gridUs)));

    // 每秒：這一秒 render 時間的 p25 當「沒被卡住」的典型值
    if (d.secStartNs == 0) {
        d.secStartNs = latchNs;
    }
    else if (latchNs - d.secStartNs >= 1000000000ull) {
        d.secStartNs = latchNs;
        if (!d.render1s.empty()) {
            d.rtypUs = pctOf(d.render1s, 0.25);
        }
        d.render1s.clear();
    }
}

// §VR-XRLOOP：frame thread，每一格緊接在 pcvrLatchDiag 之後呼叫（這一格已經送出去）。只量測，見 pcvrLoopDiagLog。
//   wakeNs＝xrWaitFrame 返回、latchNs＝挑影像（cpuT0）、endCallNs／endNs＝xrEndFrame 這個呼叫的前、後。
void XrContext::pcvrLoopDiag(uint64_t wakeNs, uint64_t latchNs, uint64_t endCallNs, uint64_t endNs, uint64_t periodNs)
{
    if (periodNs < 1000000ull || periodNs > 100000000ull) {
        return;  // 週期還沒有合理的值（同 pcvrLatchDiag）
    }
    auto& d = m_LoopDiag;
    auto sat32 = [](uint64_t v) { return static_cast<uint32_t>((std::min<uint64_t>)(v, 0xffffffffu)); };
    // 這一格自己的預測顯示時刻（client steady 時鐘），pcvrAfterWaitFrame 在這一格開頭記的。有時間換算擴充、這一格卻
    // 換不出來的話，它只是「返回後約兩個週期」的估計值：對它算的相位與提前量都不記，免得把 min／max 拉成假的
    // （沒有擴充時每一格都是估計值，照記，行尾標 approx）
    const uint64_t pdtNs = m_PcvrTiming.predictedDisplayClientNs;
    if (d.frameAheadExact || m_TimeConv == nullptr) {
        d.phasePeriodUs = sat32(periodNs / 1000ull);  // 印的時候要知道相位是對哪個週期取的（環狀的分位數）
        d.wakePhaseUs.push_back(xrphase::phaseUs(wakeNs / 1000ull, pdtNs / 1000ull, d.phasePeriodUs));
        d.latchLeadUs.push_back(sat32(pdtNs > latchNs ? (pdtNs - latchNs) / 1000ull : 0));
        d.endLeadUs.push_back(sat32(pdtNs > endNs ? (pdtNs - endNs) / 1000ull : 0));
        d.aheadUs.push_back(sat32(d.frameAheadNs > 0 ? static_cast<uint64_t>(d.frameAheadNs) / 1000ull : 0));
    }
    d.spanUs.push_back(sat32(endNs > wakeNs ? (endNs - wakeNs) / 1000ull : 0));
    d.endCallUs.push_back(sat32(endNs > endCallNs ? (endNs - endCallNs) / 1000ull : 0));
    d.latch2endUs.push_back(sat32(endCallNs > latchNs ? (endCallNs - latchNs) / 1000ull : 0));  // §PERF-1113（量測）
    d.beginCallMaxUs = (std::max)(d.beginCallMaxUs, sat32(m_DiagBeginNs / 1000ull));
    if (d.lastWakeNs != 0 && wakeNs > d.lastWakeNs && wakeNs - d.lastWakeNs < periodNs / 2) {
        d.waitShort++;
    }
    d.lastWakeNs = wakeNs;
    // tail：上一格的 xrEndFrame 返回 → 這一格呼叫 xrWaitFrame。frame thread 在兩格之間做的事都算在裡面：frameEnded、
    // 這裡與 pcvrLatchDiag 的記帳、每 10 s 印的那幾行、pollEvents、xrSyncActions。它吃掉的是「回到 xrWaitFrame 到下一次
    // 放行」的餘裕（頭盔上 p50 約 1.7 ms）——吃完的那一格會晚放行。不必另外取時鐘：呼叫 xrWaitFrame 的時刻＝返回的
    // 時刻 − 這個呼叫擋住的時間（m_DiagWaitNs）。只算緊鄰的兩圈；中間有沒送出影像的圈（session 沒在跑、xrWaitFrame
    // 或 xrBeginFrame 失敗）就不算，那不是記帳花的時間
    const uint64_t waitCallNs = wakeNs > m_DiagWaitNs ? wakeNs - m_DiagWaitNs : 0;
    if (d.lastEndNs != 0 && d.lastEndLoop + 1 == d.loopNo && waitCallNs > d.lastEndNs) {
        d.tailUs.push_back(sat32((waitCallNs - d.lastEndNs) / 1000ull));
    }
    d.lastEndNs = endNs;
    d.lastEndLoop = d.loopNo;
}

// §VR-LATCH-FLIGHT：frame thread，延後睡完、控制器快照之後、xrBeginFrame 之前呼叫（flight 生效、這一格要算圖、有影像
// 路徑才呼叫）。不持任何鎖：等的時候絕對不可以持 m_QueueMutex，影像 render thread 要它才 release 得出去；flightInfo()
// 與 waitNewerThan() 自己拿 XrVideo 的 m_SwMutex。
//   wakeNs＝這一格 xrWaitFrame 返回的時刻；periodNs＝顯示週期（0＝runtime 沒給）；capUs＝上限（pcvrLatchFlightEffUs）。
// 要不要等由 xrflight::decide 判斷（四個條件與順序見 xrflight.h），這裡負責把輸入備齊：
//  - 這一邊開不開：同場切換只有一個主人，直接讀 pcvrAbActive()；防護暫停中也算關。關著時整段不做（不多拿一次鎖）。
//  - 最晚等到 xrWaitFrame 返回後 kLatchSpanMaxUs。那個數字只在 120 Hz 量過：顯示不是 120 Hz 的格給 0（一律沒有空間，
//    記在 noRoom），連續夠久就印一次說明。
//  - 這一格會不會印 10 秒行：印的那一格在 xrEndFrame 之後要多做零點幾毫秒到一毫秒（排序、組字串、輸出），回到
//    xrWaitFrame 本來就最晚，再晚交幀會貼到 runtime 的放行點（2026-10-11 量到餘裕最小的幾乎都是這一格）。旗標
//    （m_LatchDiag.logDue）要到這一格稍後才設，所以用兩個 10 秒視窗的起點預測：[VIPLE-VR-MTP10]／[VIPLE-VR-LDIAG]／
//    [VIPLE-VR-XRLOOP] 那一組（pcvrTimingTick）與 maybeLogStats 的那一組——各自計時、多半同一格、不保證。往前看
//    一個顯示週期：每個視窗少等一兩格，換來不必猜這一格還要多久才走到那兩個判斷。
// 等到或逾時之後照原本的流程往下走（xrBeginFrame → 挑影像）；等到的話 current() 挑到的就是新的那一張。
void XrContext::pcvrFlightWait(uint64_t wakeNs, uint64_t periodNs, uint32_t capUs)
{
    auto& f = m_Flight;
    const uint64_t nowNs = steadyNowNs();
    const uint32_t periodUs = static_cast<uint32_t>((std::min<uint64_t>)(periodNs / 1000ull, 0xffffffffu));
#ifdef Q_OS_ANDROID
    const bool rate120 = false;
#else
    const bool rate120 = xrphase::is120Hz(periodUs);
#endif
    f.rate120 = rate120;
    const uint32_t kOffRateFrames = 600;  // 120 Hz 的 5 秒：開場更新率還在切換的那一小段不算
    if (rate120) {
        f.offRateRun = 0;
    }
    else if (periodUs != 0 && !f.offRateLogged && ++f.offRateRun >= kOffRateFrames) {
        f.offRateLogged = true;
        f.offRateLogUs = periodUs;  // 這裡不印 log，pcvrFlightAfterFrame 印
    }
    if (!pcvrAbActive() || f.guard.paused(nowNs)) {
        return;  // xrflight::Why::Off
    }
    if (f.pending.seq != 0) {
        // 上一筆還沒對到的話先對一次：下面可能要記新的一筆（多半是上一格送出之後已經發布了）
        pcvrFlightResolvePending(nowNs / 1000ull);
    }
    const uint64_t lookNs = (std::max<uint64_t>)(5000000ull, (std::min<uint64_t>)(periodNs, 20000000ull));
    xrflight::Input in;
    in.active = true;
    in.busy = xrflight::windowDue(nowNs, m_PcvrTiming.mtpWindowStartNs, kStatsWindowNs, lookNs) ||
              xrflight::windowDue(nowNs, m_StatsWindowStartNs, kStatsWindowNs, lookNs);
    in.nowUs = nowNs / 1000ull;
    in.wakeUs = wakeNs / 1000ull;
    // xrWaitFrame 擋住了多久（frameThreadMain 量的）：幾乎沒擋住＝上一格晚回、這一格返回得晚，不等（xrflight::kMinWakeBlockUs）
    in.wakeBlockedUs = static_cast<uint32_t>((std::min<uint64_t>)(m_DiagWaitNs / 1000ull, 0xfffffffeull));
    in.capUs = capUs;
    in.spanMaxUs = rate120 ? kLatchSpanMaxUs : 0u;
    in.shownSeq = f.shown.seq;
    in.shownCount = f.shown.count;
    in.streamDiv = static_cast<uint32_t>((std::max)(1, m_PcvrStreamDiv.load(std::memory_order_relaxed)));
    m_Video->flightInfo(&in.latestSeq, &in.flightSeq, &in.flightSubmitUs);
    in.gTypUs = f.gTypUs = m_Video->gpuTypUs();
    const xrflight::Decision d = xrflight::decide(in);
    if (d.why != xrflight::Why::Wait) {
        f.win.note(d.why);
        // 量測：判成太遠、而且不是卡住的那一種（照典型值上限內做不完）→ 記下來，看它其實晚「判斷＋上限」多少才發布
        const uint64_t elapsedUs = in.nowUs > in.flightSubmitUs ? in.nowUs - in.flightSubmitUs : 0;
        if (d.why == xrflight::Why::Far && elapsedUs + in.capUs < in.gTypUs) {
            if (f.pending.seq != 0) {
                f.win.notePending(f.pending, xrflight::Resolve::Unknown, 0);
            }
            f.pending = {in.flightSeq, in.nowUs + in.capUs, in.nowUs, true};
        }
        return;
    }
    const bool got = m_Video->waitNewerThan(in.latestSeq, d.deadlineUs);
    const uint64_t afterUs = steadyNowNs() / 1000ull;
    // 逾時的那一次醒來比截止時刻晚多少：定時等待準不準，10 秒行的 toLate
    const uint64_t lateByUs = (!got && afterUs > d.deadlineUs) ? afterUs - d.deadlineUs : 0;
    f.win.noteWait(got, static_cast<uint32_t>((std::min<uint64_t>)(afterUs > in.nowUs ? afterUs - in.nowUs : 0, 0xffffffffu)),
                   static_cast<uint32_t>((std::min<uint64_t>)(lateByUs, 0xffffffffu)));
    if (!got) {
        // 量測：逾時的那一張後來什麼時候發布（missBy）。這一格送出去之後才去對（pcvrFlightAfterFrame）
        if (f.pending.seq != 0) {
            f.win.notePending(f.pending, xrflight::Resolve::Unknown, 0);
        }
        f.pending = {in.flightSeq, d.deadlineUs, afterUs, false};
    }
}

void XrContext::pcvrFlightResolvePending(uint64_t nowUs)
{
    auto& f = m_Flight;
    XrVideo::PubRec rec = {};
    // 序號大於 seq−1 的第一筆就是那一張（如果已經發布）；發布紀錄只留 64 筆，太舊的找不到 → 50 ms 後算 unk
    const bool found = m_Video->drainPublished(f.pending.seq - 1, UINT64_MAX, &rec, 1) == 1 && rec.seq == f.pending.seq;
    uint32_t us = 0;
    const xrflight::Resolve r = xrflight::resolvePending(f.pending, found, rec.pubUs, nowUs, &us);
    if (r != xrflight::Resolve::Keep) {
        f.win.notePending(f.pending, r, us);
        f.pending = {};
    }
}

// §VR-LATCH-FLIGHT：frame thread，每一格送出去（xrEndFrame）之後呼叫。latched＝這一格真的送出了串流影像的 projection
// 而且 xrEndFrame 成功，seq 是那一張。不該在等待之前、或挑影像到 xrEndFrame 之間印的 log 也延後到這裡印
void XrContext::pcvrFlightAfterFrame(bool latched, uint64_t seq)
{
    auto& f = m_Flight;
    if (latched) {
        f.shown.onLatched(seq);
    }
    if (f.pending.seq != 0) {
        pcvrFlightResolvePending(steadyNowNs() / 1000ull);
    }
    if (f.pauseLogDue) {
        // 防護在這一格的 1 Hz 區塊觸發了（見 pcvrTimingTick）；冷卻結束時自動恢復，不另外印
        f.pauseLogDue = false;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-LDIAG] flight paused %u s (predictAhead %.2f ms, missed %u)",
                    f.guard.lastPauseSec(), static_cast<double>(f.guard.lastAheadNs()) / 1e6, f.guard.lastMissed());
    }
    if (f.offRateLogUs != 0) {
        // 一場只印一次。每一格都重新判斷，之後回到 120 Hz 就照常作用
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-LDIAG] latch flight %.2f ms ignored: the display period is %u us, not 120 Hz (the %.1f ms limit was only measured at 120 Hz)",
                    pcvrLatchFlightEffUs() / 1000.0, f.offRateLogUs, kLatchSpanMaxUs / 1000.0);
        f.offRateLogUs = 0;
    }
}
#endif

// §FLAT-SYNTH（2026-12-27）：預測顯示時刻換算成 client steady 時鐘；pcvrAfterWaitFrame 與平面桌面顯示格點共用
XrContext::DisplayGridTiming XrContext::calcDisplayGrid(XrTime predictedDisplayTime, uint64_t periodNs) const
{
    DisplayGridTiming t;
    t.steadyNow = steadyNowNs();
    XrTime xrNow = 0;
    int64_t ahead = static_cast<int64_t>(2 * periodNs);  // 沒有時間換算：約兩個顯示週期
    bool aheadExact = false;  // 這一格的 ahead 是換算出來的，不是上面那個估計值
    if (nowXrTime(&xrNow) && predictedDisplayTime > xrNow) {
        ahead = static_cast<int64_t>(predictedDisplayTime - xrNow);
        aheadExact = true;
    }
    t.ahead = ahead;
    t.exact = aheadExact;
    return t;
}

// frame thread：把這一格的顯示格點交給 XrVideo（只量統計；PCVR 與平面桌面補幀共用）
void XrContext::applyVideoDisplayGrid(const DisplayGridTiming& t, uint64_t periodNs)
{
#ifdef HAVE_XR_VIDEO
    if (m_Video != nullptr) {
        // §VR-XRLOOP：影像 render thread 把送出、GPU 做完的時刻換成相位用的顯示格點（和 [VIPLE-VR-LDIAG] 的相位同一個
        // 原點；只進統計）。這一格的預測顯示時刻是換算出來的才給：換算不出來（或沒有時間換算擴充）時上面那個值只是
        // 「返回後兩個週期」，不在顯示的格點上，拿它算的相位與「會不會撞上合成器」的比例都是錯的——那時把格點拿掉，
        // 這一格發布的影像不記相位（10s video 行尾印 -）。週期還沒有合理的值也一樣
        const bool gridOk = t.exact && periodNs >= 1000000ull && periodNs <= 100000000ull;
        m_Video->setDisplayGrid(gridOk ? (t.steadyNow + static_cast<uint64_t>(t.ahead)) / 1000ull : 0ull,
                                gridOk ? static_cast<uint32_t>(periodNs / 1000ull) : 0u);
    }
#else
    (void) t;
    (void) periodNs;
#endif
}

// frame thread：xrWaitFrame 之後。更新「預測顯示時間 − 現在」的估計，並 locate 一次 HMD（frameloop 模式樣本）
void XrContext::pcvrAfterWaitFrame(XrTime predictedDisplayTime, uint64_t periodNs)
{
    const DisplayGridTiming grid = calcDisplayGrid(predictedDisplayTime, periodNs);
    const uint64_t steadyNow = grid.steadyNow;
    const int64_t ahead = grid.ahead;
    const bool aheadExact = grid.exact;
    // §VR-XRLOOP：這一格自己的值（下面的 m_PredictAheadNs 是平滑過的，runtime 偶爾多預測一格時看不出來）
    m_LoopDiag.frameAheadNs = ahead;
    m_LoopDiag.frameAheadExact = aheadExact;
    // M4a R3：預測顯示時間換成 client steady 時鐘（MTP 用）。沒有時間換算擴充時 ahead 是估計值（≈2 週期）
    m_PcvrTiming.predictedDisplayClientNs = steadyNow + static_cast<uint64_t>(ahead);
#ifdef HAVE_XR_VIDEO
    applyVideoDisplayGrid(grid, periodNs);
#endif
    // §REVIEW-1119：aheadExact 為 false 時，上面的時刻只是「返回後約兩個週期」的估計，不在顯示格點上。
    // 影像路徑已經用 gridOk 排除；這裡漏掉的話，追蹤鎖相會跟著估計值走。
    if (m_Options.pcvrTrackLock && aheadExact && m_TimeConv != nullptr && periodNs > 0) {
        // §VR-TRACK-LOCK：預測的顯示時刻是 runtime 排好的等間隔格點，拿它當追蹤樣本的節拍
        VrTrackingSender::setDisplayGrid(m_PcvrTiming.predictedDisplayClientNs, periodNs);
    }
    m_PredictAheadNs = m_PredictAheadNs == 0 ? ahead : (m_PredictAheadNs * 7 + ahead) / 8;
    if (m_TrackSpace == XR_NULL_HANDLE || m_ViewSpace == XR_NULL_HANDLE) {
        return;
    }
    XrSpaceVelocity vel = xrStruct<XrSpaceVelocity>(XR_TYPE_SPACE_VELOCITY);
    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
    loc.next = &vel;
    const XrResult viewLoc = xrLocateSpace(m_ViewSpace, m_TrackSpace, predictedDisplayTime, &loc);
#ifdef Q_OS_ANDROID
    // §VIPLE-QUEST-P3：這一格 locate 的 locationFlags（頭盔拿下的證據；0xffff…＝呼叫失敗）
    m_LastSpaceFlags.store(viewLoc == XR_SUCCESS ? static_cast<uint64_t>(loc.locationFlags) : ~0ull,
                           std::memory_order_relaxed);
#endif
    if (XR_FAILED(viewLoc)) {
        return;
    }
    {
        // §VIPLE-QUEST-P3：位置無效或全零（頭盔拿下）時不更新，維持最後一筆有效姿態。
        // §REVIEW-1213 H26：原本只有 Android 擋；Frame／SteamVR 也一樣要求 POSITION_VALID，並拒絕 NaN／Inf
        const float p[3] = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
        const float r[4] = {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
        if (!XrPoseGuard::hmdPoseUsable((loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0,
                                        (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0, p, r)) {
            return;
        }
    }
    HmdSample s;
    s.valid = true;
    s.pos[0] = loc.pose.position.x;
    s.pos[1] = loc.pose.position.y;
    s.pos[2] = loc.pose.position.z;
    s.rot[0] = loc.pose.orientation.x;
    s.rot[1] = loc.pose.orientation.y;
    s.rot[2] = loc.pose.orientation.z;
    s.rot[3] = loc.pose.orientation.w;
    if (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
        s.linVel[0] = vel.linearVelocity.x;
        s.linVel[1] = vel.linearVelocity.y;
        s.linVel[2] = vel.linearVelocity.z;
    }
    if (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) {
        s.angVel[0] = vel.angularVelocity.x;
        s.angVel[1] = vel.angularVelocity.y;
        s.angVel[2] = vel.angularVelocity.z;
    }
    s.predictNs = static_cast<uint64_t>(std::max<int64_t>(ahead, 0));
    s.displayTime = static_cast<int64_t>(predictedDisplayTime);
    // dev（--vr-synthetic-hmd）：§VR-POSEERR 的基準改用合成的頭部軌跡在這一格顯示時刻的值。顯示時刻用上面換成 client
    // 單調時鐘的那一個（MTP 也用它），和 tracking 來源算樣本用的是同一個時鐘、同一個起點；這一格換不出來
    // （aheadExact＝false，只有估計值）就沒有基準，軌跡不加點、pcvrPoseErr 也不算這一格
    const int synthMotion = m_SynthRefMotion.load(std::memory_order_acquire);
    if ((synthMotion >= 0) != m_PoseRefSynth) {
        // 換基準：之前記的軌跡、還沒估的幀、視窗裡的統計都是對另一種基準量的，不能混著用
        m_PoseRefSynth = synthMotion >= 0;
        m_PoseTrailHead = 0;
        m_PoseTrailCount = 0;
        m_PosePendingHead = 0;
        m_PosePendingCount = 0;
        m_PoseErrPosMm.clear();
        m_PoseErrRotDeg.clear();
        m_PoseLagMs.clear();
        m_PoseLag1s.clear();
    }
    m_PoseRefSynthOk = false;
    if (m_PoseRefSynth && aheadExact) {
        VrSyntheticHeadTrack track;
        track.motion = static_cast<VrSyntheticMotion>(synthMotion);
        track.startNs = m_SynthRefStartNs.load(std::memory_order_relaxed);
        VIPLE_VR_POSE ref;
        track.poseAt(m_PcvrTiming.predictedDisplayClientNs, &ref);
        memcpy(m_PoseRefPos, ref.pos, sizeof(m_PoseRefPos));
        memcpy(m_PoseRefRot, ref.rot, sizeof(m_PoseRefRot));
        m_PoseRefSynthOk = true;
    }
    // §VR-POSEERR：顯示時頭部位置的軌跡（frame thread 專用）
    if (!m_PoseRefSynth || m_PoseRefSynthOk) {
        PoseTrailPoint& tp = m_PoseTrail[m_PoseTrailHead];
        tp.t = s.displayTime;
        for (int i = 0; i < 3; i++) {
            tp.pos[i] = m_PoseRefSynth ? m_PoseRefPos[i] : s.pos[i];
        }
        m_PoseTrailHead = (m_PoseTrailHead + 1) % kPoseTrailLen;
        m_PoseTrailCount = (std::min)(m_PoseTrailCount + 1, kPoseTrailLen);
    }
    std::lock_guard<std::mutex> lk(m_HmdMutex);
    m_Hmd = s;
}

bool XrContext::setPcvrSyntheticPoseRef(const VrSyntheticHeadTrack& track)
{
    if (!m_Options.pcvr || m_TimeConv == nullptr) {
        return false;
    }
    // 先存起點再存 motion：frame thread 看到 motion ≥ 0 才去讀起點
    m_SynthRefStartNs.store(track.startNs, std::memory_order_relaxed);
    m_SynthRefMotion.store(static_cast<int>(track.motion), std::memory_order_release);
    return true;
}

bool XrContext::sampleHmd(float pos[3], float rot[4], float linVel[3], float angVel[3], uint32_t* predictNs)
{
    XrTime xrNow = 0;
    if (m_SessionBegun.load() && m_TrackSpace != XR_NULL_HANDLE && m_ViewSpace != XR_NULL_HANDLE && nowXrTime(&xrNow)) {
        // thread 模式：當下 locate「現在＋預測提前量」
        const int64_t ahead = m_PredictAheadNs.load() > 0 ? m_PredictAheadNs.load() : 20000000;
        XrSpaceVelocity vel = xrStruct<XrSpaceVelocity>(XR_TYPE_SPACE_VELOCITY);
        XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        loc.next = &vel;
        const XrResult hmdLoc = xrLocateSpace(m_ViewSpace, m_TrackSpace, xrNow + ahead, &loc);
        const float qp[3] = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
        const float qr[4] = {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
        // §REVIEW-1213 H26：所有平台都要求 POSITION_VALID＋ORIENTATION_VALID、拒絕全零與 NaN／Inf
        const bool usable = XR_SUCCEEDED(hmdLoc) &&
                            XrPoseGuard::hmdPoseUsable((loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0,
                                                       (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0, qp, qr);
#ifdef Q_OS_ANDROID
        // §VIPLE-QUEST-P3：頭盔拿下（沒有人戴）時 runtime 可能只給方向、位置無效，或回全零的姿態。
        // 這種姿態送給 host 會讓遊戲鏡頭跳到地板或原點：擋下來回 false，由呼叫端維持最後一筆並清掉 PRESENCE。
        if (XR_SUCCEEDED(hmdLoc) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            if (!usable) {
                m_QuestPoseRejected.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            m_QuestPoseAccepted.fetch_add(1, std::memory_order_relaxed);
        }
#else
        // §REVIEW-1213 H26：其他平台不合格時往下走，回 frame loop 記的最後一筆有效姿態（m_Hmd），
        // 不把位置無效的樣本送給 host
        if (!usable) {
            static std::atomic<uint32_t> s_RejectedHmd{0};
            const uint32_t n = s_RejectedHmd.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1 || (n % 1000) == 0) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-VR-POSE] HMD pose without a valid position ignored (%u so far, flags=0x%llx) - keeping the last valid one",
                            n, static_cast<unsigned long long>(loc.locationFlags));
            }
        }
#endif
        if (usable) {
            pos[0] = loc.pose.position.x;
            pos[1] = loc.pose.position.y;
            pos[2] = loc.pose.position.z;
            rot[0] = loc.pose.orientation.x;
            rot[1] = loc.pose.orientation.y;
            rot[2] = loc.pose.orientation.z;
            rot[3] = loc.pose.orientation.w;
            const bool lv = (vel.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) != 0;
            const bool av = (vel.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) != 0;
            linVel[0] = lv ? vel.linearVelocity.x : 0.0f;
            linVel[1] = lv ? vel.linearVelocity.y : 0.0f;
            linVel[2] = lv ? vel.linearVelocity.z : 0.0f;
            angVel[0] = av ? vel.angularVelocity.x : 0.0f;
            angVel[1] = av ? vel.angularVelocity.y : 0.0f;
            angVel[2] = av ? vel.angularVelocity.z : 0.0f;
            // §REVIEW-1111（第二輪）：目標時間已經過了（ahead 是負的）就送 0，不要迴繞成 4 秒多
            *predictNs = static_cast<uint32_t>(std::clamp<int64_t>(ahead, 0, 0xffffffffll));
            return true;
        }
    }
    std::lock_guard<std::mutex> lk(m_HmdMutex);
    if (!m_Hmd.valid) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        pos[i] = m_Hmd.pos[i];
        linVel[i] = m_Hmd.linVel[i];
        angVel[i] = m_Hmd.angVel[i];
    }
    for (int i = 0; i < 4; i++) {
        rot[i] = m_Hmd.rot[i];
    }
    *predictNs = static_cast<uint32_t>(std::min<uint64_t>(m_Hmd.predictNs, 0xffffffffull));
    return true;
}

bool XrContext::seatedPose(float pos[3], float* yawRad) const
{
    float rot[4] = {};
    // §VR-SEATED-LOCAL（2026-10-30）：優先用 runtime 自己的坐姿零點＝LOCAL 空間原點在追蹤空間（STAGE）中的姿態。
    // SteamVR 把 OpenXR LOCAL 對到 seated universe，用 LOCAL 的遊戲（Pixel Dungeon VR）身高取決於這個零點；
    // 頭盔的 LOCAL 原點在眼睛高度，與 Steam 內建串流相同。高度不合理（< 0.5 m）或定位失敗才退回當下頭部姿態
    bool haveLocal = false;
    XrTime now = 0;
    if (m_LocalSpace != XR_NULL_HANDLE && m_TrackSpace != XR_NULL_HANDLE && nowXrTime(&now)) {
        XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (XR_SUCCEEDED(xrLocateSpace(m_LocalSpace, m_TrackSpace, now, &loc)) && (loc.locationFlags & need) == need &&
            loc.pose.position.y >= 0.5f) {
            pos[0] = loc.pose.position.x;
            pos[1] = loc.pose.position.y;
            pos[2] = loc.pose.position.z;
            rot[0] = loc.pose.orientation.x;
            rot[1] = loc.pose.orientation.y;
            rot[2] = loc.pose.orientation.z;
            rot[3] = loc.pose.orientation.w;
            haveLocal = true;
        }
    }
    if (!haveLocal) {
        float linVel[3] = {};
        float angVel[3] = {};
        uint32_t predictNs = 0;
        if (!const_cast<XrContext*>(this)->sampleHmd(pos, rot, linVel, angVel, &predictNs)) {
            return false;
        }
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-PLAYAREA] seated zero from %s: (%.3f, %.3f, %.3f)",
                haveLocal ? "LOCAL space" : "current head pose", pos[0], pos[1], pos[2]);
    if (std::isnan(pos[0]) || std::isnan(pos[1]) || std::isnan(pos[2])) {
        return false;
    }
    if (yawRad != nullptr) {
        const float x = rot[0], y = rot[1], z = rot[2], w = rot[3];
        const float siny = 2.0f * (w * y + x * z);
        const float cosy = 1.0f - 2.0f * (x * x + y * y);
        *yawRad = std::atan2(siny, cosy);
        if (std::isnan(*yawRad)) {
            *yawRad = 0.0f;
        }
    }
    return true;
}

void XrContext::sampleControllers(VIPLE_VR_TRACKING* sample)
{
    if (m_VrCtl == nullptr || !m_SessionBegun.load()) {
        return;
    }
    XrTime xrTime = 0;
    XrTime xrNow = 0;
    if (m_TimeConv != nullptr && nowXrTime(&xrNow)) {
        xrTime = xrNow + (m_PredictAheadNs.load() > 0 ? m_PredictAheadNs.load() : 20000000);
    }
    m_VrCtl->fill(sample, m_TrackSpace, xrTime);
}

bool XrContext::sampleEyeGaze(VIPLE_VR_TRACKING* sample)
{
    if (!m_EyeGazeSupported || !m_SessionBegun.load() || sample == nullptr) {
        return false;
    }
    XrSpace gazeSpace = m_VrCtl != nullptr ? m_VrCtl->eyeGazeSpace()
                      : (m_Input != nullptr ? m_Input->eyeGazeSpace() : XR_NULL_HANDLE);
    if (gazeSpace == XR_NULL_HANDLE || m_TrackSpace == XR_NULL_HANDLE) {
        return false;
    }

    XrTime xrNow = 0;
    XrTime xrTime = 0;
    if (m_TimeConv != nullptr && nowXrTime(&xrNow)) {
        xrTime = xrNow + (m_PredictAheadNs.load() > 0 ? m_PredictAheadNs.load() : 20000000);
    } else {
        std::lock_guard<std::mutex> lk(m_HmdMutex);
        xrNow = m_Hmd.displayTime;
        xrTime = xrNow;
    }
    if (xrTime == 0) {
        return false;
    }

    VipleEyeGazeSampleTime gazeTime {kXrTypeEyeGazeSampleTime, nullptr, 0};
    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
    loc.next = &gazeTime;

    XrResult r = xrLocateSpace(gazeSpace, m_TrackSpace, xrTime, &loc);
    const bool valid = XR_SUCCEEDED(r) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);

    uint16_t ageMs = 0;
    if (valid) {
        if (gazeTime.time > 0 && xrNow >= gazeTime.time) {
            uint64_t ageNs = static_cast<uint64_t>(xrNow - gazeTime.time);
            ageMs = static_cast<uint16_t>(std::min<uint64_t>(ageNs / 1000000ULL, 65535ULL));
        }

        const float hx = sample->pose[VIPLE_VR_POSE_HMD].rot[0];
        const float hy = sample->pose[VIPLE_VR_POSE_HMD].rot[1];
        const float hz = sample->pose[VIPLE_VR_POSE_HMD].rot[2];
        const float hw = sample->pose[VIPLE_VR_POSE_HMD].rot[3];

        const float inv_hx = -hx, inv_hy = -hy, inv_hz = -hz, inv_hw = hw;
        const float gx = loc.pose.orientation.x;
        const float gy = loc.pose.orientation.y;
        const float gz = loc.pose.orientation.z;
        const float gw = loc.pose.orientation.w;

        const float rx = inv_hw * gx + inv_hx * gw + inv_hy * gz - inv_hz * gy;
        const float ry = inv_hw * gy - inv_hx * gz + inv_hy * gw + inv_hz * gx;
        const float rz = inv_hw * gz + inv_hx * gy - inv_hy * gx + inv_hz * gw;
        const float rw = inv_hw * gw - inv_hx * gx - inv_hy * gy - inv_hz * gz;

        const float dx = -2.0f * (rx * rz + rw * ry);
        const float dy = -2.0f * (ry * rz - rw * rx);
        const float dz = -1.0f + 2.0f * (rx * rx + ry * ry);

        const float yaw = std::atan2(dx, -dz);
        const float pitch = std::asin(std::clamp(dy, -1.0f, 1.0f));

        sample->gaze.yawF16 = VipleVrFloatToHalf(yaw);
        sample->gaze.pitchF16 = VipleVrFloatToHalf(pitch);
        sample->gaze.confidence = 255;
        sample->gaze.sampleAgeMs = ageMs;
        sample->gaze.flags = (ageMs > 0 || (gazeTime.time > 0)) ? VIPLE_VR_GAZE_F_SAMPLE_TIME : 0;
        sample->flags |= VIPLE_VR_TRK_GAZE;
    }

    {
        std::lock_guard<std::mutex> lk(m_GazeMutex);
        m_GazeStats.totalSamples++;
        if (valid) {
            m_GazeStats.validSamples++;
            if (gazeTime.time > 0) {
                m_GazeStats.ageMs10s.push_back(ageMs);
                const int64_t dUs = static_cast<int64_t>(xrNow - gazeTime.time) / 1000;
                m_GazeStats.deltaMinUs = (std::min)(m_GazeStats.deltaMinUs, dUs);
                m_GazeStats.deltaMaxUs = (std::max)(m_GazeStats.deltaMaxUs, dUs);
                if (gazeTime.time > xrNow) {
                    m_GazeStats.futureTime++;
                }
            } else {
                m_GazeStats.noTime++;
            }
        }
        const uint64_t now = steadyNowNs();
        if (m_GazeStats.lastLogNs == 0) {
            m_GazeStats.lastLogNs = now;
        }
        if (now - m_GazeStats.lastLogNs >= 10000000000ull) {
            float validPct = m_GazeStats.totalSamples > 0 ? (100.0f * m_GazeStats.validSamples / m_GazeStats.totalSamples) : 0.0f;
            uint32_t p50 = 0, p95 = 0;
            if (!m_GazeStats.ageMs10s.empty()) {
                std::sort(m_GazeStats.ageMs10s.begin(), m_GazeStats.ageMs10s.end());
                p50 = m_GazeStats.ageMs10s[m_GazeStats.ageMs10s.size() * 50 / 100];
                p95 = m_GazeStats.ageMs10s[m_GazeStats.ageMs10s.size() * 95 / 100];
            }
            // noTime＝runtime 沒給取樣時間（age 無從得知，不算進 p50/p95）；future＝給的是預測時間；
            // delta＝查詢當下 - 取樣時間（µs，負值＝未來）
            const bool haveDelta = m_GazeStats.deltaMinUs != INT64_MAX;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-GAZE] client: valid=%.1f%% (%u/%u) sampleAge p50=%u ms p95=%u ms (n=%u) noTime=%u future=%u delta min/max=%lld/%lld us",
                        validPct, m_GazeStats.validSamples, m_GazeStats.totalSamples, p50, p95,
                        static_cast<unsigned>(m_GazeStats.ageMs10s.size()), m_GazeStats.noTime, m_GazeStats.futureTime,
                        haveDelta ? static_cast<long long>(m_GazeStats.deltaMinUs) : 0LL,
                        haveDelta ? static_cast<long long>(m_GazeStats.deltaMaxUs) : 0LL);
            m_GazeStats.totalSamples = 0;
            m_GazeStats.validSamples = 0;
            m_GazeStats.ageMs10s.clear();
            m_GazeStats.noTime = 0;
            m_GazeStats.futureTime = 0;
            m_GazeStats.deltaMinUs = INT64_MAX;
            m_GazeStats.deltaMaxUs = INT64_MIN;
            m_GazeStats.lastLogNs = now;
        }
    }

    return valid;
}

void XrContext::queueHaptic(uint8_t device, uint32_t durationUs, float frequencyHz, float amplitude)
{
    if (m_VrCtl != nullptr) {
        m_VrCtl->queueHaptic(device, durationUs, frequencyHz, amplitude);
    }
}

// §XR-REFRESH-LATE（2026-10-02，Frame 實測）：xrCreateSession 當下 Frame 的 SteamVR 只列舉得到「目前」的更新率
// （[120.0]），而 app 變成 scene app 之後它會依「每個 app 的更新率設定」把顯示器切到別的值（沒設定過的 app
// 是 72 Hz）。所以 session 跑起來、週期穩定後若不是想要的更新率，就在這裡重新列舉並再要求一次；runtime
// 不理會時最後仍以量到的週期為準（waitViews）。只在 frame thread 呼叫。
void XrContext::requestRefreshLate(double measuredHz)
{
    ++m_LateRefreshTries;
    auto pfnEnum = xrProc<PFN_xrEnumerateDisplayRefreshRatesFB>(m_Instance, "xrEnumerateDisplayRefreshRatesFB");
    auto pfnReq = xrProc<PFN_xrRequestDisplayRefreshRateFB>(m_Instance, "xrRequestDisplayRefreshRateFB");
    const float want = m_Options.preferredRefreshHz;
    if (!pfnEnum || !pfnReq || want <= 0.0f) {
        m_LateRefreshTries = 2;
        return;
    }
    std::vector<float> rates;
    uint32_t n = 0;
    if (XR_SUCCEEDED(pfnEnum(m_Session, 0, &n, nullptr)) && n > 0) {
        rates.assign(n, 0.0f);
        if (XR_FAILED(pfnEnum(m_Session, n, &n, rates.data()))) {
            n = 0;
        }
        rates.resize(n);
    }
    // 候選＝列舉到的值＋目前量到的值；取最接近 want 的（一樣近取高的）
    float best = static_cast<float>(measuredHz);
    QStringList names;
    for (float r : rates) {
        names << QString::number(static_cast<double>(r), 'f', 1);
        const float dr = std::fabs(r - want), db = std::fabs(best - want);
        if (dr < db || (dr == db && r > best)) {
            best = r;
        }
    }
    QString outcome;
    if (std::fabs(static_cast<double>(best) - measuredHz) <= 0.03 * measuredHz) {
        m_LateRefreshTries = 2;  // 沒有比現況更接近的值，不再試
        outcome = QStringLiteral("keeping the measured rate (nothing closer)");
    }
    else {
        const XrResult rr = pfnReq(m_Session, best);
        if (XR_SUCCEEDED(rr)) {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_RequestedHz = best;
            m_StablePeriodFrames = 0;
        }
        outcome = QStringLiteral("requested %1 Hz: %2").arg(static_cast<double>(best), 0, 'f', 1).arg(xrResultStr(m_Instance, rr));
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR] display refresh (running, try %d) rates=[%s] measured=%.1f Hz want=%.1f -> %s",
                m_LateRefreshTries, qUtf8Printable(names.join(QLatin1Char(','))), measuredHz, static_cast<double>(want),
                qUtf8Printable(outcome));
}

float XrContext::waitRefreshHz(int timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_StatsMutex);
    m_ViewsCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] {
        return m_PeriodSettled || !m_FrameThreadRunning.load();
    });
    const float periodHz = m_LastPeriod > 0 ? 1e9f / static_cast<float>(m_LastPeriod) : 0.0f;
    if (periodHz > 0.0f && m_RefreshHz > 0.0f && std::fabs(periodHz - m_RefreshHz) > 0.03f * periodHz) {
        return periodHz;
    }
    return m_RefreshHz > 0.0f ? m_RefreshHz : periodHz;
}

bool XrContext::waitViews(ViewInfo* out, int timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_StatsMutex);
    m_ViewsCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] {
        return (m_HaveEyeToHead && m_PeriodSettled) || !m_FrameThreadRunning.load();
    });
    if (!m_HaveEyeToHead) {
        return false;
    }
    if (!m_PeriodSettled) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] predictedDisplayPeriod did not settle within %d ms (last %.2f ms) - using it anyway",
                    timeoutMs, static_cast<double>(m_LastPeriod) / 1e6);
    }
    out->valid = true;
    for (int e = 0; e < 2; e++) {
        out->fov[e] = m_Fov[e];
        out->eyeToHead[e] = m_EyeToHead[e];
    }
    out->periodNs = m_LastPeriod;
    const float periodHz = m_LastPeriod > 0 ? 1e9f / static_cast<float>(m_LastPeriod) : 0.0f;
    out->refreshHz = m_RefreshHz > 0.0f ? m_RefreshHz : periodHz;
    // M4a 收尾：runtime 回報的更新率與實際的幀週期不一致（Frame：回 120、實際 72）→ 以量到的週期為準
    if (periodHz > 0.0f && m_RefreshHz > 0.0f && std::fabs(periodHz - m_RefreshHz) > 0.03f * periodHz) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] refresh mismatch: runtime reports %.1f Hz (requested %.1f) but predictedDisplayPeriod=%.2f ms "
                    "(%.1f Hz) - using the measured period",
                    static_cast<double>(m_RefreshHz), static_cast<double>(m_RequestedHz),
                    static_cast<double>(m_LastPeriod) / 1e6, static_cast<double>(periodHz));
        out->refreshHz = periodHz;
    }
    out->recommendedWidth = m_RecW;
    out->recommendedHeight = m_RecH;
    out->trackingSpace = m_TrackSpaceName;
    out->timeConversion = m_TimeConv != nullptr;
    return true;
}

// frame thread：VR session 的 SBS 影像（2W×H）→ 兩個 projection view（左右各半）。
// view pose＝renderPose（0x81，追蹤參考空間）∘ eyeToHead（量測值）；fov 用量測（＝/launch 協商）值。
bool XrContext::buildProjection(XrSwapchain swapchain, const XrRect2Di& rect, const float renderRot[4],
                                const float renderPos[3], uint32_t echoSampleId, XrCompositionLayerProjection* proj,
                                XrCompositionLayerProjectionView views[2])
{
    // §REVIEW-1119：relatch／synthGuard 會帶另一張的 meta 進來，沒經過上面那個判斷。不合格就不要寫 views。
    if (!renderPoseUsable(renderRot, renderPos)) {
        return false;
    }
    XrPosef eye[2];
    XrFovf fov[2];
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        if (!m_HaveEyeToHead) {
            return false;
        }
        for (int e = 0; e < 2; e++) {
            eye[e] = m_EyeToHead[e];
            fov[e] = m_Fov[e];
        }
    }
    const int32_t w = rect.extent.width;
    const int32_t h = rect.extent.height;
    if (w < 2 || h < 1) {
        return false;
    }
    XrPosef head;
    head.orientation = {renderRot[0], renderRot[1], renderRot[2], renderRot[3]};
    head.position = {renderPos[0], renderPos[1], renderPos[2]};
    {
        // dev（--vr-test-pose-offset，見 xrdevknobs.h）：把算圖姿態平移一段再交給合成器，製造已知的重投影量
        const XrVector3f devOff = {xrdev::poseOffsetX.load(std::memory_order_relaxed), xrdev::poseOffsetY.load(std::memory_order_relaxed),
                                   xrdev::poseOffsetZ.load(std::memory_order_relaxed)};
        if (devOff.x != 0.0f || devOff.y != 0.0f || devOff.z != 0.0f) {
            const XrVector3f w = quatRotate(head.orientation, devOff);
            head.position = {head.position.x + w.x, head.position.y + w.y, head.position.z + w.z};
        }
    }
    for (int e = 0; e < 2; e++) {
        const XrVector3f off = quatRotate(head.orientation, eye[e].position);
        views[e].pose.orientation = quatMul(head.orientation, eye[e].orientation);
        views[e].pose.position = {head.position.x + off.x, head.position.y + off.y, head.position.z + off.z};
        views[e].fov = fov[e];
        views[e].subImage.swapchain = swapchain;
        views[e].subImage.imageArrayIndex = 0;
        views[e].subImage.imageRect.offset = {rect.offset.x + (e == 0 ? 0 : w / 2), rect.offset.y};
        views[e].subImage.imageRect.extent = {w / 2, h};
#ifdef Q_OS_ANDROID
        // §VIPLE-QUEST-P3：每眼各內縮 1 px（見 questInsetSubRect）
        views[e].subImage.imageRect = questInsetSubRect(views[e].subImage.imageRect);
#endif
    }
    proj->layerFlags = 0;
    proj->space = m_TrackSpace;
    proj->viewCount = 2;
    proj->views = views;
    if (!m_LoggedProjection) {
        m_LoggedProjection = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] pcvr projection: %dx%d per eye from %dx%d SBS, space=%s, first render pose "
                    "(%.3f, %.3f, %.3f | %.3f, %.3f, %.3f, %.3f) echo=%u",
                    w / 2, h, w, h, qUtf8Printable(m_TrackSpaceName), static_cast<double>(head.position.x),
                    static_cast<double>(head.position.y), static_cast<double>(head.position.z),
                    static_cast<double>(head.orientation.x), static_cast<double>(head.orientation.y),
                    static_cast<double>(head.orientation.z), static_cast<double>(head.orientation.w),
                    echoSampleId);
    }
    return true;
}

// §VR-FOVEA-LAYERS（2026-11-10）：中央高密度區的兩個 quad（每眼一個，只給那一眼看）。projection 的每眼影像是整個視角
// 均勻取樣（tan 空間），中央區蓋住的是其中一塊矩形（out＝正規化的 x0, y0, x1, y1，y 由上往下），換成 tan 之後還是
// 矩形——在那一眼的視線座標裡、距離 d 的平面上放同樣大小的 quad，從那一眼看就和 projection 的那一塊完全重疊。
// d 取遠（50 m）：runtime 對沒有深度的 projection 只當成很遠的東西重投影，quad 放遠才會跟著一樣移動、不會錯開。
// 和 Steam 一樣讓合成器在它本來那一趟裡畫完，不必先還原成一張每眼 2154 的大圖（11-10：頭盔多耗約 3 W 的來源）。
// 範圍的來源：分段曲線裡 1:1 的那一塊、或 §VR-FOVEA-TILES 的注視點那塊（XrVideo 算好放在 Current::insetOut）
// §VR-FOVEA-BOUNDS：頭是不是在遊玩範圍（STAGE 的矩形邊界）之外。STAGE 的原點是範圍中心、y 朝上，
// 矩形是 x 方向 width、z 方向 height。沒有 STAGE 或沒有邊界資料時一律回 false（照舊疊）。
// 邊界每 2 秒重新問一次 runtime（使用者中途重畫邊界、切換站立／房間模式）。矩形是 runtime 回報的內接矩形，
// 實際邊界可能更大（例如站立模式是圓形）：在兩者之間的那一圈會提早不疊，只是注視點那塊少了原生細節。
// 2026-12-07：runtime 沒有邊界時回的 1.00 x 1.00 m 預設值不拿來判斷（xrfoveabounds::RectKind::Placeholder）；
// 另外每秒印一次頭的水平範圍（head track），配戴驗測時對 SteamVR 合成器 log 的透視時刻用。
bool XrContext::headOutsidePlayArea(const XrCompositionLayerProjectionView views[2], XrTime now)
{
    if (m_TrackSpaceName != QLatin1String("STAGE")) {
        return false;
    }
    if (m_BoundsCheckedAt == 0 || now - m_BoundsCheckedAt > 2000000000ll) {
        m_BoundsCheckedAt = now;
        XrExtent2Df extent = {};
        const bool queried = xrGetReferenceSpaceBoundsRect(m_Session, XR_REFERENCE_SPACE_TYPE_STAGE, &extent) == XR_SUCCESS;
        const xrfoveabounds::RectKind kind = xrfoveabounds::classifyRect(queried, extent.width, extent.height);
        if (static_cast<uint8_t>(kind) != m_BoundsKind) {
            m_BoundsKind = static_cast<uint8_t>(kind);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-VR-FOVEA] play-area rect %.2f x %.2f m (%s): %s", static_cast<double>(extent.width),
                        static_cast<double>(extent.height), xrfoveabounds::rectKindName(kind),
                        kind == xrfoveabounds::RectKind::Usable
                            ? "centre quads go off while the head is outside it"
                            : kind == xrfoveabounds::RectKind::Placeholder
                                  ? "the runtime's no-bounds default - not used to switch the centre quads"
                                  : "no rect - not used to switch the centre quads");
        }
        if (kind == xrfoveabounds::RectKind::Usable) {
            m_BoundsW = extent.width;
            m_BoundsH = extent.height;
        }
        else {
            m_BoundsW = m_BoundsH = 0.0f;
        }
    }
    const float hx = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
    const float hz = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);
    if (m_HeadTrack.add(hx, hz, static_cast<int64_t>(now))) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-FOVEA] head track 1s: x %.2f..%.2f z %.2f..%.2f r<=%.2f m (STAGE)",
                    static_cast<double>(m_HeadTrack.minX), static_cast<double>(m_HeadTrack.maxX),
                    static_cast<double>(m_HeadTrack.minZ), static_cast<double>(m_HeadTrack.maxZ),
                    static_cast<double>(m_HeadTrack.maxRadius()));
        m_HeadTrack.reset();
    }
    const bool outside = xrfoveabounds::outsideRect(hx, hz, m_BoundsW, m_BoundsH);
    if (outside != m_HeadOutside) {
        m_HeadOutside = outside;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] head %s the play area (%.2f x %.2f m, head at x=%.2f z=%.2f): centre quads %s",
                    outside ? "left" : "is back inside", m_BoundsW, m_BoundsH, hx, hz, outside ? "off" : "on");
    }
    return outside;
}

bool XrContext::buildInsetQuads(XrSwapchain swapchain, const XrRect2Di rects[2], const float out[2][4],
                                const XrCompositionLayerProjectionView views[2], XrCompositionLayerQuad quads[2])
{
    for (int e = 0; e < 2; e++) {
        if (!(out[e][2] > out[e][0]) || !(out[e][3] > out[e][1]) || out[e][0] < -0.001f || out[e][1] < -0.001f ||
            out[e][2] > 1.001f || out[e][3] > 1.001f || rects[e].extent.width < 2 || rects[e].extent.height < 2) {
            return false;
        }
    }
    constexpr float d = 50.0f;
    for (int e = 0; e < 2; e++) {
        const XrFovf& fov = views[e].fov;
        const float tl = std::tan(-fov.angleLeft), tr = std::tan(fov.angleRight);
        const float tu = std::tan(fov.angleUp), td = std::tan(-fov.angleDown);
        const float x0 = out[e][0], y0 = out[e][1], x1 = out[e][2], y1 = out[e][3];
        const float tx0 = -tl + x0 * (tl + tr), tx1 = -tl + x1 * (tl + tr);
        const float tyTop = tu - y0 * (tu + td), tyBot = tu - y1 * (tu + td);
        const XrVector3f local = {0.5f * (tx0 + tx1) * d, 0.5f * (tyTop + tyBot) * d, -d};
        const XrVector3f off = quatRotate(views[e].pose.orientation, local);
        XrCompositionLayerQuad& q = quads[e];
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // 邊緣 alpha 漸層（預乘）
        q.space = m_TrackSpace;
        q.eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        q.subImage.swapchain = swapchain;
        q.subImage.imageRect = rects[e];
        q.subImage.imageArrayIndex = 0;
        q.pose.orientation = views[e].pose.orientation;
        q.pose.position = {views[e].pose.position.x + off.x, views[e].pose.position.y + off.y, views[e].pose.position.z + off.z};
        q.size = {(tx1 - tx0) * d, (tyTop - tyBot) * d};
    }
    if (!m_LoggedInsetQuads) {
        m_LoggedInsetQuads = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VR-FOVEA] centre quads: L %dx%d covers x %.4f-%.4f y %.4f-%.4f of the eye image, size %.2fx%.2f m @%.0f m; "
                    "R %dx%d covers x %.4f-%.4f y %.4f-%.4f (first frame)",
                    rects[0].extent.width, rects[0].extent.height, static_cast<double>(out[0][0]), static_cast<double>(out[0][2]),
                    static_cast<double>(out[0][1]), static_cast<double>(out[0][3]), static_cast<double>(quads[0].size.width),
                    static_cast<double>(quads[0].size.height), static_cast<double>(d), rects[1].extent.width, rects[1].extent.height,
                    static_cast<double>(out[1][0]), static_cast<double>(out[1][2]), static_cast<double>(out[1][1]),
                    static_cast<double>(out[1][3]));
    }
    return true;
}

// §VR-FOVEA-REPROJ（2026-11-15）：把 projection 每一眼的位置換成「這一格顯示時」那一眼的位置（方向不動，仍是算圖當時的）。
// 合成器對 projection 的重投影包含位置：它把畫面當成在某個固定距離的平面上，照「送出的眼睛位置 → 顯示時的眼睛位置」
// 的位移去移動畫面。注視點那塊是世界座標裡 50 m 外的 quad，同樣的位移對它幾乎沒有影響——頭在往返的 80 ms 裡平移幾公分，
// 兩層就往相反的方向偏。位置改用顯示時的值之後，合成器看到的位移只剩「這裡預測的位置 → 掃描輸出時的位置」（不到 1～2 mm），
// 兩層都只補轉動。m_Hmd 是 pcvrAfterWaitFrame 剛 locate 的 predictedDisplayTime 姿態；還沒有值時不動。
void XrContext::relocateViewsToDisplay(XrCompositionLayerProjectionView views[2])
{
    HmdSample d;
    {
        std::lock_guard<std::mutex> lk(m_HmdMutex);
        d = m_Hmd;
    }
    XrPosef eye[2];
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        if (!m_HaveEyeToHead) {
            return;
        }
        eye[0] = m_EyeToHead[0];
        eye[1] = m_EyeToHead[1];
    }
    if (!d.valid || d.displayTime == 0) {
        return;
    }
    const XrQuaternionf hq = {d.rot[0], d.rot[1], d.rot[2], d.rot[3]};
    for (int e = 0; e < 2; e++) {
        const XrVector3f off = quatRotate(hq, eye[e].position);
        views[e].pose.position = {d.pos[0] + off.x, d.pos[1] + off.y, d.pos[2] + off.z};
    }
}

// §VR-FOVEA-REPROJ：全視野那塊也用 quad 疊一份（每眼一個，蓋住 projection 那一眼的整個視角），和注視點的 quad 走合成器的
// 同一條路，兩層對頭部動作的反應一定相同。projection 照樣留在最底下：頭轉得比 overscan 多時 quad 邊緣外面露出來的是它。
bool XrContext::buildFullQuads(const XrCompositionLayerProjectionView views[2], XrCompositionLayerQuad quads[2])
{
    constexpr float d = 50.0f;
    for (int e = 0; e < 2; e++) {
        const XrFovf& fov = views[e].fov;
        const float tl = std::tan(-fov.angleLeft), tr = std::tan(fov.angleRight);
        const float tu = std::tan(fov.angleUp), td = std::tan(-fov.angleDown);
        if (!(tl + tr > 1e-3f) || !(tu + td > 1e-3f) || views[e].subImage.imageRect.extent.width < 2 ||
            views[e].subImage.imageRect.extent.height < 2) {
            return false;
        }
        const XrVector3f local = {0.5f * (tr - tl) * d, 0.5f * (tu - td) * d, -d};
        const XrVector3f off = quatRotate(views[e].pose.orientation, local);
        XrCompositionLayerQuad& q = quads[e];
        q.layerFlags = 0;  // 不透明
        q.space = m_TrackSpace;
        q.eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
        q.subImage = views[e].subImage;
        q.pose.orientation = views[e].pose.orientation;
        q.pose.position = {views[e].pose.position.x + off.x, views[e].pose.position.y + off.y, views[e].pose.position.z + off.z};
        q.size = {(tl + tr) * d, (tu + td) * d};
    }
    return true;
}

// §VR-POSEERR：frame thread，每次送出 projection layer 後呼叫。m_Hmd 是這一幀 predictedDisplayTime 的頭部
// 姿態（pcvrAfterWaitFrame 剛 locate 的），也就是 runtime 重投影的目標；它和 0x81 算繪姿態的差＝重投影要補的量。
// 時間差（§VR-PREDICT）要延後約 100 ms 再估：等頭部軌跡延伸到這一幀之後，才分得出算繪姿態是落後還是超前。
// freshFrame＝false（沒有新影像、同一張重複顯示）：誤差照算（使用者實際看到的），但不估落後——重複顯示的
// 落後是網路／解碼慢了，不是 SteamVR 預測得不夠遠，拿去調 v2p 會越調越歪（第六輪 a：卡頓那一秒 +16 ms）。
// dev（--vr-synthetic-hmd，見 setPcvrSyntheticPoseRef）：送給 host 的頭是合成的運動，基準跟著換成合成軌跡在同一個
// 顯示時刻的姿態（軌跡 m_PoseTrail 也是）。這時量到的是「host 預測到顯示時刻準不準」，不是 runtime 重投影要補的量
// ——runtime 照樣拿頭盔真的姿態重投影，顯示出去的東西和這裡無關。
void XrContext::pcvrPoseErr(const float renderRot[4], const float renderPos[3], bool freshFrame)
{
    HmdSample d;
    {
        std::lock_guard<std::mutex> lk(m_HmdMutex);
        d = m_Hmd;
    }
    if (!d.valid || d.displayTime == 0) {
        return;
    }
    if (m_PoseRefSynth) {
        // dev（--vr-synthetic-hmd）：頭盔真的姿態換成合成軌跡在同一個顯示時刻的值（pcvrAfterWaitFrame 和 m_Hmd 一起算的）；
        // 那一格沒算出來就不算這一幀
        if (!m_PoseRefSynthOk) {
            return;
        }
        for (int i = 0; i < 3; i++) {
            d.pos[i] = m_PoseRefPos[i];
        }
        for (int i = 0; i < 4; i++) {
            d.rot[i] = m_PoseRefRot[i];
        }
    }
    const float ex = renderPos[0] - d.pos[0];
    const float ey = renderPos[1] - d.pos[1];
    const float ez = renderPos[2] - d.pos[2];
    m_PoseErrPosMm.push_back(std::sqrt(ex * ex + ey * ey + ez * ez) * 1000.0f);
    float dot = std::fabs(renderRot[0] * d.rot[0] + renderRot[1] * d.rot[1] + renderRot[2] * d.rot[2] +
                          renderRot[3] * d.rot[3]);
    dot = (std::min)(dot, 1.0f);
    m_PoseErrRotDeg.push_back(2.0f * std::acos(dot) * 57.2957795f);

    if (freshFrame) {
        if (m_PosePendingCount == kPosePendingLen) {  // 不該發生（約 100 ms 就會處理掉）：丟最舊的
            m_PosePendingHead = (m_PosePendingHead + 1) % kPosePendingLen;
            m_PosePendingCount--;
        }
        PosePending& slot = m_PosePending[(m_PosePendingHead + m_PosePendingCount) % kPosePendingLen];
        slot.t = d.displayTime;
        for (int i = 0; i < 3; i++) {
            slot.pos[i] = renderPos[i];
        }
        m_PosePendingCount++;
    }

    if (m_PoseTrailCount == 0) {
        return;
    }
    const int64_t newestT = m_PoseTrail[(m_PoseTrailHead - 1 + kPoseTrailLen) % kPoseTrailLen].t;
    while (m_PosePendingCount > 0) {
        const PosePending& e = m_PosePending[m_PosePendingHead];
        if (e.t + 100000000 > newestT) {
            break;
        }
        pcvrPoseLagEval(e);
        m_PosePendingHead = (m_PosePendingHead + 1) % kPosePendingLen;
        m_PosePendingCount--;
    }
}

// §VR-PREDICT：在 [t − 400 ms, t + 100 ms] 的顯示姿態軌跡上找離算繪位置最近的點（線段內插）。算繪位置相當於頭部
// 在 t_match 的位置：t − t_match＞0 是落後（SteamVR 預測得不夠遠），＜0 是超前。頭部幾乎不動時估不出時間，跳過。
void XrContext::pcvrPoseLagEval(const PosePending& e)
{
    auto trail = [this](int i) -> const PoseTrailPoint& {  // i＝0 最新
        return m_PoseTrail[(m_PoseTrailHead - 1 - i + 2 * kPoseTrailLen) % kPoseTrailLen];
    };
    // 移動量閘門：t 前後各 50 ms 的頭部位置相差至少 10 mm
    int before = -1, after = -1;
    int64_t bestBefore = (std::numeric_limits<int64_t>::max)();
    int64_t bestAfter = bestBefore;
    for (int i = 0; i < m_PoseTrailCount; i++) {
        const int64_t t = trail(i).t;
        const int64_t db = t > e.t - 50000000 ? t - (e.t - 50000000) : (e.t - 50000000) - t;
        const int64_t da = t > e.t + 50000000 ? t - (e.t + 50000000) : (e.t + 50000000) - t;
        if (db < bestBefore) {
            bestBefore = db;
            before = i;
        }
        if (da < bestAfter) {
            bestAfter = da;
            after = i;
        }
    }
    if (before < 0 || after < 0 || before == after) {
        return;
    }
    const PoseTrailPoint& pb = trail(before);
    const PoseTrailPoint& pa = trail(after);
    const float mx = pa.pos[0] - pb.pos[0];
    const float my = pa.pos[1] - pb.pos[1];
    const float mz = pa.pos[2] - pb.pos[2];
    if (mx * mx + my * my + mz * mz < 0.010f * 0.010f) {
        return;
    }
    float bestDist2 = 1e30f;
    int64_t bestT = 0;
    for (int i = 0; i + 1 < m_PoseTrailCount; i++) {
        const PoseTrailPoint& a = trail(i);      // 較新
        const PoseTrailPoint& b = trail(i + 1);  // 較舊
        if (a.t > e.t + 110000000 || b.t < e.t - 400000000) {
            continue;
        }
        const float abx = a.pos[0] - b.pos[0];
        const float aby = a.pos[1] - b.pos[1];
        const float abz = a.pos[2] - b.pos[2];
        const float len2 = abx * abx + aby * aby + abz * abz;
        float u = 0.0f;
        if (len2 > 1e-12f) {
            u = ((e.pos[0] - b.pos[0]) * abx + (e.pos[1] - b.pos[1]) * aby + (e.pos[2] - b.pos[2]) * abz) / len2;
            u = (std::max)(0.0f, (std::min)(1.0f, u));
        }
        const float px = b.pos[0] + u * abx - e.pos[0];
        const float py = b.pos[1] + u * aby - e.pos[1];
        const float pz = b.pos[2] + u * abz - e.pos[2];
        const float dist2 = px * px + py * py + pz * pz;
        if (dist2 < bestDist2) {
            bestDist2 = dist2;
            bestT = b.t + static_cast<int64_t>(static_cast<double>(u) * static_cast<double>(a.t - b.t));
        }
    }
    // 離軌跡 5 mm 以上＝算繪位置不在實際走過的路徑上（預測方向不同），時間沒有意義
    if (bestDist2 < 0.005f * 0.005f) {
        const float lagMs = static_cast<float>(static_cast<double>(e.t - bestT) / 1e6);
        m_PoseLagMs.push_back(lagMs);
        m_PoseLag1s.push_back(lagMs);
    }
}

XrContext::Stats XrContext::stats() const
{
    std::lock_guard<std::mutex> lk(m_StatsMutex);
    return m_Stats;
}

QJsonObject XrContext::describe() const
{
    QJsonObject o;
    o[QStringLiteral("apiVersion")] = QStringLiteral("%1.%2")
                                          .arg(static_cast<unsigned>(XR_VERSION_MAJOR(m_ApiVersion)))
                                          .arg(static_cast<unsigned>(XR_VERSION_MINOR(m_ApiVersion)));
    o[QStringLiteral("enabledExtensions")] = QJsonArray::fromStringList(m_EnabledExtensions);
    o[QStringLiteral("referenceSpaces")] = QJsonArray::fromStringList(m_ReferenceSpaces);
    o[QStringLiteral("quadSwapchainFormat")] = static_cast<double>(m_QuadFormat);
    o[QStringLiteral("quadSwapchainImages")] = static_cast<int>(m_QuadImageCount);
    o[QStringLiteral("vulkanApi")] = QStringLiteral("%1.%2").arg(VK_API_VERSION_MAJOR(m_VkApiVersion)).arg(VK_API_VERSION_MINOR(m_VkApiVersion));

    std::lock_guard<std::mutex> lk(m_StatsMutex);
    // §REVIEW-1215 R072：m_RefreshHz 由 frame thread 在 m_StatsMutex 內改寫（更新率變更事件），移到鎖內讀
    o[QStringLiteral("refreshRateHz")] = static_cast<double>(m_RefreshHz);
    o[QStringLiteral("frames")] = static_cast<double>(m_Stats.frames);
    o[QStringLiteral("missed")] = static_cast<double>(m_Stats.missed);
    o[QStringLiteral("warmupMissed")] = static_cast<double>(m_Stats.warmupMissed);
    o[QStringLiteral("missPercent")] = m_Stats.missPercent();
    o[QStringLiteral("notRendered")] = static_cast<double>(m_Stats.notRendered);
    o[QStringLiteral("endFrameErrors")] = static_cast<double>(m_Stats.endFrameErrors);
    o[QStringLiteral("highestState")] = QLatin1String(sessionStateName(m_Stats.highestState));
    o[QStringLiteral("predictedPeriodMs")] = static_cast<double>(m_LastPeriod) / 1e6;
    if (m_HaveViews) {
        QJsonArray eyes;
        for (int e = 0; e < 2; e++) {
            QJsonObject eye;
            eye[QStringLiteral("angleLeftDeg")] = radToDeg(m_Fov[e].angleLeft);
            eye[QStringLiteral("angleRightDeg")] = radToDeg(m_Fov[e].angleRight);
            eye[QStringLiteral("angleUpDeg")] = radToDeg(m_Fov[e].angleUp);
            eye[QStringLiteral("angleDownDeg")] = radToDeg(m_Fov[e].angleDown);
            eye[QStringLiteral("posX")] = static_cast<double>(m_EyePose[e].position.x);
            eyes.append(eye);
        }
        o[QStringLiteral("views")] = eyes;
        o[QStringLiteral("ipdM")] = static_cast<double>(m_EyePose[1].position.x - m_EyePose[0].position.x);
    }
    return o;
}

// §XR-EXIT-LOG：一場一行摘要。frame thread 被放生（detached）時它還在跑，frame thread 寫的欄位不讀，
// 只印主執行緒已知的收尾步驟，後面欄位顯示 -1／detached，方便和正常場次分開看。
void XrContext::logExitSummary()
{
    if (m_ExitLogged || !m_ExitTrace.hadInstance) {
        return;
    }
    m_ExitLogged = true;
    const bool detached = m_FrameThreadDetached.load(std::memory_order_acquire);
    ExitTrace tr;  // 預設全 0（detached 時 frame thread 寫的欄位一律當作未知）
    if (!detached) {
        tr = m_ExitTrace;
    }
    else {
        tr.hadInstance = m_ExitTrace.hadInstance;
        tr.shutdownStartNs = m_ExitTrace.shutdownStartNs;
        tr.requestIssuedNs = m_ExitTrace.requestIssuedNs;
        tr.waitThreadDoneNs = m_ExitTrace.waitThreadDoneNs;
        tr.stateAtDestroy = m_ExitTrace.stateAtDestroy;
        tr.destroyStartNs = m_ExitTrace.destroyStartNs;
        tr.destroyEndNs = m_ExitTrace.destroyEndNs;
        tr.idleWaitRun = m_ExitTrace.idleWaitRun;
        tr.idleWaitStartNs = m_ExitTrace.idleWaitStartNs;
        tr.idleWaitEndNs = m_ExitTrace.idleWaitEndNs;
        tr.idleWaitResult = m_ExitTrace.idleWaitResult;
        tr.videoStopDurNs = m_ExitTrace.videoStopDurNs;
        tr.videoStopTimedOut = m_ExitTrace.videoStopTimedOut;
        tr.videoDestroyDurNs = m_ExitTrace.videoDestroyDurNs;
        tr.postIdleWaitRun = m_ExitTrace.postIdleWaitRun;
        tr.postIdleWaitStartNs = m_ExitTrace.postIdleWaitStartNs;
        tr.postIdleWaitEndNs = m_ExitTrace.postIdleWaitEndNs;
        tr.postIdleWaitResult = m_ExitTrace.postIdleWaitResult;
        tr.objectsDestroyDurNs = m_ExitTrace.objectsDestroyDurNs;
        tr.sessionDestroyDurNs = m_ExitTrace.sessionDestroyDurNs;
        tr.vkDestroyDurNs = m_ExitTrace.vkDestroyDurNs;
        tr.xrInstDestroyDurNs = m_ExitTrace.xrInstDestroyDurNs;
        tr.destroyFlags = m_ExitTrace.destroyFlags;
    }
    const auto deltaMs = [](uint64_t later, uint64_t earlier) -> double {
        if (later == 0 || earlier == 0 || later < earlier) {
            return -1.0;
        }
        return static_cast<double>(later - earlier) / 1e6;
    };
    const auto resultName = [](int r) -> const char* {
        switch (r) {
        case 0: return "skip";
        case 1: return "ok";
        case 2: return "timeout";
        case 3: return "failed";
        default: return "?";
        }
    };
    char layers[160];
    if (detached) {
        std::snprintf(layers, sizeof(layers), "detached");
    }
    else if (tr.recentCount == 0) {
        std::snprintf(layers, sizeof(layers), "none");
    }
    else {
        const int n = static_cast<int>((std::min)(tr.recentCount, static_cast<uint32_t>(ExitTrace::kRecentFrames)));
        int off = 0;
        for (int i = 0; i < n && off < static_cast<int>(sizeof(layers)) - 8; i++) {
            const uint32_t idx = (tr.recentHead + static_cast<uint32_t>(ExitTrace::kRecentFrames) -
                                  static_cast<uint32_t>(n) + static_cast<uint32_t>(i)) %
                                 static_cast<uint32_t>(ExitTrace::kRecentFrames);
            const int32_t v = tr.recentLayers[idx];
            const int w = v < 0 ? std::snprintf(layers + off, sizeof(layers) - static_cast<size_t>(off), "%sERR", i ? "," : "")
                                : std::snprintf(layers + off, sizeof(layers) - static_cast<size_t>(off), "%s%d", i ? "," : "", v);
            if (w > 0) {
                off += w;
            }
        }
        if (n > 0) {
            std::snprintf(layers + off, sizeof(layers) - static_cast<size_t>(off), "(%d)", n);
        }
    }
    const double totalMs = deltaMs(steadyNowNs(), tr.shutdownStartNs);
    // detached 時 frame thread 寫的欄位（前置收尾、request、最後幾格）都不可讀，一律印 unknown，不印成 none。
    if (detached) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-EXIT] had=%d detached=1 wedged=%d state_at_req=unknown state_end=%s "
                    "prep_skip=unknown prep_frames=unknown/unknown prep_ms=unknown prep_stopped=unknown prep_idle=unknown/unknown "
                    "req_rc=unknown req_ms=unknown req_to_stop_ms=unknown req_to_end_ms=unknown end_call_ms=unknown end_forced=unknown "
                    "last_pic_to_end_ms=unknown last_frame_to_end_ms=unknown last_layers=unknown "
                    "end_to_thread_ms=unknown wait_thread_ms=%.1f "
                    "gpu_idle=%s gpu_idle_ms=%.2f gpu_idle2=%s gpu_idle2_ms=%.2f video_stop_ms=%.1f video_ms=%.1f "
                    "objects_ms=%.1f session_ms=%.1f vk_ms=%.1f xrinst_ms=%.1f destroy_ms=%.1f flags=%u total_ms=%.1f",
                    tr.hadInstance ? 1 : 0, gpuWedged() ? 1 : 0, sessionStateName(tr.stateAtDestroy),
                    deltaMs(tr.waitThreadDoneNs, tr.requestIssuedNs),
                    tr.idleWaitRun ? resultName(tr.idleWaitResult) : "skip", deltaMs(tr.idleWaitEndNs, tr.idleWaitStartNs),
                    tr.postIdleWaitRun ? resultName(tr.postIdleWaitResult) : "skip",
                    deltaMs(tr.postIdleWaitEndNs, tr.postIdleWaitStartNs), static_cast<double>(tr.videoStopDurNs) / 1e6,
                    static_cast<double>(tr.videoDestroyDurNs) / 1e6, static_cast<double>(tr.objectsDestroyDurNs) / 1e6,
                    static_cast<double>(tr.sessionDestroyDurNs) / 1e6, static_cast<double>(tr.vkDestroyDurNs) / 1e6,
                    static_cast<double>(tr.xrInstDestroyDurNs) / 1e6, deltaMs(tr.destroyEndNs, tr.destroyStartNs),
                    tr.destroyFlags, totalMs);
        return;
    }
    const int stReq = tr.stateAtReq;
    char reqRc[24];
    if (tr.reqCallNs != 0) {
        std::snprintf(reqRc, sizeof(reqRc), "%d", tr.reqResult);
    }
    else {
        std::snprintf(reqRc, sizeof(reqRc), "none");
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-XR-EXIT] had=%d detached=%d wedged=%d state_at_req=%s state_end=%s "
                "prep_skip=%s prep_frames=%u/%u prep_ms=%.1f prep_stopped=%d prep_idle=%s/%.2fms "
                "req_rc=%s req_ms=%.2f req_to_stop_ms=%.1f req_to_end_ms=%.1f end_call_ms=%.2f end_forced=%d "
                "last_pic_to_end_ms=%.1f last_frame_to_end_ms=%.1f last_layers=%s "
                "end_to_thread_ms=%.1f wait_thread_ms=%.1f "
                "gpu_idle=%s gpu_idle_ms=%.2f gpu_idle2=%s gpu_idle2_ms=%.2f video_stop_ms=%.1f video_ms=%.1f "
                "objects_ms=%.1f session_ms=%.1f vk_ms=%.1f xrinst_ms=%.1f "
                "destroy_ms=%.1f flags=%u total_ms=%.1f",
                tr.hadInstance ? 1 : 0, detached ? 1 : 0, gpuWedged() ? 1 : 0,
                sessionStateName(stReq), sessionStateName(tr.stateAtDestroy),
                detached ? "unknown" : xrexit::skipName(static_cast<xrexit::SkipReason>(tr.prepSkip)),
                tr.prepSent, tr.prepTarget, deltaMs(tr.prepEndNs, tr.prepStartNs), tr.prepStopped ? 1 : 0,
                resultName(tr.prepIdleResult), deltaMs(tr.prepIdleEndNs, tr.prepIdleStartNs),
                reqRc, deltaMs(tr.reqReturnNs, tr.reqCallNs),
                deltaMs(tr.stoppingNs, tr.reqCallNs), deltaMs(tr.endSessionReturnNs, tr.reqCallNs),
                deltaMs(tr.endSessionReturnNs, tr.endSessionStartNs), tr.endSessionForced ? 1 : 0,
                deltaMs(tr.endSessionStartNs, tr.lastLayeredFrameEndNs), deltaMs(tr.endSessionStartNs, tr.lastFrameEndNs),
                layers,
                deltaMs(tr.threadExitNs, tr.endSessionReturnNs), deltaMs(tr.waitThreadDoneNs, tr.requestIssuedNs),
                tr.idleWaitRun ? resultName(tr.idleWaitResult) : "skip", deltaMs(tr.idleWaitEndNs, tr.idleWaitStartNs),
                tr.postIdleWaitRun ? resultName(tr.postIdleWaitResult) : "skip",
                deltaMs(tr.postIdleWaitEndNs, tr.postIdleWaitStartNs), static_cast<double>(tr.videoStopDurNs) / 1e6,
                static_cast<double>(tr.videoDestroyDurNs) / 1e6, static_cast<double>(tr.objectsDestroyDurNs) / 1e6,
                static_cast<double>(tr.sessionDestroyDurNs) / 1e6, static_cast<double>(tr.vkDestroyDurNs) / 1e6,
                static_cast<double>(tr.xrInstDestroyDurNs) / 1e6, deltaMs(tr.destroyEndNs, tr.destroyStartNs),
                tr.destroyFlags, totalMs);
}

// ── shutdown ──

namespace {
std::atomic<bool> s_HandBackOnShutdown{false};  // §VR-SHELL
}

void XrContext::setHandBackOnShutdown(bool on)
{
    s_HandBackOnShutdown.store(on, std::memory_order_release);
}

void XrContext::shutdown()
{
    // §XR-EXIT-LOG：整個收尾的起點（第一次呼叫才算；destructor 再進來時保留原本的紀錄）
    if (m_ExitTrace.shutdownStartNs == 0) {
        m_ExitTrace.shutdownStartNs = steadyNowNs();
        m_ExitTrace.hadInstance = m_Instance != XR_NULL_HANDLE || m_Session != XR_NULL_HANDLE;
    }
    // §VRDUAL-11A：先設，看門狗若在下面的等待期間才判定卡住，就不會再走一次 onEnded。不在這裡清 m_XrApiStuck。
    m_ShutdownStarted.store(true, std::memory_order_release);
#ifdef Q_OS_ANDROID
    // §VIPLE-QUEST-P3：串流結束到行程退出之間不要讓 runtime 退回系統環境／留下殘影。先請 frame thread
    // 送一格頭部鎖定的全視野黑（不是 0 個 layer），確認送出後再往下關 session。
    if (m_FrameThreadRunning.load(std::memory_order_acquire) && m_SessionBegun.load() && !m_Lost.load() &&
        !m_XrApiStuck.load() && m_ViewSpace != XR_NULL_HANDLE) {
        m_ExitBlankShown.store(false, std::memory_order_release);
        m_ExitBlankRequested.store(true, std::memory_order_release);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-P3] black-screen on: reason=session-end (asking the frame loop)");
        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::milliseconds(400);
        while (!m_ExitBlankShown.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const bool shown = m_ExitBlankShown.load(std::memory_order_acquire);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-P3] black-screen %s: reason=session-end (%lld ms)",
                    shown ? "shown" : "timeout",
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - t0).count()));
        if (shown) {
            // 讓合成器真的顯示到這格黑畫面（frame thread 會繼續送，請求還沒清）
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
#endif
    // §VR-RATE-HZ：這一場把面板的更新率降過 → 結束前要求回開場的值（runtime 不理會也無妨；runtime 已經失效或卡住時不碰它）
    // §REVIEW-1215 R072：不修——frame thread 已經自己跑完（runtime 先結束 session）時這裡不送還原、還原值也清掉了。
    // 那時 session 已經 xrEndSession，再呼叫 xrRequestDisplayRefreshRateFB 會不會被接受、會不會卡住要在頭盔上試才知道。
    // 代價：這種結束方式下面板可能停在這一場降過的更新率，到下一個程式自己要求更新率為止。
    if (const float backHz = m_RateHzRestore.exchange(0.0f, std::memory_order_acq_rel);
        backHz > 0.0f && m_HasRefreshRate && m_Session != XR_NULL_HANDLE && !m_Lost.load() && !m_XrApiStuck.load() &&
        m_FrameThreadRunning.load(std::memory_order_acquire)) {
        auto pfnReq = xrProc<PFN_xrRequestDisplayRefreshRateFB>(m_Instance, "xrRequestDisplayRefreshRateFB");
        const XrResult rr = pfnReq ? pfnReq(m_Session, backHz) : XR_ERROR_FUNCTION_UNSUPPORTED;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HZ] session ending: panel asked back to %.1f Hz: %s",
                    static_cast<double>(backHz), qUtf8Printable(xrResultStr(m_Instance, rr)));
    }
    // §VR-RATE-HZ-SETTING：這一場改過 SteamVR 的每個程式設定 → 馬上寫回開場前的值（不經 OpenXR，runtime 卡住也照做；
    // 約 40 ms）。那是使用者頭盔上會留下來的設定；讀回確認放在 XR session 結束之後（下面），沒確認到（或行程在那之前
    // 就沒了）時，資料目錄的標記讓下一次啟動補做
    if (const std::string restored = m_PanelSetting.restoreWrite(); !restored.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HZ] session ending: %s", restored.c_str());
    }
    if (m_FrameThread.joinable() && s_HandBackOnShutdown.load(std::memory_order_acquire) &&
        m_FrameThreadRunning.load(std::memory_order_acquire) && !m_Lost.load()) {
        // §VR-SHELL：先請 VR 介面開回它的 session；它一開，runtime 就把這邊的結束掉（frame thread 自己跑完 EXITING）
        m_HandingBack.store(true);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] handing the headset back to the VR interface");
        fputs("VIPLE-XR-STATE HANDBACK\n", stderr);
        fflush(stderr);
        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::seconds(6);  // 介面開 session 約 2.3 秒
        while (m_FrameThreadRunning.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const long long ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (m_FrameThreadRunning.load(std::memory_order_acquire)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] the VR interface did not take over within %lld ms; exiting the session", ms);
        }
        else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] the VR interface took over after %lld ms", ms);
        }
    }
    if (m_FrameThread.joinable()) {
        // frame thread 自己呼叫 xrRequestExitSession 並跑完 STOPPING→xrEndSession→IDLE／EXITING
        m_ExitTrace.requestIssuedNs = steadyNowNs();
        m_ExitRequested.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (m_FrameThreadRunning.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (m_FrameThreadRunning.load(std::memory_order_acquire)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] session did not reach STOPPING within 3 s; forcing frame thread stop");
        }
        m_StopRequested.store(true);
        // §VRDUAL-11A：先停看門狗（它最多再睡 200 ms），再決定 join 或 detach。detach 後不 xrDestroy*。
        m_WatchdogStop.store(true, std::memory_order_release);
        if (m_WatchdogThread.joinable()) {
            m_WatchdogThread.join();
        }
        if (m_FrameThreadRunning.load(std::memory_order_acquire)) {
            const auto extra = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (m_FrameThreadRunning.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < extra) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (m_FrameThreadRunning.load(std::memory_order_acquire) &&
            (m_XrApiStuck.load(std::memory_order_acquire) || m_XrPhase.load(std::memory_order_acquire) != 0)) {
            int phase = m_XrPhase.load(std::memory_order_acquire);
            if (phase == 0) {
                phase = m_XrStuckPhase.load(std::memory_order_acquire);
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-WATCHDOG] frame thread still inside %s - detaching it so shutdown can finish",
                        vipleXrApiName(phase));
            m_XrApiStuck.store(true, std::memory_order_release);
            m_FrameThreadDetached.store(true, std::memory_order_release);
            if (!m_DetachCounted.exchange(true, std::memory_order_acq_rel)) {
                s_XrDetachedContexts.fetch_add(1, std::memory_order_release);
            }
            m_FrameThread.detach();
        }
        else {
            // §REVIEW-1215 R072：不修——相位只包 xrWaitFrame／xrBeginFrame／xrEndFrame，runtime 卡在別的呼叫（xrSyncActions、
            // xrLocateSpace、swapchain 取圖）時相位是 0，這個 join 沒有期限。把更多呼叫納入相位會改看門狗何時判定卡住
            //（5 秒門檻對每個呼叫是否合理要在頭盔上量，誤判會把正常串流結束掉）；join 加上限則是多一條放生路徑，同樣驗不了。
            m_FrameThread.join();
        }
    }
    else {
        m_WatchdogStop.store(true, std::memory_order_release);
        if (m_WatchdogThread.joinable()) {
            m_WatchdogThread.join();
        }
    }
    m_ExitTrace.waitThreadDoneNs = steadyNowNs();
    m_AsyncLog.stop();  // §VR-LOGASYNC：印完 frame thread 留下的 10 s 行
#ifdef Q_OS_ANDROID
    if (m_ExitBlankRequested.load(std::memory_order_acquire)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-P3] black-screen off: reason=session-closed");
    }
#endif
    // §VR-RATE-HZ-SETTING：frame thread 已經結束（或已放掉）：讀回確認面板的設定回到開場前的值，對了才刪還原標記
    if (const std::string confirmed = m_PanelSetting.restoreConfirm(); !confirmed.empty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-VR-HZ] session ended: %s", confirmed.c_str());
    }
    destroyAll();
    logExitSummary();  // §XR-EXIT-LOG：一場一行
    m_ExitRequested.store(false);
    m_StopRequested.store(false);
    m_HandingBack.store(false);
}

bool XrContext::waitSemaphoreBounded(VkSemaphore sem, uint64_t value, uint64_t timeoutNs)
{
    if (m_VkDevice == VK_NULL_HANDLE || sem == VK_NULL_HANDLE || s_Vk.WaitSemaphores == nullptr) {
        return false;
    }
    VkSemaphoreWaitInfo wi = {};
    wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wi.semaphoreCount = 1;
    wi.pSemaphores = &sem;
    wi.pValues = &value;
    return s_Vk.WaitSemaphores(m_VkDevice, &wi, timeoutNs) == VK_SUCCESS;
}

void XrContext::markGpuWedged(const char* why)
{
    if (!m_GpuWedged.exchange(true, std::memory_order_acq_rel)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] GPU wait timed out (%s) - treating the XR context as lost",
                     why);
        // 讓 frame thread 走既有的 loss 流程（β 重建／退平面，PCVR 送 /cancel 結束）
        m_LostByGpu.store(true, std::memory_order_release);
    }
}

void XrContext::destroyAll()
{
    const bool hadAnything = m_Instance != XR_NULL_HANDLE;
    m_ExitTrace.destroyStartNs = steadyNowNs();  // §XR-EXIT-LOG
    m_ExitTrace.stateAtDestroy = m_State.load();
    stopIntroThread();  // §VR-DUAL-INTRO：畫圖的執行緒先停（它不碰 OpenXR，但會讀 m_QuadFormat）
    if (m_KbRenderThread.joinable()) {
        {
            std::lock_guard<std::mutex> lk(m_KbRenderMutex);
            m_KbRenderCancel = true;
        }
        m_KbRenderCv.notify_one();
        m_KbRenderThread.join();
    }
    m_KbReadyMask.store(0);
    m_KbUploadedMods = -1;
    for (QImage& img : m_KbCache) {
        img = QImage();
    }
    // §VRDUAL-11A：frame thread 還在 xrWaitFrame／xrBeginFrame／xrEndFrame 裡面（xrBeginFrame／xrEndFrame 可能握著
    // m_QueueMutex）。不鎖 queue、不 vkDestroy*、不 xrDestroy*、不刪 m_Video／m_Input／m_VrCtl，也不印 destroyed。
    if (m_XrApiStuck.load(std::memory_order_acquire)) {
        m_ExitTrace.destroyFlags |= 1u;
        if (!m_XrLeakLogged) {
            m_XrLeakLogged = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-WATCHDOG] leaking the OpenXR instance and Vulkan device; the frame thread is still inside the runtime");
        }
        return;
    }
    // §XR-EXIT-ORDER：先把影像 render thread 有期限地停掉（不等顯示卡、也不釋放），之後才探顯示卡 queue。
    // 它若在送出或等 fence 卡住，停不下來就當 GPU 卡住（下面 detach、整個留著），不再用無期限的 join。
#ifdef HAVE_XR_VIDEO
    const bool videoPresent = m_Video != nullptr;
    bool videoStopped = true;
    if (m_Video != nullptr) {
        const uint64_t t0 = steadyNowNs();
        videoStopped = m_Video->stopRenderThread(2000000000ull);
        m_ExitTrace.videoStopDurNs = steadyNowNs() - t0;
        m_ExitTrace.videoStopTimedOut = !videoStopped;
    }
#else
    const bool videoPresent = false;
    const bool videoStopped = true;
#endif
    const bool canProbeQueue = m_VkDevice != VK_NULL_HANDLE && m_Queue != VK_NULL_HANDLE && s_Vk.CreateFence &&
                               s_Vk.QueueSubmit && s_Vk.WaitForFences && s_Vk.DestroyFence;
    xrexit::TeardownInput tin;
    tin.renderThreadStopped = videoStopped;
    tin.videoPresent = videoPresent;
    tin.gpuWedgedBefore = gpuWedged();
    tin.canProbeQueue = canProbeQueue;
    if (xrexit::probeBeforeRelease(tin)) {
        m_ExitTrace.idleWaitRun = true;
        m_ExitTrace.idleWaitStartNs = steadyNowNs();
        uint64_t waitedNs = 0;
        tin.queueProbeResult = probeQueueIdle(2000000000ull, &waitedNs);
        m_ExitTrace.idleWaitEndNs = steadyNowNs();
        m_ExitTrace.idleWaitResult = tin.queueProbeResult;
    }
    const xrexit::TeardownPlan plan = xrexit::decideTeardown(tin);
    if (plan.markGpuWedged) {
        if (!videoStopped) {
            markGpuWedged("video render thread did not stop within 2 s at teardown");
        }
        else if (tin.queueProbeResult == 2) {
            markGpuWedged("queue did not go idle within 2 s at teardown");
        }
        else {
            markGpuWedged("queue idle wait failed at teardown");
        }
    }
    if (plan.abandonRuntime) {
        // render thread 還在跑：不釋放 m_Video、不碰任何 runtime／Vulkan 物件（同 frame thread 被放生）。
        m_ExitTrace.destroyFlags |= 2u;
        m_VideoThreadDetached.store(true, std::memory_order_release);
        if (!m_DetachCounted.exchange(true, std::memory_order_acq_rel)) {
            s_XrDetachedContexts.fetch_add(1, std::memory_order_release);
        }
        if (!m_XrLeakLogged) {
            m_XrLeakLogged = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-WATCHDOG] leaking the OpenXR instance, Vulkan device and video; the video render thread is still running");
        }
        return;
    }
#ifdef HAVE_XR_VIDEO
    bool normalReleased = false;
    // X2：影像 swapchain 與 libplacebo 物件要在 session／VkDevice 之前釋放。GPU 已卡住時走 releaseResources(true)，
    // 跳過 pl_gpu_finish／pl_tex_destroy／pl_vulkan_destroy，只清 XR handle 與沒被 GPU 參照的 mailbox 幀。
    if (m_Video != nullptr && (plan.video == xrexit::VideoTeardown::ReleaseNormal ||
                               plan.video == xrexit::VideoTeardown::ReleaseWedged)) {
        const uint64_t t0 = steadyNowNs();
        const bool wedgedRelease = plan.video == xrexit::VideoTeardown::ReleaseWedged;
        m_Video->releaseResources(wedgedRelease);
        delete m_Video;
        m_Video = nullptr;
        normalReleased = !wedgedRelease;
        m_ExitTrace.videoDestroyDurNs = steadyNowNs() - t0;
    }
#else
    const bool normalReleased = false;
#endif
    // 正常釋放完、render thread 停了之後再確認一次 queue 閒著，才拆 XrContext 自己的 swapchain／session／device。
    if (plan.runProbeAfter && normalReleased) {
        m_ExitTrace.postIdleWaitRun = true;
        m_ExitTrace.postIdleWaitStartNs = steadyNowNs();
        uint64_t waitedNs = 0;
        const int ir = probeQueueIdle(2000000000ull, &waitedNs);
        m_ExitTrace.postIdleWaitEndNs = steadyNowNs();
        m_ExitTrace.postIdleWaitResult = ir;
        if (xrexit::postReleaseProbeWedged(canProbeQueue, ir)) {
            if (ir == 2) {
                markGpuWedged("queue did not go idle within 2 s after video destruction");
            }
            else {
                markGpuWedged("queue idle wait failed after video destruction");
            }
        }
    }
    const uint64_t objectsStartNs = steadyNowNs();
    if (m_QuadSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_QuadSwapchain);
        m_QuadSwapchain = XR_NULL_HANDLE;
    }
    if (m_StatusSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_StatusSwapchain);
        m_StatusSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_StatusImages;
    m_StatusImages = nullptr;
    m_StatusImageCount = 0;
    delete[] m_QuadImages;
    m_QuadImages = nullptr;
    m_QuadImageCount = 0;
    if (m_PanelSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_PanelSwapchain);
        m_PanelSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_PanelImages;
    m_PanelImages = nullptr;
    m_PanelImageCount = 0;
    m_PanelUploaded = false;
    if (m_SubSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_SubSwapchain);
        m_SubSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_SubImages;
    m_SubImages = nullptr;
    m_SubImageCount = 0;
    m_SubUploaded = false;
    if (m_HelpSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_HelpSwapchain);
        m_HelpSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_HelpImages;
    m_HelpImages = nullptr;
    m_HelpImageCount = 0;
    m_HelpUploaded = false;
    {
        // 重建後（X5）要重新上傳：把最後一張標成待上傳
        std::lock_guard<std::mutex> lk(m_HelpMutex);
        m_HelpDirty = !m_HelpImg.isNull();
    }
    if (m_ToastSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_ToastSwapchain);
        m_ToastSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_ToastImages;
    m_ToastImages = nullptr;
    m_ToastImageCount = 0;
    m_ToastUploaded = false;
    if (m_IntroSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_IntroSwapchain);
        m_IntroSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_IntroImages;
    m_IntroImages = nullptr;
    m_IntroImageCount = 0;
    m_IntroUploaded = false;
    m_IntroPlaced = false;
    if (m_HudSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_HudSwapchain);
        m_HudSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_HudImages;
    m_HudImages = nullptr;
    m_HudImageCount = 0;
    m_HudUploaded = false;
    m_HudAllowed.store(false, std::memory_order_relaxed);
    {
        // 重建後（X5）要重新上傳：把最後一張標成待上傳（同快捷鍵說明）
        std::lock_guard<std::mutex> lk(m_HudMutex);
        m_HudDirty = !m_HudImg.isNull();
    }
    if (m_BattSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_BattSwapchain);
        m_BattSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_BattImages;
    m_BattImages = nullptr;
    m_BattImageCount = 0;
    m_BattUploaded = false;
    if (m_ShellSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_ShellSwapchain);
        m_ShellSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_ShellImages;
    m_ShellImages = nullptr;
    m_ShellImageCount = 0;
    m_ShellUploaded = false;
    m_ShellLogged = false;
    // §VRDUAL-5A：swapchain 換過之後快照不能沿用。正常銷毀時這裡清掉；卡住提早返回的那條路碰不到。
    m_ShellSnapSc = XR_NULL_HANDLE;
    m_ShellSnapW = 0;
    m_ShellSnapH = 0;
    for (auto& snap : m_ShellSnap) {
        snap.clear();
    }
    m_ShellUpNs = 0;
    m_ShellUpN = m_ShellUpFull = m_ShellUpPart = m_ShellUpSkip = 0;
    m_ShellUpRows = 0;
    for (auto* s : {&m_KbSwapchain, &m_KbHoverSwapchain, &m_KbPressSwapchain}) {
        if (*s != XR_NULL_HANDLE) {
            xrDestroySwapchain(*s);
            *s = XR_NULL_HANDLE;
        }
    }
    for (auto* imgs : {&m_KbImages, &m_KbHoverImages, &m_KbPressImages}) {
        delete[] *imgs;
        *imgs = nullptr;
    }
    m_KbImageCount = m_KbHoverImageCount = m_KbPressImageCount = 0;
    m_KbUploaded = m_KbHoverReady = m_KbPressReady = false;
    // §REVIEW-1104／§VRDUAL-2B：GPU 已卡住或這一槽還沒完成時，staging 可能仍被 command buffer 讀，留下不釋放。
    // handle 仍清成空，下次 bringUp 不會拿已洩漏的記憶體來上傳。
    if (m_VkDevice != VK_NULL_HANDLE && !gpuWedged()) {
        for (UploadSlot& u : m_Upload) {
            if (u.staging != VK_NULL_HANDLE && !u.pending) {
                s_Vk.UnmapMemory(m_VkDevice, u.stagingMem);
                s_Vk.DestroyBuffer(m_VkDevice, u.staging, nullptr);
                s_Vk.FreeMemory(m_VkDevice, u.stagingMem, nullptr);
            }
        }
    }
    for (UploadSlot& u : m_Upload) {
        u.staging = VK_NULL_HANDLE;
        u.stagingMem = VK_NULL_HANDLE;
        u.stagingPtr = nullptr;
        u.stagingSize = 0;
    }
    if (m_PointerSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_PointerSwapchain);
        m_PointerSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_PointerImages;
    m_PointerImages = nullptr;
    m_PointerImageCount = 0;
    m_PointerReady = false;
    if (m_Input != nullptr) {
        m_Input->destroy();  // aim space／actions／action set，要在 session 之前
        delete m_Input;
        m_Input = nullptr;
    }
    if (m_VrCtl != nullptr) {
        m_VrCtl->destroy();  // grip space／actions／action set，要在 session 之前
        delete m_VrCtl;
        m_VrCtl = nullptr;
    }
    m_ActionSet = XR_NULL_HANDLE;
    if (m_FadeSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_FadeSwapchain);
        m_FadeSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_FadeImages;
    m_FadeImages = nullptr;
    m_FadeImageCount = 0;
    m_FadeReady = false;
#ifdef Q_OS_ANDROID
    if (m_QuestBlackSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(m_QuestBlackSwapchain);
        m_QuestBlackSwapchain = XR_NULL_HANDLE;
    }
    delete[] m_QuestBlackImages;
    m_QuestBlackImages = nullptr;
    m_QuestBlackImageCount = 0;
    m_QuestBlackReady = false;
    // §VIPLE-QUEST-P3：下一場重新來（收尾的請求絕對不能留到下一場）
    m_ExitBlankRequested.store(false, std::memory_order_release);
    m_ExitBlankShown.store(false, std::memory_order_release);
    m_QuestBlackShown = false;
    m_LoggedQuestInset = false;
    m_QuestPoseRejectedLogged = 0;
    m_QuestPoseAcceptedLogged = 0;
#endif
    if (m_TrackSpace != XR_NULL_HANDLE) {
        xrDestroySpace(m_TrackSpace);
        m_TrackSpace = XR_NULL_HANDLE;
    }
    m_HavePlayArea = false;
    m_PlayAreaWidthM = 0.0f;
    m_PlayAreaHeightM = 0.0f;
    {
        std::lock_guard<std::mutex> lk(m_HmdMutex);
        m_Hmd = HmdSample();
    }
    m_TimeConv = nullptr;
    if (m_ViewSpace != XR_NULL_HANDLE) {
        xrDestroySpace(m_ViewSpace);
        m_ViewSpace = XR_NULL_HANDLE;
    }
    if (m_LocalSpace != XR_NULL_HANDLE) {
        xrDestroySpace(m_LocalSpace);
        m_LocalSpace = XR_NULL_HANDLE;
    }
    m_ExitTrace.objectsDestroyDurNs = steadyNowNs() - objectsStartNs;  // §XR-EXIT-LOG：swapchain／action／space
    const uint64_t sessionStartNs = steadyNowNs();
    if (m_Session != XR_NULL_HANDLE) {
        if (m_SessionBegun.load()) {
            // xrEndSession 只在 STOPPING 合法；正常路徑 handleStateChange(STOPPING) 已經呼叫過。這裡只剩強制收尾
            // （session 已失效／狀態沒走到 STOPPING），不再對不合法的狀態呼叫；xrDestroySession 本身任何狀態都可呼叫。
            if (m_State.load() == XR_SESSION_STATE_STOPPING) {
                m_ExitTrace.endSessionStartNs = steadyNowNs();
                xrEndSession(m_Session);
                m_ExitTrace.endSessionReturnNs = steadyNowNs();
                m_ExitTrace.endSessionForced = true;
            }
            m_SessionBegun.store(false);
        }
        xrDestroySession(m_Session);
        m_Session = XR_NULL_HANDLE;
    }
    m_ExitTrace.sessionDestroyDurNs = steadyNowNs() - sessionStartNs;
    // §XR-EXIT-LOG：XrSession 已毀，先 xrDestroyInstance 再毀 Vulkan device／instance；VkInstance／VkDevice 在
    // runtime 還持有 XrInstance 的期間都活著（OpenXR Vulkan 綁定的生命週期要求，原本是先 vkDestroy* 再 xrDestroyInstance）。
    if (m_Instance != XR_NULL_HANDLE) {
        const uint64_t xrInstStartNs = steadyNowNs();
        xrDestroyInstance(m_Instance);
        m_Instance = XR_NULL_HANDLE;
        m_ExitTrace.xrInstDestroyDurNs = steadyNowNs() - xrInstStartNs;
    }
    const uint64_t vkStartNs = steadyNowNs();
    if (m_VkDevice != VK_NULL_HANDLE && gpuWedged()) {
        // GPU 工作卡住：vkDestroyDevice 本身也會等 GPU，刻意洩漏 device、command pool 與 fence
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR] GPU wedged - leaking the Vulkan device instead of waiting for it");
    }
    else if (m_VkDevice != VK_NULL_HANDLE) {
        if (s_Vk.DestroyFence) {
            // §XR-EXIT-ORDER：先前 probe 逾時留下的 idle fence，確定 GPU 完成後在這裡一起收。
            for (VkFence f : m_ExitPendingFences) {
                if (f != VK_NULL_HANDLE) {
                    s_Vk.DestroyFence(m_VkDevice, f, nullptr);
                }
            }
            for (UploadSlot& u : m_Upload) {  // §VRDUAL-2B
                if (u.fence != VK_NULL_HANDLE) {
                    s_Vk.DestroyFence(m_VkDevice, u.fence, nullptr);
                }
            }
        }
        if (m_CmdPool != VK_NULL_HANDLE && s_Vk.DestroyCommandPool) s_Vk.DestroyCommandPool(m_VkDevice, m_CmdPool, nullptr);
        if (s_Vk.DestroyDevice) s_Vk.DestroyDevice(m_VkDevice, nullptr);
    }
    // 裝置已卡住時刻意不 DestroyFence（跟 device 一起洩漏）；handle 清掉，下一次 bringUp 不會拿去新 device 收。
    m_ExitPendingFences.clear();
    for (UploadSlot& u : m_Upload) {
        u.fence = VK_NULL_HANDLE;
        u.cmd = VK_NULL_HANDLE;
        u.pending = false;
    }
    m_UploadCursor = 0;
    m_ActiveUpload = -1;
    m_CmdPool = VK_NULL_HANDLE;
    m_VkDevice = VK_NULL_HANDLE;
    m_Queue = VK_NULL_HANDLE;
    // §REVIEW-1111（第二輪）：GPU 卡住時上面刻意不銷毀 device；device 還在就不能銷毀它的 instance
    // （驅動的執行緒可能還在用），一起留著。
    if (m_VkInstance != VK_NULL_HANDLE && s_Vk.DestroyInstance && !gpuWedged()) {
        s_Vk.DestroyInstance(m_VkInstance, nullptr);
    }
    m_VkInstance = VK_NULL_HANDLE;
    m_VkPhysicalDevice = VK_NULL_HANDLE;
    m_ExitTrace.vkDestroyDurNs = steadyNowNs() - vkStartNs;
    // 上一筆上傳的等待狀態跟著 device 一起作廢；留著的話重新 bringUp 之後會去等一個從沒送出過的 fence，
    // 所有貼圖上傳（載入畫面、鍵盤、提示）都被跳過。
    m_CmdTimeoutLogged = false;
    m_SystemId = XR_NULL_SYSTEM_ID;
    m_State.store(0);
    m_ExitTrace.destroyEndNs = steadyNowNs();
    if (hadAnything) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR] destroyed");
    }
}
