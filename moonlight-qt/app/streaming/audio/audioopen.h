// §AUDIO-OPEN-TIME：音訊輸出裝置開啟耗時的純格式化（2026-12-24）。
// 不依賴 Qt／SDL／網路，也不接收裝置名稱；單元測試在 moonlight-qt/tests/audio_open_log。
#pragma once

#include <cstdint>
#include <cstdio>

namespace audioopen {

inline const char* contextName(bool headset)
{
    return headset ? "headset" : "desktop";
}

inline int formatLine(char* buf, size_t size, bool headset, bool ok, uint64_t tookMs,
                      uint64_t startMs, uint64_t endMs, uint64_t probeMs)
{
    if (buf == nullptr || size == 0) {
        return 0;
    }
    return std::snprintf(buf, size,
                         "[VIPLE-AUDIO-OPEN] audio output open ok=%d context=%s tookMs=%llu "
                         "(startMs=%llu endMs=%llu probeMs=%llu)",
                         ok ? 1 : 0, contextName(headset), static_cast<unsigned long long>(tookMs),
                         static_cast<unsigned long long>(startMs), static_cast<unsigned long long>(endMs),
                         static_cast<unsigned long long>(probeMs));
}

}  // namespace audioopen
