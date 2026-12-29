#pragma once

#include <QSettings>
#include <QStringList>

class NvApp
{
public:
    NvApp() {}
    explicit NvApp(QSettings& settings);

    bool operator==(const NvApp& other) const
    {
        return id == other.id &&
                name == other.name &&
                hdrSupported == other.hdrSupported &&
                isAppCollectorGame == other.isAppCollectorGame &&
                hidden == other.hidden &&
                directLaunch == other.directLaunch &&
                // VipleStream: include source in equality so that when
                // a server upgrades to emit `<Source>` for the first
                // time, NvComputer::updateAppList detects a diff and
                // actually re-sorts appList. Without this, the list
                // is silently kept in whatever order it was first
                // loaded (typically alphabetical-only, which buries
                // the manual "Desktop" / "Steam Big Picture" pins
                // under a-starting Steam games).
                source == other.source &&
                steamAppId == other.steamAppId &&
                steamOwners == other.steamOwners &&
                lastPlayed == other.lastPlayed &&
                playtimeMinutes == other.playtimeMinutes &&
                isVr == other.isVr &&
                // §VR-UNIFY：server 開始送 <VrKind> 時清單要看得出差異，否則會沿用舊的排序與標記
                vrKind == other.vrKind &&
                // 各語言名稱變了搜尋結果會跟著變，清單更新要看得出差異才會重算
                aliases == other.aliases;
    }

    bool operator!=(const NvApp& other) const
    {
        return !operator==(other);
    }

    bool isInitialized()
    {
        return id != 0 && !name.isEmpty();
    }

    void
    serialize(QSettings& settings) const;

    int id = 0;
    QString name;
    bool hdrSupported = false;
    bool isAppCollectorGame = false;
    bool hidden = false;
    bool directLaunch = false;

    // VipleStream Phase 2 of H (Steam auto-import): server tags apps
    // with their provenance. Empty = manual entry from apps.json (pinned
    // to the top of the app list); "steam" = auto-imported by Sunshine's
    // Steam scanner. Future: "epic" / "xbox" / etc.
    //
    // steamAppId + steamOwners are populated only when source == "steam"
    // — used by the profile-filter dropdown (Phase 3) to hide apps not
    // owned by the currently-selected Steam user.
    QString source;
    QString steamAppId;
    QString steamOwners;  ///< comma-separated SteamID3s
    // VipleStream H Phase 2.2: aggregated playtime stats (max
    // LastPlayed / sum Playtime across all owners on the host).
    // Zero means nobody has launched this app yet. Client uses these
    // for alternative sort modes (Recently-Played / Most-Played).
    qint64  lastPlayed = 0;       ///< unix timestamp
    qint64  playtimeMinutes = 0;  ///< all-time total

    // VipleStream 2.0 §VR-LAUNCHER：server 的 `<IsVr>1`（vr 類 app，或 Steam 的 VR 遊戲）。
    // 舊 client 靠它過濾。§VR-UNIFY 的頭盔清單不再拿它當過濾條件，改看 vrKind。
    bool isVr = false;

    // §VR-UNIFY：server 的 `<VrKind>`。Unset＝這次 XML／舊的存檔沒有這個欄位。
    // 沒有欄位時，IsVr 的 app 在使用端當成 optional（會問一次），其餘 flat。不要在解析當下寫死，
    // 否則舊存檔分不出「server 沒說」和「server 說是平面」。
    enum class Kind {
        Unset = 0,
        Flat,
        Only,
        Optional,
    };
    Kind vrKind = Kind::Unset;

    // 主機送的各語言名稱（<AliasName lang="…">），只供搜尋比對，顯示名仍是 name。
    // 舊主機不送、或舊存檔沒有這個欄位時是空的，搜尋照舊只比對名稱。
    QStringList aliases;

    // 給 QML 的字串：only／optional／flat。Unset 且 isVr → optional，否則 flat。
    QString effectiveVrKind() const
    {
        switch (vrKind) {
        case Kind::Only:
            return QStringLiteral("only");
        case Kind::Optional:
            return QStringLiteral("optional");
        case Kind::Flat:
            return QStringLiteral("flat");
        case Kind::Unset:
            break;
        }
        return isVr ? QStringLiteral("optional") : QStringLiteral("flat");
    }
};

Q_DECLARE_METATYPE(NvApp)
