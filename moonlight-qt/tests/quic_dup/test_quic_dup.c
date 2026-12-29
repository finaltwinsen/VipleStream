// §Q-DUP 純函式測試：lag 量測、等待時間、格數／FEC 群組大小、複本判斷。
// 劇本數字對應及格條件：60 fps／10～20 Mbps，快路 RTT 15 ms、慢路 RTT 100 ms，
// 快路全斷／快路變成 200 ms／快路掉 5%／seq 繞回。等待只在「有缺口」時套用，
// 乾淨依序到達不經等待（見 QuicTransport.c 的 timeout 檢查只在缺口存在時跑）。
#include "../../moonlight-common-c/moonlight-common-c/src/QuicDup.h"

#include <stdbool.h>
#include <stdio.h>

static int g_fail, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL line %d  %s\n", __LINE__, #cond); } } while (0)

#define T0 1000000000ULL // 任意非零起點（µs）

static QUIC_DUP_TRACKER g_trk;

static void reset(void)
{
    quicDupTrackerInit(&g_trk);
}

// 乾淨：單一路徑依序首到，沒有複本、沒有 lag 樣本；等待退回下限（不增加延遲）。
static void test_clean(void)
{
    reset();
    for (int i = 0; i < 200; i++) {
        uint32_t lag = 123;
        CHECK(quicDupTrackerObserve(&g_trk, QUIC_DUP_FLOW_VIDEO, (uint16_t)i, 0,
                                    T0 + (uint64_t)i * 500, 1, &lag) == 0);
        CHECK(lag == 0);
    }
    CHECK(g_trk.dupCount == 0);
    CHECK(g_trk.firstByPath[0] == 200);
    uint32_t p95 = 999;
    CHECK(quicDupLagP95(&g_trk, T0 + 200000, &p95) == 0);
    // 還沒量到 lag 時用整個 RTT 差；差很小（區網乾淨）就是下限 10 ms，不往上加
    CHECK(quicDupWaitUs(0, 0, 2000) == QUIC_DUP_WAIT_MIN_US);
    CHECK(quicDupWaitUs(0, 0, 0) == QUIC_DUP_WAIT_MIN_US);
    // 格數：乾淨單路仍是 256；dup 模式只放大影像 flow
    CHECK(quicDupJitterSlotCount(0, 1) == 256);
    CHECK(quicDupJitterSlotCount(1, 1) == 1024);
    CHECK(quicDupJitterSlotCount(1, 0) == 256);
    CHECK(quicDupJitterSlotCount(0, 0) == 256);
}

// 快路（path 0）全斷 3 秒：斷之前量到的 lag 撐起等待；慢路（path 1）首到照常記帳。
// 斷後超過 track 有效窗才不會把新封包誤判複本（窗 2 秒由 tracker 保證）。
static void test_fast_path_breaks(void)
{
    reset();
    // 兩路都在：每包 path0 先到、path1 晚 85 ms 到（RTT 15 vs 100 的時間差量級）
    for (int i = 0; i < 100; i++) {
        uint64_t t = T0 + (uint64_t)i * 500;
        CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 0, t, 1, NULL) == 0);
        uint32_t lag = 0;
        CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t + 85000, 1, &lag) == 1);
        CHECK(lag == 85000);
    }
    CHECK(g_trk.dupCount == 100);
    uint32_t p95 = 0;
    CHECK(quicDupLagP95(&g_trk, T0 + 100000, &p95) == 1 && p95 == 85000);
    CHECK(quicDupWaitUs(1, p95, 85000) == 90000); // p95 + 5 ms，在 10～250 ms 夾限內
    // 快路全斷：之後只有 path1 首到，不應再有複本誤判，也未被當「同路徑重複」
    for (int i = 100; i < 200; i++) {
        uint64_t t = T0 + 3000000ULL + (uint64_t)(i - 100) * 500;
        CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t, 1, NULL) == 0);
    }
    CHECK(g_trk.dupCount == 100);
    CHECK(g_trk.firstByPath[1] == 100);
}

// 快路變慢（RTT 200 ms）：先到換成慢路 path1，path0 的複本晚 100 ms。
// p95 反映新 lag，等待跟著變 105 ms；舊樣本掉出 3 秒窗後退出 p95。
static void test_fast_path_slows(void)
{
    reset();
    for (int i = 0; i < 100; i++) {
        uint64_t t = T0 + (uint64_t)i * 500;
        CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t, 1, NULL) == 0);
        CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 0, t + 100000, 1, NULL) == 1);
    }
    uint32_t p95 = 0;
    CHECK(quicDupLagP95(&g_trk, T0 + 150000, &p95) == 1 && p95 == 100000);
    CHECK(quicDupWaitUs(1, p95, 100000) == 105000);
    // 3 秒窗外舊樣本全過期 → 沒有可用 p95，退回 RTT 差路徑
    CHECK(quicDupLagP95(&g_trk, T0 + 150000 + QUIC_DUP_LAG_WINDOW_US + 1, &p95) == 0);
    CHECK(quicDupWaitUs(0, 0, 85000) == 85000); // 還沒量到時用整個 RTT 差
    CHECK(quicDupWaitUs(0, 0, 0) == QUIC_DUP_WAIT_MIN_US);
}

// 快路掉 5%：被掉的那 5% 只有慢路首到（記成 path1 首到、供缺口補上），其餘 95% 兩路都有、第二份是複本。
static void test_fast_path_drops_5pct(void)
{
    reset();
    int dropped = 0;
    for (int i = 0; i < 200; i++) {
        uint64_t t = T0 + (uint64_t)i * 500;
        bool fastLost = (i % 20 == 0); // 每 20 包第 1 包在快路遺失
        if (fastLost) {
            dropped++;
            CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t + 85000, 1, NULL) == 0);
        } else {
            CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 0, t, 1, NULL) == 0);
            CHECK(quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t + 85000, 1, NULL) == 1);
        }
    }
    CHECK(dropped == 10);
    CHECK(g_trk.firstByPath[0] == 190);
    CHECK(g_trk.firstByPath[1] == 10);
    CHECK(g_trk.dupCount == 190);
}

// seq 繞回：65535 → 0 的交界不誤判；繞回後同號碼但早已出窗的舊紀錄不再當複本。
static void test_seq_wrap(void)
{
    reset();
    uint16_t seqs[] = {65534, 65535, 0, 1, 2};
    for (int i = 0; i < 5; i++) {
        CHECK(quicDupTrackerObserve(&g_trk, 1, seqs[i], 0, T0 + (uint64_t)i * 500, 1, NULL) == 0);
    }
    // 繞回前後同窗內的第二份仍判複本
    CHECK(quicDupTrackerObserve(&g_trk, 1, 0, 1, T0 + 90000, 1, NULL) == 1);
    CHECK(quicDupTrackerObserve(&g_trk, 1, 65535, 1, T0 + 90000, 1, NULL) == 1);
    // 同一路徑第三次帶同一 seq：仍複本且不重複量 lag
    uint32_t lag = 777;
    uint64_t dupBefore = g_trk.lagSampleCount;
    CHECK(quicDupTrackerObserve(&g_trk, 1, 0, 1, T0 + 95000, 1, &lag) == 1);
    CHECK(lag == 0);
    CHECK(g_trk.lagSampleCount == dupBefore);
    // 出窗之後（隔超過 track 有效窗），同號碼再到是新一圈的首到，不是複本
    uint64_t t2 = T0 + QUIC_DUP_TRACK_WINDOW_US + 100000;
    CHECK(quicDupTrackerObserve(&g_trk, 1, 0, 0, t2, 1, NULL) == 0);
    // 不同 flow 的同 seq 不互相干擾（音訊序號空間獨立）
    CHECK(quicDupTrackerObserve(&g_trk, 2, 0, 0, t2, 1, NULL) == 0);
    CHECK(quicDupTrackerObserve(&g_trk, 2, 0, 1, t2 + 85000, 0, NULL) == 1);
}

// 等待夾限：lag 再大也只等到 250 ms；p95 以窗內樣本計，舊樣本不拉高。
static void test_wait_clamps(void)
{
    CHECK(quicDupWaitUs(1, 0, 999999) == QUIC_DUP_WAIT_MIN_US + QUIC_DUP_WAIT_MARGIN_US - 5000);
    CHECK(quicDupWaitUs(1, 300000, 0) == QUIC_DUP_WAIT_MIN_US);
    CHECK(quicDupWaitUs(1, QUIC_DUP_WAIT_CAP_US, 0) == QUIC_DUP_WAIT_MIN_US);
    CHECK(quicDupWaitUs(0, 0, 400000) == QUIC_DUP_WAIT_MIN_US);
    CHECK(quicDupWaitUs(1, 85000, 0) == 90000);
    // p95：100 筆 10 ms + 5 筆 200 ms（5% 異常大 lag）→ p95 仍是 10 ms，不被異常拖高
    reset();
    for (int i = 0; i < 105; i++) {
        uint64_t t = T0 + (uint64_t)i * 500;
        uint32_t lagMs = (i >= 100) ? 200000 : 10000;
        quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 0, t, 1, NULL);
        quicDupTrackerObserve(&g_trk, 1, (uint16_t)i, 1, t + lagMs, 1, NULL);
    }
    uint32_t p95 = 0;
    CHECK(quicDupLagP95(&g_trk, T0 + 210000, &p95) == 1 && p95 == 10000);
}

// FEC 群組數：非 dup 恆 32；dup 跟等待時間成比例往上翻倍，最多 256。
static void test_fec_group_count(void)
{
    CHECK(quicDupFecGroupCount(0, 10000) == 32);
    CHECK(quicDupFecGroupCount(0, 250000) == 32);
    CHECK(quicDupFecGroupCount(1, 10000) == 32);
    CHECK(quicDupFecGroupCount(1, 40000) == 32);
    CHECK(quicDupFecGroupCount(1, 90000) == 128);
    CHECK(quicDupFecGroupCount(1, 250000) == 256);
    CHECK(quicDupFecGroupCount(1, 0) == 32);
}

// §CELL-CAP：上限判斷（純函式）。劇本：500 MB 上限、Wi-Fi＋行動網路、整場只有行動網路三種。
static void test_cell_cap(void)
{
    const uint64_t cap500 = 500000000ULL;
    // 沒設上限（0）永遠不動作
    CHECK(quicCellCapAction(900000000ULL, 0, 0, 1) == QUIC_CELL_CAP_ACTION_NONE);
    // 未達上限不動作（499 MB、500 MB 差一點也算未達）
    CHECK(quicCellCapAction(0, cap500, 0, 1) == QUIC_CELL_CAP_ACTION_NONE);
    CHECK(quicCellCapAction(cap500 - 1, cap500, 0, 1) == QUIC_CELL_CAP_ACTION_NONE);
    CHECK(quicCellCapAction(cap500 - 1, cap500, 1, 1) == QUIC_CELL_CAP_ACTION_NONE);
    // 達上限且有別條活著 → 關掉（剛好等於也算）
    CHECK(quicCellCapAction(cap500, cap500, 0, 1) == QUIC_CELL_CAP_ACTION_CLOSE);
    CHECK(quicCellCapAction(cap500 + 12345, cap500, 0, 1) == QUIC_CELL_CAP_ACTION_CLOSE);
    // 達上限但只剩這條活著 → 只提示（不可關，串流會斷）
    CHECK(quicCellCapAction(cap500, cap500, 1, 1) == QUIC_CELL_CAP_ACTION_NOTIFY_ONLY);
    CHECK(quicCellCapAction(UINT64_MAX, cap500, 1, 1) == QUIC_CELL_CAP_ACTION_NOTIFY_ONLY);
    // 整場本來就只有行動網路（使用者關 Wi-Fi）→ 不套用上限，量再多也不關不提示
    CHECK(quicCellCapAction(cap500 * 4, cap500, 0, 0) == QUIC_CELL_CAP_ACTION_NONE);
    CHECK(quicCellCapAction(cap500 * 4, cap500, 1, 0) == QUIC_CELL_CAP_ACTION_NONE);
    // 200 MB／1 GB 上限同口徑
    CHECK(quicCellCapAction(200000000ULL, 200000000ULL, 0, 1) == QUIC_CELL_CAP_ACTION_CLOSE);
    CHECK(quicCellCapAction(999999999ULL, 1000000000ULL, 0, 1) == QUIC_CELL_CAP_ACTION_NONE);
}

// §Q-DUP-CUT：靜默門檻 max(3×RTT, 60ms) 與「還算不算在送」。
// 劇本：主路 RTT 4ms 斷掉、慢路 RTT 34ms 還在收（聲音每約 20ms 一包）——主路靜默 70ms 後
// 就不該再把它算進雙路 lag 等待；RTT 200ms 的正常路徑封包間隔遠小於 600ms 門檻，不誤判。
static void test_dup_cut(void)
{
    CHECK(quicDupCutThresholdUs(0) == 60000u);
    CHECK(quicDupCutThresholdUs(4000) == 60000u);    // RTT 4ms：取下限
    CHECK(quicDupCutThresholdUs(20000) == 60000u);   // 剛好下限
    CHECK(quicDupCutThresholdUs(21000) == 63000u);
    CHECK(quicDupCutThresholdUs(200000) == 600000u); // RTT 200ms
    CHECK(quicDupCutThresholdUs(0xffffffffu) == 0xffffffffu); // 溢位飽和

    const uint64_t t0 = T0;
    // 主路 RTT 4ms：靜默 59ms 還在送（複本可能只是晚到），60ms 整不算在送（邊界）
    CHECK(quicDupPathStillSending(t0 + 59999, t0, 4000) == 1);
    CHECK(quicDupPathStillSending(t0 + 60000, t0, 4000) == 0);
    CHECK(quicDupPathStillSending(t0 + 70000, t0, 4000) == 0);
    // 慢路 RTT 34ms 還在收：門檻 102ms，聲音間隔約 20ms 遠小於門檻
    CHECK(quicDupPathStillSending(t0 + 20000, t0, 34000) == 1);
    CHECK(quicDupPathStillSending(t0 + 101999, t0, 34000) == 1);
    CHECK(quicDupPathStillSending(t0 + 102000, t0, 34000) == 0);
    // RTT 200ms 正常：600ms 門檻內都算在送
    CHECK(quicDupPathStillSending(t0 + 599999, t0, 200000) == 1);
    CHECK(quicDupPathStillSending(t0 + 600000, t0, 200000) == 0);
    // 從沒收過／時鐘倒退不算在送
    CHECK(quicDupPathStillSending(t0 + 1000, 0, 4000) == 0);
    CHECK(quicDupPathStillSending(t0, t0 + 1000, 4000) == 0);
}

int main(void)
{
    test_clean();
    test_fast_path_breaks();
    test_fast_path_slows();
    test_fast_path_drops_5pct();
    test_seq_wrap();
    test_wait_clamps();
    test_fec_group_count();
    test_cell_cap();
    test_dup_cut();

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
