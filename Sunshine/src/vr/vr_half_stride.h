/**
 * @file src/vr/vr_half_stride.h
 * @brief §VR-HALF-STRIDE（2026-12-28）：半速場次裡，遊戲照送出的節拍跑（每兩格放行一次 xrWaitFrame）。
 *
 * 背景：VR 場次可以「遊戲照全速（144 Hz）畫、只送一半（72 fps）」，頭盔自己補中間那格。遊戲真的有全速畫面時，
 * 每兩張取一張很平均；但有遊戲只畫得到約 90 fps（每張約 11 ms，不在格線上），送出端用「距上一張送出超過 1.5 格」
 * 挑選（vr_session.h 的 rate_skip_image），送出的間隔就變成 11、11、21 ms 這樣跳（p50 11.8、p95 21.5 ms，
 * 平均應該是 13.9），頭盔每 10 秒有 60～90 格停住再跳。解法是讓遊戲改走兩格一次的節拍：runtime 每兩格放行一次
 * xrWaitFrame（viple_xr_pace.h 的 stride），遊戲每張的完成時刻回到格線上，送出間隔平均。
 *
 * 什麼時候開（全部條件都要成立）：
 *   - 分頻是 2（只有分頻 2 才考慮；送出幀率＝更新率／2）。
 *   - 分頻變成 2 超過 2 秒（剛降半速時的頭 2 秒不判斷：遊戲可能還在適應，或前一場的量測還留著）。
 *   - 最近約 3 秒的視窗裡，遊戲平均幀率低於全速（更新率）的 85%：遊戲有全速畫的時候不動，因為這時每一張的
 *     完成時刻離格線最近、反應時間也最低，改走兩格節拍只會多等一格。
 *   - 同一個平均高於送出幀率的 105%：遊戲連半速都畫不到的時候不動——這時缺的是畫面本身，節拍再怎麼對齊，
 *     送出間隔還是跟遊戲走（而且遊戲本來就趕不上兩格的格線，改放行方式只會讓遲到變常態）。
 *   - 視窗裡可用的區間總長至少 2 秒才判斷（空窗排除後還要有足夠的量）。
 * 開了之後維持到分頻變回 1 為止（一變回 1 立刻關）：中途因為遊戲畫得好一點就關掉、再開，會讓放行節拍來回跳。
 *
 * 視窗怎麼算：每張新影像一個區間（這張的時刻減上一張）。超過 100 ms 的空窗不列入（讀取畫面、卡頓、切場景）：
 * 那段時間遊戲沒有在畫，列入會把平均拉低、誤判成遊戲畫不到全速。平均幀率＝區間數／區間總長（空窗不進分子也不進分母）。
 * 視窗只看最近 3 秒（以影像時刻計）；超過 3 秒沒有影像（換遊戲、長讀取）視窗與開關都歸零，下一段重新量。
 *
 * 純邏輯：只用標準函式庫，時間由呼叫端傳入（影像的 frame_timestamp，steady_clock 的 ns）、不印 log、不讀時鐘。
 * 只有編碼執行緒呼叫（video.cpp 的 rate_skip_image 呼叫端），沒有鎖。單元測試 tests/unit/test_vr_half_stride.cpp。
 */
#pragma once

// standard includes
#include <cstdint>
#include <deque>

namespace vr::half_stride {

  inline constexpr int64_t k_window_ns = 3'000'000'000ll;  ///< 最近約 3 秒的視窗（以影像時刻計）
  inline constexpr int64_t k_grace_ns = 2'000'000'000ll;  ///< 分頻剛變成 2 的這段時間不判斷
  inline constexpr int64_t k_min_sample_ns = 2'000'000'000ll;  ///< 視窗裡可用區間的總長至少這麼多才判斷（空窗不算）
  inline constexpr int64_t k_max_interval_ns = 100'000'000ll;  ///< 超過這麼長的空窗不列入平均（讀取、卡頓）
  inline constexpr double k_below_full_ratio = 0.85;  ///< 平均幀率低於全速的這個比例才考慮開
  inline constexpr double k_above_send_ratio = 1.05;  ///< 平均幀率高於送出幀率的這個比例才有意義開

  /// 每張新影像餵一次，決定這一場現在要不要 stride=2。只給編碼執行緒用。
  class controller_t {
  public:
    /**
     * @brief 餵一張新影像。
     * @param div 分頻（上一次 rate_skip_image 套用後的值；只有 2 才考慮）
     * @param image_ns 這張影像的時刻（steady_clock 的 ns；0＝沒有時刻，這張不量測、只認分頻變化）
     * @param panel_hz 更新率（全速，整數 Hz；分頻前的面板更新率）
     * @return 現在要寫給 runtime 的 stride：2＝每兩格放行一次，0＝照舊每格放行一次
     */
    uint32_t on_image(int div, int64_t image_ns, int panel_hz) {
      if (div != div_) {
        // 分頻變了：舊分頻下的量測與開關都不沿用。變回 1（或任何不是 2 的值）立刻關；
        // 變成 2 重新起算 2 秒寬限，這一張的區間是舊分頻的尾巴，不量。
        div_ = div;
        active_ = false;
        clear_window();
        div_since_valid_ = image_ns > 0;
        div_since_ns_ = image_ns;
        last_valid_ = image_ns > 0;
        last_ns_ = image_ns;
        return stride();
      }
      if (image_ns <= 0) {
        return stride();
      }
      if (!div_since_valid_ || !last_valid_) {
        // 第一次有時刻（或剛才都是 0）：從這張起算，不量跨段的區間
        div_since_valid_ = true;
        div_since_ns_ = image_ns;
        last_valid_ = true;
        last_ns_ = image_ns;
        return stride();
      }
      if (image_ns - last_ns_ > k_window_ns) {
        // 超過一個視窗沒有影像：換遊戲或長讀取，量測與開關歸零，重新起算寬限
        active_ = false;
        clear_window();
        div_since_ns_ = image_ns;
        last_ns_ = image_ns;
        return stride();
      }
      if (image_ns > last_ns_) {
        const int64_t interval_ns = image_ns - last_ns_;
        if (div == 2 && interval_ns <= k_max_interval_ns) {
          window_.push_back({image_ns, interval_ns});
          sample_ns_ += interval_ns;
        }
        last_ns_ = image_ns;
      }
      prune(image_ns);
      measured_fps_ = sample_ns_ > 0 ? (double) window_.size() * 1e9 / (double) sample_ns_ : 0.0;
      if (!active_ && div == 2 && panel_hz > 0 && image_ns - div_since_ns_ >= k_grace_ns && sample_ns_ >= k_min_sample_ns) {
        const double full_hz = (double) panel_hz;
        if (measured_fps_ < k_below_full_ratio * full_hz && measured_fps_ > k_above_send_ratio * (full_hz / (double) div)) {
          active_ = true;
        }
      }
      return stride();
    }

    /// 現在的 stride（2＝每兩格放行一次，0＝照舊）
    uint32_t stride() const {
      return active_ ? 2u : 0u;
    }

    /// 最近視窗量到的遊戲平均幀率（切換時給 log 用；還沒有可用區間時是 0）
    double measured_fps() const {
      return measured_fps_;
    }

    /// 場次結束：量測、開關與分頻都歸零，下一場重新量
    void reset() {
      div_ = 1;
      active_ = false;
      div_since_valid_ = false;
      div_since_ns_ = 0;
      last_valid_ = false;
      last_ns_ = 0;
      measured_fps_ = 0.0;
      clear_window();
    }

  private:
    struct sample_t {
      int64_t at_ns;  ///< 區間結束的時刻
      int64_t interval_ns;
    };

    void clear_window() {
      window_.clear();
      sample_ns_ = 0;
      // measured_fps_ 留著上一次算的值：分頻變回 1 的那一張，分頻切換會先清視窗，呼叫端要印的
      // 量測幀率就是切換前量到的那個；下一張有時刻的影像會用新視窗重算（空視窗算出 0）
    }

    void prune(int64_t now_ns) {
      while (!window_.empty() && window_.front().at_ns <= now_ns - k_window_ns) {
        sample_ns_ -= window_.front().interval_ns;
        window_.pop_front();
      }
    }

    std::deque<sample_t> window_;
    int64_t sample_ns_ = 0;  ///< 視窗裡可用區間的總長
    int div_ = 1;  ///< 上一次的分頻（剛建好時視為全速）
    int64_t div_since_ns_ = 0;  ///< 分頻變成現在這個值之後的第一張影像時刻
    bool div_since_valid_ = false;
    int64_t last_ns_ = 0;  ///< 上一張有時刻的影像
    bool last_valid_ = false;
    bool active_ = false;  ///< stride 開著（維持到分頻變回 1 或場次歸零）
    double measured_fps_ = 0.0;
  };

}  // namespace vr::half_stride
