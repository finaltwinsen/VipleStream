/**
 * @file tests/unit/test_steam_appinfo.cpp
 * @brief Test src/vr/steam_appinfo.{h,cpp}（v28 與 v29 二進位 appinfo.vdf 解析、launch 選取規則與壞資料邊界檢查）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// local imports
#include <src/vr/steam_appinfo.h>

namespace sa = vr::steam_appinfo;

namespace {

  void append_u32(std::string &out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8) & 0xFFu));
    out.push_back(static_cast<char>((v >> 16) & 0xFFu));
    out.push_back(static_cast<char>((v >> 24) & 0xFFu));
  }

  void append_u64(std::string &out, uint64_t v) {
    append_u32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    append_u32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
  }

  void append_cstr(std::string &out, std::string_view s) {
    out.append(s);
    out.push_back('\0');
  }

  struct vdf_writer_t {
    bool is_v29 = false;
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    std::string buf;

    void write_key(std::string_view k) {
      if (is_v29) {
        std::string ks(k);
        auto [it, inserted] = str_idx.emplace(ks, static_cast<uint32_t>(strings.size()));
        if (inserted) {
          strings.push_back(ks);
        }
        append_u32(buf, it->second);
      } else {
        append_cstr(buf, k);
      }
    }

    void begin_map(std::string_view k) {
      buf.push_back('\x00');
      write_key(k);
    }

    void end_map() {
      buf.push_back('\x08');
    }

    void write_str(std::string_view k, std::string_view v) {
      buf.push_back('\x01');
      write_key(k);
      append_cstr(buf, v);
    }

    void write_int(std::string_view k, int32_t v) {
      buf.push_back('\x02');
      write_key(k);
      append_u32(buf, static_cast<uint32_t>(v));
    }
  };

  struct synth_launch_t {
    std::string key;
    std::string executable;
    std::string type;
    std::string oslist;
    std::string osarch;
    bool osarch_as_int = false;
  };

  struct synth_app_t {
    uint32_t appid = 0;
    std::vector<synth_launch_t> launches;
    std::vector<std::pair<std::string, std::string>> localized;  ///< §LOCNAMES：name_localized 的 (lang, 名稱)
  };

  std::string build_appinfo_vdf(bool is_v29, const std::vector<synth_app_t> &apps) {
    vdf_writer_t shared_strings {is_v29, {}, {}, {}};

    std::string entries;
    for (const auto &app : apps) {
      vdf_writer_t w {is_v29, std::move(shared_strings.strings), std::move(shared_strings.str_idx), {}};
      w.begin_map("appinfo");
      w.write_int("appid", static_cast<int32_t>(app.appid));
      w.begin_map("common");
      w.write_str("name", "Synthetic App");
      w.begin_map("name_localized");
      for (const auto &[lang, name] : app.localized) {
        w.write_str(lang, name);
      }
      w.end_map();  // name_localized
      w.end_map();  // common
      w.begin_map("config");
      w.begin_map("launch");
      for (const auto &l : app.launches) {
        w.begin_map(l.key);
        if (!l.executable.empty()) {
          w.write_str("executable", l.executable);
        }
        if (!l.type.empty()) {
          w.write_str("type", l.type);
        }
        if (!l.oslist.empty() || !l.osarch.empty()) {
          w.begin_map("config");
          if (!l.oslist.empty()) {
            w.write_str("oslist", l.oslist);
          }
          if (!l.osarch.empty()) {
            if (l.osarch_as_int) {
              w.write_int("osarch", std::stoi(l.osarch));
            } else {
              w.write_str("osarch", l.osarch);
            }
          }
          w.end_map();
        }
        w.end_map();
      }
      w.end_map();  // launch
      w.end_map();  // config
      w.end_map();  // appinfo
      w.end_map();  // root

      shared_strings.strings = std::move(w.strings);
      shared_strings.str_idx = std::move(w.str_idx);

      append_u32(entries, app.appid);
      const uint32_t entry_size = 60u + static_cast<uint32_t>(w.buf.size());
      append_u32(entries, entry_size);
      entries.append(60, '\0');  // info_state / last_updated / pics_token / sha1 / change / bin_sha1
      entries.append(w.buf);
    }
    append_u32(entries, 0);  // EOF sentinel

    std::string out;
    append_u32(out, is_v29 ? sa::kMagicV29 : sa::kMagicV28);
    append_u32(out, 1);  // universe
    if (is_v29) {
      const uint64_t str_off = 16u + static_cast<uint64_t>(entries.size());
      append_u64(out, str_off);
      out.append(entries);
      append_u32(out, static_cast<uint32_t>(shared_strings.strings.size()));
      for (const std::string &s : shared_strings.strings) {
        append_cstr(out, s);
      }
    } else {
      out.append(entries);
    }
    return out;
  }

  /// §APPINFO-V30：一個分片（格式見 steam_appinfo.h）。build_appinfo_vdf(v29) 的每筆 VDF 原樣搬過來，前面加 20 位元組 SHA-1
  std::string build_v30_shard(uint32_t shard, const std::vector<synth_app_t> &apps) {
    // 同 v29：鍵是共用字串表的索引
    vdf_writer_t shared {true, {}, {}, {}};
    std::vector<std::string> vdfs;
    for (const auto &app : apps) {
      vdf_writer_t w {true, std::move(shared.strings), std::move(shared.str_idx), {}};
      w.begin_map("appinfo");
      w.write_int("appid", static_cast<int32_t>(app.appid));
      w.begin_map("common");
      w.write_str("name", "Synthetic App");
      w.begin_map("name_localized");
      for (const auto &[lang, name] : app.localized) {
        w.write_str(lang, name);
      }
      w.end_map();  // name_localized
      w.end_map();  // common
      w.begin_map("config");
      w.begin_map("launch");
      for (const auto &l : app.launches) {
        w.begin_map(l.key);
        w.write_str("executable", l.executable);
        if (!l.type.empty()) {
          w.write_str("type", l.type);
        }
        if (!l.oslist.empty()) {
          w.begin_map("config");
          w.write_str("oslist", l.oslist);
          w.end_map();
        }
        w.end_map();
      }
      w.end_map();
      w.end_map();
      w.end_map();
      w.end_map();
      shared.strings = std::move(w.strings);
      shared.str_idx = std::move(w.str_idx);
      vdfs.push_back(std::string(20, '\x5a') + w.buf);
    }
    std::string index, strtab, data;
    for (size_t i = 0; i < apps.size(); ++i) {
      std::string e;
      append_u32(e, apps[i].appid);
      append_u32(e, static_cast<uint32_t>(data.size()));
      append_u32(e, static_cast<uint32_t>(vdfs[i].size()));
      append_u32(e, 64);
      e.append(64, '\0');
      index += e;
      data += vdfs[i];
    }
    for (const std::string &str : shared.strings) {
      append_cstr(strtab, str);
    }
    std::string out;
    append_u32(out, sa::kMagicV30);
    append_u32(out, 1);
    append_u32(out, shard);
    append_u32(out, 256);
    append_u32(out, static_cast<uint32_t>(apps.size()));
    append_u32(out, static_cast<uint32_t>(index.size()));
    append_u32(out, static_cast<uint32_t>(shared.strings.size()));
    append_u32(out, static_cast<uint32_t>(strtab.size()));
    append_u32(out, static_cast<uint32_t>(data.size()));
    append_u64(out, 0x1122334455667788ull);
    return out + index + strtab + data;
  }

  /// §LOCNAMES：解析結果裡某個 appid 的某個 lang 名稱（找不到回 nullopt）
  std::optional<std::string> localized_name(const sa::localized_result_t &r, uint32_t appid, std::string_view lang) {
    const auto it = r.names.find(appid);
    if (it == r.names.end()) {
      return std::nullopt;
    }
    for (const auto &n : it->second) {
      if (n.lang == lang) {
        return n.name;
      }
    }
    return std::nullopt;
  }

}  // namespace

TEST(SteamAppinfo, ParsesV30Shard) {  // §APPINFO-V30（host 12-18：The Forest 選不到 TheForestVR.exe）
  const std::vector<synth_app_t> apps = {
    {373300, {{"0", "other.exe", "", "windows", "", false}}},
    {242760,
     {
       {"0", "TheForest.exe", "", "windows", "", false},
       {"1", "TheForestVR.exe", "vr", "windows", "", false},
     }},
  };
  const std::string bin = build_v30_shard(0x3f, apps);
  auto r = sa::parse_app_launches(bin, 242760);
  ASSERT_TRUE(r.ok);
  ASSERT_TRUE(r.found);
  ASSERT_EQ(r.launches.size(), 2u);
  EXPECT_EQ(sa::select_vr_launch(r.launches).executable, "TheForestVR.exe");
  r = sa::parse_app_launches(bin, 373300);
  EXPECT_TRUE(r.found);
  EXPECT_EQ(r.launches.at(0).executable, "other.exe");
  // 這一片沒有：格式正常、沒找到
  r = sa::parse_app_launches(bin, 2005050);
  EXPECT_TRUE(r.ok);
  EXPECT_FALSE(r.found);
  // 壞資料：截斷、長度欄位對不上、資料偏移越界、索引長度和筆數不符
  EXPECT_FALSE(sa::parse_app_launches(bin.substr(0, bin.size() - 1), 242760).ok);
  {
    std::string bad = bin;
    bad[44 + 80 + 8] = '\x7f';  // 第二筆的長度改大
    bad[44 + 80 + 9] = '\x7f';
    EXPECT_FALSE(sa::parse_app_launches(bad, 242760).ok);
  }
  {
    std::string bad = bin;
    bad[44 + 80 + 7] = '\x10';  // 第二筆的偏移超出資料段
    EXPECT_FALSE(sa::parse_app_launches(bad, 242760).ok);
  }
  {
    std::string bad = bin;
    bad[16] = 3;  // 筆數 3、索引卻只有 2 筆的長度
    EXPECT_FALSE(sa::parse_app_launches(bad, 242760).ok);
  }
  {
    std::string bad = bin;
    bad[12] = 0;  // 分片數 0
    bad[13] = 0;
    EXPECT_FALSE(sa::parse_app_launches(bad, 242760).ok);
  }
}

TEST(SteamAppinfo, ParsesV28AndV29Samples) {
  const std::vector<synth_app_t> sample_apps = {
    {546560,
     {
       {"0", "game/bin/win64/hlvr.exe", "vr", "windows", "64", false},
       {"1", "game/bin/win64/hlvrcfg.exe", "editor", "windows", "64", false},
       {"2", "game/hlvr.sh", "vr", "linux", "64", true},
     }},
    {2005050,
     {
       {"0", "Dance Dash.exe", "vr", "windows", "64", true},
       {"1", "Desktop/Dance Dash.exe", "", "windows", "64", false},
     }},
    {2494440,
     {
       {"0", "ToyTrains.exe", "openxr", "", "", false},
     }},
  };

  for (const bool v29 : {false, true}) {
    const std::string bin = build_appinfo_vdf(v29, sample_apps);

    // Half-Life: Alyx
    {
      const auto r = sa::parse_app_launches(bin, 546560);
      ASSERT_TRUE(r.ok);
      ASSERT_TRUE(r.found);
      ASSERT_EQ(r.launches.size(), 3u);
      const auto sel = sa::select_vr_launch(r.launches);
      EXPECT_EQ(sel.executable, "game/bin/win64/hlvr.exe");
      EXPECT_FALSE(sel.openxr);
    }

    // Dance Dash
    {
      const auto r = sa::parse_app_launches(bin, 2005050);
      ASSERT_TRUE(r.ok);
      ASSERT_TRUE(r.found);
      const auto sel = sa::select_vr_launch(r.launches);
      EXPECT_EQ(sel.executable, "Dance Dash.exe");
      EXPECT_FALSE(sel.openxr);
    }

    // Toy Trains
    {
      const auto r = sa::parse_app_launches(bin, 2494440);
      ASSERT_TRUE(r.ok);
      ASSERT_TRUE(r.found);
      const auto sel = sa::select_vr_launch(r.launches);
      EXPECT_EQ(sel.executable, "ToyTrains.exe");
      EXPECT_TRUE(sel.openxr);
    }

    // 不存在的 appid：檔格式正常，ok=true、found=false
    {
      const auto r = sa::parse_app_launches(bin, 9999999);
      EXPECT_TRUE(r.ok);
      EXPECT_FALSE(r.found);
      EXPECT_TRUE(r.launches.empty());
    }
  }
}

TEST(SteamAppinfo, LaunchSelectionPriorityAndFilters) {
  // openxr 優先於 vr 與空；android／linux／32-bit 被過濾
  {
    const std::vector<sa::launch_entry_t> entries = {
      {"eleven.apk", "openxr", "android", ""},
      {"game32.exe", "openxr", "windows", "32"},
      {"game_vr.exe", "vr", "windows", "64"},
      {"game_oxr.exe", "openxr", "windows", "64"},
    };
    const auto sel = sa::select_vr_launch(entries);
    EXPECT_EQ(sel.executable, "game_oxr.exe");
    EXPECT_TRUE(sel.openxr);
  }
  // 只有唯一一項 type="" 時採用
  {
    const std::vector<sa::launch_entry_t> entries = {
      {"Main.exe", "", "windows", "64"},
      {"Server.exe", "server", "windows", "64"},
    };
    const auto sel = sa::select_vr_launch(entries);
    EXPECT_EQ(sel.executable, "Main.exe");
    EXPECT_FALSE(sel.openxr);
  }
  // 多個 type="" 時不猜測（回空交給目錄探測）
  {
    const std::vector<sa::launch_entry_t> entries = {
      {"AppA.exe", "", "windows", "64"},
      {"AppB.exe", "", "windows", "64"},
    };
    const auto sel = sa::select_vr_launch(entries);
    EXPECT_TRUE(sel.executable.empty());
    EXPECT_FALSE(sel.openxr);
  }
}

TEST(SteamAppinfo, MalformedAndTruncatedInputsNeverCrash) {
  EXPECT_FALSE(sa::parse_app_launches("", 546560).ok);

  const std::string good28 = build_appinfo_vdf(false, {{546560, {{"0", "hlvr.exe", "vr", "windows", "64", false}}}});
  const std::string good29 = build_appinfo_vdf(true, {{546560, {{"0", "hlvr.exe", "vr", "windows", "64", false}}}});

  // 任一截斷點都必須安全不當掉；在目標項目完整結束前截斷不可回 found=true
  for (size_t cut = 0; cut < good28.size(); ++cut) {
    const auto r = sa::parse_app_launches(std::string_view(good28.data(), cut), 546560);
    if (cut < good28.size() - 4) {
      EXPECT_FALSE(r.found) << "cut=" << cut;
    }
  }
  for (size_t cut = 0; cut < good29.size(); ++cut) {
    const auto r = sa::parse_app_launches(std::string_view(good29.data(), cut), 546560);
    EXPECT_FALSE(r.found) << "cut=" << cut;
  }

  // 錯誤 magic
  {
    auto b = good29;
    b[0] = 'X';
    EXPECT_FALSE(sa::parse_app_launches(b, 546560).ok);
  }
  // v29 字串表偏移越界／指向檔頭
  {
    auto b = good29;
    b[8] = '\x04';
    for (int i = 9; i < 16; ++i) {
      b[i] = '\0';
    }
    EXPECT_FALSE(sa::parse_app_launches(b, 546560).ok);

    auto b2 = good29;
    for (int i = 8; i < 16; ++i) {
      b2[i] = '\x7F';
    }
    EXPECT_FALSE(sa::parse_app_launches(b2, 546560).ok);
  }
  // 項目 size 亂寫（超大／小於 60）
  {
    auto b = good28;
    // offset 8: appid(4), offset 12: size(4)
    b[12] = '\xFF';
    b[13] = '\xFF';
    b[14] = '\xFF';
    b[15] = '\x7F';
    EXPECT_FALSE(sa::parse_app_launches(b, 546560).ok);

    auto b2 = good28;
    b2[12] = 10;
    b2[13] = 0;
    b2[14] = 0;
    b2[15] = 0;
    EXPECT_FALSE(sa::parse_app_launches(b2, 546560).ok);
  }
  // v29 字串表計數超大（防 OOM）
  {
    std::string b;
    append_u32(b, sa::kMagicV29);
    append_u32(b, 1);
    append_u64(b, 16 + 8 + 61);  // entries_end
    append_u32(b, 546560);
    append_u32(b, 61);
    b.append(60, '\0');
    b.push_back('\x08');
    append_u32(b, 0xFFFFFFFFu);  // string_count 亂寫
    EXPECT_FALSE(sa::parse_app_launches(b, 546560).ok);
  }
  // VDF 未知型別與超深巢狀
  {
    std::string vdf(64, '\x00');  // 連續 0x00（深度超過 kMaxVdfDepth）
    std::string b;
    append_u32(b, sa::kMagicV28);
    append_u32(b, 1);
    append_u32(b, 546560);
    append_u32(b, static_cast<uint32_t>(60 + vdf.size()));
    b.append(60, '\0');
    b.append(vdf);
    append_u32(b, 0);
    EXPECT_FALSE(sa::parse_app_launches(b, 546560).ok);
  }
}

TEST(SteamAppinfo, LocalizedNamesV28AndV29Multi) {  // §LOCNAMES：一次多個 appid、重複與 0 忽略、沒找到不在結果裡
  const std::vector<synth_app_t> apps = {
    {111, {{"0", "a.exe", "", "windows", "", false}}, {{"tchinese", "繁體名"}, {"schinese", "简体名"}, {"english", "English Name"}}},
    {222, {{"0", "b.exe", "", "windows", "", false}}, {}},
    {333, {{"0", "c.exe", "", "windows", "", false}}, {{"japanese", "日本語名"}}},
  };
  for (const bool v29 : {false, true}) {
    const std::string bin = build_appinfo_vdf(v29, apps);
    const auto r = sa::parse_localized_names(bin, {333, 111, 999999, 111, 0});
    ASSERT_TRUE(r.ok) << (v29 ? "v29" : "v28");
    EXPECT_EQ(r.names.size(), 2u);  // 222 沒要求、999999 不在檔案裡
    EXPECT_EQ(localized_name(r, 111, "tchinese"), std::optional<std::string>("繁體名"));
    EXPECT_EQ(localized_name(r, 111, "schinese"), std::optional<std::string>("简体名"));
    EXPECT_EQ(localized_name(r, 111, "english"), std::optional<std::string>("English Name"));
    EXPECT_EQ(localized_name(r, 333, "japanese"), std::optional<std::string>("日本語名"));
    EXPECT_EQ(r.names.at(111).size(), 3u);

    // 只要求沒有 name_localized 的那款：ok、鍵在、清單空
    const auto r2 = sa::parse_localized_names(bin, {222});
    EXPECT_TRUE(r2.ok);
    ASSERT_EQ(r2.names.size(), 1u);
    EXPECT_TRUE(r2.names.at(222).empty());

    // 空要求與只有 0：格式正常就 ok、結果空
    EXPECT_TRUE(sa::parse_localized_names(bin, {}).ok);
    EXPECT_TRUE(sa::parse_localized_names(bin, {0}).names.empty());

    // launch 的解析不受新欄位影響（同一個 appid 兩個 API 都給）
    const auto launches = sa::parse_app_launches(bin, 333);
    ASSERT_TRUE(launches.found);
    EXPECT_EQ(launches.launches.at(0).executable, "c.exe");
  }
}

TEST(SteamAppinfo, LocalizedNamesV30ShardMulti) {  // §LOCNAMES：v30 分片一次多個 appid
  const std::vector<synth_app_t> apps = {
    {111, {{"0", "a.exe", "", "windows", "", false}}, {{"tchinese", "繁體名"}}},
    {222, {{"0", "b.exe", "", "windows", "", false}}, {{"koreana", "한국어 이름"}, {"english", "English Name"}}},
  };
  const std::string bin = build_v30_shard(0x3f, apps);
  const auto r = sa::parse_localized_names(bin, {222, 111, 333});
  ASSERT_TRUE(r.ok);
  EXPECT_EQ(r.names.size(), 2u);
  EXPECT_EQ(localized_name(r, 111, "tchinese"), std::optional<std::string>("繁體名"));
  EXPECT_EQ(localized_name(r, 222, "koreana"), std::optional<std::string>("한국어 이름"));
  EXPECT_EQ(localized_name(r, 222, "english"), std::optional<std::string>("English Name"));

  // 這一片沒有任何被要求的 appid：ok、結果空
  const auto none = sa::parse_localized_names(bin, {333});
  EXPECT_TRUE(none.ok);
  EXPECT_TRUE(none.names.empty());

  // 壞資料：截斷、第二筆的資料偏移越界、要求數超過上限
  EXPECT_FALSE(sa::parse_localized_names(bin.substr(0, bin.size() - 1), {111}).ok);
  {
    std::string bad = bin;
    bad[44 + 80 + 7] = '\x10';  // 第二筆（222）的偏移高位元組改大，超出資料段
    EXPECT_FALSE(sa::parse_localized_names(bad, {222}).ok);
  }
  EXPECT_FALSE(sa::parse_localized_names(bin, std::vector<uint32_t>(sa::kMaxLocalizedAppIds + 1, 111)).ok);
}

TEST(SteamAppinfo, LocalizedNamesMalformedInputsFail) {  // §LOCNAMES：截斷、超量、超深都回失敗，不給一半的結果
  const std::vector<synth_app_t> apps = {
    {111, {{"0", "a.exe", "", "windows", "", false}}, {{"tchinese", "繁體名"}, {"english", "English Name"}}},
  };
  const std::string good29 = build_appinfo_vdf(true, apps);
  // 每一個截斷點：成功的話 111 必須完整（兩個別名都在），不完整就是回了半截結果
  for (size_t cut = 0; cut < good29.size(); ++cut) {
    const auto r = sa::parse_localized_names(std::string_view(good29.data(), cut), {111});
    if (r.ok && r.names.count(111) != 0) {
      EXPECT_EQ(r.names.at(111).size(), 2u) << "cut=" << cut;
    }
  }
  // 截在項目中間必定失敗
  EXPECT_FALSE(sa::parse_localized_names(good29.substr(0, 20), {111}).ok);
  // 錯誤 magic
  {
    auto b = good29;
    b[0] = 'X';
    EXPECT_FALSE(sa::parse_localized_names(b, {111}).ok);
  }
  // 項目 size 亂寫成超大
  {
    const std::string good28 = build_appinfo_vdf(false, apps);
    auto b = good28;
    b[12] = '\xFF';
    b[13] = '\xFF';
    b[14] = '\xFF';
    b[15] = '\x7F';
    EXPECT_FALSE(sa::parse_localized_names(b, {111}).ok);
  }
  // name_localized 條目超過上限（合成 257 個語言）
  {
    std::vector<std::pair<std::string, std::string>> many;
    for (size_t i = 0; i <= sa::kMaxLocalizedPerApp; ++i) {
      many.emplace_back("lang" + std::to_string(i), "n" + std::to_string(i));
    }
    const std::string bin = build_appinfo_vdf(false, {{111, {{"0", "a.exe", "", "windows", "", false}}, many}});
    EXPECT_FALSE(sa::parse_localized_names(bin, {111}).ok);
    // localized 超量不該連帶弄壞 launch 解析（兩條路的上限互不影響）
    const auto launches = sa::parse_app_launches(bin, 111);
    ASSERT_TRUE(launches.ok && launches.found);
    EXPECT_EQ(launches.launches.at(0).executable, "a.exe");
  }
  // 超深巢狀
  {
    std::string vdf(64, '\x00');
    std::string b;
    append_u32(b, sa::kMagicV28);
    append_u32(b, 1);
    append_u32(b, 111);
    append_u32(b, static_cast<uint32_t>(60 + vdf.size()));
    b.append(60, '\0');
    b.append(vdf);
    append_u32(b, 0);
    EXPECT_FALSE(sa::parse_localized_names(b, {111}).ok);
  }
}
