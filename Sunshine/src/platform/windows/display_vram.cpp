/**
 * @file src/platform/windows/display_vram.cpp
 * @brief Definitions for handling video ram.
 */
// standard includes
#include <cmath>

// platform includes
#include <d3dcompiler.h>
#include <DirectXMath.h>
// Pre-include d3d11.h with C++ linkage before FFmpeg pulls it in via extern "C",
// which would cause operator== overload conflicts on MSVC.
#include <d3d11.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_d3d11va.h>
}

// lib includes
#include <AMF/core/Factory.h>
#include <boost/algorithm/string/predicate.hpp>

// local includes
#include "cs_set.h"
#include "display.h"
#include "display_vram.h"
#include "flat_fruc_mv.h"
#include "vr_fruc_mv.h"
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/nvenc/nvenc_config.h"
#include "src/nvenc/nvenc_d3d11_native.h"
#include "src/nvenc/nvenc_d3d11_on_cuda.h"
#include "src/nvenc/nvenc_utils.h"
#include "src/video.h"
#include "utf_utils.h"

#if !defined(SUNSHINE_SHADERS_DIR)  // for testing this needs to be defined in cmake as we don't do an install
  #define SUNSHINE_SHADERS_DIR SUNSHINE_ASSETS_DIR "/shaders/directx"
#endif
namespace platf {
  using namespace std::literals;
}

static void free_frame(AVFrame *frame) {
  av_frame_free(&frame);
}

using frame_t = util::safe_ptr<AVFrame, free_frame>;

namespace platf::dxgi {

  template<class T>
  buf_t make_buffer(device_t::pointer device, const T &t) {
    static_assert(sizeof(T) % 16 == 0, "Buffer needs to be aligned on a 16-byte alignment");

    D3D11_BUFFER_DESC buffer_desc {
      sizeof(T),
      D3D11_USAGE_IMMUTABLE,
      D3D11_BIND_CONSTANT_BUFFER
    };

    D3D11_SUBRESOURCE_DATA init_data {
      &t
    };

    buf_t::pointer buf_p;
    auto status = device->CreateBuffer(&buffer_desc, &init_data, &buf_p);
    if (status) {
      BOOST_LOG(error) << "Failed to create buffer: [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    return buf_t {buf_p};
  }

  blend_t make_blend(device_t::pointer device, bool enable, bool invert) {
    D3D11_BLEND_DESC bdesc {};
    auto &rt = bdesc.RenderTarget[0];
    rt.BlendEnable = enable;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    if (enable) {
      rt.BlendOp = D3D11_BLEND_OP_ADD;
      rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;

      if (invert) {
        // Invert colors
        rt.SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
        rt.DestBlend = D3D11_BLEND_INV_SRC_COLOR;
      } else {
        // Regular alpha blending
        rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
      }

      rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
      rt.DestBlendAlpha = D3D11_BLEND_ZERO;
    }

    blend_t blend;
    auto status = device->CreateBlendState(&bdesc, &blend);
    if (status) {
      BOOST_LOG(error) << "Failed to create blend state: [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    return blend;
  }

  blob_t convert_yuv420_packed_uv_type0_ps_hlsl;
  blob_t convert_yuv420_packed_uv_type0_ps_linear_hlsl;
  blob_t convert_yuv420_packed_uv_type0_ps_perceptual_quantizer_hlsl;
  blob_t convert_yuv420_packed_uv_type0_vs_hlsl;
  blob_t convert_yuv420_packed_uv_type0s_ps_hlsl;
  blob_t convert_yuv420_packed_uv_type0s_ps_linear_hlsl;
  blob_t convert_yuv420_packed_uv_type0s_ps_perceptual_quantizer_hlsl;
  blob_t convert_yuv420_packed_uv_type0s_vs_hlsl;
  blob_t convert_yuv420_planar_y_ps_hlsl;
  blob_t convert_yuv420_planar_y_ps_linear_hlsl;
  blob_t convert_yuv420_planar_y_ps_perceptual_quantizer_hlsl;
  blob_t convert_yuv420_planar_y_vs_hlsl;
  blob_t convert_yuv444_packed_ayuv_ps_hlsl;
  blob_t convert_yuv444_packed_ayuv_ps_linear_hlsl;
  blob_t convert_yuv444_packed_vs_hlsl;
  blob_t convert_yuv444_planar_ps_hlsl;
  blob_t convert_yuv444_planar_ps_linear_hlsl;
  blob_t convert_yuv444_planar_ps_perceptual_quantizer_hlsl;
  blob_t convert_yuv444_packed_y410_ps_hlsl;
  blob_t convert_yuv444_packed_y410_ps_linear_hlsl;
  blob_t convert_yuv444_packed_y410_ps_perceptual_quantizer_hlsl;
  blob_t convert_yuv444_planar_vs_hlsl;
  blob_t cursor_ps_hlsl;
  blob_t cursor_ps_normalize_white_hlsl;
  blob_t cursor_vs_hlsl;

  util::buffer_t<std::uint8_t> make_cursor_xor_image(const util::buffer_t<std::uint8_t> &img_data, DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info) {
    constexpr std::uint32_t inverted = 0xFFFFFFFF;
    constexpr std::uint32_t transparent = 0;

    switch (shape_info.Type) {
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
        // This type doesn't require any XOR-blending
        return {};
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
        {
          util::buffer_t<std::uint8_t> cursor_img = img_data;
          std::for_each((std::uint32_t *) std::begin(cursor_img), (std::uint32_t *) std::end(cursor_img), [](auto &pixel) {
            auto alpha = (std::uint8_t) ((pixel >> 24) & 0xFF);
            if (alpha == 0xFF) {
              // Pixels with 0xFF alpha will be XOR-blended as is.
            } else if (alpha == 0x00) {
              // Pixels with 0x00 alpha will be blended by make_cursor_alpha_image().
              // We make them transparent for the XOR-blended cursor image.
              pixel = transparent;
            } else {
              // Other alpha values are illegal in masked color cursors
              BOOST_LOG(warning) << "Illegal alpha value in masked color cursor: " << alpha;
            }
          });
          return cursor_img;
        }
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
        // Monochrome is handled below
        break;
      default:
        BOOST_LOG(error) << "Invalid cursor shape type: " << shape_info.Type;
        return {};
    }

    if (shape_info.Width == 0 || shape_info.Height <= 1 || shape_info.Pitch <= 0) {
      return {};
    }
    shape_info.Height /= 2;
    if (img_data.size() < static_cast<std::size_t>(shape_info.Pitch) * shape_info.Height * 2) {
      return {};
    }

    util::buffer_t<std::uint8_t> cursor_img {shape_info.Width * shape_info.Height * 4};

    // §REVIEW-1215 R012：Pitch 可能大於 ceil(Width/8)（列尾對齊填充），原本逐 byte 連續填會讓每列錯位。
    const int cursor_w = static_cast<int>(shape_info.Width);
    const int cursor_h = static_cast<int>(shape_info.Height);
    const int cursor_pitch = static_cast<int>(shape_info.Pitch);
    auto pixel_data = (std::uint32_t *) std::begin(cursor_img);
    for (int y = 0; y < cursor_h; ++y) {
      auto and_row = std::begin(img_data) + static_cast<std::size_t>(y) * cursor_pitch;
      auto xor_row = std::begin(img_data) + static_cast<std::size_t>(cursor_h + y) * cursor_pitch;
      for (int x = 0; x < cursor_w && ((std::uint8_t *) pixel_data) != std::end(cursor_img); ++x) {
        const int bx = x / 8;
        if (bx >= cursor_pitch) {
          break;
        }
        auto bit = 1 << (7 - (x % 8));
        auto color_type = ((and_row[bx] & bit) ? 1 : 0) + ((xor_row[bx] & bit) ? 2 : 0);

        switch (color_type) {
          case 0:  // Opaque black (handled by alpha-blending)
          case 2:  // Opaque white (handled by alpha-blending)
          case 1:  // Color of screen (transparent)
            *pixel_data = transparent;
            break;
          case 3:  // Inverse of screen
            *pixel_data = inverted;
            break;
        }

        ++pixel_data;
      }
    }

    return cursor_img;
  }

  util::buffer_t<std::uint8_t> make_cursor_alpha_image(const util::buffer_t<std::uint8_t> &img_data, DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info) {
    constexpr std::uint32_t black = 0xFF000000;
    constexpr std::uint32_t white = 0xFFFFFFFF;
    constexpr std::uint32_t transparent = 0;

    switch (shape_info.Type) {
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
        {
          util::buffer_t<std::uint8_t> cursor_img = img_data;
          std::for_each((std::uint32_t *) std::begin(cursor_img), (std::uint32_t *) std::end(cursor_img), [](auto &pixel) {
            auto alpha = (std::uint8_t) ((pixel >> 24) & 0xFF);
            if (alpha == 0xFF) {
              // Pixels with 0xFF alpha will be XOR-blended by make_cursor_xor_image().
              // We make them transparent for the alpha-blended cursor image.
              pixel = transparent;
            } else if (alpha == 0x00) {
              // Pixels with 0x00 alpha will be blended as opaque with the alpha-blended image.
              pixel |= 0xFF000000;
            } else {
              // Other alpha values are illegal in masked color cursors
              BOOST_LOG(warning) << "Illegal alpha value in masked color cursor: " << alpha;
            }
          });
          return cursor_img;
        }
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
        // Color cursors are just an ARGB bitmap which requires no processing.
        return img_data;
      case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
        // Monochrome cursors are handled below.
        break;
      default:
        BOOST_LOG(error) << "Invalid cursor shape type: " << shape_info.Type;
        return {};
    }

    if (shape_info.Width == 0 || shape_info.Height <= 1 || shape_info.Pitch <= 0) {
      return {};
    }
    shape_info.Height /= 2;
    if (img_data.size() < static_cast<std::size_t>(shape_info.Pitch) * shape_info.Height * 2) {
      return {};
    }

    util::buffer_t<std::uint8_t> cursor_img {shape_info.Width * shape_info.Height * 4};

    // §REVIEW-1215 R012：Pitch 可能大於 ceil(Width/8)（列尾對齊填充），原本逐 byte 連續填會讓每列錯位。
    const int cursor_w = static_cast<int>(shape_info.Width);
    const int cursor_h = static_cast<int>(shape_info.Height);
    const int cursor_pitch = static_cast<int>(shape_info.Pitch);
    auto pixel_data = (std::uint32_t *) std::begin(cursor_img);
    for (int y = 0; y < cursor_h; ++y) {
      auto and_row = std::begin(img_data) + static_cast<std::size_t>(y) * cursor_pitch;
      auto xor_row = std::begin(img_data) + static_cast<std::size_t>(cursor_h + y) * cursor_pitch;
      for (int x = 0; x < cursor_w && ((std::uint8_t *) pixel_data) != std::end(cursor_img); ++x) {
        const int bx = x / 8;
        if (bx >= cursor_pitch) {
          break;
        }
        auto bit = 1 << (7 - (x % 8));
        auto color_type = ((and_row[bx] & bit) ? 1 : 0) + ((xor_row[bx] & bit) ? 2 : 0);

        switch (color_type) {
          case 0:  // Opaque black
            *pixel_data = black;
            break;
          case 2:  // Opaque white
            *pixel_data = white;
            break;
          case 3:  // Inverse of screen (handled by XOR blending)
          case 1:  // Color of screen (transparent)
            *pixel_data = transparent;
            break;
        }

        ++pixel_data;
      }
    }

    return cursor_img;
  }

  blob_t compile_shader(LPCSTR file, LPCSTR entrypoint, LPCSTR shader_model) {
    blob_t::pointer msg_p = nullptr;
    blob_t::pointer compiled_p;

    DWORD flags = D3DCOMPILE_ENABLE_STRICTNESS;

#ifndef NDEBUG
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    auto wFile = utf_utils::from_utf8(file);
    auto status = D3DCompileFromFile(wFile.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entrypoint, shader_model, flags, 0, &compiled_p, &msg_p);

    if (msg_p) {
      BOOST_LOG(warning) << std::string_view {(const char *) msg_p->GetBufferPointer(), msg_p->GetBufferSize() - 1};
      msg_p->Release();
    }

    if (status) {
      BOOST_LOG(error) << "Couldn't compile ["sv << file << "] [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    return blob_t {compiled_p};
  }

  blob_t compile_pixel_shader(LPCSTR file) {
    return compile_shader(file, "main_ps", "ps_5_0");
  }

  blob_t compile_vertex_shader(LPCSTR file) {
    return compile_shader(file, "main_vs", "vs_5_0");
  }

  class d3d_base_encode_device final {
  public:
    int convert(platf::img_t &img_base, bool defer_vr_mv = false) {
      // Garbage collect mapped capture images whose weak references have expired
      for (auto it = img_ctx_map.begin(); it != img_ctx_map.end();) {
        if (it->second.img_weak.expired()) {
          it = img_ctx_map.erase(it);
        } else {
          it++;
        }
      }

      auto &img = (img_d3d_t &) img_base;
      auto draw = [&](auto &input, auto &y_or_yuv_viewports, auto &uv_viewport) {
        device_ctx->PSSetShaderResources(0, 1, &input);

        // Draw Y/YUV
        device_ctx->OMSetRenderTargets(1, &out_Y_or_YUV_rtv, nullptr);
        device_ctx->VSSetShader(convert_Y_or_YUV_vs.get(), nullptr, 0);
        device_ctx->PSSetShader(img.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? convert_Y_or_YUV_fp16_ps.get() : convert_Y_or_YUV_ps.get(), nullptr, 0);
        auto viewport_count = (format == DXGI_FORMAT_R16_UINT) ? 3 : 1;
        assert(viewport_count <= y_or_yuv_viewports.size());
        device_ctx->RSSetViewports(viewport_count, y_or_yuv_viewports.data());
        device_ctx->Draw(3 * viewport_count, 0);  // vertex shader will spread vertices across viewports

        // Draw UV if needed
        if (out_UV_rtv) {
          assert(format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010);
          device_ctx->OMSetRenderTargets(1, &out_UV_rtv, nullptr);
          device_ctx->VSSetShader(convert_UV_vs.get(), nullptr, 0);
          device_ctx->PSSetShader(img.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? convert_UV_fp16_ps.get() : convert_UV_ps.get(), nullptr, 0);
          device_ctx->RSSetViewports(1, &uv_viewport);
          device_ctx->Draw(3, 0);
        }
      };

      if (!img.blank) {
        auto &img_ctx = img_ctx_map[img.id];

        // Open the shared capture texture with our ID3D11Device
        if (initialize_image_context(img, img_ctx)) {
          return -1;
        }

        // Wait for capture-side fence signal before using the texture
        {
          auto expected_val = img.fence_value.load(std::memory_order_acquire);
          if (expected_val > 0) {
            img_ctx.encoder_ctx4->Wait(img_ctx.encoder_fence.get(), expected_val);
          }
        }

        // Clear render target view(s) once so that the aspect ratio mismatch "bars" appear black
        if (!rtvs_cleared) {
          auto black = create_black_texture_for_rtv_clear();
          if (black) {
            draw(black, out_Y_or_YUV_viewports_for_clear, out_UV_viewport_for_clear);
          }
          rtvs_cleared = true;
        }

        // Draw captured frame
        draw(img_ctx.encoder_input_res, out_Y_or_YUV_viewports, out_UV_viewport);

        // §FLAT-FRUC-SRV：協商了 server 協力補幀的平面場次，用這張原始畫面（還沒壓縮）算動態向量
        if (flat_mv_codec >= 0) {
          if (!flat_mv_tried && flat_mv_shaders().done()) {  // shader 還在背景編時這幾張先不附向量，不等
            flat_mv_tried = true;
            flat_mv.configure(flat_mv_codec, flat_mv_cell_log2, flat_mv_fps, flat_mv_test_delay_ms, flat_mv_test_delay_secs, flat_mv_content_paced, flat_mv_gpu_integrated, flat_mv_open_fps);
            const int flat_mv_rot = (display && display->display_rotation != DXGI_MODE_ROTATION_UNSPECIFIED) ?
                                      (static_cast<int>(display->display_rotation) - 1) :
                                      0;
            flat_mv.set_output(flat_mv_enc_w, flat_mv_enc_h, flat_mv_rot);
            flat_mv.init(device.get(), device_ctx.get());
          }
          if (flat_mv.ok()) {
            ID3D11ShaderResourceView *empty_ps = nullptr;
            device_ctx->PSSetShaderResources(0, 1, &empty_ps);
            flat_mv.set_fps(flat_mv_fps);  // §FRUC-SRV-FPS：串流中改幀率（video.cpp 的 set_flat_mv_fps）後預算跟著換
            flat_mv.run(img_ctx.encoder_input_res.get(), img.width, img.height, img.format == DXGI_FORMAT_R16G16B16A16_FLOAT);
          }
        }
        // §VR-FRUC-SRV：VR server 協力計算扣旋轉殘差 MV（遊戲沒有精準深度 MV 時計算，或 force_image 強制覆寫）
        if (vr_mv_mode > 0 && img.vr) {
          if (!vr_mv_tried && vr_mv_shaders().done()) {  // 同上
            vr_mv_tried = true;
            vr_mv_session_cfg_t vcfg {};
            vcfg.mode = vr_mv_mode;
            vcfg.fps = vr_mv_fps;
            vcfg.tile_w = vr_mv_tile_w;
            vcfg.tile_h = vr_mv_tile_h;
            vcfg.fovea_pct = vr_mv_fovea_pct;
            vcfg.fovea_inset_u0 = vr_mv_fovea_inset_u0;
            vcfg.tan_w = vr_mv_tan_w;
            vcfg.tan_h = vr_mv_tan_h;
            vcfg.ipd_m = vr_mv_ipd_m;
            vcfg.cx_l = vr_mv_cx_l;
            vcfg.cx_r = vr_mv_cx_r;
            vcfg.cy_l = vr_mv_cy_l;
            vcfg.cy_r = vr_mv_cy_r;
            vcfg.test_delay_ms = vr_mv_test_delay_ms;
            vcfg.test_delay_secs = vr_mv_test_delay_secs;
            vr_mv.configure(vcfg);
            vr_mv.init(device.get(), device_ctx.get());
          }
          if (vr_mv.ok() && vr_mv_enc_div <= 0) {
            // §VR-MV-HALF：只要「半速時的向量」的場次在全速期間——不估、不送，也不多 Flush；GPU 上和沒協商向量的場次一樣
            vr_mv.idle();
          } else if (vr_mv.ok()) {
            ID3D11ShaderResourceView *empty_ps = nullptr;
            device_ctx->PSSetShaderResources(0, 1, &empty_ps);
            const bool has_game_mv = static_cast<bool>(img.vr->game_mv);
            if (defer_vr_mv) {
              // §VR-FRUC-SRV：先 Flush 色彩轉換讓 NVENC 不必等向量計算；向量計算延後到 nvEncEncodePicture 送出後並行執行
              device_ctx->Flush();
            }
            vr_mv.set_video_kbps(vr_mv_video_kbps);
            vr_mv.set_live_fps(vr_mv_live_fps);
            vr_mv.stage(
              img_ctx.encoder_input_res.get(),
              img.width,
              img.height,
              img.format == DXGI_FORMAT_R16G16B16A16_FLOAT,
              *img.vr,
              vr_mv_enc_div,
              has_game_mv
            );
            if (!defer_vr_mv) {
              vr_mv.dispatch_staged();
            }
          }
        }

        // No release needed — fence-based sync is unidirectional (capture signals, encoder waits)

        ID3D11ShaderResourceView *emptyShaderResourceView = nullptr;
        device_ctx->PSSetShaderResources(0, 1, &emptyShaderResourceView);
      } else {
        // §REVIEW-1215 R012：blank 幀不讀 capture texture，但輸出的 encoder 貼圖是跨幀重用的；
        // 沒有重新畫成黑色就會把上一張真幀再送一次（VR 的 push_black 依賴這裡）。
        auto black = create_black_texture_for_rtv_clear();
        if (black) {
          draw(black, out_Y_or_YUV_viewports_for_clear, out_UV_viewport_for_clear);
        }
        ID3D11ShaderResourceView *emptyShaderResourceView = nullptr;
        device_ctx->PSSetShaderResources(0, 1, &emptyShaderResourceView);
      }

      return 0;
    }

    void apply_colorspace(const ::video::sunshine_colorspace_t &colorspace) {
      auto color_vectors = ::video::color_vectors_from_colorspace(colorspace, true);

      if (format == DXGI_FORMAT_AYUV ||
          format == DXGI_FORMAT_R16_UINT ||
          format == DXGI_FORMAT_Y410) {
        color_vectors = ::video::color_vectors_from_colorspace(colorspace, false);
      }

      if (!color_vectors) {
        BOOST_LOG(error) << "No vector data for colorspace"sv;
        return;
      }

      auto color_matrix = make_buffer(device.get(), *color_vectors);
      if (!color_matrix) {
        BOOST_LOG(warning) << "Failed to create color matrix"sv;
        return;
      }

      device_ctx->VSSetConstantBuffers(3, 1, &color_matrix);
      device_ctx->PSSetConstantBuffers(0, 1, &color_matrix);
      this->color_matrix = std::move(color_matrix);
    }

    int init_output(ID3D11Texture2D *frame_texture, int width, int height) {
      // The underlying frame pool owns the texture, so we must reference it for ourselves
      frame_texture->AddRef();
      output_texture.reset(frame_texture);

      HRESULT status = S_OK;

#define create_vertex_shader_helper(x, y) \
  if (FAILED(status = device->CreateVertexShader(x->GetBufferPointer(), x->GetBufferSize(), nullptr, &y))) { \
    BOOST_LOG(error) << "Failed to create vertex shader " << #x << ": " << util::log_hex(status); \
    return -1; \
  }
#define create_pixel_shader_helper(x, y) \
  if (FAILED(status = device->CreatePixelShader(x->GetBufferPointer(), x->GetBufferSize(), nullptr, &y))) { \
    BOOST_LOG(error) << "Failed to create pixel shader " << #x << ": " << util::log_hex(status); \
    return -1; \
  }

      const bool downscaling = display->width > width || display->height > height;

      switch (format) {
        case DXGI_FORMAT_NV12:
          // Semi-planar 8-bit YUV 4:2:0
          create_vertex_shader_helper(convert_yuv420_planar_y_vs_hlsl, convert_Y_or_YUV_vs);
          create_pixel_shader_helper(convert_yuv420_planar_y_ps_hlsl, convert_Y_or_YUV_ps);
          create_pixel_shader_helper(convert_yuv420_planar_y_ps_linear_hlsl, convert_Y_or_YUV_fp16_ps);
          if (downscaling) {
            create_vertex_shader_helper(convert_yuv420_packed_uv_type0s_vs_hlsl, convert_UV_vs);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_hlsl, convert_UV_ps);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_linear_hlsl, convert_UV_fp16_ps);
          } else {
            create_vertex_shader_helper(convert_yuv420_packed_uv_type0_vs_hlsl, convert_UV_vs);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_hlsl, convert_UV_ps);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_linear_hlsl, convert_UV_fp16_ps);
          }
          break;

        case DXGI_FORMAT_P010:
          // Semi-planar 16-bit YUV 4:2:0, 10 most significant bits store the value
          create_vertex_shader_helper(convert_yuv420_planar_y_vs_hlsl, convert_Y_or_YUV_vs);
          create_pixel_shader_helper(convert_yuv420_planar_y_ps_hlsl, convert_Y_or_YUV_ps);
          if (display->is_hdr()) {
            create_pixel_shader_helper(convert_yuv420_planar_y_ps_perceptual_quantizer_hlsl, convert_Y_or_YUV_fp16_ps);
          } else {
            create_pixel_shader_helper(convert_yuv420_planar_y_ps_linear_hlsl, convert_Y_or_YUV_fp16_ps);
          }
          if (downscaling) {
            create_vertex_shader_helper(convert_yuv420_packed_uv_type0s_vs_hlsl, convert_UV_vs);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_hlsl, convert_UV_ps);
            if (display->is_hdr()) {
              create_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_perceptual_quantizer_hlsl, convert_UV_fp16_ps);
            } else {
              create_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_linear_hlsl, convert_UV_fp16_ps);
            }
          } else {
            create_vertex_shader_helper(convert_yuv420_packed_uv_type0_vs_hlsl, convert_UV_vs);
            create_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_hlsl, convert_UV_ps);
            if (display->is_hdr()) {
              create_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_perceptual_quantizer_hlsl, convert_UV_fp16_ps);
            } else {
              create_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_linear_hlsl, convert_UV_fp16_ps);
            }
          }
          break;

        case DXGI_FORMAT_R16_UINT:
          // Planar 16-bit YUV 4:4:4, 10 most significant bits store the value
          create_vertex_shader_helper(convert_yuv444_planar_vs_hlsl, convert_Y_or_YUV_vs);
          create_pixel_shader_helper(convert_yuv444_planar_ps_hlsl, convert_Y_or_YUV_ps);
          if (display->is_hdr()) {
            create_pixel_shader_helper(convert_yuv444_planar_ps_perceptual_quantizer_hlsl, convert_Y_or_YUV_fp16_ps);
          } else {
            create_pixel_shader_helper(convert_yuv444_planar_ps_linear_hlsl, convert_Y_or_YUV_fp16_ps);
          }
          break;

        case DXGI_FORMAT_AYUV:
          // Packed 8-bit YUV 4:4:4
          create_vertex_shader_helper(convert_yuv444_packed_vs_hlsl, convert_Y_or_YUV_vs);
          create_pixel_shader_helper(convert_yuv444_packed_ayuv_ps_hlsl, convert_Y_or_YUV_ps);
          create_pixel_shader_helper(convert_yuv444_packed_ayuv_ps_linear_hlsl, convert_Y_or_YUV_fp16_ps);
          break;

        case DXGI_FORMAT_Y410:
          // Packed 10-bit YUV 4:4:4
          create_vertex_shader_helper(convert_yuv444_packed_vs_hlsl, convert_Y_or_YUV_vs);
          create_pixel_shader_helper(convert_yuv444_packed_y410_ps_hlsl, convert_Y_or_YUV_ps);
          if (display->is_hdr()) {
            create_pixel_shader_helper(convert_yuv444_packed_y410_ps_perceptual_quantizer_hlsl, convert_Y_or_YUV_fp16_ps);
          } else {
            create_pixel_shader_helper(convert_yuv444_packed_y410_ps_linear_hlsl, convert_Y_or_YUV_fp16_ps);
          }
          break;

        default:
          BOOST_LOG(error) << "Unable to create shaders because of the unrecognized surface format";
          return -1;
      }

#undef create_vertex_shader_helper
#undef create_pixel_shader_helper

      auto out_width = width;
      auto out_height = height;

      float in_width = display ? (float) display->width : 0.0f;
      float in_height = display ? (float) display->height : 0.0f;
      if (in_width <= 0.0f || in_height <= 0.0f || out_width <= 0 || out_height <= 0) {
        BOOST_LOG(error) << "Invalid dimensions for init_output: in=" << in_width << 'x' << in_height << " out=" << out_width << 'x' << out_height;
        return -1;
      }


      // Ensure aspect ratio is maintained
      auto scalar = std::fminf(out_width / in_width, out_height / in_height);
      auto out_width_f = in_width * scalar;
      auto out_height_f = in_height * scalar;

      // result is always positive
      auto offsetX = (out_width - out_width_f) / 2;
      auto offsetY = (out_height - out_height_f) / 2;

      out_Y_or_YUV_viewports[0] = {offsetX, offsetY, out_width_f, out_height_f, 0.0f, 1.0f};  // Y plane
      out_Y_or_YUV_viewports[1] = out_Y_or_YUV_viewports[0];  // U plane
      out_Y_or_YUV_viewports[1].TopLeftY += out_height;
      out_Y_or_YUV_viewports[2] = out_Y_or_YUV_viewports[1];  // V plane
      out_Y_or_YUV_viewports[2].TopLeftY += out_height;

      out_Y_or_YUV_viewports_for_clear[0] = {0, 0, (float) out_width, (float) out_height, 0.0f, 1.0f};  // Y plane
      out_Y_or_YUV_viewports_for_clear[1] = out_Y_or_YUV_viewports_for_clear[0];  // U plane
      out_Y_or_YUV_viewports_for_clear[1].TopLeftY += out_height;
      out_Y_or_YUV_viewports_for_clear[2] = out_Y_or_YUV_viewports_for_clear[1];  // V plane
      out_Y_or_YUV_viewports_for_clear[2].TopLeftY += out_height;

      out_UV_viewport = {offsetX / 2, offsetY / 2, out_width_f / 2, out_height_f / 2, 0.0f, 1.0f};
      out_UV_viewport_for_clear = {0, 0, (float) out_width / 2, (float) out_height / 2, 0.0f, 1.0f};

      float subsample_offset_in[16 / sizeof(float)] {1.0f / (float) out_width_f, 1.0f / (float) out_height_f};  // aligned to 16-byte
      subsample_offset = make_buffer(device.get(), subsample_offset_in);

      if (!subsample_offset) {
        BOOST_LOG(error) << "Failed to create subsample offset vertex constant buffer";
        return -1;
      }
      device_ctx->VSSetConstantBuffers(0, 1, &subsample_offset);

      {
        int32_t rotation_modifier = display->display_rotation == DXGI_MODE_ROTATION_UNSPECIFIED ? 0 : display->display_rotation - 1;
        int32_t rotation_data[16 / sizeof(int32_t)] {-rotation_modifier};  // aligned to 16-byte
        auto rotation = make_buffer(device.get(), rotation_data);
        if (!rotation) {
          BOOST_LOG(error) << "Failed to create display rotation vertex constant buffer";
          return -1;
        }
        device_ctx->VSSetConstantBuffers(1, 1, &rotation);
      }

      DXGI_FORMAT rtv_Y_or_YUV_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT rtv_UV_format = DXGI_FORMAT_UNKNOWN;
      bool rtv_simple_clear = false;

      switch (format) {
        case DXGI_FORMAT_NV12:
          rtv_Y_or_YUV_format = DXGI_FORMAT_R8_UNORM;
          rtv_UV_format = DXGI_FORMAT_R8G8_UNORM;
          rtv_simple_clear = true;
          break;

        case DXGI_FORMAT_P010:
          rtv_Y_or_YUV_format = DXGI_FORMAT_R16_UNORM;
          rtv_UV_format = DXGI_FORMAT_R16G16_UNORM;
          rtv_simple_clear = true;
          break;

        case DXGI_FORMAT_AYUV:
          rtv_Y_or_YUV_format = DXGI_FORMAT_R8G8B8A8_UINT;
          break;

        case DXGI_FORMAT_R16_UINT:
          rtv_Y_or_YUV_format = DXGI_FORMAT_R16_UINT;
          break;

        case DXGI_FORMAT_Y410:
          rtv_Y_or_YUV_format = DXGI_FORMAT_R10G10B10A2_UINT;
          break;

        default:
          BOOST_LOG(error) << "Unable to create render target views because of the unrecognized surface format";
          return -1;
      }

      auto create_rtv = [&](auto &rt, DXGI_FORMAT rt_format) -> bool {
        D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
        rtv_desc.Format = rt_format;
        rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

        auto status = device->CreateRenderTargetView(output_texture.get(), &rtv_desc, &rt);
        if (FAILED(status)) {
          BOOST_LOG(error) << "Failed to create render target view: " << util::log_hex(status);
          return false;
        }

        return true;
      };

      // Create Y/YUV render target view
      if (!create_rtv(out_Y_or_YUV_rtv, rtv_Y_or_YUV_format)) {
        return -1;
      }

      // Create UV render target view if needed
      if (rtv_UV_format != DXGI_FORMAT_UNKNOWN && !create_rtv(out_UV_rtv, rtv_UV_format)) {
        return -1;
      }

      if (rtv_simple_clear) {
        // Clear the RTVs to ensure the aspect ratio padding is black
        const float y_black[] = {0.0f, 0.0f, 0.0f, 0.0f};
        device_ctx->ClearRenderTargetView(out_Y_or_YUV_rtv.get(), y_black);
        if (out_UV_rtv) {
          const float uv_black[] = {0.5f, 0.5f, 0.5f, 0.5f};
          device_ctx->ClearRenderTargetView(out_UV_rtv.get(), uv_black);
        }
        rtvs_cleared = true;
      } else {
        // Can't use ClearRenderTargetView(), will clear on first convert()
        rtvs_cleared = false;
      }

      return 0;
    }

    int init(std::shared_ptr<platf::display_t> display, adapter_t::pointer adapter_p, pix_fmt_e pix_fmt) {
      switch (pix_fmt) {
        case pix_fmt_e::nv12:
          format = DXGI_FORMAT_NV12;
          break;

        case pix_fmt_e::p010:
          format = DXGI_FORMAT_P010;
          break;

        case pix_fmt_e::ayuv:
          format = DXGI_FORMAT_AYUV;
          break;

        case pix_fmt_e::yuv444p16:
          format = DXGI_FORMAT_R16_UINT;
          break;

        case pix_fmt_e::y410:
          format = DXGI_FORMAT_Y410;
          break;

        default:
          BOOST_LOG(error) << "D3D11 backend doesn't support pixel format: " << from_pix_fmt(pix_fmt);
          return -1;
      }

      D3D_FEATURE_LEVEL featureLevels[] {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1
      };

      HRESULT status = D3D11CreateDevice(
        adapter_p,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_FLAGS | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        featureLevels,
        sizeof(featureLevels) / sizeof(D3D_FEATURE_LEVEL),
        D3D11_SDK_VERSION,
        &device,
        nullptr,
        &device_ctx
      );

      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create encoder D3D11 device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      dxgi::dxgi_t dxgi;
      status = device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Failed to query DXGI interface from device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      status = dxgi->SetGPUThreadPriority(7);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Failed to increase encoding GPU thread priority. Please run application as administrator for optimal performance.";
      }

      auto default_color_vectors = ::video::color_vectors_from_colorspace({::video::colorspace_e::rec601, false, 8}, true);
      if (!default_color_vectors) {
        BOOST_LOG(error) << "Missing color vectors for Rec. 601"sv;
        return -1;
      }

      color_matrix = make_buffer(device.get(), *default_color_vectors);
      if (!color_matrix) {
        BOOST_LOG(error) << "Failed to create color matrix buffer"sv;
        return -1;
      }
      device_ctx->VSSetConstantBuffers(3, 1, &color_matrix);
      device_ctx->PSSetConstantBuffers(0, 1, &color_matrix);

      this->display = std::dynamic_pointer_cast<display_base_t>(display);
      if (!this->display) {
        return -1;
      }
      display = nullptr;

      blend_disable = make_blend(device.get(), false, false);
      if (!blend_disable) {
        return -1;
      }

      D3D11_SAMPLER_DESC sampler_desc {};
      sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
      sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      sampler_desc.MinLOD = 0;
      sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;

      status = device->CreateSamplerState(&sampler_desc, &sampler_linear);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create point sampler state [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      device_ctx->OMSetBlendState(blend_disable.get(), nullptr, 0xFFFFFFFFu);
      device_ctx->PSSetSamplers(0, 1, &sampler_linear);
      device_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

      return 0;
    }

    struct encoder_img_ctx_t {
      // Used to determine if the underlying texture changes.
      // Not safe for actual use by the encoder!
      texture2d_t::const_pointer capture_texture_p;
      uint64_t capture_incarnation = 0;  ///< §ENC-FENCE-ABA：開啟時那張 img 的 incarnation

      texture2d_t encoder_texture;
      shader_res_t encoder_input_res;
      fence_t encoder_fence;           // Shared fence opened on encoder device
      device_ctx4_t encoder_ctx4;      // D3D11.4 context for fence Wait

      std::weak_ptr<const platf::img_t> img_weak;

      void reset() {
        capture_texture_p = nullptr;
        capture_incarnation = 0;
        encoder_texture.reset();
        encoder_input_res.reset();
        encoder_fence.reset();
        encoder_ctx4.reset();
        img_weak.reset();
      }
    };

    int initialize_image_context(const img_d3d_t &img, encoder_img_ctx_t &img_ctx) {
      // If we've already opened the shared texture, we're done
      const uint64_t incarnation = img.incarnation.load(std::memory_order_acquire);
      if (img_ctx.encoder_texture && img.capture_texture.get() == img_ctx.capture_texture_p) {
        if (incarnation == img_ctx.capture_incarnation) {
          return 0;
        }
        // §ENC-FENCE-ABA：位址相同但已經重建過（舊 fence 已釋放、值歸零）。不重開就會拿舊 fence 等新值、編碼卡死。
        BOOST_LOG(info) << "[VIPLE-ENC-FENCE] img="sv << img.id << " texture address reused after rebuild (incarnation "sv
                        << img_ctx.capture_incarnation << " -> "sv << incarnation << ") - reopening shared texture and fence"sv;
      }

      // Reset this image context in case it was used before with a different texture.
      // Textures can change when transitioning from a dummy image to a real image.
      img_ctx.reset();

      device1_t device1;
      auto status = device->QueryInterface(__uuidof(ID3D11Device1), (void **) &device1);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to query ID3D11Device1 [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Open a handle to the shared texture
      status = device1->OpenSharedResource1(img.encoder_texture_handle, __uuidof(ID3D11Texture2D), (void **) &img_ctx.encoder_texture);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to open shared image texture [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Open the shared fence on the encoder device for GPU synchronization
      device5_t device5;
      status = device->QueryInterface(__uuidof(ID3D11Device5), (void **) &device5);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to query ID3D11Device5 for fence support [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      status = device5->OpenSharedFence(img.fence_shared_handle, __uuidof(ID3D11Fence), (void **) &img_ctx.encoder_fence);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to open shared fence on encoder device [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Get D3D11.4 device context for fence Wait operations
      status = device_ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **) &img_ctx.encoder_ctx4);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to query ID3D11DeviceContext4 [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Create the SRV for the encoder texture
      status = device->CreateShaderResourceView(img_ctx.encoder_texture.get(), nullptr, &img_ctx.encoder_input_res);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create shader resource view for encoding [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      img_ctx.capture_texture_p = img.capture_texture.get();
      img_ctx.capture_incarnation = incarnation;

      img_ctx.img_weak = img.weak_from_this();

      return 0;
    }

    shader_res_t create_black_texture_for_rtv_clear() {
      constexpr auto width = 32;
      constexpr auto height = 32;

      D3D11_TEXTURE2D_DESC texture_desc = {};
      texture_desc.Width = width;
      texture_desc.Height = height;
      texture_desc.MipLevels = 1;
      texture_desc.ArraySize = 1;
      texture_desc.SampleDesc.Count = 1;
      texture_desc.Usage = D3D11_USAGE_IMMUTABLE;
      texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

      std::vector<uint8_t> mem(4 * width * height, 0);
      D3D11_SUBRESOURCE_DATA texture_data = {mem.data(), 4 * width, 0};

      texture2d_t texture;
      auto status = device->CreateTexture2D(&texture_desc, &texture_data, &texture);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create black texture: " << util::log_hex(status);
        return {};
      }

      shader_res_t resource_view;
      status = device->CreateShaderResourceView(texture.get(), nullptr, &resource_view);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create black texture resource view: " << util::log_hex(status);
        return {};
      }

      return resource_view;
    }

    ::video::color_t *color_p;

    buf_t subsample_offset;
    buf_t color_matrix;

    blend_t blend_disable;
    sampler_state_t sampler_linear;

    render_target_t out_Y_or_YUV_rtv;
    render_target_t out_UV_rtv;
    bool rtvs_cleared = false;

    // d3d_img_t::id -> encoder_img_ctx_t
    // These store the encoder textures for each img_t that passes through
    // convert(). We can't store them in the img_t itself because it is shared
    // amongst multiple hwdevice_t objects (and therefore multiple ID3D11Devices).
    std::map<uint32_t, encoder_img_ctx_t> img_ctx_map;

    std::shared_ptr<display_base_t> display;

    vs_t convert_Y_or_YUV_vs;
    ps_t convert_Y_or_YUV_ps;
    ps_t convert_Y_or_YUV_fp16_ps;

    vs_t convert_UV_vs;
    ps_t convert_UV_ps;
    ps_t convert_UV_fp16_ps;

    std::array<D3D11_VIEWPORT, 3> out_Y_or_YUV_viewports;
    std::array<D3D11_VIEWPORT, 3> out_Y_or_YUV_viewports_for_clear;
    D3D11_VIEWPORT out_UV_viewport;
    D3D11_VIEWPORT out_UV_viewport_for_clear;

    DXGI_FORMAT format;

    device_t device;
    device_ctx_t device_ctx;

    texture2d_t output_texture;

    // §FLAT-FRUC-SRV：-1＝這個場次沒有協商（不做事）；0＝H.264、1＝HEVC
    int flat_mv_codec = -1;
    int flat_mv_cell_log2 = 4;
    // §FLAT-FRUC-SRV-AUTO：目標出幀率與診斷延遲（由 video.cpp 的 encode_device 帶進來）
    int flat_mv_fps = 60;
    int flat_mv_open_fps = 0;  // §FRUC-SRV-FULL-RATE
    int flat_mv_test_delay_ms = 0;
    int flat_mv_test_delay_secs = 0;
    // §REVIEW-1203 #5：由 encode_device_t 帶進來；Windows 平面擷取目前都不是事件驅動，實際一律 false
    bool flat_mv_content_paced = false;
    // §FLAT-FRUC-SRV-IGPU：內顯時由 video.cpp 設 true；成本超支先加粗格子，加不上去才停用
    bool flat_mv_gpu_integrated = false;
    // §FLAT-MV-LAYOUT：編碼輸出尺寸（0＝不知道＝不補格）
    int flat_mv_enc_w = 0;
    int flat_mv_enc_h = 0;
    bool flat_mv_tried = false;
    flat_mv_estimator_t flat_mv;
    // §VR-FRUC-SRV
    int vr_mv_mode = 0;
    int vr_mv_fps = 90;
    int vr_mv_tile_w = 0;
    int vr_mv_tile_h = 0;
    int vr_mv_fovea_pct = 100;
    int vr_mv_fovea_inset_u0 = 0;
    float vr_mv_tan_w = 3.2f;
    float vr_mv_tan_h = 3.2f;
    float vr_mv_ipd_m = 0.063f;
    float vr_mv_cx_l = 0.5f;
    float vr_mv_cx_r = 0.5f;
    float vr_mv_cy_l = 0.5f;
    float vr_mv_cy_r = 0.5f;
    int vr_mv_enc_div = 1;
    int vr_mv_live_fps = 0;
    int vr_mv_video_kbps = 0;
    int vr_mv_test_delay_ms = 0;
    int vr_mv_test_delay_secs = 0;
    bool vr_mv_tried = false;
    vr_mv_estimator_t vr_mv;
  };

  class d3d_avcodec_encode_device_t: public avcodec_encode_device_t {
  public:
    int init(std::shared_ptr<platf::display_t> display, adapter_t::pointer adapter_p, pix_fmt_e pix_fmt) {
      int result = base.init(display, adapter_p, pix_fmt);
      data = base.device.get();
      return result;
    }

    int convert(platf::img_t &img_base) override {
      base.flat_mv_codec = flat_mv_codec;
      base.flat_mv_cell_log2 = flat_mv_cell_log2;
      base.flat_mv_fps = flat_mv_fps;
      base.flat_mv_open_fps = flat_mv_open_fps;
      base.flat_mv_test_delay_ms = flat_mv_test_delay_ms;
      base.flat_mv_test_delay_secs = flat_mv_test_delay_secs;
      base.flat_mv_content_paced = flat_mv_content_paced;
      base.flat_mv_gpu_integrated = flat_mv_gpu_integrated;
      base.flat_mv_enc_w = flat_mv_enc_w;
      base.flat_mv_enc_h = flat_mv_enc_h;
      base.vr_mv_mode = vr_mv_mode;
      base.vr_mv_fps = vr_mv_fps;
      base.vr_mv_tile_w = vr_mv_tile_w;
      base.vr_mv_tile_h = vr_mv_tile_h;
      base.vr_mv_fovea_pct = vr_mv_fovea_pct;
      base.vr_mv_fovea_inset_u0 = vr_mv_fovea_inset_u0;
      base.vr_mv_tan_w = vr_mv_tan_w;
      base.vr_mv_tan_h = vr_mv_tan_h;
      base.vr_mv_ipd_m = vr_mv_ipd_m;
      base.vr_mv_cx_l = vr_mv_cx_l;
      base.vr_mv_cx_r = vr_mv_cx_r;
      base.vr_mv_cy_l = vr_mv_cy_l;
      base.vr_mv_cy_r = vr_mv_cy_r;
      base.vr_mv_enc_div = vr_mv_enc_div;
      base.vr_mv_live_fps = vr_mv_live_fps;
      base.vr_mv_video_kbps = vr_mv_video_kbps;
      base.vr_mv_test_delay_ms = vr_mv_test_delay_ms;
      base.vr_mv_test_delay_secs = vr_mv_test_delay_secs;
      return base.convert(img_base, /*defer_vr_mv=*/false);
    }

    bool flat_mv_take(std::vector<uint8_t> &nal) override {
      if (base.flat_mv.ok()) {
        base.flat_mv.set_fps(flat_mv_fps);  // 靜止畫面不會進 convert()，預算在這裡也要跟著現在的幀率
      }
      return base.flat_mv.take(nal);
    }

    std::shared_ptr<::video::vr_game_mv_job_t> vr_mv_begin_job() override {
      return base.vr_mv.begin_job();
    }

    void vr_mv_finish_job(const std::shared_ptr<::video::vr_game_mv_job_t> &job) override {
      base.vr_mv.finish_job(job);
    }

    void apply_colorspace() override {
      base.apply_colorspace(colorspace);
    }

    void init_hwframes(AVHWFramesContext *frames) override {
      // We may be called with a QSV or D3D11VA context
      if (frames->device_ctx->type == AV_HWDEVICE_TYPE_D3D11VA) {
        auto d3d11_frames = (AVD3D11VAFramesContext *) frames->hwctx;

        // The encoder requires textures with D3D11_BIND_RENDER_TARGET set
        d3d11_frames->BindFlags = D3D11_BIND_RENDER_TARGET;
        d3d11_frames->MiscFlags = 0;
      }

      // We require a single texture
      frames->initial_pool_size = 1;
    }

    int prepare_to_derive_context(int hw_device_type) override {
      // QuickSync requires our device to be multithread-protected
      if (hw_device_type == AV_HWDEVICE_TYPE_QSV) {
        multithread_t mt;

        auto status = base.device->QueryInterface(IID_ID3D11Multithread, (void **) &mt);
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Failed to query ID3D11Multithread interface from device [0x"sv << util::hex(status).to_string_view() << ']';
          return -1;
        }

        mt->SetMultithreadProtected(TRUE);
      }

      return 0;
    }

    int set_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx) override {
      this->hwframe.reset(frame);
      this->frame = frame;

      // Populate this frame with a hardware buffer if one isn't there already
      if (!frame->buf[0]) {
        auto err = av_hwframe_get_buffer(hw_frames_ctx, frame, 0);
        if (err) {
          char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
          BOOST_LOG(error) << "Failed to get hwframe buffer: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, err);
          return -1;
        }
      }

      // If this is a frame from a derived context, we'll need to map it to D3D11
      ID3D11Texture2D *frame_texture;
      if (frame->format != AV_PIX_FMT_D3D11) {
        frame_t d3d11_frame {av_frame_alloc()};
        if (!d3d11_frame) {
          BOOST_LOG(error) << "Failed to allocate D3D11 frame for mapping"sv;
          return -1;
        }

        d3d11_frame->format = AV_PIX_FMT_D3D11;

        auto err = av_hwframe_map(d3d11_frame.get(), frame, AV_HWFRAME_MAP_WRITE | AV_HWFRAME_MAP_OVERWRITE);
        if (err) {
          char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
          BOOST_LOG(error) << "Failed to map D3D11 frame: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, err);
          return -1;
        }

        // Get the texture from the mapped frame
        frame_texture = (ID3D11Texture2D *) d3d11_frame->data[0];
      } else {
        // Otherwise, we can just use the texture inside the original frame
        frame_texture = (ID3D11Texture2D *) frame->data[0];
      }

      return base.init_output(frame_texture, frame->width, frame->height);
    }

  private:
    d3d_base_encode_device base;
    frame_t hwframe;
  };

  class d3d_nvenc_encode_device_t: public nvenc_encode_device_t {
  public:
    bool init_device(std::shared_ptr<platf::display_t> display, adapter_t::pointer adapter_p, pix_fmt_e pix_fmt) {
      buffer_format = nvenc::nvenc_format_from_sunshine_format(pix_fmt);
      if (buffer_format == NV_ENC_BUFFER_FORMAT_UNDEFINED) {
        BOOST_LOG(error) << "Unexpected pixel format for NvENC ["sv << from_pix_fmt(pix_fmt) << ']';
        return false;
      }

      if (base.init(display, adapter_p, pix_fmt)) {
        return false;
      }

      if (pix_fmt == pix_fmt_e::yuv444p16) {
        nvenc_d3d = std::make_unique<nvenc::nvenc_d3d11_on_cuda>(base.device.get());
      } else {
        nvenc_d3d = std::make_unique<nvenc::nvenc_d3d11_native>(base.device.get());
      }
      nvenc = nvenc_d3d.get();

      return true;
    }

    bool init_encoder(const ::video::config_t &client_config, const ::video::sunshine_colorspace_t &colorspace) override {
      if (!nvenc_d3d) {
        return false;
      }

      auto nvenc_colorspace = nvenc::nvenc_colorspace_from_sunshine_colorspace(colorspace);
      if (!nvenc_d3d->create_encoder(config::video.nv, client_config, nvenc_colorspace, buffer_format)) {
        return false;
      }

      base.apply_colorspace(colorspace);
      return base.init_output(nvenc_d3d->get_input_texture(), client_config.width, client_config.height) == 0;
    }

    int convert(platf::img_t &img_base) override {
      base.flat_mv_codec = flat_mv_codec;
      base.flat_mv_cell_log2 = flat_mv_cell_log2;
      base.flat_mv_fps = flat_mv_fps;
      base.flat_mv_open_fps = flat_mv_open_fps;
      base.flat_mv_test_delay_ms = flat_mv_test_delay_ms;
      base.flat_mv_test_delay_secs = flat_mv_test_delay_secs;
      base.flat_mv_content_paced = flat_mv_content_paced;
      base.flat_mv_gpu_integrated = flat_mv_gpu_integrated;
      base.flat_mv_enc_w = flat_mv_enc_w;
      base.flat_mv_enc_h = flat_mv_enc_h;
      base.vr_mv_mode = vr_mv_mode;
      base.vr_mv_fps = vr_mv_fps;
      base.vr_mv_tile_w = vr_mv_tile_w;
      base.vr_mv_tile_h = vr_mv_tile_h;
      base.vr_mv_fovea_pct = vr_mv_fovea_pct;
      base.vr_mv_fovea_inset_u0 = vr_mv_fovea_inset_u0;
      base.vr_mv_tan_w = vr_mv_tan_w;
      base.vr_mv_tan_h = vr_mv_tan_h;
      base.vr_mv_ipd_m = vr_mv_ipd_m;
      base.vr_mv_cx_l = vr_mv_cx_l;
      base.vr_mv_cx_r = vr_mv_cx_r;
      base.vr_mv_cy_l = vr_mv_cy_l;
      base.vr_mv_cy_r = vr_mv_cy_r;
      base.vr_mv_enc_div = vr_mv_enc_div;
      base.vr_mv_live_fps = vr_mv_live_fps;
      base.vr_mv_video_kbps = vr_mv_video_kbps;
      base.vr_mv_test_delay_ms = vr_mv_test_delay_ms;
      base.vr_mv_test_delay_secs = vr_mv_test_delay_secs;
      return base.convert(img_base, /*defer_vr_mv=*/true);
    }

    bool flat_mv_take(std::vector<uint8_t> &nal) override {
      if (base.flat_mv.ok()) {
        base.flat_mv.set_fps(flat_mv_fps);  // 靜止畫面不會進 convert()，預算在這裡也要跟著現在的幀率
      }
      return base.flat_mv.take(nal);
    }

    std::shared_ptr<::video::vr_game_mv_job_t> vr_mv_begin_job() override {
      return base.vr_mv.begin_job();
    }

    void vr_mv_finish_job(const std::shared_ptr<::video::vr_game_mv_job_t> &job) override {
      base.vr_mv.finish_job(job);
    }

    void vr_mv_run_staged() override {
      // §VR-MV-AFTER-SEND：這裡只把計算推給 GPU 與硬體編碼重疊；收尾等影像送出後在 vr_mv_finish_job() 做
      base.vr_mv.dispatch_staged();
    }

  private:
    d3d_base_encode_device base;
    std::unique_ptr<nvenc::nvenc_d3d11> nvenc_d3d;
    NV_ENC_BUFFER_FORMAT buffer_format = NV_ENC_BUFFER_FORMAT_UNDEFINED;
  };

  bool set_cursor_texture(device_t::pointer device, gpu_cursor_t &cursor, util::buffer_t<std::uint8_t> &&cursor_img, DXGI_OUTDUPL_POINTER_SHAPE_INFO &shape_info) {
    // This cursor image may not be used
    if (cursor_img.size() == 0 || shape_info.Width == 0 || shape_info.Height == 0) {
      cursor.input_res.reset();
      cursor.set_texture(0, 0, nullptr);
      return true;
    }

    D3D11_SUBRESOURCE_DATA data {
      std::begin(cursor_img),
      4 * shape_info.Width,
      0
    };

    // Create texture for cursor
    D3D11_TEXTURE2D_DESC t {};
    t.Width = shape_info.Width;
    t.Height = cursor_img.size() / data.SysMemPitch;
    t.MipLevels = 1;
    t.ArraySize = 1;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_IMMUTABLE;
    t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    t.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    texture2d_t texture;
    auto status = device->CreateTexture2D(&t, &data, &texture);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create mouse texture [0x"sv << util::hex(status).to_string_view() << ']';
      return false;
    }

    // Free resources before allocating on the next line.
    cursor.input_res.reset();
    status = device->CreateShaderResourceView(texture.get(), nullptr, &cursor.input_res);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create cursor shader resource view [0x"sv << util::hex(status).to_string_view() << ']';
      return false;
    }

    cursor.set_texture(t.Width, t.Height, std::move(texture));
    return true;
  }

  capture_e display_ddup_vram_t::snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) {
    HRESULT status;
    DXGI_OUTDUPL_FRAME_INFO frame_info;

    resource_t::pointer res_p {};
    auto capture_status = dup.next_frame(frame_info, timeout, &res_p);
    resource_t res {res_p};

    if (capture_status != capture_e::ok) {
      return capture_status;
    }

    const bool mouse_update_flag = frame_info.LastMouseUpdateTime.QuadPart != 0 || frame_info.PointerShapeBufferSize > 0;
    const bool frame_update_flag = frame_info.LastPresentTime.QuadPart != 0;
    const bool update_flag = mouse_update_flag || frame_update_flag;

    if (!update_flag) {
      return capture_e::timeout;
    }

    std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
    if (auto qpc_displayed = std::max(frame_info.LastPresentTime.QuadPart, frame_info.LastMouseUpdateTime.QuadPart)) {
      // Translate QueryPerformanceCounter() value to steady_clock time point
      // M1b S1-01：改走共用換算（修正後的 qpc_time_difference、未來／過舊防呆、K9 節拍錨點取樣）
      frame_timestamp = frame_timestamp_from_qpc(qpc_displayed);
    }

    if (frame_info.PointerShapeBufferSize > 0) {
      DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info {};

      util::buffer_t<std::uint8_t> img_data {frame_info.PointerShapeBufferSize};

      UINT dummy;
      status = dup.dup->GetFramePointerShape(img_data.size(), std::begin(img_data), &dummy, &shape_info);
      // §REVIEW-1127 video #2：模式切換時 duplication 失效會回 ACCESS_LOST，與 next_frame 一致改走 reinit
      if (status == DXGI_ERROR_ACCESS_LOST) {
        BOOST_LOG(info) << "Pointer shape: desktop duplication access lost; reinitializing"sv;
        return capture_e::reinit;
      }
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to get new pointer shape [0x"sv << util::hex(status).to_string_view() << ']';

        return capture_e::error;
      }

      auto alpha_cursor_img = make_cursor_alpha_image(img_data, shape_info);
      auto xor_cursor_img = make_cursor_xor_image(img_data, shape_info);

      if (!set_cursor_texture(device.get(), cursor_alpha, std::move(alpha_cursor_img), shape_info) ||
          !set_cursor_texture(device.get(), cursor_xor, std::move(xor_cursor_img), shape_info)) {
        return capture_e::error;
      }
    }

    if (frame_info.LastMouseUpdateTime.QuadPart) {
      cursor_alpha.set_pos(frame_info.PointerPosition.Position.x, frame_info.PointerPosition.Position.y, width, height, display_rotation, frame_info.PointerPosition.Visible);

      cursor_xor.set_pos(frame_info.PointerPosition.Position.x, frame_info.PointerPosition.Position.y, width, height, display_rotation, frame_info.PointerPosition.Visible);
    }

    const bool blend_mouse_cursor_flag = (cursor_alpha.visible || cursor_xor.visible) && cursor_visible;

    // §CLIENT-CURSOR：不畫游標時，只有滑鼠動的更新不產生新畫面（游標位置與形狀已在上面更新完，恢復畫時才正確）。
    // 切換的那一刻不跳過：由畫變不畫時下面既有的底圖還原路徑會送一張去掉舊游標的畫面（cursor_bg 那套）；
    // 由不畫變畫時 cursor_visible 為真、本來就走畫游標的那條路。桌面真的有新畫面（frame_update）時也不跳過。
    {
      const bool client_cursor_transition = client_cursor_have_prev && cursor_visible != client_cursor_prev_visible;
      if (!cursor_visible && mouse_update_flag && !frame_update_flag && client_cursor_clean_shown && !client_cursor_transition) {
        client_cursor_prev_visible = cursor_visible;
        client_cursor_have_prev = true;
        return capture_e::timeout;
      }
    }

    texture2d_t src {};
    if (frame_update_flag) {
      // Get the texture object from this frame
      status = res->QueryInterface(IID_ID3D11Texture2D, (void **) &src);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't query interface [0x"sv << util::hex(status).to_string_view() << ']';
        return capture_e::error;
      }

      if (!src) {
        return capture_e::error;
      }
      D3D11_TEXTURE2D_DESC desc;
      src->GetDesc(&desc);

      // It's possible for our display enumeration to race with mode changes and result in
      // mismatched image pool and desktop texture sizes. If this happens, just reinit again.
      if (desc.Width != width_before_rotation || desc.Height != height_before_rotation) {
        BOOST_LOG(info) << "Capture size changed ["sv << width << 'x' << height << " -> "sv << desc.Width << 'x' << desc.Height << ']';
        return capture_e::reinit;
      }

      // If we don't know the capture format yet, grab it from this texture
      if (capture_format == DXGI_FORMAT_UNKNOWN) {
        capture_format = desc.Format;
        BOOST_LOG(info) << "Capture format ["sv << dxgi_format_to_string(capture_format) << ']';
      }

      // It's also possible for the capture format to change on the fly. If that happens,
      // reinitialize capture to try format detection again and create new images.
      if (capture_format != desc.Format) {
        BOOST_LOG(info) << "Capture format changed ["sv << dxgi_format_to_string(capture_format) << " -> "sv << dxgi_format_to_string(desc.Format) << ']';
        return capture_e::reinit;
      }
    }

    enum class lfa {
      nothing,
      replace_surface_with_img,
      replace_img_with_surface,
      copy_src_to_img,
      copy_src_to_surface,
    };

    enum class ofa {
      forward_last_img,
      copy_last_surface_and_blend_cursor,
      dummy_fallback,
      // §PERF-R3-B23：小塊路徑已經寫好 img_out，下面兩個 switch 不再複製。
      already_produced,
    };

    // §PERF-R3-B23：這張走小塊還是整張中介面。沒有要為游標複製時維持 none。
    enum class cursor_copy_e {
      none,
      small,
      full,
    };
    auto copy_kind = cursor_copy_e::none;

    // §PERF-R3-B23：游標 viewport 在 set_pos 裡已經換成擷取貼圖座標（含旋轉）。
    // 像素 i 的中心是 i+0.5，viewport [e0, e1) 蓋到 ceil(e0-0.5) <= i < ceil(e1-0.5)。
    // 整數邊界時就是 [e0, e1)。alpha 與 xor 取聯集，再各邊多留 1 像素後夾進畫面：
    // 少存會在游標移開時留殘影；多存的像素還原成原值，結果仍與只畫 viewport 相同。
    struct cursor_px_rect_t {
      int x = 0;
      int y = 0;
      int w = 0;
      int h = 0;
      bool empty() const {
        return w <= 0 || h <= 0;
      }
    };
    auto covered_rect = [&](const D3D11_VIEWPORT &vp) -> cursor_px_rect_t {
      cursor_px_rect_t r;
      const int tex_w = width_before_rotation;
      const int tex_h = height_before_rotation;
      if (tex_w <= 0 || tex_h <= 0 || !(vp.Width > 0.f) || !(vp.Height > 0.f)) {
        return r;
      }
      const double x0 = static_cast<double>(vp.TopLeftX);
      const double y0 = static_cast<double>(vp.TopLeftY);
      const double x1 = x0 + static_cast<double>(vp.Width);
      const double y1 = y0 + static_cast<double>(vp.Height);
      auto ceil_to_int = [](double v) -> int {
        if (!(v > -1.0e9)) {
          return -1000000000;
        }
        if (v > 1.0e9) {
          return 1000000000;
        }
        return static_cast<int>(std::ceil(v));
      };
      int left = ceil_to_int(x0 - 0.5);
      int top = ceil_to_int(y0 - 0.5);
      int right = ceil_to_int(x1 - 0.5);
      int bottom = ceil_to_int(y1 - 0.5);
      if (left < 0) {
        left = 0;
      }
      if (top < 0) {
        top = 0;
      }
      if (right > tex_w) {
        right = tex_w;
      }
      if (bottom > tex_h) {
        bottom = tex_h;
      }
      if (right <= left || bottom <= top) {
        return r;
      }
      r.x = left;
      r.y = top;
      r.w = right - left;
      r.h = bottom - top;
      return r;
    };
    auto unite_rect = [](cursor_px_rect_t a, cursor_px_rect_t b) -> cursor_px_rect_t {
      if (a.empty()) {
        return b;
      }
      if (b.empty()) {
        return a;
      }
      const int x0 = std::min(a.x, b.x);
      const int y0 = std::min(a.y, b.y);
      const int x1 = std::max(a.x + a.w, b.x + b.w);
      const int y1 = std::max(a.y + a.h, b.y + b.h);
      return {x0, y0, x1 - x0, y1 - y0};
    };

    cursor_px_rect_t draw_rect;
    if (blend_mouse_cursor_flag) {
      if (cursor_alpha.texture) {
        draw_rect = unite_rect(draw_rect, covered_rect(cursor_alpha.cursor_view));
      }
      if (cursor_xor.texture) {
        draw_rect = unite_rect(draw_rect, covered_rect(cursor_xor.cursor_view));
      }
      if (!draw_rect.empty()) {
        const int tex_w = width_before_rotation;
        const int tex_h = height_before_rotation;
        int left = draw_rect.x - 1;
        int top = draw_rect.y - 1;
        int right = draw_rect.x + draw_rect.w + 1;
        int bottom = draw_rect.y + draw_rect.h + 1;
        if (left < 0) {
          left = 0;
        }
        if (top < 0) {
          top = 0;
        }
        if (right > tex_w) {
          right = tex_w;
        }
        if (bottom > tex_h) {
          bottom = tex_h;
        }
        draw_rect.x = left;
        draw_rect.y = top;
        draw_rect.w = std::max(0, right - left);
        draw_rect.h = std::max(0, bottom - top);
      }
    }
    // 完全在畫面外、或還沒有游標貼圖：畫上去不會改任何像素，不必為了它複製整張。
    const bool draw_cursor = blend_mouse_cursor_flag && !draw_rect.empty() && capture_format != DXGI_FORMAT_UNKNOWN;

    auto last_frame_action = lfa::nothing;
    auto out_frame_action = ofa::dummy_fallback;

    if (capture_format == DXGI_FORMAT_UNKNOWN) {
      // We don't know the final capture format yet, so we will encode a black dummy image
      last_frame_action = lfa::nothing;
      out_frame_action = ofa::dummy_fallback;
    } else {
      if (src) {
        // We got a new frame from DesktopDuplication...
        if (draw_cursor) {
          // ...and we need to blend the mouse cursor onto it.
          // §PERF-R3-B23：預設仍是整張中介面。下面若小塊貼圖配置成功會改走 already_produced，
          // 這裡留著是配置失敗時的退路（輸出與以前相同）。
          last_frame_action = lfa::copy_src_to_surface;
          out_frame_action = ofa::copy_last_surface_and_blend_cursor;
        } else {
          // ...and we don't need to blend the mouse cursor.
          // Copy the frame to a new image from pull_free_image_cb and save the shared pointer to the image
          // in case the mouse cursor appears without a new frame from DesktopDuplication.
          last_frame_action = lfa::copy_src_to_img;
          // Use saved last image shared pointer as output image evading copy.
          out_frame_action = ofa::forward_last_img;
        }
      } else if (!std::holds_alternative<std::monostate>(last_frame_variant)) {
        // We didn't get a new frame from DesktopDuplication...
        if (draw_cursor) {
          // ...but we need to blend the mouse cursor.
          if (std::holds_alternative<std::shared_ptr<platf::img_t>>(last_frame_variant)) {
            // We have the shared pointer of the last image, replace it with intermediate surface
            // while copying contents so we can blend this and future mouse cursor updates.
            last_frame_action = lfa::replace_img_with_surface;
          }
          // Copy the intermediate surface which contains last DesktopDuplication frame
          // to a new image from pull_free_image_cb and blend the mouse cursor onto it.
          out_frame_action = ofa::copy_last_surface_and_blend_cursor;
        } else {
          // ...and we don't need to blend the mouse cursor.
          // This happens when the mouse cursor disappears from screen,
          // or there's mouse cursor on screen, but its drawing is disabled in sunshine.
          if (std::holds_alternative<texture2d_t>(last_frame_variant)) {
            // We have the intermediate surface that was used as the mouse cursor blending base.
            // Replace it with an image from pull_free_image_cb copying contents and freeing up the surface memory.
            // Save the shared pointer to the image in case the mouse cursor reappears.
            last_frame_action = lfa::replace_surface_with_img;
          }
          // Use saved last image shared pointer as output image evading copy.
          out_frame_action = ofa::forward_last_img;
        }
      }
    }

    auto create_surface = [&](texture2d_t &surface) -> bool {
      // Try to reuse the old surface if it hasn't been destroyed yet.
      if (old_surface_delayed_destruction) {
        surface.reset(old_surface_delayed_destruction.release());
        return true;
      }

      // Otherwise create a new surface.
      D3D11_TEXTURE2D_DESC t {};
      t.Width = width_before_rotation;
      t.Height = height_before_rotation;
      t.MipLevels = 1;
      t.ArraySize = 1;
      t.SampleDesc.Count = 1;
      t.Usage = D3D11_USAGE_DEFAULT;
      t.Format = capture_format;
      t.BindFlags = 0;
      status = device->CreateTexture2D(&t, nullptr, &surface);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create frame copy texture [0x"sv << util::hex(status).to_string_view() << ']';
        return false;
      }

      return true;
    };

    auto get_locked_d3d_img = [&](std::shared_ptr<platf::img_t> &img, bool dummy = false) -> std::tuple<std::shared_ptr<img_d3d_t>, texture_fence_helper> {
      auto d3d_img = std::static_pointer_cast<img_d3d_t>(img);

      // Finish creating the image (if it hasn't happened already),
      // also creates synchronization primitives for shared access from multiple direct3d devices.
      if (complete_img(d3d_img.get(), dummy)) {
        return {nullptr, nullptr};
      }

      // Create fence helper that will signal the fence when it goes out of scope,
      // telling the encoder device that capture writes are complete.
      texture_fence_helper fence_helper(device_ctx4.get(), d3d_img.get());
      if (!fence_helper.arm()) {
        BOOST_LOG(error) << "Failed to arm fence helper for capture texture";
        return {nullptr, nullptr};
      }

      // Clear the blank flag now that we're ready to capture into the image
      d3d_img->blank = false;

      return {std::move(d3d_img), std::move(fence_helper)};
    };

    // §PERF-R3-B23：游標合成留在 snapshot，不搬進 convert()。
    // convert() 有五種輸出格式、可能跨 device，而且已經在 YUV 域，和這裡的桌面像素不等價。
    auto blend_cursor = [&](img_d3d_t &d3d_img) {
      device_ctx->VSSetShader(cursor_vs.get(), nullptr, 0);
      device_ctx->PSSetShader(cursor_ps.get(), nullptr, 0);
      device_ctx->OMSetRenderTargets(1, &d3d_img.capture_rt, nullptr);

      if (cursor_alpha.texture.get()) {
        // Perform an alpha blending operation
        device_ctx->OMSetBlendState(blend_alpha.get(), nullptr, 0xFFFFFFFFu);

        device_ctx->PSSetShaderResources(0, 1, &cursor_alpha.input_res);
        device_ctx->RSSetViewports(1, &cursor_alpha.cursor_view);
        device_ctx->Draw(3, 0);
      }

      if (cursor_xor.texture.get()) {
        // Perform an invert blending without touching alpha values
        device_ctx->OMSetBlendState(blend_invert.get(), nullptr, 0x00FFFFFFu);

        device_ctx->PSSetShaderResources(0, 1, &cursor_xor.input_res);
        device_ctx->RSSetViewports(1, &cursor_xor.cursor_view);
        device_ctx->Draw(3, 0);
      }

      device_ctx->OMSetBlendState(blend_disable.get(), nullptr, 0xFFFFFFFFu);

      ID3D11RenderTargetView *emptyRenderTarget = nullptr;
      device_ctx->OMSetRenderTargets(1, &emptyRenderTarget, nullptr);
      device_ctx->RSSetViewports(0, nullptr);
      ID3D11ShaderResourceView *emptyShaderResourceView = nullptr;
      device_ctx->PSSetShaderResources(0, 1, &emptyShaderResourceView);
    };

    auto invalidate_bg = [&]() {
      cursor_bg_valid = false;
      cursor_bg_x = 0;
      cursor_bg_y = 0;
      cursor_bg_w = 0;
      cursor_bg_h = 0;
    };

    auto bg_rect_ok = [&]() -> bool {
      return static_cast<bool>(cursor_bg) && cursor_bg_valid && cursor_bg_w > 0 && cursor_bg_h > 0 &&
             cursor_bg_x >= 0 && cursor_bg_y >= 0 &&
             cursor_bg_w <= width_before_rotation && cursor_bg_h <= height_before_rotation &&
             cursor_bg_x <= width_before_rotation - cursor_bg_w &&
             cursor_bg_y <= height_before_rotation - cursor_bg_h;
    };

    auto make_box = [](int x, int y, int w, int h) {
      D3D11_BOX box {};
      box.left = static_cast<UINT>(x);
      box.top = static_cast<UINT>(y);
      box.front = 0;
      box.right = static_cast<UINT>(x + w);
      box.bottom = static_cast<UINT>(y + h);
      box.back = 1;
      return box;
    };

    auto create_cursor_bg = [&](int w, int h, texture2d_t &out) -> bool {
      D3D11_TEXTURE2D_DESC t {};
      t.Width = static_cast<UINT>(w);
      t.Height = static_cast<UINT>(h);
      t.MipLevels = 1;
      t.ArraySize = 1;
      t.SampleDesc.Count = 1;
      t.Usage = D3D11_USAGE_DEFAULT;
      t.Format = capture_format;
      t.BindFlags = 0;
      status = device->CreateTexture2D(&t, nullptr, &out);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create cursor background texture [0x"sv << util::hex(status).to_string_view() << ']';
        return false;
      }
      return true;
    };

    // 小塊配置失敗、而上一張影像已經畫上游標時，先還原成整張乾淨中介面，再走舊的合成。
    // 不這樣做的話，舊流程會把含游標的影像當成底圖，再畫一次，留下殘影。
    auto promote_composited_to_surface = [&]() -> bool {
      auto p_img = std::get_if<std::shared_ptr<platf::img_t>>(&last_frame_variant);
      if (!p_img || !bg_rect_ok()) {
        return false;
      }
      auto [d3d_img, lock] = get_locked_d3d_img(*p_img);
      if (!d3d_img || !d3d_img->capture_texture) {
        return false;
      }
      texture2d_t surface;
      if (!create_surface(surface)) {
        return false;
      }
      device_ctx->CopyResource(surface.get(), d3d_img->capture_texture.get());
      const auto box = make_box(0, 0, cursor_bg_w, cursor_bg_h);
      device_ctx->CopySubresourceRegion(
        surface.get(),
        0,
        static_cast<UINT>(cursor_bg_x),
        static_cast<UINT>(cursor_bg_y),
        0,
        cursor_bg.get(),
        0,
        &box
      );
      last_frame_variant = std::move(surface);
      invalidate_bg();
      return true;
    };

    // §PERF-R3-B23：有游標要畫時，桌面來源本來就沒有游標。新畫面只整張複製一次到影像池，
    // 畫之前把游標底下那一塊存起來。只有游標動時，用上一張（已含舊游標）加上這塊底圖還原，
    // 再畫新位置。沒有游標時仍沿用「整張影像指標」的舊做法，不另外複製。
    texture2d_t fresh_bg;
    ID3D11Texture2D *save_target = nullptr;
    const bool have_base = static_cast<bool>(src) || !std::holds_alternative<std::monostate>(last_frame_variant);
    if (draw_cursor && have_base) {
      const bool reuse = cursor_bg && cursor_bg_format == capture_format && cursor_bg_alloc_w >= draw_rect.w && cursor_bg_alloc_h >= draw_rect.h;
      if (reuse) {
        save_target = cursor_bg.get();
      } else if (create_cursor_bg(draw_rect.w, draw_rect.h, fresh_bg)) {
        save_target = fresh_bg.get();
      }
    }

    const bool last_is_image = std::holds_alternative<std::shared_ptr<platf::img_t>>(last_frame_variant);
    if (draw_cursor && save_target && have_base) {
      const bool from_composited = !src && cursor_bg_valid && last_is_image;
      if (from_composited && !bg_rect_ok()) {
        BOOST_LOG(error) << "Cursor background rect is out of range";
        return capture_e::error;
      }

      std::shared_ptr<platf::img_t> held;
      ID3D11Texture2D *full_src = nullptr;
      if (src) {
        full_src = src.get();
      } else if (last_is_image) {
        held = *std::get_if<std::shared_ptr<platf::img_t>>(&last_frame_variant);
        full_src = std::static_pointer_cast<img_d3d_t>(held)->capture_texture.get();
      } else if (auto p_surface = std::get_if<texture2d_t>(&last_frame_variant)) {
        full_src = p_surface->get();
      }
      if (!full_src) {
        BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
        return capture_e::error;
      }

      std::shared_ptr<platf::img_t> img;
      if (!pull_free_image_cb(img)) {
        return capture_e::interrupted;
      }
      auto [d3d_img, lock] = get_locked_d3d_img(img);
      if (!d3d_img || !d3d_img->capture_texture) {
        return capture_e::error;
      }

      device_ctx->CopyResource(d3d_img->capture_texture.get(), full_src);
      if (from_composited) {
        const auto box = make_box(0, 0, cursor_bg_w, cursor_bg_h);
        device_ctx->CopySubresourceRegion(
          d3d_img->capture_texture.get(),
          0,
          static_cast<UINT>(cursor_bg_x),
          static_cast<UINT>(cursor_bg_y),
          0,
          cursor_bg.get(),
          0,
          &box
        );
      }
      const auto save_box = make_box(draw_rect.x, draw_rect.y, draw_rect.w, draw_rect.h);
      device_ctx->CopySubresourceRegion(save_target, 0, 0, 0, 0, d3d_img->capture_texture.get(), 0, &save_box);
      blend_cursor(*d3d_img);

      if (auto p_surface = std::get_if<texture2d_t>(&last_frame_variant)) {
        if (*p_surface) {
          old_surface_delayed_destruction.reset(p_surface->release());
          old_surface_timestamp = std::chrono::steady_clock::now();
        }
      }
      if (fresh_bg) {
        D3D11_TEXTURE2D_DESC bg_desc {};
        fresh_bg->GetDesc(&bg_desc);
        cursor_bg = std::move(fresh_bg);
        cursor_bg_format = capture_format;
        cursor_bg_alloc_w = static_cast<int>(bg_desc.Width);
        cursor_bg_alloc_h = static_cast<int>(bg_desc.Height);
      }
      cursor_bg_x = draw_rect.x;
      cursor_bg_y = draw_rect.y;
      cursor_bg_w = draw_rect.w;
      cursor_bg_h = draw_rect.h;
      cursor_bg_valid = true;

      last_frame_variant = img;
      img_out = std::move(img);
      last_frame_action = lfa::nothing;
      out_frame_action = ofa::already_produced;
      copy_kind = cursor_copy_e::small;
    } else if (!draw_cursor && !src && last_is_image && cursor_bg_valid) {
      // 游標關掉、移出畫面或形狀清空：上一張還畫著舊游標，要貼回底圖才不會留下殘影。
      if (!bg_rect_ok()) {
        BOOST_LOG(error) << "Cursor background rect is out of range";
        return capture_e::error;
      }
      auto held = *std::get_if<std::shared_ptr<platf::img_t>>(&last_frame_variant);
      std::shared_ptr<platf::img_t> img;
      if (!pull_free_image_cb(img)) {
        return capture_e::interrupted;
      }
      auto [d3d_img, lock] = get_locked_d3d_img(img);
      if (!d3d_img || !d3d_img->capture_texture) {
        return capture_e::error;
      }
      auto old_d3d = std::static_pointer_cast<img_d3d_t>(held);
      if (!old_d3d->capture_texture) {
        return capture_e::error;
      }
      device_ctx->CopyResource(d3d_img->capture_texture.get(), old_d3d->capture_texture.get());
      const auto box = make_box(0, 0, cursor_bg_w, cursor_bg_h);
      device_ctx->CopySubresourceRegion(
        d3d_img->capture_texture.get(),
        0,
        static_cast<UINT>(cursor_bg_x),
        static_cast<UINT>(cursor_bg_y),
        0,
        cursor_bg.get(),
        0,
        &box
      );
      invalidate_bg();
      last_frame_variant = img;
      img_out = std::move(img);
      last_frame_action = lfa::nothing;
      out_frame_action = ofa::already_produced;
      copy_kind = cursor_copy_e::small;
    } else if (draw_cursor && !save_target && !src && last_is_image && cursor_bg_valid) {
      if (!promote_composited_to_surface()) {
        BOOST_LOG(error) << "Failed to restore cursor background onto the full frame";
        return capture_e::error;
      }
      last_frame_action = lfa::nothing;
      out_frame_action = ofa::copy_last_surface_and_blend_cursor;
    }

    if (copy_kind == cursor_copy_e::none && out_frame_action != ofa::already_produced) {
      if (last_frame_action == lfa::copy_src_to_surface || last_frame_action == lfa::replace_img_with_surface || last_frame_action == lfa::replace_surface_with_img || out_frame_action == ofa::copy_last_surface_and_blend_cursor) {
        copy_kind = cursor_copy_e::full;
      }
    }

    switch (last_frame_action) {
      case lfa::nothing:
        {
          break;
        }

      case lfa::replace_surface_with_img:
        {
          auto p_surface = std::get_if<texture2d_t>(&last_frame_variant);
          if (!p_surface) {
            BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
            return capture_e::error;
          }

          std::shared_ptr<platf::img_t> img;
          if (!pull_free_image_cb(img)) {
            return capture_e::interrupted;
          }

          auto [d3d_img, lock] = get_locked_d3d_img(img);
          if (!d3d_img) {
            return capture_e::error;
          }

          device_ctx->CopyResource(d3d_img->capture_texture.get(), p_surface->get());
          // §PERF-R3-B23：中介面是沒畫游標的底圖，換成影像後小塊記錄作廢。
          invalidate_bg();

          // We delay the destruction of intermediate surface in case the mouse cursor reappears shortly.
          old_surface_delayed_destruction.reset(p_surface->release());
          old_surface_timestamp = std::chrono::steady_clock::now();

          last_frame_variant = img;
          break;
        }

      case lfa::replace_img_with_surface:
        {
          auto p_img = std::get_if<std::shared_ptr<platf::img_t>>(&last_frame_variant);
          if (!p_img) {
            BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
            return capture_e::error;
          }
          auto [d3d_img, lock] = get_locked_d3d_img(*p_img);
          if (!d3d_img) {
            return capture_e::error;
          }

          p_img = nullptr;
          last_frame_variant = texture2d_t {};
          auto &surface = std::get<texture2d_t>(last_frame_variant);
          if (!create_surface(surface)) {
            return capture_e::error;
          }

          device_ctx->CopyResource(surface.get(), d3d_img->capture_texture.get());
          // §PERF-R3-B23：中介面裝的是沒畫游標的底圖。
          invalidate_bg();
          break;
        }

      case lfa::copy_src_to_img:
        {
          last_frame_variant = {};
          // §PERF-R3-B23：這張是桌面原樣，沒有游標。上一張若畫過游標，小塊不能再拿來還原。
          invalidate_bg();

          std::shared_ptr<platf::img_t> img;
          if (!pull_free_image_cb(img)) {
            return capture_e::interrupted;
          }

          auto [d3d_img, lock] = get_locked_d3d_img(img);
          if (!d3d_img) {
            return capture_e::error;
          }

          device_ctx->CopyResource(d3d_img->capture_texture.get(), src.get());
          last_frame_variant = img;
          break;
        }

      case lfa::copy_src_to_surface:
        {
          auto p_surface = std::get_if<texture2d_t>(&last_frame_variant);
          if (!p_surface) {
            last_frame_variant = texture2d_t {};
            p_surface = std::get_if<texture2d_t>(&last_frame_variant);
            if (!create_surface(*p_surface)) {
              return capture_e::error;
            }
          }
          device_ctx->CopyResource(p_surface->get(), src.get());
          // §PERF-R3-B23：中介面是這張新桌面，沒有游標。
          invalidate_bg();
          break;
        }
    }

    switch (out_frame_action) {
      case ofa::forward_last_img:
        {
          auto p_img = std::get_if<std::shared_ptr<platf::img_t>>(&last_frame_variant);
          if (!p_img) {
            BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
            return capture_e::error;
          }
          img_out = *p_img;
          break;
        }

      case ofa::copy_last_surface_and_blend_cursor:
        {
          auto p_surface = std::get_if<texture2d_t>(&last_frame_variant);
          if (!p_surface) {
            BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
            return capture_e::error;
          }
          if (!blend_mouse_cursor_flag) {
            BOOST_LOG(error) << "Logical error at " << __FILE__ << ":" << __LINE__;
            return capture_e::error;
          }

          if (!pull_free_image_cb(img_out)) {
            return capture_e::interrupted;
          }

          auto [d3d_img, lock] = get_locked_d3d_img(img_out);
          if (!d3d_img) {
            return capture_e::error;
          }

          device_ctx->CopyResource(d3d_img->capture_texture.get(), p_surface->get());
          blend_cursor(*d3d_img);
          break;
        }

      case ofa::already_produced:
        {
          break;
        }

      case ofa::dummy_fallback:
        {
          if (!pull_free_image_cb(img_out)) {
            return capture_e::interrupted;
          }

          // Clear the image if it has been used as a dummy.
          // It can have the mouse cursor blended onto it.
          auto old_d3d_img = (img_d3d_t *) img_out.get();
          bool reclear_dummy = !old_d3d_img->blank && old_d3d_img->capture_texture;

          auto [d3d_img, lock] = get_locked_d3d_img(img_out, true);
          if (!d3d_img) {
            return capture_e::error;
          }

          if (reclear_dummy) {
            const float rgb_black[] = {0.0f, 0.0f, 0.0f, 0.0f};
            device_ctx->ClearRenderTargetView(d3d_img->capture_rt.get(), rgb_black);
          }

          if (blend_mouse_cursor_flag) {
            blend_cursor(*d3d_img);
          }

          break;
        }
    }

    // Perform delayed destruction of the unused surface if the time is due.
    if (old_surface_delayed_destruction && old_surface_timestamp + 10s < std::chrono::steady_clock::now()) {
      old_surface_delayed_destruction.reset();
    }

    if (img_out) {
      img_out->frame_timestamp = frame_timestamp;

      // §PERF-R3-B23：每一段成功擷取（第一段 600 張、之後 1800 張）印走小塊／整張中介面的次數，印完歸零。
      // §LOG-TRIM：兩個都是 0 的段落不印；擷取每重建一次就印一行「frames=1」的情形也沒有了。
      if (copy_kind == cursor_copy_e::small) {
        ++cursor_copy_small;
      } else if (copy_kind == cursor_copy_e::full) {
        ++cursor_copy_full;
      }
      ++cursor_copy_frames;
      if (cursor_copy_frames >= (cursor_copy_logged ? 1800 : 600)) {
        if (cursor_copy_small > 0 || cursor_copy_full > 0) {
          BOOST_LOG(info) << "[VIPLE-CURSOR-COPY] frames="sv << cursor_copy_frames << " small="sv << cursor_copy_small << " full="sv << cursor_copy_full;
        }
        cursor_copy_frames = 0;
        cursor_copy_small = 0;
        cursor_copy_full = 0;
        cursor_copy_logged = true;
      }
    }

    // §CLIENT-CURSOR：這一格真的送出去了才記（不畫時記成乾淨畫面已送過，畫時清掉）。
    client_cursor_prev_visible = cursor_visible;
    client_cursor_have_prev = true;
    client_cursor_clean_shown = !cursor_visible;

    return capture_e::ok;
  }

  capture_e display_ddup_vram_t::release_snapshot() {
    return dup.release_frame();
  }

  int display_ddup_vram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_base_t::init(config, display_name) || dup.init(this, config)) {
      return -1;
    }

    D3D11_SAMPLER_DESC sampler_desc {};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler_desc.MinLOD = 0;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;

    auto status = device->CreateSamplerState(&sampler_desc, &sampler_linear);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create point sampler state [0x"sv << util::hex(status).to_string_view() << ']';
      return -1;
    }

    status = device->CreateVertexShader(cursor_vs_hlsl->GetBufferPointer(), cursor_vs_hlsl->GetBufferSize(), nullptr, &cursor_vs);
    if (status) {
      BOOST_LOG(error) << "Failed to create scene vertex shader [0x"sv << util::hex(status).to_string_view() << ']';
      return -1;
    }

    {
      int32_t rotation_modifier = display_rotation == DXGI_MODE_ROTATION_UNSPECIFIED ? 0 : display_rotation - 1;
      int32_t rotation_data[16 / sizeof(int32_t)] {rotation_modifier};  // aligned to 16-byte
      auto rotation = make_buffer(device.get(), rotation_data);
      if (!rotation) {
        BOOST_LOG(error) << "Failed to create display rotation vertex constant buffer";
        return -1;
      }
      device_ctx->VSSetConstantBuffers(2, 1, &rotation);
    }

    if (config.dynamicRange && is_hdr()) {
      // This shader will normalize scRGB white levels to a user-defined white level
      status = device->CreatePixelShader(cursor_ps_normalize_white_hlsl->GetBufferPointer(), cursor_ps_normalize_white_hlsl->GetBufferSize(), nullptr, &cursor_ps);
      if (status) {
        BOOST_LOG(error) << "Failed to create cursor blending (normalized white) pixel shader [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Use a 300 nit target for the mouse cursor. We should really get
      // the user's SDR white level in nits, but there is no API that
      // provides that information to Win32 apps.
      float white_multiplier_data[16 / sizeof(float)] {300.0f / 80.f};  // aligned to 16-byte
      auto white_multiplier = make_buffer(device.get(), white_multiplier_data);
      if (!white_multiplier) {
        BOOST_LOG(warning) << "Failed to create cursor blending (normalized white) white multiplier constant buffer";
        return -1;
      }

      device_ctx->PSSetConstantBuffers(1, 1, &white_multiplier);
    } else {
      status = device->CreatePixelShader(cursor_ps_hlsl->GetBufferPointer(), cursor_ps_hlsl->GetBufferSize(), nullptr, &cursor_ps);
      if (status) {
        BOOST_LOG(error) << "Failed to create cursor blending pixel shader [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }
    }

    blend_alpha = make_blend(device.get(), true, false);
    blend_invert = make_blend(device.get(), true, true);
    blend_disable = make_blend(device.get(), false, false);

    if (!blend_disable || !blend_alpha || !blend_invert) {
      return -1;
    }

    device_ctx->OMSetBlendState(blend_disable.get(), nullptr, 0xFFFFFFFFu);
    device_ctx->PSSetSamplers(0, 1, &sampler_linear);
    device_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    return 0;
  }

  /**
   * Get the next frame from the Windows.Graphics.Capture API and copy it into a new snapshot texture.
   * @param pull_free_image_cb call this to get a new free image from the video subsystem.
   * @param img_out the captured frame is returned here
   * @param timeout how long to wait for the next frame
   * @param cursor_visible
   */
  capture_e display_wgc_vram_t::snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor_visible) {
    texture2d_t src;
    uint64_t frame_qpc;
    // §CLIENT-CURSOR：游標擷取切換失敗這一格就不拍（下一格再試），不要先拿還畫著游標的舊設定送一張、
    // 又以為已經送過乾淨畫面（同 WGC RAM 路徑）。
    if (dup.set_cursor_visible(cursor_visible) != 0) {
      return capture_e::timeout;
    }
    auto capture_status = dup.next_frame(timeout, &src, frame_qpc);
    if (capture_status != capture_e::ok) {
      return capture_status;
    }

    // M1b S1-01：frame_qpc 已由 next_frame() 換成 QPC tick；改走共用換算（修正後的公式＋防呆＋K9 錨點取樣）
    auto frame_timestamp = frame_timestamp_from_qpc((int64_t) frame_qpc);
    if (!src) {
      return capture_e::error;
    }

    D3D11_TEXTURE2D_DESC desc;
    src->GetDesc(&desc);

    // It's possible for our display enumeration to race with mode changes and result in
    // mismatched image pool and desktop texture sizes. If this happens, just reinit again.
    if (desc.Width != width_before_rotation || desc.Height != height_before_rotation) {
      BOOST_LOG(info) << "Capture size changed ["sv << width << 'x' << height << " -> "sv << desc.Width << 'x' << desc.Height << ']';
      return capture_e::reinit;
    }

    // It's also possible for the capture format to change on the fly. If that happens,
    // reinitialize capture to try format detection again and create new images.
    if (capture_format != desc.Format) {
      BOOST_LOG(info) << "Capture format changed ["sv << dxgi_format_to_string(capture_format) << " -> "sv << dxgi_format_to_string(desc.Format) << ']';
      return capture_e::reinit;
    }

    std::shared_ptr<platf::img_t> img;
    if (!pull_free_image_cb(img)) {
      return capture_e::interrupted;
    }

    auto d3d_img = std::static_pointer_cast<img_d3d_t>(img);
    d3d_img->blank = false;  // image is always ready for capture
    if (complete_img(d3d_img.get(), false) == 0) {
      // Copy the captured frame and signal fence when done
      device_ctx->CopyResource(d3d_img->capture_texture.get(), src.get());
      if (device_ctx4 && d3d_img->capture_fence) {
        auto val = d3d_img->fence_value.fetch_add(1) + 1;
        device_ctx4->Signal(d3d_img->capture_fence.get(), val);
      }
    } else {
      return capture_e::error;
    }
    img_out = img;
    if (img_out) {
      img_out->frame_timestamp = frame_timestamp;
    }

    dup.note_cursor_frame(cursor_visible);  // §CLIENT-CURSOR：切換已兌現（這一格拍到的就是新設定的畫面）
    return capture_e::ok;
  }

  capture_e display_wgc_vram_t::release_snapshot() {
    return dup.release_frame();
  }

  int display_wgc_vram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_base_t::init(config, display_name) || dup.init(this, config)) {
      return -1;
    }

    return 0;
  }

  std::shared_ptr<platf::img_t> display_vram_t::alloc_img() {
    auto img = std::make_shared<img_d3d_t>();

    // Initialize format-independent fields
    img->width = width_before_rotation;
    img->height = height_before_rotation;
    img->id = next_image_id++;
    img->blank = true;

    return img;
  }

  // This cannot use ID3D11DeviceContext because it can be called concurrently by the encoding thread
  int display_vram_t::complete_img(platf::img_t *img_base, bool dummy) {
    auto img = (img_d3d_t *) img_base;

    // If this already has a capture texture and it's not switching dummy state, nothing to do
    if (img->capture_texture && img->dummy == dummy) {
      return 0;
    }

    // If this is not a dummy image, we must know the format by now
    if (!dummy && capture_format == DXGI_FORMAT_UNKNOWN) {
      BOOST_LOG(error) << "display_vram_t::complete_img() called with unknown capture format!";
      return -1;
    }

    // Reset the image (in case this was previously a dummy)
    img->capture_texture.reset();
    img->capture_rt.reset();
    img->capture_fence.reset();
    if (img->fence_shared_handle) {
      CloseHandle(img->fence_shared_handle);
      img->fence_shared_handle = nullptr;
    }
    img->fence_value.store(0);
    img->incarnation.fetch_add(1, std::memory_order_acq_rel);  // §ENC-FENCE-ABA
    img->data = nullptr;
    if (img->encoder_texture_handle) {
      CloseHandle(img->encoder_texture_handle);
      img->encoder_texture_handle = nullptr;
    }

    // Initialize format-dependent fields
    img->pixel_pitch = get_pixel_pitch();
    img->row_pitch = img->pixel_pitch * img->width;
    img->format = (capture_format == DXGI_FORMAT_UNKNOWN) ? DXGI_FORMAT_B8G8R8A8_UNORM : capture_format;

    // §REVIEW-1215 R012：任何資源建立失敗都要清掉已留下的部分，且全部成功才設定 dummy，
    // 否則下一次呼叫會被入口快速路徑誤判為已完成。
    auto fail = [&]() {
      img->capture_texture.reset();
      img->capture_rt.reset();
      img->capture_fence.reset();
      if (img->fence_shared_handle) {
        CloseHandle(img->fence_shared_handle);
        img->fence_shared_handle = nullptr;
      }
      if (img->encoder_texture_handle) {
        CloseHandle(img->encoder_texture_handle);
        img->encoder_texture_handle = nullptr;
      }
      img->data = nullptr;
      return -1;
    };

    D3D11_TEXTURE2D_DESC t {};
    t.Width = img->width;
    t.Height = img->height;
    t.MipLevels = 1;
    t.ArraySize = 1;
    t.SampleDesc.Count = 1;
    t.Usage = D3D11_USAGE_DEFAULT;
    t.Format = img->format;
    t.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    t.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    auto status = device->CreateTexture2D(&t, nullptr, &img->capture_texture);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create img buf texture [0x"sv << util::hex(status).to_string_view() << ']';
      return fail();
    }

    status = device->CreateRenderTargetView(img->capture_texture.get(), nullptr, &img->capture_rt);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create render target view [0x"sv << util::hex(status).to_string_view() << ']';
      return fail();
    }

    // Create D3D11 fence for GPU-GPU synchronization (replaces keyed mutex)
    {
      device5_t device5;
      status = device->QueryInterface(__uuidof(ID3D11Device5), (void **) &device5);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to query ID3D11Device5 for fence creation [0x"sv << util::hex(status).to_string_view() << ']';
        return fail();
      }

      status = device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **) &img->capture_fence);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create D3D11 fence [0x"sv << util::hex(status).to_string_view() << ']';
        return fail();
      }

      // Create shared handle for the fence so the encoder device can open it
      status = img->capture_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &img->fence_shared_handle);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Failed to create shared fence handle [0x"sv << util::hex(status).to_string_view() << ']';
        return fail();
      }
    }

    resource1_t resource;
    status = img->capture_texture->QueryInterface(__uuidof(IDXGIResource1), (void **) &resource);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to query IDXGIResource1 [0x"sv << util::hex(status).to_string_view() << ']';
      return fail();
    }

    // Create a handle for the encoder device to use to open this texture
    status = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &img->encoder_texture_handle);
    if (FAILED(status)) {
      BOOST_LOG(error) << "Failed to create shared texture handle [0x"sv << util::hex(status).to_string_view() << ']';
      return fail();
    }

    img->dummy = dummy;
    img->data = (std::uint8_t *) img->capture_texture.get();

    return 0;
  }

  // This cannot use ID3D11DeviceContext because it can be called concurrently by the encoding thread
  /**
   * @memberof platf::dxgi::display_vram_t
   */
  int display_vram_t::dummy_img(platf::img_t *img_base) {
    return complete_img(img_base, true);
  }

  std::vector<DXGI_FORMAT> display_vram_t::get_supported_capture_formats() {
    return {
      // scRGB FP16 is the ideal format for Wide Color Gamut and Advanced Color
      // displays (both SDR and HDR). This format uses linear gamma, so we will
      // use a linear->PQ shader for HDR and a linear->sRGB shader for SDR.
      DXGI_FORMAT_R16G16B16A16_FLOAT,

      // DXGI_FORMAT_R10G10B10A2_UNORM seems like it might give us frames already
      // converted to SMPTE 2084 PQ, however it seems to actually just clamp the
      // scRGB FP16 values that DWM is using when the desktop format is scRGB FP16.
      //
      // If there is a case where the desktop format is really SMPTE 2084 PQ, it
      // might make sense to support capturing it without conversion to scRGB,
      // but we avoid it for now.

      // We include the 8-bit modes too for when the display is in SDR mode,
      // while the client stream is HDR-capable. These UNORM formats can
      // use our normal pixel shaders that expect sRGB input.
      DXGI_FORMAT_B8G8R8A8_UNORM,
      DXGI_FORMAT_B8G8R8X8_UNORM,
      DXGI_FORMAT_R8G8B8A8_UNORM,
    };
  }

  /**
   * @brief Check that a given codec is supported by the display device.
   * @param name The FFmpeg codec name (or similar for non-FFmpeg codecs).
   * @param config The codec configuration.
   * @return `true` if supported, `false` otherwise.
   */
  bool display_vram_t::is_codec_supported(std::string_view name, const ::video::config_t &config) {
    if (!adapter) {
      return false;
    }

    DXGI_ADAPTER_DESC adapter_desc;
    adapter->GetDesc(&adapter_desc);

    if (adapter_desc.VendorId == 0x1002) {  // AMD
      // If it's not an AMF encoder, it's not compatible with an AMD GPU
      if (!boost::algorithm::ends_with(name, "_amf")) {
        return false;
      }

      // Perform AMF version checks if we're using an AMD GPU. This check is placed in display_vram_t
      // to avoid hitting the display_ram_t path which uses software encoding and doesn't touch AMF.
      HMODULE amfrt = LoadLibraryW(AMF_DLL_NAME);
      if (amfrt) {
        auto unload_amfrt = util::fail_guard([amfrt]() {
          FreeLibrary(amfrt);
        });

        auto fnAMFQueryVersion = (AMFQueryVersion_Fn) GetProcAddress(amfrt, AMF_QUERY_VERSION_FUNCTION_NAME);
        if (fnAMFQueryVersion) {
          amf_uint64 version;
          auto result = fnAMFQueryVersion(&version);
          if (result == AMF_OK) {
            if (config.videoFormat == 2 && version < AMF_MAKE_FULL_VERSION(1, 4, 30, 0)) {
              // AMF 1.4.30 adds ultra low latency mode for AV1. Don't use AV1 on earlier versions.
              // This corresponds to driver version 23.5.2 (23.10.01.45) or newer.
              BOOST_LOG(warning) << "AV1 encoding is disabled on AMF version "sv
                                 << AMF_GET_MAJOR_VERSION(version) << '.'
                                 << AMF_GET_MINOR_VERSION(version) << '.'
                                 << AMF_GET_SUBMINOR_VERSION(version) << '.'
                                 << AMF_GET_BUILD_VERSION(version);
              BOOST_LOG(warning) << "If your AMD GPU supports AV1 encoding, update your graphics drivers!"sv;
              return false;
            } else if (config.dynamicRange && version < AMF_MAKE_FULL_VERSION(1, 4, 23, 0)) {
              // Older versions of the AMD AMF runtime can crash when fed P010 surfaces.
              // Fail if AMF version is below 1.4.23 where HEVC Main10 encoding was introduced.
              // AMF 1.4.23 corresponds to driver version 21.12.1 (21.40.11.03) or newer.
              BOOST_LOG(warning) << "HDR encoding is disabled on AMF version "sv
                                 << AMF_GET_MAJOR_VERSION(version) << '.'
                                 << AMF_GET_MINOR_VERSION(version) << '.'
                                 << AMF_GET_SUBMINOR_VERSION(version) << '.'
                                 << AMF_GET_BUILD_VERSION(version);
              BOOST_LOG(warning) << "If your AMD GPU supports HEVC Main10 encoding, update your graphics drivers!"sv;
              return false;
            }
          } else {
            BOOST_LOG(warning) << "AMFQueryVersion() failed: "sv << result;
          }
        } else {
          BOOST_LOG(warning) << "AMF DLL missing export: "sv << AMF_QUERY_VERSION_FUNCTION_NAME;
        }
      } else {
        BOOST_LOG(warning) << "Detected AMD GPU but AMF failed to load"sv;
      }
    } else if (adapter_desc.VendorId == 0x8086) {  // Intel
      // If it's not a QSV encoder, it's not compatible with an Intel GPU
      if (!boost::algorithm::ends_with(name, "_qsv")) {
        return false;
      }
      if (config.chromaSamplingType == 1) {
        if (config.videoFormat == 0 || config.videoFormat == 2) {
          // QSV doesn't support 4:4:4 in H.264 or AV1
          return false;
        }
        // TODO: Blacklist HEVC 4:4:4 based on adapter model
      }
    } else if (adapter_desc.VendorId == 0x10de) {  // Nvidia
      // If it's not an NVENC encoder, it's not compatible with an Nvidia GPU
      if (!boost::algorithm::ends_with(name, "_nvenc")) {
        return false;
      }
    } else if (adapter_desc.VendorId == 0x4D4F4351 ||  // Qualcomm (QCOM as MOQC reversed)
               adapter_desc.VendorId == 0x5143) {  // Qualcomm alternate ID
      // If it's not a MediaFoundation encoder, it's not compatible with a Qualcomm GPU
      if (!boost::algorithm::ends_with(name, "_mf")) {
        return false;
      }
    } else {
      BOOST_LOG(warning) << "Unknown GPU vendor ID: " << util::hex(adapter_desc.VendorId).to_string_view();
    }

    return true;
  }

  std::unique_ptr<avcodec_encode_device_t> display_vram_t::make_avcodec_encode_device(pix_fmt_e pix_fmt) {
    auto device = std::make_unique<d3d_avcodec_encode_device_t>();
    if (device->init(shared_from_this(), adapter.get(), pix_fmt) != 0) {
      return nullptr;
    }
    return device;
  }

  std::unique_ptr<nvenc_encode_device_t> display_vram_t::make_nvenc_encode_device(pix_fmt_e pix_fmt) {
    auto device = std::make_unique<d3d_nvenc_encode_device_t>();
    if (!device->init_device(shared_from_this(), adapter.get(), pix_fmt)) {
      return nullptr;
    }
    return device;
  }

  int init() {
    BOOST_LOG(info) << "Compiling shaders..."sv;

#define compile_vertex_shader_helper(x) \
  if (!(x##_hlsl = compile_vertex_shader(SUNSHINE_SHADERS_DIR "/" #x ".hlsl"))) \
    return -1;
#define compile_pixel_shader_helper(x) \
  if (!(x##_hlsl = compile_pixel_shader(SUNSHINE_SHADERS_DIR "/" #x ".hlsl"))) \
    return -1;

    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps);
    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_linear);
    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0_ps_perceptual_quantizer);
    compile_vertex_shader_helper(convert_yuv420_packed_uv_type0_vs);
    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps);
    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_linear);
    compile_pixel_shader_helper(convert_yuv420_packed_uv_type0s_ps_perceptual_quantizer);
    compile_vertex_shader_helper(convert_yuv420_packed_uv_type0s_vs);
    compile_pixel_shader_helper(convert_yuv420_planar_y_ps);
    compile_pixel_shader_helper(convert_yuv420_planar_y_ps_linear);
    compile_pixel_shader_helper(convert_yuv420_planar_y_ps_perceptual_quantizer);
    compile_vertex_shader_helper(convert_yuv420_planar_y_vs);
    compile_pixel_shader_helper(convert_yuv444_packed_ayuv_ps);
    compile_pixel_shader_helper(convert_yuv444_packed_ayuv_ps_linear);
    compile_vertex_shader_helper(convert_yuv444_packed_vs);
    compile_pixel_shader_helper(convert_yuv444_planar_ps);
    compile_pixel_shader_helper(convert_yuv444_planar_ps_linear);
    compile_pixel_shader_helper(convert_yuv444_planar_ps_perceptual_quantizer);
    compile_pixel_shader_helper(convert_yuv444_packed_y410_ps);
    compile_pixel_shader_helper(convert_yuv444_packed_y410_ps_linear);
    compile_pixel_shader_helper(convert_yuv444_packed_y410_ps_perceptual_quantizer);
    compile_vertex_shader_helper(convert_yuv444_planar_vs);
    compile_pixel_shader_helper(cursor_ps);
    compile_pixel_shader_helper(cursor_ps_normalize_white);
    compile_vertex_shader_helper(cursor_vs);

    BOOST_LOG(info) << "Compiled shaders"sv;
    prewarm_cs_sets();  // 協力補幀用的要 2～5 秒，在背景編

#undef compile_vertex_shader_helper
#undef compile_pixel_shader_helper

    return 0;
  }
}  // namespace platf::dxgi
