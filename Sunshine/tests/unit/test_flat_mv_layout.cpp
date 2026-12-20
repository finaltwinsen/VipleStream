/**
 * @file tests/unit/test_flat_mv_layout.cpp
 * @brief §FLAT-MV-LAYOUT：黑邊補格與螢幕旋轉對齊的純函式單元測試（src/flat_mv_layout.h）。
 */
#include "../tests_common.h"

#include <cmath>
#include <cstdint>
#include <vector>

#include <src/flat_mv_layout.h>
#include <src/flat_mv_wire.h>

TEST(FlatMvLayout, SameAspectRatioIsIdentity) {
  {
    const auto l = flat_mv_layout::plan(2560, 1440, 160, 90, 16, 1920, 1080, 0);
    EXPECT_TRUE(l.identity());
    EXPECT_EQ(l.rotation, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 160);
    EXPECT_EQ(l.grid_h, 90);
    EXPECT_EQ(l.src_w, 2560);
    EXPECT_EQ(l.src_h, 1440);
  }
  {
    const auto l = flat_mv_layout::plan(1920, 1080, 120, 68, 16, 1280, 720, 0);
    EXPECT_TRUE(l.identity());
    EXPECT_EQ(l.grid_w, 120);
    EXPECT_EQ(l.grid_h, 68);
    EXPECT_EQ(l.src_w, 1920);
    EXPECT_EQ(l.src_h, 1080);
  }
}

TEST(FlatMvLayout, Pillarbox2560x1600To1920x1080) {
  constexpr int cell = 16;
  constexpr int gw = 160;
  constexpr int gh = 100;
  const auto l = flat_mv_layout::plan(2560, 1600, gw, gh, cell, 1920, 1080, 0);
  EXPECT_FALSE(l.identity());
  EXPECT_EQ(l.rotation, 0);
  EXPECT_EQ(l.pad_x, 9);
  EXPECT_EQ(l.pad_y, 0);
  EXPECT_EQ(l.grid_w, 178);
  EXPECT_EQ(l.grid_h, 100);
  EXPECT_EQ(l.src_w, 2848);
  EXPECT_EQ(l.src_h, 1600);

  // 第一個真實格換算到編碼影像的水平起點，與真實黑邊 96 px 誤差應小於半格（8 px 換算後）
  const double scalar = 1080.0 / 1600.0;
  const double real_bar_x = (1920.0 - 2560.0 * scalar) * 0.5;
  EXPECT_NEAR(real_bar_x, 96.0, 1e-6);
  const double mapped_x = static_cast<double>(l.pad_x * cell) * 1920.0 / static_cast<double>(l.src_w);
  const double half_cell_enc = 0.5 * cell * scalar;
  EXPECT_LT(std::abs(mapped_x - 96.0), half_cell_enc);

  std::vector<int16_t> qx(gw * gh), qy(gw * gh);
  for (int y = 0; y < gh; ++y) {
    for (int x = 0; x < gw; ++x) {
      qx[y * gw + x] = static_cast<int16_t>(x + 1);
      qy[y * gw + x] = static_cast<int16_t>(-(y + 1));
    }
  }
  std::vector<int16_t> ox, oy;
  flat_mv_layout::apply(l, qx.data(), qy.data(), gw, gh, ox, oy);
  ASSERT_EQ(ox.size(), static_cast<size_t>(l.grid_w * l.grid_h));
  ASSERT_EQ(oy.size(), static_cast<size_t>(l.grid_w * l.grid_h));
  for (int y = 0; y < l.grid_h; ++y) {
    for (int x = 0; x < l.grid_w; ++x) {
      const size_t di = static_cast<size_t>(y) * l.grid_w + x;
      if (x < l.pad_x || x >= l.pad_x + gw) {
        EXPECT_EQ(ox[di], 0);
        EXPECT_EQ(oy[di], 0);
      } else {
        const size_t si = static_cast<size_t>(y) * gw + (x - l.pad_x);
        EXPECT_EQ(ox[di], qx[si]);
        EXPECT_EQ(oy[di], qy[si]);
      }
    }
  }
}

TEST(FlatMvLayout, Letterbox1920x1080To1920x1200And3440x1440To1920x1080) {
  {
    const auto l = flat_mv_layout::plan(1920, 1080, 120, 68, 16, 1920, 1200, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 4);
    EXPECT_EQ(l.grid_w, 120);
    EXPECT_EQ(l.grid_h, 76);
    EXPECT_EQ(l.src_w, 1920);
    EXPECT_EQ(l.src_h, 1208);
  }
  {
    const auto l = flat_mv_layout::plan(3440, 1440, 215, 90, 16, 1920, 1080, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 15);
    EXPECT_EQ(l.grid_w, 215);
    EXPECT_EQ(l.grid_h, 120);
    EXPECT_EQ(l.src_w, 3440);
    EXPECT_EQ(l.src_h, 1920);
  }
}

TEST(FlatMvLayout, DisplacementScaleWithinOnePercent) {
  struct case_t {
    int sw, sh, gw, gh, cell, ew, eh;
  };
  const case_t cases[] = {
    {3440, 1440, 215, 90, 16, 1920, 1080},
    {2560, 1600, 160, 100, 16, 1920, 1080},
    {1920, 1080, 120, 68, 16, 1920, 1200},
  };
  for (const auto &c : cases) {
    const auto l = flat_mv_layout::plan(c.sw, c.sh, c.gw, c.gh, c.cell, c.ew, c.eh, 0);
    const double sx = static_cast<double>(c.ew) / static_cast<double>(c.sw);
    const double sy = static_cast<double>(c.eh) / static_cast<double>(c.sh);
    const double scalar = sx < sy ? sx : sy;
    const double expected = 16.0 * scalar;
    const double got_x = 16.0 * static_cast<double>(c.ew) / static_cast<double>(l.src_w);
    const double got_y = 16.0 * static_cast<double>(c.eh) / static_cast<double>(l.src_h);
    EXPECT_LT(std::abs(got_x - expected) / expected, 0.01);
    EXPECT_LT(std::abs(got_y - expected) / expected, 0.01);
  }
}

TEST(FlatMvLayout, Rotate90_180_270) {
  constexpr int gw = 3;
  constexpr int gh = 2;
  constexpr int cell = 16;
  // 每個格放不同的 (qx, qy)，並在 (2, 1) 放 -32768 驗證取負號夾成 32767
  const std::vector<int16_t> qx = {10, 20, 30, 40, 50, -32768};
  const std::vector<int16_t> qy = {-1, -2, -3, -4, -32768, 6};

  auto neg_expect = [](int16_t v) -> int16_t {
    return v == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-v);
  };

  // 90 度：W=2, H=3；桌面 (x, y) ← 貼圖 (y, W-1-x)；ox=-qy, oy=qx
  {
    const auto l = flat_mv_layout::plan(45, 30, gw, gh, cell, 0, 0, 1);
    EXPECT_EQ(l.rotation, 1);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 2);
    EXPECT_EQ(l.grid_h, 3);
    EXPECT_EQ(l.src_w, 2 * cell);
    EXPECT_EQ(l.src_h, 3 * cell);
    std::vector<int16_t> ox, oy;
    flat_mv_layout::apply(l, qx.data(), qy.data(), gw, gh, ox, oy);
    for (int y = 0; y < 3; ++y) {
      for (int x = 0; x < 2; ++x) {
        const int tx = y;
        const int ty = 2 - 1 - x;
        const size_t si = static_cast<size_t>(ty) * gw + tx;
        const size_t di = static_cast<size_t>(y) * 2 + x;
        EXPECT_EQ(ox[di], neg_expect(qy[si])) << x << ',' << y;
        EXPECT_EQ(oy[di], qx[si]) << x << ',' << y;
      }
    }
    EXPECT_EQ(ox[1 * 2 + 0], INT16_MAX);  // 貼圖 (1,1) 的 qy=-32768 轉正後 ox=32767
  }

  // 180 度：W=3, H=2；桌面 (x, y) ← 貼圖 (W-1-x, H-1-y)；ox=-qx, oy=-qy
  {
    const auto l = flat_mv_layout::plan(45, 30, gw, gh, cell, 0, 0, 2);
    EXPECT_EQ(l.rotation, 2);
    EXPECT_EQ(l.grid_w, 3);
    EXPECT_EQ(l.grid_h, 2);
    EXPECT_EQ(l.src_w, 3 * cell);
    EXPECT_EQ(l.src_h, 2 * cell);
    std::vector<int16_t> ox, oy;
    flat_mv_layout::apply(l, qx.data(), qy.data(), gw, gh, ox, oy);
    for (int y = 0; y < 2; ++y) {
      for (int x = 0; x < 3; ++x) {
        const int tx = 3 - 1 - x;
        const int ty = 2 - 1 - y;
        const size_t si = static_cast<size_t>(ty) * gw + tx;
        const size_t di = static_cast<size_t>(y) * 3 + x;
        EXPECT_EQ(ox[di], neg_expect(qx[si])) << x << ',' << y;
        EXPECT_EQ(oy[di], neg_expect(qy[si])) << x << ',' << y;
      }
    }
    EXPECT_EQ(ox[0], INT16_MAX);  // 貼圖 (2,1) 的 qx=-32768 取負夾成 32767
  }

  // 270 度：W=2, H=3；桌面 (x, y) ← 貼圖 (H-1-y, x)；ox=qy, oy=-qx
  {
    const auto l = flat_mv_layout::plan(45, 30, gw, gh, cell, 0, 0, 3);
    EXPECT_EQ(l.rotation, 3);
    EXPECT_EQ(l.grid_w, 2);
    EXPECT_EQ(l.grid_h, 3);
    EXPECT_EQ(l.src_w, 2 * cell);
    EXPECT_EQ(l.src_h, 3 * cell);
    std::vector<int16_t> ox, oy;
    flat_mv_layout::apply(l, qx.data(), qy.data(), gw, gh, ox, oy);
    for (int y = 0; y < 3; ++y) {
      for (int x = 0; x < 2; ++x) {
        const int tx = 3 - 1 - y;
        const int ty = x;
        const size_t si = static_cast<size_t>(ty) * gw + tx;
        const size_t di = static_cast<size_t>(y) * 2 + x;
        EXPECT_EQ(ox[di], qy[si]) << x << ',' << y;
        EXPECT_EQ(oy[di], neg_expect(qx[si])) << x << ',' << y;
      }
    }
    EXPECT_EQ(oy[0 * 2 + 1], INT16_MAX);  // 貼圖 (2,1) 的 qx=-32768 取負夾成 32767
  }

  // 旋轉＋補格同時套用：直立畫面轉正後送入橫向 1920x1080，左右補零、中間轉正
  {
    const auto l = flat_mv_layout::plan(1920, 1080, 120, 68, 16, 1920, 1080, 1);
    EXPECT_EQ(l.rotation, 1);
    EXPECT_GT(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    std::vector<int16_t> src_x(120 * 68, 5), src_y(120 * 68, -7);
    std::vector<int16_t> ox, oy;
    flat_mv_layout::apply(l, src_x.data(), src_y.data(), 120, 68, ox, oy);
    EXPECT_EQ(ox[0], 0);
    EXPECT_EQ(oy[0], 0);
    const size_t mid = static_cast<size_t>(l.pad_x);
    EXPECT_EQ(ox[mid], 7);
    EXPECT_EQ(oy[mid], 5);
  }
}

TEST(FlatMvLayout, NoPadWhenUnknownOrOverLimit) {
  // enc_w = 0：不補格，但 rotation 仍生效
  {
    const auto l = flat_mv_layout::plan(2560, 1600, 160, 100, 16, 0, 1080, 0);
    EXPECT_TRUE(l.identity());
    EXPECT_EQ(l.grid_w, 160);
    EXPECT_EQ(l.grid_h, 100);
    EXPECT_EQ(l.src_w, 2560);
    EXPECT_EQ(l.src_h, 1600);
  }
  {
    const auto l = flat_mv_layout::plan(1920, 1080, 120, 68, 16, 0, 1080, 1);
    EXPECT_EQ(l.rotation, 1);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 68);
    EXPECT_EQ(l.grid_h, 120);
    EXPECT_EQ(l.src_w, 68 * 16);
    EXPECT_EQ(l.src_h, 120 * 16);
  }
  // 補完超過 k_max_grid（1024）但未超過 65535 與 Vulkan client 格數上限：不補格
  {
    // 不擋的話 pad_x=508、grid_w=1026>1024、src_w=8208<=65535、1026*125=128250<=1027*127=130429
    const auto l = flat_mv_layout::plan(80, 1000, 10, 125, 8, 8200, 1000, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 10);
    EXPECT_EQ(l.grid_h, 125);
    EXPECT_EQ(l.src_w, 80);
    EXPECT_EQ(l.src_h, 1000);
  }
  {
    // 垂直對稱案例：不擋的話 pad_y=508、grid_h=1026>1024、src_h=8208<=65535、125*1026<=130429
    const auto l = flat_mv_layout::plan(1000, 80, 125, 10, 8, 1000, 8200, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 125);
    EXPECT_EQ(l.grid_h, 10);
    EXPECT_EQ(l.src_w, 1000);
    EXPECT_EQ(l.src_h, 80);
  }
  // 補完 src 超過 65535（grid_h=1024 剛好不超 k_max_grid，且 1000*1024=1024000<=1002*1026=1028052）：不補格
  {
    const auto l = flat_mv_layout::plan(64000, 16000, 1000, 250, 64, 8000, 8192, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 1000);
    EXPECT_EQ(l.grid_h, 250);
    EXPECT_EQ(l.src_w, 64000);
    EXPECT_EQ(l.src_h, 16000);
  }
}

TEST(FlatMvLayout, RespectsVulkanClientCellCap) {
  // 5120x1440 → 1920x1080：補格後 320*180=57600 > ((1920+7)/8+2)*((1080+7)/8+2)=33154 → 不補格
  {
    const auto l = flat_mv_layout::plan(5120, 1440, 320, 90, 16, 1920, 1080, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 320);
    EXPECT_EQ(l.grid_h, 90);
    EXPECT_EQ(l.src_w, 5120);
    EXPECT_EQ(l.src_h, 1440);
  }
  // 3440x1440 → 1920x1080：補格後 215*120=25800 <= 33154 → 仍補 15 格
  {
    const auto l = flat_mv_layout::plan(3440, 1440, 215, 90, 16, 1920, 1080, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 15);
    EXPECT_EQ(l.grid_w, 215);
    EXPECT_EQ(l.grid_h, 120);
    EXPECT_EQ(l.src_w, 3440);
    EXPECT_EQ(l.src_h, 1920);
  }
  // 3440x1440 → 1600x900：補格後 215*120=25800 > 23230 → 不補格
  {
    const auto l = flat_mv_layout::plan(3440, 1440, 215, 90, 16, 1600, 900, 0);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 215);
    EXPECT_EQ(l.grid_h, 90);
    EXPECT_EQ(l.src_w, 3440);
    EXPECT_EQ(l.src_h, 1440);
  }
  // 直立 1080p → 1280x720：補格後 214*120=25680 > 14904 → 不補格，但旋轉仍生效
  {
    const auto l = flat_mv_layout::plan(1920, 1080, 120, 68, 16, 1280, 720, 1);
    EXPECT_EQ(l.rotation, 1);
    EXPECT_EQ(l.pad_x, 0);
    EXPECT_EQ(l.pad_y, 0);
    EXPECT_EQ(l.grid_w, 68);
    EXPECT_EQ(l.grid_h, 120);
    EXPECT_EQ(l.src_w, 68 * 16);
    EXPECT_EQ(l.src_h, 120 * 16);
  }
}

TEST(FlatMvLayout, WireEncodeDecodeRoundTripAfterLayout) {
  auto check_case = [](int sw, int sh, int gw, int gh, int cell_log2, int ew, int eh, int rot) {
    const int cell = 1 << cell_log2;
    const auto l = flat_mv_layout::plan(sw, sh, gw, gh, cell, ew, eh, rot);
    ASSERT_FALSE(l.identity());
    std::vector<int16_t> qx(gw * gh), qy(gw * gh);
    for (int y = 0; y < gh; ++y) {
      for (int x = 0; x < gw; ++x) {
        const size_t i = static_cast<size_t>(y) * gw + x;
        qx[i] = static_cast<int16_t>((x % 7) - 3);
        qy[i] = static_cast<int16_t>((y % 5) - 2);
      }
    }
    std::vector<int16_t> ox, oy;
    flat_mv_layout::apply(l, qx.data(), qy.data(), gw, gh, ox, oy);

    flat_mv_wire::header_t h {};
    h.version = flat_mv_wire::k_version;
    h.cell_log2 = static_cast<uint8_t>(cell_log2);
    h.step_q3 = 8;
    h.grid_w = static_cast<uint16_t>(l.grid_w);
    h.grid_h = static_cast<uint16_t>(l.grid_h);
    h.src_w = static_cast<uint16_t>(l.src_w);
    h.src_h = static_cast<uint16_t>(l.src_h);

    std::vector<uint8_t> body;
    flat_mv_wire::encode(h, ox.data(), oy.data(), body);
    flat_mv_wire::header_t out_h {};
    std::vector<int16_t> dx, dy;
    ASSERT_TRUE(flat_mv_wire::decode(body.data(), body.size(), out_h, dx, dy));
    EXPECT_EQ(out_h.grid_w, h.grid_w);
    EXPECT_EQ(out_h.grid_h, h.grid_h);
    EXPECT_EQ(out_h.src_w, h.src_w);
    EXPECT_EQ(out_h.src_h, h.src_h);
    EXPECT_EQ(dx, ox);
    EXPECT_EQ(dy, oy);
  };

  check_case(2560, 1600, 160, 100, 4, 1920, 1080, 0);
  check_case(1920, 1080, 120, 68, 4, 1920, 1080, 1);
}
