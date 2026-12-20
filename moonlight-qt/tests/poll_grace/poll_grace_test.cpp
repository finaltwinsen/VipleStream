// 輪詢恢復寬限（pollgrace.h）的單元測試，不依賴 Qt。
#include "backend/pollgrace.h"

#include <cstdio>

using namespace pollgrace;

namespace {

int g_Failed = 0;
int g_Checks = 0;

#define CHECK(cond) \
    do { \
        g_Checks++; \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

}  // namespace

int main()
{
    CHECK(kMaxFailures == 2);
    CHECK(kWindowMs == 20000);
    CHECK(kRetryIntervalMs == 1000);

    // 原本上線、尚未成功過、第 1 與第 2 輪失敗、在 20 秒內 -> 維持上線
    CHECK(shouldKeepOnline(true, 1, 0, true));
    CHECK(shouldKeepOnline(true, 1, 5000, true));
    CHECK(shouldKeepOnline(true, 2, 19999, true));
    CHECK(shouldKeepOnline(true, 2, 20000, true));

    // 第 3 輪失敗 -> 不再寬限
    CHECK(!shouldKeepOnline(true, 3, 5000, true));

    // 輪數不合法
    CHECK(!shouldKeepOnline(true, 0, 5000, true));
    CHECK(!shouldKeepOnline(true, -1, 5000, true));

    // 超過 20 秒或時間為負值 -> 不再寬限
    CHECK(!shouldKeepOnline(true, 1, 20001, true));
    CHECK(!shouldKeepOnline(true, 2, 25000, true));
    CHECK(!shouldKeepOnline(true, 1, -1, true));

    // 已經成功過至少一次 -> 不再寬限
    CHECK(!shouldKeepOnline(false, 1, 0, true));
    CHECK(!shouldKeepOnline(false, 2, 1000, true));

    // 原本不是上線狀態 -> 不寬限
    CHECK(!shouldKeepOnline(true, 1, 0, false));
    CHECK(!shouldKeepOnline(true, 2, 1000, false));

    std::printf("poll_grace_test: %d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
