#pragma once

// /applist 回應的解析：NvHTTP::getAppList() 抓完 XML 後呼叫這裡。
// 從 nvhttp.cpp 抽成只要 QtCore 的標頭，測試（tests/app_filter）才不用連結
// 帶 Q_OBJECT 與網路程式的 nvhttp.cpp 也測得到解析（含 <AliasName>）。
// 解析行為與原本在 nvhttp.cpp 裡的逐字相同，只多了 <AliasName> 一個元素的分支。

#include "nvapp.h"

#include <QDebug>
#include <QString>
#include <QXmlStreamReader>

#include <stdexcept>

namespace AppListParse {

// 抓清單時帶的查詢字：locnames=1 請主機多送各語言名稱（只供搜尋），
// 和 vr=1 併存；舊主機不認得這個參數時照舊回應。
inline QString appListQuery(bool vr)
{
    return vr ? QStringLiteral("vr=1&locnames=1") : QStringLiteral("locnames=1");
}

// 一款最多收幾筆別名（與主機輸出的上限一致；清單來自網路，超過就略過）
inline constexpr int kMaxAliasesPerApp = 32;

inline QVector<NvApp> parse(const QString& appxml)
{
    QXmlStreamReader xmlReader(appxml);
    QVector<NvApp> apps;
    while (!xmlReader.atEnd()) {
        while (xmlReader.readNextStartElement()) {
            auto name = xmlReader.name();
            if (name == QString("App")) {
                // We must have a valid app before advancing to the next one
                if (!apps.isEmpty() && !apps.last().isInitialized()) {
                    qWarning() << "Invalid applist XML";
                    throw std::runtime_error("Invalid applist XML");
                }
                apps.append(NvApp());
            }
            else if (name == QString("AppTitle") && !apps.isEmpty()) {
                apps.last().name = xmlReader.readElementText();
            }
            else if (name == QString("ID") && !apps.isEmpty()) {
                apps.last().id = xmlReader.readElementText().toInt();
            }
            else if (name == QString("IsHdrSupported") && !apps.isEmpty()) {
                apps.last().hdrSupported = xmlReader.readElementText() == "1";
            }
            else if (name == QString("IsAppCollectorGame") && !apps.isEmpty()) {
                apps.last().isAppCollectorGame = xmlReader.readElementText() == "1";
            }
            // VipleStream H Phase 2: provenance + Steam metadata tags
            // emitted by our Sunshine fork. Upstream GFE never sends
            // these so the else-if chain naturally ignores them on
            // non-VipleStream hosts; older Moonlight builds will also
            // ignore these tags silently (unknown XML elements fall
            // through the while loop).
            else if (name == QString("Source") && !apps.isEmpty()) {
                apps.last().source = xmlReader.readElementText();
            }
            else if (name == QString("SteamAppId") && !apps.isEmpty()) {
                apps.last().steamAppId = xmlReader.readElementText();
            }
            else if (name == QString("SteamOwners") && !apps.isEmpty()) {
                apps.last().steamOwners = xmlReader.readElementText();
            }
            else if (name == QString("LastPlayed") && !apps.isEmpty()) {
                apps.last().lastPlayed = xmlReader.readElementText().toLongLong();
            }
            else if (name == QString("Playtime") && !apps.isEmpty()) {
                apps.last().playtimeMinutes = xmlReader.readElementText().toLongLong();
            }
            // VipleStream 2.0 §VR-LAUNCHER：VR app 標記（vr 類 app 與 Steam VR 遊戲）
            else if (name == QString("IsVr") && !apps.isEmpty()) {
                apps.last().isVr = xmlReader.readElementText() == "1";
            }
            // §VR-UNIFY：<VrKind>only|optional。沒有這個元素就留 Unset（舊 server：IsVr 在使用端當成 optional）。
            // 認不得的值也留 Unset，並把文字讀掉，避免後面的標籤被這個元素吃掉。
            else if (name == QString("VrKind") && !apps.isEmpty()) {
                const QString kind = xmlReader.readElementText();
                if (kind == QLatin1String("only")) {
                    apps.last().vrKind = NvApp::Kind::Only;
                } else if (kind == QLatin1String("optional")) {
                    apps.last().vrKind = NvApp::Kind::Optional;
                }
            }
            // 各語言名稱：<AliasName lang="tchinese">…</AliasName>，只供搜尋（規則見 docs/specs/app_filter.md）。
            // lang 不影響搜尋所以不存；空文字略過，每款最多 32 筆。
            else if (name == QString("AliasName") && !apps.isEmpty()) {
                const QString alias = xmlReader.readElementText();
                if (!alias.isEmpty() && apps.last().aliases.size() < kMaxAliasesPerApp) {
                    apps.last().aliases.append(alias);
                }
            }
        }
    }

    // §REVIEW-1223 U1（上游 06b52b96）：最後一個 app 不完整、或格式中途就壞掉時整份不採用，留著原本的清單。
    // 只看 NotWellFormedError：Qt 6.4 讀到正常文件的結尾也會回 PrematureEndOfDocumentError（上游 14fddddf）
    if (xmlReader.error() == QXmlStreamReader::NotWellFormedError ||
            (!apps.isEmpty() && !apps.last().isInitialized())) {
        qWarning() << "Invalid applist XML";
        throw std::runtime_error("Invalid applist XML");
    }

    return apps;
}

} // namespace AppListParse
