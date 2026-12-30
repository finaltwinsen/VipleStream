#pragma once

// §WIN-RESCUE：畫面要畫到哪個視窗。平常就是 SDL 的串流視窗；繪製端卡死、舊的 swapchain 收不回來時，
// 蓋一層新的子視窗當出口（一個視窗同時只能有一個 flip 模式的 swapchain，新的在原視窗上建不起來）。
// 子視窗不收滑鼠與鍵盤，輸入照舊進串流視窗。

#include <SDL.h>

#ifdef _WIN32
#include <windows.h>

namespace RenderWindow {
HWND target(HWND streamWindow);           // 沒有蓋過就回傳原視窗
bool cover(SDL_Window* window);           // 蓋一層新的（要在建立串流視窗的執行緒呼叫）
void fit(SDL_Window* window);             // 串流視窗改大小時跟著改
bool covered(SDL_Window* window);
bool minimized();                         // 最近一次拿來畫的串流視窗是不是最小化
// 重建期間的保險：disarm 之前超過 seconds 秒就結束行程，不留一個沒有回應的全螢幕視窗
void armExitGuard(int seconds);
void disarmExitGuard();
}
#endif
