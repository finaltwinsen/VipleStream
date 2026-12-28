/**
 * @file tests/unit/test_flat_path_guard.cpp
 * @brief §CTRL-FLAT-GRACE／§ABR-RTT-GUARD：單一路徑 2D 場次的時間序列（src/flat_path_guard.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_flat_path_guard（只依賴標頭）。
 *
 * 兩個時間序列：
 *   A. host 出口阻塞 7 秒後恢復：控制連線在阻塞中斷掉，但 client 的影像 UDP PING 一直進來；
 *      7 秒時控制連線重連成功 → 場次不能結束。若一直沒重連，10 秒上限到才結束。
 *   B. 真的斷線：PING 早就停了（控制連線 10 秒逾時才走到這裡）→ 不開始寬限，照原規則結束。
 * 另外模擬 ABR：阻塞解除後 10 秒內要開始回升；沒有 RTT 防護時會一直停在地板。
 */
#include "../tests_common.h"

#include <algorithm>
#include <utility>

#include <src/flat_path_guard.h>

namespace fp = flat_path;
using namespace std::chrono_literals;

namespace {
  const fp::steady::time_point t0 = fp::steady::time_point {} + 10s;

  fp::steady::time_point at(int ms) {
    return t0 + std::chrono::milliseconds(ms);
  }

  // 控制連線斷掉後的重連決策。回傳決定結束場次的時刻（ms，相對於寬限起點）；-1＝沒有結束。
  // reconnectAtMs < 0：一直沒有重連。pingsStopAtMs < 0：PING 一直進來。
  int ctrlTimeline(int reconnectAtMs, int pingsStopAtMs) {
    fp::ctrl_grace_t g;
    for (int t = 0; t <= 30000; t += 100) {
      const bool pings = pingsStopAtMs < 0 || t < pingsStopAtMs;
      if (g.step(pings, at(t)) == fp::ctrl_keep_e::stop) {
        return t;
      }
      if (reconnectAtMs >= 0 && t >= reconnectAtMs) {
        return -1;  // 控制連線恢復（呼叫端會 reset()）
      }
    }
    return -1;
  }

  // ABR 的簡化模型：每 500 ms 一輪。lastTrouble＝7000 ms（最後一次送出卡住／大量丟包）。
  // RTT 在阻塞解除後仍停在 17 秒，把它當成壅塞（沒有防護時）會持續降碼，永遠不回升。
  // 有防護時 RTT 樣本被忽略；§ABR-LOCAL 的 3 秒記憶過後累積 5 輪零丟包 → +5% 回升。
  // 回傳第一次回升的時刻（ms）；-1＝到 30 秒都沒有回升。
  int abrFirstRamp(bool guard) {
    const auto lastTrouble = at(7000);
    const uint32_t baseMs = 2;
    const uint32_t rttMs = 17000;  // 出口佇列裡遲到的舊 ACK 拖住的平滑 RTT
    int zeroLossStreak = 0;
    fp::rtt_guard_t rttGuard;
    for (int t = 7000; t <= 30000; t += 500) {
      const auto now = at(t);
      const bool trouble = fp::trouble_recent(lastTrouble, now);
      const bool lateAck = guard && rttGuard.update(trouble, rttMs, baseMs, now);
      const bool localSatHold = t < 7000 + 3000;  // §ABR-LOCAL 的 k_recent
      const bool congested = !lateAck;             // 沒有防護：17 秒 vs 2 ms＝嚴重壅塞
      if (congested || localSatHold) {
        zeroLossStreak = 0;  // 降碼／暫停回升
        continue;
      }
      if (++zeroLossStreak >= 5) {
        return t;
      }
    }
    return -1;
  }
}  // namespace

// 阻塞 7 秒後恢復：寬限從斷線起算，7 秒時重連成功，場次繼續
TEST(FlatCtrlGrace, BlockedSevenSecondsThenRecovered) {
  EXPECT_EQ(ctrlTimeline(7000, -1), -1);
  // 首次呼叫就先確認 PING 還在：不是所有斷線都無條件保留
  fp::ctrl_grace_t g;
  EXPECT_EQ(g.step(true, at(0)), fp::ctrl_keep_e::keep);
  EXPECT_TRUE(g.started());
  EXPECT_EQ(g.elapsed_ms(at(7000)), 7000);
  EXPECT_EQ(g.step(true, at(7000)), fp::ctrl_keep_e::keep);
  g.reset();  // 重連成功
  EXPECT_FALSE(g.started());
}

// 一直沒有重連：最多保留 10 秒，之後結束（真的斷線的退路）
TEST(FlatCtrlGrace, NoReconnectStopsAtLimit) {
  EXPECT_EQ(ctrlTimeline(-1, -1), 10000);
  fp::ctrl_grace_t g;
  EXPECT_EQ(g.step(true, at(0)), fp::ctrl_keep_e::keep);
  EXPECT_EQ(g.step(true, at(9999)), fp::ctrl_keep_e::keep);
  EXPECT_EQ(g.step(true, at(10000)), fp::ctrl_keep_e::stop);
  EXPECT_EQ(g.step(true, at(20000)), fp::ctrl_keep_e::stop);  // 不會重新起算
}

// 真的斷線：控制連線 10 秒逾時走到這裡時 PING 早就停了 → 不保留（連原本的寬限都不開始）
TEST(FlatCtrlGrace, RealDisconnectStopsImmediately) {
  EXPECT_EQ(ctrlTimeline(-1, 0), 0);
  fp::ctrl_grace_t g;
  EXPECT_EQ(g.step(false, at(10000)), fp::ctrl_keep_e::stop);
  EXPECT_FALSE(g.started());
}

// PING 中途停了：馬上收尾，不多佔用場次；時間倒退不當成已超過上限
TEST(FlatCtrlGrace, PingsStopMidGrace) {
  fp::ctrl_grace_t g;
  EXPECT_EQ(g.step(true, at(0)), fp::ctrl_keep_e::keep);
  EXPECT_EQ(g.step(false, at(3000)), fp::ctrl_keep_e::stop);

  fp::ctrl_grace_t h;
  EXPECT_EQ(h.step(true, at(5000)), fp::ctrl_keep_e::keep);
  EXPECT_EQ(h.step(true, at(1000)), fp::ctrl_keep_e::keep);
  EXPECT_EQ(h.elapsed_ms(at(1000)), 0);
}

// 影像 PING 的存活窗：0＝還沒收過；邊界剛好算在內，時間倒退不算
TEST(FlatPing, RecentWindow) {
  const int64_t now = fp::stamp_ms(at(5000));
  EXPECT_FALSE(fp::ping_recent(0, at(5000), fp::k_ping_recent));
  EXPECT_TRUE(fp::ping_recent(now, at(5000), fp::k_ping_recent));
  EXPECT_TRUE(fp::ping_recent(fp::stamp_ms(at(5000) - fp::k_ping_recent), at(5000), fp::k_ping_recent));
  EXPECT_FALSE(fp::ping_recent(fp::stamp_ms(at(5000) - fp::k_ping_recent - 1ms), at(5000), fp::k_ping_recent));
  EXPECT_FALSE(fp::ping_recent(fp::stamp_ms(at(9000)), at(5000), fp::k_ping_recent));
}

// RTT 樣本防護：只有「路徑剛出問題」而且膨脹到 4 倍且多 200 ms 才算遲到的舊 ACK
TEST(AbrRttGuard, InflatedOnlyAfterPathTrouble) {
  const auto trouble = at(1000);
  EXPECT_TRUE(fp::trouble_recent(trouble, at(1000 + 10000)));
  EXPECT_FALSE(fp::trouble_recent(trouble, at(1000 + 10001)));
  EXPECT_FALSE(fp::trouble_recent(fp::steady::time_point {}, at(1000)));
  EXPECT_TRUE(fp::trouble_recent(trouble, at(1000)));   // 時間相同：還在窗內
  EXPECT_TRUE(fp::rtt_inflated(17000, 2));
  EXPECT_FALSE(fp::rtt_inflated(100, 2));               // 正常往返
  EXPECT_FALSE(fp::rtt_inflated(3000, 1000));           // 3 倍、多 2 秒：不到 4 倍
  EXPECT_TRUE(fp::rtt_inflated(4000, 1000));            // 剛好 4 倍
  EXPECT_TRUE(fp::rtt_inflated(1000, 0));               // 基線 0（區網）用 1
  EXPECT_FALSE(fp::rtt_inflated(199, 0));               // 差 1 ms 不到 200
  EXPECT_LT(fp::k_late_ack_abs_ms, 10000u);             // 要低於 2.0.450 的 17～30 秒樣本
}

// 防護不是只看「路徑剛出問題」的 10 秒：ENet 的平滑 RTT 拖很久時要繼續擋，否則回升後又被砍回去；
// 樣本回到正常、或滿 60 秒上限就放行
TEST(AbrRttGuard, StaysActiveWhileSampleInflated) {
  fp::rtt_guard_t g;
  EXPECT_TRUE(g.update(true, 17000, 2, at(7000)));       // 剛出問題、樣本膨脹 → 開始擋
  EXPECT_TRUE(g.active());
  EXPECT_TRUE(g.update(false, 17000, 2, at(20000)));     // 13 秒後仍膨脹：繼續擋
  EXPECT_TRUE(g.update(false, 17000, 2, at(7000 + 60000 - 1)));
  EXPECT_FALSE(g.update(false, 17000, 2, at(7000 + 60000)));  // 滿 60 秒：放行
  EXPECT_FALSE(g.active());

  fp::rtt_guard_t h;
  EXPECT_FALSE(h.update(false, 1000, 2, at(7000)));      // 沒有路徑問題、RTT 也還好：照原本的壅塞判斷
  EXPECT_FALSE(h.active());
  EXPECT_TRUE(h.update(false, 17000, 2, at(7000)));      // RTT 5 秒以上：不可能是現在的量測，直接擋
  EXPECT_TRUE(h.active());
  h.reset();
  EXPECT_TRUE(h.update(true, 17000, 2, at(7000)));
  EXPECT_FALSE(h.update(true, 10, 2, at(8000)));         // 回到正常：放行
  EXPECT_FALSE(h.active());

  fp::rtt_guard_t r;
  EXPECT_TRUE(r.update(true, 17000, 2, at(5000)));
  r.reset();                                             // 控制連線重連：新 peer 的樣本可以信任
  EXPECT_FALSE(r.active());
  EXPECT_FALSE(r.update(false, 1000, 2, at(5000)));
}

// §ABR-RTT-GUARD-REAL：2026-12-28 在 4 Mbps 瓶頸量到的序列（時刻 ms、RTT ms）。延遲一步一步爬過 5 秒是真的塞車，
// 一筆都不能丟；舊規則從 5185 那一筆開始擋。
TEST(AbrRttGuard, SteadyClimbIsRealCongestion) {
  const std::pair<int, uint32_t> climb[] = {{57900, 204}, {61900, 589}, {62900, 1034}, {63500, 1426}, {64000, 1825}, {64500, 2226},
                                            {66000, 3083}, {68500, 4051}, {69000, 5185}, {72000, 7300}, {80000, 9867}, {90000, 12000}};
  fp::rtt_guard_t g;
  for (const auto &[t, rtt] : climb) {
    EXPECT_FALSE(g.update(false, rtt, 1, at(t))) << rtt;
  }
  // 塞到開始掉包也一樣：丟包回報不能讓已經確定的塞車變成「遲到的舊 ACK」
  EXPECT_FALSE(g.update(true, 11000, 1, at(91000)));
  // 回到正常之後重新算：下一次從正常值直接跳上去，照舊要擋
  EXPECT_FALSE(g.update(false, 3, 1, at(95000)));
  EXPECT_TRUE(g.update(false, 17000, 1, at(95500)));
}

// 膨脹得不夠久、或值一直沒換過（沒有新的 ACK），都還不能證明是塞車
TEST(AbrRttGuard, ShortOrFrozenRunIsNotProof) {
  fp::rtt_guard_t shortRun;
  EXPECT_FALSE(shortRun.update(false, 900, 1, at(1000)));
  EXPECT_FALSE(shortRun.update(false, 2100, 1, at(1500)));
  EXPECT_FALSE(shortRun.update(false, 4000, 1, at(2000)));
  EXPECT_TRUE(shortRun.update(false, 6000, 1, at(2500)));  // 1.5 秒內跳上來：遲到的舊 ACK

  fp::rtt_guard_t frozen;
  for (int t = 1000; t <= 9000; t += 500) {
    EXPECT_FALSE(frozen.update(false, 2100, 1, at(t)));
  }
  EXPECT_TRUE(frozen.update(false, 6000, 1, at(9500)));  // 只換過一次值
}

// 防護已經啟動：舊 ACK 那一批過了之後值只會往下掉，還一直往上漲就是真的塞車，要放行而且不再擋回去
TEST(AbrRttGuard, KeepsRisingAfterActivationReleases) {
  fp::rtt_guard_t g;
  EXPECT_TRUE(g.update(true, 800, 1, at(1000)));
  EXPECT_TRUE(g.update(true, 1500, 1, at(2000)));   // 前 3 秒的最高值
  EXPECT_TRUE(g.update(false, 1600, 1, at(12000)));  // 只多 100 ms：還不算
  EXPECT_FALSE(g.update(false, 1800, 1, at(12500)));
  EXPECT_FALSE(g.active());
  EXPECT_FALSE(g.update(false, 5500, 1, at(13000)));

  fp::rtt_guard_t falling;
  EXPECT_TRUE(falling.update(true, 17000, 1, at(1000)));
  for (int t = 1500, rtt = 16000; t <= 20000; t += 500, rtt = rtt * 9 / 10) {
    EXPECT_TRUE(falling.update(t < 11000, (uint32_t) std::max(rtt, 300), 1, at(t))) << t;  // 慢慢往下掉：照舊一直擋
  }

  fp::rtt_guard_t again;
  EXPECT_TRUE(again.update(true, 2000, 1, at(1000)));
  EXPECT_TRUE(again.update(true, 9000, 1, at(15000)));   // 又卡一次的新一批舊 ACK：不當成塞車
  EXPECT_TRUE(again.update(false, 8000, 1, at(26000)));
}

// §ABR-RTT-GUARD 的時間序列：阻塞 7 秒、解除後 RTT 仍停在 17 秒。
// 沒有防護：一路判壅塞，30 秒內不回升。有防護：3 秒記憶＋5 輪零丟包後開始回升（10 秒內）。
TEST(AbrRttGuard, RampStartsWithinTenSecondsAfterBlockClears) {
  const int withoutGuard = abrFirstRamp(false);
  const int withGuard = abrFirstRamp(true);
  EXPECT_EQ(withoutGuard, -1);
  ASSERT_GE(withGuard, 7000);
  EXPECT_LE(withGuard - 7000, 10000);
  // 3 秒記憶之後累積 5 輪零丟包：10000 ms 起算，第 5 輪落在 12000 ms（解除後 5 秒）
  EXPECT_EQ(withGuard, 12000);
}
