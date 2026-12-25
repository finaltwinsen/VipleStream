// VipleStream §MEDIA-QUALITY（2026-12-18）— 影片播放器：連線太慢時自動降畫質、夠快時升回原檔（純邏輯）。
//
// 背景：主機分享的影片直接用 HTTP Range 抓原檔，原本只領先 10 秒。使用者的情況是 12.7 Mbps 的片、實收 4.5～6.9 Mbps，
// 10 秒後就卡住、也沒有說明。使用者定案（2026-12-17）：
//   - 緩衝上限加大到約 2 分鐘（queueBudget），暫停時繼續下載；一開始照樣馬上播。
//   - 畫質選項：自動（預設）／原始畫質。原始畫質一律不轉檔，但顯示「先緩衝約 X 分鐘就能一路看完」（bufferAdvice）。
//   - 自動降畫質的主規則是「緩衝不到 10 秒」，另有四條輔助規則（Controller::step 的註解逐條對照）：
//       1. 剛開始播、剛跳轉（緩衝本來就空）：不看 10 秒，看這段時間實際的下載速度；量了至少 3 秒或 2 MB、
//          而且速度 < 需要的 × 1.0 就直接降。
//       2. 緩衝不到 10 秒而且正在往下掉才降；正在回升不降。
//       3. 剩下的片長在目前的緩衝＋下載速度下看得完就不降。
//       4. 升回原檔：緩衝 > 60 秒，而且速度 ≥ 原檔需要的 × 1.3 持續 30 秒以上；升回之後又掉到要降（升回失敗），
//          下次要等的時間加倍，上限 10 分鐘。
//   - 降下去的碼率＝實測速度 × 0.8（實測速度怎麼取見 downSpeed）；之後還是不到 10 秒（而且在掉）就再降一級。
//
// header-only，只用標準函式庫（不依賴 Qt／FFmpeg／SDL）。測試在 moonlight-qt/tests/player_quality/。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>

namespace playerquality {

enum class Mode {
    Auto,      // 預設：緩衝加大＋連線不夠時轉檔降畫質（主機能轉檔時）
    Original,  // 一律原檔：緩衝加大＋「先緩衝約 X 分鐘」的提示
};

// ── 緩衝的上限（秒與位元組）──

constexpr double kQueueGoalSec = 120.0;                  // 一般播放領先約 2 分鐘
constexpr double kMinQueueBytes = 64.0 * 1024 * 1024;    // 原本的上限，碼率低的片也至少這麼多
constexpr double kMaxQueueBytes = 512.0 * 1024 * 1024;   // 一般播放最多佔這麼多記憶體（2 分鐘 × 34 Mbps）
constexpr double kMaxWaitBytes = 1024.0 * 1024 * 1024;   // 原始畫質、使用者選「等」（暫停）時最多存這麼多
constexpr double kByteMargin = 1.25;                     // 碼率會變：位元組上限多留兩成五

struct Budget {
    double sec = 0.0;    // 領先播放位置最多幾秒
    double bytes = 0.0;  // 封包佇列最多幾個位元組
};

// needMbps＝影片需要的速率（0＝還不知道，用最低的位元組上限）；wantSec＝想存幾秒；maxBytes＝記憶體上限
inline Budget queueBudget(double needMbps, double wantSec, double maxBytes = kMaxQueueBytes)
{
    Budget b;
    b.sec = std::max(wantSec, 1.0);
    if (!(needMbps > 0.0)) {
        b.bytes = kMinQueueBytes;
        return b;
    }
    const double bytesPerSec = needMbps * 1e6 / 8.0 * kByteMargin;
    b.bytes = std::clamp(b.sec * bytesPerSec, kMinQueueBytes, std::max(maxBytes, kMinQueueBytes));
    b.sec = std::min(b.sec, b.bytes / bytesPerSec);  // 記憶體裝不下那麼多秒：秒數跟著縮
    return b;
}

// ── 原始畫質的提示：先緩衝多久就能一路看完 ──

constexpr double kAdviceMargin = 0.9;      // 速度打九折
constexpr double kAdviceMinWaitSec = 20.0;  // 要等不到這麼久就不提示（存一下就好，原本的停下來存已經處理）

struct Advice {
    bool show = false;
    bool feasible = false;  // true：存 waitSec 秒就能一路看完；false：記憶體裝不下，存滿（capSec）可以連續播 playSec 秒
    double waitSec = 0.0;
    double neededBufferSec = 0.0;  // 看完需要先存幾秒影片（呼叫端在使用者選等的時候把緩衝上限放寬到這麼多）
    double playSec = 0.0;
};

// remainSec＝到片尾還有幾秒；bufferSec＝已經存了幾秒；rxMbps＝下載速度；needMbps＝影片需要；maxBytes＝存得下的位元組
inline Advice bufferAdvice(double remainSec, double bufferSec, double rxMbps, double needMbps, double maxBytes = kMaxWaitBytes)
{
    Advice a;
    if (!(remainSec > 0.0) || !(rxMbps > 0.0) || !(needMbps > 0.0)) {
        return a;
    }
    const double r = rxMbps * kAdviceMargin;
    if (r >= needMbps) {
        return a;
    }
    // 還要下載 (remain − buffer) × need 個 Mbit，從現在到播完（等 W 秒＋播 remain 秒）都在下載：r × (W + remain)
    const double left = std::max(remainSec - bufferSec, 0.0);
    a.waitSec = std::max(left * needMbps / r - remainSec, 0.0);
    if (a.waitSec < kAdviceMinWaitSec) {
        return a;
    }
    a.show = true;
    a.neededBufferSec = bufferSec + a.waitSec * r / needMbps;
    const double capSec = maxBytes * 8.0 / (needMbps * 1e6 * kByteMargin);
    a.feasible = a.neededBufferSec <= capSec;
    // 存滿 capSec 之後連續播多久：每播一秒少 (1 − r/need) 秒
    a.playSec = a.feasible ? remainSec : std::min(remainSec, capSec / (1.0 - r / needMbps));
    return a;
}

// ── 轉檔的輸出 ──

constexpr int kMinKbps = 600;
constexpr int kMinHeight = 360;

// 依碼率選輸出高度（0＝原高）：每 Mbps 大約配多少像素（HEVC、30 fps 時 1080p 約 4 Mbps），H.264 少三成、AV1 多一成五，
// 幀率越高每張分到的越少
inline int heightFor(int kbps, int srcWidth, int srcHeight, double fps, const std::string& codec)
{
    if (srcWidth <= 0 || srcHeight <= 0 || kbps <= 0) {
        return 0;
    }
    double perMbps = 520000.0;
    if (codec == "h264") {
        perMbps *= 0.7;
    }
    else if (codec == "av1") {
        perMbps *= 1.15;
    }
    const double f = fps > 1.0 ? std::clamp(fps, 24.0, 120.0) : 30.0;
    const double pixels = kbps / 1000.0 * perMbps * 30.0 / f;
    const double scale = std::sqrt(pixels / (static_cast<double>(srcWidth) * srcHeight));
    if (scale >= 1.0) {
        return 0;
    }
    int h = static_cast<int>(srcHeight * scale) / 8 * 8;
    h = std::max(h, std::min(kMinHeight, srcHeight));
    return h >= srcHeight ? 0 : h;
}

// 主機能轉的格式（"hevc,av1,h264"）裡挑一個：硬體解碼最穩的 HEVC 優先（頭盔的 AV1 是軟解），其次 H.264、AV1。都沒有回空
inline std::string pickCodec(const std::string& offered)
{
    auto has = [&offered](const char* c) {
        const std::string want(c);
        size_t start = 0;
        while (start <= offered.size()) {
            size_t end = offered.find(',', start);
            if (end == std::string::npos) {
                end = offered.size();
            }
            std::string item = offered.substr(start, end - start);
            item.erase(0, item.find_first_not_of(" \t"));
            item.erase(item.find_last_not_of(" \t") + 1);
            if (item == want) {
                return true;
            }
            start = end + 1;
        }
        return false;
    };
    for (const char* c : {"hevc", "h264", "av1"}) {
        if (has(c)) {
            return c;
        }
    }
    return std::string();
}

// ── 決策 ──

constexpr double kLowBufferSec = 10.0;        // 主規則：緩衝不到這麼多
constexpr double kFreshMinSec = 3.0;          // 規則 1：至少量這麼久
constexpr double kFreshMinBytes = 2.0 * 1024 * 1024;  // 或這麼多
constexpr double kFreshSpeedRatio = 1.0;
constexpr double kTrendSec = 4.0;             // 規則 2：跟這麼久以前比
constexpr double kTrendDropSec = 0.3;         // 少了這麼多才算在掉（量測有抖動）
constexpr double kDownFactor = 0.8;           // 降到實測速度的八成
constexpr double kStepFactor = 0.75;          // 再降一級：目前碼率的這麼多
constexpr double kUpBufferSec = 60.0;         // 規則 4
constexpr double kUpSpeedRatio = 1.3;
constexpr double kStepUpFactor = 0.7;         // 規則 5：升到實測速度的這麼多（比降的時候保守，換過去要有餘裕把緩衝存回來）
constexpr double kStepUpMinRatio = 1.5;       // 至少是目前碼率的這麼多倍才值得換一次
constexpr double kUpHoldSec = 30.0;           // 條件要連續成立這麼久；升回失敗加倍
constexpr double kUpHoldMaxSec = 600.0;
constexpr double kUpTrialSec = 600.0;         // 升回之後這麼久內又要降＝升回失敗；撐過了等待時間恢復成 kUpHoldSec
constexpr double kEndSkipSec = 15.0;          // 剩不到這麼多不換來源（換一次要先緩衝幾秒，划不來）
constexpr double kFailBackoffSec = 30.0;      // 轉檔開不起來（主機忙）：先等這麼久再試，每次加倍
constexpr double kFailBackoffMaxSec = 600.0;

struct Sample {
    double nowSec = 0.0;
    bool paused = false;
    bool holding = false;          // 播放器停下來存（playerbuffer::Gate）
    double bufferSec = 0.0;        // 目前來源領先播放位置幾秒
    bool queueFull = false;        // 緩衝已經到上限（再多也存不下）或讀到片尾
    double rxMbps = -1.0;          // 最近的下載速度；負的＝還量不出來
    double recentMbps = -1.0;      // 同上，只看最近 3 秒（playerbuffer::kRxShortSec）；負的＝還量不出來
    double freshMbps = -1.0;       // 從開始（跳轉、換來源）到現在的平均下載速度；負的＝還量不出來
    double freshSec = 0.0;         // 平均速度量了多久（真的在讀的時間）
    double freshBytes = 0.0;
    double originalMbps = 0.0;     // 原檔需要的速率（0＝不知道）
    double remainSec = 0.0;        // 到片尾還有幾秒（0＝不知道）
};

// §MEDIA-UP-PROOF：升回原檔到了交接點，新的一條在背景實際載入的速度夠不夠。緩衝滿了之後播放器只偶爾讀一小口，
// 讀到的是系統早就收好的資料，規則 4 看到的 rxMbps 會高得離譜（實測 89，線路其實約 25）；這裡量的才是真的。
// 門檻跟規則 1 一樣：不夠的話換過去也會馬上又降，還丟掉手上一大段緩衝。沒量夠久、或新的已經存滿就不擋
inline bool upTooSlow(double freshMbps, double freshSec, double freshBytes, bool queueFull, double needMbps)
{
    if (queueFull || !(needMbps > 0.0) || !(freshMbps >= 0.0)) {
        return false;
    }
    if (freshSec < kFreshMinSec && freshBytes < kFreshMinBytes) {
        return false;
    }
    return freshMbps < needMbps * kFreshSpeedRatio;
}

// §MEDIA-DOWN-RECENT：要降的時候，用哪個速度算降到多少。選太高的代價是多停好幾秒、再降一次；選太低會由規則 5 升回來，所以往低的取。
//   - 線路剛變慢：speed（6 秒或更久的平均）還混著之前的快速度（實測估 30、實際 5.8）→ 最近 3 秒比較低就用它；
//     但不低於 speed 的兩成，免得斷線兩三秒就掉到最低畫質。
//   - 剛開始量不到 3 秒：大半是開檔時系統已經收好的資料，實測每次都高估 1.5～2.5 倍 → 打五折。
constexpr double kRecentFloor = 0.2;
constexpr double kShortMeasureFactor = 0.5;

inline double downSpeed(double speedMbps, double recentMbps, double freshSec)
{
    double v = speedMbps;
    if (recentMbps >= 0.0) {
        v = std::min(v, std::max(recentMbps, speedMbps * kRecentFloor));
    }
    return freshSec < kFreshMinSec ? v * kShortMeasureFactor : v;
}

enum class Action { Stay, Down, Up };

enum class Reason {
    None,
    StartTooSlow,    // 規則 1
    LowAndFalling,   // 主規則＋規則 2
    Stalled,         // 已經停下來存，而且速度不夠（規則 2 的極端情形：緩衝在存、不是自己回升）
    FastAgain,       // 規則 4
    StepUp,          // 規則 5：回不了原檔，但線路撐得住更高的轉檔碼率
};

inline const char* reasonName(Reason r)
{
    switch (r) {
    case Reason::None: return "none";
    case Reason::StartTooSlow: return "start-too-slow";
    case Reason::LowAndFalling: return "low-and-falling";
    case Reason::Stalled: return "stalled-too-slow";
    case Reason::FastAgain: return "fast-again";
    case Reason::StepUp: return "step-up";
    }
    return "?";
}

struct Decision {
    Action action = Action::Stay;
    int kbps = 0;            // Down：轉檔的碼率；Up：0（原檔）或更高的轉檔碼率（規則 5）
    Reason reason = Reason::None;
    double needMbps = 0.0;   // 目前來源需要的速率（log 用）
};

class Controller
{
public:
    void reset(Mode mode, bool transcodeOk)
    {
        *this = Controller();
        m_Mode = mode;
        m_TranscodeOk = transcodeOk;
    }
    void setTranscodeOk(bool ok) { m_TranscodeOk = ok; }
    bool transcodeOk() const { return m_TranscodeOk; }
    Mode mode() const { return m_Mode; }
    int activeKbps() const { return m_ActiveKbps; }  // 0＝原檔
    double upHoldSec() const { return m_UpHoldSec; }

    // 開始播、跳轉、換了來源之後：緩衝本來就是空的（規則 1 的期間）
    void restart(double nowSec)
    {
        m_Fresh = true;
        m_History.clear();
        m_UpOkSince = -1.0;
        m_StepOkSince = -1.0;
        m_FillMbps = -1.0;
        m_SeenFull = false;
        m_RestartSec = nowSec;
    }

    // 呼叫端照決定換好來源（或換不成）之後告訴我。kbps＝0 是原檔
    void switched(double nowSec, int kbps)
    {
        const int before = m_ActiveKbps;
        m_ActiveKbps = kbps;
        if (before > 0 && (kbps == 0 || kbps > before)) {
            m_UpAtSec = nowSec;  // 升回原檔或往上一級：開始試用期
        }
        restart(nowSec);
    }
    // 不是照決定換的（轉檔中跳轉重開、轉檔串流斷了退回原檔）：只更新目前的來源，不算升回
    void forced(double nowSec, int kbps)
    {
        m_ActiveKbps = kbps;
        restart(nowSec);
    }
    // §MEDIA-UP-PROOF：升回原檔到交接點時發現線路其實不夠，沒換過去。同升回失敗：下次要等更久；降畫質不受影響
    // measuredMbps＝這次實際量到的速度，規則 5 接著用
    void upRejected(double measuredMbps)
    {
        m_UpHoldSec = std::min(m_UpHoldSec * 2.0, kUpHoldMaxSec);
        m_UpOkSince = -1.0;
        m_StepOkSince = -1.0;
        m_FillMbps = measuredMbps;
        m_SeenFull = true;
        m_History.clear();
    }
    // 轉檔開不起來（主機忙、逾時）：一段時間內不再試，每次加倍
    void switchFailed(double nowSec)
    {
        m_FailBackoffSec = m_FailBackoffSec > 0.0 ? std::min(m_FailBackoffSec * 2.0, kFailBackoffMaxSec) : kFailBackoffSec;
        m_RetryAtSec = nowSec + m_FailBackoffSec;
        m_History.clear();
    }

    Decision step(const Sample& s)
    {
        Decision d;
        d.needMbps = m_ActiveKbps > 0 ? m_ActiveKbps / 1000.0 : s.originalMbps;
        const double need = d.needMbps;
        if (m_Mode != Mode::Auto || !m_TranscodeOk) {
            return d;
        }
        if (s.paused) {
            // 暫停中緩衝只會長，看不出連線夠不夠；回來之後重新看趨勢
            m_History.clear();
            m_UpOkSince = -1.0;
            m_StepOkSince = -1.0;
            noteFill(s);
            return d;
        }
        noteFill(s);
        // 撐過試用期：升回算成功，下次的等待時間恢復
        if (m_UpAtSec >= 0.0 && s.nowSec - m_UpAtSec >= kUpTrialSec) {
            m_UpAtSec = -1.0;
            m_UpHoldSec = kUpHoldSec;
        }
        m_History.push_back({s.nowSec, s.bufferSec});
        while (m_History.size() > 2 && m_History[1].t <= s.nowSec - kTrendSec) {
            m_History.pop_front();
        }
        if (m_Fresh && s.bufferSec >= kLowBufferSec) {
            m_Fresh = false;  // 存到 10 秒了：之後照主規則
        }
        if (s.nowSec < m_RetryAtSec) {
            return d;
        }

        // ── 往下 ──
        // 規則 3：剩下的看得完就不降（剩很短時也不換：換一次要先緩衝幾秒）。
        // §MEDIA-CHUNK-EOF：queueFull（佇列已滿或已讀到片尾）時不再觸發降畫質（包含 StartTooSlow：讀到片尾後 Gate 的 aheadSec 會是 0）
        const bool nearEnd = s.remainSec > 0.0 && s.remainSec <= kEndSkipSec;
        const bool allBuffered = s.queueFull && s.remainSec > 0.0 && s.bufferSec + 0.5 >= s.remainSec;
        const bool canFinish = allBuffered ||
                               (s.remainSec > 0.0 && need > 0.0 &&
                                s.bufferSec + std::max(s.rxMbps, 0.0) * kAdviceMargin / need * s.remainSec >= s.remainSec);
        if (need > 0.0 && !nearEnd && !canFinish && !s.queueFull) {
            Reason why = Reason::None;
            double speed = -1.0;
            const bool measured = s.freshSec >= kFreshMinSec || s.freshBytes >= kFreshMinBytes;
            if (m_Fresh && measured && s.freshMbps >= 0.0 && s.freshMbps < need * kFreshSpeedRatio) {
                // 規則 1：緩衝本來就空，看這段時間的平均下載速度
                why = Reason::StartTooSlow;
                speed = s.freshMbps;
            }
            else if (s.holding && s.rxMbps >= 0.0 && s.rxMbps < need && measured) {
                // 已經停下來存：緩衝在長是因為停著，不是自己回升（平均速度還夠、最近的不夠）
                why = Reason::Stalled;
                speed = s.rxMbps;
            }
            else if (s.bufferSec < kLowBufferSec && falling()) {
                // 主規則＋規則 2：不到 10 秒而且在掉
                why = Reason::LowAndFalling;
                speed = s.rxMbps >= 0.0 ? s.rxMbps : s.freshMbps;
            }
            if (why != Reason::None && speed >= 0.0) {
                int kbps = static_cast<int>(downSpeed(speed, s.recentMbps, s.freshSec) * kDownFactor * 1000.0);
                if (m_ActiveKbps > 0) {
                    kbps = std::min(kbps, static_cast<int>(m_ActiveKbps * kStepFactor));  // 再降一級
                }
                else if (s.originalMbps > 0.0) {
                    kbps = std::min(kbps, static_cast<int>(s.originalMbps * kDownFactor * 1000.0));  // 一定要比原檔低
                }
                kbps = std::max(kbps, kMinKbps);
                if (m_ActiveKbps == 0 || kbps < m_ActiveKbps) {
                    if (m_UpAtSec >= 0.0) {
                        // 規則 4 的後半：升回之後又要降＝升回失敗，下次等更久
                        m_UpHoldSec = std::min(m_UpHoldSec * 2.0, kUpHoldMaxSec);
                        m_UpAtSec = -1.0;
                    }
                    d.action = Action::Down;
                    d.kbps = kbps;
                    d.reason = why;
                    return d;
                }
            }
        }

        // ── 往上（規則 5）──
        // §MEDIA-STEP-UP：開頭線路很差時會降到 360p；之後線路好一點、但還不夠播原檔時，以前會整場停在 360p。
        // 只看緩衝還沒滿時量到的速度（m_FillMbps）。先於規則 4：滿了之後規則 4 看到的 rxMbps 不可信，會白試一次原檔
        if (m_ActiveKbps > 0 && s.originalMbps > 0.0 && m_FillMbps >= 0.0 && m_FillMbps < s.originalMbps) {
            const int kbps = static_cast<int>(std::min(m_FillMbps * kStepUpFactor, s.originalMbps * kDownFactor) * 1000.0);
            if (allBuffered || nearEnd || s.bufferSec <= kUpBufferSec || kbps < m_ActiveKbps * kStepUpMinRatio) {
                m_StepOkSince = -1.0;
            }
            else {
                if (m_StepOkSince < 0.0) {
                    m_StepOkSince = s.nowSec;
                }
                else if (s.nowSec - m_StepOkSince >= m_UpHoldSec) {
                    d.action = Action::Up;
                    d.kbps = kbps;
                    d.reason = Reason::StepUp;
                }
                return d;  // 等著往上一級的期間不試原檔
            }
        }
        // ── 往上（規則 4）──
        // §MEDIA-CHUNK-EOF：剩餘片長都已在緩衝裡（allBuffered）代表已經收完、沒在量新網速，不升回原檔
        if (m_ActiveKbps > 0 && s.originalMbps > 0.0) {
            const bool ok = !allBuffered && s.bufferSec > kUpBufferSec && s.rxMbps >= s.originalMbps * kUpSpeedRatio;
            if (!ok) {
                m_UpOkSince = -1.0;
            }
            else if (m_UpOkSince < 0.0) {
                m_UpOkSince = s.nowSec;
            }
            else if (s.nowSec - m_UpOkSince >= m_UpHoldSec) {
                d.action = Action::Up;
                d.reason = Reason::FastAgain;
                return d;
            }
        }
        return d;
    }

private:
    struct Point {
        double t;
        double buffer;
    };
    // 從空的存到第一次滿為止，讀取沒有被緩衝上限拖住，這段的平均才是線路真的速度
    void noteFill(const Sample& s)
    {
        if (m_SeenFull) {
            return;
        }
        if (s.queueFull) {
            m_SeenFull = true;
        }
        else if (s.freshMbps >= 0.0 && (s.freshSec >= kFreshMinSec || s.freshBytes >= kFreshMinBytes)) {
            m_FillMbps = s.freshMbps;
        }
    }
    bool falling() const
    {
        if (m_History.size() < 2 || m_History.back().t - m_History.front().t < kTrendSec * 0.75) {
            return false;
        }
        return m_History.back().buffer < m_History.front().buffer - kTrendDropSec;
    }

    Mode m_Mode = Mode::Auto;
    bool m_TranscodeOk = false;
    int m_ActiveKbps = 0;
    bool m_Fresh = true;
    double m_RestartSec = 0.0;
    std::deque<Point> m_History;
    double m_UpOkSince = -1.0;
    double m_UpHoldSec = kUpHoldSec;
    double m_UpAtSec = -1.0;
    double m_StepOkSince = -1.0;
    double m_FillMbps = -1.0;  // 緩衝沒滿時量到的平均速度；負的＝還不知道
    bool m_SeenFull = false;
    double m_RetryAtSec = -1.0;
    double m_FailBackoffSec = 0.0;
};

// §MEDIA-PAUSE-REOPEN（2026-12-23）：暫停很久時緩衝存滿、不再讀，主機約 120 秒後會收掉那條轉檔串流。續播把緩衝播完才會發現斷了，
// 這不是線路或轉檔有問題：要用原來的畫質接回，換回原檔的話慢的線路會先卡一次才又降下來。
// 只在暫停過這麼久之後的第一次斷線算數；重開或換過來源就重新計算（reset）。
constexpr double kIdlePauseSec = 60.0;

// §MEDIA-BREAK-SEAMLESS（2026-12-25）：轉檔串流斷了，已經存好的那一段還能播。原本一發現就整份丟掉重開，暫停 5 分鐘後續播時
// 手上有 100 秒也會停約 1.2 秒；現在先播存好的，剩 kBreakSwitchSec 秒時在背景開新的，播到存好的尾端再接過去。
constexpr double kBreakSwitchSec = 15.0;  // 太早接＝丟掉已經傳過來的；太晚接＝線路慢時來不及準備
constexpr double kBreakMinSec = 4.0;      // 剩不到這麼多就來不及在背景準備，直接重開
constexpr double kBreakRetrySec = 5.0;    // 背景開失敗，隔這麼久再試（主機沒回應時不要一直連）

enum class BreakStep
{
    PlayBuffer,  // 先播存好的，還不用動
    Switch,      // 在背景開新的，播到存好的尾端再接
    Reopen,      // 沒有東西可播，或不是連線的問題（解碼器停了）：關掉重開
};

inline BreakStep onBreak(bool connectionLost, bool paused, double aheadSec, double sinceTrySec)
{
    if (!connectionLost || aheadSec < kBreakMinSec) {
        return BreakStep::Reopen;
    }
    // 暫停中不接：交接點永遠播不到，新的那條放著又會被主機收掉
    if (paused || aheadSec > kBreakSwitchSec || (sinceTrySec >= 0.0 && sinceTrySec < kBreakRetrySec)) {
        return BreakStep::PlayBuffer;
    }
    return BreakStep::Switch;
}

class IdlePause
{
public:
    void sample(bool paused, double nowSec)
    {
        if (!paused) {
            m_SinceSec = -1.0;
            return;
        }
        if (m_SinceSec < 0.0) {
            m_SinceSec = nowSec;
        }
        if (nowSec - m_SinceSec >= kIdlePauseSec) {
            m_Long = true;
        }
    }
    bool longPaused() const { return m_Long; }
    void reset(double nowSec)
    {
        m_Long = false;
        if (m_SinceSec >= 0.0) {
            m_SinceSec = nowSec;
        }
    }

private:
    double m_SinceSec = -1.0;
    bool m_Long = false;
};

}  // namespace playerquality
