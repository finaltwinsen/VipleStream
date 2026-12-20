/**
 * @file tests/unit/test_vr_win_game_probe.cpp
 * @brief Test src/vr/vr_win_game_probe.h 與 vr_win_runtime_policy.h 的 resolve_game（PE 匯入表解析器、Unity／Unreal／一般佈局、
 *        歧義佈局、反作弊、D3D12／Vulkan、遊戲自帶 dxgi.dll、OpenXR-native、以及 resolve_game 生命週期）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

// local imports
#include <src/vr/vr_win_game_probe.h>
#include <src/vr/vr_win_runtime_policy.h>

namespace gp = vr::win_game_probe;
namespace wr = vr::win_runtime;
namespace fs = std::filesystem;

namespace {

  void put_u16(std::string &buf, size_t off, uint16_t v) {
    buf[off + 0] = static_cast<char>(v & 0xFFu);
    buf[off + 1] = static_cast<char>((v >> 8) & 0xFFu);
  }

  void put_u32(std::string &buf, size_t off, uint32_t v) {
    buf[off + 0] = static_cast<char>(v & 0xFFu);
    buf[off + 1] = static_cast<char>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<char>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<char>((v >> 24) & 0xFFu);
  }

  /// 建立最小合成 PE32 / PE32+ 緩衝區（含 .idata 區段與標準／delay-load 匯入表）
  std::string make_synthetic_pe(bool pe64, const std::vector<std::string> &import_dlls, const std::vector<std::string> &delay_dlls = {}) {
    constexpr size_t kLfanew = 0x40;
    constexpr size_t kCoff = kLfanew + 4;
    constexpr size_t kOpt = kCoff + 20;
    const size_t opt_size = pe64 ? 240 : 224;
    const size_t dd_count_off = kOpt + (pe64 ? 108 : 92);
    const size_t dd_off = kOpt + (pe64 ? 112 : 96);
    const size_t sec_off = kOpt + opt_size;
    constexpr size_t kRawOff = 0x200;
    constexpr uint32_t kSecVa = 0x1000;

    // 計算 .idata 大小
    const size_t imp_bytes = import_dlls.empty() ? 0 : (import_dlls.size() + 1) * 20;
    const size_t del_bytes = delay_dlls.empty() ? 0 : (delay_dlls.size() + 1) * 32;
    size_t str_bytes = 0;
    for (const auto &s : import_dlls) {
      str_bytes += s.size() + 1;
    }
    for (const auto &s : delay_dlls) {
      str_bytes += s.size() + 1;
    }
    const size_t idata_size = std::max<size_t>(imp_bytes + del_bytes + str_bytes, 32);

    std::string pe(kRawOff + idata_size, '\0');
    // DOS header
    pe[0] = 'M';
    pe[1] = 'Z';
    put_u32(pe, 0x3C, static_cast<uint32_t>(kLfanew));
    // PE signature + COFF
    pe[kLfanew + 0] = 'P';
    pe[kLfanew + 1] = 'E';
    put_u16(pe, kCoff + 2, 1);  // NumberOfSections
    put_u16(pe, kCoff + 16, static_cast<uint16_t>(opt_size));
    // Optional header
    put_u16(pe, kOpt, pe64 ? 0x020Bu : 0x010Bu);
    put_u32(pe, dd_count_off, 16);

    // Section header (.idata)
    std::memcpy(pe.data() + sec_off, ".idata\0\0", 8);
    put_u32(pe, sec_off + 8, static_cast<uint32_t>(idata_size));
    put_u32(pe, sec_off + 12, kSecVa);
    put_u32(pe, sec_off + 16, static_cast<uint32_t>(idata_size));
    put_u32(pe, sec_off + 20, static_cast<uint32_t>(kRawOff));

    size_t str_cur = imp_bytes + del_bytes;
    if (!import_dlls.empty()) {
      put_u32(pe, dd_off + 8, kSecVa);
      put_u32(pe, dd_off + 12, static_cast<uint32_t>(imp_bytes));
      for (size_t i = 0; i < import_dlls.size(); ++i) {
        const size_t d = kRawOff + i * 20;
        const uint32_t name_rva = kSecVa + static_cast<uint32_t>(str_cur);
        put_u32(pe, d + 12, name_rva);
        put_u32(pe, d + 16, kSecVa + 4);
        std::memcpy(pe.data() + kRawOff + str_cur, import_dlls[i].data(), import_dlls[i].size() + 1);
        str_cur += import_dlls[i].size() + 1;
      }
    }
    if (!delay_dlls.empty()) {
      const uint32_t del_rva = kSecVa + static_cast<uint32_t>(imp_bytes);
      put_u32(pe, dd_off + 13 * 8, del_rva);
      put_u32(pe, dd_off + 13 * 8 + 4, static_cast<uint32_t>(del_bytes));
      for (size_t i = 0; i < delay_dlls.size(); ++i) {
        const size_t d = kRawOff + imp_bytes + i * 32;
        const uint32_t name_rva = kSecVa + static_cast<uint32_t>(str_cur);
        put_u32(pe, d + 0, 1);  // grAttrs = 1 (RVA)
        put_u32(pe, d + 4, name_rva);
        std::memcpy(pe.data() + kRawOff + str_cur, delay_dlls[i].data(), delay_dlls[i].size() + 1);
        str_cur += delay_dlls[i].size() + 1;
      }
    }
    return pe;
  }

  gp::read_bytes_fn fake_pe_reader(std::unordered_map<std::string, std::string> files) {
    return [files = std::move(files)](std::string_view rel, size_t, std::string &out) -> bool {
      const auto it = files.find(std::string(rel));
      if (it == files.end()) {
        return false;
      }
      out = it->second;
      return true;
    };
  }

  std::vector<gp::dir_entry_t> make_entries(std::initializer_list<const char *> rels) {
    std::vector<gp::dir_entry_t> out;
    for (const char *r : rels) {
      std::string s(r);
      const bool is_dir = !s.empty() && (s.back() == '/' || s.back() == '\\');
      out.push_back({s, is_dir});
    }
    return out;
  }

}  // namespace

// ── PE 匯入表解析器 ──────────────────────────────────────────────────────

TEST(VrWinGameProbe, PeImportsGoodPe64AndPe32) {
  const std::string pe64 = make_synthetic_pe(true, {"KERNEL32.dll", "D3D11.DLL", "vulkan-1.dll", "d3d11.dll", "OPENGL32.dll"});
  const auto r64 = gp::parse_pe_imports(pe64);
  ASSERT_TRUE(r64.ok);
  EXPECT_TRUE(r64.has_d3d11);
  EXPECT_FALSE(r64.has_d3d12);
  EXPECT_TRUE(r64.has_vulkan);
  EXPECT_TRUE(r64.has_opengl);
  EXPECT_EQ(r64.dlls.size(), 4u);

  const std::string pe32 = make_synthetic_pe(false, {"D3D12.dll", "USER32.dll"});
  const auto r32 = gp::parse_pe_imports(pe32);
  ASSERT_TRUE(r32.ok);
  EXPECT_TRUE(r32.has_d3d12);
  EXPECT_FALSE(r32.has_d3d11);

  const std::string empty = make_synthetic_pe(true, {});
  const auto rempty = gp::parse_pe_imports(empty);
  ASSERT_TRUE(rempty.ok);
  EXPECT_TRUE(rempty.dlls.empty());

  const std::string delay = make_synthetic_pe(true, {"KERNEL32.dll"}, {"d3d12.dll"});
  const auto rdelay = gp::parse_pe_imports(delay);
  ASSERT_TRUE(rdelay.ok);
  EXPECT_TRUE(rdelay.has_d3d12);
}

TEST(VrWinGameProbe, PeImportsTruncatedBuffers) {
  const std::string valid = make_synthetic_pe(true, {"d3d11.dll"});
  EXPECT_FALSE(gp::parse_pe_imports("").ok);
  for (const size_t cut : {size_t(10), size_t(63), size_t(64), size_t(0x44), size_t(0x60), size_t(0x148), size_t(0x205), valid.size() - 2}) {
    ASSERT_LT(cut, valid.size());
    EXPECT_FALSE(gp::parse_pe_imports(std::string_view(valid.data(), cut)).ok) << "cut=" << cut;
  }
}

TEST(VrWinGameProbe, PeImportsMalformedOffsets) {
  const std::string valid = make_synthetic_pe(true, {"d3d11.dll"});

  {
    auto b = valid;
    b[0] = 'X';
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    b[0x40] = 'X';
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u32(b, 0x3C, 0xFFFFFFFFu);  // e_lfanew 溢位／越界
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u32(b, 0x3C, 0x10u);  // e_lfanew 過小重疊 DOS 標頭
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u16(b, 0x44 + 2, 0);  // NumberOfSections = 0
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u16(b, 0x44 + 2, 200);  // NumberOfSections 超過檔案長度
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u32(b, 0x58 + 108, 99);  // NumberOfRvaAndSizes 異常
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u32(b, 0x58 + 112 + 8, 0x9000u);  // import_rva 不在任何區段內
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    put_u32(b, 0x200 + 12, 0x9000u);  // DLL 名稱 RVA 不在區段內
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    const size_t sec_off = 0x58 + 240;
    put_u32(b, sec_off + 20, 0x8000u);  // PointerToRawData 超出 EOF
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
  {
    auto b = valid;
    // 拿掉匯入描述子結尾的全 0 項
    put_u32(b, 0x200 + 20 + 12, 0x1000u);
    EXPECT_FALSE(gp::parse_pe_imports(b).ok);
  }
}

// ── 遊戲佈局探測 ──────────────────────────────────────────────────────────

TEST(VrWinGameProbe, UnityLayout) {
  const auto entries = make_entries({
    "UnityPlayer.dll",
    "Beat Saber.exe",
    "UnityCrashHandler64.exe",
    "Beat Saber_Data/",
    "Beat Saber_Data/Managed/Assembly-CSharp.dll",
    "Beat Saber_Data/Plugins/x86_64/openvr_api.dll",
  });
  const auto reader = fake_pe_reader({
    {"Beat Saber.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
    {"UnityPlayer.dll", make_synthetic_pe(true, {"d3d11.dll", "dxgi.dll"})},
  });
  const auto r = gp::probe_listing(entries, reader);
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.exe_subdir, "");
  EXPECT_EQ(r.exe_stem, "Beat Saber");
  EXPECT_EQ(r.api, "d3d11");
  EXPECT_TRUE(r.dxvk);
  EXPECT_TRUE(r.openvr);
}

TEST(VrWinGameProbe, UnrealLayoutWithLauncherAndShippingExe) {
  const auto entries = make_entries({
    "MyProj.exe",  // 根目錄的 bootstrap 啟動器（應略過）
    "MyProj/Binaries/Win64/MyProj-Win64-Shipping.exe",
    "MyProj/Binaries/Win64/MyProj-Core.dll",
    "Engine/Binaries/ThirdParty/OpenVR/OpenVRv1_5_17/Win64/openvr_api.dll",
    "Engine/Extras/Redist/en-us/UE4PrereqSetup_x64.exe",
    "Engine/Binaries/Win64/CrashReportClient-Win64-Shipping.exe",
  });
  const auto reader = fake_pe_reader({
    {"MyProj/Binaries/Win64/MyProj-Win64-Shipping.exe", make_synthetic_pe(true, {"KERNEL32.dll"})},
    {"MyProj/Binaries/Win64/MyProj-Core.dll", make_synthetic_pe(true, {"d3d11.dll"})},
  });
  const auto r = gp::probe_listing(entries, reader);
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.exe_subdir, "MyProj/Binaries/Win64");
  EXPECT_EQ(r.exe_stem, "MyProj-Win64-Shipping");
  EXPECT_EQ(r.api, "d3d11");
  EXPECT_TRUE(r.dxvk);
  EXPECT_TRUE(r.openvr);

  // -Win64-Test.exe 也支援
  const auto test_entries = make_entries({
    "MyProj.exe",
    "MyProj/Binaries/Win64/MyProj-Win64-Test.exe",
    "Engine/Binaries/ThirdParty/OpenVR/Win64/openvr_api.dll",
  });
  const auto rt = gp::probe_listing(test_entries, {});
  ASSERT_TRUE(rt.ok) << rt.reason;
  EXPECT_EQ(rt.exe_subdir, "MyProj/Binaries/Win64");
  EXPECT_EQ(rt.exe_stem, "MyProj-Win64-Test");
  EXPECT_EQ(rt.api, "unknown");
  EXPECT_TRUE(rt.dxvk);
}

TEST(VrWinGameProbe, UnrealPreferredLauncherResolvesToShippingExe) {
  // GRIP：appinfo 指定根目錄 Grip.exe（Unreal 啟動器），應改選 Grip/Binaries/Win64/Grip-Win64-Shipping.exe
  {
    const auto entries = make_entries({
      "Grip.exe",
      "Engine/Binaries/ThirdParty/OpenVR/OpenVRv1_0_16/Win64/openvr_api.dll",
      "Engine/Binaries/Win64/CrashReportClient.exe",
      "Grip/Binaries/Win64/Grip-Win64-Shipping.exe",
    });
    const auto reader = fake_pe_reader({
      {"Grip.exe", make_synthetic_pe(true, {"KERNEL32.dll"})},
      {"Grip/Binaries/Win64/Grip-Win64-Shipping.exe", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    gp::probe_opts_t opts;
    opts.preferred_exe = "Grip.exe";
    const auto r = gp::probe_listing(entries, reader, opts);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "Grip/Binaries/Win64");
    EXPECT_EQ(r.exe_stem, "Grip-Win64-Shipping");
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
    EXPECT_TRUE(r.openvr);
  }

  // ACC：appinfo 指定根目錄 acc.exe，真正的專案目錄與 Shipping exe 為 AC2/Binaries/Win64/AC2-Win64-Shipping.exe
  {
    const auto entries = make_entries({
      "acc.exe",
      "Engine/Binaries/ThirdParty/OpenVR/OpenVRv1_5_17/Win64/openvr_api.dll",
      "Engine/Binaries/Win64/CrashReportClient-Win64-Shipping.exe",
      "AC2/Binaries/Win64/AC2-Win64-Shipping.exe",
    });
    const auto reader = fake_pe_reader({
      {"acc.exe", make_synthetic_pe(true, {"KERNEL32.dll"})},
      {"AC2/Binaries/Win64/AC2-Win64-Shipping.exe", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    gp::probe_opts_t opts;
    opts.preferred_exe = "acc.exe";
    const auto r = gp::probe_listing(entries, reader, opts);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "AC2/Binaries/Win64");
    EXPECT_EQ(r.exe_stem, "AC2-Win64-Shipping");
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
    EXPECT_TRUE(r.openvr);
  }

  // 非 Unreal 遊戲（同目錄無 Engine/）：appinfo preferred_exe 照常選用根目錄 exe
  {
    const auto entries = make_entries({
      "CustomLauncher.exe",
      "Sub/Binaries/Win64/Sub-Win64-Shipping.exe",
      "openvr_api.dll",
    });
    gp::probe_opts_t opts;
    opts.preferred_exe = "CustomLauncher.exe";
    const auto r = gp::probe_listing(entries, {}, opts);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "");
    EXPECT_EQ(r.exe_stem, "CustomLauncher");
  }
}

TEST(VrWinGameProbe, GenericLayoutIgnoresHelpers) {
  const auto entries = make_entries({
    "bin/openvr_api.dll",
    "bin/SpaceSim.exe",
    "bin/UnityCrashHandler64.exe",
    "bin/CrashReportClient.exe",
    "bin/UE4PrereqSetup_x64.exe",
    "bin/vc_redist.x64.exe",
    "bin/dxsetup.exe",
    "bin/ModSetup.exe",
    "bin/InstallRedist.exe",
  });
  const auto r = gp::probe_listing(entries, {});
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.exe_subdir, "bin");
  EXPECT_EQ(r.exe_stem, "SpaceSim");
  EXPECT_TRUE(r.dxvk);
  EXPECT_TRUE(r.openvr);
}

TEST(VrWinGameProbe, AmbiguousLayoutsRefused) {
  // 同目錄兩個非 helper exe
  {
    const auto entries = make_entries({"openvr_api.dll", "GameA.exe", "GameB.exe"});
    const auto r = gp::probe_listing(entries, {});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.reason.find("ambiguous"), std::string::npos) << r.reason;
  }
  // 兩個 Unity candidate
  {
    const auto entries = make_entries({"UnityPlayer.dll", "A_Data/", "A.exe", "B_Data/", "B.exe"});
    const auto r = gp::probe_listing(entries, {});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.reason.find("ambiguous"), std::string::npos) << r.reason;
  }
  // 兩個 Unreal shipping exe
  {
    const auto entries = make_entries({
      "P/Binaries/Win64/P-Win64-Shipping.exe",
      "P/Binaries/Win64/P-Win64-Test.exe",
    });
    const auto r = gp::probe_listing(entries, {});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.reason.find("ambiguous"), std::string::npos) << r.reason;
  }
  // 找不到任何候選
  {
    const auto entries = make_entries({"readme.txt", "Game.exe"});
    const auto r = gp::probe_listing(entries, {});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.reason.find("no game exe"), std::string::npos) << r.reason;
  }
}

TEST(VrWinGameProbe, AntiCheatRefused) {
  for (const char *marker : {
         "EasyAntiCheat/EasyAntiCheat_x64.dll",
         "BattlEye/BEService_x64.exe",
         "EAC_launcher.exe",
         "bin/EAC.dll",
         "vgk.sys",
         "nProtect/GameGuard.des",
       }) {
    const auto entries = make_entries({
      "UnityPlayer.dll",
      "MyGame.exe",
      "MyGame_Data/Plugins/openvr_api.dll",
      marker,
    });
    const auto r = gp::probe_listing(entries, {});
    EXPECT_FALSE(r.ok) << marker;
    EXPECT_EQ(r.reason, "anti-cheat") << marker;
    EXPECT_EQ(r.code, VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT);
  }
}

// §AUTO-ALL：Linux 的「自動」只看檔名
TEST(VrWinGameProbe, AntiCheatFolderScan) {
  const fs::path root = fs::temp_directory_path() / ("viple_anticheat_scan_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  auto touch = [&](const fs::path &rel) {
    fs::create_directories((root / rel).parent_path());
    std::ofstream(root / rel) << "x";
  };
  EXPECT_EQ(gp::scan_anticheat({}), gp::anticheat_e::unknown);
  EXPECT_EQ(gp::scan_anticheat(root), gp::anticheat_e::unknown);  // 不存在
  fs::create_directories(root);
  EXPECT_EQ(gp::scan_anticheat(root), gp::anticheat_e::unknown);  // 空的：遊戲檔案不在這裡，不是「沒有反作弊」
  // 沒有權限的資料夾（根目錄或底下）不可以當成「沒有」
  touch("locked/a.txt");
  std::ofstream(root / "Game.exe") << "x";
  fs::permissions(root / "locked", fs::perms::none);
  std::error_code probe_ec;
  fs::directory_iterator probe(root / "locked", probe_ec);
  if (probe_ec) {  // Windows 與 root 身分擋不住，略過
    EXPECT_EQ(gp::scan_anticheat(root / "locked"), gp::anticheat_e::unknown);
    EXPECT_EQ(gp::scan_anticheat(root), gp::anticheat_e::unknown);
  }
  probe = {};
  fs::permissions(root / "locked", fs::perms::owner_all);
  touch("Game.exe");
  touch("Game_Data/Plugins/x86_64/openvr_api.dll");
  EXPECT_EQ(gp::scan_anticheat(root), gp::anticheat_e::none);
  EXPECT_EQ(gp::scan_anticheat(root, 2), gp::anticheat_e::too_large);  // 沒看完就說不出來
  for (const char *marker : {"EasyAntiCheat/settings.json", "Bin/BEClient_x64.so", "Game_Data/Plugins/libEasyAntiCheat.so", "BattlEye/readme.txt"}) {
    touch(marker);
    EXPECT_EQ(gp::scan_anticheat(root), gp::anticheat_e::found) << marker;
    fs::remove_all(root / fs::path(marker).parent_path());
    touch("Game_Data/Plugins/x86_64/openvr_api.dll");
  }
  std::error_code ec;
  fs::remove_all(root, ec);
}

TEST(VrWinGameProbe, GraphicsApiAndD3d12) {
  const auto entries = make_entries({
    "UnityPlayer.dll",
    "G.exe",
    "G_Data/Plugins/openvr_api.dll",
  });
  // D3D12 且沒有 D3D11 → 拒絕（reason "D3D12"）
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"d3d12.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.reason, "D3D12");
    EXPECT_EQ(r.code, VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API);
  }
  // D3D12 與 D3D11 同時存在 → 走 DXVK
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"d3d11.dll", "d3d12.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
  }
  // 純 Vulkan → 不放 DXVK
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"vulkan-1.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "vulkan");
    EXPECT_FALSE(r.dxvk);
  }
  // UnityPlayer 同時匯入 d3d11.dll 與 opengl32.dll → 應判 d3d11 並放 DXVK
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"d3d11.dll", "opengl32.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
  }
  // UnityPlayer 僅靜態匯入 opengl32.dll（D3D11 動態載入，如 Thrill/Arizona/Tilt Brush）→ 仍報 d3d11 並放 DXVK
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"opengl32.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
  }
  // Unity 匯入表沒有圖形 API 時也報 d3d11 並放 DXVK
  {
    const auto r = gp::probe_listing(entries, {});
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
  }
  // UnityPlayer 同時匯入 vulkan-1.dll 與 opengl32.dll（無 d3d11/d3d12）→ opengl32 不遮蔽純 Vulkan
  {
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"vulkan-1.dll", "opengl32.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "vulkan");
    EXPECT_FALSE(r.dxvk);
  }
  // 非 Unity 遊戲僅匯入 opengl32.dll 不作為 OpenGL 依據 → unknown 並放 DXVK
  {
    const auto gen_entries = make_entries({"openvr_api.dll", "App.exe"});
    const auto reader = fake_pe_reader({
      {"App.exe", make_synthetic_pe(true, {"opengl32.dll"})},
    });
    const auto r = gp::probe_listing(gen_entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "unknown");
    EXPECT_TRUE(r.dxvk);
  }
}

TEST(VrWinGameProbe, ShipsOwnDxgiOrD3d11OrDxvkConf) {
  for (const char *own : {"dxgi.dll", "d3d11.dll", "dxvk.conf"}) {
    const auto entries = make_entries({
      "UnityPlayer.dll",
      "G.exe",
      "G_Data/Plugins/openvr_api.dll",
      own,
    });
    const auto reader = fake_pe_reader({
      {"G.exe", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    EXPECT_FALSE(r.ok) << own;
    EXPECT_EQ(r.reason, "game ships its own d3d11/dxgi") << own;
    EXPECT_EQ(r.code, VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API);
  }
  // 純 Vulkan 不放 DXVK，就算有 dxgi.dll 也不衝突
  {
    const auto entries = make_entries({
      "openvr_api.dll",
      "VkGame.exe",
      "dxgi.dll",
    });
    const auto reader = fake_pe_reader({
      {"VkGame.exe", make_synthetic_pe(true, {"vulkan-1.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    EXPECT_TRUE(r.ok) << r.reason;
    EXPECT_FALSE(r.dxvk);
  }
}

TEST(VrWinGameProbe, OpenXrNativeSupportedWithAndWithoutDxvk) {
  // 純 OpenXR＋D3D11（或 Unity）→ ok、dxvk=1、openxr=1、openvr=0
  {
    const auto entries = make_entries({"openxr_loader.dll", "XrGame.exe"});
    const auto reader = fake_pe_reader({
      {"XrGame.exe", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
    EXPECT_FALSE(r.openvr);
    EXPECT_TRUE(r.openxr);
  }
  // Toy Trains 目錄清單（照 r3_layouts.txt）：Unity＋openxr_loader.dll
  {
    const auto entries = make_entries({
      "ToyTrains_Data/",
      "ToyTrains.exe",
      "UnityCrashHandler64.exe",
      "UnityPlayer.dll",
      "ToyTrains_Data/Plugins/x86_64/openxr_loader.dll",
      "ToyTrains_Data/Plugins/x86_64/steam_api64.dll",
    });
    const auto reader = fake_pe_reader({
      {"ToyTrains.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"opengl32.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "");
    EXPECT_EQ(r.exe_stem, "ToyTrains");
    EXPECT_EQ(r.api, "d3d11");
    EXPECT_TRUE(r.dxvk);
    EXPECT_FALSE(r.openvr);
    EXPECT_TRUE(r.openxr);
  }
  // 純 OpenXR＋純 Vulkan → 照探測結果建設定檔、不放 DXVK（原本預防性地拒絕）
  {
    const auto entries = make_entries({"openxr_loader.dll", "XrVkGame.exe"});
    const auto reader = fake_pe_reader({
      {"XrVkGame.exe", make_synthetic_pe(true, {"vulkan-1.dll"})},
    });
    const auto r = gp::probe_listing(entries, reader);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_stem, "XrVkGame");
    EXPECT_EQ(r.api, "vulkan");
    EXPECT_FALSE(r.dxvk);
    EXPECT_TRUE(r.openxr);
    EXPECT_FALSE(r.openvr);
  }
  // 同時有 openvr_api.dll 與 openxr_loader.dll（無 openxr_hint）→ 走 OpenVR
  {
    const auto entries = make_entries({"openvr_api.dll", "openxr_loader.dll", "DualXrGame.exe"});
    const auto r = gp::probe_listing(entries, {});
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_TRUE(r.openvr);
    EXPECT_FALSE(r.openxr);
  }
  // appinfo 設 openxr_hint=true 時就算有 openvr_api.dll 也視同 OpenXR 原生
  {
    const auto entries = make_entries({"openvr_api.dll", "openxr_loader.dll", "DualXrGame.exe"});
    gp::probe_opts_t opts;
    opts.preferred_exe = "DualXrGame.exe";
    opts.openxr_hint = true;
    const auto r = gp::probe_listing(entries, {}, opts);
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_FALSE(r.openvr);
    EXPECT_TRUE(r.openxr);
  }
}

TEST(VrWinGameProbe, HalfLifeAlyxAndDanceDashLayouts) {
  // HL:Alyx（照 r3_layouts.txt）：game\bin\win64\ 下有 hlvr.exe 與 vconsole2.exe
  {
    const auto entries = make_entries({
      "game/",
      "game/bin/",
      "game/bin/win64/",
      "game/bin/win64/hlvr.exe",
      "game/bin/win64/hlvrcfg.exe",
      "game/bin/win64/openvr_api.dll",
      "game/bin/win64/steam_api64.dll",
      "game/bin/win64/vconsole2.exe",
    });
    const auto reader = fake_pe_reader({
      {"game/bin/win64/hlvr.exe", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    // 讀不到 appinfo 時的退路：vconsole* 與 *cfg 皆被排除 → 唯一剩 hlvr.exe
    const auto fb = gp::probe_listing(entries, reader);
    ASSERT_TRUE(fb.ok) << fb.reason;
    EXPECT_EQ(fb.exe_subdir, "game/bin/win64");
    EXPECT_EQ(fb.exe_stem, "hlvr");
    EXPECT_TRUE(fb.dxvk);
    EXPECT_TRUE(fb.openvr);
    EXPECT_FALSE(fb.openxr);

    // 有 appinfo preferred_exe 時直接選用
    gp::probe_opts_t opts;
    opts.preferred_exe = "game/bin/win64/hlvr.exe";
    const auto pref = gp::probe_listing(entries, reader, opts);
    ASSERT_TRUE(pref.ok) << pref.reason;
    EXPECT_EQ(pref.exe_subdir, "game/bin/win64");
    EXPECT_EQ(pref.exe_stem, "hlvr");
  }

  // Dance Dash（照 r3_layouts.txt）：根目錄 VR 版＋Desktop\ 非 VR 複本
  {
    const auto entries = make_entries({
      "Dance Dash_Data/",
      "Desktop/",
      "Dance Dash.exe",
      "UnityCrashHandler64.exe",
      "UnityPlayer.dll",
      "Dance Dash_Data/Plugins/x86_64/openvr_api.dll",
      "Dance Dash_Data/Plugins/x86_64/openxr_loader.dll",
      "Dance Dash_Data/Plugins/x86_64/steam_api64.dll",
      "Dance Dash_Data/StreamingAssets/Plugins/DanceDashFBT/DanceDashFBT.exe",
      "Desktop/Dance Dash_Data/",
      "Desktop/Dance Dash.exe",
      "Desktop/UnityCrashHandler64.exe",
      "Desktop/UnityPlayer.dll",
      "Desktop/Dance Dash_Data/Plugins/x86_64/openxr_loader.dll",
    });
    const auto reader = fake_pe_reader({
      {"Dance Dash.exe", make_synthetic_pe(true, {"UnityPlayer.dll"})},
      {"UnityPlayer.dll", make_synthetic_pe(true, {"d3d11.dll"})},
    });
    // 退路：排除 Desktop/、取最淺層 → 選根目錄 Dance Dash.exe
    const auto fb = gp::probe_listing(entries, reader);
    ASSERT_TRUE(fb.ok) << fb.reason;
    EXPECT_EQ(fb.exe_subdir, "");
    EXPECT_EQ(fb.exe_stem, "Dance Dash");
    EXPECT_EQ(fb.api, "d3d11");
    EXPECT_TRUE(fb.dxvk);
    EXPECT_TRUE(fb.openvr);
    EXPECT_FALSE(fb.openxr);

    // 有 appinfo preferred_exe 時直接選用
    gp::probe_opts_t opts;
    opts.preferred_exe = "Dance Dash.exe";
    const auto pref = gp::probe_listing(entries, reader, opts);
    ASSERT_TRUE(pref.ok) << pref.reason;
    EXPECT_EQ(pref.exe_subdir, "");
    EXPECT_EQ(pref.exe_stem, "Dance Dash");
    EXPECT_EQ(pref.api, "d3d11");
    EXPECT_TRUE(pref.openvr);
  }
}

TEST(VrWinGameProbe, UnityFallbackPrefersVrAndShallowest) {
  // 同深度有 NonVR 與 VR → 排除 NonVR
  {
    const auto entries = make_entries({
      "VR/UnityPlayer.dll",
      "VR/Game_Data/",
      "VR/Game.exe",
      "VR/Game_Data/Plugins/openvr_api.dll",
      "NonVR/UnityPlayer.dll",
      "NonVR/Game_Data/",
      "NonVR/Game.exe",
    });
    const auto r = gp::probe_listing(entries, {});
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "VR");
    EXPECT_EQ(r.exe_stem, "Game");
  }
  // 兩處都不含排除關鍵字時取最淺一層
  {
    const auto entries = make_entries({
      "UnityPlayer.dll",
      "Game_Data/",
      "Game.exe",
      "Game_Data/Plugins/openvr_api.dll",
      "Sub/UnityPlayer.dll",
      "Sub/Game_Data/",
      "Sub/Game.exe",
    });
    const auto r = gp::probe_listing(entries, {});
    ASSERT_TRUE(r.ok) << r.reason;
    EXPECT_EQ(r.exe_subdir, "");
    EXPECT_EQ(r.exe_stem, "Game");
  }
}

TEST(VrWinGameProbe, ResolveGamePolicyAndFilesystemWrapper) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path base = fs::temp_directory_path() / ("viple_probe_test_" + std::to_string(stamp));
  std::error_code ec;
  fs::remove_all(base, ec);
  fs::create_directories(base / "Proj" / "Binaries" / "Win64");
  fs::create_directories(base / "Engine" / "Binaries" / "ThirdParty" / "OpenVR" / "Win64");
  {
    std::ofstream f(base / "Proj.exe", std::ios::binary);
    f << "launcher";
  }
  {
    std::ofstream f(base / "Proj" / "Binaries" / "Win64" / "Proj-Win64-Shipping.exe", std::ios::binary);
    f << make_synthetic_pe(true, {"d3d11.dll"});
  }
  {
    std::ofstream f(base / "Engine" / "Binaries" / "ThirdParty" / "OpenVR" / "Win64" / "openvr_api.dll", std::ios::binary);
    f << "stub";
  }

  // allow_auto=false：不在 kGames 的遊戲不建立自動設定檔
  EXPECT_FALSE(wr::resolve_game(999999, base, false));

  // kGames 覆寫永遠優先（即使 allow_auto=false 且沒有檔案）
  const auto ett = wr::resolve_game(488310, {}, false);
  ASSERT_TRUE(ett);
  EXPECT_TRUE(ett.from_table);
  EXPECT_STREQ(ett.game()->exe_stem, "pong_waves_vr");

  // Little Nightmares VR（OpenXR＋Vulkan）：表上有，先於 probe 的拒絕規則；不放 DXVK、不放 OpenComposite
  const auto lnvr = wr::resolve_game(2482940, base, true, [](const fs::path &) -> gp::result_t {
    ADD_FAILURE() << "probe must not run for a game on the table";
    return {};
  });
  ASSERT_TRUE(lnvr);
  EXPECT_TRUE(lnvr.from_table);
  EXPECT_FALSE(lnvr.probed);
  EXPECT_FALSE(lnvr.game()->dxvk);
  EXPECT_TRUE(lnvr.game()->openxr_native);
  EXPECT_TRUE(wr::dxvk_log_names(*lnvr.game()).empty());
  EXPECT_FALSE(wr::is_auto_dxvk_d3d11(lnvr));

  // allow_auto=true：從目錄建自動設定檔，複製／移動後指標仍有效
  wr::resolved_game_t resolved = wr::resolve_game(999999, base, true);
  wr::resolved_game_t moved = std::move(resolved);
  wr::resolved_game_t copied = moved;
  ASSERT_TRUE(copied);
  EXPECT_FALSE(copied.from_table);
  const wr::game_t *g = copied.game();
  ASSERT_NE(g, nullptr);
  EXPECT_EQ(g->steam_appid, 999999u);
  EXPECT_TRUE(g->dxvk);
  EXPECT_FALSE(g->hide_nvidia_gpu);  // 自動設定檔預設不隱藏 NVIDIA GPU
  EXPECT_STREQ(g->exe_subdir, "Proj/Binaries/Win64");
  EXPECT_STREQ(g->exe_stem, "Proj-Win64-Shipping");
  EXPECT_EQ(wr::game_exe_dir(base, *g), base / "Proj" / "Binaries" / "Win64");
  const auto logs = wr::dxvk_log_names(*g);
  ASSERT_EQ(logs.size(), 2u);
  EXPECT_EQ(logs[0], L"Proj-Win64-Shipping_d3d11.log");
  EXPECT_EQ(logs[1], L"Proj-Win64-Shipping_dxgi.log");
  EXPECT_FALSE(g->openxr_native);

  // OpenXR 原生遊戲經 resolve_game() 帶出 openxr_native=true
  {
    const auto oxr_dir = base / "oxr_game";
    fs::create_directories(oxr_dir);
    {
      std::ofstream f(oxr_dir / "XrOnly.exe", std::ios::binary);
      f << make_synthetic_pe(true, {"d3d11.dll"});
    }
    {
      std::ofstream f(oxr_dir / "openxr_loader.dll", std::ios::binary);
      f << "stub";
    }
    const auto oxr_res = wr::resolve_game(888888, oxr_dir, true);
    ASSERT_TRUE(oxr_res);
    EXPECT_TRUE(oxr_res.openxr);
    EXPECT_FALSE(oxr_res.openvr);
    EXPECT_TRUE(oxr_res.game()->openxr_native);
    EXPECT_TRUE(oxr_res.game()->dxvk);
  }

  fs::remove_all(base, ec);
}
