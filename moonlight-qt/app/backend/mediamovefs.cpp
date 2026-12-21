// VipleStream §MEDIA-XVOL — 見 mediamovefs.h。

#include "mediamovefs.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(Q_OS_LINUX)
#include <sys/syscall.h>
#endif
#endif

namespace mediamove {

namespace {

#ifdef Q_OS_WIN
// 加上 \\?\ 前綴：路徑超過 MAX_PATH 時 MoveFileExW 才不會失敗（呼叫端給的是已經正規化的絕對路徑，沒有 . 與 ..）
std::wstring longPath(const QString& path)
{
    QString p = QDir::toNativeSeparators(QDir::cleanPath(path));
    if (p.startsWith(QLatin1String("\\\\?\\"))) {
        // 已經有前綴
    } else if (p.startsWith(QLatin1String("\\\\"))) {
        p = QStringLiteral("\\\\?\\UNC\\") + p.mid(2);
    } else if (p.size() >= 3 && p.at(1) == QLatin1Char(':') && p.at(2) == QLatin1Char('\\')) {
        p = QStringLiteral("\\\\?\\") + p;
    }
    return p.toStdWString();
}
#endif

}  // namespace

RenameResult renameNoCopy(const QString& from, const QString& to)
{
#ifdef Q_OS_WIN
    const std::wstring f = longPath(from);
    const std::wstring t = longPath(to);
    if (MoveFileExW(f.c_str(), t.c_str(), 0)) {
        return RenameResult::Done;
    }
    return fromWinError(GetLastError());
#else
    const QByteArray f = QFile::encodeName(from);
    const QByteArray t = QFile::encodeName(to);
// Android 也定義 Q_OS_LINUX，但 API 30 以前 app 的 seccomp 白名單不一定放行 renameat2（被擋會直接 SIGSYS），
// Android 一律走下面的退路（Qt 自己也只在 libc 有 renameat2 時才用）。
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && defined(SYS_renameat2)
    long r;
    do {
        r = ::syscall(SYS_renameat2, AT_FDCWD, f.constData(), AT_FDCWD, t.constData(), 1u /* RENAME_NOREPLACE */);
    } while (r != 0 && errno == EINTR);
    if (r == 0) {
        return RenameResult::Done;
    }
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) {
        return fromErrno(errno);
    }
    // 檔案系統不支援 RENAME_NOREPLACE：退回下面（同 host 端 media_share.cpp 的做法，留有極小的競爭窗口）
#endif
    struct stat st {};
    if (::lstat(t.constData(), &st) == 0) {
        return RenameResult::Exists;
    }
    if (errno != ENOENT) {
        return RenameResult::Failed;
    }
    if (::rename(f.constData(), t.constData()) != 0) {
        return fromErrno(errno);
    }
    return RenameResult::Done;
#endif
}

bool clearReadOnly(const QString& path)
{
#ifdef Q_OS_WIN
    const std::wstring p = longPath(path);
    const DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !retryWithoutReadOnly(true, (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0, (a & FILE_ATTRIBUTE_READONLY) != 0)) {
        return false;
    }
    return SetFileAttributesW(p.c_str(), a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY)) != 0;
#else
    Q_UNUSED(path);
    return false;
#endif
}

void restoreReadOnly(const QString& path)
{
#ifdef Q_OS_WIN
    const std::wstring p = longPath(path);
    const DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || (a & FILE_ATTRIBUTE_READONLY) != 0) {
        return;
    }
    SetFileAttributesW(p.c_str(), a | FILE_ATTRIBUTE_READONLY);
#else
    Q_UNUSED(path);
#endif
}

bool removeFileEntry(const QString& path, unsigned long* errorCode)
{
    if (errorCode != nullptr) {
        *errorCode = 0;
    }
#ifdef Q_OS_WIN
    const std::wstring p = longPath(path);
    if (DeleteFileW(p.c_str())) {
        return true;
    }
    if (errorCode != nullptr) {
        *errorCode = GetLastError();
    }
    return false;
#else
    const QByteArray p = QFile::encodeName(path);
    if (::unlink(p.constData()) == 0) {
        return true;
    }
    if (errorCode != nullptr) {
        *errorCode = static_cast<unsigned long>(errno);
    }
    return false;
#endif
}

bool removeDirEntry(const QString& path, unsigned long* errorCode)
{
    if (errorCode != nullptr) {
        *errorCode = 0;
    }
#ifdef Q_OS_WIN
    const std::wstring p = longPath(path);
    if (RemoveDirectoryW(p.c_str())) {
        return true;
    }
    if (errorCode != nullptr) {
        *errorCode = GetLastError();
    }
    return false;
#else
    const QByteArray p = QFile::encodeName(path);
    if (::rmdir(p.constData()) == 0) {
        return true;
    }
    if (errorCode != nullptr) {
        *errorCode = static_cast<unsigned long>(errno);
    }
    return false;
#endif
}

namespace {

constexpr int kRemoveMaxDepth = 128;

bool isLinkLikeEntry(const QFileInfo& fi)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
    return fi.isSymLink() || fi.isJunction();
#else
    return fi.isSymLink();
#endif
}

bool isPlainShortcutEntry(const QFileInfo& fi)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
    return fi.isShortcut() && !fi.isSymbolicLink() && !fi.isJunction();
#else
    Q_UNUSED(fi);
    return false;
#endif
}

void recordFirstFailure(RemoveStats* stats, unsigned long code, const QString& rel)
{
    if (stats == nullptr) {
        return;
    }
    if (stats->firstErrorCode == 0 && code != 0) {
        stats->firstErrorCode = code;
    }
    if (stats->firstFailedRel.isEmpty() && !rel.isEmpty()) {
        stats->firstFailedRel = rel;
    }
}

bool removeTreeImpl(const QString& path, const QString& rel, std::atomic<bool>* cancel, qint64* done, qint64 total,
                    const RemoveProgressFn& progress, QString* error, RemoveStats* stats, int depth)
{
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
        if (error != nullptr) {
            *error = QStringLiteral("cancelled");
        }
        return false;
    }
    if (depth > kRemoveMaxDepth) {
        recordFirstFailure(stats, 0, rel);
        if (error != nullptr) {
            *error = QStringLiteral("failed: folder is too deep");
        }
        return false;
    }
    const QFileInfo fi(path);
    // §REVIEW-1215 SV-R047：isSymLink() 換成 isLinkLikeEntry()，junction 才真的只移掉連結
    const bool link = isLinkLikeEntry(fi);
    if (!fi.exists() && !link) {
        // 列舉之後才消失：來源被別人動過，不是我們刪掉的，也不能當成沒發生（T50a）
        if (stats != nullptr) {
            stats->uncertain++;
        }
        return true;
    }
    const bool shortcut = link && isPlainShortcutEntry(fi);
    // 連結（含 Windows junction）只移掉連結，不能 rmdir 進目標。
    if (link || !fi.isDir()) {
        unsigned long osErr = 0;
        bool ok = removeFileEntry(path, &osErr);
        if (!ok && link) {
            unsigned long dirErr = 0;
            ok = removeDirEntry(path, &dirErr);
            if (!ok && dirErr != 0) {
                osErr = dirErr;
            }
        }
        // §MEDIA-XVOL：Windows 的唯讀檔刪不掉，清掉唯讀屬性再刪一次（.lnk 捷徑也算；真正的連結 clearReadOnly 自己會略過）
        if (!ok && clearReadOnly(path)) {
            unsigned long retryErr = 0;
            ok = removeFileEntry(path, &retryErr);
            if (!ok) {
                osErr = retryErr != 0 ? retryErr : osErr;
                // 先保留失敗那次的錯誤碼，再還原屬性，避免 restoreReadOnly 蓋掉 GetLastError()
                restoreReadOnly(path);
            }
        }
        if (!ok) {
            recordFirstFailure(stats, osErr, rel);
            if (error != nullptr) {
                *error = QStringLiteral("failed: remove error");
            }
            return false;
        }
        if (stats != nullptr) {
            if (!link || shortcut) {
                stats->filesRemoved++;
            } else {
                stats->otherRemoved++;
            }
        }
        if (done != nullptr) {
            *done += 1;
            if (progress) {
                progress(*done, total, false);
            }
        }
        return true;
    }
    const QFileInfoList kids = QDir(path).entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    for (const QFileInfo& kid : kids) {
        const QString childRel = rel.isEmpty() ? kid.fileName() : rel + QLatin1Char('/') + kid.fileName();
        if (!removeTreeImpl(kid.absoluteFilePath(), childRel, cancel, done, total, progress, error, stats, depth + 1)) {
            return false;
        }
    }
    unsigned long dirErr = 0;
    bool dirGone = removeDirEntry(path, &dirErr);
    // §MEDIA-XVOL：Windows 的唯讀資料夾也一樣
    if (!dirGone && clearReadOnly(path)) {
        unsigned long retryErr = 0;
        dirGone = removeDirEntry(path, &retryErr);
        if (!dirGone) {
            dirErr = retryErr != 0 ? retryErr : dirErr;
            restoreReadOnly(path);
        }
    }
    if (!dirGone) {
        recordFirstFailure(stats, dirErr, rel);
        if (error != nullptr) {
            *error = QStringLiteral("failed: remove error");
        }
        return false;
    }
    if (stats != nullptr) {
        stats->dirsRemoved++;
    }
    if (done != nullptr) {
        *done += 1;
        if (progress) {
            progress(*done, total, false);
        }
    }
    return true;
}

}  // namespace

bool removeTree(const QString& path, std::atomic<bool>* cancel, qint64* done, qint64 total,
                const RemoveProgressFn& progress, QString* error, RemoveStats* stats)
{
    if (stats != nullptr) {
        *stats = RemoveStats{};
    }
    return removeTreeImpl(path, QString(), cancel, done, total, progress, error, stats, 0);
}

}  // namespace mediamove
