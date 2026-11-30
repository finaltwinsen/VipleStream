// VipleStream 2.0 §XR-HOTKEYS／§XR-SCREEN-SIZE（2026-12-01）：頭盔 2D 串流快捷鍵的純邏輯單元測試（不連 Qt、不連 OpenXR）。
// 建置：g++ -std=c++17 -DXRHOTKEYS_NO_QT -I../../app hotkeys_test.cpp -o hotkeys_test（見 build.sh）
#include "streaming/xr/xrhotkeys.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

using namespace xrhotkeys;

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

int main()
{
    // 螢幕大小：範圍、步進（先對齊 10 的倍數）、上下限
    CHECK(stepScalePct(100, 1) == 110, "100+ -> %d", stepScalePct(100, 1));
    CHECK(stepScalePct(100, -1) == 90, "100- -> %d", stepScalePct(100, -1));
    CHECK(stepScalePct(95, 1) == 100, "95+ -> %d", stepScalePct(95, 1));
    CHECK(stepScalePct(95, -1) == 90, "95- -> %d", stepScalePct(95, -1));
    CHECK(stepScalePct(300, 1) == 300, "300+ -> %d", stepScalePct(300, 1));
    CHECK(stepScalePct(40, -1) == 40, "40- -> %d", stepScalePct(40, -1));
    CHECK(stepScalePct(5, 1) == 50, "5+ -> %d", stepScalePct(5, 1));
    CHECK(clampScalePct(1000) == 300 && clampScalePct(-3) == 40, "clamp");
    // 張角：100% 不變；寬度（弦長）照倍數
    const float base = 60.0f;
    CHECK(std::fabs(fovForScale(base, 100) - 60.0f) < 0.01f, "100%% fov %.3f", fovForScale(base, 100));
    for (int pct : {40, 50, 150, 200, 300}) {
        const double w0 = std::tan(30.0 * 3.14159265 / 180.0);
        const double w = std::tan(fovForScale(base, pct) * 0.5 * 3.14159265 / 180.0);
        CHECK(std::fabs(w / w0 - pct / 100.0) < 0.002, "pct %d width ratio %.4f", pct, w / w0);
    }
    // Xbox 手把：Back+LB+RB＋一顆
    CHECK(padAction(kPadPrefix | kPadUp) == Action::SizeUp, "pad up");
    CHECK(padAction(kPadPrefix | kPadDown) == Action::SizeDown, "pad down");
    CHECK(padAction(kPadPrefix | kPadA) == Action::Recenter, "pad A");
    CHECK(padAction(kPadPrefix | kPadY) == Action::Help, "pad Y");
    CHECK(padAction(kPadPrefix) == Action::None, "prefix only");
    CHECK(padAction(kPadPrefix | kPadUp | kPadA) == Action::None, "two extra");
    CHECK(padAction(kPadBack | kPadLB | kPadUp) == Action::None, "no RB");
    CHECK(padAction(kPadUp) == Action::None, "up alone");
    // Steam Controller：View+L1+R1＋一顆；觸碰感測的高位不影響
    CHECK(scAction(kScPrefix | kScUp) == Action::SizeUp, "sc up");
    CHECK(scAction(kScPrefix | kScDown | 0x00100000u | 0x20000000u) == Action::SizeDown, "sc down with touch bits");
    CHECK(scAction(kScPrefix | kScMenu) == Action::Quit, "sc quit");
    CHECK(scAction(kScPrefix | kScA) == Action::Recenter, "sc A");
    CHECK(scAction(kScPrefix | kScY) == Action::Help, "sc Y");
    CHECK(scAction(kScView | kScUp) == Action::None, "sc partial");
    // 說明表：每一種輸入工具都有，而且都有「開關這份說明」與螢幕大小
    for (int k = 0; k < static_cast<int>(Kind::Count); k++) {
        bool help = false, size = false;
        for (const Entry& e : kEntries) {
            if (static_cast<int>(e.kind) != k) continue;
            if (std::strstr(e.desc, "this list")) help = true;
            if (std::strstr(e.desc, "Screen size")) size = true;
        }
        CHECK(entryCount(static_cast<Kind>(k)) >= 4 && entryCount(static_cast<Kind>(k)) <= 10, "kind %d entries %d", k,
              entryCount(static_cast<Kind>(k)));
        CHECK(help && size, "kind %s help=%d size=%d", kindName(static_cast<Kind>(k)), help, size);
    }
    // 判斷目前的輸入工具（遲滯）
    {
        Tracker t;
        t.force(Kind::VrController);
        // 兩種同時在動（每 100 ms 交錯）：不切換
        uint32_t now = 1000;
        bool flipped = false;
        for (int i = 0; i < 40; i++) {
            flipped |= t.note(i % 2 ? Kind::Keyboard : Kind::VrController, now);
            flipped |= t.tick(now);
            now += 100;
        }
        CHECK(!flipped && t.current() == Kind::VrController, "flapping input must not switch (now %s)", kindName(t.current()));
        // 只剩鍵盤在動：hold 之後換過去
        bool sw = false;
        for (int i = 0; i < 10 && !sw; i++) {
            sw = t.note(Kind::Keyboard, now) || t.tick(now);
            now += 100;
        }
        CHECK(sw && t.current() == Kind::Keyboard, "keyboard only should switch (now %s)", kindName(t.current()));
        // 只按一下手把、之後沒有輸入：tick 在 hold 之後換過去
        t.note(Kind::Gamepad, now);
        now += Tracker::kHoldMs + 10;
        CHECK(t.tick(now) && t.current() == Kind::Gamepad, "single press then idle (now %s)", kindName(t.current()));
        // 頭盔控制器剛動過時，SDL 手把（Steam 把頭盔控制器包成的虛擬手把）算頭盔控制器
        now += 5000;
        t.note(Kind::VrController, now);
        now += Tracker::kHoldMs + 10;
        t.tick(now);
        CHECK(t.current() == Kind::VrController, "back to VR (now %s)", kindName(t.current()));
        t.note(Kind::VrController, now);
        t.note(Kind::Gamepad, now + 50);
        t.tick(now + 50 + Tracker::kHoldMs + 10);
        CHECK(t.current() == Kind::VrController, "virtual gamepad shadow (now %s)", kindName(t.current()));
    }
    std::printf("xr hotkeys selftest: %d failure(s)\n", g_Fail);
    return g_Fail;
}
