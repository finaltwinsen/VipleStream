// SPDX-License-Identifier: GPL-3.0-only
// 雙卡就地擷取：每張卡自己的 3-slot 環，一則訊息帶兩眼的記憶體 FD。
// socket：$XDG_RUNTIME_DIR/viple-vr/capture-dual.sock
// FD 順序：eye0 slot0..2、eye1 slot0..2，共 6 個。像素不跨卡。
#pragma once
#include <cstdint>

namespace viple_dual {

  inline constexpr uint32_t kMagic = 0x56585232u;  // 'VXR2'
  inline constexpr int kSlots = 3;
  inline const char *kSocketDir = "viple-vr";
  inline const char *kSocketName = "capture-dual.sock";

  struct InitMsg {
    uint32_t magic;
    uint32_t epoch;
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;
    uint32_t pid;
    uint32_t reserved0;
    uint32_t reserved1;
    uint64_t alloc_size[2][kSlots];
    uint8_t device_uuid[2][16];
  };

  struct FrameMsg {
    uint64_t tick;
    uint32_t epoch;
    uint32_t slot;
    int64_t t_submit_ns[2];
    int64_t t_ready_ns[2];
    int64_t display_time_ns;
    int64_t render_ns[2];
  };

  struct AckMsg {
    uint32_t epoch;
    uint32_t slot;
  };

}  // namespace viple_dual
