// §VR-QUEUE-TRIM（2026-12-30）：顯示卡吃滿時，把遊戲開始畫下一張的時刻往後挪一點，讓它剛好接上前一張。
//
// 背景：§VR-CAP-WAIT 在第 k−2 張擷取完就放行第 k 張，顯示卡上固定排著兩張。遊戲的 CPU 只要幾毫秒就送完，
// 剩下的時間都在排隊，頭部姿態卻是放行那一刻取的，畫面平白晚好幾毫秒。改成等第 k−1 張（§VR-CAP-WAIT 的早期試驗）
// 會讓顯示卡空轉，張數掉 5～21%。
//
// 做法：放行＝第 k−2 張完成＋delay。delay 看「餘裕」調整：
//   餘裕＝前一張在顯示卡上完成的時刻 − 這一張全部送出的時刻
// 正的＝送出時前一張還在畫，顯示卡接得上；負的＝顯示卡空等過。把餘裕的低分位壓到 kTargetNs，就只留抖動要用的量。
// 遊戲本來就跟得上面板時（前一張早就畫完），餘裕是負的，delay 會回到 0，節拍跟以前一樣。
//
// 純邏輯，時間由呼叫端傳入（ns）。單元測試 tests/unit/test_vr_xr_queue_trim.cpp。
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace viple_xr {

  class QueueTrim {
  public:
    static constexpr int64_t kTargetNs = 1200000;  ///< 餘裕的低分位要留多少
    static constexpr int64_t kDeadbandNs = 300000;  ///< 差在這裡以內不動
    static constexpr int64_t kStepUpNs = 400000;  ///< 每個視窗最多加多少（慢慢加）
    static constexpr int64_t kStarvedNs = -500000;  ///< 餘裕低於這裡＝顯示卡空等過
    static constexpr int kWindow = 24;  ///< 幾張調一次
    static constexpr int kSettle = 4;  ///< 調過之後前幾張還是舊的 delay 造成的，不算
    static constexpr size_t kRecords = 8;

    void reset() {
      recs_.fill(Rec {});
      restart_window();
      delay_ = 0;
      starved_ = samples_ = 0;
    }

    void set_enabled(bool on) {
      enabled_ = on;
      if (!on) {
        delay_ = 0;
      }
    }

    /// 這一張的指令全部送出（xrEndFrame 裡送完擷取複製）
    void note_submitted(uint64_t frame, int64_t t_ns, int64_t period_ns) {
      if (frame == 0) {
        return;
      }
      if (period_ns > 0) {
        period_ = period_ns;
      }
      recs_[frame % kRecords] = Rec {frame, t_ns, 0};
      take_sample(frame);
    }

    /// 這一張在顯示卡上完成
    void note_done(uint64_t frame, int64_t t_ns) {
      Rec *r = find(frame);
      if (!r) {
        return;
      }
      r->done = t_ns;
      take_sample(frame + 1);
    }

    /// 第 frame_k 張最早可以放行的時刻；0＝不用等
    int64_t release_at(uint64_t frame_k) const {
      if (!enabled_ || delay_ <= 0 || frame_k < 3) {
        return 0;
      }
      const Rec *r = find(frame_k - 2);
      return r && r->done != 0 ? r->done + delay_ : 0;
    }

    int64_t delay_ns() const {
      return delay_;
    }

    /// 上一個視窗餘裕的低分位（診斷用）
    int64_t slack_ns() const {
      return last_low_;
    }

    /// 取走「空等過的張數／有樣本的張數」
    void take_counts(uint64_t &starved, uint64_t &samples) {
      starved = starved_;
      samples = samples_;
      starved_ = samples_ = 0;
    }

  private:
    struct Rec {
      uint64_t frame = 0;
      int64_t submitted = 0;
      int64_t done = 0;
    };

    const Rec *find(uint64_t frame) const {
      const Rec &r = recs_[frame % kRecords];
      return frame != 0 && r.frame == frame ? &r : nullptr;
    }

    Rec *find(uint64_t frame) {
      Rec &r = recs_[frame % kRecords];
      return frame != 0 && r.frame == frame ? &r : nullptr;
    }

    void restart_window() {
      n_ = 0;
      skip_ = kSettle;
    }

    /// 第 frame 張送出、而且第 frame−1 張完成之後（先後不一定），兩個時刻都有了才算一筆
    void take_sample(uint64_t frame) {
      const Rec *cur = find(frame);
      const Rec *prev = frame > 1 ? find(frame - 1) : nullptr;
      if (!enabled_ || !cur || !prev || prev->done == 0) {
        return;
      }
      const int64_t slack = prev->done - cur->submitted;
      // 讀取畫面、編著色器：差了好幾格的不是平常的節拍，不拿來調
      if (slack > 4 * period_ || slack < -4 * period_) {
        restart_window();
        return;
      }
      if (skip_ > 0) {
        skip_--;
        return;
      }
      samples_++;
      if (slack < kStarvedNs) {
        starved_++;
      }
      win_[static_cast<size_t>(n_++)] = slack;
      if (n_ < kWindow) {
        return;
      }
      std::sort(win_.begin(), win_.end());
      last_low_ = win_[kWindow / 8];
      const int64_t err = last_low_ - kTargetNs;
      const int64_t before = delay_;
      if (err < -kDeadbandNs) {
        delay_ += err;  // 不夠就一次退足：空轉掉的是張數，比多排一點隊嚴重
      } else if (err > kDeadbandNs) {
        delay_ += std::min(err / 2, kStepUpNs);
      }
      delay_ = std::clamp<int64_t>(delay_, 0, 2 * period_);
      n_ = 0;
      skip_ = delay_ != before ? kSettle : 0;
    }

    bool enabled_ = true;
    int64_t period_ = 6944444;
    int64_t delay_ = 0;
    int64_t last_low_ = 0;
    std::array<Rec, kRecords> recs_ {};
    std::array<int64_t, kWindow> win_ {};
    int n_ = 0;
    int skip_ = kSettle;
    uint64_t starved_ = 0;
    uint64_t samples_ = 0;
  };

}  // namespace viple_xr
