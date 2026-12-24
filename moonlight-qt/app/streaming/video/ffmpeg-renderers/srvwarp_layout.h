// VipleStream §FLAT-FRUC-SRV：主機協力補幀的 warp shader 參數換算。純邏輯，D3D11（srvfruc.cpp／d3d11va.cpp）與
// Vulkan（vkfruc.cpp）共用（單元測試 moonlight-qt/tests/fruc_rules）。
#pragma once

#include <cmath>
#include <cstdint>

namespace SrvWarp {

// shader 的 mode（d3d11_srvfruc_warp.hlsl 與 vkfruc.cpp 的 kVkFrucSrvWarpShaderGlsl 用同一組值）
constexpr uint32_t kModeInterp = 0;          // 內插：上一張與這一張之間
constexpr uint32_t kModeExtrap = 1;          // 外推：這一張往前推半格
constexpr uint32_t kModeRepeatPrevious = 2;  // 重複上一張
constexpr uint32_t kModeRepeatCurrent = 3;   // 重複這一張

// §FLAT-FRUC-SRV-AUTO：向量信心不足時要重複哪一張，看顯示順序：
//   內插：補幀 → 真幀 N。補幀之前顯示的是真幀 N-1，重複 N-1 等於停一格。
//   外推（低延遲）：真幀 N → 補幀。這時重複 N-1 畫面會倒退一張，下一個真幀 N+1 再跳兩張，要重複 N。
constexpr uint32_t repeatMode(bool extrapolate)
{
    return extrapolate ? kModeRepeatCurrent : kModeRepeatPrevious;
}

// 以補幀貼圖的像素為單位，y 往下
struct Rect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float width() const { return right - left; }
    float height() const { return bottom - top; }
};

// §FRUC-VIDEO-RECT：影片在補幀貼圖上的範圍。視窗比例跟串流不同時（16:10 螢幕、任意大小的視窗），影片等比置中畫進
// 補幀貼圖，上下或左右是黑邊；向量只涵蓋影片，縮放與網格原點都要以這個範圍為準，不是整張貼圖。
// ndc*：畫影片的頂點緩衝用的範圍（左下角＋寬高，D3D 的 NDC，y 往上）。直接由實際畫的範圍換算，兩邊不會不一致。
inline Rect videoRectFromNdc(float ndcX, float ndcY, float ndcW, float ndcH, int texW, int texH)
{
    Rect r;
    r.left = (ndcX + 1.0f) * 0.5f * (float)texW;
    r.right = (ndcX + ndcW + 1.0f) * 0.5f * (float)texW;
    r.top = (1.0f - (ndcY + ndcH)) * 0.5f * (float)texH;
    r.bottom = (1.0f - ndcY) * 0.5f * (float)texH;
    // 範圍不合理（視窗極小等）就當成整張都是影片，跟沒有黑邊時一樣
    if (!(r.width() >= 1.0f) || !(r.height() >= 1.0f)) {
        r.left = r.top = 0.0f;
        r.right = (float)texW;
        r.bottom = (float)texH;
    }
    return r;
}

// 影片蓋到的第一個與最後一個像素的中心。超出這個範圍就是黑邊，取樣點夾在裡面才不會把黑邊混進畫面。
struct Bounds {
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
};

namespace detail {
// 邊緣剛好壓在像素中心附近時，GPU 會不會畫到那一排要看它的次像素捨入（D3D11 是 1/256）。差這麼近就當成沒畫到：
// 多算一排會把黑邊混進畫面，少算一排只是那一排照抄這一張。
constexpr float kSubpixelSlack = 1.0f / 128.0f;

// 光柵化規則：像素中心落在 [lo, hi) 才會被畫到
inline void coveredCenters(float lo, float hi, int size, float& first, float& last)
{
    first = std::fmax(std::ceil(lo - 0.5f + kSubpixelSlack), 0.0f) + 0.5f;
    last = std::fmin(std::ceil(hi - 0.5f - kSubpixelSlack), (float)size) - 0.5f;
    if (last < first) {
        last = first;
    }
}
} // namespace detail

inline Bounds sampleBounds(const Rect& r, int texW, int texH)
{
    Bounds b;
    detail::coveredCenters(r.left, r.right, texW, b.minX, b.maxX);
    detail::coveredCenters(r.top, r.bottom, texH, b.minY, b.maxY);
    return b;
}

// 影片有沒有蓋滿整張貼圖
inline bool hasBars(const Bounds& b, int texW, int texH)
{
    return b.minX > 0.5f || b.minY > 0.5f || b.maxX < (float)texW - 0.5f || b.maxY < (float)texH - 0.5f;
}

// 向量是主機擷取解析度（srcW×srcH）的像素：乘上這個比例換算成補幀貼圖的像素。格寬也用同一組比例。
struct Scale {
    float x = 1.0f;
    float y = 1.0f;
};

inline Scale fieldScale(const Rect& r, int srcW, int srcH)
{
    Scale s;
    s.x = srcW > 0 ? r.width() / (float)srcW : 1.0f;
    s.y = srcH > 0 ? r.height() / (float)srcH : 1.0f;
    return s;
}

} // namespace SrvWarp
// §RGB8-PACK：補幀鏈 RGB 暫存緩衝的 8-bit SDR 整數打包。每個像素一個 uint32：
// R | G<<8 | B<<16 | A<<24（alpha 固定 1），和 app/shaders/vkfruc 的 shader 一致。
namespace FrucRgb8 {
constexpr uint32_t kAlphaBits = 0xFF000000u;

// 和 shader 的 clamp(v, 0, 1)*255 + 0.5 取整相同；負值與 NaN 當 0。
inline uint32_t quantize(float v)
{
    if (!(v > 0.0f)) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 255u;
    }
    return (uint32_t)(v * 255.0f + 0.5f);
}

inline uint32_t pack(float r, float g, float b)
{
    return quantize(r) | (quantize(g) << 8) | (quantize(b) << 16) | kAlphaBits;
}

inline void unpack(uint32_t packed, float& r, float& g, float& b)
{
    r = (float)(packed & 0xFFu) * (1.0f / 255.0f);
    g = (float)((packed >> 8) & 0xFFu) * (1.0f / 255.0f);
    b = (float)((packed >> 16) & 0xFFu) * (1.0f / 255.0f);
}

}  // namespace FrucRgb8
