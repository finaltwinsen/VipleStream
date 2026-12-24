// 主機協力補幀的 D3D11 後端在有黑邊的補幀貼圖上的測試（§FRUC-VIDEO-RECT、§FLAT-FRUC-SRV-AUTO）。
// 編進正式的 srvfruc.cpp，跑正式的 d3d11_srvfruc_warp.fxc，裝置用 WARP（軟體），不需要 GPU、不開視窗。
//
//   1. 用正式的頂點 shader 把影片的四邊形畫進補幀貼圖大小的 RT，讀回實際畫到的像素，對照 SrvWarp::sampleBounds()。
//   2. 合成場景（平移、旋轉、放大）：畫好上一張與這一張、給正確的主機向量，補出來的中間張跟真值比 PSNR；
//      同時用「修正前的換算」（整張貼圖、網格從左上角起算）跑一次當對照。以畫面中心放大時，修正前的縮放誤差與
//      原點誤差剛好互相抵消（PSNR 相同），只看得出黑邊混進邊緣，所以另外要有平移與旋轉。
//   3. 信心不足：外推重複這一張、內插重複上一張。
//   4. §REVIEW-1224 P6-6：有向量與沒有向量交錯時，向量貼圖不重建，沒有向量的那一張仍當成零向量。
//   5. §REVIEW-1224 P6-7：10-bit 串流時補幀貼圖是 10-bit，細緻的漸層不會掉到 256 階（8-bit 當對照）。
//   6. §FRUC-SESSION：停補一段時間後 restart()，補出來的畫面不會混到停補之前的那一張。
//   7. §REVIEW-1224 P10-4：前後兩張在同一點差很多時（暗處出現白色的東西），補出來的是兩張的平均，不是黑點。
//   8. §REVIEW-1224 P6-9：第二張輸出只有三倍時才有，兩倍、三倍來回切換後補出來的跟全新的後端一樣。
//   9. §REVIEW-1224 P6-8：resize() 之後跟全新的後端一樣；建不起來時舊的那組一張都不換、補幀不中斷。
#include "SDL_log.h"
#include "path.h"

#include "srvfruc.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;

std::string g_ShaderDir;

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

namespace {

ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;

struct Ndc { float x, y, w, h; };

// 跟 D3D11VARenderer::bindVideoVertexBuffer 同一套算法（等比置中）
Ndc letterbox(int srcW, int srcH, int winW, int winH)
{
    int x = 0, y = 0, w = winW, h = winH;
    const int fitH = (int)std::ceil((float)winW * (float)srcH / (float)srcW);
    const int fitW = (int)std::ceil((float)winH * (float)srcW / (float)srcH);
    if (fitH > winH) {
        x += (winW - fitW) / 2;
        w = fitW;
    }
    else {
        y += (winH - fitH) / 2;
        h = fitH;
    }
    return {(float)x / ((float)winW / 2.0f) - 1.0f, (float)y / ((float)winH / 2.0f) - 1.0f,
            (float)w / ((float)winW / 2.0f), (float)h / ((float)winH / 2.0f)};
}

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // RGBA
    Image() = default;
    Image(int w_, int h_) : w(w_), h(h_), px((size_t)w_ * h_ * 4, 0) {}
    uint8_t* at(int x, int y) { return &px[((size_t)y * w + x) * 4]; }
    const uint8_t* at(int x, int y) const { return &px[((size_t)y * w + x) * 4]; }
};

Image readback(ID3D11Texture2D* tex)
{
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st;
    Image img((int)d.Width, (int)d.Height);
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) {
        CHECK(false);
        return img;
    }
    g_ctx->CopyResource(st.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        CHECK(false);
        return img;
    }
    for (int y = 0; y < img.h; ++y) {
        memcpy(img.at(0, y), (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)img.w * 4);
    }
    g_ctx->Unmap(st.Get(), 0);
    return img;
}

// ---------------------------------------------------------------- 1. 實際光柵化 vs sampleBounds
void testBoundsAgainstRasterizer()
{
    const QByteArray vsBytes = Path::readDataFile("d3d11_vertex.fxc");
    ComPtr<ID3D11VertexShader> vs;
    CHECK(!vsBytes.isEmpty() && SUCCEEDED(g_dev->CreateVertexShader(vsBytes.constData(), vsBytes.size(), nullptr, &vs)));
    const char ps[] = "float4 main() : SV_TARGET { return float4(1, 1, 1, 1); }";
    ComPtr<ID3DBlob> psBlob, err;
    CHECK(SUCCEEDED(D3DCompile(ps, sizeof(ps) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &err)));
    ComPtr<ID3D11PixelShader> pshader;
    CHECK(SUCCEEDED(g_dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &pshader)));
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D11InputLayout> layout;
    CHECK(SUCCEEDED(g_dev->CreateInputLayout(il, 2, vsBytes.constData(), vsBytes.size(), &layout)));

    const int windows[][2] = {{2560, 1600}, {1280, 800}, {1367, 901}, {2560, 1080}, {800, 1203}, {1921, 1081}, {3440, 1440}};
    int exact = 0, total = 0;
    for (auto& win : windows) {
        const int texW = win[0] < 1920 ? win[0] : 1920;
        const int texH = win[1] < 1080 ? win[1] : 1080;
        const Ndc n = letterbox(1920, 1080, win[0], win[1]);
        const float verts[] = {n.x, n.y, 0, 1, n.x, n.y + n.h, 0, 0, n.x + n.w, n.y, 1, 1, n.x + n.w, n.y + n.h, 1, 0};
        const uint32_t idx[] = {0, 1, 2, 3, 2, 1};
        D3D11_BUFFER_DESC bd = {sizeof(verts), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA sd = {verts, 0, 0};
        ComPtr<ID3D11Buffer> vb, ib;
        g_dev->CreateBuffer(&bd, &sd, &vb);
        bd.ByteWidth = sizeof(idx);
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        sd.pSysMem = idx;
        g_dev->CreateBuffer(&bd, &sd, &ib);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)texW;
        td.Height = (UINT)texH;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> rt;
        ComPtr<ID3D11RenderTargetView> rtv;
        g_dev->CreateTexture2D(&td, nullptr, &rt);
        g_dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
        const float black[4] = {0, 0, 0, 1};
        g_ctx->ClearRenderTargetView(rtv.Get(), black);
        g_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp = {0, 0, (float)texW, (float)texH, 0, 1};
        g_ctx->RSSetViewports(1, &vp);
        g_ctx->IASetInputLayout(layout.Get());
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        UINT stride = 16, offset = 0;
        g_ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        g_ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        g_ctx->VSSetShader(vs.Get(), nullptr, 0);
        g_ctx->PSSetShader(pshader.Get(), nullptr, 0);
        g_ctx->DrawIndexed(6, 0, 0);
        ID3D11RenderTargetView* none = nullptr;
        g_ctx->OMSetRenderTargets(1, &none, nullptr);

        const Image img = readback(rt.Get());
        int x0 = texW, x1 = -1, y0 = texH, y1 = -1;
        for (int y = 0; y < texH; ++y) {
            for (int x = 0; x < texW; ++x) {
                if (img.at(x, y)[0] > 127) {
                    x0 = x < x0 ? x : x0;
                    x1 = x > x1 ? x : x1;
                    y0 = y < y0 ? y : y0;
                    y1 = y > y1 ? y : y1;
                }
            }
        }
        const SrvWarp::Bounds b = SrvWarp::sampleBounds(SrvWarp::videoRectFromNdc(n.x, n.y, n.w, n.h, texW, texH), texW, texH);
        // 不可以把沒畫到的像素算進影片；邊緣壓在像素中心附近時容許少算一排
        CHECK(b.minX - 0.5f >= (float)x0 && b.minX - 0.5f <= (float)x0 + 1);
        CHECK(b.minY - 0.5f >= (float)y0 && b.minY - 0.5f <= (float)y0 + 1);
        CHECK(b.maxX - 0.5f <= (float)x1 && b.maxX - 0.5f >= (float)x1 - 1);
        CHECK(b.maxY - 0.5f <= (float)y1 && b.maxY - 0.5f >= (float)y1 - 1);
        const bool same = b.minX == x0 + 0.5f && b.minY == y0 + 0.5f && b.maxX == x1 + 0.5f && b.maxY == y1 + 0.5f;
        exact += same ? 1 : 0;
        total++;
        std::printf("  window %dx%d texture %dx%d: drawn x %d..%d y %d..%d%s\n", win[0], win[1], texW, texH, x0, x1, y0, y1,
                    same ? "" : " (bounds one row smaller)");
    }
    std::printf("raster: %d/%d windows match exactly\n", exact, total);
    CHECK(exact >= total - 1);
}

// ---------------------------------------------------------------- 2. 合成場景
struct Motion {
    const char* name;
    float zoom;    // 每張放大多少（以畫面中心為準）
    float angle;   // 每張旋轉多少（弧度，以畫面中心為準）
    float dx, dy;  // 每張平移（擷取像素）
};

// 有細節、平滑的圖樣（連續函數，任何位置都能取值）
void pattern(float x, float y, float* rgb)
{
    rgb[0] = 0.5f + 0.22f * std::sin(x * 0.11f) + 0.22f * std::sin(y * 0.13f + 1.0f);
    rgb[1] = 0.5f + 0.22f * std::sin((x + y) * 0.07f) + 0.2f * std::sin(x * 0.031f);
    rgb[2] = 0.5f + 0.22f * std::sin((x - y) * 0.09f + 2.0f) + 0.2f * std::sin(y * 0.027f);
}

constexpr int kSrcW = 1920, kSrcH = 1080;

// time 時在 (x, y) 看到的內容，time＝0 時在哪裡
void originAt(const Motion& m, float time, float x, float y, float* ox, float* oy)
{
    const float cx = kSrcW * 0.5f, cy = kSrcH * 0.5f;
    const float s = 1.0f + m.zoom * time;
    const float c = std::cos(-m.angle * time), sn = std::sin(-m.angle * time);
    const float px = (x - m.dx * time - cx) / s, py = (y - m.dy * time - cy) / s;
    *ox = cx + px * c - py * sn;
    *oy = cy + px * sn + py * c;
}

void sceneAt(const Motion& m, float time, float x, float y, float* rgb)
{
    float ox, oy;
    originAt(m, time, x, y, &ox, &oy);
    pattern(ox, oy, rgb);
}

// 主機送的向量＝上一張（time＝0）的位置 − 這一張（time＝1）的位置
void serverField(const Motion& m, int cell, std::vector<float>& xy, int& gw, int& gh)
{
    gw = (kSrcW + cell - 1) / cell;
    gh = (kSrcH + cell - 1) / cell;
    xy.resize((size_t)gw * gh * 2);
    for (int j = 0; j < gh; ++j) {
        for (int i = 0; i < gw; ++i) {
            const float x = (i + 0.5f) * cell, y = (j + 0.5f) * cell;
            float ox, oy;
            originAt(m, 1.0f, x, y, &ox, &oy);
            xy[((size_t)j * gw + i) * 2] = ox - x;
            xy[((size_t)j * gw + i) * 2 + 1] = oy - y;
        }
    }
}

Image drawScene(const Motion& m, float time, const SrvWarp::Rect& r, const SrvWarp::Bounds& b, int w, int h)
{
    Image img(w, h);
    const SrvWarp::Scale s = SrvWarp::fieldScale(r, kSrcW, kSrcH);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = img.at(x, y);
            p[3] = 255;
            const float px = x + 0.5f, py = y + 0.5f;
            if (px < b.minX || px > b.maxX || py < b.minY || py > b.maxY) {
                continue;
            }
            float rgb[3];
            sceneAt(m, time, (px - r.left) / s.x, (py - r.top) / s.y, rgb);
            for (int c = 0; c < 3; ++c) {
                p[c] = (uint8_t)std::lround(std::fmin(std::fmax(rgb[c], 0.0f), 1.0f) * 255.0f);
            }
        }
    }
    return img;
}

double psnr(const Image& a, const Image& b, const SrvWarp::Bounds& bo, int insetRows)
{
    double sum = 0;
    size_t n = 0;
    for (int y = (int)(bo.minY) + insetRows; y <= (int)bo.maxY - insetRows; ++y) {
        for (int x = (int)bo.minX; x <= (int)bo.maxX; ++x) {
            for (int c = 0; c < 3; ++c) {
                const double d = (double)a.at(x, y)[c] - b.at(x, y)[c];
                sum += d * d;
                n++;
            }
        }
    }
    const double mse = n ? sum / (double)n : 0;
    return mse > 0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
}

// 最上與最下 rows 排的平均絕對誤差（黑邊有沒有混進來）
double edgeError(const Image& a, const Image& b, const SrvWarp::Bounds& bo, int rows)
{
    double sum = 0;
    size_t n = 0;
    for (int k = 0; k < rows; ++k) {
        const int ys[2] = {(int)bo.minY + k, (int)bo.maxY - k};
        for (int y : ys) {
            for (int x = (int)bo.minX; x <= (int)bo.maxX; ++x) {
                for (int c = 0; c < 3; ++c) {
                    sum += std::abs((int)a.at(x, y)[c] - (int)b.at(x, y)[c]);
                    n++;
                }
            }
        }
    }
    return n ? sum / (double)n : 0;
}

bool barsBlack(const Image& a, const SrvWarp::Bounds& bo)
{
    for (int y = 0; y < a.h; ++y) {
        for (int x = 0; x < a.w; ++x) {
            const bool inside = x + 0.5f >= bo.minX && x + 0.5f <= bo.maxX && y + 0.5f >= bo.minY && y + 0.5f <= bo.maxY;
            const uint8_t* p = a.at(x, y);
            if (!inside && (p[0] || p[1] || p[2])) {
                return false;
            }
        }
    }
    return true;
}

// 用正式的後端補一張。fixedMapping＝false 時用修正前的換算（整張貼圖、網格從左上角起算）
Image interpolate(SrvAssistFRUC::Mode mode, const Image& prev, const Image& cur, const Motion& m, const SrvWarp::Rect& r,
                  bool fixedMapping, bool lowConfidence)
{
    SrvAssistFRUC fruc(mode);
    CHECK(fruc.initialize(g_dev.Get(), (uint32_t)prev.w, (uint32_t)prev.h));
    const SrvWarp::Rect whole = {0, 0, (float)prev.w, (float)prev.h};
    const SrvWarp::Rect use = fixedMapping ? r : whole;
    const Image* frames[2] = {&prev, &cur};
    for (int i = 0; i < 2; ++i) {
        g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, frames[i]->px.data(), (UINT)(prev.w * 4), 0);
        fruc.setVideoRect(use);
        fruc.setRepeat(false);
        if (i == 1 && lowConfidence) {
            fruc.setRepeat(true);
            fruc.setField(nullptr, 0, 0, 0);
        }
        else if (i == 1) {
            const int cell = 16;
            std::vector<float> xy;
            int gw = 0, gh = 0;
            serverField(m, cell, xy, gw, gh);
            const SrvWarp::Scale s = SrvWarp::fieldScale(use, kSrcW, kSrcH);
            for (size_t k = 0; k + 1 < xy.size(); k += 2) {
                xy[k] *= s.x;
                xy[k + 1] *= s.y;
            }
            fruc.setField(xy.data(), gw, gh, cell * s.x, cell * s.y);
        }
        const bool has = fruc.submitFrame(g_ctx.Get(), i * 16.7);
        CHECK(has == (i == 1 || mode == SrvAssistFRUC::Mode::Extrap));
    }
    return readback(fruc.getOutputTexture());
}

// minGain：PSNR 至少要比修正前好多少；< 0＝沒有黑邊，換算前後要逐位元組相同
void testScene(const char* label, int winW, int winH, const Motion& m, SrvAssistFRUC::Mode mode, double minPsnr, double minGain)
{
    const int texW = winW < kSrcW ? winW : kSrcW;
    const int texH = winH < kSrcH ? winH : kSrcH;
    const Ndc n = letterbox(kSrcW, kSrcH, winW, winH);
    const SrvWarp::Rect r = SrvWarp::videoRectFromNdc(n.x, n.y, n.w, n.h, texW, texH);
    const SrvWarp::Bounds b = SrvWarp::sampleBounds(r, texW, texH);
    const Image prev = drawScene(m, 0.0f, r, b, texW, texH);
    const Image cur = drawScene(m, 1.0f, r, b, texW, texH);
    const bool extrap = mode == SrvAssistFRUC::Mode::Extrap;
    const Image truth = drawScene(m, extrap ? 1.5f : 0.5f, r, b, texW, texH);
    const Image now = interpolate(mode, prev, cur, m, r, true, false);
    const Image old = interpolate(mode, prev, cur, m, r, false, false);
    // 位移到影片外的那幾排沒有真值（內容從畫面外進來），PSNR 只算裡面
    const int inset = 40;
    const double pNew = psnr(now, truth, b, inset), pOld = psnr(old, truth, b, inset);
    const double eNew = edgeError(now, truth, b, 4), eOld = edgeError(old, truth, b, 4);
    std::printf("  %-22s %-10s window %dx%d: PSNR %.2f dB (before %.2f), edge error %.1f (before %.1f)\n", label, m.name,
                winW, winH, pNew, pOld, eNew, eOld);
    CHECK(pNew >= minPsnr);
    CHECK(barsBlack(now, b));
    if (minGain >= 0) {
        CHECK(pNew >= pOld + minGain - 0.05);
        CHECK(eNew <= eOld + 0.5);
    }
    else {
        CHECK(now.px == old.px);
    }
}

void testLowConfidence()
{
    const Motion m = {"zoom", 0.04f, 0.0f, 0.0f, 0.0f};
    const Ndc n = letterbox(kSrcW, kSrcH, 1280, 800);
    const SrvWarp::Rect r = SrvWarp::videoRectFromNdc(n.x, n.y, n.w, n.h, 1280, 800);
    const SrvWarp::Bounds b = SrvWarp::sampleBounds(r, 1280, 800);
    const Image prev = drawScene(m, 0.0f, r, b, 1280, 800);
    const Image cur = drawScene(m, 1.0f, r, b, 1280, 800);
    CHECK(prev.px != cur.px);
    CHECK(interpolate(SrvAssistFRUC::Mode::Interp, prev, cur, m, r, true, true).px == prev.px);
    CHECK(interpolate(SrvAssistFRUC::Mode::Extrap, prev, cur, m, r, true, true).px == cur.px);
}

// §REVIEW-1224 P6-6：有向量 → 靜止 → 有向量。大張向量貼圖要一直是同一張；靜止那張的結果要跟「從沒給過向量」一樣
// （＝沒有殘留上一次的向量），之後再給向量也要跟第一次一樣。
void testFieldKeptAcrossStillFrames()
{
    const Motion m = {"pan", 0.0f, 0.0f, 22.0f, -30.0f};
    const SrvWarp::Rect r = {0, 0, 1280, 720};
    const SrvWarp::Bounds b = SrvWarp::sampleBounds(r, 1280, 720);
    const Image prev = drawScene(m, 0.0f, r, b, 1280, 720);
    const Image cur = drawScene(m, 1.0f, r, b, 1280, 720);
    const SrvWarp::Scale s = SrvWarp::fieldScale(r, kSrcW, kSrcH);
    const int cell = 16;
    std::vector<float> xy;
    int gw = 0, gh = 0;
    serverField(m, cell, xy, gw, gh);
    for (size_t k = 0; k + 1 < xy.size(); k += 2) {
        xy[k] *= s.x;
        xy[k + 1] *= s.y;
    }
    SrvAssistFRUC fruc(SrvAssistFRUC::Mode::Interp);
    CHECK(fruc.initialize(g_dev.Get(), 1280, 720));
    CHECK(fruc.fieldTexture() == nullptr);
    // prev → cur 為一組；withField 決定 cur 那張帶不帶向量
    auto pair = [&](bool withField) {
        for (int i = 0; i < 2; ++i) {
            g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, (i ? cur : prev).px.data(), 1280 * 4, 0);
            fruc.setRepeat(false);
            if (i == 1 && withField) {
                fruc.setField(xy.data(), gw, gh, cell * s.x, cell * s.y);
            }
            else {
                fruc.setField(nullptr, 0, 0, 0);
            }
            fruc.submitFrame(g_ctx.Get(), 0);
        }
        return readback(fruc.getOutputTexture());
    };
    const Image still0 = pair(false);
    CHECK(!fruc.lastHadVectors());
    const Image moved0 = pair(true);
    ID3D11Texture2D* const field = fruc.fieldTexture();
    CHECK(field != nullptr && fruc.lastHadVectors());
    const Image still1 = pair(false);
    CHECK(fruc.fieldTexture() == field && !fruc.lastHadVectors());
    const Image moved1 = pair(true);
    CHECK(fruc.fieldTexture() == field);
    CHECK(still0.px == still1.px);
    CHECK(moved0.px == moved1.px);
    CHECK(still0.px != moved0.px);
    std::printf("field texture kept across frames without vectors: %s\n", fruc.fieldTexture() == field ? "yes" : "no");
}

// §REVIEW-1224 P6-7：把 1024 階的漸層畫進補幀貼圖（同一張送兩次、沒有向量），數補幀輸出剩下幾階
int gradientLevels(SrvAssistFRUC::Mode mode, bool tenBit)
{
    constexpr int W = 1024, H = 16;
    SrvAssistFRUC fruc(mode);
    fruc.setTenBit(tenBit);
    CHECK(fruc.initialize(g_dev.Get(), W, H));
    CHECK(fruc.tenBit() == tenBit);
    std::vector<uint32_t> row((size_t)W * H);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const uint32_t v = tenBit ? (uint32_t)x : (uint32_t)std::lround(x * 255.0 / 1023.0);
            row[(size_t)y * W + x] = tenBit ? (v | v << 10 | v << 20 | 3u << 30) : (v | v << 8 | v << 16 | 255u << 24);
        }
    }
    for (int i = 0; i < 2; ++i) {
        g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, row.data(), W * 4, 0);
        fruc.setField(nullptr, 0, 0, 0);
        fruc.submitFrame(g_ctx.Get(), 0);
    }
    const Image out = readback(fruc.getOutputTexture());  // 兩種格式都是每像素 4 位元組
    std::vector<bool> seen(1024, false);
    int levels = 0, worst = 0;
    for (int x = 0; x < W; ++x) {
        uint32_t p = 0;
        memcpy(&p, out.at(x, H / 2), 4);
        const int got = (int)(tenBit ? (p & 1023u) : (p & 255u));
        const int want = (int)(row[(size_t)(H / 2) * W + x] & (tenBit ? 1023u : 255u));
        worst = std::abs(got - want) > worst ? std::abs(got - want) : worst;
        if (!seen[(size_t)got]) {
            seen[(size_t)got] = true;
            levels++;
        }
    }
    CHECK(worst <= 1);
    return levels;
}

// §FRUC-SESSION：停補期間的畫面不經過補幀後端。restart() 之後的第一張不可以拿停補之前的那一張來補：兩倍內插不補、
// 三倍內插兩張都是這一張、外推本來就只看這一張；第二張起要跟全新的後端一樣。
void testRestartAfterPause()
{
    const int failuresBefore = g_failures;
    const Motion m = {"pan", 0.0f, 0.0f, 22.0f, -30.0f};
    const SrvWarp::Rect r = {0, 0, 1280, 720};
    const SrvWarp::Bounds b = SrvWarp::sampleBounds(r, 1280, 720);
    const Image before = drawScene(m, 9.0f, r, b, 1280, 720);  // 停補之前的畫面
    const Image prev = drawScene(m, 0.0f, r, b, 1280, 720);
    const Image cur = drawScene(m, 1.0f, r, b, 1280, 720);
    auto submit = [](SrvAssistFRUC& fruc, const Image& frame) {
        g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, frame.px.data(), 1280 * 4, 0);
        fruc.setField(nullptr, 0, 0, 0);
        return fruc.submitFrame(g_ctx.Get(), 0);
    };
    auto second = [](SrvAssistFRUC& fruc) {
        ComPtr<ID3D11Resource> res;
        ComPtr<ID3D11Texture2D> tex;
        fruc.getOutputSRV2()->GetResource(&res);
        res.As(&tex);
        return readback(tex.Get());
    };
    for (const auto mode : {SrvAssistFRUC::Mode::Interp, SrvAssistFRUC::Mode::Extrap}) {
        const bool extrap = mode == SrvAssistFRUC::Mode::Extrap;
        for (const bool triple : {false, true}) {
            SrvAssistFRUC fresh(mode), fruc(mode);
            CHECK(fresh.initialize(g_dev.Get(), 1280, 720) && fruc.initialize(g_dev.Get(), 1280, 720));
            fresh.setEffectiveTriple(triple);
            fruc.setEffectiveTriple(triple);
            submit(fruc, before);
            CHECK(submit(fruc, before));
            // 對照：沒有 restart() 時，內插的第一張會混到停補之前的畫面
            CHECK(submit(fruc, prev));
            CHECK((readback(fruc.getOutputTexture()).px == prev.px) == extrap);
            submit(fruc, before);

            fruc.restart();
            CHECK(fruc.lastInterpCount() == 0 && fruc.getLastWarpTimeMs() == 0.0);
            submit(fresh, prev);
            const bool has = submit(fruc, prev);
            CHECK(has == (extrap || triple));
            CHECK(fruc.lastInterpCount() == (has ? (triple ? 2 : 1) : 0));
            if (has) {
                CHECK(readback(fruc.getOutputTexture()).px == prev.px);
                CHECK(!triple || second(fruc).px == prev.px);
            }
            CHECK(submit(fresh, cur) && submit(fruc, cur));
            CHECK(readback(fruc.getOutputTexture()).px == readback(fresh.getOutputTexture()).px);
            CHECK(!triple || second(fruc).px == second(fresh).px);
        }
    }
    std::printf("restart after a pause: %s\n", g_failures == failuresBefore ? "no trace of the picture from before it" : "FAILED");
}

bool submitStill(SrvAssistFRUC& fruc, const Image& frame)
{
    g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, frame.px.data(), (UINT)frame.w * 4, 0);
    fruc.setField(nullptr, 0, 0, 0);
    return fruc.submitFrame(g_ctx.Get(), 0);
}

Image readSrv(ID3D11ShaderResourceView* srv)
{
    if (srv == nullptr) {
        CHECK(false);
        return Image();
    }
    ComPtr<ID3D11Resource> res;
    ComPtr<ID3D11Texture2D> tex;
    srv->GetResource(&res);
    res.As(&tex);
    return readback(tex.Get());
}

// 兩個後端送一樣的兩張，補出來的要一樣
void checkSameOutput(SrvAssistFRUC& a, SrvAssistFRUC& b, const Image& prev, const Image& cur, bool triple)
{
    submitStill(a, prev);
    submitStill(b, prev);
    CHECK(submitStill(a, cur) && submitStill(b, cur));
    CHECK(a.lastInterpCount() == (triple ? 2 : 1) && b.lastInterpCount() == a.lastInterpCount());
    CHECK(readSrv(a.getOutputSRV()).px == readSrv(b.getOutputSRV()).px);
    CHECK(!triple || readSrv(a.getOutputSRV2()).px == readSrv(b.getOutputSRV2()).px);
    CHECK(readSrv(a.getLastRenderSRV()).px == cur.px);
}

// §REVIEW-1224 P6-9
void testSecondOutputOnlyForTriple()
{
    const Motion m = {"pan", 0.0f, 0.0f, 22.0f, -30.0f};
    const SrvWarp::Rect r = {0, 0, 1280, 720};
    const SrvWarp::Bounds b = SrvWarp::sampleBounds(r, 1280, 720);
    const Image prev = drawScene(m, 0.0f, r, b, 1280, 720);
    const Image cur = drawScene(m, 1.0f, r, b, 1280, 720);
    SrvAssistFRUC fruc(SrvAssistFRUC::Mode::Interp);
    CHECK(fruc.initialize(g_dev.Get(), 1280, 720));
    CHECK(fruc.getOutputSRV2() == nullptr && !fruc.effectiveTriple());
    for (const bool triple : {false, true, true, false, true}) {
        CHECK(fruc.setEffectiveTriple(triple));
        CHECK((fruc.getOutputSRV2() != nullptr) == triple && fruc.effectiveTriple() == triple);
        SrvAssistFRUC fresh(SrvAssistFRUC::Mode::Interp);
        CHECK(fresh.initialize(g_dev.Get(), 1280, 720) && fresh.setEffectiveTriple(triple));
        checkSameOutput(fruc, fresh, prev, cur, triple);
    }
    fruc.destroy();
    CHECK(fruc.getOutputSRV2() == nullptr && !fruc.effectiveTriple());
}

// §REVIEW-1224 P6-8
void testResize()
{
    const Motion m = {"pan", 0.0f, 0.0f, 22.0f, -30.0f};
    auto scene = [&](float t, int w, int h) {
        const SrvWarp::Rect r = {0, 0, (float)w, (float)h};
        return drawScene(m, t, r, SrvWarp::sampleBounds(r, w, h), w, h);
    };
    const Image small0 = scene(5.0f, 640, 360), small1 = scene(6.0f, 640, 360);
    const Image prev = scene(0.0f, 1280, 720), cur = scene(1.0f, 1280, 720);
    for (const auto mode : {SrvAssistFRUC::Mode::Interp, SrvAssistFRUC::Mode::Extrap}) {
        for (const bool triple : {false, true}) {
            SrvAssistFRUC fruc(mode), fresh(mode);
            CHECK(fruc.initialize(g_dev.Get(), 640, 360) && fruc.setEffectiveTriple(triple));
            CHECK(fresh.initialize(g_dev.Get(), 1280, 720) && fresh.setEffectiveTriple(triple));
            submitStill(fruc, small0);
            CHECK(submitStill(fruc, small1));

            // 建不起來：什麼都不變，下一張照補。用不合法的尺寸來失敗：WARP 真的配不到記憶體時，下一次派送整個裝置就移除了
            ID3D11Texture2D* const out = fruc.getOutputTexture();
            ID3D11Texture2D* const render = fruc.getRenderTexture();
            ID3D11ShaderResourceView* const out2 = fruc.getOutputSRV2();
            CHECK(!fruc.resize(0, 720));
            CHECK(fruc.getOutputTexture() == out && fruc.getRenderTexture() == render && fruc.getOutputSRV2() == out2);
            CHECK(fruc.effectiveTriple() == triple);
            CHECK(submitStill(fruc, small0));
            CHECK(readSrv(fruc.getLastRenderSRV()).px == small0.px);

            CHECK(fruc.resize(1280, 720));
            CHECK(fruc.effectiveTriple() == triple && (fruc.getOutputSRV2() != nullptr) == triple);
            CHECK(fruc.lastInterpCount() == 0 && fruc.getLastWarpTimeMs() == 0.0);
            // 換完的第一張：新貼圖裡沒有上一張，兩倍內插不補，其他的補出來就是這一張
            const bool has = submitStill(fruc, prev);
            CHECK(has == (mode == SrvAssistFRUC::Mode::Extrap || triple));
            CHECK(readSrv(fruc.getLastRenderSRV()).px == prev.px);
            CHECK(!has || readSrv(fruc.getOutputSRV()).px == prev.px);
            CHECK(!has || !triple || readSrv(fruc.getOutputSRV2()).px == prev.px);
            checkSameOutput(fruc, fresh, prev, cur, triple);
        }
    }
}

void testTenBit()
{
    const int i8 = gradientLevels(SrvAssistFRUC::Mode::Interp, false);
    const int i10 = gradientLevels(SrvAssistFRUC::Mode::Interp, true);
    const int e10 = gradientLevels(SrvAssistFRUC::Mode::Extrap, true);
    std::printf("gradient levels kept by the interpolated frame: 8-bit %d, 10-bit %d (extrapolate %d)\n", i8, i10, e10);
    CHECK(i8 <= 256);
    CHECK(i10 >= 1000 && e10 >= 1000);
}

// §REVIEW-1224 P10-4：上一張全黑、這一張全是 level，每個取樣位置的前後兩張都差很多。以前每個候選的權重都接近 0，
// 總和小到被分母的下限吃掉，補出來就是黑的（level 235 時只剩 7）；正確的是兩張的平均。
void testHighContrast()
{
    const int cell = 16;
    const int gw = (kSrcW + cell - 1) / cell, gh = (kSrcH + cell - 1) / cell;
    std::printf("bright on black, expected half:");
    for (int uniform = 0; uniform < 2; ++uniform) {  // 四鄰一致、四鄰不一致兩條路
        std::vector<float> xy((size_t)gw * gh * 2);
        for (int k = 0; k < gw * gh; ++k) {
            xy[(size_t)k * 2] = uniform ? 8.0f : 8.0f + (float)((k % gw + k / gw) % 2) * 6.0f;
            xy[(size_t)k * 2 + 1] = 3.0f;
        }
        for (int level : {96, 170, 210, 235, 255}) {
            SrvAssistFRUC fruc(SrvAssistFRUC::Mode::Interp);
            CHECK(fruc.initialize(g_dev.Get(), kSrcW, kSrcH));
            for (int i = 0; i < 2; ++i) {
                const uint32_t v = i ? (uint32_t)level : 0u;
                const std::vector<uint32_t> px((size_t)kSrcW * kSrcH, v | v << 8 | v << 16 | 255u << 24);
                g_ctx->UpdateSubresource(fruc.getRenderTexture(), 0, nullptr, px.data(), kSrcW * 4, 0);
                fruc.setField(i ? xy.data() : nullptr, i ? gw : 0, i ? gh : 0, cell, cell);
                fruc.submitFrame(g_ctx.Get(), 0);
            }
            const Image out = readback(fruc.getOutputTexture());
            const int got = out.at(kSrcW / 2, kSrcH / 2)[0];
            std::printf(" %d->%d", level, got);
            CHECK(std::abs(got * 2 - level) <= 3);
        }
    }
    std::printf("\n");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: test_srvfruc_warp <dir with the .fxc files>\n");
        return 2;
    }
    g_ShaderDir = argv[1];
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) {
        std::printf("no WARP device\n");
        return 2;
    }
    testBoundsAgainstRasterizer();

    const Motion zoom = {"zoom 4%", 0.04f, 0.0f, 0.0f, 0.0f};
    const Motion pan = {"pan", 0.0f, 0.0f, 22.0f, -30.0f};
    const Motion roll = {"rotate 2.5", 0.0f, 0.0436f, 0.0f, 0.0f};
    const auto Interp = SrvAssistFRUC::Mode::Interp;
    const auto Extrap = SrvAssistFRUC::Mode::Extrap;
    std::printf("scenes:\n");
    testScene("no bars", 2560, 1440, zoom, Interp, 30.0, -1);
    testScene("no bars", 2560, 1440, pan, Interp, 30.0, -1);
    testScene("no bars", 2560, 1440, roll, Interp, 30.0, -1);
    testScene("no bars, extrapolate", 2560, 1440, pan, Extrap, 30.0, -1);
    testScene("16:10", 2560, 1600, zoom, Interp, 30.0, 0.0);
    testScene("16:10", 2560, 1600, pan, Interp, 30.0, 2.0);
    testScene("16:10", 2560, 1600, roll, Interp, 30.0, 2.0);
    testScene("16:10, extrapolate", 2560, 1600, pan, Extrap, 30.0, 2.0);
    testScene("21:9", 2560, 1080, pan, Interp, 30.0, 2.0);
    testScene("21:9", 2560, 1080, roll, Interp, 30.0, 2.0);
    testScene("odd window", 1500, 1300, pan, Interp, 30.0, 2.0);
    testScene("odd window", 1500, 1300, roll, Interp, 30.0, 2.0);
    testLowConfidence();
    testFieldKeptAcrossStillFrames();
    testRestartAfterPause();
    testSecondOutputOnlyForTriple();
    testResize();
    testTenBit();
    testHighContrast();

    std::printf("srvfruc_warp: %d checks, %d failures - %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
    g_ctx.Reset();
    g_dev.Reset();
    return g_failures ? 1 : 0;
}
