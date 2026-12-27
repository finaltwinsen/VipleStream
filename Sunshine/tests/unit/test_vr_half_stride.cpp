/**
 * @file tests/unit/test_vr_half_stride.cpp
 * @brief §VR-HALF-STRIDE 單元測試：半速場次讓遊戲照送出的節拍跑（每兩格放行一次 xrWaitFrame）的 server 端判斷。
 *
 * 驗：只有分頻 2、分頻剛變 2 的頭 2 秒不判斷、最近約 3 秒的平均低於全速 85% 且高於送出 105% 才開、開了維持到
 * 分頻變回 1、超過 100 ms 的空窗不列入平均、超過一個視窗沒有影像就歸零。純標頭，獨立編譯。
 */
#include "../tests_common.h"

#include <src/vr/vr_half_stride.h>

#include <cmath>
#include <cstdint>

namespace {
  using controller_t = vr::half_stride::controller_t;

  constexpr int64_t k_ms = 1000000ll;
  constexpr int64_t k_s = 1000 * k_ms;
  constexpr int64_t k_t0 = 100 * k_s;

  /// 從 t 開始，每 interval_ns 餵一張（div、panel_hz），喂滿 duration_ns；回傳 stride 從 0 變 2 的第一張時刻（期間沒變過是 -1）
  int64_t feed_for(controller_t &c, int div, int panel_hz, int64_t &t, int64_t interval_ns, int64_t duration_ns) {
    const int64_t end = t + duration_ns;
    int64_t active_at = -1;
    uint32_t prev = c.stride();
    while (t < end) {
      t += interval_ns;
      const uint32_t s = c.on_image(div, t, panel_hz);
      if (s == 2 && prev != 2 && active_at < 0) {
        active_at = t;
      }
      prev = s;
    }
    return active_at;
  }

  /// 進場：先一張全速，再切到分頻 2 的那一張（寬限從這張起算）
  void enter_half(controller_t &c, int64_t t, int panel_hz) {
    EXPECT_EQ(c.on_image(1, t, panel_hz), 0u);
    EXPECT_EQ(c.on_image(2, t, panel_hz), 0u);
  }
}  // namespace

TEST(VrHalfStride, SlowGameTurnsOnAfterGraceAndStaysOn) {
  controller_t c;
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_EQ(c.measured_fps(), 0.0);
  enter_half(c, k_t0, 144);

  // 約 90 fps（每 11 ms 一張）：頭 2 秒不判斷，之後開（低於 144×85%=122.4、高於 72×105%=75.6）
  int64_t t = k_t0;
  const int64_t active_at = feed_for(c, 2, 144, t, 11 * k_ms, 4 * k_s);
  ASSERT_GE(active_at, 0);
  EXPECT_GE(active_at - k_t0, vr::half_stride::k_grace_ns) << "寬限內不該開";
  EXPECT_LT(active_at - k_t0, 3 * k_s) << "2 秒資料到手後不久就該開";
  EXPECT_EQ(c.stride(), 2u);
  EXPECT_NEAR(c.measured_fps(), 1e9 / (11.0 * k_ms), 0.6);

  // 開了之後遊戲回到全速畫（144 Hz 間隔）也維持：不來回跳（要等分頻變回 1 才關）
  EXPECT_LT(feed_for(c, 2, 144, t, 6944444, 4 * k_s), 0);  // feed_for 回 -1 = 期間沒有「新出現」的 2（本來就開著）
  EXPECT_EQ(c.stride(), 2u);
  EXPECT_NEAR(c.measured_fps(), 144.0, 0.6) << "喂滿一個視窗後量到的是全速那段（仍維持開著）";
}

TEST(VrHalfStride, FullSpeedGameStaysOff) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  // 全速 144 fps：高於 85% 的門檻（122.4），不動（全速畫可以減少反應時間）
  EXPECT_LT(feed_for(c, 2, 144, t, 6944444, 5 * k_s), 0);
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_NEAR(c.measured_fps(), 144.0, 0.6);

  // 130 fps 也還在 85% 以上，同樣不開
  controller_t c2;
  enter_half(c2, k_t0, 144);
  t = k_t0;
  EXPECT_LT(feed_for(c2, 2, 144, t, 7692308, 5 * k_s), 0);
  EXPECT_EQ(c2.stride(), 0u);
  EXPECT_NEAR(c2.measured_fps(), 130.0, 0.6);
}

TEST(VrHalfStride, BelowHalfRateStaysOffAndEightyTurnsOn) {
  // 約 70 fps：連送出幀率（72）的 105%（75.6）都不到，節拍對齊沒有用（缺的是畫面本身）
  controller_t slow;
  enter_half(slow, k_t0, 144);
  int64_t t = k_t0;
  EXPECT_LT(feed_for(slow, 2, 144, t, 14285714, 5 * k_s), 0);
  EXPECT_EQ(slow.stride(), 0u);
  EXPECT_NEAR(slow.measured_fps(), 70.0, 0.6);

  // 約 80 fps：高於 75.6、低於 122.4 → 開
  controller_t c;
  enter_half(c, k_t0, 144);
  t = k_t0;
  EXPECT_GE(feed_for(c, 2, 144, t, 12500000, 4 * k_s), 0);
  EXPECT_EQ(c.stride(), 2u);
  EXPECT_NEAR(c.measured_fps(), 80.0, 0.6);
}

TEST(VrHalfStride, OnlyDivTwoConsiders) {
  for (const int div : {0, 1, 3, 4, -1}) {
    controller_t c;
    int64_t t = k_t0;
    EXPECT_EQ(c.on_image(div, t, 144), 0u) << div;
    EXPECT_LT(feed_for(c, div, 144, t, 11 * k_ms, 4 * k_s), 0) << div;
    EXPECT_EQ(c.stride(), 0u) << div;
  }
}

TEST(VrHalfStride, DivBackToOneTurnsOffImmediately) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  ASSERT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 4 * k_s), 0);
  ASSERT_EQ(c.stride(), 2u);

  t += 11 * k_ms;
  EXPECT_EQ(c.on_image(1, t, 144), 0u) << "變回 1 的那一張就該關";
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_NEAR(c.measured_fps(), 1e9 / (11.0 * k_ms), 1.0) << "切換當下量到的幀率要留給 log";
}

TEST(VrHalfStride, GapsOver100msAreNotAveraged) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  // 90 fps 畫了 1.2 秒，插一個 600 ms 空窗（讀取、卡頓）：空窗不列入平均，
  // 若列入平均會被拉到約 61 fps（低於送出 105% 的 75.6），排除後仍是畫面本身的約 90 fps
  EXPECT_LT(feed_for(c, 2, 144, t, 11 * k_ms, 1200 * k_ms), 0);
  t += 600 * k_ms;
  EXPECT_EQ(c.on_image(2, t, 144), 0u);
  EXPECT_NEAR(c.measured_fps(), 1e9 / (11.0 * k_ms), 0.6) << "600 ms 空窗不該被列入平均";
  // 空窗之後繼續同樣的節奏：可用資料湊滿後照常開，量到的仍是畫面本身的幀率
  EXPECT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 3 * k_s), 0);
  EXPECT_EQ(c.stride(), 2u);
  EXPECT_NEAR(c.measured_fps(), 1e9 / (11.0 * k_ms), 0.6);
}

TEST(VrHalfStride, LongSilenceResetsAndRemeasures) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  ASSERT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 4 * k_s), 0);
  ASSERT_EQ(c.stride(), 2u);

  // 超過一個視窗（3 秒）沒有影像（換遊戲、長讀取）：歸零，這一張就關
  t += 4 * k_s;
  EXPECT_EQ(c.on_image(2, t, 144), 0u);
  EXPECT_EQ(c.stride(), 0u);

  // 之後同一段半速要重新量：寬限重跑，2 秒內不開（舊量測不沿用）
  EXPECT_LT(feed_for(c, 2, 144, t, 11 * k_ms, 1 * k_s), 0);
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 3 * k_s), 0);
  EXPECT_EQ(c.stride(), 2u);
}

TEST(VrHalfStride, WindowSlides) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  // 先 90 fps 0.5 秒（還不到判斷的資料量），接著回到全速 144 fps：舊的那段掉出 3 秒視窗後平均回到全速，不開
  EXPECT_LT(feed_for(c, 2, 144, t, 11 * k_ms, 500 * k_ms), 0);
  EXPECT_LT(feed_for(c, 2, 144, t, 6944444, 4 * k_s), 0);
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_NEAR(c.measured_fps(), 144.0, 0.6);
}

TEST(VrHalfStride, ResetClearsEverything) {
  controller_t c;
  enter_half(c, k_t0, 144);
  int64_t t = k_t0;
  ASSERT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 4 * k_s), 0);

  c.reset();  // 場次結束
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_EQ(c.measured_fps(), 0.0);

  // 下一場重新量：分頻 2 直接進來也要重跑寬限
  EXPECT_EQ(c.on_image(2, t, 144), 0u);
  EXPECT_LT(feed_for(c, 2, 144, t, 11 * k_ms, 1 * k_s), 0);
  EXPECT_EQ(c.stride(), 0u);
  EXPECT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 3 * k_s), 0);
  EXPECT_EQ(c.stride(), 2u);
}

TEST(VrHalfStride, MissingTimestampsAndOtherPanelRates) {
  // 沒有時刻的影像（image_ns=0）不量測也不誤開；有時刻之後才起算
  controller_t c;
  EXPECT_EQ(c.on_image(2, 0, 144), 0u);
  EXPECT_EQ(c.on_image(2, 0, 144), 0u);
  int64_t t = k_t0;
  EXPECT_EQ(c.on_image(2, t, 144), 0u);
  EXPECT_GE(feed_for(c, 2, 144, t, 11 * k_ms, 4 * k_s), 0);
  EXPECT_EQ(c.stride(), 2u);

  // 90 Hz 面板：送出 45 fps，遊戲約 60 fps（低於 90×85%=76.5、高於 45×105%=47.25）→ 開
  controller_t c90;
  enter_half(c90, k_t0, 90);
  t = k_t0;
  EXPECT_GE(feed_for(c90, 2, 90, t, 16666667, 4 * k_s), 0);
  EXPECT_EQ(c90.stride(), 2u);
  EXPECT_NEAR(c90.measured_fps(), 60.0, 0.6);
}
