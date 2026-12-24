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

}  // namespace

int main()
{
    testNextRange();
    testShouldStart();
    testMatches();
    std::printf("range_prefetch_test: %d checks, %d failure(s)\n", g_Checks, g_Failed);
    return g_Failed == 0 ? 0 : 1;
}
