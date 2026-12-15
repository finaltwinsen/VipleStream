/**
 * @file src/vr/vr_padmode_map.h
 * @brief §VR-PADMODE：Frame 手把 → Xbox 手把的對應與「兩支選單鍵長按」偵測（純函式，可單元測試）。
 *
 * 不使用 VR 手把的遊戲（賽車、一般手把遊戲：Assetto Corsa、ACC、GRIP）在 VR 裡只讀 XInput，Frame 手把
 * 只交給 SteamVR 時完全沒反應。手把模式時 server 另外插一支虛擬 Xbox 360 手把，把兩手的狀態合成一支送過去。
 * 按鍵旗標與 platf::gamepad_state_t 同值（vr_padmode.cpp 有 static_assert）。
 */
#pragma once

#include <cmath>
#include <cstdint>

#include <optional>

#include <moonlight-common-c/src/VipleVr.h>

namespace vr::padmode {

  // 與 platform/common.h 的 platf::* 按鍵旗標同值
  constexpr uint32_t k_dpad_up = 0x0001;
  constexpr uint32_t k_dpad_down = 0x0002;
  constexpr uint32_t k_dpad_left = 0x0004;
  constexpr uint32_t k_dpad_right = 0x0008;
  constexpr uint32_t k_start = 0x0010;
  constexpr uint32_t k_back = 0x0020;
  constexpr uint32_t k_left_stick = 0x0040;
  constexpr uint32_t k_right_stick = 0x0080;
  constexpr uint32_t k_left_button = 0x0100;
  constexpr uint32_t k_right_button = 0x0200;
  constexpr uint32_t k_a = 0x1000;
  constexpr uint32_t k_b = 0x2000;
  constexpr uint32_t k_x = 0x4000;
  constexpr uint32_t k_y = 0x8000;

  struct xpad_t {
    uint32_t buttons = 0;
    uint8_t lt = 0;
    uint8_t rt = 0;
    int16_t lx = 0;
    int16_t ly = 0;
    int16_t rx = 0;
    int16_t ry = 0;

    bool operator==(const xpad_t &o) const {
      return buttons == o.buttons && lt == o.lt && rt == o.rt && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry;
    }
  };

  /**
   * @brief 兩手 → 一支 Xbox 手把。in[0]＝左手、in[1]＝右手（0x5506 的順序）。
   *
   * Frame：右手 A／B／x／y（VIPLE_VR_BTN_A／B／C／D）→ A／B／X／Y；左手 dpad 下／右／左／上（同四個位元）→ 十字鍵；
   * bumper → LB／RB；扳機 → LT／RT；搖桿（含按下）→ LS／RS；右手 menu → Start、左手 view（MENU 位元）→ Back。
   * 握把與系統鍵不對應（留給 SteamVR）。左手不是 Frame 時（Touch 等）左手 A／B＝X／Y。
   * 沒在追蹤（flags 沒有 active）的那一手當成沒按。suppress_menu＝兩支選單鍵正在長按切換：不送 Start／Back。
   * 兩支搖桿同時按下＝client 的方向盤快捷鍵（§VR-WHEEL）：那段期間不送 LS／RS。
   */
  inline xpad_t map_frame(const VIPLE_VR_CONTROLLER_INPUT in[2], bool suppress_menu) {
    xpad_t o;
    const VIPLE_VR_CONTROLLER_INPUT &l = in[0];
    const VIPLE_VR_CONTROLLER_INPUT &r = in[1];
    const bool l_on = (l.flags & VIPLE_VR_CTRL_ACTIVE) != 0;
    const bool r_on = (r.flags & VIPLE_VR_CTRL_ACTIVE) != 0;
    const uint32_t lb = l_on ? l.buttons : 0;
    const uint32_t rb = r_on ? r.buttons : 0;
    if (rb & VIPLE_VR_BTN_A) o.buttons |= k_a;
    if (rb & VIPLE_VR_BTN_B) o.buttons |= k_b;
    if (rb & VIPLE_VR_BTN_C) o.buttons |= k_x;
    if (rb & VIPLE_VR_BTN_D) o.buttons |= k_y;
    if (l.profile == VIPLE_VR_CTRL_PROFILE_FRAME) {
      if (lb & VIPLE_VR_BTN_A) o.buttons |= k_dpad_down;
      if (lb & VIPLE_VR_BTN_B) o.buttons |= k_dpad_right;
      if (lb & VIPLE_VR_BTN_C) o.buttons |= k_dpad_left;
      if (lb & VIPLE_VR_BTN_D) o.buttons |= k_dpad_up;
    } else {
      if (lb & VIPLE_VR_BTN_A) o.buttons |= k_x;
      if (lb & VIPLE_VR_BTN_B) o.buttons |= k_y;
    }
    if (lb & VIPLE_VR_BTN_BUMPER) o.buttons |= k_left_button;
    if (rb & VIPLE_VR_BTN_BUMPER) o.buttons |= k_right_button;
    if (!((lb & VIPLE_VR_BTN_THUMBSTICK) && (rb & VIPLE_VR_BTN_THUMBSTICK))) {
      if (lb & VIPLE_VR_BTN_THUMBSTICK) o.buttons |= k_left_stick;
      if (rb & VIPLE_VR_BTN_THUMBSTICK) o.buttons |= k_right_stick;
    }
    if (!suppress_menu) {
      if (rb & VIPLE_VR_BTN_MENU) o.buttons |= k_start;
      if (lb & VIPLE_VR_BTN_MENU) o.buttons |= k_back;
    }
    if (l_on) {
      o.lt = static_cast<uint8_t>(l.trigger >> 8);
      o.lx = l.stickX;
      o.ly = l.stickY;
    }
    if (r_on) {
      o.rt = static_cast<uint8_t>(r.trigger >> 8);
      o.rx = r.stickX;
      o.ry = r.stickY;
    }
    return o;
  }

  /// 兩手的選單鍵（左手 view、右手 menu）是否同時按著
  inline bool both_menu(const VIPLE_VR_CONTROLLER_INPUT in[2]) {
    return (in[0].flags & VIPLE_VR_CTRL_ACTIVE) && (in[1].flags & VIPLE_VR_CTRL_ACTIVE) && (in[0].buttons & VIPLE_VR_BTN_MENU) &&
           (in[1].buttons & VIPLE_VR_BTN_MENU);
  }

  /**
   * @brief §VR-WHEEL：兩手握著一個看不見的方向盤，轉動的角度取代左搖桿 X。
   *
   * 角度＝右手減左手的向量在「方向盤平面」裡的傾角：平面的水平軸 axis 跟著兩手連線的水平方向（方向盤擺正時慢慢追，
   * 換姿勢、轉身也不會偏），垂直軸是世界的上方。逐樣本展開角度，所以轉超過 90 度（手交叉）也連續。右轉（右手往下）
   * 為正。任何一手沒在追蹤就失效（回 nullopt，維持搖桿），重新抓到時從當下的角度重新開始。
   */
  struct wheel_t {
    float axis_x = 0.0f;  ///< 方向盤平面的水平軸（單位向量，x／z）；0／0＝還沒建立
    float axis_z = 0.0f;
    float angle = 0.0f;  ///< 展開後的角度（弧度，右轉為正）
    bool valid = false;

    static constexpr float k_pi = 3.14159265358979f;
    static constexpr float k_min_span_m = 0.12f;  ///< 兩手距離小於這個值（手疊在一起）不更新
    static constexpr float k_follow = 0.02f;  ///< 擺正時水平軸追蹤的速度（每個樣本）
    static constexpr float k_follow_below = 0.35f;  ///< 角度小於約 20 度才追

    void reset() {
      valid = false;
      angle = 0.0f;
      // §REVIEW-1215 R028：不修——reset() 不清 axis_x／axis_z；清掉會讓追蹤短暫中斷後兩手上下擺時算出 ±90 度。
      // 非有限座標已在 step() 入口擋掉，axis 不會變成 NaN。
    }

    /**
     * @param l／r 左右手的位置（公尺，client 參考空間，y 朝上）
     * @return 展開後的角度（弧度）；nullopt＝目前算不出來
     */
    std::optional<float> step(const float l[3], const float r[3], bool both_tracked) {
      if (!both_tracked || !l || !r) {
        reset();
        return std::nullopt;
      }
      // §REVIEW-1215 R028：0x5506 的座標直接 memcpy 進來的不可信值，非有限值不可進入下面的比較與 atan2
      if (!std::isfinite(l[0]) || !std::isfinite(l[1]) || !std::isfinite(l[2]) ||
          !std::isfinite(r[0]) || !std::isfinite(r[1]) || !std::isfinite(r[2])) {
        reset();
        return std::nullopt;
      }
      const float vx = r[0] - l[0];
      const float vy = r[1] - l[1];
      const float vz = r[2] - l[2];
      if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz)) {
        reset();
        return std::nullopt;
      }
      const float h = std::sqrt(vx * vx + vz * vz);
      if (!std::isfinite(h)) {
        reset();
        return std::nullopt;
      }
      if (std::sqrt(h * h + vy * vy) < k_min_span_m) {
        if (valid) {
          return angle;
        }
        return std::nullopt;
      }
      if (axis_x == 0.0f && axis_z == 0.0f) {
        if (h < k_min_span_m || std::fabs(vy) > h) {
          return std::nullopt;  // 第一次要兩手大致水平才建立方向盤平面
        }
        axis_x = vx / h;
        axis_z = vz / h;
      }
      const float along = vx * axis_x + vz * axis_z;
      const float raw = -std::atan2(vy, along);  // 右手往下＝右轉＝正
      if (!std::isfinite(along) || !std::isfinite(raw)) {
        reset();
        return std::nullopt;
      }
      if (!valid) {
        angle = raw;
        valid = true;
      } else {
        float d = raw - std::remainder(angle, 2.0f * k_pi);
        d = std::remainder(d, 2.0f * k_pi);
        angle += d;
      }
      // 擺正時讓水平軸慢慢對齊兩手連線（轉身、換座位姿勢）；只追同方向，免得轉 180 度時翻面
      if (std::fabs(angle) < k_follow_below && h >= k_min_span_m && along > 0.0f) {
        float nx = axis_x + (vx / h - axis_x) * k_follow;
        float nz = axis_z + (vz / h - axis_z) * k_follow;
        const float n = std::sqrt(nx * nx + nz * nz);
        if (n > 1e-4f) {
          axis_x = nx / n;
          axis_z = nz / n;
        }
      }
      return angle;
    }
  };

  /// 方向盤角度 → 左搖桿 X。range_deg＝左打到底到右打到底的總角度
  inline int16_t wheel_to_stick(float angle_rad, int range_deg) {
    // §REVIEW-1215 R028：非有限角度送進 lround 是未定義行為，直接回置中
    if (!std::isfinite(angle_rad)) {
      return 0;
    }
    const float half = static_cast<float>(range_deg > 0 ? range_deg : VIPLE_VR_WHEEL_RANGE_DEFAULT_DEG) * 0.5f * wheel_t::k_pi / 180.0f;
    float v = angle_rad / half;
    v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
    return static_cast<int16_t>(std::lround(v * 32767.0f));
  }

  /// input[0].reserved → 方向盤設定；回傳 0＝關，否則轉向總角度（度）
  inline int wheel_range_deg(const VIPLE_VR_CONTROLLER_INPUT in[2]) {
    const uint8_t b = in[0].reserved;
    if (!(b & VIPLE_VR_WHEEL_ON)) {
      return 0;
    }
    const int r = (b & VIPLE_VR_WHEEL_RANGE_MASK) * 10;
    return r > 0 ? r : VIPLE_VR_WHEEL_RANGE_DEFAULT_DEG;
  }

  /**
   * @brief §PALVR-HANDS P1：直接提交場次用右手的方向轉視角（右搖桿 X）。設計見 docs/specs/palvr_motion_controllers.md §2.1。
   *
   * 預設是最保守的一組（第 6 節待決事項，等使用者戴頭盔確認）：
   *   - 只有「按住右手握把」時才生效（離合器）。手垂著、放在腿上時 grip 軸會指向下方，yaw 在極點附近亂跳，
   *     不按住就轉視角會讓畫面自己轉。握把今天沒有 Xbox 對應，按住不會多觸發遊戲動作。
   *   - 只做 yaw → 右搖桿 X。pitch 不轉（頭部追蹤已經管上下看，再用手推上下容易暈）。
   *   - 真的搖桿優先：右搖桿已經推到死區外（|rx| 或 |ry| ≥ k_hand_view_stick_idle）時不覆寫。
   *   - 手對頭的 pitch 超過 k_hand_view_max_pitch_deg（指向太上或太下）時不轉，避免極點附近的 yaw 雜訊。
   *   - 死區 k_hand_view_deadzone_deg 內為 0，到 k_hand_view_full_deg 線性推到底，之外飽和。
   * 角度的正負號與 vr_palvr_hands_core.h 的 aim_relative_deg 相同：yaw 正＝手往左 → 搖桿 X 負（往左轉）。
   */
  inline constexpr float k_hand_view_deadzone_deg = 12.0f;
  inline constexpr float k_hand_view_full_deg = 40.0f;
  inline constexpr float k_hand_view_max_pitch_deg = 55.0f;
  inline constexpr int16_t k_hand_view_stick_idle = 8000;  ///< 約 25%：真的搖桿推過這個值就以搖桿為準
  inline constexpr uint16_t k_hand_view_grip_on = 32768;  ///< 握把類比值過半也算按住

  struct hand_view_in_t {
    bool aim_ok = false;  ///< 頭與右手都在追蹤、四元數有效
    float yaw_deg = 0.0f;  ///< 右手 grip 相對頭的 yaw（正＝往左）
    float pitch_deg = 0.0f;  ///< 右手 grip 相對頭的 pitch（正＝往上）
  };

  /// 右手握把是否按住（離合器）。右手不是 active 時一律放開
  inline bool hand_view_clutch(const VIPLE_VR_CONTROLLER_INPUT &r) {
    if (!(r.flags & VIPLE_VR_CTRL_ACTIVE)) {
      return false;
    }
    return (r.buttons & VIPLE_VR_BTN_GRIP) != 0 || r.grip >= k_hand_view_grip_on;
  }

  /// 相對頭的 yaw（度）→ 右搖桿 X。死區內 0；yaw 正（往左）→ 負值
  inline int16_t hand_view_stick_x(float yaw_deg) {
    if (!std::isfinite(yaw_deg)) {
      return 0;
    }
    const float mag = std::fabs(yaw_deg);
    if (mag <= k_hand_view_deadzone_deg) {
      return 0;
    }
    float v = (mag - k_hand_view_deadzone_deg) / (k_hand_view_full_deg - k_hand_view_deadzone_deg);
    v = v > 1.0f ? 1.0f : v;
    const long s = std::lround(v * 32767.0f);
    return static_cast<int16_t>(yaw_deg > 0.0f ? -s : s);
  }

  /**
   * @brief 把手的方向疊進已對應好的 Xbox 狀態。in[1]＝右手。
   * @return true＝這一筆由手的方向決定了右搖桿 X（含死區內送 0）；false＝沒動 x
   */
  inline bool apply_hand_view(xpad_t &x, const VIPLE_VR_CONTROLLER_INPUT in[2], const hand_view_in_t &hv) {
    if (!hv.aim_ok || !hand_view_clutch(in[1])) {
      return false;
    }
    if (!std::isfinite(hv.yaw_deg) || !std::isfinite(hv.pitch_deg) || std::fabs(hv.pitch_deg) > k_hand_view_max_pitch_deg) {
      return false;
    }
    const int rx = x.rx;
    const int ry = x.ry;
    if (rx >= k_hand_view_stick_idle || rx <= -k_hand_view_stick_idle || ry >= k_hand_view_stick_idle || ry <= -k_hand_view_stick_idle) {
      return false;
    }
    x.rx = hand_view_stick_x(hv.yaw_deg);
    return true;
  }

  /**
   * @brief 長按偵測：連續按住 hold_ms 觸發一次，放開後才能再觸發。
   */
  struct combo_t {
    int64_t since_ms = -1;
    bool fired = false;

    /// @return true＝這一刻觸發；held 回報目前是否正在長按（用來暫停 Start／Back）
    bool step(bool pressed, int64_t now_ms, int64_t hold_ms, bool *held = nullptr) {
      if (!pressed) {
        since_ms = -1;
        fired = false;
        if (held) *held = false;
        return false;
      }
      if (since_ms < 0) {
        since_ms = now_ms;
      }
      if (held) *held = true;
      if (!fired && now_ms - since_ms >= hold_ms) {
        fired = true;
        return true;
      }
      return false;
    }
  };

}  // namespace vr::padmode
