/**
 * @file src/nvenc/av1_seq_header.h
 * @brief 從 NVENC 回傳的 AV1 sequence header OBU 取出 seq_level_idx／seq_tier。
 *
 * VipleStream §SF-PARAMSETS：HEVC 可以在 SPS 裡把 level（與 tier）釘死，AV1 對應的是
 * sequence header 的 seq_level_idx／seq_tier。NVENC 產生位元流後用 NvEncGetSequenceParams()
 * 讀回來，這裡只做「找到 OBU_SEQUENCE_HEADER、依 AV1 規格 §5.5 走到 operating point 0 的
 * level／tier」這件小事，不引入 libaom／dav1d 依賴，單元測試可以獨立編譯。
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace nvenc_av1 {
  struct seq_header_info {
    uint32_t seq_profile = 0;
    uint32_t seq_level_idx = 0;
    uint32_t seq_tier = 0;  ///< 只有 seq_level_idx > 7 才有這個位元；否則為 0（Main）
    bool reduced_still_picture_header = false;
  };

  /// AV1 位元讀取器（高位在前）。越界後 read() 回 0 並把 ok 設為 false。
  class bit_reader {
  public:
    bit_reader(const uint8_t *data, size_t size): data {data}, size {size} {}

    uint32_t read(int bits) {
      uint32_t value = 0;
      for (int i = 0; i < bits; i++) {
        if (pos >= size * 8) {
          ok = false;
          return 0;
        }
        const auto byte = data[pos >> 3];
        const auto bit = (byte >> (7 - (pos & 7))) & 1;
        value = (value << 1) | bit;
        pos++;
      }
      return value;
    }

    /// uvlc()：leadingZeros 個 0、一個 1，再讀 leadingZeros 位。
    uint32_t read_uvlc() {
      int leading_zeros = 0;
      while (ok && read(1) == 0) {
        leading_zeros++;
        if (leading_zeros > 32) {
          ok = false;
          return 0;
        }
      }
      if (!ok) {
        return 0;
      }
      if (leading_zeros == 0) {
        return 0;
      }
      // §REVIEW-1215 R004：AV1 規格 leadingZeros >= 32 直接回 (1 << 32) - 1，不可執行 1u << 32（未定義行為）
      if (leading_zeros >= 32) {
        return 0xFFFFFFFFu;
      }
      return ((1u << leading_zeros) - 1) + read(leading_zeros);
    }

    bool good() const { return ok; }

  private:
    const uint8_t *data;
    size_t size;
    size_t pos = 0;
    bool ok = true;
  };

  /// 解析 sequence_header_obu() 的酬載（不含 OBU header／size 欄位）。
  inline bool parse_sequence_header_payload(const uint8_t *payload, size_t size, seq_header_info &out) {
    bit_reader r {payload, size};

    out.seq_profile = r.read(3);
    r.read(1);  // still_picture
    out.reduced_still_picture_header = r.read(1) != 0;

    uint32_t operating_points_cnt_minus_1 = 0;
    uint32_t buffer_delay_length_minus_1 = 0;
    bool decoder_model_info_present = false;

    if (!out.reduced_still_picture_header) {
      const bool timing_info_present = r.read(1) != 0;
      if (timing_info_present) {
        r.read(32);  // num_units_in_display_tick
        r.read(32);  // time_scale
        if (r.read(1)) {  // equal_picture_interval
          r.read_uvlc();  // num_ticks_per_picture_minus_1
        }
        // decoder_model_info_present_flag 只在 timing_info_present=1 時才存在（AV1 §5.5.1）
        decoder_model_info_present = r.read(1) != 0;
        if (decoder_model_info_present) {
          buffer_delay_length_minus_1 = r.read(5);
          r.read(32);  // num_units_in_decoding_tick
          r.read(5);   // buffer_removal_time_length_minus_1
          r.read(5);   // frame_presentation_time_length_minus_1
        }
      }

      const bool initial_display_delay_present = r.read(1) != 0;
      operating_points_cnt_minus_1 = r.read(5);

      for (uint32_t i = 0; i <= operating_points_cnt_minus_1 && r.good(); i++) {
        r.read(12);  // operating_point_idc
        const uint32_t seq_level_idx = r.read(5);
        uint32_t seq_tier = 0;
        if (seq_level_idx > 7) {
          seq_tier = r.read(1);
        }
        if (i == 0) {
          out.seq_level_idx = seq_level_idx;
          out.seq_tier = seq_tier;
        }
        if (decoder_model_info_present && r.read(1)) {  // decoder_model_present_for_this_op
          const int delay_bits = static_cast<int>(buffer_delay_length_minus_1) + 1;
          r.read(delay_bits);  // decoder_buffer_delay
          r.read(delay_bits);  // encoder_buffer_delay
          r.read(1);           // low_delay_mode_flag
        }
        if (initial_display_delay_present && r.read(1)) {  // initial_display_delay_present_for_this_op
          r.read(4);  // initial_display_delay_minus_1
        }
      }
    }
    else {
      // reduced_still_picture_header=1：operating_points_cnt_minus_1 推定为 0、沒有 operating_point_idc。
      const uint32_t seq_level_idx = r.read(5);
      out.seq_level_idx = seq_level_idx;
      out.seq_tier = seq_level_idx > 7 ? r.read(1) : 0;
    }

    return r.good();
  }

  /// 在 NVENC 回傳的 sequence params 裡找 OBU_SEQUENCE_HEADER（obu_type=1）並解析。
  /// NVENC 的 AV1 輸出是「OBU + LEB128 size」格式（outputAnnexBFormat=0）；這裡也容許前面
  /// 有 temporal delimiter 或其他 OBU。找不到或語法不完整回 false。
  inline bool parse_sequence_params(const uint8_t *data, size_t size, seq_header_info &out) {
    if (!data || size < 2) {
      return false;
    }

    const auto try_at = [&](size_t start) -> bool {
      size_t pos = start;
      while (pos + 2 <= size) {
        const uint8_t obu_header = data[pos];
        if (obu_header & 0x80) {  // forbidden_bit
          return false;
        }
        const uint32_t obu_type = (obu_header >> 3) & 0x0F;
        const bool extension_flag = (obu_header >> 2) & 1;
        const bool has_size_field = (obu_header >> 1) & 1;
        size_t p = pos + 1 + (extension_flag ? 1 : 0);
        if (p > size) {
          return false;
        }

        size_t obu_size = size - p;
        if (has_size_field) {
          // LEB128
          uint64_t value = 0;
          int shift = 0;
          bool terminated = false;
          while (p < size && shift <= 56) {
            const uint8_t byte = data[p++];
            value |= static_cast<uint64_t>(byte & 0x7F) << shift;
            shift += 7;
            if ((byte & 0x80) == 0) {
              terminated = true;
              break;
            }
          }
          if (!terminated) {
            return false;
          }
          obu_size = static_cast<size_t>(value);
        }
        else if (obu_type == 2) {
          // OBU_TEMPORAL_DELIMITER 依規範沒有酬載；有些包裝不帶 size 欄位。
          obu_size = 0;
        }

        if (p + obu_size > size) {
          // 最後一個 OBU 沒帶 size 或長度不合理：能解析到這裡就試，否則失敗
          if (obu_type == 1 && p <= size) {
            return parse_sequence_header_payload(data + p, size - p, out);
          }
          return false;
        }

        if (obu_type == 1) {
          return parse_sequence_header_payload(data + p, obu_size, out);
        }
        pos = p + obu_size;
      }
      return false;
    };

    // 正常情況從第一個 OBU 開始走。少數版本會在 sequence params 前面加 start code 或
    // 長度欄位；那個時候用「逐位元組找合法的 sequence header OBU」當後備。
    if (try_at(0)) {
      return true;
    }
    for (size_t i = 0; i + 2 < size; i++) {
      if ((data[i] & 0x80) == 0 && ((data[i] >> 3) & 0x0F) == 1 && ((data[i] >> 1) & 1)) {
        if (try_at(i)) {
          return true;
        }
      }
    }
    return false;
  }
}  // namespace nvenc_av1
