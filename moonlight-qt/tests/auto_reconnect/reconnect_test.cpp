// §AUTO-RECONNECT：streaming/autoreconnect.h 的測試（規則跟 Android 的 AutoReconnectTest 對應）
#include "streaming/autoreconnect.h"

#include <climits>
#include <cstdio>

static int g_Checks = 0;
static int g_Failed = 0;

#define CHECK(cond) \
    do { \
        ++g_Checks; \
        if (!(cond)) { \
            ++g_Failed; \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond); \
        } \
    } while (0)

int main()
{
    using namespace autoreconnect;

    CHECK(isNetworkLoss(-1));
    CHECK(isNetworkLoss(101));     // Linux ENETUNREACH
    CHECK(isNetworkLoss(10051));   // Windows WSAENETUNREACH
    CHECK(!isNetworkLoss(0));      // 正常結束
    CHECK(!isNetworkLoss(-100));   // 一直沒有影像
    CHECK(!isNetworkLoss(-104));   // 轉檔失敗
    CHECK(!isNetworkLoss((int)0x80030023u));  // 主機主動結束
    CHECK(!isNetworkLoss(INT_MIN));

    CHECK(shouldTry(-1, 30));
    CHECK(!shouldTry(-1, 29));
    CHECK(!shouldTry(0, 600));

    CHECK(next(Probe::Unreachable, 0) == Step::Wait);
    CHECK(next(Probe::Unreachable, 29999) == Step::Wait);
    CHECK(next(Probe::Unreachable, 30000) == Step::GiveUp);
    CHECK(next(Probe::SameApp, 40000) == Step::Reconnect);
    CHECK(next(Probe::Other, 100) == Step::GiveUp);

    std::printf("%d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
