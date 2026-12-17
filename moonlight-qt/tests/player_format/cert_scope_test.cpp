// VipleStream 2.0 §VR-PLAYER（V3）／§REVIEW-1118B：配對憑證只給影像來源那一個端點（streaming/player/certscope.h）。
// mediapipeline.cpp 開每一條輸入之前用 sameEndpoint(這一條的網址, 影像來源) 決定要不要出示憑證；這裡驗那個判斷。
// §VR-PLAYER-PIN：planPins 從存下來的主機憑證決定怎麼驗主機（實際連線的測試在 tests/player_pin/）。
// 只用標頭，不連 FFmpeg。建置與執行：bash build.sh（結束碼＝失敗數）。
// 網址裡的主機一律用文件保留的名稱與位址（example.com、192.0.2.0/24、2001:db8::/32）。
#include "streaming/player/certscope.h"

#include <cstdio>

namespace {

int g_Failed = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

using playercert::endpointOf;
using playercert::sameEndpoint;

const char* const kShare = "https://192.0.2.10:47984/viple/media/file?id=abc";

void testParse()
{
    playercert::Endpoint e = endpointOf(kShare);
    CHECK(e.valid && e.scheme == "https" && e.host == "192.0.2.10" && e.port == 47984);
    e = endpointOf("HTTPS://Host.Example.COM/x");
    CHECK(e.valid && e.scheme == "https" && e.host == "host.example.com" && e.port == 443);
    e = endpointOf("http://host.example.com");
    CHECK(e.valid && e.scheme == "http" && e.port == 80);
    e = endpointOf("https://[2001:DB8::1]:47984/viple/media/file");
    CHECK(e.valid && e.host == "2001:db8::1" && e.port == 47984);
    e = endpointOf("https://[2001:db8::1]/x");
    CHECK(e.valid && e.port == 443);
    e = endpointOf("https://user:pw@host.example.com:8443/x");
    CHECK(e.valid && e.host == "host.example.com" && e.port == 8443);
    e = endpointOf("https://host.example.com?x=1");
    CHECK(e.valid && e.host == "host.example.com");
    e = endpointOf("https://host.example.com#frag");
    CHECK(e.valid && e.host == "host.example.com");

    // 不認的：不是 http(s)、沒有主機、埠不是 1～65535 的數字、沒有中括號的 IPv6、中括號沒關、反斜線與空白
    for (const char* bad : {"", "movie.mkv", "/home/user/movie.mkv", "C:/movies/a.mkv", "file:///home/user/a.mkv",
                            "rtsp://host.example.com/x", "://host.example.com/x", "https://", "https:///path",
                            "https://:47984/x", "https://host.example.com:/x", "https://host.example.com:0/x",
                            "https://host.example.com:65536/x", "https://host.example.com:4798a/x",
                            "https://host.example.com:123456/x", "https://host.example.com:-1/x",
                            "https://2001:db8::1/x", "https://[2001:db8::1/x", "https://[2001:db8::1]47984/x",
                            "https://host.example.com\\@192.0.2.10:47984/x", "https://host.example.com :47984/x",
                            "https://host.example.com\t/x", "https://user@/x"}) {
        if (endpointOf(bad).valid) {
            std::printf("FAIL accepted as an endpoint: \"%s\"\n", bad);
            g_Failed++;
        }
    }
}

void testSame()
{
    // 同一個端點：路徑、查詢、大小寫、省略的預設埠都不影響
    CHECK(sameEndpoint(kShare, kShare));
    CHECK(sameEndpoint(kShare, "https://192.0.2.10:47984/viple/media/file?id=other"));
    CHECK(sameEndpoint(kShare, "HTTPS://192.0.2.10:47984/anything/else"));
    CHECK(sameEndpoint("https://host.example.com/a", "https://HOST.example.com:443/b"));
    CHECK(sameEndpoint("https://[2001:db8::1]:47984/a", "https://[2001:DB8::1]:47984/b"));

    // 不同：別台、別的埠、別的協定（http 沒有憑證可言）、看起來像但其實是別台的寫法
    CHECK(!sameEndpoint("https://192.0.2.99:47984/viple/media/file?id=abc", kShare));
    CHECK(!sameEndpoint("https://192.0.2.10:47985/viple/media/file?id=abc", kShare));
    CHECK(!sameEndpoint("https://192.0.2.10/viple/media/file?id=abc", kShare));
    CHECK(!sameEndpoint("http://192.0.2.10:47984/viple/media/file?id=abc", kShare));
    CHECK(!sameEndpoint("https://192.0.2.10.example.com:47984/x", kShare));
    CHECK(!sameEndpoint("https://192.0.2.10:47984@evil.example.com:47984/x", kShare));  // '@' 前面是帳號，主機是後面那個
    CHECK(!sameEndpoint("https://evil.example.com:47984/?u=https://192.0.2.10:47984/viple/media/file", kShare));
    CHECK(!sameEndpoint("https://evil.example.com:47984/#@192.0.2.10:47984/", kShare));
    CHECK(!sameEndpoint("https://192.0.2.10:47984\\@evil.example.com/x", kShare));
    CHECK(!sameEndpoint("https://192.0.2.100:47984/x", kShare));
    CHECK(!sameEndpoint("https://192.0.2.1:47984/x", kShare));

    // 任何一邊無法解析就是「不同」（不出示憑證）；兩邊都無效也不算相同
    CHECK(!sameEndpoint("", kShare));
    CHECK(!sameEndpoint(kShare, ""));
    CHECK(!sameEndpoint("", ""));
    CHECK(!sameEndpoint("movie.mkv", "movie.mkv"));
    CHECK(!sameEndpoint("file:///a.mkv", "file:///a.mkv"));
}

// ── §VR-PLAYER-PIN ──

playercert::HostCert hostCert(const char* pem, const char* cn)
{
    playercert::HostCert c;
    c.pem = pem;
    c.commonNames = {cn};
    c.selfSigned = true;
    return c;
}

const char* const kHostName = "Sunshine Gamestream Host";  // 主機自己產生的憑證都是這個 CN（Sunshine/src/httpcommon.cpp）

void testPin()
{
    using playercert::planPins;
    // 一般的主機
    playercert::PinPlan p = planPins({hostCert("CERT-A\n", kHostName)}, false);
    CHECK(p.pins.size() == 1 && p.pins[0].pem == "CERT-A\n" && p.pins[0].verifyHost == kHostName && p.reason.empty());
    // 兩台主機：各自一組、維持順序（不可以併成一個檔，見 planPins 的註解）
    p = planPins({hostCert("CERT-A\n", kHostName), hostCert("CERT-B\n", "other")}, false);
    CHECK(p.pins.size() == 2 && p.pins[0].pem == "CERT-A\n" && p.pins[1].pem == "CERT-B\n" && p.pins[1].verifyHost == "other");
    // 重複的只試一次（端點記下的和存檔主機的通常是同一張）
    p = planPins({hostCert("CERT-A\n", kHostName), hostCert("CERT-A\n", kHostName)}, false);
    CHECK(p.pins.size() == 1);

    // 沒有憑證
    p = planPins({}, false);
    CHECK(p.pins.empty() && p.reason == "no saved certificate");
    p = planPins({hostCert("", kHostName)}, false);
    CHECK(p.pins.empty() && !p.reason.empty());

    // 使用者自己換過主機憑證：別人簽發的，看後端收不收
    playercert::HostCert issued = hostCert("CERT-C\n", "mypc");
    issued.selfSigned = false;
    p = planPins({issued}, false);
    CHECK(p.pins.empty() && p.reason.find("issued by") != std::string::npos);
    p = planPins({issued}, true);
    CHECK(p.pins.size() == 1 && p.pins[0].verifyHost == "mypc");
    p = planPins({issued, hostCert("CERT-A\n", kHostName)}, false);  // 另一張驗得了就照驗
    CHECK(p.pins.size() == 1 && p.pins[0].pem == "CERT-A\n" && p.reason.empty());

    playercert::HostCert san = hostCert("CERT-D\n", "ignored when there are alternative names");
    san.dnsNames = {"*.example.com", "192.0.2.10", "pc.example.com"};
    san.otherAltNames = true;
    p = planPins({san}, false);
    CHECK(p.pins.size() == 1 && p.pins[0].verifyHost == "pc.example.com");
    san.dnsNames = {"*.example.com"};
    p = planPins({san}, false);
    CHECK(p.pins.empty() && p.reason.find("no name") != std::string::npos);
    san.dnsNames.clear();  // 替代名稱只有 IP：CN 不算數
    CHECK(playercert::verifyNameOf(san).empty());

    playercert::HostCert two = hostCert("CERT-E\n", "one");
    two.commonNames = {"one", "two"};
    CHECK(playercert::verifyNameOf(two).empty());
    for (const char* bad : {"", "192.0.2.10", "2001:db8::1", "2130706433", "0x7f000001", "host*", "tab\tname", "\xE4\xB8\xBB\xE6\xA9\x9F"}) {
        if (!playercert::verifyNameOf(hostCert("X\n", bad)).empty()) {
            std::printf("FAIL used as a name: \"%s\"\n", bad);
            g_Failed++;
        }
    }
    for (const char* ok : {kHostName, "mypc", "pc-1.lan", "10gbe-host", "cafe"}) {
        CHECK(playercert::verifyNameOf(hostCert("X\n", ok)) == ok);
    }
}

}  // namespace

int main()
{
    testParse();
    testSame();
    testPin();
    std::printf("cert_scope_test: %d failure(s)\n", g_Failed);
    return g_Failed;
}
