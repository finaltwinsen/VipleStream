/**
 * @file src/rtp_video_clock.h
 * @brief §RTP-MONO：平面影像的 RTP 時間戳（90 kHz）只往前走。
 *
 * 時間戳是擷取端給的「畫面出現的時刻」，重複送的那一張沒有，改用送出排程的時刻。後面那張真畫面出現得比那個時刻早時，
 * 算出來就會倒退（或相同）。client 拿它當影像與向量配對的 key，比較舊的一律丟掉，倒退的那一張就拿不到自己的向量。
 * 只用標準函式庫，單元測試在每個平台都能編。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ratio>

namespace rtp_video {
  /// 每個場次一份，只有影像送出執行緒用
  class clock_t {
  public:
    using ticks = std::chrono::duration<std::int64_t, std::ratio<1, 90000>>;

    /**
     * @brief 這一幀的 RTP 時間戳。
     * @param frame 幀號；同一幀分成好幾個 FEC 區塊送時每次都回同一個值
     * @param since_epoch 畫面時刻減送出執行緒的起點
     */
    std::uint32_t stamp(std::int64_t frame, std::chrono::nanoseconds since_epoch) {
      if (frame != frame_) {
        last_ = std::max(last_ + 1, std::chrono::round<ticks>(since_epoch).count());
        frame_ = frame;
      }
      return static_cast<std::uint32_t>(last_);
    }

  private:
    std::int64_t frame_ = -1;
    std::int64_t last_ = -1;  ///< 不取 32 位元的餘數，串流超過 13 小時繞回時照樣能比大小
  };
}  // namespace rtp_video
