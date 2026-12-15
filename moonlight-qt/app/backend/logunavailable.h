#pragma once

// §LOGFIX-1215 LD-042：匿名 log 上傳讀不到 log 檔時，內文要寫明原因。
// 之前只有一行「[VIPLE-LOGDROP] log unavailable」，收件端分不出是這個建置根本不寫檔（Qt 版 Android）、
// stderr 被重導向所以不開檔（Windows）、開檔失敗，還是檔案後來不見了。
//
// 這個標頭只有純邏輯，不依賴 Qt（tests/log_unavailable 單獨編）。原因一律是固定字串，不帶路徑、不帶系統錯誤訊息。
//
// 收件端（scripts/logdrop/logdrop.py）用「[VIPLE-LOGDROP] log unavailable」當子字串判斷整份都讀不到：
// 這次的 log 仍以這個字串開頭，原因接在「: 」後面。

#include <string>

namespace LogUnavailable {

// main.cpp 開 log 檔那一段留下的狀態（vipleLogFileState() 回傳的整數就是這個）
enum class FileLogState {
    NotStarted = 0,        // 還沒走到開檔那一段
    Open = 1,              // 檔已開，log 寫進檔
    NotCompiled = 2,       // 這個建置沒有 LOG_TO_FILE（debug 的 Linux／macOS）
    StderrRedirected = 3,  // Windows：stderr 已經被導到別處，照原本的規則不開檔
    CreateFailed = 4,      // 開檔失敗（目錄不可寫、不是自己的一般檔等）
};

// logdrop 讀檔時卡在哪一步
enum class ReadFailure {
    NoPath = 0,      // 沒有路徑可讀（這次行程沒開檔，或找不到上一輪的檔）
    Missing = 1,     // 路徑有、檔案不在了
    OpenFailed = 2,  // 檔案在、開不起來
    SeekFailed = 3,  // 開了、跳不到檔尾那一段
};

inline FileLogState stateFromInt(int value)
{
    switch (value) {
    case 1: return FileLogState::Open;
    case 2: return FileLogState::NotCompiled;
    case 3: return FileLogState::StderrRedirected;
    case 4: return FileLogState::CreateFailed;
    default: return FileLogState::NotStarted;
    }
}

// 啟動時那一行 [VIPLE-LOGFILE] state=… 用的名字
inline const char* stateName(FileLogState state)
{
    switch (state) {
    case FileLogState::Open: return "open";
    case FileLogState::NotCompiled: return "no-file-log-build";
    case FileLogState::StderrRedirected: return "stderr-redirected";
    case FileLogState::CreateFailed: return "create-failed";
    case FileLogState::NotStarted: break;
    }
    return "not-started";
}

// 原因碼。previous＝要讀的是上一輪（當機上傳）的 log；state 只在「這次行程的 log 沒有路徑」時用得到。
inline const char* reasonCode(bool previous, FileLogState state, ReadFailure failure)
{
    switch (failure) {
    case ReadFailure::Missing: return "file-missing";
    case ReadFailure::OpenFailed: return "open-failed";
    case ReadFailure::SeekFailed: return "seek-failed";
    case ReadFailure::NoPath: break;
    }
    if (previous) {
        // 上一輪的檔不看這次行程的開檔狀態：目錄裡沒有別份 VipleStream-*.log
        return "no-previous-file";
    }
    if (state == FileLogState::Open) {
        // 狀態說開了卻拿不到路徑（檔在執行中被關掉）：照實另給一個碼，不要混進別的原因
        return "no-path";
    }
    return stateName(state);
}

// 上傳內文的那一行（含換行）
inline std::string line(bool previous, FileLogState state, ReadFailure failure)
{
    std::string out = previous ? "[VIPLE-LOGDROP] previous log unavailable: "
                               : "[VIPLE-LOGDROP] log unavailable: ";
    out += reasonCode(previous, state, failure);
    out += '\n';
    return out;
}

} // namespace LogUnavailable
