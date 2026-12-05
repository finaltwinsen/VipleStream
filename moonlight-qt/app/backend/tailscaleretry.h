// §TS-RELAY（2026-12-05）：Tailscale 路徑走中繼時「多久再打洞一次」的規則，以及開場檢查要顯示哪一種畫面。
//
// 為什麼要有：12-05 使用者人在外地，路徑掉到中繼的那幾分鐘，開場檢查只顯示延遲太高；強制進入後兩端各只
// 打洞一次（restun＋disco ping），沒有等到結果，場次 6～15 秒就被中繼塞到斷線。同一條路手動在兩端重複
// restun＋ping，兩秒內就回到直連——所以要做的是「兩端同時、重複地打」，直到直連為止。
//
// 這個檔只有判斷邏輯：header-only、只用標準函式庫、時間由呼叫端傳入（毫秒，單調時鐘）。
// client（moonlight-qt/app/backend/tailscaleretry.h）與 host（Sunshine/src/tailscale_retry.h）各放一份，
// 內容必須相同（測試 moonlight-qt/tests/ts_relay/ 會比對）。restun 只是重新問 STUN、ping 只送 disco 封包，
// 兩者都不會中斷現有連線；rebind 不在這裡管（它會清掉所有 peer 的直連位址，間隔與次數照各端原本的規則）。
//
// 執行緒：這裡的類別都沒有鎖，各自只給一條執行緒用。

#pragma once

#include <cstdint>

namespace ts_retry {

// 一段連續的中繼裡，打洞的間隔（從「這一段中繼開始」起算）：
//   前 kFastWindowMs       每 kFastIntervalMs 一次（剛掉下來或剛開場：兩端的 NAT 對應都還新，最容易打通）
//   之後到 kLongAfterMs    每 kSteadyIntervalMs 一次
//   再之後                 每 kLongIntervalMs 一次（10-10 實測：打不通的時候一直打也沒用，不要洗 log）
constexpr int64_t kFastWindowMs = 30000;
constexpr int64_t kFastIntervalMs = 3000;
constexpr int64_t kSteadyIntervalMs = 10000;
constexpr int64_t kLongAfterMs = 300000;
constexpr int64_t kLongIntervalMs = 60000;
// 輪詢醒來的時刻會早晚一點：差不到這麼多就算到期
constexpr int64_t kSlackMs = 250;

inline int64_t interval_ms(int64_t relay_elapsed_ms)
{
    if (relay_elapsed_ms < kFastWindowMs) {
        return kFastIntervalMs;
    }
    if (relay_elapsed_ms < kLongAfterMs) {
        return kSteadyIntervalMs;
    }
    return kLongIntervalMs;
}

// 一段連續中繼的打洞排程。每一輪讀到路徑狀態之後呼叫 relay_seen()（中繼）或 reset()（直連、對方不見）。
class Schedule
{
public:
    // 回到直連（或不再監看）：下一次看到中繼從頭開始
    void reset()
    {
        m_Active = false;
        m_Attempts = 0;
    }

    bool active() const { return m_Active; }
    int attempts() const { return m_Attempts; }                 // 這一段中繼已經打了幾輪
    int64_t since_ms() const { return m_SinceMs; }              // 這一段中繼從什麼時候開始（active 時有效）

    int64_t elapsed_ms(int64_t now_ms) const
    {
        return (m_Active && now_ms > m_SinceMs) ? now_ms - m_SinceMs : 0;
    }

    // 這一輪讀到的是中繼。回 true＝現在要打一輪（已經記成打過，呼叫端照做就好）；false＝還沒到時間
    bool relay_seen(int64_t now_ms)
    {
        if (!m_Active) {
            m_Active = true;
            m_SinceMs = now_ms;
            m_LastMs = now_ms;
            m_Attempts = 1;
            return true;   // 第一次看到中繼的那一輪就打，不先等
        }
        if (now_ms - m_LastMs + kSlackMs < interval_ms(now_ms - m_SinceMs)) {
            return false;
        }
        m_LastMs = now_ms;
        m_Attempts++;
        return true;
    }

    // 距離下一輪還有多久（毫秒，≥0）。不在中繼上回 -1（呼叫端用自己的輪詢週期）
    int64_t next_delay_ms(int64_t now_ms) const
    {
        if (!m_Active) {
            return -1;
        }
        const int64_t due = m_LastMs + interval_ms(now_ms - m_SinceMs);
        return due > now_ms ? due - now_ms : 0;
    }

private:
    bool m_Active = false;
    int64_t m_SinceMs = 0;
    int64_t m_LastMs = 0;
    int m_Attempts = 0;
};

// 最短間隔的閘門：host 的「請你也對我打洞」端點用，擋掉過密的請求
class RateGate
{
public:
    explicit RateGate(int64_t min_gap_ms = 2000)
        : m_MinGapMs(min_gap_ms)
    {
    }

    // 回 true＝放行（並記下時刻）
    bool allow(int64_t now_ms)
    {
        if (m_Have && now_ms - m_LastMs < m_MinGapMs) {
            m_Denied++;
            return false;
        }
        m_Have = true;
        m_LastMs = now_ms;
        return true;
    }

    int denied() const { return m_Denied; }

private:
    int64_t m_MinGapMs;
    int64_t m_LastMs = 0;
    bool m_Have = false;
    int m_Denied = 0;
};

// ---- 開場檢查（§VR-PREFLIGHT）量到往返太慢之後，畫面要顯示什麼 ----

enum class Path {
    Unknown = 0,   // 不是 Tailscale 位址、還沒讀到狀態、讀不到
    Direct = 1,
    Relay = 2,     // DERP 中繼或 UDP peer relay
};

enum class View {
    None = 0,       // 不知道路徑：照原本的畫面（延遲太高）
    Punching = 1,   // 在中繼上、正在打洞：顯示「正在建立直接連線…」，還不給「仍要開始」
    Relay = 2,      // 打了 kPunchShowMs 還是中繼：顯示原本的選項，文字說明目前經由中繼（背景繼續打）
    Direct = 3,     // 已經直連（往返還是太慢的話就真的是線路慢）
};

// 「正在建立直接連線…」最多顯示多久（從第一次看到中繼起算）
constexpr int64_t kPunchShowMs = 25000;

class PreflightPunch
{
public:
    // 開場檢查判定太慢、開始監看路徑
    void begin(int64_t now_ms)
    {
        *this = PreflightPunch();
        m_Started = true;
        m_BeginMs = now_ms;
    }

    void end() { *this = PreflightPunch(); }

    bool started() const { return m_Started; }
    Path path() const { return m_Path; }
    int host_requests() const { return m_HostRequests; }

    // 交進目前的路徑狀態。回 true＝這一刻剛從中繼變成直連：呼叫端馬上重量一次往返，夠快一次就開始
    bool on_path(int64_t now_ms, Path p)
    {
        if (!m_Started) {
            return false;
        }
        const Path prev = m_Path;
        m_Path = p;
        if (p == Path::Relay) {
            if (!m_SawRelay) {
                m_SawRelay = true;
                m_RelaySinceMs = now_ms;
            }
            return false;
        }
        if (p == Path::Direct) {
            m_HostSchedule.reset();
            return prev != Path::Direct && m_SawRelay;   // 中間夾著一輪讀不到（Unknown）也算
        }
        return false;
    }

    // 曾經在中繼上、現在是直連：往返夠快一次就可以開始（不必連續三次）
    bool recovered() const { return m_Started && m_SawRelay && m_Path == Path::Direct; }

    View view(int64_t now_ms) const
    {
        if (!m_Started) {
            return View::None;
        }
        switch (m_Path) {
        case Path::Direct:
            return View::Direct;
        case Path::Relay:
            return (now_ms - m_RelaySinceMs < kPunchShowMs) ? View::Punching : View::Relay;
        case Path::Unknown:
            break;
        }
        return View::None;
    }

    // 在中繼上時：現在要不要請 host 那一端也打一輪（間隔同 Schedule）
    bool host_punch_due(int64_t now_ms)
    {
        if (!m_Started || m_Path != Path::Relay) {
            return false;
        }
        if (!m_HostSchedule.relay_seen(now_ms)) {
            return false;
        }
        m_HostRequests++;
        return true;
    }

private:
    bool m_Started = false;
    int64_t m_BeginMs = 0;
    Path m_Path = Path::Unknown;
    bool m_SawRelay = false;
    int64_t m_RelaySinceMs = 0;
    Schedule m_HostSchedule;
    int m_HostRequests = 0;
};

}  // namespace ts_retry
