// §FRUC-SESSION：狀態機接在真的 flatmvstore.cpp 上。假時鐘、假 SDL（fruc_retry_gate/SDL.h），主機由測試扮演：
// 照 evaluateFrame() 要的幀率送畫面，完整幀率時停算向量。看 10 秒窗、改幀率、旗標清除有沒有接對。
#include "flatmvstore.h"
#include "flatmvwire.h"
#include <SDL.h>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

uint64_t g_FakeMs = 1000;
std::vector<std::string> g_Logs;

using FrucSession::Reason;
using FrucSession::State;

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

namespace {
const uint8_t kSlice[] = {0, 0, 0, 1, 0x02, 0x01, 0xAA, 0xBB, 0xCC};  // 假的 HEVC slice

std::vector<uint8_t> makeAu(bool vectors, bool hostOff)
{
    std::vector<uint8_t> au(kSlice, kSlice + sizeof(kSlice));
    if (!vectors && !hostOff) {
        return au;
    }
    flat_mv_wire::header_t h{};
    h.version = flat_mv_wire::k_version;
    h.flags = hostOff ? flat_mv_wire::k_flag_static | flat_mv_wire::k_flag_host_off : 0;
    h.cell_log2 = 4;
    h.step_q3 = 8;
    h.grid_w = 4;
    h.grid_h = 3;
    h.src_w = 64;
    h.src_h = 48;
    std::vector<int16_t> qx(12, 1), qy(12, -1);
    std::vector<uint8_t> body, nal;
    flat_mv_wire::encode(h, hostOff ? nullptr : qx.data(), hostOff ? nullptr : qy.data(), body);
    flat_mv_wire::wrap_sei(1, body, nal);
    au.insert(au.end(), nal.begin(), nal.end());
    return au;
}

struct Stream {
    int uiFps;
    int hostFps;            // 主機實際在送的
    int openFps;
    int nextFps = 0;        // client 要的新幀率，300 ms 後才換過去（真的主機也要這段時間）
    uint64_t switchAtMs = 0;
    uint32_t frame = 1;
    bool hostOff = false;   // 主機太忙
    double shownFrac = 1;   // 這台裝置畫得出收到的幾成
    double gapScale = 1;    // 畫面間隔放大（顯示跟不上）
    double warpMs = 1;
    bool paused = false;
    int playRatio = 0;
    bool resourcesOk = true;
    double decodeFps = 0;   // 解碼執行緒最多吃得下多少；0＝都來得及。來不及的留在佇列（上限照 common-c 的 240）
    int burst = 1;          // 幾張一起到
    int overflows = 0;
    struct Queued { uint32_t frame; uint64_t arrivedMs; bool vectors, hostOff; double gap; };
    std::deque<Queued> queue;
    double nextDecode = 0;
    uint64_t lastDecodeMs = 0;
    std::vector<int> requests;
    std::vector<Reason> notices;
    FlatMv::FrameDecision last;

    Stream(int ui, int host, bool negotiated = true) : uiFps(ui), hostFps(host), openFps(host)
    {
        g_Logs.clear();
        FlatMv::beginHostRatio(ui, host, true);
        FlatMv::setExpected(negotiated, 1);
    }
    void run(double secs)
    {
        const uint64_t end = g_FakeMs + (uint64_t)(secs * 1000);
        double next = (double)g_FakeMs, credit = 0;
        FlatMv::FrameFacts facts;
        while (g_FakeMs < end) {
            g_FakeMs++;
            decode(facts, credit);
            if ((double)g_FakeMs < next) {
                continue;
            }
            if (nextFps > 0 && g_FakeMs >= switchAtMs) {
                hostFps = nextFps;
                nextFps = 0;
            }
            const double gap = 1000.0 / hostFps;
            next += gap * burst;
            const bool suspended = hostFps * 4 >= openFps * 7;  // 新主機：完整幀率時停算、也不送「已停用」
            for (int i = 0; i < burst; i++) {
                queue.push_back({frame++, g_FakeMs, !suspended && !hostOff, !suspended && hostOff, gap});
            }
            if (queue.size() > 240) {
                queue.clear();
                overflows++;
            }
        }
    }
    // 解碼執行緒：取得出來的那幾張
    void decode(FlatMv::FrameFacts& facts, double& credit)
    {
        while (!queue.empty() && (decodeFps <= 0 || (double)g_FakeMs >= nextDecode)) {
            const Queued q = queue.front();
            queue.pop_front();
            double gap = q.gap;
            if (decodeFps > 0) {
                nextDecode = std::max(nextDecode, (double)g_FakeMs - 1) + 1000.0 / decodeFps;
                gap = lastDecodeMs > 0 ? (double)(g_FakeMs - lastDecodeMs) : 0;
            }
            lastDecodeMs = g_FakeMs;
            std::vector<uint8_t> au = makeAu(q.vectors, q.hostOff);
            const int len = FlatMv::stripAccessUnit(au.data(), (int)au.size(), q.frame, q.frame, q.arrivedMs * 1000ull);
            CHECK(len == (int)sizeof(kSlice));
            credit += shownFrac;
            if (credit >= 1) {
                credit -= 1;
                facts.realGapMs = gap * gapScale;
                facts.warpMs = warpMs;
                facts.userPaused = paused;
                facts.playRatio = playRatio;
                facts.resourcesOk = resourcesOk;
                apply(FlatMv::evaluateFrame(facts));
                FlatMv::Field f;
                facts.gotVector = FlatMv::take((int64_t)q.frame, f) &&
                                  !(f.flags & (flat_mv_wire::k_flag_host_off | flat_mv_wire::k_flag_reset));
                if (last.interpolate) {
                    facts.gotVector ? FlatMv::stats().used++ : FlatMv::stats().fallbackBlend++;
                }
            }
        }
    }
    void apply(const FlatMv::FrameDecision& d)
    {
        last = d;
        if (d.requestFps > 0) {
            requests.push_back(d.requestFps);
            nextFps = d.requestFps;
            switchAtMs = g_FakeMs + 300;
        }
        if (d.notify != Reason::NoReason) {
            notices.push_back(d.notify);
        }
    }
};

// 浮層的狀態行，去掉「狀態: 」與換行
std::string stateLine()
{
    char buf[512];
    FlatMv::formatState(buf, sizeof(buf));
    std::string s = buf;
    const std::string head = u8"狀態: ";
    CHECK(s.compare(0, head.size(), head) == 0 && !s.empty() && s.back() == '\n');
    return s.substr(head.size(), s.find('\n') - head.size());
}

std::string dataLines()
{
    char buf[512];
    FlatMv::formatOverlay(buf, sizeof(buf));
    return buf;
}

int countLog(const char* needle)
{
    int n = 0;
    for (const auto& l : g_Logs) {
        n += l.find(needle) != std::string::npos ? 1 : 0;
    }
    return n;
}

void testNormalAndHostBusy()
{
    Stream s(120, 60);
    CHECK(FlatMv::hostFps() == 60 && FlatMv::interpolationState() == State::Waiting);
    s.run(35);
    CHECK(FlatMv::interpolationState() == State::Running && s.last.interpolate && s.requests.empty() && s.notices.empty());
    CHECK(countLog("state waiting -> running (reason=none, host fps 60)") == 1);
    CHECK(countLog("over the limit") == 0 && countLog("client 10s:") == 3);

    // 主機太忙：改收完整幀率、提示一次，之後主機恢復也不改回來
    s.hostOff = true;
    s.run(1);
    CHECK(FlatMv::interpolationState() == State::StoppedFull && FlatMv::interpolationReason() == Reason::HostBusy);
    CHECK((s.requests == std::vector<int>{120}) && (s.notices == std::vector<Reason>{Reason::HostBusy}) && FlatMv::hostFps() == 120);
    CHECK(countLog("state running -> stopped_full (reason=host_busy, host fps 60 -> 120, change #1)") == 1);
    s.hostOff = false;
    // 窗從停補那一刻重新算起，不接著算原本那一窗剩下的 4 秒
    s.run(8.5);
    CHECK(countLog("client 10s:") == 3);
    s.run(36.5);
    CHECK(countLog("client 10s:") == 7);
    CHECK(s.requests.size() == 1 && !s.last.interpolate && countLog("over the limit") == 0);
    CHECK(!FlatMv::clientAutoDisabled());

    // 關再開：關的時候已經是完整幀率；開了改回半幀，留下來的「主機已停用」不能擋住恢復
    CHECK(FlatMv::hostAutoDisabled());
    s.paused = true;
    s.run(1);
    CHECK(FlatMv::interpolationState() == State::UserPaused && FlatMv::userPaused() && s.requests.size() == 1);
    s.paused = false;
    s.run(1);
    CHECK(FlatMv::interpolationState() == State::Running && s.last.interpolate && !FlatMv::userPaused());
    CHECK((s.requests == std::vector<int>{120, 60}) && s.notices.size() == 1);
    CHECK(countLog("host fps 120 -> 60, change #2") == 1);
    s.run(30);
    CHECK(FlatMv::interpolationState() == State::Running && s.requests.size() == 2);
}

void testNoVectors()
{
    Stream s(120, 60);
    s.openFps = 1;  // 這台主機一直不附向量
    s.run(1.9);
    CHECK(FlatMv::interpolationState() == State::Waiting && s.last.interpolate);
    s.run(0.3);
    CHECK((s.requests == std::vector<int>{120}) && (s.notices == std::vector<Reason>{Reason::NoVectors}));
}

void testRenderSlow()
{
    { // 補幀拖累：停補後一窗正常 → 完整幀率
        Stream s(120, 60);
        s.run(1);
        s.gapScale = 1.8;
        s.run(20);
        CHECK(FlatMv::interpolationState() == State::Observing && s.requests.empty() && !s.last.interpolate);
        CHECK(countLog("over the limit (reason=render_slow, state=running)") == 2);
        s.gapScale = 1;
        s.run(11);
        CHECK(FlatMv::interpolationState() == State::StoppedFull && FlatMv::interpolationReason() == Reason::RenderSlow);
        CHECK((s.requests == std::vector<int>{120}) && (s.notices == std::vector<Reason>{Reason::RenderSlow}));
        // 完整幀率跟不上：兩窗後退回半幀，之後不再動
        s.gapScale = 2;
        s.shownFrac = 0.7;
        s.run(9);
        CHECK(s.requests.size() == 1);
        s.run(12);
        CHECK(FlatMv::interpolationState() == State::StoppedHalf && (s.requests == std::vector<int>{120, 60}));
        CHECK(s.notices.size() == 2 && s.notices[1] == Reason::CannotKeepUp);
        s.run(45);
        CHECK(FlatMv::interpolationState() == State::StoppedHalf && s.requests.size() == 2);
    }
    for (const double fps : {70.0, 85.0, 95.0}) {
        // 解碼吃不下完整幀率：收到的變少是本機造成的，不能當成主機送得慢。不退回半幀的話佇列會一直堆、一直清
        Stream s(120, 60);
        s.decodeFps = fps;
        s.run(3);
        s.hostOff = true;
        s.run(25);
        CHECK(FlatMv::interpolationState() == State::StoppedHalf && (s.requests == std::vector<int>{120, 60}));
        CHECK(countLog("frames arrive slower") == 0);
        s.overflows = 0;
        s.run(60);
        CHECK(s.overflows == 0 && s.queue.size() < 5 && s.requests.size() == 2);
    }
    for (const int variant : {0, 1}) {
        // 解碼跟得上：兩張一起到，或內容本來就只有八成幀率又兩張一起到，都留在完整幀率
        Stream s(120, 60);
        s.decodeFps = 1000;
        s.run(3);
        s.hostOff = true;
        s.run(1);
        s.burst = 2;
        if (variant == 1) {
            s.hostFps = 96;
        }
        s.run(60);
        CHECK(FlatMv::interpolationState() == State::StoppedFull && s.requests.size() == 1);
    }
    { // 停補後 120 fps 在 144 Hz 上：間隔的 p95 超過 1.5 倍，但沒有少畫，不退回半幀
        Stream s(120, 60);
        s.run(1);
        s.hostOff = true;
        s.run(1);
        s.gapScale = 1.67;
        s.run(40);
        CHECK(FlatMv::interpolationState() == State::StoppedFull && s.requests.size() == 1);
    }
}

void testWarpTooSlow()
{
    Stream s(120, 60);
    s.run(1);
    s.warpMs = 12;           // 預算 16.7 的七成
    s.run(20);
    CHECK(FlatMv::interpolationState() == State::StoppedFull && FlatMv::interpolationReason() == Reason::WarpTooSlow);
    CHECK((s.requests == std::vector<int>{120}) && !FlatMv::clientAutoDisabled());
}

void testTriple()
{
    Stream s(120, 40);
    CHECK(FlatMv::hostFps() == 40 && FlatMv::tripleHostFps() == 40);
    s.run(2);                // playRatio 0＝不知道：照談好的三倍，不可以多要一次
    CHECK(s.requests.empty() && FlatMv::interpolationState() == State::Running);
    s.playRatio = 3;
    s.run(1);
    FlatMv::setGpuLimited(true);
    s.playRatio = 2;         // 渲染器降成兩倍
    s.run(1);
    CHECK((s.requests == std::vector<int>{60}) && s.last.interpolate && FlatMv::mayReturnToTriple());
    CHECK(countLog("host fps 40 -> 60, change #1 with ratio=2x (state=running)") == 1);
    s.playRatio = 0;         // 渲染器重建：這一場降過級，接著用兩倍
    s.run(1);
    CHECK(s.requests.size() == 1);
    s.paused = true;
    s.run(1);
    s.paused = false;
    s.run(1);
    CHECK((s.requests == std::vector<int>{60, 120, 60}));
    FlatMv::setGpuLimited(false);

    // 三倍降成兩倍：狀態沒變、只換幀率，10 秒窗也要從頭算
    Stream t(120, 40);
    t.playRatio = 3;
    t.run(8);
    t.playRatio = 2;
    t.run(9);
    CHECK(countLog("client 10s:") == 0);
    t.run(2);
    CHECK(countLog("client 10s:") == 1);
}

void testStopAtInit()
{
    { // 解碼器初始化時就知道渲染器不會補幀
        Stream s(60, 30);
        const FlatMv::FrameDecision d = FlatMv::stopInterpolation(Reason::RendererCannot, true);
        CHECK(d.changed && !d.interpolate && d.requestFps == 60 && d.notify == Reason::RendererCannot);
        CHECK(FlatMv::interpolationState() == State::StoppedFull && FlatMv::hostFps() == 60);
        CHECK(FlatMv::stopInterpolation(Reason::RendererCannot, true).requestFps == 0);
        s.hostFps = 60;
        s.run(30);
        CHECK(!s.last.interpolate && s.requests.empty() && s.notices.empty());
    }
    { // 主機開場就送完整幀率（目標低於 60 fps）：停補不改幀率
        Stream s(30, 30);
        const FlatMv::FrameDecision d = FlatMv::stopInterpolation(Reason::InitFailed, true);
        CHECK(d.changed && d.requestFps == 0 && d.notify == Reason::InitFailed && FlatMv::hostFps() == 30);
    }
    { // 沒有談成：什麼都不做
        Stream s(120, 60, false);
        const FlatMv::FrameDecision d = FlatMv::stopInterpolation(Reason::RendererCannot, true);
        const FlatMv::FrameDecision e = FlatMv::evaluateFrame({});
        CHECK(!d.changed && d.requestFps == 0 && d.notify == Reason::NoReason);
        CHECK(!e.changed && e.requestFps == 0 && !e.interpolate && FlatMv::interpolationState() == State::NotPlanned);
        CHECK(FlatMv::hostFps() == 60);
    }
}

void testOverlay()
{
    // 每種狀態在浮層上要分得出來；停補時不印向量統計
    FlatMv::setPlanned(true);
    Stream s(120, 60);
    s.openFps = 1;  // 先不送向量
    s.run(1);
    CHECK(stateLine() == u8"等待主機資料" && dataLines().find(u8"補幀資料: 還沒收到") == 0);
    s.openFps = 60;
    s.run(1);
    CHECK(stateLine() == u8"已啟用 2x" && dataLines().find(u8"補幀資料: 收到向量") == 0);
    FlatMv::setEffectiveRatio(3);
    CHECK(stateLine() == u8"已啟用 3x");
    FlatMv::setEffectiveRatio(2);

    s.paused = true;
    s.run(1);
    CHECK(stateLine() == u8"已暫停 (Ctrl+Alt+Shift+F 恢復)" && dataLines().empty());
    s.paused = false;
    s.run(1);
    CHECK(stateLine() == u8"已啟用 2x");

    s.gapScale = 1.8;
    s.run(21);
    CHECK(FlatMv::interpolationState() == State::Observing && stateLine() == u8"暫停中（這台裝置來不及補幀，觀察 10 秒）");
    s.shownFrac = 0.7;
    s.run(11);
    CHECK(FlatMv::interpolationState() == State::StoppedHalf && stateLine() == u8"未使用（這台裝置跟不上）" && dataLines().empty());

    Stream t(120, 60);
    t.run(1);
    t.hostOff = true;
    t.run(1);
    CHECK(stateLine() == u8"未使用（主機太忙），收完整幀率" && dataLines().empty());
    char buf[512];
    FlatMv::formatState(buf, sizeof(buf));
    CHECK(strstr(buf, u8"\n  主機向量計算 ") != nullptr);  // 主機量到的數字在下一行

    // 開場前就放棄；沒開補幀
    Stream u(120, 120, false);
    FlatMv::setPlanned(false);
    FlatMv::setDropReason(Reason::HostTooOld);
    CHECK(stateLine() == u8"未使用（主機版本太舊），收完整幀率" && dataLines().empty());
    FlatMv::setDropReason(Reason::NoReason);
    CHECK(stateLine() == u8"未啟用" && dataLines().empty());
    // 每個會停補的原因都要有自己的字
    for (int r = (int)Reason::HostUnsupported; r <= (int)Reason::CannotKeepUp; r++) {
        FlatMv::setDropReason((Reason)r);
        CHECK(stateLine().find(u8"未啟用") == std::string::npos);
    }
    FlatMv::setDropReason(Reason::NoReason);
}

void testCodecWithoutVectors()
{
    // 沒有向量的編碼：協商結果不改，停補由解碼器呼叫 stopInterpolation()
    Stream s(120, 60);
    FlatMv::setCodec(-1);
    CHECK(FlatMv::expected() && FlatMv::codec() == -1 && FlatMv::interpolationState() == State::Waiting);
    CHECK(countLog("no motion vectors for this codec") == 1);
    CHECK(FlatMv::stopInterpolation(Reason::PyroWave, true).requestFps == 120 && FlatMv::expected());
}

void testOldEntry()
{
    // 還沒換過來的渲染器用的舊入口：兩倍場次照舊什麼都不送
    Stream s(120, 60);
    CHECK(FlatMv::changeHostRatio(1) == 0 && FlatMv::changeHostRatio(3) == 0 && FlatMv::changeHostRatio(2) == 0);
    CHECK(FlatMv::tripleHostFps() == 0 && FlatMv::hostFps() == 60);
    FlatMv::setPlanned(true);
    FlatMv::setDropReason(Reason::PyroWave);
    CHECK(FlatMv::planned() && FlatMv::dropReason() == Reason::PyroWave);
    FlatMv::setPlanned(false);
    FlatMv::setDropReason(Reason::NoReason);
    CHECK(!FlatMv::planned() && FlatMv::dropReason() == Reason::NoReason);
}
}

int main()
{
    testNormalAndHostBusy();
    testNoVectors();
    testRenderSlow();
    testWarpTooSlow();
    testTriple();
    testStopAtInit();
    testOverlay();
    testCodecWithoutVectors();
    testOldEntry();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
