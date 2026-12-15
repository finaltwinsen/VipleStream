#pragma once

// §LOGFIX-1215 LD-042：執行中標記（logdrop_running.<pid>）的內容與「上次怎麼結束」的判定。純邏輯，不依賴 Qt
//（tests/log_unavailable 單獨編）。
//
// 背景：下次啟動看到沒被刪掉的標記就當成上次當掉、以 trigger=crash 上傳上一輪的 log。Android（Quest）上
// app 幾乎都是在背景被系統收掉（使用者從選單關閉、拿下頭盔後被回收），app.exec() 不會返回、標記刪不到。
// Qt 版 Android 開始寫 log 檔之後，這會變成每次啟動都送一份假的當機報告。
//
// 做法：Android 上 app 離開前景時把標記改寫成帶 bg= 的內容，回到前景再改回來。下次啟動依標記內容分三種：
//   沒有 bg=        行程在前景時消失      → 當機（trigger=crash，和其他平台一樣）
//   bg=idle         在背景、沒在串流      → 正常關閉，不上傳
//   bg=stream       在背景、串流還開著    → 不正常結束，但不是程式當掉：trigger=killed-in-background
// 其他平台不會寫 bg=，判定結果和原本相同。

#include <string>
#include <string_view>

namespace LogDropExitMark {

enum class Background {
    None = 0,    // 前景（或舊格式的標記）
    Idle = 1,    // 在背景，沒有串流
    Stream = 2,  // 在背景，串流還開著
};

enum class PreviousExit {
    Clean = 0,               // 不上傳
    Crash = 1,               // trigger=crash
    KilledInBackground = 2,  // trigger=killed-in-background
};

inline constexpr const char* kKilledInBackgroundTrigger = "killed-in-background";

struct Marker {
    std::string logName;  // log= 的值（呼叫端還要自己驗證檔名格式）；沒有就是空字串
    Background background = Background::None;
};

// 標記內容。logName 空的時候寫舊格式的 "1"（讀的一方本來就認得）。
inline std::string compose(std::string_view logName, Background background)
{
    std::string out;
    if (logName.empty()) {
        out = "1\n";
    } else {
        out = "log=";
        out.append(logName);
        out.push_back('\n');
    }
    if (background == Background::Idle) {
        out += "bg=idle\n";
    } else if (background == Background::Stream) {
        out += "bg=stream\n";
    }
    return out;
}

// 逐行讀；不認得的行略過。bg= 的值不認得時當成前景（寧可多報一次當機，不要把當機吃掉）。
inline Marker parse(std::string_view body)
{
    Marker out;
    std::size_t pos = 0;
    while (pos < body.size()) {
        std::size_t end = body.find('\n', pos);
        if (end == std::string_view::npos) {
            end = body.size();
        }
        std::string_view row = body.substr(pos, end - pos);
        while (!row.empty() && (row.back() == '\r' || row.back() == ' ' || row.back() == '\t')) {
            row.remove_suffix(1);
        }
        if (row.substr(0, 4) == "log=" && out.logName.empty()) {
            out.logName = std::string(row.substr(4));
        } else if (row == "bg=idle") {
            out.background = Background::Idle;
        } else if (row == "bg=stream") {
            out.background = Background::Stream;
        }
        pos = end + 1;
    }
    return out;
}

inline PreviousExit classify(Background background)
{
    switch (background) {
    case Background::Idle: return PreviousExit::Clean;
    case Background::Stream: return PreviousExit::KilledInBackground;
    case Background::None: break;
    }
    return PreviousExit::Crash;
}

// 同時留下好幾個過期標記時（桌面的 VR 介面＋串流子行程）：有一個是當機就算當機，其次是背景中被收掉。
inline PreviousExit worse(PreviousExit a, PreviousExit b)
{
    if (a == PreviousExit::Crash || b == PreviousExit::Crash) {
        return PreviousExit::Crash;
    }
    if (a == PreviousExit::KilledInBackground || b == PreviousExit::KilledInBackground) {
        return PreviousExit::KilledInBackground;
    }
    return PreviousExit::Clean;
}

// 上傳時要讀上一輪的 log（不是這次行程的）的 trigger
inline bool readsPreviousLog(std::string_view trigger)
{
    return trigger == "crash" || trigger == kKilledInBackgroundTrigger;
}

} // namespace LogDropExitMark
