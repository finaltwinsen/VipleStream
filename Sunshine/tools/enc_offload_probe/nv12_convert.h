// SPDX-License-Identifier: MIT
/**
 * @file nv12_convert.h
 * @brief 把 BGRA8 材質轉成 NV12（弱卡收到跨卡搬來的 BGRA 後、進 NVENC 前使用）。
 *
 * 為什麼需要：實測 D3D12 對 NV12 材質的 placed-footprint 搬移不可用
 * （GetCopyableFootprints 回報的總量 5,529,200 B 小於 NV12 最小需求 6,998,400 B，
 * CopyTextureRegion 一律 E_INVALIDARG），所以跨卡搬移一律走 BGRA8；
 * 要量 NVENC 的 NV12 編碼時間時，在本卡用 shader 轉一次。
 */
#pragma once

#include "probe_common.h"
#include "video_path.h"

namespace probe {

  class bgra_to_nv12 {
  public:
    void init(gpu_device &gpu, int width, int height);
    void convert(ID3D11Texture2D *bgra);

    ID3D11Texture2D *texture() const {
      return nv12_.get();
    }

  private:
    com_ptr<ID3D11Texture2D> nv12_;
    com_ptr<ID3D11RenderTargetView> rtv_y_;
    com_ptr<ID3D11RenderTargetView> rtv_uv_;
    com_ptr<ID3D11ShaderResourceView> srv_;
    ID3D11Texture2D *srv_for_ = nullptr;
    com_ptr<ID3D11VertexShader> vs_;
    com_ptr<ID3D11PixelShader> ps_y_;
    com_ptr<ID3D11PixelShader> ps_uv_;
    com_ptr<ID3D11RasterizerState> raster_;
    ID3D11Device *dev_ = nullptr;
    ID3D11DeviceContext *ctx_ = nullptr;
    int width_ = 0;
    int height_ = 0;
  };

}
