// §MEDIA-XVOL 媒體庫本機移動的系統呼叫（app/backend/mediamovefs.cpp），用真的檔案系統測。
// 用法：test_media_move_fs <暫存資料夾> [另一個磁碟區上的暫存資料夾]
// 沒給第二個參數時跳過跨磁碟區的項目。只在給的資料夾底下建立與刪除自己的檔案。
#include "../../app/backend/mediamovefs.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <cstdio>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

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

static void writeFile(const QString& p, qint64 bytes)
{
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly)) {
        return;
    }
    QByteArray b(1 << 20, 'v');
    for (qint64 left = bytes; left > 0;) {
        const qint64 n = qMin<qint64>(left, b.size());
        f.write(b.constData(), n);
        left -= n;
    }
}

static QByteArray readAll(const QString& p)
{
    QFile f(p);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

static void testSameVolume(const QString& a)
{
    const QString d1 = a + "/d1", d2 = a + "/d2";
    QDir().mkpath(d1);
    QDir().mkpath(d2);
    writeFile(d1 + "/f.bin", 1000);
    CHECK(mediamove::renameNoCopy(d1 + "/f.bin", d2 + "/f.bin") == RenameResult::Done);
    CHECK(!QFile::exists(d1 + "/f.bin") && QFile::exists(d2 + "/f.bin"));

    // 目的已有同名檔：不覆蓋
    writeFile(d1 + "/g.bin", 10);
    {
        QFile f(d2 + "/g.bin");
        CHECK(f.open(QIODevice::WriteOnly));
        f.write("keep");
    }
    CHECK(mediamove::renameNoCopy(d1 + "/g.bin", d2 + "/g.bin") == RenameResult::Exists);
    CHECK(readAll(d2 + "/g.bin") == "keep" && QFile::exists(d1 + "/g.bin"));

    // 資料夾
    QDir().mkpath(d1 + "/sub/x");
    CHECK(mediamove::renameNoCopy(d1 + "/sub", d2 + "/sub") == RenameResult::Done);
    CHECK(QFileInfo(d2 + "/sub/x").isDir() && !QFileInfo::exists(d1 + "/sub"));
    QDir().mkpath(d1 + "/sub");
    CHECK(mediamove::renameNoCopy(d1 + "/sub", d2 + "/sub") == RenameResult::Exists);

    CHECK(mediamove::renameNoCopy(d1 + "/nope", d2 + "/nope") == RenameResult::NotFound);

#ifdef Q_OS_WIN
    // 被別的程式開著（不給刪除共用）：Failed，不是 CrossVolume，呼叫端就不會改走複製再刪
    writeFile(d1 + "/lock.bin", 1000);
    const QString n = QDir::toNativeSeparators(d1 + "/lock.bin");
    HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(n.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    CHECK(mediamove::renameNoCopy(d1 + "/lock.bin", d2 + "/lock.bin") == RenameResult::Failed);
    CHECK(QFile::exists(d1 + "/lock.bin") && !QFile::exists(d2 + "/lock.bin"));
    CloseHandle(h);

    // 唯讀檔與唯讀資料夾：清掉屬性後刪得掉；沒有唯讀屬性的回 false
    writeFile(d1 + "/ro.txt", 10);
    QDir().mkpath(d1 + "/rod");
    for (const QString& p : {d1 + "/ro.txt", d1 + "/rod"}) {
        const QString w = QDir::toNativeSeparators(p);
        SetFileAttributesW(reinterpret_cast<LPCWSTR>(w.utf16()), GetFileAttributesW(reinterpret_cast<LPCWSTR>(w.utf16())) | FILE_ATTRIBUTE_READONLY);
    }
    CHECK(!QFile::remove(d1 + "/ro.txt"));
    CHECK(!QDir(d1).rmdir("rod"));
    CHECK(mediamove::clearReadOnly(d1 + "/ro.txt"));
    CHECK(mediamove::clearReadOnly(d1 + "/rod"));
    CHECK(!mediamove::clearReadOnly(d1 + "/ro.txt"));  // 已經清過
    // 清掉後還是刪不掉時要能加回去：restoreReadOnly 之後又刪不掉，屬性確實回來了
    mediamove::restoreReadOnly(d1 + "/ro.txt");
    mediamove::restoreReadOnly(d1 + "/rod");
    CHECK(!QFile::remove(d1 + "/ro.txt"));
    CHECK(!QDir(d1).rmdir("rod"));
    CHECK(mediamove::clearReadOnly(d1 + "/ro.txt"));
    CHECK(mediamove::clearReadOnly(d1 + "/rod"));
    CHECK(QFile::remove(d1 + "/ro.txt"));
    CHECK(QDir(d1).rmdir("rod"));
#else
    CHECK(!mediamove::clearReadOnly(d2 + "/g.bin"));
#endif
}

static void testCrossVolume(const QString& a, const QString& b)
{
    const QString big = a + "/big.bin";
    writeFile(big, 256ll << 20);
    // 跨磁碟區：馬上回 CrossVolume，不自己複製（QFile::rename 會在這裡整個複製完才返回）
    QElapsedTimer t;
    t.start();
    const RenameResult r = mediamove::renameNoCopy(big, b + "/big.bin");
    const qint64 ms = t.elapsed();
    printf("  cross-volume renameNoCopy: %lld ms\n", static_cast<long long>(ms));
    CHECK(r == RenameResult::CrossVolume);
    CHECK(QFile::exists(big) && QFileInfo(big).size() == (256ll << 20));
    CHECK(!QFile::exists(b + "/big.bin"));

    QDir().mkpath(a + "/dir/x");
    CHECK(mediamove::renameNoCopy(a + "/dir", b + "/dir") == RenameResult::CrossVolume);
    CHECK(QFileInfo(a + "/dir/x").isDir() && !QFileInfo::exists(b + "/dir"));

    // 對照：QFile::rename 跨磁碟區時自己複製（以前的寫法，取消與進度都管不到這段）
    CHECK(QFile::rename(big, b + "/big.bin"));
    CHECK(!QFile::exists(big) && QFile::exists(b + "/big.bin"));
}

static bool copyTreeSimple(const QString& src, const QString& dst)
{
    const QFileInfo fi(src);
    if (fi.isDir()) {
        if (!QDir().mkpath(dst)) {
            return false;
        }
        const QFileInfoList kids = QDir(src).entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo& kid : kids) {
            if (!copyTreeSimple(kid.absoluteFilePath(), dst + "/" + kid.fileName())) {
                return false;
            }
        }
        return true;
    }
    return QFile::copy(src, dst);
}

static void testRemoveTreeStatsAndRollback(const QString& a)
{
    const QString root = a + "/rt_stats";
    QDir().mkpath(root);

    // 1. 區分 0 位元組一般檔與空目錄
    {
        const QString zeroFile = root + "/zero.bin";
        writeFile(zeroFile, 0);
        mediamove::RemoveStats stats;
        QString err;
        CHECK(mediamove::removeTree(zeroFile, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.filesRemoved == 1 && stats.dirsRemoved == 0 && stats.otherRemoved == 0 && stats.firstErrorCode == 0);
        CHECK(!QFileInfo::exists(zeroFile));
    }
    {
        const QString emptyDir = root + "/empty_dir";
        QDir().mkpath(emptyDir);
        mediamove::RemoveStats stats;
        QString err;
        CHECK(mediamove::removeTree(emptyDir, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.filesRemoved == 0 && stats.dirsRemoved == 1 && stats.otherRemoved == 0 && stats.firstErrorCode == 0);
        CHECK(!QFileInfo::exists(emptyDir));
    }
    {
        const QString nested = root + "/nested";
        QDir().mkpath(nested + "/empty");
        QDir().mkpath(nested + "/sub");
        writeFile(nested + "/a.bin", 16);
        writeFile(nested + "/sub/zero.bin", 0);
        mediamove::RemoveStats stats;
        QString err;
        CHECK(mediamove::removeTree(nested, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.filesRemoved == 2 && stats.dirsRemoved == 3 && stats.otherRemoved == 0 && stats.firstErrorCode == 0);
        CHECK(!QFileInfo::exists(nested));
    }
    // T50a：項目在列舉後消失（這裡直接對已不存在的路徑呼叫）：不算刪除，但要記進「不確定」，
    // 政策才不會在刪除數全 0 時把它當成來源原封不動而刪掉目的複本。
    {
        const QString gone = root + "/disappeared";
        mediamove::RemoveStats stats;
        QString err;
        CHECK(mediamove::removeTree(gone, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.filesRemoved == 0 && stats.dirsRemoved == 0 && stats.otherRemoved == 0);
        CHECK(stats.uncertain == 1);
        CHECK(mediamove::decideAfterFailedDelete(
                  mediamove::DeleteProgress{true, true, stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved, stats.uncertain})
              == mediamove::FailedDeleteAction::KeepCopy);
    }

#ifndef Q_OS_WIN
    if (::geteuid() == 0) {
        printf("  (running as root: POSIX permission-based rollback checks skipped)\n");
        return;
    }
#endif

    // 2. 模擬資料夾跨磁碟區移動：複製後第一個檔被鎖住 → files=0, dirs=0 → DropCopy，刪目的、留來源
    {
        const QString src = root + "/locked_first_src";
        const QString dst = root + "/locked_first_dst";
        QDir().mkpath(src);
        writeFile(src + "/a.bin", 32);
        CHECK(copyTreeSimple(src, dst));

#ifdef Q_OS_WIN
        const QString lockedNative = QDir::toNativeSeparators(src + "/a.bin");
        HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(lockedNative.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
#else
        const QByteArray srcNative = QFile::encodeName(src);
        CHECK(::chmod(srcNative.constData(), 0555) == 0);
#endif
        mediamove::RemoveStats stats;
        QString err;
        const bool ok = mediamove::removeTree(src, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats);
        CHECK(!ok);
        CHECK(stats.filesRemoved == 0 && stats.dirsRemoved == 0 && stats.otherRemoved == 0);
        CHECK(stats.firstErrorCode != 0);
        const auto action = mediamove::decideAfterFailedDelete(
            mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved});
        CHECK(action == mediamove::FailedDeleteAction::DropCopy);
        if (action == mediamove::FailedDeleteAction::DropCopy) {
            QString cleanErr;
            CHECK(mediamove::removeTree(dst, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &cleanErr, nullptr));
        }
        CHECK(!QFileInfo::exists(dst));
        CHECK(QFileInfo::exists(src + "/a.bin"));
#ifdef Q_OS_WIN
        CloseHandle(h);
#else
        ::chmod(srcNative.constData(), 0755);
#endif
    }

    // 3. 模擬資料夾刪掉 1 個 0 位元組檔後失敗 → files=1 → KeepCopy，保留目的
    {
        const QString src = root + "/partial_file_src";
        const QString dst = root + "/partial_file_dst";
#ifdef Q_OS_WIN
        QDir().mkpath(src);
        writeFile(src + "/a_locked.bin", 32);
        writeFile(src + "/z_zero.bin", 0);
        CHECK(copyTreeSimple(src, dst));
        const QString lockedNative = QDir::toNativeSeparators(src + "/a_locked.bin");
        HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(lockedNative.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
#else
        QDir().mkpath(src + "/sub");
        writeFile(src + "/sub/zero.bin", 0);
        CHECK(copyTreeSimple(src, dst));
        const QByteArray srcNative = QFile::encodeName(src);
        CHECK(::chmod(srcNative.constData(), 0555) == 0);
#endif
        mediamove::RemoveStats stats;
        QString err;
        const bool ok = mediamove::removeTree(src, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats);
        CHECK(!ok);
        CHECK(stats.firstErrorCode != 0);
#ifdef Q_OS_WIN
        const bool partialRemoved = !QFileInfo::exists(src + "/z_zero.bin");
        if (partialRemoved) {
            CHECK(stats.filesRemoved == 1);
            CHECK(mediamove::decideAfterFailedDelete(
                      mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
                  == mediamove::FailedDeleteAction::KeepCopy);
        } else {
            // 若 NTFS 列舉先碰到鎖住的檔案，結果必須安全落回 DropCopy
            CHECK(stats.filesRemoved == 0 && stats.dirsRemoved == 0);
            CHECK(mediamove::decideAfterFailedDelete(
                      mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
                  == mediamove::FailedDeleteAction::DropCopy);
        }
        CloseHandle(h);
#else
        CHECK(stats.filesRemoved == 1);
        CHECK(mediamove::decideAfterFailedDelete(
                  mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
              == mediamove::FailedDeleteAction::KeepCopy);
        ::chmod(srcNative.constData(), 0755);
#endif
        CHECK(QFileInfo::exists(dst));
    }

    // 4. 整棵只有空目錄：第一個失敗 → DropCopy；已刪 1 個空子目錄後失敗 → KeepCopy
    {
        const QString src = root + "/empty_first_src";
        const QString dst = root + "/empty_first_dst";
        QDir().mkpath(src + "/only_empty");
        CHECK(copyTreeSimple(src, dst));
#ifdef Q_OS_WIN
        const QString lockedDir = QDir::toNativeSeparators(src + "/only_empty");
        HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(lockedDir.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
#else
        const QByteArray srcNative = QFile::encodeName(src);
        CHECK(::chmod(srcNative.constData(), 0555) == 0);
#endif
        mediamove::RemoveStats stats;
        QString err;
        CHECK(!mediamove::removeTree(src, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.filesRemoved == 0 && stats.dirsRemoved == 0 && stats.otherRemoved == 0 && stats.firstErrorCode != 0);
        CHECK(mediamove::decideAfterFailedDelete(
                  mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
              == mediamove::FailedDeleteAction::DropCopy);
#ifdef Q_OS_WIN
        CloseHandle(h);
#else
        ::chmod(srcNative.constData(), 0755);
#endif
    }
    {
        const QString src = root + "/empty_partial_src";
        const QString dst = root + "/empty_partial_dst";
#ifdef Q_OS_WIN
        QDir().mkpath(src + "/a_locked");
        QDir().mkpath(src + "/z_free");
        CHECK(copyTreeSimple(src, dst));
        const QString lockedDir = QDir::toNativeSeparators(src + "/a_locked");
        HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(lockedDir.utf16()), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
#else
        QDir().mkpath(src + "/sub/leaf");
        CHECK(copyTreeSimple(src, dst));
        const QByteArray srcNative = QFile::encodeName(src);
        CHECK(::chmod(srcNative.constData(), 0555) == 0);
#endif
        mediamove::RemoveStats stats;
        QString err;
        CHECK(!mediamove::removeTree(src, nullptr, nullptr, 0, mediamove::RemoveProgressFn(), &err, &stats));
        CHECK(stats.firstErrorCode != 0);
#ifdef Q_OS_WIN
        if (!QFileInfo::exists(src + "/z_free")) {
            CHECK(stats.dirsRemoved == 1 && stats.filesRemoved == 0);
            CHECK(mediamove::decideAfterFailedDelete(
                      mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
                  == mediamove::FailedDeleteAction::KeepCopy);
        } else {
            CHECK(stats.dirsRemoved == 0 && stats.filesRemoved == 0);
            CHECK(mediamove::decideAfterFailedDelete(
                      mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
                  == mediamove::FailedDeleteAction::DropCopy);
        }
        CloseHandle(h);
#else
        CHECK(stats.dirsRemoved == 1 && stats.filesRemoved == 0);
        CHECK(mediamove::decideAfterFailedDelete(
                  mediamove::DeleteProgress{true, QFileInfo::exists(src), stats.filesRemoved, stats.dirsRemoved, stats.otherRemoved})
              == mediamove::FailedDeleteAction::KeepCopy);
        ::chmod(srcNative.constData(), 0755);
#endif
    }
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        printf("usage: test_media_move_fs <temp dir> [temp dir on another volume]\n");
        return 2;
    }
    const QString stamp = QString::number(QCoreApplication::applicationPid());
    const QString a = QDir::fromNativeSeparators(QString::fromLocal8Bit(argv[1])) + "/viple_media_move_" + stamp;
    const QString b = argc > 2 ? QDir::fromNativeSeparators(QString::fromLocal8Bit(argv[2])) + "/viple_media_move_" + stamp : QString();
    QDir().mkpath(a);
    testSameVolume(a);
    testRemoveTreeStatsAndRollback(a);
    if (!b.isEmpty()) {
        QDir().mkpath(b);
        testCrossVolume(a, b);
        QDir(b).removeRecursively();
    } else {
        printf("  (no second volume given: cross-volume checks skipped)\n");
    }
    QDir(a).removeRecursively();
    printf("media_move_fs: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
