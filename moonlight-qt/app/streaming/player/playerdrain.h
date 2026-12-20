// 排空解碼器（送入 nullptr 封包）時的錯誤重試上限判斷。
// header-only，只用標準函式庫，供 mediapipeline.cpp 與單元測試共用。

#pragma once

namespace playerdrain {

constexpr int kMaxDrainRetries = 64;

enum class Action {
    Retry,
    TreatAsEof,
};

struct Tracker {
    int errors = 0;     // 排空期間遇到的真正錯誤次數（送出失敗或 receive 回非 EOF/EAGAIN 錯誤）
    int eagainRun = 0;  // 排空期間連續沒有進展的 EAGAIN 次數

    // 送出 nullptr 封包本身失敗（非 EAGAIN／EOF），直接當作片尾
    Action onSendError()
    {
        errors++;
        return Action::TreatAsEof;
    }

    // receive 回非 EOF／EAGAIN 的錯誤：累計最多 kMaxDrainRetries 次（不隨收到幀重置，確保終止）
    Action onReceiveError()
    {
        errors++;
        return errors >= kMaxDrainRetries ? Action::TreatAsEof : Action::Retry;
    }

    // 排空期間收到沒有進展的 EAGAIN：連續達 kMaxDrainRetries 次就放棄
    Action onEagain()
    {
        eagainRun++;
        return eagainRun >= kMaxDrainRetries ? Action::TreatAsEof : Action::Retry;
    }

    // 成功取到一幀代表仍有進展，重置連續 EAGAIN 計數
    void onFrame()
    {
        eagainRun = 0;
    }

    // 供 log 顯示：若曾出現真正錯誤回傳錯誤數，否則回傳導致放棄的連續 EAGAIN 數
    int reportedErrors() const
    {
        return errors > 0 ? errors : eagainRun;
    }
};

}  // namespace playerdrain
