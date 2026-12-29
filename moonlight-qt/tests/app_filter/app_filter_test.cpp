// app 選單過濾器的共用判斷（app/backend/appfilter.h）：正規化、文字比對、分頁判斷、出現哪些分頁。
// 資料讀 docs/specs/app_filter_cases.tsv（三個平台共用，現在時間固定 1800000000），建置方式見 build.sh。
// 另驗 <AliasName> 解析、清單快取（NvApp 的 QSettings 存取）與繁簡對照沒有跟表脫節。
#include "backend/appfilter.h"
#include "backend/applistparse.h"
#include "backend/nvapp.h"

#include <QFile>
#include <QSettings>
#include <QTemporaryDir>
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

// <AliasName> 解析、查詢參數、每款上限與清單快取（樣本 XML 唯讀字串，不連線）
static void checkParseAndCache()
{
    const QString xml = QStringLiteral(
        "<root status_code=\"200\">"
        "<App><AppTitle>Portal 2</AppTitle><ID>620</ID><IsHdrSupported>0</IsHdrSupported></App>"
        "<App><AppTitle>The Witcher 3: Wild Hunt</AppTitle><ID>292030</ID>"
        "<AliasName lang=\"schinese\">巫师3：狂猎 — 重制版</AliasName>"
        "<AliasName lang=\"tchinese\">巫師3：狂獵 — 重製版</AliasName>"
        "<AliasName lang=\"english\"></AliasName>"
        "</App></root>");
    QVector<NvApp> apps;
    bool threw = false;
    try {
        apps = AppListParse::parse(xml);
    } catch (...) {
        threw = true;
    }
    check(!threw && apps.size() == 2, QStringLiteral("applist parse: two apps, no throw"));
    if (apps.size() == 2) {
        check(apps[0].aliases.isEmpty(), QStringLiteral("applist parse: app without AliasName stays alias-free"));
        check(apps[1].aliases == QStringList({QStringLiteral("巫师3：狂猎 — 重制版"),
                                                QStringLiteral("巫師3：狂獵 — 重製版")}),
              QStringLiteral("applist parse: AliasName texts collected in order, empty skipped (got [%1])")
                  .arg(apps[1].aliases.join(QLatin1Char('|'))));
    }

    check(AppListParse::appListQuery(false) == QLatin1String("locnames=1"),
          QStringLiteral("applist query without vr carries locnames=1"));
    check(AppListParse::appListQuery(true) == QLatin1String("vr=1&locnames=1"),
          QStringLiteral("applist query with vr carries vr=1 and locnames=1 together"));

    QString many = QStringLiteral("<root><App><AppTitle>X</AppTitle><ID>1</ID>");
    for (int i = 0; i < 40; i++) {
        many += QStringLiteral("<AliasName lang=\"english\">a%1</AliasName>").arg(i);
    }
    many += QStringLiteral("</App></root>");
    const QVector<NvApp> capped = AppListParse::parse(many);
    check(capped.size() == 1 && capped[0].aliases.size() == 32 && capped[0].aliases.last() == QLatin1String("a31"),
          QStringLiteral("applist parse: aliases capped at 32 per app"));

    QTemporaryDir dir;
    check(dir.isValid(), QStringLiteral("temp dir for cache test"));
    if (!dir.isValid()) {
        return;
    }
    const QString cachePath = dir.filePath(QStringLiteral("cache.ini"));
    NvApp original;
    original.id = 292030;
    original.name = QStringLiteral("The Witcher 3: Wild Hunt");
    original.aliases = {QStringLiteral("巫师3：狂猎 — 重制版"), QStringLiteral("巫師3：狂獵 — 重製版")};
    {
        QSettings settings(cachePath, QSettings::IniFormat);
        settings.beginGroup(QStringLiteral("app"));
        original.serialize(settings);
        settings.endGroup();
        settings.sync();
    }
    {
        QSettings settings(cachePath, QSettings::IniFormat);
        settings.beginGroup(QStringLiteral("app"));
        const NvApp restored(settings);
        settings.endGroup();
        check(restored.id == original.id && restored.name == original.name && restored.aliases == original.aliases,
              QStringLiteral("cache round-trip keeps aliases (got [%1])").arg(restored.aliases.join(QLatin1Char('|'))));
        check(restored == original, QStringLiteral("cache round-trip keeps NvApp equality including aliases"));
    }
    // 舊快取（沒有 aliases 鍵）讀進來是空別名，搜尋照舊只比對名稱，save 失敗也不影響讀取
    const QString oldPath = dir.filePath(QStringLiteral("old.ini"));
    {
        QSettings settings(oldPath, QSettings::IniFormat);
        settings.beginGroup(QStringLiteral("app"));
        settings.setValue(QStringLiteral("name"), QStringLiteral("Portal 2"));
        settings.setValue(QStringLiteral("id"), 620);
        settings.endGroup();
        settings.sync();
    }
    {
        QSettings settings(oldPath, QSettings::IniFormat);
        settings.beginGroup(QStringLiteral("app"));
        const NvApp restored(settings);
        settings.endGroup();
        check(restored.name == QLatin1String("Portal 2") && restored.aliases.isEmpty(),
              QStringLiteral("old cache without aliases reads as alias-free"));
    }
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

    int normCases = 0;
    int matchCases = 0;
    int matchaCases = 0;
    int tabCases = 0;
    int tabsCases = 0;

    while (!stream.atEnd()) {
        const QString line = stream.readLine();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const QStringList cols = line.split(QLatin1Char('\t'));
        const QString kind = cols.at(0);
        if (kind == QLatin1String("norm")) {
            cases++;
            normCases++;
            const QString input = field(cols, 1);
            const QString expected = field(cols, 2);
            const QString got = AppFilter::normalize(input);
            check(got == expected, QStringLiteral("norm [%1] -> [%2] (expected [%3])").arg(input, got, expected));
        }
        else if (kind == QLatin1String("match")) {
            cases++;
            matchCases++;
            const QString query = field(cols, 1);
            const QString name = field(cols, 2);
            const bool expected = field(cols, 3) == QLatin1String("1");
            const bool got = AppFilter::matches(name, query);
            check(got == expected, QStringLiteral("match query=[%1] name=[%2] -> %3 (expected %4)")
                                       .arg(query, name, got ? QStringLiteral("1") : QStringLiteral("0"),
                                            expected ? QStringLiteral("1") : QStringLiteral("0")));
        }
        else if (kind == QLatin1String("matcha")) {
            cases++;
            matchaCases++;
            const QString query = field(cols, 1);
            const QString name = field(cols, 2);
            const QString aliasField = field(cols, 3);
            const QStringList aliases = aliasField.isEmpty() ? QStringList()
                                                             : aliasField.split(QLatin1Char(';'));
            const bool expected = field(cols, 4) == QLatin1String("1");
            const bool got = AppFilter::matchesFields(name, aliases, query);
            check(got == expected, QStringLiteral("matcha query=[%1] name=[%2] aliases=[%3] -> %4 (expected %5)")
                                       .arg(query, name, aliases.join(QLatin1Char(';')),
                                            got ? QStringLiteral("1") : QStringLiteral("0"),
                                            expected ? QStringLiteral("1") : QStringLiteral("0")));
        }
        else if (kind == QLatin1String("tab")) {
            cases++;
            tabCases++;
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
            tabsCases++;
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

    // 繁簡對照同步：normalize(每個繁體字) 必須等於對照表的簡體字（產生檔沒有跟表脫節）
    {
        QString t2sPath = path;
        t2sPath.replace(QStringLiteral("app_filter_cases.tsv"), QStringLiteral("app_filter_t2s.tsv"));
        QFile t2sFile(t2sPath);
        check(t2sFile.open(QIODevice::ReadOnly | QIODevice::Text),
              QStringLiteral("open t2s table %1").arg(t2sPath));
        if (t2sFile.isOpen()) {
            QTextStream t2sStream(&t2sFile);
            t2sStream.setEncoding(QStringConverter::Utf8);
            int t2sRows = 0;
            int t2sBad = 0;
            while (!t2sStream.atEnd()) {
                const QString line = t2sStream.readLine();
                if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
                    continue;
                }
                const QStringList cols = line.split(QLatin1Char('\t'));
                t2sRows++;
                if (cols.size() != 2 || AppFilter::normalize(cols.at(0)) != cols.at(1)) {
                    t2sBad++;
                    if (t2sBad <= 3) {
                        std::printf("FAIL t2s row [%s]\n", qPrintable(line));
                    }
                }
            }
            check(t2sRows == 1896 && t2sBad == 0,
                  QStringLiteral("t2s table sync: %1 rows, %2 mismatches").arg(t2sRows).arg(t2sBad));
        }
    }

    checkParseAndCache();

    check(cases == 84 && normCases == 18 && matchCases == 17 && matchaCases == 12 && tabCases == 25 && tabsCases == 12,
          QStringLiteral("case count is 84 (norm %1, match %2, matcha %3, tab %4, tabs %5, got %6)")
              .arg(normCases).arg(matchCases).arg(matchaCases).arg(tabCases).arg(tabsCases).arg(cases));
    std::printf("%s (%d failures, %d cases)\n", failures == 0 ? "PASS" : "FAIL", failures, cases);
    return failures == 0 ? 0 : 1;
}
