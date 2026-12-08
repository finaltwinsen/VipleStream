// §VR-IPC（2026-12-07）server ↔ 遊戲行程（OpenXR runtime、異色瞳 Vulkan layer）的控制通道。
// §VR-IPC-PORT（2026-12-08）起拆成三份，這一份只負責依平台挑傳輸，既有的 include 不用改：
//   viple_vr_ipc_proto.h  線上格式（訊息結構、kVersion、static_assert、編解碼），只用 C++ 標準標頭，兩個平台共用
//   viple_vr_ipc_posix.h  Linux：abstract AF_UNIX socket、SCM_RIGHTS、SO_PEERCRED、dl_iterate_phdr
//   viple_vr_ipc_win32.h  Windows：named pipe（message mode）、DuplicateHandle、CreateFileMapping、GetModuleHandleEx
// 協定與握手的完整說明在 viple_vr_ipc_proto.h 開頭；兩個傳輸提供的共同介面列在 proto 檔尾（PlatformHandle 那段）。
#pragma once

#include "viple_vr_ipc_proto.h"

#if defined(_WIN32)
  #include "viple_vr_ipc_win32.h"
#else
  #include "viple_vr_ipc_posix.h"
#endif
