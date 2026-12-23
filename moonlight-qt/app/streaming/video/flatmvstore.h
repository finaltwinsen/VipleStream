// VipleStream §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀的向量——解碼執行緒從影像位元流剝出來、繪製執行緒拿去補幀。
//
// 協商：session 開始時 setExpected(true, codec)（只有 server 回了 <VipleStreamFlatFrucSrv>1 才會）；
// 解碼執行緒（ffmpeg.cpp submitDecodeUnit）每張 AU 呼叫 stripAccessUnit：找到尾端的向量單位（H.264/HEVC SEI 或 AV1 OBU_PADDING）
// 就截掉、解碼、存起來（key＝rtpTimestamp，解碼後 frame->pts 就是它）；繪製執行緒用 take(pts) 取。跟平台無關（Linux／Android 之後直接用）。
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

#include "../frucsession.h"  // §FRUC-SESSION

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

// ---- §FRUC-SESSION：補不了就收完整幀率 ----
// 三件事分開，不要混用：
//   planned()                    這一場打算補幀。幀率決定時定案，開場前放棄（Session::dropInterpolation）就清掉。
//                                選渲染器、探測快取、10-bit、碼率看它
//   expected()                   主機答應送向量。渲染器要不要準備補幀資源看它
//   evaluateFrame().interpolate  這一張要不要補。出圖看它
void setPlanned(bool planned);
bool planned();
// 開場前就放棄補幀的原因（浮層與提示用）；沒有就是 NoReason。每場開始時由 session 設回 NoReason
void setDropReason(FrucSession::Reason reason);
FrucSession::Reason dropReason();
// 目前請主機送的幀率（開場要的、或中途改過的）；沒有 beginHostRatio 過回 0。之後取代 tripleHostFps
int hostFps();

struct FrameFacts {
    double realGapMs = 0;      // 最近兩張真實畫面的間隔；第一張或剛重建渲染器填 0
    double warpMs = 0;         // 最近一次補幀的 GPU 時間；沒有補就填 0
    bool gotVector = false;    // 最近一張 take() 拿到可用的向量（帶 host_off 或 reset 旗標的不算）
    bool usedVectors = false;  // 最近一張真的照向量補（目前沒有用在判斷）
    bool userPaused = false;   // 使用者按快速鍵關掉補幀
    bool resourcesOk = true;   // 補幀資源建得起來；false＝這一場不再補
    int playRatio = 0;         // 渲染器目前要補的倍率（2 或 3）。0＝還不知道，照這一場談好的（降過級就是 2）；
                               // 不要用 2 代替「不知道」，三倍場次會因此多請主機改兩次幀率
};
struct FrameDecision {
    bool interpolate = false;  // 這一張要不要補；false＝直接顯示真實畫面
    int requestFps = 0;        // 要用 LiRequestFpsChange 送出的幀率；0＝不用送
    bool changed = false;      // 狀態變了
    FrucSession::Reason notify = FrucSession::Reason::NoReason;  // 要提示使用者的原因
};
// 繪製執行緒，每張真實畫面開頭無條件呼叫一次（沒有在補也要）。facts 是上一張的結果。內含 maybeLog()。
// 回傳值交給 Session::applyFrucDecision() 送出改幀率與提示。狀態放在這裡，解碼器與渲染器中途重建時接得上。
// 開始用它之後，這一場就由狀態機決定停不停，autoDisabled()／shouldRetryServerAssist() 那一套不再由 client 端觸發
FrameDecision evaluateFrame(const FrameFacts& facts);
// 解碼器初始化時（渲染器不會補幀、資源建不起來）呼叫；還沒開始畫、不在繪製執行緒也可以
FrameDecision stopInterpolation(FrucSession::Reason reason, bool permanent);
// 給浮層與渲染器看的狀態；任何執行緒
FrucSession::State interpolationState();
FrucSession::Reason interpolationReason();
// 使用者目前關掉了補幀。渲染器中途重建時，新的那個要拿它當 m_FRUCPaused 的初值，不然會自己恢復
bool userPaused();

int codec();
// 解碼器初始化時（知道 codec 之後）設定：0＝H.264、1＝HEVC、2＝AV1、-1＝其他（如 PyroWave；這種沒有向量，由解碼器停補）
void setCodec(int codec);

// 解碼執行緒：data／len 是整張 AU。回傳新的長度（剝掉向量之後）；沒有向量時原樣回傳 len。
// arrivalUs：這張 AU 在網路端組好的時間（DECODE_UNIT.enqueueTimeUs，沒有就 receiveTimeUs；微秒，只取差值）。
// 0＝不知道，退回用呼叫當下的時間（解碼執行緒取出的時間會把本機解碼慢算成主機送得慢）。
int stripAccessUnit(const uint8_t* data, int len, uint32_t frameNumber, uint32_t rtpTimestamp,
                    uint64_t arrivalUs = 0);

// 繪製執行緒：取 pts（＝rtpTimestamp）那一張的向量；同時丟掉比它舊的。
bool take(int64_t pts, Field& out);

Stats& stats();

// 給浮層（繁中，每行結尾有換行；out 至少 512 bytes）：
//   formatState    現在的狀態與原因，一定有一行。開場前就放棄的看 dropReason()
//   formatOverlay  從 session 開始累計的向量統計；停補或沒開補幀時是空字串
void formatState(char* out, int len);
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
