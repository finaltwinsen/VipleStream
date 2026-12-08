// §LINUX-VR runtime（遊戲行程）↔ 接收端（viplestream-server 或測試用的 viple_vr_recv）之間的擷取通道。
//
// 傳輸：AF_UNIX SOCK_SEQPACKET，路徑 $XDG_RUNTIME_DIR/viple-vr/capture.sock；接收端 listen，runtime connect。
// 影像不走 socket：runtime 在遊戲的 VkDevice 上建 kSlots 張可匯出的影像（OPAQUE_FD），連線時用 SCM_RIGHTS 把 FD 交給接收端，
// 接收端用 CUDA 匯入同一塊顯示記憶體（同一張卡，像素不離開 GPU）。
//
// 流程：
//   runtime → InitMsg ＋ kSlots 個記憶體 FD
//   每幀：runtime 把左右眼複製進某個空的 slot，等 GPU 複製完成（fence）後送 FrameMsg
//   接收端讀完那個 slot（轉成 NV12 之後）回 AckMsg，runtime 才會再寫那個 slot
//   三個 slot 都還沒被讀完時 runtime 丟掉這一幀（不卡遊戲）
//
// §VR-XR-PORT（2026-12-08）：這份只有線上格式，只用 C++ 標準標頭，Linux 與 Windows 共用、版面完全相同（下方 static_assert）。
// 上面講的 socket／SCM_RIGHTS／OPAQUE_FD 是 Linux 的傳輸；Windows 是 named pipe（名稱 viplestream-vr-<工作階段>-cap）
// ＋OPAQUE_WIN32 的 NT handle（HandleFrame 的 Pull 模式，server 自己 DuplicateHandle；runtime 在擷取環存在期間一直開著）。
// 兩個傳輸都在 viple_xr_capture_link.h。記憶體 handle 一律在訊息外帶，訊息本體裡沒有 handle 值。
#pragma once
#include <cstddef>
#include <cstdint>

namespace viple_xr {

  constexpr uint32_t kProtoMagic = 0x56585231;  // 'VXR1'
  constexpr int kSlots = 3;

  inline const char *kSocketDir = "viple-vr";
  inline const char *kSocketName = "capture.sock";

  struct InitMsg {
    uint32_t magic;
    uint32_t epoch;      // 擷取環每重建一次 +1
    uint32_t width;      // 整張（左右並排）的寬
    uint32_t height;
    uint32_t eye_width;  // 左眼佔的寬；右眼從這裡開始
    uint32_t vk_format;  // VK_FORMAT_R8G8B8A8_UNORM(37) 或 VK_FORMAT_B8G8R8A8_UNORM(44)；內容是 sRGB 編碼過的值
    uint32_t pid;
    uint32_t reserved;
    uint64_t alloc_size[kSlots];
    uint8_t device_uuid[16];  // VkPhysicalDeviceIDProperties::deviceUUID，用來對上 CUDA 裝置
  };

  struct FrameMsg {
    uint64_t tick;             // runtime 的幀序號（xrEndFrame 次數）
    uint32_t epoch;
    uint32_t slot;
    int64_t t_submit_ns;       // 送出複製指令的時刻（CLOCK_MONOTONIC）
    int64_t t_ready_ns;        // 複製完成（fence）的時刻
    int64_t display_time_ns;   // 遊戲在 xrEndFrame 給的 displayTime
  };

  struct AckMsg {
    uint32_t epoch;
    uint32_t slot;
  };

  // 跟 server 端（src/platform/linux/vr_linux_capture.h）的檢查一致：兩個平台、兩個編譯器都必須是這個版面
  static_assert(sizeof(InitMsg) == 72 && offsetof(InitMsg, alloc_size) == 32 && offsetof(InitMsg, device_uuid) == 56, "InitMsg 版面不可變");
  static_assert(sizeof(FrameMsg) == 40 && sizeof(AckMsg) == 8, "FrameMsg／AckMsg 版面不可變");

}  // namespace viple_xr
