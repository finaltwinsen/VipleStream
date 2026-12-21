// VipleStream §MEDIA-XVOL：媒體庫本機移動用到的系統呼叫（決策在 mediamovepolicy.h）。
// 獨立成一個檔：<windows.h> 的巨集（min、max…）不要漏進 medialibrary.cpp。
#pragma once

#include "mediamovepolicy.h"

#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>

namespace mediamove {

// 只做系統改名、不准自己複製：Windows 的 MoveFileExW 不帶 MOVEFILE_COPY_ALLOWED、也不帶 MOVEFILE_REPLACE_EXISTING；
// Linux 用 renameat2(RENAME_NOREPLACE)，不支援時先確認目的不存在再 rename。目的地已有同名項目時一律不覆蓋。
// 連結移動的是連結本身。路徑要是絕對路徑。
RenameResult renameNoCopy(const QString& from, const QString& to);

// Windows：這個項目（不是連結）有唯讀屬性就清掉，回傳有沒有清。其他平台一律 false（POSIX 刪檔只看上層資料夾的權限）。
bool clearReadOnly(const QString& path);

// Windows：把 clearReadOnly 清掉的唯讀屬性加回去。清掉之後還是刪不掉（例如被別的程式開著）時呼叫，
// 操作失敗就不要讓使用者的來源檔默默少了唯讀屬性。其他平台不做事。
void restoreReadOnly(const QString& path);

// §MEDIA-XVOL（T47）：removeTree 的刪除統計與第一個失敗項目（對應 host 端 media_share_at.h 的 erase_stats_t）。
struct RemoveStats {
    std::uint64_t filesRemoved = 0;   // 實際刪掉的一般檔數（含 0 位元組檔與 .lnk 捷徑）
    std::uint64_t dirsRemoved = 0;    // 實際刪掉的目錄數（含空目錄）
    std::uint64_t otherRemoved = 0;   // 實際刪掉的連結或其他非目錄項目數
    std::uint64_t uncertain = 0;      // 來源有變動或不確定（項目消失、changed、被略過）
    unsigned long firstErrorCode = 0; // 第一個系統錯誤碼（Win32 或 errno；非系統錯誤為 0）
    QString firstFailedRel;           // 相對於起點的路徑（起點本身為空；不可印進 log）
};

using RemoveProgressFn = std::function<void(qint64, qint64, bool)>;

// 刪除單一檔案／目錄項目，失敗時回傳系統錯誤碼（Windows GetLastError / POSIX errno）。
bool removeFileEntry(const QString& path, unsigned long* errorCode = nullptr);
bool removeDirEntry(const QString& path, unsigned long* errorCode = nullptr);

// 遞迴刪除檔案、連結（含 Windows junction）或目錄。連結只移除連結本身。
// stats（可省）：回報實際刪掉的一般檔／目錄／其他數量與第一個失敗項目。
bool removeTree(const QString& path, std::atomic<bool>* cancel, qint64* done, qint64 total,
                const RemoveProgressFn& progress, QString* error, RemoveStats* stats = nullptr);

}  // namespace mediamove
