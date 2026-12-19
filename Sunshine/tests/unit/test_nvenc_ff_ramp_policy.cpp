/**
 * @file tests/unit/test_nvenc_ff_ramp_policy.cpp
 * @brief §NVENC-FF-RAMP：改碼率會強制 IDR 的編碼器（Linux 的 FFmpeg *_nvenc），平面場次回升在控制端合併的規則。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_nvenc_ff_ramp_policy（只依賴標頭 src/nvenc_ff_ramp_policy.h、src/abr_congestion.h）。
 */
#include "../tests_common.h"

#include <src/abr_congestion.h>
#include <src/nvenc_ff_ramp_policy.h>

#include <algorithm>
#include <cstdlib>

namespace nr = nvenc_ff_ramp;
using namespace std::chrono_literals;

TEST(NvencFfRampEncoder, OnlyFfmpegNvencOnFlatSessions) {
  EXPECT_TRUE(nr::encoder_forces_idr(true, "h264_nvenc", false));
  EXPECT_TRUE(nr::encoder_forces_idr(true, "hevc_nvenc", false));
  EXPECT_TRUE(nr::encoder_forces_idr(true, "av1_nvenc", false));
  // VR 場次不合併
  EXPECT_FALSE(nr::encoder_forces_idr(true, "hevc_nvenc", true));
  // 原生 NVENC（Windows）沒有 avcodec session：名稱對得上也不算
  EXPECT_FALSE(nr::encoder_forces_idr(false, "hevc_nvenc", false));
  EXPECT_FALSE(nr::encoder_forces_idr(false, "", false));
  // 其他 FFmpeg 編碼器
  EXPECT_FALSE(nr::encoder_forces_idr(true, "hevc_vaapi", false));
  EXPECT_FALSE(nr::encoder_forces_idr(true, "hevc_qsv", false));
  EXPECT_FALSE(nr::encoder_forces_idr(true, "libx264", false));
  EXPECT_FALSE(nr::encoder_forces_idr(true, "h264_nvenc_x", false));
  EXPECT_FALSE(nr::encoder_forces_idr(true, "", false));
}

TEST(NvencFfRampSince, NeverAndElapsed) {
  const auto t0 = std::chrono::steady_clock::time_point {} + 10ms;  // 很小的起點也不可以誤判
  EXPECT_EQ(nr::since_ms({}, t0), nr::k_never);
  EXPECT_EQ(nr::since_ms(t0, t0), 0);
  EXPECT_EQ(nr::since_ms(t0, t0 + 1999ms), 1999);
  EXPECT_EQ(nr::since_ms(t0 + 5ms, t0), 0);  // 不回負值（負值是「沒發生過」）
}

// 門檻一：距上一次送出不到 2 秒，回升再大也不送
TEST(NvencFfRampDue, NotWithinMinGap) {
  EXPECT_FALSE(nr::due(4000, 4500, 0));
  EXPECT_FALSE(nr::due(4000, 6000, 1999));
  EXPECT_FALSE(nr::due(4000, 16000, 1999));
}

// 門檻二：到 1.5 倍，過了 2 秒就送
TEST(NvencFfRampDue, BigStepAfterMinGap) {
  EXPECT_TRUE(nr::due(4000, 6000, 2000));
  EXPECT_TRUE(nr::due(4000, 16000, 2000));
  EXPECT_FALSE(nr::due(4000, 5999, 2000));
  EXPECT_TRUE(nr::due(3, 5, 2000));  // 奇數不因整數除法提早或延後：5×2 ≥ 3×3
  EXPECT_FALSE(nr::due(3, 4, 2000));
  EXPECT_TRUE(nr::due(1500000, 2250000, 2000));  // 不溢位
}

// 門檻三：不到 1.5 倍，滿 5 秒才送
TEST(NvencFfRampDue, SmallStepWaitsForSettle) {
  EXPECT_FALSE(nr::due(4000, 4500, 2000));
  EXPECT_FALSE(nr::due(4000, 5999, 4999));
  EXPECT_TRUE(nr::due(4000, 4500, 5000));
  EXPECT_TRUE(nr::due(4000, 4001, 60000));
}

TEST(NvencFfRampDue, NeverSentDoesNotBlock) {
  EXPECT_TRUE(nr::due(4000, 4500, nr::k_never));
}

// 旗標為假（Windows 原生 NVENC、其他編碼器、多場次時讀不到）與 VR：任何輸入都不擋
TEST(NvencFfRampHold, FlagOffOrVrNeverHolds) {
  for (long long since : {nr::k_never, 0LL, 500LL, 1999LL, 2000LL, 4999LL, 5000LL, 60000LL}) {
    for (int target : {1500, 3999, 4000, 4001, 4401, 5999, 6000, 19999, 20000}) {
      EXPECT_FALSE(nr::hold_ramp(false, false, 4000, target, 20000, since)) << target << ' ' << since;
      EXPECT_FALSE(nr::hold_ramp(false, true, 4000, target, 20000, since)) << target << ' ' << since;
      EXPECT_FALSE(nr::hold_ramp(true, true, 4000, target, 20000, since)) << target << ' ' << since;
    }
  }
}

// 調降不擋：剛送過（0 ms）也一樣
TEST(NvencFfRampHold, CutsAreNeverHeld) {
  for (long long since : {nr::k_never, 0LL, 100LL, 1999LL, 2000LL, 5000LL}) {
    EXPECT_FALSE(nr::hold_ramp(true, false, 10000, 8500, 20000, since));
    EXPECT_FALSE(nr::hold_ramp(true, false, 10000, 7000, 20000, since));
    EXPECT_FALSE(nr::hold_ramp(true, false, 10000, 1500, 20000, since));
    EXPECT_FALSE(nr::hold_ramp(true, false, 10000, 10000, 20000, since));
  }
}

// 頂到上限的最後一步立刻送（剛送過也一樣），不留一截永遠套不上去
TEST(NvencFfRampHold, CeilingStepIsSentAtOnce) {
  EXPECT_FALSE(nr::hold_ramp(true, false, 19000, 20000, 20000, 0));
  EXPECT_FALSE(nr::hold_ramp(true, false, 15000, 20000, 20000, 500));
  EXPECT_FALSE(nr::hold_ramp(true, false, 19000, 20500, 20000, 0));  // 上限剛被調低
  EXPECT_TRUE(nr::hold_ramp(true, false, 19000, 19999, 20000, 500));  // 差一點沒到上限：照一般規則
}

TEST(NvencFfRampHold, RampFollowsDue) {
  EXPECT_TRUE(nr::hold_ramp(true, false, 4000, 4500, 20000, 0));
  EXPECT_TRUE(nr::hold_ramp(true, false, 4000, 6000, 20000, 1999));
  EXPECT_FALSE(nr::hold_ramp(true, false, 4000, 6000, 20000, 2000));
  EXPECT_TRUE(nr::hold_ramp(true, false, 4000, 5999, 20000, 4999));
  EXPECT_FALSE(nr::hold_ramp(true, false, 4000, 4500, 20000, 5000));
  EXPECT_FALSE(nr::hold_ramp(true, false, 4000, 4500, 20000, nr::k_never));
}

TEST(NvencFfRampLog, HeldLogIsRateLimited) {
  EXPECT_TRUE(nr::held_log_due(nr::k_never));
  EXPECT_FALSE(nr::held_log_due(0));
  EXPECT_FALSE(nr::held_log_due(4999));
  EXPECT_TRUE(nr::held_log_due(5000));
}

// 有丟包但不降的一輪：沒有合併時和原本一樣收回 min(target, applied)；合併中留著還沒送的回升
TEST(NvencFfRampLossHold, KeepsPendingRampOnlyWhileMerging) {
  // 旗標為假（Windows 原生 NVENC）與 VR：原本的規則
  for (int target : {1500, 3999, 4000, 4001, 4600, 9000}) {
    EXPECT_EQ(nr::loss_hold_target(false, false, 4000, target), std::min(target, 4000)) << target;
    EXPECT_EQ(nr::loss_hold_target(false, true, 4000, target), std::min(target, 4000)) << target;
    EXPECT_EQ(nr::loss_hold_target(true, true, 4000, target), std::min(target, 4000)) << target;
  }
  // 合併中：還沒送的回升留著；target 不高於 applied 時沒有東西可留
  EXPECT_EQ(nr::loss_hold_target(true, false, 4000, 4600), 4600);
  EXPECT_EQ(nr::loss_hold_target(true, false, 4000, 4001), 4001);
  EXPECT_EQ(nr::loss_hold_target(true, false, 4000, 4000), 4000);
  EXPECT_EQ(nr::loss_hold_target(true, false, 4000, 3500), 3500);
}

namespace {
  /**
   * run_abr_aimd 結尾那一段（2D）的替身：target 存好之後決定這一輪送不送。「既有規則」照 stream.cpp 抄
   * （偏離已套用值超過 10%，或 §ABR-DESK-TOPOFF 頂到上限）；壓不壓住呼叫真正的 nvenc_ff_ramp::hold_ramp，
   * 時刻的換算也用真正的 since_ms。applied 只在真的送出時才動。
   */
  struct flat_ctl_t {
    using tp = std::chrono::steady_clock::time_point;

    bool forces_idr = true;
    int max_kbps = 20000;
    int min_kbps = 1500;
    int applied = 20000;
    int target = 20000;
    tp rate_event_at {};
    int sent = 0;  // 送出幾次（＝FFmpeg nvenc 的 IDR 張數）
    int held = 0;
    int last_sent_kbps = 0;

    /// 這一輪控制器把 target 定成 new_target 之後；回傳這一輪有沒有送
    bool settle(int new_target, tp now) {
      target = std::max(min_kbps, std::min(new_target, max_kbps));
      const bool top_off = target > applied && target >= max_kbps;
      const bool wanted = std::abs(target - applied) > applied / 10 || top_off;
      const bool hold = nr::hold_ramp(forces_idr, false, applied, target, max_kbps, nr::since_ms(rate_event_at, now));
      if (wanted && hold) {
        held++;
      }
      if (!wanted || hold) {
        return false;
      }
      applied = target;
      last_sent_kbps = target;
      rate_event_at = now;
      sent++;
      return true;
    }

    /// 壅塞降碼（stream.cpp：base = min(target, applied)，再乘 abr_cong::action_pct）
    bool cut(abr_cong::action_e a, tp now) {
      const int base = std::min(target, applied);
      return settle(base * abr_cong::action_pct(a) / 100, now);
    }

    /// 有丟包但不降的一輪（stream.cpp 丟包分支的 hold）：target 停在真正的 loss_hold_target 給的值
    bool loss_hold(tp now) {
      return settle(nr::loss_hold_target(forces_idr, false, applied, target), now);
    }

    /// 別的路徑直接送（abr_on_idr_request 的緊急降碼、§TS-RELAY-RATE）：target 與 applied 一起改，時刻也要記
    void forced(int kbps, tp now) {
      target = applied = last_sent_kbps = kbps;
      rate_event_at = now;
      sent++;
    }
  };

  const auto k_t0 = std::chrono::steady_clock::time_point {} + 10ms;
}  // namespace

// 複核擋下上一版的理由：合併期間控制端要降碼時，基準必須是編碼器真的在用的值。
// 這裡壓住一段回升（target 高於 applied），再讓控制端 ×0.85 降：要立刻送出，而且是從 applied 往下、不是從 target 往下
TEST(NvencFfRampControl, TrendCutWhileHoldingIsSentFromAppliedAtOnce) {
  flat_ctl_t c;
  c.forced(4000, k_t0);
  EXPECT_FALSE(c.settle(4600, k_t0 + 1500ms));  // +15%：既有規則要送，被壓住
  EXPECT_FALSE(c.settle(5290, k_t0 + 3000ms));
  EXPECT_EQ(c.held, 2);
  EXPECT_EQ(c.applied, 4000);  // 沒送就不動
  EXPECT_EQ(c.target, 5290);
  const int sent_before = c.sent;
  EXPECT_TRUE(c.cut(abr_cong::action_e::cut_trend, k_t0 + 3500ms));
  EXPECT_EQ(c.sent, sent_before + 1);
  EXPECT_EQ(c.applied, 4000 * abr_cong::k_cut_trend_pct / 100);  // 3400：從 applied 算，不是 5290×0.85＝4496
  EXPECT_EQ(c.target, c.applied);
  EXPECT_LT(c.applied, 4000);
}

TEST(NvencFfRampControl, SevereCutWhileHoldingIsSentFromAppliedAtOnce) {
  flat_ctl_t c;
  c.forced(4000, k_t0);
  EXPECT_FALSE(c.settle(4600, k_t0 + 1500ms));
  // 剛送過 0.5 秒也照降：2 秒的間隔只管回升
  c.forced(4000, k_t0 + 2000ms);
  EXPECT_FALSE(c.settle(4600, k_t0 + 2200ms));
  EXPECT_TRUE(c.cut(abr_cong::action_e::cut_severe, k_t0 + 2500ms));
  EXPECT_EQ(c.applied, 4000 * abr_cong::k_cut_severe_pct / 100);  // 2800
  EXPECT_EQ(c.last_sent_kbps, 2800);
}

// 降碼之後 2 秒內不回升——不論那一刀是 run_abr_aimd 送的，還是別的路徑（IDR 請求的緊急降碼）直接送的
TEST(NvencFfRampControl, NoRampWithinTwoSecondsOfAnyRateEvent) {
  flat_ctl_t c;
  c.forced(10000, k_t0);
  EXPECT_TRUE(c.cut(abr_cong::action_e::cut_severe, k_t0 + 10s));  // 7000
  EXPECT_FALSE(c.settle(20000 - 1, k_t0 + 10s + 1999ms));  // 幾乎三倍也不送
  EXPECT_EQ(c.applied, 7000);
  EXPECT_TRUE(c.settle(20000 - 1, k_t0 + 12s));
  EXPECT_EQ(c.applied, 19999);

  c.forced(5000, k_t0 + 20s);  // abr_on_idr_request 那一類
  EXPECT_FALSE(c.settle(9000, k_t0 + 21s));
  EXPECT_EQ(c.applied, 5000);
  EXPECT_TRUE(c.settle(9000, k_t0 + 22s));
}

// 頂到上限的最後一步照舊立刻送
TEST(NvencFfRampControl, LastStepToTheCeilingIsSentAtOnce) {
  flat_ctl_t c;
  c.forced(17000, k_t0);
  EXPECT_FALSE(c.settle(19000, k_t0 + 500ms));  // 超過 10% 但還沒到上限：壓住
  EXPECT_TRUE(c.settle(20000, k_t0 + 1000ms));
  EXPECT_EQ(c.applied, 20000);
}

namespace {
  /// 從 from 用 §LAT-2D 的快回升（每 1.5 秒加 max(上限 5%, target 15%)）爬回上限，回傳送出幾次
  int ramp_to_ceiling(bool forces_idr, int from, int *applied_never_above_target_violations) {
    flat_ctl_t c;
    c.forces_idr = forces_idr;
    c.forced(from, k_t0);
    const int sent0 = c.sent;
    for (int ms = 500; ms <= 120000 && c.applied < c.max_kbps; ms += 500) {
      int t = c.target;
      if (ms % 1500 == 0) {
        t += std::max(c.max_kbps * 5 / 100, t * 15 / 100);
      }
      c.settle(t, k_t0 + std::chrono::milliseconds(ms));
      if (c.applied > c.target) {
        (*applied_never_above_target_violations)++;
      }
    }
    EXPECT_EQ(c.applied, c.max_kbps);
    return c.sent - sent0;
  }
}  // namespace

// 從下限爬回上限：合併之後送出次數（＝IDR 張數）至少少一半，而且一定爬得到上限
TEST(NvencFfRampControl, RampFromFloorSendsFarFewerEvents) {
  int bad = 0;
  const int plain = ramp_to_ceiling(false, 1500, &bad);
  const int merged = ramp_to_ceiling(true, 1500, &bad);
  EXPECT_EQ(bad, 0);
  EXPECT_GE(plain, 10);
  EXPECT_LE(merged * 2, plain);
  EXPECT_GE(merged, 3);
}

namespace {
  struct ramp_result_t {
    int applied = 0;
    int sent = 0;
    int reach_ms = -1;  ///< 第一次套用到上限的時刻；-1＝沒到
  };

  /// 同 ramp_to_ceiling，但每 loss_period_ms 有一輪零星掉包（不降碼的那一種；那一輪零丟包計數歸零，下一步回升往後延）
  ramp_result_t ramp_with_sporadic_loss(bool forces_idr, int from, int loss_period_ms) {
    flat_ctl_t c;
    c.forces_idr = forces_idr;
    c.forced(from, k_t0);
    const int sent0 = c.sent;
    ramp_result_t r;
    int clean_rounds = 0;
    for (int ms = 500; ms <= 120000 && c.applied < c.max_kbps; ms += 500) {
      const auto now = k_t0 + std::chrono::milliseconds(ms);
      if (ms % loss_period_ms == 0) {
        clean_rounds = 0;
        c.loss_hold(now);
      } else {
        int t = c.target;
        if (++clean_rounds >= 3) {
          clean_rounds = 0;
          t += std::max(c.max_kbps * 5 / 100, t * 15 / 100);
        }
        c.settle(t, now);
      }
      if (c.applied >= c.max_kbps && r.reach_ms < 0) {
        r.reach_ms = ms;
      }
    }
    r.applied = c.applied;
    r.sent = c.sent - sent0;
    return r;
  }
}  // namespace

// 每 2～4 秒掉一個包的線路（Wi-Fi 常見）：合併中的回升不可以被每一輪零星掉包清掉。
// 清掉的話 IDR 一張也沒省（還是每步都送），回到上限的時間卻變成兩到三倍
TEST(NvencFfRampControl, SporadicLossDoesNotStarveTheMergedRamp) {
  for (int period : {2000, 3000, 4000}) {
    const auto plain = ramp_with_sporadic_loss(false, 4000, period);
    const auto merged = ramp_with_sporadic_loss(true, 4000, period);
    ASSERT_GT(plain.reach_ms, 0) << period;
    ASSERT_GT(merged.reach_ms, 0) << period;
    EXPECT_LE(merged.reach_ms, plain.reach_ms + 2000) << period;  // 頂多慢一個 2 秒間隔
    EXPECT_LT(merged.sent, plain.sent) << period;  // 而且真的少送
  }
}

// 旗標為假：和既有規則逐輪相同（Windows 原生 NVENC 不受影響）
TEST(NvencFfRampControl, FlagOffMatchesTheExistingRuleEveryRound) {
  flat_ctl_t c;
  c.forces_idr = false;
  c.forced(4000, k_t0);
  int target = 4000;
  for (int ms = 500; ms <= 60000; ms += 500) {
    if (ms % 1500 == 0) {
      target = std::min(c.max_kbps, target + std::max(c.max_kbps * 5 / 100, target * 15 / 100));
    }
    const int applied_before = c.applied;
    const bool expect_send = std::abs(target - applied_before) > applied_before / 10 || (target > applied_before && target >= c.max_kbps);
    EXPECT_EQ(c.settle(target, k_t0 + std::chrono::milliseconds(ms)), expect_send) << ms;
  }
  EXPECT_EQ(c.held, 0);
  EXPECT_EQ(c.applied, c.max_kbps);
}
