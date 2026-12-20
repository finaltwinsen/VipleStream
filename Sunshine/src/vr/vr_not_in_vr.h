/**
 * @file src/vr/vr_not_in_vr.h
 * @brief §VR-GAME-NOT-IN-VR：判斷 SteamVR 啟動的遊戲視窗是否開在主機桌面上卻一直沒進 VR。
 *
 * 純邏輯標頭（只用標準函式庫）：輸入目前單調時鐘毫秒、這款遊戲是不是還沒當上 SteamVR 的場景程式、目前可見遊戲視窗 pid，
 * 回傳這一次是否該提示頭盔。同一遊戲 pid 連續存在滿 90 秒首次通知，之後仍沒進 VR 每 60 秒再通知，
 * 整場最多 3 次；這款遊戲一旦當上場景程式（進過 VR）就歸零並整場停用（中途切回桌面不再提示）。
 */
#pragma once

#include <cstdint>

namespace vr::not_in_vr {
  /// 視窗出現到第一次提示。先顯示平面標題畫面、之後才進 VR 的遊戲要等得過去：PixARK 視窗出現後約 55～58 秒才進 VR
  ///（10 場實測，另有一場 109 秒），原本的 45 秒每場都會誤報。真的卡在桌面的場次（HITMAN、Assetto Corsa、CarX、GRIP）
  /// 視窗多半開了 2～5 分鐘，90 秒仍提示得到
  constexpr int64_t k_first_delay_ms = 90000;
  constexpr int64_t k_repeat_interval_ms = 60000;
  constexpr uint32_t k_max_notices = 3;

  struct result_t {
    bool notify = false;
    uint32_t count = 0;  ///< 第幾次通知（1..k_max_notices），notify == true 時有效
    int64_t open_s = 0;  ///< 此遊戲 pid 已連續存在幾秒，notify == true 時有效
  };

  /// SteamVR 目前的場景程式是誰。只有 ours 才算「這款遊戲進了 VR」
  enum class scene_e : uint8_t {
    none,  ///< 沒有場景程式
    ours,  ///< 這一場啟動的那款遊戲
    steamvr,  ///< SteamVR 自己的程式（SteamVR Home、房間設定）：遊戲還沒進 VR，跟沒有場景程式一樣看待
    other,  ///< 認不出來的（同一款的上一次執行還在關、SteamVR 重啟後留著的舊 pid…）：不計時、也不停用
  };

  /// 場景程式認不出來時，每幾拍再認一次（那一拍讀不到行程路徑、同一款的上一次執行剛關完）
  constexpr uint32_t k_scene_recheck_ticks = 10;

  /**
   * 記住場景程式的分類，免得每拍都列舉行程：pid 變了才問一次 classify（傳入 pid，回 ours／steamvr／other）；
   * 結果是 other 時每 k_scene_recheck_ticks 拍再問一次。pid 回到 0 就忘掉，同一個 pid 再出現會重問。
   */
  class scene_gate_t {
  public:
    template<class F>
    scene_e update(uint32_t scene_pid, F &&classify) {
      if (scene_pid == 0) {
        pid_ = 0;
        ticks_ = 0;
        kind_ = scene_e::none;
        return kind_;
      }
      if (scene_pid != pid_ || (kind_ == scene_e::other && ++ticks_ >= k_scene_recheck_ticks)) {
        pid_ = scene_pid;
        ticks_ = 0;
        kind_ = classify(scene_pid);
      }
      return kind_;
    }

    scene_e kind() const {
      return kind_;
    }

  private:
    uint32_t pid_ = 0;
    uint32_t ticks_ = 0;
    scene_e kind_ = scene_e::none;
  };

  class tracker_t {
  public:
    /// @param not_in_vr_yet 這款遊戲還不是場景程式（scene_e 不是 ours）
    /// @param game_pid 這款遊戲目前看得見的視窗屬於哪個行程（沒有視窗、或場景程式認不出來（scene_e::other）時給 0）
    result_t tick(int64_t now_ms, bool not_in_vr_yet, uint32_t game_pid) {
      if (!not_in_vr_yet) {
        // 進過 VR 的遊戲之後即使暫時切回桌面也不該再提示
        ever_in_vr_ = true;
        tracked_pid_ = 0;
        since_ms_ = 0;
        last_notify_ms_ = 0;
        notices_sent_ = 0;
        pid_notified_ = false;
        return {};
      }
      if (ever_in_vr_) {
        return {};
      }
      if (game_pid == 0) {
        // 視窗消失時重新計時，但保留整場已送出的次數上限
        tracked_pid_ = 0;
        since_ms_ = 0;
        pid_notified_ = false;
        return {};
      }
      if (game_pid != tracked_pid_) {
        // 啟動器換成遊戲本體時重新計時，避免啟動器存活時間算在本體上
        tracked_pid_ = game_pid;
        since_ms_ = now_ms;
        pid_notified_ = false;
        return {};
      }
      if (notices_sent_ >= k_max_notices) {
        return {};
      }
      if (!pid_notified_) {
        if (now_ms - since_ms_ >= k_first_delay_ms) {
          ++notices_sent_;
          pid_notified_ = true;
          last_notify_ms_ = now_ms;
          return {true, notices_sent_, (now_ms - since_ms_) / 1000};
        }
        return {};
      }
      if (now_ms - last_notify_ms_ >= k_repeat_interval_ms) {
        ++notices_sent_;
        last_notify_ms_ = now_ms;
        return {true, notices_sent_, (now_ms - since_ms_) / 1000};
      }
      return {};
    }

    bool ever_in_vr() const {
      return ever_in_vr_;
    }

    uint32_t notices_sent() const {
      return notices_sent_;
    }

    uint32_t tracked_pid() const {
      return tracked_pid_;
    }

  private:
    bool ever_in_vr_ = false;
    uint32_t tracked_pid_ = 0;
    int64_t since_ms_ = 0;
    int64_t last_notify_ms_ = 0;
    uint32_t notices_sent_ = 0;
    bool pid_notified_ = false;
  };
}  // namespace vr::not_in_vr
