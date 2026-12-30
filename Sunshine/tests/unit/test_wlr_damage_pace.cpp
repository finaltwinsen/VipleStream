/**
 * @file tests/unit/test_wlr_damage_pace.cpp
 * @brief §WLR-DAMAGE：wlroots 擷取的 copy 與 copy_with_damage 決策、張數上限與保險時刻。
 * @details 照 wlgrab.cpp 共用迴圈的問法逐步模擬：還沒發請求就問上限與
 *          請求種類，等待中逾時就問保險，交付用「開始抓的時刻」結帳。
 *          反例都在這裡：抓一張要 5 ms 時 60 張不可以變少、晚醒不累積、
 *          靜止時保險張數、游標開關改變、改幀率、低版本合成器。
 */
#include "../tests_common.h"

#include <src/platform/linux/wlr_damage_pace.h>

#include <vector>

using namespace wlr_damage_pace;
using namespace std::chrono_literals;

namespace {
  const clock::time_point t0 {1h};
  constexpr std::chrono::nanoseconds k_60fps {std::chrono::nanoseconds {1000000000} / 60};

  clock::time_point at_ms(int ms) {
    return t0 + std::chrono::milliseconds {ms};
  }
}  // namespace

// 第一張用普通 copy 建立基準，交付後改等 damage；版本太舊則永遠普通 copy、沒有保險
TEST(WlrDamagePace, FirstFrameIsPlainThenDamage) {
  pace_t pace;
  pace.reset(true, t0);
  EXPECT_TRUE(pace.active());
  EXPECT_EQ(pace.next_request_kind(), request_e::plain_copy);
  EXPECT_TRUE(pace.plain_copy_pending());

  pace.note_delivered(t0, k_60fps);
  EXPECT_EQ(pace.next_request_kind(), request_e::copy_with_damage);
  EXPECT_FALSE(pace.plain_copy_pending());

  pace_t old;
  old.reset(false, t0);
  EXPECT_TRUE(old.grabbing_every_frame());
  EXPECT_EQ(old.next_request_kind(), request_e::plain_copy);
  old.note_delivered(t0, k_60fps);
  EXPECT_EQ(old.next_request_kind(), request_e::plain_copy);
  EXPECT_FALSE(old.insurance_due(t0 + 10s, false));
}

// 反例（抓一張要 5 ms）：內容一直變、每次晚醒 0.2 ms，十秒仍要有約 600 張，
// 不可以每格都多出抓圖的時間（結帳時刻是開始抓、不是抓完）
TEST(WlrDamagePaceRate, SlowGrabsAndLateWakesKeepTheFullRate) {
  const std::chrono::nanoseconds interval {16'666'667};
  pace_t pace;
  pace.reset(true, t0);
  auto now = t0;
  int frames = 0;
  while (now < t0 + 10s) {
    const auto due = pace.cap_due(now, interval);
    if (now >= due) {
      const auto start = now;
      pace.note_delivered(start, interval);
      ++frames;
      now += 5ms;
    } else {
      now = due + 200us;
    }
  }
  EXPECT_GE(frames, 598);
  EXPECT_LE(frames, 602);
}

// 反例（晚醒不累積）：晚醒不到一格，下一格照原來的格線，不跟著晚醒時刻漂；
// 晚醒超過一整格就從這張重算格線，不補抓、不連發
TEST(WlrDamagePaceRate, LateWakeDoesNotAccumulateOrBurst) {
  pace_t pace;
  pace.reset(true, t0);
  pace.note_delivered(t0, k_60fps);
  EXPECT_EQ(pace.cap_due(at_ms(1), k_60fps), t0 + k_60fps);

  pace.note_delivered(t0 + k_60fps + 1ms, k_60fps);
  EXPECT_EQ(pace.cap_due(at_ms(2), k_60fps), t0 + 2 * k_60fps);

  pace_t stale;
  stale.reset(true, t0);
  stale.note_delivered(t0, k_60fps);
  stale.note_delivered(t0 + 2 * k_60fps, k_60fps);
  EXPECT_EQ(stale.cap_due(at_ms(3), k_60fps), t0 + 3 * k_60fps);
  EXPECT_GE(stale.cap_due(stale.cap_due(at_ms(3), k_60fps), k_60fps), t0 + 2 * k_60fps);
}

// 靜止桌面：沒有 damage 就沒有交付，保險約每 500 ms 一張；要畫游標時縮到 100 ms 一張
TEST(WlrDamagePace, StaticScreenInsuranceCounts) {
  pace_t pace;
  pace.reset(true, t0);
  pace.note_delivered(t0, k_60fps);
  int insurance = 0;
  for (int ms = 1; ms < 10000; ++ms) {
    const auto now = at_ms(ms);
    if (pace.insurance_due(now, false)) {
      pace.note_insurance_delivered(now, k_60fps);
      ++insurance;
    }
  }
  EXPECT_EQ(insurance, 19);
  EXPECT_EQ(pace.stats().insurance, 19u);
  EXPECT_EQ(pace.stats().grabbed, 20u);

  pace_t cursor;
  cursor.reset(true, t0);
  EXPECT_FALSE(cursor.note_cursor(true));
  cursor.note_delivered(t0, k_60fps);
  int cursor_insurance = 0;
  for (int ms = 1; ms < 10000; ++ms) {
    const auto now = at_ms(ms);
    if (cursor.insurance_due(now, true)) {
      cursor.note_insurance_delivered(now, k_60fps);
      ++cursor_insurance;
    }
  }
  EXPECT_EQ(cursor_insurance, 99);
  EXPECT_EQ(cursor.insurance_interval(false), 500ms);
  EXPECT_EQ(cursor.insurance_interval(true), 100ms);
}

// 保險時刻從上一次抓圖起算，抓完一張保險就重新起算，不會連著觸發
TEST(WlrDamagePace, InsuranceRearmsFromTheLastGrab) {
  pace_t pace;
  pace.reset(true, t0);
  EXPECT_FALSE(pace.insurance_due(t0 + 10s, false));  // 還沒抓過第一張不觸發
  pace.note_delivered(t0, k_60fps);
  EXPECT_FALSE(pace.insurance_due(at_ms(499), false));
  EXPECT_TRUE(pace.insurance_due(at_ms(500), false));

  pace.note_insurance_delivered(at_ms(500), k_60fps);
  EXPECT_FALSE(pace.insurance_due(at_ms(500), false));
  EXPECT_FALSE(pace.insurance_due(at_ms(999), false));
  EXPECT_TRUE(pace.insurance_due(at_ms(1000), false));

  pace.mark_plain_copy_next();
  EXPECT_EQ(pace.next_request_kind(), request_e::plain_copy);
  pace.note_insurance_delivered(at_ms(1000), k_60fps);
  EXPECT_EQ(pace.next_request_kind(), request_e::copy_with_damage);
}

// 反例（游標開關改變）：換過的當下下一張就改回普通 copy（呼叫端還要取消
// 等待中的請求，那張是用舊設定發的）；重複回報同一個開關不算改變
TEST(WlrDamagePace, CursorToggleForcesAPlainCopy) {
  pace_t pace;
  pace.reset(true, t0);
  EXPECT_FALSE(pace.note_cursor(false));
  pace.note_delivered(t0, k_60fps);
  EXPECT_EQ(pace.next_request_kind(), request_e::copy_with_damage);

  EXPECT_TRUE(pace.note_cursor(true));
  EXPECT_EQ(pace.next_request_kind(), request_e::plain_copy);
  EXPECT_FALSE(pace.note_cursor(true));
  EXPECT_EQ(pace.next_request_kind(), request_e::plain_copy);

  pace.note_delivered(t0 + k_60fps, k_60fps);
  EXPECT_EQ(pace.next_request_kind(), request_e::copy_with_damage);

  EXPECT_TRUE(pace.note_cursor(false));
  EXPECT_EQ(pace.next_request_kind(), request_e::plain_copy);
}

// 上限照「上一張格線＋現在的 interval」算：改慢就往後、改快就提前，只重算這一次
TEST(WlrDamagePace, FrameRateChangeMovesTheCap) {
  pace_t pace;
  pace.reset(true, t0);
  pace.note_delivered(t0, k_60fps);

  const auto slow = std::chrono::nanoseconds {std::chrono::seconds {1}} / 1;
  EXPECT_EQ(pace.cap_due(at_ms(10), slow), t0 + slow);

  const auto fast = std::chrono::nanoseconds {std::chrono::seconds {1}} / 1000;
  EXPECT_LE(pace.cap_due(at_ms(10), fast), at_ms(10));
}

// 還沒交付過第一張時上限立刻到；interval 給 0 或壞值當立刻到，不會卡死等待
TEST(WlrDamagePace, NoDeliveryYetMeansNoCap) {
  pace_t pace;
  pace.reset(true, t0);
  EXPECT_EQ(pace.cap_due(t0, k_60fps), t0);
  pace.note_delivered(t0, k_60fps);
  EXPECT_EQ(pace.cap_due(at_ms(1), {}), t0);
}

// 反例（等很久才到的一張）：請求發出後 450 ms 才等到 damage，
// 保險要從畫面到達那一刻起算 500 ms，不可從發出時刻起算馬上再補一張重複保險；
// 格線照舊從開始抓算，不受到達時刻影響
TEST(WlrDamagePace, InsuranceRunsFromArrivalNotFromIssue) {
  pace_t pace;
  pace.reset(true, t0);
  pace.note_cursor(false);
  pace.note_delivered(t0, k_60fps, at_ms(450));

  EXPECT_EQ(pace.cap_due(at_ms(451), k_60fps), t0 + k_60fps);
  EXPECT_FALSE(pace.insurance_due(at_ms(500), false));
  EXPECT_FALSE(pace.insurance_due(at_ms(949), false));
  EXPECT_TRUE(pace.insurance_due(at_ms(950), false));

  pace.mark_plain_copy_next();
  pace.note_insurance_delivered(at_ms(950), k_60fps, at_ms(955));
  EXPECT_FALSE(pace.insurance_due(at_ms(1450), false));
  EXPECT_TRUE(pace.insurance_due(at_ms(1455), false));
}

// 統計視窗 10 秒：每一窗結算一次並歸零；idle 只跟這一窗的等待輪次走
TEST(WlrDamagePaceStats, WindowIsTenSeconds) {
  pace_t pace;
  pace.reset(true, t0);
  pace.note_delivered(t0, k_60fps);
  pace.note_idle();
  pace.note_idle();
  pace.note_insurance_delivered(at_ms(500), k_60fps);

  stats_t st;
  EXPECT_FALSE(pace.take_stats_if_due(t0 + 9s, st));
  EXPECT_TRUE(pace.take_stats_if_due(t0 + 10s, st));
  EXPECT_EQ(st.grabbed, 2u);
  EXPECT_EQ(st.idle, 2u);
  EXPECT_EQ(st.insurance, 1u);
  EXPECT_FALSE(pace.take_stats_if_due(t0 + 10s, st));
  EXPECT_EQ(pace.stats().grabbed, 0u);
  EXPECT_EQ(pace.stats().idle, 0u);
}
