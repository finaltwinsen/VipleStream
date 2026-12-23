/**
 * @file streaming/vr/vrdechang.h
 * @brief §VR-DEC-HANG：頭盔的解碼器長時間沒有進展時重建（純邏輯，不依賴 Qt／SDL／common-c，可獨立測試）。
 *
 * 頭盔的 AV1 解碼器偶爾在某一張卡約 205 ms 再自己恢復（§VR-DEC-STALL 處理恢復之後的堆積）。這裡管的是「不會自己恢復」：
 *   (a) 卡在驅動裡：單一次 FFmpeg 呼叫（送封包或收幀）超過 kHangUs 沒有回來；
 *   (b) 吃得下、吐不出：上一張輸出之後又送了 kMinSent 張以上，從第一張送進去算起超過 kHangUs 一張都沒出來。
 * 成立就重建解碼器並要關鍵幀（走既有的 SDL_RENDER_DEVICE_RESET）。
 *
 * 門檻 800 ms＝實測最長自行恢復時間（205 ms）的四倍左右，那種短卡不會觸發。解碼器還沒出過第一張時（硬體初始化、
 * 開場的關鍵幀還沒到）放寬到 3 秒；開場卡在送封包另有 §DEC-STUCK-RESET 的 1.5 秒。
 * 冷卻：兩次重建至少隔 kRetryGapUs。解碼器一直壞的時候，重建救不回來，連續重建只會讓畫面更糟。
 *
 * 另外不論有沒有到重建的門檻，超過 kReportUs 才回來的每一次都回報一筆（卡多久、單次呼叫最久、期間送了幾張），
 * 用來統計短卡的發生率：VrDecStall 只算「後面有堆積、不是關鍵幀、不在冷卻期」的那些。
 *
 * onSubmit／onOutput 只在解碼執行緒呼叫，poll 在看門狗執行緒；跨執行緒讀的欄位是 atomic，讀到舊值最多晚一輪判斷。
 * 時間一律是微秒（同一個單調時鐘）。
 */
#pragma once

#include <atomic>
#include <cstdint>

class VrDecHang {
public:
    static constexpr uint64_t kHangUs = 800000;
    static constexpr uint64_t kFirstOutputUs = 3000000;
    static constexpr uint32_t kMinSent = 12;  ///< 和 VrDecodeVerify::kStallFrames 相同：它先回報 LOSS、要關鍵幀，還是沒有輸出才輪到重建
    static constexpr uint64_t kRetryGapUs = 10000000;
    static constexpr uint64_t kReportUs = 100000;
    static constexpr uint32_t kReportMinSent = 3;

    enum class Verdict {
        Ok,
        Rebuild,
        Cooldown,  ///< 條件成立，但離上一次重建太近
    };

    struct Poll {
        Verdict verdict = Verdict::Ok;
        bool inCall = false;     ///< true＝(a) 卡在單一次呼叫裡；false＝(b)
        uint64_t stallUs = 0;
        uint32_t sent = 0;       ///< 上一張輸出之後送進去幾張（卡住的那一次呼叫不算）
    };

    struct Recovered {
        bool report = false;
        uint64_t stallUs = 0;        ///< 上一張輸出之後送的第一張，到這一張輸出
        uint64_t longestCallUs = 0;  ///< 這段期間單一次送封包最久多久（接近 stallUs＝整段卡在驅動裡）
        uint32_t sent = 0;
    };

    void configure(bool enabled)
    {
        m_AnyOutput.store(false);
        m_FirstSentUs.store(0);
        m_Sent.store(0);
        m_LongestCallUs = 0;
        m_Enabled.store(enabled);
    }

    bool enabled() const { return m_Enabled.load(); }

    /// 一張幀送進去了（startUs／endUs＝那一次送出的前後）。解碼執行緒
    void onSubmit(uint64_t startUs, uint64_t endUs)
    {
        const uint64_t callUs = endUs > startUs ? endUs - startUs : 0;
        if (callUs > m_LongestCallUs) {
            m_LongestCallUs = callUs;
        }
        if (m_Sent.load() == 0) {
            m_FirstSentUs.store(startUs);  // 先寫時刻再加張數：poll 看到張數時時刻一定是新的
        }
        m_Sent.fetch_add(1);
    }

    /// 解碼器交出一張（不論這一張最後有沒有拿去顯示）。解碼執行緒
    Recovered onOutput(uint64_t nowUs)
    {
        Recovered r;
        const uint64_t first = m_FirstSentUs.load();
        r.sent = m_Sent.load();
        r.longestCallUs = m_LongestCallUs;
        r.stallUs = r.sent > 0 && nowUs > first ? nowUs - first : 0;
        // 只有一兩張、而且沒有哪一次呼叫卡住：多半是吞掉一張之後網路空了一段，不是解碼器卡住
        r.report = m_Enabled.load() && m_AnyOutput.load() && r.stallUs >= kReportUs &&
                   (r.longestCallUs >= kReportUs || r.sent >= kReportMinSent);
        m_Sent.store(0);
        m_LongestCallUs = 0;
        m_AnyOutput.store(true);
        return r;
    }

    /**
     * @brief 看門狗執行緒定時呼叫。
     * @param inCallUs 解碼執行緒現在這一次 FFmpeg 呼叫已經多久（不在呼叫裡＝0）。
     * @param lastRebuildUs 上一次要求重建的時刻（整個行程共用；0＝沒有過）。
     */
    Poll poll(uint64_t nowUs, uint64_t inCallUs, uint64_t lastRebuildUs) const
    {
        Poll p;
        if (!m_Enabled.load()) {
            return p;
        }
        const uint64_t limitUs = m_AnyOutput.load() ? kHangUs : kFirstOutputUs;
        p.sent = m_Sent.load();
        if (inCallUs >= limitUs) {
            p.inCall = true;
            p.stallUs = inCallUs;
        }
        else {
            const uint64_t first = m_FirstSentUs.load();
            if (p.sent < kMinSent || nowUs <= first || nowUs - first < limitUs) {
                return p;
            }
            p.stallUs = nowUs - first;
        }
        const bool tooSoon = lastRebuildUs != 0 && nowUs > lastRebuildUs && nowUs - lastRebuildUs < kRetryGapUs;
        p.verdict = tooSoon ? Verdict::Cooldown : Verdict::Rebuild;
        return p;
    }

private:
    std::atomic<bool> m_Enabled {false};
    std::atomic<bool> m_AnyOutput {false};
    std::atomic<uint64_t> m_FirstSentUs {0};
    std::atomic<uint32_t> m_Sent {0};
    uint64_t m_LongestCallUs = 0;  ///< 解碼執行緒專用
};

/// 整場的統計（解碼器中途重建不歸零）。任何執行緒都可以呼叫
class VrDecHangStats {
public:
    static void beginSession()
    {
        s_SelfRecovered.store(0);
        s_Rebuilds.store(0);
        s_LongestMs.store(0);
        s_RebuildAskedUs.store(0);
    }
    /// 自己回來一次；回傳這一場累計幾次
    static uint32_t noteSelfRecovered(uint64_t stallUs)
    {
        noteLongest(stallUs);
        return s_SelfRecovered.fetch_add(1) + 1;
    }
    /// 要求重建一次；回傳這一場累計幾次
    static uint32_t noteRebuild(uint64_t nowUs, uint64_t stallUs)
    {
        noteLongest(stallUs);
        s_RebuildAskedUs.store(nowUs);
        return s_Rebuilds.fetch_add(1) + 1;
    }
    /// 新解碼器出第一張時取走上一次要求重建的時刻（0＝不是重建後的第一張）
    static uint64_t takeRebuildAsked() { return s_RebuildAskedUs.exchange(0); }
    static uint32_t selfRecovered() { return s_SelfRecovered.load(); }
    static uint32_t rebuilds() { return s_Rebuilds.load(); }
    static uint32_t longestMs() { return s_LongestMs.load(); }

private:
    static void noteLongest(uint64_t stallUs)
    {
        const uint32_t ms = (uint32_t)(stallUs / 1000);
        uint32_t prev = s_LongestMs.load();
        while (ms > prev && !s_LongestMs.compare_exchange_weak(prev, ms)) {
        }
    }
    static inline std::atomic<uint32_t> s_SelfRecovered {0};
    static inline std::atomic<uint32_t> s_Rebuilds {0};
    static inline std::atomic<uint32_t> s_LongestMs {0};
    static inline std::atomic<uint64_t> s_RebuildAskedUs {0};
};
