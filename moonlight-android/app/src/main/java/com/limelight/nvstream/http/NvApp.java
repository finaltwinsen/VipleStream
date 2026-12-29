package com.limelight.nvstream.http;

import com.limelight.LimeLog;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

public class NvApp {
    private String appName = "";
    private int appId;
    private boolean initialized;
    private boolean hdrSupported;

    // VipleStream H Phase 2: provenance + Steam metadata fields. These
    // mirror the moonlight-qt NvApp additions so the Android client can
    // do the same sort modes (recent / playtime) and pin manually-defined
    // apps to the top of the list. All optional — apps coming from the
    // upstream Sunshine still parse fine, the new fields just stay empty
    // / zero in that case.
    //
    // source       — origin tag of this app entry. "" means a manually
    //                declared apps.json entry; "steam" means it was
    //                auto-imported by the host's Steam scanner. Sort
    //                logic uses an "empty source first" rule to pin
    //                manual entries to the top regardless of mode.
    // steamAppId   — Steam AppID as decimal string ("1382330"); used
    //                client-side for ownership filtering & deep-linking.
    // steamOwners  — comma-separated list of SteamID3 strings of the
    //                host users who own this title. Reserved for the
    //                Phase-3 "switch profile" UI; today we just round-trip.
    // lastPlayed   — Unix epoch seconds of the most recent play across
    //                all owners on the host. 0 if never played / unknown.
    // playtimeMins — total minutes played across all owners. 0 if
    //                unknown.
    private String source = "";
    private String steamAppId = "";
    private String steamOwners = "";
    private long lastPlayed = 0L;
    private long playtimeMinutes = 0L;

    public NvApp() {}

    public NvApp(String appName) {
        this.appName = appName;
    }

    public NvApp(String appName, int appId, boolean hdrSupported) {
        this.appName = appName;
        this.appId = appId;
        this.hdrSupported = hdrSupported;
        this.initialized = true;
    }

    public void setAppName(String appName) {
        this.appName = appName;
    }

    public void setAppId(String appId) {
        try {
            this.appId = Integer.parseInt(appId);
            this.initialized = true;
        } catch (NumberFormatException e) {
            LimeLog.warning("Malformed app ID: "+appId);
        }
    }

    public void setAppId(int appId) {
        this.appId = appId;
        this.initialized = true;
    }

    public void setHdrSupported(boolean hdrSupported) {
        this.hdrSupported = hdrSupported;
    }

    // §VITURE：host 對 VR 遊戲與 SteamVR Home 送 <IsVr>1</IsVr>，跟 Frame 版一樣只拿它決定能不能用 VR 開。
    // 上游 host 不送這個 tag，維持 false。
    private boolean vr;

    public void setVr(boolean vr) {
        this.vr = vr;
    }

    public boolean isVr() {
        return this.vr;
    }

    // §VR-UNIFY：server 的 <VrKind>only|optional。沒有這個元素就是 UNSET，
    // 不能當下寫死成 flat／optional，否則分不出「舊 server 沒說」和「server 說是平面」。
    public static final String VR_KIND_UNSET = "";
    public static final String VR_KIND_ONLY = "only";
    public static final String VR_KIND_OPTIONAL = "optional";
    public static final String VR_KIND_FLAT = "flat";

    private String vrKind = VR_KIND_UNSET;

    public void setVrKind(String vrKind) {
        if (VR_KIND_ONLY.equals(vrKind) || VR_KIND_OPTIONAL.equals(vrKind) || VR_KIND_FLAT.equals(vrKind)) {
            this.vrKind = vrKind;
        } else {
            // 認不得的值當成沒說，避免未來的值讓舊 client 誤判。
            this.vrKind = VR_KIND_UNSET;
        }
    }

    /**
     * §VR-UNIFY：給啟動決策用的種類。
     * 有 VrKind 就照它；舊 server 沒有欄位時，IsVr＝1 當 optional，其餘 flat
     * （對齊 moonlight-qt NvApp::effectiveVrKind）。
     */
    public String getVrKind() {
        if (VR_KIND_ONLY.equals(vrKind) || VR_KIND_OPTIONAL.equals(vrKind) || VR_KIND_FLAT.equals(vrKind)) {
            return vrKind;
        }
        return vr ? VR_KIND_OPTIONAL : VR_KIND_FLAT;
    }

    // 主機送的各語言名稱（<AliasName lang="…">），只供搜尋比對，顯示名仍是 appName。
    // 舊主機或舊快取沒有時是空的，搜尋照舊只比對名稱。
    public static final int MAX_ALIASES = 32;

    private final List<String> aliases = new ArrayList<>();

    public void addAliasName(String alias) {
        if (alias == null || alias.isEmpty() || aliases.size() >= MAX_ALIASES) {
            return;
        }
        aliases.add(alias);
    }

    public void setAliases(List<String> newAliases) {
        aliases.clear();
        if (newAliases == null) {
            return;
        }
        for (String alias : newAliases) {
            addAliasName(alias);
        }
    }

    public List<String> getAliases() {
        return Collections.unmodifiableList(aliases);
    }

    // VipleStream: setters parse the raw XML text — null/blank is OK,
    // we just preserve the default "" / 0L. Numeric setters use the
    // String overload so XML pull-parser callers don't need to do the
    // Long.parseLong themselves; malformed values fall back to 0
    // (no exception leaks up to derail the whole applist parse).
    public void setSource(String source) {
        this.source = (source == null) ? "" : source;
    }

    public void setSteamAppId(String steamAppId) {
        this.steamAppId = (steamAppId == null) ? "" : steamAppId;
    }

    public void setSteamOwners(String steamOwners) {
        this.steamOwners = (steamOwners == null) ? "" : steamOwners;
    }

    public void setLastPlayed(String lastPlayed) {
        if (lastPlayed == null || lastPlayed.isEmpty()) {
            this.lastPlayed = 0L;
            return;
        }
        try {
            this.lastPlayed = Long.parseLong(lastPlayed.trim());
        } catch (NumberFormatException e) {
            LimeLog.warning("Malformed LastPlayed: " + lastPlayed);
            this.lastPlayed = 0L;
        }
    }

    public void setPlaytimeMinutes(String playtime) {
        if (playtime == null || playtime.isEmpty()) {
            this.playtimeMinutes = 0L;
            return;
        }
        try {
            this.playtimeMinutes = Long.parseLong(playtime.trim());
        } catch (NumberFormatException e) {
            LimeLog.warning("Malformed Playtime: " + playtime);
            this.playtimeMinutes = 0L;
        }
    }

    public String getAppName() {
        return this.appName;
    }

    public int getAppId() {
        return this.appId;
    }

    public boolean isHdrSupported() {
        return this.hdrSupported;
    }

    public boolean isInitialized() {
        return this.initialized;
    }

    public String getSource() {
        return this.source;
    }

    public String getSteamAppId() {
        return this.steamAppId;
    }

    public String getSteamOwners() {
        return this.steamOwners;
    }

    public long getLastPlayed() {
        return this.lastPlayed;
    }

    public long getPlaytimeMinutes() {
        return this.playtimeMinutes;
    }

    /**
     * VipleStream: convenience flag for the sort comparator. Manual
     * (apps.json-declared) entries have an empty source; auto-imported
     * ones carry a non-empty tag like "steam". We pin the former to
     * the top of the list across all sort modes.
     */
    public boolean isManualEntry() {
        return this.source == null || this.source.isEmpty();
    }

    @Override
    public String toString() {
        StringBuilder str = new StringBuilder();
        str.append("Name: ").append(appName).append("\n");
        str.append("HDR Supported: ").append(hdrSupported ? "Yes" : "Unknown").append("\n");
        str.append("ID: ").append(appId).append("\n");
        if (source != null && !source.isEmpty()) {
            str.append("Source: ").append(source).append("\n");
        }
        if (steamAppId != null && !steamAppId.isEmpty()) {
            str.append("SteamAppId: ").append(steamAppId).append("\n");
        }
        if (lastPlayed > 0) {
            str.append("LastPlayed: ").append(lastPlayed).append("\n");
        }
        if (playtimeMinutes > 0) {
            str.append("Playtime: ").append(playtimeMinutes).append(" min\n");
        }
        return str.toString();
    }
}
