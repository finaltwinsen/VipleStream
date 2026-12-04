// ============================================================================
// native_d3d12_main.cpp
// VipleStream §VR-GAME-MV — D3D12 獨立代理（version.dll）
//
// 目的：固定兩倍補幀需要的動態向量與深度。不引用 UEVR 的標頭、API 或回呼。
// 載入方式沿用 D3D11 那支：遊戲目錄的 version.dll，轉發系統 version.dll 的 17 個匯出。
// 擷取與發布對齊 plugin_main.cpp（同一份 cs_downsample_mv_8x8、同一套 vrmv_* 欄位與時間戳語意）。
//
// 與 UEVR 外掛的差異（取得方式）：
//   - D3D12 device：Evaluate 的 command list->GetDevice（外掛本來就這樣，不靠 UEVR）。
//   - command queue：MinHook 探針佇列的 ExecuteCommandLists 函式本體，記住提交過這張 command list 的 DIRECT queue。
//     複製預設改在 swapchain 的 present queue 上，並先等這一條（每條 queue 自己的 fence）。
//     palvr_submit_lastq.txt 才退回只在最後一條上複製。CreateSwapChain* 只記下 present queue 指標，不 AddRef、不掛 Release。
//   - game_present_qpc：MinHook IDXGISwapChain::Present / Present1，在進入原本 Present 時記 raw QPC，並在同一條 queue 上 Signal。
//   - gpu_done_qpc：自己的 fence，publish 執行緒等到完成（上限 50 ms）。
//   - 投影／world_to_meters：不讀 UEVR。depth_ref 固定 1e-5（UE5 z_near=0.001 / world_to_meters=100）。
//
// 掛勾打在函式本體（MinHook），不改物件虛擬表，避免 CFG 因呼叫目標被換掉而中止行程。
// 同一行程只讓一個擷取者掛 NGX：本 DLL 建立 Local\VipleStream.MvNgxOwner.<pid>，UEVR 外掛看到就讓出。
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <aclapi.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#pragma comment(lib, "advapi32.lib")

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <MinHook.h>

#include "ngx_minimal.h"
#include "vr_mv_ipc_abi.h"
#include "mv_ngx_owner.h"
#include "palvr_submit_d3d12.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

// ============================================================================
// ntdll LdrRegisterDllNotification（與 D3D11 代理同一套自訂宣告，不引入 ntdef）
// ============================================================================
typedef LONG NTSTATUS;

typedef struct _UNICODE_STRING_LDR {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING_LDR, *PUNICODE_STRING_LDR;
typedef const UNICODE_STRING_LDR* PCUNICODE_STRING_LDR;

typedef struct _LDR_DLL_LOADED_NOTIFICATION_DATA {
    ULONG                Flags;
    PCUNICODE_STRING_LDR FullDllName;
    PCUNICODE_STRING_LDR BaseDllName;
    PVOID                DllBase;
    ULONG                SizeOfImage;
} LDR_DLL_LOADED_NOTIFICATION_DATA;

typedef struct _LDR_DLL_UNLOADED_NOTIFICATION_DATA {
    ULONG                Flags;
    PCUNICODE_STRING_LDR FullDllName;
    PCUNICODE_STRING_LDR BaseDllName;
    PVOID                DllBase;
    ULONG                SizeOfImage;
} LDR_DLL_UNLOADED_NOTIFICATION_DATA;

typedef union _LDR_DLL_NOTIFICATION_DATA {
    LDR_DLL_LOADED_NOTIFICATION_DATA   Loaded;
    LDR_DLL_UNLOADED_NOTIFICATION_DATA Unloaded;
} LDR_DLL_NOTIFICATION_DATA;
typedef const LDR_DLL_NOTIFICATION_DATA* PCLDR_DLL_NOTIFICATION_DATA;

constexpr ULONG kLdrDllNotificationReasonLoaded = 1u;

typedef VOID (NTAPI *PLDR_DLL_NOTIFICATION_FUNCTION)(
    ULONG                       NotificationReason,
    PCLDR_DLL_NOTIFICATION_DATA NotificationData,
    PVOID                       Context);

typedef NTSTATUS (NTAPI *PFN_LdrRegisterDllNotification)(
    ULONG                          Flags,
    PLDR_DLL_NOTIFICATION_FUNCTION NotificationFunction,
    PVOID                          Context,
    PVOID                         *Cookie);

typedef NTSTATUS (NTAPI *PFN_LdrUnregisterDllNotification)(PVOID Cookie);

// 虛擬表函式本體的呼叫慣例。x64 上 STDMETHODCALLTYPE 與預設相同，仍照 COM 宣告寫。
using PFN_ExecuteCommandLists = void (STDMETHODCALLTYPE *)(
    ID3D12CommandQueue* self,
    UINT count,
    ID3D12CommandList* const* lists);
using PFN_DxgiPresent = HRESULT (STDMETHODCALLTYPE *)(
    IDXGISwapChain* self,
    UINT sync_interval,
    UINT flags);
using PFN_DxgiPresent1 = HRESULT (STDMETHODCALLTYPE *)(
    IDXGISwapChain* self,
    UINT sync_interval,
    UINT flags,
    const DXGI_PRESENT_PARAMETERS* params);
using PFN_DxgiCreateSwapChain = HRESULT (STDMETHODCALLTYPE *)(
    IDXGIFactory* self,
    IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** out_swap);
using PFN_DxgiCreateSwapChainForHwnd = HRESULT (STDMETHODCALLTYPE *)(
    IDXGIFactory2* self,
    IUnknown* device,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
    IDXGIOutput* restrict_to_output,
    IDXGISwapChain1** out_swap);
using PFN_DxgiCreateSwapChainForCoreWindow = HRESULT (STDMETHODCALLTYPE *)(
    IDXGIFactory2* self,
    IUnknown* device,
    IUnknown* window,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    IDXGIOutput* restrict_to_output,
    IDXGISwapChain1** out_swap);

// 這些索引是 MSVC x64、單一繼承的穩定佈局，用來從探針物件讀出函式位址，再對位址下 MinHook。
// factory 的 vtable 在同一支 dxgi 裡是共用的，掛一次函式本體就涵蓋遊戲之後建的 factory。
// IUnknown 3 + IDXGIObject 4 + IDXGIFactory 5，CreateSwapChain = 10。
// IDXGIFactory1 還有 EnumAdapters1 與 IsCurrent，所以 ForHwnd = 15、ForCoreWindow = 16。
constexpr int kExecuteCommandListsVtbl          = 10; // ID3D12CommandQueue
constexpr int kPresentVtbl                      = 8;  // IDXGISwapChain
constexpr int kPresent1Vtbl                     = 22; // IDXGISwapChain1
constexpr int kCreateSwapChainVtbl              = 10; // IDXGIFactory::CreateSwapChain
constexpr int kCreateSwapChainForHwndVtbl       = 15; // IDXGIFactory2::CreateSwapChainForHwnd
constexpr int kCreateSwapChainForCoreWindowVtbl = 16; // IDXGIFactory2::CreateSwapChainForCoreWindow

constexpr uint32_t kRecentCmdLists = 32u;
constexpr uint32_t kMonoPresentStreak = 8u;
constexpr int64_t  kSummaryIntervalMs = 2000;

// ============================================================================
// QPC、路徑、字串
// ============================================================================
int64_t QueryQpcNow() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t QueryQpcFreq() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return (f.QuadPart > 0) ? f.QuadPart : 10000000ll;
}

int64_t MsToQpc(int64_t qpf, int64_t ms) {
    return (qpf / 1000ll) * ms + ((qpf % 1000ll) * ms) / 1000ll;
}

// §REVIEW-1204（U037／U036）：在 timeout_ms 內等 fence 到 value，真的完成才回 true。
// 事件是 auto-reset；之前逾時留下的 SetEventOnCompletion 登記不會被取消，fence 之後完成時照樣會點亮事件。
// 所以先 Reset 再登記，而且每次醒來都重查完成值，被舊訊號叫醒就再等剩下的時間。
// 事件為空或登記失敗一律當成沒等到。裝置移除時完成值是 UINT64_MAX，會當成完成，呼叫端接下來的 Map 自己會失敗。
bool WaitFenceValueWithin(ID3D12Fence* fence, uint64_t value, HANDLE evt, DWORD timeout_ms) {
    if (fence == nullptr) {
        return false;
    }
    if (fence->GetCompletedValue() >= value) {
        return true;
    }
    if (evt == nullptr) {
        return false;
    }
    const int64_t qpf      = QueryQpcFreq();
    const int64_t deadline = QueryQpcNow() + MsToQpc(qpf, static_cast<int64_t>(timeout_ms));
    ResetEvent(evt);
    if (FAILED(fence->SetEventOnCompletion(value, evt))) {
        return false;
    }
    for (;;) {
        if (fence->GetCompletedValue() >= value) {
            return true;
        }
        const int64_t now = QueryQpcNow();
        if (now >= deadline) {
            return false;
        }
        // 剩餘時間無條件進位成毫秒，剩不到 1 ms 時才不會變成 0 而空轉。
        const int64_t left_ms = std::min<int64_t>(((deadline - now) * 1000ll + qpf - 1) / qpf, timeout_ms);
        const DWORD w = WaitForSingleObject(evt, static_cast<DWORD>(left_ms));
        if (w != WAIT_OBJECT_0 && w != WAIT_TIMEOUT) {
            return false;
        }
    }
}

// C++20 的 path::u8string() 可能是 std::u8string。轉成 std::string 再拿 char*，兩種標準庫都能過。
std::string PathToUtf8(const fs::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

void WideToUtf8Buf(const wchar_t* wstr, int wlen, char* out_buf, size_t out_size) {
    if (out_buf == nullptr || out_size == 0) {
        return;
    }
    out_buf[0] = '\0';
    if (wstr == nullptr || wlen == 0) {
        return;
    }
    int n = WideCharToMultiByte(
        CP_UTF8, 0, wstr, wlen, out_buf, static_cast<int>(out_size - 1), nullptr, nullptr);
    if (n > 0 && static_cast<size_t>(n) < out_size) {
        out_buf[n] = '\0';
    } else {
        out_buf[out_size - 1] = '\0';
    }
}

void WideNullTermToUtf8Buf(const wchar_t* wstr, char* out_buf, size_t out_size) {
    if (wstr == nullptr) {
        if (out_buf && out_size > 0) {
            out_buf[0] = '\0';
        }
        return;
    }
    WideToUtf8Buf(wstr, -1, out_buf, out_size);
}

bool ContainsIcase(const wchar_t* hay, const wchar_t* needle) {
    if (hay == nullptr || needle == nullptr || needle[0] == 0) {
        return false;
    }
    const size_t nlen = wcslen(needle);
    for (const wchar_t* p = hay; *p != 0; ++p) {
        if (_wcsnicmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// 非同步日誌：DLL 同目錄 viple_mv_d3d12.log。算圖執行緒只入佇列。
// ============================================================================
class AsyncFileLogger {
public:
    void Initialize(HMODULE self_mod) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_initialized) {
            return;
        }
        m_qpc_freq  = QueryQpcFreq();
        m_qpc_start = QueryQpcNow();

        wchar_t dll_path_w[MAX_PATH * 2]{};
        DWORD len = GetModuleFileNameW(self_mod, dll_path_w, static_cast<DWORD>(std::size(dll_path_w)));
        if (len > 0) {
            m_plugin_dir = fs::path(dll_path_w).parent_path();
        }
        if (m_plugin_dir.empty()) {
            m_plugin_dir = fs::current_path();
        }
        const fs::path log_path = m_plugin_dir / L"viple_mv_d3d12.log";
        m_file = CreateFileW(
            log_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        m_initialized = true;
    }

    void StartWorkerThread() {
        bool expected = false;
        if (!m_worker_running.compare_exchange_strong(expected, true)) {
            return;
        }
        m_worker = std::thread([this]() { WorkerLoop(); });
    }

    void Shutdown(bool process_terminating) {
        if (m_worker_running.exchange(false)) {
            m_cv.notify_all();
            if (!process_terminating && m_worker.joinable()) {
                m_worker.join();
            } else if (m_worker.joinable()) {
                m_worker.detach();
            }
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        FlushQueueLocked(true);
        if (!process_terminating && m_file != INVALID_HANDLE_VALUE) {
            CloseHandle(m_file);
            m_file = INVALID_HANDLE_VALUE;
        }
    }

    const fs::path& GetPluginDir() const {
        return m_plugin_dir;
    }

    void LogV(const char* level_tag, const char* fmt, va_list args) {
        if (m_file == INVALID_HANDLE_VALUE) {
            return;
        }
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const int64_t now = QueryQpcNow();
        const double qpc_ms = (m_qpc_freq > 0)
                                  ? (static_cast<double>(now - m_qpc_start) * 1000.0 / static_cast<double>(m_qpc_freq))
                                  : 0.0;
        const DWORD tid = GetCurrentThreadId();

        char line[2048];
        int prefix_len = std::snprintf(
            line,
            sizeof(line),
            "[%04u-%02u-%02u %02u:%02u:%02u.%03u][qpc:%10.3fms][tid:%5lu][%s] ",
            static_cast<unsigned>(st.wYear),
            static_cast<unsigned>(st.wMonth),
            static_cast<unsigned>(st.wDay),
            static_cast<unsigned>(st.wHour),
            static_cast<unsigned>(st.wMinute),
            static_cast<unsigned>(st.wSecond),
            static_cast<unsigned>(st.wMilliseconds),
            qpc_ms,
            static_cast<unsigned long>(tid),
            level_tag);
        if (prefix_len < 0) {
            prefix_len = 0;
        }

        int body_len = std::vsnprintf(
            line + prefix_len,
            sizeof(line) - static_cast<size_t>(prefix_len) - 2u,
            fmt,
            args);
        if (body_len < 0) {
            body_len = 0;
        }
        size_t total_len = static_cast<size_t>(prefix_len) + static_cast<size_t>(body_len);
        if (total_len >= sizeof(line) - 2u) {
            total_len = sizeof(line) - 2u;
        }
        line[total_len++] = '\n';
        line[total_len]   = '\0';

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_queue.size() < 4096u) {
                m_queue.emplace_back(line, total_len);
            }
        }
        if (m_worker_running.load(std::memory_order_relaxed)) {
            m_cv.notify_one();
        }
    }

    void FlushEarlyBootMessages() {
        std::lock_guard<std::mutex> lock(m_mutex);
        FlushQueueLocked(false);
    }

private:
    void WorkerLoop() {
        while (m_worker_running.load(std::memory_order_acquire)) {
            std::vector<std::string> batch;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                if (m_queue.empty()) {
                    m_cv.wait_for(lock, std::chrono::milliseconds(200), [this]() {
                        return !m_queue.empty() || !m_worker_running.load(std::memory_order_acquire);
                    });
                }
                while (!m_queue.empty()) {
                    batch.push_back(std::move(m_queue.front()));
                    m_queue.pop_front();
                }
            }
            if (!batch.empty() && m_file != INVALID_HANDLE_VALUE) {
                std::string combined;
                size_t total_bytes = 0;
                for (const auto& s : batch) {
                    total_bytes += s.size();
                }
                combined.reserve(total_bytes);
                for (const auto& s : batch) {
                    combined.append(s);
                }
                DWORD written = 0;
                WriteFile(m_file, combined.data(), static_cast<DWORD>(combined.size()), &written, nullptr);
            }
        }
    }

    void FlushQueueLocked(bool flush_os_buffers) {
        if (m_file == INVALID_HANDLE_VALUE) {
            m_queue.clear();
            return;
        }
        while (!m_queue.empty()) {
            const std::string& s = m_queue.front();
            DWORD written = 0;
            WriteFile(m_file, s.data(), static_cast<DWORD>(s.size()), &written, nullptr);
            m_queue.pop_front();
        }
        if (flush_os_buffers) {
            FlushFileBuffers(m_file);
        }
    }

    std::mutex              m_mutex;
    std::condition_variable m_cv;
    std::deque<std::string> m_queue;
    std::thread             m_worker;
    std::atomic<bool>       m_worker_running{false};
    bool                    m_initialized{false};
    HANDLE                  m_file{INVALID_HANDLE_VALUE};
    fs::path                m_plugin_dir;
    int64_t                 m_qpc_freq{10000000ll};
    int64_t                 m_qpc_start{0};
};

AsyncFileLogger g_logger;

void LogInfo(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    g_logger.LogV("INFO", fmt, args);
    va_end(args);
}

void LogWarn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    g_logger.LogV("WARN", fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    g_logger.LogV("ERROR", fmt, args);
    va_end(args);
}

// 內嵌備援 HLSL。與同目錄 cs_downsample_mv_8x8.hlsl 自 cbuffer 起的程式相同。
// 部署時優先編譯旁邊的 .hlsl；找不到才用這份。
constexpr const char* kEmbeddedDownsampleHlsl = R"HLSL(
cbuffer DownsampleCB : register(b0)
{
    uint2  g_MvValidDim;
    uint2  g_DepthValidDim;
    uint2  g_ColorValidDim;
    uint2  g_EyeGridDim;
    uint   g_EyeIndex;
    uint   g_Flags;
    float2 g_MvScaleToUv;
    float2 g_JitterDeltaUv;
    float  g_DepthEpsilon;
    float  g_DepthRef;
    uint2  g_MvBase;
    uint2  g_DepthBase;
    uint2  g_ColorBase;
    uint2  g_RawMv4GridDim;
};

Texture2D<float2>         g_MvTex     : register(t0);
Texture2D<float>          g_DepthTex  : register(t1);
Texture2D<float4>         g_ColorTex  : register(t2);

RWTexture2D<float4>       g_OutMv8    : register(u0);
RWTexture2D<unorm float4> g_OutColor8 : register(u1);
RWTexture2D<float2>       g_OutRawMv4 : register(u2);

groupshared float2 s_Mv[64];
groupshared float  s_InvZ[64];
groupshared uint   s_Valid[64];
groupshared float3 s_Color[64];

[numthreads(8, 8, 1)]
void cs_downsample_mv_8x8(
    uint3 gid  : SV_GroupID,
    uint3 gtid : SV_GroupThreadID,
    uint  gi   : SV_GroupIndex)
{
    uint2 renderDim = max(g_ColorValidDim, uint2(1u, 1u));
    uint2 renderPx  = gid.xy * 8u + gtid.xy;
    bool inBounds   = (renderPx.x < renderDim.x) && (renderPx.y < renderDim.y);

    uint2 clampedRenderPx = min(renderPx, renderDim - 1u);
    float2 normUv = (float2(clampedRenderPx) + 0.5f) / float2(renderDim);

    uint2 mvDim = max(g_MvValidDim, uint2(1u, 1u));
    uint2 mvPx  = (mvDim.x == renderDim.x && mvDim.y == renderDim.y)
                      ? clampedRenderPx
                      : min(uint2(normUv * float2(mvDim)), mvDim - 1u);
    float2 rawMv = g_MvTex.Load(int3(g_MvBase + mvPx, 0)).xy;

    float2 uvMv = rawMv * g_MvScaleToUv - g_JitterDeltaUv;

    bool isFiniteMv = !any(isnan(uvMv)) && !any(isinf(uvMv)) &&
                      (abs(uvMv.x) <= 2.0f) && (abs(uvMv.y) <= 2.0f);

    float invZ = 0.0f;
    bool hasDepth = (g_Flags & 1u) != 0u;
    if (hasDepth)
    {
        uint2 depthDim = max(g_DepthValidDim, uint2(1u, 1u));
        uint2 depthPx  = (depthDim.x == renderDim.x && depthDim.y == renderDim.y)
                             ? clampedRenderPx
                             : min(uint2(normUv * float2(depthDim)), depthDim - 1u);
        float rawD = g_DepthTex.Load(int3(g_DepthBase + depthPx, 0)).x;
        if (!isnan(rawD) && !isinf(rawD))
        {
            bool depthInverted = (g_Flags & 2u) != 0u;
            float rawInvZ = depthInverted ? max(rawD, 0.0f) : max(1.0f - rawD, 0.0f);
            float depthRef = max(g_DepthRef, 1e-9f);
            invZ = (rawInvZ > 0.0f) ? (rawInvZ / (rawInvZ + depthRef)) : 0.0f;
        }
    }

    s_Mv[gi]    = (inBounds && isFiniteMv) ? uvMv : float2(0.0f, 0.0f);
    s_InvZ[gi]  = (inBounds && isFiniteMv) ? invZ : -1.0f;
    s_Valid[gi] = (inBounds && isFiniteMv) ? 1u : 0u;

    bool dumpColor = (g_Flags & 8u) != 0u;
    if (dumpColor)
    {
        float3 col = g_ColorTex.Load(int3(g_ColorBase + clampedRenderPx, 0)).rgb;
        if (any(isnan(col)) || any(isinf(col)))
        {
            col = float3(0.0f, 0.0f, 0.0f);
        }
        col = max(col, float3(0.0f, 0.0f, 0.0f));
        col = col / (1.0f + max(col.r, max(col.g, col.b)) * 0.25f);
        s_Color[gi] = inBounds ? saturate(col) : float3(0.0f, 0.0f, 0.0f);
    }

    GroupMemoryBarrierWithGroupSync();

    if (gi != 0u)
    {
        return;
    }

    if (gid.x >= g_EyeGridDim.x || gid.y >= g_EyeGridDim.y)
    {
        return;
    }

    float zMax = -1.0f;
    uint totalValid = 0u;
    [unroll]
    for (uint i = 0u; i < 64u; ++i)
    {
        if (s_Valid[i] != 0u)
        {
            zMax = max(zMax, s_InvZ[i]);
            totalValid += 1u;
        }
    }

    uint2 outCoord = uint2(gid.x + g_EyeIndex * g_EyeGridDim.x, gid.y);

    if (totalValid == 0u)
    {
        g_OutMv8[outCoord] = float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        float relEps = clamp(g_DepthEpsilon, 0.005f, 0.5f);
        float eps = max(0.002f, zMax * relEps);
        float threshold = (hasDepth && zMax > 0.0f) ? max(0.0f, zMax - eps) : -1.0f;

        float2 sumMv = float2(0.0f, 0.0f);
        float  sumZ  = 0.0f;
        uint   fgCount = 0u;

        for (uint j = 0u; j < 64u; ++j)
        {
            if (s_Valid[j] != 0u && s_InvZ[j] >= threshold)
            {
                sumMv += s_Mv[j];
                sumZ  += s_InvZ[j];
                fgCount += 1u;
            }
        }

        float invCount = (fgCount > 0u) ? (1.0f / float(fgCount)) : 0.0f;
        float2 avgMv = sumMv * invCount;
        float  avgZ  = sumZ * invCount;

        float varSum = 0.0f;
        for (uint k = 0u; k < 64u; ++k)
        {
            if (s_Valid[k] != 0u && s_InvZ[k] >= threshold)
            {
                float2 diff = s_Mv[k] - avgMv;
                varSum += dot(diff, diff);
            }
        }
        float avgVar = varSum * invCount;
        float validity = clamp(1.0f / (1.0f + avgVar * 256.0f), 0.05f, 1.0f);

        g_OutMv8[outCoord] = float4(avgMv.x, avgMv.y, saturate(avgZ), validity);
    }

    if (dumpColor)
    {
        float3 sumCol = float3(0.0f, 0.0f, 0.0f);
        uint colCount = 0u;
        for (uint c = 0u; c < 64u; ++c)
        {
            uint2 cPx = gid.xy * 8u + uint2(c & 7u, c >> 3u);
            if (cPx.x < renderDim.x && cPx.y < renderDim.y)
            {
                sumCol += s_Color[c];
                colCount += 1u;
            }
        }
        float3 avgCol = (colCount > 0u) ? (sumCol / float(colCount)) : float3(0.0f, 0.0f, 0.0f);
        g_OutColor8[outCoord] = float4(saturate(avgCol), 1.0f);
    }
}

[numthreads(8, 8, 1)]
void cs_downsample_raw_mv_4x4(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= g_RawMv4GridDim.x || dtid.y >= g_RawMv4GridDim.y)
    {
        return;
    }

    uint2 mvDim = max(g_MvValidDim, uint2(1u, 1u));
    uint2 basePx = dtid.xy * 4u;
    float2 sumRaw = float2(0.0f, 0.0f);
    uint validCount = 0u;

    [unroll]
    for (uint dy = 0u; dy < 4u; ++dy)
    {
        [unroll]
        for (uint dx = 0u; dx < 4u; ++dx)
        {
            uint2 px = basePx + uint2(dx, dy);
            if (px.x < mvDim.x && px.y < mvDim.y)
            {
                float2 v = g_MvTex.Load(int3(g_MvBase + px, 0)).xy;
                if (!any(isnan(v)) && !any(isinf(v)))
                {
                    sumRaw += v;
                    validCount += 1u;
                }
            }
        }
    }

    float2 avgRaw = (validCount > 0u) ? (sumRaw / float(validCount)) : float2(0.0f, 0.0f);
    uint2 outCoord = uint2(dtid.x + g_EyeIndex * g_RawMv4GridDim.x, dtid.y);
    g_OutRawMv4[outCoord] = avgRaw;
}
)HLSL";

// ============================================================================
// PNG（與外掛相同：stored zlib + Adler32，給 color8 縮圖）
// ============================================================================
uint32_t CalcCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

uint32_t CalcAdler32(const uint8_t* data, size_t len) {
    uint32_t a = 1u;
    uint32_t b = 0u;
    constexpr uint32_t kModAdler = 65521u;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % kModAdler;
        b = (b + a) % kModAdler;
    }
    return (b << 16) | a;
}

void AppendBe32(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(val & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& png, const char type[4], const uint8_t* data, size_t len) {
    AppendBe32(png, static_cast<uint32_t>(len));
    size_t type_offset = png.size();
    png.push_back(static_cast<uint8_t>(type[0]));
    png.push_back(static_cast<uint8_t>(type[1]));
    png.push_back(static_cast<uint8_t>(type[2]));
    png.push_back(static_cast<uint8_t>(type[3]));
    if (len > 0 && data != nullptr) {
        png.insert(png.end(), data, data + len);
    }
    uint32_t crc = CalcCrc32(png.data() + type_offset, 4 + len);
    AppendBe32(png, crc);
}

bool WriteRgba8Png(const fs::path& filepath, uint32_t width, uint32_t height, const uint8_t* rgba_pixels) {
    if (width == 0 || height == 0 || rgba_pixels == nullptr) {
        return false;
    }
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> raw_scanlines;
    raw_scanlines.reserve((row_bytes + 1u) * height);
    for (uint32_t y = 0; y < height; ++y) {
        raw_scanlines.push_back(0u);
        const uint8_t* row_ptr = rgba_pixels + static_cast<size_t>(y) * row_bytes;
        raw_scanlines.insert(raw_scanlines.end(), row_ptr, row_ptr + row_bytes);
    }

    std::vector<uint8_t> zlib_stream;
    zlib_stream.push_back(0x78u);
    zlib_stream.push_back(0x01u);
    size_t remaining = raw_scanlines.size();
    size_t offset = 0;
    while (remaining > 0) {
        uint16_t chunk_len = static_cast<uint16_t>(std::min<size_t>(remaining, 65535u));
        bool is_final = (remaining - chunk_len == 0);
        zlib_stream.push_back(is_final ? 0x01u : 0x00u);
        zlib_stream.push_back(static_cast<uint8_t>(chunk_len & 0xFFu));
        zlib_stream.push_back(static_cast<uint8_t>((chunk_len >> 8) & 0xFFu));
        uint16_t nlen = static_cast<uint16_t>(~chunk_len);
        zlib_stream.push_back(static_cast<uint8_t>(nlen & 0xFFu));
        zlib_stream.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFFu));
        zlib_stream.insert(zlib_stream.end(),
                           raw_scanlines.data() + offset,
                           raw_scanlines.data() + offset + chunk_len);
        offset += chunk_len;
        remaining -= chunk_len;
    }
    uint32_t adler = CalcAdler32(raw_scanlines.data(), raw_scanlines.size());
    AppendBe32(zlib_stream, adler);

    std::vector<uint8_t> png;
    const uint8_t kPngSig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    png.insert(png.end(), kPngSig, kPngSig + 8);
    std::vector<uint8_t> ihdr;
    AppendBe32(ihdr, width);
    AppendBe32(ihdr, height);
    ihdr.push_back(8u);
    ihdr.push_back(6u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    AppendPngChunk(png, "IHDR", ihdr.data(), ihdr.size());
    AppendPngChunk(png, "IDAT", zlib_stream.data(), zlib_stream.size());
    AppendPngChunk(png, "IEND", nullptr, 0);

    std::ofstream ofs(filepath, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return ofs.good();
}

DXGI_FORMAT GetSrvFormatForResource(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:
            return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return fmt;
    }
}

uint32_t AlignUp(uint32_t val, uint32_t alignment) {
    return (val + alignment - 1u) & ~(alignment - 1u);
}

float HalfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp        = (h >> 10) & 0x1Fu;
    uint32_t mant       = h & 0x03FFu;
    uint32_t bits       = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03FFu;
            bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

struct DepthGridStats {
    float min_val{0.0f};
    float max_val{0.0f};
    float mean_val{0.0f};
    uint32_t valid_cells{0};
    uint32_t nonzero_cells{0};
};

class ScopedInputStateGuard {
public:
    explicit ScopedInputStateGuard(ID3D12GraphicsCommandList* cmd_list)
        : m_cmd_list(cmd_list) {}

    void AddIfNeeded(ID3D12Resource* res, D3D12_RESOURCE_STATES assumed_incoming_state) {
        if (res == nullptr || m_cmd_list == nullptr) {
            return;
        }
        constexpr D3D12_RESOURCE_STATES kRequiredState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if ((assumed_incoming_state & kRequiredState) == kRequiredState) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = assumed_incoming_state;
        b.Transition.StateAfter = kRequiredState;
        m_pre_barriers.push_back(b);
    }

    void ApplyPreBarriers() {
        if (!m_pre_barriers.empty() && m_cmd_list != nullptr) {
            m_cmd_list->ResourceBarrier(static_cast<UINT>(m_pre_barriers.size()), m_pre_barriers.data());
        }
    }

    void RestorePostBarriers() {
        if (!m_pre_barriers.empty() && m_cmd_list != nullptr) {
            std::vector<D3D12_RESOURCE_BARRIER> post = m_pre_barriers;
            for (auto& b : post) {
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            }
            m_cmd_list->ResourceBarrier(static_cast<UINT>(post.size()), post.data());
            m_pre_barriers.clear();
        }
    }

    ~ScopedInputStateGuard() {
        RestorePostBarriers();
    }

private:
    ID3D12GraphicsCommandList* m_cmd_list{nullptr};
    std::vector<D3D12_RESOURCE_BARRIER> m_pre_barriers;
};

struct TrackedFeatureInfo {
    const NVSDK_NGX_Handle* handle{nullptr};
    unsigned int handle_id{0};
    NVSDK_NGX_Feature feature_id{NVSDK_NGX_Feature_Reserved0};
    int create_flags{0};
    unsigned int width{0};
    unsigned int height{0};
    unsigned int out_width{0};
    unsigned int out_height{0};
    float prev_jitter_x{0.0f};
    float prev_jitter_y{0.0f};
    bool has_prev_jitter{false};
    uint64_t create_order{0};
    int assigned_eye{-1};
    int last_observed_base_x{-1};
    bool late_registered{false};
};

struct EyeCameraPose {
    float view_offset_pos[3]{0.0f, 0.0f, 0.0f};
    float view_offset_rot[3]{0.0f, 0.0f, 0.0f};
    float world_to_meters{100.0f};
    bool has_view_offset{false};
    float eye_offset[3]{0.0f, 0.0f, 0.0f};
    float ue_proj[4][4]{};
    bool has_vr_proj{false};
};

struct EyeSubrectMetadata {
    uint32_t color_base_x{0};
    uint32_t color_base_y{0};
    uint32_t depth_base_x{0};
    uint32_t depth_base_y{0};
    uint32_t mv_base_x{0};
    uint32_t mv_base_y{0};
    uint32_t output_base_x{0};
    uint32_t output_base_y{0};
    uint32_t render_w{0};
    uint32_t render_h{0};
    bool has_color_base_x{false};
    bool has_color_base_y{false};
    bool has_depth_base_x{false};
    bool has_depth_base_y{false};
    bool has_mv_base_x{false};
    bool has_mv_base_y{false};
    bool has_output_base_x{false};
    bool has_output_base_y{false};
    bool has_render_w{false};
    bool has_render_h{false};
};

struct EyeEvalMetadata {
    bool valid{false};
    int eye_index{0};
    std::string eye_source{"none"};
    int cross_check_offset_eye{-1};
    int feature_id{0};
    unsigned int handle_id{0};
    int create_flags{0};
    uint32_t render_w{0};
    uint32_t render_h{0};
    uint32_t mv_valid_w{0};
    uint32_t mv_valid_h{0};
    uint32_t base_w{0};
    uint32_t base_h{0};
    uint32_t mv_tex_w{0};
    uint32_t mv_tex_h{0};
    uint32_t mv_format{0};
    uint32_t depth_tex_w{0};
    uint32_t depth_tex_h{0};
    uint32_t depth_format{0};
    uint32_t color_tex_w{0};
    uint32_t color_tex_h{0};
    uint32_t color_format{0};
    uintptr_t mv_res_ptr{0};
    uintptr_t depth_res_ptr{0};
    uintptr_t color_res_ptr{0};
    float mv_scale_x{1.0f};
    float mv_scale_y{1.0f};
    float mv_scale_to_uv_x{0.0f};
    float mv_scale_to_uv_y{0.0f};
    float jitter_x{0.0f};
    float jitter_y{0.0f};
    float jitter_delta_uv_x{0.0f};
    float jitter_delta_uv_y{0.0f};
    float depth_ref{1e-5f};
    int reset{0};
    EyeSubrectMetadata subrect{};
    EyeCameraPose cam;
};

struct FrameDumpMetadata {
    uint64_t game_frame_index{0};
    uint64_t present_frame_index{0};
    uint32_t dump_seq_index{0};
    uint32_t dump_skipped_incomplete{0};
    bool is_last_in_batch{false};
    uint32_t eye_grid_w{0};
    uint32_t eye_grid_h{0};
    uint32_t sbs_grid_w{0};
    uint32_t sbs_grid_h{0};
    uint32_t mv8_row_pitch{0};
    uint32_t color8_row_pitch{0};
    bool     dump_raw_mv4{false};
    uint32_t raw_mv4_eye_w{0};
    uint32_t raw_mv4_eye_h{0};
    uint32_t raw_mv4_sbs_w{0};
    uint32_t raw_mv4_sbs_h{0};
    uint32_t raw_mv4_row_pitch{0};
    uint32_t readback_slot{0};
    uint64_t fence_value{0};
    EyeEvalMetadata eyes[2];
    bool hmd_pose_valid{false};
    float hmd_pos[3]{0.0f, 0.0f, 0.0f};
    float hmd_quat[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float hmd_transform[4][4]{};
};

struct alignas(16) DownsampleRootConstants {
    uint32_t mv_valid_dim[2];
    uint32_t depth_valid_dim[2];
    uint32_t color_valid_dim[2];
    uint32_t eye_grid_dim[2];
    uint32_t eye_index;
    uint32_t flags;
    float    mv_scale_to_uv[2];
    float    jitter_delta_uv[2];
    float    depth_epsilon;
    float    depth_ref;
    uint32_t mv_base[2];
    uint32_t depth_base[2];
    uint32_t color_base[2];
    uint32_t raw_mv4_grid_dim[2];
};
static_assert(sizeof(DownsampleRootConstants) == 96, "DownsampleRootConstants must be 96 bytes (24 DWORDs)");

constexpr uint32_t kDescRingSlots = 64u;
constexpr uint32_t kDescsPerSlot  = 8u;
constexpr uint32_t kReadbackSlots = 8u;
// §REVIEW-1204（U035）：退役物件至少隔幾次 Present 才 Signal（見 SignalRetiredGpuObjectsLocked），
// 以及一直拿不到 queue／fence 時，隔幾次 Present 才直接放掉（遊戲在途的幀遠少於這個數）。
constexpr uint64_t kRetireMinPresents      = 3u;
constexpr uint64_t kRetireFallbackPresents = 64u;

struct ReadbackSlotResources {
    ComPtr<ID3D12Resource> mv8_buf;
    ComPtr<ID3D12Resource> color8_buf;
    ComPtr<ID3D12Resource> raw_mv4_buf;
    uint64_t allocated_mv8_bytes{0};
    uint64_t allocated_color8_bytes{0};
    uint64_t allocated_raw_mv4_bytes{0};
    // §REVIEW-1204（U036）：最後一次複製的 fence 值，Signal 成功時記下（與 IpcReadbackSlot 同一套）。GPU 到這個值之前不能
    // 再選這個 slot：dump worker 等到逾時會先放掉 in_use，複製可能還在寫，要更大的緩衝時還會把它換掉。只在 m_mutex 底下讀寫。
    uint64_t pending_fence_value{0};
    std::atomic<bool> in_use{false};
};

constexpr bool IsPlausibleHandleValue(uint64_t v) {
    return v != 0ull && (v & 3ull) == 0ull && v <= 0xFFFFFFFFull;
}

HANDLE ToWinHandle(uint64_t v) {
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(v));
}

void CloseIfPlausibleHandle(uint64_t v) {
    if (IsPlausibleHandleValue(v)) {
        CloseHandle(ToWinHandle(v));
    }
}

const char* VrmvRejectReasonName(uint32_t reason) {
    switch (reason) {
        case VRMV_REJ_ABI_MISMATCH: return "ABI_MISMATCH";
        case VRMV_REJ_IDENTITY:     return "IDENTITY";
        case VRMV_REJ_BAD_MESSAGE:  return "BAD_MESSAGE";
        case VRMV_REJ_BUSY:         return "BUSY";
        case VRMV_REJ_DISABLED:     return "DISABLED";
        default:                    return "UNKNOWN";
    }
}

constexpr uint32_t kVrmvMinMsgBytes        = 24u;
constexpr uint32_t kIpcWriteTimeoutMs      = 200u;
constexpr uint32_t kIpcWelcomeTimeoutMs    = 2000u;
constexpr uint32_t kIpcFenceWaitTimeoutMs  = 50u;
constexpr uint32_t kIpcHeartbeatIntervalMs = 100u;
constexpr uint32_t kIpcDelayReloadMs       = 2000u;
constexpr uint32_t kIpcBackoffInitMs       = 1000u;
constexpr uint32_t kIpcBackoffMaxMs        = 10000u;
constexpr uint32_t kIpcBackoffLongMs       = 30000u;

uint32_t CalcIpcBackoffMs(uint32_t consecutive_failures) {
    if (consecutive_failures <= 1u) {
        return kIpcBackoffInitMs;
    }
    uint32_t ms = kIpcBackoffInitMs;
    for (uint32_t i = 1u; i < consecutive_failures && ms < kIpcBackoffMaxMs; ++i) {
        ms = std::min<uint32_t>(ms * 2u, kIpcBackoffMaxMs);
    }
    return std::min<uint32_t>(ms, kIpcBackoffMaxMs);
}

bool CheckVrmvMsgHeader(const void* buf, uint32_t bytes, vrmv_msg_hdr_t& out_hdr, const char*& out_why) {
    if (bytes < kVrmvMinMsgBytes) {
        out_why = "short-msg";
        return false;
    }
    if (bytes > VRMV_PIPE_MAX_MSG) {
        out_why = "oversize-msg";
        return false;
    }
    std::memcpy(&out_hdr, buf, sizeof(out_hdr));
    if (out_hdr.magic != VRMV_MAGIC_PIPE) {
        out_why = "bad-pipe-magic";
        return false;
    }
    if (out_hdr.size != bytes) {
        out_why = "hdr-size-mismatch";
        return false;
    }
    if (out_hdr.flags != 0u) {
        out_why = "bad-hdr-flags";
        return false;
    }
    out_why = "ok";
    return true;
}

bool VerifyVrmvPipeServerIdentity(
    HANDLE pipe,
    DWORD own_session,
    ULONG& out_server_pid,
    const char*& out_why,
    DWORD& out_err) {
    out_server_pid = 0;
    out_why = "ok";
    out_err = 0;

    ULONG server_session = 0;
    if (!GetNamedPipeServerSessionId(pipe, &server_session)) {
        out_why = "server-session-query";
        out_err = GetLastError();
        return false;
    }
    if (server_session != own_session) {
        out_why = "session-mismatch";
        out_err = server_session;
        return false;
    }
    if (!GetNamedPipeServerProcessId(pipe, &out_server_pid) || out_server_pid == 0) {
        out_why = "server-pid-query";
        out_err = GetLastError();
        return false;
    }

    bool token_verified_system = false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out_server_pid);
    if (proc != nullptr) {
        HANDLE tok = nullptr;
        if (OpenProcessToken(proc, TOKEN_QUERY, &tok) && tok != nullptr) {
            DWORD needed = 0;
            GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
            if (needed == 0 || needed > 4096u) {
                out_err = GetLastError();
                CloseHandle(tok);
                CloseHandle(proc);
                out_why = "token-user-size";
                return false;
            }
            std::vector<uint8_t> tok_buf(needed, 0);
            if (!GetTokenInformation(tok, TokenUser, tok_buf.data(), needed, &needed)) {
                out_err = GetLastError();
                CloseHandle(tok);
                CloseHandle(proc);
                out_why = "token-user-query";
                return false;
            }
            const auto* tu = reinterpret_cast<const TOKEN_USER*>(tok_buf.data());
            const bool is_local_system =
                (tu->User.Sid != nullptr) &&
                (IsValidSid(tu->User.Sid) != FALSE) &&
                (IsWellKnownSid(tu->User.Sid, WinLocalSystemSid) != FALSE);
            CloseHandle(tok);
            CloseHandle(proc);
            if (!is_local_system) {
                out_why = "token-sid-not-S-1-5-18";
                return false;
            }
            token_verified_system = true;
        } else {
            const DWORD tok_err = GetLastError();
            CloseHandle(proc);
            if (tok_err != ERROR_ACCESS_DENIED) {
                out_why = "open-process-token";
                out_err = tok_err;
                return false;
            }
        }
    } else {
        const DWORD proc_err = GetLastError();
        if (proc_err != ERROR_ACCESS_DENIED) {
            out_why = "open-server-process";
            out_err = proc_err;
            return false;
        }
    }

    bool pipe_owner_verified_system = false;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD rc = GetSecurityInfo(
        pipe,
        SE_KERNEL_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner,
        nullptr,
        &dacl,
        nullptr,
        &sd);
    if (rc == ERROR_SUCCESS) {
        const bool owner_system =
            (owner != nullptr) &&
            (IsValidSid(owner) != FALSE) &&
            (IsWellKnownSid(owner, WinLocalSystemSid) != FALSE);
        SECURITY_DESCRIPTOR_CONTROL ctl = 0;
        DWORD rev = 0;
        const bool ctl_ok = (GetSecurityDescriptorControl(sd, &ctl, &rev) != FALSE);
        const bool has_dacl = (dacl != nullptr);
        LocalFree(sd);
        if (!owner_system) {
            out_why = "pipe-owner-not-S-1-5-18";
            return false;
        }
        if (!ctl_ok || (ctl & SE_DACL_PROTECTED) == 0) {
            out_why = "pipe-dacl-not-protected";
            return false;
        }
        if (!has_dacl) {
            out_why = "pipe-dacl-null";
            return false;
        }
        pipe_owner_verified_system = true;
    } else if (!token_verified_system) {
        out_why = "secinfo-and-token-access-denied";
        out_err = rc;
        return false;
    }

    if (!token_verified_system && !pipe_owner_verified_system) {
        out_why = "unverified-S-1-5-18";
        return false;
    }
    return true;
}

bool WriteVrmvPipeMsg(HANDLE pipe, OVERLAPPED& wov, void* msg, uint32_t size, uint32_t& io_seq_out) {
    auto* hdr = static_cast<vrmv_msg_hdr_t*>(msg);
    hdr->seq = ++io_seq_out;
    ResetEvent(wov.hEvent);
    if (!WriteFile(pipe, msg, size, nullptr, &wov)) {
        const DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            return false;
        }
    }
    if (WaitForSingleObject(wov.hEvent, kIpcWriteTimeoutMs) != WAIT_OBJECT_0) {
        CancelIoEx(pipe, &wov);
        DWORD transferred = 0;
        GetOverlappedResult(pipe, &wov, &transferred, TRUE);
        return false;
    }
    DWORD transferred = 0;
    if (!GetOverlappedResult(pipe, &wov, &transferred, FALSE) || transferred != size) {
        return false;
    }
    return true;
}

struct IpcMappedSession {
    vrmv_shm_t* shm{nullptr};
    uint64_t generation{0};
    uint64_t section_size{0};
    int64_t qpc_frequency{0};
    uint32_t server_pid{0};
    std::atomic<bool> active{true};
    uint64_t local_mv_frame_id{0};
    uint64_t local_slot_write_count[VRMV_SLOTS]{0, 0, 0, 0};
    uint64_t last_published_game_frame{0};
    int64_t next_heartbeat_qpc{0};

    ~IpcMappedSession() {
        if (shm != nullptr) {
            UnmapViewOfFile(shm);
            shm = nullptr;
        }
    }
};

struct IpcReadbackSlot {
    ComPtr<ID3D12Resource> mv8_buf;
    uint64_t allocated_bytes{0};
    uint64_t pending_fence_value{0};
    std::atomic<bool> in_use{false};
};

struct IpcPublishTask {
    uint64_t game_frame_index{0};
    uint32_t rb_slot_index{0};
    uint32_t sbs_grid_w{0};
    uint32_t sbs_grid_h{0};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t footprint_total_bytes{0};
    uint64_t fence_value{0};
    int64_t game_present_qpc{0};
    uint64_t engine_frame_seq{0};
    EyeEvalMetadata eyes[2]{};
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> mv8_buf;
};

bool LooksLikeCode(void* p) {
    if (p == nullptr) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFFu;
    return prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ ||
           prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
}

void* VtableSlot(void* object, int index) {
    if (object == nullptr || index < 0) {
        return nullptr;
    }
    void** vtbl = *reinterpret_cast<void***>(object);
    if (vtbl == nullptr) {
        return nullptr;
    }
    return vtbl[index];
}

// 類別留在這個匿名命名空間，成員函式用到的型別才不會變成「外部連結卻引用內部連結型別」。
// 實作寫在命名空間外面，同一個翻譯單元仍然看得到這個類別。
class VipleNativeD3D12MvPlugin final {
public:
    VipleNativeD3D12MvPlugin() = default;
    ~VipleNativeD3D12MvPlugin();

    void InitializeOnAttach(HMODULE self_mod);
    void EnsureWorkersStarted();
    void DisablePluginOnError(const char* where);
    bool IsPluginDisabled() const;
    void ShutdownWorkers(bool process_terminating);

    NVSDK_NGX_Result HandleCreateFeature(
        ID3D12GraphicsCommandList* cmd_list,
        NVSDK_NGX_Feature feature_id,
        NVSDK_NGX_Parameter* params,
        NVSDK_NGX_Handle** out_handle);
    NVSDK_NGX_Result HandleReleaseFeature(NVSDK_NGX_Handle* handle);
    NVSDK_NGX_Result HandleEvaluateFeature(
        ID3D12GraphicsCommandList* cmd_list,
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params,
        PFN_NVSDK_NGX_ProgressCallback callback,
        bool c_entry);

    void NoteExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);
    void OnPresent(IDXGISwapChain* swap, uint64_t engine_frame_seq);
    void NotifyGraphicsHooks(bool execute_ok, bool present_ok);

    PFN_NVSDK_NGX_D3D12_CreateFeature     m_orig_create_feature{nullptr};
    PFN_NVSDK_NGX_D3D12_ReleaseFeature    m_orig_release_feature{nullptr};
    PFN_NVSDK_NGX_D3D12_EvaluateFeature   m_orig_evaluate_feature{nullptr};
    PFN_NVSDK_NGX_D3D12_EvaluateFeature_C m_orig_evaluate_feature_c{nullptr};

private:
    void ProcessEvaluateFeaturePre(
        ID3D12GraphicsCommandList* cmd_list,
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params);
    void ReassignTrackedHandleEyesLocked();
    TrackedFeatureInfo& LateRegisterHandleOnEvaluateLocked(
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params,
        const EyeSubrectMetadata& subrect,
        const D3D12_RESOURCE_DESC& mv_desc,
        const D3D12_RESOURCE_DESC& color_desc,
        bool has_color);
    void RecordIncompleteGameFrameLocked();
    void MaybeLogEvalSummaryLocked(
        unsigned int handle_id,
        const char* eye_name,
        const char* eye_source,
        const char* pair_name,
        uint32_t mv_w,
        uint32_t mv_h,
        uint32_t depth_w,
        uint32_t depth_h,
        uint32_t color_w,
        uint32_t color_h,
        const EyeSubrectMetadata& subrect,
        float mv_scale_x,
        float mv_scale_y,
        float jitter_x,
        float jitter_y,
        int reset);
    const char* CurrentPairNameLocked() const;
    void NotePresentForMonoLocked(uint32_t evals_this_present);

    bool EnsureD3D12PipelineLocked(
        ID3D12GraphicsCommandList* cmd_list,
        uint32_t eye_grid_w,
        uint32_t eye_grid_h,
        bool want_raw_mv4,
        uint32_t raw_mv4_eye_w,
        uint32_t raw_mv4_eye_h);
    bool CompileCsEntryLocked(const char* entry_point, ComPtr<ID3DBlob>& out_blob);
    bool CreateComputePipelineLocked();
    void CreateTexture2DSrvLocked(ID3D12Resource* res, DXGI_FORMAT raw_fmt, D3D12_CPU_DESCRIPTOR_HANDLE base_cpu, uint32_t offset_slots);
    void CreateTexture2DUavLocked(ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE base_cpu, uint32_t offset_slots);
    void ReleaseD3D12ResourcesLocked();
    void AbandonAllD3DNoRelease();
    void RetireGpuObjectLocked(IUnknown* obj);
    void SignalRetiredGpuObjectsLocked(bool force);
    void ReleaseRetiredGpuObjectsLocked();

    void CheckDumpTriggerFileLocked();
    bool EnsureReadbackSlotBuffersLocked(
        uint32_t slot_idx, uint32_t sbs_w, uint32_t sbs_h,
        uint32_t& out_mv8_pitch, uint32_t& out_color8_pitch,
        bool want_raw_mv4, uint32_t raw_sbs_w, uint32_t raw_sbs_h, uint32_t& out_raw_mv4_pitch);
    void RecordCompleteStereoDumpToReadbackLocked(ID3D12GraphicsCommandList* cmd_list);
    void SubmitAsyncDumpOnPresentLocked();
    void StartDumpWorker();
    void DumpWorkerLoop();
    void ProcessDumpTaskOnWorker(const FrameDumpMetadata& task);
    static void WriteMatrix4x4Json(std::ostream& os, const float m[4][4], const char* indent);
    static void WriteDepthStatsJson(std::ostream& os, const DepthGridStats& ds, const char* indent);
    static std::string FormatPtrHex(uintptr_t ptr);
    static void WriteDumpJson(
        const fs::path& json_path,
        const FrameDumpMetadata& task,
        const std::string& mv_bin_filename,
        const std::string& col_png_filename,
        const std::string& raw_mv_bin_filename,
        const DepthGridStats& sbs_depth_stats,
        const DepthGridStats eye_depth_stats[2]);

    bool EnsureIpcReadbackSlotBufferLocked(uint32_t slot_idx, uint64_t required_bytes);
    void IpcSkipLog(uint32_t code, const char* what);
    void RecordCompleteStereoIpcToReadbackLocked(ID3D12GraphicsCommandList* cmd_list);
    void SubmitAsyncIpcOnPresentLocked();
    void LogIpc600GameFrameStatsLocked(uint32_t window_game_frames);
    void StartIpcWorkers();
    std::shared_ptr<IpcMappedSession> GetActiveIpcSession();
    void SetActiveIpcSession(std::shared_ptr<IpcMappedSession> sess);
    void IpcConnWorkerLoop();
    void RunOneIpcSession(HANDLE pipe, ULONG verified_server_pid, bool& out_handshake_succeeded, uint32_t& out_special_backoff_ms);
    void WriteIpcWriterHeartbeatOnPublishThread(IpcMappedSession& sess, int64_t now_qpc);
    void RefreshDelayInjectionOnPublishThread(int64_t now_qpc);
    void IpcPublishWorkerLoop();
    void ProcessIpcPublishTaskOnWorker(IpcPublishTask& task);
    void Log600GameFrameStatsLocked();

    std::mutex m_mutex;
    std::mutex m_init_mutex;
    std::mutex m_queue_mutex;
    fs::path m_plugin_dir;
    HMODULE m_self_module{nullptr};
    std::atomic<bool> m_workers_started{false};
    std::atomic<bool> m_plugin_disabled{false};
    std::atomic<bool> m_abandon_d3d{false};
    std::atomic<bool> m_gfx_hooks_ok{false};
    std::atomic<int>  m_present_hook_state{0};

    std::unordered_map<const NVSDK_NGX_Handle*, TrackedFeatureInfo> m_tracked_features;
    uint64_t m_feature_create_seq{0};
    unsigned int m_paired_handle_ids[2]{0, 0};
    EyeSubrectMetadata m_last_subrect[2]{};
    bool m_subrect_logged[2]{false, false};
    bool m_group_eye_ready[2]{false, false};
    EyeEvalMetadata m_group_eye_meta[2]{};
    bool m_seen_positive_base_x{false};
    bool m_seen_sbs{false};
    bool m_pair_by_subrect{false};
    bool m_mono{false};
    bool m_stereo_locked{false};
    uint32_t m_mono_streak{0};
    uint32_t m_evals_since_present{0};
    bool m_seen_any_eval{false};
    bool m_depth_ref_logged{false};
    bool m_summary_logged{false};
    int64_t m_last_summary_qpc{0};

    uint64_t m_game_frame_index{0};
    uint64_t m_present_count{0};
    uint32_t m_stats_window_game_frames{0};
    uint32_t m_stats_window_presents{0};
    uint32_t m_stats_left_calls{0};
    uint32_t m_stats_right_calls{0};
    uint32_t m_stats_complete_game_frames{0};
    uint32_t m_stats_incomplete_game_frames{0};
    uint32_t m_stats_offset_match{0};
    uint32_t m_stats_offset_mismatch{0};
    uint32_t m_stats_offset_missing{0};
    float    m_last_mv_scale_x{1.0f};
    float    m_last_mv_scale_y{1.0f};
    uint32_t m_last_render_w{0};
    uint32_t m_last_render_h{0};
    std::atomic<uint64_t> m_eval_calls_plain{0};
    std::atomic<uint64_t> m_eval_calls_c{0};

    ComPtr<ID3D12Device>              m_device;
    std::atomic<ID3D12Device*>        m_device_raw{nullptr};
    ComPtr<ID3D12CommandQueue>        m_game_queue;
    std::atomic<ID3D12CommandQueue*>  m_game_queue_raw{nullptr};
    ID3D12CommandList*                m_recent_cmd_lists[kRecentCmdLists]{};
    uint32_t                          m_recent_cmd_cursor{0};

    ComPtr<ID3D12RootSignature>       m_root_sig;
    ComPtr<ID3D12PipelineState>       m_pso;
    ComPtr<ID3D12PipelineState>       m_pso_raw_mv4;
    ComPtr<ID3D12DescriptorHeap>      m_srv_uav_heap;
    uint32_t                          m_srv_uav_desc_size{0};
    uint32_t                          m_desc_ring_cursor{0};
    ComPtr<ID3D12Resource>            m_dummy_tex;
    ComPtr<ID3D12Resource>            m_out_mv8_tex;
    ComPtr<ID3D12Resource>            m_out_color8_tex;
    ComPtr<ID3D12Resource>            m_out_raw_mv4_tex;
    uint32_t                          m_eye_grid_w{0};
    uint32_t                          m_eye_grid_h{0};
    uint32_t                          m_raw_mv4_eye_w{0};
    uint32_t                          m_raw_mv4_eye_h{0};
    bool                              m_default_reverse_z{true};
    D3D12_RESOURCE_STATES m_assumed_mv_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    D3D12_RESOURCE_STATES m_assumed_depth_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    D3D12_RESOURCE_STATES m_assumed_color_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};

    // §REVIEW-1204（U035）：退役中的 GPU 物件（見 RetireGpuObjectLocked）。用裸指標自己管參照：
    // 行程結束時這個佇列整個丟著不碰，解構時也不會去呼叫 Release。只在 m_mutex 底下存取。
    struct RetiredGpuObject {
        IUnknown*           obj{nullptr};         // 擁有一個參照
        ID3D12Fence*        fence{nullptr};       // Signal 之後才有，擁有一個參照
        uint64_t            fence_value{0};
        uint64_t            retire_present{0};    // 退役當時的 m_present_count
        const ID3D12Device* device{nullptr};      // 只拿來比對；obj 本身讓裝置活著，這裡不持有參照
    };
    std::deque<RetiredGpuObject>      m_retired_gpu;
    ComPtr<ID3D12Fence>               m_retire_fence;
    uint64_t                          m_retire_fence_counter{0};

    ComPtr<ID3D12Fence>               m_readback_fence;
    uint64_t                          m_fence_counter{0};
    std::array<ReadbackSlotResources, kReadbackSlots> m_readback_slots;
    uint32_t                          m_readback_cursor{0};
    std::deque<FrameDumpMetadata>     m_staged_dump_tasks;
    uint32_t                          m_dump_remaining_frames{0};
    bool                              m_dump_raw_mv4{false};
    uint32_t                          m_dump_seq_counter{0};
    uint32_t                          m_dump_skipped_incomplete{0};
    std::atomic<bool>                 m_dump_batch_in_flight{false};
    std::atomic<bool>                 m_worker_running{false};
    HANDLE                            m_fence_event{nullptr};
    std::mutex                        m_dump_queue_mutex;
    std::condition_variable           m_dump_cv;
    std::deque<FrameDumpMetadata>     m_dump_queue;
    std::thread                       m_dump_worker;

    int64_t                           m_qpc_freq{10000000ll};
    uint32_t                          m_self_pid{0};
    ComPtr<ID3D12Fence>               m_ipc_fence;
    static constexpr uint32_t kIpcSkipCodes = 10;
    std::atomic<uint32_t> m_ipc_skip_logged[kIpcSkipCodes]{};
    uint64_t                          m_ipc_fence_counter{0};
    std::array<IpcReadbackSlot, VRMV_SLOTS> m_ipc_rb_slots;
    uint32_t                          m_ipc_rb_cursor{0};
    std::deque<IpcPublishTask>        m_staged_ipc_tasks;
    std::atomic<bool>                 m_ipc_running{false};
    uint32_t                          m_vrmv_offer_abi{VRMV_ABI_VERSION};
    std::atomic<uint32_t>             m_vrmv_negotiated_abi{0};
    uint64_t                          m_present_engine_frame_seq{0};
    std::atomic<bool>                 m_ipc_connected{false};
    std::atomic<uint64_t>             m_ipc_current_gen{0};
    HANDLE                            m_ipc_stop_event{nullptr};
    HANDLE                            m_ipc_fence_event{nullptr};
    std::mutex                        m_ipc_session_mutex;
    std::shared_ptr<IpcMappedSession> m_ipc_session;
    std::mutex                        m_ipc_queue_mutex;
    std::condition_variable           m_ipc_publish_cv;
    std::deque<IpcPublishTask>        m_ipc_publish_queue;
    std::thread                       m_ipc_conn_thread;
    std::thread                       m_ipc_publish_thread;
    int64_t                           m_next_delay_check_qpc{0};
    std::atomic<uint32_t>             m_ipc_injected_delay_ms{0};
    std::atomic<uint64_t>             m_ipc_frames_published{0};
    std::atomic<uint64_t>             m_ipc_frames_dropped_gpu_late{0};
    std::atomic<uint64_t>             m_ipc_frames_dropped_incomplete{0};
    std::atomic<uint32_t>             m_ipc_window_published{0};
    std::atomic<uint32_t>             m_ipc_window_dropped_gpu_late{0};
    std::atomic<uint32_t>             m_ipc_window_dropped_incomplete{0};
    std::atomic<uint32_t>             m_ipc_window_dropped_rb_full{0};
    std::mutex                        m_ipc_stats_mutex;
    std::vector<double>               m_win_gpu_to_publish_us;
    std::vector<double>               m_win_present_to_publish_us;
};

} // namespace

void TryInstallGraphicsHooksOnce();
void SuppressCaptureForAnticheat(const char* module_utf8);

void palvr_submit_log(int level, const char* text) {
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    if (level >= 2) {
        LogError("%s", text);
    } else if (level == 1) {
        LogWarn("%s", text);
    } else {
        LogInfo("%s", text);
    }
}

VipleNativeD3D12MvPlugin::~VipleNativeD3D12MvPlugin() {
    ShutdownWorkers(m_abandon_d3d.load(std::memory_order_acquire));
}

void VipleNativeD3D12MvPlugin::InitializeOnAttach(HMODULE self_mod) {
    m_self_module = self_mod;
    m_qpc_freq    = QueryQpcFreq();
    m_self_pid    = GetCurrentProcessId();
    m_plugin_dir  = g_logger.GetPluginDir();
}

void VipleNativeD3D12MvPlugin::EnsureWorkersStarted() {
    if (m_workers_started.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_init_mutex);
    if (m_workers_started.load(std::memory_order_relaxed)) {
        return;
    }
    m_plugin_dir = g_logger.GetPluginDir();
    g_logger.StartWorkerThread();
    const std::string dir_utf8 = PathToUtf8(m_plugin_dir);
    LogInfo("[VIPLE-GAME-MV] Starting background workers for viple_mv_native_d3d12 (dir=%s, pid=%u)",
            dir_utf8.c_str(),
            m_self_pid);
    StartDumpWorker();
    StartIpcWorkers();
    m_workers_started.store(true, std::memory_order_release);
}

void VipleNativeD3D12MvPlugin::DisablePluginOnError(const char* where) {
    if (!m_plugin_disabled.exchange(true, std::memory_order_acq_rel)) {
        LogError("[VIPLE-GAME-MV] Fatal error in %s; disabling plugin processing to protect game",
                 where != nullptr ? where : "unknown");
    }
}

bool VipleNativeD3D12MvPlugin::IsPluginDisabled() const {
    return m_plugin_disabled.load(std::memory_order_acquire);
}

void VipleNativeD3D12MvPlugin::AbandonAllD3DNoRelease() {
    m_device_raw.store(nullptr, std::memory_order_release);
    m_game_queue_raw.store(nullptr, std::memory_order_release);
    m_device.Detach();
    m_game_queue.Detach();
    m_root_sig.Detach();
    m_pso.Detach();
    m_pso_raw_mv4.Detach();
    m_srv_uav_heap.Detach();
    m_dummy_tex.Detach();
    m_out_mv8_tex.Detach();
    m_out_color8_tex.Detach();
    m_out_raw_mv4_tex.Detach();
    m_readback_fence.Detach();
    m_ipc_fence.Detach();
    m_retire_fence.Detach();  // §REVIEW-1204（U035）：m_retired_gpu 存的是裸指標，解構不會 Release，這裡不用碰它
    for (auto& slot : m_readback_slots) {
        slot.mv8_buf.Detach();
        slot.color8_buf.Detach();
        slot.raw_mv4_buf.Detach();
    }
    for (auto& slot : m_ipc_rb_slots) {
        slot.mv8_buf.Detach();
    }
    for (auto& task : m_staged_ipc_tasks) {
        task.fence.Detach();
        task.mv8_buf.Detach();
    }
    m_staged_ipc_tasks.clear();
    for (auto& task : m_ipc_publish_queue) {
        task.fence.Detach();
        task.mv8_buf.Detach();
    }
    m_ipc_publish_queue.clear();
}

void VipleNativeD3D12MvPlugin::ShutdownWorkers(bool process_terminating) {
    if (process_terminating) {
        if (m_abandon_d3d.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        m_ipc_running.store(false, std::memory_order_release);
        m_worker_running.store(false, std::memory_order_release);
        if (m_ipc_stop_event != nullptr) {
            SetEvent(m_ipc_stop_event);
        }
        m_ipc_publish_cv.notify_all();
        m_dump_cv.notify_all();
        if (m_ipc_conn_thread.joinable()) {
            m_ipc_conn_thread.detach();
        }
        if (m_ipc_publish_thread.joinable()) {
            m_ipc_publish_thread.detach();
        }
        if (m_dump_worker.joinable()) {
            m_dump_worker.detach();
        }
        AbandonAllD3DNoRelease();
        return;
    }

    if (m_abandon_d3d.load(std::memory_order_acquire)) {
        return;
    }

    if (m_ipc_running.exchange(false)) {
        if (m_ipc_stop_event != nullptr) {
            SetEvent(m_ipc_stop_event);
        }
        m_ipc_publish_cv.notify_all();
        if (m_ipc_conn_thread.joinable()) {
            m_ipc_conn_thread.join();
        }
        if (m_ipc_publish_thread.joinable()) {
            m_ipc_publish_thread.join();
        }
        {
            std::lock_guard<std::mutex> slock(m_ipc_session_mutex);
            if (m_ipc_session) {
                m_ipc_session->active.store(false, std::memory_order_release);
                m_ipc_session.reset();
            }
            m_ipc_connected.store(false, std::memory_order_release);
        }
        if (m_ipc_stop_event != nullptr) {
            CloseHandle(m_ipc_stop_event);
            m_ipc_stop_event = nullptr;
        }
        if (m_ipc_fence_event != nullptr) {
            CloseHandle(m_ipc_fence_event);
            m_ipc_fence_event = nullptr;
        }
    }

    if (m_worker_running.exchange(false)) {
        m_dump_cv.notify_all();
        if (m_dump_worker.joinable()) {
            m_dump_worker.join();
        }
        if (m_fence_event != nullptr) {
            CloseHandle(m_fence_event);
            m_fence_event = nullptr;
        }
    }

    if (!m_abandon_d3d.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        ReleaseD3D12ResourcesLocked();
        // §REVIEW-1204（U035）：卸載之後不會再有 Present 來處理退役佇列。已完成的放掉；GPU 可能還在用的
        // 寧可不放（只漏幾個物件，行程結束時回收），也不在這裡等 GPU（這裡可能在 DllMain 裡）。
        ReleaseRetiredGpuObjectsLocked();
        if (!m_retired_gpu.empty()) {
            LogWarn("[VIPLE-GAME-MV] unloading with %zu retired GPU objects that may still be in use; not releasing them",
                    m_retired_gpu.size());
            m_retired_gpu.clear();  // 裸指標，不會呼叫 Release
        }
    }
}

void VipleNativeD3D12MvPlugin::NoteExecuteCommandLists(
    ID3D12CommandQueue* queue,
    UINT count,
    ID3D12CommandList* const* lists) {
    if (queue == nullptr || lists == nullptr || count == 0 || IsPluginDisabled()) {
        return;
    }
    D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
    if (qd.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    ID3D12Device* expect = m_device_raw.load(std::memory_order_acquire);
    if (expect != nullptr) {
        ComPtr<ID3D12Device> got;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&got))) || got.Get() != expect) {
            return;
        }
    }

    bool matched = false;
    {
        std::lock_guard<std::mutex> qlock(m_queue_mutex);
        for (UINT i = 0; i < count && !matched; ++i) {
            ID3D12CommandList* list = lists[i];
            if (list == nullptr) {
                continue;
            }
            for (uint32_t r = 0; r < kRecentCmdLists; ++r) {
                if (m_recent_cmd_lists[r] == list) {
                    matched = true;
                    break;
                }
            }
        }
    }
    if (!matched) {
        return;
    }

    std::lock_guard<std::mutex> qlock(m_queue_mutex);
    if (m_game_queue.Get() != queue) {
        m_game_queue = queue;
        m_game_queue_raw.store(queue, std::memory_order_release);
        LogInfo("[VIPLE-GAME-MV] tracked DIRECT command queue %p", static_cast<const void*>(queue));
    }
}

void VipleNativeD3D12MvPlugin::NotifyGraphicsHooks(bool execute_ok, bool present_ok) {
    m_present_hook_state.store(present_ok ? 1 : 0, std::memory_order_release);
    m_gfx_hooks_ok.store(execute_ok && present_ok, std::memory_order_release);
}

void VipleNativeD3D12MvPlugin::OnPresent(IDXGISwapChain* swap, uint64_t engine_frame_seq) {
    try {
        {
            // 帕魯約每兩次 Present 才有一次 DLSS Evaluate；沒有 Evaluate 的那次沒有動態向量。看過 Evaluate 之後才標，
            // 沒用 DLSS 的遊戲（從沒 Evaluate）不標。
            std::lock_guard<std::mutex> lock(m_mutex);
            palvr_submit_set_repeated(m_seen_any_eval && m_evals_since_present == 0);
        }
        palvr_submit_on_present(swap, engine_frame_seq);
    } catch (...) {
        LogError("[VIPLE-PALVR-SUBMIT] present hook threw; direct submit stays disabled by its own guard");
    }
    if (swap == nullptr || IsPluginDisabled()) {
        return;
    }
    ID3D12Device* expect = m_device_raw.load(std::memory_order_acquire);
    if (expect == nullptr) {
        return;
    }
    ComPtr<ID3D12Device> got;
    if (FAILED(swap->GetDevice(IID_PPV_ARGS(&got))) || got.Get() != expect) {
        return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_present_engine_frame_seq = engine_frame_seq;
    const uint32_t evals = m_evals_since_present;
    NotePresentForMonoLocked(evals);
    m_evals_since_present = 0;

    m_present_count++;
    m_stats_window_presents++;

    if (!m_staged_ipc_tasks.empty()) {
        SubmitAsyncIpcOnPresentLocked();
    }
    if (!m_staged_dump_tasks.empty()) {
        SubmitAsyncDumpOnPresentLocked();
    }
    if (!m_retired_gpu.empty()) {  // §REVIEW-1204（U035）
        SignalRetiredGpuObjectsLocked(false);
        ReleaseRetiredGpuObjectsLocked();
    }

    if (m_stats_window_game_frames >= 600) {
        Log600GameFrameStatsLocked();
    }
    CheckDumpTriggerFileLocked();
}

void VipleNativeD3D12MvPlugin::NotePresentForMonoLocked(uint32_t evals_this_present) {
    if (m_stereo_locked || m_paired_handle_ids[1] != 0 || m_seen_positive_base_x || m_seen_sbs) {
        m_mono_streak = 0;
        if (m_paired_handle_ids[0] != 0 && m_paired_handle_ids[1] != 0) {
            m_stereo_locked = true;
        }
        if (m_mono) {
            m_mono = false;
            LogInfo("[VIPLE-GAME-MV] stereo evidence after mono classification; capture resumes");
        }
        return;
    }
    const bool one_handle = (m_tracked_features.size() <= 1u);
    if (evals_this_present <= 1u && one_handle) {
        if (++m_mono_streak >= kMonoPresentStreak && !m_mono) {
            m_mono = true;
            LogInfo("[VIPLE-GAME-MV] classified pair=mono after %u presents with a single flat evaluate; capture will not publish",
                    m_mono_streak);
        }
    } else if (evals_this_present >= 2u) {
        m_mono_streak = 0;
    }
}

const char* VipleNativeD3D12MvPlugin::CurrentPairNameLocked() const {
    if (m_mono) {
        return "mono";
    }
    if (m_paired_handle_ids[0] != 0 && m_paired_handle_ids[1] != 0) {
        return m_pair_by_subrect ? "stereo_subrect" : "stereo_ngx_handle";
    }
    if (m_pair_by_subrect && (m_seen_positive_base_x || m_seen_sbs)) {
        return "stereo_subrect";
    }
    return "stereo_pending";
}

void VipleNativeD3D12MvPlugin::MaybeLogEvalSummaryLocked(
    unsigned int handle_id,
    const char* eye_name,
    const char* eye_source,
    const char* pair_name,
    uint32_t mv_w,
    uint32_t mv_h,
    uint32_t depth_w,
    uint32_t depth_h,
    uint32_t color_w,
    uint32_t color_h,
    const EyeSubrectMetadata& subrect,
    float mv_scale_x,
    float mv_scale_y,
    float jitter_x,
    float jitter_y,
    int reset) {
    const int64_t now = QueryQpcNow();
    const bool due = !m_summary_logged ||
                     (m_last_summary_qpc != 0 && now >= m_last_summary_qpc + MsToQpc(m_qpc_freq, kSummaryIntervalMs));
    if (!due) {
        return;
    }
    m_summary_logged = true;
    m_last_summary_qpc = now;
    LogInfo(
        "[VIPLE-GAME-MV] eval summary: handle=%u eye=%s src=%s mv=%ux%u depth=%ux%u color=%ux%u "
        "subrect=(c:%u,%u d:%u,%u mv:%u,%u out:%u,%u r:%ux%u) mvScale=(%.4f,%.4f) jitter=(%.3f,%.3f) "
        "reset=%d evals_since_present=%u pair=%s queue=%p present_hook=%d",
        handle_id,
        eye_name != nullptr ? eye_name : "ignored",
        eye_source != nullptr ? eye_source : "none",
        mv_w, mv_h, depth_w, depth_h, color_w, color_h,
        subrect.color_base_x, subrect.color_base_y,
        subrect.depth_base_x, subrect.depth_base_y,
        subrect.mv_base_x, subrect.mv_base_y,
        subrect.output_base_x, subrect.output_base_y,
        subrect.render_w, subrect.render_h,
        mv_scale_x, mv_scale_y, jitter_x, jitter_y, reset,
        m_evals_since_present,
        pair_name != nullptr ? pair_name : "stereo_pending",
        static_cast<const void*>(m_game_queue_raw.load(std::memory_order_relaxed)),
        m_present_hook_state.load(std::memory_order_relaxed));
}

NVSDK_NGX_Result VipleNativeD3D12MvPlugin::HandleCreateFeature(
    ID3D12GraphicsCommandList* cmd_list,
    NVSDK_NGX_Feature feature_id,
    NVSDK_NGX_Parameter* params,
    NVSDK_NGX_Handle** out_handle) {
    if (m_orig_create_feature == nullptr) {
        return NVSDK_NGX_Result_Fail;
    }
    NVSDK_NGX_Result res = m_orig_create_feature(cmd_list, feature_id, params, out_handle);
    if (IsPluginDisabled() || !NVSDK_NGX_SUCCEED(res) || out_handle == nullptr || *out_handle == nullptr) {
        return res;
    }
    try {
        EnsureWorkersStarted();
        if (feature_id != NVSDK_NGX_Feature_SuperSampling &&
            feature_id != NVSDK_NGX_Feature_RayReconstruction) {
            LogInfo("[VIPLE-GAME-MV] Ignoring non-target NGX FeatureID=%d (Handle=%p)",
                    static_cast<int>(feature_id),
                    static_cast<const void*>(*out_handle));
            return res;
        }

        TrackedFeatureInfo info{};
        info.handle = *out_handle;
        info.handle_id = (*out_handle)->Id;
        info.feature_id = feature_id;
        if (params != nullptr) {
            params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &info.create_flags);
            params->Get(NVSDK_NGX_Parameter_Width, &info.width);
            params->Get(NVSDK_NGX_Parameter_Height, &info.height);
            params->Get(NVSDK_NGX_Parameter_OutWidth, &info.out_width);
            params->Get(NVSDK_NGX_Parameter_OutHeight, &info.out_height);
        }

        int assigned_eye = -1;
        uint64_t create_order = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            info.create_order = ++m_feature_create_seq;
            create_order = info.create_order;
            m_tracked_features[*out_handle] = info;
            ReassignTrackedHandleEyesLocked();
            assigned_eye = m_tracked_features[*out_handle].assigned_eye;
            // 首幀順序是 Create(左)→Eval(左)→Create(右)→Eval(右)。新的是右眼且左眼剛評估完時，不可清掉左眼。
            if (assigned_eye >= 0 && (assigned_eye != 1 || m_group_eye_ready[1])) {
                if (m_group_eye_ready[0] || m_group_eye_ready[1]) {
                    RecordIncompleteGameFrameLocked();
                }
            }
        }

        LogInfo(
            "[VIPLE-GAME-MV] Tracked NGX CreateFeature: FeatureID=%d, Handle=%p (Id=%u, order=%llu, eye=%s), "
            "Flags=0x%x, In=(%ux%u), Out=(%ux%u)",
            static_cast<int>(feature_id),
            static_cast<const void*>(*out_handle),
            info.handle_id,
            static_cast<unsigned long long>(create_order),
            (assigned_eye == 0) ? "Left" : ((assigned_eye == 1) ? "Right" : "NonEye/Unpaired"),
            info.create_flags,
            info.width,
            info.height,
            info.out_width,
            info.out_height);
    } catch (...) {
        DisablePluginOnError("HandleCreateFeature");
    }
    return res;
}

NVSDK_NGX_Result VipleNativeD3D12MvPlugin::HandleReleaseFeature(NVSDK_NGX_Handle* handle) {
    if (!IsPluginDisabled() && handle != nullptr) {
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_tracked_features.find(handle);
            if (it != m_tracked_features.end()) {
                const int released_eye = it->second.assigned_eye;
                LogInfo("[VIPLE-GAME-MV] Releasing tracked NGX Handle=%p (Id=%u, FeatureID=%d, order=%llu, eye=%d)",
                        static_cast<const void*>(handle),
                        it->second.handle_id,
                        static_cast<int>(it->second.feature_id),
                        static_cast<unsigned long long>(it->second.create_order),
                        released_eye);
                m_tracked_features.erase(it);
                ReassignTrackedHandleEyesLocked();
                if (released_eye >= 0 && (m_group_eye_ready[0] || m_group_eye_ready[1])) {
                    RecordIncompleteGameFrameLocked();
                }
            }
        } catch (...) {
            DisablePluginOnError("HandleReleaseFeature");
        }
    }
    if (m_orig_release_feature == nullptr) {
        return NVSDK_NGX_Result_Fail;
    }
    return m_orig_release_feature(handle);
}

NVSDK_NGX_Result VipleNativeD3D12MvPlugin::HandleEvaluateFeature(
    ID3D12GraphicsCommandList* cmd_list,
    const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params,
    PFN_NVSDK_NGX_ProgressCallback callback,
    bool c_entry) {
    static thread_local int s_depth = 0;
    const bool outer = (s_depth == 0);
    if (outer && !IsPluginDisabled() && cmd_list != nullptr && handle != nullptr && params != nullptr) {
        try {
            EnsureWorkersStarted();
            TryInstallGraphicsHooksOnce();
            {
                std::lock_guard<std::mutex> qlock(m_queue_mutex);
                m_recent_cmd_lists[m_recent_cmd_cursor % kRecentCmdLists] = cmd_list;
                m_recent_cmd_cursor++;
            }
            (c_entry ? m_eval_calls_c : m_eval_calls_plain).fetch_add(1, std::memory_order_relaxed);
            ProcessEvaluateFeaturePre(cmd_list, handle, params);
        } catch (...) {
            DisablePluginOnError("HandleEvaluateFeature");
        }
    }
    ++s_depth;
    NVSDK_NGX_Result r = NVSDK_NGX_Result_Fail;
    if (c_entry && m_orig_evaluate_feature_c != nullptr) {
        r = m_orig_evaluate_feature_c(cmd_list, handle, params, callback);
    } else if (m_orig_evaluate_feature != nullptr) {
        r = m_orig_evaluate_feature(cmd_list, handle, params, callback);
    }
    --s_depth;
    return r;
}

void VipleNativeD3D12MvPlugin::ReassignTrackedHandleEyesLocked() {
    std::vector<TrackedFeatureInfo*> active;
    active.reserve(m_tracked_features.size());
    for (auto& kv : m_tracked_features) {
        kv.second.assigned_eye = -1;
        active.push_back(&kv.second);
    }
    std::sort(active.begin(), active.end(),
              [](const TrackedFeatureInfo* a, const TrackedFeatureInfo* b) {
                  if (a->create_order != b->create_order) {
                      return a->create_order < b->create_order;
                  }
                  return a->handle_id < b->handle_id;
              });

    m_paired_handle_ids[0] = 0;
    m_paired_handle_ids[1] = 0;
    if (active.empty()) {
        return;
    }

    // 同建立尺寸的最新一對：先建＝左、後建＝右。Base.X 一邊是 0、一邊 >0 時，>0 的那隻改判右眼。
    // 尺寸不同的（桌面鏡像）維持 -1，不走外掛那種 i%2 硬配。
    TrackedFeatureInfo* best_left = nullptr;
    TrackedFeatureInfo* best_right = nullptr;
    uint64_t best_score = 0;
    for (size_t i = 0; i < active.size(); ++i) {
        for (size_t j = i + 1; j < active.size(); ++j) {
            TrackedFeatureInfo* a = active[i];
            TrackedFeatureInfo* b = active[j];
            if (a->width == 0 || a->height == 0) {
                continue;
            }
            if (a->width == b->width && a->height == b->height &&
                a->out_width == b->out_width && a->out_height == b->out_height) {
                uint64_t score = static_cast<uint64_t>(a->width) * static_cast<uint64_t>(a->height);
                score += (a->create_order + b->create_order);
                if ((a->last_observed_base_x == 0 && b->last_observed_base_x > 0) ||
                    (b->last_observed_base_x == 0 && a->last_observed_base_x > 0)) {
                    score += (1ull << 48);
                }
                if (score >= best_score) {
                    best_score = score;
                    best_left = (a->create_order <= b->create_order) ? a : b;
                    best_right = (best_left == a) ? b : a;
                }
            }
        }
    }

    if (best_left != nullptr && best_right != nullptr) {
        if (best_left->last_observed_base_x > 0 && best_right->last_observed_base_x == 0) {
            std::swap(best_left, best_right);
        }
        best_left->assigned_eye = 0;
        best_right->assigned_eye = 1;
        m_paired_handle_ids[0] = best_left->handle_id;
        m_paired_handle_ids[1] = best_right->handle_id;
    } else if (active.size() == 1) {
        active[0]->assigned_eye = (active[0]->last_observed_base_x > 0) ? 1 : 0;
        if (active[0]->assigned_eye == 0) {
            m_paired_handle_ids[0] = active[0]->handle_id;
        } else {
            m_paired_handle_ids[1] = active[0]->handle_id;
        }
    } else {
        for (auto it = active.rbegin(); it != active.rend(); ++it) {
            TrackedFeatureInfo* cand = *it;
            if (cand->width == 0 || cand->height == 0) {
                continue;
            }
            if (cand->height * 4u >= cand->width * 3u) {
                cand->assigned_eye = (cand->last_observed_base_x > 0) ? 1 : 0;
                m_paired_handle_ids[cand->assigned_eye == 0 ? 0 : 1] = cand->handle_id;
                break;
            }
        }
    }

    LogInfo("[VIPLE-GAME-MV] Paired NGX handles (active=%zu): Left=Id:%u, Right=Id:%u",
            active.size(),
            m_paired_handle_ids[0],
            m_paired_handle_ids[1]);
}

TrackedFeatureInfo& VipleNativeD3D12MvPlugin::LateRegisterHandleOnEvaluateLocked(
    const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params,
    const EyeSubrectMetadata& subrect,
    const D3D12_RESOURCE_DESC& mv_desc,
    const D3D12_RESOURCE_DESC& color_desc,
    bool has_color) {
    TrackedFeatureInfo info{};
    info.handle = handle;
    info.handle_id = handle->Id;
    info.feature_id = NVSDK_NGX_Feature_SuperSampling;
    info.late_registered = true;

    int flags = 0;
    if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
        info.create_flags = flags;
    } else {
        info.create_flags = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    }

    uint32_t infer_w = subrect.render_w;
    uint32_t infer_h = subrect.render_h;
    if (infer_w == 0 || infer_h == 0) {
        unsigned int pw = 0, ph = 0;
        params->Get(NVSDK_NGX_Parameter_Width, &pw);
        params->Get(NVSDK_NGX_Parameter_Height, &ph);
        if (pw > 0 && ph > 0) {
            infer_w = pw;
            infer_h = ph;
        } else if (has_color && color_desc.Width > 0) {
            infer_w = (subrect.color_base_x > 0) ? subrect.color_base_x : static_cast<uint32_t>(color_desc.Width);
            infer_h = static_cast<uint32_t>(color_desc.Height);
        } else {
            infer_w = static_cast<uint32_t>(mv_desc.Width);
            infer_h = static_cast<uint32_t>(mv_desc.Height);
        }
    }

    uint32_t infer_out_w = static_cast<uint32_t>(mv_desc.Width);
    uint32_t infer_out_h = static_cast<uint32_t>(mv_desc.Height);
    unsigned int pow = 0, poh = 0;
    if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_OutWidth, &pow)) &&
        NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_OutHeight, &poh)) &&
        pow > 0 && poh > 0) {
        infer_out_w = pow;
        infer_out_h = poh;
    }

    if (mv_desc.Width > 0 && mv_desc.Width <= infer_w && infer_out_w > infer_w) {
        info.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    }

    info.width = infer_w;
    info.height = infer_h;
    info.out_width = infer_out_w;
    info.out_height = infer_out_h;
    info.create_order = ++m_feature_create_seq;
    info.last_observed_base_x = static_cast<int>(std::max({
        subrect.color_base_x, subrect.depth_base_x, subrect.mv_base_x, subrect.output_base_x}));
    m_tracked_features[handle] = info;
    ReassignTrackedHandleEyesLocked();

    LogInfo("[VIPLE-GAME-MV] Late-registered NGX Handle=%p (Id=%u, order=%llu, eye=%d): "
            "inferred In=(%ux%u), Out=(%ux%u), Flags=0x%x, BaseX=%d",
            static_cast<const void*>(handle),
            info.handle_id,
            static_cast<unsigned long long>(info.create_order),
            m_tracked_features[handle].assigned_eye,
            info.width, info.height, info.out_width, info.out_height,
            info.create_flags,
            info.last_observed_base_x);
    return m_tracked_features[handle];
}

void VipleNativeD3D12MvPlugin::RecordIncompleteGameFrameLocked() {
    m_game_frame_index++;
    m_stats_window_game_frames++;
    m_stats_incomplete_game_frames++;
    m_ipc_frames_dropped_incomplete.fetch_add(1, std::memory_order_relaxed);
    m_ipc_window_dropped_incomplete.fetch_add(1, std::memory_order_relaxed);
    if (m_dump_remaining_frames > 0) {
        m_dump_skipped_incomplete++;
    }
    m_group_eye_ready[0] = false;
    m_group_eye_ready[1] = false;
    m_group_eye_meta[0] = EyeEvalMetadata{};
    m_group_eye_meta[1] = EyeEvalMetadata{};
}

void VipleNativeD3D12MvPlugin::ProcessEvaluateFeaturePre(
    ID3D12GraphicsCommandList* cmd_list,
    const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_evals_since_present++;
    m_seen_any_eval = true;

    ID3D12Resource* mv_res = nullptr;
    ID3D12Resource* depth_res = nullptr;
    ID3D12Resource* color_res = nullptr;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    int reset = 0;

    params->Get(NVSDK_NGX_Parameter_MotionVectors, &mv_res);
    params->Get(NVSDK_NGX_Parameter_Depth, &depth_res);
    params->Get(NVSDK_NGX_Parameter_Color, &color_res);
    if (NVSDK_NGX_FAILED(params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mv_scale_x))) {
        mv_scale_x = 1.0f;
    }
    if (NVSDK_NGX_FAILED(params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &mv_scale_y))) {
        mv_scale_y = 1.0f;
    }
    params->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &jitter_x);
    params->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &jitter_y);
    params->Get(NVSDK_NGX_Parameter_Reset, &reset);

    EyeSubrectMetadata subrect{};
    unsigned int tmp_u = 0;
    auto take_u = [&](const char* name, uint32_t& dst, bool& has) {
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(name, &tmp_u))) {
            dst = tmp_u;
            has = true;
        }
    };
    take_u(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, subrect.color_base_x, subrect.has_color_base_x);
    take_u(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, subrect.color_base_y, subrect.has_color_base_y);
    take_u(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, subrect.depth_base_x, subrect.has_depth_base_x);
    take_u(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, subrect.depth_base_y, subrect.has_depth_base_y);
    tmp_u = 0;
    if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &tmp_u)) ||
        NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_NoDot_X, &tmp_u))) {
        subrect.mv_base_x = tmp_u;
        subrect.has_mv_base_x = true;
    }
    tmp_u = 0;
    if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &tmp_u)) ||
        NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_NoDot_Y, &tmp_u))) {
        subrect.mv_base_y = tmp_u;
        subrect.has_mv_base_y = true;
    }
    take_u(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, subrect.output_base_x, subrect.has_output_base_x);
    take_u(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, subrect.output_base_y, subrect.has_output_base_y);
    take_u(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, subrect.render_w, subrect.has_render_w);
    take_u(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, subrect.render_h, subrect.has_render_h);

    D3D12_RESOURCE_DESC mv_desc{};
    D3D12_RESOURCE_DESC depth_desc{};
    D3D12_RESOURCE_DESC color_desc{};
    if (mv_res != nullptr) {
        mv_desc = mv_res->GetDesc();
    }
    if (depth_res != nullptr) {
        depth_desc = depth_res->GetDesc();
    }
    if (color_res != nullptr) {
        color_desc = color_res->GetDesc();
    }

    if (mv_res == nullptr) {
        MaybeLogEvalSummaryLocked(handle->Id, "ignored", "no_mv", CurrentPairNameLocked(),
                                  0, 0, 0, 0, 0, 0, subrect, mv_scale_x, mv_scale_y, jitter_x, jitter_y, reset);
        return;
    }

    auto it = m_tracked_features.find(handle);
    if (it == m_tracked_features.end()) {
        LateRegisterHandleOnEvaluateLocked(handle, params, subrect, mv_desc, color_desc, color_res != nullptr);
        it = m_tracked_features.find(handle);
        if (it == m_tracked_features.end()) {
            return;
        }
    }
    TrackedFeatureInfo& feat = it->second;

    const int cur_base_x = static_cast<int>(std::max({
        subrect.color_base_x, subrect.depth_base_x, subrect.mv_base_x, subrect.output_base_x}));
    bool need_repair = false;
    if (subrect.render_w > 0 && subrect.render_h > 0 &&
        (feat.width != subrect.render_w || feat.height != subrect.render_h)) {
        feat.width = subrect.render_w;
        feat.height = subrect.render_h;
        need_repair = true;
    }
    if (feat.last_observed_base_x != cur_base_x) {
        const bool sign_changed =
            (feat.last_observed_base_x < 0) ||
            ((feat.last_observed_base_x > 0) != (cur_base_x > 0));
        feat.last_observed_base_x = cur_base_x;
        if (sign_changed) {
            need_repair = true;
        }
    }
    if (need_repair) {
        ReassignTrackedHandleEyesLocked();
    }

    const uint32_t check_rw = (subrect.render_w > 0) ? subrect.render_w : feat.width;
    const bool is_sbs =
        (color_res != nullptr && check_rw > 0 && color_desc.Width >= static_cast<UINT64>(check_rw) * 2u) ||
        (depth_res != nullptr && check_rw > 0 && depth_desc.Width >= static_cast<UINT64>(check_rw) * 2u);
    if (is_sbs) {
        m_seen_sbs = true;
    }

    int eye = -1;
    const char* eye_source = "ignored";
    if (cur_base_x > 0) {
        eye = 1;
        eye_source = "subrect_base_x";
        m_seen_positive_base_x = true;
        m_pair_by_subrect = true;
    } else if (feat.assigned_eye == 0) {
        const bool has_paired_right = (m_paired_handle_ids[1] != 0);
        if (is_sbs || has_paired_right || m_seen_positive_base_x) {
            eye = 0;
            eye_source = is_sbs ? "sbs" : (m_pair_by_subrect ? "subrect_base_x" : "ngx_handle");
        } else if (feat.width > 0 && feat.height * 4u >= feat.width * 3u) {
            eye = 0;
            eye_source = "ngx_handle";
        }
    } else if (feat.assigned_eye == 1) {
        // 帕魯 Native Stereo：左右眼各一張貼圖，Base.X 都是 0，右眼靠建立順序。
        eye = 1;
        eye_source = "ngx_handle";
    }

    if (m_paired_handle_ids[1] != 0 || m_seen_positive_base_x || m_seen_sbs) {
        if (m_mono) {
            m_mono = false;
            m_mono_streak = 0;
            LogInfo("[VIPLE-GAME-MV] stereo evidence after mono classification; capture resumes");
        }
        if (m_paired_handle_ids[0] != 0 && m_paired_handle_ids[1] != 0) {
            m_stereo_locked = true;
        }
    }

    const char* eye_name = (eye == 0) ? "Left" : ((eye == 1) ? "Right" : "ignored");
    MaybeLogEvalSummaryLocked(
        feat.handle_id, eye_name, eye_source, CurrentPairNameLocked(),
        static_cast<uint32_t>(mv_desc.Width), static_cast<uint32_t>(mv_desc.Height),
        static_cast<uint32_t>(depth_desc.Width), static_cast<uint32_t>(depth_desc.Height),
        static_cast<uint32_t>(color_desc.Width), static_cast<uint32_t>(color_desc.Height),
        subrect, mv_scale_x, mv_scale_y, jitter_x, jitter_y, reset);

    if (eye < 0) {
        return;
    }
    if (m_mono) {
        return;
    }
    // 沒有 Present 與 Execute 的掛勾時，時間戳對不齊，也不改遊戲的 command list。
    if (!m_gfx_hooks_ok.load(std::memory_order_acquire)) {
        return;
    }

    const EyeSubrectMetadata& prev_sr = m_last_subrect[eye];
    const bool sr_changed =
        !m_subrect_logged[eye] ||
        prev_sr.color_base_x != subrect.color_base_x || prev_sr.color_base_y != subrect.color_base_y ||
        prev_sr.depth_base_x != subrect.depth_base_x || prev_sr.depth_base_y != subrect.depth_base_y ||
        prev_sr.mv_base_x != subrect.mv_base_x || prev_sr.mv_base_y != subrect.mv_base_y ||
        prev_sr.output_base_x != subrect.output_base_x || prev_sr.output_base_y != subrect.output_base_y ||
        prev_sr.render_w != subrect.render_w || prev_sr.render_h != subrect.render_h;
    m_last_subrect[eye] = subrect;
    if (sr_changed) {
        m_subrect_logged[eye] = true;
        LogInfo(
            "[VIPLE-GAME-MV] Eye=%s (handle=%u, src=%s) NGX Subrect params: "
            "Color.Base=(%u,%u)[set:%d,%d] Depth.Base=(%u,%u)[set:%d,%d] "
            "MV.Subrect.Base=(%u,%u)[set:%d,%d] Output.Base=(%u,%u)[set:%d,%d] "
            "Render.Subrect.Dim=(%ux%u)[set:%d,%d]",
            eye_name, feat.handle_id, eye_source,
            subrect.color_base_x, subrect.color_base_y, subrect.has_color_base_x ? 1 : 0, subrect.has_color_base_y ? 1 : 0,
            subrect.depth_base_x, subrect.depth_base_y, subrect.has_depth_base_x ? 1 : 0, subrect.has_depth_base_y ? 1 : 0,
            subrect.mv_base_x, subrect.mv_base_y, subrect.has_mv_base_x ? 1 : 0, subrect.has_mv_base_y ? 1 : 0,
            subrect.output_base_x, subrect.output_base_y, subrect.has_output_base_x ? 1 : 0, subrect.has_output_base_y ? 1 : 0,
            subrect.render_w, subrect.render_h, subrect.has_render_w ? 1 : 0, subrect.has_render_h ? 1 : 0);
    }

    // 沒有 UEVR 的 stereo view offset，交叉檢查一律缺席。
    m_stats_offset_missing++;
    if (eye == 0) {
        m_stats_left_calls++;
    } else {
        m_stats_right_calls++;
    }

    if (eye == 0) {
        if (m_group_eye_ready[0] || m_group_eye_ready[1]) {
            RecordIncompleteGameFrameLocked();
        }
    } else if (!m_group_eye_ready[0] || m_group_eye_ready[1]) {
        RecordIncompleteGameFrameLocked();
        return;
    }

    const uint32_t mv_base_x = (subrect.mv_base_x < mv_desc.Width) ? subrect.mv_base_x : 0u;
    const uint32_t mv_base_y = (subrect.mv_base_y < mv_desc.Height) ? subrect.mv_base_y : 0u;
    const uint32_t depth_base_x = (depth_res != nullptr && subrect.depth_base_x < depth_desc.Width) ? subrect.depth_base_x : 0u;
    const uint32_t depth_base_y = (depth_res != nullptr && subrect.depth_base_y < depth_desc.Height) ? subrect.depth_base_y : 0u;
    const uint32_t color_base_x = (color_res != nullptr && subrect.color_base_x < color_desc.Width) ? subrect.color_base_x : 0u;
    const uint32_t color_base_y = (color_res != nullptr && subrect.color_base_y < color_desc.Height) ? subrect.color_base_y : 0u;

    const uint32_t mv_avail_w = static_cast<uint32_t>(mv_desc.Width) - mv_base_x;
    const uint32_t mv_avail_h = static_cast<uint32_t>(mv_desc.Height) - mv_base_y;
    const uint32_t depth_avail_w = (depth_res != nullptr) ? (static_cast<uint32_t>(depth_desc.Width) - depth_base_x) : 0u;
    const uint32_t depth_avail_h = (depth_res != nullptr) ? (static_cast<uint32_t>(depth_desc.Height) - depth_base_y) : 0u;
    const uint32_t color_avail_w = (color_res != nullptr) ? (static_cast<uint32_t>(color_desc.Width) - color_base_x) : 0u;
    const uint32_t color_avail_h = (color_res != nullptr) ? (static_cast<uint32_t>(color_desc.Height) - color_base_y) : 0u;

    uint32_t render_w = mv_avail_w;
    uint32_t render_h = mv_avail_h;
    if (subrect.render_w > 0 && subrect.render_h > 0 &&
        subrect.render_w <= mv_avail_w && subrect.render_h <= mv_avail_h) {
        render_w = subrect.render_w;
        render_h = subrect.render_h;
    } else if (feat.width > 0 && feat.height > 0 &&
               feat.width <= mv_avail_w && feat.height <= mv_avail_h) {
        render_w = feat.width;
        render_h = feat.height;
    } else if (color_res != nullptr && color_avail_w > 0 && color_avail_h > 0 &&
               color_avail_w <= mv_avail_w && color_avail_h <= mv_avail_h) {
        render_w = color_avail_w;
        render_h = color_avail_h;
    }
    if (render_w == 0 || render_h == 0) {
        if (eye == 1 && m_group_eye_ready[0]) {
            RecordIncompleteGameFrameLocked();
        }
        return;
    }

    uint32_t base_w = render_w;
    uint32_t base_h = render_h;
    uint32_t mv_valid_w = std::min<uint32_t>(render_w, mv_avail_w);
    uint32_t mv_valid_h = std::min<uint32_t>(render_h, mv_avail_h);
    if ((feat.create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) == 0 &&
        feat.out_width > render_w &&
        mv_avail_w >= feat.out_width && mv_avail_h >= feat.out_height) {
        base_w = feat.out_width;
        base_h = feat.out_height;
        mv_valid_w = feat.out_width;
        mv_valid_h = feat.out_height;
    }

    const uint32_t raw_mv4_eye_w = std::max(1u, (mv_valid_w + 3u) / 4u);
    const uint32_t raw_mv4_eye_h = std::max(1u, (mv_valid_h + 3u) / 4u);
    const float mv_scale_to_uv_x = mv_scale_x / static_cast<float>(base_w);
    const float mv_scale_to_uv_y = mv_scale_y / static_cast<float>(base_h);

    float jitter_delta_uv_x = 0.0f;
    float jitter_delta_uv_y = 0.0f;
    const bool mv_jittered = (feat.create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
    if (mv_jittered && feat.has_prev_jitter && reset == 0) {
        jitter_delta_uv_x = (jitter_x - feat.prev_jitter_x) / static_cast<float>(render_w);
        jitter_delta_uv_y = (jitter_y - feat.prev_jitter_y) / static_cast<float>(render_h);
    }
    feat.prev_jitter_x = jitter_x;
    feat.prev_jitter_y = jitter_y;
    feat.has_prev_jitter = true;

    m_last_mv_scale_x = mv_scale_x;
    m_last_mv_scale_y = mv_scale_y;
    m_last_render_w = render_w;
    m_last_render_h = render_h;

    const uint32_t eye_grid_w = std::max(1u, (render_w + 7u) / 8u);
    const uint32_t eye_grid_h = std::max(1u, (render_h + 7u) / 8u);
    const bool want_dump = (m_dump_remaining_frames > 0);
    const bool want_raw_mv4 = (want_dump && m_dump_raw_mv4);

    if ((m_eye_grid_w != 0 && m_eye_grid_w != eye_grid_w) ||
        (m_eye_grid_h != 0 && m_eye_grid_h != eye_grid_h) ||
        (want_raw_mv4 && ((m_raw_mv4_eye_w != 0 && m_raw_mv4_eye_w != raw_mv4_eye_w) ||
                          (m_raw_mv4_eye_h != 0 && m_raw_mv4_eye_h != raw_mv4_eye_h)))) {
        if (m_group_eye_ready[0] || m_group_eye_ready[1]) {
            RecordIncompleteGameFrameLocked();
            if (eye == 1) {
                return;
            }
        }
    }

    if (!EnsureD3D12PipelineLocked(cmd_list, eye_grid_w, eye_grid_h, want_raw_mv4, raw_mv4_eye_w, raw_mv4_eye_h)) {
        if (eye == 1 && m_group_eye_ready[0]) {
            RecordIncompleteGameFrameLocked();
        }
        return;
    }

    if (!m_depth_ref_logged) {
        m_depth_ref_logged = true;
        LogInfo("[VIPLE-GAME-MV] depth_ref fixed at 1e-5 (UE5 z_near=0.001 / world_to_meters=100); UEVR projection is not read");
    }
    constexpr float depth_ref = 1e-5f;
    EyeCameraPose cam{};
    cam.world_to_meters = 100.0f;
    cam.has_view_offset = false;
    cam.has_vr_proj = false;

    const uint32_t slot_idx = (m_desc_ring_cursor++) % kDescRingSlots;
    const uint32_t base_desc_idx = slot_idx * kDescsPerSlot;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_base = m_srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_base = m_srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
    cpu_base.ptr += static_cast<SIZE_T>(base_desc_idx) * m_srv_uav_desc_size;
    gpu_base.ptr += static_cast<UINT64>(base_desc_idx) * m_srv_uav_desc_size;

    CreateTexture2DSrvLocked(mv_res, mv_desc.Format, cpu_base, 0);
    if (depth_res != nullptr) {
        CreateTexture2DSrvLocked(depth_res, depth_desc.Format, cpu_base, 1);
    } else {
        CreateTexture2DSrvLocked(m_dummy_tex.Get(), DXGI_FORMAT_R32_FLOAT, cpu_base, 1);
    }
    if (color_res != nullptr && want_dump) {
        CreateTexture2DSrvLocked(color_res, color_desc.Format, cpu_base, 2);
    } else {
        CreateTexture2DSrvLocked(m_dummy_tex.Get(), DXGI_FORMAT_R32_FLOAT, cpu_base, 2);
    }
    CreateTexture2DUavLocked(m_out_mv8_tex.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_base, 3);
    CreateTexture2DUavLocked(m_out_color8_tex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, cpu_base, 4);
    if (want_raw_mv4 && m_out_raw_mv4_tex) {
        CreateTexture2DUavLocked(m_out_raw_mv4_tex.Get(), DXGI_FORMAT_R32G32_FLOAT, cpu_base, 5);
    } else {
        CreateTexture2DUavLocked(m_out_mv8_tex.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, cpu_base, 5);
    }

    if ((mv_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        D3D12_RESOURCE_BARRIER mv_uav_b{};
        mv_uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        mv_uav_b.UAV.pResource = mv_res;
        cmd_list->ResourceBarrier(1, &mv_uav_b);
    }

    ScopedInputStateGuard state_guard(cmd_list);
    state_guard.AddIfNeeded(mv_res, m_assumed_mv_state);
    if (depth_res != nullptr) {
        state_guard.AddIfNeeded(depth_res, m_assumed_depth_state);
    }
    if (color_res != nullptr && want_dump) {
        state_guard.AddIfNeeded(color_res, m_assumed_color_state);
    }
    state_guard.ApplyPreBarriers();

    DownsampleRootConstants rc{};
    rc.mv_valid_dim[0] = mv_valid_w;
    rc.mv_valid_dim[1] = mv_valid_h;
    rc.depth_valid_dim[0] = (depth_res != nullptr) ? std::min<uint32_t>(render_w, depth_avail_w) : render_w;
    rc.depth_valid_dim[1] = (depth_res != nullptr) ? std::min<uint32_t>(render_h, depth_avail_h) : render_h;
    rc.color_valid_dim[0] = (color_res != nullptr) ? std::min<uint32_t>(render_w, color_avail_w) : render_w;
    rc.color_valid_dim[1] = (color_res != nullptr) ? std::min<uint32_t>(render_h, color_avail_h) : render_h;
    rc.eye_grid_dim[0] = eye_grid_w;
    rc.eye_grid_dim[1] = eye_grid_h;
    rc.eye_index = static_cast<uint32_t>(eye);
    const bool depth_inverted =
        ((feat.create_flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0) || m_default_reverse_z;
    rc.flags = 0u;
    if (depth_res != nullptr) {
        rc.flags |= 1u;
    }
    if (depth_inverted) {
        rc.flags |= 2u;
    }
    if (mv_jittered) {
        rc.flags |= 4u;
    }
    if (want_dump && color_res != nullptr) {
        rc.flags |= 8u;
    }
    rc.mv_scale_to_uv[0] = mv_scale_to_uv_x;
    rc.mv_scale_to_uv[1] = mv_scale_to_uv_y;
    rc.jitter_delta_uv[0] = jitter_delta_uv_x;
    rc.jitter_delta_uv[1] = jitter_delta_uv_y;
    rc.depth_epsilon = 0.05f;
    rc.depth_ref = depth_ref;
    rc.mv_base[0] = mv_base_x;
    rc.mv_base[1] = mv_base_y;
    rc.depth_base[0] = depth_base_x;
    rc.depth_base[1] = depth_base_y;
    rc.color_base[0] = color_base_x;
    rc.color_base[1] = color_base_y;
    rc.raw_mv4_grid_dim[0] = raw_mv4_eye_w;
    rc.raw_mv4_grid_dim[1] = raw_mv4_eye_h;

    ID3D12DescriptorHeap* heaps[] = {m_srv_uav_heap.Get()};
    cmd_list->SetDescriptorHeaps(1, heaps);
    cmd_list->SetComputeRootSignature(m_root_sig.Get());
    cmd_list->SetPipelineState(m_pso.Get());
    cmd_list->SetComputeRoot32BitConstants(0, 24, &rc, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu = gpu_base;
    D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = gpu_base;
    uav_gpu.ptr += 3ull * m_srv_uav_desc_size;
    cmd_list->SetComputeRootDescriptorTable(1, srv_gpu);
    cmd_list->SetComputeRootDescriptorTable(2, uav_gpu);
    cmd_list->Dispatch(eye_grid_w, eye_grid_h, 1);
    if (want_raw_mv4 && m_pso_raw_mv4 && m_out_raw_mv4_tex) {
        cmd_list->SetPipelineState(m_pso_raw_mv4.Get());
        cmd_list->Dispatch((raw_mv4_eye_w + 7u) / 8u, (raw_mv4_eye_h + 7u) / 8u, 1);
    }

    D3D12_RESOURCE_BARRIER uav_barriers[3]{};
    uav_barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_barriers[0].UAV.pResource = m_out_mv8_tex.Get();
    uav_barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_barriers[1].UAV.pResource = m_out_color8_tex.Get();
    uav_barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_barriers[2].UAV.pResource = m_out_raw_mv4_tex.Get();
    const UINT num_uav_barriers = (want_raw_mv4 && m_out_raw_mv4_tex) ? 3u : (want_dump ? 2u : 1u);
    cmd_list->ResourceBarrier(num_uav_barriers, uav_barriers);
    state_guard.RestorePostBarriers();

    EyeEvalMetadata& meta = m_group_eye_meta[eye];
    meta.valid = true;
    meta.eye_index = eye;
    meta.eye_source = eye_source;
    meta.cross_check_offset_eye = -1;
    meta.feature_id = static_cast<int>(feat.feature_id);
    meta.handle_id = feat.handle_id;
    meta.create_flags = feat.create_flags;
    meta.render_w = render_w;
    meta.render_h = render_h;
    meta.mv_valid_w = mv_valid_w;
    meta.mv_valid_h = mv_valid_h;
    meta.base_w = base_w;
    meta.base_h = base_h;
    meta.mv_tex_w = static_cast<uint32_t>(mv_desc.Width);
    meta.mv_tex_h = static_cast<uint32_t>(mv_desc.Height);
    meta.mv_format = static_cast<uint32_t>(mv_desc.Format);
    meta.depth_tex_w = static_cast<uint32_t>(depth_desc.Width);
    meta.depth_tex_h = static_cast<uint32_t>(depth_desc.Height);
    meta.depth_format = static_cast<uint32_t>(depth_desc.Format);
    meta.color_tex_w = static_cast<uint32_t>(color_desc.Width);
    meta.color_tex_h = static_cast<uint32_t>(color_desc.Height);
    meta.color_format = static_cast<uint32_t>(color_desc.Format);
    meta.mv_res_ptr = reinterpret_cast<uintptr_t>(mv_res);
    meta.depth_res_ptr = reinterpret_cast<uintptr_t>(depth_res);
    meta.color_res_ptr = reinterpret_cast<uintptr_t>(color_res);
    meta.mv_scale_x = mv_scale_x;
    meta.mv_scale_y = mv_scale_y;
    meta.mv_scale_to_uv_x = mv_scale_to_uv_x;
    meta.mv_scale_to_uv_y = mv_scale_to_uv_y;
    meta.jitter_x = jitter_x;
    meta.jitter_y = jitter_y;
    meta.jitter_delta_uv_x = jitter_delta_uv_x;
    meta.jitter_delta_uv_y = jitter_delta_uv_y;
    meta.depth_ref = depth_ref;
    meta.reset = reset;
    meta.subrect = subrect;
    meta.cam = cam;
    m_group_eye_ready[eye] = true;

    if (m_group_eye_ready[0] && m_group_eye_ready[1]) {
        m_game_frame_index++;
        m_stats_window_game_frames++;
        m_stats_complete_game_frames++;
        if (m_ipc_connected.load(std::memory_order_acquire)) {
            RecordCompleteStereoIpcToReadbackLocked(cmd_list);
        }
        if (want_dump) {
            RecordCompleteStereoDumpToReadbackLocked(cmd_list);
        }
        m_group_eye_ready[0] = false;
        m_group_eye_ready[1] = false;
        m_group_eye_meta[0] = EyeEvalMetadata{};
        m_group_eye_meta[1] = EyeEvalMetadata{};
    }
}

bool VipleNativeD3D12MvPlugin::EnsureD3D12PipelineLocked(
    ID3D12GraphicsCommandList* cmd_list,
    uint32_t eye_grid_w,
    uint32_t eye_grid_h,
    bool want_raw_mv4,
    uint32_t raw_mv4_eye_w,
    uint32_t raw_mv4_eye_h) {
    ComPtr<ID3D12Device> dev;
    if (FAILED(cmd_list->GetDevice(IID_PPV_ARGS(&dev))) || !dev) {
        return false;
    }
    if (m_device.Get() != dev.Get()) {
        LogWarn("[VIPLE-GAME-MV] D3D12 device changed (%p -> %p); releasing pipeline",
                static_cast<const void*>(m_device.Get()),
                static_cast<const void*>(dev.Get()));
        ReleaseD3D12ResourcesLocked();
        m_device = dev;
        m_device_raw.store(dev.Get(), std::memory_order_release);
    }
    if (!m_root_sig || !m_pso || !m_pso_raw_mv4) {
        if (!CreateComputePipelineLocked()) {
            return false;
        }
    }
    if (!m_srv_uav_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = kDescRingSlots * kDescsPerSlot;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&m_srv_uav_heap)))) {
            LogError("[VIPLE-GAME-MV] Failed to create SRV/UAV descriptor heap");
            return false;
        }
        m_srv_uav_desc_size = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (!m_dummy_tex) {
        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC dummy_desc{};
        dummy_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dummy_desc.Width = 1;
        dummy_desc.Height = 1;
        dummy_desc.DepthOrArraySize = 1;
        dummy_desc.MipLevels = 1;
        dummy_desc.Format = DXGI_FORMAT_R32_FLOAT;
        dummy_desc.SampleDesc.Count = 1;
        dummy_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(m_device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &dummy_desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&m_dummy_tex)))) {
            LogError("[VIPLE-GAME-MV] Failed to create dummy 1x1 SRV texture");
            return false;
        }
    }
    if (!m_out_mv8_tex || !m_out_color8_tex || m_eye_grid_w != eye_grid_w || m_eye_grid_h != eye_grid_h) {
        // §REVIEW-1204（U035）：前幾幀的 command list 可能還在 GPU 上讀寫這兩張（動態解析度會一直走到這裡），不能直接 Reset。
        RetireGpuObjectLocked(m_out_mv8_tex.Detach());
        RetireGpuObjectLocked(m_out_color8_tex.Detach());
        const uint32_t sbs_w = eye_grid_w * 2u;
        const uint32_t sbs_h = eye_grid_h;
        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC tex_desc{};
        tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        tex_desc.Width = sbs_w;
        tex_desc.Height = sbs_h;
        tex_desc.DepthOrArraySize = 1;
        tex_desc.MipLevels = 1;
        tex_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        tex_desc.SampleDesc.Count = 1;
        tex_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        tex_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(m_device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_out_mv8_tex)))) {
            LogError("[VIPLE-GAME-MV] Failed to create OutMv8 texture (%ux%u)", sbs_w, sbs_h);
            return false;
        }
        tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (FAILED(m_device->CreateCommittedResource(
                &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_out_color8_tex)))) {
            LogError("[VIPLE-GAME-MV] Failed to create OutColor8 texture (%ux%u)", sbs_w, sbs_h);
            return false;
        }
        m_eye_grid_w = eye_grid_w;
        m_eye_grid_h = eye_grid_h;
        LogInfo("[VIPLE-GAME-MV] Allocated 1/8 SBS output textures: eye_grid=(%ux%u), sbs_grid=(%ux%u)",
                eye_grid_w, eye_grid_h, sbs_w, sbs_h);
    }
    if (want_raw_mv4 && raw_mv4_eye_w > 0 && raw_mv4_eye_h > 0) {
        if (!m_out_raw_mv4_tex || m_raw_mv4_eye_w != raw_mv4_eye_w || m_raw_mv4_eye_h != raw_mv4_eye_h) {
            RetireGpuObjectLocked(m_out_raw_mv4_tex.Detach());  // §REVIEW-1204（U035）：同上
            const uint32_t raw_sbs_w = raw_mv4_eye_w * 2u;
            const uint32_t raw_sbs_h = raw_mv4_eye_h;
            D3D12_HEAP_PROPERTIES default_heap{};
            default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC raw_desc{};
            raw_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            raw_desc.Width = raw_sbs_w;
            raw_desc.Height = raw_sbs_h;
            raw_desc.DepthOrArraySize = 1;
            raw_desc.MipLevels = 1;
            raw_desc.Format = DXGI_FORMAT_R32G32_FLOAT;
            raw_desc.SampleDesc.Count = 1;
            raw_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            raw_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(m_device->CreateCommittedResource(
                    &default_heap, D3D12_HEAP_FLAG_NONE, &raw_desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_out_raw_mv4_tex)))) {
                LogError("[VIPLE-GAME-MV] Failed to create OutRawMv4 texture (%ux%u)", raw_sbs_w, raw_sbs_h);
                return false;
            }
            m_raw_mv4_eye_w = raw_mv4_eye_w;
            m_raw_mv4_eye_h = raw_mv4_eye_h;
            LogInfo("[VIPLE-GAME-MV] Allocated 1/4 raw MV SBS output texture (RG32F): eye_grid=(%ux%u), sbs_grid=(%ux%u)",
                    raw_mv4_eye_w, raw_mv4_eye_h, raw_sbs_w, raw_sbs_h);
        }
    }
    if (!m_readback_fence) {
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_readback_fence)))) {
            LogError("[VIPLE-GAME-MV] Failed to create D3D12 readback fence");
            return false;
        }
        m_fence_counter = 0;
    }
    if (!m_ipc_fence) {
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_ipc_fence)))) {
            LogError("[VIPLE-GAME-MV-IPC] Failed to create D3D12 IPC readback fence");
            return false;
        }
        m_ipc_fence_counter = 0;
    }
    return true;
}

bool VipleNativeD3D12MvPlugin::CompileCsEntryLocked(const char* entry_point, ComPtr<ID3DBlob>& out_blob) {
    ComPtr<ID3DBlob> err_blob;
    const fs::path hlsl_path = m_plugin_dir / L"cs_downsample_mv_8x8.hlsl";
    const UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const std::string hlsl_utf8 = PathToUtf8(hlsl_path);
    HRESULT hr = E_FAIL;
    std::error_code ec;
    if (fs::exists(hlsl_path, ec)) {
        hr = D3DCompileFromFile(hlsl_path.c_str(), nullptr, nullptr, entry_point, "cs_5_0",
                                compile_flags, 0, &out_blob, &err_blob);
        if (SUCCEEDED(hr) && out_blob) {
            LogInfo("[VIPLE-GAME-MV] Compiled %s from file: %s", entry_point, hlsl_utf8.c_str());
            return true;
        }
        LogWarn("[VIPLE-GAME-MV] D3DCompileFromFile(%s) failed (%s), falling back to embedded HLSL",
                entry_point,
                err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "unknown");
        err_blob.Reset();
    }
    hr = D3DCompile(kEmbeddedDownsampleHlsl, std::strlen(kEmbeddedDownsampleHlsl),
                    "cs_downsample_mv_8x8_embedded.hlsl", nullptr, nullptr, entry_point, "cs_5_0",
                    compile_flags, 0, &out_blob, &err_blob);
    if (FAILED(hr) || !out_blob) {
        LogError("[VIPLE-GAME-MV] Failed to compile embedded %s: %s",
                 entry_point,
                 err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "unknown");
        return false;
    }
    LogInfo("[VIPLE-GAME-MV] Compiled %s from embedded HLSL source", entry_point);
    return true;
}

bool VipleNativeD3D12MvPlugin::CreateComputePipelineLocked() {
    ComPtr<ID3DBlob> cs_blob;
    ComPtr<ID3DBlob> cs_raw4_blob;
    if (!CompileCsEntryLocked("cs_downsample_mv_8x8", cs_blob) ||
        !CompileCsEntryLocked("cs_downsample_raw_mv_4x4", cs_raw4_blob)) {
        return false;
    }
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 3;
    srv_range.BaseShaderRegister = 0;
    srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = 3;
    uav_range.BaseShaderRegister = 0;
    uav_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER root_params[3]{};
    root_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    root_params[0].Constants.ShaderRegister = 0;
    root_params[0].Constants.Num32BitValues = 24;
    root_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_params[1].DescriptorTable.NumDescriptorRanges = 1;
    root_params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    root_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    root_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    root_params[2].DescriptorTable.NumDescriptorRanges = 1;
    root_params[2].DescriptorTable.pDescriptorRanges = &uav_range;
    root_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 3;
    rs_desc.pParameters = root_params;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> sig_blob;
    ComPtr<ID3DBlob> rs_err_blob;
    HRESULT hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig_blob, &rs_err_blob);
    if (FAILED(hr) || !sig_blob) {
        LogError("[VIPLE-GAME-MV] D3D12SerializeRootSignature failed: %s",
                 rs_err_blob ? static_cast<const char*>(rs_err_blob->GetBufferPointer()) : "unknown");
        return false;
    }
    hr = m_device->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(&m_root_sig));
    if (FAILED(hr) || !m_root_sig) {
        LogError("[VIPLE-GAME-MV] CreateRootSignature failed (hr=0x%08x)", static_cast<unsigned>(hr));
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = m_root_sig.Get();
    pso_desc.CS.pShaderBytecode = cs_blob->GetBufferPointer();
    pso_desc.CS.BytecodeLength = cs_blob->GetBufferSize();
    hr = m_device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&m_pso));
    if (FAILED(hr) || !m_pso) {
        LogError("[VIPLE-GAME-MV] CreateComputePipelineState(cs_downsample_mv_8x8) failed (hr=0x%08x)",
                 static_cast<unsigned>(hr));
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_raw4_desc{};
    pso_raw4_desc.pRootSignature = m_root_sig.Get();
    pso_raw4_desc.CS.pShaderBytecode = cs_raw4_blob->GetBufferPointer();
    pso_raw4_desc.CS.BytecodeLength = cs_raw4_blob->GetBufferSize();
    hr = m_device->CreateComputePipelineState(&pso_raw4_desc, IID_PPV_ARGS(&m_pso_raw_mv4));
    if (FAILED(hr) || !m_pso_raw_mv4) {
        LogError("[VIPLE-GAME-MV] CreateComputePipelineState(cs_downsample_raw_mv_4x4) failed (hr=0x%08x)",
                 static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void VipleNativeD3D12MvPlugin::CreateTexture2DSrvLocked(
    ID3D12Resource* res, DXGI_FORMAT raw_fmt, D3D12_CPU_DESCRIPTOR_HANDLE base_cpu, uint32_t offset_slots) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = GetSrvFormatForResource(raw_fmt);
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MostDetailedMip = 0;
    srv_desc.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = base_cpu;
    dst.ptr += static_cast<SIZE_T>(offset_slots) * m_srv_uav_desc_size;
    m_device->CreateShaderResourceView(res, &srv_desc, dst);
}

void VipleNativeD3D12MvPlugin::CreateTexture2DUavLocked(
    ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE base_cpu, uint32_t offset_slots) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
    uav_desc.Format = fmt;
    uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = base_cpu;
    dst.ptr += static_cast<SIZE_T>(offset_slots) * m_srv_uav_desc_size;
    m_device->CreateUnorderedAccessView(res, nullptr, &uav_desc, dst);
}

// §REVIEW-1204（U035）：遊戲的 command list 不替我們錄進去的物件加參照，物件要活到 GPU 做完。換尺寸、換裝置時改交到這裡
// （接手 Detach 出來的那個參照），等遊戲佇列上的 fence 過了才 Release。obj 可以是空的。
void VipleNativeD3D12MvPlugin::RetireGpuObjectLocked(IUnknown* obj) {
    if (obj == nullptr) {
        return;
    }
    RetiredGpuObject r{};
    r.obj            = obj;
    r.retire_present = m_present_count;
    r.device         = m_device.Get();
    m_retired_gpu.push_back(r);
}

// 在遊戲佇列上替退役物件補一個 Signal。IPC／dump 的 fence 只在有讀回時才 Signal，沒連上 server 也會 Dispatch，所以另外用一支。
// 平常隔 kRetireMinPresents 次 Present 才 Signal，讓退役前已錄好、還沒送出的 command list 先送出，Signal 才排在它們後面。
// force＝不等，換裝置與卸載用（之後就拿不到這條佇列）。
void VipleNativeD3D12MvPlugin::SignalRetiredGpuObjectsLocked(bool force) {
    const auto due = [this, force](const RetiredGpuObject& r) {
        return r.fence == nullptr && r.device == m_device.Get() &&
               (force || m_present_count - r.retire_present >= kRetireMinPresents);
    };
    if (std::none_of(m_retired_gpu.begin(), m_retired_gpu.end(), due)) {
        return;
    }
    ComPtr<ID3D12CommandQueue> cmd_queue;
    {
        std::lock_guard<std::mutex> qlock(m_queue_mutex);
        cmd_queue = m_game_queue;
    }
    if (!cmd_queue || !m_device) {
        return;
    }
    if (!m_retire_fence) {
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_retire_fence)))) {
            return;
        }
        m_retire_fence_counter = 0;
    }
    const uint64_t fv = m_retire_fence_counter + 1u;
    if (FAILED(cmd_queue->Signal(m_retire_fence.Get(), fv))) {
        return;
    }
    m_retire_fence_counter = fv;
    for (auto& r : m_retired_gpu) {
        if (due(r)) {
            r.fence = m_retire_fence.Get();
            r.fence->AddRef();
            r.fence_value = fv;
        }
    }
}

// 放掉 GPU 已經用完的。裝置移除時完成值是 UINT64_MAX，會直接放掉。
void VipleNativeD3D12MvPlugin::ReleaseRetiredGpuObjectsLocked() {
    for (auto it = m_retired_gpu.begin(); it != m_retired_gpu.end();) {
        const bool done = (it->fence != nullptr)
                              ? (it->fence->GetCompletedValue() >= it->fence_value)
                              : (m_present_count - it->retire_present >= kRetireFallbackPresents);
        if (!done) {
            ++it;
            continue;
        }
        it->obj->Release();
        if (it->fence != nullptr) {
            it->fence->Release();
        }
        it = m_retired_gpu.erase(it);
    }
}

void VipleNativeD3D12MvPlugin::ReleaseD3D12ResourcesLocked() {
    // §REVIEW-1204（U035）：在途的 command list 與 Signal 可能還用著這些物件，全部走退役佇列。
    RetireGpuObjectLocked(m_pso.Detach());
    RetireGpuObjectLocked(m_pso_raw_mv4.Detach());
    RetireGpuObjectLocked(m_root_sig.Detach());
    RetireGpuObjectLocked(m_srv_uav_heap.Detach());
    RetireGpuObjectLocked(m_dummy_tex.Detach());
    RetireGpuObjectLocked(m_out_mv8_tex.Detach());
    RetireGpuObjectLocked(m_out_color8_tex.Detach());
    RetireGpuObjectLocked(m_out_raw_mv4_tex.Detach());
    RetireGpuObjectLocked(m_readback_fence.Detach());
    RetireGpuObjectLocked(m_ipc_fence.Detach());
    for (auto& slot : m_readback_slots) {
        RetireGpuObjectLocked(slot.mv8_buf.Detach());
        RetireGpuObjectLocked(slot.color8_buf.Detach());
        RetireGpuObjectLocked(slot.raw_mv4_buf.Detach());
        slot.allocated_mv8_bytes = 0;
        slot.allocated_color8_bytes = 0;
        slot.allocated_raw_mv4_bytes = 0;
        slot.pending_fence_value = 0;
        slot.in_use.store(false, std::memory_order_release);
    }
    for (auto& slot : m_ipc_rb_slots) {
        RetireGpuObjectLocked(slot.mv8_buf.Detach());
        slot.allocated_bytes = 0;
        slot.pending_fence_value = 0;
        slot.in_use.store(false, std::memory_order_release);
    }
    SignalRetiredGpuObjectsLocked(true);  // 要在下面放掉 m_game_queue 與 m_device 之前
    m_retire_fence.Reset();               // 下一個裝置要自己的 fence；退役佇列裡的每一筆各有參照
    m_staged_dump_tasks.clear();
    m_staged_ipc_tasks.clear();
    {
        std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
        m_ipc_publish_queue.clear();
    }
    {
        std::lock_guard<std::mutex> qlock(m_queue_mutex);
        m_game_queue.Reset();
        m_game_queue_raw.store(nullptr, std::memory_order_release);
        for (auto& p : m_recent_cmd_lists) {
            p = nullptr;
        }
    }
    m_group_eye_ready[0] = false;
    m_group_eye_ready[1] = false;
    m_group_eye_meta[0] = EyeEvalMetadata{};
    m_group_eye_meta[1] = EyeEvalMetadata{};
    m_device_raw.store(nullptr, std::memory_order_release);
    m_device.Reset();
    m_eye_grid_w = 0;
    m_eye_grid_h = 0;
    m_raw_mv4_eye_w = 0;
    m_raw_mv4_eye_h = 0;
}

void VipleNativeD3D12MvPlugin::CheckDumpTriggerFileLocked() {
    if (m_dump_remaining_frames > 0 || m_dump_batch_in_flight.load(std::memory_order_acquire)) {
        return;
    }
    if ((m_present_count % 15ull) != 0ull && m_present_count > 1ull) {
        return;
    }
    const fs::path trigger_path = m_plugin_dir / L"viple_mv_dump.txt";
    std::error_code ec;
    if (!fs::exists(trigger_path, ec)) {
        return;
    }
    uint32_t requested_frames = 10u;
    bool want_raw = false;
    {
        std::ifstream ifs(trigger_path);
        std::string tok;
        bool parsed_count = false;
        while (ifs >> tok) {
            std::string lower_tok = tok;
            std::transform(lower_tok.begin(), lower_tok.end(), lower_tok.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lower_tok == "raw") {
                want_raw = true;
            } else if (!parsed_count) {
                char* end_ptr = nullptr;
                unsigned long val = std::strtoul(tok.c_str(), &end_ptr, 10);
                if (end_ptr != tok.c_str() && val > 0) {
                    requested_frames = std::clamp(static_cast<uint32_t>(val), 1u, 600u);
                    parsed_count = true;
                }
            }
        }
    }
    const fs::path dump_dir = m_plugin_dir / L"dump";
    fs::create_directories(dump_dir, ec);
    m_dump_remaining_frames = requested_frames;
    m_dump_raw_mv4 = want_raw;
    m_dump_seq_counter = 0;
    m_dump_skipped_incomplete = 0;
    m_staged_dump_tasks.clear();
    m_group_eye_ready[0] = false;
    m_group_eye_ready[1] = false;
    m_group_eye_meta[0] = EyeEvalMetadata{};
    m_group_eye_meta[1] = EyeEvalMetadata{};
    m_dump_batch_in_flight.store(true, std::memory_order_release);
    const std::string dump_utf8 = PathToUtf8(dump_dir);
    LogInfo("[VIPLE-GAME-MV] Detected viple_mv_dump.txt: scheduling %u complete stereo game frames (raw_mv4=%s) to %s",
            requested_frames, want_raw ? "true" : "false", dump_utf8.c_str());
}

bool VipleNativeD3D12MvPlugin::EnsureReadbackSlotBuffersLocked(
    uint32_t slot_idx, uint32_t sbs_w, uint32_t sbs_h,
    uint32_t& out_mv8_pitch, uint32_t& out_color8_pitch,
    bool want_raw_mv4, uint32_t raw_sbs_w, uint32_t raw_sbs_h, uint32_t& out_raw_mv4_pitch) {
    out_mv8_pitch = AlignUp(sbs_w * 8u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    out_color8_pitch = AlignUp(sbs_w * 4u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    out_raw_mv4_pitch = want_raw_mv4 ? AlignUp(raw_sbs_w * 8u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) : 0u;
    const uint64_t mv8_total_bytes = static_cast<uint64_t>(out_mv8_pitch) * sbs_h;
    const uint64_t color8_total_bytes = static_cast<uint64_t>(out_color8_pitch) * sbs_h;
    const uint64_t raw_mv4_total_bytes = static_cast<uint64_t>(out_raw_mv4_pitch) * raw_sbs_h;
    ReadbackSlotResources& slot = m_readback_slots[slot_idx];
    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    auto make_buf = [&](ComPtr<ID3D12Resource>& buf, uint64_t& allocated, uint64_t bytes, const char* what) -> bool {
        if (buf && allocated >= bytes) {
            return true;
        }
        buf.Reset();
        D3D12_RESOURCE_DESC buf_desc{};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = bytes;
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.Format = DXGI_FORMAT_UNKNOWN;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(m_device->CreateCommittedResource(
                &rb_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)))) {
            LogError("[VIPLE-GAME-MV] Failed to create %s readback buffer", what);
            return false;
        }
        allocated = bytes;
        return true;
    };
    if (!make_buf(slot.mv8_buf, slot.allocated_mv8_bytes, mv8_total_bytes, "mv8")) {
        return false;
    }
    if (!make_buf(slot.color8_buf, slot.allocated_color8_bytes, color8_total_bytes, "color8")) {
        return false;
    }
    if (want_raw_mv4 && raw_mv4_total_bytes > 0) {
        if (!make_buf(slot.raw_mv4_buf, slot.allocated_raw_mv4_bytes, raw_mv4_total_bytes, "raw_mv4")) {
            return false;
        }
    }
    return true;
}

void VipleNativeD3D12MvPlugin::RecordCompleteStereoDumpToReadbackLocked(ID3D12GraphicsCommandList* cmd_list) {
    if (!m_out_mv8_tex || !m_out_color8_tex || m_eye_grid_w == 0 || m_eye_grid_h == 0) {
        return;
    }
    if (!m_group_eye_ready[0] || !m_group_eye_ready[1] || m_dump_remaining_frames == 0) {
        return;
    }
    const bool copy_raw_mv4 = (m_dump_raw_mv4 && m_out_raw_mv4_tex && m_raw_mv4_eye_w > 0 && m_raw_mv4_eye_h > 0);
    const uint64_t completed_fv = m_readback_fence ? m_readback_fence->GetCompletedValue() : 0u;
    uint32_t chosen = UINT32_MAX;
    for (uint32_t i = 0; i < kReadbackSlots; ++i) {
        uint32_t candidate = (m_readback_cursor + i) % kReadbackSlots;
        if (!m_readback_slots[candidate].in_use.load(std::memory_order_acquire) &&
            completed_fv >= m_readback_slots[candidate].pending_fence_value) {  // §REVIEW-1204（U036）
            chosen = candidate;
            m_readback_cursor = (candidate + 1u) % kReadbackSlots;
            break;
        }
    }
    if (chosen == UINT32_MAX) {
        LogWarn("[VIPLE-GAME-MV] All readback slots busy, skipping dump copy for this game frame");
        return;
    }
    const uint32_t sbs_w = m_eye_grid_w * 2u;
    const uint32_t sbs_h = m_eye_grid_h;
    const uint32_t raw_sbs_w = copy_raw_mv4 ? (m_raw_mv4_eye_w * 2u) : 0u;
    const uint32_t raw_sbs_h = copy_raw_mv4 ? m_raw_mv4_eye_h : 0u;
    uint32_t mv8_pitch = 0, color8_pitch = 0, raw_mv4_pitch = 0;
    if (!EnsureReadbackSlotBuffersLocked(chosen, sbs_w, sbs_h, mv8_pitch, color8_pitch,
                                         copy_raw_mv4, raw_sbs_w, raw_sbs_h, raw_mv4_pitch)) {
        return;
    }
    ReadbackSlotResources& slot = m_readback_slots[chosen];
    slot.in_use.store(true, std::memory_order_release);
    D3D12_RESOURCE_BARRIER to_copy[3]{};
    to_copy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy[0].Transition.pResource = m_out_mv8_tex.Get();
    to_copy[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy[1].Transition.pResource = m_out_color8_tex.Get();
    to_copy[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    to_copy[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy[2].Transition.pResource = m_out_raw_mv4_tex.Get();
    to_copy[2].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy[2].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy[2].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd_list->ResourceBarrier(copy_raw_mv4 ? 3u : 2u, to_copy);

    auto copy_tex = [&](ID3D12Resource* src, ID3D12Resource* dst, DXGI_FORMAT fmt, UINT w, UINT h, UINT pitch) {
        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = src;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = dst;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint.Offset = 0;
        dst_loc.PlacedFootprint.Footprint.Format = fmt;
        dst_loc.PlacedFootprint.Footprint.Width = w;
        dst_loc.PlacedFootprint.Footprint.Height = h;
        dst_loc.PlacedFootprint.Footprint.Depth = 1;
        dst_loc.PlacedFootprint.Footprint.RowPitch = pitch;
        cmd_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
    };
    copy_tex(m_out_mv8_tex.Get(), slot.mv8_buf.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, sbs_w, sbs_h, mv8_pitch);
    copy_tex(m_out_color8_tex.Get(), slot.color8_buf.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, sbs_w, sbs_h, color8_pitch);
    if (copy_raw_mv4 && slot.raw_mv4_buf) {
        copy_tex(m_out_raw_mv4_tex.Get(), slot.raw_mv4_buf.Get(), DXGI_FORMAT_R32G32_FLOAT, raw_sbs_w, raw_sbs_h, raw_mv4_pitch);
    }
    D3D12_RESOURCE_BARRIER to_uav[3] = {to_copy[0], to_copy[1], to_copy[2]};
    std::swap(to_uav[0].Transition.StateBefore, to_uav[0].Transition.StateAfter);
    std::swap(to_uav[1].Transition.StateBefore, to_uav[1].Transition.StateAfter);
    std::swap(to_uav[2].Transition.StateBefore, to_uav[2].Transition.StateAfter);
    cmd_list->ResourceBarrier(copy_raw_mv4 ? 3u : 2u, to_uav);

    FrameDumpMetadata task{};
    task.game_frame_index = m_game_frame_index;
    task.present_frame_index = m_present_count;
    task.dump_seq_index = m_dump_seq_counter++;
    task.dump_skipped_incomplete = m_dump_skipped_incomplete;
    task.eye_grid_w = m_eye_grid_w;
    task.eye_grid_h = m_eye_grid_h;
    task.sbs_grid_w = sbs_w;
    task.sbs_grid_h = sbs_h;
    task.mv8_row_pitch = mv8_pitch;
    task.color8_row_pitch = color8_pitch;
    task.dump_raw_mv4 = copy_raw_mv4;
    task.raw_mv4_eye_w = copy_raw_mv4 ? m_raw_mv4_eye_w : 0u;
    task.raw_mv4_eye_h = copy_raw_mv4 ? m_raw_mv4_eye_h : 0u;
    task.raw_mv4_sbs_w = raw_sbs_w;
    task.raw_mv4_sbs_h = raw_sbs_h;
    task.raw_mv4_row_pitch = raw_mv4_pitch;
    task.readback_slot = chosen;
    task.eyes[0] = m_group_eye_meta[0];
    task.eyes[1] = m_group_eye_meta[1];
    task.hmd_pose_valid = false;
    m_dump_remaining_frames--;
    task.is_last_in_batch = (m_dump_remaining_frames == 0);
    m_staged_dump_tasks.push_back(std::move(task));
}

void VipleNativeD3D12MvPlugin::SubmitAsyncDumpOnPresentLocked() {
    if (m_staged_dump_tasks.empty() || !m_readback_fence) {
        return;
    }
    ComPtr<ID3D12CommandQueue> cmd_queue;
    {
        std::lock_guard<std::mutex> qlock(m_queue_mutex);
        cmd_queue = m_game_queue;
    }
    if (!cmd_queue) {
        LogWarn("[VIPLE-GAME-MV] no command queue at present; dump readback not signaled");
        return;
    }
    const uint64_t fv = m_fence_counter + 1u;
    if (FAILED(cmd_queue->Signal(m_readback_fence.Get(), fv))) {
        LogError("[VIPLE-GAME-MV] CommandQueue::Signal failed on present");
        return;
    }
    m_fence_counter = fv;  // §REVIEW-1204（U036）：Signal 成功才算數
    {
        std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
        while (!m_staged_dump_tasks.empty()) {
            FrameDumpMetadata task = std::move(m_staged_dump_tasks.front());
            m_staged_dump_tasks.pop_front();
            task.fence_value = fv;
            task.present_frame_index = m_present_count;
            if (task.readback_slot < kReadbackSlots) {
                m_readback_slots[task.readback_slot].pending_fence_value = fv;
            }
            m_dump_queue.push_back(std::move(task));
        }
    }
    m_dump_cv.notify_one();
}

void VipleNativeD3D12MvPlugin::StartDumpWorker() {
    if (m_worker_running.exchange(true)) {
        return;
    }
    m_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_dump_worker = std::thread([this]() { DumpWorkerLoop(); });
}

void VipleNativeD3D12MvPlugin::DumpWorkerLoop() {
    while (m_worker_running.load(std::memory_order_acquire)) {
        FrameDumpMetadata task{};
        {
            std::unique_lock<std::mutex> qlock(m_dump_queue_mutex);
            m_dump_cv.wait(qlock, [this]() {
                return !m_dump_queue.empty() || !m_worker_running.load(std::memory_order_acquire);
            });
            if (!m_worker_running.load(std::memory_order_acquire) && m_dump_queue.empty()) {
                break;
            }
            task = std::move(m_dump_queue.front());
            m_dump_queue.pop_front();
        }
        ProcessDumpTaskOnWorker(task);
    }
}

void VipleNativeD3D12MvPlugin::ProcessDumpTaskOnWorker(const FrameDumpMetadata& task) {
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> mv8_buf;
    ComPtr<ID3D12Resource> color8_buf;
    ComPtr<ID3D12Resource> raw_mv4_buf;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        fence = m_readback_fence;
        if (task.readback_slot < kReadbackSlots) {
            mv8_buf     = m_readback_slots[task.readback_slot].mv8_buf;
            color8_buf  = m_readback_slots[task.readback_slot].color8_buf;
            raw_mv4_buf = m_readback_slots[task.readback_slot].raw_mv4_buf;
        }
    }

    auto release_slot = [this, &task]() {
        if (task.readback_slot < kReadbackSlots) {
            m_readback_slots[task.readback_slot].in_use.store(false, std::memory_order_release);
        }
        if (task.is_last_in_batch) {
            std::error_code ec;
            const fs::path trigger_path = m_plugin_dir / L"viple_mv_dump.txt";
            fs::remove(trigger_path, ec);
            m_dump_batch_in_flight.store(false, std::memory_order_release);
            LogInfo(
                "[VIPLE-GAME-MV] Finished dumping batch (%u stereo game frames, skipped_incomplete=%u), "
                "removed trigger file viple_mv_dump.txt",
                task.dump_seq_index + 1u,
                task.dump_skipped_incomplete);
        }
    };

    if (!fence || !mv8_buf || !color8_buf) {
        release_slot();
        return;
    }

    // §REVIEW-1204（U036）：GPU 還沒寫完就不讀、不寫檔。slot 可以先放掉，pending_fence_value 會擋到 GPU 做完才重用。
    if (!WaitFenceValueWithin(fence.Get(), task.fence_value, m_fence_event, 2000u)) {
        LogWarn("[VIPLE-GAME-MV] dump readback fence not reached within 2000 ms; skipping seq=%u", task.dump_seq_index);
        release_slot();
        return;
    }

    const fs::path dump_dir = m_plugin_dir / L"dump";
    std::error_code ec;
    fs::create_directories(dump_dir, ec);

    char base_name[64]{};
    std::snprintf(base_name, sizeof(base_name), "%04u", task.dump_seq_index);
    const std::string mv_bin_filename     = std::string("mv8_") + base_name + ".bin";
    const std::string mv_json_filename    = std::string("mv8_") + base_name + ".json";
    const std::string col_png_filename    = std::string("color8_") + base_name + ".png";
    const std::string raw_mv_bin_filename = std::string("mv4_raw_") + base_name + ".bin";

    const fs::path mv_bin_path     = dump_dir / mv_bin_filename;
    const fs::path mv_json_path    = dump_dir / mv_json_filename;
    const fs::path col_png_path    = dump_dir / col_png_filename;
    const fs::path raw_mv_bin_path = dump_dir / raw_mv_bin_filename;

    DepthGridStats sbs_depth_stats{};
    DepthGridStats eye_depth_stats[2]{};

    {
        const size_t row_bytes = static_cast<size_t>(task.sbs_grid_w) * 8u;
        const size_t total_mapped = static_cast<size_t>(task.mv8_row_pitch) * task.sbs_grid_h;
        D3D12_RANGE read_range{0, total_mapped};
        void* mapped = nullptr;
        if (SUCCEEDED(mv8_buf->Map(0, &read_range, &mapped)) && mapped != nullptr) {
            std::ofstream ofs(mv_bin_path, std::ios::binary | std::ios::trunc);
            const auto* src_bytes = static_cast<const uint8_t*>(mapped);

            float sbs_min = 1e30f;
            float sbs_max = -1e30f;
            double sbs_sum = 0.0;
            uint32_t sbs_valid = 0;
            uint32_t sbs_nonzero = 0;
            float eye_min[2] = {1e30f, 1e30f};
            float eye_max[2] = {-1e30f, -1e30f};
            double eye_sum[2] = {0.0, 0.0};
            uint32_t eye_valid[2] = {0, 0};
            uint32_t eye_nonzero[2] = {0, 0};

            for (uint32_t y = 0; y < task.sbs_grid_h; ++y) {
                const uint8_t* row_ptr = src_bytes + static_cast<size_t>(y) * task.mv8_row_pitch;
                ofs.write(reinterpret_cast<const char*>(row_ptr), static_cast<std::streamsize>(row_bytes));
                for (uint32_t x = 0; x < task.sbs_grid_w; ++x) {
                    const auto* cell_u16 = reinterpret_cast<const uint16_t*>(row_ptr + static_cast<size_t>(x) * 8u);
                    const float inv_z = HalfToFloat(cell_u16[2]);
                    const float val   = HalfToFloat(cell_u16[3]);
                    if (val > 0.01f && std::isfinite(inv_z)) {
                        const int e = (x < task.eye_grid_w) ? 0 : 1;
                        sbs_min = std::min(sbs_min, inv_z);
                        sbs_max = std::max(sbs_max, inv_z);
                        sbs_sum += static_cast<double>(inv_z);
                        sbs_valid++;
                        if (inv_z > 1e-7f) {
                            sbs_nonzero++;
                        }
                        eye_min[e] = std::min(eye_min[e], inv_z);
                        eye_max[e] = std::max(eye_max[e], inv_z);
                        eye_sum[e] += static_cast<double>(inv_z);
                        eye_valid[e]++;
                        if (inv_z > 1e-7f) {
                            eye_nonzero[e]++;
                        }
                    }
                }
            }
            D3D12_RANGE write_range{0, 0};
            mv8_buf->Unmap(0, &write_range);

            if (sbs_valid > 0) {
                sbs_depth_stats.min_val       = sbs_min;
                sbs_depth_stats.max_val       = sbs_max;
                sbs_depth_stats.mean_val      = static_cast<float>(sbs_sum / static_cast<double>(sbs_valid));
                sbs_depth_stats.valid_cells   = sbs_valid;
                sbs_depth_stats.nonzero_cells = sbs_nonzero;
            }
            for (int e = 0; e < 2; ++e) {
                if (eye_valid[e] > 0) {
                    eye_depth_stats[e].min_val       = eye_min[e];
                    eye_depth_stats[e].max_val       = eye_max[e];
                    eye_depth_stats[e].mean_val      = static_cast<float>(eye_sum[e] / static_cast<double>(eye_valid[e]));
                    eye_depth_stats[e].valid_cells   = eye_valid[e];
                    eye_depth_stats[e].nonzero_cells = eye_nonzero[e];
                }
            }
        }
    }

    {
        const size_t row_bytes = static_cast<size_t>(task.sbs_grid_w) * 4u;
        const size_t total_mapped = static_cast<size_t>(task.color8_row_pitch) * task.sbs_grid_h;
        D3D12_RANGE read_range{0, total_mapped};
        void* mapped = nullptr;
        if (SUCCEEDED(color8_buf->Map(0, &read_range, &mapped)) && mapped != nullptr) {
            std::vector<uint8_t> tight_rgba(row_bytes * task.sbs_grid_h);
            const auto* src_bytes = static_cast<const uint8_t*>(mapped);
            for (uint32_t y = 0; y < task.sbs_grid_h; ++y) {
                std::memcpy(
                    tight_rgba.data() + static_cast<size_t>(y) * row_bytes,
                    src_bytes + static_cast<size_t>(y) * task.color8_row_pitch,
                    row_bytes);
            }
            D3D12_RANGE write_range{0, 0};
            color8_buf->Unmap(0, &write_range);
            WriteRgba8Png(col_png_path, task.sbs_grid_w, task.sbs_grid_h, tight_rgba.data());
        }
    }

    bool raw_mv4_written = false;
    if (task.dump_raw_mv4 && raw_mv4_buf && task.raw_mv4_sbs_w > 0 && task.raw_mv4_sbs_h > 0) {
        const size_t row_bytes = static_cast<size_t>(task.raw_mv4_sbs_w) * 8u;
        const size_t total_mapped = static_cast<size_t>(task.raw_mv4_row_pitch) * task.raw_mv4_sbs_h;
        D3D12_RANGE read_range{0, total_mapped};
        void* mapped = nullptr;
        if (SUCCEEDED(raw_mv4_buf->Map(0, &read_range, &mapped)) && mapped != nullptr) {
            std::ofstream ofs(raw_mv_bin_path, std::ios::binary | std::ios::trunc);
            const auto* src_bytes = static_cast<const uint8_t*>(mapped);
            for (uint32_t y = 0; y < task.raw_mv4_sbs_h; ++y) {
                const uint8_t* row_ptr = src_bytes + static_cast<size_t>(y) * task.raw_mv4_row_pitch;
                ofs.write(reinterpret_cast<const char*>(row_ptr), static_cast<std::streamsize>(row_bytes));
            }
            D3D12_RANGE write_range{0, 0};
            raw_mv4_buf->Unmap(0, &write_range);
            raw_mv4_written = ofs.good();
        }
    }

    WriteDumpJson(
        mv_json_path,
        task,
        mv_bin_filename,
        col_png_filename,
        raw_mv4_written ? raw_mv_bin_filename : std::string(),
        sbs_depth_stats,
        eye_depth_stats);
    release_slot();
}

void VipleNativeD3D12MvPlugin::WriteMatrix4x4Json(std::ostream& os, const float m[4][4], const char* indent) {
    os << "[\n";
    for (int r = 0; r < 4; ++r) {
        os << indent << "  ["
           << m[r][0] << ", " << m[r][1] << ", " << m[r][2] << ", " << m[r][3]
           << "]" << (r < 3 ? "," : "") << "\n";
    }
    os << indent << "]";
}

void VipleNativeD3D12MvPlugin::WriteDepthStatsJson(std::ostream& os, const DepthGridStats& ds, const char* indent) {
    os << "{\n";
    os << indent << "  \"min\": " << ds.min_val << ",\n";
    os << indent << "  \"max\": " << ds.max_val << ",\n";
    os << indent << "  \"mean\": " << ds.mean_val << ",\n";
    os << indent << "  \"valid_cells\": " << ds.valid_cells << ",\n";
    os << indent << "  \"nonzero_cells\": " << ds.nonzero_cells << "\n";
    os << indent << "}";
}

std::string VipleNativeD3D12MvPlugin::FormatPtrHex(uintptr_t ptr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(ptr));
    return std::string(buf);
}

void VipleNativeD3D12MvPlugin::WriteDumpJson(
    const fs::path& json_path,
    const FrameDumpMetadata& task,
    const std::string& mv_bin_filename,
    const std::string& col_png_filename,
    const std::string& raw_mv_bin_filename,
    const DepthGridStats& sbs_depth_stats,
    const DepthGridStats eye_depth_stats[2]) {
    std::ofstream ofs(json_path, std::ios::trunc);
    if (!ofs) {
        return;
    }
    ofs << "{\n";
    ofs << "  \"frame_seq\": " << task.dump_seq_index << ",\n";
    ofs << "  \"game_frame_index\": " << task.game_frame_index << ",\n";
    ofs << "  \"present_frame_index\": " << task.present_frame_index << ",\n";
    ofs << "  \"dump_skipped_incomplete_frames\": " << task.dump_skipped_incomplete << ",\n";
    ofs << "  \"format\": \"RGBA16F\",\n";
    ofs << "  \"channel_layout\": \"xy=eye_uv_mv(uv_prev-uv_cur), z=inv_depth, w=validity\",\n";
    ofs << "  \"eye_layout\": \"left_half=left_eye, right_half=right_eye\",\n";
    ofs << "  \"sbs_grid_w\": " << task.sbs_grid_w << ",\n";
    ofs << "  \"sbs_grid_h\": " << task.sbs_grid_h << ",\n";
    ofs << "  \"eye_grid_w\": " << task.eye_grid_w << ",\n";
    ofs << "  \"eye_grid_h\": " << task.eye_grid_h << ",\n";
    ofs << "  \"mv_bin_file\": \"" << mv_bin_filename << "\",\n";
    ofs << "  \"color_file\": \"" << col_png_filename << "\",\n";
    ofs << "  \"raw_mv4_enabled\": " << (!raw_mv_bin_filename.empty() ? "true" : "false") << ",\n";
    if (!raw_mv_bin_filename.empty()) {
        ofs << "  \"raw_mv4_bin_file\": \"" << raw_mv_bin_filename << "\",\n";
        ofs << "  \"raw_mv4_format\": \"RG32F\",\n";
        ofs << "  \"raw_mv4_channel_layout\": \"xy=raw_mv_tex_value_4x4_box_avg\",\n";
        ofs << "  \"raw_mv4_eye_grid_w\": " << task.raw_mv4_eye_w << ",\n";
        ofs << "  \"raw_mv4_eye_grid_h\": " << task.raw_mv4_eye_h << ",\n";
        ofs << "  \"raw_mv4_sbs_grid_w\": " << task.raw_mv4_sbs_w << ",\n";
        ofs << "  \"raw_mv4_sbs_grid_h\": " << task.raw_mv4_sbs_h << ",\n";
    }
    ofs << "  \"depth_stats\": ";
    WriteDepthStatsJson(ofs, sbs_depth_stats, "  ");
    ofs << ",\n";
    ofs << "  \"hmd_pose\": {\n";
    ofs << "    \"valid\": " << (task.hmd_pose_valid ? "true" : "false") << ",\n";
    ofs << "    \"position\": [" << task.hmd_pos[0] << ", " << task.hmd_pos[1] << ", " << task.hmd_pos[2] << "],\n";
    ofs << "    \"rotation_quat_wxyz\": ["
        << task.hmd_quat[0] << ", " << task.hmd_quat[1] << ", "
        << task.hmd_quat[2] << ", " << task.hmd_quat[3] << "],\n";
    ofs << "    \"transform\": ";
    WriteMatrix4x4Json(ofs, task.hmd_transform, "    ");
    ofs << "\n  },\n";
    ofs << "  \"eyes\": {\n";
    const char* eye_names[2] = {"left", "right"};
    for (int e = 0; e < 2; ++e) {
        const EyeEvalMetadata& em = task.eyes[e];
        const EyeSubrectMetadata& sr = em.subrect;
        const uint32_t eff_subrect_w = (sr.render_w > 0) ? sr.render_w : em.render_w;
        const uint32_t eff_subrect_h = (sr.render_h > 0) ? sr.render_h : em.render_h;
        ofs << "    \"" << eye_names[e] << "\": {\n";
        ofs << "      \"valid\": " << (em.valid ? "true" : "false") << ",\n";
        ofs << "      \"eye_index\": " << em.eye_index << ",\n";
        ofs << "      \"eye_source\": \"" << em.eye_source << "\",\n";
        ofs << "      \"cross_check_offset_eye\": " << em.cross_check_offset_eye << ",\n";
        ofs << "      \"feature_id\": " << em.feature_id << ",\n";
        ofs << "      \"handle_id\": " << em.handle_id << ",\n";
        ofs << "      \"create_flags\": " << em.create_flags << ",\n";
        ofs << "      \"render_dim\": [" << em.render_w << ", " << em.render_h << "],\n";
        ofs << "      \"render_subrect\": [" << eff_subrect_w << ", " << eff_subrect_h << "],\n";
        ofs << "      \"subrect\": {\n";
        ofs << "        \"DLSS.Input.Color.Subrect.Base.X\": " << sr.color_base_x << ",\n";
        ofs << "        \"DLSS.Input.Color.Subrect.Base.Y\": " << sr.color_base_y << ",\n";
        ofs << "        \"DLSS.Input.Depth.Subrect.Base.X\": " << sr.depth_base_x << ",\n";
        ofs << "        \"DLSS.Input.Depth.Subrect.Base.Y\": " << sr.depth_base_y << ",\n";
        ofs << "        \"DLSS.Input.MV.Subrect.Base.X\": " << sr.mv_base_x << ",\n";
        ofs << "        \"DLSS.Input.MV.Subrect.Base.Y\": " << sr.mv_base_y << ",\n";
        ofs << "        \"DLSS.Output.Subrect.Base.X\": " << sr.output_base_x << ",\n";
        ofs << "        \"DLSS.Output.Subrect.Base.Y\": " << sr.output_base_y << ",\n";
        ofs << "        \"DLSS.Render.Subrect.Dimensions.Width\": " << sr.render_w << ",\n";
        ofs << "        \"DLSS.Render.Subrect.Dimensions.Height\": " << sr.render_h << ",\n";
        ofs << "        \"color_base\": [" << sr.color_base_x << ", " << sr.color_base_y << "],\n";
        ofs << "        \"depth_base\": [" << sr.depth_base_x << ", " << sr.depth_base_y << "],\n";
        ofs << "        \"mv_base\": [" << sr.mv_base_x << ", " << sr.mv_base_y << "],\n";
        ofs << "        \"output_base\": [" << sr.output_base_x << ", " << sr.output_base_y << "],\n";
        ofs << "        \"render_dimensions\": [" << eff_subrect_w << ", " << eff_subrect_h << "],\n";
        ofs << "        \"present\": {\n";
        ofs << "          \"color_base_x\": " << (sr.has_color_base_x ? "true" : "false") << ",\n";
        ofs << "          \"color_base_y\": " << (sr.has_color_base_y ? "true" : "false") << ",\n";
        ofs << "          \"depth_base_x\": " << (sr.has_depth_base_x ? "true" : "false") << ",\n";
        ofs << "          \"depth_base_y\": " << (sr.has_depth_base_y ? "true" : "false") << ",\n";
        ofs << "          \"mv_base_x\": " << (sr.has_mv_base_x ? "true" : "false") << ",\n";
        ofs << "          \"mv_base_y\": " << (sr.has_mv_base_y ? "true" : "false") << ",\n";
        ofs << "          \"output_base_x\": " << (sr.has_output_base_x ? "true" : "false") << ",\n";
        ofs << "          \"output_base_y\": " << (sr.has_output_base_y ? "true" : "false") << ",\n";
        ofs << "          \"render_w\": " << (sr.has_render_w ? "true" : "false") << ",\n";
        ofs << "          \"render_h\": " << (sr.has_render_h ? "true" : "false") << "\n";
        ofs << "        }\n";
        ofs << "      },\n";
        ofs << "      \"mv_valid_dim\": [" << em.mv_valid_w << ", " << em.mv_valid_h << "],\n";
        ofs << "      \"base_dim\": [" << em.base_w << ", " << em.base_h << "],\n";
        ofs << "      \"mv_tex_dim\": [" << em.mv_tex_w << ", " << em.mv_tex_h << "],\n";
        ofs << "      \"mv_format\": " << em.mv_format << ",\n";
        ofs << "      \"depth_tex_dim\": [" << em.depth_tex_w << ", " << em.depth_tex_h << "],\n";
        ofs << "      \"depth_format\": " << em.depth_format << ",\n";
        ofs << "      \"color_tex_dim\": [" << em.color_tex_w << ", " << em.color_tex_h << "],\n";
        ofs << "      \"color_format\": " << em.color_format << ",\n";
        ofs << "      \"mv_res_ptr\": \"" << FormatPtrHex(em.mv_res_ptr) << "\",\n";
        ofs << "      \"depth_res_ptr\": \"" << FormatPtrHex(em.depth_res_ptr) << "\",\n";
        ofs << "      \"color_res_ptr\": \"" << FormatPtrHex(em.color_res_ptr) << "\",\n";
        ofs << "      \"mv_scale\": [" << em.mv_scale_x << ", " << em.mv_scale_y << "],\n";
        ofs << "      \"mv_scale_to_uv\": [" << em.mv_scale_to_uv_x << ", " << em.mv_scale_to_uv_y << "],\n";
        ofs << "      \"jitter_offset\": [" << em.jitter_x << ", " << em.jitter_y << "],\n";
        ofs << "      \"jitter_delta_uv\": [" << em.jitter_delta_uv_x << ", " << em.jitter_delta_uv_y << "],\n";
        ofs << "      \"depth_ref\": " << em.depth_ref << ",\n";
        ofs << "      \"reset\": " << em.reset << ",\n";
        ofs << "      \"depth_stats\": ";
        WriteDepthStatsJson(ofs, eye_depth_stats[e], "      ");
        ofs << ",\n";
        ofs << "      \"camera\": {\n";
        ofs << "        \"has_view_offset\": " << (em.cam.has_view_offset ? "true" : "false") << ",\n";
        ofs << "        \"world_to_meters\": " << em.cam.world_to_meters << ",\n";
        ofs << "        \"view_offset_pos\": ["
            << em.cam.view_offset_pos[0] << ", "
            << em.cam.view_offset_pos[1] << ", "
            << em.cam.view_offset_pos[2] << "],\n";
        ofs << "        \"view_offset_rot_pyr\": ["
            << em.cam.view_offset_rot[0] << ", "
            << em.cam.view_offset_rot[1] << ", "
            << em.cam.view_offset_rot[2] << "],\n";
        ofs << "        \"vr_eye_offset\": ["
            << em.cam.eye_offset[0] << ", "
            << em.cam.eye_offset[1] << ", "
            << em.cam.eye_offset[2] << "],\n";
        ofs << "        \"has_vr_proj\": " << (em.cam.has_vr_proj ? "true" : "false") << ",\n";
        ofs << "        \"ue_projection_matrix\": ";
        WriteMatrix4x4Json(ofs, em.cam.ue_proj, "        ");
        ofs << "\n      }\n";
        ofs << "    }" << (e == 0 ? "," : "") << "\n";
    }
    ofs << "  }\n";
    ofs << "}\n";
}

void VipleNativeD3D12MvPlugin::Log600GameFrameStatsLocked() {
    const double inv_gf = 1.0 / static_cast<double>(m_stats_window_game_frames);
    LogInfo(
        "[VIPLE-GAME-MV] 600-game-frame stats (total_game_frames=%llu, total_presents=%llu, window_presents=%u): "
        "calls_per_game_frame=(L:%.2f, R:%.2f), stereo_game_frames=%u/%u (incomplete_skipped=%u), "
        "handles=(L:%u, R:%u), eye_mismatch=%u (offset_match=%u, offset_mismatch=%u, offset_missing=%u), "
        "mvScale=(%.4f, %.4f), render=(%ux%u)->sbs_grid=(%ux%u)",
        static_cast<unsigned long long>(m_game_frame_index),
        static_cast<unsigned long long>(m_present_count),
        m_stats_window_presents,
        static_cast<double>(m_stats_left_calls) * inv_gf,
        static_cast<double>(m_stats_right_calls) * inv_gf,
        m_stats_complete_game_frames,
        m_stats_window_game_frames,
        m_stats_incomplete_game_frames,
        m_paired_handle_ids[0],
        m_paired_handle_ids[1],
        m_stats_offset_mismatch,
        m_stats_offset_match,
        m_stats_offset_mismatch,
        m_stats_offset_missing,
        m_last_mv_scale_x,
        m_last_mv_scale_y,
        m_last_render_w,
        m_last_render_h,
        m_eye_grid_w * 2u,
        m_eye_grid_h);
    for (int e = 0; e < 2; ++e) {
        const EyeSubrectMetadata& sr = m_last_subrect[e];
        LogInfo(
            "[VIPLE-GAME-MV] 600-game-frame subrect[%s]: "
            "Color.Base=(%u,%u)[set:%d,%d] Depth.Base=(%u,%u)[set:%d,%d] "
            "MV.Subrect.Base=(%u,%u)[set:%d,%d] Output.Base=(%u,%u)[set:%d,%d] "
            "Render.Subrect.Dim=(%ux%u)[set:%d,%d]",
            (e == 0) ? "Left" : "Right",
            sr.color_base_x, sr.color_base_y, sr.has_color_base_x ? 1 : 0, sr.has_color_base_y ? 1 : 0,
            sr.depth_base_x, sr.depth_base_y, sr.has_depth_base_x ? 1 : 0, sr.has_depth_base_y ? 1 : 0,
            sr.mv_base_x, sr.mv_base_y, sr.has_mv_base_x ? 1 : 0, sr.has_mv_base_y ? 1 : 0,
            sr.output_base_x, sr.output_base_y, sr.has_output_base_x ? 1 : 0, sr.has_output_base_y ? 1 : 0,
            sr.render_w, sr.render_h, sr.has_render_w ? 1 : 0, sr.has_render_h ? 1 : 0);
    }
    LogInfo("[VIPLE-GAME-MV] eval entry calls (cumulative): plain=%llu c=%llu",
            static_cast<unsigned long long>(m_eval_calls_plain.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(m_eval_calls_c.load(std::memory_order_relaxed)));
    LogIpc600GameFrameStatsLocked(m_stats_window_game_frames);
    m_stats_window_game_frames     = 0;
    m_stats_window_presents        = 0;
    m_stats_left_calls             = 0;
    m_stats_right_calls            = 0;
    m_stats_complete_game_frames   = 0;
    m_stats_incomplete_game_frames = 0;
    m_stats_offset_match           = 0;
    m_stats_offset_mismatch        = 0;
    m_stats_offset_missing         = 0;
}

bool VipleNativeD3D12MvPlugin::EnsureIpcReadbackSlotBufferLocked(uint32_t slot_idx, uint64_t required_bytes) {
    if (slot_idx >= VRMV_SLOTS || !m_device || required_bytes == 0) {
        return false;
    }
    IpcReadbackSlot& slot = m_ipc_rb_slots[slot_idx];
    if (slot.mv8_buf && slot.allocated_bytes >= required_bytes) {
        return true;
    }
    slot.mv8_buf.Reset();
    slot.allocated_bytes = 0;

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width            = required_bytes;
    buf_desc.Height           = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels        = 1;
    buf_desc.Format           = DXGI_FORMAT_UNKNOWN;
    buf_desc.SampleDesc.Count = 1;
    buf_desc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf_desc.Flags            = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(m_device->CreateCommittedResource(
            &rb_heap, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.mv8_buf)))) {
        LogError("[VIPLE-GAME-MV-IPC] Failed to create IPC mv8 readback buffer (slot=%u, bytes=%llu)",
                 slot_idx, static_cast<unsigned long long>(required_bytes));
        return false;
    }
    slot.allocated_bytes = required_bytes;
    return true;
}

void VipleNativeD3D12MvPlugin::IpcSkipLog(uint32_t code, const char* what) {
    if (code < kIpcSkipCodes && m_ipc_skip_logged[code] < 3u) {
        m_ipc_skip_logged[code]++;
        LogWarn("[VIPLE-GAME-MV-IPC] skip code=%u (%s) game_frame=%llu", code, what,
                static_cast<unsigned long long>(m_game_frame_index));
    }
}

void VipleNativeD3D12MvPlugin::RecordCompleteStereoIpcToReadbackLocked(ID3D12GraphicsCommandList* cmd_list) {
    if (!m_device || !m_out_mv8_tex || !m_ipc_fence || m_eye_grid_w == 0 || m_eye_grid_h == 0) {
        IpcSkipLog(0, !m_device ? "no device" : !m_out_mv8_tex ? "no mv8 tex" : !m_ipc_fence ? "no ipc fence" : "grid 0");
        return;
    }
    if (!m_group_eye_ready[0] || !m_group_eye_ready[1]) {
        IpcSkipLog(1, "eye not ready");
        return;
    }
    const uint32_t sbs_w = m_eye_grid_w * 2u;
    const uint32_t sbs_h = m_eye_grid_h;
    if (sbs_w == 0 || sbs_w > VRMV_MAX_GRID_W || sbs_h == 0 || sbs_h > VRMV_MAX_GRID_H) {
        IpcSkipLog(2, "grid over VRMV_MAX");
        return;
    }

    const D3D12_RESOURCE_DESC mv8_desc = m_out_mv8_tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT num_rows = 0;
    UINT64 row_size_in_bytes = 0;
    UINT64 total_bytes = 0;
    m_device->GetCopyableFootprints(&mv8_desc, 0, 1, 0, &footprint, &num_rows, &row_size_in_bytes, &total_bytes);
    if (total_bytes == 0 || footprint.Footprint.RowPitch < static_cast<UINT>(sbs_w * VRMV_CELL_BYTES)) {
        IpcSkipLog(3, "footprint");
        return;
    }

    const uint64_t completed_fv = m_ipc_fence->GetCompletedValue();
    uint32_t chosen = UINT32_MAX;
    for (uint32_t i = 0; i < VRMV_SLOTS; ++i) {
        const uint32_t candidate = (m_ipc_rb_cursor + i) % VRMV_SLOTS;
        if (!m_ipc_rb_slots[candidate].in_use.load(std::memory_order_acquire) &&
            completed_fv >= m_ipc_rb_slots[candidate].pending_fence_value) {
            chosen = candidate;
            m_ipc_rb_cursor = (candidate + 1u) % VRMV_SLOTS;
            break;
        }
    }
    if (chosen == UINT32_MAX) {
        m_ipc_frames_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
        m_ipc_window_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
        m_ipc_window_dropped_rb_full.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!EnsureIpcReadbackSlotBufferLocked(chosen, total_bytes)) {
        IpcSkipLog(4, "readback alloc");
        return;
    }

    IpcReadbackSlot& rb_slot = m_ipc_rb_slots[chosen];
    rb_slot.in_use.store(true, std::memory_order_release);

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    to_copy.Transition.pResource   = m_out_mv8_tex.Get();
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd_list->ResourceBarrier(1, &to_copy);

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource        = m_out_mv8_tex.Get();
    src_loc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource       = rb_slot.mv8_buf.Get();
    dst_loc.Type            = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = footprint;
    cmd_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_BARRIER to_uav = to_copy;
    std::swap(to_uav.Transition.StateBefore, to_uav.Transition.StateAfter);
    cmd_list->ResourceBarrier(1, &to_uav);

    IpcPublishTask task{};
    task.game_frame_index      = m_game_frame_index;
    task.rb_slot_index         = chosen;
    task.sbs_grid_w            = sbs_w;
    task.sbs_grid_h            = sbs_h;
    task.footprint             = footprint;
    task.footprint_total_bytes = total_bytes;
    task.fence_value           = 0;
    task.game_present_qpc      = 0;
    task.eyes[0]               = m_group_eye_meta[0];
    task.eyes[1]               = m_group_eye_meta[1];
    task.fence                 = m_ipc_fence;
    task.mv8_buf               = rb_slot.mv8_buf;
    m_staged_ipc_tasks.push_back(std::move(task));
}

void VipleNativeD3D12MvPlugin::SubmitAsyncIpcOnPresentLocked() {
    if (m_staged_ipc_tasks.empty()) {
        return;
    }
    auto release_staged_slots = [this]() {
        while (!m_staged_ipc_tasks.empty()) {
            const uint32_t idx = m_staged_ipc_tasks.front().rb_slot_index;
            if (idx < VRMV_SLOTS) {
                m_ipc_rb_slots[idx].in_use.store(false, std::memory_order_release);
            }
            m_staged_ipc_tasks.pop_front();
        }
    };

    ComPtr<ID3D12CommandQueue> cmd_queue;
    {
        std::lock_guard<std::mutex> qlock(m_queue_mutex);
        cmd_queue = m_game_queue;
    }
    if (!cmd_queue || !m_ipc_fence) {
        IpcSkipLog(5, "no command queue at present");
        release_staged_slots();
        return;
    }

    const uint64_t fv = ++m_ipc_fence_counter;
    if (FAILED(cmd_queue->Signal(m_ipc_fence.Get(), fv))) {
        LogError("[VIPLE-GAME-MV-IPC] CommandQueue::Signal failed on present");
        release_staged_slots();
        return;
    }
    const int64_t present_qpc = QueryQpcNow();
    {
        std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
        while (!m_staged_ipc_tasks.empty()) {
            IpcPublishTask task = std::move(m_staged_ipc_tasks.front());
            m_staged_ipc_tasks.pop_front();
            task.fence_value       = fv;
            task.game_present_qpc  = present_qpc;
            task.engine_frame_seq  = m_present_engine_frame_seq;
            if (task.rb_slot_index < VRMV_SLOTS) {
                m_ipc_rb_slots[task.rb_slot_index].pending_fence_value = fv;
            }
            m_ipc_publish_queue.push_back(std::move(task));
        }
    }
    m_ipc_publish_cv.notify_one();
}

void VipleNativeD3D12MvPlugin::LogIpc600GameFrameStatsLocked(uint32_t window_game_frames) {
    std::vector<double> gpu_to_pub_samples;
    std::vector<double> present_to_pub_samples;
    {
        std::lock_guard<std::mutex> slock(m_ipc_stats_mutex);
        gpu_to_pub_samples.swap(m_win_gpu_to_publish_us);
        present_to_pub_samples.swap(m_win_present_to_publish_us);
    }
    auto calc_percentile = [](std::vector<double>& v, uint32_t pct) -> double {
        if (v.empty()) {
            return 0.0;
        }
        std::sort(v.begin(), v.end());
        const size_t idx = ((v.size() - 1u) * static_cast<size_t>(pct)) / 100u;
        return v[idx];
    };
    const double gpu_to_pub_p50     = calc_percentile(gpu_to_pub_samples, 50u);
    const double gpu_to_pub_p95     = calc_percentile(gpu_to_pub_samples, 95u);
    const double present_to_pub_p50 = calc_percentile(present_to_pub_samples, 50u);
    const double present_to_pub_p95 = calc_percentile(present_to_pub_samples, 95u);
    const uint64_t total_pub   = m_ipc_frames_published.load(std::memory_order_relaxed);
    const uint64_t total_inc   = m_ipc_frames_dropped_incomplete.load(std::memory_order_relaxed);
    const uint64_t total_late  = m_ipc_frames_dropped_gpu_late.load(std::memory_order_relaxed);
    const uint32_t win_pub     = m_ipc_window_published.exchange(0u, std::memory_order_relaxed);
    const uint32_t win_inc     = m_ipc_window_dropped_incomplete.exchange(0u, std::memory_order_relaxed);
    const uint32_t win_late    = m_ipc_window_dropped_gpu_late.exchange(0u, std::memory_order_relaxed);
    const uint32_t win_rb_full = m_ipc_window_dropped_rb_full.exchange(0u, std::memory_order_relaxed);
    const bool connected       = m_ipc_connected.load(std::memory_order_relaxed);
    const uint64_t cur_gen     = m_ipc_current_gen.load(std::memory_order_relaxed);
    const uint32_t delay_ms    = m_ipc_injected_delay_ms.load(std::memory_order_relaxed);
    LogInfo(
        "[VIPLE-GAME-MV-IPC] 600-game-frame stats (window_gf=%u, connected=%d, gen=%llu, delay_ms=%u): "
        "published=%llu (win=%u), dropped_incomplete=%llu (win=%u), dropped_gpu_late=%llu (win=%u, rb_full=%u), "
        "gpu_done->publish_us=(p50:%.1f, p95:%.1f), game_present->publish_us=(p50:%.1f, p95:%.1f)",
        window_game_frames,
        connected ? 1 : 0,
        static_cast<unsigned long long>(cur_gen),
        delay_ms,
        static_cast<unsigned long long>(total_pub),
        win_pub,
        static_cast<unsigned long long>(total_inc),
        win_inc,
        static_cast<unsigned long long>(total_late),
        win_late,
        win_rb_full,
        gpu_to_pub_p50,
        gpu_to_pub_p95,
        present_to_pub_p50,
        present_to_pub_p95);
}

void VipleNativeD3D12MvPlugin::StartIpcWorkers() {
    if (m_ipc_running.exchange(true)) {
        return;
    }
    {
        std::lock_guard<std::mutex> slock(m_ipc_stats_mutex);
        m_win_gpu_to_publish_us.reserve(1024);
        m_win_present_to_publish_us.reserve(1024);
    }
    m_ipc_stop_event  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_ipc_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_ipc_publish_thread = std::thread([this]() { IpcPublishWorkerLoop(); });
    m_ipc_conn_thread    = std::thread([this]() { IpcConnWorkerLoop(); });
}

std::shared_ptr<IpcMappedSession> VipleNativeD3D12MvPlugin::GetActiveIpcSession() {
    std::lock_guard<std::mutex> slock(m_ipc_session_mutex);
    return m_ipc_session;
}

void VipleNativeD3D12MvPlugin::SetActiveIpcSession(std::shared_ptr<IpcMappedSession> sess) {
    {
        std::lock_guard<std::mutex> slock(m_ipc_session_mutex);
        if (m_ipc_session && m_ipc_session != sess) {
            m_ipc_session->active.store(false, std::memory_order_release);
        }
        m_ipc_session = std::move(sess);
        const bool active = (m_ipc_session != nullptr);
        m_ipc_connected.store(active, std::memory_order_release);
        m_ipc_current_gen.store(active ? m_ipc_session->generation : 0ull, std::memory_order_relaxed);
    }
    m_ipc_publish_cv.notify_one();
}

void VipleNativeD3D12MvPlugin::IpcConnWorkerLoop() {
    DWORD own_session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &own_session)) {
        LogError("[VIPLE-GAME-MV-IPC] ProcessIdToSessionId failed (err=%lu)",
                 static_cast<unsigned long>(GetLastError()));
        return;
    }
    const std::wstring pipe_name = std::wstring(VRMV_PIPE_NAME_PREFIX) + std::to_wstring(own_session);
    LogInfo("[VIPLE-GAME-MV-IPC] IPC client worker started (pipe=%ls, session=%lu, pid=%lu)",
            pipe_name.c_str(),
            static_cast<unsigned long>(own_session),
            static_cast<unsigned long>(m_self_pid));

    uint32_t consecutive_failures = 0;
    uint32_t retry_delay_ms = 0;
    while (m_ipc_running.load(std::memory_order_acquire)) {
        if (retry_delay_ms > 0) {
            if (WaitForSingleObject(m_ipc_stop_event, retry_delay_ms) == WAIT_OBJECT_0) {
                break;
            }
        }
        if (!m_ipc_running.load(std::memory_order_acquire)) {
            break;
        }
        HANDLE pipe = CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_BUSY) {
                WaitNamedPipeW(pipe_name.c_str(), 100);
            }
            consecutive_failures++;
            retry_delay_ms = CalcIpcBackoffMs(consecutive_failures);
            LogWarn("[VIPLE-GAME-MV-IPC] Connect failed: CreateFileW(%ls) err=%lu, retry in %u ms",
                    pipe_name.c_str(), static_cast<unsigned long>(err), retry_delay_ms);
            continue;
        }
        DWORD pipe_mode = PIPE_READMODE_MESSAGE;
        if (!SetNamedPipeHandleState(pipe, &pipe_mode, nullptr, nullptr)) {
            const DWORD err = GetLastError();
            CloseHandle(pipe);
            consecutive_failures++;
            retry_delay_ms = CalcIpcBackoffMs(consecutive_failures);
            LogWarn("[VIPLE-GAME-MV-IPC] SetNamedPipeHandleState(PIPE_READMODE_MESSAGE) failed err=%lu, retry in %u ms",
                    static_cast<unsigned long>(err), retry_delay_ms);
            continue;
        }
        ULONG server_pid = 0;
        const char* id_why = "ok";
        DWORD id_err = 0;
        if (!VerifyVrmvPipeServerIdentity(pipe, own_session, server_pid, id_why, id_err)) {
            CloseHandle(pipe);
            consecutive_failures++;
            retry_delay_ms = CalcIpcBackoffMs(consecutive_failures);
            LogWarn("[VIPLE-GAME-MV-IPC] Server identity verification failed (reason=%s, server_pid=%lu, err=%lu), disconnecting and retrying in %u ms",
                    id_why, static_cast<unsigned long>(server_pid), static_cast<unsigned long>(id_err), retry_delay_ms);
            continue;
        }
        uint32_t special_backoff_ms = 0;
        bool handshake_succeeded = false;
        RunOneIpcSession(pipe, server_pid, handshake_succeeded, special_backoff_ms);
        CloseHandle(pipe);
        if (!m_ipc_running.load(std::memory_order_acquire)) {
            break;
        }
        if (handshake_succeeded) {
            consecutive_failures = 0;
        }
        if (special_backoff_ms > 0) {
            retry_delay_ms = special_backoff_ms;
        } else {
            consecutive_failures++;
            retry_delay_ms = CalcIpcBackoffMs(consecutive_failures);
        }
    }
    LogInfo("[VIPLE-GAME-MV-IPC] IPC client worker stopped");
}

void VipleNativeD3D12MvPlugin::RunOneIpcSession(
    HANDLE pipe,
    ULONG verified_server_pid,
    bool& out_handshake_succeeded,
    uint32_t& out_special_backoff_ms) {
    out_handshake_succeeded = false;
    out_special_backoff_ms = 0;
    OVERLAPPED rov{};
    OVERLAPPED wov{};
    rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (rov.hEvent == nullptr || wov.hEvent == nullptr) {
        if (rov.hEvent != nullptr) {
            CloseHandle(rov.hEvent);
        }
        if (wov.hEvent != nullptr) {
            CloseHandle(wov.hEvent);
        }
        LogError("[VIPLE-GAME-MV-IPC] Failed to create overlapped events for pipe session");
        return;
    }
    auto cleanup_events = [&rov, &wov]() {
        if (rov.hEvent != nullptr) {
            CloseHandle(rov.hEvent);
            rov.hEvent = nullptr;
        }
        if (wov.hEvent != nullptr) {
            CloseHandle(wov.hEvent);
            wov.hEvent = nullptr;
        }
    };

    uint32_t seq_out = 0;
    uint32_t last_seq_in = 0;
    vrmv_hello_t hello{};
    hello.hdr.magic             = VRMV_MAGIC_PIPE;
    hello.hdr.type              = VRMV_MSG_HELLO;
    hello.hdr.flags             = 0;
    hello.hdr.size              = static_cast<uint32_t>(sizeof(vrmv_hello_t));
    hello.hdr.seq               = 0;
    const uint32_t offered_abi  = m_vrmv_offer_abi;
    hello.abi_version           = offered_abi;
    hello.plugin_pid            = m_self_pid;
    hello.plugin_version_packed = (0u << 24) | (2u << 16) | 0u; // 0.2.0，只進 HELLO，不進 vrmv_desc_t
    hello.upscaler_kind         = VRMV_UPSCALER_DLSS;
    if (!WriteVrmvPipeMsg(pipe, wov, &hello, static_cast<uint32_t>(sizeof(hello)), seq_out)) {
        LogWarn("[VIPLE-GAME-MV-IPC] Failed to write HELLO to server (server_pid=%lu)",
                static_cast<unsigned long>(verified_server_pid));
        cleanup_events();
        return;
    }

    alignas(8) uint8_t rbuf[VRMV_PIPE_MAX_MSG]{};
    ResetEvent(rov.hEvent);
    bool read_pending = false;
    if (!ReadFile(pipe, rbuf, sizeof(rbuf), nullptr, &rov)) {
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            LogWarn("[VIPLE-GAME-MV-IPC] ReadFile(WELCOME/REJECT) failed immediately (err=%lu)",
                    static_cast<unsigned long>(err));
            cleanup_events();
            return;
        }
        read_pending = true;
    }
    if (read_pending) {
        HANDLE wait_handles[2] = {m_ipc_stop_event, rov.hEvent};
        const DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, kIpcWelcomeTimeoutMs);
        if (w != WAIT_OBJECT_0 + 1) {
            CancelIoEx(pipe, &rov);
            DWORD dummy = 0;
            GetOverlappedResult(pipe, &rov, &dummy, TRUE);
            if (w == WAIT_TIMEOUT) {
                LogWarn("[VIPLE-GAME-MV-IPC] Timed out waiting for WELCOME/REJECT from server");
            }
            cleanup_events();
            return;
        }
    }
    DWORD bytes_read = 0;
    if (!GetOverlappedResult(pipe, &rov, &bytes_read, FALSE)) {
        LogWarn("[VIPLE-GAME-MV-IPC] GetOverlappedResult(WELCOME/REJECT) failed (err=%lu)",
                static_cast<unsigned long>(GetLastError()));
        cleanup_events();
        return;
    }

    vrmv_msg_hdr_t hdr{};
    const char* hdr_why = "ok";
    if (!CheckVrmvMsgHeader(rbuf, bytes_read, hdr, hdr_why)) {
        LogWarn("[VIPLE-GAME-MV-IPC] Invalid message header from server: reason=%s (bytes=%lu)",
                hdr_why, static_cast<unsigned long>(bytes_read));
        cleanup_events();
        return;
    }
    if (hdr.seq <= last_seq_in) {
        LogWarn("[VIPLE-GAME-MV-IPC] Invalid message seq from server (seq=%u, last=%u)", hdr.seq, last_seq_in);
        cleanup_events();
        return;
    }
    last_seq_in = hdr.seq;
    if (hdr.type == VRMV_MSG_REJECT) {
        if (bytes_read < sizeof(vrmv_reject_t)) {
            LogWarn("[VIPLE-GAME-MV-IPC] REJECT message too short (%lu < %zu)",
                    static_cast<unsigned long>(bytes_read), sizeof(vrmv_reject_t));
            cleanup_events();
            return;
        }
        vrmv_reject_t rj{};
        std::memcpy(&rj, rbuf, sizeof(rj));
        if (rj.reason == VRMV_REJ_DISABLED || rj.reason == VRMV_REJ_IDENTITY) {
            out_special_backoff_ms = kIpcBackoffLongMs;
        }
        if (rj.reason == VRMV_REJ_ABI_MISMATCH && offered_abi != VRMV_ABI_VERSION_MIN) {
            m_vrmv_offer_abi = VRMV_ABI_VERSION_MIN;
            LogWarn("[VIPLE-GAME-MV-IPC] REJECT abi mismatch; next HELLO offers ABI %u",
                    static_cast<unsigned>(VRMV_ABI_VERSION_MIN));
        }
        const uint32_t next_ms = (out_special_backoff_ms > 0) ? out_special_backoff_ms : kIpcBackoffInitMs;
        LogWarn("[VIPLE-GAME-MV-IPC] Connection rejected by server: reason=%s (%u), retry in %u ms",
                VrmvRejectReasonName(rj.reason), rj.reason, next_ms);
        cleanup_events();
        return;
    }
    if (hdr.type != VRMV_MSG_WELCOME) {
        LogWarn("[VIPLE-GAME-MV-IPC] Unexpected message type=%u while waiting for WELCOME", hdr.type);
        cleanup_events();
        return;
    }

    uint32_t welcome_abi = 0;
    std::memcpy(&welcome_abi, rbuf + sizeof(vrmv_msg_hdr_t), sizeof(uint32_t));
    if (welcome_abi != offered_abi) {
        LogWarn("[VIPLE-GAME-MV-IPC] WELCOME abi_version mismatch (server=%u, plugin=%u)",
                welcome_abi, static_cast<unsigned>(offered_abi));
        cleanup_events();
        return;
    }
    if (bytes_read != sizeof(vrmv_welcome_t)) {
        LogWarn("[VIPLE-GAME-MV-IPC] WELCOME size mismatch (bytes=%lu, expected=%zu)",
                static_cast<unsigned long>(bytes_read), sizeof(vrmv_welcome_t));
        cleanup_events();
        return;
    }
    vrmv_welcome_t wl{};
    std::memcpy(&wl, rbuf, sizeof(wl));
    if (wl.generation == 0 ||
        wl.section_size < VRMV_SECTION_SIZE ||
        wl.qpc_frequency != m_qpc_freq ||
        !IsPlausibleHandleValue(wl.dup_section_handle)) {
        CloseIfPlausibleHandle(wl.dup_section_handle);
        LogWarn("[VIPLE-GAME-MV-IPC] WELCOME validation failed (gen=%llu, section_size=%llu, qpf=%lld)",
                static_cast<unsigned long long>(wl.generation),
                static_cast<unsigned long long>(wl.section_size),
                static_cast<long long>(wl.qpc_frequency));
        cleanup_events();
        return;
    }

    HANDLE sec_handle = ToWinHandle(wl.dup_section_handle);
    void* view = MapViewOfFile(sec_handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, VRMV_SECTION_SIZE);
    const DWORD map_err = (view != nullptr) ? 0u : GetLastError();
    CloseHandle(sec_handle);
    if (view == nullptr) {
        LogWarn("[VIPLE-GAME-MV-IPC] MapViewOfFile failed (err=%lu)", static_cast<unsigned long>(map_err));
        cleanup_events();
        return;
    }
    auto sess = std::make_shared<IpcMappedSession>();
    sess->shm           = static_cast<vrmv_shm_t*>(view);
    sess->generation    = wl.generation;
    sess->section_size  = wl.section_size;
    sess->qpc_frequency = wl.qpc_frequency;
    sess->server_pid    = wl.server_pid;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(view, &mbi, sizeof(mbi)) == 0 ||
        mbi.RegionSize < VRMV_SECTION_SIZE ||
        mbi.RegionSize < wl.section_size) {
        LogWarn("[VIPLE-GAME-MV-IPC] VirtualQuery region size check failed (region=%llu, expected=%llu)",
                static_cast<unsigned long long>(mbi.RegionSize),
                static_cast<unsigned long long>(wl.section_size));
        cleanup_events();
        return;
    }
    vrmv_server_block_t srv_blk{};
    VRMV_COMPILER_BARRIER();
    std::memcpy(&srv_blk, &sess->shm->server, sizeof(srv_blk));
    VRMV_COMPILER_BARRIER();
    if (srv_blk.magic != VRMV_MAGIC_SHM ||
        srv_blk.abi_version != offered_abi ||
        srv_blk.section_size < VRMV_SECTION_SIZE ||
        srv_blk.section_size != wl.section_size ||
        srv_blk.generation != wl.generation ||
        srv_blk.qpc_frequency != wl.qpc_frequency) {
        LogWarn("[VIPLE-GAME-MV-IPC] SHM server block validation failed (magic=0x%08x, abi=%u, gen=%llu/%llu, size=%llu)",
                srv_blk.magic, srv_blk.abi_version,
                static_cast<unsigned long long>(srv_blk.generation),
                static_cast<unsigned long long>(wl.generation),
                static_cast<unsigned long long>(srv_blk.section_size));
        cleanup_events();
        return;
    }

    m_vrmv_negotiated_abi.store(offered_abi, std::memory_order_release);
    out_handshake_succeeded = true;
    SetActiveIpcSession(sess);
    LogInfo("[VIPLE-GAME-MV-IPC] Connected to server and mapped SHM (server_pid=%u, gen=%llu, section_size=%llu, abi=%u)",
            wl.server_pid,
            static_cast<unsigned long long>(wl.generation),
            static_cast<unsigned long long>(wl.section_size),
            static_cast<unsigned>(offered_abi));

    const char* disconnect_reason = "pipe-broken";
    for (;;) {
        ResetEvent(rov.hEvent);
        bool pending = false;
        if (!ReadFile(pipe, rbuf, sizeof(rbuf), nullptr, &rov)) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                disconnect_reason = "pipe-disconnected";
                break;
            }
            pending = true;
        }
        if (pending) {
            HANDLE wait_handles[2] = {m_ipc_stop_event, rov.hEvent};
            const DWORD w = WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) {
                CancelIoEx(pipe, &rov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &rov, &dummy, TRUE);
                vrmv_bye_t bye{};
                bye.hdr.magic = VRMV_MAGIC_PIPE;
                bye.hdr.type  = VRMV_MSG_BYE;
                bye.hdr.flags = 0;
                bye.hdr.size  = static_cast<uint32_t>(sizeof(vrmv_bye_t));
                bye.reason    = 0;
                WriteVrmvPipeMsg(pipe, wov, &bye, static_cast<uint32_t>(sizeof(bye)), seq_out);
                disconnect_reason = "plugin-shutdown";
                break;
            }
        }
        DWORD n = 0;
        if (!GetOverlappedResult(pipe, &rov, &n, FALSE)) {
            disconnect_reason = "pipe-disconnected";
            break;
        }
        vrmv_msg_hdr_t in_hdr{};
        const char* in_why = "ok";
        if (!CheckVrmvMsgHeader(rbuf, n, in_hdr, in_why) || in_hdr.seq <= last_seq_in) {
            disconnect_reason = "protocol-error";
            break;
        }
        last_seq_in = in_hdr.seq;
        if (in_hdr.type == VRMV_MSG_BYE) {
            if (n != sizeof(vrmv_bye_t)) {
                disconnect_reason = "bye-bad-size";
                break;
            }
            vrmv_bye_t bye{};
            std::memcpy(&bye, rbuf, sizeof(bye));
            LogInfo("[VIPLE-GAME-MV-IPC] Received BYE from server (gen=%llu, reason=%u)",
                    static_cast<unsigned long long>(wl.generation), bye.reason);
            disconnect_reason = "server-bye";
            break;
        }
        disconnect_reason = "unexpected-msg";
        break;
    }
    sess->active.store(false, std::memory_order_release);
    m_vrmv_negotiated_abi.store(0u, std::memory_order_release);
    SetActiveIpcSession(nullptr);
    LogInfo("[VIPLE-GAME-MV-IPC] Session ended (gen=%llu, reason=%s), unmapping SHM and returning to reconnect",
            static_cast<unsigned long long>(wl.generation), disconnect_reason);
    cleanup_events();
}

void VipleNativeD3D12MvPlugin::WriteIpcWriterHeartbeatOnPublishThread(IpcMappedSession& sess, int64_t now_qpc) {
    if (!sess.shm || !sess.active.load(std::memory_order_acquire)) {
        return;
    }
    vrmv_writer_block_t& wb = sess.shm->writer;
    wb.frames_published          = m_ipc_frames_published.load(std::memory_order_relaxed);
    wb.frames_dropped_gpu_late   = m_ipc_frames_dropped_gpu_late.load(std::memory_order_relaxed);
    wb.frames_dropped_incomplete = m_ipc_frames_dropped_incomplete.load(std::memory_order_relaxed);
    wb.writer_pid                = m_self_pid;
    wb.reserved0                 = 0;
    wb.reserved1                 = 0;
    vrmv_store_release_u64(&wb.writer_heartbeat_qpc, static_cast<uint64_t>(now_qpc));
    sess.next_heartbeat_qpc = now_qpc + MsToQpc(m_qpc_freq, kIpcHeartbeatIntervalMs);
}

void VipleNativeD3D12MvPlugin::RefreshDelayInjectionOnPublishThread(int64_t now_qpc) {
    if (m_next_delay_check_qpc != 0 && now_qpc < m_next_delay_check_qpc) {
        return;
    }
    m_next_delay_check_qpc = now_qpc + MsToQpc(m_qpc_freq, kIpcDelayReloadMs);
    uint32_t new_delay_ms = 0;
    const fs::path delay_path = m_plugin_dir / L"viple_mv_delay.txt";
    std::error_code ec;
    if (fs::exists(delay_path, ec)) {
        std::ifstream ifs(delay_path);
        long long val = 0;
        if ((ifs >> val) && val > 0) {
            new_delay_ms = static_cast<uint32_t>(std::clamp<long long>(val, 0ll, 5000ll));
        }
    }
    const uint32_t prev_delay = m_ipc_injected_delay_ms.exchange(new_delay_ms, std::memory_order_relaxed);
    if (prev_delay != new_delay_ms) {
        const std::string delay_utf8 = PathToUtf8(delay_path);
        LogInfo("[VIPLE-GAME-MV-IPC] Delay injection updated: %u ms -> %u ms (file: %s)",
                prev_delay, new_delay_ms, delay_utf8.c_str());
    }
}

void VipleNativeD3D12MvPlugin::IpcPublishWorkerLoop() {
    while (m_ipc_running.load(std::memory_order_acquire)) {
        const int64_t now = QueryQpcNow();
        RefreshDelayInjectionOnPublishThread(now);
        std::shared_ptr<IpcMappedSession> sess = GetActiveIpcSession();
        if (sess && sess->active.load(std::memory_order_acquire)) {
            if (sess->next_heartbeat_qpc == 0 || now >= sess->next_heartbeat_qpc) {
                WriteIpcWriterHeartbeatOnPublishThread(*sess, now);
            }
        }
        IpcPublishTask task{};
        bool has_task = false;
        {
            std::unique_lock<std::mutex> qlock(m_ipc_queue_mutex);
            if (m_ipc_publish_queue.empty()) {
                m_ipc_publish_cv.wait_for(qlock, std::chrono::milliseconds(25), [this]() {
                    return !m_ipc_publish_queue.empty() || !m_ipc_running.load(std::memory_order_acquire);
                });
            }
            if (!m_ipc_running.load(std::memory_order_acquire) && m_ipc_publish_queue.empty()) {
                break;
            }
            if (!m_ipc_publish_queue.empty()) {
                task = std::move(m_ipc_publish_queue.front());
                m_ipc_publish_queue.pop_front();
                has_task = true;
            }
        }
        if (has_task) {
            ProcessIpcPublishTaskOnWorker(task);
        }
    }
}

void VipleNativeD3D12MvPlugin::ProcessIpcPublishTaskOnWorker(IpcPublishTask& task) {
    auto release_rb_slot = [this, &task]() {
        if (task.rb_slot_index < VRMV_SLOTS) {
            m_ipc_rb_slots[task.rb_slot_index].in_use.store(false, std::memory_order_release);
        }
    };
    if (!task.fence || !task.mv8_buf || task.sbs_grid_w == 0 || task.sbs_grid_h == 0) {
        IpcSkipLog(6, "bad task");
        release_rb_slot();
        return;
    }
    // §REVIEW-1204（U037）：以前等到一次逾時之後，留在事件上的舊訊號會讓後面每一幀的等待立刻醒來、被當成 GPU 太慢丟掉。
    if (!WaitFenceValueWithin(task.fence.Get(), task.fence_value, m_ipc_fence_event, kIpcFenceWaitTimeoutMs)) {
        m_ipc_frames_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
        m_ipc_window_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
        release_rb_slot();
        return;
    }
    const int64_t gpu_done_qpc = QueryQpcNow();
    std::shared_ptr<IpcMappedSession> sess = GetActiveIpcSession();
    if (!sess || !sess->shm || !sess->active.load(std::memory_order_acquire)) {
        IpcSkipLog(7, "no active session at publish");
        release_rb_slot();
        return;
    }
    const uint64_t mv_frame_id = ++sess->local_mv_frame_id;
    sess->shm->writer.pending_gpu_done_qpc = gpu_done_qpc;
    vrmv_store_release_u64(&sess->shm->writer.pending_mv_frame_id, mv_frame_id);

    RefreshDelayInjectionOnPublishThread(gpu_done_qpc);
    const uint32_t delay_ms = m_ipc_injected_delay_ms.load(std::memory_order_relaxed);
    if (delay_ms > 0 && m_ipc_stop_event != nullptr) {
        if (WaitForSingleObject(m_ipc_stop_event, delay_ms) == WAIT_OBJECT_0) {
            release_rb_slot();
            return;
        }
    }
    if (!sess->active.load(std::memory_order_acquire)) {
        IpcSkipLog(7, "no active session at publish");
        release_rb_slot();
        return;
    }

    const uint32_t tight_row_bytes = task.sbs_grid_w * VRMV_CELL_BYTES;
    const uint32_t payload_bytes   = tight_row_bytes * task.sbs_grid_h;
    const uint32_t src_row_pitch   = task.footprint.Footprint.RowPitch;
    const uint64_t src_base_offset = task.footprint.Offset;
    if (payload_bytes == 0 ||
        payload_bytes > VRMV_SLOT_PAYLOAD_BYTES ||
        src_row_pitch < tight_row_bytes ||
        src_base_offset + static_cast<uint64_t>(src_row_pitch) * (task.sbs_grid_h - 1u) + tight_row_bytes >
            task.footprint_total_bytes) {
        IpcSkipLog(8, "payload size");
        release_rb_slot();
        return;
    }

    D3D12_RANGE read_range{
        static_cast<SIZE_T>(src_base_offset),
        static_cast<SIZE_T>(task.footprint_total_bytes)};
    void* mapped = nullptr;
    if (FAILED(task.mv8_buf->Map(0, &read_range, &mapped)) || mapped == nullptr) {
        IpcSkipLog(9, "map");
        release_rb_slot();
        return;
    }

    const uint32_t slot = static_cast<uint32_t>(mv_frame_id % VRMV_SLOTS);
    const uint64_t n    = sess->local_slot_write_count[slot]++;
    uint8_t game_frame_step = 1u;
    if (sess->last_published_game_frame != 0 && task.game_frame_index > sess->last_published_game_frame) {
        const uint64_t diff = task.game_frame_index - sess->last_published_game_frame;
        game_frame_step = static_cast<uint8_t>(std::clamp<uint64_t>(diff, 1ull, 255ull));
    }
    sess->last_published_game_frame = task.game_frame_index;

    const EyeEvalMetadata& left_eye  = task.eyes[0];
    const EyeEvalMetadata& right_eye = task.eyes[1];
    uint32_t desc_flags = 0u;
    if (left_eye.valid) {
        desc_flags |= VRMV_F_LEFT_VALID;
    }
    if (right_eye.valid) {
        desc_flags |= VRMV_F_RIGHT_VALID;
    }
    if (left_eye.depth_res_ptr != 0 && right_eye.depth_res_ptr != 0) {
        desc_flags |= VRMV_F_HAS_DEPTH;
    }
    if (((left_eye.create_flags | right_eye.create_flags) & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0) {
        desc_flags |= VRMV_F_DEPTH_INVERTED;
    }
    if (left_eye.reset != 0 || right_eye.reset != 0) {
        desc_flags |= VRMV_F_RESET;
    }
    const uint32_t mv_tex_w = (left_eye.mv_valid_w > 0) ? left_eye.mv_valid_w : left_eye.mv_tex_w;
    const uint32_t mv_tex_h = (left_eye.mv_valid_h > 0) ? left_eye.mv_valid_h : left_eye.mv_tex_h;

    vrmv_desc_t desc{};
    desc.seq              = 0;
    desc.mv_frame_id      = mv_frame_id;
    desc.generation       = sess->generation;
    desc.game_present_qpc = task.game_present_qpc;
    desc.gpu_done_qpc     = gpu_done_qpc;
    desc.publish_qpc      = 0;
    desc.flags            = desc_flags;
    desc.payload_bytes    = payload_bytes;
    desc.grid_w           = static_cast<uint16_t>(task.sbs_grid_w);
    desc.grid_h           = static_cast<uint16_t>(task.sbs_grid_h);
    desc.render_eye_w     = static_cast<uint16_t>(left_eye.render_w);
    desc.render_eye_h     = static_cast<uint16_t>(left_eye.render_h);
    desc.mv_tex_w         = static_cast<uint16_t>(mv_tex_w);
    desc.mv_tex_h         = static_cast<uint16_t>(mv_tex_h);
    desc.mv_units         = VRMV_UNITS_EYE_UV;
    desc.upscaler_kind    = VRMV_UPSCALER_DLSS;
    desc.game_frame_step  = game_frame_step;
    desc.mv_scale[0]      = left_eye.mv_scale_x;
    desc.mv_scale[1]      = left_eye.mv_scale_y;
    desc.depth_ref        = left_eye.depth_ref;
    const uint32_t negotiated_abi = m_vrmv_negotiated_abi.load(std::memory_order_acquire);
    if (negotiated_abi == VRMV_ABI_VERSION) {
        desc.flags |= VRMV_F_FRAME_SEQ;
        desc.reserved1[0] = task.engine_frame_seq;
    }

    vrmv_shm_t* shm          = sess->shm;
    vrmv_desc_t* dst_desc    = &shm->slot[slot];
    uint8_t* dst_payload     = reinterpret_cast<uint8_t*>(shm) + vrmv_payload_offset(slot);
    const uint8_t* src_bytes = static_cast<const uint8_t*>(mapped) + src_base_offset;
    vrmv_seq_write_begin(&dst_desc->seq, 2ull * n + 1ull);
    for (uint32_t y = 0; y < task.sbs_grid_h; ++y) {
        std::memcpy(
            dst_payload + static_cast<size_t>(y) * tight_row_bytes,
            src_bytes + static_cast<size_t>(y) * src_row_pitch,
            tight_row_bytes);
    }
    D3D12_RANGE write_range{0, 0};
    task.mv8_buf->Unmap(0, &write_range);
    release_rb_slot();

    const int64_t publish_qpc = QueryQpcNow();
    desc.publish_qpc = publish_qpc;
    std::memcpy(
        reinterpret_cast<char*>(dst_desc) + sizeof(uint64_t),
        reinterpret_cast<const char*>(&desc) + sizeof(uint64_t),
        sizeof(vrmv_desc_t) - sizeof(uint64_t));
    vrmv_store_release_u64(&dst_desc->seq, 2ull * n + 2ull);
    vrmv_store_release_u64(&shm->write_index, mv_frame_id);

    m_ipc_frames_published.fetch_add(1, std::memory_order_relaxed);
    m_ipc_window_published.fetch_add(1, std::memory_order_relaxed);
    const double inv_qpf_us = 1000000.0 / static_cast<double>(m_qpc_freq);
    const double gpu_to_pub_us =
        static_cast<double>(std::max<int64_t>(0ll, publish_qpc - gpu_done_qpc)) * inv_qpf_us;
    const double present_to_pub_us =
        static_cast<double>(std::max<int64_t>(0ll, publish_qpc - task.game_present_qpc)) * inv_qpf_us;
    {
        std::lock_guard<std::mutex> slock(m_ipc_stats_mutex);
        if (m_win_gpu_to_publish_us.size() < 4096u) {
            m_win_gpu_to_publish_us.push_back(gpu_to_pub_us);
            m_win_present_to_publish_us.push_back(present_to_pub_us);
        }
    }
    if (sess->next_heartbeat_qpc == 0 || publish_qpc >= sess->next_heartbeat_qpc) {
        WriteIpcWriterHeartbeatOnPublishThread(*sess, publish_qpc);
    }
}

// ============================================================================
// 掛勾、允許清單、反作弊、擁有者映射、version.dll 轉發
// 掛在函式本體（MinHook），不改虛擬表槽，避免 CFG 因呼叫目標被換掉而中止行程。
// ============================================================================

static VipleNativeD3D12MvPlugin g_native_d3d12_plugin;

static HMODULE g_self_module = nullptr;
static SRWLOCK g_hook_lock = SRWLOCK_INIT;
static PVOID g_ldr_cookie = nullptr;
static PFN_LdrUnregisterDllNotification g_pfn_ldr_unregister = nullptr;
static std::atomic<bool> g_minhook_ready{false};
static std::atomic<bool> g_ngx_hooked{false};
static std::atomic<bool> g_ngx_give_up{false};
static std::atomic<bool> g_passthrough{false};
static HANDLE g_owner_mapping = nullptr;
static void* g_owner_view = nullptr;

static PFN_ExecuteCommandLists g_orig_execute = nullptr;
static PFN_DxgiPresent g_orig_present = nullptr;
static PFN_DxgiPresent1 g_orig_present1 = nullptr;
static PFN_DxgiCreateSwapChain g_orig_create_swap = nullptr;
static PFN_DxgiCreateSwapChainForHwnd g_orig_create_hwnd = nullptr;
static PFN_DxgiCreateSwapChainForCoreWindow g_orig_create_core = nullptr;
static void* g_execute_target = nullptr;
static void* g_present_target = nullptr;
static void* g_present1_target = nullptr;
static void* g_create_swap_target = nullptr;
static void* g_create_hwnd_target = nullptr;
static void* g_create_core_target = nullptr;
static thread_local int g_present_depth = 0;
// 探針自己建 swapchain 時不要記成 present queue。只影響這條執行緒。
static thread_local int t_suppress_present_queue_note = 0;
// 探針那條 queue。DXGI 若在別的執行緒回呼 CreateSwapChain，thread_local 擋不到，用指標再擋一次。
static std::atomic<ID3D12CommandQueue*> g_ignore_present_queue{nullptr};
// 外層 Present／Present1 進入掛勾時加 1，從 1 起。Present1 再叫進 Present 時 depth 已不是 0。
static std::atomic<uint64_t> g_engine_frame_seq{0};

enum class DetourInstall { Fail, Ok, AlreadyOther };

static DetourInstall InstallDetour(void* target, void* detour, void** orig) {
    if (!LooksLikeCode(target)) {
        return DetourInstall::Fail;
    }
    MH_STATUS st = MH_CreateHook(target, detour, orig);
    if (st == MH_ERROR_ALREADY_CREATED) {
        return DetourInstall::AlreadyOther;
    }
    if (st != MH_OK) {
        LogError("[VIPLE-GAME-MV] MH_CreateHook failed: %s (%d)", MH_StatusToString(st), static_cast<int>(st));
        return DetourInstall::Fail;
    }
    st = MH_EnableHook(target);
    if (st != MH_OK) {
        LogError("[VIPLE-GAME-MV] MH_EnableHook failed: %s (%d)", MH_StatusToString(st), static_cast<int>(st));
        MH_RemoveHook(target);
        if (orig != nullptr) {
            *orig = nullptr;
        }
        return DetourInstall::Fail;
    }
    return DetourInstall::Ok;
}

static void RemoveDetour(void* target, void** orig) {
    if (target == nullptr) {
        return;
    }
    MH_DisableHook(target);
    MH_RemoveHook(target);
    if (orig != nullptr) {
        *orig = nullptr;
    }
}

static void CloseOwnerMapping() {
    if (g_owner_view != nullptr) {
        UnmapViewOfFile(g_owner_view);
        g_owner_view = nullptr;
    }
    if (g_owner_mapping != nullptr) {
        CloseHandle(g_owner_mapping);
        g_owner_mapping = nullptr;
    }
}

static bool CreateOwnerMapping(uint32_t kind) {
    wchar_t name[96]{};
    VipleMvNgxOwnerMappingName(GetCurrentProcessId(), name, 96);
    HANDLE mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(VipleMvNgxOwnerBlock), name);
    if (mapping == nullptr) {
        LogError("[VIPLE-GAME-MV] CreateFileMapping owner claim failed (err=%lu)",
                 static_cast<unsigned long>(GetLastError()));
        return false;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(VipleMvNgxOwnerBlock));
    if (view == nullptr) {
        LogError("[VIPLE-GAME-MV] MapViewOfFile owner claim failed (err=%lu)",
                 static_cast<unsigned long>(GetLastError()));
        CloseHandle(mapping);
        return false;
    }
    auto* blk = static_cast<VipleMvNgxOwnerBlock*>(view);
    blk->magic = kVipleMvNgxOwnerMagic;
    blk->pid = GetCurrentProcessId();
    blk->reserved = 0;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&blk->kind), static_cast<LONG>(kind));
    g_owner_mapping = mapping;
    g_owner_view = view;
    LogInfo("[VIPLE-GAME-MV] NGX owner claim kind=%u pid=%lu",
            kind, static_cast<unsigned long>(GetCurrentProcessId()));
    return true;
}

void SuppressCaptureForAnticheat(const char* module_utf8) {
    // loader lock 裡只舉旗，不 Join、不 Release。
    palvr_submit_request_stop();
    const bool first = !g_passthrough.exchange(true, std::memory_order_acq_rel);
    if (g_owner_view != nullptr) {
        auto* blk = static_cast<VipleMvNgxOwnerBlock*>(g_owner_view);
        InterlockedExchange(
            reinterpret_cast<volatile LONG*>(&blk->kind),
            static_cast<LONG>(kVipleMvNgxOwnerKindSuppressed));
    }
    if (first) {
        LogWarn("[VIPLE-GAME-MV] anti-cheat module \"%s\" detected; NGX capture suppressed",
                (module_utf8 != nullptr && module_utf8[0] != 0) ? module_utf8 : "unknown");
    }
}

static bool ModuleNameLooksLikeAnticheat(const wchar_t* name) {
    return ContainsIcase(name, L"easyanticheat") ||
           ContainsIcase(name, L"beclient") ||
           ContainsIcase(name, L"battleye");
}

static bool FindKnownAnticheatModule(char* utf8, size_t utf8_n) {
    static const wchar_t* kMods[] = {
        L"EasyAntiCheat.dll",
        L"EasyAntiCheat_x64.dll",
        L"EasyAntiCheat_EOS.dll",
        L"EasyAntiCheat_EOS64.dll",
        L"BEClient.dll",
        L"BEClient_x64.dll",
        L"BEClient_x86.dll",
    };
    for (const wchar_t* mod : kMods) {
        if (GetModuleHandleW(mod) != nullptr) {
            WideNullTermToUtf8Buf(mod, utf8, utf8_n);
            return true;
        }
    }
    return false;
}

// 完整模組掃描只在已離開 DllMain 之後呼叫。DllMain 只用 GetModuleHandleW。
static bool ScanProcessModulesForAnticheat(char* utf8, size_t utf8_n) {
    if (FindKnownAnticheatModule(utf8, utf8_n)) {
        return true;
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (ModuleNameLooksLikeAnticheat(me.szModule)) {
                WideNullTermToUtf8Buf(me.szModule, utf8, utf8_n);
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static void ScanAnticheatOnceOutsideLoaderLock() {
    static std::atomic<bool> done{false};
    bool expected = false;
    if (!done.compare_exchange_strong(expected, true)) {
        return;
    }
    try {
        char utf8[512]{};
        if (ScanProcessModulesForAnticheat(utf8, sizeof(utf8))) {
            SuppressCaptureForAnticheat(utf8);
        }
    } catch (...) {
        LogError("[VIPLE-GAME-MV] anti-cheat scan threw; leaving capture enabled");
    }
}

static void STDMETHODCALLTYPE Hook_ExecuteCommandLists(
    ID3D12CommandQueue* self, UINT count, ID3D12CommandList* const* lists) {
    if (!g_passthrough.load(std::memory_order_acquire)) {
        try {
            if (self != nullptr && self->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                palvr_submit_note_direct_queue(self);
            }
            g_native_d3d12_plugin.NoteExecuteCommandLists(self, count, lists);
        } catch (...) {
            g_native_d3d12_plugin.DisablePluginOnError("ExecuteCommandLists");
        }
    }
    if (g_orig_execute != nullptr) {
        g_orig_execute(self, count, lists);
    }
}

static HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* self, UINT sync_interval, UINT flags) {
    const bool outer = (g_present_depth == 0);
    ++g_present_depth;
    if (outer && !g_passthrough.load(std::memory_order_acquire)) {
        const uint64_t engine_frame_seq = g_engine_frame_seq.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        try {
            g_native_d3d12_plugin.OnPresent(self, engine_frame_seq);
        } catch (...) {
            g_native_d3d12_plugin.DisablePluginOnError("Present");
        }
    }
    const HRESULT hr = (g_orig_present != nullptr)
                           ? g_orig_present(self, sync_interval, flags)
                           : DXGI_ERROR_INVALID_CALL;
    --g_present_depth;
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_Present1(
    IDXGISwapChain* self, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    const bool outer = (g_present_depth == 0);
    ++g_present_depth;
    if (outer && !g_passthrough.load(std::memory_order_acquire)) {
        const uint64_t engine_frame_seq = g_engine_frame_seq.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        try {
            g_native_d3d12_plugin.OnPresent(self, engine_frame_seq);
        } catch (...) {
            g_native_d3d12_plugin.DisablePluginOnError("Present1");
        }
    }
    const HRESULT hr = (g_orig_present1 != nullptr)
                           ? g_orig_present1(self, sync_interval, flags, params)
                           : DXGI_ERROR_INVALID_CALL;
    --g_present_depth;
    return hr;
}

// 探針建 swapchain 的那一段。thread_local 擋這條執行緒；指標擋 DXGI 改到別的執行緒回呼。
struct ProbePresentQueueGuard {
    explicit ProbePresentQueueGuard(ID3D12CommandQueue* queue) {
        g_ignore_present_queue.store(queue, std::memory_order_release);
        ++t_suppress_present_queue_note;
    }
    ~ProbePresentQueueGuard() {
        --t_suppress_present_queue_note;
        g_ignore_present_queue.store(nullptr, std::memory_order_release);
    }
    ProbePresentQueueGuard(const ProbePresentQueueGuard&) = delete;
    ProbePresentQueueGuard& operator=(const ProbePresentQueueGuard&) = delete;
};

static void NoteD3D12PresentQueue(IUnknown* device, IDXGISwapChain* swap) {
    if (t_suppress_present_queue_note != 0 || device == nullptr || swap == nullptr) {
        return;
    }
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return;
    }
    if (queue.Get() == g_ignore_present_queue.load(std::memory_order_acquire)) {
        return;
    }
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    // 不 AddRef、不掛 Release。這就是這張 swapchain 的 present queue，複製排在它上面。
    // 壽命跟遊戲自己持有的 queue 一樣。
    palvr_submit_note_swapchain_queue(swap, queue.Get());
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChain(
    IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out_swap) {
    const HRESULT hr = (g_orig_create_swap != nullptr)
                           ? g_orig_create_swap(self, device, desc, out_swap)
                           : DXGI_ERROR_INVALID_CALL;
    if (SUCCEEDED(hr) && out_swap != nullptr && *out_swap != nullptr) {
        try {
            NoteD3D12PresentQueue(device, *out_swap);
        } catch (...) {
            LogError("[VIPLE-GAME-MV] CreateSwapChain present-queue note threw");
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForHwnd(
    IDXGIFactory2* self,
    IUnknown* device,
    HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
    IDXGIOutput* restrict_to_output,
    IDXGISwapChain1** out_swap) {
    const HRESULT hr = (g_orig_create_hwnd != nullptr)
                           ? g_orig_create_hwnd(self, device, hwnd, desc, fullscreen, restrict_to_output, out_swap)
                           : DXGI_ERROR_INVALID_CALL;
    if (SUCCEEDED(hr) && out_swap != nullptr && *out_swap != nullptr) {
        try {
            NoteD3D12PresentQueue(device, *out_swap);
        } catch (...) {
            LogError("[VIPLE-GAME-MV] CreateSwapChainForHwnd present-queue note threw");
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForCoreWindow(
    IDXGIFactory2* self,
    IUnknown* device,
    IUnknown* window,
    const DXGI_SWAP_CHAIN_DESC1* desc,
    IDXGIOutput* restrict_to_output,
    IDXGISwapChain1** out_swap) {
    const HRESULT hr = (g_orig_create_core != nullptr)
                           ? g_orig_create_core(self, device, window, desc, restrict_to_output, out_swap)
                           : DXGI_ERROR_INVALID_CALL;
    if (SUCCEEDED(hr) && out_swap != nullptr && *out_swap != nullptr) {
        try {
            NoteD3D12PresentQueue(device, *out_swap);
        } catch (...) {
            LogError("[VIPLE-GAME-MV] CreateSwapChainForCoreWindow present-queue note threw");
        }
    }
    return hr;
}

static bool InstallOneGraphicsDetour(void* target, void* detour, void** orig, void** out_target, const char* name) {
    if (target == nullptr || (out_target != nullptr && *out_target != nullptr)) {
        return false;
    }
    const DetourInstall st = InstallDetour(target, detour, orig);
    if (st == DetourInstall::Ok) {
        if (out_target != nullptr) {
            *out_target = target;
        }
        return true;
    }
    if (st == DetourInstall::AlreadyOther) {
        LogWarn("[VIPLE-GAME-MV] %s is already hooked by another module", name);
    } else {
        LogWarn("[VIPLE-GAME-MV] %s hook failed", name);
    }
    return false;
}

static void InstallSwapchainFactoryHooks(IDXGIFactory* factory, IDXGIFactory2* factory2) {
    if (factory != nullptr) {
        InstallOneGraphicsDetour(
            VtableSlot(factory, kCreateSwapChainVtbl),
            reinterpret_cast<void*>(&Hook_CreateSwapChain),
            reinterpret_cast<void**>(&g_orig_create_swap),
            &g_create_swap_target,
            "CreateSwapChain");
    }
    if (factory2 != nullptr) {
        InstallOneGraphicsDetour(
            VtableSlot(factory2, kCreateSwapChainForHwndVtbl),
            reinterpret_cast<void*>(&Hook_CreateSwapChainForHwnd),
            reinterpret_cast<void**>(&g_orig_create_hwnd),
            &g_create_hwnd_target,
            "CreateSwapChainForHwnd");
        InstallOneGraphicsDetour(
            VtableSlot(factory2, kCreateSwapChainForCoreWindowVtbl),
            reinterpret_cast<void*>(&Hook_CreateSwapChainForCoreWindow),
            reinterpret_cast<void**>(&g_orig_create_core),
            &g_create_core_target,
            "CreateSwapChainForCoreWindow");
    }
    LogInfo("[VIPLE-GAME-MV] swapchain factory hooks (legacy=%d hwnd=%d core=%d)",
            g_create_swap_target != nullptr ? 1 : 0,
            g_create_hwnd_target != nullptr ? 1 : 0,
            g_create_core_target != nullptr ? 1 : 0);
    if (g_create_hwnd_target == nullptr && g_create_swap_target == nullptr && g_create_core_target == nullptr) {
        LogWarn("[VIPLE-GAME-MV] present queue hooks missing; pq_match will stay zero");
    }
}

void TryInstallGraphicsHooksOnce() {
    static std::atomic<int> state{0};
    int expected = 0;
    if (!state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }

    bool execute_ok = false;
    bool present_ok = false;
    if (!g_passthrough.load(std::memory_order_acquire) &&
        g_minhook_ready.load(std::memory_order_acquire)) {
        HWND hwnd = nullptr;
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGISwapChain> swap;
        ComPtr<IDXGISwapChain1> swap1;
        try {
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                LogWarn("[VIPLE-GAME-MV] CreateDXGIFactory1 failed (err=%lu)",
                        static_cast<unsigned long>(GetLastError()));
            }
            // 先掛 factory。遊戲若在探針 swapchain 建完之前就建立，也抓得到 present queue。
            // 不掛 Release、不加參照。上一版在 Release 回 0 時把 queue 放掉，拆場會把 server 還在等的工作一起拆掉。
            ComPtr<IDXGIFactory2> factory2;
            if (factory) {
                factory.As(&factory2);
                InstallSwapchainFactoryHooks(factory.Get(), factory2.Get());
            }
            if (factory) {
                for (UINT i = 0;; ++i) {
                    ComPtr<IDXGIAdapter1> adapter;
                    if (factory->EnumAdapters1(i, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) {
                        break;
                    }
                    DXGI_ADAPTER_DESC1 ad{};
                    if (FAILED(adapter->GetDesc1(&ad)) || (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                        continue;
                    }
                    if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
                        break;
                    }
                }
            }
            if (!device) {
                D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
            }
            if (device) {
                D3D12_COMMAND_QUEUE_DESC qd{};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
                if (SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
                    void* exec_fn = VtableSlot(queue.Get(), kExecuteCommandListsVtbl);
                    const DetourInstall st = InstallDetour(
                        exec_fn,
                        reinterpret_cast<void*>(&Hook_ExecuteCommandLists),
                        reinterpret_cast<void**>(&g_orig_execute));
                    if (st == DetourInstall::Ok) {
                        g_execute_target = exec_fn;
                        execute_ok = true;
                    } else if (st == DetourInstall::AlreadyOther) {
                        LogWarn("[VIPLE-GAME-MV] ExecuteCommandLists is already hooked by another module; this proxy will not publish");
                    } else {
                        LogWarn("[VIPLE-GAME-MV] ExecuteCommandLists hook failed");
                    }
                }
            }

            hwnd = CreateWindowExW(0, L"STATIC", L"VipleMvD3D12Probe", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, nullptr, nullptr);
            if (hwnd == nullptr || !factory || !queue) {
                LogWarn("[VIPLE-GAME-MV] probe swapchain prerequisites failed (hwnd=%p factory=%p queue=%p err=%lu)",
                        static_cast<const void*>(hwnd),
                        static_cast<const void*>(factory.Get()),
                        static_cast<const void*>(queue.Get()),
                        static_cast<unsigned long>(GetLastError()));
            } else {
                HRESULT flip_hr = E_FAIL;
                HRESULT legacy_hr = E_FAIL;
                {
                    // 探針這張不是遊戲的 swapchain。抑制同時擋這條執行緒與探針 queue 指標。
                    ProbePresentQueueGuard suppress_probe(queue.Get());
                    if (factory2) {
                        DXGI_SWAP_CHAIN_DESC1 sd{};
                        sd.Width = 8;
                        sd.Height = 8;
                        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                        sd.SampleDesc.Count = 1;
                        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                        sd.BufferCount = 2;
                        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                        sd.Scaling = DXGI_SCALING_STRETCH;
                        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                        flip_hr = factory2->CreateSwapChainForHwnd(queue.Get(), hwnd, &sd, nullptr, nullptr, &swap1);
                        if (SUCCEEDED(flip_hr)) {
                            swap1.As(&swap);
                        }
                    }
                    if (!swap) {
                        DXGI_SWAP_CHAIN_DESC ld{};
                        ld.BufferDesc.Width = 8;
                        ld.BufferDesc.Height = 8;
                        ld.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                        ld.BufferDesc.RefreshRate.Numerator = 0;
                        ld.BufferDesc.RefreshRate.Denominator = 1;
                        ld.SampleDesc.Count = 1;
                        ld.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                        ld.BufferCount = 1;
                        ld.OutputWindow = hwnd;
                        ld.Windowed = TRUE;
                        ld.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
                        legacy_hr = factory->CreateSwapChain(queue.Get(), &ld, &swap);
                    }
                }
                if (!swap) {
                    LogWarn("[VIPLE-GAME-MV] probe swapchain failed (flip=0x%08lX legacy=0x%08lX)",
                            static_cast<unsigned long>(flip_hr), static_cast<unsigned long>(legacy_hr));
                } else {
                    LogInfo("[VIPLE-GAME-MV] probe swapchain created (%s)", swap1 ? "flip_discard" : "discard");
                    void* present_fn = VtableSlot(swap.Get(), kPresentVtbl);
                    const DetourInstall pst = InstallDetour(
                        present_fn,
                        reinterpret_cast<void*>(&Hook_Present),
                        reinterpret_cast<void**>(&g_orig_present));
                    if (pst == DetourInstall::Ok) {
                        g_present_target = present_fn;
                        present_ok = true;
                    } else if (pst == DetourInstall::AlreadyOther) {
                        LogWarn("[VIPLE-GAME-MV] Present is already hooked by another module");
                    } else {
                        LogWarn("[VIPLE-GAME-MV] Present hook failed");
                    }

                    if (!swap1) {
                        swap.As(&swap1);
                    }
                    void* present1_fn = swap1 ? VtableSlot(swap1.Get(), kPresent1Vtbl) : nullptr;
                    if (present1_fn != nullptr && present1_fn != present_fn) {
                        const DetourInstall p1 = InstallDetour(
                            present1_fn,
                            reinterpret_cast<void*>(&Hook_Present1),
                            reinterpret_cast<void**>(&g_orig_present1));
                        if (p1 == DetourInstall::Ok) {
                            g_present1_target = present1_fn;
                            present_ok = true;
                        } else if (p1 == DetourInstall::AlreadyOther) {
                            LogWarn("[VIPLE-GAME-MV] Present1 is already hooked by another module");
                        } else {
                            LogWarn("[VIPLE-GAME-MV] Present1 hook failed");
                        }
                    } else if (present1_fn != nullptr && present1_fn == present_fn && present_ok) {
                        LogInfo("[VIPLE-GAME-MV] Present1 shares the Present function");
                    }
                }
            }
        } catch (...) {
            LogError("[VIPLE-GAME-MV] graphics hook install threw; will not publish");
            execute_ok = false;
            present_ok = false;
        }
        swap1.Reset();
        swap.Reset();
        queue.Reset();
        device.Reset();
        factory.Reset();
        if (hwnd != nullptr) {
            DestroyWindow(hwnd);
        }
    }

    g_native_d3d12_plugin.NotifyGraphicsHooks(execute_ok, present_ok);
    if (execute_ok && present_ok) {
        LogInfo("[VIPLE-GAME-MV] graphics hooks installed (execute=%p present=%p present1=%p)",
                static_cast<const void*>(g_orig_execute),
                static_cast<const void*>(g_orig_present),
                static_cast<const void*>(g_orig_present1));
    } else {
        LogWarn("[VIPLE-GAME-MV] graphics hooks incomplete (execute=%d present=%d); capture will not publish",
                execute_ok ? 1 : 0, present_ok ? 1 : 0);
    }
    // 在 state 變成 2 之前送出，後續 Present 的複製才走得到未掛勾的 Execute。
    palvr_submit_set_unhooked_execute(g_orig_execute);
    state.store(2, std::memory_order_release);
}

static NVSDK_NGX_Result NVSDK_CONV Hook_CreateFeature(
    ID3D12GraphicsCommandList* cmd_list,
    NVSDK_NGX_Feature feature_id,
    NVSDK_NGX_Parameter* params,
    NVSDK_NGX_Handle** out_handle) {
    if (!g_passthrough.load(std::memory_order_acquire)) {
        ScanAnticheatOnceOutsideLoaderLock();
    }
    if (g_passthrough.load(std::memory_order_acquire)) {
        return g_native_d3d12_plugin.m_orig_create_feature
                   ? g_native_d3d12_plugin.m_orig_create_feature(cmd_list, feature_id, params, out_handle)
                   : NVSDK_NGX_Result_Fail;
    }
    return g_native_d3d12_plugin.HandleCreateFeature(cmd_list, feature_id, params, out_handle);
}

static NVSDK_NGX_Result NVSDK_CONV Hook_ReleaseFeature(NVSDK_NGX_Handle* handle) {
    if (!g_passthrough.load(std::memory_order_acquire)) {
        ScanAnticheatOnceOutsideLoaderLock();
    }
    if (g_passthrough.load(std::memory_order_acquire)) {
        return g_native_d3d12_plugin.m_orig_release_feature
                   ? g_native_d3d12_plugin.m_orig_release_feature(handle)
                   : NVSDK_NGX_Result_Fail;
    }
    return g_native_d3d12_plugin.HandleReleaseFeature(handle);
}

static NVSDK_NGX_Result NVSDK_CONV Hook_EvaluateFeature(
    ID3D12GraphicsCommandList* cmd_list,
    const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params,
    PFN_NVSDK_NGX_ProgressCallback callback) {
    if (!g_passthrough.load(std::memory_order_acquire)) {
        ScanAnticheatOnceOutsideLoaderLock();
    }
    if (g_passthrough.load(std::memory_order_acquire)) {
        return g_native_d3d12_plugin.m_orig_evaluate_feature
                   ? g_native_d3d12_plugin.m_orig_evaluate_feature(cmd_list, handle, params, callback)
                   : NVSDK_NGX_Result_Fail;
    }
    return g_native_d3d12_plugin.HandleEvaluateFeature(cmd_list, handle, params, callback, false);
}

static NVSDK_NGX_Result NVSDK_CONV Hook_EvaluateFeature_C(
    ID3D12GraphicsCommandList* cmd_list,
    const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* params,
    PFN_NVSDK_NGX_ProgressCallback callback) {
    if (!g_passthrough.load(std::memory_order_acquire)) {
        ScanAnticheatOnceOutsideLoaderLock();
    }
    if (g_passthrough.load(std::memory_order_acquire)) {
        if (g_native_d3d12_plugin.m_orig_evaluate_feature_c != nullptr) {
            return g_native_d3d12_plugin.m_orig_evaluate_feature_c(cmd_list, handle, params, callback);
        }
        return g_native_d3d12_plugin.m_orig_evaluate_feature
                   ? g_native_d3d12_plugin.m_orig_evaluate_feature(cmd_list, handle, params, callback)
                   : NVSDK_NGX_Result_Fail;
    }
    return g_native_d3d12_plugin.HandleEvaluateFeature(cmd_list, handle, params, callback, true);
}

static bool InstallOneNgxHook(HMODULE hmod, const char* export_name, void* detour, void** orig, void** out_target) {
    FARPROC proc = GetProcAddress(hmod, export_name);
    if (proc == nullptr) {
        return false;
    }
    void* target = reinterpret_cast<void*>(proc);
    const DetourInstall st = InstallDetour(target, detour, orig);
    if (st == DetourInstall::Ok) {
        if (out_target != nullptr) {
            *out_target = target;
        }
        return true;
    }
    if (st == DetourInstall::AlreadyOther) {
        LogError("[VIPLE-GAME-MV] MH_CreateHook(%s) already created by another module", export_name);
    }
    return false;
}

static void TryHookUnderscoreNvngx(HMODULE hmod) {
    if (hmod == nullptr ||
        !g_minhook_ready.load(std::memory_order_acquire) ||
        g_ngx_hooked.load(std::memory_order_acquire) ||
        g_ngx_give_up.load(std::memory_order_acquire) ||
        g_passthrough.load(std::memory_order_acquire)) {
        return;
    }
    AcquireSRWLockExclusive(&g_hook_lock);
    if (g_ngx_hooked.load(std::memory_order_relaxed) ||
        g_ngx_give_up.load(std::memory_order_relaxed) ||
        g_passthrough.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_hook_lock);
        return;
    }

    wchar_t mod_path_w[MAX_PATH * 2]{};
    GetModuleFileNameW(hmod, mod_path_w, static_cast<DWORD>(std::size(mod_path_w)));
    char mod_path_utf8[1024]{};
    WideNullTermToUtf8Buf(mod_path_w, mod_path_utf8, sizeof(mod_path_utf8));

    void* target_create = nullptr;
    void* target_release = nullptr;
    void* target_eval = nullptr;
    void* target_eval_c = nullptr;
    const bool ok_create = InstallOneNgxHook(
        hmod, "NVSDK_NGX_D3D12_CreateFeature",
        reinterpret_cast<void*>(&Hook_CreateFeature),
        reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_create_feature),
        &target_create);
    const bool ok_release = InstallOneNgxHook(
        hmod, "NVSDK_NGX_D3D12_ReleaseFeature",
        reinterpret_cast<void*>(&Hook_ReleaseFeature),
        reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_release_feature),
        &target_release);
    const bool ok_eval = InstallOneNgxHook(
        hmod, "NVSDK_NGX_D3D12_EvaluateFeature",
        reinterpret_cast<void*>(&Hook_EvaluateFeature),
        reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_evaluate_feature),
        &target_eval);
    const bool ok_eval_c = InstallOneNgxHook(
        hmod, "NVSDK_NGX_D3D12_EvaluateFeature_C",
        reinterpret_cast<void*>(&Hook_EvaluateFeature_C),
        reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_evaluate_feature_c),
        &target_eval_c);

    if (ok_create && ok_release && ok_eval) {
        g_ngx_hooked.store(true, std::memory_order_release);
        LogInfo("[VIPLE-GAME-MV] Hooked _nvngx.dll (single-layer D3D12, base=%p, path=\"%s\"): "
                "Create=%p, Release=%p, Evaluate=%p, Evaluate_C=%s",
                static_cast<const void*>(hmod),
                mod_path_utf8,
                reinterpret_cast<const void*>(g_native_d3d12_plugin.m_orig_create_feature),
                reinterpret_cast<const void*>(g_native_d3d12_plugin.m_orig_release_feature),
                reinterpret_cast<const void*>(g_native_d3d12_plugin.m_orig_evaluate_feature),
                ok_eval_c ? "hooked" : "not_exported");
    } else {
        LogError("[VIPLE-GAME-MV] Failed to hook required D3D12 exports in _nvngx.dll (create=%d, release=%d, eval=%d); releasing NGX owner claim",
                 ok_create ? 1 : 0, ok_release ? 1 : 0, ok_eval ? 1 : 0);
        if (ok_create) {
            RemoveDetour(target_create, reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_create_feature));
        }
        if (ok_release) {
            RemoveDetour(target_release, reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_release_feature));
        }
        if (ok_eval) {
            RemoveDetour(target_eval, reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_evaluate_feature));
        }
        if (ok_eval_c) {
            RemoveDetour(target_eval_c, reinterpret_cast<void**>(&g_native_d3d12_plugin.m_orig_evaluate_feature_c));
        }
        g_ngx_give_up.store(true, std::memory_order_release);
        CloseOwnerMapping();
    }
    ReleaseSRWLockExclusive(&g_hook_lock);
}

static bool UnicodeEqualsI(PCUNICODE_STRING_LDR u, const wchar_t* literal) {
    if (u == nullptr || u->Buffer == nullptr || literal == nullptr) {
        return false;
    }
    const size_t n = static_cast<size_t>(u->Length) / sizeof(wchar_t);
    const size_t m = wcslen(literal);
    if (n != m) {
        return false;
    }
    return _wcsnicmp(u->Buffer, literal, m) == 0;
}

static bool UnicodeLooksLikeAnticheat(PCUNICODE_STRING_LDR u, char* utf8, size_t utf8_n) {
    if (u == nullptr || u->Buffer == nullptr || u->Length == 0) {
        return false;
    }
    const size_t n = static_cast<size_t>(u->Length) / sizeof(wchar_t);
    if (n == 0 || n >= 260) {
        return false;
    }
    wchar_t tmp[260];
    std::memcpy(tmp, u->Buffer, n * sizeof(wchar_t));
    tmp[n] = 0;
    if (!ModuleNameLooksLikeAnticheat(tmp)) {
        return false;
    }
    WideNullTermToUtf8Buf(tmp, utf8, utf8_n);
    return true;
}

static VOID NTAPI OnLdrDllNotification(
    ULONG reason, PCLDR_DLL_NOTIFICATION_DATA data, PVOID) {
    if (reason != kLdrDllNotificationReasonLoaded || data == nullptr) {
        return;
    }
    char ac_name[512]{};
    if (UnicodeLooksLikeAnticheat(data->Loaded.BaseDllName, ac_name, sizeof(ac_name))) {
        SuppressCaptureForAnticheat(ac_name);
        return;
    }
    if (g_passthrough.load(std::memory_order_acquire) || g_ngx_give_up.load(std::memory_order_acquire)) {
        return;
    }
    if (UnicodeEqualsI(data->Loaded.BaseDllName, L"_nvngx.dll")) {
        TryHookUnderscoreNvngx(static_cast<HMODULE>(data->Loaded.DllBase));
    } else if (UnicodeEqualsI(data->Loaded.BaseDllName, L"nvngx.dll")) {
        if (HMODULE inner = GetModuleHandleW(L"_nvngx.dll")) {
            TryHookUnderscoreNvngx(inner);
        } else {
            LogInfo("[VIPLE-GAME-MV] Outer nvngx.dll loaded (base=%p); waiting for inner _nvngx.dll to hook single layer",
                    data->Loaded.DllBase);
        }
    }
}

static bool QueryExeBase(wchar_t* out, size_t cch) {
    if (out == nullptr || cch == 0) {
        return false;
    }
    out[0] = 0;
    wchar_t path[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (n == 0 || n >= std::size(path)) {
        return false;
    }
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p != 0; ++p) {
        if (*p == L'\\' || *p == L'/') {
            base = p + 1;
        }
    }
    size_t i = 0;
    for (; base[i] != 0 && i + 1 < cch; ++i) {
        out[i] = base[i];
    }
    out[i] = 0;
    return base[0] != 0;
}

static bool ExeAllowlisted(const wchar_t* base) {
    return base != nullptr &&
           (_wcsicmp(base, L"Palworld-Win64-Shipping.exe") == 0 ||
            _wcsicmp(base, L"Palworld.exe") == 0);
}

static void InitializeNativeD3D12OnAttach(HMODULE self_mod) {
    g_self_module = self_mod;
    try {
        g_logger.Initialize(self_mod);
        g_native_d3d12_plugin.InitializeOnAttach(self_mod);

        wchar_t exe_base[MAX_PATH]{};
        QueryExeBase(exe_base, std::size(exe_base));
        char exe_utf8[512]{};
        WideNullTermToUtf8Buf(exe_base, exe_utf8, sizeof(exe_utf8));
        LogInfo("[VIPLE-GAME-MV] viple_mv_native_d3d12 (version.dll) loaded in PID=%lu exe=%s",
                static_cast<unsigned long>(GetCurrentProcessId()), exe_utf8);

        if (!ExeAllowlisted(exe_base)) {
            LogWarn("[VIPLE-GAME-MV] process \"%s\" is not on the D3D12 motion-vector allowlist; version.dll will only forward exports",
                    exe_utf8);
            return;
        }

        char ac_utf8[512]{};
        if (FindKnownAnticheatModule(ac_utf8, sizeof(ac_utf8))) {
            g_passthrough.store(true, std::memory_order_release);
            if (!CreateOwnerMapping(kVipleMvNgxOwnerKindSuppressed)) {
                LogError("[VIPLE-GAME-MV] anti-cheat suppress claim was not published");
            }
            LogWarn("[VIPLE-GAME-MV] anti-cheat module \"%s\" is loaded; NGX capture will not start", ac_utf8);
            return;
        }

        if (!CreateOwnerMapping(kVipleMvNgxOwnerKindNativeD3D12)) {
            LogError("[VIPLE-GAME-MV] NGX owner claim failed; version.dll will only forward exports");
            return;
        }

        const MH_STATUS mh_st = MH_Initialize();
        if (mh_st == MH_OK || mh_st == MH_ERROR_ALREADY_INITIALIZED) {
            g_minhook_ready.store(true, std::memory_order_release);
            LogInfo("[VIPLE-GAME-MV] MinHook initialized (%s)", MH_StatusToString(mh_st));
        } else {
            LogError("[VIPLE-GAME-MV] MH_Initialize failed (%s, code=%d); releasing NGX owner claim",
                     MH_StatusToString(mh_st), static_cast<int>(mh_st));
            CloseOwnerMapping();
            return;
        }

        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll != nullptr) {
            auto pfn_reg = reinterpret_cast<PFN_LdrRegisterDllNotification>(
                GetProcAddress(ntdll, "LdrRegisterDllNotification"));
            g_pfn_ldr_unregister = reinterpret_cast<PFN_LdrUnregisterDllNotification>(
                GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
            if (pfn_reg != nullptr) {
                const NTSTATUS st = pfn_reg(0, &OnLdrDllNotification, nullptr, &g_ldr_cookie);
                LogInfo("[VIPLE-GAME-MV] LdrRegisterDllNotification status=0x%08lX (cookie=%p)",
                        static_cast<unsigned long>(st), g_ldr_cookie);
            } else {
                LogWarn("[VIPLE-GAME-MV] LdrRegisterDllNotification is not exported");
            }
        }

        if (HMODULE inner = GetModuleHandleW(L"_nvngx.dll")) {
            TryHookUnderscoreNvngx(inner);
        } else if (HMODULE outer = GetModuleHandleW(L"nvngx.dll")) {
            LogInfo("[VIPLE-GAME-MV] Outer nvngx.dll already present (base=%p), waiting for _nvngx.dll",
                    static_cast<const void*>(outer));
        }

        // 允許清單與反作弊都過了才啟動。日誌執行緒先起來，直接提交的第一行才出得去。
        g_logger.StartWorkerThread();
        palvr_submit_start();
    } catch (...) {
        g_passthrough.store(true, std::memory_order_release);
        if (g_minhook_ready.exchange(false, std::memory_order_acq_rel)) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
        }
        CloseOwnerMapping();
        LogError("[VIPLE-GAME-MV] attach failed; version.dll will only forward exports");
    }
    g_logger.FlushEarlyBootMessages();
}

static void ShutdownNativeD3D12OnDetach(bool process_terminating) {
    palvr_submit_shutdown(process_terminating);
    LogInfo("[VIPLE-GAME-MV] viple_mv_native_d3d12 detaching (process_terminating=%d)",
            process_terminating ? 1 : 0);
    if (!process_terminating) {
        if (g_ldr_cookie != nullptr && g_pfn_ldr_unregister != nullptr) {
            g_pfn_ldr_unregister(g_ldr_cookie);
            g_ldr_cookie = nullptr;
        }
        if (g_minhook_ready.exchange(false, std::memory_order_acq_rel)) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
        }
        CloseOwnerMapping();
    }
    g_native_d3d12_plugin.ShutdownWorkers(process_terminating);
    g_logger.Shutdown(process_terminating);
}

// ============================================================================
// 系統 version.dll 的 17 個匯出。轉發函式與函式表放在同一範圍，連結器才看得到符號。
// ============================================================================
namespace viple_ver {

typedef BOOL  (WINAPI *PFN_GetFileVersionInfoA)(LPCSTR, DWORD, DWORD, LPVOID);
typedef int   (WINAPI *PFN_GetFileVersionInfoByHandle)(DWORD, HANDLE, LPVOID*, PDWORD);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoExA)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoExW)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeA)(LPCSTR, LPDWORD);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeExA)(DWORD, LPCSTR, LPDWORD);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeExW)(DWORD, LPCWSTR, LPDWORD);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeW)(LPCWSTR, LPDWORD);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoW)(LPCWSTR, DWORD, DWORD, LPVOID);
typedef DWORD (WINAPI *PFN_VerFindFileA)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerFindFileW)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerInstallFileA)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerInstallFileW)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerLanguageNameA)(DWORD, LPSTR, DWORD);
typedef DWORD (WINAPI *PFN_VerLanguageNameW)(DWORD, LPWSTR, DWORD);
typedef BOOL  (WINAPI *PFN_VerQueryValueA)(LPCVOID, LPCSTR, LPVOID*, PUINT);
typedef BOOL  (WINAPI *PFN_VerQueryValueW)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

struct SystemVersionApiTable {
    HMODULE                        h_sys_version{nullptr};
    PFN_GetFileVersionInfoA        pGetFileVersionInfoA{nullptr};
    PFN_GetFileVersionInfoByHandle pGetFileVersionInfoByHandle{nullptr};
    PFN_GetFileVersionInfoExA      pGetFileVersionInfoExA{nullptr};
    PFN_GetFileVersionInfoExW      pGetFileVersionInfoExW{nullptr};
    PFN_GetFileVersionInfoSizeA    pGetFileVersionInfoSizeA{nullptr};
    PFN_GetFileVersionInfoSizeExA  pGetFileVersionInfoSizeExA{nullptr};
    PFN_GetFileVersionInfoSizeExW  pGetFileVersionInfoSizeExW{nullptr};
    PFN_GetFileVersionInfoSizeW    pGetFileVersionInfoSizeW{nullptr};
    PFN_GetFileVersionInfoW        pGetFileVersionInfoW{nullptr};
    PFN_VerFindFileA               pVerFindFileA{nullptr};
    PFN_VerFindFileW               pVerFindFileW{nullptr};
    PFN_VerInstallFileA            pVerInstallFileA{nullptr};
    PFN_VerInstallFileW            pVerInstallFileW{nullptr};
    PFN_VerLanguageNameA           pVerLanguageNameA{nullptr};
    PFN_VerLanguageNameW           pVerLanguageNameW{nullptr};
    PFN_VerQueryValueA             pVerQueryValueA{nullptr};
    PFN_VerQueryValueW             pVerQueryValueW{nullptr};
};

INIT_ONCE g_sys_ver_once = INIT_ONCE_STATIC_INIT;
SystemVersionApiTable g_sys_ver{};

BOOL CALLBACK LoadSystemVersionDllOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t sys_dir[MAX_PATH * 2]{};
    const UINT n = GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (n == 0 || n >= std::size(sys_dir) - 16u) {
        wcscpy_s(sys_dir, L"C:\\Windows\\System32");
    }
    wchar_t sys_ver_path[MAX_PATH * 2]{};
    std::swprintf(sys_ver_path, std::size(sys_ver_path), L"%ls\\version.dll", sys_dir);
    HMODULE h = LoadLibraryExW(sys_ver_path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    char path_utf8[1024]{};
    WideNullTermToUtf8Buf(sys_ver_path, path_utf8, sizeof(path_utf8));
    if (h == nullptr || h == g_self_module) {
        LogError("[VIPLE-GAME-MV] Failed to load system version.dll from \"%s\" (h=%p, err=%lu)",
                 path_utf8, static_cast<const void*>(h), static_cast<unsigned long>(GetLastError()));
        return TRUE;
    }
    g_sys_ver.h_sys_version = h;
    g_sys_ver.pGetFileVersionInfoA = reinterpret_cast<PFN_GetFileVersionInfoA>(GetProcAddress(h, "GetFileVersionInfoA"));
    g_sys_ver.pGetFileVersionInfoByHandle = reinterpret_cast<PFN_GetFileVersionInfoByHandle>(GetProcAddress(h, "GetFileVersionInfoByHandle"));
    g_sys_ver.pGetFileVersionInfoExA = reinterpret_cast<PFN_GetFileVersionInfoExA>(GetProcAddress(h, "GetFileVersionInfoExA"));
    g_sys_ver.pGetFileVersionInfoExW = reinterpret_cast<PFN_GetFileVersionInfoExW>(GetProcAddress(h, "GetFileVersionInfoExW"));
    g_sys_ver.pGetFileVersionInfoSizeA = reinterpret_cast<PFN_GetFileVersionInfoSizeA>(GetProcAddress(h, "GetFileVersionInfoSizeA"));
    g_sys_ver.pGetFileVersionInfoSizeExA = reinterpret_cast<PFN_GetFileVersionInfoSizeExA>(GetProcAddress(h, "GetFileVersionInfoSizeExA"));
    g_sys_ver.pGetFileVersionInfoSizeExW = reinterpret_cast<PFN_GetFileVersionInfoSizeExW>(GetProcAddress(h, "GetFileVersionInfoSizeExW"));
    g_sys_ver.pGetFileVersionInfoSizeW = reinterpret_cast<PFN_GetFileVersionInfoSizeW>(GetProcAddress(h, "GetFileVersionInfoSizeW"));
    g_sys_ver.pGetFileVersionInfoW = reinterpret_cast<PFN_GetFileVersionInfoW>(GetProcAddress(h, "GetFileVersionInfoW"));
    g_sys_ver.pVerFindFileA = reinterpret_cast<PFN_VerFindFileA>(GetProcAddress(h, "VerFindFileA"));
    g_sys_ver.pVerFindFileW = reinterpret_cast<PFN_VerFindFileW>(GetProcAddress(h, "VerFindFileW"));
    g_sys_ver.pVerInstallFileA = reinterpret_cast<PFN_VerInstallFileA>(GetProcAddress(h, "VerInstallFileA"));
    g_sys_ver.pVerInstallFileW = reinterpret_cast<PFN_VerInstallFileW>(GetProcAddress(h, "VerInstallFileW"));
    g_sys_ver.pVerLanguageNameA = reinterpret_cast<PFN_VerLanguageNameA>(GetProcAddress(h, "VerLanguageNameA"));
    g_sys_ver.pVerLanguageNameW = reinterpret_cast<PFN_VerLanguageNameW>(GetProcAddress(h, "VerLanguageNameW"));
    g_sys_ver.pVerQueryValueA = reinterpret_cast<PFN_VerQueryValueA>(GetProcAddress(h, "VerQueryValueA"));
    g_sys_ver.pVerQueryValueW = reinterpret_cast<PFN_VerQueryValueW>(GetProcAddress(h, "VerQueryValueW"));
    LogInfo("[VIPLE-GAME-MV] Loaded system version.dll from \"%s\" (base=%p)", path_utf8, static_cast<const void*>(h));
    return TRUE;
}

void EnsureSystemVersionLoaded() {
    InitOnceExecuteOnce(&g_sys_ver_once, &LoadSystemVersionDllOnceCallback, nullptr, nullptr);
}

} // namespace viple_ver

#pragma comment(linker, "/EXPORT:GetFileVersionInfoA=Proxy_GetFileVersionInfoA")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoByHandle=Proxy_GetFileVersionInfoByHandle")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoExA=Proxy_GetFileVersionInfoExA")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoExW=Proxy_GetFileVersionInfoExW")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoSizeA=Proxy_GetFileVersionInfoSizeA")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoSizeExA=Proxy_GetFileVersionInfoSizeExA")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoSizeExW=Proxy_GetFileVersionInfoSizeExW")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoSizeW=Proxy_GetFileVersionInfoSizeW")
#pragma comment(linker, "/EXPORT:GetFileVersionInfoW=Proxy_GetFileVersionInfoW")
#pragma comment(linker, "/EXPORT:VerFindFileA=Proxy_VerFindFileA")
#pragma comment(linker, "/EXPORT:VerFindFileW=Proxy_VerFindFileW")
#pragma comment(linker, "/EXPORT:VerInstallFileA=Proxy_VerInstallFileA")
#pragma comment(linker, "/EXPORT:VerInstallFileW=Proxy_VerInstallFileW")
#pragma comment(linker, "/EXPORT:VerLanguageNameA=Proxy_VerLanguageNameA")
#pragma comment(linker, "/EXPORT:VerLanguageNameW=Proxy_VerLanguageNameW")
#pragma comment(linker, "/EXPORT:VerQueryValueA=Proxy_VerQueryValueA")
#pragma comment(linker, "/EXPORT:VerQueryValueW=Proxy_VerQueryValueW")

extern "C" {

BOOL WINAPI Proxy_GetFileVersionInfoA(LPCSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoA
               ? viple_ver::g_sys_ver.pGetFileVersionInfoA(lptstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

int WINAPI Proxy_GetFileVersionInfoByHandle(DWORD dwFlags, HANDLE hFile, LPVOID* lplpData, PDWORD pdwLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoByHandle
               ? viple_ver::g_sys_ver.pGetFileVersionInfoByHandle(dwFlags, hFile, lplpData, pdwLen)
               : 0;
}

BOOL WINAPI Proxy_GetFileVersionInfoExA(DWORD dwFlags, LPCSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoExA
               ? viple_ver::g_sys_ver.pGetFileVersionInfoExA(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

BOOL WINAPI Proxy_GetFileVersionInfoExW(DWORD dwFlags, LPCWSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoExW
               ? viple_ver::g_sys_ver.pGetFileVersionInfoExW(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoSizeA
               ? viple_ver::g_sys_ver.pGetFileVersionInfoSizeA(lptstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeExA(DWORD dwFlags, LPCSTR lpwstrFilename, LPDWORD lpdwHandle) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoSizeExA
               ? viple_ver::g_sys_ver.pGetFileVersionInfoSizeExA(dwFlags, lpwstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeExW(DWORD dwFlags, LPCWSTR lpwstrFilename, LPDWORD lpdwHandle) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoSizeExW
               ? viple_ver::g_sys_ver.pGetFileVersionInfoSizeExW(dwFlags, lpwstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoSizeW
               ? viple_ver::g_sys_ver.pGetFileVersionInfoSizeW(lptstrFilename, lpdwHandle)
               : 0u;
}

BOOL WINAPI Proxy_GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pGetFileVersionInfoW
               ? viple_ver::g_sys_ver.pGetFileVersionInfoW(lptstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

DWORD WINAPI Proxy_VerFindFileA(
    DWORD uFlags, LPCSTR szFileName, LPCSTR szWinDir, LPCSTR szAppDir,
    LPSTR szCurDir, PUINT lpuCurDirLen, LPSTR szDestDir, PUINT lpuDestDirLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerFindFileA
               ? viple_ver::g_sys_ver.pVerFindFileA(
                     uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen)
               : 0u;
}

DWORD WINAPI Proxy_VerFindFileW(
    DWORD uFlags, LPCWSTR szFileName, LPCWSTR szWinDir, LPCWSTR szAppDir,
    LPWSTR szCurDir, PUINT lpuCurDirLen, LPWSTR szDestDir, PUINT lpuDestDirLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerFindFileW
               ? viple_ver::g_sys_ver.pVerFindFileW(
                     uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen)
               : 0u;
}

DWORD WINAPI Proxy_VerInstallFileA(
    DWORD uFlags, LPCSTR szSrcFileName, LPCSTR szDestFileName, LPCSTR szSrcDir,
    LPCSTR szDestDir, LPCSTR szCurDir, LPSTR szTmpFile, PUINT lpuTmpFileLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerInstallFileA
               ? viple_ver::g_sys_ver.pVerInstallFileA(
                     uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen)
               : 0u;
}

DWORD WINAPI Proxy_VerInstallFileW(
    DWORD uFlags, LPCWSTR szSrcFileName, LPCWSTR szDestFileName, LPCWSTR szSrcDir,
    LPCWSTR szDestDir, LPCWSTR szCurDir, LPWSTR szTmpFile, PUINT lpuTmpFileLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerInstallFileW
               ? viple_ver::g_sys_ver.pVerInstallFileW(
                     uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen)
               : 0u;
}

DWORD WINAPI Proxy_VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD cchLang) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerLanguageNameA
               ? viple_ver::g_sys_ver.pVerLanguageNameA(wLang, szLang, cchLang)
               : 0u;
}

DWORD WINAPI Proxy_VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD cchLang) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerLanguageNameW
               ? viple_ver::g_sys_ver.pVerLanguageNameW(wLang, szLang, cchLang)
               : 0u;
}

BOOL WINAPI Proxy_VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerQueryValueA
               ? viple_ver::g_sys_ver.pVerQueryValueA(pBlock, lpSubBlock, lplpBuffer, puLen)
               : FALSE;
}

BOOL WINAPI Proxy_VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen) {
    viple_ver::EnsureSystemVersionLoaded();
    return viple_ver::g_sys_ver.pVerQueryValueW
               ? viple_ver::g_sys_ver.pVerQueryValueW(pBlock, lpSubBlock, lplpBuffer, puLen)
               : FALSE;
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            DisableThreadLibraryCalls(hModule);
            InitializeNativeD3D12OnAttach(hModule);
            break;
        case DLL_PROCESS_DETACH:
            ShutdownNativeD3D12OnDetach(reserved != nullptr);
            break;
        default:
            break;
    }
    return TRUE;
}
