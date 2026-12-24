// §ML-PAIR-RETRY 的離線模擬（2026-12-24）：client 的退回排程用真的 VrMultiLinkPair.h（VrMultiLink.c 共用），
// server 的同 id 重綁判斷用真的 Sunshine/src/vr/vr_multilink_logic.h::hotadd_rebind_allowed。時鐘與封包在記憶體裡跑，
// 不開 socket。情境：單向不通（PING 到得了主機、PONG 回不來）、完全不通（新位址雙向都不通）、封包偶爾掉、
// 舊主機（沒熱插拔，client 照原本配法），另外加一個上游延遲造成第一次退回被拒、要等遞增間隔重試的案例。
#include "VrMultiLinkPair.h"
#include "vr_multilink_logic.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_checks;
static int g_fail;

#define CHECK(cond) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define IP(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

namespace {

constexpr uint64_t kTickMs = 10;
constexpr uint64_t kPingEveryMs = 250;
constexpr uint64_t kPairFallbackMs = 1500;

struct NetCfg {
    uint32_t newAddr = IP(192, 168, 1, 20);
    uint32_t oldAddr = IP(192, 168, 1, 10);
    bool hotaddAgreed = true;
    int upDropPctNew = 0;
    int downDropPctNew = 0;
    int upDropPctOld = 0;
    int downDropPctOld = 0;
    uint64_t upDelayNewMs = 5;
    uint64_t downDelayNewMs = 5;
    uint64_t upDelayOldMs = 5;
    uint64_t downDelayOldMs = 5;
    uint32_t seed = 1;
};

struct Event {
    uint64_t atMs;
    bool upstream;  // true＝client→server 的 PING；false＝server→client 的 PONG
    uint32_t addr;
    bool confirmed;
};

struct SimResult {
    bool connected = false;
    bool havePong = false;
    uint32_t curAddr = 0;
    uint32_t serverAddr = 0;
    uint64_t lastPingSentMs = 0;
    uint64_t fallbackStartedMs = 0;
    uint64_t fallbackDoneMs = 0;
    int attempts = 0;
    int serverRefuses = 0;
    int serverRebinds = 0;
    int clientRebinds = 0;
    int pongs = 0;
    std::vector<uint64_t> launchTimes;
    std::vector<uint32_t> launchAddrs;
};

class Sim {
public:
    explicit Sim(NetCfg cfg): cfg_(cfg), rng_(cfg.seed) {}

    SimResult run(uint64_t durationMs)
    {
        // 舊主機沒有熱插拔：vrmlp_server_for_host 會讓新配對直接照舊規則配（和 VrMultiLink.c 一樣）。
        curAddr_ = vrmlp_server_for_host(cfg_.hotaddAgreed, cfg_.newAddr, cfg_.oldAddr);
        fallbackBe_ = (cfg_.hotaddAgreed && curAddr_ != cfg_.oldAddr) ? cfg_.oldAddr : 0;
        ready_ = true;  // 控制通道（ENet）不受這條 UDP 路徑影響，初始 LINK_READY 一定到得了
        serverAddr_ = curAddr_;
        nextPingMs_ = kPingEveryMs;

        for (uint64_t now = 0; now <= durationMs; now += kTickMs) {
            processEvents(now);
            pairFallbackService(now);
            if (now >= nextPingMs_) {
                nextPingMs_ += kPingEveryMs;
                if (ready_ && !pending_ && !vrmlp_fallback_active(&fb_)) {
                    pairAtMs_ = vrmlp_pair_timer_on_ping(pairAtMs_, ready_, lastPongMs_ != 0, now);
                    lastPingSentMs_ = now;
                    sendPing(now, curAddr_);
                }
            }
        }

        SimResult r;
        r.connected = ready_ && !pending_;
        r.havePong = lastPongMs_ != 0;
        r.curAddr = curAddr_;
        r.serverAddr = serverAddr_;
        r.lastPingSentMs = lastPingSentMs_;
        r.fallbackStartedMs = fallbackStartedMs_;
        r.fallbackDoneMs = fallbackDoneMs_;
        r.attempts = attempts_;
        r.serverRefuses = serverRefuses_;
        r.serverRebinds = serverRebinds_;
        r.clientRebinds = clientRebinds_;
        r.pongs = pongs_;
        r.launchTimes = launchTimes_;
        r.launchAddrs = launchAddrs_;
        return r;
    }

private:
    bool rollDrop(int pct)
    {
        if (pct <= 0) {
            return false;
        }
        if (pct >= 100) {
            return true;
        }
        rng_ = rng_ * 1664525u + 1013904223u;
        return ((rng_ >> 16) % 100u) < static_cast<uint32_t>(pct);
    }

    bool isNewAddr(uint32_t addr) const
    {
        return addr == cfg_.newAddr;
    }

    void sendPing(uint64_t now, uint32_t addr)
    {
        const bool isNew = isNewAddr(addr);
        if (rollDrop(isNew ? cfg_.upDropPctNew : cfg_.upDropPctOld)) {
            return;
        }
        const bool confirmed = ready_ && lastPongMs_ != 0 && now - lastPongMs_ < 1000;
        const uint64_t delay = isNew ? cfg_.upDelayNewMs : cfg_.upDelayOldMs;
        events_.push_back(Event{now + delay, true, addr, confirmed});
    }

    void processEvents(uint64_t now)
    {
        for (;;) {
            size_t best = events_.size();
            for (size_t i = 0; i < events_.size(); i++) {
                if (events_[i].atMs <= now && (best == events_.size() || events_[i].atMs < events_[best].atMs)) {
                    best = i;
                }
            }
            if (best == events_.size()) {
                break;
            }
            const Event ev = events_[best];
            events_.erase(events_.begin() + static_cast<long>(best));
            if (ev.upstream) {
                if (!serverExists_ || ev.addr != serverAddr_) {
                    continue;
                }
                // Sunshine vr_multilink.cpp on_video_rx：收到來源相符的 PING 就更新 last_ping_ns（CONFIRMED 另外更新
                // last_confirmed_ns），再回 PONG 給 client。
                serverLastPingNs_ = static_cast<int64_t>(ev.atMs) * 1000000LL;
                if (ev.confirmed) {
                    serverLastConfirmedNs_ = static_cast<int64_t>(ev.atMs) * 1000000LL;
                }
                const bool isNew = isNewAddr(ev.addr);
                if (rollDrop(isNew ? cfg_.downDropPctNew : cfg_.downDropPctOld)) {
                    continue;
                }
                const uint64_t delay = isNew ? cfg_.downDelayNewMs : cfg_.downDelayOldMs;
                events_.push_back(Event{ev.atMs + delay, false, ev.addr, ev.confirmed});
            }
            else {
                if (!ready_ || pending_ || curAddr_ != ev.addr) {
                    continue;
                }
                lastPongMs_ = ev.atMs;
                pongs_++;
            }
        }
    }

    void pairFallbackService(uint64_t now)
    {
        // 和 VrMultiLink.c 的 pairFallbackService 同一套順序（client 邏輯在 VrMultiLinkPair.h）。
        if (fb_.phase == VRMLP_FB_SILENCE && lastPongMs_ != 0) {
            vrmlp_fallback_clear(&fb_);
            return;
        }
        if (fb_.phase == VRMLP_FB_IDLE) {
            if (fallbackBe_ != 0 &&
                vrmlp_should_fallback(true, false, pending_, ready_, lastPongMs_ != 0, refused_, cfg_.hotaddAgreed, false,
                                      now, pairAtMs_, kPairFallbackMs)) {
                const uint32_t target = fallbackBe_;
                fallbackBe_ = 0;
                vrmlp_fallback_begin(&fb_, target, now, lastPingSentMs_);
                fallbackStartedMs_ = fallbackStartedMs_ != 0 ? fallbackStartedMs_ : now;
            }
        }
        if (fb_.phase == VRMLP_FB_IDLE) {
            return;
        }
        const uint32_t target = fb_.target;
        const VRMLP_FB_STEP step = vrmlp_fallback_step(&fb_, now, pending_, ready_);
        if (step == VRMLP_FB_STEP_LAUNCH) {
            launchFallback(now, target);
        }
    }

    void launchFallback(uint64_t now, uint32_t target)
    {
        // 熱插拔重綁：開新 socket、epoch +1、HELLO 走控制通道（一定到得了 server）。
        attempts_++;
        launchTimes_.push_back(now);
        launchAddrs_.push_back(target);
        epoch_ = static_cast<uint8_t>(epoch_ + 1);
        if (epoch_ == 0) {
            epoch_ = 1;
        }
        pending_ = true;
        ready_ = false;
        refused_ = false;

        // server 端 Sunshine/src/vr/vr_multilink.cpp on_hello：同 id、描述不同，檢查 hotadd_rebind_allowed。
        const bool allowed = cfg_.hotaddAgreed && serverExists_ &&
                             vr::multilink::hotadd_rebind_allowed(static_cast<int64_t>(now) * 1000000LL,
                                                                  serverLastConfirmedNs_, serverLastPingNs_);
        if (!allowed) {
            serverRefuses_++;
            // 控制通道送回路徑不變：LINK_READY REFUSED → client noteLinkRefused 收掉 pending；pairFallback 仍 ATTEMPT。
            pending_ = false;
            ready_ = false;
            refused_ = true;
            return;
        }
        // 允許重綁：server reset_link_sockets 換到舊配法位址、清掉 last_ping／last_confirmed，回 LINK_READY OK；
        // client 收到後 commit pending（hotaddCommitPending：ready=true、清 pairFallback、lastPongMs=0）。
        serverAddr_ = target;
        serverLastPingNs_ = 0;
        serverLastConfirmedNs_ = 0;
        serverRebinds_++;

        const bool wasFallback = vrmlp_fallback_active(&fb_);
        pending_ = false;
        ready_ = true;
        refused_ = false;
        curAddr_ = target;
        lastPongMs_ = 0;
        pairAtMs_ = 0;
        lastPingSentMs_ = 0;
        vrmlp_fallback_clear(&fb_);
        clientRebinds_++;
        if (wasFallback && fallbackDoneMs_ == 0) {
            fallbackDoneMs_ = now;
        }
    }

    NetCfg cfg_;
    uint32_t rng_;
    std::vector<Event> events_;
    uint32_t curAddr_ = 0;
    uint32_t fallbackBe_ = 0;
    uint32_t serverAddr_ = 0;
    bool serverExists_ = true;
    bool ready_ = false;
    bool pending_ = false;
    bool refused_ = false;
    uint64_t lastPongMs_ = 0;
    uint64_t pairAtMs_ = 0;
    uint64_t lastPingSentMs_ = 0;
    uint64_t nextPingMs_ = 0;
    VRMLP_FALLBACK fb_ {};
    uint8_t epoch_ = 0;
    int64_t serverLastPingNs_ = 0;
    int64_t serverLastConfirmedNs_ = 0;
    uint64_t fallbackStartedMs_ = 0;
    uint64_t fallbackDoneMs_ = 0;
    int attempts_ = 0;
    int serverRefuses_ = 0;
    int serverRebinds_ = 0;
    int clientRebinds_ = 0;
    int pongs_ = 0;
    std::vector<uint64_t> launchTimes_;
    std::vector<uint32_t> launchAddrs_;
};

void expectFallbackSucceeded(const char* name, const SimResult& r, uint32_t oldAddr)
{
    std::printf("  %-16s connected=%d pong=%d addr=%08x server=%08x attempts=%d refuses=%d fallback_ms=%llu\n", name,
                r.connected ? 1 : 0, r.havePong ? 1 : 0, r.curAddr, r.serverAddr, r.attempts, r.serverRefuses,
                (unsigned long long)r.fallbackDoneMs);
    CHECK(r.connected);
    CHECK(r.havePong);
    CHECK(r.curAddr == oldAddr);
    CHECK(r.serverAddr == oldAddr);
    CHECK(r.serverRebinds >= 1);
    CHECK(r.clientRebinds >= 1);
    CHECK(r.attempts >= 1);
}

void testOneWayBroken()
{
    // 主機收得到 PING（更新 last_ping_ns），PONG 回不到 client：舊版立刻改送 HELLO 會被主機的 2 s
    // 靜默門檻拒絕，而且 client 只試一次。現在要先停 PING、等門檻過再送，第一次就要成功。
    NetCfg cfg;
    cfg.upDropPctNew = 0;
    cfg.downDropPctNew = 100;
    const SimResult r = Sim(cfg).run(8000);
    expectFallbackSucceeded("one-way", r, cfg.oldAddr);
    CHECK(r.serverRefuses == 0);
    CHECK(r.attempts == 1);
    CHECK(r.fallbackDoneMs >= 4000 && r.fallbackDoneMs <= 4500);  // 1.5 s 判斷 + 2.5 s 靜默
    CHECK(r.lastPingSentMs == 0 || r.lastPingSentMs >= 4000);      // 成功後才在新路徑恢復送 PING
}

void testCompleteBroken()
{
    // 新位址雙向都不通：server 從沒收到這條的 PING（last_ping=0），但 client 不知道，一樣停 PING 等門檻；
    // 已設定過的 static 欄位不影響，主機允許重綁回舊配法。
    NetCfg cfg;
    cfg.upDropPctNew = 100;
    cfg.downDropPctNew = 100;
    const SimResult r = Sim(cfg).run(8000);
    expectFallbackSucceeded("complete", r, cfg.oldAddr);
    CHECK(r.serverRefuses == 0);
    CHECK(r.attempts == 1);
    CHECK(r.fallbackDoneMs >= 4000 && r.fallbackDoneMs <= 4500);
}

void testOccasionalLoss()
{
    // 封包偶爾掉：PONG 在 1.5 s 內有到就不退回；一直沒到才退回，停在舊配法後即使舊路徑也偶爾掉包也要恢復。
    int fallbackCases = 0;
    for (uint32_t seed = 1; seed <= 12; seed++) {
        NetCfg cfg;
        cfg.seed = seed;
        cfg.upDropPctNew = 55;
        cfg.downDropPctNew = 55;
        cfg.upDropPctOld = 20;
        cfg.downDropPctOld = 20;
        const SimResult r = Sim(cfg).run(15000);
        std::printf("  lossy seed=%-2u connected=%d pong=%d attempts=%d refuses=%d fallback_ms=%llu pongs=%d\n", seed,
                    r.connected ? 1 : 0, r.havePong ? 1 : 0, r.attempts, r.serverRefuses,
                    (unsigned long long)r.fallbackDoneMs, r.pongs);
        CHECK(r.connected);
        CHECK(r.havePong);
        CHECK(r.curAddr == r.serverAddr);
        CHECK(r.attempts <= static_cast<int>(VRMLP_FALLBACK_MAX_TRIES));
        if (r.attempts > 0) {
            fallbackCases++;
            CHECK(r.fallbackDoneMs != 0);
            CHECK(r.curAddr == cfg.oldAddr);
            CHECK(r.launchTimes.size() == static_cast<size_t>(r.attempts));
            for (size_t i = 1; i < r.launchTimes.size(); i++) {
                CHECK(r.launchTimes[i] > r.launchTimes[i - 1]);
            }
        }
    }
    CHECK(fallbackCases > 0);
}

void testOldHost()
{
    // 舊主機（沒熱插拔、或沒宣告可重綁）：client 用 vrmlp_server_for_host 直接配舊規則的路徑，不進退回流程，
    // 新位址完全不通也不影響。
    NetCfg cfg;
    cfg.hotaddAgreed = false;
    cfg.upDropPctNew = 100;
    cfg.downDropPctNew = 100;
    const SimResult r = Sim(cfg).run(4000);
    std::printf("  %-16s connected=%d pong=%d addr=%08x attempts=%d rebinds=%d\n", "old-host", r.connected ? 1 : 0,
                r.havePong ? 1 : 0, r.curAddr, r.attempts, r.serverRebinds);
    CHECK(r.connected);
    CHECK(r.havePong);
    CHECK(r.curAddr == cfg.oldAddr);
    CHECK(r.serverAddr == cfg.oldAddr);
    CHECK(r.attempts == 0);
    CHECK(r.serverRebinds == 0);
    CHECK(r.clientRebinds == 0);
}

void testRefusalThenRetry()
{
    // 上游延遲 900 ms：最後一個舊 PING 比 client 認為的晚到主機，第一次退回 HELLO 正好落在主機 2 s
    // 門檻內被拒；client 要在 2 s 後（間隔遞增）重試才成功。
    NetCfg cfg;
    cfg.upDelayNewMs = 900;
    cfg.downDropPctNew = 100;
    const SimResult r = Sim(cfg).run(10000);
    expectFallbackSucceeded("retry-after-refusal", r, cfg.oldAddr);
    CHECK(r.serverRefuses == 1);
    CHECK(r.attempts == 2);
    CHECK(r.fallbackDoneMs >= 6000 && r.fallbackDoneMs <= 6500);
    CHECK(r.launchTimes.size() == 2);
    if (r.launchTimes.size() == 2) {
        // 被拒絕在下一個 ping 迴圈才排重試，實際間隔是 2 s 加最多一個 tick。
        CHECK(r.launchTimes[1] - r.launchTimes[0] >= VRMLP_FALLBACK_RETRY_BASE_MS);
        CHECK(r.launchTimes[1] - r.launchTimes[0] <= VRMLP_FALLBACK_RETRY_BASE_MS + 250);
    }
}

}  // namespace

int main()
{
    testOneWayBroken();
    testCompleteBroken();
    testOccasionalLoss();
    testOldHost();
    testRefusalThenRetry();
    if (g_fail != 0) {
        std::printf("%d/%d checks failed\n", g_fail, g_checks);
        return 1;
    }
    std::printf("%d checks passed (vr_link_pair_sim)\n", g_checks);
    return 0;
}
