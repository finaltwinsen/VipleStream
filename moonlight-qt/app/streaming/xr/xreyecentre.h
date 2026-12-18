/**
 * @file streaming/xr/xreyecentre.h
 * @brief §VR-SYNTH-EYE-CENTRE（2026-12-18）：正前方（視線 tan＝0）在每隻眼影像裡的位置，由該眼投影的四個視角算出。
 *        純邏輯（不依賴 OpenXR／Qt；收四個 float，不收 XrFovf），XrContext 與離線測試（tests/xr_display_rules/）共用。
 *
 * ---- 背景 ----
 * host 照協商的每眼視角算繪，頭盔的每眼投影是不對稱的（鼻側比外側窄、上下也不同；Steam Frame 左眼的垂直中心約 0.40）。
 * 注視點關著、也沒有分塊的場次原本把中心寫死成 0.5：還原沒有影響（斜率 1 時 vs_unwarp 直接返回），但補幀估位移時要把
 * 頭部轉動換算成「每個像素的視線方向」（kFlowBody 的 tx＝(ex − cx)·tanW），中心錯了，整張影像的頭部轉動補償就跟著偏，
 * 補出來的那一格有小偏移。一卡一眼的雙路場次（每眼各自一張、左右並排）也走這條分支，值一樣照每眼自己的投影設；
 * 但雙路場次現在不補幀（xrvideo.cpp 的 doSynth 要求沒有右眼那一張、自動半速的補幀也被 VrDualEye::active() 擋掉），
 * 所以那裡目前沒有人讀這組中心——之後雙路也補幀時拿到的就是對的值。
 */
#pragma once

#include <algorithm>
#include <cmath>

namespace xreye {

// neg＝左（或上）那一側視角的 tan（取正值），pos＝右（或下）那一側。回傳正前方在 [0, 1] 裡的位置（從左、或從上緣算），
// 夾在 [0.05, 0.95]（和注視點還原、圖層位置同一段界限）。視角還沒有值（兩邊和是 0）、或不是有限值時用正中央 0.5
inline float centre(float negTan, float posTan)
{
    const float s = negTan + posTan;
    if (!std::isfinite(negTan) || !std::isfinite(posTan) || !(s > 1e-6f)) {
        return 0.5f;
    }
    const float c = negTan / s;
    return std::isfinite(c) ? std::clamp(c, 0.05f, 0.95f) : 0.5f;
}

struct Centre {
    float x = 0.5f;
    float y = 0.5f;
};

// 一隻眼投影的四個角度（弧度，同 XrFovf：angleLeft、angleDown 是負的）→ 正前方在這隻眼影像裡的位置（y 從上緣算）
inline Centre fromAngles(float angleLeft, float angleRight, float angleUp, float angleDown)
{
    Centre c;
    c.x = centre(std::tan(-angleLeft), std::tan(angleRight));
    c.y = centre(std::tan(angleUp), std::tan(-angleDown));
    return c;
}

}  // namespace xreye
