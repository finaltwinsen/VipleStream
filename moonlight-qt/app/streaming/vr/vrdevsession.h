/**
 * @file streaming/vr/vrdevsession.h
 * @brief §VR-DEV-NOLEARN（2026-12-19）：這一場 PCVR 開了哪些開發用的姿態／時序替代 → /launch 的 vrDev 遮罩。
 *
 * host 會把 client 回報的姿態落後學成「姿態預測時間」，留給同一個 server 行程之後的場次當起點
 * （Sunshine/src/vr/vr_predict.cpp、vr_runtime_lead.h）。開發用的無人場次（合成頭部姿態、puppet、注入抖動……）量到的
 * 落後不代表有人戴著玩，帶上 vrDev 之後 host 照常用、場次內照常調，只是不寫回（Sunshine/src/vr/vr_dev_session.h）。
 * 舊 server 不認得 vrDev、略過（照舊學）；一般場次遮罩是 0、不帶這個鍵，query 和以前一字不差。
 *
 * 位元與 Sunshine/src/vr/vr_dev_session.h 相同，兩邊要一起改。純邏輯（不依賴 Qt），單元測試：
 * moonlight-qt/tests/client_policies_1213。
 */
#pragma once

#include <cstdint>

namespace VrDevSession {

constexpr uint32_t Emulate = 1u << 0;         // --vr-emulate
constexpr uint32_t SyntheticHmd = 1u << 1;    // --vr-synthetic-hmd
constexpr uint32_t Puppet = 1u << 2;          // --vr-puppet
constexpr uint32_t SyntheticHands = 1u << 3;  // --vr-synthetic-hands
constexpr uint32_t SyntheticToss = 1u << 4;   // --vr-synthetic-toss
constexpr uint32_t MenuAt = 1u << 5;          // --vr-synthetic-menu-at（> 0）
constexpr uint32_t UplinkGap = 1u << 6;       // --vr-synthetic-uplink-gap
constexpr uint32_t TestJitter = 1u << 7;      // --vr-test-jitter
constexpr uint32_t UplinkReplay = 1u << 8;    // --vr-synthetic-uplink-replay

// 這一場的開發用命令列參數（都是不存檔的 dev 選項）。--vr-track-lock 等會存檔的一般設定不算
struct Flags {
    bool emulate = false;
    bool syntheticHmd = false;
    bool puppet = false;          // --vr-puppet 有給檔名
    bool syntheticHands = false;
    bool syntheticToss = false;
    bool menuAt = false;          // --vr-synthetic-menu-at 大於 0
    bool uplinkGap = false;       // --vr-synthetic-uplink-gap 有設
    bool testJitter = false;      // --vr-test-jitter 有給規格
    bool uplinkReplay = false;    // --vr-synthetic-uplink-replay 有設
};

// /launch 的 vrDev 值；0＝一般場次（不帶 vrDev）
inline uint32_t mask(const Flags& f)
{
    return (f.emulate ? Emulate : 0u) |
           (f.syntheticHmd ? SyntheticHmd : 0u) |
           (f.puppet ? Puppet : 0u) |
           (f.syntheticHands ? SyntheticHands : 0u) |
           (f.syntheticToss ? SyntheticToss : 0u) |
           (f.menuAt ? MenuAt : 0u) |
           (f.uplinkGap ? UplinkGap : 0u) |
           (f.testJitter ? TestJitter : 0u) |
           (f.uplinkReplay ? UplinkReplay : 0u);
}

} // namespace VrDevSession
