// §REVIEW-1224 S3-5：收到主機送來的檔之後的處理（app/streaming/transfer/webmark.h）。只動自己開的暫存資料夾。
// 用法：xfer_download_test.cmd [輸出目錄]
#include "streaming/transfer/webmark.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <cstdio>

static int g_Fails = 0;
static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_Fails += ok ? 0 : 1;
}

static bool put(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

static QByteArray get(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
}

static void testWebMark()
{
#ifdef Q_OS_WIN
    QTemporaryDir dir;
    for (const QString& name : {QStringLiteral("setup.exe"), QStringLiteral("報告 (1).docx"), QStringLiteral("no-extension")}) {
        const QString path = QDir(dir.path()).filePath(name);
        check(put(path, "content"), "the test file is written");
        check(!QFile::exists(path + QStringLiteral(":Zone.Identifier")), "no mark before");
        check(WebMark::apply(path), "the mark is written");
        check(get(path + QStringLiteral(":Zone.Identifier")) == "[ZoneTransfer]\r\nZoneId=3\r\n", "Windows reads zone 3 (internet)");
        check(get(path) == "content", "the file itself is unchanged");
    }
    check(QDir(dir.path()).entryList(QDir::Files).size() == 3, "no extra files");
    check(!WebMark::apply(QDir(dir.path()).filePath(QStringLiteral("missing/x.exe"))), "a place that can't hold it only returns false");
#endif
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    testWebMark();
    std::printf("%s\n", g_Fails == 0 ? "xfer_download: PASS" : "xfer_download: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
