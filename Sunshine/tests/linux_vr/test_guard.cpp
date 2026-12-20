/**
 * @file tests/linux_vr/test_guard.cpp
 * @brief §VR-GUARD（Linux）：場次期間切換 OpenXR／OpenVR／Vulkan layer 設定檔、結束還原。以暫存目錄當家目錄。
 */
#include "src/platform/linux/vr_linux_guard.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>

#include <unistd.h>

using namespace platf::linux_vr;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {
  struct TempHome {
    fs::path root;
    guard_paths_t paths;

    TempHome() {
      static int n = 0;
      root = fs::temp_directory_path() / ("viple-guard-" + std::to_string(getpid()) + "-" + std::to_string(++n));
      fs::remove_all(root);
      fs::create_directories(root / "state");
      paths.config_home = root / ".config";
      paths.data_home = root / ".local" / "share";
      paths.marker = root / "state" / "vr_guard.json";
    }

    ~TempHome() {
      std::error_code ec;
      fs::remove_all(root, ec);
    }
  };

  std::string slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

  void put(const fs::path &p, const std::string &s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
  }

  guard_targets_t targets(uint32_t appid = 488310, bool layer = true) {
    guard_targets_t t;
    t.runtime_so = "/home/u/.local/share/viplestream/vr/2.0.456/libviple_openxr.so";
    t.xrizer_dir = "/home/u/.local/share/viplestream/vr/2.0.456/xrizer";
    if (layer) t.layer_so = "/home/u/.local/share/viplestream/vr/2.0.456/libVkLayer_viple_dualgpu.so";
    t.steam_appid = appid;
    return t;
  }

  const char *kSteamVrPaths = "{\n\t\"config\" : \n\t[\n\t\t\"/home/u/.local/share/Steam/config\"\n\t],\n\t\"external_drivers\" : null,\n"
                              "\t\"jsonid\" : \"vrpathreg\",\n\t\"log\" : \n\t[\n\t\t\"/home/u/.local/share/Steam/logs\"\n\t],\n"
                              "\t\"runtime\" : \n\t[\n\t\t\"/home/u/.local/share/Steam/steamapps/common/SteamVR\"\n\t],\n\t\"version\" : 1\n}";
}  // namespace

TEST(VrGuard, FreshHomeCreatesAndRemoves) {
  TempHome h;
  const guard_result_t s = guard_switch(h.paths, targets());
  ASSERT_TRUE(s.ok) << s.error;
  EXPECT_EQ(s.files.size(), 3u);
  EXPECT_TRUE(guard_pending(h.paths));

  const json xr = json::parse(slurp(guard_openxr_path(h.paths)));
  EXPECT_EQ(xr["runtime"]["library_path"], targets().runtime_so.string());

  // Proton 看不到 openvrpaths 會整段跳過：不存在要照 vrpathreg 的格式建一份
  const json vr = json::parse(slurp(guard_openvr_path(h.paths)));
  ASSERT_TRUE(vr["runtime"].is_array());
  EXPECT_EQ(vr["runtime"][0], targets().xrizer_dir.string());
  EXPECT_EQ(vr["jsonid"], "vrpathreg");

  const json lm = json::parse(slurp(guard_layer_manifest_path(h.paths)));
  EXPECT_EQ(lm["layer"]["name"], "VK_LAYER_VIPLE_dualgpu");
  EXPECT_EQ(lm["layer"]["enable_environment"]["SteamAppId"], "488310");
  EXPECT_EQ(lm["layer"]["disable_environment"]["VIPLE_VR_LAYER_DISABLE"], "1");  // implicit layer 必填

  const guard_result_t r = guard_restore(h.paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_openvr_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h.paths)));
  EXPECT_FALSE(guard_pending(h.paths));
  // 切換時建的空目錄也收掉（openxr/1、openxr、vulkan/implicit_layer.d、vulkan、openvr）
  EXPECT_FALSE(fs::exists(h.paths.config_home / "openxr"));
  EXPECT_FALSE(fs::exists(h.paths.config_home / "openvr"));
  EXPECT_FALSE(fs::exists(h.paths.data_home / "vulkan"));
  // 沒有暫存檔殘留
  for (const auto &e : fs::recursive_directory_iterator(h.root)) {
    EXPECT_EQ(e.path().string().find(".viple-tmp."), std::string::npos) << e.path();
  }
}

TEST(VrGuard, KeepsOtherFieldsAndRestoresByteForByte) {
  TempHome h;
  put(guard_openvr_path(h.paths), kSteamVrPaths);
  // active_runtime.json 是符號連結（Monado／WiVRn 的常見做法）
  put(h.root / "monado.json", "{\"runtime\":{}}");
  fs::create_directories(guard_openxr_path(h.paths).parent_path());
  fs::create_symlink(h.root / "monado.json", guard_openxr_path(h.paths));

  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  EXPECT_FALSE(fs::is_symlink(guard_openxr_path(h.paths)));
  EXPECT_EQ(slurp(h.root / "monado.json"), "{\"runtime\":{}}");  // 不寫到連結指的檔
  const json vr = json::parse(slurp(guard_openvr_path(h.paths)));
  EXPECT_EQ(vr["config"][0], "/home/u/.local/share/Steam/config");
  EXPECT_EQ(vr["log"][0], "/home/u/.local/share/Steam/logs");
  EXPECT_EQ(vr["runtime"].size(), 1u);
  EXPECT_EQ(vr["runtime"][0], targets().xrizer_dir.string());

  // 使用者原本就有的 vulkan 目錄（裡面有別的東西）不可被收掉
  put(h.paths.data_home / "vulkan" / "icd.d" / "x.json", "{}");
  const guard_result_t r = guard_restore(h.paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_TRUE(fs::exists(h.paths.data_home / "vulkan" / "icd.d" / "x.json"));
  EXPECT_FALSE(fs::exists(h.paths.data_home / "vulkan" / "implicit_layer.d"));
  EXPECT_EQ(slurp(guard_openvr_path(h.paths)), kSteamVrPaths);
  ASSERT_TRUE(fs::is_symlink(guard_openxr_path(h.paths)));
  EXPECT_EQ(fs::read_symlink(guard_openxr_path(h.paths)), h.root / "monado.json");
}

TEST(VrGuard, LeavesFilesChangedDuringTheSession) {
  TempHome h;
  put(guard_openvr_path(h.paths), kSteamVrPaths);
  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  // 場次中 SteamVR 被開起來、改回自己
  put(guard_openvr_path(h.paths), "{\"runtime\":[\"/somewhere/SteamVR\"]}");
  const guard_result_t r = guard_restore(h.paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(slurp(guard_openvr_path(h.paths)), "{\"runtime\":[\"/somewhere/SteamVR\"]}");
  bool saw_skip = false;
  for (const auto &f : r.files) saw_skip = saw_skip || (f.path == guard_openvr_path(h.paths) && f.action == "skipped-changed");
  EXPECT_TRUE(saw_skip);
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));  // 其他的照樣還原
  EXPECT_FALSE(guard_pending(h.paths));
}

TEST(VrGuard, SecondSwitchRestoresTheFirstOne) {
  TempHome h;
  put(guard_openvr_path(h.paths), kSteamVrPaths);
  ASSERT_TRUE(guard_switch(h.paths, targets(488310)).ok);
  // server 當掉沒還原，下一場（別款遊戲、單卡）直接切換：先還原上一場，原狀才不會被記成「我們寫的」
  ASSERT_TRUE(guard_switch(h.paths, targets(494150, false)).ok);
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h.paths)));  // 單卡場次不放 layer
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_EQ(slurp(guard_openvr_path(h.paths)), kSteamVrPaths);
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
}

TEST(VrGuard, RefusesBrokenOpenVrPaths) {
  TempHome h;
  put(guard_openvr_path(h.paths), "not json {");
  const guard_result_t s = guard_switch(h.paths, targets());
  EXPECT_FALSE(s.ok);
  EXPECT_FALSE(guard_pending(h.paths));
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
  EXPECT_EQ(slurp(guard_openvr_path(h.paths)), "not json {");
}

TEST(VrGuard, DamagedMarkerIsSetAside) {
  TempHome h;
  put(h.paths.marker, "garbage");
  const guard_result_t r = guard_restore(h.paths);
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(guard_pending(h.paths));
  EXPECT_TRUE(fs::exists(h.paths.marker.string() + ".damaged"));
}

TEST(VrGuard, DeployCopiesAndFindsAssets) {
  TempHome h;
  // 模擬 .deb：/usr/bin/viplestream-server 與 /usr/lib/viplestream/vr/
  const fs::path bin = h.root / "usr" / "bin";
  const fs::path assets = h.root / "usr" / "lib" / "viplestream" / "vr";
  fs::create_directories(bin);
  put(assets / kVrRuntimeFile, "runtime-v1");
  put(assets / kVrXrizerClient, "xrizer-client");
  put(assets / "xrizer" / "LICENSE", "GPL");
  put(assets / kVrLayerFile, "layer");

  std::string why;
  const fs::path found = find_vr_assets(bin, &why);
  ASSERT_FALSE(found.empty()) << why;
  EXPECT_TRUE(fs::equivalent(found, assets));
  EXPECT_TRUE(find_vr_assets(h.root / "nowhere", &why).empty());
  EXPECT_NE(why.find("libviple_openxr.so"), std::string::npos);

  const fs::path dest = h.root / "home" / ".local" / "share" / "viplestream" / "vr";
  guard_targets_t t;
  std::string err;
  ASSERT_TRUE(deploy_vr_assets(found, dest, "2.0.456", true, &t, &err)) << err;
  EXPECT_EQ(t.runtime_so, dest / "2.0.456" / kVrRuntimeFile);
  EXPECT_EQ(slurp(t.runtime_so), "runtime-v1");
  EXPECT_EQ(slurp(t.xrizer_dir / "bin" / "linux64" / "vrclient.so"), "xrizer-client");
  EXPECT_EQ(slurp(t.xrizer_dir / "LICENSE"), "GPL");
  EXPECT_EQ(slurp(t.layer_so), "layer");

  // 單卡場次不放 layer；內容變了會重新複製
  put(assets / kVrRuntimeFile, "runtime-v2");
  ASSERT_TRUE(deploy_vr_assets(found, dest, "2.0.456", false, &t, &err)) << err;
  EXPECT_TRUE(t.layer_so.empty());
  EXPECT_EQ(slurp(t.runtime_so), "runtime-v2");

  // 來源裡的符號連結拒絕
  fs::create_symlink(h.root / "evil", assets / "xrizer" / "link");
  EXPECT_FALSE(deploy_vr_assets(found, dest, "2.0.456", false, &t, &err));
  EXPECT_NE(err.find("symlink"), std::string::npos);
}

TEST(VrGuard, OtherRuntimeNames) {
  EXPECT_TRUE(is_vr_runtime_process("vrserver\n"));
  EXPECT_TRUE(is_vr_runtime_process("vrcompositor"));
  // ALVR 的正式版把 Valve 的合成器改名成 vrcompositor.real，/proc/<pid>/comm 只留 15 個字元
  EXPECT_TRUE(is_vr_runtime_process("vrcompositor.re\n"));
  EXPECT_TRUE(is_vrcompositor_comm("vrcompositor.re"));
  EXPECT_TRUE(is_vrcompositor_comm("vrcompositor\n"));
  EXPECT_FALSE(is_vrcompositor_comm("vrserver"));
  EXPECT_FALSE(is_vrcompositor_comm("vrcomp"));
  EXPECT_TRUE(is_vr_runtime_process("monado-service\n"));
  EXPECT_TRUE(is_vr_runtime_process("wivrn-server"));
  EXPECT_FALSE(is_vr_runtime_process("vrserver-helper"));
  EXPECT_FALSE(is_vr_runtime_process("steam"));
  EXPECT_FALSE(is_vr_runtime_process(""));
  // 測試行程自己不是 VR runtime；掃 /proc 不會當掉（結果依機器而定，不檢查）
  std::string who;
  (void) other_vr_runtime_running(&who);
}

TEST(VrGuard, ClassifyOtherRuntime) {
  // 空清單 → none
  EXPECT_EQ(classify_other_runtime({}), other_runtime_kind_e::none);

  // 只有 vrmonitor + vrserver + vrwebhelper（沒有 vrcompositor）→ steamvr_idle
  EXPECT_EQ(classify_other_runtime({{100, "vrmonitor", 30000}, {101, "vrserver", 29000}, {102, "vrwebhelper", 28000}}),
            other_runtime_kind_e::steamvr_idle);

  // 加上 vrcompositor → steamvr_in_use
  EXPECT_EQ(classify_other_runtime({{100, "vrmonitor", 30000}, {101, "vrserver", 29000}, {103, "vrcompositor", 5000}}),
            other_runtime_kind_e::steamvr_in_use);

  // ALVR 包過的合成器（comm 被截成 vrcompositor.re）也是有頭盔在用，不可以當成閒置的 SteamVR 關掉
  EXPECT_EQ(classify_other_runtime({{100, "vrmonitor", 30000}, {101, "vrserver", 29000}, {103, "vrcompositor.re", 5000}}),
            other_runtime_kind_e::steamvr_in_use);

  // Monado／WiVRn → other
  EXPECT_EQ(classify_other_runtime({{200, "monado-service", 10000}}), other_runtime_kind_e::other);
  EXPECT_EQ(classify_other_runtime({{201, "wivrn-server\n", 10000}}), other_runtime_kind_e::other);

  // 同時有 vrserver + monado → other（優先序 in_use > other > idle）
  EXPECT_EQ(classify_other_runtime({{101, "vrserver", 29000}, {200, "monado-service", 10000}}), other_runtime_kind_e::other);

  // 同時有 vrcompositor + monado → steamvr_in_use
  EXPECT_EQ(classify_other_runtime({{103, "vrcompositor", 5000}, {200, "monado-service", 10000}}), other_runtime_kind_e::steamvr_in_use);

  // steamvr_idle_age_ms：優先取 vrserver，沒有才取 vrmonitor
  EXPECT_EQ(steamvr_idle_age_ms({{100, "vrmonitor", 25000}, {101, "vrserver", 12000}}), 12000);
  EXPECT_EQ(steamvr_idle_age_ms({{100, "vrmonitor", 25000}}), 25000);
  EXPECT_EQ(steamvr_idle_age_ms({{100, "vrmonitor", -1}}), -1);

  // parse_proc_stat_starttime：comm 含空白與括號仍正確取第 22 欄（自最後一個 ')' 後第 20 欄）
  uint64_t ticks = 0;
  const std::string fake_stat =
    "1234 (my (vr) proc) S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 9876543 1000 2000\n";
  ASSERT_TRUE(parse_proc_stat_starttime(fake_stat, &ticks));
  EXPECT_EQ(ticks, 9876543u);
  EXPECT_FALSE(parse_proc_stat_starttime("1234 no_parens S 1", &ticks));
  EXPECT_FALSE(parse_proc_stat_starttime("1234 (short) S 1 2 3", &ticks));
}

namespace {
  void put_steam_overlay_manifests(const TempHome &h) {
    put(h.paths.data_home / "vulkan" / "implicit_layer.d" / "steamoverlay_x86_64.json", "{\"layer\":{\"name\":\"VK_LAYER_VALVE_steam_overlay_64\"}}");
    put(h.paths.data_home / "vulkan" / "implicit_layer.d" / "steamoverlay_i386.json", "{\"layer\":{\"name\":\"VK_LAYER_VALVE_steam_overlay_32\"}}");
  }

  fs::path put_fake_steamvr(const fs::path &lib_root, const fs::path &steam_root = {}) {
    if (!steam_root.empty() && steam_root != lib_root) {
      put(steam_root / "steamapps" / "libraryfolders.vdf",
          "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + steam_root.string() + "\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + lib_root.string() + "\"\n\t}\n}\n");
    } else {
      fs::create_directories(lib_root / "steamapps");
    }
    put(lib_root / "steamapps" / "appmanifest_250820.acf",
        "\"AppState\"\n{\n\t\"appid\"\t\t\"250820\"\n\t\"name\"\t\t\"SteamVR\"\n\t\"StateFlags\"\t\t\"4\"\n\t\"installdir\"\t\t\"SteamVR\"\n}\n");
    const fs::path svr = lib_root / "steamapps" / "common" / "SteamVR";
    fs::create_directories(svr / "bin" / "linux64");
    return svr;
  }
}  // namespace

TEST(VrGuard, SteamOverlayOffWritesLoaderSettingsAndRestores) {
  TempHome h;
  put_steam_overlay_manifests(h);
  guard_targets_t t = targets(2059670, false);  // 單卡也要放
  t.steam_overlay_off = true;
  const guard_result_t s = guard_switch(h.paths, t);
  ASSERT_TRUE(s.ok) << s.error;
  EXPECT_EQ(s.files.size(), 3u);  // openxr、openvr、loader 設定檔（單卡沒有 layer manifest）
  const json ls = json::parse(slurp(guard_loader_settings_path(h.paths)));
  const json &layers = ls["settings"]["layers"];
  ASSERT_EQ(layers.size(), 3u);
  EXPECT_EQ(layers[0]["name"], "VK_LAYER_VALVE_steam_overlay_64");
  EXPECT_EQ(layers[0]["control"], "off");
  EXPECT_EQ(layers[0]["path"], (h.paths.data_home / "vulkan" / "implicit_layer.d" / "steamoverlay_x86_64.json").string());
  EXPECT_EQ(layers[0]["treat_as_implicit_manifest"], true);
  EXPECT_EQ(layers[1]["name"], "VK_LAYER_VALVE_steam_overlay_32");
  EXPECT_EQ(layers[2]["control"], "unordered_layer_location");  // 其他 layer 照常

  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_FALSE(fs::exists(guard_loader_settings_path(h.paths)));
  EXPECT_FALSE(fs::exists(h.paths.config_home / "vulkan"));  // 切換時建的空目錄收掉
  EXPECT_TRUE(fs::exists(h.paths.data_home / "vulkan" / "implicit_layer.d" / "steamoverlay_x86_64.json"));  // Steam 的不動
}

TEST(VrGuard, SteamOverlayOffLeavesUserLoaderSettings) {
  TempHome h;
  put_steam_overlay_manifests(h);
  put(guard_loader_settings_path(h.paths), "{\"user\":1}");
  guard_targets_t t = targets();
  t.steam_overlay_off = true;
  const guard_result_t s = guard_switch(h.paths, t);
  ASSERT_TRUE(s.ok) << s.error;
  EXPECT_EQ(s.files.size(), 3u);  // openxr、openvr、layer manifest；不碰使用者的設定檔
  EXPECT_EQ(slurp(guard_loader_settings_path(h.paths)), "{\"user\":1}");
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_EQ(slurp(guard_loader_settings_path(h.paths)), "{\"user\":1}");
}

TEST(VrGuard, SteamOverlayOffNeedsAppidAndManifest) {
  TempHome h;
  guard_targets_t t = targets(0, false);
  t.steam_overlay_off = true;
  put_steam_overlay_manifests(h);
  ASSERT_TRUE(guard_switch(h.paths, t).ok);
  EXPECT_FALSE(fs::exists(guard_loader_settings_path(h.paths)));  // 不是 Steam 開的（appid 0）
  ASSERT_TRUE(guard_restore(h.paths).ok);

  TempHome h2;  // 沒有 Steam overlay 的 manifest：沒東西可關
  guard_targets_t t2 = targets(2059670, false);
  t2.steam_overlay_off = true;
  ASSERT_TRUE(guard_switch(h2.paths, t2).ok);
  EXPECT_FALSE(fs::exists(guard_loader_settings_path(h2.paths)));
  ASSERT_TRUE(guard_restore(h2.paths).ok);
}

TEST(VrGuard, LeftoverZeroAndBrokenManifestsTreatedAsAbsent) {
  TempHome h;
  put(guard_layer_manifest_path(h.paths), "");
  put(guard_openxr_path(h.paths), "{truncated");
  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));

  // 單卡場次也會清掉 0 位元組的 layer manifest 殘留
  TempHome h2;
  put(guard_layer_manifest_path(h2.paths), "");
  ASSERT_TRUE(guard_switch(h2.paths, targets(2059670, false)).ok);
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h2.paths)));
  ASSERT_TRUE(guard_restore(h2.paths).ok);
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h2.paths)));
}

TEST(VrGuard, LeftoverOurManifestsTreatedAsAbsentWhileUserManifestKept) {
  TempHome h;
  const fs::path old_vr = h.paths.data_home / "viplestream" / "vr" / "2.0.507";
  put(guard_openxr_path(h.paths), guard_openxr_json(old_vr / kVrRuntimeFile));
  put(guard_layer_manifest_path(h.paths), guard_layer_manifest_json(old_vr / kVrLayerFile, 488310));
  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h.paths)));

  // 使用者自己的 OpenXR runtime 不可被誤當成殘留
  TempHome h2;
  const std::string monado = "{\"file_format_version\":\"1.0.0\",\"runtime\":{\"library_path\":\"/usr/lib/libopenxr_monado.so\"}}\n";
  put(guard_openxr_path(h2.paths), monado);
  ASSERT_TRUE(guard_switch(h2.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h2.paths).ok);
  EXPECT_EQ(slurp(guard_openxr_path(h2.paths)), monado);
}

TEST(VrGuard, LeftoverVrpathResetsToSteamVrFromLibraryFolder) {
  TempHome h;
  const fs::path steam_root = h.paths.data_home / "Steam";
  const fs::path extra_lib = h.root / "mnt" / "SteamLib";
  const fs::path steamvr = put_fake_steamvr(extra_lib, steam_root);
  const fs::path old_xrizer = h.paths.data_home / "viplestream" / "vr" / "2.0.507" / "xrizer";
  const json stale = {
    {"config", {"/home/u/.local/share/Steam/config"}},
    {"external_drivers", nullptr},
    {"jsonid", "vrpathreg"},
    {"log", {"/home/u/.local/share/Steam/logs"}},
    {"runtime", {old_xrizer.string()}},
    {"version", 1},
  };
  put(guard_openvr_path(h.paths), stale.dump(1, '\t') + "\n");

  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  const json switched = json::parse(slurp(guard_openvr_path(h.paths)));
  EXPECT_EQ(switched["runtime"], json::array({targets().xrizer_dir.string()}));

  ASSERT_TRUE(guard_restore(h.paths).ok);
  const json restored = json::parse(slurp(guard_openvr_path(h.paths)));
  EXPECT_EQ(restored["runtime"], json::array({fs::weakly_canonical(steamvr).string()}));
  EXPECT_EQ(restored["config"], json::array({"/home/u/.local/share/Steam/config"}));
}

TEST(VrGuard, LeftoverVrpathRemovesOurRuntimeWhenNoSteamVr) {
  TempHome h;
  const fs::path old_xrizer = h.paths.data_home / "viplestream" / "vr" / "2.0.507" / "xrizer";
  put(guard_openvr_path(h.paths), json({{"jsonid", "vrpathreg"}, {"runtime", {old_xrizer.string()}}, {"version", 1}}).dump(1, '\t') + "\n");

  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h.paths).ok);
  const json restored = json::parse(slurp(guard_openvr_path(h.paths)));
  ASSERT_TRUE(restored["runtime"].is_array());
  EXPECT_TRUE(restored["runtime"].empty());

  // 原本除了我們的以外還有別的 runtime 時，只移除我們那一筆
  TempHome h2;
  const fs::path old_xrizer2 = h2.paths.data_home / "viplestream" / "vr" / "2.0.507" / "xrizer";
  put(guard_openvr_path(h2.paths),
      json({{"jsonid", "vrpathreg"}, {"runtime", {"/opt/other-vr", old_xrizer2.string()}}, {"version", 1}}).dump(1, '\t') + "\n");
  ASSERT_TRUE(guard_switch(h2.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h2.paths).ok);
  const json restored2 = json::parse(slurp(guard_openvr_path(h2.paths)));
  EXPECT_EQ(restored2["runtime"], json::array({"/opt/other-vr"}));
}

TEST(VrGuard, LeftoverLoaderSettingsAndDamagedMarkerRecovery) {
  TempHome h;
  const fs::path steamvr = put_fake_steamvr(h.paths.data_home / "Steam");
  put_steam_overlay_manifests(h);
  put(guard_openvr_path(h.paths), json({{"jsonid", "vrpathreg"}, {"runtime", {steamvr.string()}}, {"version", 1}}).dump(1, '\t') + "\n");

  guard_targets_t t = targets(2059670, true);
  t.xrizer_dir = h.paths.data_home / "viplestream" / "vr" / "2.0.507" / "xrizer";
  t.runtime_so = h.paths.data_home / "viplestream" / "vr" / "2.0.507" / kVrRuntimeFile;
  t.layer_so = h.paths.data_home / "viplestream" / "vr" / "2.0.507" / kVrLayerFile;
  t.steam_overlay_off = true;
  ASSERT_TRUE(guard_switch(h.paths, t).ok);

  // 模擬斷電：marker 與 layer manifest 變成 0 位元組，四個切換過的檔都留在磁碟上
  put(h.paths.marker, "");
  put(guard_layer_manifest_path(h.paths), "");
  const guard_result_t crashed = guard_restore(h.paths);
  EXPECT_FALSE(crashed.ok);
  EXPECT_TRUE(fs::exists(h.paths.marker.string() + ".damaged"));

  // 下一次啟動：辨識全部四個檔的殘留（含與我們內容相同的 loader settings）並正確還原
  guard_targets_t t2 = targets(2059670, true);
  t2.steam_overlay_off = true;
  const guard_result_t s2 = guard_switch(h.paths, t2);
  ASSERT_TRUE(s2.ok) << s2.error;
  EXPECT_EQ(s2.files.size(), 4u);

  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_layer_manifest_path(h.paths)));
  EXPECT_FALSE(fs::exists(guard_loader_settings_path(h.paths)));
  const json vr = json::parse(slurp(guard_openvr_path(h.paths)));
  EXPECT_EQ(vr["runtime"], json::array({fs::weakly_canonical(steamvr).string()}));
}

TEST(VrGuard, ManifestWithoutAppid) {
  const json lm = json::parse(guard_layer_manifest_json("/x/libVkLayer_viple_dualgpu.so", 0));
  EXPECT_FALSE(lm["layer"].contains("enable_environment"));
  EXPECT_EQ(lm["layer"]["library_path"], "/x/libVkLayer_viple_dualgpu.so");
}

// §REVIEW-1213 M23：原檔讀不到（例：root:root 0600）時不切換、不寫標記檔、不改檔
TEST(VrGuard, UnreadableOriginalIsNotSwitched) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root can read mode 000 files";
  }
  TempHome h;
  const std::string mine = "{\"file_format_version\":\"1.0.0\",\"runtime\":{\"library_path\":\"/usr/lib/libopenxr_monado.so\"}}\n";
  put(guard_openxr_path(h.paths), mine);
  fs::permissions(guard_openxr_path(h.paths), fs::perms::none);
  const guard_result_t s = guard_switch(h.paths, targets());
  EXPECT_FALSE(s.ok);
  EXPECT_FALSE(guard_pending(h.paths));
  fs::permissions(guard_openxr_path(h.paths), fs::perms::owner_read | fs::perms::owner_write);
  EXPECT_EQ(slurp(guard_openxr_path(h.paths)), mine);
  EXPECT_FALSE(fs::exists(guard_openvr_path(h.paths)));
}

// §REVIEW-1213 M23：使用者自己建的同名 runtime（檔案在、不在我們的部署目錄）不是殘留，收場時原樣還原
TEST(VrGuard, SameFilenameUserRuntimeIsKept) {
  TempHome h;
  const fs::path own = h.root / "src" / "build" / kVrRuntimeFile;
  put(own, "elf");
  const std::string mine = guard_openxr_json(own);
  put(guard_openxr_path(h.paths), mine);
  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_EQ(slurp(guard_openxr_path(h.paths)), mine);
}

// 指到已經不在的同名檔（舊版、AppImage 的暫時掛載點）仍當成殘留
TEST(VrGuard, SameFilenameMissingTargetIsLeftover) {
  TempHome h;
  put(guard_openxr_path(h.paths), guard_openxr_json(h.root / "gone" / ".mount_x" / kVrRuntimeFile));
  ASSERT_TRUE(guard_switch(h.paths, targets()).ok);
  ASSERT_TRUE(guard_restore(h.paths).ok);
  EXPECT_FALSE(fs::exists(guard_openxr_path(h.paths)));
}
