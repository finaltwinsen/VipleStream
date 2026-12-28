/**
 * @file rtc_video.h
 * @brief 相容頁沒有 H.264 WebRTC 時，影像也走 DataChannel（UDP）：拆包格式、最近的片、路線與協商（純邏輯）。
 *
 * 一幀就是 WebSocket 現在送的同一份影像訊息（含 16 位元組 §5.2 標頭），拆成每包不超過 1150 位元組。
 * 標頭（little-endian，共 16 位元組）：u8 magic 0x56、u8 flags（bit0＝關鍵幀）、u16 流水號（每片一號，會繞回）、
 * u16 第幾片（從 0 起）、u16 共幾片、u32 幀號、u32 組齊後的總長度，之後是這一片的內容。
 * 重送的片原封不動（流水號也一樣），頁面照（幀號, 片號）放進組包緩衝，流水號繞回也不影響。
 */
#pragma once

#include "backend.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gw {
  inline constexpr size_t video_dc_packet_max = 1150;
  inline constexpr size_t video_dc_header_size = 16;
  inline constexpr size_t video_dc_payload_max = video_dc_packet_max - video_dc_header_size;
  inline constexpr uint32_t video_dc_max_frame_bytes = 4 * 1024 * 1024;
  inline constexpr uint64_t video_dc_history_ms = 500;  ///< 重送只留最近這麼久的片
  inline constexpr size_t video_dc_history_max_bytes = 8 * 1024 * 1024;
  inline constexpr size_t video_dc_buffer_limit = 256 * 1024;  ///< channel 的 bufferedAmount 超過就停送新幀

  inline constexpr uint8_t video_dc_magic = 0x56;

  struct video_dc_piece_t {
    uint16_t seq {};
    uint16_t index {};
    uint16_t count {};
    uint32_t frame {};
    uint32_t total {};
    bool key {};
    size_t payload {};  ///< 這一片的內容長度
  };

  inline uint16_t video_dc_u16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | p[1] << 8);
  }

  inline uint32_t video_dc_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
  }

  /// 壞封包（太短、太長、壞 magic、片數與總長對不起來、內容長度不對）一律回 false，不越界讀
  inline bool parse_video_dc_piece(std::span<const uint8_t> packet, video_dc_piece_t &out) {
    if (packet.size() <= video_dc_header_size || packet.size() > video_dc_packet_max) {
      return false;
    }
    if (packet[0] != video_dc_magic || (packet[1] & ~1u) != 0) {
      return false;
    }
    const uint32_t total = video_dc_u32(packet.data() + 12);
    const uint16_t count = video_dc_u16(packet.data() + 6);
    const uint16_t index = video_dc_u16(packet.data() + 4);
    if (total <= video_dc_header_size || total > video_dc_max_frame_bytes || count == 0 || index >= count) {
      return false;
    }
    const uint32_t expect_count = static_cast<uint32_t>((total + video_dc_payload_max - 1) / video_dc_payload_max);
    if (count != expect_count) {
      return false;
    }
    const size_t expect_payload = index + 1 < count ? video_dc_payload_max
                                                      : total - static_cast<size_t>(index) * video_dc_payload_max;
    if (packet.size() - video_dc_header_size != expect_payload) {
      return false;
    }
    out = {video_dc_u16(packet.data() + 2), index, count, video_dc_u32(packet.data() + 8), total, (packet[1] & 1) != 0,
           expect_payload};
    return true;
  }

  /// 把一整幀拆成片；seq 是流水號，會自己前進（uint16 繞回）。拆不起來（空、太大、片數裝不下）回空的
  inline std::vector<bytes_t> split_video_dc(std::span<const uint8_t> packet, uint32_t frame, bool key, uint16_t &seq) {
    std::vector<bytes_t> out;
    const size_t total = packet.size();
    if (total <= video_dc_header_size || total > video_dc_max_frame_bytes) {
      return out;
    }
    const size_t count = (total + video_dc_payload_max - 1) / video_dc_payload_max;
    if (count > 0xFFFFu) {
      return out;
    }
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const size_t payload = std::min(video_dc_payload_max, total - i * video_dc_payload_max);
      bytes_t piece(video_dc_header_size + payload);
      piece[0] = video_dc_magic;
      piece[1] = key ? 1 : 0;
      const auto put16 = [&](size_t at, uint16_t v) {
        piece[at] = static_cast<uint8_t>(v);
        piece[at + 1] = static_cast<uint8_t>(v >> 8);
      };
      const auto put32 = [&](size_t at, uint32_t v) {
        for (size_t k = 0; k < 4; ++k) {
          piece[at + k] = static_cast<uint8_t>(v >> (8 * k));
        }
      };
      put16(2, seq++);
      put16(4, static_cast<uint16_t>(i));
      put16(6, static_cast<uint16_t>(count));
      put32(8, frame);
      put32(12, static_cast<uint32_t>(total));
      std::copy(packet.begin() + static_cast<std::ptrdiff_t>(i * video_dc_payload_max),
                packet.begin() + static_cast<std::ptrdiff_t>(i * video_dc_payload_max + payload),
                piece.begin() + static_cast<std::ptrdiff_t>(video_dc_header_size));
      out.push_back(std::move(piece));
    }
    return out;
  }

  /// 最近約 0.5 秒的片留著重送；超過時間或總量上限就從最舊的丟。重送找不到的計數交給呼叫端記
  class video_dc_history_t {
  public:
    bool add(std::span<const uint8_t> packet, uint64_t now) {
      video_dc_piece_t piece;
      if (!parse_video_dc_piece(packet, piece)) {
        return false;
      }
      entries.push_back({piece.frame, piece.index, now, {packet.begin(), packet.end()}});
      bytes += packet.size();
      prune(now);
      return true;
    }

    /// requests＝（幀號, 片號）；同一個片重複要只送一次。missing 記這次找不到幾片
    std::vector<bytes_t> take(std::span<const std::pair<uint32_t, uint16_t>> requests, uint64_t now, uint64_t &missing) {
      prune(now);
      std::unordered_map<uint64_t, const bytes_t *> by_key;
      by_key.reserve(entries.size() * 2);
      for (const auto &e : entries) {
        by_key[(static_cast<uint64_t>(e.frame) << 16) | e.index] = &e.packet;
      }
      std::vector<bytes_t> out;
      std::unordered_set<uint64_t> asked;
      missing = 0;
      for (const auto &[frame, index] : requests) {
        const uint64_t key = (static_cast<uint64_t>(frame) << 16) | index;
        if (!asked.insert(key).second) {
          continue;
        }
        if (const auto it = by_key.find(key); it != by_key.end()) {
          out.push_back(*it->second);
        } else {
          ++missing;
        }
      }
      return out;
    }

    void prune(uint64_t now) {
      while (!entries.empty() && now >= entries.front().at && now - entries.front().at > video_dc_history_ms) {
        bytes -= entries.front().packet.size();
        entries.pop_front();
      }
      while (!entries.empty() && bytes > video_dc_history_max_bytes) {
        bytes -= entries.front().packet.size();
        entries.pop_front();
      }
    }

    size_t size() const {
      return entries.size();
    }

    size_t total_bytes() const {
      return bytes;
    }

  private:
    struct entry_t {
      uint32_t frame;
      uint16_t index;
      uint64_t at;
      bytes_t packet;
    };

    std::deque<entry_t> entries;
    size_t bytes {};
  };

  /// answer 的明確欄位 videoDc：只有 audioOnly（影像沒有 H.264）時才成立；影像談成時照舊走 RTP
  inline bool rtc_answer_video_dc(bool video_dc_flag, bool audio_only_flag, bool video_accepted) {
    return video_dc_flag && audio_only_flag && !video_accepted;
  }

  /// channel 裡積太多就停送新幀：舊的已經在 SCTP 裡收不回來，再加只會讓畫面越來越晚
  inline bool video_dc_can_send(size_t buffered_amount) {
    return buffered_amount <= video_dc_buffer_limit;
  }

  enum class video_route_e {
    ws,          ///< 只走 WebSocket 的影像
    ws_and_dc,   ///< 切換期：兩邊都送，頁面照幀號去重
    dc,          ///< 頁面證實連續收齊才停 WebSocket 的影像
  };

  /// 閘道這邊的影像路線：退回 WebSocket 之後這一場不再試（dead），但不影響聲音那條 DataChannel
  class video_dc_route_t {
  public:
    bool begin() {
      if (dead_) {
        return false;
      }
      active_ = true;
      route_ = video_route_e::ws_and_dc;
      return true;
    }

    void stop() {
      active_ = false;
      route_ = video_route_e::ws;
    }

    void reset() {
      stop();
      dead_ = false;
    }

    /// 頁面說從關鍵幀起連續收齊 1 秒；退回後不可以自己再切回來
    bool confirm_dc() {
      if (!active_ || route_ != video_route_e::ws_and_dc) {
        return false;
      }
      route_ = video_route_e::dc;
      return true;
    }

    bool fallback_ws() {
      if (!active_ || route_ == video_route_e::ws) {
        return false;
      }
      active_ = false;
      route_ = video_route_e::ws;
      dead_ = true;
      return true;
    }

    bool active() const {
      return active_;
    }

    bool ws() const {
      return !active_ || route_ != video_route_e::dc;
    }

    bool dc() const {
      return active_ && route_ != video_route_e::ws;
    }

    bool dead() const {
      return dead_;
    }

    video_route_e route() const {
      return route_;
    }

  private:
    bool active_ {};
    bool dead_ {};
    video_route_e route_ {video_route_e::ws};
  };
}  // namespace gw
