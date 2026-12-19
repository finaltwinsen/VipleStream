/**
 * @file tests/unit/test_nvenc_periph_qp.cpp
 * @brief §VR-FOVEA-QP：周邊加粗的 QP 差分圖（nvenc/nvenc_periph_qp.h）
 */
#include "../tests_common.h"

#include <src/nvenc/nvenc_periph_qp.h>

using nvenc::make_periph_qp_map;

namespace {
  struct old_t {
    std::vector<int8_t> map;
    int avg_x100 = 0;
    uint32_t blk = 0, bw = 0, bh = 0, rows = 0;
  };

  /// 抽出來之前 nvenc_base.cpp 的算式（2.1.53），原樣照抄：不可以改成呼叫新函式
  old_t old_map(uint32_t width, uint32_t height, int videoFormat, int vrPeriphQpDelta, int vrPeriphRows) {
    old_t o;
    if (vrPeriphQpDelta > 0 && vrPeriphRows > 0) {
      const uint32_t blk = videoFormat == 0 ? 16u : (videoFormat == 1 ? 32u : 64u);
      const uint32_t bw = (width + blk - 1) / blk;
      const uint32_t bh = (height + blk - 1) / blk;
      const uint32_t periph_rows = (std::min) (bh, (uint32_t) vrPeriphRows / blk);
      const int8_t delta = (int8_t) std::clamp(vrPeriphQpDelta, 0, 30);
      o.map.assign((size_t) bw * bh, 0);
      std::fill_n(o.map.begin(), (size_t) bw * periph_rows, delta);
      o.avg_x100 = bh > 0 ? (int) (100u * (uint32_t) delta * periph_rows / bh) : 0;
      o.blk = blk;
      o.bw = bw;
      o.bh = bh;
      o.rows = periph_rows;
    }
    return o;
  }
}  // namespace

// 和抽出來之前逐格相同：三種編碼、單卡整張與一卡一眼的尺寸、不在區塊邊界的尺寸、超出範圍的設定
TEST(NvencPeriphQp, SameAsBeforeExtraction) {
  const uint32_t sizes[][2] = {{4608, 4608}, {2304, 4608}, {3456, 3456}, {1728, 3456}, {2880, 2880}, {1440, 2880}, {1442, 2882}, {100, 70}, {16, 16}, {1, 1}, {0, 0}};
  int compared = 0;
  for (const auto &s : sizes) {
    for (int fmt = 0; fmt <= 2; ++fmt) {
      for (const int delta : {-3, 0, 1, 12, 26, 30, 31, 200}) {
        for (const int rows : {-1, 0, 1, 15, 16, 31, 32, 63, 64, static_cast<int>(s[1] / 2), static_cast<int>(s[1] / 2) + 1, static_cast<int>(s[1]), 100000}) {
          const auto o = old_map(s[0], s[1], fmt, delta, rows);
          const auto n = make_periph_qp_map(s[0], s[1], fmt, delta, rows);
          ASSERT_EQ(n.map, o.map) << s[0] << 'x' << s[1] << " fmt=" << fmt << " delta=" << delta << " rows=" << rows;
          ASSERT_EQ(n.avg_x100, o.avg_x100);
          ASSERT_EQ(n.block, o.blk);
          ASSERT_EQ(n.blocks_w, o.bw);
          ASSERT_EQ(n.blocks_h, o.bh);
          ASSERT_EQ(n.periph_rows, o.rows);
          ++compared;
        }
      }
    }
  }
  EXPECT_EQ(compared, 11 * 3 * 8 * 13);
}

// 一卡一眼：每個編碼器是 tile_w × 2·tile_h，上半全視野。列數和整張（兩眼）一樣、寬是一半
TEST(NvencPeriphQp, OneEyeLayout) {
  const auto whole = make_periph_qp_map(3456, 3456, 1, 26, 1728);
  const auto eye = make_periph_qp_map(1728, 3456, 1, 26, 1728);
  EXPECT_EQ(eye.blocks_w, 54u);
  EXPECT_EQ(eye.blocks_h, 108u);
  EXPECT_EQ(eye.periph_rows, 54u);
  EXPECT_EQ(eye.map.size(), 54u * 108u);
  EXPECT_EQ(whole.blocks_h, eye.blocks_h);
  EXPECT_EQ(whole.periph_rows, eye.periph_rows);
  EXPECT_EQ(eye.map[54 * 54 - 1], 26);
  EXPECT_EQ(eye.map[54 * 54], 0);
  EXPECT_EQ(eye.avg_x100, 1300);
  EXPECT_EQ(eye.gate_qp(40), 27);
}

TEST(NvencPeriphQp, OffKeepsQp) {
  const auto off = make_periph_qp_map(3456, 3456, 1, 0, 1728);
  EXPECT_FALSE(off.enabled());
  EXPECT_EQ(off.gate_qp(33), 33);
}
