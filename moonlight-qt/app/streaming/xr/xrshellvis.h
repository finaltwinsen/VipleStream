/**
 * @file streaming/xr/xrshellvis.h
 * @brief §VR-SHELL-VIS（2026-12-18）：頭盔 VR 介面「現在有沒有人看得到」。純邏輯（不依賴 OpenXR／Qt），XrContext 的
 *        frame thread 每格餵一次，變了才經回呼告訴 XrShell（GUI 執行緒）停止／恢復重畫；離線測試在 tests/xr_display_rules/。
 *
 * ---- 背景 ----
 * XrShell 早就有「看不到就不畫」的閘（§PERF-1113 的 renderBlocked／setXrSessionState），但 XrContext 從來沒有把狀態傳出去，
 * 介面上有動畫時（轉圈、捲動）不管頭盔取下、系統畫面蓋著、還是轉頭背對面板，都照樣每秒最多 30 張完整重畫＋讀回 4 MB。
 *
 * 看不到＝下面任一條持續 kHideHoldNs（1 秒；開場與狀態切換時零星的幾格不算，同 §PERF-1113 的影像閒置）：
 *   - runtime 說這一格不必畫（shouldRender＝false），或 session 不是 VISIBLE／FOCUSED；
 *   - 面板整個在視野外：面板中心離視線的角度扣掉面板對角線的半張角，比視野對角線的半張角還多 kHideMarginDeg。
 * 看得到：上面兩條都不成立的那一格立刻恢復（不等）。視野的判斷有遲滯：回到「比視野多 kShowMarginDeg 以內」就算看得到，
 * 比停的門檻早 10°——轉頭轉回來時，面板還沒進視野就已經開始重畫（頭轉 300°/s 時 20° 約 66 ms，夠畫一張再上傳）。
 * 介面在看不到的期間變了：XrShell 記下有略過（m_SkippedWhileHidden），恢復的那一刻補畫一張最新的，所以回來一定是新的。
 *
 * session 第一次到 VISIBLE 之前不判斷（開場本來就還沒顯示；那時回報「看不到」只會讓第一張面板晚出來）。
 * focused（session 是 FOCUSED）一併回報，給 VrShell.qml 在長時間不在前景時停主機輪詢（那邊自己有 60 秒的等待）。
 */
#pragma once

#include <cmath>
#include <cstdint>

namespace xrshellvis {

constexpr float kRadToDeg = 57.29577951f;

// 方向 a 與 b 的夾角（度）。任一個是零向量或不是有限值時回 -1（＝不知道）
inline float angleDeg(float ax, float ay, float az, float bx, float by, float bz)
{
    const float la = std::sqrt(ax * ax + ay * ay + az * az);
    const float lb = std::sqrt(bx * bx + by * by + bz * bz);
    if (!std::isfinite(la) || !std::isfinite(lb) || la < 1e-6f || lb < 1e-6f) {
        return -1.0f;
    }
    float c = (ax * bx + ay * by + az * bz) / (la * lb);
    c = c > 1.0f ? 1.0f : (c < -1.0f ? -1.0f : c);
    return std::acos(c) * kRadToDeg;
}

// 單位四元數 (x, y, z, w) 把 -Z（OpenXR 的視線方向）轉過去之後的方向
inline void forwardOf(float qx, float qy, float qz, float qw, float* fx, float* fy, float* fz)
{
    // v' = v + 2w(q×v) + 2q×(q×v)，v＝(0, 0, -1)
    const float tx = 2.0f * (-qy);  // 2·(q×v)：q×(0,0,-1)＝(-qy, qx, 0)
    const float ty = 2.0f * qx;
    const float tz = 0.0f;
    *fx = 0.0f + qw * tx + (qy * tz - qz * ty);
    *fy = 0.0f + qw * ty + (qz * tx - qx * tz);
    *fz = -1.0f + qw * tz + (qx * ty - qy * tx);
}

// 寬 w、高 h 的面板離眼睛 dist 公尺時，對角線的半張角（度）。dist 不合理時回 90（＝當作佔滿，不會判成在視野外）
inline float panelHalfDeg(float w, float h, float dist)
{
    if (!std::isfinite(w) || !std::isfinite(h) || !std::isfinite(dist) || !(dist > 1e-3f)) {
        return 90.0f;
    }
    return std::atan(std::sqrt(0.25f * w * w + 0.25f * h * h) / dist) * kRadToDeg;
}

// 一隻眼的視野（XrFovf 的四個角度，弧度）對角線的半張角（度）：取左右、上下各自較大的那一邊。視角還沒有值時回 fallbackDeg
inline float viewHalfDeg(float angleLeft, float angleRight, float angleUp, float angleDown, float fallbackDeg = 60.0f)
{
    const float h = std::fmax(std::fabs(angleLeft), std::fabs(angleRight));
    const float v = std::fmax(std::fabs(angleUp), std::fabs(angleDown));
    if (!std::isfinite(h) || !std::isfinite(v) || h < 1e-3f || v < 1e-3f || h >= 1.55f || v >= 1.55f) {
        return fallbackDeg;
    }
    return std::atan(std::sqrt(std::tan(h) * std::tan(h) + std::tan(v) * std::tan(v))) * kRadToDeg;
}

enum class Why : uint8_t { Visible = 0, NotRendered = 1, OutOfView = 2 };

inline const char* whyName(Why w)
{
    switch (w) {
    case Why::Visible: return "visible";
    case Why::NotRendered: return "runtime-not-rendering";
    case Why::OutOfView: return "panel-out-of-view";
    }
    return "?";
}

class Gate {
public:
    static constexpr uint64_t kHideHoldNs = 1000000000ull;
    static constexpr float kHideMarginDeg = 30.0f;
    static constexpr float kShowMarginDeg = 20.0f;

    struct In {
        bool shouldRender = true;    // 這一格 runtime 要不要我們畫
        bool sessionVisible = true;  // session 是 VISIBLE 或 FOCUSED
        bool focused = true;         // session 是 FOCUSED
        bool haveAngle = false;      // 下面三個角度這一格有沒有量到（姿態無效、面板還沒擺好時 false：視野那一條維持上一格的判斷）
        float offAxisDeg = 0.0f;     // 面板中心離視線多少度
        float panelHalfDeg = 0.0f;   // 面板對角線的半張角
        float viewHalfDeg = 60.0f;   // 視野對角線的半張角
    };

    // 每格呼叫一次。回傳 true＝visible() 或 focused() 變了（呼叫端照新值通知一次）
    bool update(const In& in, uint64_t nowNs)
    {
        const bool rendered = in.shouldRender && in.sessionVisible;
        if (!m_Started) {
            if (!rendered) {
                return false;  // 還沒顯示過：不判斷，維持預設的「看得到、在前景」
            }
            m_Started = true;
        }
        if (in.haveAngle && std::isfinite(in.offAxisDeg)) {
            const float outBy = in.offAxisDeg - in.panelHalfDeg - in.viewHalfDeg;
            if (m_OutOfView && outBy < kShowMarginDeg) {
                m_OutOfView = false;
            }
            else if (!m_OutOfView && outBy > kHideMarginDeg) {
                m_OutOfView = true;
            }
        }
        const Why cand = !rendered ? Why::NotRendered : (m_OutOfView ? Why::OutOfView : Why::Visible);
        bool changed = false;
        if (cand == Why::Visible) {
            m_HiddenSinceNs = 0;
            m_HaveHiddenSince = false;
            if (!m_Visible) {
                m_Visible = true;
                m_Why = Why::Visible;
                changed = true;
            }
        }
        else {
            if (!m_HaveHiddenSince || nowNs < m_HiddenSinceNs) {
                m_HaveHiddenSince = true;
                m_HiddenSinceNs = nowNs;
            }
            if (m_Visible && nowNs - m_HiddenSinceNs >= kHideHoldNs) {
                m_Visible = false;
                m_Why = cand;
                m_Hides++;
                changed = true;
            }
        }
        if (in.focused != m_Focused) {
            m_Focused = in.focused;
            changed = true;
        }
        return changed;
    }

    bool visible() const { return m_Visible; }
    bool focused() const { return m_Focused; }
    // 最近一次變成看不到的原因（看得到時是 Visible）
    Why why() const { return m_Why; }
    uint32_t hides() const { return m_Hides; }

private:
    bool m_Started = false;
    bool m_Visible = true;
    bool m_Focused = true;
    bool m_OutOfView = false;
    bool m_HaveHiddenSince = false;
    uint64_t m_HiddenSinceNs = 0;
    Why m_Why = Why::Visible;
    uint32_t m_Hides = 0;
};

}  // namespace xrshellvis
