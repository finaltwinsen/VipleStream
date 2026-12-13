/**
 * @file src/nvenc/nvenc_inflight_wait.h
 * @brief §REVIEW-1214 U047#4：等一張已送進 NVENC、但 2.1 秒還沒完成的圖。
 *
 * 12-14 第一輪只把等待拉長、逾時不解除對應；原始建議是「等到完成事件或明確的裝置遺失」。
 * 這裡每一步先看裝置是否已遺失（TDR、驅動重設、拔卡）：遺失就不必再等（硬體不會再寫這張圖），
 * 也代表之後解除對應／拆 session 不會跟還在跑的編碼搶資源。沒遺失時仍維持有上限的等待，
 * 不讓編碼執行緒或關機永遠卡住——真的逾時才保留對應、交給 destroy_encoder。
 * 純邏輯、不碰 NVENC／D3D，tests/unit/test_nvenc_inflight_wait.cpp 直接測。
 */
#pragma once

#include <cstdint>

namespace nvenc {

  enum class inflight_wait_result {
    done,         ///< 完成事件到了
    device_lost,  ///< 裝置已遺失，不必再等
    timeout,      ///< 等滿上限仍沒完成，裝置看起來還在
  };

  /**
   * @param wait        `bool(uint32_t ms)`：等完成事件，到了回 true
   * @param device_lost `bool()`：裝置已遺失回 true
   * @param on_step     `void(uint32_t step)`：每一步開始前呼叫（記 log 用）
   * @param step_ms     每一步等多久
   * @param max_steps   最多幾步
   */
  template<class Wait, class Lost, class OnStep>
  inflight_wait_result wait_inflight(Wait &&wait, Lost &&device_lost, OnStep &&on_step, uint32_t step_ms, uint32_t max_steps) {
    for (uint32_t step = 0; step < max_steps; ++step) {
      if (device_lost()) {
        return inflight_wait_result::device_lost;
      }
      on_step(step);
      if (wait(step_ms)) {
        return inflight_wait_result::done;
      }
    }
    // 最後一步等完再看一次：期間剛好遺失時回報遺失，讓呼叫端可以安全收尾
    return device_lost() ? inflight_wait_result::device_lost : inflight_wait_result::timeout;
  }

}  // namespace nvenc
