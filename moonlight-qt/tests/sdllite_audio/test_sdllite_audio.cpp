// §REVIEW-1213（SUMMARY 第四節）：sdllite_audio_util.h 的主機端測試（不需要 AAudio）。
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "sdllite_audio_util.h"

using namespace sdllite_audio;

static int g_fail = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL: %s\n", msg); g_fail++; } } while (0)

int main()
{
    // 只有 6／8 聲道可以下混
    for (int ch = 0; ch <= 10; ch++) {
        const bool ok = downmixSupported(ch);
        CHECK(ok == (ch == 6 || ch == 8), "downmixSupported 只收 6、8");
    }

    // 3～5 聲道：mixToStereoF32 不可讀超過輸入範圍、也不寫輸出
    {
        for (int ch = 3; ch <= 5; ch++) {
            // 剛好 1 個 frame 的輸入，後面放哨兵；舊版會讀到 s[5]
            std::vector<float> src(static_cast<size_t>(ch), 0.25f);
            float dst[2] = { 9.0f, 9.0f };
            mixToStereoF32(src.data(), dst, 1, ch);
            CHECK(dst[0] == 9.0f && dst[1] == 9.0f, "3～5 聲道不可下混（不寫輸出）");
        }
    }

    // 5.1 下混數值
    {
        const float s[6] = { 0.2f, 0.4f, 0.1f, 0.2f, 0.1f, 0.3f };
        float d[2];
        mixToStereoF32(s, d, 1, 6);
        const float l = (0.2f + 0.7071f * 0.1f + 0.7071f * 0.1f + 0.5f * 0.2f) * 0.5f;
        const float r = (0.4f + 0.7071f * 0.1f + 0.7071f * 0.3f + 0.5f * 0.2f) * 0.5f;
        CHECK(std::fabs(d[0] - l) < 1e-6f && std::fabs(d[1] - r) < 1e-6f, "5.1 下混數值");
    }
    // 7.1 下混會加 SL／SR，且削波在 ±1
    {
        const float s[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
        float d[2];
        mixToStereoF32(s, d, 1, 8);
        CHECK(d[0] == 1.0f && d[1] == 1.0f, "7.1 削波");
    }

    // 整數 frame
    CHECK(wholeFrameBytes(0, 8) == 0, "0 bytes");
    CHECK(wholeFrameBytes(7, 8) == 0, "不足一個 frame");
    CHECK(wholeFrameBytes(8, 8) == 8, "剛好一個 frame");
    CHECK(wholeFrameBytes(1923, 8) == 1920, "尾巴丟掉");
    CHECK(wholeFrameBytes(1923, 0) == 0, "frameBytes 0");
    CHECK(wholeFrameBytes(48, 24) == 48, "6ch F32");

    // 可寫空間只看真正的 readPos
    CHECK(ringFreeSpace(100, 40, 100) == 40, "一般情況");
    CHECK(ringFreeSpace(100, 0, 100) == 0, "滿了");
    CHECK(ringFreeSpace(40, 100, 100) == 100, "readPos 超前視為空");

    // 格式轉換往返
    {
        const int16_t in[4] = { -32768, -1, 0, 32767 };
        float f[4];
        int16_t out[4];
        convertS16ToF32(in, f, 4);
        convertF32ToS16(f, out, 4);
        CHECK(f[0] == -1.0f && f[2] == 0.0f, "S16→F32");
        CHECK(out[0] == -32767 && out[3] == 32766, "F32→S16 夾在範圍內");
    }

    if (g_fail) {
        std::printf("sdllite_audio: %d 項失敗\n", g_fail);
        return 1;
    }
    std::printf("sdllite_audio: PASS\n");
    return 0;
}
