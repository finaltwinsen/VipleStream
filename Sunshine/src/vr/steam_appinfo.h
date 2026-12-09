/**
 * @file src/vr/steam_appinfo.h
 * @brief Steam 二進位 appcache/appinfo.vdf（v28／v29）純邏輯解析器：只讀取指定 appid 的
 *        config/launch 項目並挑選最合適的 VR／OpenXR 執行檔，供 Windows 自動遊戲探測使用。
 *
 * 安全性原則（外部不可信檔案）：
 *   - 限制檔案總大小（kMaxAppinfoBytes = 128 MiB），拒絕超限輸入
 *   - 全程做無溢位邊界檢查，不信任任何長度／計數／偏移欄位
 *   - 限制 VDF 遞迴深度、節點數量、字串表數量與單一字串長度，防止爆棧或記憶體耗盡
 *   - 純函式、無 Windows／Boost 相依，Windows 與 Linux 皆可單元測試
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace vr::steam_appinfo {

  inline constexpr size_t kMaxAppinfoBytes = 128u << 20;  ///< appinfo.vdf 讀取上限（128 MiB）
  inline constexpr uint32_t kMagicV28 = 0x07564428u;
  inline constexpr uint32_t kMagicV29 = 0x07564429u;

  struct launch_entry_t {
    std::string executable;  ///< config/launch/<id>/executable（保留原字元）
    std::string type;        ///< 小寫（例 "openxr"、"vr"、"editor"、""）
    std::string oslist;      ///< 小寫（例 "windows"、""）
    std::string osarch;      ///< 小寫（例 "64"、""；整數型別亦轉成字串）
  };

  struct parse_result_t {
    bool ok = false;     ///< false＝格式錯誤、截斷或越界；檔格式正常但找不到 appid 時為 true 且 found=false
    bool found = false;  ///< true＝在檔案中找到指定 appid
    std::vector<launch_entry_t> launches;
  };

  struct selection_t {
    std::string executable;  ///< 選中的相對 exe 路徑（找不到為空）
    bool openxr = false;     ///< 選中項目的 type 為 "openxr"
  };

  /// 解析 appinfo.vdf 二進位內容，僅提取 target_appid 的 config/launch 各項。
  parse_result_t parse_app_launches(std::string_view bytes, uint32_t target_appid);

  /// 依規則從 launches 選取執行檔：
  ///   - oslist 為空或包含 "windows"
  ///   - osarch 為空或等於 "64"
  ///   - type 優先序：openxr > vr > 空（空僅在唯一一項時採用）
  selection_t select_vr_launch(const std::vector<launch_entry_t> &launches);

}  // namespace vr::steam_appinfo
