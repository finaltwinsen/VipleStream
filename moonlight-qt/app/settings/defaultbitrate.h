#pragma once

// 平面串流的預設碼率。純邏輯，不依賴 Qt；數值由 tests/fruc_backend_migrate 鎖住——設定檔裡存的碼率要跟這裡算出來的
// 完全一樣，才認得出「這是預設值、不是使用者自己設的」（StreamingPreferences::bitrateLooksDefault）。

#include <cmath>

#include "../streaming/frucsrvtriple.h"

namespace DefaultBitrate {

// hostFps：主機實際送的幀率。interpolated：每張來源要撐兩張以上的畫面（補幀），多給 15% 讓來源乾淨一點。
inline int forHostFps(int width, int height, int hostFps, bool yuv444, bool interpolated)
{
    // Don't scale bitrate linearly beyond 60 FPS. It's definitely not a linear
    // bitrate increase for frame rate once we get to values that high.
    const float frameRateFactor =
        (hostFps <= 60 ? static_cast<float>(hostFps) : std::sqrt(hostFps / 60.f) * 60.f) / 30.f;

    // TODO: Collect some empirical data to see if these defaults make sense.
    // We're just using the values that the Shield used, as we have for years.
    static const struct ResTable {
        int pixels;
        int factor;
    } resTable[] {
        { 640 * 360, 1 },
        { 854 * 480, 2 },
        { 1280 * 720, 5 },
        { 1920 * 1080, 10 },
        { 2560 * 1440, 20 },
        { 3840 * 2160, 40 },
        { -1, -1 },
    };

    // Calculate the resolution factor by linear interpolation of the resolution table
    float resolutionFactor;
    // §REVIEW-1111：很大的解析度相乘會溢位成負數、落到最低一檔；夾在表的範圍以上就會用最後一檔
    const long long pixels64 = static_cast<long long>(width) * height;
    const int pixels = pixels64 > 0x7fffffffLL ? 0x7fffffff : (pixels64 < 0 ? 0 : static_cast<int>(pixels64));
    for (int i = 0;; i++) {
        if (pixels == resTable[i].pixels) {
            // We can bail immediately for exact matches
            resolutionFactor = static_cast<float>(resTable[i].factor);
            break;
        }
        else if (pixels < resTable[i].pixels) {
            if (i == 0) {
                // Never go below the lowest resolution entry
                resolutionFactor = static_cast<float>(resTable[i].factor);
            }
            else {
                // Interpolate between the entry greater than the chosen resolution (i) and the entry less than the chosen resolution (i-1)
                resolutionFactor = (static_cast<float>(pixels - resTable[i-1].pixels) / (resTable[i].pixels - resTable[i-1].pixels)) *
                                   (resTable[i].factor - resTable[i-1].factor) + resTable[i-1].factor;
            }
            break;
        }
        else if (resTable[i].pixels == -1) {
            // Never go above the highest resolution entry
            resolutionFactor = static_cast<float>(resTable[i-1].factor);
            break;
        }
    }

    if (yuv444) {
        // This is rough estimation based on the fact that 4:4:4 doubles the amount of raw YUV data compared to 4:2:0
        resolutionFactor *= 2;
    }

    const float headroom = interpolated ? 1.15f : 1.0f;
    const int mbps = static_cast<int>(resolutionFactor * frameRateFactor * headroom + 0.5f);

    // §REVIEW-1111（第二輪）：fps 傳 0 或 1 時算出來會是 0；最少 500 kbps（滑桿的下限）
    return mbps * 1000 > 500 ? mbps * 1000 : 500;
}

// fps：使用者設定的畫面幀率。補幀開著時主機只送 1/2；三倍而且 1/3 不低於 30 fps 時送 1/3。
inline int forSettings(int width, int height, int fps, bool yuv444, bool interpolation, bool triple)
{
    const int hostFps = interpolation ? FrucSrvTriple::effectiveBitrateFps(fps, triple) : fps;
    return forHostFps(width, height, hostFps, yuv444, interpolation);
}

} // namespace DefaultBitrate
