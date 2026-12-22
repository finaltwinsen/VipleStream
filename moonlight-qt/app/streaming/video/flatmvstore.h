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
    HostTooSlow,      // §FLAT-FRUC-SRV-AUTO：主機量到自己太慢，主動停用
    ClientOverload,   // §FLAT-FRUC-SRV-AUTO：client 量到補幀成本／出幀間隔超標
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
    std::atomic<uint32_t> lowConfidence{0};// 向量信心不足 → 這一張重複上一張（不照向量位移）
    std::atomic<uint32_t> interpFrames{0}; // §FRUC-SRV-3X：實際補出的幀數（2x 每真幀 +1、3x 每真幀 +2）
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
// §FRUC-SRV-3X：目前有效補幀倍率（2 或 3，供 client 10s 統計與 warp GPU 預算使用）
void setEffectiveRatio(int ratio);
int effectiveRatio();
// §FRUC-3X-HOSTFPS：三倍場次請主機送的幀率（規則見 frucsrvtriple.h 的 HostRatioTracker）。放在這裡是因為解碼器與渲染器
// 中途可能重建，新的那個要接著用主機目前的幀率。
void beginHostRatio(int uiFps, int launchFps, bool frucOn);
// 回傳要用 LiRequestFpsChange 送出的幀率；0＝不用送
int changeHostRatio(int ratio);
bool mayReturnToTriple();
// 因為 GPU 太慢而停在兩倍（降級時設、升回時清）；補幀重新起算時看它決定從三倍或兩倍開始
void setGpuLimited(bool limited);
bool gpuLimited();
// 三倍場次目前請主機送的幀率；不是三倍場次回 0
int tripleHostFps();
int codec();
// 解碼器初始化時（知道 codec 之後）設定：0＝H.264、1＝HEVC、2＝AV1、-1＝其他（如 PyroWave）
void setCodec(int codec);

// 解碼執行緒：data／len 是整張 AU。回傳新的長度（剝掉向量之後）；沒有向量時原樣回傳 len。
// arrivalUs：這張 AU 在網路端組好的時間（DECODE_UNIT.enqueueTimeUs，沒有就 receiveTimeUs；微秒，只取差值）。
// 0＝不知道，退回用呼叫當下的時間（解碼執行緒取出的時間會把本機解碼慢算成主機送得慢）。
int stripAccessUnit(const uint8_t* data, int len, uint32_t frameNumber, uint32_t rtpTimestamp,
                    uint64_t arrivalUs = 0);

// 繪製執行緒：取 pts（＝rtpTimestamp）那一張的向量；同時丟掉比它舊的。
bool take(int64_t pts, Field& out);

Stats& stats();

// 給浮層／log：從 session 開始累計的簡短狀態（繁中）
void formatOverlay(char* out, int len);

// 繪製執行緒：每 10 秒印一行 [VIPLE-FRUC-SRV] client 10s（同時做體驗優先的自動停用判斷）
void maybeLog();

// §FLAT-FRUC-SRV-AUTO（2026-12-02）：體驗優先的自動停用
//   host 端：server 量到向量計算太慢 → 在每張影像帶 host_off 狀態（含量到的 ms 與預算），client 立刻平順退回一般補幀。
//   client 端：向量可用率、補幀 GPU 成本、真實出幀間隔（p95）連續兩個 10 秒窗口超標 → 退回一般補幀。
//   兩端都有遲滯與再試：主機 60／180／300 秒後再試；client 60／180／300 秒後再試。
void noteClientFrame(double realGapMs, double expectedGapMs, double warpMs, bool usedVectors);
bool autoDisabled();                 // 主機或 client 任一邊已判定停用
bool hostAutoDisabled();
bool clientAutoDisabled();
const char* autoOffReasonCode();
const char* autoOffReasonTextZh();
void formatAutoOffDetail(char* out, int len);  // 量到的數字（給資訊頁與 log）
bool shouldRetryServerAssist();      // 再試時間到：回 true 一次（renderer 據此重建 server 協力後端）
void scheduleRetry(int delayMs);     // 退回 Generic 時由 renderer 呼叫（主機停用與 client 停用共用）
bool vectorsRecent(int withinMs = 2000);

} // namespace FlatMv
