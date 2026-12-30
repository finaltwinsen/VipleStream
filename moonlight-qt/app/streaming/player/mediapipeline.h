// VipleStream 2.0 §VR-PLAYER — 影片的讀取、解碼、聲音輸出與影音時鐘（不依賴 Qt／OpenXR）。
//
// 一個 MediaPipeline 播一支影片（本機檔案或網址；V4 起可以另給一條音訊網址，影像、音訊分開抓）：
//   - demux 執行緒：libavformat 讀封包，分到影像、音訊兩個佇列（各自有上限；滿了就等）。seek 也在這條做。
//   - 影像解碼執行緒：Linux 上 H.264／HEVC 8-bit／VP9 先用 <codec>_v4l2m2m（DRM PRIME 輸出，頭盔的硬體解碼器），
//     10-bit、AV1、其他編碼、或硬體開不起來就軟解。解出來的幀放進幀佇列（最多 kMaxFrames 張），由呼叫端（呈現端）取走。
//   - 音訊解碼執行緒：解碼後經 libswresample 轉成 48 kHz 立體聲 float，放進環狀緩衝；SDL 的音訊回呼從那裡拿。
//   - 影音時鐘：有聲音時以聲音為準——回呼每次拿資料時記下「這一批的第一個樣本何時會被聽到、它是影片的第幾秒」；
//     沒有聲音時以 steady 時鐘為準。開頭與每次 seek 之後，聲音等到第一張影像解出來才開始（不然開頭的影像全都晚了）。
//   - §VR-PLAYER-BUF：來源來得比播放慢時，停下來存夠了再繼續（playerbuffer.h）。呈現端每一圈呼叫 pumpBuffering()，
//     用 bufferStatus() 把進度與兩個速率顯示出來。
//   - §MEDIA-QUALITY（2026-12-18）：讀取領先播放位置約 2 分鐘（playerquality::queueBudget，記憶體上限依碼率算），暫停時照樣讀。
//     主機轉檔的串流（MediaOptions::liveStream）只開一條連線、不能跳轉，時間戳照原檔的時間軸（見 .cpp 的 m_TsOffsetSec）。
//
// 序號（serial）：每次 seek 加一。佇列裡的封包與幀都帶序號，舊序號的東西一律丟掉（做法同 ffplay）。
//
// 執行緒：open()／close() 與控制（setPaused／seek／setVolume）在呼叫端任何一條執行緒；peek／take 是呈現端一條執行緒。
// open() 會阻塞到串流資訊讀完（網址要連線），可以在背景執行緒呼叫；close() 會中斷進行中的網路讀取。

#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "playerbuffer.h"  // §VR-PLAYER-BUF
#include "playerahb.h"  // §VR-PLAYER-AHB
#include "playerformat.h"

struct AVFormatContext;
struct AVCodecContext;
struct AVPacket;
struct AVFrame;
struct SwrContext;
struct AVBSFContext;

#if defined(__ANDROID__)
class AhbSurface;
#endif

namespace playerprobe {
struct Params;
struct Result;
}

namespace player {

// §MEDIA-PARALLEL：RangeReader 每一段的下一段規劃（不依賴 Qt／SDL／網路，單元測試見 player_buffer）。
// 目前這段剩不到一半才預先開下一段：交握有足夠時間做完，而只讀一點就跳走的情況（開檔讀標頭、讀索引、拖進度）
// 不會讓主機白讀一段。
// §MEDIA-RANGE-STREAM：每段大小預設 8 MB（舊主機）；主機在 /viple/media/roots 宣告 <MediaRangeMax> 後才放大，
// 最多 kMaxChunk（同 server 的 media_range_send::k_max_range_bytes）。舊 client 連新主機仍要 8 MB，主機會照要求截短。
namespace rangeprefetch {

constexpr std::int64_t kChunk = 8ll * 1024 * 1024;      // 舊主機的每段上限；沒看到宣告時沿用
constexpr std::int64_t kMaxChunk = 64ll * 1024 * 1024;  // 新主機宣告的上限（同 server）
constexpr std::int64_t kAhead = kChunk / 2;             // 預設剩下不到一半才開

struct NextRange {
    std::int64_t offset = 0;
    std::int64_t end = 0;  // 不含
    bool valid = false;
};

// 沒宣告（<=0）或未來主機宣告得比 client 認得的大時，都截在 client 支援的範圍內。
inline std::int64_t usableChunk(std::int64_t maxChunk)
{
    if (maxChunk <= 0) {
        return kChunk;
    }
    return std::min(maxChunk, kMaxChunk);
}

// size <= 0 表示還不知道檔案大小；下一段從 currentEnd 開始，最多 maxChunk（預設 8 MB）
inline NextRange nextRange(std::int64_t currentEnd, std::int64_t size, std::int64_t maxChunk = kChunk)
{
    NextRange r;
    if (currentEnd < 0 || (size > 0 && currentEnd >= size)) {
        return r;
    }
    const std::int64_t limit = currentEnd + usableChunk(maxChunk);
    const std::int64_t end = size > 0 && size < limit ? size : limit;
    if (end <= currentEnd) {
        return r;
    }
    r.offset = currentEnd;
    r.end = end;
    r.valid = true;
    return r;
}

// pos 還在目前這一段（segmentStart 起算，長度 currentEnd−segmentStart）、剩不到這一段的一半、
// 而且後面還有下一段才預先開。用目前段長的一半而不是固定值：64 MB 的段在 500 Mbps 下只剩 4 MB
// 才開時，120 ms 往返會來不及；第一段仍只有 8 MB 時後半段也只要 4 MB 不用提前整段都預開。
inline bool shouldStart(std::int64_t pos, std::int64_t currentEnd, std::int64_t size, std::int64_t maxChunk = kChunk,
                        std::int64_t segmentStart = 0)
{
    if (pos < 0 || pos >= currentEnd || (size > 0 && pos >= size)) {
        return false;
    }
    const std::int64_t segBytes = currentEnd > segmentStart ? currentEnd - segmentStart : 0;
    const std::int64_t ahead = std::min(usableChunk(maxChunk), segBytes) / 2;
    if (ahead <= 0 || currentEnd - pos > ahead) {
        return false;
    }
    return nextRange(currentEnd, size, maxChunk).valid;
}

// 預先開好的那一段只在位址完全相等時沿用（seek 或換段後不可以用到舊的）
inline bool matches(std::int64_t prefetchedOffset, std::int64_t wantedOffset)
{
    return prefetchedOffset == wantedOffset;
}

}  // namespace rangeprefetch

// §MEDIA-RANGE-STREAM：主機在 /viple/media/roots 的 XML 宣告 <MediaRangeMax>（位元組）；沒有這個元素是舊主機。
namespace rangecaps {

// 解析 <MediaRangeMax>；沒有、格式不對或 0 回 fallback，超過 client 上限截成 kMaxChunk。
inline std::int64_t parseMaxChunk(const std::string& body, std::int64_t fallback = rangeprefetch::kChunk)
{
    static const std::string open = "<MediaRangeMax>";
    static const std::string close = "</MediaRangeMax>";
    const size_t a = body.find(open);
    if (a == std::string::npos) {
        return fallback;
    }
    const size_t begin = a + open.size();
    const size_t b = body.find(close, begin);
    if (b == std::string::npos || b == begin) {
        return fallback;
    }
    std::uint64_t value = 0;
    for (size_t i = begin; i < b; i++) {
        const char c = body[i];
        if (c < '0' || c > '9') {
            return fallback;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return rangeprefetch::kMaxChunk;
        }
        value = value * 10 + digit;
    }
    if (value == 0) {
        return fallback;
    }
    if (value > static_cast<std::uint64_t>(rangeprefetch::kMaxChunk)) {
        return rangeprefetch::kMaxChunk;
    }
    return static_cast<std::int64_t>(value);
}

// /viple/media/file?root=…&path=… 換成同一個主機的 /viple/media/roots（不帶 query）；不是分享端點就回空字串。
inline std::string rootsUrl(const std::string& fileUrl)
{
    const size_t scheme = fileUrl.find("://");
    if (scheme == std::string::npos) {
        return {};
    }
    const size_t q = fileUrl.find('?', scheme + 3);
    std::string base = fileUrl.substr(0, q);
    static const std::string filePath = "/viple/media/file";
    if (base.size() < filePath.size() || base.compare(base.size() - filePath.size(), filePath.size(), filePath) != 0) {
        return {};
    }
    base.replace(base.size() - filePath.size(), filePath.size(), "/viple/media/roots");
    return base;
}

}  // namespace rangecaps

// §MEDIA-QUALITY：/viple/media/roots 的 XML 裡 <Transcode> 的內容；沒有這個元素、或空元素都回空字串
namespace transcodecaps {

inline std::string parseOffered(const std::string& body)
{
    static const std::string open = "<Transcode>";
    static const std::string close = "</Transcode>";
    const size_t a = body.find(open);
    if (a == std::string::npos) {
        return {};
    }
    const size_t begin = a + open.size();
    const size_t b = body.find(close, begin);
    if (b == std::string::npos) {
        return {};
    }
    return body.substr(begin, b - begin);
}

// 快取只認同一個端點（存下來的 endpoint 字串與這次來源算出的要完全相同）
inline bool sameEndpoint(const std::string& storedEndpoint, const std::string& wantedEndpoint)
{
    return !storedEndpoint.empty() && storedEndpoint == wantedEndpoint;
}

}  // namespace transcodecaps

struct MediaOptions {
    std::string url;          // 本機路徑或網址
    std::string audioUrl;     // 另一條音訊（空＝影像那一條裡的音軌）
    double startSec = 0.0;    // 從第幾秒開始
    bool hwDecode = true;     // 允許硬體解碼（v4l2m2m）
    bool enableAudio = true;
    float volume = 1.0f;      // 0..2
    int avOffsetMs = 0;       // 影像相對聲音延後多少（正＝影像晚一點出現）；補裝置延遲用
    std::string userAgent;
    std::string httpHeaders;  // "Key: value\r\n…"
    // V3：host 的媒體端點用配對憑證（client 端 TLS 憑證與私鑰檔）
    std::string tlsCertFile;
    std::string tlsKeyFile;
    // §VR-PLAYER-PIN：上面那個端點用這些驗主機——配對時存下來的主機憑證（PEM 檔）與憑證上的名稱，照順序試，第一組驗得過的
    // 用到底。空＝不驗（主機換過自己的憑證而 FFmpeg 驗不了，見 certscope.h 的 planPins）
    struct TlsPin {
        std::string caFile;
        std::string verifyHost;  // 憑證上的名稱；傳給 FFmpeg 的 verifyhost 由 certscope.h 的 ffmpegVerifyHost 決定
    };
    std::vector<TlsPin> tlsPins;
    // §HOST-ASLEEP：host 分享的檔案讀到一半連不上（可能睡著了）時呼叫，送喚醒封包。回傳 true＝送了，重試久一點。
    // 空＝沒辦法喚醒。從讀取執行緒呼叫，不可卡住
    std::function<bool()> wakeHost;
    // §MEDIA-QUALITY：主機轉檔的串流（/viple/media/stream）。一條連線從頭讀到尾、不支援 Range 與跳轉；斷了就是斷了
    // （呼叫端換回原檔或重開一條）。時間戳可能從 startSec 開始、也可能從 0 開始，兩種都換算成原檔的時間
    bool liveStream = false;
    bool startPaused = false;       // 開好之後先停著（換來源時預先緩衝；聲音裝置開著但不出聲）
    double durationHintSec = 0.0;   // 容器沒寫片長時用這個（轉檔的串流）
};

struct MediaInfo {
    double durationSec = 0.0;  // 0＝未知（直播）
    int width = 0;
    int height = 0;
    float frameAspect = 16.0f / 9.0f;  // 含 SAR 的整張顯示比例
    double fps = 0.0;
    bool hasVideo = false;
    bool hasAudio = false;
    bool seekable = true;
    std::string container;
    std::string videoCodec;  // h264、hevc、vp9…
    std::string videoProfile;
    int videoBits = 8;
    std::string audioCodec;
    std::string decoder;     // 實際用的影像解碼器名稱（hevc_v4l2m2m、hevc、libdav1d…）
    std::string title;
    playerfmt::Hints hints;  // 容器裡的 360°／立體中繼資料
};

class MediaPipeline
{
public:
    // 幀佇列上限：v4l2m2m 的 capture buffer 要容得下「參考幀＋這幾張＋呈現端與 XrVideo 手上的」（見 .cpp 的 kCaptureBuffers）
    static constexpr int kMaxFrames = 4;

    struct Stats {
        uint64_t demuxBytes = 0;     // 讀進來的位元組（算位元率）
        uint32_t videoPackets = 0;
        uint32_t audioPackets = 0;
        uint32_t decoded = 0;        // 解出的影像幀
        uint32_t decodeErrors = 0;
        uint32_t seekDropped = 0;    // seek 之後在目標時間之前、丟掉的幀
        uint32_t audioUnderruns = 0; // 播放中回呼拿不到足夠的聲音
        uint32_t decodeUsMax = 0;    // 單張解碼（送封包到取出幀）的最長時間
        double bufferedSec = 0.0;    // 讀取領先播放位置多少秒（取樣時）
        int frameQueue = 0;          // 取樣時的幀佇列長度
        float clockErrMaxMs = 0.0f;  // 聲音回呼量到的時刻和平滑後的時鐘差最多多少（大＝音訊回呼抖動大）
        uint32_t holds = 0;          // §VR-PLAYER-BUF：停下來存了幾次、一共多久（續播時才算進來）
        double holdSec = 0.0;
        double needMbps = 0.0;       // 影片需要的速率（取樣時；0＝不知道）
    };

    // §MEDIA-QUALITY：給 playerquality::Controller 的數字（呈現端，pumpBuffering() 之後取）
    struct QualityInputs {
        double aheadSec = 0.0;       // 領先播放位置幾秒
        bool holding = false;
        bool queueFull = false;      // 佇列到上限、讀到片尾、或 setReadUntil() 叫停了
        double rxMbps = -1.0;
        double recentMbps = -1.0;    // 只看最近 3 秒
        double needMbps = 0.0;
        double freshMbps = -1.0;     // 從開檔／跳轉到現在的平均下載速度
        double freshSec = 0.0;
        double freshBytes = 0.0;
        double storedSec = 0.0;  // 已經讀進來、還沒播的秒數。讀取結束之後 aheadSec 沒有意義（0），斷線時要看這個
    };

    MediaPipeline();
    ~MediaPipeline();
    MediaPipeline(const MediaPipeline&) = delete;
    MediaPipeline& operator=(const MediaPipeline&) = delete;

    // 開檔／連線、找串流、開解碼器與音訊裝置、起執行緒。失敗回 false、*error 是英文說明
    bool open(const MediaOptions& options, std::string* error);
    void close();
    // close() 之前可以從任何執行緒呼叫：中斷進行中的網路讀取（open() 會盡快失敗返回）
    void abort();
    // §VR-PLAYER-DETECT（2026-12-01）：自動判斷格式用——另外開一次同一個來源（同樣的連線設定、host 分享的配對憑證），
    // 在幾個分散的時間點各解一張畫面（formatprobe.h）。要用另一個 MediaPipeline 物件（不能是正在播的那一個）；
    // 用完呼叫 close()。abort() 會讓它盡快返回
    bool probeStillsFrom(const MediaOptions& options, const playerprobe::Params& params, playerprobe::Result* out, std::string* error);
    const MediaInfo& info() const { return m_Info; }
    // §REVIEW-1215 R056：目前解碼器是不是 v4l2m2m 改用 atomic 給其他執行緒讀，避免退回軟解時改寫 m_Info.decoder 造成資料競爭
    bool usesV4l2m2m() const { return m_VideoV4l2m2m.load(std::memory_order_acquire); }

    // ── 呈現端（一條執行緒）──
    // 看佇列最前面那一張：pts（秒）、序號；有下一張就一併給 pts。沒有回 false
    bool peekVideo(double* pts, int* serial, bool* haveNext, double* nextPts);
    // 取走最前面那一張（呼叫端負責 av_frame_free）；沒有回 nullptr
    AVFrame* takeVideo();
    void dropVideo();
    // 等到有幀、或狀態改變（seek／暫停／結束），最多 timeoutMs
    void waitVideo(int timeoutMs);
    // 影片時間 pts 會在什麼時刻（steady ns）被聽到／該被看見；時鐘沒在走（暫停、seek 後還沒開始、還沒開播）回 false
    bool mediaToSteady(double pts, uint64_t* steadyNs) const;
    // 目前播到第幾秒（暫停時是停住的那一點）
    double position() const;
    int serial() const { return m_Serial.load(std::memory_order_acquire); }
    // 沒有聲音的片：呈現端發現自己落後太多（例如網路卡住後）就把時鐘對齊到這一張
    void rebaseVideoClock(double pts, uint64_t steadyNs);
    // §VR-PLAYER-BUF：決定現在要不要停下來存、存夠了沒有。每一圈呼叫一次（暫停中也要）
    void pumpBuffering();
    const playerbuffer::Status& bufferStatus() const { return m_Gate.status(); }
    // 另一條連線也在用同一條線路（開片時抓畫面判斷格式）：收到的速率只有一部分
    void setLinkShared(bool shared);
    // 佇列裡有幾秒影像（任何執行緒；封包沒有寫長度的檔是 0）
    double queuedVideoSec() const;
    // §MEDIA-QUALITY：讀取最多領先幾秒、佔多少記憶體（實際的上限依量到的碼率換算，playerquality::queueBudget）。呈現端
    void setQueueGoal(double sec, double maxBytes);
    // §MEDIA-QUALITY：讀到影片的第 sec 秒就不再讀（換來源時把線路讓給新來源）；NaN＝取消。任何執行緒
    // releaseLive＝這條轉檔串流之後用不到了（主機一個裝置一次只轉一條，新的一開舊的就停）：讀到之後連線直接關掉
    void setReadUntil(double sec, bool releaseLive = false);
    QualityInputs qualityInputs() const;
    // §MEDIA-QUALITY：這個序號的第一張影像已經解出來了（預先緩衝的來源可以接上了）
    bool firstFrameReady() const;
    // §MEDIA-QUALITY：open() 失敗時 FFmpeg 的錯誤碼（AVERROR_HTTP_NOT_FOUND 等；0＝沒有）
    int openAvError() const { return m_OpenAvError; }
    // §VR-PLAYER-PIN：開檔時驗過的是 tlsPins 的第幾組（-1＝沒有驗、或不是主機分享的檔）
    int pinUsed() const { return m_PinUsed; }

    // ── 控制 ──
    void setPaused(bool paused);
    bool paused() const { return m_Paused.load(std::memory_order_acquire); }
    void seek(double sec);
    void setVolume(float v);
    float volume() const { return m_Volume.load(std::memory_order_relaxed); }

    // 讀到結尾、解碼也做完、幀與聲音都送完
    bool finished() const;
    // 讀取／解碼發生無法繼續的錯誤（空＝沒有）
    std::string fatalError() const;
    // 上面那個錯誤是連線斷了太久（介面用使用者的語言說明）
    bool connectionLost() const { return m_ConnectionLost.load(std::memory_order_acquire); }

    Stats takeStats();

    // 給 log：一行說明（容器、編碼、解碼器、尺寸、幀率、聲音）
    std::string describe() const;

private:
    struct Input;
    struct PacketItem {
        AVPacket* pkt = nullptr;  // nullptr＝這一條結束（EOF）
        int serial = 0;
        bool flush = false;       // seek 之後的第一個：解碼器要先 flush
        double durSec = 0.0;
    };
    struct PacketQueue {
        std::deque<PacketItem> q;
        int64_t bytes = 0;
        double durationSec = 0.0;
        void clear();
    };
    struct FrameItem {
        AVFrame* frame = nullptr;
        double pts = 0.0;
        int serial = 0;
    };

    bool openInput(Input& in, const std::string& url, std::string* error);
    bool openVideoDecoder(bool allowHw, std::string* error, bool allowAhb = true);
    bool openAudioDecoder(std::string* error);
    bool openAudioDevice(std::string* error);
    void demuxThread();
    void videoThread();
    void audioThread();
    static void sdlAudioCallback(void* userdata, uint8_t* stream, int len);
    void audioCallback(float* out, int samples);
    void pushPacket(PacketQueue& pq, AVPacket* pkt, int serial, double durSec);
    enum class Pop { Item, Timeout, Abort };
    // timeoutMs＞0：等這麼久還沒有封包就回 Timeout（這一條已經讀完了就照樣一直等）
    Pop popPacket(PacketQueue& pq, PacketItem* out, std::condition_variable& cv, int timeoutMs = 0);
    void resetReadMarksLocked();  // m_PktMutex
    void doSeek(double sec, int serial);
    void openStartGateIfReady();
    static int interruptCb(void* opaque);

    MediaOptions m_Opt;
    MediaInfo m_Info;
    std::vector<Input*> m_Inputs;  // [0] 影像（和音訊，如果同一條）；[1] 另一條音訊
    int m_VideoInput = -1, m_VideoStream = -1;
    int m_AudioInput = -1, m_AudioStream = -1;
    AVCodecContext* m_VideoCtx = nullptr;
    AVBSFContext* m_VideoBsf = nullptr;  // VP9＋v4l2m2m：拆超級幀（vp9_superframe_split）
    AVCodecContext* m_AudioCtx = nullptr;
    SwrContext* m_Swr = nullptr;
    // §REVIEW-1215 R056：解碼執行緒退回軟解時會改這兩個欄位，播放執行緒也會讀（log／換畫質），改用 atomic
    std::atomic<bool> m_VideoHw{false};
    std::atomic<bool> m_VideoV4l2m2m{false};
#if defined(__ANDROID__)
    // §VR-PLAYER-AHB：MediaCodec 輸出走 AImageReader surface 時的狀態。只有影像解碼執行緒碰它，
    // close() 在執行緒 join 之後才收尾，所以不需要鎖。退回系統記憶體路徑時，舊的 surface 不能馬上刪：
    // 佇列裡可能還有指著它 AImage 的幀（要交給 XrVideo 或放掉），先移到 m_AhbRetired 留到 close()。
    AhbSurface* m_Ahb = nullptr;
    std::vector<AhbSurface*> m_AhbRetired;
    bool m_AhbActive = false;
    bool m_AhbGotFirst = false;  // 這一次 open() 之後成功取得過影像（決定逾時要不要直接退回）
    playerahb::Pairing m_AhbPairing;
#endif
    double m_VideoTb = 0.0;   // 影像串流的 time_base（秒）
    double m_AudioTb = 0.0;

    std::atomic<bool> m_Abort{false};
    std::atomic<int> m_Serial{0};
    std::atomic<bool> m_Paused{false};
    std::atomic<float> m_Volume{1.0f};

    // 封包佇列
    mutable std::mutex m_PktMutex;
    std::condition_variable m_PktCv;       // 有封包（解碼端等）
    std::condition_variable m_DemuxCv;     // 有空間或有 seek 要求（demux 端等）
    PacketQueue m_VideoQ, m_AudioQ;
    bool m_SeekReq = false;
    double m_SeekTarget = 0.0;
    int m_SeekSerial = 0;
    bool m_DemuxEof = false;

    // §VR-PLAYER-BUF：讀到哪裡（影片時間，秒；NaN＝這個序號還沒讀到）與兩個速率。都在 m_PktMutex 之下
    bool m_DemuxFull = false;              // 佇列滿了，demux 停著
    double m_QueueLimitSec = playerbuffer::kQueueSec;
    // §MEDIA-QUALITY：位元組與包數的上限（照 m_QueueLimitSec 與碼率換算，pumpBuffering 更新）；m_ReadUntilSec＝NaN 是沒有叫停
    int64_t m_QueueLimitBytes = 64ll * 1024 * 1024;
    size_t m_MaxVideoPackets = 2000;
    size_t m_MaxAudioPackets = 4000;
    double m_ReadUntilSec = playerbuffer::kUnknown;
    bool m_ReleaseLive = false;
    double m_TsOffsetSec = playerbuffer::kUnknown;  // 轉檔串流：時間戳要加幾秒（NaN＝還沒看到第一包）
    playerbuffer::RateMeter m_Rate;
    double m_VideoFirstSec = playerbuffer::kUnknown;  // 第一包影像
    double m_VideoEndSec = playerbuffer::kUnknown;    // 影像讀到這裡（解碼時間：在它之前的都解得出來）
    double m_AudioEndSec = playerbuffer::kUnknown;
    double m_VideoJumpFrom = playerbuffer::kUnknown;  // 影像的時間戳最近一次往前大跳（playerbuffer::kJumpSec 以上）
    double m_VideoJumpTo = playerbuffer::kUnknown;
    bool m_VideoDone = false;              // 這一條已經讀完（送過 EOF）
    bool m_AudioDone = false;
    bool m_Network = false;                // 來源是網址（open() 之後不變）
    playerbuffer::Gate m_Gate;             // 只在呈現端執行緒
    int m_HoldSerial = 0;                  // 只在呈現端執行緒：停下來的是哪個序號
    bool m_LinkShared = false;             // 只在呈現端執行緒
    double m_QueueGoalSec = 120.0;         // 只在呈現端執行緒（§MEDIA-QUALITY）
    double m_QueueMaxBytes = 512.0 * 1024 * 1024;
    int m_OpenAvError = 0;
    int m_PinUsed = -1;
    uint64_t m_LinkSharedEndNs = 0;        // 只在呈現端執行緒：分享到什麼時候為止（0＝沒有分享過）
    std::atomic<bool> m_Hold{false};       // 停下來存：聲音不放、時鐘不走（在 m_AudioMutex 之下改）

    // 幀佇列
    mutable std::mutex m_FrameMutex;
    std::condition_variable m_FrameCv;     // 有幀（呈現端等）
    std::condition_variable m_FrameSpaceCv;// 有空間（解碼端等）
    std::deque<FrameItem> m_Frames;
    bool m_VideoEof = false;               // 這個序號的影像已經全部解完
    double m_DecodedEndSec = playerbuffer::kUnknown;  // §VR-PLAYER-BUF：這個序號最後解出來的那一張放到第幾秒
    double m_DropBefore = -1.0;            // seek 之後，比這個早的幀丟掉（精準 seek）
    int m_DropSerial = -1;

    // 聲音：環狀緩衝（float 交錯立體聲 48 kHz）與時鐘
    mutable std::mutex m_AudioMutex;
    std::condition_variable m_AudioSpaceCv;
    std::vector<float> m_Ring;             // 容量 kRingFrames*2
    size_t m_RingRead = 0, m_RingFill = 0; // 以「樣本幀」（左右一組）計
    double m_RingReadPts = 0.0;            // 環狀緩衝裡最舊那一組樣本的影片時間
    int m_RingSerial = -1;                 // 環狀緩衝裡的資料屬於哪個序號
    bool m_AudioEof = false;
    double m_AudioDropBefore = -1.0;
    int m_AudioDropSerial = -1;
    uint32_t m_AudioDev = 0;
    int m_DevBufferFrames = 1024;
    bool m_StartGate = false;              // 開頭／seek 之後：第一張影像解出來之前聲音先不放

    // 時鐘：anchorSteady 時刻＝影片時間 anchorMedia；clockRunning＝false 時不走
    mutable std::mutex m_ClockMutex;
    bool m_ClockRunning = false;
    uint64_t m_AnchorSteadyNs = 0;
    double m_AnchorMedia = 0.0;
    int m_ClockSerial = -1;
    double m_PausedAt = 0.0;
    float m_ClockErrMaxMs = 0.0f;

    mutable std::mutex m_StatsMutex;
    Stats m_Stats;
    std::string m_Fatal;
    std::atomic<bool> m_ConnectionLost{false};  // 在 m_Fatal 之前設

    std::thread m_DemuxThread, m_VideoThread, m_AudioThread;
    bool m_Opened = false;
};

uint64_t steadyNowNs();

// §MEDIA-QUALITY：向主機的分享端點要一份小文件（/viple/media/roots 的 XML），用 o 的配對憑證、tlsPins 的第 pin 組驗主機
// （-1＝不驗，同原檔的規則）。最多讀 maxBytes；abort 設了就盡快返回。成功回 true；失敗時 *avError 是 FFmpeg 的錯誤碼
bool fetchHostText(const MediaOptions& o, const std::string& url, int pin, size_t maxBytes, const std::atomic<bool>* abort,
                   std::string* body, int* avError);

}  // namespace player
