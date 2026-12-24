/**
 * @file tests/unit/test_vr_mv_line.cpp
 * @brief 主機向量估計的細線候選格與 1/4 格細搜單元測試（純 CPU，不依賴 Qt／SDL／網路）。
 */
#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include <src/platform/linux/vr_mv_est_core.h>

namespace {
  constexpr int kW = 32, kH = 32;
  constexpr int kL4W = kW / 2, kL4H = kH / 2;

  std::vector<float> flat(float v = 0.4f) {
    return std::vector<float>((size_t) kW * kH, v);
  }

  std::vector<float> down2(const std::vector<float> &l3) {
    std::vector<float> l4((size_t) kL4W * kL4H, 0.f);
    for (int y = 0; y < kL4H; ++y) {
      for (int x = 0; x < kL4W; ++x) {
        l4[(size_t) y * kL4W + x] = viple_mv_down2(l3.data(), kW, x, y);
      }
    }
    return l4;
  }
}  // namespace

TEST(VrMvLine, CandidateNeedsCoherentRidgeAndLowLocalNoise) {
  auto l3 = flat();
  // A coherent 1-cell-high bright ridge: every column in a 5-column span is brighter than rows above/below.
  for (int x = 4; x < 12; ++x) {
    l3[(size_t) 10 * kW + x] += 0.02f;
  }
  EXPECT_TRUE(viple_mv_line_candidate(l3.data(), kW, kH, 8, 10));
  EXPECT_FALSE(viple_mv_line_candidate(l3.data(), kW, kH, 8, 14));  // flat background

  // An isolated bright spike is not a line candidate: its 5-column average ridge is too small.
  auto spike = flat();
  spike[(size_t) 10 * kW + 8] += 0.03f;
  EXPECT_FALSE(viple_mv_line_candidate(spike.data(), kW, kH, 8, 10));

  // The 2x local-noise gate rejects the same ridge when rows two cells away are rough.
  auto noisy = l3;
  for (int x = 0; x < kW; ++x) {
    const float n = (x & 1) ? 0.02f : -0.02f;
    noisy[(size_t) 8 * kW + x] += n;
    noisy[(size_t) 12 * kW + x] += n;
  }
  EXPECT_FALSE(viple_mv_line_candidate(noisy.data(), kW, kH, 8, 10));
}

TEST(VrMvLine, DenseNoisyTextureIsCappedFromFineSearch) {
  // A strong ridge on a rough background: the 2x local-noise test alone would pass it,
  // but the local-noise cap keeps dense textured cells from doing the quarter-grid search.
  auto l3 = flat();
  for (int x = 0; x < kW; ++x) {
    l3[(size_t) 10 * kW + x] += 0.12f;
    const float n = (x & 1) ? 0.025f : -0.025f;
    l3[(size_t) 8 * kW + x] += n;
    l3[(size_t) 12 * kW + x] += n;
  }
  EXPECT_GT(viple_mv_line_ridge(l3.data(), kW, kH, 8, 10), 0.10f);
  EXPECT_GT(viple_mv_local_noise(l3.data(), kW, kH, 8, 10), 0.02f);
  EXPECT_FALSE(viple_mv_line_candidate(l3.data(), kW, kH, 8, 10));
}

TEST(VrMvLine, CandidateFollowsSlightSlope) {
  // A 10-degree staircase line in the 1/8 luma grid: pick a column where the 5-column window stays on one row.
  auto l3 = flat();
  const double slope = std::tan(10.0 * 3.141592653589793 / 180.0);
  int rows[kW];
  for (int x = 0; x < kW; ++x) {
    const double px = (x + 0.5) * 8.0;
    const double y = 12.0 * 8.0 + slope * (px - 16.0 * 8.0);
    rows[x] = (int) std::floor(y / 8.0);
  }
  for (int x = 0; x < kW; ++x) {
    l3[(size_t) rows[x] * kW + x] += 0.02f;
  }
  bool checked = false;
  for (int x = 2; x < kW - 2; ++x) {
    if (rows[x - 2] == rows[x] && rows[x + 2] == rows[x]) {
      EXPECT_TRUE(viple_mv_line_candidate(l3.data(), kW, kH, x, rows[x]));
      checked = true;
      break;
    }
  }
  EXPECT_TRUE(checked);
}

TEST(VrMvLine, QuarterGridRefinesFaintLineToSubCellShift) {
  // Background is flat; a faint one-cell triangular ridge moves 1.5 L3 cells down in cur.
  // The baseline integer grid cannot represent -1.5 and rejects the shift under the confidence gate;
  // the quarter-grid path accepts it and lands near -1.5.
  auto prev = flat();
  auto cur = flat();
  const int y0 = 7;
  const float amp = 0.07f;
  for (int y = 0; y < kH; ++y) {
    for (int x = 0; x < kW; ++x) {
      const float dp = 1.f - std::fabs((float) y - (float) y0);
      const float dc = 1.f - std::fabs((float) y - ((float) y0 + 1.5f));
      if (dp > 0.f) {
        prev[(size_t) y * kW + x] += amp * dp;
      }
      if (dc > 0.f) {
        cur[(size_t) y * kW + x] += amp * dc;
      }
    }
  }
  const auto l4p = down2(prev);
  const auto l4c = down2(cur);
  viple_mv_params_t p {kW, kH, kL4W, kL4H, kW, kH, 1, 1, 0.5f, 0.5f, 2.4f, 2.4f, 0.f, 0.f, 0.f};
  std::vector<viple_mv_flow_t> flow4((size_t) kL4W * kL4H);
  for (int y = 0; y < kL4H; ++y) {
    for (int x = 0; x < kL4W; ++x) {
      flow4[(size_t) y * kL4W + x] = viple_mv_search4(p, l4c.data(), l4p.data(), x, y);
    }
  }
  const int lx = 16, ly = y0 + 1;
  ASSERT_TRUE(viple_mv_line_candidate(cur.data(), kW, kH, lx, ly));
  const auto f = viple_mv_refine3(p, cur.data(), prev.data(), flow4.data(), lx, ly);
  EXPECT_NEAR(f.y, -1.5f, 0.2f);
  EXPECT_LT(f.best, 0.10f);
}

TEST(VrMvLine, FlatBackgroundStaysZero) {
  const auto prev = flat();
  const auto cur = flat();
  const auto l4 = down2(prev);
  viple_mv_params_t p {kW, kH, kL4W, kL4H, kW, kH, 1, 1, 0.5f, 0.5f, 2.4f, 2.4f, 0.f, 0.f, 0.f};
  std::vector<viple_mv_flow_t> flow4((size_t) kL4W * kL4H);
  for (int y = 0; y < kL4H; ++y) {
    for (int x = 0; x < kL4W; ++x) {
      flow4[(size_t) y * kL4W + x] = viple_mv_search4(p, l4.data(), l4.data(), x, y);
    }
  }
  const auto f = viple_mv_refine3(p, cur.data(), prev.data(), flow4.data(), 16, 16);
  EXPECT_FLOAT_EQ(f.x, 0.f);
  EXPECT_FLOAT_EQ(f.y, 0.f);
}
