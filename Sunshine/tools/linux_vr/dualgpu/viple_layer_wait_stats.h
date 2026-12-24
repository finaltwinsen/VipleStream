// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-BREC-WAIT：每幀把第二張卡錄製佇列的等待時間加總，場次結束時印出平均每幀等待毫秒與超過 0.1 ms 的幀比例。
// 純邏輯（只用標準標頭、不碰 Vulkan／執行緒／網路），單元測試直接 include；呼叫端負責序列化 add／end_frame（Bq 跟既有 drain_ns／sub_ns 用同一個呼叫執行緒，不新增鎖）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace viple_dual_wait {

  /// 「超過」的門檻：0.1 ms（100 µs）。剛好等於 100000 ns 不算超過。
  inline constexpr uint64_t kOverWaitNs = 100000;

  struct Summary {
    uint64_t frames = 0;        ///< 已結算的幀數
    uint64_t over_frames = 0;   ///< 該幀等待總和超過 kOverWaitNs 的幀數
    uint64_t total_ns = 0;      ///< 所有等待時間總和（ns）
    double avg_ms = 0.0;        ///< 平均每幀等待毫秒
    double over_pct = 0.0;      ///< 超過門檻的幀百分比（0～100）
  };

  /// 幀界：每呼叫一次 end_frame 把自上次界線以來的等待結算成畫面；add 只做加法，不加鎖、不配置記憶體。
  class FrameWaits {
   public:
    void add(uint64_t ns) {
      cur_ns_ += ns;
      total_ns_ += ns;
    }
    void end_frame() {
      ++frames_;
      if (cur_ns_ > kOverWaitNs) ++over_frames_;
      cur_ns_ = 0;
    }
    Summary summary() const {
      Summary s;
      s.frames = frames_;
      s.over_frames = over_frames_;
      s.total_ns = total_ns_;
      if (frames_ != 0) {
        s.avg_ms = static_cast<double>(total_ns_) / static_cast<double>(frames_) / 1e6;
        s.over_pct = 100.0 * static_cast<double>(over_frames_) / static_cast<double>(frames_);
      }
      return s;
    }

   private:
    uint64_t cur_ns_ = 0;       ///< 這一幀目前累積的等待（ns）
    uint64_t total_ns_ = 0;     ///< 整場累積（ns）
    uint64_t frames_ = 0;       ///< 已結算幀數
    uint64_t over_frames_ = 0;  ///< 超過門檻的幀數
  };

  /// 場次結束 `brec` 行尾附加的兩個欄位；不加在既有欄位中間，保持既有順序。
  inline int format_tail(char *buf, std::size_t n, const FrameWaits &w) {
    const Summary s = w.summary();
    return std::snprintf(buf, n, " avg_frame_wait_ms=%.3f over_100us_pct=%.1f", s.avg_ms, s.over_pct);
  }

}  // namespace viple_dual_wait
