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
    CHECK(mediamove::dropCopyAfterFailedDelete(false, true));    // 單一檔案還在：刪掉目的的複本
    CHECK(!mediamove::dropCopyAfterFailedDelete(false, false));  // 檔案已經不在了：目的是唯一一份
    CHECK(!mediamove::dropCopyAfterFailedDelete(true, true));    // 資料夾可能刪了一部分：留著目的
    CHECK(!mediamove::dropCopyAfterFailedDelete(true, false));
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
    testReadOnlyRetry();
    printf("media_move_policy: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
