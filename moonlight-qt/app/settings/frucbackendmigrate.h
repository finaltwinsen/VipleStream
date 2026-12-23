#pragma once

// 補幀設定的搬移（設定版本 3 → 4，2026-12-23）。2.1.197 起平面串流只剩主機協力這一種補幀，其他引擎、品質、
// NVIDIA 光流、被動模式的設定都拿掉了。純邏輯，不依賴 Qt，單元測試在 tests/fruc_backend_migrate。
//
// frucBackend 存的是整數，數值不可位移（舊版讀得到同一個設定檔）：
//   4 補幀、5 補幀（較低延遲）
//   舊值：0 一般補幀、1 NVIDIA 光流、2 DirectML、3 NCNN/RIFE——全部當成 4
//
// 兩個容易弄錯的地方：
//   - 三倍的設定會留在設定檔裡，但舊版有些組合用不到它（D3D11 的一般補幀、Vulkan 的被動模式）。照抄過來三倍會自己
//     打開，主機只剩 1/3 的幀率。那些組合搬移時把三倍關掉。
//   - 舊版在被動模式的預設碼率是照完整幀率算的。規則改了之後，存著的那個值會被當成使用者自己設的。先用舊規則算一次
//     預設值，相同就換成新規則的預設值。
//
// 搬移只看設定檔裡的舊值，結果等下一次存檔才寫回去並移除舊的鍵；還沒存檔之前每次載入都會得到同樣的結果。

#include "defaultbitrate.h"

namespace FrucBackendMigrate {

constexpr int kSettingsVersion = 4;
constexpr int kInterpolate = 4;
constexpr int kLowLatency = 5;

inline int normalizeBackend(int stored)
{
    return stored == kLowLatency ? kLowLatency : kInterpolate;
}

// 舊版的這個組合有沒有真的用到三倍。storedBackend 是設定檔裡的原始值
inline bool keepTriple(int storedBackend, bool vulkanRenderer, bool passive, bool triple)
{
    const bool serverAssist = storedBackend == kInterpolate || storedBackend == kLowLatency;
    return triple && (serverAssist || (vulkanRenderer && !passive));
}

// 舊版算預設碼率時當成主機會送的幀率（等於 uiFps＝被動模式，主機送完整幀率）
inline int legacyHostFps(int uiFps, bool vulkanRenderer, int storedBackend, bool passive, bool triple)
{
    const bool serverAssist = storedBackend == kInterpolate || storedBackend == kLowLatency;
    if (vulkanRenderer && !serverAssist && passive) {
        return uiFps;
    }
    return keepTriple(storedBackend, vulkanRenderer, passive, triple) && uiFps / 3 >= 30 ? uiFps / 3 : uiFps / 2;
}

struct Stored {
    int width = 0;
    int height = 0;
    int fps = 0;
    bool yuv444 = false;
    bool interpolation = false;
    bool vulkanRenderer = false;
    int backend = kInterpolate;
    bool passive = false;
    bool triple = false;
    int bitrateKbps = 0;             // 0＝沒存過
    bool bitrateFollowsDefault = true;  // 使用者沒有拖過滑桿（autoAdjustBitrate）
};

struct Migrated {
    int backend = kInterpolate;
    bool triple = false;
    int bitrateKbps = 0;
    bool bitrateWasDefault = false;  // 存的是舊規則的預設值，換成新規則的
};

inline Migrated migrate(const Stored& in)
{
    Migrated out;
    out.backend = normalizeBackend(in.backend);
    out.triple = keepTriple(in.backend, in.vulkanRenderer, in.passive, in.triple);
    out.bitrateKbps = in.bitrateKbps;
    if (in.bitrateKbps > 0 && in.bitrateFollowsDefault && in.interpolation) {
        const int hostFps = legacyHostFps(in.fps, in.vulkanRenderer, in.backend, in.passive, in.triple);
        if (in.bitrateKbps == DefaultBitrate::forHostFps(in.width, in.height, hostFps, in.yuv444, hostFps < in.fps)) {
            out.bitrateWasDefault = true;
            out.bitrateKbps = DefaultBitrate::forSettings(in.width, in.height, in.fps, in.yuv444, true, out.triple);
        }
    }
    return out;
}

} // namespace FrucBackendMigrate
