// head_acc.h - VipleStream §VR-HEAD-SMOOTH（2026-12-26）：頭部線加速度估計（純邏輯，不依賴 OpenVR／Win32）。
//
// server 的 vr_runtime_lead.h（寫進共享追蹤區 HeadAcc）與 SteamVR driver 的 pose_policy.h（hmd_predictor_t）
// 共用同一份估計器：只依賴標準標頭，driver（MSVC /MT，不拉進 OpenXR 或 server 相依）與單元測試都能直接 include。
// 為什麼要共用：兩條路徑對「加速度」的平滑方式與時間常數必須一致，否則同一顆頭在 runtime 與 SteamVR 場次的
// 行為會分叉，而且 driver 不該為了估加速度拉進整個 runtime 標頭。
#pragma once

#include <cmath>
#include <cstdint>

namespace vr::runtime_lead {

  /// §VR-HEAD-SMOOTH（2026-12-26）：頭部位置外插的加速度估計（STAGE 座標軸，m/s²）。
  /// 遊戲拿到的頭部位置＝最新樣本＋速度×外插長度 E（純等速、上限 100 ms）；外地線路 E 約 89 ms 且每張在 77～100 ms
  /// 之間變，漏掉的 ½·a·E² 就跟著跳（位置抖動中位數 3.6 mm），上行停頓撞到 100 ms 上限時位置凍住、樣本補到又一次跳回。
  /// runtime 那端拿這裡的估計做二次項修正；這裡只估加速度，開關與 gain 由發布端填進 TrackShm::head_acc。
  ///
  /// 為什麼一階平滑用固定的 30 ms 時間常數、且用 1−exp(−dt/τ)：樣本率 576 Hz 與 144 Hz 差四倍，固定每樣本係數會讓
  /// 平滑程度跟著取樣率變；用 dt 算係數才讓兩種更新率估出來的加速度相近。速度差分用未扣 lead 的姿態時刻，停頓後成批
  /// 補到的樣本時刻彼此仍相隔約 1.7 ms，所以不會被當成重複樣本。
  class head_acc_t {
  public:
    static constexpr double k_acc_tau_s = 0.030;  ///< 一階平滑的時間常數 τ_a
    static constexpr double k_dt_min_s = 0.0003;  ///< 小於這個值（含同一筆重複）不更新，保留上一筆當基準
    static constexpr double k_dt_max_s = 0.030;   ///< 大於這個值（空窗），或倒退超過這個值：歸零、以這一筆重新開始
    static constexpr uint64_t k_dt_min_ns = 300000;
    static constexpr uint64_t k_dt_max_ns = 30000000;
    static constexpr double k_acc_max = 20.0;  ///< 線加速度的預設長度上限（m/s²）；超過時等比縮放，不逐軸夾
    static constexpr double k_ang_acc_max = 80.0;  ///< 角加速度的長度上限（rad/s²）；同一個類別、同一個規則

    /// 長度上限由建構參數決定（預設 20.0 m/s²，既有呼叫端行為不變）；角加速度用 80 rad/s²
    explicit head_acc_t(double max_len = k_acc_max) : max_len_(max_len) {
      reset();
    }

    float lin[3] {};  ///< 平滑並限幅後的加速度；估不出來時是 0

    /// 清掉狀態與輸出（場次關閉、頭不在追蹤、space_epoch 改變或 lead＝0 時呼叫）
    void reset() {
      have_prev_ = false;
      prev_time_ns_ = 0;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = 0.0;
        acc_[i] = 0.0;
        lin[i] = 0.0f;
      }
    }

    /// 每筆新樣本呼叫一次。pose_time_ns 是**未扣 lead** 的姿態時刻；lin_vel 是 STAGE 座標軸的線速度（m/s）。
    void on_sample(const float lin_vel[3], int64_t pose_time_ns) {
      if (lin_vel == nullptr) {
        reset();
        return;
      }
      for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(lin_vel[i])) {
          reset();  // 非有限輸入不能當基準；下一次有限樣本重新開始
          return;
        }
      }
      if (!have_prev_) {
        restart(lin_vel, pose_time_ns);
        return;
      }
      if (pose_time_ns < prev_time_ns_) {
        if (static_cast<uint64_t>(prev_time_ns_) - static_cast<uint64_t>(pose_time_ns) <= k_dt_max_ns) {
          // 小幅倒退是時鐘對映往下修正造成的（樣本本身照順序）：只換基準、留著估計。歸零的話要約 30 ms 才估得回來，
          // 外地線路上修正又多，加速度會一直斷掉
          prev_time_ns_ = pose_time_ns;
          for (int i = 0; i < 3; ++i) {
            prev_v_[i] = static_cast<double>(lin_vel[i]);
          }
          return;
        }
        restart(lin_vel, pose_time_ns);  // 倒退很多：換了時鐘，舊狀態不可信
        return;
      }
      const uint64_t dt_ns = static_cast<uint64_t>(pose_time_ns) - static_cast<uint64_t>(prev_time_ns_);
      if (dt_ns > k_dt_max_ns) {
        restart(lin_vel, pose_time_ns);  // 空窗太久：加速度歸零，以這一筆重新開始
        return;
      }
      if (dt_ns < k_dt_min_ns) {
        return;  // 重複或太近：不更新，也保留上一筆當基準
      }
      const double dt_s = static_cast<double>(dt_ns) * 1e-9;
      const double g = 1.0 - std::exp(-dt_s / k_acc_tau_s);
      double next[3];
      for (int i = 0; i < 3; ++i) {
        const double deriv = (static_cast<double>(lin_vel[i]) - prev_v_[i]) / dt_s;
        next[i] = acc_[i] + (deriv - acc_[i]) * g;
      }
      const double len = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);
      if (len > max_len_ && len > 0.0) {
        const double scale = max_len_ / len;
        for (int i = 0; i < 3; ++i) {
          next[i] *= scale;
        }
      }
      for (int i = 0; i < 3; ++i) {
        acc_[i] = next[i];
        lin[i] = static_cast<float>(next[i]);
      }
      // float 捨入可能讓長度比上限多一兩個 ulp；再等比收回一次，確保送出去的值不超過上限
      const float flen = std::sqrt(lin[0] * lin[0] + lin[1] * lin[1] + lin[2] * lin[2]);
      if (flen > static_cast<float>(max_len_) && flen > 0.0f) {
        const float fscale = static_cast<float>(max_len_) / flen;
        for (int i = 0; i < 3; ++i) {
          lin[i] *= fscale;
          acc_[i] = static_cast<double>(lin[i]);
        }
      }
      prev_time_ns_ = pose_time_ns;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = static_cast<double>(lin_vel[i]);
      }
    }

    const float *accel() const {
      return lin;
    }

    double length() const {
      return std::sqrt(static_cast<double>(lin[0]) * lin[0] + static_cast<double>(lin[1]) * lin[1] + static_cast<double>(lin[2]) * lin[2]);
    }

    double max_len() const {
      return max_len_;
    }

  private:
    void restart(const float lin_vel[3], int64_t pose_time_ns) {
      have_prev_ = true;
      prev_time_ns_ = pose_time_ns;
      for (int i = 0; i < 3; ++i) {
        prev_v_[i] = static_cast<double>(lin_vel[i]);
        acc_[i] = 0.0;
        lin[i] = 0.0f;
      }
    }

    double max_len_ = k_acc_max;
    bool have_prev_ = false;
    int64_t prev_time_ns_ = 0;
    double prev_v_[3] {};
    double acc_[3] {};
  };
}  // namespace vr::runtime_lead
