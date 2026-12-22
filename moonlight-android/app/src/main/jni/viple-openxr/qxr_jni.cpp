#include "qxr_session.h"

#include "qxr_framemeta.h"
#include "qxr_log.h"
#include "qxr_imu_pose.h"
#include "qxr_synthetic.h"
#include "qxr_tracking.h"
#include "qxr_vrmsg.h"
#include "viple_vr_bridge.h"

#include <android/native_window_jni.h>

#include <android/log.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace {

constexpr uint32_t kMagic = 0x51585231u;
constexpr uint32_t kEmuMagic = 0x51584531u;
// OpenXR 的 XR_MIN_HAPTIC_DURATION。這個檔沒有 include openxr.h。0 微秒要送這個，不是停止。
constexpr int64_t kMinHapticDurationNs = -1;

// §VITURE：push 約 400 Hz，不能拿 lifeMu。stop() 會握著 lifeMu 等上行執行緒結束。
// 存活旗標放在物件外面。delete 之後再解參考 magic 就是 use-after-free。
// castEmu、push、start、stop、destroy 都要先拿這把鎖，slot 的檢查和後續使用才不會分開。
std::mutex g_imuLifeMu;
constexpr int kEmuSlotCount = 4;
std::atomic<uintptr_t> g_emuLive[kEmuSlotCount]{};

std::mutex g_errorMu;
std::string g_lastError;
jclass g_class = nullptr;
jmethodID g_onEnded = nullptr;
jmethodID g_onVrServerError = nullptr;
jmethodID g_onVrNotice = nullptr;

struct QxrNativeHandle {
    // §REVIEW-1215 R044：Java 拿到的 jlong 是 token，不是位址；登記表以 shared_ptr 保存物件，
    // 所有 JNI 入口持有 shared_ptr 到整個呼叫結束，重複／並行 destroy 不會解參考已釋放的 handle。
    jlong token = 0;
    // onFrameSink 在別的執行緒讀。普通 uint32_t 和 nativeDestroy 的寫入會資料競爭。
    std::atomic<uint32_t> magic{kMagic};
    std::atomic<bool> dying{false};
    // §REVIEW-1215 R044：同一個 handle 的 JNI 操作序列化，destroy 不會和 start／stop／pcvrStart 搶同一個 session。
    std::mutex opMu;
    JavaVM* vm = nullptr;
    jobject activity = nullptr;
    QxrSession session;
    // §QUEST-PCVR：追蹤環在 nativePcvrStart 才掛上。沒掛的時候 echoKnown 維持 0。
    QxrFrameMeta frameMeta{nullptr};
    std::mutex pcvrMu;
    bool pcvrStarted = false;
    bool messageSinkSet = false;
    int pcvrHz = 72;
    std::unique_ptr<QxrSampleHistory> history;
    std::unique_ptr<QxrTrackingSender> tracking;
    std::unique_ptr<QxrVrMsg> vrMsg;
};

std::mutex g_qxrRegistryMu;
std::unordered_map<uint64_t, std::shared_ptr<QxrNativeHandle>> g_qxrHandles;
std::atomic<uint64_t> g_nextQxrToken{1};

// bridge 分派表。定義在 QxrEmuHandle 之後，這裡先宣告給 QXR 路徑用。
bool addBridgeReceiver(void* ctx, bool qxr, bool frame, bool message);
bool setBridgeMessageReceiver(void* ctx, bool enabled);
void removeBridgeReceiver(void* ctx);

void setError(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_errorMu);
    g_lastError = message;
}

std::string lastError() {
    std::lock_guard<std::mutex> lock(g_errorMu);
    return g_lastError;
}

std::shared_ptr<QxrNativeHandle> castHandle(jlong raw) {
    // §REVIEW-1215 R044：先在登記表查 token 並抄一份 shared_ptr，再看 magic；未登記（含已 destroy）直接回空。
    if (raw == 0) {
        return nullptr;
    }
    const auto token = static_cast<uint64_t>(raw);
    std::lock_guard<std::mutex> lock(g_qxrRegistryMu);
    const auto it = g_qxrHandles.find(token);
    if (it == g_qxrHandles.end()) {
        return nullptr;
    }
    std::shared_ptr<QxrNativeHandle> handle = it->second;
    if (handle->magic.load(std::memory_order_acquire) != kMagic) {
        return nullptr;
    }
    return handle;
}

// §REVIEW-1215 R044：不修——notifyEnded／notifyVrServerError 在影格執行緒與訊息執行緒直接呼叫 Java；Java 端不可在回呼裡同步呼叫
// nativeStop／nativePcvrStop／nativeDestroy（會等自己所在的執行緒或分派表的寫鎖）。VrStreamActivity 都先轉回主執行緒，
// 在原生層另外擋重入要改回呼的執行緒模型，沒有頭盔驗不了。
void notifyEnded(QxrNativeHandle* handle, int reason) {
    // method id 在 JNI_OnLoad 取好。frame thread 上 FindClass 應用程式類別會拿到錯的 class loader。
    if (handle == nullptr || handle->vm == nullptr || g_class == nullptr || g_onEnded == nullptr) {
        QXR_LOGE("JNI", "onSessionEnded skipped");
        return;
    }
    JavaVM* vm = handle->vm;
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint envResult = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envResult == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            QXR_LOGE("JNI", "AttachCurrentThread failed");
            return;
        }
        attached = true;
    } else if (envResult != JNI_OK || env == nullptr) {
        QXR_LOGE("JNI", "GetEnv failed: %d", static_cast<int>(envResult));
        return;
    }
    // 回呼返回後 frame thread 才把自己標成結束。這裡若同步等另一條正卡在 nativeStop／nativeDestroy 的執行緒，兩邊會互等。
    // §REVIEW-1215 R044：Java 認的是 nativeCreate 回傳的 token，不是原生位址。
    env->CallStaticVoidMethod(g_class, g_onEnded, static_cast<jlong>(handle->token), reason);
    if (env->ExceptionCheck()) {
        QXR_LOGE("JNI", "onSessionEnded threw");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

void notifyVrServerError(QxrNativeHandle* handle, int code) {
    // 跟 onSessionEnded 一樣，method id 在 JNI_OnLoad 取好。回呼在 message sink 裡，返回後 bridge 才放讀鎖。
    if (handle == nullptr || handle->vm == nullptr || g_class == nullptr || g_onVrServerError == nullptr) {
        QXR_LOGE("JNI", "onVrServerError skipped");
        return;
    }
    JavaVM* vm = handle->vm;
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint envResult = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envResult == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            QXR_LOGE("JNI", "AttachCurrentThread failed");
            return;
        }
        attached = true;
    } else if (envResult != JNI_OK || env == nullptr) {
        QXR_LOGE("JNI", "GetEnv failed: %d", static_cast<int>(envResult));
        return;
    }
    // §REVIEW-1215 R044：與 onSessionEnded 一樣傳 token，Java 才對得上 listenerHandle。
    env->CallStaticVoidMethod(g_class, g_onVrServerError, static_cast<jlong>(handle->token), code);
    if (env->ExceptionCheck()) {
        QXR_LOGE("JNI", "onVrServerError threw");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

void notifyVrNoticeToken(JavaVM* vm, jlong token, int code, int reason) {
    // 跟 onSessionEnded 一樣，method id 在 JNI_OnLoad 取好。回呼在 message sink 裡，返回後 bridge 才放讀鎖。
    if (vm == nullptr || g_class == nullptr || g_onVrNotice == nullptr) {
        QXR_LOGE("JNI", "onVrNotice skipped");
        return;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint envResult = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envResult == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
            QXR_LOGE("JNI", "AttachCurrentThread failed");
            return;
        }
        attached = true;
    } else if (envResult != JNI_OK || env == nullptr) {
        QXR_LOGE("JNI", "GetEnv failed: %d", static_cast<int>(envResult));
        return;
    }
    env->CallStaticVoidMethod(g_class, g_onVrNotice, token,
                              static_cast<jint>(code), static_cast<jint>(reason));
    if (env->ExceptionCheck()) {
        QXR_LOGE("JNI", "onVrNotice threw");
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (attached) {
        vm->DetachCurrentThread();
    }
}

void notifyVrNotice(QxrNativeHandle* handle, int code, int reason) {
    if (handle == nullptr) {
        QXR_LOGE("JNI", "onVrNotice skipped");
        return;
    }
    notifyVrNoticeToken(handle->vm, handle->token, code, reason);
}

jlong nativeCreate(JNIEnv* env, jclass, jobject activity, jint streamWidth, jint streamHeight, jint preferredHz) {
    if (activity == nullptr) {
        setError("activity is null");
        return 0;
    }
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK || vm == nullptr) {
        setError("GetJavaVM failed");
        return 0;
    }
    jobject global = env->NewGlobalRef(activity);
    if (global == nullptr) {
        setError("NewGlobalRef(activity) failed");
        return 0;
    }
    std::shared_ptr<QxrNativeHandle> handle;
    try {
        handle = std::make_shared<QxrNativeHandle>();
        handle->vm = vm;
        handle->activity = global;
        QxrSessionCreateInfo info{};
        info.vm = vm;
        info.activity = global;
        info.streamWidth = streamWidth;
        info.streamHeight = streamHeight;
        info.preferredHz = preferredHz;
        std::string error;
        if (!handle->session.create(info, &error)) {
            setError(error.empty() ? "QxrSession::create failed" : error);
            env->DeleteGlobalRef(global);
            return 0;
        }
        QxrNativeHandle* raw = handle.get();
        handle->session.setEndedCallback([raw](int reason) { notifyEnded(raw, reason); });
        // §REVIEW-1215 R044：分派器只在本 handle 成功建立後才加入，失敗路徑不會碰到別顆 handle 的 sink。
        if (!addBridgeReceiver(raw, true, true, false)) {
            setError("nativeCreate bridge receiver table full");
            env->DeleteGlobalRef(global);
            handle->activity = nullptr;
            return 0;
        }
        const uint64_t token = g_nextQxrToken.fetch_add(1, std::memory_order_relaxed);
        if (token == 0) {
            removeBridgeReceiver(raw);
            setError("nativeCreate token exhausted");
            env->DeleteGlobalRef(global);
            handle->activity = nullptr;
            return 0;
        }
        handle->token = static_cast<jlong>(token);
        {
            std::lock_guard<std::mutex> lock(g_qxrRegistryMu);
            g_qxrHandles.emplace(token, handle);
        }
    } catch (const std::exception& ex) {
        setError(ex.what());
        if (handle) {
            removeBridgeReceiver(handle.get());
        }
        env->DeleteGlobalRef(global);
        return 0;
    }
    setError("");
    QXR_LOGI("JNI", "nativeCreate %dx%d hz=%d token=%lld handle=%p", static_cast<int>(streamWidth),
             static_cast<int>(streamHeight), static_cast<int>(preferredHz), static_cast<long long>(handle->token),
             static_cast<void*>(handle.get()));
    return handle->token;
}

jstring nativeLastError(JNIEnv* env, jclass) {
    const std::string message = lastError();
    return env->NewStringUTF(message.c_str());
}

jobject nativeGetDecoderSurface(JNIEnv* env, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        return nullptr;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        return nullptr;
    }
    ANativeWindow* window = handle->session.decoderWindow();
    if (window == nullptr) {
        return nullptr;
    }
    return ANativeWindow_toSurface(env, window);
}

jboolean nativeStart(JNIEnv*, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        setError("nativeStart: bad handle");
        return JNI_FALSE;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        setError("nativeStart: bad handle");
        return JNI_FALSE;
    }
    std::string error;
    if (!handle->session.start(&error)) {
        setError(error.empty() ? "QxrSession::start failed" : error);
        return JNI_FALSE;
    }
    setError("");
    return JNI_TRUE;
}

void stopPcvrUplink(QxrNativeHandle* handle) {
    if (handle == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(handle->pcvrMu);
    if (handle->messageSinkSet) {
        // §REVIEW-1215 R044：只把自己在分派表上的 message 旗標清掉；分派器會等進行中的 message 回呼返回。
        setBridgeMessageReceiver(handle, false);
        handle->messageSinkSet = false;
    }
    handle->session.unbindPcvrTiming();
    if (handle->vrMsg) {
        handle->vrMsg->setTimingFill(nullptr);
    }
    handle->frameMeta.setHistory(nullptr);
    if (handle->tracking) {
        handle->tracking->stop();
    }
    if (handle->vrMsg) {
        handle->vrMsg->stop();
    }
    handle->pcvrStarted = false;
}

void nativeStop(JNIEnv*, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        return;
    }
    stopPcvrUplink(handle.get());
    if (handle->dying.load(std::memory_order_acquire)) {
        return;
    }
    handle->session.stop();
}

void nativeDestroy(JNIEnv* env, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.exchange(true)) {
        return;
    }
    // §REVIEW-1215 R044：先從登記表移除 token；之後重複 destroy 或延遲進來的呼叫查不到 handle。
    {
        std::lock_guard<std::mutex> lock(g_qxrRegistryMu);
        const auto it = g_qxrHandles.find(static_cast<uint64_t>(handle->token));
        if (it != g_qxrHandles.end() && it->second == handle) {
            g_qxrHandles.erase(it);
        }
    }
    // 上行先停。frame 回呼仍可能進來，等下面從分派表移除；這時 history 已經摘掉，onFrame 不會再讀環。
    stopPcvrUplink(handle.get());
    // 先從分派表移除，等進行中的 frame 回呼返回，之後才沒有人讀 magic。
    // 反過來寫的話，回呼執行緒和這裡會同時碰到 magic。
    removeBridgeReceiver(handle.get());
    handle->magic.store(0, std::memory_order_release);
    handle->session.destroy();
    if (handle->activity != nullptr && env != nullptr) {
        env->DeleteGlobalRef(handle->activity);
        handle->activity = nullptr;
    }
    // 最後一個 shared_ptr 由 shared_ptr 自動釋放，若還有其他 JNI 呼叫持有參照就延後到它返回。
}

jfloatArray nativeGetRefreshRates(JNIEnv* env, jclass, jlong raw) {
    auto handle = castHandle(raw);
    std::vector<float> rates;
    if (handle) {
        std::lock_guard<std::mutex> op(handle->opMu);
        if (handle->magic.load(std::memory_order_acquire) == kMagic &&
            !handle->dying.load(std::memory_order_acquire)) {
            rates = handle->session.refreshRates();
        }
    }
    jfloatArray array = env->NewFloatArray(static_cast<jsize>(rates.size()));
    if (array == nullptr) {
        return nullptr;
    }
    if (!rates.empty()) {
        env->SetFloatArrayRegion(array, 0, static_cast<jsize>(rates.size()), rates.data());
    }
    return array;
}

jintArray nativeGetRecommendedEyeSize(JNIEnv* env, jclass, jlong raw) {
    uint32_t width = 0;
    uint32_t height = 0;
    auto handle = castHandle(raw);
    if (handle) {
        std::lock_guard<std::mutex> op(handle->opMu);
        if (handle->magic.load(std::memory_order_acquire) == kMagic &&
            !handle->dying.load(std::memory_order_acquire)) {
            handle->session.recommendedEyeSize(&width, &height);
        }
    }
    jint values[2] = {static_cast<jint>(width), static_cast<jint>(height)};
    jintArray array = env->NewIntArray(2);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetIntArrayRegion(array, 0, 2, values);
    return array;
}

jboolean nativeEnablePcvr(JNIEnv*, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        setError("nativeEnablePcvr: bad handle");
        return JNI_FALSE;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        setError("nativeEnablePcvr: bad handle");
        return JNI_FALSE;
    }
    std::string error;
    try {
        if (!handle->session.enablePcvr(&error)) {
            const std::string message = error.empty() ? "QxrSession::enablePcvr failed" : error;
            setError(message);
            QXR_LOGE("JNI", "nativeEnablePcvr failed: %s", message.c_str());
            return JNI_FALSE;
        }
    }
    catch (const std::exception& ex) {
        setError(ex.what());
        QXR_LOGE("JNI", "nativeEnablePcvr failed: %s", ex.what());
        return JNI_FALSE;
    }
    setError("");
    QXR_LOGI("JNI", "nativeEnablePcvr handle=%p timeConv=%d", static_cast<void*>(handle.get()),
             handle->session.pcvrTimeConversion() ? 1 : 0);
    return JNI_TRUE;
}

jfloatArray nativeGetViewConfig(JNIEnv* env, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        return nullptr;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        return nullptr;
    }
    QxrViewConfig cfg{};
    if (!handle->session.viewConfig(&cfg)) {
        return nullptr;
    }
    // 0..26 不變。27 起是坐姿零點與時間換算，Java 的 VIEW_* 要同一順序。
    const jfloat values[33] = {
        cfg.eyeW,
        cfg.eyeH,
        cfg.refreshHz,
        cfg.leftAngleLeft,
        cfg.leftAngleRight,
        cfg.leftAngleUp,
        cfg.leftAngleDown,
        cfg.leftPosX,
        cfg.leftPosY,
        cfg.leftPosZ,
        cfg.leftRotX,
        cfg.leftRotY,
        cfg.leftRotZ,
        cfg.leftRotW,
        cfg.rightAngleLeft,
        cfg.rightAngleRight,
        cfg.rightAngleUp,
        cfg.rightAngleDown,
        cfg.rightPosX,
        cfg.rightPosY,
        cfg.rightPosZ,
        cfg.rightRotX,
        cfg.rightRotY,
        cfg.rightRotZ,
        cfg.rightRotW,
        cfg.playAreaWidthM,
        cfg.playAreaDepthM,
        cfg.seatedValid,
        cfg.seatedX,
        cfg.seatedY,
        cfg.seatedZ,
        cfg.seatedYawRad,
        cfg.timeConversion,
    };
    jfloatArray array = env->NewFloatArray(33);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetFloatArrayRegion(array, 0, 33, values);
    return array;
}

jboolean nativePcvrStart(JNIEnv*, jclass, jlong raw, jint refreshHz, jint packedW, jint packedH) {
    auto handle = castHandle(raw);
    if (!handle) {
        setError("nativePcvrStart: bad handle");
        return JNI_FALSE;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        setError("nativePcvrStart: bad handle");
        return JNI_FALSE;
    }
    QxrPoseSource* pose = handle->session.pcvrPoseSource();
    if (pose == nullptr) {
        setError("nativePcvrStart: PCVR mode is not enabled");
        QXR_LOGE("JNI", "nativePcvrStart refused: PCVR mode is not enabled");
        return JNI_FALSE;
    }
    int hz = static_cast<int>(refreshHz);
    if (hz <= 0) {
        QXR_LOGI("JNI", "nativePcvrStart refreshHz=%d invalid; using 72", hz);
        hz = 72;
    }
    std::lock_guard<std::mutex> guard(handle->pcvrMu);
    if (handle->dying.load(std::memory_order_acquire)) {
        return JNI_FALSE;
    }
    if (handle->pcvrStarted) {
        return JNI_TRUE;
    }
    const int flags = LiGetVrFlags();
    if ((flags & VIPLE_VR_SF_ENABLED) == 0) {
        QXR_LOGE("JNI", "nativePcvrStart refused: vrFlags=0x%x (VIPLE_VR_SF_ENABLED not set)", flags);
        setError("nativePcvrStart: VIPLE_VR_SF_ENABLED is not set");
        return JNI_FALSE;
    }
    const char* sourceName = handle->session.pcvrTimeConversion() ? "xr-thread" : "xr-frameloop";
    try {
        if (!handle->history) {
            handle->history = std::make_unique<QxrSampleHistory>();
        }
        if (!handle->tracking) {
            handle->tracking = std::make_unique<QxrTrackingSender>(pose, handle->history.get());
        }
        if (handle->vrMsg && handle->pcvrHz != hz) {
            handle->vrMsg->stop();
            handle->vrMsg.reset();
        }
        QxrNativeHandle* raw = handle.get();
        if (!handle->vrMsg) {
            handle->vrMsg = std::make_unique<QxrVrMsg>(hz);
            handle->vrMsg->setHapticCallback([raw](const VIPLE_VR_TLV_HAPTIC& haptic) {
                int hand = -1;
                if (haptic.device == VIPLE_VR_POSE_LEFT) {
                    hand = 0;
                }
                else if (haptic.device == VIPLE_VR_POSE_RIGHT) {
                    hand = 1;
                }
                else {
                    return;
                }
                // durationUs 0 是最短脈衝，不是停止。停止只看振幅。
                const int64_t durationNs = haptic.durationUs == 0
                    ? kMinHapticDurationNs
                    : static_cast<int64_t>(haptic.durationUs) * 1000;
                raw->session.queuePcvrHaptic(hand, durationNs, haptic.frequencyHz, haptic.amplitude);
            });
        }
        // 模擬與 IMU 不掛這個。回呼不可拿 pcvrMu，也不可呼叫 VipleVrBridgeSet*。
        handle->vrMsg->setServerErrorCallback([raw](uint16_t code) {
            notifyVrServerError(raw, static_cast<int>(code));
        });
        handle->vrMsg->setNoticeCallback([raw](uint8_t code, uint8_t reason) {
            notifyVrNotice(raw, static_cast<int>(code), static_cast<int>(reason));
        });
        handle->vrMsg->setTimingFill([raw](QxrClientTimingFill* out) {
            return raw->session.copyPcvrTiming(out);
        });
        handle->session.bindPcvrTiming(&handle->frameMeta, handle->history.get());
        handle->pcvrHz = hz;
        handle->frameMeta.setHistory(handle->history.get());
        // §REVIEW-1215 R044：只把自己這顆 handle 的 message 旗標打開，不覆蓋其他人的 sink。
        if (!setBridgeMessageReceiver(raw, true)) {
            throw std::runtime_error("bridge receiver is not registered");
        }
        handle->messageSinkSet = true;
        handle->tracking->start(hz, sourceName);
        handle->vrMsg->start();
        std::string armError;
        if (!handle->session.armPcvrOutput(static_cast<int32_t>(packedW), static_cast<int32_t>(packedH), &armError)) {
            throw std::runtime_error(armError.empty() ? "armPcvrOutput failed" : armError);
        }
        handle->pcvrStarted = true;
    }
    catch (const std::exception& ex) {
        handle->session.unbindPcvrTiming();
        if (handle->vrMsg) {
            handle->vrMsg->setTimingFill(nullptr);
        }
        handle->frameMeta.setHistory(nullptr);
        if (handle->messageSinkSet) {
            // §REVIEW-1215 R044：清自己的 message 旗標，分派器會等進行中的回呼返回。
            setBridgeMessageReceiver(handle.get(), false);
            handle->messageSinkSet = false;
        }
        if (handle->tracking) {
            handle->tracking->stop();
        }
        if (handle->vrMsg) {
            handle->vrMsg->stop();
        }
        handle->pcvrStarted = false;
        setError(ex.what());
        QXR_LOGE("JNI", "nativePcvrStart failed: %s", ex.what());
        return JNI_FALSE;
    }
    setError("");
    QXR_LOGI("JNI", "nativePcvrStart hz=%d packed=%dx%d source=%s handle=%p", hz, static_cast<int>(packedW),
             static_cast<int>(packedH), sourceName, static_cast<void*>(handle.get()));
    return JNI_TRUE;
}

void nativePcvrStop(JNIEnv*, jclass, jlong raw) {
    auto handle = castHandle(raw);
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> op(handle->opMu);
    if (handle->magic.load(std::memory_order_acquire) != kMagic || handle->dying.load(std::memory_order_acquire)) {
        return;
    }
    stopPcvrUplink(handle.get());
}

// §QUEST-VR：手機模擬。不建構 QxrSession，函式裡也不能呼叫 xr*。
// 這個 .so 連結了 OpenXR loader，但載入跟 JNI_OnLoad 都不會去建立 instance。
struct QxrEmuHandle {
    std::atomic<uint32_t> magic{kEmuMagic};
    std::atomic<bool> dying{false};
    std::mutex lifeMu;
    bool started = false;
    int refreshHz = 72;
    std::unique_ptr<QxrPoseSource> source;
    const char* sourceName = "sine";
    QxrImuPoseSource* imu = nullptr;
    std::unique_ptr<QxrSampleHistory> history;
    std::unique_ptr<QxrTrackingSender> tracking;
    std::unique_ptr<QxrFrameMeta> frameMeta;
    std::unique_ptr<QxrVrMsg> vrMsg;
};

// §REVIEW-1215 R044：bridge 只有一組全域 frame/message slot，多顆 handle 共用分派器。
// 分派表只登記成功建立（QXR）或成功 claim slot（模擬／IMU）的 handle，destroy 只移除自己那格，
// 不會再出現建立失敗或銷毀其中一顆就把別顆 handle 的 sink 清空的情形。
// 分派器一旦裝上就留著（空表時直接返回）。
// 鎖的結構跟 viple_vr_bridge.c 一樣：frame 與 message 各一張表、各一把讀寫鎖，兩邊的回呼不會互相等，
// 同一邊的回呼也可以並行。分派器握讀鎖到回呼返回；增刪握寫鎖，寫鎖會等進行中的回呼結束，
// 所以 remove 返回之後不會再有人碰那個 ctx。不可握著表的鎖呼叫 VipleVrBridgeSet*（會和 bridge 的讀鎖互等）。
constexpr int kBridgeReceiverCap = 16;
struct BridgeReceiver {
    void* ctx = nullptr;
    bool qxr = false;
};
struct BridgeTable {
    std::shared_mutex mu;
    BridgeReceiver slots[kBridgeReceiverCap];
};
BridgeTable g_bridgeFrame;
BridgeTable g_bridgeMessage;

void bridgeFrameDispatch(void*, int frameNumber, const VIPLE_VR_FRAME_META* meta, uint64_t, uint64_t, uint32_t, int) {
    std::shared_lock<std::shared_mutex> lock(g_bridgeFrame.mu);
    for (auto& receiver : g_bridgeFrame.slots) {
        if (receiver.ctx == nullptr) {
            continue;
        }
        if (receiver.qxr) {
            auto* handle = static_cast<QxrNativeHandle*>(receiver.ctx);
            if (handle->magic.load(std::memory_order_acquire) != kMagic) {
                continue;
            }
            // 不可呼叫 VipleVrBridgeSet*：bridge 取消時會等這次回呼結束，再拿寫鎖會死結。
            handle->frameMeta.onFrame(frameNumber, meta);
        } else {
            auto* handle = static_cast<QxrEmuHandle*>(receiver.ctx);
            if (handle->magic.load(std::memory_order_acquire) != kEmuMagic) {
                continue;
            }
            if (handle->frameMeta != nullptr) {
                handle->frameMeta->onFrame(frameNumber, meta);
            }
        }
    }
}

void bridgeMessageDispatch(void*, const uint8_t* tlv, int length) {
    std::shared_lock<std::shared_mutex> lock(g_bridgeMessage.mu);
    for (auto& receiver : g_bridgeMessage.slots) {
        if (receiver.ctx == nullptr) {
            continue;
        }
        if (receiver.qxr) {
            auto* handle = static_cast<QxrNativeHandle*>(receiver.ctx);
            if (handle->magic.load(std::memory_order_acquire) != kMagic) {
                continue;
            }
            // 不拿 pcvrMu。stop 握著那把鎖等這個回呼結束，再拿一次會死結。
            if (handle->vrMsg != nullptr) {
                handle->vrMsg->onMessage(tlv, length);
            }
        } else {
            auto* handle = static_cast<QxrEmuHandle*>(receiver.ctx);
            if (handle->magic.load(std::memory_order_acquire) != kEmuMagic) {
                continue;
            }
            if (handle->vrMsg != nullptr) {
                handle->vrMsg->onMessage(tlv, length);
            }
        }
    }
}

bool bridgeTableAdd(BridgeTable& table, void* ctx, bool qxr) {
    std::unique_lock<std::shared_mutex> lock(table.mu);
    for (auto& receiver : table.slots) {
        if (receiver.ctx == ctx) {
            receiver.qxr = qxr;
            return true;
        }
    }
    for (auto& receiver : table.slots) {
        if (receiver.ctx == nullptr) {
            receiver.ctx = ctx;
            receiver.qxr = qxr;
            return true;
        }
    }
    return false;
}

// 寫鎖會等進行中的分派（＝回呼）結束才拿得到。
void bridgeTableRemove(BridgeTable& table, void* ctx) {
    std::unique_lock<std::shared_mutex> lock(table.mu);
    for (auto& receiver : table.slots) {
        if (receiver.ctx == ctx) {
            receiver = BridgeReceiver{};
        }
    }
}

bool addBridgeReceiver(void* ctx, bool qxr, bool frame, bool message) {
    if (ctx == nullptr) {
        return false;
    }
    // 先把 bridge slot 指向分派器（這時沒有握表的鎖）。
    if (frame) {
        VipleVrBridgeSetFrameSink(bridgeFrameDispatch, nullptr);
        if (!bridgeTableAdd(g_bridgeFrame, ctx, qxr)) {
            return false;
        }
    }
    if (message) {
        VipleVrBridgeSetMessageSink(bridgeMessageDispatch, nullptr);
        if (!bridgeTableAdd(g_bridgeMessage, ctx, qxr)) {
            if (frame) {
                bridgeTableRemove(g_bridgeFrame, ctx);
            }
            return false;
        }
    }
    return true;
}

// 只給已經用 addBridgeReceiver 登記過 frame 的 handle 用（QXR 在 nativePcvrStart／stopPcvrUplink 開關 message）。
bool setBridgeMessageReceiver(void* ctx, bool enabled) {
    if (ctx == nullptr) {
        return false;
    }
    if (!enabled) {
        bridgeTableRemove(g_bridgeMessage, ctx);
        return true;
    }
    bool qxr = false;
    bool registered = false;
    {
        std::shared_lock<std::shared_mutex> lock(g_bridgeFrame.mu);
        for (auto& receiver : g_bridgeFrame.slots) {
            if (receiver.ctx == ctx) {
                qxr = receiver.qxr;
                registered = true;
                break;
            }
        }
    }
    if (!registered) {
        return false;
    }
    VipleVrBridgeSetMessageSink(bridgeMessageDispatch, nullptr);
    return bridgeTableAdd(g_bridgeMessage, ctx, qxr);
}

void removeBridgeReceiver(void* ctx) {
    if (ctx == nullptr) {
        return;
    }
    bridgeTableRemove(g_bridgeMessage, ctx);
    bridgeTableRemove(g_bridgeFrame, ctx);
}

bool claimEmuSlot(QxrEmuHandle* handle) {
    const auto key = reinterpret_cast<uintptr_t>(handle);
    for (auto& slot : g_emuLive) {
        uintptr_t expected = 0;
        if (slot.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
            return true;
        }
    }
    return false;
}

void releaseEmuSlot(uintptr_t key) {
    for (auto& slot : g_emuLive) {
        uintptr_t expected = key;
        if (slot.compare_exchange_strong(expected, static_cast<uintptr_t>(0), std::memory_order_acq_rel)) {
            return;
        }
    }
}

bool emuSlotLive(uintptr_t key) {
    for (const auto& slot : g_emuLive) {
        if (slot.load(std::memory_order_acquire) == key) {
            return true;
        }
    }
    return false;
}

// 呼叫端已持有 g_imuLifeMu。先看物件外的原子旗標，再看 magic 與 dying。
QxrEmuHandle* castEmu(jlong raw) {
    if (raw == 0) {
        return nullptr;
    }
    const auto key = static_cast<uintptr_t>(raw);
    if (!emuSlotLive(key)) {
        return nullptr;
    }
    auto* handle = reinterpret_cast<QxrEmuHandle*>(key);
    if (handle->magic.load(std::memory_order_acquire) != kEmuMagic) {
        return nullptr;
    }
    if (handle->dying.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return handle;
}

void logEmuHaptic(const VIPLE_VR_TLV_HAPTIC& haptic) {
    const char* hand = haptic.device == VIPLE_VR_POSE_LEFT ? "left"
                       : haptic.device == VIPLE_VR_POSE_RIGHT ? "right"
                                                              : "other";
    QXR_LOGI("EMU", "haptic hand=%s durationUs=%u freq=%.1f Hz amp=%.2f id=%u",
             hand, haptic.durationUs, static_cast<double>(haptic.frequencyHz),
             static_cast<double>(haptic.amplitude), haptic.eventId);
}

// §VR-NOTICE：模擬／IMU（Game 的 vr_emulate／glasses_vr）也要把 host 的提示送進 Java。
// 回呼在 message sink 執行緒，只帶 vm 與 handle token（Java 端已用同一個 handle 登記 listener）。
void attachEmuNoticeCallback(JNIEnv* env, QxrEmuHandle* handle) {
    JavaVM* vm = nullptr;
    if (env == nullptr || handle == nullptr || handle->vrMsg == nullptr
        || env->GetJavaVM(&vm) != JNI_OK || vm == nullptr) {
        QXR_LOGE("EMU", "vr notice callback unavailable");
        return;
    }
    const jlong token = static_cast<jlong>(reinterpret_cast<uintptr_t>(handle));
    handle->vrMsg->setNoticeCallback([vm, token](uint8_t code, uint8_t reason) {
        notifyVrNoticeToken(vm, token, static_cast<int>(code), static_cast<int>(reason));
    });
}

jlong nativeEmuCreate(JNIEnv* env, jclass, jint refreshHz, jstring motionText) {
    int hz = static_cast<int>(refreshHz);
    if (hz <= 0) {
        QXR_LOGI("EMU", "nativeEmuCreate refreshHz=%d invalid; using 72", hz);
        hz = 72;
    }
    std::string motion = "sine";
    if (motionText != nullptr) {
        const char* utf = env->GetStringUTFChars(motionText, nullptr);
        if (utf != nullptr) {
            motion.assign(utf);
            env->ReleaseStringUTFChars(motionText, utf);
        }
    }

    QxrEmuHandle* handle = nullptr;
    try {
        handle = new QxrEmuHandle();
        handle->refreshHz = hz;
        handle->history = std::make_unique<QxrSampleHistory>();
        auto synthetic = std::make_unique<QxrSyntheticPose>(motion);
        handle->sourceName = synthetic->motionName();
        handle->source = std::move(synthetic);
        handle->tracking = std::make_unique<QxrTrackingSender>(handle->source.get(), handle->history.get());
        handle->frameMeta = std::make_unique<QxrFrameMeta>(handle->history.get());
        handle->vrMsg = std::make_unique<QxrVrMsg>(hz);
        handle->vrMsg->setHapticCallback(logEmuHaptic);
        attachEmuNoticeCallback(env, handle);
    } catch (const std::exception& ex) {
        setError(ex.what());
        delete handle;
        return 0;
    } catch (...) {
        setError("nativeEmuCreate failed");
        delete handle;
        return 0;
    }

    bool claimed = false;
    {
        std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
        claimed = claimEmuSlot(handle);
    }
    if (!claimed) {
        delete handle;
        setError("nativeEmuCreate no slot");
        QXR_LOGE("EMU", "nativeEmuCreate no live slot");
        return 0;
    }
    // §REVIEW-1215 R044：成功 claim slot 後才加入 bridge 分派表，失敗路徑不會動到別顆 handle 的 sink。
    if (!addBridgeReceiver(handle, false, true, true)) {
        std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
        releaseEmuSlot(reinterpret_cast<uintptr_t>(handle));
        delete handle;
        setError("nativeEmuCreate bridge receiver table full");
        QXR_LOGE("EMU", "nativeEmuCreate no bridge receiver slot");
        return 0;
    }
    setError("");
    QXR_LOGI("EMU", "nativeEmuCreate hz=%d motion=%s handle=%p", hz, handle->sourceName,
             static_cast<void*>(handle));
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(handle));
}

void nativeEmuStart(JNIEnv*, jclass, jlong raw) {
    std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(handle->lifeMu);
    if (handle->dying.load(std::memory_order_acquire) || handle->started) {
        return;
    }
    const int flags = LiGetVrFlags();
    if ((flags & VIPLE_VR_SF_ENABLED) == 0) {
        QXR_LOGE("EMU", "nativeEmuStart refused: vrFlags=0x%x (VIPLE_VR_SF_ENABLED not set)", flags);
        return;
    }
    try {
        handle->tracking->start(handle->refreshHz, handle->sourceName);
        handle->vrMsg->start();
        handle->started = true;
    } catch (const std::exception& ex) {
        // §REVIEW-1215 R044：執行緒建立失敗不可讓例外跨過 JNI 邊界；回滾已啟動的那一半並保持 started=false。
        handle->tracking->stop();
        handle->vrMsg->stop();
        handle->started = false;
        setError(std::string("nativeEmuStart: ") + ex.what());
        QXR_LOGE("EMU", "nativeEmuStart failed: %s", ex.what());
    } catch (...) {
        handle->tracking->stop();
        handle->vrMsg->stop();
        handle->started = false;
        setError("nativeEmuStart failed");
        QXR_LOGE("EMU", "nativeEmuStart failed");
    }
}

void nativeEmuStop(JNIEnv*, jclass, jlong raw) {
    std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> guard(handle->lifeMu);
    if (!handle->started) {
        return;
    }
    handle->tracking->stop();
    handle->vrMsg->stop();
    handle->started = false;
}

void nativeEmuDestroy(JNIEnv*, jclass, jlong raw) {
    if (raw == 0) {
        return;
    }
    QxrEmuHandle* handle = nullptr;
    {
        // 清掉 slot 與 magic 之後才放開鎖。push 醒來時不會再解參考這塊記憶體。
        std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
        const auto key = static_cast<uintptr_t>(raw);
        if (!emuSlotLive(key)) {
            return;
        }
        handle = reinterpret_cast<QxrEmuHandle*>(key);
        if (handle->magic.load(std::memory_order_acquire) != kEmuMagic) {
            releaseEmuSlot(key);
            return;
        }
        if (handle->dying.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        releaseEmuSlot(key);
        handle->imu = nullptr;
        handle->magic.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> guard(handle->lifeMu);
        if (handle->started) {
            handle->tracking->stop();
            handle->vrMsg->stop();
            handle->started = false;
        }
    }
    // §REVIEW-1215 R044：只從分派表移除自己那格；分派器會等進行中的回呼返回才放行，之後才可釋放。
    removeBridgeReceiver(handle);
    QXR_LOGI("EMU", "nativeEmuDestroy handle=%p", static_cast<void*>(handle));
    delete handle;
}

jlong nativeImuCreate(JNIEnv* env, jclass, jint refreshHz) {
    int hz = static_cast<int>(refreshHz);
    if (hz <= 0) {
        __android_log_print(ANDROID_LOG_INFO, "VipleViture",
                            "[VIPLE-VITURE] nativeImuCreate refreshHz=%d invalid; using 60", hz);
        hz = 60;
    }
    QxrEmuHandle* handle = nullptr;
    try {
        handle = new QxrEmuHandle();
        handle->refreshHz = hz;
        handle->history = std::make_unique<QxrSampleHistory>();
        auto imu = std::make_unique<QxrImuPoseSource>();
        handle->imu = imu.get();
        handle->source = std::move(imu);
        handle->sourceName = "imu";
        handle->tracking = std::make_unique<QxrTrackingSender>(handle->source.get(), handle->history.get());
        handle->frameMeta = std::make_unique<QxrFrameMeta>(handle->history.get());
        handle->vrMsg = std::make_unique<QxrVrMsg>(hz);
        handle->vrMsg->setHapticCallback(logEmuHaptic);
        attachEmuNoticeCallback(env, handle);
    } catch (const std::exception& ex) {
        setError(ex.what());
        delete handle;
        return 0;
    } catch (...) {
        setError("nativeImuCreate failed");
        delete handle;
        return 0;
    }
    bool claimed = false;
    {
        std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
        claimed = claimEmuSlot(handle);
    }
    if (!claimed) {
        delete handle;
        setError("nativeImuCreate no slot");
        __android_log_print(ANDROID_LOG_INFO, "VipleViture",
                            "[VIPLE-VITURE] nativeImuCreate no live slot");
        return 0;
    }
    // §REVIEW-1215 R044：成功 claim slot 後才加入 bridge 分派表，失敗路徑不會動到別顆 handle 的 sink。
    if (!addBridgeReceiver(handle, false, true, true)) {
        std::lock_guard<std::mutex> imuGuard(g_imuLifeMu);
        releaseEmuSlot(reinterpret_cast<uintptr_t>(handle));
        delete handle;
        setError("nativeImuCreate bridge receiver table full");
        __android_log_print(ANDROID_LOG_INFO, "VipleViture",
                            "[VIPLE-VITURE] nativeImuCreate no bridge receiver slot");
        return 0;
    }
    setError("");
    __android_log_print(ANDROID_LOG_INFO, "VipleViture",
                        "[VIPLE-VITURE] nativeImuCreate handle=%p", static_cast<void*>(handle));
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(handle));
}

void nativeImuPush(JNIEnv*, jclass, jlong raw, jfloat qw, jfloat qx, jfloat qy, jfloat qz,
                   jfloat wx, jfloat wy, jfloat wz, jlong sourceTimeNs) {
    std::lock_guard<std::mutex> life(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr || handle->imu == nullptr) {
        return;
    }
    handle->imu->push(qw, qx, qy, qz, wx, wy, wz, static_cast<int64_t>(sourceTimeNs));
}

void nativeImuSetController(JNIEnv*, jclass, jlong raw, jint buttons, jfloat trigger) {
    std::lock_guard<std::mutex> life(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr || handle->imu == nullptr) {
        return;
    }
    handle->imu->setRightController(static_cast<uint32_t>(buttons), trigger);
}

// §VITURE-WARP：outXyzw 由 Java 配置。Get／SetFloatArrayRegion 都走呼叫端那塊，不另配。
bool readWarpOut(JNIEnv* env, jfloatArray outXyzw, float q[4]) {
    if (outXyzw == nullptr) {
        return false;
    }
    const jsize length = env->GetArrayLength(outXyzw);
    if (env->ExceptionCheck() || length < 4) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    env->GetFloatArrayRegion(outXyzw, 0, 4, q);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

bool writeWarpOut(JNIEnv* env, jfloatArray outXyzw, const float q[4]) {
    env->SetFloatArrayRegion(outXyzw, 0, 4, q);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return true;
}

jboolean nativeWarpRenderPose(JNIEnv* env, jclass, jlong raw, jlong ptsUs, jfloatArray outXyzw) {
    float q[4];
    if (!readWarpOut(env, outXyzw, q)) {
        return JNI_FALSE;
    }
    std::lock_guard<std::mutex> life(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr || handle->frameMeta == nullptr) {
        return JNI_FALSE;
    }
    if (!handle->frameMeta->lookupRenderPose(static_cast<int64_t>(ptsUs), q)) {
        return JNI_FALSE;
    }
    return writeWarpOut(env, outXyzw, q) ? JNI_TRUE : JNI_FALSE;
}

jboolean nativeWarpCurrentPose(JNIEnv* env, jclass, jlong raw, jlong displayAheadNs, jfloatArray outXyzw) {
    float q[4];
    if (!readWarpOut(env, outXyzw, q)) {
        return JNI_FALSE;
    }
    std::lock_guard<std::mutex> life(g_imuLifeMu);
    QxrEmuHandle* handle = castEmu(raw);
    if (handle == nullptr || handle->imu == nullptr) {
        return JNI_FALSE;
    }
    if (!handle->imu->currentPose(q, static_cast<int64_t>(displayAheadNs))) {
        return JNI_FALSE;
    }
    return writeWarpOut(env, outXyzw, q) ? JNI_TRUE : JNI_FALSE;
}

bool cacheJavaClass(JNIEnv* env) {
    jclass local = env->FindClass("com/limelight/vr/QxrNative");
    if (local == nullptr) {
        QXR_LOGE("JNI", "FindClass com/limelight/vr/QxrNative failed");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    g_class = reinterpret_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    if (g_class == nullptr) {
        return false;
    }
    g_onEnded = env->GetStaticMethodID(g_class, "onSessionEnded", "(JI)V");
    if (g_onEnded == nullptr) {
        QXR_LOGE("JNI", "GetStaticMethodID onSessionEnded failed");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    g_onVrServerError = env->GetStaticMethodID(g_class, "onVrServerError", "(JI)V");
    if (g_onVrServerError == nullptr) {
        QXR_LOGE("JNI", "GetStaticMethodID onVrServerError failed");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    g_onVrNotice = env->GetStaticMethodID(g_class, "onVrNotice", "(JII)V");
    if (g_onVrNotice == nullptr) {
        QXR_LOGE("JNI", "GetStaticMethodID onVrNotice failed");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    return true;
}

}  // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
        return JNI_ERR;
    }
    if (!cacheJavaClass(env)) {
        return JNI_ERR;
    }
    JNINativeMethod methods[] = {
        {"nativeCreate", "(Landroid/app/Activity;III)J", reinterpret_cast<void*>(nativeCreate)},
        {"nativeLastError", "()Ljava/lang/String;", reinterpret_cast<void*>(nativeLastError)},
        {"nativeGetDecoderSurface", "(J)Landroid/view/Surface;", reinterpret_cast<void*>(nativeGetDecoderSurface)},
        {"nativeStart", "(J)Z", reinterpret_cast<void*>(nativeStart)},
        {"nativeStop", "(J)V", reinterpret_cast<void*>(nativeStop)},
        {"nativeDestroy", "(J)V", reinterpret_cast<void*>(nativeDestroy)},
        {"nativeGetRefreshRates", "(J)[F", reinterpret_cast<void*>(nativeGetRefreshRates)},
        {"nativeGetRecommendedEyeSize", "(J)[I", reinterpret_cast<void*>(nativeGetRecommendedEyeSize)},
        {"nativeEnablePcvr", "(J)Z", reinterpret_cast<void*>(nativeEnablePcvr)},
        {"nativeGetViewConfig", "(J)[F", reinterpret_cast<void*>(nativeGetViewConfig)},
        {"nativePcvrStart", "(JIII)Z", reinterpret_cast<void*>(nativePcvrStart)},
        {"nativePcvrStop", "(J)V", reinterpret_cast<void*>(nativePcvrStop)},
        {"nativeEmuCreate", "(ILjava/lang/String;)J", reinterpret_cast<void*>(nativeEmuCreate)},
        {"nativeEmuStart", "(J)V", reinterpret_cast<void*>(nativeEmuStart)},
        {"nativeEmuStop", "(J)V", reinterpret_cast<void*>(nativeEmuStop)},
        {"nativeEmuDestroy", "(J)V", reinterpret_cast<void*>(nativeEmuDestroy)},
        {"nativeImuCreate", "(I)J", reinterpret_cast<void*>(nativeImuCreate)},
        {"nativeImuPush", "(JFFFFFFFJ)V", reinterpret_cast<void*>(nativeImuPush)},
        {"nativeImuSetController", "(JIF)V", reinterpret_cast<void*>(nativeImuSetController)},
        {"nativeWarpRenderPose", "(JJ[F)Z", reinterpret_cast<void*>(nativeWarpRenderPose)},
        {"nativeWarpCurrentPose", "(JJ[F)Z", reinterpret_cast<void*>(nativeWarpCurrentPose)},
    };
    if (env->RegisterNatives(g_class, methods, static_cast<jint>(sizeof(methods) / sizeof(methods[0]))) != JNI_OK) {
        QXR_LOGE("JNI", "RegisterNatives failed");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return JNI_ERR;
    }
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNI_OnUnload(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || env == nullptr) {
        return;
    }
    if (g_class != nullptr) {
        env->DeleteGlobalRef(g_class);
        g_class = nullptr;
    }
    g_onEnded = nullptr;
}
