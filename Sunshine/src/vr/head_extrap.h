// head_extrap.h - VipleStream §VR-HEAD-SMOOTH（2026-12-26；第二輪 2026-12-27 加轉動）：頭部外插的共用純函式（位置／轉動、長度收斂、上限與接軌時間常數）。
//
// 只依賴標準標頭；runtime（tools/linux_vr/runtime/viple_xr_head.h）與 SteamVR driver（pose_policy.h 的
// hmd_predictor_t）共用同一組規則，兩邊的 E 上限／120 ms 之後收斂與 τ 才不會各寫一份而分叉。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace viple_xr {

  // 與 OpenXR 的 XrVector3f 同形狀；這裡不 include OpenXR 標頭
  struct HeadVec3 {
    float x = 0;
    float y = 0;
    float z = 0;
  };

  using HeadPos = HeadVec3;

  inline constexpr double kHeadExtrapMin = -0.05;
  inline constexpr double kHeadTaperStart = 0.12;
  inline constexpr double kHeadTaperSpan = 0.03;
  inline constexpr double kHeadExtrapCap = 0.15;
  inline constexpr double kHeadQuadCap = 0.12;
  inline constexpr double kHeadAvgTau = 1.0;
  // §VR-HEAD-SMOOTH 第二輪（2026-12-27）：τ 上限 50→20 ms。舊版在顯示時刻比較新舊樣本，每次換樣本都把
  // 正常的外插誤差累加進 off、等於拉向舊預測；離線對照 τ 50→20 ms，誤差 44.5→36.3 mm（一般動作）、
  // 20.3→13.6 mm（快動作），抖動仍不到舊等速規則的一半。
  inline constexpr double kHeadTauMax = 0.02;
  inline constexpr double kHeadTauMinAvg = 0.035;
  inline constexpr double kHeadTauFullAvg = 0.070;
  inline constexpr double kHeadMinTau = 0.001;
  inline constexpr double kHeadMaxStepGap = 0.25;
  inline constexpr double kHeadMaxOff = 0.30;

  namespace detail {
    inline double head_clamp_unit(double v) {
      return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
    }

    /// 從原始外插長度 e（秒）得到 head_pos_at 採用的有效長度 ec 與二次項上限 q：
    /// e ≤ 120 ms 時 ec＝e、二次項完整；120～150 ms 之間指數收斂到 150 ms 上限；q 夾在 120 ms（二次項不再長）。
    inline double head_extrap_len(double e, double &q) {
      double ec = e;
      if (e > kHeadTaperStart) {
        ec = kHeadTaperStart + kHeadTaperSpan * (1.0 - std::exp(-(e - kHeadTaperStart) / kHeadTaperSpan));
        if (ec > kHeadExtrapCap) ec = kHeadExtrapCap;
      }
      q = ec < kHeadQuadCap ? ec : kHeadQuadCap;
      return ec;
    }

    /// 二次項的形狀：q 到 120 ms 之前是 ½·ec²，之後只沿 q＝120 ms 斜率線性延伸（與 head_pos_fields 相同）。
    inline double head_quad_extra(double ec, double q) {
      return 0.5 * q * q + q * (ec - q);
    }

    /// 平均外插長度決定接軌時間常數 τ：區網（<35 ms）為 0，遠端（≥70 ms）到 20 ms（kHeadTauMax）。
    inline double head_tau_for_avg(double e_avg) {
      return kHeadTauMax * head_clamp_unit((e_avg - kHeadTauMinAvg) / (kHeadTauFullAvg - kHeadTauMinAvg));
    }
  }  // namespace detail

  /// §VR-HEAD-SMOOTH 第二輪（2026-12-27）：轉動外插的共用純函式結果。
  /// rot 是旋轉向量（軸×弧度，左乘 q＝qexp(rot)·q）；slope 是顯示時刻的角速度 ω'。
  struct HeadRot {
    HeadVec3 rot {};
    HeadVec3 slope {};
  };

  /// 輸入 ω、α、g、E（秒）：rot＝ω·ec＋g·α·(½q²+q·(ec−q))、slope＝ω＋g·α·q，
  /// ec/q 用與位置同一個 head_extrap_len／head_quad_extra 規則。α、g 或 E 非有限時當 α＝0。
  inline HeadRot head_rot_fields(const float ang_vel[3], const float ang_acc[3], double gain, double e) {
    const double e_ok = std::isfinite(e) ? std::max(e, kHeadExtrapMin) : 0.0;
    double qd = 0.0;
    const double ec = detail::head_extrap_len(e_ok, qd);
    bool alpha_ok = std::isfinite(gain) && std::isfinite(ang_acc[0]) && std::isfinite(ang_acc[1]) && std::isfinite(ang_acc[2]);
    const double g = alpha_ok ? detail::head_clamp_unit(gain) : 0.0;
    if (!(g > 0.0)) alpha_ok = false;
    const bool w_ok = std::isfinite(ang_vel[0]) && std::isfinite(ang_vel[1]) && std::isfinite(ang_vel[2]);
    const double w0 = w_ok ? ang_vel[0] : 0.0;
    const double w1 = w_ok ? ang_vel[1] : 0.0;
    const double w2 = w_ok ? ang_vel[2] : 0.0;
    HeadRot r;
    if (!w_ok) {
      r.rot = HeadVec3 {};
      r.slope = HeadVec3 {};
      return r;
    }
    if (!alpha_ok) {
      r.rot = {(float) (w0 * ec), (float) (w1 * ec), (float) (w2 * ec)};
      r.slope = {ang_vel[0], ang_vel[1], ang_vel[2]};
      return r;
    }
    const double extra = detail::head_quad_extra(ec, qd);
    r.rot = {(float) (w0 * ec + g * ang_acc[0] * extra), (float) (w1 * ec + g * ang_acc[1] * extra),
             (float) (w2 * ec + g * ang_acc[2] * extra)};
    r.slope = {(float) (w0 + g * ang_acc[0] * qd), (float) (w1 + g * ang_acc[1] * qd), (float) (w2 + g * ang_acc[2] * qd)};
    return r;
  }

  /// 同一個式子以姿態時刻與目標時刻算 E；時刻不知道（0）就不外插（同 head_pos_fields）。
  inline HeadRot head_rot_at(const float ang_vel[3], const float ang_acc[3], double gain, int64_t pose_time_ns, int64_t t_ns) {
    const double raw_e = ((double) t_ns - (double) pose_time_ns) * 1e-9;
    const bool time_ok = t_ns > 0 && pose_time_ns > 0 && std::isfinite(raw_e);
    return head_rot_fields(ang_vel, ang_acc, gain, time_ok ? raw_e : 0.0);
  }

  namespace detail {
    inline HeadVec3 head_pos_fields(const float pos[3], const float vel[3], const float acc[3], float gain, int64_t pose_time_ns, int64_t t_ns) {
      const double raw_e = ((double) t_ns - (double) pose_time_ns) * 1e-9;
      // 時刻不知道（0）就不外插，跟舊的 predict_pose 一樣；不擋的話會當成樣本舊到底、一路外插到上限
      const bool time_ok = t_ns > 0 && pose_time_ns > 0 && std::isfinite(raw_e);
      const double e = time_ok ? std::max(raw_e, kHeadExtrapMin) : 0.0;
      double qd = 0.0;
      const double ec = head_extrap_len(e, qd);
      // 加速度或時刻不是有限值：當作沒有加速度（gain＝0）；gain 夾在 0～1
      bool acc_ok = time_ok && std::isfinite(gain);
      for (int i = 0; i < 3 && acc_ok; i++) acc_ok = std::isfinite(acc[i]);
      const float g = acc_ok ? (float) head_clamp_unit((double) gain) : 0.0f;
      const float ef = (float) ec;
      HeadVec3 r;
      if (!(g > 0.0f)) {
        // 這一支與舊 predict_pose 的算式、精度順序相同（e ≤ 0.12 時 ef 就是舊的 dt；負向下限相同）
        r.x = pos[0] + vel[0] * ef;
        r.y = pos[1] + vel[1] * ef;
        r.z = pos[2] + vel[2] * ef;
      } else {
        const float q = (float) qd;
        const float extra = 0.5f * q * q + q * (ef - q);
        r.x = pos[0] + vel[0] * ef + g * acc[0] * extra;
        r.y = pos[1] + vel[1] * ef + g * acc[1] * extra;
        r.z = pos[2] + vel[2] * ef + g * acc[2] * extra;
      }
      return r;
    }

    // 舊的頭部位置（predict_pose() 的等速外插；t 或 pose_time 為 0 時不外插）
    inline HeadVec3 head_pos_old_fields(const float pos[3], const float vel[3], int64_t pose_time_ns, int64_t t_ns) {
      HeadVec3 r {pos[0], pos[1], pos[2]};
      if (t_ns > 0 && pose_time_ns > 0) {
        const float dt = std::clamp((float) (((double) t_ns - (double) pose_time_ns) * 1e-9), -0.05f, 0.1f);
        r.x = pos[0] + vel[0] * dt;
        r.y = pos[1] + vel[1] * dt;
        r.z = pos[2] + vel[2] * dt;
      }
      return r;
    }
  }  // namespace detail



}  // namespace viple_xr
