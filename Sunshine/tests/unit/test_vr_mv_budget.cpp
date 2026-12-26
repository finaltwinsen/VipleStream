/**
 * @file tests/unit/test_vr_mv_budget.cpp
 * @brief §VR-MV-BUDGET 單元測試：協力補幀向量的流量預算（控制邏輯）與省流量的編碼（網格縮小、近無損）。
 */
#include "../tests_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <src/vr/vr_mv_budget.h>
#include <src/vr/vr_mv_codec.h>

#ifdef VIPLE_TEST_CLIENT_DECODE
  // 本機驗證用：頭盔端真正的解碼程式（moonlight-qt/app/streaming/vr/vrgamemv.cpp）
  #include "vrgamemv.h"
#endif

using namespace vr;
using mv_budget::controller_t;
using mv_budget::k_level_count;
using mv_budget::k_levels;

namespace {
  constexpr int64_t k_frame_us = 13'889;  // 72 fps

  /// 模擬一段時間：場景在第 0 級每張 l0_bytes，其他等級照表縮放。回傳最後的等級；total 累加送出的位元組
  int run(controller_t &c, int video_kbps, double l0_bytes, int frames, int64_t &now, int64_t *total = nullptr, std::size_t *biggest = nullptr) {
    for (int i = 0; i < frames; ++i, now += k_frame_us) {
      c.set_rate(video_kbps, 72, now);
      int lvl = c.level();
      const auto size = [&](int l) {
        return static_cast<std::size_t>(l0_bytes * k_levels[l].size_permille / 1000.0);
      };
      for (int next; (next = c.fallback_level(lvl, size(lvl))) >= 0;) {
        EXPECT_GT(next, lvl);
        lvl = next;
      }
      c.on_frame(lvl, size(lvl), now);
      if (total) {
        *total += static_cast<int64_t>(size(lvl));
      }
      if (biggest) {
        *biggest = std::max(*biggest, size(lvl));
      }
    }
    return c.level();
  }

  struct field_t {
    uint16_t w, h;
    std::vector<int16_t> x, y;
  };

  /// 平滑的位移＋雜點＋一塊靜止的區域
  field_t make_field(uint16_t w, uint16_t h, uint32_t seed) {
    field_t f {w, h, std::vector<int16_t>(static_cast<size_t>(w) * h), std::vector<int16_t>(static_cast<size_t>(w) * h)};
    std::mt19937 rng {seed};
    for (int r = 0; r < h; ++r) {
      for (int c = 0; c < w; ++c) {
        const size_t i = static_cast<size_t>(r) * w + c;
        if (c % (w / 2) < w / 8) {
          continue;  // 靜止
        }
        f.x[i] = static_cast<int16_t>(20 + c / 6 + static_cast<int>(rng() % 3));
        f.y[i] = static_cast<int16_t>(-8 - r / 5 - static_cast<int>(rng() % 3));
        if (rng() % 40 == 0) {
          f.x[i] = static_cast<int16_t>(static_cast<int>(rng() % 600) - 300);
        }
      }
    }
    return f;
  }

  void check_decodes(const std::vector<uint8_t> &comp, uint16_t gw, uint16_t gh, uint8_t flags, const int16_t *vx = nullptr, const int16_t *vy = nullptr) {
    mv_codec::decoded_planes_t d;
    ASSERT_TRUE(mv_codec::decode(comp.data(), comp.size(), d));
    EXPECT_EQ(d.hdr.grid_w, gw);
    EXPECT_EQ(d.hdr.grid_h, gh);
    EXPECT_EQ(d.hdr.flags, flags);
    if (vx) {
      EXPECT_TRUE(std::equal(d.vx.begin(), d.vx.end(), vx));
      EXPECT_TRUE(std::equal(d.vy.begin(), d.vy.end(), vy));
    }
#ifdef VIPLE_TEST_CLIENT_DECODE
    vrgamemv::Frame f;
    std::string why;
    ASSERT_TRUE(vrgamemv::decode(comp.data(), comp.size(), f, &why)) << why;
    EXPECT_EQ(f.gridW, gw);
    EXPECT_EQ(f.gridH, gh);
    EXPECT_EQ(f.flags, flags);
    EXPECT_EQ(f.serverAssist, (flags & mv_codec::k_flag_server_assist) != 0);
    EXPECT_EQ(f.headRotSubtracted, (flags & mv_codec::k_flag_head_rot_subtracted) != 0);
    EXPECT_EQ(f.reset(), (flags & mv_codec::k_flag_reset) != 0);
    EXPECT_EQ(f.vx, d.vx);
    EXPECT_EQ(f.vy, d.vy);
#endif
  }

  constexpr uint8_t k_flags = mv_codec::k_flag_server_assist | mv_codec::k_flag_head_rot_subtracted;
}  // namespace

TEST(VrMvBudgetTest, BudgetFollowsVideoBitrate) {
  EXPECT_EQ(mv_budget::budget_kbps(0), mv_budget::k_unlimited);
  EXPECT_EQ(mv_budget::budget_kbps(-5), mv_budget::k_unlimited);
  EXPECT_EQ(mv_budget::budget_kbps(40000), mv_budget::k_unlimited);
  EXPECT_EQ(mv_budget::budget_kbps(150000), mv_budget::k_unlimited);
  EXPECT_LE(mv_budget::budget_kbps(500), 500);
  EXPECT_LE(mv_budget::budget_kbps(3000), 500);
  EXPECT_LE(mv_budget::budget_kbps(5000), 900);
  for (int v = 10000; v <= 20000; v += 1000) {
    EXPECT_LE(mv_budget::budget_kbps(v), v * 15 / 100) << v;
  }
  int prev = 0;
  for (int v = 1; v < 40000; v += 37) {
    const int b = mv_budget::budget_kbps(v);
    EXPECT_GE(b, prev) << v;
    prev = b;
  }
}

TEST(VrMvBudgetTest, QuietSceneStaysLossless) {
  // 桌球場景約 1 Mbps（每張 1.7 KB）：影像 8 Mbps 以上完全不動
  for (int kbps : {8000, 15000, 40000, 0}) {
    controller_t c;
    int64_t now = 1'000'000;
    EXPECT_EQ(run(c, kbps, 1700, 720, now), 0) << kbps;
    EXPECT_EQ(c.switches(), 0u) << kbps;
  }
}

TEST(VrMvBudgetTest, HighBitrateIsNeverLimited) {
  controller_t c;
  int64_t now = 1'000'000;
  EXPECT_EQ(run(c, 60000, 60000, 720, now), 0);
  EXPECT_EQ(c.frame_cap_bytes(), 0u);
  EXPECT_EQ(c.fallback_level(0, 10'000'000), -1);
}

TEST(VrMvBudgetTest, BusySceneFitsTheBudget) {
  // 拳擊場景：第 0 級每張 23 KB（13 Mbps）
  for (int kbps : {3000, 5000, 10000, 15000, 20000}) {
    controller_t c;
    int64_t now = 1'000'000;
    run(c, kbps, 23000, 72, now);
    int64_t total = 0;
    run(c, kbps, 23000, 720, now, &total);
    const double mv_kbps = static_cast<double>(total) * 8.0 / 10.0 / 1000.0;
    EXPECT_LE(mv_kbps, mv_budget::budget_kbps(kbps) * 1.1) << kbps;
    EXPECT_GT(c.level(), 0) << kbps;
    EXPECT_LE(c.switches(), 3u) << kbps;
  }
}

TEST(VrMvBudgetTest, UsesRealFrameInterval) {
  // 協商的 fps 說 72、實際每秒 144 張：照實際的算，總流量才不會變成兩倍
  controller_t c;
  int64_t now = 1'000'000;
  int64_t total = 0;
  for (int i = 0; i < 1440; ++i, now += 6'944) {
    c.set_rate(5000, 72, now);
    const int l = c.level();
    const std::size_t size = 23000u * k_levels[l].size_permille / 1000u;
    c.on_frame(l, size, now);
    total += i >= 144 ? static_cast<int64_t>(size) : 0;
  }
  EXPECT_LE(total * 8 / 9 / 1000, 990);
}

TEST(VrMvBudgetTest, SingleFrameCap) {
  controller_t c;
  int64_t now = 1'000'000;
  run(c, 10000, 1700, 144, now);
  ASSERT_EQ(c.level(), 0);
  const std::size_t cap = c.frame_cap_bytes();
  EXPECT_LE(cap, 12u * mv_budget::k_packet_bytes);
  std::size_t biggest = 0;
  run(c, 10000, 40000, 1, now, nullptr, &biggest);  // 一張暴衝：重編到上限以內
  EXPECT_LE(biggest, cap);
  const int after = c.level();
  EXPECT_GT(after, 0);
  EXPECT_EQ(run(c, 10000, 1700, 60, now), after);  // 留在這一級，不會下一張馬上換回去
  EXPECT_EQ(run(c, 10000, 1700, 20, now), 0);
}

TEST(VrMvBudgetTest, CapFallbackAlwaysTerminates) {
  controller_t c;
  c.set_rate(1000, 72, 0);
  int lvl = 0, steps = 0;
  while ((lvl = c.fallback_level(lvl, 1u << 30)) >= 0) {
    ASSERT_LT(lvl, k_level_count);
    ASSERT_LT(++steps, k_level_count);
  }
}

TEST(VrMvBudgetTest, BitrateDropActsImmediately) {
  controller_t c;
  int64_t now = 1'000'000;
  ASSERT_EQ(run(c, 60000, 23000, 144, now), 0);
  c.set_rate(5000, 72, now);  // 碼率突然掉下來：下一張就用對的等級，不必先超量一張
  EXPECT_GE(c.level(), 3);
  const int lvl = c.level();
  EXPECT_LE(run(c, 5000, 23000, 720, now), k_level_count - 1);
  EXPECT_GE(c.level(), lvl);
}

TEST(VrMvBudgetTest, NoSurgeAroundTheLimit) {
  // 受限過的場次爬過 40 Mbps：激烈內容不可以一下多送十幾 Mbps 的向量（剛好夠用的線路會塞住、碼率掉回來、又重來）
  controller_t c;
  int64_t now = 1'000'000;
  run(c, 30000, 23000, 144, now);
  ASSERT_GT(c.level(), 0);
  EXPECT_GT(run(c, 45000, 23000, 1440, now), 0);
  EXPECT_EQ(run(c, 45000, 1700, 1440, now), 0);  // 安靜的場景照樣回到無損
  run(c, 45000, 23000, 144, now);
  EXPECT_EQ(run(c, 75000, 23000, 1440, now), 0);  // 真的夠寬：解除
  EXPECT_EQ(run(c, 45000, 23000, 1440, now), 0);  // 從上面掉下來，40 Mbps 以上仍不限制
  EXPECT_EQ(c.frame_cap_bytes(), 0u);
  // 向量會超過影像四分之一（這裡 23 Mbps）：解除之後也不換回去
  controller_t d;
  now = 1'000'000;
  run(d, 30000, 40000, 144, now);
  EXPECT_GT(run(d, 75000, 40000, 1440, now), 0);
  // 碼率未知＝不限制，照舊回到第 0 級
  EXPECT_EQ(run(d, 0, 40000, 2160, now), 0);
}

TEST(VrMvBudgetTest, UpgradeNeedsOneSecondOfRoom) {
  controller_t c;
  int64_t now = 1'000'000;
  const int busy = run(c, 5000, 23000, 144, now);
  ASSERT_GT(busy, 1);
  EXPECT_EQ(run(c, 5000, 1000, 60, now), busy);  // 0.83 秒：還不升
  EXPECT_EQ(run(c, 5000, 1000, 120, now), 0);
  // 一下安靜一下激烈：看最忙的時候，不會跟著升回無損
  controller_t d;
  now = 1'000'000;
  const int lvl = run(d, 5000, 23000, 144, now);
  const auto before = d.switches();
  for (int i = 0; i < 5; ++i) {
    run(d, 5000, 1000, 40, now);
    run(d, 5000, 23000, 20, now);
  }
  EXPECT_GE(d.level(), lvl - 1);
  EXPECT_LE(d.switches(), before + 1);
}

TEST(VrMvBudgetTest, FlappingSceneBacksOff) {
  // 每 1.5 秒安靜、1.5 秒激烈：換級次數要越來越少（頭盔端每次都要重建貼圖）
  controller_t c;
  int64_t now = 1'000'000;
  for (int i = 0; i < 10; ++i) {
    run(c, 5000, 1000, 108, now);
    run(c, 5000, 23000, 108, now);
  }
  EXPECT_LE(c.switches(), 10u);
}

TEST(VrMvBudgetTest, BadInputs) {
  controller_t c;
  c.set_rate(0, 0, 0);
  EXPECT_EQ(c.frame_cap_bytes(), 0u);
  c.on_frame(99, static_cast<std::size_t>(-1), 0);
  c.on_frame(-3, 0, -100);
  c.set_rate(5000, -10, -1);
  EXPECT_GT(c.frame_cap_bytes(), 0u);
  c.set_rate(1, 100000, 5);
  EXPECT_GE(c.frame_cap_bytes(), static_cast<std::size_t>(2 * mv_budget::k_packet_bytes));
  EXPECT_GE(c.level(), 0);
  EXPECT_LT(c.level(), k_level_count);
}

TEST(VrMvBudgetTest, FlattenRowsKeepsErrorBound) {
  for (int tol : {1, 2, 3, 4, 6, 8}) {
    auto f = make_field(360, 180, 7u + tol);
    auto g = f;
    mv_codec::flatten_rows(g.w, g.h, g.x.data(), g.y.data(), tol);
    int worst = 0, changes = 0, changes_before = 0;
    for (size_t i = 0; i < f.x.size(); ++i) {
      worst = std::max({worst, std::abs(f.x[i] - g.x[i]), std::abs(f.y[i] - g.y[i])});
      if (f.x[i] == 0 && f.y[i] == 0) {
        ASSERT_EQ(g.x[i], 0);
        ASSERT_EQ(g.y[i], 0);
      }
      if (i % f.w) {
        changes += g.x[i] != g.x[i - 1];
        changes_before += f.x[i] != f.x[i - 1];
      }
    }
    EXPECT_LE(worst, tol);
    EXPECT_LT(changes, changes_before);
  }
  // 極端值不會溢位
  std::vector<int16_t> x {32767, 32767, -32767, -32767, 0, 1}, y {-32767, 32767, 0, 0, 0, 0};
  const auto x0 = x, y0 = y;
  mv_codec::flatten_rows(6, 1, x.data(), y.data(), 2);
  for (size_t i = 0; i < x.size(); ++i) {
    EXPECT_LE(std::abs(x[i] - x0[i]), 2);
    EXPECT_LE(std::abs(y[i] - y0[i]), 2);
  }
}

TEST(VrMvBudgetTest, ReduceGridUniformAndNoise) {
  for (int l = 1; l < k_level_count; ++l) {
    std::vector<int16_t> vx(360 * 180, 57), vy(360 * 180, -31), ox, oy;
    for (size_t i = 0; i < vx.size(); i += 37) {
      vx[i] = 900;  // 零星的錯誤向量要被濾掉
    }
    uint16_t w = 0, h = 0;
    ASSERT_TRUE(mv_codec::reduce_grid(360, 180, vx.data(), vy.data(), k_levels[l].stride, k_levels[l].window, w, h, ox, oy));
    EXPECT_EQ(w % 2, 0);
    EXPECT_EQ(w, 2 * ((180 + k_levels[l].stride - 1) / k_levels[l].stride));
    EXPECT_TRUE(std::all_of(ox.begin(), ox.end(), [](int16_t v) { return v == 57; })) << l;
    EXPECT_TRUE(std::all_of(oy.begin(), oy.end(), [](int16_t v) { return v == -31; })) << l;
  }
}

TEST(VrMvBudgetTest, SmallObjectSurvives) {
  // 靜止背景前的桌球：2×2 格、向量一致。1/16 要留得住；同樣大小但方向亂跳的雜點要濾掉
  std::vector<int16_t> vx(360 * 180, 0), vy(360 * 180, 0), ox, oy;
  for (int y = 90; y < 92; ++y) {
    for (int x = 60; x < 62; ++x) {
      vx[static_cast<size_t>(y) * 360 + x] = static_cast<int16_t>(-40 + (x & 1));
      vy[static_cast<size_t>(y) * 360 + x] = 25;
      vx[static_cast<size_t>(y) * 360 + x + 200] = static_cast<int16_t>((x & 1) ? 300 : -300);
    }
  }
  uint16_t w = 0, h = 0;
  ASSERT_TRUE(mv_codec::reduce_grid(360, 180, vx.data(), vy.data(), k_levels[1].stride, k_levels[1].window, w, h, ox, oy));
  EXPECT_NEAR(ox[45 * 180 + 30], -40, 1);
  EXPECT_EQ(oy[45 * 180 + 30], 25);
  EXPECT_EQ(std::count_if(ox.begin(), ox.end(), [](int16_t v) { return std::abs(v) > 100; }), 0);
}

TEST(VrMvBudgetTest, ReduceGridMatchesPlainMedian) {
  // 和最直接的寫法（逐格取視窗、排序）比對，含格數除不盡的尺寸
  for (auto [gw, gh] : {std::pair<uint16_t, uint16_t> {360, 180}, {334, 171}, {46, 23}, {2, 1}}) {
    const auto f = gw >= 16 ? make_field(gw, gh, gw) : field_t {gw, gh, {5, 5}, {1, 2}};
    for (int l = 1; l < k_level_count; ++l) {
      const int s = k_levels[l].stride, win = k_levels[l].window;
      uint16_t w = 0, h = 0;
      std::vector<int16_t> ox, oy;
      ASSERT_TRUE(mv_codec::reduce_grid(gw, gh, f.x.data(), f.y.data(), s, win, w, h, ox, oy));
      const int ew = gw / 2, oew = w / 2;
      const auto first = [&](int o, int in, int out) {
        return static_cast<int>(std::floor(((2 * o + 1) * in / out - win + 1) / 2.0));
      };
      for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
          std::vector<int16_t> a, b;
          for (int j = 0; j < win; ++j) {
            for (int k = 0; k < win; ++k) {
              const int r = std::clamp(first(y, gh, h) + j, 0, gh - 1);
              const int c = std::clamp(first(x % oew, ew, oew) + k, 0, ew - 1) + x / oew * ew;
              const size_t i = static_cast<size_t>(r) * gw + c;
              if (f.x[i] || f.y[i]) {
                a.push_back(f.x[i]);
                b.push_back(f.y[i]);
              }
            }
          }
          std::sort(a.begin(), a.end());
          std::sort(b.begin(), b.end());
          const size_t n = static_cast<size_t>(win) * win;
          const bool agree = !a.empty() && a.back() - a.front() <= 8 && b.back() - b.front() <= 8;
          const bool moving = a.size() * 5 >= n * 2 || (agree && a.size() >= std::max<size_t>(3, n / 5));
          ASSERT_EQ(ox[static_cast<size_t>(y) * w + x], moving ? a[a.size() / 2] : 0) << gw << ' ' << l << ' ' << x << ',' << y;
          ASSERT_EQ(oy[static_cast<size_t>(y) * w + x], moving ? b[b.size() / 2] : 0) << gw << ' ' << l << ' ' << x << ',' << y;
        }
      }
    }
  }
  uint16_t w = 0, h = 0;
  std::vector<int16_t> o, p, z(8);
  EXPECT_FALSE(mv_codec::reduce_grid(3, 2, z.data(), z.data(), 2, 4, w, h, o, p));
  EXPECT_FALSE(mv_codec::reduce_grid(4, 2, z.data(), z.data(), 2, 11, w, h, o, p));
  EXPECT_FALSE(mv_codec::reduce_grid(4, 2, nullptr, z.data(), 2, 4, w, h, o, p));
}

TEST(VrMvBudgetTest, EveryLevelDecodesWithFlags) {
  for (auto [gw, gh] : {std::pair<uint16_t, uint16_t> {360, 180}, {334, 171}, {640, 360}, {16, 8}}) {
    const auto f = make_field(gw, gh, 3);
    for (int l = 0; l < k_level_count; ++l) {
      for (uint8_t flags : {k_flags, static_cast<uint8_t>(k_flags | mv_codec::k_flag_reset)}) {
        controller_t c;
        c.on_frame(l, 100, 0);  // 固定在第 l 級（碼率未知＝不限制）
        ASSERT_EQ(c.level(), l);
        std::vector<uint8_t> comp;
        uint16_t w = 0, h = 0;
        ASSERT_TRUE(mv_codec::encode_budgeted(c, 1000, gw, gh, flags, f.x.data(), f.y.data(), comp, w, h));
        EXPECT_LE(w, gw);
        check_decodes(comp, w, h, flags, l == 0 ? f.x.data() : nullptr, f.y.data());
      }
    }
  }
}

TEST(VrMvBudgetTest, ZeroAndExtremeFields) {
  const size_t n = 360 * 180;
  std::vector<int16_t> zero(n, 0), hi(n, 32766), mix(n);
  std::mt19937 rng {1};
  for (auto &v : mix) {
    v = static_cast<int16_t>(static_cast<int>(rng() % 65535) - 32767);
  }
  for (const auto *f : {&zero, &hi, &mix}) {
    controller_t c;
    int64_t now = 0;
    for (int i = 0; i < 5; ++i, now += k_frame_us) {
      c.set_rate(5000, 72, now);
      std::vector<uint8_t> comp;
      uint16_t w = 0, h = 0;
      ASSERT_TRUE(mv_codec::encode_budgeted(c, now, 360, 180, k_flags, f->data(), f->data(), comp, w, h));
      check_decodes(comp, w, h, k_flags);
    }
    if (f == &zero) {
      EXPECT_EQ(c.level(), 0);
    }
  }
}

TEST(VrMvBudgetTest, BusyFieldEndToEnd) {
  const auto f = make_field(360, 180, 11);
  controller_t c;
  int64_t now = 0;
  std::size_t total = 0;
  for (int i = 0; i < 144; ++i, now += k_frame_us) {
    c.set_rate(5000, 72, now);
    std::vector<uint8_t> comp;
    uint16_t w = 0, h = 0;
    ASSERT_TRUE(mv_codec::encode_budgeted(c, now, 360, 180, k_flags, f.x.data(), f.y.data(), comp, w, h));
    EXPECT_LE(comp.size(), c.frame_cap_bytes());
    total += i >= 72 ? comp.size() : 0;
  }
  EXPECT_LE(total * 8 / 1000, 990u);  // 第二秒：≤ 0.9 Mbps ＋ 10%
}

TEST(VrMvBudget, DenseCapUsesCoarserGridWithoutFlapping) {
  // §VR-MV-PARALLAX：碼率不限時，整張都在動的向量改用 1/16，而且一直動就不來回換；安靜下來之後回到 1/8
  mv_budget::controller_t c;
  c.set_dense_cap(mv_budget::k_dense_cap_bytes);
  c.set_rate(80000, 72, 0);
  int64_t now = 0;
  const auto feed = [&](std::size_t full, int pictures) {
    for (int i = 0; i < pictures; ++i, now += 13'889) {
      c.set_rate(80000, 72, now);
      int lvl = c.level();
      std::size_t bytes = lvl == 0 ? full : full * 29 / 100;
      if (const int next = c.fallback_level(lvl, bytes); next >= 0) {
        lvl = next;
        bytes = full * 29 / 100;
      }
      EXPECT_LE(lvl, 1);
      c.on_frame(lvl, bytes, now);
    }
  };
  feed(3000, 200);
  EXPECT_EQ(c.level(), 0);
  feed(22000, 1500);
  EXPECT_EQ(c.level(), 1);
  EXPECT_LE(c.switches(), 1u);
  feed(3000, 400);
  EXPECT_EQ(c.level(), 0);
}
