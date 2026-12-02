// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：說明面板貼圖（xrhotkeys.cpp，只在 OpenXR 建置編）。
#pragma once

#include "xrhotkeys.h"

#include <QImage>

namespace xrhotkeys {

// 貼圖尺寸（XrContext 的說明面板 swapchain 也用這個）
constexpr int kPanelW = 1600;
constexpr int kPanelH = 330;

// 畫一組說明（kind 那一組）＋目前的螢幕大小，以及 server 的建議算圖比例（renderPct＝0 表示還不知道，
// §VR-RSCALE-AUTO：遊戲算圖／串流尺寸的百分比）。format＝XrContext::shellImageFormat()（上傳時不必轉換）
QImage renderPanel(Kind kind, int scalePct, QImage::Format format, int renderPct = 0);

}  // namespace xrhotkeys
