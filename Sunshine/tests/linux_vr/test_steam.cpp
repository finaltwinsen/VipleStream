/**
 * @file tests/linux_vr/test_steam.cpp
 * @brief §VR-LINUX-STEAM：Steam 根目錄（含符號連結）、libraryfolders.vdf（新舊格式、多收藏庫）、appmanifest
 *        （StateFlags 不完整）、librarycache 封面。以暫存目錄當家目錄，不碰真的 Steam。
 */
#include "src/platform/linux/vr_linux_steam.h"

#include "src/vr/steam_appinfo.h"  // §LOCNAMES：合成 appinfo 測試檔用魔術數字常數

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace platf::linux_vr;
namespace fs = std::filesystem;

namespace {
  struct TempDir {
    fs::path root;

    TempDir() {
      static int n = 0;
      root = fs::temp_directory_path() / ("viple-steam-" + std::to_string(getpid()) + "-" + std::to_string(++n));
      fs::remove_all(root);
      fs::create_directories(root);
      root = fs::canonical(root);
    }

    ~TempDir() {
      std::error_code ec;
      fs::remove_all(root, ec);
    }
  };

  void put(const fs::path &p, const std::string &s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
  }

  std::string acf(const std::string &appid, const std::string &name, const std::string &dir, const std::string &flags) {
    return "\"AppState\"\n{\n\t\"appid\"\t\t\"" + appid + "\"\n\t\"Universe\"\t\t\"1\"\n\t\"name\"\t\t\"" + name + "\"\n\t\"StateFlags\"\t\t\"" + flags +
           "\"\n\t\"installdir\"\t\t\"" + dir + "\"\n\t\"UserConfig\"\n\t{\n\t\t\"language\"\t\t\"english\"\n\t}\n}\n";
  }

  // §LOCNAMES：合成一份 v28 appinfo.vdf（單一款、給 name_localized 用）
  void put_u32(std::string &out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8) & 0xFFu));
    out.push_back(static_cast<char>((v >> 16) & 0xFFu));
    out.push_back(static_cast<char>((v >> 24) & 0xFFu));
  }

  std::string appinfo_v28(uint32_t appid, const std::vector<std::pair<std::string, std::string>> &localized) {
    std::string buf;
    const auto cstr = [&](std::string_view s) {
      buf.append(s);
      buf.push_back('\0');
    };
    const auto begin = [&](std::string_view k) {
      buf.push_back('\x00');
      cstr(k);
    };
    const auto str = [&](std::string_view k, std::string_view v) {
      buf.push_back('\x01');
      cstr(k);
      cstr(v);
    };
    begin("appinfo");
    buf.push_back('\x02');
    cstr("appid");
    put_u32(buf, appid);
    begin("common");
    begin("name_localized");
    for (const auto &[lang, name] : localized) {
      str(lang, name);
    }
    buf.push_back('\x08');  // name_localized
    buf.push_back('\x08');  // common
    buf.push_back('\x08');  // appinfo
    buf.push_back('\x08');  // root
    std::string out;
    put_u32(out, vr::steam_appinfo::kMagicV28);
    put_u32(out, 1);
    put_u32(out, appid);
    put_u32(out, static_cast<uint32_t>(60 + buf.size()));
    out.append(60, '\0');
    out += buf;
    put_u32(out, 0);  // EOF sentinel
    return out;
  }

  // §LOCNAMES：合成一小片 v30 分片（單一款，鍵是分片字串表索引）
  std::string appinfo_v30_one(uint32_t appid, const std::vector<std::pair<std::string, std::string>> &localized) {
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    std::string buf;
    const auto idx = [&](std::string_view s) {
      const std::string key(s);
      const auto [it, inserted] = str_idx.emplace(key, static_cast<uint32_t>(strings.size()));
      if (inserted) {
        strings.push_back(key);
      }
      return it->second;
    };
    const auto begin = [&](std::string_view k) {
      buf.push_back('\x00');
      put_u32(buf, idx(k));
    };
    const auto str = [&](std::string_view k, std::string_view v) {
      buf.push_back('\x01');
      put_u32(buf, idx(k));
      buf.append(v);
      buf.push_back('\0');
    };
    begin("appinfo");
    buf.push_back('\x02');
    put_u32(buf, idx("appid"));
    put_u32(buf, appid);
    begin("common");
    str("name", "Eleven Table Tennis");
    begin("name_localized");
    for (const auto &[lang, name] : localized) {
      str(lang, name);
    }
    buf.push_back('\x08');
    buf.push_back('\x08');
    buf.push_back('\x08');
    buf.push_back('\x08');

    std::string strtab;
    for (const auto &s : strings) {
      strtab += s;
      strtab.push_back('\0');
    }
    std::string data(20, '\x5a');
    data += buf;
    std::string index;
    put_u32(index, appid);
    put_u32(index, 0);
    put_u32(index, static_cast<uint32_t>(data.size()));
    put_u32(index, 64);
    index.append(64, '\0');
    std::string out;
    put_u32(out, vr::steam_appinfo::kMagicV30);
    put_u32(out, 1);
    put_u32(out, 0x3f);
    put_u32(out, 256);
    put_u32(out, 1);
    put_u32(out, static_cast<uint32_t>(index.size()));
    put_u32(out, static_cast<uint32_t>(strings.size()));
    put_u32(out, static_cast<uint32_t>(strtab.size()));
    put_u32(out, static_cast<uint32_t>(data.size()));
    put_u32(out, 0x11223344u);
    put_u32(out, 0x55667788u);
    return out + index + strtab + data;
  }
}  // namespace

TEST(LinuxSteam, RootCandidatesOrder) {
  const auto c = steam_root_candidates("/home/u", "/data/xdg");
  ASSERT_EQ(c.size(), 4u);
  EXPECT_EQ(c[0], fs::path("/data/xdg/Steam"));
  EXPECT_EQ(c[1], fs::path("/home/u/.local/share/Steam"));
  EXPECT_EQ(c[2], fs::path("/home/u/.steam/steam"));
  EXPECT_EQ(c[3], fs::path("/home/u/.steam/root"));
  // XDG_DATA_HOME 不是絕對路徑：照規範忽略
  EXPECT_EQ(steam_root_candidates("/home/u", "relative").size(), 3u);
  EXPECT_EQ(steam_root_candidates("/home/u", "").size(), 3u);
}

TEST(LinuxSteam, RootThroughSymlink) {
  TempDir t;
  const fs::path home = t.root / "home";
  const fs::path real = t.root / "games" / "SteamReal";
  fs::create_directories(real / "steamapps");
  fs::create_directories(home / ".steam");
  fs::create_symlink(real, home / ".steam" / "steam");
  // ~/.local/share/Steam 不存在：退到 ~/.steam/steam（符號連結），回解開後的真實路徑
  EXPECT_EQ(find_steam_root(home, ""), real);
  // ~/.local/share/Steam 存在但沒有 steamapps：不算
  fs::create_directories(home / ".local" / "share" / "Steam");
  EXPECT_EQ(find_steam_root(home, ""), real);
  // 有 steamapps 就優先
  fs::create_directories(home / ".local" / "share" / "Steam" / "steamapps");
  EXPECT_EQ(find_steam_root(home, ""), home / ".local" / "share" / "Steam");
  // 都沒有
  EXPECT_TRUE(find_steam_root(t.root / "nobody", "").empty());
}

TEST(LinuxSteam, LibraryFoldersNewFormat) {
  TempDir t;
  const fs::path root = t.root / "Steam";
  const fs::path lib2 = t.root / "mnt" / "SteamLibrary";
  fs::create_directories(root);
  fs::create_directories(lib2);
  const std::string vdf = "\"libraryfolders\"\n{\n"
                          "\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + root.string() + "\"\n\t\t\"label\"\t\t\"\"\n\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"1\"\n\t\t}\n\t}\n"
                          "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + lib2.string() + "\"\n\t\t\"apps\"\n\t\t{\n\t\t}\n\t}\n"
                          "\t\"2\"\n\t{\n\t\t\"path\"\t\t\"relative/ignored\"\n\t}\n"
                          "}\n";
  const auto libs = parse_library_folders(vdf, root);
  ASSERT_EQ(libs.size(), 2u);
  EXPECT_EQ(libs[0], root);  // 根目錄一定在第一個、重複的不再列
  EXPECT_EQ(libs[1], lib2);
}

TEST(LinuxSteam, LibraryFoldersOldFormatAndGarbage) {
  TempDir t;
  const fs::path root = t.root / "Steam";
  const fs::path lib2 = t.root / "old";
  fs::create_directories(root);
  fs::create_directories(lib2);
  const std::string vdf = "\"LibraryFolders\"\n{\n\t\"TimeNextStatsReport\"\t\t\"123\"\n\t\"ContentStatsID\"\t\t\"-1\"\n\t\"1\"\t\t\"" + lib2.string() + "\"\n}\n";
  const auto libs = parse_library_folders(vdf, root);
  ASSERT_EQ(libs.size(), 2u);
  EXPECT_EQ(libs[1], lib2);
  // 壞掉的內容：只有根目錄
  const auto bad = parse_library_folders("\"libraryfolders\" { \"0\" { \"path\" ", root);
  ASSERT_EQ(bad.size(), 1u);
  EXPECT_EQ(bad[0], root);
}

TEST(LinuxSteam, AppManifest) {
  const auto a = parse_app_manifest(acf("488310", "Eleven Table Tennis", "Eleven Table Tennis VR", "4"));
  ASSERT_TRUE(a);
  EXPECT_EQ(a->app_id, "488310");
  EXPECT_EQ(a->name, "Eleven Table Tennis");
  const auto trimmed = parse_app_manifest(acf("2005050", " \xC2\xA0" "Dance Dash \xE3\x80\x80", "Dance Dash", "4"));
  ASSERT_TRUE(trimmed);
  EXPECT_EQ(trimmed->name, "Dance Dash");
  EXPECT_EQ(a->install_dir, fs::path("Eleven Table Tennis VR"));
  EXPECT_EQ(a->state_flags, 4u);
  EXPECT_TRUE(app_fully_installed(a->state_flags));
  // 下載中（1026＝1024|2）、更新中但已安裝（6＝4|2）
  EXPECT_FALSE(app_fully_installed(parse_app_manifest(acf("1", "x", "x", "1026"))->state_flags));
  EXPECT_TRUE(app_fully_installed(parse_app_manifest(acf("1", "x", "x", "6"))->state_flags));
  // 非數字的 StateFlags 當 0；缺 appid、不是 AppState 都不算
  EXPECT_EQ(parse_app_manifest(acf("1", "x", "x", "abc"))->state_flags, 0u);
  EXPECT_FALSE(parse_app_manifest(acf("", "x", "x", "4")));
  EXPECT_FALSE(parse_app_manifest(acf("12ab", "x", "x", "4")));
  EXPECT_FALSE(parse_app_manifest("\"Other\" { \"appid\" \"1\" }"));
  EXPECT_FALSE(parse_app_manifest("not vdf at all {"));
}

TEST(LinuxSteam, SteamTools) {
  auto app = [](const char *id, const char *name) {
    steam_app_t a;
    a.app_id = id;
    a.name = name;
    return a;
  };
  EXPECT_TRUE(is_steam_tool(app("1493710", "Proton Experimental")));
  EXPECT_TRUE(is_steam_tool(app("2805730", "Proton 9.0")));
  EXPECT_TRUE(is_steam_tool(app("1628350", "Steam Linux Runtime 3.0 (sniper)")));
  EXPECT_TRUE(is_steam_tool(app("228980", "Steamworks Common Redistributables")));
  EXPECT_TRUE(is_steam_tool(app("250820", "SteamVR")));
  EXPECT_TRUE(is_steam_tool(app("4690330", "Legacy Steam Runtime")));
  EXPECT_TRUE(is_steam_tool(app("4690330", "LEGACY STEAM RUNTIME 1.0")));
  EXPECT_FALSE(is_steam_tool(app("488310", "Eleven Table Tennis")));
  EXPECT_FALSE(is_steam_tool(app("494150", "The Thrill of the Fight")));
}

TEST(LinuxSteam, SelectFlatGamesRules) {
  auto app = [](const std::string &id, const std::string &name, const std::string &dir = "") {
    steam_app_t a;
    a.app_id = id;
    a.name = name;
    a.install_dir = fs::path("/games/Steam/steamapps/common") / (dir.empty() ? name : dir);
    a.image = "/cache/" + id + ".jpg";
    a.state_flags = 4;
    return a;
  };
  const std::vector<steam_app_t> scanned {
    app("10", "  Portal 2  ", "Portal 2"),
    app("20", "Waybound"),
    app("30", "My Game"),
    app("40", "Half-Life"),
    app("41", "VR Only Game"),
    app("42", "Optional VR"),
    app("50", "   "),
    app("1493710", "Proton Experimental"),
    app("250820", "SteamVR"),
  };
  const std::set<std::string> vr_listed {"20", "50"};
  const std::map<std::string, std::optional<bool>> vr_only {
    {"41", true},
    {"42", false},
    {"40", std::nullopt},
  };
  const std::set<std::string> manual {"my game", "PORTAL 2"};

  // VR 清單開著：VR 清單有的 20 不再列平面；工具、手動同名、VR Only、空名稱都不列
  const auto on = select_flat_steam_games(scanned, vr_listed, vr_only, manual);
  ASSERT_EQ(on.apps.size(), 2u);
  EXPECT_EQ(on.apps[0].app_id, "40");  // 商店未知（nullopt）照列
  EXPECT_EQ(on.apps[1].app_id, "42");  // VR Supported（非 Only）照列
  EXPECT_EQ(on.apps[0].name, "Half-Life");
  EXPECT_EQ(on.apps[0].image, "/cache/40.jpg");
  EXPECT_EQ(on.apps[0].install_dir, fs::path("/games/Steam/steamapps/common") / "Half-Life");
  EXPECT_EQ(on.skipped_empty_name, 1u);
  EXPECT_EQ(on.skipped_steam_tool, 2u);
  EXPECT_EQ(on.skipped_manual_name, 2u);
  EXPECT_EQ(on.skipped_vr_listed, 1u);
  EXPECT_EQ(on.skipped_vr_only, 1u);
  EXPECT_EQ(on.skipped_total(), 7u);
}

TEST(LinuxSteam, SelectFlatGamesWhenVrListOff) {
  auto app = [](const char *id, const char *name) {
    steam_app_t a;
    a.app_id = id;
    a.name = name;
    return a;
  };
  const std::vector<steam_app_t> scanned {
    app("20", "Waybound"),
    app("41", "VR Only Game"),
    app("42", "Optional VR"),
  };
  const std::map<std::string, std::optional<bool>> vr_only {{"41", true}, {"42", false}};
  // VR 清單關著：不在 VR 清單的照一般列，只有商店說 VR Only 的不列
  const auto off = select_flat_steam_games(scanned, {}, vr_only, {});
  ASSERT_EQ(off.apps.size(), 2u);
  EXPECT_EQ(off.apps[0].app_id, "20");
  EXPECT_EQ(off.apps[1].app_id, "42");
  EXPECT_EQ(off.skipped_vr_only, 1u);
  EXPECT_EQ(off.skipped_vr_listed, 0u);
  // 名稱前後空白去除、沒有手動 app 時全部照規則
  const std::vector<steam_app_t> one {app("10", "  Portal 2  ")};
  const auto trimmed = select_flat_steam_games(one, {}, {}, {});
  ASSERT_EQ(trimmed.apps.size(), 1u);
  EXPECT_EQ(trimmed.apps[0].name, "Portal 2");
}

TEST(LinuxSteam, ParseVrManifestAppIds) {
  const char *manifest = R"({
    "applications": [
      {"app_key": "steam.app.488310", "url": "steam://launch/488310/VR"},
      {"app_key": "steam.app.546560", "url": "steam://launch/546560/openxr"},
      {"app_key": "steam.app.250820", "url": "steam://rungameid/250820"},
      {"app_key": "steam.app.100", "url": "steam://launch/200/VR"}
    ]
  })";
  const auto ids = parse_vr_manifest(manifest);
  EXPECT_EQ(ids.size(), 2u);
  EXPECT_EQ(ids.at("488310"), "VR");
  EXPECT_EQ(ids.at("546560"), "openxr");
  EXPECT_TRUE(parse_vr_manifest("not json").empty());
}

TEST(LinuxSteam, ScanMultipleLibraries) {
  TempDir t;
  const fs::path home = t.root / "home";
  const fs::path real = t.root / "data" / "Steam";
  const fs::path lib2 = t.root / "mnt" / "SteamLibrary";
  fs::create_directories(home / ".steam");
  fs::create_symlink(real, home / ".steam" / "steam");
  put(real / "steamapps" / "libraryfolders.vdf",
      "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + real.string() + "\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + lib2.string() + "\"\n\t}\n}\n");
  put(real / "steamapps" / "appmanifest_488310.acf", acf("488310", "Eleven Table Tennis", "Eleven Table Tennis VR", "4"));
  put(real / "steamapps" / "appmanifest_1493710.acf", acf("1493710", "Proton Experimental", "Proton - Experimental", "4"));
  put(real / "steamapps" / "appmanifest_7.acf.tmp", acf("7", "temp file", "t", "4"));  // 不是 .acf
  put(lib2 / "steamapps" / "appmanifest_494150.acf", acf("494150", "The Thrill of the Fight", "ThrillOfTheFight", "4"));
  put(lib2 / "steamapps" / "appmanifest_620980.acf", acf("620980", "Beat Saber", "Beat Saber", "1026"));  // 還在下載
  put(lib2 / "steamapps" / "appmanifest_488310.acf", acf("488310", "dup", "dup", "4"));  // 同一個 appid：留第一個收藏庫的
  // 封面：新格式（雜湊子資料夾）與舊平面格式
  put(real / "appcache" / "librarycache" / "488310" / "0123abcd" / "library_600x900.jpg", "x");
  put(real / "appcache" / "librarycache" / "494150_header.jpg", "x");

  const fs::path root = find_steam_root(home, "");
  ASSERT_EQ(root, real);
  const auto apps = scan_steam_apps(root);
  ASSERT_EQ(apps.size(), 3u);  // 488310、1493710（工具由呼叫端排除）、494150
  const steam_app_t *tt = nullptr, *thrill = nullptr;
  for (const auto &a : apps) {
    if (a.app_id == "488310") tt = &a;
    if (a.app_id == "494150") thrill = &a;
    EXPECT_NE(a.app_id, "620980");
    EXPECT_NE(a.app_id, "7");
  }
  ASSERT_NE(tt, nullptr);
  ASSERT_NE(thrill, nullptr);
  EXPECT_EQ(tt->name, "Eleven Table Tennis");
  EXPECT_EQ(tt->install_dir, real / "steamapps" / "common" / "Eleven Table Tennis VR");
  EXPECT_EQ(tt->image, (real / "appcache" / "librarycache" / "488310" / "0123abcd" / "library_600x900.jpg").string());
  EXPECT_EQ(thrill->install_dir, lib2 / "steamapps" / "common" / "ThrillOfTheFight");
  EXPECT_EQ(thrill->image, (real / "appcache" / "librarycache" / "494150_header.jpg").string());  // 沒有直式封面就用橫幅
}

TEST(LinuxSteam, ScanWithoutLibraryFoldersFile) {
  TempDir t;
  const fs::path root = t.root / "Steam";
  put(root / "steamapps" / "appmanifest_488310.acf", acf("488310", "Eleven Table Tennis", "E", "4"));
  const auto apps = scan_steam_apps(root);
  ASSERT_EQ(apps.size(), 1u);
  EXPECT_TRUE(apps[0].image.empty());
  EXPECT_TRUE(scan_steam_apps(fs::path()).empty());
}

TEST(LinuxSteam, LibraryCacheLocalizedAndNewest) {
  TempDir t;
  const fs::path lc = t.root / "librarycache";
  put(lc / "1" / "library_600x900_tchinese.jpg", "x");
  // 只有語系版：也找得到
  EXPECT_EQ(find_librarycache_image(lc, "1", {"library_600x900"}), (lc / "1" / "library_600x900_tchinese.jpg").string());
  // 同名的完全相符優先於語系版
  put(lc / "1" / "aa" / "library_600x900.jpg", "x");
  EXPECT_EQ(find_librarycache_image(lc, "1", {"library_600x900"}), (lc / "1" / "aa" / "library_600x900.jpg").string());
  // 依 bases 順序：library_600x900 找不到才找 library_capsule
  put(lc / "2" / "library_capsule.jpg", "x");
  EXPECT_EQ(find_librarycache_image(lc, "2", {"library_600x900", "library_capsule"}), (lc / "2" / "library_capsule.jpg").string());
  EXPECT_TRUE(find_librarycache_image(lc, "3", {"library_600x900"}).empty());
}

TEST(LinuxSteam, LocalizedNamesSignatureCacheAndKeepLastOnFailure) {  // §LOCNAMES
  TempDir t;
  const fs::path root = t.root / "Steam";
  put(root / "steamapps" / "appmanifest_488310.acf", acf("488310", "Eleven Table Tennis", "E", "4"));
  const fs::path appinfo = root / "appcache" / "appinfo.vdf";
  put(appinfo, appinfo_v28(488310, {{"tchinese", "十一桌球"}, {"schinese", "十一桌球简"}}));

  const auto apps = scan_steam_apps(root);
  ASSERT_EQ(apps.size(), 1u);
  ASSERT_EQ(apps[0].loc_names.size(), 2u);
  EXPECT_EQ(apps[0].loc_names[0].lang, "tchinese");
  EXPECT_EQ(apps[0].loc_names[0].name, "十一桌球");
  EXPECT_EQ(apps[0].loc_names[1].lang, "schinese");
  const auto stats = last_locnames_stats();
  ASSERT_TRUE(stats.valid);
  EXPECT_EQ(stats.games_total, 1u);
  EXPECT_EQ(stats.games_with_names, 1u);

  // 檔案沒變：再掃一次結果相同（簽名命中，不重解析）
  const auto again = scan_steam_apps(root);
  ASSERT_EQ(again.size(), 1u);
  EXPECT_EQ(again[0].loc_names.size(), 2u);
  EXPECT_EQ(last_locnames_stats().parse_ms, 0);

  // Steam 寫到一半（截斷檔）解析失敗：保留上次結果
  put(appinfo, appinfo_v28(488310, {{"tchinese", "十一桌球"}}).substr(0, 20));
  const auto kept = scan_steam_apps(root);
  ASSERT_EQ(kept.size(), 1u);
  ASSERT_EQ(kept[0].loc_names.size(), 2u);
  EXPECT_EQ(kept[0].loc_names[0].name, "十一桌球");

  // 換上新內容（大小不同）：重新解析採用新結果
  put(appinfo, appinfo_v28(488310, {{"tchinese", "新名字"}}));
  const auto updated = scan_steam_apps(root);
  ASSERT_EQ(updated.size(), 1u);
  ASSERT_EQ(updated[0].loc_names.size(), 1u);
  EXPECT_EQ(updated[0].loc_names[0].name, "新名字");

  // 大小相同、只改內容與 mtime：mtime 在簽名裡，要採用新內容
  const auto mtime_before = fs::last_write_time(appinfo);
  put(appinfo, appinfo_v28(488310, {{"tchinese", "新名稱"}}));  // 同樣 3 個中文字，檔案一樣大
  fs::last_write_time(appinfo, mtime_before + std::chrono::seconds {10});
  const auto mtimed = scan_steam_apps(root);
  ASSERT_EQ(mtimed.size(), 1u);
  ASSERT_EQ(mtimed[0].loc_names.size(), 1u);
  EXPECT_EQ(mtimed[0].loc_names[0].name, "新名稱");

  // 檔案不見了：視為沒有別名的新結果（掃描本身照常，不影響遊戲清單）
  std::error_code ec;
  fs::remove(appinfo, ec);
  const auto gone = scan_steam_apps(root);
  ASSERT_EQ(gone.size(), 1u);
  EXPECT_TRUE(gone[0].loc_names.empty());
  EXPECT_EQ(last_locnames_stats().games_with_names, 0u);
}

TEST(LinuxSteam, LocalizedNamesFromV30Shards) {  // §LOCNAMES：沒有單檔時讀分片目錄
  TempDir t;
  const fs::path root = t.root / "Steam";
  put(root / "steamapps" / "appmanifest_488310.acf", acf("488310", "Eleven Table Tennis", "E", "4"));
  put(root / "appcache" / "appinfo" / "appinfo_3f.vdf", appinfo_v30_one(488310, {{"tchinese", "十一桌球"}, {"english", "Eleven TT"}}));
  const auto apps = scan_steam_apps(root);
  ASSERT_EQ(apps.size(), 1u);
  ASSERT_EQ(apps[0].loc_names.size(), 2u);
  EXPECT_EQ(apps[0].loc_names[0].lang, "tchinese");
  EXPECT_EQ(apps[0].loc_names[1].name, "Eleven TT");

  // 壞掉的分片（截斷）保留上次結果
  put(root / "appcache" / "appinfo" / "appinfo_3f.vdf", appinfo_v30_one(488310, {{"tchinese", "十一桌球"}}).substr(0, 30));
  const auto kept = scan_steam_apps(root);
  ASSERT_EQ(kept.size(), 1u);
  EXPECT_EQ(kept[0].loc_names.size(), 2u);
}
