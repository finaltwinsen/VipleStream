/**
 * @file tests/unit/test_dualgpu_vrs_map.cpp
 * @brief 異色瞳不對稱：清晰區的中心要落在弱卡畫的那隻眼，並排時不可以碰到另一眼。
 */
#include "../tests_common.h"

#include <limits>

#include "../../tools/linux_vr/dualgpu/viple_layer_spirv_ms.h"
#include "../../tools/linux_vr/dualgpu/viple_layer_vrs_map.h"

TEST(DualGpuVrsMap, WholeEyeIsCentred) {
  EXPECT_NEAR(vrsmap::radius(1000, 500, 2000, 1000, vrsmap::whole), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 500, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(1000, 0, 2000, 1000, vrsmap::whole), 1.0f, 1e-5f);
}

TEST(DualGpuVrsMap, SideBySideUsesTheRightHalf) {
  EXPECT_NEAR(vrsmap::radius(3000, 1000, 4000, 2000, vrsmap::right_half), 0.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(4000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);
  EXPECT_NEAR(vrsmap::radius(2000, 1000, 4000, 2000, vrsmap::right_half), 1.0f, 1e-5f);  // 中線右側：右眼的左緣
  for (float x = 0; x < 2000; x += 50) {
    EXPECT_EQ(vrsmap::radius(x, 10, 4000, 2000, vrsmap::right_half), 0.0f) << x;  // 左眼維持 1x1
  }
}

TEST(DualGpuVrsMap, RightHalfMatchesASeparateEye) {
  for (float x = 5; x < 2000; x += 97) {
    for (float y = 5; y < 2000; y += 113) {
      EXPECT_NEAR(vrsmap::radius(2000 + x, y, 4000, 2000, vrsmap::right_half), vrsmap::radius(x, y, 2000, 2000, vrsmap::whole), 1e-4f);
    }
  }
}

TEST(DualGpuVrsMap, SampleCapOnlyLowers) {
  EXPECT_EQ(vrsmap::cap_samples(8, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(4, 4), 4u);
  EXPECT_EQ(vrsmap::cap_samples(2, 4), 2u);
  EXPECT_EQ(vrsmap::cap_samples(1, 4), 1u);
  EXPECT_EQ(vrsmap::cap_samples(8, 0), 8u);
}

TEST(DualGpuVrsMap, CapSettingAcceptsOnlyTwoAndFour) {
  EXPECT_EQ(vrsmap::parse_cap("4"), 4u);
  EXPECT_EQ(vrsmap::parse_cap("2"), 2u);
  for (const char *v : {"", "0", "1", "8", "16", "off", "4x", "24"}) {
    EXPECT_EQ(vrsmap::parse_cap(v), 0u) << v;
  }
  EXPECT_EQ(vrsmap::parse_cap(nullptr), 0u);
}

namespace {
  constexpr uint32_t op(uint32_t code, uint32_t words) {
    return words << 16 | code;
  }

  /// 一個函式裡一筆影像讀取：mask 決定有哪些運算元，取樣編號是最後一個（id 50）
  std::vector<uint32_t> module_with_fetch(uint32_t code, uint32_t mask, std::vector<uint32_t> before, bool with_int) {
    std::vector<uint32_t> w {vrsspv::kMagic, 0x10300, 0, 100, 0};
    if (with_int) w.insert(w.end(), {op(21, 4), 7, 32, 1});
    w.insert(w.end(), {op(54, 5), 1, 2, 0, 3, op(248, 2), 4});
    before.push_back(50);
    w.insert(w.end(), {op(code, (uint32_t) (6 + before.size())), 10, 11, 12, 13, mask});
    w.insert(w.end(), before.begin(), before.end());
    w.insert(w.end(), {op(253, 1), op(56, 1)});
    return w;
  }
}  // namespace

TEST(DualGpuSpirvMs, WrapsTheSampleNumberOnly) {
  for (uint32_t code : {95u, 98u, 313u, 320u}) {
    std::vector<uint32_t> out;
    const auto in = module_with_fetch(code, 0x40, {}, true);
    ASSERT_TRUE(vrsspv::ms_wrap(in.data(), in.size(), 4, out));
    EXPECT_EQ(out.size(), in.size() + 4 + 5);
    EXPECT_EQ(out[3], 102u);
    // 型別之後、函式之前多一個常數 3
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + 9, out.begin() + 13), (std::vector<uint32_t> {op(43, 4), 7, 100, 3}));
    const size_t at = 13 + 7;
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + at, out.begin() + at + 5), (std::vector<uint32_t> {op(199, 5), 7, 101, 50, 100}));
    EXPECT_EQ(std::vector<uint32_t>(out.begin() + at + 5, out.begin() + at + 12), (std::vector<uint32_t> {op(code, 7), 10, 11, 12, 13, 0x40, 101}));
  }
}

TEST(DualGpuSpirvMs, FindsTheSampleAfterOtherOperands) {
  std::vector<uint32_t> out;
  const auto a = module_with_fetch(95, 0x42, {60}, true);  // Lod
  ASSERT_TRUE(vrsspv::ms_wrap(a.data(), a.size(), 2, out));
  EXPECT_EQ(out[out.size() - 4], 60u);
  EXPECT_EQ(out[out.size() - 3], 101u);
  const auto b = module_with_fetch(95, 0x4c, {60, 61, 62}, true);  // Grad（兩個）＋ConstOffset
  ASSERT_TRUE(vrsspv::ms_wrap(b.data(), b.size(), 2, out));
  EXPECT_EQ(out[out.size() - 4], 62u);
  EXPECT_EQ(out[out.size() - 3], 101u);
}

TEST(DualGpuSpirvMs, AddsAnIntegerTypeWhenMissing) {
  std::vector<uint32_t> out;
  const auto in = module_with_fetch(95, 0x40, {}, false);
  ASSERT_TRUE(vrsspv::ms_wrap(in.data(), in.size(), 4, out));
  EXPECT_EQ(std::vector<uint32_t>(out.begin() + 5, out.begin() + 13), (std::vector<uint32_t> {op(21, 4), 100, 32, 0, op(43, 4), 100, 101, 3}));
}

TEST(DualGpuSpirvMs, LeavesOtherModulesAlone) {
  std::vector<uint32_t> out;
  const auto lod = module_with_fetch(95, 0x2, {}, true);
  EXPECT_FALSE(vrsspv::ms_wrap(lod.data(), lod.size(), 4, out));
  const auto ms = module_with_fetch(95, 0x40, {}, true);
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size() - 3, 4, out));  // 截斷
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size(), 0, out));
  EXPECT_FALSE(vrsspv::ms_wrap(ms.data(), ms.size(), 3, out));
  EXPECT_FALSE(vrsspv::ms_wrap(nullptr, 0, 4, out));
}

TEST(DualGpuSpirvMs, RecognisesDiscard) {
  auto w = module_with_fetch(95, 0x40, {}, true);
  EXPECT_FALSE(vrsspv::discards(w.data(), w.size()));
  for (uint32_t code : {252u, 4416u, 5380u}) {
    auto k = w;
    k.insert(k.end() - 2, op(code, 1));
    EXPECT_TRUE(vrsspv::discards(k.data(), k.size())) << code;
  }
}

TEST(DualGpuVrsMap, GazeGridShapeAndConstants) {
  EXPECT_EQ(vrsmap::kGridN, 9);
  EXPECT_EQ(vrsmap::kGridCount, 81);
  EXPECT_NEAR(vrsmap::kGridHalf, 0.6f, 1e-6f);
  EXPECT_NEAR(vrsmap::kGridStep, 0.15f, 1e-6f);
  EXPECT_NEAR(vrsmap::kQuantDiag, 0.09f * std::sqrt(2.0f), 1e-6f);
  EXPECT_NEAR(vrsmap::grid_pos(0), -0.6f, 1e-6f);
  EXPECT_NEAR(vrsmap::grid_pos(4), 0.0f, 1e-6f);
  EXPECT_NEAR(vrsmap::grid_pos(8), 0.6f, 1e-6f);
  EXPECT_EQ(vrsmap::grid_nearest(-9.0f), 0);
  EXPECT_EQ(vrsmap::grid_nearest(9.0f), 8);
  EXPECT_EQ(vrsmap::grid_nearest(0.0f), 4);
  EXPECT_EQ(vrsmap::grid_nearest(-0.075f), 4);  // 4/5 格線的左側
  EXPECT_EQ(vrsmap::grid_nearest(0.0751f), 5);
  EXPECT_EQ(vrsmap::grid_layer(0, 0), 1);
  EXPECT_EQ(vrsmap::grid_layer(8, 8), 81);
}

TEST(DualGpuVrsMap, GazeClearRegionAlwaysContainsGazeDisc) {
  // 整張畫面 NDC ±1 都掃：視線落在任何位置，選到那一格的 1x1 區都要包含視線周圍 0.3
  const uint32_t w = 20000, h = 20000;
  for (int i = 1; i <= 7; ++i) {
    for (int j = 1; j <= 7; ++j) {
      EXPECT_NEAR(vrsmap::cell_quant_error(i, j), vrsmap::kQuantDiag, 1e-6f);
    }
  }
  EXPECT_NEAR(vrsmap::widen_radius(0.3f), 0.3f + vrsmap::kQuantDiag, 1e-6f);
  for (float gy = -1.0f; gy <= 1.0001f; gy += 0.025f) {
    for (float gx = -1.0f; gx <= 1.0001f; gx += 0.025f) {
      const int ix = vrsmap::grid_nearest(gx), iy = vrsmap::grid_nearest(gy);
      const float cx = vrsmap::grid_pos(ix), cy = vrsmap::grid_pos(iy);
      const float q = std::hypot(gx - cx, gy - cy);
      EXPECT_LE(q, vrsmap::cell_quant_error(ix, iy) + 1e-5f) << gx << "," << gy;
      const float clear = vrsmap::widen_radius_cell(0.3f, ix, iy);
      for (int k = 0; k < 16; ++k) {
        const float a = static_cast<float>(k) * 0.3926990817f;
        const float px = gx + 0.3f * std::cos(a), py = gy + 0.3f * std::sin(a);
        const float r = vrsmap::radius_at(10000.0f + px * 10000.0f, 10000.0f + py * 10000.0f, w, h, vrsmap::whole, cx, cy);
        EXPECT_LE(r, clear + 1e-4f) << gx << "," << gy << " k=" << k << " cell=" << ix << "," << iy;
      }
      const float r0 = vrsmap::radius_at(10000.0f + gx * 10000.0f, 10000.0f + gy * 10000.0f, w, h, vrsmap::whole, cx, cy);
      EXPECT_LE(r0, clear + 1e-4f);
    }
  }
}

TEST(DualGpuVrsMap, GazeSideBySideOnlyRightHalf) {
  const uint32_t w = 4000, h = 2000;
  for (float gx = -0.6f; gx <= 0.6001f; gx += 0.15f) {
    for (float gy = -0.6f; gy <= 0.6001f; gy += 0.15f) {
      for (float x = 5; x < 2000; x += 197) {
        EXPECT_EQ(vrsmap::radius_at(x, 1000, w, h, vrsmap::right_half, gx, gy), 0.0f);
      }
      for (float x = 5; x < 2000; x += 197) {
        for (float y = 5; y < 2000; y += 211) {
          EXPECT_NEAR(vrsmap::radius_at(2000 + x, y, w, h, vrsmap::right_half, gx, gy),
            vrsmap::radius_at(x, y, 2000, 2000, vrsmap::whole, gx, gy), 1e-4f);
        }
      }
    }
  }
  EXPECT_NEAR(vrsmap::radius_at(3000, 1000, w, h, vrsmap::right_half, 0.2f, -0.1f), 0.2236068f, 1e-4f);
}

// 視線慢慢移時因為遲滯會停在舊格子上：清晰範圍仍然要包含視線周圍（用真正的選格，不是最近的格點）
TEST(DualGpuVrsMap, GazeClearRegionHoldsWithHysteresis) {
  int ix = -1, iy = -1;
  uint32_t rng = 12345;
  float x = 0, y = 0;
  float worst = 0;
  for (int n = 0; n < 200000; ++n) {
    rng = rng * 1664525u + 1013904223u;
    x += (static_cast<float>(rng >> 16 & 0xff) - 127.5f) * 2e-4f;
    y += (static_cast<float>(rng >> 24) - 127.5f) * 2e-4f;
    x = std::min(1.0f, std::max(-1.0f, x)), y = std::min(1.0f, std::max(-1.0f, y));
    vrsmap::grid_pick(x, y, ix, iy);
    const float q = std::hypot(x - vrsmap::grid_pos(ix), y - vrsmap::grid_pos(iy));
    ASSERT_LE(q + 0.3f, vrsmap::widen_radius_cell(0.3f, ix, iy) + 1e-5f) << x << "," << y;
    if (ix > 0 && ix < 8 && iy > 0 && iy < 8) worst = std::max(worst, q);
  }
  EXPECT_GT(worst, vrsmap::kGridStep * 0.5f * 1.4142f);  // 真的走到超過半格的情況，測試才有意義
}

TEST(DualGpuVrsMap, GazeGridHysteresisDoesNotChatter) {
  int ix = -1, iy = -1;
  vrsmap::grid_pick(0.0f, 0.0f, ix, iy);
  ASSERT_EQ(ix, 4);
  ASSERT_EQ(iy, 4);
  // 格線在 0.075：在格線兩側小抖動不可以來回換
  for (float x : {0.070f, 0.080f, 0.072f, 0.079f, 0.065f, 0.080f}) {
    vrsmap::grid_pick(x, 0.0f, ix, iy);
    EXPECT_EQ(ix, 4) << x;
  }
  vrsmap::grid_pick(0.091f, 0.0f, ix, iy);
  EXPECT_EQ(ix, 5);
  // 換到 5 之後，回到 0.15-0.09=0.06 以前都維持在 5
  for (float x : {0.085f, 0.075f, 0.061f}) {
    vrsmap::grid_pick(x, 0.0f, ix, iy);
    EXPECT_EQ(ix, 5) << x;
  }
  vrsmap::grid_pick(0.059f, 0.0f, ix, iy);
  EXPECT_EQ(ix, 4);
  // y 軸與斜向也各有遲滯
  vrsmap::grid_pick(0.0f, 0.091f, ix, iy);
  EXPECT_EQ(iy, 5);
  vrsmap::grid_pick(0.091f, 0.091f, ix, iy);
  EXPECT_EQ(ix, 5);
  EXPECT_EQ(iy, 5);
}

TEST(DualGpuVrsMap, GazeTanToNdcHandlesAsymmetricFov) {
  float nx = 0, ny = 0;
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_NEAR(nx, 0.0f, 1e-6f);
  EXPECT_NEAR(ny, 0.0f, 1e-6f);
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.5f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_NEAR(nx, 0.5f, 1e-6f);  // x 右正
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.0f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_NEAR(ny, -0.5f, 1e-6f);  // y 下正：往上看是負的
  // left 0.5、right 1.5、up 0.75、down 1.25：光軸不在畫面正中央
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.0f, 0.0f, 0.5f, 1.5f, 0.75f, 1.25f, &nx, &ny));
  EXPECT_NEAR(nx, -0.5f, 1e-6f);
  EXPECT_NEAR(ny, -0.25f, 1e-6f);
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.5f, 0.0f, 0.5f, 1.5f, 0.75f, 1.25f, &nx, &ny));
  EXPECT_NEAR(nx, 0.0f, 1e-6f);
  ASSERT_TRUE(vrsmap::tan_to_ndc(1.5f, 0.0f, 0.5f, 1.5f, 0.75f, 1.25f, &nx, &ny));
  EXPECT_NEAR(nx, 1.0f, 1e-6f);
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.0f, 0.75f, 0.5f, 1.5f, 0.75f, 1.25f, &nx, &ny));
  EXPECT_NEAR(ny, -1.0f, 1e-6f);
  ASSERT_TRUE(vrsmap::tan_to_ndc(0.0f, -1.25f, 0.5f, 1.5f, 0.75f, 1.25f, &nx, &ny));
  EXPECT_NEAR(ny, 1.0f, 1e-6f);
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  EXPECT_FALSE(vrsmap::tan_to_ndc(nan, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_FALSE(vrsmap::tan_to_ndc(0.0f, inf, 1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_FALSE(vrsmap::tan_to_ndc(0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
  EXPECT_FALSE(vrsmap::tan_to_ndc(0.0f, 0.0f, -1.0f, 1.0f, 1.0f, 1.0f, &nx, &ny));
}

TEST(DualGpuVrsMap, GazeRadiusWidensAndLevels) {
  EXPECT_NEAR(vrsmap::widen_radius(0.3f), 0.3f + vrsmap::kQuantDiag, 1e-6f);
  EXPECT_NEAR(vrsmap::widen_radius(0.6f), 0.6f + vrsmap::kQuantDiag, 1e-6f);
  const float c = 0.3f + vrsmap::kQuantDiag, ring = 0.15f;
  EXPECT_EQ(vrsmap::level_for(c - 0.001f, c, ring, 3), 0);
  EXPECT_EQ(vrsmap::level_for(c, c, ring, 3), 1);
  EXPECT_EQ(vrsmap::level_for(c + ring, c, ring, 3), 2);
  EXPECT_EQ(vrsmap::level_for(c + 2 * ring, c, ring, 3), 3);
  EXPECT_EQ(vrsmap::level_for(c + 2 * ring, c, ring, 1), 1);
}

TEST(DualGpuVrsMap, GazeStateHoldsThenFallsBackAndRecovers) {
  vrsmap::gaze_state_t s;
  auto st = vrsmap::gaze_step(s, false, 0.0f, 0.0f, 0, 1000);
  EXPECT_FALSE(st.use_gaze);  // 從來沒有有效視線：直接中央那張
  EXPECT_EQ(st.layer, 0);
  EXPECT_FALSE(st.fell_back);

  const int64_t t0 = 1'000'000'000LL;
  st = vrsmap::gaze_step(s, true, 0.2f, -0.1f, t0, t0);
  ASSERT_TRUE(st.use_gaze);
  EXPECT_TRUE(st.valid);
  EXPECT_EQ(st.layer, vrsmap::grid_layer(5, 3));

  // 250 ms 內仍然有效
  st = vrsmap::gaze_step(s, true, 0.2f, -0.1f, t0, t0 + 250'000'000LL);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_TRUE(st.valid);

  // 超過 250 ms：先開始維持最後位置（不算失效退回）
  const int64_t stale = t0 + 250'000'001LL;
  st = vrsmap::gaze_step(s, true, 0.2f, -0.1f, t0, stale);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_EQ(st.layer, vrsmap::grid_layer(5, 3));
  EXPECT_FALSE(st.fell_back);

  st = vrsmap::gaze_step(s, true, 0.2f, -0.1f, t0, stale + 299'999'999LL);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_EQ(st.layer, vrsmap::grid_layer(5, 3));
  EXPECT_FALSE(st.fell_back);

  st = vrsmap::gaze_step(s, true, 0.2f, -0.1f, t0, stale + 300'000'000LL);
  EXPECT_FALSE(st.use_gaze);
  EXPECT_EQ(st.layer, 0);
  EXPECT_TRUE(st.fell_back);
  EXPECT_EQ(s.fallbacks, 1u);

  // 恢復有效：立刻回到視線層
  const int64_t rec = stale + 400'000'000LL;
  st = vrsmap::gaze_step(s, true, -0.35f, 0.3f, rec, rec);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_TRUE(st.valid);
  EXPECT_EQ(st.layer, vrsmap::grid_layer(vrsmap::grid_nearest(-0.35f), vrsmap::grid_nearest(0.3f)));
  EXPECT_EQ(s.fallbacks, 1u);

  // 閉眼（旗標失效）：立即進入 300 ms 維持，之後退回
  st = vrsmap::gaze_step(s, false, 0.0f, 0.0f, rec, rec + 1);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_EQ(st.layer, vrsmap::grid_layer(2, 6));
  EXPECT_FALSE(st.fell_back);
  st = vrsmap::gaze_step(s, false, 0.0f, 0.0f, rec, rec + 1 + 300'000'000LL);
  EXPECT_FALSE(st.use_gaze);
  EXPECT_EQ(st.layer, 0);
  EXPECT_EQ(s.fallbacks, 2u);
  EXPECT_EQ(s.valid_frames, 3u);
  EXPECT_EQ(s.frames, 9u);
}

TEST(DualGpuVrsMap, GazeStateRejectsNaNAndKeepsPosition) {
  vrsmap::gaze_state_t s;
  const int64_t t0 = 5'000'000'000LL;
  auto st = vrsmap::gaze_step(s, true, 0.1f, 0.2f, t0, t0);
  ASSERT_TRUE(st.use_gaze);
  const int layer = st.layer;
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  // 新樣本帶 NaN／Inf：不可以污染位置，維持最後一格，300 ms 後退回
  st = vrsmap::gaze_step(s, true, nan, 0.2f, t0 + 10, t0 + 10);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_EQ(st.layer, layer);
  st = vrsmap::gaze_step(s, true, 0.1f, inf, t0 + 20, t0 + 10 + 300'000'000LL);
  EXPECT_FALSE(st.use_gaze);
  EXPECT_EQ(st.layer, 0);
  EXPECT_EQ(s.fallbacks, 1u);
  // 恢復後有效幀就可以回來
  const int64_t t1 = t0 + 1'000'000'000LL;
  st = vrsmap::gaze_step(s, true, 0.1f, 0.2f, t1, t1);
  EXPECT_TRUE(st.use_gaze);
  EXPECT_EQ(st.layer, layer);
}
