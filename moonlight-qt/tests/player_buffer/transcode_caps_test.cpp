// VipleStream 2.0 §MEDIA-QUALITY：mediapipeline.h 的 transcodecaps（/roots 回覆解析與快取端點比對）單元測試。
// 只用標準函式庫；建置與執行由同資料夾的 build.sh 一併跑。
#include "streaming/player/mediapipeline.h"

#include <cstdio>
#include <string>

using namespace player::transcodecaps;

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

void testParseOffered()
{
    CHECK(parseOffered("<root status_code=\"200\"><Folder><Name>Videos</Name></Folder>"
                       "<Transcode>hevc,av1,h264</Transcode></root>") == "hevc,av1,h264");
    CHECK(parseOffered("<root><Transcode>av1</Transcode></root>") == "av1");
    CHECK(parseOffered("<root><Transcode></Transcode></root>").empty());
    CHECK(parseOffered("<root><Folder><Name>Videos</Name></Folder></root>").empty());
    CHECK(parseOffered("<root><Transcode>hevc,av1</root>").empty());
    CHECK(parseOffered("</Transcode><Transcode>hevc</Transcode>") == "hevc");
    CHECK(parseOffered("").empty());
    // 只取第一個元素；後面的東西不併進來
    CHECK(parseOffered("<Transcode>h264</Transcode><Transcode>av1</Transcode>") == "h264");
}

void testSameEndpoint()
{
    CHECK(sameEndpoint("192.168.1.2:47989", "192.168.1.2:47989"));
    CHECK(!sameEndpoint("192.168.1.2:47989", "192.168.1.3:47989"));  // 換主機
    CHECK(!sameEndpoint("192.168.1.2:47989", "192.168.1.2:47990"));  // 同主機不同埠
    CHECK(!sameEndpoint("", "192.168.1.2:47989"));                    // 沒有記錄
    CHECK(!sameEndpoint("192.168.1.2:47989", ""));
}

}  // namespace

int main()
{
    testParseOffered();
    testSameEndpoint();
    std::printf("transcode_caps_test: %d checks, %d failure(s)\n", g_Checks, g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
