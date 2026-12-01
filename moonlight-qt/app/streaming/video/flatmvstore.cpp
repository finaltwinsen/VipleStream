// VipleStream §FLAT-FRUC-SRV：見 flatmvstore.h
#include "flatmvstore.h"
#include "flatmvwire.h"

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
std::atomic<uint32_t> g_LastKbps{0};
std::atomic<uint64_t> g_LastVectorMs{0};
Stats g_Stats;

// §FLAT-FRUC-SRV-AUTO：自動停用狀態（主機端由 status_t 帶過來、client 端由量到的訊號判斷）
std::atomic<bool> g_HostAutoOff{false};
std::atomic<uint32_t> g_HostGpuX100{0}, g_HostCpuX100{0}, g_HostBudgetX100{0};
std::atomic<int> g_HostLoad{0}, g_HostReason{0};
std::atomic<uint64_t> g_HostOffAtMs{0};
std::atomic<bool> g_ClientAutoOff{false};
std::atomic<int> g_ClientReason{0};
std::mutex g_AutoLock;
char g_AutoDetail[256] = {};
std::atomic<uint64_t> g_RetryAtMs{0};
int g_RetryCount = 0;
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
uint32_t g_WinUsed = 0, g_WinBlend = 0, g_WinLowConf = 0;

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
uint32_t g_LogWith = 0, g_LogWithout = 0, g_LogUsed = 0, g_LogBlend = 0;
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
    g_Stats.gpuUsX100 = 0;
    g_LastLogMs = 0;
    g_LogWith = g_LogWithout = g_LogUsed = g_LogBlend = 0;
    g_LogBytes = 0;
    g_LastKbps = 0;
    g_FrucGpuUsX100 = 0;
    g_LastVectorMs = 0;
    g_UnavailableReason.store(static_cast<int>(UnavailableReason::None));
    g_HostAutoOff = false;
    g_HostGpuX100 = g_HostCpuX100 = g_HostBudgetX100 = 0;
    g_HostLoad = g_HostReason = 0;
    g_HostOffAtMs = 0;
    g_ClientAutoOff = false;
    g_ClientReason = 0;
    g_RetryAtMs = 0;
    g_RetryCount = 0;
    g_BadWindows = g_GoodWindows = 0;
    g_GapIdx = g_GapN = 0;
    g_WarpIdx = g_WarpN = 0;
    g_WinUsed = g_WinBlend = g_WinLowConf = 0;
    {
        std::lock_guard<std::mutex> lk(g_AutoLock);
        g_AutoDetail[0] = '\0';
    }
    g_PrevAutoDisabled = false;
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
void setCodec(int codec)
{
    if (g_Expected.load() && g_Codec.exchange(codec) != codec) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] decoder codec=%s%s", codecLabel(codec),
                    codec < 0 ? " (no motion vectors for this codec; switching to Generic interpolation)" : "");
        if (codec < 0) {
            markFallbackToGeneric(UnavailableReason::CodecUnsupported);
        }
    }
}
int codec() { return g_Codec.load(std::memory_order_relaxed); }
Stats& stats() { return g_Stats; }

int stripAccessUnit(const uint8_t* data, int len, uint32_t frameNumber, uint32_t rtpTimestamp)
{
    const int c = g_Codec.load(std::memory_order_relaxed);
    if (!g_Expected.load(std::memory_order_relaxed) || data == nullptr || len <= 0) {
        return len;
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
                g_HostGpuX100.store(st.gpu_ms_x100);
                g_HostCpuX100.store(st.cpu_ms_x100);
                g_HostBudgetX100.store(st.budget_ms_x100);
                g_HostLoad.store(st.load_pct);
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
                            "[VIPLE-FRUC-SRV] host disabled server-assisted interpolation (%s, reason=%s, load=%d%%) - switching to Generic smoothly, retry later",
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
        return "client_overload";
    }
    return "none";
}
const char* autoOffReasonTextZh()
{
    if (g_HostAutoOff.load()) {
        return u8"主機向量計算太慢（已自動停用，稍後再試）";
    }
    if (g_ClientAutoOff.load()) {
        return u8"本機補幀成本／出幀間隔超標（已自動停用，稍後再試）";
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
    if (cur == 0 || at < cur) {
        g_RetryAtMs.store(at);
    }
}
bool shouldRetryServerAssist()
{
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

void formatOverlay(char* out, int len)
{
    const uint32_t with = g_Stats.auWith.load();
    const uint32_t without = g_Stats.auWithout.load();
    const uint32_t used = g_Stats.used.load();
    const uint32_t blend = g_Stats.fallbackBlend.load();
    const uint32_t lowConf = g_Stats.lowConfidence.load();
    const uint64_t bytes = g_Stats.bytes.load();
    const double gpu = g_Stats.gpuUsX100.load() / 100.0;
    const uint32_t tot = with + without;
    if (autoDisabled()) {
        char detail[256];
        formatAutoOffDetail(detail, sizeof(detail));
        if (g_HostAutoOff.load()) {
            snprintf(out, len,
                     u8"主機協力: 已自動停用（主機太慢，已平順改用一般補幀）\n"
                     u8"  %s；向量 GPU %.2f ms＋CPU %.2f ms／預算 %.2f ms＝%.0f%%\n"
                     u8"  主機稍後會再試；恢復後會自動切回\n",
                     detail[0] ? detail : u8"主機量到向量計算超過每幀預算",
                     g_HostGpuX100.load() / 100.0, g_HostCpuX100.load() / 100.0,
                     g_HostBudgetX100.load() / 100.0, (double)g_HostLoad.load());
        }
        else {
            snprintf(out, len,
                     u8"主機協力: 已自動停用（本機量到補幀成本／出幀間隔超標，已平順改用一般補幀）\n"
                     u8"  %s；%d 秒後再試\n",
                     detail[0] ? detail : u8"本機量到的體驗指標超過門檻", 60);
        }
        return;
    }
    if (with == 0) {
        snprintf(out, len,
                 u8"主機協力: 等待向量中 (已收 %u 幀無向量；若無向量將自動改用一般補幀)\n",
                 without);
        return;
    }
    snprintf(out, len,
             u8"主機協力: 收到向量 %u/%u 幀 (%.0f%%)、向量頻寬 %u kbps (%.1f KB/幀)\n"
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
    const uint64_t bytes = g_Stats.bytes.load();
    const double secs = (now - g_LastLogMs) / 1000.0;
    const uint32_t dWith = with - g_LogWith, dWithout = without - g_LogWithout;
    const uint32_t dUsed = used - g_LogUsed, dBlend = blend - g_LogBlend;
    const uint32_t dLow = lowConf - g_WinLowConf;
    const double gapP95 = percentile(g_GapRing, g_GapN, 0.95);
    const double warpP95 = percentile(g_WarpRing, g_WarpN, 0.95);
    g_LastKbps = (uint32_t)((bytes - g_LogBytes) * 8.0 / 1000.0 / secs);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] client 10s: vectors=%u/%u kbps=%.0f interp_used=%u interp_lowconf=%u interp_blend_fallback=%u gpu_ms=%.2f gap_p95=%.2f expected_ms=%.2f decode_err=%u static=%u",
                dWith, dWith + dWithout, (bytes - g_LogBytes) * 8.0 / 1000.0 / secs,
                dUsed, dLow, dBlend, g_Stats.gpuUsX100.load() / 100.0, gapP95, g_ExpectedGapMs,
                g_Stats.decodeErrors.load(), g_Stats.staticFrames.load());

    // §FLAT-FRUC-SRV-AUTO：client 端體驗判斷。只在 server 協力正在用、而且主機沒有自己停用時評估。
    // 兩個連續 10 秒窗口超標才停用（遲滯），停用後 60/180/300 秒再試（由 shouldRetryServerAssist 觸發）。
    if (!g_ClientAutoOff.load() && !g_HostAutoOff.load() && g_Expected.load()) {
        const uint32_t active = dUsed + dBlend;
        const double availability = (dWith + dWithout) ? (double)dWith / (double)(dWith + dWithout) : 1.0;
        const double outBudgetMs = g_ExpectedGapMs / 2.0;  // 2x 輸出時的每幀預算
        const char* why = nullptr;
        if (active >= 30 && gapP95 > g_ExpectedGapMs * 1.5) {
            why = "real frame interval p95 over 1.5x target";
        }
        else if (active >= 30 && warpP95 > outBudgetMs * 0.60) {
            why = "client warp GPU time over 60% of output frame budget";
        }
        else if (dWith + dWithout >= 100 && availability < 0.60) {
            why = "less than 60% of frames carried motion vectors";
        }
        if (why) {
            ++g_BadWindows;
            g_GoodWindows = 0;
            if (g_BadWindows >= 2) {
                g_ClientAutoOff.store(true);
                g_ClientReason.store(1);
                const int delayS = std::min(300, 60 * (1 << std::min(2, g_RetryCount)));
                ++g_RetryCount;
                g_RetryAtMs.store(now + (uint64_t)delayS * 1000);
                char detail[220];
                snprintf(detail, sizeof(detail),
                         u8"出幀間隔 p95 %.1f ms／目標 %.1f ms、補幀 GPU p95 %.2f ms／預算 %.2f ms、向量可用 %.0f%%、用向量 %u／退回 %u",
                         gapP95, g_ExpectedGapMs, warpP95, outBudgetMs, availability * 100.0, dUsed, dBlend);
                {
                    std::lock_guard<std::mutex> lk(g_AutoLock);
                    snprintf(g_AutoDetail, sizeof(g_AutoDetail), "%s", detail);
                }
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC-SRV] client auto-disabled server-assisted interpolation after 2 bad 10s windows (%s) - switching to Generic smoothly, retry in %d s",
                            detail, delayS);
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
    g_LogBytes = bytes;
}

} // namespace FlatMv
