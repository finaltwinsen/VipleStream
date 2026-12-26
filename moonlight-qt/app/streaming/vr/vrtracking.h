/**
 * @file streaming/vr/vrtracking.h
 * @brief VipleStream 2.0 §VR：tracking 上行（0x5506）送出執行緒與樣本時間紀錄。
 *
 * M1a 只有合成 pose（--vr-emulate）；M4a 會把樣本來源換成 XrTrackingSource。
 * 頻率 = 顯示 Hz × VIPLE_VR_TRACKING_RATE_MUL，每筆經 LiSendVrTracking 送出
 * （ENet VR channel UNSEQUENCED，ENet 不通時 common-c 自動改走 QUIC）。
 *
 * 生命週期：LiStartConnection 成功後 start()，LiStopConnection 之前 stop()
 * （Session 的 DeferredSessionCleanupTask 涵蓋所有結束路徑）。
 */
#pragma once

#include "vrsynthetic.h"
#include "vruplinkreplay.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

// sampleId → client 取樣時間。decoder 執行緒用它把 0x81 的 echoSampleId 換回取樣
// 時間，算「取樣 → 解出這一幀」的延遲（M1a 的 echo age；M4a 的 MTP 也從這裡起算）。
class VrSampleHistory {
public:
    static void reset();
    static void record(uint32_t sampleId, uint64_t sampleTimeNs);
    // 找不到（太舊被覆蓋，或從沒送過）回 false
    static bool lookup(uint32_t sampleId, uint64_t* sampleTimeNs);

private:
    static constexpr int kSize = 2048;  // 2×Hz 下約 11 秒
    struct Entry {
        uint32_t sampleId;
        uint64_t sampleTimeNs;
    };
    static std::mutex s_Lock;
    static Entry s_Entries[kSize];
};

class VrTrackingSender {
public:
    VrTrackingSender() = default;
    ~VrTrackingSender();

    VrTrackingSender(const VrTrackingSender&) = delete;
    VrTrackingSender& operator=(const VrTrackingSender&) = delete;

    // M4a R1：真 XR 的 HMD 樣本來源（XrContext::sampleHmd）。填 pose[HMD] 與 predictNs，回 false＝這一拍還沒有
    // 有效 pose（不送）。沒設定＝M1a 的合成 pose（--vr-emulate）。要在 start() 之前設定，stop() 之後才可讓來源失效。
    // 呼叫來源時 sample->sampleTimeNs 已經是這一拍的取樣時間（只給來源讀，送出的值不由來源決定）。
    using Source = std::function<bool(VIPLE_VR_TRACKING* sample)>;
    void setSource(Source source, const char* name) { m_Source = std::move(source); m_SourceName = name; }

    // 重複呼叫無害；已在跑時忽略
    void start(int displayHz, VrSyntheticMotion motion);
    // join 送出執行緒並印 (final) 統計；重複呼叫無害
    void stop();

    // client 單調時鐘（奈秒）。tracking 的 sampleTimeNs 與 echo age 都用它
    static uint64_t nowNs();

    // §VR-TRACK-LOCK：把送出時刻鎖到顯示的節拍上。XR frame thread 每幀給「這一幀預測的顯示時刻」（client 單調時鐘）
    // 與顯示週期；送出執行緒把每一拍對齊到 顯示時刻 + phase + k·(週期 / 每個顯示週期的樣本數)。沒呼叫過＝照自己的計時送。
    static void setDisplayGrid(uint64_t displayNs, uint64_t periodNs);
    // 相位（奈秒，0 到一個樣本間隔）：往後移＝樣本比較新，但太晚會趕不上 host 那一幀讀姿態。由 XrContext 依 MTP 調整
    static void setPhaseNs(int64_t phaseNs);
    // dev（--vr-synthetic-uplink-gap <週期ms>:<空窗ms>，2026-11-14）：每個週期的頭一段不送、先存著，時間到了照順序一次送出——
    // 重現外地上行「幾十毫秒的空窗、空窗裡的樣本成批晚到」（host 的 §VR-STALE-COAST、§VR-EDGE-HOLD、外插上限 auto 都是為它做的），
    // 在區網也能固定重現。開場 5 秒不做。兩個都是 0＝關（預設）
    static void setUplinkGapTest(int periodMs, int gapMs);
    // §VR-DEV-NOLEARN：上面的空窗注入有沒有開（給 /launch 的 vrDev 遮罩用）
    static bool uplinkGapTestActive();
    // dev（--vr-synthetic-uplink-replay <a|b>[:<固定延遲 ms>]）：照量到的外地線路外插長度序列，
    // 在每一拍把已到齊的樣本整批送出；沒設＝不啟用（和 uplink gap 互斥）
    static void setUplinkReplay(vr_uplink_replay::Sequence sequence, int delayMs);
    static void clearUplinkReplay();
    static bool uplinkReplayActive();

private:
    void run();

    std::thread m_Thread;
    std::atomic<bool> m_Running { false };
    int m_DisplayHz = 0;
    VrSyntheticMotion m_Motion = VrSyntheticMotion::Sine;
    double m_SyntheticMenuAtSec = 0.0;
    double m_SyntheticPadTestSec = 0.0;
    std::string m_PuppetPath;       // dev（--vr-puppet）：姿態與按鍵由這個檔案決定
    bool m_SyntheticToss = false;   // dev（--vr-synthetic-toss）：左手的合成拋球動作
    bool m_SyntheticHands = false;  // dev（--vr-synthetic-hands）：--vr-emulate 時也把控制器換成揮動的合成姿態；start() 之前設

public:
    void setSyntheticHands(bool on) { m_SyntheticHands = on; }
    void setSyntheticToss(bool on) { m_SyntheticToss = on; }  // dev（--vr-synthetic-toss）
    // dev（--vr-synthetic-menu-at）：--vr-emulate 時第幾秒按一下左手 MENU（0＝不做）；start() 之前設
    void setSyntheticMenuAt(double sec) { m_SyntheticMenuAtSec = sec; }
    // dev（--vr-synthetic-pad-test）：--vr-emulate 時從第幾秒起跑 §VR-PADMODE 的按鍵序列（0＝不做）；start() 之前設
    void setSyntheticPadTest(double sec) { m_SyntheticPadTestSec = sec; }
    // dev（--vr-puppet）：--vr-emulate 時頭與控制器照這個檔案的內容擺（空字串＝不做）；start() 之前設
    void setPuppetPath(const std::string& path) { m_PuppetPath = path; }

private:
    Source m_Source;
    const char* m_SourceName = nullptr;
};
