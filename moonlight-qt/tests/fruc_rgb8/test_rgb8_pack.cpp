// §RGB8-PACK 單元測試（srvwarp_layout.h）：補幀鏈 GPU 暫存緩衝的 CPU 打包／拆包，
// 驗來回誤差、邊界值、飽和與通道排列。不需要 Qt、SDL、GPU。
#include "../fruc_rules/check.h"
#include "srvwarp_layout.h"

#include <cmath>
#include <limits>

using namespace FrucRgb8;

static bool near(float a, float b, float eps)
{
    return std::fabs(a - b) <= eps;
}

int main()
{
    // 通道排列與 alpha：R 在最低位元組，A 固定 0xFF。
    CHECK(pack(0.0f, 0.0f, 0.0f) == 0xFF000000u);
    CHECK(pack(1.0f, 1.0f, 1.0f) == 0xFFFFFFFFu);
    CHECK(pack(1.0f, 0.0f, 0.0f) == 0xFF0000FFu);
    CHECK(pack(0.0f, 1.0f, 0.0f) == 0xFF00FF00u);
    CHECK(pack(0.0f, 0.0f, 1.0f) == 0xFFFF0000u);
    CHECK(pack(0.25f, 0.5f, 0.75f) == (0xFF000000u | (64u << 0) | (128u << 8) | (191u << 16)));

    // 邊界與壞值：負值、超過 1 飽和，NaN 當 0，Infinity 飽和。
    CHECK(quantize(-1.0f) == 0u);
    CHECK(quantize(0.0f) == 0u);
    CHECK(quantize(1.0f) == 255u);
    CHECK(quantize(2.0f) == 255u);
    CHECK(quantize(std::numeric_limits<float>::infinity()) == 255u);
    CHECK(quantize(-std::numeric_limits<float>::infinity()) == 0u);
    CHECK(quantize(std::numeric_limits<float>::quiet_NaN()) == 0u);
    float r = 9.0f, g = 9.0f, b = 9.0f;
    unpack(pack(-0.5f, 1.5f, std::numeric_limits<float>::quiet_NaN()), r, g, b);
    CHECK(r == 0.0f && g == 1.0f && b == 0.0f);

    // 每個 8-bit 值都要精確地打包回同一個位元組，拆包後誤差不超過 1e-6。
    bool allExact = true;
    bool allNear = true;
    for (int v = 0; v <= 255; ++v) {
        const float f = (float)v / 255.0f;
        const uint32_t p = pack(f, 1.0f - f, f);
        if (((p >> 0) & 0xFFu) != (uint32_t)v || ((p >> 16) & 0xFFu) != (uint32_t)v ||
            ((p >> 8) & 0xFFu) != (uint32_t)(255 - v)) {
            allExact = false;
        }
        unpack(p, r, g, b);
        const float wantG = (float)(255 - v) / 255.0f;
        if (!near(r, f, 1e-6f) || !near(g, wantG, 1e-6f) || !near(b, f, 1e-6f)) {
            allNear = false;
        }
    }
    CHECK(allExact);
    CHECK(allNear);

    // 任意浮點的值域：來回誤差最多半個 8-bit 階（0.5/255）。
    bool withinHalfStep = true;
    for (int i = 0; i <= 1000; ++i) {
        const float v = (float)i / 1000.0f;
        unpack(pack(v, v, v), r, g, b);
        const float err = 0.5f / 255.0f + 1e-6f;
        if (!near(r, v, err) || !near(g, v, err) || !near(b, v, err)) {
            withinHalfStep = false;
        }
    }
    CHECK(withinHalfStep);

    return report("fruc_rgb8");
}
