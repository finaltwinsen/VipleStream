/**
 * @file src/nvenc/nvenc_d3d11_dual.cpp
 * @brief Definitions for the Direct3D11 NVENC encoder that produces two pictures per frame (§VR-DUAL-EYE).
 */
#ifdef _WIN32
  // this include
  #include "nvenc_d3d11_dual.h"

  // standard includes
  #include <algorithm>
  #include <format>
  #include <numeric>

  // local includes
  #include "nvenc_dual_frame.h"
  #include "nvenc_utils.h"
  #include "src/abr_signals.h"

namespace nvenc {

  nvenc_d3d11_dual::nvenc_d3d11_dual(ID3D11Device *d3d_device):
      nvenc_d3d11(NV_ENC_DEVICE_TYPE_DIRECTX),
      d3d_device(d3d_device) {
    if (d3d_device) {
      d3d_device->GetImmediateContext(&d3d_context);
    }
  }

  nvenc_d3d11_dual::~nvenc_d3d11_dual() = default;

  ID3D11Texture2D *nvenc_d3d11_dual::get_input_texture() {
    return packed_texture.GetInterfacePtr();
  }

  bool nvenc_d3d11_dual::create_encoder(const nvenc_config &config, const video::config_t &client_config, const nvenc_colorspace_t &colorspace, NV_ENC_BUFFER_FORMAT buffer_format) {
    left.reset();
    right.reset();
    packed_texture = nullptr;
    stats = {};
    resync_idr = false;

    const auto format = dxgi_format_from_nvenc_format(buffer_format);
    // 4:2:0 的影像只能切在偶數的位置，所以並排的寬度要能被 4 整除
    if (!d3d_context || client_config.videoFormat != 1 || (format != DXGI_FORMAT_NV12 && format != DXGI_FORMAT_P010) ||
        client_config.width <= 0 || client_config.width % 4 != 0 || client_config.height <= 0 || client_config.height % 2 != 0) {
      BOOST_LOG(error) << "[VIPLE-VR-DUAL] needs 4:2:0 HEVC and a packed width divisible by 4 (codec=" << client_config.videoFormat
                       << " format=" << buffer_format << " size=" << client_config.width << 'x' << client_config.height << ')';
      return false;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = client_config.width;
    desc.Height = client_config.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (d3d_device->CreateTexture2D(&desc, nullptr, &packed_texture) != S_OK) {
      BOOST_LOG(error) << "[VIPLE-VR-DUAL] couldn't create the packed input texture";
      return false;
    }

    auto eye_config = client_config;
    eye_config.width = client_config.width / 2;
    // 周邊加粗的 QP 差分圖是給「上半張是周邊」的分塊影像用的；一幀兩張影像沒有分塊，明確關掉
    eye_config.vrPeriphQpDelta = 0;
    eye_config.vrPeriphRows = 0;

    for (const bool is_left : {true, false}) {
      auto eye = std::make_unique<nvenc_d3d11_native>(d3d_device.GetInterfacePtr());
      eye_config.bitrate = dual_eye_kbps(client_config.bitrate, is_left);
      if (!eye->create_encoder(config, eye_config, colorspace, buffer_format)) {
        BOOST_LOG(error) << "[VIPLE-VR-DUAL] couldn't create the " << (is_left ? "left" : "right") << " eye encoder";
        left.reset();
        packed_texture = nullptr;
        return false;
      }
      (is_left ? left : right) = std::move(eye);
    }

    eye_width = eye_config.width;
    eye_height = eye_config.height;
    current_kbps = client_config.bitrate;
    current_framerate = client_config.framerate;
    // 兩個編碼器各自記了自己那一半；控制器的 log 要看整幀的值
    abr_signals::reset(client_config.videoFormat, client_config.bitrate);
    BOOST_LOG(info) << "[VIPLE-VR-DUAL] two HEVC encoders on one GPU: " << eye_width << 'x' << eye_height << " per eye, "
                    << client_config.bitrate << " kbps shared, intra refresh " << (vr_intra_refresh_enabled() ? "on" : "off");
    return true;
  }

  nvenc_encoded_frame nvenc_d3d11_dual::encode_frame(uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames, const std::function<void()> &on_submitted) {
    if (!left || !right) {
      return {};
    }
    const auto start = std::chrono::steady_clock::now();
    force_idr = force_idr || resync_idr;

    for (const bool is_left : {true, false}) {
      const uint32_t x = is_left ? 0 : eye_width;
      const D3D11_BOX box {x, 0, 0, x + eye_width, eye_height, 1};
      d3d_context->CopySubresourceRegion((is_left ? left : right)->get_input_texture(), 0, 0, 0, 0, packed_texture, 0, &box);
    }

    // 左眼送出之後、等它編完之前送右眼：有兩顆編碼引擎的卡會同時編，只有一顆的卡也不會閒在兩張之間
    nvenc_encoded_frame right_frame;
    auto left_frame = left->encode_frame(frame_index, force_idr, force_intra_refresh_frames, [&] {
      right_frame = right->encode_frame(frame_index, force_idr, force_intra_refresh_frames, on_submitted);
    });

    const auto left_bytes = left_frame.data.size();
    const auto right_bytes = right_frame.data.size();
    auto frame = join_dual_frame(std::move(left_frame), right_frame);
    resync_idr = frame.data.empty();
    if (resync_idr) {
      BOOST_LOG(error) << "[VIPLE-VR-DUAL] frame " << frame_index << " dropped: left " << left_bytes << " B, right " << right_bytes
                       << " B (both eyes restart with an IDR)";
      return frame;
    }
    log_stats(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), left_bytes, right_bytes);
    return frame;
  }

  bool nvenc_d3d11_dual::vr_intra_refresh_enabled() const {
    return left && right && left->vr_intra_refresh_enabled() && right->vr_intra_refresh_enabled();
  }

  bool nvenc_d3d11_dual::invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) {
    if (!left || !right) {
      return false;
    }
    // 兩眼都要做，不能左眼失敗就略過右眼。任一眼做不到就回 false，呼叫端會讓下一幀（兩眼）都是 IDR
    const bool left_ok = left->invalidate_ref_frames(first_frame, last_frame);
    const bool right_ok = right->invalidate_ref_frames(first_frame, last_frame);
    return left_ok && right_ok;
  }

  bool nvenc_d3d11_dual::vr_can_invalidate_from(uint64_t first_frame) const {
    return left && right && !resync_idr && left->vr_can_invalidate_from(first_frame) && right->vr_can_invalidate_from(first_frame);
  }

  bool nvenc_d3d11_dual::vr_invalidate_from(uint64_t first_frame) {
    // 兩隻眼都做得到才動手；動手時兩隻眼都要做，任一邊失敗回 false（呼叫端兩眼一起 IDR）
    if (!vr_can_invalidate_from(first_frame)) {
      // 做不到的原因由那隻眼自己印（[VIPLE-VR-RFI] cannot invalidate from …，10 秒一行）：做不到時它只印原因並回 false，
      // 不會動到參考狀態。只叫一隻眼，不重複
      if (left && !left->vr_can_invalidate_from(first_frame)) {
        left->vr_invalidate_from(first_frame);
      } else if (right && !right->vr_can_invalidate_from(first_frame)) {
        right->vr_invalidate_from(first_frame);
      }
      return false;
    }
    const bool left_ok = left->vr_invalidate_from(first_frame);
    const bool right_ok = right->vr_invalidate_from(first_frame);
    return left_ok && right_ok;
  }

  bool nvenc_d3d11_dual::reconfigure_bitrate(int bitrate_kbps, int framerate, bool force_idr) {
    if (!left || !right) {
      return false;
    }
    if (!left->reconfigure_bitrate(dual_eye_kbps(bitrate_kbps, true), framerate, force_idr)) {
      return false;
    }
    if (!right->reconfigure_bitrate(dual_eye_kbps(bitrate_kbps, false), framerate, force_idr)) {
      // 左眼放回原本的碼率。重設若帶了 IDR，只有左眼會是 IDR，所以下一幀兩眼一起
      left->reconfigure_bitrate(dual_eye_kbps(current_kbps, true), framerate, false);
      abr_signals::enc_kbps.store(current_kbps, std::memory_order_relaxed);
      resync_idr = resync_idr || force_idr;
      return false;
    }
    current_kbps = bitrate_kbps;
    abr_signals::enc_kbps.store(bitrate_kbps, std::memory_order_relaxed);
    return true;
  }

  bool nvenc_d3d11_dual::reconfigure_framerate(int framerate) {
    if (!left || !right || !left->reconfigure_framerate(framerate)) {
      return false;
    }
    if (!right->reconfigure_framerate(framerate)) {
      left->reconfigure_framerate(current_framerate);
      return false;
    }
    current_framerate = framerate;
    return true;
  }

  void nvenc_d3d11_dual::log_stats(double encode_ms, std::size_t left_bytes, std::size_t right_bytes) {
    const auto now = std::chrono::steady_clock::now();
    if (stats.encode_ms.empty()) {
      stats.window_start = now;
    }
    stats.encode_ms.push_back((float) encode_ms);
    stats.left_bytes += left_bytes;
    stats.right_bytes += right_bytes;
    if (now - stats.window_start < std::chrono::seconds(30)) {
      return;
    }
    auto &v = stats.encode_ms;
    const auto n = v.size();
    const double avg = std::accumulate(v.begin(), v.end(), 0.0) / n;
    const auto p95 = v.begin() + (n - 1) * 95 / 100;
    std::nth_element(v.begin(), p95, v.end());
    // 兩個編碼器各自的 [VIPLE-NVENC] 行，其中左眼那行的 total 含右眼；整幀的時間看這一行
    BOOST_LOG(info) << "[VIPLE-VR-DUAL] 30s: frames=" << n << std::format(" encodeMs avg={:.2f} p95={:.2f}", avg, *p95)
                    << " leftB=" << stats.left_bytes / n << " rightB=" << stats.right_bytes / n;
    v.clear();
    stats.left_bytes = stats.right_bytes = 0;
  }

}  // namespace nvenc
#endif
