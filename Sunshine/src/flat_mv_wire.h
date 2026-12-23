/**
 * @file src/flat_mv_wire.h
 * @brief VipleStream §FLAT-FRUC-SRV：平面（2D）串流 server 協力補幀的向量線上格式（server 編碼、client 解碼共用）。
 *
 * 這個檔案在兩個地方各有一份、內容必須完全相同：
 *   Sunshine/src/flat_mv_wire.h、moonlight-qt/app/streaming/video/flatmvwire.h
 * 只用標準 C++17，不依賴任何平台 API（之後 Linux／Android client 也直接用）。
 *
 * 位置：協商成功（/launch 帶 flatFrucSrv=1、server 回 <VipleStreamFlatFrucSrv>1）之後，server 在每一張影像幀的尾端接上向量資料；
 *   client 在送進解碼器之前把它剝掉。舊 client 不會要求、server 就不會接；既有封包格式的意義完全不變。
 *   - H.264／HEVC：包成一個 SEI NAL（user_data_unregistered，HEVC 用 suffix SEI＝40，H.264 用 6）。
 *   - AV1：包成一個 OBU_PADDING（obu_type=15，header=0x7A，obu_has_size_field=1，不含 extension），接在該張 AU 最後一個 OBU 之後。
 *     選 OBU_PADDING 而非 OBU_METADATA 的理由：AV1 規範 §5.3.1/§5.7 明定所有合規解碼器對 OBU_PADDING 必須依 obu_size 直接跳過、
 *     不建 AVFrame side_data 也不觸發未知 metadata 警示；對 D3D11VA、dav1d、NVDEC、AMF、QSV 最安全，舊 client 不剝除亦不報錯。
 *
 * 酬載（H.264/HEVC 去掉防偽起始碼的 0x03 之後；AV1 直接放在 OBU_PADDING payload 裡）：
 *   16 B UUID（k_uuid）
 *   16 B header_t（little-endian）
 *   位元流：兩個平面（x 再 y）、逐列；每格殘差 r = q − MED(左, 上, 左上)（JPEG-LS 的中位預測，界外當 0），
 *           z = r>0 ? 2r−1 : −2r，再用 0 階 Exp-Golomb（MSB 先）寫出。
 * q 的單位是 step（全解析度像素 × step_q3 / 8），方向＝上一張的位置 − 這一張的位置（跟 VR 的 m_Flow 一樣）。
 * 網格每格 2^cell_log2 像素（以 src_w×src_h 的擷取解析度為準；client 解碼解析度不同時按比例換算）。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace flat_mv_wire {

  constexpr uint8_t k_version = 1;
  constexpr uint8_t k_flag_static = 0x01;  ///< 這一張跟上一張是同一個畫面（server 重送舊幀）：沒有位元流，位移全 0
  constexpr uint8_t k_flag_reset = 0x02;  ///< 這一張沒有可用的上一張（第一張、解析度變了）：不要拿來補幀
  /// §FLAT-FRUC-SRV-AUTO（2026-12-02）：這一張的向量信心不足（殘差高、快甩／大量新內容）。
  /// client 對這一張改用「重複上一張」而不是照向量位移，避免補得比不補還差。
  constexpr uint8_t k_flag_low_confidence = 0x04;
  /// §FLAT-FRUC-SRV-AUTO：server 量到自己的向量計算太慢，已自動停用。這一張沒有位元流（同時帶 k_flag_static），
  /// 後面接一個 status_t（8 B）。舊 client 會把它當「靜止」跳過，行為等於不補幀。
  constexpr uint8_t k_flag_host_off = 0x08;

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

  /// §FLAT-FRUC-SRV-AUTO：server 自動停用時附在 header 後面的量測值（主機端的判斷依據，給 client 資訊頁顯示）。
  /// 單位：毫秒 ×100（uint16，最大 655.35 ms）；load_pct＝向量工作佔每幀預算的百分比（可 >100）。
  constexpr uint8_t k_host_off_reason_cost = 1;  ///< 向量計算成本 / 每幀預算連續超標
  constexpr uint8_t k_host_off_reason_fps = 2;   ///< 主機實際出幀間隔連續超過目標
#pragma pack(push, 1)
  struct status_t {
    uint16_t gpu_ms_x100;
    uint16_t cpu_ms_x100;
    uint16_t budget_ms_x100;
    uint8_t load_pct;
    uint8_t reason;
  };
#pragma pack(pop)
  static_assert(sizeof(status_t) == 8, "flat_mv_wire::status_t must be 8 bytes");

  /// 把 status_t 接在 encode() 輸出的 header 後面（host_off 時沒有位元流）。
  inline void append_status(std::vector<uint8_t> &body, const status_t &st) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&st);
    body.insert(body.end(), p, p + sizeof(status_t));
  }

  /// 從 decode 用的 body 取出 status_t；沒有（舊 server／舊格式）回 false。
  inline bool read_status(const uint8_t *body, size_t len, status_t &st) {
    if (!body || len < sizeof(header_t) + sizeof(status_t)) {
      return false;
    }
    std::memcpy(&st, body + sizeof(header_t), sizeof(status_t));
    return true;
  }

  // ---------------------------------------------------------------- 向量信心（單幀層級）
  /// 主機端／離線 harness 共用的低成本信心判斷：只用已經算好的向量與殘差，不需要額外 GPU pass。
  /// mean_resid：L1 殘差（0..1 亮度平均絕對差）；low_cell_ratio：殘差 > 0.05 的格數比例；
  /// mean_speed：平均位移（全解析度像素／幀）；temporal_delta：與上一張同格向量的平均差（像素／幀）。
  /// 門檻的理由（2026-12-02）：殘差高＝遮擋／新內容，位移會把錯的東西拉進來（flick）；時間差大＝快甩／
  /// 方向突然改變，內插會落後；純慢速平移（pan／text）殘差低、時間差小，維持補幀。實測調校見
  /// docs/specs/flat_fruc_server_assist.md §6.7 與 scripts/benchmark/results/round-1202-fruc-auto/。
  inline bool low_confidence(float mean_resid, float low_cell_ratio, float mean_speed, float temporal_delta) {
    (void) temporal_delta;  // 保留給 log／調校；實測快甩與單向快平移的聚合訊號重疊，不用它當門檻
    if (low_cell_ratio >= 0.35f) {
      return true;  // 超過三分之一的格殘差過高：新內容／遮擋／轉場太多
    }
    if (mean_resid >= 0.060f && mean_speed >= 3.0f) {
      return true;  // 有在動但補不準（粒子、破圖邊緣）
    }
    return false;
  }

  /// 同格向量與上一張的平均差（沒有上一張時回 0）。
  inline float temporal_delta(const int16_t *qx, const int16_t *qy, int gw, int gh,
                              const int16_t *px, const int16_t *py, int pgw, int pgh) {
    if (!qx || !qy || !px || !py || gw <= 0 || gh <= 0 || gw != pgw || gh != pgh) {
      return 0.0f;
    }
    double sum = 0.0;
    size_t n = 0;
    for (int y = 0; y < gh; ++y) {
      for (int x = 0; x < gw; ++x) {
        const size_t i = (size_t) y * gw + x;
        sum += std::abs((double) qx[i] - (double) px[i]) + std::abs((double) qy[i] - (double) py[i]);
        ++n;
      }
    }
    return n ? (float) (sum / (double) n) : 0.0f;
  }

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

    /// 接下來 8 個位元開頭有幾個 1（＝連續幾個殘差 0），並吃掉它們。剩不到 8 個位元時回 0（交給逐位元的路）
    int take_ones8() {
      if (pos + 8 > limit) {
        return 0;
      }
      const size_t i = pos >> 3;
      const unsigned s = (unsigned) (pos & 7);
      // s != 0 時最後一個位元落在下一個位元組，上面的長度檢查保證它還在範圍內
      const unsigned v = (s == 0 ? p[i] : (((unsigned) p[i] << 8) | p[i + 1]) >> (8 - s)) & 0xFFu;
      int k = 0;
      if (v == 0xFFu) {
        k = 8;
      } else {
        while (v & (0x80u >> k)) {
          ++k;
        }
      }
      pos += (size_t) k;
      return k;
    }

    bool exp_golomb(uint32_t &z) {
      // 先一次看 3 個位元組（靠左對齊，至少 17 個有效位元）：前導 0 不超過 7 個就一次讀完，其餘照舊逐位元
      const size_t i = pos >> 3;
      if (i + 3 <= nbytes) {
        const uint32_t w = (((uint32_t) p[i] << 16) | ((uint32_t) p[i + 1] << 8) | p[i + 2]) << (8 + (pos & 7));
        int zeros = 0;
        while (zeros < 8 && !(w & (0x80000000u >> zeros))) {
          ++zeros;
        }
        const int nb = 2 * zeros + 1;
        if (zeros < 8 && pos + (size_t) nb <= limit) {
          z = (w >> (32 - nb)) - 1;
          pos += (size_t) nb;
          return true;
        }
      }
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
          // §REVIEW-1224 P7-2：大半的格子不動，殘差連續是 0（各 1 個位元）。殘差 0 而且「左 == 左上」時，預測值就是上面那一格，
          // 填進去之後下一格仍然成立，所以一次搬 8 格；第一列沒有上一列（當 0），預測值就是左邊那一格。結果和逐格做相同
          if (W - x >= 8) {
            int16_t *const d = &q[y * W + x];
            const int16_t left = x > 0 ? d[-1] : (int16_t) 0;
            const int16_t *const up = y > 0 ? d - W : nullptr;
            if (up == nullptr || left == (x > 0 ? up[-1] : 0)) {
              const int k = br.take_ones8();
              if (k == 8) {
                if (up != nullptr) {
                  std::memcpy(d, up, 8 * sizeof(int16_t));
                } else {
                  std::fill_n(d, 8, left);
                }
                x += 7;
                continue;
              }
              for (int i = 0; i < k; ++i) {
                d[i] = up != nullptr ? up[i] : left;
              }
              x += k;  // k < 8 ≤ W - x：還在這一列，下面照舊逐格做這一格
            }
          }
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

  // ---------------------------------------------------------------- SEI / AV1 OBU 包裝
  /// AV1 OBU_PADDING header：forbidden=0, type=15(0xF), extension=0, has_size=1, reserved=0 → 0x7A
  constexpr uint8_t k_av1_obu_padding_hdr = 0x7A;

  inline void write_leb128(std::vector<uint8_t> &out, uint32_t v) {
    do {
      uint8_t b = (uint8_t) (v & 0x7Fu);
      v >>= 7;
      if (v != 0) {
        b |= 0x80u;
      }
      out.push_back(b);
    } while (v != 0);
  }

  inline bool read_leb128(const uint8_t *p, size_t len, size_t &pos, uint32_t &val) {
    val = 0;
    for (int i = 0; i < 8; ++i) {
      if (pos >= len) {
        return false;
      }
      const uint8_t b = p[pos++];
      if (i == 4 && (b & 0xF0u) != 0) {
        return false;  // AV1 §4.10.5：leb128_bytes 最多代表 32-bit 無號整數
      }
      val |= (uint32_t) (b & 0x7Fu) << (i * 7);
      if ((b & 0x80u) == 0) {
        return true;
      }
    }
    return false;
  }

  /// codec：0＝H.264、1＝HEVC、2＝AV1。body＝header＋位元流。
  /// H.264/HEVC 輸出完整 SEI NAL（含 00 00 01 起始碼、防偽 0x03）；AV1 輸出單一 OBU_PADDING（header 0x7A + LEB128 size + UUID + body）。
  inline void wrap_sei(int codec, const std::vector<uint8_t> &body, std::vector<uint8_t> &nal) {
    if (codec == 2) {
      nal.clear();
      const uint32_t payload_size = (uint32_t) (sizeof(k_uuid) + body.size());
      nal.reserve(1 + 5 + payload_size);
      nal.push_back(k_av1_obu_padding_hdr);
      write_leb128(nal, payload_size);
      nal.insert(nal.end(), k_uuid, k_uuid + sizeof(k_uuid));
      nal.insert(nal.end(), body.begin(), body.end());
      return;
    }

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
   * @brief server：安全地把向量 OBU_PADDING 接在 AV1 AU 尾端。
   *        若最後一個原始 OBU 帶有 obu_has_size_field=1（NVENC/AMF/QSV/SVT 標準輸出），直接串接；
   *        若罕見遇到最後一個 OBU 沒有 obu_has_size_field，自動補上 size 欄位後再串接。
   *        若原始 AU 結構畸形（forbidden_bit=1 或截斷），回傳 false，呼叫端應保留原始 AU 不附加。
   */
  inline bool append_av1_obu(const uint8_t *au, size_t au_len, const std::vector<uint8_t> &mv_obu, std::vector<uint8_t> &out) {
    if (!au || au_len == 0 || mv_obu.empty()) {
      return false;
    }
    size_t pos = 0;
    while (pos < au_len) {
      const size_t obu_start = pos;
      const uint8_t hdr = au[pos++];
      if ((hdr & 0x80u) != 0) {
        return false;  // obu_forbidden_bit 必須為 0
      }
      const bool has_ext = (hdr & 0x04u) != 0;
      const bool has_size = (hdr & 0x02u) != 0;
      if (has_ext) {
        if (pos >= au_len) {
          return false;
        }
        ++pos;
      }
      if (has_size) {
        uint32_t sz = 0;
        if (!read_leb128(au, au_len, pos, sz) || sz > au_len - pos) {
          return false;
        }
        pos += sz;
      } else {
        const size_t payload_start = pos;
        const size_t rem = au_len - payload_start;
        if (rem > 0xFFFFFFFFu) {
          return false;
        }
        out.clear();
        out.reserve(au_len + 5 + mv_obu.size());
        out.insert(out.end(), au, au + obu_start);
        out.push_back((uint8_t) (hdr | 0x02u));
        if (has_ext) {
          out.push_back(au[obu_start + 1]);
        }
        write_leb128(out, (uint32_t) rem);
        out.insert(out.end(), au + payload_start, au + au_len);
        out.insert(out.end(), mv_obu.begin(), mv_obu.end());
        return true;
      }
    }
    out.clear();
    out.reserve(au_len + mv_obu.size());
    out.insert(out.end(), au, au + au_len);
    out.insert(out.end(), mv_obu.begin(), mv_obu.end());
    return true;
  }

  /**
   * @brief client：在一張 AU 的尾端找我們的向量資料（H.264/HEVC SEI 或 AV1 OBU_PADDING）。
   *        找到就把 body（header＋位元流）放進 body，並回傳尾端向量單位起始位移，呼叫端把 AU 截斷到那裡；沒找到回傳 -1。
   */
  inline long find_and_extract(const uint8_t *au, size_t len, int codec, std::vector<uint8_t> &body) {
    if (!au) {
      return -1;
    }
    if (codec == 2) {
      if (len < 2 + sizeof(k_uuid) + sizeof(header_t)) {
        return -1;
      }
      size_t pos = 0;
      size_t last_start = 0;
      uint8_t last_hdr = 0;
      size_t last_payload = 0;
      uint32_t last_size = 0;
      while (pos < len) {
        const size_t start = pos;
        const uint8_t hdr = au[pos++];
        if ((hdr & 0x80u) != 0) {
          return -1;
        }
        const bool has_ext = (hdr & 0x04u) != 0;
        const bool has_size = (hdr & 0x02u) != 0;
        if (has_ext) {
          if (pos >= len) {
            return -1;
          }
          ++pos;
        }
        if (!has_size) {
          return -1;
        }
        uint32_t sz = 0;
        if (!read_leb128(au, len, pos, sz) || sz > len - pos) {
          return -1;
        }
        last_start = start;
        last_hdr = hdr;
        last_payload = pos;
        last_size = sz;
        pos += sz;
      }
      if (pos != len || last_hdr != k_av1_obu_padding_hdr || last_size < sizeof(k_uuid) + sizeof(header_t)) {
        return -1;
      }
      if (std::memcmp(au + last_payload, k_uuid, sizeof(k_uuid)) != 0) {
        return -1;
      }
      body.assign(au + last_payload + sizeof(k_uuid), au + last_payload + last_size);
      return (long) last_start;
    }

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
