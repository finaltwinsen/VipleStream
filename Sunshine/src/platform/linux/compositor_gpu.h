/**
 * @file src/platform/linux/compositor_gpu.h
 * @brief PipeWire 擷取：合成器給的 dmabuf 能不能直接匯入 CUDA。純邏輯，只用標準函式庫。
 *
 * NVIDIA 的 Wayland EGL 在合成器不跑在 NVIDIA 卡上時不接這個顯示，EGL_VENDOR 會是 Mesa；所以看 EGL_VENDOR 就知道
 * 影像在哪張卡，不必看主機裝了哪些卡。原本只要有 Intel 內顯就當成混合系統，桌機沒關內顯、螢幕接在 NVIDIA 上也改走
 * 記憶體緩衝：當時每張多三次整張複製（1440p 約 4.3 ms；2.1.197 起是兩次），也用不到原生 NVENC、10-bit 與 4:4:4。
 *
 * 例外：__NV_PRIME_RENDER_OFFLOAD=1 會讓 NVIDIA 的 EGL 不管合成器在哪都接手，EGL_VENDOR 就不可信。這時主機又有別家的
 * 顯示卡（Intel 或 AMD 內顯），當成影像在那張卡上。
 */
#pragma once

#include <string_view>

namespace compositor_gpu {
  /**
   * @param egl_vendor 合成器顯示的 EGL_VENDOR
   * @param prime_offload __NV_PRIME_RENDER_OFFLOAD 的值，沒設給空字串
   * @param has_other_gpu 主機有沒有 NVIDIA 以外的顯示卡
   */
  inline bool cuda_can_import(std::string_view egl_vendor, std::string_view prime_offload, bool has_other_gpu) {
    if (prime_offload == "1" && has_other_gpu) {
      return false;
    }
    return egl_vendor.find("NVIDIA") != std::string_view::npos;
  }
}  // namespace compositor_gpu
