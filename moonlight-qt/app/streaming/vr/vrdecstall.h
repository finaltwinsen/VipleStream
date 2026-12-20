/**
 * @file streaming/vr/vrdecstall.h
 * @brief §VR-DEC-STALL：解碼器卡住之後丟掉堆積、直接等關鍵幀（純邏輯，不依賴 Qt／OpenXR／common-c，可獨立測試）。
 *
 * 2026-12-07 配戴（AV1、頭盔 iris av1_v4l2m2m、4320x2160@144）：解碼器偶爾在某一張卡約 199 ms，最後吐空 buffer
 * 吞掉那一張。這段時間解碼執行緒卡在驅動呼叫裡，後面到的幀全堆在 common-c 的解碼佇列（`[VIPLE-DEC-DEPTH]
 * queueDepth=0`＝不在解碼器裡）。解碼器恢復之後，既有的輸出核對（§VR-AV1-LOSS）報 LOSS、停送新幀，但已經堆著的
 * 約 30 張照樣用解碼速度（約 4 ms／張）一口氣解完再顯示——使用者看到「頓一下、接著快轉」，畫面延遲 200 ms 追回來。
 *
 * 這裡在解碼器交出卡住之後的第一張時判斷：解碼器手上有幀、卻超過門檻沒有任何輸出，而且後面還堆著幾張沒送進去的
 * → 呼叫端回報 LOSS（若輸出核對這一步還沒報）、下一張不送進解碼器而回 DR_NEED_IDR（common-c 清掉佇列、等 IDR）。
 * 卡住的時間不變，恢復後畫面直接跳到關鍵幀（現在），不再追趕舊畫面。
 *
 * 不判斷的情況：
 *  - 這個解碼器實例出第一張之後的暖機期、輸出尺寸變了之後的暖機期（開場與解析度變更的正常抖動）。
 *  - 剛解出的是關鍵幀（大張、解得慢是正常的；而且丟掉它後面的幀只會再要一張關鍵幀）。
 *  - 冷卻期內（避免解碼器長期偏慢時變成連續要關鍵幀）。
 *  - 後面沒有堆積（沒有東西可以丟；例如網路空檔之後一次到很多張是排在解碼器「之前」，解碼器自己沒有卡住）。
 *
 * VrDecStall 只在解碼執行緒使用，不加鎖。時間一律是微秒（同一個單調時鐘）。
 *
 * VrDecStallStats（§VR-AV1-DEFAULT，2026-12-17）：這一場卡了幾次、最近一次多久前。卡住的根因在頭盔的解碼器、這裡處理不了，
 * 而 AV1 現在是一張卡的 VR 的預設，所以要讓使用者看得到（頭盔的「串流狀態」面板）。VrDecStall 跟著解碼執行緒走，
 * 解碼器中途重建就歸零，因此另外記一份整場的，任何執行緒都可以讀。
 */
#pragma once

#include <cstdint>
#include <mutex>

class VrDecStall {
public:
    /// 門檻下限：AV1 在頭盔平常 3.5～5 ms 一張，30 ms 已是 6 倍以上
    static constexpr uint64_t kMinThresholdUs = 30000;
    /// 門檻至少幾個幀週期（低幀率時跟著放寬）
    static constexpr uint64_t kThresholdPeriods = 4;
    /// 後面至少要有幾張沒送進去的幀才處理（少於這個數，丟掉也省不了什麼，還要多等一張關鍵幀）
    static constexpr int kMinBacklog = 2;
    /// 開場、尺寸變更之後的暖機期
    static constexpr uint64_t kWarmupUs = 3000000;
    /// 觸發之後多久內不再觸發
    static constexpr uint64_t kCooldownUs = 2000000;

    struct Decision {
        bool flush = false;       ///< 要丟掉堆積、等關鍵幀
        uint64_t stallUs = 0;     ///< 解碼器手上有幀卻沒有輸出的時間（這一張出來為止）
        uint64_t thresholdUs = 0; ///< 這次用的門檻
    };

    /// enabled＝這個解碼器要不要做（呼叫端決定：VR 場次＋AV1＋v4l2m2m）；fps＝串流幀率（0＝未知，用 60）
    void configure(bool enabled, uint32_t fps)
    {
        m_Enabled = enabled;
        const uint64_t periodUs = 1000000ull / (fps > 0 ? fps : 60u);
        const uint64_t byPeriods = kThresholdPeriods * periodUs;
        m_ThresholdUs = byPeriods > kMinThresholdUs ? byPeriods : kMinThresholdUs;
    }

    bool enabled() const { return m_Enabled; }
    uint64_t thresholdUs() const { return m_ThresholdUs; }
    uint32_t triggers() const { return m_Triggers; }

    /// 一張幀真的送進解碼器了。decoderWasEmpty＝送之前解碼器手上沒有幀（從這一刻起解碼器「有事做」）。
    /// nowUs 用送之前的時刻：卡在送出這一步本身也要算進去
    void onSubmit(uint64_t nowUs, bool decoderWasEmpty)
    {
        if (decoderWasEmpty) {
            m_BusySinceUs = nowUs;
        }
    }

    /// 解碼器交出一張。pendingQueued＝common-c 佇列裡還沒送進解碼器的幀數；isKeyframe＝這一張是關鍵幀；
    /// width／height＝解碼器輸出的尺寸；externalCooldown＝雙眼共用冷卻時由外層控制
    Decision onOutput(uint64_t nowUs, int pendingQueued, bool isKeyframe, int width, int height,
                      bool externalCooldown = false)
    {
        Decision d;
        d.thresholdUs = m_ThresholdUs;
        // 卡住多久＝從「解碼器有事做」或上一張輸出（較晚的那個）到現在
        const uint64_t sinceUs = m_BusySinceUs > m_LastOutputUs ? m_BusySinceUs : m_LastOutputUs;
        d.stallUs = (sinceUs != 0 && nowUs > sinceUs) ? nowUs - sinceUs : 0;
        m_LastOutputUs = nowUs;

        if (m_WarmupStartUs == 0 || width != m_Width || height != m_Height) {
            // 第一張輸出，或尺寸變了：重新暖機
            m_WarmupStartUs = nowUs;
            m_Width = width;
            m_Height = height;
            return d;
        }
        if (!m_Enabled || isKeyframe || externalCooldown) {
            return d;
        }
        if (nowUs - m_WarmupStartUs < kWarmupUs) {
            return d;
        }
        if (m_LastTriggerUs != 0 && nowUs - m_LastTriggerUs < kCooldownUs) {
            return d;
        }
        if (d.stallUs < m_ThresholdUs || pendingQueued < kMinBacklog) {
            return d;
        }
        d.flush = true;
        m_LastTriggerUs = nowUs;
        m_Triggers++;
        return d;
    }

private:
    bool m_Enabled = false;
    uint64_t m_ThresholdUs = kMinThresholdUs;
    uint64_t m_BusySinceUs = 0;
    uint64_t m_LastOutputUs = 0;
    uint64_t m_WarmupStartUs = 0;
    uint64_t m_LastTriggerUs = 0;
    int m_Width = 0;
    int m_Height = 0;
    uint32_t m_Triggers = 0;
};

/// §VR-DUAL-AV1：雙眼解碼器的卡住偵測（左右眼各自追蹤，共用冷卻避免同一張兩眼重複觸發）
class VrDualDecStall {
public:
    struct Decision {
        bool flush = false;
        int eye = -1;
        uint64_t stallUs = 0;
        uint64_t thresholdUs = VrDecStall::kMinThresholdUs;
    };

    void configure(bool enabled, uint32_t fps)
    {
        m_Enabled = enabled;
        m_LastTriggerUs = 0;
        m_Triggers = 0;
        for (VrDecStall& e : m_Eyes) {
            e.configure(enabled, fps);
        }
    }

    bool enabled() const { return m_Enabled; }
    uint64_t thresholdUs() const { return m_Eyes[0].thresholdUs(); }
    uint32_t triggers() const { return m_Triggers; }

    void onSubmit(int eye, uint64_t nowUs, bool decoderWasEmpty)
    {
        if (eye < 0 || eye > 1) {
            return;
        }
        m_Eyes[eye].onSubmit(nowUs, decoderWasEmpty);
    }

    Decision onOutput(int eye, uint64_t nowUs, int pendingQueued, bool isKeyframe, int width, int height)
    {
        Decision out;
        if (eye < 0 || eye > 1) {
            return out;
        }
        out.thresholdUs = m_Eyes[eye].thresholdUs();
        const bool inCooldown = m_LastTriggerUs != 0 &&
                                (nowUs < m_LastTriggerUs || nowUs - m_LastTriggerUs < VrDecStall::kCooldownUs);
        const VrDecStall::Decision d = m_Eyes[eye].onOutput(nowUs, pendingQueued, isKeyframe, width, height, inCooldown);
        out.stallUs = d.stallUs;
        out.thresholdUs = d.thresholdUs;
        if (d.flush) {
            out.flush = true;
            out.eye = eye;
            m_LastTriggerUs = nowUs;
            m_Triggers++;
        }
        return out;
    }

private:
    bool m_Enabled = false;
    VrDecStall m_Eyes[2];
    uint64_t m_LastTriggerUs = 0;
    uint32_t m_Triggers = 0;
};

/// 整場的解碼器卡住統計。一次＝VrDecStall 判定要丟掉堆積的那一次（沒有輸出超過門檻、後面堆著至少 kMinBacklog 張；
/// 暖機期、關鍵幀、冷卻期內的不算），也就是 log 的 `[VIPLE-VR-LOSS] decoder stall: no output for …`。
/// 寫入很少（卡住才寫），讀取約每秒一次，用一把鎖就好；now 由呼叫端傳同一個時鐘（client 用 LiGetMicroseconds()）
class VrDecStallStats {
public:
    struct Snapshot {
        bool monitored = false;    ///< 這一場的解碼器有在偵測（VR＋AV1＋v4l2m2m，也就是頭盔）；false 時 count 的 0 不代表「沒卡」
        uint32_t count = 0;        ///< 這一場卡了幾次
        uint32_t lastMs = 0;       ///< 最近一次卡了多久（毫秒）
        uint32_t longestMs = 0;    ///< 最長的一次（毫秒）
        uint64_t sinceLastUs = 0;  ///< 最近一次結束到現在多久（count 是 0 時沒有意義，填 0）
    };

    /// 新的一場（Session::initialize()）。解碼器中途重建不要呼叫
    static void beginSession()
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        s_Monitored = false;
        s_Count = 0;
        s_LastMs = 0;
        s_LongestMs = 0;
        s_LastAtUs = 0;
    }

    /// 解碼執行緒開始時：這個解碼器有沒有在偵測
    static void setMonitored(bool monitored)
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        s_Monitored = monitored;
    }

    /// 卡住一次（nowUs＝恢復輸出的時刻）；回傳這一場的累計次數
    static uint32_t note(uint64_t nowUs, uint64_t stallUs)
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        s_Count++;
        s_LastAtUs = nowUs;
        s_LastMs = (uint32_t)(stallUs / 1000);
        if (s_LastMs > s_LongestMs) {
            s_LongestMs = s_LastMs;
        }
        return s_Count;
    }

    /// 任何執行緒都可以呼叫
    static Snapshot read(uint64_t nowUs)
    {
        std::lock_guard<std::mutex> lock(s_Lock);
        Snapshot s;
        s.monitored = s_Monitored;
        s.count = s_Count;
        s.lastMs = s_LastMs;
        s.longestMs = s_LongestMs;
        s.sinceLastUs = s_Count != 0 && nowUs > s_LastAtUs ? nowUs - s_LastAtUs : 0;
        return s;
    }

private:
    static inline std::mutex s_Lock;
    static inline bool s_Monitored = false;
    static inline uint32_t s_Count = 0;
    static inline uint32_t s_LastMs = 0;
    static inline uint32_t s_LongestMs = 0;
    static inline uint64_t s_LastAtUs = 0;
};
