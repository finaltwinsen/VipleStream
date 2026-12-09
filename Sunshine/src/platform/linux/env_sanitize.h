/**
 * @file src/platform/linux/env_sanitize.h
 * @brief 帶權限執行時，清掉會讓 GUI 函式庫載入外部模組的環境變數（依上游 Sunshine c553565b）。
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
   * @brief Qt、GTK、GIO、GdkPixbuf 的模組／外掛載入路徑與模組清單。
   *
   * 托盤（libayatana-appindicator → GTK）等 GUI 函式庫在行程內初始化時會讀這些變數去載入模組。
   * 一般桌面工作階段變數（DISPLAY、WAYLAND_DISPLAY、XDG_*、QT_QPA_PLATFORMTHEME 等）不在清單內，照常保留。
   */
  inline constexpr std::array privileged_gui_environment_variables {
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
  };

  /**
   * @brief 移除 privileged_gui_environment_variables 列出的環境變數。
   *
   * 要在任何 GUI 函式庫初始化、任何執行緒建立之前呼叫（setenv／unsetenv 不是執行緒安全的）。
   * 是否需要套用由呼叫端判斷（帶 capability 或 AT_SECURE 執行時）。
   *
   * @return 全部移除成功回 true；有任何一個移除失敗回 false（呼叫端應停止啟動）。
   */
  inline bool sanitize_process_environment() {
    for (const auto *variable : privileged_gui_environment_variables) {
      if (unsetenv(variable) != 0) {
        return false;
      }
    }
    return true;
  }
}  // namespace platf

#endif  // __linux__
