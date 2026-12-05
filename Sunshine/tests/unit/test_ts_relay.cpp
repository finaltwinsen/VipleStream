/**
 * @file tests/unit/test_ts_relay.cpp
 * @brief §TS-RELAY：Tailscale 中繼期間的打洞排程（tailscale_retry.h）與碼率規則（tailscale_relay_rate.h）。
 *        兩個都是純計算；時間是測試給的假時鐘。
 */
#include "../tests_common.h"

#include <src/tailscale_relay_rate.h>
#include <src/tailscale_retry.h>

namespace {
  using ts_relay_rate::action_e;

  TEST(TsRelayRetry, FirstRoundAtOnceThenByInterval) {
    ts_retry::Schedule s;
    EXPECT_EQ(s.next_delay_ms(0), -1);
    EXPECT_TRUE(s.relay_seen(10000));
    EXPECT_FALSE(s.relay_seen(11000));
    EXPECT_EQ(s.next_delay_ms(11000), 2000);
    EXPECT_TRUE(s.relay_seen(13000));
    EXPECT_EQ(s.attempts(), 2);
    // 30 秒之後改成每 10 秒、5 分鐘之後每 60 秒
    EXPECT_EQ(ts_retry::interval_ms(29999), 3000);
    EXPECT_EQ(ts_retry::interval_ms(30000), 10000);
    EXPECT_EQ(ts_retry::interval_ms(300000), 60000);
    s.reset();
    EXPECT_FALSE(s.active());
    EXPECT_TRUE(s.relay_seen(20000));
    EXPECT_EQ(s.attempts(), 1);
  }

  TEST(TsRelayRetry, RoundsOverTenMinutesAreBounded) {
    // 每 500 ms 讀一次狀態、一直是中繼：10 分鐘內打洞的輪數有上限（不會洗 log、不會一直叫 tailscaled）
    ts_retry::Schedule s;
    int rounds = 0;
    for (std::int64_t t = 0; t <= 600000; t += 500) {
      if (s.relay_seen(t)) {
        ++rounds;
      }
    }
    EXPECT_GE(rounds, 10 + 27 + 4);
    EXPECT_LE(rounds, 10 + 28 + 6);
  }

  TEST(TsRelayRetry, PunchEndpointRateGate) {
    // /viple/tspunch：兩輪之間至少 2 秒。每 100 ms 一個請求打 10 秒，放行的只有 5 個
    ts_retry::RateGate gate {2000};
    int allowed = 0;
    for (int i = 0; i < 100; ++i) {
      if (gate.allow(1000000 + i * 100)) {
        ++allowed;
      }
    }
    EXPECT_EQ(allowed, 5);
    EXPECT_EQ(gate.denied(), 95);
  }

  TEST(TsRelayRate, StartBitrate) {
    // VR：2500，夾在 [下限, 設定值]
    EXPECT_EQ(ts_relay_rate::start_kbps(true, 150000, 2000), 2500);
    EXPECT_EQ(ts_relay_rate::start_kbps(true, 150000, 4000), 4000);  // 下限比 2500 高：用下限
    EXPECT_EQ(ts_relay_rate::start_kbps(true, 1800, 1800), 1800);  // 設定值比 2500 低：不可以超過設定值
    // 平面：2000，不低於既有 ABR 的下限（1500 或上限的 8%）
    EXPECT_EQ(ts_relay_rate::start_kbps(false, 20000, 1600), 2000);
    EXPECT_EQ(ts_relay_rate::start_kbps(false, 50000, 4000), 4000);
    EXPECT_EQ(ts_relay_rate::start_kbps(false, 1200, 1200), 1200);
    EXPECT_EQ(ts_relay_rate::start_kbps(false, 0, 0), 0);
    EXPECT_EQ(ts_relay_rate::start_kbps(true, 3000, 9000), 3000);  // 下限不合理（比設定值高）也不會超過設定值
  }

  TEST(TsRelayRate, CapOnlyForVrOnRelay) {
    EXPECT_EQ(ts_relay_rate::cap_kbps(true, true, 150000, 2000), 5000);
    EXPECT_EQ(ts_relay_rate::cap_kbps(true, false, 150000, 2000), 150000);  // 直連：不壓
    EXPECT_EQ(ts_relay_rate::cap_kbps(false, true, 20000, 1600), 20000);  // 平面：不另設上限
    EXPECT_EQ(ts_relay_rate::cap_kbps(true, true, 3000, 2000), 3000);  // 本來就比上限低
    EXPECT_EQ(ts_relay_rate::cap_kbps(true, true, 150000, 8000), 8000);  // 上限不可低過下限
    EXPECT_EQ(ts_relay_rate::cap_kbps(true, true, 0, 0), 0);
  }

  TEST(TsRelayRate, WatcherSeesRelayThenDirect_AutoBitrate) {
    ts_relay_rate::tracker_t t;
    t.begin(7, 3);
    // 監看還沒讀到狀態
    EXPECT_EQ(t.step(7, 3, false, false, true, 0), action_e::none);
    // 第一次讀到就在中繼：壓低一次
    EXPECT_EQ(t.step(8, 3, true, false, true, 0), action_e::lower);
    t.lowered(20000, true, 0);
    EXPECT_EQ(t.held_from_kbps, 0);  // 開著自動碼率：回升交給 ABR，不記
    EXPECT_EQ(t.step(8, 3, true, false, true, 0), action_e::none);  // 同一段中繼不重複壓
    // 轉直連：ABR 自己回升
    EXPECT_EQ(t.step(8, 4, false, true, true, 0), action_e::none);
    // 又掉到中繼：再壓一次
    EXPECT_EQ(t.step(9, 4, true, false, true, 0), action_e::lower);
  }

  TEST(TsRelayRate, FixedBitrateIsRestoredOnDirect) {
    ts_relay_rate::tracker_t t;
    t.begin(0, 0);
    EXPECT_EQ(t.step(1, 0, true, false, false, 0), action_e::lower);
    t.lowered(30000, false, 0);
    EXPECT_EQ(t.held_from_kbps, 30000);
    EXPECT_EQ(t.step(1, 0, true, false, false, 0), action_e::none);
    EXPECT_EQ(t.step(1, 1, false, true, false, 0), action_e::restore);
    EXPECT_EQ(t.held_from_kbps, 30000);
    t.restored();
    EXPECT_EQ(t.step(1, 1, false, true, false, 0), action_e::none);
    // 直連 -> 中繼 -> 直連 再一輪；中途第二次壓低不可以把「壓之前的值」蓋成已經壓低的值
    EXPECT_EQ(t.step(2, 1, true, false, false, 0), action_e::lower);
    t.lowered(30000, false, 0);
    t.lowered(2000, false, 0);
    EXPECT_EQ(t.held_from_kbps, 30000);
    EXPECT_EQ(t.step(2, 2, false, true, false, 0), action_e::restore);
  }

  TEST(TsRelayRate, LoweredAtOpenByHint) {
    // 開場憑開場檢查剛看到的狀態壓低；監看確認是中繼 -> 維持（自動碼率開著就不必還原）
    ts_relay_rate::tracker_t t;
    t.begin(4, 2);
    t.lowered_at_open(20000, 0);
    EXPECT_EQ(t.step(4, 2, false, false, true, 0), action_e::none);  // 監看還沒讀到
    EXPECT_EQ(t.step(5, 2, true, false, true, 0), action_e::lower);  // 呼叫端發現已經在低碼率，不動
    EXPECT_EQ(t.held_from_kbps, 0);
    EXPECT_FALSE(t.held_at_open);

    // 監看第一次讀到的是直連（打洞在開場前一刻成功了）-> 把起始碼率還回去
    ts_relay_rate::tracker_t u;
    u.begin(4, 2);
    u.lowered_at_open(20000, 0);
    EXPECT_EQ(u.step(4, 2, false, false, true, 0), action_e::none);
    EXPECT_EQ(u.step(4, 2, false, true, true, 0), action_e::restore);
    EXPECT_EQ(u.held_from_kbps, 20000);
    u.restored();
    EXPECT_EQ(u.step(4, 2, false, true, true, 0), action_e::none);

    // 沒開自動碼率、開場確認是中繼：留著，之後轉直連時還原
    ts_relay_rate::tracker_t v;
    v.begin(0, 0);
    v.lowered_at_open(40000, 0);
    EXPECT_EQ(v.step(1, 0, true, false, false, 0), action_e::lower);
    EXPECT_EQ(v.held_from_kbps, 40000);
    EXPECT_EQ(v.step(1, 1, false, true, false, 0), action_e::restore);
  }

  TEST(TsRelayRate, FixedBitrateHoldExpires) {
    // 沒開自動碼率、一直打不回直連：壓 k_fixed_hold_ms 之後還原成使用者要的碼率，之後同一段中繼不再壓
    const long long hold = ts_relay_rate::k_fixed_hold_ms;
    ts_relay_rate::tracker_t t;
    t.begin(0, 0);
    EXPECT_EQ(t.step(1, 0, true, false, false, 1000), action_e::lower);
    t.lowered(30000, false, 1000);
    EXPECT_EQ(t.step(1, 0, true, false, false, 1000 + hold - 1), action_e::none);
    EXPECT_EQ(t.step(1, 0, true, false, false, 1000 + hold), action_e::expire);
    EXPECT_EQ(t.held_from_kbps, 30000);
    t.restored();
    EXPECT_EQ(t.step(1, 0, true, false, false, 1000 + hold + 500), action_e::none);
    EXPECT_EQ(t.step(1, 0, true, false, false, 1000 + 10 * hold), action_e::none);
    // 之後回直連：沒有東西要還原
    EXPECT_EQ(t.step(1, 1, false, true, false, 1000 + 11 * hold), action_e::none);
    // 再掉進中繼：重新壓、重新計時
    EXPECT_EQ(t.step(2, 1, true, false, false, 1000 + 12 * hold), action_e::lower);
    t.lowered(30000, false, 1000 + 12 * hold);
    EXPECT_EQ(t.step(2, 1, true, false, false, 1000 + 12 * hold + 100), action_e::none);
    EXPECT_EQ(t.step(2, 1, true, false, false, 1000 + 13 * hold), action_e::expire);

    // 開著自動碼率：不記、也不會到期（回升交給 ABR）
    ts_relay_rate::tracker_t a;
    a.begin(0, 0);
    EXPECT_EQ(a.step(1, 0, true, false, true, 0), action_e::lower);
    a.lowered(30000, true, 0);
    EXPECT_EQ(a.step(1, 0, true, false, true, 100 * hold), action_e::none);

    // 開場憑提示壓的、監看一直讀不到狀態（找不到 CLI 之類）、沒開自動碼率：一樣到期還原
    ts_relay_rate::tracker_t o;
    o.begin(3, 3);
    o.lowered_at_open(40000, 500);
    EXPECT_EQ(o.step(3, 3, false, false, false, 500 + hold - 1), action_e::none);
    EXPECT_EQ(o.step(3, 3, false, false, false, 500 + hold), action_e::expire);
    // 同樣的情況、開著自動碼率：不動（ABR 自己會回升）
    ts_relay_rate::tracker_t p;
    p.begin(3, 3);
    p.lowered_at_open(40000, 500);
    EXPECT_EQ(p.step(3, 3, false, false, true, 500 + 10 * hold), action_e::none);

    // 在到期的同一輪剛好轉直連：照「轉直連」還原，不重複
    ts_relay_rate::tracker_t d;
    d.begin(0, 0);
    EXPECT_EQ(d.step(1, 0, true, false, false, 0), action_e::lower);
    d.lowered(30000, false, 0);
    EXPECT_EQ(d.step(1, 1, false, true, false, hold + 5), action_e::restore);
    d.restored();
    EXPECT_EQ(d.step(1, 1, false, true, false, hold + 600), action_e::none);
  }
}  // namespace
