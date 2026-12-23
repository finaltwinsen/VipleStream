/**
 * @file audio_pack.h
 * @brief §AUDIO-RTP 聲音走 RTP 時的封包：順便帶著前面的幾包。RTP 不重送，掉的那一包靠後面的封包補回來，不必等一個來回。
 */
#pragma once

#include "backend.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <span>

namespace gw {
  class audio_pack_t {
  public:
    /// 帶哪幾包（往前第幾包），只帶得起一包時帶第一個。行動網路常一次連掉好幾包，隔開才不會一起掉：帶前 1 包的話，一次掉 3 包的
    /// 線路補不回一半。前 3 包晚 30 ms 到，還在前端平常就留的緩衝裡，不必為它多等
    static constexpr std::array<uint8_t, 3> offsets {3, 8, 1};
    static constexpr size_t max_payload = 1200 - 12 - 16;  ///< 跟影像一樣，RTP 整包不超過 1200：標頭 12、驗證碼最多 16
    static constexpr uint64_t max_age_ms = 100;  ///< 更舊的到了也來不及放；主機停過聲音時，前一包可能是很久以前的

    /**
     * @brief 聲音標頭（第 1 個位元組的高 4 位＝帶了幾包）＋每包 `u16 長度, u8 往前第幾包, u8 早幾毫秒`＋那幾包的內容（同一個順序）＋
     *        這一包的內容。
     * @param packet 已含 §5.2 標頭的一包
     */
    bytes_t pack(std::span<const uint8_t> packet, size_t spare, uint64_t now) {
      const auto seq = static_cast<uint16_t>(packet[2] | packet[3] << 8);
      const auto body = packet.subspan(audio_header_size);
      if (!sent.empty() && sent.front().type != packet[0]) {
        sent.clear();  // 換過格式：舊的用新的方式解不開
      }
      std::array<const sent_t *, offsets.size()> with {};
      size_t count = 0;
      size_t total = packet.size();
      for (size_t i = 0; i < std::min(spare, offsets.size()); ++i) {
        // 用序號找：主機到閘道那一段也可能掉過，那時最近的一包不是前一包
        const auto old = std::ranges::find(sent, static_cast<uint16_t>(seq - offsets[i]), &sent_t::seq);
        if (old != sent.end() && now - old->at <= max_age_ms && total + 4 + old->body.size() <= max_payload) {
          total += 4 + old->body.size();
          with[count++] = &*old;
        }
      }
      bytes_t out;
      out.reserve(total);
      out.insert(out.end(), packet.begin(), packet.begin() + audio_header_size);
      out[1] = static_cast<uint8_t>((out[1] & 0x0F) | count << 4);
      for (size_t i = 0; i < count; ++i) {
        const auto size = with[i]->body.size();
        const auto back = static_cast<uint16_t>(seq - with[i]->seq);
        for (const auto v : {size, size >> 8, static_cast<size_t>(back), static_cast<size_t>(now - with[i]->at)}) {
          out.push_back(static_cast<uint8_t>(v));
        }
      }
      for (size_t i = 0; i < count; ++i) {
        out.insert(out.end(), with[i]->body.begin(), with[i]->body.end());
      }
      out.insert(out.end(), body.begin(), body.end());
      sent.push_front({packet[0], seq, now, {body.begin(), body.end()}});
      if (sent.size() > *std::ranges::max_element(offsets)) {
        sent.pop_back();
      }
      return out;
    }

  private:
    struct sent_t {
      uint8_t type;
      uint16_t seq;
      uint64_t at;
      bytes_t body;
    };

    std::deque<sent_t> sent;  ///< 新的在前
  };

  /**
   * @brief 每包要多帶幾包。
   *
   * 一包約 100 kbps。平常就帶一包，偶爾掉一個封包聽不出來；掉得多的線路才多帶，而且撐一陣子再收回來。
   */
  class audio_spare_t {
  public:
    static constexpr int some_permille = 20;
    static constexpr int many_permille = 50;
    static constexpr uint64_t hold_ms = 30000;
    static constexpr int each_kbps = 100;

    void on_loss(uint64_t now, int permille) {
      if (permille >= many_permille) {
        many_until = now + hold_ms;
      }
      if (permille >= some_permille) {
        some_until = now + hold_ms;
      }
    }

    /// 影像已經降得很低時不可以再跟它搶：多帶的不超過影像的四分之一，但至少一包
    size_t count(uint64_t now, int stream_kbps) const {
      const int wanted = now < many_until ? 3 : now < some_until ? 2 : 1;
      return static_cast<size_t>(std::clamp(stream_kbps / (4 * each_kbps), 1, wanted));
    }

  private:
    uint64_t some_until {};
    uint64_t many_until {};
  };
}  // namespace gw
