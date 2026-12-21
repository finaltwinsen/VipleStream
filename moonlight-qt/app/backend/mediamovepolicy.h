// VipleStream §MEDIA-XVOL：媒體庫「本機」移動的決策（純邏輯，不碰檔案系統，方便單元測試）。
//
// 背景（12-19 在開發機 C:→D: 實測，medialibrary.cpp 的 runLocal）：
// 1. 檔案用 QFile::rename 移動。跨磁碟區時這個呼叫本身就把整個檔案搬過去才返回（是 Qt 還是系統做的複製沒有追，
//    只看到結果）：移動 1 GB 的檔案時取消完全沒作用（150 ms 時按取消，約 1.1 秒後照樣回報成功）、
//    沒有進度、也沒經過可用空間檢查。
//    改成只做系統改名、不准它自己複製（Windows：MoveFileExW 不帶 MOVEFILE_COPY_ALLOWED；POSIX：rename），
//    跨磁碟區才交給下面可取消、有進度、有空間檢查的 copyTree。
// 2. 以前任何改名失敗都會退回「複製再刪」。來源被別的程式開著（不給刪除共用）時，同一個磁碟區也會整份複製過去、
//    接著刪不掉來源，結果目的多一份完整複本、介面報「failed: remove error」。只有跨磁碟區才該複製。
// 3. 複製完成後刪來源失敗（T47 擴充）：依實際刪除明細判斷——來源仍在且一個一般檔、目錄、其他項目都還沒刪掉，
//    代表來源原封不動，把剛複製的目的整棵刪掉並回報「來源未變」；只要已刪掉任何項目（含 0 位元組檔、空目錄、連結）
//    或來源已不在，就保留目的複本並回報「部分完成，來源還剩東西」。
//    T50a：刪除途中項目消失（missing）、changed 或有任何略過，都算來源有變動／不確定；
//    即使刪除數全 0 也不能當成原封不動而刪掉目的複本（那可能是消失項目的唯一一份）。
//    host 端用同一套規則，內容必須保持一致：Sunshine/src/media_move_policy.h
//    （decide_after_failed_delete / drop_copy_after_failed_delete / failed_delete_message）。
// 4. Windows 的唯讀檔、唯讀資料夾刪不掉（QFile::remove、rmdir 都失敗），跨磁碟區移動資料夾時來源刪到一半就停。
//    刪不掉而且確實有唯讀屬性時，清掉屬性再刪一次（連結不動）。host 端（Sunshine media_share_at.h）本來就這樣做。
#pragma once

#include <cerrno>
#include <cstdint>
#include <string>

namespace mediamove {

enum class RenameResult {
    Done,         // 改名完成
    Exists,       // 目的地已有同名項目（沒有覆蓋）
    CrossVolume,  // 來源與目的不在同一個磁碟區
    NotFound,     // 來源不見了
    Failed,       // 其他原因（被別的程式開著、沒有權限…）
};

// Windows：MoveFileExW(from, to, 0) 失敗時的 GetLastError()。數值直接寫死，這個標頭才不必拉進 <windows.h>。
inline RenameResult fromWinError(unsigned long code)
{
    switch (code) {
    case 0:
        return RenameResult::Done;
    case 17:  // ERROR_NOT_SAME_DEVICE
        return RenameResult::CrossVolume;
    case 80:   // ERROR_FILE_EXISTS
    case 183:  // ERROR_ALREADY_EXISTS
        return RenameResult::Exists;
    case 2:  // ERROR_FILE_NOT_FOUND
    case 3:  // ERROR_PATH_NOT_FOUND
        return RenameResult::NotFound;
    default:
        return RenameResult::Failed;
    }
}

// POSIX：renameat2(RENAME_NOREPLACE)／rename 失敗時的 errno
inline RenameResult fromErrno(int e)
{
    if (e == 0) {
        return RenameResult::Done;
    }
    if (e == EXDEV) {
        return RenameResult::CrossVolume;
    }
    if (e == EEXIST || e == ENOTEMPTY) {
        return RenameResult::Exists;
    }
    if (e == ENOENT) {
        return RenameResult::NotFound;
    }
    return RenameResult::Failed;
}

// 改名沒成功時，能不能改走「複製再刪」：只有跨磁碟區。
inline bool copyAfterRename(RenameResult r)
{
    return r == RenameResult::CrossVolume;
}

// 刪來源失敗時的實際進度明細（0 位元組檔算入 filesRemoved、空目錄算入 dirsRemoved）。
// 對應 host 端 Sunshine/src/media_move_policy.h 的 delete_progress_t。
struct DeleteProgress {
    bool srcIsDir = false;
    bool srcStillThere = false;
    std::uint64_t filesRemoved = 0;  // 實際刪掉的一般檔數（含 0 位元組檔）
    std::uint64_t dirsRemoved = 0;   // 實際刪掉的目錄數（含空目錄）
    std::uint64_t otherRemoved = 0;  // 實際刪掉的連結或其他非目錄項目數
    std::uint64_t uncertain = 0;     // 來源有變動或不確定（項目消失、changed、被略過）
};

enum class FailedDeleteAction {
    DropCopy,  // 來源未動，刪掉目的複本
    KeepCopy,  // 來源可能不完整或已不在，保留目的複本
};

// 複製完成、刪來源失敗後，依實際刪除明細決定目的複本去留（與 Sunshine/src/media_move_policy.h 一致）。
// 整棵只有空目錄的邊界：還沒刪掉任何空目錄時（dirsRemoved == 0）→ DropCopy；一旦刪掉任一空目錄 → KeepCopy。
inline FailedDeleteAction decideAfterFailedDelete(const DeleteProgress& p)
{
    if (p.srcStillThere && p.filesRemoved == 0 && p.dirsRemoved == 0 && p.otherRemoved == 0 && p.uncertain == 0) {
        return FailedDeleteAction::DropCopy;
    }
    return FailedDeleteAction::KeepCopy;
}

// 複製完成、刪來源失敗後，要不要把目的的複本刪掉。
inline bool dropCopyAfterFailedDelete(const DeleteProgress& p)
{
    return decideAfterFailedDelete(p) == FailedDeleteAction::DropCopy;
}

// 刪來源失敗時回報給使用者的固定英文訊息（與 Sunshine/src/media_move_policy.h 一致；不含路徑或檔名）。
inline std::string failedDeleteMessage(FailedDeleteAction action, const std::string& reason)
{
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
    const std::string base = action == FailedDeleteAction::DropCopy
                                 ? "failed: move failed, source unchanged"
                                 : "failed: move partially completed, items remain at source";
    if (detail.empty()) {
        return base;
    }
    return base + " (" + detail + ")";
}

// 刪不掉時要不要清掉唯讀屬性再試一次：只在 Windows、不是連結、而且確實有唯讀屬性。
inline bool retryWithoutReadOnly(bool windows, bool isLink, bool readOnlyAttr)
{
    return windows && !isLink && readOnlyAttr;
}

}  // namespace mediamove
