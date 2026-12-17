// §REVIEW-1213 RELAY-PORTS／§RELAY-WS-RATE：backend/relaystreamplan.h 的單元測試（純邏輯，不依賴 Qt／SDL）。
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

static void testTunnelBitrate()
{
    using namespace RelayStreamPlan;
    // 走 UDP：只送使用者要的碼率
    TunnelBitrate b = tunnelBitrate(false, 20000);
    CHECK(b.sdpKbps == 20000 && b.maxKbps == 0);
    // 走 WebSocket：起跑值（舊 host 當成上限，跟以前一樣是 1500）＋使用者要的碼率
    b = tunnelBitrate(true, 20000);
    CHECK(b.sdpKbps == 1500 && b.maxKbps == 20000);
    // 使用者要的本來就比較低：照他的，仍然告訴 host 這一段是 WebSocket
    b = tunnelBitrate(true, 1000);
    CHECK(b.sdpKbps == 1000 && b.maxKbps == 1000);
    b = tunnelBitrate(true, kWsTunnelStartKbps);
    CHECK(b.sdpKbps == 1500 && b.maxKbps == 1500);
}

int main()
{
    testParse();
    testPorts();
    testTunnelBitrate();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
