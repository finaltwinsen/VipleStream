// §REVIEW-1214 U065#2b（2026-12-14）：runtime 擷取環 slot 的狀態轉移（不碰 Vulkan，tests/linux_vr 直接打）。
//
// 背景：12-14 已讓「等複製 fence 逾時」不再把 slot 放回去（U065#2），但重新連上接收端時仍把每個 slot
// 都清成 FREE——包括還在 GPU 上寫的 COPYING。下一個 xrEndFrame 就可能挑到它，對 pending 的 command buffer
// vkResetCommandBuffer／vkResetFences（規範禁止），又和還在跑的複製寫同一張環影像（資料錯亂或 device lost）。
//
// 規則：
//   - 重新連上：只把 SENT（舊接收端的 ack 永遠不會來了）放回 FREE；COPYING 留給背景執行緒在 fence 確認
//     完成後才放（等複製失敗而永久停用的 slot 也維持 COPYING，不會被重連救回）。
//   - 背景執行緒等完 fence：逾時→放回佇列再等；錯誤→停用；完成但連線已換（或環已重建、還沒送 InitMsg）
//     →只放回 FREE 不送，避免把舊連線的幀、或 InitMsg 之前的幀送給新的接收端。
#pragma once

#include <cstdint>

namespace viple_xr {

  enum SlotState { FREE, COPYING, SENT };

  /// 重新連上接收端時呼叫（持有鎖）。
  inline void slots_on_reconnect(SlotState *states, int n) {
    for (int i = 0; i < n; i++) {
      if (states[i] == SENT) {
        states[i] = FREE;
      }
    }
  }

  enum class FenceWait { Signaled, Timeout, Error };

  enum class CopyDone {
    Retry,    ///< 還沒完成：放回佇列前端，slot 維持 COPYING
    Disable,  ///< 等 fence 失敗（裝置遺失等）：slot 維持 COPYING、不再使用
    Release,  ///< 已完成但這一幀不送：slot 放回 FREE
    Send,     ///< 已完成：送 FrameMsg 給目前的接收端
  };

  /// 背景執行緒等完一個 slot 的 fence 後怎麼處置。
  /// link_valid：目前有連線；ring_sent：目前連線已送過 InitMsg；
  /// same_epoch／same_conn：這一幀提交時的環世代、連線世代與現在相同。
  inline CopyDone copy_done_action(FenceWait w, bool link_valid, bool ring_sent, bool same_epoch, bool same_conn) {
    if (w == FenceWait::Timeout) {
      return CopyDone::Retry;
    }
    if (w == FenceWait::Error) {
      return CopyDone::Disable;
    }
    if (!link_valid || !ring_sent || !same_epoch || !same_conn) {
      return CopyDone::Release;
    }
    return CopyDone::Send;
  }

}  // namespace viple_xr
