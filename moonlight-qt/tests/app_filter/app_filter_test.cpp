// app 選單過濾器的共用判斷（app/backend/appfilter.h）：正規化、文字比對、分頁判斷、出現哪些分頁。
// 資料讀 docs/specs/app_filter_cases.tsv（三個平台共用，現在時間固定 1800000000），建置方式見 build.sh。
#include "backend/appfilter.h"

#include <QFile>
#include <QTextStream>
#include <cstdio>
#include <cstdlib>

static int failures = 0;
static int cases = 0;

static void check(bool ok, const QString& what)
{
    if (!ok) {
        failures++;
    }
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", qPrintable(what));
}

// TSV 裡的 <e> 是空字串
static QString field(const QStringList& cols, int index)
{
    if (index >= cols.size()) {
        return QString();
    }
    const QString value = cols.at(index);
    return value == QLatin1String("<e>") ? QString() : value;
}

static AppFilter::Item itemFrom(const QString& isVr, const QString& vrKind, const QString& source,
                                  const QString& secsAgo, const QString& playtime, qint64 nowSecs)
{
    AppFilter::Item item;
    item.kind = AppFilter::effectiveKind(isVr == QLatin1String("1"), vrKind);
    item.source = source;
    item.lastPlayed = secsAgo == QLatin1String("-") ? 0 : nowSecs - secsAgo.toLongLong();
    item.playtimeMinutes = playtime.toLongLong();
    return item;
}

int main(int argc, char** argv)
{
    constexpr qint64 kNowSecs = 1800000000;
    const QString path = argc > 1 ? QString::fromUtf8(argv[1])
                                  : QStringLiteral("docs/specs/app_filter_cases.tsv");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        std::printf("FAIL cannot open %s\n", qPrintable(path));
        return 1;
    }
    QTextStream stream(&file);
    stream.setEncoding(QStringConverter::Utf8);

    while (!stream.atEnd()) {
        const QString line = stream.readLine();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const QStringList cols = line.split(QLatin1Char('\t'));
        const QString kind = cols.at(0);
        if (kind == QLatin1String("norm")) {
            cases++;
            const QString input = field(cols, 1);
            const QString expected = field(cols, 2);
            const QString got = AppFilter::normalize(input);
            check(got == expected, QStringLiteral("norm [%1] -> [%2] (expected [%3])").arg(input, got, expected));
        }
        else if (kind == QLatin1String("match")) {
            cases++;
            const QString query = field(cols, 1);
            const QString name = field(cols, 2);
            const bool expected = field(cols, 3) == QLatin1String("1");
            const bool got = AppFilter::matches(name, query);
            check(got == expected, QStringLiteral("match query=[%1] name=[%2] -> %3 (expected %4)")
                                       .arg(query, name, got ? QStringLiteral("1") : QStringLiteral("0"),
                                            expected ? QStringLiteral("1") : QStringLiteral("0")));
        }
        else if (kind == QLatin1String("tab")) {
            cases++;
            const QString tab = field(cols, 1);
            const AppFilter::Item item = itemFrom(field(cols, 2), field(cols, 3), field(cols, 4),
                                                  field(cols, 5), field(cols, 6), kNowSecs);
            const bool expected = field(cols, 7) == QLatin1String("1");
            const bool got = AppFilter::matchesTab(tab, item, kNowSecs);
            check(got == expected, QStringLiteral("tab %1 isVr=%2 vrKind=%3 source=%4 ago=%5 playtime=%6 -> %7 (expected %8)")
                                       .arg(tab, field(cols, 2), field(cols, 3), field(cols, 4), field(cols, 5), field(cols, 6),
                                            got ? QStringLiteral("1") : QStringLiteral("0"),
                                            expected ? QStringLiteral("1") : QStringLiteral("0")));
        }
        else if (kind == QLatin1String("tabs")) {
            cases++;
            const bool vrAvailable = field(cols, 1) == QLatin1String("1");
            QVector<AppFilter::Item> items;
            const QStringList parts = field(cols, 2).split(QLatin1Char(';'));
            for (const QString& part : parts) {
                if (part.isEmpty()) {
                    continue;
                }
                const QStringList f = part.split(QLatin1Char(','));
                items.append(itemFrom(field(f, 0), field(f, 1), field(f, 2), field(f, 3), field(f, 4), kNowSecs));
            }
            const QStringList expected = field(cols, 3).split(QLatin1Char(','));
            const QStringList got = AppFilter::visibleTabs(items, vrAvailable, kNowSecs);
            check(got == expected, QStringLiteral("tabs vr=%1 items=%2 -> [%3] (expected [%4])")
                                       .arg(field(cols, 1), field(cols, 2), got.join(QLatin1Char(',')),
                                            expected.join(QLatin1Char(','))));
        }
        // 欄位說明那幾行（norm、match、tab、tabs 開頭的表頭）不算測試資料
    }

    check(cases == 68, QStringLiteral("case count is 68 (got %1)").arg(cases));
    std::printf("%s (%d failures, %d cases)\n", failures == 0 ? "PASS" : "FAIL", failures, cases);
    return failures == 0 ? 0 : 1;
}
