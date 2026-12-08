/**
 * @file src/platform/linux/vr_os_handle.h
 * @brief §VR-WIN-RUNTIME（異色瞳 Windows M1）：VR 擷取環「跟著訊息走」的作業系統物件，在 Linux 與 Windows 共用的程式裡用同一組名字。
 *
 * display_linux_vr.cpp、nvenc_cuda.cpp、vr_linux_capture.h 在 Windows 也編（runtime 擷取＋CUDA 編碼那條路），擷取環的記憶體在
 * Linux 是 OPAQUE_FD（int fd），在 Windows 是 OPAQUE_WIN32（NT HANDLE）。這裡只定義型別與三個基本動作：
 *   Linux    os_handle_t＝int，無效值 -1；有效＝>= 0；關＝::close；複製＝fcntl(F_DUPFD_CLOEXEC)（跟原本的寫法逐字相同）
 *   Windows  os_handle_t＝HANDLE（void*），無效值 nullptr；關＝CloseHandle；複製＝DuplicateHandle(SAME_ACCESS、不可繼承)
 * 所有權的約定照舊：誰拿到誰負責關（NvencCuda::import_ring 一律吃掉）。
 */
#pragma once

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  // winsock2 要在 windows.h 之前（否則 windows.h 帶進舊的 winsock.h，之後 include 的 Boost.Asio 會撞定義）
  #include <winsock2.h>
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <unistd.h>
#endif

namespace platf::linux_vr {

#if defined(_WIN32)
  using os_handle_t = void *;
  inline constexpr os_handle_t kNoOsHandle = nullptr;

  inline bool os_handle_valid(os_handle_t h) {
    return h != nullptr && h != INVALID_HANDLE_VALUE;
  }

  /// 關掉並設成無效值；本來就無效時什麼都不做
  inline void close_os_handle(os_handle_t &h) {
    if (os_handle_valid(h)) {
      CloseHandle(h);
    }
    h = kNoOsHandle;
  }

  /// 同權限、不可繼承的一份；失敗回無效值
  inline os_handle_t dup_os_handle(os_handle_t h) {
    if (!os_handle_valid(h)) {
      return kNoOsHandle;
    }
    HANDLE out = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      return kNoOsHandle;
    }
    return out;
  }
#else
  using os_handle_t = int;
  inline constexpr os_handle_t kNoOsHandle = -1;

  inline bool os_handle_valid(os_handle_t h) {
    return h >= 0;
  }

  inline void close_os_handle(os_handle_t &h) {
    if (h >= 0) {
      ::close(h);
    }
    h = -1;
  }

  inline os_handle_t dup_os_handle(os_handle_t h) {
    return ::fcntl(h, F_DUPFD_CLOEXEC, 0);
  }
#endif

}  // namespace platf::linux_vr
