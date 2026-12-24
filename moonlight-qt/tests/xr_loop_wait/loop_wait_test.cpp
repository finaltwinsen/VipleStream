// §XR-LOOP-WAIT 單元測試（不連 Qt、SDL、OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。
// 建置與執行：tests/xr_loop_wait/build.sh（執行檔放 repo 的 temp，不入 git）
#include "streaming/xr/xrloopwait.h"
#ifndef XRHOTKEYS_NO_QT
#define XRHOTKEYS_NO_QT
#endif
#include "streaming/xr/xrhotkeys.h"

#include <cstdint>
#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

int main()
{
    using namespace xrloopwait;

    // 只有沒有平台事件等待的 driver 才用自己的條件變數；其他 driver 照舊 SDL_WaitEventTimeout
    CHECK(useOwnWait("offscreen"), "offscreen driver");
    CHECK(useOwnWait("dummy"), "dummy driver");
    CHECK(!useOwnWait("windows"), "windows driver");
    CHECK(!useOwnWait("wayland"), "wayland driver");
    CHECK(!useOwnWait("x11"), "x11 driver");
    CHECK(!useOwnWait("android"), "android sdl-lite has its own condvar wait");
    CHECK(!useOwnWait("KMSDRM"), "KMSDRM driver");
    CHECK(!useOwnWait(nullptr), "null driver");

    constexpr uint32_t kCap = 1000;
    {
        const uint32_t now = 10000;
        CHECK(waitMs(now, nullptr, 0, kCap) == kCap, "no deadlines: wait the cap");
        const Deadline none[2] = {{false, 5}, {false, 10005}};
        CHECK(waitMs(now, none, 2, kCap) == kCap, "unset deadlines are ignored");
        const Deadline soon[3] = {at(10500), at(10250), at(10100)};
        CHECK(waitMs(now, soon, 3, kCap) == 100, "nearest deadline wins");
        const Deadline far[2] = {at(12000), at(20000)};
        CHECK(waitMs(now, far, 2, kCap) == kCap, "deadlines beyond the cap wait the cap");
        const Deadline due[2] = {at(11000), at(9999)};
        CHECK(waitMs(now, due, 2, kCap) == 0, "already due: do not sleep");
        const Deadline exactly[1] = {at(now)};
        CHECK(waitMs(now, exactly, 1, kCap) == 0, "deadline now: do not sleep");
        const Deadline laterExact[1] = {at(now + 250)};
        CHECK(waitMs(now, laterExact, 1, kCap) == 250, "250 ms deadline");
        CHECK(waitMs(now, laterExact, 1, 100) == 100, "cap shorter than deadline");
        CHECK(waitMs(now, laterExact, 1, 0) == 0, "zero cap never sleeps");
        CHECK(waitMs(now, laterExact, 1, 250) == 250, "deadline equals cap");
    }
    {
        // SDL_GetTicks 繞回：now 接近 UINT32_MAX，期限在下一個 32 位元區間
        const uint32_t now = UINT32_MAX - 50;
        const Deadline afterWrap[2] = {at(static_cast<uint32_t>(now + 200)), at(300)};
        CHECK(waitMs(now, afterWrap, 2, kCap) == 200, "wrap-safe nearest deadline");
        const Deadline nearestBeforeWrap[2] = {at(static_cast<uint32_t>(now + 200)), at(30)};
        CHECK(waitMs(now, nearestBeforeWrap, 2, kCap) == 81, "deadline just after the wrap is 81 ms away");
        const Deadline wrappedDue[1] = {at(static_cast<uint32_t>(now + 10))};
        CHECK(waitMs(static_cast<uint32_t>(now + 20), wrappedDue, 1, kCap) == 0, "wrap-safe due");
    }

    // xrhotkeys::Tracker 的下一次切換期限（XR 主迴圈等待用）
    {
        using xrhotkeys::Kind;
        using xrhotkeys::Tracker;
        Tracker t;
        CHECK(t.nextChangeMs() == 0, "empty tracker has no due change");
        CHECK(t.note(Kind::Keyboard, 1000), "first kind becomes current");
        CHECK(t.nextChangeMs() == 0, "no pending candidate");
        CHECK(!t.note(Kind::Gamepad, 1100), "different kind becomes candidate only");
        CHECK(t.nextChangeMs() == 1700, "switch due at candidate + hold (%u)", t.nextChangeMs());
        CHECK(!t.tick(1699), "not due yet");
        CHECK(t.nextChangeMs() == 1700, "still due at 1700");
        CHECK(t.tick(1700), "switch at hold");
        CHECK(t.nextChangeMs() == 0, "no pending after switch");
        Tracker v;
        v.note(Kind::VrController, 1000);
        CHECK(!v.note(Kind::Gamepad, 1200), "gamepad within vr shadow is VrController");
        CHECK(v.nextChangeMs() == 0, "vr shadow does not create a candidate");
    }

    if (g_Fail == 0) {
        std::printf("loop_wait_test: all checks passed\n");
        return 0;
    }
    std::printf("loop_wait_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
