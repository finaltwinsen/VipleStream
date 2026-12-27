// VipleStream §FRUC-SESSION：平面串流「補幀」一場之內的狀態機。純邏輯，不依賴 Qt／SDL。
// 單元測試在 moonlight-qt/tests/fruc_session；Android 的 FrucSession.java 照同一張表。
//
// 補不了的時候請主機改送完整幀率、直接顯示真實畫面。hostRatio 是請主機送「畫面幀率 ÷ N」：1＝完整、2＝1/2、3＝1/3。
//
// | 狀態        | 補幀 | hostRatio        | 離開條件 |
// |-------------|------|------------------|----------|
// | NotPlanned  | 否   | 1（呼叫端不要送） | 不離開 |
// | Waiting     | 是   | playRatio        | hostOff → StoppedFull(HostBusy)；gotVector → Running；等太久 → StoppedFull(NoVectors) |
// | Running     | 是   | playRatio        | hostOff → StoppedFull(HostBusy)；連續兩個壞窗，最後一窗是 RenderSlow → Observing，其他 → StoppedFull(該原因) |
// | Observing   | 否   | 進來時的 playRatio | 下一窗仍是 RenderSlow → StoppedHalf(CannotKeepUp)；否則 → StoppedFull(RenderSlow) |
// | StoppedFull | 否   | 1                | 連續兩窗 RenderSlow → StoppedHalf(CannotKeepUp) |
// | StoppedHalf | 否   | 從 Observing 來＝那時的倍率；從 StoppedFull 來＝2 | 不離開 |
// | UserPaused  | 否   | 1；從 StoppedHalf 暫停的維持原倍率 | 使用者恢復：沒有永久原因 → Resuming；有 → 回到停補 |
// | Resuming    | 否   | playRatio        | hostOff → StoppedFull(HostBusy)；連續 3 張有向量而且間隔變長 → Running；等太久 → StoppedFull(NoVectors) |
//
//   - 使用者暫停：NotPlanned 以外的任何狀態 → UserPaused（看「現在是不是暫停」，不看變化；開場就暫停也算）。
//   - 恢復的那一步不看 hostOff 與向量：那是暫停前留下的舊資料。呼叫端看到進入 Resuming 就要把它們清掉。
//   - 永久原因（stop(…, true) 或 resourcesOk＝false）：這一場不再補。已經停補或使用者暫停中只記下來，狀態不變。
//   - 「等太久」：滿 2,000 ms 且至少 10 張，或滿 2,500 ms。從第一次 step() 起算，不是從 begin()——談成到第一張畫面中間
//     還要連線與建解碼器。兩次呼叫之間最多算 500 ms：網路斷掉或解碼器重建時沒有畫面，那段時間不算主機沒送。
//   - 時間倒退當成沒有前進。
//   - 窗：windowId 變了才看 windowBad；第一次 step() 只記下編號。換狀態或 hostRatio 變了，壞窗計數歸零；呼叫端要同時
//     把窗從頭算起，不然舊幀率的樣本會混進新的窗。
//   - 停補後不自動恢復（hostOff 消失也一樣），使用者關掉再開才重試。
//   - notify 只在進入 StoppedFull／StoppedHalf 的那一步給；同一場同一個原因只給一次。
#pragma once

#include <cstdint>

namespace FrucSession {

enum class Reason : int {
    NoReason = 0,  // 不叫 None：X11 的標頭把 None 定義成巨集（Qt、SDL_syswm 會帶進來），引入順序一變 Linux 就編不過
    UserPaused,
    // 開場前
    HostUnsupported,
    HostTooOld,
    Yuv444,
    PyroWave,
    HeadsetDesktop,
    HostDisplaySlow,   // 頭盔面板夠快，是主機螢幕的更新率連一半都不到
    ClientPlatform,
    // /launch 的回覆
    HostRefused,
    // 渲染器
    RendererCannot,
    InitFailed,
    // 串流中
    NoVectors,
    VectorsMissing,
    HostBusy,
    WarpTooSlow,
    RenderSlow,    // 顯示跟不上，停補改收完整幀率
    CannotKeepUp,  // 停補後還是跟不上，留在半幀直接顯示（跟 RenderSlow 要顯示的字不同，所以分開）
};

enum class State : int {
    NotPlanned = 0,
    Waiting,
    Running,
    Observing,
    StoppedFull,
    StoppedHalf,
    UserPaused,
    Resuming,
};

// 開場前就看得出來能不能補。主機答不答應要等 /launch 的回覆
struct LaunchFacts {
    bool platformCan = true;         // 這個平台有補幀後端
    bool headsetDesktop = false;     // 畫面顯示在頭盔裡的虛擬螢幕（那條路要 headsetCan 才會補）
    bool headsetCan = false;         // 頭盔虛擬螢幕那條路會補（§FLAT-SYNTH）
    bool vipleHost = false;
    bool hostChangesRate = false;    // 主機能在串流中改幀率（HostOutdated::canChangeRateMidStream）
    bool hostOffersVectors = false;  // 主機的能力位元 VIPLE_VR_SERVER_CAP_FLAT_FRUC_SRV
    bool yuv444 = false;             // 4:4:4 開著，而且主機編得出來
};

// 這一場補不了的原因，第一個成立的算；NoReason＝可以打算補。要在幀率送給主機之前問：補不了就直接要完整幀率。
// 版本先於能力位元：太舊的主機更新就能用，講「不支援」會讓人以為沒救
inline Reason launchBlocker(const LaunchFacts& f)
{
    if (!f.platformCan) {
        return Reason::ClientPlatform;
    }
    if (f.headsetDesktop && !f.headsetCan) {
        return Reason::HeadsetDesktop;
    }
    if (f.vipleHost && !f.hostChangesRate) {
        return Reason::HostTooOld;
    }
    if (!f.hostOffersVectors) {
        return Reason::HostUnsupported;
    }
    return f.yuv444 ? Reason::Yuv444 : Reason::NoReason;
}

// log 用
inline const char* reasonCode(Reason r)
{
    switch (r) {
    case Reason::NoReason:        return "none";
    case Reason::UserPaused:      return "user_paused";
    case Reason::HostUnsupported: return "host_unsupported";
    case Reason::HostTooOld:      return "host_too_old";
    case Reason::Yuv444:          return "yuv444";
    case Reason::PyroWave:        return "pyrowave";
    case Reason::HeadsetDesktop:  return "headset_desktop";
    case Reason::HostDisplaySlow: return "host_display_slow";
    case Reason::ClientPlatform:  return "client_platform";
    case Reason::HostRefused:     return "host_refused";
    case Reason::RendererCannot:  return "renderer_cannot";
    case Reason::InitFailed:      return "init_failed";
    case Reason::NoVectors:       return "no_vectors";
    case Reason::VectorsMissing:  return "vectors_missing";
    case Reason::HostBusy:        return "host_busy";
    case Reason::WarpTooSlow:     return "warp_too_slow";
    case Reason::RenderSlow:      return "render_slow";
    case Reason::CannotKeepUp:    return "cannot_keep_up";
    }
    return "?";
}

inline const char* stateCode(State s)
{
    switch (s) {
    case State::NotPlanned:  return "not_planned";
    case State::Waiting:     return "waiting";
    case State::Running:     return "running";
    case State::Observing:   return "observing";
    case State::StoppedFull: return "stopped_full";
    case State::StoppedHalf: return "stopped_half";
    case State::UserPaused:  return "user_paused";
    case State::Resuming:    return "resuming";
    }
    return "?";
}

constexpr int64_t kWaitMs = 2000;        // 等向量：滿這麼久，而且
constexpr int kWaitMinFrames = 10;       //   至少看過這麼多張
constexpr int64_t kWaitMaxMs = 2500;     //   或滿這麼久（張數很少時）
constexpr int64_t kMaxStepMs = 500;      // 兩次 step() 之間最多算這麼久
constexpr int kBadWindows = 2;           // 連續幾個壞窗才停
constexpr int kResumeFrames = 3;         // 恢復：連續幾張合格才開始補
constexpr double kResumeGapFrac = 0.75;  // 恢復：間隔至少是新幀率的幾成（完整→1/2 時舊的是 0.5，完整→1/3 是 0.33，1/2→1/3 是 0.67）

struct Input {
    int64_t nowMs = 0;
    bool userPaused = false;
    bool resourcesOk = true;
    bool hostOff = false;               // 主機說它太忙、停算向量
    bool gotVector = false;             // 最近一張畫面拿到可用的向量（主機停用或重置的那種不算）
    double realGapMs = 0;               // 最近兩張真實畫面的間隔；0＝不知道
    double expectedGapMs = 0;           // 目前請主機送的幀率換算的間隔
    int windowId = 0;                   // 10 秒窗的編號；變了才看 windowBad
    Reason windowBad = Reason::NoReason;    // 剛結束的那一窗超標的原因
    int playRatio = 2;                  // 渲染器目前要補的倍率（三倍降級後是 2）
};

struct Output {
    bool interpolate = false;
    int hostRatio = 2;
    bool changed = false;               // 狀態變了
    Reason notify = Reason::NoReason;       // 這一步要提示使用者的原因
};

class Machine {
public:
    // 每一場開始時呼叫一次；negotiated＝主機答應送向量
    void begin(bool negotiated)
    {
        *this = Machine();
        if (negotiated) {
            m_State = State::Waiting;
        }
    }

    // 渲染器不會補、補幀資源建不起來時用（permanent＝這一場不再試）。使用者暫停中的非永久原因會丟掉：恢復後重新判斷
    Output stop(Reason why, bool permanent)
    {
        const State prev = m_State;
        if (why != Reason::NoReason && m_State != State::NotPlanned) {
            if (permanent) {
                setPermanent(why);
            }
            if (m_State != State::UserPaused && !stopped()) {
                enterStopped(State::StoppedFull, why);
            }
        }
        return finish(prev);
    }

    // 每張真實畫面呼叫一次
    Output step(const Input& in)
    {
        const State prev = m_State;
        if (m_State == State::NotPlanned) {
            return finish(prev);
        }
        const int64_t dt = advance(in.nowMs);
        const bool windowClosed = takeWindow(in.windowId);
        m_PlayRatio = in.playRatio >= 3 ? 3 : 2;

        if (!in.resourcesOk) {
            setPermanent(Reason::InitFailed);
        }
        if (in.userPaused) {
            if (m_State != State::UserPaused) {
                m_PausedFromHalf = m_State == State::StoppedHalf;
                m_State = State::UserPaused;
            }
            return finish(prev);
        }
        if (m_State == State::UserPaused) {
            resume();
            return finish(prev);
        }
        if (!in.resourcesOk && !stopped()) {
            enterStopped(State::StoppedFull, m_Permanent);
            return finish(prev);
        }

        switch (m_State) {
        case State::Waiting:
            if (in.hostOff) {
                enterStopped(State::StoppedFull, Reason::HostBusy);
            }
            else if (in.gotVector) {
                m_State = State::Running;
            }
            else if (waitedTooLong(dt)) {
                enterStopped(State::StoppedFull, Reason::NoVectors);
            }
            break;

        case State::Running:
            if (in.hostOff) {
                enterStopped(State::StoppedFull, Reason::HostBusy);
            }
            else if (windowClosed) {
                m_BadCount = in.windowBad != Reason::NoReason ? m_BadCount + 1 : 0;
                if (m_BadCount >= kBadWindows) {
                    if (in.windowBad == Reason::RenderSlow) {
                        // 補幀拖累，還是解碼、顯示本來就跟不上？先停補、維持幀率看一窗
                        m_HalfRatio = m_PlayRatio;
                        m_State = State::Observing;
                    }
                    else {
                        enterStopped(State::StoppedFull, in.windowBad);
                    }
                }
            }
            break;

        case State::Observing:
            if (windowClosed) {
                if (in.windowBad == Reason::RenderSlow) {
                    enterStopped(State::StoppedHalf, Reason::CannotKeepUp);
                }
                else {
                    enterStopped(State::StoppedFull, Reason::RenderSlow);
                }
            }
            break;

        case State::StoppedFull:
            if (windowClosed) {
                m_BadCount = in.windowBad == Reason::RenderSlow ? m_BadCount + 1 : 0;
                if (m_BadCount >= kBadWindows) {
                    m_HalfRatio = 2;
                    enterStopped(State::StoppedHalf, Reason::CannotKeepUp);
                }
            }
            break;

        case State::Resuming: {
            if (in.hostOff) {
                enterStopped(State::StoppedFull, Reason::HostBusy);
                break;
            }
            // 舊主機改回半幀之前也附向量，太早補會有一小段張數加倍，所以要等間隔真的變長
            const bool good = in.gotVector &&
                              (in.expectedGapMs <= 0 || in.realGapMs >= in.expectedGapMs * kResumeGapFrac);
            m_GoodFrames = good ? m_GoodFrames + 1 : 0;
            if (m_GoodFrames >= kResumeFrames) {
                m_State = State::Running;
            }
            else if (waitedTooLong(dt)) {
                enterStopped(State::StoppedFull, Reason::NoVectors);
            }
            break;
        }

        case State::StoppedHalf:
        case State::UserPaused:
        case State::NotPlanned:
            break;
        }
        return finish(prev);
    }

    State state() const { return m_State; }

    // 為什麼沒有在補；補幀中與等待中是 NoReason
    Reason reason() const
    {
        switch (m_State) {
        case State::UserPaused: return Reason::UserPaused;
        case State::Observing:  return Reason::RenderSlow;
        case State::StoppedFull:
        case State::StoppedHalf: return m_StopReason;
        default: return Reason::NoReason;
        }
    }

private:
    bool stopped() const { return m_State == State::StoppedFull || m_State == State::StoppedHalf; }

    void setPermanent(Reason why)
    {
        if (m_Permanent == Reason::NoReason) {
            m_Permanent = why;
        }
    }

    void enterStopped(State to, Reason why)
    {
        m_State = to;
        m_StopReason = why;
        const uint32_t bit = 1u << static_cast<int>(why);
        if (!(m_Notified & bit)) {
            m_Notified |= bit;
            m_PendingNotify = why;
        }
    }

    void resume()
    {
        if (m_Permanent == Reason::NoReason) {
            m_State = State::Resuming;
        }
        else if (m_PausedFromHalf) {
            m_State = State::StoppedHalf;  // 還是不能補，而且已經知道完整幀率跟不上：原因與幀率都照舊
        }
        else {
            enterStopped(State::StoppedFull, m_Permanent);
        }
    }

    int64_t advance(int64_t nowMs)
    {
        int64_t dt = m_HaveTime ? nowMs - m_LastMs : 0;
        m_HaveTime = true;
        m_LastMs = nowMs;
        if (dt < 0) {
            dt = 0;
        }
        return dt > kMaxStepMs ? kMaxStepMs : dt;
    }

    bool takeWindow(int id)
    {
        const bool closed = m_HaveWindow && id != m_WindowId;
        m_HaveWindow = true;
        m_WindowId = id;
        return closed;
    }

    bool waitedTooLong(int64_t dt)
    {
        m_WaitedMs += dt;
        m_WaitedFrames++;
        return m_WaitedMs >= kWaitMaxMs || (m_WaitedMs >= kWaitMs && m_WaitedFrames >= kWaitMinFrames);
    }

    int hostRatio() const
    {
        switch (m_State) {
        case State::Waiting:
        case State::Running:
        case State::Resuming:    return m_PlayRatio;
        case State::Observing:
        case State::StoppedHalf: return m_HalfRatio;
        case State::UserPaused:  return m_PausedFromHalf ? m_HalfRatio : 1;
        case State::StoppedFull:
        case State::NotPlanned:  break;
        }
        return 1;
    }

    Output finish(State prev)
    {
        Output out;
        out.interpolate = m_State == State::Waiting || m_State == State::Running;
        out.hostRatio = hostRatio();
        out.changed = m_State != prev;
        out.notify = m_PendingNotify;
        m_PendingNotify = Reason::NoReason;
        if (out.changed) {
            m_WaitedMs = 0;
            m_WaitedFrames = 0;
            m_GoodFrames = 0;
        }
        if (out.changed || out.hostRatio != m_LastHostRatio) {
            m_BadCount = 0;
        }
        m_LastHostRatio = out.hostRatio;
        return out;
    }

    State m_State = State::NotPlanned;
    Reason m_StopReason = Reason::NoReason;
    Reason m_Permanent = Reason::NoReason;
    Reason m_PendingNotify = Reason::NoReason;
    uint32_t m_Notified = 0;            // 這一場提示過的原因
    int m_PlayRatio = 2;
    int m_HalfRatio = 2;                // Observing／StoppedHalf 時主機的倍率
    int m_LastHostRatio = 0;
    bool m_PausedFromHalf = false;
    bool m_HaveTime = false;
    int64_t m_LastMs = 0;
    int64_t m_WaitedMs = 0;
    int m_WaitedFrames = 0;
    int m_GoodFrames = 0;
    bool m_HaveWindow = false;
    int m_WindowId = 0;
    int m_BadCount = 0;
};

// 一個 10 秒窗量到的東西
struct WindowFacts {
    int shown = 0;            // 畫出來的真實畫面張數
    int received = 0;         // 解碼器取走的張數
    int arrived = 0;          // 網路端到達的張數。解碼吃不下時會比 received 多：來不及取的還堆在佇列裡
    int withVectors = 0;      // 其中帶向量的
    int interpolated = 0;     // 補過的張數（用向量或退回平均）
    bool sourceSlow = false;  // 收到的本來就慢（內容、主機或網路），不是本機
    double gapP95Ms = 0;      // 真實畫面間隔
    double expectedGapMs = 0;
    double warpP95Ms = 0;     // 每張真實畫面的補幀時間
    double warpBudgetFrac = 0.6;
};

// 這一窗超標的原因；目前狀態用不到的判斷不做。
// 直接顯示時看「畫出來的不到到達的九成」，不看間隔：螢幕更新率不是幀率的整數倍時（120 fps 在 144 Hz 上），每幾張就有
// 一張多等一格，間隔的 p95 是目標的 1.67 倍，但一張都沒有少；反過來，解碼吃不下時間隔只長一兩成，佇列卻一直堆。
// 補幀中看間隔，跟以前一樣。
inline Reason judgeWindow(State state, const WindowFacts& w)
{
    const bool direct = state == State::Observing || state == State::StoppedFull;
    if (state != State::Running && !direct) {
        return Reason::NoReason;
    }
    const int arrived = w.arrived > w.received ? w.arrived : w.received;
    if (w.shown >= 30 && !w.sourceSlow &&
            (direct ? w.shown * 10 < arrived * 9 : w.gapP95Ms > w.expectedGapMs * 1.5)) {
        return Reason::RenderSlow;
    }
    if (direct) {
        return Reason::NoReason;
    }
    if (w.interpolated >= 30 && w.warpP95Ms > w.expectedGapMs * w.warpBudgetFrac) {
        return Reason::WarpTooSlow;
    }
    if (w.received >= 100 && w.withVectors * 10 < w.received * 6) {
        return Reason::VectorsMissing;
    }
    return Reason::NoReason;
}

// 請主機改送完整幀率的訊息只送一次，控制連線剛好在重連時會丟掉：狀態已經是「收完整幀率」，主機還在送一半，又沒有補幀。
// 看實際收到的張數，連續 3 秒不到七成就再請一次，最多 3 次。畫面本來就更新得慢時會多請，主機收到同一個幀率不做事。
class FullRateWatch {
public:
    // 每秒一次。回傳 true＝再請主機送 hostFps
    bool step(State state, int hostFps, int received)
    {
        const int target = state == State::StoppedFull || state == State::UserPaused ? hostFps : 0;
        if (target != m_Target) {
            m_Target = target;
            m_LowSecs = m_Asked = 0;
            return false;  // 這一秒還混著改之前的張數
        }
        if (target <= 0 || m_Asked >= kMaxAsks) {
            return false;
        }
        m_LowSecs = received * 10 < target * 7 ? m_LowSecs + 1 : 0;
        if (m_LowSecs < kLowSecs) {
            return false;
        }
        m_LowSecs = 0;
        ++m_Asked;
        return true;
    }

    int asked() const { return m_Asked; }

    static constexpr int kLowSecs = 3;
    static constexpr int kMaxAsks = 3;

private:
    int m_Target = 0;
    int m_LowSecs = 0;
    int m_Asked = 0;
};

} // namespace FrucSession
