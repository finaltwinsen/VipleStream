// VipleStream §FLAT-SYNTH（2026-12-27）：頭盔虛擬螢幕（平面桌面）補幀的繪製端純邏輯——主機送來的 FlatMv 向量場
// 能不能用、轉成 shader 吃的 RG16F、一個顯示格要往前推幾個向量間隔。
//
// 只用標準函式庫與 FlatMv::Field／flat_mv_wire 的常數（header-only）：可單獨編譯測試，不依賴 Qt／OpenXR／libplacebo。
#pragma once

#include "../video/flatmvstore.h"
#include "../video/flatmvwire.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace xrflat {

inline uint16_t floatToHalf(float f) noexcept
{
    // 與 vrgamemv::floatToHalf（Sunshine/src/vr/vr_mv_codec.cpp）相同：round-to-nearest-even、次正規數、Inf/NaN。
    // 這裡放一份是因為本檔要能單獨編譯（vrgamemv.cpp 還帶了環與其他實作）。
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0) {
            return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13));
        }
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<uint16_t>(sign);
        }
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        const uint32_t round_bit = 1u << (shift - 1);
        const uint32_t sticky = (mant & (round_bit - 1)) != 0 ? 1u : 0u;
        uint32_t half_mant = mant >> shift;
        if ((mant & round_bit) != 0 && (sticky != 0 || (half_mant & 1u) != 0)) {
            ++half_mant;
        }
        return static_cast<uint16_t>(sign | half_mant);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    uint32_t half_exp = static_cast<uint32_t>(exp) << 10;
    uint32_t half_mant = mant >> 13;
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (half_mant & 1u) != 0)) {
        ++half_mant;
        if (half_mant == 0x0400u) {
            half_mant = 0;
            half_exp += 0x0400u;
            if (half_exp >= 0x7C00u) {
                return static_cast<uint16_t>(sign | 0x7C00u);
            }
        }
    }
    return static_cast<uint16_t>(sign | half_exp | half_mant);
}

inline bool gridOk(const FlatMv::Field& f)
{
    if (f.gridW <= 0 || f.gridH <= 0 || f.srcW <= 0 || f.srcH <= 0 || f.cell <= 0) {
        return false;
    }
    const long long cells = static_cast<long long>(f.gridW) * static_cast<long long>(f.gridH);
    if (cells <= 0 || cells > 65536) {
        return false;
    }
    return f.xy.size() == static_cast<size_t>(cells) * 2u;
}

// 這一張能不能照向量補（回 false＝直接重複真的那一張；靜止時內容一樣，省一次 GPU）。
inline bool wantsSynth(const FlatMv::Field& f)
{
    // §FLAT-FRUC-SRV-AUTO：host_off 同時帶 k_flag_static（表示主機停止計算、沒有位元流），一樣不能用。
    const uint8_t reject = flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset |
                           flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_low_confidence;
    if ((f.flags & reject) != 0) {
        return false;
    }
    if (!gridOk(f)) {
        return false;
    }
    for (size_t i = 0; i + 1 < f.xy.size(); i += 2) {
        if ((std::isfinite(f.xy[i]) && f.xy[i] != 0.0f) ||
            (std::isfinite(f.xy[i + 1]) && f.xy[i + 1] != 0.0f)) {
            return true;
        }
    }
    return false;
}

// 轉成 RG16F（每格位移除以 srcW／srcH，整張影像的 UV；符號不變：上一張的位置 − 這一張的位置）。
// 網格覆蓋的 cell*gridW／cell*gridH 可能大於 srcW／srcH（1080/16→68 格、覆蓋 1088）：shader 直接用影像 uv 取向量貼圖，
// 所以先在 CPU 雙線性重取樣成同樣格數，讓第 i 格中心對到影像 uv (i+0.5)/gridW（座標換算同 srv_warp.comp 的 p/gridCell−0.5）。
inline void toUv(const FlatMv::Field& f, std::vector<uint16_t>& half)
{
    half.clear();
    if (!gridOk(f)) {
        return;
    }
    const int gw = f.gridW;
    const int gh = f.gridH;
    const size_t cells = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    half.resize(cells * 2u);
    const bool resample = static_cast<long long>(f.cell) * gw != f.srcW ||
                          static_cast<long long>(f.cell) * gh != f.srcH;
    const float invW = 1.0f / static_cast<float>(f.srcW);
    const float invH = 1.0f / static_cast<float>(f.srcH);
    const auto cell = [&](int x, int y, int comp) -> double {
        x = std::clamp(x, 0, gw - 1);
        y = std::clamp(y, 0, gh - 1);
        const float v = f.xy[(static_cast<size_t>(y) * gw + x) * 2u + comp];
        return std::isfinite(v) ? static_cast<double>(v) : 0.0;
    };
    for (int j = 0; j < gh; ++j) {
        for (int i = 0; i < gw; ++i) {
            double vx = 0.0, vy = 0.0;
            if (!resample) {
                vx = cell(i, j, 0);
                vy = cell(i, j, 1);
            }
            else {
                const double u = (static_cast<double>(i) + 0.5) / static_cast<double>(gw);
                const double v = (static_cast<double>(j) + 0.5) / static_cast<double>(gh);
                const double gx = (u * static_cast<double>(f.srcW)) / static_cast<double>(f.cell) - 0.5;
                const double gy = (v * static_cast<double>(f.srcH)) / static_cast<double>(f.cell) - 0.5;
                const int x0 = static_cast<int>(std::floor(gx));
                const int y0 = static_cast<int>(std::floor(gy));
                const double fx = gx - static_cast<double>(x0);
                const double fy = gy - static_cast<double>(y0);
                const double w00 = (1.0 - fx) * (1.0 - fy);
                const double w10 = fx * (1.0 - fy);
                const double w01 = (1.0 - fx) * fy;
                const double w11 = fx * fy;
                const auto bil = [&](int comp) {
                    const double r = w00 * cell(x0, y0, comp) + w10 * cell(x0 + 1, y0, comp) +
                                     w01 * cell(x0, y0 + 1, comp) + w11 * cell(x0 + 1, y0 + 1, comp);
                    return std::isfinite(r) ? r : 0.0;
                };
                vx = bil(0);
                vy = bil(1);
            }
            float ox = static_cast<float>(vx * invW);
            float oy = static_cast<float>(vy * invH);
            if (!std::isfinite(ox)) {
                ox = 0.0f;
            }
            if (!std::isfinite(oy)) {
                oy = 0.0f;
            }
            const auto toHalf = [](float v) -> uint16_t {
                if (!std::isfinite(v)) {
                    return 0;
                }
                const uint16_t h = floatToHalf(v);
                // floatToHalf 對超出範圍的有限值回 Inf：這裡也當非有限值歸 0
                return (h & 0x7C00u) == 0x7C00u ? 0u : h;
            };
            const size_t o = (static_cast<size_t>(j) * gw + i) * 2u;
            half[o + 0] = toHalf(ox);
            half[o + 1] = toHalf(oy);
        }
    }
}

// 往前推一個顯示格是幾個「向量涵蓋的間隔」＝ slot90 * frameDelta / ptsDelta90。
// 主機的向量永遠只涵蓋相鄰兩張，所以 client 端掉了幾張不影響，但要用幀號差把 pts 差換回單張間隔。
// 任一輸入不可用（≤0、第一張、frameDelta > 8）回 0.5；結果夾在 [0.125, 0.5]。
inline float slotK(double ptsDelta90, double frameDelta, double slot90)
{
    if (!(ptsDelta90 > 0.0) || !(frameDelta > 0.0) || !(slot90 > 0.0) ||
        !std::isfinite(ptsDelta90) || !std::isfinite(frameDelta) || !std::isfinite(slot90) || frameDelta > 8.0) {
        return 0.5f;
    }
    const double k = slot90 * frameDelta / ptsDelta90;
    if (!std::isfinite(k)) {
        return 0.5f;
    }
    return static_cast<float>(std::clamp(k, 0.125, 0.5));
}

}  // namespace xrflat
