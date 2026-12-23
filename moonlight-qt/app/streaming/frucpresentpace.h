// VipleStream §REVIEW-1224 P6-1／P6-2：平面串流補幀的送出節拍（純邏輯）。
// 不依賴 Qt／SDL／D3D，單元測試在 moonlight-qt/tests/fruc_present_pace（含送出佇列的模擬）。
// (std::min)／(std::max) 的括號是為了避開 windows.h 的巨集。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace FrucPresentPace {

// P6-1：請主機照螢幕的實際速度送。補幀每張真實畫面送出 ratio 張、每張佔一次螢幕更新；螢幕實際是 179.8 Hz、主機照整數
// 90 fps 送的時候，每秒多出 0.2 張沒有更新可用，送出佇列只會變長，直到滿了、每張都多等好幾格，再由 Pacer 丟真實畫面。
// 回傳要填進 clientRefreshRateX100 的值（每秒張數 ×100）；0＝不用送：
//   - 不知道實際更新率，或螢幕本來就跟得上（佇列不會長）。
//   - 差超過 1%：主機只在 1% 以內把它當成擷取節拍（session_rules.h），代表張數與螢幕本來就不是倍數關係。
// 刻意再低一點（0.01 張／秒加萬分之一）：兩台機器的時鐘不會一樣快，要讓佇列往短的方向走。代價是每幾十秒重複一格。
inline int captureFpsX100(double displayHz, int ratio, int hostFps)
{
    if (!(displayHz > 0.0) || !(displayHz < 2000.0) || ratio < 2 || hostFps <= 0) {
        return 0;
    }
    if (displayHz / ratio >= hostFps) {
        return 0;
    }
    int v = static_cast<int>(std::floor(displayHz * 100.0 / ratio + 1e-6));
    v -= 1 + v / 10000;
    const int nominal = hostFps * 100;
    return v > 0 && (nominal - v) * 100 <= nominal ? v : 0;
}

// P6-2：螢幕更新比補幀後的張數快時（例如 240 Hz、60 張補成 120），補出來的那張只亮一格、真幀亮三格，看起來仍像原本的張數。
// 回傳「這張來源畫面的最後一張以外」每張要亮幾格（Present 的 SyncInterval），讓各張亮的時間接近一樣長。
//   presents：這張來源畫面送出幾張；cap：上限。
// 一定留半格以上的餘裕（前面幾張加最後一張至少一格，不超過主機的一格減半格更新），所以不會讓送出佇列變長。
// 內插時真幀是最後一張，會晚 (k-1)×(presents-1) 格更新，呼叫端用 cap 限制；外推時真幀最先送出，不受影響。
inline int holdRefreshes(double displayHz, double hostFps, int presents, int cap)
{
    if (!(displayHz > 0.0) || !(displayHz < 2000.0) || !(hostFps > 0.0) || presents < 2 || cap < 2) {
        return 1;
    }
    const double perFrame = displayHz / hostFps;
    int k = static_cast<int>(std::ceil(perFrame / presents - 0.5));
    k = (std::min)(k, (std::min)(cap, 4));  // DXGI 的 SyncInterval 最大 4
    while (k > 1 && k * (presents - 1) + 1 > perFrame - 0.5) {
        --k;
    }
    return (std::max)(k, 1);
}

// P6-1：送出佇列墊高時少送一張補幀，讓它退回來。
// 平常「還沒亮的張數」視窗外是 0～1、桌面合成（視窗模式）多一格是 2，所以固定門檻 2 在視窗模式會一直誤判。
// 這裡看一段時間內的最小值，門檻從 2 開始；少送之後佇列馬上又回到同樣高度（或根本沒下降），代表那是這個環境的平常值，
// 不是墊高，連續兩次就把門檻往上加一；加到 4（交換鏈只有 4 張，達不到）等於停用，回到沒有這條規則時的行為。
class QueueGuard {
public:
    static constexpr int kWindow = 30;             // 幾張來源畫面看一次
    static constexpr int kFirstThreshold = 2;
    static constexpr int kMaxThreshold = 4;
    static constexpr int kMaxPending = 8;          // 超過代表統計不可信
    static constexpr double kReboundMs = 3000.0;   // 這段時間內又墊高＝這就是平常值（真的墊高要好幾秒才多一張）
    static constexpr double kRelaxMs = 300000.0;   // 這麼久沒有少送過就把門檻放低一級，重新學（最多多少送三張）

    // 換尺寸、換螢幕、補幀重新開始：平常值可能不同，重新學
    void reset()
    {
        clearWindow();
        m_Threshold = kFirstThreshold;
        m_Rebounds = 0;
        m_HasTrigger = false;
        m_Fell = false;
    }

    // 統計不可信，或這張沒有照正常的補幀流程送：目前這一段不算
    void clearWindow()
    {
        m_Count = 0;
        m_Min = kMaxPending + 1;
    }

    // 每張來源畫面開始送之前呼叫一次。pending＝已經送出、還沒亮的張數（-1＝不知道）。
    // 回傳 true＝這一張少送一張補幀。
    bool observe(int pending, double nowMs)
    {
        if (pending < 0 || pending > kMaxPending) {
            clearWindow();
            return false;
        }
        m_Min = (std::min)(m_Min, pending);
        if (++m_Count < kWindow) {
            return false;
        }
        const int low = m_Min;
        clearWindow();
        m_LastMin = low;

        if (m_Threshold > kFirstThreshold && m_HasTrigger && nowMs - m_TriggerMs > kRelaxMs) {
            --m_Threshold;
            m_Rebounds = 0;
            m_HasTrigger = false;
        }
        if (low < m_Threshold) {
            m_Fell = true;
            return false;
        }
        if (m_HasTrigger) {
            const bool rebound = m_Fell ? nowMs - m_TriggerMs < kReboundMs : low >= m_TriggerMin;
            if (rebound) {
                if (++m_Rebounds >= 2 && m_Threshold < kMaxThreshold) {
                    ++m_Threshold;
                    m_Rebounds = 0;
                    m_TriggerMs = nowMs;
                    if (low < m_Threshold) {
                        m_Fell = true;
                        return false;
                    }
                }
            }
            else if (m_Fell) {
                m_Rebounds = 0;
            }
        }
        m_HasTrigger = true;
        m_TriggerMs = nowMs;
        m_TriggerMin = low;
        m_Fell = false;
        return true;
    }

    int threshold() const { return m_Threshold; }
    int lastMin() const { return m_LastMin; }  // 上一段的最小值；-1＝還沒有

private:
    int m_Count = 0;
    int m_Min = kMaxPending + 1;
    int m_LastMin = -1;
    int m_Threshold = kFirstThreshold;
    int m_Rebounds = 0;
    int m_TriggerMin = 0;
    double m_TriggerMs = 0.0;
    bool m_HasTrigger = false;
    bool m_Fell = false;
};

// P6-1（Linux）：從顯示卡目前輸出的模式挑出視窗所在螢幕的實際更新率。視窗系統只給整數（或 XWayland 自己算的近似值），
// 認不出是哪一個輸出，所以只在「與整數更新率差不到 1 Hz 的只有一種」時採用；兩台螢幕都接近而實際值不同時回 0（不知道）。
struct ScanoutMode {
    double hz = 0.0;
    int width = 0;
    int height = 0;
};

inline double pickScanoutHz(const ScanoutMode* modes, int count, int nominalHz, int width, int height)
{
    for (int pass = 0; pass < 2; ++pass) {  // 先不看解析度；不只一種時再用解析度分
        double found = 0.0;
        bool unique = true;
        for (int i = 0; i < count; ++i) {
            if (!(std::fabs(modes[i].hz - nominalHz) < 1.0)) {
                continue;
            }
            if (pass == 1 && (modes[i].width != width || modes[i].height != height)) {
                continue;
            }
            if (found > 0.0 && std::fabs(modes[i].hz - found) > 0.005) {
                unique = false;
            }
            found = (std::max)(found, modes[i].hz);
        }
        if (found > 0.0 && unique) {
            return found;
        }
        if (found <= 0.0) {
            return 0.0;
        }
    }
    return 0.0;
}

}  // namespace FrucPresentPace
