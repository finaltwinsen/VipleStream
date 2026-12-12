/**
 * @file src/platform/linux/vr_dual_mode.h
 * @brief §VR-DUAL-EYE：雙卡來源模式（Pattern／Sbs／Mono／Pair／Hold）的純決策狀態機，可供單元測試獨立引入。
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace platf::linux_vr {

  enum class DualMode {
    Pattern,
    Sbs,
    Mono,
    Pair,
    Hold,
  };

  inline const char *dual_mode_name(DualMode mode) {
    switch (mode) {
      case DualMode::Sbs:
        return "sbs";
      case DualMode::Mono:
        return "mono";
      case DualMode::Pair:
        return "pair";
      case DualMode::Hold:
        return "hold";
      default:
        return "pattern";
    }
  }

  // 只有一隻眼或兩眼同時暫時斷開時先等這麼久，超時才切 Mono 或 Pattern。
  // 兩條連線通常只差幾毫秒、layer 重建環也會立即重連；不等的話每次開始、結束或換尺寸都會白白切黑或把編碼器搬家。
  inline constexpr auto kLoneEyeGrace = std::chrono::milliseconds(700);

  struct DualModeInputs {
    int sbs = -1;
    int left = -1;
    int right = -1;
    bool pair_compatible = false;  ///< left >= 0 && right >= 0 時兩眼是否屬於同一個程式且尺寸相符
    std::chrono::steady_clock::time_point now {};
  };

  struct DualModeDecision {
    DualMode mode = DualMode::Pattern;
    int src[2] = {-1, -1};
    bool mismatch = false;         ///< left >= 0 && right >= 0 但 !pair_compatible
    bool log_both_hold = false;    ///< 原本有畫面、兩眼同時不見而剛進入 Hold
    bool log_both_resumed = false; ///< 兩眼在 Hold 寬限期內重新配對成 Pair
    int64_t resumed_ms = 0;        ///< 從進入兩眼重連 Hold 到恢復 Pair 的毫秒數
  };

  /**
   * @brief 追蹤並決定雙卡擷取的來源模式（含單眼／雙眼重連的 700 ms 寬限）。
   */
  struct DualModeTracker {
    DualMode mode = DualMode::Pattern;
    bool lone_waiting = false;
    std::chrono::steady_clock::time_point lone_deadline {};
    bool both_waiting = false;
    std::chrono::steady_clock::time_point both_deadline {};
    bool reconnecting_hold = false;
    std::chrono::steady_clock::time_point reconnect_started_at {};

    bool deadline_reached(std::chrono::steady_clock::time_point now) const {
      return (lone_waiting && now >= lone_deadline) || (both_waiting && now >= both_deadline);
    }

    DualModeDecision decide(const DualModeInputs &in) {
      DualModeDecision out;
      const bool both_present = (in.left >= 0 && in.right >= 0);
      const bool lone = (in.sbs < 0) && ((in.left >= 0) != (in.right >= 0));
      const bool none = (in.sbs < 0) && (in.left < 0) && (in.right < 0);

      if (!lone) {
        lone_waiting = false;
      } else if (!lone_waiting) {
        lone_waiting = true;
        lone_deadline = in.now + kLoneEyeGrace;
      }

      if (!none) {
        both_waiting = false;
      }

      if (both_present) {
        if (in.pair_compatible) {
          out.mode = DualMode::Pair;
          out.src[0] = in.left;
          out.src[1] = in.right;
          if (reconnecting_hold) {
            out.log_both_resumed = true;
            const auto dt = in.now - reconnect_started_at;
            out.resumed_ms = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(dt).count());
            reconnecting_hold = false;
          }
        } else {
          out.mode = DualMode::Mono;
          out.src[0] = out.src[1] = in.left;
          out.mismatch = true;
          reconnecting_hold = false;
        }
      } else if (in.sbs >= 0) {
        out.mode = DualMode::Sbs;
        out.src[0] = out.src[1] = in.sbs;
        reconnecting_hold = false;
      } else if (lone) {
        if (in.now >= lone_deadline) {
          out.mode = DualMode::Mono;
          out.src[0] = out.src[1] = (in.left >= 0) ? in.left : in.right;
          reconnecting_hold = false;
        } else {
          // 還在等另一隻眼：原本送等待畫面就繼續送；原本有畫面就停在最後一張（Hold）。
          out.mode = (mode == DualMode::Pattern) ? DualMode::Pattern : DualMode::Hold;
        }
      } else {
        // 兩眼都沒有連線：原本已經在等待畫面就維持 Pattern；原本有畫面則先 Hold 最多 kLoneEyeGrace。
        if (mode == DualMode::Pattern) {
          out.mode = DualMode::Pattern;
          both_waiting = false;
          reconnecting_hold = false;
        } else {
          if (!both_waiting) {
            both_waiting = true;
            both_deadline = in.now + kLoneEyeGrace;
            if (!reconnecting_hold) {
              reconnecting_hold = true;
              reconnect_started_at = in.now;
              out.log_both_hold = true;
            }
          }
          if (in.now >= both_deadline) {
            out.mode = DualMode::Pattern;
            both_waiting = false;
            reconnecting_hold = false;
          } else {
            out.mode = DualMode::Hold;
          }
        }
      }

      mode = out.mode;
      return out;
    }
  };

}  // namespace platf::linux_vr
