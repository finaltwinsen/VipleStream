// §REVIEW-1213 RELAY-PORTS／§RELAY-WS-RATE：backend/relaystreamplan.h 的單元測試（純邏輯，不依賴 Qt／SDL）。
//   pwsh moonlight-qt\tests\relay_stream_plan\run_tests.ps1
#include "../../app/backend/relaystreamplan.h"
#include "../../moonlight-common-c/moonlight-common-c/src/UdpTunnel.h"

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

static void testTunnelPacketSize()
{
    using namespace RelayStreamPlan;
    // 沒有經隧道：不動使用者的值
    CHECK(tunnelPacketSize(false, 2048) == 2048);
    CHECK(tunnelPacketSize(false, 4096) == 4096);
    // 經隧道：超過 1392 才壓，比較小的照舊
    CHECK(tunnelPacketSize(true, 1024) == 1024);
    CHECK(tunnelPacketSize(true, 1392) == 1392);
    CHECK(tunnelPacketSize(true, 1393) == 1392);
    CHECK(tunnelPacketSize(true, 2048) == 1392);
    CHECK(tunnelPacketSize(true, 4096) == 1392);
    // common-c 往下取到 16 的倍數，不會再變小
    static_assert(kMaxTunnelPacketSize % 16 == 0, "must survive the round-down in common-c");
    // CLI 與 host 收得下的每一個值（1024～4096），影像一片（＋16 RTP）加第二版標頭都放得進 2048，連 IPv4／UDP 標頭不超過 1500
    const int kTunnelMax = 2048, kRtp = 16, kIpUdp = 28;
    int tooBig = 0, fragmented = 0;
    for (int size = 1024; size <= 4096; size++) {
        const int onWire = tunnelPacketSize(true, size) + kRtp + static_cast<int>(VP_UDPTUNNEL_V2_HEADER_LEN);
        tooBig += onWire > kTunnelMax;
        fragmented += onWire + kIpUdp > 1500;
    }
    CHECK(tooBig == 0);
    CHECK(fragmented == 0);
    // 對照：不壓的話 2048 塞不下（這就是要壓的原因）
    static_assert(2048 + kRtp + static_cast<int>(VP_UDPTUNNEL_V2_HEADER_LEN) > kTunnelMax, "2048 does not fit unclamped");
}

int main()
{
    testTunnelPacketSize();
    testParse();
    testPorts();
    testTunnelBitrate();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
