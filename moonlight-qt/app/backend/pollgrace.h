// 輪詢執行緒從影片或串流恢復後的離線寬限判斷（純邏輯）。
// header-only，不依賴 Qt，供 computermanager.cpp 與單元測試共用。

#pragma once

#include <cstdint>

namespace pollgrace {

constexpr int kMaxFailures = 2;
constexpr int64_t kWindowMs = 20000;
constexpr unsigned long kRetryIntervalMs = 1000;

// 輪詢剛恢復時，原本上線的主機在第一次成功前若短暫逾時，先維持上線狀態以避免介面誤跳回清單。
inline bool shouldKeepOnline(bool neverSucceeded, int failedRounds, int64_t elapsedMs, bool startedOnline)
{
    return startedOnline &&
           neverSucceeded &&
           failedRounds > 0 &&
           failedRounds <= kMaxFailures &&
           elapsedMs >= 0 &&
           elapsedMs <= kWindowMs;
}

}  // namespace pollgrace
