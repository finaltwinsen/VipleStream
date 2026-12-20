/**
 * @file tests/unit/test_vr_win_guard.cpp
 * @brief Test src/platform/windows/vr_win_guard.*（異色瞳場次守護：HKLM OpenXR／Vulkan layer、openvrpaths、DXVK 的切換與還原）。
 *
 * 假登錄（記憶體裡的 map）＋暫存目錄的真檔案（走 safefs，跟正式 ops 同一套安全檔案操作），跑完整的
 * 切換 →「當機」（換一個新的 ops 物件，只留下登錄與檔案）→ 還原 → 再還原（no-op）。
 */
// test imports
#include "../tests_common.h"

#ifdef _WIN32

  // standard includes
  #include <cstdlib>
  #include <filesystem>
  #include <fstream>
  #include <map>
  #include <sstream>
  #include <string>

  // lib includes
  #include <nlohmann/json.hpp>

  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>

  // local imports
  #include <src/platform/windows/vr_win_guard.h>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace platf::win_vr;

namespace {

  // ── 假 ops ─────────────────────────────────────────────────────────────

  /// 登錄：機碼 → (值名稱 → 值)。檔案：真的暫存目錄（zone 只用來模擬「沒有使用者」）
  struct fake_reg_t {
    std::map<std::string, std::map<std::string, reg_value_t>> keys;
  };

  class fake_ops_t: public guard_ops_t {
  public:
    fake_ops_t(fake_reg_t &reg, fs::path appdata):
        reg_(reg),
        appdata_(std::move(appdata)) {
    }

    bool user_present = true;
    std::string sid = "S-1-5-21-1000-2000-3000-1001";
    std::string fail_create_name;  ///< create_new_file 遇到這個檔名就失敗（模擬切換中途出錯）
    std::string fail_remove_name;  ///< remove_file_if 遇到這個檔名就回 io_e::failed（模擬 err=5 鎖定）
    std::string fail_open_reg_key;  ///< reg_get 遇到這個機碼就回 other（模擬 RegOpenKeyExW 權限不足等失敗）
    int fail_remove_count = 0;  ///< 剩餘要失敗幾次（< 0＝永遠失敗）
    std::vector<std::string> logs;

    reg_value_t reg_get(const std::string &key, const std::string &value) override {
      if (!fail_open_reg_key.empty() && key == fail_open_reg_key) {
        reg_value_t v;
        v.kind = reg_value_t::kind_e::other;
        return v;
      }
      auto k = reg_.keys.find(key);
      if (k == reg_.keys.end()) {
        return {};
      }
      auto v = k->second.find(value);
      return v == k->second.end() ? reg_value_t {} : v->second;
    }

    bool reg_key_exists(const std::string &key) override {
      return reg_.keys.contains(key);
    }

    bool reg_set(const std::string &key, const std::string &value, const reg_value_t &v, std::string *) override {
      // 中間缺的機碼一併建立（同 RegCreateKeyEx）
      for (size_t pos = key.find('\\'); pos != std::string::npos; pos = key.find('\\', pos + 1)) {
        reg_.keys[key.substr(0, pos)];
      }
      reg_.keys[key][value] = v;
      return true;
    }

    bool reg_delete_value(const std::string &key, const std::string &value, std::string *) override {
      auto k = reg_.keys.find(key);
      if (k != reg_.keys.end()) {
        k->second.erase(value);
      }
      return true;
    }

    bool reg_delete_key_if_empty(const std::string &key) override {
      auto k = reg_.keys.find(key);
      if (k == reg_.keys.end() || !k->second.empty()) {
        return false;
      }
      for (const auto &[name, vals] : reg_.keys) {
        if (name.starts_with(key + "\\")) {
          return false;
        }
      }
      reg_.keys.erase(k);
      return true;
    }

    io_e read_file(zone_e z, const fs::path &p, size_t cap, std::string &out, std::string *why) override {
      return no_user(z) ? io_e::no_user : safefs::read(p, cap, out, why);
    }

    io_e write_file(zone_e z, const fs::path &p, const std::string &data, std::string *why) override {
      return no_user(z) ? io_e::no_user : safefs::write_replace(p, data, why);
    }

    io_e create_new_file(zone_e z, const fs::path &p, const std::string &data, std::string *why) override {
      if (!fail_create_name.empty() && p.filename() == fail_create_name) {
        return io_e::failed;
      }
      return no_user(z) ? io_e::no_user : safefs::create_new(p, data, why);
    }

    io_e remove_file_if(zone_e z, const fs::path &p, size_t cap, const std::function<bool(const std::string &)> &match, std::string *why) override {
      if (!fail_remove_name.empty() && p.filename() == fail_remove_name && fail_remove_count != 0) {
        if (fail_remove_count > 0) {
          --fail_remove_count;
        }
        if (why) {
          *why = "failed delete err=5";
        }
        return io_e::failed;
      }
      return no_user(z) ? io_e::no_user : safefs::remove_if(p, cap, match, why);
    }

    io_e stat(zone_e z, const fs::path &p) override {
      return no_user(z) ? io_e::no_user : safefs::stat(p);
    }

    io_e create_dir(zone_e z, const fs::path &p, std::string *why) override {
      return no_user(z) ? io_e::no_user : safefs::create_dir(p, why);
    }

    io_e remove_dir_if_empty(zone_e z, const fs::path &p) override {
      return no_user(z) ? io_e::no_user : safefs::remove_dir_if_empty(p);
    }

    std::optional<fs::path> user_local_appdata() override {
      return user_present ? std::optional<fs::path>(appdata_) : std::nullopt;
    }

    std::string user_sid() override {
      return user_present ? sid : std::string();
    }

    void log(bool, const std::string &msg) override {
      logs.push_back(msg);
    }

  private:
    bool no_user(zone_e z) const {
      return z == zone_e::user && !user_present;
    }

    fake_reg_t &reg_;
    fs::path appdata_;
  };

  // ── 小工具 ─────────────────────────────────────────────────────────────

  std::string slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

  void spit(const fs::path &p, const std::string &s) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
  }

  reg_value_t sz(const std::string &s) {
    reg_value_t v;
    v.kind = reg_value_t::kind_e::sz;
    v.sz = s;
    return v;
  }

  reg_value_t dw(uint32_t d) {
    reg_value_t v;
    v.kind = reg_value_t::kind_e::dword;
    v.dword = d;
    return v;
  }

  const std::string kBom = "\xEF\xBB\xBF";
  const std::string kSteamVrRuntime = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR";

  /// 使用者原本的 vrpath：SteamVR runtime＋server 自己的 external_drivers
  std::string user_vrpath(const std::string &server_driver = "C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.500\\viplestream") {
    json j = {{"config", {"C:\\Program Files (x86)\\Steam\\config"}}, {"external_drivers", {server_driver}}, {"jsonid", "vrpathreg"}, {"log", {"C:\\Program Files (x86)\\Steam\\logs"}}, {"runtime", {kSteamVrRuntime}}, {"version", 1}};
    return j.dump(1, '\t');
  }

  json parse_file(const fs::path &p) {
    return json::parse(slurp(p), nullptr, false);
  }

  int g_seq = 0;

  class VrWinGuard: public ::testing::Test {
  protected:
    void SetUp() override {
      const fs::path base = fs::temp_directory_path() / ("viple_wguard_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++g_seq));
      fs::remove_all(base);
      fs::create_directories(base);
      root = fs::canonical(base);  // 最終路徑（長檔名），safefs 會拿 handle 的最終路徑比對
      appdata = root / "appdata";
      vrpath = appdata / "openvr" / "openvrpaths.vrpath";
      paths.marker = root / "server" / "oddeye_guard.json";
      paths.layer_manifest_dir = root / "server" / "layer";
      fs::create_directories(paths.layer_manifest_dir);
      fs::create_directories(root / "game");
      spit(root / "install" / "dxvk" / "d3d11.dll", std::string("MZ-dxvk-d3d11\0\x01\x02", 16));
      spit(root / "install" / "dxvk" / "dxgi.dll", std::string("MZ-dxvk-dxgi\0\x03", 14));

      t.runtime_json = root / "install" / "vr" / "viple_openxr.json";
      t.opencomposite_dir = root / "install" / "vr" / "opencomposite";
      t.dxvk = true;
      t.hide_nvidia_gpu = false;
      t.game_exe_dir = root / "game";
      t.dxvk_d3d11 = root / "install" / "dxvk" / "d3d11.dll";
      t.dxvk_dxgi = root / "install" / "dxvk" / "dxgi.dll";
      t.layer_dll = root / "install" / "vr" / "VkLayer_viple_dualgpu.dll";
      t.steam_appid = 488310;

      // host 的原狀：ActiveRuntime＝SteamVR、ImplicitLayers 已有別人的 layer、vrpath 在
      reg.keys["SOFTWARE"];
      reg.keys["SOFTWARE\\Khronos"];
      reg.keys["SOFTWARE\\Khronos\\OpenXR"];
      reg.keys[kOpenXrKey][kOpenXrValue] = sz(kSteamVrRuntime + "\\steamxr_win64.json");
      reg.keys["SOFTWARE\\Khronos\\Vulkan"];
      reg.keys[kVkImplicitKey]["C:\\ProgramData\\Other\\other_layer.json"] = dw(0);
      spit(vrpath, user_vrpath());
    }

    void TearDown() override {
      std::error_code ec;
      fs::remove_all(root, ec);
    }

    fake_ops_t ops() {
      return fake_ops_t(reg, appdata);
    }

    fs::path layer_manifest() const {
      return paths.layer_manifest_dir / kLayerManifestName;
    }

    fs::path root, appdata, vrpath;
    oddeye_guard_paths_t paths;
    oddeye_guard_targets_t t;
    fake_reg_t reg;
  };

  std::string action_of(const oddeye_guard_result_t &r, const std::string &what_contains) {
    for (const auto &i : r.items) {
      if (i.what.find(what_contains) != std::string::npos) {
        return i.action;
      }
    }
    return "<none>";
  }
}  // namespace

// ── 純函式 ───────────────────────────────────────────────────────────────

TEST(VrWinGuardPure, Sha256KnownVectors) {
  EXPECT_EQ(sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(sha256_hex(std::string(1000000, 'a')), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // 尾端剛好 55／56／64 位元組（填充落在一個或兩個區塊）
  EXPECT_EQ(sha256_hex(std::string(55, 'a')), "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
  EXPECT_EQ(sha256_hex(std::string(56, 'a')), "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
  EXPECT_EQ(sha256_hex(std::string(64, 'a')), "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
}

TEST(VrWinGuardPure, VrpathSwitchStripsBomAndKeepsOtherFields) {
  std::string out, orig, err;
  bool existed = false;
  ASSERT_TRUE(oddeye_vrpath_switch(kBom + user_vrpath(), "D:\\oc", &out, &existed, &orig, &err)) << err;
  ASSERT_FALSE(out.empty());
  EXPECT_EQ(out[0], '{') << "output must not start with a BOM";
  EXPECT_EQ(out.find(kBom), std::string::npos);
  const json j = json::parse(out);
  EXPECT_EQ(j["runtime"], json::array({"D:\\oc"}));
  EXPECT_EQ(j["external_drivers"][0], "C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.500\\viplestream");
  EXPECT_EQ(j["config"][0], "C:\\Program Files (x86)\\Steam\\config");
  EXPECT_EQ(j["jsonid"], "vrpathreg");
  EXPECT_TRUE(existed);
  EXPECT_EQ(json::parse(orig), json::array({kSteamVrRuntime}));
}

TEST(VrWinGuardPure, VrpathSwitchMissingFileMakesMinimal) {
  std::string out, orig, err;
  bool existed = true;
  ASSERT_TRUE(oddeye_vrpath_switch("", "D:\\oc", &out, &existed, &orig, &err));
  EXPECT_FALSE(existed);
  const json j = json::parse(out);
  EXPECT_EQ(j["runtime"], json::array({"D:\\oc"}));
  EXPECT_EQ(j["jsonid"], "vrpathreg");
  EXPECT_EQ(j["version"], 1);
}

TEST(VrWinGuardPure, VrpathSwitchRejectsNonObject) {
  std::string out, orig, err;
  bool existed = false;
  EXPECT_FALSE(oddeye_vrpath_switch("[1,2]", "D:\\oc", &out, &existed, &orig, &err));
  EXPECT_FALSE(oddeye_vrpath_switch("{broken", "D:\\oc", &out, &existed, &orig, &err));
}

TEST(VrWinGuardPure, VrpathSwitchNonAsciiPathIsUtf8) {
  std::string out, orig, err;
  bool existed = false;
  const fs::path oc = fs::path(L"C:\\Users\\\u738b\u5c0f\u660e\\oc");
  ASSERT_TRUE(oddeye_vrpath_switch("", oc, &out, &existed, &orig, &err));
  EXPECT_EQ(json::parse(out)["runtime"][0].get<std::string>(), "C:\\Users\\\xE7\x8E\x8B\xE5\xB0\x8F\xE6\x98\x8E\\oc");
  EXPECT_EQ(path_from_u8(path_u8(oc)), oc);
}

TEST(VrWinGuardPure, VrpathRestoreOnlyTouchesRuntime) {
  std::string sw, orig, err, out;
  bool existed = false;
  ASSERT_TRUE(oddeye_vrpath_switch(user_vrpath(), "D:\\oc", &sw, &existed, &orig, &err));
  const std::string ours = json::array({"D:\\oc"}).dump();
  // 場次中 server 升級改了 external_drivers：還原只動 runtime，新的 external_drivers 留著
  json mid = json::parse(sw);
  mid["external_drivers"] = {"C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.510\\viplestream"};
  ASSERT_EQ(oddeye_vrpath_restore(mid.dump(), ours, existed, orig, "", &out), vrpath_restore_e::put_back);
  const json j = json::parse(out);
  EXPECT_EQ(j["runtime"], json::array({kSteamVrRuntime}));
  EXPECT_EQ(j["external_drivers"][0], "C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.510\\viplestream");
  EXPECT_NE(out.substr(0, 3), kBom);
}

TEST(VrWinGuardPure, VrpathRestoreSkipsWhenRuntimeChanged) {
  std::string sw, orig, err, out;
  bool existed = false;
  ASSERT_TRUE(oddeye_vrpath_switch(user_vrpath(), "D:\\oc", &sw, &existed, &orig, &err));
  json mid = json::parse(sw);
  mid["runtime"] = {"E:\\SteamVR"};
  EXPECT_EQ(oddeye_vrpath_restore(mid.dump(), json::array({"D:\\oc"}).dump(), existed, orig, "", &out), vrpath_restore_e::skip_changed);
  EXPECT_EQ(oddeye_vrpath_restore("not json", json::array({"D:\\oc"}).dump(), existed, orig, "", &out), vrpath_restore_e::skip_changed);
}

TEST(VrWinGuardPure, VrpathRestoreOriginalWithoutRuntimeErasesIt) {
  const std::string original = R"({"config":["C:\\cfg"],"version":1})";
  std::string sw, orig, err, out;
  bool existed = true;
  ASSERT_TRUE(oddeye_vrpath_switch(original, "D:\\oc", &sw, &existed, &orig, &err));
  EXPECT_FALSE(existed);
  ASSERT_EQ(oddeye_vrpath_restore(sw, json::array({"D:\\oc"}).dump(), existed, orig, "", &out), vrpath_restore_e::put_back);
  EXPECT_FALSE(json::parse(out).contains("runtime"));
  EXPECT_EQ(json::parse(out)["config"][0], "C:\\cfg");
}

TEST(VrWinGuardPure, VrpathRestoreCreatedFile) {
  std::string sw, orig, err, out;
  bool existed = false;
  ASSERT_TRUE(oddeye_vrpath_switch("", "D:\\oc", &sw, &existed, &orig, &err));
  const std::string ours = json::array({"D:\\oc"}).dump();
  // 我們建的、整份沒變：刪檔
  EXPECT_EQ(oddeye_vrpath_restore(sw, ours, existed, orig, sha256_hex(sw), &out), vrpath_restore_e::remove_file);
  // 我們建的、但 SteamVR 之後加了 external_drivers：只拿掉 runtime
  json mid = json::parse(sw);
  mid["external_drivers"] = {"C:\\drv"};
  ASSERT_EQ(oddeye_vrpath_restore(mid.dump(), ours, existed, orig, sha256_hex(sw), &out), vrpath_restore_e::put_back);
  EXPECT_FALSE(json::parse(out).contains("runtime"));
  EXPECT_EQ(json::parse(out)["external_drivers"][0], "C:\\drv");
}

TEST(VrWinGuardPure, LayerManifestMirrorsLinux) {
  const json j = json::parse(oddeye_layer_manifest_json("C:\\Program Files\\VipleStream-Server\\vr\\VkLayer_viple_dualgpu.dll", 488310));
  EXPECT_EQ(j["file_format_version"], "1.2.0");
  EXPECT_EQ(j["layer"]["name"], "VK_LAYER_VIPLE_dualgpu");
  EXPECT_EQ(j["layer"]["type"], "GLOBAL");
  EXPECT_EQ(j["layer"]["library_path"], "C:\\Program Files\\VipleStream-Server\\vr\\VkLayer_viple_dualgpu.dll");
  EXPECT_EQ(j["layer"]["api_version"], "1.3.0");
  EXPECT_EQ(j["layer"]["disable_environment"]["VIPLE_VR_LAYER_DISABLE"], "1");
  EXPECT_EQ(j["layer"]["enable_environment"]["SteamAppId"], "488310");
  EXPECT_FALSE(json::parse(oddeye_layer_manifest_json("C:\\x.dll", 0))["layer"].contains("enable_environment"));
}

TEST(VrWinGuardPure, DxvkConf) {
  EXPECT_NE(oddeye_dxvk_conf(false).find("dxgi.hideNvidiaGpu = False\n"), std::string::npos);
  EXPECT_NE(oddeye_dxvk_conf(true).find("dxgi.hideNvidiaGpu = True\n"), std::string::npos);
  EXPECT_NE(oddeye_dxvk_conf(true).find("\ndxgi.syncInterval = 0\n"), std::string::npos);
}

// ── 完整流程 ─────────────────────────────────────────────────────────────

TEST_F(VrWinGuard, SwitchCrashRestoreIdempotent) {
  const std::string vrpath_before = slurp(vrpath);
  {
    auto o = ops();
    const auto r = oddeye_guard_switch(o, paths, t);
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.items.size(), 7u);  // ActiveRuntime、vrpath、3 個 DXVK、manifest、layer 登錄
  }
  // 切換後的狀態
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, path_u8(t.runtime_json));
  const std::string vp = slurp(vrpath);
  EXPECT_EQ(vp[0], '{');
  EXPECT_EQ(vp.find(kBom), std::string::npos);
  const json vj = json::parse(vp);
  EXPECT_EQ(vj["runtime"], json::array({path_u8(t.opencomposite_dir)}));
  EXPECT_EQ(vj["external_drivers"][0], "C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.500\\viplestream");
  EXPECT_EQ(slurp(root / "game" / "d3d11.dll"), slurp(t.dxvk_d3d11));
  EXPECT_EQ(slurp(root / "game" / "dxgi.dll"), slurp(t.dxvk_dxgi));
  EXPECT_NE(slurp(root / "game" / "dxvk.conf").find("dxgi.hideNvidiaGpu = False"), std::string::npos);
  const json lm = parse_file(layer_manifest());
  EXPECT_EQ(lm["layer"]["library_path"], path_u8(t.layer_dll));
  EXPECT_EQ(lm["layer"]["enable_environment"]["SteamAppId"], "488310");
  const reg_value_t lv = reg.keys[kVkImplicitKey][path_u8(layer_manifest())];
  EXPECT_EQ(lv.kind, reg_value_t::kind_e::dword);
  EXPECT_EQ(lv.dword, 0u);
  EXPECT_TRUE(fs::exists(paths.marker));

  // 「當機」：原本的 ops 物件沒了，新起的 server 只看得到登錄與檔案
  auto o2 = ops();
  ASSERT_TRUE(oddeye_guard_pending(o2, paths));
  const auto rr = oddeye_guard_restore(o2, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(rr.items.size(), 7u);
  for (const auto &i : rr.items) {
    EXPECT_TRUE(i.action == "restored" || i.action == "removed") << i.what << " " << i.action << " " << i.detail;
  }
  EXPECT_FALSE(oddeye_guard_pending(o2, paths));
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  EXPECT_EQ(json::parse(slurp(vrpath)), json::parse(vrpath_before));
  EXPECT_EQ(slurp(vrpath).find(kBom), std::string::npos);
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_FALSE(fs::exists(root / "game" / "dxgi.dll"));
  EXPECT_FALSE(fs::exists(root / "game" / "dxvk.conf"));
  EXPECT_FALSE(fs::exists(layer_manifest()));
  EXPECT_FALSE(reg.keys[kVkImplicitKey].contains(path_u8(layer_manifest())));
  EXPECT_TRUE(reg.keys[kVkImplicitKey].contains("C:\\ProgramData\\Other\\other_layer.json"));

  // 第二次還原：no-op
  const auto r3 = oddeye_guard_restore(o2, paths);
  EXPECT_TRUE(r3.ok);
  EXPECT_TRUE(r3.items.empty());
}

TEST_F(VrWinGuard, NoTempFilesLeftBehind) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  for (const auto &d : {vrpath.parent_path(), root / "game", root / "server", paths.layer_manifest_dir}) {
    for (const auto &e : fs::directory_iterator(d)) {
      EXPECT_EQ(e.path().filename().wstring().find(L"viple-tmp"), std::wstring::npos) << e.path().string();
    }
  }
}

TEST_F(VrWinGuard, RestoreOnlyTouchesRuntimeAndKeepsNewFields) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  // 場次中 server 升級：external_drivers 換成新版路徑
  json mid = parse_file(vrpath);
  mid["external_drivers"] = {"C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.510\\viplestream"};
  spit(vrpath, mid.dump(1, '\t'));
  const auto r = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "restored");
  const json j = parse_file(vrpath);
  EXPECT_EQ(j["runtime"], json::array({kSteamVrRuntime}));
  EXPECT_EQ(j["external_drivers"][0], "C:\\Program Files\\VipleStream-Server\\config\\steamvr\\2.0.510\\viplestream");
}

TEST_F(VrWinGuard, RestoreSkipsWhenUserChangedRuntimeOrActiveRuntime) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  json mid = parse_file(vrpath);
  mid["runtime"] = {"E:\\OtherVR"};
  const std::string changed = mid.dump(1, '\t');
  spit(vrpath, changed);
  reg.keys[kOpenXrKey][kOpenXrValue] = sz("E:\\OtherVR\\openxr.json");
  const auto r = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "skipped-changed");
  EXPECT_EQ(action_of(r, "ActiveRuntime"), "skipped-changed");
  EXPECT_EQ(slurp(vrpath), changed);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, "E:\\OtherVR\\openxr.json");
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, MissingVrpathIsCreatedAndRemoved) {
  fs::remove_all(appdata / "openvr");
  auto o = ops();
  const auto r = oddeye_guard_switch(o, paths, t);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "created");
  const json j = parse_file(vrpath);
  EXPECT_EQ(j["runtime"], json::array({path_u8(t.opencomposite_dir)}));
  EXPECT_EQ(j["jsonid"], "vrpathreg");
  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(action_of(rr, "openvrpaths.vrpath"), "removed");
  EXPECT_FALSE(fs::exists(vrpath));
  EXPECT_FALSE(fs::exists(appdata / "openvr")) << "the directory we created should go away when empty";
}

TEST_F(VrWinGuard, MissingVrpathChangedByOthersKeepsFile) {
  fs::remove_all(appdata / "openvr");
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  json mid = parse_file(vrpath);
  mid["external_drivers"] = {"C:\\drv"};
  spit(vrpath, mid.dump());
  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(action_of(rr, "openvrpaths.vrpath"), "restored");
  const json j = parse_file(vrpath);
  EXPECT_FALSE(j.contains("runtime"));
  EXPECT_EQ(j["external_drivers"][0], "C:\\drv");
}

TEST_F(VrWinGuard, BomInOriginalVrpathIsReadAndNotWritten) {
  spit(vrpath, kBom + user_vrpath());
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_EQ(slurp(vrpath)[0], '{');
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  const std::string after = slurp(vrpath);
  EXPECT_EQ(after[0], '{');
  EXPECT_EQ(json::parse(after)["runtime"], json::array({kSteamVrRuntime}));
}

TEST_F(VrWinGuard, DxvkRefusesToOverwriteAndChangesNothing) {
  spit(root / "game" / "dxgi.dll", "user's own dxgi");
  const std::string vrpath_before = slurp(vrpath);
  const auto reg_before = reg.keys;
  auto o = ops();
  const auto r = oddeye_guard_switch(o, paths, t);
  EXPECT_FALSE(r.ok);
  EXPECT_NE(r.error.find("dxgi.dll"), std::string::npos) << r.error;
  EXPECT_EQ(slurp(root / "game" / "dxgi.dll"), "user's own dxgi");
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_EQ(slurp(vrpath), vrpath_before);
  EXPECT_EQ(reg.keys.size(), reg_before.size());
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  EXPECT_FALSE(fs::exists(paths.marker));
}

TEST_F(VrWinGuard, DxvkRemovalIsHashChecked) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  spit(root / "game" / "d3d11.dll", "replaced by a game update");
  const auto r = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(action_of(r, "d3d11.dll"), "skipped-changed");
  EXPECT_EQ(action_of(r, "dxgi.dll"), "removed");
  EXPECT_EQ(action_of(r, "dxvk.conf"), "removed");
  EXPECT_EQ(slurp(root / "game" / "d3d11.dll"), "replaced by a game update");
  EXPECT_FALSE(fs::exists(root / "game" / "dxgi.dll"));
}

TEST_F(VrWinGuard, DxvkLogsCreatedDuringSessionAreRemoved) {
  // 切換前就有 d3d11 的 log（使用者自己跑過 DXVK）；dxgi 的 log 是這一場才產生的
  spit(root / "game" / "pong_waves_vr_d3d11.log", "user's earlier log");
  t.dxvk_log_names = {L"pong_waves_vr_d3d11.log", L"pong_waves_vr_dxgi.log", L"..\\escape.log"};
  auto o = ops();
  const auto r = oddeye_guard_switch(o, paths, t);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.items.size(), 7u);  // log 沒有切換步驟；不安全的檔名直接略過
  spit(root / "game" / "pong_waves_vr_d3d11.log", "user's earlier log + this session");
  spit(root / "game" / "pong_waves_vr_dxgi.log", "this session");
  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(action_of(rr, "pong_waves_vr_d3d11.log"), "skipped-existed");
  EXPECT_EQ(action_of(rr, "pong_waves_vr_dxgi.log"), "removed");
  EXPECT_EQ(action_of(rr, "escape.log"), "<none>");
  EXPECT_TRUE(fs::exists(root / "game" / "pong_waves_vr_d3d11.log"));
  EXPECT_FALSE(fs::exists(root / "game" / "pong_waves_vr_dxgi.log"));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, DxvkLogNotWrittenIsSkipped) {
  t.dxvk_log_names = {L"pong_waves_vr_d3d11.log"};
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(action_of(rr, "pong_waves_vr_d3d11.log"), "skipped-missing");
}

TEST_F(VrWinGuard, DxvkSubdirPlacementAndCleanup) {
  const fs::path sub = root / "game" / "Proj" / "Binaries" / "Win64";
  fs::create_directories(sub);
  t.game_exe_dir = sub;
  t.hide_nvidia_gpu = false;
  t.dxvk_log_names = {L"Proj-Win64-Shipping_d3d11.log", L"Proj-Win64-Shipping_dxgi.log"};
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_TRUE(fs::exists(sub / "d3d11.dll"));
  EXPECT_TRUE(fs::exists(sub / "dxgi.dll"));
  EXPECT_TRUE(fs::exists(sub / "dxvk.conf"));
  EXPECT_NE(slurp(sub / "dxvk.conf").find("dxgi.hideNvidiaGpu = False"), std::string::npos);
  spit(sub / "Proj-Win64-Shipping_d3d11.log", "dxvk log");
  spit(sub / "Proj-Win64-Shipping_dxgi.log", "dxgi log");

  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_FALSE(fs::exists(sub / "d3d11.dll"));
  EXPECT_FALSE(fs::exists(sub / "dxgi.dll"));
  EXPECT_FALSE(fs::exists(sub / "dxvk.conf"));
  EXPECT_FALSE(fs::exists(sub / "Proj-Win64-Shipping_d3d11.log"));
  EXPECT_FALSE(fs::exists(sub / "Proj-Win64-Shipping_dxgi.log"));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, NoDxvkNoLayerTouchesOnlyRuntimes) {
  t.dxvk = false;
  t.layer_dll.clear();
  const auto reg_before = reg.keys[kVkImplicitKey];
  auto o = ops();
  const auto r = oddeye_guard_switch(o, paths, t);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(r.items.size(), 2u);
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_FALSE(fs::exists(layer_manifest()));
  EXPECT_EQ(reg.keys[kVkImplicitKey].size(), reg_before.size());
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
}

TEST_F(VrWinGuard, OpenXrNativeSkipsVrpathSwitchAndRestore) {
  const std::string vrpath_before = slurp(vrpath);
  t.opencomposite_dir.clear();
  t.layer_dll.clear();
  auto o = ops();
  const auto r = oddeye_guard_switch(o, paths, t);
  ASSERT_TRUE(r.ok) << r.error;
  // 只有 ActiveRuntime + 3 個 DXVK 檔；不寫 vrpath、也沒有 layer
  EXPECT_EQ(r.items.size(), 4u);
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "<none>");
  EXPECT_EQ(slurp(vrpath), vrpath_before);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, path_u8(t.runtime_json));
  EXPECT_TRUE(fs::exists(root / "game" / "d3d11.dll"));

  // 標記檔裡沒有 vrpath 項
  const json marker = parse_file(paths.marker);
  for (const auto &e : marker["entries"]) {
    EXPECT_NE(e.value("type", std::string()), "vrpath");
  }

  const auto rr = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(rr.ok) << rr.error;
  EXPECT_EQ(rr.items.size(), 4u);
  EXPECT_EQ(action_of(rr, "openvrpaths.vrpath"), "<none>");
  EXPECT_EQ(slurp(vrpath), vrpath_before);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, LayerKeyCreatedIsRemoved) {
  reg.keys.erase(kVkImplicitKey);
  reg.keys.erase("SOFTWARE\\Khronos\\Vulkan");
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_TRUE(reg.keys.contains(kVkImplicitKey));
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  EXPECT_FALSE(reg.keys.contains(kVkImplicitKey));
  EXPECT_FALSE(reg.keys.contains("SOFTWARE\\Khronos\\Vulkan"));
  EXPECT_TRUE(reg.keys.contains("SOFTWARE\\Khronos")) << "pre-existing parent must stay";
}

TEST_F(VrWinGuard, LayerKeyPreExistingStays) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  ASSERT_TRUE(reg.keys.contains(kVkImplicitKey));
  EXPECT_EQ(reg.keys[kVkImplicitKey].size(), 1u);
  EXPECT_TRUE(reg.keys[kVkImplicitKey].contains("C:\\ProgramData\\Other\\other_layer.json"));
}

TEST_F(VrWinGuard, LayerValueAlreadyPresentIsPutBack) {
  // 上一場當機時標記檔沒了，但登錄值還在（DWORD 1＝停用）：還原回 1，不刪
  reg.keys[kVkImplicitKey][path_u8(layer_manifest())] = dw(1);
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_EQ(reg.keys[kVkImplicitKey][path_u8(layer_manifest())].dword, 0u);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  EXPECT_EQ(reg.keys[kVkImplicitKey][path_u8(layer_manifest())].dword, 1u);
}

TEST_F(VrWinGuard, EmptyOriginalActiveRuntime) {
  reg.keys[kOpenXrKey][kOpenXrValue] = sz("");
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  ASSERT_TRUE(reg.keys[kOpenXrKey].contains(kOpenXrValue)) << "empty string must come back, not be deleted";
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].kind, reg_value_t::kind_e::sz);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, "");
}

TEST_F(VrWinGuard, AbsentActiveRuntimeKeyIsRemoved) {
  reg.keys.erase(kOpenXrKey);
  reg.keys.erase("SOFTWARE\\Khronos\\OpenXR");
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, path_u8(t.runtime_json));
  const auto r = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(action_of(r, "ActiveRuntime"), "removed");
  EXPECT_FALSE(reg.keys.contains(kOpenXrKey));
  EXPECT_FALSE(reg.keys.contains("SOFTWARE\\Khronos\\OpenXR"));
}

TEST_F(VrWinGuard, ExpandSzActiveRuntimeKeepsType) {
  reg_value_t v;
  v.kind = reg_value_t::kind_e::expand_sz;
  v.sz = "%ProgramFiles%\\X\\x.json";
  reg.keys[kOpenXrKey][kOpenXrValue] = v;
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].kind, reg_value_t::kind_e::expand_sz);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, "%ProgramFiles%\\X\\x.json");
}

TEST_F(VrWinGuard, ActiveRuntimeUnexpectedTypeRefused) {
  reg.keys[kOpenXrKey][kOpenXrValue] = dw(5);
  auto o = ops();
  EXPECT_FALSE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_FALSE(fs::exists(paths.marker));
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].dword, 5u);
}

// §REVIEW-1215 SV-R019：開機碼失敗（非找不到）會回 other，切換必須拒絕且不留下會刪值的標記檔
TEST_F(VrWinGuard, RegOpenFailureRefusesSwitchWithoutDeletingMarker) {
  const std::string vrpath_before = slurp(vrpath);
  const std::string active_before = reg.keys[kOpenXrKey][kOpenXrValue].sz;
  const auto implicit_before = reg.keys[kVkImplicitKey];

  // 1. OpenXR 機碼開失敗 → other
  {
    auto o = ops();
    o.fail_open_reg_key = kOpenXrKey;
    const auto r = oddeye_guard_switch(o, paths, t);
    EXPECT_FALSE(r.ok);
    EXPECT_FALSE(fs::exists(paths.marker));
    EXPECT_FALSE(oddeye_guard_pending(o, paths));
    EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, active_before);
    EXPECT_EQ(slurp(vrpath), vrpath_before);
    EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));

    // 恢復可開機碼後還原應為 no-op，不影響原本的 ActiveRuntime
    o.fail_open_reg_key.clear();
    const auto rr = oddeye_guard_restore(o, paths);
    EXPECT_TRUE(rr.ok);
    EXPECT_TRUE(rr.items.empty());
    ASSERT_TRUE(reg.keys[kOpenXrKey].contains(kOpenXrValue));
    EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, active_before);
  }

  // 2. Vulkan ImplicitLayers 機碼開失敗 → other
  {
    auto o = ops();
    o.fail_open_reg_key = kVkImplicitKey;
    const auto r = oddeye_guard_switch(o, paths, t);
    EXPECT_FALSE(r.ok);
    EXPECT_FALSE(fs::exists(paths.marker));
    EXPECT_FALSE(oddeye_guard_pending(o, paths));
    EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, active_before);
    EXPECT_EQ(slurp(vrpath), vrpath_before);
    EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
    EXPECT_FALSE(fs::exists(layer_manifest()));
    EXPECT_EQ(reg.keys[kVkImplicitKey].size(), implicit_before.size());
    EXPECT_TRUE(reg.keys[kVkImplicitKey].contains("C:\\ProgramData\\Other\\other_layer.json"));
  }
}

TEST_F(VrWinGuard, NoUserAtRestoreKeepsUserItemsForLater) {
  {
    auto o = ops();
    ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  }
  // 當機後開機、還沒人登入：HKLM 與 server 地盤照還，使用者地盤的留著
  auto o = ops();
  o.user_present = false;
  const auto r = oddeye_guard_restore(o, paths);
  EXPECT_FALSE(r.ok);
  EXPECT_EQ(action_of(r, "ActiveRuntime"), "restored");
  EXPECT_EQ(action_of(r, "VkLayer_viple_dualgpu.json"), "removed");
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "failed");
  EXPECT_EQ(action_of(r, "d3d11.dll"), "failed");
  EXPECT_TRUE(oddeye_guard_pending(o, paths));
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  // 使用者登入後再還原：只處理剩下的四項
  o.user_present = true;
  const auto r2 = oddeye_guard_restore(o, paths);
  ASSERT_TRUE(r2.ok) << r2.error;
  EXPECT_EQ(r2.items.size(), 4u);
  for (const auto &i : r2.items) {
    EXPECT_TRUE(i.action == "restored" || i.action == "removed") << i.what << " " << i.action;
  }
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_EQ(parse_file(vrpath)["runtime"], json::array({kSteamVrRuntime}));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, DifferentUserDoesNotRestoreUserItems) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  o.sid = "S-1-5-21-9-9-9-1002";
  const auto r = oddeye_guard_restore(o, paths);
  EXPECT_FALSE(r.ok);
  EXPECT_EQ(action_of(r, "openvrpaths.vrpath"), "failed");
  EXPECT_TRUE(fs::exists(root / "game" / "d3d11.dll"));
  o.sid = "S-1-5-21-1000-2000-3000-1001";
  EXPECT_TRUE(oddeye_guard_restore(o, paths).ok);
}

TEST_F(VrWinGuard, FailureMidSwitchRollsBack) {
  const std::string vrpath_before = slurp(vrpath);
  auto o = ops();
  o.fail_create_name = "dxgi.dll";
  const auto r = oddeye_guard_switch(o, paths, t);
  EXPECT_FALSE(r.ok);
  EXPECT_NE(r.error.find("dxgi.dll"), std::string::npos) << r.error;
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  EXPECT_EQ(json::parse(slurp(vrpath)), json::parse(vrpath_before));
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_FALSE(fs::exists(layer_manifest()));
  EXPECT_FALSE(reg.keys[kVkImplicitKey].contains(path_u8(layer_manifest())));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, SwitchWithPendingMarkerRestoresFirst) {
  {
    auto o = ops();
    ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  }
  // 沒還原就又開一場（上一場當機）：先還原、再切換；最後一次還原後回到最原始的狀態
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  ASSERT_TRUE(oddeye_guard_restore(o, paths).ok);
  EXPECT_EQ(reg.keys[kOpenXrKey][kOpenXrValue].sz, kSteamVrRuntime + "\\steamxr_win64.json");
  EXPECT_EQ(parse_file(vrpath)["runtime"], json::array({kSteamVrRuntime}));
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
}

TEST_F(VrWinGuard, DamagedMarkerLeavesEverything) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  spit(paths.marker, "{ not json");
  const auto r = oddeye_guard_restore(o, paths);
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(fs::exists(paths.marker));
  fs::path damaged = paths.marker;
  damaged += ".damaged";
  EXPECT_EQ(slurp(damaged), "{ not json");
  EXPECT_TRUE(fs::exists(root / "game" / "d3d11.dll")) << "nothing is touched with a damaged marker";
}

TEST_F(VrWinGuard, NoUserAtSwitchRefuses) {
  auto o = ops();
  o.user_present = false;
  EXPECT_FALSE(oddeye_guard_switch(o, paths, t).ok);
  EXPECT_FALSE(fs::exists(paths.marker));
}

// ── 安全檔案操作 ─────────────────────────────────────────────────────────

TEST_F(VrWinGuard, SafefsRejectsHardLinks) {
  const fs::path victim = root / "victim.txt";
  const fs::path link = root / "game" / "dxgi.dll";
  spit(victim, "precious");
  ASSERT_TRUE(CreateHardLinkW(link.c_str(), victim.c_str(), nullptr));
  std::string why;
  EXPECT_EQ(safefs::write_replace(link, "overwrite", &why), io_e::unsafe) << why;
  EXPECT_EQ(safefs::remove_if(link, 1024, [](const std::string &) {
    return true;
  },
                              &why),
            io_e::unsafe);
  std::string out;
  EXPECT_EQ(safefs::read(link, 1024, out, &why), io_e::unsafe);
  EXPECT_EQ(slurp(victim), "precious");
  EXPECT_TRUE(fs::exists(link));
}

TEST_F(VrWinGuard, SafefsRejectsJunctionDirectory) {
  const fs::path target = root / "elsewhere";
  const fs::path junction = root / "game" / "sub";
  fs::create_directories(target);
  const std::wstring cmd = L"cmd /c mklink /J \"" + junction.wstring() + L"\" \"" + target.wstring() + L"\" >nul 2>nul";
  if (_wsystem(cmd.c_str()) != 0 || !fs::exists(junction)) {
    GTEST_SKIP() << "cannot create a junction here";
  }
  std::string why;
  EXPECT_EQ(safefs::create_new(junction / "d3d11.dll", "x", &why), io_e::unsafe) << why;
  EXPECT_EQ(safefs::write_replace(junction / "openvrpaths.vrpath", "x", &why), io_e::unsafe) << why;
  EXPECT_EQ(safefs::create_dir(junction / "openvr", &why), io_e::unsafe) << why;
  EXPECT_EQ(safefs::stat(junction), io_e::unsafe);
  EXPECT_TRUE(fs::is_empty(target));
  // 祖先層是 junction：最終路徑對不上
  fs::create_directories(target / "deeper");
  EXPECT_EQ(safefs::create_new(junction / "deeper" / "d3d11.dll", "x", &why), io_e::unsafe) << why;
  EXPECT_FALSE(fs::exists(target / "deeper" / "d3d11.dll"));
  RemoveDirectoryW(junction.c_str());
}

TEST_F(VrWinGuard, SafefsRejectsSymlinkFile) {
  const fs::path victim = root / "victim.txt";
  const fs::path link = root / "game" / "dxvk.conf";
  spit(victim, "precious");
  if (!CreateSymbolicLinkW(link.c_str(), victim.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
    GTEST_SKIP() << "symlinks need developer mode or admin";
  }
  std::string why;
  EXPECT_EQ(safefs::write_replace(link, "x", &why), io_e::unsafe);
  EXPECT_EQ(safefs::create_new(link, "x", &why), io_e::exists);
  EXPECT_EQ(safefs::remove_if(link, 1024, [](const std::string &) {
    return true;
  },
                              &why),
            io_e::unsafe);
  EXPECT_EQ(slurp(victim), "precious");
}

TEST_F(VrWinGuard, SafefsCreateNewNeverOverwrites) {
  const fs::path p = root / "game" / "d3d11.dll";
  std::string why;
  ASSERT_EQ(safefs::create_new(p, "first", &why), io_e::ok) << why;
  EXPECT_EQ(safefs::create_new(p, "second", &why), io_e::exists);
  EXPECT_EQ(slurp(p), "first");
  ASSERT_EQ(safefs::write_replace(p, "third", &why), io_e::ok) << why;
  EXPECT_EQ(slurp(p), "third");
  EXPECT_EQ(safefs::remove_if(p, 1024, [](const std::string &s) {
    return s == "nope";
  },
                              &why),
            io_e::changed);
  EXPECT_TRUE(fs::exists(p));
  EXPECT_EQ(safefs::remove_if(p, 1024, [](const std::string &s) {
    return s == "third";
  },
                              &why),
            io_e::ok);
  EXPECT_FALSE(fs::exists(p));
  EXPECT_EQ(safefs::remove_if(p, 1024, [](const std::string &) {
    return true;
  },
                              &why),
            io_e::missing);
}

TEST_F(VrWinGuard, HeldDirectoryHandleBlocksRename) {
  // safefs 的 open_dir 靠這個行為：握著（FILE_LIST_DIRECTORY、不給 FILE_SHARE_DELETE）的目錄與它的祖先都不能被改名，
  // 操作期間沒人能把目錄換成 junction。只有 FILE_READ_ATTRIBUTES 的 handle 擋不住（12-08 實測），所以這裡釘住正確的組合
  const fs::path gp = root / "gp", par = gp / "par";
  fs::create_directories(par);
  HANDLE h = CreateFileW(par.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  EXPECT_FALSE(MoveFileExW(par.c_str(), (gp / "par2").c_str(), 0));
  EXPECT_FALSE(MoveFileExW(gp.c_str(), (root / "gp2").c_str(), 0));
  CloseHandle(h);
  EXPECT_TRUE(MoveFileExW(par.c_str(), (gp / "par2").c_str(), 0)) << "rename works again once the handle is closed";
}

TEST_F(VrWinGuard, SafefsRejectsUncAndRelative) {
  std::string why, out;
  EXPECT_EQ(safefs::write_replace("\\\\server\\share\\x.txt", "x", &why), io_e::unsafe);
  EXPECT_EQ(safefs::write_replace("//server/share/x.txt", "x", &why), io_e::unsafe);
  EXPECT_EQ(safefs::read("relative\\x.txt", 10, out, &why), io_e::unsafe);
  EXPECT_EQ(safefs::create_new(root / "game" / ".." / "x.txt", "x", &why), io_e::unsafe);
}

TEST_F(VrWinGuard, RestoreRetriesTransientDeleteFailureAndSucceeds) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  // 模擬遊戲行程還在結束中：前 3 次刪 dxgi.dll 回 err=5，第 4 次成功
  o.fail_remove_name = "dxgi.dll";
  o.fail_remove_count = 3;
  std::vector<int> sleeps;
  restore_retry_t retry;
  retry.max_wait_ms = 10000;
  retry.interval_ms = 500;
  retry.sleep_fn = [&](int ms) {
    sleeps.push_back(ms);
  };
  const auto r = oddeye_guard_restore(o, paths, retry);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_EQ(sleeps.size(), 3u);
  EXPECT_EQ(action_of(r, "dxgi.dll"), "removed");
  EXPECT_FALSE(fs::exists(root / "game" / "dxgi.dll"));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, RestoreRetryExhaustedKeepsMarkerForNextTry) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  // 超過 10 秒仍被鎖住：重試上限到就記 log、把沒清掉的留在標記檔，下一場或下次啟動再清
  o.fail_remove_name = "dxgi.dll";
  o.fail_remove_count = -1;
  int total_ms = 0;
  int sleep_calls = 0;
  restore_retry_t retry;
  retry.max_wait_ms = 10000;
  retry.interval_ms = 500;
  retry.sleep_fn = [&](int ms) {
    total_ms += ms;
    ++sleep_calls;
  };
  const auto r = oddeye_guard_restore(o, paths, retry);
  EXPECT_FALSE(r.ok);
  EXPECT_EQ(total_ms, 10000);
  EXPECT_EQ(sleep_calls, 20);
  EXPECT_EQ(action_of(r, "dxgi.dll"), "failed");
  EXPECT_EQ(action_of(r, "d3d11.dll"), "removed");
  EXPECT_TRUE(fs::exists(root / "game" / "dxgi.dll"));
  EXPECT_TRUE(oddeye_guard_pending(o, paths));

  // 下一次再呼叫（已解鎖）就能清掉剩下的 dxgi.dll 與標記檔
  o.fail_remove_count = 0;
  const auto r2 = oddeye_guard_restore(o, paths, retry);
  ASSERT_TRUE(r2.ok) << r2.error;
  EXPECT_EQ(r2.items.size(), 1u);
  EXPECT_EQ(action_of(r2, "dxgi.dll"), "removed");
  EXPECT_FALSE(fs::exists(root / "game" / "dxgi.dll"));
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
}

TEST_F(VrWinGuard, RestoreNoWaitThenSucceedsAfterUserLogin) {
  auto o = ops();
  ASSERT_TRUE(oddeye_guard_switch(o, paths, t).ok);
  // 模擬當機重開時沒有使用者登入，且呼叫端用 max_wait_ms=0（不等待）補還原
  o.user_present = false;
  restore_retry_t retry;
  retry.max_wait_ms = 0;
  bool slept = false;
  retry.sleep_fn = [&](int) {
    slept = true;
  };
  const auto r1 = oddeye_guard_restore(o, paths, retry);
  EXPECT_FALSE(r1.ok);
  EXPECT_FALSE(slept);
  EXPECT_TRUE(oddeye_guard_pending(o, paths));
  EXPECT_TRUE(fs::exists(root / "game" / "d3d11.dll"));
  // 使用者登入後再次用 max_wait_ms=0 呼叫即可把剩下的使用者項目清掉
  o.user_present = true;
  const auto r2 = oddeye_guard_restore(o, paths, retry);
  ASSERT_TRUE(r2.ok) << r2.error;
  EXPECT_FALSE(slept);
  EXPECT_FALSE(oddeye_guard_pending(o, paths));
  EXPECT_FALSE(fs::exists(root / "game" / "d3d11.dll"));
  EXPECT_FALSE(fs::exists(root / "game" / "dxgi.dll"));
  EXPECT_FALSE(fs::exists(root / "game" / "dxvk.conf"));
}

#endif  // _WIN32
