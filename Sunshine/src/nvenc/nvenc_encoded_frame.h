/**
 * @file src/nvenc/nvenc_encoded_frame.h
 * @brief Declarations for NVENC encoded frame.
 */
#pragma once

// standard includes
#include <cstdint>
#include <vector>

namespace nvenc {

  /**
   * @brief Encoded frame.
   */
  struct nvenc_encoded_frame {
    std::vector<uint8_t> data;
    uint64_t frame_index = 0;
    bool idr = false;
    bool after_ref_frame_invalidation = false;
    int avg_qp = -1;  ///< §VR-AV1-IDR-QUALITY：NVENC 回報的這一幀平均 QP（AV1 是 qindex 0～255；沒有＝-1），給 IDR 的 log 比前後
  };

}  // namespace nvenc
