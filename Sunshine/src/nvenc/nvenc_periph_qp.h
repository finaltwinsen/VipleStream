/**
 * @file src/nvenc/nvenc_periph_qp.h
 * @brief §VR-FOVEA-QP：分塊的 VR 串流周邊加粗用的 NVENC QP 差分圖（nvenc_base 與 Linux／runtime 路徑的 NvencCuda 共用）。
 *
 * 分塊時畫面最上面 rows 列像素是全視野那一塊（縮小過、只填注視點那塊以外的地方），QP 加 delta。差分圖每個編碼區塊一個值，
 * 疊在位元率控制選的 QP 上，所以 CBR 照常運作，省下的位元自然流到注視點那塊。內容整場不變，每一幀交同一份。
 *
 * 純函式、只依賴標準函式庫（nvenc_cuda.cpp 的獨立測試不能拉進 video／logging）；測試 tests/unit/test_nvenc_periph_qp.cpp。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nvenc {

  struct periph_qp_map_t {
    std::vector<int8_t> map;  ///< 逐列排；空＝不用差分圖
    uint32_t block = 0;  ///< 編碼區塊的邊長：H.264 巨集區塊 16、HEVC CTB 32、AV1 superblock 64
    uint32_t blocks_w = 0;
    uint32_t blocks_h = 0;
    uint32_t periph_rows = 0;  ///< 加粗的區塊列數
    int delta = 0;  ///< 夾過之後的值（0～30）
    int avg_x100 = 0;  ///< 整張圖的平均值 ×100

    bool enabled() const {
      return !map.empty();
    }

    /// 回報給 ABR 的平均 QP：周邊那塊刻意加粗的量不算畫質變差，扣掉整張圖的平均
    int gate_qp(int frame_avg_qp) const {
      return frame_avg_qp - (avg_x100 + 50) / 100;
    }
  };

  /**
   * @param video_format 0 H.264、1 HEVC、2 AV1
   * @param qp_delta 加多少（≤ 0＝不用差分圖；上限 30）
   * @param rows 最上面幾列像素是周邊（≤ 0＝不用差分圖）
   */
  inline periph_qp_map_t make_periph_qp_map(uint32_t width, uint32_t height, int video_format, int qp_delta, int rows) {
    periph_qp_map_t m;
    if (qp_delta <= 0 || rows <= 0) {
      return m;
    }
    m.block = video_format == 0 ? 16u : (video_format == 1 ? 32u : 64u);
    m.blocks_w = (width + m.block - 1) / m.block;
    m.blocks_h = (height + m.block - 1) / m.block;
    // 只有整個區塊都落在上半張的列才加；交界不在區塊邊界時，跨界那一列留給注視點那塊的品質
    m.periph_rows = (std::min) (m.blocks_h, static_cast<uint32_t>(rows) / m.block);
    m.delta = std::clamp(qp_delta, 0, 30);
    m.map.assign(static_cast<size_t>(m.blocks_w) * m.blocks_h, 0);
    std::fill_n(m.map.begin(), static_cast<size_t>(m.blocks_w) * m.periph_rows, static_cast<int8_t>(m.delta));
    m.avg_x100 = m.blocks_h > 0 ? static_cast<int>(100u * static_cast<uint32_t>(m.delta) * m.periph_rows / m.blocks_h) : 0;
    return m;
  }

}  // namespace nvenc
