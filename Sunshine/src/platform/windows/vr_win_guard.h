/**
 * @file src/platform/windows/vr_win_guard.h
 * @brief 異色瞳（Windows 一卡一眼）場次守護：場次期間讓 Steam 開的遊戲改用我們的 OpenXR runtime、OpenComposite、
 *        DXVK 與雙卡 layer，結束時還原。規則對照 src/platform/linux/vr_linux_guard.h（§VR-GUARD）。
 *
 * 經 Steam 啟動的遊戲拿不到 server 設的環境變數（12-08 host 實測，temp/agents/1208/w3/FINDINGS.md），所以場次期間改四樣東西：
 *   1. HKLM `SOFTWARE\Khronos\OpenXR\1` 的 `ActiveRuntime` → 我們的 runtime manifest（OpenComposite 內建的 loader 只讀 HKLM）。
 *   2. 互動使用者的 `%LOCALAPPDATA%\openvr\openvrpaths.vrpath`：`runtime` 陣列換成 [OpenComposite 資料夾]，其他欄位
 *      （server 自己的 external_drivers 也在裡面）一律保留。**一定是無 BOM 的 UTF-8**：有 BOM 時 OpenVR 回
 *      VRInitError_Init_PathRegistryNotFound、遊戲進桌面模式。
 *   3. 只有 profile 要 DXVK 的遊戲：exe 旁的 `d3d11.dll`、`dxgi.dll`、`dxvk.conf`。任何一個已存在就整個切換失敗（不覆蓋）。
 *      DXVK 自己在 exe 旁寫的 `<exe>_d3d11.log`／`<exe>_dxgi.log`：切換時不在的，還原時刪掉（不是我們寫的內容，不核對雜湊）。
 *   4. 只有異色瞳場次：Vulkan implicit layer。manifest 寫進 server 自己的目錄，HKLM
 *      `SOFTWARE\Khronos\Vulkan\ImplicitLayers` 加「值名稱＝manifest 路徑、DWORD 0」。
 *
 * 守護規則（同 Linux 版）：
 *   - 先寫標記檔（每一項的原狀與我們寫的東西），之後才動手；中途失敗就照標記檔把已經改的還原。
 *   - 還原時只動「仍是我們寫的」東西，別人中途改過就跳過（skipped-changed）。vrpath 只把 `runtime` 欄位放回原值，
 *     不整份蓋回（場次中 server 升級可能改了 external_drivers）。DXVK 三個檔以 sha256 核對才刪。
 *   - 還原成功的項目從標記檔拿掉、失敗的留著；全部處理完才刪標記檔。所以還原可以重複呼叫，第二次是 no-op。
 *   - server 啟動時看到標記檔＝上次沒還原（當機、被 kill）：呼叫端照同樣規則補還原（`oddeye_guard_pending` / `oddeye_guard_restore`）。
 *
 * 跟 vr_platform_win.cpp 既有的 SteamVR settings guard（vr::platform::guard_*，標記檔在 `config\steamvr\guard\`）互不相干：
 * 名稱空間、函式名稱、標記檔目錄都分開（那邊的 guard_pending 會把 `config\steamvr\guard\` 裡任何 .json 都當成它的）。
 *
 * 結構：純邏輯（JSON 轉換、標記檔、還原判斷）與副作用（登錄、檔案）分開；副作用走 `guard_ops_t`，單元測試換成假登錄＋暫存目錄。
 * 這個檔與 vr_win_guard.cpp 不依賴 Boost 與 server 全域狀態；真正的 ops（模擬使用者身分、HKLM）在 vr_win_guard_ops.cpp。
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf::win_vr {

  // ── 副作用介面 ──────────────────────────────────────────────────────────

  /// 檔案在誰的地盤：user＝使用者可寫的地方（%LOCALAPPDATA%、Steam 遊戲資料夾），一律在主控台使用者的模擬身分下操作；
  /// server＝server 自己的 protected 目錄（標記檔、layer manifest），以 SYSTEM 操作
  enum class zone_e {
    user,
    server,
  };

  enum class io_e {
    ok,
    missing,  ///< 檔案（或它的目錄）不存在
    exists,  ///< create_new／create_dir：已經有了
    changed,  ///< remove_file_if：內容不符
    unsafe,  ///< reparse point、多重硬連結、最終路徑對不上、不是本機磁碟路徑
    too_big,
    no_user,  ///< zone=user 但沒有主控台使用者（或模擬失敗）
    failed,
  };

  const char *io_name(io_e e);

  struct reg_value_t {
    enum class kind_e {
      absent,
      sz,
      expand_sz,
      dword,
      other,
    };

    kind_e kind = kind_e::absent;
    std::string sz;  ///< UTF-8（sz／expand_sz）
    uint32_t dword = 0;
  };

  /// 守護需要的副作用。登錄一律是 HKLM 的 64 位元檢視；key 是 `SOFTWARE\...` 形式的 UTF-8 字串。
  class guard_ops_t {
  public:
    virtual ~guard_ops_t() = default;

    virtual reg_value_t reg_get(const std::string &key, const std::string &value) = 0;
    virtual bool reg_key_exists(const std::string &key) = 0;
    /// 寫值（中間缺的機碼一併建立）；v.kind 只會是 sz／expand_sz／dword
    virtual bool reg_set(const std::string &key, const std::string &value, const reg_value_t &v, std::string *why) = 0;
    /// 刪值；值本來就不在也回 true
    virtual bool reg_delete_value(const std::string &key, const std::string &value, std::string *why) = 0;
    /// 機碼沒有值也沒有子機碼才刪；回 true＝刪了
    virtual bool reg_delete_key_if_empty(const std::string &key) = 0;

    virtual io_e read_file(zone_e z, const std::filesystem::path &p, size_t cap, std::string &out, std::string *why) = 0;
    /// 原子取代（暫存檔＋改名）；檔案不存在就建立
    virtual io_e write_file(zone_e z, const std::filesystem::path &p, const std::string &data, std::string *why) = 0;
    /// 只在檔案不存在時建立（已存在回 exists，絕不覆蓋）
    virtual io_e create_new_file(zone_e z, const std::filesystem::path &p, const std::string &data, std::string *why) = 0;
    /// 讀內容、match 回 true 才刪（同一個 handle：檢查與刪除之間不會被換掉）。ok＝刪了
    virtual io_e remove_file_if(zone_e z, const std::filesystem::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why) = 0;
    /// ok＝存在（檔案或目錄）、missing、unsafe
    virtual io_e stat(zone_e z, const std::filesystem::path &p) = 0;
    /// ok＝建立了、exists＝本來就有
    virtual io_e create_dir(zone_e z, const std::filesystem::path &p, std::string *why) = 0;
    /// 空的才刪；ok＝刪了
    virtual io_e remove_dir_if_empty(zone_e z, const std::filesystem::path &p) = 0;

    /// 主控台使用者的 %LOCALAPPDATA%（用使用者 token 查，SYSTEM 不可用自己的）；沒有使用者回 nullopt
    virtual std::optional<std::filesystem::path> user_local_appdata() = 0;
    /// 主控台使用者的 SID 字串；沒有使用者回空字串
    virtual std::string user_sid() = 0;

    virtual void log(bool warning, const std::string &msg) {
      (void) warning;
      (void) msg;
    }
  };

  // ── 設定與結果 ──────────────────────────────────────────────────────────

  struct oddeye_guard_paths_t {
    std::filesystem::path marker;  ///< 標記檔（server 的 protected 目錄裡）
    std::filesystem::path layer_manifest_dir;  ///< layer manifest 放這裡（server 的 protected 目錄，使用者可讀）
  };

  struct oddeye_guard_targets_t {
    std::filesystem::path runtime_json;  ///< 我們的 OpenXR runtime manifest（server 安裝的絕對路徑）
    std::filesystem::path opencomposite_dir;  ///< OpenComposite 根目錄（底下有 bin\vrclient_x64.dll；空＝OpenXR 原生，不切 vrpath）

    // DXVK（遊戲 profile 決定）
    bool dxvk = false;
    bool hide_nvidia_gpu = true;  ///< dxvk.conf 的 dxgi.hideNvidiaGpu（DXVK 預設 True；桌球要 False，否則球桌變白）
    std::filesystem::path game_exe_dir;  ///< 遊戲 exe 所在目錄
    std::filesystem::path dxvk_d3d11;  ///< server 安裝的 DXVK d3d11.dll
    std::filesystem::path dxvk_dxgi;  ///< server 安裝的 DXVK dxgi.dll
    /// DXVK 在遊戲 exe 旁寫的 log 檔名（`<exe 主檔名>_d3d11.log`、`_dxgi.log`）。切換時記下各自原本在不在，
    /// 還原時只刪「切換時不在」的（＝這一場產生的）；切換時就有的不動。刪不掉（被鎖住等）只記 log，不擋下一場
    std::vector<std::wstring> dxvk_log_names;

    // Vulkan implicit layer（只有異色瞳場次；空＝不放）
    std::filesystem::path layer_dll;
    uint32_t steam_appid = 0;  ///< manifest 的 enable_environment SteamAppId；0＝不限定（不建議）
  };

  struct oddeye_guard_item_t {
    std::string what;  ///< 項目（登錄值或檔案；只放尾端，log 用）
    std::string action;  ///< switch：written／created；restore：restored、removed、skipped-changed、skipped-missing、failed
    std::string detail;
  };

  struct oddeye_guard_result_t {
    bool ok = false;
    std::string error;
    std::vector<oddeye_guard_item_t> items;
  };

  inline constexpr const char *kOpenXrKey = "SOFTWARE\\Khronos\\OpenXR\\1";
  inline constexpr const char *kOpenXrValue = "ActiveRuntime";
  inline constexpr const char *kVkImplicitKey = "SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
  inline constexpr const char *kLayerManifestName = "VkLayer_viple_dualgpu.json";
  inline constexpr const char *kLayerName = "VK_LAYER_VIPLE_dualgpu";

  // ── 純函式（測試用）────────────────────────────────────────────────────

  /// 路徑 ↔ UTF-8（不可用 path::string()：Windows 上會走 ANSI code page，中文使用者名稱會壞）
  std::string path_u8(const std::filesystem::path &p);
  std::filesystem::path path_from_u8(const std::string &s);

  std::string sha256_hex(std::string_view data);

  /// layer manifest：file_format_version 1.2.0、disable_environment VIPLE_VR_LAYER_DISABLE=1、enable_environment SteamAppId（appid≠0）
  std::string oddeye_layer_manifest_json(const std::filesystem::path &layer_dll, uint32_t steam_appid);
  std::string oddeye_dxvk_conf(bool hide_nvidia_gpu);

  /// vrpath 切換：original 空字串＝檔案不存在（建一份 vrpathreg 格式的最小內容）。開頭的 UTF-8 BOM 會被拿掉；輸出一定無 BOM。
  /// *runtime_existed／*orig_runtime 記原本的 runtime 欄位（JSON 文字）。原內容不是 JSON 物件時回 false。
  bool oddeye_vrpath_switch(const std::string &original, const std::filesystem::path &oc_dir, std::string *out, bool *runtime_existed, std::string *orig_runtime, std::string *err);

  enum class vrpath_restore_e {
    put_back,  ///< *out＝把 runtime 放回原值（或拿掉）之後的內容
    remove_file,  ///< 檔案是我們建的、而且整份沒變過
    skip_changed,  ///< runtime 已經不是我們的（或內容不是 JSON）
  };

  /// vrpath 還原判斷。written_runtime 是我們寫的 runtime（JSON 文字）；created_sha256 非空＝檔案是我們建的、內容的 sha256
  vrpath_restore_e oddeye_vrpath_restore(const std::string &current, const std::string &written_runtime, bool runtime_existed, const std::string &orig_runtime, const std::string &created_sha256, std::string *out);

  // ── 守護 ──────────────────────────────────────────────────────────────

  struct restore_retry_t {
    int max_wait_ms = 10000;  ///< 刪除 DXVK 等檔案遇到暫時鎖定（err=5 等）時最多重試多久（毫秒）
    int interval_ms = 500;  ///< 每次重試間隔（毫秒）
    std::function<void(int ms)> sleep_fn;  ///< 空＝std::this_thread::sleep_for
  };

  /// 切換。有上次留下的標記檔會先還原（還原不完就拒絕）。任何一步失敗都會把已經改的還原、回 ok=false。
  oddeye_guard_result_t oddeye_guard_switch(guard_ops_t &ops, const oddeye_guard_paths_t &paths, const oddeye_guard_targets_t &targets);
  /// 還原（沒有標記檔＝沒事，回 ok=true、items 空）。可重複呼叫；刪檔遇到暫時失敗會短暫重試。
  oddeye_guard_result_t oddeye_guard_restore(guard_ops_t &ops, const oddeye_guard_paths_t &paths, const restore_retry_t &retry);
  inline oddeye_guard_result_t oddeye_guard_restore(guard_ops_t &ops, const oddeye_guard_paths_t &paths) {
    return oddeye_guard_restore(ops, paths, restore_retry_t {});
  }
  /// 有沒有還沒還原的標記檔
  bool oddeye_guard_pending(guard_ops_t &ops, const oddeye_guard_paths_t &paths);

  // ── 安全檔案操作（在呼叫端目前的身分下）──────────────────────────────
  //
  // SYSTEM 寫使用者可寫的地方（%LOCALAPPDATA%、Steam 遊戲資料夾）是提權風險：使用者可以把目錄換成 junction、把檔案換成
  // 符號連結或硬連結，讓 SYSTEM 去寫或刪別的檔。防法分兩層：
  //   1. 真正的 ops（vr_win_guard_ops.cpp）在主控台使用者的模擬身分下呼叫這些函式：就算被導向，也只有使用者自己的權限。
  //   2. 這些函式本身：
  //      - 父目錄以 FILE_FLAG_OPEN_REPARSE_POINT 開、拒絕 reparse point、已開 handle 的最終路徑要等於預期路徑（擋祖先層的
  //        junction）；整個操作期間握著目錄 handle（FILE_LIST_DIRECTORY，不給 FILE_SHARE_DELETE），目錄與它的祖先在這段時間
  //        不能被改名或刪除（12-08 實測：只要屬性存取的 handle 擋不住改名，要有 FILE_LIST_DIRECTORY）。
  //      - 目標檔同樣不跟隨 reparse point，拒絕 reparse point、目錄與多重硬連結（nNumberOfLinks>1）。
  //      - 寫入：同目錄 CREATE_NEW 建暫存檔 → 寫入＋FlushFileBuffers → 以暫存檔 handle 的 FileRenameInfo（ReplaceIfExists）
  //        改名蓋過目標。改名只換目錄項目，目標此刻若被換成連結，換掉的是連結本身、不會寫到它指的檔。
  //      - 只建不蓋：CREATE_NEW（原子，沒有「檢查→建立」的空窗）。
  //      - 刪除：同一個 handle（GENERIC_READ|DELETE、不給寫入共享）讀內容核對後以 FileDispositionInfo 刪，檢查與刪除之間不會被換檔。
  //      - 只收「磁碟代號:\」開頭的絕對路徑（不碰 UNC：避免 SYSTEM 對外發 SMB 驗證）。
  namespace safefs {
    io_e read(const std::filesystem::path &p, size_t cap, std::string &out, std::string *why);
    io_e write_replace(const std::filesystem::path &p, const std::string &data, std::string *why);
    io_e create_new(const std::filesystem::path &p, const std::string &data, std::string *why);
    io_e remove_if(const std::filesystem::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why);
    io_e stat(const std::filesystem::path &p);
    io_e create_dir(const std::filesystem::path &p, std::string *why);
    io_e remove_dir_if_empty(const std::filesystem::path &p);
  }  // namespace safefs

  // ── 系統 ops（vr_win_guard_ops.cpp；單元測試不編）────────────────────

  /// 真正的 ops：HKLM（64 位元檢視）、zone=user 在主控台使用者模擬身分下、zone=server 以 SYSTEM
  std::unique_ptr<guard_ops_t> make_system_guard_ops();
  /// `<install>\config\oddeye\oddeye_guard.json` 與 `<install>\config\oddeye\layer`
  oddeye_guard_paths_t oddeye_guard_system_paths();
  /// 建好（或校正）上面兩個 protected 目錄（SY/BA 完全、BU 讀取＋執行）；失敗回 false
  bool oddeye_guard_prepare_dirs(const oddeye_guard_paths_t &paths, std::string *why);

}  // namespace platf::win_vr
