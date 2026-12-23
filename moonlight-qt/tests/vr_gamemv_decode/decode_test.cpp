// §VR-GAME-MV：vrgamemv::decode／Ring::lookup 的測試。基準是 2.1.195 以前的逐格還原（下面的 refDecode，照抄），
// 新寫法的每一格、每一個旗標都要相同；壞掉的深度也要在同樣的輸入被拒收。
#include "vrgamemv.h"
#include "lz4/lz4.h"
#include <SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

uint64_t g_FakeMs = 1;
std::vector<std::string> g_Logs;

static int g_Fail = 0, g_Checks = 0;
#define CHECK(c, ...)                                      \
    do {                                                   \
        g_Checks++;                                        \
        if (!(c)) {                                        \
            if (g_Fail++ < 20) {                           \
                std::printf("FAIL %d: %s  ", __LINE__, #c); \
                std::printf(__VA_ARGS__);                  \
                std::printf("\n");                         \
            }                                              \
        }                                                  \
    } while (0)

using vrgamemv::Frame;
using Bytes = std::vector<uint8_t>;

// ── 基準：舊的逐格還原 ──
static int16_t unzz(uint16_t zz)
{
    return static_cast<int16_t>((zz >> 1) ^ static_cast<uint16_t>(-static_cast<int16_t>(zz & 1u)));
}

struct Ref {
    bool ok = false;
    std::vector<int16_t> vx, vy;
    std::vector<uint8_t> depth;
};

static void refRestore(const uint8_t* p, size_t gw, size_t gh, bool hasDepth, Ref& o)
{
    const size_t n = gw * gh;
    o.vx.resize(n);
    o.vy.resize(n);
    o.depth.resize(hasDepth ? n : 0);
    o.ok = false;
    for (size_t y = 0; y < gh; y++) {
        uint16_t ax = 0, ay = 0;
        uint8_t ad = 0;
        for (size_t x = 0; x < gw; x++) {
            const size_t i = y * gw + x;
            const uint16_t zx = static_cast<uint16_t>(p[i] | (static_cast<uint16_t>(p[n + i]) << 8));
            const uint16_t zy = static_cast<uint16_t>(p[2 * n + i] | (static_cast<uint16_t>(p[3 * n + i]) << 8));
            ax = static_cast<uint16_t>(ax + static_cast<uint16_t>(unzz(zx)));
            ay = static_cast<uint16_t>(ay + static_cast<uint16_t>(unzz(zy)));
            o.vx[i] = static_cast<int16_t>(ax);
            o.vy[i] = static_cast<int16_t>(ay);
            if (hasDepth) {
                ad = static_cast<uint8_t>(ad + p[4 * n + i]);
                if (ad > 63) {
                    return;
                }
                o.depth[i] = ad;
            }
        }
    }
    o.ok = true;
}

static Bytes pack(const Bytes& planar, uint16_t gw, uint16_t gh, uint8_t flags)
{
    Bytes c(12 + static_cast<size_t>(LZ4_compressBound(static_cast<int>(planar.size()))));
    c[0] = vrgamemv::kVersion;
    c[1] = flags;
    c[2] = static_cast<uint8_t>(gw & 255);
    c[3] = static_cast<uint8_t>(gw >> 8);
    c[4] = static_cast<uint8_t>(gh & 255);
    c[5] = static_cast<uint8_t>(gh >> 8);
    c[6] = vrgamemv::kUvScaleLog2;
    c[7] = vrgamemv::kDepthBits;
    const uint32_t len = static_cast<uint32_t>(planar.size());
    for (int i = 0; i < 4; i++) {
        c[8 + static_cast<size_t>(i)] = static_cast<uint8_t>(len >> (8 * i));
    }
    const int n = LZ4_compress_default(reinterpret_cast<const char*>(planar.data()), reinterpret_cast<char*>(c.data() + 12),
                                       static_cast<int>(planar.size()), static_cast<int>(c.size() - 12));
    c.resize(12 + static_cast<size_t>(n));
    return c;
}

static void compare(const char* what, const Bytes& planar, uint16_t gw, uint16_t gh, bool depth, Frame& f)
{
    const uint8_t flags = static_cast<uint8_t>((depth ? vrgamemv::kFlagHasDepth : 0) | vrgamemv::kFlagServerAssist);
    const Bytes c = pack(planar, gw, gh, flags);
    Ref r;
    refRestore(planar.data(), gw, gh, depth, r);
    std::string why;
    const bool ok = vrgamemv::decode(c.data(), c.size(), f, &why);
    CHECK(ok == r.ok, "%s %ux%u depth=%d", what, gw, gh, depth);
    if (!ok) {
        CHECK(why == "depth", "%s why=%s", what, why.c_str());
        return;
    }
    CHECK(f.gridW == gw && f.gridH == gh && f.flags == flags && f.hasDepth == depth && f.serverAssist && !f.headRotSubtracted &&
              !f.hostOffMarker, "%s %ux%u", what, gw, gh);
    CHECK(f.vx == r.vx, "%s %ux%u depth=%d", what, gw, gh, depth);
    CHECK(f.vy == r.vy, "%s %ux%u depth=%d", what, gw, gh, depth);
    CHECK(f.depth == r.depth, "%s %ux%u depth=%d", what, gw, gh, depth);
}

// 向量 → 平面（與伺服器端 encode_planes 相同的差分）
static Bytes planarOf(const std::vector<int16_t>& vx, const std::vector<int16_t>& vy, size_t gw, size_t gh)
{
    const size_t n = gw * gh;
    Bytes p(n * 4);
    auto zz = [](uint16_t d) { return static_cast<uint16_t>((d << 1) ^ static_cast<uint16_t>(static_cast<int16_t>(d) >> 15)); };
    for (size_t y = 0; y < gh; y++) {
        uint16_t px = 0, py = 0;
        for (size_t x = 0; x < gw; x++) {
            const size_t i = y * gw + x;
            const uint16_t a = zz(static_cast<uint16_t>(static_cast<uint16_t>(vx[i]) - px));
            const uint16_t b = zz(static_cast<uint16_t>(static_cast<uint16_t>(vy[i]) - py));
            px = static_cast<uint16_t>(vx[i]);
            py = static_cast<uint16_t>(vy[i]);
            p[i] = static_cast<uint8_t>(a & 255);
            p[n + i] = static_cast<uint8_t>(a >> 8);
            p[2 * n + i] = static_cast<uint8_t>(b & 255);
            p[3 * n + i] = static_cast<uint8_t>(b >> 8);
        }
    }
    return p;
}

static void testEquivalence()
{
    std::mt19937 rng(20261223);
    auto rnd = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    Frame reused;  // 整輪共用同一個 Frame：上一次的大小與內容不可以留下來
    // 每一種寬度餘數、最小與最大網格
    std::vector<std::pair<uint16_t, uint16_t>> sizes;
    for (uint16_t w = 2; w <= 34; w = static_cast<uint16_t>(w + 2)) {
        sizes.push_back({w, 1});
        sizes.push_back({w, 5});
    }
    for (const auto& s : {std::pair<uint16_t, uint16_t>{288, 144}, {360, 180}, {540, 270}, {270, 136}, {638, 3}, {640, 360}, {640, 1}, {2, 360}}) {
        sizes.push_back(s);
    }
    for (int i = 0; i < 300; i++) {
        sizes.push_back({static_cast<uint16_t>(2 * (1 + rnd(320))), static_cast<uint16_t>(1 + rnd(i < 280 ? 24 : 360))});
    }
    for (const auto& s : sizes) {
        const uint16_t gw = s.first, gh = s.second;
        const size_t n = static_cast<size_t>(gw) * gh;
        for (int depth = 0; depth < 2; depth++) {
            const size_t total = n * (depth ? 5u : 4u);
            Bytes p(total, 0);
            compare("zero", p, gw, gh, depth != 0, reused);
            // 整片同一個向量：每列第一格有值，後面全 0（填的是累加值，不是 0）
            for (size_t y = 0; y < gh; y++) {
                for (size_t k = 0; k < 4; k++) {
                    p[k * n + y * gw] = static_cast<uint8_t>(rnd(256));
                }
                if (depth) {
                    p[4 * n + y * gw] = static_cast<uint8_t>(rnd(64));
                }
            }
            compare("rowconst", p, gw, gh, depth != 0, reused);
            // 稀疏：少數幾格、只動其中一個平面（哪一個平面都要能讓那一段不走整段填）
            for (int density : {1, 8, 60}) {
                std::fill(p.begin(), p.end(), static_cast<uint8_t>(0));
                const size_t hits = 1 + n / 100 * static_cast<size_t>(density) / 4;
                for (size_t k = 0; k < hits; k++) {
                    p[rnd(static_cast<uint32_t>(n * 4))] = static_cast<uint8_t>(rnd(256));
                }
                compare("sparse", p, gw, gh, depth != 0, reused);
            }
            // 滿的亂數（含 16 bit 繞回）；深度只放合法的值
            for (size_t i = 0; i < n * 4; i++) {
                p[i] = static_cast<uint8_t>(rng());
            }
            if (depth) {
                for (size_t y = 0; y < gh; y++) {
                    uint8_t prev = 0;
                    for (size_t x = 0; x < gw; x++) {
                        const uint8_t cur = static_cast<uint8_t>(rnd(4) == 0 ? rnd(64) : prev);
                        p[4 * n + y * gw + x] = static_cast<uint8_t>(cur - prev);
                        prev = cur;
                    }
                }
            }
            compare("dense", p, gw, gh, depth != 0, reused);
            if (depth) {
                // 一格超出 6 bit：整幀拒收；之後同一個 Frame 仍要能正確解下一張
                Bytes bad(total, 0);
                bad[4 * n + rnd(static_cast<uint32_t>(n))] = static_cast<uint8_t>(64 + rnd(100));
                compare("bad depth", bad, gw, gh, true, reused);
                compare("after bad", p, gw, gh, true, reused);
            }
        }
        // 每一個位置各放一個非零（只做小網格）：8 格一組的頭尾、列尾不滿 8 格的部分
        if (n <= 180) {
            for (size_t i = 0; i < n * 5; i++) {
                Bytes p(n * 5, 0);
                p[i] = 5;
                compare("single", p, gw, gh, true, reused);
            }
        }
    }
}

static void testHeader()
{
    Bytes p(16 * 2 * 4, 0);
    Bytes c = pack(p, 16, 2, 0);
    std::string why;
    Frame f;
    CHECK(vrgamemv::decode(c.data(), c.size(), f, &why), "%s", why.c_str());
    CHECK(!vrgamemv::decode(c.data(), 12, f, &why) && why == "short", "%s", why.c_str());
    c[8] ^= 1;
    CHECK(!vrgamemv::decode(c.data(), c.size(), f, &why) && why == "len", "%s", why.c_str());
    c[8] ^= 1;
    CHECK(!vrgamemv::decode(c.data(), c.size() - 1, f, &why) && why == "lz4", "%s", why.c_str());
    c[2] = 15;
    CHECK(!vrgamemv::decode(c.data(), c.size(), f, &why) && why == "grid", "%s", why.c_str());
}

static void testRingReuse()
{
    auto& ring = vrgamemv::Ring::instance();
    ring.reset();
    std::mt19937 rng(7);
    const uint16_t gw = 96, gh = 40;
    const size_t n = static_cast<size_t>(gw) * gh;
    Bytes withDepth(n * 5, 0), noDepth(n * 4, 0);
    for (int k = 0; k < 300; k++) {
        noDepth[rng() % noDepth.size()] = static_cast<uint8_t>(rng());
        withDepth[rng() % (n * 4)] = static_cast<uint8_t>(rng());
    }
    withDepth[4 * n] = 9;
    Ref rNo, rDepth;
    refRestore(noDepth.data(), gw, gh, false, rNo);
    refRestore(withDepth.data(), gw, gh, true, rDepth);
    const Bytes cNo = pack(noDepth, gw, gh, vrgamemv::kFlagServerAssist | vrgamemv::kFlagHeadRotSubtracted | vrgamemv::kFlagReset);
    const Bytes cDepth = pack(withDepth, gw, gh, vrgamemv::kFlagHasDepth);
    const uint8_t rep[12] = {vrgamemv::kVersion, vrgamemv::kFlagRepeat};
    const uint8_t off[12] = {vrgamemv::kVersion, vrgamemv::kFlagHostOff};

    ring.pushRaw(1, 2, 2048, cDepth.data(), cDepth.size());
    ring.pushRaw(2, 1, 1024, cNo.data(), cNo.size());
    ring.pushRaw(3, 1, 512, rep, sizeof(rep));
    ring.pushRaw(4, 1, 0, off, sizeof(off));
    CHECK(ring.lookup(99) == nullptr, "unknown index");

    const int16_t* storage = nullptr;
    {
        auto f = ring.lookup(1);
        CHECK(f && f->videoFrameIndex == 1 && f->frameStep == 2 && f->gain == 2.0f && f->hasDepth && !f->serverAssist && !f->reset(), "depth frame");
        CHECK(f && f->vx == rDepth.vx && f->vy == rDepth.vy && f->depth == rDepth.depth, "depth frame data");
        storage = f->vx.data();
    }
    {
        // 上一張放掉之後，同樣大小的下一張沿用同一塊記憶體（不再每張配置兩塊）
        auto f = ring.lookup(2);
        CHECK(f && f->vx.data() == storage, "frame storage is reused");
        CHECK(f && f->videoFrameIndex == 2 && f->frameStep == 1 && f->gain == 1.0f && !f->hasDepth && f->serverAssist && f->headRotSubtracted &&
                  f->reset() && !f->repeatMarker && !f->hostOffMarker, "flags of the new frame");
        CHECK(f && f->vx == rNo.vx && f->vy == rNo.vy && f->depth.empty(), "data of the new frame");
    }
    {
        // 重送標記沿用同一個 Frame：不可以帶著上一張的向量與旗標
        auto f = ring.lookup(3);
        CHECK(f && f->repeatMarker && !f->hostOffMarker && !f->serverAssist && !f->headRotSubtracted && !f->hasDepth && !f->reset(), "repeat flags");
        CHECK(f && f->vx.empty() && f->vy.empty() && f->depth.empty() && f->gridW == 0 && f->gridH == 0 && f->videoFrameIndex == 3, "repeat data");
    }
    {
        auto f = ring.lookup(4);
        CHECK(f && f->hostOffMarker && !f->repeatMarker && f->vx.empty() && f->gridW == 0 && f->gain == 0.0f, "host-off marker");
        // 標記之後的正常幀不可以還帶著標記
        auto g = ring.lookup(2);
        CHECK(g && !g->hostOffMarker && !g->repeatMarker && g->vx == rNo.vx, "normal frame after a marker");
    }
    {
        // 還被拿著的 Frame 不可以被覆寫：同時拿 6 份（超過重用的份數）
        std::vector<std::shared_ptr<const Frame>> held;
        for (int i = 0; i < 6; i++) {
            held.push_back(ring.lookup(i % 2 == 0 ? 1u : 2u));
        }
        for (size_t i = 0; i < held.size(); i++) {
            CHECK(held[i] && held[i]->vx == (i % 2 == 0 ? rDepth.vx : rNo.vx), "held frame %d", static_cast<int>(i));
            for (size_t k = i + 1; k < held.size(); k++) {
                CHECK(held[i].get() != held[k].get() && held[i]->vx.data() != held[k]->vx.data(), "held frames share storage");
            }
        }
    }
    {
        // 解碼失敗那一次不可以影響之後的
        Bytes bad = cNo;
        bad.resize(bad.size() - 1);
        ring.pushRaw(5, 1, 1024, bad.data(), bad.size());
        CHECK(ring.lookup(5) == nullptr, "corrupt frame");
        auto f = ring.lookup(2);
        CHECK(f && f->vx == rNo.vx && f->vy == rNo.vy, "frame after a corrupt one");
    }
    ring.reset();
}

// 只印不判定：畫面大半不動、幾個物體在動（壓縮後大小接近實際串流的 1.9／6.4 KB）
static void timing()
{
    using Clk = std::chrono::steady_clock;
    struct S {
        int w, h, blobs, noise;
    };
    for (const S& s : {S{288, 144, 6, 0}, S{288, 144, 8, 10}, S{540, 270, 8, 20}, S{540, 270, 10, 60}}) {
        const size_t n = static_cast<size_t>(s.w) * static_cast<size_t>(s.h);
        std::mt19937 rng(7);
        auto rnd = [&](int m) { return static_cast<int>(rng() % static_cast<uint32_t>(m)); };
        std::vector<int16_t> vx(n), vy(n);
        for (int k = 0; k < s.blobs; k++) {
            const int cx = rnd(s.w), cy = rnd(s.h), r = 3 + rnd(s.h / 10), bx = rnd(800) - 400, by = rnd(800) - 400;
            for (int y = std::max(0, cy - r); y < std::min(s.h, cy + r); y++) {
                for (int x = std::max(0, cx - r); x < std::min(s.w, cx + r); x++) {
                    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) < r * r) {
                        const size_t i = static_cast<size_t>(y) * static_cast<size_t>(s.w) + static_cast<size_t>(x);
                        vx[i] = static_cast<int16_t>(bx + (rnd(60) == 0));
                        vy[i] = static_cast<int16_t>(by + (rnd(60) == 0));
                    }
                }
            }
        }
        for (int k = 0; k < s.noise; k++) {
            const size_t i = rng() % n;
            vx[i] = static_cast<int16_t>(rnd(200) - 100);
            vy[i] = static_cast<int16_t>(rnd(200) - 100);
        }
        const Bytes c = pack(planarOf(vx, vy, static_cast<size_t>(s.w), static_cast<size_t>(s.h)), static_cast<uint16_t>(s.w),
                             static_cast<uint16_t>(s.h), 0);
        std::vector<double> tOld, tNew;
        Bytes planar(n * 4);
        auto us = [](Clk::time_point a) { return std::chrono::duration<double, std::micro>(Clk::now() - a).count(); };
        Frame keep;
        for (int it = 0; it < 400; it++) {
            auto t = Clk::now();
            {
                auto r = std::make_shared<Ref>();
                LZ4_decompress_safe(reinterpret_cast<const char*>(c.data() + 12), reinterpret_cast<char*>(planar.data()),
                                    static_cast<int>(c.size() - 12), static_cast<int>(planar.size()));
                refRestore(planar.data(), static_cast<size_t>(s.w), static_cast<size_t>(s.h), false, *r);
                tOld.push_back(us(t));
                CHECK(r->vx == vx && r->vy == vy, "timing reference");
            }
            t = Clk::now();
            vrgamemv::decode(c.data(), c.size(), keep, nullptr);
            tNew.push_back(us(t));
            CHECK(keep.vx == vx && keep.vy == vy, "timing decode");
        }
        std::sort(tOld.begin(), tOld.end());
        std::sort(tNew.begin(), tNew.end());
        std::printf("  %dx%d %zu B: old %.1f us, new %.1f us (x%.1f)\n", s.w, s.h, c.size(), tOld[200], tNew[200], tOld[200] / tNew[200]);
    }
}

int main()
{
    testEquivalence();
    testHeader();
    testRingReuse();
    timing();
    std::printf("%d checks, %d failed\n", g_Checks, g_Fail);
    return g_Fail ? 1 : 0;
}
