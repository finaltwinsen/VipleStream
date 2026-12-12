/**
 * @file tests/unit/test_vr_xid_attrib.cpp
 * @brief Test §XID-ATTRIB：src/vr/vr_xid_attrib.h 的 PCI 正規化與「Xid 是哪一張卡」判斷（同卡／不同卡／查不到）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <string>

// local imports
#include <src/vr/vr_xid_attrib.h>

namespace {

  const char *kSecond = "0000:01:00.0";  // 右眼編碼器那張（CUDA 的 cuDeviceGetPCIBusId 格式）

}  // namespace

TEST(VrXidAttrib, SameCardCountsAsSecondGpu) {
  // NVML 的 busId 帶 8 位數網域、CUDA 帶 4 位數：正規化後要相同
  EXPECT_EQ(vr::xid::classify("00000000:01:00.0", kSecond), vr::xid::target_e::second);
  EXPECT_EQ(vr::xid::classify("0000:01:00.0", "00000000:01:00.0"), vr::xid::target_e::second);
  EXPECT_EQ(vr::xid::classify("0000:1:00.0", kSecond), vr::xid::target_e::second);
  EXPECT_TRUE(vr::xid::counts_as_second_gpu(vr::xid::classify("0000:01:00.0", kSecond)));
}

TEST(VrXidAttrib, DifferentCardIsTheFirstGpu) {
  // 第一張卡（PCI 02:00）的 Xid 不能算成第二張卡出錯
  EXPECT_EQ(vr::xid::classify("00000000:02:00.0", kSecond), vr::xid::target_e::other);
  EXPECT_FALSE(vr::xid::counts_as_second_gpu(vr::xid::classify("00000000:02:00.0", kSecond)));
  EXPECT_EQ(vr::xid::classify("0000:03:00.0", "0000:04:00.0"), vr::xid::target_e::other);
}

TEST(VrXidAttrib, UnknownWhenEitherSideIsMissing) {
  EXPECT_EQ(vr::xid::classify("", kSecond), vr::xid::target_e::unknown);
  EXPECT_EQ(vr::xid::classify("0000:01:00.0", ""), vr::xid::target_e::unknown);
  EXPECT_EQ(vr::xid::classify("not a pci id", kSecond), vr::xid::target_e::unknown);
  EXPECT_EQ(vr::xid::classify("0000:01:00.0", "?:?"), vr::xid::target_e::unknown);
  // 查不到時沿用舊行為（當成第二張卡），第二張卡真的出錯時不會漏記
  EXPECT_TRUE(vr::xid::counts_as_second_gpu(vr::xid::target_e::unknown));
}

TEST(VrXidAttrib, NormalizeStripsDomainAndLeadingZeros) {
  EXPECT_EQ(vr::xid::detail::normalize_pci("  00000000:0A:1F.3\r\n"), "a:1f.3");
  EXPECT_EQ(vr::xid::detail::normalize_pci("0000:01:00.0"), "1:00.0");
  EXPECT_EQ(vr::xid::detail::normalize_pci("01:00.0"), "1:00.0");
  EXPECT_EQ(vr::xid::detail::normalize_pci(""), "");
  EXPECT_EQ(vr::xid::detail::normalize_pci("0000:01:00"), "");
}
