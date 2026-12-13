#pragma once

// §REVIEW-1213 H26：頭部姿態能不能送給 host。純邏輯（不依賴 OpenXR 標頭），單元測試在 tests/review_1213_d。
//
// OpenXR 在 POSITION_VALID 沒設時不保證 pose.position 的內容（頭盔拿下、暫時失去追蹤時常見全零）。
// 原本只有 Android（Quest）擋，Frame／SteamVR 的姿態只看 ORIENTATION_VALID，摘下頭盔時遊戲鏡頭會跳到原點或地板。

#include <cmath>

namespace XrPoseGuard {

// orientationValid／positionValid：locationFlags 的 ORIENTATION_VALID_BIT／POSITION_VALID_BIT
inline bool hmdPoseUsable(bool orientationValid, bool positionValid, const float pos[3], const float rot[4])
{
    if (!orientationValid || !positionValid) {
        return false;
    }
    bool allZero = true;
    for (int i = 0; i < 3; i++) {
        if (!std::isfinite(pos[i])) {
            return false;
        }
        allZero = allZero && pos[i] == 0.0f;
    }
    float norm2 = 0.0f;
    for (int i = 0; i < 4; i++) {
        if (!std::isfinite(rot[i])) {
            return false;
        }
        allZero = allZero && rot[i] == 0.0f;
        norm2 += rot[i] * rot[i];
    }
    // 位置與旋轉全零＝runtime 給的空姿態；四元數長度為 0 也不是合法的旋轉
    if (allZero || norm2 < 1e-6f) {
        return false;
    }
    return true;
}

}  // namespace XrPoseGuard
