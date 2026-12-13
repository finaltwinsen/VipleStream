// §REVIEW-1213 RELAY-PORTS／RELAY-CAP：backend/relaystreamplan.h 的單元測試（純邏輯，不依賴 Qt／SDL）。
//   pwsh moonlight-qt\tests\relay_stream_plan\run_tests.ps1
#include "../../app/backend/relaystreamplan.h"

#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void testParse()
{
    using RelayStreamPlan::parseSessionUrlPort;
    CHECK(parseSessionUrlPort("rtspenc://host.example:48010") == 48010);
    CHECK(parseSessionUrlPort("rtsp://host.example:42010/") == 42010);
    CHECK(parseSessionUrlPort("rtspenc://[v6-literal]:51010") == 51010);
    CHECK(parseSessionUrlPort("rtspenc://[v6-literal%25eth0]:51010?x=1") == 51010);
    CHECK(parseSessionUrlPort("rtspenc://host.example:48010#f") == 48010);
    // 取不到埠
    CHECK(parseSessionUrlPort("") == 0);
    CHECK(parseSessionUrlPort("rtspenc://host.example") == 0);
    CHECK(parseSessionUrlPort("rtspenc://host.example:") == 0);
    CHECK(parseSessionUrlPort("rtspenc://[v6-literal]") == 0);
    CHECK(parseSessionUrlPort("rtspenc://aa::bb:48010") == 0);  // 沒有中括號的 IPv6：分辨不出埠
    CHECK(parseSessionUrlPort("rtspenc://host.example:48a10") == 0);
    CHECK(parseSessionUrlPort("rtspenc://host.example:70000") == 0);
    CHECK(parseSessionUrlPort("rtspenc://host.example:123456") == 0);
    CHECK(parseSessionUrlPort("rtspenc://host.example:0") == 0);
}

static void testPorts()
{
    using namespace RelayStreamPlan;
    // 預設基底 47989：和原本寫死的值一樣
    Ports p = portsFromSessionUrl("rtspenc://host.example:48010");
    CHECK(p.fromHost);
    CHECK(p.rtsp == 48010 && p.video == 47998 && p.control == 47999 && p.audio == 48000);
    // 改過基底（port = 41989）
    p = portsFromSessionUrl("rtspenc://host.example:42010");
    CHECK(p.fromHost);
    CHECK(p.rtsp == 42010 && p.video == 41998 && p.control == 41999 && p.audio == 42000);
    // 取不到：退回預設
    p = portsFromSessionUrl("");
    CHECK(!p.fromHost);
    CHECK(p.rtsp == 48010 && p.video == 47998 && p.control == 47999 && p.audio == 48000);
    // 推回的基底讓埠超出範圍：退回預設
    p = portsFromRtspPort(5);
    CHECK(!p.fromHost && p.rtsp == 48010);
    // 邊界：rtsp=13 → video=1
    p = portsFromRtspPort(13);
    CHECK(p.fromHost && p.video == 1 && p.audio == 3);
    p = portsFromRtspPort(65535);
    CHECK(p.fromHost && p.rtsp == 65535 && p.audio == 65525);
}

static void testCap()
{
    using namespace RelayStreamPlan;
    CHECK(tunnelBitrateCapKbps(false) == 1500);
    CHECK(tunnelBitrateCapKbps(true) == 0);
}

int main()
{
    testParse();
    testPorts();
    testCap();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
