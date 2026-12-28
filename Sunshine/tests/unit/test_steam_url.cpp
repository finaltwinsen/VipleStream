/**
 * @file tests/unit/test_steam_url.cpp
 * @brief §NO-STEAM：主機沒有裝 Steam 時，哪些項目不列（src/steam_url.h）。
 *
 * 這個檔刻意不 include ../tests_common.h：受測的標頭只用標準函式庫，可以脫離整個 server 單獨編譯。
 */
#include <gtest/gtest.h>

#include <src/steam_url.h>

using viple::steam::app_needs_steam;
using viple::steam::is_steam_url;

TEST(SteamUrl, RecognisesOnlyTheUrlItself) {
  EXPECT_TRUE(is_steam_url("steam://open/bigpicture"));
  EXPECT_TRUE(is_steam_url("  \"Steam://rungameid/570\""));
  EXPECT_FALSE(is_steam_url("C:\\Tools\\launcher.exe steam://rungameid/570"));
  EXPECT_FALSE(is_steam_url("C:\\Program Files (x86)\\Steam\\steam.exe -bigpicture"));
  EXPECT_FALSE(is_steam_url("steam:/"));
  EXPECT_FALSE(is_steam_url(""));
}

TEST(SteamUrl, TheDefaultBigPictureEntryNeedsSteam) {
  EXPECT_TRUE(app_needs_steam("steam://open/bigpicture", {}));
  // 舊版的預設清單寫在 detached
  EXPECT_TRUE(app_needs_steam("", {"steam://open/bigpicture"}));
}

TEST(SteamUrl, EverythingElseStaysListed) {
  EXPECT_FALSE(app_needs_steam("", {}));  // Desktop
  EXPECT_FALSE(app_needs_steam("notepad.exe", {"steam://open/bigpicture"}));
  EXPECT_FALSE(app_needs_steam("", {"steam://open/bigpicture", "C:\\Tools\\overlay.exe"}));
}
