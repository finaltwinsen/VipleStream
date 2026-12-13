/**
 * @file tests/unit/test_display_ram_rotate.cpp
 * @brief §REVIEW-1213 H28：RAM 擷取的旋轉複製（src/platform/windows/display_ram_rotate.h）。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_display_ram_rotate（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/platform/windows/display_ram_rotate.h>

#include <vector>

namespace rr = platf::dxgi::ram_rotate;

namespace {
  // 擷取貼圖：3 寬 2 高，每個像素的值 = (y << 8) | x，列寬多 8 位元組（模擬 RowPitch 對齊）
  constexpr int kW = 3;
  constexpr int kH = 2;
  constexpr std::size_t kSrcPitch = kW * 4 + 8;

  std::vector<std::uint8_t> make_src() {
    std::vector<std::uint8_t> v(kSrcPitch * kH, 0xEE);
    for (int y = 0; y < kH; ++y) {
      for (int x = 0; x < kW; ++x) {
        const std::uint32_t px = (std::uint32_t(y) << 8) | std::uint32_t(x);
        std::memcpy(&v[y * kSrcPitch + x * 4], &px, 4);
      }
    }
    return v;
  }

  std::uint32_t at(const std::vector<std::uint8_t> &d, std::size_t pitch, int x, int y) {
    std::uint32_t px;
    std::memcpy(&px, &d[y * pitch + x * 4], 4);
    return px;
  }

  std::uint32_t tex(int x, int y) {
    return (std::uint32_t(y) << 8) | std::uint32_t(x);
  }
}  // namespace

TEST(DisplayRamRotate, IdentityCopiesRows) {
  const auto src = make_src();
  const std::size_t pitch = kW * 4;
  std::vector<std::uint8_t> dst(pitch * kH);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, dst.data(), pitch, rr::k_identity));
  for (int y = 0; y < kH; ++y) {
    for (int x = 0; x < kW; ++x) {
      EXPECT_EQ(at(dst, pitch, x, y), tex(x, y));
    }
  }
}

// 90 度：桌面 2 寬 3 高；桌面 (x, y) ← 貼圖 (y, W-1-x)，W＝桌面寬
TEST(DisplayRamRotate, Rotate90) {
  const auto src = make_src();
  const int W = kH, H = kW;
  const std::size_t pitch = W * 4;
  std::vector<std::uint8_t> dst(pitch * H);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, dst.data(), pitch, rr::k_rotate90));
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      EXPECT_EQ(at(dst, pitch, x, y), tex(y, W - 1 - x)) << x << ',' << y;
    }
  }
  // 桌面左上角＝貼圖左下角（面板順時針轉 90 度掛直式）
  EXPECT_EQ(at(dst, pitch, 0, 0), tex(0, kH - 1));
}

TEST(DisplayRamRotate, Rotate180) {
  const auto src = make_src();
  const std::size_t pitch = kW * 4;
  std::vector<std::uint8_t> dst(pitch * kH);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, dst.data(), pitch, rr::k_rotate180));
  for (int y = 0; y < kH; ++y) {
    for (int x = 0; x < kW; ++x) {
      EXPECT_EQ(at(dst, pitch, x, y), tex(kW - 1 - x, kH - 1 - y));
    }
  }
}

// 270 度：桌面 (x, y) ← 貼圖 (H-1-y, x)，H＝桌面高
TEST(DisplayRamRotate, Rotate270) {
  const auto src = make_src();
  const int W = kH, H = kW;
  const std::size_t pitch = W * 4;
  std::vector<std::uint8_t> dst(pitch * H);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, dst.data(), pitch, rr::k_rotate270));
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      EXPECT_EQ(at(dst, pitch, x, y), tex(H - 1 - y, x)) << x << ',' << y;
    }
  }
}

// 90 與 270 互為反向：轉兩次 90＝180
TEST(DisplayRamRotate, TwoQuarterTurnsEqualHalfTurn) {
  const auto src = make_src();
  std::vector<std::uint8_t> once(kH * 4 * kW);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, once.data(), kH * 4, rr::k_rotate90));
  std::vector<std::uint8_t> twice(kW * 4 * kH);
  ASSERT_TRUE(rr::copy_rotated_32bpp(once.data(), kH * 4, kH, kW, twice.data(), kW * 4, rr::k_rotate90));
  std::vector<std::uint8_t> half(kW * 4 * kH);
  ASSERT_TRUE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, half.data(), kW * 4, rr::k_rotate180));
  EXPECT_EQ(twice, half);
}

TEST(DisplayRamRotate, RejectsBadArgs) {
  const auto src = make_src();
  std::vector<std::uint8_t> dst(64);
  EXPECT_FALSE(rr::copy_rotated_32bpp(nullptr, kSrcPitch, kW, kH, dst.data(), 16, rr::k_rotate90));
  EXPECT_FALSE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, 0, kH, dst.data(), 16, rr::k_rotate90));
  // 目的列寬不夠（90 度時目的寬是 kH）
  EXPECT_FALSE(rr::copy_rotated_32bpp(src.data(), kSrcPitch, kW, kH, dst.data(), kH * 4 - 1, rr::k_rotate90));
  EXPECT_TRUE(rr::needs_rotation(rr::k_rotate90));
  EXPECT_FALSE(rr::needs_rotation(rr::k_identity));
  EXPECT_FALSE(rr::needs_rotation(rr::k_unspecified));
}
