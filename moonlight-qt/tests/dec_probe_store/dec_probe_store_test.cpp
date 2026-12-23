// §DEC-PROBE-STORE：streaming/decprobestore.h 的單元測試（鍵、存取、寫壞的內容）。建置與執行：同目錄的 build.sh。
#include "streaming/decprobestore.h"

#include <cstdio>
#include <functional>

using namespace DecProbeStore;

static int g_Fail = 0;
static int g_Pass = 0;
#define CHECK(cond)                                            \
    do {                                                       \
        if (!(cond)) {                                         \
            g_Fail++;                                          \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond); \
        }                                                      \
        else {                                                 \
            g_Pass++;                                          \
        }                                                      \
    } while (0)

static Inputs base()
{
    Inputs in;
    in.clientVersion = "2.1.200";
    in.driverStamp = "steamos/3.9/20261201.1 6.12.0-valve #1 SMP Tue Dec 1 10:00:00 UTC 2026";
    in.videoDriver = "offscreen";
    in.videoFormat = 0x100;
    in.width = 4608;
    in.height = 2304;
    in.frameRate = 90;
    return in;
}

int main()
{
    const std::string k = makeKey(base());
    CHECK(!k.empty());
    CHECK(k == makeKey(base()));

    // 每一項不同都要是不同的鍵
    const std::function<void(Inputs&)> changes[] = {
        [](Inputs& i) { i.clientVersion = "2.1.201"; },
        [](Inputs& i) { i.driverStamp += "x"; },
        [](Inputs& i) { i.videoDriver = "wayland"; },
        [](Inputs& i) { i.videoFormat = 0x200; },
        [](Inputs& i) { i.vds = 1; },
        [](Inputs& i) { i.width = 4610; },
        [](Inputs& i) { i.height = 2306; },
        [](Inputs& i) { i.frameRate = 120; },
        [](Inputs& i) { i.renderer = 1; },
        [](Inputs& i) { i.videoFrontend = 1; },
        [](Inputs& i) { i.frucBackend = 1; },
        [](Inputs& i) { i.frameInterpolation = true; },
        [](Inputs& i) { i.flatMvExpected = true; },
    };
    std::vector<Entry> one;
    put(&one, k, {5, 1, 0, true});
    for (const auto& change : changes) {
        Inputs in = base();
        change(in);
        const std::string other = makeKey(in);
        CHECK(!other.empty() && other != k);
        CHECK(find(one, other) == nullptr);
    }

    // 不知道環境或尺寸：不存也不用
    const std::function<void(Inputs&)> missing[] = {
        [](Inputs& i) { i.clientVersion.clear(); }, [](Inputs& i) { i.driverStamp.clear(); }, [](Inputs& i) { i.videoFormat = 0; },
        [](Inputs& i) { i.width = 0; },             [](Inputs& i) { i.height = -1; },         [](Inputs& i) { i.frameRate = 0; },
    };
    for (const auto& change : missing) {
        Inputs in = base();
        change(in);
        CHECK(makeKey(in).empty());
    }
    CHECK(find(one, "") == nullptr);
    put(&one, "", {});
    CHECK(one.size() == 1);

    // 存、讀回來一樣；同一個鍵換成新的
    Inputs av1 = base();
    av1.videoFormat = 0x1000;
    put(&one, makeKey(av1), {-2, 0, 1, false});
    put(&one, k, {6, 2, 1, false});
    const std::vector<Entry> back = parse(serialize(one));
    CHECK(back.size() == 2);
    const Entry* e = find(back, k);
    CHECK(e != nullptr && e->props.capabilities == 6 && e->props.colorSpace == 2 && e->props.colorRange == 1 && !e->props.alwaysFullScreen);
    e = find(back, makeKey(av1));
    CHECK(e != nullptr && e->props.capabilities == -2 && e->props.colorRange == 1);

    // 換版本後第一次存就清掉舊版本的
    Inputs newer = base();
    newer.clientVersion = "2.1.201";
    std::vector<Entry> upgraded = back;
    put(&upgraded, makeKey(newer), {});
    CHECK(upgraded.size() == 1 && find(upgraded, makeKey(newer)) != nullptr);

    // 滿了丟最舊的
    std::vector<Entry> many;
    for (int i = 0; i < 40; i++) {
        Inputs in = base();
        in.width += i * 2;
        put(&many, makeKey(in), {i, 0, 0, false});
    }
    CHECK(many.size() == kMaxEntries && many.back().props.capabilities == 39 && find(many, k) == nullptr);
    CHECK(parse(serialize(many)).size() == kMaxEntries);

    // 字串裡的換行與 tab 不會拆壞內容
    Inputs odd = base();
    odd.driverStamp = "a\nb\tc";
    std::vector<Entry> weird;
    put(&weird, makeKey(odd), {1, 1, 1, true});
    CHECK(parse(serialize(weird)).size() == 1 && find(parse(serialize(weird)), makeKey(odd)) != nullptr);

    // 寫壞、舊格式、空的
    CHECK(parse("").empty());
    CHECK(parse("decprobe1").empty());
    CHECK(parse("decprobe0\n1\t1\t1\t1\tkey").empty());
    CHECK(parse("decprobe1\n1\t1\t1").empty());
    CHECK(parse("decprobe1\n1\t1\t1\t1").empty());
    CHECK(parse("decprobe1\n1\t1\t1\t1\t").empty());
    CHECK(parse("decprobe1\n1\t1\t1\t7\tkey").empty());
    CHECK(parse("decprobe1\n1\t1\t1\t1\tkey\ngarbage").empty());
    CHECK(parse("decprobe1\n1\t1\t1\t1\tkey").size() == 1);

    std::printf("dec_probe_store_test: %d passed, %d failed\n", g_Pass, g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
