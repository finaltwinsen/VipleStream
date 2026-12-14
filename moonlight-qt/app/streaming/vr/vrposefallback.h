/**
 * @file streaming/vr/vrposefallback.h
 * @brief §VR-POSE-FB（2026-12-15）：沒有算圖姿態的那一張（POSE_FALLBACK）不要用原點姿態投影。
 *
 * 背景：server 對不到這一幀的算圖姿態時（一卡一眼的 layer 擷取比 runtime 在 xrEndFrame 寫姿態戳記還早送到 server，
 * 遊戲讀取畫面、場景切換時常見），0x81 帶的是 POSE_FALLBACK＋單位四元數＋位置 0。client 以前照樣拿它建 projection：
 * 那一張被放到追蹤空間的原點、朝 -Z，和前後幀差了整個頭的位置與朝向（實測 1.6～2.1 m、20～140 度）。
 * 頭盔上看到的就是「黑背景上的羊忽然閃到別的位置、下一幀又回來」（使用者 12-14 回報的開場錯位）。
 *
 * 做法：已經有過有效姿態、而且不超過 kMaxAgeUs 時，沿用上一個有效的算圖姿態（頭沒動時就是正確值；有動也只差一兩幀）。
 * 開場還沒有任何有效姿態（等待畫面、遊戲還沒起來）或已經太久沒有，維持原本行為（原點），不改等待畫面的擺法。
 *
 * 只有純邏輯，不依賴 Qt／OpenXR／FFmpeg，可以離線測試（tests/vr_pose_fallback）。
 */
#pragma once

#include <VipleVr.h>

#include <cstdint>
#include <cstring>

namespace VrPoseFallback {

// 沿用上一個有效姿態的上限（100 ms）：雙卡實測漏的都是單張。超過就照原本的擺法——遊戲結束、切回等待圖樣時不要把圖樣掛在最後的頭部姿態上
constexpr uint64_t kMaxAgeUs = 100000;

// 這一張的姿態不可用：server 標了 FALLBACK 而且沒有標 POSE_VALID（stream.cpp：meta.valid=false 時只送 FALLBACK）
inline bool poseMissing(uint8_t vrFlags)
{
    return (vrFlags & VIPLE_VR_FF_POSE_FALLBACK) != 0 && (vrFlags & VIPLE_VR_FF_POSE_VALID) == 0;
}

struct Holder {
    bool have = false;
    float rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float pos[3] = {0.0f, 0.0f, 0.0f};
    uint64_t atUs = 0;         // 記下那一張的時刻
    uint32_t run = 0;          // 目前連續沿用了幾張
    uint64_t substituted = 0;  // 整場沿用的張數
    uint64_t keptOrigin = 0;   // 姿態不可用、但沒有可沿用的（維持原點）
    uint32_t runs = 0;         // 「有效之後出現不可用」的段數
};

enum class Result {
    Valid,        // 這一張有姿態（記下來）
    Substituted,  // 沒有姿態，換成上一個有效的
    KeptOrigin,   // 沒有姿態，也沒有可沿用的：照原本（原點）
};

// renderNewFrame 拿到這一張的 meta 時呼叫（只有一條執行緒用）
inline Result apply(Holder& h, uint8_t vrFlags, float rot[4], float pos[3], uint64_t nowUs)
{
    if (!poseMissing(vrFlags)) {
        if ((vrFlags & VIPLE_VR_FF_POS_RELATIVE) != 0) {
            return Result::Valid;  // 位移是相對 echo 樣本的，不是追蹤空間的位置：不拿來沿用（目前 server 不送）
        }
        h.have = true;
        std::memcpy(h.rot, rot, sizeof(h.rot));
        std::memcpy(h.pos, pos, sizeof(h.pos));
        h.atUs = nowUs;
        h.run = 0;
        return Result::Valid;
    }
    if (!h.have || nowUs < h.atUs || nowUs - h.atUs > kMaxAgeUs) {
        h.keptOrigin++;
        h.run = 0;
        return Result::KeptOrigin;
    }
    std::memcpy(rot, h.rot, sizeof(h.rot));
    std::memcpy(pos, h.pos, sizeof(h.pos));
    if (h.run++ == 0) {
        h.runs++;
    }
    h.substituted++;
    return Result::Substituted;
}

}  // namespace VrPoseFallback
