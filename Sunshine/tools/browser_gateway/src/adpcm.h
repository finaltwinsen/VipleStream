/**
 * @file adpcm.h
 * @brief 聲音的簡單壓縮（IMA ADPCM，每個樣本 4 位元）。只有邏輯，測試直接用；瀏覽器那一半是 adpcm.js。
 *
 * 給沒有 Opus 解碼器的瀏覽器：解碼只要查表加減，任何瀏覽器都做得到。不直接送 PCM，是因為那要 1.5 Mbps，慢的線路放不下；
 * 而且 10 毫秒 1920 位元組在 WebRTC 要拆成兩個封包，掉一個就整包沒用。壓過是 496 位元組，約 0.4 Mbps。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace gw {
  namespace adpcm {
    constexpr size_t header_size = 8;  ///< 每個聲道 i16 預測值、u8 步距索引、u8 0；每包都帶，掉了前一包也解得對

    constexpr std::array<int, 89> steps {
      7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
      190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
      2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
      18500, 20350, 22385, 24623, 27086, 29794, 32767
    };
    constexpr std::array<int, 8> moves {-1, -1, -1, -1, 2, 4, 6, 8};

    struct channel_t {
      int value {};
      int index {};

      /// 解碼器看到這個代碼之後的樣子；編碼時也照這個走，兩邊才不會越差越多
      void apply(int code) {
        const int step = steps[static_cast<size_t>(index)];
        const int delta = (step >> 3) + (code & 4 ? step : 0) + (code & 2 ? step >> 1 : 0) + (code & 1 ? step >> 2 : 0);
        value = std::clamp(code & 8 ? value - delta : value + delta, -32768, 32767);
        index = std::clamp(index + moves[static_cast<size_t>(code & 7)], 0, 88);
      }

      int encode(int sample) {
        int step = steps[static_cast<size_t>(index)];
        int diff = sample - value;
        int code = 0;
        if (diff < 0) {
          code = 8;
          diff = -diff;
        }
        for (int bit = 4; bit; bit >>= 1, step >>= 1) {
          if (diff >= step) {
            code |= bit;
            diff -= step;
          }
        }
        apply(code);
        return code;
      }
    };

    /// 雙聲道。out 要有 header_size + frames 個位元組：每個樣本一個位元組，低 4 位左、高 4 位右
    class encoder_t {
    public:
      void encode(const int16_t *pcm, size_t frames, uint8_t *out) {
        for (const auto &c : channels) {
          *out++ = static_cast<uint8_t>(c.value);
          *out++ = static_cast<uint8_t>(c.value >> 8);
          *out++ = static_cast<uint8_t>(c.index);
          *out++ = 0;
        }
        for (size_t i = 0; i < frames; ++i, pcm += 2) {
          const int left = channels[0].encode(pcm[0]);
          *out++ = static_cast<uint8_t>(left | channels[1].encode(pcm[1]) << 4);
        }
      }

    private:
      std::array<channel_t, 2> channels {};
    };
  }  // namespace adpcm
}  // namespace gw
