// ============================================================================
// palvr_submit_d3d12.cpp
// 帕魯直接提交用戶端。編進 D3D12 的 version.dll，與動態向量共用同一次 Present 計數。
//
// 握手、開共享貼圖、斷線重連都在背景執行緒。遊戲的 Present 只在「已就緒」時
// 錄一筆複製、Signal、寫 seqlock，不等 GPU、也不等管線。
// 複製與兩次 Signal 預設排在 swapchain 的 present queue。若它不是 Present 前最後一條
// DIRECT queue，先讓 present queue 等那一條（每條 queue 自己的 fence，queue 不 AddRef）。
// DLL 旁有 palvr_submit_lastq.txt 才退回「只在最後一條 DIRECT queue 上複製」。
// 姿態另外寫進 Local\PalVR_Pose_v1，給同行程的 palvr.dll 讀。不 include 那份
// 標頭：它的 PALVR_ABI_VERSION 會和 palvr_abi.h 撞名。
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "palvr_submit_d3d12.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>

#include "palvr_abi.h"

// TryInstallGraphicsHooksOnce 在 native_d3d12_main.cpp。背景執行緒睡過 DllMain 之後才呼叫。
extern void TryInstallGraphicsHooksOnce();

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kPvrMagic = 0x31525650u;
constexpr uint32_t kPvrVersion = 1u;
constexpr uint32_t kPvrStructSize = 168u;
constexpr uint32_t kPvrFlagValid = 0x00000001u;
constexpr uint32_t kPvrFlagQuat = 0x00000002u;
constexpr uint32_t kPvrFlagTangents = 0x00000004u;
// E1130：tan_* 是左眼；QUAT 沒設時 head_quat[0..3] 放右眼的 tan L,R,U,D（palvr B1130al 起認得）。
// 之前只送左眼一組，palvr 兩眼都用左眼的非對稱視野 → 右眼影像錯位（真頭盔「對焦不對」）。
constexpr uint32_t kPvrFlagEye1Tangents = 0x00000008u;
constexpr wchar_t kPvrPoseName[] = L"Local\\PalVR_Pose_v1";
constexpr uint32_t kMaxEye = 8192u;
constexpr DWORD kHelloTimeoutMs = 2000;
constexpr DWORD kTexturesTimeoutMs = 5000;
constexpr DWORD kReadyTimeoutMs = 2000;
constexpr DWORD kWatchSliceMs = 200;
constexpr DWORD kFenceWaitMs = 100;
constexpr int64_t kSummaryIntervalMs = 5000;
constexpr int64_t kConnectLogIntervalMs = 60000;
constexpr uint32_t kQueueChangeLogs = 4u;

// palvr.dll 的 PalVRPoseV1（168 bytes，pack 8）。版面照 temp 參考標頭，名稱換過。
#pragma pack(push, 8)
struct pvr_pose_v1_t {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t flags;
    uint64_t seq;
    double head_pos_m[3];
    double head_quat[4];
    double head_euler_deg[3];
    double tan_left;
    double tan_right;
    double tan_up;
    double tan_down;
    double ipd_m;
    double fov_deg;
    double world_to_meters;
    uint32_t frame_hint;
    uint32_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(pvr_pose_v1_t) == 168, "pvr_pose_v1_t size");
static_assert(offsetof(pvr_pose_v1_t, ipd_m) == 136, "pvr_pose_v1_t.ipd_m");
static_assert(offsetof(pvr_pose_v1_t, world_to_meters) == 152, "pvr_pose_v1_t.world_to_meters");

using PFN_D3DCompile = HRESULT(WINAPI*)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

// 全螢幕三角形。值原樣搬進 B8G8R8A8_UNORM，saturate 對 UNORM 是空操作，float 先夾到 0..1。
constexpr const char* kCopyHlsl = R"HLSL(
Texture2D<float4> g_src : register(t0);
SamplerState g_samp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2(float((id << 1) & 2), float(id & 2));
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}
float4 ps_main(VSOut i) : SV_Target {
    return saturate(g_src.SampleLevel(g_samp, i.uv, 0));
}
// §PALVR-PANEL：整張 backbuffer 當成正前方 depth 公尺處的平面（半寬 Q.x、半高 Q.y，tan 單位），
// 每眼用自己的非對稱 tan（TL／TR：L,R,U,D）與對平面的視差（Q.z），平面外是黑色。
// 縮小時每軸 ceil(倍數) 個雙線性樣本鋪滿來源範圍（面積平均）。取樣器是 s1（線性）。
cbuffer PanelCb : register(b0) { float4 TL; float4 TR; float4 Q; };
SamplerState g_lin : register(s1);
float4 ps_panel(VSOut i) : SV_Target {
    bool right = i.uv.x >= 0.5;
    float ex = right ? (i.uv.x - 0.5) * 2.0 : i.uv.x * 2.0;
    float4 T = right ? TR : TL;
    float tx = ex * (T.x + T.y) - T.x;
    float ty = T.z - i.uv.y * (T.z + T.w);
    float txc = tx + (right ? 1.0 : -1.0) * Q.z;
    float2 uv = float2((txc + Q.x) / (2.0 * Q.x), (Q.y - ty) / (2.0 * Q.y));
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    uint sw, sh;
    g_src.GetDimensions(sw, sh);
    float2 fp = float2(abs(ddx(uv.x)) * sw, abs(ddy(uv.y)) * sh);
    int nx = clamp((int)ceil(fp.x), 1, 8);
    int ny = clamp((int)ceil(fp.y), 1, 8);
    float2 step = float2(1.0 / sw, 1.0 / sh) * fp;
    float4 acc = 0;
    for (int y = 0; y < ny; y++) {
        for (int x = 0; x < nx; x++) {
            float2 o = (float2((x + 0.5) / nx, (y + 0.5) / ny) - 0.5) * step;
            acc += g_src.SampleLevel(g_lin, uv + o, 0);
        }
    }
    return saturate(acc / (float)(nx * ny));
}
)HLSL";

enum class XferKind : int {
    Skip = 0,
    Copy = 1,
    Ps = 2,
};

struct XferPlan {
    XferKind kind;
    DXGI_FORMAT srv;
};

struct SavedPose {
    bool has;
    uint32_t sample_id;
    uint32_t space_epoch;
    int64_t applied_ticks;
    float pos[3];
    float rot[4];
    float fov[2][4];
    float ipd;
};

struct Session {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12Resource> tex[PALVR_TEX_COUNT];
    ComPtr<ID3D12Fence> shared;
    ComPtr<ID3D12Fence> consumed;
    // 每張貼圖自己一支。只由「提交這張 command list 的那條 queue」Signal。
    // 多條 queue 共用一支時，較快的那條先 Signal 較大的值，GetCompletedValue 會把
    // 還沒跑完的 slot 也看成完成，接著 Reset allocator，server 那側的複製就等不到。
    ComPtr<ID3D12Fence> slot_own[PALVR_TEX_COUNT];
    ComPtr<ID3D12CommandAllocator> alloc[PALVR_TEX_COUNT];
    ComPtr<ID3D12GraphicsCommandList> list[PALVR_TEX_COUNT];
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    // §PALVR-PANEL：選單平面用的 root signature（根常數＋SRV 表、兩個取樣器）與 PSO。建不起來就不畫平面。
    ComPtr<ID3D12RootSignature> root_panel;
    ComPtr<ID3D12PipelineState> pso_panel;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    UINT rtv_inc;
    UINT srv_inc;
    HANDLE section;
    void* view;
    HANDLE evt_pose;
    HANDLE evt_frame;
    HANDLE fence_event;
    uint64_t generation;
    uint32_t eye_w;
    uint32_t eye_h;
    int64_t tick_hz;
    uint64_t frame_seq;
    uint64_t noslot;
    uint32_t cursor;
    uint64_t slot_fence[PALVR_TEX_COUNT];
    uint32_t last_sample;
    uint32_t last_fmt;
    const char* last_path;
    bool pso_ok;
    // 拆場時 GPU 還在用：allocator、共享貼圖、fence、command list 故意不 Release。
    bool leak_gpu;
    // SetEventOnCompletion 已經掛上，事件還沒等到。不要 CloseHandle，也不要放那支 fence。
    bool fence_wait_pending;

    Session()
        : rtv_inc(0),
          srv_inc(0),
          section(nullptr),
          view(nullptr),
          evt_pose(nullptr),
          evt_frame(nullptr),
          fence_event(nullptr),
          generation(0),
          eye_w(0),
          eye_h(0),
          tick_hz(0),
          frame_seq(0),
          noslot(0),
          cursor(0),
          last_sample(0),
          last_fmt(0),
          last_path("skip"),
          pso_ok(false),
          leak_gpu(false),
          fence_wait_pending(false) {
        for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
            slot_fence[i] = 0;
        }
    }

    palvr_shm_t* shm() const {
        return static_cast<palvr_shm_t*>(view);
    }

    void detach_gpu_objects() {
        // GPU 還在跑這份 command list。Release allocator、共享貼圖或 fence 會讓
        // server 那邊已排隊的 CopyResource 永遠等不到完成。command list 還引用
        // heap 與 PSO，一起留著。
        for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
            list[i].Detach();
            alloc[i].Detach();
            tex[i].Detach();
            slot_own[i].Detach();
        }
        srv_heap.Detach();
        rtv_heap.Detach();
        pso.Detach();
        root.Detach();
        pso_panel.Detach();
        root_panel.Detach();
        consumed.Detach();
        shared.Detach();
        dev.Detach();
    }

    void release_d3d() {
        if (leak_gpu) {
            detach_gpu_objects();
            return;
        }
        for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
            list[i].Reset();
            alloc[i].Reset();
            tex[i].Reset();
            slot_own[i].Reset();
        }
        srv_heap.Reset();
        rtv_heap.Reset();
        pso.Reset();
        root.Reset();
        pso_panel.Reset();
        root_panel.Reset();
        consumed.Reset();
        shared.Reset();
        dev.Reset();
    }

    ~Session() {
        release_d3d();
        if (view != nullptr) {
            UnmapViewOfFile(view);
            view = nullptr;
        }
        if (section != nullptr) {
            CloseHandle(section);
            section = nullptr;
        }
        if (evt_pose != nullptr) {
            CloseHandle(evt_pose);
            evt_pose = nullptr;
        }
        if (evt_frame != nullptr) {
            CloseHandle(evt_frame);
            evt_frame = nullptr;
        }
        if (fence_event != nullptr) {
            // 逾時後驅動仍可能 SetEvent。關掉 handle 會壞掉。沒掛上的事件可以關。
            if (!fence_wait_pending) {
                CloseHandle(fence_event);
            }
            fence_event = nullptr;
        }
    }
};

struct Snap {
    ComPtr<ID3D12Device> device;
    uint32_t width;
    uint32_t height;
    DXGI_FORMAT format;
    UINT samples;
    bool ready;
};

// 只有背景執行緒會把這支 unique_ptr 移進移出。Present 在 g_mu 裡用裸指標。
std::unique_ptr<Session> g_session;

std::mutex g_mu;
std::atomic<bool> g_running{false};
std::atomic<bool> g_stop_requested{false};
std::atomic<bool> g_disabled{false};
std::atomic<bool> g_reset{false};
std::atomic<uint32_t> g_inflight{0};
// Present 前最後一次 DIRECT ExecuteCommandLists 的 queue。不 AddRef。
// 預設不在這條上複製；它若不是 present queue，由它 Signal、present queue Wait。
std::atomic<ID3D12CommandQueue*> g_queue{nullptr};
std::atomic<uint32_t> g_queue_changes{0};
std::atomic<palvr_unhooked_execute_fn> g_execute{nullptr};

// swapchain 指標 → present queue。不 AddRef。只跟實際複製的 queue 比指標。
// 滿了就蓋掉最舊的一筆。swapchain 拆掉後鍵會失效，Present 不會再拿那個指標來。
constexpr uint32_t kPresentQueueNotes = 8u;
struct PresentQueueNote {
    IDXGISwapChain* swap;
    ID3D12CommandQueue* queue;
};
std::mutex g_present_mu;
PresentQueueNote g_present_notes[kPresentQueueNotes]{};
uint32_t g_present_note_next = 0;
std::atomic<bool> g_present_queue_seen{false};
// DLL 旁有 palvr_submit_lastq.txt 才為真。預設關：走 present queue，並在跨 queue 時先 Wait。
std::atomic<bool> g_use_last_queue{false};

// 每條 producer queue 自己一支 fence，只由那條 queue Signal。present queue 只 Wait。
// 不跟 session 一起放：Wait 已經排進 present queue 時，own fence 可能還沒 Signal。
// 裝置換了就 Detach 舊的（GPU 可能還在等），不 Release。行程結束才跟著進程拆。
constexpr uint32_t kXqSlots = 8u;
struct XqSlot {
    ID3D12CommandQueue* queue;
    ID3D12Device* device;
    ComPtr<ID3D12Fence> fence;
    uint64_t next_value;
};
XqSlot g_xq[kXqSlots]{};

HANDLE g_stop = nullptr;
HANDLE g_wake = nullptr;
HANDLE g_thread = nullptr;
bool g_started = false;

ID3D12Device* g_device = nullptr;
// 不 AddRef。遊戲拆掉這張 swapchain 之後指標會失效；若還被 Present，尺寸不符會重握。
IDXGISwapChain* g_primary = nullptr;
uint32_t g_primary_w = 0;
uint32_t g_primary_h = 0;
DXGI_FORMAT g_primary_fmt = DXGI_FORMAT_UNKNOWN;
UINT g_primary_samples = 1;
uint64_t g_primary_pixels = 0;

HANDLE g_pose_mapping = nullptr;
pvr_pose_v1_t* g_pose = nullptr;
bool g_pose_accept = false;

SavedPose g_saved{};
int64_t g_qpf = 0;
int64_t g_summary_qpc = 0;
int64_t g_next_fail_log_qpc = 0;
// 只在 g_mu 裡讀寫。這 5 秒實際拿去複製的 queue 有幾次等於這張 swapchain 的 present queue。
uint32_t g_pq_match = 0;
uint32_t g_pq_copies = 0;
// 這 5 秒成功排進 present queue 的跨 queue Wait 次數。同一條 queue 不加。
uint32_t g_xq_wait = 0;
bool g_shader_ok = false;
bool g_shader_logged = false;
bool g_no_queue_logged = false;
bool g_msaa_logged = false;
bool g_pq_unknown_logged = false;
bool g_pq_missing_logged = false;
bool g_xq_dev_logged = false;
bool g_xq_full_logged = false;
bool g_xq_create_logged = false;
bool g_xq_op_logged = false;
bool g_xq_armed_logged = false;
uint32_t g_logged_fmts[8]{};
uint32_t g_logged_fmt_n = 0;

ComPtr<ID3DBlob> g_vs_blob;
ComPtr<ID3DBlob> g_ps_blob;
ComPtr<ID3DBlob> g_ps_panel_blob;
HMODULE g_compiler = nullptr;

struct Inflight {
    Inflight() {
        g_inflight.fetch_add(1, std::memory_order_acq_rel);
    }
    ~Inflight() {
        g_inflight.fetch_sub(1, std::memory_order_acq_rel);
    }
    Inflight(const Inflight&) = delete;
    Inflight& operator=(const Inflight&) = delete;
};

int64_t qpc_now() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

int64_t qpf() {
    if (g_qpf > 0) {
        return g_qpf;
    }
    LARGE_INTEGER v{};
    if (QueryPerformanceFrequency(&v) && v.QuadPart > 0) {
        g_qpf = v.QuadPart;
    } else {
        g_qpf = 10000000;
    }
    return g_qpf;
}

void log_i(const char* fmt, ...) {
    char body[480];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n < 0) {
        body[0] = '\0';
    }
    char line[540];
    std::snprintf(line, sizeof(line), "[VIPLE-PALVR-SUBMIT] %s", body);
    palvr_submit_log(0, line);
}

void log_w(const char* fmt, ...) {
    char body[480];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n < 0) {
        body[0] = '\0';
    }
    char line[540];
    std::snprintf(line, sizeof(line), "[VIPLE-PALVR-SUBMIT] %s", body);
    palvr_submit_log(1, line);
}

void log_e(const char* fmt, ...) {
    char body[480];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n < 0) {
        body[0] = '\0';
    }
    char line[540];
    std::snprintf(line, sizeof(line), "[VIPLE-PALVR-SUBMIT] %s", body);
    palvr_submit_log(2, line);
}

void wake_bg() {
    if (g_wake != nullptr) {
        SetEvent(g_wake);
    }
}

void request_reset() {
    g_reset.store(true, std::memory_order_release);
    wake_bg();
}

bool plausible_handle(uint64_t value) {
    return value != 0ull && value != ~0ull;
}

HANDLE as_handle(uint64_t value) {
    return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value));
}

bool finite3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool finite4(const float v[4]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) && std::isfinite(v[3]);
}

void wait_inflight() {
    const int64_t freq = qpf();
    const int64_t deadline = qpc_now() + freq * 2;
    while (g_inflight.load(std::memory_order_acquire) != 0u) {
        if (qpc_now() > deadline) {
            log_w("present inflight wait timed out");
            return;
        }
        Sleep(1);
    }
}

// UE 的 FRotator::NormalizeAxis：先對 360 取餘數，負的加 360，大於 180 再減 360。範圍 (−180, 180]。
double normalize_axis(double deg) {
    double r = std::fmod(deg, 360.0);
    if (r < 0.0) {
        r += 360.0;
    }
    if (r > 180.0) {
        r -= 360.0;
    }
    return r;
}

// OpenXR（右手、+X 右、+Y 上、−Z 前、四元數 x,y,z,w）→ UE 相機（X 前、Y 右、Z 上、左手）。
// 位置與四元數對齊 Unreal OpenXR 的 ToFVector / ToFQuat
// （Engine/Plugins/Runtime/OpenXR/Source/OpenXRHMD/Private/OpenXRMath.h 一類的慣例）：
//   (x_ue, y_ue, z_ue) = (−z, x, y)
//   FQuat(X, Y, Z, W) = (−qz, qx, qy, −qw)
// 尤拉角對齊 Engine/Source/Runtime/Core/Private/Math/UnrealMath.cpp 的 FQuat::Rotator()。
// UE 那個函式的 pitch 用 FMath::FastAsin；這裡用 asin，引數相同（2 * (Z*X − W*Y)）。
// 奇異門檻 0.4999995。度 = 弧度 * (180/π)。
//   s = Z*X − W*Y
//   YawY = 2*(W*Z + X*Y)，YawX = 1 − 2*(Y*Y + Z*Z)
//   s < −門檻：pitch = −90，yaw = atan2(YawY, YawX)，roll = NormalizeAxis(−yaw − 2*atan2(X, W))
//   s > 門檻：pitch = 90，yaw 同上，roll = NormalizeAxis(yaw − 2*atan2(X, W))
//   否則：pitch = asin(2*s)，yaw 同上，roll = atan2(−2*(W*X+Y*Z), 1−2*(X*X+Y*Y))
void xr_to_ue(const float pos[3], const float rot[4], double out_pos[3], double out_euler[3]) {
    const double x = static_cast<double>(pos[0]);
    const double y = static_cast<double>(pos[1]);
    const double z = static_cast<double>(pos[2]);
    out_pos[0] = -z;
    out_pos[1] = x;
    out_pos[2] = y;

    const double X = -static_cast<double>(rot[2]);
    const double Y = static_cast<double>(rot[0]);
    const double Z = static_cast<double>(rot[1]);
    const double W = -static_cast<double>(rot[3]);
    const double s = Z * X - W * Y;
    const double yaw_y = 2.0 * (W * Z + X * Y);
    const double yaw_x = 1.0 - 2.0 * (Y * Y + Z * Z);
    constexpr double kThreshold = 0.4999995;
    constexpr double kRadToDeg = 57.2957795130823208768;
    double pitch = 0.0;
    double yaw = 0.0;
    double roll = 0.0;
    if (s < -kThreshold) {
        pitch = -90.0;
        yaw = std::atan2(yaw_y, yaw_x) * kRadToDeg;
        roll = normalize_axis(-yaw - 2.0 * std::atan2(X, W) * kRadToDeg);
    } else if (s > kThreshold) {
        pitch = 90.0;
        yaw = std::atan2(yaw_y, yaw_x) * kRadToDeg;
        roll = normalize_axis(yaw - 2.0 * std::atan2(X, W) * kRadToDeg);
    } else {
        pitch = std::asin(2.0 * s) * kRadToDeg;
        yaw = std::atan2(yaw_y, yaw_x) * kRadToDeg;
        roll = std::atan2(-2.0 * (W * X + Y * Z), 1.0 - 2.0 * (X * X + Y * Y)) * kRadToDeg;
    }
    out_euler[0] = pitch;
    out_euler[1] = yaw;
    out_euler[2] = roll;
}

void write_pvr_pose(const palvr_pose_slot_t& slot, uint32_t sample_id) {
    if (g_pose == nullptr || !g_pose_accept) {
        return;
    }
    double pos[3]{};
    double euler[3]{};
    xr_to_ue(slot.head_pos, slot.head_rot, pos, euler);
    // 頭盔位置是追蹤空間的絕對值（站著約 1.6 m 高）。palvr 把它當成「相對遊戲相機的位移」，直接用會把相機
    // 抬高 1.6 m（11-30 實測：相機跑到角色頭頂上方往下看）。所以以這一場第一筆、或 space_epoch 變了之後
    // 第一筆的位置當原點，只送相對位移。轉向不歸零（遊戲的相機方向本來就由滑鼠／手把決定，頭盔轉向疊加上去）。
    static bool s_origin_set = false;
    static uint32_t s_origin_epoch = 0;
    static double s_origin[3]{};
    static uint32_t s_last_sample = 0;
    // sample_id 倒退＝server 換了一場（新的連線從頭編號），也重設原點。
    const bool new_session = sample_id < s_last_sample;
    s_last_sample = sample_id;
    if (!s_origin_set || new_session || s_origin_epoch != slot.space_epoch) {
        s_origin_set = true;
        s_origin_epoch = slot.space_epoch;
        s_origin[0] = pos[0];
        s_origin[1] = pos[1];
        s_origin[2] = pos[2];
        log_i("pose origin set epoch=%u", static_cast<unsigned>(slot.space_epoch));
    }
    pos[0] -= s_origin[0];
    pos[1] -= s_origin[1];
    pos[2] -= s_origin[2];

    const float l = slot.fov_tan[0][0];
    const float r = slot.fov_tan[0][1];
    const float u = slot.fov_tan[0][2];
    const float d = slot.fov_tan[0][3];
    const double tan_left = -static_cast<double>(l);
    const double tan_right = static_cast<double>(r);
    const double tan_up = static_cast<double>(u);
    const double tan_down = -static_cast<double>(d);
    const bool tangents = std::isfinite(tan_left) && std::isfinite(tan_right) &&
                          std::isfinite(tan_up) && std::isfinite(tan_down) &&
                          tan_left > 0.0 && tan_right > 0.0 && tan_up > 0.0 && tan_down > 0.0;

    const double r_left = -static_cast<double>(slot.fov_tan[1][0]);
    const double r_right = static_cast<double>(slot.fov_tan[1][1]);
    const double r_up = static_cast<double>(slot.fov_tan[1][2]);
    const double r_down = -static_cast<double>(slot.fov_tan[1][3]);
    const bool eye1 = tangents && std::isfinite(r_left) && std::isfinite(r_right) && std::isfinite(r_up) &&
                      std::isfinite(r_down) && r_left > 0.0 && r_right > 0.0 && r_up > 0.0 && r_down > 0.0;

    uint32_t flags = kPvrFlagValid;
    if (tangents) {
        flags |= kPvrFlagTangents;
    }
    if (eye1) {
        flags |= kPvrFlagEye1Tangents;
    }
    // 不設 QUAT。尤拉角路徑才是 palvr 實測過的那條。
    (void)kPvrFlagQuat;

    double ipd = 0.0;
    if (std::isfinite(slot.ipd_m) && slot.ipd_m > 0.0f) {
        ipd = static_cast<double>(slot.ipd_m);
    }

    pvr_pose_v1_t* dst = g_pose;
    const uint64_t cur = palvr_load_acquire_u64(&dst->seq);
    const uint64_t odd = (cur & 1ull) ? cur : (cur + 1ull);
    palvr_seq_write_begin(&dst->seq, odd);
    dst->magic = kPvrMagic;
    dst->version = kPvrVersion;
    dst->struct_size = kPvrStructSize;
    dst->flags = 0;
    dst->head_pos_m[0] = pos[0];
    dst->head_pos_m[1] = pos[1];
    dst->head_pos_m[2] = pos[2];
    // QUAT 不設，head_quat 不是旋轉：有右眼 tan 時放右眼的 L,R,U,D（kPvrFlagEye1Tangents）
    dst->head_quat[0] = eye1 ? r_left : 0.0;
    dst->head_quat[1] = eye1 ? r_right : 0.0;
    dst->head_quat[2] = eye1 ? r_up : 0.0;
    dst->head_quat[3] = eye1 ? r_down : 0.0;
    dst->head_euler_deg[0] = euler[0];
    dst->head_euler_deg[1] = euler[1];
    dst->head_euler_deg[2] = euler[2];
    if (tangents) {
        dst->tan_left = tan_left;
        dst->tan_right = tan_right;
        dst->tan_up = tan_up;
        dst->tan_down = tan_down;
    } else {
        dst->tan_left = 0.0;
        dst->tan_right = 0.0;
        dst->tan_up = 0.0;
        dst->tan_down = 0.0;
    }
    dst->ipd_m = ipd;
    dst->fov_deg = 0.0;
    dst->world_to_meters = 0.0;
    dst->frame_hint = sample_id;
    // §PALVR-EYE-AUTO／§PALVR-VIEW-TOGGLE：server 的 reserved_u32（編法見 palvr_abi.h 的 palvr_pack_reserved）原樣轉給 palvr（舊 palvr 不讀）
    dst->reserved = slot.reserved_u32;
    dst->flags = flags;
    palvr_store_release_u64(&dst->seq, odd + 1ull);
}

bool read_latest_pose(palvr_shm_t* shm, palvr_pose_slot_t* out) {
    if (shm == nullptr || out == nullptr) {
        return false;
    }
    const uint64_t wi = palvr_load_acquire_u64(&shm->poses.write_index);
    if (wi == 0ull) {
        return false;
    }
    const uint32_t index = static_cast<uint32_t>((wi - 1ull) % PALVR_POSE_SLOTS);
    palvr_pose_slot_t slot{};
    if (palvr_seq_read(&shm->poses.slot[index].seq, &slot, &shm->poses.slot[index], sizeof(slot)) == 0) {
        return false;
    }
    if (slot.sample_id == 0u || (slot.flags & PALVR_POSE_F_VALID) == 0u) {
        return false;
    }
    if (!finite3(slot.head_pos) || !finite4(slot.head_rot) || !std::isfinite(slot.ipd_m)) {
        return false;
    }
    for (int eye = 0; eye < 2; ++eye) {
        for (int k = 0; k < 4; ++k) {
            if (!std::isfinite(slot.fov_tan[eye][k])) {
                return false;
            }
        }
    }
    *out = slot;
    return true;
}

void store_saved(const palvr_pose_slot_t& slot, int64_t now) {
    g_saved.has = true;
    g_saved.sample_id = slot.sample_id;
    g_saved.space_epoch = slot.space_epoch;
    g_saved.applied_ticks = now;
    std::memcpy(g_saved.pos, slot.head_pos, sizeof(g_saved.pos));
    std::memcpy(g_saved.rot, slot.head_rot, sizeof(g_saved.rot));
    std::memcpy(g_saved.fov, slot.fov_tan, sizeof(g_saved.fov));
    g_saved.ipd = slot.ipd_m;
}

void fill_desc_pose(palvr_frame_desc_t* desc) {
    if (!g_saved.has || g_saved.sample_id == 0u) {
        desc->flags = PALVR_FRM_POSE_NONE;
        desc->sample_id = 0;
        desc->space_epoch = 0;
        desc->ipd_m = 0.0f;
        desc->pose_applied_ticks = 0;
        return;
    }
    desc->flags = PALVR_FRM_POSE_VALID;
    desc->sample_id = g_saved.sample_id;
    desc->space_epoch = g_saved.space_epoch;
    std::memcpy(desc->render_pos, g_saved.pos, sizeof(desc->render_pos));
    std::memcpy(desc->render_rot, g_saved.rot, sizeof(desc->render_rot));
    std::memcpy(desc->fov_tan, g_saved.fov, sizeof(desc->fov_tan));
    desc->ipd_m = g_saved.ipd;
    desc->pose_applied_ticks = g_saved.applied_ticks;
}

void heartbeat(Session* s, int64_t now) {
    palvr_shm_t* shm = s->shm();
    if (shm == nullptr) {
        return;
    }
    palvr_writer_block_t* w = &shm->writer;
    w->frames_published = s->frame_seq;
    w->frames_dropped_noslot = s->noslot;
    w->writer_pid = GetCurrentProcessId();
    w->last_applied_sample_id = s->last_sample;
    w->last_present_ticks = now;
    palvr_store_release_u64(&w->heartbeat_ticks, static_cast<uint64_t>(now));
}

ID3D12CommandQueue* lookup_present_queue(IDXGISwapChain* swap);

void maybe_summary(Session* s, int64_t now, uint32_t sample, int64_t applied, bool pose_none) {
    const int64_t freq = qpf();
    const int64_t interval = freq * kSummaryIntervalMs / 1000;
    if (g_summary_qpc != 0 && (interval <= 0 || now - g_summary_qpc < interval)) {
        return;
    }
    g_summary_qpc = now;
    int64_t age = -1;
    if (!pose_none && applied > 0 && freq > 0) {
        age = (now - applied) * 1000 / freq;
    }
    const uint32_t pq_match = g_pq_match;
    const uint32_t pq_copies = g_pq_copies;
    const uint32_t xq_wait = g_xq_wait;
    g_pq_match = 0;
    g_pq_copies = 0;
    g_xq_wait = 0;
    if (pq_copies > 0u && !g_pq_unknown_logged && lookup_present_queue(g_primary) == nullptr) {
        g_pq_unknown_logged = true;
        log_w("present queue unknown; pq_match counts copies as not equal");
    }
    log_i("frames=%llu noslot=%llu fmt=%u/%s bb=%ux%u queue_changes=%u pq_match=%u/%u xq_wait=%u pose_age_ms=%lld sample=%u",
          static_cast<unsigned long long>(s->frame_seq),
          static_cast<unsigned long long>(s->noslot),
          static_cast<unsigned>(s->last_fmt),
          s->last_path != nullptr ? s->last_path : "skip",
          static_cast<unsigned>(g_primary_w),
          static_cast<unsigned>(g_primary_h),
          static_cast<unsigned>(g_queue_changes.load(std::memory_order_relaxed)),
          static_cast<unsigned>(pq_match),
          static_cast<unsigned>(pq_copies),
          static_cast<unsigned>(xq_wait),
          static_cast<long long>(age),
          static_cast<unsigned>(sample));
}

bool fmt_logged(uint32_t fmt) {
    for (uint32_t i = 0; i < g_logged_fmt_n; ++i) {
        if (g_logged_fmts[i] == fmt) {
            return true;
        }
    }
    if (g_logged_fmt_n < 8u) {
        g_logged_fmts[g_logged_fmt_n++] = fmt;
    }
    return false;
}

XferPlan classify_format(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return XferPlan{XferKind::Copy, DXGI_FORMAT_UNKNOWN};
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return XferPlan{XferKind::Ps, DXGI_FORMAT_R8G8B8A8_UNORM};
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return XferPlan{XferKind::Ps, DXGI_FORMAT_R10G10B10A2_UNORM};
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return XferPlan{XferKind::Ps, DXGI_FORMAT_R16G16B16A16_FLOAT};
    default:
        return XferPlan{XferKind::Skip, DXGI_FORMAT_UNKNOWN};
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

bool compile_shader(PFN_D3DCompile compile, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = compile(
        kCopyHlsl,
        std::strlen(kCopyHlsl),
        "palvr_copy.hlsl",
        nullptr,
        nullptr,
        entry,
        target,
        (1u << 15) | (1u << 11), // Flags1：OPTIMIZATION_LEVEL3 | ENABLE_STRICTNESS
        0u,                      // Flags2 留給 effect，這裡不用
        &code,
        &err);
    if (FAILED(hr) || code == nullptr) {
        char msg[160]{};
        if (err != nullptr && err->GetBufferPointer() != nullptr) {
            const char* text = static_cast<const char*>(err->GetBufferPointer());
            std::snprintf(msg, sizeof(msg), "%s", text);
        }
        log_e("D3DCompile %s failed hr=0x%08lX %s", entry, static_cast<unsigned long>(hr), msg);
        if (err != nullptr) {
            err->Release();
        }
        if (code != nullptr) {
            code->Release();
        }
        return false;
    }
    if (err != nullptr) {
        err->Release();
    }
    out.Attach(code);
    return true;
}

void compile_shaders() {
    if (g_shader_logged) {
        return;
    }
    g_compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    if (g_compiler == nullptr) {
        g_shader_logged = true;
        log_w("d3dcompiler_47.dll not loaded; non-BGRA backbuffers will not be submitted");
        return;
    }
    auto compile = reinterpret_cast<PFN_D3DCompile>(GetProcAddress(g_compiler, "D3DCompile"));
    if (compile == nullptr) {
        g_shader_logged = true;
        log_w("D3DCompile export missing; non-BGRA backbuffers will not be submitted");
        return;
    }
    if (!compile_shader(compile, "vs_main", "vs_5_0", g_vs_blob) ||
        !compile_shader(compile, "ps_main", "ps_5_0", g_ps_blob)) {
        g_shader_logged = true;
        g_vs_blob.Reset();
        g_ps_blob.Reset();
        return;
    }
    g_shader_ok = true;
    g_shader_logged = true;
    log_i("copy shader compiled");
    // §PALVR-PANEL：選單平面的 pixel shader。編不過只是沒有平面，複製照常。
    if (!compile_shader(compile, "ps_panel", "ps_5_0", g_ps_panel_blob)) {
        g_ps_panel_blob.Reset();
        log_w("[VIPLE-PALVR-PANEL] panel shader not compiled; native-swapchain frames stay unscaled");
    }
}

bool create_pso(Session* s) {
    if (!g_shader_ok || !g_vs_blob || !g_ps_blob || !s->dev) {
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.RegisterSpace = 0;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = 1;
    param.DescriptorTable.pDescriptorRanges = &range;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MipLODBias = 0.0f;
    samp.MaxAnisotropy = 1;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samp.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    samp.MinLOD = 0.0f;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.RegisterSpace = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 1;
    rsd.pParameters = &param;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &samp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig;
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, sig.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !sig) {
        log_w("root signature serialization failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    hr = s->dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(s->root.GetAddressOf()));
    if (FAILED(hr)) {
        log_w("CreateRootSignature failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s->root.Get();
    pso.VS.pShaderBytecode = g_vs_blob->GetBufferPointer();
    pso.VS.BytecodeLength = g_vs_blob->GetBufferSize();
    pso.PS.pShaderBytecode = g_ps_blob->GetBufferPointer();
    pso.PS.BytecodeLength = g_ps_blob->GetBufferSize();
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    pso.SampleDesc.Count = 1;
    hr = s->dev->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(s->pso.GetAddressOf()));
    if (FAILED(hr)) {
        log_w("pixel-shader pipeline creation failed hr=0x%08lX; copy path still available",
              static_cast<unsigned long>(hr));
        return false;
    }

    // §PALVR-PANEL：選單平面的 root signature（param 0＝SRV 表、param 1＝12 個根常數 b0；s0 點取樣、s1 線性）與 PSO。
    // 失敗只記一行，不影響一般複製。
    if (g_ps_panel_blob) {
        D3D12_ROOT_PARAMETER pp[2]{};
        pp[0] = param;
        pp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        pp[1].Constants.ShaderRegister = 0;
        pp[1].Constants.RegisterSpace = 0;
        pp[1].Constants.Num32BitValues = 12;
        pp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss[2] = {samp, samp};
        ss[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[1].ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC prd{};
        prd.NumParameters = 2;
        prd.pParameters = pp;
        prd.NumStaticSamplers = 2;
        prd.pStaticSamplers = ss;
        prd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> psig;
        ComPtr<ID3DBlob> perr;
        HRESULT phr = D3D12SerializeRootSignature(&prd, D3D_ROOT_SIGNATURE_VERSION_1, psig.GetAddressOf(), perr.GetAddressOf());
        if (SUCCEEDED(phr) && psig) {
            phr = s->dev->CreateRootSignature(0, psig->GetBufferPointer(), psig->GetBufferSize(),
                                              IID_PPV_ARGS(s->root_panel.GetAddressOf()));
        }
        if (SUCCEEDED(phr)) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC ppso = pso;
            ppso.pRootSignature = s->root_panel.Get();
            ppso.PS.pShaderBytecode = g_ps_panel_blob->GetBufferPointer();
            ppso.PS.BytecodeLength = g_ps_panel_blob->GetBufferSize();
            phr = s->dev->CreateGraphicsPipelineState(&ppso, IID_PPV_ARGS(s->pso_panel.GetAddressOf()));
        }
        if (FAILED(phr)) {
            s->pso_panel.Reset();
            s->root_panel.Reset();
            log_w("[VIPLE-PALVR-PANEL] panel pipeline creation failed hr=0x%08lX", static_cast<unsigned long>(phr));
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
    rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_hd.NumDescriptors = PALVR_TEX_COUNT;
    rtv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    hr = s->dev->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(s->rtv_heap.GetAddressOf()));
    if (FAILED(hr)) {
        log_w("RTV heap creation failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{};
    srv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_hd.NumDescriptors = PALVR_TEX_COUNT;
    srv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = s->dev->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(s->srv_heap.GetAddressOf()));
    if (FAILED(hr)) {
        log_w("SRV heap creation failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    s->rtv_inc = s->dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s->srv_inc = s->dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = s->rtv_heap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipSlice = 0;
        s->dev->CreateRenderTargetView(s->tex[i].Get(), &rd, rtv);
        rtv.ptr += s->rtv_inc;
    }
    s->pso_ok = true;
    return true;
}

void remember_present_queue(IDXGISwapChain* swap, ID3D12CommandQueue* queue) {
    if (swap == nullptr || queue == nullptr || !g_running.load(std::memory_order_acquire)) {
        return;
    }
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    bool log_capture = false;
    {
        std::lock_guard<std::mutex> lock(g_present_mu);
        for (uint32_t i = 0; i < kPresentQueueNotes; ++i) {
            if (g_present_notes[i].swap == swap) {
                g_present_notes[i].queue = queue;
                g_present_queue_seen.store(true, std::memory_order_release);
                return;
            }
        }
        PresentQueueNote* slot = nullptr;
        for (uint32_t i = 0; i < kPresentQueueNotes; ++i) {
            if (g_present_notes[i].swap == nullptr) {
                slot = &g_present_notes[i];
                break;
            }
        }
        if (slot == nullptr) {
            slot = &g_present_notes[g_present_note_next];
            g_present_note_next = (g_present_note_next + 1u) % kPresentQueueNotes;
        }
        slot->swap = swap;
        slot->queue = queue;
        if (!g_present_queue_seen.exchange(true, std::memory_order_acq_rel)) {
            log_capture = true;
        }
    }
    if (log_capture) {
        log_i("present queue captured");
    }
}

ID3D12CommandQueue* lookup_present_queue(IDXGISwapChain* swap) {
    if (swap == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_present_mu);
    for (uint32_t i = 0; i < kPresentQueueNotes; ++i) {
        if (g_present_notes[i].swap == swap) {
            return g_present_notes[i].queue;
        }
    }
    return nullptr;
}

void execute_lists(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* list) {
    ID3D12CommandList* raw = list;
    ID3D12CommandList* lists[1] = {raw};
    palvr_unhooked_execute_fn fn = g_execute.load(std::memory_order_acquire);
    if (fn != nullptr) {
        fn(queue, 1, lists);
    } else {
        // 掛勾還沒裝好時走虛擬表。掛勾會再進來，但我們的 list 不是 NGX 那張，Note 會直接返回。
        queue->ExecuteCommandLists(1, lists);
    }
}

// §PALVR-PANEL：host 有 Streamline 時，載入畫面最前段遊戲直接畫進原生 swapchain，palvr 不能在上面合成，
// 全尺寸畫面會跨兩眼。palvr 開著介面縮放（hud_mode=3、hud_scale>0）而且它的 final 序號（遊戲側 bb 交出去的次數）
// 連續 kPanelStill 個 Present 沒有前進＝遊戲沒在用遊戲側 bb → 這張整個當選單，縮成正前方的平面。
// palvr 沒載入、沒有匯出、沒開縮放、或還沒有兩眼視野時一律照舊複製。
using PFN_palvr_hud_panel_query = int(__cdecl*)(float*, float*, long*);
constexpr uint32_t kPanelStill = 8u;
PFN_palvr_hud_panel_query g_panel_query = nullptr;
long g_panel_last_serial = -1;
uint32_t g_panel_still = 0;
bool g_panel_on = false;
uint64_t g_panel_frames = 0;

bool panel_wanted(uint32_t bw, uint32_t bh, float out[12]) {
    if (g_panel_query == nullptr) {
        HMODULE m = GetModuleHandleW(L"palvr.dll");
        if (m == nullptr) {
            return false;
        }
        g_panel_query = reinterpret_cast<PFN_palvr_hud_panel_query>(GetProcAddress(m, "palvr_hud_panel_query"));
        if (g_panel_query == nullptr) {
            return false;
        }
    }
    float deg = 0.0f;
    float depth = 2.0f;
    long serial = 0;
    const int on = g_panel_query(&deg, &depth, &serial);
    if (serial != g_panel_last_serial) {
        g_panel_last_serial = serial;
        g_panel_still = 0;
    } else if (g_panel_still < 0xFFFFFFFFu) {
        ++g_panel_still;
    }
    bool want = on != 0 && g_panel_still >= kPanelStill && deg > 0.0f && deg < 89.0f && depth > 0.0f &&
                g_saved.has && bw > 0u && bh > 0u;
    if (want) {
        const float* l = g_saved.fov[0];
        const float* r = g_saved.fov[1];
        const float tl[4] = {-l[0], l[1], l[2], -l[3]};
        const float tr[4] = {-r[0], r[1], r[2], -r[3]};
        for (int k = 0; k < 4; ++k) {
            if (!(tl[k] > 0.0f) || !(tr[k] > 0.0f) || !std::isfinite(tl[k]) || !std::isfinite(tr[k])) {
                want = false;
            }
        }
        if (want) {
            const float qx = std::tan(deg * 3.14159265f / 180.0f);
            const float qy = qx * static_cast<float>(bh) / static_cast<float>(bw);
            const float ipd = (std::isfinite(g_saved.ipd) && g_saved.ipd > 0.03f && g_saved.ipd < 0.09f) ? g_saved.ipd : 0.063f;
            for (int k = 0; k < 4; ++k) {
                out[k] = tl[k];
                out[4 + k] = tr[k];
            }
            out[8] = qx;
            out[9] = qy;
            out[10] = ipd * 0.5f / depth;
            out[11] = 0.0f;
        }
    }
    if (want != g_panel_on) {
        g_panel_on = want;
        log_i("[VIPLE-PALVR-PANEL] %s (serial=%ld still=%u deg=%.0f frames_so_far=%llu)", want ? "on" : "off", serial,
              static_cast<unsigned>(g_panel_still), static_cast<double>(deg),
              static_cast<unsigned long long>(g_panel_frames));
    }
    if (want) {
        ++g_panel_frames;
    }
    return want;
}

bool record_frame(
    Session* s,
    ID3D12CommandQueue* queue,
    ID3D12Resource* back,
    uint32_t slot,
    XferPlan plan,
    uint32_t width,
    uint32_t height,
    uint64_t fence_value,
    const float* panel_cb = nullptr) {
    // slot_fence 是這張貼圖上一份 command list 在自己的 fence 與 shared 上 Signal 的值。
    // 兩邊都到才可重設 allocator。只看 consumed 時，D3D11 那側可以先 Signal，
    // 這份 command list 還在 GPU 上就被 Reset。
    if (s->slot_fence[slot] != 0ull) {
        if (!s->slot_own[slot] || !s->consumed) {
            return false;
        }
        const uint64_t own_done = s->slot_own[slot]->GetCompletedValue();
        const uint64_t cons_done = s->consumed->GetCompletedValue();
        if (own_done == ~0ull || cons_done == ~0ull) {
            return false;
        }
        if (own_done < s->slot_fence[slot] || cons_done < s->slot_fence[slot]) {
            return false;
        }
    }
    HRESULT hr = s->alloc[slot]->Reset();
    if (SUCCEEDED(hr)) {
        hr = s->list[slot]->Reset(s->alloc[slot].Get(), nullptr);
    }
    if (FAILED(hr)) {
        log_w("command allocator reset failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    ID3D12GraphicsCommandList* cl = s->list[slot].Get();
    ID3D12Resource* dst = s->tex[slot].Get();
    const D3D12_RESOURCE_STATES bb_src =
        (plan.kind == XferKind::Copy) ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES dst_use =
        (plan.kind == XferKind::Copy) ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_RENDER_TARGET;

    // StateBefore 假設 backbuffer 已經是 PRESENT。呼叫端若走別條 queue，要先讓這條 queue
    // Wait 完那條：barrier 不會等另一條 queue，沒等就會讀到清成黑色的內容，fence 卻先到值。
    D3D12_RESOURCE_BARRIER begin[2] = {
        transition(back, D3D12_RESOURCE_STATE_PRESENT, bb_src),
        transition(dst, D3D12_RESOURCE_STATE_COMMON, dst_use),
    };
    cl->ResourceBarrier(2, begin);

    if (plan.kind == XferKind::Copy) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = back;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = dst;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_loc.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src, nullptr);
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = plan.srv;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = s->srv_heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(slot) * s->srv_inc;
        s->dev->CreateShaderResourceView(back, &sd, cpu);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = s->srv_heap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<UINT64>(slot) * s->srv_inc;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = s->rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(slot) * s->rtv_inc;

        ID3D12DescriptorHeap* heaps[1] = {s->srv_heap.Get()};
        const bool panel = (panel_cb != nullptr && s->pso_panel && s->root_panel);
        cl->SetGraphicsRootSignature(panel ? s->root_panel.Get() : s->root.Get());
        cl->SetPipelineState(panel ? s->pso_panel.Get() : s->pso.Get());
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetGraphicsRootDescriptorTable(0, gpu);
        if (panel) {
            cl->SetGraphicsRoot32BitConstants(1, 12, panel_cb, 0);
        }
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{};
        vp.Width = static_cast<float>(width);
        vp.Height = static_cast<float>(height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        D3D12_RECT sc{};
        sc.right = static_cast<LONG>(width);
        sc.bottom = static_cast<LONG>(height);
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->DrawInstanced(3, 1, 0, 0);
    }

    D3D12_RESOURCE_BARRIER end[2] = {
        transition(back, bb_src, D3D12_RESOURCE_STATE_PRESENT),
        transition(dst, dst_use, D3D12_RESOURCE_STATE_COMMON),
    };
    cl->ResourceBarrier(2, end);
    hr = cl->Close();
    if (FAILED(hr)) {
        log_w("command list close failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    execute_lists(queue, cl);
    hr = queue->Signal(s->shared.Get(), fence_value);
    if (SUCCEEDED(hr) && s->slot_own[slot]) {
        hr = queue->Signal(s->slot_own[slot].Get(), fence_value);
    }
    if (FAILED(hr)) {
        log_w("queue Signal failed hr=0x%08lX", static_cast<unsigned long>(hr));
        // list 已經提交。這張 allocator 不能重設。拆場等自己的 fence，沒到就洩漏。
        s->slot_fence[slot] = fence_value;
        return false;
    }
    s->slot_fence[slot] = fence_value;
    return true;
}

void publish_frame(Session* s, const palvr_frame_desc_t& desc) {
    palvr_shm_t* shm = s->shm();
    if (shm == nullptr) {
        return;
    }
    palvr_frame_desc_t* slot = &shm->frames.slot[desc.frame_seq % PALVR_FRAME_SLOTS];
    const uint64_t cur = palvr_load_acquire_u64(&slot->seq);
    const uint64_t odd = (cur & 1ull) ? cur : (cur + 1ull);
    palvr_seq_write_begin(&slot->seq, odd);
    std::memcpy(
        reinterpret_cast<char*>(slot) + sizeof(uint64_t),
        reinterpret_cast<const char*>(&desc) + sizeof(uint64_t),
        sizeof(desc) - sizeof(uint64_t));
    palvr_store_release_u64(&slot->seq, odd + 1ull);
    palvr_store_release_u64(&shm->frames.write_index, desc.frame_seq);
    if (s->evt_frame != nullptr) {
        SetEvent(s->evt_frame);
    }
}

int pick_slot(Session* s) {
    if (!s->consumed) {
        return -1;
    }
    const uint64_t cons_done = s->consumed->GetCompletedValue();
    if (cons_done == ~0ull) {
        return -2;
    }
    for (uint32_t n = 0; n < PALVR_TEX_COUNT; ++n) {
        const uint32_t idx = (s->cursor + n) % PALVR_TEX_COUNT;
        const uint64_t need = s->slot_fence[idx];
        if (need != 0ull) {
            if (!s->slot_own[idx]) {
                return -1;
            }
            const uint64_t own_done = s->slot_own[idx]->GetCompletedValue();
            if (own_done == ~0ull) {
                return -2;
            }
            if (own_done < need || cons_done < need) {
                continue;
            }
        }
        s->cursor = (idx + 1u) % PALVR_TEX_COUNT;
        return static_cast<int>(idx);
    }
    return -1;
}

std::atomic<bool> g_next_repeated{false};  // 見 palvr_submit_set_repeated

bool queue_on_device(ID3D12CommandQueue* queue, ID3D12Device* device) {
    if (queue == nullptr || device == nullptr) {
        return false;
    }
    ComPtr<ID3D12Device> got;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(got.GetAddressOf()))) || got.Get() != device) {
        return false;
    }
    return true;
}

// 滿了不淘汰：被淘汰的 fence 可能還被 present queue 的 Wait 拿著。退回最後一條 queue。
XqSlot* xq_prepare(ID3D12CommandQueue* queue, ID3D12Device* device) {
    XqSlot* empty = nullptr;
    for (uint32_t i = 0; i < kXqSlots; ++i) {
        if (g_xq[i].queue == queue && g_xq[i].fence) {
            if (g_xq[i].device == device) {
                return &g_xq[i];
            }
            // 同一個指標換了 device。舊 fence 留給還沒跑完的 Wait，不 Release。
            g_xq[i].fence.Detach();
            g_xq[i].queue = nullptr;
            g_xq[i].device = nullptr;
            g_xq[i].next_value = 0;
            empty = &g_xq[i];
            break;
        }
        if (empty == nullptr && g_xq[i].queue == nullptr) {
            empty = &g_xq[i];
        }
    }
    if (empty == nullptr) {
        if (!g_xq_full_logged) {
            g_xq_full_logged = true;
            log_w("cross-queue fence table full; using last direct queue");
        }
        return nullptr;
    }
    const HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(empty->fence.GetAddressOf()));
    if (FAILED(hr) || !empty->fence) {
        empty->fence.Reset();
        empty->queue = nullptr;
        empty->device = nullptr;
        empty->next_value = 0;
        if (!g_xq_create_logged) {
            g_xq_create_logged = true;
            log_w("cross-queue fence create failed hr=0x%08lX; using last direct queue",
                  static_cast<unsigned long>(hr));
        }
        return nullptr;
    }
    empty->queue = queue;
    empty->device = device;
    empty->next_value = 1;
    return empty;
}

// producer Signal、present queue Wait。兩邊都只是排隊，CPU 不等。
// Signal 排在 producer 進 Present 之前就提交的工作後面。那些工作不會等我們現在才排的 Wait，
// 也不會等這次 Present 才 Signal 的值：幀延遲等的是更早的 Present，那份工作已經在 present queue 上、
// 排在這個 Wait 前面。所以不會跟 present queue 形成環。同一條 queue 不用插，提交順序就夠了。
// 只等呼叫當下的最後一條，不追進 Present 之後才提交的 queue（那份工作可能在等這次 Present）。
bool join_producer(Session* s, ID3D12CommandQueue* producer, ID3D12CommandQueue* present_q) {
    if (s == nullptr || !s->dev || producer == nullptr || present_q == nullptr || producer == present_q) {
        return false;
    }
    if (!queue_on_device(producer, s->dev.Get()) || !queue_on_device(present_q, s->dev.Get())) {
        if (!g_xq_dev_logged) {
            g_xq_dev_logged = true;
            log_w("cross-queue wait skipped; queue device mismatch; using last direct queue");
        }
        return false;
    }
    XqSlot* slot = xq_prepare(producer, s->dev.Get());
    if (slot == nullptr || !slot->fence) {
        return false;
    }
    // 只往上加。Signal 失敗也不退回：退回會讓下一次 Wait 等到一個已經完成的舊值。
    const uint64_t value = slot->next_value++;
    const HRESULT signal_hr = producer->Signal(slot->fence.Get(), value);
    if (FAILED(signal_hr)) {
        if (!g_xq_op_logged) {
            g_xq_op_logged = true;
            log_w("cross-queue signal failed hr=0x%08lX; using last direct queue",
                  static_cast<unsigned long>(signal_hr));
        }
        return false;
    }
    const HRESULT wait_hr = present_q->Wait(slot->fence.Get(), value);
    if (FAILED(wait_hr)) {
        if (!g_xq_op_logged) {
            g_xq_op_logged = true;
            log_w("cross-queue wait failed hr=0x%08lX; using last direct queue",
                  static_cast<unsigned long>(wait_hr));
        }
        return false;
    }
    if (!g_xq_armed_logged) {
        g_xq_armed_logged = true;
        log_i("cross-queue wait active");
    }
    return true;
}

void present_locked(Session* s, IDXGISwapChain* swap, uint64_t engine_frame_seq) {
    const int64_t now = qpc_now();
    // 描述符帶的是上一筆 Present 寫進 palvr 的姿態。這一筆要等引擎下一幀才讀得到。
    palvr_frame_desc_t posed{};
    fill_desc_pose(&posed);
    const bool pose_none = (posed.flags & PALVR_FRM_POSE_NONE) != 0;
    const uint32_t desc_sample = posed.sample_id;
    const int64_t desc_applied = posed.pose_applied_ticks;

    palvr_pose_slot_t latest{};
    if (read_latest_pose(s->shm(), &latest)) {
        write_pvr_pose(latest, latest.sample_id);
        store_saved(latest, now);
    }

    if (s->dev && s->dev->GetDeviceRemovedReason() != S_OK) {
        log_w("device removed");
        heartbeat(s, now);
        request_reset();
        return;
    }
    if (g_primary_w != s->eye_w * 2u || g_primary_h != s->eye_h) {
        log_i("backbuffer size changed to %ux%u; rehandshaking",
              static_cast<unsigned>(g_primary_w),
              static_cast<unsigned>(g_primary_h));
        heartbeat(s, now);
        request_reset();
        return;
    }

    ComPtr<ID3D12Resource> back;
    UINT bb_index = 0;
    ComPtr<IDXGISwapChain3> sc3;
    if (SUCCEEDED(swap->QueryInterface(IID_PPV_ARGS(sc3.GetAddressOf()))) && sc3) {
        bb_index = sc3->GetCurrentBackBufferIndex();
    }
    if (FAILED(swap->GetBuffer(bb_index, IID_PPV_ARGS(back.GetAddressOf()))) || !back) {
        log_w("GetBuffer failed");
        request_reset();
        return;
    }
    const D3D12_RESOURCE_DESC bd = back->GetDesc();
    const uint32_t bw = static_cast<uint32_t>(bd.Width);
    const uint32_t bh = bd.Height;
    if (bw != s->eye_w * 2u || bh != s->eye_h) {
        log_i("backbuffer resource %ux%u != session; rehandshaking", bw, bh);
        request_reset();
        return;
    }

    s->last_fmt = static_cast<uint32_t>(bd.Format);
    XferPlan plan = classify_format(bd.Format);
    if (bd.SampleDesc.Count != 1u) {
        s->last_path = "skip";
        if (!g_msaa_logged) {
            g_msaa_logged = true;
            log_w("MSAA backbuffer samples=%u; frame not submitted", static_cast<unsigned>(bd.SampleDesc.Count));
        }
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }
    if (plan.kind == XferKind::Ps && !s->pso_ok) {
        s->last_path = "skip";
        if (!g_shader_logged) {
            g_shader_logged = true;
            log_w("pixel shader unavailable; non-BGRA frame not submitted");
        }
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }
    if (plan.kind == XferKind::Skip) {
        s->last_path = "skip";
        if (!fmt_logged(s->last_fmt)) {
            log_w("unsupported backbuffer format=%u; frame not submitted", static_cast<unsigned>(s->last_fmt));
        }
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }
    s->last_path = (plan.kind == XferKind::Copy) ? "copy" : "ps";

    // 預設在 present queue 上複製。它若不是最後一條 DIRECT queue，先等那一條再錄 command list。
    // 沒等的那一版（palvr_submit_pq.txt）會在 PRESENT 狀態還沒交接到這條 queue 時做 barrier，畫面全黑，
    // shared fence 卻立刻到值。lastq 檔退回舊行為：只在最後一條上複製，不插入 Wait。
    ID3D12CommandQueue* const present_q = lookup_present_queue(swap);
    ID3D12CommandQueue* last_q = g_queue.load(std::memory_order_acquire);
    const bool last_only = g_use_last_queue.load(std::memory_order_acquire);
    // 還沒有任何 DIRECT 提交就不要猜 present queue。跟以前一樣這幀不送。
    ID3D12CommandQueue* queue = last_q;
    if (!last_only && last_q != nullptr && present_q != nullptr) {
        queue = present_q;
    } else if (!last_only && present_q == nullptr && last_q != nullptr && !g_pq_missing_logged) {
        g_pq_missing_logged = true;
        log_w("present queue unknown; using last direct queue");
    }
    if (queue == nullptr) {
        if (!g_no_queue_logged) {
            g_no_queue_logged = true;
            log_w("no DIRECT queue yet; frame not submitted");
        }
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }

    const int slot = pick_slot(s);
    if (slot == -2) {
        const bool consumed_lost = s->consumed && s->consumed->GetCompletedValue() == ~0ull;
        log_w("%s fence device lost", consumed_lost ? "consumed" : "own");
        request_reset();
        return;
    }
    if (slot < 0) {
        s->noslot += 1ull;
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }

    // 空貼圖的幀不插 Wait。這裡才重讀最後一條 queue，而且只等這一筆。
    if (!last_only && present_q != nullptr) {
        last_q = g_queue.load(std::memory_order_acquire);
        if (last_q == nullptr) {
            queue = nullptr;
        } else if (last_q != present_q) {
            if (join_producer(s, last_q, present_q)) {
                queue = present_q;
                g_xq_wait += 1u;
            } else {
                queue = last_q;
            }
        } else {
            queue = present_q;
        }
    }
    if (queue == nullptr) {
        if (!g_no_queue_logged) {
            g_no_queue_logged = true;
            log_w("no DIRECT queue yet; frame not submitted");
        }
        heartbeat(s, now);
        maybe_summary(s, now, desc_sample, desc_applied, pose_none);
        return;
    }
    if (present_q != nullptr && queue != present_q) {
        static uint64_t s_pq_mismatch = 0;
        if ((s_pq_mismatch++ % 600u) == 0u) {
            log_w("copy queue is not the present queue (count=%llu); copying anyway",
                  static_cast<unsigned long long>(s_pq_mismatch));
        }
    }

    const uint64_t next_seq = s->frame_seq + 1ull;
    float panel_cb[12];
    const bool panel = (plan.kind == XferKind::Ps) && panel_wanted(bw, bh, panel_cb);
    if (!record_frame(s, queue, back.Get(), static_cast<uint32_t>(slot), plan, bw, bh, next_seq,
                      panel ? panel_cb : nullptr)) {
        request_reset();
        return;
    }
    g_pq_copies += 1u;
    if (present_q != nullptr && queue == present_q) {
        g_pq_match += 1u;
    }

    palvr_frame_desc_t desc = posed;
    desc.frame_seq = next_seq;
    desc.generation = s->generation;
    desc.fence_value = next_seq;
    desc.tex_idx = static_cast<uint32_t>(slot);
    desc.eye_w = s->eye_w;
    desc.eye_h = s->eye_h;
    // gpu_done_ticks 必須非 0，否則 server 把這一幀當無效、也不 Signal consumed。
    // 這裡填的是發布當下的 QPC，不是自己等到 fence 完成的時間。server 會等
    // shared fence（複製之後、同一條 queue 上 Signal）才讀像素。
    // 跨 queue 時，present queue 已經先 Wait 過最後一條 queue，這份複製才開始。
    desc.present_ticks = now;
    desc.gpu_done_ticks = now;
    desc.engine_frame_seq = engine_frame_seq;
    if (g_next_repeated.load(std::memory_order_relaxed)) {
        desc.flags |= PALVR_FRM_REPEATED;
    }
    publish_frame(s, desc);
    s->frame_seq = next_seq;
    s->last_sample = desc.sample_id;
    heartbeat(s, now);
    maybe_summary(s, now, desc.sample_id, desc.pose_applied_ticks, (desc.flags & PALVR_FRM_POSE_NONE) != 0);
}

void note_swapchain_locked(IDXGISwapChain* swap) {
    if (swap == nullptr) {
        return;
    }
    ComPtr<ID3D12Device> dev;
    if (FAILED(swap->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) {
        ID3D12CommandQueue* q = g_queue.load(std::memory_order_acquire);
        if (q != nullptr) {
            q->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()));
        }
    }
    if (dev) {
        ID3D12Device* fresh = dev.Get();
        if (g_device != fresh) {
            fresh->AddRef();
            ID3D12Device* old = g_device;
            g_device = fresh;
            if (old != nullptr) {
                old->Release();
                request_reset();
            }
        }
    }

    uint32_t w = 0;
    uint32_t h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    UINT samples = 1;
    ComPtr<IDXGISwapChain1> sc1;
    if (SUCCEEDED(swap->QueryInterface(IID_PPV_ARGS(sc1.GetAddressOf()))) && sc1) {
        DXGI_SWAP_CHAIN_DESC1 d1{};
        if (SUCCEEDED(sc1->GetDesc1(&d1))) {
            w = d1.Width;
            h = d1.Height;
            fmt = d1.Format;
            samples = d1.SampleDesc.Count;
        }
    }
    if (w == 0 || h == 0) {
        ComPtr<ID3D12Resource> bb;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf()))) && bb) {
            const D3D12_RESOURCE_DESC rd = bb->GetDesc();
            w = static_cast<uint32_t>(rd.Width);
            h = rd.Height;
            fmt = rd.Format;
            samples = rd.SampleDesc.Count;
        }
    }
    if (w == 0 || h == 0 || (w % 2u) != 0u) {
        return;
    }
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (g_primary == nullptr) {
        g_primary = swap;
        g_primary_w = w;
        g_primary_h = h;
        g_primary_fmt = fmt;
        g_primary_samples = samples;
        g_primary_pixels = pixels;
        wake_bg();
        return;
    }
    if (swap == g_primary) {
        g_primary_fmt = fmt;
        g_primary_samples = samples;
        if (w != g_primary_w || h != g_primary_h) {
            g_primary_w = w;
            g_primary_h = h;
            g_primary_pixels = pixels;
            request_reset();
        }
        return;
    }
    if (pixels > g_primary_pixels) {
        g_primary = swap;
        g_primary_w = w;
        g_primary_h = h;
        g_primary_fmt = fmt;
        g_primary_samples = samples;
        g_primary_pixels = pixels;
        request_reset();
    }
}

Snap read_snap_locked() {
    Snap s;
    if (g_device != nullptr) {
        g_device->AddRef();
        s.device.Attach(g_device);
    }
    s.width = g_primary_w;
    s.height = g_primary_h;
    s.format = g_primary_fmt;
    s.samples = g_primary_samples;
    const uint32_t eye_w = s.width / 2u;
    s.ready = s.device.Get() != nullptr && eye_w > 0u && eye_w <= kMaxEye && s.height > 0u && s.height <= kMaxEye &&
              (s.width % 2u) == 0u && g_queue.load(std::memory_order_acquire) != nullptr;
    return s;
}

struct Ov {
    OVERLAPPED o;
    HANDLE ev;
    Ov() : o{}, ev(nullptr) {
        ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        o.hEvent = ev;
    }
    ~Ov() {
        if (ev != nullptr) {
            CloseHandle(ev);
            ev = nullptr;
        }
    }
    void reset() {
        if (ev != nullptr) {
            ResetEvent(ev);
        }
        o.Internal = 0;
        o.InternalHigh = 0;
        o.Offset = 0;
        o.OffsetHigh = 0;
        o.hEvent = ev;
    }
    Ov(const Ov&) = delete;
    Ov& operator=(const Ov&) = delete;
};

bool wait_io(HANDLE pipe, Ov& ov, HANDLE extra, DWORD timeout_ms, bool already_pending) {
    if (!already_pending) {
        return true;
    }
    HANDLE hs[3];
    DWORD n = 0;
    if (g_stop != nullptr) {
        hs[n++] = g_stop;
    }
    if (extra != nullptr) {
        hs[n++] = extra;
    }
    hs[n++] = ov.ev;
    const DWORD w = WaitForMultipleObjects(n, hs, FALSE, timeout_ms);
    const DWORD io_index = n - 1u;
    if (w == WAIT_OBJECT_0 + io_index) {
        return true;
    }
    CancelIoEx(pipe, &ov.o);
    DWORD dummy = 0;
    GetOverlappedResult(pipe, &ov.o, &dummy, TRUE);
    return false;
}

bool write_all(HANDLE pipe, Ov& ov, const void* data, DWORD n, DWORD timeout_ms) {
    ov.reset();
    DWORD wrote = 0;
    const BOOL ok = WriteFile(pipe, data, n, &wrote, &ov.o);
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        return false;
    }
    if (!wait_io(pipe, ov, nullptr, timeout_ms, !ok)) {
        return false;
    }
    DWORD got = 0;
    if (!GetOverlappedResult(pipe, &ov.o, &got, FALSE)) {
        return false;
    }
    return got == n;
}

bool read_msg(HANDLE pipe, Ov& ov, void* buf, DWORD cap, DWORD& out_n, DWORD timeout_ms) {
    ov.reset();
    out_n = 0;
    const BOOL ok = ReadFile(pipe, buf, cap, &out_n, &ov.o);
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        return false;
    }
    if (!wait_io(pipe, ov, nullptr, timeout_ms, !ok)) {
        return false;
    }
    if (!GetOverlappedResult(pipe, &ov.o, &out_n, FALSE)) {
        return false;
    }
    return out_n >= sizeof(palvr_msg_hdr_t);
}

void fill_hdr(palvr_msg_hdr_t& hdr, uint16_t type, uint32_t size, uint32_t seq) {
    hdr.magic = PALVR_MAGIC_PIPE;
    hdr.type = type;
    hdr.flags = 0;
    hdr.size = size;
    hdr.seq = seq;
}

bool send_bye(HANDLE pipe, Ov& ov, uint32_t reason, uint32_t& seq) {
    palvr_bye_t bye{};
    fill_hdr(bye.hdr, PALVR_MSG_BYE, static_cast<uint32_t>(sizeof(bye)), ++seq);
    bye.reason = reason;
    return write_all(pipe, ov, &bye, static_cast<DWORD>(sizeof(bye)), kWatchSliceMs);
}

void close_handle_value(uint64_t value) {
    if (!plausible_handle(value)) {
        return;
    }
    CloseHandle(as_handle(value));
}

bool header_ok(const uint8_t* buf, DWORD n, palvr_msg_hdr_t& hdr) {
    if (n < sizeof(hdr)) {
        return false;
    }
    std::memcpy(&hdr, buf, sizeof(hdr));
    return hdr.magic == PALVR_MAGIC_PIPE && hdr.flags == 0 && hdr.size == n && n <= PALVR_PIPE_MAX_MSG;
}

void log_connect_fail(DWORD err, DWORD session) {
    const int64_t now = qpc_now();
    const int64_t next = g_next_fail_log_qpc;
    if (next != 0 && now < next) {
        return;
    }
    const int64_t freq = qpf();
    g_next_fail_log_qpc = now + freq * kConnectLogIntervalMs / 1000;
    log_w("pipe connect failed err=%lu session=%lu",
          static_cast<unsigned long>(err),
          static_cast<unsigned long>(session));
}

HANDLE connect_pipe(DWORD session) {
    wchar_t prefix[64]{};
    if (MultiByteToWideChar(CP_UTF8, 0, PALVR_PIPE_NAME_PREFIX, -1, prefix, 64) <= 0) {
        return nullptr;
    }
    wchar_t name[128]{};
    std::swprintf(name, 128, L"%s%lu", prefix, static_cast<unsigned long>(session));
    HANDLE pipe = CreateFileW(
        name,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        log_connect_fail(GetLastError(), session);
        return nullptr;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
        log_connect_fail(GetLastError(), session);
        CloseHandle(pipe);
        return nullptr;
    }
    g_next_fail_log_qpc = 0;
    return pipe;
}

bool map_pose() {
    if (g_pose != nullptr) {
        return true;
    }
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kPvrPoseName);
    if (mapping == nullptr) {
        mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            kPvrStructSize,
            kPvrPoseName);
    }
    if (mapping == nullptr) {
        log_w("pose mapping create failed err=%lu", static_cast<unsigned long>(GetLastError()));
        return false;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kPvrStructSize);
    if (view == nullptr) {
        log_w("pose mapping view failed err=%lu", static_cast<unsigned long>(GetLastError()));
        CloseHandle(mapping);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_pose_mapping = mapping;
        g_pose = static_cast<pvr_pose_v1_t*>(view);
        g_pose_accept = true;
    }
    log_i("pose mapping ready");
    return true;
}

void unmap_pose() {
    wait_inflight();
    std::lock_guard<std::mutex> lock(g_mu);
    g_pose_accept = false;
    if (g_pose != nullptr) {
        UnmapViewOfFile(g_pose);
        g_pose = nullptr;
    }
    if (g_pose_mapping != nullptr) {
        CloseHandle(g_pose_mapping);
        g_pose_mapping = nullptr;
    }
}

// 這張貼圖自己的 fence 已經到 slot_fence。裝置遺失（~0）不算完成：
// 那時去 Release 共享貼圖，server 已排隊的複製一樣等不到。
bool slot_own_reached(Session* s, uint32_t index) {
    if (s->slot_fence[index] == 0ull) {
        return true;
    }
    if (!s->slot_own[index]) {
        return false;
    }
    const uint64_t done = s->slot_own[index]->GetCompletedValue();
    if (done == ~0ull) {
        return false;
    }
    return done >= s->slot_fence[index];
}

// 回傳 true 才可以 Release。false：GPU 可能還在用，呼叫端要洩漏，不要補 Signal。
// 在別條 queue 上把 own fence 往上 Signal 不會把卡在原 queue 的 command list 做完，
// 共享貼圖也回不到 COMMON，server 的 CopyResource 會一直等。
bool wait_own_fence(Session* s) {
    if (s == nullptr) {
        return true;
    }
    bool busy = false;
    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        if (!slot_own_reached(s, i)) {
            busy = true;
            const uint64_t done = s->slot_own[i] ? s->slot_own[i]->GetCompletedValue() : 0ull;
            if (done == ~0ull) {
                log_w("in-flight copy fence device lost; leaking gpu objects");
                return false;
            }
        }
    }
    if (!busy) {
        return true;
    }
    if (s->fence_event == nullptr) {
        s->fence_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (s->fence_event == nullptr) {
        log_w("in-flight copy wait has no event; leaking gpu objects");
        return false;
    }
    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        if (slot_own_reached(s, i)) {
            continue;
        }
        if (!s->slot_own[i]) {
            log_w("in-flight copy wait missing own fence; leaking gpu objects");
            return false;
        }
        ResetEvent(s->fence_event);
        if (FAILED(s->slot_own[i]->SetEventOnCompletion(s->slot_fence[i], s->fence_event))) {
            log_w("in-flight copy wait arm failed; leaking gpu objects");
            return false;
        }
        s->fence_wait_pending = true;
        if (WaitForSingleObject(s->fence_event, kFenceWaitMs) != WAIT_OBJECT_0) {
            // 這次回呼還可能晚到。不要再 ResetEvent、不要關 handle、不要 Release fence。
            log_w("in-flight copy wait timed out; leaking gpu objects");
            return false;
        }
        s->fence_wait_pending = false;
        if (!slot_own_reached(s, i)) {
            log_w("in-flight copy wait woke early; leaking gpu objects");
            s->fence_wait_pending = true;
            return false;
        }
    }
    return true;
}

void retire_published() {
    std::unique_ptr<Session> dying;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        dying = std::move(g_session);
        g_saved = SavedPose{};
    }
    if (!dying) {
        return;
    }
    wait_inflight();
    if (!wait_own_fence(dying.get())) {
        dying->leak_gpu = true;
    }
    dying.reset();
    g_summary_qpc = 0;
    g_pq_match = 0;
    g_pq_copies = 0;
    g_xq_wait = 0;
}

bool open_shared(Session* s, const palvr_textures_t& tx) {
    // 失敗路徑把還沒關掉的 NT handle 收掉。成功打開的在下面逐一標記。
    struct Leftover {
        const palvr_textures_t* src;
        bool shared;
        bool consumed;
        bool armed;
        bool tex[PALVR_TEX_COUNT];
        explicit Leftover(const palvr_textures_t* in)
            : src(in), shared(false), consumed(false), armed(true) {
            for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
                tex[i] = false;
            }
        }
        ~Leftover() {
            if (!armed || src == nullptr) {
                return;
            }
            for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
                if (!tex[i]) {
                    close_handle_value(src->tex_handle[i]);
                }
            }
            if (!shared) {
                close_handle_value(src->shared_fence_handle);
            }
            if (!consumed) {
                close_handle_value(src->consumed_fence_handle);
            }
        }
    } leftover(&tx);

    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        if (!plausible_handle(tx.tex_handle[i])) {
            log_w("texture handle rejected");
            return false;
        }
        const HRESULT hr = s->dev->OpenSharedHandle(as_handle(tx.tex_handle[i]), IID_PPV_ARGS(s->tex[i].GetAddressOf()));
        CloseHandle(as_handle(tx.tex_handle[i]));
        leftover.tex[i] = true;
        if (FAILED(hr) || !s->tex[i]) {
            log_w("OpenSharedHandle texture failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        const D3D12_RESOURCE_DESC td = s->tex[i]->GetDesc();
        if (td.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            td.Width != static_cast<UINT64>(s->eye_w) * 2ull ||
            td.Height != s->eye_h ||
            td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            log_w("shared texture desc mismatch %ux%u fmt=%u",
                  static_cast<unsigned>(td.Width),
                  static_cast<unsigned>(td.Height),
                  static_cast<unsigned>(td.Format));
            return false;
        }
    }
    if (!plausible_handle(tx.shared_fence_handle) || !plausible_handle(tx.consumed_fence_handle)) {
        log_w("fence handle rejected");
        return false;
    }
    HRESULT hr = s->dev->OpenSharedHandle(as_handle(tx.shared_fence_handle), IID_PPV_ARGS(s->shared.GetAddressOf()));
    CloseHandle(as_handle(tx.shared_fence_handle));
    leftover.shared = true;
    if (FAILED(hr)) {
        log_w("OpenSharedHandle shared fence failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    hr = s->dev->OpenSharedHandle(as_handle(tx.consumed_fence_handle), IID_PPV_ARGS(s->consumed.GetAddressOf()));
    CloseHandle(as_handle(tx.consumed_fence_handle));
    leftover.consumed = true;
    if (FAILED(hr)) {
        log_w("OpenSharedHandle consumed fence failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        hr = s->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(s->slot_own[i].GetAddressOf()));
        if (FAILED(hr)) {
            log_w("CreateFence failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
    }
    s->fence_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        hr = s->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(s->alloc[i].GetAddressOf()));
        if (FAILED(hr)) {
            log_w("CreateCommandAllocator failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        hr = s->dev->CreateCommandList(
            0,
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            s->alloc[i].Get(),
            nullptr,
            IID_PPV_ARGS(s->list[i].GetAddressOf()));
        if (FAILED(hr)) {
            log_w("CreateCommandList failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        if (FAILED(s->list[i]->Close())) {
            log_w("initial command list close failed");
            return false;
        }
    }
    if (g_shader_ok && !create_pso(s)) {
        log_w("shader path unavailable; BGRA copy path still used");
    }
    leftover.armed = false;
    return true;
}

std::unique_ptr<Session> handshake(HANDLE pipe, const Snap& snap) {
    Ov wov;
    Ov rov;
    if (wov.ev == nullptr || rov.ev == nullptr) {
        log_e("overlapped event create failed");
        return nullptr;
    }
    if (!snap.device) {
        log_w("hello skipped; device missing");
        return nullptr;
    }
    const uint32_t eye_w = snap.width / 2u;
    const uint32_t eye_h = snap.height;
    const LUID luid = snap.device->GetAdapterLuid();

    uint32_t seq = 0;
    palvr_hello_t hello{};
    fill_hdr(hello.hdr, PALVR_MSG_HELLO, static_cast<uint32_t>(sizeof(hello)), ++seq);
    hello.abi_version = PALVR_ABI_VERSION;
    hello.pid = GetCurrentProcessId();
    hello.eye_w = eye_w;
    hello.eye_h = eye_h;
    hello.dxgi_format = PALVR_DXGI_FORMAT_B8G8R8A8_UNORM;
    hello.adapter_luid_low = luid.LowPart;
    hello.adapter_luid_high = luid.HighPart;
    if (g_reset.load(std::memory_order_acquire) || !g_running.load(std::memory_order_acquire)) {
        return nullptr;
    }
    if (!write_all(pipe, wov, &hello, static_cast<DWORD>(sizeof(hello)), kHelloTimeoutMs)) {
        log_w("HELLO write failed err=%lu", static_cast<unsigned long>(GetLastError()));
        return nullptr;
    }
    log_i("hello eye=%ux%u format=87", eye_w, eye_h);

    alignas(8) uint8_t buf[PALVR_PIPE_MAX_MSG]{};
    DWORD n = 0;
    if (!read_msg(pipe, rov, buf, sizeof(buf), n, kHelloTimeoutMs)) {
        log_w("HELLO reply failed");
        return nullptr;
    }
    palvr_msg_hdr_t hdr{};
    if (!header_ok(buf, n, hdr)) {
        log_w("bad reply header");
        return nullptr;
    }
    if (hdr.type == PALVR_MSG_REJECT) {
        palvr_reject_t rej{};
        if (n >= sizeof(rej)) {
            std::memcpy(&rej, buf, sizeof(rej));
        }
        log_w("rejected reason=%u detail=%u", rej.reason, rej.detail);
        return nullptr;
    }
    if (hdr.type != PALVR_MSG_WELCOME || n != sizeof(palvr_welcome_t)) {
        log_w("expected WELCOME");
        return nullptr;
    }
    palvr_welcome_t welcome{};
    std::memcpy(&welcome, buf, sizeof(welcome));
    if (welcome.abi_version != PALVR_ABI_VERSION || welcome.generation == 0 ||
        welcome.clock_id != PALVR_CLOCK_QPC || welcome.tick_hz <= 0 ||
        welcome.section_size < sizeof(palvr_shm_t) || welcome.section_size > PALVR_SHM_SECTION_SIZE ||
        !plausible_handle(welcome.shm_handle) || !plausible_handle(welcome.evt_pose_handle) ||
        !plausible_handle(welcome.evt_frame_handle)) {
        log_w("WELCOME rejected abi=%u clock=%u", welcome.abi_version, welcome.clock_id);
        close_handle_value(welcome.shm_handle);
        close_handle_value(welcome.evt_pose_handle);
        close_handle_value(welcome.evt_frame_handle);
        return nullptr;
    }
    if (welcome.tick_hz != qpf()) {
        log_i("server tick_hz=%lld local=%lld",
              static_cast<long long>(welcome.tick_hz),
              static_cast<long long>(qpf()));
    }

    auto session = std::make_unique<Session>();
    session->generation = welcome.generation;
    session->eye_w = eye_w;
    session->eye_h = eye_h;
    session->tick_hz = welcome.tick_hz;
    session->section = as_handle(welcome.shm_handle);
    session->evt_pose = as_handle(welcome.evt_pose_handle);
    session->evt_frame = as_handle(welcome.evt_frame_handle);
    session->view = MapViewOfFile(session->section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, welcome.section_size);
    if (session->view == nullptr) {
        log_w("MapViewOfFile failed err=%lu", static_cast<unsigned long>(GetLastError()));
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(session->view, &mbi, sizeof(mbi)) == 0 || mbi.RegionSize < sizeof(palvr_shm_t)) {
        log_w("shm region too small");
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    palvr_server_block_t srv{};
    std::memcpy(&srv, &session->shm()->server, sizeof(srv));
    if (srv.magic != PALVR_MAGIC_SHM || srv.abi_version != PALVR_ABI_VERSION ||
        srv.generation != welcome.generation || srv.eye_w != eye_w || srv.eye_h != eye_h ||
        srv.format != PALVR_DXGI_FORMAT_B8G8R8A8_UNORM || srv.tex_count != PALVR_TEX_COUNT ||
        srv.clock_id != PALVR_CLOCK_QPC || srv.tick_hz <= 0) {
        log_w("shm server block rejected magic=0x%08x abi=%u", srv.magic, srv.abi_version);
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }

    if (!read_msg(pipe, rov, buf, sizeof(buf), n, kTexturesTimeoutMs)) {
        log_w("TEXTURES read failed");
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    if (!header_ok(buf, n, hdr)) {
        log_w("bad TEXTURES header");
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    if (hdr.type == PALVR_MSG_BYE) {
        log_i("server bye before textures");
        return nullptr;
    }
    if (hdr.type != PALVR_MSG_TEXTURES || n != sizeof(palvr_textures_t)) {
        log_w("expected TEXTURES");
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    palvr_textures_t textures{};
    std::memcpy(&textures, buf, sizeof(textures));
    if (textures.generation != welcome.generation || textures.width != eye_w * 2u || textures.height != eye_h ||
        textures.dxgi_format != PALVR_DXGI_FORMAT_B8G8R8A8_UNORM || textures.tex_count != PALVR_TEX_COUNT) {
        log_w("texture description does not match hello");
        for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
            close_handle_value(textures.tex_handle[i]);
        }
        close_handle_value(textures.shared_fence_handle);
        close_handle_value(textures.consumed_fence_handle);
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    if (g_reset.load(std::memory_order_acquire) || !g_running.load(std::memory_order_acquire)) {
        for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
            close_handle_value(textures.tex_handle[i]);
        }
        close_handle_value(textures.shared_fence_handle);
        close_handle_value(textures.consumed_fence_handle);
        send_bye(pipe, wov, PALVR_BYE_RECONFIG, seq);
        return nullptr;
    }

    session->dev = snap.device;
    if (!open_shared(session.get(), textures)) {
        send_bye(pipe, wov, PALVR_BYE_DEVICE_LOST, seq);
        return nullptr;
    }

    session->shm()->writer.writer_pid = GetCurrentProcessId();
    palvr_store_release_u64(&session->shm()->writer.heartbeat_ticks, static_cast<uint64_t>(qpc_now()));

    palvr_ready_t ready{};
    fill_hdr(ready.hdr, PALVR_MSG_READY, static_cast<uint32_t>(sizeof(ready)), ++seq);
    ready.generation = welcome.generation;
    if (!write_all(pipe, wov, &ready, static_cast<DWORD>(sizeof(ready)), kReadyTimeoutMs)) {
        log_w("READY write failed");
        send_bye(pipe, wov, PALVR_BYE_PROTOCOL_ERROR, seq);
        return nullptr;
    }
    log_i("ready generation=%llu eye=%ux%u format=87",
          static_cast<unsigned long long>(welcome.generation),
          eye_w,
          eye_h);
    return session;
}

bool server_stale(Session* s) {
    palvr_shm_t* shm = s->shm();
    if (shm == nullptr) {
        return true;
    }
    const uint64_t hb = palvr_load_acquire_u64(&shm->server.heartbeat_ticks);
    if (hb == 0ull) {
        return false;
    }
    const int64_t now = qpc_now();
    return now - static_cast<int64_t>(hb) > qpf();
}

bool size_drifted(Session* s) {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_primary_w != s->eye_w * 2u || g_primary_h != s->eye_h;
}

void watch_session(HANDLE pipe, Session* s) {
    Ov rov;
    if (rov.ev == nullptr) {
        return;
    }
    alignas(8) uint8_t buf[PALVR_PIPE_MAX_MSG]{};
    bool pending = false;
    uint32_t seq = 3;
    const char* why = "pipe-broken";
    uint32_t bye = PALVR_BYE_NORMAL;
    bool send = false;
    for (;;) {
        if (!g_running.load(std::memory_order_acquire)) {
            why = "stop";
            bye = PALVR_BYE_NORMAL;
            send = true;
            break;
        }
        if (!pending) {
            rov.reset();
            DWORD got = 0;
            const BOOL ok = ReadFile(pipe, buf, sizeof(buf), &got, &rov.o);
            if (ok) {
                pending = false;
                palvr_msg_hdr_t hdr{};
                if (!header_ok(buf, got, hdr)) {
                    why = "protocol";
                    bye = PALVR_BYE_PROTOCOL_ERROR;
                    send = true;
                    break;
                }
                if (hdr.type == PALVR_MSG_BYE) {
                    why = "server-bye";
                    send = false;
                    break;
                }
                why = "unexpected-msg";
                bye = PALVR_BYE_PROTOCOL_ERROR;
                send = true;
                break;
            }
            if (GetLastError() != ERROR_IO_PENDING) {
                why = "pipe-disconnected";
                send = false;
                break;
            }
            pending = true;
        }
        HANDLE hs[3] = {g_stop, g_wake, rov.ev};
        const DWORD w = WaitForMultipleObjects(3, hs, FALSE, kWatchSliceMs);
        if (w == WAIT_OBJECT_0) {
            why = "stop";
            bye = PALVR_BYE_NORMAL;
            send = true;
            break;
        }
        if (w == WAIT_OBJECT_0 + 2) {
            DWORD got = 0;
            pending = false;
            if (!GetOverlappedResult(pipe, &rov.o, &got, FALSE)) {
                why = "pipe-disconnected";
                send = false;
                break;
            }
            palvr_msg_hdr_t hdr{};
            if (!header_ok(buf, got, hdr)) {
                why = "protocol";
                bye = PALVR_BYE_PROTOCOL_ERROR;
                send = true;
                break;
            }
            if (hdr.type == PALVR_MSG_BYE) {
                why = "server-bye";
                send = false;
                break;
            }
            why = "unexpected-msg";
            bye = PALVR_BYE_PROTOCOL_ERROR;
            send = true;
            break;
        }
        if (g_reset.load(std::memory_order_acquire) || size_drifted(s)) {
            why = "resize";
            bye = PALVR_BYE_RECONFIG;
            send = true;
            break;
        }
        if (s->dev && s->dev->GetDeviceRemovedReason() != S_OK) {
            why = "device-lost";
            bye = PALVR_BYE_DEVICE_LOST;
            send = true;
            break;
        }
        if (server_stale(s)) {
            why = "server-stale";
            bye = PALVR_BYE_PROTOCOL_ERROR;
            send = true;
            break;
        }
    }
    if (pending) {
        CancelIoEx(pipe, &rov.o);
        DWORD dummy = 0;
        GetOverlappedResult(pipe, &rov.o, &dummy, TRUE);
        pending = false;
    }
    if (send) {
        Ov wov;
        if (wov.ev != nullptr) {
            send_bye(pipe, wov, bye, seq);
        }
    }
    log_i("session ended reason=%s", why);
}

// 立體控制元件 palvr.dll（另一個專案）若放在這支 version.dll 旁邊，就由這裡在背景執行緒載入。
// 遊戲本來就會載入這支代理 DLL，不需要另外用外部程式把 palvr.dll 注入進遊戲行程
// （host 的 Defender 會把外部注入程式當成可疑行為隔離）。不在 DllMain 裡載入（loader lock）。
// palvr.dll 自己會等引擎物件出現，所以早載入沒有關係；檔案不存在就什麼都不做。
void load_companion_palvr() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&load_companion_palvr), &self) || self == nullptr) {
        return;
    }
    wchar_t path[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
    if (n == 0 || n >= std::size(path)) {
        return;
    }
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return;
    }
    p.resize(slash + 1);
    p += L"palvr.dll";
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    if (GetModuleHandleW(L"palvr.dll") != nullptr) {
        log_i("companion palvr.dll already loaded");
        return;
    }
    HMODULE h = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (h != nullptr) {
        log_i("companion palvr.dll loaded");
    } else {
        log_w("companion palvr.dll load failed err=%lu", static_cast<unsigned long>(GetLastError()));
    }
}

bool dll_sibling_exists(const wchar_t* file_name) {
    if (file_name == nullptr || file_name[0] == L'\0') {
        return false;
    }
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&dll_sibling_exists), &self) ||
        self == nullptr) {
        return false;
    }
    wchar_t path[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(self, path, static_cast<DWORD>(std::size(path)));
    if (n == 0 || n >= std::size(path)) {
        return false;
    }
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return false;
    }
    p.resize(slash + 1);
    p += file_name;
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void note_copy_mode() {
    // 掛勾之前看一次。Present 開始複製時旗標已經定下來。
    // palvr_submit_pq.txt 是上一版「沒等就排到 present queue」的開關，會全黑，不再讀它的意思。
    if (dll_sibling_exists(L"palvr_submit_pq.txt")) {
        log_w("palvr_submit_pq.txt ignored; that switch copied on the present queue without waiting");
    }
    if (dll_sibling_exists(L"palvr_submit_lastq.txt")) {
        g_use_last_queue.store(true, std::memory_order_release);
        log_i("last-queue copy enabled via palvr_submit_lastq.txt");
        return;
    }
    log_i("cross-queue present copy enabled");
}

DWORD WINAPI thread_proc(LPVOID) {
    Sleep(100);
    if (!g_running.load(std::memory_order_acquire) || g_stop_requested.load(std::memory_order_acquire)) {
        return 0;
    }
    try {
        note_copy_mode();
        TryInstallGraphicsHooksOnce();
        compile_shaders();
        map_pose();
        load_companion_palvr();
        DWORD session_id = 0;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id)) {
            log_e("ProcessIdToSessionId failed err=%lu", static_cast<unsigned long>(GetLastError()));
            session_id = 0;
        }
        log_i("client started session=%lu", static_cast<unsigned long>(session_id));
        while (g_running.load(std::memory_order_acquire) && !g_disabled.load(std::memory_order_acquire)) {
            g_reset.store(false, std::memory_order_release);
            Snap snap{};
            {
                std::lock_guard<std::mutex> lock(g_mu);
                snap = read_snap_locked();
            }
            if (g_reset.load(std::memory_order_acquire) || !snap.ready) {
                if (g_stop != nullptr) {
                    HANDLE hs[2] = {g_stop, g_wake};
                    WaitForMultipleObjects(2, hs, FALSE, 1000);
                } else {
                    Sleep(1000);
                }
                continue;
            }
            HANDLE pipe = connect_pipe(session_id);
            if (pipe == nullptr) {
                if (g_stop != nullptr) {
                    WaitForSingleObject(g_stop, 1000);
                } else {
                    Sleep(1000);
                }
                continue;
            }
            std::unique_ptr<Session> session;
            try {
                session = handshake(pipe, snap);
            } catch (...) {
                log_e("handshake threw; direct submit disabled");
                g_disabled.store(true, std::memory_order_release);
                g_running.store(false, std::memory_order_release);
                CloseHandle(pipe);
                break;
            }
            if (!session) {
                CloseHandle(pipe);
                if (g_stop != nullptr) {
                    WaitForSingleObject(g_stop, 1000);
                } else {
                    Sleep(1000);
                }
                continue;
            }
            Session* raw = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                if (!g_reset.load(std::memory_order_acquire) && g_running.load(std::memory_order_acquire)) {
                    g_saved = SavedPose{};
                    g_session = std::move(session);
                    raw = g_session.get();
                }
            }
            if (raw == nullptr) {
                CloseHandle(pipe);
                continue;
            }
            // raw 在這條執行緒 retire 之前都有效。Present 只在 g_mu 裡用同一個物件。
            watch_session(pipe, raw);
            retire_published();
            CloseHandle(pipe);
        }
    } catch (...) {
        log_e("client thread threw; direct submit disabled");
        g_disabled.store(true, std::memory_order_release);
        g_running.store(false, std::memory_order_release);
    }
    retire_published();
    unmap_pose();
    return 0;
}

}  // namespace

void palvr_submit_start() {
    if (g_stop_requested.load(std::memory_order_acquire) || g_started) {
        return;
    }
    g_started = true;
    qpf();
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_stop == nullptr || g_wake == nullptr) {
        log_e("stop event create failed err=%lu", static_cast<unsigned long>(GetLastError()));
        g_disabled.store(true, std::memory_order_release);
        return;
    }
    if (g_stop_requested.load(std::memory_order_acquire)) {
        g_running.store(false, std::memory_order_release);
        SetEvent(g_stop);
        return;
    }
    // 執行緒從 DllMain 拉起，先睡 100 ms 再 LoadLibrary／建裝置，等 loader lock 放開。
    g_running.store(true, std::memory_order_release);
    g_thread = CreateThread(nullptr, 0, &thread_proc, nullptr, 0, nullptr);
    if (g_thread == nullptr) {
        log_e("client thread create failed err=%lu", static_cast<unsigned long>(GetLastError()));
        g_running.store(false, std::memory_order_release);
        g_disabled.store(true, std::memory_order_release);
    }
}

void palvr_submit_shutdown(bool process_terminating) {
    (void)process_terminating;
    g_stop_requested.store(true, std::memory_order_release);
    g_running.store(false, std::memory_order_release);
    if (g_stop != nullptr) {
        SetEvent(g_stop);
    }
    // 行程正在拆（DLL_PROCESS_DETACH 且 reserved != nullptr）與 FreeLibrary
    // （reserved == nullptr）都在 DllMain，握著 loader lock。
    // 不可以 WaitForSingleObject(g_thread)，也不可以碰 D3D。
    // 背景執行緒收場會拿 g_mu，並等 g_inflight 歸零；Present 先把 inflight 加一、
    // 再拿 g_mu，中間 ExecuteCommandLists 時驅動可能再去要 loader lock。三邊互相等就是死結。
    // 執行緒、共享貼圖與 fence 都故意留著。呼叫端若接著把 DLL 卸掉，執行緒可能還在這份映像裡。
}

void palvr_submit_request_stop() {
    g_stop_requested.store(true, std::memory_order_release);
    g_running.store(false, std::memory_order_release);
    if (g_stop != nullptr) {
        SetEvent(g_stop);
    }
}

void palvr_submit_note_swapchain_queue(IDXGISwapChain* swap, ID3D12CommandQueue* queue) {
    remember_present_queue(swap, queue);
}

void palvr_submit_note_direct_queue(ID3D12CommandQueue* queue) {
    // 不 AddRef。queue 的壽命由遊戲持有。
    // 預設不在這條上複製。它不是 present queue 時，present queue 會先 Wait 它再複製。
    if (queue == nullptr || !g_running.load(std::memory_order_acquire)) {
        return;
    }
    ID3D12CommandQueue* prev = g_queue.exchange(queue, std::memory_order_acq_rel);
    if (prev == queue) {
        return;
    }
    if (prev == nullptr) {
        log_i("direct queue noted");
        return;
    }
    const uint32_t n = g_queue_changes.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n <= kQueueChangeLogs) {
        log_i("direct queue changed (changes=%u)", static_cast<unsigned>(n));
    }
}

void palvr_submit_set_repeated(bool repeated) {
    g_next_repeated.store(repeated, std::memory_order_relaxed);
}

void palvr_submit_on_present(IDXGISwapChain* swap, std::uint64_t engine_frame_seq) {
    if (g_disabled.load(std::memory_order_acquire) || !g_running.load(std::memory_order_acquire)) {
        return;
    }
    Inflight guard;
    if (g_disabled.load(std::memory_order_acquire) || !g_running.load(std::memory_order_acquire)) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(g_mu);
        note_swapchain_locked(swap);
        if (g_session == nullptr || swap == nullptr || swap != g_primary) {
            return;
        }
        if (g_reset.load(std::memory_order_acquire)) {
            return;
        }
        present_locked(g_session.get(), swap, engine_frame_seq);
    } catch (...) {
        if (!g_disabled.exchange(true, std::memory_order_acq_rel)) {
            log_e("present threw; direct submit disabled");
        }
        g_stop_requested.store(true, std::memory_order_release);
        g_running.store(false, std::memory_order_release);
        if (g_stop != nullptr) {
            SetEvent(g_stop);
        }
    }
}

void palvr_submit_set_unhooked_execute(palvr_unhooked_execute_fn fn) {
    g_execute.store(fn, std::memory_order_release);
}
