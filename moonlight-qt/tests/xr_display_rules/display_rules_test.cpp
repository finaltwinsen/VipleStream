// VipleStream §VR-LATCH-HZ／§VR-SYNTH-EYE-CENTRE／§VR-SHELL-VIS／§VR-SHELL-SMOOTH（2026-12-18）：四組純邏輯的單元測試（不連 Qt、不連 OpenXR）。
//   streaming/xr/xrdisplayhz.h ：穩定的顯示更新率、延後挑影像照更新率換算（120 Hz 一定原值）
//   streaming/xr/xreyecentre.h ：每眼投影的正前方在影像裡的位置
//   streaming/xr/xrshellvis.h  ：頭盔 VR 介面看不看得到（停止／恢復重畫的判斷與遲滯）
//   streaming/xr/xrshellscroll.h：頭盔 VR 介面捲動平不平順的量測
// 建置：見 build.sh（g++ -std=c++17 -I../../app display_rules_test.cpp）
#include "streaming/xr/xrdisplayhz.h"
#include "streaming/xr/xreyecentre.h"
#include "streaming/xr/xrshellscroll.h"
#include "streaming/xr/xrshellvis.h"

#include <cmath>
#include <cstdio>
#include <limits>

static int g_Fail = 0;
#define CHECK(cond, ...)                                                \
    do {                                                                \
        if (!(cond)) {                                                  \
            g_Fail++;                                                   \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                   \
            std::printf("\n");                                          \
        }                                                               \
    } while (0)

namespace {

constexpr float kDeg = 0.017453293f;
constexpr uint64_t kMs = 1000000ull;  // ns

bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

// ── xrdisplayhz.h ──

void testStableHz()
{
    xrdisp::StableHz s;
    // 120 Hz，週期在 8170～8500 µs 之間抖（實測範圍）：相鄰兩格差超過 1％ 的那幾格讓計數重來
    int changes = 0;
    for (int i = 0; i < 19; i++) {
        changes += s.update(8333333ull) ? 1 : 0;
    }
    CHECK(changes == 0 && s.hz() == 0.0f, "not stable yet after 19 equal periods: hz=%.2f", s.hz());
    changes += s.update(8333333ull) ? 1 : 0;
    CHECK(changes == 0, "20 periods = 19 equal pairs: still not stable");
    changes += s.update(8333333ull) ? 1 : 0;
    CHECK(changes == 1 && near(s.hz(), 120.0f, 0.01f), "stable at 120: hz=%.3f changes=%d", s.hz(), changes);
    // 小抖動（< 1％）不改值
    for (int i = 0; i < 200; i++) {
        changes += s.update(i % 2 ? 8340000ull : 8330000ull) ? 1 : 0;
    }
    CHECK(changes == 1, "small jitter changed the value: changes=%d hz=%.3f", changes, s.hz());
    // 節流（週期短暫變兩倍，幾格）不改值
    for (int i = 0; i < 5; i++) {
        changes += s.update(16666666ull) ? 1 : 0;
    }
    for (int i = 0; i < 30; i++) {
        changes += s.update(8333333ull) ? 1 : 0;
    }
    CHECK(changes == 1 && near(s.hz(), 120.0f, 0.01f), "throttle blip changed the value: changes=%d hz=%.3f", changes, s.hz());
    // 換到 144 Hz：穩定 20 格後才換
    for (int i = 0; i < 20; i++) {
        changes += s.update(6944444ull) ? 1 : 0;
    }
    CHECK(changes == 1, "144 too early");
    changes += s.update(6944444ull) ? 1 : 0;
    CHECK(changes == 2 && near(s.hz(), 144.0f, 0.01f), "144: hz=%.3f", s.hz());
    // 0＝沒有週期：計數重來，值留著
    changes += s.update(0) ? 1 : 0;
    CHECK(changes == 2 && near(s.hz(), 144.0f, 0.01f), "period 0 kept the value");
    s.reset();
    CHECK(s.hz() == 0.0f, "reset");
}

void testLatchScale()
{
    using xrdisp::latchScaledUs;
    // 120 Hz（含 ±3％ 量測誤差）：一律原值——120 Hz 的場次行為完全不變
    for (float hz : {120.0f, 119.88f, 120.4f, 117.0f, 123.5f}) {
        for (uint32_t v : {0u, 1u, 3000u, 2500u, 6000u, 20000u}) {
            CHECK(latchScaledUs(v, hz) == v, "%.2f Hz: %u -> %u", hz, v, latchScaledUs(v, hz));
        }
    }
    // 還不知道（0、負、NaN、無限大）：原值
    CHECK(latchScaledUs(3000u, 0.0f) == 3000u, "unknown");
    CHECK(latchScaledUs(3000u, -5.0f) == 3000u, "negative");
    CHECK(latchScaledUs(3000u, std::numeric_limits<float>::quiet_NaN()) == 3000u, "nan");
    CHECK(latchScaledUs(3000u, std::numeric_limits<float>::infinity()) == 3000u, "inf");
    // 比 120 Hz 高：等比縮短
    CHECK(latchScaledUs(3000u, 144.0f) == 2500u, "144: %u", latchScaledUs(3000u, 144.0f));
    CHECK(latchScaledUs(6000u, 144.0f) == 5000u, "144 span: %u", latchScaledUs(6000u, 144.0f));
    CHECK(latchScaledUs(3000u, 143.86f) == 2502u, "144 measured: %u", latchScaledUs(3000u, 143.86f));
    CHECK(latchScaledUs(3000u, 240.0f) == 1500u, "240: %u", latchScaledUs(3000u, 240.0f));
    // 比 120 Hz 低：只縮不放
    for (float hz : {90.0f, 72.0f, 60.0f, 100.0f}) {
        CHECK(latchScaledUs(3000u, hz) == 3000u, "%.0f Hz must not grow: %u", hz, latchScaledUs(3000u, hz));
    }
    // 等待的空間：延後＋等待 ≤ 6 ms（120 Hz 的值）照同樣規則換算
    using xrdisp::latchWaitRoomUs;
    CHECK(latchWaitRoomUs(2000u, 3000u, 6000u, 120.0f) == 2000u, "120: wait fits");
    CHECK(latchWaitRoomUs(4000u, 3000u, 6000u, 120.0f) == 3000u, "120: wait clipped to 3000");
    CHECK(latchWaitRoomUs(4000u, 3000u, 6000u, 0.0f) == 3000u, "unknown = 120 values");
    CHECK(latchWaitRoomUs(4000u, 2500u, 6000u, 144.0f) == 2500u, "144: span 5000 - delay 2500");
    CHECK(latchWaitRoomUs(4000u, 7000u, 6000u, 120.0f) == 0u, "delay above the span: no wait");
    CHECK(latchWaitRoomUs(0u, 3000u, 6000u, 144.0f) == 0u, "wait off");
}

// ── xreyecentre.h ──

void testEyeCentre()
{
    using xreye::centre;
    using xreye::fromAngles;
    CHECK(centre(1.0f, 1.0f) == 0.5f, "symmetric = exactly 0.5");
    CHECK(centre(0.0f, 0.0f) == 0.5f, "no fov yet");
    CHECK(centre(std::numeric_limits<float>::quiet_NaN(), 1.0f) == 0.5f, "nan");
    CHECK(centre(std::numeric_limits<float>::infinity(), 1.0f) == 0.5f, "inf");
    CHECK(centre(-1.0f, 1.0f) == 0.5f, "sum 0");
    CHECK(centre(1.0f, 0.0f) == 0.95f, "clamped high: %.3f", centre(1.0f, 0.0f));
    CHECK(centre(0.0f, 1.0f) == 0.05f, "clamped low: %.3f", centre(0.0f, 1.0f));
    CHECK(near(centre(1.0f, 3.0f), 0.25f, 1e-6f), "1:3");
    // 全 0（還沒 xrLocateViews）＝正中央
    const xreye::Centre z = fromAngles(0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(z.x == 0.5f && z.y == 0.5f, "zero fov: %.3f %.3f", z.x, z.y);
    // 對稱：剛好 0.5
    const xreye::Centre s = fromAngles(-50.0f * kDeg, 50.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg);
    CHECK(s.x == 0.5f && s.y == 0.5f, "symmetric fov: %.6f %.6f", s.x, s.y);
    // 不對稱（左眼：外側寬、鼻側窄；上窄下寬）：x 用 tan 算，不是角度；y 從上緣算
    const float l = 52.0f * kDeg, r = 42.0f * kDeg, u = 40.0f * kDeg, d = 50.0f * kDeg;
    const xreye::Centre a = fromAngles(-l, r, u, -d);
    const float ex = std::tan(l) / (std::tan(l) + std::tan(r));
    const float ey = std::tan(u) / (std::tan(u) + std::tan(d));
    CHECK(near(a.x, ex, 1e-6f) && a.x > 0.5f, "asym x: %.6f vs %.6f", a.x, ex);
    CHECK(near(a.y, ey, 1e-6f) && a.y < 0.5f, "asym y from the top: %.6f vs %.6f", a.y, ey);
    // 右眼是鏡像：x 對 0.5 對稱
    const xreye::Centre b = fromAngles(-r, l, u, -d);
    CHECK(near(a.x + b.x, 1.0f, 1e-6f), "mirror: %.6f + %.6f", a.x, b.x);
    // 和 xrcontext.cpp 原本 fovCentre 的寫法（有限值）逐位元相同
    const auto oldCentre = [](float p, float q) { return (p + q) > 1e-6f ? std::fmin(std::fmax(p / (p + q), 0.05f), 0.95f) : 0.5f; };
    for (float p : {0.1f, 0.7f, 1.2f, 2.0f}) {
        for (float q : {0.05f, 0.8f, 1.19f, 3.0f}) {
            CHECK(centre(p, q) == oldCentre(p, q), "matches the old lambda for %.2f %.2f", p, q);
        }
    }
}

// ── xrshellvis.h ──

void testShellGeometry()
{
    using namespace xrshellvis;
    float fx = 0, fy = 0, fz = 0;
    forwardOf(0, 0, 0, 1, &fx, &fy, &fz);
    CHECK(near(fx, 0, 1e-6f) && near(fy, 0, 1e-6f) && near(fz, -1, 1e-6f), "identity looks down -Z");
    // 繞 Y 轉 +90°（向左轉）：-Z → -X
    const float s = std::sin(45.0f * kDeg), c = std::cos(45.0f * kDeg);
    forwardOf(0, s, 0, c, &fx, &fy, &fz);
    CHECK(near(fx, -1, 1e-5f) && near(fy, 0, 1e-5f) && near(fz, 0, 1e-5f), "yaw +90: %.3f %.3f %.3f", fx, fy, fz);
    // 繞 X 轉 +90°（抬頭）：-Z → +Y
    forwardOf(s, 0, 0, c, &fx, &fy, &fz);
    CHECK(near(fx, 0, 1e-5f) && near(fy, 1, 1e-5f) && near(fz, 0, 1e-5f), "pitch +90: %.3f %.3f %.3f", fx, fy, fz);
    CHECK(near(angleDeg(0, 0, -1, 0, 0, -1.5f), 0, 1e-3f), "straight ahead");
    CHECK(near(angleDeg(0, 0, -1, 0, 0, 1.5f), 180, 1e-3f), "behind");
    CHECK(near(angleDeg(0, 0, -1, 1, 0, 0), 90, 1e-3f), "side");
    CHECK(angleDeg(0, 0, 0, 0, 0, -1) < 0, "zero vector = unknown");
    CHECK(angleDeg(std::numeric_limits<float>::quiet_NaN(), 0, -1, 0, 0, -1) < 0, "nan = unknown");
    // 介面：1.5 m、寬 62°（弦長 2·1.5·tan31°）、1280x800
    const float w = 2.0f * 1.5f * std::tan(31.0f * kDeg), h = w / 1.6f;
    const float ph = panelHalfDeg(w, h, 1.5f);
    CHECK(ph > 31.0f && ph < 40.0f, "panel half diagonal %.1f", ph);
    CHECK(panelHalfDeg(w, h, 0.0f) == 90.0f, "bad distance = fills the view");
    // 視野：Frame 約左右 ±50°、上下 ±50°
    const float vh = viewHalfDeg(-50 * kDeg, 50 * kDeg, 50 * kDeg, -50 * kDeg);
    CHECK(vh > 55.0f && vh < 65.0f, "view half diagonal %.1f", vh);
    CHECK(viewHalfDeg(0, 0, 0, 0) == 60.0f, "no fov yet = fallback");
}

xrshellvis::Gate::In visibleIn()
{
    xrshellvis::Gate::In in;
    in.shouldRender = true;
    in.sessionVisible = true;
    in.focused = true;
    in.haveAngle = true;
    in.offAxisDeg = 0.0f;
    in.panelHalfDeg = 35.0f;
    in.viewHalfDeg = 60.0f;
    return in;
}

void testShellGate()
{
    using xrshellvis::Gate;
    using xrshellvis::Why;
    uint64_t t = 1000 * kMs * 1000ull;
    {
        // 開場：session 還沒顯示過——不回報（維持預設的看得到、在前景），第一張面板不會延後
        Gate g;
        Gate::In in = visibleIn();
        in.shouldRender = false;
        in.sessionVisible = false;
        in.focused = false;
        bool any = false;
        for (int i = 0; i < 300; i++) {
            any = g.update(in, t + static_cast<uint64_t>(i) * 10 * kMs) || any;
        }
        CHECK(!any && g.visible() && g.focused(), "before the first visible frame nothing is reported");
        // 第一格看得到：VISIBLE 還不是 FOCUSED → 只回報 focused 變了
        in.shouldRender = true;
        in.sessionVisible = true;
        CHECK(g.update(in, t + 3100 * kMs) && g.visible() && !g.focused(), "VISIBLE but not FOCUSED");
        in.focused = true;
        CHECK(g.update(in, t + 3111 * kMs) && g.focused(), "FOCUSED");
    }
    {
        // runtime 不要我們畫：持續 1 秒才停；不到 1 秒恢復＝什麼都不回報
        Gate g;
        Gate::In in = visibleIn();
        CHECK(!g.update(in, t), "first visible frame: no change from the default");
        in.shouldRender = false;
        bool any = false;
        for (int i = 1; i <= 90; i++) {
            any = g.update(in, t + static_cast<uint64_t>(i) * 10 * kMs) || any;  // 0.9 秒
        }
        CHECK(!any && g.visible(), "0.9 s blip must not pause");
        in.shouldRender = true;
        CHECK(!g.update(in, t + 950 * kMs) && g.visible(), "back before 1 s");
        in.shouldRender = false;
        uint64_t hideAt = 0;
        for (int i = 0; i <= 120 && hideAt == 0; i++) {
            const uint64_t now = t + 1000 * kMs + static_cast<uint64_t>(i) * 10 * kMs;
            if (g.update(in, now)) {
                hideAt = now;
            }
        }
        CHECK(hideAt == t + 2000 * kMs && !g.visible() && g.why() == Why::NotRendered && g.hides() == 1,
              "paused exactly 1 s later (at +%llu ms, why=%s)", static_cast<unsigned long long>((hideAt - t) / kMs),
              xrshellvis::whyName(g.why()));
        // 看得到的第一格立刻恢復（不等）
        in.shouldRender = true;
        CHECK(g.update(in, t + 2005 * kMs) && g.visible() && g.why() == Why::Visible, "resume immediately");
        // session 不在顯示（STOPPING／IDLE）也算
        in.sessionVisible = false;
        in.shouldRender = false;
        in.focused = false;
        CHECK(g.update(in, t + 2010 * kMs) && g.visible() && !g.focused(), "focus lost is reported at once");
        CHECK(!g.update(in, t + 2900 * kMs), "hidden hold not over yet");
        CHECK(g.update(in, t + 3010 * kMs) && !g.visible() && g.hides() == 2, "session not visible for 1 s");
    }
    {
        // 面板在視野外：門檻有遲滯（停：多出視野 30°；恢復：20° 以內）
        Gate g;
        Gate::In in = visibleIn();
        g.update(in, t);
        // 面板半張角 35、視野半張角 60 → 停的門檻 off > 125°、恢復 off < 115°
        in.offAxisDeg = 120.0f;  // 在兩個門檻中間：維持「在視野內」
        bool any = false;
        for (int i = 1; i <= 300; i++) {
            any = g.update(in, t + static_cast<uint64_t>(i) * 10 * kMs) || any;
        }
        CHECK(!any && g.visible(), "inside the hysteresis band stays visible");
        in.offAxisDeg = 130.0f;
        uint64_t base = t + 3010 * kMs;
        CHECK(!g.update(in, base), "out of view: wait 1 s");
        CHECK(g.update(in, base + 1000 * kMs) && !g.visible() && g.why() == Why::OutOfView, "out of view for 1 s: paused");
        in.offAxisDeg = 120.0f;  // 轉回來一點，還在遲滯帶：維持停
        CHECK(!g.update(in, base + 1100 * kMs) && !g.visible(), "band: stays paused");
        in.offAxisDeg = 114.0f;  // 面板還沒進視野（離視野邊緣 19°），已經恢復
        CHECK(g.update(in, base + 1110 * kMs) && g.visible(), "resume before the panel enters the view");
        // 姿態無效的那幾格（haveAngle＝false）：視野的判斷維持上一格
        in.offAxisDeg = 170.0f;
        g.update(in, base + 1200 * kMs);
        in.haveAngle = false;
        in.offAxisDeg = 0.0f;
        CHECK(g.update(in, base + 2300 * kMs) && !g.visible(), "no pose: keeps the out-of-view decision");
        in.haveAngle = true;
        CHECK(g.update(in, base + 2310 * kMs) && g.visible(), "pose back and in view");
    }
    {
        // 介面在看不到的期間變了：Gate 只管「看不看得到」，回來時 XrShell 補畫（這裡驗回報一定成對：每次停都有對應的恢復）
        Gate g;
        Gate::In in = visibleIn();
        g.update(in, t);
        int hides = 0, shows = 0;
        for (int round = 0; round < 5; round++) {
            in.shouldRender = false;
            for (int i = 0; i < 150; i++) {
                const uint64_t now = t + static_cast<uint64_t>(round) * 4000 * kMs + static_cast<uint64_t>(i) * 10 * kMs;
                if (g.update(in, now) && !g.visible()) {
                    hides++;
                }
            }
            in.shouldRender = true;
            if (g.update(in, t + static_cast<uint64_t>(round) * 4000 * kMs + 2000 * kMs) && g.visible()) {
                shows++;
            }
        }
        CHECK(hides == 5 && shows == 5 && g.hides() == 5, "pairs: hides=%d shows=%d", hides, shows);
        // 時鐘倒退（不該發生）：從這一格重新起算，不會立刻停
        in.shouldRender = false;
        g.update(in, t + 50000 * kMs);
        CHECK(!g.update(in, t + 49000 * kMs) && g.visible(), "clock went back");
    }
}

// ── xrshellscroll.h ──

void testScrollMeter()
{
    using xrshellscroll::Meter;
    constexpr uint64_t kPer = 6944444ull;
    auto settle = [](Meter& m, double pos) {
        int reports = 0;
        for (uint32_t i = 0; i < Meter::kIdleFrames + 5; i++) {
            reports += m.frame(pos, kPer) ? 1 : 0;
        }
        return reports;
    };
    {
        // 每格都前進一樣：重複 0、標準差 0
        Meter m;
        double pos = 0;
        CHECK(settle(m, pos) == 0, "nothing moved yet");
        for (int i = 0; i < 100; i++) {
            pos += 13.9;
            CHECK(!m.frame(pos, kPer), "still moving");
        }
        CHECK(settle(m, pos) == 1, "one report per scroll");
        CHECK(m.frames == 99 && m.repeatPct < 1e-6 && std::fabs(m.meanStep - 13.9) < 1e-6 && m.stdStep < 1e-3 && m.jerkRms < 1e-6,
              "even: n=%u rep=%f mean=%f sd=%f", m.frames, m.repeatPct, m.meanStep, m.stdStep);
        CHECK(std::fabs(m.maxHoldMs - 6.944) < 0.01, "hold %f", m.maxHoldMs);
    }
    {
        // 每兩格一張（原本的做法），往上捲：重複一半、標準差等於平均
        Meter m;
        double pos = 0;
        m.frame(pos, kPer);
        for (int i = 0; i < 200; i++) {
            pos -= (i % 2) == 0 ? 27.8 : 0.0;
            m.frame(pos, kPer);
        }
        CHECK(settle(m, pos) == 1, "one report");
        CHECK(std::fabs(m.repeatPct - 50.0) < 1e-6 && std::fabs(m.meanStep - 13.9) < 1e-6 && std::fabs(m.stdStep - 13.9) < 1e-3 &&
                  std::fabs(m.jerkRms - 27.8) < 1e-3 && std::fabs(m.maxHoldMs - 13.889) < 0.01,
              "half rate: rep=%f mean=%f sd=%f jerk=%f hold=%f", m.repeatPct, m.meanStep, m.stdStep, m.jerkRms, m.maxHoldMs);
    }
    {
        // 中間停 12 格（約 83 ms）：同一段，算進最長停頓；第二段另外結算，不受第一段影響
        Meter m;
        double pos = 0;
        m.frame(pos, kPer);
        for (int i = 0; i < 60; i++) {
            pos += (i >= 30 && i < 42) ? 0.0 : 10.0;
            m.frame(pos, kPer);
        }
        CHECK(settle(m, pos) == 1 && std::fabs(m.maxHoldMs - 13 * 6.944444) < 0.01, "stall hold=%f", m.maxHoldMs);
        for (int i = 0; i < 30; i++) {
            pos += 5.0;
            m.frame(pos, kPer);
        }
        CHECK(settle(m, pos) == 1 && m.frames == 29 && m.repeatPct < 1e-6 && std::fabs(m.maxHoldMs - 6.944) < 0.01, "second: n=%u", m.frames);
    }
    {
        // 太短的一段不記
        Meter m;
        double pos = 0;
        m.frame(pos, kPer);
        for (int i = 0; i < 5; i++) {
            m.frame(pos += 10.0, kPer);
        }
        CHECK(settle(m, pos) == 0, "too short to report");
    }
}

void testScrollPace()
{
    constexpr uint64_t kPer = 6944444ull;
    xrshellscroll::Pace p;
    auto feed = [&](double ms, int n) {
        for (int i = 0; i < n; i++) {
            p.update(static_cast<uint64_t>(ms * 1e6), kPer);
        }
        return p.every();
    };
    CHECK(feed(3.0, 200) == 1, "3 ms fits in one frame");
    CHECK(feed(12.0, 1) == 1 && feed(3.0, 20) == 1, "one slow frame does not change the pace");
    CHECK(feed(7.0, 100) == 2, "7 ms does not fit");
    CHECK(feed(5.0, 200) == 2, "5 ms: stay (hysteresis)");
    CHECK(feed(3.0, 200) == 1, "back to every frame");
    xrshellscroll::Pace first;
    CHECK(first.update(40000000ull, kPer) == 1 && first.update(3000000ull, kPer) == 1, "slow first frame ignored");
}

}  // namespace

int main()
{
    testStableHz();
    testLatchScale();
    testEyeCentre();
    testShellGeometry();
    testShellGate();
    testScrollMeter();
    testScrollPace();
    std::printf("%s (%d failure%s)\n", g_Fail == 0 ? "PASS" : "FAIL", g_Fail, g_Fail == 1 ? "" : "s");
    return g_Fail == 0 ? 0 : 1;
}
