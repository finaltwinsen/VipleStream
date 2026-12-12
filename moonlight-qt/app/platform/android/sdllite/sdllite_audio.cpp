#include <SDL.h>

#include <aaudio/AAudio.h>
#include <android/log.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kAudioDriverName = "AAudio";
constexpr const char* kDefaultDeviceName = "Quest AAudio Output";

aaudio_format_t sdlToAaudioFormat(SDL_AudioFormat fmt) {
    switch (fmt) {
    case AUDIO_S16LSB:
        return AAUDIO_FORMAT_PCM_I16;
    case AUDIO_F32LSB:
        return AAUDIO_FORMAT_PCM_FLOAT;
    default:
        return AAUDIO_FORMAT_INVALID;
    }
}

SDL_AudioFormat aaudioToSdlFormat(aaudio_format_t fmt) {
    switch (fmt) {
    case AAUDIO_FORMAT_PCM_I16:
        return AUDIO_S16SYS;
    case AAUDIO_FORMAT_PCM_FLOAT:
        return AUDIO_F32SYS;
    default:
        return 0;
    }
}

const char* sdlFormatName(SDL_AudioFormat fmt) {
    switch (fmt) {
    case AUDIO_S16LSB: return "S16";
    case AUDIO_F32LSB: return "F32";
    case AUDIO_U8:     return "U8";
    case AUDIO_S32LSB: return "S32";
    default:           return "UNKNOWN";
    }
}

const char* perfModeName(aaudio_performance_mode_t mode) {
    switch (mode) {
    case AAUDIO_PERFORMANCE_MODE_LOW_LATENCY:  return "LOW_LATENCY";
    case AAUDIO_PERFORMANCE_MODE_POWER_SAVING: return "POWER_SAVING";
    case AAUDIO_PERFORMANCE_MODE_NONE:         return "NONE";
    default:                                   return "UNKNOWN";
    }
}

int bytesPerSampleForSdl(SDL_AudioFormat fmt) {
    const int bits = SDL_AUDIO_BITSIZE(fmt);
    return bits > 0 ? (bits / 8) : 0;
}

uint64_t steadyMs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct AudioDevice {
    SDL_AudioDeviceID id = 0;

    // 呼叫端要求的規格與硬體實際規格
    int callerFreq = 48000;
    int callerChannels = 2;
    SDL_AudioFormat callerFormat = AUDIO_F32SYS;
    int callerFrameBytes = 8;

    int hwFreq = 48000;
    int hwChannels = 2;
    SDL_AudioFormat hwFormat = AUDIO_F32SYS;
    aaudio_format_t hwAaudioFormat = AAUDIO_FORMAT_PCM_FLOAT;
    int hwFrameBytes = 8;
    int32_t burstFrames = 192;
    int32_t bufFrames = 384;
    int32_t capFrames = 0;
    bool needFmtConvert = false;   // 呼叫端要 S16／F32 與裝置不同：佇列端轉格式
    bool downmixStereo = false;    // 呼叫端要 6／8ch，平台混音器只有 2ch：佇列端下混
    uint8_t silenceByte = 0;

    // 若呼叫端提供 callback（如播放器）也可直接服務；串流預設為 nullptr（佇列模式）
    SDL_AudioCallback userCallback = nullptr;
    void* userData = nullptr;
    std::mutex callbackMutex;

    // 鎖自由 SPSC 環形緩衝（生產者端以 writeMutex 序列化，dataCallback 不鎖任何 mutex）
    std::vector<uint8_t> ring;
    size_t ringCap = 0;
    std::atomic<uint64_t> writePos{0};
    std::atomic<uint64_t> readPos{0};
    std::atomic<uint64_t> dropUntilPos{0};
    std::mutex writeMutex;
    std::vector<uint8_t> convertScratch;

    // AAudio stream 生命週期與斷線重開保護（dataCallback 不鎖 streamMutex）
    std::mutex streamMutex;
    AAudioStream* stream = nullptr;
    std::atomic<int> status{SDL_AUDIO_PAUSED};
    bool paused = true;

    // 斷線重開背景執行緒（絕不在 AAudio errorCallback 內直接 close/reopen）
    std::mutex reopenMutex;
    std::condition_variable reopenCv;
    std::thread reopenThread;
    std::atomic<bool> reopenPending{false};
    std::atomic<bool> closing{false};

    // 統計（每 10 秒由佇列執行緒印出）
    std::atomic<uint64_t> callbackCount{0};
    std::atomic<uint64_t> ringUnderruns{0};
    std::atomic<uint64_t> silentFrames{0};
    std::atomic<uint32_t> disconnectCount{0};
    // 第一次 SDL_QueueAudio 之前的靜音是預期行為（裝置已啟動、音訊還沒來），不算 underrun
    std::atomic<bool> everQueued{false};
    uint64_t lastStatMs = 0;
    uint64_t prevCallbacks = 0;
    uint64_t prevUnderruns = 0;
    uint64_t prevSilentFrames = 0;
    int32_t prevXruns = 0;
};

aaudio_data_callback_result_t audioDataCallback(AAudioStream* /*stream*/,
                                                void* userData,
                                                void* audioData,
                                                int32_t numFrames) {
    auto* dev = static_cast<AudioDevice*>(userData);
    if (!dev || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    dev->callbackCount.fetch_add(1, std::memory_order_relaxed);
    const size_t totalBytes = static_cast<size_t>(numFrames) * static_cast<size_t>(dev->hwFrameBytes);
    auto* out = static_cast<uint8_t*>(audioData);

    if (dev->userCallback != nullptr) {
        std::unique_lock<std::mutex> lk(dev->callbackMutex, std::try_to_lock);
        if (lk.owns_lock()) {
            dev->userCallback(dev->userData, out, static_cast<int>(totalBytes));
        } else {
            std::memset(out, dev->silenceByte, totalBytes);
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const uint64_t w = dev->writePos.load(std::memory_order_acquire);
    uint64_t r = dev->readPos.load(std::memory_order_relaxed);
    const uint64_t dropUntil = dev->dropUntilPos.load(std::memory_order_acquire);
    if (dropUntil > r) {
        r = std::min(dropUntil, w);
    }

    const uint64_t avail = (w > r) ? (w - r) : 0;
    const size_t toCopy = static_cast<size_t>(std::min<uint64_t>(avail, totalBytes));
    if (toCopy > 0) {
        const size_t idx = static_cast<size_t>(r % dev->ringCap);
        const size_t first = std::min<size_t>(toCopy, dev->ringCap - idx);
        std::memcpy(out, &dev->ring[idx], first);
        if (toCopy > first) {
            std::memcpy(out + first, &dev->ring[0], toCopy - first);
        }
        r += toCopy;
    }
    dev->readPos.store(r, std::memory_order_release);

    if (toCopy < totalBytes) {
        const size_t rem = totalBytes - toCopy;
        std::memset(out + toCopy, dev->silenceByte, rem);
        // 開場（第一次入列之前）裝置本來就是靜音，不算 underrun；之後才是真的來不及
        if (dev->everQueued.load(std::memory_order_relaxed)) {
            dev->ringUnderruns.fetch_add(1, std::memory_order_relaxed);
            dev->silentFrames.fetch_add(rem / static_cast<size_t>(dev->hwFrameBytes), std::memory_order_relaxed);
        }
    }

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void audioErrorCallback(AAudioStream* /*stream*/, void* userData, aaudio_result_t error) {
    auto* dev = static_cast<AudioDevice*>(userData);
    if (!dev || dev->closing.load(std::memory_order_acquire)) {
        return;
    }
    __android_log_print(ANDROID_LOG_WARN, "VipleStream",
                        "[VIPLE-QUEST-AUDIO] AAudio error callback: %s (%d)",
                        AAudio_convertResultToText(error), static_cast<int>(error));
    if (error == AAUDIO_ERROR_DISCONNECTED || error == AAUDIO_ERROR_NO_SERVICE ||
        error == AAUDIO_ERROR_INVALID_STATE || error == AAUDIO_ERROR_INTERNAL) {
        dev->disconnectCount.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(dev->reopenMutex);
            dev->reopenPending.store(true, std::memory_order_release);
        }
        dev->reopenCv.notify_one();
    }
}

aaudio_result_t openAAudioStreamOnce(AudioDevice* dev,
                                     int reqFreq,
                                     int reqChannels,
                                     aaudio_format_t reqFmt,
                                     AAudioStream** outStream) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || builder == nullptr) {
        return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_INTERNAL;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setSampleRate(builder, reqFreq);
    AAudioStreamBuilder_setChannelCount(builder, reqChannels);
    AAudioStreamBuilder_setFormat(builder, reqFmt);
    AAudioStreamBuilder_setDataCallback(builder, audioDataCallback, dev);
    AAudioStreamBuilder_setErrorCallback(builder, audioErrorCallback, dev);

    AAudioStream* stream = nullptr;
    rc = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || stream == nullptr) {
        if (stream != nullptr) {
            AAudioStream_close(stream);
        }
        return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_INTERNAL;
    }

    const int32_t burst = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(stream));
    const int32_t cap = std::max<int32_t>(burst, AAudioStream_getBufferCapacityInFrames(stream));
    const int32_t targetBuf = std::min<int32_t>(cap, burst * 2);
    AAudioStream_setBufferSizeInFrames(stream, targetBuf);

    *outStream = stream;
    return AAUDIO_OK;
}

void reopenThreadLoop(AudioDevice* dev) {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(dev->reopenMutex);
            dev->reopenCv.wait(lk, [dev] {
                return dev->closing.load(std::memory_order_acquire) ||
                       dev->reopenPending.load(std::memory_order_acquire);
            });
            if (dev->closing.load(std::memory_order_acquire)) {
                break;
            }
            dev->reopenPending.store(false, std::memory_order_release);
        }

        bool reopened = false;
        for (int attempt = 0; attempt < 5 && !dev->closing.load(std::memory_order_acquire); ++attempt) {
            if (attempt > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (dev->closing.load(std::memory_order_acquire)) {
                    break;
                }
            }

            std::lock_guard<std::mutex> slk(dev->streamMutex);
            if (dev->closing.load(std::memory_order_acquire)) {
                break;
            }
            if (dev->stream != nullptr) {
                AAudioStream_requestStop(dev->stream);
                AAudioStream_close(dev->stream);
                dev->stream = nullptr;
            }

            AAudioStream* newStream = nullptr;
            const aaudio_result_t rc = openAAudioStreamOnce(
                dev, dev->hwFreq, dev->hwChannels, dev->hwAaudioFormat, &newStream);
            if (rc == AAUDIO_OK && newStream != nullptr) {
                const int32_t actualFreq = AAudioStream_getSampleRate(newStream);
                const int32_t actualCh = AAudioStream_getChannelCount(newStream);
                const aaudio_format_t actualFmt = AAudioStream_getFormat(newStream);
                if (actualFreq != dev->hwFreq || actualCh != dev->hwChannels || actualFmt != dev->hwAaudioFormat) {
                    __android_log_print(ANDROID_LOG_WARN, "VipleStream",
                                        "[VIPLE-QUEST-AUDIO] reopened stream format changed (%dHz/%dch/fmt=%d vs %dHz/%dch/fmt=%d)",
                                        actualFreq, actualCh, static_cast<int>(actualFmt),
                                        dev->hwFreq, dev->hwChannels, static_cast<int>(dev->hwAaudioFormat));
                    AAudioStream_close(newStream);
                    break;
                }

                dev->stream = newStream;
                dev->burstFrames = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(newStream));
                dev->bufFrames = AAudioStream_getBufferSizeInFrames(newStream);
                dev->capFrames = AAudioStream_getBufferCapacityInFrames(newStream);
                dev->prevXruns = 0;
                if (!dev->paused) {
                    const aaudio_result_t startRc = AAudioStream_requestStart(newStream);
                    if (startRc == AAUDIO_OK) {
                        dev->status.store(SDL_AUDIO_PLAYING, std::memory_order_release);
                    } else {
                        __android_log_print(ANDROID_LOG_WARN, "VipleStream",
                                            "[VIPLE-QUEST-AUDIO] requestStart after reopen failed: %s",
                                            AAudio_convertResultToText(startRc));
                        continue;
                    }
                } else {
                    dev->status.store(SDL_AUDIO_PAUSED, std::memory_order_release);
                }
                __android_log_print(ANDROID_LOG_INFO, "VipleStream",
                                    "[VIPLE-QUEST-AUDIO] stream reopened after disconnect (dev=%u rate=%d ch=%d burst=%d buf=%d)",
                                    dev->id, dev->hwFreq, dev->hwChannels, dev->burstFrames, dev->bufFrames);
                reopened = true;
                break;
            }
            __android_log_print(ANDROID_LOG_WARN, "VipleStream",
                                "[VIPLE-QUEST-AUDIO] reopen attempt %d failed: %s",
                                attempt + 1, AAudio_convertResultToText(rc));
        }

        if (!reopened && !dev->closing.load(std::memory_order_acquire)) {
            dev->status.store(SDL_AUDIO_STOPPED, std::memory_order_release);
        }
    }
}

void convertS16ToF32(const int16_t* src, float* dst, size_t samples) {
    constexpr float kScale = 1.0f / 32768.0f;
    for (size_t i = 0; i < samples; ++i) {
        dst[i] = static_cast<float>(src[i]) * kScale;
    }
}

void convertF32ToS16(const float* src, int16_t* dst, size_t samples) {
    for (size_t i = 0; i < samples; ++i) {
        const float v = std::max(-1.0f, std::min(1.0f, src[i]));
        dst[i] = static_cast<int16_t>(v * 32767.0f);
    }
}

// 5.1（FL FR FC LFE BL BR）與 7.1（再加 SL SR）下混成 2.0。
// Quest／Horizon 的共享混音器只收 2ch（logcat 的 HAS_HasMixer 會印
// "Cannot adapt source (6 ch) to mixer (2 ch)" 並把音軌踢掉），所以聲道數大於 2 時
// 直接以 2ch 開 AAudio 串流、在這一層下混；SDL 的 obtained 仍照呼叫端要求的聲道數回報。
void mixToStereoF32(const float* src, float* dst, size_t frames, int channels) {
    for (size_t f = 0; f < frames; ++f) {
        const float* s = src + f * static_cast<size_t>(channels);
        float l = s[0] + 0.7071f * s[2] + 0.7071f * s[4] + 0.5f * s[3];
        float r = s[1] + 0.7071f * s[2] + 0.7071f * s[5] + 0.5f * s[3];
        if (channels >= 8) {
            l += 0.7071f * s[6];
            r += 0.7071f * s[7];
        }
        // 0.5 保留餘裕，避免同時出現多聲道的內容削波
        dst[f * 2] = std::max(-1.0f, std::min(1.0f, l * 0.5f));
        dst[f * 2 + 1] = std::max(-1.0f, std::min(1.0f, r * 0.5f));
    }
}

std::mutex g_AudioTableMutex;
std::unordered_map<SDL_AudioDeviceID, std::shared_ptr<AudioDevice>> g_AudioDevices;
SDL_AudioDeviceID g_NextDeviceId = 2; // 1 留給 legacy SDL_OpenAudio
bool g_DriverInitialized = false;

std::shared_ptr<AudioDevice> findDevice(SDL_AudioDeviceID devId) {
    std::lock_guard<std::mutex> lk(g_AudioTableMutex);
    auto it = g_AudioDevices.find(devId);
    if (it == g_AudioDevices.end()) {
        return nullptr;
    }
    return it->second;
}

void closeDeviceById(SDL_AudioDeviceID devId) {
    std::shared_ptr<AudioDevice> dev;
    {
        std::lock_guard<std::mutex> lk(g_AudioTableMutex);
        auto it = g_AudioDevices.find(devId);
        if (it == g_AudioDevices.end()) {
            return;
        }
        dev = it->second;
        g_AudioDevices.erase(it);
    }

    dev->closing.store(true, std::memory_order_release);
    dev->reopenCv.notify_all();
    if (dev->reopenThread.joinable()) {
        dev->reopenThread.join();
    }

    std::lock_guard<std::mutex> slk(dev->streamMutex);
    if (dev->stream != nullptr) {
        AAudioStream_requestStop(dev->stream);
        AAudioStream_close(dev->stream);
        dev->stream = nullptr;
    }
    dev->status.store(SDL_AUDIO_STOPPED, std::memory_order_release);
}

void maybeLogAudioStats(AudioDevice* dev) {
    const uint64_t nowMs = steadyMs();
    if (dev->lastStatMs == 0) {
        dev->lastStatMs = nowMs;
        return;
    }
    if (nowMs - dev->lastStatMs < 10000) {
        return;
    }
    dev->lastStatMs = nowMs;

    const uint64_t w = dev->writePos.load(std::memory_order_acquire);
    const uint64_t r = dev->readPos.load(std::memory_order_acquire);
    const uint64_t dropUntil = dev->dropUntilPos.load(std::memory_order_acquire);
    const uint64_t effR = std::max(r, std::min(dropUntil, w));
    const uint64_t hwQueuedBytes = (w > effR) ? (w - effR) : 0;
    const uint64_t bytesPerMs = static_cast<uint64_t>(dev->hwFreq) * static_cast<uint64_t>(dev->hwFrameBytes) / 1000ULL;
    const uint32_t queuedMs = bytesPerMs > 0 ? static_cast<uint32_t>(hwQueuedBytes / bytesPerMs) : 0;

    int32_t xruns = dev->prevXruns;
    std::string streamState;
    {
        std::unique_lock<std::mutex> slk(dev->streamMutex, std::try_to_lock);
        if (slk.owns_lock() && dev->stream != nullptr) {
            xruns = AAudioStream_getXRunCount(dev->stream);
            streamState = AAudio_convertStreamStateToText(AAudioStream_getState(dev->stream));
        }
    }
    const int32_t deltaXruns = xruns - dev->prevXruns;
    dev->prevXruns = xruns;

    const uint64_t cbTotal = dev->callbackCount.load(std::memory_order_relaxed);
    const uint64_t cbDelta = cbTotal - dev->prevCallbacks;
    dev->prevCallbacks = cbTotal;

    const uint64_t uTotal = dev->ringUnderruns.load(std::memory_order_relaxed);
    const uint64_t uDelta = uTotal - dev->prevUnderruns;
    dev->prevUnderruns = uTotal;

    const uint64_t sTotal = dev->silentFrames.load(std::memory_order_relaxed);
    const uint64_t sDelta = sTotal - dev->prevSilentFrames;
    dev->prevSilentFrames = sTotal;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-QUEST-AUDIO] 10s queued=%u ms xruns=%d (+%d) callbacks=%llu (+%llu) underruns=%llu silentFrames=%llu disconnects=%u state=%s ch=%d",
                queuedMs, xruns, deltaXruns,
                static_cast<unsigned long long>(cbTotal), static_cast<unsigned long long>(cbDelta),
                static_cast<unsigned long long>(uDelta), static_cast<unsigned long long>(sDelta),
                dev->disconnectCount.load(std::memory_order_relaxed),
                streamState.empty() ? "unknown" : streamState.c_str(), dev->hwChannels);
}

SDL_AudioDeviceID openDeviceInternal(SDL_AudioDeviceID fixedId,
                                     const char* /*device*/,
                                     int iscapture,
                                     const SDL_AudioSpec* desired,
                                     SDL_AudioSpec* obtained,
                                     int allowed_changes) {
    if (iscapture != 0) {
        SDL_SetError("audio capture not implemented on Quest");
        return 0;
    }
    if (desired == nullptr) {
        SDL_SetError("desired SDL_AudioSpec is null");
        return 0;
    }
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        SDL_SetError("Audio subsystem is not initialized");
        return 0;
    }

    const int reqFreq = desired->freq > 0 ? desired->freq : 48000;
    const int reqChannels = desired->channels > 0 ? desired->channels : 2;
    aaudio_format_t reqAaudioFmt = sdlToAaudioFormat(desired->format);
    if (reqAaudioFmt == AAUDIO_FORMAT_INVALID) {
        if ((allowed_changes & SDL_AUDIO_ALLOW_FORMAT_CHANGE) != 0) {
            reqAaudioFmt = AAUDIO_FORMAT_PCM_FLOAT;
        } else {
            SDL_SetError("Unsupported SDL audio format: 0x%x", desired->format);
            return 0;
        }
    }

    auto dev = std::make_shared<AudioDevice>();
    dev->callerFreq = reqFreq;
    dev->callerChannels = reqChannels;
    dev->callerFormat = desired->format;
    dev->callerFrameBytes = bytesPerSampleForSdl(desired->format) * reqChannels;
    dev->userCallback = desired->callback;
    dev->userData = desired->userdata;

    // 550（P2 實機）：6ch／8ch 的 AAudio 串流在 Quest 上開得起來（getChannelCount 也回 6），
    // 但平台的共享混音器只收 2ch，logcat 的 HAS_HasMixer 會印
    // "Cannot adapt source (6 ch) to mixer (2 ch); rejecting input"，資料回呼跑兩個週期就停、
    // 之後完全沒有聲音（12-12 的 5.1 測試：queued 一路漲到 920 ms，callbacks 只有 2 次）。
    // 佇列模式在這一層下混成 2ch 再送進 AAudio；obtained 照呼叫端要求的聲道數回報，
    // 因為對 SDL 呼叫端來說這仍是一個接受 6／8ch 的裝置（下混在 sdl-lite 內部完成）。
    int openChannels = reqChannels;
    bool downmix = false;
    if (reqChannels > 2) {
        if (desired->callback != nullptr) {
            // callback 模式直接寫硬體緩衝，沒有地方可以下混
            SDL_SetError("AAudio on Quest only supports 2 channels for callback mode (requested %d)", reqChannels);
            return 0;
        }
        // 下混目前只做 F32→F32（串流音訊就是 F32）；其他格式直接回報不支援，
        // 不要開一條 HAL 會踢掉的 6ch 串流（開得起來但沒有回呼、也沒有聲音）
        if (desired->format == AUDIO_F32LSB && reqAaudioFmt == AAUDIO_FORMAT_PCM_FLOAT) {
            openChannels = 2;
            downmix = true;
        } else {
            SDL_SetError("AAudio on Quest only supports 2 channels here (requested %d channels, format 0x%x)",
                         reqChannels, desired->format);
            return 0;
        }
    }

    AAudioStream* stream = nullptr;
    aaudio_result_t rc = openAAudioStreamOnce(dev.get(), reqFreq, openChannels, reqAaudioFmt, &stream);
    if (rc != AAUDIO_OK && openChannels > 2 && (allowed_changes & SDL_AUDIO_ALLOW_CHANNELS_CHANGE) != 0) {
        rc = openAAudioStreamOnce(dev.get(), reqFreq, 2, reqAaudioFmt, &stream);
        downmix = false;
    }
    if (rc != AAUDIO_OK && reqAaudioFmt == AAUDIO_FORMAT_PCM_FLOAT) {
        rc = openAAudioStreamOnce(dev.get(), reqFreq, openChannels, AAUDIO_FORMAT_PCM_I16, &stream);
        if (rc != AAUDIO_OK && openChannels > 2 && (allowed_changes & SDL_AUDIO_ALLOW_CHANNELS_CHANGE) != 0) {
            rc = openAAudioStreamOnce(dev.get(), reqFreq, 2, AAUDIO_FORMAT_PCM_I16, &stream);
            downmix = false;
        }
    }
    if (rc != AAUDIO_OK || stream == nullptr) {
        SDL_SetError("AAudioStreamBuilder_openStream failed: %s (%d)",
                     AAudio_convertResultToText(rc), static_cast<int>(rc));
        return 0;
    }

    const int32_t actualFreq = AAudioStream_getSampleRate(stream);
    const int32_t actualCh = AAudioStream_getChannelCount(stream);
    const aaudio_format_t actualAaudioFmt = AAudioStream_getFormat(stream);
    const SDL_AudioFormat actualSdlFmt = aaudioToSdlFormat(actualAaudioFmt);
    const int32_t burstFrames = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(stream));
    const int32_t bufFrames = AAudioStream_getBufferSizeInFrames(stream);
    const int32_t capFrames = AAudioStream_getBufferCapacityInFrames(stream);
    const aaudio_performance_mode_t perfMode = AAudioStream_getPerformanceMode(stream);
    const aaudio_sharing_mode_t sharingMode = AAudioStream_getSharingMode(stream);

    if (actualSdlFmt == 0) {
        AAudioStream_close(stream);
        SDL_SetError("AAudio returned unsupported format: %d", static_cast<int>(actualAaudioFmt));
        return 0;
    }
    if (downmix && (actualSdlFmt != AUDIO_F32LSB || desired->format != AUDIO_F32LSB)) {
        AAudioStream_close(stream);
        SDL_SetError("AAudio channel downmix needs F32 on both sides (requested 0x%x, got 0x%x)",
                     desired->format, actualSdlFmt);
        return 0;
    }

    // 先填入實際硬體規格到 obtained，讓不支援該聲道數／取樣率時呼叫端也能讀到裝置回報的規格
    if (obtained != nullptr) {
        SDL_zero(*obtained);
        obtained->freq = actualFreq;
        obtained->format = actualSdlFmt;
        obtained->channels = static_cast<Uint8>(actualCh);
        obtained->silence = 0;
        obtained->samples = static_cast<Uint16>(burstFrames);
        obtained->size = static_cast<Uint32>(burstFrames) *
                         static_cast<Uint32>(actualCh) *
                         static_cast<Uint32>(bytesPerSampleForSdl(actualSdlFmt));
        obtained->callback = desired->callback;
        obtained->userdata = desired->userdata;
    }

    if (!downmix && actualCh != reqChannels && (allowed_changes & SDL_AUDIO_ALLOW_CHANNELS_CHANGE) == 0) {
        AAudioStream_close(stream);
        SDL_SetError("AAudio channel count mismatch: requested %d, got %d", reqChannels, actualCh);
        return 0;
    }
    if (actualFreq != reqFreq && (allowed_changes & SDL_AUDIO_ALLOW_FREQUENCY_CHANGE) == 0) {
        AAudioStream_close(stream);
        SDL_SetError("AAudio sample rate mismatch: requested %d, got %d", reqFreq, actualFreq);
        return 0;
    }

    const bool fmtDiff = (actualSdlFmt != desired->format);
    if (fmtDiff && (allowed_changes & SDL_AUDIO_ALLOW_FORMAT_CHANGE) == 0) {
        // callback 模式不支援自動轉格式；佇列模式可於 SDL_QueueAudio 轉 S16 <-> F32
        const bool canConvert = (desired->callback == nullptr) &&
                                ((desired->format == AUDIO_F32LSB && actualSdlFmt == AUDIO_S16LSB) ||
                                 (desired->format == AUDIO_S16LSB && actualSdlFmt == AUDIO_F32LSB));
        if (!canConvert) {
            AAudioStream_close(stream);
            SDL_SetError("AAudio format mismatch: requested 0x%x, got 0x%x", desired->format, actualSdlFmt);
            return 0;
        }
        dev->needFmtConvert = true;
    }
    dev->downmixStereo = downmix;

    // obtained 對呼叫端要回報「這個裝置吃什麼」：下混／轉格式都在 sdl-lite 內部做完，
    // 所以規格照呼叫端要求的聲道數與格式回報（裝置端的真實格式記在 log 與 hw* 欄位）
    if (obtained != nullptr) {
        if (downmix) {
            obtained->channels = static_cast<Uint8>(reqChannels);
            obtained->size = static_cast<Uint32>(burstFrames) *
                             static_cast<Uint32>(reqChannels) *
                             static_cast<Uint32>(bytesPerSampleForSdl(actualSdlFmt));
        }
        if (dev->needFmtConvert) {
            obtained->format = desired->format;
            obtained->size = static_cast<Uint32>(obtained->samples) *
                             static_cast<Uint32>(obtained->channels) *
                             static_cast<Uint32>(bytesPerSampleForSdl(desired->format));
        }
    }

    dev->hwFreq = actualFreq;
    dev->hwChannels = actualCh;
    dev->hwFormat = actualSdlFmt;
    dev->hwAaudioFormat = actualAaudioFmt;
    dev->hwFrameBytes = bytesPerSampleForSdl(actualSdlFmt) * actualCh;
    dev->burstFrames = burstFrames;
    dev->bufFrames = bufFrames;
    dev->capFrames = capFrames;
    dev->silenceByte = 0;

    // 內部環形緩衝配置 2 秒容量（對齊 frame size）
    const size_t ringFrames = std::max<size_t>(static_cast<size_t>(actualFreq) * 2ULL,
                                               static_cast<size_t>(burstFrames) * 16ULL);
    dev->ringCap = ringFrames * static_cast<size_t>(dev->hwFrameBytes);
    dev->ring.assign(dev->ringCap, dev->silenceByte);
    dev->stream = stream;
    dev->paused = true;
    dev->status.store(SDL_AUDIO_PAUSED, std::memory_order_release);
    dev->lastStatMs = steadyMs();

    SDL_AudioDeviceID devId = fixedId;
    {
        std::lock_guard<std::mutex> lk(g_AudioTableMutex);
        if (devId == 0) {
            while (g_AudioDevices.count(g_NextDeviceId) != 0 || g_NextDeviceId < 2) {
                g_NextDeviceId = (g_NextDeviceId >= 0x7FFFFFFFu) ? 2u : (g_NextDeviceId + 1u);
            }
            devId = g_NextDeviceId++;
        } else if (g_AudioDevices.count(devId) != 0) {
            AAudioStream_close(stream);
            SDL_SetError("Audio device already open");
            return 0;
        }
        dev->id = devId;
        dev->reopenThread = std::thread(reopenThreadLoop, dev.get());
        g_AudioDevices[devId] = dev;
    }

    const size_t ringMs = actualFreq > 0 ? (ringFrames * 1000ULL / static_cast<size_t>(actualFreq)) : 0;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-QUEST-AUDIO] opened dev=%u rate=%d ch=%d fmt=%s (aaudio=%d) burst=%d buf=%d/%d frames ring=%zu ms perf=%s(%d) sharing=%d caller=%dch/%s downmix=%s",
                devId, actualFreq, actualCh, sdlFormatName(actualSdlFmt), static_cast<int>(actualAaudioFmt),
                burstFrames, bufFrames, capFrames, ringMs, perfModeName(perfMode), static_cast<int>(perfMode),
                static_cast<int>(sharingMode), reqChannels, sdlFormatName(desired->format),
                downmix ? "yes" : "no");
    if (downmix) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-QUEST-AUDIO] platform mixer is stereo: %dch -> 2ch downmix inside sdl-lite "
                    "(SDL reports %dch as obtained)",
                    reqChannels, reqChannels);
    }

    return devId;
}

} // namespace

extern "C" {

int SDLCALL SDL_GetNumAudioDrivers(void) {
    return 1;
}

const char* SDLCALL SDL_GetAudioDriver(int index) {
    if (index == 0) {
        return kAudioDriverName;
    }
    return nullptr;
}

int SDLCALL SDL_AudioInit(const char* driver_name) {
    if (driver_name != nullptr && SDL_strcasecmp(driver_name, kAudioDriverName) != 0) {
        return SDL_SetError("No such audio driver: %s", driver_name);
    }
    g_DriverInitialized = true;
    return 0;
}

void SDLCALL SDL_AudioQuit(void) {
    std::vector<SDL_AudioDeviceID> ids;
    {
        std::lock_guard<std::mutex> lk(g_AudioTableMutex);
        ids.reserve(g_AudioDevices.size());
        for (const auto& kv : g_AudioDevices) {
            ids.push_back(kv.first);
        }
    }
    for (SDL_AudioDeviceID id : ids) {
        closeDeviceById(id);
    }
    g_DriverInitialized = false;
}

const char* SDLCALL SDL_GetCurrentAudioDriver(void) {
    if (g_DriverInitialized || SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        return kAudioDriverName;
    }
    return nullptr;
}

int SDLCALL SDL_OpenAudio(SDL_AudioSpec* desired, SDL_AudioSpec* obtained) {
    if (desired == nullptr) {
        return SDL_SetError("desired SDL_AudioSpec is null");
    }
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        return -1;
    }
    const int allowed = (obtained != nullptr) ? SDL_AUDIO_ALLOW_ANY_CHANGE : 0;
    const SDL_AudioDeviceID id = openDeviceInternal(1, nullptr, 0, desired, obtained, allowed);
    return id == 1 ? 0 : -1;
}

int SDLCALL SDL_GetNumAudioDevices(int iscapture) {
    return iscapture ? 0 : 1;
}

const char* SDLCALL SDL_GetAudioDeviceName(int index, int iscapture) {
    if (!iscapture && index == 0) {
        return kDefaultDeviceName;
    }
    return nullptr;
}

int SDLCALL SDL_GetAudioDeviceSpec(int index, int iscapture, SDL_AudioSpec* spec) {
    if (iscapture || index != 0 || spec == nullptr) {
        return SDL_SetError("Invalid audio device index");
    }
    SDL_zero(*spec);
    spec->freq = 48000;
    spec->format = AUDIO_F32SYS;
    spec->channels = 2;
    spec->samples = 192;
    return 0;
}

int SDLCALL SDL_GetDefaultAudioInfo(char** name, SDL_AudioSpec* spec, int iscapture) {
    if (iscapture) {
        if (name) {
            *name = nullptr;
        }
        return SDL_SetError("audio capture not implemented on Quest");
    }
    if (name != nullptr) {
        *name = SDL_strdup(kDefaultDeviceName);
    }
    if (spec != nullptr) {
        SDL_zero(*spec);
        spec->freq = 48000;
        spec->format = AUDIO_F32SYS;
        spec->channels = 2;
        spec->samples = 192;
    }
    return 0;
}

SDL_AudioDeviceID SDLCALL SDL_OpenAudioDevice(const char* device, int iscapture,
                                              const SDL_AudioSpec* desired, SDL_AudioSpec* obtained,
                                              int allowed_changes) {
    g_DriverInitialized = true;
    return openDeviceInternal(0, device, iscapture, desired, obtained, allowed_changes);
}

SDL_AudioStatus SDLCALL SDL_GetAudioStatus(void) {
    return SDL_GetAudioDeviceStatus(1);
}

SDL_AudioStatus SDLCALL SDL_GetAudioDeviceStatus(SDL_AudioDeviceID devId) {
    auto dev = findDevice(devId);
    if (!dev) {
        return SDL_AUDIO_STOPPED;
    }
    return static_cast<SDL_AudioStatus>(dev->status.load(std::memory_order_acquire));
}

void SDLCALL SDL_PauseAudio(int pause_on) {
    SDL_PauseAudioDevice(1, pause_on);
}

void SDLCALL SDL_PauseAudioDevice(SDL_AudioDeviceID devId, int pause_on) {
    auto dev = findDevice(devId);
    if (!dev) {
        SDL_SetError("Invalid audio device ID");
        return;
    }

    std::lock_guard<std::mutex> slk(dev->streamMutex);
    dev->paused = (pause_on != 0);
    if (dev->stream == nullptr) {
        return;
    }

    if (dev->paused) {
        aaudio_result_t rc = AAudioStream_requestPause(dev->stream);
        if (rc == AAUDIO_ERROR_UNIMPLEMENTED) {
            rc = AAudioStream_requestStop(dev->stream);
        }
        if (rc == AAUDIO_OK) {
            dev->status.store(SDL_AUDIO_PAUSED, std::memory_order_release);
        } else if (rc == AAUDIO_ERROR_DISCONNECTED) {
            std::lock_guard<std::mutex> rlk(dev->reopenMutex);
            dev->reopenPending.store(true, std::memory_order_release);
            dev->reopenCv.notify_one();
        }
    } else {
        const aaudio_result_t rc = AAudioStream_requestStart(dev->stream);
        if (rc == AAUDIO_OK) {
            dev->status.store(SDL_AUDIO_PLAYING, std::memory_order_release);
        } else if (rc == AAUDIO_ERROR_DISCONNECTED) {
            std::lock_guard<std::mutex> rlk(dev->reopenMutex);
            dev->reopenPending.store(true, std::memory_order_release);
            dev->reopenCv.notify_one();
        } else {
            SDL_SetError("AAudioStream_requestStart failed: %s", AAudio_convertResultToText(rc));
        }
    }
}

void SDLCALL SDL_LockAudio(void) {
    SDL_LockAudioDevice(1);
}

void SDLCALL SDL_LockAudioDevice(SDL_AudioDeviceID devId) {
    auto dev = findDevice(devId);
    if (dev && dev->userCallback != nullptr) {
        dev->callbackMutex.lock();
    }
}

void SDLCALL SDL_UnlockAudio(void) {
    SDL_UnlockAudioDevice(1);
}

void SDLCALL SDL_UnlockAudioDevice(SDL_AudioDeviceID devId) {
    auto dev = findDevice(devId);
    if (dev && dev->userCallback != nullptr) {
        dev->callbackMutex.unlock();
    }
}

void SDLCALL SDL_CloseAudio(void) {
    SDL_CloseAudioDevice(1);
}

void SDLCALL SDL_CloseAudioDevice(SDL_AudioDeviceID devId) {
    closeDeviceById(devId);
}

int SDLCALL SDL_QueueAudio(SDL_AudioDeviceID devId, const void* data, Uint32 len) {
    if (len == 0) {
        return 0;
    }
    if (data == nullptr) {
        return SDL_SetError("SDL_QueueAudio data is null");
    }
    auto dev = findDevice(devId);
    if (!dev) {
        return SDL_SetError("Invalid audio device ID");
    }
    if (dev->userCallback != nullptr) {
        return SDL_SetError("Cannot queue audio on a device with a callback");
    }

    std::lock_guard<std::mutex> wlk(dev->writeMutex);
    const uint8_t* srcPtr = static_cast<const uint8_t*>(data);
    size_t hwBytes = len;

    if (dev->downmixStereo || dev->needFmtConvert) {
        const size_t callerFrame = static_cast<size_t>(dev->callerFrameBytes > 0 ? dev->callerFrameBytes : 1);
        const size_t frames = static_cast<size_t>(len) / callerFrame;
        if (frames == 0) {
            // 不足一個 frame，直接丟掉（SDL 的佇列模式也是以 frame 為單位）
            return 0;
        }
        if (dev->downmixStereo) {
            hwBytes = frames * static_cast<size_t>(dev->hwFrameBytes);
            dev->convertScratch.resize(hwBytes);
            mixToStereoF32(static_cast<const float*>(data),
                           reinterpret_cast<float*>(dev->convertScratch.data()),
                           frames, dev->callerChannels);
            srcPtr = dev->convertScratch.data();
        }
        else if (dev->callerFormat == AUDIO_F32LSB && dev->hwFormat == AUDIO_S16LSB) {
            const size_t samples = static_cast<size_t>(len) / sizeof(float);
            hwBytes = samples * sizeof(int16_t);
            dev->convertScratch.resize(hwBytes);
            convertF32ToS16(static_cast<const float*>(data),
                            reinterpret_cast<int16_t*>(dev->convertScratch.data()),
                            samples);
            srcPtr = dev->convertScratch.data();
        } else if (dev->callerFormat == AUDIO_S16LSB && dev->hwFormat == AUDIO_F32LSB) {
            const size_t samples = static_cast<size_t>(len) / sizeof(int16_t);
            hwBytes = samples * sizeof(float);
            dev->convertScratch.resize(hwBytes);
            convertS16ToF32(static_cast<const int16_t*>(data),
                            reinterpret_cast<float*>(dev->convertScratch.data()),
                            samples);
            srcPtr = dev->convertScratch.data();
        }
    }

    const uint64_t w = dev->writePos.load(std::memory_order_relaxed);
    uint64_t r = dev->readPos.load(std::memory_order_acquire);
    // SDL_ClearQueuedAudio 之後 readPos 不一定追得上：實際可用的起點要看 dropUntilPos
    const uint64_t dropUntil = dev->dropUntilPos.load(std::memory_order_acquire);
    if (dropUntil > r) {
        r = std::min(dropUntil, w);
    }
    const uint64_t used = (w > r) ? (w - r) : 0;
    const uint64_t freeSpace = (used < dev->ringCap) ? (dev->ringCap - used) : 0;
    if (hwBytes > freeSpace) {
        return SDL_SetError("Audio queue buffer full");
    }

    const size_t idx = static_cast<size_t>(w % dev->ringCap);
    const size_t first = std::min<size_t>(hwBytes, dev->ringCap - idx);
    std::memcpy(&dev->ring[idx], srcPtr, first);
    if (hwBytes > first) {
        std::memcpy(&dev->ring[0], srcPtr + first, hwBytes - first);
    }
    dev->writePos.store(w + hwBytes, std::memory_order_release);
    dev->everQueued.store(true, std::memory_order_relaxed);

    maybeLogAudioStats(dev.get());
    return 0;
}

Uint32 SDLCALL SDL_DequeueAudio(SDL_AudioDeviceID /*dev*/, void* /*data*/, Uint32 /*len*/) {
    SDL_SetError("audio capture not implemented on Quest");
    return 0;
}

Uint32 SDLCALL SDL_GetQueuedAudioSize(SDL_AudioDeviceID devId) {
    auto dev = findDevice(devId);
    if (!dev || dev->userCallback != nullptr) {
        return 0;
    }
    const uint64_t w = dev->writePos.load(std::memory_order_acquire);
    const uint64_t r = dev->readPos.load(std::memory_order_acquire);
    const uint64_t dropUntil = dev->dropUntilPos.load(std::memory_order_acquire);
    const uint64_t effR = std::max(r, std::min(dropUntil, w));
    uint64_t bytes = (w > effR) ? (w - effR) : 0;
    // 環形緩衝存的是硬體格式；有下混／轉格式時換算回呼叫端格式的位元組數
    if (dev->hwFrameBytes > 0 && dev->callerFrameBytes != dev->hwFrameBytes) {
        bytes = bytes * static_cast<uint64_t>(dev->callerFrameBytes) / static_cast<uint64_t>(dev->hwFrameBytes);
    }
    return bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<Uint32>(bytes);
}

void SDLCALL SDL_ClearQueuedAudio(SDL_AudioDeviceID devId) {
    auto dev = findDevice(devId);
    if (!dev || dev->userCallback != nullptr) {
        return;
    }
    std::lock_guard<std::mutex> wlk(dev->writeMutex);
    dev->dropUntilPos.store(dev->writePos.load(std::memory_order_acquire), std::memory_order_release);
}

} // extern "C"
