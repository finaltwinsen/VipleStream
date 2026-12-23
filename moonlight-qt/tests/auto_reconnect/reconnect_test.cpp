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

    // 子行程的記號：印出來的要讀得回來，壞掉的不能當成目標
    ChildTarget t;
    t.appId = -881448767;
    t.httpPort = 47989;
    t.address = "fe80::1%eth0";
    const ChildTarget back = parseChildLine(childLine(t));
    CHECK(back.valid() && back.appId == t.appId && back.httpPort == t.httpPort && back.address == t.address);
    CHECK(!parseChildLine("").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 0 47989 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 0 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 70000 host").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 47989 ").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST 5 47989 a b").valid());
    CHECK(!parseChildLine("VIPLE-NET-LOST x 47989 host").valid());
    CHECK(!parseChildLine("Stream error: VIPLE-NET-LOST 5 47989 host").valid());

    std::printf("%d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
