// SPDX-License-Identifier: MIT
/**
 * @file nvenc_session.cpp
 * @brief 最小 NVENC HEVC 單眼編碼器實作。
 */
#include "nvenc_session.h"

#include <cstdio>

namespace probe {

  namespace {
    // Sunshine nvenc_base.cpp 的 sdk12_ver：以 12.0 標頭的結構版本配上 API 11.0 session，
    // 這條路徑在 3060 與 5060 Ti 上都已驗證。高位的 1u<<31 是 NVENC 的 "struct has extension" 位。
    constexpr uint32_t kV11 = 11u;

    constexpr uint32_t nv_struct(uint32_t struct_version, bool high_bit = false) {
      return (struct_version << 16) | (0x7u << 28) | (high_bit ? (1u << 31) : 0u) | kV11;
    }

    constexpr uint32_t kSessionParamsVer = nv_struct(1);
    constexpr uint32_t kInitParamsVer = nv_struct(5, true);
    constexpr uint32_t kPresetConfigVer = nv_struct(4, true);
    constexpr uint32_t kConfigVer = nv_struct(7, true);  ///< CONFIG 在 API 11 用 struct 版本 7
    constexpr uint32_t kPicParamsVer = nv_struct(4, true);
    constexpr uint32_t kRegisterResourceVer = nv_struct(4);
    constexpr uint32_t kMapInputResourceVer = nv_struct(4);
    constexpr uint32_t kLockBitstreamVer = nv_struct(1);
    constexpr uint32_t kCreateBitstreamVer = nv_struct(1);
    constexpr uint32_t kFunctionListVer = nv_struct(2);

    uint32_t preset_guid(int number, GUID &guid) {
      switch (number) {
        case 1:
          guid = NV_ENC_PRESET_P1_GUID;
          break;
        case 2:
          guid = NV_ENC_PRESET_P2_GUID;
          break;
        case 3:
          guid = NV_ENC_PRESET_P3_GUID;
          break;
        case 4:
          guid = NV_ENC_PRESET_P4_GUID;
          break;
        case 5:
          guid = NV_ENC_PRESET_P5_GUID;
          break;
        case 6:
          guid = NV_ENC_PRESET_P6_GUID;
          break;
        default:
          guid = NV_ENC_PRESET_P7_GUID;
          break;
      }
      return number;
    }
  }

  nvenc_session::~nvenc_session() {
    destroy();
  }

  void nvenc_session::init(ID3D11Device *device, ID3D11Texture2D *input_texture, const config &cfg) {
    cfg_ = cfg;
    buffer_format_ = cfg.nv12 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ARGB;

    dll_ = LoadLibraryExA("nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll_) {
      throw probe_error("LoadLibraryEx(nvEncodeAPI64.dll) failed", HRESULT_FROM_WIN32(GetLastError()));
    }
    auto create_instance = reinterpret_cast<decltype(NvEncodeAPICreateInstance) *>(
      GetProcAddress(dll_, "NvEncodeAPICreateInstance"));
    if (!create_instance) {
      throw probe_error("GetProcAddress(NvEncodeAPICreateInstance) failed", E_FAIL);
    }

    fn_ = new NV_ENCODE_API_FUNCTION_LIST();
    std::memset(fn_, 0, sizeof(*fn_));
    fn_->version = kFunctionListVer;
    NVENCSTATUS st = create_instance(fn_);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncodeAPICreateInstance failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp {};
    sp.version = kSessionParamsVer;
    sp.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sp.device = device;
    sp.apiVersion = kV11;
    st = fn_->nvEncOpenEncodeSessionEx(&sp, &encoder_);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncOpenEncodeSessionEx failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    // 這張卡必須有 HEVC 編碼器
    uint32_t count = 0;
    if (fn_->nvEncGetEncodeGUIDCount(encoder_, &count) != NV_ENC_SUCCESS || count == 0) {
      throw probe_error("NvEncGetEncodeGUIDCount failed", E_FAIL);
    }
    std::vector<GUID> guids(count);
    if (fn_->nvEncGetEncodeGUIDs(encoder_, guids.data(), count, &count) != NV_ENC_SUCCESS) {
      throw probe_error("NvEncGetEncodeGUIDs failed", E_FAIL);
    }
    bool has_hevc = false;
    for (const GUID &g : guids) {
      if (std::memcmp(&g, &NV_ENC_CODEC_HEVC_GUID, sizeof(GUID)) == 0) {
        has_hevc = true;
      }
    }
    if (!has_hevc) {
      throw probe_error("this GPU has no HEVC encoder", E_FAIL);
    }

    NV_ENC_INITIALIZE_PARAMS ip {};
    ip.version = kInitParamsVer;
    ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
    preset_guid(cfg_.preset, ip.presetGUID);
    ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    ip.encodeWidth = static_cast<uint32_t>(cfg_.width);
    ip.darWidth = static_cast<uint32_t>(cfg_.width);
    ip.encodeHeight = static_cast<uint32_t>(cfg_.height);
    ip.darHeight = static_cast<uint32_t>(cfg_.height);
    ip.frameRateNum = static_cast<uint32_t>(cfg_.fps);
    ip.frameRateDen = 1;
    ip.enablePTD = 1;
    ip.enableEncodeAsync = 1;

    NV_ENC_PRESET_CONFIG pc {};
    pc.version = kPresetConfigVer;
    pc.presetCfg.version = kConfigVer;
    st = fn_->nvEncGetEncodePresetConfigEx(encoder_, ip.encodeGUID, ip.presetGUID, ip.tuningInfo, &pc);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncGetEncodePresetConfigEx failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    NV_ENC_CONFIG ec = pc.presetCfg;
    ec.profileGUID = NV_ENC_CODEC_PROFILE_AUTOSELECT_GUID;
    ec.gopLength = NVENC_INFINITE_GOPLENGTH;
    ec.frameIntervalP = 1;
    ec.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    ec.rcParams.zeroReorderDelay = 1;
    ec.rcParams.enableLookahead = 0;
    ec.rcParams.lowDelayKeyFrameScale = 1;
    // 探測最低延遲：不開 two-pass（Sunshine 預設 quarter-resolution two-pass，這裡刻意關掉）
    ec.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    ec.rcParams.enableAQ = 1;

    const uint32_t bps = static_cast<uint32_t>(cfg_.bitrate_kbps) * 1000u;
    ec.rcParams.averageBitRate = bps;
    const uint32_t fps = cfg_.fps > 0 ? static_cast<uint32_t>(cfg_.fps) : 120u;
    ec.rcParams.vbvBufferSize = static_cast<uint32_t>(static_cast<uint64_t>(bps) / fps * 12ull / 10ull);
    ec.rcParams.vbvInitialDelay = ec.rcParams.vbvBufferSize;

    ec.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
    ec.encodeCodecConfig.hevcConfig.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    ec.encodeCodecConfig.hevcConfig.sliceMode = 3;
    ec.encodeCodecConfig.hevcConfig.sliceModeData = 1;
    ec.encodeCodecConfig.hevcConfig.chromaFormatIDC = 1;  // 4:2:0
    ec.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB = 1;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoSignalTypePresentFlag = 1;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.videoFullRangeFlag = 0;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourDescriptionPresentFlag = 1;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.chromaSampleLocationFlag = 1;
    ec.encodeCodecConfig.hevcConfig.hevcVUIParameters.bitstreamRestrictionFlag = 1;

    ip.encodeConfig = &ec;
    st = fn_->nvEncInitializeEncoder(encoder_, &ip);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncInitializeEncoder failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER cb {};
    cb.version = kCreateBitstreamVer;
    st = fn_->nvEncCreateBitstreamBuffer(encoder_, &cb);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncCreateBitstreamBuffer failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }
    bitstream_ = cb.bitstreamBuffer;

    NV_ENC_REGISTER_RESOURCE rr {};
    rr.version = kRegisterResourceVer;
    rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    rr.width = static_cast<uint32_t>(cfg_.width);
    rr.height = static_cast<uint32_t>(cfg_.height);
    rr.pitch = 0;
    rr.resourceToRegister = input_texture;
    rr.bufferFormat = buffer_format_;
    rr.bufferUsage = NV_ENC_INPUT_IMAGE;
    st = fn_->nvEncRegisterResource(encoder_, &rr);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncRegisterResource failed, status=" + std::to_string(static_cast<int>(st)) +
                          " (format=" + (cfg.nv12 ? "nv12" : "argb") + ")",
                        E_FAIL);
    }
    registered_ = rr.registeredResource;

    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event_) {
      throw probe_error("CreateEventW(nvenc) failed", HRESULT_FROM_WIN32(GetLastError()));
    }
  }

  void nvenc_session::submit(uint64_t frame_index, bool force_idr) {
    if (mapped_valid_) {
      throw probe_error("nvenc_session::submit called twice without wait", E_FAIL);
    }

    NV_ENC_MAP_INPUT_RESOURCE mi {};
    mi.version = kMapInputResourceVer;
    mi.registeredResource = registered_;
    NVENCSTATUS st = fn_->nvEncMapInputResource(encoder_, &mi);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncMapInputResource failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }
    mapped_ = mi;
    mapped_valid_ = true;

    NV_ENC_PIC_PARAMS pp {};
    pp.version = kPicParamsVer;
    pp.inputWidth = static_cast<uint32_t>(cfg_.width);
    pp.inputHeight = static_cast<uint32_t>(cfg_.height);
    pp.inputPitch = 0;
    pp.encodePicFlags = force_idr ? NV_ENC_PIC_FLAG_FORCEIDR : 0;
    pp.inputTimeStamp = frame_index;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputBuffer = mi.mappedResource;
    pp.bufferFmt = mi.mappedBufferFmt;
    pp.outputBitstream = bitstream_;
    pp.completionEvent = event_;

    st = fn_->nvEncEncodePicture(encoder_, &pp);
    if (st != NV_ENC_SUCCESS) {
      fn_->nvEncUnmapInputResource(encoder_, mi.mappedResource);
      mapped_valid_ = false;
      throw probe_error("NvEncEncodePicture failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }
  }

  size_t nvenc_session::wait_and_lock(std::vector<uint8_t> &out, bool &is_idr) {
    is_idr = false;
    if (WaitForSingleObject(event_, 2000) != WAIT_OBJECT_0) {
      throw probe_error("NVENC completion event timeout", E_FAIL);
    }

    NV_ENC_LOCK_BITSTREAM lb {};
    lb.version = kLockBitstreamVer;
    lb.outputBitstream = bitstream_;
    lb.doNotWait = 1;
    NVENCSTATUS st = fn_->nvEncLockBitstream(encoder_, &lb);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncLockBitstream failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    const size_t bytes = lb.bitstreamSizeInBytes;
    out.resize(bytes);
    if (bytes > 0 && lb.bitstreamBufferPtr) {
      std::memcpy(out.data(), lb.bitstreamBufferPtr, bytes);
    }
    is_idr = lb.pictureType == NV_ENC_PIC_TYPE_IDR;

    st = fn_->nvEncUnlockBitstream(encoder_, lb.outputBitstream);
    if (st != NV_ENC_SUCCESS) {
      throw probe_error("NvEncUnlockBitstream failed, status=" + std::to_string(static_cast<int>(st)), E_FAIL);
    }

    if (mapped_valid_) {
      fn_->nvEncUnmapInputResource(encoder_, mapped_.mappedResource);
      mapped_valid_ = false;
    }
    return bytes;
  }

  void nvenc_session::destroy() {
    if (encoder_) {
      // §REVIEW-1215 R089：wait_and_lock 丟例外時輸入資源還 map 著，拆編碼器之前先 unmap
      if (mapped_valid_) {
        fn_->nvEncUnmapInputResource(encoder_, mapped_.mappedResource);
        mapped_valid_ = false;
      }
      if (registered_) {
        fn_->nvEncUnregisterResource(encoder_, registered_);
        registered_ = nullptr;
      }
      if (bitstream_) {
        fn_->nvEncDestroyBitstreamBuffer(encoder_, bitstream_);
        bitstream_ = nullptr;
      }
      fn_->nvEncDestroyEncoder(encoder_);
      encoder_ = nullptr;
    }
    delete fn_;
    fn_ = nullptr;
    if (dll_) {
      FreeLibrary(dll_);
      dll_ = nullptr;
    }
    if (event_) {
      CloseHandle(event_);
      event_ = nullptr;
    }
  }

}
