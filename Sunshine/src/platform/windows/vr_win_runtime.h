/**
 * @file src/platform/windows/vr_win_runtime.h
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）：Windows server 走「我們的 OpenXR runtime＋CUDA 編碼」那條路要用到的系統操作。
 *
 * 純邏輯（設定鍵、遊戲表、隨附檔位置、要不要走這條路）在 src/vr/vr_win_runtime_policy.h；這裡是會碰檔案系統、行程、DXGI 的部分：
 *   - 協商時的判斷（runtime_decide）：補上隨附檔在不在、PTX 在不在、SteamVR 有沒有在跑，再交給純函式 decide()
 *   - 編排器要的：遊戲的 Steam 安裝目錄、主控台工作階段裡「映像在遊戲安裝目錄底下」的行程（找、結束）
 *   - CUDA 暖機猜測：runtime 預設交給遊戲的那張卡（第一張硬體 DXGI adapter）是哪個 CUDA 裝置
 * 控制與擷取 pipe 的 server 端在 vr_win_ipc.cpp／vr_win_capture.cpp（實作 src/platform/linux/vr_linux_ipc.h、vr_linux_capture.h）。
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// local includes
#include "src/platform/windows/vr_win_guard.h"  // path_u8
#include "src/vr/vr_win_runtime_policy.h"

namespace platf::win_vr {

  /// server 執行檔所在的目錄（安裝目錄）
  std::filesystem::path server_exe_dir();

  /// 擷取轉 NV12 的 PTX（vr_win_runtime_policy.h 的 find_ptx）；找不到回空路徑
  std::filesystem::path find_vr_ptx();

  /// <install>\vr 底下的隨附檔（vr_win_runtime_policy.h 的 find_assets）
  ::vr::win_runtime::assets_result_t find_runtime_assets(bool need_dxvk, bool want_layer);

  /// 協商用（HTTP 執行緒可呼叫：只看 server 自己的安裝目錄與行程清單，不讀使用者可寫的檔案）。
  /// in 的設定、場次、遊戲那幾項由呼叫端填；隨附檔、PTX、SteamVR 由這裡補。設定鍵關著時什麼都不查
  ::vr::win_runtime::decision_t runtime_decide(::vr::win_runtime::decision_inputs_t in);

  /// SteamVR（vrserver.exe）在主控台工作階段跑著
  bool steamvr_running();

  /// Steam 收藏庫裡這款遊戲的安裝目錄（steam_scanner；會讀 Steam 的檔案，只在編排執行緒呼叫）。找不到回空路徑
  std::filesystem::path steam_install_dir(uint32_t steam_appid);

  struct game_proc_t {
    uint32_t pid = 0;
    std::wstring image;  ///< 映像的完整路徑
  };

  /// 主控台工作階段裡映像在 install_dir 底下的行程（遊戲本體與它帶起來的程式）
  std::vector<game_proc_t> find_game_processes(const std::filesystem::path &install_dir);

  /// log 用：「pid=… name.exe, …」
  std::string describe_procs(const std::vector<game_proc_t> &procs);

  /// 結束上面那些行程（開 handle 之後再核對一次映像路徑，pid 被重用時不會殺錯）。回傳結束了幾個；*remaining 放還活著的
  int terminate_game_processes(const std::filesystem::path &install_dir, std::vector<game_proc_t> *remaining);

  /// runtime 預設把第一張硬體 DXGI adapter 交給遊戲（viple_openxr.cpp）：那張卡的 CUDA 編號。對不到回 -1，*why 放原因
  int cuda_device_for_first_adapter(std::string *why);

}  // namespace platf::win_vr
