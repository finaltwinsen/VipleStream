#pragma once

// §STARTUP-SUM（2026-12-13）：每場收場印一行開場各階段的耗時與 IDR 次數。
// 12-12 匿名 log 分析：[VIPLE-STARTUP] 每場 25–121 行，卻沒有一行彙總，IDR 次數也不在 digest 裡，
// 「開場要多久、卡在哪一段、整場要了幾次 IDR」只能人工逐行相減。
//
// 時間點都是 steady clock 的毫秒（和 [VIPLE-STARTUP] t= 同一個時鐘）。每個時間點只記第一次
// （串流中重建解碼器、再收到 IDR 都不會蓋掉開場的值）。各執行緒都可能寫：initialize／exec 在主執行緒，
// launch 與連線階段在連線執行緒，IDR 在解碼執行緒，所以全部用原子變數。
// 一次只有一場串流（Session::s_ActiveSessionSemaphore），用一份行程層級的實例。
//
// 純邏輯，不依賴 Qt／SDL，單元測試在 moonlight-qt/tests/startup_summary。

#include <atomic>
#include <cstdio>
#include <string>

namespace StartupSummary {

enum Mark {
    InitBegin = 0,   // Session::initialize() 開始
    InitDone,        // initialize() 結束（成功）
    LaunchRequest,   // /launch 或 /resume 送出
    LaunchReply,     // host 回應
    FirstStage,      // LiStartConnection 的第一個階段開始
    ConnReturned,    // LiStartConnection 回來
    ExecBegin,       // 回到主執行緒、開始建視窗
    DecoderReady,    // 解碼器建好、要了 IDR
    FirstIdr,        // 收到第一個 IDR
    MarkCount
};

class Timeline {
public:
    Timeline() { reset(); }

    void reset()
    {
        for (auto& t : m_T) {
            t.store(-1, std::memory_order_relaxed);
        }
        m_IdrFrames.store(0, std::memory_order_relaxed);
    }

    // 只記第一次；ms < 0 不收
    void mark(Mark m, long long ms)
    {
        if (m < 0 || m >= MarkCount || ms < 0) {
            return;
        }
        long long expected = -1;
        m_T[m].compare_exchange_strong(expected, ms, std::memory_order_acq_rel);
    }

    long long at(Mark m) const
    {
        if (m < 0 || m >= MarkCount) {
            return -1;
        }
        return m_T[m].load(std::memory_order_acquire);
    }

    void countIdrFrame(long long ms)
    {
        m_IdrFrames.fetch_add(1, std::memory_order_relaxed);
        mark(FirstIdr, ms);
    }

    int idrFrames() const { return m_IdrFrames.load(std::memory_order_relaxed); }

private:
    std::atomic<long long> m_T[MarkCount];
    std::atomic<int> m_IdrFrames;
};

// 兩點都有、而且沒有倒退才算；否則 -1
inline long long span(const Timeline& t, Mark from, Mark to)
{
    const long long a = t.at(from);
    const long long b = t.at(to);
    if (a < 0 || b < 0 || b < a) {
        return -1;
    }
    return b - a;
}

inline void appendField(std::string& out, const char* name, long long v)
{
    char buf[64];
    if (v < 0) {
        std::snprintf(buf, sizeof(buf), " %s=-", name);
    }
    else {
        std::snprintf(buf, sizeof(buf), " %s=%lld", name, v);
    }
    out += buf;
}

// 一行摘要（不含標籤與場次識別碼）：
//   init     ＝initialize（XR bring-up、解碼器探測、音訊測試）
//   launch   ＝/launch 來回（VR 時含 host 的編排器）
//   connect  ＝LiStartConnection（RTSP、控制、影音串流建立）
//   window   ＝回主執行緒到解碼器建好
//   firstIdr ＝解碼器建好到收到第一個 IDR
//   total    ＝initialize 開始到第一個 IDR（沒收到 IDR 時為 -）
//   idrReq   ＝common-c 這一場要過幾次 IDR（-1＝拿不到）；idrRecv＝解碼器收到幾個 IDR
inline std::string format(const Timeline& t, int idrRequests)
{
    std::string out;
    out.reserve(160);
    appendField(out, "init", span(t, InitBegin, InitDone));
    appendField(out, "launch", span(t, LaunchRequest, LaunchReply));
    appendField(out, "connect", span(t, FirstStage, ConnReturned));
    appendField(out, "window", span(t, ExecBegin, DecoderReady));
    appendField(out, "firstIdr", span(t, DecoderReady, FirstIdr));
    appendField(out, "total", span(t, InitBegin, FirstIdr));
    appendField(out, "idrReq", idrRequests < 0 ? -1 : idrRequests);
    appendField(out, "idrRecv", t.idrFrames());
    // 開頭的空白拿掉
    if (!out.empty() && out[0] == ' ') {
        out.erase(0, 1);
    }
    return out;
}

// 行程層級的實例（一次只有一場串流）
inline Timeline& current()
{
    static Timeline s_Timeline;
    return s_Timeline;
}

} // namespace StartupSummary
