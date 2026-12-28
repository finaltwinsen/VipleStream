/**
 * @file rtc_audio.h
 * @brief 相容頁沒有 H.264 WebRTC 時，只留 DataChannel 送聲音的協商與路線（純邏輯）。
 */
#pragma once

namespace gw {
  /// answer 的明確欄位 audioOnly；舊頁面不帶，舊閘道也不認得。影像有談成時仍走原本的影像直連。
  inline bool rtc_answer_audio_only(bool audio_only_flag, bool video_accepted) {
    return audio_only_flag && !video_accepted;
  }

  inline bool rtc_answer_accepted(bool audio_only_flag, bool video_accepted) {
    return video_accepted || audio_only_flag;
  }

  enum class audio_route_e {
    ws,          ///< 只走 WebSocket 的聲音
    ws_and_dc,   ///< 切換期：兩邊都送，頁面照序號去重
    dc,          ///< 頁面證實 DataChannel 收得到聲音：只送 DataChannel
  };

  /// 只有 DataChannel 的 WebRTC 連線：影像一直留在 WebSocket，聲音依證實與否切換。
  class audio_only_route_t {
  public:
    void begin() {
      active_ = true;
      route_ = audio_route_e::ws_and_dc;
    }

    void stop() {
      active_ = false;
      route_ = audio_route_e::ws;
    }

    /// 頁面一陣子沒收到聲音：兩邊都送，等它再證實一次。
    void recheck() {
      if (active_ && route_ == audio_route_e::dc) {
        route_ = audio_route_e::ws_and_dc;
      }
    }

    /// 頁面說通道開了而且真的收到聲音；退回後不可以自己再切回來。
    bool confirm_dc() {
      if (!active_ || route_ != audio_route_e::ws_and_dc) {
        return false;
      }
      route_ = audio_route_e::dc;
      return true;
    }

    /// 通道斷掉或太久沒收到聲音：要求改回 WebSocket，這一條連線不再切回 DataChannel。
    bool fallback_ws() {
      if (!active_ || route_ == audio_route_e::ws) {
        return false;
      }
      active_ = false;
      route_ = audio_route_e::ws;
      return true;
    }

    bool active() const {
      return active_;
    }

    bool ws() const {
      return !active_ || route_ != audio_route_e::dc;
    }

    bool dc() const {
      return active_ && route_ != audio_route_e::ws;
    }

    audio_route_e route() const {
      return route_;
    }

  private:
    bool active_ {};
    audio_route_e route_ {audio_route_e::ws};
  };
}  // namespace gw
