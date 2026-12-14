// §RATE-CAUSE-HOST-DRIFT／§RATE-UP-STALL-1214／§RATE-PROBE-HOST-1214／§RATE-UP-WHY-1214 離線測試（2026-12-14）。
// 重播 12-14 CachyOS 兩組場次的時間線（client log 只有 10 秒粒度，這裡的逐格序列是照那些數字重建的）：
//   c0／c1（雙卡、遊戲 139～143 fps）：開場約 20 秒降半速之後，半速每 10 秒有 10～40 格短重複、每 20～40 秒一次 8～51 格的斷流，
//                                     整場沒有試升過；其中短重複大半是遊戲慢一點點造成的相位滑動（host 每 10 秒少出約 9 張）。
//   d0／d1（單卡、host 只出約 67 fps）：降半速後 host 只剩 48 fps，送出延遲 12→24 ms。
// 不連 Qt／OpenXR。
#include "streaming/xr/xrrateauto.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

static int g_fail = 0;
#define CHECK(c, msg)                       \
    do {                                    \
        if (!(c)) {                         \
            std::printf("FAIL: %s\n", msg); \
            ++g_fail;                       \
        }                                   \
        else {                              \
            std::printf("ok: %s\n", msg);   \
        }                                   \
    } while (0)

namespace {

const double kPeriodUs = 6944.0;  // 144 Hz（XrVideo 給的是整數 µs）

// host 依 fps 出畫格、每 div 張送一張；回傳 seconds 秒後 HostCadence 累計記了幾格 host。
// jitterUs＝每張 Present 時刻的抖動（確定性的鋸齒）；dropEvery＞0＝每這麼多張送出的影像掉一張（幀號不連號）
uint32_t cadence(double fps, int div, int seconds, double jitterUs = 0.0, int dropEvery = 0)
{
    xrrate::HostCadence hc;
    const int images = static_cast<int>(fps * seconds);
    int64_t frameNo = 0;
    int sent = 0;
    for (int i = 0; i < images; i += div) {
        const double tUs = 1e6 * i / fps + jitterUs * ((i / div) % 3 - 1);
        const int64_t pts90 = static_cast<int64_t>(std::llround(tUs * 0.09));
        ++frameNo;
        ++sent;
        if (dropEvery > 0 && sent % dropEvery == 0) {
            continue;  // 網路掉了這一張：解碼端看不到這個幀號
        }
        hc.onFrame(frameNo, pts90, kPeriodUs, div, false);
    }
    return hc.cumulative();
}

// AutoRate 的半速模擬：每張影像佔 2 格；每個 5 秒視窗插 shortPerWin 段 1 格的預期外重複（網路），
// 每 stallEveryS 秒插一段 stallLen 格的斷流；hostPerWin＝另外插幾段「host 少出一張」（結束那段重複的新影像帶 hostSlots＝1）
struct HalfSim {
    xrrate::AutoRate a;
    uint64_t now = 1000000;
    bool upAsked = false;
    bool probeFailed = false;
    xrrate::AutoRate::UpBlock lastBlock = xrrate::AutoRate::UpBlock::NotHalf;
    bool sawStallsBlock = false;

    void slot(bool newFrame, uint32_t host = 0)
    {
        now += static_cast<uint64_t>(kPeriodUs);
        a.onSlot(newFrame, now, false, false, host);
        const auto r = a.poll(now);
        if (r.div == 1) {
            upAsked = true;
            a.onApplied(1, true, now);
        }
        else if (r.div == 2) {
            if (r.reason == xrrate::AutoRate::Reason::ProbeFail) {
                probeFailed = true;
            }
            a.onApplied(2, true, now);
        }
        if (a.lastUpBlock() == xrrate::AutoRate::UpBlock::Stalls) {
            sawStallsBlock = true;
        }
        lastBlock = a.lastUpBlock();
    }

    void goHalf()
    {
        a.reset(now);
        for (int i = 0; i < 144 * 16; ++i) {
            slot(true);
        }
        a.forceDown(false);
        slot(true);
    }

    // 跑 seconds 秒；回傳時 upAsked 表示有沒有要求升回全速
    void run(int seconds, int shortPerWin, int hostPerWin, int stallEveryS, int stallLen, bool stopOnUp = true)
    {
        const int winFrames = 72 * 5;
        int frameInWin = 0;
        int sinceStall = 0;
        const int total = 72 * seconds;
        for (int f = 0; f < total; ++f) {
            if (stopOnUp && upAsked) {
                return;
            }
            const int div = a.div();
            uint32_t host = 0;
            int extra = 0;
            // 這個視窗裡平均分散的幾段
            const int nEvents = shortPerWin + hostPerWin;
            if (nEvents > 0 && frameInWin % (winFrames / nEvents) == 0 && frameInWin / (winFrames / nEvents) < nEvents) {
                const int k = frameInWin / (winFrames / nEvents);
                extra = 1;
                host = k < hostPerWin ? 1u : 0u;
            }
            if (stallEveryS > 0 && ++sinceStall >= 72 * stallEveryS) {
                sinceStall = 0;
                extra = stallLen;
                host = 0;
            }
            // 上一張的預期格（div－1 格）＋預期外的 extra 格，然後新影像
            for (int i = 0; i < div - 1 + extra; ++i) {
                slot(false);
            }
            slot(true, host);
            frameInWin = (frameInWin + 1) % winFrames;
        }
    }
};


// §RATE-HOST-CREDIT-1214：端到端——host 出影像（HostCadence 跟著每張影像累計）→ 到達頭盔 → 顯示模型（半速節奏鎖：
// 每張滿 div 格才換、換成已經到的最新一張）→ 照 pcvrRateSlot 把「這張的累計 − 上一張顯示的累計」餵給 AutoRate。
// lateEvery＞0＝每這麼多張有一張晚到 lateUs（網路）。回傳 60 秒後的整場累計
struct E2E {
    uint64_t host = 0, net = 0;
    uint32_t short15 = 0;
};
E2E endToEnd(double fps, int div, int lateEvery, double lateUs, double jitterUs = 300.0)
{
    const double disp = 1e6 / 144.0;
    xrrate::HostCadence hc;
    xrrate::AutoRate a;
    const uint64_t base = 1000000;
    a.reset(base);
    if (div == 2) {
        a.forceDown(false);
        a.poll(base);
        a.onApplied(2, true, base);
    }
    struct F {
        double arr;
        uint32_t cum;
    };
    std::vector<F> fr;
    int64_t fn = 0;
    for (int i = 0; i < fps * 60; i += div) {
        const double t = 1e6 * i / fps;
        ++fn;
        const uint32_t c = hc.onFrame(fn, static_cast<int64_t>(std::llround(t * 0.09)), kPeriodUs, div, false);
        const double late = lateEvery > 0 && fn % lateEvery == 0 ? lateUs : 0.0;
        fr.push_back({t + 3000.0 + static_cast<double>(fn % 3) * jitterUs + late, c});
    }
    size_t next = 0;
    int shown = div;
    uint32_t lastCum = 0;
    bool have = false;
    for (int sl = 0; sl < 144 * 60; ++sl) {
        const double t = sl * disp;
        bool nf = false;
        uint32_t host = 0;
        if (shown >= div && next < fr.size() && fr[next].arr <= t) {
            size_t k = next;
            while (k + 1 < fr.size() && fr[k + 1].arr <= t) {
                ++k;
            }
            host = have ? fr[k].cum - lastCum : 0u;
            lastCum = fr[k].cum;
            have = true;
            next = k + 1;
            nf = true;
            shown = 0;
        }
        ++shown;
        a.onSlot(nf, base + static_cast<uint64_t>(t), false, false, host);
    }
    return {a.totalHostSlots(), a.totalNetSlots(), a.recentSum(3)};
}

}  // namespace

int main()
{
    // ── §RATE-CAUSE-HOST-DRIFT ──
    {
        // c0 半速：遊戲 143.1 fps、每兩張送一張。10 秒 host 少出 1440－1431＝9 格
        const uint32_t c = cadence(143.1, 2, 10);
        std::printf("  drift 143.1 fps half: %u slots / 10 s\n", c);
        CHECK(c >= 7 && c <= 10, "slow game at half rate: the slow phase slide is counted as host (about 9 slots / 10 s)");
        const uint32_t f = cadence(143.1, 1, 10);
        std::printf("  drift 143.1 fps full: %u slots / 10 s\n", f);
        CHECK(f >= 7 && f <= 10, "slow game at full rate: same");
        const uint32_t d = cadence(67.0, 1, 10);
        std::printf("  host 67 fps full: %u slots / 10 s\n", d);
        CHECK(d >= 760 && d <= 775, "host at 67 fps on 144 Hz: about 770 slots / 10 s");
        // 遊戲跟得上（144 fps）但 Present 抖 ±1.5 ms：不累積
        const uint32_t j = cadence(144.0, 2, 60, 1500.0);
        std::printf("  144 fps +-1.5 ms jitter, 60 s: %u\n", j);
        CHECK(j <= 1, "Present jitter does not accumulate into host slots");
        // 整數 µs 的週期誤差（6944 vs 6944.44）：10 分鐘最多幾格
        const uint32_t e = cadence(1e6 / 6944.444, 1, 600);
        std::printf("  exact 144 fps, 600 s: %u\n", e);
        CHECK(e <= 7, "integer-us period error stays tiny (<= 1 slot per ~100 s)");
        // 網路掉張（幀號不連號）：鏈重來，不會記成 host
        const uint32_t l = cadence(144.0, 1, 30, 0.0, 50);
        CHECK(l == 0, "network drops break the chain and are not counted as host");
        // 舊行為：一張真的少出（間隔多一整格）照舊記 1 格
        xrrate::HostCadence hc;
        const int64_t step = static_cast<int64_t>(std::llround(2 * kPeriodUs * 0.09));
        hc.onFrame(1, 0, kPeriodUs, 2, false);
        hc.onFrame(2, step, kPeriodUs, 2, false);
        hc.onFrame(3, step * 2 + step / 2, kPeriodUs, 2, false);  // 多 1 格
        CHECK(hc.cumulative() == 1, "one missing image at half rate still counts 1 slot");
        // 換分頻：鏈重來（舊分頻的張數不拿來算新分頻）
        hc.onFrame(4, step * 3, kPeriodUs, 1, false);
        hc.onFrame(5, step * 3 + step / 2, kPeriodUs, 1, false);
        CHECK(hc.cumulative() == 1, "div change restarts the chain");
    }


    // ── §RATE-HOST-CREDIT-1214：端到端（HostCadence → 顯示 → AutoRate）──
    {
        const E2E h = endToEnd(143.1, 2, 0, 0.0);
        std::printf("  e2e 143.1 fps half: host=%llu net=%llu short15=%u\n", (unsigned long long) h.host, (unsigned long long) h.net, h.short15);
        CHECK(h.host >= 45 && h.net <= 5 && h.short15 <= 3, "e2e: slow game at half rate ends up as host, not network");
        // 全速沒有節奏鎖、這個簡化的顯示模型也沒有緩衝：相位滑到格邊時到達抖動會造成「重複一格＋跳一格」的來回
        // （頭盔有緩衝，不會這樣），所以全速這一項不加抖動
        const E2E f = endToEnd(143.1, 1, 0, 0.0, 0.0);
        std::printf("  e2e 143.1 fps full: host=%llu net=%llu short15=%u\n", (unsigned long long) f.host, (unsigned long long) f.net, f.short15);
        CHECK(f.host >= 45 && f.net <= 5, "e2e: slow game at full rate ends up as host");
        // host 跟得上（144 fps），網路每 40 張晚到 12 ms：全部是網路，host 幾乎不記
        const E2E n = endToEnd(144.0, 2, 40, 12000.0);
        std::printf("  e2e 144 fps half, late every 40: host=%llu net=%llu\n", (unsigned long long) n.host, (unsigned long long) n.net);
        CHECK(n.host <= 3 && n.net >= 50, "e2e: network lateness stays network");
    }

    // ── §RATE-UP-STALL-1214：半速時零星斷流不再擋住試升 ──
    {
        // c0／c1 半速：每 5 秒 3 段網路短重複、每 25 秒一段 8 格斷流（舊版要 30 秒 0 次斷流）
        HalfSim s;
        s.goHalf();
        CHECK(s.a.div() == 2, "replay starts at half rate");
        s.run(120, 3, 0, 25, 8);
        CHECK(s.upAsked, "half rate with a short stall every 25 s: tries full rate after the dwell");
    }
    {
        // 每 6 秒一段斷流（15 秒 2～3 次）＝線路真的常停：照舊不升，原因是 stalls
        HalfSim s;
        s.goHalf();
        s.run(120, 3, 0, 6, 8);
        CHECK(!s.upAsked, "a stall every 6 s still blocks the probe");
        CHECK(s.sawStallsBlock, "...and the log reason is stalls");
    }
    {
        // c0 02:10 以後真的變差（每 15 秒 84～243 格）：不升
        HalfSim s;
        s.goHalf();
        s.run(120, 30, 0, 0, 0);
        CHECK(!s.upAsked, "bad network at half rate (30 short repeats / 5 s): no probe");
        CHECK(s.lastBlock == xrrate::AutoRate::UpBlock::WindowMax || s.lastBlock == xrrate::AutoRate::UpBlock::Sum15,
              "...reason is window/sum15");
    }
    {
        // c0 半速重建：每 5 秒 3 段網路＋6 段 host 慢滑（有 §RATE-CAUSE-HOST-DRIFT 時 host 那幾段帶 hostSlots）→ 升
        HalfSim s;
        s.goHalf();
        s.run(120, 3, 6, 30, 8);
        CHECK(s.upAsked, "c0 half rate rebuilt (host slide attributed): tries full rate");
        // 同樣的序列但 host 那幾段沒被認出來（舊版）：每 15 秒 27 格 > 22 → 不升
        HalfSim o;
        o.goHalf();
        o.run(120, 9, 0, 30, 8);
        CHECK(!o.upAsked, "same sequence with the host slide counted as network: no probe (the old self-lock)");
    }
    {
        // 乾淨的半速（rb4／apoff 那幾場成功升回的情況）：照舊升，時間點是 dwell 滿的那一刻附近
        HalfSim s;
        s.goHalf();
        const uint64_t t0 = s.now;
        s.run(120, 1, 0, 0, 0);
        CHECK(s.upAsked, "clean half rate: tries full rate");
        CHECK(s.now - t0 < 70000000ull, "...within dwell + a window or two");
    }

    // ── §RATE-PROBE-HOST-1214：試升期間 host 是瓶頸，不退回半速 ──
    {
        HalfSim s;
        s.goHalf();
        s.run(120, 1, 0, 0, 0);
        CHECK(s.upAsked && s.a.div() == 1, "probe started (full rate)");
        // 全速試升期間：每 5 秒 20 段網路、80 段 host（d0 的比例：host 788 對 396）
        xrrate::AutoRate& a = s.a;
        for (int w = 0; w < 6; ++w) {
            for (int f = 0; f < 720; ++f) {
                const bool ev = f % 7 == 0 && f / 7 < 100;
                const uint32_t host = ev && (f / 7) % 5 != 0 ? 1u : 0u;  // 每 5 段 4 段是 host
                if (ev) {
                    s.slot(false);
                }
                s.slot(true, host);
            }
        }
        CHECK(!s.probeFailed && a.div() == 1, "host-dominated repeats during the probe do not send it back to half rate");
        CHECK(a.hostDominantSkips() > 0, "...counted as host-dominant skip");
    }
    {
        // 對照：試升期間網路真的差（全部算網路）→ 照舊退回
        HalfSim s;
        s.goHalf();
        s.run(120, 1, 0, 0, 0);
        for (int w = 0; w < 3; ++w) {
            for (int f = 0; f < 720; ++f) {
                if (f % 30 == 0) {
                    s.slot(false);
                }
                s.slot(true);
            }
        }
        CHECK(s.probeFailed, "network repeats during the probe still fail it");
    }

    std::printf(g_fail ? "%d FAILED\n" : "ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
