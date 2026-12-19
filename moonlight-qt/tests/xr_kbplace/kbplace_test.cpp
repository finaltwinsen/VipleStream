// VipleStream §VR-KBD-REMEMBER（2026-12-19）：VR 串流虛擬鍵盤記住位置（streaming/xr/xrkbplace.h）的單元測試。
// 不連 OpenXR、不連 Qt，不需要頭盔。建置與執行：同目錄的 build.sh（msys2 ucrt64 或 Linux 的 g++）；MSVC：
//   cl /nologo /std:c++17 /EHsc /utf-8 /W4 /I..\..\app kbplace_test.cpp
// 驗：
//   - 預設偏移算出的位置和 xrcontext.cpp §VR-KBD 原本的式子（head + (-sin yaw*0.55, -0.32, -cos yaw*0.55)）在各種 yaw 下一致
//   - yawFromForward 和原本的算法一致（頭部轉 yaw 後的前方向量 → 同一個 yaw）
//   - 世界 → 偏移 → 世界來回不變；偏移與 yaw 無關（同一個相對位置在任何 yaw 下算出同一組偏移）
//   - 右方真的是使用者的右邊（yaw＝90° 向左轉後，右方＝原本的前方 -Z）
//   - faceHead 在預設位置得到的朝向＝正對頭部、後仰約 30°（和原本固定的 30° 只差 0.2°）
//   - sanitize：預設照用；稍微超出夾回；背後、太近、太遠、非有限數回預設
//   - learn：偏移相對打開時的頭部朝向（拖到側邊也記得、同朝向重開回原位）；轉身後才拖退回當下朝向
//   - format／parse 來回、拒絕壞字串
#include "streaming/xr/xrkbplace.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

using namespace xrkbplace;

static int g_Fail = 0;
static int g_Pass = 0;
#define CHECK(cond, ...)                                                \
    do {                                                                \
        if (!(cond)) {                                                  \
            g_Fail++;                                                   \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                   \
            std::printf("\n");                                          \
        }                                                               \
        else {                                                          \
            g_Pass++;                                                   \
        }                                                               \
    } while (0)

static bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// 以 yaw 繞 Y 軸旋轉向量（四元數 {0, sin(yaw/2), 0, cos(yaw/2)} 作用在 v 上，展開成矩陣）
static Vec3 rotY(float yaw, const Vec3& v)
{
    const float c = std::cos(yaw), s = std::sin(yaw);
    return Vec3{c * v.x + s * v.z, v.y, -s * v.x + c * v.z};
}

static void testDefaultMatchesLegacy()
{
    const Vec3 heads[] = {{0.0f, 1.6f, 0.0f}, {0.4f, 1.2f, -0.7f}, {-2.0f, 0.0f, 3.0f}};
    for (const Vec3& head : heads) {
        for (int deg = -180; deg <= 180; deg += 15) {
            const float yaw = static_cast<float>(deg) * kPi / 180.0f;
            const Vec3 p = toWorld(head, yaw, defaultOffset());
            // xrcontext.cpp §VR-KBD 原本的式子
            const Vec3 legacy = {head.x - std::sin(yaw) * 0.55f, head.y - 0.32f, head.z - std::cos(yaw) * 0.55f};
            CHECK(near(p.x, legacy.x) && near(p.y, legacy.y) && near(p.z, legacy.z), "yaw %d: (%f,%f,%f) vs (%f,%f,%f)", deg,
                  p.x, p.y, p.z, legacy.x, legacy.y, legacy.z);
        }
    }
}

static void testYawFromForward()
{
    for (int deg = -175; deg <= 180; deg += 5) {
        const float yaw = static_cast<float>(deg) * kPi / 180.0f;
        // 頭部轉 yaw 之後的前方（-Z 轉過去），再加一點低頭（y 分量不影響 yaw）
        Vec3 f = rotY(yaw, Vec3{0.0f, 0.0f, -1.0f});
        f.y = -0.4f;
        const float got = yawFromForward(f.x, f.z);
        float diff = got - yaw;
        while (diff > kPi) diff -= 2.0f * kPi;
        while (diff < -kPi) diff += 2.0f * kPi;
        CHECK(std::fabs(diff) < 1e-4f, "yaw %d: got %f", deg, got);
        // forwardOf 要和旋轉後的前方相同
        const Vec3 fo = forwardOf(yaw);
        const Vec3 fr = rotY(yaw, Vec3{0.0f, 0.0f, -1.0f});
        CHECK(near(fo.x, fr.x) && near(fo.z, fr.z), "forwardOf yaw %d", deg);
        const Vec3 ro = rightOf(yaw);
        const Vec3 rr = rotY(yaw, Vec3{1.0f, 0.0f, 0.0f});
        CHECK(near(ro.x, rr.x) && near(ro.z, rr.z), "rightOf yaw %d", deg);
    }
    CHECK(yawFromForward(0.0f, 0.0f) == 0.0f, "straight down -> 0");
}

static void testRoundTrip()
{
    const Vec3 head = {0.3f, 1.5f, -0.2f};
    const Offset offs[] = {{0.0f, -0.32f, 0.55f}, {0.25f, -0.10f, 0.40f}, {-0.30f, 0.05f, 0.80f}, {0.10f, -0.60f, 0.35f}};
    for (const Offset& o : offs) {
        for (int deg = -180; deg <= 180; deg += 30) {
            const float yaw = static_cast<float>(deg) * kPi / 180.0f;
            const Vec3 w = toWorld(head, yaw, o);
            const Offset back = fromWorld(head, yaw, w);
            CHECK(near(back.right, o.right) && near(back.up, o.up) && near(back.fwd, o.fwd), "yaw %d: (%f,%f,%f)", deg, back.right,
                  back.up, back.fwd);
        }
    }
    // 右方＝使用者的右手邊：yaw 0 時 right>0 → +X；向左轉 90°（yaw +90°，前方變成 -X）時右方是 -Z
    const Vec3 r0 = toWorld(Vec3{}, 0.0f, Offset{0.2f, 0.0f, 0.0f});
    CHECK(near(r0.x, 0.2f) && near(r0.z, 0.0f), "yaw 0 right -> +X (%f,%f)", r0.x, r0.z);
    const float yaw90 = kPi / 2.0f;
    const Vec3 f90 = forwardOf(yaw90);
    CHECK(near(f90.x, -1.0f) && near(f90.z, 0.0f), "yaw +90 forward -> -X");
    const Vec3 r90 = toWorld(Vec3{}, yaw90, Offset{0.2f, 0.0f, 0.0f});
    CHECK(near(r90.x, 0.0f) && near(r90.z, -0.2f), "yaw +90 right -> -Z (%f,%f)", r90.x, r90.z);
}

static void testFaceHead()
{
    const Vec3 head = {0.0f, 1.6f, 0.0f};
    for (int deg = -170; deg <= 180; deg += 10) {
        const float yaw = static_cast<float>(deg) * kPi / 180.0f;
        const Vec3 c = toWorld(head, yaw, defaultOffset());
        float fy = 0.0f, ft = 0.0f;
        CHECK(faceHead(head, c, &fy, &ft), "faceHead ok at yaw %d", deg);
        float diff = fy - yaw;
        while (diff > kPi) diff -= 2.0f * kPi;
        while (diff < -kPi) diff += 2.0f * kPi;
        CHECK(std::fabs(diff) < 1e-4f, "face yaw %d: got %f", deg, fy);
        // 頭在上方 → 往後仰（負的 tilt），預設位置約 -30.2°
        CHECK(std::fabs(ft * 180.0f / kPi + 30.19f) < 0.05f, "tilt %f deg", ft * 180.0f / kPi);
    }
    // 正下方：方向不可靠
    float y = 0.0f, t = 0.0f;
    CHECK(!faceHead(head, Vec3{0.01f, 1.0f, 0.01f}, &y, &t), "directly below -> false");
    // 很低很近：後仰夾在 -80°
    CHECK(faceHead(head, Vec3{0.0f, 0.0f, -0.10f}, &y, &t) && near(t, -1.396f), "tilt clamp low %f", t);
    // 比眼睛高很多：前傾夾在 +30°
    CHECK(faceHead(head, Vec3{0.0f, 3.0f, -0.30f}, &y, &t) && near(t, 0.524f), "tilt clamp high %f", t);
}

static void testSanitize()
{
    Result r = sanitize(defaultOffset());
    CHECK(r.verdict == Verdict::Use && near(r.off.up, kDefaultUp) && near(r.off.fwd, kDefaultFwd), "default used");
    r = sanitize(Offset{0.25f, -0.15f, 0.45f});
    CHECK(r.verdict == Verdict::Use && near(r.off.right, 0.25f), "reasonable offset used");

    // 太近（水平 0.2 m）→ 夾到 0.30 m、方向不變
    r = sanitize(Offset{0.0f, -0.2f, 0.20f});
    CHECK(r.verdict == Verdict::Clamped && near(r.off.fwd, kMinHoriz) && near(r.off.right, 0.0f) && near(r.off.up, -0.2f),
          "near clamp (%f,%f,%f)", r.off.right, r.off.up, r.off.fwd);
    // 偏右 60° → 夾到 45°，水平距離不變
    {
        const float b = 60.0f * kPi / 180.0f;
        r = sanitize(Offset{0.6f * std::sin(b), -0.3f, 0.6f * std::cos(b)});
        const float nb = std::atan2(r.off.right, r.off.fwd) * 180.0f / kPi;
        const float nh = std::sqrt(r.off.right * r.off.right + r.off.fwd * r.off.fwd);
        CHECK(r.verdict == Verdict::Clamped && std::fabs(nb - 45.0f) < 0.01f && near(nh, 0.6f), "bearing clamp %f %f", nb, nh);
    }
    // 偏左同理（負方向）
    {
        const float b = -70.0f * kPi / 180.0f;
        r = sanitize(Offset{0.5f * std::sin(b), -0.3f, 0.5f * std::cos(b)});
        const float nb = std::atan2(r.off.right, r.off.fwd) * 180.0f / kPi;
        CHECK(r.verdict == Verdict::Clamped && std::fabs(nb + 45.0f) < 0.01f, "bearing clamp left %f", nb);
    }
    // 太遠（水平 1.5 m）→ 夾到 1.0 m
    r = sanitize(Offset{0.0f, -0.3f, 1.5f});
    CHECK(r.verdict == Verdict::Clamped && near(r.off.fwd, kMaxHoriz), "far clamp %f", r.off.fwd);
    // 太低、太高
    r = sanitize(Offset{0.0f, -0.9f, 0.5f});
    CHECK(r.verdict == Verdict::Clamped && near(r.off.up, kMinUp), "low clamp %f", r.off.up);
    r = sanitize(Offset{0.0f, 0.4f, 0.5f});
    CHECK(r.verdict == Verdict::Clamped && near(r.off.up, kMaxUp), "high clamp %f", r.off.up);
    // 夾過的結果再過一次要照用（冪等），存檔成毫米再讀回來也一樣
    {
        const Offset cases[] = {{0.5f, -0.95f, 0.15f}, {-0.2f, 0.5f, 1.4f}, {0.05f, -0.2f, 0.1f}};
        for (const Offset& c : cases) {
            const Result r1 = sanitize(c);
            const Result r2 = sanitize(r1.off);
            Offset saved;
            const bool ok = parse(format(r1.off), &saved);
            const Result r3 = sanitize(saved);
            CHECK(r1.verdict == Verdict::Clamped && r2.verdict == Verdict::Use && ok && r3.verdict == Verdict::Use,
                  "clamp idempotent %d %d %d (%s)", static_cast<int>(r1.verdict), static_cast<int>(r2.verdict),
                  static_cast<int>(r3.verdict), r1.reason);
        }
    }
    // 剛好在邊界上的值照用
    r = sanitize(Offset{0.0f, kMinUp, kMinHoriz});
    CHECK(r.verdict == Verdict::Use, "boundary used %d", static_cast<int>(r.verdict));

    // 回預設
    r = sanitize(Offset{0.0f, -0.3f, -0.5f});
    CHECK(r.verdict == Verdict::Reset && near(r.off.fwd, kDefaultFwd), "behind -> reset (%s)", r.reason);
    r = sanitize(Offset{0.6f, -0.3f, 0.1f});  // 偏右約 80°
    CHECK(r.verdict == Verdict::Reset, "far to the side -> reset (%s)", r.reason);
    r = sanitize(Offset{0.0f, -0.05f, 0.08f});
    CHECK(r.verdict == Verdict::Reset, "in the face -> reset (%s)", r.reason);
    r = sanitize(Offset{0.0f, -0.3f, 2.5f});
    CHECK(r.verdict == Verdict::Reset, "thrown away -> reset (%s)", r.reason);
    r = sanitize(Offset{0.005f, -0.6f, 0.005f});
    CHECK(r.verdict == Verdict::Reset, "straight below -> reset (%s)", r.reason);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    CHECK(sanitize(Offset{nan, -0.3f, 0.5f}).verdict == Verdict::Reset, "NaN -> reset");
    CHECK(sanitize(Offset{0.0f, inf, 0.5f}).verdict == Verdict::Reset, "inf -> reset");
    // 回預設時給的是預設偏移（呼叫端直接用也不會出錯）
    r = sanitize(Offset{nan, nan, nan});
    CHECK(near(r.off.right, 0.0f) && near(r.off.up, kDefaultUp) && near(r.off.fwd, kDefaultFwd), "reset gives default");
}

static void testFormatParse()
{
    Offset o{0.123f, -0.456f, 0.789f};
    const std::string s = format(o);
    CHECK(s == "1,123,-456,789", "format %s", s.c_str());
    Offset p;
    CHECK(parse(s, &p) && near(p.right, 0.123f) && near(p.up, -0.456f) && near(p.fwd, 0.789f), "parse back");
    CHECK(format(defaultOffset()) == "1,0,-320,550", "default format %s", format(defaultOffset()).c_str());
    const char* bad[] = {"", "1", "1,2,3", "1,2,3,4,5", "2,0,-320,550", "1,0,-320,550x", "1,0,,550", "1, 0,-320,550",
                         "1,0.5,-320,550", "1,0,-320,99999", "x,0,-320,550", "1,+0,-320,550", "1,99999999999999999999,0,0"};
    for (const char* b : bad) {
        Offset q{9.0f, 9.0f, 9.0f};
        CHECK(!parse(b, &q) && q.right == 9.0f, "should reject \"%s\"", b);
    }
}

static void testLearn()
{
    const Vec3 head = {0.2f, 1.5f, -0.4f};
    for (int deg = -180; deg <= 180; deg += 30) {
        const float openYaw = static_cast<float>(deg) * kPi / 180.0f;
        // 打開時朝 openYaw，把鍵盤拖到右前方 40°、0.6 m、低 0.25 m，拖的時候眼睛看著鍵盤（頭轉向右 40°）
        const float b = 40.0f * kPi / 180.0f;
        const Offset want{0.6f * std::sin(b), -0.25f, 0.6f * std::cos(b)};
        const Vec3 c = toWorld(head, openYaw, want);
        const float nowYaw = openYaw - b;  // 向右轉＝yaw 變小
        const Result r = learn(head, openYaw, nowYaw, true, c);
        CHECK(r.verdict == Verdict::Use && near(r.off.right, want.right) && near(r.off.up, want.up) && near(r.off.fwd, want.fwd),
              "learn keeps side offset at yaw %d (%f,%f,%f)", deg, r.off.right, r.off.up, r.off.fwd);
        // 同一個朝向再打開＝回到原位
        const Vec3 again = toWorld(head, openYaw, r.off);
        CHECK(near(again.x, c.x) && near(again.y, c.y) && near(again.z, c.z), "reopen same spot at yaw %d", deg);
        // 打開之後轉身 120° 才把鍵盤拖到眼前：相對打開時的朝向在背後，退回當下的朝向
        const float turned = openYaw + 120.0f * kPi / 180.0f;
        const Vec3 c2 = toWorld(head, turned, Offset{0.0f, -0.3f, 0.5f});
        const Result r2 = learn(head, openYaw, turned, true, c2);
        CHECK(r2.verdict == Verdict::Use && near(r2.off.right, 0.0f) && near(r2.off.fwd, 0.5f), "fallback to current yaw at %d", deg);
        // 當下朝向不可靠就不退回
        CHECK(learn(head, openYaw, turned, false, c2).verdict == Verdict::Reset, "no fallback without a valid yaw at %d", deg);
        // 兩個朝向都在背後＝回預設
        const Vec3 c3 = toWorld(head, openYaw, Offset{0.0f, -0.3f, -0.6f});
        CHECK(learn(head, openYaw, openYaw, true, c3).verdict == Verdict::Reset, "behind both -> reset at %d", deg);
    }
}

int main()
{
    testDefaultMatchesLegacy();
    testYawFromForward();
    testRoundTrip();
    testFaceHead();
    testSanitize();
    testLearn();
    testFormatParse();
    std::printf("kbplace_test: %d passed, %d failed\n", g_Pass, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
