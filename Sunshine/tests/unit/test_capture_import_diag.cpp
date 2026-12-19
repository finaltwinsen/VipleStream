/**
 * @file tests/unit/test_capture_import_diag.cpp
 * @brief §CAP-IMPORT-DIAG：DMA-BUF 匯入診斷的純函式（fourcc、裝置號碼、是不是同一個 DRM 裝置、log 限量）。
 */
#include "../tests_common.h"

#include <src/platform/linux/capture_import_diag.h>

using namespace platf::import_diag;

namespace {
  // Linux 的 dev_t：DRM 字元裝置 major 226；card 從 minor 0、render node 從 128 起
  constexpr std::uint64_t dev(unsigned major, unsigned minor) {
    return (static_cast<std::uint64_t>(major & 0xfffu) << 8) | (minor & 0xffu) | (static_cast<std::uint64_t>(minor & ~0xffu) << 12);
  }
}  // namespace

TEST(CaptureImportDiag, FourccText) {
  EXPECT_EQ(fourcc_text(0x34325241u), "AR24");  // 12-19 虛擬螢幕（PipeWire）那條：ARGB8888，匯入成功
  EXPECT_EQ(fourcc_text(0x30334241u), "AB30");  // 12-19 KMS 那條：ABGR2101010（10 bit），匯入失敗
  EXPECT_EQ(fourcc_text(0x3231564eu), "NV12");
  EXPECT_EQ(fourcc_text(0x00000041u), "A???");
}

TEST(CaptureImportDiag, DevNumbers) {
  EXPECT_EQ(dev_major(dev(226, 1)), 226u);
  EXPECT_EQ(dev_minor(dev(226, 1)), 1u);
  EXPECT_EQ(dev_minor(dev(226, 129)), 129u);
  EXPECT_EQ(dev_minor(dev(226, 300)), 300u);  // minor 超過 255 的編碼
  EXPECT_EQ(dev_text(dev(226, 2)), "226:2");
  EXPECT_EQ(dev_text(0), "none");
}

TEST(CaptureImportDiag, SameDevice) {
  const auto card1 = dev(226, 1);
  const auto card2 = dev(226, 2);
  const auto render128 = dev(226, 128);
  EXPECT_EQ(same_drm_device(card1, card1), same_e::same);
  EXPECT_EQ(same_drm_device(card1, card2), same_e::different);  // 螢幕接在一張卡、編碼器開另一張
  EXPECT_EQ(same_drm_device(render128, render128), same_e::same);
  EXPECT_EQ(same_drm_device(card1, render128), same_e::unknown);  // card 對 render node：比不出來，不亂下結論
  EXPECT_EQ(same_drm_device(0, card1), same_e::unknown);  // 擷取不是 KMS（沒有記錄）
  EXPECT_EQ(same_drm_device(card1, 0), same_e::unknown);
  EXPECT_EQ(same_drm_device(card1, dev(29, 1)), same_e::unknown);  // 不是同一種裝置
  EXPECT_STREQ(to_string(same_e::same), "yes");
  EXPECT_STREQ(to_string(same_e::different), "no");
  EXPECT_STREQ(to_string(same_e::unknown), "unknown");
}

TEST(CaptureImportDiag, FailureLogIsRateLimitedToPowersOfTwo) {
  int printed = 0;
  for (std::uint64_t n = 1; n <= 43; ++n) {  // 12-19 那一場共 43 次
    printed += should_log_failure(n) ? 1 : 0;
  }
  EXPECT_EQ(printed, 6);  // 1、2、4、8、16、32
  EXPECT_FALSE(should_log_failure(0));
  EXPECT_TRUE(should_log_failure(1));
  EXPECT_FALSE(should_log_failure(3));
  EXPECT_TRUE(should_log_failure(1024));
}

TEST(CaptureImportDiag, CountersAccumulate) {
  const auto ok0 = ok_count();
  const auto fail0 = fail_count();
  note_ok();
  note_ok();
  const auto nth = note_fail();
  EXPECT_EQ(ok_count() - ok0, 2u);
  EXPECT_EQ(fail_count() - fail0, 1u);
  EXPECT_EQ(nth, fail0 + 1);
}
