// VipleStream 2.0 §VR-PLAYER — 見 mediapipeline.h。

#include "mediapipeline.h"
#include "certscope.h"    // §VR-PLAYER（V3）：憑證只給通過檢查的那一個端點
#include "formatprobe.h"  // §VR-PLAYER-DETECT
#include "playerdrain.h"
#include "playerquality.h"  // §MEDIA-QUALITY
#if defined(__ANDROID__)
#include "streaming/xr/ahbsurface.h"  // §VR-PLAYER-AHB：與 PCVR 共用的 AImageReader surface
#include <media/NdkImage.h>
#endif

#include <SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/buffer.h>
#include <libavutil/channel_layout.h>
#if defined(__ANDROID__)
#include <libavcodec/mediacodec.h>
#endif
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/spherical.h>
#include <libavutil/stereo3d.h>
#include <libswresample/swresample.h>
}

namespace player {

namespace {

// 聲音環狀緩衝：0.5 秒（48 kHz 立體聲）。太大會讓 seek／暫停後的聲音晚到，太小在網路抖一下就斷
constexpr size_t kRingFrames = 24000;
constexpr int kOutRate = 48000;
// 封包佇列：領先播放位置最多 m_QueueLimitSec 秒、m_QueueLimitBytes 位元組（兩條合計）、m_MaxVideoPackets／m_MaxAudioPackets 包。
// §MEDIA-QUALITY（2026-12-18）：原本固定 10 秒、64 MB、2000／4000 包，12.7 Mbps 的片在 5.7 Mbps 的連線上 10 秒就卡住。
// 現在照 playerquality::queueBudget 約 2 分鐘（記憶體上限依量到的碼率換算），包數跟著秒數與幀率放大（下面的最少值）
constexpr size_t kMinVideoPackets = 2000;
constexpr size_t kMinAudioPackets = 4000;
constexpr double kAudioPacketsPerSec = 100.0;  // 10 ms 一包的編碼也裝得下
// §MEDIA-QUALITY：轉檔的串流不能重連（重連就是從頭再轉一次），斷線只等這麼久就交給呼叫端（換回原檔或重開一條）
constexpr uint64_t kLiveRetryNs = 3000000000ull;
// v4l2m2m 的 capture buffer：參考幀（HEVC／VP9 最多 8～16，實際片源多半 ≤ 6）＋幀佇列＋呈現端與 XrVideo 手上的
constexpr int kCaptureBuffers = 6 + MediaPipeline::kMaxFrames + 4;
// 連續這麼多次讀取錯誤（重連也救不回來）就放棄
constexpr int kMaxReadErrors = 40;
// 網址斷線：從最後一次讀到資料算起試這麼久才放棄（這段時間畫面上說明連線的狀況；使用者隨時可以離開）
constexpr uint64_t kNetRetryNs = 60000000000ull;
// 連續這麼多個封包解碼出錯就重開影像解碼器
constexpr int kMaxDecodeErrRun = 30;
// 聲音時鐘的平滑：每次回呼修正差距的這個比例；差距超過這麼多秒就直接對齊
constexpr double kClockGain = 0.05;
constexpr double kClockResetSec = 0.06;
// 補靜音一次寫這麼多（0.1 秒）：聲音一到、或發現影像也跳了，馬上就接得過去
constexpr int64_t kSilenceChunk = kOutRate / 10;
// 聲音的封包用完時，每隔這麼久看一次是不是這一段本來就沒有聲音；環狀緩衝剩不到 kHoleFillBelow 才補
constexpr int kHolePollMs = 50;
constexpr size_t kHoleFillBelow = kOutRate / 5;
// 缺口這麼長才記 log
constexpr double kGapLogSec = 0.5;

std::string avErr(int e)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, buf, sizeof(buf));
    return buf;
}

bool isNetworkUrl(const std::string& url)
{
    const size_t p = url.find("://");
    if (p == std::string::npos || p == 0) {
        return false;
    }
    return url.compare(0, p, "file") != 0;
}

enum AVPixelFormat drmGetFormat(AVCodecContext*, const enum AVPixelFormat* fmts)
{
    for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_DRM_PRIME) {
            return *p;
        }
    }
    for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; p++) {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(*p);
        if (d != nullptr && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            return *p;
        }
    }
    return fmts[0];
}

}  // namespace

uint64_t steadyNowNs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool fetchHostText(const MediaOptions& o, const std::string& url, int pin, size_t maxBytes, const std::atomic<bool>* abort,
                   std::string* body, int* avError)
{
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rw_timeout", "5000000", 0);
    av_dict_set(&opts, "max_redirects", "0", 0);  // §REVIEW-1224 S3-8：主機的分享端點不用轉址（同 hosthttprules.h）
    av_dict_set(&opts, "cert_file", o.tlsCertFile.c_str(), 0);
    av_dict_set(&opts, "key_file", o.tlsKeyFile.c_str(), 0);
    if (pin >= 0) {
        if (static_cast<size_t>(pin) >= o.tlsPins.size()) {
            // 指定了要用哪一組 pin 卻沒有：拒絕，不可以退回不驗
            av_dict_free(&opts);
            *avError = AVERROR(EINVAL);
            return false;
        }
        const MediaOptions::TlsPin& p = o.tlsPins[static_cast<size_t>(pin)];
        if (!playercert::pinFileUsable(p.caFile)) {
            av_dict_free(&opts);
            *avError = AVERROR(EINVAL);
            return false;
        }
        av_dict_set(&opts, "tls_verify", "1", 0);
        av_dict_set(&opts, "ca_file", p.caFile.c_str(), 0);
        const std::string verifyHost =
            playercert::ffmpegVerifyHost(p.verifyHost, playercert::isGnuTlsBackend(avformat_configuration()));
        av_dict_set(&opts, "verifyhost", verifyHost.c_str(), 0);
    }
    else {
        av_dict_set(&opts, "tls_verify", "0", 0);
    }
    AVIOInterruptCB cb = {};
    cb.callback = [](void* opaque) { return static_cast<const std::atomic<bool>*>(opaque)->load(std::memory_order_acquire) ? 1 : 0; };
    cb.opaque = const_cast<std::atomic<bool>*>(abort);
    AVIOContext* io = nullptr;
    const int e = avio_open2(&io, url.c_str(), AVIO_FLAG_READ, abort != nullptr ? &cb : nullptr, &opts);
    av_dict_free(&opts);
    *avError = e < 0 ? e : 0;
    if (e < 0 || io == nullptr) {
        return false;
    }
    body->clear();
    char buf[4096];
    for (;;) {
        const int n = avio_read(io, reinterpret_cast<unsigned char*>(buf), sizeof(buf));
        if (n <= 0 || body->size() > maxBytes) {
            break;
        }
        body->append(buf, static_cast<size_t>(n));
    }
    avio_closep(&io);
    return true;
}

// §VR-PLAYER（V3）：host 分享的檔案。不交給 FFmpeg 的 http 自己處理續傳：server 每次最多回 8 MB（舊主機），FFmpeg 把比要求短
// 的 206 當成連線中斷、用遞增的延遲重連，seek 時又會卡在沒讀完的舊連線上（2026-10-19 builder 實測 seek 要 5～10 秒或卡死）。
// 這裡自己當 AVIOContext：每一段明確要求「offset 到 offset＋目前段長」（http 的 offset／end_offset 選項，一段一條連線），
// 讀完這一段才開下一段；seek 只改位置，下一次讀的時候從新的位置開一段。
// §MEDIA-RANGE-STREAM：段長預設 8 MB；開場成功後問 /viple/media/roots，主機有宣告 <MediaRangeMax> 才放大（最多 64 MB）。
struct RangeReader {
    static constexpr int64_t kChunk = rangeprefetch::kChunk;  // 沒看到主機宣告時的每段大小
    static constexpr std::chrono::seconds kRetryFor {30};
    // §HOST-ASLEEP：送了喚醒封包之後從那一刻起改撐這麼久（主機從睡眠醒來到連得上約 35～40 秒）
    static constexpr std::chrono::seconds kRetryAfterWake {60};
    // 讀到一半卡這麼久才斷，也當成主機可能睡著了（睡著的主機不會把連線關掉，要等 rw_timeout）。
    // 馬上斷的多半是 server 關連線，重開一段就好
    static constexpr std::chrono::seconds kStallBeforeWake {5};
    std::string url;
    AVDictionary* base = nullptr;   // 每一段都用的選項（憑證、逾時…）
    AVIOInterruptCB interrupt = {};
    AVIOContext* sub = nullptr;     // 目前這一段
    int64_t pos = 0;                // 下一個要讀的位置
    int64_t subEnd = 0;             // 這一段的結尾（不含）
    int64_t subStart = 0;           // 這一段的開頭（算這一塊真正多長，預開門檻用）
    std::atomic<int64_t> chunk {kChunk};  // 目前每段最多要多少；背景執行緒看到主機宣告才放大（§MEDIA-RANGE-STREAM）
    int64_t size = -1;
    std::function<bool()> wakeHost; // §HOST-ASLEEP：見 MediaOptions::wakeHost
    bool wakeAsked = false;         // 這一次中斷已經叫過了；再讀到資料才重設（一次中斷只叫一次）
    int openError = 0;
    int pinUsed = -1;               // §MEDIA-QUALITY：驗過的是第幾組（轉檔的串流沿用同一組）

    // §MEDIA-PARALLEL：目前這段剩不到 kAhead 時，背景先把下一段連線開好（最多一條）。FFmpeg 的 avio 執行緒安全邊界
    // 是「同一個 AVIOContext 不要同時被兩個執行緒碰」：背景只開自己獨立的 AVIOContext，開好後在 mutex 下交給
    // 讀取執行緒，之後只有讀取執行緒用它。下面都由 pfMutex 保護；pfCancel／pfStopping 也給背景的 interrupt callback 讀。
    std::mutex pfMutex;
    std::condition_variable pfCv;
    bool pfBusy = false;            // 背景正在開一段
    bool pfResultReady = false;     // 背景開完了（成功或失敗都在 pfIo／pfError）
    int64_t pfReqOffset = 0;
    int64_t pfReqEnd = 0;
    int64_t pfOffset = 0;
    int64_t pfEnd = 0;
    int pfError = 0;
    AVIOContext* pfIo = nullptr;
    std::atomic<bool> pfCancel {false};
    std::atomic<bool> pfStopping {false};
    std::thread pfThread;           // 最後宣告：上面的欄位都建好才起執行緒

    RangeReader() :
        pfThread([this]() { prefetchLoop(); }) {}

    static int prefetchInterrupt(void* opaque)
    {
        auto* r = static_cast<RangeReader*>(opaque);
        if (r->pfCancel.load(std::memory_order_acquire) || r->pfStopping.load(std::memory_order_acquire)) {
            return 1;
        }
        return r->interrupted() ? 1 : 0;
    }

    // 背景執行緒：一次只開一段，開好（或失敗）放進 pfIo／pfError 等讀取執行緒拿；取消時直接關掉不交給別人。
    void prefetchLoop()
    {
        std::unique_lock<std::mutex> lk(pfMutex);
        bool asked = false;  // §MEDIA-RANGE-STREAM：每個播放只問一次
        for (;;) {
            pfCv.wait(lk, [this]() { return pfStopping.load(std::memory_order_acquire) || pfBusy; });
            if (pfStopping.load(std::memory_order_acquire)) {
                break;
            }
            const int64_t off = pfReqOffset;
            const int64_t end = pfReqEnd;
            lk.unlock();
            AVDictionary* o = nullptr;
            av_dict_copy(&o, base, 0);
            av_dict_set_int(&o, "offset", off, 0);
            av_dict_set_int(&o, "end_offset", end, 0);
            AVIOInterruptCB cb = {};
            cb.callback = &RangeReader::prefetchInterrupt;
            cb.opaque = this;
            AVIOContext* io = nullptr;
            const int e = avio_open2(&io, url.c_str(), AVIO_FLAG_READ, &cb, &o);
            av_dict_free(&o);
            lk.lock();
            if (pfStopping.load(std::memory_order_acquire) || pfCancel.load(std::memory_order_acquire)) {
                // 取消或收尾：不交出這條連線，下面解鎖後關掉
            }
            else {
                pfIo = io;
                pfOffset = off;
                pfEnd = end;
                pfError = e;
                pfResultReady = true;
                io = nullptr;
            }
            pfBusy = false;
            pfCv.notify_all();
            const bool ask = !asked && e >= 0 && !pfCancel.load(std::memory_order_acquire) && !pfStopping.load(std::memory_order_acquire);
            lk.unlock();
            if (io != nullptr) {
                avio_closep(&io);
            }
            if (ask) {
                // pfBusy 已經放掉：讀取執行緒拿得到剛開好的那一段，seek 也不必等這裡
                asked = queryChunk(cb);
            }
            lk.lock();
        }
    }

    // 丟掉背景正在開的或已經開好但還沒用到的那一段；回來之後背景是閒的
    void cancelPrefetch()
    {
        AVIOContext* io = nullptr;
        {
            std::unique_lock<std::mutex> lk(pfMutex);
            if (!pfBusy && !pfResultReady && pfIo == nullptr) {
                return;
            }
            pfCancel.store(true, std::memory_order_release);
            pfCv.notify_all();
            pfCv.wait(lk, [this]() { return !pfBusy; });
            io = pfIo;
            pfIo = nullptr;
            pfResultReady = false;
            pfError = 0;
            if (!pfStopping.load(std::memory_order_acquire)) {
                pfCancel.store(false, std::memory_order_release);
            }
        }
        if (io != nullptr) {
            avio_closep(&io);
        }
    }

    // 關站／解構：等背景執行緒真的結束（含中斷進行中的 avio_open2），再收掉它留下的連線
    void stopPrefetch()
    {
        AVIOContext* io = nullptr;
        {
            std::lock_guard<std::mutex> lk(pfMutex);
            pfStopping.store(true, std::memory_order_release);
            pfCancel.store(true, std::memory_order_release);
            pfCv.notify_all();
        }
        if (pfThread.joinable()) {
            pfThread.join();
        }
        {
            std::lock_guard<std::mutex> lk(pfMutex);
            io = pfIo;
            pfIo = nullptr;
            pfResultReady = false;
        }
        if (io != nullptr) {
            avio_closep(&io);
        }
    }

    void startPrefetch(int64_t off, int64_t end)
    {
        {
            std::lock_guard<std::mutex> lk(pfMutex);
            if (pfStopping.load(std::memory_order_acquire) || pfBusy || pfResultReady) {
                return;
            }
            pfReqOffset = off;
            pfReqEnd = end;
            pfBusy = true;
            pfCancel.store(false, std::memory_order_release);
        }
        pfCv.notify_all();
    }

    void maybeStartPrefetch()
    {
        const int64_t want = chunk.load(std::memory_order_acquire);
        if (sub == nullptr || !rangeprefetch::shouldStart(pos, subEnd, size, want, subStart)) {
            return;
        }
        const auto next = rangeprefetch::nextRange(subEnd, size, want);
        if (next.valid) {
            startPrefetch(next.offset, next.end);
        }
    }

    enum class PrefetchOutcome {
        None,
        Opened,
        Failed,
    };

    // 走到目前這段結尾時呼叫：背景還在開就等它（它有自己的 rw_timeout，取消時 interrupt 會叫它回來）；
    // 偏移對不上（seek 過）就不沿用。成功時關掉舊的 sub、換上預先開好的那一段。
    PrefetchOutcome takePrefetched(int64_t at, int* error)
    {
        std::unique_lock<std::mutex> lk(pfMutex);
        if (pfBusy && pfReqOffset == at) {
            pfCv.wait(lk, [this]() { return !pfBusy; });
        }
        if (!pfResultReady || !rangeprefetch::matches(pfOffset, at)) {
            return PrefetchOutcome::None;
        }
        AVIOContext* io = pfIo;
        pfIo = nullptr;
        const int64_t end = pfEnd;
        const int e = pfError;
        pfResultReady = false;
        pfError = 0;
        lk.unlock();
        if (io == nullptr || e < 0) {
            if (io != nullptr) {
                avio_closep(&io);
            }
            *error = e < 0 ? e : AVERROR(EIO);
            return PrefetchOutcome::Failed;
        }
        avio_closep(&sub);
        sub = io;
        openError = 0;
        if (size < 0) {
            const int64_t sz = avio_size(sub);
            if (sz > 0) {
                size = sz;
            }
        }
        subStart = at;
        subEnd = size > 0 ? std::min(size, end) : end;
        return PrefetchOutcome::Opened;
    }

    // host 有回 HTTP 狀態碼＝它醒著，檔案的問題喚醒也沒用
    static bool hostAnswered(int e)
    {
        return e == AVERROR_HTTP_BAD_REQUEST || e == AVERROR_HTTP_UNAUTHORIZED || e == AVERROR_HTTP_FORBIDDEN ||
               e == AVERROR_HTTP_NOT_FOUND || e == AVERROR_HTTP_OTHER_4XX || e == AVERROR_HTTP_SERVER_ERROR;
    }

    void askWake(std::chrono::steady_clock::time_point* giveUp)
    {
        if (wakeAsked || !wakeHost || interrupted()) {
            return;
        }
        wakeAsked = true;
        if (wakeHost()) {
            *giveUp = std::max(*giveUp, std::chrono::steady_clock::now() + kRetryAfterWake);
        }
    }

    bool interrupted() const
    {
        return interrupt.callback != nullptr && interrupt.callback(interrupt.opaque) != 0;
    }

    ~RangeReader()
    {
        stopPrefetch();
        avio_closep(&sub);
        av_dict_free(&base);
    }

    // §MEDIA-RANGE-STREAM：用同一組憑證問 /viple/media/roots 有沒有 <MediaRangeMax>。只在背景執行緒、第一次預先開好
    // 下一段之後問一次：開場不必多等這幾個往返，從再下一段起才放大。舊主機沒有這個元素（或問不到）就維持 8 MB；
    // 任何失敗都不影響播放。逾時壓在 1.5 秒：問的時候下一段要是剛好用完，再下一段得等它問完。離開時 cb 會叫它回來。
    bool queryChunk(const AVIOInterruptCB& cb)
    {
        const std::string roots = rangecaps::rootsUrl(url);
        if (roots.empty()) {
            return true;
        }
        AVDictionary* o = nullptr;
        av_dict_copy(&o, base, 0);
        av_dict_set(&o, "rw_timeout", "1500000", 0);
        AVIOContext* io = nullptr;
        const int e = avio_open2(&io, roots.c_str(), AVIO_FLAG_READ, &cb, &o);
        av_dict_free(&o);
        if (e < 0 || io == nullptr) {
            if (io != nullptr) {
                avio_closep(&io);
            }
            return cb.callback(cb.opaque) == 0;  // 被 seek 打斷的下次再問；其餘（舊主機、問不到）就不再問
        }
        std::string body;
        char buf[4096];
        while (body.size() <= 256 * 1024) {
            const int n = avio_read(io, reinterpret_cast<unsigned char*>(buf), sizeof(buf));
            if (n <= 0) {
                break;
            }
            body.append(buf, static_cast<size_t>(n));
        }
        avio_closep(&io);
        const auto declared = rangecaps::parseMaxChunk(body, 0);
        if (declared > 0) {
            // 比 8 MB 小的宣告不理會（主機本來就會自己截短）
            const auto use = std::max<int64_t>(declared, kChunk);
            chunk.store(use, std::memory_order_release);
            if (use != kChunk) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] shared video ranges up to %lld MB (declared by the PC)",
                            static_cast<long long>(use / (1024 * 1024)));
            }
        }
        return declared > 0 || cb.callback(cb.opaque) == 0;
    }

    bool openAt(int64_t at)
    {
        cancelPrefetch();
        avio_closep(&sub);
        AVDictionary* o = nullptr;
        av_dict_copy(&o, base, 0);
        const int64_t want = chunk.load(std::memory_order_acquire);
        const int64_t end = size > 0 ? std::min(size, at + want) : at + want;
        av_dict_set_int(&o, "offset", at, 0);
        av_dict_set_int(&o, "end_offset", end, 0);
        const int e = avio_open2(&sub, url.c_str(), AVIO_FLAG_READ, &interrupt, &o);
        av_dict_free(&o);
        openError = e;
        if (e < 0) {
            sub = nullptr;
            return false;
        }
        if (size < 0) {
            const int64_t sz = avio_size(sub);
            if (sz > 0) {
                size = sz;
            }
        }
        subStart = at;
        subEnd = size > 0 ? std::min(size, end) : end;
        return true;
    }

    // §VR-PLAYER-PIN：第一次連線，順便決定用哪一張主機憑證驗；之後每一段都沿用同一張（寫進 base）
    bool openFirst(const std::vector<MediaOptions::TlsPin>& pins)
    {
        if (pins.empty()) {
            av_dict_set(&base, "tls_verify", "0", 0);
            return openAt(0);
        }
        av_dict_set(&base, "tls_verify", "1", 0);
        const bool gnutls = playercert::isGnuTlsBackend(avformat_configuration());
        for (size_t i = 0; i < pins.size() && !interrupted(); i++) {
            if (!playercert::pinFileUsable(pins[i].caFile)) {
                // 有 pin 卻沒有憑證檔：這一組不能拿來驗，當成這一組失敗往下一組試
                openError = AVERROR(EIO);
                continue;
            }
            av_dict_set(&base, "ca_file", pins[i].caFile.c_str(), 0);
            const std::string verifyHost = playercert::ffmpegVerifyHost(pins[i].verifyHost, gnutls);
            av_dict_set(&base, "verifyhost", verifyHost.c_str(), 0);
            if (openAt(0)) {
                pinUsed = static_cast<int>(i);
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-PIN] the PC proved it holds its saved certificate (%d of %d)",
                            static_cast<int>(i) + 1, static_cast<int>(pins.size()));
                return true;
            }
            if (openError != AVERROR(EIO)) {
                break;  // 憑證驗不過回的是 EIO；連不上（逾時、拒絕連線）換一張也一樣，不要再等一輪
            }
        }
        if (openError == AVERROR(EIO)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER-PIN] the PC did not prove it holds its saved certificate, or the connection broke (tried %d)",
                        static_cast<int>(pins.size()));
        }
        else if (!interrupted()) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] cannot open the PC's shared file: %s", avErr(openError).c_str());
        }
        return false;
    }

    static int read(void* opaque, uint8_t* buf, int n)
    {
        RangeReader* r = static_cast<RangeReader*>(opaque);
        // 網路斷一下（頭盔 Wi-Fi 換基地台實測斷 13 秒）不要讓影片壞掉：開不了就每秒再試，最多撐 kRetryFor；
        // 使用者結束或 seek 時 interrupt 會讓這裡馬上返回
        // §HOST-ASLEEP：主機睡著了的話送一次喚醒封包，並且多等一下（askWake）
        auto giveUp = std::chrono::steady_clock::now() + kRetryFor;
        for (int attempt = 0;; attempt++) {
            if (r->size > 0 && r->pos >= r->size) {
                r->cancelPrefetch();
                return AVERROR_EOF;
            }
            if (attempt > 0) {
                if (r->interrupted() || std::chrono::steady_clock::now() >= giveUp) {
                    break;
                }
                if (attempt > 1) {
                    for (int i = 0; i < 10 && !r->interrupted(); i++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                }
            }
            if (r->sub == nullptr || r->pos >= r->subEnd) {
                bool opened = false;
                bool prefetchFailed = false;
                if (r->pos == r->subEnd) {
                    int prefetchError = 0;
                    const PrefetchOutcome outcome = r->takePrefetched(r->pos, &prefetchError);
                    if (outcome == PrefetchOutcome::Opened) {
                        opened = true;
                    }
                    else if (outcome == PrefetchOutcome::Failed) {
                        prefetchFailed = true;
                        avio_closep(&r->sub);
                        r->openError = prefetchError;
                    }
                }
                if (!opened && !prefetchFailed) {
                    opened = r->openAt(r->pos);
                }
                if (!opened) {
                    if (!hostAnswered(r->openError)) {
                        r->askWake(&giveUp);
                    }
                    if (attempt == 1) {
                        const auto left = std::chrono::duration_cast<std::chrono::seconds>(giveUp - std::chrono::steady_clock::now());
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] lost the PC's shared folder at %lld, retrying for up to %d s",
                                    static_cast<long long>(r->pos), static_cast<int>(std::max<int64_t>(left.count(), 0)));
                    }
                    continue;
                }
                if (attempt > 1) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] reconnected to the PC's shared folder after %d tries", attempt);
                }
            }
            r->maybeStartPrefetch();
            const int want = static_cast<int>(std::min<int64_t>(n, r->subEnd - r->pos));
            const auto readStart = std::chrono::steady_clock::now();
            const int got = avio_read_partial(r->sub, buf, want);
            if (got > 0) {
                r->pos += got;
                r->wakeAsked = false;
                r->maybeStartPrefetch();
                return got;
            }
            if (std::chrono::steady_clock::now() - readStart >= kStallBeforeWake) {
                r->askWake(&giveUp);
            }
            if (r->pos < r->subEnd) {
                // 這一段還沒讀完就斷了：預先開的是結尾之後的那一段，用不到，丢掉
                r->cancelPrefetch();
            }
            avio_closep(&r->sub);  // 這一段斷了或讀完了：下一圈用預先開好的或從目前位置再開一段
        }
        r->cancelPrefetch();
        return AVERROR(EIO);
    }

    // §MEDIA-SWITCH-FREE-LINK：先不讀了，把線路讓出來。只停讀不關連線的話，主機會繼續把這一段塞進系統的接收緩衝（好幾 MB），
    // 慢線路上新來源幾乎分不到頻寬。只能在讀取執行緒呼叫；之後再讀就從 pos 重開一段
    void release()
    {
        cancelPrefetch();
        avio_closep(&sub);
    }

    static int64_t seek(void* opaque, int64_t offset, int whence)
    {
        RangeReader* r = static_cast<RangeReader*>(opaque);
        if (whence & AVSEEK_SIZE) {
            return r->size > 0 ? r->size : AVERROR(ENOSYS);
        }
        whence &= ~AVSEEK_FORCE;
        int64_t np = whence == SEEK_SET ? offset : whence == SEEK_CUR ? r->pos + offset : (r->size > 0 ? r->size + offset : -1);
        if (np < 0) {
            return AVERROR(EINVAL);
        }
        if (np != r->pos) {
            r->cancelPrefetch();  // 跳轉後原本預開的那一段用不到（最多只有一條）
            avio_closep(&r->sub);  // 不在目前這一段的讀取位置上：下一次讀的時候開新的一段
            r->pos = np;
        }
        return np;
    }
};

struct MediaPipeline::Input {
    AVFormatContext* fmt = nullptr;
    bool eof = false;
    int64_t lastUs = INT64_MIN;  // 最近讀到的封包時間（兩條輸入時，先讀落後的那一條）
    int readErrors = 0;
    uint64_t lastOkNs = 0;       // 最近一次讀到封包（或跳轉、佇列滿了停完）的時刻
    RangeReader* reader = nullptr;  // §VR-PLAYER（V3）：自己的分段讀取（host 分享的檔案）
    AVIOContext* pb = nullptr;
    bool released = false;       // §MEDIA-SWITCH-FREE-LINK：轉檔串流的連線已經主動關掉；再要讀就當成斷線（不能從中間重開）
};

void MediaPipeline::PacketQueue::clear()
{
    for (PacketItem& it : q) {
        av_packet_free(&it.pkt);
    }
    q.clear();
    bytes = 0;
    durationSec = 0.0;
}

MediaPipeline::MediaPipeline() = default;

MediaPipeline::~MediaPipeline()
{
    close();
}

int MediaPipeline::interruptCb(void* opaque)
{
    // §REVIEW-1215 R056：不修——seek 不中斷進行中的網路讀取。用旗標中斷會連「上一次還在跑的 seek」一起打斷，
    // mkv／webm 第一次 seek 讀索引被打斷後 FFmpeg 把索引標成損壞、整場不能再正常 seek；被中斷後沿用同一個
    // AVFormatContext 也沒有實測過。要做得另外設計（只中斷 av_read_frame、不中斷 doSeek）並實機驗。
    return static_cast<MediaPipeline*>(opaque)->m_Abort.load(std::memory_order_acquire) ? 1 : 0;
}

void MediaPipeline::abort()
{
    m_Abort.store(true, std::memory_order_release);
    // 每一個等待的條件都在自己的鎖裡檢查 m_Abort：先拿一下那把鎖再叫醒，避免「剛檢查完、還沒睡」的那一條漏掉這次喚醒
    { std::lock_guard<std::mutex> lk(m_PktMutex); }
    { std::lock_guard<std::mutex> lk(m_FrameMutex); }
    { std::lock_guard<std::mutex> lk(m_AudioMutex); }
    m_PktCv.notify_all();
    m_DemuxCv.notify_all();
    m_FrameCv.notify_all();
    m_FrameSpaceCv.notify_all();
    m_AudioSpaceCv.notify_all();
}

bool MediaPipeline::openInput(Input& in, const std::string& url, std::string* error)
{
    in.fmt = avformat_alloc_context();
    if (in.fmt == nullptr) {
        *error = "avformat_alloc_context failed";
        return false;
    }
    in.fmt->interrupt_callback.callback = &MediaPipeline::interruptCb;
    in.fmt->interrupt_callback.opaque = this;
    AVDictionary* opts = nullptr;
    if (isNetworkUrl(url)) {
        // 網路來源：斷線自動重連、15 秒沒有資料就當成錯誤（不然會永遠卡在讀取）
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "rw_timeout", "15000000", 0);
        if (!m_Opt.userAgent.empty()) {
            av_dict_set(&opts, "user_agent", m_Opt.userAgent.c_str(), 0);
        }
        if (!m_Opt.httpHeaders.empty()) {
            av_dict_set(&opts, "headers", m_Opt.httpHeaders.c_str(), 0);
        }
        // 憑證只給影像來源那一個端點（playersession.cpp 檢查過的是它）；另外帶的音訊網址指到別台時照一般 https 連線
        const bool certHere = !m_Opt.tlsCertFile.empty() && playercert::sameEndpoint(url, m_Opt.url);
        if (!m_Opt.tlsCertFile.empty() && !certHere) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER] this input is not on the paired PC's endpoint; not presenting the client certificate to it");
        }
        if (certHere && m_Opt.liveStream) {
            // §MEDIA-QUALITY：主機轉檔的串流。一條連線讀到底（不要 Range、不要自動重連：重連＝主機從頭再轉一次）。
            // 主機用 tlsPins 的第一組驗（呼叫端只給原檔驗過的那一組）；沒有就不驗，同原檔的規則
            av_dict_set(&opts, "reconnect", "0", 0);
            av_dict_set(&opts, "reconnect_streamed", "0", 0);
            av_dict_set(&opts, "reconnect_on_network_error", "0", 0);
            av_dict_set(&opts, "seekable", "0", 0);
            // §MEDIA-CHUNK-EOF：FFmpeg 舊版 http_read_stream 在 chunked 沒有 Content-Length（filesize＝UINT64_MAX）時，
            // 收到結尾段關連線後下一次讀會誤回 EIO；開 multiple_requests 走 chunkend=1，任何版本都回 AVERROR_EOF
            av_dict_set(&opts, "multiple_requests", "1", 0);
            av_dict_set(&opts, "max_redirects", "0", 0);  // §REVIEW-1224 S3-8
            av_dict_set(&opts, "cert_file", m_Opt.tlsCertFile.c_str(), 0);
            av_dict_set(&opts, "key_file", m_Opt.tlsKeyFile.c_str(), 0);
            if (m_Opt.tlsPins.empty()) {
                av_dict_set(&opts, "tls_verify", "0", 0);
            }
            else {
                const MediaOptions::TlsPin& p = m_Opt.tlsPins[0];
                if (!playercert::pinFileUsable(p.caFile)) {
                    av_dict_free(&opts);
                    m_OpenAvError = AVERROR(EINVAL);
                    *error = "cannot verify the PC's saved certificate";
                    return false;
                }
                av_dict_set(&opts, "tls_verify", "1", 0);
                av_dict_set(&opts, "ca_file", p.caFile.c_str(), 0);
                const std::string verifyHost =
                    playercert::ffmpegVerifyHost(p.verifyHost, playercert::isGnuTlsBackend(avformat_configuration()));
                av_dict_set(&opts, "verifyhost", verifyHost.c_str(), 0);
            }
        }
        else if (certHere) {
            // host 的分享端點（V3）：server 用配對憑證驗我們，我們用配對時存下來的主機憑證驗它（§VR-PLAYER-PIN，openFirst）。
            // 讀取走 RangeReader（見上面）
            in.reader = new RangeReader();
            in.reader->url = url;
            in.reader->interrupt = in.fmt->interrupt_callback;
            in.reader->wakeHost = m_Opt.wakeHost;  // §HOST-ASLEEP
            av_dict_set(&in.reader->base, "cert_file", m_Opt.tlsCertFile.c_str(), 0);
            av_dict_set(&in.reader->base, "key_file", m_Opt.tlsKeyFile.c_str(), 0);
            av_dict_set(&in.reader->base, "rw_timeout", "15000000", 0);
            av_dict_set(&in.reader->base, "max_redirects", "0", 0);  // §REVIEW-1224 S3-8
            if (!in.reader->openFirst(m_Opt.tlsPins)) {
                m_OpenAvError = in.reader->openError;
                *error = "cannot connect to the PC's shared folder";
                return false;
            }
            m_PinUsed = in.reader->pinUsed;
            const int kBuf = 256 * 1024;
            in.pb = avio_alloc_context(static_cast<unsigned char*>(av_malloc(kBuf)), kBuf, 0, in.reader, &RangeReader::read,
                                       nullptr, &RangeReader::seek);
            in.fmt->pb = in.pb;
            in.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
            av_dict_free(&opts);  // 這些是給 http 的；自訂讀取時 demuxer 用不到
        }
    }
    int e = avformat_open_input(&in.fmt, url.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (e < 0) {
        in.fmt = nullptr;  // avformat_open_input 失敗時已經釋放
        m_OpenAvError = e;  // §MEDIA-QUALITY：轉檔端點的 404／409／503 要分得出來
        *error = "cannot open the video (" + avErr(e) + ")";
        return false;
    }
    e = avformat_find_stream_info(in.fmt, nullptr);
    if (e < 0) {
        *error = "cannot read the stream information (" + avErr(e) + ")";
        return false;
    }
    return true;
}

bool MediaPipeline::open(const MediaOptions& options, std::string* error)
{
    m_Opt = options;
    m_Volume.store(std::clamp(options.volume, 0.0f, 2.0f), std::memory_order_relaxed);
    avformat_network_init();
    // §REVIEW-1215 R056：重開前把整場狀態歸零，原本 m_Fatal、m_Stats、m_ClockErrMaxMs、m_Paused 會沿用上一場
    // §REVIEW-1215 R056：不修——m_Info（hints／title 等）不在這裡清空、沿用上一場直到被新值蓋掉：換畫質途中結束時
    // 收尾會讀到被清空的片長，把觀看紀錄的片長存成 0
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_Fatal.clear();
        m_ConnectionLost.store(false);
        m_Stats = Stats();
    }
    {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        m_ClockErrMaxMs = 0.0f;
    }
    m_Paused.store(options.startPaused, std::memory_order_release);  // §MEDIA-QUALITY：預先緩衝的來源一開始就停著
    m_VideoHw.store(false, std::memory_order_release);
    m_VideoV4l2m2m.store(false, std::memory_order_release);
#if defined(__ANDROID__)
    m_AhbActive = false;
    m_AhbGotFirst = false;
    m_AhbPairing.reset();  // m_Ahb 本體在 close() 收（open() 前應該是空的）
#endif
    m_OpenAvError = 0;
    m_PinUsed = -1;

    m_Network = isNetworkUrl(options.url);
    m_Inputs.push_back(new Input());
    if (!openInput(*m_Inputs[0], options.url, error)) {
        return false;
    }
    AVFormatContext* fmt0 = m_Inputs[0]->fmt;
    m_VideoStream = av_find_best_stream(fmt0, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (m_VideoStream >= 0 && (fmt0->streams[m_VideoStream]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        m_VideoStream = -1;  // 音樂檔的封面圖不是影像
    }
    if (m_VideoStream >= 0) {
        m_VideoInput = 0;
    }
    if (options.enableAudio) {
        if (!options.audioUrl.empty()) {
            m_Inputs.push_back(new Input());
            if (!openInput(*m_Inputs[1], options.audioUrl, error)) {
                *error = "audio: " + *error;
                return false;
            }
            m_AudioStream = av_find_best_stream(m_Inputs[1]->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
            if (m_AudioStream >= 0) {
                m_AudioInput = 1;
            }
        }
        else {
            m_AudioStream = av_find_best_stream(fmt0, AVMEDIA_TYPE_AUDIO, -1, m_VideoStream, nullptr, 0);
            if (m_AudioStream >= 0) {
                m_AudioInput = 0;
            }
        }
    }
    if (m_VideoStream < 0) {
        *error = "the file has no video stream";
        return false;
    }

    // ── 資訊 ──
    // §REVIEW-1213 H24：重開到沒有音軌的來源時不能留著上一場的 hasAudio＝true（純影像時鐘就不會啟動）
    m_Info.hasAudio = false;
    m_Info.audioCodec.clear();
    AVStream* vs = fmt0->streams[m_VideoStream];
    const AVCodecParameters* vp = vs->codecpar;
    m_Info.hasVideo = true;
    m_Info.width = vp->width;
    m_Info.height = vp->height;
    const AVRational sar = av_guess_sample_aspect_ratio(fmt0, vs, nullptr);
    const double sarV = sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0;
    m_Info.frameAspect = vp->height > 0 ? static_cast<float>(vp->width * sarV / vp->height) : 16.0f / 9.0f;
    const AVRational fr = av_guess_frame_rate(fmt0, vs, nullptr);
    m_Info.fps = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 0.0;
    m_Info.container = fmt0->iformat != nullptr && fmt0->iformat->name != nullptr ? fmt0->iformat->name : "?";
    m_Info.videoCodec = avcodec_get_name(vp->codec_id);
    const char* prof = avcodec_profile_name(vp->codec_id, vp->profile);
    m_Info.videoProfile = prof != nullptr ? prof : "";
    const AVPixFmtDescriptor* pd = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(vp->format));
    m_Info.videoBits = pd != nullptr ? pd->comp[0].depth : 8;
    m_Info.durationSec = fmt0->duration > 0 ? static_cast<double>(fmt0->duration) / AV_TIME_BASE : 0.0;
    if (options.durationHintSec > 0.0 && (options.liveStream || m_Info.durationSec <= 0.0)) {
        m_Info.durationSec = options.durationHintSec;  // §MEDIA-QUALITY：轉檔串流的片長照原檔（邊轉邊寫的 Matroska 沒有片長）
    }
    m_Info.seekable = !options.liveStream && m_Info.durationSec > 0.0 && (fmt0->pb == nullptr || (fmt0->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 ||
                                                   std::strcmp(m_Info.container.c_str(), "hls") == 0);
    const AVDictionaryEntry* t = av_dict_get(fmt0->metadata, "title", nullptr, 0);
    if (t != nullptr && t->value != nullptr) {
        m_Info.title = t->value;
    }
    m_VideoTb = av_q2d(vs->time_base);
    // 360°／立體中繼資料（§VR-PLAYER-DETECT 起和格式探測共用一份：formatprobe.cpp 的 readHints，多了魚眼、立方體、MV-HEVC）
    playerprobe::readHints(vs, &m_Info.hints);
    if (m_AudioStream >= 0) {
        AVStream* as = m_Inputs[static_cast<size_t>(m_AudioInput)]->fmt->streams[m_AudioStream];
        m_Info.hasAudio = true;
        m_Info.audioCodec = avcodec_get_name(as->codecpar->codec_id);
        m_AudioTb = av_q2d(as->time_base);
    }

    // ── 解碼器 ──
    if (!openVideoDecoder(options.hwDecode, error)) {
        return false;
    }
    if (m_AudioStream >= 0) {
        std::string aerr;
        if (!openAudioDecoder(&aerr) || !openAudioDevice(&aerr)) {
            // 聲音開不起來不擋播放：當成沒有聲音的片
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] audio disabled: %s", aerr.c_str());
            avcodec_free_context(&m_AudioCtx);
            m_AudioStream = -1;
            m_AudioInput = -1;
            m_Info.hasAudio = false;
        }
    }

    // 起始位置
    if (options.startSec > 0.0 && m_Info.seekable) {
        m_SeekReq = true;
        m_SeekTarget = std::min(options.startSec, std::max(0.0, m_Info.durationSec - 1.0));
        m_SeekSerial = 0;
        m_PausedAt = m_SeekTarget;
        m_DropBefore = m_SeekTarget;
        m_DropSerial = 0;
        m_AudioDropBefore = m_SeekTarget;
        m_AudioDropSerial = 0;
    }
    else if (options.liveStream && options.startSec > 0.0) {
        // §MEDIA-QUALITY：轉檔串流本來就從 startSec 開始，不必跳轉；起點之前的幀（主機從關鍵幀開始轉的話）丟掉，接得剛好
        m_PausedAt = options.startSec;
        m_DropBefore = options.startSec;
        m_DropSerial = 0;
        m_AudioDropBefore = options.startSec;
        m_AudioDropSerial = 0;
    }

    // §VR-PLAYER-BUF：容器寫的平均碼率（檔案大小 ÷ 片長；兩條輸入加起來），讀到的還不夠多時當成影片需要的速率
    double averageMbps = 0.0;
    for (const Input* in : m_Inputs) {
        averageMbps += in->fmt->bit_rate > 0 ? static_cast<double>(in->fmt->bit_rate) / 1e6 : 0.0;
    }
    m_Rate.reset(averageMbps, steadyNowNs());

    m_Opened = true;
    m_DemuxThread = std::thread([this] { demuxThread(); });
    m_VideoThread = std::thread([this] { videoThread(); });
    if (m_Info.hasAudio) {
        m_AudioThread = std::thread([this] { audioThread(); });
        SDL_PauseAudioDevice(m_AudioDev, 0);
    }
    return true;
}

bool MediaPipeline::openVideoDecoder(bool allowHw, std::string* error, bool allowAhb)
{
    AVStream* vs = m_Inputs[0]->fmt->streams[m_VideoStream];
    const AVCodecParameters* vp = vs->codecpar;
#if !defined(__ANDROID__)
    (void)allowAhb;
#endif
    struct Candidate {
        const AVCodec* codec;
        bool ahb;  // §VR-PLAYER-AHB：這個候選要輸出到 AImageReader surface
    };
    std::vector<Candidate> candidates;
#if defined(__ANDROID__)
    // Quest：MediaCodec 硬解（FFmpeg 已開 mediacodec）。先試輸出到 AImageReader surface：畫面以
    // AHardwareBuffer 進既有的 XrVideo AHB 路徑，4K／8K 影片不再每張複製一次到系統記憶體。
    // surface 建不起來、codec 不吃 surface、或色彩中繼資料不在 AHB 那條能對齊的範圍內，就自動退回
    // 原本不給 surface 的開法（FFmpeg 輸出 NV12／YUV420P，XrVideo 軟體上傳），影片照樣能播。
    // 10-bit 維持現況，不進硬解（m_Info.videoBits <= 8 這個條件不變）。
    const bool mcOk = allowHw && m_Info.videoBits <= 8 &&
                      (vp->codec_id == AV_CODEC_ID_H264 || vp->codec_id == AV_CODEC_ID_HEVC ||
                       vp->codec_id == AV_CODEC_ID_AV1 || vp->codec_id == AV_CODEC_ID_VP9);
    if (mcOk) {
        const std::string name = std::string(avcodec_get_name(vp->codec_id)) + "_mediacodec";
        if (const AVCodec* c = avcodec_find_decoder_by_name(name.c_str())) {
            if (allowAhb && m_Ahb == nullptr && vp->width > 0 && vp->height > 0 &&
                playerahb::ahbColorOk(vp->color_space)) {
                auto* surf = new AhbSurface();
                const int maxImages = playerahb::maxImagesForQueue(kMaxFrames);
                if (surf->create(vp->width, vp->height, maxImages)) {
                    m_Ahb = surf;
                    candidates.push_back({c, true});
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-PLAYER-AHB] using AImageReader surface (%s %dx%d, maxImages=%d)", name.c_str(),
                                vp->width, vp->height, maxImages);
                }
                else {
                    delete surf;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-PLAYER-AHB] AImageReader surface unavailable (%dx%d); using system-memory decode",
                                vp->width, vp->height);
                }
            }
            else if (allowAhb && m_Ahb == nullptr) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PLAYER-AHB] not using the AImageReader surface (size=%dx%d colorSpace=%d); "
                            "using system-memory decode",
                            vp->width, vp->height, vp->color_space);
            }
            candidates.push_back({c, false});
        }
    }
#elif defined(__linux__)
    // 頭盔的硬體解碼器（iris）：H.264／HEVC 8-bit、VP9 profile 0；10-bit 實際用不了（vr 文件：Frame 解不了 Main10）
    const bool hwOk = allowHw && m_Info.videoBits <= 8 &&
                      (vp->codec_id == AV_CODEC_ID_H264 || vp->codec_id == AV_CODEC_ID_HEVC ||
                       (vp->codec_id == AV_CODEC_ID_VP9 && vp->profile <= 0));
    if (hwOk) {
        const std::string name = std::string(avcodec_get_name(vp->codec_id)) + "_v4l2m2m";
        if (const AVCodec* c = avcodec_find_decoder_by_name(name.c_str())) {
            candidates.push_back({c, false});
        }
    }
#else
    (void)allowHw;
#endif
    if (vp->codec_id == AV_CODEC_ID_AV1) {
        if (const AVCodec* c = avcodec_find_decoder_by_name("libdav1d")) {
            candidates.push_back({c, false});
        }
    }
    if (const AVCodec* c = avcodec_find_decoder(vp->codec_id)) {
        candidates.push_back({c, false});
    }
    std::string why;
    for (const Candidate& cand : candidates) {
        const AVCodec* codec = cand.codec;
        const bool useAhb = cand.ahb;
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if (ctx == nullptr) {
            continue;
        }
        avcodec_parameters_to_context(ctx, vp);
        ctx->pkt_timebase = vs->time_base;
        AVDictionary* opts = nullptr;
        const bool m2m = std::strstr(codec->name, "_v4l2m2m") != nullptr;
        const bool mc = std::strstr(codec->name, "_mediacodec") != nullptr;
        bool ahbSetupFailed = false;  // §VR-PLAYER-AHB：surface 設定失敗（下面收尾在開檔結果分岔處）
        if (m2m) {
            ctx->get_format = drmGetFormat;
            ctx->pix_fmt = AV_PIX_FMT_DRM_PRIME;
            ctx->thread_count = 1;
            av_dict_set_int(&opts, "num_capture_buffers", kCaptureBuffers, 0);
            av_dict_set_int(&opts, "num_output_buffers", 8, 0);
        }
        else if (mc) {
            // MediaCodec 自己有一條執行緒；不要讓 FFmpeg 的 frame/slice 多執行緒再拆
            ctx->thread_count = 1;
            if (useAhb) {
                // §VR-PLAYER-AHB：跟 PCVR XrAhbBackend::prepareDecoderContext 同一份設定，
                // 把解碼器輸出導到共用的 AImageReader surface（而不是 FFmpeg 自己拷貝到系統記憶體）
#if defined(__ANDROID__)
                AVMediaCodecContext* mcCtx = av_mediacodec_alloc_context();
                if (mcCtx == nullptr) {
                    ahbSetupFailed = true;
                }
                else {
                    const int rc = av_mediacodec_default_init(ctx, mcCtx, m_Ahb->surface());
                    if (rc < 0) {
                        // FFmpeg 的 av_mediacodec_default_init 只有成功時才把 mc 掛到 hwaccel_context，失敗用 av_free（同 PCVR 那段的註解）
                        av_free(mcCtx);
                        ahbSetupFailed = true;
                        why += std::string(codec->name) + ": surface init " + avErr(rc) + "; ";
                    }
                }
#endif
            }
            // FFmpeg 的 hevc/h264 mediacodec set_extradata 對 extradata==null＋size==0 會進 assert（同 PCVR 那段）：
            // 這顆解碼器在兩條路徑都有同樣的風險，原本不給 surface 的開法沒這段是因為檔案幾乎都有 extradata，補上不會改變行為
            if (ctx->extradata == nullptr && ctx->extradata_size == 0) {
                ctx->extradata = static_cast<uint8_t*>(av_mallocz(AV_INPUT_BUFFER_PADDING_SIZE));
            }
        }
        else {
            ctx->thread_count = 0;  // 自動：CPU 數
            ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        if (ahbSetupFailed) {
            avcodec_free_context(&ctx);
#if defined(__ANDROID__)
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER-AHB] surface decode (%s) failed to open; using system-memory decode", codec->name);
            delete m_Ahb;  // codec 已關（context 已放）→ reader 可以收
            m_Ahb = nullptr;
#endif
            continue;
        }
        const int e = avcodec_open2(ctx, codec, &opts);
        av_dict_free(&opts);
        if (e < 0) {
            why += std::string(codec->name) + ": " + avErr(e) + "; ";
            avcodec_free_context(&ctx);
#if defined(__ANDROID__)
            if (useAhb) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-PLAYER-AHB] surface decode (%s) failed to open (%s); using system-memory decode",
                            codec->name, avErr(e).c_str());
                delete m_Ahb;  // codec 已關 → reader 可以收
                m_Ahb = nullptr;
            }
#endif
            continue;
        }
        m_VideoCtx = ctx;
        // §REVIEW-1215 R056：解碼執行緒退回軟解時會再呼叫這裡，不可以在執行緒還跑著時改寫 m_Info；只有 open() 期間才更新
        m_VideoHw.store(m2m || mc, std::memory_order_release);
        m_VideoV4l2m2m.store(m2m, std::memory_order_release);
#if defined(__ANDROID__)
        m_AhbActive = useAhb;
        m_AhbGotFirst = false;
        m_AhbPairing.reset();
        if (!useAhb && m_Ahb != nullptr) {
            delete m_Ahb;  // 走到系統記憶體候選了，surface 不再需要（正常走不到這裡，前面的失敗路徑已清）
            m_Ahb = nullptr;
        }
#endif
        if (!m_Opened) {
            m_Info.decoder = codec->name;
        }
        if (m2m && vp->codec_id == AV_CODEC_ID_VP9) {
            // VP9 的「超級幀」（一包裡一張隱藏的參考幀＋一張要顯示的幀，YouTube 的串流幾乎每包都是）拆成一包一張再給硬體
            // 解碼器：iris 吃整包時會多吐出隱藏的那張（時間戳和前一張相同），從片中 seek 之後還會一直出錯
            const AVBitStreamFilter* bf = av_bsf_get_by_name("vp9_superframe_split");
            if (bf != nullptr && av_bsf_alloc(bf, &m_VideoBsf) >= 0) {
                avcodec_parameters_copy(m_VideoBsf->par_in, vp);
                m_VideoBsf->time_base_in = vs->time_base;
                if (av_bsf_init(m_VideoBsf) < 0) {
                    av_bsf_free(&m_VideoBsf);
                }
            }
        }
        return true;
    }
    *error = std::string("no usable decoder for ") + avcodec_get_name(vp->codec_id) + (why.empty() ? "" : " (" + why + ")");
    return false;
}

bool MediaPipeline::openAudioDecoder(std::string* error)
{
    AVStream* as = m_Inputs[static_cast<size_t>(m_AudioInput)]->fmt->streams[m_AudioStream];
    const AVCodec* codec = avcodec_find_decoder(as->codecpar->codec_id);
    if (codec == nullptr) {
        *error = std::string("no decoder for ") + avcodec_get_name(as->codecpar->codec_id);
        return false;
    }
    m_AudioCtx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(m_AudioCtx, as->codecpar);
    m_AudioCtx->pkt_timebase = as->time_base;
    const int e = avcodec_open2(m_AudioCtx, codec, nullptr);
    if (e < 0) {
        *error = std::string("avcodec_open2(") + codec->name + "): " + avErr(e);
        return false;
    }
    return true;
}

bool MediaPipeline::openAudioDevice(std::string* error)
{
    // §REVIEW-1213 H12：播放器整個行程只拿一次 SDL_INIT_AUDIO 參照、永不 Quit（交給行程結束的 SDL_Quit）。
    // 原本每場 close() 都 SDL_CloseAudioDevice → SDL_QuitSubSystem(AUDIO)，沒有別人握著參照時子系統真的被拆掉，
    // 正是 sdlaud.cpp 解構子記錄過的 SDL3 當機序列（SDL 內部還留著已關閉裝置的參照，worker 之後在已釋放的裝置上鎖）
    {
        static std::mutex s_AudioInitLock;
        static bool s_AudioInited = false;
        std::lock_guard<std::mutex> lk(s_AudioInitLock);
        if (!s_AudioInited) {
            if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
                *error = std::string("SDL audio: ") + SDL_GetError();
                return false;
            }
            s_AudioInited = true;
        }
    }
    SDL_AudioSpec want = {}, have = {};
    want.freq = kOutRate;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = &MediaPipeline::sdlAudioCallback;
    want.userdata = this;
    m_AudioDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (m_AudioDev == 0) {
        *error = std::string("SDL_OpenAudioDevice: ") + SDL_GetError();
        return false;  // §REVIEW-1213 H12：不 Quit（見上）
    }
    m_DevBufferFrames = have.samples > 0 ? have.samples : 1024;
    m_Ring.assign(kRingFrames * 2, 0.0f);
    return true;
}

bool MediaPipeline::probeStillsFrom(const MediaOptions& options, const playerprobe::Params& params, playerprobe::Result* out,
                                    std::string* error)
{
    m_Opt = options;
    avformat_network_init();
    m_Inputs.push_back(new Input());
    if (!openInput(*m_Inputs[0], options.url, error)) {
        return false;
    }
    AVFormatContext* fmt = m_Inputs[0]->fmt;
    const int vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        *error = "no video stream";
        return false;
    }
    playerprobe::Params pp = params;
    pp.abort = &m_Abort;
    const bool ok = playerprobe::probeStills(fmt, vs, pp, out);
    if (!ok) {
        *error = out->note;
    }
    return ok;
}

void MediaPipeline::close()
{
    if (!m_Opened && m_Inputs.empty()) {
        return;
    }
    abort();
    if (m_AudioDev != 0) {
        SDL_PauseAudioDevice(m_AudioDev, 1);
    }
    for (std::thread* t : {&m_DemuxThread, &m_VideoThread, &m_AudioThread}) {
        if (t->joinable()) {
            t->join();
        }
    }
    if (m_AudioDev != 0) {
        SDL_CloseAudioDevice(m_AudioDev);
        m_AudioDev = 0;
        // §REVIEW-1213 H12：只關裝置，不 SDL_QuitSubSystem(SDL_INIT_AUDIO)（見 openAudioDevice）
    }
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        m_VideoQ.clear();
        m_AudioQ.clear();
    }
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        for (FrameItem& f : m_Frames) {
            av_frame_free(&f.frame);
        }
        m_Frames.clear();
    }
    avcodec_free_context(&m_VideoCtx);
#if defined(__ANDROID__)
    // §VR-PLAYER-AHB：關閉順序＝先停執行緒（上面 join 完）、放掉幀佇列裡所有 AImage（上面）、
    // 關 codec（上一行）、最後刪 reader。退回系統記憶體路徑時留下的舊 surface 一起在這收，
    // 所以 m_AhbRetired 裡的物件活到這裡為止（佇列裡的幀可能還指著它們的影像）
    delete m_Ahb;
    m_Ahb = nullptr;
    m_AhbActive = false;
    m_AhbGotFirst = false;
    m_AhbPairing.reset();
    for (AhbSurface* surf : m_AhbRetired) {
        delete surf;
    }
    m_AhbRetired.clear();
#endif
    av_bsf_free(&m_VideoBsf);
    avcodec_free_context(&m_AudioCtx);
    swr_free(&m_Swr);
    for (Input* in : m_Inputs) {
        if (in->fmt != nullptr) {
            avformat_close_input(&in->fmt);  // 自訂讀取（AVFMT_FLAG_CUSTOM_IO）時不會關 pb
        }
        if (in->pb != nullptr) {
            av_freep(&in->pb->buffer);
            avio_context_free(&in->pb);
        }
        delete in->reader;
        delete in;
    }
    m_Inputs.clear();
    m_Opened = false;
    // §REVIEW-1213 H24：每一場播放的狀態全部歸零。原本 m_Serial 只在 seek() 遞增、從不歸零，重開後 demuxThread 從
    // serial＝0 送封包，解碼端拿 m_Serial（上一場 seek 過的 N）比對就全部丟掉：seek 過再換畫質，畫面停住、沒有聲音。
    // 三條執行緒都已經 join，這裡沒有人在讀
    // §REVIEW-1215 R056：m_Fatal、m_Stats、m_ClockErrMaxMs、m_Paused 也要歸零，原本殘留上一場狀態
    // （m_Info 不清空：close() 後、甚至重開失敗後，呼叫端還會讀 info() 例如寫片長）
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_Fatal.clear();
        m_ConnectionLost.store(false);
        m_Stats = Stats();
    }
    m_Serial.store(0);
    m_VideoInput = m_VideoStream = -1;
    m_AudioInput = m_AudioStream = -1;
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        m_SeekReq = false;
        m_SeekTarget = 0.0;
        m_SeekSerial = 0;
        m_DemuxEof = false;
        resetReadMarksLocked();
        m_QueueLimitSec = playerbuffer::kQueueSec;
        m_QueueLimitBytes = static_cast<int64_t>(playerquality::kMinQueueBytes);
        m_MaxVideoPackets = kMinVideoPackets;
        m_MaxAudioPackets = kMinAudioPackets;
        m_ReadUntilSec = playerbuffer::kUnknown;
        m_ReleaseLive = false;
        m_TsOffsetSec = playerbuffer::kUnknown;
        m_Rate = playerbuffer::RateMeter();
    }
    m_Gate.reset();
    m_Hold.store(false);
    m_LinkShared = false;
    m_LinkSharedEndNs = 0;
    m_VideoHw.store(false, std::memory_order_release);
    m_VideoV4l2m2m.store(false, std::memory_order_release);
    m_Paused.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        m_VideoEof = false;
        m_DecodedEndSec = playerbuffer::kUnknown;
        m_DropBefore = -1.0;
        m_DropSerial = -1;
    }
    {
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        m_RingRead = m_RingFill = 0;
        m_RingReadPts = 0.0;
        m_RingSerial = -1;
        m_AudioEof = false;
        m_AudioDropBefore = -1.0;
        m_AudioDropSerial = -1;
        m_StartGate = false;
    }
    {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        m_ClockRunning = false;
        m_AnchorSteadyNs = 0;
        m_AnchorMedia = 0.0;
        m_ClockSerial = -1;
        m_PausedAt = 0.0;
        m_ClockErrMaxMs = 0.0f;  // §REVIEW-1215 R056：上一場的最大時鐘誤差不可留到下一場
    }
    // 關完可以再 open 一次（例：網站給的影像網址被拒，重新解析後再開）
    m_Abort.store(false, std::memory_order_release);
}

// ── 封包佇列 ──

void MediaPipeline::pushPacket(PacketQueue& pq, AVPacket* pkt, int serial, double durSec)
{
    PacketItem it;
    it.pkt = pkt;
    it.serial = serial;
    it.durSec = durSec;
    pq.q.push_back(it);
    if (pkt != nullptr) {
        pq.bytes += pkt->size;
        pq.durationSec += durSec;
    }
}

MediaPipeline::Pop MediaPipeline::popPacket(PacketQueue& pq, PacketItem* out, std::condition_variable& cv, int timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_PktMutex);
    const auto ready = [&] { return m_Abort.load() || !pq.q.empty(); };
    const bool done = &pq == &m_VideoQ ? m_VideoDone : m_AudioDone;
    if (timeoutMs > 0 && !done) {
        if (!cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), ready)) {
            return Pop::Timeout;
        }
    }
    else {
        cv.wait(lk, ready);
    }
    if (m_Abort.load()) {
        return Pop::Abort;
    }
    *out = pq.q.front();
    pq.q.pop_front();
    if (out->pkt != nullptr) {
        pq.bytes -= out->pkt->size;
        pq.durationSec = std::max(0.0, pq.durationSec - out->durSec);
    }
    lk.unlock();
    m_DemuxCv.notify_one();
    return Pop::Item;
}

void MediaPipeline::resetReadMarksLocked()
{
    m_DemuxFull = false;
    m_VideoFirstSec = m_VideoEndSec = m_AudioEndSec = playerbuffer::kUnknown;
    m_VideoJumpFrom = m_VideoJumpTo = playerbuffer::kUnknown;
    m_VideoDone = m_AudioDone = false;
}

void MediaPipeline::doSeek(double sec, int serial)
{
    const int64_t ts = static_cast<int64_t>(sec * AV_TIME_BASE);
    const uint64_t t0 = steadyNowNs();
    for (Input* in : m_Inputs) {
        if (in->fmt->pb != nullptr) {
            in->fmt->pb->error = 0;  // 跳轉之前的讀取錯誤不算（見 demuxThread 分辨片尾與斷線的地方）
        }
        // 往前找關鍵幀（max_ts＝目標），之後精準 seek 把目標之前的幀丟掉
        const int e = avformat_seek_file(in->fmt, -1, INT64_MIN, ts, ts, 0);
        if (e < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] seek to %.2f s failed: %s", sec, avErr(e).c_str());
        }
        in->eof = false;
        in->lastUs = INT64_MIN;
        in->readErrors = 0;
        in->lastOkNs = steadyNowNs();
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] seek to %.2f s: demuxer seek took %llu ms", sec,
                static_cast<unsigned long long>((steadyNowNs() - t0) / 1000000ull));
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        m_VideoQ.clear();
        m_AudioQ.clear();
        PacketItem flush;
        flush.serial = serial;
        flush.flush = true;
        m_VideoQ.q.push_back(flush);
        if (m_Info.hasAudio) {
            m_AudioQ.q.push_back(flush);
        }
        m_DemuxEof = false;
        resetReadMarksLocked();
        m_Rate.restart(steadyNowNs());
    }
    m_PktCv.notify_all();
}

void MediaPipeline::demuxThread()
{
    int serial = 0;
    AVPacket* pkt = av_packet_alloc();
    for (Input* in : m_Inputs) {
        in->lastOkNs = steadyNowNs();
    }
    while (!m_Abort.load()) {
        // seek 要求
        bool doIt = false;
        double target = 0.0;
        {
            std::lock_guard<std::mutex> lk(m_PktMutex);
            if (m_SeekReq) {
                m_SeekReq = false;
                doIt = true;
                target = m_SeekTarget;
                serial = m_SeekSerial;
            }
        }
        if (doIt) {
            doSeek(target, serial);
            continue;
        }
        // 佇列滿了就等（或等 seek）
        {
            std::unique_lock<std::mutex> lk(m_PktMutex);
            // §MEDIA-QUALITY：換來源時舊的讀到交接點就停，線路讓給新來源
            const auto untilReached = [&] {
                return std::isfinite(m_ReadUntilSec) && m_VideoEndSec >= m_ReadUntilSec &&
                       (!m_Info.hasAudio || m_AudioEndSec >= m_ReadUntilSec || m_AudioDone);
            };
            const auto ready = [&] {
                if (m_Abort.load() || m_SeekReq) {
                    return true;
                }
                const int64_t bytes = m_VideoQ.bytes + m_AudioQ.bytes;
                const bool videoFull = m_VideoQ.durationSec > m_QueueLimitSec || m_VideoQ.q.size() > m_MaxVideoPackets;
                const bool audioFull = !m_Info.hasAudio || m_AudioQ.durationSec > m_QueueLimitSec || m_AudioQ.q.size() > m_MaxAudioPackets;
                // 兩條都滿、或位元組超過上限才等；只有一條滿時繼續讀（另一條可能很稀疏）
                return !(untilReached() || bytes > m_QueueLimitBytes || (videoFull && audioFull));
            };
            if (!ready()) {
                // §VR-PLAYER-BUF：停下來不讀的時間不算進「收到多快」；閘門看到滿了就不再等
                m_DemuxFull = true;
                m_Rate.idle(steadyNowNs());
                bool released = false;
                while (!ready()) {
                    if (!released && untilReached()) {
                        released = true;
                        const bool live = m_Opt.liveStream && m_ReleaseLive;
                        lk.unlock();
                        for (Input* in : m_Inputs) {
                            if (in->reader != nullptr) {
                                in->reader->release();
                            }
                            else if (live && !in->released) {
                                in->released = true;
                                avio_closep(&in->fmt->pb);
                            }
                        }
                        lk.lock();
                        continue;
                    }
                    m_DemuxCv.wait(lk, [&] { return ready() || (!released && untilReached()); });
                }
                m_Rate.busy(steadyNowNs());
                m_DemuxFull = false;
                // 停著不讀（例如暫停好幾分鐘）不是斷線：斷線重試的 60 秒從現在起算
                for (Input* in : m_Inputs) {
                    in->lastOkNs = steadyNowNs();
                }
            }
            if (m_Abort.load()) {
                break;
            }
            if (m_SeekReq) {
                continue;
            }
        }
        // 兩條輸入時先讀落後的那一條
        int pick = -1;
        for (size_t i = 0; i < m_Inputs.size(); i++) {
            if (m_Inputs[i]->eof) {
                continue;
            }
            if (pick < 0 || m_Inputs[i]->lastUs < m_Inputs[static_cast<size_t>(pick)]->lastUs) {
                pick = static_cast<int>(i);
            }
        }
        if (pick < 0) {
            // 全部讀完：等 seek 或結束
            std::unique_lock<std::mutex> lk(m_PktMutex);
            m_DemuxEof = true;
            m_Rate.idle(steadyNowNs());
            m_DemuxCv.wait(lk, [&] { return m_Abort.load() || m_SeekReq; });
            m_Rate.busy(steadyNowNs());
            continue;
        }
        Input& in = *m_Inputs[static_cast<size_t>(pick)];
        const int r = in.released ? AVERROR(EIO) : av_read_frame(in.fmt, pkt);
        AVIOContext* pb = in.fmt->pb;
        if (r < 0) {
            if (m_Abort.load()) {
                break;
            }
            // 讀不到不一定是片尾：連線斷了、讀取層放棄時 avio_feof() 一樣回 true。原本都當成片尾，斷線久了就停在最後一張、
            // 沒有任何說明；現在回報成錯誤，播放器會說明原因並記住播到哪裡
            const auto ioFailed = [pb] { return pb != nullptr && pb->eof_reached != 0 && pb->error < 0 && pb->error != AVERROR_EOF; };
            const bool eof = !ioFailed() && (r == AVERROR_EOF || (pb != nullptr && avio_feof(pb))) && !ioFailed();
            if (!eof) {
                in.readErrors++;
                const bool lost = in.released || (m_Network && ioFailed());
                const uint64_t retryNs = m_Opt.liveStream ? kLiveRetryNs : kNetRetryNs;
                if (!in.released && (lost ? steadyNowNs() - in.lastOkNs < retryNs : in.readErrors < kMaxReadErrors)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(lost ? 250 : 50));
                    if (lost) {
                        avio_feof(pb);  // 出過錯之後 FFmpeg 不會自己再讀，這裡才會真的重試
                    }
                    continue;
                }
                m_ConnectionLost.store(lost, std::memory_order_release);
                std::lock_guard<std::mutex> lk(m_StatsMutex);
                m_Fatal = !lost                  ? "reading the video failed (" + avErr(r) + ")"
                          : in.released          ? std::string("the connection was given up for another quality")
                          : in.reader != nullptr ? std::string("the connection to the PC was lost")
                                                 : "the connection to the video was lost (" + avErr(pb->error) + ")";
            }
            in.eof = true;
            std::lock_guard<std::mutex> lk(m_PktMutex);
            if (pick == m_VideoInput) {
                pushPacket(m_VideoQ, nullptr, serial, 0.0);
                m_VideoDone = true;
            }
            if (pick == m_AudioInput) {
                pushPacket(m_AudioQ, nullptr, serial, 0.0);
                m_AudioDone = true;
            }
            m_PktCv.notify_all();
            continue;
        }
        in.readErrors = 0;
        in.lastOkNs = steadyNowNs();
        if (pb != nullptr && pb->eof_reached == 0) {
            pb->error = 0;  // 斷過又接上了。FFmpeg 不會清，留著的話之後真的到片尾會被當成斷線
        }
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            m_Stats.demuxBytes += static_cast<uint64_t>(pkt->size);
        }
        const AVStream* st = in.fmt->streams[pkt->stream_index];
        if (m_Opt.liveStream) {
            // §MEDIA-QUALITY：轉檔串流的時間戳可能從 0 開始（主機沒有保留原檔的時間）。第一包就比要求的起點早 1 秒以上＝從 0 開始，
            // 之後每一包都加上起點，影音時鐘、字幕、時間軸、記住的位置才都照原檔的時間軸。
            // §MEDIA-QUALITY 註：介面也允許主機用回應標頭 X-Viple-Start 告知實際起點，但 FFmpeg 的 http 讀不到自訂的回應標頭；
            // 這裡把起點當成要求的 startSec（主機做精準跳轉時兩者相同）
            const int64_t raw = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
            if (std::isnan(m_TsOffsetSec) && raw != AV_NOPTS_VALUE) {
                const double firstSec = static_cast<double>(raw) * av_q2d(st->time_base);
                m_TsOffsetSec = m_Opt.startSec > 1.0 && firstSec < m_Opt.startSec - 1.0 ? m_Opt.startSec : 0.0;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-MEDIA-QUALITY] stream starts at %.2f s (asked %.2f s): offset %.2f s",
                            firstSec, m_Opt.startSec, m_TsOffsetSec);
            }
            if (m_TsOffsetSec > 0.0) {
                const int64_t off = av_rescale_q(static_cast<int64_t>(m_TsOffsetSec * AV_TIME_BASE), AVRational{1, AV_TIME_BASE}, st->time_base);
                if (pkt->pts != AV_NOPTS_VALUE) {
                    pkt->pts += off;
                }
                if (pkt->dts != AV_NOPTS_VALUE) {
                    pkt->dts += off;
                }
            }
        }
        const int64_t ts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
        if (ts != AV_NOPTS_VALUE) {
            in.lastUs = av_rescale_q(ts, st->time_base, AVRational{1, 1000000});
        }
        const bool isVideo = pick == m_VideoInput && pkt->stream_index == m_VideoStream;
        const bool isAudio = pick == m_AudioInput && pkt->stream_index == m_AudioStream;
        const double tb = av_q2d(st->time_base);
        const double tsSec = ts != AV_NOPTS_VALUE ? static_cast<double>(ts) * tb : playerbuffer::kUnknown;
        const double ptsSec = pkt->pts != AV_NOPTS_VALUE ? static_cast<double>(pkt->pts) * tb : tsSec;
        {
            // §VR-PLAYER-BUF：沒有要播的軌也算，一樣要下載
            std::lock_guard<std::mutex> lk(m_PktMutex);
            m_Rate.add(steadyNowNs(), pkt->size, isVideo ? tsSec : playerbuffer::kUnknown);
        }
        if (!isVideo && !isAudio) {
            av_packet_unref(pkt);
            continue;
        }
        AVPacket* copy = av_packet_alloc();
        av_packet_move_ref(copy, pkt);
        const double dur = copy->duration > 0 ? copy->duration * tb : 0.0;
        {
            std::lock_guard<std::mutex> lk(m_PktMutex);
            if (m_SeekReq) {
                av_packet_free(&copy);  // 已經要 seek 了，這一包作廢
                continue;
            }
            pushPacket(isVideo ? m_VideoQ : m_AudioQ, copy, serial, dur);
            // §VR-PLAYER-BUF：讀到哪裡（fmax 略過 NaN＝第一包）
            if (isVideo) {
                if (std::isnan(m_VideoFirstSec)) {
                    m_VideoFirstSec = ptsSec;
                }
                if (tsSec - m_VideoEndSec > playerbuffer::kJumpSec) {
                    m_VideoJumpFrom = m_VideoEndSec;
                    m_VideoJumpTo = tsSec;
                }
                m_VideoEndSec = std::fmax(m_VideoEndSec, tsSec + dur);
            }
            else {
                m_AudioEndSec = std::fmax(m_AudioEndSec, ptsSec + dur);
            }
        }
        {
            std::lock_guard<std::mutex> lk(m_StatsMutex);
            (isVideo ? m_Stats.videoPackets : m_Stats.audioPackets)++;
        }
        m_PktCv.notify_all();
    }
    av_packet_free(&pkt);
}

// ── 影像解碼 ──

void MediaPipeline::videoThread()
{
    AVFrame* f = av_frame_alloc();
    int cur = -1;
    double lastPts = -1.0;
    const double frameDur = m_Info.fps > 1.0 ? 1.0 / m_Info.fps : 1.0 / 30.0;
    uint64_t deliverWaitNs = 0;  // 這一包解出的幀等佇列空位的時間（不算進解碼時間）
    bool sentSinceFlush = false;  // 上一次 flush 之後送過封包
    bool waitKey = true;          // 等關鍵幀（開頭與每次 seek 之後）
    int errRun = 0;               // 連續解碼錯誤的次數
    bool pendingAhbFallback = false;  // §VR-PLAYER-AHB：convert 判定要退回系統記憶體路徑（這條執行緒處理，在 decodeOne 回來之後）
#if defined(__ANDROID__)
    bool ahbFirstInGen = true;    // 這一個世代還沒成功取過影像（第一張等待上限用寬的，見 playerahb.h）
    int ahbTimeoutRun = 0;        // 連續逾時次數（成功一張歸零；夠多次就整條退回）
    std::string ahbFallbackWhy;   // 退回原因（給 [VIPLE-PLAYER-AHB] 那行 log）
#endif
    bool drainErrLogged = false;  // 排空錯誤結束串流的 log 每場只印一次
    auto markVideoEof = [&](bool byError, int drainErrs) {
        if (byError && !drainErrLogged) {
            drainErrLogged = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER] drain ended by decoder error (video, %d errors) - treating as end of stream",
                        drainErrs);
        }
        {
            // 這一段結尾可能是 seek 之前的序號：那時 seek() 已經把旗標清掉，不可以設到新的序號上
            std::lock_guard<std::mutex> lk(m_FrameMutex);
            if (m_Serial.load() == cur) {
                m_VideoEof = true;
            }
        }
        m_FrameCv.notify_all();
        openStartGateIfReady();  // 會自己拿 m_FrameMutex，不可以在上面那個區塊裡呼叫
        avcodec_flush_buffers(m_VideoCtx);
    };
    auto deliver = [&](AVFrame* src) {
        int64_t ts = src->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) {
            ts = src->pts;
        }
        double pts = ts != AV_NOPTS_VALUE ? ts * m_VideoTb : (lastPts >= 0.0 ? lastPts + frameDur : 0.0);
        lastPts = pts;
        const double showSec = src->duration > 0 ? static_cast<double>(src->duration) * m_VideoTb : frameDur;
        {
            std::unique_lock<std::mutex> lk(m_FrameMutex);
            if (m_DropSerial == cur && pts < m_DropBefore - frameDur * 0.5) {
                lk.unlock();
                av_frame_unref(src);
                std::lock_guard<std::mutex> sl(m_StatsMutex);
                m_Stats.seekDropped++;
                return;
            }
            const uint64_t w0 = steadyNowNs();
            m_FrameSpaceCv.wait(lk, [&] {
                return m_Abort.load() || static_cast<int>(m_Frames.size()) < kMaxFrames || m_Serial.load() != cur;
            });
            deliverWaitNs += steadyNowNs() - w0;
            if (m_Abort.load() || m_Serial.load() != cur) {
                av_frame_unref(src);
                return;
            }
            FrameItem it;
            it.frame = av_frame_alloc();
            av_frame_move_ref(it.frame, src);
            it.pts = pts;
            it.serial = cur;
            m_Frames.push_back(it);
            m_DecodedEndSec = pts + showSec;
        }
        {
            std::lock_guard<std::mutex> sl(m_StatsMutex);
            m_Stats.decoded++;
        }
        m_FrameCv.notify_all();
        openStartGateIfReady();
    };
#if defined(__ANDROID__)
    // §VR-PLAYER-AHB：把 surface 模式的一張 MediaCodec 幀換成 AImage 背後的幀（作法同 PCVR 的
    // XrAhbBackend::acquireImageFrame：release 緩衝、取得 AImage、用它的刪除子包成 AVFrame），
    // 但配對不留最新一張，照 playerahb.h 的 FIFO 一進一出，逾時放棄的在 FIFO 留標記。
    // 這支只在解碼執行緒跑：release、acquire、flush（下面封包處理那段）都在這條執行緒，
    // 所以「釋放之後才被 flush」不會發生在同一張上——flush 都在下一張的 release 之前。
    auto convertAhb = [&](AVFrame* src) -> AVFrame* {
        auto failStep = [&](const char* why) -> AVFrame* {
            ++ahbTimeoutRun;
            if (playerahb::shouldFallBack(ahbTimeoutRun, m_AhbGotFirst)) {
                pendingAhbFallback = true;
                ahbFallbackWhy = why;
            }
            return nullptr;
        };
        if (m_Ahb == nullptr) {
            return failStep("surface is gone");
        }
        if (src->format != AV_PIX_FMT_MEDIACODEC || src->data[3] == nullptr) {
            return failStep("unexpected frame from the surface decoder");
        }
        if (!playerahb::ahbColorOk(src->colorspace)) {
            // 中繼資料不在 AHB 那條能對齊的範圍（見 playerahb.h 的閘門）：這一張不進 surface，
            // 直接退回系統記憶體路徑（這顆 codec 即將被整顆換掉，沒 release 的緩衝跟著 codec 走）
            return failStep("frame color space is outside the surface path");
        }
        playerahb::Expectation exp;
        exp.serial = cur;
        exp.pts = src->pts;
        exp.bestEffort = src->best_effort_timestamp;
        exp.duration = src->duration;
        exp.width = src->width;
        exp.height = src->height;
        exp.colorRange = src->color_range;
        exp.colorSpace = src->colorspace;
        exp.colorPrimaries = src->color_primaries;
        exp.colorTrc = src->color_trc;
        exp.sampleAspectNum = src->sample_aspect_ratio.num;
        exp.sampleAspectDen = src->sample_aspect_ratio.den;
#ifdef AV_FRAME_FLAG_KEY
        exp.keyFrame = (src->flags & AV_FRAME_FLAG_KEY) != 0;
#else
        exp.keyFrame = src->key_frame != 0;
#endif
        auto* mcBuf = reinterpret_cast<AVMediaCodecBuffer*>(src->data[3]);
        if (av_mediacodec_release_buffer(mcBuf, 1) < 0) {
            return failStep("the surface decoder refused the frame buffer");
        }
        const uint64_t id = m_AhbPairing.release(exp);
        const uint64_t deadlineNs =
            steadyNowNs() + static_cast<uint64_t>(playerahb::waitMsFor(ahbFirstInGen)) * 1000000ull;
        AImage* img = nullptr;
        playerahb::Expectation got;
        bool haveGot = false;
        // 等影像進來（或逾時／被中止／序號變了）。取到的影像照 FIFO 配對：是別人的就先丟掉繼續等，
        // 所以逾時放棄過的那張晚到也只會被丟掉，不會被誤當成這一張；seek 之後才到的舊世代影像同樣丟掉
        while (!haveGot && !m_Abort.load(std::memory_order_acquire) && m_Serial.load(std::memory_order_acquire) == cur) {
            const uint64_t seen = m_Ahb->availableSeq();  // 先記序號再取：這之間進來的影像才不會白等一輪
            img = m_Ahb->acquireNext();
            if (img != nullptr) {
                const auto e = m_AhbPairing.acquire();
                if (!e.has_value()) {
                    // surface 上有一張不在預期內的影像（更早殘留的）：刪掉，不可以配給這一張
                    AImage_delete(img);
                    img = nullptr;
                    continue;
                }
                if (playerahb::classify(*e, cur) == playerahb::AcquireAction::Deliver) {
                    got = *e;
                    haveGot = true;
                }
                else {
                    AImage_delete(img);
                    img = nullptr;
                }
                continue;
            }
            if (steadyNowNs() >= deadlineNs) {
                break;
            }
            m_Ahb->waitForAvailable(seen, 10);
        }
        if (!haveGot) {
            // 逾時／被中止／換世代：這一張標記放棄留在 FIFO 裡（影像晚到時會被丟掉），回 nullptr=丟這一張
            m_AhbPairing.drop(id);
            if (m_Abort.load(std::memory_order_acquire) || m_Serial.load(std::memory_order_acquire) != cur) {
                return nullptr;  // 關閉或 seek 打斷的不是 surface 的問題，不計入逾時（一開播就 seek 時才不會誤退回）
            }
            return failStep("no image arrived from the surface in time");
        }
        m_AhbGotFirst = true;
        AVFrame* out = av_frame_alloc();
        if (out == nullptr) {
            AImage_delete(img);
            return failStep("out of memory converting a surface frame");
        }
        out->format = AV_PIX_FMT_MEDIACODEC;
        if (got.id == id) {
            if (av_frame_copy_props(out, src) < 0) {
                AImage_delete(img);
                av_frame_free(&out);
                return failStep("out of memory copying frame properties");
            }
        }
        else {
            // 理論上走不到（逾時都標了放棄），但走到了要用這一筆自己的中繼資料組幀，不可以拿本張的冒充
            out->pts = got.pts;
            out->best_effort_timestamp = got.bestEffort;
            out->duration = got.duration;
            out->color_range = static_cast<enum AVColorRange>(got.colorRange);
            out->colorspace = static_cast<enum AVColorSpace>(got.colorSpace);
            out->color_primaries = static_cast<enum AVColorPrimaries>(got.colorPrimaries);
            out->color_trc = static_cast<enum AVColorTransferCharacteristic>(got.colorTrc);
            out->sample_aspect_ratio = AVRational{got.sampleAspectNum, got.sampleAspectDen};
#ifdef AV_FRAME_FLAG_KEY
            if (got.keyFrame) {
                out->flags |= AV_FRAME_FLAG_KEY;
            }
#else
            out->key_frame = got.keyFrame ? 1 : 0;
#endif
        }
        // 寬高用 AImage 的裁切矩形（編碼尺寸常對到偶數像素、比顯示尺寸大一點）：跟系統記憶體路徑
        // 給 XrVideo 的顯示尺寸一致（立體／180／360 的切法都用這個尺寸）。裁切欄位清掉，避免下游再裁一次
        int32_t iw = got.width;
        int32_t ih = got.height;
        AImageCropRect crop = {};
        if (AImage_getCropRect(img, &crop) == AMEDIA_OK && crop.right > crop.left && crop.bottom > crop.top) {
            iw = crop.right - crop.left;
            ih = crop.bottom - crop.top;
        }
        out->width = iw;
        out->height = ih;
        out->crop_top = out->crop_bottom = out->crop_left = out->crop_right = 0;
        out->buf[0] = av_buffer_create(
            reinterpret_cast<uint8_t*>(img), 0,
            [](void*, uint8_t* p) {
                if (p != nullptr) {
                    AImage_delete(reinterpret_cast<AImage*>(p));
                }
            },
            nullptr, AV_BUFFER_FLAG_READONLY);
        if (out->buf[0] == nullptr) {
            AImage_delete(img);
            av_frame_free(&out);
            return failStep("out of memory wrapping a surface image");
        }
        out->data[0] = reinterpret_cast<uint8_t*>(img);
        return out;
    };
#endif
    auto deliverDecoded = [&](AVFrame* src) {
#if defined(__ANDROID__)
        if (m_AhbActive) {
            AVFrame* out = convertAhb(src);
            av_frame_unref(src);  // 緩衝已 release 過（同 PCVR 的作法），unref 只放掉外殼
            if (out != nullptr) {
                ahbTimeoutRun = 0;
                ahbFirstInGen = false;
                deliver(out);
                av_frame_free(&out);
            }
            return;
        }
#endif
        deliver(src);
    };
    while (!m_Abort.load()) {
        PacketItem it;
        if (popPacket(m_VideoQ, &it, m_PktCv) != Pop::Item) {
            break;
        }
        if (it.serial != m_Serial.load()) {
            av_packet_free(&it.pkt);
            continue;
        }
        if (it.flush || it.serial != cur) {
            // 還沒送過任何封包時不 flush：v4l2m2m 在還沒開始解碼前 flush 會進到不正常的狀態（開頭就 seek 的那一次）
            if (sentSinceFlush) {
                avcodec_flush_buffers(m_VideoCtx);
            }
            if (m_VideoBsf != nullptr) {
                av_bsf_flush(m_VideoBsf);
            }
            sentSinceFlush = false;
            waitKey = true;
#if defined(__ANDROID__)
            ahbFirstInGen = true;  // 新世代的第一張等久一點
            ahbTimeoutRun = 0;
#endif
            cur = it.serial;
            lastPts = -1.0;
            {
                std::lock_guard<std::mutex> lk(m_FrameMutex);
                m_VideoEof = false;
            }
            if (it.flush) {
                continue;
            }
        }
        // seek 之後從關鍵幀開始送：demuxer 不一定剛好落在關鍵幀上（沒有索引的 webm 是照位元組估的），中間的幀送進去只會出錯，
        // 硬體解碼器還可能因此一直錯下去
        if (waitKey && it.pkt != nullptr) {
            if (!(it.pkt->flags & AV_PKT_FLAG_KEY)) {
                av_packet_free(&it.pkt);
                std::lock_guard<std::mutex> sl(m_StatsMutex);
                m_Stats.seekDropped++;
                continue;
            }
            waitKey = false;
        }
        if (it.pkt != nullptr) {
            sentSinceFlush = true;
        }
        const uint64_t t0 = steadyNowNs();
        deliverWaitNs = 0;
        // §REVIEW-1215 R056：不修——send／receive 連續回 EAGAIN 會不會永久卡住取決於 v4l2m2m／MediaCodec 的實際行為；
        // 加次數或時間上限會改變退回軟解的時機，沒有實機驗過。
        auto decodeOne = [&](AVPacket* pkt) {
            const bool draining = (pkt == nullptr);
            if (draining) {
                playerdrain::Tracker drain;
                bool sent = false;
                bool done = false;
                while (!sent && !done && !m_Abort.load() && !pendingAhbFallback) {
                    const int r = avcodec_send_packet(m_VideoCtx, nullptr);
                    if (r == AVERROR(EAGAIN)) {
                        // 解碼器滿了：先取幀再重送
                    }
                    else {
                        sent = true;
                        if (r < 0 && r != AVERROR_EOF) {
                            {
                                std::lock_guard<std::mutex> sl(m_StatsMutex);
                                m_Stats.decodeErrors++;
                            }
                            drain.onSendError();
                            markVideoEof(true, drain.reportedErrors());
                            break;
                        }
                    }
                    bool got = false;
                    while (!m_Abort.load() && !pendingAhbFallback) {
                        const int rr = avcodec_receive_frame(m_VideoCtx, f);
                        if (rr == 0) {
                            got = true;
                            errRun = 0;
                            drain.onFrame();
                            deliverDecoded(f);
                            continue;
                        }
                        if (rr == AVERROR_EOF) {
                            markVideoEof(false, 0);
                            done = true;
                            break;
                        }
                        if (rr == AVERROR(EAGAIN)) {
                            if (!sent) {
                                if (!got) {
                                    if (drain.onEagain() == playerdrain::Action::TreatAsEof) {
                                        markVideoEof(true, drain.reportedErrors());
                                        done = true;
                                        break;
                                    }
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                }
                                break;  // 回外層重送 nullptr
                            }
                            if (drain.onEagain() == playerdrain::Action::TreatAsEof) {
                                markVideoEof(true, drain.reportedErrors());
                                done = true;
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            continue;
                        }
                        // 排空期間遇到錯誤：不累計 errRun，避免片尾觸發退回軟解
                        {
                            std::lock_guard<std::mutex> sl(m_StatsMutex);
                            m_Stats.decodeErrors++;
                        }
                        if (drain.onReceiveError() == playerdrain::Action::TreatAsEof) {
                            markVideoEof(true, drain.reportedErrors());
                            done = true;
                            break;
                        }
                    }
                }
                return;
            }
            bool sent = false;
            int spins = 0;
            while (!sent && !m_Abort.load() && !pendingAhbFallback) {
                const int r = avcodec_send_packet(m_VideoCtx, pkt);
                if (r == AVERROR(EAGAIN)) {
                    // 解碼器滿了：先取幀再重送
                }
                else {
                    sent = true;
                    if (r < 0 && r != AVERROR_EOF) {
                        std::lock_guard<std::mutex> sl(m_StatsMutex);
                        m_Stats.decodeErrors++;
                        errRun++;
                    }
                }
                bool got = false;
                while (!m_Abort.load() && !pendingAhbFallback) {
                    const int rr = avcodec_receive_frame(m_VideoCtx, f);
                    if (rr == 0) {
                        got = true;
                        errRun = 0;
                        deliverDecoded(f);
                        continue;
                    }
                    if (rr == AVERROR_EOF) {
                        markVideoEof(false, 0);
                    }
                    break;
                }
                if (!sent && !got && ++spins > 2) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));  // v4l2m2m：capture 還沒好
                }
            }
        };
        if (m_VideoBsf != nullptr) {
            // VP9 給硬體解碼器之前先拆超級幀（見 openVideoDecoder）；結尾（nullptr）也先排空 bsf 再排空解碼器
            if (av_bsf_send_packet(m_VideoBsf, it.pkt) >= 0) {
                AVPacket* split = av_packet_alloc();
                while (av_bsf_receive_packet(m_VideoBsf, split) == 0) {
                    decodeOne(split);
                    av_packet_unref(split);
                }
                av_packet_free(&split);
            }
            if (it.pkt == nullptr) {
                av_bsf_flush(m_VideoBsf);
                decodeOne(nullptr);
            }
        }
        else {
            decodeOne(it.pkt);
        }
#if defined(__ANDROID__)
        if (pendingAhbFallback && !m_Abort.load(std::memory_order_acquire)) {
            // §VR-PLAYER-AHB：surface 那條路走不通（第一張拿不到、連續逾時、或格式不對）：整顆退回系統
            // 記憶體路徑（同硬解、不給 surface），從下一個關鍵幀接著播。佇列裡已經解好的 AHB 幀照樣有效
            pendingAhbFallback = false;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-AHB] falling back to system-memory decode: %s",
                        ahbFallbackWhy.c_str());
            avcodec_free_context(&m_VideoCtx);
            av_bsf_free(&m_VideoBsf);
            if (m_Ahb != nullptr) {
                m_Ahb->stopAndWake();
                m_AhbRetired.push_back(m_Ahb);  // reader 留到 close()：佇列裡的幀還可能指著它的影像
                m_Ahb = nullptr;
            }
            m_AhbActive = false;
            m_AhbPairing.reset();
            std::string derr;
            if (!openVideoDecoder(true, &derr, false)) {
                std::lock_guard<std::mutex> sl(m_StatsMutex);
                m_Fatal = "the video decoder stopped working (" + derr + ")";
                av_packet_free(&it.pkt);
                break;
            }
            errRun = 0;
            ahbTimeoutRun = 0;
            ahbFirstInGen = true;
            waitKey = true;
            sentSinceFlush = false;
            if (it.pkt == nullptr) {
                markVideoEof(false, 0);  // 正在排空片尾就被退回：新解碼器沒有幀了，直接標結束（同排空到 EOF）
            }
            av_packet_free(&it.pkt);
            continue;
        }
#endif
        if (errRun >= kMaxDecodeErrRun) {
            // 連續出錯：改用軟體解碼，從下一個關鍵幀接著解。2026-10-19 頭盔：YouTube 的 4K VP9 從片中 seek 之後，硬體
            // 解碼器每一包都出錯、重開也一樣，軟體解碼同一條串流完全正常
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER] %d decode errors in a row with %s - switching to software decoding",
                        errRun, m_Info.decoder.c_str());
            avcodec_free_context(&m_VideoCtx);
            av_bsf_free(&m_VideoBsf);
#if defined(__ANDROID__)
            if (m_Ahb != nullptr) {
                m_Ahb->stopAndWake();
                m_AhbRetired.push_back(m_Ahb);  // codec 已關，reader 留到 close()（理由同退回系統記憶體那段）
                m_Ahb = nullptr;
            }
            m_AhbActive = false;
            m_AhbPairing.reset();
#endif
            std::string derr;
            if (!openVideoDecoder(false, &derr)) {
                std::lock_guard<std::mutex> sl(m_StatsMutex);
                m_Fatal = "the video decoder stopped working (" + derr + ")";
                av_packet_free(&it.pkt);
                break;
            }
            errRun = 0;
            waitKey = true;
            sentSinceFlush = false;
        }
        const uint64_t spent = steadyNowNs() - t0;
        const uint32_t us = static_cast<uint32_t>((spent > deliverWaitNs ? spent - deliverWaitNs : 0) / 1000ull);
        if (it.pkt != nullptr) {
            std::lock_guard<std::mutex> sl(m_StatsMutex);
            m_Stats.decodeUsMax = std::max(m_Stats.decodeUsMax, us);
        }
        av_packet_free(&it.pkt);
    }
    av_frame_free(&f);
}

// ── 聲音 ──

void MediaPipeline::audioThread()
{
    AVFrame* f = av_frame_alloc();
    int cur = -1;
    std::vector<float> buf;
    AVChannelLayout swrIn = {};
    int swrInFmt = -1, swrInRate = 0;
    bool inHole = false;  // 正在用靜音補沒有聲音的一段（只為了 log 印一次）
    bool drainErrLogged = false;  // 排空錯誤結束串流的 log 每場只印一次
    auto markAudioEof = [&](bool byError, int drainErrs) {
        if (byError && !drainErrLogged) {
            drainErrLogged = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-PLAYER] drain ended by decoder error (audio, %d errors) - treating as end of stream",
                        drainErrs);
        }
        {
            std::lock_guard<std::mutex> lk(m_AudioMutex);
            // §REVIEW-1103：比照 video：舊序號排空時的 EOF 不可設到 seek 之後的新序號上
            if (m_Serial.load() == cur) {
                m_AudioEof = true;
            }
        }
        avcodec_flush_buffers(m_AudioCtx);
    };
    // 寫進環狀緩衝（data＝nullptr 是靜音），滿了就等播放端騰出空間。回傳 false＝跳轉了或要結束
    auto put = [&](const float* data, int64_t frames, double pts) {
        for (int64_t off = 0; off < frames;) {
            std::unique_lock<std::mutex> lk(m_AudioMutex);
            m_AudioSpaceCv.wait(lk, [&] { return m_Abort.load() || m_RingFill < kRingFrames || m_Serial.load() != cur; });
            if (m_Abort.load() || m_Serial.load() != cur) {
                return false;
            }
            if (m_RingSerial != cur) {
                // 這個序號的第一批
                m_RingSerial = cur;
                m_RingRead = 0;
                m_RingFill = 0;
                m_RingReadPts = pts + static_cast<double>(off) / kOutRate;
            }
            const size_t n = std::min(kRingFrames - m_RingFill, static_cast<size_t>(frames - off));
            size_t w = (m_RingRead + m_RingFill) % kRingFrames;
            for (size_t i = 0; i < n; i++) {
                const size_t at = (static_cast<size_t>(off) + i) * 2;
                m_Ring[w * 2] = data != nullptr ? data[at] : 0.0f;
                m_Ring[w * 2 + 1] = data != nullptr ? data[at + 1] : 0.0f;
                w = (w + 1) % kRingFrames;
            }
            m_RingFill += n;
            off += static_cast<int64_t>(n);
        }
        return true;
    };
    // 聲音已經寫到影片的第幾秒。這個序號還沒寫過時（first）是「從哪裡開始播」，見 playerbuffer::firstAudioSec()（還不知道＝NaN）
    auto writeSec = [&](bool* first) -> double {
        double target = playerbuffer::kUnknown;
        {
            std::lock_guard<std::mutex> lk(m_AudioMutex);
            *first = m_RingSerial != cur;
            if (!*first) {
                return m_RingReadPts + static_cast<double>(m_RingFill) / kOutRate;
            }
            if (m_AudioDropSerial == cur) {
                target = m_AudioDropBefore;
            }
        }
        std::lock_guard<std::mutex> lk(m_PktMutex);
        return playerbuffer::firstAudioSec(target, m_VideoFirstSec, m_VideoJumpFrom, m_VideoJumpTo);
    };
    // 影片時間 from 到 to 沒有聲音：補靜音，影像照常往前走。影像在同一個地方也跳了（接起來的錄影），那一段沒有內容：
    // 把已經寫進去的放完，時間直接接到 to，時鐘由下一次回呼對齊。first＝這是這個序號的第一批：影像可能要到比 from 晚的地方
    // 才開始（起始時間不是 0 的 .ts、跳轉落在目標之後），在那之前一樣沒有內容，不可以補。
    // 影像那一包可能比聲音晚讀到，所以兩種都是每補一小段看一次
    auto fillGap = [&](double from, double to, int64_t frames, bool first) {
        bool logged = to - from < kGapLogSec;
        for (int64_t done = 0; done < frames;) {
            double videoFirst, jumpFrom, jumpTo;
            {
                std::lock_guard<std::mutex> lk(m_PktMutex);
                videoFirst = m_VideoFirstSec;
                jumpFrom = m_VideoJumpFrom;
                jumpTo = m_VideoJumpTo;
            }
            if (first) {
                const double start = std::min(to, playerbuffer::firstAudioSec(from, videoFirst, jumpFrom, jumpTo));
                const int64_t at = start >= to ? frames : std::min(frames, static_cast<int64_t>((start - from) * kOutRate));
                if (at > done) {
                    std::lock_guard<std::mutex> lk(m_AudioMutex);
                    if (m_Abort.load() || m_Serial.load() != cur) {
                        return false;
                    }
                    // 到這裡為止寫進去的都是靜音：丟掉，下一次 put() 重新當成第一批
                    m_RingRead = 0;
                    m_RingFill = 0;
                    m_RingSerial = -1;
                    done = at;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] the video has nothing from %.2f s either: starting at %.2f s", from, start);
                    continue;
                }
            }
            if (playerbuffer::bothJumped(from, to, jumpFrom, jumpTo)) {
                std::unique_lock<std::mutex> lk(m_AudioMutex);
                m_AudioSpaceCv.wait(lk, [&] { return m_Abort.load() || m_RingFill == 0 || m_Serial.load() != cur; });
                if (m_Abort.load() || m_Serial.load() != cur) {
                    return false;
                }
                m_RingReadPts = to;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] the video jumps there too: skipping ahead to %.2f s", to);
                return true;
            }
            if (!logged) {
                logged = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] no audio from %.2f to %.2f s: playing silence",
                            from + static_cast<double>(done) / kOutRate, to);
            }
            const int64_t n = std::min(frames - done, kSilenceChunk);
            if (!put(nullptr, n, from + static_cast<double>(done) / kOutRate)) {
                return false;
            }
            done += n;
        }
        return true;
    };
    // 跟已經寫到的地方對時間：中間少了一段（解碼錯誤、來源本身有空隙、聲音比影像晚開始）就補靜音，重疊就丟掉重疊的部分。
    // 不這樣做的話時鐘會一直以為聲音還連續，影像和聲音從此差一截
    auto writeAudio = [&](const float* data, int frames, double pts) {
        bool first = false;
        const double at = writeSec(&first);
        int64_t skip = 0;
        // 第一批比開始播的地方早（或不知道從哪裡開始）：照聲音的時間
        if (!first || at < pts) {
            const playerbuffer::AudioPlan plan = playerbuffer::planAudio(at, pts, kOutRate);
            if (plan.step == playerbuffer::AudioStep::Silence && !fillGap(at, pts, plan.frames, first)) {
                return;
            }
            if (plan.step == playerbuffer::AudioStep::Trim) {
                skip = std::min<int64_t>(frames, plan.frames);
            }
        }
        if (skip < frames) {
            put(data + skip * 2, frames - skip, pts + static_cast<double>(skip) / kOutRate);
        }
    };
    // 聲音的封包用完了。如果是這一段本來就沒有聲音（音軌比影像早結束、中間很長一段沒有），邊播邊補靜音；
    // 還沒讀到的話什麼都不做，由 pumpBuffering() 停下來等
    auto fillHole = [&]() {
        const int serial = m_Serial.load();
        double videoRead = playerbuffer::kUnknown;
        bool full = false;
        {
            std::lock_guard<std::mutex> lk(m_PktMutex);
            if (!m_AudioQ.q.empty() || m_AudioDone) {
                return;
            }
            videoRead = m_AudioInput == m_VideoInput ? m_VideoEndSec : playerbuffer::kUnknown;
            full = m_DemuxFull;
        }
        {
            std::lock_guard<std::mutex> lk(m_AudioMutex);
            if (!m_StartGate || m_RingFill >= kHoleFillBelow || m_Serial.load() != serial) {
                return;
            }
            // seek() 先換序號、最後才關閘門：這時看到的閘門與目標還是上一個序號的，不可以拿來當新序號的起點
            if (serial != 0 && m_AudioDropSerial != serial) {
                return;
            }
        }
        cur = serial;  // 開頭就沒有聲音的話，還沒有哪一包帶過序號
        bool first = false;
        const double at = writeSec(&first);
        if (std::isfinite(at) && playerbuffer::audioHole(at, videoRead, full)) {
            if (!inHole) {
                inHole = true;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] the audio track has nothing after %.2f s yet (video read to %.2f s%s): playing silence",
                            at, videoRead, full ? ", queue full" : "");
            }
            put(nullptr, kSilenceChunk, at);
        }
    };
    auto deliverAudio = [&](AVFrame* frame) {
        // 輸入格式變了（或第一次）就重建 swr
        if (m_Swr == nullptr || frame->format != swrInFmt || frame->sample_rate != swrInRate ||
            av_channel_layout_compare(&frame->ch_layout, &swrIn) != 0) {
            swr_free(&m_Swr);
            AVChannelLayout out = AV_CHANNEL_LAYOUT_STEREO;
            av_channel_layout_uninit(&swrIn);
            av_channel_layout_copy(&swrIn, &frame->ch_layout);
            if (swrIn.order == AV_CHANNEL_ORDER_UNSPEC) {
                av_channel_layout_default(&swrIn, swrIn.nb_channels > 0 ? swrIn.nb_channels : 2);
            }
            swrInFmt = frame->format;
            swrInRate = frame->sample_rate;
            if (swr_alloc_set_opts2(&m_Swr, &out, AV_SAMPLE_FMT_FLT, kOutRate, &swrIn, static_cast<AVSampleFormat>(frame->format),
                                    frame->sample_rate, 0, nullptr) < 0 ||
                swr_init(m_Swr) < 0) {
                swr_free(&m_Swr);
                av_frame_unref(frame);
                return;
            }
        }
        const int outMax = swr_get_out_samples(m_Swr, frame->nb_samples) + 32;
        buf.resize(static_cast<size_t>(outMax) * 2);
        uint8_t* outPtr = reinterpret_cast<uint8_t*>(buf.data());
        const int got = swr_convert(m_Swr, &outPtr, outMax, const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
        int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
        const double pts = ts != AV_NOPTS_VALUE ? ts * m_AudioTb : 0.0;
        av_frame_unref(frame);
        if (got <= 0) {
            return;
        }
        // 精準 seek：目標之前的樣本丟掉
        int skip = 0;
        {
            std::lock_guard<std::mutex> lk(m_AudioMutex);
            if (m_AudioDropSerial == cur && pts < m_AudioDropBefore) {
                skip = std::min(got, static_cast<int>((m_AudioDropBefore - pts) * kOutRate));
            }
        }
        if (skip < got) {
            writeAudio(buf.data() + static_cast<size_t>(skip) * 2, got - skip, pts + skip / static_cast<double>(kOutRate));
        }
    };
    while (!m_Abort.load()) {
        PacketItem it;
        const Pop got = popPacket(m_AudioQ, &it, m_PktCv, kHolePollMs);
        if (got == Pop::Abort) {
            break;
        }
        if (got == Pop::Timeout) {
            fillHole();
            continue;
        }
        inHole = false;
        if (it.serial != m_Serial.load()) {
            av_packet_free(&it.pkt);
            continue;
        }
        if (it.flush || it.serial != cur) {
            avcodec_flush_buffers(m_AudioCtx);
            cur = it.serial;
            {
                std::lock_guard<std::mutex> lk(m_AudioMutex);
                m_AudioEof = false;
            }
            if (it.flush) {
                continue;
            }
        }
        const bool draining = (it.pkt == nullptr);
        if (draining) {
            playerdrain::Tracker drain;
            bool sent = false;
            bool done = false;
            while (!sent && !done && !m_Abort.load()) {
                int r = avcodec_send_packet(m_AudioCtx, nullptr);
                if (r == AVERROR(EAGAIN)) {
                    // 解碼器滿了：先取幀再重送
                }
                else {
                    sent = true;
                    if (r < 0 && r != AVERROR_EOF) {
                        {
                            std::lock_guard<std::mutex> sl(m_StatsMutex);
                            m_Stats.decodeErrors++;
                        }
                        drain.onSendError();
                        markAudioEof(true, drain.reportedErrors());
                        break;
                    }
                }
                bool gotFrame = false;
                while (!m_Abort.load()) {
                    r = avcodec_receive_frame(m_AudioCtx, f);
                    if (r == 0) {
                        gotFrame = true;
                        drain.onFrame();
                        deliverAudio(f);
                        continue;
                    }
                    if (r == AVERROR_EOF) {
                        markAudioEof(false, 0);
                        done = true;
                        break;
                    }
                    if (r == AVERROR(EAGAIN)) {
                        if (!sent) {
                            if (!gotFrame) {
                                if (drain.onEagain() == playerdrain::Action::TreatAsEof) {
                                    markAudioEof(true, drain.reportedErrors());
                                    done = true;
                                    break;
                                }
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            break;  // 回外層重送 nullptr
                        }
                        if (drain.onEagain() == playerdrain::Action::TreatAsEof) {
                            markAudioEof(true, drain.reportedErrors());
                            done = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> sl(m_StatsMutex);
                        m_Stats.decodeErrors++;
                    }
                    if (drain.onReceiveError() == playerdrain::Action::TreatAsEof) {
                        markAudioEof(true, drain.reportedErrors());
                        done = true;
                        break;
                    }
                }
            }
            continue;
        }
        int r = avcodec_send_packet(m_AudioCtx, it.pkt);
        av_packet_free(&it.pkt);
        if (r < 0 && r != AVERROR_EOF && r != AVERROR(EAGAIN)) {
            continue;
        }
        while (!m_Abort.load()) {
            r = avcodec_receive_frame(m_AudioCtx, f);
            if (r == AVERROR_EOF) {
                markAudioEof(false, 0);
                break;
            }
            if (r < 0) {
                break;
            }
            deliverAudio(f);
        }
    }
    av_channel_layout_uninit(&swrIn);
    av_frame_free(&f);
}

void MediaPipeline::sdlAudioCallback(void* userdata, uint8_t* stream, int len)
{
    static_cast<MediaPipeline*>(userdata)->audioCallback(reinterpret_cast<float*>(stream), len / static_cast<int>(sizeof(float) * 2));
}

void MediaPipeline::audioCallback(float* out, int samples)
{
    const uint64_t now = steadyNowNs();
    // 這一批的第一個樣本大約什麼時候被聽到：裝置裡還有一批在放（SDL 的雙緩衝）
    const uint64_t latencyNs = static_cast<uint64_t>(m_DevBufferFrames) * 1000000000ull / kOutRate * 2;
    const float vol = m_Volume.load(std::memory_order_relaxed);
    const int serial = m_Serial.load();
    bool anchor = false, stopClock = false, freeRun = false;
    double anchorPts = 0.0;
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        // 聲音已經全部放完（m_AudioEof）也要進來：影像可能還有，時鐘要有人推
        const bool play = !m_Paused.load() && !m_Hold.load() && m_StartGate && (m_RingSerial == serial || m_AudioEof);
        if (play) {
            n = m_RingSerial == serial ? static_cast<int>(std::min(m_RingFill, static_cast<size_t>(samples))) : 0;
            anchorPts = m_RingReadPts;
            for (int i = 0; i < n; i++) {
                out[i * 2] = m_Ring[m_RingRead * 2] * vol;
                out[i * 2 + 1] = m_Ring[m_RingRead * 2 + 1] * vol;
                m_RingRead = (m_RingRead + 1) % kRingFrames;
            }
            m_RingFill -= static_cast<size_t>(n);
            m_RingReadPts += n / static_cast<double>(kOutRate);
            if (n > 0) {
                anchor = true;
            }
            else if (m_AudioEof) {
                freeRun = true;    // 聲音比影像早結束：停住過（暫停、停下來存、跳到聲音結束之後）的時鐘從停的地方自己走
            }
            else {
                stopClock = true;  // 沒有聲音可放（網路卡住）：時鐘停住，影像跟著等
            }
            if (n < samples && !m_AudioEof) {
                std::lock_guard<std::mutex> sl(m_StatsMutex);
                m_Stats.audioUnderruns++;
            }
        }
    }
    for (int i = n; i < samples; i++) {
        out[i * 2] = 0.0f;
        out[i * 2 + 1] = 0.0f;
    }
    if (n > 0) {
        m_AudioSpaceCv.notify_one();
    }
    if (anchor || stopClock || freeRun) {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        if ((anchor || freeRun) && (m_Paused.load() || m_Hold.load())) {
            // 這一批是在暫停（或停下來存）之前拿的：不要把剛停住的時鐘又打開（下一次回呼就會輸出靜音）
        }
        else if (freeRun) {
            if (!m_ClockRunning || m_ClockSerial != serial) {
                m_AnchorMedia = m_PausedAt;
                m_AnchorSteadyNs = now;
                m_ClockRunning = true;
                m_ClockSerial = serial;
            }
        }
        else if (anchor) {
            // 回呼的時刻有抖動（音訊伺服器一次拿一批），每次都硬對齊的話時鐘會前後跳幾毫秒、影像跟著偶爾多一格或少一格。
            // 照「量到的」與「時鐘目前推算的」差多少慢慢修（每次 5%）；差超過 kClockResetSec（開頭、seek、斷音之後）才直接對齊
            const uint64_t at = now + latencyNs;
            const bool same = m_ClockRunning && m_ClockSerial == serial;
            const double predicted =
                same ? m_AnchorMedia + static_cast<double>(static_cast<int64_t>(at - m_AnchorSteadyNs)) / 1e9 : 0.0;
            const double err = anchorPts - predicted;
            m_AnchorMedia = !same || std::fabs(err) > kClockResetSec ? anchorPts : predicted + err * kClockGain;
            m_AnchorSteadyNs = at;
            m_ClockRunning = true;
            m_ClockSerial = serial;
            m_ClockErrMaxMs = std::max(m_ClockErrMaxMs, same ? static_cast<float>(std::fabs(err) * 1000.0) : 0.0f);
        }
        else if (m_ClockRunning && m_ClockSerial == serial) {
            m_PausedAt = m_AnchorMedia + static_cast<double>(static_cast<int64_t>(now - m_AnchorSteadyNs)) / 1e9;
            m_ClockRunning = false;
        }
    }
}

void MediaPipeline::openStartGateIfReady()
{
    // 開頭與 seek 之後：第一張影像解出來（或影像已經結束）才讓聲音開始、時鐘開始走
    const int serial = m_Serial.load();
    bool ready = false;
    bool haveFrame = false;
    double firstPts = 0.0;
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        for (const FrameItem& f : m_Frames) {
            if (f.serial == serial) {
                haveFrame = true;
                firstPts = f.pts;
                break;
            }
        }
        ready = haveFrame || m_VideoEof;
    }
    if (!ready) {
        return;
    }
    bool opened = false;
    {
        // 上面查的時候之後可能又 seek 了：序號不同就不開（新的序號由它自己的第一張來開）
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        if (!m_StartGate && m_Serial.load() == serial) {
            m_StartGate = true;
            opened = true;
        }
    }
    if (opened && !m_Info.hasAudio && !m_Paused.load() && !m_Hold.load()) {
        // 沒有聲音的片：時鐘從現在起算，第一張 50 ms 之後出現（沒有幀、影像已經結束時從 seek 的目標起算）
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        if (m_Serial.load() == serial) {
            m_AnchorSteadyNs = steadyNowNs() + 50000000ull;
            m_AnchorMedia = haveFrame ? firstPts : m_PausedAt;
            m_ClockRunning = true;
            m_ClockSerial = serial;
        }
    }
}

// ── 呈現端 ──

bool MediaPipeline::peekVideo(double* pts, int* serial, bool* haveNext, double* nextPts)
{
    std::lock_guard<std::mutex> lk(m_FrameMutex);
    const int cur = m_Serial.load();
    while (!m_Frames.empty() && m_Frames.front().serial != cur) {
        av_frame_free(&m_Frames.front().frame);
        m_Frames.pop_front();
        m_FrameSpaceCv.notify_all();
    }
    if (m_Frames.empty()) {
        return false;
    }
    *pts = m_Frames.front().pts;
    *serial = m_Frames.front().serial;
    *haveNext = m_Frames.size() > 1 && m_Frames[1].serial == cur;
    *nextPts = *haveNext ? m_Frames[1].pts : 0.0;
    return true;
}

AVFrame* MediaPipeline::takeVideo()
{
    AVFrame* f = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        if (m_Frames.empty()) {
            return nullptr;
        }
        f = m_Frames.front().frame;
        m_Frames.pop_front();
    }
    m_FrameSpaceCv.notify_all();
    return f;
}

void MediaPipeline::dropVideo()
{
    AVFrame* f = takeVideo();
    av_frame_free(&f);
}

void MediaPipeline::waitVideo(int timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_FrameMutex);
    // §REVIEW-1103：原本 EOF 也算「醒來的理由」，播完後佇列永遠空、EOF 永遠 true → 每次 0 ms 返回，
    // 呈現迴圈空轉吃滿一核（頭盔播完停在控制列時發熱耗電）。EOF 不再算，播完就照 timeout 睡；
    // seek／新影格進來都會 notify，回應速度不變。
    m_FrameCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return m_Abort.load() || !m_Frames.empty(); });
}

bool MediaPipeline::mediaToSteady(double pts, uint64_t* steadyNs) const
{
    std::lock_guard<std::mutex> lk(m_ClockMutex);
    if (!m_ClockRunning || m_ClockSerial != m_Serial.load()) {
        return false;
    }
    const double dNs = (pts - m_AnchorMedia) * 1e9 + static_cast<double>(m_Opt.avOffsetMs) * 1e6;
    *steadyNs = static_cast<uint64_t>(static_cast<int64_t>(m_AnchorSteadyNs) + static_cast<int64_t>(dNs));
    return true;
}

double MediaPipeline::position() const
{
    std::lock_guard<std::mutex> lk(m_ClockMutex);
    if (!m_ClockRunning || m_ClockSerial != m_Serial.load()) {
        return m_PausedAt;
    }
    const double p = m_AnchorMedia + static_cast<double>(static_cast<int64_t>(steadyNowNs() - m_AnchorSteadyNs)) / 1e9;
    // 播完之後時鐘還在走：不超過片長
    return std::max(0.0, m_Info.durationSec > 0.0 ? std::min(p, m_Info.durationSec) : p);
}

void MediaPipeline::rebaseVideoClock(double pts, uint64_t steadyNs)
{
    if (m_Info.hasAudio) {
        return;
    }
    std::lock_guard<std::mutex> lk(m_ClockMutex);
    m_AnchorSteadyNs = steadyNs;
    m_AnchorMedia = pts;
    m_ClockRunning = !m_Paused.load() && !m_Hold.load();
    m_ClockSerial = m_Serial.load();
}

void MediaPipeline::setLinkShared(bool shared)
{
    if (m_LinkShared && !shared) {
        m_LinkSharedEndNs = steadyNowNs();
    }
    m_LinkShared = shared;
}

double MediaPipeline::queuedVideoSec() const
{
    std::lock_guard<std::mutex> lk(m_PktMutex);
    return m_VideoQ.durationSec;
}

void MediaPipeline::setQueueGoal(double sec, double maxBytes)
{
    m_QueueGoalSec = sec;
    m_QueueMaxBytes = maxBytes;
}

void MediaPipeline::setReadUntil(double sec, bool releaseLive)
{
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        m_ReadUntilSec = sec;
        m_ReleaseLive = releaseLive;
    }
    m_DemuxCv.notify_all();
}

MediaPipeline::QualityInputs MediaPipeline::qualityInputs() const
{
    QualityInputs q;
    const playerbuffer::Status& s = m_Gate.status();
    q.aheadSec = s.aheadSec;
    q.holding = s.holding;
    const uint64_t now = steadyNowNs();
    const double pos = position();
    std::lock_guard<std::mutex> lk(m_PktMutex);
    double storedEnd = m_VideoEndSec;
    if (m_Info.hasAudio && m_AudioInput == m_VideoInput && std::isfinite(m_AudioEndSec)) {
        storedEnd = std::min(storedEnd, m_AudioEndSec);  // 聲音先播完也算播完
    }
    q.storedSec = std::isfinite(storedEnd) ? std::max(storedEnd - pos, 0.0) : 0.0;
    q.queueFull = m_DemuxFull || m_DemuxEof || (m_VideoDone && (!m_Info.hasAudio || m_AudioDone));
    q.rxMbps = m_Rate.rxMbps(now);
    q.recentMbps = m_Rate.rxMbps(now, playerbuffer::kRxShortSec);
    q.needMbps = m_Rate.needMbps();
    q.freshMbps = m_Rate.freshMbps(now);
    q.freshSec = m_Rate.freshSec(now);
    q.freshBytes = m_Rate.freshBytes();
    return q;
}

bool MediaPipeline::firstFrameReady() const
{
    std::lock_guard<std::mutex> lk(m_FrameMutex);
    const int cur = m_Serial.load();
    for (const FrameItem& f : m_Frames) {
        if (f.serial == cur) {
            return true;
        }
    }
    return false;
}

void MediaPipeline::pumpBuffering()
{
    playerbuffer::GateInput in;
    in.nowNs = steadyNowNs();
    in.serial = m_Serial.load();
    in.paused = m_Paused.load();
    in.positionSec = position();
    in.durationSec = m_Info.durationSec;
    in.network = m_Network;
    if (m_LinkShared) {
        in.linkShare = 0.5;
    }
    else if (m_LinkSharedEndNs != 0) {
        // 剛結束：量速率的視窗裡還有一段是分享的時候
        in.linkShare = std::min(1.0, 0.5 + 0.5 * static_cast<double>(in.nowNs - m_LinkSharedEndNs) / 1e9 / playerbuffer::kRxWindowSec);
    }
    in.deviceSec = m_Info.hasAudio ? 2.0 * m_DevBufferFrames / kOutRate : 0.0;  // 同 audioCallback 的 latencyNs
    {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        in.started = m_ClockSerial == in.serial;
    }
    double decodedEnd = playerbuffer::kUnknown;
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        decodedEnd = m_DecodedEndSec;
    }
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        in.videoDry = playerbuffer::videoDry(m_VideoQ.q.empty(), m_VideoDone, decodedEnd, in.positionSec,
                                             m_AudioInput == m_VideoInput ? m_AudioEndSec : playerbuffer::kUnknown);
        in.coveredSec = playerbuffer::coveredSec(m_VideoEndSec, m_VideoDone, m_Info.hasAudio, m_AudioEndSec, m_AudioDone,
                                                 m_AudioInput == m_VideoInput);
        in.noMore = m_DemuxFull || m_DemuxEof || (m_VideoDone && (!m_Info.hasAudio || m_AudioDone));
        in.needMbps = m_Rate.needMbps();
        in.rxMbps = m_Rate.rxMbps(in.nowNs);
    }
    // §MEDIA-QUALITY：上限照量到的碼率重算（約 2 分鐘、記憶體上限）；放寬了要叫醒停著的讀取
    {
        const playerquality::Budget b = playerquality::queueBudget(in.needMbps, m_QueueGoalSec, m_QueueMaxBytes);
        const double fps = m_Info.fps > 1.0 ? m_Info.fps : 30.0;
        bool raised = false;
        {
            std::lock_guard<std::mutex> lk(m_PktMutex);
            raised = b.sec > m_QueueLimitSec || static_cast<int64_t>(b.bytes) > m_QueueLimitBytes;
            m_QueueLimitSec = b.sec;
            m_QueueLimitBytes = static_cast<int64_t>(b.bytes);
            m_MaxVideoPackets = std::max(kMinVideoPackets, static_cast<size_t>(b.sec * fps * 1.25) + 100);
            m_MaxAudioPackets = std::max(kMinAudioPackets, static_cast<size_t>(b.sec * kAudioPacketsPerSec * 1.25) + 200);
        }
        if (raised) {
            m_DemuxCv.notify_all();
        }
    }
    // 佇列裝得下幾秒（位元組與包數的上限；留一成，滿了之前就到得了）
    in.capacitySec = m_Info.fps > 1.0 ? 0.9 * static_cast<double>(m_MaxVideoPackets) / m_Info.fps : 0.0;
    if (in.needMbps > 0.0) {
        const double bySize = 0.9 * static_cast<double>(m_QueueLimitBytes) * 8.0 / (in.needMbps * 1e6);
        in.capacitySec = in.capacitySec > 0.0 ? std::min(in.capacitySec, bySize) : bySize;
    }
    const playerbuffer::Status before = m_Gate.status();
    m_Gate.step(in);
    const playerbuffer::Status& s = m_Gate.status();
    if (s.holding == before.holding) {
        return;
    }
    if (s.holding) {
        m_HoldSerial = in.serial;
        {
            std::lock_guard<std::mutex> lk(m_AudioMutex);
            if (m_Serial.load() != in.serial) {
                return;  // 剛跳轉：新的序號由它自己的第一張影像開始，下一圈閘門也會跟著歸零
            }
            m_Hold.store(true);
        }
        {
            std::lock_guard<std::mutex> lk(m_ClockMutex);
            if (m_ClockRunning && m_ClockSerial == in.serial) {
                m_PausedAt = std::max(0.0, m_AnchorMedia + static_cast<double>(static_cast<int64_t>(in.nowNs - m_AnchorSteadyNs)) / 1e9);
                m_ClockRunning = false;
            }
        }
        // §MEDIA-QUALITY：原本這裡把上限從 10 秒放寬到 40 秒；現在平常就約 2 分鐘（上面的 queueBudget），不必再放寬
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-PLAYER-BUF] hold #%d at %.2f s: ahead=%.2f s target=%.1f s need=%.1f Mbps rx=%.1f Mbps%s", s.holds, in.positionSec,
                    s.aheadSec, s.targetSec, s.needMbps, s.rxMbps, s.slow ? " (source too slow)" : "");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        m_Stats.holds++;
        m_Stats.holdSec += before.heldSec;
    }
    if (m_HoldSerial != in.serial) {
        return;  // 停著的時候跳轉：seek() 已經放開了
    }
    {
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        if (m_Serial.load() != in.serial) {
            return;
        }
        m_Hold.store(false);
    }
    if (!m_Info.hasAudio) {
        // 有聲音時由下一次音訊回呼重新對時；沒有聲音就從停住的那一點接著走
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        if (!m_Paused.load() && !m_ClockRunning && m_ClockSerial == in.serial) {
            m_AnchorSteadyNs = steadyNowNs();
            m_AnchorMedia = m_PausedAt;
            m_ClockRunning = true;
        }
    }
    m_FrameCv.notify_all();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-PLAYER-BUF] resume at %.2f s after %.1f s: ahead=%.1f s of %.1f s need=%.1f Mbps rx=%.1f Mbps%s",
                in.positionSec, before.heldSec, s.aheadSec, before.targetSec, s.needMbps, s.rxMbps,
                in.noMore ? " (queue full or end of file)" : "");
}

// ── 控制 ──

void MediaPipeline::setPaused(bool paused)
{
    if (m_Paused.exchange(paused) == paused) {
        return;
    }
    std::lock_guard<std::mutex> lk(m_ClockMutex);
    if (paused) {
        if (m_ClockRunning && m_ClockSerial == m_Serial.load()) {
            m_PausedAt = std::max(0.0, m_AnchorMedia + static_cast<double>(static_cast<int64_t>(steadyNowNs() - m_AnchorSteadyNs)) / 1e9);
        }
        m_ClockRunning = false;
    }
    else if (!m_Info.hasAudio && !m_Hold.load()) {
        // 有聲音時由下一次音訊回呼重新對時；沒有聲音就從停住的那一點接著走（停下來存的話，存夠了由 pumpBuffering() 接著走）
        m_AnchorSteadyNs = steadyNowNs();
        m_AnchorMedia = m_PausedAt;
        m_ClockRunning = true;
        m_ClockSerial = m_Serial.load();
    }
    m_FrameCv.notify_all();
}

void MediaPipeline::seek(double sec)
{
    if (!m_Info.seekable) {
        return;
    }
    sec = std::max(0.0, std::min(sec, std::max(0.0, m_Info.durationSec - 0.5)));
    const int serial = m_Serial.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        m_SeekReq = true;
        m_SeekTarget = sec;
        m_SeekSerial = serial;
        m_VideoQ.clear();
        m_AudioQ.clear();
        resetReadMarksLocked();
    }
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        for (FrameItem& f : m_Frames) {
            av_frame_free(&f.frame);
        }
        m_Frames.clear();
        m_VideoEof = false;
        m_DecodedEndSec = playerbuffer::kUnknown;
        m_DropBefore = sec;
        m_DropSerial = serial;
    }
    {
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        m_RingFill = 0;
        m_RingRead = 0;
        m_RingSerial = -1;
        m_StartGate = false;
        m_AudioEof = false;
        m_Hold.store(false);  // §VR-PLAYER-BUF：跳轉不等，第一張影像解出來就播
        m_AudioDropBefore = sec;
        m_AudioDropSerial = serial;
    }
    {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        m_ClockRunning = false;
        m_PausedAt = sec;
    }
    m_DemuxCv.notify_all();
    m_PktCv.notify_all();
    m_FrameCv.notify_all();
    m_FrameSpaceCv.notify_all();
    m_AudioSpaceCv.notify_all();
}

void MediaPipeline::setVolume(float v)
{
    m_Volume.store(std::clamp(v, 0.0f, 2.0f), std::memory_order_relaxed);
}

bool MediaPipeline::finished() const
{
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        if (!m_DemuxEof || !m_VideoQ.q.empty() || !m_AudioQ.q.empty()) {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        if (!m_VideoEof || !m_Frames.empty()) {
            return false;
        }
    }
    if (m_Info.hasAudio) {
        std::lock_guard<std::mutex> lk(m_AudioMutex);
        if (!m_AudioEof || m_RingFill > 0) {
            return false;
        }
    }
    return true;
}

std::string MediaPipeline::fatalError() const
{
    std::lock_guard<std::mutex> lk(m_StatsMutex);
    return m_Fatal;
}

MediaPipeline::Stats MediaPipeline::takeStats()
{
    Stats s;
    {
        std::lock_guard<std::mutex> lk(m_StatsMutex);
        s = m_Stats;
        m_Stats = Stats();
    }
    {
        std::lock_guard<std::mutex> lk(m_PktMutex);
        s.bufferedSec = m_Info.hasAudio ? std::min(m_VideoQ.durationSec, m_AudioQ.durationSec) : m_VideoQ.durationSec;
        s.needMbps = m_Rate.needMbps();
    }
    {
        std::lock_guard<std::mutex> lk(m_FrameMutex);
        s.frameQueue = static_cast<int>(m_Frames.size());
    }
    {
        std::lock_guard<std::mutex> lk(m_ClockMutex);
        s.clockErrMaxMs = m_ClockErrMaxMs;
        m_ClockErrMaxMs = 0.0f;
    }
    return s;
}

std::string MediaPipeline::describe() const
{
    char buf[512];
    // §REVIEW-1215 R056：m_VideoHw 改成 atomic（解碼執行緒退軟解時會寫），這裡改用 load() 讀
    std::snprintf(buf, sizeof(buf),
                  "container=%s video=%s%s%s %dbit %dx%d aspect=%.3f fps=%.3f decoder=%s%s audio=%s duration=%.1f s seekable=%d",
                  m_Info.container.c_str(), m_Info.videoCodec.c_str(), m_Info.videoProfile.empty() ? "" : "/",
                  m_Info.videoProfile.c_str(), m_Info.videoBits, m_Info.width, m_Info.height,
                  static_cast<double>(m_Info.frameAspect), m_Info.fps, m_Info.decoder.c_str(),
                  m_VideoHw.load(std::memory_order_acquire) ? "(hw)" : "(sw)",
                  m_Info.hasAudio ? m_Info.audioCodec.c_str() : "none", m_Info.durationSec, m_Info.seekable ? 1 : 0);
    return buf;
}

}  // namespace player
