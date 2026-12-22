/**
 * @file src/vr/vr_render_scale.h
 * @brief VipleStream 2.0 §VR-RSCALE-AUTO（2026-12-02）：每款 VR 遊戲記住一個「建議算圖比例」，依量到的幀時間自動調整。
 *
 * 判斷本身在 vr_render_scale_auto.h（純邏輯、有單元測試）；這裡是黏著層：每 app 的記憶（設定目錄的
 * `vr_render_scale.json`）、session 開始／結束、log（`[VIPLE-VR-RSCALE]`）、把新比例即時送給 driver，以及給
 * client 資訊頁的快照。時鐘：樣本與 poll 一律用 bridge 的 QPC 換算值（platf::qpc_ticks_to_ns），不混用 steady_clock。
 *
 * 執行緒：
 *   - bridge 執行緒：observe_present／observe_submit／poll（只做整數累加與一次決策；不寫檔）。
 *   - 控制執行緒（stream.cpp 的 vr_control_tick）：persist（有變更才寫檔）、snapshot（排入 S→C TLV）。
 *   - 擷取執行緒（§VR-RSCALE-RT，我們自己的 runtime 的場次）：feed_runtime（代替 bridge 執行緒那三個；不等鎖）。
 *   - 編排執行緒：begin_session／end_session／preview_pct。
 */
#pragma once

// standard includes
#include <cstdint>
#include <string>

// local includes
#include "vr_render_scale_auto.h"
#include "vr_render_scale_runtime.h"  // §VR-RSCALE-RT

namespace vr::rscale {

  /// 設定檔 `vr_render_scale_auto`（auto＝預設，依量到的幀時間自動調整；fixed＝固定用 `vr_render_scale_pct`）
  enum class mode_e : uint8_t {
    auto_mode = 0,
    fixed = 1,
  };

  /// 給 log 與 client 資訊頁的原因代碼（只往後加）
  enum reason_e : uint8_t {
    reason_none = 0,        ///< 沒有特別原因（第一次玩這款、比例就是使用者設定的值）
    reason_remembered = 1,  ///< 用上次記住的比例（之前量到撐不住或已經升回來）
    reason_down = 2,        ///< 剛剛量到撐不住，已降一階
    reason_up = 3,          ///< 剛剛有餘裕，已升一階
    reason_at_min = 4,      ///< 已經到 50% 還撐不住
    reason_fixed = 5,       ///< 使用者選固定比例
    reason_clamped = 6,     ///< 記住的值被目前的上限夾住
    reason_revert = 7,      ///< 試升失敗，退回原本的比例
  };

  inline const char *reason_name(uint8_t reason) {
    switch (reason) {
      case reason_remembered:
        return "remembered";
      case reason_down:
        return "down";
      case reason_up:
        return "up";
      case reason_at_min:
        return "at-min";
      case reason_fixed:
        return "fixed";
      case reason_clamped:
        return "clamped";
      case reason_revert:
        return "revert";
      default:
        return "none";
    }
  }

  /// S→C 給 client 資訊頁／提示用的快照
  struct snapshot_t {
    uint16_t applied_pct = 100;  ///< 這一場 driver 回給遊戲的比例（啟動時決定）
    uint16_t next_pct = 100;     ///< 記住給下一次啟動的比例（同一場中途調整時會不同）
    uint16_t base_pct = 100;     ///< 使用者設定的上限（已套用 vr_render_target_max）
    uint8_t mode = 0;            ///< 0＝auto、1＝fixed
    uint8_t reason = 0;          ///< reason_e
    uint64_t seq = 0;            ///< 每次改變遞增；control tick 用它決定要不要重送
    bool active = false;         ///< 有進行中的 VR session
  };

  /// 讀「這款遊戲記住的比例」（不改狀態、不印 log）。auto 關著或沒有紀錄時回 base_pct（已夾住）
  /// tiles.goal > 0＝上限為了注視點拉高了，但要量過才升上去（§VR-TILES-LEARN；起點的規則見 adopt_saved）
  int preview_pct(const std::string &app_key, int base_pct, const tiles_goal_t &tiles = {});

  /// 使用者設定的基準比例（`vr_render_scale_pct` 夾在 50–250，再套 `vr_render_target_max`）；不同入口共用同一套規則
  int base_pct_for(int eye_width);

  /// preview_pct(base_pct_for(eye_width)) 的合併版（nvhttp 在協商注視點分塊時用）
  int preview_pct_for(const std::string &app_key, int eye_width);

  /**
   * @brief session 開始：載入這款遊戲記住的比例、建立控制器，回傳這一場要交給 driver 的比例。
   * @param target_hz 這一場的目標幀率（串流幀率；半速串流時是顯示更新率的一半）
   */
  int begin_session(const std::string &app_key, int base_pct, int target_hz, bool auto_mode);

  /**
   * @brief §VR-RSCALE-RT：我們自己的 runtime 的場次開始。比例在協商時就定了（分塊的尺寸已經照它算好），這裡照抄，不再重查。
   * @param judge false＝這一場的負載和記憶的鍵對不上（一卡一眼退成一張顯示卡重開），只回報比例、不量也不改記憶
   */
  void begin_runtime_session(const std::string &app_key, path_e path, int base_pct, int start_pct, int target_hz, bool auto_mode, bool judge, const tiles_goal_t &tiles = {});

  /// §VR-RSCALE-RT：這一場剩下的時間不再判斷（例：第二張顯示卡停了，兩眼改由一張畫）。記住的值不動
  void pause_runtime_session(const char *why);

  /// §VR-RSCALE-RT，擷取執行緒：交出累計的樣本，必要時做決策。鎖被占用（正在寫檔）就留到下次，不會卡住擷取
  void feed_runtime(int64_t now_ns, sampler_t &sampler);

  /// session 結束：停止判斷（記住的值已經在決策時寫入記憶體；persist 由控制執行緒負責）
  void end_session();

  /// bridge 執行緒：driver 的虛擬 vsync（arg1；1＝準時）
  void observe_present(int64_t now_ns, int64_t missed_slots);

  /// bridge 執行緒：driver 的 SubmitLayer
  void observe_submit(int64_t now_ns);

  /// bridge 執行緒：收窗、決策、印 log、把新比例送給 driver。@return 這一步有沒有做出決策
  bool poll(int64_t now_ns);

  /// 控制執行緒：有變更才把每 app 的記憶寫回 `vr_render_scale.json`
  void persist();

  /// 目前快照（任何執行緒）
  snapshot_t snapshot();

  /// 測試用：忘掉記憶與目前的 session（不寫檔）
  void reset_for_test();

}  // namespace vr::rscale
