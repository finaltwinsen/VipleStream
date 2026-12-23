#pragma once

// §HOST-OUTDATED：主機的 VipleStream Server 比這個 app 舊時，主機清單要標記並提醒更新主機。
// 只有判斷規則，依賴 QtCore；單元測試在 tests/host_outdated。Android 那邊是同一套規則的 Java 版。
// 版號的解析與比較沿用 updateassetrules.h，「哪一個比較新」才不會跟更新檢查各說各話。

#include "updateassetrules.h"

namespace HostOutdated {

// 去掉前後空白與開頭的 v；不是「數字.數字[.數字[.數字]]」就回空字串。
// 版號是主機自己報的字串（沒配對的主機也會顯示），提示與 log 只放通過這裡的。
inline QString plainVersion(const QString& raw)
{
    const QString v = UpdateAssetRules::versionFromTag(raw);
    if (v.size() > 32) {
        return QString();
    }
    // parseVersion() 用的 QString::toInt() 還收正負號與空白，先擋掉
    for (const QChar c : v) {
        if (c != QLatin1Char('.') && (c < QLatin1Char('0') || c > QLatin1Char('9'))) {
            return QString();
        }
    }
    QVector<int> parts;
    if (!UpdateAssetRules::parseVersion(v, &parts) || parts.size() > 4) {
        return QString();
    }
    return v;
}

// 提示、對話框與 log 用的版號：沒有或格式不對就是 "?"
inline QString displayVersion(const QString& raw)
{
    const QString v = plainVersion(raw);
    return v.isEmpty() ? QStringLiteral("?") : v;
}

// 離線與狀態未知不算（可能已經更新了）；原版 Sunshine／GFE 永遠不算。
// 是 VipleStream 主機卻沒報版號：那是還不會報版號的舊版。版號看不懂就不標，不要誤報。
inline bool isOutdated(bool isVipleHost, bool online, const QString& hostVersion, const QString& clientVersion)
{
    if (!isVipleHost || !online) {
        return false;
    }
    QVector<int> client;
    if (!UpdateAssetRules::parseVersion(plainVersion(clientVersion), &client)) {
        return false;
    }
    if (hostVersion.trimmed().isEmpty()) {
        return true;
    }
    QVector<int> host;
    return UpdateAssetRules::parseVersion(plainVersion(hostVersion), &host)
        && UpdateAssetRules::compareVersions(host, client) < 0;
}

// 串流中能不能請主機改送別的幀率。2.1.27 之前的主機收到後只改編碼、擷取還是開場的幀率，多出來的都是重複的畫面。
// 補幀的場次一開始只要一半，中途補不了要能改回全幀；改不了的主機就不要開始補。
// 版號沒給或看不懂當作不行：寧可這一場不補幀，也不要卡在一半的幀率。
inline bool canChangeRateMidStream(const QString& hostVersion)
{
    QVector<int> host;
    return UpdateAssetRules::parseVersion(plainVersion(hostVersion), &host)
        && UpdateAssetRules::compareVersions(host, {2, 1, 27}) >= 0;
}

} // namespace HostOutdated
