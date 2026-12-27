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
  server_write(t, c);
  px::pace_set_stride(t.pace, 2);
  EXPECT_EQ(t.pace.stride, 2u);
  EXPECT_TRUE(px::pace_cmd_valid(t, true));  // §VR-HALF-STRIDE：2 是認得的值
  t.pace.stride = 3;
  EXPECT_FALSE(px::pace_cmd_valid(t, true));  // 超過 2 不採用（不猜它是幾格）
  px::pace_set_stride(t.pace, 99);
  EXPECT_EQ(t.pace.stride, 2u);  // 寫入端夾到 2，不寫出 runtime 不認得的值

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
  px::pace_set_stride(c, 2);
  ASSERT_EQ(c.stride, 2u);
  px::pace_open(c, 1);  // 同一個種子也要換
  EXPECT_NE(c.epoch, e1);
  EXPECT_EQ(c.hz_mhz, 0u);
  EXPECT_EQ(c.hz_gen, 0u);
  EXPECT_EQ(c.stride, 0u);  // §VR-HALF-STRIDE：上一場的每兩格放行不沿用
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

TEST(VrXrPace, StrideTwoReleasesEveryOtherGridLine) {
  const int64_t p = k_144;
  const int64_t t0 = 10 * k_s;
  // 準時：每張渲染 1 ms 就回來等下一格，放行間隔恆為兩格，顯示時間仍是放行時刻＋一格（面板週期，不變兩格）
  int64_t next = 0, now = t0, last_target = 0, last_display = 0;
  for (int i = 0; i < 200; ++i) {
    const auto w = px::pace_wait(next, now, p, true, 2);
    ASSERT_EQ(w.target, t0 + i * 2 * p) << i;
    ASSERT_EQ(w.next, w.target + 2 * p);
    ASSERT_EQ(w.off_ns, 0);
    const int64_t d = px::pace_display_ns(w.target, p, last_display, true);
    ASSERT_EQ(d, w.target + p);
    last_display = d;
    if (last_target != 0) {
      ASSERT_EQ(w.target - last_target, 2 * p);
    }
    last_target = w.target;
    next = w.next;
    now = w.target + 1000000;  // 1 ms 後回來（早到）
  }
  // 遲到一點（晚了 1/3 格）：馬上放行，下一格回到原本兩格一次的格線上
  const int64_t sched = next;
  const int64_t late1 = sched + p / 3;
  const auto w1 = px::pace_wait(next, late1, p, true, 2);
  EXPECT_EQ(w1.target, late1);
  EXPECT_EQ(w1.next, sched + 2 * p);
  EXPECT_EQ(w1.off_ns, p / 3);
  // 遲到超過兩格（跨過兩個放行格線）：馬上放行，下一格仍在兩格一次的格線上（不往後多等一格）
  const int64_t late2 = sched + 5 * p + p / 3;
  const auto w2 = px::pace_wait(sched, late2, p, true, 2);
  EXPECT_EQ(w2.target, late2);
  EXPECT_EQ(w2.next, sched + 6 * p);
  EXPECT_GT(w2.next, late2);
  EXPECT_LT(w2.next - late2, 2 * p);
  EXPECT_EQ((w2.next - t0) % (2 * p), 0);
  EXPECT_EQ(w2.off_ns, std::min(w2.next - late2, late2 - (w2.next - 2 * p)));
  // 長跑：渲染時間隨機（常常遲到）時格線不動、放行不倒退、下一次放行至多等一格步長
  std::mt19937 rng(23);
  next = 0;
  now = t0;
  int64_t prev_target = 0;
  for (int i = 0; i < 20000; ++i) {
    const auto w = px::pace_wait(next, now, p, true, 2);
    ASSERT_GE(w.target, now) << i;
    ASSERT_GT(w.next, w.target) << i;
    ASSERT_LE(w.next, w.target + 2 * p) << i;
    ASSERT_EQ((w.next - t0) % (2 * p), 0) << i;  // 格線還在原本的兩格格線上
    if (prev_target != 0) {
      ASSERT_GE(w.target, prev_target) << i;
    }
    prev_target = w.target;
    next = w.next;
    now = w.target + 1 + (int64_t) (rng() % (uint32_t) (p * 3));
  }
}

TEST(VrXrPace, StrideZeroAndOneAreTheOldBehaviour) {
  const int64_t p = k_144;
  // 舊指令 stride=0（舊 server 在原 pad 欄位寫的值）與 1 都是一格一放行，逐格與沒有 stride 參數相同
  int64_t next0 = 0, next1 = 0, nextd = 0, now = 8 * k_s;
  std::mt19937 rng(31);
  for (int i = 0; i < 5000; ++i) {
    const auto w0 = px::pace_wait(next0, now, p, true, 0);
    const auto wd = px::pace_wait(nextd, now, p, true);
    ASSERT_EQ(w0.target, wd.target) << i;
    ASSERT_EQ(w0.next, wd.next) << i;
    const auto w1 = px::pace_wait(next1, now, p, true, 1);
    ASSERT_EQ(w1.next, wd.next) << i;
    next0 = w0.next;
    next1 = w1.next;
    nextd = wd.next;
    now = wd.target + 1 + (int64_t) (rng() % (uint32_t) (p * 2));
  }
  // 實際用的步長：沒有指令、0、1 都是 1，只有明確的 2 是 2
  px::PaceCmd c {};
  EXPECT_EQ(px::pace_effective_stride(nullptr), 1u);
  EXPECT_EQ(px::pace_effective_stride(&c), 1u);
  px::pace_set_stride(c, 1);
  EXPECT_EQ(px::pace_effective_stride(&c), 1u);
  px::pace_set_stride(c, 2);
  EXPECT_EQ(px::pace_effective_stride(&c), 2u);
  c.stride = 3;
  EXPECT_EQ(px::pace_effective_stride(&c), 1u);  // 不認得的值當照舊（pace_cmd_valid 已先擋下，這裡只是保底）
  // 沒有指令（grid=false）時 stride 不成立：遲到太多照舊重新對齊，不會變成兩格
  const int64_t late = 20 * k_s;
  EXPECT_EQ(px::pace_wait(0, late, p, false, 2).next, late + p);
}

TEST(VrXrPace, StrideSwitchingNeitherDoubleReleasesNorWaitsExtra) {
  const int64_t p = k_144;
  const int64_t t0 = 12 * k_s;
  // 調整函式：挪到新步長、保持上一格的格線位置
  EXPECT_EQ(px::pace_stride_adjust_next(0, p, 1, 2), 0);
  EXPECT_EQ(px::pace_stride_adjust_next(1000, p, 2, 2), 1000);
  EXPECT_EQ(px::pace_stride_adjust_next(1000, p, 1, 2), 1000 + p);
  EXPECT_EQ(px::pace_stride_adjust_next(1000, p, 2, 1), 1000 - p);
  EXPECT_EQ(px::pace_stride_adjust_next(1000, p, 0, 2), 1000 + p);  // 舊值 0 視為 1
  EXPECT_EQ(px::pace_stride_adjust_next(1000, 0, 1, 2), 1000);

  // 全速跑幾格（每張 1 ms 回來），切進 stride=2：第一個兩格間隔直接是兩格，不先放一格短的
  int64_t next = 0, now = t0, prev = 0;
  for (int i = 0; i < 5; ++i) {
    const auto w = px::pace_wait(next, now, p, true, 1);
    ASSERT_EQ(w.target, t0 + i * p);
    if (prev != 0) ASSERT_EQ(w.target - prev, p);
    prev = w.target;
    next = w.next;
    now = w.target + 1000000;
  }
  next = px::pace_stride_adjust_next(next, p, 1, 2);
  for (int i = 0; i < 5; ++i) {
    const auto w = px::pace_wait(next, now, p, true, 2);
    ASSERT_EQ(w.target - prev, 2 * p) << i;  // 切入後的第一格就是兩格（不連放、不多等）
    prev = w.target;
    next = w.next;
    now = w.target + 1000000;
  }
  // 切回 1：下一格回到一格的間隔（不留兩格的空等）
  next = px::pace_stride_adjust_next(next, p, 2, 1);
  for (int i = 0; i < 5; ++i) {
    const auto w = px::pace_wait(next, now, p, true, 1);
    ASSERT_EQ(w.target - prev, p) << i;
    prev = w.target;
    next = w.next;
    now = w.target + 1000000;
  }
  // 遲到中途切換：上一張遲到放行後切回 1，下一格仍是原本格線的下一格，不連放也不多停一格
  const int64_t sched = next;
  const int64_t late_now = sched + p / 2;
  const auto wl = px::pace_wait(sched, late_now, p, true, 2);  // sched 在兩格格線上（調整後保持），這裡直接驗遲到時的下一格
  EXPECT_EQ(wl.target, late_now);
  EXPECT_EQ(px::pace_stride_adjust_next(wl.next, p, 2, 1), wl.next - p);
}
