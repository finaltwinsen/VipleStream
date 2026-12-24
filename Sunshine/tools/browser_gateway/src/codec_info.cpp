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

  size_t motion_offset(codec_e codec, std::span<const uint8_t> d) {
    static constexpr uint8_t uuid[16] = {0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e};
    // 起始碼或 OBU 標頭之後，隔幾個長度位元組就是 uuid（裡面沒有連續的 0，不會被插防競爭位元組）
    const auto ours = [&](size_t from) {
      const auto head = d.subspan(from, std::min<size_t>(d.size() - from, 1100));
      return std::search(head.begin(), head.end(), std::begin(uuid), std::end(uuid)) != head.end();
    };
    if (codec == codec_e::av1) {
      size_t at = 0;
      size_t last = d.size();
      while (at < d.size()) {
        last = at;
        const uint8_t header = d[at++];
        if ((header & 0x80) || !(header & 2)) {
          return d.size();
        }
        at += (header >> 2) & 1;
        uint64_t size = 0;
        for (int i = 0;; ++i) {
          if (at >= d.size() || i == 5) {
            return d.size();
          }
          size |= static_cast<uint64_t>(d[at] & 0x7f) << (7 * i);
          if (!(d[at++] & 0x80)) {
            break;
          }
        }
        if (size > d.size() - at) {
          return d.size();
        }
        at += static_cast<size_t>(size);
      }
      return last < d.size() && d[last] == 0x7a && ours(last) ? last : d.size();
    }
    // 向量一定在最後一個 NAL；只往回找 256 KB
    const size_t stop = d.size() > 262144 ? d.size() - 262144 : 0;
    for (size_t i = d.size() < 40 ? 0 : d.size() - 5; i-- > stop;) {
      if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
        const bool sei = codec == codec_e::hevc ? d[i + 3] == 0x50 && d[i + 4] == 1 : d[i + 3] == 0x06;
        return sei && ours(i) ? i : d.size();
      }
    }
    return d.size();
  }

  std::span<const uint8_t> rtp_video_payload(codec_e codec, std::span<const uint8_t> frame, bool requested, bool in_video) {
    if (!requested || in_video) {
      return frame;
    }
    return frame.first(motion_offset(codec, frame));
  }

  void motion_dup_t::reset() {
    state = state_e::unknown;
    last.reset();
    loss_at.reset();
  }

  void motion_dup_t::on_loss(uint64_t now) {
    state = state_e::lossy;
    loss_at = now;
  }

  bool motion_dup_t::needed() const {
    return state != state_e::clean;
  }

  void motion_dup_t::on_report(uint64_t now, uint16_t highest_seq, int32_t cumulative_lost) {
    if (!last) {
      last = mark_t {highest_seq, cumulative_lost};
      if (cumulative_lost > 0) {
        on_loss(now);  // 這個 RTP 串流開頭到現在已經掉過
      }
      return;
    }
    const int advance = static_cast<int16_t>(highest_seq - last->seq);
    const int32_t lost = cumulative_lost - last->lost;
    if (advance > 0) {
      last = mark_t {highest_seq, cumulative_lost};
      if (lost > 0) {
        on_loss(now);
      } else if (state == state_e::lossy) {
        if (loss_at && now - *loss_at >= hold_ms) {
          state = state_e::clean;
        }
      } else {
        state = state_e::clean;
      }
      return;
    }
    if (lost > 0) {
      on_loss(now);
    }
    if (advance == 0) {
      // 序號沒有前進：不算一份完整的乾淨報告，只更新累計值，免得下一次把舊的差算進來
      last->lost = cumulative_lost;
    }
  }
}  // namespace gw
