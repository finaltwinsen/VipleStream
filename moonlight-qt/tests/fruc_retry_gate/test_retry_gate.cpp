// §FLAT-FRUC-SRV-RETRY-GATE 的獨立測試：假時鐘＋真的 flatmvstore.cpp。
// 驗：(1) 收幀偏慢停用後，到了重試時間但收幀仍偏慢 → 不重試；(2) 收幀恢復準時兩個窗口 → 重試；
//     (3) 其他原因停用（本機繪製慢）照舊：時間到、向量有在送就重試。
#include "flatmvstore.h"
#include "flatmvwire.h"
#include <SDL.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

// 模擬 secs 秒：每 gapMs 收一張帶向量的 AU，本機出幀間隔 realGapMs，每 100 ms 叫一次 maybeLog
static void run(double secs, double gapMs, double realGapMs, uint32_t& frame)
{
    const std::vector<uint8_t> au = make_au();
    const uint64_t end = g_FakeMs + (uint64_t)(secs * 1000);
    double nextAu = (double)g_FakeMs;
    uint64_t nextLog = g_FakeMs;
    while (g_FakeMs < end) {
        g_FakeMs += 1;
        if ((double)g_FakeMs >= nextAu) {
            nextAu += gapMs;
            std::vector<uint8_t> copy = au;
            FlatMv::stripAccessUnit(copy.data(), (int)copy.size(), frame, frame, g_FakeMs * 1000ull);
            FlatMv::Field fld;
            if (FlatMv::take((int64_t)frame, fld)) {
                FlatMv::stats().used++;  // 同 d3d11va／vkfruc：補幀用到這張的向量
            }
            frame++;
            FlatMv::noteClientFrame(realGapMs, 33.3, 0.5, true);
        }
        if (g_FakeMs >= nextLog) {
            nextLog += 100;
            FlatMv::maybeLog();
        }
    }
}

static bool any_log(const char* needle)
{
    for (auto& l : g_Logs) {
        if (l.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

int main()
{
    uint32_t frame = 1;
    std::printf("== 情境 A：網路慢（收幀間隔 66 ms，目標 33 ms）\n");

    FlatMv::setExpected(true, 1);
    run(12, 33.3, 33.3, frame);  // 先正常 12 秒
    CHECK(!FlatMv::clientAutoDisabled());
    run(25, 66.7, 66.7, frame);  // 收幀變慢：兩個壞窗口後停用
    CHECK(FlatMv::clientAutoDisabled());
    CHECK(std::strcmp(FlatMv::autoOffReasonCode(), "host_frames_slow") == 0);
    run(70, 66.7, 66.7, frame);  // 過了 60 秒重試時間，收幀仍慢
    bool retried = FlatMv::shouldRetryServerAssist();
    CHECK(!retried);
    CHECK(any_log("retry deferred"));
    CHECK(FlatMv::clientAutoDisabled());
    run(10, 33.3, 33.3, frame);  // 收幀恢復，只有一個好窗口
    CHECK(!FlatMv::shouldRetryServerAssist());
    run(21, 33.3, 33.3, frame);  // 再兩個窗口（第一個窗口可能跨在慢與準時之間，不算好窗口）
    retried = FlatMv::shouldRetryServerAssist();
    CHECK(retried);
    CHECK(!FlatMv::clientAutoDisabled());

    std::printf("== 情境 B：本機繪製慢（收幀準時，出幀間隔 66 ms）照舊重試\n");
    g_Logs.clear();

    FlatMv::setExpected(true, 1);
    run(12, 33.3, 33.3, frame);
    run(25, 33.3, 66.7, frame);
    CHECK(FlatMv::clientAutoDisabled());
    CHECK(std::strcmp(FlatMv::autoOffReasonCode(), "client_render_slow") == 0);
    run(62, 33.3, 66.7, frame);
    CHECK(FlatMv::shouldRetryServerAssist());
    CHECK(!any_log("retry deferred"));

    std::printf("RESULT %s (fails=%d)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
