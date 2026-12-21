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

TEST(MediaMovePolicy, DecideAfterFailedDeleteBoundaries) {
  using media_move_policy::delete_progress_t;
  using media_move_policy::failed_delete_action_e;

  // 單一檔案還在且未刪掉任何項目：刪掉目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {false, true, 0, 0, 0}), failed_delete_action_e::drop_copy);
  EXPECT_TRUE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {false, true, 0, 0, 0}));

  // 檔案已經不在了：目的是唯一一份，不可刪
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {false, false, 0, 0, 0}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {false, false, 0, 0, 0}));

  // 資料夾第一個檔就失敗（0 個檔、0 個目錄、0 個其他項目被刪）：來源仍完整，刪掉目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 0, 0}), failed_delete_action_e::drop_copy);
  EXPECT_TRUE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, true, 0, 0, 0}));

  // 資料夾已刪掉 1 個一般檔（含 0 位元組檔）：保留目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 1, 0, 0}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, true, 1, 0, 0}));

  // 整棵只有空目錄的邊界：一個空目錄都還沒刪 → drop_copy
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 0, 0}), failed_delete_action_e::drop_copy);
  // 整棵只有空目錄的邊界：已刪掉 1 個空子目錄 → keep_copy
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 1, 0}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, true, 0, 1, 0}));

  // 已刪掉空子目錄後遇到鎖住的一般檔：保留目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 1, 0}), failed_delete_action_e::keep_copy);

  // 已刪掉連結或其他項目：保留目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 0, 1}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, true, 0, 0, 1}));

  // 資料夾已不在：保留目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, false, 0, 0, 0}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, false, 0, 0, 0}));
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, false, 2, 1, 0}), failed_delete_action_e::keep_copy);

  // T50a：刪除數全 0 但途中有項目消失／changed／被略過（uncertain > 0）：來源不再算原封不動，必須保留目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 0, 0, 1}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {true, true, 0, 0, 0, 1}));
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {false, true, 0, 0, 0, 1}), failed_delete_action_e::keep_copy);
  EXPECT_FALSE(media_move_policy::drop_copy_after_failed_delete(delete_progress_t {false, true, 0, 0, 0, 1}));
  // 完全沒動到的對照仍可刪目的複本
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(delete_progress_t {true, true, 0, 0, 0, 0}), failed_delete_action_e::drop_copy);
}

TEST(MediaMovePolicy, FailedDeleteMessageFormatting) {
  using media_move_policy::failed_delete_action_e;

  EXPECT_EQ(media_move_policy::failed_delete_message(failed_delete_action_e::drop_copy, "failed: remove error"), "failed: move failed, source unchanged (remove error)");
  EXPECT_EQ(media_move_policy::failed_delete_message(failed_delete_action_e::keep_copy, "failed: remove error"), "failed: move partially completed, items remain at source (remove error)");
  EXPECT_EQ(media_move_policy::failed_delete_message(failed_delete_action_e::drop_copy, "access denied"), "failed: move failed, source unchanged (access denied)");
  EXPECT_EQ(media_move_policy::failed_delete_message(failed_delete_action_e::keep_copy, ""), "failed: move partially completed, items remain at source");
  EXPECT_EQ(media_move_policy::failed_delete_message(failed_delete_action_e::drop_copy, "failed:  \t "), "failed: move failed, source unchanged");
}
