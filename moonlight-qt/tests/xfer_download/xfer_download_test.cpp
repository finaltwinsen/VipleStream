// §REVIEW-1224 S3-5、S3-9：收主機送來的檔（app/streaming/transfer/webmark.h、downloadlimits.h）。只動自己開的暫存資料夾。
// 用法：xfer_download_test.cmd [輸出目錄]
#include "streaming/transfer/downloadlimits.h"
#include "streaming/transfer/webmark.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <cmath>
#include <cstdio>
#include <cstring>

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

using DownloadLimits::Guard;
static constexpr std::uint64_t MiB = 1024 * 1024;
static constexpr std::int64_t GiB = 1024 * 1024 * 1024;

static bool is(const char* got, const char* want)
{
    return want == nullptr ? got == nullptr : got != nullptr && std::strcmp(got, want) == 0;
}

// 主機宣告 declared、實際送 sent，磁碟一開始有 avail（負的＝查不到）。written＝寫進磁碟的量；回傳中止的原因
static const char* receive(std::uint64_t declared, std::uint64_t sent, std::int64_t avail, std::uint64_t* written = nullptr,
                           std::int64_t otherPerMiB = 0)
{
    Guard g(declared);
    std::uint64_t w = 0;
    const auto space = [&]() { return avail < 0 ? avail : avail - static_cast<std::int64_t>(w + w / MiB * otherPerMiB); };
    const char* why = g.next(0, space);
    int bucket = -1;
    while (why == nullptr && w < sent) {
        const std::uint64_t n = std::min<std::uint64_t>(sent - w, 256 * 1024);
        why = g.next(n, space);
        if (why == nullptr) {
            w += n;
            if (g.bucket() < bucket || g.bucket() > 20) {
                return "bad_bucket";
            }
            bucket = g.bucket();
        }
    }
    if (written != nullptr) {
        *written = w;
    }
    return why != nullptr ? why : g.finish();
}

static void testLimits()
{
    std::uint64_t w = 0;
    check(is(receive(300 * MiB, 300 * MiB, 100 * GiB, &w), nullptr) && w == 300 * MiB, "a normal file is received");
    check(is(receive(300 * MiB, 300 * MiB, -1), nullptr), "free space unknown: not checked");
    check(is(receive(0, 0, 100 * GiB), nullptr), "an empty file is received");
    check(is(receive(300 * MiB, 200 * MiB, 100 * GiB), "size_mismatch"), "a cut-off file fails");
    check(is(receive(1, 500 * MiB, 100 * GiB, &w), "size_mismatch") && w == 0, "more than announced: stopped before it is written");
    check(is(receive(MiB, 500 * MiB, 100 * GiB, &w), "size_mismatch") && w <= MiB, "never writes more than announced");
    check(is(receive(0, 500 * MiB, 100 * GiB, &w), "size_mismatch") && w == 0, "announced as empty: any data is a mismatch");
    check(is(receive(200 * GiB, 200 * GiB, 100 * GiB, &w), "no_space") && w == 0, "does not fit: refused before anything is written");
    check(is(receive(99 * GiB, 0, 100 * GiB), "size_mismatch") && is(receive(99 * GiB + 1, 0, 100 * GiB), "no_space"), "1 GB is kept free");
    check(is(receive(MiB, MiB, GiB), nullptr), "little space left: a small file is still received");
    check(is(receive(600 * MiB, 600 * MiB, GiB), "no_space"), "little space left: at most half of it is used");
    // 收的時候別的程式也在寫：每寫 1 MiB 另外少 3 MiB
    check(is(receive(4 * GiB, 4 * GiB, 10 * GiB, &w, 3 * MiB), "no_space") && w < 3 * GiB, "space is checked again while receiving");

    check(DownloadLimits::declaredSize(12345) == 12345, "size as announced");
    check(DownloadLimits::declaredSize(-5) == 0 && DownloadLimits::declaredSize(std::nan("")) == 0, "bad sizes count as 0");
    check(DownloadLimits::declaredSize(1e30) == (1ull << 53), "huge sizes are capped");
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    testWebMark();
    testLimits();
    std::printf("%s\n", g_Fails == 0 ? "xfer_download: PASS" : "xfer_download: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
