// VipleStream §HOTSPOT-5G-FALLBACK（2026-12-22）：framehotspot.h 裡不碰系統的判斷（指令格式、頻道換算、什麼時候改開 5 GHz、
// 紀錄檔內容）。只用標準函式庫與 VipleVr.h，tests/frame_hotspot 直接測。
//
// 為什麼要改開 5 GHz：頭盔的 6 GHz 熱點（softapmanager 的 hbs6 模式）宣告的法規功率類型是 VLP，有些網卡（Intel AX210）在
// Linux 上被核心擋掉：信標收得到、但這個 BSS 標成不可連，掃描結果也看不到。softapmanager 另一個模式 scs 把熱點放在和家用 Wi-Fi
// 相同的頻道（家用在 5 GHz 時就是 5 GHz），那種網卡馬上連得上，而且兩條共用同一個頻道，無線電不必換頻道分時。
#pragma once

#include <VipleVr.h>  // VIPLE_VR_HS_*、VIPLE_VR_HS_F_*、VIPLE_VR_HOTSPOT_BAND_*／AUTH_*

#include <cstddef>
#include <string>
#include <vector>

namespace framehotspot {

inline constexpr const char* kMode6GHz = "hbs6";      // 熱點自己一個 6 GHz 頻道（Steam 平常用的）
inline constexpr const char* kModeSameChannel = "scs";  // 熱點和家用 Wi-Fi 同一個頻道

// 要不要真的把熱點切到家用 Wi-Fi 的頻道。預設關：2026-12-22 實測，兩條同頻道時影像送兩份會互搶（停頓比不切更多），影像只走熱點
// 那條也沒有比只用家用 Wi-Fi 好。關著時 host 回報 NEED_5GHZ 就照「連不到」處理：馬上暫停熱點，不再空等。
// 熱點本來就在 5 GHz 的情況不受影響（頻段照實送給 host）。要開之前先做到「影像只走一條」並重新量過。
#ifndef VIPLE_HOTSPOT_5G_SWITCH
#define VIPLE_HOTSPOT_5G_SWITCH 0
#endif
inline constexpr bool kSwitchToHomeChannel = VIPLE_HOTSPOT_5G_SWITCH != 0;

inline constexpr int kScsVerdictMinS = 10;   // 切到 5 GHz 之後這麼久以內、host 還沒說過「正在連」的否定回報是上一輪的
inline constexpr int kNeed5MaxHosts = 8;
inline constexpr long long kNeed5KeepS = 14LL * 24 * 3600;  // 這麼久沒再回報就重試 6 GHz（host 可能換了網卡）

// ── 頻率與頻道 ──
inline int bandOfMhz(int mhz)
{
    return mhz >= 2412 && mhz <= 2484  ? VIPLE_VR_HOTSPOT_BAND_2GHZ :
           mhz >= 5160 && mhz <= 5895  ? VIPLE_VR_HOTSPOT_BAND_5GHZ :
           mhz >= 5935 && mhz <= 7115  ? VIPLE_VR_HOTSPOT_BAND_6GHZ :
                                         VIPLE_VR_HOTSPOT_BAND_UNKNOWN;
}

inline int channelOfMhz(int mhz)
{
    switch (bandOfMhz(mhz)) {
    case VIPLE_VR_HOTSPOT_BAND_2GHZ: return mhz == 2484 ? 14 : (mhz - 2407) / 5;
    case VIPLE_VR_HOTSPOT_BAND_5GHZ: return (mhz - 5000) / 5;
    case VIPLE_VR_HOTSPOT_BAND_6GHZ: return mhz == 5935 ? 2 : (mhz - 5950) / 5;
    default: return 0;
    }
}

// ── softapmanager 的 create 指令："create\t<SSID>\t<金鑰>\t<模式>\t<介面>\t--hidden" ──

// SSID／金鑰不合格就回空字串。內容含金鑰，呼叫端用完要清掉
inline std::string makeCreate(const std::string& ssid, const std::string& key, const char* mode)
{
    if (ssid.empty() || ssid.size() > 32 || key.size() < 8 || key.size() > 64 ||
        ssid.find_first_of("\t\r\n") != std::string::npos || key.find_first_of("\t\r\n") != std::string::npos) {
        return std::string();
    }
    return "create\t" + ssid + "\t" + key + "\t" + mode + "\tnoroute\t--hidden";
}

// 模式欄位（第四欄）的位置；不是 create、或欄位不夠回 false
inline bool findMode(const std::string& cmd, size_t* pos, size_t* len)
{
    if (cmd.compare(0, 7, "create\t") != 0) {
        return false;
    }
    const size_t ssidEnd = cmd.find('\t', 7);
    const size_t keyEnd = ssidEnd == std::string::npos ? ssidEnd : cmd.find('\t', ssidEnd + 1);
    if (keyEnd == std::string::npos) {
        return false;
    }
    const size_t end = cmd.find_first_of("\t\r\n", keyEnd + 1);
    *pos = keyEnd + 1;
    *len = (end == std::string::npos ? cmd.size() : end) - *pos;
    return *len > 0;
}

inline std::string modeOf(const std::string& cmd)
{
    size_t pos = 0, len = 0;
    return findMode(cmd, &pos, &len) ? cmd.substr(pos, len) : std::string();
}

// 只換模式，其餘欄位（介面、--hidden）原樣保留；格式不認得回空字串
inline std::string withMode(const std::string& cmd, const char* mode)
{
    size_t pos = 0, len = 0;
    if (!findMode(cmd, &pos, &len)) {
        return std::string();
    }
    std::string out = cmd;
    out.replace(pos, len, mode);
    return out;
}

// ── 什麼時候切 ──

// host 說「這張網卡用不了 6 GHz 的熱點，改開 5 GHz 就能連」，而且這一場還切得了：熱點開著、還沒有任何連線走它、這一場沒切過
inline bool wantsFiveGHz(int state, int flags, bool hotspotOn, bool confirmed, bool triedThisSession)
{
    return state == VIPLE_VR_HS_UNREACHABLE && (flags & VIPLE_VR_HS_F_NEED_5GHZ) != 0 && hotspotOn && !confirmed && !triedThisSession;
}

// 切換之後收到的回報算不算這一輪的。切換要幾秒，這段期間 host 送來的「連不到」講的是舊的 6 GHz 熱點，照它收掉就白切了。
// host 收到新的熱點資訊會重新開始，先回「正在連」：看過任何一則不是否定的回報之後，或過了 kScsVerdictMinS 秒，才認否定的結論
inline bool verdictIsCurrent(int state, bool progressSeen, int sinceSwitchS)
{
    return (state != VIPLE_VR_HS_UNREACHABLE && state != VIPLE_VR_HS_FAILED) || progressSeen || sinceSwitchS >= kScsVerdictMinS;
}

// 照上一場的紀錄準備暫停熱點時，host 這一則回報要不要多等（true＝等到上限）：重啟過網卡、或有證據看得到熱點，就快連上了
inline bool nearlyJoined(int state, int flags)
{
    return (state == VIPLE_VR_HS_TRYING || state == VIPLE_VR_HS_LEFT) &&
           (flags & (VIPLE_VR_HS_F_SEEN | VIPLE_VR_HS_F_RESTARTED)) != 0;
}

// ── 上一個行程留下的暫停要怎麼還原 ──
enum class StaleRestore {
    Discard,     // 熱點已經照原本的樣子開著：把標記刪掉就好
    Create,      // 熱點沒開：送回原本的 create
    SwitchBack,  // 熱點開著，但是我們切成的 5 GHz：先關掉再送回原本的 create
};
inline StaleRestore staleRestore(const std::string& status, const std::string& runningMode, const std::string& savedMode)
{
    if (status != "2") {
        return StaleRestore::Create;
    }
    return runningMode == kModeSameChannel && savedMode != kModeSameChannel ? StaleRestore::SwitchBack : StaleRestore::Discard;
}

// ── 送給 host 的熱點資訊 ──
struct Info {
    int band = 0;
    int channel = 0;  // 0＝不知道
    int auth = 0;
};
// hbs6 不等於一定在 6 GHz：softapmanager 把熱點放在家用 Wi-Fi 沒用的頻段，家用在 6 GHz 時 hbs6 會開在 5 GHz（2026-10-04 實測
// ch36／40、80 MHz）。所以頻段看熱點介面的實際頻率；讀不到（剛 create，還沒起來）才從家用的頻段推，兩個都讀不到才看 hotspot.json 的
// 頻道（它是 iw 讀到的）合不合理。回傳 VIPLE_VR_HOTSPOT_BAND_*；UNKNOWN＝看不出來
inline int bandOfAp(int apMhz, int homeMhz)
{
    if (bandOfMhz(apMhz) != VIPLE_VR_HOTSPOT_BAND_UNKNOWN) {
        return bandOfMhz(apMhz);
    }
    return bandOfMhz(homeMhz) == VIPLE_VR_HOTSPOT_BAND_6GHZ ? VIPLE_VR_HOTSPOT_BAND_5GHZ : VIPLE_VR_HOTSPOT_BAND_UNKNOWN;
}

// 5 GHz 才有、6 GHz 沒有的頻道號碼（36～144；149 以上兩邊都有，看不出來）
inline bool only5GHzChannel(int channel)
{
    return channel >= 36 && channel <= 144 && channel % 4 == 0;
}

// 熱點是我們開的時候，hotspot.json（頭盔上的 update-hotspot.sh 幾秒後才更新，它把 scs 記成 band=5GHz、auth_type=1）會晚一步，
// 照它送會先送錯再改一次，host 就多重來一輪。mode＝我們開的模式（空＝不是我們開的）；apMhz／homeMhz＝熱點與家用 Wi-Fi 的頻率（0＝讀不到）。
// 回傳 false＝照 hotspot.json 送
inline bool infoOverride(const std::string& mode, int jsonBand, int jsonChannel, int apMhz, int homeMhz, int scsChannel, Info* out)
{
    if (mode == kModeSameChannel) {
        out->band = VIPLE_VR_HOTSPOT_BAND_5GHZ;
        out->channel = scsChannel;
        out->auth = VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE;  // 5 GHz 的這個熱點 SAE 與 WPA2-PSK 都收；實測 SAE
        return true;
    }
    if (mode != kMode6GHz && jsonBand != VIPLE_VR_HOTSPOT_BAND_6GHZ) {
        return false;
    }
    // 以下是 hbs6 的熱點
    const bool jsonSays5 = jsonBand == VIPLE_VR_HOTSPOT_BAND_6GHZ && only5GHzChannel(jsonChannel);
    const int apBand = bandOfAp(apMhz, homeMhz);
    if (apBand == VIPLE_VR_HOTSPOT_BAND_5GHZ || (apBand == VIPLE_VR_HOTSPOT_BAND_UNKNOWN && homeMhz == 0 && jsonSays5)) {
        // 照 6 GHz 送的話，用不了 6 GHz 的 host 連試都不試，本來連得上的熱點會被收掉
        out->band = VIPLE_VR_HOTSPOT_BAND_5GHZ;
        out->channel = bandOfMhz(apMhz) == VIPLE_VR_HOTSPOT_BAND_5GHZ ? channelOfMhz(apMhz) : jsonSays5 ? jsonChannel : 0;
        out->auth = VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE;
        return true;
    }
    if (jsonBand != VIPLE_VR_HOTSPOT_BAND_6GHZ) {
        out->band = VIPLE_VR_HOTSPOT_BAND_6GHZ;
        out->channel = bandOfMhz(apMhz) == VIPLE_VR_HOTSPOT_BAND_6GHZ ? channelOfMhz(apMhz) : 0;
        out->auth = VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE;
        return true;
    }
    return false;
}

// ── 「這台 host 要 5 GHz」的紀錄：每行 "<host uuid>\t<最後一次回報的 epoch 秒>" ──
// 不是失敗紀錄（那是 hotspot-nojoin）：不觸發退避，只是讓下一場直接開 5 GHz，不必再等 host 試一輪 6 GHz
struct Need5Entry {
    std::string host;
    long long at = 0;
};

inline std::vector<Need5Entry> parseNeed5(const std::string& text)
{
    std::vector<Need5Entry> out;
    size_t pos = 0;
    while (pos < text.size() && static_cast<int>(out.size()) < kNeed5MaxHosts) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            nl = text.size();
        }
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab > 64 || line.size() - tab - 1 > 18 || line.size() == tab + 1) {
            continue;
        }
        Need5Entry e;
        bool ok = true;
        for (size_t i = tab + 1; i < line.size(); ++i) {
            ok = ok && line[i] >= '0' && line[i] <= '9';
            e.at = ok ? e.at * 10 + (line[i] - '0') : 0;
        }
        if (ok) {
            e.host = line.substr(0, tab);
            out.push_back(e);
        }
    }
    return out;
}

inline std::string formatNeed5(const std::vector<Need5Entry>& entries)
{
    std::string out;
    for (const Need5Entry& e : entries) {
        out += e.host + "\t" + std::to_string(e.at) + "\n";
    }
    return out;
}

// 最後一次回報的時刻；0＝沒有紀錄、過期、或時鐘往回跳
inline long long need5At(const std::vector<Need5Entry>& entries, const std::string& host, long long now)
{
    for (const Need5Entry& e : entries) {
        if (e.host == host) {
            return now >= e.at && now - e.at < kNeed5KeepS ? e.at : 0;
        }
    }
    return 0;
}

inline void addNeed5(std::vector<Need5Entry>& entries, const std::string& host, long long now)
{
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].host == host) {
            entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    entries.push_back({host, now});  // 最新的在最後，超過就丟最前面的
    while (static_cast<int>(entries.size()) > kNeed5MaxHosts) {
        entries.erase(entries.begin());
    }
}

}  // namespace framehotspot
