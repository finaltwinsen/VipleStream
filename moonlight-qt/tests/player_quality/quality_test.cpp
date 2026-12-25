// VipleStream §MEDIA-QUALITY：playerquality.h 的單元測試（只用標準函式庫）。建置與執行：bash build.sh（結束碼＝失敗數）。
//
// 模擬：每 0.25 秒一步。播放位置照時間走（停下來存時不走）；下載照連線速度把「影片秒數」加進緩衝（緩衝到上限就不下載、
// 速度不更新）。換來源時新來源從空的緩衝開始（實際上舊來源還會播完它存的那一段，這裡從嚴）。
#include "streaming/player/playerquality.h"

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace playerquality;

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

struct Switch {
    double t;
    Action action;
    int kbps;
    Reason reason;
};

struct Sim {
    Controller c;
    double originalMbps = 12.7;
    double durationSec = 3600.0;
    double t = 0.0;
    double pos = 0.0;
    double buffer = 0.0;
    double rx = -1.0;
    double freshBytes = 0.0, freshSec = 0.0;
    bool holding = false;
    bool paused = false;
    int kbps = 0;  // 0＝原檔
    std::vector<Switch> switches;
    static constexpr double kDt = 0.25;

    explicit Sim(Mode mode = Mode::Auto, bool transcode = true)
    {
        c.reset(mode, transcode);
        c.restart(0.0);
    }
    double need() const { return kbps > 0 ? kbps / 1000.0 : originalMbps; }
    void seek(double to)
    {
        pos = to;
        buffer = 0.0;
        freshBytes = freshSec = 0.0;
        holding = false;
        c.restart(t);
    }
    void run(const std::function<double(double)>& link, double seconds)
    {
        const double end = t + seconds;
        while (t < end && pos < durationSec) {
            t += kDt;
            const double cap = queueBudget(need(), kQueueGoalSec).sec;
            const double remainToRead = durationSec - pos - buffer;
            const bool full = buffer >= cap || remainToRead <= 0.0;
            if (!full) {
                const double l = link(t);
                buffer += std::min(l * kDt / need(), remainToRead);
                rx = l;
                freshBytes += l * 1e6 / 8.0 * kDt;
                freshSec += kDt;
            }
            if (!paused) {
                if (holding) {
                    holding = buffer < 2.0 && !full;
                }
                else {
                    const double play = std::min(kDt, buffer);
                    pos += play;
                    buffer -= play;
                    holding = buffer <= 0.0 && pos < durationSec;
                }
            }
            Sample s;
            s.nowSec = t;
            s.paused = paused;
            s.holding = holding;
            s.bufferSec = buffer;
            s.queueFull = full;
            s.rxMbps = rx;
            s.freshMbps = freshSec >= 1.0 ? freshBytes * 8.0 / 1e6 / freshSec : -1.0;
            s.freshSec = freshSec;
            s.freshBytes = freshBytes;
            s.originalMbps = originalMbps;
            s.remainSec = std::max(durationSec - pos, 0.01);  // 0＝不知道；播到片尾的那一刻也是知道的（同 PlayerSession）
            const Decision d = c.step(s);
            if (d.action != Action::Stay) {
                switches.push_back({t, d.action, d.kbps, d.reason});
                kbps = d.kbps;  // Up 時 0＝原檔
                buffer = 0.0;  // 新來源從空的開始
                freshBytes = freshSec = 0.0;
                holding = false;
                c.switched(t, kbps);
            }
        }
    }
    int count(Action a) const
    {
        int n = 0;
        for (const Switch& s : switches) {
            n += s.action == a ? 1 : 0;
        }
        return n;
    }
};

double fixed(double mbps, double) { return mbps; }

// 驗收 1：固定 5.7 Mbps 播 12.7 Mbps——開頭幾秒內就降到 5.7×0.8，之後一路不再換、也不會卡
void testFixedSlow()
{
    Sim s;
    s.run([](double t) { return fixed(5.7, t); }, 1200.0);
    CHECK(s.switches.size() == 1);
    if (!s.switches.empty()) {
        CHECK(s.switches[0].action == Action::Down);
        CHECK(s.switches[0].reason == Reason::StartTooSlow);
        CHECK(s.switches[0].t <= kFreshMinSec + 1.0);
        CHECK(near(s.switches[0].kbps, 5.7 * 0.8 * 1000.0, 1.0));
    }
    CHECK(s.pos > 1190.0);  // 換完之後沒有卡
    CHECK(s.buffer > kUpBufferSec);

    // 原始畫質：不轉檔
    Sim o(Mode::Original);
    o.run([](double t) { return fixed(5.7, t); }, 300.0);
    CHECK(o.switches.empty());
    // 主機不能轉檔的自動模式：一樣不轉
    Sim n(Mode::Auto, false);
    n.run([](double t) { return fixed(5.7, t); }, 300.0);
    CHECK(n.switches.empty());
}

// 驗收 2：20 → 5 → 20 Mbps——快的時候不動、變慢之後降、恢復之後升回原檔，只換這兩次
void testFastSlowFast()
{
    Sim s;
    auto link = [](double t) { return t < 300.0 ? 20.0 : t < 900.0 ? 5.0 : 20.0; };
    s.run(link, 300.0);
    CHECK(s.switches.empty());
    CHECK(s.buffer > 100.0);  // 存到約 2 分鐘
    s.run(link, 600.0);
    CHECK(s.count(Action::Down) == 1);
    if (!s.switches.empty()) {
        CHECK(s.switches[0].reason == Reason::LowAndFalling);
        CHECK(near(s.switches[0].kbps, 4000.0, 1.0));
        // 緩衝從約 2 分鐘以每秒 (1 − 5/12.7) 秒的速度往下掉，到 10 秒以下才降
        CHECK(s.switches[0].t > 450.0);
    }
    CHECK(s.count(Action::Up) == 0);
    s.run(link, 400.0);
    CHECK(s.count(Action::Down) == 1);
    CHECK(s.count(Action::Up) == 1);
    if (s.switches.size() == 2) {
        CHECK(s.switches[1].reason == Reason::FastAgain);
        CHECK(s.switches[1].t >= 900.0 + kUpHoldSec);  // 要連續夠快 30 秒
    }
    CHECK(s.kbps == 0);
}

// 驗收 3：剛跳轉——緩衝是空的，不看 10 秒，看速度
void testJustSeeked()
{
    // 連線夠快：跳轉之後緩衝雖然不到 10 秒，也不降
    Sim fast;
    fast.run([](double t) { return fixed(20.0, t); }, 200.0);
    fast.seek(1000.0);
    fast.run([](double t) { return fixed(20.0, t); }, 60.0);
    CHECK(fast.switches.empty());

    // 跳轉之後連線變慢：量滿 3 秒（或 2 MB）就降，不等緩衝掉
    Sim slow;
    auto link = [](double t) { return t < 200.0 ? 20.0 : 5.7; };
    slow.run(link, 200.0);
    CHECK(slow.switches.empty());
    slow.seek(1000.0);
    slow.run(link, 30.0);
    CHECK(slow.switches.size() == 1);
    if (!slow.switches.empty()) {
        CHECK(slow.switches[0].reason == Reason::StartTooSlow);
        CHECK(slow.switches[0].t <= 200.0 + kFreshMinSec + 0.5);
    }

    // 量得還不夠久（不到 3 秒、不到 2 MB）不判斷
    Controller c;
    c.reset(Mode::Auto, true);
    c.restart(0.0);
    Sample sm;
    sm.nowSec = 1.0;
    sm.freshMbps = 1.0;
    sm.freshSec = 1.0;
    sm.freshBytes = 125000.0;
    sm.rxMbps = 1.0;
    sm.originalMbps = 12.7;
    sm.remainSec = 3000.0;
    CHECK(c.step(sm).action == Action::Stay);
    sm.nowSec = 3.5;
    sm.freshSec = 3.5;
    CHECK(c.step(sm).action == Action::Down);
}

// 驗收 4：剩 8 秒片尾——不換（換了也來不及緩衝）
void testNearEnd()
{
    Sim s;
    s.durationSec = 600.0;
    s.run([](double t) { return fixed(20.0, t); }, 100.0);
    s.seek(592.0);
    s.run([](double t) { return fixed(5.7, t); }, 30.0);
    CHECK(s.switches.empty());
    CHECK(s.pos >= 599.9);

    // 剩下 100 秒、緩衝 60 秒、速度是需要的一半：60 + 0.45 × 100 ≥ 100，看得完，不降
    Controller c;
    c.reset(Mode::Auto, true);
    c.restart(0.0);
    Sample sm;
    sm.originalMbps = 12.7;
    sm.rxMbps = 6.35;
    sm.freshMbps = 6.35;
    sm.freshSec = 10.0;
    sm.remainSec = 100.0;
    for (int i = 0; i < 40; i++) {
        sm.nowSec = i * 0.25;
        sm.bufferSec = 60.0 - i * 0.1;
        CHECK(c.step(sm).action == Action::Stay);
    }
}

// 驗收 5：速度在門檻附近抖動——不反覆切換
void testJitter()
{
    // 平均 13 Mbps（12～14 交替）播 12.7 Mbps：不降
    Sim a;
    a.run([](double t) { return static_cast<int>(t / 5.0) % 2 ? 12.0 : 14.0; }, 1800.0);
    CHECK(a.switches.empty());

    // 緩衝在 10 秒上下（9.5～15.5 Mbps 交替）：最多降一次，降了就不回來回跳
    Sim b;
    b.run([](double t) { return t < 60.0 ? 20.0 : (static_cast<int>(t / 8.0) % 2 ? 9.5 : 15.5); }, 1800.0);
    CHECK(b.switches.size() <= 1);

    // 已經降到 4 Mbps，速度在升回門檻（1.3 × 12.7 ≈ 16.5）上下每 10 秒交替：從來沒有連續 30 秒夠快，不升
    Sim c;
    c.run([](double t) { return t < 10.0 ? 5.0 : (static_cast<int>(t / 10.0) % 2 ? 15.5 : 17.5); }, 1800.0);
    CHECK(c.count(Action::Down) == 1);
    CHECK(c.count(Action::Up) == 0);

    // 同一個門檻、但每 2 秒交替：最近的速度（模擬沒有平滑）一樣不會連續 30 秒夠快
    Sim d;
    d.run([](double t) { return t < 10.0 ? 5.0 : (static_cast<int>(t / 2.0) % 2 ? 16.0 : 17.0); }, 600.0);
    CHECK(d.count(Action::Up) == 0);
}

// 規則 4 的後半：升回失敗，下次等加倍、上限 10 分鐘
void testUpBackoff()
{
    Controller c;
    c.reset(Mode::Auto, true);
    c.restart(0.0);
    c.switched(0.0, 4000);
    double t = 0.0;
    Sample s;
    s.originalMbps = 12.7;
    s.remainSec = 5000.0;
    s.freshSec = 100.0;
    double expectHold = kUpHoldSec;
    for (int round = 0; round < 7; round++) {
        // 夠快、緩衝夠：等 expectHold 秒才升
        s.bufferSec = 100.0;
        s.rxMbps = 20.0;
        s.freshMbps = 20.0;
        double upAt = -1.0;
        for (int i = 0; i < 4000 && upAt < 0.0; i++) {
            t += 0.25;
            s.nowSec = t;
            if (c.step(s).action == Action::Up) {
                upAt = t;
            }
        }
        CHECK(upAt > 0.0);
        c.switched(t, 0);
        const double started = upAt;
        // 從第一個夠快的樣本算起（第一步只是開始計時）
        CHECK(near(c.upHoldSec(), expectHold, 1e-9));
        (void)started;
        // 升回之後又掉：緩衝不到 10 秒而且在掉（先過了開頭的期間）
        s.rxMbps = 5.0;
        s.freshMbps = 20.0;
        s.bufferSec = 20.0;
        for (int i = 0; i < 4; i++) {
            t += 0.25;
            s.nowSec = t;
            c.step(s);  // 緩衝 ≥ 10：結束開頭的期間
        }
        Decision d;
        for (int i = 0; i < 40 && d.action == Action::Stay; i++) {
            t += 0.25;
            s.nowSec = t;
            s.bufferSec = 9.5 - i * 0.1;
            d = c.step(s);
        }
        CHECK(d.action == Action::Down);
        CHECK(d.reason == Reason::LowAndFalling);
        expectHold = std::min(expectHold * 2.0, kUpHoldMaxSec);
        CHECK(near(c.upHoldSec(), expectHold, 1e-9));
        c.switched(t, d.kbps);
    }
    CHECK(near(c.upHoldSec(), kUpHoldMaxSec, 1e-9));
}

// §MEDIA-UP-PROOF：交接點的實測速度；被擋下來時等待加倍，之後夠快還是升得回去
void testUpProof()
{
    CHECK(upTooSlow(24.9, 9.1, 28e6, false, 41.0));    // 2026-12-25 頭盔上那一次
    CHECK(!upTooSlow(41.0, 9.1, 46e6, false, 41.0));
    CHECK(!upTooSlow(24.9, 9.1, 28e6, true, 41.0));    // 已經存滿
    CHECK(!upTooSlow(5.0, 1.5, 1e6, false, 41.0));     // 還沒量夠
    CHECK(upTooSlow(5.0, 1.5, 3e6, false, 41.0));      // 時間不夠但量夠多
    CHECK(!upTooSlow(-1.0, 9.0, 28e6, false, 41.0));
    CHECK(!upTooSlow(24.9, 9.1, 28e6, false, 0.0));

    Controller c;
    c.reset(Mode::Auto, true);
    c.switched(0.0, 6000);
    Sample s;
    s.originalMbps = 41.0;
    s.remainSec = 5000.0;
    s.bufferSec = 118.0;
    s.rxMbps = 89.0;
    s.freshMbps = 13.8;
    s.freshSec = 87.0;
    double t = 0.0, last = 0.0, expect = kUpHoldSec;
    for (int round = 0; round < 6; round++) {
        Decision d;
        while (d.action == Action::Stay && t < last + 2000.0) {
            t += 0.25;
            s.nowSec = t;
            d = c.step(s);
        }
        CHECK(d.action == Action::Up);
        CHECK(near(t - last, expect + 0.25, 0.26));
        c.upRejected(8.0);  // 8 × 0.7 不到 6 的 1.5 倍：不會改走規則 5
        CHECK(c.activeKbps() == 6000);
        last = t;
        expect = std::min(expect * 2.0, kUpHoldMaxSec);
        CHECK(near(c.upHoldSec(), expect, 1e-9));
    }
    // 被擋下來之後緩衝真的在掉：照樣能再降
    Decision d;
    s.rxMbps = 3.0;
    for (int i = 0; i < 60 && d.action == Action::Stay; i++) {
        t += 0.25;
        s.nowSec = t;
        s.bufferSec = 9.5 - i * 0.1;
        d = c.step(s);
    }
    CHECK(d.action == Action::Down);
}

// §MEDIA-STEP-UP：開頭很慢降到最低，之後線路好一點但不夠播原檔 → 往上到實測的七成，之後不再換也不卡
void testStepUp()
{
    Sim s;
    s.originalMbps = 44.9;
    s.run([](double t) { return t < 8.0 ? 0.6 : 5.4; }, 900.0);
    CHECK(s.count(Action::Up) >= 1 && s.count(Action::Up) <= 2);
    CHECK(s.kbps > 2500 && s.kbps <= 3780);
    for (const Switch& w : s.switches) {
        CHECK(w.action == Action::Down || w.reason == Reason::StepUp);
    }
    CHECK(s.count(Action::Down) <= 2);
    CHECK(s.buffer > 100.0);
    CHECK(s.pos > 860.0);
    const size_t n = s.switches.size();
    s.run([](double) { return 5.4; }, 1200.0);
    CHECK(s.switches.size() == n);  // 穩定之後不再換

    // 試原檔被擋下時量到 22 Mbps：下一次往上到 15.4，不是再試原檔
    Controller c;
    c.reset(Mode::Auto, true);
    c.switched(0.0, 8000);
    Sample q;
    q.originalMbps = 41.0;
    q.remainSec = 5000.0;
    q.bufferSec = 118.0;
    q.queueFull = true;
    q.rxMbps = 107.0;
    q.freshMbps = 90.0;
    q.freshSec = 14.0;
    double t = 0.0;
    auto next = [&]() {
        Decision d;
        for (int i = 0; i < 8000 && d.action == Action::Stay; i++) {
            t += 0.25;
            q.nowSec = t;
            d = c.step(q);
        }
        return d;
    };
    Decision d = next();
    CHECK(d.action == Action::Up && d.kbps == 0 && d.reason == Reason::FastAgain);
    c.upRejected(22.0);
    d = next();
    CHECK(d.action == Action::Up && d.reason == Reason::StepUp);
    CHECK(near(d.kbps, 15400.0, 1.0));
    c.switched(t, d.kbps);
    // 換上去之後撐不住：降下來，而且下次等更久
    const double hold = c.upHoldSec();
    q.queueFull = false;
    q.freshMbps = q.rxMbps = 6.0;
    q.freshSec = 5.0;
    q.bufferSec = 2.0;
    d = next();
    CHECK(d.action == Action::Down);
    CHECK(near(c.upHoldSec(), std::min(hold * 2.0, kUpHoldMaxSec), 1e-9));
}

// 再降一級：已經在轉檔，還是不到 10 秒而且在掉
void testStepDown()
{
    Sim s;
    // 開頭 5.7 → 降到 4.56；之後連線掉到 2 Mbps：再降
    s.run([](double t) { return t < 200.0 ? 5.7 : 2.0; }, 600.0);
    CHECK(s.count(Action::Down) >= 2);
    if (s.switches.size() >= 2) {
        CHECK(s.switches[1].kbps < s.switches[0].kbps);
        CHECK(s.switches[1].kbps <= static_cast<int>(s.switches[0].kbps * kStepFactor));
        CHECK(s.switches[1].kbps >= kMinKbps);
    }
    CHECK(s.count(Action::Up) == 0);
}

// 轉檔開不起來（主機忙）：退避
void testSwitchFailed()
{
    Controller c;
    c.reset(Mode::Auto, true);
    c.restart(0.0);
    Sample s;
    s.originalMbps = 12.7;
    s.rxMbps = 5.0;
    s.freshMbps = 5.0;
    s.freshSec = 5.0;
    s.remainSec = 3000.0;
    s.nowSec = 5.0;
    CHECK(c.step(s).action == Action::Down);
    c.switchFailed(5.0);
    s.nowSec = 20.0;
    CHECK(c.step(s).action == Action::Stay);
    s.nowSec = 36.0;
    CHECK(c.step(s).action == Action::Down);
    c.switchFailed(36.0);
    s.nowSec = 36.0 + 59.0;
    CHECK(c.step(s).action == Action::Stay);
    s.nowSec = 36.0 + 61.0;
    CHECK(c.step(s).action == Action::Down);
}

// 暫停：不判斷（緩衝只會長）
void testPaused()
{
    Sim s;
    s.paused = true;
    s.run([](double t) { return fixed(5.7, t); }, 300.0);
    CHECK(s.switches.empty());
    CHECK(s.buffer > 100.0);  // 暫停時繼續下載
}

void testBudget()
{
    const Budget b = queueBudget(12.7, kQueueGoalSec);
    CHECK(near(b.sec, 120.0, 1e-9));
    CHECK(near(b.bytes, 120.0 * 12.7e6 / 8.0 * kByteMargin, 1.0));
    const Budget low = queueBudget(1.0, kQueueGoalSec);
    CHECK(near(low.bytes, kMinQueueBytes, 1.0));
    CHECK(near(low.sec, 120.0, 1e-9));
    const Budget high = queueBudget(80.0, kQueueGoalSec);  // 4K 高碼率：記憶體上限 512 MB
    CHECK(near(high.bytes, kMaxQueueBytes, 1.0));
    CHECK(high.sec < 60.0 && high.sec > 30.0);
    const Budget unknown = queueBudget(0.0, kQueueGoalSec);
    CHECK(near(unknown.bytes, kMinQueueBytes, 1.0));
}

void testAdvice()
{
    // 1 小時 12.7 Mbps、收 5.7：要等的時間＝3600 × (12.7 / 5.13 − 1)，存不下（看完需要的緩衝超過 1 GB）
    Advice a = bufferAdvice(3600.0, 0.0, 5.7, 12.7);
    CHECK(a.show);
    CHECK(near(a.waitSec, 3600.0 * (12.7 / (5.7 * kAdviceMargin) - 1.0), 0.5));
    CHECK(!a.feasible);
    CHECK(a.playSec > 0.0 && a.playSec < 3600.0);
    // 10 分鐘、收 11：存得下
    a = bufferAdvice(600.0, 0.0, 11.0, 12.7);
    CHECK(a.show);
    CHECK(a.feasible);
    CHECK(near(a.playSec, 600.0, 1e-9));
    CHECK(a.waitSec > 60.0 && a.waitSec < 180.0);
    // 驗算：等 waitSec 之後播完，下載的剛好夠
    const double r = 11.0 * kAdviceMargin;
    CHECK(near(r * (a.waitSec + 600.0), 600.0 * 12.7, 1.0));
    // 速度夠、或只要等一下：不提示
    CHECK(!bufferAdvice(600.0, 0.0, 15.0, 12.7).show);
    CHECK(!bufferAdvice(20.0, 5.0, 11.0, 12.7).show);
    CHECK(!bufferAdvice(0.0, 0.0, 5.0, 12.7).show);
    CHECK(!bufferAdvice(600.0, 0.0, -1.0, 12.7).show);
}

void testHeightAndCodec()
{
    CHECK(heightFor(4000, 1920, 1080, 30.0, "hevc") == 0 || heightFor(4000, 1920, 1080, 30.0, "hevc") >= 1000);
    const int h = heightFor(2000, 1920, 1080, 30.0, "hevc");
    CHECK(h > 0 && h < 1080 && h % 8 == 0);
    CHECK(heightFor(2000, 1920, 1080, 30.0, "h264") < h);
    CHECK(heightFor(2000, 1920, 1080, 60.0, "hevc") < h);
    CHECK(heightFor(600, 5760, 2880, 30.0, "hevc") >= kMinHeight);
    CHECK(heightFor(50000, 3840, 2160, 30.0, "hevc") == 0);
    CHECK(heightFor(4000, 0, 0, 30.0, "hevc") == 0);
    CHECK(heightFor(600, 640, 300, 30.0, "hevc") == 0);  // 原本就比下限小
    CHECK(pickCodec("hevc,av1,h264") == "hevc");
    CHECK(pickCodec("av1, h264") == "h264");
    CHECK(pickCodec("av1") == "av1");
    CHECK(pickCodec("") == "");
    CHECK(pickCodec("hevc_nvenc") == "");
}

// §MEDIA-CHUNK-EOF：主機轉檔串流收完到片尾、畫面都在緩衝裡時，速度變 0／量不到或凍結在舊高速都不可降畫質或升回原檔
void testAfterEof()
{
    // 1. 收完到片尾（queueFull=true, bufferSec=remainSec），下載速度變 0 或 -1：原檔與轉檔模式、含 m_Fresh 階段都不降
    for (int active : {0, 4000}) {
        for (double rx : {0.0, -1.0}) {
            Controller c;
            c.reset(Mode::Auto, true);
            c.restart(0.0);
            if (active > 0) {
                c.forced(0.0, active);
            }
            Sample s;
            s.queueFull = true;
            s.remainSec = 100.0;
            s.bufferSec = 100.0;
            s.rxMbps = rx;
            s.freshMbps = rx;
            s.freshSec = 5.0;
            s.freshBytes = 4.0 * 1024 * 1024;
            s.originalMbps = 12.7;
            for (int i = 0; i < 160; i++) {
                s.nowSec = 5.0 + i * 0.25;
                CHECK(c.step(s).action == Action::Stay);
            }
        }
    }

    // 2. 對應 MediaPipeline 在 EOF 後 Gate::status().aheadSec 歸零（coveredSec=+inf -> aheadSec=0.0），
    //    queueFull=true、仍在 m_Fresh 期間：不觸發 StartTooSlow
    for (double speed : {0.0, 2.0, -1.0}) {
        Controller c;
        c.reset(Mode::Auto, true);
        c.restart(0.0);
        c.forced(0.0, 4000);
        Sample s;
        s.queueFull = true;
        s.remainSec = 100.0;
        s.bufferSec = 0.0;
        s.rxMbps = speed;
        s.freshMbps = speed;
        s.freshSec = 5.0;
        s.freshBytes = 4.0 * 1024 * 1024;
        s.originalMbps = 12.7;
        for (int i = 0; i < 40; i++) {
            s.nowSec = 5.0 + i * 0.25;
            CHECK(c.step(s).action == Action::Stay);
        }
    }

    // 3. 轉檔串流收完到片尾（bufferSec=remainSec=100 > kUpBufferSec），rxMbps 凍結在高速連續超過 kUpHoldSec：不升回原檔
    {
        Controller c;
        c.reset(Mode::Auto, true);
        c.restart(0.0);
        c.forced(0.0, 4000);
        Sample s;
        s.queueFull = true;
        s.remainSec = 100.0;
        s.bufferSec = 100.0;
        s.rxMbps = 20.0;
        s.freshMbps = 20.0;
        s.freshSec = 10.0;
        s.originalMbps = 12.7;
        for (int i = 0; i < 160; i++) {
            s.nowSec = 10.0 + i * 0.25;
            CHECK(c.step(s).action == Action::Stay);
        }
    }

    // 4. Sim 端到端：片長 250 秒，前 140 秒 5.7 Mbps 觸發降畫質，接著 30 Mbps 迅速收完到 EOF 再播完緩衝
    {
        Sim s;
        s.durationSec = 250.0;
        auto link = [](double t) { return t < 140.0 ? 5.7 : 30.0; };
        s.run(link, 260.0);
        CHECK(s.count(Action::Down) == 1);
        CHECK(s.count(Action::Up) == 0);
        CHECK(s.pos >= 249.9);
    }
}

// §MEDIA-PAUSE-REOPEN：只有暫停夠久之後的第一次斷線算數
void testOnBreak()
{
    // 暫停 5 分鐘後續播才發現斷了：手上 100 秒，先播
    CHECK(onBreak(true, false, 103.0, -1.0) == BreakStep::PlayBuffer);
    CHECK(onBreak(true, false, kBreakSwitchSec + 0.1, -1.0) == BreakStep::PlayBuffer);
    // 快播完了：背景接新的
    CHECK(onBreak(true, false, kBreakSwitchSec, -1.0) == BreakStep::Switch);
    CHECK(onBreak(true, false, kBreakMinSec, -1.0) == BreakStep::Switch);
    // 上一次沒接成：隔一下再試
    CHECK(onBreak(true, false, 10.0, 1.0) == BreakStep::PlayBuffer);
    CHECK(onBreak(true, false, 10.0, kBreakRetrySec) == BreakStep::Switch);
    // 來不及在背景準備：照舊重開
    CHECK(onBreak(true, false, kBreakMinSec - 0.1, -1.0) == BreakStep::Reopen);
    CHECK(onBreak(true, false, 1.0, 1.0) == BreakStep::Reopen);
    // 暫停中不接，續播再說
    CHECK(onBreak(true, true, 10.0, -1.0) == BreakStep::PlayBuffer);
    // 不是連線的問題（解碼器停了）：存再多也播不出來
    CHECK(onBreak(false, false, 100.0, -1.0) == BreakStep::Reopen);
}

void testIdlePause()
{
    IdlePause p;
    p.sample(false, 0.0);
    p.sample(true, 10.0);
    p.sample(true, 10.0 + kIdlePauseSec - 1.0);
    CHECK(!p.longPaused());
    p.sample(false, 80.0);  // 短暫停好幾次不累加
    p.sample(true, 81.0);
    p.sample(true, 100.0);
    CHECK(!p.longPaused());
    p.sample(true, 81.0 + kIdlePauseSec);
    CHECK(p.longPaused());
    p.sample(false, 200.0);  // 續播後仍要記得：緩衝播完才會發現斷線
    CHECK(p.longPaused());
    p.reset(210.0);
    CHECK(!p.longPaused());
    p.sample(true, 300.0);  // 暫停途中重開過：從重開那一刻重新算
    p.reset(340.0);
    p.sample(true, 340.0 + kIdlePauseSec - 1.0);
    CHECK(!p.longPaused());
    p.sample(true, 340.0 + kIdlePauseSec);
    CHECK(p.longPaused());
}

}  // namespace

// §MEDIA-DOWN-RECENT：降到多少用哪個速度算（數字取自 2026-12-25 的實測紀錄）
void testDownSpeed()
{
    // 線路剛從很快掉到 6 Mbps：6 秒平均 30，最近 3 秒才是真的
    CHECK(near(downSpeed(30.0, 5.8, 6.6), 6.0, 0.01));   // 兩成的下限比 5.8 高一點
    CHECK(near(downSpeed(16.2, 11.1, 11.1), 11.1, 0.01));
    // 最近 3 秒比較快（正在恢復）或還量不出來：照舊
    CHECK(near(downSpeed(5.0, 9.0, 10.0), 5.0, 0.01));
    CHECK(near(downSpeed(5.0, -1.0, 10.0), 5.0, 0.01));
    // 斷線兩三秒：不會一路掉到最低
    CHECK(near(downSpeed(20.0, 0.0, 10.0), 4.0, 0.01));
    // 剛開始量不到 3 秒：打五折；滿 3 秒就不打
    CHECK(near(downSpeed(13.1, 13.1, 1.4), 6.55, 0.01));
    CHECK(near(downSpeed(13.1, 13.1, 3.0), 13.1, 0.01));

    // 整條走一次：原檔 41.7，緩衝剩 5.8 秒而且在掉
    Controller c;
    c.reset(Mode::Auto, true);
    c.restart(0.0);
    Decision d;
    for (int i = 0; i <= 20 && d.action == Action::Stay; i++) {
        Sample s;
        s.nowSec = 2.0 + i * 0.25;
        s.bufferSec = i < 4 ? 11.0 : 9.8 - (i - 4) * 0.25;
        s.originalMbps = 41.7;
        s.rxMbps = 30.0;
        s.recentMbps = 5.8;
        s.freshMbps = 82.9;
        s.freshSec = 6.6;
        s.freshBytes = 68e6;
        s.remainSec = 200.0;
        d = c.step(s);
    }
    CHECK(d.action == Action::Down);
    CHECK(d.reason == Reason::LowAndFalling);
    CHECK(near(d.kbps, 4800.0, 1.0));  // 以前是 24000，換過去馬上又要再降一次
}

int main()
{
    testFixedSlow();
    testFastSlowFast();
    testJustSeeked();
    testNearEnd();
    testJitter();
    testUpBackoff();
    testUpProof();
    testStepUp();
    testStepDown();
    testDownSpeed();
    testSwitchFailed();
    testPaused();
    testBudget();
    testAdvice();
    testHeightAndCodec();
    testAfterEof();
    testIdlePause();
    testOnBreak();
    std::printf("player_quality: %d checks, %d failed\n", g_Checks, g_Failed);
    return g_Failed;
}
