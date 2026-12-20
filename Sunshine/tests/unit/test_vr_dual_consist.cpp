/**
 * @file tests/unit/test_vr_dual_consist.cpp
 * @brief Test §VR-DUAL-CONSIST：src/vr/vr_dual_consist.h 的兩眼縮圖比對（亮度比、容許水平位移的相關係數、
 *        單眼全黑／全單色）與警告／摘要狀態機。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <vector>

// local imports
#include <src/vr/vr_dual_consist.h>

namespace {

  using vr::compat::thumb_t;

  // 有結構的測試圖：斜向漸層＋幾塊方格，避免相關係數碰到常數影像
  thumb_t pattern(int shift = 0, double gain = 1.0) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        const int sx = (x + shift + vr::compat::kThumbEdge) % vr::compat::kThumbEdge;
        int v = 16 + (sx * 3 + y * 2) % 180;
        if (((sx / 8) + (y / 8)) % 3 == 0) {
          v = 220 - (sx + y) % 40;
        }
        const int out = static_cast<int>(v * gain + 0.5);
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(out > 255 ? 255 : (out < 0 ? 0 : out));
      }
    }
    return t;
  }

  uint32_t hash_u32(uint32_t x, uint32_t y, uint32_t seed) {
    uint32_t h = x * 374761393u + y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
  }

  /// Pixel Dungeon 這種高頻場景的縮圖：1 px 細紋＋4×4 方塊，避免週期性圖案。
  thumb_t hf_pattern(uint32_t seed) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        const uint32_t fine = hash_u32(static_cast<uint32_t>(x), static_cast<uint32_t>(y), seed) % 150u;
        const uint32_t block = hash_u32(static_cast<uint32_t>(x / 4), static_cast<uint32_t>(y / 4), seed + 77u) % 90u;
        const int v = 30 + static_cast<int>(fine) + static_cast<int>(block);
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(std::min(255, v));
      }
    }
    return t;
  }

  uint8_t sample_bilinear(const thumb_t &src, double x, double y) {
    x = std::clamp(x, 0.0, static_cast<double>(vr::compat::kThumbEdge - 1));
    y = std::clamp(y, 0.0, static_cast<double>(vr::compat::kThumbEdge - 1));
    const int x0 = static_cast<int>(x);
    const int y0 = static_cast<int>(y);
    const int x1 = std::min(x0 + 1, vr::compat::kThumbEdge - 1);
    const int y1 = std::min(y0 + 1, vr::compat::kThumbEdge - 1);
    const double fx = x - x0;
    const double fy = y - y0;
    auto at = [&](int px, int py) {
      return static_cast<double>(src[static_cast<std::size_t>(py) * vr::compat::kThumbEdge + px]);
    };
    return static_cast<uint8_t>(at(x0, y0) * (1.0 - fx) * (1.0 - fy) + at(x1, y0) * fx * (1.0 - fy) +
                                at(x0, y1) * (1.0 - fx) * fy + at(x1, y1) * fx * fy + 0.5);
  }

  /// 純 1 px 雜訊（每個像素獨立）：位移 2 px 後強度區塊相關會很低，但梯度區塊在區塊內找得到那個位移。
  thumb_t noise_pattern(uint32_t seed) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(30 + hash_u32(static_cast<uint32_t>(x), static_cast<uint32_t>(y), seed) % 200u);
      }
    }
    return t;
  }

  /// 右眼的其中幾個 16×16 區塊往右平移 2 px（正常畫面的局部視差），其餘不動。
  thumb_t shift_some_blocks(const thumb_t &src, std::initializer_list<int> block_x) {
    thumb_t out = src;
    for (const int bx : block_x) {
      for (int y = 0; y < 16; ++y) {
        for (int x = bx; x < bx + 16; ++x) {
          const std::size_t i = static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x;
          const int sx = std::max(0, x - 2);
          out[i] = src[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + sx];
        }
      }
    }
    return out;
  }

  /// 右眼往右平移 dx 個縮圖像素；scale＞1＝內容放大（視野縮小）。
  thumb_t warp(const thumb_t &src, double scale = 1.0, double dx = 0.0, uint32_t noise_seed = 0) {
    thumb_t out {};
    constexpr double c = (vr::compat::kThumbEdge - 1) / 2.0;
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        const double sx = (x - c) / scale + c - dx;
        const double sy = (y - c) / scale + c;
        int v = sample_bilinear(src, sx, sy);
        if (noise_seed != 0) {
          v += static_cast<int>(hash_u32(static_cast<uint32_t>(x), static_cast<uint32_t>(y), noise_seed) % 5u) - 2;
        }
        out[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(std::clamp(v, 0, 255));
      }
    }
    return out;
  }

  /// 左半與右半各自平移不同量（前景／背景不同深度的視差）。正常畫面，不應該被判成結構不同。
  thumb_t depth_parallax(const thumb_t &src, int left_dx, int right_dx) {
    const auto a = warp(src, 1.0, left_dx);
    const auto b = warp(src, 1.0, right_dx);
    thumb_t out {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x;
        out[i] = x < vr::compat::kThumbEdge / 2 ? a[i] : b[i];
      }
    }
    return out;
  }

}  // namespace

TEST(VrDualConsist, IdenticalEyesAreOk) {
  const auto l = pattern();
  const auto c = vr::compat::compare_thumbs(l, l);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_NEAR(c.ratio, 1.0, 0.01);
  EXPECT_GT(c.corr, 0.99);
  EXPECT_EQ(c.shift, 0);
}

TEST(VrDualConsist, DarkEyeIsRatio) {
  // 右眼平均亮度只有左眼約一半（ACC 的 27 對 51）
  const auto l = pattern(0, 1.0);
  const auto r = pattern(0, 0.5);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ratio);
  EXPECT_LT(c.ratio, 0.7);
}

TEST(VrDualConsist, HorizontalDisparityIsTolerated) {
  // 右眼往右位移 3 個縮圖像素（≈ 2160 的 100 px 視差）：相關係數仍要高
  const auto l = pattern(0);
  const auto r = pattern(3);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_EQ(c.shift, -3);  // 位移方向：右眼內容往右＝把右眼往左對回去
  EXPECT_GT(c.corr, 0.9);
}

TEST(VrDualConsist, GrayscaleEyeAgainstContentIsUniform) {
  thumb_t flat {};
  flat.fill(120);
  const auto l = pattern();
  const auto c = vr::compat::compare_thumbs(l, flat);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::one_eye_uniform);
}

TEST(VrDualConsist, BlackEyeAgainstContentIsBlack) {
  thumb_t black {};
  black.fill(16);
  const auto l = pattern();
  const auto c1 = vr::compat::compare_thumbs(l, black);
  EXPECT_EQ(c1.status, vr::compat::consist_status_e::one_eye_black);
  // 兩眼都黑＝載入畫面，不算不一致
  const auto c2 = vr::compat::compare_thumbs(black, black);
  EXPECT_EQ(c2.status, vr::compat::consist_status_e::ok);
}

TEST(VrDualConsist, TrackerWarnsOncePerBadStreakAndSummarisesEveryTenSeconds) {
  vr::compat::consist_tracker_t t;
  vr::compat::consist_limits_t lim;
  lim.warn_after = 5;
  vr::compat::consist_sample_t bad;
  bad.ok = false;
  bad.ratio = 0.53;
  bad.status = vr::compat::consist_status_e::ratio;
  vr::compat::consist_sample_t good;
  good.ok = true;
  good.ratio = 1.0;
  good.corr = 0.98;

  int warnings = 0;
  int summaries = 0;
  int64_t now = 0;
  for (int i = 0; i < 12; i++) {
    bad.now_ms = now;
    good.now_ms = now;
    const auto r = t.on_sample(i < 6 ? bad : good, lim);
    warnings += r.log_warning ? 1 : 0;
    summaries += r.log_summary ? 1 : 0;
    now += 2000;
  }
  EXPECT_EQ(warnings, 1);  // 連續 6 次不一致只印一次
  EXPECT_EQ(t.warnings, 1u);
  EXPECT_TRUE(t.any_warning);
  EXPECT_GE(summaries, 1);
  EXPECT_EQ(t.samples, 12u);
  EXPECT_EQ(t.bad_samples, 6u);
  EXPECT_STREQ(vr::compat::consist_outcome_name(t.any_warning, t.any_bad), "bad");
}

TEST(VrDualConsist, TrackerReportsSporadicBadAsWarnOnly) {
  vr::compat::consist_tracker_t t;
  vr::compat::consist_limits_t lim;
  lim.warn_after = 5;
  vr::compat::consist_sample_t bad;
  bad.ok = false;
  bad.status = vr::compat::consist_status_e::structure;
  vr::compat::consist_sample_t good;
  good.ok = true;
  int64_t now = 0;
  for (int i = 0; i < 3; i++) {
    bad.now_ms = good.now_ms = now;
    t.on_sample(bad, lim);
    t.on_sample(good, lim);
    now += 2000;
  }
  EXPECT_EQ(t.warnings, 0u);
  EXPECT_TRUE(t.any_bad);
  EXPECT_STREQ(vr::compat::consist_outcome_name(t.any_warning, t.any_bad), "warn");
}

// ── §DUAL-CONSIST-DRIFT：跟這一場先前的水準比 ────────────────────────────────

namespace {
  /// 判定時真的看過結構的樣本（亮、有紋理、梯度有效）
  vr::compat::consist_sample_t drift_sample(int64_t now_ms, double corr, double grad) {
    vr::compat::consist_sample_t s;
    s.now_ms = now_ms;
    s.ok = true;
    s.corr = corr;
    s.grad_corr = grad;
    s.grad_valid = true;
    s.mean_l = 90;
    s.mean_r = 96;
    s.std_l = 30.0;
    s.std_r = 31.0;
    return s;
  }

  /// 固定種子的 0..1（測試要每次都一樣）
  struct drift_rng_t {
    uint32_t state;

    double next() {
      state = state * 1664525u + 1013904223u;
      return static_cast<double>(state >> 8) / 16777216.0;
    }
  };

  /// 2.1.72 真頭盔（Eleven Table Tennis）量到的範圍：正常 corr 0.95～0.97、grad 0.73～0.90；
  /// 第二張卡的右眼每 3 筆 draw 少 1 筆之後 corr 0.74～0.95、grad 0.37～0.76（全部仍判 ok）
  vr::compat::consist_sample_t normal_like(int64_t now_ms, drift_rng_t &rng) {
    const double corr = 0.955 + 0.015 * rng.next();
    const double grad = 0.73 + 0.17 * rng.next();
    return drift_sample(now_ms, corr, grad);
  }

  vr::compat::consist_sample_t badeye_like(int64_t now_ms, drift_rng_t &rng) {
    const double corr = 0.74 + 0.21 * rng.next();
    const double grad = 0.37 + 0.39 * rng.next();
    return drift_sample(now_ms, corr, grad);
  }
}  // namespace

TEST(VrDualConsistDrift, FiresWhenTheRightEyeLosesPartOfTheScene) {
  // 每個樣本單獨看都過門檻（整場 bad=0），但比這一場先前明顯變差：幾個樣本內要回報一次，而且只有一次
  vr::compat::consist_tracker_t t;
  const vr::compat::consist_limits_t lim;
  drift_rng_t rng {20261220u};
  int64_t now = 0;
  for (int i = 0; i < 20; ++i, now += 2000) {
    const auto r = t.on_sample(normal_like(now, rng), lim);
    EXPECT_FALSE(r.log_drift) << "normal sample " << i;
  }
  int fired_at = -1;
  int fires = 0;
  for (int i = 0; i < 30; ++i, now += 2000) {
    const auto s = badeye_like(now, rng);
    ASSERT_TRUE(s.corr >= lim.min_corr && s.grad_corr >= lim.min_grad_corr);  // 絕對門檻抓不到
    const auto r = t.on_sample(s, lim);
    if (r.log_drift) {
      ++fires;
      if (fired_at < 0) {
        fired_at = i;
        EXPECT_NEAR(r.drift.base_corr, 0.9625, 0.01);
        EXPECT_NEAR(r.drift.base_grad, 0.815, 0.04);
        EXPECT_GE(r.drift.lim_corr, 0.06 - 1e-9);  // 標準差的下限
        EXPECT_GE(r.drift.lim_grad, 0.12 - 1e-9);
        // corr 或 grad 任一個掉得夠多
        EXPECT_TRUE(r.drift.base_corr - r.drift.now_corr >= r.drift.lim_corr || r.drift.base_grad - r.drift.now_grad >= r.drift.lim_grad);
      }
    }
  }
  EXPECT_GE(fired_at, 2);  // 中位數：至少 3 個變差的樣本
  EXPECT_LE(fired_at, 4);  // 最慢 10 秒
  EXPECT_EQ(fires, 1);     // 之後變差的水準就是新的基準，不會每 10 秒再報
  EXPECT_EQ(t.drift.fires, 1u);
  EXPECT_EQ(t.bad_samples, 0u);  // 不改樣本的 ok／bad
  EXPECT_FALSE(t.any_bad);
  const std::string line = vr::compat::format_consist_drift(vr::compat::consist_drift_t::fire_t {true, 0.96, 0.83, 0.06, 0.83, 0.55, 0.14, 15}, 1, 60000);
  EXPECT_NE(line.find("[VIPLE-DUAL-CONSIST] drift:"), std::string::npos);
  EXPECT_NE(line.find("corr 0.96 -> 0.83, needs -0.06"), std::string::npos);
  EXPECT_NE(line.find("grad 0.83 -> 0.55, needs -0.14"), std::string::npos);
  EXPECT_NE(line.find("next no sooner than 60 s"), std::string::npos);
}

TEST(VrDualConsistDrift, NormalPlayNeverFires) {
  // 十分鐘正常的畫面
  vr::compat::consist_drift_t d;
  drift_rng_t rng {7u};
  int64_t now = 0;
  for (int i = 0; i < 300; ++i, now += 2000) {
    EXPECT_FALSE(d.push(normal_like(now, rng)).fired) << i;
  }
  EXPECT_EQ(d.fires, 0u);
  EXPECT_EQ(d.base_n, vr::compat::consist_drift_t::kBase);
}

TEST(VrDualConsistDrift, OneOrTwoOddSamplesDoNotFire) {
  // 轉場、切選單的那一兩張：最近 5 個裡最多 2 個是怪的，中位數不動
  vr::compat::consist_drift_t d;
  drift_rng_t rng {11u};
  int64_t now = 0;
  for (int i = 0; i < 120; ++i, now += 2000) {
    const bool odd = i >= 30 && (i % 20 == 0 || i % 20 == 1);
    const auto s = odd ? drift_sample(now, 0.55, 0.22) : normal_like(now, rng);
    EXPECT_FALSE(d.push(s).fired) << i;
  }
  EXPECT_EQ(d.fires, 0u);
}

TEST(VrDualConsistDrift, NeedsABaselineFirst) {
  // 基準還不到 kBaseMin 個就變差：沒有東西可以比，不報
  vr::compat::consist_drift_t d;
  drift_rng_t rng {3u};
  int64_t now = 0;
  const int early = vr::compat::consist_drift_t::kRecent + vr::compat::consist_drift_t::kBaseMin - 1;
  for (int i = 0; i < early; ++i, now += 2000) {
    EXPECT_FALSE(d.push(i < 4 ? normal_like(now, rng) : badeye_like(now, rng)).fired) << i;
  }
  EXPECT_EQ(d.fires, 0u);
}

TEST(VrDualConsistDrift, NoisySessionsGetAWiderLimit) {
  // 畫面本來就忽高忽低的遊戲（corr 0.60～0.95、grad 0.30～0.80）：同樣幅度的變化在雜訊裡，不報
  vr::compat::consist_drift_t d;
  drift_rng_t rng {99u};
  int64_t now = 0;
  for (int i = 0; i < 300; ++i, now += 2000) {
    const double corr = 0.60 + 0.35 * rng.next();
    const double grad = 0.30 + 0.50 * rng.next();
    d.push(drift_sample(now, corr, grad));
  }
  // 均勻分布的 3 個標準差已經在最低值之外：這種場次裡這個偵測等於不作用，
  // 真的掉到底的樣本由絕對門檻（min_corr／min_grad_corr）判成 bad，走原本那條路
  EXPECT_EQ(d.fires, 0u);
  for (int i = 0; i < 40; ++i, now += 2000) {
    EXPECT_FALSE(d.push(drift_sample(now, 0.62, 0.32)).fired) << i;
  }
}

TEST(VrDualConsistDrift, SlowChangeFollowsTheScene) {
  // 慢慢變（走進比較複雜的場景）：基準跟著走，不報
  vr::compat::consist_drift_t d;
  int64_t now = 0;
  double corr = 0.97;
  double grad = 0.88;
  for (int i = 0; i < 150; ++i, now += 2000) {
    EXPECT_FALSE(d.push(drift_sample(now, corr, grad)).fired) << i;
    corr -= 0.002;
    grad -= 0.003;
  }
  EXPECT_EQ(d.fires, 0u);
}

TEST(VrDualConsistDrift, GettingBetterNeverFires) {
  vr::compat::consist_drift_t d;
  int64_t now = 0;
  for (int i = 0; i < 60; ++i, now += 2000) {
    EXPECT_FALSE(d.push(drift_sample(now, i < 30 ? 0.70 : 0.97, i < 30 ? 0.40 : 0.85)).fired) << i;
  }
}

TEST(VrDualConsistDrift, SkipsSamplesThatWereNotJudgedOnStructure) {
  // 暗場、太平、unsure、bad、梯度無效：corr／grad 沒有意義，不進基準也不算最近的樣本
  const vr::compat::consist_limits_t lim;
  vr::compat::consist_drift_t d;
  drift_rng_t rng {5u};
  int64_t now = 0;
  for (int i = 0; i < 20; ++i, now += 2000) {
    d.push(normal_like(now, rng), lim);
  }
  const int base_n = d.base_n;
  auto dark = drift_sample(now, 0.10, 0.0);
  dark.mean_l = 30;
  dark.mean_r = 32;
  auto flat = drift_sample(now, 0.10, 0.0);
  flat.std_l = 2.0;
  flat.std_r = 3.0;
  auto unsure = drift_sample(now, 0.60, 0.10);
  unsure.unsure = true;
  auto bad = drift_sample(now, 0.20, 0.05);
  bad.ok = false;
  auto nograd = drift_sample(now, 0.30, 1.0);
  nograd.grad_valid = false;
  EXPECT_FALSE(vr::compat::consist_drift_t::usable(dark, lim));
  EXPECT_FALSE(vr::compat::consist_drift_t::usable(flat, lim));
  EXPECT_FALSE(vr::compat::consist_drift_t::usable(unsure, lim));
  EXPECT_FALSE(vr::compat::consist_drift_t::usable(bad, lim));
  EXPECT_FALSE(vr::compat::consist_drift_t::usable(nograd, lim));
  // 一眼亮一眼暗（不是暗場）、一眼有紋理（不是太平）仍然可用
  auto half_dark = drift_sample(now, 0.9, 0.8);
  half_dark.mean_l = 30;
  EXPECT_TRUE(vr::compat::consist_drift_t::usable(half_dark, lim));
  for (int i = 0; i < 10; ++i, now += 2000) {
    for (auto s : {dark, flat, unsure, bad, nograd}) {
      s.now_ms = now;
      EXPECT_FALSE(d.push(s, lim).fired);
    }
  }
  EXPECT_EQ(d.base_n, base_n);
  EXPECT_EQ(d.fires, 0u);
}

TEST(VrDualConsistDrift, BacksOffAndHoldsUntilTheGapIsOver) {
  using drift_t = vr::compat::consist_drift_t;
  drift_t d;
  int64_t now = 5000000;
  auto feed = [&](int n, double corr, double grad) {
    int fires = 0;
    for (int i = 0; i < n; ++i, now += 2000) {
      fires += d.push(drift_sample(now, corr, grad)).fired ? 1 : 0;
    }
    return fires;
  };
  // 第一次：不受間隔限制
  EXPECT_EQ(feed(20, 0.96, 0.84), 0);
  EXPECT_EQ(feed(3, 0.84, 0.55), 1);
  const int64_t first = d.last_fire_ms;
  EXPECT_EQ(d.gap_ms, drift_t::kGapMs);  // 第二次離第一次至少 60 秒
  EXPECT_EQ(d.base_n, 0);                // 從新的水準重新收
  // 新的水準收滿（13 個樣本＝26 秒）之後又掉：離第一次還不到 60 秒，先記著
  EXPECT_EQ(feed(13, 0.84, 0.55), 0);
  EXPECT_EQ(feed(3, 0.70, 0.30), 0);
  EXPECT_TRUE(d.held);
  EXPECT_LT(now - first, drift_t::kGapMs);
  const int base_n = d.base_n;
  // 一直低到間隔結束：到了才報，基準這段期間沒有被變差的樣本帶走
  int fires = 0;
  while (now - first < drift_t::kGapMs) {
    fires += feed(1, 0.70, 0.30);
    EXPECT_LE(d.base_n, base_n);
  }
  EXPECT_EQ(fires, 0);
  EXPECT_EQ(feed(1, 0.70, 0.30), 1);
  EXPECT_EQ(d.fires, 2u);
  EXPECT_EQ(d.gap_ms, 2 * drift_t::kGapMs);  // 每次加倍
  // 間隔的上限
  for (int i = 0; i < 8; ++i) {
    d.last_fire_ms = now - drift_t::kGapMaxMs;  // 當成很久以前報的
    EXPECT_EQ(feed(20, 0.96, 0.84), 0);
    EXPECT_EQ(feed(3, 0.70, 0.30), 1);
  }
  EXPECT_EQ(d.gap_ms, drift_t::kGapMaxMs);
  EXPECT_EQ(d.fires, 10u);
}

TEST(VrDualConsistDrift, FirstFireWorksWhateverTheClockReads) {
  // 單調時鐘的起點不保證是大數字：第一次回報不看時間
  for (const int64_t t0 : {int64_t {-900000}, int64_t {0}, int64_t {123}}) {
    vr::compat::consist_drift_t d;
    int64_t now = t0;
    int fires = 0;
    for (int i = 0; i < 23; ++i, now += 2000) {
      fires += d.push(drift_sample(now, i < 20 ? 0.96 : 0.80, i < 20 ? 0.84 : 0.50)).fired ? 1 : 0;
    }
    EXPECT_EQ(fires, 1) << t0;
  }
}

TEST(VrDualConsistDrift, HeldDropThatRecoversIsDropped) {
  using drift_t = vr::compat::consist_drift_t;
  drift_t d;
  int64_t now = 0;
  auto feed = [&](int n, double corr, double grad) {
    int fires = 0;
    for (int i = 0; i < n; ++i, now += 2000) {
      fires += d.push(drift_sample(now, corr, grad)).fired ? 1 : 0;
    }
    return fires;
  };
  EXPECT_EQ(feed(20, 0.96, 0.84), 0);
  EXPECT_EQ(feed(3, 0.84, 0.55), 1);
  EXPECT_EQ(feed(13, 0.84, 0.55), 0);
  EXPECT_EQ(feed(3, 0.70, 0.30), 0);  // 間隔內又掉：記著
  EXPECT_TRUE(d.held);
  EXPECT_EQ(feed(3, 0.84, 0.55), 0);  // 回到原來的水準
  EXPECT_FALSE(d.held);
  // 間隔過了也不報（已經沒事了）
  EXPECT_EQ(feed(60, 0.84, 0.55), 0);
  EXPECT_EQ(d.fires, 1u);
}

TEST(VrDualConsist, LimitsDefaultsMatchConfig) {
  const vr::compat::consist_limits_t lim {};
  EXPECT_DOUBLE_EQ(lim.min_ratio, 0.85);
  EXPECT_DOUBLE_EQ(lim.min_corr, 0.50);
  EXPECT_DOUBLE_EQ(lim.min_block_corr, 0.30);
  EXPECT_DOUBLE_EQ(lim.min_grad_corr, 0.20);
  EXPECT_EQ(lim.grad_shift, 3);
}

TEST(VrDualConsist, HighFrequencySmallParallaxStaysOk) {
  // 1 px 細紋＋4×4 方塊（Pixel Dungeon 類的高頻場景），右眼位移 3.4 個縮圖像素（≈ 全寬 5%）。
  const auto l = hf_pattern(11);
  const auto r = warp(l, 1.0, 3.4, 99);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_GT(c.corr, 0.80);
  EXPECT_GT(c.corr, c.corr_raw);  // 低通把細紋的相位差吃掉，相關比原始縮圖高
  EXPECT_TRUE(c.block_valid);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_GT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, DepthVaryingParallaxStaysOk) {
  // 左右半不同深度（各平移 ±2 px）：正常畫面，整體與梯度區塊相關都要維持 ok。
  const auto l = pattern();
  const auto r = depth_parallax(l, 2, -2);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_GT(c.corr, 0.50);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_GT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, LowIntensityBlockP25AloneIsNotStructure) {
  // 4 個 16×16 區塊往右 2 px、其餘不動：整體 corr 仍 0.76，舊的強度區塊 p25 會掉到 0.22（<0.30）。
  // 梯度區塊在區塊內各自對齊後仍有 0.94，所以新的判定要維持 ok。
  const auto l = noise_pattern(11);
  const auto r = shift_some_blocks(l, {0, 16, 32, 48});
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_GT(c.corr, 0.50);
  EXPECT_TRUE(c.block_valid);
  EXPECT_LT(c.block_corr, 0.30);  // 舊規則會誤判的值
  EXPECT_TRUE(c.grad_valid);
  EXPECT_GT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, WrongFrameIsStructure) {
  // 另一張完全不同的高頻畫面（錯張）：整體與梯度區塊相關都要掉下來。
  const auto l = hf_pattern(11);
  const auto r = hf_pattern(29);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::structure);
  EXPECT_LT(c.corr, 0.50);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_LT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, ScaledEyeIsStructure) {
  // 一眼放大 1.3 倍（錯解析度／錯視野）：整體相關可能還有部分相似，梯度區塊要抓得到。
  const auto l = hf_pattern(11);
  const auto r = warp(l, 1.3, 0.0, 123);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::structure);
  EXPECT_LT(c.corr, 0.50);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_LT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, MildScaleIsStructure) {
  // 放大 1.15 倍（第二輪合成錯誤裡最難抓的一種）：整體相關仍可能 >0.5，要靠梯度區塊。
  const auto l = hf_pattern(11);
  const auto r = warp(l, 1.15, 0.0, 77);
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::structure);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_LT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, CheckerboardParallaxFallsBackToRaw) {
  // 1 px 棋盤格是正常畫面，但 2×2 低通會把它平均成常數；此時要退回原始縮圖，不能誤判。
  thumb_t l {};
  thumb_t r {};
  for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
    for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
      const int v = ((x + y) & 1) ? 235 : 25;
      l[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(v);
      r[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + (x + 1) % vr::compat::kThumbEdge] = static_cast<uint8_t>(v);
    }
  }
  const auto c = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_GT(c.corr, 0.90);
  EXPECT_FALSE(c.block_valid);  // 低通後是兩張常數圖，區塊檢查不採用
}

TEST(VrDualConsist, SchedulerPairsEveryTwoSecondWindow) {
  // 共用排程只看幀抵達時間；144 Hz 與 30 Hz、起始相位不同，20 秒都要剛好 10 對（每個 2 秒窗一對）。
  constexpr int64_t kTwoSec = 2000000000ll;
  for (const int64_t frame_ns : {1000000000ll / 144, 1000000000ll / 30}) {
    for (const int64_t start_ns : {0ll, 3000000ll, 17000000ll}) {
      vr::compat::dual_sample_scheduler_t sched;
      int window_pairs[10] = {};
      for (int64_t t = start_ns; t < start_ns + 10 * kTwoSec; t += frame_ns) {
        const uint64_t seq = sched.due(t);
        if (seq == 0) {
          continue;
        }
        const int window = static_cast<int>((t - start_ns) / kTwoSec);
        ASSERT_GE(window, 0);
        ASSERT_LT(window, 10);
        window_pairs[window]++;
      }
      for (int w = 0; w < 10; w++) {
        EXPECT_EQ(window_pairs[w], 1) << "frame_ns=" << frame_ns << " start=" << start_ns << " window=" << w;
      }
    }
  }
}

TEST(VrDualConsist, SchedulerBeatsIndependentPhaseTimers) {
  // 舊做法：兩眼各自 2 秒計時、相位差 350 ms，配對要求時間差 < 100 ms：20 秒內一對都沒有。
  // 新做法：同一個排程發序號、兩眼同一幀取：20 秒內 10 個窗都配得到。
  constexpr int64_t kFrameNs = 1000000000ll / 144;
  constexpr int64_t kTwoSec = 2000000000ll;
  constexpr int64_t kPhase = 350000000ll;
  int old_pairs = 0;
  int64_t next_l = 0;
  int64_t next_r = kPhase;
  int64_t last_l = -1;
  for (int64_t t = 0; t < 10 * kTwoSec; t += kFrameNs) {
    if (t >= next_l) {
      last_l = t;
      next_l += kTwoSec;
    }
    if (t >= next_r) {
      if (last_l >= 0 && t - last_l < 100000000ll) {
        old_pairs++;
      }
      next_r += kTwoSec;
    }
  }
  EXPECT_EQ(old_pairs, 0);

  vr::compat::dual_sample_scheduler_t sched;
  int new_pairs = 0;
  for (int64_t t = 0; t < 10 * kTwoSec; t += kFrameNs) {
    if (sched.due(t) != 0) {
      new_pairs++;
    }
  }
  EXPECT_EQ(new_pairs, 10);
}



TEST(VrDualConsist, BurstWindowCoversOpeningOnly) {
  // §DUAL-CONSIST-BURST：開頭 20 秒每幀都在窗口內，之後都不在；2 秒排程照舊（每個 2 秒窗一對）
  constexpr int64_t kFrameNs = 1000000000ll / 144;
  vr::compat::dual_burst_window_t burst;
  vr::compat::dual_sample_scheduler_t sched;
  int in_burst = 0, regular = 0;
  const int64_t start = 5000000ll;
  for (int64_t t = start; t < start + 40000000000ll; t += kFrameNs) {
    if (burst.active(t)) {
      in_burst++;
      EXPECT_LT(t - start, 20000000000ll);
    } else {
      EXPECT_GE(t - start, 20000000000ll);
    }
    if (sched.due(t)) {
      regular++;
    }
  }
  EXPECT_NEAR(in_burst, 20 * 144, 2);
  EXPECT_EQ(regular, 20);
  vr::compat::dual_burst_window_t off;
  off.len_ns = 0;
  EXPECT_FALSE(off.active(0));
}

TEST(VrDualConsist, BurstStatsSummary) {
  vr::compat::consist_burst_stats_t b;
  vr::compat::consist_sample_t good;
  vr::compat::consist_sample_t bad;
  bad.ok = false;
  bad.status = vr::compat::consist_status_e::structure;
  for (uint64_t tick = 100; tick < 200; tick++) {
    b.note(tick == 132 || tick == 133 ? bad : good, tick);
  }
  EXPECT_EQ(b.samples, 100u);
  EXPECT_EQ(b.bad, 2u);
  EXPECT_EQ(b.by_status[4], 2u);
  const std::string s = vr::compat::format_burst_summary(b, 20.0);
  EXPECT_NE(s.find("pairs=100 bad=2"), std::string::npos) << s;
  EXPECT_NE(s.find("bad_ticks=132,133"), std::string::npos) << s;
  EXPECT_NE(s.find("ticks=100..199"), std::string::npos) << s;
  // 超過上限的 tick 不再記，但摘要要標出還有更多
  for (uint64_t tick = 0; tick < 100; tick++) {
    b.note(bad, 1000 + tick);
  }
  EXPECT_EQ(b.n_bad_ticks, vr::compat::consist_burst_stats_t::kMaxTicks);
  EXPECT_NE(vr::compat::format_burst_summary(b, 20.0).find(",..."), std::string::npos);
}

// §DUAL-CONSIST-JUMP：只有一隻眼換了一幀不對的內容才算；兩眼一起換場景、tick 不連續都不算
TEST(VrDualConsist, OneEyeJumpOnlyWhenOneEyeOutlier) {
  using vr::compat::thumb_t;
  auto flat = [](uint8_t v) {
    thumb_t t;
    t.fill(v);
    return t;
  };
  auto ramp = [](int phase) {
    thumb_t t;
    for (int y = 0; y < vr::compat::kThumbEdge; y++) {
      for (int x = 0; x < vr::compat::kThumbEdge; x++) {
        t[static_cast<std::size_t>(y * vr::compat::kThumbEdge + x)] = static_cast<uint8_t>((x * 3 + y + phase) & 0xff);
      }
    }
    return t;
  };
  vr::compat::eye_jump_tracker_t tr;
  // 穩定的畫面：沒有離群
  for (uint64_t t = 1; t <= 10; t++) {
    EXPECT_FALSE(tr.push(ramp(static_cast<int>(t)), ramp(static_cast<int>(t)), t).found);
  }
  // 第 11 幀右眼是黑的（左眼照常）：餵到第 12 幀時回報 tick 11、右眼
  EXPECT_FALSE(tr.push(ramp(11), flat(0), 11).found);
  const auto j = tr.push(ramp(12), ramp(12), 12);
  ASSERT_TRUE(j.found);
  EXPECT_EQ(j.eye, 1);
  EXPECT_EQ(j.tick, 11u);
  EXPECT_NE(vr::compat::format_eye_jump(j, 5).find("eye=R"), std::string::npos);
  // 兩眼一起換場景（載入畫面淡入）：不算
  vr::compat::eye_jump_tracker_t both;
  both.push(flat(20), flat(20), 1);
  both.push(flat(200), flat(200), 2);
  EXPECT_FALSE(both.push(flat(20), flat(20), 3).found);
  // tick 不連續（中間被跳過的對）：從頭開始，不拿不相鄰的幀比
  vr::compat::eye_jump_tracker_t gap;
  gap.push(flat(20), flat(20), 1);
  gap.push(flat(20), flat(200), 2);
  EXPECT_FALSE(gap.push(flat(20), flat(20), 5).found);
  // 摘要帶出單眼離群的 tick
  vr::compat::consist_burst_stats_t b;
  b.note(vr::compat::consist_sample_t {}, 11);
  b.note_jump(11);
  EXPECT_NE(vr::compat::format_burst_summary(b, 20.0).find("one_eye_jumps=1 jump_ticks=11"), std::string::npos);
}

// ── §DUAL-CONSIST-FOV（2026-12-16）：以場次 FOV 的無限遠視差為中心搜尋、暗場、亮度差、太平、停格 ──────────

namespace {

  /// 不週期的寬畫面（X 可以超出 0..63）：1 px 細紋＋4×4 方塊。左右眼各取不同的橫向起點＝整張平移。
  uint8_t wide_px(int X, int y, uint32_t seed) {
    const uint32_t ux = static_cast<uint32_t>(X + 1000);
    const uint32_t fine = hash_u32(ux, static_cast<uint32_t>(y), seed) % 150u;
    const uint32_t block = hash_u32(ux / 4u, static_cast<uint32_t>(y / 4), seed + 77u) % 90u;
    return static_cast<uint8_t>(std::min(255, 30 + static_cast<int>(fine) + static_cast<int>(block)));
  }

  thumb_t wide(int offset, uint32_t seed) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = wide_px(x + offset, y, seed);
      }
    }
    return t;
  }

  /// 鋸齒紋理 base＋(x+2y)%mod。mod 是 32 或 64 時每一列的 64 個 x 剛好把每個餘數走過整數次，
  /// 所以整張的平均恰好是 base＋(mod−1)/2（32→＋15.5、64→＋31.5），不必實測。
  thumb_t saw(int base, int mod) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>(base + (x + 2 * y) % mod);
      }
    }
    return t;
  }

  thumb_t flat_thumb(uint8_t v) {
    thumb_t t {};
    t.fill(v);
    return t;
  }

  thumb_t ramp_thumb(int phase) {
    thumb_t t {};
    for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
      for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
        t[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = static_cast<uint8_t>((x * 3 + y + phase) & 0xff);
      }
    }
    return t;
  }

  vr::compat::consist_limits_t centered_limits(int center) {
    vr::compat::consist_limits_t lim;
    lim.shift_centered = true;
    lim.shift_center = center;
    return lim;
  }

}  // namespace

TEST(VrDualConsist, InfinityShiftFromFov) {
  // 2.1.16 實測那顆頭盔（tan×10000；左眼 left,right,up,down、右眼同順序）：
  // 18806/(18806+13490)=0.5823、13418/(13418+18947)=0.4146，差 0.1677×64=10.73 → −11
  int center = 99;
  EXPECT_TRUE(vr::compat::infinity_shift_from_fov({18806, 13490, 12975, 19646, 13418, 18947, 13227, 19220}, center));
  EXPECT_EQ(center, -11);
  // OpenXR 慣例（left／down 為負）結果一樣
  center = 99;
  EXPECT_TRUE(vr::compat::infinity_shift_from_fov({-18806, 13490, 12975, -19646, -13418, 18947, 13227, -19220}, center));
  EXPECT_EQ(center, -11);
  // 對稱 FOV：0
  center = 99;
  EXPECT_TRUE(vr::compat::infinity_shift_from_fov({10000, 10000, 10000, 10000, 10000, 10000, 10000, 10000}, center));
  EXPECT_EQ(center, 0);
  // 沒有 FOV：不採用
  EXPECT_FALSE(vr::compat::infinity_shift_from_fov({0, 0, 0, 0, 0, 0, 0, 0}, center));
  EXPECT_FALSE(vr::compat::infinity_shift_from_fov({18806, 13490, 0, 0, 0, 0, 0, 0}, center));
}

TEST(VrDualConsist, ShiftWindowFollowsCenter) {
  int lo = 0, hi = 0;
  vr::compat::consist_shift_window(vr::compat::consist_limits_t {}, lo, hi);  // 沒有 FOV：舊的 ±10
  EXPECT_EQ(lo, -10);
  EXPECT_EQ(hi, 10);
  auto lim = centered_limits(-11);
  vr::compat::consist_shift_window(lim, lo, hi);  // [中心−6, 中心+2]
  EXPECT_EQ(lo, -17);
  EXPECT_EQ(hi, -9);
  vr::compat::consist_shift_window(centered_limits(0), lo, hi);  // 對稱 FOV
  EXPECT_EQ(lo, -6);
  EXPECT_EQ(hi, 2);
  lim.shift_keep_range = true;  // 注視點變形／分塊：與 ±10 取聯集
  vr::compat::consist_shift_window(lim, lo, hi);
  EXPECT_EQ(lo, -17);
  EXPECT_EQ(hi, 10);
}

TEST(VrDualConsist, InfinityDisparityCenteredIsOk) {
  // 右眼內容整張左移 11 px（不對稱視錐的無限遠視差）。中心 −11 時剛好對齊：重疊區除了最右一欄以外逐像素相同。
  const auto l = wide(0, 5);
  const auto r = wide(11, 5);
  const auto c = vr::compat::compare_thumbs(l, r, centered_limits(-11));
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_EQ(c.shift, -11);
  EXPECT_EQ(c.shift_lo, -17);
  EXPECT_EQ(c.shift_hi, -9);
  EXPECT_EQ(c.edge, 0);
  EXPECT_GT(c.corr, 0.95);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_GT(c.grad_corr, 0.20);
  // 舊的 ±10 搜尋對不到 −11：最佳位移被夾在近物端邊界（差 1 px 的相關比差 2 px 以上的高）
  const auto old = vr::compat::compare_thumbs(l, r);
  EXPECT_EQ(old.shift, -10);
  EXPECT_EQ(old.edge, -1);
}

TEST(VrDualConsist, FarBackgroundWithNearObjectIsOk) {
  // 遠景 −11，中間一個 8×8 的近物 −15（比梯度區塊的 ±3 還多 1 px）。近物在左眼落在 x=36..43、對齊後的右眼落在
  // x=32..39，加上低通與梯度往外擴的 3 px，最多弄壞兩個 16×16 區塊（x=16 與 x=32 那兩塊的 y=16 列）。
  // 梯度區塊取第 25 百分位（12 個有效區塊取第 3 低）容得下兩塊；整體最佳位移仍是遠景的 −11。
  auto l = wide(0, 5);
  auto r = wide(11, 5);
  for (int y = 20; y < 28; ++y) {
    for (int x = 36; x < 44; ++x) {
      const uint8_t v = static_cast<uint8_t>(20 + hash_u32(static_cast<uint32_t>(x), static_cast<uint32_t>(y), 4242u) % 200u);
      l[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = v;
      r[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + (x - 15)] = v;
    }
  }
  const auto c = vr::compat::compare_thumbs(l, r, centered_limits(-11));
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
  EXPECT_EQ(c.shift, -11);
  EXPECT_GT(c.corr, 0.80);
  EXPECT_TRUE(c.grad_valid);
  EXPECT_GT(c.grad_corr, 0.20);
}

TEST(VrDualConsist, DarkTexturedSceneIsOk) {
  // Moss：兩眼平均 25／21，剛好跨在全黑門檻 24 兩側。兩眼都 ≤40＝暗場，只看整體相關。
  const auto c = vr::compat::compare_thumbs(saw(9, 32), saw(5, 32));  // 平均 24.5／20.5
  EXPECT_EQ(c.mean_l, 25);
  EXPECT_EQ(c.mean_r, 21);
  EXPECT_FALSE(c.black_l);
  EXPECT_TRUE(c.black_r);
  EXPECT_TRUE(c.dark);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ok);
}

TEST(VrDualConsist, BlackEyeInDarkSceneIsStillCaught) {
  // 暗場（左眼平均 30、有紋理）裡右眼整片 16：不到「一眼全黑」的條件（另一眼要 >40），由單色抓到
  const auto c1 = vr::compat::compare_thumbs(saw(14, 32), flat_thumb(16));  // 左眼平均 29.5
  EXPECT_EQ(c1.mean_l, 30);
  EXPECT_EQ(c1.status, vr::compat::consist_status_e::one_eye_uniform);
  // 亮場（左眼平均 120）裡右眼整片 16：一眼全黑
  const auto c2 = vr::compat::compare_thumbs(saw(88, 64), flat_thumb(16));  // 左眼平均 119.5
  EXPECT_EQ(c2.mean_l, 120);
  EXPECT_EQ(c2.status, vr::compat::consist_status_e::one_eye_black);
}

TEST(VrDualConsist, SmallMeanDifferenceIsNotRatio) {
  // Toy Trains 的 72／61：比值 0.846 低於 0.85，但只差 11 階，不判
  const auto c1 = vr::compat::compare_thumbs(saw(56, 32), saw(45, 32));  // 平均 71.5／60.5
  EXPECT_EQ(c1.mean_l, 72);
  EXPECT_EQ(c1.mean_r, 61);
  EXPECT_LT(c1.ratio, 0.85);
  EXPECT_EQ(c1.status, vr::compat::consist_status_e::ok);
  // Pistol Beats 的 38／47：比值 1.24 高於 1/0.85，只差 9 階，不判
  const auto c2 = vr::compat::compare_thumbs(saw(22, 32), saw(31, 32));  // 平均 37.5／46.5
  EXPECT_EQ(c2.mean_l, 38);
  EXPECT_EQ(c2.mean_r, 47);
  EXPECT_GT(c2.ratio, 1.0 / 0.85);
  EXPECT_FALSE(c2.dark);
  EXPECT_EQ(c2.status, vr::compat::consist_status_e::ok);
}

TEST(VrDualConsist, ClearlyDarkerEyeIsStillRatio) {
  // ACC 的 51／27：差 24 階、比值 0.52，仍然要抓到（右眼 26.5 >24，不會先落到全黑）
  const auto c = vr::compat::compare_thumbs(saw(35, 32), saw(11, 32));  // 平均 50.5／26.5
  EXPECT_EQ(c.mean_l, 51);
  EXPECT_EQ(c.mean_r, 27);
  EXPECT_EQ(c.status, vr::compat::consist_status_e::ratio);
}

TEST(VrDualConsist, FlippedOrUnrelatedEyeIsStructure) {
  // 上下顛倒：同一張的列序反過來，除了正中間那一列以外都對不上
  const auto l = hf_pattern(11);
  thumb_t flipped {};
  for (int y = 0; y < vr::compat::kThumbEdge; ++y) {
    for (int x = 0; x < vr::compat::kThumbEdge; ++x) {
      flipped[static_cast<std::size_t>(y) * vr::compat::kThumbEdge + x] = l[static_cast<std::size_t>(vr::compat::kThumbEdge - 1 - y) * vr::compat::kThumbEdge + x];
    }
  }
  for (const auto &lim : {vr::compat::consist_limits_t {}, centered_limits(-11)}) {
    const auto c1 = vr::compat::compare_thumbs(l, flipped, lim);
    EXPECT_EQ(c1.status, vr::compat::consist_status_e::structure);
    EXPECT_LT(c1.corr, 0.50);
    // 兩眼內容無關（錯張）
    const auto c2 = vr::compat::compare_thumbs(l, hf_pattern(29), lim);
    EXPECT_EQ(c2.status, vr::compat::consist_status_e::structure);
    EXPECT_LT(c2.corr, 0.50);
  }
}

TEST(VrDualConsist, JudgeRules) {
  using vr::compat::consist_status_e;
  vr::compat::consist_metrics_t m;
  // 桌球的 bad 樣本：corr 0.64、grad 0.06、最佳位移貼近物端邊界 → 不確定；不貼邊界或貼遠端 → structure
  m.mean_l = 152;
  m.mean_r = 150;
  m.std_l = m.std_r = 30;
  m.corr = 0.64;
  m.grad_valid = true;
  m.grad_corr = 0.06;
  m.edge = -1;
  EXPECT_EQ(vr::compat::judge_consist(m).status, consist_status_e::unsure);
  m.edge = 0;
  EXPECT_EQ(vr::compat::judge_consist(m).status, consist_status_e::structure);
  m.edge = 1;
  EXPECT_EQ(vr::compat::judge_consist(m).status, consist_status_e::structure);
  // 整體相關不過：貼邊界也算 structure
  m.edge = -1;
  m.corr = 0.43;
  EXPECT_EQ(vr::compat::judge_consist(m).status, consist_status_e::structure);
  // 梯度有效區塊不夠：不判梯度
  m.corr = 0.64;
  m.edge = 0;
  m.grad_valid = false;
  EXPECT_EQ(vr::compat::judge_consist(m).status, consist_status_e::ok);

  // 暗場（Moss 25／21、corr 0.64、grad 0.19）：不判全黑、比值、梯度
  vr::compat::consist_metrics_t d;
  d.mean_l = 25;
  d.mean_r = 21;
  d.std_l = d.std_r = 10;
  d.corr = 0.64;
  d.grad_valid = true;
  d.grad_corr = 0.19;
  auto v = vr::compat::judge_consist(d);
  EXPECT_TRUE(v.dark);
  EXPECT_EQ(v.status, consist_status_e::ok);
  d.corr = 0.30;  // 暗場仍然判整體相關
  EXPECT_EQ(vr::compat::judge_consist(d).status, consist_status_e::structure);
  // 一眼全黑：一眼 ≤24 而且另一眼 >40
  d.corr = 0.64;
  d.mean_l = 20;
  d.mean_r = 41;
  EXPECT_EQ(vr::compat::judge_consist(d).status, consist_status_e::one_eye_black);
  d.mean_r = 40;
  EXPECT_EQ(vr::compat::judge_consist(d).status, consist_status_e::ok);

  // 太平：兩眼低通標準差都小於 6 才不判；只有一眼平仍然判
  vr::compat::consist_metrics_t f;
  f.mean_l = f.mean_r = 100;
  f.std_l = 3;
  f.std_r = 4;
  f.corr = 0.10;
  v = vr::compat::judge_consist(f);
  EXPECT_TRUE(v.flat);
  EXPECT_EQ(v.status, consist_status_e::ok);
  f.std_r = 30;
  EXPECT_EQ(vr::compat::judge_consist(f).status, consist_status_e::structure);

  // 亮度比：差 ≥12 階才判
  vr::compat::consist_metrics_t b;
  b.std_l = b.std_r = 30;
  b.corr = 0.90;
  b.mean_l = 72;
  b.mean_r = 61;
  EXPECT_EQ(vr::compat::judge_consist(b).status, consist_status_e::ok);
  b.mean_l = 51;
  b.mean_r = 27;
  EXPECT_EQ(vr::compat::judge_consist(b).status, consist_status_e::ratio);
}

TEST(VrDualConsist, UnsureIsNotBadAndKeepsStreak) {
  vr::compat::consist_compare_t cmp;
  cmp.status = vr::compat::consist_status_e::unsure;
  const auto unsure = vr::compat::consist_sample_from(cmp, 0);
  EXPECT_TRUE(unsure.ok);
  EXPECT_TRUE(unsure.unsure);
  EXPECT_FALSE(vr::compat::consist_status_is_bad(vr::compat::consist_status_e::unsure));
  EXPECT_TRUE(vr::compat::consist_status_is_bad(vr::compat::consist_status_e::one_eye_frozen));

  vr::compat::consist_limits_t lim;
  lim.warn_after = 5;
  // 只有不確定的樣本：不算不一致
  vr::compat::consist_tracker_t only;
  for (int i = 0; i < 8; i++) {
    EXPECT_FALSE(only.on_sample(unsure, lim).log_warning);
  }
  EXPECT_FALSE(only.any_bad);
  EXPECT_EQ(only.bad_samples, 0u);
  EXPECT_EQ(only.unsure_samples, 8u);
  EXPECT_STREQ(vr::compat::consist_outcome_name(only.any_warning, only.any_bad), "ok");

  // 不確定的樣本夾在不一致中間：不加也不清連續計數（4 次不一致＋1 次不確定＋第 5 次不一致＝警告）
  vr::compat::consist_sample_t bad;
  bad.ok = false;
  bad.status = vr::compat::consist_status_e::structure;
  vr::compat::consist_tracker_t t;
  for (int i = 0; i < 4; i++) {
    EXPECT_FALSE(t.on_sample(bad, lim).log_warning);
  }
  const auto mid = t.on_sample(unsure, lim);
  EXPECT_FALSE(mid.log_warning);
  EXPECT_EQ(mid.bad_streak, 4u);
  EXPECT_TRUE(t.on_sample(bad, lim).log_warning);
  EXPECT_EQ(t.bad_samples, 5u);
  // 一次真的一致就清掉
  EXPECT_EQ(t.on_sample(vr::compat::consist_sample_t {}, lim).bad_streak, 0u);
}

TEST(VrDualConsist, OneEyeFrozenForThreeSamples) {
  const auto still = pattern();
  // 右眼連續 3 個樣本完全相同、左眼每次都在變：第 3 個樣本回報右眼停格
  vr::compat::eye_freeze_tracker_t tr;
  EXPECT_FALSE(tr.push(ramp_thumb(0), still).found);
  EXPECT_FALSE(tr.push(ramp_thumb(40), still).found);
  const auto fz = tr.push(ramp_thumb(80), still);
  ASSERT_TRUE(fz.found);
  EXPECT_EQ(fz.eye, 1);
  EXPECT_GE(fz.other_prev, 2.0);
  // 繼續停格就繼續回報；右眼恢復之後不再回報
  EXPECT_TRUE(tr.push(ramp_thumb(120), still).found);
  EXPECT_FALSE(tr.push(ramp_thumb(160), ramp_thumb(160)).found);
  // 左眼停格
  vr::compat::eye_freeze_tracker_t left;
  left.push(still, ramp_thumb(0));
  left.push(still, ramp_thumb(40));
  const auto fl = left.push(still, ramp_thumb(80));
  ASSERT_TRUE(fl.found);
  EXPECT_EQ(fl.eye, 0);
  // 兩眼都沒變（靜止畫面）、兩眼都在變：不算
  vr::compat::eye_freeze_tracker_t both;
  for (int i = 0; i < 4; i++) {
    EXPECT_FALSE(both.push(still, still).found);
  }
  for (int i = 0; i < 4; i++) {
    EXPECT_FALSE(both.push(ramp_thumb(i * 40), ramp_thumb(i * 40)).found);
  }
  // 另一眼只有很小的變化（平均絕對差 1，不到 2）：不算
  vr::compat::eye_freeze_tracker_t tiny;
  tiny.push(flat_thumb(100), still);
  tiny.push(flat_thumb(101), still);
  EXPECT_FALSE(tiny.push(flat_thumb(100), still).found);

  // 套到樣本上：原本一致 → one_eye_frozen（算不一致）；原本已經有別的原因 → 原因不變，只記哪一眼
  vr::compat::consist_sample_t s;
  vr::compat::consist_apply_freeze(s, fz);
  EXPECT_FALSE(s.ok);
  EXPECT_EQ(s.status, vr::compat::consist_status_e::one_eye_frozen);
  EXPECT_EQ(s.frozen_eye, 1);
  vr::compat::consist_sample_t r;
  r.ok = false;
  r.status = vr::compat::consist_status_e::ratio;
  vr::compat::consist_apply_freeze(r, fz);
  EXPECT_EQ(r.status, vr::compat::consist_status_e::ratio);
  EXPECT_EQ(r.frozen_eye, 1);
  EXPECT_STREQ(vr::compat::consist_status_name(s.status), "one_eye_frozen");
}

TEST(VrDualConsist, SampleLogCarriesOfflineFields) {
  vr::compat::consist_sample_t s;
  s.status = vr::compat::consist_status_e::unsure;
  s.unsure = true;
  s.shift = -17;
  s.std_l = 12.25;
  s.std_r = 4.5;
  s.edge = -1;
  s.shift_lo = -17;
  s.shift_hi = -9;
  s.grad_blocks = 12;
  const std::string line = vr::compat::format_consist_sample(s, 0);
  EXPECT_NE(line.find("sample: unsure "), std::string::npos) << line;
  EXPECT_NE(line.find(" edge=near win=-17..-9 gblk=12 frozen=-"), std::string::npos) << line;
  EXPECT_NE(line.find(" std=12."), std::string::npos) << line;
  s.frozen_eye = 1;
  s.edge = 0;
  EXPECT_NE(vr::compat::format_consist_sample(s, 0).find(" edge=- win=-17..-9 gblk=12 frozen=R"), std::string::npos);
}

// 12-16 The Thrill of the Fight（真頭盔，shift=-13）：畫面邊緣的白色看板只有右眼看得到，整張平均差 1.36 倍，重疊範圍一樣亮
TEST(VrDualConsist, BrightObjectOutsideTheOverlapIsNotABrightnessFault) {
  vr::compat::consist_limits_t lim;
  lim.shift_centered = true;
  lim.shift_center = -11;
  const thumb_t wide = pattern(0, 0.5);
  thumb_t l {}, r {};
  constexpr int kShift = -13;
  const int edge = vr::compat::kThumbEdge;
  for (int y = 0; y < edge; ++y) {
    for (int x = 0; x < edge; ++x) {
      l[static_cast<std::size_t>(y * edge + x)] = wide[static_cast<std::size_t>(y * edge + x)];
      const int src = x - kShift;  // 右眼 x 對左眼 x+13；超出左眼的部分是看板
      r[static_cast<std::size_t>(y * edge + x)] = src < edge ? wide[static_cast<std::size_t>(y * edge + src)] : 235;
    }
  }
  const auto ok = vr::compat::compare_thumbs(l, r, lim);
  EXPECT_GT(ok.ratio, 1.0 / 0.85);
  EXPECT_EQ(ok.shift, kShift);
  EXPECT_EQ(ok.status, vr::compat::consist_status_e::ok);
  // 同一個場景、左眼真的偏暗：重疊範圍也差，照樣要抓到
  for (auto &v : l) {
    v = static_cast<uint8_t>(v * 6 / 10);
  }
  EXPECT_EQ(vr::compat::compare_thumbs(l, r, lim).status, vr::compat::consist_status_e::ratio);
}

// §DUAL-CONSIST-CLEARED：驅動層核對為相同才排除縮圖比對的警告；核對過畫錯、沒有結論、或之後又有新的警告都不排除
TEST(VrDualConsist, LayerCheckClearsOnlyTheWarningsBeforeIt) {
  using vr::compat::consist_outcome_name;
  vr::compat::consist_clear_t c;
  c.on_verify(true, false, 0);  // 開場例行核對，還沒有警告：不會預先排除之後的
  EXPECT_FALSE(c.cleared(0));
  EXPECT_FALSE(c.cleared(1));
  c.on_verify(false, false, 1);  // 沒有結論
  EXPECT_FALSE(c.cleared(1));
  c.on_verify(true, false, 1);
  EXPECT_TRUE(c.cleared(1));
  EXPECT_STREQ(consist_outcome_name(true, true, c.cleared(1)), "cleared");
  EXPECT_FALSE(c.cleared(2));  // 又一段不一致，還沒核對
  EXPECT_STREQ(consist_outcome_name(true, true, c.cleared(2)), "bad");
  c.on_verify(false, true, 2);  // 第二張卡真的畫錯
  c.on_verify(true, false, 2);  // 之後又對了也不排除
  EXPECT_FALSE(c.cleared(2));
  EXPECT_STREQ(consist_outcome_name(false, true, true), "warn");
}

TEST(VrDualConsist, TwoConsecutiveWrongVerifiesUpgradeOutcomeToBad) {
  using vr::compat::consist_outcome_name;
  // 好壞交錯（any_warning=false, any_bad=true）＋連續兩次確認畫錯 → bad
  {
    vr::compat::consist_clear_t c;
    c.on_verify(false, true, 0);
    EXPECT_FALSE(c.verified_wrong);
    EXPECT_STREQ(consist_outcome_name(false, true, c.cleared(0), c.verified_wrong), "warn");
    c.on_verify(false, false, 0);  // 無結論不動 streak
    EXPECT_FALSE(c.verified_wrong);
    c.on_verify(false, true, 0);
    EXPECT_TRUE(c.verified_wrong);
    EXPECT_STREQ(consist_outcome_name(false, true, c.cleared(0), c.verified_wrong), "bad");
    // 之後再收到相同仍維持 bad
    c.on_verify(true, false, 0);
    EXPECT_TRUE(c.verified_wrong);
    EXPECT_STREQ(consist_outcome_name(false, true, c.cleared(0), c.verified_wrong), "bad");
  }
  // 只有一次畫錯、或 wrong → same → wrong 不連續 → 照舊 warn
  {
    vr::compat::consist_clear_t c;
    c.on_verify(false, true, 0);
    c.on_verify(true, false, 0);
    c.on_verify(false, true, 0);
    EXPECT_FALSE(c.verified_wrong);
    EXPECT_STREQ(consist_outcome_name(false, true, c.cleared(0), c.verified_wrong), "warn");
  }
  // 縮圖全 ok 但連續兩次確認畫錯 → bad；只有一次 → ok
  {
    vr::compat::consist_clear_t c;
    c.on_verify(false, true, 0);
    EXPECT_STREQ(consist_outcome_name(false, false, c.cleared(0), c.verified_wrong), "ok");
    c.on_verify(false, true, 0);
    EXPECT_STREQ(consist_outcome_name(false, false, c.cleared(0), c.verified_wrong), "bad");
  }
}

// ── §DUAL-CONSIST-AREA（2026-12-20）：縮圖整格面積平均，消掉點取樣混疊 ────────────────────────────

TEST(VrDualConsist, ThumbFromYRowsAveragesOnePixelCheckerboard) {
  constexpr int kWidth = 2160;
  constexpr int kRows = 128;
  constexpr std::size_t kPitch = kWidth + 32;  // 驗證非緊密 row_pitch
  std::vector<uint8_t> buf(kPitch * kRows, 0);
  for (int y = 0; y < kRows; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      buf[static_cast<std::size_t>(y) * kPitch + x] = static_cast<uint8_t>(((x + y) & 1) ? 255 : 0);
    }
  }
  thumb_t out {};
  ASSERT_TRUE(vr::compat::thumb_from_y_rows(buf.data(), kPitch, kWidth, 2160, kRows, out));
  for (const uint8_t v : out) {
    EXPECT_GE(v, 126);
    EXPECT_LE(v, 129);
  }
}

TEST(VrDualConsist, ThumbFromYRowsPreservesHorizontalAndVerticalGradients) {
  constexpr int kWidth = 256;
  constexpr int kRows = 128;
  constexpr int kEdge = vr::compat::kThumbEdge;
  // 水平漸層：每一列 64 格嚴格遞增
  std::vector<uint8_t> hbuf(static_cast<std::size_t>(kWidth) * kRows, 0);
  for (int y = 0; y < kRows; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      hbuf[static_cast<std::size_t>(y) * kWidth + x] = static_cast<uint8_t>(x * 255 / (kWidth - 1));
    }
  }
  thumb_t hout {};
  ASSERT_TRUE(vr::compat::thumb_from_y_rows(hbuf.data(), kWidth, kWidth, 2160, kRows, hout));
  for (int y = 0; y < kEdge; ++y) {
    for (int x = 1; x < kEdge; ++x) {
      EXPECT_GT(hout[static_cast<std::size_t>(y) * kEdge + x], hout[static_cast<std::size_t>(y) * kEdge + x - 1]);
    }
  }
  // 垂直漸層：每一欄 64 列嚴格遞增
  std::vector<uint8_t> vbuf(static_cast<std::size_t>(kWidth) * kRows, 0);
  for (int y = 0; y < kRows; ++y) {
    const uint8_t val = static_cast<uint8_t>(y * 255 / (kRows - 1));
    std::fill_n(vbuf.data() + static_cast<std::size_t>(y) * kWidth, kWidth, val);
  }
  thumb_t vout {};
  ASSERT_TRUE(vr::compat::thumb_from_y_rows(vbuf.data(), kWidth, kWidth, 2160, kRows, vout));
  for (int x = 0; x < kEdge; ++x) {
    for (int y = 1; y < kEdge; ++y) {
      EXPECT_GT(vout[static_cast<std::size_t>(y) * kEdge + x], vout[static_cast<std::size_t>(y - 1) * kEdge + x]);
    }
  }
}

TEST(VrDualConsist, ThumbFromYRowsRepeatsRowsWhenFewerThan64) {
  constexpr int kWidth = 256;
  constexpr int kRows = 16;
  constexpr int kEdge = vr::compat::kThumbEdge;
  std::vector<uint8_t> buf(static_cast<std::size_t>(kWidth) * kRows, 0);
  for (int r = 0; r < kRows; ++r) {
    for (int x = 0; x < kWidth; ++x) {
      buf[static_cast<std::size_t>(r) * kWidth + x] = static_cast<uint8_t>(10 + r * 14 + (x / 32));
    }
  }
  thumb_t out {};
  ASSERT_TRUE(vr::compat::thumb_from_y_rows(buf.data(), kWidth, kWidth, 2160, kRows, out));
  for (int g = 0; g < kRows; ++g) {
    const int base_y = g * 4;
    for (int dy = 1; dy < 4; ++dy) {
      for (int x = 0; x < kEdge; ++x) {
        EXPECT_EQ(out[static_cast<std::size_t>(base_y + dy) * kEdge + x], out[static_cast<std::size_t>(base_y) * kEdge + x]);
      }
    }
    if (g > 0) {
      EXPECT_GT(out[static_cast<std::size_t>(base_y) * kEdge], out[static_cast<std::size_t>((g - 1) * 4) * kEdge]);
    }
  }
}

TEST(VrDualConsist, ThumbFromYRowsAvoidsHighFrequencyAliasingFalsePositive) {
  constexpr int kWidth = 2160;
  constexpr int kRows = 128;
  auto make_eye = [&](int x_offset, uint32_t seed) {
    std::vector<uint8_t> buf(static_cast<std::size_t>(kWidth) * kRows, 0);
    for (int y = 0; y < kRows; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        const uint32_t sx = static_cast<uint32_t>(x + x_offset);
        const uint32_t sy = static_cast<uint32_t>(y);
        const uint32_t b12 = hash_u32(sx / 12u, sy, seed) % 90u;
        const uint32_t b24 = hash_u32(sx / 24u, sy / 2u, seed + 17u) % 90u;
        const uint32_t fine2 = (((sx / 2u) ^ sy) & 1u) ? 40u : 0u;
        const uint32_t fine1 = (sx & 1u) ? 25u : 0u;
        buf[static_cast<std::size_t>(y) * kWidth + x] = static_cast<uint8_t>(10u + b12 + b24 + fine2 + fine1);
      }
    }
    thumb_t t {};
    EXPECT_TRUE(vr::compat::thumb_from_y_rows(buf.data(), kWidth, kWidth, 2160, kRows, t));
    return t;
  };
  // 右眼內容往左移 375 px（約 11.11 格，非格寬整數倍）
  const thumb_t tl = make_eye(0, 11u);
  const thumb_t tr = make_eye(375, 11u);
  const auto same = vr::compat::compare_thumbs(tl, tr, centered_limits(-11));
  EXPECT_EQ(same.status, vr::compat::consist_status_e::ok);
  EXPECT_TRUE(same.grad_valid);
  EXPECT_GT(same.grad_corr, 0.5);
  // 不同內容（另一個種子）仍須分得出來
  const thumb_t tr_diff = make_eye(375, 29u);
  const auto diff = vr::compat::compare_thumbs(tl, tr_diff, centered_limits(-11));
  EXPECT_TRUE(diff.grad_valid);
  EXPECT_LT(diff.grad_corr, 0.2);
}
