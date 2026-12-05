// VipleStream §REVIEW-1205 U038#1／U038#2：格式探測的兩個純計算（formatprobe.h 的 stillSize 與 seekTimestamp）。
// 只用標頭，不連 FFmpeg。建置與執行：bash build.sh（結束碼＝失敗數）。
#include "streaming/player/formatprobe.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace {

int g_Failed = 0;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

// 修正前的算法（只在寬高為正、比例正常時有定義）：正常的片子新舊要逐一相同
void legacySize(int w, int h, int sarNum, int sarDen, int maxWidth, int* dw, int* dh, double* aspect)
{
    const double sar = static_cast<double>(sarNum) / sarDen;
    *aspect = static_cast<double>(w) * sar / h;
    *dw = std::min(maxWidth, std::max(32, static_cast<int>(std::lround(std::min(1.0 * maxWidth, w * sar)))));
    *dh = std::max(16, static_cast<int>(std::lround(*dw / *aspect)));
}

void testNormalClipsUnchanged()
{
    struct Case {
        int w, h, sn, sd;
    };
    const Case cases[] = {
        {1920, 1080, 1, 1}, {3840, 2160, 1, 1}, {3840, 1920, 1, 1}, {5760, 2880, 1, 1}, {7680, 3840, 1, 1},
        {4096, 4096, 1, 1}, {7680, 7680, 1, 1}, {8192, 4096, 1, 1}, {1920, 2160, 1, 1}, {720, 480, 32, 27},
        {720, 576, 16, 15}, {1440, 1080, 4, 3}, {3840, 1080, 1, 2}, {1920, 1080, 2, 1}, {320, 240, 1, 1},
        {16, 16, 1, 1},     {64, 512, 1, 1},    {512, 64, 1, 1},    {8192, 8192, 1, 2},
    };
    for (const Case& c : cases) {
        for (int maxWidth : {384, 256, 640}) {
            int dw = 0, dh = 0;
            double aspect = 0.0;
            legacySize(c.w, c.h, c.sn, c.sd, maxWidth, &dw, &dh, &aspect);
            playerprobe::StillSize s;
            const bool ok = playerprobe::stillSize(c.w, c.h, c.sn, c.sd, maxWidth, &s);
            CHECK(ok);
            if (s.w != dw || s.h != dh || std::fabs(s.aspect - aspect) > 1e-9) {
                std::printf("FAIL %dx%d sar %d:%d max %d: got %dx%d (%.4f), legacy %dx%d (%.4f)\n", c.w, c.h, c.sn, c.sd, maxWidth, s.w,
                            s.h, s.aspect, dw, dh, aspect);
                g_Failed++;
            }
        }
    }
}

void testRejectsBadDimensions()
{
    playerprobe::StillSize s;
    CHECK(!playerprobe::stillSize(0, 1080, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(1920, 0, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(-1, 1080, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(1920, -5, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(40000, 1080, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(1920, 40000, 1, 1, 384, &s));
    CHECK(!playerprobe::stillSize(1920, 1080, 1, 1, 384, nullptr));
}

void testExtremeSarFallsBackToStorageAspect()
{
    // 審查舉的例子：SAR 1/1000000。原本會算出三千萬列以上
    playerprobe::StillSize s;
    CHECK(playerprobe::stillSize(1920, 1080, 1, 1000000, 384, &s));
    CHECK(s.w == 384 && s.h == 216);
    CHECK(std::fabs(s.aspect - 16.0 / 9.0) < 1e-9);

    CHECK(playerprobe::stillSize(1920, 1080, 1000000, 1, 384, &s));
    CHECK(s.w == 384 && s.h == 216);

    // 分母或分子不是正的：當 1:1
    CHECK(playerprobe::stillSize(1920, 1080, 1, 0, 384, &s));
    CHECK(s.w == 384 && s.h == 216);
    CHECK(playerprobe::stillSize(1920, 1080, 0, 1, 384, &s));
    CHECK(s.w == 384 && s.h == 216);
    CHECK(playerprobe::stillSize(1920, 1080, -4, 3, 384, &s));
    CHECK(s.w == 384 && s.h == 216);
    CHECK(playerprobe::stillSize(1920, 1080, std::numeric_limits<int>::max(), 1, 384, &s));
    CHECK(s.w == 384 && s.h == 216);

    // 剛好在界線上的照用（1:8 與 8:1）
    CHECK(playerprobe::stillSize(1000, 1000, 8, 1, 384, &s));
    CHECK(std::fabs(s.aspect - 8.0) < 1e-9 && s.w == 384 && s.h == 48);
    CHECK(playerprobe::stillSize(1000, 1000, 1, 8, 384, &s));
    CHECK(std::fabs(s.aspect - 0.125) < 1e-9 && s.w == 125 && s.h == 1000);
}

void testOutputAlwaysBounded()
{
    // 掃過各種寬高與 SAR：輸出一定在 32～maxWidth × 16～4096，像素數不會超過 4096×4096
    const int dims[] = {1, 2, 15, 16, 17, 31, 32, 33, 100, 384, 1000, 4096, 16384, 32767, 32768};
    const int sars[] = {-1, 0, 1, 2, 3, 7, 8, 9, 1000, 1000000, std::numeric_limits<int>::max()};
    const int maxWidths[] = {-5, 0, 1, 32, 384, 4096, 100000, std::numeric_limits<int>::max()};
    for (int w : dims) {
        for (int h : dims) {
            for (int sn : sars) {
                for (int sd : sars) {
                    for (int mw : maxWidths) {
                        playerprobe::StillSize s;
                        if (!playerprobe::stillSize(w, h, sn, sd, mw, &s)) {
                            std::printf("FAIL unexpected reject %dx%d sar %d:%d max %d\n", w, h, sn, sd, mw);
                            g_Failed++;
                            continue;
                        }
                        const int cap = std::min(4096, std::max(32, mw));
                        if (s.w < 32 || s.w > cap || s.h < 16 || s.h > 4096 || !std::isfinite(s.aspect) || s.aspect <= 0.0) {
                            std::printf("FAIL out of range %dx%d sar %d:%d max %d -> %dx%d (%g)\n", w, h, sn, sd, mw, s.w, s.h, s.aspect);
                            g_Failed++;
                        }
                    }
                }
            }
        }
    }
    // 極扁、極高的儲存尺寸（比例本身就超出 1:8～8:1）：高度被夾住，不會跟著比例長到幾萬列
    playerprobe::StillSize s;
    CHECK(playerprobe::stillSize(16, 32768, 1, 1, 384, &s));
    CHECK(s.w == 32 && s.h == 4096);
    CHECK(playerprobe::stillSize(32768, 16, 1, 1, 384, &s));
    CHECK(s.w == 384 && s.h == 16);
}

void testSeekTimestamp()
{
    int64_t ts = -1;
    CHECK(playerprobe::seekTimestamp(10.0, 1, 90000, &ts) && ts == 900000);
    CHECK(playerprobe::seekTimestamp(0.0, 1, 1000, &ts) && ts == 0);
    CHECK(playerprobe::seekTimestamp(1.5, 1001, 30000, &ts) && ts == 44);  // 1.5 × 30000 ÷ 1001 = 44.95…，照原本的做法無條件捨去
    // 壞掉的 time_base：原本是除以零再轉整數
    ts = 123;
    CHECK(!playerprobe::seekTimestamp(10.0, 0, 90000, &ts));
    CHECK(!playerprobe::seekTimestamp(10.0, 1, 0, &ts));
    CHECK(!playerprobe::seekTimestamp(10.0, -1, 90000, &ts));
    CHECK(!playerprobe::seekTimestamp(10.0, 1, -90000, &ts));
    CHECK(!playerprobe::seekTimestamp(std::numeric_limits<double>::quiet_NaN(), 1, 90000, &ts));
    CHECK(!playerprobe::seekTimestamp(std::numeric_limits<double>::infinity(), 1, 90000, &ts));
    CHECK(!playerprobe::seekTimestamp(-1.0, 1, 90000, &ts));
    CHECK(!playerprobe::seekTimestamp(1.0e18, 1, std::numeric_limits<int>::max(), &ts));  // 放不進 int64
    CHECK(!playerprobe::seekTimestamp(10.0, 1, 90000, nullptr));
    CHECK(ts == 123);  // 失敗時不動輸出
}

}  // namespace

int main()
{
    testNormalClipsUnchanged();
    testRejectsBadDimensions();
    testExtremeSarFallsBackToStorageAspect();
    testOutputAlwaysBounded();
    testSeekTimestamp();
    std::printf("probe_geom_test: %d failure(s)\n", g_Failed);
    return g_Failed;
}
