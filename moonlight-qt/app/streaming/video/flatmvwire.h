/**
 * @file src/flat_mv_wire.h
 * @brief VipleStream §FLAT-FRUC-SRV：平面（2D）串流 server 協力補幀的向量線上格式（server 編碼、client 解碼共用）。
 *
 * 這個檔案在兩個地方各有一份、內容必須完全相同：
 *   Sunshine/src/flat_mv_wire.h、moonlight-qt/app/streaming/video/flatmvwire.h
 * 只用標準 C++17，不依賴任何平台 API（之後 Linux／Android client 也直接用）。
 *
 * 位置：協商成功（/launch 帶 flatFrucSrv=1、server 回 <VipleStreamFlatFrucSrv>1）之後，server 在每一張 H.264／HEVC
 * 影像幀的尾端多接一個 SEI NAL（user_data_unregistered，HEVC 用 suffix SEI＝40，H.264 用 6）。client 在送進解碼器之前
 * 把它剝掉。舊 client 不會要求、server 就不會接；既有封包格式的意義完全不變。
 *
 * SEI 酬載（去掉防偽起始碼的 0x03 之後）：
 *   16 B UUID（k_uuid）
 *   16 B header_t（little-endian）
 *   位元流：兩個平面（x 再 y）、逐列；每格殘差 r = q − MED(左, 上, 左上)（JPEG-LS 的中位預測，界外當 0），
 *           z = r>0 ? 2r−1 : −2r，再用 0 階 Exp-Golomb（MSB 先）寫出。
 * q 的單位是 step（全解析度像素 × step_q3 / 8），方向＝上一張的位置 − 這一張的位置（跟 VR 的 m_Flow 一樣）。
 * 網格每格 2^cell_log2 像素（以 src_w×src_h 的擷取解析度為準；client 解碼解析度不同時按比例換算）。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace flat_mv_wire {

  constexpr uint8_t k_version = 1;
  constexpr uint8_t k_flag_static = 0x01;  ///< 這一張跟上一張是同一個畫面（server 重送舊幀）：沒有位元流，位移全 0
  constexpr uint8_t k_flag_reset = 0x02;  ///< 這一張沒有可用的上一張（第一張、解析度變了）：不要拿來補幀

  /// SEI user_data_unregistered 的 UUID（隨機產生；固定不改）
  constexpr uint8_t k_uuid[16] = {0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e};

  constexpr uint16_t k_max_grid = 1024;  ///< 單邊格數上限（8K、8 px 一格也只有 960）

#pragma pack(push, 1)
  struct header_t {
    uint8_t version;
    uint8_t flags;
    uint8_t cell_log2;  ///< 3＝8 px、4＝16 px、5＝32 px
    uint8_t step_q3;  ///< 量化步距 × 8（8＝1 px）
    uint16_t grid_w;
    uint16_t grid_h;
    uint16_t src_w;
    uint16_t src_h;
    uint32_t payload_bits;  ///< 位元流長度（bit）
  };
#pragma pack(pop)
  static_assert(sizeof(header_t) == 16, "flat_mv_wire::header_t must be 16 bytes");

  // ---------------------------------------------------------------- 位元讀寫
  struct bit_writer_t {
    std::vector<uint8_t> &out;
    uint32_t acc = 0;
    int n = 0;  ///< acc 裡有幾個位元
    uint32_t bits = 0;

    explicit bit_writer_t(std::vector<uint8_t> &o): out(o) {}

    void put(uint32_t v, int nb) {  // nb ≤ 24
      acc = (acc << nb) | (v & ((1u << nb) - 1u));
      n += nb;
      bits += (uint32_t) nb;
      while (n >= 8) {
        out.push_back((uint8_t) (acc >> (n - 8)));
        n -= 8;
      }
      acc &= (1u << n) - 1u;
    }

    void exp_golomb(uint32_t z) {
      const uint32_t v = z + 1;
      int len = 0;
      while ((v >> len) > 1) {
        ++len;
      }
      // len 個 0，接著 v 的 len+1 個位元（最高位是 1）
      if (len > 0) {
        put(0, len);
      }
      if (len + 1 <= 24) {
        put(v, len + 1);
      } else {
        put(v >> 12, len + 1 - 12);
        put(v & 0xFFFu, 12);
      }
    }

    void flush() {
      if (n > 0) {
        out.push_back((uint8_t) (acc << (8 - n)));
        n = 0;
        acc = 0;
      }
    }
  };

  struct bit_reader_t {
    const uint8_t *p;
    size_t nbytes;
    size_t pos = 0;  ///< 位元位置
    size_t limit;  ///< 位元上限

    bit_reader_t(const uint8_t *data, size_t bytes, size_t bit_limit):
        p(data),
        nbytes(bytes),
        limit(bit_limit < bytes * 8 ? bit_limit : bytes * 8) {}

    bool bit(uint32_t &b) {
      if (pos >= limit) {
        return false;
      }
      b = (p[pos >> 3] >> (7 - (pos & 7))) & 1u;
      ++pos;
      return true;
    }

    bool exp_golomb(uint32_t &z) {
      int len = 0;
      uint32_t b = 0;
      for (;;) {
        if (!bit(b)) {
          return false;
        }
        if (b) {
          break;
        }
        if (++len > 30) {
          return false;
        }
      }
      uint32_t v = 1;
      for (int i = 0; i < len; ++i) {
        if (!bit(b)) {
          return false;
        }
        v = (v << 1) | b;
      }
      z = v - 1;
      return true;
    }
  };

  inline int med_pred(int a, int b, int c) {
    const int mx = a > b ? a : b;
    const int mn = a < b ? a : b;
    if (c >= mx) {
      return mn;
    }
    if (c <= mn) {
      return mx;
    }
    return a + b - c;
  }

  /**
   * @brief 編碼：qx、qy 長度 grid_w*grid_h（列優先），輸出 header＋位元流（不含 UUID、不含 SEI 包裝）。
   */
  inline void encode(const header_t &h_in, const int16_t *qx, const int16_t *qy, std::vector<uint8_t> &out) {
    header_t h = h_in;
    out.clear();
    out.resize(sizeof(header_t));
    if (!(h.flags & k_flag_static) && !(h.flags & k_flag_reset) && qx && qy) {
      bit_writer_t bw(out);
      const int W = h.grid_w;
      const int H = h.grid_h;
      for (int plane = 0; plane < 2; ++plane) {
        const int16_t *q = plane == 0 ? qx : qy;
        for (int y = 0; y < H; ++y) {
          for (int x = 0; x < W; ++x) {
            const int a = x > 0 ? q[y * W + x - 1] : 0;
            const int b = y > 0 ? q[(y - 1) * W + x] : 0;
            const int c = (x > 0 && y > 0) ? q[(y - 1) * W + x - 1] : 0;
            const int r = (int) q[y * W + x] - med_pred(a, b, c);
            const uint32_t z = r > 0 ? (uint32_t) (2 * r - 1) : (uint32_t) (-2 * r);
            bw.exp_golomb(z);
          }
        }
      }
      bw.flush();
      h.payload_bits = bw.bits;
    } else {
      h.payload_bits = 0;
    }
    std::memcpy(out.data(), &h, sizeof(header_t));
  }

  /**
   * @brief 解碼：data 從 header 開始（UUID 之後）。成功時 qx、qy 填好（static／reset 時為空）。
   */
  inline bool decode(const uint8_t *data, size_t len, header_t &h, std::vector<int16_t> &qx, std::vector<int16_t> &qy) {
    if (len < sizeof(header_t)) {
      return false;
    }
    std::memcpy(&h, data, sizeof(header_t));
    if (h.version != k_version || h.grid_w == 0 || h.grid_h == 0 || h.grid_w > k_max_grid || h.grid_h > k_max_grid ||
        h.cell_log2 < 2 || h.cell_log2 > 6 || h.step_q3 == 0) {
      return false;
    }
    qx.clear();
    qy.clear();
    if ((h.flags & k_flag_static) || (h.flags & k_flag_reset)) {
      return true;
    }
    const int W = h.grid_w;
    const int H = h.grid_h;
    qx.assign((size_t) W * H, 0);
    qy.assign((size_t) W * H, 0);
    bit_reader_t br(data + sizeof(header_t), len - sizeof(header_t), h.payload_bits);
    for (int plane = 0; plane < 2; ++plane) {
      std::vector<int16_t> &q = plane == 0 ? qx : qy;
      for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
          uint32_t z = 0;
          if (!br.exp_golomb(z) || z > 131071u) {
            return false;
          }
          const int r = (z & 1u) ? (int) ((z + 1) / 2) : -(int) (z / 2);
          const int a = x > 0 ? q[y * W + x - 1] : 0;
          const int b = y > 0 ? q[(y - 1) * W + x] : 0;
          const int c = (x > 0 && y > 0) ? q[(y - 1) * W + x - 1] : 0;
          int v = r + med_pred(a, b, c);
          if (v < -32768 || v > 32767) {
            return false;
          }
          q[y * W + x] = (int16_t) v;
        }
      }
    }
    return true;
  }

  // ---------------------------------------------------------------- SEI 包裝
  /// codec：0＝H.264、1＝HEVC。body＝header＋位元流。輸出完整 NAL（含 00 00 01 起始碼、防偽 0x03）。
  inline void wrap_sei(int codec, const std::vector<uint8_t> &body, std::vector<uint8_t> &nal) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(body.size() + 32);
    rbsp.push_back(5);  // payloadType＝user_data_unregistered
    size_t size = sizeof(k_uuid) + body.size();
    while (size >= 255) {
      rbsp.push_back(0xFF);
      size -= 255;
    }
    rbsp.push_back((uint8_t) size);
    rbsp.insert(rbsp.end(), k_uuid, k_uuid + sizeof(k_uuid));
    rbsp.insert(rbsp.end(), body.begin(), body.end());
    rbsp.push_back(0x80);  // rbsp_trailing_bits

    nal.clear();
    nal.reserve(rbsp.size() + rbsp.size() / 64 + 8);
    nal.push_back(0);
    nal.push_back(0);
    nal.push_back(1);
    if (codec == 1) {
      nal.push_back(40 << 1);  // HEVC suffix SEI、layer 0
      nal.push_back(1);  // temporal id + 1
    } else {
      nal.push_back(0x06);  // H.264 SEI（nal_ref_idc 0）
    }
    int zeros = 0;
    for (uint8_t b : rbsp) {
      if (zeros >= 2 && b <= 3) {
        nal.push_back(3);
        zeros = 0;
      }
      nal.push_back(b);
      zeros = (b == 0) ? zeros + 1 : 0;
    }
  }

  /**
   * @brief client：在一張 AU 的尾端找我們的 SEI。找到就把 body（header＋位元流，已去掉 0x03）放進 body，
   *        並回傳 NAL 開頭（起始碼的第一個 0）的位移，呼叫端把 AU 截斷到那裡；沒找到回傳 -1。
   *        防偽之後我們的 NAL 內不會有 00 00 0x（x≤3），所以 AU 裡最後一個 00 00 01 若是我們的就一定是它。
   */
  inline long find_and_extract(const uint8_t *au, size_t len, int codec, std::vector<uint8_t> &body) {
    if (len < 40) {
      return -1;
    }
    const size_t scan_from = len > 262144 ? len - 262144 : 0;
    size_t sc = (size_t) -1;
    for (size_t i = len - 3; i + 1 > scan_from; --i) {
      if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
        sc = i;
        break;
      }
      if (i == 0) {
        break;
      }
    }
    if (sc == (size_t) -1) {
      return -1;
    }
    size_t p = sc + 3;
    if (codec == 1) {
      if (p + 2 > len || au[p] != (40 << 1) || au[p + 1] != 1) {
        return -1;
      }
      p += 2;
    } else {
      if (p + 1 > len || au[p] != 0x06) {
        return -1;
      }
      p += 1;
    }
    // 去防偽 0x03
    std::vector<uint8_t> rbsp;
    rbsp.reserve(len - p);
    int zeros = 0;
    for (size_t i = p; i < len; ++i) {
      const uint8_t b = au[i];
      if (zeros >= 2 && b == 3) {
        zeros = 0;
        continue;
      }
      rbsp.push_back(b);
      zeros = (b == 0) ? zeros + 1 : 0;
    }
    size_t q = 0;
    if (rbsp.size() < 2 || rbsp[q++] != 5) {
      return -1;
    }
    size_t size = 0;
    while (q < rbsp.size() && rbsp[q] == 0xFF) {
      size += 255;
      ++q;
    }
    if (q >= rbsp.size()) {
      return -1;
    }
    size += rbsp[q++];
    if (size < sizeof(k_uuid) + sizeof(header_t) || q + size > rbsp.size()) {
      return -1;
    }
    if (std::memcmp(&rbsp[q], k_uuid, sizeof(k_uuid)) != 0) {
      return -1;
    }
    body.assign(rbsp.begin() + (long) (q + sizeof(k_uuid)), rbsp.begin() + (long) (q + size));
    // 起始碼前面可能還有一個 0（00 00 00 01 的四位元組起始碼）；我們只產生三位元組的，照樣從 sc 截斷
    return (long) sc;
  }

}  // namespace flat_mv_wire
