/**
 * @file tests/unit/test_quic_last_resort.cpp
 * @brief §Q-SEVERE-ESCAPE：影像路徑爛掉時選備援（src/quic_last_resort.h）。
 */
#include "../tests_common.h"

#include <array>
#include <src/quic_last_resort.h>

namespace lr = quic_last_resort;

namespace {
  constexpr uint64_t s = 1'000'000;

  // 2026-12-23 實測的路徑：0＝家用 Wi-Fi（壞）、1／3＝VPN、5＝熱點
  std::array<lr::path_t, 4> paths() {
    return {{
      {.index = 0, .current = true, .usable = true, .rtt_us = 4000},
      {.index = 1, .usable = true, .overlay = true, .rtt_us = 1500},
      {.index = 2, .usable = true, .overlay = true, .rtt_us = 3000},
      {.index = 3, .usable = true, .rtt_us = 2000},
    }};
  }
}  // namespace

TEST(QuicLastResort, SevereNeedsSustainedHeavyLoss) {
  EXPECT_TRUE(lr::severe(6, 800));
  EXPECT_TRUE(lr::severe(6, 400));
  EXPECT_FALSE(lr::severe(6, 200)) << "兩成遺失靠 FEC 與降碼率處理";
  EXPECT_FALSE(lr::severe(5, 800)) << "還沒滿 3 秒";
  EXPECT_FALSE(lr::severe(-1, -1)) << "沒有量測";
}

TEST(QuicLastResort, LossIsMeasuredInBytes) {
  const uint64_t sent[6] = {100'000, 100'000, 100'000, 100'000, 100'000, 100'000};
  const uint64_t lost[6] = {15'000, 15'000, 15'000, 15'000, 15'000, 15'000};
  EXPECT_EQ(lr::lost_permille(sent, lost), 150);
  EXPECT_FALSE(lr::severe(6, lr::lost_permille(sent, lost))) << "掉一成五，小封包再多也不換路";
  const uint64_t few[2] = {10'000, 10'000};
  const uint64_t all[2] = {10'000, 10'000};
  EXPECT_EQ(lr::lost_permille(few, all), -1) << "送的太少，不算數";
  const uint64_t enough[1] = {200'000};
  const uint64_t more[1] = {260'000};
  EXPECT_EQ(lr::lost_permille(enough, more), 1000) << "前一個視窗送的，這個視窗才判定遺失";
}

TEST(QuicLastResort, PrefersNonOverlayThenRtt) {
  auto p = paths();
  EXPECT_EQ(lr::pick(p, 100 * s), 3) << "VPN 的往返比較短也不選";
  p[3].usable = false;
  EXPECT_EQ(lr::pick(p, 100 * s), 1) << "只剩 VPN 時選往返最短的";
}

TEST(QuicLastResort, DoesNotReturnToTheOneJustLeft) {
  auto p = paths();
  p[0].current = false;
  p[0].left_bad_us = 100 * s;
  p[3].current = true;
  EXPECT_EQ(lr::pick(p, 113 * s), 1);
  p[1].usable = p[2].usable = false;
  EXPECT_EQ(lr::pick(p, 113 * s), -1) << "沒有別的可選就留在原路";
  EXPECT_EQ(lr::pick(p, 161 * s), 0) << "過了一分鐘可以再試";
}
