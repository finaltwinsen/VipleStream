/**
 * @file tests/unit/test_vr_xr_pace.cpp
 * @brief §VR-RT-PACE：server 指揮 OpenXR runtime 的虛擬 vsync（tools/linux_vr/runtime/viple_xr_pace.h）。
 *
 * 驗：沒有指令時的節拍和原本完全一樣；新舊 server／runtime 混搭不採用對方的殘值；burst 到點自己結束；遲到不移動格線；
 * 回報只認同一場、同一個要求。純標頭，獨立編譯：scripts/ut/ut_build.cmd test_vr_xr_pace
 */
#include "../tests_common.h"

#include <tools/linux_vr/runtime/viple_xr_pace.h>

#include <cstdint>
#include <cstring>
#include <random>

namespace {
  namespace px = viple_xr;

  constexpr int64_t k_s = 1000000000ll;
  constexpr int64_t k_144 = 6944444;

  /// server 寫一筆追蹤（linux_vr_pose.cpp 的 track_write 的做法）
  void server_write(px::TrackShm &t, const px::PaceCmd &c) {
    t.writes++;
    t.pace = c;
    t.pace.writes = t.writes;
  }

  /// 原本（2.1.55）的節拍，逐行照抄
  int64_t old_wait(int64_t &next, int64_t now, int64_t period) {
    if (next == 0 || next < now - 4 * period) {
      next = now;
    }
    const int64_t target = next > now ? next : now;
    next = target + period;
    return target;
  }
}  // namespace

TEST(VrXrPace, NoCommandIsExactlyTheOldBehaviour) {
  std::mt19937 rng(7);
  for (const double hz : {72.0, 90.0, 120.0, 144.0}) {
    const int64_t p = (int64_t) (1e9 / hz);
    EXPECT_EQ(px::pace_period_ns(nullptr, hz, 123), p);
    int64_t now = 5 * k_s, next_old = 0, next_new = 0;
    for (int i = 0; i < 20000; ++i) {
      const int64_t t_old = old_wait(next_old, now, p);
      const auto w = px::pace_wait(next_new, now, p, false);
      next_new = w.next;
      ASSERT_EQ(w.target, t_old);
      ASSERT_EQ(w.next, next_old);
      now = w.target + (int64_t) (rng() % (uint32_t) (i % 50 == 0 ? p * 7 : p * 13 / 10));
    }
  }
}

TEST(VrXrPace, OldPeersAreIgnored) {
  px::TrackShm t;
  std::memset(&t, 0, sizeof(t));
  EXPECT_FALSE(px::pace_cmd_valid(t, true));  // 舊 server：尾端是 0
  px::PaceCmd c {};
  px::pace_open(c, 42);
  ASSERT_NE(c.epoch, 0u);
  px::pace_set_ppm(c, 120);
  ASSERT_TRUE(px::pace_set_refresh(c, 90000));
  server_write(t, c);
  EXPECT_TRUE(px::pace_cmd_valid(t, true));
  EXPECT_FALSE(px::pace_cmd_valid(t, false));  // 沒有場次在跑
  t.writes++;  // 換成舊 server 接手寫（路徑式的檔還留著尾端）
  EXPECT_FALSE(px::pace_cmd_valid(t, true));
  server_write(t, c);
  t.pace.hz_mhz = 5000;  // 壞掉的值
  EXPECT_FALSE(px::pace_cmd_valid(t, true));

  // 舊 runtime：沒有回報 → 這一場不能換
  px::PaceAck a {};
  EXPECT_FALSE(px::pace_ready(c, a));
  EXPECT_EQ(px::pace_live_mhz(c, a), 0u);
}

TEST(VrXrPace, OpenResetsEverythingAndChangesEpoch) {
  px::PaceCmd c {};
  px::pace_open(c, 1);
  const uint32_t e1 = c.epoch;
  px::pace_set_refresh(c, 120000);
  px::pace_set_step(c, 10, 3000, 500000, k_s);
  px::pace_open(c, 1);  // 同一個種子也要換
  EXPECT_NE(c.epoch, e1);
  EXPECT_EQ(c.hz_mhz, 0u);
  EXPECT_EQ(c.hz_gen, 0u);
  EXPECT_EQ(px::pace_ppm_at(c, k_s), 0);
}

TEST(VrXrPace, PpmAndBurst) {
  px::PaceCmd c {};
  px::pace_open(c, 9);
  px::pace_set_ppm(c, 900);
  EXPECT_EQ(c.base_ppm, px::kPaceBasePpmMax);
  px::pace_set_step(c, -50, 5000, 400000, k_s);
  EXPECT_EQ(px::pace_ppm_at(c, k_s + 399000000), 5000);
  EXPECT_EQ(px::pace_ppm_at(c, k_s + 400000000), -50);  // 到點 runtime 自己回到基準，server 不必再寫
  EXPECT_EQ(px::pace_period_ns(&c, 144.0, k_s + 1), k_144 + k_144 * 5000 / 1000000);
  EXPECT_LT(px::pace_period_ns(&c, 144.0, k_s + 400000000), k_144);
  // 新的指令取消還沒結束的 burst
  px::pace_set_ppm(c, 20);
  EXPECT_EQ(px::pace_ppm_at(c, k_s + 1), 20);
  // 時鐘對不上（burst 結束的時刻離現在太遠）：不採用 burst
  px::pace_set_step(c, 0, 5000, 2000000, 100 * k_s);
  EXPECT_EQ(px::pace_period_ns(&c, 144.0, k_s), k_144);
}

TEST(VrXrPace, RefreshRequestAndAck) {
  px::PaceCmd c {};
  px::pace_open(c, 3);
  px::PaceAck a {};
  a.epoch = c.epoch;
  a.seen_ns = 10 * k_s;
  EXPECT_TRUE(px::pace_ready(c, a));
  EXPECT_FALSE(px::pace_set_refresh(c, 30000));
  EXPECT_EQ(c.hz_gen, 0u);
  ASSERT_TRUE(px::pace_set_refresh(c, 120000));
  EXPECT_EQ(px::pace_live_mhz(c, a), 0u);  // 還沒套用
  a.hz_gen = c.hz_gen;
  a.hz_mhz = c.hz_mhz;
  EXPECT_EQ(px::pace_live_mhz(c, a), 120000u);
  ASSERT_TRUE(px::pace_set_refresh(c, 120000));  // 同一個值再要求一次：上一次的回報不算數
  EXPECT_EQ(px::pace_live_mhz(c, a), 0u);
  EXPECT_EQ(px::pace_nominal_ns(&c, 144.0), 8333333);
  ASSERT_TRUE(px::pace_set_refresh(c, 0));
  EXPECT_EQ(px::pace_nominal_ns(&c, 144.0), k_144);
  px::pace_open(c, 4);  // 下一場：上一場的回報不算
  EXPECT_FALSE(px::pace_ready(c, a));
  EXPECT_EQ(px::pace_live_mhz(c, a), 0u);
}

TEST(VrXrPace, LateFramesDoNotMoveTheGrid) {
  const int64_t p = k_144;
  int64_t next = 0, now = 7 * k_s, last_target = 0;
  const int64_t origin = now;
  std::mt19937 rng(11);
  for (int i = 0; i < 20000; ++i) {
    const auto w = px::pace_wait(next, now, p, true);
    ASSERT_GE(w.target, now);  // 遲到馬上放行、絕不倒退
    ASSERT_GT(w.next, w.target);
    ASSERT_LE(w.next, w.target + p);  // 不會比原本的做法多等
    ASSERT_EQ((w.next - origin) % p, 0);  // 格線不動
    ASSERT_GE(w.target, last_target);
    last_target = w.target;
    next = w.next;
    now = w.target + 1 + (int64_t) (rng() % (uint32_t) (p * 2));  // 常常遲到，但不超過 4 格
  }
  // 停很久（讀取、卡頓）：馬上放行，但相位還在；沒有指令時照舊重新對齊
  const int64_t late = next + 10 * p + p / 3;
  const auto w = px::pace_wait(next, late, p, true);
  EXPECT_EQ(w.target, late);
  EXPECT_EQ(w.next, next + 11 * p);
  EXPECT_EQ(px::pace_wait(next, late, p, false).next, late + p);
}

TEST(VrXrPace, DisplayTimeAlwaysMovesForward) {
  EXPECT_EQ(px::pace_display_ns(1000, k_144, 1000 + k_144, false), 1000 + k_144);  // 沒有指令：原本的值
  // 120 Hz 的一格遲到，下一個格點 1 us 之後就到，這時換回 144 Hz：不夾的話會比上一格早 1.4 ms
  const int64_t late = 5 * k_s;
  const int64_t d1 = px::pace_display_ns(late, 8333333, 0, true);
  const int64_t d2 = px::pace_display_ns(late + 1000, k_144, d1, true);
  EXPECT_EQ(d2, d1 + k_144 / 2);
  // 長跑：常常遲到、burst 與換更新率混著來。一定遞增、至少隔半格，也不會越推越遠
  std::mt19937 rng(5);
  px::PaceCmd c {};
  px::pace_open(c, 8);
  int64_t next = 0, now = 5 * k_s, last = 0;
  for (int i = 0; i < 40000; ++i) {
    if (i % 97 == 0) {
      px::pace_set_step(c, 0, (i / 97) % 2 ? 5000 : -5000, 100000, now);
    }
    if (i % 500 == 0) {
      ASSERT_TRUE(px::pace_set_refresh(c, (i / 500) % 2 ? 90000 : 144000));
    }
    const int64_t p = px::pace_period_ns(&c, 144.0, now);
    const auto w = px::pace_wait(next, now, p, true);
    const int64_t d = px::pace_display_ns(w.target, p, last, true);
    if (last != 0) {
      ASSERT_GE(d, last + p / 2) << i;
    }
    ASSERT_GE(d, w.target + p);
    ASSERT_LE(d, w.target + 2 * p + 4200000) << i;  // 換更新率的那一格最多再加兩個週期的差
    last = d;
    next = w.next;
    now = w.target + 1 + (int64_t) (rng() % (uint32_t) (p * 2));
  }
}

TEST(VrXrPace, BurstMovesThePhaseByTheRequestedAmount) {
  // server 要 +2 ms：5000 ppm × 400 ms。之後 ppm 0，相位留在新的位置
  px::PaceCmd c {};
  px::pace_open(c, 5);
  int64_t next = 0, now = 3 * k_s;
  const int64_t origin = now;
  px::pace_set_step(c, 0, 5000, 400000, now);
  int n = 0;
  for (; n < 200; ++n) {
    const auto w = px::pace_wait(next, now, px::pace_period_ns(&c, 144.0, now), true);
    next = w.next;
    now = w.target + 2000000;
  }
  const double moved = (double) (next - origin - (int64_t) n * k_144);
  EXPECT_NEAR(moved, 2.0e6, 0.05e6);
}
