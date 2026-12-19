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
// 3. 複製完成後刪來源失敗：來源是單一檔案而且還在＝來源沒被動過，把剛複製的目的刪掉，回到「什麼都沒做」；
//    資料夾可能已經刪掉一部分，這時目的那一份是唯一完整的，留著。
// 4. Windows 的唯讀檔、唯讀資料夾刪不掉（QFile::remove、rmdir 都失敗），跨磁碟區移動資料夾時來源刪到一半就停。
//    刪不掉而且確實有唯讀屬性時，清掉屬性再刪一次（連結不動）。host 端（Sunshine media_share_at.h）本來就這樣做。
#pragma once

#include <cerrno>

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

// 複製完成、刪來源失敗後，要不要把目的的複本刪掉。
inline bool dropCopyAfterFailedDelete(bool srcIsDir, bool srcStillThere)
{
    return !srcIsDir && srcStillThere;
}

// 刪不掉時要不要清掉唯讀屬性再試一次：只在 Windows、不是連結、而且確實有唯讀屬性。
inline bool retryWithoutReadOnly(bool windows, bool isLink, bool readOnlyAttr)
{
    return windows && !isLink && readOnlyAttr;
}

}  // namespace mediamove
