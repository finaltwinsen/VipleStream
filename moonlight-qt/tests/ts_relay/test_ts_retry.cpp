// §TS-RELAY 的判斷邏輯測試：打洞的重試排程、host 端點的頻率閘門、開場檢查要顯示哪一種畫面。
//
// 只用標準函式庫，時間全部是測試給的假時鐘。受測的標頭由編譯命令的 -DTS_RETRY_HEADER 指定
// （client 的 app/backend/tailscaleretry.h 與 host 的 Sunshine/src/tailscale_retry.h 內容相同，兩份都跑；
// 建置方式見同目錄的 run_tests.sh）。

#ifndef TS_RETRY_HEADER
#define TS_RETRY_HEADER "../../app/backend/tailscaleretry.h"
#endif
#include TS_RETRY_HEADER

#include <cstdio>
#include <vector>

using namespace ts_retry;

namespace {

int g_Checks = 0;
int g_Failures = 0;
const char* g_Case = "";

void check(bool ok, const char* expr, int line)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        printf("FAIL %s (line %d): %s\n", g_Case, line, expr);
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void testIntervals()
{
    g_Case = "interval_ms";
    CHECK(interval_ms(0) == 3000);
    CHECK(interval_ms(29999) == 3000);
    CHECK(interval_ms(30000) == 10000);
    CHECK(interval_ms(299999) == 10000);
    CHECK(interval_ms(300000) == 60000);
    CHECK(interval_ms(3600000) == 60000);
}

// 照輪詢迴圈的用法跑：每次在 next_delay_ms 之後醒來、讀到中繼就問 relay_seen
std::vector<int64_t> simulate(int64_t untilMs, int64_t roundCostMs)
{
    std::vector<int64_t> rounds;
    Schedule s;
    int64_t now = 1000;   // 起點不是 0：排程不可以依賴絕對時間
    const int64_t t0 = now;
    while (now - t0 <= untilMs) {
        if (s.relay_seen(now)) {
            rounds.push_back(now - t0);
            now += roundCostMs;   // restun＋ping 花掉的時間
        }
        const int64_t next = s.next_delay_ms(now);
        now += next > 500 ? next : 500;   // 兩次讀狀態之間至少 500 ms（host 的 k_min_wait）
    }
    return rounds;
}

void testSchedule()
{
    g_Case = "schedule: first round at once, then 3 s / 10 s / 60 s";
    Schedule s;
    CHECK(!s.active());
    CHECK(s.next_delay_ms(0) == -1);
    CHECK(s.relay_seen(5000));              // 第一次看到中繼的那一輪就打
    CHECK(s.active());
    CHECK(s.attempts() == 1);
    CHECK(!s.relay_seen(5100));
    CHECK(!s.relay_seen(7000));
    CHECK(s.next_delay_ms(7000) == 1000);
    CHECK(s.relay_seen(7800));              // 差 200 ms 以內算到期（輪詢醒來的時刻不準）
    CHECK(s.attempts() == 2);
    CHECK(s.elapsed_ms(7800) == 2800);

    // 回到直連：歸零，下一次中繼又是立刻打
    s.reset();
    CHECK(!s.active());
    CHECK(s.attempts() == 0);
    CHECK(s.relay_seen(9000));
    CHECK(s.attempts() == 1);

    g_Case = "schedule: 0.4 s rounds over 6 minutes";
    const std::vector<int64_t> r = simulate(360000, 400);
    int fast = 0, steady = 0, slow = 0;
    for (size_t i = 0; i < r.size(); i++) {
        if (r[i] < 30000) {
            fast++;
        }
        else if (r[i] < 300000) {
            steady++;
        }
        else {
            slow++;
        }
        if (i > 0) {
            const int64_t gap = r[i] - r[i - 1];
            // 間隔不可以比規則短（留 250 ms 的容許），也不可以拖到下一級以上
            CHECK(gap >= interval_ms(r[i - 1]) - kSlackMs);
            CHECK(gap <= 60000 + 1000);
        }
    }
    printf("    rounds in 6 min: %d fast, %d steady, %d slow\n", fast, steady, slow);
    CHECK(r[0] == 0);
    CHECK(fast >= 9 && fast <= 11);         // 前 30 秒每 3 秒
    CHECK(steady >= 25 && steady <= 28);    // 之後 4.5 分鐘每 10 秒
    CHECK(slow >= 1 && slow <= 2);          // 5 分鐘後每 60 秒

    g_Case = "schedule: a slow round (9 s ping) does not make the rounds overlap or stall";
    const std::vector<int64_t> r2 = simulate(60000, 9000);
    for (size_t i = 1; i < r2.size(); i++) {
        CHECK(r2[i] - r2[i - 1] >= 9000);
        CHECK(r2[i] - r2[i - 1] <= 10500);
    }
    CHECK(r2.size() >= 6);
}

void testRateGate()
{
    g_Case = "rate gate";
    RateGate g(2000);
    CHECK(g.allow(100000));
    CHECK(!g.allow(100001));
    CHECK(!g.allow(101999));
    CHECK(g.allow(102000));
    CHECK(!g.allow(103000));
    CHECK(g.denied() == 3);
    // 連續 100 個請求、每 100 ms 一個（10 秒）：放行的不超過 5 個
    RateGate flood(2000);
    int allowed = 0;
    for (int i = 0; i < 100; i++) {
        if (flood.allow(500000 + i * 100)) {
            allowed++;
        }
    }
    CHECK(allowed == 5);
}

void testPreflightPunch()
{
    g_Case = "preflight: not started";
    PreflightPunch p;
    CHECK(p.view(0) == View::None);
    CHECK(!p.on_path(0, Path::Relay));
    CHECK(!p.host_punch_due(0));
    CHECK(p.view(0) == View::None);

    g_Case = "preflight: relay -> punching -> direct";
    p.begin(1000);
    CHECK(p.started());
    CHECK(p.view(1000) == View::None);              // 還沒讀到狀態
    CHECK(!p.host_punch_due(1000));
    CHECK(!p.on_path(1250, Path::Relay));
    CHECK(p.view(1250) == View::Punching);
    CHECK(p.host_punch_due(1250));                  // 一看到中繼就請 host 也打
    CHECK(!p.host_punch_due(1500));
    CHECK(!p.host_punch_due(3900));
    CHECK(p.host_punch_due(4250));                  // 3 秒後再一次
    CHECK(p.host_requests() == 2);
    CHECK(!p.recovered());
    CHECK(p.on_path(5000, Path::Direct));           // 剛回到直連：呼叫端馬上重量
    CHECK(p.recovered());
    CHECK(p.view(5000) == View::Direct);
    CHECK(!p.on_path(5250, Path::Direct));          // 只報一次
    CHECK(!p.host_punch_due(9000));                 // 直連了就不再請 host 打

    g_Case = "preflight: still relay after 25 s -> choices; keeps asking the host";
    p.begin(0);
    p.on_path(100, Path::Relay);
    int asked = 0;
    for (int64_t t = 100; t <= 60000; t += 250) {
        p.on_path(t, Path::Relay);
        if (p.host_punch_due(t)) {
            asked++;
        }
        if (t < 100 + kPunchShowMs) {
            CHECK(p.view(t) == View::Punching);
        }
        else {
            CHECK(p.view(t) == View::Relay);
        }
    }
    printf("    host asked %d times in 60 s\n", asked);
    CHECK(asked >= 12 && asked <= 14);              // 30 秒內每 3 秒、之後每 10 秒
    // 之後才打通：一樣報 recovered
    CHECK(p.on_path(61000, Path::Direct));
    CHECK(p.view(61000) == View::Direct);

    g_Case = "preflight: a poll that cannot read the state in between";
    p.begin(0);
    p.on_path(0, Path::Relay);
    CHECK(!p.on_path(250, Path::Unknown));
    CHECK(p.view(250) == View::None);
    CHECK(!p.host_punch_due(250));
    CHECK(p.on_path(500, Path::Direct));            // 中間夾著 Unknown 也算回到直連
    CHECK(p.recovered());

    g_Case = "preflight: direct from the first read (slow for another reason)";
    p.begin(0);
    CHECK(!p.on_path(100, Path::Direct));           // 沒在中繼上過：不是「恢復」，照連續三次的規則
    CHECK(!p.recovered());
    CHECK(p.view(100) == View::Direct);

    g_Case = "preflight: relay again after direct does not restart the punching window";
    p.begin(0);
    p.on_path(0, Path::Relay);
    p.on_path(2000, Path::Direct);
    CHECK(!p.on_path(30000, Path::Relay));
    CHECK(p.view(30000) == View::Relay);            // 第一次看到中繼已經超過 25 秒：直接給選項
    CHECK(p.host_punch_due(30000));                 // host 那邊照樣再請一次

    g_Case = "preflight: end";
    p.end();
    CHECK(!p.started());
    CHECK(p.view(40000) == View::None);
}

}  // namespace

int main()
{
    testIntervals();
    testSchedule();
    testRateGate();
    testPreflightPunch();
    printf("ts_relay retry logic: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
