/**
 * @file tests/unit/test_vr_list_fresh.cpp
 * @brief §VR-LIST-FRESH：Steam 的狀態變了要不要重建 app 清單。純函式，不讀檔、不連網。
 */
#include "../tests_common.h"

#include <src/vr/vr_kind.h>
#include <src/vr/vr_list_fresh.h>

using vr::list_fresh::decide;
using vr::list_fresh::decision_e;
using vr::list_fresh::inputs_t;

namespace {
  /// 2026-12-01 的現場：server 啟動時桌球在 vrmanifest 裡，另一款純 VR 遊戲剛裝好、還不在
  inputs_t at_server_start() {
    inputs_t in;
    in.vr_manifest = {{"488310", "VR"}};
    in.installed = {"250820", "488310", "617290", "2897700"};
    return in;
  }
}  // namespace

TEST(VrListFresh, SameStateDoesNothing) {
  EXPECT_EQ(decide(at_server_start(), at_server_start()), decision_e::same);
  EXPECT_EQ(decide(inputs_t {}, inputs_t {}), decision_e::same);
}

TEST(VrListFresh, ManifestGainsAGameAfterSteamVrStarts) {
  // SteamVR 啟動後 Steam 重寫 vrmanifest，剛裝好的那一款出現了：要重建，它才會變成 VR 遊戲
  auto now = at_server_start();
  now.vr_manifest["2897700"] = "VR";
  EXPECT_EQ(decide(at_server_start(), now), decision_e::rebuild);
}

TEST(VrListFresh, StoreAnswerArrives) {
  // 背景查到商店分類是 VR Only（vrmanifest 還沒有它）：重建，清單才會把它列成 VR
  auto now = at_server_start();
  now.store_vr_only.insert("2897700");
  EXPECT_EQ(decide(at_server_start(), now), decision_e::rebuild);
}

TEST(VrListFresh, NewlyInstalledGame) {
  auto now = at_server_start();
  now.installed.insert("494150");
  EXPECT_EQ(decide(at_server_start(), now), decision_e::rebuild);
  // 移除遊戲也要重建
  auto fewer = at_server_start();
  fewer.installed.erase("617290");
  EXPECT_EQ(decide(at_server_start(), fewer), decision_e::rebuild);
}

TEST(VrListFresh, ManifestLaunchTypeChange) {
  auto now = at_server_start();
  now.vr_manifest["488310"] = "openxr";
  EXPECT_EQ(decide(at_server_start(), now), decision_e::rebuild);
}

TEST(VrListFresh, WholeManifestGoneIsTreatedAsUnreadable) {
  // Steam 正在重寫檔案、或主控台沒有人登入：整份讀不到。照著重建會把所有 VR 遊戲變成平面遊戲
  auto now = at_server_start();
  now.vr_manifest.clear();
  EXPECT_EQ(decide(at_server_start(), now), decision_e::unreadable);
  // 同時有別的變化也一樣先不動
  now.installed.insert("494150");
  EXPECT_EQ(decide(at_server_start(), now), decision_e::unreadable);
}

TEST(VrListFresh, WholeLibraryGoneIsTreatedAsUnreadable) {
  auto now = at_server_start();
  now.installed.clear();
  EXPECT_EQ(decide(at_server_start(), now), decision_e::unreadable);
}

TEST(VrListFresh, EmptyManifestFromTheStartIsNotUnreadable) {
  // 一開始就沒有 VR 遊戲的主機：之後裝了別的遊戲照常重建；第一款 VR 遊戲出現也照常重建
  inputs_t built;
  built.installed = {"617290"};
  auto now = built;
  now.installed.insert("1623730");
  EXPECT_EQ(decide(built, now), decision_e::rebuild);
  auto first_vr = built;
  first_vr.installed.insert("488310");
  first_vr.vr_manifest["488310"] = "VR";
  EXPECT_EQ(decide(built, first_vr), decision_e::rebuild);
}

TEST(VrListFresh, PartialManifestRemovalStillRebuilds) {
  // 少一款（解除安裝）不是讀不到
  inputs_t built = at_server_start();
  built.vr_manifest["2897700"] = "VR";
  auto now = built;
  now.vr_manifest.erase("2897700");
  now.installed.erase("2897700");
  EXPECT_EQ(decide(built, now), decision_e::rebuild);
}

TEST(VrListFresh, StoreCandidatesSkipManifestSteamVrAndBadIds) {
  const std::set<std::string> installed {"250820", "488310", "617290", "2897700", "", "abc", "12345678901"};
  const std::map<std::string, std::string> manifest {{"488310", "VR"}};
  const auto c = vr::list_fresh::store_candidates(installed, manifest);
  EXPECT_EQ(c, (std::set<std::string> {"617290", "2897700"}));
  EXPECT_TRUE(vr::list_fresh::store_candidates({}, manifest).empty());
}

TEST(VrListFresh, NumericAppId) {
  EXPECT_TRUE(vr::list_fresh::numeric_app_id("1"));
  EXPECT_TRUE(vr::list_fresh::numeric_app_id("4294967295"));
  EXPECT_FALSE(vr::list_fresh::numeric_app_id(""));
  EXPECT_FALSE(vr::list_fresh::numeric_app_id("12345678901"));
  EXPECT_FALSE(vr::list_fresh::numeric_app_id("12a"));
  EXPECT_FALSE(vr::list_fresh::numeric_app_id("-1"));
}

TEST(VrListFresh, StoreOnlyEntryIsRungameidWithoutPadOverride) {
  // 商店說 VR Only 才列成 VR 的項目
  EXPECT_TRUE(vr::list_fresh::store_only_entry("steam://rungameid/2897700", ""));
  // 使用者設的 vr_shortcuts：同樣是 rungameid，但一定有手把覆寫
  EXPECT_FALSE(vr::list_fresh::store_only_entry("steam://rungameid/1623730", "auto"));
  EXPECT_FALSE(vr::list_fresh::store_only_entry("steam://rungameid/1623730", "xbox"));
  // vrmanifest 裡的遊戲、平面遊戲
  EXPECT_FALSE(vr::list_fresh::store_only_entry("steam://launch/488310/VR", ""));
  EXPECT_FALSE(vr::list_fresh::store_only_entry("", ""));
}

TEST(VrListFresh, StoreOnlyEntryClassifiesAsVrOnly) {
  // applist 的組法：rungameid 網址讓 vr_shortcut 也是 true；vr_store_only 要讓結果是 only 而不是 optional。
  // 12-01 的那一款如果當時這樣分類，頭盔就不會用平面方式開它
  const std::string url = "steam://rungameid/2897700";
  const std::string pad;
  vr::kind::facts_t facts;
  facts.vr_manifest = url.rfind("steam://launch/", 0) == 0;
  facts.vr_shortcut = !pad.empty() || url.rfind("steam://rungameid/", 0) == 0;
  facts.vr_store_only = !facts.vr_manifest && vr::list_fresh::store_only_entry(url, pad);
  EXPECT_EQ(vr::kind::classify(facts), vr::kind::result_e::only);

  // 使用者的 shortcut（UEVR 之類的平面遊戲）維持 optional
  vr::kind::facts_t shortcut;
  shortcut.vr_shortcut = true;
  shortcut.vr_store_only = vr::list_fresh::store_only_entry("steam://rungameid/1623730", "auto");
  EXPECT_EQ(vr::kind::classify(shortcut), vr::kind::result_e::optional);
}

TEST(VrListFresh, EntryKindCoversEverySource) {
  using vr::kind::cat54_e;
  using vr::kind::result_e;
  using vr::list_fresh::entry_kind;
  // SteamVR Home、VR Network Test
  EXPECT_EQ(entry_kind(true, "", "", cat54_e::unknown), result_e::only);
  // vrmanifest：看商店分類 54；還沒查到先當 optional
  EXPECT_EQ(entry_kind(false, "steam://launch/488310/VR", "", cat54_e::yes), result_e::only);
  EXPECT_EQ(entry_kind(false, "steam://launch/488310/openxr", "", cat54_e::no), result_e::optional);
  EXPECT_EQ(entry_kind(false, "steam://launch/488310/VR", "", cat54_e::unknown), result_e::optional);
  // vrmanifest 裡又被設成 shortcut（有手把覆寫）：照 manifest 的規則
  EXPECT_EQ(entry_kind(false, "steam://launch/488310/VR", "xbox", cat54_e::yes), result_e::only);
  // 只靠商店認出來的（還沒進 vrmanifest）：不看 cat54 參數
  EXPECT_EQ(entry_kind(false, "steam://rungameid/2897700", "", cat54_e::unknown), result_e::only);
  EXPECT_EQ(entry_kind(false, "steam://rungameid/2897700", "", cat54_e::no), result_e::only);
  // 使用者的 vr_shortcuts（UEVR 之類的平面遊戲）
  EXPECT_EQ(entry_kind(false, "steam://rungameid/1623730", "auto", cat54_e::unknown), result_e::optional);
  // 平面遊戲、手動加的 app
  EXPECT_EQ(entry_kind(false, "", "", cat54_e::unknown), result_e::flat);
  EXPECT_EQ(entry_kind(false, "", "", cat54_e::yes), result_e::flat);
}

TEST(VrListFresh, FlatListAndFlatLaunchBlockTheSameEntries) {
  // 使用者 2026-12-05：平面清單不列純 VR 遊戲、平面 /launch 也不能啟動它。兩種來源（vrmanifest＋分類 54、只靠商店）都擋
  using vr::kind::cat54_e;
  using vr::list_fresh::entry_kind;
  using vr::list_fresh::flat_blocked;
  EXPECT_TRUE(flat_blocked(entry_kind(false, "steam://launch/488310/VR", "", cat54_e::yes)));
  EXPECT_TRUE(flat_blocked(entry_kind(false, "steam://rungameid/2897700", "", cat54_e::unknown)));
  EXPECT_TRUE(flat_blocked(entry_kind(true, "", "", cat54_e::unknown)));
  // 兩種都能玩的、分類還沒查到的、使用者的 shortcut、平面遊戲：照常
  EXPECT_FALSE(flat_blocked(entry_kind(false, "steam://launch/494150/VR", "", cat54_e::no)));
  EXPECT_FALSE(flat_blocked(entry_kind(false, "steam://launch/494150/VR", "", cat54_e::unknown)));
  EXPECT_FALSE(flat_blocked(entry_kind(false, "steam://rungameid/1623730", "vr", cat54_e::unknown)));
  EXPECT_FALSE(flat_blocked(entry_kind(false, "", "", cat54_e::unknown)));
  // vr_pcvr 沒開：process.cpp 不標 VR 欄位，每一筆都長得像平面遊戲，不藏也不擋
  EXPECT_FALSE(flat_blocked(entry_kind(false, "", "", cat54_e::yes)));
}

TEST(VrListFresh, FlatLaunchAndFlatResumeShareOneRule) {
  // 2026-12-06：平面 /resume 接手一個還在跑的純 VR 遊戲，和平面 /launch 啟動它一樣要拒絕。nvhttp 兩處都呼叫這一個
  using vr::list_fresh::flat_request_blocked;
  const std::optional<bool> unknown;
  // vrmanifest 的遊戲：商店快取說 VR Only 才擋；說不是、或還沒查到就放行
  EXPECT_TRUE(flat_request_blocked(false, "steam://launch/488310/VR", "", true));
  EXPECT_FALSE(flat_request_blocked(false, "steam://launch/494150/VR", "", false));
  EXPECT_FALSE(flat_request_blocked(false, "steam://launch/494150/openxr", "", unknown));
  // 只靠商店認出來的（還沒進 vrmanifest）：不管快取這時讀到什麼都擋
  EXPECT_TRUE(flat_request_blocked(false, "steam://rungameid/2897700", "", unknown));
  EXPECT_TRUE(flat_request_blocked(false, "steam://rungameid/2897700", "", false));
  // 使用者的 vr_shortcuts（UEVR 之類的平面遊戲）：商店快取不看，不擋
  EXPECT_FALSE(flat_request_blocked(false, "steam://rungameid/1623730", "auto", true));
  // SteamVR Home、VR Network Test
  EXPECT_TRUE(flat_request_blocked(true, "", "", unknown));
  // 平面遊戲、手動加的 app、vr_pcvr 沒開時的每一筆（沒有 VR 網址）
  EXPECT_FALSE(flat_request_blocked(false, "", "", unknown));
  EXPECT_FALSE(flat_request_blocked(false, "", "", true));
  // 和清單藏不藏的規則逐筆相同
  using vr::kind::cat54_e;
  using vr::list_fresh::entry_kind;
  using vr::list_fresh::flat_blocked;
  EXPECT_EQ(flat_request_blocked(false, "steam://launch/488310/VR", "xbox", true), flat_blocked(entry_kind(false, "steam://launch/488310/VR", "xbox", cat54_e::yes)));
  EXPECT_EQ(flat_request_blocked(false, "steam://launch/488310/VR", "", unknown), flat_blocked(entry_kind(false, "steam://launch/488310/VR", "", cat54_e::unknown)));
}

TEST(VrListFresh, DescribeCountsAndNamesTheFirstChange) {
  auto now = at_server_start();
  now.vr_manifest["2897700"] = "VR";
  EXPECT_EQ(vr::list_fresh::describe(at_server_start(), now), "vrManifest +1/-0 installed +0/-0 storeVrOnly +0/-0 first=2897700");

  auto store = at_server_start();
  store.store_vr_only.insert("2897700");
  auto later = store;
  later.store_vr_only.clear();
  later.vr_manifest["2897700"] = "VR";
  later.installed.insert("494150");
  EXPECT_EQ(vr::list_fresh::describe(store, later), "vrManifest +1/-0 installed +1/-0 storeVrOnly +0/-1 first=2897700");

  EXPECT_EQ(vr::list_fresh::describe(at_server_start(), at_server_start()), "vrManifest +0/-0 installed +0/-0 storeVrOnly +0/-0");
}

TEST(VrListFresh, TrimAppNameHandlesAsciiNbspAndFullWidth) {
  using vr::list_fresh::trim_app_name;
  EXPECT_EQ(trim_app_name("Dance Dash "), "Dance Dash");
  EXPECT_EQ(trim_app_name("  \t\r\nDance Dash \v\f "), "Dance Dash");
  EXPECT_EQ(trim_app_name("\xC2\xA0" "Dance Dash\xC2\xA0"), "Dance Dash");
  EXPECT_EQ(trim_app_name("\xE3\x80\x80" "Dance Dash\xE3\x80\x80"), "Dance Dash");
  EXPECT_EQ(trim_app_name("\xEF\xBB\xBF \xC2\xA0\xE2\x80\xAF測試 遊戲\xE3\x80\x80\xE2\x80\x8B "), "測試 遊戲");
  EXPECT_EQ(trim_app_name("   \xC2\xA0\xE3\x80\x80  "), "");
  EXPECT_EQ(trim_app_name(""), "");
}

TEST(VrListFresh, SteamToolsExcludeLegacySteamRuntimeCaseInsensitively) {
  using vr::list_fresh::is_steam_tool;
  EXPECT_TRUE(is_steam_tool("4690330", "Legacy Steam Runtime"));
  EXPECT_TRUE(is_steam_tool("4690330", "legacy steam runtime (sniper)"));
  EXPECT_TRUE(is_steam_tool("1493710", "Proton Experimental"));
  EXPECT_TRUE(is_steam_tool("1628350", "Steam Linux Runtime 3.0 (sniper)"));
  EXPECT_TRUE(is_steam_tool("228980", "Steamworks Common Redistributables"));
  EXPECT_TRUE(is_steam_tool("250820", "SteamVR"));
  EXPECT_FALSE(is_steam_tool("488310", "Eleven Table Tennis"));
  EXPECT_FALSE(is_steam_tool("494150", "The Thrill of the Fight"));
}

TEST(VrListFresh, LinuxVrListRejectsStoreLookupMissUnlessOtherEvidenceExists) {
  using vr::list_fresh::linux_vr_decide;
  using vr::list_fresh::linux_vr_decision_e;

  // 商店查不到（store_vr = false）且無其他 VR 證據 → 不算 VR（不再因預設 tracked=true 混進清單）
  EXPECT_EQ(linux_vr_decide({false, false, false, false}), linux_vr_decision_e::exclude);
  // 還沒查到（nullopt）且無其他證據 → 等待補查
  EXPECT_EQ(linux_vr_decide({false, false, false, std::nullopt}), linux_vr_decision_e::wait_store);
  // 商店有明確 VR 分類 → 列入
  EXPECT_EQ(linux_vr_decide({false, false, false, true}), linux_vr_decision_e::include);
  // 商店查不到或還沒查到，但有 vrmanifest 或 vr_shortcuts 證據 → 列入（已知 VR 遊戲不掉出清單）
  EXPECT_EQ(linux_vr_decide({false, true, false, false}), linux_vr_decision_e::include);
  EXPECT_EQ(linux_vr_decide({false, false, true, false}), linux_vr_decision_e::include);
  EXPECT_EQ(linux_vr_decide({false, true, false, std::nullopt}), linux_vr_decision_e::include);
  EXPECT_EQ(linux_vr_decide({false, false, true, std::nullopt}), linux_vr_decision_e::include);
  // Steam 工具即使有其他旗標仍一律排除
  EXPECT_EQ(linux_vr_decide({true, true, true, true}), linux_vr_decision_e::exclude);
}

// 開機沒人登入時讀不到各語言名稱，之後讀到了要重建一次
TEST(VrListFresh, FirstLocalizedNamesRebuildOnce) {
  vr::list_fresh::inputs_t built;
  built.installed = {"620"};
  auto now = built;
  EXPECT_EQ(vr::list_fresh::decide(built, now), vr::list_fresh::decision_e::same);
  now.has_loc_names = true;
  EXPECT_EQ(vr::list_fresh::decide(built, now), vr::list_fresh::decision_e::rebuild);
}
