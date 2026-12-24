/**
 * @file streaming/xr/xrloopwait.h
 * @brief §XR-LOOP-WAIT（2026-12-24）：XR 主迴圈的等待規則（純邏輯，不依賴 Qt／SDL／OpenXR）。
 *
 * SDL 的 offscreen／dummy video driver 沒有平台事件等待，SDL_WaitEventTimeout() 會退成每 1 ms 醒一次輪詢；
 * 開發機量到待機約 1.4% 單核心（頭盔 VR／PCVR 無頭時用 offscreen driver，音訊與解碼都閒著）。這兩個 driver
 * 的事件都經 SDL_PushEvent 進來（XR frame thread、控制器讀取執行緒、連線回呼），所以主迴圈可以改用自己的
 * 條件變數等：SDL event watch 在事件放進佇列後叫醒，最久等到「最近的期限」或等待上限，一定有上限。
 */
#pragma once

#include <cstdint>
#include <cstring>

namespace xrloopwait {

// 沒有平台事件等待、SDL_WaitEventTimeout 會自己 1 ms 輪詢的 driver：主迴圈改用自己的等待
inline bool useOwnWait(const char* videoDriver)
{
    return videoDriver != nullptr &&
           (std::strcmp(videoDriver, "offscreen") == 0 || std::strcmp(videoDriver, "dummy") == 0);
}

struct Deadline {
    bool set = false;
    uint32_t atMs = 0;
};

inline Deadline at(uint32_t atMs)
{
    Deadline d;
    d.set = true;
    d.atMs = atMs;
    return d;
}

// 最近的期限換成這次要等多久（毫秒），夾在 0..capMs。沒有期限或全部在 cap 之後回 capMs；
// 已經到期回 0（不要再睡）。SDL_GetTicks 是 32 位元、約 49.7 天繞回一次，用 int32 差值判斷先後
// （期限在 24.8 天內有效，與 SDL_TICKS_PASSED 同一套寫法）。
inline uint32_t waitMs(uint32_t nowMs, const Deadline* deadlines, int count, uint32_t capMs)
{
    if (capMs == 0) {
        return 0;
    }
    uint32_t best = capMs;
    for (int i = 0; i < count; ++i) {
        if (deadlines[i].set == false) {
            continue;
        }
        const int32_t delta = static_cast<int32_t>(deadlines[i].atMs - nowMs);
        if (delta <= 0) {
            return 0;
        }
        const uint32_t ms = static_cast<uint32_t>(delta);
        if (ms < best) {
            best = ms;
        }
    }
    return best;
}

} // namespace xrloopwait
