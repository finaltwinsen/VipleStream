// §VR-PLAYER：PlayerPanel::sameLook 說「一樣」的兩份狀態，畫出來就要真的一樣——漏比一欄，那一欄在暫停時就不會更新。
// 用真的 playerpanel.cpp 畫圖來比，不是只比欄位。
#include "streaming/player/playerpanel.h"

#include <QFontDatabase>
#include <QGuiApplication>

#include <cstdio>
#include <functional>
#include <random>
#include <vector>

using player::PlayerPanel;
using State = PlayerPanel::State;

static int g_Fail = 0, g_Checks = 0;
#define CHECK(c, what)                                              \
    do {                                                            \
        g_Checks++;                                                 \
        if (!(c)) {                                                 \
            g_Fail++;                                               \
            std::printf("FAIL %d: %s  (%s)\n", __LINE__, #c, what); \
        }                                                           \
    } while (0)

static State base()
{
    State s;
    s.title = QStringLiteral("A film");
    s.positionSec = 600.0;
    s.durationSec = 7200.0;
    s.paused = true;
    s.formatLabel = QStringLiteral("2D");
    s.screenLabel = QStringLiteral("Screen M");
    s.qualityLabel = QStringLiteral("1080p60");
    s.subtitleLabel = QStringLiteral("Off");
    return s;
}

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    if (QFontDatabase::families().isEmpty()) {
        // 沒有字型時文字全畫成方框，不同的文字畫出來一樣，比對沒有意義
        std::printf("SKIP: no fonts (install a font, or set QT_QPA_FONTDIR)\n");
        return 77;
    }

    // 每次只改一項，而且畫面上看得到：一定要判成不一樣
    struct Case {
        const char* what;
        std::function<void(State&)> edit;
    };
    const std::vector<Case> visible = {
        {"title", [](State& s) { s.title = QStringLiteral("Another film"); }},
        {"second", [](State& s) { s.positionSec = 601.0; }},
        {"seek", [](State& s) { s.positionSec = 3000.0; }},
        {"duration", [](State& s) { s.durationSec = 5400.0; }},
        {"live", [](State& s) { s.durationSec = 0.0; }},
        {"not seekable", [](State& s) { s.seekable = false; }},
        {"playing", [](State& s) { s.paused = false; }},
        {"buffering", [](State& s) { s.buffering = true; }},
        {"buffer text", [](State& s) { s.buffering = true; s.bufferText = QStringLiteral("Buffering 35%"); }},
        {"ended", [](State& s) { s.ended = true; }},
        {"volume", [](State& s) { s.volume = 0.95f; }},
        {"format", [](State& s) { s.formatLabel = QStringLiteral("180 SBS"); }},
        {"screen", [](State& s) { s.screenLabel = QStringLiteral("Screen M +1"); }},
        {"quality", [](State& s) { s.qualityLabel = QStringLiteral("720p"); }},
        {"no quality", [](State& s) { s.qualityLabel.clear(); }},
        {"subtitles", [](State& s) { s.subtitleLabel = QStringLiteral("en"); }},
        {"no subtitles", [](State& s) { s.subtitleLabel.clear(); }},
        {"hover", [](State& s) { s.hover = PlayerPanel::PlayPause; }},
        {"hover bar", [](State& s) { s.hoverTimeline = 0.5f; }},
    };
    const QImage img0 = PlayerPanel::render(base());
    CHECK(PlayerPanel::sameLook(base(), base()), "identical");
    for (const Case& c : visible) {
        State s = base();
        c.edit(s);
        CHECK(PlayerPanel::render(s) != img0, c.what);
        CHECK(!PlayerPanel::sameLook(s, base()) && !PlayerPanel::sameLook(base(), s), c.what);
    }
    {
        // 緩衝進度的文字在變、時間軸上指的位置在動
        State a = base(), b = base();
        a.buffering = b.buffering = true;
        a.bufferText = QStringLiteral("Buffering 35%");
        b.bufferText = QStringLiteral("Buffering 36%");
        CHECK(!PlayerPanel::sameLook(a, b), "buffer percentage");
        a = b = base();
        a.hoverTimeline = 0.5f;
        b.hoverTimeline = 0.503f;
        CHECK(!PlayerPanel::sameLook(a, b), "hover moved 3 px");
        b.hoverTimeline = 0.5002f;  // 不到 1 像素，但指到的時間差一秒
        CHECK(!PlayerPanel::sameLook(a, b), "hover time text");
    }
    // 畫面上看不出來的差別：不必重畫，而且畫出來真的相同
    const std::vector<Case> invisible = {
        {"buffer text without buffering", [](State& s) { s.bufferText = QStringLiteral("Buffering 35%"); }},
        {"volume rounding", [](State& s) { s.volume = 1.001f; }},
    };
    for (const Case& c : invisible) {
        State s = base();
        c.edit(s);
        CHECK(PlayerPanel::render(s) == img0, c.what);
        CHECK(PlayerPanel::sameLook(s, base()), c.what);
    }
    {
        State a = base(), b = base();
        a.positionSec = 600.10;
        b.positionSec = 600.35;  // 兩小時的片子播 0.25 秒：同一秒、同一個像素
        CHECK(PlayerPanel::sameLook(a, b), "a quarter of a second in a long film");
        a.durationSec = b.durationSec = 60.0;
        a.positionSec = 10.10;
        b.positionSec = 10.35;   // 一分鐘的短片：時間軸走了 4 像素
        CHECK(!PlayerPanel::sameLook(a, b), "a quarter of a second in a short clip");
    }
    // 隨機組合：說「一樣」的，畫出來每個像素都要一樣（時間只取整秒，避開不到 1 像素的反鋸齒差別）
    std::mt19937 rng(20261223);
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    auto random = [&]() {
        State s = base();
        const double pos[] = {0.0, 600.0, 7200.0};
        const double dur[] = {0.0, 7200.0, 7200.0, 7200.0};
        s.positionSec = pos[pick(3)];
        s.durationSec = dur[pick(4)];
        s.seekable = pick(4) != 0;
        s.paused = pick(2) != 0;
        s.buffering = pick(3) == 0;
        s.bufferText = pick(2) ? QStringLiteral("Buffering 5%") : QString();
        s.ended = pick(4) == 0;
        s.volume = pick(2) ? 1.0f : 0.5f;
        s.hover = pick(3) - 1;
        s.hoverTimeline = pick(3) == 0 ? 0.25f : -1.0f;
        s.qualityLabel = pick(3) ? s.qualityLabel : QString();
        return s;
    };
    int same = 0;
    for (int i = 0; i < 6000; i++) {
        const State a = random();
        State b = a;
        // 從 a 改一兩項成別的隨機值，讓「一樣」常常出現
        const State r = random();
        switch (pick(10)) {
        case 0: b.positionSec = r.positionSec; break;
        case 1: b.durationSec = r.durationSec; break;
        case 2: b.seekable = r.seekable; break;
        case 3: b.paused = r.paused; break;
        case 4: b.buffering = r.buffering; b.bufferText = r.bufferText; break;
        case 5: b.ended = r.ended; b.bufferText = r.bufferText; break;
        case 6: b.volume = r.volume; break;
        case 7: b.hover = r.hover; break;
        case 8: b.hoverTimeline = r.hoverTimeline; b.seekable = r.seekable; break;
        default: b.qualityLabel = r.qualityLabel; b.bufferText = r.bufferText; break;
        }
        const bool sl = PlayerPanel::sameLook(a, b);
        same += sl ? 1 : 0;
        CHECK(sl == (PlayerPanel::render(a) == PlayerPanel::render(b)), "random pair");
    }
    CHECK(same > 1000 && same < 5000, "random pairs cover both answers");
    std::printf("%d checks, %d failed (%d of 6000 random pairs look the same)\n", g_Checks, g_Fail, same);
    return g_Fail ? 1 : 0;
}
