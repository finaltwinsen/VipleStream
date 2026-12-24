#include "../session.h"
#include "renderers/renderer.h"

#ifdef HAVE_SLAUDIO
#include "renderers/slaud.h"
#endif

#include "renderers/sdl.h"

#include "audioopen.h"  // §AUDIO-OPEN-TIME

#include <Limelight.h>

#include <cmath>

#define TRY_INIT_RENDERER(renderer, opusConfig)        \
{                                                      \
    IAudioRenderer* __renderer = new renderer();       \
    if (__renderer->prepareForPlayback(opusConfig))    \
        return __renderer;                             \
    delete __renderer;                                 \
}

IAudioRenderer* Session::createAudioRenderer(const POPUS_MULTISTREAM_CONFIGURATION opusConfig)
{
    // Handle explicit ML_AUDIO setting and fail if the requested backend fails
    QString mlAudio = qgetenv("ML_AUDIO").toLower();
    if (mlAudio == "sdl") {
        TRY_INIT_RENDERER(SdlAudioRenderer, opusConfig)
        return nullptr;
    }
#if defined(HAVE_SLAUDIO)
    else if (mlAudio == "slaudio") {
        TRY_INIT_RENDERER(SLAudioRenderer, opusConfig)
        return nullptr;
    }
#endif
    else if (!mlAudio.isEmpty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unknown audio backend: %s",
                     SDL_getenv("ML_AUDIO"));
        return nullptr;
    }

    // -------------- Automatic backend selection below this line ---------------

#if defined(HAVE_SLAUDIO)
    // Steam Link should always have SLAudio
    TRY_INIT_RENDERER(SLAudioRenderer, opusConfig)
#endif

    // Default to SDL
    TRY_INIT_RENDERER(SdlAudioRenderer, opusConfig)

    return nullptr;
}

bool Session::initializeAudioRenderer(bool logInitialOpen)
{
    int error;

    SDL_assert(m_OriginalAudioConfig.channelCount > 0);
    SDL_assert(m_AudioRenderer == nullptr);
    SDL_assert(m_OpusDecoder == nullptr);

    const uint64_t openStartTicks = SDL_GetTicks64();
    const uint64_t openStartUs = LiGetMicroseconds();
    m_AudioRenderer = createAudioRenderer(&m_OriginalAudioConfig);
    const uint64_t openEndUs = LiGetMicroseconds();
    // §AUDIO-OPEN-TIME：初始開啟一行（桌面／頭盔用 context 分辨，不含裝置名稱）；
    // 失敗也記，重試的既有「Audio reinitialization took」行維持不動
    if (logInitialOpen && !m_AudioOpenLogged.exchange(true, std::memory_order_acq_rel)) {
        const bool headset = m_Preferences &&
            (m_Preferences->displayTarget != StreamingPreferences::DT_WINDOW || m_Preferences->vrEmulate);
        char line[256];
        audioopen::formatLine(line, sizeof(line), headset, m_AudioRenderer != nullptr,
                              (openEndUs >= openStartUs ? openEndUs - openStartUs : 0) / 1000ull,
                              openStartTicks, SDL_GetTicks64(), m_AudioProbeMs.load(std::memory_order_relaxed));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s", line);
    }

    // We may be unable to create an audio renderer right now
    if (m_AudioRenderer == nullptr) {
        return false;
    }

    // Allow the chosen renderer to remap Opus channels as needed to ensure proper output
    m_ActiveAudioConfig = m_OriginalAudioConfig;
    m_AudioRenderer->remapChannels(&m_ActiveAudioConfig);

    // Create the Opus decoder with the renderer's preferred channel mapping
    m_OpusDecoder =
        opus_multistream_decoder_create(m_ActiveAudioConfig.sampleRate,
                                        m_ActiveAudioConfig.channelCount,
                                        m_ActiveAudioConfig.streams,
                                        m_ActiveAudioConfig.coupledStreams,
                                        m_ActiveAudioConfig.mapping,
                                        &error);
    if (m_OpusDecoder == nullptr) {
        delete m_AudioRenderer;
        m_AudioRenderer = nullptr;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create decoder: %d",
                     error);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio stream has %d channels",
                m_ActiveAudioConfig.channelCount);
    return true;
}

int Session::getAudioRendererCapabilities(int audioConfiguration)
{
    int caps = 0;

    Q_UNUSED(audioConfiguration);

    // All audio renderers support arbitrary audio duration
    caps |= CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;

#ifdef STEAM_LINK
    // Steam Link devices have slow Opus decoders
    caps |= CAPABILITY_SLOW_OPUS_DECODER;
#endif

    return caps;
}

bool Session::testAudio(int audioConfiguration)
{
    // Build a fake OPUS_MULTISTREAM_CONFIGURATION to give
    // the renderer the channel count and sample rate.
    OPUS_MULTISTREAM_CONFIGURATION opusConfig = {};
    opusConfig.sampleRate = 48000;
    opusConfig.samplesPerFrame = 240;
    opusConfig.channelCount = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfiguration);

    const uint64_t probeStartUs = LiGetMicroseconds();
    IAudioRenderer* audioRenderer = createAudioRenderer(&opusConfig);
    const uint64_t probeEndUs = LiGetMicroseconds();
    // §AUDIO-OPEN-TIME：探測開啟耗時併進初始開啟那一行（多次探測相加）
    m_AudioProbeMs.fetch_add((probeEndUs >= probeStartUs ? probeEndUs - probeStartUs : 0) / 1000ull,
                             std::memory_order_relaxed);
    if (audioRenderer == nullptr) {
        // §AUD-TEST-DIAG（12-03）：匿名 log 裡音訊裝置打不開時看不出是哪個裝置、錯在哪。印出 SDL 的錯誤字串
        // （WASAPI 失敗時含 HRESULT）、輸出裝置數與預設輸出裝置資訊。
        // §REVIEW-1215 R054：裝置名稱可能含使用者的姓名或自訂藍牙名，只認 's 結尾的遮罩不夠；雜湊對應的格式。
        const QString sdlErr = QString::fromUtf8(SDL_GetError());
        const bool needInit = SDL_WasInit(SDL_INIT_AUDIO) == 0;
        if (!needInit || SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
            QString defName = QStringLiteral("unknown");
#if SDL_VERSION_ATLEAST(2, 24, 0)
            char* name = nullptr;
            SDL_AudioSpec spec;
            if (SDL_GetDefaultAudioInfo(&name, &spec, 0) == 0) {
                // §REVIEW-1215 R054：不輸出原始裝置名稱，改印 FNV-1a 短雜湊以便區分裝置
                const QByteArray rawName(name ? name : "");
                quint32 hash = 2166136261u;
                for (char ch : rawName) {
                    hash ^= static_cast<quint8>(ch);
                    hash *= 16777619u;
                }
                defName = QStringLiteral("<redacted:%1> %2ch %3Hz")
                              .arg(hash, 8, 16, QLatin1Char('0'))
                              .arg(spec.channels)
                              .arg(spec.freq);
                SDL_free(name);
            }
            else {
                defName = QStringLiteral("none (%1)").arg(QString::fromUtf8(SDL_GetError()));
            }
#endif
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-AUD-TEST] audio renderer test failed (channels=%d): error=\"%s\" outputDevices=%d default=%s",
                        opusConfig.channelCount, qPrintable(sdlErr), SDL_GetNumAudioDevices(0), qPrintable(defName));
            if (needInit) {
                SDL_QuitSubSystem(SDL_INIT_AUDIO);
            }
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-AUD-TEST] audio renderer test failed (channels=%d): error=\"%s\"; SDL audio init also failed: %s",
                        opusConfig.channelCount, qPrintable(sdlErr), SDL_GetError());
        }
        return false;
    }

    delete audioRenderer;

    return true;
}

int Session::arInit(int /* audioConfiguration */,
                    const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
                    void* /* arContext */, int /* arFlags */)
{
    SDL_memcpy(&s_ActiveSession->m_OriginalAudioConfig, opusConfig, sizeof(*opusConfig));
    // §REVIEW-1224 P5-5：不修——這裡同步開音訊裝置要 50～120 ms，看起來擋住開場，但麥克風移走之後解碼器已經比第一個影像
    // 封包早好，再提前沒有好處；而 m_AudioRenderer 是空的現在代表「開失敗、要重試」，改成背景開要多一種狀態
    s_ActiveSession->initializeAudioRenderer(true);
    return 0;
}

void Session::arCleanup()
{
    delete s_ActiveSession->m_AudioRenderer;
    s_ActiveSession->m_AudioRenderer = nullptr;

    opus_multistream_decoder_destroy(s_ActiveSession->m_OpusDecoder);
    s_ActiveSession->m_OpusDecoder = nullptr;
}

void Session::arDecodeAndPlaySample(char* sampleData, int sampleLength)
{
    int samplesDecoded;

#ifndef STEAM_LINK
    // Set this thread to high priority to reduce the chance of missing
    // our sample delivery time. On Steam Link, this causes starvation
    // of other threads due to severely restricted CPU time available,
    // so we will skip it on that platform.
    if (s_ActiveSession->m_AudioSampleCount == 0) {
        if (SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to set audio thread to high priority: %s",
                        SDL_GetError());
        }
    }
#endif

    // See if we need to drop this sample
    if (s_ActiveSession->m_DropAudioEndTime != 0) {
        if (SDL_TICKS_PASSED(SDL_GetTicks(), s_ActiveSession->m_DropAudioEndTime)) {
            // Avoid calling SDL_GetTicks() now
            s_ActiveSession->m_DropAudioEndTime = 0;

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Audio drop window has ended");
        }
        else {
            // We're still in the drop window
            return;
        }
    }

    s_ActiveSession->m_AudioSampleCount++;

    // If audio is muted, don't decode or play the audio
    if (s_ActiveSession->m_AudioMuted) {
        return;
    }

    if (s_ActiveSession->m_AudioRenderer != nullptr) {
        // §REVIEW-1215 R054：samplesPerFrame 由 moonlight-common-c 本地設定為 48*AudioPacketDuration
        // （SdpGenerator.c 只會填 5 或 10 → 240／480），主機無法讓它變 0，frameSize 不會除以零
        int sampleSize = s_ActiveSession->m_AudioRenderer->getAudioBufferSampleSize();
        int frameSize = sampleSize * s_ActiveSession->m_ActiveAudioConfig.channelCount;
        int desiredBufferSize = frameSize * s_ActiveSession->m_ActiveAudioConfig.samplesPerFrame;
        void* buffer = s_ActiveSession->m_AudioRenderer->getAudioBuffer(&desiredBufferSize);
        if (buffer == nullptr) {
            return;
        }

        if (s_ActiveSession->m_AudioRenderer->getAudioBufferFormat() == IAudioRenderer::AudioFormat::Float32NE) {
            samplesDecoded = opus_multistream_decode_float(s_ActiveSession->m_OpusDecoder,
                                                           (unsigned char*)sampleData,
                                                           sampleLength,
                                                           (float*)buffer,
                                                           desiredBufferSize / frameSize,
                                                           0);
        }
        else {
            samplesDecoded = opus_multistream_decode(s_ActiveSession->m_OpusDecoder,
                                                     (unsigned char*)sampleData,
                                                     sampleLength,
                                                     (short*)buffer,
                                                     desiredBufferSize / frameSize,
                                                     0);
        }

        // Update desiredSize with the number of bytes actually populated by the decoding operation
        if (samplesDecoded > 0) {
            SDL_assert(desiredBufferSize >= frameSize * samplesDecoded);
            desiredBufferSize = frameSize * samplesDecoded;

            // §VR-LOWBATT：嘟一聲（150 ms），880 Hz、音量約 -12 dBFS，頭尾 5 ms 淡入淡出免得爆音（11-04 使用者：兩聲改一聲）。
            // 混在串流聲音上：host 沒聲音時也有靜音封包，所以照樣聽得到
            Session* s = s_ActiveSession;
            if (s->m_BeepRequest.exchange(false)) {
                s->m_BeepPos = 0;
            }
            if (s->m_BeepPos >= 0) {
                const int rate = s->m_ActiveAudioConfig.sampleRate > 0 ? s->m_ActiveAudioConfig.sampleRate : 48000;
                const int ch = s->m_ActiveAudioConfig.channelCount;
                const int on = rate * 150 / 1000, gap = 0, ramp = rate * 5 / 1000;
                const int total = on;
                const bool isFloat = s->m_AudioRenderer->getAudioBufferFormat() == IAudioRenderer::AudioFormat::Float32NE;
                for (int i = 0; i < samplesDecoded && s->m_BeepPos < total; ++i, ++s->m_BeepPos) {
                    const int p = s->m_BeepPos;
                    const int k = p < on ? p : (p >= on + gap ? p - on - gap : -1);
                    if (k < 0) {
                        continue;
                    }
                    float env = 1.0f;
                    if (k < ramp) {
                        env = static_cast<float>(k) / ramp;
                    }
                    else if (k > on - ramp) {
                        env = static_cast<float>(on - k) / ramp;
                    }
                    const float v = 0.25f * env * std::sin(2.0f * 3.14159265f * 880.0f * static_cast<float>(k) / rate);
                    for (int c = 0; c < ch; ++c) {
                        if (isFloat) {
                            float& x = static_cast<float*>(buffer)[i * ch + c];
                            x = std::fmax(-1.0f, std::fmin(1.0f, x + v));
                        }
                        else {
                            short& x = static_cast<short*>(buffer)[i * ch + c];
                            const int y = x + static_cast<int>(v * 32767.0f);
                            x = static_cast<short>(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
                        }
                    }
                }
                if (s->m_BeepPos >= total) {
                    s->m_BeepPos = -1;
                }
            }
        }
        else {
            desiredBufferSize = 0;
        }

        if (!s_ActiveSession->m_AudioRenderer->submitAudio(desiredBufferSize)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Reinitializing audio renderer after failure");

            opus_multistream_decoder_destroy(s_ActiveSession->m_OpusDecoder);
            s_ActiveSession->m_OpusDecoder = nullptr;

            delete s_ActiveSession->m_AudioRenderer;
            s_ActiveSession->m_AudioRenderer = nullptr;
        }
    }

    // §LOGFIX-1212：原本每 200 個樣本（約 1 秒）就重開一次音訊裝置，失敗時每次印一行，
    // WASAPI 裝置不在時 log 被洗版（報告量到每秒約 80 次）。改成 1→5→30 秒退避；
    // 失敗原因只印一次，之後每次退避印一行。仍在音訊執行緒上同步重試：
    // 解碼／播放執行緒活著時才會走到這裡，teardown 不會同時拆掉 renderer。
    if (s_ActiveSession->m_AudioRenderer == nullptr) {
        const Uint32 now = SDL_GetTicks();
        if (s_ActiveSession->m_AudioRetryAt == 0) {
            s_ActiveSession->m_AudioRetryAt = now + AudioRetryPolicy::kFirstDelayMs;
        }
        if (SDL_TICKS_PASSED(now, s_ActiveSession->m_AudioRetryAt)) {
            // Since we're doing this inline and audio initialization takes time, we need
            // to drop samples to account for the time we've spent blocking audio rendering
            // so we return to real-time playback and don't accumulate latency.
            const Uint32 audioReinitStartTime = now;
            if (s_ActiveSession->initializeAudioRenderer()) {
                const Uint32 audioReinitStopTime = SDL_GetTicks();

                s_ActiveSession->m_AudioRetryAt = 0;
                s_ActiveSession->m_AudioRetryBackoff.reset();
                s_ActiveSession->m_DropAudioEndTime = audioReinitStopTime + (audioReinitStopTime - audioReinitStartTime);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Audio reinitialization took %d ms - starting drop window",
                            audioReinitStopTime - audioReinitStartTime);
            }
            else {
                const int delayMs = s_ActiveSession->m_AudioRetryBackoff.noteFailure();
                const int attempt = s_ActiveSession->m_AudioRetryBackoff.attempts();
                s_ActiveSession->m_AudioRetryAt = SDL_GetTicks() + static_cast<Uint32>(delayMs);
                if (s_ActiveSession->m_AudioRetryBackoff.shouldLogReason()) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-AUDIO-RETRY] audio device open failed: %s (backoff 1/5/30 s)",
                                SDL_GetError());
                }
                else {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-AUDIO-RETRY] audio device still unavailable (attempt %d), next retry in %d ms",
                                attempt, delayMs);
                }
            }
        }
    }
}
