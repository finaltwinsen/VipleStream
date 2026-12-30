#include <jni.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <Limelight.h>
#include "viple_vr_bridge.h"  // §QUEST-VR
#include "HolePunch.h"  // VipleStream: LiHolePunch + LocalControlPort
extern void PyroWaveAndroid_SetCurrentDecodeUnit(PDECODE_UNIT du);
#ifdef VIPLE_MPQUIC
#include "PlatformNetIf.h"
// §Q Phase 5 (5f) — forward decl, avoids pulling picoquic headers here.
extern void quicSetTicketStorePath(const char* path);

#ifdef VIPLE_MPQUIC
// §REVIEW-1213 H4：Java 在 startConnection 之前設的 host QUIC 憑證指紋；startConnection 複製進 STREAM_CONFIGURATION 後清掉，
// 不會留到下一場。同一條執行緒（NvConnection 的連線執行緒）先後呼叫，不必上鎖。
static char s_quicPeerCertSha256[sizeof(((STREAM_CONFIGURATION*)0)->quicPeerCertSha256)];
// §Q-DUP：Java 在 startConnection 之前設的 dup 協商結果；startConnection 複製進
// STREAM_CONFIGURATION 後清掉，每一場都要重新設（開或關）。
static int s_quicDup;
// §Q-DUP-INPUT：Java 在 startConnection 之前設的輸入 dup 協商結果，用法同 s_quicDup
static int s_quicDupInput;
// §Q-PUNCH：Java 在 startConnection 之前設的打洞協商結果，用法同 s_quicDup
static int s_quicPunch;
// §CELL-CAP：Java 在 startConnection 之前設的計量上限；startConnection 複製進
// STREAM_CONFIGURATION 後清掉，每一場都要重新設（0＝不限）。
static uint64_t s_quicMeteredCapBytes;
#endif
#endif

#include <opus_multistream.h>
#include <android/log.h>

#include <cpu-features.h>
#include <net/if.h>  // §REVIEW-1104：if_nametoindex

static OpusMSDecoder* Decoder;
static OPUS_MULTISTREAM_CONFIGURATION OpusConfig;

static JavaVM *JVM;
static pthread_key_t JniEnvKey;
static pthread_once_t JniEnvKeyInitOnce = PTHREAD_ONCE_INIT;
static jclass GlobalBridgeClass;
static jmethodID BridgeDrSetupMethod;
static jmethodID BridgeDrStartMethod;
static jmethodID BridgeDrStopMethod;
static jmethodID BridgeDrCleanupMethod;
static jmethodID BridgeDrSubmitDecodeUnitMethod;
static jmethodID BridgeArInitMethod;
static jmethodID BridgeArStartMethod;
static jmethodID BridgeArStopMethod;
static jmethodID BridgeArCleanupMethod;
static jmethodID BridgeArPlaySampleMethod;
static jmethodID BridgeClStageStartingMethod;
static jmethodID BridgeClStageCompleteMethod;
static jmethodID BridgeClStageFailedMethod;
static jmethodID BridgeClConnectionStartedMethod;
static jmethodID BridgeClConnectionTerminatedMethod;
static jmethodID BridgeClRumbleMethod;
static jmethodID BridgeClConnectionStatusUpdateMethod;
static jmethodID BridgeClSetHdrModeMethod;
static jmethodID BridgeClRumbleTriggersMethod;
static jmethodID BridgeClSetMotionEventStateMethod;
static jmethodID BridgeClSetControllerLEDMethod;
static jmethodID BridgeClScHidFeatureRequestMethod;
static jmethodID BridgeClDisplayTransientMessageMethod;  // §CELL-CAP
static jmethodID BridgeClClientCursorStateMethod;  // §CLIENT-CURSOR
static jmethodID BridgeClClientCursorChunkMethod;  // §CLIENT-CURSOR
static jbyteArray DecodedFrameBuffer;
// §PERF-1113：PyroWave 場次的影像資料由 native 直接從 bufferList 讀（thread-local 的 decode unit），
// Java 那份 byte[] 沒人看，記下來好跳過每幀的整幀複製。只在 BridgeDrSetup 寫、解碼執行緒讀。
static int DecoderIsPyroWave;
static jshortArray DecodedAudioBuffer;
// §CLIENT-CURSOR：Java 在 startConnection 之前設的協商結果；startConnection 複製進
// STREAM_CONFIGURATION 後清掉，每一場都要重新設（開或關；跟 MPQUIC 無關，不放進那個 #ifdef）。
static int s_clientCursor;

static void DetachThread(void* context) {
    (void)context;
    (*JVM)->DetachCurrentThread(JVM);
}

static void JniEnvKeyInit(void) {
    // Create a TLS slot for the JNIEnv. We aren't in
    // a pthread during init, so we must wait until we
    // are to initialize this.
    if (pthread_key_create(&JniEnvKey, DetachThread) != 0) {
        __android_log_print(ANDROID_LOG_FATAL, "moonlight-common-c", "[VIPLE-JNI] pthread_key_create failed");
        abort();
    }
}

// §REVIEW-1223 U1（上游 moonlight-android af56f637）：附掛不成功時回 NULL，呼叫端要先檢查。TLS 只用來在執行緒結束時解除附掛，
// 不再拿裡面的舊 JNIEnv 來用：解除附掛之後它就失效了
static JNIEnv* GetThreadEnv(void) {
    JNIEnv* env = NULL;

    // First check if this is already attached to the JVM
    jint status = (*JVM)->GetEnv(JVM, (void**)&env, JNI_VERSION_1_4);
    if (status == JNI_OK) {
        return env;
    }
    if (status != JNI_EDETACHED) {
        __android_log_print(ANDROID_LOG_FATAL, "moonlight-common-c", "[VIPLE-JNI] GetEnv failed: %d", (int)status);
        return NULL;
    }

    // Create the TLS slot now that we're safely in a pthread
    pthread_once(&JniEnvKeyInitOnce, JniEnvKeyInit);

    // This is the thread's first JNI call, so attach now
    if ((*JVM)->AttachCurrentThread(JVM, &env, NULL) != JNI_OK) {
        __android_log_print(ANDROID_LOG_FATAL, "moonlight-common-c", "[VIPLE-JNI] AttachCurrentThread failed");
        return NULL;
    }

    // Write our JNIEnv to TLS, so we detach before dying
    pthread_setspecific(JniEnvKey, env);

    return env;
}

// 原生執行緒上的 Java 例外：解除附掛讓 ART 把它交給預設處理（通常帶著 Java 堆疊結束程式）。只解除 GetThreadEnv() 附掛的執行緒，
// 而且先清 TLS，執行緒結束時才不會再解除一次
static bool HandleNativeThreadException(JNIEnv* env) {
    if (!(*env)->ExceptionCheck(env)) {
        return false;
    }

    pthread_once(&JniEnvKeyInitOnce, JniEnvKeyInit);
    if (pthread_getspecific(JniEnvKey) != NULL) {
        pthread_setspecific(JniEnvKey, NULL);
        (*JVM)->DetachCurrentThread(JVM);
    }
    return true;
}

// §REVIEW-1223 U1（上游 850b46c7）：Java 執行緒上的收尾回呼。前面的回呼可能留著例外，帶著例外呼叫 Java 是不允許的；
// 先收起來、收尾做完再放回去，讓它回到 Java 之後才丟出
static void CallStaticVoidPreservingException(JNIEnv* env, jmethodID method) {
    jthrowable pending = (*env)->ExceptionOccurred(env);
    if (pending != NULL) {
        (*env)->ExceptionClear(env);
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, method);

    if (pending != NULL) {
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionDescribe(env);
            (*env)->ExceptionClear(env);
        }
        (*env)->Throw(env, pending);
        (*env)->DeleteLocalRef(env, pending);
    }
}

JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_init(JNIEnv *env, jclass clazz) {
    (*env)->GetJavaVM(env, &JVM);
    GlobalBridgeClass = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "com/limelight/nvstream/jni/MoonBridge"));
    BridgeDrSetupMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeDrSetup", "(IIII)I");
    BridgeDrStartMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeDrStart", "()V");
    BridgeDrStopMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeDrStop", "()V");
    BridgeDrCleanupMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeDrCleanup", "()V");
    BridgeDrSubmitDecodeUnitMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeDrSubmitDecodeUnit", "([BIIIICJJ)I");
    BridgeArInitMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeArInit", "(III)I");
    BridgeArStartMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeArStart", "()V");
    BridgeArStopMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeArStop", "()V");
    BridgeArCleanupMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeArCleanup", "()V");
    BridgeArPlaySampleMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeArPlaySample", "([S)V");
    BridgeClStageStartingMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClStageStarting", "(I)V");
    BridgeClStageCompleteMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClStageComplete", "(I)V");
    BridgeClStageFailedMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClStageFailed", "(II)V");
    BridgeClConnectionStartedMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClConnectionStarted", "()V");
    BridgeClConnectionTerminatedMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClConnectionTerminated", "(I)V");
    BridgeClRumbleMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClRumble", "(SSS)V");
    BridgeClConnectionStatusUpdateMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClConnectionStatusUpdate", "(I)V");
    BridgeClSetHdrModeMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClSetHdrMode", "(Z[B)V");
    BridgeClRumbleTriggersMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClRumbleTriggers", "(SSS)V");
    BridgeClSetMotionEventStateMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClSetMotionEventState", "(SBS)V");
    BridgeClSetControllerLEDMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClSetControllerLED", "(SBBB)V");
    BridgeClScHidFeatureRequestMethod = (*env)->GetStaticMethodID(env, clazz, "scHidFeatureRequest", "(BBB[BB)V");
    BridgeClDisplayTransientMessageMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClDisplayTransientMessage", "(Ljava/lang/String;)V");  // §CELL-CAP
    BridgeClClientCursorStateMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClClientCursorState", "(IIIIII)V");  // §CLIENT-CURSOR
    BridgeClClientCursorChunkMethod = (*env)->GetStaticMethodID(env, clazz, "bridgeClClientCursorChunk", "(IIIIII[B)V");  // §CLIENT-CURSOR
}

int BridgeDrSetup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
    JNIEnv* env = GetThreadEnv();
    int err;

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return -1;
    }

    err = (*env)->CallStaticIntMethod(env, GlobalBridgeClass, BridgeDrSetupMethod, videoFormat, width, height, redrawRate);
    if ((*env)->ExceptionCheck(env)) {
        // This is called on a Java thread, so it's safe to return
        return -1;
    }
    else if (err != 0) {
        return err;
    }

    DecoderIsPyroWave = (videoFormat & VIDEO_FORMAT_MASK_PYROWAVE) != 0;

    // Use a 32K frame buffer that will increase if needed
    // §REVIEW-1215 R043：NewByteArray／NewGlobalRef 失敗（OOM）會回 NULL 並留下未清例外；
    // 原本直接回 0，之後 EnsureDecodedFrameBufferCapacity 對 NULL 呼叫 GetArrayLength 會崩潰。
    {
        jbyteArray frameBuf = (*env)->NewByteArray(env, 32768);
        if (frameBuf == NULL) {
            (*env)->ExceptionClear(env);
            CallStaticVoidPreservingException(env, BridgeDrCleanupMethod);  // §REVIEW-1223 U1（上游 0d255a94）
            return -1;
        }
        DecodedFrameBuffer = (*env)->NewGlobalRef(env, frameBuf);
        (*env)->DeleteLocalRef(env, frameBuf);
        if (DecodedFrameBuffer == NULL) {
            (*env)->ExceptionClear(env);
            CallStaticVoidPreservingException(env, BridgeDrCleanupMethod);
            return -1;
        }
    }

    return 0;
}

void BridgeDrStart(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeDrStartMethod);
}

void BridgeDrStop(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    CallStaticVoidPreservingException(env, BridgeDrStopMethod);
}

void BridgeDrCleanup(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    (*env)->DeleteGlobalRef(env, DecodedFrameBuffer);
    DecodedFrameBuffer = NULL;

    CallStaticVoidPreservingException(env, BridgeDrCleanupMethod);
}

// §PERF-1113：DecodedFrameBuffer 不夠大時一次至少長 1.5 倍。原本只長到「剛好這一幀」，碼率往上爬
// （ABR 升碼率、畫面變複雜）的過程會一再配新的大陣列、丟舊的。順便釋放 local ref：這條是 native
// 附掛的執行緒，local ref 要到 detach 才會回收。
// §REVIEW-1127 android #8：改回傳 bool。配不到時原本會帶著未清的 OutOfMemoryError 呼叫
// DeleteGlobalRef／NewGlobalRef(NULL)，把 DecodedFrameBuffer 設成 NULL，之後每幀都崩潰；
// 現在清掉例外、保留舊 buffer、回傳 false，由呼叫端丟掉這一幀。
static bool EnsureDecodedFrameBufferCapacity(JNIEnv* env, int needed) {
    jsize curLen = (*env)->GetArrayLength(env, DecodedFrameBuffer);
    jsize newLen;
    jbyteArray newArray;
    jobject newGlobal;

    if (curLen >= needed) {
        return true;
    }

    newLen = curLen + curLen / 2;
    if (newLen < needed) {
        newLen = needed;
    }

    newArray = (*env)->NewByteArray(env, newLen);
    if (newArray == NULL && newLen != needed) {
        // 1.5 倍配不到就退回原本「剛好這一幀」的大小
        (*env)->ExceptionClear(env);
        newArray = (*env)->NewByteArray(env, needed);
    }
    if (newArray == NULL) {
        (*env)->ExceptionClear(env);
        __android_log_print(ANDROID_LOG_WARN, "moonlight-common-c",
                            "[VIPLE-JNI] DecodedFrameBuffer grow to %d failed; dropping frame", needed);
        return false;
    }

    newGlobal = (*env)->NewGlobalRef(env, newArray);
    (*env)->DeleteLocalRef(env, newArray);
    if (newGlobal == NULL) {
        (*env)->ExceptionClear(env);
        return false;
    }

    (*env)->DeleteGlobalRef(env, DecodedFrameBuffer);
    DecodedFrameBuffer = newGlobal;
    return true;
}

int BridgeDrSubmitDecodeUnit(PDECODE_UNIT decodeUnit) {
    // §QUEST-VR：進 Java 之前先交 vrMeta。指標只在這次回呼期間有效，所以不能排到後面。
    // 一般場次只讀一次旗標，不拿鎖、不呼叫 sink。
    if (decodeUnit != NULL && (LiGetVrFlags() & VIPLE_VR_SF_ENABLED) != 0) {
        VipleVrBridgeOnFrame(decodeUnit);
    }

    JNIEnv* env = GetThreadEnv();
    int ret;

    if (env == NULL) {
        return DR_OK;
    }

    // Increase the size of our frame data buffer if our frame won't fit
    // §PERF-1113：PyroWave 不用這份陣列裝影像資料（見下面 PICDATA 分支），不必跟著幀大小長大；
    // 它若有非 PICDATA 的區段，在該分支依區段長度另外確保容量。
    if (!DecoderIsPyroWave) {
        // §REVIEW-1127 android #8：配不到就丟這一幀並要 IDR
        if (!EnsureDecodedFrameBufferCapacity(env, decodeUnit->fullLength)) {
            return DR_NEED_IDR;
        }
    }

    PLENTRY currentEntry;
    int offset;

    currentEntry = decodeUnit->bufferList;
    offset = 0;
    while (currentEntry != NULL) {
        // Submit parameter set NALUs separately from picture data
        if (currentEntry->bufferType != BUFFER_TYPE_PICDATA) {
            // Use the beginning of the buffer each time since this is a separate
            // invocation of the decoder each time.
            if (DecoderIsPyroWave &&
                    !EnsureDecodedFrameBufferCapacity(env, currentEntry->length)) {
                // §REVIEW-1127 android #8：配不到就丟這一幀並要 IDR
                return DR_NEED_IDR;
            }
            (*env)->SetByteArrayRegion(env, DecodedFrameBuffer, 0, currentEntry->length, (jbyte*)currentEntry->data);

            PyroWaveAndroid_SetCurrentDecodeUnit(decodeUnit);
    ret = (*env)->CallStaticIntMethod(env, GlobalBridgeClass, BridgeDrSubmitDecodeUnitMethod,
                                              DecodedFrameBuffer, currentEntry->length, currentEntry->bufferType,
                                              decodeUnit->frameNumber, decodeUnit->frameType, (jchar)decodeUnit->frameHostProcessingLatency,
                                              (jlong)(decodeUnit->receiveTimeUs / 1000), (jlong)(decodeUnit->enqueueTimeUs / 1000));
    PyroWaveAndroid_SetCurrentDecodeUnit(NULL);
            if (HandleNativeThreadException(env)) {
                return DR_OK;
            }
            else if (ret != DR_OK) {
                return ret;
            }
        }
        else {
            // §PERF-1113：PyroWave 的 pyroWaveDecodeAndRender 走 PyroWaveAndroid_SetCurrentDecodeUnit 設好的
            // decode unit，不讀 Java 陣列；跳過這次複製（每幀數百 KB），只累計長度給 Java 端。
            if (!DecoderIsPyroWave) {
                (*env)->SetByteArrayRegion(env, DecodedFrameBuffer, offset, currentEntry->length, (jbyte*)currentEntry->data);
            }
            offset += currentEntry->length;
        }

        currentEntry = currentEntry->next;
    }

    PyroWaveAndroid_SetCurrentDecodeUnit(decodeUnit);
    ret = (*env)->CallStaticIntMethod(env, GlobalBridgeClass, BridgeDrSubmitDecodeUnitMethod,
                                       DecodedFrameBuffer, offset, BUFFER_TYPE_PICDATA,
                                       decodeUnit->frameNumber, decodeUnit->frameType, (jchar)decodeUnit->frameHostProcessingLatency,
                                       (jlong)(decodeUnit->receiveTimeUs / 1000), (jlong)(decodeUnit->enqueueTimeUs / 1000));
    PyroWaveAndroid_SetCurrentDecodeUnit(NULL);
    if (HandleNativeThreadException(env)) {
        return DR_OK;
    }
    else {
        return ret;
    }
}

int BridgeArInit(int audioConfiguration, POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int flags) {
    JNIEnv* env = GetThreadEnv();
    int err;

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return -1;
    }

    err = (*env)->CallStaticIntMethod(env, GlobalBridgeClass, BridgeArInitMethod, audioConfiguration, opusConfig->sampleRate, opusConfig->samplesPerFrame);
    if ((*env)->ExceptionCheck(env)) {
        // This is called on a Java thread, so it's safe to return
        err = -1;
    }
    if (err == 0) {
        memcpy(&OpusConfig, opusConfig, sizeof(*opusConfig));
        Decoder = opus_multistream_decoder_create(opusConfig->sampleRate,
                                                  opusConfig->channelCount,
                                                  opusConfig->streams,
                                                  opusConfig->coupledStreams,
                                                  opusConfig->mapping,
                                                  &err);
        if (Decoder == NULL) {
            CallStaticVoidPreservingException(env, BridgeArCleanupMethod);
            return -1;
        }

        // We know ahead of time what the buffer size will be for decoded audio, so pre-allocate it
        // §REVIEW-1215 R043：NewShortArray／NewGlobalRef 失敗（OOM）要清例外並收掉剛建立的 Decoder，
        // 不能把 NULL 留在 DecodedAudioBuffer（之後 GetPrimitiveArrayCritical(NULL) 會崩潰）。
        {
            jshortArray audioBuf = (*env)->NewShortArray(env, opusConfig->channelCount * opusConfig->samplesPerFrame);
            if (audioBuf != NULL) {
                DecodedAudioBuffer = (*env)->NewGlobalRef(env, audioBuf);
                (*env)->DeleteLocalRef(env, audioBuf);
            }
            if (audioBuf == NULL || DecodedAudioBuffer == NULL) {
                if ((*env)->ExceptionCheck(env)) {
                    (*env)->ExceptionClear(env);
                }
                opus_multistream_decoder_destroy(Decoder);
                Decoder = NULL;
                CallStaticVoidPreservingException(env, BridgeArCleanupMethod);
                return -1;
            }
        }
    }

    return err;
}

void BridgeArStart(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeArStartMethod);
}

void BridgeArStop(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    CallStaticVoidPreservingException(env, BridgeArStopMethod);
}

void BridgeArCleanup() {
    JNIEnv* env = GetThreadEnv();

    opus_multistream_decoder_destroy(Decoder);
    Decoder = NULL;

    if (env == NULL) {
        return;
    }

    (*env)->DeleteGlobalRef(env, DecodedAudioBuffer);
    DecodedAudioBuffer = NULL;

    CallStaticVoidPreservingException(env, BridgeArCleanupMethod);
}

void BridgeArDecodeAndPlaySample(char* sampleData, int sampleLength) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    jshort* decodedData = (*env)->GetPrimitiveArrayCritical(env, DecodedAudioBuffer, NULL);
    // §REVIEW-1215 R043：GetPrimitiveArrayCritical 失敗（OOM）會回 NULL 並留下例外，原本直接交給
    // opus_multistream_decode 寫入 NULL。清例外後丟掉這次樣本。
    if (decodedData == NULL) {
        (*env)->ExceptionClear(env);
        return;
    }

    int decodeLen = opus_multistream_decode(Decoder,
                                            (const unsigned char*)sampleData,
                                            sampleLength,
                                            decodedData,
                                            OpusConfig.samplesPerFrame,
                                            0);
    if (decodeLen > 0) {
        // We must release the array elements before making further JNI calls
        (*env)->ReleasePrimitiveArrayCritical(env, DecodedAudioBuffer, decodedData, 0);

        (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeArPlaySampleMethod, DecodedAudioBuffer);
        HandleNativeThreadException(env);
    }
    else {
        // We can abort here to avoid the copy back since no data was modified
        (*env)->ReleasePrimitiveArrayCritical(env, DecodedAudioBuffer, decodedData, JNI_ABORT);
    }
}

void BridgeClStageStarting(int stage) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClStageStartingMethod, stage);
}

void BridgeClStageComplete(int stage) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClStageCompleteMethod, stage);
}

void BridgeClStageFailed(int stage, int errorCode) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClStageFailedMethod, stage, errorCode);
}

void BridgeClConnectionStarted(void) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClConnectionStartedMethod);
}

void BridgeClConnectionTerminated(int errorCode) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClConnectionTerminatedMethod, errorCode);
    HandleNativeThreadException(env);
}

void BridgeClRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    // The seemingly redundant short casts are required in order to convert the unsigned short to a signed short.
    // If we leave it as an unsigned short, CheckJNI will fail when the value exceeds 32767. The cast itself is
    // fine because the Java code treats the value as unsigned even though it's stored in a signed type.
    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClRumbleMethod, (jshort)controllerNumber, (short)lowFreqMotor, (short)highFreqMotor);
    HandleNativeThreadException(env);
}

void BridgeClConnectionStatusUpdate(int connectionStatus) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClConnectionStatusUpdateMethod, connectionStatus);
    if (HandleNativeThreadException(env)) {
        return;
    }
}

void BridgeClSetHdrMode(bool enabled) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    jbyteArray hdrMetadataByteArray = NULL;
    SS_HDR_METADATA hdrMetadata;

    // Check if HDR metadata was provided
    if (enabled && LiGetHdrMetadata(&hdrMetadata)) {
        // §REVIEW-1215 R043：NewByteArray 失敗（OOM）會回 NULL 並留下例外；清例外並把 metadata
        // 當成沒有，不能對 NULL 呼叫 SetByteArrayRegion。
        hdrMetadataByteArray = (*env)->NewByteArray(env, sizeof(SS_HDR_METADATA));
        if (hdrMetadataByteArray != NULL) {
            (*env)->SetByteArrayRegion(env, hdrMetadataByteArray, 0, sizeof(SS_HDR_METADATA), (jbyte*)&hdrMetadata);
        } else {
            (*env)->ExceptionClear(env);
        }
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClSetHdrModeMethod, (jboolean)(enabled ? JNI_TRUE : JNI_FALSE), hdrMetadataByteArray);
    if (hdrMetadataByteArray != NULL) {
        (*env)->DeleteLocalRef(env, hdrMetadataByteArray);
    }
    HandleNativeThreadException(env);
}

void BridgeClRumbleTriggers(unsigned short controllerNumber, unsigned short leftTrigger, unsigned short rightTrigger) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    // The seemingly redundant short casts are required in order to convert the unsigned short to a signed short.
    // If we leave it as an unsigned short, CheckJNI will fail when the value exceeds 32767. The cast itself is
    // fine because the Java code treats the value as unsigned even though it's stored in a signed type.
    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClRumbleTriggersMethod, (jshort)controllerNumber, (short)leftTrigger, (short)rightTrigger);
    HandleNativeThreadException(env);
}

void BridgeClSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClSetMotionEventStateMethod, (jshort)controllerNumber, (jbyte)motionType, (jshort)reportRateHz);
    HandleNativeThreadException(env);
}

void BridgeClSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    // These jbyte casts are necessary to satisfy CheckJNI
    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClSetControllerLEDMethod, (jshort)controllerNumber, (jbyte)r, (jbyte)g, (jbyte)b);
    HandleNativeThreadException(env);
}

// §SC-HID Phase 2C: the host relays a Steam feature op (GET/SET) that must be
// replayed against the real Steam Controller. Route it to the Java side, which
// performs the HID control transfers and answers via sendScHidFeatureReport().
void BridgeClScHidFeatureRequest(uint8_t reportId, uint8_t op, uint8_t seq,
                                 const uint8_t* query, uint8_t queryLen) {
    JNIEnv* env = GetThreadEnv();

    if (env == NULL) {
        return;
    }

    jbyteArray queryArray = NULL;
    if (query != NULL && queryLen > 0) {
        // §REVIEW-1215 R043：NewByteArray 失敗（OOM）要清例外並丟掉這次 request；原本會對 NULL
        // 呼叫 SetByteArrayRegion，或把 NULL 配 queryLen>0 傳給 Java。
        queryArray = (*env)->NewByteArray(env, queryLen);
        if (queryArray == NULL) {
            (*env)->ExceptionClear(env);
            return;
        }
        (*env)->SetByteArrayRegion(env, queryArray, 0, queryLen, (const jbyte*)query);
    }

    // The jbyte casts are necessary to satisfy CheckJNI
    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClScHidFeatureRequestMethod,
                                 (jbyte)reportId, (jbyte)op, (jbyte)seq, queryArray, (jbyte)queryLen);
    if (HandleNativeThreadException(env)) {
        return;
    }

    if (queryArray != NULL) {
        // Feature ops recur throughout the session on a long-lived callback
        // thread, so drop the local ref instead of letting them accumulate.
        (*env)->DeleteLocalRef(env, queryArray);
    }
}

// §CELL-CAP：common-c 的短暫提示 → Java listener（Game 端是 Toast）。呼叫緒可能是 IO 執行緒，
// GetThreadEnv 會附掛；例外清掉就好（Modal 的提示不會讓流程掛）。
static void BridgeClDisplayTransientMessage(const char* message) {
    JNIEnv* env;
    jstring js;
    if (message == NULL) {
        return;
    }
    env = GetThreadEnv();
    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }
    js = (*env)->NewStringUTF(env, message);
    if (js == NULL) {
        (*env)->ExceptionClear(env);
        return;
    }
    (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClDisplayTransientMessageMethod, js);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    (*env)->DeleteLocalRef(env, js);
}

void BridgeClLogMessage(const char* format, ...) {
    va_list va;
    va_start(va, format);
    __android_log_vprint(ANDROID_LOG_INFO, "moonlight-common-c", format, va);
    va_end(va);
}

// §QUEST-VR：0x5508 不進 Java。沒有登記 sink 時 bridge 直接丟掉。
// FakeCallbacks 看到 NULL 會換成空函式，所以這裡必須掛上，訊息才出得去。
static void BridgeClVrMessage(const uint8_t* tlv, int length) {
    VipleVrBridgeOnMessage(tlv, length);
}

// §CLIENT-CURSOR：在 common-c 控制接收執行緒上呼叫。只把狀態欄位或形狀那一段的資料複製一份
// 交給 Java（chunk->data 只在這次回呼期間有效），絕對不在這裡碰 UI；Java 端自己排到主執行緒。
static void BridgeClClientCursor(const VipleCcState* state, const VipleCcShapeChunk* chunk) {
    JNIEnv* env;
    if ((state == NULL) == (chunk == NULL)) {
        return;
    }
    env = GetThreadEnv();
    if (env == NULL || (*env)->ExceptionCheck(env)) {
        return;
    }
    if (state != NULL) {
        (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClClientCursorStateMethod,
                                     (jint)state->state, (jint)state->shapeId, (jint)state->x, (jint)state->y,
                                     (jint)state->displayWidth, (jint)state->displayHeight);
        HandleNativeThreadException(env);
        return;
    }
    if (chunk->data == NULL || chunk->length == 0) {
        return;
    }
    {
        jbyteArray chunkData = (*env)->NewByteArray(env, chunk->length);
        if (chunkData == NULL) {
            // §REVIEW-1215 R043：配不到就清例外丟這一段；形狀湊不齊時主機會重送。
            (*env)->ExceptionClear(env);
            return;
        }
        (*env)->SetByteArrayRegion(env, chunkData, 0, chunk->length, (const jbyte*)chunk->data);
        (*env)->CallStaticVoidMethod(env, GlobalBridgeClass, BridgeClClientCursorChunkMethod,
                                     (jint)chunk->shapeId, (jint)chunk->width, (jint)chunk->height,
                                     (jint)chunk->hotX, (jint)chunk->hotY, (jint)chunk->offset, chunkData);
        (*env)->DeleteLocalRef(env, chunkData);
        HandleNativeThreadException(env);
    }
}

static DECODER_RENDERER_CALLBACKS BridgeVideoRendererCallbacks = {
        .setup = BridgeDrSetup,
        .start = BridgeDrStart,
        .stop = BridgeDrStop,
        .cleanup = BridgeDrCleanup,
        .submitDecodeUnit = BridgeDrSubmitDecodeUnit,
};

static AUDIO_RENDERER_CALLBACKS BridgeAudioRendererCallbacks = {
        .init = BridgeArInit,
        .start = BridgeArStart,
        .stop = BridgeArStop,
        .cleanup = BridgeArCleanup,
        .decodeAndPlaySample = BridgeArDecodeAndPlaySample,
        .capabilities = CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION
};

static CONNECTION_LISTENER_CALLBACKS BridgeConnListenerCallbacks = {
        .stageStarting = BridgeClStageStarting,
        .stageComplete = BridgeClStageComplete,
        .stageFailed = BridgeClStageFailed,
        .connectionStarted = BridgeClConnectionStarted,
        .connectionTerminated = BridgeClConnectionTerminated,
        .logMessage = BridgeClLogMessage,
        .rumble = BridgeClRumble,
        .connectionStatusUpdate = BridgeClConnectionStatusUpdate,
        .setHdrMode = BridgeClSetHdrMode,
        .rumbleTriggers = BridgeClRumbleTriggers,
        .setMotionEventState = BridgeClSetMotionEventState,
        .setControllerLED = BridgeClSetControllerLED,
        .scHidFeatureRequest = BridgeClScHidFeatureRequest,  // §SC-HID feature tunnel
        .vrMessage = BridgeClVrMessage,  // §QUEST-VR
        .displayTransientMessage = BridgeClDisplayTransientMessage,  // §CELL-CAP
        .clientCursor = BridgeClClientCursor,  // §CLIENT-CURSOR
};

static bool
hasFastAes() {
    if (android_getCpuCount() <= 2) {
        return false;
    }

    switch (android_getCpuFamily()) {
        case ANDROID_CPU_FAMILY_ARM:
            return !!(android_getCpuFeatures() & ANDROID_CPU_ARM_FEATURE_AES);
        case ANDROID_CPU_FAMILY_ARM64:
            return !!(android_getCpuFeatures() & ANDROID_CPU_ARM64_FEATURE_AES);
        case ANDROID_CPU_FAMILY_X86:
        case ANDROID_CPU_FAMILY_X86_64:
            return !!(android_getCpuFeatures() & ANDROID_CPU_X86_FEATURE_AES_NI);
        case ANDROID_CPU_FAMILY_MIPS:
        case ANDROID_CPU_FAMILY_MIPS64:
            return false;
        default:
            // Assume new architectures will all have crypto acceleration (RISC-V will)
            return true;
    }
}

JNIEXPORT jint JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_startConnection(JNIEnv *env, jclass clazz,
                                                           jstring address, jstring appVersion, jstring gfeVersion,
                                                           jstring rtspSessionUrl, jint serverCodecModeSupport,
                                                           jint width, jint height, jint fps,
                                                           jint bitrate, jint packetSize, jint streamingRemotely,
                                                           jint audioConfiguration, jint supportedVideoFormats,
                                                           jint clientRefreshRateX100,
                                                           jbyteArray riAesKey, jbyteArray riAesIv,
                                                           jint videoCapabilities,
                                                           jint colorSpace, jint colorRange,
                                                           jboolean enableMpQuic, jint mpQuicScheduler,
                                                           jint mpQuicPort,
                                                           jboolean autoAdjustBitrate,
                                                           jint vrFlags) {
    // §REVIEW-1215 R043：GetStringUTFChars 失敗（OOM）會回 NULL 並留下例外，原本直接塞進
    // serverInfo 傳給 LiStartConnection，收尾又 ReleaseStringUTFChars(..., NULL)。逐個檢查，
    // 失敗時清例外、釋放已取得的部分並回 -1。
    SERVER_INFORMATION serverInfo = {0};
    serverInfo.serverCodecModeSupport = serverCodecModeSupport;
    if (address == NULL || appVersion == NULL) {
        return -1;
    }
    serverInfo.address = (*env)->GetStringUTFChars(env, address, 0);
    if (serverInfo.address == NULL) {
        (*env)->ExceptionClear(env);
        return -1;
    }
    serverInfo.serverInfoAppVersion = (*env)->GetStringUTFChars(env, appVersion, 0);
    if (serverInfo.serverInfoAppVersion == NULL) {
        (*env)->ExceptionClear(env);
        (*env)->ReleaseStringUTFChars(env, address, serverInfo.address);
        return -1;
    }
    if (gfeVersion != NULL) {
        serverInfo.serverInfoGfeVersion = (*env)->GetStringUTFChars(env, gfeVersion, 0);
        if (serverInfo.serverInfoGfeVersion == NULL) {
            (*env)->ExceptionClear(env);
            (*env)->ReleaseStringUTFChars(env, appVersion, serverInfo.serverInfoAppVersion);
            (*env)->ReleaseStringUTFChars(env, address, serverInfo.address);
            return -1;
        }
    }
    if (rtspSessionUrl != NULL) {
        serverInfo.rtspSessionUrl = (*env)->GetStringUTFChars(env, rtspSessionUrl, 0);
        if (serverInfo.rtspSessionUrl == NULL) {
            (*env)->ExceptionClear(env);
            if (serverInfo.serverInfoGfeVersion != NULL) {
                (*env)->ReleaseStringUTFChars(env, gfeVersion, serverInfo.serverInfoGfeVersion);
            }
            (*env)->ReleaseStringUTFChars(env, appVersion, serverInfo.serverInfoAppVersion);
            (*env)->ReleaseStringUTFChars(env, address, serverInfo.address);
            return -1;
        }
    }
    STREAM_CONFIGURATION streamConfig = {
            .width = width,
            .height = height,
            .fps = fps,
            .bitrate = bitrate,
            .packetSize = packetSize,
            .streamingRemotely = streamingRemotely,
            .audioConfiguration = audioConfiguration,
            .supportedVideoFormats = supportedVideoFormats,
            .clientRefreshRateX100 = clientRefreshRateX100,
            .encryptionFlags = ENCFLG_AUDIO,
            .colorSpace = colorSpace,
            .colorRange = colorRange,
            .autoAdjustBitrate = autoAdjustBitrate ? 1 : 0,
            .clientCursor = s_clientCursor ? 1 : 0, // §CLIENT-CURSOR：setClientCursor 設的協商結果，預設 0
#ifdef VIPLE_MPQUIC
            .useQuicTransport = enableMpQuic ? 1 : 0,
            .quicPort = mpQuicPort,
            .quicScheduler = mpQuicScheduler,
            .quicDup = s_quicDup ? 1 : 0, // §Q-DUP：setQuicDup 設的協商結果，預設 0
            .quicDupInput = s_quicDupInput ? 1 : 0, // §Q-DUP-INPUT：setQuicDupInput 設的協商結果
            .quicPunch = s_quicPunch ? 1 : 0, // §Q-PUNCH：setQuicPunch 設的協商結果
            .quicMeteredCapBytes = s_quicMeteredCapBytes, // §CELL-CAP：setQuicMeteredCapBytes 設的上限，預設 0
            .quicCongestion = 1, // BBR default, optimal for streaming
#endif
    };
#ifdef VIPLE_MPQUIC
    // §REVIEW-1213 H4：setQuicPeerCertSha256 設的指紋（空字串＝host 沒給）；用完清掉
    memcpy(streamConfig.quicPeerCertSha256, s_quicPeerCertSha256, sizeof(streamConfig.quicPeerCertSha256));
    streamConfig.quicPeerCertSha256[sizeof(streamConfig.quicPeerCertSha256) - 1] = '\0';
    memset(s_quicPeerCertSha256, 0, sizeof(s_quicPeerCertSha256));
    s_quicDup = 0; // §Q-DUP：用完清掉，下一場沒設就回到 0
    s_quicDupInput = 0;  // §Q-DUP-INPUT：同上
    s_quicPunch = 0;  // §Q-PUNCH：同上
    s_quicMeteredCapBytes = 0;  // §CELL-CAP：同上
#endif

    s_clientCursor = 0;  // §CLIENT-CURSOR：用完清掉，下一場沒設就回到 0

    // §QUEST-VR：一般場次傳 0，與指定初始化器清掉的值相同，線上封包不變。
    streamConfig.vrFlags = vrFlags;
    if ((vrFlags & VIPLE_VR_SF_ENABLED) != 0) {
        // 為什麼寫死 0：Qt 這四個來自偏好設定，預設就是 0
        // （streamingpreferences.h：vrRepairHoldMs、cliRepairAbSec、cliRepairIdle、cliRepairNoAhead）。
        // Android 沒有那些設定，先用同一組預設。一般場次不進這段。
        streamConfig.vrRepairHoldMs = 0;
        streamConfig.vrRepairAbSec = 0;
        streamConfig.vrRepairIdle = 0;
        streamConfig.vrRepairNoAhead = 0;
        // 為什麼再寫一次：Qt 的 VR 場次把 flatMultilink 留 0（session.cpp）。指定初始化器已經是 0。
        streamConfig.flatMultilink = 0;
        streamConfig.clientCursor = 0;  // §CLIENT-CURSOR：VR 場次一律不提、不收
#ifdef VIPLE_MPQUIC
        // 為什麼關掉：Qt 開 QUIC 視訊的條件排除了 VR（session.cpp）。Java 也已把 enableMpQuic 傳成 false。
        streamConfig.useQuicTransport = 0;
        // §Q-DUP：VR 場次不協商 dup（Java 端 vrLaunch 非 null 時根本不會提）。
        streamConfig.quicDup = 0;
        streamConfig.quicDupInput = 0;  // §Q-DUP-INPUT：同上
        streamConfig.quicPunch = 0;  // §Q-PUNCH：同上
        streamConfig.quicMeteredCapBytes = 0;  // §CELL-CAP：同上
#endif
        __android_log_print(ANDROID_LOG_INFO, "moonlight-common-c",
                            "[VIPLE-VR-SESSION] vrFlags=0x%x repair hold=0 ab=0 idle=0 ahead=on quicVideo=0 flatMultilink=0 quicDup=0 clientCursor=0",
                            vrFlags);
    }

    // §REVIEW-1127 android #16：金鑰／IV 至少要有 remoteInputAesKey／Iv 的長度（16 bytes），
    // 否則 memcpy 會讀出陣列範圍。正常呼叫端（NvConnection 的 AES KeyGenerator）一定是 16 bytes。
    if (riAesKey == NULL || riAesIv == NULL ||
            (*env)->GetArrayLength(env, riAesKey) < (jsize)sizeof(streamConfig.remoteInputAesKey) ||
            (*env)->GetArrayLength(env, riAesIv) < (jsize)sizeof(streamConfig.remoteInputAesIv)) {
        __android_log_print(ANDROID_LOG_ERROR, "moonlight-common-c",
                            "[VIPLE-JNI] startConnection: invalid riAesKey/riAesIv");
        (*env)->ReleaseStringUTFChars(env, address, serverInfo.address);
        (*env)->ReleaseStringUTFChars(env, appVersion, serverInfo.serverInfoAppVersion);
        if (gfeVersion != NULL) {
            (*env)->ReleaseStringUTFChars(env, gfeVersion, serverInfo.serverInfoGfeVersion);
        }
        if (rtspSessionUrl != NULL) {
            (*env)->ReleaseStringUTFChars(env, rtspSessionUrl, serverInfo.rtspSessionUrl);
        }
        return -1;
    }

    // 長度已在上面確認，直接複製前 16 bytes（GetByteArrayRegion 不會回 NULL 指標）
    (*env)->GetByteArrayRegion(env, riAesKey, 0, (jsize)sizeof(streamConfig.remoteInputAesKey),
                               (jbyte*)streamConfig.remoteInputAesKey);
    (*env)->GetByteArrayRegion(env, riAesIv, 0, (jsize)sizeof(streamConfig.remoteInputAesIv),
                               (jbyte*)streamConfig.remoteInputAesIv);

    BridgeVideoRendererCallbacks.capabilities = videoCapabilities;

#ifndef VIPLE_MPQUIC
    // Suppress unused parameter warnings when MP-QUIC is not compiled in
    (void)enableMpQuic;
    (void)mpQuicScheduler;
    (void)mpQuicPort;
#endif

    // Enable all encryption features if the platform has fast AES support
    if (hasFastAes()) {
        streamConfig.encryptionFlags = ENCFLG_ALL;
    }

    int ret = LiStartConnection(&serverInfo,
                                &streamConfig,
                                &BridgeConnListenerCallbacks,
                                &BridgeVideoRendererCallbacks,
                                &BridgeAudioRendererCallbacks,
                                NULL, 0,
                                NULL, 0);

    (*env)->ReleaseStringUTFChars(env, address, serverInfo.address);
    (*env)->ReleaseStringUTFChars(env, appVersion, serverInfo.serverInfoAppVersion);
    if (gfeVersion != NULL) {
        (*env)->ReleaseStringUTFChars(env, gfeVersion, serverInfo.serverInfoGfeVersion);
    }
    if (rtspSessionUrl != NULL) {
        (*env)->ReleaseStringUTFChars(env, rtspSessionUrl, serverInfo.rtspSessionUrl);
    }

    return ret;
}

// §QUEST-VR：這一場 common-c 實際用的 VIPLE_VR_SF_*。一般 session 為 0。
JNIEXPORT jint JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_getVrFlags(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jint)LiGetVrFlags();
}

// §EXT-DISPLAY：解碼器換了輸出 Surface 之後，畫面要等下一張 IDR 才乾淨。
// host 平常不會主動送，所以由 client 要一張。沒有連線時 common-c 自己會忽略。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_requestIdrFrame(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    LiRequestIdrFrame();
}

// §FRUC-FULLFPS-ANDROID：補幀起不來時改請 host 送全幀。common-c 在控制連線還沒起來或 host 不支援時會自己略過。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_requestFpsChange(JNIEnv *env, jclass clazz, jint fps) {
    (void)env;
    (void)clazz;
    LiRequestFpsChange((int)fps);
}

// VipleStream: JNI bridge to LiHolePunch (client-side NAT punch)
JNIEXPORT jint JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_holePunch(JNIEnv *env, jclass clazz,
                                                     jstring serverAddr, jint serverPort,
                                                     jbyteArray serverUuid, jbyteArray clientUuid,
                                                     jint timeoutMs) {
    // §REVIEW-1215 R043：GetStringUTFChars／GetByteArrayElements 失敗（OOM）會回 NULL 並留下例外；
    // 原本直接傳給 LiHolePunch 與 Release...(NULL)。逐項檢查，失敗就清例外、釋放已取得的部分並回 -1。
    if (serverAddr == NULL || serverUuid == NULL || clientUuid == NULL) {
        return -1;
    }
    const char *addrStr = (*env)->GetStringUTFChars(env, serverAddr, NULL);
    if (addrStr == NULL) {
        (*env)->ExceptionClear(env);
        return -1;
    }
    jbyte *srvUuidBuf = (*env)->GetByteArrayElements(env, serverUuid, NULL);
    if (srvUuidBuf == NULL) {
        (*env)->ExceptionClear(env);
        (*env)->ReleaseStringUTFChars(env, serverAddr, addrStr);
        return -1;
    }
    jbyte *cliUuidBuf = (*env)->GetByteArrayElements(env, clientUuid, NULL);
    if (cliUuidBuf == NULL) {
        (*env)->ExceptionClear(env);
        (*env)->ReleaseByteArrayElements(env, serverUuid, srvUuidBuf, JNI_ABORT);
        (*env)->ReleaseStringUTFChars(env, serverAddr, addrStr);
        return -1;
    }

    int ret = LiHolePunch(addrStr, (unsigned short)serverPort,
                          (const uint8_t *)srvUuidBuf, (const uint8_t *)cliUuidBuf,
                          timeoutMs);

    (*env)->ReleaseStringUTFChars(env, serverAddr, addrStr);
    (*env)->ReleaseByteArrayElements(env, serverUuid, srvUuidBuf, JNI_ABORT);
    (*env)->ReleaseByteArrayElements(env, clientUuid, cliUuidBuf, JNI_ABORT);

    __android_log_print(ANDROID_LOG_INFO, "moonlight-common-c",
                        "[VIPLE-NAT] LiHolePunch -> %d, LocalControlPort = %u",
                        ret, LocalControlPort);
    return ret;
}

// VipleStream: diagnostic getter for LocalControlPort
JNIEXPORT jint JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_getLocalControlPort(JNIEnv *env, jclass clazz) {
    return (jint)LocalControlPort;
}

// §REVIEW-1104：將殘留的 LocalControlPort 歸零，避免跳過 NAT 打洞時 ENet socket 綁死上一場連線的舊 port
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_resetLocalControlPort(JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    LocalControlPort = 0;
}

// VipleStream §Q: inject Android network interface list into native MPQUIC layer.
// Called from Java before startConnection() so that lcEnumNetInterfaces() returns
// the real WiFi / Cellular / Ethernet interfaces for QUIC subflow creation.
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setNetInterfaces(JNIEnv *env, jclass clazz,
                                                             jobjectArray names,
                                                             jintArray types,
                                                             jintArray families,
                                                             jobjectArray addrs,
                                                             jlongArray netHandles,
                                                             jbooleanArray metered) {
#ifdef VIPLE_MPQUIC
    // §REVIEW-1127 android #16：四個陣列必須都在且等長，否則 typeArr[i]／familyArr[i]／addrs[i]
    // 會越界。唯一的呼叫端（NvConnection）一定給等長陣列，這裡只是加固。
    if (names == NULL || types == NULL || families == NULL || addrs == NULL ||
            netHandles == NULL || metered == NULL) {
        __android_log_print(ANDROID_LOG_WARN, "moonlight-common-c",
                            "[VIPLE-MPQUIC] setNetInterfaces: null array, ignored");
        return;
    }
    int count = (*env)->GetArrayLength(env, names);
    if ((*env)->GetArrayLength(env, types) != count ||
            (*env)->GetArrayLength(env, families) != count ||
            (*env)->GetArrayLength(env, addrs) != count ||
            (*env)->GetArrayLength(env, netHandles) != count ||
            (*env)->GetArrayLength(env, metered) != count) {
        __android_log_print(ANDROID_LOG_WARN, "moonlight-common-c",
                            "[VIPLE-MPQUIC] setNetInterfaces: array length mismatch, ignored");
        return;
    }
    if (count > LC_NETIF_MAX_COUNT)
        count = LC_NETIF_MAX_COUNT;

    jint *typeArr = (*env)->GetIntArrayElements(env, types, NULL);
    jint *familyArr = (*env)->GetIntArrayElements(env, families, NULL);
    jlong *handleArr = (*env)->GetLongArrayElements(env, netHandles, NULL);        // §CELL-BIND
    jboolean *meteredArr = (*env)->GetBooleanArrayElements(env, metered, NULL);    // §CELL-BIND
    if (typeArr == NULL || familyArr == NULL || handleArr == NULL || meteredArr == NULL) {
        // §REVIEW-1127 android #16：取不到元素（OOM）時不能解參照
        (*env)->ExceptionClear(env);
        if (typeArr != NULL) {
            (*env)->ReleaseIntArrayElements(env, types, typeArr, JNI_ABORT);
        }
        if (familyArr != NULL) {
            (*env)->ReleaseIntArrayElements(env, families, familyArr, JNI_ABORT);
        }
        if (handleArr != NULL) {
            (*env)->ReleaseLongArrayElements(env, netHandles, handleArr, JNI_ABORT);
        }
        if (meteredArr != NULL) {
            (*env)->ReleaseBooleanArrayElements(env, metered, meteredArr, JNI_ABORT);
        }
        return;
    }

    LC_NET_INTERFACE interfaces[LC_NETIF_MAX_COUNT];
    memset(interfaces, 0, sizeof(interfaces));

    for (int i = 0; i < count; i++) {
        // Name
        jstring jname = (jstring)(*env)->GetObjectArrayElement(env, names, i);
        // §REVIEW-1127 android #16：元素是 null 時名稱留空，不呼叫 GetStringUTFChars(NULL)
        if (jname != NULL) {
            const char *nameStr = (*env)->GetStringUTFChars(env, jname, NULL);
            if (nameStr != NULL) {
                strncpy(interfaces[i].name, nameStr, LC_NETIF_MAX_NAME - 1);
                (*env)->ReleaseStringUTFChars(env, jname, nameStr);
            } else {
                // §REVIEW-1215 R043：GetStringUTFChars 失敗（OOM）要清例外，否則後續 JNI 呼叫帶著未清例外。
                (*env)->ExceptionClear(env);
            }
            (*env)->DeleteLocalRef(env, jname);
        }

        // Type (map Android NetworkCapabilities.TRANSPORT_* to LC_NETIF_TYPE_*)
        switch (typeArr[i]) {
            case 1:  interfaces[i].type = LC_NETIF_TYPE_WIFI;     break; // TRANSPORT_WIFI
            case 0:  interfaces[i].type = LC_NETIF_TYPE_CELLULAR; break; // TRANSPORT_CELLULAR
            case 3:  interfaces[i].type = LC_NETIF_TYPE_ETHERNET; break; // TRANSPORT_ETHERNET
            case 4:  interfaces[i].type = LC_NETIF_TYPE_VPN;      break; // TRANSPORT_VPN
            default: interfaces[i].type = LC_NETIF_TYPE_UNKNOWN;  break;
        }

        // Address family and sockaddr
        interfaces[i].family = familyArr[i];
        interfaces[i].up = true;
        interfaces[i].netHandle = (uint64_t) handleArr[i];       // §CELL-BIND
        interfaces[i].metered = meteredArr[i] ? true : false;    // §CELL-BIND
        // §REVIEW-1104：用系統的介面編號，不用陣列順序。網路變動時清單會重交，順序會變；
        // QUIC 的路徑復原靠編號判斷「介面集合變了沒」與「這條 subflow 綁哪張網卡」
        {
            unsigned int osIndex = if_nametoindex(interfaces[i].name);
            interfaces[i].index = osIndex != 0 ? (int)osIndex : 1000 + i;
        }

        // Raw address bytes → sockaddr_storage
        jbyteArray addrBytes = (jbyteArray)(*env)->GetObjectArrayElement(env, addrs, i);
        if (addrBytes == NULL) {
            // §REVIEW-1127 android #16：沒有位址就跟「位址長度不夠」一樣，addrLen 留 0
            continue;
        }
        jint addrLen = (*env)->GetArrayLength(env, addrBytes);
        jbyte *addrBuf = (*env)->GetByteArrayElements(env, addrBytes, NULL);
        if (addrBuf == NULL) {
            (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, addrBytes);
            continue;
        }

        if (familyArr[i] == AF_INET && addrLen >= 4) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&interfaces[i].addr;
            sin->sin_family = AF_INET;
            memcpy(&sin->sin_addr, addrBuf, 4);
            interfaces[i].addrLen = sizeof(struct sockaddr_in);
        } else if (familyArr[i] == AF_INET6 && addrLen >= 16) {
            struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&interfaces[i].addr;
            sin6->sin6_family = AF_INET6;
            memcpy(&sin6->sin6_addr, addrBuf, 16);
            interfaces[i].addrLen = sizeof(struct sockaddr_in6);
        }

        (*env)->ReleaseByteArrayElements(env, addrBytes, addrBuf, JNI_ABORT);
        (*env)->DeleteLocalRef(env, addrBytes);
    }

    (*env)->ReleaseIntArrayElements(env, types, typeArr, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, families, familyArr, JNI_ABORT);
    (*env)->ReleaseLongArrayElements(env, netHandles, handleArr, JNI_ABORT);          // §CELL-BIND
    (*env)->ReleaseBooleanArrayElements(env, metered, meteredArr, JNI_ABORT);        // §CELL-BIND

    lcSetNetInterfacesFromJni(interfaces, count);

    __android_log_print(ANDROID_LOG_INFO, "moonlight-common-c",
                        "[VIPLE-MPQUIC] setNetInterfaces: injected %d interface(s)", count);
#else
    (void)env; (void)clazz; (void)names; (void)types; (void)families; (void)addrs;
    (void)netHandles; (void)metered;  // §CELL-BIND
#endif
}

// VipleStream §Q Phase 5 (5f): set 0-RTT ticket store file path.
// Java computes Context.getFilesDir() + "/quic-tickets.bin" and calls
// this BEFORE startConnection() so picoquic can auto-load any cached
// session ticket and shave 1 RTT off the handshake.  Passing null
// disables 0-RTT (default).
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicTicketStorePath(JNIEnv *env, jclass clazz,
                                                                   jstring path) {
#ifdef VIPLE_MPQUIC
    (void)clazz;
    if (path == NULL) {
        quicSetTicketStorePath(NULL);
        return;
    }
    const char* cpath = (*env)->GetStringUTFChars(env, path, NULL);
    // §REVIEW-1215 R043：GetStringUTFChars 失敗（OOM）會回 NULL 並留下例外；清例外後直接返回，
    // 原本把 NULL 傳給 quicSetTicketStorePath 又 ReleaseStringUTFChars(..., NULL)。
    if (cpath == NULL) {
        (*env)->ExceptionClear(env);
        return;
    }
    quicSetTicketStorePath(cpath);
    (*env)->ReleaseStringUTFChars(env, path, cpath);
#else
    (void)env; (void)clazz; (void)path;
#endif
}

JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicPeerCertSha256(JNIEnv *env, jclass clazz, jstring hex) {
#ifdef VIPLE_MPQUIC
    (void)clazz;
    memset(s_quicPeerCertSha256, 0, sizeof(s_quicPeerCertSha256));
    if (hex == NULL) {
        return;
    }
    const char* chex = (*env)->GetStringUTFChars(env, hex, NULL);
    if (chex != NULL) {
        const size_t len = strlen(chex);
        if (len < sizeof(s_quicPeerCertSha256)) {
            memcpy(s_quicPeerCertSha256, chex, len);
        } else {
            // 太長不可截斷（可能剛好截成合法格式）：填不合法的值，common-c 一律當成對不上
            s_quicPeerCertSha256[0] = '!';
        }
        (*env)->ReleaseStringUTFChars(env, hex, chex);
    } else {
        // §REVIEW-1215 R043：GetStringUTFChars 失敗（OOM）要清例外。
        (*env)->ExceptionClear(env);
    }
#else
    (void)env; (void)clazz; (void)hex;
#endif
}

// §Q-DUP：Java 端依 /launch、/resume 回應的 <VipleStreamQuicDup> 決定，
// 每一場在 startConnection() 之前設一次（開或關）。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicDup(JNIEnv *env, jclass clazz,
                                                      jboolean quicDup) {
    (void)env; (void)clazz;
#ifdef VIPLE_MPQUIC
    s_quicDup = quicDup ? 1 : 0;
#endif
}

// §Q-DUP-INPUT：Java 端依 /launch、/resume 回應的 <VipleStreamQuicDupInput> 決定，
// 每一場在 startConnection() 之前設一次（開或關）。規則同 setQuicDup。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicDupInput(JNIEnv *env, jclass clazz,
                                                           jboolean quicDupInput) {
    (void)env; (void)clazz;
#ifdef VIPLE_MPQUIC
    s_quicDupInput = quicDupInput ? 1 : 0;
#endif
}

// §Q-PUNCH：Java 端依 /launch、/resume 回應的 <VipleStreamQuicPunch> 決定，
// 每一場在 startConnection() 之前設一次（開或關）。規則同 setQuicDup。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicPunch(JNIEnv *env, jclass clazz,
                                                        jboolean quicPunch) {
    (void)env; (void)clazz;
#ifdef VIPLE_MPQUIC
    s_quicPunch = quicPunch ? 1 : 0;
#endif
}

// §CELL-CAP：Java 端在 startConnection() 之前設一次（0＝不限，每一場都要設）。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setQuicMeteredCapBytes(JNIEnv *env, jclass clazz,
                                                                  jlong capBytes) {
    (void)env; (void)clazz;
#ifdef VIPLE_MPQUIC
    s_quicMeteredCapBytes = capBytes > 0 ? (uint64_t) capBytes : 0;
#endif
}

// §LAT-2D：相對滑鼠改送累計位移封包。Java 端依 host 的 <VipleStreamInput> bit 0 決定，
// 每一場在 startConnection() 之前設一次。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setRelativeMouseCumulative(JNIEnv *env, jclass clazz,
                                                                       jboolean cumulative) {
    (void)env; (void)clazz;
    LiSetRelativeMouseCumulative(cumulative ? true : false);
}

// §CLIENT-CURSOR：Java 端依 /launch、/resume 回應的 <VipleStreamClientCursor> 決定，
// 每一場在 startConnection() 之前設一次（開或關）。VR 場次 Java 端一律送 false。
JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_setClientCursor(JNIEnv *env, jclass clazz,
                                                           jboolean clientCursor) {
    (void)env; (void)clazz;
    s_clientCursor = clientCursor ? 1 : 0;
}
