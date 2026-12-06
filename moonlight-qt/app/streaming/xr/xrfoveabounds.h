/**
 * @file streaming/xr/xrfoveabounds.h
 * @brief §VR-FOVEA-BOUNDS／§VR-FOVEA-FOCUS：注視點那兩個 quad 什麼時候不疊，抽成純邏輯（不依賴 OpenXR／Qt），
 *        可以單獨編譯測試（tests/xr_fovea_bounds/）。
 *
 * ---- 背景（2026-12-07，12-06 配戴紀錄）----
 * 頭盔的系統顯示外界景物（SteamVR 的 room view／透視）或系統畫面時，換掉的只有 projection 那一層；client 疊在最上面的
 * 注視點 quad 不會跟著換，畫面變成「中間是遊戲、周邊是現實」。
 *
 * 1. 遊玩範圍的矩形（xrGetReferenceSpaceBoundsRect(STAGE)）：Frame 現在的 universe 是 cv driver 建的
 *    「default floor height without bounds」（vrserver 的追蹤統計 CurChaperoneBoundsArea=0），runtime 仍回 XR_SUCCESS、
 *    1.00 x 1.00 m——這是沒有邊界時的預設值，不是使用者畫的邊界。12-06 三場拿它判斷：頭「走出」這個矩形 59 次，
 *    其中只有 6 次在透視開始的 ±2 秒內；同一段時間透視出現 12 次，一半沒有對應。所以剛好 1.00 x 1.00 時不拿來判斷
 *    （RectKind::Placeholder）；其他合理的矩形（使用者真的畫了邊界）照舊用。
 * 2. session 不是 FOCUSED（VISIBLE＝系統畫面蓋在上面）：不疊。這一條可靠但只涵蓋系統畫面，涵蓋不了「走出邊界的透視」
 *    ——那時 SteamVR 不改 session 狀態（12-06 23:39～23:40 的七次透視期間都是 FOCUSED），頭盔 runtime 也沒有回報
 *    邊界或透視狀態的 OpenXR 擴充或事件。
 * 3. HeadTrack：每秒記一次頭的水平範圍（STAGE），配戴驗測時拿來對 SteamVR 合成器 log 的透視時刻，找出它實際的觸發位置。
 */
#pragma once

#include <cmath>
#include <cstdint>

namespace xrfoveabounds {

enum class RectKind : uint8_t {
    None = 0,         // 沒有 STAGE、查詢失敗、或矩形太小／不是有限值：不判斷
    Placeholder = 1,  // 剛好 1.00 x 1.00 m：runtime 在沒有邊界時的預設值，不判斷
    Usable = 2,       // 使用者畫的邊界：頭走出去就不疊
};

// 1.00 x 1.00 m、誤差 5 mm 以內算預設值（真的畫出剛好 1 m 見方的邊界幾乎不可能；SteamVR 房間設定最小也比這大）
constexpr float kPlaceholderSideM = 1.0f;
constexpr float kPlaceholderTolM = 0.005f;
constexpr float kMinSideM = 0.2f;
constexpr float kMaxSideM = 50.0f;

inline const char* rectKindName(RectKind k)
{
    switch (k) {
    case RectKind::Placeholder:
        return "placeholder";
    case RectKind::Usable:
        return "usable";
    default:
        return "none";
    }
}

// queried＝xrGetReferenceSpaceBoundsRect 回了 XR_SUCCESS
inline RectKind classifyRect(bool queried, float w, float h)
{
    if (!queried || !std::isfinite(w) || !std::isfinite(h) || !(w > kMinSideM) || !(h > kMinSideM) || w > kMaxSideM ||
        h > kMaxSideM) {
        return RectKind::None;
    }
    if (std::fabs(w - kPlaceholderSideM) <= kPlaceholderTolM && std::fabs(h - kPlaceholderSideM) <= kPlaceholderTolM) {
        return RectKind::Placeholder;
    }
    return RectKind::Usable;
}

// STAGE 的原點是範圍中心、y 朝上；矩形是 x 方向 w、z 方向 h
inline bool outsideRect(float hx, float hz, float w, float h)
{
    if (!(w > 0.0f) || !(h > 0.0f) || !std::isfinite(hx) || !std::isfinite(hz)) {
        return false;
    }
    return std::fabs(hx) > 0.5f * w || std::fabs(hz) > 0.5f * h;
}

// 這一格要不要疊注視點那兩個 quad
inline bool insetQuadsAllowed(bool hasInset, bool sessionFocused, bool headOutsideUsableRect)
{
    return hasInset && sessionFocused && !headOutsideUsableRect;
}

// 每 kWindowNs 一筆：這段時間頭的水平範圍（STAGE，公尺）。add 回 true＝這一段滿了，呼叫端印出後 reset
struct HeadTrack {
    static constexpr int64_t kWindowNs = 1000000000ll;
    int64_t startNs = 0;
    int n = 0;
    float minX = 0.0f, maxX = 0.0f, minZ = 0.0f, maxZ = 0.0f;

    void reset() { n = 0; }

    bool add(float x, float z, int64_t nowNs)
    {
        if (!std::isfinite(x) || !std::isfinite(z)) {
            return false;
        }
        if (n > 0 && (nowNs < startNs || nowNs - startNs > 10 * kWindowNs)) {
            n = 0;  // 時間倒退或中斷很久（暫停、沒有影像）：重新起算，不印一段跨很久的範圍
        }
        if (n == 0) {
            startNs = nowNs;
            minX = maxX = x;
            minZ = maxZ = z;
        }
        else {
            minX = std::fmin(minX, x);
            maxX = std::fmax(maxX, x);
            minZ = std::fmin(minZ, z);
            maxZ = std::fmax(maxZ, z);
        }
        n++;
        return nowNs - startNs >= kWindowNs;
    }

    // 這一段離 STAGE 原點最遠的水平距離（四個角取最大；只拿來標示，不做判斷）
    float maxRadius() const
    {
        const float ax = std::fmax(std::fabs(minX), std::fabs(maxX));
        const float az = std::fmax(std::fabs(minZ), std::fabs(maxZ));
        return std::sqrt(ax * ax + az * az);
    }
};

}  // namespace xrfoveabounds
