// VipleStream §MEDIA-XVOL：媒體庫本機移動用到的系統呼叫（決策在 mediamovepolicy.h）。
// 獨立成一個檔：<windows.h> 的巨集（min、max…）不要漏進 medialibrary.cpp。
#pragma once

#include "mediamovepolicy.h"

#include <QString>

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

}  // namespace mediamove
