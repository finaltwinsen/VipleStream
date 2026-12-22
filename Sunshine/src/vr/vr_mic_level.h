/**
 * @file src/vr/vr_mic_level.h
 * @brief §VR-MIC-LEVEL：把麥克風抖動緩衝的水位慢慢收回目標（純邏輯：不碰音效裝置、時間用取樣數計，可離線測試）。
 *
 * 頭盔的錄音時脈與主機的播放時脈差幾十 ppm，實測緩衝每分鐘多約 2.5 ms：以前只進不收，要長到 200 ms 才一次砍回 60 ms，
 * 對方聽到的聲音就一路變晚。反過來主機較快時，緩衝會慢慢見底，斷一下再重新累積。
 * 作法：看最近 2 秒的最低水位（封包每 20 ms 一則、播放每 10 ms 拿一次，瞬間水位上下跳，最低點才代表多存了多少），
 * 高過目標就把播放速度加快 0.3%，低到快見底就放慢 0.3%，回到目標就停。0.3% 是 5 音分，語音聽不出來；每秒收 3 ms。
 */
#pragma once

#include <algorithm>
#include <cstddef>

namespace vr::mic {

  class level_control_t {
  public:
    static constexpr double kRate = 48000.0;
    static constexpr std::size_t kWindow = 48000 * 2;  ///< 看多久的最低水位
    static constexpr std::size_t kTargetLow = 48000 * 35 / 1000;  ///< 最低水位的目標：60 ms 起播，扣掉一則封包（20 ms）與一次取用
    static constexpr std::size_t kHigh = 48000 * 45 / 1000;  ///< 最低水位高過這裡才開始加快
    static constexpr std::size_t kLow = 48000 * 12 / 1000;  ///< 最低水位低過這裡才開始放慢
    static constexpr double kTrim = 0.003;

    /// 開始播放或斷過之後：水位從頭看，速度回到 1
    void reset() {
      min_ = kNone;
      seen_ = 0;
      trim_ = 0.0;
    }

    /**
     * @brief 每次播放端取走樣本之後呼叫。
     * @param level 取走之後緩衝剩多少（48 kHz 樣本數）。
     * @param consumed 這次取走多少。
     */
    void on_consumed(std::size_t level, std::size_t consumed) {
      min_ = std::min(min_, level);
      seen_ += consumed;
      if (seen_ < kWindow) {
        return;
      }
      if (trim_ > 0.0 ? min_ > kTargetLow : min_ > kHigh) {
        trim_ = kTrim;
      } else if (trim_ < 0.0 ? min_ < kTargetLow : min_ < kLow) {
        trim_ = -kTrim;
      } else {
        trim_ = 0.0;
      }
      min_ = kNone;
      seen_ = 0;
    }

    /// 每輸出一個 48 kHz 樣本要往前走幾個來源樣本
    double speed() const {
      return 1.0 + trim_;
    }

  private:
    static constexpr std::size_t kNone = ~std::size_t {0};
    std::size_t min_ = kNone;
    std::size_t seen_ = 0;
    double trim_ = 0.0;
  };

}  // namespace vr::mic
