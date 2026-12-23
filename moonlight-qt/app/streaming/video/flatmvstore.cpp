// VipleStream §FLAT-FRUC-SRV：見 flatmvstore.h
#include "flatmvstore.h"
#include "flatmvwire.h"
#include "../frucsrvtriple.h"  // §FRUC-3X-HOSTFPS

#include <SDL.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>

namespace FlatMv {

namespace {
std::atomic<bool> g_Expected{false};
std::atomic<bool> g_RequestedUnavailable{false};
std::atomic<int> g_UnavailableReason{static_cast<int>(UnavailableReason::None)};
std::atomic<int> g_Codec{-1};
std::atomic<uint32_t> g_FrucGpuUsX100{0};
std::atomic<int> g_EffectiveRatio{2};
std::atomic<uint32_t> g_LastKbps{0};
std::atomic<uint64_t> g_LastVectorMs{0};
Stats g_Stats;

// §FLAT-FRUC-SRV-AUTO：自動停用狀態（主機端由 status_t 帶過來、client 端由量到的訊號判斷）
std::atomic<bool> g_HostAutoOff{false};
std::atomic<int> g_HostReason{0};
std::atomic<uint64_t> g_HostOffAtMs{0};
std::atomic<bool> g_ClientAutoOff{false};
// §FLAT-FRUC-SRV-AUTO-WHY（12-03）：client 端停用的原因。舊版一律標 client_overload，
// 但匿名 log（FMJH8Q）裡觸發的是「出幀間隔 p95 52 ms／目標 33 ms」，而補幀 GPU 只用了
// 1.77 ms／預算 16.5 ms，收到的幀率本來就只有約 22 fps＝主機（或網路）送得慢，不是本機。
// 依量到的訊號分開：
// §FRUC-SRV-AUTO-SPLIT（2026-12-23，client 端比照主機端 fruc_srv_auto_off.h）：「收到的幀本來就慢」只記錄、不停用。
// 畫面內容就只有 20～24 fps、或網路送得慢時，改用一般補幀不會讓幀變多，反而從三倍變兩倍，還會跟主機多要幀率。
// 算向量拖慢主機的情況由主機自己量成本停用。原本的原因 2（host_frames_slow）與 §FLAT-FRUC-SRV-RETRY-GATE 因此拿掉。
enum ClientOffReason {
    kClientOffNone = 0,
    kClientOffWarpCost = 1,     // 補幀 GPU 成本超過預算＝本機做不完
    kClientOffRenderSlow = 3,   // 收到的幀準時、但出幀間隔超標＝本機解碼／繪製跟不上
    kClientOffVectorsMissing = 4, // 帶向量的幀不到 60%＝主機沒送向量
};
std::atomic<int> g_ClientReason{0};
std::mutex g_AutoLock;
char g_AutoDetail[256] = {};
std::atomic<uint64_t> g_RetryAtMs{0};
int g_RetryCount = 0;
bool g_SourceSlowLogged = false;   // 這一段「收到的幀本來就慢」已經記過一行
bool g_PrevAutoDisabled = false;

// client 端每幀樣本（只在繪製執行緒寫；p95 用）
constexpr int kGapRing = 120;
double g_GapRing[kGapRing] = {};
int g_GapIdx = 0, g_GapN = 0;
double g_WarpRing[kGapRing] = {};
int g_WarpIdx = 0, g_WarpN = 0;
double g_ExpectedGapMs = 16.6667;
int g_BadWindows = 0;
int g_GoodWindows = 0;
// §FLAT-FRUC-SRV-AUTO-WHY：收到 AU 的間隔（解碼執行緒在 stripAccessUnit 寫、繪製執行緒
// 在 maybeLog 讀；用 atomic 避免跨執行緒的資料競爭）。單位 0.01 ms。
std::atomic<uint32_t> g_ArrGapRing[kGapRing];
std::atomic<int> g_ArrGapIdx{0}, g_ArrGapN{0};
std::atomic<uint64_t> g_LastArrivalUs{0};
uint32_t g_WinUsed = 0, g_WinBlend = 0, g_WinLowConf = 0;

// §FRUC-SESSION：這一場的補幀狀態機。鎖保護 g_Machine、g_HostFpsChanges；狀態、原因另外存一份給不拿鎖的地方讀
std::atomic<bool> g_Planned{false};
std::atomic<int> g_DropReason{static_cast<int>(FrucSession::Reason::NoReason)};
std::mutex g_SessionLock;
FrucSession::Machine g_Machine;
int g_HostFpsChanges = 0;
std::atomic<int> g_SessionState{static_cast<int>(FrucSession::State::NotPlanned)};
std::atomic<int> g_SessionReason{static_cast<int>(FrucSession::Reason::NoReason)};
std::atomic<bool> g_UserPaused{false};
std::atomic<bool> g_SessionDriven{false};       // 這一場的渲染器已經改用 evaluateFrame()
std::atomic<bool> g_WindowResetPending{false};  // 別的執行緒要求把 10 秒窗從頭算；由繪製執行緒做
std::atomic<bool> g_ArrResetPending{false};     // 同上，到達間隔；由解碼執行緒做
// 以下只在繪製執行緒用
int g_WindowId = 0;
FrucSession::Reason g_WindowBad = FrucSession::Reason::NoReason;
uint32_t g_WinShown = 0;                        // 這一窗呼叫 evaluateFrame() 的次數＝畫出來的真實畫面張數

const char* codecLabel(int codec)
{
    switch (codec) {
    case 0: return "H.264";
    case 1: return "HEVC";
    case 2: return "AV1";
    default: return "other";
    }
}

constexpr int kRing = 16;
struct Slot {
    bool valid = false;
    uint32_t rtp = 0;
    Field field;
};
std::mutex g_Lock;
Slot g_Ring[kRing];
int g_Next = 0;

// 解碼執行緒自己用的暫存（只有一條解碼執行緒）
std::vector<uint8_t> t_Body;
std::vector<int16_t> t_Qx, t_Qy;

uint64_t g_LastLogMs = 0;
uint32_t g_LogWith = 0, g_LogWithout = 0, g_LogUsed = 0, g_LogBlend = 0, g_LogInterp = 0;
uint64_t g_LogBytes = 0;
}

void setExpected(bool expected, int codec)
{
    g_Expected.store(expected);
    g_Codec.store(codec);
    std::lock_guard<std::mutex> lk(g_Lock);
    for (auto& s : g_Ring) {
        s.valid = false;
        s.field.xy.clear();
    }
    g_Stats.auWith = 0;
    g_Stats.auWithout = 0;
    g_Stats.decodeErrors = 0;
    g_Stats.bytes = 0;
    g_Stats.staticFrames = 0;
    g_Stats.used = 0;
    g_Stats.fallbackBlend = 0;
    g_Stats.lowConfidence = 0;
    g_Stats.interpFrames = 0;
    g_Stats.gpuUsX100 = 0;
    g_LastLogMs = 0;
    g_LogWith = g_LogWithout = g_LogUsed = g_LogBlend = g_LogInterp = 0;
    g_LogBytes = 0;
    g_LastKbps = 0;
    g_FrucGpuUsX100 = 0;
    g_EffectiveRatio = 2;
    g_LastVectorMs = 0;
    g_UnavailableReason.store(static_cast<int>(UnavailableReason::None));
    g_HostAutoOff = false;
    g_HostReason = 0;
    g_HostOffAtMs = 0;
    g_ClientAutoOff = false;
    g_ClientReason = 0;
    g_ArrGapIdx = 0;
    g_ArrGapN = 0;
    g_LastArrivalUs = 0;
    g_RetryAtMs = 0;
    g_RetryCount = 0;
    g_SourceSlowLogged = false;
    g_BadWindows = g_GoodWindows = 0;
    g_GapIdx = g_GapN = 0;
    g_WarpIdx = g_WarpN = 0;
    g_WinUsed = g_WinBlend = g_WinLowConf = 0;
    {
        std::lock_guard<std::mutex> lk(g_AutoLock);
        g_AutoDetail[0] = '\0';
    }
    g_PrevAutoDisabled = false;
    {
        std::lock_guard<std::mutex> lk(g_SessionLock);
        g_Machine.begin(expected);
        g_HostFpsChanges = 0;
        g_SessionState = static_cast<int>(g_Machine.state());
        g_SessionReason = static_cast<int>(g_Machine.reason());
        g_UserPaused = false;
        g_SessionDriven = false;
        g_WindowResetPending = false;
        g_ArrResetPending = false;
        g_WindowBad = FrucSession::Reason::NoReason;
        g_WinShown = 0;
    }
    if (expected) {
        g_RequestedUnavailable = false;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] server-assisted interpolation negotiated (codec=%s): waiting for motion vectors in the video stream",
                    codecLabel(codec));
    }
}

bool expected() { return g_Expected.load(std::memory_order_relaxed); }
void setRequestedButUnavailable(bool v) { g_RequestedUnavailable.store(v); }
bool requestedButUnavailable() { return g_RequestedUnavailable.load(std::memory_order_relaxed); }
void setUnavailableReason(UnavailableReason reason)
{
    g_UnavailableReason.store(static_cast<int>(reason), std::memory_order_relaxed);
}
UnavailableReason unavailableReason()
{
    return static_cast<UnavailableReason>(g_UnavailableReason.load(std::memory_order_relaxed));
}
void markFallbackToGeneric(UnavailableReason reason)
{
    g_Expected.store(false, std::memory_order_relaxed);
    g_RequestedUnavailable.store(true, std::memory_order_relaxed);
    g_UnavailableReason.store(static_cast<int>(reason), std::memory_order_relaxed);
}
const char* unavailableReasonCode(UnavailableReason reason)
{
    switch (reason) {
    case UnavailableReason::ClientPlatform:     return "client_platform";
    case UnavailableReason::ServerUnsupported:  return "server_unsupported";
    case UnavailableReason::ServerDisabled:     return "server_disabled";
    case UnavailableReason::ServerRefused:      return "server_refused";
    case UnavailableReason::CodecUnsupported:   return "codec_unsupported";
    case UnavailableReason::CaptureUnsupported: return "capture_unsupported";
    case UnavailableReason::NoVectorsTimeout:   return "no_vectors_timeout";
    case UnavailableReason::HostTooSlow:        return "host_too_slow";
    case UnavailableReason::ClientOverload:     return "client_overload";
    default:                                    return "none";
    }
}
const char* unavailableReasonTextZh(UnavailableReason reason)
{
    switch (reason) {
    case UnavailableReason::ClientPlatform:     return u8"此平台尚未支援";
    case UnavailableReason::ServerUnsupported:  return u8"主機不支援或設定已停用";
    case UnavailableReason::ServerDisabled:     return u8"主機已停用此功能";
    case UnavailableReason::ServerRefused:      return u8"主機未接受";
    case UnavailableReason::CodecUnsupported:   return u8"此編碼格式不支援";
    case UnavailableReason::CaptureUnsupported: return u8"此擷取模式不支援";
    case UnavailableReason::NoVectorsTimeout:   return u8"主機超過 2 秒未送出向量";
    case UnavailableReason::HostTooSlow:        return u8"主機向量計算太慢（已自動停用）";
    case UnavailableReason::ClientOverload:     return u8"本機補幀成本過高（已自動停用）";
    default:                                    return u8"未啟用";
    }
}
void noteFrucGpuMs(double ms)
{
    if (ms > 0.0 && ms < 1000.0) {
        g_FrucGpuUsX100.store((uint32_t)(ms * 100.0), std::memory_order_relaxed);
    }
}
double frucGpuMs() { return g_FrucGpuUsX100.load(std::memory_order_relaxed) / 100.0; }
void setEffectiveRatio(int ratio)
{
    g_EffectiveRatio.store(ratio >= 3 ? 3 : 2, std::memory_order_relaxed);
}
int effectiveRatio() { return g_EffectiveRatio.load(std::memory_order_relaxed); }

namespace {
std::mutex g_HostRatioLock;
FrucSrvTriple::HostRatioTracker g_HostRatio;
}

void beginHostRatio(int uiFps, int launchFps, bool frucOn)
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    g_HostRatio.begin(uiFps, launchFps, frucOn);
}
int changeHostRatio(int ratio)
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    // §FRUC-SESSION：HostRatioTracker 現在兩倍場次也能改；走這個舊入口的渲染器照舊只有三倍場次會動
    return g_HostRatio.triple ? g_HostRatio.change(ratio) : 0;
}
bool mayReturnToTriple()
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    return g_HostRatio.mayReturnToTriple();
}
void setGpuLimited(bool limited)
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    g_HostRatio.gpuLimited = limited && g_HostRatio.triple;
}
bool gpuLimited()
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    return g_HostRatio.gpuLimited;
}
int tripleHostFps()
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    return g_HostRatio.triple ? g_HostRatio.hostFps : 0;
}

void setPlanned(bool planned) { g_Planned.store(planned, std::memory_order_relaxed); }
bool planned() { return g_Planned.load(std::memory_order_relaxed); }
void setDropReason(FrucSession::Reason reason) { g_DropReason.store(static_cast<int>(reason), std::memory_order_relaxed); }
FrucSession::Reason dropReason()
{
    return static_cast<FrucSession::Reason>(g_DropReason.load(std::memory_order_relaxed));
}
int hostFps()
{
    std::lock_guard<std::mutex> lk(g_HostRatioLock);
    return g_HostRatio.hostFps;
}
FrucSession::State interpolationState()
{
    return static_cast<FrucSession::State>(g_SessionState.load(std::memory_order_relaxed));
}
FrucSession::Reason interpolationReason()
{
    return static_cast<FrucSession::Reason>(g_SessionReason.load(std::memory_order_relaxed));
}
bool userPaused() { return g_UserPaused.load(std::memory_order_relaxed); }

namespace {
// 把 10 秒窗與三個環狀緩衝從頭算起（繪製執行緒）。換了幀率或狀態之後，舊的樣本不能再拿來比新的門檻
void restartWindow(uint64_t now)
{
    g_GapIdx = g_GapN = 0;
    g_WarpIdx = g_WarpN = 0;
    g_ArrResetPending = true;
    g_LastLogMs = now;
    g_LogWith = g_Stats.auWith.load();
    g_LogWithout = g_Stats.auWithout.load();
    g_LogUsed = g_Stats.used.load();
    g_LogBlend = g_Stats.fallbackBlend.load();
    g_LogInterp = g_Stats.interpFrames.load();
    g_LogBytes = g_Stats.bytes.load();
    g_WinLowConf = g_Stats.lowConfidence.load();
    g_WinShown = 0;
}

// 狀態機的結果 → 要送出的幀率，並記錄改變。呼叫端拿著 g_SessionLock
FrameDecision applyOutput(FrucSession::State prev, const FrucSession::Output& out)
{
    FrameDecision d;
    d.interpolate = out.interpolate;
    d.changed = out.changed;
    d.notify = out.notify;
    const FrucSession::State state = g_Machine.state();
    if (state == FrucSession::State::NotPlanned) {
        return d;
    }
    int before = 0;
    {
        std::lock_guard<std::mutex> lk(g_HostRatioLock);
        before = g_HostRatio.hostFps;
        d.requestFps = g_HostRatio.change(out.hostRatio);
    }
    g_SessionState.store(static_cast<int>(state), std::memory_order_relaxed);
    g_SessionReason.store(static_cast<int>(g_Machine.reason()), std::memory_order_relaxed);
    if (!out.changed && d.requestFps == 0) {
        return d;
    }
    char fps[64];
    if (d.requestFps > 0) {
        snprintf(fps, sizeof(fps), "host fps %d -> %d, change #%d", before, d.requestFps, ++g_HostFpsChanges);
    }
    else {
        snprintf(fps, sizeof(fps), "host fps %d", before);
    }
    if (out.changed) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] state %s -> %s (reason=%s, %s)",
                    FrucSession::stateCode(prev), FrucSession::stateCode(state),
                    FrucSession::reasonCode(g_Machine.reason()), fps);
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] %s with ratio=%dx (state=%s)",
                    fps, out.hostRatio, FrucSession::stateCode(state));
    }
    return d;
}
}

FrameDecision evaluateFrame(const FrameFacts& facts)
{
    std::lock_guard<std::mutex> lk(g_SessionLock);
    const FrucSession::State prev = g_Machine.state();
    if (prev == FrucSession::State::NotPlanned) {
        return {};
    }
    g_SessionDriven.store(true, std::memory_order_relaxed);
    g_UserPaused.store(facts.userPaused, std::memory_order_relaxed);
    const uint64_t now = SDL_GetTicks64();
    if (g_WindowResetPending.exchange(false)) {
        restartWindow(now);
    }

    int fps = 0;
    int playRatio = facts.playRatio;
    {
        std::lock_guard<std::mutex> hostLk(g_HostRatioLock);
        fps = g_HostRatio.hostFps;
        if (playRatio <= 0) {
            playRatio = g_HostRatio.triple && !g_HostRatio.gpuLimited ? 3 : 2;
        }
    }
    const double expectedGapMs = fps > 0 ? 1000.0 / fps : g_ExpectedGapMs;
    // 上一張沒有補時，渲染器手上的補幀時間是更早留下的
    const bool wasInterpolating = prev == FrucSession::State::Waiting || prev == FrucSession::State::Running;
    noteClientFrame(facts.realGapMs, expectedGapMs, wasInterpolating ? facts.warpMs : 0.0, facts.usedVectors);
    g_WinShown++;
    maybeLog();

    FrucSession::Input in;
    in.nowMs = (int64_t)now;
    in.userPaused = facts.userPaused;
    in.resourcesOk = facts.resourcesOk;
    in.hostOff = g_HostAutoOff.load();
    in.gotVector = facts.gotVector;
    in.realGapMs = facts.realGapMs;
    in.expectedGapMs = expectedGapMs;
    in.windowId = g_WindowId;
    in.windowBad = g_WindowBad;
    in.playRatio = playRatio;
    const FrucSession::Output out = g_Machine.step(in);
    const FrameDecision d = applyOutput(prev, out);

    const FrucSession::State state = g_Machine.state();
    if (state == FrucSession::State::Resuming && prev != state) {
        // 主機在送完整幀率時停算向量，「已停用」是停補之前留下的；只看恢復之後新到的
        g_HostAutoOff = false;
        g_LastVectorMs = 0;
    }
    // 開始補的那一次不用重算：等待中的樣本是同一個幀率，留著才看得到開場那幾張沒有向量的
    if (d.requestFps > 0 || (out.changed && state != FrucSession::State::Running)) {
        restartWindow(now);
    }
    return d;
}

FrameDecision stopInterpolation(FrucSession::Reason reason, bool permanent)
{
    std::lock_guard<std::mutex> lk(g_SessionLock);
    const FrucSession::State prev = g_Machine.state();
    const FrucSession::Output out = g_Machine.stop(reason, permanent);
    const FrameDecision d = applyOutput(prev, out);
    if (out.changed || d.requestFps > 0) {
        g_WindowResetPending = true;
    }
    return d;
}
void setCodec(int codec)
{
    if (g_Expected.load() && g_Codec.exchange(codec) != codec) {
        // §FRUC-SESSION：這裡只記錄；沒有向量的編碼要不要停補由解碼器在初始化完成後決定（expected() 整場不改）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] decoder codec=%s%s", codecLabel(codec),
                    codec < 0 ? " (no motion vectors for this codec)" : "");
    }
}
int codec() { return g_Codec.load(std::memory_order_relaxed); }
Stats& stats() { return g_Stats; }

int stripAccessUnit(const uint8_t* data, int len, uint32_t frameNumber, uint32_t rtpTimestamp,
                    uint64_t arrivalUs)
{
    const int c = g_Codec.load(std::memory_order_relaxed);
    if (!g_Expected.load(std::memory_order_relaxed) || data == nullptr || len <= 0) {
        return len;
    }
    // §FLAT-FRUC-SRV-AUTO-WHY：記錄收到 AU 的間隔（主機出幀＋網路送達），用來和本機出幀間隔對照。
    // §REVIEW-1203（LOGFIX-H）：用 decode unit 在網路端組好的時間，不用解碼執行緒取出的時間——
    // 後者在本機解碼跟不上時會跟著變慢，把本機慢誤看成收幀慢。
    {
        const uint64_t nowUs = arrivalUs != 0
            ? arrivalUs
            : SDL_GetPerformanceCounter() * 1000000ull / SDL_GetPerformanceFrequency();
        const uint64_t last = g_LastArrivalUs.exchange(nowUs);
        if (g_ArrResetPending.exchange(false)) {  // §FRUC-SESSION：換了幀率，間隔從頭算
            g_ArrGapIdx = 0;
            g_ArrGapN = 0;
        }
        if (last != 0 && nowUs > last && nowUs - last < 10000000ull) {
            const int i = g_ArrGapIdx.load(std::memory_order_relaxed);
            g_ArrGapRing[i].store((uint32_t)((nowUs - last) / 10), std::memory_order_relaxed);
            g_ArrGapIdx.store((i + 1) % kGapRing, std::memory_order_relaxed);
            if (g_ArrGapN.load(std::memory_order_relaxed) < kGapRing) {
                g_ArrGapN.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (c != 0 && c != 1 && c != 2) {
        g_Stats.auWithout++;
        return len;
    }
    const long cut = flat_mv_wire::find_and_extract(data, (size_t)len, c, t_Body);
    if (cut < 0) {
        g_Stats.auWithout++;
        return len;
    }
    const uint32_t nalBytes = (uint32_t)(len - cut);
    g_Stats.auWith++;
    g_Stats.bytes += nalBytes;
    flat_mv_wire::header_t h{};
    Field f;
    f.frameNumber = frameNumber;
    if (!flat_mv_wire::decode(t_Body.data(), t_Body.size(), h, t_Qx, t_Qy)) {
        g_Stats.decodeErrors++;
        f.flags = flat_mv_wire::k_flag_reset;
    }
    else {
        f.flags = h.flags;
        f.gridW = h.grid_w;
        f.gridH = h.grid_h;
        f.cell = 1 << h.cell_log2;
        f.srcW = h.src_w;
        f.srcH = h.src_h;
        if (h.flags & flat_mv_wire::k_flag_static) {
            g_Stats.staticFrames++;
        }
        // §FLAT-FRUC-SRV-AUTO：主機量到自己太慢而停用（status_t 帶回量到的數字）
        if (h.flags & flat_mv_wire::k_flag_host_off) {
            flat_mv_wire::status_t st {};
            if (flat_mv_wire::read_status(t_Body.data(), t_Body.size(), st)) {
                g_HostReason.store(st.reason);
            }
            if (!g_HostAutoOff.exchange(true)) {
                g_HostOffAtMs.store(SDL_GetTicks64());
                char detail[192];
                snprintf(detail, sizeof(detail),
                         u8"主機向量計算 %.2f+%.2f ms／每幀預算 %.2f ms（%.0f%%）超過門檻",
                         st.gpu_ms_x100 / 100.0, st.cpu_ms_x100 / 100.0, st.budget_ms_x100 / 100.0,
                         st.budget_ms_x100 ? 100.0 * (st.gpu_ms_x100 + st.cpu_ms_x100) / st.budget_ms_x100 : 0.0);
                {
                    std::lock_guard<std::mutex> lk(g_AutoLock);
                    snprintf(g_AutoDetail, sizeof(g_AutoDetail), "%s", detail);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] host stopped computing motion vectors (%s, reason=%s, load=%d%%)",
                            detail, st.reason == flat_mv_wire::k_host_off_reason_fps ? "fps" : "cost", st.load_pct);
            }
        }
        else if (g_HostAutoOff.exchange(false)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] host resumed server-assisted interpolation after %llu ms - motion vectors are flowing again",
                        (unsigned long long)(SDL_GetTicks64() - g_HostOffAtMs.load()));
        }
        if (!(h.flags & (flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset))) {
            g_LastVectorMs.store(SDL_GetTicks64());
        }
        if (!t_Qx.empty()) {
            const float step = h.step_q3 / 8.0f;
            f.xy.resize(t_Qx.size() * 2);
            for (size_t i = 0; i < t_Qx.size(); i++) {
                f.xy[2 * i] = t_Qx[i] * step;
                f.xy[2 * i + 1] = t_Qy[i] * step;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_Lock);
        Slot& s = g_Ring[g_Next];
        g_Next = (g_Next + 1) % kRing;
        s.valid = true;
        s.rtp = rtpTimestamp;
        s.field = std::move(f);
    }
    return (int)cut;
}

bool take(int64_t pts, Field& out)
{
    std::lock_guard<std::mutex> lk(g_Lock);
    bool found = false;
    for (auto& s : g_Ring) {
        if (!s.valid) {
            continue;
        }
        if ((int64_t)s.rtp == pts) {
            out = std::move(s.field);
            s.valid = false;
            found = true;
        }
        else if ((int32_t)(s.rtp - (uint32_t)pts) < 0) {
            s.valid = false;  // 比這一張舊：不會再用到
        }
    }
    return found;
}

void noteClientFrame(double realGapMs, double expectedGapMs, double warpMs, bool /*usedVectors*/)
{
    if (realGapMs > 0.0 && realGapMs < 10000.0) {
        g_GapRing[g_GapIdx] = realGapMs;
        g_GapIdx = (g_GapIdx + 1) % kGapRing;
        if (g_GapN < kGapRing) {
            g_GapN++;
        }
    }
    if (expectedGapMs > 1.0 && expectedGapMs < 1000.0) {
        g_ExpectedGapMs = expectedGapMs;
    }
    if (warpMs > 0.0 && warpMs < 1000.0) {
        g_WarpRing[g_WarpIdx] = warpMs;
        g_WarpIdx = (g_WarpIdx + 1) % kGapRing;
        if (g_WarpN < kGapRing) {
            g_WarpN++;
        }
    }
}

bool hostAutoDisabled() { return g_HostAutoOff.load(); }
bool clientAutoDisabled() { return g_ClientAutoOff.load(); }
bool autoDisabled() { return g_HostAutoOff.load() || g_ClientAutoOff.load(); }
const char* autoOffReasonCode()
{
    if (g_HostAutoOff.load()) {
        return g_HostReason.load() == flat_mv_wire::k_host_off_reason_fps ? "host_fps" : "host_cost";
    }
    if (g_ClientAutoOff.load()) {
        switch (g_ClientReason.load()) {
        case kClientOffRenderSlow:     return "client_render_slow";
        case kClientOffVectorsMissing: return "host_vectors_missing";
        default:                       return "client_overload";
        }
    }
    return "none";
}
const char* autoOffReasonTextZh()
{
    if (g_HostAutoOff.load()) {
        return u8"主機向量計算太慢（已自動停用，稍後再試）";
    }
    if (g_ClientAutoOff.load()) {
        switch (g_ClientReason.load()) {
        case kClientOffRenderSlow:     return u8"本機解碼／繪製跟不上目標幀率（已自動停用，稍後再試）";
        case kClientOffVectorsMissing: return u8"主機送來的幀大多沒有向量（已自動停用，稍後再試）";
        default:                       return u8"本機補幀成本過高（已自動停用，稍後再試）";
        }
    }
    return u8"未啟用";
}
void formatAutoOffDetail(char* out, int len)
{
    std::lock_guard<std::mutex> lk(g_AutoLock);
    snprintf(out, len, "%s", g_AutoDetail);
}
bool vectorsRecent(int withinMs)
{
    const uint64_t last = g_LastVectorMs.load();
    return last != 0 && SDL_GetTicks64() - last <= (uint64_t)withinMs;
}
void scheduleRetry(int delayMs)
{
    const uint64_t now = SDL_GetTicks64();
    const uint64_t at = now + (uint64_t)std::max(1000, delayMs);
    const uint64_t cur = g_RetryAtMs.load();
    // §REVIEW-1215 SV-R069：不修——maybeLog() 第二次以後排的 120／240 秒退避，會被 renderer 退回 Generic 時呼叫的
    // scheduleRetry(60000) 用「較早的時間」蓋回 60 秒，所以實際上每次都是 60 秒後重試。改成不覆蓋會把第二、三次的
    // 重試間隔從 60 秒拉長到 120／240 秒，這是使用者感受得到的重試節拍（協力補幀多久回來），要串流實測比較過
    // 才能決定要哪一種序列（固定 60、60／120／240、或註解寫的 60／180／300）
    if (cur == 0 || at < cur) {
        g_RetryAtMs.store(at);
    }
}
bool shouldRetryServerAssist()
{
    // §REVIEW-1215 R069：協力停用後兩個 renderer 都不再走到 maybeLog()（d3d11va 的 srvFeed、vkfruc 的
    // prepareSrvAssistField 都提前返回）。這個函式只在協力停用期間由同一條繪製執行緒每幀呼叫，在這裡補叫，
    // 每 10 秒的紀錄才不會中斷；未滿 10 秒時 maybeLog() 只比一次時間就返回。
    if (g_ClientAutoOff.load()) {
        maybeLog();
    }
    const uint64_t now = SDL_GetTicks64();
    const uint64_t at = g_RetryAtMs.load();
    if (at == 0 || now < at || g_HostAutoOff.load() || !vectorsRecent(2500)) {
        return false;
    }
    g_ClientAutoOff.store(false);
    g_ClientReason.store(0);
    g_RetryAtMs.store(0);
    g_BadWindows = g_GoodWindows = 0;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] retrying server-assisted interpolation after client auto-disable (vectors are flowing again)");
    return true;
}

static double percentile(double* src, int n, double p)
{
    if (n <= 0) {
        return 0.0;
    }
    std::vector<double> v(src, src + n);
    size_t idx = (size_t)(p * v.size());
    if (idx >= v.size()) {
        idx = v.size() - 1;
    }
    std::nth_element(v.begin(), v.begin() + idx, v.end());
    return v[idx];
}

// 浮層用：為什麼沒有在補（繁中；提示使用者的文字在 session.cpp 的 interpolationNotice）
static const char* reasonTextZh(FrucSession::Reason r)
{
    using FrucSession::Reason;
    switch (r) {
    case Reason::HostUnsupported: return u8"主機不支援";
    case Reason::HostTooOld:      return u8"主機版本太舊";
    case Reason::Yuv444:          return u8"4:4:4 不能補幀";
    case Reason::PyroWave:        return u8"PyroWave 不能補幀";
    case Reason::HeadsetDesktop:  return u8"頭盔上的桌面串流不補幀";
    case Reason::ClientPlatform:  return u8"這個平台不支援";
    case Reason::HostRefused:     return u8"主機沒有接受";
    case Reason::RendererCannot:  return u8"目前的渲染器不能補幀";
    case Reason::InitFailed:      return u8"補幀資源建立失敗";
    case Reason::NoVectors:       return u8"主機沒有送出補幀資料";
    case Reason::VectorsMissing:  return u8"主機送來的畫面大多沒有補幀資料";
    case Reason::HostBusy:        return u8"主機太忙";
    case Reason::WarpTooSlow:     return u8"這台裝置補幀太慢";
    case Reason::RenderSlow:      return u8"這台裝置來不及補幀";
    case Reason::CannotKeepUp:    return u8"這台裝置跟不上";
    case Reason::UserPaused:
    case Reason::NoReason:        break;
    }
    return u8"未啟用";
}

void formatState(char* out, int len)
{
    using FrucSession::State;
    const State state = interpolationState();
    const FrucSession::Reason reason = interpolationReason();
    switch (state) {
    case State::Waiting:
    case State::Resuming:
        snprintf(out, len, u8"狀態: 等待主機資料\n");
        return;
    case State::Running:
        snprintf(out, len, u8"狀態: 已啟用 %dx\n", effectiveRatio());
        return;
    case State::Observing:
        snprintf(out, len, u8"狀態: 暫停中（%s，觀察 10 秒）\n", reasonTextZh(reason));
        return;
    case State::UserPaused:
        snprintf(out, len, u8"狀態: 已暫停 (Ctrl+Alt+Shift+F 恢復)\n");
        return;
    case State::StoppedHalf:
        snprintf(out, len, u8"狀態: 未使用（%s）\n", reasonTextZh(reason));
        return;
    case State::StoppedFull: {
        char detail[256] = {};
        if (reason == FrucSession::Reason::HostBusy) {
            formatAutoOffDetail(detail, sizeof(detail));
        }
        snprintf(out, len, u8"狀態: 未使用（%s），收完整幀率\n%s%s%s", reasonTextZh(reason),
                 detail[0] ? "  " : "", detail, detail[0] ? "\n" : "");
        return;
    }
    case State::NotPlanned:
        break;
    }
    // 沒開補幀，或開場前就放棄了
    if (dropReason() != FrucSession::Reason::NoReason) {
        snprintf(out, len, u8"狀態: 未使用（%s），收完整幀率\n", reasonTextZh(dropReason()));
    }
    else {
        snprintf(out, len, u8"狀態: 未啟用\n");
    }
}

void formatOverlay(char* out, int len)
{
    // 停補時主機本來就不送向量，數字沒有意義（原因在 formatState）
    const FrucSession::State state = interpolationState();
    if (state != FrucSession::State::Waiting && state != FrucSession::State::Running &&
            state != FrucSession::State::Observing && state != FrucSession::State::Resuming) {
        if (len > 0) {
            out[0] = '\0';
        }
        return;
    }
    const uint32_t with = g_Stats.auWith.load();
    const uint32_t without = g_Stats.auWithout.load();
    const uint32_t used = g_Stats.used.load();
    const uint32_t blend = g_Stats.fallbackBlend.load();
    const uint32_t lowConf = g_Stats.lowConfidence.load();
    const uint64_t bytes = g_Stats.bytes.load();
    const double gpu = g_Stats.gpuUsX100.load() / 100.0;
    const uint32_t tot = with + without;
    if (with == 0) {
        snprintf(out, len, u8"補幀資料: 還沒收到（已收 %u 幀沒有向量）\n", without);
        return;
    }
    snprintf(out, len,
             u8"補幀資料: 收到向量 %u/%u 幀 (%.0f%%)、向量頻寬 %u kbps (%.1f KB/幀)\n"
             u8"  補幀 %u 張用向量、%u 張重複上一張（信心不足）、%u 張退回平均、每幀 GPU %.2f ms\n",
             with, tot, tot ? 100.0 * with / tot : 0.0, g_LastKbps.load(), with ? bytes / 1024.0 / with : 0.0,
             used, lowConf, blend, gpu);
}

// 每 10 秒一行（繪製執行緒在 take 之後呼叫的地方會觸發；也可以在這裡被 stripAccessUnit 觸發）
void maybeLog()
{
    const uint64_t now = SDL_GetTicks64();
    if (g_LastLogMs == 0) {
        g_LastLogMs = now;
        return;
    }
    if (now - g_LastLogMs < 10000) {
        return;
    }
    const uint32_t with = g_Stats.auWith.load(), without = g_Stats.auWithout.load();
    const uint32_t used = g_Stats.used.load(), blend = g_Stats.fallbackBlend.load();
    const uint32_t lowConf = g_Stats.lowConfidence.load();
    const uint32_t interp = g_Stats.interpFrames.load();
    const uint64_t bytes = g_Stats.bytes.load();
    const double secs = (now - g_LastLogMs) / 1000.0;
    const uint32_t dWith = with - g_LogWith, dWithout = without - g_LogWithout;
    const uint32_t dUsed = used - g_LogUsed, dBlend = blend - g_LogBlend;
    const uint32_t dLow = lowConf - g_WinLowConf;
    uint32_t dInterp = interp - g_LogInterp;
    const uint32_t dFrames = dUsed + dLow + dBlend;
    // D3D11 路徑未呼叫 interpFrames 遞增時，固定每真幀補 1 張
    if (dInterp == 0 && dFrames > 0) {
        dInterp = dFrames;
    }
    const double interpPerFrame = dFrames > 0 ? (double)dInterp / (double)dFrames : 0.0;
    const int curRatio = std::max(2, g_EffectiveRatio.load(std::memory_order_relaxed));
    const double gapP95 = percentile(g_GapRing, g_GapN, 0.95);
    const double warpP95 = percentile(g_WarpRing, g_WarpN, 0.95);
    g_LastKbps = (uint32_t)((bytes - g_LogBytes) * 8.0 / 1000.0 / secs);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] client 10s: vectors=%u/%u kbps=%.0f interp_used=%u interp_lowconf=%u interp_blend_fallback=%u ratio=%dx interp_per_frame=%.2f gpu_ms=%.2f gap_p95=%.2f expected_ms=%.2f decode_err=%u static=%u",
                dWith, dWith + dWithout, (bytes - g_LogBytes) * 8.0 / 1000.0 / secs,
                dUsed, dLow, dBlend, curRatio, interpPerFrame, g_Stats.gpuUsX100.load() / 100.0, gapP95, g_ExpectedGapMs,
                g_Stats.decodeErrors.load(), g_Stats.staticFrames.load());

    // §FLAT-FRUC-SRV-AUTO：client 端體驗判斷。只在 server 協力正在用、而且主機沒有自己停用時評估。
    // 兩個連續 10 秒窗口超標才停用（遲滯），停用後 60/180/300 秒再試（由 shouldRetryServerAssist 觸發）。
    // （§REVIEW-1215 SV-R069：下面算出來的序列其實是 60／120／240 秒，而且目前會被 scheduleRetry(60000) 蓋回 60 秒，見 scheduleRetry()）
    // §FLAT-FRUC-SRV-AUTO-WHY：收到 AU 的間隔 p95 與這 10 秒收到的幀率（主機出幀＋網路）。
    // 每個窗口都算（協力停用期間也算）。
    double arrRing[kGapRing];
    const int arrN = std::min(g_ArrGapN.load(std::memory_order_relaxed), kGapRing);
    for (int i = 0; i < arrN; i++) {
        arrRing[i] = g_ArrGapRing[i].load(std::memory_order_relaxed) / 100.0;
    }
    const double arrP95 = percentile(arrRing, arrN, 0.95);
    const double rxFps = (double)(dWith + dWithout) / secs;
    const double targetFps = g_ExpectedGapMs > 0.0 ? 1000.0 / g_ExpectedGapMs : 0.0;
    // 收到的就已經慢：間隔 p95 超過目標 1.5 倍（和出幀判斷同一個門檻）或幀率不到目標 80%
    const bool sourceSlow = (arrN >= 30 && arrP95 > g_ExpectedGapMs * 1.5) ||
                            (targetFps > 0.0 && rxFps < targetFps * 0.80);
    if (g_Expected.load() && !g_SessionDriven.load(std::memory_order_relaxed) && sourceSlow != g_SourceSlowLogged) {
        g_SourceSlowLogged = sourceSlow;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    sourceSlow
                        ? "[VIPLE-FRUC-SRV] frames arrive slower than the target (p95 %.1f ms, %.1f fps, target %.1f ms) - slow content, host or network; keeping server-assisted interpolation"
                        : "[VIPLE-FRUC-SRV] frames arrive on time again (p95 %.1f ms, %.1f fps, target %.1f ms)",
                    arrP95, rxFps, g_ExpectedGapMs);
    }
    if (g_SessionDriven.load(std::memory_order_relaxed)) {
        // §FRUC-SESSION：這裡只判斷這一窗哪裡超標，停不停由狀態機決定（evaluateFrame）
        const FrucSession::State state = interpolationState();
        // 收到的張數是解碼執行緒取走時才數的，解碼吃不下時會跟著變少，看起來像主機送得慢。用到達的間隔換算真正到達幾張；
        // 去掉最大的 5%（斷一下、換幀率的那一段），不用中位數（兩張一起到時會錯）
        double arrSum = 0.0;
        int arrKept = 0;
        for (int i = 0; i < arrN; i++) {
            if (arrRing[i] <= arrP95) {
                arrSum += arrRing[i];
                arrKept++;
            }
        }
        const double arrMean = arrKept > 0 ? arrSum / arrKept : 0.0;
        const bool haveArr = arrN >= 30 && arrMean > 0.0;
        const bool arrivalSlow = haveArr ? arrP95 > g_ExpectedGapMs * 1.5 || arrMean > g_ExpectedGapMs * 1.25 : sourceSlow;
        if (arrivalSlow != g_SourceSlowLogged) {
            g_SourceSlowLogged = arrivalSlow;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] frames arrive %s (p95 %.1f ms, mean %.1f ms, target %.1f ms, decoder took %.1f fps, state=%s)",
                        arrivalSlow ? "slower than the target" : "on time again", arrP95, arrMean, g_ExpectedGapMs, rxFps,
                        FrucSession::stateCode(state));
        }
        FrucSession::WindowFacts w;
        w.shown = (int)g_WinShown;
        w.received = (int)(dWith + dWithout);
        // 窗拖得比 12 秒長＝中間沒有畫面，不能拿間隔去換算
        w.arrived = haveArr && secs < 12.0 ? std::max(w.received, (int)(secs * 1000.0 / arrMean)) : w.received;
        w.withVectors = (int)dWith;
        w.interpolated = (int)(dUsed + dBlend);
        w.sourceSlow = arrivalSlow;
        w.gapP95Ms = gapP95;
        w.expectedGapMs = g_ExpectedGapMs;
        w.warpP95Ms = warpP95;
        w.warpBudgetFrac = FrucSrvTriple::autoOffBudgetFrac(curRatio >= 3);
        g_WindowBad = FrucSession::judgeWindow(state, w);
        g_WindowId++;
        g_WinShown = 0;
        if (g_WindowBad != FrucSession::Reason::NoReason) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC-SRV] 10s window over the limit (reason=%s, state=%s): shown=%d/%d arrived=%d gap_p95=%.1f expected_ms=%.1f arrival_p95=%.1f warp_p95=%.2f vectors=%d",
                        FrucSession::reasonCode(g_WindowBad), FrucSession::stateCode(state), w.shown, w.received, w.arrived,
                        gapP95, g_ExpectedGapMs, arrP95, warpP95, w.withVectors);
        }
    }
    else if (!g_ClientAutoOff.load() && !g_HostAutoOff.load() && g_Expected.load()) {
        const uint32_t active = dUsed + dBlend;
        const double availability = (dWith + dWithout) ? (double)dWith / (double)(dWith + dWithout) : 1.0;
        const bool tripleNow = curRatio >= 3;
        const double warpBudgetMs = g_ExpectedGapMs;  // 每收到一張要在這段時間內補完（兩倍補一張、三倍補兩張）
        const char* why = nullptr;
        int whyCode = kClientOffNone;
        if (active >= 30 && gapP95 > g_ExpectedGapMs * 1.5 && !sourceSlow) {
            why = "real frame interval p95 over 1.5x target while frames arrive on time (client decode/render too slow)";
            whyCode = kClientOffRenderSlow;
        }
        else if (active >= 30 && warpP95 > warpBudgetMs * FrucSrvTriple::autoOffBudgetFrac(tripleNow)) {
            why = tripleNow ? "client warp GPU time over 90% of the host frame interval"
                            : "client warp GPU time over 60% of the host frame interval";
            whyCode = kClientOffWarpCost;
        }
        else if (dWith + dWithout >= 100 && availability < 0.60) {
            why = "less than 60% of frames carried motion vectors";
            whyCode = kClientOffVectorsMissing;
        }
        if (why) {
            ++g_BadWindows;
            g_GoodWindows = 0;
            if (g_BadWindows >= 2) {
                g_ClientReason.store(whyCode);
                g_ClientAutoOff.store(true);
                const int delayS = std::min(300, 60 * (1 << std::min(2, g_RetryCount)));
                ++g_RetryCount;
                g_RetryAtMs.store(now + (uint64_t)delayS * 1000);
                char detail[256];
                snprintf(detail, sizeof(detail),
                         u8"出幀間隔 p95 %.1f ms／目標 %.1f ms、收幀間隔 p95 %.1f ms（%.1f fps）、補幀 GPU p95 %.2f ms／預算 %.2f ms、向量可用 %.0f%%、用向量 %u／退回 %u",
                         gapP95, g_ExpectedGapMs, arrP95, rxFps, warpP95, warpBudgetMs, availability * 100.0, dUsed, dBlend);
                {
                    std::lock_guard<std::mutex> lk(g_AutoLock);
                    snprintf(g_AutoDetail, sizeof(g_AutoDetail), "%s", detail);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] client auto-disabled server-assisted interpolation after 2 bad 10s windows (reason=%s: %s; %s) - switching to Generic smoothly, retry in %d s",
                            autoOffReasonCode(), why, detail, delayS);
            }
        }
        else {
            g_BadWindows = 0;
            ++g_GoodWindows;
        }
    }
    g_LastLogMs = now;
    g_LogWith = with;
    g_LogWithout = without;
    g_LogUsed = used;
    g_LogBlend = blend;
    g_WinLowConf = lowConf;
    g_LogInterp = interp;
    g_LogBytes = bytes;
}

} // namespace FlatMv
