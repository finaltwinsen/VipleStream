// §REVIEW-1213 M10：LogRedactor 的 IPv4 句尾句點（backend/logredactor.cpp 的 matchIpv4）。
// 需要 QtCore；由 run_tests.ps1 跟 logredactor.cpp 一起編。
#include "logredactor.h"

#include <cstdio>

static int g_fail = 0;
static int g_checks = 0;

static void check(bool ok, const char* what, const QString& got)
{
    ++g_checks;
    if (!ok) {
        ++g_fail;
        std::printf("FAIL: %s -> \"%s\"\n", what, got.toUtf8().constData());
    }
}

int main()
{
    const QStringList none;

    QString r = LogRedactor::redact(QStringLiteral("connected to 203.0.113.5."), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address before a sentence-ending period is masked", r);

    r = LogRedactor::redact(QStringLiteral("peer 203.0.113.5. Retrying"), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address followed by period and space is masked", r);

    r = LogRedactor::redact(QStringLiteral("peer 203.0.113.5:47989 ok"), none);
    check(!r.contains(QStringLiteral("203.0.113.5")), "address with port is masked", r);

    r = LogRedactor::redact(QStringLiteral("version 1.2.3.4.5 build"), none);
    check(r.contains(QStringLiteral("1.2.3.4.5")), "five-part version number is left alone", r);

    r = LogRedactor::redact(QStringLiteral("value 203.0.113.5.7 end"), none);
    check(r.contains(QStringLiteral("203.0.113.5.7")), "dotted run with a digit after the period is not an address", r);

    std::printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
