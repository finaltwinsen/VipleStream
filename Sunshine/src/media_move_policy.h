/**
 * @file src/media_move_policy.h
 * @brief §MEDIA-XVOL：§MEDIA-FILEOPS 移動的決策（純邏輯，沒有檔案系統，單元測試直接 include）。
 *
 * 跨磁碟區的移動是「複製再刪來源」。12-19 在開發機 C:→D: 實測：複製途中來源被別的程式開著（不給刪除共用），
 * 複製照樣完成、刪來源失敗，結果目的多一份完整複本、來源也還在，client 只看到 failed。
 * §MEDIA-XVOL 擴充（T47）：依實際刪除明細判斷——來源仍在且一個一般檔、目錄、其他項目都還沒刪掉，代表來源原封不動，
 * 把剛複製的目的整棵刪掉並回報「來源未變」；只要已經刪掉任何項目（含 0 位元組檔、空目錄、連結）或來源已不在，
 * 就保留目的複本並回報「部分完成，來源還剩東西」。
 * §REVIEW T50a：刪除途中項目消失（missing）、中途被換掉（changed）或有任何略過，都算「來源有變動／不確定」，
 * 即使刪除數全 0 也不能當成原封不動而刪掉目的複本（那可能是消失項目的唯一一份）。
 *
 * 整棵只有空目錄的邊界：還沒刪掉任何空目錄時（dirs_removed == 0）來源仍完整 → drop_copy；
 * 一旦已刪掉任一空目錄（dirs_removed > 0）→ keep_copy，避免把目的端也清掉而遺失空目錄結構。
 *
 * Qt client 的本機移動用同一套規則，內容必須保持一致：moonlight-qt/app/backend/mediamovepolicy.h
 * （decideAfterFailedDelete / dropCopyAfterFailedDelete / failedDeleteMessage）。
 */
#pragma once

#include <cstdint>
#include <string>

namespace media_move_policy {

  /// 刪來源失敗時的實際進度明細（0 位元組檔算入 files_removed、空目錄算入 dirs_removed）。
  struct delete_progress_t {
    bool src_is_dir = false;
    bool src_still_there = false;
    std::uint64_t files_removed = 0;  // 實際刪掉的一般檔數（含 0 位元組檔）
    std::uint64_t dirs_removed = 0;  // 實際刪掉的目錄數（含空目錄）
    std::uint64_t other_removed = 0;  // 實際刪掉的連結或其他非目錄項目數
    std::uint64_t uncertain = 0;      // 來源有變動或不確定（項目消失、changed、被略過）
  };

  enum class failed_delete_action_e {
    drop_copy,  // 來源未動，刪掉目的複本
    keep_copy,  // 來源可能不完整或已不在，保留目的複本
  };

  /// 改名的結果（media_share.cpp 的 rename_in_place 回傳值）能不能改走「複製再刪」：只有跨磁碟區（"cross"）。
  inline bool copy_after_rename(const std::string &rename_result) {
    return rename_result == "cross";
  }

  /// 複製完成、刪來源失敗後，依實際刪除明細決定目的複本去留（與 client mediamovepolicy.h 一致）。
  inline failed_delete_action_e decide_after_failed_delete(const delete_progress_t &p) {
    // 只有來源仍在、沒有刪掉任何一般檔、目錄（含空目錄）或其他項目，而且途中沒有任何變動／不確定時，
    // 才能確定來源完全未變。
    if (p.src_still_there && p.files_removed == 0 && p.dirs_removed == 0 && p.other_removed == 0 && p.uncertain == 0) {
      return failed_delete_action_e::drop_copy;
    }
    return failed_delete_action_e::keep_copy;
  }

  /// 複製完成、刪來源失敗後，要不要把目的的複本刪掉。
  inline bool drop_copy_after_failed_delete(const delete_progress_t &p) {
    return decide_after_failed_delete(p) == failed_delete_action_e::drop_copy;
  }

  /// 刪來源失敗時回報給 client 的固定英文訊息（與 client mediamovepolicy.h 一致；不含路徑或檔名）。
  inline std::string failed_delete_message(failed_delete_action_e action, const std::string &reason) {
    std::string detail = reason;
    const std::string prefix = "failed:";
    if (detail.compare(0, prefix.size(), prefix) == 0) {
      detail.erase(0, prefix.size());
    }
    const auto first = detail.find_first_not_of(" \t");
    if (first == std::string::npos) {
      detail.clear();
    } else {
      const auto last = detail.find_last_not_of(" \t");
      detail = detail.substr(first, last - first + 1);
    }
    const std::string base = action == failed_delete_action_e::drop_copy ? "failed: move failed, source unchanged" : "failed: move partially completed, items remain at source";
    if (detail.empty()) {
      return base;
    }
    return base + " (" + detail + ")";
  }

}  // namespace media_move_policy
