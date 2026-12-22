/**
 * @file src/nvenc/nvenc_cuda_flat_policy.h
 * @brief Linux 平面串流要不要走原生 CUDA NVENC 的純函式選路規則。
 *
 * 逐項比對場次需求與這條路提供的能力，不寫死編碼器或格式名單。回傳第一個缺少的項目當 reason，
 * 呼叫端據此退回 FFmpeg 並印 [VIPLE-FLAT-NVENC]。只依賴標準函式庫（單元測試 test_nvenc_cuda_flat_policy.cpp）。
 */
#pragma once

// standard includes
#include <array>
#include <string>

namespace nvenc::cuda_flat {

  /// 這一場的要求（全部是 FFmpeg 路徑目前也提供的行為）
  struct request_t {
    int video_format = 0;  ///< 0＝H.264、1＝HEVC、2＝AV1
    int bit_depth = 8;  ///< 8／10
    bool hdr = false;  ///< HDR metadata（mastering display／content light）；§FLAT-NVENC 原生在 IDR 寫入 SEI／OBU
    bool yuv444 = false;
    bool slices = true;
    bool vbv = true;
    bool force_idr = true;
    bool abr = true;  ///< 中途改碼率
    bool fps_change = true;  ///< 中途改幀率（§FRUC-SRV-FPS）
    bool user_tune = true;  ///< 使用者的 NVENC 設定
    bool sei_obu = true;  ///< SEI／OBU 附加平面向量
    bool probe = true;  ///< 編碼器探測會真的開這一條路
    bool resolution_change = true;
    bool require_rfi = false;  ///< 場次要求參考幀失效（沒要求時不因 RFI 缺少而退回）
  };

  /// 原生路徑（及底層 NVENC）逐項能力
  struct caps_t {
    std::array<bool, 3> codec {false, false, false};
    bool bit8 = false;
    bool bit10 = false;
    bool hdr_metadata = false;
    bool yuv444 = false;
    bool slices = false;
    bool vbv = false;
    bool force_idr = false;
    bool abr = false;
    bool fps_change = false;
    bool user_tune = false;
    bool sei_obu = false;
    bool probe = false;
    bool resolution_change = false;
    bool rfi = false;
    bool conversion = false;  ///< 擷取畫面 → CUDA NV12/P010 的轉換
  };

  struct decision_t {
    bool native = false;
    std::string reason;  ///< native 時為 "ok"；退回時是第一個缺少的項目
  };

  inline decision_t choose(const request_t &req, const caps_t &caps) {
    const auto fail = [](const char *reason) {
      return decision_t {false, reason};
    };
    if (req.video_format < 0 || req.video_format >= static_cast<int>(caps.codec.size()) || !caps.codec[static_cast<size_t>(req.video_format)]) {
      return fail("codec");
    }
    if (req.bit_depth == 8) {
      if (!caps.bit8) {
        return fail("8bit");
      }
    } else if (req.bit_depth == 10) {
      if (!caps.bit10) {
        return fail("10bit");
      }
    } else {
      return fail("bit-depth");
    }
    if (req.hdr && !caps.hdr_metadata) {
      return fail("hdr-metadata");
    }
    if (req.yuv444 && !caps.yuv444) {
      return fail("yuv444");
    }
    if (!caps.conversion) {
      return fail("conversion");
    }
    if (req.force_idr && !caps.force_idr) {
      return fail("forced-idr");
    }
    if (req.abr && !caps.abr) {
      return fail("bitrate-reconfigure");
    }
    if (req.fps_change && !caps.fps_change) {
      return fail("framerate-reconfigure");
    }
    if (req.slices && !caps.slices) {
      return fail("slices");
    }
    if (req.vbv && !caps.vbv) {
      return fail("vbv");
    }
    if (req.user_tune && !caps.user_tune) {
      return fail("nvenc-settings");
    }
    if (req.sei_obu && !caps.sei_obu) {
      return fail("sei-obu");
    }
    if (req.probe && !caps.probe) {
      return fail("probe");
    }
    if (req.resolution_change && !caps.resolution_change) {
      return fail("resolution-change");
    }
    if (req.require_rfi && !caps.rfi) {
      return fail("rfi");
    }
    return decision_t {true, "ok"};
  }

  /// 這一份原生 CUDA 平面路徑實作的能力（GPU 個別限制在開編碼器時另外驗，失敗一樣退回 FFmpeg）
  inline caps_t implementation_caps() {
    caps_t c;
    c.codec = {true, true, true};
    c.bit8 = true;
    c.bit10 = true;
    c.hdr_metadata = true;  // §FLAT-NVENC：原生在 IDR 寫入 mastering display／content light SEI 或 AV1 metadata OBU
    c.yuv444 = false;  // §FLAT-NVENC：轉換只做兩平面 4:2:0；FFmpeg 退回端也不支援 4:4:4，協商前就不能宣告
    c.slices = true;
    c.vbv = true;
    c.force_idr = true;
    c.abr = true;
    c.fps_change = true;
    c.user_tune = true;
    c.sei_obu = true;
    c.probe = true;
    c.resolution_change = true;
    c.rfi = true;
    c.conversion = true;
    return c;
  }

}  // namespace nvenc::cuda_flat
