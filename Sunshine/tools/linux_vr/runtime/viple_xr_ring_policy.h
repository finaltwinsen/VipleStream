// §VR-XR-RING（2026-12-12）：runtime 單卡路徑的擷取環尺寸政策，跟雙卡 layer 2.0.569 相同。
//
// 以前每次 imageRect 改變就重建擷取環（重建期間兩眼斷開、client 會看到短暫黑畫面），動態解析度的遊戲
// 會讓它無上限地重建。現在：
//   - 新尺寸／格式要連續 kMpRingStableFrames（30）幀不變才重建；
//   - 前 kMpRingImmediateRebuilds（2）次重建立即，之後每 kMpRingRebuildCooldownNs（10 秒）最多一次；
//   - 其餘時間把這一幀縮放（線性濾波 blit）進現有的環。
// 決策本身沿用 layer 的 mp_ring_action()（dualgpu/viple_layer_ring_policy.h），這支只負責計數與時間戳，
// 不碰 Vulkan，離線測試直接打（temp 的 test_ring_policy.cpp）。
#pragma once

#include <cstdint>

#include "../dualgpu/viple_layer_ring_policy.h"

namespace viple_xr {

  struct ring_policy_t {
    uint32_t pend_w = 0;          ///< 正在等穩定的尺寸
    uint32_t pend_h = 0;
    uint32_t pend_fmt = 0;        ///< VkFormat 數值（0＝VK_FORMAT_UNDEFINED）
    uint32_t pend_stable = 0;     ///< 新尺寸已連續幾幀
    uint32_t rebuilds = 0;        ///< 已重建次數（不含第一次建環）
    int64_t last_rebuild_ns = 0;  ///< 上次重建（或建環）的時刻

    /// 每幀呼叫一次。回傳這一幀要複製、縮放、重建或略過。ring_w／ring_h 為 0 表示還沒有環。
    MpRingAction decide(uint32_t ring_w, uint32_t ring_h, uint32_t ring_fmt, uint32_t want_w, uint32_t want_h, uint32_t want_fmt, int64_t now_ns,
                        bool blit_ok) {
      if (want_w == 0 || want_h == 0) {
        return MpRingAction::Skip;
      }
      if (ring_w == 0 || ring_h == 0) {
        return MpRingAction::Rebuild;  // 第一次建環：立即（不佔重建次數）
      }
      if (ring_w == want_w && ring_h == want_h && ring_fmt == want_fmt) {
        reset_pending();
        return MpRingAction::Copy;
      }
      if (pend_w == want_w && pend_h == want_h && pend_fmt == want_fmt) {
        if (pend_stable < UINT32_MAX) {
          pend_stable++;
        }
      } else {
        pend_w = want_w;
        pend_h = want_h;
        pend_fmt = want_fmt;
        pend_stable = 1;
      }
      const uint64_t since = last_rebuild_ns != 0 && now_ns >= last_rebuild_ns ? static_cast<uint64_t>(now_ns - last_rebuild_ns) : 0;
      return mp_ring_action(ring_w, ring_h, ring_fmt, want_w, want_h, want_fmt, pend_stable, rebuilds, since, blit_ok);
    }

    /// 建好新環（重建成功）之後呼叫
    void note_rebuilt(int64_t now_ns) {
      rebuilds++;
      last_rebuild_ns = now_ns;
      reset_pending();
    }

    /// 第一次建環之後呼叫：清掉待定尺寸，但不算一次重建
    void note_created(int64_t now_ns) {
      last_rebuild_ns = now_ns;
      reset_pending();
    }

    void reset_pending() {
      pend_w = pend_h = pend_fmt = 0;
      pend_stable = 0;
    }
  };

}  // namespace viple_xr
