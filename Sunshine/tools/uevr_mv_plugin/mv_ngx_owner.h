// ============================================================================
// mv_ngx_owner.h
// 同一行程只讓一個擷取者掛 NGX。D3D12 原生代理（version.dll）建立這塊映射；
// UEVR 外掛看到映射就不再對 _nvngx.dll 下鉤、也不發布。
// 映射不存在時（只有 UEVR 外掛）呼叫端行為與未加這段檢查前相同。
//
// 呼叫端必須先包含 windows.h。名稱含 PID，其他行程看不到。
// kind = 2：原生代理要擷取。kind = 3：原生代理偵測到反作弊（或同等抑制），兩邊都不掛。
// ============================================================================

#pragma once

#include <stdint.h>
#include <string.h>

inline constexpr uint32_t kVipleMvNgxOwnerMagic = 0x32314D56u; // 'VM12'
inline constexpr uint32_t kVipleMvNgxOwnerKindNativeD3D12 = 2u;
inline constexpr uint32_t kVipleMvNgxOwnerKindSuppressed = 3u;

struct VipleMvNgxOwnerBlock {
    uint32_t magic;
    uint32_t pid;
    uint32_t kind;
    uint32_t reserved;
};

inline void VipleMvNgxOwnerMappingName(uint32_t pid, wchar_t* out, size_t cch) {
    static constexpr wchar_t kPrefix[] = L"Local\\VipleStream.MvNgxOwner.";
    if (out == nullptr || cch == 0) {
        return;
    }
    size_t i = 0;
    for (; kPrefix[i] != 0 && i + 1 < cch; ++i) {
        out[i] = kPrefix[i];
    }
    wchar_t digits[16]{};
    int n = 0;
    uint32_t v = pid;
    do {
        digits[n++] = static_cast<wchar_t>(L'0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < 16);
    while (n > 0 && i + 1 < cch) {
        out[i++] = digits[--n];
    }
    out[i < cch ? i : (cch - 1)] = 0;
}

// 回傳 0＝沒有原生代理；2＝對方要擷取；3＝對方要求這行程不要掛 NGX。
inline uint32_t VipleQueryNativeD3d12NgxClaim() {
    wchar_t name[96]{};
    VipleMvNgxOwnerMappingName(GetCurrentProcessId(), name, 96);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (mapping == nullptr) {
        return 0u;
    }
    uint32_t kind = 0u;
    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(VipleMvNgxOwnerBlock));
    if (view != nullptr) {
        VipleMvNgxOwnerBlock blk{};
        memcpy(&blk, view, sizeof(blk));
        UnmapViewOfFile(view);
        if (blk.magic == kVipleMvNgxOwnerMagic && blk.pid == GetCurrentProcessId()) {
            if (blk.kind == kVipleMvNgxOwnerKindNativeD3D12 ||
                blk.kind == kVipleMvNgxOwnerKindSuppressed) {
                kind = blk.kind;
            }
        }
    }
    CloseHandle(mapping);
    return kind;
}
