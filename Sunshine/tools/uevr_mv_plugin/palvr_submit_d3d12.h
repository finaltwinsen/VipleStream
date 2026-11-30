#pragma once
// 帕魯直接提交用戶端（編進 D3D12 的 version.dll）。
// 握手、開貼圖、斷線重連都在背景執行緒。Present 只看「已就緒」，不做管線等待。

#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

struct ID3D12CommandQueue;
struct ID3D12CommandList;
struct IDXGISwapChain;

using palvr_unhooked_execute_fn = void (STDMETHODCALLTYPE *)(
    ID3D12CommandQueue* queue,
    UINT count,
    ID3D12CommandList* const* lists);

// 允許清單與反作弊都通過之後才呼叫。執行緒會先讓出 DllMain 的 loader lock。
void palvr_submit_start();
// 只舉停止旗標與事件。行程正在拆與 FreeLibrary 都不 Join、都不碰 D3D。
// FreeLibrary 走 DllMain，握著 loader lock。在這裡 Join 會和 Present、背景執行緒死結。
void palvr_submit_shutdown(bool process_terminating);
// 反作弊偵測到時只舉旗，不在 loader lock 裡 Join。
void palvr_submit_request_stop();
// ExecuteCommandLists 掛勾：記住最後一條 DIRECT queue。不印指標、不 AddRef。
// 預設不在這條上複製。它若不是 present queue，由它 Signal、present queue Wait（每條 queue 自己的 fence）。
// DLL 旁有 palvr_submit_lastq.txt 才退回「複製與兩次 Signal 都在這條」。
void palvr_submit_note_direct_queue(ID3D12CommandQueue* queue);
// CreateSwapChain* 成功且 pDevice 是 DIRECT queue 時呼叫。不 AddRef，只留指標。
// 預設複製與兩次 Signal 排在這條，並先等 palvr_submit_note_direct_queue 記的那條。
void palvr_submit_note_swapchain_queue(IDXGISwapChain* swap, ID3D12CommandQueue* queue);
// 遊戲 Present／Present1 的外層進入點。engine_frame_seq 與動態向量同一套，從 1 起。
void palvr_submit_on_present(IDXGISwapChain* swap, std::uint64_t engine_frame_seq);
// 這次 Present 之前沒有新的遊戲幀（動態向量擷取看過 DLSS Evaluate、但這一輪沒有）時傳 true：描述符標 PALVR_FRM_REPEATED，
// server 的送出上限會優先送有新遊戲幀的那張。在 palvr_submit_on_present 之前呼叫。
void palvr_submit_set_repeated(bool repeated);
// 繞過我們自己的 ExecuteCommandLists 掛勾。fn 可以是空的（改走虛擬表）。
void palvr_submit_set_unhooked_execute(palvr_unhooked_execute_fn fn);
// level：0=info、1=warn、2=error。text 已是完整的一行（含 [VIPLE-PALVR-SUBMIT]）。
void palvr_submit_log(int level, const char* text);
