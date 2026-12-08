// §VR-XR-PORT（2026-12-08，異色瞳 Windows 化 W2）OpenXR runtime 的平台層：依平台挑一份實作。
//   viple_xr_platform_posix.h  Linux：原本散在 viple_openxr.cpp／viple_xr_log.h 的 POSIX 寫法原樣搬過去
//   viple_xr_platform_win32.h  Windows：同一組函式的 Win32 版
// 兩份提供同一組名稱（namespace viple_xr::plat）：
//   mono_ns()            單調時鐘（ns）。Linux＝CLOCK_MONOTONIC；Windows＝QueryPerformanceCounter 換成 ns。
//                        XrTime 與 server 寫進 tracking 的時間都用這個時鐘（兩端同一台機器）。
//   sleep_until_ns(t)    睡到 mono_ns() == t；sleep_ms(ms)
//   process_id()／current_tid()／main_tid()（主執行緒；Windows 回 0＝不知道）
//   pin_module(addr)     讓 runtime 不被 loader 卸載（Linux 靠連結參數 -z nodelete，這裡是空的；Windows 用 GET_MODULE_HANDLE_EX_FLAG_PIN）
//   runtime_dir()        路徑式退路的目錄：Linux $XDG_RUNTIME_DIR/viple-vr；Windows %LOCALAPPDATA%\VipleStream\viple-vr
//   runtime_path(name)／ensure_dir(dir)
//   map_shared_file(path, bytes, create)   路徑式共享檔（create＝可讀寫、不在就建；否則唯讀、不夠大就失敗）
//   fs_writeback_warning(dir)              目錄在會被回寫擋住的檔案系統上時回一句警告（Windows 不檢查）
//   wall_clock(h, m, s, ms)                本地時間（hitch 行用）
//   log_write_all(p, n)                    log 的實際輸出（Linux：stderr；Windows：stderr＋runtime_dir 的 log 檔）
//   wd_thread(tid)／wd_running()           停頓診斷（stall_log）看別條執行緒在做什麼
//   VIPLE_XR_EXPORT                        匯出符號的修飾
#pragma once

#if defined(_WIN32)
  #include "viple_xr_platform_win32.h"
#else
  #include "viple_xr_platform_posix.h"
#endif
