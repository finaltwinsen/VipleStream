// 給雙卡鏡像讀的眼別狀態。runtime 在 xrBeginFrame／xrReleaseSwapchainImage 更新，
// 測試程式與 Vulkan layer 用 mmap 讀（不靠 present 次數的奇偶）。
// 檔案：$XDG_RUNTIME_DIR/viple-vr/eye_state
#pragma once
#include <cstdint>

inline constexpr uint32_t kVipleEyeMagic = 0x45594531u;  // 'EYE1'

// flags
inline constexpr uint32_t kVipleEyeFlagImages = 1u;        // pid 之後的欄位有效
inline constexpr uint32_t kVipleEyeFlagLayerCapture = 2u;  // runtime 不自己擷取（runtime.conf 的 layer_capture = 1），由雙卡 layer 擷取
inline constexpr uint32_t kVipleEyeFlagProj = 4u;          // proj_* 有效：投影層（兩眼的畫面）引用過的 swapchain

inline constexpr uint32_t kVipleEyeMaxImages = 16;

struct VipleEyeState {
  uint32_t magic;
  int32_t active_eye;  // -1 沒有眼在畫、0 左眼、1 右眼
  uint32_t color_swapchains;
  uint32_t flags;       // kVipleEyeFlag*
  uint64_t frame_tick;  // xrBeginFrame 沒被丟棄時單調 +1。layer 用這個對幀，不看 present
  // ── 以下 flags 有 kVipleEyeFlagImages 才有效 ──
  // OpenVR 遊戲經 xrizer 只開一個兩層的顏色 swapchain（第 0 層左眼、第 1 層右眼），active_eye 在這條路上沒有意義。
  // layer 改看「遊戲把哪一張貼圖複製到 swapchain 的哪一層」，所以要知道哪些 VkImage 是 swapchain 的影像。
  uint32_t pid;       // runtime 所在的行程
  uint32_t sc_count;  // sc_image 的有效筆數
  uint64_t sc_image[kVipleEyeMaxImages];  // 顏色 swapchain 的 VkImage（那個行程裡的 handle 值）
  uint32_t sc_width, sc_height;           // 最近建立的顏色 swapchain
  uint32_t sc_layers, sc_format;
  // ── 以下 flags 有 kVipleEyeFlagProj 才有效（加在最後面，舊的讀取端不受影響）──
  // 遊戲還會開別的顏色 swapchain：OpenVR 的 overlay 經 xrizer 變成平面層（quad），每個 overlay 一個（拳擊遊戲一進場景就開了 7 個）。
  // 它們不是眼睛的畫面；layer 分眼與擷取只看投影層引用過的 swapchain。
  // runtime 在 xrEndFrame 第一次看到投影層引用某個顏色 swapchain 時，把它的影像加進這份清單。
  uint32_t proj_count;  // proj_image 的有效筆數
  uint32_t proj_reserved;
  uint64_t proj_image[kVipleEyeMaxImages];
};
