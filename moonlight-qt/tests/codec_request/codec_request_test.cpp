// VipleStream §CODEC-LOG（2026-12-19）：使用者指定的影像編碼有沒有被換掉（streaming/codecrequest.h）。不連 Qt
#include "streaming/codecrequest.h"

#include <cstdio>
#include <cstring>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, msg);         \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

using CodecRequest::Family;

int main()
{
    // ── 沒有指定就不算被換掉 ──
    CHECK(!CodecRequest::replaced(Family::Auto, VIDEO_FORMAT_H264), "auto: H.264 is not a replacement");
    CHECK(!CodecRequest::replaced(Family::Auto, VIDEO_FORMAT_H265), "auto: HEVC is not a replacement");
    CHECK(!CodecRequest::replaced(Family::Auto, VIDEO_FORMAT_AV1_MAIN8), "auto: AV1 is not a replacement");
    CHECK(!CodecRequest::replaced(Family::Auto, 0), "auto: nothing negotiated");

    // ── 回報的那個情況：指定 AV1、主機只有 HEVC ──
    CHECK(CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_H265), "AV1 requested, HEVC streamed");
    CHECK(CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_H265_MAIN10), "AV1 requested, HEVC Main10 streamed");
    CHECK(CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_H264), "AV1 requested, H.264 streamed");
    CHECK(!CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_AV1_MAIN8), "AV1 requested, AV1 streamed");
    CHECK(!CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_AV1_MAIN10), "AV1 10-bit is still AV1");
    CHECK(!CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_AV1_HIGH8_444), "AV1 4:4:4 is still AV1");
    CHECK(!CodecRequest::replaced(Family::Av1, VIDEO_FORMAT_AV1_HIGH10_444), "AV1 4:4:4 10-bit is still AV1");

    // ── 其他指定 ──
    CHECK(CodecRequest::replaced(Family::Hevc, VIDEO_FORMAT_H264), "HEVC requested, H.264 streamed");
    CHECK(CodecRequest::replaced(Family::Hevc, VIDEO_FORMAT_AV1_MAIN8), "HEVC requested, AV1 streamed");
    CHECK(!CodecRequest::replaced(Family::Hevc, VIDEO_FORMAT_H265_REXT10_444), "HEVC RExt is still HEVC");
    CHECK(CodecRequest::replaced(Family::H264, VIDEO_FORMAT_H265), "H.264 requested, HEVC streamed");
    CHECK(!CodecRequest::replaced(Family::H264, VIDEO_FORMAT_H264_HIGH8_444), "H.264 4:4:4 is still H.264");
    CHECK(CodecRequest::replaced(Family::PyroWave, VIDEO_FORMAT_H265), "PyroWave requested, HEVC streamed");
    CHECK(!CodecRequest::replaced(Family::PyroWave, VIDEO_FORMAT_PYROWAVE_MAIN8), "PyroWave requested, PyroWave streamed");
    CHECK(!CodecRequest::replaced(Family::PyroWave, VIDEO_FORMAT_PYROWAVE_444_10), "PyroWave 4:4:4 10-bit is still PyroWave");
    CHECK(CodecRequest::replaced(Family::Av1, 0), "a format of 0 never satisfies a request");

    // ── 遮罩互不重疊、每個 VIDEO_FORMAT_* 都有名稱 ──
    const Family all[] = {Family::H264, Family::Hevc, Family::Av1, Family::PyroWave};
    for (const Family a : all) {
        CHECK(CodecRequest::familyMask(a) != 0, "every codec has a mask");
        for (const Family b : all) {
            if (a != b) {
                CHECK((CodecRequest::familyMask(a) & CodecRequest::familyMask(b)) == 0, "codec masks do not overlap");
            }
        }
    }
    CHECK(CodecRequest::familyMask(Family::Auto) == 0, "auto has no mask");

    const int formats[] = {
        VIDEO_FORMAT_H264, VIDEO_FORMAT_H264_HIGH8_444,
        VIDEO_FORMAT_H265, VIDEO_FORMAT_H265_MAIN10, VIDEO_FORMAT_H265_REXT8_444, VIDEO_FORMAT_H265_REXT10_444,
        VIDEO_FORMAT_AV1_MAIN8, VIDEO_FORMAT_AV1_MAIN10, VIDEO_FORMAT_AV1_HIGH8_444, VIDEO_FORMAT_AV1_HIGH10_444,
        VIDEO_FORMAT_PYROWAVE_MAIN8, VIDEO_FORMAT_PYROWAVE_MAIN10, VIDEO_FORMAT_PYROWAVE_444_8, VIDEO_FORMAT_PYROWAVE_444_10,
    };
    for (const int f : formats) {
        CHECK(std::strcmp(CodecRequest::formatName(f), "unknown") != 0, "every video format has a codec name");
        int owners = 0;
        for (const Family a : all) {
            if (!CodecRequest::replaced(a, f)) {
                owners++;
                CHECK(std::strcmp(CodecRequest::formatName(f), CodecRequest::familyName(a)) == 0, "format name matches its codec name");
            }
        }
        CHECK(owners == 1, "every video format belongs to exactly one codec");
    }
    CHECK(std::strcmp(CodecRequest::formatName(0), "unknown") == 0, "format 0 has no name");
    CHECK(std::strcmp(CodecRequest::familyName(Family::Auto), "Auto") == 0, "auto name");

    if (g_Fail == 0) {
        std::printf("codec_request_test: all checks passed\n");
        return 0;
    }
    std::printf("codec_request_test: %d check(s) failed\n", g_Fail);
    return 1;
}
