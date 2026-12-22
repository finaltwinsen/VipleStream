/**
 * @file codec_info.cpp
 */
#include "codec_info.h"

#include "util.h"

#include <algorithm>
#include <format>

namespace gw {
  namespace {
    /// 找第一個符合的 NAL，回傳去掉起始碼與防競爭位元組（00 00 03）後的內容。只看開頭 4 KB：參數集一定在最前面。
    template<class Match>
    bytes_t find_nal(std::span<const uint8_t> data, Match match) {
      const size_t end = std::min<size_t>(data.size(), 4096);
      for (size_t i = 0; i + 3 < end; ++i) {
        if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
          continue;
        }
        const size_t start = i + 3;
        if (!match(data[start])) {
          i = start - 1;
          continue;
        }
        bytes_t out;
        int zeros = 0;
        for (size_t k = start; k < end && out.size() < 64; ++k) {
          if (zeros >= 2 && data[k] == 3) {
            zeros = 0;
            continue;
          }
          if (zeros >= 2 && data[k] <= 1) {
            break;  // 下一個起始碼
          }
          zeros = data[k] == 0 ? zeros + 1 : 0;
          out.push_back(data[k]);
        }
        return out;
      }
      return {};
    }

    std::string hevc_string(std::span<const uint8_t> key_frame) {
      const auto sps = find_nal(key_frame, [](uint8_t b) {
        return ((b >> 1) & 0x3F) == 33;
      });
      // 2 位元組 NAL 標頭＋1 位元組（vps id、max sub layers、nesting）之後就是 profile_tier_level
      if (sps.size() < 3 + 12) {
        return "hev1.1.6.L123.B0";
      }
      const uint8_t *ptl = sps.data() + 3;
      constexpr std::string_view spaces[4] = {"", "A", "B", "C"};
      const int profile = ptl[0] & 0x1F;
      const char tier = (ptl[0] & 0x20) ? 'H' : 'L';
      const uint32_t flags = static_cast<uint32_t>(ptl[1]) << 24 | ptl[2] << 16 | ptl[3] << 8 | ptl[4];
      uint32_t reversed = 0;  // ISO 14496-15 附錄 E：相容旗標以反過來的位元順序寫成十六進位
      for (int i = 0; i < 32; ++i) {
        reversed |= ((flags >> i) & 1) << (31 - i);
      }
      std::string out = std::format("hev1.{}{}.{:X}.{}{}", spaces[ptl[0] >> 6], profile, reversed, tier, static_cast<int>(ptl[11]));
      int last = 10;
      while (last >= 5 && ptl[last] == 0) {
        --last;
      }
      for (int i = 5; i <= last; ++i) {
        out += std::format(".{:X}", static_cast<int>(ptl[i]));
      }
      return out;
    }

    class bit_reader_t {
    public:
      explicit bit_reader_t(std::span<const uint8_t> d):
          data {d} {
      }

      uint32_t read(int n) {
        uint32_t v = 0;
        while (n-- > 0) {
          const size_t byte = pos >> 3;
          v = v << 1 | (byte < data.size() ? (data[byte] >> (7 - (pos & 7))) & 1 : 0);
          failed |= byte >= data.size();
          ++pos;
        }
        return v;
      }

      bool ok() const {
        return !failed;
      }

    private:
      std::span<const uint8_t> data;
      size_t pos {};
      bool failed {};
    };

    std::string av1_string(std::span<const uint8_t> data) {
      constexpr auto fallback = "av01.0.08M.08";
      size_t i = 0;
      while (i < data.size()) {
        const uint8_t header = data[i++];
        const int type = (header >> 3) & 15;
        if (header & 4) {
          ++i;
        }
        if (!(header & 2)) {
          return fallback;
        }
        uint64_t size = 0;
        for (int k = 0; k < 8; ++k) {
          if (i >= data.size()) {
            return fallback;
          }
          const uint8_t b = data[i++];
          size |= static_cast<uint64_t>(b & 0x7F) << (k * 7);
          if (!(b & 0x80)) {
            break;
          }
        }
        if (size > data.size() - i) {
          return fallback;
        }
        if (type != 1) {
          i += static_cast<size_t>(size);
          continue;
        }
        bit_reader_t r {data.subspan(i, static_cast<size_t>(size))};
        const auto profile = r.read(3);
        r.read(1);  // still_picture
        if (r.read(1)) {  // reduced_still_picture_header
          return fallback;
        }
        if (r.read(1)) {  // timing_info_present_flag：有些硬體編碼器會寫
          r.read(32);
          r.read(32);
          if (r.read(1)) {  // equal_picture_interval → uvlc
            int zeros = 0;
            while (r.ok() && zeros < 32 && !r.read(1)) {
              ++zeros;
            }
            r.read(zeros);
          }
          if (r.read(1)) {  // decoder_model_info_present_flag：後面每一層還有額外欄位，不往下猜
            return fallback;
          }
        }
        r.read(1);  // initial_display_delay_present_flag
        r.read(5);  // operating_points_cnt_minus_1
        r.read(12);  // operating_point_idc[0]
        const auto level = r.read(5);
        const auto tier = level > 7 ? r.read(1) : 0;
        if (!r.ok()) {
          return fallback;
        }
        return std::format("av01.{}.{:02}{}.08", profile, level, tier ? 'H' : 'M');
      }
      return fallback;
    }
  }  // namespace

  std::string_view codec_name(codec_e codec) {
    switch (codec) {
      case codec_e::hevc:
        return "hevc";
      case codec_e::av1:
        return "av1";
      default:
        return "h264";
    }
  }

  std::optional<codec_e> codec_from_name(std::string_view name) {
    if (name == "h264") {
      return codec_e::h264;
    }
    if (name == "hevc" || name == "h265") {
      return codec_e::hevc;
    }
    if (name == "av1") {
      return codec_e::av1;
    }
    return std::nullopt;
  }

  std::string codec_string(codec_e codec, std::span<const uint8_t> key_frame) {
    if (codec == codec_e::hevc) {
      return hevc_string(key_frame);
    }
    if (codec == codec_e::av1) {
      return av1_string(key_frame);
    }
    const auto sps = find_nal(key_frame, [](uint8_t b) {
      return (b & 0x1F) == 7;
    });
    if (sps.size() < 4) {
      return "avc1.64002a";
    }
    return std::format("avc1.{:02x}{:02x}{:02x}", sps[1], sps[2], sps[3]);
  }
}  // namespace gw
