/**
 * @file src/nvenc/nvenc_d3d11.h
 * @brief Declarations for abstract Direct3D11 NVENC encoder.
 */
#pragma once
#ifdef _WIN32

  // standard includes
  #include <comdef.h>
  #include <d3d11.h>

  // local includes
  #include "nvenc_base.h"

namespace nvenc {

  _COM_SMARTPTR_TYPEDEF(ID3D11Device, IID_ID3D11Device);
  _COM_SMARTPTR_TYPEDEF(ID3D11Texture2D, IID_ID3D11Texture2D);
  _COM_SMARTPTR_TYPEDEF(IDXGIDevice, IID_IDXGIDevice);
  _COM_SMARTPTR_TYPEDEF(IDXGIAdapter, IID_IDXGIAdapter);

  /**
   * @brief Abstract Direct3D11 NVENC encoder.
   *        Encapsulates common code used by native and interop implementations.
   */
  class nvenc_d3d11: public nvenc_base {
  public:
    explicit nvenc_d3d11(NV_ENC_DEVICE_TYPE device_type);
    ~nvenc_d3d11();

    /**
     * @brief Get input surface texture.
     * @return Input surface texture.
     */
    virtual ID3D11Texture2D *get_input_texture() = 0;

  protected:
    bool init_library() override;
    bool wait_for_async_event(uint32_t timeout_ms) override;
    uint32_t driver_max_api_version() override;
    bool recreate_function_list() override;

    /**
     * @brief §REVIEW-1214 U047#4：`device` 是否已被移除（GetDeviceRemovedReason != S_OK）。第一次看到時記一行 log。
     *        給子類別的 `device_lost()` 用；這裡不覆寫 `device_lost()`——~nvenc_d3d11 也會呼叫 destroy_encoder，
     *        那時子類別已解構，不可經由虛擬函式回頭拿子類別的裝置。
     */
    bool d3d_device_removed(ID3D11Device *device);

  private:
    HMODULE dll = nullptr;
    bool removed_logged = false;
  };

}  // namespace nvenc
#endif
