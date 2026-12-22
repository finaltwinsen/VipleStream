// 中繼隧道 peer UUID 宣告（app/backend/relaytunnelpeers.h）的單元測試（純邏輯，不依賴 Qt／SDL）。
// 用法：bash moonlight-qt/tests/relay_tunnel_peers/build.sh
#include "../../app/backend/relaytunnelpeers.h"

#include <cstdio>
#include <string>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void testMakeUuid()
{
    using namespace RelayTunnelPeers;
    const std::string server = "01234567-89ab-cdef-0123-456789abcdef";
    CHECK(makeUuid("tunnel", server, "abcdef0123456789ff") == "tunnel-01234567-abcdef0123456789");
    CHECK(makeUuid("udptun", server, "ABCDEF") == "udptun-01234567-abcdef0000000000");
    // 隨機碼不足補 0、非 hex 字元略過
    CHECK(makeUuid("tunnel", "short-host-uuid", "af") == "tunnel-short-ho-af00000000000000");
    CHECK(makeUuid("tunnel", "bad host/id!x", "12zz34") == "tunnel-badhosti-1234000000000000");
    // 主機端清單的字元與長度限制
    CHECK(validId("tunnel-01234567-abcdef"));
    CHECK(!validId(""));
    CHECK(!validId("tunnel,0123"));
    CHECK(!validId(std::string(65, 'a')));
    CHECK(validId(std::string(64, 'a')));
}

static void testDeclarationAndPath()
{
    using namespace RelayTunnelPeers;
    Ids ids = make("01234567-89ab-cdef-0123-456789abcdef", "111111", "222222");
    CHECK(ids.valid());
    CHECK(ids.tcp == "tunnel-01234567-1111110000000000");
    CHECK(ids.udp == "udptun-01234567-2222220000000000");
    CHECK(declarationValue(ids) == "tunnel-01234567-1111110000000000,udptun-01234567-2222220000000000");

    // 路徑原本沒有 query：用 '?'
    const std::string p1 = appendDeclaration("/launch", ids);
    CHECK(p1 == "/launch?viplerelay_tunnels=tunnel-01234567-1111110000000000,udptun-01234567-2222220000000000");
    // 原本已有 query：用 '&'，且接在簽章參數之前（呼叫端先 append 再交 RelayLookup 簽章）
    const std::string p2 = appendDeclaration("/resume?appid=1&mode=1920x1080x60", ids);
    CHECK(p2 == "/resume?appid=1&mode=1920x1080x60&viplerelay_tunnels=tunnel-01234567-1111110000000000,udptun-01234567-2222220000000000");

    // 新的開場嘗試要重新宣告（新的一組 UUID），同一場重連則重用同一個值
    Ids next = make("01234567-89ab-cdef-0123-456789abcdef", "333333", "444444");
    CHECK(next.valid());
    CHECK(next.tcp != ids.tcp && next.udp != ids.udp);
    CHECK(appendDeclaration("/launch?appid=1", ids) == appendDeclaration("/launch?appid=1", ids));

    // 不合法的 Ids 不產生空值宣告，append 不留尾巴
    Ids bad;
    CHECK(!bad.valid());
    CHECK(declarationValue(bad).empty());
    CHECK(appendDeclaration("/launch", bad) == "/launch");
}

static void testLogPrefix()
{
    using namespace RelayTunnelPeers;
    CHECK(logId("tunnel-01234567-abcdef") == "tunnel~cdef");
    CHECK(logId("short") == "short");
    CHECK(logId("").empty());
    CHECK(logId(std::string(100, 'x')).size() == 11);
}

int main()
{
    testMakeUuid();
    testDeclarationAndPath();
    testLogPrefix();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
