#include "nvapp.h"

#define SER_APPNAME "name"
#define SER_APPID "id"
#define SER_APPHDR "hdr"
#define SER_APPCOLLECTOR "appcollector"
#define SER_HIDDEN "hidden"
#define SER_DIRECTLAUNCH "directlaunch"
// VipleStream H Phase 2: provenance tags persist across app restarts
// so the first fetch against a manual-only host on startup doesn't
// spuriously mark every app as changed (which would trigger an
// avoidable re-sort + signal storm). Missing on old saved state →
// defaults to empty strings, which is correct ("manual" provenance).
#define SER_APPSOURCE "source"
#define SER_APPSTEAMID "steam_app_id"
#define SER_APPSTEAMOWNERS "steam_owners"
#define SER_APPLASTPLAYED "last_played"
#define SER_APPPLAYTIME "playtime_minutes"
#define SER_APPISVR "is_vr"
// §VR-UNIFY：only／optional／flat。舊存檔沒有這個鍵 → Unset（不要當成 flat）
#define SER_APPVRKIND "vr_kind"
// 各語言名稱（<AliasName>）。舊存檔沒有這個鍵 → 空清單，搜尋照舊只比對名稱
#define SER_APPALIASES "aliases"

NvApp::NvApp(QSettings& settings)
{
    name = settings.value(SER_APPNAME).toString();
    id = settings.value(SER_APPID).toInt();
    hdrSupported = settings.value(SER_APPHDR).toBool();
    isAppCollectorGame = settings.value(SER_APPCOLLECTOR).toBool();
    hidden = settings.value(SER_HIDDEN).toBool();
    directLaunch = settings.value(SER_DIRECTLAUNCH).toBool();
    source = settings.value(SER_APPSOURCE).toString();
    steamAppId = settings.value(SER_APPSTEAMID).toString();
    steamOwners = settings.value(SER_APPSTEAMOWNERS).toString();
    lastPlayed = settings.value(SER_APPLASTPLAYED).toLongLong();
    playtimeMinutes = settings.value(SER_APPPLAYTIME).toLongLong();
    isVr = settings.value(SER_APPISVR).toBool();
    const QString kind = settings.value(SER_APPVRKIND).toString();
    if (kind == QLatin1String("only")) {
        vrKind = Kind::Only;
    } else if (kind == QLatin1String("optional")) {
        vrKind = Kind::Optional;
    } else if (kind == QLatin1String("flat")) {
        vrKind = Kind::Flat;
    } else {
        vrKind = Kind::Unset;
    }
    aliases = settings.value(SER_APPALIASES).toStringList();
}

void NvApp::serialize(QSettings& settings) const
{
    settings.setValue(SER_APPNAME, name);
    settings.setValue(SER_APPID, id);
    settings.setValue(SER_APPHDR, hdrSupported);
    settings.setValue(SER_APPCOLLECTOR, isAppCollectorGame);
    settings.setValue(SER_HIDDEN, hidden);
    settings.setValue(SER_DIRECTLAUNCH, directLaunch);
    settings.setValue(SER_APPSOURCE, source);
    settings.setValue(SER_APPSTEAMID, steamAppId);
    settings.setValue(SER_APPSTEAMOWNERS, steamOwners);
    settings.setValue(SER_APPLASTPLAYED, lastPlayed);
    settings.setValue(SER_APPPLAYTIME, playtimeMinutes);
    settings.setValue(SER_APPISVR, isVr);
    switch (vrKind) {
    case Kind::Only:
        settings.setValue(SER_APPVRKIND, QStringLiteral("only"));
        break;
    case Kind::Optional:
        settings.setValue(SER_APPVRKIND, QStringLiteral("optional"));
        break;
    case Kind::Flat:
        settings.setValue(SER_APPVRKIND, QStringLiteral("flat"));
        break;
    case Kind::Unset:
        settings.remove(SER_APPVRKIND);
        break;
    }
    if (aliases.isEmpty()) {
        settings.remove(SER_APPALIASES);
    } else {
        settings.setValue(SER_APPALIASES, aliases);
    }
}
