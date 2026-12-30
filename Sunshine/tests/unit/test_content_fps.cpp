/**
 * @file tests/unit/test_content_fps.cpp
 * @brief §CONTENT-FPS：內容張數比目標低時編碼器幀率跟著內容走的純邏輯測試（src/content_fps.h）。
 *
 * 每一張進編碼器的畫面餵一次（時刻、是不是新內容）。測試裡餵的是合成時刻：
 * 新內容照內容週期餵，重複幀照目標週期餵（is_new=false）。
 */
#include "../tests_common.h"

#include <src/content_fps.h>

using content_fps::controller_t;
using content_fps::desired_fps;

namespace {
  constexpr std::int64_t k_ms = 1000;

  // 連續餵 n 張新內容，間隔 period_us（每張的時刻先加間隔再餵）
  std::int64_t run_new(controller_t &c, std::int64_t now, int frames, std::int64_t period_us) {
    for (int i = 0; i < frames; ++i) {
      now += period_us;
      c.feed(now, true);
    }
    return now;
  }

  // 連續餵 n 張重複幀（不是新內容）
  std::int64_t run_dup(controller_t &c, std::int64_t now, int frames, std::int64_t period_us) {
    for (int i = 0; i < frames; ++i) {
      now += period_us;
      c.feed(now, false);
    }
    return now;
  }

  // 餵新內容直到控制器切到 != from，記錄切換時刻（餵不到時回 -1）
  std::int64_t run_new_until_change(controller_t &c, std::int64_t now, int from, std::int64_t period_us, int max_frames) {
    for (int i = 0; i < max_frames; ++i) {
      now += period_us;
      c.feed(now, true);
      if (c.current_fps() != from) {
        return now;
      }
    }
    return -1;
  }
}  // namespace

TEST(ContentFps, DesiredPicksSmallestDivisorWithMargin) {
  EXPECT_EQ(desired_fps(240, 6000), 80);    // 60 × 1.08 = 64.8，取 240／3 這級
  EXPECT_EQ(desired_fps(240, 5994), 80);    // 59.94 的內容
  EXPECT_EQ(desired_fps(180, 5994), 90);
  EXPECT_EQ(desired_fps(144, 4700), 72);    // 47 × 1.08 = 50.76，48 這級不夠
  EXPECT_EQ(desired_fps(240, 24000), 240);  // 內容跟目標一樣快：維持目標
  EXPECT_EQ(desired_fps(240, 2700), 30);    // 27 × 1.08 = 29.16，最低這一級就夠
  EXPECT_EQ(desired_fps(240, 3000), 34);    // 30 × 1.08 = 32.4，30 這級差一點，取 240／7 這級
  EXPECT_EQ(desired_fps(30, 6000), 30);     // 目標本身就是下限，不再往下
  EXPECT_EQ(desired_fps(0, 6000), 0);
}

TEST(ContentFps, DesiredExactlyAtBoundary) {
  // 剛好在分界：候選 × 1.08 恰好等於內容張數，算合乎餘裕
  EXPECT_EQ(desired_fps(216, 10000), 108);  // 100 × 1.08 = 108
  EXPECT_EQ(desired_fps(216, 10001), 216);  // 多 0.01 就不夠，退回上一級
  EXPECT_EQ(desired_fps(240, 5555), 60);    // 55.55 × 1.08 = 59.994 ≤ 60
  EXPECT_EQ(desired_fps(240, 5556), 80);    // 55.56 × 1.08 = 60.0048 > 60，取 80 這級
}

TEST(ContentFps, SixtyContentLowersOnceAfterHold) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 150, 16667);  // 約 2.5 秒：暖機 1 秒 + 條件成立還不到 2 秒
  EXPECT_EQ(c.current_fps(), 240);
  EXPECT_EQ(c.switches(), 0u);
  now = run_new(c, now, 120, 16667);  // 再約 2 秒，連續成立滿 2 秒才換（240／3 = 80 這級）
  EXPECT_EQ(c.current_fps(), 80);
  EXPECT_EQ(c.switches(), 1u);
  now = run_new(c, now, 120, 16667);  // 之後維持，不再切
  EXPECT_EQ(c.current_fps(), 80);
  EXPECT_EQ(c.switches(), 1u);
}

TEST(ContentFps, JitteredSixtyContentStaysPut) {
  controller_t c {240};
  std::int64_t now = 0;
  // 間隔抖動 ±6 ms：10667／22667 交替（平均仍 16667）。最小的單一間隔（10667）比
  // 80 這一級的間隔（12500）還短，看最後一個間隔會誤判成內容變快；看最近 100 ms
  // 的平均間隔仍是 16667，不會往上換；每秒張數仍約 60，不再往下切。
  for (int i = 0; i < 480; ++i) {
    now += (i % 2 == 0) ? 10667 : 22667;
    c.feed(now, true);
  }
  EXPECT_EQ(c.current_fps(), 80);
  EXPECT_EQ(c.switches(), 1u);
}

TEST(ContentFps, Content5994Against180And240) {
  for (const auto [target, want] : {std::pair {180, 90}, std::pair {240, 80}}) {
    controller_t c {target};
    std::int64_t now = 0;
    // 59.94 週期 16683.35 µs，用 16683／16684 交替貼近
    for (int i = 0; i < 300; ++i) {
      now += (i % 2 == 0) ? 16683 : 16684;
      c.feed(now, true);
    }
    EXPECT_EQ(c.current_fps(), want) << "target=" << target;
    EXPECT_EQ(c.switches(), 1u) << "target=" << target;
  }
}

TEST(ContentFps, SuddenJumpTo240GoesStraightBack) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 240, 16667);  // 約 4 秒的 60，已經切到 80
  ASSERT_EQ(c.current_fps(), 80);
  // 突然變成滿速的內容：最近 100 ms 的平均間隔一短於目前級就往上換，
  // 視窗填滿新內容的過程中繼續往上，最慢在 100 ms 內回到目標，不必等 1 秒視窗
  const std::int64_t jump_at = now;
  std::int64_t back_at = -1;
  for (int i = 0; i < 24; ++i) {
    now += 4167;
    c.feed(now, true);
    if (c.current_fps() == 240) {
      back_at = now;
      break;
    }
  }
  ASSERT_GE(back_at, 0);
  EXPECT_LE(back_at - jump_at, 100000);
  EXPECT_EQ(c.current_fps(), 240);
}

TEST(ContentFps, UpSwitchIsNotLimitedByMinGap) {
  controller_t c {240};
  std::int64_t now = 0;
  const std::int64_t down_at = run_new_until_change(c, now, 240, 16667, 60 * 10);
  ASSERT_GE(down_at, 0);
  EXPECT_EQ(c.current_fps(), 80);
  now = run_new(c, down_at, 12, 16667);  // 往下換之後約 0.2 秒，內容突然滿速
  now = run_new(c, now, 24, 4167);
  EXPECT_EQ(c.current_fps(), 240);
  EXPECT_LT(now - down_at, 1000000);  // 往上換不受「兩次切換至少隔 1 秒」限制
}

TEST(ContentFps, UpSwitchUsesRecentRateNotOneStep) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 300, 18519);  // 約 54 fps（週期 1/54 秒），切到 60 這一級
  ASSERT_EQ(c.current_fps(), 60);
  const std::uint32_t before = c.switches();
  now = run_new(c, now, 24, 4167);    // 突然變滿速：最近 100 ms 的速率爬升途中連續往上換到目標
  EXPECT_EQ(c.current_fps(), 240);
  EXPECT_GE(c.switches(), before + 2);
}

TEST(ContentFps, AlternatingContentNeverSettles) {
  controller_t c {240};
  std::int64_t now = 0;
  // 忽快忽慢：每 1.5 秒在 60 與 240 之間換一次。往下換要連續 2 秒，永遠等不到；
  // 快的時候本來就在目標，也不往上換（已經是目標）。
  for (int cycle = 0; cycle < 4; ++cycle) {
    now = run_new(c, now, 90, 16667);   // 約 1.5 秒的 60
    EXPECT_EQ(c.current_fps(), 240) << "cycle=" << cycle;
    now = run_new(c, now, 360, 4167);   // 約 1.5 秒的 240
    EXPECT_EQ(c.current_fps(), 240) << "cycle=" << cycle;
  }
  EXPECT_EQ(c.switches(), 0u);
}

TEST(ContentFps, StaticDesktopHoldsCurrentFps) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_dup(c, now, 720, 4167);  // 約 3 秒沒有任何新內容（重複幀照目標 240 的節奏進編碼器）
  EXPECT_EQ(c.current_fps(), 240);
  EXPECT_EQ(c.switches(), 0u);

  now = run_new(c, now, 240, 16667);  // 60 的內容，一路切到 80
  ASSERT_EQ(c.current_fps(), 80);
  now = run_dup(c, now, 960, 4167);   // 約 4 秒靜止：維持 80，不回目標也不再往下
  EXPECT_EQ(c.current_fps(), 80);
  EXPECT_EQ(c.switches(), 1u);
}

TEST(ContentFps, BoundaryContentRates) {
  {  // 54 × 1.08 = 58.32 ≤ 60：可以切到 60 這一級
    controller_t c {240};
    std::int64_t now = 0;
    now = run_new(c, now, 270, 18519);
    EXPECT_EQ(c.current_fps(), 60);
    EXPECT_EQ(c.switches(), 1u);
  }
  {  // 57 × 1.08 = 61.56 > 60：60 這級不夠，停在 80
    controller_t c {240};
    std::int64_t now = 0;
    now = run_new(c, now, 285, 17544);
    EXPECT_EQ(c.current_fps(), 80);
    EXPECT_EQ(c.switches(), 1u);
  }
}

TEST(ContentFps, Target144Content47) {
  controller_t c {144};
  std::int64_t now = 0;
  now = run_new(c, now, 235, 21277);  // 約 5 秒、週期 1/47 秒：候選 144／72／48／36，合乎餘裕的是 72
  EXPECT_EQ(c.current_fps(), 72);
  EXPECT_EQ(c.switches(), 1u);
}

TEST(ContentFps, SlowContentReachesMinimum) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 125, 40000);  // 25 fps：25 × 1.08 = 27，最低的 30 這級就夠
  EXPECT_EQ(c.current_fps(), 30);
}

TEST(ContentFps, ClockGoingBackwardsKeepsFps) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 240, 16667);
  ASSERT_EQ(c.current_fps(), 80);
  const std::uint32_t switches = c.switches();

  // 時鐘倒退 5 秒：不切換、不拿負間隔去判斷，歷史重新累積
  EXPECT_EQ(c.feed(now - 5 * 1000000, true), 80);
  EXPECT_EQ(c.switches(), switches);

  // 從倒退後的時刻繼續以目標節奏餵重複幀（視窗重新累積中）：靜止，維持 80
  std::int64_t t = now - 5 * 1000000;
  t = run_dup(c, t, 720, 4167);
  EXPECT_EQ(c.current_fps(), 80);
  EXPECT_EQ(c.switches(), switches);
}

TEST(ContentFps, ResetRestartsAtNewTarget) {
  controller_t c {240};
  std::int64_t now = 0;
  now = run_new(c, now, 240, 16667);
  ASSERT_EQ(c.current_fps(), 80);

  c.reset(120);  // client 用 fps_events 改了目標幀率：重新開始
  EXPECT_EQ(c.target_fps(), 120);
  EXPECT_EQ(c.current_fps(), 120);
  EXPECT_EQ(c.switches(), 0u);

  now = run_new(c, now, 180, 16667);  // 60 的內容對新目標 120 來說，候選就是 120，不切
  EXPECT_EQ(c.current_fps(), 120);
  EXPECT_EQ(c.switches(), 0u);
}

TEST(ContentFps, VbvSendTimeStaysWithinOneContentFrame) {
  // 選出的幀率 ≥ 內容 × 1.08，VBV＝average／enc_fps ×(1+20%)。
  // 送出速率照碼率 ×1.25（smooth pacing 的餘裕）時，單張上限的送出時間小於一張內容的時間。
  const int enc_5994_180 = desired_fps(180, 5994);
  ASSERT_EQ(enc_5994_180, 90);
  const auto bits = content_fps::vbv_bits(60000000, enc_5994_180, 20);
  EXPECT_EQ(bits, 799999u);
  const std::int64_t at_smooth = content_fps::send_us(bits, 60000000 * 5 / 4);
  EXPECT_LT(at_smooth, 16683);  // 59.94 的一張時間

  const int enc_60_240 = desired_fps(240, 6000);
  ASSERT_EQ(enc_60_240, 80);
  const auto bits60 = content_fps::vbv_bits(60000000, enc_60_240, 20);
  EXPECT_EQ(bits60, 900000u);
  EXPECT_LT(content_fps::send_us(bits60, 60000000 * 5 / 4), 16667);

  EXPECT_EQ(content_fps::vbv_bits(0, 60, 20), 0u);
  EXPECT_EQ(content_fps::send_us(bits, 0), 0);
}
