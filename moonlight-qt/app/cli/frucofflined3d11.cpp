// VipleStream §FLAT-FRUC-SRV（2026-12-01）：D3D11 補幀後端的離線量測（dev-only）。
//
//   VipleStream.exe fruc-offline d3d11 <seq_dir> <out_dir> <backend> <adapter> [shader_dir] [cell_log2]
//     seq_dir ：120 fps 真值序列（PNG，依檔名排序）。只把偶數張當「串流收到的 60 fps」餵進後端，
//               補出來的那張跟奇數張（真值）比——drop-and-reconstruct（指標在 scripts/benchmark 算）。
//     backend ：generic_q／generic_b／generic_p（Generic 三種品質）、nvof、
//               srv（server 協力、內插）、srvll（server 協力、外推）、
//               srvconf（同上，但依殘差／向量信心在單幀層級改用「重複上一張」）、blend（零向量的 srv＝平均，當對照組）
//     adapter ：intel／nvidia／amd／default（決定在哪張 GPU 上量 client 的 GPU 時間）
//     shader_dir：srv／srvll 用的 server shader（flat_mv_cs.hlsl）所在目錄。向量在同一張 GPU 上用 server 的同一份 shader
//               從「原始」幀算（server 的成本另外記一行），經過線上格式（flat_mv_wire）編碼、解碼後才給 client 後端。
//   輸出：<out_dir>/f%05d.png（檔名＝它對應的真值幀序號）、<out_dir>/timing.json（每對的 client GPU 時間、server GPU 時間、
//   向量位元組）。
// 跟 fruc-offline（Vulkan）一樣同步跑完、std::_Exit 離開，不進 QML。

#ifdef _WIN32

#include "frucofflined3d11.h"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

#include "settings/streamingpreferences.h"
#include "streaming/video/ffmpeg-renderers/genericfruc.h"
#include "streaming/video/ffmpeg-renderers/nvofruc.h"
#include "streaming/video/ffmpeg-renderers/srvfruc.h"
#include "streaming/video/flatmvwire.h"

using Microsoft::WRL::ComPtr;

namespace {

struct Gpu {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT vendor = 0;
    std::string name;
};

bool makeDevice(const QString& want, Gpu& g)
{
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
    ComPtr<IDXGIAdapter1> pick;
    for (UINT i = 0;; i++) {
        ComPtr<IDXGIAdapter1> a;
        // §REVIEW-1215 R050：任何列舉失敗都要停止，不能拿空的 a 呼叫 GetDesc1
        if (FAILED(f->EnumAdapters1(i, &a)) || !a) break;
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        const bool match = want == "default" ||
                           (want == "intel" && d.VendorId == 0x8086) ||
                           (want == "nvidia" && d.VendorId == 0x10DE) ||
                           (want == "amd" && d.VendorId == 0x1002);
        if (match) { pick = a; break; }
    }
    if (!pick) return false;
    DXGI_ADAPTER_DESC1 d;
    pick->GetDesc1(&d);
    g.vendor = d.VendorId;
    g.name = QString::fromWCharArray(d.Description).toStdString();
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    return SUCCEEDED(D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       fl, 2, D3D11_SDK_VERSION, &g.dev, nullptr, &g.ctx));
}

// GPU 計時器（同步：每次量完就等結果，離線量測用）
struct Timer {
    ComPtr<ID3D11Query> dj, b, e;
    // §REVIEW-1215 R050：查詢物件建立失敗時不要拿空指標呼叫 Begin／End／GetData
    bool ok = true;
    void init(ID3D11Device* dev) {
        D3D11_QUERY_DESC q = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        ok = SUCCEEDED(dev->CreateQuery(&q, &dj));
        q.Query = D3D11_QUERY_TIMESTAMP;
        ok = SUCCEEDED(dev->CreateQuery(&q, &b)) && ok;
        ok = SUCCEEDED(dev->CreateQuery(&q, &e)) && ok;
    }
    void begin(ID3D11DeviceContext* c) { if (ok) { c->Begin(dj.Get()); c->End(b.Get()); } }
    double end(ID3D11DeviceContext* c) {
        if (!ok) return -1.0;
        c->End(e.Get());
        c->End(dj.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
        while (c->GetData(dj.Get(), &d, sizeof(d), 0) == S_FALSE) {}
        UINT64 t0 = 0, t1 = 0;
        while (c->GetData(b.Get(), &t0, sizeof(t0), 0) == S_FALSE) {}
        while (c->GetData(e.Get(), &t1, sizeof(t1), 0) == S_FALSE) {}
        if (d.Disjoint || d.Frequency == 0) return -1.0;
        return (double)(t1 - t0) * 1000.0 / (double)d.Frequency;
    }
};

// ---------------------------------------------------------------- server 端向量（同一份 flat_mv_cs.hlsl）
struct ServerMv {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ComPtr<ID3D11ComputeShader> csLuma, csDown, csSearch, csRefine, csFinal, csPack;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> samp;  // §FLAT-MV-GATHER：GatherRed 用的點取樣＋CLAMP 取樣器
    struct Lv { ComPtr<ID3D11Texture2D> t[2]; ComPtr<ID3D11ShaderResourceView> s[2]; ComPtr<ID3D11UnorderedAccessView> u[2]; int w = 0, h = 0; } lv[4];
    ComPtr<ID3D11Texture2D> vt[5]; ComPtr<ID3D11ShaderResourceView> vs[5]; ComPtr<ID3D11UnorderedAccessView> vu[5];
    ComPtr<ID3D11Texture2D> cost, q, qst, costSt; ComPtr<ID3D11UnorderedAccessView> costU, qU;
    int W = 0, H = 0, g8w = 0, g8h = 0, g16w = 0, g16h = 0, gw = 0, gh = 0, cellLog2 = 4, cur = 0;
    bool havePrev = false;
    // §REVIEW-1215 R050：Map 失敗（裝置移除／逾時）時記下來，不再解參考未初始化的 pData，
    // 由呼叫端檢查後以非 0 結束
    bool failed = false;

    struct alignas(16) CB { uint32_t src[2], dst[2], grid[2]; int32_t R3, level; float lam, step; uint32_t lin, flags; };

    ComPtr<ID3D11ComputeShader> compile(const QString& file, const char* entry) {
        ComPtr<ID3DBlob> code, msg;
        HRESULT hr = D3DCompileFromFile((const wchar_t*)file.utf16(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, "cs_5_0",
                                        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
        if (msg) fprintf(stderr, "[fruc-d3d11] %s: %.*s\n", entry, (int)msg->GetBufferSize(), (const char*)msg->GetBufferPointer());
        ComPtr<ID3D11ComputeShader> cs;
        if (SUCCEEDED(hr)) dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
        return cs;
    }
    bool tex(int w, int h, DXGI_FORMAT f, bool srv, ComPtr<ID3D11Texture2D>& t, ComPtr<ID3D11ShaderResourceView>* s, ComPtr<ID3D11UnorderedAccessView>& u) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = (std::max)(1, w); d.Height = (std::max)(1, h); d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | (srv ? D3D11_BIND_SHADER_RESOURCE : 0);
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &t))) return false;
        if (srv && FAILED(dev->CreateShaderResourceView(t.Get(), nullptr, &(*s)))) return false;
        return SUCCEEDED(dev->CreateUnorderedAccessView(t.Get(), nullptr, &u));
    }
    bool init(ID3D11Device* d, ID3D11DeviceContext* c, const QString& shaderDir, int w, int h, int cl2) {
        dev = d; ctx = c; W = w; H = h; cellLog2 = cl2;
        const QString f = QDir(shaderDir).filePath("flat_mv_cs.hlsl");
        csLuma = compile(f, "cs_luma"); csDown = compile(f, "cs_down"); csSearch = compile(f, "cs_search");
        csRefine = compile(f, "cs_refine"); csFinal = compile(f, "cs_final"); csPack = compile(f, "cs_pack");
        if (!csLuma || !csDown || !csSearch || !csRefine || !csFinal || !csPack) return false;
        D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = sizeof(CB); bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;
        // §FLAT-MV-GATHER：winCost 的 GatherRed 用點取樣＋CLAMP，邊界行為與 clamp(p, 0, m) 再 Load 一致
        D3D11_SAMPLER_DESC smp = {};
        smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxAnisotropy = 1;
        smp.ComparisonFunc = D3D11_COMPARISON_NEVER;
        smp.MinLOD = 0;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&smp, &samp))) return false;
        int lw = w / 2, lh = h / 2;
        for (auto& l : lv) {
            l.w = lw; l.h = lh;
            for (int i = 0; i < 2; i++) if (!tex(lw, lh, DXGI_FORMAT_R16_FLOAT, true, l.t[i], &l.s[i], l.u[i])) return false;
            lw = (lw + 1) / 2; lh = (lh + 1) / 2;
        }
        g8w = (w + 7) / 8; g8h = (h + 7) / 8;
        gw = (w + (1 << cellLog2) - 1) >> cellLog2; gh = (h + (1 << cellLog2) - 1) >> cellLog2;
        g16w = (w + 15) / 16; g16h = (h + 15) / 16;
        for (int i = 0; i < 5; i++) if (!tex(i == 0 ? g16w : g8w, i == 0 ? g16h : g8h, DXGI_FORMAT_R32G32_FLOAT, true, vt[i], &vs[i], vu[i])) return false;
        if (!tex(g8w, g8h, DXGI_FORMAT_R32_FLOAT, false, cost, nullptr, costU)) return false;
        if (!tex(gw, gh, DXGI_FORMAT_R16G16_SINT, false, q, nullptr, qU)) return false;
        D3D11_TEXTURE2D_DESC sd; q->GetDesc(&sd); sd.BindFlags = 0; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, &qst))) return false;
        D3D11_TEXTURE2D_DESC cd; cost->GetDesc(&cd); cd.BindFlags = 0; cd.Usage = D3D11_USAGE_STAGING; cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(dev->CreateTexture2D(&cd, nullptr, &costSt));
    }
    void setCb(uint32_t dw, uint32_t dh, uint32_t gx, uint32_t gy, int level, uint32_t flags = 0) {
        if (failed) return;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { failed = true; return; }
        CB v = {}; v.src[0] = W; v.src[1] = H; v.dst[0] = dw; v.dst[1] = dh; v.grid[0] = gx; v.grid[1] = gy; v.R3 = 8; v.level = level; v.lam = 0.0015f; v.step = 1.0f; v.lin = 0; v.flags = flags;
        memcpy(m.pData, &v, sizeof(v)); ctx->Unmap(cb.Get(), 0);
    }
    void disp(ID3D11ComputeShader* cs, std::initializer_list<ID3D11ShaderResourceView*> s, std::initializer_list<ID3D11UnorderedAccessView*> u, int nx, int ny) {
        if (failed) return;
        std::vector<ID3D11ShaderResourceView*> sv(s); std::vector<ID3D11UnorderedAccessView*> uv(u);
        ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
        ctx->CSSetSamplers(0, 1, samp.GetAddressOf());
        ctx->CSSetShaderResources(0, (UINT)sv.size(), sv.data()); ctx->CSSetUnorderedAccessViews(0, (UINT)uv.size(), uv.data(), nullptr);
        ctx->Dispatch((nx + 7) / 8, (ny + 7) / 8, 1);
        ID3D11ShaderResourceView* ns[3] = {}; ID3D11UnorderedAccessView* nu[2] = {}; ID3D11SamplerState* nsmp[1] = {};
        ctx->CSSetShaderResources(0, 3, ns); ctx->CSSetUnorderedAccessViews(0, 2, nu, nullptr); ctx->CSSetSamplers(0, 1, nsmp);
    }
    // 回傳 true＝有向量（有上一張）
    bool run(ID3D11ShaderResourceView* frame) {
        if (failed) return false;
        const int c = cur, p = 1 - c;
        setCb(lv[0].w, lv[0].h, 0, 0, 0); disp(csLuma.Get(), {frame}, {lv[0].u[c].Get()}, lv[0].w, lv[0].h);
        for (int l = 1; l < 4; l++) { setCb(lv[l].w, lv[l].h, 0, 0, 0); disp(csDown.Get(), {lv[l - 1].s[c].Get()}, {lv[l].u[c].Get()}, lv[l].w, lv[l].h); }
        const bool had = havePrev;
        if (had) {
            setCb(0, 0, g16w, g16h, 4); disp(csSearch.Get(), {lv[3].s[c].Get(), lv[3].s[p].Get()}, {vu[0].Get()}, g16w, g16h);
            setCb(0, 0, g8w, g8h, 3, 3u); disp(csRefine.Get(), {lv[2].s[c].Get(), lv[2].s[p].Get(), vs[0].Get()}, {vu[1].Get(), costU.Get()}, g8w, g8h);
            setCb(0, 0, g8w, g8h, 2, 1u); disp(csRefine.Get(), {lv[1].s[c].Get(), lv[1].s[p].Get(), vs[1].Get()}, {vu[2].Get(), costU.Get()}, g8w, g8h);
            setCb(0, 0, g8w, g8h, 1, 0u); disp(csRefine.Get(), {lv[0].s[c].Get(), lv[0].s[p].Get(), vs[2].Get()}, {vu[3].Get(), costU.Get()}, g8w, g8h);
            disp(csFinal.Get(), {lv[0].s[c].Get(), lv[0].s[p].Get(), vs[3].Get()}, {vu[4].Get()}, g8w, g8h);
            setCb(g8w, g8h, gw, gh, 1 << (cellLog2 - 3)); disp(csPack.Get(), {lv[0].s[c].Get(), lv[0].s[p].Get(), vs[4].Get()}, {qU.Get()}, gw, gh);
            ctx->CopyResource(qst.Get(), q.Get());
            ctx->CopyResource(costSt.Get(), cost.Get());
        }
        havePrev = true; cur = p;
        return had;
    }
    void readCost(std::vector<float>& out) {
        D3D11_MAPPED_SUBRESOURCE m; out.clear();
        if (FAILED(ctx->Map(costSt.Get(), 0, D3D11_MAP_READ, 0, &m))) { failed = true; return; }
        out.resize((size_t)g8w * g8h);
        for (int y = 0; y < g8h; y++) {
            const float* r = (const float*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            memcpy(&out[(size_t)y * g8w], r, (size_t)g8w * sizeof(float));
        }
        ctx->Unmap(costSt.Get(), 0);
    }
    void read(std::vector<int16_t>& qx, std::vector<int16_t>& qy) {
        if (failed) return;
        D3D11_MAPPED_SUBRESOURCE m = {};
        // §REVIEW-1215 R050：Map 失敗時 m.pData 是未初始化值，不可直接解參考
        if (FAILED(ctx->Map(qst.Get(), 0, D3D11_MAP_READ, 0, &m))) { failed = true; return; }
        qx.resize((size_t)gw * gh); qy.resize((size_t)gw * gh);
        for (int y = 0; y < gh; y++) {
            const int16_t* r = (const int16_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            for (int x = 0; x < gw; x++) { qx[(size_t)y * gw + x] = r[2 * x]; qy[(size_t)y * gw + x] = r[2 * x + 1]; }
        }
        ctx->Unmap(qst.Get(), 0);
    }
};

bool upload(Gpu& g, const QImage& img, ID3D11Texture2D* dst)
{
    // dst 可能有多個 mip（srv 後端）：只寫 mip 0
    QImage rgba = img.convertToFormat(QImage::Format_RGBA8888);
    g.ctx->UpdateSubresource(dst, 0, nullptr, rgba.constBits(), (UINT)rgba.bytesPerLine(), 0);
    return true;
}

bool saveTex(Gpu& g, ID3D11Texture2D* src, int w, int h, const QString& path)
{
    D3D11_TEXTURE2D_DESC d; src->GetDesc(&d);
    d.MipLevels = 1; d.BindFlags = 0; d.MiscFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &st))) return false;
    g.ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, src, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    QImage out(w, h, QImage::Format_RGBA8888);
    for (int y = 0; y < h; y++) memcpy(out.scanLine(y), (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
    g.ctx->Unmap(st.Get(), 0);
    if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM) out = out.rgbSwapped();
    return out.convertToFormat(QImage::Format_RGB888).save(path);
}

} // namespace

int runFrucOfflineD3D11(const QStringList& a)
{
    // a: [exe, fruc-offline, d3d11, seq, out, backend, adapter, (shaderDir)]
    if (a.size() < 7) {
        fprintf(stderr, "usage: fruc-offline d3d11 <seq_dir> <out_dir> <backend> <adapter> [shader_dir]\n");
        return 2;
    }
    const QString seqDir = a[3], outDir = a[4], backend = a[5], adapter = a[6];
    const QString shaderDir = a.size() > 7 ? a[7] : QString();
    QStringList files = QDir(seqDir).entryList(QStringList() << "*.png", QDir::Files, QDir::Name);
    if (files.size() < 5) { fprintf(stderr, "[fruc-d3d11] need >=5 frames\n"); return 3; }
    QDir().mkpath(outDir);
    QImage first(QDir(seqDir).filePath(files[0]));
    // §REVIEW-1215 R050：第一張讀不到時 W/H 是 0，不能在後面當合法尺寸繼續
    if (first.isNull() || first.width() <= 0 || first.height() <= 0) {
        fprintf(stderr, "[fruc-d3d11] unreadable frame %s\n", qPrintable(files[0]));
        return 3;
    }
    const int W = first.width(), H = first.height();

    Gpu g;
    if (!makeDevice(adapter, g)) { fprintf(stderr, "[fruc-d3d11] no adapter '%s'\n", qPrintable(adapter)); return 4; }
    fprintf(stderr, "[fruc-d3d11] adapter: %s (vendor 0x%04x) %dx%d backend=%s frames=%d\n", g.name.c_str(), g.vendor, W, H, qPrintable(backend), (int)files.size());

    IFRUCBackend* fb = nullptr;
    NvOFRUCWrapper* nv = nullptr;
    SrvAssistFRUC* srv = nullptr;
    bool extrap = false;
    if (backend.startsWith("generic")) {
        auto* gen = new GenericFRUC();
        gen->setQualityLevel(backend == "generic_q" ? 0 : backend == "generic_p" ? 2 : 1);
        if (!gen->initialize(g.dev.Get(), W, H)) { fprintf(stderr, "init failed\n"); return 5; }
        fb = gen;
    } else if (backend == "nvof") {
        nv = new NvOFRUCWrapper();
        if (!nv->initialize(g.dev.Get(), W, H)) { fprintf(stderr, "init failed\n"); return 5; }
    } else if (backend == "srv" || backend == "srvll" || backend == "srvconf" || backend == "blend") {
        extrap = backend == "srvll";
        srv = new SrvAssistFRUC(extrap ? SrvAssistFRUC::Mode::Extrap : SrvAssistFRUC::Mode::Interp);
        if (!srv->initialize(g.dev.Get(), W, H)) { fprintf(stderr, "init failed\n"); return 5; }
        fb = srv;
    } else {
        fprintf(stderr, "unknown backend\n");
        return 6;
    }

    ServerMv smv;
    const bool needMv = (backend == "srv" || backend == "srvll" || backend == "srvconf");
    const int cellLog2 = a.size() > 8 ? (std::clamp)(a[8].toInt(), 3, 5) : 4;  // 第 9 個參數：網格（3＝8 px、4＝16 px、5＝32 px）
    if (needMv && (shaderDir.isEmpty() || !smv.init(g.dev.Get(), g.ctx.Get(), shaderDir, W, H, cellLog2))) {
        fprintf(stderr, "[fruc-d3d11] server shader init failed (shader_dir=%s)\n", qPrintable(shaderDir));
        return 7;
    }
    // server 那邊讀的是原始畫面：另外一張 SRV 貼圖
    ComPtr<ID3D11Texture2D> srcTex;
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    {
        D3D11_TEXTURE2D_DESC d = {}; d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // §REVIEW-1215 R050：建立失敗時 srcTex 為空，後面 upload() 會拿 null 資源呼叫 UpdateSubresource
        if (FAILED(g.dev->CreateTexture2D(&d, nullptr, &srcTex))
                || FAILED(g.dev->CreateShaderResourceView(srcTex.Get(), nullptr, &srcSrv))) {
            fprintf(stderr, "[fruc-d3d11] failed to create source texture\n");
            return 10;
        }
    }

    Timer tClient, tServer;
    tClient.init(g.dev.Get());
    tServer.init(g.dev.Get());
    QJsonArray rows;
    std::vector<int16_t> qx, qy, pqx, pqy;
    std::vector<uint8_t> body, nal, dec;
    std::vector<float> xy, costv;
    bool r_lowconf = false;
    float r_resid = 0.0f;
    float r_lowratio = 0.0f;
    float r_speed = 0.0f;
    float r_tdelta = 0.0f;
    int pairs = 0;
    for (int i = 0; i + 1 < files.size(); i += 2) {
        QImage img(QDir(seqDir).filePath(files[i]));
        if (img.isNull() || img.width() != W || img.height() != H) { fprintf(stderr, "bad frame %s\n", qPrintable(files[i])); return 8; }
        // server：向量（原始畫面）
        double serverMs = -1.0;
        size_t wireBytes = 0;
        bool haveVec = false;
        if (needMv) {
            upload(g, img, srcTex.Get());
            tServer.begin(g.ctx.Get());
            const bool had = smv.run(srcSrv.Get());
            serverMs = tServer.end(g.ctx.Get());
            // §REVIEW-1215 R050：Map／Dispatch 失敗不要繼續用未初始化資料
            if (smv.failed) {
                fprintf(stderr, "[fruc-d3d11] server compute failed at pair %d\n", pairs);
                return 10;
            }
            if (had) {
                smv.read(qx, qy);
                if (smv.failed) {
                    fprintf(stderr, "[fruc-d3d11] server read failed at pair %d\n", pairs);
                    return 10;
                }
                flat_mv_wire::header_t h = {};
                h.version = flat_mv_wire::k_version; h.cell_log2 = (uint8_t)smv.cellLog2; h.step_q3 = 8;
                h.grid_w = (uint16_t)smv.gw; h.grid_h = (uint16_t)smv.gh; h.src_w = (uint16_t)W; h.src_h = (uint16_t)H;
                flat_mv_wire::encode(h, qx.data(), qy.data(), body);
                flat_mv_wire::wrap_sei(1, body, nal);
                wireBytes = nal.size();
                // 走一次 client 的剝除＋解碼（跟串流時一樣的路）
                std::vector<uint8_t> au = {0, 0, 0, 1, 0x02, 0x01, 0x55, 0x66};
                au.insert(au.end(), nal.begin(), nal.end());
                flat_mv_wire::header_t h2;
                std::vector<int16_t> dx, dy;
                if (flat_mv_wire::find_and_extract(au.data(), au.size(), 1, dec) < 0 || !flat_mv_wire::decode(dec.data(), dec.size(), h2, dx, dy)) {
                    fprintf(stderr, "[fruc-d3d11] wire round trip FAILED at pair %d\n", pairs);
                    return 9;
                }
                xy.resize(dx.size() * 2);
                for (size_t k = 0; k < dx.size(); k++) { xy[2 * k] = dx[k] * 1.0f; xy[2 * k + 1] = dy[k] * 1.0f; }
                haveVec = true;

                // §FLAT-FRUC-SRV-AUTO：跟正式 server 一樣的信心判斷（殘差＋零向量＋向量時間差）
                bool lowConf = false;
                if (backend == "srvconf") {
                    std::vector<float> cv;
                    smv.readCost(cv);
                    if (smv.failed) {
                        fprintf(stderr, "[fruc-d3d11] server cost read failed at pair %d\n", pairs);
                        return 10;
                    }
                    double sum = 0.0; size_t n = 0, low = 0;
                    for (int yy = 0; yy < smv.g8h; yy += 2) {
                        for (int xx = 0; xx < smv.g8w; xx += 2) {
                            const float v = cv[(size_t)yy * smv.g8w + xx];
                            sum += v; low += (v > 0.05f) ? 1 : 0; ++n;
                        }
                    }
                    const float meanResid = n ? (float)(sum / n) : 0.0f;
                    const float lowRatio = n ? (float)low / n : 0.0f;
                    double sp = 0.0;
                    for (size_t k = 0; k < qx.size(); k++) sp += std::abs((double)qx[k]) + std::abs((double)qy[k]);
                    const float meanSpeed = qx.empty() ? 0.0f : (float)(sp / (double)(qx.size() * 2));
                    const float tdelta = flat_mv_wire::temporal_delta(qx.data(), qy.data(), smv.gw, smv.gh,
                                                                       pqx.data(), pqy.data(),
                                                                       (int)pqx.size() ? smv.gw : 0, (int)pqy.size() ? smv.gh : 0);
                    lowConf = flat_mv_wire::low_confidence(meanResid, lowRatio, meanSpeed, tdelta);
                    r_lowconf = lowConf;
                    r_resid = meanResid;
                    r_lowratio = lowRatio;
                    r_speed = meanSpeed;
                    r_tdelta = tdelta;
                }
                pqx = qx; pqy = qy;
            }
        }
        // client：畫進後端的貼圖
        ComPtr<ID3D11Resource> rt;
        if (nv) nv->getCurrentRenderRTV()->GetResource(&rt); else fb->getRenderRTV()->GetResource(&rt);
        ComPtr<ID3D11Texture2D> rt2;
        rt.As(&rt2);
        upload(g, img, rt2.Get());
        if (srv) {
            srv->setRepeatMode(backend == "srvconf" && r_lowconf ? 2 : 0);
            srv->setField(haveVec ? xy.data() : nullptr, smv.gw, smv.gh, (float)(1 << smv.cellLog2));
        }
        const auto c0 = std::chrono::steady_clock::now();
        tClient.begin(g.ctx.Get());
        const bool has = nv ? nv->submitFrame(g.ctx.Get(), i / 60.0) : fb->submitFrame(g.ctx.Get(), i * 1000.0 / 60.0);
        const double clientMs = tClient.end(g.ctx.Get());
        const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
        if (has) {
            // 內插：補的是 i−1（上一張 i−2 與這一張 i 之間）；外推：補的是 i+1
            const int gtIdx = extrap ? i + 1 : i - 1;
            if (gtIdx >= 0 && gtIdx < files.size()) {
                ID3D11Texture2D* out = nv ? nv->getOutputTexture() : fb->getOutputTexture();
                if (nv) nv->acquireOutputMutex();
                saveTex(g, out, W, H, QDir(outDir).filePath(QString("f%1.png").arg(gtIdx, 5, 10, QChar('0'))));
                if (nv) nv->releaseOutputMutex();
                QJsonObject r;
                r["gt"] = gtIdx;
                r["client_gpu_ms"] = clientMs;
                r["client_cpu_ms"] = cpuMs;
                if (needMv) { r["server_gpu_ms"] = serverMs; r["wire_bytes"] = (double)wireBytes; r["have_vec"] = haveVec; }
                if (backend == "srvconf") { r["low_confidence"] = r_lowconf; r["mean_resid"] = (double)r_resid; r["low_ratio"] = (double)r_lowratio; r["mean_speed"] = (double)r_speed; r["temporal_delta"] = (double)r_tdelta; }
                rows.append(r);
                pairs++;
            }
        }
    }
    QJsonObject root;
    root["adapter"] = QString::fromStdString(g.name);
    root["vendor"] = (int)g.vendor;
    root["backend"] = backend;
    root["width"] = W;
    root["height"] = H;
    root["rows"] = rows;
    QFile jf(QDir(outDir).filePath("timing.json"));
    jf.open(QIODevice::WriteOnly);
    jf.write(QJsonDocument(root).toJson());
    jf.close();
    fprintf(stderr, "[fruc-d3d11] done: %d synthesized frames -> %s\n", pairs, qPrintable(outDir));
    return 0;
}

#else
#include <QStringList>
int runFrucOfflineD3D11(const QStringList&) { return 10; }
#endif
