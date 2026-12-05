// VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：自動判斷格式要用的兩件事（只依賴 FFmpeg，不依賴 Qt／SDL／OpenXR）：
//   readHints()：容器／串流的中繼資料（spherical、stereo3d，含 FFmpeg 7.1 起的魚眼與 MV-HEVC）→ playerfmt::Hints
//   probeStills()：在幾個分散的時間點各解一張畫面（軟體解碼、只解關鍵幀），縮成灰階小圖給 formatdetect.h 分析；
//                 解碼時順便收 H.264／HEVC frame packing SEI（frame 的 stereo3d side data）
// 播放用的 MediaPipeline 另外開一次同一個來源呼叫它（MediaPipeline::probeStills），不碰播放中的解碼器：頭盔的硬體解碼器
// 輸出 DMA-BUF，在 CPU 上讀它會踩到 msm 的 mmap 洩漏（見記憶 reference_frame_iris_dmabuf_leak_gray）。
// 開發機的離線測試（moonlight-qt/tests/player_format/）直接用 probeFile() 開本機檔。
#pragma once

#include "formatdetect.h"
#include "playerformat.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVStream;

namespace playerprobe {

struct Params {
    int maxWidth = 384;            // 小圖寬（高依顯示比例）
    int stills = 5;                // 要幾張
    int budgetMs = 6000;           // 全部最多花多久（到時間就用已經有的）
    const std::atomic<bool>* abort = nullptr;
};

struct Result {
    std::vector<playerdetect::Image> images;
    playerfmt::Hints frameHints;   // 解碼時才看得到的（frame packing SEI）
    float frameAspect = 0.0f;      // 含 SAR
    int decodedMs = 0;
    std::string note;              // log 用
};

// §REVIEW-1205 U038#1：小圖的尺寸（純計算，測試在 moonlight-qt/tests/player_format/probe_geom_test.cpp）。
// 原本直接用「寬 × SAR ÷ 高」算顯示比例再除出高度：SAR 寫成 1/1000000 的檔會算出三千萬列、一次配置好幾 GB，
// 寬或高是 0 時則是除以零。規則：
//   - 寬高要在 1～32768，否則不取這一張（回傳 false）
//   - 含 SAR 的顯示比例不是有限值、或超出 1:8～8:1，當成中繼資料壞掉，改用儲存尺寸的比例（SAR 當 1:1）
//   - 小圖寬 32～maxWidth（maxWidth 夾在 32～4096）、高 16～4096
// 正常的片子（比例在 1:8～8:1 之內）算出來的數字和原本完全一樣。
struct StillSize {
    int w = 0;
    int h = 0;
    double aspect = 0.0;  // 顯示比例（寬÷高，含採用的 SAR）
};

inline bool stillSize(int frameW, int frameH, int sarNum, int sarDen, int maxWidth, StillSize* out)
{
    constexpr int kMaxSide = 32768;
    constexpr int kMaxStill = 4096;
    if (out == nullptr || frameW <= 0 || frameH <= 0 || frameW > kMaxSide || frameH > kMaxSide) {
        return false;
    }
    const int maxW = maxWidth < 32 ? 32 : (maxWidth > kMaxStill ? kMaxStill : maxWidth);
    const double storage = static_cast<double>(frameW) / frameH;
    double sar = (sarNum > 0 && sarDen > 0) ? static_cast<double>(sarNum) / sarDen : 1.0;
    double aspect = storage * sar;
    if (!std::isfinite(aspect) || aspect < 1.0 / 8.0 || aspect > 8.0) {
        sar = 1.0;
        aspect = storage;
    }
    // frameW ≤ 32768、sar 在這裡最多把它放大到 8 × 32768，轉整數不會溢位
    const double wantW = frameW * sar < maxW ? frameW * sar : maxW;
    int dw = static_cast<int>(std::lround(wantW));
    dw = dw < 32 ? 32 : (dw > maxW ? maxW : dw);
    const double wantH = dw / aspect;  // aspect > 0：寬高都是正的
    int dh = wantH >= kMaxStill ? kMaxStill : static_cast<int>(std::lround(wantH));
    dh = dh < 16 ? 16 : dh;
    out->w = dw;
    out->h = dh;
    out->aspect = aspect;
    return true;
}

// §REVIEW-1205 U038#2：秒 → 串流時間基底的時間戳。time_base 的分子是 0（壞檔）時原本是「除以零再轉整數」，
// 結果未定義。time_base 不合法、秒數不是有限的非負值、或換算後放不進 int64 都回傳 false。
inline bool seekTimestamp(double seconds, int tbNum, int tbDen, int64_t* ts)
{
    if (ts == nullptr || tbNum <= 0 || tbDen <= 0 || !std::isfinite(seconds) || seconds < 0.0) {
        return false;
    }
    const double v = seconds * tbDen / tbNum;
    if (!(v < 9.0e18)) {
        return false;
    }
    *ts = static_cast<int64_t>(v);
    return true;
}

// 串流層級的中繼資料
void readHints(const AVStream* st, playerfmt::Hints* out);

// fmt 已經 avformat_find_stream_info 過；videoStream＝要解的串流。回傳 true＝至少拿到一張
bool probeStills(AVFormatContext* fmt, int videoStream, const Params& p, Result* out);

// 測試用：開本機檔、讀中繼資料、取小圖
bool probeFile(const std::string& path, const Params& p, playerfmt::Hints* hints, Result* out, std::string* error);

}  // namespace playerprobe
