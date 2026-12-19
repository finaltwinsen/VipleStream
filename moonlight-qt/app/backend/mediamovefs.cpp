// VipleStream §MEDIA-XVOL — 見 mediamovefs.h。

#include "mediamovefs.h"

#include <QDir>
#include <QFile>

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

}  // namespace mediamove
