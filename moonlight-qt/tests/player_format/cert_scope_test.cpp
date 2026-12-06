// VipleStream 2.0 §VR-PLAYER（V3）／§REVIEW-1118B：配對憑證只給影像來源那一個端點（streaming/player/certscope.h）。
// mediapipeline.cpp 開每一條輸入之前用 sameEndpoint(這一條的網址, 影像來源) 決定要不要出示憑證；這裡驗那個判斷。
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

}  // namespace

int main()
{
    testParse();
    testSame();
    std::printf("cert_scope_test: %d failure(s)\n", g_Failed);
    return g_Failed;
}
