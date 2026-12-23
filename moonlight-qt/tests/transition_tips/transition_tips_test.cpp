// §TIPS 單元測試（不連 Qt）
#include "streaming/transitiontips.h"

#include <cstdio>
#include <cstring>
#include <map>

using namespace transitiontips;

static int s_Fail = 0;
#define CHECK(c)                                              \
    do {                                                      \
        if (!(c)) {                                           \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);  \
            s_Fail++;                                         \
        }                                                     \
    } while (0)

static int count(const std::vector<int>& c, const char* text, const char* arg = nullptr)
{
    int n = 0;
    for (int i : c) {
        if (std::strcmp(kTips[i].text, text) == 0 && (arg == nullptr || (kTips[i].arg && std::strcmp(kTips[i].arg, arg) == 0))) {
            n++;
        }
    }
    return n;
}

int main()
{
    const char* quit = "Press %1 to disconnect your session";
    const char* vrQuit = "VR controller: hold A+X+trigger+grip to end the stream";

    // 表本身：佔位符與參數要成對、權重是正的、每一條至少有一個地方列得到
    for (int i = 0; i < kTipCount; i++) {
        CHECK((std::strstr(kTips[i].text, "%1") != nullptr) == (kTips[i].arg != nullptr));
        CHECK(kTips[i].weight > 0);
        CHECK((kTips[i].places & (kDesktop | kFlat | kVr)) != 0);
        CHECK((kTips[i].needs & kPad) == 0 || (kTips[i].needs & kNoPad) == 0);
    }

    // 桌面、沒有手把：鍵盤的結束加倍，不出現手把的句子
    const auto kb = candidates(kDesktop, kNoPad | kPadMouse | kWindowed);
    CHECK(count(kb, quit, "Ctrl+Alt+Shift+Q") == 2);
    CHECK(count(kb, quit, "Start+Select+L1+R1") == 0);
    CHECK(count(kb, "Gamepad: hold Start to use the gamepad as a mouse") == 0);
    for (const char* k : {"Ctrl+Alt+Shift+E", "Ctrl+Alt+Shift+S", "Ctrl+Alt+Shift+X", "Ctrl+Alt+Shift+Z", "Ctrl+Alt+Shift+M",
                          "Ctrl+Alt+Shift+C", "Ctrl+Alt+Shift+V", "Ctrl+Alt+Shift+D"}) {
        int n = 0;
        for (int i : kb) {
            n += kTips[i].arg && std::strcmp(kTips[i].arg, k) == 0;
        }
        CHECK(n == 1);
    }

    // 桌面、有手把：改成手把的結束；「手把當滑鼠」關著就不列
    const auto pad = candidates(kDesktop, kPad | kPadMouse | kWindowed);
    CHECK(count(pad, quit, "Start+Select+L1+R1") == 2);
    CHECK(count(pad, quit, "Ctrl+Alt+Shift+Q") == 0);
    CHECK(count(pad, "Gamepad: hold Start to use the gamepad as a mouse") == 1);
    CHECK(count(candidates(kDesktop, kPad | kWindowed), "Gamepad: hold Start to use the gamepad as a mouse") == 0);

    // eglfs：關掉的組合鍵不列
    const auto egl = candidates(kDesktop, kNoPad);
    CHECK(count(egl, "Press %1 to minimize the stream window") == 0);
    CHECK(count(egl, "Press %1 to switch between windowed and full-screen") == 0);
    CHECK(count(egl, "Press %1 to release or capture the mouse and keyboard") == 0);
    CHECK(count(egl, quit) == 2);

    // 頭盔：兩種串流各列各的，都有結束而且加倍，沒有鍵盤的句子
    for (unsigned place : {unsigned(kFlat), unsigned(kVr), unsigned(kFlat | kVr)}) {
        const auto c = candidates(place, kNoPad);
        CHECK(count(c, vrQuit) == 2);
        CHECK(count(c, quit) == 0);
        for (int i : c) {
            const bool flat = std::strncmp(kTips[i].text, "Flat-screen stream:", 19) == 0;
            const bool vr = std::strncmp(kTips[i].text, "VR stream:", 10) == 0;
            CHECK(!(flat && !(place & kFlat)));
            CHECK(!(vr && !(place & kVr)));
        }
    }

    // 抽樣：邊界不越界、每一條都抽得到、結束的機率正好是別條的兩倍
    CHECK(pick(0, 0, 0.5) == -1);
    CHECK(pick(kDesktop, kNoPad, -1.0) == kb.front());
    CHECK(pick(kDesktop, kNoPad | kPadMouse | kWindowed, 1.0) == kb.back());
    CHECK(pick(kDesktop, kNoPad | kPadMouse | kWindowed, 0.0) == kb.front());
    std::map<int, int> hits;
    const int steps = static_cast<int>(kb.size()) * 100;
    for (int i = 0; i < steps; i++) {
        hits[pick(kDesktop, kNoPad | kPadMouse | kWindowed, (i + 0.5) / steps)]++;
    }
    for (const auto& h : hits) {
        CHECK(h.second == 100 * kTips[h.first].weight);
    }

    // 別的行程傳來的索引
    CHECK(!usable(-1, kVr));
    CHECK(!usable(kTipCount, kVr));
    CHECK(!usable(0, kVr));
    CHECK(usable(candidates(kVr, kNoPad).front(), kVr));

    // 載入畫面：內容來之前一直在；來得快時補滿 4 秒；沒顯示過就不補
    LoadingGate g;
    CHECK(g.visible(0, false));
    CHECK(!g.visible(0, true));
    g.shown(1000);
    g.shown(3000);  // 只算第一次
    CHECK(g.visible(4999, true));
    CHECK(!g.visible(5000, true));
    CHECK(g.visible(900000, false));

    std::printf(s_Fail ? "%d FAILED\n" : "transition_tips: all passed (%d)\n", s_Fail ? s_Fail : kTipCount);
    return s_Fail ? 1 : 0;
}
