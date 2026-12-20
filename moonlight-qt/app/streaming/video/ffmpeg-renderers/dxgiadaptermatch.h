#pragma once

// §DXGI-ADAPTER-FALLBACK：從 DisplayConfig 的來源裝置名稱找出對應的顯示卡 LUID，
// 再對照 DXGI EnumAdapters1() 的 LUID 陣列找出 adapter index。
// 純 C++17 標頭（不依賴 Qt／SDL／Win32），便於單獨編譯單元測試
// （moonlight-qt/tests/dxgi_adapter_match/）。

#include <cstddef>
#include <cstdint>

namespace DxgiAdapterMatch {

struct Luid {
    uint32_t lowPart = 0;
    int32_t highPart = 0;
};

struct DisplaySource {
    const wchar_t* deviceName = nullptr;
    Luid adapterLuid;
};

inline bool luidIsZero(Luid a)
{
    return a.lowPart == 0 && a.highPart == 0;
}

inline bool luidEqual(Luid a, Luid b)
{
    return a.lowPart == b.lowPart && a.highPart == b.highPart;
}

// 僅轉換 ASCII A-Z，避免裝置名稱比對受到系統 locale 影響。
inline wchar_t asciiLower(wchar_t c)
{
    if (c >= L'A' && c <= L'Z') {
        return static_cast<wchar_t>(c + (L'a' - L'A'));
    }
    return c;
}

inline bool deviceNameEqual(const wchar_t* a, const wchar_t* b)
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (size_t i = 0; ; i++) {
        const wchar_t ca = asciiLower(a[i]);
        const wchar_t cb = asciiLower(b[i]);
        if (ca != cb) {
            return false;
        }
        if (ca == L'\0') {
            return true;
        }
    }
}

inline bool findSourceLuid(const DisplaySource* sources,
                           size_t count,
                           const wchar_t* targetDeviceName,
                           Luid* outLuid)
{
    if (sources == nullptr || count == 0 ||
            targetDeviceName == nullptr || targetDeviceName[0] == L'\0') {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (sources[i].deviceName == nullptr || sources[i].deviceName[0] == L'\0') {
            continue;
        }
        if (deviceNameEqual(sources[i].deviceName, targetDeviceName)) {
            if (outLuid != nullptr) {
                *outLuid = sources[i].adapterLuid;
            }
            return true;
        }
    }
    return false;
}

inline int findAdapterIndexByLuid(const Luid* adapterLuids,
                                  size_t count,
                                  Luid targetLuid)
{
    // 排除零值 LUID，避免未初始化資料或失敗時的 {0, 0} 占位項目誤中。
    if (adapterLuids == nullptr || count == 0 || luidIsZero(targetLuid)) {
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (luidEqual(adapterLuids[i], targetLuid)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline int matchDisplayAdapter(const DisplaySource* sources,
                               size_t sourceCount,
                               const wchar_t* targetDeviceName,
                               const Luid* adapterLuids,
                               size_t adapterCount)
{
    Luid targetLuid;
    if (!findSourceLuid(sources, sourceCount, targetDeviceName, &targetLuid)) {
        return -1;
    }
    return findAdapterIndexByLuid(adapterLuids, adapterCount, targetLuid);
}

} // namespace DxgiAdapterMatch
