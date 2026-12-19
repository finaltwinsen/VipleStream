/**
 * @file src/media_move_policy.h
 * @brief §MEDIA-XVOL：§MEDIA-FILEOPS 移動的決策（純邏輯，沒有檔案系統，單元測試直接 include）。
 *
 * 跨磁碟區的移動是「複製再刪來源」。12-19 在開發機 C:→D: 實測：複製途中來源被別的程式開著（不給刪除共用），
 * 複製照樣完成、刪來源失敗，結果目的多一份完整複本、來源也還在，client 只看到 failed。
 * 來源是單一檔案而且還在＝刪除根本沒動到它（單一檔案的刪除是一次完成的），把剛複製的目的刪掉，回到「什麼都沒做」。
 * 來源是資料夾時可能已經刪掉一部分，目的那一份是唯一完整的，留著。
 *
 * Qt client 的本機移動用同一條規則：moonlight-qt/app/backend/mediamovepolicy.h 的 dropCopyAfterFailedDelete。
 */
#pragma once

#include <string>

namespace media_move_policy {

  /// 改名的結果（media_share.cpp 的 rename_in_place 回傳值）能不能改走「複製再刪」：只有跨磁碟區（"cross"）。
  inline bool copy_after_rename(const std::string &rename_result) {
    return rename_result == "cross";
  }

  /// 複製完成、刪來源失敗後，要不要把目的的複本刪掉。
  inline bool drop_copy_after_failed_delete(bool src_is_dir, bool src_still_there) {
    return !src_is_dir && src_still_there;
  }

}  // namespace media_move_policy
