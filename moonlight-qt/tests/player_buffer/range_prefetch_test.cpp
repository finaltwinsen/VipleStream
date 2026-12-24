// VipleStream 2.0 §MEDIA-PARALLEL：mediapipeline.h 的 rangeprefetch（下一段規劃）單元測試。
// 只用標準函式庫；建置與執行由同資料夾的 build.sh 一併跑。
#include "streaming/player/mediapipeline.h"

#include <cstdio>

using namespace player::rangeprefetch;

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

constexpr std::int64_t MB = 1024 * 1024;

void testNextRange()
{
    const NextRange first = nextRange(0, 20 * MB);
    CHECK(first.valid && first.offset == 0 && first.end == 8 * MB);
    const NextRange second = nextRange(8 * MB, 20 * MB);
    CHECK(second.valid && second.offset == 8 * MB && second.end == 16 * MB);
    const NextRange last = nextRange(16 * MB, 20 * MB);
    CHECK(last.valid && last.offset == 16 * MB && last.end == 20 * MB);

    // 已到檔尾（含剛好整段）沒有下一段；大小未知時照一段 8 MB 規劃
    CHECK(!nextRange(20 * MB, 20 * MB).valid);
    CHECK(!nextRange(21 * MB, 20 * MB).valid);
    const NextRange unknown = nextRange(8 * MB, -1);
    CHECK(unknown.valid && unknown.offset == 8 * MB && unknown.end == 16 * MB);
    CHECK(!nextRange(-1, 20 * MB).valid);
    CHECK(nextRange(0, 0).valid);  // size 0 當成未知
}

void testShouldStart()
{
    const std::int64_t size = 20 * MB;
    const std::int64_t end = 8 * MB;
    CHECK(!shouldStart(0, end, size));           // 還沒讀到這一段的資料
    CHECK(!shouldStart(1, end, size));           // 只讀一點（標頭、索引）不預開
    CHECK(!shouldStart(end - kAhead - 1, end, size));
    CHECK(shouldStart(end - kAhead, end, size));
    CHECK(shouldStart(end - 1, end, size));
    CHECK(!shouldStart(end, end, size));        // 已經到結尾：交給換段處理
    CHECK(!shouldStart(end + 1, end, size));
    CHECK(!shouldStart(-1, end, size));

    // 最後一段不到 kChunk，後面沒有下一段就不必預先開
    CHECK(!shouldStart(20 * MB - 1, 20 * MB, 20 * MB));
    CHECK(shouldStart(16 * MB - 1, 16 * MB, 20 * MB));

    // 大小未知也可以先開下一段；但已到目前這一段結尾就不在這一步做
    CHECK(shouldStart(end - 1, end, -1));
    CHECK(!shouldStart(end - 1, end, 7 * MB));  // 實際上已經在檔尾之後
    CHECK(!shouldStart(end, end, -1));
}

void testMatches()
{
    CHECK(matches(8 * MB, 8 * MB));
    CHECK(!matches(8 * MB, 0));
    CHECK(!matches(-1, 0));
    CHECK(matches(0, 0));
}

void testDeclaredMaxChunk()
{
    // §MEDIA-RANGE-STREAM：主機宣告 64 MB 後，第一段仍是 8 MB，之後每段最多 64 MB；尾段依檔案大小截短。
    CHECK(usableChunk(0) == 8 * MB);
    CHECK(usableChunk(-1) == 8 * MB);
    CHECK(usableChunk(8 * MB) == 8 * MB);
    CHECK(usableChunk(64 * MB) == 64 * MB);
    CHECK(usableChunk(128 * MB) == 64 * MB);  // client 不認得更大的，截在 64 MB

    const NextRange first = nextRange(0, 200 * MB, 64 * MB);
    CHECK(first.valid && first.offset == 0 && first.end == 64 * MB);
    const NextRange second = nextRange(64 * MB, 200 * MB, 64 * MB);
    CHECK(second.valid && second.offset == 64 * MB && second.end == 128 * MB);
    const NextRange tail = nextRange(192 * MB, 200 * MB, 64 * MB);
    CHECK(tail.valid && tail.offset == 192 * MB && tail.end == 200 * MB);
    const NextRange one = nextRange(199 * MB, 200 * MB, 64 * MB);
    CHECK(one.valid && one.offset == 199 * MB && one.end == 200 * MB);
    CHECK(!nextRange(200 * MB, 200 * MB, 64 * MB).valid);
    CHECK(!nextRange(201 * MB, 200 * MB, 64 * MB).valid);
    // size 未知：一樣照 64 MB 切；舊主機 fallback 8 MB 切法不變
    const NextRange unknown = nextRange(8 * MB, -1, 64 * MB);
    CHECK(unknown.valid && unknown.offset == 8 * MB && unknown.end == 72 * MB);
    CHECK(nextRange(8 * MB, -1).end == 16 * MB);

    // 第一段只有 8 MB 時，預開門檻仍是 4 MB（不要一開頭就整段預開）；之後 64 MB 的段到剩 32 MB 才預開
    const std::int64_t size = 200 * MB;
    CHECK(!shouldStart(0, 8 * MB, size, 64 * MB, 0));
    CHECK(!shouldStart(4 * MB - 1, 8 * MB, size, 64 * MB, 0));
    CHECK(shouldStart(4 * MB, 8 * MB, size, 64 * MB, 0));
    CHECK(shouldStart(8 * MB - 1, 8 * MB, size, 64 * MB, 0));
    CHECK(!shouldStart(0, 72 * MB, size, 64 * MB, 8 * MB));
    CHECK(!shouldStart(72 * MB - 32 * MB - 1, 72 * MB, size, 64 * MB, 8 * MB));
    CHECK(shouldStart(72 * MB - 32 * MB, 72 * MB, size, 64 * MB, 8 * MB));
    CHECK(!shouldStart(72 * MB, 72 * MB, size, 64 * MB, 8 * MB));
    // 舊主機（8 MB 段）行為與以前相同
    CHECK(shouldStart(4 * MB, 8 * MB, size));
    CHECK(!shouldStart(4 * MB - 1, 8 * MB, size));
}

void testRangeCaps()
{
    using namespace player::rangecaps;
    // §MEDIA-RANGE-STREAM：沒有宣告（舊主機）維持 8 MB；新主機宣告什麼就用什麼，超過 client 上限截在 64 MB
    CHECK(parseMaxChunk("<root><Transcode>hevc</Transcode></root>") == 8 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>67108864</MediaRangeMax></root>") == 64 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>16777216</MediaRangeMax></root>") == 16 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>999999999999</MediaRangeMax></root>") == 64 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>999999999999999999999999</MediaRangeMax></root>") == 64 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>0</MediaRangeMax></root>") == 8 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>abc</MediaRangeMax></root>") == 8 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax></MediaRangeMax></root>") == 8 * MB);
    CHECK(parseMaxChunk("<root><MediaRangeMax>8388608</root>") == 8 * MB);
    CHECK(parseMaxChunk("<root></root>", 0) == 0);
    CHECK(parseMaxChunk("<root><MediaRangeMax>67108864</MediaRangeMax></root>", 0) == 64 * MB);

    CHECK(rootsUrl("https://192.0.2.10:47984/viple/media/file?root=0&path=a%20b.mp4") ==
          "https://192.0.2.10:47984/viple/media/roots");
    CHECK(rootsUrl("https://[2001:DB8::1]:47984/viple/media/file?root=0&path=x").find("/viple/media/roots") != std::string::npos);
    CHECK(rootsUrl("https://192.0.2.10:47984/viple/media/stream?root=0").empty());
    CHECK(rootsUrl("/viple/media/file?root=0").empty());
    CHECK(rootsUrl("").empty());
}

}  // namespace

int main()
{
    testNextRange();
    testShouldStart();
    testMatches();
    testDeclaredMaxChunk();
    testRangeCaps();
    std::printf("range_prefetch_test: %d checks, %d failure(s)\n", g_Checks, g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
