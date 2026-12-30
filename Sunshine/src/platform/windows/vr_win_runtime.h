/**
 * @file src/platform/windows/vr_win_runtime.h
 * @brief 異色瞳 Windows M1（§VR-WIN-RUNTIME）：Windows server 走「我們的 OpenXR runtime＋CUDA 編碼」那條路要用到的系統操作。
 *
 * 純邏輯（設定鍵、遊戲表、隨附檔位置、要不要走這條路）在 src/vr/vr_win_runtime_policy.h；這裡是會碰檔案系統、行程、DXGI 的部分：
 *   - 協商時的判斷（runtime_decide）：補上隨附檔在不在、PTX 在不在、SteamVR 有沒有在跑，再交給純函式 decide()
 *   - 編排器要的：遊戲的 Steam 安裝目錄、主控台工作階段裡「映像在遊戲安裝目錄底下」的行程（找、結束）
 *   - CUDA 暖機猜測：runtime 預設交給遊戲的那張卡（第一張硬體 DXGI adapter）是哪個 CUDA 裝置
 *   - §VR-WIN-DUAL（M2）：一卡一眼在 Windows 的平台與雙卡條件（query_gpu_pair）、開發覆寫檔（read_dual_override）
 * 控制與擷取 pipe 的 server 端在 vr_win_ipc.cpp／vr_win_capture.cpp（實作 src/platform/linux/vr_linux_ipc.h、vr_linux_capture.h）。
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// local includes
#include "src/platform/windows/vr_win_guard.h"  // path_u8
#include "src/vr/vr_dualgpu_decision.h"  // §VR-WIN-DUAL
#include "src/vr/vr_dualgpu_win.h"  // §VR-WIN-DUAL
#include "src/vr/vr_win_runtime_policy.h"

namespace platf::win_vr {

  /// server 執行檔所在的目錄（安裝目錄）
  std::filesystem::path server_exe_dir();

  /// 擷取轉 NV12 的 PTX（vr_win_runtime_policy.h 的 find_ptx）；找不到回空路徑
  std::filesystem::path find_vr_ptx();

  /// <install>\vr 底下的隨附檔（vr_win_runtime_policy.h 的 find_assets）
  ::vr::win_runtime::assets_result_t find_runtime_assets(bool need_dxvk, bool want_layer, bool need_opencomposite = true);

  /// §4.11：檢查 <install>\vr\ 的版本檔（viple-vr.version）與雜湊清單（viple-vr.sha256），
  /// 結果依 vr\ 檔案的大小＋修改時間快取，變動時才重算與寫 [VIPLE-VR-PKG] log。
  ::vr::win_runtime::pkg_check_result_t verify_vr_package_cached();

  /// 協商用（HTTP 執行緒可呼叫：只看 server 自己的安裝目錄與行程清單，不讀使用者可寫的檔案）。
  /// in 的設定、場次、遊戲那幾項由呼叫端填；隨附檔、PTX、SteamVR 由這裡補。設定鍵關著時什麼都不查
  /// ignore_steamvr=true：只問「SteamVR 不在跑時這一場會不會走 runtime」，不把目前 SteamVR 狀態寫進輸入（§T53 評估要不要先收掉它）。
  ::vr::win_runtime::decision_t runtime_decide(::vr::win_runtime::decision_inputs_t in, bool ignore_steamvr = false);

  /// 解析遊戲設定檔：先查人工覆寫表 kGames；不在表上且 allow_auto=true 時從 Steam 安裝目錄
  /// 自動探測（install_dir 為空時由 scan_cached 取得；讀 PE 檔經 read_console_user_file 防 reparse point）。
  /// 結果短暫快取，避免單次協商重複探測與寫 log。
  ::vr::win_runtime::resolved_game_t resolve_game(uint32_t steam_appid, const std::filesystem::path &install_dir, bool allow_auto);

  /// §VR-WIN-DUAL（異色瞳 Windows M2）：開發覆寫檔 <install>\config\vr\dual-test.conf 的 force_gpu_pair（vr_dualgpu_win.h）。
  /// 只讀 server 自己的 protected 設定目錄（跟 display_linux_vr.cpp 的 read_dual_test 同一個檔），不讀環境變數。沒有檔＝全關
  ::vr::dualgpu::win::dev_override_t read_dual_override();

  /// §VR-WIN-DUAL：協商時查這台主機的兩張卡（NVML，再套開發覆寫 force_gpu_pair）。前面的條件都成立才會被問到
  ///（vr_dualgpu_negotiate.h 的 evaluate()）
  ::vr::dualgpu::pair_state_t query_gpu_pair();

  /// SteamVR（vrserver.exe）在主控台工作階段跑著
  bool steamvr_running();

  /// OpenComposite 每次啟動都要在自己 DLL 旁寫 applist.json（BaseClientCore::CheckAppEnabled，寫不進去就 abort、彈對話框卡住遊戲），
  /// 安裝目錄是 protected（使用者不可寫）→ 以主控台使用者身分把 src_dir\bin\vrclient_x64.dll 複製到
  /// %LOCALAPPDATA%\VipleStream\vr\opencomposite\bin\，openvrpaths.vrpath 指到這份。vrpath 本來就是使用者自己可寫的檔、
  /// OC 只載入那個使用者自己的遊戲，放使用者目錄不會多出提權面（HKLM 的 runtime json／dll 仍在 protected 目錄）。
  /// 副本被另一個還在跑的遊戲鎖住時，內容跟來源一樣就沿用。回傳副本的根目錄（給 vrpath）；失敗回空路徑、*why 放原因
  std::filesystem::path stage_opencomposite_for_user(const std::filesystem::path &src_dir, std::string *why);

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

  /// §VR-ENC-OFFLOAD：只編碼的卡負載太輕，驅動會把時脈降到幾百 MHz，編一張要三倍時間。活著的期間在那張卡上開一個很小的
  /// D3D11 裝置，每 50 ms 送一次極小的工作：驅動程式設定檔的「最高效能」（nvprefs，本來就設在主機程式上）只對繪圖裝置有效，
  /// CUDA 吃不到。不改任何系統設定，解構就停。開不起來只記 log
  class gpu_clock_hold_t {
  public:
    explicit gpu_clock_hold_t(int cuda_device);
    ~gpu_clock_hold_t();
    gpu_clock_hold_t(const gpu_clock_hold_t &) = delete;
    gpu_clock_hold_t &operator=(const gpu_clock_hold_t &) = delete;

  private:
    std::jthread thread_;
  };

  /// §VR-WIN-AV1：上面那張卡（M1 的編碼卡，跟 display_linux_vr 暖機開編碼器的是同一張）的 NVENC 有沒有 AV1。
  /// 1 有、0 沒有、-1 查不到（*why 放原因）。協商時呼叫；擷取環到了以後照它的 UUID 再驗一次（display_linux_vr.cpp 的 on_ring）
  int av1_on_runtime_gpu(std::string *why);

  /// §VR-DUAL-AV1：一卡一眼暖機（open_dual_device_once）與 AV1 能力查詢共用的兩張預期 CUDA 裝置挑選函式。
  /// 兩張卡都對到 CUDA ordinal 時回 true；找不到第二張時 *dev1_out 為 -1 並回 false。
  bool dual_cuda_devices(int *dev0_out, int *dev1_out, std::string *why);

  /// §VR-DUAL-AV1：查詢一卡一眼實際負責編碼的兩張卡及其 AV1 NVENC 支援狀態（1 有、0 無、-1 未知）。
  /// 兩張卡都能對應到 CUDA 裝置時回 true；任一張找不到時回 false（對應輸出維持 -1）。
  bool av1_on_dual_gpus(int *dev0_out, int *dev1_out, int *av1_0_out, int *av1_1_out, std::string *why);

  /// §VR-DUAL-AV1：供 /serverinfo 使用的快取查詢。單卡主機快取 !usable 30 秒且不建 CUDA context；
  /// 雙卡主機在兩張卡都查到明確值（>=0）後快取整組結果，任一張為 -1 時不快取、下次再查。
  bool av1_on_dual_gpus_cached(bool *gpus_usable_out, int *dev0_out, int *dev1_out, int *av1_0_out, int *av1_1_out);

}  // namespace platf::win_vr
