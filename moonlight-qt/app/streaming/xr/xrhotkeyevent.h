// VipleStream 2.0 §XR-HOTKEYS（2026-12-01）：各輸入端（鍵盤、SDL 手把、Steam Controller 直通、頭盔手把模式）偵測到
// XR 桌面的組合鍵時，推一個 SDL 事件給 Session 的主迴圈處理（Steam Controller 在自己的讀取執行緒，SDL_PushEvent 可跨執行緒）。
// 不依賴 OpenXR（沒有 OpenXR 的建置也編，只是 g_Active 永遠是 false、什麼都不攔）。
#pragma once

#include "xrhotkeys.h"

#include "SDL_compat.h"

#include <atomic>
#include <cstdint>

namespace xrhotkeys {

// 事件代碼（session.cpp 的 SDL_CODE_* 接著排，118、119）
constexpr int kSdlCodeHotkey = 118;  // data1＝Action、data2＝Kind（哪一種輸入工具按的）
constexpr int kSdlCodePrefix = 119;  // data1＝1 按住／0 放開組合鍵的前綴（Back+LB+RB、View+L1+R1）、data2＝Kind

// Session 在 XR 桌面（2D 串流、非 PCVR）的 XrContext 起來時設 true、拆掉時設 false。各輸入端只在 true 時攔組合鍵
inline std::atomic<bool> g_Active{false};
// §SC-HID 直通的 Steam Controller 最後一次有實際輸入（按鍵變了或搖桿推過半）的時刻（SDL_GetTicks 毫秒；讀取執行緒寫）
inline std::atomic<uint32_t> g_ScActivityMs{0};

inline void post(int code, int a, int b)
{
    SDL_Event ev = {};
    ev.type = SDL_USEREVENT;
    ev.user.code = code;
    ev.user.data1 = reinterpret_cast<void*>(static_cast<intptr_t>(a));
    ev.user.data2 = reinterpret_cast<void*>(static_cast<intptr_t>(b));
    SDL_PushEvent(&ev);
}

inline void postAction(Action a, Kind from) { post(kSdlCodeHotkey, static_cast<int>(a), static_cast<int>(from)); }
inline void postPrefix(bool held, Kind from) { post(kSdlCodePrefix, held ? 1 : 0, static_cast<int>(from)); }

}  // namespace xrhotkeys
