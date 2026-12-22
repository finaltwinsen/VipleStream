/**
 * @file src/nvenc/nvenc_hdr_metadata.h
 * @brief §FLAT-NVENC：平面串流原生 NVENC 的 HDR 靜態中繼資料（逐位元組組出 HEVC SEI 137／144、AV1 metadata OBU，並插進 IDR 存取單元）。
 *
 * 只依賴標準函式庫，方便單元測試（tests/unit/test_nvenc_cuda_flat_hdr.cpp）。數值單位與 SS_HDR_METADATA 相同：
 * 色度座標與白點是 1/50000、max_display_luminance 是 nit、min_display_luminance 是 1/10000 nit。
 * HEVC 的 mastering display SEI 依規格放在 IDR 的第一個 VCL NAL 前（前綴 SEI 39）；AV1 的 metadata OBU
 * 放在 frame OBU 前。平面向量沿用 AU 尾端的後綴 SEI（40）／OBU_PADDING，兩邊互不干擾。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace nvenc::hdr_metadata {

  /// §FLAT-NVENC：與 SS_HDR_METADATA 對應的純資料（primaries 為 R、G、B 順序，數值同 SS_HDR_METADATA 的整數單位）。
  struct metadata_t {
    uint16_t display_primaries[3][2] {};
    uint16_t white_point[2] {};
    uint16_t max_display_luminance = 0;  ///< nit
    uint16_t min_display_luminance = 0;  ///< 1/10000 nit
    uint16_t max_cll = 0;  ///< nit
    uint16_t max_fall = 0;  ///< nit
  };

  inline bool has_content_light(const metadata_t &m) {
    return m.max_cll != 0 || m.max_fall != 0;
  }

  /// 螢幕沒回報色域或亮度（全 0）時不寫 mastering display，跟 FFmpeg 路徑一樣；client 會優先採用碼流裡的值，
  /// 寫進一組 0 反而蓋掉控制訊息送的那一份。
  inline bool has_mastering_display(const metadata_t &m) {
    return m.display_primaries[0][0] != 0 && m.max_display_luminance != 0;
  }

  inline void put_be16(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
  }

  inline void put_be32(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
  }

  /// 四捨五入（正數）的定點換算；對齊 FFmpeg av_rescale 在這些欄位的結果。
  inline uint32_t scale_round(uint32_t value, uint32_t mul, uint32_t div) {
    return static_cast<uint32_t>((static_cast<uint64_t>(value) * mul + div / 2u) / div);
  }

  /// §FLAT-NVENC：HEVC mastering_display_colour_volume SEI（payloadType 137）的 24 位元組酬載。
  /// 規格順序為 G、B、R；亮度上限換成 0.0001 nit、下限已是 0.0001 nit 原值。
  inline std::vector<uint8_t> hevc_mastering_display_payload(const metadata_t &m) {
    std::vector<uint8_t> out;
    out.reserve(24);
    constexpr int order[3] = {1, 2, 0};  // G、B、R
    for (int i : order) {
      put_be16(out, m.display_primaries[i][0]);
      put_be16(out, m.display_primaries[i][1]);
    }
    put_be16(out, m.white_point[0]);
    put_be16(out, m.white_point[1]);
    put_be32(out, static_cast<uint32_t>(m.max_display_luminance) * 10000u);
    put_be32(out, m.min_display_luminance);
    return out;
  }

  /// §FLAT-NVENC：HEVC content_light_level_info SEI（payloadType 144）的 4 位元組酬載。
  inline std::vector<uint8_t> hevc_content_light_payload(const metadata_t &m) {
    std::vector<uint8_t> out;
    out.reserve(4);
    put_be16(out, m.max_cll);
    put_be16(out, m.max_fall);
    return out;
  }

  /// §FLAT-NVENC：完整 HEVC 前綴 SEI NAL（含 00 00 01 起始碼、NAL header 0x4E 0x01、防偽 0x03 與 rbsp_trailing_bits）。
  inline std::vector<uint8_t> hevc_prefix_sei_nal(const metadata_t &m) {
    std::vector<uint8_t> rbsp;
    if (has_mastering_display(m)) {
      const auto mdcv = hevc_mastering_display_payload(m);
      rbsp.push_back(137);
      rbsp.push_back(static_cast<uint8_t>(mdcv.size()));
      rbsp.insert(rbsp.end(), mdcv.begin(), mdcv.end());
    }
    if (has_content_light(m)) {
      const auto cll = hevc_content_light_payload(m);
      rbsp.push_back(144);
      rbsp.push_back(static_cast<uint8_t>(cll.size()));
      rbsp.insert(rbsp.end(), cll.begin(), cll.end());
    }
    rbsp.push_back(0x80);  // rbsp_trailing_bits

    std::vector<uint8_t> nal {0, 0, 1, 0x4E, 0x01};  // 前綴 SEI（39）、layer 0、temporal_id_plus1=1
    nal.reserve(nal.size() + rbsp.size() + rbsp.size() / 32 + 4);
    int zeros = 0;
    for (uint8_t b : rbsp) {
      if (zeros >= 2 && b <= 3) {
        nal.push_back(3);
        zeros = 0;
      }
      nal.push_back(b);
      zeros = (b == 0) ? zeros + 1 : 0;
    }
    return nal;
  }

  /// §FLAT-NVENC：AV1 HDR_MDCV metadata 的 24 位元組酬載（R、G、B 順序，座標 1/65536、亮度上限 ×256、下限 ×16384/10000）。
  inline std::vector<uint8_t> av1_hdr_mdcv_payload(const metadata_t &m) {
    std::vector<uint8_t> out;
    out.reserve(24);
    auto chroma = [](uint16_t value) {
      return std::min<uint32_t>(scale_round(value, 65536u, 50000u), 65535u);
    };
    for (int i = 0; i < 3; ++i) {
      put_be16(out, chroma(m.display_primaries[i][0]));
      put_be16(out, chroma(m.display_primaries[i][1]));
    }
    put_be16(out, chroma(m.white_point[0]));
    put_be16(out, chroma(m.white_point[1]));
    put_be32(out, static_cast<uint32_t>(m.max_display_luminance) * 256u);
    put_be32(out, scale_round(m.min_display_luminance, 16384u, 10000u));
    return out;
  }

  /// §FLAT-NVENC：AV1 HDR_CLL metadata 的 4 位元組酬載。
  inline std::vector<uint8_t> av1_hdr_cll_payload(const metadata_t &m) {
    std::vector<uint8_t> out;
    out.reserve(4);
    put_be16(out, m.max_cll);
    put_be16(out, m.max_fall);
    return out;
  }

  inline void write_leb128(std::vector<uint8_t> &out, uint32_t value) {
    do {
      uint8_t b = static_cast<uint8_t>(value & 0x7Fu);
      value >>= 7;
      if (value != 0) {
        b |= 0x80u;
      }
      out.push_back(b);
    } while (value != 0);
  }

  inline bool read_leb128(const std::vector<uint8_t> &data, size_t &pos, uint32_t &value) {
    value = 0;
    for (int i = 0; i < 5; ++i) {
      if (pos >= data.size()) {
        return false;
      }
      const uint8_t b = data[pos++];
      if (i == 4 && (b & 0xF0u) != 0) {
        return false;
      }
      value |= static_cast<uint32_t>(b & 0x7Fu) << (i * 7);
      if ((b & 0x80u) == 0) {
        return true;
      }
    }
    return false;
  }

  inline void append_av1_metadata_obu(std::vector<uint8_t> &out, std::vector<uint8_t> payload) {
    // OBU header：forbidden=0、type=5（OBU_METADATA）、extension=0、has_size=1、reserved=0 → 0x2A
    out.push_back(0x2A);
    write_leb128(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
  }

  /// §FLAT-NVENC：AV1 的 HDR metadata OBU 序列（MDCV、需要時再加 CLL；每個 OBU 已含 trailing bits 0x80）。
  inline std::vector<uint8_t> av1_metadata_obus(const metadata_t &m) {
    std::vector<uint8_t> out;
    if (has_mastering_display(m)) {
      std::vector<uint8_t> payload;
      payload.push_back(2);  // METADATA_TYPE_HDR_MDCV
      const auto mdcv = av1_hdr_mdcv_payload(m);
      payload.insert(payload.end(), mdcv.begin(), mdcv.end());
      payload.push_back(0x80);  // OBU trailing bits
      append_av1_metadata_obu(out, std::move(payload));
    }
    if (has_content_light(m)) {
      std::vector<uint8_t> payload;
      payload.push_back(1);  // METADATA_TYPE_HDR_CLL
      const auto cll = av1_hdr_cll_payload(m);
      payload.insert(payload.end(), cll.begin(), cll.end());
      payload.push_back(0x80);
      append_av1_metadata_obu(out, std::move(payload));
    }
    return out;
  }

  /// §FLAT-NVENC：HEVC Annex B 存取單元：在第一個 VCL NAL 前插入前綴 SEI；找不到插入點就原樣保留並回 false。
  inline bool inject_hevc_metadata(std::vector<uint8_t> &au, const metadata_t &m) {
    const auto find_start_code = [&](size_t from, size_t &sc_start, size_t &payload) -> bool {
      for (size_t i = from; i + 3 <= au.size(); ++i) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
          sc_start = (i > 0 && au[i - 1] == 0) ? i - 1 : i;
          payload = i + 3;
          return true;
        }
      }
      return false;
    };
    size_t sc = 0, payload = 0;
    if (!find_start_code(0, sc, payload)) {
      return false;
    }
    while (payload + 2 <= au.size()) {
      const uint8_t nal_type = (au[payload] >> 1) & 0x3Fu;
      if (nal_type <= 31) {
        const auto sei = hevc_prefix_sei_nal(m);
        au.insert(au.begin() + static_cast<std::ptrdiff_t>(sc), sei.begin(), sei.end());
        return true;
      }
      size_t next_sc = 0, next_payload = 0;
      if (!find_start_code(payload, next_sc, next_payload)) {
        return false;
      }
      sc = next_sc;
      payload = next_payload;
    }
    return false;
  }

  /// §FLAT-NVENC：AV1 低開銷 OBU 存取單元：在第一個 frame／frame header／tile group OBU 前插入 metadata OBU。
  inline bool inject_av1_metadata(std::vector<uint8_t> &au, const metadata_t &m) {
    if (au.empty()) {
      return false;
    }
    size_t pos = 0;
    size_t insert_at = 0;
    bool found = false;
    while (pos < au.size()) {
      const size_t obu_start = pos;
      const uint8_t header = au[pos++];
      if ((header & 0x80u) != 0) {
        return false;
      }
      const uint8_t type = (header >> 3) & 0x0Fu;
      if ((header & 0x04u) != 0) {  // extension
        if (pos >= au.size()) {
          return false;
        }
        ++pos;
      }
      uint32_t size = 0;
      if ((header & 0x02u) != 0) {
        if (!read_leb128(au, pos, size) || size > au.size() - pos) {
          return false;
        }
      } else {
        size = static_cast<uint32_t>(au.size() - pos);
      }
      if (type == 3 || type == 4 || type == 6 || type == 7) {  // frame header／tile group／frame／redundant frame header
        insert_at = obu_start;
        found = true;
        break;
      }
      pos += size;
    }
    if (!found) {
      return false;
    }
    const auto obus = av1_metadata_obus(m);
    au.insert(au.begin() + static_cast<std::ptrdiff_t>(insert_at), obus.begin(), obus.end());
    return true;
  }

  /// §FLAT-NVENC：依 codec（0＝H.264、1＝HEVC、2＝AV1）注入 IDR 的 HDR 靜態中繼資料；H.264 不做。
  inline bool inject_idr_metadata(int video_format, std::vector<uint8_t> &au, const metadata_t &m) {
    if (!has_mastering_display(m) && !has_content_light(m)) {
      return true;  // 沒有東西可寫
    }
    if (video_format == 1) {
      return inject_hevc_metadata(au, m);
    }
    if (video_format == 2) {
      return inject_av1_metadata(au, m);
    }
    return false;
  }

}  // namespace nvenc::hdr_metadata
