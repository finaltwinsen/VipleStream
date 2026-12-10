/**
 * @file src/platform/linux/vr_linux_steam.h
 * @brief §VR-LINUX-STEAM：Linux 上掃使用者的 Steam 收藏庫（給 VR App 清單），只讀檔、不連 Steam。
 *
 * Steam 根目錄依序找 $XDG_DATA_HOME/Steam、~/.local/share/Steam、~/.steam/steam、~/.steam/root（符號連結照跟），
 * 有 steamapps/ 的第一個算數。收藏庫來自 steamapps/libraryfolders.vdf（新舊兩種格式）＋根目錄本身，
 * 每個收藏庫的 steamapps/appmanifest_*.acf 讀 appid、name、installdir、StateFlags（完整安裝才列）。
 * VDF 解析沿用 Windows 掃描器的 viple::vdf（header-only、平台無關，原檔不動）。
 *
 * 判斷是不是 VR 遊戲不在這裡（要讀商店分類快取，見 process.cpp）；這裡只提供「Steam 自己的工具」的排除規則。
 * 不依賴 Boost 與 server 的全域狀態，單元測試以暫存目錄當家目錄直接打。
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf::linux_vr {

  struct steam_app_t {
    std::string app_id;  ///< 十進位字串
    std::string name;
    std::filesystem::path install_dir;  ///< <收藏庫>/steamapps/common/<installdir>
    uint32_t state_flags = 0;
    std::string buildid;  ///< §VR-COMPAT：appmanifest 的 buildid（相容性紀錄以它分 build；沒有＝空）
    std::string image;  ///< librarycache 的直式封面（沒有就橫幅），都沒有＝空
  };

  /// Steam 根目錄的候選（照順序、未檢查存在）。xdg_data_home 空或不是絕對路徑時跳過那一項
  std::vector<std::filesystem::path> steam_root_candidates(const std::filesystem::path &home, const std::filesystem::path &xdg_data_home);
  /// 第一個有 steamapps/ 的候選，回 canonical 路徑（符號連結解開）；都沒有回空路徑
  std::filesystem::path find_steam_root(const std::filesystem::path &home, const std::filesystem::path &xdg_data_home);
  /// 同上，取這個行程的 HOME、XDG_DATA_HOME
  std::filesystem::path find_steam_root_from_env();

  /// libraryfolders.vdf 的內容 → 收藏庫根目錄（第一個一定是 steam_root；去重、解不開的內容只回 steam_root）
  std::vector<std::filesystem::path> parse_library_folders(std::string_view vdf_text, const std::filesystem::path &steam_root);

  /// appmanifest_*.acf 的內容（install_dir 先放 installdir 原字串，image 空）；不是 AppState、缺 appid 回 nullopt
  std::optional<steam_app_t> parse_app_manifest(std::string_view acf_text);

  /// StateFlags 第 2 位元（4）＝完整安裝（和 Windows 掃描器同一個判斷）
  inline bool app_fully_installed(uint32_t state_flags) {
    return (state_flags & 4u) != 0;
  }

  /// Steam 自己的工具（Proton、Steam Linux Runtime、Legacy Steam Runtime、Steamworks 共用元件、SteamVR）
  bool is_steam_tool(const steam_app_t &app);

  /// 解析 steamapps.vrmanifest 內容，回傳 appid → "VR"｜"openxr"
  std::map<std::string, std::string> parse_vr_manifest(std::string_view json_text);

  /// 讀 <steam_root>/config/steamapps.vrmanifest（讀不到或解析失敗回空 map）
  std::map<std::string, std::string> vr_manifest_app_ids(const std::filesystem::path &steam_root);

  /// librarycache 的圖：<appid>/<base>.jpg、<appid>/<雜湊>/<base>.jpg、<appid>_<base>.jpg，以及語系版 <base>_<語系>.jpg。
  /// 依 bases 順序找，同名多處取最新。找不到回空字串（同 Windows 掃描器的規則）
  std::string find_librarycache_image(const std::filesystem::path &librarycache, const std::string &app_id, std::initializer_list<const char *> bases);

  /// 掃整個 Steam（root 空＝回空）：只回完整安裝的，同一個 appid 只留第一個收藏庫的
  std::vector<steam_app_t> scan_steam_apps(const std::filesystem::path &steam_root);

}  // namespace platf::linux_vr
