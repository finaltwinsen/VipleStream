#pragma once

// app 選單過濾器的共用判斷規則：正規化、文字比對、分頁判斷、哪些分頁要出現。
// 規則全文見 docs/specs/app_filter.md，測試資料見同目錄的 app_filter_cases.tsv（三個平台共用）。
// 只依賴 QString，不碰 QObject，主機端的 /applist 不變。

#include "appfilter_t2s.h"

#include <QString>
#include <QStringList>
#include <QVector>

namespace AppFilter {

// 最近玩過的分頁最多接受幾秒前的遊玩紀錄（30 天，含邊界）
inline constexpr qint64 kRecentWindowSecs = 2592000;

// 分頁的鍵（介面上的文字由各平台用上面規則的對照表翻譯）
inline const QStringList& allTabKeys()
{
    static const QStringList keys = {QStringLiteral("all"), QStringLiteral("vr"), QStringLiteral("flat"),
                                     QStringLiteral("recent"), QStringLiteral("new")};
    return keys;
}

inline bool isRememberedTab(const QString& tab)
{
    return tab == QLatin1String("all") || tab == QLatin1String("vr") || tab == QLatin1String("flat");
}

// 記住的分頁不在這次要出現的分頁裡時用 all，不改存檔
inline QString rememberedTabOrAll(const QString& stored, const QStringList& presentTabs)
{
    if (isRememberedTab(stored) && presentTabs.contains(stored)) {
        return stored;
    }
    return QStringLiteral("all");
}

// 沒有 VrKind（空字串、或舊主機沒有這個欄位）時用 IsVr 推：是 VR 遊戲就當成 optional
inline QString effectiveKind(bool isVr, const QString& vrKind)
{
    if (vrKind == QLatin1String("only") || vrKind == QLatin1String("optional") ||
        vrKind == QLatin1String("flat")) {
        return vrKind;
    }
    return isVr ? QStringLiteral("optional") : QStringLiteral("flat");
}

// 一個 app 在過濾判斷時用得到的欄位
struct Item {
    QString kind;              // effectiveKind() 算出來的 only／optional／flat
    QString source;            // 空＝手動加的（桌面也是空的）
    qint64 lastPlayed = 0;     // unix 時間；0＝沒有紀錄
    qint64 playtimeMinutes = 0;
};

inline bool matchesTab(const QString& tab, const Item& item, qint64 nowSecs)
{
    if (tab == QLatin1String("all")) {
        return true;
    }
    if (tab == QLatin1String("vr")) {
        return item.kind == QLatin1String("only") || item.kind == QLatin1String("optional");
    }
    if (tab == QLatin1String("flat")) {
        return item.kind == QLatin1String("flat") || item.kind == QLatin1String("optional");
    }
    if (tab == QLatin1String("recent")) {
        // 比現在還晚的紀錄也算（離現在的差是負的，一樣在範圍內）
        return item.lastPlayed > 0 && item.lastPlayed >= nowSecs - kRecentWindowSecs;
    }
    if (tab == QLatin1String("new")) {
        return !item.source.isEmpty() && item.lastPlayed == 0 && item.playtimeMinutes == 0;
    }
    return false;
}

// 分頁判斷之後，第 1 步要刪掉的字元。要在 NFKD 之前刪，否則 ™ 會先變成 tm 留下來。
inline bool isStrippedBeforeNfkd(QChar c)
{
    const char16_t u = c.unicode();
    return u == 0x0027 || u == 0x2019 || u == 0x2018 || u == 0x0060 || u == 0x00B4 ||
           u == 0x2122 || u == 0x00AE || u == 0x00A9 ||
           (u >= 0x200B && u <= 0x200D) || u == 0xFEFF;
}

inline bool isPunctuationToSpace(QChar c)
{
    const char16_t u = c.unicode();
    // ASCII 標點全部
    if ((u >= 0x21 && u <= 0x2F) || (u >= 0x3A && u <= 0x40) || (u >= 0x5B && u <= 0x60) ||
        (u >= 0x7B && u <= 0x7E)) {
        return true;
    }
    return u == 0x00A1 || u == 0x00B7 || u == 0x00BF ||
           (u >= 0x2010 && u <= 0x2027) || (u >= 0x2030 && u <= 0x205E) ||
           (u >= 0x3001 && u <= 0x3003) || (u >= 0x3008 && u <= 0x3011) ||
           (u >= 0x3014 && u <= 0x301F) || u == 0x30FB;
}

// 名稱與搜尋字套同一套正規化，順序見 app_filter.md。
inline QString normalize(const QString& raw)
{
    // 1. 先刪掉撇號類與零寬字元（在 NFKD 之前）
    QString step1;
    step1.reserve(raw.size());
    for (const QChar c : raw) {
        if (!isStrippedBeforeNfkd(c)) {
            step1.append(c);
        }
    }

    // 2. NFKD
    const QString decomposed = step1.normalized(QString::NormalizationForm_KD);

    // 3. 刪掉組合用的小字（0300～036F），前一步拆出來的重音符號在這裡拿掉
    QString step3;
    step3.reserve(decomposed.size());
    for (const QChar c : decomposed) {
        const char16_t u = c.unicode();
        if (u < 0x0300 || u > 0x036F) {
            step3.append(c);
        }
    }

    // 4. 繁體字換簡體（查詢與欄位同做；對照由 appfilter_t2s.h 產生，見 docs/specs/app_filter.md）
    QString converted;
    converted.reserve(step3.size());
    for (const QChar c : step3) {
        converted.append(AppFilterT2s::convert(c));
    }

    // 5. 轉小寫（不看系統語言），再把字尾的 sigma 統一成普通的 sigma
    QString lowered = converted.toLower();
    lowered.replace(QChar(0x03C2), QChar(0x03C3));

    // 6. 標點換成空白；7. 連續空白收成一個，去掉頭尾
    QString out;
    out.reserve(lowered.size());
    for (const QChar c : lowered) {
        if (isPunctuationToSpace(c) || c.isSpace()) {
            if (!out.isEmpty() && !out.endsWith(QLatin1Char(' '))) {
                out.append(QLatin1Char(' '));
            }
        } else {
            out.append(c);
        }
    }
    if (out.endsWith(QLatin1Char(' '))) {
        out.chop(1);
    }
    return out;
}

// 搜尋字是空的就沒有搜尋字。3 個字（UTF-16 單位）以下的詞在名稱裡找，
// 4 個字以上改在去掉所有空白的名稱裡找，所以 halflife 找得到 Half-Life。
inline bool matchesNormalized(const QString& normalizedName, const QString& normalizedQuery)
{
    if (normalizedQuery.isEmpty()) {
        return true;
    }
    QString nameNoSpaces;
    nameNoSpaces.reserve(normalizedName.size());
    for (const QChar c : normalizedName) {
        if (c != QLatin1Char(' ')) {
            nameNoSpaces.append(c);
        }
    }
    const QStringList words = normalizedQuery.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const QString& word : words) {
        const QString& haystack = word.size() <= 3 ? normalizedName : nameNoSpaces;
        if (!haystack.contains(word)) {
            return false;
        }
    }
    return true;
}

inline bool matches(const QString& name, const QString& query)
{
    return matchesNormalized(normalize(name), normalize(query));
}

// 多欄位比對：查詢字正規化後不空時，每個詞必須在同一個欄位裡全部命中才算（跨欄位不湊）。
// normalizedFields 已各自正規化，順序第一個是主名稱。沒有別名時等同 matchesNormalized。
inline bool matchesNormalizedFields(const QStringList& normalizedFields, const QString& normalizedQuery)
{
    if (normalizedQuery.isEmpty()) {
        return true;
    }
    for (const QString& field : normalizedFields) {
        if (matchesNormalized(field, normalizedQuery)) {
            return true;
        }
    }
    return false;
}

inline QStringList normalizeFields(const QString& name, const QStringList& aliases)
{
    QStringList fields;
    fields.reserve(aliases.size() + 1);
    fields.append(normalize(name));
    for (const QString& alias : aliases) {
        fields.append(normalize(alias));
    }
    return fields;
}

inline bool matchesFields(const QString& name, const QStringList& aliases, const QString& query)
{
    return matchesNormalizedFields(normalizeFields(name, aliases), normalize(query));
}

// 一款 app 的搜尋快取單位：名稱或別名變了才重算正規化（呼叫端比對 name／aliases 後才沿用）。
// 打字時不可對每款遊戲重做正規化，所以快取由 AppModel 持有、跨次輸入保留。
struct CachedSearchFields {
    QString name;
    QStringList aliases;
    QStringList normalizedFields;
};

inline CachedSearchFields makeCachedSearchFields(const QString& name, const QStringList& aliases)
{
    return CachedSearchFields{name, aliases, normalizeFields(name, aliases)};
}

inline int countMatching(const QString& tab, const QVector<Item>& items, qint64 nowSecs)
{
    int count = 0;
    for (const Item& item : items) {
        if (matchesTab(tab, item, nowSecs)) {
            count++;
        }
    }
    return count;
}

// 哪些分頁要出現：all 一定有；其他的要「有東西、而且不是全部」。
// vr、flat 另外要這台裝置能開 VR；recent、new 另外要清單裡至少一個項目有遊玩資料。
// items 是已經套過「隱藏」的項目。「只增不減」的保留由呼叫端把前後結果聯集起來做。
inline QStringList visibleTabs(const QVector<Item>& items, bool vrAvailable, qint64 nowSecs)
{
    QStringList tabs = {QStringLiteral("all")};
    const int total = items.size();
    if (total == 0) {
        return tabs;
    }

    bool hasPlayData = false;
    for (const Item& item : items) {
        if (item.lastPlayed > 0 || item.playtimeMinutes > 0) {
            hasPlayData = true;
            break;
        }
    }

    for (const QString& tab : allTabKeys()) {
        if (tab == QLatin1String("all")) {
            continue;
        }
        const bool needsVrDevice = tab == QLatin1String("vr") || tab == QLatin1String("flat");
        const bool needsPlayData = tab == QLatin1String("recent") || tab == QLatin1String("new");
        if (needsVrDevice && !vrAvailable) {
            continue;
        }
        if (needsPlayData && !hasPlayData) {
            continue;
        }
        const int count = countMatching(tab, items, nowSecs);
        if (count > 0 && count < total) {
            tabs.append(tab);
        }
    }
    return tabs;
}

} // namespace AppFilter
