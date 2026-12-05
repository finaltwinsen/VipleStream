/**
 * @file src/nvenc/nvenc_dual_frame.h
 * @brief §VR-DUAL-EYE：把左右眼各一張編好的影像接成一幀（格式見 VipleVr.h 的 VIPLE_VR_DUAL_*）。
 * @details 只有資料處理，不碰編碼器，方便單元測試。
 */
#pragma once

// standard includes
#include <cstdint>
#include <limits>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

// local includes
#include "nvenc_encoded_frame.h"

namespace nvenc {

  /// 一隻眼分到的碼率（kbps）。兩眼相加等於整幀的碼率，單數時左眼多 1
  constexpr int dual_eye_kbps(int total_kbps, bool left) {
    return left ? total_kbps - total_kbps / 2 : total_kbps / 2;
  }

  /**
   * @brief 左眼在前、右眼在後，最後接 13 B 的尾巴。
   * @return 任一張是空的、兩張不是同一個幀號、或只有一張是 IDR 時回空的影像（整幀算失敗，呼叫端要讓兩眼從 IDR 重來）。
   */
  inline nvenc_encoded_frame join_dual_frame(nvenc_encoded_frame left, const nvenc_encoded_frame &right) {
    if (left.data.empty() || right.data.empty() || left.frame_index != right.frame_index || left.idr != right.idr ||
        left.data.size() > std::numeric_limits<uint32_t>::max() - right.data.size() - VIPLE_VR_DUAL_TRAILER_SIZE) {
      return {};
    }
    const auto left_len = (uint32_t) left.data.size();
    left.data.reserve(left.data.size() + right.data.size() + VIPLE_VR_DUAL_TRAILER_SIZE);
    left.data.insert(left.data.end(), right.data.begin(), right.data.end());
    left.data.resize(left.data.size() + VIPLE_VR_DUAL_TRAILER_SIZE);
    viple_vr_dual_put_trailer(left.data.data() + left.data.size() - VIPLE_VR_DUAL_TRAILER_SIZE, left_len);
    left.after_ref_frame_invalidation = left.after_ref_frame_invalidation || right.after_ref_frame_invalidation;
    return left;
  }

}  // namespace nvenc
