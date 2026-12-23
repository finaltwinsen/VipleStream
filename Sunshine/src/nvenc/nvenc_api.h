/**
 * @file src/nvenc/nvenc_api.h
 * @brief 引入 nvEncodeAPI.h，並把 13.1 標頭的 API 版本固定回 13.0。一律引入這個檔，不要直接引入 ffnvcodec/nvEncodeAPI.h。
 *
 * §NVENC-API-PIN：FFmpeg 9 的預編套件帶的是 13.1 標頭，而 include 順序是 FFmpeg 套件在前。13.1 需要 610 以上的驅動，
 * 13.0 只要 570；13.1 新增的功能我們都沒用到，所以仍以 13.0 跟驅動溝通，舊驅動的使用者不會因為換套件而不能用。
 *
 * 為什麼可以只改次版號：NVENCAPI_VERSION 與每個 NV_ENC_*_VER 都是用到時才展開 NVENCAPI_MINOR_VERSION 的巨集；
 * 13.0 與 13.1 的 NV_ENC_*_VER 結構版本數字、結構大小與我們用到的欄位位移都相同（13.1 只把保留欄位改名）。
 * 大小在下面用 static_assert 核對（數字量自 13.0 標頭、64 位元）。之後要用 13.1 才有的欄位，必須先查驅動版本再另外處理。
 */
#pragma once

#include <ffnvcodec/nvEncodeAPI.h>

#if NVENCAPI_MAJOR_VERSION == 13 && NVENCAPI_MINOR_VERSION > 0
  #if NVENCAPI_MINOR_VERSION != 1
    #error Unknown NVENC 13.x header: compare it with 13.0 before pinning the API version
  #endif
  #undef NVENCAPI_MINOR_VERSION
  #define NVENCAPI_MINOR_VERSION 0
static_assert(NVENCAPI_VERSION == 13u, "NVENCAPI_VERSION must follow the pinned minor version");
static_assert((NV_ENC_INITIALIZE_PARAMS_VER & 0x0F00FFFFu) == 13u, "NV_ENC_*_VER must follow the pinned minor version");
static_assert(sizeof(NV_ENC_CONFIG) == 3584);
static_assert(sizeof(NV_ENC_INITIALIZE_PARAMS) == 1800);
static_assert(sizeof(NV_ENC_RECONFIGURE_PARAMS) == 1816);
static_assert(sizeof(NV_ENC_PRESET_CONFIG) == 5128);
static_assert(sizeof(NV_ENC_PIC_PARAMS) == 3360);
static_assert(sizeof(NV_ENC_LOCK_BITSTREAM) == 1544);
static_assert(sizeof(NV_ENC_REGISTER_RESOURCE) == 1536);
static_assert(sizeof(NV_ENC_MAP_INPUT_RESOURCE) == 1544);
static_assert(sizeof(NV_ENC_CREATE_BITSTREAM_BUFFER) == 776);
static_assert(sizeof(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS) == 1552);
static_assert(sizeof(NV_ENC_SEQUENCE_PARAM_PAYLOAD) == 1544);
static_assert(sizeof(NV_ENCODE_API_FUNCTION_LIST) == 2552);
#endif
