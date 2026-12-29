/**
 * @file tests/unit/test_dualgpu_prescan_contract.cpp
 * @brief §LOCK-PRESCAN／§SCAN-PAR：Linux 與 Windows 共用鎖外髒頁掃描與輔助執行緒池（原始碼契約測試）。
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
  std::string read_source(const char *rel) {
    std::vector<fs::path> bases;
#ifdef SUNSHINE_SOURCE_DIR
    bases.emplace_back(SUNSHINE_SOURCE_DIR);
#endif
    bases.push_back(fs::path(__FILE__).parent_path() / "../..");
    bases.emplace_back("Sunshine");
    for (const auto &b : bases) {
      std::ifstream in(b / rel, std::ios::binary);
      if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string out = ss.str();
        for (const char c : out) {
          if (c != '\r') {}
        }
        out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
        return out;
      }
    }
    return {};
  }
}  // namespace

TEST(DualGpuPrescanContract, PrescanIsSharedByWindowsAndLinux) {
  const std::string cpp = read_source("tools/linux_vr/dualgpu/viple_layer.cpp");
  ASSERT_FALSE(cpp.empty());
  const auto a = cpp.find("void s1b_prescan(WpPreSet &ps)");
  ASSERT_NE(a, std::string::npos);
  const auto b = cpp.find("void s1b_copy_mem(Mem &m, WpPre *pre, bool own);", a);
  ASSERT_NE(b, std::string::npos);
  const std::string fn = cpp.substr(a, b - a);
  EXPECT_EQ(fn.find("#if defined(_WIN32)"), std::string::npos) << fn;
  EXPECT_NE(fn.find("g.mu.unlock();"), std::string::npos);
  EXPECT_NE(fn.find("wp_scan_par(jobs.data(), nj)"), std::string::npos);
  EXPECT_NE(fn.find("g.mu.lock_outer();"), std::string::npos);
  EXPECT_NE(fn.find("prescan_busy.fetch_add"), std::string::npos);
  EXPECT_NE(fn.find("m.pin++"), std::string::npos);
  EXPECT_NE(cpp.find("VIPLE_MIRROR_PRESCAN"), std::string::npos);
}

TEST(DualGpuPrescanContract, LinuxDirtyTrackingIsThreadSafeAndSharesPool) {
  const std::string dirty = read_source("tools/linux_vr/dualgpu/viple_layer_dirty.inc");
  ASSERT_FALSE(dirty.empty());
  EXPECT_EQ(dirty.find("thread_local page_region"), std::string::npos);  // initial-exec TLS 放不下，layer 會載入失敗
  EXPECT_EQ(dirty.find("static page_region v[512]"), std::string::npos);
  EXPECT_NE(dirty.find("std::atomic<uint64_t> scans"), std::string::npos);
  EXPECT_NE(dirty.find("#include \"viple_layer_scan_par.inc\""), std::string::npos);
  const std::string win = read_source("tools/linux_vr/dualgpu/viple_layer_win32.inc");
  ASSERT_FALSE(win.empty());
  EXPECT_NE(win.find("#include \"viple_layer_scan_par.inc\""), std::string::npos);
  const std::string pool = read_source("tools/linux_vr/dualgpu/viple_layer_scan_par.inc");
  ASSERT_FALSE(pool.empty());
  EXPECT_NE(pool.find("vos::futex_wait"), std::string::npos);
  EXPECT_NE(pool.find("vos::futex_wake_all"), std::string::npos);
  EXPECT_EQ(pool.find("WaitOnAddress("), std::string::npos);
  EXPECT_EQ(pool.find("WakeByAddress"), std::string::npos);
}
