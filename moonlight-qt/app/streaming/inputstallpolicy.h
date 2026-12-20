// §LOGFIX-1215 LD-040：主迴圈停頓看門狗（session.cpp §INPUT-STALL）的判定，抽成不依賴 Qt／SDL／Win32 的
// 純函式，單元測試在 tests/input_stall_policy/。
//
// 為什麼要改判定：匿名 log 的 237 筆 "main loop unresponsive … with user input pending
// (phase=SDL_WaitEventTimeout)" 經查幾乎全是誤報。「有輸入」看的是 GetLastInputInfo（整個登入工作階段的
// 最後輸入，不是送到本視窗的訊息），而主迴圈的節拍只在迴圈開頭與拿到 SDL 事件時前進；游標沒被擷取、
// 使用者把滑鼠移到視窗外時，前景仍是我們、系統有輸入、卻沒有任何事件會送來，主執行緒只是照常閒置等待，
// 等到等待逾時（當時 1000 ms）節拍才前進。2.0.409 把等待上限改成 16 ms 之後這類剛好報不出來，但那是
// 靠數字碰巧壓掉。這裡把規則寫明：
//   - 等待相位（主執行緒在 SDL_WaitEventTimeout 裡）：停滯要超過「等待上限＋門檻」才算停頓。
//     等待本來就可以整段不回來，沒超過上限的停滯不含任何資訊。
//   - 其他相位（迴圈開頭的輪詢、事件處理）：門檻不變（50 ms），這些是真的卡在我們自己的程式裡。
//   - 「輸入是不是給我們的」（游標在本視窗內或相對模式擷取中）只當欄位印出，不拿來擋：鍵盤輸入與游標
//     位置無關，拿來擋會漏報。
#pragma once

#include <cstdint>
#include <cstring>

namespace InputStallPolicy {

// 主迴圈相位（與 session.cpp 的 s_LoopPhase 同值）
constexpr int32_t kPhaseLoopTop = -3;
constexpr int32_t kPhaseNotStarted = -2;
constexpr int32_t kPhaseWait = -1;

constexpr uint32_t kStallThresholdMs = 50;   // 停滯多久算停頓（等待相位要再加等待上限）
constexpr uint32_t kInputAgeMinMs = 50;      // 輸入進來多久還沒被處理才算受影響

// 這個相位下，節拍停滯多久才可能是停頓
inline uint32_t stallThresholdMs(int32_t phase, uint32_t waitCapMs)
{
    return phase == kPhaseWait ? waitCapMs + kStallThresholdMs : kStallThresholdMs;
}

struct Sample {
    uint32_t nowMs = 0;              // 看門狗這一輪開頭讀的時刻（與 lastInputMs 同時基，會繞回）
    uint32_t lastBeatChangeMs = 0;   // 看門狗最後一次看到節拍前進的時刻
    int32_t  phase = kPhaseNotStarted;
    uint32_t waitCapMs = 0;          // 主迴圈等待事件的上限
    bool     haveLastInput = false;  // 拿不到系統的最後輸入時刻時為 false（保守當成有輸入）
    uint32_t lastInputMs = 0;        // 系統最後一次使用者輸入的時刻
    bool     foreground = true;      // 本視窗是不是前景視窗
};

// 節拍停滯之後才進來、而且已經等了 kInputAgeMinMs 以上的輸入。
// 兩個差值都用有號比較：lastInputMs 可能比 nowMs 晚（now 先讀），無號相減會下溢成「等了 49 天」；
// 嚴格晚於節拍停滯起點，避免把「最後一筆輸入剛處理完就閒置」算進來。
inline bool inputWaiting(const Sample& s)
{
    if (!s.haveLastInput) {
        return true;
    }
    return (int32_t)(s.lastInputMs - s.lastBeatChangeMs) > 0 &&
           (int32_t)(s.nowMs - s.lastInputMs) >= (int32_t)kInputAgeMinMs;
}

// 要不要回報一筆停頓
inline bool isStall(const Sample& s)
{
    const uint32_t stale = s.nowMs - s.lastBeatChangeMs;
    if (stale < stallThresholdMs(s.phase, s.waitCapMs)) {
        return false;
    }
    if (!inputWaiting(s)) {
        return false;
    }
    return s.foreground;   // 使用者在別的視窗操作，主迴圈閒置是正常的
}

// ---- 等待沒被叫醒（late wake）----
// SDL 3.4 在 Windows 的等待有兩條可能漏叫的路徑（都只是推測，匿名 log 沒有一筆能證明發生過）：
//   kLateSdlQueue：別的執行緒（相對模式的 raw input 執行緒）在主執行緒「查過佇列是空的」到「設好喚醒對象」
//                  之間推進事件，沒有人發喚醒訊息；等待逾時回來時事件已經在 SDL 佇列裡。
//   kLateWinQueue：SDL 泵訊息時提前跳出，留在 Win32 訊息佇列裡、已被 PeekMessage 看過的輸入訊息不再喚醒
//                  MsgWaitForMultipleObjects；等待逾時回來時訊息佇列裡還有輸入。
// 兩種都在「這次等待是逾時回來」的那一刻判斷。
// 等待返回到查佇列之間有幾微秒的空窗，剛好落進去的輸入其實沒有晚：
//   - SDL 佇列那一類看得到事件的時間戳（raw input 執行緒輪詢到的時刻），已經排了 kLateSdlMinQueuedMs 以上才算；
//   - Win32 佇列那一類量不到年齡（訊息時間戳的粒度是 15.6 ms，比等待上限還粗），所以沒有門檻——
//     解讀時要對照取樣次數，個位數可能只是這個空窗。
constexpr unsigned kLateSdlQueue = 1u;
constexpr unsigned kLateWinQueue = 2u;
constexpr uint32_t kLateSdlMinQueuedMs = 2;

inline unsigned lateWakeKinds(bool waitTimedOut, int sdlQueuedInput, uint32_t sdlOldestQueuedMs, bool winQueueHasInput)
{
    if (!waitTimedOut) {
        return 0;
    }
    unsigned kinds = 0;
    if (sdlQueuedInput > 0 && sdlOldestQueuedMs >= kLateSdlMinQueuedMs) kinds |= kLateSdlQueue;
    if (winQueueHasInput) kinds |= kLateWinQueue;
    return kinds;
}

// ---- log 限量 ----
constexpr unsigned kDetailedStallLines = 10;      // 每場前幾筆各印一行，之後改成定時摘要
constexpr uint32_t kSummaryIntervalMs = 60000;
constexpr uint32_t kInProgressLineMs = 1000;      // 停滯超過這麼久還沒恢復，先印一行進行中

inline bool printsOwnLine(unsigned stallNumber)   // stallNumber 從 1 起算
{
    return stallNumber <= kDetailedStallLines;
}

// ---- 螢幕變更造成的停頓（§INPUT-STALL-DISPLAY）----
// 停頓開始之後（含同一 tick，因為 GetTickCount 粒度約 15.6 ms）收到過螢幕變更事件。
// 用有號相減處理 49.7 天繞回，與 inputWaiting() 相同。
inline bool hadDisplayChange(bool haveDisplayChange, uint32_t lastDisplayChangeMs, uint32_t stallStartMs)
{
    return haveDisplayChange && (int32_t)(lastDisplayChangeMs - stallStartMs) >= 0;
}

// 超過 kDetailedStallLines 筆後，要不要計入 60 秒摘要：螢幕變更造成的停頓不計入 summary，
// 避免把正常的螢幕模式重列舉混成「真的卡住」；前 kDetailedStallLines 筆與有抄堆疊的仍照印。
inline bool countsInSummary(bool displayChange)
{
    return !displayChange;
}

// 最上格是不是「閒置等訊息」。是的話這份堆疊沒有資訊（主執行緒只是在等），一般 log 只印一行。
inline bool isIdleWaitSymbol(const char* symbol)
{
    return symbol != nullptr && strstr(symbol, "MsgWaitForMultipleObjects") != nullptr;
}

// 一般 log 的堆疊只印到第一格 Qt 為止：再往外固定是 Qt 的事件迴圈與程式進入點，每份都一樣。
inline bool isQtModule(const char* moduleName)
{
    if (moduleName == nullptr) {
        return false;
    }
    return (moduleName[0] == 'Q' || moduleName[0] == 'q') &&
           (moduleName[1] == 'T' || moduleName[1] == 't') &&
           moduleName[2] >= '0' && moduleName[2] <= '9';
}

}  // namespace InputStallPolicy
