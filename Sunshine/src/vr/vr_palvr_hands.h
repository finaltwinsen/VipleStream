/**
 * @file src/vr/vr_palvr_hands.h
 * @brief §PALVR-HANDS P0：直接提交場次的手把盤點 log。純函式在 `vr_palvr_hands_core.h`。
 */
#pragma once

#include <chrono>
#include <mutex>
#include <string>

#include "src/logging.h"
#include "vr_palvr_hands_core.h"

namespace vr::palvr_hands {

  /**
   * @brief 直接提交場次的每一筆最新追蹤樣本呼叫一次。
   *        盤點失敗（例如記憶體不足）吞掉，不能把追蹤執行緒帶走。
   */
  inline void log_tracking(const VIPLE_VR_TRACKING &sample) noexcept {
    try {
      const hands_snapshot_t snap = make_snapshot(sample);
      const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      struct gate_t {
        std::mutex mu;
        emit_state_t st;
      };
      static gate_t gate;
      std::string line;
      bool emit = false;
      {
        std::lock_guard<std::mutex> lock(gate.mu);
        const emit_decision_t d = consider_emit(gate.st, snap, now_ms);
        if (d.emit) {
          line = format_hands_line(snap);
        }
        gate.st = d.next;
        emit = d.emit;
      }
      if (emit) {
        BOOST_LOG(info) << line;
      }
    } catch (...) {
      // 盤點只是 log。配置失敗或格式化丟出例外時不能把追蹤那條執行緒帶走。
    }
  }

}  // namespace vr::palvr_hands
