// SPDX-License-Identifier: GPL-3.0-only
// 雙卡 layer 擷取環尺寸／格式決策（純函式，可供單元測試獨立引入）
#pragma once

#include <cstdint>

enum class MpRingAction : uint8_t {
  Copy = 0,
  BlitScale = 1,
  Rebuild = 2,
  Skip = 3,
};

inline constexpr uint32_t kMpRingStableFrames = 30u;
inline constexpr uint32_t kMpRingImmediateRebuilds = 2u;
inline constexpr uint64_t kMpRingRebuildCooldownNs = 10000000000ull;

inline constexpr uint32_t kVkFormatUndefined = 0u;
inline constexpr uint32_t kVkFormatR8G8B8A8Unorm = 37u;
inline constexpr uint32_t kVkFormatR8G8B8A8Srgb = 43u;
inline constexpr uint32_t kVkFormatB8G8R8A8Unorm = 44u;
inline constexpr uint32_t kVkFormatB8G8R8A8Srgb = 50u;

/**
 * @brief 決定 BlitScale 時需不需要 sRGB 暫存圖，以及暫存圖的 VkFormat。
 *
 * 來源為 8 位元 sRGB（B8G8R8A8_SRGB／R8G8B8A8_SRGB）且擷取環為 8 位元 UNORM 時，
 * 必須先 blit 進通道順序與擷取環一致的 sRGB 暫存圖（讓硬體重新編碼回 sRGB），再用 vkCmdCopyImage
 * 逐位元複製進擷取環，避免直接 blit 到 UNORM 造成畫面偏暗。不需要時回傳 VK_FORMAT_UNDEFINED（0）。
 */
inline constexpr uint32_t mp_scale_tmp_format(uint32_t src_fmt, uint32_t ring_fmt) {
  const bool src_srgb = (src_fmt == kVkFormatR8G8B8A8Srgb) || (src_fmt == kVkFormatB8G8R8A8Srgb);
  if (!src_srgb) {
    return kVkFormatUndefined;
  }
  if (ring_fmt == kVkFormatB8G8R8A8Unorm) {
    return kVkFormatB8G8R8A8Srgb;
  }
  if (ring_fmt == kVkFormatR8G8B8A8Unorm) {
    return kVkFormatR8G8B8A8Srgb;
  }
  return kVkFormatUndefined;
}

/**
 * @brief 決定目前這幀要如何處理雙卡擷取環。
 *
 * @param ring_w 現有擷取環寬度（0 表示尚未建環）
 * @param ring_h 現有擷取環高度（0 表示尚未建環）
 * @param ring_fmt 現有擷取環格式（VkFormat 數值）
 * @param rect_w 本幀來源矩形寬度
 * @param rect_h 本幀來源矩形高度
 * @param fmt 本幀希望使用的擷取環格式（VkFormat 數值）
 * @param stable_frames 新尺寸／格式已連續維持幾幀
 * @param rebuilds_done 目前已重建次數
 * @param ns_since_last_rebuild 距離上次重建經過的奈秒數
 * @param blit_ok 來源與擷取環在對應顯示卡上是否都支援 blit
 */
inline MpRingAction mp_ring_action(uint32_t ring_w, uint32_t ring_h, uint32_t ring_fmt,
                                   uint32_t rect_w, uint32_t rect_h, uint32_t fmt,
                                   uint32_t stable_frames, uint32_t rebuilds_done,
                                   uint64_t ns_since_last_rebuild, bool blit_ok) {
  if (rect_w == 0 || rect_h == 0) {
    return MpRingAction::Skip;
  }
  if (ring_w == 0 || ring_h == 0) {
    return MpRingAction::Rebuild;
  }
  if (ring_w == rect_w && ring_h == rect_h && ring_fmt == fmt) {
    return MpRingAction::Copy;
  }
  const bool rate_ok = (rebuilds_done < kMpRingImmediateRebuilds) ||
                       (ns_since_last_rebuild >= kMpRingRebuildCooldownNs);
  if (stable_frames >= kMpRingStableFrames && rate_ok) {
    return MpRingAction::Rebuild;
  }
  return blit_ok ? MpRingAction::BlitScale : MpRingAction::Skip;
}

/**
 * @brief 測試鉤子 VIPLE_TEST_RECT_JITTER：回傳每 7 幀在 100、94、88 之間輪替的縮放百分比。
 */
inline constexpr int mp_rect_jitter_pct(uint64_t frame) {
  constexpr int kPcts[3] = {100, 94, 88};
  return kPcts[(frame / 7u) % 3u];
}

/**
 * @brief 依指定百分比從左上角縮放矩形寬高，對齊偶數且最小為 2（原始值 < 2 時保留原值）。
 */
inline void mp_apply_rect_jitter(int32_t &w, int32_t &h, int pct) {
  if (pct == 100 || w <= 0 || h <= 0) {
    return;
  }
  int32_t nw = static_cast<int32_t>((static_cast<int64_t>(w) * pct / 100) & ~1);
  int32_t nh = static_cast<int32_t>((static_cast<int64_t>(h) * pct / 100) & ~1);
  if (nw < 2) {
    nw = w >= 2 ? 2 : w;
  }
  if (nh < 2) {
    nh = h >= 2 ? 2 : h;
  }
  w = nw;
  h = nh;
}
