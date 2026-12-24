// §VIPLE-2D-PERF：把每張真實畫面的收到時間從解碼帶到 Pacer 呈現回呼（純邏輯，不依賴 Qt／SDL／FFmpeg）。
// 固定大小的槽位表；呼叫端把回傳的 token 放在 AVFrame::opaque，呈現時用同一個 token 與 pts 取回。
// 補幀產生的畫面沒有 token（opaque 為空）或 pts 對不上，取不到就回 0，讓統計維持 n/a。
#pragma once

#include <cstdint>
#include <mutex>

namespace FrameRecvTable {

constexpr uint32_t kCapacity = 64;

// 收到時間換算成毫秒；查不到（recvUs == 0）或時鐘倒退回 -1，代表 n/a。
inline double totalMs(uint64_t recvUs, uint64_t presentUs)
{
    if (recvUs == 0 || presentUs < recvUs) {
        return -1.0;
    }
    return static_cast<double>(presentUs - recvUs) / 1000.0;
}

class Table {
public:
    // 記下一張真實畫面的收到時間，回傳 1..kCapacity 的 token；recvUs == 0（不知道）回 0，不覆蓋舊項。
    // 表滿了就覆寫最舊的一格；那張若已丟掉就不會再被取用。
    uint32_t put(uint64_t pts, uint64_t recvUs)
    {
        if (recvUs == 0) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(m_Mutex);
        const uint32_t slot = m_Next;
        m_Next = (m_Next + 1) % kCapacity;
        m_Entries[slot].pts = pts;
        m_Entries[slot].recvUs = recvUs;
        m_Entries[slot].valid = true;
        return slot + 1;
    }

    // 以 token 與 pts 取回並消耗；對不上或已被覆寫就回 0（不猜、不拿別的幀的時間）。
    uint64_t take(uint32_t token, uint64_t pts)
    {
        if (token == 0 || token > kCapacity) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(m_Mutex);
        Entry& e = m_Entries[token - 1];
        if (!e.valid || e.pts != pts) {
            return 0;
        }
        const uint64_t recvUs = e.recvUs;
        e = Entry();
        return recvUs;
    }

    void clear()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        for (Entry& e : m_Entries) {
            e = Entry();
        }
        m_Next = 0;
    }

private:
    struct Entry {
        uint64_t pts = 0;
        uint64_t recvUs = 0;
        bool valid = false;
    };

    std::mutex m_Mutex;
    Entry m_Entries[kCapacity];
    uint32_t m_Next = 0;
};

}  // namespace FrameRecvTable
