/**
 * @file src/vr/vr_storecats.h
 * @brief §VR-PADMODE／§VR-UNIFY：Steam 商店分類快取（同一份 appdata/vr_padmode.json）。
 *
 * 一次請求同時看分類 52（Tracked Controller Support）與 54（VR Only，數字需實測，見 vr_kind.h）。
 * 讀取端只碰記憶體與檔案。沒有快取就回傳未知，並把這款排進背景佇列；不可以在 /applist 的執行緒上同步連網。
 * 舊快取只有 tracked、沒有 vrOnly 時，tracked 仍可用，vr_only() 視為未知並排一次補查。
 */
#pragma once

#include <optional>
#include <string>

namespace vr::storecats {

  /// 1～10 位數字。空字串與非數字都不是 Steam appid
  bool app_id_ok(const std::string &appid);

  /// 分類 52。nullopt＝還不知道（已排背景查詢）。非數字的 appid 不在這裡處理（呼叫端維持舊行為）
  std::optional<bool> tracked(const std::string &appid);

  /**
   * @brief 分類 54（VR Only）。
   * @param background §VR-LIST-FRESH：true＝不急（整個收藏庫逐款補查）。排在一般查詢後面，而且兩次之間至少隔
   *        k_background_gap_ms，收藏庫很大時才不會撞到商店的請求上限。
   * @return true／false＝快取知道；nullopt＝未知（舊快取沒有這個欄位、或尚未查到），已排背景補查。
   *         非數字的 appid 回 false，不連網。
   */
  std::optional<bool> vr_only(const std::string &appid, bool background = false);

  /// §VR-LIST-FRESH：同 vr_only()，但只讀快取、不排查詢（建 app 清單時用）
  std::optional<bool> vr_only_cached(const std::string &appid);

  /**
   * @brief §VR-LINUX-STEAM：商店明確標示為 VR 遊戲（分類 52 Tracked Controller Support、53 VR Supported 或 54 VR Only）。
   * @return true＝商店有 VR 分類；false＝商店查不到或無 VR 分類；nullopt＝尚未查到（或舊快取缺此欄），已排背景查詢。
   */
  std::optional<bool> store_vr(const std::string &appid, bool background = false);

  /// 手動手把選擇（與商店快取同一個檔的 "manual"）
  std::optional<bool> manual_override(const std::string &key);
  void set_manual_override(const std::string &key, bool pad);

}  // namespace vr::storecats
