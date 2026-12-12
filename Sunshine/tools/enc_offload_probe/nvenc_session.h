// SPDX-License-Identifier: MIT
/**
 * @file nvenc_session.h
 * @brief 最小 NVENC HEVC 單眼編碼器（D3D11 介面、低延遲、CBR、GOP 無限）。
 *
 * 用法照 Sunshine src/nvenc/nvenc_d3d11_native.cpp 與 nvenc_base.cpp 的流程：
 * nvEncodeAPI64.dll 以 LoadLibrary 載入、session 用 API 11.0 的結構版本、
 * ULTRA_LOW_LATENCY tuning、P1/P2 preset、frameIntervalP=1、GOP 無限、
 * CBR、每幀一個 bitstream 輸出，並以 async 完成事件讓 CPU 可以重疊別的工作。
 */
#pragma once

#include "probe_common.h"

#include <ffnvcodec/nvEncodeAPI.h>

#include <vector>

namespace probe {

  class nvenc_session {
  public:
    struct config {
      int width = 2160;
      int height = 2160;
      int fps = 120;
      int bitrate_kbps = 60000;
      int preset = 1;  ///< 1 = P1、2 = P2 ...
      bool nv12 = true;
    };

    ~nvenc_session();

    void init(ID3D11Device *device, ID3D11Texture2D *input_texture, const config &cfg);
    void submit(uint64_t frame_index, bool force_idr);
    /// 等這一幀編完並取回 bitstream；回傳 bitstream 位元組數（0 = 失敗）
    size_t wait_and_lock(std::vector<uint8_t> &out, bool &is_idr);
    void destroy();

  private:
    HMODULE dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST *fn_ = nullptr;
    void *encoder_ = nullptr;
    NV_ENC_REGISTERED_PTR registered_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_ = nullptr;
    NV_ENC_MAP_INPUT_RESOURCE mapped_ {};
    bool mapped_valid_ = false;
    HANDLE event_ = nullptr;
    config cfg_ {};
    NV_ENC_BUFFER_FORMAT buffer_format_ = NV_ENC_BUFFER_FORMAT_UNDEFINED;
  };

}
