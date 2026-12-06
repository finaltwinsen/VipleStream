// §DEC-HEVC-GATE／§DEC-CAPS 單元測試：解碼 profile 名稱對照、HEVC 擋下判斷、log 分行、驅動版本字串。
// 只測 dxdecoderprofiles.h 的純函式（不碰 D3D 物件）。建置與執行見同目錄的 build.sh（Windows 的 MinGW ucrt64）。

// 模擬 Qt 的 qtmetamacros.h（`#define emit` 空巨集）：正式建置的 d3d11va.cpp／dxva2.cpp 都先 include 了 Qt，
// 2.0.447 的 forEachNameLine 參數叫 emit，回呼被巨集吃掉、profile 清單一行都沒印。這裡照樣定義，退回去會被下面的分行測試抓到。
#define emit
#include "streaming/video/ffmpeg-renderers/dxdecoderprofiles.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace DxDecoderProfiles;

static int g_Failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_Failures++; } \
} while (0)

// SDK 的定義（d3d11.h），用來交叉核對表裡的值
static const GUID k_HevcMain   = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
static const GUID k_HevcMain10 = {0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
static const GUID k_Hevc444    = {0x4008018f, 0xf537, 0x4b36, {0x98, 0xcf, 0x61, 0xaf, 0x8a, 0x2c, 0x1a, 0x33}};
static const GUID k_H264       = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID k_Av1P0      = {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}};
static const GUID k_Vp9P0      = {0x463707f8, 0xa1d0, 0x4585, {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}};
static const GUID k_Unknown    = {0x12345678, 0x9abc, 0xdef0, {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef}};

static void testNames()
{
    CHECK(std::string(profileName(k_HevcMain)) == "HEVC_VLD_Main");
    CHECK(std::string(profileName(k_HevcMain10)) == "HEVC_VLD_Main10");
    CHECK(std::string(profileName(k_Hevc444)) == "HEVC_VLD_Main_444");
    CHECK(std::string(profileName(k_H264)) == "H264_VLD_NoFGT");
    CHECK(std::string(profileName(k_Av1P0)) == "AV1_VLD_Profile0");
    CHECK(std::string(profileName(k_Vp9P0)) == "VP9_VLD_Profile0");
    CHECK(profileName(k_Unknown) == nullptr);

    CHECK(guidString(k_HevcMain) == "{5b11d51b-2f4c-4452-bcc3-09f2a1160cc0}");
    CHECK(guidString(k_Unknown) == "{12345678-9abc-def0-0123-456789abcdef}");
    CHECK(describe(k_Unknown) == "{12345678-9abc-def0-0123-456789abcdef}");
    CHECK(describe(k_Av1P0) == "AV1_VLD_Profile0");

    // 表裡不可有重複的 GUID（重複會讓後面的名稱永遠查不到）
    size_t count = 0;
    const NamedProfile* table = knownProfiles(&count);
    CHECK(count > 30);
    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1; j < count; j++) {
            CHECK(memcmp(&table[i].guid, &table[j].guid, sizeof(GUID)) != 0);
        }
    }
}

static void testHevcDetection()
{
    CHECK(isHevcProfile(k_HevcMain));
    CHECK(isHevcProfile(k_HevcMain10));
    CHECK(isHevcProfile(k_Hevc444));
    CHECK(!isHevcProfile(k_H264));
    CHECK(!isHevcProfile(k_Av1P0));
    CHECK(!isHevcProfile(k_Unknown));

    // 外部 log 的 AMD 機器：有 H.264、AV1、VP9，沒有 HEVC
    const GUID noHevc[] = { k_H264, k_Av1P0, k_Vp9P0, k_Unknown };
    CHECK(!listHasHevc(noHevc, 4));
    const GUID onlyMain10[] = { k_H264, k_HevcMain10 };
    CHECK(listHasHevc(onlyMain10, 2));
    const GUID onlyRext[] = { k_Av1P0, k_Hevc444 };
    CHECK(listHasHevc(onlyRext, 2));
    CHECK(!listHasHevc(nullptr, 0));
    CHECK(!listHasHevc(nullptr, 5));
}

static void testRejectRules()
{
    // D3D11：只有 E_INVALIDARG＋清單可信＋清單沒有 HEVC 才擋
    CHECK(shouldRejectHevcD3D11(E_INVALIDARG, true, false));
    CHECK(!shouldRejectHevcD3D11(E_INVALIDARG, true, true));    // 清單裡有別的 HEVC profile → 交給測試幀
    CHECK(!shouldRejectHevcD3D11(E_INVALIDARG, false, false));  // 清單列不出來 → 照舊
    CHECK(!shouldRejectHevcD3D11(S_OK, true, false));           // supported=FALSE 的情況（hr 成功）→ 照舊
    CHECK(!shouldRejectHevcD3D11(E_FAIL, true, false));         // 其他錯誤碼 → 照舊
    CHECK(!shouldRejectHevcD3D11((HRESULT)0x887A0005, true, false));  // DXGI_ERROR_DEVICE_REMOVED → 照舊

    // DXVA2
    CHECK(shouldRejectHevcDxva2(true, false));
    CHECK(!shouldRejectHevcDxva2(true, true));
    CHECK(!shouldRejectHevcDxva2(false, false));
}

static void testLineSplit()
{
    std::vector<GUID> list = { k_H264, k_HevcMain, k_Unknown, k_Av1P0, k_Vp9P0 };
    std::vector<std::string> lines;
    forEachNameLine(list.data(), list.size(), 2, [&](const std::string& l) { lines.push_back(l); });
    CHECK(lines.size() == 3);
    CHECK(lines.size() == 3 && lines[0] == "H264_VLD_NoFGT, HEVC_VLD_Main");
    CHECK(lines.size() == 3 && lines[1] == "{12345678-9abc-def0-0123-456789abcdef}, AV1_VLD_Profile0");
    CHECK(lines.size() == 3 && lines[2] == "VP9_VLD_Profile0");

    lines.clear();
    forEachNameLine(list.data(), 0, 10, [&](const std::string& l) { lines.push_back(l); });
    CHECK(lines.empty());

    lines.clear();
    forEachNameLine(list.data(), 4, 2, [&](const std::string& l) { lines.push_back(l); });
    CHECK(lines.size() == 2);

    lines.clear();
    forEachNameLine(list.data(), 2, 0, [&](const std::string& l) { lines.push_back(l); });  // perLine=0 當 1
    CHECK(lines.size() == 2);
}

static void testDriverVersion()
{
    // 32.0.12029.1002 → HighPart = (32<<16)|0、LowPart = (12029<<16)|1002
    const long long v = ((long long)32 << 48) | ((long long)0 << 32) | ((long long)12029 << 16) | 1002;
    CHECK(driverVersionString(v) == "32.0.12029.1002");
    CHECK(driverVersionString(0) == "0.0.0.0");
    CHECK(driverVersionString(-1) == "65535.65535.65535.65535");
}

int main()
{
    testNames();
    testHevcDetection();
    testRejectRules();
    testLineSplit();
    testDriverVersion();
    if (g_Failures != 0) {
        std::printf("dec_profiles_test: %d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("dec_profiles_test: all passed\n");
    return 0;
}
