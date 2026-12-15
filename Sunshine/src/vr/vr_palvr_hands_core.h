/**
 * @file src/vr/vr_palvr_hands_core.h
 * @brief §PALVR-HANDS P0：直接提交場次的手把盤點（純函式，不含 logging）。只讀、不改行為。
 *
 * 拆出來的原因：單元測試要能不拉 server 的 logging 獨立編譯（scripts/ut/ut_build.cmd）。
 * 會寫 log 的 `log_tracking` 在 `vr_palvr_hands.h`。
 *
 * 資料是 server 已經收到的 0x5506（`vr_handle_tracking` 的樣本）。Xbox 欄位呼叫
 * `vr::padmode::map_frame`（`vr_padmode_map.h`），不改對應表、不改 palvr ABI、不改編碼。
 * 呼叫端只在 `vr::palvr::session_armed()` 為真時進來（捷徑 `direct_for` 且 captureSource=2
 * 才會 `arm_session`）。非直接提交與 2D 不會呼叫這裡。
 *
 * 相對頭部的 yaw／pitch（度），正負號跟模擬頭盔 `--vr-puppet` 同一套
 * （`moonlight-qt/app/streaming/vr/vrsynthetic.cpp` 的 `q = qYaw(+Y) * qPitch(+X) * qRoll(+Z)`）：
 *   - 參考空間與 0x5506 相同：Y 朝上、公尺、四元數 x,y,z,w。身分旋轉時 grip 的前方是 -Z。
 *   - q_rel = inverse(q_head) * q_hand，再把 (0,0,-1) 轉進頭的座標，得到 grip 軸指向。
 *   - yaw 正＝往左（繞 +Y）。頭的 yaw 為 0、puppet 的 `right` yaw 寫 90 時，這欄約 +90。
 *   - pitch 正＝往上（繞 +X）。
 *   - 繞指向軸的 roll 不改變這兩個角。位置不參與（位置另外以世界座標印出）。
 *   - 四元數不是有限值、或長度接近 0：沒有指向，log 印 na，不當成 0 度。
 *
 * 有變化才印、每秒最多一行。靜止時模擬頭盔的手有約 ±1.5 mm、±0.3 度的晃動，
 * 所以位置要差 5 mm、角度要差 1 度才算變；按鍵、搖桿、印出來的扳機／握把兩位小數、
 * Xbox 欄位有差就算變。追蹤中斷超過 1 秒再來的下一筆，即使沒變也補印一次，
 * 避免新場次的姿勢與上一場相同時完全沒有這行。
 */
#pragma once

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>

#include "vr_padmode_map.h"

namespace vr::palvr_hands {

  /// 兩行之間的最短間隔，也是「追蹤中斷多久就視為新的一段」的門檻（毫秒）
  inline constexpr int64_t k_log_interval_ms = 1000;
  /// 世界座標位置：任一軸差到這個值才算變了（公尺）。5 mm，蓋過 puppet 的 ±1.5 mm 晃動
  inline constexpr float k_pos_change_m = 0.005f;
  /// 相對頭的 yaw／pitch：差到這個值才算變了（度）。1 度，蓋過 puppet 的 ±0.3 度晃動
  inline constexpr float k_aim_change_deg = 1.0f;

  struct aim_deg_t {
    bool ok = false;
    float yaw_deg = 0.0f;  ///< 正＝往左
    float pitch_deg = 0.0f;  ///< 正＝往上
  };

  struct quat_t {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
  };

  inline bool quat_finite(const float q[4]) {
    return std::isfinite(q[0]) && std::isfinite(q[1]) && std::isfinite(q[2]) && std::isfinite(q[3]);
  }

  /// 長度太小或不是有限值就失敗。成功時回傳單位四元數
  inline quat_t quat_normalize(const float q[4], bool &ok) {
    ok = false;
    if (!quat_finite(q)) {
      return {};
    }
    const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!(n2 > 1.0e-8f)) {
      return {};
    }
    const float inv = 1.0f / std::sqrt(n2);
    ok = true;
    return {q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv};
  }

  inline quat_t quat_mul(quat_t a, quat_t b) {
    return {
      a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
  }

  /// 單位四元數的逆就是共軛
  inline quat_t quat_inv(quat_t q) {
    return {-q.x, -q.y, -q.z, q.w};
  }

  /**
   * @brief 手的 grip 四元數相對頭的 yaw／pitch（度）。
   *        正負號見檔頭。head_rot、hand_rot 都是 x,y,z,w。
   */
  inline aim_deg_t aim_relative_deg(const float head_rot[4], const float hand_rot[4]) {
    aim_deg_t out;
    bool ok_h = false;
    bool ok_n = false;
    const quat_t head = quat_normalize(head_rot, ok_h);
    const quat_t hand = quat_normalize(hand_rot, ok_n);
    if (!ok_h || !ok_n) {
      return out;
    }
    const quat_t rel_raw = quat_mul(quat_inv(head), hand);
    const float rel_a[4] = {rel_raw.x, rel_raw.y, rel_raw.z, rel_raw.w};
    bool ok_rel = false;
    const quat_t rel = quat_normalize(rel_a, ok_rel);
    if (!ok_rel) {
      return out;
    }
    // 轉 (0,0,-1)。公式假設單位四元數：v' = v + 2 w (q×v) + 2 (q×(q×v))
    const float fx = -2.0f * rel.w * rel.y - 2.0f * rel.z * rel.x;
    const float fy = 2.0f * rel.w * rel.x - 2.0f * rel.z * rel.y;
    const float fz = -1.0f + 2.0f * rel.x * rel.x + 2.0f * rel.y * rel.y;
    if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(fz)) {
      return out;
    }
    const double yaw = std::atan2(static_cast<double>(-fx), static_cast<double>(-fz));
    const double hyp = std::sqrt(static_cast<double>(fx) * fx + static_cast<double>(fz) * fz);
    const double pitch = std::atan2(static_cast<double>(fy), hyp);
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) {
      return out;
    }
    constexpr double k_rad2deg = 180.0 / 3.14159265358979323846;
    out.ok = true;
    out.yaw_deg = static_cast<float>(yaw * k_rad2deg);
    out.pitch_deg = static_cast<float>(pitch * k_rad2deg);
    return out;
  }

  /**
   * @brief §PALVR-HANDS P1：從一筆追蹤樣本取右手相對頭的方向，給 padmode 的 apply_hand_view。
   *        頭或右手沒有 TRK 旗標、四元數無效時 aim_ok＝false（不轉視角）。
   */
  inline vr::padmode::hand_view_in_t right_hand_view(const VIPLE_VR_TRACKING &sample) {
    vr::padmode::hand_view_in_t hv;
    if (!(sample.flags & VIPLE_VR_TRK_HMD) || !(sample.flags & VIPLE_VR_TRK_RIGHT)) {
      return hv;
    }
    float head_rot[4];
    float hand_rot[4];
    std::memcpy(head_rot, sample.pose[VIPLE_VR_POSE_HMD].rot, sizeof head_rot);
    std::memcpy(hand_rot, sample.pose[VIPLE_VR_POSE_RIGHT].rot, sizeof hand_rot);
    const aim_deg_t a = aim_relative_deg(head_rot, hand_rot);
    hv.aim_ok = a.ok;
    hv.yaw_deg = a.yaw_deg;
    hv.pitch_deg = a.pitch_deg;
    return hv;
  }

  /// 0–65535 → 0–1。印出來的兩位小數與此相同
  inline float u16_ratio(uint16_t v) {
    return static_cast<float>(static_cast<double>(v) / 65535.0);
  }

  /// 印在 log 上的百分點（0–100）。不是有限值回 -1
  inline int ratio_centi(float r) {
    if (!std::isfinite(r)) {
      return -1;
    }
    long c = std::lround(static_cast<double>(r) * 100.0);
    if (c < 0) {
      c = 0;
    }
    if (c > 100) {
      c = 100;
    }
    return static_cast<int>(c);
  }

  struct hand_snap_t {
    bool active = false;  ///< input.flags 的 VIPLE_VR_CTRL_ACTIVE。padmode 沒有這個位元就把該手當全放
    bool tracked = false;  ///< 0x5506 flags 的 TRK_LEFT 或 TRK_RIGHT。沒有就不印位置與指向
    bool pos_ok = false;
    bool aim_ok = false;
    float pos[3] = {};  ///< grip 世界座標，公尺，Y 朝上。只有 pos_ok 才有意義
    float yaw_deg = 0.0f;
    float pitch_deg = 0.0f;
    float trig = 0.0f;  ///< 扳機類比 0–1，封包原值，不管 active
    float grip = 0.0f;  ///< 握把類比 0–1，封包原值。map_frame 不讀握把
    int16_t stick_x = 0;
    int16_t stick_y = 0;
    uint32_t buttons = 0;  ///< VIPLE_VR_BTN_* 位元，封包原值
  };

  struct hands_snapshot_t {
    uint32_t sample_id = 0;
    hand_snap_t hand[2] {};  ///< [0] 左、[1] 右，與 input[2] 同序
    /// map_frame(input, suppress_menu=false)＋apply_hand_view（P1）。不含方向盤對左搖桿 X 的覆寫
    /// （帕魯直接提交不開方向盤）。兩支選單鍵長按時 ViGEm 會少送 Start／Back，A／B／X／Y、LT／RT、搖桿不受影響
    vr::padmode::xpad_t xbox {};
  };

  inline void copy_floats(float *dst, const float *src, std::size_t n) {
    std::memcpy(dst, src, n * sizeof(float));
  }

  inline hand_snap_t make_hand(const VIPLE_VR_TRACKING &sample, int index, bool tracked, bool head_ok, const float head_rot[4]) {
    hand_snap_t h;
    const VIPLE_VR_CONTROLLER_INPUT &in = sample.input[index];
    h.active = (in.flags & VIPLE_VR_CTRL_ACTIVE) != 0;
    h.tracked = tracked;
    h.trig = u16_ratio(in.trigger);
    h.grip = u16_ratio(in.grip);
    h.stick_x = in.stickX;
    h.stick_y = in.stickY;
    h.buttons = in.buttons;
    if (!tracked) {
      return h;
    }
    const int pose_i = index == 0 ? VIPLE_VR_POSE_LEFT : VIPLE_VR_POSE_RIGHT;
    float pos[3];
    float rot[4];
    copy_floats(pos, sample.pose[pose_i].pos, 3);
    copy_floats(rot, sample.pose[pose_i].rot, 4);
    h.pos_ok = std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]);
    if (h.pos_ok) {
      h.pos[0] = pos[0];
      h.pos[1] = pos[1];
      h.pos[2] = pos[2];
    }
    if (head_ok) {
      const aim_deg_t aim = aim_relative_deg(head_rot, rot);
      h.aim_ok = aim.ok;
      h.yaw_deg = aim.yaw_deg;
      h.pitch_deg = aim.pitch_deg;
    }
    return h;
  }

  /// 從一筆已收下的追蹤樣本做出盤點。不讀共享記憶體，不改樣本
  inline hands_snapshot_t make_snapshot(const VIPLE_VR_TRACKING &sample) {
    hands_snapshot_t s;
    s.sample_id = sample.sampleId;
    const bool head_trk = (sample.flags & VIPLE_VR_TRK_HMD) != 0;
    float head_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool head_ok = false;
    if (head_trk) {
      copy_floats(head_rot, sample.pose[VIPLE_VR_POSE_HMD].rot, 4);
      quat_normalize(head_rot, head_ok);
    }
    s.hand[0] = make_hand(sample, 0, (sample.flags & VIPLE_VR_TRK_LEFT) != 0, head_ok, head_rot);
    s.hand[1] = make_hand(sample, 1, (sample.flags & VIPLE_VR_TRK_RIGHT) != 0, head_ok, head_rot);
    s.xbox = vr::padmode::map_frame(sample.input, false);
    // §PALVR-HANDS P1：與 controller_t 送給 ViGEm 的同一套（按住右手握把時右搖桿 X 由手的方向決定）
    vr::padmode::apply_hand_view(s.xbox, sample.input, right_hand_view(sample));
    return s;
  }

  inline bool hand_changed(const hand_snap_t &a, const hand_snap_t &b) {
    if (a.active != b.active || a.tracked != b.tracked || a.pos_ok != b.pos_ok || a.aim_ok != b.aim_ok) {
      return true;
    }
    if (a.stick_x != b.stick_x || a.stick_y != b.stick_y || a.buttons != b.buttons) {
      return true;
    }
    if (ratio_centi(a.trig) != ratio_centi(b.trig) || ratio_centi(a.grip) != ratio_centi(b.grip)) {
      return true;
    }
    if (a.pos_ok && b.pos_ok) {
      if (std::fabs(a.pos[0] - b.pos[0]) >= k_pos_change_m || std::fabs(a.pos[1] - b.pos[1]) >= k_pos_change_m ||
          std::fabs(a.pos[2] - b.pos[2]) >= k_pos_change_m) {
        return true;
      }
    }
    if (a.aim_ok && b.aim_ok) {
      // §REVIEW-1215 R029：yaw 來自 atan2，範圍 (-180, 180]；跨 ±180 的晃動要先迴繞再比
      if (std::fabs(std::remainder(a.yaw_deg - b.yaw_deg, 360.0f)) >= k_aim_change_deg ||
          std::fabs(a.pitch_deg - b.pitch_deg) >= k_aim_change_deg) {
        return true;
      }
    }
    return false;
  }

  /// sample_id 每筆都變，不拿來判斷「手有沒有變」
  inline bool snapshot_changed(const hands_snapshot_t &a, const hands_snapshot_t &b) {
    if (!(a.xbox == b.xbox)) {
      return true;
    }
    return hand_changed(a.hand[0], b.hand[0]) || hand_changed(a.hand[1], b.hand[1]);
  }

  struct emit_state_t {
    bool have = false;
    int64_t last_emit_ms = 0;
    int64_t last_seen_ms = 0;
    hands_snapshot_t last {};
  };

  struct emit_decision_t {
    bool emit = false;
    emit_state_t next {};
  };

  /**
   * @brief 決定這一筆要不要印。now_ms 由呼叫端給（測試可假時間）。
   *        還沒印過、或與上一行有差而且距上一行已滿 1 秒，才印。
   *        距上一筆樣本已滿 1 秒（中間沒有追蹤）也算一段新的，即使數值相同。
   */
  inline emit_decision_t consider_emit(const emit_state_t &prev, const hands_snapshot_t &snap, int64_t now_ms) {
    emit_decision_t d;
    d.next = prev;
    d.next.last_seen_ms = now_ms;
    const bool resumed = prev.have && (now_ms - prev.last_seen_ms) >= k_log_interval_ms;
    const bool changed = !prev.have || resumed || snapshot_changed(prev.last, snap);
    const bool due = !prev.have || (now_ms - prev.last_emit_ms) >= k_log_interval_ms;
    if (changed && due) {
      d.emit = true;
      d.next.have = true;
      d.next.last_emit_ms = now_ms;
      d.next.last = snap;
    }
    return d;
  }

  inline std::string format_deg(float deg) {
    long t = std::lround(static_cast<double>(deg) * 10.0);
    const bool neg = t < 0;
    if (neg) {
      t = -t;
    }
    return std::format("{}{}.{}", neg ? "-" : "", t / 10, static_cast<int>(t % 10));
  }

  inline std::string format_milli(float v) {
    // §REVIEW-1213 U024#1：make_hand 只擋 NaN／Inf，修改過的 client 可送有限但極大的座標。以前直接
    // std::lround（回傳 long，Windows 是 32 位元），|v| ≥ 約 214 萬公尺就溢位（未定義行為），LONG_MIN 再取負
    // 又是一次。超過 1e6 公尺（遠大於任何遊玩區）一律印 "na"，其餘用 64 位元的 llround。
    if (!std::isfinite(v) || std::fabs(static_cast<double>(v)) > 1e6) {
      return "na";
    }
    long long m = std::llround(static_cast<double>(v) * 1000.0);
    const bool neg = m < 0;
    if (neg) {
      m = -m;
    }
    return std::format("{}{}.{:03}", neg ? "-" : "", m / 1000, static_cast<int>(m % 1000));
  }

  inline std::string format_ratio(float r) {
    const int c = ratio_centi(r);
    if (c < 0) {
      return "na";
    }
    return std::format("{:.2f}", static_cast<double>(c) / 100.0);
  }

  inline int on_bit(uint32_t mask, uint32_t bit) {
    return (mask & bit) != 0 ? 1 : 0;
  }

  inline std::string format_hand(char side, const hand_snap_t &h) {
    const std::string pos = h.pos_ok ? std::format("{},{},{}", format_milli(h.pos[0]), format_milli(h.pos[1]), format_milli(h.pos[2])) : std::string("na");
    const std::string yaw = h.aim_ok ? format_deg(h.yaw_deg) : std::string("na");
    const std::string pitch = h.aim_ok ? format_deg(h.pitch_deg) : std::string("na");
    return std::format("{} act={} trk={} pos={} yaw={} pitch={} trig={} grip={} stick={},{} btn=0x{:08x}", side, h.active ? 1 : 0, h.tracked ? 1 : 0, pos, yaw, pitch, format_ratio(h.trig), format_ratio(h.grip), static_cast<int>(h.stick_x), static_cast<int>(h.stick_y), h.buttons);
  }

  /// 一整行，含 tag。沒有換行
  inline std::string format_hands_line(const hands_snapshot_t &s) {
    using vr::padmode::k_a;
    using vr::padmode::k_b;
    using vr::padmode::k_back;
    using vr::padmode::k_dpad_down;
    using vr::padmode::k_dpad_left;
    using vr::padmode::k_dpad_right;
    using vr::padmode::k_dpad_up;
    using vr::padmode::k_left_button;
    using vr::padmode::k_left_stick;
    using vr::padmode::k_right_button;
    using vr::padmode::k_right_stick;
    using vr::padmode::k_start;
    using vr::padmode::k_x;
    using vr::padmode::k_y;
    const uint32_t m = s.xbox.buttons;
    return std::format(
      "[VIPLE-PALVR] hands id={} {} {} xbox A={} B={} X={} Y={} LB={} RB={} LT={} RT={} LS={},{} RS={},{} L3={} R3={} DU={} DD={} DL={} DR={} Start={} Back={} xbtn=0x{:08x}",
      s.sample_id,
      format_hand('L', s.hand[0]),
      format_hand('R', s.hand[1]),
      on_bit(m, k_a),
      on_bit(m, k_b),
      on_bit(m, k_x),
      on_bit(m, k_y),
      on_bit(m, k_left_button),
      on_bit(m, k_right_button),
      static_cast<int>(s.xbox.lt),
      static_cast<int>(s.xbox.rt),
      static_cast<int>(s.xbox.lx),
      static_cast<int>(s.xbox.ly),
      static_cast<int>(s.xbox.rx),
      static_cast<int>(s.xbox.ry),
      on_bit(m, k_left_stick),
      on_bit(m, k_right_stick),
      on_bit(m, k_dpad_up),
      on_bit(m, k_dpad_down),
      on_bit(m, k_dpad_left),
      on_bit(m, k_dpad_right),
      on_bit(m, k_start),
      on_bit(m, k_back),
      m);
  }

}  // namespace vr::palvr_hands
