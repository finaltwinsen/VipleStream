/**
 * @file src/nvenc/nvenc_rfi_range.h
 * @brief §VR-RFI：NVENC reference frame invalidation 的範圍追蹤與 HEVC VR 參考緩衝上限計算。
 *
 * 純標準標頭（不依賴 Boost、Windows、NVENC），供 NvencCuda、nvenc_base 與單元測試共用同一份規則。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstdint>

namespace nvenc {

  /**
   * @brief 追蹤已編碼幀號、最後一張 IDR 與上一次作廢範圍，避免作廢後失去所有可用參考或跨過 IDR。
   */
  struct rfi_range_t {
    bool have_last = false;  ///< 編過至少一張
    uint64_t last_index = 0;  ///< 最後編好的那張的 frame_index
    bool have_idr = false;
    uint64_t idr_index = 0;  ///< 最後一張 IDR 的 frame_index
    bool have_inval = false;  ///< 上一次作廢的範圍（inval_first..inval_last）
    uint64_t inval_first = 0;
    uint64_t inval_last = 0;

    void reset() {
      *this = {};
    }

    // 這次要從 first_frame 作廢時，實際「最後一張可用參考」之後的第一張。
    // first_frame 的前一張若本身就是上一次作廢掉的（恢復點那張又丟了、或晚到的回報落在作廢範圍裡），
    // 可用的參考其實是上一次作廢範圍之前那張，範圍要從那裡接成一段算。
    uint64_t effective_first(uint64_t first_frame) const {
      if (have_inval && first_frame >= inval_first &&
          (first_frame <= inval_last || first_frame - inval_last == 1u)) {
        return inval_first;
      }
      return first_frame;
    }

    // 作廢之後，最後一張可用的參考（effective_first 的前一張）必須還在參考緩衝裡且晚於最後一張 IDR。
    bool can_cover(uint64_t first_frame, uint32_t max_ref_frames) const {
      if (!have_last || max_ref_frames <= 1u) {
        return false;
      }
      if (first_frame > last_index) {
        return false;  // 還沒編到的幀：回報有問題
      }
      if (have_idr && first_frame <= idr_index) {
        return false;  // IDR 之前的參考已經不在；IDR 本身丟了只能再送一張
      }
      const uint64_t first = effective_first(first_frame);
      if (have_idr && first <= idr_index) {
        return false;
      }
      return (last_index - first) < static_cast<uint64_t>(max_ref_frames) - 1u;
    }

    // 只有在編碼成功並產出 bitstream 時呼叫；失敗的幀不算，避免誤清先前的作廢範圍或推前 last_index。
    void note_encoded(uint64_t index, bool idr) {
      have_last = true;
      last_index = index;
      if (idr) {
        have_idr = true;
        idr_index = index;
        have_inval = false;  // IDR 之前的都不再是參考
      }
    }

    void note_invalidated(uint64_t first_frame, uint64_t last_frame) {
      inval_first = effective_first(first_frame);
      inval_last = last_frame;
      have_inval = true;
    }
  };

  /**
   * @brief §VR-RFI：VR 場次交給編碼器的參考張數。
   * @details 頭盔的解碼器沒宣告支援作廢參考時，client 在 SDP 送 maxNumReferenceFrames=1，照著用會把參考緩衝壓成 1 張、
   *          作廢參考永遠做不到（每次丟張都只能送 IDR）。協商啟用 RFI 的場次回 0＝由編碼器依畫面大小決定
   *          （hevc_vr_ref_frames），其餘照 client 給的。
   */
  constexpr int vr_num_ref_frames(bool rfi_negotiated, int sdp_ref_frames) {
    return rfi_negotiated ? 0 : sdp_ref_frames;
  }

  /**
   * @brief 依 H.265 Annex A.4.2 計算 HEVC VR 場次可使用的參考緩衝張數（夾在 5..7）。
   * @details 採用 level 5.x（MaxLumaPs=8912896）與 6.x（MaxLumaPs=35651584）的 DPB 上限減一（不含目前這張）。
   *          例如：3456x1728→7、4096x2048→5、4320x2160→7、2112x2112→7。
   */
  inline uint32_t hevc_vr_ref_frames(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) {
      return 5u;
    }
    constexpr uint64_t kLevel5MaxLumaPs = 8912896ull;
    constexpr uint64_t kLevel6MaxLumaPs = 35651584ull;
    const uint64_t pic_size = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    uint64_t max_luma_ps = 0;
    if (pic_size <= kLevel5MaxLumaPs) {
      max_luma_ps = kLevel5MaxLumaPs;
    } else if (pic_size <= kLevel6MaxLumaPs) {
      max_luma_ps = kLevel6MaxLumaPs;
    } else {
      return 5u;
    }
    uint32_t max_dpb = 6u;
    if (pic_size <= max_luma_ps / 4u) {
      max_dpb = 16u;
    } else if (pic_size <= max_luma_ps / 2u) {
      max_dpb = 12u;
    } else if (pic_size <= (max_luma_ps / 4u) * 3u) {
      max_dpb = 8u;
    }
    return std::clamp<uint32_t>(max_dpb - 1u, 5u, 7u);
  }

}  // namespace nvenc
