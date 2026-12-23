/**
 * @file src/nvenc/nvenc_d3d11.cpp
 * @brief Definitions for abstract Direct3D11 NVENC encoder.
 */
// local includes
#include "src/logging.h"

#include <format>

#ifdef _WIN32
  #include "nvenc_d3d11.h"
  #include "nvenc_open_lock.h"

namespace nvenc {

  nvenc_d3d11::nvenc_d3d11(NV_ENC_DEVICE_TYPE device_type):
      nvenc_base(device_type) {
    async_event_handle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!async_event_handle) {
      BOOST_LOG(error) << "NvEnc: CreateEvent() failed for async event handle";
    }
  }

  nvenc_d3d11::~nvenc_d3d11() {
    // 確保在卸載 nvEncodeAPI DLL 之前銷毀 encoder，避免調用已卸載模組之函式指針崩潰
    if (encoder) {
      destroy_encoder();
    }
    if (dll) {
      FreeLibrary(dll);
      dll = nullptr;
    }
    if (async_event_handle) {
      CloseHandle(async_event_handle);
      async_event_handle = nullptr;
    }
  }

  bool nvenc_d3d11::init_library() {
    if (dll) {
      return true;
    }

  #ifdef _WIN64
    constexpr auto dll_name = "nvEncodeAPI64.dll";
  #else
    constexpr auto dll_name = "nvEncodeAPI.dll";
  #endif

    if ((dll = LoadLibraryEx(dll_name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))) {
      if (GetProcAddress(dll, "NvEncodeAPICreateInstance")) {
        bool created;
        {
          std::lock_guard lock {version_mutex()};  // §REVIEW-1223 R5-2：建表就是宣告版本，不可以插進別人的「宣告→開」之間
          created = recreate_function_list();
        }
        if (created) {
          return true;
        }
        BOOST_LOG(error) << "NvEnc: NvEncodeAPICreateInstance() failed: " << last_nvenc_error_string;
      } else {
        BOOST_LOG(error) << "NvEnc: No NvEncodeAPICreateInstance() in " << dll_name;
      }
    } else {
      BOOST_LOG(debug) << "NvEnc: Couldn't load NvEnc library " << dll_name;
    }

    if (dll) {
      FreeLibrary(dll);
      dll = nullptr;
    }

    return false;
  }

  bool nvenc_d3d11::wait_for_async_event(uint32_t timeout_ms) {
    return WaitForSingleObject(async_event_handle, timeout_ms) == WAIT_OBJECT_0;
  }

  bool nvenc_d3d11::d3d_device_removed(ID3D11Device *device) {
    if (!device) {
      return false;
    }
    const HRESULT reason = device->GetDeviceRemovedReason();
    if (reason == S_OK) {
      return false;
    }
    if (!removed_logged) {
      removed_logged = true;
      BOOST_LOG(error) << "NvEnc: D3D11 device removed (reason 0x" << std::format("{:08X}", static_cast<uint32_t>(reason)) << ")";
    }
    return true;
  }

  // 開 session 之前由 create_encoder 在 version_mutex() 裡呼叫：不可以在這裡寫 log（原因留在 last_nvenc_error_string）
  bool nvenc_d3d11::recreate_function_list() {
    if (!dll) {
      return false;
    }
    auto create_instance = (decltype(NvEncodeAPICreateInstance) *) GetProcAddress(dll, "NvEncodeAPICreateInstance");
    if (!create_instance) {
      return false;
    }
    auto new_nvenc = std::make_unique<NV_ENCODE_API_FUNCTION_LIST>();
    new_nvenc->version = min_struct_version(NV_ENCODE_API_FUNCTION_LIST_VER, sdk12_ver::function_list);
    if (nvenc_failed(create_instance(new_nvenc.get()))) {
      return false;
    }
    nvenc = std::move(new_nvenc);
    return true;
  }

  // §NVENC-SPLIT：只有 nvenc_split_encode 開著時才會呼叫
  uint32_t nvenc_d3d11::driver_max_api_version() {
    if (!dll) {
      return 0;
    }
    auto get_max_version = (decltype(NvEncodeAPIGetMaxSupportedVersion) *) GetProcAddress(dll, "NvEncodeAPIGetMaxSupportedVersion");
    if (!get_max_version) {
      return 0;
    }
    uint32_t version = 0;
    if (get_max_version(&version) != NV_ENC_SUCCESS) {
      return 0;
    }
    return version;
  }

}  // namespace nvenc
#endif
