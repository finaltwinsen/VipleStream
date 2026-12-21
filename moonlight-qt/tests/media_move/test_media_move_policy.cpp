// §MEDIA-XVOL 媒體庫本機移動的決策（app/backend/mediamovepolicy.h，純邏輯、不依賴 Qt）。
// 用 MSVC 直接編（見同目錄 run_tests.ps1）：pwsh moonlight-qt\tests\media_move\run_tests.ps1
#include "../../app/backend/mediamovepolicy.h"

#include <cerrno>
#include <cstdio>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using mediamove::RenameResult;

static void testWinErrors()
{
    CHECK(mediamove::fromWinError(0) == RenameResult::Done);
    CHECK(mediamove::fromWinError(17) == RenameResult::CrossVolume);   // ERROR_NOT_SAME_DEVICE
    CHECK(mediamove::fromWinError(183) == RenameResult::Exists);       // ERROR_ALREADY_EXISTS
    CHECK(mediamove::fromWinError(80) == RenameResult::Exists);        // ERROR_FILE_EXISTS
    CHECK(mediamove::fromWinError(2) == RenameResult::NotFound);
    CHECK(mediamove::fromWinError(3) == RenameResult::NotFound);
    CHECK(mediamove::fromWinError(32) == RenameResult::Failed);        // ERROR_SHARING_VIOLATION（被別的程式開著）
    CHECK(mediamove::fromWinError(5) == RenameResult::Failed);         // ERROR_ACCESS_DENIED
}

static void testErrno()
{
    CHECK(mediamove::fromErrno(0) == RenameResult::Done);
    CHECK(mediamove::fromErrno(EXDEV) == RenameResult::CrossVolume);
    CHECK(mediamove::fromErrno(EEXIST) == RenameResult::Exists);
    CHECK(mediamove::fromErrno(ENOTEMPTY) == RenameResult::Exists);
    CHECK(mediamove::fromErrno(ENOENT) == RenameResult::NotFound);
    CHECK(mediamove::fromErrno(EACCES) == RenameResult::Failed);
    CHECK(mediamove::fromErrno(EBUSY) == RenameResult::Failed);
    CHECK(mediamove::fromErrno(EPERM) == RenameResult::Failed);
}

static void testCopyAfterRename()
{
    // 只有跨磁碟區才複製再刪；被開著、沒權限都不該複製（12-19 實測：以前會在目的留一份完整複本再報錯）
    CHECK(mediamove::copyAfterRename(RenameResult::CrossVolume));
    CHECK(!mediamove::copyAfterRename(RenameResult::Failed));
    CHECK(!mediamove::copyAfterRename(RenameResult::Exists));
    CHECK(!mediamove::copyAfterRename(RenameResult::NotFound));
    CHECK(!mediamove::copyAfterRename(RenameResult::Done));
}

static void testDropCopy()
{
    using mediamove::DeleteProgress;
    using mediamove::FailedDeleteAction;

    // 單一檔案還在且未刪掉任何項目：刪掉目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{false, true, 0, 0, 0}) == FailedDeleteAction::DropCopy);
    CHECK(mediamove::dropCopyAfterFailedDelete(DeleteProgress{false, true, 0, 0, 0}));

    // 檔案已經不在了：目的是唯一一份
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{false, false, 0, 0, 0}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{false, false, 0, 0, 0}));

    // 資料夾第一個檔就失敗（0 個檔、0 個目錄、0 個其他項目被刪）：來源仍完整，刪掉目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0}) == FailedDeleteAction::DropCopy);
    CHECK(mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0}));

    // 資料夾已刪掉 1 個一般檔（含 0 位元組檔）：保留目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 1, 0, 0}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, true, 1, 0, 0}));

    // 整棵只有空目錄的邊界：一個空目錄都還沒刪 → DropCopy
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0}) == FailedDeleteAction::DropCopy);
    // 整棵只有空目錄的邊界：已刪掉 1 個空子目錄 → KeepCopy
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 1, 0}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, true, 0, 1, 0}));

    // 已刪掉空子目錄後遇到鎖住的一般檔：同樣不可刪目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 1, 0}) == FailedDeleteAction::KeepCopy);

    // 已刪掉連結或其他項目：保留目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 0, 1}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, true, 0, 0, 1}));

    // 資料夾已不在：保留目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, false, 0, 0, 0}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, false, 0, 0, 0}));
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, false, 2, 1, 0}) == FailedDeleteAction::KeepCopy);

    // T50a：刪除數全 0 但途中有項目消失／changed／被略過（uncertain > 0）：來源不再算原封不動，必須保留目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0, 1}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0, 1}));
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{false, true, 0, 0, 0, 1}) == FailedDeleteAction::KeepCopy);
    CHECK(!mediamove::dropCopyAfterFailedDelete(DeleteProgress{false, true, 0, 0, 0, 1}));
    // 完全沒動到的對照仍可刪目的複本
    CHECK(mediamove::decideAfterFailedDelete(DeleteProgress{true, true, 0, 0, 0, 0}) == FailedDeleteAction::DropCopy);
}

static void testFailedDeleteMessage()
{
    using mediamove::FailedDeleteAction;

    CHECK(mediamove::failedDeleteMessage(FailedDeleteAction::DropCopy, "failed: remove error")
          == "failed: move failed, source unchanged (remove error)");
    CHECK(mediamove::failedDeleteMessage(FailedDeleteAction::KeepCopy, "failed: remove error")
          == "failed: move partially completed, items remain at source (remove error)");
    CHECK(mediamove::failedDeleteMessage(FailedDeleteAction::DropCopy, "access denied")
          == "failed: move failed, source unchanged (access denied)");
    CHECK(mediamove::failedDeleteMessage(FailedDeleteAction::KeepCopy, "")
          == "failed: move partially completed, items remain at source");
    CHECK(mediamove::failedDeleteMessage(FailedDeleteAction::DropCopy, "failed:  \t ")
          == "failed: move failed, source unchanged");
}

static void testReadOnlyRetry()
{
    CHECK(mediamove::retryWithoutReadOnly(true, false, true));
    CHECK(!mediamove::retryWithoutReadOnly(false, false, true));  // POSIX 刪檔只看上層資料夾
    CHECK(!mediamove::retryWithoutReadOnly(true, true, true));    // 連結不動
    CHECK(!mediamove::retryWithoutReadOnly(true, false, false));  // 沒有唯讀屬性：失敗是別的原因
}

int main()
{
    testWinErrors();
    testErrno();
    testCopyAfterRename();
    testDropCopy();
    testFailedDeleteMessage();
    testReadOnlyRetry();
    printf("media_move_policy: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
