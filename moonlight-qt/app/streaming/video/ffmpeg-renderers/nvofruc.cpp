// VipleStream: NVIDIA Optical Flow FRUC wrapper implementation

#ifdef _WIN32

#include "nvofruc.h"
#include <NvOFFRUC.h>
#include <SDL_log.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

NvOFRUCWrapper::NvOFRUCWrapper() {}

NvOFRUCWrapper::~NvOFRUCWrapper() {
    destroy();
}

bool NvOFRUCWrapper::loadLibrary() {
    // §REVIEW-1215 R061：只用 exe 所在目錄的完整路徑載入，不再退回相對檔名（會搜尋目前工作目錄，
    // 可寫目錄裡的同名 DLL 會被載入）；模組路徑改用目前行程本身並檢查截斷。
    WCHAR exePath[MAX_PATH] = {};
    DWORD exeLen = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (exeLen == 0 || exeLen >= MAX_PATH) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] GetModuleFileNameW failed or truncated (len=%lu, err=%lu)",
                     (unsigned long)exeLen, (unsigned long)GetLastError());
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] Exe path: %S", exePath);
    WCHAR* lastSlash = wcsrchr(exePath, L'\\');
    if (!lastSlash) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] Invalid exe path: %S", exePath);
        return false;
    }
    *(lastSlash + 1) = L'\0';
    const size_t dirLen = wcslen(exePath);
    const size_t nameLen = wcslen(L"NvOFFRUC.dll");
    if (dirLen + nameLen + 1 > MAX_PATH) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] NvOFFRUC.dll path too long");
        return false;
    }
    WCHAR dllPath[MAX_PATH] = {};
    wcscpy_s(dllPath, MAX_PATH, exePath);
    wcscat_s(dllPath, MAX_PATH, L"NvOFFRUC.dll");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] Trying: %S", dllPath);
    m_DLL = (void*)LoadLibraryExW(dllPath, nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m_DLL) {
        DWORD err = GetLastError();
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] NvOFFRUC.dll not found next to executable (GetLastError=%lu)", err);
        return false;
    }

    m_fnCreate = (void*)GetProcAddress((HMODULE)m_DLL, CreateProcName);
    m_fnRegisterResource = (void*)GetProcAddress((HMODULE)m_DLL, RegisterResourceProcName);
    m_fnUnregisterResource = (void*)GetProcAddress((HMODULE)m_DLL, UnregisterResourceProcName);
    m_fnProcess = (void*)GetProcAddress((HMODULE)m_DLL, ProcessProcName);
    m_fnDestroy = (void*)GetProcAddress((HMODULE)m_DLL, DestroyProcName);

    if (!m_fnCreate || !m_fnRegisterResource || !m_fnUnregisterResource ||
        !m_fnProcess || !m_fnDestroy) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] Failed to load NvOFFRUC functions");
        FreeLibrary((HMODULE)m_DLL);
        m_DLL = nullptr;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] NvOFFRUC.dll loaded successfully");
    return true;
}

bool NvOFRUCWrapper::createTextures() {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = m_Width;
    desc.Height = m_Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // NvOFFRUC ARGBSurface = RGBA (NOT BGRA!)
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    // Fence mode (proven working in standalone test): SHARED + SHARED_NTHANDLE.
    // Requires CUDA 11.8+ runtime and D3D11 Fence for synchronization.
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    // Create render input textures + RTVs (so d3d11va can render directly into them)
    for (int i = 0; i < NUM_RENDER_TEXTURES; i++) {
        if (FAILED(m_Device->CreateTexture2D(&desc, nullptr, &m_RenderTextures[i]))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC] Failed to create render texture %d", i);
            return false;
        }
        if (FAILED(m_Device->CreateRenderTargetView(m_RenderTextures[i], nullptr, &m_RenderRTVs[i]))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC] Failed to create render RTV %d", i);
            return false;
        }
        if (FAILED(m_Device->CreateShaderResourceView(m_RenderTextures[i], nullptr, &m_RenderSRVs[i]))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC] Failed to create render SRV %d", i);
            return false;
        }
    }

    // Create interpolation output textures and their SRVs
    for (int i = 0; i < NUM_INTERP_TEXTURES; i++) {
        if (FAILED(m_Device->CreateTexture2D(&desc, nullptr, &m_OutputTextures[i]))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC] Failed to create output texture %d", i);
            return false;
        }
        if (FAILED(m_Device->CreateShaderResourceView(m_OutputTextures[i], nullptr, &m_OutputSRVs[i]))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-FRUC] Failed to create output SRV %d", i);
            return false;
        }
    }

    // KEYEDMUTEX init: Release key=0 on all textures so first AcquireSync(0) succeeds.
    // DXGI creates keyed mutex textures in "acquired, key=0" state — must release first.
    for (int i = 0; i < NUM_RENDER_TEXTURES; i++) {
        ComPtr<IDXGIKeyedMutex> km;
        if (SUCCEEDED(m_RenderTextures[i]->QueryInterface(IID_PPV_ARGS(&km)))) {
            km->ReleaseSync(0);
        }
    }
    for (int i = 0; i < NUM_INTERP_TEXTURES; i++) {
        ComPtr<IDXGIKeyedMutex> km;
        if (SUCCEEDED(m_OutputTextures[i]->QueryInterface(IID_PPV_ARGS(&km)))) {
            km->ReleaseSync(0);
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] Created %d render + %d output textures (%dx%d)",
                NUM_RENDER_TEXTURES, NUM_INTERP_TEXTURES, m_Width, m_Height);
    return true;
}

bool NvOFRUCWrapper::initialize(ID3D11Device* device, uint32_t width, uint32_t height) {
    m_Device = device;
    m_Width = width;
    m_Height = height;

    if (!loadLibrary()) return false;
    if (!createTextures()) return false;

    // Create FRUC instance
    NvOFFRUC_CREATE_PARAM createParams = {};
    createParams.uiWidth = width;
    createParams.uiHeight = height;
    createParams.pDevice = device;
    createParams.eResourceType = DirectX11Resource;
    createParams.eSurfaceFormat = ARGBSurface;

    auto fnCreate = (PtrToFuncNvOFFRUCCreate)m_fnCreate;
    NvOFFRUCHandle handle = nullptr;
    NvOFFRUC_STATUS status = fnCreate(&createParams, &handle);
    if (status != NvOFFRUC_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] NvOFFRUCCreate failed: %d", (int)status);
        return false;
    }
    m_Handle = handle;

    // Create D3D11 Fence for synchronization (proven working in standalone test)
    {
        ComPtr<ID3D11Device5> dev5;
        if (SUCCEEDED(m_Device->QueryInterface(IID_PPV_ARGS(&dev5)))) {
            if (SUCCEEDED(dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&m_Fence)))) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-FRUC] D3D11 Fence created for CUDA sync");
            }
        }
    }

    // Register all textures with FRUC
    NvOFFRUC_REGISTER_RESOURCE_PARAM regParam = {};
    uint32_t idx = 0;
    for (int i = 0; i < NUM_INTERP_TEXTURES; i++) {
        regParam.pArrResource[idx++] = m_OutputTextures[i];
    }
    for (int i = 0; i < NUM_RENDER_TEXTURES; i++) {
        regParam.pArrResource[idx++] = m_RenderTextures[i];
    }
    regParam.uiCount = idx;
    regParam.pD3D11FenceObj = m_Fence; // D3D11 Fence for D3D11↔CUDA sync

    auto fnRegister = (PtrToFuncNvOFFRUCRegisterResource)m_fnRegisterResource;
    status = fnRegister((NvOFFRUCHandle)m_Handle, &regParam);
    if (status != NvOFFRUC_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-FRUC] NvOFFRUCRegisterResource failed: %d", (int)status);
        auto fnDel = (PtrToFuncNvOFFRUCDestroy)m_fnDestroy;
        fnDel((NvOFFRUCHandle)m_Handle);
        m_Handle = nullptr;
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-FRUC] Initialized: %dx%d, %d textures registered",
                width, height, idx);

    // Self-test removed: confirmed NvOFFRUC Process works (status=0) with CUDA 11.8 +
    // SHARED_KEYEDMUTEX | SHARED_NTHANDLE. Self-test was corrupting keyed mutex state.
    return true;
}

void NvOFRUCWrapper::destroy() {
    if (m_Handle) {
        // Unregister resources
        NvOFFRUC_UNREGISTER_RESOURCE_PARAM unregParam = {};
        uint32_t idx = 0;
        for (int i = 0; i < NUM_INTERP_TEXTURES; i++) {
            if (m_OutputTextures[i]) unregParam.pArrResource[idx++] = m_OutputTextures[i];
        }
        for (int i = 0; i < NUM_RENDER_TEXTURES; i++) {
            if (m_RenderTextures[i]) unregParam.pArrResource[idx++] = m_RenderTextures[i];
        }
        unregParam.uiCount = idx;

        auto fnUnreg = (PtrToFuncNvOFFRUCUnregisterResource)m_fnUnregisterResource;
        fnUnreg((NvOFFRUCHandle)m_Handle, &unregParam);

        auto fnDel = (PtrToFuncNvOFFRUCDestroy)m_fnDestroy;
        fnDel((NvOFFRUCHandle)m_Handle);
        m_Handle = nullptr;
    }

    for (int i = 0; i < NUM_RENDER_TEXTURES; i++) {
        if (m_RenderSRVs[i]) { m_RenderSRVs[i]->Release(); m_RenderSRVs[i] = nullptr; }
        if (m_RenderRTVs[i]) { m_RenderRTVs[i]->Release(); m_RenderRTVs[i] = nullptr; }
        if (m_RenderTextures[i]) { m_RenderTextures[i]->Release(); m_RenderTextures[i] = nullptr; }
    }
    for (int i = 0; i < NUM_INTERP_TEXTURES; i++) {
        if (m_OutputSRVs[i]) { m_OutputSRVs[i]->Release(); m_OutputSRVs[i] = nullptr; }
        if (m_OutputTextures[i]) { m_OutputTextures[i]->Release(); m_OutputTextures[i] = nullptr; }
    }

    m_SubmitContext.Reset();
    if (m_Fence) { m_Fence->Release(); m_Fence = nullptr; }
    if (m_DLL) { FreeLibrary((HMODULE)m_DLL); m_DLL = nullptr; }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC] Destroyed");
}

bool NvOFRUCWrapper::submitFrame(ID3D11DeviceContext* deviceContext, double timestamp) {
    if (!m_Handle) return false;

    int renderIdx = m_CurrentRenderIndex;
    // §REVIEW-1103：輸出寫進「下一張」輸出貼圖，成功後才把 m_CurrentOutputIndex 指過去（:342），
    // getOutputSRV() 拿到的永遠是剛寫好的那張；原本一直寫同一張，第二張閒置、雙緩衝形同虛設。
    int outputIdx = (m_CurrentOutputIndex + 1) % NUM_INTERP_TEXTURES;

    // §REVIEW-1215 R061：Signal／QueryInterface 失敗時本幀直接放棄，不遞增 fence 值也不設定 uSyncWait；
    // 否則 CUDA 可能等待永遠不會被 signal 的值，或拿上一幀已達到的值當成本幀已同步。
    // §REVIEW-1215 R061：記下實際繪製用的 context，acquireOutputMutex 要對同一條 context 等待。
    m_SubmitContext = deviceContext;
    uint64_t fenceWaitValue = 0;
    if (m_Fence) {
        ComPtr<ID3D11DeviceContext4> ctx4;
        if (FAILED(deviceContext->QueryInterface(IID_PPV_ARGS(&ctx4)))) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] ID3D11DeviceContext4 unavailable for fence Signal");
            return false;
        }
        fenceWaitValue = m_FenceValue + 1;
        HRESULT hr = ctx4->Signal(m_Fence, fenceWaitValue);
        if (FAILED(hr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] D3D11 fence Signal(%llu) failed 0x%08lx",
                        (unsigned long long)fenceWaitValue, hr);
            return false;
        }
        m_FenceValue = fenceWaitValue;
    } else {
        deviceContext->Flush();
    }

    // 到這裡才消耗這一格的 render slot；前面同步失敗時不推進索引。
    m_LastRenderIndex = renderIdx;  // Save for getLastRenderSRV()
    m_CurrentRenderIndex = (m_CurrentRenderIndex + 1) % NUM_RENDER_TEXTURES;

    NvOFFRUC_PROCESS_IN_PARAMS inParams = {};
    inParams.stFrameDataInput.pFrame = m_RenderTextures[renderIdx];
    inParams.stFrameDataInput.nTimeStamp = timestamp;
    inParams.bSkipWarp = 0;
    if (m_Fence) {
        inParams.uSyncWait.FenceWaitValue.uiFenceValueToWaitOn = fenceWaitValue;
    }

    bool bRepeat = false;
    NvOFFRUC_PROCESS_OUT_PARAMS outParams = {};
    outParams.stFrameDataOutput.pFrame = m_OutputTextures[outputIdx];
    outParams.stFrameDataOutput.bHasFrameRepetitionOccurred = &bRepeat;
    if (m_Fence) {
        outParams.uSyncSignal.FenceSignalValue.uiFenceValueToSignalOn = ++m_FenceValue;
    }
    if (m_HasPrevTimestamp) {
        outParams.stFrameDataOutput.nTimeStamp = (m_PrevTimestamp + timestamp) / 2.0;
    } else {
        outParams.stFrameDataOutput.nTimeStamp = timestamp;
    }

    // VipleStream v1.2.56: measure fnProcess wall-clock time + running
    // repeat count. Diagnostic: user-reported "bRepeat=1 on every frame
    // after first" + real fps collapsing to 14 on RTX A1000 @ 4K needed
    // to rule out fnProcess itself blocking the pipeline. Log every 60
    // frames so we get one line per second of real input at 60 fps.
    LARGE_INTEGER qpfFreq, qpf0, qpf1;
    QueryPerformanceFrequency(&qpfFreq);
    QueryPerformanceCounter(&qpf0);
    auto fnProcess = (PtrToFuncNvOFFRUCProcess)m_fnProcess;
    NvOFFRUC_STATUS status = fnProcess((NvOFFRUCHandle)m_Handle, &inParams, &outParams);
    QueryPerformanceCounter(&qpf1);
    uint64_t processUs = (uint64_t)((qpf1.QuadPart - qpf0.QuadPart) * 1000000 / qpfFreq.QuadPart);

    m_FrameCount++;
    m_PrevTimestamp = timestamp;
    m_HasPrevTimestamp = true;
    if (bRepeat) m_RepeatCount++;

    if (status != NvOFFRUC_SUCCESS) {
        if (m_FrameCount <= 3) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-FRUC] Warming up (frame %d, status %d)", m_FrameCount, (int)status);
            return false;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] NvOFFRUCProcess failed: %d (frame %d)",
                    (int)status, m_FrameCount);
        return false;
    }

    if (m_FrameCount <= 5 || (m_FrameCount % 60 == 0)) {
        // running repeat ratio over last window
        int repeatRatio = (m_FrameCount > 0)
                        ? (int)(100 * m_RepeatCount / m_FrameCount)
                        : 0;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-NvOF] frame=%d repeat=%d repeatRatio=%d%% processUs=%llu ts=%.3f outIdx=%d",
                    m_FrameCount, (int)bRepeat, repeatRatio, (unsigned long long)processUs,
                    timestamp, outputIdx);
    }

    // VipleStream: environment-variable knob to bypass bRepeat for
    // diagnosis. When VIPLE_NVOF_FORCE_USE=1 we use the interp output
    // even when NvOFFRUC reports repetition — lets us tell whether the
    // output texture is a genuine (but NvOFFRUC-rejected) interp vs a
    // stale duplicate of the previous output.
    if (bRepeat) {
        static const bool forceUse = []() {
            char buf[8] = {};
            size_t sz = 0;
            getenv_s(&sz, buf, sizeof(buf), "VIPLE_NVOF_FORCE_USE");
            return sz > 0 && buf[0] == '1';
        }();
        if (!forceUse) return false;
    }
    m_CurrentOutputIndex = outputIdx;
    return true;
}

// ── Keyed mutex helpers for output texture (called from d3d11va.cpp) ──

bool NvOFRUCWrapper::acquireOutputMutex(DWORD timeoutMs) {
    (void)timeoutMs;
    // Wait for CUDA to finish writing the interpolated frame
    if (!m_Fence) return true;
    // §REVIEW-1215 R061：用 submitFrame 當時的 render context 等 fence，並檢查 Wait 的 HRESULT；
    // 原本取 immediate context 且無條件回 true，可能在別的 queue 等或失敗 caller 也不知道。
    if (!m_SubmitContext) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] acquireOutputMutex: no submit context recorded");
        return false;
    }
    ComPtr<ID3D11DeviceContext4> ctx4;
    HRESULT hr = m_SubmitContext.As(&ctx4);
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] acquireOutputMutex: ID3D11DeviceContext4 unavailable 0x%08lx", hr);
        return false;
    }
    hr = ctx4->Wait(m_Fence, m_FenceValue);
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC] acquireOutputMutex: Wait(%llu) failed 0x%08lx",
                    (unsigned long long)m_FenceValue, hr);
        return false;
    }
    return true;
}

void NvOFRUCWrapper::releaseOutputMutex() {
    // No-op in fence mode
}

#endif // Q_OS_WIN32
