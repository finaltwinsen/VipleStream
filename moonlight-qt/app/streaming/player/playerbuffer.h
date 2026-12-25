// VipleStream 2.0 §VR-PLAYER-BUF（2026-12-17）— 影片來得比播放慢的時候怎麼辦、音軌有缺口的時候怎麼辦（純邏輯）。
//
// 原本沒有緩衝這一層：聲音沒得放就停住時鐘，下一小塊資料一到就繼續。來源比需要的慢時每秒停好幾次（外網 5.1 Mbps 播
// 12.7 Mbps 的片，60 秒停 559 次、每次 40～150 ms），看起來就是卡住，畫面上也沒有任何說明。現在：
//
//   1. RateMeter 量兩個速率：影片需要的（每一秒影片幾個位元）與目前收到的（只算真的在讀的時間；佇列滿了停下來不讀不算）。
//   2. Gate 決定停與續。已經在播、而播放位置之後剩不到 kLowWaterSec（或下一張影像解不出來、已經晚了，見 videoDry()）就停下來
//      存，存到 targetSec() 再繼續；讀到片尾、或佇列已經滿了（再等也不會更多）就馬上繼續。
//   3. 開頭與跳轉之後（時鐘還沒走過）Gate 不管：第一張影像解出來就播，跟以前一樣快。真的接不上才停下來存。
//   4. 停了 kNoticeSec 還沒好才在畫面上顯示進度；收到的速率低於需要的，才說是連線太慢（兩個數字）。
//   5. 開片時判斷 VR 格式要另開一條連線抓幾張畫面，會分走一半的線路。先讓播放存一點再開始抓（linkToSpare），抓的時候收到的
//      速率只算一半的線路（GateInput::linkShare）：不然連線明明夠用，開頭也會停好幾秒、還說是太慢。
//
// 存多少（targetSec，speed＝收到 ÷ 需要）：
//   - 存 B 秒可以連續播 B ÷ (1 − speed) 秒，所以要連續播 kPlayGoalSec（30 秒）就存 30 × (1 − speed)；speed 打九折留餘裕。
//   - 一次最多等 kMaxWaitSec（30 秒）：不超過 30 × speed（最少 2 秒）。連線非常慢時寧可先播一段，不要一直等。
//   - 速度夠（speed ≥ 1.1）只存 kMinTargetSec；一分鐘內又停就加倍（連線平均夠快、但一陣一陣的）。
//   - 到片尾的、佇列裝得下的，不會多存。
//
// 音軌的缺口（R056）：時間戳往前跳就補同樣長的靜音，不論多長（原本超過 0.5 秒就不補，聲音從此比影像快那麼多，到下一次跳轉
// 才恢復）。例外是影像在同一個地方也跳了 kJumpSec 以上（把兩段錄影接起來的檔）：那一段根本沒有內容，時鐘直接接過去。
// 還沒讀到聲音時，分得出「還沒到」和「這一段本來就沒有聲音」：同一個檔的影像已經讀到比聲音晚 kHoleSlackSec 以上，
// 或佇列滿了，就是沒有聲音，邊播邊補靜音。原本這裡會停住時鐘等聲音：音軌比影像早結束、後面還有很多影像時就永遠停在那裡。
//
// header-only，只用標準函式庫（不依賴 Qt／FFmpeg／SDL）。測試在 moonlight-qt/tests/player_buffer/。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>

namespace playerbuffer {

constexpr double kUnknown = std::numeric_limits<double>::quiet_NaN();

// ── 速率 ──

constexpr double kRxWindowSec = 6.0;     // 「收到多快」看最近這麼久
constexpr double kRxShortSec = 3.0;      // §MEDIA-DOWN-RECENT：線路剛變慢時，6 秒的平均還混著之前的快速度；選降到多少看這麼久
constexpr double kRxMinSec = 1.0;        // 讀不到這麼久，還不算數
constexpr double kRxBinSec = 0.05;
constexpr double kNeedWindowSec = 30.0;  // 「需要多快」看最近讀到的這麼多秒影片（片子的碼率一直在變）
constexpr double kNeedMinSec = 4.0;      // 讀到的不到這麼多秒：不足的部分用容器寫的平均碼率
constexpr double kMediaJumpSec = 5.0;    // 相鄰兩包差這麼多秒以上是時間戳跳了，不是影片內容

class RateMeter
{
public:
    // 新的一場。averageMbps＝容器寫的平均碼率（沒有就 0）
    void reset(double averageMbps, uint64_t nowNs)
    {
        *this = RateMeter();
        m_AverageMbps = averageMbps > 0.0 && std::isfinite(averageMbps) ? averageMbps : 0.0;
        m_Reading = true;
        m_ReadSinceNs = nowNs;
    }

    // 跳轉之後：收到的速率從現在重新量，影片需要的速率留著
    void restart(uint64_t nowNs)
    {
        m_Rx.clear();
        m_RxFromSec = busySec(nowNs);
        m_LastMediaSec = kUnknown;
        m_FreshBytes = 0.0;
    }

    // 停下來不讀（佇列滿了、讀完了）／又開始讀
    void idle(uint64_t nowNs)
    {
        m_BusySec = busySec(nowNs);
        m_Reading = false;
    }
    void busy(uint64_t nowNs)
    {
        m_BusySec = busySec(nowNs);
        m_Reading = true;
        m_ReadSinceNs = nowNs;
    }

    // 讀到一包。mediaSec＝這一包的影片時間（只給影像的解碼時間，其他的給 kUnknown）
    void add(uint64_t nowNs, int bytes, double mediaSec)
    {
        const double t = busySec(nowNs);
        if (m_Rx.empty() || t - m_Rx.back().t >= kRxBinSec) {
            m_Rx.push_back({t, 0.0});
        }
        m_Rx.back().bytes += bytes;
        m_FreshBytes += bytes;
        while (m_Rx.size() > 1 && m_Rx.front().t < t - kRxWindowSec - kRxBinSec) {
            m_Rx.pop_front();
        }
        m_Bin.bytes += bytes;
        if (!std::isfinite(mediaSec)) {
            return;
        }
        const double d = mediaSec - m_LastMediaSec;  // 第一包是 NaN：下面兩個比較都不成立
        if (d > 0.0 && d < kMediaJumpSec) {
            m_Bin.t += d;
        }
        m_LastMediaSec = mediaSec;
        if (m_Bin.t >= 1.0) {
            m_Need.push_back(m_Bin);
            m_NeedSec += m_Bin.t;
            m_NeedBytes += m_Bin.bytes;
            m_Bin = Bin();
            while (m_Need.size() > 1 && m_NeedSec - m_Need.front().t >= kNeedWindowSec) {
                m_NeedSec -= m_Need.front().t;
                m_NeedBytes -= m_Need.front().bytes;
                m_Need.pop_front();
            }
        }
    }

    // 影片需要的速率（Mbps）；0＝還不知道
    double needMbps() const
    {
        const double sec = m_NeedSec + m_Bin.t;
        const double mbits = (m_NeedBytes + m_Bin.bytes) * 8.0 / 1e6;
        if (sec >= kNeedMinSec) {
            return mbits / sec;
        }
        if (m_AverageMbps > 0.0) {
            return (mbits + m_AverageMbps * (kNeedMinSec - sec)) / kNeedMinSec;
        }
        return sec >= 1.0 ? mbits / sec : 0.0;
    }

    // §MEDIA-QUALITY：從這一場開始（或跳轉）到現在，收了多少、真的在讀的時間多久、平均多快（負的＝還不到 1 秒）。
    // 剛開始播、剛跳轉時緩衝本來就是空的，看這個判斷連線夠不夠（playerquality 的規則 1）
    double freshBytes() const { return m_FreshBytes; }
    double freshSec(uint64_t nowNs) const { return std::max(busySec(nowNs) - m_RxFromSec, 0.0); }
    double freshMbps(uint64_t nowNs) const
    {
        const double sec = freshSec(nowNs);
        return sec >= kRxMinSec ? m_FreshBytes * 8.0 / sec / 1e6 : -1.0;
    }

    // 目前收到的速率（Mbps）；負的＝量得還不夠久
    double rxMbps(uint64_t nowNs, double windowSec = kRxWindowSec) const
    {
        const double t = busySec(nowNs);
        const double w = std::min(t - m_RxFromSec, windowSec);
        if (w < kRxMinSec) {
            return -1.0;
        }
        double bytes = 0.0;
        for (const Bin& b : m_Rx) {
            bytes += b.t > t - w ? b.bytes : 0.0;
        }
        return bytes * 8.0 / w / 1e6;
    }

private:
    struct Bin {
        double t = 0.0;      // 收到：開始的時刻（在讀的時間）；需要：這一格有幾秒影片
        double bytes = 0.0;
    };
    double busySec(uint64_t nowNs) const
    {
        return m_BusySec + (m_Reading && nowNs > m_ReadSinceNs ? static_cast<double>(nowNs - m_ReadSinceNs) / 1e9 : 0.0);
    }

    double m_AverageMbps = 0.0;
    double m_BusySec = 0.0;      // 到 m_ReadSinceNs 為止真的在讀的時間
    uint64_t m_ReadSinceNs = 0;
    bool m_Reading = false;
    std::deque<Bin> m_Rx;
    double m_RxFromSec = 0.0;
    double m_FreshBytes = 0.0;
    std::deque<Bin> m_Need;
    Bin m_Bin;
    double m_NeedSec = 0.0, m_NeedBytes = 0.0;
    double m_LastMediaSec = kUnknown;
};

// ── 停與續 ──

constexpr double kLowWaterSec = 0.06;      // 還沒交給聲音裝置的剩不到這麼多就停（不等到真的斷掉）
constexpr double kVideoLateSec = 0.05;     // 沒有封包可以解，而且下一張影像已經晚了這麼多
constexpr double kMinTargetSec = 0.5;      // 再快的來源停了也至少存這麼多
constexpr double kUnknownTargetSec = 2.0;  // 還量不出速率時；連線斷了或非常慢時也至少要這麼多
constexpr double kPlayGoalSec = 30.0;      // 續播之後希望能連續播這麼久
constexpr double kMaxWaitSec = 30.0;       // 一次最多等這麼久
constexpr double kSpeedMargin = 0.9;
constexpr double kRepeatSec = 60.0;        // 續播不到這麼久又停，算同一陣
constexpr int kMaxRepeat = 4;              // 最少存的量最多加倍到 0.5 × 2⁴ ＝ 8 秒
constexpr double kNoticeSec = 1.0;         // 停了這麼久還沒好，畫面上才顯示
constexpr double kStartNoticeSec = 3.0;    // 開頭與跳轉之後等第一張影像：這麼久還沒出來，而且是連線太慢，才說明
constexpr double kSlowBelow = 0.95;        // 收到的低於需要的這個比例才說是太慢（兩個數字印出來要看得出差別）
// 讀取最多領先播放位置這麼多秒。平常 10 秒；停過之後放寬，存得下 targetSec 的上限，也讓之後有機會多存一點
constexpr double kQueueSec = 10.0;
constexpr double kLongQueueSec = 40.0;

// speed＝收到 ÷ 需要（負的＝不知道）；repeat＝一分鐘內第幾次又停；remainSec＝到片尾還有幾秒（0＝不知道）；
// capacitySec＝佇列最多裝得下幾秒
inline double targetSec(double speed, int repeat, double remainSec, double capacitySec)
{
    const double remain = remainSec > 0.0 ? remainSec : std::numeric_limits<double>::infinity();
    double t = kUnknownTargetSec;
    double most = kPlayGoalSec;
    if (speed >= 0.0) {
        const double drain = std::max(0.0, 1.0 - kSpeedMargin * speed);  // 播一秒，存的會少幾秒
        t = remain < kPlayGoalSec ? remain * drain + kMinTargetSec : kPlayGoalSec * drain;  // 剩不到 30 秒：夠播完就好
        most = std::clamp(kMaxWaitSec * speed, kUnknownTargetSec, kPlayGoalSec);
    }
    t = std::max(t, kMinTargetSec * static_cast<double>(1 << std::clamp(repeat, 0, kMaxRepeat)));
    t = std::min({t, most, remain});
    if (capacitySec > 0.0) {
        t = std::min(t, capacitySec);
    }
    return std::max(t, kMinTargetSec);
}

struct GateInput {
    uint64_t nowNs = 0;
    int serial = 0;              // 跳轉一次加一
    bool paused = false;         // 使用者按了暫停
    bool started = false;        // 這個序號的時鐘走過了
    double positionSec = 0.0;
    double coveredSec = kUnknown;  // 已經讀到影片的第幾秒（影像與聲音取小的那個）；NaN＝不知道
    double deviceSec = 0.0;      // 已經交給聲音裝置、還沒放出來的（播放位置是「聽到哪裡」，比讀走的晚這麼多）
    bool videoDry = false;       // videoDry()
    bool noMore = false;         // 讀到片尾、或佇列滿了
    double needMbps = 0.0;       // RateMeter
    double rxMbps = -1.0;
    double durationSec = 0.0;    // 0＝不知道（直播）
    double capacitySec = 0.0;
    bool network = false;        // 來源是網址
    double linkShare = 1.0;      // rxMbps 用到線路的幾成（另一條連線也在抓的時候 0.5）
};

struct Status {
    bool holding = false;    // 停下來存
    bool notice = false;     // 畫面上要顯示
    bool slow = false;       // 是連線太慢（needMbps、rxMbps 這兩個數字可以顯示）
    double progress = -1.0;  // 存到幾成（0..1）；負的＝沒有目標（在等第一張影像）
    double aheadSec = 0.0;
    double targetSec = 0.0;
    double heldSec = 0.0;    // 這一次停了多久（暫停的時間不算）
    double needMbps = 0.0;
    double rxMbps = 0.0;
    int holds = 0;           // 這一場停過幾次
};

class Gate
{
public:
    void reset() { *this = Gate(); }
    const Status& status() const { return m_S; }

    void step(const GateInput& in)
    {
        if (in.serial != m_Serial) {
            m_Serial = in.serial;
            m_SinceNs = in.nowNs;
            m_PrevNs = in.nowNs;
            m_ResumedNs = 0;
            m_Repeat = 0;
            m_S.holding = false;
        }
        // 暫停的時間不算在等
        if (in.paused && in.nowNs > m_PrevNs) {
            m_SinceNs += in.nowNs - m_PrevNs;
        }
        m_PrevNs = in.nowNs;

        const double speed = in.needMbps > 0.0 && in.rxMbps >= 0.0 ? in.rxMbps / (in.needMbps * in.linkShare) : -1.0;
        const double ahead = std::isfinite(in.coveredSec) ? in.coveredSec - in.positionSec : std::numeric_limits<double>::infinity();
        // 直播的資料是照時間產生的，收到的速率看不出連線快慢；本機檔案沒有連線
        const bool slow = in.network && in.durationSec > 0.0 && speed >= 0.0 && speed < kSlowBelow;

        if (!m_S.holding && in.started && !in.paused && !in.noMore && (ahead < kLowWaterSec + in.deviceSec || in.videoDry)) {
            m_S.holding = true;
            m_S.progress = 0.0;
            m_S.holds++;
            m_Repeat = m_ResumedNs != 0 && secs(in.nowNs - m_ResumedNs) < kRepeatSec ? m_Repeat + 1 : 0;
            m_SinceNs = in.nowNs;
        }
        const double waited = secs(in.nowNs - m_SinceNs);
        if (m_S.holding) {
            const double remain = in.durationSec > 0.0 ? std::max(in.durationSec - in.positionSec, 0.01) : 0.0;
            m_S.targetSec = targetSec(speed, m_Repeat, remain, in.capacitySec);
            // 進度不倒退：目標會跟著量到的速率變
            m_S.progress = std::max(m_S.progress, std::clamp(ahead / m_S.targetSec, 0.0, 1.0));
            if (in.noMore || ahead >= m_S.targetSec || (waited >= kMaxWaitSec && ahead >= kUnknownTargetSec)) {
                m_S.holding = false;
                m_ResumedNs = in.nowNs;
            }
        }
        if (!m_S.holding) {
            m_S.progress = -1.0;
            m_S.targetSec = 0.0;
        }
        m_S.heldSec = m_S.holding ? waited : 0.0;
        m_S.aheadSec = std::isfinite(ahead) ? ahead : 0.0;
        m_S.needMbps = in.needMbps;
        m_S.rxMbps = std::max(in.rxMbps, 0.0);
        m_S.slow = slow;
        m_S.notice = !in.paused && ((m_S.holding && waited >= kNoticeSec) || (!in.started && slow && waited >= kStartNoticeSec));
    }

private:
    static double secs(uint64_t ns) { return static_cast<double>(static_cast<int64_t>(ns)) / 1e9; }

    Status m_S;
    int m_Serial = std::numeric_limits<int>::min();
    uint64_t m_SinceNs = 0;    // 這一次停下來（或開頭／跳轉）的時刻
    uint64_t m_PrevNs = 0;
    uint64_t m_ResumedNs = 0;
    int m_Repeat = 0;
};

// 線路分得出來給另一條連線用嗎（開片時抓幾張畫面判斷 VR 格式，formatprobe，最多約 6 秒）。一半的線路播 6 秒最多吃掉 3 秒多，
// 先存到 kSpareSec；快一倍以上的連線不必等。剛好夠用的連線存不起來，等 kSpareWaitSec 就開始。停下來存的時候不開始
constexpr double kSpareSec = 4.0;
constexpr double kSpareSpeed = 2.0;
constexpr double kSpareWaitSec = 20.0;
inline bool linkToSpare(const Status& s, double waitedSec)
{
    return !s.holding && (waitedSec >= kSpareWaitSec || s.aheadSec >= kSpareSec || (s.needMbps > 0.0 && s.rxMbps >= kSpareSpeed * s.needMbps));
}

// ── 音軌的缺口 ──

constexpr double kAudioGapSec = 0.03;    // 聲音的時間和寫到的地方差超過這麼多才處理（比一個 AAC 幀 21 ms 大）
constexpr double kJumpSec = 10.0;        // 影像和聲音在同一個地方都跳了這麼多以上＝那一段沒有內容
constexpr double kJumpMatchSec = 3.0;    // 兩邊跳的起點與終點各差不到這麼多，算同一個地方
constexpr double kHoleSlackSec = 5.0;    // 同一個檔裡，影像已經讀到比聲音晚這麼多＝這一段沒有聲音（一般檔案交錯在 1～2 秒內）

enum class AudioStep {
    Write,    // 接得上
    Silence,  // 中間缺一段：先補 frames 個靜音
    Trim,     // 重疊：丟掉前面 frames 個
};
struct AudioPlan {
    AudioStep step = AudioStep::Write;
    int64_t frames = 0;
};

// 聲音已經寫到影片的 writeSec，下一段的時間是 ptsSec
inline AudioPlan planAudio(double writeSec, double ptsSec, int rate)
{
    const double gap = ptsSec - writeSec;
    AudioPlan p;
    if (gap > kAudioGapSec) {
        p.step = AudioStep::Silence;
        p.frames = static_cast<int64_t>(gap * rate + 0.5);
    }
    else if (gap < -kAudioGapSec) {
        p.step = AudioStep::Trim;
        p.frames = static_cast<int64_t>(-gap * rate);
    }
    return p;
}

// 聲音從 audioFrom 跳到 audioTo、影像最近一次大跳躍是 videoFrom → videoTo（沒有跳過＝NaN）：是不是同一個地方一起跳的
inline bool bothJumped(double audioFrom, double audioTo, double videoFrom, double videoTo)
{
    return audioTo - audioFrom > kJumpSec && videoTo - videoFrom > kJumpSec && std::fabs(audioFrom - videoFrom) < kJumpMatchSec &&
           std::fabs(audioTo - videoTo) < kJumpMatchSec;
}

// 開頭或跳轉之後，還沒寫過聲音時從影片的第幾秒算起（聲音比這裡晚，中間才補靜音）。seekSec＝跳轉的目標（沒有跳轉＝NaN），
// videoFirstSec＝第一包影像（還沒讀到＝NaN），videoFrom → videoTo＝影像最近一次大跳躍（沒有＝NaN）。
// 正常跳轉的第一包影像是目標之前的關鍵幀，結果就是目標。比目標晚＝跳轉實際落在後面（起始時間不是 0 的 .ts、跳轉失敗沿用
// 原位置）；目標落在影像跳過的那一段裡也一樣，目標之前的影像會丟掉，到 videoTo 才有東西看。這時從目標開始補靜音，畫面會凍住同樣久
inline double firstAudioSec(double seekSec, double videoFirstSec, double videoFrom, double videoTo)
{
    const double at = std::fmax(seekSec, videoFirstSec);  // fmax 略過 NaN
    return videoFrom < seekSec && videoTo > at ? videoTo : at;
}

// 聲音的封包用完了：這一段是本來就沒有聲音（true），還是只是還沒讀到。videoReadSec＝同一個檔的影像讀到第幾秒（不同檔＝NaN）
inline bool audioHole(double writeSec, double videoReadSec, bool queueFull)
{
    return queueFull || videoReadSec - writeSec >= kHoleSlackSec;
}

// 影像的封包用完了，下一張也已經晚了。解碼器裡通常還押著好幾張，要有新的封包才吐得出來（多執行緒軟解、硬體解碼器都是），
// 只看讀到哪裡會晚 0.2～0.3 秒才停，停之前的影像一張比一張晚。要等到真的晚了才算：剛開播、跳轉之後封包是一包一包剛好來得及，
// 佇列本來就會一直見底，那時停下來存只會讓跳轉變慢。
// decodedEndSec＝最後解出來的那一張放到第幾秒；audioEndSec＝同一個檔的聲音讀到第幾秒（不同檔＝NaN），聲音已經超前
// kHoleSlackSec 以上就是影像這一段沒有新的畫面（投影片），不是沒讀到
inline bool videoDry(bool queueEmpty, bool videoDone, double decodedEndSec, double positionSec, double audioEndSec)
{
    return queueEmpty && !videoDone && positionSec - decodedEndSec > kVideoLateSec && !(audioEndSec - decodedEndSec >= kHoleSlackSec);
}

// 影片讀到第幾秒了（影像與聲音都有的地方，GateInput::coveredSec）。讀完的那一條不算數；同一個檔裡，某一條落後另一條
// kHoleSlackSec 以上就是它那一段沒有內容，不必等它。還沒讀到的一條（NaN）不算；兩條都沒有＝NaN
inline double coveredSec(double videoEndSec, bool videoDone, bool hasAudio, double audioEndSec, bool audioDone, bool sameFile)
{
    constexpr double kAll = std::numeric_limits<double>::infinity();
    double v = videoDone ? kAll : videoEndSec;
    if (!hasAudio) {
        return v;
    }
    double a = audioDone ? kAll : audioEndSec;
    if (sameFile) {
        const double read = std::fmax(videoEndSec, audioEndSec) - kHoleSlackSec;  // fmax／fmin 會略過 NaN
        v = std::fmax(v, read);
        a = std::fmax(a, read);
    }
    return std::fmin(v, a);
}

}  // namespace playerbuffer
