// §XR-LOOP-WAIT 單元測試（不連 Qt、SDL、OpenXR）：開發機 msys2 ucrt64 或 Linux 的 g++。
// 建置與執行：tests/xr_loop_wait/build.sh（執行檔放 repo 的 temp，不入 git）
#include "streaming/xr/xrloopwait.h"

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

    if (g_Fail == 0) {
        std::printf("loop_wait_test: all checks passed\n");
        return 0;
    }
    std::printf("loop_wait_test: %d check(s) FAILED\n", g_Fail);
    return 1;
}
