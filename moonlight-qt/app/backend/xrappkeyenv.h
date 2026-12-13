// VipleStream §XR-APPKEY（2026-12-13）：Steam Frame 上建立 OpenXR instance 前，把 Steam 給的 app 識別換成 SteamVR 自己的寫法。
//
// 量到的事實（temp/frame_launch/xrinst、xrinst2，docs/TODO.md B 段「頭盔開場快約 2 秒」）：
//   • 環境裡只要有 SteamAppId，SteamVR 的 vrclient 在 xrCreateInstance 裡就會等 app key 等到逾時，每次固定約 2.1 秒。
//   • 拿掉 SteamAppId、改設 STEAMVR_APPKEY=steam.app.<id>（vrserver 自己啟動子行程時傳的就是這個）：xrCreateInstance
//     0.2～0.3 秒，面板仍是 144 Hz，使用者在 SteamVR 裡對這個程式的設定照樣套用（合成器 log 有
//     「Preferred refresh rate for 'steam.app.…' is 144」）。
//   • SteamGameId 要留著：PanelSetting（xrpanelsetting.h）與 key 的計算都靠它。
//
// 什麼時候改：Linux（Frame 的 flatpak）、環境有 SteamAppId、算得出 steam.app key、STEAMVR_APPKEY 還沒設定。
// 在哪裡改：main() 最前面（任何執行緒、任何 OpenXR 呼叫之前；setenv／unsetenv 不能和別的執行緒的 getenv 同時跑）。
// GUI（頭盔 VR 介面）改了之後，它開的串流子行程經 QProcessEnvironment::systemEnvironment() 直接繼承；VrLauncher 另外
// 對子行程的環境再套一次同一個計畫（GUI 不符合條件時子行程照樣拿得到），關閉時把關閉旗標帶給子行程。
// 關閉：命令列旗標 --no-xr-appkey（GUI、stream、play 都認得；只用在那一次執行）。
//
// 這個檔只有純邏輯與行程內的結果紀錄，不依賴 Qt、OpenXR、POSIX，離線單元測試直接用（tests/xr_appkey）。
#pragma once

#include "streaming/xr/xrpanelsetting.h"

#include <cstring>
#include <string>

namespace xrappkey {

    // 命令列關閉旗標（不含前面的 --）
    inline const char* disableFlag() { return "no-xr-appkey"; }

    enum class Outcome {
        Applied,         // 設了 STEAMVR_APPKEY、拿掉 SteamAppId
        AlreadySet,      // STEAMVR_APPKEY 已經有值（例如從套用過的 GUI 繼承），不動
        NoSteamAppId,    // 環境沒有 SteamAppId（不是從 Steam 啟動，或已經拿掉了），不會卡，不動
        NoKey,           // 有 SteamAppId，但從 SteamGameId／SteamAppId 算不出 steam.app key，不動
        Disabled,        // --no-xr-appkey
        NotEligible,     // 這個行程不會用到 XR（呼叫端判斷），不動
    };

    struct Plan {
        Outcome outcome = Outcome::NotEligible;
        std::string key;  // Applied：要設的 STEAMVR_APPKEY；AlreadySet：現有的值
        bool apply() const { return outcome == Outcome::Applied; }
    };

    inline bool isSet(const char* v) { return v != nullptr && v[0] != '\0'; }

    // 給定環境變數的值（nullptr＝沒設）→ 要不要設 STEAMVR_APPKEY、拿掉 SteamAppId
    inline Plan plan(const char* steamAppId, const char* steamGameId, const char* steamvrAppKey, bool disabled = false)
    {
        Plan p;
        if (disabled) {
            p.outcome = Outcome::Disabled;
            return p;
        }
        if (isSet(steamvrAppKey)) {
            p.outcome = Outcome::AlreadySet;
            p.key = steamvrAppKey;
            return p;
        }
        if (!isSet(steamAppId)) {
            p.outcome = Outcome::NoSteamAppId;
            return p;
        }
        p.key = xrrate::PanelSettingText::appKeyFromEnv(steamGameId, steamAppId);
        if (p.key.empty() || !xrrate::PanelSettingText::validKey(p.key)) {
            p.key.clear();
            p.outcome = Outcome::NoKey;
            return p;
        }
        p.outcome = Outcome::Applied;
        return p;
    }

    inline const char* outcomeName(Outcome o)
    {
        switch (o) {
        case Outcome::Applied: return "applied";
        case Outcome::AlreadySet: return "already-set";
        case Outcome::NoSteamAppId: return "no-SteamAppId";
        case Outcome::NoKey: return "no-key";
        case Outcome::Disabled: return "disabled";
        case Outcome::NotEligible: return "not-eligible";
        }
        return "?";
    }

    // argv 裡有沒有關閉旗標（-name、--name 都算，跟 QCommandLineParser 的 ParseAsLongOptions 一致）
    inline bool argvDisables(int argc, char** argv)
    {
        const char* flag = disableFlag();
        for (int i = 1; i < argc; i++) {
            const char* a = argv[i];
            if (a == nullptr || a[0] != '-') {
                continue;
            }
            if (std::strcmp(a, "--") == 0) {
                break;  // 之後是位置參數（主機、app 名稱）
            }
            a += (a[1] == '-') ? 2 : 1;
            if (std::strcmp(a, flag) == 0) {
                return true;
            }
        }
        return false;
    }

    // 行程內的結果（main() 寫一次，log 就緒後與 XrContext 讀）
    struct State {
        bool decided = false;
        bool disabled = false;
        Plan plan;
    };
    inline State& state()
    {
        static State s;
        return s;
    }

    // log 用的一行（不含 tag）。Applied：「set=steam.app.<id> stripped=SteamAppId」
    inline std::string describe(const Plan& p)
    {
        switch (p.outcome) {
        case Outcome::Applied: return "set=" + p.key + " stripped=SteamAppId";
        case Outcome::AlreadySet: return "inherited STEAMVR_APPKEY=" + p.key + " (not changed)";
        default: return std::string("not applied (") + outcomeName(p.outcome) + ")";
        }
    }

}  // namespace xrappkey
