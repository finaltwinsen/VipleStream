/**
 * @file tests/unit/test_media_share.cpp
 * @brief Test src/media_share.*（§VR-PLAYER V3：路徑不可跑出分享資料夾、HTTP Range 解析與每次回應的長度上限）。
 */
#include "../tests_common.h"

#include <src/config.h>
#include <src/media_share.h>

TEST(MediaShareTest, SelfTest) {
  EXPECT_EQ(media_share::self_test(), 0);
}

TEST(MediaShareTest, DefaultFolderOnly) {
  // §MEDIA-DEFAULT（2.0.134 起）：沒設 media_dirs 只開放一個預設資料夾（那個資料夾不存在時是零個），不是整台 PC
  const auto saved_dirs = config::nvhttp.media_dirs;
  const bool saved_share = config::nvhttp.media_share;
  config::nvhttp.media_share = true;
  config::nvhttp.media_dirs.clear();
  const auto roots = media_share::roots();
  EXPECT_LE(roots.size(), 1u);
  for (const auto &r : roots) {
    EXPECT_FALSE(r.drive);
    std::filesystem::path p;
    std::string err;
    EXPECT_TRUE(media_share::resolve(r.index, "", &p, &err));
    EXPECT_FALSE(media_share::resolve(r.index, "..", &p, &err));
  }
  config::nvhttp.media_dirs = saved_dirs;
  config::nvhttp.media_share = saved_share;
}

TEST(MediaShareTest, WholePcWithStar) {
  // media_dirs = *＝整台 PC：每個根都是磁碟機（Linux 是 /），從根出發的 .. 一律拒絕；media_write 開著也不可寫
  const auto saved_dirs = config::nvhttp.media_dirs;
  const bool saved_share = config::nvhttp.media_share;
  const bool saved_write = config::nvhttp.media_write;
  config::nvhttp.media_share = true;
  config::nvhttp.media_write = true;
  config::nvhttp.media_dirs = {"*"};
  const auto roots = media_share::roots();
  ASSERT_FALSE(roots.empty());
  for (const auto &r : roots) {
    EXPECT_TRUE(r.drive);
    EXPECT_FALSE(media_share::root_writable(r));
  }
  std::filesystem::path p;
  std::string err;
  EXPECT_TRUE(media_share::resolve(roots[0].index, "", &p, &err));
  EXPECT_FALSE(media_share::resolve(roots[0].index, "..", &p, &err));
  EXPECT_FALSE(media_share::resolve(roots[0].index, "a/../../b", &p, &err));
  const auto refused = media_share::start_background("move", roots[0].index, "viple-no-such-item", roots[0].index, "", true);
  EXPECT_NE(refused.status, 200);
  EXPECT_EQ(refused.job, 0u);
  config::nvhttp.media_dirs = saved_dirs;
  config::nvhttp.media_share = saved_share;
  config::nvhttp.media_write = saved_write;
}

TEST(MediaShareTest, Disabled) {
  // media_share = disabled：沒有任何根，所有路徑都拒絕
  const bool saved = config::nvhttp.media_share;
  config::nvhttp.media_share = false;
  EXPECT_TRUE(media_share::roots().empty());
  std::filesystem::path p;
  std::string err;
  EXPECT_FALSE(media_share::resolve(0, "", &p, &err));
  config::nvhttp.media_share = saved;
}
