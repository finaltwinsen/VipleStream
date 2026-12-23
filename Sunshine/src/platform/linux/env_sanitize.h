/**
 * @file src/platform/linux/env_sanitize.h
 * @brief 帶權限執行時，清掉會讓函式庫載入外部模組或外部設定檔的環境變數（依上游 Sunshine c553565b，§REVIEW-1224 S4-1 補齊）。
 *
 * 只依賴 C 標準函式庫，單元測試可以不連 misc.cpp 直接編。
 */
#pragma once

#ifdef __linux__

  // standard includes
  #include <array>
  #include <cstdlib>

namespace platf {
  /**
   * @brief 行程內會用到的函式庫的模組／外掛／驅動載入路徑、模組清單，以及能指定這些路徑的設定檔位置。
   *
   * 托盤（libayatana-appindicator → GTK）、EGL／GBM、VA-API、CUDA 與 PipeWire 在行程內初始化時會讀這些變數去載入模組；
   * 帶權限執行時統一清掉、改用系統預設位置。
   * 一般桌面工作階段變數（DISPLAY、WAYLAND_DISPLAY、XDG_*、QT_QPA_PLATFORMTHEME 等）與只選驅動名稱、不指定路徑的變數
   * （LIBVA_DRIVER_NAME、__GLX_VENDOR_LIBRARY_NAME）不在清單內，照常保留：遊戲等子程式會繼承這份環境。
   */
  inline constexpr std::array privileged_loader_environment_variables {
    // GUI 函式庫
    "GDK_PIXBUF_MODULEDIR",
    "GDK_PIXBUF_MODULE_FILE",
    "GIO_EXTRA_MODULES",
    "GTK3_MODULES",
    "GTK_EXE_PREFIX",
    "GTK_IM_MODULE_FILE",
    "GTK_MODULES",
    "GTK_PATH",
    "QML2_IMPORT_PATH",
    "QML_IMPORT_PATH",
    "QT_PLUGIN_PATH",
    "QT_QPA_PLATFORM_PLUGIN_PATH",
    // EGL、GBM、Mesa
    "__EGL_VENDOR_LIBRARY_DIRS",
    "__EGL_VENDOR_LIBRARY_FILENAMES",
    "__EGL_EXTERNAL_PLATFORM_CONFIG_DIRS",
    "__EGL_EXTERNAL_PLATFORM_CONFIG_FILENAMES",
    "GBM_BACKEND",
    "GBM_BACKENDS_PATH",
    "GBM_DRIVERS_PATH",
    "LIBGL_DRIVERS_DIR",
    "LIBGL_DRIVERS_PATH",
    "MESA_LOADER_DRIVER_OVERRIDE",
    // 編碼與運算
    "LIBVA_DRIVERS_PATH",
    "VDPAU_DRIVER_PATH",
    "CUDA_INJECTION64_PATH",
    // PipeWire、ALSA
    "SPA_PLUGIN_DIR",
    "SPA_SUPPORT_LIB",
    "PIPEWIRE_MODULE_DIR",
    "PIPEWIRE_CONFIG_DIR",
    "PIPEWIRE_CONFIG_NAME",
    "PIPEWIRE_CONFIG_PREFIX",
    "ALSA_CONFIG_DIR",
    "ALSA_CONFIG_PATH",
    "ALSA_PLUGIN_DIR",
  };

  /**
   * @brief 移除 privileged_loader_environment_variables 列出的環境變數。
   *
   * 要在上述任何函式庫初始化、任何執行緒建立之前呼叫（setenv／unsetenv 不是執行緒安全的）。
   * 是否需要套用由呼叫端判斷（帶 capability 或 AT_SECURE 執行時）。
   *
   * @return 全部移除成功回 true；有任何一個移除失敗回 false（呼叫端應停止啟動）。
   */
  inline bool sanitize_process_environment() {
    for (const auto *variable : privileged_loader_environment_variables) {
      if (unsetenv(variable) != 0) {
        return false;
      }
    }
    return true;
  }
}  // namespace platf

#endif  // __linux__
