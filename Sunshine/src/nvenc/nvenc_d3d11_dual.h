/**
 * @file src/nvenc/nvenc_d3d11_dual.h
 * @brief Declarations for the Direct3D11 NVENC encoder that produces two pictures per frame (§VR-DUAL-EYE).
 */
#pragma once
#ifdef _WIN32
  // standard includes
  #include <chrono>
  #include <memory>
  #include <vector>

  // local includes
  #include "nvenc_d3d11_native.h"

namespace nvenc {

  _COM_SMARTPTR_TYPEDEF(ID3D11DeviceContext, IID_ID3D11DeviceContext);

  /**
   * @brief §VR-DUAL-EYE（開發用，vr_dual_eye = enabled 才會建立）：並排的 VR 影像切成左右兩張，同一張顯示卡上的兩個
   *        HEVC 編碼器各編一張，接在同一幀裡送（VipleVr.h 的 VIPLE_VR_DUAL_*）。
   * @details 對外和單一編碼器一樣：IDR、intra refresh 波、參考幀失效、改碼率都兩眼一起做，任一眼失敗整幀算失敗。
   *          get_input_texture() 是整張並排影像，encode_frame() 先在 GPU 上切開再送編碼。
   */
  class nvenc_d3d11_dual final: public nvenc_d3d11 {
  public:
    /**
     * @param d3d_device Direct3D11 device used for encoding.
     */
    explicit nvenc_d3d11_dual(ID3D11Device *d3d_device);
    ~nvenc_d3d11_dual();

    ID3D11Texture2D *get_input_texture() override;

    /// client_config.width 是兩眼並排的寬度（每眼 width/2），碼率兩眼各半
    bool create_encoder(const nvenc_config &config, const video::config_t &client_config, const nvenc_colorspace_t &colorspace, NV_ENC_BUFFER_FORMAT buffer_format) override;

    nvenc_encoded_frame encode_frame(
      uint64_t frame_index,
      bool force_idr,
      uint32_t force_intra_refresh_frames = 0,
      const std::function<void()> &on_submitted = {}
    ) override;

    bool vr_intra_refresh_enabled() const override;
    bool invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) override;
    bool vr_can_invalidate_from(uint64_t first_frame) const override;
    bool vr_invalidate_from(uint64_t first_frame) override;
    bool reconfigure_bitrate(int bitrate_kbps, int framerate, bool force_idr) override;
    bool reconfigure_framerate(int framerate) override;

  private:
    // 實際的編碼器是下面兩個，這個物件自己不開 NVENC session
    bool create_and_register_input_buffer() override {
      return false;
    }

    void log_stats(double encode_ms, std::size_t left_bytes, std::size_t right_bytes);

    const ID3D11DevicePtr d3d_device;
    ID3D11DeviceContextPtr d3d_context;
    ID3D11Texture2DPtr packed_texture;
    std::unique_ptr<nvenc_d3d11_native> left;
    std::unique_ptr<nvenc_d3d11_native> right;
    uint32_t eye_width = 0;
    uint32_t eye_height = 0;
    int current_kbps = 0;
    int current_framerate = 0;
    bool resync_idr = false;  ///< 兩眼可能不同步了（只有一眼編成功、只有一眼重設成功）：下一幀兩眼一起 IDR

    struct {
      std::chrono::steady_clock::time_point window_start;
      std::vector<float> encode_ms;
      uint64_t left_bytes = 0;
      uint64_t right_bytes = 0;
    } stats;
  };

}  // namespace nvenc
#endif
