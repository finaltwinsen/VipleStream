/**
 * @file src/platform/windows/gpu_state.h
 * @brief VipleStream 2.0 §VR-GPU-STATE（2026-12-24）：VR 擷取因反覆停頓把 GPU 優先權降成 HIGH 的那一刻，
 *        記錄主機開機多久、開機以來顯示驅動在系統事件記錄留下的錯誤。純判斷與格式化放這裡（只用標準函式庫，
 *        單元測試在 tests/unit/test_vr_gpu_state.cpp）；實際查事件記錄在 gpu_state.cpp（只有 Windows 編）。
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <format>
#include <functional>
#include <string>

namespace platf::gpu_state {

  /// 一次查詢最多看幾筆事件、最多花多少時間（gpu_state.cpp 的迴圈遵守）
  inline constexpr uint32_t k_max_events = 200;
  inline constexpr int64_t k_query_budget_ms = 2000;

  /// 最後一筆驅動錯誤在這麼久以內才建議重新啟動主機；超過一天的老事件可能和這場停頓無關
  inline constexpr int64_t k_reboot_hint_max_age_min = 24 * 60;

  /// 一次系統事件查詢的結果
  struct host_state_t {
    bool query_ok = false;  ///< false＝wevtapi 載不到、EvtQuery 失敗或查詢中途出錯；不建議重開機
    double uptime_hours = 0.0;  ///< 開機多久（小時）
    uint32_t events = 0;  ///< 開機以來 nvlddmkm 或 Display 4101 的筆數（最多看 k_max_events 筆）
    bool has_last = false;  ///< 有查到事件
    double last_age_min = 0.0;  ///< 最後一筆距今幾分鐘
    std::array<uint32_t, 3> ids {};  ///< 出現次數最多的前三種 EventID（沒用到的是 0）
    uint8_t id_count = 0;  ///< ids 裡實際有幾種
  };

  /**
   * @brief 要不要建議使用者重新啟動主機。
   *        查詢成功、開機以來有驅動錯誤、而且最後一筆在 k_reboot_hint_max_age_min 內才建議。
   */
  inline bool suggest_reboot(const host_state_t &state) {
    return state.query_ok && state.events > 0 && state.has_last && state.last_age_min >= 0.0 &&
           state.last_age_min <= static_cast<double>(k_reboot_hint_max_age_min);
  }

  /// log 那一行：[VIPLE-VR-GPU-STATE] uptime=<小時> nvlddmkm=<筆> last=<分鐘前> ids=<前三種 ID>[ query-failed]
  inline std::string format_line(const host_state_t &state) {
    const double uptime = state.uptime_hours < 0.0 ? 0.0 : state.uptime_hours;
    std::string out = std::format("[VIPLE-VR-GPU-STATE] uptime={:.1f} nvlddmkm={} last=", uptime, state.events);
    if (state.has_last) {
      out += std::format("{:.1f}", state.last_age_min < 0.0 ? 0.0 : state.last_age_min);
    } else {
      out += "none";
    }
    out += " ids=";
    if (state.id_count == 0) {
      out += "none";
    } else {
      const uint8_t n = state.id_count > 3 ? 3 : state.id_count;
      for (uint8_t i = 0; i < n; ++i) {
        if (i != 0) {
          out += ',';
        }
        out += std::to_string(state.ids[i]);
      }
    }
    if (!state.query_ok) {
      out += " query-failed";
    }
    return out;
  }

  /// 在背景執行緒查一次，完成後在該執行緒呼叫 done。立刻返回，不阻塞擷取或編碼執行緒。
  void query_async(std::function<void(host_state_t)> done);

}  // namespace platf::gpu_state
