// VipleStream §FLAT-FRUC-SRV：見 srvfruc.h
#ifdef _WIN32

#include "srvfruc.h"
#include "streaming/frucsrvtriple.h"  // §FRUC-SRV-3X
#include "path.h"
#include <SDL_log.h>
#include <cstring>
#include <utility>

using Microsoft::WRL::ComPtr;

bool SrvAssistFRUC::supportsTenBit(ID3D11Device* device)
{
    const UINT need = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                      D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
    UINT support = 0;
    if (FAILED(device->CheckFormatSupport(DXGI_FORMAT_R10G10B10A2_UNORM, &support)) || (support & need) != need) {
        return false;
    }
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 s2 = {DXGI_FORMAT_R10G10B10A2_UNORM, 0};
    return SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &s2, sizeof(s2))) &&
           (s2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

D3D11_TEXTURE2D_DESC SrvAssistFRUC::imageDesc(uint32_t width, uint32_t height) const
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = width;
    d.Height = height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = m_TenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    return d;
}

bool SrvAssistFRUC::createOutput(uint32_t width, uint32_t height, Output& out) const
{
    D3D11_TEXTURE2D_DESC d = imageDesc(width, height);
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    Output o;
    if (FAILED(m_Device->CreateTexture2D(&d, nullptr, &o.tex)) ||
        FAILED(m_Device->CreateUnorderedAccessView(o.tex.Get(), nullptr, &o.uav)) ||
        FAILED(m_Device->CreateShaderResourceView(o.tex.Get(), nullptr, &o.srv))) {
        return false;
    }
    out = std::move(o);
    return true;
}

// 全部建好才寫進 img；失敗時 img 不變
bool SrvAssistFRUC::createImages(uint32_t width, uint32_t height, bool secondOutput, Images& img) const
{
    Images next;
    D3D11_TEXTURE2D_DESC d = imageDesc(width, height);
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    for (Frame& f : next.frame) {
        if (FAILED(m_Device->CreateTexture2D(&d, nullptr, &f.tex)) ||
            FAILED(m_Device->CreateRenderTargetView(f.tex.Get(), nullptr, &f.rtv)) ||
            FAILED(m_Device->CreateShaderResourceView(f.tex.Get(), nullptr, &f.srv))) {
            return false;
        }
    }
    if (!createOutput(width, height, next.out[0]) || (secondOutput && !createOutput(width, height, next.out[1]))) {
        return false;
    }
    img = std::move(next);
    return true;
}

bool SrvAssistFRUC::initialize(ID3D11Device* device, uint32_t width, uint32_t height)
{
    m_Device = device;
    m_Width = width;
    m_Height = height;
    m_VideoRect = {0.0f, 0.0f, (float)width, (float)height};

    QByteArray cs = Path::readDataFile("d3d11_srvfruc_warp.fxc");
    if (cs.isEmpty() || FAILED(m_Device->CreateComputeShader(cs.constData(), cs.size(), nullptr, &m_CS))) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] d3d11_srvfruc_warp.fxc missing or invalid");
        m_CS.Reset();
        return false;
    }

    // §REVIEW-1224 P6-7：10-bit（含 HDR）串流原本也經過 8-bit 貼圖，暗部與漸層出現色階。大小不變（一樣每像素 4 位元組），
    // 只是分給顏色的位元變多。三種用途（畫進去、取樣、compute 寫入）都支援才用，否則照舊 8-bit。
    m_TenBit = m_WantTenBit && supportsTenBit(m_Device);
    if (m_WantTenBit && !m_TenBit) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-FRUC-SRV] this GPU cannot use R10G10B10A2 for interpolation, falling back to 8-bit textures");
    }

    // §REVIEW-1224 P6-9：第二張輸出等真的要補三倍時才配（setEffectiveTriple）
    if (!createImages(width, height, false, m_Img)) return false;

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(CB);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_Device->CreateBuffer(&bd, nullptr, &m_CB))) return false;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_Device->CreateSamplerState(&sd, &m_Linear))) return false;

    D3D11_QUERY_DESC dj = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC ts = {D3D11_QUERY_TIMESTAMP, 0};
    for (int i = 0; i < TS_RING; i++) {
        if (FAILED(m_Device->CreateQuery(&dj, &m_TsDisjoint[i])) ||
            FAILED(m_Device->CreateQuery(&ts, &m_TsBegin[i])) ||
            FAILED(m_Device->CreateQuery(&ts, &m_TsEnd[i]))) {
            m_TsDisjoint[i].Reset();
        }
    }

    // §REVIEW-1224 P6-6：沒有可用向量（靜止、信心不足、遺失）時綁的固定 1×1 零向量。原本是把大張的向量貼圖丟掉、
    // 重建成 1×1，下一張有向量再建回大張：畫面斷續移動時每次切換都要多花 0.4～0.8 ms 配置記憶體。
    {
        D3D11_TEXTURE2D_DESC zd = {};
        zd.Width = zd.Height = zd.MipLevels = zd.ArraySize = 1;
        zd.Format = DXGI_FORMAT_R32G32_FLOAT;
        zd.SampleDesc.Count = 1;
        zd.Usage = D3D11_USAGE_IMMUTABLE;
        zd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const float zero[2] = {0.0f, 0.0f};
        const D3D11_SUBRESOURCE_DATA init = {zero, sizeof(zero), 0};
        if (FAILED(m_Device->CreateTexture2D(&zd, &init, &m_ZeroFieldTex))) return false;
        if (FAILED(m_Device->CreateShaderResourceView(m_ZeroFieldTex.Get(), nullptr, &m_ZeroFieldSRV))) return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-FRUC-SRV] client backend ready: %ux%u %d-bit mode=%s",
                width, height, m_TenBit ? 10 : 8, m_Mode == Mode::Extrap ? "extrapolate" : "interpolate");
    return true;
}

void SrvAssistFRUC::destroy()
{
    m_CS.Reset();
    m_CB.Reset();
    m_Linear.Reset();
    m_Img = Images();
    m_EffectiveTriple = false;  // §REVIEW-1224 P6-9：第二張輸出跟著放掉了
    m_LastInterpCount = 0;
    m_FieldTex.Reset();
    m_FieldSRV.Reset();
    m_FieldW = m_FieldH = 0;
    m_ZeroFieldTex.Reset();
    m_ZeroFieldSRV.Reset();
    for (int i = 0; i < TS_RING; i++) {
        m_TsDisjoint[i].Reset();
        m_TsBegin[i].Reset();
        m_TsEnd[i].Reset();
        m_TsPending[i] = false;
    }
}

bool SrvAssistFRUC::resize(uint32_t width, uint32_t height)
{
    // 舊的那組還綁在 context 上、或顯示卡還在讀都沒關係：D3D11 會等用完才真的放掉
    if (!createImages(width, height, m_EffectiveTriple, m_Img)) {
        return false;
    }
    m_Width = width;
    m_Height = height;
    m_VideoRect = {0.0f, 0.0f, (float)width, (float)height};
    m_RenderIdx = 0;
    m_LastIdx = 0;
    restart();
    return true;
}

bool SrvAssistFRUC::setEffectiveTriple(bool triple)
{
    if (triple && !m_Img.out[1].tex && !createOutput(m_Width, m_Height, m_Img.out[1])) {
        m_EffectiveTriple = false;
        return false;
    }
    if (!triple) {
        m_Img.out[1] = Output();
    }
    m_EffectiveTriple = triple;
    return true;
}

bool SrvAssistFRUC::ensureField(int gw, int gh)
{
    if (m_FieldTex && gw == m_FieldW && gh == m_FieldH) {
        return true;
    }
    m_FieldTex.Reset();
    m_FieldSRV.Reset();
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)gw;
    d.Height = (UINT)gh;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R32G32_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<float> zero((size_t)gw * gh * 2, 0.0f);
    D3D11_SUBRESOURCE_DATA init = {zero.data(), (UINT)(gw * 8), 0};
    if (FAILED(m_Device->CreateTexture2D(&d, &init, &m_FieldTex)) ||
        FAILED(m_Device->CreateShaderResourceView(m_FieldTex.Get(), nullptr, &m_FieldSRV))) {
        m_FieldTex.Reset();
        m_FieldSRV.Reset();
        return false;
    }
    m_FieldW = gw;
    m_FieldH = gh;
    return true;
}

void SrvAssistFRUC::setField(const float* xy, int gridW, int gridH, float cellPxX, float cellPxY)
{
    if (xy == nullptr || gridW <= 0 || gridH <= 0) {
        m_PendingValid = false;
        return;
    }
    m_Pending.assign(xy, xy + (size_t)gridW * gridH * 2);
    m_CellPx = cellPxX;
    m_CellPxY = cellPxY > 0.0f ? cellPxY : cellPxX;
    m_PendingValid = true;
    m_PendingW = gridW;
    m_PendingH = gridH;
}

bool SrvAssistFRUC::submitFrame(ID3D11DeviceContext* ctx, double /*timestamp*/)
{
    m_FrameCount++;
    m_LastInterpCount = 0;
    ID3D11RenderTargetView* nullRTV = nullptr;
    ctx->OMSetRenderTargets(1, &nullRTV, nullptr);

    const int curIdx = m_RenderIdx;
    const int prevIdx = 1 - curIdx;
    m_LastIdx = curIdx;

    const bool isExtrap = (m_Mode == Mode::Extrap);
    const bool firstInterpFrame = (m_Mode == Mode::Interp) && m_FrameCount <= 1;
    const bool needPrev = (m_Mode == Mode::Interp);
    // 2x 內插首幀維持原本的直接顯示真幀；3x 首幀交給 buildWarpPlan（t=0、mode=Extrap 直接拷貝兩張）
    if (firstInterpFrame && !m_EffectiveTriple) {
        m_RenderIdx = prevIdx;
        m_PendingValid = false;
        return false;
    }

    // 向量
    bool haveVec = false;
    if (m_PendingValid && ensureField(m_PendingW, m_PendingH)) {
        ctx->UpdateSubresource(m_FieldTex.Get(), 0, nullptr, m_Pending.data(), (UINT)(m_PendingW * 8), 0);
        haveVec = true;
    }
    else {
        m_CellPx = 16.0f;
        m_CellPxY = 16.0f;
    }
    m_PendingValid = false;
    m_LastHadVectors = haveVec;

    // §FRUC-SRV-3X：2x 一張（t=0.5）、3x 兩張（t=1/3、2/3）；信心不足時兩張都套同一個 repeat mode。
    const FrucSrvTriple::WarpPlan plan = FrucSrvTriple::buildWarpPlan(
        m_EffectiveTriple, isExtrap, firstInterpFrame, m_RepeatMode);
    const SrvWarp::Bounds bounds = SrvWarp::sampleBounds(m_VideoRect, (int)m_Width, (int)m_Height);

    const int slot = m_TsSlot;
    const bool timed = m_TsDisjoint[slot] && !m_TsPending[slot];
    if (timed) {
        ctx->Begin(m_TsDisjoint[slot].Get());
        ctx->End(m_TsBegin[slot].Get());
    }

    for (int pass = 0; pass < plan.count; ++pass) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(m_CB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            if (timed) {
                // 別留下沒關閉的 timestamp query；這一幀視為沒補幀
                ctx->End(m_TsEnd[slot].Get());
                ctx->End(m_TsDisjoint[slot].Get());
                m_TsPending[slot] = false;
            }
            ctx->CSSetShader(nullptr, nullptr, 0);
            m_LastInterpCount = 0;
            m_RenderIdx = prevIdx;
            return false;
        }
        CB* cb = (CB*)m.pData;
        cb->size[0] = m_Width;
        cb->size[1] = m_Height;
        cb->gridSize[0] = haveVec ? (uint32_t)m_FieldW : 1u;
        cb->gridSize[1] = haveVec ? (uint32_t)m_FieldH : 1u;
        cb->gridCell[0] = m_CellPx;
        cb->gridCell[1] = m_CellPxY;
        cb->t = plan.pass[pass].t;
        cb->sigma = 0.05f;
        // §FLAT-FRUC-SRV-AUTO：mode 2/3＝重複（2＝內插時重複上一張、3＝外推時重複這一張）；
        // 信心不足時不照錯的向量拉畫面，體感比錯位移好（離線 flick 段 VMAF 見設計文件）。
        cb->mode = plan.pass[pass].mode;
        cb->gridOrigin[0] = m_VideoRect.left;
        cb->gridOrigin[1] = m_VideoRect.top;
        cb->hasBars = SrvWarp::hasBars(bounds, (int)m_Width, (int)m_Height) ? 1u : 0u;
        cb->videoBounds[0] = bounds.minX;
        cb->videoBounds[1] = bounds.minY;
        cb->videoBounds[2] = bounds.maxX;
        cb->videoBounds[3] = bounds.maxY;
        ctx->Unmap(m_CB.Get(), 0);

        ctx->CSSetShader(m_CS.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[3] = {
            m_Img.frame[needPrev ? prevIdx : curIdx].srv.Get(),
            m_Img.frame[curIdx].srv.Get(),
            haveVec ? m_FieldSRV.Get() : m_ZeroFieldSRV.Get()
        };
        ctx->CSSetShaderResources(0, 3, srvs);
        ID3D11UnorderedAccessView* uavs[1] = { m_Img.out[pass].uav.Get() };
        ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        ctx->CSSetConstantBuffers(0, 1, m_CB.GetAddressOf());
        ctx->CSSetSamplers(0, 1, m_Linear.GetAddressOf());
        ctx->Dispatch((m_Width + 7) / 8, (m_Height + 7) / 8, 1);
        ID3D11ShaderResourceView* nullSRV[3] = {};
        ctx->CSSetShaderResources(0, 3, nullSRV);
        ID3D11UnorderedAccessView* nullUAV[1] = {};
        ctx->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
    }
    ctx->CSSetShader(nullptr, nullptr, 0);
    if (timed) {
        // 三倍時這次 Begin/End 包住兩次 warp，量到的是兩張合計的 GPU 時間
        ctx->End(m_TsEnd[slot].Get());
        ctx->End(m_TsDisjoint[slot].Get());
        m_TsPending[slot] = true;
        m_TsSlot = (slot + 1) % TS_RING;
    }
    // 讀已經完成的計時（不等；不可用 DONOTFLUSH 否則 Intel 內顯不會退休 query）
    for (int i = 0; i < TS_RING; i++) {
        if (!m_TsPending[i]) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        if (ctx->GetData(m_TsDisjoint[i].Get(), &dj, sizeof(dj), 0) != S_OK) continue;
        if (dj.Disjoint || dj.Frequency == 0) {
            m_TsPending[i] = false;
            continue;
        }
        UINT64 b = 0, e = 0;
        if (ctx->GetData(m_TsBegin[i].Get(), &b, sizeof(b), 0) != S_OK ||
            ctx->GetData(m_TsEnd[i].Get(), &e, sizeof(e), 0) != S_OK) {
            continue;
        }
        if (e >= b) {
            const double ms = (double)(e - b) * 1000.0 / (double)dj.Frequency;
            m_LastWarpMs = m_LastWarpMs == 0.0 ? ms : 0.2 * ms + 0.8 * m_LastWarpMs;
        }
        m_TsPending[i] = false;
    }

    m_LastInterpCount = plan.count;
    m_RenderIdx = prevIdx;
    return true;
}

void SrvAssistFRUC::skipFrame(ID3D11DeviceContext* ctx)
{
    m_FrameCount++;
    m_LastInterpCount = 0;
    ID3D11RenderTargetView* nullRTV = nullptr;
    ctx->OMSetRenderTargets(1, &nullRTV, nullptr);
    m_LastIdx = m_RenderIdx;
    m_RenderIdx = 1 - m_RenderIdx;
    m_PendingValid = false;
}

void SrvAssistFRUC::restart()
{
    m_FrameCount = 0;
    m_PendingValid = false;
    m_LastInterpCount = 0;
    m_LastWarpMs = 0.0;
    for (bool& pending : m_TsPending) {
        pending = false;
    }
}

#endif // _WIN32
