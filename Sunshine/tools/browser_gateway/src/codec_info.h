/**
 * @file codec_info.h
 * @brief 編碼種類，以及從關鍵幀讀出瀏覽器 VideoDecoder 要的 codec 字串。
 */
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace gw {
  enum class codec_e {
    h264,
    hevc,
    av1
  };

  std::string_view codec_name(codec_e codec);
  std::optional<codec_e> codec_from_name(std::string_view name);

  /**
   * @brief 從關鍵幀的 SPS／sequence header 組出 WebCodecs 的 codec 字串（avc1.64002a、hev1.1.6.L120.B0、av01.0.08M.08）。
   *
   * 照實際的位元流講，不照請求的解析度猜：等級寫太低時有些瀏覽器的硬體解碼器會拒絕。讀不到時回一個保守的預設值。
   */
  std::string codec_string(codec_e codec, std::span<const uint8_t> key_frame);

  /// server 附在影像尾端的動態向量（格式見 Sunshine/src/flat_mv_wire.h）從哪裡開始；沒有就回影像長度
  size_t motion_offset(codec_e codec, std::span<const uint8_t> frame);
}  // namespace gw
