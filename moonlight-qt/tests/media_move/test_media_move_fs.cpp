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
