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
  EXPECT_TRUE(is_vr_runtime_process("monado-service\n"));
  EXPECT_TRUE(is_vr_runtime_process("wivrn-server"));
  EXPECT_FALSE(is_vr_runtime_process("vrserver-helper"));
  EXPECT_FALSE(is_vr_runtime_process("steam"));
  EXPECT_FALSE(is_vr_runtime_process(""));
  // 測試行程自己不是 VR runtime；掃 /proc 不會當掉（結果依機器而定，不檢查）
  std::string who;
  (void) other_vr_runtime_running(&who);
}

TEST(VrGuard, ManifestWithoutAppid) {
  const json lm = json::parse(guard_layer_manifest_json("/x/libVkLayer_viple_dualgpu.so", 0));
  EXPECT_FALSE(lm["layer"].contains("enable_environment"));
  EXPECT_EQ(lm["layer"]["library_path"], "/x/libVkLayer_viple_dualgpu.so");
}
