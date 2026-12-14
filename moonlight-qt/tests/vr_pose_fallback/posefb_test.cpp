// §VR-POSE-FB 離線測試（streaming/vr/vrposefallback.h）。不連 Qt／OpenXR／FFmpeg。
#include "streaming/vr/vrposefallback.h"

#include <cstdio>

static int g_fail = 0;
#define CHECK(c, msg)                       \
    do {                                    \
        if (!(c)) {                         \
            std::printf("FAIL: %s\n", msg); \
            ++g_fail;                       \
        } else {                            \
            std::printf("ok: %s\n", msg);   \
        }                                   \
    } while (0)

using namespace VrPoseFallback;

static const uint8_t kValid = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
static const uint8_t kFb = VIPLE_VR_FF_POSE_FALLBACK;

int main()
{
    Holder h;
    float rot[4] = {0, 0, 0, 1}, pos[3] = {0, 0, 0};
    // 開場：還沒有有效姿態 → 原點照舊
    CHECK(apply(h, kFb, rot, pos, 1000) == Result::KeptOrigin && rot[3] == 1.0f && pos[1] == 0.0f, "no valid pose yet: keep origin");
    // 有效的一張
    float r1[4] = {0.1f, 0.9f, -0.1f, 0.4f}, p1[3] = {-0.5f, 1.5f, -1.3f};
    CHECK(apply(h, kValid, r1, p1, 10000) == Result::Valid, "valid pose recorded");
    // 下一張沒有姿態（原點）→ 換成上一個有效的
    float r2[4] = {0, 0, 0, 1}, p2[3] = {0, 0, 0};
    CHECK(apply(h, kFb, r2, p2, 17000) == Result::Substituted && r2[1] == 0.9f && p2[1] == 1.5f && h.runs == 1 && h.run == 1,
          "fallback after valid: reuse last pose");
    float r3[4] = {0, 0, 0, 1}, p3[3] = {0, 0, 0};
    CHECK(apply(h, kFb, r3, p3, 24000) == Result::Substituted && h.run == 2 && h.runs == 1, "second fallback in the same run");
    // 姿態回來
    float r4[4] = {0, 0.5f, 0, 0.8f}, p4[3] = {0.1f, 1.6f, 0};
    CHECK(apply(h, kValid, r4, p4, 31000) == Result::Valid && h.run == 0, "valid again resets the run");
    float r5[4] = {0, 0, 0, 1}, p5[3] = {0, 0, 0};
    CHECK(apply(h, kFb, r5, p5, 38000) == Result::Substituted && r5[1] == 0.5f && h.runs == 2, "new run uses the newest valid pose");
    // 太久沒有有效姿態 → 原點照舊（等待畫面）
    float r6[4] = {0, 0, 0, 1}, p6[3] = {0, 0, 0};
    CHECK(apply(h, kFb, r6, p6, 31000 + kMaxAgeUs + 1) == Result::KeptOrigin && r6[3] == 1.0f, "too old: keep origin");
    // FALLBACK 但同時標了 POSE_VALID（不該出現）＝當成有效
    float r7[4] = {0, 0, 0.3f, 0.95f}, p7[3] = {0, 1, 0};
    CHECK(apply(h, kFb | VIPLE_VR_FF_POSE_VALID, r7, p7, 5000000) == Result::Valid, "fallback flag with POSE_VALID counts as valid");
    // 只有 REPEATED（沿用上一張 meta）也是有效
    CHECK(!poseMissing(VIPLE_VR_FF_REPEATED | kValid) && poseMissing(kFb | VIPLE_VR_FF_REPEATED), "repeated flags");
    // POS_RELATIVE 的位置不記
    Holder h2;
    float r8[4] = {0, 0, 0, 1}, p8[3] = {0.01f, 0, 0};
    CHECK(apply(h2, kValid | VIPLE_VR_FF_POS_RELATIVE, r8, p8, 1000) == Result::Valid && !h2.have, "relative position not recorded");
    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
