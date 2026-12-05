// 給雙卡鏡像讀的眼別狀態。runtime 在 xrBeginFrame／xrReleaseSwapchainImage 更新，
// 測試程式與 Vulkan layer 用 mmap 讀（不靠 present 次數的奇偶）。
// 檔案：$XDG_RUNTIME_DIR/viple-vr/eye_state
#pragma once
#include <cstdint>

inline constexpr uint32_t kVipleEyeMagic = 0x45594531u;  // 'EYE1'

struct VipleEyeState {
  uint32_t magic;
  int32_t active_eye;  // -1 沒有眼在畫、0 左眼、1 右眼
  uint32_t color_swapchains;
  uint32_t flags;       // 目前寫 0
  uint64_t frame_tick;  // xrBeginFrame 沒被丟棄時單調 +1。layer 用這個對幀，不看 present
};
