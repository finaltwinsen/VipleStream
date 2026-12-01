// VipleStream §FLAT-FRUC-SRV：見 flatmvstore.h
#include "flatmvstore.h"
#include "flatmvwire.h"

#include <SDL.h>

#include <cstdio>
#include <mutex>

namespace FlatMv {

namespace {
std::atomic<bool> g_Expected{false};
std::atomic<bool> g_RequestedUnavailable{false};
std::atomic<int> g_UnavailableReason{static_cast<int>(UnavailableReason::None)};
std::atomic<int> g_Codec{-1};
std::atomic<uint32_t> g_FrucGpuUsX100{0};
std::atomic<uint32_t> g_LastKbps{0};
Stats g_Stats;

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
    g_Stats.gpuUsX100 = 0;
    g_LastLogMs = 0;
    g_LogWith = g_LogWithout = g_LogUsed = g_LogBlend = 0;
    g_LogBytes = 0;
    g_LastKbps = 0;
    g_FrucGpuUsX100 = 0;
    g_UnavailableReason.store(static_cast<int>(UnavailableReason::None));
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

void formatOverlay(char* out, int len)
{
    const uint32_t with = g_Stats.auWith.load();
    const uint32_t without = g_Stats.auWithout.load();
    const uint32_t used = g_Stats.used.load();
    const uint32_t blend = g_Stats.fallbackBlend.load();
    const uint64_t bytes = g_Stats.bytes.load();
    const double gpu = g_Stats.gpuUsX100.load() / 100.0;
    const uint32_t tot = with + without;
    if (with == 0) {
        snprintf(out, len,
                 u8"主機協力: 等待向量中 (已收 %u 幀無向量；若無向量將自動改用一般補幀)\n",
                 without);
        return;
    }
    snprintf(out, len,
             u8"主機協力: 收到向量 %u/%u 幀 (%.0f%%)、向量頻寬 %u kbps (%.1f KB/幀)\n"
             u8"  補幀 %u 張用向量、%u 張退回平均、每幀 GPU %.2f ms\n",
             with, tot, tot ? 100.0 * with / tot : 0.0, g_LastKbps.load(), with ? bytes / 1024.0 / with : 0.0,
             used, blend, gpu);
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
    const uint64_t bytes = g_Stats.bytes.load();
    const double secs = (now - g_LastLogMs) / 1000.0;
    const uint32_t dWith = with - g_LogWith, dWithout = without - g_LogWithout;
    g_LastKbps = (uint32_t)((bytes - g_LogBytes) * 8.0 / 1000.0 / secs);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC-SRV] client 10s: vectors=%u/%u kbps=%.0f interp_used=%u interp_blend_fallback=%u gpu_ms=%.2f decode_err=%u static=%u",
                dWith, dWith + dWithout, (bytes - g_LogBytes) * 8.0 / 1000.0 / secs,
                used - g_LogUsed, blend - g_LogBlend, g_Stats.gpuUsX100.load() / 100.0,
                g_Stats.decodeErrors.load(), g_Stats.staticFrames.load());
    g_LastLogMs = now;
    g_LogWith = with;
    g_LogWithout = without;
    g_LogUsed = used;
    g_LogBlend = blend;
    g_LogBytes = bytes;
}

} // namespace FlatMv
