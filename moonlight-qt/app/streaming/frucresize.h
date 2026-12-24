// VipleStream §REVIEW-1224 P6-8：D3D11 主機協力補幀的貼圖要多大、什麼時候跟著視窗放大（純邏輯）。
// 不依賴 Qt／SDL／D3D，單元測試在 moonlight-qt/tests/fruc_resize。
// (std::min)／(std::max) 的括號是為了避開 windows.h 的巨集。
#pragma once

#include <algorithm>
#include <cstdint>

namespace FrucResize {

struct Size {
    int w = 0;
    int h = 0;
    bool operator==(const Size& o) const { return w == o.w && h == o.h; }
    bool operator!=(const Size& o) const { return !(*this == o); }
};

// 補幀貼圖的大小：串流與視窗取小的（大於串流沒有意義，大於視窗看不出來）。內顯不超過 1080p：4K 的運算會超過
// 驅動的逾時（Intel UHD 630）。串流尺寸不明時用視窗的。
inline Size wanted(Size stream, Size window, bool integratedGpu)
{
    Size s;
    s.w = (std::min)(stream.w > 0 ? stream.w : window.w, window.w);
    s.h = (std::min)(stream.h > 0 ? stream.h : window.h, window.h);
    if (integratedGpu && (s.w > 1920 || s.h > 1080)) {
        s = {1920, 1080};
    }
    return s;
}

// 視窗開場後才放大時（最大化、切全螢幕、拖到大螢幕），補幀貼圖停在開場的小尺寸，畫面會一直糊著。
// 每張畫面問一次：視窗的尺寸變大、而且 kStableMs 沒有再變，才要重建（拖拉邊框時尺寸一直變，不要每張都重建）。
// 縮小不重建：大的貼圖縮著顯示沒有壞處，省下的記憶體不值得再停一次。兩軸各自只增不減。
class Grower {
public:
    static constexpr double kStableMs = 250.0;

    // tex＝目前的貼圖，want＝wanted()。回 true＝現在就重建成 next。
    bool observe(Size tex, Size want, double nowMs, Size& next)
    {
        const Size target = {(std::max)(tex.w, want.w), (std::max)(tex.h, want.h)};
        if (target == tex || area(target) >= m_FailedArea) {
            m_Pending = {};
            return false;
        }
        if (want != m_Pending || nowMs < m_SinceMs) {
            m_Pending = want;
            m_SinceMs = nowMs;
            return false;
        }
        if (nowMs - m_SinceMs < kStableMs) {
            return false;
        }
        m_Pending = {};
        next = target;
        return true;
    }

    // 這個大小建不起來（顯示記憶體不夠）：繼續用舊的，同樣大或更大的不再試，不要每張都失敗一次
    void failed(Size target) { m_FailedArea = (std::min)(m_FailedArea, area(target)); }

private:
    static int64_t area(Size s) { return static_cast<int64_t>(s.w) * s.h; }

    Size m_Pending;
    double m_SinceMs = 0.0;
    int64_t m_FailedArea = INT64_MAX;
};

}  // namespace FrucResize
