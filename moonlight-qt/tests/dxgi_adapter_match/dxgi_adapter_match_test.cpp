// §DXGI-ADAPTER-FALLBACK 單元測試：streaming/video/ffmpeg-renderers/dxgiadaptermatch.h
// 純邏輯測試（不連 Qt／SDL／D3D），由同目錄 build.sh 以 g++ 編譯執行。
#include "streaming/video/ffmpeg-renderers/dxgiadaptermatch.h"

#include <cstdio>

using namespace DxgiAdapterMatch;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

int main()
{
    const Luid luidIgpu  = { 0x00012345u, 0 };
    const Luid luidDgpu1 = { 0x00023456u, 0 };
    const Luid luidDgpu2 = { 0xF0000001u, -1 }; // 負 highPart 與高位元 lowPart
    const Luid luidZero  = { 0u, 0 };
    const Luid luidMiss  = { 0x00099999u, 1 };

    // 1. 單張顯示卡：LUID 有對到與沒對到
    {
        const Luid adapters[] = { luidIgpu };
        const DisplaySource sources[] = {
            { L"\\\\.\\DISPLAY1", luidIgpu },
        };
        CHECK(matchDisplayAdapter(sources, 1, L"\\\\.\\DISPLAY1", adapters, 1) == 0);
        CHECK(matchDisplayAdapter(sources, 1, L"\\\\.\\DISPLAY2", adapters, 1) == -1);
        CHECK(findAdapterIndexByLuid(adapters, 1, luidIgpu) == 0);
        CHECK(findAdapterIndexByLuid(adapters, 1, luidMiss) == -1);
    }

    // 2. 多張顯示卡（含負值 highPart 與高位元 lowPart）：第 0、中間、最後一張
    {
        const Luid adapters[] = { luidIgpu, luidDgpu1, luidDgpu2 };
        const DisplaySource sources[] = {
            { L"\\\\.\\DISPLAY1", luidIgpu },
            { L"\\\\.\\DISPLAY5", luidDgpu1 },
            { L"\\\\.\\DISPLAY6", luidDgpu2 },
        };
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY1", adapters, 3) == 0);
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY5", adapters, 3) == 1);
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY6", adapters, 3) == 2);
        CHECK(findAdapterIndexByLuid(adapters, 3, luidDgpu2) == 2);
    }

    // 3. 多張同型顯示卡（具不同 LUID，加上內顯）：各外接螢幕要對到正確索引
    {
        const Luid adapters[] = {
            luidIgpu,
            { 0x00030001u, 0 }, // 同型獨顯 #1
            { 0x00030002u, 0 }, // 同型獨顯 #2
            { 0x00030003u, 0 }, // 同型獨顯 #3
        };
        const DisplaySource sources[] = {
            { L"\\\\.\\DISPLAY1",  luidIgpu },
            { L"\\\\.\\DISPLAY6",  { 0x00030002u, 0 } },
            { L"\\\\.\\DISPLAY7",  { 0x00030003u, 0 } },
            { L"\\\\.\\DISPLAY10", { 0x00030001u, 0 } },
        };
        CHECK(matchDisplayAdapter(sources, 4, L"\\\\.\\DISPLAY1",  adapters, 4) == 0);
        CHECK(matchDisplayAdapter(sources, 4, L"\\\\.\\DISPLAY6",  adapters, 4) == 2);
        CHECK(matchDisplayAdapter(sources, 4, L"\\\\.\\DISPLAY7",  adapters, 4) == 3);
        CHECK(matchDisplayAdapter(sources, 4, L"\\\\.\\DISPLAY10", adapters, 4) == 1);
    }

    // 4. 名稱大小寫、前綴相似、空字串與 nullptr 防呆
    {
        const Luid adapters[] = { luidIgpu, luidDgpu1 };
        const DisplaySource sources[] = {
            { nullptr,            luidDgpu1 },
            { L"",                luidDgpu1 },
            { L"\\\\.\\DISPLAY10", luidDgpu1 },
            { L"\\\\.\\DISPLAY1",  luidIgpu },
            { L"\\\\.\\Display6",  luidDgpu1 },
        };
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\display6",  adapters, 2) == 1);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\DISPLAY6",  adapters, 2) == 1);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\DISPLAY1",  adapters, 2) == 0);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\display10", adapters, 2) == 1);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\DISPLAY",   adapters, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 5, L"",                 adapters, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 5, nullptr,             adapters, 2) == -1);
        CHECK(matchDisplayAdapter(nullptr, 5, L"\\\\.\\DISPLAY1",  adapters, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 0, L"\\\\.\\DISPLAY1",  adapters, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\DISPLAY1",  nullptr,  2) == -1);
        CHECK(matchDisplayAdapter(sources, 5, L"\\\\.\\DISPLAY1",  adapters, 0) == -1);
    }

    // 5. LUID 沒對到與零值占位保護（即使陣列裡有 {0, 0} 也不得誤中）
    {
        const Luid adaptersWithPlaceholder[] = { luidZero, luidDgpu1 };
        const DisplaySource sources[] = {
            { L"\\\\.\\DISPLAY1", luidZero },
            { L"\\\\.\\DISPLAY2", luidMiss },
            { L"\\\\.\\DISPLAY3", luidDgpu1 },
        };
        CHECK(findAdapterIndexByLuid(adaptersWithPlaceholder, 2, luidZero) == -1);
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY1", adaptersWithPlaceholder, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY2", adaptersWithPlaceholder, 2) == -1);
        CHECK(matchDisplayAdapter(sources, 3, L"\\\\.\\DISPLAY3", adaptersWithPlaceholder, 2) == 1);
        CHECK(findAdapterIndexByLuid(nullptr, 2, luidDgpu1) == -1);
        CHECK(findAdapterIndexByLuid(adaptersWithPlaceholder, 0, luidDgpu1) == -1);
    }

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
