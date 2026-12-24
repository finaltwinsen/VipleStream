// 補幀中「收到的幀本來就慢」要跟本機慢分開（§FRUC-SRV-AUTO-SPLIT）：假時鐘＋真的 flatmvstore.cpp。
// 驗：(1) 收到的幀本來就慢（內容只有這麼多張、主機或網路慢）→ 不停補，只在轉變時各記一行；
//     (2) 收幀準時、本機繪製慢 → 先停補觀察；(3) 收幀慢、同時補幀 GPU 成本超標 → 照樣停補，而且不會自己恢復。
// 其餘的狀態轉移在 tests/fruc_session。
#include "flatmvstore.h"
#include "flatmvwire.h"
#include <SDL.h>
#include <cstdio>
#include <string>
#include <vector>

using FrucSession::Reason;
using FrucSession::State;

uint64_t g_FakeMs = 1000;
std::vector<std::string> g_Logs;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL line %d: %s\n", __LINE__, #c); fails++; } else { std::printf("  ok   %s\n", #c); } } while (0)

static std::vector<uint8_t> make_au()
{
    flat_mv_wire::header_t h{};
    h.version = flat_mv_wire::k_version;
    h.flags = 0;
    h.cell_log2 = 4;
    h.step_q3 = 8;
    h.grid_w = 4;
    h.grid_h = 3;
    h.src_w = 64;
    h.src_h = 48;
    std::vector<int16_t> qx(12, 1), qy(12, -1);
    std::vector<uint8_t> body, nal;
    flat_mv_wire::encode(h, qx.data(), qy.data(), body);
    flat_mv_wire::wrap_sei(1, body, nal);
    // 前面是一個假的 HEVC slice NAL（start code + type 1），向量 SEI 照 server 的做法接在最後
    const uint8_t slice[] = {0, 0, 0, 1, 0x02, 0x01, 0xAA, 0xBB, 0xCC};
    std::vector<uint8_t> au(slice, slice + sizeof(slice));
    au.insert(au.end(), nal.begin(), nal.end());
    return au;
}

static int g_Requests = 0;  // 請主機改幀率的次數

// 設定 60 fps、主機送 30 的一場
static void begin()
{
    g_Logs.clear();
    g_Requests = 0;
    FlatMv::beginHostRatio(60, 30, true);
    FlatMv::setExpected(true, 1);
}

// 模擬 secs 秒：每 gapMs 收一張帶向量的 AU 並顯示，本機出幀間隔 realGapMs
static void run(double secs, double gapMs, double realGapMs, uint32_t& frame, double warpMs = 0.5)
{
    const std::vector<uint8_t> au = make_au();
    const uint64_t end = g_FakeMs + (uint64_t)(secs * 1000);
    double nextAu = (double)g_FakeMs;
    while (g_FakeMs < end) {
        g_FakeMs += 1;
        if ((double)g_FakeMs < nextAu) {
            continue;
        }
        nextAu += gapMs;
        std::vector<uint8_t> copy = au;
        FlatMv::stripAccessUnit(copy.data(), (int)copy.size(), frame, frame, g_FakeMs * 1000ull);
        FlatMv::Field fld;
        FlatMv::FrameFacts facts;
        facts.gotVector = FlatMv::take((int64_t)frame, fld);
        facts.realGapMs = realGapMs;
        facts.warpMs = warpMs;
        const FlatMv::FrameDecision d = FlatMv::evaluateFrame(facts);
        if (d.interpolate && facts.gotVector) {
            FlatMv::stats().used++;  // 同 d3d11va／vkfruc：補幀用到這張的向量
        }
        g_Requests += d.requestFps > 0 ? 1 : 0;
        frame++;
    }
}

static int count_log(const char* needle)
{
    int n = 0;
    for (auto& l : g_Logs) {
        n += l.find(needle) != std::string::npos ? 1 : 0;
    }
    return n;
}

int main()
{
    uint32_t frame = 1;
    std::printf("== 情境 A：網路慢（收幀間隔 66 ms，目標 33 ms）\n");
    begin();
    run(12, 33.3, 33.3, frame);  // 先正常 12 秒
    CHECK(FlatMv::interpolationState() == State::Running);
    run(60, 66.7, 66.7, frame);  // 收幀變慢一分鐘：不停補，記一行
    CHECK(FlatMv::interpolationState() == State::Running && g_Requests == 0);
    CHECK(count_log("frames arrive slower than the target") == 1);
    run(30, 33.3, 33.3, frame);  // 恢復準時
    CHECK(FlatMv::interpolationState() == State::Running);
    CHECK(count_log("frames arrive on time again") == 1);

    std::printf("== 情境 B：本機繪製慢（收幀準時，出幀間隔 66 ms）：停補觀察，主機幀率先不動\n");
    begin();
    run(12, 33.3, 33.3, frame);
    run(25, 33.3, 66.7, frame);
    CHECK(FlatMv::interpolationState() == State::Observing && FlatMv::interpolationReason() == Reason::RenderSlow);
    CHECK(g_Requests == 0 && count_log("frames arrive slower than the target") == 0);

    std::printf("== 情境 C：收幀慢，補幀 GPU 成本也超標：照樣停補\n");
    begin();
    run(12, 33.3, 33.3, frame);
    run(25, 66.7, 66.7, frame, 31.0);
    CHECK(FlatMv::interpolationState() == State::StoppedFull && FlatMv::interpolationReason() == Reason::WarpTooSlow);
    CHECK(g_Requests == 1 && FlatMv::hostFps() == 60);
    run(120, 16.7, 16.7, frame);  // 之後一切正常也不自己恢復
    CHECK(FlatMv::interpolationState() == State::StoppedFull && g_Requests == 1);

    std::printf("RESULT %s (fails=%d)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
