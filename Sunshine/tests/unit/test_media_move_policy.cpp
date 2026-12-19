/**
 * @file tests/unit/test_media_move_policy.cpp
 * @brief §MEDIA-XVOL：§MEDIA-FILEOPS 移動的決策（media_move_policy.h，header-only）。
 * 可以單獨編譯：scripts/ut/ut_build.cmd test_media_move_policy
 */
#include "../tests_common.h"

#include <src/media_move_policy.h>

TEST(MediaMovePolicy, OnlyCrossVolumeFallsBackToCopy) {
  EXPECT_TRUE(media_move_policy::copy_after_rename("cross"));
  // 目的地已存在、找不到來源、被別的程式開著、路徑在途中被換掉：都不可以改走複製再刪
  EXPECT_FALSE(media_move_policy::copy_after_rename("exists"));
  EXPECT_FALSE(media_move_policy::copy_after_rename("not found"));
  EXPECT_FALSE(media_move_policy::copy_after_rename("failed: The process cannot access the file because it is being used by another process."));
  EXPECT_FALSE(media_move_policy::copy_after_rename("failed: path changed during move"));
  EXPECT_FALSE(media_move_policy::copy_after_rename(""));
}

TEST(MediaMovePolicy, DropCopyOnlyWhenSingleFileSourceIsIntact) {
  // 12-19 實測：複製途中來源被鎖，刪不掉來源，目的原本會多一份完整複本
  EXPECT_TRUE(media_move_policy::drop_copy_after_failed_delete(false, true));
  // 檔案已經不在了：目的是唯一一份，不可刪
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(false, false));
  // 資料夾可能刪掉了一部分：目的是唯一完整的一份，留著
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(true, true));
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(true, false));
}
