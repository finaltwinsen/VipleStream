// VipleStream 2.0 §VR-PLAYER-BUF：影片模式的讀取、解碼、聲音、時鐘整條跑一次（真的 FFmpeg、真的 mediapipeline.cpp），
// 量「停幾次、停多久」「跳轉多久看到畫面」「聲音和影像差多少」。不開視窗、不出聲、不帶起 OpenXR。
//
// SDL 的音訊裝置由這支程式自己假扮（連結時不連 libSDL2）：一條執行緒照 48 kHz／1024 一批的節奏呼叫回呼，把拿到的聲音和
// 時刻記下來。呈現端是 playersession.cpp 那個迴圈的簡化版（--no-xr 的假 120 Hz 格點），跑完用 gen_clips.sh 的測試片段裡
// 「每整秒一聲、音高＝第幾秒」的聲音找出每一聲實際被聽到的時刻，和同一個影片時間的影像出現時刻相減＝影音偏移。
//
// 用法：pipeline_probe <檔案或網址> <播幾秒> [--audio 另一條音訊] [--start 秒] [--seek 第幾秒:跳到哪裡]… [--pause 第幾秒:停多久]…
//                      [--random 種子]（每 0.2～6 秒隨機跳轉或暫停；跑到剩 15 秒為止，最後那一段要能正常播）
//                      [--cert 憑證 --key 私鑰]（https＋配對憑證那條讀取路徑）[--no-audio] [--quiet]
//                      [--jump 內容第幾秒:時間戳多了幾秒]（jump_both.mkv：內容第 20 秒起時間戳多 67 秒）
//                      [--trace]（每一張晚了或丟掉的影像各印一行）
//                      [--live 片長]（§MEDIA-QUALITY：當成主機轉檔的串流：不跳轉、時間戳從 0 開始的要加上 --start）
// 最後一行是 RESULT …，給腳本比對。
#include "streaming/player/mediapipeline.h"
#include "streaming/player/playersync.h"

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

// ── 假的 SDL：只有 mediapipeline.cpp 用到的那幾個 ──
namespace {

struct Batch {
    uint64_t atNs;
    size_t first;  // 在 g_Pcm 裡的起點
    int frames;
};
SDL_AudioCallback g_Callback = nullptr;
void* g_User = nullptr;
int g_BatchFrames = 1024;
std::atomic<bool> g_DevPaused{true};
std::atomic<bool> g_DevStop{false};
std::thread g_DevThread;
std::vector<float> g_Pcm;       // 左聲道
std::vector<Batch> g_Batches;
bool g_Quiet = false;
uint64_t g_T0 = 0;

double since(uint64_t ns) { return static_cast<double>(static_cast<int64_t>(ns - g_T0)) / 1e9; }

void logLine(const char* level, const char* fmt, va_list ap)
{
    if (g_Quiet) {
        return;
    }
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    std::printf("  %7.3f %s %s\n", since(player::steadyNowNs()), level, buf);
}

void deviceThread()
{
    const uint64_t periodNs = static_cast<uint64_t>(g_BatchFrames) * 1000000000ull / 48000ull;
    uint64_t next = player::steadyNowNs();
    std::vector<float> buf(static_cast<size_t>(g_BatchFrames) * 2);
    while (!g_DevStop.load()) {
        next += periodNs;
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(next)));
        if (g_DevPaused.load()) {
            continue;
        }
        const uint64_t at = player::steadyNowNs();
        g_Callback(g_User, reinterpret_cast<uint8_t*>(buf.data()), static_cast<int>(buf.size() * sizeof(float)));
        g_Batches.push_back({at, g_Pcm.size(), g_BatchFrames});
        for (int i = 0; i < g_BatchFrames; i++) {
            g_Pcm.push_back(buf[static_cast<size_t>(i) * 2]);
        }
    }
}

}  // namespace

extern "C" {
void SDL_LogInfo(int, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    logLine("I", fmt, ap);
    va_end(ap);
}
void SDL_LogWarn(int, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    logLine("W", fmt, ap);
    va_end(ap);
}
int SDL_InitSubSystem(Uint32) { return 0; }
const char* SDL_GetError(void) { return "probe"; }
SDL_AudioDeviceID SDL_OpenAudioDevice(const char*, int, const SDL_AudioSpec* want, SDL_AudioSpec* have, int)
{
    *have = *want;
    g_Callback = want->callback;
    g_User = want->userdata;
    g_BatchFrames = want->samples;
    g_DevPaused = true;
    g_DevStop = false;
    g_DevThread = std::thread(deviceThread);
    return 2;
}
void SDL_PauseAudioDevice(SDL_AudioDeviceID, int pause) { g_DevPaused = pause != 0; }
void SDL_CloseAudioDevice(SDL_AudioDeviceID)
{
    g_DevStop = true;
    if (g_DevThread.joinable()) {
        g_DevThread.join();
    }
}
}

namespace {

struct Shown {
    double pts;
    uint64_t atNs;  // 排到的那一格的顯示時刻
};
struct Stop {
    double pos;
    uint64_t fromNs;
    uint64_t toNs;
};
struct Event {
    double at;
    double value;
};
struct SeekRec {
    double target;
    uint64_t atNs;
    uint64_t firstFrameNs;
    uint64_t clockNs;
};

// 修改前的 MediaPipeline 沒有這兩個函式：同一支測試程式兩邊都編得過，才能前後比對
template <class T>
auto pump(T& m, int) -> decltype(m.pumpBuffering(), void())
{
    m.pumpBuffering();
}
template <class T>
void pump(T&, long)
{
}
template <class T>
auto noticeOf(const T& m, int) -> decltype(m.bufferStatus(), std::string())
{
    const auto s = m.bufferStatus();
    if (!s.notice) {
        return {};
    }
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s need=%.1f rx=%.1f progress=%.0f%% ahead=%.1f/%.1f s", s.slow ? "TOO SLOW" : "buffering", s.needMbps,
                  s.rxMbps, s.progress * 100.0, s.aheadSec, s.targetSec);
    return buf;
}
template <class T>
std::string noticeOf(const T&, long)
{
    return {};
}
template <class T>
auto holding(const T& m, int) -> decltype(m.bufferStatus(), bool())
{
    return m.bufferStatus().holding;
}
template <class T>
bool holding(const T&, long)
{
    return false;
}

// 每整秒一聲：前 50 ms 的音高是 400＋40×(秒 mod 20) Hz、後 50 ms 是 400＋40×(秒 ÷ 20)。找出每一聲開始的時刻與它是第幾秒
struct Beep {
    uint64_t heardNs;
    int second;
};

std::vector<Beep> findBeeps()
{
    std::vector<Beep> out;
    const uint64_t latencyNs = static_cast<uint64_t>(g_BatchFrames) * 2ull * 1000000000ull / 48000ull;
    // 從 i 開始 n 個樣本的音高代碼（過零次數；頭尾各讓 5 ms 給編碼器的暫態）
    auto code = [](size_t i, size_t n) -> int {
        int cross = 0;
        for (size_t j = i + 241; j < i + n - 240; j++) {
            cross += (g_Pcm[j] >= 0.0f) != (g_Pcm[j - 1] >= 0.0f) ? 1 : 0;
        }
        const double hz = cross / 2.0 / (static_cast<double>(n - 480) / 48000.0);
        return static_cast<int>(std::lround((hz - 400.0) / 40.0));
    };
    size_t quiet = 48000;
    size_t b = 0;
    for (size_t i = 0; i + 4800 < g_Pcm.size(); i++) {
        if (std::fabs(g_Pcm[i]) < 0.15f) {
            quiet++;
            continue;
        }
        const bool onset = quiet > 9600;  // 前面至少 0.2 秒安靜
        quiet = 0;
        if (!onset) {
            continue;
        }
        // 這一聲被停頓切成兩半（中間夾了 10 ms 以上的靜音）：認不出是第幾秒，不算
        size_t gap = 0, longestGap = 0;
        for (size_t j = i; j < i + 4600; j++) {
            gap = std::fabs(g_Pcm[j]) < 0.02f ? gap + 1 : 0;
            longestGap = std::max(longestGap, gap);
        }
        const int lo = code(i, 2400), hi = code(i + 2400, 2400);
        if (longestGap > 480 || lo < 0 || lo > 19 || hi < 0 || hi > 19) {
            continue;  // 跳轉或片段切在一聲中間
        }
        while (b + 1 < g_Batches.size() && g_Batches[b + 1].first <= i) {
            b++;
        }
        out.push_back({g_Batches[b].atNs + latencyNs + static_cast<uint64_t>(i - g_Batches[b].first) * 1000000000ull / 48000ull, hi * 20 + lo});
    }
    return out;
}

}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 3) {
        std::fprintf(stderr, "usage: pipeline_probe <url> <seconds> [--start s] [--seek at:to] [--pause at:len] [--cert c --key k] [--no-audio] [--quiet]\n");
        return 2;
    }
    player::MediaOptions mo;
    mo.url = argv[1];
    const double runSec = std::atof(argv[2]);
    std::vector<Event> seeks, pauses;
    Event jump = {1e9, 0.0};
    bool trace = false;
    unsigned seed = 0;
    for (int i = 3; i < argc; i++) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        const char* colon = std::strchr(v, ':');
        if (a == "--start") { mo.startSec = std::atof(v); i++; }
        else if (a == "--audio") { mo.audioUrl = v; i++; }
        else if (a == "--random") { seed = static_cast<unsigned>(std::atoi(v)); i++; }
        else if (a == "--cert") { mo.tlsCertFile = v; i++; }
        else if (a == "--key") { mo.tlsKeyFile = v; i++; }
        else if (a == "--no-audio") { mo.enableAudio = false; }
        else if (a == "--live") { mo.liveStream = true; mo.durationHintSec = std::atof(v); i++; }  // §MEDIA-QUALITY：當成主機轉檔的串流（片長）
        else if (a == "--quiet") { g_Quiet = true; }
        else if (a == "--trace") { trace = true; }
        else if (a == "--jump" && colon != nullptr) {
            jump = {std::atof(v), std::atof(colon + 1)};
            i++;
        }
        else if ((a == "--seek" || a == "--pause") && colon != nullptr) {
            (a == "--seek" ? seeks : pauses).push_back({std::atof(v), std::atof(colon + 1)});
            i++;
        }
    }
    if (seed != 0) {
        // 固定的亂數列：同一個種子重跑是同一串操作
        auto next = [&seed]() { seed = seed * 1103515245u + 12345u; return static_cast<double>((seed >> 16) & 0x7fff) / 32768.0; };
        double seekAt = 1.0, pauseAt = 4.0;
        while (seekAt < runSec - 15.0) {
            seeks.push_back({seekAt, std::floor(next() * 100.0)});
            seekAt += next() < 0.4 ? 0.2 + next() * 0.5 : 1.0 + next() * 5.0;
        }
        while (pauseAt < runSec - 20.0) {
            pauses.push_back({pauseAt, 0.3 + next() * 2.0});
            pauseAt += 4.0 + next() * 6.0;
        }
    }
    g_T0 = player::steadyNowNs();
    player::MediaPipeline m;
    std::string err;
    if (!m.open(mo, &err)) {
        std::printf("RESULT open-failed %s\n", err.c_str());
        return 1;
    }
    std::printf("opened in %.2f s: %s\n", since(player::steadyNowNs()), m.describe().c_str());

    playersync::Grid g;
    g.periodNs = 8333333;
    g.wakeNs = player::steadyNowNs();
    g.displayNs = g.wakeNs + 27000000;
    playersync::Lock lock;
    std::vector<Shown> shown;
    std::vector<Stop> stops;
    std::vector<SeekRec> seekRecs;
    uint64_t dropped = 0, late = 0;
    int lastSerial = -1;
    bool clockWas = false, ended = false;
    uint64_t stoppedSince = 0;
    double stoppedPos = 0.0;
    uint64_t pauseUntil = 0;
    double pausedTotal = 0.0;
    std::string lastNotice;
    uint64_t noticeAt = 0;
    int noticeCount = 0, slowCount = 0;
    double tailFrom = -1.0;  // 剩最後 10 秒時播到哪裡：看得出最後有沒有正常在播
    const uint64_t t0 = player::steadyNowNs();
    while (true) {
        const uint64_t now = player::steadyNowNs();
        const double elapsed = static_cast<double>(now - t0) / 1e9;
        if (elapsed >= runSec) {
            break;
        }
        if (tailFrom < 0.0 && elapsed >= runSec - 10.0) {
            tailFrom = m.position();
        }
        if (!seeks.empty() && elapsed >= seeks.front().at) {
            std::printf("  %7.3f > seek to %.2f (was %.2f)\n", since(now), seeks.front().value, m.position());
            m.seek(seeks.front().value);
            seekRecs.push_back({seeks.front().value, now, 0, 0});
            seeks.erase(seeks.begin());
            clockWas = false;
            stoppedSince = 0;
            ended = false;
        }
        if (!pauses.empty() && elapsed >= pauses.front().at) {
            std::printf("  %7.3f > pause %.1f s at %.2f\n", since(now), pauses.front().value, m.position());
            m.setPaused(true);
            pauseUntil = now + static_cast<uint64_t>(pauses.front().value * 1e9);
            pausedTotal += pauses.front().value;
            pauses.erase(pauses.begin());
        }
        if (pauseUntil != 0 && now >= pauseUntil) {
            pauseUntil = 0;
            m.setPaused(false);
            std::printf("  %7.3f > resume\n", since(now));
        }
        pump(m, 0);
        const std::string fatal = m.fatalError();
        if (!fatal.empty()) {
            std::printf("  %7.3f fatal: %s\n", since(now), fatal.c_str());
            break;
        }
        // 時鐘有沒有在走：停下來的每一段
        uint64_t dummy = 0;
        const double pos = m.position();
        const bool running = m.mediaToSteady(pos, &dummy);
        if (!ended && m.finished()) {
            ended = true;
            std::printf("  %7.3f reached the end at %.2f s\n", since(now), pos);
            if (stoppedSince != 0) {
                stops.push_back({stoppedPos, stoppedSince, now});
                stoppedSince = 0;
            }
            break;
        }
        if (running && !clockWas) {
            if (!seekRecs.empty() && seekRecs.back().clockNs == 0) {
                seekRecs.back().clockNs = now;
            }
            if (stoppedSince != 0) {
                stops.push_back({stoppedPos, stoppedSince, now});
                stoppedSince = 0;
            }
        }
        else if (!running && clockWas && !m.paused()) {
            stoppedSince = now;
            stoppedPos = pos;
        }
        clockWas = running;
        if (m.paused()) {
            stoppedSince = 0;
        }
        const std::string notice = m.paused() ? std::string() : noticeOf(m, 0);
        if (notice.empty() != lastNotice.empty() || (!notice.empty() && now - noticeAt > 2000000000ull)) {
            std::printf("  %7.3f ~ notice: %s\n", since(now), notice.empty() ? "(none)" : notice.c_str());
            noticeAt = now;
            if (!notice.empty() && lastNotice.empty()) {
                noticeCount++;
                slowCount += notice.compare(0, 8, "TOO SLOW") == 0 ? 1 : 0;
            }
            lastNotice = notice;
        }

        while (g.wakeNs + g.periodNs <= now) {
            g.wakeNs += g.periodNs;
            g.displayNs += g.periodNs;
        }
        double pts = 0.0, npts = 0.0;
        int serial = 0;
        bool haveNext = false;
        if (!m.peekVideo(&pts, &serial, &haveNext, &npts)) {
            m.waitVideo(4);
            continue;
        }
        if (serial != lastSerial) {
            lastSerial = serial;
            lock.reset();
            if (!seekRecs.empty() && seekRecs.back().firstFrameNs == 0) {
                seekRecs.back().firstFrameNs = now;
            }
        }
        if (m.paused()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        uint64_t td = 0, ntd = 0;
        if (!m.mediaToSteady(pts, &td)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (haveNext && !m.mediaToSteady(npts, &ntd)) {
            haveNext = false;
        }
        if (!m.info().hasAudio && td + 250000000ull < now) {
            m.rebaseVideoClock(pts, now + 3 * g.periodNs + g.aheadNs());
            lock.reset();
            continue;
        }
        uint64_t waitUntil = 0;
        const playersync::Action a = playersync::decide(g, td, haveNext, ntd, now, &waitUntil, playersync::kRenderBudgetNs, &lock, pts, npts);
        if (a == playersync::Action::Wait) {
            const uint64_t w = waitUntil > now ? waitUntil - now : 0;
            std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(w, 4000000ull)));
            continue;
        }
        const playersync::Plan p = playersync::plan(g, td, now, playersync::kRenderBudgetNs, &lock, pts);
        if (trace && (a == playersync::Action::Drop || p.late)) {
            std::printf("  %7.3f %s pts=%.3f due %+.1f ms slot %+.1f ms\n", since(now), a == playersync::Action::Drop ? "drop" : "late", pts,
                        static_cast<double>(static_cast<int64_t>(td - now)) / 1e6, static_cast<double>(static_cast<int64_t>(p.slotDisplayNs - now)) / 1e6);
        }
        if (a == playersync::Action::Drop) {
            m.dropVideo();
            dropped++;
            continue;
        }
        AVFrame* f = m.takeVideo();
        av_frame_free(&f);
        shown.push_back({pts, p.slotDisplayNs});
        lock.update(p.slotDisplayNs, pts);
        late += p.late ? 1 : 0;
    }
    const uint64_t t1 = player::steadyNowNs();
    if (stoppedSince != 0) {
        stops.push_back({stoppedPos, stoppedSince, t1});
    }
    const double endPos = m.position();
    const bool stillHolding = holding(m, 0);
    m.close();

    // ── 報告 ──
    double stopTotal = 0.0, longest = 0.0;
    int stopCount = 0;
    for (const Stop& s : stops) {
        const double len = static_cast<double>(s.toNs - s.fromNs) / 1e9;
        if (len < 0.03) {
            continue;  // 時鐘在兩次回呼之間重新對時
        }
        stopCount++;
        stopTotal += len;
        longest = std::max(longest, len);
        if (stopCount <= 40) {
            std::printf("stop #%d at %.2f s (t=%.2f) for %.2f s\n", stopCount, s.pos, since(s.fromNs), len);
        }
    }
    for (const SeekRec& s : seekRecs) {
        std::printf("seek to %.2f: first frame %.0f ms, playing %.0f ms\n", s.target,
                    s.firstFrameNs != 0 ? static_cast<double>(s.firstFrameNs - s.atNs) / 1e6 : -1.0,
                    s.clockNs != 0 ? static_cast<double>(s.clockNs - s.atNs) / 1e6 : -1.0);
    }
    double worst = 0.0;
    int matched = 0, unmatched = 0;
    // 畫面最久多久沒換（暫停與最後一張到結束都算）：時鐘在走但沒有影像可以放時，stops 看不出來
    double freeze = static_cast<double>(t1 - (shown.empty() ? t0 : std::min(t1, shown.back().atNs))) / 1e9;
    for (size_t i = 1; i < shown.size(); i++) {
        freeze = std::max(freeze, static_cast<double>(static_cast<int64_t>(shown[i].atNs - shown[i - 1].atNs)) / 1e9);
    }
    for (const Beep& b : mo.enableAudio ? findBeeps() : std::vector<Beep>()) {
        // 同一個影片時間的影像（跳轉過的話取離這一聲最近的那一次）
        const Shown* best = nullptr;
        const double want = b.second + (b.second >= jump.at ? jump.value : 0.0);
        for (const Shown& s : shown) {
            if (std::fabs(s.pts - want) > 0.021) {
                continue;
            }
            if (best == nullptr || std::llabs(static_cast<int64_t>(s.atNs - b.heardNs)) < std::llabs(static_cast<int64_t>(best->atNs - b.heardNs))) {
                best = &s;
            }
        }
        if (best == nullptr) {
            unmatched++;
            std::printf("beep %d s heard at t=%.3f: no picture of that moment was shown\n", b.second, since(b.heardNs));
            continue;
        }
        const double av = static_cast<double>(static_cast<int64_t>(b.heardNs - best->atNs)) / 1e6;
        matched++;
        worst = std::max(worst, std::fabs(av));
        if (!g_Quiet || std::fabs(av) > 60.0) {
            std::printf("beep %d s heard at t=%.3f: audio - video = %+.0f ms\n", b.second, since(b.heardNs), av);
        }
    }
    std::printf("RESULT played=%.2f/%.2f s stops=%d stopTotal=%.2f s longest=%.2f s frames=%zu dropped=%llu late=%llu "
                "beeps=%d unmatched=%d worstAv=%.0f ms notices=%d slow=%d ended=%d holding=%d tail=%.1f s freeze=%.2f s\n",
                endPos - mo.startSec, static_cast<double>(t1 - t0) / 1e9 - pausedTotal, stopCount, stopTotal, longest, shown.size(),
                static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(late), matched, unmatched, worst, noticeCount, slowCount,
                ended ? 1 : 0, stillHolding ? 1 : 0, tailFrom >= 0.0 ? endPos - tailFrom : 0.0, freeze);
    return 0;
}
