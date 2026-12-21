#pragma once

// §DEC-ABANDON-EXIT：硬體解碼執行緒卡住被放生後，Pacer 拆解與行程離開的決策。
// 純 C++17 邏輯，不依賴 Qt／SDL／FFmpeg／Windows（tests/dec_abandon_policy 單獨編譯）。

#include <cstdint>

namespace DecAbandonPolicy {

enum class PacerTeardownAction {
    NormalDelete = 0,          // 正常路徑：直接 delete m_Pacer
    StopWithTimeoutAndLeak = 1,// 已放生但不在 Pacer 內：限時停止執行緒，不 delete（避免死鎖在 m_ContextLock）
    DetachAndLeak = 2,         // 已放生且卡在 Pacer::submitFrame 內：不可拿佇列鎖、直接斷開擁有者並漏掉
};

enum class ProcessExitAction {
    NormalReturn = 0,   // 沒有放生過：照原本的 return 流程
    FastExit = 1,       // 非 Windows 且有放生過：std::_Exit 跳過 atexit 與靜態解構
    TerminateSelf = 2,  // Windows 且有放生過：TerminateProcess 連 ExitProcess／驅動 DllMain 一起跳過
};

// Pacer 在解碼執行緒被放生時最多等多久讓 vsync／render 執行緒自行結束
constexpr int kPacerAbandonStopTimeoutMs = 500;

inline PacerTeardownAction decidePacerTeardown(bool decoderAbandoned, bool stuckInPacer)
{
    if (!decoderAbandoned) {
        return PacerTeardownAction::NormalDelete;
    }
    if (stuckInPacer) {
        return PacerTeardownAction::DetachAndLeak;
    }
    return PacerTeardownAction::StopWithTimeoutAndLeak;
}

inline ProcessExitAction decideProcessExit(uint32_t abandonedDecoderCount, bool isWindows)
{
    if (abandonedDecoderCount == 0) {
        return ProcessExitAction::NormalReturn;
    }
    return isWindows ? ProcessExitAction::TerminateSelf : ProcessExitAction::FastExit;
}

inline bool shouldSkipTeardown(ProcessExitAction action)
{
    return action != ProcessExitAction::NormalReturn;
}

}  // namespace DecAbandonPolicy
