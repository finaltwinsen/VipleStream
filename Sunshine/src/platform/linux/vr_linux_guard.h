/**
 * @file src/platform/linux/vr_linux_guard.h
 * @brief §VR-GUARD（Linux）：VR 場次期間讓 Steam 開的遊戲改用我們的 OpenXR runtime、xrizer 與雙卡 layer，結束時還原。
 *
 * Steam 開的 Proton 遊戲跑在 pressure-vessel 容器裡，環境變數傳不進去、/usr 是容器自己的，但家目錄是共用的。
 * 所以場次期間改使用者家目錄裡四個標準設定檔（和 WiVRn、Monado 的做法相同），檔案本身也部署在家目錄：
 *   - $XDG_CONFIG_HOME/openxr/1/active_runtime.json → 我們的 libviple_openxr.so（OpenXR 遊戲、xrizer 都經它）
 *   - $XDG_CONFIG_HOME/openvr/openvrpaths.vrpath 的 runtime → xrizer（OpenVR 遊戲）；其他欄位保留；檔案不存在就建立
 *     （Proton 看不到這個檔會整段跳過 OpenVR 設定）
 *   - $XDG_DATA_HOME/vulkan/implicit_layer.d/VkLayer_viple_dualgpu.json（只在一卡一眼場次；enable_environment
 *     SteamAppId＝這一場的遊戲，只有那款遊戲的行程會載入）
 *   - $XDG_CONFIG_HOME/vulkan/loader_settings.d/vk_loader_settings.json（§VR-OVERLAY-OFF，單卡與一卡一眼都放）：
 *     Vulkan loader 設定檔，把 Steam overlay 的 Vulkan layer 設成 off。overlay 的 vkQueuePresentKHR 在遊戲開場
 *     （UE4 第一次 present、重建 swapchain 時）會阻塞在 recvmsg 等 gameoverlayui 送來 CEF 貼圖的 fd，gameoverlayui
 *     卻停在 futex 不送 → dxvk-submit 永遠卡住、120 秒後 UE 報 RenderThread 逾時（12-09 Moss II 模擬頭盔：載入 overlay 時 dual 17/20、單卡 6/6；放這個檔 0/8）。
 *     頭盔場次用不到桌面 overlay。implicit layer 的 override meta-layer 實測沒有進 pressure-vessel 容器
 *     （容器的 implicit_layer.d 只看到有 library_path 的 manifest），loader 設定檔則是容器裡的 loader 直接從共用的家目錄讀。
 *     使用者自己已經有這個檔（vkconfig）就不動、overlay 照舊。
 *
 * 守護規則（同 Windows 的 D8b）：
 *   - 改之前先寫標記檔（每個檔的原狀：不存在／一般檔＋內容／符號連結＋目標，以及我們寫入的內容），之後才改檔。
 *   - 還原時，檔案內容仍等於我們寫的才還原；使用者或 SteamVR 中途改過就不動（記一行）。處理完刪標記檔。
 *   - server 啟動時看到標記檔＝上次沒還原（被 kill、當機）：照同樣規則補還原。
 *   - 寫檔一律暫存檔＋fsync＋rename＋目錄 fsync（斷電不留 0 位元組殘檔）；記錄原狀時若看到上次殘留（0 位元組／壞掉的 manifest、
 *     指到我們自己的 runtime／layer、或與我們完全相同的 loader 設定檔），視為非原狀（absent 或重設為 SteamVR／移除我們的項目）。
 *
 * 不依賴 Boost 與 server 的全域狀態，單元測試直接以暫存目錄當家目錄來打。
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// platform includes
#include <sys/types.h>

namespace platf::linux_vr {

  struct guard_paths_t {
    std::filesystem::path config_home;  ///< $XDG_CONFIG_HOME（預設 ~/.config）
    std::filesystem::path data_home;  ///< $XDG_DATA_HOME（預設 ~/.local/share）
    std::filesystem::path marker;  ///< 標記檔（server 的設定目錄裡的 vr_guard.json）
    std::filesystem::path home;  ///< 選填：$HOME（由 from_env 填入，用來找 SteamVR；測試未填時只看 data_home/Steam）

    /// 依目前行程的環境變數（XDG_CONFIG_HOME、XDG_DATA_HOME、HOME）；marker 放在 state_dir
    static guard_paths_t from_env(const std::filesystem::path &state_dir);
  };

  struct guard_targets_t {
    std::filesystem::path runtime_so;  ///< 部署後的 libviple_openxr.so（絕對路徑）
    std::filesystem::path xrizer_dir;  ///< 部署後的 xrizer 根目錄（底下有 bin/linux64/vrclient.so）
    std::filesystem::path layer_so;  ///< 部署後的 libVkLayer_viple_dualgpu.so；空＝這一場不放 layer
    uint32_t steam_appid = 0;  ///< layer manifest 的 enable_environment；0＝不限定（不建議）
    bool steam_overlay_off = false;  ///< §VR-OVERLAY-OFF：場次期間放 loader 設定檔關掉 Steam overlay 的 Vulkan layer（steam_appid≠0 才放）
  };

  struct guard_file_result_t {
    std::filesystem::path path;
    std::string action;  ///< switch：written／restore：restored、removed、relinked、skipped-changed、skipped-missing、failed
    std::string detail;
  };

  struct guard_result_t {
    bool ok = false;
    std::string error;
    std::vector<guard_file_result_t> files;
  };

  /// 四個設定檔的路徑（給 log 與測試）
  std::filesystem::path guard_openxr_path(const guard_paths_t &p);
  std::filesystem::path guard_openvr_path(const guard_paths_t &p);
  std::filesystem::path guard_layer_manifest_path(const guard_paths_t &p);
  std::filesystem::path guard_loader_settings_path(const guard_paths_t &p);

  /// 產生要寫入的內容（純函式，測試用）
  std::string guard_openxr_json(const std::filesystem::path &runtime_so);
  std::string guard_layer_manifest_json(const std::filesystem::path &layer_so, uint32_t steam_appid);
  /// §VR-OVERLAY-OFF：overlay＝要關掉的 layer（名稱, 它的 manifest 路徑）；其餘 layer 照 loader 原本的找法（unordered_layer_location）
  std::string guard_loader_settings_json(const std::vector<std::pair<std::string, std::filesystem::path>> &overlay);
  /// 以原本的 openvrpaths 內容（空字串＝不存在）改出新內容：runtime 換成 [xrizer_dir]，其他欄位保留。原本的內容不是合法 JSON 物件時回 false。
  bool guard_openvr_json(const std::string &original, const std::filesystem::path &xrizer_dir, std::string *out, std::string *err);

  /// 切換。有上次留下的標記檔會先照規則還原。任何一步失敗都會把已經改的還原、回 ok=false。
  guard_result_t guard_switch(const guard_paths_t &paths, const guard_targets_t &targets);
  /// 還原（沒有標記檔＝沒事，回 ok=true、files 空）
  guard_result_t guard_restore(const guard_paths_t &paths);
  /// 有沒有還沒還原的標記檔
  bool guard_pending(const guard_paths_t &paths);

  /// §VR-GUARD-IDLE-STEAMVR：區分目前同帳號在跑的其他 VR runtime 種類
  enum class other_runtime_kind_e : uint8_t {
    none,  ///< 沒有其他 VR runtime
    steamvr_idle,  ///< 有 vrserver／vrmonitor，但沒有 vrcompositor（沒接頭盔）
    other,  ///< Monado／WiVRn 等其他 OpenXR runtime
    steamvr_in_use,  ///< 有 vrcompositor（有頭盔正在使用 SteamVR）
  };

  struct runtime_proc_t {
    pid_t pid = 0;
    std::string comm;
    int64_t age_ms = -1;  ///< 行程已經啟動多久（毫秒）；讀不到回 -1
  };

  struct other_runtime_t {
    other_runtime_kind_e kind = other_runtime_kind_e::none;
    std::string who;  ///< 代表性行程「名稱(pid)」
    std::vector<runtime_proc_t> procs;
  };

  /// 別的 VR runtime 正在用（使用者戴著實體頭盔用 SteamVR、或開著 Monado／WiVRn）：這時切換設定檔會讓他接下來開的遊戲
  /// 跑到我們這裡。comm 是 /proc/<pid>/comm 的內容（行程名稱，最多 15 字元）
  bool is_vr_runtime_process(const std::string &comm);
  /// SteamVR 的合成器（＝有頭盔在用）。用字首比：ALVR 把它改名成 vrcompositor.real 再包一層，comm 只剩 15 字元
  bool is_vrcompositor_comm(std::string_view comm);
  /// 純函式：依行程清單判斷種類；同時有多種時取 steamvr_in_use > other > steamvr_idle > none
  other_runtime_kind_e classify_other_runtime(const std::vector<runtime_proc_t> &procs);
  /// 純函式：閒置 SteamVR 的啟動時間（先找 vrserver，沒有就找 vrmonitor；取最小有效值，都沒有回 -1）
  int64_t steamvr_idle_age_ms(const std::vector<runtime_proc_t> &procs);
  /// 純函式：解析 /proc/<pid>/stat 的 starttime（第 22 欄，自最後一個 ')' 往後數第 19 欄，0-based）
  bool parse_proc_stat_starttime(std::string_view stat, uint64_t *ticks_out);
  /// 掃 /proc 找同一個 uid 的 VR runtime 行程並分類
  other_runtime_t other_vr_runtime_status();
  /// 掃 /proc 找同一個 uid 的 VR runtime 行程；有就回 true，*who 放「名稱(pid)」
  bool other_vr_runtime_running(std::string *who);
  /// §VR-GUARD-IDLE-STEAMVR：對閒置 SteamVR 的 vrmonitor（沒有就對 vrserver）送 SIGTERM，最多等 8 秒到
  /// vrmonitor／vrserver／vrcompositor 全部結束。期間出現 vrcompositor、關不掉或被中止則回 false
  bool close_idle_steamvr(int64_t *elapsed_ms_out, std::string *who_out = nullptr, const std::function<bool()> &stop_requested = {});

  // ── 部署：server 安裝附的 runtime／xrizer／layer → 家目錄（容器裡看得到）──────────────────

  inline constexpr const char *kVrRuntimeFile = "libviple_openxr.so";
  inline constexpr const char *kVrLayerFile = "libVkLayer_viple_dualgpu.so";
  inline constexpr const char *kVrXrizerDir = "xrizer";
  inline constexpr const char *kVrXrizerClient = "xrizer/bin/linux64/vrclient.so";

  inline constexpr const char *kVrPtxFile = "vr_bgra_to_nv12.ptx";

  /// 擷取用的 PTX：依序 <exe_dir>、<exe_dir>/vr、<exe_dir>/../lib/viplestream/vr（.deb）、<exe_dir>/../lib/vr。找不到回空路徑
  std::filesystem::path find_vr_ptx(const std::filesystem::path &exe_dir);
  /// 這個 server 執行檔所在的目錄（/proc/self/exe）；讀不到回空路徑
  std::filesystem::path server_exe_dir();

  /// 找 server 安裝附的 VR 檔案目錄（有 runtime 與 xrizer 才算）：依序 <exe_dir>/vr、<exe_dir>/../lib/viplestream/vr、
  /// <exe_dir>/../lib/vr。找不到回空路徑，*why 放看過哪些地方。
  std::filesystem::path find_vr_assets(const std::filesystem::path &exe_dir, std::string *why);

  /// 複製到 dest_root/<version>/（已經一樣的檔跳過；每個檔複製後逐位元組核對），填好 *out 的 runtime_so、xrizer_dir，
  /// 以及 want_layer 而且安裝裡有 layer 時的 layer_so。來源裡的符號連結一律拒絕。
  bool deploy_vr_assets(const std::filesystem::path &src, const std::filesystem::path &dest_root, const std::string &version, bool want_layer,
    guard_targets_t *out, std::string *err);

}  // namespace platf::linux_vr
