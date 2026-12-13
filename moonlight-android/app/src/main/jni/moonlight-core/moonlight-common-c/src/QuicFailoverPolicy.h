#pragma once

// §REVIEW-1213 H25：MP-QUIC failover 的「促升哪個 slot 要記成 failover」規則。
//
// slot 0 是 preferred primary。primary 曾故障、恢復後以 standby 身份等待
// REGAIN；此時若正在載流的路徑（例如 slot 1）也故障，failover 可能把
// slot 0 促升回 available。這不是 failover，而是 primary 回歸：
//   - 不可把 failoverPromotedSlot 設成 0。否則下一輪 slot 0 的
//     §Q-FALSE-POSITIVE-FAILBACK 會把「被促升的 slot 0」也就是自己
//     降回 backup，沒有其他可用路徑時影像停 0.5 秒以上、路徑來回切。
//   - 也不可沿用舊值（剛死掉那條路徑的 slot），否則 FALSE-POSITIVE
//     區塊會去「降級」那條已經死掉的路徑、並讓 quicIsFailoverActive()
//     繼續回 1。
// 所以促升 slot 0 時一律清成 -1（無 failover）。
// §Q-DYN-STANDBY-ALIVE 早就是同樣規則（i > 0 才記錄）。

// 促升 slot `promotedSlot` 之後，failoverPromotedSlot 應該是多少。
static inline int quicFailoverSlotAfterPromote(int promotedSlot)
{
    return (promotedSlot > 0) ? promotedSlot : -1;
}

// §Q-FALSE-POSITIVE-FAILBACK：slot 0 健康時，要不要把 failoverPromotedSlot
// 指的路徑降回 backup。slot 0 自己、或超出範圍的值只清狀態、不降級。
static inline int quicFalsePositiveShouldDemote(int failoverSlot, int subflowCount)
{
    return failoverSlot > 0 && failoverSlot < subflowCount;
}
