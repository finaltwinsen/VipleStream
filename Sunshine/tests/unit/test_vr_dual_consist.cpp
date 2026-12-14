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
