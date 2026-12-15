// SPDX-License-Identifier: MIT
/**
 * @file nv12_convert.cpp
 * @brief BGRA8 -> NV12 的 shader 轉換（BT.709 limited range）。
 */
#include "nv12_convert.h"

namespace probe {

  namespace {
    const char *kConvertShader = R"(
Texture2D<float4> src : register(t0);

float3 rgb_to_yuv(float3 c)
{
  // BT.709 limited range（和 Sunshine 的 NV12 轉換同一組係數）
  float y = 0.183f * c.r + 0.614f * c.g + 0.062f * c.b;
  float u = -0.101f * c.r - 0.339f * c.g + 0.439f * c.b;
  float v = 0.439f * c.r - 0.399f * c.g - 0.040f * c.b;
  return float3(16.0f / 255.0f + y, 128.0f / 255.0f + u, 128.0f / 255.0f + v);
}

struct VSOut
{
  float4 pos : SV_Position;
};

VSOut main_vs(uint id : SV_VertexID)
{
  VSOut o;
  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
  o.pos = float4(p, 0.0, 1.0);
  return o;
}

float4 main_ps_y(float4 pos : SV_Position) : SV_Target
{
  float4 c = src.Load(int3((int2) pos.xy, 0));
  return float4(rgb_to_yuv(c.rgb).x, 0.0, 0.0, 1.0);
}

float4 main_ps_uv(float4 pos : SV_Position) : SV_Target
{
  int2 p = int2(pos.xy) * 2;
  float4 c0 = src.Load(int3(p, 0));
  float4 c1 = src.Load(int3(p + int2(1, 0), 0));
  float4 c2 = src.Load(int3(p + int2(0, 1), 0));
  float4 c3 = src.Load(int3(p + int2(1, 1), 0));
  float3 yuv = rgb_to_yuv((c0.rgb + c1.rgb + c2.rgb + c3.rgb) * 0.25);
  return float4(yuv.y, yuv.z, 0.0, 1.0);
}
)";

    com_ptr<ID3DBlob> compile(const char *entry, const char *target) {
      com_ptr<ID3DBlob> code;
      com_ptr<ID3DBlob> err;
      HRESULT hr = D3DCompile(kConvertShader, std::strlen(kConvertShader), "nv12_convert.hlsl",
                              nullptr, nullptr, entry, target, 0, 0, code.put(), err.put());
      if (FAILED(hr)) {
        std::string msg = err ? std::string(static_cast<const char *>(err->GetBufferPointer()), err->GetBufferSize()) : std::string();
        throw probe_error(std::string("D3DCompile(") + entry + ") failed, hr=" + hr_hex(hr) + " " + msg, hr);
      }
      return code;
    }
  }

  void bgra_to_nv12::init(gpu_device &gpu, int width, int height) {
    width_ = width;
    height_ = height;
    dev_ = gpu.d3d11.get();
    ctx_ = gpu.ctx.get();

    D3D11_TEXTURE2D_DESC td {};
    td.Width = static_cast<UINT>(width);
    td.Height = static_cast<UINT>(height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    throw_if_failed(dev_->CreateTexture2D(&td, nullptr, nv12_.put()), "CreateTexture2D(nv12 convert)");

    D3D11_RENDER_TARGET_VIEW_DESC rd {};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = DXGI_FORMAT_R8_UNORM;
    throw_if_failed(dev_->CreateRenderTargetView(nv12_.get(), &rd, rtv_y_.put()), "RTV(nv12 Y)");
    rd.Format = DXGI_FORMAT_R8G8_UNORM;
    throw_if_failed(dev_->CreateRenderTargetView(nv12_.get(), &rd, rtv_uv_.put()), "RTV(nv12 UV)");

    auto vsb = compile("main_vs", "vs_5_0");
    throw_if_failed(dev_->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, vs_.put()),
                    "CreateVertexShader(convert)");
    auto psy = compile("main_ps_y", "ps_5_0");
    throw_if_failed(dev_->CreatePixelShader(psy->GetBufferPointer(), psy->GetBufferSize(), nullptr, ps_y_.put()),
                    "CreatePixelShader(convert y)");
    auto psuv = compile("main_ps_uv", "ps_5_0");
    throw_if_failed(dev_->CreatePixelShader(psuv->GetBufferPointer(), psuv->GetBufferSize(), nullptr, ps_uv_.put()),
                    "CreatePixelShader(convert uv)");

    D3D11_RASTERIZER_DESC rs {};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    throw_if_failed(dev_->CreateRasterizerState(&rs, raster_.put()), "CreateRasterizerState(convert)");
  }

  void bgra_to_nv12::convert(ID3D11Texture2D *bgra) {
    if (srv_for_ != bgra || !srv_) {
      srv_.reset();
      throw_if_failed(dev_->CreateShaderResourceView(bgra, nullptr, srv_.put()), "CreateShaderResourceView(convert input)");
      srv_for_ = bgra;
    }

    ID3D11ShaderResourceView *srv = srv_.get();
    ctx_->PSSetShaderResources(0, 1, &srv);
    ctx_->RSSetState(raster_.get());
    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_.get(), nullptr, 0);

    D3D11_VIEWPORT vp {};
    vp.MaxDepth = 1.0f;

    vp.Width = static_cast<float>(width_);
    vp.Height = static_cast<float>(height_);
    ctx_->RSSetViewports(1, &vp);
    ctx_->PSSetShader(ps_y_.get(), nullptr, 0);
    auto rtv_y = rtv_y_.get();
    ctx_->OMSetRenderTargets(1, &rtv_y, nullptr);
    ctx_->Draw(3, 0);

    vp.Width = static_cast<float>(width_ / 2);
    vp.Height = static_cast<float>(height_ / 2);
    ctx_->RSSetViewports(1, &vp);
    ctx_->PSSetShader(ps_uv_.get(), nullptr, 0);
    auto rtv_uv = rtv_uv_.get();
    ctx_->OMSetRenderTargets(1, &rtv_uv, nullptr);
    ctx_->Draw(3, 0);
    // §REVIEW-1215 R088：不修——這裡沒有 Flush；NVENC 與 immediate context 是同一個 D3D11 裝置，是否需要要在實際 GPU 上驗，未驗前不改量測路徑

    ID3D11ShaderResourceView *none = nullptr;
    ctx_->PSSetShaderResources(0, 1, &none);
  }

}
