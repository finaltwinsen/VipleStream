// ============================================================================
// native_d3d11_main.cpp
// VipleStream §VR-GAME-MV (M-MV0 / M-MV1) — 原生 VR + D3D11 遊戲動態向量與深度擷取外掛 (version.dll)
//
// 適用目標：
//   Assetto Corsa Competizione (ACC，UE4.26，SteamVR 原生 VR，D3D11，DLSS 2.2.15)
//   以及具有相同特徵之原生 VR + D3D11 + DLSS 遊戲（不經 UEVR）。
//
// 設計重點（依 ACC 實測結果）：
//   1. 載入與代理：編譯為 version.dll，延遲載入系統 C:\Windows\System32\version.dll 並轉發全部 17 個匯出。
//   2. 單層 NGX 攔截：透過 LdrRegisterDllNotification（與背景執行緒備援）偵測 _nvngx.dll 與 nvngx.dll。
//      優先且僅在內層 _nvngx.dll 安裝 MinHook（NVSDK_NGX_D3D11_CreateFeature / ReleaseFeature /
//      EvaluateFeature / EvaluateFeature_C），避免 nvngx.dll -> _nvngx.dll 轉發造成同一次呼叫被處理兩次。
//   3. 支援晚載入（Late-Load）：若 EvaluateFeature 看到未經 CreateFeature 登錄的 Handle，當場從
//      EvaluateFeature 的參數與輸入貼圖描述補登錄（推導算圖尺寸、輸出尺寸與建立旗標）。
//   4. 分眼與非眼睛 Handle 排除（依實測）：
//      - 實測 ACC 同時存在 Id=1 (1281x801->1920x1200 桌面鏡像) 與 Id=2,3 (1436x1436->2152x2152 左右眼)。
//      - 眼睛 Handle 認定：同時存活且建立尺寸相同的一對，或評估時 Color/Depth Subrect.Base.X > 0 的 Handle
//        及其同尺寸配對（Base.X == 0 為左眼、Base.X > 0 為右眼，最高優先級）。
//      - 同時支援「單一 Handle 每幀評估兩次（第一次 Base.X == 0、第二次 Base.X > 0）」以及遊戲中途換解析度重建 Handle。
//      - 非眼睛 Handle（如桌面鏡像視窗 Id=1）直接放行、不派發 Compute、不干擾雙眼分組。
//   5. D3D11 Compute 派發與狀態保護（只在 EvaluateFeature 那條執行緒上碰遊戲 immediate context）：
//      - 於原函式呼叫前派發 cs_downsample_mv_8x8（傾印 raw 時再派發 cs_downsample_raw_mv_4x4）。
//      - ScopedD3D11ComputeStateGuard 保存並還原 CS shader、class instances、CB0、SRV 0..2、
//        CS UAV（feature level 11.0 為 8 槽、11.1 為 64 槽；還原時 initial count = -1）、sampler 0。
//      - 不呼叫 OMSetRenderTargets（那會把 OM UAV 一併清掉）。Depth 若真的綁在目前 DSV，只用
//        OMSetRenderTargetsAndUnorderedAccessViews，並以 D3D11_KEEP_UNORDERED_ACCESS_VIEWS 保留 OM UAV。
//        MV／Color 若綁在 RTV，改 CopySubresourceRegion 到私有貼圖再取樣，不動 RTV。
//      - 遊戲輸入貼圖的 SRV 只活在當次派發，不跨幀持有。params->Get 取回的裸指標不 Release。
//   6. 讀回：背景執行緒不碰遊戲的 device／immediate context，也不呼叫 SetMultithreadProtected。
//      - kBackgroundReadback=true（預設）：外掛自己 D3D11CreateDevice（同一張顯示卡）。算圖執行緒把輸出
//        CopyResource 到共享槽（SHARED | SHARED_NTHANDLE，不用 keyed mutex），Signal 共享 fence 後 Flush。
//        背景執行緒只在自己的 fence 上 SetEventOnCompletion（上限 50 ms），再在自己的 context 上
//        CopyResource 到 staging 並 Map。IPC 只讀 mv8；color8／raw_mv4 只給傾印。
//      - 備援：Device5／Context4／共享貼圖任一失敗時，只在下一次 EvaluateFeature 用 DO_NOT_WAIT 收割，晚一個遊戲幀。
//      - 行程結束（process_terminating）不做任何 D3D 呼叫。
//   7. 遊戲幀分組與結算：
//      - 嚴格「左眼 (eye=0) 開啟 -> 右眼 (eye=1) 結算」。右眼派發完成即結算一個遊戲幀，
//        同點做讀回交接、記下 game_present_qpc、喚醒 Publish 執行緒、每 600 遊戲幀輸出統計 log、檢查 viple_mv_dump.txt。
//   8. 非同步 Log 佇列：所有 log 推入記憶體佇列由背景執行緒批次寫入 viple_mv_native.log，絕不在算圖執行緒同步 Flush。
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <aclapi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <dxgi1_2.h>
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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <MinHook.h>

#include "ngx_minimal.h"
#include "vr_mv_ipc_abi.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

// ============================================================================
// 補充 ngx_minimal.h 缺少的 D3D11 NGX 函式指標型別（不修改 ngx_minimal.h）
// 對照 NVIDIA DLSS SDK include/nvsdk_ngx.h
// ============================================================================
extern "C" {

typedef NVSDK_NGX_Result (NVSDK_CONV *PFN_NVSDK_NGX_D3D11_CreateFeature)(
    ID3D11DeviceContext *InDevCtx,
    NVSDK_NGX_Feature    InFeatureID,
    NVSDK_NGX_Parameter *InParameters,
    NVSDK_NGX_Handle   **OutHandle
);

typedef NVSDK_NGX_Result (NVSDK_CONV *PFN_NVSDK_NGX_D3D11_ReleaseFeature)(
    NVSDK_NGX_Handle *InHandle
);

typedef NVSDK_NGX_Result (NVSDK_CONV *PFN_NVSDK_NGX_D3D11_EvaluateFeature)(
    ID3D11DeviceContext           *InDevCtx,
    const NVSDK_NGX_Handle        *InFeatureHandle,
    const NVSDK_NGX_Parameter     *InParameters,
    PFN_NVSDK_NGX_ProgressCallback InCallback
);

typedef NVSDK_NGX_Result (NVSDK_CONV *PFN_NVSDK_NGX_D3D11_EvaluateFeature_C)(
    ID3D11DeviceContext           *InDevCtx,
    const NVSDK_NGX_Handle        *InFeatureHandle,
    const NVSDK_NGX_Parameter     *InParameters,
    PFN_NVSDK_NGX_ProgressCallback InCallback
);

} // extern "C"

namespace {

// ============================================================================
// ntdll.dll LdrRegisterDllNotification 型別定義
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
    PVOID                       Context
);

typedef NTSTATUS (NTAPI *PFN_LdrRegisterDllNotification)(
    ULONG                          Flags,
    PLDR_DLL_NOTIFICATION_FUNCTION NotificationFunction,
    PVOID                          Context,
    PVOID                         *Cookie
);

typedef NTSTATUS (NTAPI *PFN_LdrUnregisterDllNotification)(
    PVOID Cookie
);

// ============================================================================
// QPC 時間與字串轉換輔助函式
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

// §REVIEW-1204（U037）：在 timeout_ms 內等 fence 到 value，真的完成才回 true（與 native_d3d12_main.cpp 同一套）。
// 只有等待前的 ResetEvent 不夠：之前逾時留下的 SetEventOnCompletion 登記可能在 Reset 之後才點亮事件，
// 所以每次醒來都重查完成值，被舊訊號叫醒就再等剩下的時間。事件為空或登記失敗一律當成沒等到。
bool WaitFenceValueWithin(ID3D11Fence* fence, uint64_t value, HANDLE evt, DWORD timeout_ms) {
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

// ============================================================================
// 非同步背景佇列 Logger（寫入 DLL 同目錄的 viple_mv_native.log）
// 算圖執行緒只格式化字串並推入記憶體佇列，由背景執行緒批次 WriteFile，絕不阻塞算圖執行緒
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
        const fs::path log_path = m_plugin_dir / L"viple_mv_native.log";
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

    // 僅供 DllMain 早期（背景執行緒啟動前）把已經入佇列的啟動訊息直接寫入檔案（不呼叫 FlushFileBuffers）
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

// ============================================================================
// 內嵌備援 HLSL 原始碼（與同目錄下的 cs_downsample_mv_8x8.hlsl 完全一致）
// ============================================================================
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
// 極簡零外部依賴 PNG 寫入器（複製自 plugin_main.cpp，供 M-MV0 check_mv8.py 驗證）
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
        uint16_t nlen = ~chunk_len;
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

// ============================================================================
// 將 D3D11 貼圖格式（含 Typeless 與 Depth-Stencil 格式）轉為可供 SRV 讀取的型別格式
// 涵蓋 R32G8X24_TYPELESS (ACC 實測 Depth 格式 19)、R24G8_TYPELESS、R32_TYPELESS、
// R16_TYPELESS、D32_FLOAT_S8X24_UINT、D24_UNORM_S8_UINT、D32_FLOAT、D16_UNORM 等
// ============================================================================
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
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return DXGI_FORMAT_R11G11B10_FLOAT;
        case DXGI_FORMAT_R8_TYPELESS:
            return DXGI_FORMAT_R8_UNORM;
        default:
            return fmt;
    }
}

// IEEE 754 binary16 (float16) 轉 float32，用於統計 1/8 逆深度 min/mean/max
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

// 計算緊密或帶 RowPitch 的 mv8 RGBA16F 緩衝區之逆深度統計
void ComputeMv8DepthStats(
    const uint8_t* src_bytes,
    uint32_t row_pitch,
    uint32_t sbs_w,
    uint32_t sbs_h,
    uint32_t eye_w,
    DepthGridStats& out_sbs,
    DepthGridStats out_eyes[2]) {
    out_sbs     = DepthGridStats{};
    out_eyes[0] = DepthGridStats{};
    out_eyes[1] = DepthGridStats{};
    if (src_bytes == nullptr || sbs_w == 0 || sbs_h == 0 || eye_w == 0) {
        return;
    }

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

    for (uint32_t y = 0; y < sbs_h; ++y) {
        const uint8_t* row_ptr = src_bytes + static_cast<size_t>(y) * row_pitch;
        for (uint32_t x = 0; x < sbs_w; ++x) {
            const auto* cell_u16 = reinterpret_cast<const uint16_t*>(row_ptr + static_cast<size_t>(x) * 8u);
            const float inv_z = HalfToFloat(cell_u16[2]);
            const float val   = HalfToFloat(cell_u16[3]);
            if (val > 0.01f && std::isfinite(inv_z)) {
                const int e = (x < eye_w) ? 0 : 1;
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

    if (sbs_valid > 0) {
        out_sbs.min_val       = sbs_min;
        out_sbs.max_val       = sbs_max;
        out_sbs.mean_val      = static_cast<float>(sbs_sum / static_cast<double>(sbs_valid));
        out_sbs.valid_cells   = sbs_valid;
        out_sbs.nonzero_cells = sbs_nonzero;
    }
    for (int e = 0; e < 2; ++e) {
        if (eye_valid[e] > 0) {
            out_eyes[e].min_val       = eye_min[e];
            out_eyes[e].max_val       = eye_max[e];
            out_eyes[e].mean_val      = static_cast<float>(eye_sum[e] / static_cast<double>(eye_valid[e]));
            out_eyes[e].valid_cells   = eye_valid[e];
            out_eyes[e].nonzero_cells = eye_nonzero[e];
        }
    }
}

// ============================================================================
// D3D11 Immediate Context 狀態保存與還原（ScopedD3D11ComputeStateGuard）
// 只在 EvaluateFeature 那條執行緒上使用。
//
// CS：保存並還原 shader + class instances（上限 D3D11_SHADER_MAX_INTERFACES）、
//     cbuffer 0、SRV 0..2、UAV（11.0=8 槽、11.1=64 槽，還原 initial count=-1）、sampler 0。
//     建構時先把這些 UAV 卸下，避免遊戲仍把同一張貼圖綁在 UAV 時，我們的 SRV 被 runtime 清成 null。
//
// OM：絕不呼叫 OMSetRenderTargets。那個 API 會把 OM UAV 全部解綁，還原時又裝不回去。
//     只有 unbind_dsv=true（Depth 貼圖正是目前的 DSV）才改 DSV：用
//     OMSetRenderTargetsAndUnorderedAccessViews，NumUAVs 傳 D3D11_KEEP_UNORDERED_ACCESS_VIEWS。
//     RTV 數量用「最後一個非 null RTV 的索引 + 1」，避免把 NumRTVs 撐成 8 而和 UAV 槽重疊。
// ============================================================================
class ScopedD3D11ComputeStateGuard {
public:
    explicit ScopedD3D11ComputeStateGuard(ID3D11DeviceContext* ctx, bool unbind_dsv)
        : m_ctx(ctx), m_unbind_dsv(unbind_dsv) {
        if (m_ctx == nullptr) {
            return;
        }

        m_uav_slots = D3D11_PS_CS_UAV_REGISTER_COUNT;
        {
            ComPtr<ID3D11Device> dev;
            m_ctx->GetDevice(&dev);
            if (dev && dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1) {
                m_uav_slots = D3D11_1_UAV_SLOT_COUNT;
            }
        }
        if (m_uav_slots > kMaxCsUavs) {
            m_uav_slots = kMaxCsUavs;
        }

        std::memset(m_prev_class_instances, 0, sizeof(m_prev_class_instances));
        m_num_class_instances = D3D11_SHADER_MAX_INTERFACES;
        m_ctx->CSGetShader(&m_prev_cs, m_prev_class_instances, &m_num_class_instances);
        if (m_num_class_instances > D3D11_SHADER_MAX_INTERFACES) {
            m_num_class_instances = D3D11_SHADER_MAX_INTERFACES;
        }
        m_ctx->CSGetConstantBuffers(0, 1, &m_prev_cb0);
        m_ctx->CSGetShaderResources(0, 3, m_prev_srvs);
        m_ctx->CSGetUnorderedAccessViews(0, m_uav_slots, m_prev_uavs);
        m_ctx->CSGetSamplers(0, 1, &m_prev_sampler0);

        ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* null_uavs[kMaxCsUavs] = {};
        UINT keep_uav[kMaxCsUavs];
        for (UINT i = 0; i < m_uav_slots; ++i) {
            keep_uav[i] = static_cast<UINT>(-1);
        }
        m_ctx->CSSetShaderResources(0, 3, null_srvs);
        m_ctx->CSSetUnorderedAccessViews(0, m_uav_slots, null_uavs, keep_uav);

        if (m_unbind_dsv) {
            m_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, m_prev_rtvs, &m_prev_dsv);
            m_saved_num_rtvs = 0;
            for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (m_prev_rtvs[i] != nullptr) {
                    m_saved_num_rtvs = i + 1;
                }
            }
            if (m_prev_dsv != nullptr) {
                m_ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                    m_saved_num_rtvs,
                    (m_saved_num_rtvs > 0) ? m_prev_rtvs : nullptr,
                    nullptr,
                    0,
                    D3D11_KEEP_UNORDERED_ACCESS_VIEWS,
                    nullptr,
                    nullptr);
                m_did_unbind_dsv = true;
            }
        }
    }

    ~ScopedD3D11ComputeStateGuard() {
        Restore();
    }

    void Restore() {
        if (m_ctx == nullptr || m_restored) {
            return;
        }
        m_restored = true;

        ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* null_uavs[kMaxCsUavs] = {};
        UINT keep_uav[kMaxCsUavs];
        for (UINT i = 0; i < m_uav_slots; ++i) {
            keep_uav[i] = static_cast<UINT>(-1);
        }
        // 先卸下我們的 CS SRV/UAV，再裝回遊戲的 OM DSV 與 CS 狀態，避免同一張貼圖同時是 SRV 和 DSV/UAV。
        m_ctx->CSSetShaderResources(0, 3, null_srvs);
        m_ctx->CSSetUnorderedAccessViews(0, m_uav_slots, null_uavs, keep_uav);

        if (m_did_unbind_dsv) {
            m_ctx->OMSetRenderTargetsAndUnorderedAccessViews(
                m_saved_num_rtvs,
                (m_saved_num_rtvs > 0) ? m_prev_rtvs : nullptr,
                m_prev_dsv,
                0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS,
                nullptr,
                nullptr);
        }

        m_ctx->CSSetShader(m_prev_cs, m_prev_class_instances, m_num_class_instances);
        m_ctx->CSSetConstantBuffers(0, 1, &m_prev_cb0);
        m_ctx->CSSetSamplers(0, 1, &m_prev_sampler0);
        m_ctx->CSSetUnorderedAccessViews(0, m_uav_slots, m_prev_uavs, keep_uav);
        m_ctx->CSSetShaderResources(0, 3, m_prev_srvs);

        if (m_prev_cs != nullptr) {
            m_prev_cs->Release();
            m_prev_cs = nullptr;
        }
        for (UINT i = 0; i < m_num_class_instances; ++i) {
            if (m_prev_class_instances[i] != nullptr) {
                m_prev_class_instances[i]->Release();
                m_prev_class_instances[i] = nullptr;
            }
        }
        m_num_class_instances = 0;
        if (m_prev_cb0 != nullptr) {
            m_prev_cb0->Release();
            m_prev_cb0 = nullptr;
        }
        if (m_prev_sampler0 != nullptr) {
            m_prev_sampler0->Release();
            m_prev_sampler0 = nullptr;
        }
        for (int i = 0; i < 3; ++i) {
            if (m_prev_srvs[i] != nullptr) {
                m_prev_srvs[i]->Release();
                m_prev_srvs[i] = nullptr;
            }
        }
        for (UINT i = 0; i < m_uav_slots; ++i) {
            if (m_prev_uavs[i] != nullptr) {
                m_prev_uavs[i]->Release();
                m_prev_uavs[i] = nullptr;
            }
        }
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (m_prev_rtvs[i] != nullptr) {
                m_prev_rtvs[i]->Release();
                m_prev_rtvs[i] = nullptr;
            }
        }
        if (m_prev_dsv != nullptr) {
            m_prev_dsv->Release();
            m_prev_dsv = nullptr;
        }
    }

private:
    static constexpr UINT kMaxCsUavs = D3D11_1_UAV_SLOT_COUNT;

    ID3D11DeviceContext*       m_ctx{nullptr};
    bool                       m_restored{false};
    bool                       m_unbind_dsv{false};
    bool                       m_did_unbind_dsv{false};
    UINT                       m_uav_slots{0};
    UINT                       m_saved_num_rtvs{0};
    ID3D11ComputeShader*       m_prev_cs{nullptr};
    ID3D11ClassInstance*       m_prev_class_instances[D3D11_SHADER_MAX_INTERFACES]{};
    UINT                       m_num_class_instances{0};
    ID3D11Buffer*              m_prev_cb0{nullptr};
    ID3D11ShaderResourceView*  m_prev_srvs[3]{nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* m_prev_uavs[kMaxCsUavs]{};
    ID3D11SamplerState*        m_prev_sampler0{nullptr};
    ID3D11RenderTargetView*    m_prev_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView*    m_prev_dsv{nullptr};
};

// OMGet* 取出的介面都有加參照，離開作用域必須 Release。只讀、不改狀態。
struct OmBindingSnapshot {
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* dsv{nullptr};
    ID3D11Resource*         rtv_res[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11Resource*         dsv_res{nullptr};

    ~OmBindingSnapshot() {
        Release();
    }

    void Release() {
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (rtv_res[i] != nullptr) {
                rtv_res[i]->Release();
                rtv_res[i] = nullptr;
            }
            if (rtvs[i] != nullptr) {
                rtvs[i]->Release();
                rtvs[i] = nullptr;
            }
        }
        if (dsv_res != nullptr) {
            dsv_res->Release();
            dsv_res = nullptr;
        }
        if (dsv != nullptr) {
            dsv->Release();
            dsv = nullptr;
        }
    }
};

void CaptureOmBindings(ID3D11DeviceContext* ctx, OmBindingSnapshot& out) {
    out.Release();
    if (ctx == nullptr) {
        return;
    }
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, out.rtvs, &out.dsv);
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (out.rtvs[i] != nullptr) {
            out.rtvs[i]->GetResource(&out.rtv_res[i]);
        }
    }
    if (out.dsv != nullptr) {
        out.dsv->GetResource(&out.dsv_res);
    }
}

// COM 身分比較。不同介面指標可能指向同一物件，不能只比裸指標。
bool SameComObject(IUnknown* a, IUnknown* b) {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    if (a == b) {
        return true;
    }
    IUnknown* ia = nullptr;
    IUnknown* ib = nullptr;
    const HRESULT ha = a->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&ia));
    const HRESULT hb = b->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&ib));
    const bool same = SUCCEEDED(ha) && SUCCEEDED(hb) && ia == ib;
    if (ia != nullptr) {
        ia->Release();
    }
    if (ib != nullptr) {
        ib->Release();
    }
    return same;
}

bool ResourceBoundAsRtv(const OmBindingSnapshot& om, ID3D11Resource* res) {
    if (res == nullptr) {
        return false;
    }
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (om.rtv_res[i] != nullptr && SameComObject(om.rtv_res[i], res)) {
            return true;
        }
    }
    return false;
}

bool CopyMappedRowsToTight(
    const D3D11_MAPPED_SUBRESOURCE& mapped,
    uint32_t height,
    uint32_t row_bytes,
    std::vector<uint8_t>& out) {
    if (mapped.pData == nullptr || height == 0 || row_bytes == 0 || mapped.RowPitch < row_bytes) {
        return false;
    }
    out.resize(static_cast<size_t>(row_bytes) * static_cast<size_t>(height));
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * row_bytes,
            src + static_cast<size_t>(y) * mapped.RowPitch,
            row_bytes);
    }
    return true;
}

// 傳回 1=成功、0=Map 失敗、-1=驅動例外。dst 必須已配置 height*row_bytes。
// 這個函式沒有需要解構的 C++ 物件，才能使用 __try（/EHsc 不會接住 SEH）。
int SehCopyMapReadUnmap(
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* staging,
    ID3D11Texture2D* src,
    uint8_t* dst,
    uint32_t height,
    uint32_t row_bytes) {
    if (ctx == nullptr || staging == nullptr || src == nullptr || dst == nullptr || height == 0 || row_bytes == 0) {
        return 0;
    }
    __try {
        ctx->CopyResource(staging, src);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || mapped.pData == nullptr || mapped.RowPitch < row_bytes) {
            if (SUCCEEDED(hr)) {
                ctx->Unmap(staging, 0);
            }
            return 0;
        }
        const auto* s = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                dst + static_cast<size_t>(y) * row_bytes,
                s + static_cast<size_t>(y) * mapped.RowPitch,
                row_bytes);
        }
        ctx->Unmap(staging, 0);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// ============================================================================
// 資料結構定義（與 plugin_main.cpp 對齊）
// ============================================================================
struct TrackedFeatureInfo {
    const NVSDK_NGX_Handle* handle{nullptr};
    unsigned int handle_id{0};
    NVSDK_NGX_Feature feature_id{NVSDK_NGX_Feature_Reserved0};
    int create_flags{0};
    unsigned int width{0};
    unsigned int height{0};
    unsigned int out_width{0};
    unsigned int out_height{0};
    // 支援單一 Handle 每幀評估兩次（左眼 Base.X==0、右眼 Base.X>0）時分別追蹤兩眼上一幀的 jitter
    float prev_jitter_x[2]{0.0f, 0.0f};
    float prev_jitter_y[2]{0.0f, 0.0f};
    bool has_prev_jitter[2]{false, false};
    uint64_t create_order{0};
    int assigned_eye{-1};       // -1=未配對/非眼睛(如桌面鏡像), 0=Left, 1=Right
    int last_observed_base_x{-1}; // 最近一次 EvaluateFeature 觀察到的 max(Color.Base.X, Depth.Base.X)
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
    int eye_index{0}; // 0=Left, 1=Right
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
    float depth_ref{0.1f};
    int reset{0};
    EyeSubrectMetadata subrect{};
    EyeCameraPose cam{};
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
    bool     dump_raw_mv4{false};
    uint32_t raw_mv4_eye_w{0};
    uint32_t raw_mv4_eye_h{0};
    uint32_t raw_mv4_sbs_w{0};
    uint32_t raw_mv4_sbs_h{0};
    uint32_t readback_slot{0};
    uint64_t fence_value{0};

    EyeEvalMetadata eyes[2]{};

    bool hmd_pose_valid{false};
    float hmd_pos[3]{0.0f, 0.0f, 0.0f};
    float hmd_quat[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float hmd_transform[4][4]{};

    // 若由算圖執行緒以 D3D11_QUERY_EVENT + DO_NOT_WAIT 先行讀回，則直接將緊密資料交給背景傾印執行緒寫檔
    bool pre_mapped_on_render_thread{false};
    std::vector<uint8_t> tight_mv8_bytes;
    std::vector<uint8_t> tight_color8_bytes;
    std::vector<uint8_t> tight_raw_mv4_bytes;

    // 外掛 device 上的共享視圖與 staging。背景執行緒用完後把參照交回算圖執行緒釋放，自己不對遊戲 device Release。
    ComPtr<ID3D11Fence> plugin_fence;
    ComPtr<ID3D11Texture2D> plugin_mv8;
    ComPtr<ID3D11Texture2D> plugin_mv8_staging;
    ComPtr<ID3D11Texture2D> plugin_color8;
    ComPtr<ID3D11Texture2D> plugin_color8_staging;
    ComPtr<ID3D11Texture2D> plugin_raw;
    ComPtr<ID3D11Texture2D> plugin_raw_staging;
    uint64_t plugin_epoch{0};
    uint32_t slot_life{0};
    bool raw_uses_fallback{false};
};

// Compute Shader 常數緩衝區結構（24 個 32-bit DWORD = 96 bytes，與 cs_downsample_mv_8x8.hlsl 完全一致）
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

constexpr uint32_t kReadbackSlots = 4u;

// raw 傾印若不能共享，算圖執行緒 DO_NOT_WAIT 收成這幾個狀態，背景執行緒只讀結果。
constexpr uint32_t kRawFbIdle    = 0u;
constexpr uint32_t kRawFbPending = 1u;
constexpr uint32_t kRawFbReady   = 2u;
constexpr uint32_t kRawFbFailed  = 3u;

// 遊戲 device 上的共享貼圖 + 外掛 device 上打開的同一張 + 外掛自己的 staging。
// 遊戲端物件只在算圖執行緒建立與釋放。
struct SharedTexHandoff {
    ComPtr<ID3D11Texture2D> game_tex;
    ComPtr<ID3D11Texture2D> plugin_tex;
    ComPtr<ID3D11Texture2D> plugin_staging;
    uint32_t w{0};
    uint32_t h{0};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};

    void Reset() {
        plugin_staging.Reset();
        plugin_tex.Reset();
        game_tex.Reset();
        w = 0;
        h = 0;
        format = DXGI_FORMAT_UNKNOWN;
    }
};

// RTV hazard 時用的私有複本（遊戲 device，只在算圖執行緒上）。
struct HazardCopyTex {
    ComPtr<ID3D11Texture2D> tex;
    uint32_t w{0};
    uint32_t h{0};
    DXGI_FORMAT fmt{DXGI_FORMAT_UNKNOWN};
};

struct D3D11DumpStagingSlot {
    SharedTexHandoff mv8;
    SharedTexHandoff color8;
    SharedTexHandoff raw_mv4;
    // 備援：遊戲 device 的 staging，只在算圖執行緒 Map。
    ComPtr<ID3D11Texture2D> fallback_mv8;
    ComPtr<ID3D11Texture2D> fallback_color8;
    ComPtr<ID3D11Texture2D> fallback_raw;
    ComPtr<ID3D11Query>     event_query;
    ComPtr<ID3D11Query>     raw_query;
    std::vector<uint8_t>    raw_fallback_bytes;
    std::atomic<uint32_t>   raw_fallback_state{kRawFbIdle};
    uint32_t alloc_sbs_w{0};
    uint32_t alloc_sbs_h{0};
    uint32_t alloc_raw_sbs_w{0};
    uint32_t alloc_raw_sbs_h{0};
    uint64_t pending_fence_value{0};
    // device 重建時遞增。背景執行緒只在 life 仍相符時才清 in_use，避免清掉新的一筆。
    std::atomic<uint32_t> life{1};
    std::atomic<bool> in_use{false};
};

struct D3D11IpcStagingSlot {
    SharedTexHandoff mv8;
    ComPtr<ID3D11Texture2D> fallback_staging;
    ComPtr<ID3D11Query>     event_query;
    uint32_t alloc_sbs_w{0};
    uint32_t alloc_sbs_h{0};
    uint64_t pending_fence_value{0};
    std::atomic<uint32_t> life{1};
    std::atomic<bool> in_use{false};
};

// ============================================================================
// M-MV1 跨行程 IPC 與 Server 身分驗證輔助函式（複製自 plugin_main.cpp）
// ============================================================================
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
// true：用外掛自己的 D3D11 device 在背景執行緒讀回（共享貼圖 + 共享 fence）。
// false：只在 EvaluateFeature 的執行緒上以 DO_NOT_WAIT 收割，會晚一個遊戲幀。
// 遊戲 device 永遠不呼叫 SetMultithreadProtected。背景執行緒永遠不碰遊戲的 device／immediate context。
constexpr bool     kBackgroundReadback     = true;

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

struct IpcPublishTask {
    uint64_t game_frame_index{0};
    uint32_t rb_slot_index{0};
    uint32_t sbs_grid_w{0};
    uint32_t sbs_grid_h{0};
    uint32_t eye_grid_w{0};
    uint32_t eye_grid_h{0};
    uint64_t fence_value{0};
    int64_t game_present_qpc{0};
    int64_t pre_polled_gpu_done_qpc{0};
    bool pre_mapped_on_render_thread{false};
    std::vector<uint8_t> tight_payload;
    EyeEvalMetadata eyes[2]{};
    // 外掛 device 的 fence／共享視圖／staging。不是遊戲 device 的物件。
    ComPtr<ID3D11Fence> plugin_fence;
    ComPtr<ID3D11Texture2D> plugin_src;
    ComPtr<ID3D11Texture2D> plugin_staging;
    uint64_t plugin_epoch{0};
    uint32_t slot_life{0};
};

// 成員函式裡的區域類別去呼叫 private 方法時，MSVC 會報 C2248。
// lambda 擁有該成員函式的存取權，所以用這個小物件在離開作用域時呼叫它。
template <typename Fn>
struct ScopeExit {
    explicit ScopeExit(Fn fn) : fn_(std::move(fn)) {}
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit(ScopeExit&&) = delete;
    ScopeExit& operator=(ScopeExit&&) = delete;
    ~ScopeExit() { fn_(); }

    Fn fn_;
};

} // namespace
// ============================================================================
// VipleNativeD3D11MvPlugin 主類別
// ============================================================================
class VipleNativeD3D11MvPlugin final {
public:
    VipleNativeD3D11MvPlugin() = default;

    ~VipleNativeD3D11MvPlugin() {
        ShutdownWorkers(true);
    }

    void InitializeOnAttach(HMODULE self_mod) {
        m_self_module = self_mod;
        m_qpc_freq    = QueryQpcFreq();
        m_self_pid    = GetCurrentProcessId();
        m_plugin_dir  = g_logger.GetPluginDir();
    }

    // 首次進入 Hook 時（已離開 DllMain Loader Lock）啟動背景執行緒
    void EnsureWorkersStarted() {
        if (m_workers_started.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_init_mutex);
        if (m_workers_started.load(std::memory_order_relaxed)) {
            return;
        }
        m_plugin_dir = g_logger.GetPluginDir();
        g_logger.StartWorkerThread();
        LogInfo("[VIPLE-GAME-MV] Starting background workers for viple_mv_native (dir=%s, pid=%u)",
                m_plugin_dir.u8string().c_str(),
                m_self_pid);
        StartDumpWorker();
        StartIpcWorkers();
        m_workers_started.store(true, std::memory_order_release);
    }

    void DisablePluginOnError(const char* where, DWORD seh_code = 0) {
        if (!m_plugin_disabled.exchange(true, std::memory_order_acq_rel)) {
            LogError("[VIPLE-GAME-MV] Fatal error in %s (seh=0x%08lX); disabling plugin processing to protect game",
                     where,
                     static_cast<unsigned long>(seh_code));
        }
    }

    bool IsPluginDisabled() const {
        return m_plugin_disabled.load(std::memory_order_acquire);
    }

    // ========================================================================
    // NGX D3D11 Hook 處理常式
    // ========================================================================
    NVSDK_NGX_Result HandleCreateFeature(
        ID3D11DeviceContext* dev_ctx,
        NVSDK_NGX_Feature feature_id,
        NVSDK_NGX_Parameter* params,
        NVSDK_NGX_Handle** out_handle) {
        NVSDK_NGX_Result res = m_orig_create_feature(dev_ctx, feature_id, params, out_handle);

        if (IsPluginDisabled() || !NVSDK_NGX_SUCCEED(res) || out_handle == nullptr || *out_handle == nullptr) {
            return res;
        }

        try {
            EnsureWorkersStarted();

            if (feature_id != NVSDK_NGX_Feature_SuperSampling &&
                feature_id != NVSDK_NGX_Feature_RayReconstruction) {
                LogInfo("[VIPLE-GAME-MV] Ignoring non-target NGX D3D11 FeatureID=%d (Handle=%p)",
                        static_cast<int>(feature_id),
                        static_cast<const void*>(*out_handle));
                return res;
            }

            TrackedFeatureInfo info{};
            info.handle     = *out_handle;
            info.handle_id  = (*out_handle)->Id;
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

                // 若新建立的是右眼 (assigned_eye == 1) 且左眼剛剛在同幀完成評估，保留左眼以配對同幀右眼
                if (assigned_eye != 1 || m_group_eye_ready[1]) {
                    if (assigned_eye >= 0 && (m_group_eye_ready[0] || m_group_eye_ready[1])) {
                        RecordIncompleteGameFrameLocked();
                    }
                }
            }

            LogInfo(
                "[VIPLE-GAME-MV] Tracked NGX D3D11 CreateFeature: FeatureID=%d, Handle=%p (Id=%u, order=%llu, eye=%s), "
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

    NVSDK_NGX_Result HandleReleaseFeature(NVSDK_NGX_Handle* handle) {
        if (!IsPluginDisabled() && handle != nullptr) {
            try {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_tracked_features.find(handle);
                if (it != m_tracked_features.end()) {
                    const int released_eye = it->second.assigned_eye;
                    LogInfo("[VIPLE-GAME-MV] Releasing tracked NGX D3D11 Handle=%p (Id=%u, FeatureID=%d, order=%llu, eye=%d)",
                            static_cast<const void*>(handle),
                            it->second.handle_id,
                            static_cast<int>(it->second.feature_id),
                            static_cast<unsigned long long>(it->second.create_order),
                            released_eye);
                    m_tracked_features.erase(it);
                    ReassignTrackedHandleEyesLocked();

                    // 只有被釋放的是眼睛 Handle 時，才結算未完成的半組遊戲幀（桌面鏡像 Id=1 釋放不影響眼睛分組）
                    if (released_eye >= 0 && (m_group_eye_ready[0] || m_group_eye_ready[1])) {
                        RecordIncompleteGameFrameLocked();
                    }
                }
            } catch (...) {
                DisablePluginOnError("HandleReleaseFeature");
            }
        }
        return m_orig_release_feature(handle);
    }

    NVSDK_NGX_Result HandleEvaluateFeature(
        ID3D11DeviceContext* dev_ctx,
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params,
        PFN_NVSDK_NGX_ProgressCallback callback,
        bool c_entry = false) {
        static thread_local int s_depth = 0;
        const bool outer = (s_depth == 0);
        if (outer && !IsPluginDisabled() && dev_ctx != nullptr && handle != nullptr && params != nullptr) {
            try {
                EnsureWorkersStarted();
                (c_entry ? m_eval_calls_c : m_eval_calls_plain).fetch_add(1, std::memory_order_relaxed);
                ProcessEvaluateFeaturePre(dev_ctx, handle, params);
            } catch (...) {
                DisablePluginOnError("HandleEvaluateFeature");
            }
        }
        ++s_depth;
        NVSDK_NGX_Result r = (c_entry && m_orig_evaluate_feature_c != nullptr)
                                 ? m_orig_evaluate_feature_c(dev_ctx, handle, params, callback)
                                 : m_orig_evaluate_feature(dev_ctx, handle, params, callback);
        --s_depth;
        return r;
    }

    std::atomic<uint64_t> m_eval_calls_plain{0};
    std::atomic<uint64_t> m_eval_calls_c{0};
    PFN_NVSDK_NGX_D3D11_CreateFeature     m_orig_create_feature{nullptr};
    PFN_NVSDK_NGX_D3D11_ReleaseFeature    m_orig_release_feature{nullptr};
    PFN_NVSDK_NGX_D3D11_EvaluateFeature   m_orig_evaluate_feature{nullptr};
    PFN_NVSDK_NGX_D3D11_EvaluateFeature_C m_orig_evaluate_feature_c{nullptr};

    void ShutdownWorkers(bool process_terminating) {
        // 行程結束：不 join（執行緒可能正卡在 Map），也不對任何 D3D 物件 Release。
        // 只把 COM 指標拆掉，讓後面的成員解構子看到空的 ComPtr。第二次進來直接返回。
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

        // 乾淨卸載才會走到這裡（FreeLibrary）。背景執行緒已 join，可以 Release。
        // 遊戲進行中的 device 重建則走算圖執行緒上的 ReleaseD3D11ResourcesLocked。
        if (!m_abandon_d3d.load(std::memory_order_acquire)) {
            DrainDeferredComReleasesOnRenderThread();
            ReleaseD3D11ResourcesLocked();
        }
    }

private:
    // ========================================================================
    // 輔助：從 NVSDK_NGX_Parameter 讀取 ID3D11Texture2D 與其 D3D11_TEXTURE2D_DESC
    // ========================================================================
    static bool GetParamTexture2DAndDesc(
        const NVSDK_NGX_Parameter* params,
        const char* name,
        ID3D11Resource*& out_res,
        D3D11_TEXTURE2D_DESC& out_desc) {
        out_res  = nullptr;
        out_desc = D3D11_TEXTURE2D_DESC{};
        if (params == nullptr || name == nullptr) {
            return false;
        }
        ID3D11Resource* res = nullptr;
        if (NVSDK_NGX_FAILED(params->Get(name, &res)) || res == nullptr) {
            void* raw_v = nullptr;
            if (NVSDK_NGX_SUCCEED(params->Get(name, &raw_v)) && raw_v != nullptr) {
                res = static_cast<ID3D11Resource*>(raw_v);
            }
        }
        if (res == nullptr) {
            return false;
        }
        ID3D11Texture2D* tex2d = nullptr;
        if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex2d))) ||
            tex2d == nullptr) {
            return false;
        }
        tex2d->GetDesc(&out_desc);
        tex2d->Release();
        out_res = res;
        return true;
    }

    // ========================================================================
    // 眼睛 Handle 配對與非眼睛 Handle 排除（依 ACC 實測）：
    //   - 同時存活、建立尺寸相同 (width == width && height == height && out_width == out_width && out_height == out_height)
    //     的一對認定為左右眼（若有多對，優先選 Base.X 有 0 與 >0 的一對、或接近正方形/面積最大的一對）。
    //   - 其餘尺寸不同的孤立 Handle（如 ACC 的 Id=1: 1281x801 -> 1920x1200 桌面鏡像）設為 assigned_eye = -1（排除）。
    //   - 若目前全場只有 1 個存活 Handle（可能為「單一 Handle 每幀評估兩次 Base.X 不同」或「左眼剛建好、右眼尚未建」），
    //     暫設 assigned_eye = 0，由 EvaluateFeature 依 Base.X > 0 自動判為右眼、Base.X == 0 判為左眼。
    // ========================================================================
    void ReassignTrackedHandleEyesLocked() {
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

        // 在所有存活 Handle 中尋找「建立尺寸完全相同」的最佳最新一對
        TrackedFeatureInfo* best_left  = nullptr;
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
                    // 計分：優先考量已觀察到 (Base.X==0, Base.X>0) 的組合，其次考量單眼像素面積與最新建立順序
                    uint64_t score = static_cast<uint64_t>(a->width) * static_cast<uint64_t>(a->height);
                    if ((a->last_observed_base_x == 0 && b->last_observed_base_x > 0) ||
                        (b->last_observed_base_x == 0 && a->last_observed_base_x > 0)) {
                        score += (1ull << 48);
                    }
                    if (score >= best_score) {
                        best_score = score;
                        best_left  = a;
                        best_right = b;
                    }
                }
            }
        }

        if (best_left != nullptr && best_right != nullptr) {
            // 若已經觀察過 Base.X > 0，以 Base.X > 0 為右眼最高優先權；否則先建＝左眼、後建＝右眼
            if (best_left->last_observed_base_x > 0 && best_right->last_observed_base_x == 0) {
                std::swap(best_left, best_right);
            }
            best_left->assigned_eye  = 0;
            best_right->assigned_eye = 1;
            m_paired_handle_ids[0]   = best_left->handle_id;
            m_paired_handle_ids[1]   = best_right->handle_id;
        } else if (active.size() == 1) {
            // 僅有 1 個 Handle 時（可能是單 Handle 雙次評估，或首幀左眼剛建立）
            // §REVIEW-1204（U429）：一律暫設左眼，右眼由 Evaluate 的 Base.X > 0 認定。以前依最後看到的 Base.X 設成右眼，
            // 同一個 Handle 的左眼（Base.X == 0）之後就一直被略過，而且只剩一個 Handle 時不會再重新配對。
            active[0]->assigned_eye = 0;
            m_paired_handle_ids[0]  = active[0]->handle_id;
        } else {
            // 有多個尺寸皆不相同的 Handle（例如首幀 Id=1 1281x801 已在場、Id=2 1436x1436 剛建立、Id=3 尚未建立）：
            // 若其中有任一 Handle 曾觀察到 Base.X > 0，或最新建立的 Handle 是近似正方形 VR 單眼尺寸，暫配為左眼等待同幀右眼建立
            for (auto it = active.rbegin(); it != active.rend(); ++it) {
                TrackedFeatureInfo* cand = *it;
                if (cand->last_observed_base_x > 0) {
                    cand->assigned_eye     = 1;
                    m_paired_handle_ids[1] = cand->handle_id;
                    break;
                }
                // VR 單眼算圖通常高 >= 寬 * 0.75（而平面 16:10 鏡像 1281x801 高僅為寬的 0.625），或建立順序最新
                if (cand == active.back() && cand->height * 4u >= cand->width * 3u) {
                    cand->assigned_eye     = 0;
                    m_paired_handle_ids[0] = cand->handle_id;
                    break;
                }
            }
        }

        LogInfo("[VIPLE-GAME-MV] Paired NGX D3D11 handles (active=%zu): Left=Id:%u, Right=Id:%u",
                active.size(),
                m_paired_handle_ids[0],
                m_paired_handle_ids[1]);
    }

    // 支援晚載入（Late-Load）：當 EvaluateFeature 看到不認得的 Handle 時，從參數與貼圖當場推導並補登錄
    TrackedFeatureInfo& LateRegisterHandleOnEvaluateLocked(
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params,
        const EyeSubrectMetadata& subrect,
        const D3D11_TEXTURE2D_DESC& mv_desc,
        const D3D11_TEXTURE2D_DESC& color_desc,
        bool has_color,
        const D3D11_TEXTURE2D_DESC& out_desc,
        bool has_out) {
        TrackedFeatureInfo info{};
        info.handle          = handle;
        info.handle_id       = handle->Id;
        info.feature_id      = NVSDK_NGX_Feature_SuperSampling;
        info.late_registered = true;

        int flags = 0;
        if ( NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
            info.create_flags = flags;
        } else {
            // 推導建立旗標：UE4 原生 VR 預設 Reverse-Z (DepthInverted)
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
            } else if (has_color) {
                infer_w = (subrect.color_base_x > 0) ? subrect.color_base_x : (color_desc.Width / 2u);
                infer_h = color_desc.Height;
            } else {
                infer_w = mv_desc.Width;
                infer_h = mv_desc.Height;
            }
        }

        uint32_t infer_out_w = mv_desc.Width;
        uint32_t infer_out_h = mv_desc.Height;
        unsigned int pow = 0, poh = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_OutWidth, &pow)) &&
            NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_OutHeight, &poh)) &&
            pow > 0 && poh > 0) {
            infer_out_w = pow;
            infer_out_h = poh;
        } else if (mv_desc.Width >= infer_w && mv_desc.Height >= infer_h) {
            infer_out_w = mv_desc.Width;
            infer_out_h = mv_desc.Height;
        } else if (has_out) {
            infer_out_w = out_desc.Height; // ACC 單眼輸出為正方形 2152x2152
            infer_out_h = out_desc.Height;
        }

        if (mv_desc.Width <= infer_w && infer_out_w > infer_w) {
            info.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        }

        info.width                 = infer_w;
        info.height                = infer_h;
        info.out_width             = infer_out_w;
        info.out_height            = infer_out_h;
        info.create_order          = ++m_feature_create_seq;
        info.last_observed_base_x  = static_cast<int>(std::max(subrect.color_base_x, subrect.depth_base_x));
        m_tracked_features[handle] = info;
        ReassignTrackedHandleEyesLocked();

        LogInfo("[VIPLE-GAME-MV] Late-registered NGX D3D11 Handle=%p (Id=%u, order=%llu, eye=%d): "
                "inferred In=(%ux%u), Out=(%ux%u), Flags=0x%x, BaseX=%d",
                static_cast<const void*>(handle),
                info.handle_id,
                static_cast<unsigned long long>(info.create_order),
                m_tracked_features[handle].assigned_eye,
                info.width,
                info.height,
                info.out_width,
                info.out_height,
                info.create_flags,
                info.last_observed_base_x);
        return m_tracked_features[handle];
    }

    // ========================================================================
    // EvaluateFeature 擷取、分眼與非眼睛排除、D3D11 Compute 派發與遊戲幀結算
    // ========================================================================
    void ProcessEvaluateFeaturePre(
        ID3D11DeviceContext* dev_ctx,
        const NVSDK_NGX_Handle* handle,
        const NVSDK_NGX_Parameter* params) {
        std::lock_guard<std::mutex> lock(m_mutex);

        // 0. 背景執行緒交回來的 COM 參照在這條算圖執行緒上放掉。
        //    備援路徑的 staging 也只在這裡以 DO_NOT_WAIT 收割。外掛 device 讀回進行中時這兩個佇列是空的。
        DrainDeferredComReleasesOnRenderThread();
        DrainCompletedQueryStagingOnRenderThreadLocked(dev_ctx);
        DrainCompletedQueryDumpOnRenderThreadLocked(dev_ctx);
        DrainRawDumpFallbackOnRenderThreadLocked(dev_ctx);

        // 1. 讀取公開參數、子區域（Subrect）與 D3D11 資源描述
        ID3D11Resource* mv_res    = nullptr;
        ID3D11Resource* depth_res = nullptr;
        ID3D11Resource* color_res = nullptr;
        ID3D11Resource* out_res   = nullptr;
        D3D11_TEXTURE2D_DESC mv_desc{};
        D3D11_TEXTURE2D_DESC depth_desc{};
        D3D11_TEXTURE2D_DESC color_desc{};
        D3D11_TEXTURE2D_DESC out_desc{};

        const bool has_mv    = GetParamTexture2DAndDesc(params, NVSDK_NGX_Parameter_MotionVectors, mv_res, mv_desc);
        const bool has_depth = GetParamTexture2DAndDesc(params, NVSDK_NGX_Parameter_Depth, depth_res, depth_desc);
        const bool has_color = GetParamTexture2DAndDesc(params, NVSDK_NGX_Parameter_Color, color_res, color_desc);
        const bool has_out   = GetParamTexture2DAndDesc(params, NVSDK_NGX_Parameter_Output, out_res, out_desc);

        float mv_scale_x = 1.0f;
        float mv_scale_y = 1.0f;
        float jitter_x   = 0.0f;
        float jitter_y   = 0.0f;
        int   reset      = 0;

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
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, &tmp_u))) {
            subrect.color_base_x = tmp_u;
            subrect.has_color_base_x = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, &tmp_u))) {
            subrect.color_base_y = tmp_u;
            subrect.has_color_base_y = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &tmp_u))) {
            subrect.depth_base_x = tmp_u;
            subrect.has_depth_base_x = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &tmp_u))) {
            subrect.depth_base_y = tmp_u;
            subrect.has_depth_base_y = true;
        }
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
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, &tmp_u))) {
            subrect.output_base_x = tmp_u;
            subrect.has_output_base_x = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, &tmp_u))) {
            subrect.output_base_y = tmp_u;
            subrect.has_output_base_y = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &tmp_u))) {
            subrect.render_w = tmp_u;
            subrect.has_render_w = true;
        }
        tmp_u = 0;
        if (NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &tmp_u))) {
            subrect.render_h = tmp_u;
            subrect.has_render_h = true;
        }

        if (!has_mv || mv_res == nullptr) {
            return;
        }

        // 2. 查找或晚載入補登錄 Handle
        auto it = m_tracked_features.find(handle);
        if (it == m_tracked_features.end()) {
            LateRegisterHandleOnEvaluateLocked(
                handle, params, subrect, mv_desc, color_desc, has_color, out_desc, has_out);
            it = m_tracked_features.find(handle);
            if (it == m_tracked_features.end()) {
                return;
            }
        }
        TrackedFeatureInfo& feat = it->second;

        // 若遊戲中途更改動態解析度或貼圖尺寸，同步更新 Handle 紀錄並重新配對
        const int cur_base_x = static_cast<int>(std::max({
            subrect.color_base_x, subrect.depth_base_x, subrect.mv_base_x, subrect.output_base_x}));
        bool need_repair = false;
        if (subrect.render_w > 0 && subrect.render_h > 0 &&
            (feat.width != subrect.render_w || feat.height != subrect.render_h)) {
            feat.width  = subrect.render_w;
            feat.height = subrect.render_h;
            need_repair = true;
        }
        if (feat.late_registered && mv_desc.Width > feat.width &&
            (feat.out_width != mv_desc.Width || feat.out_height != mv_desc.Height)) {
            feat.out_width  = mv_desc.Width;
            feat.out_height = mv_desc.Height;
            need_repair     = true;
        }
        if (feat.last_observed_base_x != cur_base_x) {
            const bool first_or_sign_changed =
                (feat.last_observed_base_x < 0) ||
                ((feat.last_observed_base_x > 0) != (cur_base_x > 0));
            feat.last_observed_base_x = cur_base_x;
            if (first_or_sign_changed && m_tracked_features.size() >= 2) {
                need_repair = true;
            }
        }
        if (need_repair) {
            ReassignTrackedHandleEyesLocked();
        }

        // 3. 分眼認定與非眼睛 Handle 排除（依實測）：
        //    - Base.X > 0（如 Id=3 的 Color.Subrect.Base.X = 1436）最高優先認定為右眼 (eye = 1)。
        //    - 若該 Handle 未配對 (assigned_eye < 0，例如 ACC 桌面鏡像 Id=1 1281x801) 且 Base.X == 0，
        //      直接放行、不處理、不動雙眼分組狀態！
        //    - 同時檢查並排貼圖特徵：若場上已有雙眼配對尺寸，非配對 Handle 直接略過；
        //      若單一 Handle 每幀評估兩次（第一次 Base.X == 0、第二次 Base.X > 0），自動以 cur_base_x > 0 分左右眼。
        int eye = -1;
        const char* eye_source = "ngx_handle";
        if (cur_base_x > 0) {
            eye        = 1;
            eye_source = "subrect_base_x";
        } else if (feat.assigned_eye == 0) {
            // 進一步防呆：若場上只有 1 個 Handle（例如遊戲剛啟動在平面選單只建了 Id=1 1281x801），
            // 檢查 Color/Depth 貼圖是否為並排雙眼貼圖（Width >= render_w * 2）或已經觀察過成對的眼睛 Handle。
            // ACC 選單鏡像 Id=1 的 Color 貼圖是 1284x804 (單眼大小)，而 VR 眼睛 Id=2,3 的 Color 貼圖是 2872x1436 (2 * 1436)！
            const uint32_t check_rw = (subrect.render_w > 0) ? subrect.render_w : feat.width;
            const bool is_sbs_color_or_depth =
                (has_color && check_rw > 0 && color_desc.Width >= check_rw * 2u) ||
                (has_depth && check_rw > 0 && depth_desc.Width >= check_rw * 2u);
            const bool has_paired_right_handle = (m_paired_handle_ids[1] != 0);
            if (is_sbs_color_or_depth || has_paired_right_handle) {
                eye = 0;
            } else {
                // 單一非並排平面 Handle（例如剛進遊戲選單時的 Id=1 1281x801），直接排除放行
                return;
            }
        } else {
            // assigned_eye == -1（已被排除的桌面鏡像 Handle Id=1）或 assigned_eye == 1 但 cur_base_x == 0
            return;
        }

        // 記錄每眼最新 subrect 參數；於首次評估或子區域參數發生變動時寫入 log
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
                (eye == 0) ? "Left" : "Right",
                feat.handle_id,
                eye_source,
                subrect.color_base_x, subrect.color_base_y, subrect.has_color_base_x ? 1 : 0, subrect.has_color_base_y ? 1 : 0,
                subrect.depth_base_x, subrect.depth_base_y, subrect.has_depth_base_x ? 1 : 0, subrect.has_depth_base_y ? 1 : 0,
                subrect.mv_base_x, subrect.mv_base_y, subrect.has_mv_base_x ? 1 : 0, subrect.has_mv_base_y ? 1 : 0,
                subrect.output_base_x, subrect.output_base_y, subrect.has_output_base_x ? 1 : 0, subrect.has_output_base_y ? 1 : 0,
                subrect.render_w, subrect.render_h, subrect.has_render_w ? 1 : 0, subrect.has_render_h ? 1 : 0);
        }

        // 無 UEVR，無 stereo_view_offset 佇列
        m_stats_offset_missing++;

        if (eye == 0) {
            m_stats_left_calls++;
        } else {
            m_stats_right_calls++;
        }

        // 4. 雙眼遊戲幀組必須嚴格由同幀的「左眼 (eye==0) 開啟、右眼 (eye==1) 結算」
        if (eye == 0) {
            if (m_group_eye_ready[0] || m_group_eye_ready[1]) {
                RecordIncompleteGameFrameLocked();
            }
        } else {
            if (!m_group_eye_ready[0] || m_group_eye_ready[1]) {
                RecordIncompleteGameFrameLocked();
                return;
            }
        }

        // 5. 解析貼圖尺寸、子區域偏移、MV 有效範圍與基準解析度（完全照 plugin_main.cpp 現有做法）
        const uint32_t mv_base_x    = (subrect.mv_base_x < mv_desc.Width) ? subrect.mv_base_x : 0u;
        const uint32_t mv_base_y    = (subrect.mv_base_y < mv_desc.Height) ? subrect.mv_base_y : 0u;
        const uint32_t depth_base_x = (has_depth && subrect.depth_base_x < depth_desc.Width) ? subrect.depth_base_x : 0u;
        const uint32_t depth_base_y = (has_depth && subrect.depth_base_y < depth_desc.Height) ? subrect.depth_base_y : 0u;
        const uint32_t color_base_x = (has_color && subrect.color_base_x < color_desc.Width) ? subrect.color_base_x : 0u;
        const uint32_t color_base_y = (has_color && subrect.color_base_y < color_desc.Height) ? subrect.color_base_y : 0u;

        const uint32_t mv_avail_w    = mv_desc.Width - mv_base_x;
        const uint32_t mv_avail_h    = mv_desc.Height - mv_base_y;
        const uint32_t depth_avail_w = has_depth ? (depth_desc.Width - depth_base_x) : 0u;
        const uint32_t depth_avail_h = has_depth ? (depth_desc.Height - depth_base_y) : 0u;
        const uint32_t color_avail_w = has_color ? (color_desc.Width - color_base_x) : 0u;
        const uint32_t color_avail_h = has_color ? (color_desc.Height - color_base_y) : 0u;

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
        } else if (has_color && color_avail_w > 0 && color_avail_h > 0 &&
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

        // 若未設 MVLowRes (bit 1) 且 MV 貼圖本身是輸出解析度（ACC 實測 Flags=0x49，MV=2152x2152，Render=1436x1436），
        // 則 MV 的基準分母與有效取樣範圍均為輸出尺寸 (base_w x base_h = 2152x2152)，而 Depth/Color 為算圖尺寸 (1436x1436)
        uint32_t base_w     = render_w;
        uint32_t base_h     = render_h;
        uint32_t mv_valid_w = std::min<uint32_t>(render_w, mv_avail_w);
        uint32_t mv_valid_h = std::min<uint32_t>(render_h, mv_avail_h);
        if ((feat.create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) == 0 &&
            feat.out_width > render_w &&
            mv_avail_w >= feat.out_width && mv_avail_h >= feat.out_height) {
            base_w     = feat.out_width;
            base_h     = feat.out_height;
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
        if (mv_jittered && feat.has_prev_jitter[eye] && reset == 0) {
            jitter_delta_uv_x = (jitter_x - feat.prev_jitter_x[eye]) / static_cast<float>(render_w);
            jitter_delta_uv_y = (jitter_y - feat.prev_jitter_y[eye]) / static_cast<float>(render_h);
        }
        feat.prev_jitter_x[eye]   = jitter_x;
        feat.prev_jitter_y[eye]   = jitter_y;
        feat.has_prev_jitter[eye] = true;

        m_last_mv_scale_x = mv_scale_x;
        m_last_mv_scale_y = mv_scale_y;
        m_last_render_w   = render_w;
        m_last_render_h   = render_h;

        const uint32_t eye_grid_w = std::max(1u, (render_w + 7u) / 8u);
        const uint32_t eye_grid_h = std::max(1u, (render_h + 7u) / 8u);

        const bool want_dump    = (m_dump_remaining_frames > 0);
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

        // 6. 確保 D3D11 降採樣管線與輸出貼圖已就緒
        if (!EnsureD3D11PipelineLocked(dev_ctx, eye_grid_w, eye_grid_h, want_raw_mv4, raw_mv4_eye_w, raw_mv4_eye_h)) {
            if (eye == 1 && m_group_eye_ready[0]) {
                RecordIncompleteGameFrameLocked();
            }
            return;
        }

        // 7. 無 UEVR 時的 depth_ref：完全沿用 plugin_main.cpp 公式
        //    depth_ref = std::clamp(z_near / w2m, 1e-8f, 1.0f)
        //    以 UE4 預設近平面 z_near = 10.0f (10 cm)、world_to_meters = 100.0f 計算 -> depth_ref = 0.1f
        constexpr float kUe4DefaultZNearCm      = 10.0f;
        constexpr float kUe4DefaultWorldToMeter = 100.0f;
        const float depth_ref = std::clamp(kUe4DefaultZNearCm / kUe4DefaultWorldToMeter, 1e-8f, 1.0f);
        m_last_depth_ref      = depth_ref;

        // 8. 建立當次 SRV。params->Get 的貼圖指標不擁有，不 Release。
        //    SRV 是這個函式的區域變數，狀態還原後就釋放，不跨幀持有。
        //    MV／Color／Depth 若綁在 RTV，先複製到私有貼圖再取樣，避免為了 SRV 去改 OM。
        //    Depth 若綁在 DSV，稍後由 guard 只卸 DSV（KEEP OM UAV），仍對原貼圖建 SRV。
        ComPtr<ID3D11ShaderResourceView> mv_srv;
        ComPtr<ID3D11ShaderResourceView> depth_srv;
        ComPtr<ID3D11ShaderResourceView> color_srv;
        bool unbind_depth_dsv = false;
        {
            OmBindingSnapshot om;
            CaptureOmBindings(dev_ctx, om);
            unbind_depth_dsv = has_depth && depth_res != nullptr && om.dsv_res != nullptr &&
                               SameComObject(om.dsv_res, depth_res);
            const bool mv_bound_rtv    = ResourceBoundAsRtv(om, mv_res);
            const bool depth_bound_rtv = has_depth && depth_res != nullptr && ResourceBoundAsRtv(om, depth_res);
            const bool color_bound_rtv = want_dump && has_color && color_res != nullptr && ResourceBoundAsRtv(om, color_res);

            if (mv_bound_rtv) {
                if (!CreateSrvViaPrivateCopyLocked(dev_ctx, mv_res, mv_desc, m_mv_rtv_copy, mv_srv)) {
                    CreateTempTexture2DSrvLocked(mv_res, mv_desc.Format, mv_srv);
                }
            } else if (!CreateTempTexture2DSrvLocked(mv_res, mv_desc.Format, mv_srv)) {
                if (eye == 1 && m_group_eye_ready[0]) {
                    RecordIncompleteGameFrameLocked();
                }
                return;
            }

            if (has_depth && depth_res != nullptr) {
                if (depth_bound_rtv) {
                    if (!CreateSrvViaPrivateCopyLocked(dev_ctx, depth_res, depth_desc, m_depth_rtv_copy, depth_srv)) {
                        depth_srv = m_dummy_srv;
                    }
                    unbind_depth_dsv = false;
                } else if (!CreateTempTexture2DSrvLocked(depth_res, depth_desc.Format, depth_srv)) {
                    depth_srv        = m_dummy_srv;
                    unbind_depth_dsv = false;
                }
            } else {
                depth_srv        = m_dummy_srv;
                unbind_depth_dsv = false;
            }

            if (want_dump && has_color && color_res != nullptr) {
                if (color_bound_rtv) {
                    if (!CreateSrvViaPrivateCopyLocked(dev_ctx, color_res, color_desc, m_color_rtv_copy, color_srv)) {
                        color_srv = m_dummy_srv;
                    }
                } else if (!CreateTempTexture2DSrvLocked(color_res, color_desc.Format, color_srv)) {
                    color_srv = m_dummy_srv;
                }
            } else {
                color_srv = m_dummy_srv;
            }
        }
        if (!mv_srv) {
            if (eye == 1 && m_group_eye_ready[0]) {
                RecordIncompleteGameFrameLocked();
            }
            return;
        }
        if (unbind_depth_dsv && !m_logged_dsv_unbind) {
            m_logged_dsv_unbind = true;
            LogInfo("[VIPLE-GAME-MV] Depth 正綁在 DSV：派發前只解除 DSV，OM UAV 以 D3D11_KEEP_UNORDERED_ACCESS_VIEWS 保留，不呼叫 OMSetRenderTargets");
        }

        // 9. 組裝常數緩衝區（完全對照 plugin_main.cpp）
        DownsampleRootConstants rc{};
        rc.mv_valid_dim[0]     = mv_valid_w;
        rc.mv_valid_dim[1]     = mv_valid_h;
        rc.depth_valid_dim[0]  = has_depth ? std::min<uint32_t>(render_w, depth_avail_w) : render_w;
        rc.depth_valid_dim[1]  = has_depth ? std::min<uint32_t>(render_h, depth_avail_h) : render_h;
        rc.color_valid_dim[0]  = has_color ? std::min<uint32_t>(render_w, color_avail_w) : render_w;
        rc.color_valid_dim[1]  = has_color ? std::min<uint32_t>(render_h, color_avail_h) : render_h;
        rc.eye_grid_dim[0]     = eye_grid_w;
        rc.eye_grid_dim[1]     = eye_grid_h;
        rc.eye_index           = static_cast<uint32_t>(eye);

        const bool depth_inverted =
            ((feat.create_flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0) || m_default_reverse_z;
        rc.flags = 0u;
        if (has_depth && depth_res != nullptr) {
            rc.flags |= 1u; // b0: hasDepth
        }
        if (depth_inverted) {
            rc.flags |= 2u; // b1: depthInverted (Reverse-Z)
        }
        if (mv_jittered) {
            rc.flags |= 4u; // b2: mvJittered
        }
        if (want_dump && has_color && color_res != nullptr) {
            rc.flags |= 8u; // b3: dumpColor
        }

        rc.mv_scale_to_uv[0]   = mv_scale_to_uv_x;
        rc.mv_scale_to_uv[1]   = mv_scale_to_uv_y;
        rc.jitter_delta_uv[0]  = jitter_delta_uv_x;
        rc.jitter_delta_uv[1]  = jitter_delta_uv_y;
        rc.depth_epsilon       = 0.05f;
        rc.depth_ref           = depth_ref;
        rc.mv_base[0]          = mv_base_x;
        rc.mv_base[1]          = mv_base_y;
        rc.depth_base[0]       = depth_base_x;
        rc.depth_base[1]       = depth_base_y;
        rc.color_base[0]       = color_base_x;
        rc.color_base[1]       = color_base_y;
        rc.raw_mv4_grid_dim[0] = raw_mv4_eye_w;
        rc.raw_mv4_grid_dim[1] = raw_mv4_eye_h;

        // 10. 保存 CS 狀態並派發。OM 只有 Depth 真的綁在 DSV 時才動，而且保留 OM UAV。
        //     這條執行緒就是遊戲呼叫 EvaluateFeature 的執行緒，不另取 m_ctx_mutex
        //     （背景執行緒不再碰遊戲 context，那個鎖只會製造和遊戲執行緒的鎖順序問題）。
        {
            ScopedD3D11ComputeStateGuard state_guard(dev_ctx, unbind_depth_dsv);

            dev_ctx->UpdateSubresource(m_cb0.Get(), 0, nullptr, &rc, 0, 0);

            ID3D11Buffer* cbs[1] = {m_cb0.Get()};
            dev_ctx->CSSetConstantBuffers(0, 1, cbs);

            ID3D11ShaderResourceView* srvs[3] = {
                mv_srv.Get(),
                depth_srv.Get(),
                color_srv.Get()};
            dev_ctx->CSSetShaderResources(0, 3, srvs);

            ID3D11UnorderedAccessView* uavs[3] = {
                m_out_mv8_uav.Get(),
                m_out_color8_uav.Get(),
                (want_raw_mv4 && m_out_raw_mv4_uav) ? m_out_raw_mv4_uav.Get() : nullptr};
            const UINT init_counts[3] = {
                static_cast<UINT>(-1),
                static_cast<UINT>(-1),
                static_cast<UINT>(-1)};
            dev_ctx->CSSetUnorderedAccessViews(0, 3, uavs, init_counts);

            dev_ctx->CSSetShader(m_cs_mv8.Get(), nullptr, 0);
            dev_ctx->Dispatch(eye_grid_w, eye_grid_h, 1);

            if (want_raw_mv4 && m_cs_raw_mv4 && m_out_raw_mv4_uav) {
                dev_ctx->CSSetShader(m_cs_raw_mv4.Get(), nullptr, 0);
                dev_ctx->Dispatch((raw_mv4_eye_w + 7u) / 8u, (raw_mv4_eye_h + 7u) / 8u, 1);
            }
            // state_guard 解構時先卸下我們的 CS SRV/UAV，再還原 DSV（若有動過）與原本的 CS 狀態。
        }

        // 11. 記錄本眼元資料至當前遊戲幀組（無 UEVR 時相機姿態與眼偏移填未知/0）
        EyeEvalMetadata& meta       = m_group_eye_meta[eye];
        meta.valid                  = true;
        meta.eye_index              = eye;
        meta.eye_source             = eye_source;
        meta.cross_check_offset_eye = -1;
        meta.feature_id             = static_cast<int>(feat.feature_id);
        meta.handle_id              = feat.handle_id;
        meta.create_flags           = feat.create_flags;
        meta.render_w               = render_w;
        meta.render_h               = render_h;
        meta.mv_valid_w             = mv_valid_w;
        meta.mv_valid_h             = mv_valid_h;
        meta.base_w                 = base_w;
        meta.base_h                 = base_h;
        meta.mv_tex_w               = mv_desc.Width;
        meta.mv_tex_h               = mv_desc.Height;
        meta.mv_format              = static_cast<uint32_t>(mv_desc.Format);
        meta.depth_tex_w            = depth_desc.Width;
        meta.depth_tex_h            = depth_desc.Height;
        meta.depth_format           = static_cast<uint32_t>(depth_desc.Format);
        meta.color_tex_w            = color_desc.Width;
        meta.color_tex_h            = color_desc.Height;
        meta.color_format           = static_cast<uint32_t>(color_desc.Format);
        meta.mv_res_ptr             = reinterpret_cast<uintptr_t>(mv_res);
        meta.depth_res_ptr          = reinterpret_cast<uintptr_t>(depth_res);
        meta.color_res_ptr          = reinterpret_cast<uintptr_t>(color_res);
        meta.mv_scale_x             = mv_scale_x;
        meta.mv_scale_y             = mv_scale_y;
        meta.mv_scale_to_uv_x       = mv_scale_to_uv_x;
        meta.mv_scale_to_uv_y       = mv_scale_to_uv_y;
        meta.jitter_x               = jitter_x;
        meta.jitter_y               = jitter_y;
        meta.jitter_delta_uv_x      = jitter_delta_uv_x;
        meta.jitter_delta_uv_y      = jitter_delta_uv_y;
        meta.depth_ref              = depth_ref;
        meta.reset                  = reset;
        meta.subrect                = subrect;
        meta.cam                    = EyeCameraPose{}; // has_view_offset=false, has_vr_proj=false, world_to_meters=100.0f
        m_group_eye_ready[eye]      = true;

        // 12. 遊戲幀分組結算：左眼評估 -> 右眼評估，右眼做完即結算一個遊戲幀，
        //     同時在結算點執行原本 on_present 做的所有工作（CopyResource、Fence Signal + Flush、
        //     記 game_present_qpc、推給 publish 執行緒、每 600 幀統計、檢查 viple_mv_dump.txt）
        if (m_group_eye_ready[0] && m_group_eye_ready[1]) {
            OnStereoGameFrameSettledLocked(dev_ctx, want_dump);
        }
    }

    void OnStereoGameFrameSettledLocked(ID3D11DeviceContext* dev_ctx, bool want_dump) {
        m_game_frame_index++;
        m_present_count++;
        m_stats_window_game_frames++;
        m_stats_window_presents++;
        m_stats_complete_game_frames++;

        const bool want_ipc = m_ipc_connected.load(std::memory_order_acquire);

        if (want_ipc) {
            RecordAndSubmitStereoIpcLocked(dev_ctx);
        }
        if (want_dump) {
            RecordAndSubmitStereoDumpLocked(dev_ctx);
        }
        // 若當下尚未連上 server 且未開 dump，每 600 幀仍抽樣複製一次供統計 log 印出池化後逆深度 min/mean/max
        if (!want_ipc && !want_dump && m_stats_window_game_frames >= 599u) {
            SampleDepthStatsOnlyToStagingLocked(dev_ctx);
        }

        m_group_eye_ready[0] = false;
        m_group_eye_ready[1] = false;
        m_group_eye_meta[0]  = EyeEvalMetadata{};
        m_group_eye_meta[1]  = EyeEvalMetadata{};

        // 每滿 600 個遊戲幀輸出一次統計 log（含池化後逆深度 min / mean / max 方便校正 depth_ref）
        if (m_stats_window_game_frames >= 600) {
            const double inv_gf = 1.0 / static_cast<double>(m_stats_window_game_frames);
            DepthGridStats ds{};
            {
                std::lock_guard<std::mutex> dlock(m_depth_stats_mutex);
                ds = m_latest_sbs_depth_stats;
            }
            LogInfo(
                "[VIPLE-GAME-MV] 600-game-frame stats (total_game_frames=%llu, total_presents=%llu, window_presents=%u): "
                "calls_per_game_frame=(L:%.2f, R:%.2f), stereo_game_frames=%u/%u (incomplete_skipped=%u), "
                "handles=(L:%u, R:%u), eye_mismatch=%u (offset_match=%u, offset_mismatch=%u, offset_missing=%u), "
                "mvScale=(%.4f, %.4f), render=(%ux%u)->sbs_grid=(%ux%u), "
                "depth_ref=%.4f, depth_invZ=(min:%.4f, mean:%.4f, max:%.4f, valid:%u, nz:%u)",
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
                m_eye_grid_h,
                m_last_depth_ref,
                ds.min_val,
                ds.mean_val,
                ds.max_val,
                ds.valid_cells,
                ds.nonzero_cells);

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
            LogInfo("[VIPLE-GAME-MV] readback path: %s",
                    UsingPluginReadback() ? "plugin-device shared fence" : "render-thread DO_NOT_WAIT fallback");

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

        // 每 15 個遊戲幀檢查一次 viple_mv_dump.txt
        CheckDumpTriggerFileLocked();
    }

    void RecordIncompleteGameFrameLocked() {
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
        m_group_eye_meta[0]  = EyeEvalMetadata{};
        m_group_eye_meta[1]  = EyeEvalMetadata{};
    }

    // ========================================================================
    // D3D11 管線與資源管理
    // ========================================================================
    bool EnsureD3D11PipelineLocked(
        ID3D11DeviceContext* dev_ctx,
        uint32_t eye_grid_w,
        uint32_t eye_grid_h,
        bool want_raw_mv4,
        uint32_t raw_mv4_eye_w,
        uint32_t raw_mv4_eye_h) {
        if (dev_ctx == nullptr) {
            return false;
        }
        ComPtr<ID3D11Device> dev;
        dev_ctx->GetDevice(&dev);
        if (!dev) {
            return false;
        }

        if (m_device.Get() != dev.Get() || m_imm_ctx.Get() != dev_ctx) {
            // 遊戲 device 上的資源只在這條算圖執行緒釋放。不呼叫 SetMultithreadProtected：
            // ACC 本來就有多條執行緒在用 immediate context，打開那個鎖再讓背景執行緒 Map，
            // 會和 NVIDIA 驅動的 threaded optimization 互卡（實測 RenderThread 卡在 Map 的 critical section）。
            ReleaseD3D11ResourcesLocked();
            m_device  = dev;
            m_imm_ctx = dev_ctx;
            m_device.As(&m_device5);
            m_imm_ctx.As(&m_ctx4);
        }

        // 1. 編譯並建立 Compute Shaders 與 Constant Buffer b0
        if (!m_cs_mv8 || !m_cs_raw_mv4 || !m_cb0) {
            if (!CreateComputePipelineLocked()) {
                return false;
            }
        }

        // 2. 建立 Dummy 1x1 貼圖與 SRV
        if (!m_dummy_tex || !m_dummy_srv) {
            D3D11_TEXTURE2D_DESC dummy_desc{};
            dummy_desc.Width              = 1;
            dummy_desc.Height             = 1;
            dummy_desc.MipLevels          = 1;
            dummy_desc.ArraySize          = 1;
            dummy_desc.Format             = DXGI_FORMAT_R32_FLOAT;
            dummy_desc.SampleDesc.Count   = 1;
            dummy_desc.Usage              = D3D11_USAGE_DEFAULT;
            dummy_desc.BindFlags          = D3D11_BIND_SHADER_RESOURCE;

            float zero_pixel = 0.0f;
            D3D11_SUBRESOURCE_DATA init_data{};
            init_data.pSysMem     = &zero_pixel;
            init_data.SysMemPitch = sizeof(float);

            if (FAILED(m_device->CreateTexture2D(&dummy_desc, &init_data, &m_dummy_tex)) ||
                FAILED(m_device->CreateShaderResourceView(m_dummy_tex.Get(), nullptr, &m_dummy_srv))) {
                LogError("[VIPLE-GAME-MV] Failed to create D3D11 dummy 1x1 SRV texture");
                return false;
            }
        }

        // 3. 建立或調整 1/8 雙眼並排輸出貼圖與 UAV (OutMv8: RGBA16F, OutColor8: RGBA8_UNORM)
        if (!m_out_mv8_tex || !m_out_mv8_uav || !m_out_color8_tex || !m_out_color8_uav ||
            m_eye_grid_w != eye_grid_w || m_eye_grid_h != eye_grid_h) {
            m_out_mv8_uav.Reset();
            m_out_mv8_tex.Reset();
            m_out_color8_uav.Reset();
            m_out_color8_tex.Reset();

            const uint32_t sbs_w = eye_grid_w * 2u;
            const uint32_t sbs_h = eye_grid_h;

            D3D11_TEXTURE2D_DESC tex_desc{};
            tex_desc.Width            = sbs_w;
            tex_desc.Height           = sbs_h;
            tex_desc.MipLevels        = 1;
            tex_desc.ArraySize        = 1;
            tex_desc.Format           = DXGI_FORMAT_R16G16B16A16_FLOAT;
            tex_desc.SampleDesc.Count = 1;
            tex_desc.Usage            = D3D11_USAGE_DEFAULT;
            tex_desc.BindFlags        = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

            if (FAILED(m_device->CreateTexture2D(&tex_desc, nullptr, &m_out_mv8_tex)) ||
                FAILED(m_device->CreateUnorderedAccessView(m_out_mv8_tex.Get(), nullptr, &m_out_mv8_uav))) {
                LogError("[VIPLE-GAME-MV] Failed to create D3D11 OutMv8 texture/UAV (%ux%u)", sbs_w, sbs_h);
                return false;
            }

            tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            if (FAILED(m_device->CreateTexture2D(&tex_desc, nullptr, &m_out_color8_tex)) ||
                FAILED(m_device->CreateUnorderedAccessView(m_out_color8_tex.Get(), nullptr, &m_out_color8_uav))) {
                LogError("[VIPLE-GAME-MV] Failed to create D3D11 OutColor8 texture/UAV (%ux%u)", sbs_w, sbs_h);
                return false;
            }

            m_eye_grid_w = eye_grid_w;
            m_eye_grid_h = eye_grid_h;

            LogInfo("[VIPLE-GAME-MV] Allocated D3D11 1/8 SBS output textures: eye_grid=(%ux%u), sbs_grid=(%ux%u)",
                    eye_grid_w, eye_grid_h, sbs_w, sbs_h);
        }

        // 3b. 若啟用 raw 除錯傾印，建立或調整 1/4 原始 MV 雙眼並排輸出貼圖 (OutRawMv4: RG32F)
        if (want_raw_mv4 && raw_mv4_eye_w > 0 && raw_mv4_eye_h > 0) {
            if (!m_out_raw_mv4_tex || !m_out_raw_mv4_uav ||
                m_raw_mv4_eye_w != raw_mv4_eye_w || m_raw_mv4_eye_h != raw_mv4_eye_h) {
                m_out_raw_mv4_uav.Reset();
                m_out_raw_mv4_tex.Reset();

                const uint32_t raw_sbs_w = raw_mv4_eye_w * 2u;
                const uint32_t raw_sbs_h = raw_mv4_eye_h;

                D3D11_TEXTURE2D_DESC raw_desc{};
                raw_desc.Width            = raw_sbs_w;
                raw_desc.Height           = raw_sbs_h;
                raw_desc.MipLevels        = 1;
                raw_desc.ArraySize        = 1;
                raw_desc.Format           = DXGI_FORMAT_R32G32_FLOAT;
                raw_desc.SampleDesc.Count = 1;
                raw_desc.Usage            = D3D11_USAGE_DEFAULT;
                raw_desc.BindFlags        = D3D11_BIND_UNORDERED_ACCESS;

                if (FAILED(m_device->CreateTexture2D(&raw_desc, nullptr, &m_out_raw_mv4_tex)) ||
                    FAILED(m_device->CreateUnorderedAccessView(m_out_raw_mv4_tex.Get(), nullptr, &m_out_raw_mv4_uav))) {
                    LogError("[VIPLE-GAME-MV] Failed to create D3D11 OutRawMv4 texture/UAV (%ux%u)", raw_sbs_w, raw_sbs_h);
                    return false;
                }

                m_raw_mv4_eye_w = raw_mv4_eye_w;
                m_raw_mv4_eye_h = raw_mv4_eye_h;

                LogInfo("[VIPLE-GAME-MV] Allocated D3D11 1/4 raw MV SBS output texture (RG32F): eye_grid=(%ux%u), sbs_grid=(%ux%u)",
                        raw_mv4_eye_w, raw_mv4_eye_h, raw_sbs_w, raw_sbs_h);
            }
        }

        // 4. 決定讀回路徑。成功時外掛自己有一個 D3D11 device，背景執行緒只碰那個 device。
        if (!m_readback_path_decided) {
            m_readback_path_decided = true;
            m_ipc_fence_counter     = 0;
            m_fence_counter         = 0;
            if (!kBackgroundReadback) {
                m_use_plugin_readback.store(false, std::memory_order_release);
                LogWarn("[VIPLE-GAME-MV] 讀回路徑：算圖執行緒 DO_NOT_WAIT 備援（kBackgroundReadback=false）。不呼叫 SetMultithreadProtected。");
            } else if (m_plugin_context_faulted.load(std::memory_order_acquire)) {
                m_use_plugin_readback.store(false, std::memory_order_release);
                LogWarn("[VIPLE-GAME-MV] 讀回路徑：算圖執行緒 DO_NOT_WAIT 備援（外掛 context 已故障）。");
            } else if (!SetupPluginReadbackLocked()) {
                m_use_plugin_readback.store(false, std::memory_order_release);
                LogWarn("[VIPLE-GAME-MV] 讀回路徑：算圖執行緒 DO_NOT_WAIT 備援（外掛 device、共享 fence 或共享貼圖不可用），會晚一個遊戲幀。");
            } else {
                m_use_plugin_readback.store(true, std::memory_order_release);
            }
        }

        return true;
    }

    bool CompileCsEntryLocked(const char* entry_point, ComPtr<ID3DBlob>& out_blob) {
        ComPtr<ID3DBlob> err_blob;
        const fs::path hlsl_path = m_plugin_dir / L"cs_downsample_mv_8x8.hlsl";
        UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;

        HRESULT hr = E_FAIL;
        std::error_code ec;
        if (!m_plugin_dir.empty() && fs::exists(hlsl_path, ec)) {
            hr = D3DCompileFromFile(
                hlsl_path.c_str(),
                nullptr,
                nullptr,
                entry_point,
                "cs_5_0",
                compile_flags,
                0,
                &out_blob,
                &err_blob);
            if (SUCCEEDED(hr) && out_blob) {
                LogInfo("[VIPLE-GAME-MV] Compiled %s from file: %s",
                        entry_point,
                        hlsl_path.u8string().c_str());
                return true;
            }
            LogWarn("[VIPLE-GAME-MV] D3DCompileFromFile(%s) failed (%s), falling back to embedded HLSL",
                    entry_point,
                    err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "unknown");
            err_blob.Reset();
        }

        hr = D3DCompile(
            kEmbeddedDownsampleHlsl,
            std::strlen(kEmbeddedDownsampleHlsl),
            "cs_downsample_mv_8x8_embedded.hlsl",
            nullptr,
            nullptr,
            entry_point,
            "cs_5_0",
            compile_flags,
            0,
            &out_blob,
            &err_blob);
        if (FAILED(hr) || !out_blob) {
            LogError("[VIPLE-GAME-MV] Failed to compile embedded %s: %s",
                     entry_point,
                     err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "unknown");
            return false;
        }
        LogInfo("[VIPLE-GAME-MV] Compiled %s from embedded HLSL source", entry_point);
        return true;
    }

    bool CreateComputePipelineLocked() {
        ComPtr<ID3DBlob> cs_blob;
        ComPtr<ID3DBlob> cs_raw4_blob;
        if (!CompileCsEntryLocked("cs_downsample_mv_8x8", cs_blob) ||
            !CompileCsEntryLocked("cs_downsample_raw_mv_4x4", cs_raw4_blob)) {
            return false;
        }

        if (FAILED(m_device->CreateComputeShader(
                cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &m_cs_mv8))) {
            LogError("[VIPLE-GAME-MV] CreateComputeShader(cs_downsample_mv_8x8) failed");
            return false;
        }
        if (FAILED(m_device->CreateComputeShader(
                cs_raw4_blob->GetBufferPointer(), cs_raw4_blob->GetBufferSize(), nullptr, &m_cs_raw_mv4))) {
            LogError("[VIPLE-GAME-MV] CreateComputeShader(cs_downsample_raw_mv_4x4) failed");
            return false;
        }

        D3D11_BUFFER_DESC cb_desc{};
        cb_desc.ByteWidth      = sizeof(DownsampleRootConstants);
        cb_desc.Usage          = D3D11_USAGE_DEFAULT;
        cb_desc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cb_desc.CPUAccessFlags = 0;
        if (FAILED(m_device->CreateBuffer(&cb_desc, nullptr, &m_cb0))) {
            LogError("[VIPLE-GAME-MV] CreateBuffer(DownsampleCB, 96B) failed");
            return false;
        }
        return true;
    }

    bool CreateTempTexture2DSrvLocked(
        ID3D11Resource* res,
        DXGI_FORMAT raw_fmt,
        ComPtr<ID3D11ShaderResourceView>& out_srv) {
        if (res == nullptr || !m_device) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format                    = GetSrvFormatForResource(raw_fmt);
        srv_desc.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MostDetailedMip = 0;
        srv_desc.Texture2D.MipLevels       = 1;
        return SUCCEEDED(m_device->CreateShaderResourceView(res, &srv_desc, &out_srv)) && (out_srv != nullptr);
    }

    bool UsingPluginReadback() const {
        return kBackgroundReadback &&
               m_use_plugin_readback.load(std::memory_order_acquire) &&
               !m_plugin_context_faulted.load(std::memory_order_acquire);
    }

    template <typename T>
    static void DetachCom(ComPtr<T>& p) {
        p.Detach();
    }

    // 背景執行緒拿過的外掛 device 參照，加一次參照丟進佇列，最後一次 Release 留給算圖執行緒。
    template <typename T>
    void HandBackComPtr(ComPtr<T>& p) {
        if (!p) {
            return;
        }
        // 行程結束或外掛 context 已故障：只拆指標，不 Release（Release 會進驅動）。
        if (m_abandon_d3d.load(std::memory_order_acquire) ||
            m_plugin_context_faulted.load(std::memory_order_acquire)) {
            p.Detach();
            return;
        }
        IUnknown* extra = nullptr;
        if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&extra))) && extra != nullptr) {
            ComPtr<IUnknown> held;
            held.Attach(extra);
            std::lock_guard<std::mutex> lock(m_deferred_mutex);
            // 拿鎖後再看一次。行程結束若已經把佇列拆光，就不能再推進去，
            // 否則成員解構子會在 process exit 對它 Release。
            if (m_abandon_d3d.load(std::memory_order_acquire) ||
                m_plugin_context_faulted.load(std::memory_order_acquire)) {
                held.Detach();
                p.Detach();
                return;
            }
            m_deferred_unknowns.push_back(std::move(held));
            p.Reset();
            return;
        }
        // QI 失敗就不要在背景執行緒 Release。
        p.Detach();
    }

    void DrainDeferredComReleasesOnRenderThread() {
        if (m_abandon_d3d.load(std::memory_order_acquire)) {
            return;
        }
        std::vector<ComPtr<IUnknown>> local;
        {
            std::lock_guard<std::mutex> lock(m_deferred_mutex);
            local.swap(m_deferred_unknowns);
        }
        local.clear();
    }

    void NotePluginContextFaultFromWorker() {
        if (!m_plugin_context_faulted.exchange(true, std::memory_order_acq_rel)) {
            m_use_plugin_readback.store(false, std::memory_order_release);
            m_plugin_epoch.fetch_add(1, std::memory_order_acq_rel);
            LogError("[VIPLE-GAME-MV] 外掛 device context 讀回發生例外，停用背景讀回，改走算圖執行緒 DO_NOT_WAIT。不釋放已故障的 device。");
        }
    }

    static bool CreateGameStaging(
        ID3D11Device* dev,
        uint32_t w,
        uint32_t h,
        DXGI_FORMAT fmt,
        ComPtr<ID3D11Texture2D>& out) {
        out.Reset();
        if (dev == nullptr || w == 0 || h == 0) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width            = w;
        desc.Height           = h;
        desc.MipLevels        = 1;
        desc.ArraySize        = 1;
        desc.Format           = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage            = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(dev->CreateTexture2D(&desc, nullptr, &out)) && static_cast<bool>(out);
    }

    bool EnsureEventQueryLocked(ComPtr<ID3D11Query>& query) {
        if (query) {
            return true;
        }
        if (!m_device) {
            return false;
        }
        D3D11_QUERY_DESC qdesc{};
        qdesc.Query = D3D11_QUERY_EVENT;
        return SUCCEEDED(m_device->CreateQuery(&qdesc, &query)) && static_cast<bool>(query);
    }

    // 呼叫端若和背景讀回並行，必須已持有 m_plugin_ctx_mutex。Setup 階段背景還不會碰外掛 device，可以不持鎖。
    bool TryCreateSharedPairLocked(uint32_t w, uint32_t h, DXGI_FORMAT fmt, SharedTexHandoff& out, bool with_staging) {
        out.Reset();
        if (!m_device || !m_plugin_device || !m_plugin_device1 || w == 0 || h == 0) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width            = w;
        desc.Height           = h;
        desc.MipLevels        = 1;
        desc.ArraySize        = 1;
        desc.Format           = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage            = D3D11_USAGE_DEFAULT;
        desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags        = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &out.game_tex)) || !out.game_tex) {
            out.Reset();
            return false;
        }
        ComPtr<IDXGIResource1> res1;
        if (FAILED(out.game_tex.As(&res1)) || !res1) {
            out.Reset();
            return false;
        }
        HANDLE nt = nullptr;
        const DWORD access = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE;
        if (FAILED(res1->CreateSharedHandle(nullptr, access, nullptr, &nt)) || nt == nullptr) {
            out.Reset();
            return false;
        }
        const HRESULT opened = m_plugin_device1->OpenSharedResource1(nt, IID_PPV_ARGS(&out.plugin_tex));
        CloseHandle(nt);
        if (FAILED(opened) || !out.plugin_tex) {
            out.Reset();
            return false;
        }
        if (with_staging) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width            = w;
            sd.Height           = h;
            sd.MipLevels        = 1;
            sd.ArraySize        = 1;
            sd.Format           = fmt;
            sd.SampleDesc.Count = 1;
            sd.Usage            = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
            if (FAILED(m_plugin_device->CreateTexture2D(&sd, nullptr, &out.plugin_staging)) || !out.plugin_staging) {
                out.Reset();
                return false;
            }
        }
        out.w      = w;
        out.h      = h;
        out.format = fmt;
        return true;
    }

    bool CreateSharedFencePairLocked(ComPtr<ID3D11Fence>& game_fence, ComPtr<ID3D11Fence>& plugin_fence) {
        game_fence.Reset();
        plugin_fence.Reset();
        if (!m_device5 || !m_plugin_device5) {
            return false;
        }
        if (FAILED(m_device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&game_fence))) || !game_fence) {
            game_fence.Reset();
            return false;
        }
        HANDLE nt = nullptr;
        const DWORD access = DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE;
        if (FAILED(game_fence->CreateSharedHandle(nullptr, access, nullptr, &nt)) || nt == nullptr) {
            game_fence.Reset();
            return false;
        }
        const HRESULT opened = m_plugin_device5->OpenSharedFence(nt, IID_PPV_ARGS(&plugin_fence));
        CloseHandle(nt);
        if (FAILED(opened) || !plugin_fence) {
            game_fence.Reset();
            plugin_fence.Reset();
            return false;
        }
        return true;
    }

    void ResetPluginObjectsAssumeLocked() {
        m_plugin_epoch.fetch_add(1, std::memory_order_acq_rel);
        const bool faulted = m_plugin_context_faulted.load(std::memory_order_acquire);
        auto drop_plugin = [faulted](auto& com) {
            if (faulted) {
                com.Detach();
            } else {
                com.Reset();
            }
        };
        for (auto& slot : m_ipc_staging_slots) {
            drop_plugin(slot.mv8.plugin_staging);
            drop_plugin(slot.mv8.plugin_tex);
            slot.mv8.game_tex.Reset();
            slot.mv8.w = 0;
            slot.mv8.h = 0;
            slot.mv8.format = DXGI_FORMAT_UNKNOWN;
            slot.pending_fence_value = 0;
            {
                std::lock_guard<std::mutex> slock(m_slot_state_mutex);
                slot.life.fetch_add(1, std::memory_order_acq_rel);
                slot.in_use.store(false, std::memory_order_release);
            }
        }
        for (auto& slot : m_dump_staging_slots) {
            drop_plugin(slot.mv8.plugin_staging);
            drop_plugin(slot.mv8.plugin_tex);
            slot.mv8.game_tex.Reset();
            slot.mv8.w = 0;
            slot.mv8.h = 0;
            slot.mv8.format = DXGI_FORMAT_UNKNOWN;
            drop_plugin(slot.color8.plugin_staging);
            drop_plugin(slot.color8.plugin_tex);
            slot.color8.game_tex.Reset();
            slot.color8.w = 0;
            slot.color8.h = 0;
            slot.color8.format = DXGI_FORMAT_UNKNOWN;
            drop_plugin(slot.raw_mv4.plugin_staging);
            drop_plugin(slot.raw_mv4.plugin_tex);
            slot.raw_mv4.game_tex.Reset();
            slot.raw_mv4.w = 0;
            slot.raw_mv4.h = 0;
            slot.raw_mv4.format = DXGI_FORMAT_UNKNOWN;
            slot.pending_fence_value = 0;
            {
                std::lock_guard<std::mutex> rawlock(m_dump_raw_mutex);
                slot.raw_fallback_bytes.clear();
                slot.raw_fallback_state.store(kRawFbIdle, std::memory_order_release);
            }
            {
                std::lock_guard<std::mutex> slock(m_slot_state_mutex);
                slot.life.fetch_add(1, std::memory_order_acq_rel);
                slot.in_use.store(false, std::memory_order_release);
            }
        }
        drop_plugin(m_plugin_ipc_fence);
        drop_plugin(m_plugin_dump_fence);
        m_game_ipc_fence.Reset();
        m_game_dump_fence.Reset();
        drop_plugin(m_plugin_device5);
        drop_plugin(m_plugin_device1);
        drop_plugin(m_plugin_ctx);
        drop_plugin(m_plugin_device);
        m_dump_fence_shared = false;
    }

    void ReleasePluginDeviceLocked() {
        if (m_abandon_d3d.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
        ResetPluginObjectsAssumeLocked();
    }

    bool SetupPluginReadbackLocked() {
        ComPtr<IDXGIDevice> dxgi_dev;
        if (FAILED(m_device.As(&dxgi_dev)) || !dxgi_dev) {
            LogWarn("[VIPLE-GAME-MV] 遊戲 device 無法取得 IDXGIDevice，無法建立外掛 device");
            return false;
        }
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) {
            LogWarn("[VIPLE-GAME-MV] IDXGIDevice::GetAdapter 失敗，無法建立外掛 device");
            return false;
        }
        if (!m_device5 || !m_ctx4) {
            LogWarn("[VIPLE-GAME-MV] 遊戲 device 沒有 ID3D11Device5 或 ID3D11DeviceContext4");
            return false;
        }

        static const D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        const HRESULT created = D3D11CreateDevice(
            adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            0,
            kLevels,
            2,
            D3D11_SDK_VERSION,
            m_plugin_device.ReleaseAndGetAddressOf(),
            &got,
            m_plugin_ctx.ReleaseAndGetAddressOf());
        if (FAILED(created) || !m_plugin_device || !m_plugin_ctx) {
            LogWarn("[VIPLE-GAME-MV] 外掛 D3D11CreateDevice 失敗 hr=0x%08lX",
                    static_cast<unsigned long>(created));
            ReleasePluginDeviceLocked();
            return false;
        }
        m_plugin_device.As(&m_plugin_device1);
        m_plugin_device.As(&m_plugin_device5);
        if (!m_plugin_device1 || !m_plugin_device5) {
            LogWarn("[VIPLE-GAME-MV] 外掛 device 沒有 ID3D11Device1 或 ID3D11Device5");
            ReleasePluginDeviceLocked();
            return false;
        }
        if (!CreateSharedFencePairLocked(m_game_ipc_fence, m_plugin_ipc_fence)) {
            LogWarn("[VIPLE-GAME-MV] IPC 共享 fence 建立失敗");
            ReleasePluginDeviceLocked();
            return false;
        }
        m_dump_fence_shared = CreateSharedFencePairLocked(m_game_dump_fence, m_plugin_dump_fence);
        if (!m_dump_fence_shared) {
            LogWarn("[VIPLE-GAME-MV] 傾印用共享 fence 建立失敗，傾印改走算圖執行緒 DO_NOT_WAIT；IPC 仍用外掛 device");
            m_game_dump_fence.Reset();
            m_plugin_dump_fence.Reset();
        }

        SharedTexHandoff probe;
        if (!TryCreateSharedPairLocked(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, probe, true)) {
            LogWarn("[VIPLE-GAME-MV] R16G16B16A16_FLOAT 共享貼圖探測失敗");
            ReleasePluginDeviceLocked();
            return false;
        }
        probe.Reset();

        DXGI_ADAPTER_DESC ad{};
        adapter->GetDesc(&ad);
        char name_utf8[256]{};
        WideNullTermToUtf8Buf(ad.Description, name_utf8, sizeof(name_utf8));
        LogInfo(
            "[VIPLE-GAME-MV] 讀回路徑：外掛自己的 D3D11 device（共享 NT handle + fence，無 keyed mutex，不呼叫 SetMultithreadProtected）。"
            " adapter=%s luid=%08lx:%08lx feature_level=0x%x dump_fence=%d。"
            " IPC 只讀回 mv8 (RGBA16F)；color8 與 raw_mv4 只在傾印。背景執行緒不碰遊戲 device context。",
            name_utf8,
            static_cast<unsigned long>(ad.AdapterLuid.HighPart),
            static_cast<unsigned long>(ad.AdapterLuid.LowPart),
            static_cast<unsigned>(got),
            m_dump_fence_shared ? 1 : 0);
        return true;
    }

    bool CreateSrvViaPrivateCopyLocked(
        ID3D11DeviceContext* ctx,
        ID3D11Resource* src,
        const D3D11_TEXTURE2D_DESC& desc,
        HazardCopyTex& cache,
        ComPtr<ID3D11ShaderResourceView>& out_srv) {
        if (ctx == nullptr || src == nullptr || !m_device || desc.Width == 0 || desc.Height == 0 ||
            desc.SampleDesc.Count > 1) {
            return false;
        }
        if (!cache.tex || cache.w != desc.Width || cache.h != desc.Height || cache.fmt != desc.Format) {
            cache.tex.Reset();
            D3D11_TEXTURE2D_DESC d{};
            d.Width            = desc.Width;
            d.Height           = desc.Height;
            d.MipLevels        = 1;
            d.ArraySize        = 1;
            d.Format           = desc.Format;
            d.SampleDesc.Count = 1;
            d.Usage            = D3D11_USAGE_DEFAULT;
            d.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(m_device->CreateTexture2D(&d, nullptr, &cache.tex)) || !cache.tex) {
                cache.tex.Reset();
                if (!m_logged_rtv_copy_fail) {
                    m_logged_rtv_copy_fail = true;
                    LogWarn("[VIPLE-GAME-MV] 輸入貼圖仍綁在 RTV，但私有複本建立失敗 (fmt=%u %ux%u)，改直接建 SRV",
                            static_cast<unsigned>(desc.Format),
                            desc.Width,
                            desc.Height);
                }
                return false;
            }
            cache.w   = desc.Width;
            cache.h   = desc.Height;
            cache.fmt = desc.Format;
            if (!m_logged_rtv_copy) {
                m_logged_rtv_copy = true;
                LogInfo("[VIPLE-GAME-MV] 輸入貼圖仍綁在 RTV：複製到私有貼圖再取樣，不改 OM RTV/UAV (fmt=%u %ux%u)",
                        static_cast<unsigned>(desc.Format),
                        desc.Width,
                        desc.Height);
            }
        }
        ctx->CopySubresourceRegion(cache.tex.Get(), 0, 0, 0, 0, src, 0, nullptr);
        return CreateTempTexture2DSrvLocked(cache.tex.Get(), desc.Format, out_srv);
    }

    // 傳回 1=成功、0=失敗、-1=外掛 context 已故障。只碰外掛自己的 context。
    int ReadPluginSharedToTight(
        ID3D11Texture2D* src,
        ID3D11Texture2D* staging,
        uint64_t epoch,
        uint32_t height,
        uint32_t row_bytes,
        std::vector<uint8_t>& out) {
        if (m_abandon_d3d.load(std::memory_order_acquire) ||
            m_plugin_context_faulted.load(std::memory_order_acquire) ||
            height == 0 || row_bytes == 0) {
            return 0;
        }
        out.resize(static_cast<size_t>(row_bytes) * static_cast<size_t>(height));
        std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
        if (m_abandon_d3d.load(std::memory_order_acquire) ||
            m_plugin_context_faulted.load(std::memory_order_acquire) ||
            epoch != m_plugin_epoch.load(std::memory_order_acquire) ||
            !m_plugin_ctx) {
            return 0;
        }
        const int rc = SehCopyMapReadUnmap(m_plugin_ctx.Get(), staging, src, out.data(), height, row_bytes);
        if (rc < 0) {
            NotePluginContextFaultFromWorker();
        }
        return rc;
    }

    // in_use 與 life 必須同一把鎖。否則算圖執行緒重建槽之後，背景執行緒還可能把新的一筆清掉。
    template <typename Slot>
    void MarkSlotBusy(Slot& slot, uint32_t& out_life) {
        std::lock_guard<std::mutex> lock(m_slot_state_mutex);
        slot.in_use.store(true, std::memory_order_release);
        out_life = slot.life.load(std::memory_order_acquire);
    }

    template <typename Slot>
    void MarkSlotIdleIfLife(Slot& slot, uint32_t life) {
        std::lock_guard<std::mutex> lock(m_slot_state_mutex);
        if (slot.life.load(std::memory_order_acquire) == life) {
            slot.in_use.store(false, std::memory_order_release);
        }
    }

    void FinishIpcSlot(const IpcPublishTask& task) {
        // 備援路徑已在算圖執行緒收割時清過 in_use，這裡再清會把下一筆弄掉。
        if (task.pre_mapped_on_render_thread || task.rb_slot_index >= VRMV_SLOTS) {
            return;
        }
        MarkSlotIdleIfLife(m_ipc_staging_slots[task.rb_slot_index], task.slot_life);
    }

    void FinishDumpSlot(const FrameDumpMetadata& task) {
        if (task.pre_mapped_on_render_thread || task.readback_slot >= kReadbackSlots) {
            return;
        }
        MarkSlotIdleIfLife(m_dump_staging_slots[task.readback_slot], task.slot_life);
    }

    void ReleaseIpcTaskPluginRefs(IpcPublishTask& task) {
        HandBackComPtr(task.plugin_fence);
        HandBackComPtr(task.plugin_src);
        HandBackComPtr(task.plugin_staging);
        FinishIpcSlot(task);
    }

    void ReleaseDumpTaskPluginRefs(FrameDumpMetadata& task) {
        HandBackComPtr(task.plugin_fence);
        HandBackComPtr(task.plugin_mv8);
        HandBackComPtr(task.plugin_mv8_staging);
        HandBackComPtr(task.plugin_color8);
        HandBackComPtr(task.plugin_color8_staging);
        HandBackComPtr(task.plugin_raw);
        HandBackComPtr(task.plugin_raw_staging);
        FinishDumpSlot(task);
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
    }

    void DetachQueuedPluginRefsNoRelease() {
        {
            std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
            for (auto& t : m_ipc_publish_queue) {
                DetachCom(t.plugin_fence);
                DetachCom(t.plugin_src);
                DetachCom(t.plugin_staging);
            }
            m_ipc_publish_queue.clear();
        }
        m_pending_query_ipc_tasks.clear();
        {
            std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
            for (auto& t : m_dump_queue) {
                DetachCom(t.plugin_fence);
                DetachCom(t.plugin_mv8);
                DetachCom(t.plugin_mv8_staging);
                DetachCom(t.plugin_color8);
                DetachCom(t.plugin_color8_staging);
                DetachCom(t.plugin_raw);
                DetachCom(t.plugin_raw_staging);
            }
            m_dump_queue.clear();
        }
        m_pending_query_dump_tasks.clear();
        {
            std::lock_guard<std::mutex> lock(m_deferred_mutex);
            for (auto& p : m_deferred_unknowns) {
                p.Detach();
            }
            m_deferred_unknowns.clear();
        }
    }

    void AbandonAllD3DNoRelease() {
        // 等到進行中的外掛 context Copy/Map 離開這把鎖再拆指標。不等待 fence、不 join、不 Release。
        // 遊戲的 immediate context 不在這條路上，所以不會卡到 ACC 那個 multithread protection 鎖。
        std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
        DetachQueuedPluginRefsNoRelease();
        auto leak = [](auto& com) { com.Detach(); };
        for (auto& slot : m_ipc_staging_slots) {
            leak(slot.mv8.plugin_staging);
            leak(slot.mv8.plugin_tex);
            leak(slot.mv8.game_tex);
            leak(slot.fallback_staging);
            leak(slot.event_query);
        }
        for (auto& slot : m_dump_staging_slots) {
            leak(slot.mv8.plugin_staging);
            leak(slot.mv8.plugin_tex);
            leak(slot.mv8.game_tex);
            leak(slot.color8.plugin_staging);
            leak(slot.color8.plugin_tex);
            leak(slot.color8.game_tex);
            leak(slot.raw_mv4.plugin_staging);
            leak(slot.raw_mv4.plugin_tex);
            leak(slot.raw_mv4.game_tex);
            leak(slot.fallback_mv8);
            leak(slot.fallback_color8);
            leak(slot.fallback_raw);
            leak(slot.event_query);
            leak(slot.raw_query);
        }
        leak(m_plugin_ipc_fence);
        leak(m_plugin_dump_fence);
        leak(m_game_ipc_fence);
        leak(m_game_dump_fence);
        leak(m_plugin_device5);
        leak(m_plugin_device1);
        leak(m_plugin_ctx);
        leak(m_plugin_device);
        leak(m_cs_mv8);
        leak(m_cs_raw_mv4);
        leak(m_cb0);
        leak(m_dummy_srv);
        leak(m_dummy_tex);
        leak(m_out_mv8_uav);
        leak(m_out_mv8_tex);
        leak(m_out_color8_uav);
        leak(m_out_color8_tex);
        leak(m_out_raw_mv4_uav);
        leak(m_out_raw_mv4_tex);
        leak(m_mv_rtv_copy.tex);
        leak(m_depth_rtv_copy.tex);
        leak(m_color_rtv_copy.tex);
        leak(m_stats_mv8_staging);
        leak(m_stats_query);
        leak(m_ctx4);
        leak(m_device5);
        leak(m_imm_ctx);
        leak(m_device);
    }

    void ReleaseD3D11ResourcesLocked() {
        if (m_abandon_d3d.load(std::memory_order_acquire)) {
            AbandonAllD3DNoRelease();
            return;
        }

        // 外掛 context 已故障時，交回佇列裡的物件也不能 Release。
        const bool faulted = m_plugin_context_faulted.load(std::memory_order_acquire);
        if (faulted) {
            std::lock_guard<std::mutex> lock(m_deferred_mutex);
            for (auto& p : m_deferred_unknowns) {
                p.Detach();
            }
            m_deferred_unknowns.clear();
        } else {
            DrainDeferredComReleasesOnRenderThread();
        }

        {
            // 不要呼叫 ReleasePluginDeviceLocked：它會再鎖一次 m_plugin_ctx_mutex（非遞迴）。
            std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
            ResetPluginObjectsAssumeLocked();
        }

        m_cs_mv8.Reset();
        m_cs_raw_mv4.Reset();
        m_cb0.Reset();
        m_dummy_srv.Reset();
        m_dummy_tex.Reset();
        m_out_mv8_uav.Reset();
        m_out_mv8_tex.Reset();
        m_out_color8_uav.Reset();
        m_out_color8_tex.Reset();
        m_out_raw_mv4_uav.Reset();
        m_out_raw_mv4_tex.Reset();
        m_mv_rtv_copy.tex.Reset();
        m_mv_rtv_copy.w   = 0;
        m_mv_rtv_copy.h   = 0;
        m_mv_rtv_copy.fmt = DXGI_FORMAT_UNKNOWN;
        m_depth_rtv_copy.tex.Reset();
        m_depth_rtv_copy.w   = 0;
        m_depth_rtv_copy.h   = 0;
        m_depth_rtv_copy.fmt = DXGI_FORMAT_UNKNOWN;
        m_color_rtv_copy.tex.Reset();
        m_color_rtv_copy.w   = 0;
        m_color_rtv_copy.h   = 0;
        m_color_rtv_copy.fmt = DXGI_FORMAT_UNKNOWN;
        m_stats_mv8_staging.Reset();
        m_stats_query.Reset();
        m_stats_mv8_w        = 0;
        m_stats_mv8_h        = 0;
        m_stats_copy_pending = false;

        for (auto& slot : m_dump_staging_slots) {
            slot.fallback_mv8.Reset();
            slot.fallback_color8.Reset();
            slot.fallback_raw.Reset();
            slot.event_query.Reset();
            slot.raw_query.Reset();
            slot.alloc_sbs_w     = 0;
            slot.alloc_sbs_h     = 0;
            slot.alloc_raw_sbs_w = 0;
            slot.alloc_raw_sbs_h = 0;
        }
        for (auto& slot : m_ipc_staging_slots) {
            slot.fallback_staging.Reset();
            slot.event_query.Reset();
            slot.alloc_sbs_w = 0;
            slot.alloc_sbs_h = 0;
        }

        bool dropped_dump_batch = false;
        if (faulted) {
            {
                std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
                for (const auto& t : m_dump_queue) {
                    if (t.is_last_in_batch) {
                        dropped_dump_batch = true;
                    }
                }
            }
            for (const auto& t : m_pending_query_dump_tasks) {
                if (t.is_last_in_batch) {
                    dropped_dump_batch = true;
                }
            }
            DetachQueuedPluginRefsNoRelease();
        } else {
            m_pending_query_ipc_tasks.clear();
            {
                std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
                m_ipc_publish_queue.clear();
            }
            for (const auto& t : m_pending_query_dump_tasks) {
                if (t.is_last_in_batch) {
                    dropped_dump_batch = true;
                }
            }
            m_pending_query_dump_tasks.clear();
            {
                std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
                for (const auto& t : m_dump_queue) {
                    if (t.is_last_in_batch) {
                        dropped_dump_batch = true;
                    }
                }
                m_dump_queue.clear();
            }
        }
        if (dropped_dump_batch) {
            std::error_code ec;
            fs::remove(m_plugin_dir / L"viple_mv_dump.txt", ec);
            m_dump_batch_in_flight.store(false, std::memory_order_release);
            LogWarn("[VIPLE-GAME-MV] device 重建，丟棄尚未寫出的傾印批次");
        }

        m_use_plugin_readback.store(false, std::memory_order_release);
        m_readback_path_decided = false;
        m_dump_shared_disabled  = false;
        m_raw_shareable         = -1;
        m_ipc_fence_counter     = 0;
        m_fence_counter         = 0;

        m_group_eye_ready[0] = false;
        m_group_eye_ready[1] = false;
        m_group_eye_meta[0]  = EyeEvalMetadata{};
        m_group_eye_meta[1]  = EyeEvalMetadata{};
        m_ctx4.Reset();
        m_device5.Reset();
        m_imm_ctx.Reset();
        m_device.Reset();
        m_eye_grid_w    = 0;
        m_eye_grid_h    = 0;
        m_raw_mv4_eye_w = 0;
        m_raw_mv4_eye_h = 0;
    }

    // ========================================================================
    // 讀回環（4 槽）
    //   1. 外掛 device：算圖執行緒只做 CopyResource(共享槽) -> Signal(共享 fence) -> Flush()。
    //      背景執行緒等自己的 fence（IPC 上限 50 ms），再在自己的 context 上 Copy + Map。
    //      不碰遊戲的 device／immediate context，也不呼叫 SetMultithreadProtected。
    //   2. 備援：下一次 EvaluateFeature 用 QUERY_EVENT + Map(DO_NOT_WAIT)，晚一個遊戲幀。
    // IPC 只讀 mv8。color8 與 raw_mv4 只在傾印。raw 不能共享時只有那一層走備援。
    // ========================================================================
    bool EnsureSharedHandoffLocked(SharedTexHandoff& handoff, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        if (handoff.game_tex && handoff.plugin_tex && handoff.plugin_staging &&
            handoff.w == w && handoff.h == h && handoff.format == fmt) {
            return true;
        }
        std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
        if (m_abandon_d3d.load(std::memory_order_acquire) ||
            m_plugin_context_faulted.load(std::memory_order_acquire) ||
            !m_plugin_device1) {
            return false;
        }
        handoff.Reset();
        return TryCreateSharedPairLocked(w, h, fmt, handoff, true);
    }

    bool EnsureGameFallbackStaging(
        ComPtr<ID3D11Texture2D>& tex,
        uint32_t& alloc_w,
        uint32_t& alloc_h,
        uint32_t w,
        uint32_t h,
        DXGI_FORMAT fmt) {
        if (tex && alloc_w == w && alloc_h == h) {
            return true;
        }
        tex.Reset();
        if (!CreateGameStaging(m_device.Get(), w, h, fmt, tex)) {
            alloc_w = 0;
            alloc_h = 0;
            return false;
        }
        alloc_w = w;
        alloc_h = h;
        return true;
    }

    bool EnsureIpcStagingSlotLocked(uint32_t slot_idx, uint32_t sbs_w, uint32_t sbs_h) {
        if (slot_idx >= VRMV_SLOTS || !m_device || sbs_w == 0 || sbs_h == 0) {
            return false;
        }
        D3D11IpcStagingSlot& slot = m_ipc_staging_slots[slot_idx];
        if (UsingPluginReadback()) {
            if (EnsureSharedHandoffLocked(slot.mv8, sbs_w, sbs_h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                slot.fallback_staging.Reset();
                slot.alloc_sbs_w = sbs_w;
                slot.alloc_sbs_h = sbs_h;
                return true;
            }
            LogWarn("[VIPLE-GAME-MV] IPC mv8 共享槽建立失敗 (slot=%u, %ux%u)，改走算圖執行緒 DO_NOT_WAIT",
                    slot_idx, sbs_w, sbs_h);
            m_use_plugin_readback.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
                slot.mv8.Reset();
            }
        }
        if (!EnsureGameFallbackStaging(
                slot.fallback_staging, slot.alloc_sbs_w, slot.alloc_sbs_h,
                sbs_w, sbs_h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            LogError("[VIPLE-GAME-MV-IPC] Failed to create D3D11 IPC fallback staging (%ux%u, slot=%u)",
                     sbs_w, sbs_h, slot_idx);
            return false;
        }
        return EnsureEventQueryLocked(slot.event_query);
    }

    bool EnsureDumpRawFallbackLocked(D3D11DumpStagingSlot& slot, uint32_t raw_sbs_w, uint32_t raw_sbs_h) {
        if (!EnsureGameFallbackStaging(
                slot.fallback_raw, slot.alloc_raw_sbs_w, slot.alloc_raw_sbs_h,
                raw_sbs_w, raw_sbs_h, DXGI_FORMAT_R32G32_FLOAT)) {
            return false;
        }
        return EnsureEventQueryLocked(slot.raw_query);
    }

    bool EnsureDumpStagingSlotLocked(
        uint32_t slot_idx,
        uint32_t sbs_w,
        uint32_t sbs_h,
        bool want_raw_mv4,
        uint32_t raw_sbs_w,
        uint32_t raw_sbs_h) {
        if (slot_idx >= kReadbackSlots || !m_device || sbs_w == 0 || sbs_h == 0) {
            return false;
        }
        D3D11DumpStagingSlot& slot = m_dump_staging_slots[slot_idx];
        const bool plugin_dump = UsingPluginReadback() && m_dump_fence_shared && !m_dump_shared_disabled;
        if (plugin_dump) {
            const bool mv_ok = EnsureSharedHandoffLocked(
                slot.mv8, sbs_w, sbs_h, DXGI_FORMAT_R16G16B16A16_FLOAT);
            const bool col_ok = mv_ok && EnsureSharedHandoffLocked(
                slot.color8, sbs_w, sbs_h, DXGI_FORMAT_R8G8B8A8_UNORM);
            if (!mv_ok || !col_ok) {
                m_dump_shared_disabled = true;
                LogWarn("[VIPLE-GAME-MV] 傾印共享槽建立失敗，傾印改走算圖執行緒 DO_NOT_WAIT。IPC 的 mv8 仍用外掛 device。");
                std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
                slot.mv8.Reset();
                slot.color8.Reset();
            } else {
                slot.alloc_sbs_w = sbs_w;
                slot.alloc_sbs_h = sbs_h;
                slot.fallback_mv8.Reset();
                slot.fallback_color8.Reset();
                slot.event_query.Reset();
                if (!(want_raw_mv4 && raw_sbs_w > 0 && raw_sbs_h > 0)) {
                    return true;
                }
                if (m_raw_shareable != 0 &&
                    EnsureSharedHandoffLocked(slot.raw_mv4, raw_sbs_w, raw_sbs_h, DXGI_FORMAT_R32G32_FLOAT)) {
                    m_raw_shareable       = 1;
                    slot.alloc_raw_sbs_w  = raw_sbs_w;
                    slot.alloc_raw_sbs_h  = raw_sbs_h;
                    slot.fallback_raw.Reset();
                    slot.raw_query.Reset();
                    return true;
                }
                m_raw_shareable = 0;
                if (!m_logged_raw_unshared) {
                    m_logged_raw_unshared = true;
                    LogWarn("[VIPLE-GAME-MV] raw_mv4 (R32G32_FLOAT) 不能共享，傾印這一層改走算圖執行緒 DO_NOT_WAIT。mv8 與 color8 仍用外掛 device。");
                }
                {
                    std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
                    slot.raw_mv4.Reset();
                }
                return EnsureDumpRawFallbackLocked(slot, raw_sbs_w, raw_sbs_h);
            }
        }

        if (!EnsureGameFallbackStaging(
                slot.fallback_mv8, slot.alloc_sbs_w, slot.alloc_sbs_h,
                sbs_w, sbs_h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            return false;
        }
        bool color_ok = static_cast<bool>(slot.fallback_color8);
        if (color_ok) {
            D3D11_TEXTURE2D_DESC have{};
            slot.fallback_color8->GetDesc(&have);
            color_ok = have.Width == sbs_w && have.Height == sbs_h &&
                       have.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        if (!color_ok) {
            slot.fallback_color8.Reset();
            if (!CreateGameStaging(m_device.Get(), sbs_w, sbs_h, DXGI_FORMAT_R8G8B8A8_UNORM, slot.fallback_color8)) {
                return false;
            }
        }
        if (want_raw_mv4 && raw_sbs_w > 0 && raw_sbs_h > 0) {
            if (!EnsureDumpRawFallbackLocked(slot, raw_sbs_w, raw_sbs_h)) {
                return false;
            }
        }
        return EnsureEventQueryLocked(slot.event_query);
    }

    void IpcSkipLog(uint32_t code, const char* what) {
        if (code < kIpcSkipCodes && m_ipc_skip_logged[code] < 3u) {
            m_ipc_skip_logged[code]++;
            LogWarn("[VIPLE-GAME-MV-IPC] skip code=%u (%s) game_frame=%llu", code, what,
                    static_cast<unsigned long long>(m_game_frame_index));
        }
    }

    // 尚未連上 server、也沒開 dump 時，用遊戲 device 上專用的 staging 抽一筆 depth 統計。
    // 不借用 IPC 槽，也不 Map 共享貼圖。只在這條算圖執行緒上 DO_NOT_WAIT，晚一個統計窗。
    void SampleDepthStatsOnlyToStagingLocked(ID3D11DeviceContext* dev_ctx) {
        if (!dev_ctx || !m_device || !m_out_mv8_tex || m_eye_grid_w == 0 || m_eye_grid_h == 0) {
            return;
        }
        const uint32_t sbs_w = m_eye_grid_w * 2u;
        const uint32_t sbs_h = m_eye_grid_h;
        if (sbs_w == 0 || sbs_h == 0) {
            return;
        }
        if (!m_stats_mv8_staging || m_stats_mv8_w != sbs_w || m_stats_mv8_h != sbs_h) {
            if (!CreateGameStaging(m_device.Get(), sbs_w, sbs_h, DXGI_FORMAT_R16G16B16A16_FLOAT, m_stats_mv8_staging)) {
                return;
            }
            m_stats_mv8_w = sbs_w;
            m_stats_mv8_h = sbs_h;
            m_stats_query.Reset();
            m_stats_copy_pending = false;
        }
        if (m_stats_copy_pending && m_stats_query) {
            BOOL done = FALSE;
            const HRESULT hr = dev_ctx->GetData(
                m_stats_query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_OK && done) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(dev_ctx->Map(
                        m_stats_mv8_staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) &&
                    mapped.pData != nullptr) {
                    DepthGridStats sbs_ds{};
                    DepthGridStats eye_ds[2]{};
                    ComputeMv8DepthStats(
                        static_cast<const uint8_t*>(mapped.pData),
                        mapped.RowPitch,
                        sbs_w,
                        sbs_h,
                        m_eye_grid_w,
                        sbs_ds,
                        eye_ds);
                    dev_ctx->Unmap(m_stats_mv8_staging.Get(), 0);
                    if (sbs_ds.valid_cells > 0) {
                        std::lock_guard<std::mutex> dlock(m_depth_stats_mutex);
                        m_latest_sbs_depth_stats = sbs_ds;
                    }
                    m_stats_copy_pending = false;
                }
            }
        }
        if (!m_stats_copy_pending) {
            if (!EnsureEventQueryLocked(m_stats_query)) {
                return;
            }
            dev_ctx->CopyResource(m_stats_mv8_staging.Get(), m_out_mv8_tex.Get());
            dev_ctx->End(m_stats_query.Get());
            dev_ctx->Flush();
            m_stats_copy_pending = true;
        }
    }

    void RecordAndSubmitStereoIpcLocked(ID3D11DeviceContext* dev_ctx) {
        if (!dev_ctx || !m_device || !m_out_mv8_tex || m_eye_grid_w == 0 || m_eye_grid_h == 0) {
            IpcSkipLog(0, "no device or mv8 tex");
            return;
        }
        const uint32_t sbs_w = m_eye_grid_w * 2u;
        const uint32_t sbs_h = m_eye_grid_h;
        if (sbs_w == 0 || sbs_w > VRMV_MAX_GRID_W || sbs_h == 0 || sbs_h > VRMV_MAX_GRID_H) {
            IpcSkipLog(2, "grid over VRMV_MAX");
            return;
        }

        const bool plugin_gate = UsingPluginReadback() && m_game_ipc_fence && m_ctx4;
        const uint64_t completed_fv = plugin_gate ? m_game_ipc_fence->GetCompletedValue() : UINT64_MAX;
        uint32_t chosen = UINT32_MAX;
        for (uint32_t i = 0; i < VRMV_SLOTS; ++i) {
            const uint32_t candidate = (m_ipc_rb_cursor + i) % VRMV_SLOTS;
            if (!m_ipc_staging_slots[candidate].in_use.load(std::memory_order_acquire) &&
                completed_fv >= m_ipc_staging_slots[candidate].pending_fence_value) {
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

        if (!EnsureIpcStagingSlotLocked(chosen, sbs_w, sbs_h)) {
            IpcSkipLog(4, "staging alloc");
            return;
        }

        D3D11IpcStagingSlot& slot = m_ipc_staging_slots[chosen];
        const bool plugin_now = UsingPluginReadback() && m_ctx4 && m_game_ipc_fence &&
                                slot.mv8.game_tex && slot.mv8.plugin_tex && slot.mv8.plugin_staging;
        if (!plugin_now && !slot.fallback_staging) {
            IpcSkipLog(4, "no staging");
            return;
        }

        IpcPublishTask task{};
        MarkSlotBusy(slot, task.slot_life);
        task.game_frame_index = m_game_frame_index;
        task.rb_slot_index    = chosen;
        task.sbs_grid_w       = sbs_w;
        task.sbs_grid_h       = sbs_h;
        task.eye_grid_w       = m_eye_grid_w;
        task.eye_grid_h       = m_eye_grid_h;
        task.eyes[0]          = m_group_eye_meta[0];
        task.eyes[1]          = m_group_eye_meta[1];

        if (plugin_now) {
            dev_ctx->CopyResource(slot.mv8.game_tex.Get(), m_out_mv8_tex.Get());
            const uint64_t fv = ++m_ipc_fence_counter;
            if (FAILED(m_ctx4->Signal(m_game_ipc_fence.Get(), fv))) {
                MarkSlotIdleIfLife(slot, task.slot_life);
                IpcSkipLog(5, "ctx4->Signal failed");
                return;
            }
            slot.pending_fence_value = fv;
            dev_ctx->Flush();
            task.fence_value      = fv;
            task.game_present_qpc = QueryQpcNow();
            {
                std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
                task.plugin_fence   = m_plugin_ipc_fence;
                task.plugin_src     = slot.mv8.plugin_tex;
                task.plugin_staging = slot.mv8.plugin_staging;
                task.plugin_epoch   = m_plugin_epoch.load(std::memory_order_acquire);
            }
            if (!task.plugin_fence || !task.plugin_src || !task.plugin_staging) {
                MarkSlotIdleIfLife(slot, task.slot_life);
                IpcSkipLog(5, "plugin view missing");
                return;
            }
            {
                std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
                m_ipc_publish_queue.push_back(std::move(task));
            }
            m_ipc_publish_cv.notify_one();
            return;
        }

        dev_ctx->CopyResource(slot.fallback_staging.Get(), m_out_mv8_tex.Get());
        if (slot.event_query) {
            dev_ctx->End(slot.event_query.Get());
        }
        dev_ctx->Flush();
        task.fence_value      = 0;
        task.game_present_qpc = QueryQpcNow();
        slot.pending_fence_value = 0;
        m_pending_query_ipc_tasks.push_back(std::move(task));
    }

    // 備援：算圖執行緒上非阻塞收割。Map 的是遊戲 device 的 staging，不是共享貼圖。
    void DrainCompletedQueryStagingOnRenderThreadLocked(ID3D11DeviceContext* dev_ctx) {
        if (dev_ctx == nullptr) {
            return;
        }
        while (!m_pending_query_ipc_tasks.empty()) {
            IpcPublishTask& front = m_pending_query_ipc_tasks.front();
            if (front.rb_slot_index >= VRMV_SLOTS) {
                ReleaseIpcTaskPluginRefs(front);
                m_pending_query_ipc_tasks.pop_front();
                continue;
            }
            D3D11IpcStagingSlot& slot = m_ipc_staging_slots[front.rb_slot_index];
            if (!slot.event_query || !slot.fallback_staging) {
                MarkSlotIdleIfLife(slot, front.slot_life);
                m_pending_query_ipc_tasks.pop_front();
                continue;
            }
            BOOL done = FALSE;
            const HRESULT hr = dev_ctx->GetData(
                slot.event_query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_OK || !done) {
                break;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(dev_ctx->Map(
                    slot.fallback_staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) ||
                mapped.pData == nullptr) {
                break;
            }
            const uint32_t tight_row = front.sbs_grid_w * VRMV_CELL_BYTES;
            const bool copied = CopyMappedRowsToTight(mapped, front.sbs_grid_h, tight_row, front.tight_payload);
            dev_ctx->Unmap(slot.fallback_staging.Get(), 0);
            if (!copied) {
                MarkSlotIdleIfLife(slot, front.slot_life);
                m_pending_query_ipc_tasks.pop_front();
                continue;
            }
            front.pre_polled_gpu_done_qpc     = QueryQpcNow();
            front.pre_mapped_on_render_thread = true;
            MarkSlotIdleIfLife(slot, front.slot_life);

            IpcPublishTask ready_task = std::move(front);
            m_pending_query_ipc_tasks.pop_front();
            {
                std::lock_guard<std::mutex> qlock(m_ipc_queue_mutex);
                m_ipc_publish_queue.push_back(std::move(ready_task));
            }
            m_ipc_publish_cv.notify_one();
        }
    }

    // ========================================================================
    // M-MV0 磁碟傾印（viple_mv_dump.txt，輸出格式與 check_mv8.py 完全相容）
    // ========================================================================
    void CheckDumpTriggerFileLocked() {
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

        m_dump_remaining_frames   = requested_frames;
        m_dump_raw_mv4            = want_raw;
        m_dump_seq_counter        = 0;
        m_dump_skipped_incomplete = 0;

        m_group_eye_ready[0] = false;
        m_group_eye_ready[1] = false;
        m_group_eye_meta[0]  = EyeEvalMetadata{};
        m_group_eye_meta[1]  = EyeEvalMetadata{};

        m_dump_batch_in_flight.store(true, std::memory_order_release);

        LogInfo("[VIPLE-GAME-MV] Detected viple_mv_dump.txt: scheduling %u complete stereo game frames (raw_mv4=%s) to %s",
                requested_frames,
                want_raw ? "true" : "false",
                dump_dir.u8string().c_str());
    }

    bool BeginRawFallbackCopyLocked(D3D11DumpStagingSlot& slot, ID3D11DeviceContext* dev_ctx) {
        if (!dev_ctx || !slot.fallback_raw || !slot.raw_query || !m_out_raw_mv4_tex) {
            return false;
        }
        {
            std::lock_guard<std::mutex> rawlock(m_dump_raw_mutex);
            const uint32_t st = slot.raw_fallback_state.load(std::memory_order_acquire);
            if (st == kRawFbPending) {
                return false;
            }
            slot.raw_fallback_bytes.clear();
            slot.raw_fallback_state.store(kRawFbPending, std::memory_order_release);
        }
        dev_ctx->CopyResource(slot.fallback_raw.Get(), m_out_raw_mv4_tex.Get());
        dev_ctx->End(slot.raw_query.Get());
        return true;
    }

    void FailRawFallbackIfPending(D3D11DumpStagingSlot& slot) {
        std::lock_guard<std::mutex> rawlock(m_dump_raw_mutex);
        if (slot.raw_fallback_state.load(std::memory_order_acquire) == kRawFbPending) {
            slot.raw_fallback_bytes.clear();
            slot.raw_fallback_state.store(kRawFbFailed, std::memory_order_release);
        }
    }

    void RecordAndSubmitStereoDumpLocked(ID3D11DeviceContext* dev_ctx) {
        if (!dev_ctx || !m_out_mv8_tex || !m_out_color8_tex || m_eye_grid_w == 0 || m_eye_grid_h == 0 ||
            m_dump_remaining_frames == 0) {
            return;
        }

        const bool copy_raw_mv4 =
            (m_dump_raw_mv4 && m_out_raw_mv4_tex && m_raw_mv4_eye_w > 0 && m_raw_mv4_eye_h > 0);
        const bool gate_fence = UsingPluginReadback() && m_dump_fence_shared && !m_dump_shared_disabled &&
                                m_game_dump_fence;
        const uint64_t completed_fv = gate_fence ? m_game_dump_fence->GetCompletedValue() : UINT64_MAX;

        uint32_t chosen = UINT32_MAX;
        for (uint32_t i = 0; i < kReadbackSlots; ++i) {
            const uint32_t candidate = (m_readback_cursor + i) % kReadbackSlots;
            if (!m_dump_staging_slots[candidate].in_use.load(std::memory_order_acquire) &&
                completed_fv >= m_dump_staging_slots[candidate].pending_fence_value) {
                chosen = candidate;
                m_readback_cursor = (candidate + 1u) % kReadbackSlots;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            LogWarn("[VIPLE-GAME-MV] All D3D11 dump staging slots busy, skipping dump copy for this game frame");
            return;
        }

        const uint32_t sbs_w     = m_eye_grid_w * 2u;
        const uint32_t sbs_h     = m_eye_grid_h;
        const uint32_t raw_sbs_w = copy_raw_mv4 ? (m_raw_mv4_eye_w * 2u) : 0u;
        const uint32_t raw_sbs_h = copy_raw_mv4 ? m_raw_mv4_eye_h : 0u;
        if (!EnsureDumpStagingSlotLocked(chosen, sbs_w, sbs_h, copy_raw_mv4, raw_sbs_w, raw_sbs_h)) {
            return;
        }

        D3D11DumpStagingSlot& slot = m_dump_staging_slots[chosen];
        const bool shared = UsingPluginReadback() && m_dump_fence_shared && !m_dump_shared_disabled &&
                            m_ctx4 && m_game_dump_fence && m_plugin_dump_fence &&
                            slot.mv8.game_tex && slot.mv8.plugin_tex && slot.mv8.plugin_staging &&
                            slot.color8.game_tex && slot.color8.plugin_tex && slot.color8.plugin_staging;

        FrameDumpMetadata task{};
        MarkSlotBusy(slot, task.slot_life);
        task.game_frame_index        = m_game_frame_index;
        task.present_frame_index     = m_present_count;
        task.dump_seq_index          = m_dump_seq_counter;
        task.dump_skipped_incomplete = m_dump_skipped_incomplete;
        task.eye_grid_w              = m_eye_grid_w;
        task.eye_grid_h              = m_eye_grid_h;
        task.sbs_grid_w              = sbs_w;
        task.sbs_grid_h              = sbs_h;
        task.dump_raw_mv4            = copy_raw_mv4;
        task.raw_mv4_eye_w           = copy_raw_mv4 ? m_raw_mv4_eye_w : 0u;
        task.raw_mv4_eye_h           = copy_raw_mv4 ? m_raw_mv4_eye_h : 0u;
        task.raw_mv4_sbs_w           = raw_sbs_w;
        task.raw_mv4_sbs_h           = raw_sbs_h;
        task.readback_slot           = chosen;
        task.eyes[0]                 = m_group_eye_meta[0];
        task.eyes[1]                 = m_group_eye_meta[1];
        task.hmd_pose_valid          = false;

        if (shared) {
            dev_ctx->CopyResource(slot.mv8.game_tex.Get(), m_out_mv8_tex.Get());
            dev_ctx->CopyResource(slot.color8.game_tex.Get(), m_out_color8_tex.Get());
            const bool raw_shared = copy_raw_mv4 && m_raw_shareable == 1 &&
                                    slot.raw_mv4.game_tex && slot.raw_mv4.plugin_tex && slot.raw_mv4.plugin_staging;
            if (raw_shared) {
                dev_ctx->CopyResource(slot.raw_mv4.game_tex.Get(), m_out_raw_mv4_tex.Get());
            } else if (copy_raw_mv4) {
                task.raw_uses_fallback = BeginRawFallbackCopyLocked(slot, dev_ctx);
            }
            const uint64_t fv = ++m_fence_counter;
            if (FAILED(m_ctx4->Signal(m_game_dump_fence.Get(), fv))) {
                if (task.raw_uses_fallback) {
                    FailRawFallbackIfPending(slot);
                }
                MarkSlotIdleIfLife(slot, task.slot_life);
                LogWarn("[VIPLE-GAME-MV] 傾印共享 fence Signal 失敗，這一幀不傾印");
                return;
            }
            slot.pending_fence_value = fv;
            dev_ctx->Flush();
            task.fence_value = fv;
            {
                std::lock_guard<std::mutex> plock(m_plugin_ctx_mutex);
                task.plugin_fence         = m_plugin_dump_fence;
                task.plugin_mv8           = slot.mv8.plugin_tex;
                task.plugin_mv8_staging   = slot.mv8.plugin_staging;
                task.plugin_color8        = slot.color8.plugin_tex;
                task.plugin_color8_staging = slot.color8.plugin_staging;
                if (raw_shared) {
                    task.plugin_raw         = slot.raw_mv4.plugin_tex;
                    task.plugin_raw_staging = slot.raw_mv4.plugin_staging;
                }
                task.plugin_epoch = m_plugin_epoch.load(std::memory_order_acquire);
            }
            if (!task.plugin_fence || !task.plugin_mv8 || !task.plugin_mv8_staging ||
                !task.plugin_color8 || !task.plugin_color8_staging) {
                if (task.raw_uses_fallback) {
                    FailRawFallbackIfPending(slot);
                }
                MarkSlotIdleIfLife(slot, task.slot_life);
                LogWarn("[VIPLE-GAME-MV] 傾印共享視圖遺失，這一幀不傾印");
                return;
            }
        } else {
            if (!slot.fallback_mv8 || !slot.fallback_color8 || !slot.event_query) {
                MarkSlotIdleIfLife(slot, task.slot_life);
                LogWarn("[VIPLE-GAME-MV] 傾印備援 staging 不存在，這一幀不傾印");
                return;
            }
            dev_ctx->CopyResource(slot.fallback_mv8.Get(), m_out_mv8_tex.Get());
            dev_ctx->CopyResource(slot.fallback_color8.Get(), m_out_color8_tex.Get());
            if (copy_raw_mv4 && slot.fallback_raw) {
                dev_ctx->CopyResource(slot.fallback_raw.Get(), m_out_raw_mv4_tex.Get());
            }
            dev_ctx->End(slot.event_query.Get());
            dev_ctx->Flush();
            task.fence_value = 0;
            slot.pending_fence_value = 0;
            m_dump_seq_counter++;
            m_dump_remaining_frames--;
            task.is_last_in_batch = (m_dump_remaining_frames == 0);
            m_pending_query_dump_tasks.push_back(std::move(task));
            return;
        }

        m_dump_seq_counter++;
        m_dump_remaining_frames--;
        task.is_last_in_batch = (m_dump_remaining_frames == 0);
        {
            std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
            m_dump_queue.push_back(std::move(task));
        }
        m_dump_cv.notify_one();
    }

    void QueueDumpTaskFromRenderThread(FrameDumpMetadata& front, D3D11DumpStagingSlot& slot) {
        front.pre_mapped_on_render_thread = true;
        MarkSlotIdleIfLife(slot, front.slot_life);
        FrameDumpMetadata ready = std::move(front);
        m_pending_query_dump_tasks.pop_front();
        {
            std::lock_guard<std::mutex> qlock(m_dump_queue_mutex);
            m_dump_queue.push_back(std::move(ready));
        }
        m_dump_cv.notify_one();
    }

    void DrainCompletedQueryDumpOnRenderThreadLocked(ID3D11DeviceContext* dev_ctx) {
        if (dev_ctx == nullptr) {
            return;
        }
        while (!m_pending_query_dump_tasks.empty()) {
            FrameDumpMetadata& front = m_pending_query_dump_tasks.front();
            if (front.readback_slot >= kReadbackSlots) {
                // 索引壞掉也不能把最後一幀的觸發檔留著。
                ReleaseDumpTaskPluginRefs(front);
                m_pending_query_dump_tasks.pop_front();
                continue;
            }
            D3D11DumpStagingSlot& slot = m_dump_staging_slots[front.readback_slot];
            if (!slot.event_query || !slot.fallback_mv8 || !slot.fallback_color8) {
                front.tight_mv8_bytes.clear();
                front.tight_color8_bytes.clear();
                front.tight_raw_mv4_bytes.clear();
                QueueDumpTaskFromRenderThread(front, slot);
                continue;
            }
            BOOL done = FALSE;
            const HRESULT hr = dev_ctx->GetData(
                slot.event_query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_OK || !done) {
                break;
            }
            const bool want_raw = front.dump_raw_mv4 && slot.fallback_raw && front.raw_mv4_sbs_w > 0 &&
                                  front.raw_mv4_sbs_h > 0;
            D3D11_MAPPED_SUBRESOURCE mapped_mv{};
            D3D11_MAPPED_SUBRESOURCE mapped_col{};
            D3D11_MAPPED_SUBRESOURCE mapped_raw{};
            bool mv_mapped = false;
            bool col_mapped = false;
            bool raw_mapped = false;
            if (FAILED(dev_ctx->Map(
                    slot.fallback_mv8.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped_mv)) ||
                mapped_mv.pData == nullptr) {
                break;
            }
            mv_mapped = true;
            if (FAILED(dev_ctx->Map(
                    slot.fallback_color8.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped_col)) ||
                mapped_col.pData == nullptr) {
                dev_ctx->Unmap(slot.fallback_mv8.Get(), 0);
                break;
            }
            col_mapped = true;
            if (want_raw) {
                if (FAILED(dev_ctx->Map(
                        slot.fallback_raw.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped_raw)) ||
                    mapped_raw.pData == nullptr) {
                    dev_ctx->Unmap(slot.fallback_mv8.Get(), 0);
                    dev_ctx->Unmap(slot.fallback_color8.Get(), 0);
                    break;
                }
                raw_mapped = true;
            }
            CopyMappedRowsToTight(mapped_mv, front.sbs_grid_h, front.sbs_grid_w * 8u, front.tight_mv8_bytes);
            CopyMappedRowsToTight(mapped_col, front.sbs_grid_h, front.sbs_grid_w * 4u, front.tight_color8_bytes);
            if (raw_mapped) {
                CopyMappedRowsToTight(
                    mapped_raw, front.raw_mv4_sbs_h, front.raw_mv4_sbs_w * 8u, front.tight_raw_mv4_bytes);
            }
            if (mv_mapped) {
                dev_ctx->Unmap(slot.fallback_mv8.Get(), 0);
            }
            if (col_mapped) {
                dev_ctx->Unmap(slot.fallback_color8.Get(), 0);
            }
            if (raw_mapped) {
                dev_ctx->Unmap(slot.fallback_raw.Get(), 0);
            }
            QueueDumpTaskFromRenderThread(front, slot);
        }
    }

    void DrainRawDumpFallbackOnRenderThreadLocked(ID3D11DeviceContext* dev_ctx) {
        if (dev_ctx == nullptr || m_abandon_d3d.load(std::memory_order_acquire)) {
            return;
        }
        for (auto& slot : m_dump_staging_slots) {
            if (slot.raw_fallback_state.load(std::memory_order_acquire) != kRawFbPending) {
                continue;
            }
            if (!slot.raw_query || !slot.fallback_raw || slot.alloc_raw_sbs_w == 0 || slot.alloc_raw_sbs_h == 0) {
                FailRawFallbackIfPending(slot);
                continue;
            }
            BOOL done = FALSE;
            const HRESULT hr = dev_ctx->GetData(
                slot.raw_query.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_OK || !done) {
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(dev_ctx->Map(
                    slot.fallback_raw.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) ||
                mapped.pData == nullptr) {
                continue;
            }
            std::vector<uint8_t> bytes;
            const bool ok = CopyMappedRowsToTight(mapped, slot.alloc_raw_sbs_h, slot.alloc_raw_sbs_w * 8u, bytes);
            dev_ctx->Unmap(slot.fallback_raw.Get(), 0);
            std::lock_guard<std::mutex> rawlock(m_dump_raw_mutex);
            if (slot.raw_fallback_state.load(std::memory_order_acquire) != kRawFbPending) {
                if (slot.raw_fallback_state.load(std::memory_order_acquire) == kRawFbFailed) {
                    slot.raw_fallback_state.store(kRawFbIdle, std::memory_order_release);
                }
                continue;
            }
            if (!ok) {
                slot.raw_fallback_bytes.clear();
                slot.raw_fallback_state.store(kRawFbFailed, std::memory_order_release);
            } else {
                slot.raw_fallback_bytes = std::move(bytes);
                slot.raw_fallback_state.store(kRawFbReady, std::memory_order_release);
            }
        }
    }

    void StartDumpWorker() {
        if (m_worker_running.exchange(true)) {
            return;
        }
        m_fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_dump_worker = std::thread([this]() { DumpWorkerLoop(); });
    }

    // ========================================================================
    // M-MV1 統計、連線與 Publish 背景執行緒（複製自 plugin_main.cpp 並改為 D3D11 Staging Map）
    // ========================================================================
    void LogIpc600GameFrameStatsLocked(uint32_t window_game_frames) {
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
        const bool     connected   = m_ipc_connected.load(std::memory_order_relaxed);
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

    void StartIpcWorkers() {
        if (m_ipc_running.exchange(true)) {
            return;
        }
        {
            std::lock_guard<std::mutex> slock(m_ipc_stats_mutex);
            m_win_gpu_to_publish_us.reserve(1024);
            m_win_present_to_publish_us.reserve(1024);
        }
        m_ipc_stop_event     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_ipc_fence_event    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_ipc_publish_thread = std::thread([this]() { IpcPublishWorkerLoop(); });
        m_ipc_conn_thread    = std::thread([this]() { IpcConnWorkerLoop(); });
    }

    std::shared_ptr<IpcMappedSession> GetActiveIpcSession() {
        std::lock_guard<std::mutex> slock(m_ipc_session_mutex);
        return m_ipc_session;
    }

    void SetActiveIpcSession(std::shared_ptr<IpcMappedSession> sess) {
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

    void IpcConnWorkerLoop() {
        DWORD own_session = 0;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &own_session)) {
            const DWORD err = GetLastError();
            LogError("[VIPLE-GAME-MV-IPC] ProcessIdToSessionId failed (err=%lu)", static_cast<unsigned long>(err));
            return;
        }

        const std::wstring pipe_name = std::wstring(VRMV_PIPE_NAME_PREFIX) + std::to_wstring(own_session);
        LogInfo("[VIPLE-GAME-MV-IPC] IPC client worker started (pipe=%ls, session=%lu, pid=%lu)",
                pipe_name.c_str(),
                static_cast<unsigned long>(own_session),
                static_cast<unsigned long>(m_self_pid));

        uint32_t consecutive_failures = 0;
        uint32_t retry_delay_ms       = 0;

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
                        pipe_name.c_str(),
                        static_cast<unsigned long>(err),
                        retry_delay_ms);
                continue;
            }

            DWORD pipe_mode = PIPE_READMODE_MESSAGE;
            if (!SetNamedPipeHandleState(pipe, &pipe_mode, nullptr, nullptr)) {
                const DWORD err = GetLastError();
                CloseHandle(pipe);
                consecutive_failures++;
                retry_delay_ms = CalcIpcBackoffMs(consecutive_failures);
                LogWarn("[VIPLE-GAME-MV-IPC] SetNamedPipeHandleState(PIPE_READMODE_MESSAGE) failed err=%lu, retry in %u ms",
                        static_cast<unsigned long>(err),
                        retry_delay_ms);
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
                        id_why,
                        static_cast<unsigned long>(server_pid),
                        static_cast<unsigned long>(id_err),
                        retry_delay_ms);
                continue;
            }

            uint32_t special_backoff_ms = 0;
            bool handshake_succeeded    = false;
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

    void RunOneIpcSession(
        HANDLE pipe,
        ULONG verified_server_pid,
        bool& out_handshake_succeeded,
        uint32_t& out_special_backoff_ms) {
        out_handshake_succeeded = false;
        out_special_backoff_ms  = 0;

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

        uint32_t seq_out     = 0;
        uint32_t last_seq_in = 0;

        vrmv_hello_t hello{};
        hello.hdr.magic             = VRMV_MAGIC_PIPE;
        hello.hdr.type              = VRMV_MSG_HELLO;
        hello.hdr.flags             = 0;
        hello.hdr.size              = static_cast<uint32_t>(sizeof(vrmv_hello_t));
        hello.hdr.seq               = 0;
        hello.abi_version           = VRMV_ABI_VERSION_MIN;
        hello.plugin_pid            = m_self_pid;
        hello.plugin_version_packed = (0u << 24) | (1u << 16) | 2u; // 0.1.2 (Native D3D11)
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
            const DWORD err = GetLastError();
            LogWarn("[VIPLE-GAME-MV-IPC] GetOverlappedResult(WELCOME/REJECT) failed (err=%lu)",
                    static_cast<unsigned long>(err));
            cleanup_events();
            return;
        }

        vrmv_msg_hdr_t hdr{};
        const char* hdr_why = "ok";
        if (!CheckVrmvMsgHeader(rbuf, bytes_read, hdr, hdr_why)) {
            LogWarn("[VIPLE-GAME-MV-IPC] Invalid message header from server: reason=%s (bytes=%lu)",
                    hdr_why,
                    static_cast<unsigned long>(bytes_read));
            cleanup_events();
            return;
        }
        if (hdr.seq <= last_seq_in) {
            LogWarn("[VIPLE-GAME-MV-IPC] Invalid message seq from server (seq=%u, last=%u)",
                    hdr.seq,
                    last_seq_in);
            cleanup_events();
            return;
        }
        last_seq_in = hdr.seq;

        if (hdr.type == VRMV_MSG_REJECT) {
            if (bytes_read < sizeof(vrmv_reject_t)) {
                cleanup_events();
                return;
            }
            vrmv_reject_t rj{};
            std::memcpy(&rj, rbuf, sizeof(rj));
            if (rj.reason == VRMV_REJ_DISABLED) {
                out_special_backoff_ms = kIpcBackoffLongMs;
            }
            else if (rj.reason == VRMV_REJ_IDENTITY) {
                // 原生 VR 遊戲的外掛比 SteamVR 認定場景程式早就緒，第一次握手幾乎一定是「scene pid 還是 0」
                // （11-28 ACC 實測）。照 UEVR 版等 30 秒會讓開場將近一分鐘沒有向量 → 3 秒後重試。
                out_special_backoff_ms = 3000u;
            }
            const uint32_t next_ms = (out_special_backoff_ms > 0) ? out_special_backoff_ms : kIpcBackoffInitMs;
            LogWarn("[VIPLE-GAME-MV-IPC] Connection rejected by server: reason=%s (%u), retry in %u ms",
                    VrmvRejectReasonName(rj.reason),
                    rj.reason,
                    next_ms);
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
        if (welcome_abi != VRMV_ABI_VERSION_MIN || bytes_read != sizeof(vrmv_welcome_t)) {
            LogWarn("[VIPLE-GAME-MV-IPC] WELCOME ABI or size mismatch (abi=%u, bytes=%lu)",
                    welcome_abi,
                    static_cast<unsigned long>(bytes_read));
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
            LogWarn("[VIPLE-GAME-MV-IPC] VirtualQuery region size check failed");
            cleanup_events();
            return;
        }

        vrmv_server_block_t srv_blk{};
        VRMV_COMPILER_BARRIER();
        std::memcpy(&srv_blk, &sess->shm->server, sizeof(srv_blk));
        VRMV_COMPILER_BARRIER();

        if (srv_blk.magic != VRMV_MAGIC_SHM ||
            srv_blk.abi_version != VRMV_ABI_VERSION_MIN ||
            srv_blk.section_size < VRMV_SECTION_SIZE ||
            srv_blk.section_size != wl.section_size ||
            srv_blk.generation != wl.generation ||
            srv_blk.qpc_frequency != wl.qpc_frequency) {
            LogWarn("[VIPLE-GAME-MV-IPC] SHM server block validation failed");
            cleanup_events();
            return;
        }

        out_handshake_succeeded = true;
        SetActiveIpcSession(sess);
        LogInfo("[VIPLE-GAME-MV-IPC] Connected to server and mapped SHM (server_pid=%u, gen=%llu, section_size=%llu)",
                wl.server_pid,
                static_cast<unsigned long long>(wl.generation),
                static_cast<unsigned long long>(wl.section_size));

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
                        static_cast<unsigned long long>(wl.generation),
                        bye.reason);
                disconnect_reason = "server-bye";
                break;
            } else {
                disconnect_reason = "unexpected-msg";
                break;
            }
        }

        sess->active.store(false, std::memory_order_release);
        SetActiveIpcSession(nullptr);
        LogInfo("[VIPLE-GAME-MV-IPC] Session ended (gen=%llu, reason=%s), unmapping SHM and returning to reconnect",
                static_cast<unsigned long long>(wl.generation),
                disconnect_reason);
        cleanup_events();
    }

    void WriteIpcWriterHeartbeatOnPublishThread(IpcMappedSession& sess, int64_t now_qpc) {
        if (!sess.shm || !sess.active.load(std::memory_order_acquire)) {
            return;
        }
        vrmv_writer_block_t& wb      = sess.shm->writer;
        wb.frames_published          = m_ipc_frames_published.load(std::memory_order_relaxed);
        wb.frames_dropped_gpu_late   = m_ipc_frames_dropped_gpu_late.load(std::memory_order_relaxed);
        wb.frames_dropped_incomplete = m_ipc_frames_dropped_incomplete.load(std::memory_order_relaxed);
        wb.writer_pid                = m_self_pid;
        wb.reserved0                 = 0;
        wb.reserved1                 = 0;
        vrmv_store_release_u64(&wb.writer_heartbeat_qpc, static_cast<uint64_t>(now_qpc));
        sess.next_heartbeat_qpc = now_qpc + MsToQpc(m_qpc_freq, kIpcHeartbeatIntervalMs);
    }

    void RefreshDelayInjectionOnPublishThread(int64_t now_qpc) {
        if (m_next_delay_check_qpc != 0 && now_qpc < m_next_delay_check_qpc) {
            return;
        }
        m_next_delay_check_qpc = now_qpc + MsToQpc(m_qpc_freq, kIpcDelayReloadMs);

        uint32_t new_delay_ms = 0;
        const fs::path delay_path = m_plugin_dir / L"viple_mv_delay.txt";
        std::error_code ec;
        if (!m_plugin_dir.empty() && fs::exists(delay_path, ec)) {
            std::ifstream ifs(delay_path);
            long long val = 0;
            if ((ifs >> val) && val > 0) {
                new_delay_ms = static_cast<uint32_t>(std::clamp<long long>(val, 0ll, 5000ll));
            }
        }

        const uint32_t prev_delay = m_ipc_injected_delay_ms.exchange(new_delay_ms, std::memory_order_relaxed);
        if (prev_delay != new_delay_ms) {
            LogInfo("[VIPLE-GAME-MV-IPC] Delay injection updated: %u ms -> %u ms (file: %s)",
                    prev_delay,
                    new_delay_ms,
                    delay_path.u8string().c_str());
        }
    }

    void IpcPublishWorkerLoop() {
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
                    m_ipc_publish_cv.wait_for(
                        qlock,
                        std::chrono::milliseconds(25),
                        [this]() {
                            return !m_ipc_publish_queue.empty() ||
                                   !m_ipc_running.load(std::memory_order_acquire);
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

    void ProcessIpcPublishTaskOnWorker(IpcPublishTask& task) {
        // 外掛 device 的參照在每條離開路徑交回算圖執行緒。備援路徑已在算圖執行緒清過 in_use。
        auto release_rb_slot = [this, &task]() {
            ReleaseIpcTaskPluginRefs(task);
        };

        if (task.sbs_grid_w == 0 || task.sbs_grid_h == 0) {
            IpcSkipLog(6, "bad task");
            release_rb_slot();
            return;
        }

        int64_t gpu_done_qpc = task.pre_polled_gpu_done_qpc;
        if (!task.pre_mapped_on_render_thread) {
            if (m_abandon_d3d.load(std::memory_order_acquire) ||
                !task.plugin_fence || !task.plugin_src || !task.plugin_staging) {
                IpcSkipLog(6, "bad fence task");
                release_rb_slot();
                return;
            }
            // 等的是外掛 device 上 OpenSharedFence 得到的物件，不是遊戲的 context。等待期間不持有 m_plugin_ctx_mutex。
            // §REVIEW-1204（U037）：上次 50 ms 逾時後補發的訊號不能讓這次提早放棄，見 WaitFenceValueWithin。
            if (!WaitFenceValueWithin(
                    task.plugin_fence.Get(), task.fence_value, m_ipc_fence_event, kIpcFenceWaitTimeoutMs)) {
                m_ipc_frames_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
                m_ipc_window_dropped_gpu_late.fetch_add(1, std::memory_order_relaxed);
                release_rb_slot();
                return;
            }
            gpu_done_qpc = QueryQpcNow();
        }

        std::shared_ptr<IpcMappedSession> sess = GetActiveIpcSession();
        if (!sess || !sess->shm || !sess->active.load(std::memory_order_acquire)) {
            IpcSkipLog(7, "no active session at publish");
            release_rb_slot();
            return;
        }

        // 先公告 pending_gpu_done_qpc 與 pending_mv_frame_id（與 D3D12 版完全相同）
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
        if (payload_bytes == 0 || payload_bytes > VRMV_SLOT_PAYLOAD_BYTES) {
            IpcSkipLog(8, "payload size");
            release_rb_slot();
            return;
        }

        // fence 完成後才在外掛自己的 context 上 CopyResource + Map。來源已由 fence 保證寫完。
        if (!task.pre_mapped_on_render_thread) {
            const int rc = ReadPluginSharedToTight(
                task.plugin_src.Get(),
                task.plugin_staging.Get(),
                task.plugin_epoch,
                task.sbs_grid_h,
                tight_row_bytes,
                task.tight_payload);
            release_rb_slot();
            if (rc != 1 || task.tight_payload.size() < payload_bytes) {
                IpcSkipLog(9, "plugin readback");
                return;
            }
        } else {
            // 備援路徑已在算圖執行緒清過 in_use。再走一次，把萬一留下的外掛參照交回。
            release_rb_slot();
        }

        // 每 60 筆發布抽樣更新一次 1/8 逆深度統計（min/mean/max），供每 600 幀統計 log 印出以校正 depth_ref
        if ((mv_frame_id % 60ull) == 1ull && task.eye_grid_w > 0) {
            DepthGridStats sbs_ds{};
            DepthGridStats eye_ds[2]{};
            ComputeMv8DepthStats(
                task.tight_payload.data(),
                tight_row_bytes,
                task.sbs_grid_w,
                task.sbs_grid_h,
                task.eye_grid_w,
                sbs_ds,
                eye_ds);
            if (sbs_ds.valid_cells > 0) {
                std::lock_guard<std::mutex> dlock(m_depth_stats_mutex);
                m_latest_sbs_depth_stats = sbs_ds;
            }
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

        vrmv_shm_t* shm       = sess->shm;
        vrmv_desc_t* dst_desc = &shm->slot[slot];
        uint8_t* dst_payload  = reinterpret_cast<uint8_t*>(shm) + vrmv_payload_offset(slot);

        vrmv_seq_write_begin(&dst_desc->seq, 2ull * n + 1ull);

        std::memcpy(dst_payload, task.tight_payload.data(), payload_bytes);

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

    // ========================================================================
    // M-MV0 磁碟傾印背景執行緒（與 check_mv8.py 完全相容）
    // ========================================================================
    void DumpWorkerLoop() {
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

    void ProcessDumpTaskOnWorker(FrameDumpMetadata& task) {
        // 離開時交回外掛參照、清 in_use，最後一幀順便刪觸發檔。不要在這裡碰遊戲 device。
        // 用 lambda，不用區域類別：MSVC 會拒絕區域類別呼叫 private 的 ReleaseDumpTaskPluginRefs（C2248）。
        [[maybe_unused]] ScopeExit dump_guard([this, &task]() {
            ReleaseDumpTaskPluginRefs(task);
        });

        const size_t mv8_row_bytes    = static_cast<size_t>(task.sbs_grid_w) * 8u;
        const size_t color8_row_bytes = static_cast<size_t>(task.sbs_grid_w) * 4u;
        const size_t raw_row_bytes    = static_cast<size_t>(task.raw_mv4_sbs_w) * 8u;

        std::vector<uint8_t> tight_mv8;
        std::vector<uint8_t> tight_rgba;
        std::vector<uint8_t> tight_raw_mv4;
        bool mv8_ok    = false;
        bool color8_ok = false;
        bool raw_ok    = false;

        if (m_abandon_d3d.load(std::memory_order_acquire)) {
            return;
        }

        if (task.pre_mapped_on_render_thread) {
            tight_mv8      = std::move(task.tight_mv8_bytes);
            tight_rgba     = std::move(task.tight_color8_bytes);
            tight_raw_mv4  = std::move(task.tight_raw_mv4_bytes);
            mv8_ok         = !tight_mv8.empty();
            color8_ok      = !tight_rgba.empty();
            raw_ok         = !tight_raw_mv4.empty();
        } else {
            // §REVIEW-1204（U037）：與 IPC 相同的等待。
            if (task.plugin_fence && task.fence_value > 0 &&
                !WaitFenceValueWithin(task.plugin_fence.Get(), task.fence_value, m_fence_event, 2000u)) {
                LogWarn("[VIPLE-GAME-MV] 傾印 fence 等待失敗 seq=%u", task.dump_seq_index);
                return;
            }
            if (m_abandon_d3d.load(std::memory_order_acquire)) {
                return;
            }
            if (task.plugin_mv8 && task.plugin_mv8_staging && task.sbs_grid_h > 0 && mv8_row_bytes > 0) {
                mv8_ok = ReadPluginSharedToTight(
                             task.plugin_mv8.Get(),
                             task.plugin_mv8_staging.Get(),
                             task.plugin_epoch,
                             task.sbs_grid_h,
                             static_cast<uint32_t>(mv8_row_bytes),
                             tight_mv8) == 1;
            }
            if (task.plugin_color8 && task.plugin_color8_staging && task.sbs_grid_h > 0 && color8_row_bytes > 0) {
                color8_ok = ReadPluginSharedToTight(
                                task.plugin_color8.Get(),
                                task.plugin_color8_staging.Get(),
                                task.plugin_epoch,
                                task.sbs_grid_h,
                                static_cast<uint32_t>(color8_row_bytes),
                                tight_rgba) == 1;
            }
            if (task.dump_raw_mv4 && !task.raw_uses_fallback && task.plugin_raw && task.plugin_raw_staging &&
                task.raw_mv4_sbs_h > 0 && raw_row_bytes > 0) {
                raw_ok = ReadPluginSharedToTight(
                             task.plugin_raw.Get(),
                             task.plugin_raw_staging.Get(),
                             task.plugin_epoch,
                             task.raw_mv4_sbs_h,
                             static_cast<uint32_t>(raw_row_bytes),
                             tight_raw_mv4) == 1;
            }
            if (task.raw_uses_fallback && task.readback_slot < kReadbackSlots) {
                D3D11DumpStagingSlot& slot = m_dump_staging_slots[task.readback_slot];
                const ULONGLONG start = GetTickCount64();
                for (;;) {
                    if (m_abandon_d3d.load(std::memory_order_acquire)) {
                        break;
                    }
                    const uint32_t st = slot.raw_fallback_state.load(std::memory_order_acquire);
                    if (st != kRawFbPending) {
                        break;
                    }
                    if (GetTickCount64() - start >= 500ull) {
                        break;
                    }
                    Sleep(2);
                }
                std::lock_guard<std::mutex> rawlock(m_dump_raw_mutex);
                const uint32_t st = slot.raw_fallback_state.load(std::memory_order_acquire);
                if (st == kRawFbReady) {
                    tight_raw_mv4 = slot.raw_fallback_bytes;
                    slot.raw_fallback_bytes.clear();
                    slot.raw_fallback_state.store(kRawFbIdle, std::memory_order_release);
                    raw_ok = !tight_raw_mv4.empty();
                } else if (st == kRawFbPending) {
                    slot.raw_fallback_bytes.clear();
                    slot.raw_fallback_state.store(kRawFbFailed, std::memory_order_release);
                    LogWarn("[VIPLE-GAME-MV] raw_mv4 備援讀回逾時，這一幀不寫 raw (seq=%u)", task.dump_seq_index);
                } else if (st == kRawFbFailed) {
                    slot.raw_fallback_state.store(kRawFbIdle, std::memory_order_release);
                    LogWarn("[VIPLE-GAME-MV] raw_mv4 備援讀回失敗，這一幀不寫 raw (seq=%u)", task.dump_seq_index);
                }
            }
        }

        if (!mv8_ok || !color8_ok) {
            LogWarn("[VIPLE-GAME-MV] 傾印讀回失敗 seq=%u (mv8=%d color8=%d)",
                    task.dump_seq_index, mv8_ok ? 1 : 0, color8_ok ? 1 : 0);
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

        {
            std::ofstream ofs(mv_bin_path, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(tight_mv8.data()), static_cast<std::streamsize>(tight_mv8.size()));
        }

        DepthGridStats sbs_depth_stats{};
        DepthGridStats eye_depth_stats[2]{};
        ComputeMv8DepthStats(
            tight_mv8.data(),
            static_cast<uint32_t>(mv8_row_bytes),
            task.sbs_grid_w,
            task.sbs_grid_h,
            task.eye_grid_w,
            sbs_depth_stats,
            eye_depth_stats);
        if (sbs_depth_stats.valid_cells > 0) {
            std::lock_guard<std::mutex> dlock(m_depth_stats_mutex);
            m_latest_sbs_depth_stats = sbs_depth_stats;
        }

        WriteRgba8Png(col_png_path, task.sbs_grid_w, task.sbs_grid_h, tight_rgba.data());

        bool raw_mv4_written = false;
        if (raw_ok && !tight_raw_mv4.empty()) {
            std::ofstream ofs(raw_mv_bin_path, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(tight_raw_mv4.data()), static_cast<std::streamsize>(tight_raw_mv4.size()));
            raw_mv4_written = ofs.good();
        }

        WriteDumpJson(
            mv_json_path,
            task,
            mv_bin_filename,
            col_png_filename,
            raw_mv4_written ? raw_mv_bin_filename : std::string(),
            sbs_depth_stats,
            eye_depth_stats);
    }

    static void WriteMatrix4x4Json(std::ostream& os, const float m[4][4], const char* indent) {
        os << "[\n";
        for (int r = 0; r < 4; ++r) {
            os << indent << "  ["
               << m[r][0] << ", " << m[r][1] << ", " << m[r][2] << ", " << m[r][3]
               << "]" << (r < 3 ? "," : "") << "\n";
        }
        os << indent << "]";
    }

    static void WriteDepthStatsJson(std::ostream& os, const DepthGridStats& ds, const char* indent) {
        os << "{\n";
        os << indent << "  \"min\": " << ds.min_val << ",\n";
        os << indent << "  \"max\": " << ds.max_val << ",\n";
        os << indent << "  \"mean\": " << ds.mean_val << ",\n";
        os << indent << "  \"valid_cells\": " << ds.valid_cells << ",\n";
        os << indent << "  \"nonzero_cells\": " << ds.nonzero_cells << "\n";
        os << indent << "}";
    }

    static std::string FormatPtrHex(uintptr_t ptr) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(ptr));
        return std::string(buf);
    }

    static void WriteDumpJson(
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

private:
    HMODULE           m_self_module{nullptr};
    std::mutex        m_init_mutex;
    std::atomic<bool> m_workers_started{false};
    std::atomic<bool> m_plugin_disabled{false};

    std::mutex m_mutex;
    fs::path   m_plugin_dir;

    std::unordered_map<const NVSDK_NGX_Handle*, TrackedFeatureInfo> m_tracked_features;
    uint64_t     m_feature_create_seq{0};
    unsigned int m_paired_handle_ids[2]{0, 0};

    EyeSubrectMetadata m_last_subrect[2]{};
    bool               m_subrect_logged[2]{false, false};
    bool               m_group_eye_ready[2]{false, false};
    EyeEvalMetadata    m_group_eye_meta[2]{};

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
    float    m_last_depth_ref{0.1f};
    uint32_t m_last_render_w{0};
    uint32_t m_last_render_h{0};

    std::mutex     m_depth_stats_mutex;
    DepthGridStats m_latest_sbs_depth_stats{};

    // D3D11 Compute Pipeline 與輸出貼圖
    ComPtr<ID3D11Device>              m_device;
    ComPtr<ID3D11Device5>             m_device5;
    ComPtr<ID3D11DeviceContext>       m_imm_ctx;
    ComPtr<ID3D11DeviceContext4>      m_ctx4;
    ComPtr<ID3D11ComputeShader>       m_cs_mv8;
    ComPtr<ID3D11ComputeShader>       m_cs_raw_mv4;
    ComPtr<ID3D11Buffer>              m_cb0;
    ComPtr<ID3D11Texture2D>           m_dummy_tex;
    ComPtr<ID3D11ShaderResourceView>  m_dummy_srv;
    ComPtr<ID3D11Texture2D>           m_out_mv8_tex;
    ComPtr<ID3D11UnorderedAccessView> m_out_mv8_uav;
    ComPtr<ID3D11Texture2D>           m_out_color8_tex;
    ComPtr<ID3D11UnorderedAccessView> m_out_color8_uav;
    ComPtr<ID3D11Texture2D>           m_out_raw_mv4_tex;
    ComPtr<ID3D11UnorderedAccessView> m_out_raw_mv4_uav;
    uint32_t                          m_eye_grid_w{0};
    uint32_t                          m_eye_grid_h{0};
    uint32_t                          m_raw_mv4_eye_w{0};
    uint32_t                          m_raw_mv4_eye_h{0};
    bool                              m_default_reverse_z{true};

    // 外掛自己的 D3D11 device。immediate context 只給背景讀回，並用 m_plugin_ctx_mutex 保證同一時間只有一條執行緒。
    // 遊戲 device 永不呼叫 SetMultithreadProtected，背景執行緒也不呼叫遊戲 device 的任何方法。
    ComPtr<ID3D11Device>         m_plugin_device;
    ComPtr<ID3D11Device1>        m_plugin_device1;
    ComPtr<ID3D11Device5>        m_plugin_device5;
    ComPtr<ID3D11DeviceContext>  m_plugin_ctx;
    ComPtr<ID3D11Fence>          m_game_ipc_fence;
    ComPtr<ID3D11Fence>          m_plugin_ipc_fence;
    ComPtr<ID3D11Fence>          m_game_dump_fence;
    ComPtr<ID3D11Fence>          m_plugin_dump_fence;
    bool                         m_dump_fence_shared{false};
    std::atomic<bool>            m_use_plugin_readback{false};
    bool                         m_readback_path_decided{false};
    std::atomic<bool>            m_plugin_context_faulted{false};
    std::atomic<uint64_t>        m_plugin_epoch{1};
    std::atomic<bool>            m_abandon_d3d{false};
    std::mutex                   m_plugin_ctx_mutex;
    std::mutex                   m_deferred_mutex;
    std::vector<ComPtr<IUnknown>> m_deferred_unknowns;
    std::mutex                   m_dump_raw_mutex;
    std::mutex                   m_slot_state_mutex;
    ComPtr<ID3D11Texture2D>      m_stats_mv8_staging;
    ComPtr<ID3D11Query>          m_stats_query;
    uint32_t                     m_stats_mv8_w{0};
    uint32_t                     m_stats_mv8_h{0};
    bool                         m_stats_copy_pending{false};
    HazardCopyTex                m_mv_rtv_copy{};
    HazardCopyTex                m_depth_rtv_copy{};
    HazardCopyTex                m_color_rtv_copy{};
    bool                         m_logged_dsv_unbind{false};
    bool                         m_logged_rtv_copy{false};
    bool                         m_logged_rtv_copy_fail{false};
    bool                         m_logged_raw_unshared{false};
    int                          m_raw_shareable{-1};
    bool                         m_dump_shared_disabled{false};

    // 非同步 Readback 傾印資源與背景執行緒
    uint64_t                                             m_fence_counter{0};
    std::array<D3D11DumpStagingSlot, kReadbackSlots>     m_dump_staging_slots;
    uint32_t                                             m_readback_cursor{0};
    std::deque<FrameDumpMetadata>                        m_pending_query_dump_tasks;

    uint32_t                m_dump_remaining_frames{0};
    bool                    m_dump_raw_mv4{false};
    uint32_t                m_dump_seq_counter{0};
    uint32_t                m_dump_skipped_incomplete{0};
    std::atomic<bool>       m_dump_batch_in_flight{false};

    std::atomic<bool>             m_worker_running{false};
    HANDLE                        m_fence_event{nullptr};
    std::mutex                    m_dump_queue_mutex;
    std::condition_variable       m_dump_cv;
    std::deque<FrameDumpMetadata> m_dump_queue;
    std::thread                   m_dump_worker;

    // M-MV1 跨行程 IPC、Staging 環狀緩衝（VRMV_SLOTS 個）、Publish 執行緒與統計狀態
    int64_t                                         m_qpc_freq{10000000ll};
    uint32_t                                        m_self_pid{0};
    static constexpr uint32_t                       kIpcSkipCodes = 10;
    std::atomic<uint32_t>                           m_ipc_skip_logged[kIpcSkipCodes]{};
    uint64_t                                        m_ipc_fence_counter{0};
    std::array<D3D11IpcStagingSlot, VRMV_SLOTS>     m_ipc_staging_slots;
    uint32_t                                        m_ipc_rb_cursor{0};
    std::deque<IpcPublishTask>                      m_pending_query_ipc_tasks;

    std::atomic<bool>                 m_ipc_running{false};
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

    int64_t               m_next_delay_check_qpc{0};
    std::atomic<uint32_t> m_ipc_injected_delay_ms{0};
    std::atomic<uint64_t> m_ipc_frames_published{0};
    std::atomic<uint64_t> m_ipc_frames_dropped_gpu_late{0};
    std::atomic<uint64_t> m_ipc_frames_dropped_incomplete{0};
    std::atomic<uint32_t> m_ipc_window_published{0};
    std::atomic<uint32_t> m_ipc_window_dropped_gpu_late{0};
    std::atomic<uint32_t> m_ipc_window_dropped_incomplete{0};
    std::atomic<uint32_t> m_ipc_window_dropped_rb_full{0};
    std::mutex            m_ipc_stats_mutex;
    std::vector<double>   m_win_gpu_to_publish_us;
    std::vector<double>   m_win_present_to_publish_us;
};

static VipleNativeD3D11MvPlugin g_native_mv_plugin;
// ============================================================================
// NGX D3D11 C-ABI Hook Detour 與單層 (_nvngx.dll) 掛載管理
// 規範要求：
//   nvngx.dll（外層）會轉呼叫 _nvngx.dll（內層）。
//   只掛一層：優先且唯一鎖定 _nvngx.dll；若 _nvngx.dll 尚未載入而先看到 nvngx.dll，
//   則等待 _nvngx.dll 載入通知時立即掛載，絕不兩層都處理同一次呼叫。
// ============================================================================
namespace {

SRWLOCK           g_hook_lock          = SRWLOCK_INIT;
HMODULE           g_self_module        = nullptr;
HMODULE           g_hooked_ngx_module  = nullptr;
PVOID             g_ldr_cookie         = nullptr;
PFN_LdrUnregisterDllNotification g_pfn_ldr_unregister = nullptr;
std::atomic<bool> g_minhook_ready{false};
std::atomic<bool> g_ngx_hooked{false};

NVSDK_NGX_Result NVSDK_CONV Hook_NVSDK_NGX_D3D11_CreateFeature(
    ID3D11DeviceContext* InDevCtx,
    NVSDK_NGX_Feature    InFeatureID,
    NVSDK_NGX_Parameter* InParameters,
    NVSDK_NGX_Handle**   OutHandle) {
    return g_native_mv_plugin.HandleCreateFeature(InDevCtx, InFeatureID, InParameters, OutHandle);
}

NVSDK_NGX_Result NVSDK_CONV Hook_NVSDK_NGX_D3D11_ReleaseFeature(
    NVSDK_NGX_Handle* InHandle) {
    return g_native_mv_plugin.HandleReleaseFeature(InHandle);
}

NVSDK_NGX_Result NVSDK_CONV Hook_NVSDK_NGX_D3D11_EvaluateFeature(
    ID3D11DeviceContext*           InDevCtx,
    const NVSDK_NGX_Handle*        InFeatureHandle,
    const NVSDK_NGX_Parameter*     InParameters,
    PFN_NVSDK_NGX_ProgressCallback InCallback) {
    return g_native_mv_plugin.HandleEvaluateFeature(InDevCtx, InFeatureHandle, InParameters, InCallback, false);
}

NVSDK_NGX_Result NVSDK_CONV Hook_NVSDK_NGX_D3D11_EvaluateFeature_C(
    ID3D11DeviceContext*           InDevCtx,
    const NVSDK_NGX_Handle*        InFeatureHandle,
    const NVSDK_NGX_Parameter*     InParameters,
    PFN_NVSDK_NGX_ProgressCallback InCallback) {
    return g_native_mv_plugin.HandleEvaluateFeature(InDevCtx, InFeatureHandle, InParameters, InCallback, true);
}

bool InstallOneMinHook(
    HMODULE     hmod,
    const char* export_name,
    LPVOID      detour_fn,
    LPVOID*     out_orig_fn) {
    FARPROC proc = GetProcAddress(hmod, export_name);
    if (proc == nullptr) {
        return false;
    }
    LPVOID target = reinterpret_cast<LPVOID>(proc);
    MH_STATUS st = MH_CreateHook(target, detour_fn, out_orig_fn);
    if (st != MH_OK) {
        LogError("[VIPLE-GAME-MV] MH_CreateHook(%s) failed: %s (%d)",
                 export_name, MH_StatusToString(st), static_cast<int>(st));
        return false;
    }
    st = MH_EnableHook(target);
    if (st != MH_OK) {
        LogError("[VIPLE-GAME-MV] MH_EnableHook(%s) failed: %s (%d)",
                 export_name, MH_StatusToString(st), static_cast<int>(st));
        return false;
    }
    return true;
}

void TryHookUnderscoreNvngx(HMODULE hmod_underscore) {
    if (hmod_underscore == nullptr ||
        !g_minhook_ready.load(std::memory_order_acquire) ||
        g_ngx_hooked.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockExclusive(&g_hook_lock);
    if (g_ngx_hooked.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_hook_lock);
        return;
    }

    wchar_t mod_path_w[MAX_PATH * 2]{};
    GetModuleFileNameW(hmod_underscore, mod_path_w, static_cast<DWORD>(std::size(mod_path_w)));
    char mod_path_utf8[1024]{};
    WideNullTermToUtf8Buf(mod_path_w, mod_path_utf8, sizeof(mod_path_utf8));

    const bool ok_create = InstallOneMinHook(
        hmod_underscore,
        "NVSDK_NGX_D3D11_CreateFeature",
        reinterpret_cast<LPVOID>(&Hook_NVSDK_NGX_D3D11_CreateFeature),
        reinterpret_cast<LPVOID*>(&g_native_mv_plugin.m_orig_create_feature));

    const bool ok_release = InstallOneMinHook(
        hmod_underscore,
        "NVSDK_NGX_D3D11_ReleaseFeature",
        reinterpret_cast<LPVOID>(&Hook_NVSDK_NGX_D3D11_ReleaseFeature),
        reinterpret_cast<LPVOID*>(&g_native_mv_plugin.m_orig_release_feature));

    const bool ok_eval = InstallOneMinHook(
        hmod_underscore,
        "NVSDK_NGX_D3D11_EvaluateFeature",
        reinterpret_cast<LPVOID>(&Hook_NVSDK_NGX_D3D11_EvaluateFeature),
        reinterpret_cast<LPVOID*>(&g_native_mv_plugin.m_orig_evaluate_feature));

    // _C 入口在 ACC 的 _nvngx.dll 實測不存在，作為可選掛載
    const bool ok_eval_c = InstallOneMinHook(
        hmod_underscore,
        "NVSDK_NGX_D3D11_EvaluateFeature_C",
        reinterpret_cast<LPVOID>(&Hook_NVSDK_NGX_D3D11_EvaluateFeature_C),
        reinterpret_cast<LPVOID*>(&g_native_mv_plugin.m_orig_evaluate_feature_c));

    if (ok_create && ok_release && ok_eval) {
        g_hooked_ngx_module = hmod_underscore;
        g_ngx_hooked.store(true, std::memory_order_release);
        LogInfo("[VIPLE-GAME-MV] Hooked _nvngx.dll (single-layer D3D11, base=%p, path=\"%s\"): "
                "Create=%p, Release=%p, Evaluate=%p, Evaluate_C=%s",
                static_cast<const void*>(hmod_underscore),
                mod_path_utf8,
                reinterpret_cast<const void*>(g_native_mv_plugin.m_orig_create_feature),
                reinterpret_cast<const void*>(g_native_mv_plugin.m_orig_release_feature),
                reinterpret_cast<const void*>(g_native_mv_plugin.m_orig_evaluate_feature),
                ok_eval_c ? "hooked" : "not_exported");
    } else {
        LogError("[VIPLE-GAME-MV] Failed to hook required D3D11 exports in _nvngx.dll (create=%d, release=%d, eval=%d)",
                 ok_create ? 1 : 0, ok_release ? 1 : 0, ok_eval ? 1 : 0);
    }

    ReleaseSRWLockExclusive(&g_hook_lock);
}

bool EqualsLiteralIgnoreCase(PCUNICODE_STRING_LDR ustr, const wchar_t* literal) {
    if (ustr == nullptr || ustr->Buffer == nullptr || literal == nullptr) {
        return false;
    }
    const size_t ulen = static_cast<size_t>(ustr->Length) / sizeof(wchar_t);
    const size_t llen = wcslen(literal);
    if (ulen != llen) {
        return false;
    }
    return _wcsnicmp(ustr->Buffer, literal, llen) == 0;
}

VOID NTAPI OnLdrDllNotification(
    ULONG                       NotificationReason,
    PCLDR_DLL_NOTIFICATION_DATA NotificationData,
    PVOID                       /*Context*/) {
    if (NotificationReason != kLdrDllNotificationReasonLoaded || NotificationData == nullptr) {
        return;
    }

    PCUNICODE_STRING_LDR base_name = NotificationData->Loaded.BaseDllName;
    HMODULE              dll_base  = static_cast<HMODULE>(NotificationData->Loaded.DllBase);

    if (EqualsLiteralIgnoreCase(base_name, L"_nvngx.dll")) {
        TryHookUnderscoreNvngx(dll_base);
    } else if (EqualsLiteralIgnoreCase(base_name, L"nvngx.dll")) {
        // 看到外層 nvngx.dll 載入時，不掛載外層，等待內層 _nvngx.dll（若此時 _nvngx.dll 已在行程內則掛 _nvngx.dll）
        if (HMODULE h_inner = GetModuleHandleW(L"_nvngx.dll")) {
            TryHookUnderscoreNvngx(h_inner);
        } else {
            LogInfo("[VIPLE-GAME-MV] Outer nvngx.dll loaded (base=%p); waiting for inner _nvngx.dll to hook single layer",
                    static_cast<const void*>(dll_base));
        }
    }
}

void InitializeNativePluginOnAttach(HMODULE hModule) {
    g_self_module = hModule;
    g_logger.Initialize(hModule);
    g_native_mv_plugin.InitializeOnAttach(hModule);

    LogInfo("[VIPLE-GAME-MV] viple_mv_native (version.dll) loaded in PID=%lu",
            static_cast<unsigned long>(GetCurrentProcessId()));

    MH_STATUS mh_st = MH_Initialize();
    if (mh_st == MH_OK || mh_st == MH_ERROR_ALREADY_INITIALIZED) {
        g_minhook_ready.store(true, std::memory_order_release);
        LogInfo("[VIPLE-GAME-MV] MinHook initialized (%s)", MH_StatusToString(mh_st));
    } else {
        LogError("[VIPLE-GAME-MV] MH_Initialize failed (%s, code=%d)",
                 MH_StatusToString(mh_st), static_cast<int>(mh_st));
        g_logger.FlushEarlyBootMessages();
        return;
    }

    HMODULE h_ntdll = GetModuleHandleW(L"ntdll.dll");
    if (h_ntdll != nullptr) {
        auto pfn_reg = reinterpret_cast<PFN_LdrRegisterDllNotification>(
            GetProcAddress(h_ntdll, "LdrRegisterDllNotification"));
        g_pfn_ldr_unregister = reinterpret_cast<PFN_LdrUnregisterDllNotification>(
            GetProcAddress(h_ntdll, "LdrUnregisterDllNotification"));
        if (pfn_reg != nullptr) {
            NTSTATUS st = pfn_reg(0, &OnLdrDllNotification, nullptr, &g_ldr_cookie);
            LogInfo("[VIPLE-GAME-MV] LdrRegisterDllNotification status=0x%08lX (cookie=%p)",
                    static_cast<unsigned long>(st), g_ldr_cookie);
        }
    }

    // 支援晚載入：若附加當下 _nvngx.dll 已經在行程內，立即掛上
    if (HMODULE h_inner = GetModuleHandleW(L"_nvngx.dll")) {
        TryHookUnderscoreNvngx(h_inner);
    } else if (HMODULE h_outer = GetModuleHandleW(L"nvngx.dll")) {
        LogInfo("[VIPLE-GAME-MV] Outer nvngx.dll already present (base=%p), waiting for _nvngx.dll",
                static_cast<const void*>(h_outer));
    }

    g_logger.FlushEarlyBootMessages();
}

void ShutdownNativePluginOnDetach(bool process_terminating) {
    LogInfo("[VIPLE-GAME-MV] viple_mv_native detaching (process_terminating=%d)",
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
    }

    g_native_mv_plugin.ShutdownWorkers(process_terminating);
    g_logger.Shutdown(process_terminating);
}

// ============================================================================
// 系統 C:\Windows\System32\version.dll 延遲載入與 17 個匯出函式指標表（照探測做法）
// ============================================================================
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

INIT_ONCE             g_sys_ver_once = INIT_ONCE_STATIC_INIT;
SystemVersionApiTable g_sys_ver{};

BOOL CALLBACK LoadSystemVersionDllOnceCallback(PINIT_ONCE /*InitOnce*/, PVOID /*Parameter*/, PVOID* /*Context*/) {
    wchar_t sys_dir[MAX_PATH * 2]{};
    UINT n = GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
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
    g_sys_ver.pGetFileVersionInfoA =
        reinterpret_cast<PFN_GetFileVersionInfoA>(GetProcAddress(h, "GetFileVersionInfoA"));
    g_sys_ver.pGetFileVersionInfoByHandle =
        reinterpret_cast<PFN_GetFileVersionInfoByHandle>(GetProcAddress(h, "GetFileVersionInfoByHandle"));
    g_sys_ver.pGetFileVersionInfoExA =
        reinterpret_cast<PFN_GetFileVersionInfoExA>(GetProcAddress(h, "GetFileVersionInfoExA"));
    g_sys_ver.pGetFileVersionInfoExW =
        reinterpret_cast<PFN_GetFileVersionInfoExW>(GetProcAddress(h, "GetFileVersionInfoExW"));
    g_sys_ver.pGetFileVersionInfoSizeA =
        reinterpret_cast<PFN_GetFileVersionInfoSizeA>(GetProcAddress(h, "GetFileVersionInfoSizeA"));
    g_sys_ver.pGetFileVersionInfoSizeExA =
        reinterpret_cast<PFN_GetFileVersionInfoSizeExA>(GetProcAddress(h, "GetFileVersionInfoSizeExA"));
    g_sys_ver.pGetFileVersionInfoSizeExW =
        reinterpret_cast<PFN_GetFileVersionInfoSizeExW>(GetProcAddress(h, "GetFileVersionInfoSizeExW"));
    g_sys_ver.pGetFileVersionInfoSizeW =
        reinterpret_cast<PFN_GetFileVersionInfoSizeW>(GetProcAddress(h, "GetFileVersionInfoSizeW"));
    g_sys_ver.pGetFileVersionInfoW =
        reinterpret_cast<PFN_GetFileVersionInfoW>(GetProcAddress(h, "GetFileVersionInfoW"));
    g_sys_ver.pVerFindFileA =
        reinterpret_cast<PFN_VerFindFileA>(GetProcAddress(h, "VerFindFileA"));
    g_sys_ver.pVerFindFileW =
        reinterpret_cast<PFN_VerFindFileW>(GetProcAddress(h, "VerFindFileW"));
    g_sys_ver.pVerInstallFileA =
        reinterpret_cast<PFN_VerInstallFileA>(GetProcAddress(h, "VerInstallFileA"));
    g_sys_ver.pVerInstallFileW =
        reinterpret_cast<PFN_VerInstallFileW>(GetProcAddress(h, "VerInstallFileW"));
    g_sys_ver.pVerLanguageNameA =
        reinterpret_cast<PFN_VerLanguageNameA>(GetProcAddress(h, "VerLanguageNameA"));
    g_sys_ver.pVerLanguageNameW =
        reinterpret_cast<PFN_VerLanguageNameW>(GetProcAddress(h, "VerLanguageNameW"));
    g_sys_ver.pVerQueryValueA =
        reinterpret_cast<PFN_VerQueryValueA>(GetProcAddress(h, "VerQueryValueA"));
    g_sys_ver.pVerQueryValueW =
        reinterpret_cast<PFN_VerQueryValueW>(GetProcAddress(h, "VerQueryValueW"));

    LogInfo("[VIPLE-GAME-MV] Loaded system version.dll from \"%s\" (base=%p)",
            path_utf8, static_cast<const void*>(h));
    return TRUE;
}

void EnsureSystemVersionLoaded() {
    InitOnceExecuteOnce(&g_sys_ver_once, &LoadSystemVersionDllOnceCallback, nullptr, nullptr);
}

} // namespace

// ============================================================================
// version.dll 全部 17 個匯出轉發實作
// ============================================================================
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
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoA
               ? g_sys_ver.pGetFileVersionInfoA(lptstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

int WINAPI Proxy_GetFileVersionInfoByHandle(DWORD dwFlags, HANDLE hFile, LPVOID* lplpData, PDWORD pdwLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoByHandle
               ? g_sys_ver.pGetFileVersionInfoByHandle(dwFlags, hFile, lplpData, pdwLen)
               : 0;
}

BOOL WINAPI Proxy_GetFileVersionInfoExA(DWORD dwFlags, LPCSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoExA
               ? g_sys_ver.pGetFileVersionInfoExA(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

BOOL WINAPI Proxy_GetFileVersionInfoExW(DWORD dwFlags, LPCWSTR lpwstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoExW
               ? g_sys_ver.pGetFileVersionInfoExW(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoSizeA
               ? g_sys_ver.pGetFileVersionInfoSizeA(lptstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeExA(DWORD dwFlags, LPCSTR lpwstrFilename, LPDWORD lpdwHandle) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoSizeExA
               ? g_sys_ver.pGetFileVersionInfoSizeExA(dwFlags, lpwstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeExW(DWORD dwFlags, LPCWSTR lpwstrFilename, LPDWORD lpdwHandle) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoSizeExW
               ? g_sys_ver.pGetFileVersionInfoSizeExW(dwFlags, lpwstrFilename, lpdwHandle)
               : 0u;
}

DWORD WINAPI Proxy_GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoSizeW
               ? g_sys_ver.pGetFileVersionInfoSizeW(lptstrFilename, lpdwHandle)
               : 0u;
}

BOOL WINAPI Proxy_GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pGetFileVersionInfoW
               ? g_sys_ver.pGetFileVersionInfoW(lptstrFilename, dwHandle, dwLen, lpData)
               : FALSE;
}

DWORD WINAPI Proxy_VerFindFileA(
    DWORD uFlags, LPCSTR szFileName, LPCSTR szWinDir, LPCSTR szAppDir,
    LPSTR szCurDir, PUINT lpuCurDirLen, LPSTR szDestDir, PUINT lpuDestDirLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerFindFileA
               ? g_sys_ver.pVerFindFileA(
                     uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen)
               : 0u;
}

DWORD WINAPI Proxy_VerFindFileW(
    DWORD uFlags, LPCWSTR szFileName, LPCWSTR szWinDir, LPCWSTR szAppDir,
    LPWSTR szCurDir, PUINT lpuCurDirLen, LPWSTR szDestDir, PUINT lpuDestDirLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerFindFileW
               ? g_sys_ver.pVerFindFileW(
                     uFlags, szFileName, szWinDir, szAppDir, szCurDir, lpuCurDirLen, szDestDir, lpuDestDirLen)
               : 0u;
}

DWORD WINAPI Proxy_VerInstallFileA(
    DWORD uFlags, LPCSTR szSrcFileName, LPCSTR szDestFileName, LPCSTR szSrcDir,
    LPCSTR szDestDir, LPCSTR szCurDir, LPSTR szTmpFile, PUINT lpuTmpFileLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerInstallFileA
               ? g_sys_ver.pVerInstallFileA(
                     uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen)
               : 0u;
}

DWORD WINAPI Proxy_VerInstallFileW(
    DWORD uFlags, LPCWSTR szSrcFileName, LPCWSTR szDestFileName, LPCWSTR szSrcDir,
    LPCWSTR szDestDir, LPCWSTR szCurDir, LPWSTR szTmpFile, PUINT lpuTmpFileLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerInstallFileW
               ? g_sys_ver.pVerInstallFileW(
                     uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir, szCurDir, szTmpFile, lpuTmpFileLen)
               : 0u;
}

DWORD WINAPI Proxy_VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD cchLang) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerLanguageNameA
               ? g_sys_ver.pVerLanguageNameA(wLang, szLang, cchLang)
               : 0u;
}

DWORD WINAPI Proxy_VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD cchLang) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerLanguageNameW
               ? g_sys_ver.pVerLanguageNameW(wLang, szLang, cchLang)
               : 0u;
}

BOOL WINAPI Proxy_VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerQueryValueA
               ? g_sys_ver.pVerQueryValueA(pBlock, lpSubBlock, lplpBuffer, puLen)
               : FALSE;
}

BOOL WINAPI Proxy_VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen) {
    EnsureSystemVersionLoaded();
    return g_sys_ver.pVerQueryValueW
               ? g_sys_ver.pVerQueryValueW(pBlock, lpSubBlock, lplpBuffer, puLen)
               : FALSE;
}

} // extern "C"

// ============================================================================
// DllMain 進入點
// ============================================================================
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
        case DLL_PROCESS_ATTACH:
            DisableThreadLibraryCalls(hModule);
            InitializeNativePluginOnAttach(hModule);
            break;

        case DLL_PROCESS_DETACH:
            ShutdownNativePluginOnDetach(lpReserved != nullptr);
            break;

        default:
            break;
    }
    return TRUE;
}
