// VipleStream §FRUC-RGB-SWAP：Vulkan 補幀的兩張 RGB 暫存輪替。純邏輯，不依賴 Qt／SDL／Vulkan，
// 單元測試在 moonlight-qt/tests/fruc_rgb_swap。
//
// 以前是固定的 curr 與 prev 兩張：每張 Stage 0 寫 curr，srv_warp 讀 prev／curr，最後把整張
// curr 複製成 prev。改成兩張輪替後，每張真的跑完補幀鏈就換另一張當下一張的 curr；這一張的
// curr 自然成為下一張的 prev，不必再複製。直接顯示或跳過的路徑不可以讓「上一張」悄悄指到
// 兩張以前的內容：沒有走完補幀鏈就直接顯示時，下一張要把 prev 指成自己的 curr（重複這一張），
// 這就是原本 m_FrucPrevStale 的規則。
#pragma once

#include <cstdint>

namespace FrucRgbSwap {

inline constexpr int kBufferCount = 2;

// 這一張真實畫面要用的兩張緩衝角色。
struct Roles {
    int  curr      = 0;     // Stage 0 寫入、真實幀顯示與快速放大讀的緩衝
    int  prev      = 1;     // srv_warp 當「上一張」讀的緩衝
    bool prevStale = true;  // true 時 prev 與 curr 是同一張（沒有可用的上一張，等於重複這一張）
};

struct State {
    int  nextCurr  = 0;     // 下一個走補幀鏈的真實畫面要寫哪一張
    bool prevStale = true;  // 還沒有走完補幀鏈的上一張；第一張也算 stale，避免信心不足時讀未初始化資料

    Roles roles() const
    {
        Roles r;
        r.curr      = nextCurr;
        r.prev      = prevStale ? nextCurr : (1 - nextCurr);
        r.prevStale = prevStale;
        return r;
    }

    // 這張真的跑了 Stage 0 與 srv_warp（不論最後送出幾張補幀、是不是低信心重複幀）：
    // 這一張的 curr 成為下一張的 prev，下一張寫另一張。
    void commitChain()
    {
        nextCurr  = 1 - nextCurr;
        prevStale = false;
    }

    // 直接顯示真幀（停補、補不了改收完整幀率、使用者關掉）：不經過補幀鏈，下次恢復時舊畫面不可當上一張。
    void directDisplay()
    {
        prevStale = true;
    }

    // 最小化／還原：最小化期間沒有補幀，還原後第一張照 stale 處理。
    void hidden()
    {
        prevStale = true;
    }

    // 這張被丟掉（節流、尺寸不符、整幀跳過）：沒有 GPU 寫入也沒有呈現，索引與 stale 都不動。
    void skipped() {}

    void reset()
    {
        nextCurr  = 0;
        prevStale = true;
    }
};

} // namespace FrucRgbSwap
