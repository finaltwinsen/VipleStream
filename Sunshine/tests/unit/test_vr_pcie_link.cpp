/**
 * @file tests/unit/test_vr_pcie_link.cpp
 * @brief Test §VR-PCIE-LINK 的純邏輯：sysfs 鏈路解析（最窄段、閒置降速）、晶片組判斷（假的 sysfs 樹與 hop 陣列）、
 *        以及 vr_dualgpu_decision.h 的頻寬換算、門檻判定與 [VIPLE-PCIE] log 行。
 *        Windows 不能建立含 ':' 的目錄名稱，所以整棵假 sysfs 樹的測試只在非 Windows 跑；判斷本體用 hop 陣列測。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// local imports
#include <src/platform/linux/vr_pcie_sysfs.h>
#include <src/vr/vr_dualgpu_decision.h>

namespace fs = std::filesystem;
namespace dg = vr::dualgpu;
namespace ps = platf::linux_vr::pcie_sysfs;

namespace {
  constexpr uint32_t kGpuClass = 0x030000;
  constexpr uint32_t kBridgeClass = 0x060400;

  ps::hop_t hop(const char *bdf, uint32_t vendor, uint32_t pci_class, uint32_t max_gen, uint32_t max_width,
                uint32_t cur_gen = 0, uint32_t cur_width = 0) {
    ps::hop_t h;
    h.bdf = bdf;
    h.vendor = vendor;
    h.pci_class = pci_class;
    h.max_gen = max_gen;
    h.max_width = max_width;
    h.cur_gen = cur_gen;
    h.cur_width = cur_width;
    return h;
  }

  dg::gpu_info_t gpu_with_link(const char *name, uint32_t narrow_gen, uint32_t narrow_width,
                               dg::chipset_e chipset = dg::chipset_e::no) {
    dg::gpu_info_t g;
    g.name = name;
    g.vram_bytes = 8ull << 30;
    g.cores = 4096;
    g.max_clock_mhz = 2000;
    g.pcie_cur_gen = 1;  // 閒置省電：故意給最低速，確認判定不會看 current
    g.pcie_cur_width = 8;
    g.pcie_max_gen = 3;
    g.pcie_max_width = 16;
    g.pcie_narrowest_gen = narrow_gen;
    g.pcie_narrowest_width = narrow_width;
    g.pcie_chipset = chipset;
    g.pcie_bw_gbps = dg::pcie_bandwidth_gbps(narrow_gen, narrow_width);
    return g;
  }
}  // namespace

// ── 純解析 ────────────────────────────────────────────────────────────

TEST(VrPcieLink, ParseSpeedGeneration) {
  EXPECT_EQ(ps::parse_pcie_speed_gen("2.5 GT/s PCIe"), 1u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("5.0 GT/s PCIe"), 2u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("8.0 GT/s PCIe"), 3u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("16.0 GT/s PCIe"), 4u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("32.0 GT/s PCIe"), 5u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("64.0 GT/s PCIe"), 6u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("8.0 GT/s PCIe\n"), 3u);  // 減掉換行
  EXPECT_EQ(ps::parse_pcie_speed_gen(""), 0u);
  EXPECT_EQ(ps::parse_pcie_speed_gen("unknown"), 0u);
}

TEST(VrPcieLink, ParseWidth) {
  EXPECT_EQ(ps::parse_pcie_width("16"), 16u);
  EXPECT_EQ(ps::parse_pcie_width("x8"), 8u);
  EXPECT_EQ(ps::parse_pcie_width("4\n"), 4u);
  EXPECT_EQ(ps::parse_pcie_width("0"), 0u);
  EXPECT_EQ(ps::parse_pcie_width("255"), 0u);  // sysfs 的「未知」值
  EXPECT_EQ(ps::parse_pcie_width("abc"), 0u);
  EXPECT_EQ(ps::parse_pcie_width(""), 0u);
}

TEST(VrPcieLink, ParseBdf) {
  uint32_t dom = 0, bus = 0, dev = 0, fn = 0;
  ASSERT_TRUE(ps::parse_bdf("0000:01:00.0", dom, bus, dev, fn));
  EXPECT_EQ(dom, 0u);
  EXPECT_EQ(bus, 1u);
  EXPECT_EQ(dev, 0u);
  EXPECT_EQ(fn, 0u);
  // NVML 的 8 位網域格式
  ASSERT_TRUE(ps::parse_bdf("00000000:02:00.0", dom, bus, dev, fn));
  EXPECT_EQ(bus, 2u);
  EXPECT_EQ(ps::format_bdf(dom, bus, dev, fn), "0000:02:00.0");
  EXPECT_FALSE(ps::parse_bdf("pci0000:00", dom, bus, dev, fn));
  EXPECT_FALSE(ps::parse_bdf("0000:01:00", dom, bus, dev, fn));
}

TEST(VrPcieLink, BandwidthTable) {
  EXPECT_NEAR(dg::pcie_bandwidth_gbps(3, 16), 15.75, 0.01);
  EXPECT_NEAR(dg::pcie_bandwidth_gbps(3, 8), 7.88, 0.01);
  EXPECT_NEAR(dg::pcie_bandwidth_gbps(3, 4), 3.94, 0.01);
  EXPECT_NEAR(dg::pcie_bandwidth_gbps(4, 4), 7.88, 0.01);
  EXPECT_NEAR(dg::pcie_bandwidth_gbps(2, 8), 4.00, 0.01);
  EXPECT_DOUBLE_EQ(dg::pcie_bandwidth_gbps(0, 16), 0.0);
  EXPECT_DOUBLE_EQ(dg::pcie_bandwidth_gbps(3, 0), 0.0);
  // 未知世代不亂猜
  EXPECT_DOUBLE_EQ(dg::pcie_bandwidth_gbps(9, 16), 0.0);
}

// ── 路徑分析（最窄段、閒置降速） ─────────────────────────────────────

TEST(VrPcieLink, AnalyzePathPicksNarrowestMaxAndIgnoresIdleCurrent) {
  ps::result_t r;
  r.path = {
    hop("0000:01:00.0", 0x10de, kGpuClass, 3, 16, 1, 8),  // GPU：最高 Gen3 x16，閒置降到 Gen1 x8
    hop("0000:00:01.0", 0x8086, kBridgeClass, 3, 8, 1, 8),  // root port：最高 Gen3 x8
  };
  ps::analyze_path(r);
  EXPECT_EQ(r.cur_gen, 1u);
  EXPECT_EQ(r.cur_width, 8u);
  EXPECT_EQ(r.max_gen, 3u);
  EXPECT_EQ(r.max_width, 16u);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 8u);  // 最窄的是 root port，不是目前降速的 Gen1
  EXPECT_NEAR(r.narrowest_bw_gbps, 7.88, 0.01);
}

TEST(VrPcieLink, AnalyzePathSkipsHopWithoutMax) {
  // 舊核心／權限不足讀不到 root port 的 max_link_*：不要拿 current（可能正在省電降速）當答案
  ps::result_t r;
  r.path = {
    hop("0000:01:00.0", 0x10de, kGpuClass, 3, 16),
    hop("0000:00:01.0", 0x8086, kBridgeClass, 0, 0, 1, 8),
  };
  ps::analyze_path(r);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 16u);
  EXPECT_NEAR(r.narrowest_bw_gbps, 15.75, 0.01);
}

TEST(VrPcieLink, AnalyzePathOnlyCurrentIsUnknown) {
  ps::result_t r;
  r.path = {hop("0000:01:00.0", 0x10de, kGpuClass, 0, 0, 1, 8)};
  ps::analyze_path(r);
  EXPECT_EQ(r.narrowest_gen, 0u);
  EXPECT_DOUBLE_EQ(r.narrowest_bw_gbps, 0.0);
}

// ── 晶片組判斷（hop 陣列） ────────────────────────────────────────────

TEST(VrPcieLink, ClassifyChipsetDepthAndVendor) {
  using ce = dg::chipset_e;
  const ps::hop_t gpu = hop("0000:21:00.0", 0x10de, kGpuClass, 3, 16);

  EXPECT_EQ(ps::classify_chipset({gpu}, false), ce::unknown);  // 上層拓撲看不到
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:00:01.0", 0x8086, kBridgeClass, 3, 16)}, true), ce::no);
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:00:03.1", 0x1022, kBridgeClass, 4, 16)}, false), ce::no);

  // Intel PCH：00:1c.x 要配 00:1f.0（LPC/eSPI）才確認
  const ps::hop_t pch = hop("0000:00:1c.4", 0x8086, kBridgeClass, 3, 4);
  EXPECT_EQ(ps::classify_chipset({gpu, pch}, true), ce::yes);
  EXPECT_EQ(ps::classify_chipset({gpu, pch}, false), ce::unknown);

  // AMD 00:08.1 是往 Promontory 的內部上游埠
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:00:08.1", 0x1022, kBridgeClass, 4, 8)}, false), ce::yes);

  // 兩層 bridge：晶片組上下游埠或 PCIe switch
  EXPECT_EQ(ps::classify_chipset({
                                 gpu,
                                 hop("0000:20:03.1", 0x1022, kBridgeClass, 3, 4),
                                 hop("0000:00:08.1", 0x1022, kBridgeClass, 4, 8),
                               },
                               false),
            ce::yes);

  // 單一 bridge 但不在 bus 0、或 vendor 不認得：unknown
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:05:00.0", 0x8086, kBridgeClass, 3, 8)}, true), ce::unknown);
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:00:1c.0", 0x1234, kBridgeClass, 3, 8)}, true), ce::unknown);

  // ASMedia 的 bridge 只在主機板／晶片組側
  EXPECT_EQ(ps::classify_chipset({gpu, hop("0000:00:1c.0", 0x1b21, kBridgeClass, 3, 4)}, false), ce::yes);
}

#ifndef _WIN32
// ── 整棵假 sysfs 樹（Windows 檔名不能含 ':'，只在 Linux/macOS 跑） ──────

namespace {
  /// 建立一層 PCI 裝置目錄；nullptr 的欄位就不寫（模擬核心沒提供該屬性）
  void write_dev(const fs::path &dir, const char *vendor, const char *device, const char *pci_class,
                 const char *max_speed, const char *max_width,
                 const char *cur_speed = nullptr, const char *cur_width = nullptr) {
    fs::create_directories(dir);
    const std::pair<const char *, const char *> files[] = {
      {"vendor", vendor},
      {"device", device},
      {"class", pci_class},
      {"max_link_speed", max_speed},
      {"max_link_width", max_width},
      {"current_link_speed", cur_speed},
      {"current_link_width", cur_width},
    };
    for (const auto &[name, value] : files) {
      if (!value) {
        continue;
      }
      std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
      out << value << "\n";
    }
  }

  class PcieSysfsTreeTest: public ::testing::Test {
  protected:
    void SetUp() override {
      static unsigned counter = 0;
      root_ = fs::temp_directory_path() / ("viples-pcie-" + std::to_string(++counter));
      std::error_code ec;
      fs::remove_all(root_, ec);
      fs::create_directories(domain(), ec);
    }

    void TearDown() override {
      std::error_code ec;
      fs::remove_all(root_, ec);
    }

    fs::path domain() const {
      return root_ / "devices" / "pci0000:00";
    }

    fs::path root_;
  };
}  // namespace

TEST_F(PcieSysfsTreeTest, IntelPegDirectToCpu) {
  // 照 CachyOS 測試機：GPU 0000:01:00.0 掛在 CPU 的 00:01.0 root port，root port 只到 Gen3 x8
  write_dev(domain() / "0000:00:1f.0", "0x8086", "0x8c44", "0x060100", nullptr, nullptr);
  write_dev(domain() / "0000:00:01.0", "0x8086", "0x0c01", "0x060400", "8.0 GT/s PCIe", "8", "2.5 GT/s PCIe", "8");
  const fs::path gpu_dir = domain() / "0000:00:01.0" / "0000:01:00.0";
  write_dev(gpu_dir, "0x10de", "0x2182", "0x030000", "8.0 GT/s PCIe", "16", "2.5 GT/s PCIe", "8");

  const ps::result_t r = ps::probe_device_dir(gpu_dir);
  ASSERT_EQ(r.path.size(), 2u);
  EXPECT_EQ(r.chipset, dg::chipset_e::no);
  EXPECT_EQ(r.cur_gen, 1u);  // GPU 閒置降速
  EXPECT_EQ(r.cur_width, 8u);
  EXPECT_EQ(r.max_gen, 3u);
  EXPECT_EQ(r.max_width, 16u);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 8u);
  EXPECT_NEAR(r.narrowest_bw_gbps, 7.88, 0.01);
}

TEST_F(PcieSysfsTreeTest, IntelPchBehindChipset) {
  write_dev(domain() / "0000:00:1f.0", "0x8086", "0x7a84", "0x060100", nullptr, nullptr);
  write_dev(domain() / "0000:00:1c.4", "0x8086", "0x7a3c", "0x060400", "8.0 GT/s PCIe", "4", "2.5 GT/s PCIe", "4");
  const fs::path gpu_dir = domain() / "0000:00:1c.4" / "0000:03:00.0";
  write_dev(gpu_dir, "0x10de", "0x2504", "0x030000", "16.0 GT/s PCIe", "8", "2.5 GT/s PCIe", "4");

  const ps::result_t r = ps::probe_device_dir(gpu_dir);
  EXPECT_EQ(r.chipset, dg::chipset_e::yes);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 4u);
  EXPECT_NEAR(r.narrowest_bw_gbps, 3.94, 0.01);
}

TEST_F(PcieSysfsTreeTest, IntelPchWithoutLpcIsUnknown) {
  write_dev(domain() / "0000:00:1c.4", "0x8086", "0x7a3c", "0x060400", "8.0 GT/s PCIe", "4");
  const fs::path gpu_dir = domain() / "0000:00:1c.4" / "0000:03:00.0";
  write_dev(gpu_dir, "0x10de", "0x2504", "0x030000", "8.0 GT/s PCIe", "4");
  EXPECT_EQ(ps::probe_device_dir(gpu_dir).chipset, dg::chipset_e::unknown);
}

TEST_F(PcieSysfsTreeTest, AmdChipsetTwoBridgeLayers) {
  write_dev(domain() / "0000:00:08.1", "0x1022", "0x1483", "0x060400", "16.0 GT/s PCIe", "8");
  write_dev(domain() / "0000:00:08.1" / "0000:20:03.1", "0x1022", "0x1483", "0x060400", "8.0 GT/s PCIe", "4");
  const fs::path gpu_dir = domain() / "0000:00:08.1" / "0000:20:03.1" / "0000:21:00.0";
  write_dev(gpu_dir, "0x10de", "0x2182", "0x030000", "8.0 GT/s PCIe", "16");

  const ps::result_t r = ps::probe_device_dir(gpu_dir);
  ASSERT_EQ(r.path.size(), 3u);
  EXPECT_EQ(r.chipset, dg::chipset_e::yes);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 4u);
}

TEST_F(PcieSysfsTreeTest, NoBridgeAboveGpuIsUnknown) {
  // 虛擬機直通／隱藏上層拓撲：GPU 直接掛在 pci0000:00 下
  const fs::path gpu_dir = domain() / "0000:01:00.0";
  write_dev(gpu_dir, "0x10de", "0x2182", "0x030000", "8.0 GT/s PCIe", "16");
  const ps::result_t r = ps::probe_device_dir(gpu_dir);
  EXPECT_EQ(r.chipset, dg::chipset_e::unknown);
  EXPECT_EQ(r.narrowest_gen, 3u);
  EXPECT_EQ(r.narrowest_width, 16u);
}

TEST_F(PcieSysfsTreeTest, ProbeSysfsFallbackFindsDeviceTree) {
  // 測試環境不一定能建 symlink，probe_sysfs 也會在 <root>/devices/pci* 下找同名 BDF
  write_dev(domain() / "0000:00:01.0", "0x8086", "0x0c01", "0x060400", "8.0 GT/s PCIe", "8");
  const fs::path gpu_dir = domain() / "0000:00:01.0" / "0000:01:00.0";
  write_dev(gpu_dir, "0x10de", "0x2182", "0x030000", "8.0 GT/s PCIe", "16");
  const ps::result_t r = ps::probe_sysfs(root_, "0000:01:00.0");
  ASSERT_EQ(r.path.size(), 2u);
  EXPECT_EQ(r.chipset, dg::chipset_e::no);
  EXPECT_EQ(r.narrowest_width, 8u);
  EXPECT_EQ(ps::probe_sysfs(root_, "0000:09:00.0").path.size(), 0u);
}
#endif  // !_WIN32

// ── 門檻判定（pair_ok） ────────────────────────────────────────────────

TEST(VrPcieLink, PairRejectsNarrowLinkAndSaysWhy) {
  const dg::gpu_info_t a = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 2);
  const dg::gpu_info_t b = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 16);
  std::string why;
  EXPECT_FALSE(dg::pair_ok(a, b, &why));
  EXPECT_NE(why.find("PCIe link too narrow"), std::string::npos);
  EXPECT_NE(why.find("needs >= 3.0 GB/s"), std::string::npos);
  EXPECT_NE(why.find("Gen3 x2"), std::string::npos);
}

TEST(VrPcieLink, PairUsesMaxNotIdleCurrent) {
  // current 是 Gen1 x8（省電），max／narrowest 是 Gen3 x8：要過關
  const dg::gpu_info_t a = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 8);
  const dg::gpu_info_t b = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 8);
  EXPECT_EQ(a.pcie_cur_gen, 1u);
  std::string why;
  EXPECT_TRUE(dg::pair_ok(a, b, &why));
  EXPECT_NE(why.find("two NVIDIA GeForce GTX 1660 Ti"), std::string::npos);
}

TEST(VrPcieLink, PairUnknownLinkIsNotRejected) {
  dg::gpu_info_t a = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 0, 0);
  dg::gpu_info_t b = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 0, 0);
  a.pcie_max_gen = b.pcie_max_gen = 0;
  a.pcie_max_width = b.pcie_max_width = 0;
  std::string why;
  EXPECT_TRUE(dg::pair_ok(a, b, &why));  // 量不到就保守放行，不誤殺
  EXPECT_DOUBLE_EQ(dg::effective_pcie_bw_gbps(a), 0.0);
}

TEST(VrPcieLink, ClientOnDoesNotRelaxPcieLimit) {
  // client 的「On」放寬的是卡種／記憶體這種偏好；PCIe 鏈路是實體限制，不能繞過
  const dg::gpu_info_t a = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 2, 4);  // Gen2 x4 ≈ 2.0
  const dg::gpu_info_t b = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 8);
  std::string why;
  EXPECT_FALSE(dg::pair_ok(a, b, &why));
  const auto relaxed = dg::relax_pair_for_on(/*nvml_ok=*/true, /*gpu_count=*/2, /*probe_ok=*/false, why);
  EXPECT_FALSE(relaxed.ok);
  EXPECT_FALSE(relaxed.relaxed);
  EXPECT_NE(relaxed.why.find("PCIe link too narrow"), std::string::npos);
}

TEST(VrPcieLink, ChipsetNoteInWhy) {
  const dg::gpu_info_t a = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 16, dg::chipset_e::yes);
  const dg::gpu_info_t b = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 16, dg::chipset_e::no);
  std::string why;
  EXPECT_TRUE(dg::pair_ok(a, b, &why));
  EXPECT_NE(why.find("behind chipset"), std::string::npos);
}

TEST(VrPcieLink, LogLineFormat) {
  const dg::gpu_info_t g = gpu_with_link("NVIDIA GeForce GTX 1660 Ti", 3, 4, dg::chipset_e::yes);
  const std::string line = dg::format_pcie_log_line(g);
  EXPECT_NE(line.find("[VIPLE-PCIE] gpu=NVIDIA GeForce GTX 1660 Ti"), std::string::npos);
  EXPECT_NE(line.find("link=Gen1 x8"), std::string::npos);  // current：閒置降速
  EXPECT_NE(line.find("max Gen3 x16"), std::string::npos);
  EXPECT_NE(line.find("narrowest=Gen3 x4"), std::string::npos);
  EXPECT_NE(line.find("chipset=yes"), std::string::npos);
  EXPECT_NE(line.find("bw=3.94"), std::string::npos);
}

TEST(VrPcieLink, GpuPcieOkBoundary) {
  EXPECT_TRUE(dg::gpu_pcie_ok(gpu_with_link("g", 3, 8)));   // 7.88 GB/s
  EXPECT_TRUE(dg::gpu_pcie_ok(gpu_with_link("g", 3, 4)));   // 3.94 GB/s：晶片組常見的 x4 要能過
  EXPECT_FALSE(dg::gpu_pcie_ok(gpu_with_link("g", 3, 2)));  // 1.97 GB/s
  EXPECT_FALSE(dg::gpu_pcie_ok(gpu_with_link("g", 2, 4)));  // 2.00 GB/s
  EXPECT_TRUE(dg::gpu_pcie_ok(gpu_with_link("g", 4, 4)));   // 7.88 GB/s
  EXPECT_TRUE(dg::gpu_pcie_ok(gpu_with_link("g", 0, 0)));   // 未知
}
