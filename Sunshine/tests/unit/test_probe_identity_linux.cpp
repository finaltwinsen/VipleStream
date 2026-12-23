/**
 * @file tests/unit/test_probe_identity_linux.cpp
 * @brief §PROBE-CACHE-2D（Linux）：探測快取用的卡身分字串（src/platform/linux/probe_identity.h）。
 *        鍵的組成與失效規則用純函式測；sysfs 讀取用假的目錄樹測（目錄名稱不含 ':'，Windows 也能跑）。
 */
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

// local imports
#include <src/platform/linux/probe_identity.h>
#include <src/video_probe_cache_2d.h>
#include <src/vr/vr_probe_store.h>

namespace fs = std::filesystem;
namespace pi = platf::probe_identity;
namespace pc = video::probe_cache_2d;

namespace {
  constexpr const char *k_nvidia_uevent_a =
    "DRIVER=nvidia\nPCI_CLASS=30000\nPCI_ID=10DE:2182\nPCI_SUBSYS_ID=1458:3FBE\nPCI_SLOT_NAME=0000:01:00.0\n"
    "MODALIAS=pci:v000010DEd00002182sv00001458sd00003FBEbc03sc00i00\n";
  constexpr const char *k_nvidia_uevent_b =
    "DRIVER=nvidia\nPCI_CLASS=30000\nPCI_ID=10DE:2182\nPCI_SUBSYS_ID=1043:86A5\nPCI_SLOT_NAME=0000:02:00.0\n"
    "MODALIAS=pci:v000010DEd00002182sv00001043sd000086A5bc03sc00i00\n";
  constexpr const char *k_intel_uevent =
    "DRIVER=i915\nPCI_CLASS=30000\nPCI_ID=8086:A780\nPCI_SUBSYS_ID=1458:D000\nPCI_SLOT_NAME=0000:00:02.0\n";

  pi::gpu_t nvidia(const char *node, const char *slot, const char *version = "580.95.05") {
    pi::gpu_t g;
    g.node = node;
    g.slot = slot;
    g.ids = "10DE:2182/1458:3FBE";
    g.revision = "0xa1";
    g.driver = "nvidia";
    g.driver_version = version;
    return g;
  }

  pi::gpu_t intel(const char *node) {
    pi::gpu_t g;
    g.node = node;
    g.slot = "0000:00:02.0";
    g.ids = "8086:A780/1458:D000";
    g.revision = "0x04";
    g.driver = "i915";
    return g;  // 隨核心出的驅動沒有 version 檔
  }

  /// 兩張同型號 NVIDIA 卡、畫面在 card1（回報問題的那台主機的形狀）
  pi::inputs_t two_nvidia() {
    pi::inputs_t in;
    in.backend = "kms";
    in.mem_type = "4";
    in.capture_node = "card1";
    in.kernel_release = "6.18.2-2-cachyos";
    in.gpus = {nvidia("card1", "0000:01:00.0"), nvidia("card2", "0000:02:00.0")};
    return in;
  }

  void write_file(const fs::path &path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  }

  /// 每個測試一棵自己的假 sysfs／procfs 樹，結束時刪掉
  struct fake_tree_t {
    fs::path root;

    fake_tree_t() {
      static std::atomic<unsigned> seq {0};
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      root = fs::temp_directory_path() / ("viple_probe_identity_" + std::to_string(stamp) + "_" + std::to_string(seq.fetch_add(1)));
      fs::create_directories(root);
    }

    ~fake_tree_t() {
      std::error_code ec;
      fs::remove_all(root, ec);
    }

    fs::path sys() const {
      return root / "sys";
    }

    fs::path proc() const {
      return root / "proc";
    }

    void card(const std::string &node, std::string_view uevent, std::string_view revision = "0xa1\n") {
      write_file(sys() / "class" / "drm" / node / "device" / "uevent", uevent);
      if (!revision.empty()) {
        write_file(sys() / "class" / "drm" / node / "device" / "revision", revision);
      }
    }

    void module_version(const std::string &module, std::string_view version) {
      write_file(sys() / "module" / module / "version", version);
    }

    void kernel(std::string_view release) {
      write_file(proc() / "sys" / "kernel" / "osrelease", release);
    }
  };
}  // namespace

// ── 節點名稱與 uevent 解析 ─────────────────────────────────────────────

TEST(ProbeIdentityLinux, OnlyCardNodesCount) {
  EXPECT_TRUE(pi::is_card_node("card0"));
  EXPECT_TRUE(pi::is_card_node("card12"));
  EXPECT_FALSE(pi::is_card_node("card"));
  EXPECT_FALSE(pi::is_card_node("card1-DP-2"));  // 接頭
  EXPECT_FALSE(pi::is_card_node("renderD128"));
  EXPECT_FALSE(pi::is_card_node("version"));
  EXPECT_FALSE(pi::is_card_node(""));
}

TEST(ProbeIdentityLinux, UeventValue) {
  EXPECT_EQ(pi::uevent_value(k_nvidia_uevent_a, "DRIVER"), "nvidia");
  EXPECT_EQ(pi::uevent_value(k_nvidia_uevent_a, "PCI_SLOT_NAME"), "0000:01:00.0");
  EXPECT_EQ(pi::uevent_value(k_nvidia_uevent_a, "PCI_ID"), "10DE:2182");
  // 鍵要整個相同：PCI_ID 不可以配到 PCI_SUBSYS_ID，也不可以配到別的鍵的字尾
  EXPECT_EQ(pi::uevent_value("PCI_SUBSYS_ID=1458:3FBE\n", "PCI_ID"), "");
  EXPECT_EQ(pi::uevent_value("XDRIVER=foo\nDRIVER=bar", "DRIVER"), "bar");  // 最後一行沒有換行
  EXPECT_EQ(pi::uevent_value("DRIVER=nvidia\r\n", "DRIVER"), "nvidia");
  EXPECT_EQ(pi::uevent_value("", "DRIVER"), "");
  EXPECT_EQ(pi::uevent_value("DRIVER", "DRIVER"), "");
}

TEST(ProbeIdentityLinux, ParsePciUevent) {
  const auto g = pi::parse_uevent(k_nvidia_uevent_a);
  EXPECT_EQ(g.driver, "nvidia");
  EXPECT_EQ(g.slot, "0000:01:00.0");
  EXPECT_EQ(g.ids, "10DE:2182/1458:3FBE");
}

TEST(ProbeIdentityLinux, ParseNonPciUeventFallsBackToOfNameThenModalias) {
  const auto soc = pi::parse_uevent("DRIVER=vc4-drm\nOF_NAME=gpu\nOF_FULLNAME=/soc/gpu\nMODALIAS=of:NgpuT(null)Cbrcm,bcm2712-vc6\n");
  EXPECT_EQ(soc.slot, "/soc/gpu");
  EXPECT_EQ(soc.ids, "");
  const auto simple = pi::parse_uevent("DRIVER=simple-framebuffer\nMODALIAS=platform:simple-framebuffer\n");
  EXPECT_EQ(simple.slot, "platform:simple-framebuffer");
  EXPECT_EQ(pi::parse_uevent("").slot, "");
}

TEST(ProbeIdentityLinux, ModuleDirNameUsesUnderscores) {
  EXPECT_EQ(pi::module_dir_name("nvidia"), "nvidia");
  EXPECT_EQ(pi::module_dir_name("vc4-drm"), "vc4_drm");
}

// ── 鍵的組成 ──────────────────────────────────────────────────────────

TEST(ProbeIdentityLinux, ComposeTwoNvidiaCards) {
  const auto r = pi::compose(two_nvidia());
  EXPECT_TRUE(r.why.empty());
  EXPECT_EQ(r.id, "kms|mem=4|cap=0000:01:00.0|"
                  "0000:01:00.0,10DE:2182/1458:3FBE,0xa1,nvidia,580.95.05;"
                  "0000:02:00.0,10DE:2182/1458:3FBE,0xa1,nvidia,580.95.05");
}

TEST(ProbeIdentityLinux, CardOrderDoesNotMatter) {
  auto a = two_nvidia();
  auto b = two_nvidia();
  std::swap(b.gpus[0], b.gpus[1]);
  EXPECT_EQ(pi::compose(a).id, pi::compose(b).id);
}

TEST(ProbeIdentityLinux, DriverWithoutVersionFileUsesKernelRelease) {
  pi::inputs_t in;
  in.backend = "kms";
  in.mem_type = "3";
  in.capture_node = "card0";
  in.kernel_release = "6.18.2-2-cachyos";
  in.gpus = {intel("card0")};
  const auto r = pi::compose(in);
  EXPECT_EQ(r.id, "kms|mem=3|cap=0000:00:02.0|0000:00:02.0,8086:A780/1458:D000,0x04,i915,k:6.18.2-2-cachyos");
}

// ── 失效規則：下面每一種變動都要讓字串不同 ─────────────────────────────

TEST(ProbeIdentityLinux, DriverVersionChangeInvalidates) {
  auto after = two_nvidia();
  for (auto &g : after.gpus) {
    g.driver_version = "590.44.01";
  }
  EXPECT_NE(pi::compose(two_nvidia()).id, pi::compose(after).id);
}

TEST(ProbeIdentityLinux, KernelChangeInvalidatesOnlyDriversWithoutTheirOwnVersion) {
  // NVIDIA 專屬驅動有自己的版本：核心版本不進字串
  auto nv = two_nvidia();
  nv.kernel_release = "6.19.0-1-cachyos";
  EXPECT_EQ(pi::compose(two_nvidia()).id, pi::compose(nv).id);

  pi::inputs_t a;
  a.backend = "kms";
  a.mem_type = "3";
  a.capture_node = "card0";
  a.kernel_release = "6.18.2";
  a.gpus = {intel("card0")};
  auto b = a;
  b.kernel_release = "6.19.0";
  EXPECT_NE(pi::compose(a).id, pi::compose(b).id);
}

TEST(ProbeIdentityLinux, CardSetChangeInvalidates) {
  const auto base = pi::compose(two_nvidia()).id;

  auto removed = two_nvidia();
  removed.gpus.pop_back();
  EXPECT_NE(base, pi::compose(removed).id);

  auto added = two_nvidia();
  added.gpus.push_back(intel("card0"));
  EXPECT_NE(base, pi::compose(added).id);

  auto moved = two_nvidia();
  moved.gpus[1].slot = "0000:05:00.0";  // 換插槽
  EXPECT_NE(base, pi::compose(moved).id);

  auto swapped_model = two_nvidia();
  swapped_model.gpus[1].ids = "10DE:2D04/1458:4191";  // 同一個插槽換了另一張卡
  EXPECT_NE(base, pi::compose(swapped_model).id);

  auto other_revision = two_nvidia();
  other_revision.gpus[1].revision = "0xa2";
  EXPECT_NE(base, pi::compose(other_revision).id);

  auto other_driver = two_nvidia();
  other_driver.gpus[1].driver = "nouveau";
  other_driver.gpus[1].driver_version.clear();
  EXPECT_NE(base, pi::compose(other_driver).id);
}

TEST(ProbeIdentityLinux, CaptureCardBackendAndDeviceTypeAreInTheKey) {
  const auto base = pi::compose(two_nvidia()).id;

  auto other_card = two_nvidia();
  other_card.capture_node = "card2";  // 螢幕接到另一張卡（兩張同型號也分得出來）
  EXPECT_NE(base, pi::compose(other_card).id);

  auto other_backend = two_nvidia();
  other_backend.backend = "wlr";
  EXPECT_NE(base, pi::compose(other_backend).id);

  auto other_mem = two_nvidia();
  other_mem.mem_type = "3";
  EXPECT_NE(base, pi::compose(other_mem).id);
}

TEST(ProbeIdentityLinux, RenumberedNodesWithTheSameHardwareKeepTheKey) {
  // card 編號開機後可能不同（card1/card2 變 card0/card1）；字串只用 PCI 位址，不含節點編號
  auto renumbered = two_nvidia();
  renumbered.gpus[0].node = "card0";
  renumbered.gpus[1].node = "card1";
  renumbered.capture_node = "card0";
  EXPECT_EQ(pi::compose(two_nvidia()).id, pi::compose(renumbered).id);
}

// ── 說不出來就不快取 ──────────────────────────────────────────────────

TEST(ProbeIdentityLinux, UnknownCasesReturnEmptyWithAReason) {
  auto no_cards = two_nvidia();
  no_cards.gpus.clear();
  EXPECT_TRUE(pi::compose(no_cards).id.empty());
  EXPECT_FALSE(pi::compose(no_cards).why.empty());

  auto no_capture = two_nvidia();
  no_capture.capture_node.clear();
  EXPECT_TRUE(pi::compose(no_capture).id.empty());
  EXPECT_FALSE(pi::compose(no_capture).why.empty());

  auto capture_not_listed = two_nvidia();
  capture_not_listed.capture_node = "card7";
  EXPECT_TRUE(pi::compose(capture_not_listed).id.empty());
  EXPECT_NE(pi::compose(capture_not_listed).why.find("card7"), std::string::npos);

  auto no_slot = two_nvidia();
  no_slot.gpus[1].slot.clear();
  EXPECT_TRUE(pi::compose(no_slot).id.empty());
  EXPECT_NE(pi::compose(no_slot).why.find("card2"), std::string::npos);

  // 沒有模組版本、核心版本也讀不到：驅動換版時看不出來，不快取
  auto no_version = two_nvidia();
  no_version.gpus[0].driver_version.clear();
  no_version.kernel_release.clear();
  EXPECT_TRUE(pi::compose(no_version).id.empty());
  EXPECT_FALSE(pi::compose(no_version).why.empty());

  auto no_backend = two_nvidia();
  no_backend.backend.clear();
  EXPECT_TRUE(pi::compose(no_backend).id.empty());
}

// PipeWire（portal、KWin 虛擬螢幕）、wlroots、X11、NvFBC 說不出擷取卡：只用整組顯示卡當鍵
TEST(ProbeIdentityLinux, BackendWithoutACaptureCardUsesTheWholeCardSet) {
  auto in = two_nvidia();
  in.backend = "pipewire";
  in.capture_card_known = false;
  in.capture_node.clear();
  in.via = "dmabuf";
  const auto r = pi::compose(in);
  ASSERT_FALSE(r.id.empty()) << r.why;
  EXPECT_EQ(r.id.rfind("pipewire|mem=4|cap=-|via=dmabuf|0000:01:00.0,", 0), 0u) << r.id;
  EXPECT_NE(r.id, pi::compose(two_nvidia()).id);  // 不會沿用 KMS 那一筆

  auto shm = in;
  shm.via = "mem";  // 走記憶體的路徑是另一種編碼裝置
  EXPECT_NE(pi::compose(shm).id, r.id);

  auto updated = in;
  updated.gpus[0].driver_version = "590.1";
  EXPECT_NE(pi::compose(updated).id, r.id);

  auto removed = in;
  removed.gpus.pop_back();
  EXPECT_NE(pi::compose(removed).id, r.id);

  auto no_via = in;
  no_via.via.clear();
  EXPECT_TRUE(pi::compose(no_via).id.empty());
  EXPECT_FALSE(pi::compose(no_via).why.empty());

  auto no_cards = in;
  no_cards.gpus.clear();
  EXPECT_TRUE(pi::compose(no_cards).id.empty());
}

TEST(ProbeIdentityLinux, FieldsCannotBreakTheFormat) {
  auto odd = two_nvidia();
  odd.gpus[0].driver_version = "580.95.05 beta;x|y,z\n";
  const auto r = pi::compose(odd);
  ASSERT_FALSE(r.id.empty());
  EXPECT_NE(r.id.find("580.95.05_beta_x_y_z"), std::string::npos);
  EXPECT_EQ(r.id.find('\n'), std::string::npos);
  EXPECT_EQ(r.id.find(' '), std::string::npos);
}

// ── 接到快取規則：空字串不存、字串不同就不沿用 ─────────────────────────

TEST(ProbeIdentityLinux, FeedsTheCacheRules) {
  const auto id = pi::compose(two_nvidia()).id;
  EXPECT_TRUE(pc::may_store(id, false, false, 26720));
  EXPECT_FALSE(pc::may_store(pi::compose(pi::inputs_t {}).id, false, false, 26720));

  pc::key_t stored;
  stored.adapter = id;
  EXPECT_EQ(pc::check_display(stored, id, false), pc::verdict_e::hit);

  auto updated = two_nvidia();
  updated.gpus[0].driver_version = updated.gpus[1].driver_version = "590.44.01";
  EXPECT_EQ(pc::check_display(stored, pi::compose(updated).id, false), pc::verdict_e::adapter_changed);
  EXPECT_EQ(pc::check_display(stored, "", false), pc::verdict_e::adapter_unknown);
}

// ── sysfs 讀取（假的目錄樹）───────────────────────────────────────────

TEST(ProbeIdentityLinux, CollectReadsCardsModulesAndKernel) {
  fake_tree_t t;
  t.card("card1", k_nvidia_uevent_a);
  t.card("card2", k_nvidia_uevent_b);
  t.module_version("nvidia", "580.95.05\n");
  t.kernel("6.18.2-2-cachyos\n");
  // 不是顯示卡節點的項目要略過
  write_file(t.sys() / "class" / "drm" / "card1-DP-2" / "status", "connected\n");
  write_file(t.sys() / "class" / "drm" / "renderD128" / "device" / "uevent", k_nvidia_uevent_a);
  write_file(t.sys() / "class" / "drm" / "version", "drm 1.1.0 20060810\n");

  auto in = pi::collect(t.sys(), t.proc());
  ASSERT_EQ(in.gpus.size(), 2u);
  EXPECT_EQ(in.kernel_release, "6.18.2-2-cachyos");
  std::sort(in.gpus.begin(), in.gpus.end(), [](const pi::gpu_t &a, const pi::gpu_t &b) {
    return a.node < b.node;
  });
  EXPECT_EQ(in.gpus[0].node, "card1");
  EXPECT_EQ(in.gpus[0].slot, "0000:01:00.0");
  EXPECT_EQ(in.gpus[0].ids, "10DE:2182/1458:3FBE");
  EXPECT_EQ(in.gpus[0].revision, "0xa1");
  EXPECT_EQ(in.gpus[0].driver, "nvidia");
  EXPECT_EQ(in.gpus[0].driver_version, "580.95.05");
  EXPECT_EQ(in.gpus[1].slot, "0000:02:00.0");
  EXPECT_EQ(in.gpus[1].ids, "10DE:2182/1043:86A5");

  const auto r = pi::for_capture("kms", 4, "card1", t.sys(), t.proc());
  EXPECT_EQ(r.id, "kms|mem=4|cap=0000:01:00.0|"
                  "0000:01:00.0,10DE:2182/1458:3FBE,0xa1,nvidia,580.95.05;"
                  "0000:02:00.0,10DE:2182/1043:86A5,0xa1,nvidia,580.95.05");
}

TEST(ProbeIdentityLinux, CollectedIdentityChangesWithTheModuleVersion) {
  fake_tree_t t;
  t.card("card1", k_nvidia_uevent_a);
  t.module_version("nvidia", "580.95.05\n");
  t.kernel("6.18.2-2-cachyos\n");
  const auto before = pi::for_capture("kms", 4, "card1", t.sys(), t.proc()).id;
  ASSERT_FALSE(before.empty());
  EXPECT_EQ(before, pi::for_capture("kms", 4, "card1", t.sys(), t.proc()).id);  // 沒變就要相同（才會命中）

  t.module_version("nvidia", "590.44.01\n");
  const auto after = pi::for_capture("kms", 4, "card1", t.sys(), t.proc()).id;
  ASSERT_FALSE(after.empty());
  EXPECT_NE(before, after);
}

// §REVIEW-1224 P9-4：VR 探測快取的鍵（display_linux_vr.cpp 的 vr_probe_adapter_identity）。命中的條件是整串相同
TEST(ProbeIdentityLinux, VrKeyChangesWithTheEncodeCardAndTheDriver) {
  fake_tree_t t;
  t.card("card1", k_nvidia_uevent_a);
  t.card("card2", k_nvidia_uevent_b);
  t.module_version("nvidia", "580.95.05\n");
  t.kernel("6.18.2-2-cachyos\n");
  const auto key = [&](const char *adapter) {
    return pi::for_backend("vr", 4, adapter, t.sys(), t.proc()).id;
  };
  const auto first = key("cuda0@0000:01:00.0");
  ASSERT_FALSE(first.empty());
  EXPECT_EQ(first, key("cuda0@0000:01:00.0"));  // 下一場同一張卡：要命中
  EXPECT_NE(first, key("cuda1@0000:02:00.0"));  // 遊戲（編碼器）換到另一張
  EXPECT_NE(first, key("cuda0@0000:02:00.0"));  // CUDA 序號重排

  t.module_version("nvidia", "590.44.01\n");
  EXPECT_NE(first, key("cuda0@0000:01:00.0"));  // 驅動換版

  t.module_version("nvidia", "580.95.05\n");
  EXPECT_EQ(first, key("cuda0@0000:01:00.0"));
  t.card("card0", k_intel_uevent, "0x04\n");
  EXPECT_NE(first, key("cuda0@0000:01:00.0"));  // 多了一張卡

  // 落地檔：同一份字串存進去、讀回來要對得上，驅動換版就對不上
  namespace ps = vr::probe_store;
  ps::entry_t e;
  e.key.adapter = ps::sanitize("cuda0@0000:01:00.0");
  e.key.gpus = ps::sanitize(first);
  e.state.chosen = "nvenc";
  e.stored_unix = 1000;
  const auto parsed = ps::parse(ps::serialize({e}), 4);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_NE(ps::find(*parsed, e.key, 1001, 3600), nullptr);
  auto newer = e.key;
  newer.gpus = "vr|other";
  EXPECT_EQ(ps::find(*parsed, newer, 1001, 3600), nullptr);
}

TEST(ProbeIdentityLinux, CollectInTreeDriverUsesKernelRelease) {
  fake_tree_t t;
  t.card("card0", k_intel_uevent, "0x04\n");
  t.kernel("6.18.2-2-cachyos\n");
  const auto r = pi::for_capture("kms", 3, "card0", t.sys(), t.proc());
  EXPECT_EQ(r.id, "kms|mem=3|cap=0000:00:02.0|0000:00:02.0,8086:A780/1458:D000,0x04,i915,k:6.18.2-2-cachyos");
}

TEST(ProbeIdentityLinux, CollectVirtualCardWithoutDeviceStillCountsAsACard) {
  fake_tree_t t;
  t.card("card1", k_nvidia_uevent_a);
  t.module_version("nvidia", "580.95.05\n");
  t.kernel("6.18.2-2-cachyos\n");
  const auto without = pi::for_capture("kms", 4, "card1", t.sys(), t.proc()).id;

  fs::create_directories(t.sys() / "class" / "drm" / "card0");  // 沒有 device/uevent 的虛擬卡
  const auto with = pi::for_capture("kms", 4, "card1", t.sys(), t.proc());
  ASSERT_FALSE(with.id.empty()) << with.why;
  EXPECT_NE(with.id.find("nodev:card0"), std::string::npos);
  EXPECT_NE(without, with.id);  // 多了一張卡：算變動
}

TEST(ProbeIdentityLinux, CollectMissingTreeIsNotCacheable) {
  fake_tree_t t;  // 空的樹：沒有 /sys/class/drm
  const auto r = pi::for_capture("kms", 4, "card1", t.sys(), t.proc());
  EXPECT_TRUE(r.id.empty());
  EXPECT_FALSE(r.why.empty());

  // 有卡但驅動版本與核心版本都讀不到
  fake_tree_t t2;
  t2.card("card1", k_nvidia_uevent_a);
  const auto r2 = pi::for_capture("kms", 4, "card1", t2.sys(), t2.proc());
  EXPECT_TRUE(r2.id.empty());
  EXPECT_FALSE(r2.why.empty());

  // 擷取的卡不在 sysfs 清單裡
  fake_tree_t t3;
  t3.card("card1", k_nvidia_uevent_a);
  t3.module_version("nvidia", "580.95.05\n");
  const auto r3 = pi::for_capture("kms", 4, "card9", t3.sys(), t3.proc());
  EXPECT_TRUE(r3.id.empty());
  EXPECT_NE(r3.why.find("card9"), std::string::npos);
}
