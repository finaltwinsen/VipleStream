/**
 * @file streaming/xr/xrloopwait.h
 * @brief §XR-LOOP-WAIT（2026-12-24）：XR 主迴圈的等待規則（純邏輯，不依賴 Qt／SDL／OpenXR）。
 *
 * SDL 的 offscreen／dummy video driver 沒有平台事件等待，SDL_WaitEventTimeout() 會退成每 1 ms 醒一次輪詢；
 * 開發機量到待機約 1.4% 單核心（頭盔 VR／PCVR 無頭時用 offscreen driver，音訊與解碼都閒著）。這兩個 driver
 * 的事件都經 SDL_PushEvent 進來（XR frame thread、控制器讀取執行緒、連線回呼），所以主迴圈可以改用自己的
 * 條件變數等：SDL event watch 叫醒，最久等到原本的等待上限。接著 SDL 手把時仍用 SDL_WaitEventTimeout（手把要靠它輪詢）。
 */
#pragma once

#include <cstring>

namespace xrloopwait {

// 沒有平台事件等待、SDL_WaitEventTimeout 會自己 1 ms 輪詢的 driver：主迴圈改用自己的等待
inline bool useOwnWait(const char* videoDriver)
{
    return videoDriver != nullptr &&
           (std::strcmp(videoDriver, "offscreen") == 0 || std::strcmp(videoDriver, "dummy") == 0);
}

} // namespace xrloopwait
