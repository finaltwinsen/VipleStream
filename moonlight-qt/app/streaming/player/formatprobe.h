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

// 串流層級的中繼資料
void readHints(const AVStream* st, playerfmt::Hints* out);

// fmt 已經 avformat_find_stream_info 過；videoStream＝要解的串流。回傳 true＝至少拿到一張
bool probeStills(AVFormatContext* fmt, int videoStream, const Params& p, Result* out);

// 測試用：開本機檔、讀中繼資料、取小圖
bool probeFile(const std::string& path, const Params& p, playerfmt::Hints* hints, Result* out, std::string* error);

}  // namespace playerprobe
