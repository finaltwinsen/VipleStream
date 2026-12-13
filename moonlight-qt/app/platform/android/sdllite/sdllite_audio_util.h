#pragma once

// §REVIEW-1213（SUMMARY 第四節）：sdllite_audio.cpp 的純邏輯部分抽出來，
// 讓主機端單元測試（moonlight-qt/tests/sdllite_audio/）不用帶 AAudio 就能驗。

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sdllite_audio {

// 下混只支援 5.1（FL FR FC LFE BL BR）與 7.1（再加 SL SR）。
// 原本聲道數 > 2 一律下混，3～5 聲道時 mixToStereoF32 會讀 s[2]～s[5]，
// 超出每個 frame 的範圍（最後一個 frame 讀到呼叫端緩衝區之外）。
inline bool downmixSupported(int channels)
{
    return channels == 6 || channels == 8;
}

// 5.1／7.1 下混成 2.0。channels 必須通過 downmixSupported()。
// Quest／Horizon 的共享混音器只收 2ch（logcat 的 HAS_HasMixer 會印
// "Cannot adapt source (6 ch) to mixer (2 ch)" 並把音軌踢掉），所以聲道數大於 2 時
// 直接以 2ch 開 AAudio 串流、在 sdl-lite 這一層下混。
inline void mixToStereoF32(const float* src, float* dst, size_t frames, int channels)
{
    if (!downmixSupported(channels)) {
        return;
    }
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

inline void convertS16ToF32(const int16_t* src, float* dst, size_t samples)
{
    constexpr float kScale = 1.0f / 32768.0f;
    for (size_t i = 0; i < samples; ++i) {
        dst[i] = static_cast<float>(src[i]) * kScale;
    }
}

inline void convertF32ToS16(const float* src, int16_t* dst, size_t samples)
{
    for (size_t i = 0; i < samples; ++i) {
        const float v = std::max(-1.0f, std::min(1.0f, src[i]));
        dst[i] = static_cast<int16_t>(v * 32767.0f);
    }
}

// SDL_QueueAudio 的長度只收整數個 frame。原本不轉格式的路徑直接把 len 原樣寫進
// 環形緩衝，len 不是 frame 的整數倍時，之後每一段的聲道都錯位（左右互換、雜音），
// 而且一直錯下去。多出來的尾巴丟掉（SDL 的佇列模式也是以 frame 為單位）。
inline size_t wholeFrameBytes(size_t len, int frameBytes)
{
    if (frameBytes <= 0) {
        return 0;
    }
    return len - (len % static_cast<size_t>(frameBytes));
}

// 生產者端的可寫空間。一定要用資料回呼真正讀到的位置（readPos），不可以用
// SDL_ClearQueuedAudio 設的 dropUntilPos：回呼可能在 clear 之前取了舊的讀取位置、
// 正在複製那一段，生產者若把那段當成空的覆寫，回呼就讀到新舊混雜的資料（瞬間雜音）。
// clear 之後的空間等回呼下一次跳過丟棄區段時才釋放（每個 burst 一次，幾毫秒內）。
inline uint64_t ringFreeSpace(uint64_t writePos, uint64_t readPos, uint64_t ringCap)
{
    const uint64_t used = (writePos > readPos) ? (writePos - readPos) : 0;
    return (used < ringCap) ? (ringCap - used) : 0;
}

} // namespace sdllite_audio
