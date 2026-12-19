/**
 * @file src/platform/linux/cuda_device_pick.h
 * @brief §CUDA-CAPTURE-GPU（2026-12-20）：GL→CUDA 編碼裝置要開在哪一張卡。
 *
 * 原本固定開第 0 張 CUDA 裝置。KMS 擷取的 dmabuf 來自「接螢幕的那張卡」，螢幕不在第 0 張時
 * （兩張 NVIDIA 卡、螢幕接第二張）編碼這一側的 EGL 匯不進別張卡的 dmabuf，每一幀都是
 * EGL_BAD_ALLOC，client 完全沒有影像。12-20 在兩張同型號卡的主機上確定性重現：
 * `[VIPLE-CAP-IMPORT] … capture-drm=226:1 encoder-drm=226:2 same-device=no`，
 * 同一個 dmabuf 在擷取那張卡上的 Vulkan 匯入是成功的。
 *
 * 規則：擷取有回報它的 DRM 節點、而且某一個 CUDA 裝置就是那張卡 → 用那一個；其餘情況照舊用第 0 個
 * （擷取沒回報、擷取的卡不是 CUDA 裝置、只有一張卡）。只用標準函式庫，Windows 的單元測試也編得過。
 */
#pragma once

#include <cstdint>
#include <vector>

namespace cuda_pick {
  constexpr std::uint64_t k_none = 0;  ///< 與 platf::flat_mv_hint::k_none 同值：沒有這個節點（DRM 字元裝置的 st_rdev 不會是 0）

  struct cuda_dev_t {
    int index;                 ///< CUDA 裝置編號（cuDeviceGet 的 ordinal）
    std::uint64_t card_rdev;   ///< 這個裝置的 DRM primary node（/dev/dri/cardN）的 rdev；查不到＝k_none
    std::uint64_t render_rdev = k_none;  ///< 同一張卡的 render node（/dev/dri/renderDN）；擷取回報的可能是任一種
  };

  /**
   * @brief 挑 GL→CUDA 編碼裝置的 CUDA 編號。
   * @param capture_rdev 這一場擷取來源的 DRM 節點（k_none＝擷取沒有回報）。
   * @param devs 所有 CUDA 裝置與它們的 DRM 節點。
   * @return 與擷取同一張卡的 CUDA 編號；找不到就是 0（原本的行為）。
   */
  inline int pick_index(std::uint64_t capture_rdev, const std::vector<cuda_dev_t> &devs) {
    if (capture_rdev == k_none) {
      return 0;
    }
    for (const auto &d : devs) {
      if (d.index >= 0 && (d.card_rdev == capture_rdev || d.render_rdev == capture_rdev)) {
        return d.index;
      }
    }
    return 0;
  }
}  // namespace cuda_pick
