/**
 * @file src/vr/vr_rate_guard.h
 * @brief §VR-RATE-AUTO：重啟遊戲／等待畫面／無擷取來源期間擋下自動降半速，以及相容性退回重啟完成後回全速的純邏輯。
 *
 * 獨立成 header-only、只依賴標準函式庫與 VipleVr.h，方便伺服器端與離線測試直接引入驗證。
 */
#pragma once

// standard includes
#include <cstdint>

// lib includes
#if defined(VIPLE_VR_RATE_REASON_AUTO_DOWN)
  // 呼叫端已透過其他 include 路徑引入 VipleVr.h
#else
  #include <moonlight-common-c/src/VipleVr.h>
#endif

namespace vr::rate_guard {

  /// 擷取端目前對外的畫面狀態（由各 display 實作發布至 video::vr_capture_state）
  enum class capture_state_e : uint8_t {
    unknown = 0,  ///< 未知／未啟動（例如 SteamVR 路徑或非 VR 場次）
    live,         ///< 正在接收遊戲畫面
    hold,         ///< 擷取暫時斷開，沿用最後一張畫面
    pattern,      ///< 沒有遊戲來源，送等待畫面（純黑／測試圖樣）
    no_source,    ///< 沒有任何擷取來源連線
  };

  /// 判斷是否該忽略自動降半速要求的當下狀態
  struct auto_down_ctx_t {
    bool pcvr = false;
    bool bench = false;
    bool orch_active = true;
    bool relaunching = false;
    capture_state_e capture = capture_state_e::unknown;
  };

  /**
   * @brief 主機端是否該忽略這筆自動降半速要求。
   * @return 應該忽略時回傳固定英文原因字串（寫入 log）；允許套用時回傳 nullptr。
   * @details 只攔自動降半速（AUTO_DOWN 且 div > 1）；手動半速（MANUAL）與升回（div == 1／AUTO_UP）一律放行。
   */
  inline const char *ignore_auto_down_reason(uint8_t reason, int div, const auto_down_ctx_t &ctx) {
    if (div <= 1 || reason != VIPLE_VR_RATE_REASON_AUTO_DOWN) {
      return nullptr;
    }
    if (!ctx.pcvr || ctx.bench) {
      return nullptr;
    }
    if (ctx.relaunching) {
      return "compat-relaunch";
    }
    if (!ctx.orch_active) {
      return "orchestrator-not-active";
    }
    switch (ctx.capture) {
      case capture_state_e::pattern:
        return "waiting-pattern";
      case capture_state_e::hold:
        return "capture-hold";
      case capture_state_e::no_source:
        return "no-capture-source";
      default:
        return nullptr;
    }
  }

  /**
   * @brief 相容性退回重啟完成、新擷取連上之後，是否該把分頻重設回全速。
   * @details 單顯卡與雙顯卡負載完全不同，先前自動降下的半速不應沿用；使用者手動選的半速不可改掉。
   */
  inline bool should_reset_after_relaunch(int current_div, uint8_t applied_reason) {
    return current_div > 1 && applied_reason == VIPLE_VR_RATE_REASON_AUTO_DOWN;
  }

}  // namespace vr::rate_guard
