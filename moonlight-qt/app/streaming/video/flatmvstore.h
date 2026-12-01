// VipleStream §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀的向量——解碼執行緒從影像位元流剝出來、繪製執行緒拿去補幀。
//
// 協商：session 開始時 setExpected(true, codec)（只有 server 回了 <VipleStreamFlatFrucSrv>1 才會）；
// 解碼執行緒（ffmpeg.cpp submitDecodeUnit）每張 AU 呼叫 stripAccessUnit：找到尾端的向量單位（H.264/HEVC SEI 或 AV1 OBU_PADDING）
// 就截掉、解碼、存起來（key＝rtpTimestamp，解碼後 frame->pts 就是它）；繪製執行緒用 take(pts) 取。跟平台無關（Linux／Android 之後直接用）。
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace FlatMv {

enum class UnavailableReason : int {
    None = 0,
    ClientPlatform,
    ServerUnsupported,
    ServerDisabled,
    ServerRefused,
    CodecUnsupported,
    CaptureUnsupported,
    NoVectorsTimeout,
};

struct Field {
    uint32_t frameNumber = 0;
    uint8_t flags = 0;        // flat_mv_wire::k_flag_*
    int gridW = 0;
    int gridH = 0;
    int cell = 16;            // 每格像素（以 srcW×srcH 為準）
    int srcW = 0;
    int srcH = 0;
    std::vector<float> xy;    // gridW*gridH*2：位移（srcW×srcH 的像素；上一張的位置 − 這一張的位置）。static／reset 時為空
};

struct Stats {
    std::atomic<uint32_t> auWith{0};       // 收到的 AU 帶了向量
    std::atomic<uint32_t> auWithout{0};    // 收到的 AU 沒帶（server 沒接受、AV1、舊 server）
    std::atomic<uint32_t> decodeErrors{0};
    std::atomic<uint64_t> bytes{0};        // 向量 SEI 的位元組（含包裝）
    std::atomic<uint32_t> staticFrames{0};
    // 繪製端（補幀）
    std::atomic<uint32_t> used{0};         // 用 server 向量補出來的幀
    std::atomic<uint32_t> fallbackBlend{0};// 這一張沒有可用向量（遺失、不連續、reset）→ 只做平均
    std::atomic<uint32_t> gpuUsX100{0};    // 最近的每幀補幀 GPU 時間（0.01 ms）
};

// session 開始／結束
void setExpected(bool expected, int codec);
bool expected();
// 使用者選了「server 協力」但這一場沒有成立（server 沒宣告、沒接受、或逾時退回）：浮層照實顯示原因與退回一般補幀
void setRequestedButUnavailable(bool v);
bool requestedButUnavailable();
void setUnavailableReason(UnavailableReason reason);
UnavailableReason unavailableReason();
void markFallbackToGeneric(UnavailableReason reason);
const char* unavailableReasonCode(UnavailableReason reason);
const char* unavailableReasonTextZh(UnavailableReason reason);

// 所有 D3D11 補幀後端共用：最近的每幀補幀 GPU 時間（ms，繪製執行緒寫、浮層讀）。給浮層並排比較各方案的成本
void noteFrucGpuMs(double ms);
double frucGpuMs();
int codec();
// 解碼器初始化時（知道 codec 之後）設定：0＝H.264、1＝HEVC、2＝AV1、-1＝其他（如 PyroWave）
void setCodec(int codec);

// 解碼執行緒：data／len 是整張 AU。回傳新的長度（剝掉向量之後）；沒有向量時原樣回傳 len。
int stripAccessUnit(const uint8_t* data, int len, uint32_t frameNumber, uint32_t rtpTimestamp);

// 繪製執行緒：取 pts（＝rtpTimestamp）那一張的向量；同時丟掉比它舊的。
bool take(int64_t pts, Field& out);

Stats& stats();

// 給浮層／log：從 session 開始累計的簡短狀態（繁中）
void formatOverlay(char* out, int len);

// 繪製執行緒：每 10 秒印一行 [VIPLE-FRUC-SRV] client 10s
void maybeLog();

} // namespace FlatMv
