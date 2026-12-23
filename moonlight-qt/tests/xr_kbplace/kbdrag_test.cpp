// VipleStream §XR-KBD-DRAG（2026-12-23）：VR 介面與桌面串流的鍵盤用白條拖動（streaming/xr/xrkbdrag.h）的單元測試。
// 不連 OpenXR、不連 Qt，不需要頭盔。建置與執行：同目錄的 build.sh。
// 驗：
//   - 命中：鍵盤中央、白條、兩者交界（沒有縫、鍵盤優先）、兩側與背後、異常數值
//   - 拖動：只有在白條上新按下才抓得住；按著滑進白條不算；抓住之後掃過按鍵仍算拖動；放開或鍵盤不見就結束；追蹤不到時不動
//   - 跟著射線走：指回原來的方向就回到原位、抓住那一刻不跳、手腕滾轉不影響
//   - 位置：來回一致、夾回範圍、正面朝向頭部、重置回預設；放開後白條與按鍵的命中跟著新位置
#include "streaming/xr/xrkbdrag.h"

#include <cmath>
#include <cstdio>
#include <limits>

using namespace xrkbdrag;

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

static bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }
static bool nearV(const Vec3& a, const Vec3& b, float eps = 1e-3f)
{
    return near(a.x, b.x, eps) && near(a.y, b.y, eps) && near(a.z, b.z, eps);
}
static Vec3 at(const Pose& p, float x, float y)
{
    const Vec3 r = rotate(p.q, Vec3{x, y, 0.0f});
    return Vec3{p.p.x + r.x, p.p.y + r.y, p.p.z + r.z};
}
static Ray aim(const Vec3& from, const Vec3& to)
{
    const Vec3 d = {to.x - from.x, to.y - from.y, to.z - from.z};
    const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    return Ray{from, Vec3{d.x / l, d.y / l, d.z / l}};
}

constexpr float kW = 1.30f, kH = 0.44f;
static const Vec3 kHead = {0.2f, 1.5f, -0.3f};
static const Vec3 kHand = {0.4f, 1.1f, -0.5f};

// 螢幕下方、後仰 30° 的鍵盤（同 xrcontext.cpp 的預設擺法），yaw＝螢幕的朝向
static Pose defaultKb(float yaw)
{
    const float t = -30.0f * xrkbplace::kPi / 180.0f;
    const float sy = std::sin(yaw * 0.5f), cy = std::cos(yaw * 0.5f), sx = std::sin(t * 0.5f), cx = std::cos(t * 0.5f);
    return Pose{Quat{cy * sx, sy * cx, -sy * sx, cy * cx}, xrkbplace::toWorld(kHead, yaw, Offset{0.0f, -0.85f, 1.6f})};
}

static void testHit()
{
    for (int deg = -180; deg < 180; deg += 45) {
        const Pose kb = defaultKb(static_cast<float>(deg) * xrkbplace::kPi / 180.0f);
        const Bar b = barFor(kW);
        Hit h = hitTest(kb, kW, kH, aim(kHead, kb.p));
        CHECK(h.target == Target::Keys && near(h.u, 0.5f) && near(h.v, 0.5f) && nearV(h.point, kb.p), "centre at %d", deg);
        h = hitTest(kb, kW, kH, aim(kHead, at(kb, 0.25f * kW, 0.25f * kH)));
        CHECK(h.target == Target::Keys && near(h.u, 0.75f) && near(h.v, 0.25f), "u right, v down at %d (%f %f)", deg, h.u, h.v);
        h = hitTest(kb, kW, kH, aim(kHead, barPose(kb, kW, kH).p));
        CHECK(h.target == Target::Bar && near(h.u, 0.5f) && near(h.v, 0.5f), "bar centre at %d", deg);
        // 鍵盤下緣內外各 1 mm：沒有縫，而且鍵盤優先
        CHECK(hitTest(kb, kW, kH, aim(kHead, at(kb, 0.0f, -kH * 0.5f + 0.001f))).target == Target::Keys, "inside edge at %d", deg);
        CHECK(hitTest(kb, kW, kH, aim(kHead, at(kb, 0.0f, -kH * 0.5f - 0.001f))).target == Target::Bar, "outside edge at %d", deg);
        // 白條兩側、白條更下面：什麼都沒打中
        CHECK(hitTest(kb, kW, kH, aim(kHead, at(kb, b.hitW * 0.5f + 0.02f, -kH * 0.5f - b.drop))).target == Target::None, "beside bar");
        CHECK(hitTest(kb, kW, kH, aim(kHead, at(kb, 0.0f, -kH * 0.5f - b.drop - b.hitH * 0.5f - 0.01f))).target == Target::None,
              "below bar");
        // 朝反方向指
        Ray back = aim(kHead, kb.p);
        back.d = Vec3{-back.d.x, -back.d.y, -back.d.z};
        CHECK(hitTest(kb, kW, kH, back).target == Target::None, "behind at %d", deg);
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(hitTest(defaultKb(0.0f), kW, kH, Ray{kHead, Vec3{nan, nan, nan}}).target == Target::None, "NaN ray");
    CHECK(hitTest(defaultKb(0.0f), 0.0f, 0.0f, aim(kHead, defaultKb(0.0f).p)).target == Target::None, "zero size");
    // 看得到的白條在命中區裡
    const Bar b = barFor(0.56f);
    CHECK(near(b.visW, 0.20f) && near(b.hitW, 0.30f) && near(b.drop, 0.028f) && b.visH < b.hitH, "same as PCVR at 0.56 m");
}

static void testGrab()
{
    const Pose kb = defaultKb(0.3f);
    const Ray onBar = aim(kHand, barPose(kb, kW, kH).p);
    const Ray onKey = aim(kHand, kb.p);
    using A = Drag::Action;
    Vec3 c;
    Drag d;
    // 按著鍵滑到白條上：不是新按下
    CHECK(d.step(true, true, onKey, Target::Keys, kb.p, true, false, true, &c) == A::None && !d.active(), "press on key");
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, true, true, true, &c) == A::None && !d.active(), "slide onto bar");
    // 有別的鍵按著、鍵盤不在、沒按扳機
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, true, false, false, &c) == A::None, "canGrab=false");
    CHECK(d.step(false, true, onBar, Target::Bar, kb.p, true, false, true, &c) == A::None, "not shown");
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, false, false, true, &c) == A::None, "no trigger");
    // 抓住；下一格沒動，位置不跳
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, true, false, true, &c) == A::Began && d.active(), "grab");
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, true, true, true, &c) == A::Moved && nearV(c, kb.p), "no jump");
    // 掃過按鍵：仍是拖動
    CHECK(d.step(true, true, onKey, Target::Keys, kb.p, true, true, true, &c) == A::Moved && d.active() && c.y > kb.p.y,
          "sweep over keys keeps dragging");
    // 追蹤不到：不動、不放開
    CHECK(d.step(true, false, onKey, Target::None, kb.p, true, true, true, &c) == A::None && d.active(), "ray lost");
    // 幾乎垂直的射線、NaN：不動
    CHECK(d.step(true, true, Ray{kHand, Vec3{0.0f, -1.0f, 0.0f}}, Target::None, kb.p, true, true, true, &c) == A::None && d.active(),
          "vertical ray");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(d.step(true, true, Ray{kHand, Vec3{nan, nan, nan}}, Target::None, kb.p, true, true, true, &c) == A::None && d.active(), "NaN ray");
    // 指回原來的地方：回到原位
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, true, true, true, &c) == A::Moved && nearV(c, kb.p), "back to start");
    // 手往前伸：跟著往前
    Ray pushed = onBar;
    pushed.o = Vec3{onBar.o.x + 0.1f, onBar.o.y, onBar.o.z - 0.2f};
    CHECK(d.step(true, true, pushed, Target::Bar, kb.p, true, true, true, &c) == A::Moved &&
              nearV(c, Vec3{kb.p.x + 0.1f, kb.p.y, kb.p.z - 0.2f}),
          "hand translation");
    // 放開
    CHECK(d.step(true, true, onKey, Target::Keys, kb.p, false, true, true, &c) == A::Ended && !d.active(), "release");
    // 放開之後按著的狀態不會自己再抓住
    CHECK(d.step(true, true, onBar, Target::Bar, kb.p, false, false, true, &c) == A::None, "idle");
    // 鍵盤關掉、cancel
    d.step(true, true, onBar, Target::Bar, kb.p, true, false, true, &c);
    CHECK(d.step(false, true, onBar, Target::None, kb.p, true, true, true, &c) == A::Ended && !d.active(), "keyboard gone");
    d.step(true, true, onBar, Target::Bar, kb.p, true, false, true, &c);
    d.cancel();
    CHECK(!d.active() && d.step(true, true, onBar, Target::Bar, kb.p, true, true, true, &c) == A::None, "cancel, still held");
}

static void testPlacement()
{
    Placement pl;
    Pose p;
    CHECK(!pl.moved() && !pl.pose(kHead, 0.0f, &p), "default until moved");
    for (int deg = -180; deg < 180; deg += 30) {
        const float yaw = static_cast<float>(deg) * xrkbplace::kPi / 180.0f;
        const Vec3 want = xrkbplace::toWorld(kHead, yaw, Offset{0.5f, -0.3f, 0.9f});
        CHECK(pl.set(kHead, yaw, want, 2.0f) && pl.moved() && pl.pose(kHead, yaw, &p) && nearV(p.p, want), "round trip at %d", deg);
        // 正面（+Z）朝向頭部
        const Vec3 n = rotate(p.q, Vec3{0.0f, 0.0f, 1.0f});
        const Ray toHead = aim(p.p, kHead);
        CHECK(nearV(n, toHead.d), "faces the head at %d", deg);
        // 沒有歪：鍵盤的右方是水平的
        CHECK(near(rotate(p.q, Vec3{1.0f, 0.0f, 0.0f}).y, 0.0f), "level at %d", deg);
        // 換一個擺放（介面重建 XrContext、頭在別處）：相對位置不變
        const Vec3 head2 = {-1.0f, 1.2f, 2.0f};
        CHECK(pl.pose(head2, yaw + 1.0f, &p) && nearV(p.p, xrkbplace::toWorld(head2, yaw + 1.0f, Offset{0.5f, -0.3f, 0.9f})), "re-placed");
    }
    // 夾回範圍：太近、比螢幕遠、太高、太低；方向不變
    pl.set(kHead, 0.0f, xrkbplace::toWorld(kHead, 0.0f, Offset{0.06f, -0.2f, 0.08f}), 2.0f);
    CHECK(near(pl.offset().right, 0.21f) && near(pl.offset().fwd, 0.28f), "near clamp %f %f", pl.offset().right, pl.offset().fwd);
    pl.set(kHead, 0.0f, xrkbplace::toWorld(kHead, 0.0f, Offset{0.0f, -0.2f, 3.0f}), 2.0f);
    CHECK(near(pl.offset().fwd, 2.0f), "not behind the screen %f", pl.offset().fwd);
    pl.set(kHead, 0.0f, xrkbplace::toWorld(kHead, 0.0f, Offset{0.0f, 5.0f, 1.0f}), 2.0f);
    CHECK(near(pl.offset().up, kMaxVert), "high clamp");
    pl.set(kHead, 0.0f, xrkbplace::toWorld(kHead, 0.0f, Offset{0.0f, -5.0f, 1.0f}), 2.0f);
    CHECK(near(pl.offset().up, -kMaxVert), "low clamp");
    // 正下方與異常數值：維持上一個位置
    const float before = pl.offset().up;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!pl.set(kHead, 0.0f, Vec3{kHead.x, kHead.y - 1.0f, kHead.z}, 2.0f) && near(pl.offset().up, before), "straight below ignored");
    CHECK(!pl.set(kHead, 0.0f, Vec3{nan, 0.0f, 0.0f}, 2.0f) && pl.moved(), "NaN ignored");
    pl.reset();
    CHECK(!pl.moved() && !pl.pose(kHead, 0.0f, &p), "reset -> default");
}

// 整段流程：抓白條拖到右上方、放開；之後指新位置打得到同一顆鍵，指舊位置打不到
static void testDragThenType()
{
    const float yaw = 0.4f;
    Placement pl;
    Drag d;
    const Pose start = defaultKb(yaw);
    Pose kb = start;
    const Vec3 from = barPose(kb, kW, kH).p;
    const Vec3 r = rotate(kb.q, Vec3{1.0f, 0.0f, 0.0f});
    bool held = false;
    for (int i = 0; i <= 60; i++) {
        const float k = static_cast<float>(i) / 50.0f;
        const float s = k > 1.0f ? 1.0f : k;
        const Ray ray = aim(kHand, Vec3{from.x + r.x * 0.4f * s, from.y + 0.6f * s, from.z + r.z * 0.4f * s});
        const bool now = i > 0 && i < 60;
        const Hit h = hitTest(kb, kW, kH, ray);
        Vec3 c;
        const Drag::Action a = d.step(true, true, ray, h.target, kb.p, now, held, true, &c);
        held = now;
        CHECK(i == 1 ? a == Drag::Action::Began : i > 1 && i < 60 ? a == Drag::Action::Moved : i == 60 ? a == Drag::Action::Ended : true,
              "step %d", i);
        if (a == Drag::Action::Moved) {
            pl.set(kHead, yaw, c, 2.0f);
            pl.pose(kHead, yaw, &kb);
        }
    }
    CHECK(kb.p.y > start.p.y + 0.3f, "moved up: %f -> %f", start.p.y, kb.p.y);
    const Hit h = hitTest(kb, kW, kH, aim(kHand, at(kb, -0.3f * kW, 0.1f * kH)));
    CHECK(h.target == Target::Keys && near(h.u, 0.2f) && near(h.v, 0.4f), "same key at the new spot (%f %f)", h.u, h.v);
    CHECK(hitTest(kb, kW, kH, aim(kHand, at(start, -0.3f * kW, -0.4f * kH))).target == Target::None, "old spot is empty");
    CHECK(hitTest(kb, kW, kH, aim(kHand, barPose(kb, kW, kH).p)).target == Target::Bar, "bar at the new spot");
}

int main()
{
    testHit();
    testGrab();
    testPlacement();
    testDragThenType();
    std::printf("kbdrag_test: %d passed, %d failed\n", g_Pass, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
