// VipleStream 2.0 §VR-PLAYER-BUF：playerbuffer.h 的單元測試（只用標準函式庫）。建置與執行：bash build.sh（結束碼＝失敗數）。
#include "streaming/player/playerbuffer.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <vector>

using namespace playerbuffer;

namespace {

int g_Failed = 0;
int g_Checks = 0;

#define CHECK(cond) \
    do { \
        g_Checks++; \
        if (!(cond)) { \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_Failed++; \
        } \
    } while (0)

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

constexpr uint64_t kSec = 1000000000ull;
uint64_t ns(double sec) { return static_cast<uint64_t>(sec * 1e9 + 0.5); }

// 30 fps、needMbps 的片子在 linkMbps 的連線上讀：每一包花「大小 ÷ 連線速率」的時間
struct Feed {
    RateMeter& m;
    double needMbps;
    double t = 0.0;      // 牆上時間
    double media = 0.0;  // 讀到影片的第幾秒
    void run(double linkMbps, double seconds)
    {
        const double end = t + seconds;
        const double mbitsPerPacket = needMbps / 30.0;
        while (t + mbitsPerPacket / linkMbps <= end) {
            t += mbitsPerPacket / linkMbps;
            m.add(ns(t), static_cast<int>(mbitsPerPacket * 1e6 / 8.0), media);
            media += 1.0 / 30.0;
        }
        t = end;
    }
};

void testRates()
{
    RateMeter m;
    m.reset(0.0, 0);
    CHECK(m.needMbps() == 0.0);  // 沒有平均碼率、也還沒讀到
    CHECK(m.rxMbps(ns(0.5)) < 0.0);
    Feed f{m, 12.7};
    f.run(5.1, 20.0);
    CHECK(near(m.needMbps(), 12.7, 0.2));
    CHECK(near(m.rxMbps(ns(f.t)), 5.1, 0.2));

    // 佇列滿了停 20 秒不讀：不算進收到的速率
    m.idle(ns(f.t));
    f.t += 20.0;
    CHECK(near(m.rxMbps(ns(f.t)), 5.1, 0.2));
    m.busy(ns(f.t));
    f.run(5.1, 3.0);
    CHECK(near(m.rxMbps(ns(f.t)), 5.1, 0.2));

    // 連線整個停住：數字跟著時間降到 0，不是停在最後一次量到的
    CHECK(near(m.rxMbps(ns(f.t + 3.0)), 2.55, 0.2));
    CHECK(near(m.rxMbps(ns(f.t + 3.0), kRxShortSec), 0.0, 0.05));  // §MEDIA-DOWN-RECENT：短的窗已經看不到停之前的
    CHECK(near(m.rxMbps(ns(f.t + 7.0)), 0.0, 0.01));
    CHECK(near(m.needMbps(), 12.7, 0.2));

    // 跳轉：收到的速率重新量，影片需要的留著
    f.t += 7.0;
    m.restart(ns(f.t));
    CHECK(m.rxMbps(ns(f.t + 0.5)) < 0.0);
    CHECK(near(m.needMbps(), 12.7, 0.2));
    f.media = 900.0;
    f.run(20.0, 2.0);
    CHECK(near(m.rxMbps(ns(f.t)), 20.0, 0.8));
    CHECK(near(m.needMbps(), 12.7, 0.4));  // 從 30 秒跳到 900 秒不可以算成 870 秒的內容

    // 碼率變了：30 秒影片之後就是新的
    f.needMbps = 25.0;
    f.run(40.0, 25.0);
    CHECK(near(m.needMbps(), 25.0, 0.5));

    // 剛開始：先用容器寫的平均碼率，讀夠 4 秒影片才全用量到的
    RateMeter a;
    a.reset(12.0, 0);
    CHECK(near(a.needMbps(), 12.0, 0.01));
    Feed g{a, 20.0};
    g.run(20.0, 2.0);
    CHECK(a.needMbps() > 14.0 && a.needMbps() < 18.0);
    g.run(20.0, 3.0);
    CHECK(near(a.needMbps(), 20.0, 0.4));

    // 沒有時間戳的片子：只有平均碼率可用；連平均都沒有就是不知道（不會說太慢）
    RateMeter b;
    b.reset(0.0, 0);
    for (int i = 0; i < 300; i++) {
        b.add(ns(i / 30.0), 50000, kUnknown);
    }
    CHECK(b.needMbps() == 0.0);
    CHECK(b.rxMbps(ns(10.0)) > 10.0);
}

void testTarget()
{
    for (int r = 0; r <= 6; r++) {
        for (int i = 0; i <= 300; i++) {
            const double speed = i / 100.0;
            const double t = targetSec(speed, r, 0.0, 0.0);
            CHECK(t >= kMinTargetSec && t <= kPlayGoalSec);
            // 一次最多等 30 秒（慢到連 2 秒都要等更久的除外）
            CHECK(t <= kUnknownTargetSec + 1e-9 || t / speed <= kMaxWaitSec + 1e-6);
            CHECK(r == 0 || t + 1e-9 >= targetSec(speed, r - 1, 0.0, 0.0));
        }
    }
    // 外網那一場（收 5.1、要 12.7）：等 30 秒以內、連續播 15 秒以上
    const double s = 5.1 / 12.7;
    const double t = targetSec(s, 0, 0.0, 0.0);
    CHECK(near(t, 12.05, 0.1));
    CHECK(t / (1.0 - s) > 15.0);
    for (double v = 0.55; v < 0.97; v += 0.01) {
        CHECK(targetSec(v, 0, 0.0, 0.0) / (1.0 - v) >= kPlayGoalSec);  // 不太慢的：至少連續播 30 秒
    }
    CHECK(near(targetSec(1.2, 0, 0.0, 0.0), kMinTargetSec, 1e-9));  // 夠快：只存一點點
    CHECK(near(targetSec(1.2, 3, 0.0, 0.0), 4.0, 1e-9));            // 一直停：每次加倍
    CHECK(near(targetSec(1.2, 99, 0.0, 0.0), 8.0, 1e-9));
    CHECK(near(targetSec(-1.0, 0, 0.0, 0.0), kUnknownTargetSec, 1e-9));
    CHECK(near(targetSec(0.0, 0, 0.0, 0.0), kUnknownTargetSec, 1e-9));
    CHECK(near(targetSec(0.4, 0, 10.0, 0.0), 10.0 * 0.64 + 0.5, 1e-6));  // 快到片尾：播得完就好
    CHECK(near(targetSec(0.4, 0, 0.0, 5.0), 5.0, 1e-9));                  // 佇列只裝得下 5 秒
    CHECK(near(targetSec(0.4, 0, 0.01, 0.0), kMinTargetSec, 0.02));
}

GateInput base()
{
    GateInput in;
    in.serial = 1;
    in.started = true;
    in.needMbps = 12.7;
    in.rxMbps = 5.1;
    in.durationSec = 600.0;
    in.network = true;
    in.positionSec = 100.0;
    return in;
}

void testGate()
{
    {
        // 開頭與跳轉之後：不管剩多少都不停。連線正常的不說明，慢的 3 秒後才說明
        Gate g;
        GateInput in = base();
        in.started = false;
        in.coveredSec = 100.0;
        in.rxMbps = 30.0;
        for (int i = 0; i < 100; i++) {
            in.nowNs = ns(i * 0.1);
            g.step(in);
            CHECK(!g.status().holding && !g.status().notice);
        }
        in.serial = 2;  // 又跳一次：重新算
        in.rxMbps = 5.1;
        for (int i = 0; i < 100; i++) {
            in.nowNs = ns(10.0 + i * 0.1);
            g.step(in);
            CHECK(!g.status().holding);
            CHECK(g.status().notice == (i * 0.1 >= kStartNoticeSec - 1e-9));
            CHECK(g.status().progress < 0.0);
        }
    }
    {
        // 播到剩不到 0.1 秒：停；停 1 秒後才顯示；存到目標才續播；進度不倒退
        Gate g;
        GateInput in = base();
        in.coveredSec = 100.5;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(!g.status().holding);
        in.positionSec = 100.45;
        in.nowNs = ns(1.5);
        g.step(in);
        CHECK(g.status().holding && g.status().slow && !g.status().notice);
        CHECK(g.status().holds == 1);
        double last = 0.0;
        int steps = 0;
        while (g.status().holding && steps < 10000) {
            steps++;
            in.nowNs += ns(0.05);
            in.coveredSec += 0.05 * 5.1 / 12.7;
            // 量到的速率上下跳：目標跟著變，畫面上的進度不可以倒退
            in.rxMbps = 5.1 + ((steps / 7) % 3 - 1) * 1.2;
            g.step(in);
            if (g.status().holding) {
                CHECK(g.status().progress >= last && g.status().progress <= 1.0);
                CHECK(g.status().notice == (g.status().heldSec >= kNoticeSec));
                last = g.status().progress;
            }
        }
        const double waited = steps * 0.05;
        CHECK(waited > 15.0 && waited <= kMaxWaitSec + 0.1);
        CHECK(in.coveredSec - in.positionSec >= kUnknownTargetSec);
        CHECK(!g.status().notice && g.status().progress < 0.0);
    }
    {
        // 聲音裝置的緩衝很大（170 ms）：播放位置還沒到，交出去的已經快用完了
        Gate g;
        GateInput in = base();
        in.coveredSec = 100.2;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(!g.status().holding);
        in.deviceSec = 0.17;
        in.nowNs = ns(1.1);
        g.step(in);
        CHECK(g.status().holding);
    }
    {
        // 連線夠快、只是頓一下：很快就續播，不說明
        Gate g;
        GateInput in = base();
        in.rxMbps = 40.0;
        in.coveredSec = 100.05;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(g.status().holding);
        for (int i = 0; i < 100 && g.status().holding; i++) {
            in.nowNs += ns(0.01);
            in.coveredSec += 0.01 * 40.0 / 12.7;
            g.step(in);
            CHECK(!g.status().notice && !g.status().slow);
        }
        CHECK(!g.status().holding);
        CHECK(in.coveredSec - in.positionSec < 0.6);
    }
    {
        // 讀到片尾、佇列滿了：不停；停著的時候變成這樣就馬上續播
        Gate g;
        GateInput in = base();
        in.noMore = true;
        in.coveredSec = 100.0;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(!g.status().holding);
        in.noMore = false;
        in.nowNs = ns(1.1);
        g.step(in);
        CHECK(g.status().holding);
        in.noMore = true;
        in.nowNs = ns(1.2);
        g.step(in);
        CHECK(!g.status().holding);
    }
    {
        // 停著的時候按暫停：不顯示、等待的時間不算；照樣在存，存夠了就放開
        Gate g;
        GateInput in = base();
        in.coveredSec = 100.0;
        in.nowNs = ns(1.0);
        g.step(in);
        in.nowNs = ns(2.5);
        g.step(in);
        CHECK(g.status().notice);
        in.paused = true;
        for (int i = 1; i <= 200; i++) {
            in.nowNs = ns(2.5 + i * 0.1);
            g.step(in);
            CHECK(!g.status().notice);
        }
        CHECK(near(g.status().heldSec, 1.5, 0.01));
        in.coveredSec = 115.0;
        in.nowNs += ns(0.1);
        g.step(in);
        CHECK(!g.status().holding);
        // 暫停中不會因為剩得少而停
        in.coveredSec = 100.0;
        in.nowNs += ns(0.1);
        g.step(in);
        CHECK(!g.status().holding);
    }
    {
        // 停著的時候跳轉：馬上放開，新的位置照「剛跳轉」處理
        Gate g;
        GateInput in = base();
        in.coveredSec = 100.0;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(g.status().holding);
        in.serial++;
        in.started = false;
        in.coveredSec = kUnknown;
        in.nowNs = ns(2.0);
        g.step(in);
        CHECK(!g.status().holding && !g.status().notice);
    }
    {
        // 本機檔案、直播：會停下來存，但不說是連線太慢
        for (int live = 0; live < 2; live++) {
            Gate g;
            GateInput in = base();
            in.network = live != 0;
            in.durationSec = live != 0 ? 0.0 : 600.0;
            in.coveredSec = 100.0;
            in.nowNs = ns(1.0);
            g.step(in);
            in.nowNs = ns(5.0);
            g.step(in);
            CHECK(g.status().holding && g.status().notice && !g.status().slow);
        }
    }
    {
        // 平均夠快、但短時間內一直停：每次多存一倍；隔了一分鐘以上才停就從頭算
        Gate g;
        GateInput in = base();
        in.rxMbps = 40.0;
        double t = 1.0;
        const double gaps[] = {0.0, 5.0, 20.0, 40.0, 10.0, 10.0, 61.0};
        const double want[] = {0.5, 1.0, 2.0, 4.0, 8.0, 8.0, 0.5};
        for (int i = 0; i < 7; i++) {
            t += gaps[i];
            in.nowNs = ns(t);
            in.coveredSec = in.positionSec;
            g.step(in);
            CHECK(g.status().holding);
            CHECK(near(g.status().targetSec, want[i], 1e-9));
            in.coveredSec = in.positionSec + want[i];
            t += 0.1;
            in.nowNs = ns(t);
            g.step(in);
            CHECK(!g.status().holding);
        }
        CHECK(g.status().holds == 7);
    }
    {
        // 另一條連線也在抓（開片時判斷格式）：收到的只有線路的一半。夠用的連線不可以說是太慢，真的慢的照樣說
        for (double link : {15.0, 5.1}) {
            Gate g;
            GateInput in = base();
            in.rxMbps = link / 2.0;
            in.linkShare = 0.5;
            in.coveredSec = 100.0;
            in.nowNs = ns(1.0);
            g.step(in);
            in.nowNs = ns(2.5);
            g.step(in);
            CHECK(g.status().holding && g.status().notice);
            CHECK(g.status().slow == (link < 12.0));
            CHECK(near(g.status().targetSec, targetSec(link / 12.7, 0, 500.0, 0.0), 1e-9));
        }
        Status s;
        s.needMbps = 12.7;
        s.rxMbps = 15.0;
        s.aheadSec = 3.0;
        CHECK(!linkToSpare(s, 5.0));   // 還沒存夠
        s.aheadSec = 4.0;
        CHECK(linkToSpare(s, 5.0));
        s.holding = true;
        CHECK(!linkToSpare(s, 60.0));  // 正在存：不要跟它搶
        s.holding = false;
        s.aheadSec = 0.5;
        CHECK(linkToSpare(s, 20.0));   // 剛好夠用的連線一直存不起來：也要輪到它
        s.rxMbps = 30.0;
        CHECK(linkToSpare(s, 1.0));    // 快一倍以上：馬上可以
        s.needMbps = 0.0;
        CHECK(!linkToSpare(s, 1.0));
    }
    {
        // 影像解不出下一張（封包用完、已經晚了）也要停，即使讀到的還有 0.3 秒
        Gate g;
        GateInput in = base();
        in.coveredSec = 100.3;
        in.videoDry = true;
        in.nowNs = ns(1.0);
        g.step(in);
        CHECK(g.status().holding);
        // 不知道讀到哪裡（沒有時間戳的檔）：不停，跟以前一樣
        Gate h;
        in.videoDry = false;
        in.coveredSec = kUnknown;
        h.step(in);
        CHECK(!h.status().holding);
    }
}

// 把整套規則接上一條模擬的連線跑一遍。linkMbps(t)＝那一刻的連線速率；回傳每一段連續播了多久
struct SimResult {
    std::vector<double> plays;  // 每一次停之前連續播多久
    std::vector<double> waits;  // 每一次停多久
    double played = 0.0;
    int slowNotices = 0;
};

SimResult simulate(const std::function<double(double)>& linkMbps, double needMbps, double seconds, bool withGate)
{
    constexpr double kTick = 0.004;
    RateMeter m;
    m.reset(needMbps, 0);
    Gate g;
    SimResult r;
    double covered = 0.0, pos = 0.0, limit = kQueueSec, bits = 0.0, sinceResume = 0.0, stoppedAt = -1.0;
    bool started = false, full = false, stopped = false, noticed = false;
    const double packetMbit = needMbps / 30.0;
    for (double t = 0.0; t < seconds; t += kTick) {
        const uint64_t now = ns(t);
        // 讀
        const bool nowFull = covered - pos > limit;
        if (nowFull != full) {
            full = nowFull;
            full ? m.idle(now) : m.busy(now);
        }
        if (!full) {
            bits += linkMbps(t) * kTick;
            while (bits >= packetMbit) {
                bits -= packetMbit;
                m.add(now, static_cast<int>(packetMbit * 1e6 / 8.0), covered);
                covered += 1.0 / 30.0;
            }
        }
        started = started || covered > 0.1;
        bool stop;
        if (withGate) {
            GateInput in;
            in.nowNs = now;
            in.serial = 1;
            in.started = started;
            in.positionSec = pos;
            in.coveredSec = covered;
            in.noMore = full;
            in.needMbps = m.needMbps();
            in.rxMbps = m.rxMbps(now);
            in.durationSec = 7200.0;
            in.network = true;
            g.step(in);
            stop = g.status().holding;
            if (stop) {
                limit = kLongQueueSec;
            }
            if (g.status().notice && g.status().slow && !noticed) {
                noticed = true;
                r.slowNotices++;
            }
            noticed = noticed && stop;
        }
        else {
            stop = covered - pos < 0.02;  // 原本：沒東西可放就停，一有就繼續
        }
        if (!started) {
            continue;
        }
        if (stop && !stopped) {
            r.plays.push_back(sinceResume);
            stoppedAt = t;
        }
        if (!stop && stopped) {
            r.waits.push_back(t - stoppedAt);
            sinceResume = 0.0;
        }
        stopped = stop;
        if (!stop) {
            pos += kTick;
            sinceResume += kTick;
        }
    }
    r.played = pos;
    return r;
}

double smallest(const std::vector<double>& v, size_t from)
{
    double m = 1e9;
    for (size_t i = from; i < v.size(); i++) {
        m = std::min(m, v[i]);
    }
    return m;
}
double largest(const std::vector<double>& v)
{
    double m = 0.0;
    for (double x : v) {
        m = std::max(m, x);
    }
    return m;
}

void testSimulatedLinks()
{
    const double need = 12.7;
    auto report = [](const char* name, const SimResult& r) {
        std::printf("  %-26s stops=%zu shortest play=%.1f s longest wait=%.1f s played=%.0f s notices=%d\n", name, r.plays.size(),
                    r.plays.size() > 1 ? smallest(r.plays, 1) : 0.0, largest(r.waits), r.played, r.slowNotices);
    };
    {
        // 外網那一場：收 5.1、要 12.7，跑 10 分鐘
        const auto link = [](double) { return 5.1; };
        const SimResult before = simulate(link, need, 600.0, false);
        const SimResult after = simulate(link, need, 600.0, true);
        report("5.1 of 12.7 (before)", before);
        report("5.1 of 12.7", after);
        CHECK(before.plays.size() > 1000);
        CHECK(after.plays.size() <= 14);
        CHECK(smallest(after.plays, 1) >= 15.0);
        CHECK(largest(after.waits) <= kMaxWaitSec + 1.0);
        CHECK(after.played > before.played - 25.0);  // 播到的內容一樣多，只是集中起來
        CHECK(after.slowNotices >= 10);
    }
    {
        // 只慢一點（九成）：停得很少，每次至少播 30 秒
        const SimResult r = simulate([](double) { return 11.4; }, need, 600.0, true);
        report("11.4 of 12.7", r);
        CHECK(r.plays.size() <= 12);
        CHECK(smallest(r.plays, 1) >= 30.0);
    }
    {
        // 剛好夠、夠快：開播之後一次都不停，也不說明
        for (double v : {13.8, 16.0, 25.0, 100.0}) {
            const SimResult r = simulate([v](double) { return v; }, need, 300.0, true);
            CHECK(r.plays.empty() && r.slowNotices == 0);
        }
    }
    {
        // 一陣一陣的：每 2.5 秒只有 1 秒有資料，平均是需要的 1.26 倍
        const auto link = [](double t) { return std::fmod(t, 2.5) < 1.0 ? 40.0 : 0.0; };
        const SimResult before = simulate(link, need, 300.0, false);
        const SimResult after = simulate(link, need, 300.0, true);
        report("bursty (before)", before);
        report("bursty", after);
        CHECK(after.plays.size() <= 3);
        CHECK(after.slowNotices == 0);
    }
    {
        // 夠快的連線中間斷 20 秒：只停一次，恢復之後 3 秒內續播
        const SimResult r = simulate([](double t) { return t > 60.0 && t < 80.0 ? 0.0 : 30.0; }, need, 200.0, true);
        report("20 s outage", r);
        CHECK(r.plays.size() == 1 && r.waits.size() == 1);
        CHECK(r.waits[0] < 20.0 - kQueueSec + 3.0);
    }
    {
        // 慢的連線後來變快：不要還照慢的時候等
        const SimResult r = simulate([](double t) { return t < 12.0 ? 4.0 : 40.0; }, need, 120.0, true);
        report("slow, then fast at 12 s", r);
        CHECK(r.plays.size() == 1);
        CHECK(r.waits[0] < 14.0);
    }
}

void testAudioGaps()
{
    constexpr int kRate = 48000;
    CHECK(planAudio(10.0, 10.0, kRate).step == AudioStep::Write);
    CHECK(planAudio(10.0, 10.021, kRate).step == AudioStep::Write);
    CHECK(planAudio(10.0, 9.98, kRate).step == AudioStep::Write);
    // R056：0.5 秒以上的缺口原本整個略過
    for (double gap : {0.05, 0.49, 0.5, 0.8, 1.99, 2.0, 3.0, 25.0, 3600.0}) {
        const AudioPlan p = planAudio(10.0, 10.0 + gap, kRate);
        CHECK(p.step == AudioStep::Silence);
        CHECK(std::fabs(static_cast<double>(p.frames) / kRate - gap) < 1.0 / kRate);
    }
    const AudioPlan o = planAudio(10.0, 9.5, kRate);
    CHECK(o.step == AudioStep::Trim && o.frames == 24000);

    // 影像和聲音在同一個地方一起跳：那一段沒有內容
    CHECK(bothJumped(20.0, 87.0, 20.03, 87.03));
    CHECK(bothJumped(20.0, 87.0, 18.0, 86.0));
    CHECK(!bothJumped(20.0, 87.0, kUnknown, kUnknown));  // 影像沒有跳：真的沒有聲音，照補靜音
    CHECK(!bothJumped(20.0, 87.0, 5.0, 87.0));            // 不是同一個地方
    CHECK(!bothJumped(20.0, 87.0, 20.0, 60.0));
    CHECK(!bothJumped(20.0, 25.0, 20.0, 25.0));           // 跳得不遠：照時間走，補 5 秒靜音

    // 開頭與跳轉之後從哪裡開始
    CHECK(firstAudioSec(30.0, 28.0, kUnknown, kUnknown) == 30.0);    // 正常：第一包是目標之前的關鍵幀
    CHECK(firstAudioSec(30.0, kUnknown, kUnknown, kUnknown) == 30.0);  // 影像還沒讀到
    CHECK(firstAudioSec(30.0, 601.4, kUnknown, kUnknown) == 601.4);  // 起始時間不是 0 的 .ts
    CHECK(firstAudioSec(0.0, 1.45, kUnknown, kUnknown) == 1.45);
    CHECK(firstAudioSec(kUnknown, 1.45, kUnknown, kUnknown) == 1.45);  // 沒有跳轉：第一張影像
    CHECK(std::isnan(firstAudioSec(kUnknown, kUnknown, kUnknown, kUnknown)));
    CHECK(firstAudioSec(40.0, 18.0, 20.0, 87.0) == 87.0);            // 目標落在接起來的錄影中間沒有內容的那一段
    CHECK(firstAudioSec(19.0, 18.0, 20.0, 87.0) == 19.0);            // 目標在那一段之前：照常從目標開始
    CHECK(firstAudioSec(90.0, 88.0, 20.0, 87.0) == 90.0);
    CHECK(firstAudioSec(kUnknown, 0.0, 0.0, 12.0) == 0.0);           // 投影片的第一張還在畫面上，不可以跳到第二張

    // 還沒讀到聲音，還是本來就沒有
    CHECK(!audioHole(15.5, 16.0, false));
    CHECK(!audioHole(15.5, 20.0, false));
    CHECK(audioHole(15.5, 20.6, false));
    CHECK(audioHole(15.5, 16.0, true));      // 佇列滿了不會再讀：再等就永遠停在這裡
    CHECK(!audioHole(15.5, kUnknown, false));  // 聲音是另一個檔：影像讀到哪裡看不出來
}

void testCovered()
{
    const double inf = std::numeric_limits<double>::infinity();
    CHECK(coveredSec(12.0, false, false, kUnknown, false, true) == 12.0);
    CHECK(std::isnan(coveredSec(kUnknown, false, true, kUnknown, false, true)));
    CHECK(coveredSec(12.0, false, true, 11.5, false, true) == 11.5);
    CHECK(coveredSec(12.0, false, true, 11.5, false, false) == 11.5);
    CHECK(coveredSec(12.0, true, true, 11.5, false, true) == 11.5);   // 影像讀完了，等聲音
    CHECK(coveredSec(12.0, false, true, 11.5, true, true) == 12.0);   // 聲音讀完了
    CHECK(coveredSec(12.0, true, true, 11.5, true, true) == inf);
    CHECK(coveredSec(30.0, false, true, 15.5, false, true) == 25.0);  // 同一個檔：聲音這一段沒有內容，不必等它
    CHECK(coveredSec(30.0, false, true, 15.5, false, false) == 15.5);
    CHECK(coveredSec(8.0, false, true, 40.0, false, true) == 35.0);   // 投影片：影像很久才換一張
    CHECK(coveredSec(12.0, false, true, kUnknown, false, true) == 7.0);

    // 影像：封包用完、下一張已經晚了才算斷
    CHECK(videoDry(true, false, 10.00, 10.06, 10.2));
    CHECK(!videoDry(true, false, 10.00, 10.04, 10.2));
    CHECK(!videoDry(false, false, 10.00, 10.50, 10.2));  // 還有封包可以解：是解得慢，不是連線慢
    CHECK(!videoDry(true, true, 10.00, 10.50, 10.2));    // 影像已經全部讀完
    CHECK(!videoDry(true, false, 10.00, 12.00, 18.0));   // 聲音已經讀到很後面：這一段就是沒有新的畫面
    CHECK(videoDry(true, false, 10.00, 10.50, kUnknown));
    CHECK(!videoDry(true, false, kUnknown, 10.50, 10.2));
}

}  // namespace

int main()
{
    testRates();
    testTarget();
    testGate();
    testSimulatedLinks();
    testAudioGaps();
    testCovered();
    std::printf("buffer_policy_test: %d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
