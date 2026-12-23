// 「主機比 app 舊」的判斷規則（app/backend/hostoutdated.h）。只依賴 QtCore，建置方式見 build.sh
#include "backend/hostoutdated.h"

#include <cstdio>

static int failures = 0;

static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

// 在線上的 VipleStream 主機，app 是 2.1.196
static bool older(const char* host, const char* client = "2.1.196")
{
    return HostOutdated::isOutdated(true, true, QString::fromUtf8(host), QString::fromUtf8(client));
}

static bool plain(const char* raw, const char* expected)
{
    return HostOutdated::plainVersion(QString::fromUtf8(raw)) == QString::fromUtf8(expected);
}

int main()
{
    // 數字逐段比，不是字串比
    check(older("2.1.9", "2.1.10"), "2.1.9 < 2.1.10");
    check(!older("2.1.10", "2.1.9"), "2.1.10 is not older than 2.1.9");
    check(older("2.0.999"), "2.0.999 < 2.1.196");
    check(older("1.9.300"), "1.9.300 < 2.1.196");
    check(!older("2.1.196"), "same version");
    check(!older("2.1.197"), "newer patch");
    check(!older("3.0.0"), "newer major");

    // 少的段當 0
    check(older("2.1"), "2.1 < 2.1.196");
    check(!older("2.1", "2.1.0"), "2.1 == 2.1.0");
    check(!older("2.1.0.0", "2.1"), "2.1.0.0 == 2.1");
    check(older("2.1.196", "2.1.196.1"), "2.1.196 < 2.1.196.1");

    // 前後空白與開頭的 v
    check(older(" v2.1.9 \n"), "whitespace and a leading v");
    check(!older("V2.1.196"), "leading V, same version");
    check(older("2.1.9", " v2.1.196"), "client version is cleaned up too");

    // 很舊的 server 沒有回報版號
    check(older(""), "no version reported");
    check(older("  "), "blank version");

    // 看不懂的版號不標
    for (const char* bad : {"2", "v", "2.", ".1", "2..1", "2.1.", "2.1.9.0.1", "2.1.9-beta", "2.1.x", "-2.1.9", "2.+1.9", "2. 1.9",
                            "2.-1", "99999999999.1", "<b>2.1.9</b>", "2.1.9\n3", "\xd9\xa2.\xd9\xa1", "latest"}) {
        check(!older(bad), bad);
        check(HostOutdated::displayVersion(QString::fromUtf8(bad)) == QLatin1String("?"), "  shown as ?");
    }
    check(!older("0.0000000000000000000000000000000001"), "overlong version");

    // 自己的版號看不懂：什麼都不標
    check(!older("2.1.9", ""), "no client version");
    check(!older("", "dev"), "bad client version");

    // 主機的狀態與種類
    const QString oldVersion = QStringLiteral("2.1.9");
    const QString client = QStringLiteral("2.1.196");
    check(!HostOutdated::isOutdated(true, false, oldVersion, client), "offline or unknown");
    check(!HostOutdated::isOutdated(true, false, QString(), client), "offline, never reported a version");
    check(!HostOutdated::isOutdated(false, true, oldVersion, client), "not a VipleStream host");
    check(!HostOutdated::isOutdated(false, true, QString(), client), "Sunshine or GFE");

    // 顯示用的版號
    check(plain("2.1.9", "2.1.9") && plain(" v2.1.9 ", "2.1.9") && plain("2.1", "2.1") && plain("2.1.9.4", "2.1.9.4"), "plainVersion keeps valid versions");
    check(plain("", "") && plain("abc", ""), "plainVersion rejects the rest");
    check(HostOutdated::displayVersion(QStringLiteral("v2.1.9")) == QLatin1String("2.1.9"), "displayVersion");
    check(HostOutdated::displayVersion(QString()) == QLatin1String("?"), "displayVersion without a version");

    // 串流中改得了幀率的主機：2.1.27 起。版號沒給或看不懂當作不行
    for (const char* ok : {"2.1.27", " v2.1.27 ", "2.1.27.0", "2.1.28", "2.1.139", "2.1.197", "2.2", "3.0.0"}) {
        check(HostOutdated::canChangeRateMidStream(QString::fromUtf8(ok)), ok);
    }
    for (const char* no : {"", " ", "?", "2", "2.1", "2.1.1", "2.1.14", "2.1.26", "2.1.26.9", "2.0.417", "1.9.300", "2.1.27-beta", "2.1.x"}) {
        check(!HostOutdated::canChangeRateMidStream(QString::fromUtf8(no)), *no ? no : "no version: cannot change the rate");
    }

    std::printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures;
}
