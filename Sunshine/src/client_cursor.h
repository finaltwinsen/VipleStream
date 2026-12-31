/**
 * @file src/client_cursor.h
 * @brief §CLIENT-CURSOR：游標改由觀看端顯示的主機端純邏輯（線格式、點陣轉換、形狀編號與快取、狀態判斷、送出計畫）。
 *
 * 只有規則，不碰系統 API、執行緒與 logging，單元測試可以單獨編（tests/unit/test_client_cursor.cpp）。
 * 取樣在 platf::client_cursor_sample()（Windows，見 platform/windows/input.cpp），接線在 stream.cpp。
 * 線格式與 moonlight-common-c 的 ClientCursor.h 對齊（0x5516 主機→觀看端、0x5517 觀看端→主機），
 * 長度與範圍要一致，不可以改格式；覺得格式有問題寫在報告裡。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

// local includes
#include "cursor_visibility.h"

namespace client_cursor {
  /// 0x5516（主機→觀看端）。觀看端的 common-c 用 VIPLE_CC_S2C_PTYPE，值要相同。
  constexpr std::uint16_t kS2cPtype = 0x5516;
  /// 0x5517（觀看端→主機）。
  constexpr std::uint16_t kC2sPtype = 0x5517;
  constexpr std::uint8_t kWireVersion = 1;
  constexpr std::uint8_t kKindState = 1;
  constexpr std::uint8_t kKindShape = 2;
  constexpr std::size_t kStateWireSize = 16;
  constexpr std::size_t kShapeHeaderSize = 20;
  constexpr std::size_t kShapeChunkMax = 1024;
  constexpr std::size_t kC2sWireSize = 4;
  constexpr std::uint16_t kMaxDim = 128;
  /// 觀看端至少留最近這麼多個形狀（ClientCursor.h 的 VIPLE_CC_CACHE）。
  constexpr std::size_t kCacheSize = 16;
  /// 一圈最多送幾段形狀，避免塞住控制通道（串流端每圈呼叫上限）。
  constexpr int kMaxChunksPerTick = 8;
  /// 位置重送間隔下限（毫秒）：觀看端還沒自己畫、狀態 FREE 且位置變了時，狀態訊息最多這麼頻繁重送一次。
  constexpr std::uint64_t kPositionResendMs = 100;

  /**
   * @brief 「影像裡不要畫游標」允許哪一種場次（其餘條件由呼叫端看：協商成功、觀看端送了 0x5517 的 1、狀態 FREE）。
   * @details 仍然只有唯一一場在跑時才抑制。瀏覽器場次要「這一場自己就是登記中的那個瀏覽器場次」才行
   *          （頁面真的換好本機指標後閘道才送 0x5517 的 1，見 stream.cpp 的 client_cursor_suppress_wanted）；
   *          一般場次則在沒有任何瀏覽器場次在跑時才行，跟以前一樣。
   */
  inline bool suppress_session_ok(int running_sessions, bool session_is_browser, bool session_is_registered_browser,
                                  bool any_browser_session) {
    if (running_sessions != 1) {
      return false;
    }
    return session_is_browser ? (session_is_registered_browser && any_browser_session) : !any_browser_session;
  }

  /// 狀態值與線格式相同（ClientCursor.h 的 VIPLE_CC_STATE_*），不可以改。
  enum class state_e : std::uint8_t {
    unknown = 0,   ///< 主機看不出來：影像裡照畫
    free = 1,      ///< 看得見、可以自由移動：觀看端可以用自己的指標
    hidden = 2,    ///< 程式把它藏起來：觀看端鎖住滑鼠、送相對移動
    captured = 3,  ///< 看得見，但程式把它拉回去或關在小範圍：同 hidden，影像裡照畫
  };

  inline const char *state_name(state_e s) {
    switch (s) {
      case state_e::free:
        return "free";
      case state_e::hidden:
        return "hidden";
      case state_e::captured:
        return "captured";
      default:
        return "unknown";
    }
  }

  struct state_msg_t {
    state_e state = state_e::unknown;
    std::uint16_t shape_id = 0;        ///< 目前形狀的編號，0＝還沒有
    std::uint16_t x = 0;               ///< 在串流畫面內的比例（全畫面，含黑邊），0..65535
    std::uint16_t y = 0;
    std::uint16_t display_width = 0;   ///< 主機螢幕寬（像素，算游標縮放用），0＝不知道
    std::uint16_t display_height = 0;

    bool operator==(const state_msg_t &) const = default;
  };

  /// 解析後的形狀一段。data 指向輸入緩衝區，呼叫端要在它失效前複製（與 ClientCursor.h 相同）。
  struct shape_chunk_t {
    std::uint16_t shape_id = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t hot_x = 0;
    std::uint16_t hot_y = 0;
    std::uint32_t offset = 0;
    std::uint16_t length = 0;
    const std::uint8_t *data = nullptr;
  };

  inline void put_u16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
  }

  inline std::uint16_t get_u16(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
  }

  /// 編成 0x5516 狀態訊息（16 位元組，little-endian）。out 至少 kStateWireSize 位元組。狀態值不合法回 false。
  inline bool encode_state(const state_msg_t &s, std::uint8_t *out) {
    if (out == nullptr || static_cast<std::uint8_t>(s.state) > static_cast<std::uint8_t>(state_e::captured)) {
      return false;
    }
    for (std::size_t i = 0; i < kStateWireSize; ++i) {
      out[i] = 0;
    }
    out[0] = kWireVersion;
    out[1] = kKindState;
    out[2] = static_cast<std::uint8_t>(s.state);
    put_u16(out + 4, s.shape_id);
    put_u16(out + 6, s.x);
    put_u16(out + 8, s.y);
    put_u16(out + 10, s.display_width);
    put_u16(out + 12, s.display_height);
    return true;
  }

  /// 解析 0x5516 狀態訊息。長度、版本或種類不對回 false；比版本 1 長的照樣收（以後在尾巴加欄位），
  /// 未認得的狀態值照 ClientCursor.h 對成 unknown。
  inline bool parse_state(const std::uint8_t *data, std::size_t size, state_msg_t &out) {
    if (data == nullptr || size < kStateWireSize || data[0] != kWireVersion || data[1] != kKindState) {
      return false;
    }
    state_msg_t s;
    s.state = data[2] <= static_cast<std::uint8_t>(state_e::captured) ? static_cast<state_e>(data[2]) : state_e::unknown;
    s.shape_id = get_u16(data + 4);
    s.x = get_u16(data + 6);
    s.y = get_u16(data + 8);
    s.display_width = get_u16(data + 10);
    s.display_height = get_u16(data + 12);
    out = s;
    return true;
  }

  /// 一段形狀的範圍檢查（與 ClientCursor.h 的 vipleCcParseShape 相同）；data 可以是 nullptr 只查範圍。
  inline bool shape_chunk_range_ok(std::uint16_t shape_id, std::uint16_t width, std::uint16_t height,
                                   std::uint16_t hot_x, std::uint16_t hot_y, std::uint32_t offset, std::uint16_t length) {
    if (shape_id == 0 || width == 0 || height == 0 || width > kMaxDim || height > kMaxDim ||
        hot_x >= width || hot_y >= height) {
      return false;
    }
    const std::uint32_t total = static_cast<std::uint32_t>(width) * height * 4;
    return length > 0 && length <= kShapeChunkMax && offset < total && length <= total - offset;
  }

  /// 編成 0x5516 形狀的一段（20 位元組檔頭＋資料）。out 至少 kShapeHeaderSize＋length 位元組。範圍不合法回 false。
  inline bool encode_shape_chunk(std::uint16_t shape_id, std::uint16_t width, std::uint16_t height,
                                 std::uint16_t hot_x, std::uint16_t hot_y, std::uint32_t offset,
                                 const std::uint8_t *data, std::uint16_t length, std::uint8_t *out) {
    if (out == nullptr || data == nullptr ||
        !shape_chunk_range_ok(shape_id, width, height, hot_x, hot_y, offset, length)) {
      return false;
    }
    for (std::size_t i = 0; i < kShapeHeaderSize; ++i) {
      out[i] = 0;
    }
    out[0] = kWireVersion;
    out[1] = kKindShape;
    put_u16(out + 4, shape_id);
    put_u16(out + 6, width);
    put_u16(out + 8, height);
    put_u16(out + 10, hot_x);
    put_u16(out + 12, hot_y);
    out[14] = static_cast<std::uint8_t>(offset & 0xFF);
    out[15] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
    out[16] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
    out[17] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
    put_u16(out + 18, length);
    for (std::uint16_t i = 0; i < length; ++i) {
      out[kShapeHeaderSize + i] = data[i];
    }
    return true;
  }

  /// 解析 0x5516 形狀的一段，範圍與 ClientCursor.h 的 vipleCcParseShape 相同。
  inline bool parse_shape_chunk(const std::uint8_t *data, std::size_t size, shape_chunk_t &out) {
    if (data == nullptr || size < kShapeHeaderSize || data[0] != kWireVersion || data[1] != kKindShape) {
      return false;
    }
    shape_chunk_t c;
    c.shape_id = get_u16(data + 4);
    c.width = get_u16(data + 6);
    c.height = get_u16(data + 8);
    c.hot_x = get_u16(data + 10);
    c.hot_y = get_u16(data + 12);
    c.offset = static_cast<std::uint32_t>(get_u16(data + 14)) | (static_cast<std::uint32_t>(get_u16(data + 16)) << 16);
    c.length = get_u16(data + 18);
    c.data = data + kShapeHeaderSize;
    if (!shape_chunk_range_ok(c.shape_id, c.width, c.height, c.hot_x, c.hot_y, c.offset, c.length)) {
      return false;
    }
    if (size - kShapeHeaderSize < c.length) {
      return false;
    }
    out = c;
    return true;
  }

  /// 編成 0x5517（觀看端→主機）：no_draw_in_image=true 是「影像裡不要畫游標」，false 是「要畫」。
  inline void encode_draw(bool no_draw_in_image, std::uint8_t *out) {
    for (std::size_t i = 0; i < kC2sWireSize; ++i) {
      out[i] = 0;
    }
    out[0] = kWireVersion;
    out[1] = no_draw_in_image ? 1 : 0;
  }

  /// 解析 0x5517。長度、版本或 [1] 的值（只許 0/1）不對回 false；保留位元組不查（以後加欄位接在後面）。
  inline bool parse_draw(const std::uint8_t *data, std::size_t size, bool &no_draw_in_image) {
    if (data == nullptr || size < kC2sWireSize || data[0] != kWireVersion || data[1] > 1) {
      return false;
    }
    no_draw_in_image = data[1] == 1;
    return true;
  }

  /// 轉好後的形狀：BGRA、不預乘、由上往下、沒有補齊，bgra.size() == width*height*4。
  struct shape_t {
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t hot_x = 0;
    std::uint16_t hot_y = 0;
    std::vector<std::uint8_t> bgra;

    bool operator==(const shape_t &) const = default;
  };

  inline bool valid_shape(const shape_t &s) {
    return s.width > 0 && s.height > 0 && s.width <= kMaxDim && s.height <= kMaxDim &&
           s.hot_x < s.width && s.hot_y < s.height &&
           s.bgra.size() == static_cast<std::size_t>(s.width) * s.height * 4;
  }

  /// Windows 點陣轉 BGRA 之前的原始輸入，形態對齊 GetIconInfo＋GetDIBits 的結果（由取樣端填）。
  struct raw_image_t {
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    std::uint16_t hot_x = 0;  ///< 超出範圍時在轉換時夾到最後一像素，確保線格式合法
    std::uint16_t hot_y = 0;
    /// 32 位元色彩點陣（BGRA、由上往下），size == width*height*4；單色游標時留空。
    std::vector<std::uint8_t> color;
    /// 單色遮罩（1bpp、由上往下、每列 mask_stride 位元組，bit 7 是最左邊的像素）。
    /// 色彩游標是 AND 遮罩（height 列）；單色游標是 AND（前 height 列）＋XOR（後 height 列）上下疊在一起。
    std::vector<std::uint8_t> mask;
    std::size_t mask_stride = 0;  ///< mask 非空時是每列的位元組數（含補齊）
  };

  /// 原始點陣的來源尺寸上限：游標合法尺寸遠小於此，超過就當成讀錯，不配置異常大小的緩衝區。
  constexpr std::uint16_t kMaxSourceDim = 2048;

  inline bool raw_mask_bit(const raw_image_t &raw, std::size_t row, std::size_t x) {
    if (raw.mask.empty() || raw.mask_stride == 0) {
      return false;
    }
    const std::size_t byte_idx = row * raw.mask_stride + x / 8;
    if (byte_idx >= raw.mask.size()) {
      return false;
    }
    return (raw.mask[byte_idx] & (1u << (7 - (x % 8)))) != 0;
  }

  /**
   * @brief 把形狀等比縮小到 kMaxDim 內（面積平均、alpha 加權）。
   * @details 熱點用-floor 跟著縮，再夾到最後一像素，縮小後熱點必定小於寬、高。
   *          已經在範圍內時原樣複製（熱點若不合法就夾進範圍）。
   */
  inline bool fit_within_max_dim(const shape_t &src, shape_t &out) {
    if (!src.bgra.empty() && src.width > 0 && src.height > 0 &&
        src.bgra.size() != static_cast<std::size_t>(src.width) * src.height * 4) {
      return false;
    }
    if (src.width == 0 || src.height == 0 || src.bgra.size() != static_cast<std::size_t>(src.width) * src.height * 4) {
      return false;
    }
    shape_t dst;
    if (src.width <= kMaxDim && src.height <= kMaxDim) {
      dst = src;
      dst.hot_x = std::min<std::uint16_t>(src.hot_x, static_cast<std::uint16_t>(src.width - 1));
      dst.hot_y = std::min<std::uint16_t>(src.hot_y, static_cast<std::uint16_t>(src.height - 1));
      out = std::move(dst);
      return true;
    }
    const double scale = std::min(static_cast<double>(kMaxDim) / src.width, static_cast<double>(kMaxDim) / src.height);
    const auto dst_w = static_cast<std::uint32_t>(std::max(1.0, std::floor(src.width * scale)));
    const auto dst_h = static_cast<std::uint32_t>(std::max(1.0, std::floor(src.height * scale)));
    dst.width = static_cast<std::uint16_t>(std::min<std::uint32_t>(dst_w, kMaxDim));
    dst.height = static_cast<std::uint16_t>(std::min<std::uint32_t>(dst_h, kMaxDim));
    // 熱點跟著縮：用整數 floor，熱點在最後一像素時 dst_hot = (dim-1)*dst/dim < dst，不會等於寬或高。
    dst.hot_x = static_cast<std::uint16_t>(std::min<std::uint32_t>(
      static_cast<std::uint32_t>(src.hot_x) * dst.width / src.width, static_cast<std::uint32_t>(dst.width - 1)));
    dst.hot_y = static_cast<std::uint16_t>(std::min<std::uint32_t>(
      static_cast<std::uint32_t>(src.hot_y) * dst.height / src.height, static_cast<std::uint32_t>(dst.height - 1)));
    dst.bgra.assign(static_cast<std::size_t>(dst.width) * dst.height * 4, 0);

    const auto src_px = [&](std::uint32_t x, std::uint32_t y) -> const std::uint8_t * {
      return &src.bgra[(static_cast<std::size_t>(y) * src.width + x) * 4];
    };
    for (std::uint32_t dy = 0; dy < dst.height; ++dy) {
      const double y0 = static_cast<double>(dy) * src.height / dst.height;
      const double y1 = static_cast<double>(dy + 1) * src.height / dst.height;
      const auto sy_begin = static_cast<std::uint32_t>(std::floor(y0));
      const auto sy_end = std::min<std::uint32_t>(src.height, static_cast<std::uint32_t>(std::ceil(y1)));
      for (std::uint32_t dx = 0; dx < dst.width; ++dx) {
        const double x0 = static_cast<double>(dx) * src.width / dst.width;
        const double x1 = static_cast<double>(dx + 1) * src.width / dst.width;
        const auto sx_begin = static_cast<std::uint32_t>(std::floor(x0));
        const auto sx_end = std::min<std::uint32_t>(src.width, static_cast<std::uint32_t>(std::ceil(x1)));
        const double area = (x1 - x0) * (y1 - y0);
        double sum_a = 0.0;  // 權重 × alpha（0..255 的尺度）
        double sum_b = 0.0, sum_g = 0.0, sum_r = 0.0;  // 權重 × alpha × 色彩（alpha 加權，透明像素不污染顏色）
        for (std::uint32_t sy = sy_begin; sy < sy_end; ++sy) {
          const double wy = std::min(y1, sy + 1.0) - std::max(y0, static_cast<double>(sy));
          if (wy <= 0.0) {
            continue;
          }
          for (std::uint32_t sx = sx_begin; sx < sx_end; ++sx) {
            const double wx = std::min(x1, sx + 1.0) - std::max(x0, static_cast<double>(sx));
            if (wx <= 0.0) {
              continue;
            }
            const double w = wx * wy;
            const auto *p = src_px(sx, sy);
            sum_a += w * p[3];
            sum_b += w * p[3] * p[0];
            sum_g += w * p[3] * p[1];
            sum_r += w * p[3] * p[2];
          }
        }
        auto *d = &dst.bgra[(static_cast<std::size_t>(dy) * dst.width + dx) * 4];
        if (area > 0.0 && sum_a > 0.0) {
          const auto clamp255 = [](double v) {
            return static_cast<std::uint8_t>(std::clamp<long long>(std::llround(v), 0, 255));
          };
          d[0] = clamp255(sum_b / sum_a);
          d[1] = clamp255(sum_g / sum_a);
          d[2] = clamp255(sum_r / sum_a);
          d[3] = clamp255(sum_a / area);
        }
        // sum_a == 0：整格全透明，顏色留 0（不讓看不見的像素顏色漏出來）
      }
    }
    out = std::move(dst);
    return valid_shape(out);
  }

  /**
   * @brief Windows 游標點陣轉 BGRA 形狀。
   * @details 32 位元色彩：alpha 有人不是 0 就照色彩點陣的 alpha；alpha 全 0（舊式游標）改用 AND 遮罩判透明
   *          （AND=1 透明、AND=0 不透明，遮罩缺席時全部不透明）。
   *          單色遮罩依「(screen AND mask) XOR xor」的合成：
   *          AND=0,XOR=0 黑；AND=0,XOR=1 白；AND=1,XOR=0 透明（畫面）；AND=1,XOR=1 反相畫面像素。
   *          反相像素在靜態 BGRA 裡畫不成「畫面反相」，改畫黑色，並在它外圍一像素內原本透明的位置補白色，
   *          深色與淺色背景都看得見。
   *          寬或高超過 kMaxDim 時等比縮小（見 fit_within_max_dim），熱點跟著縮。
   */
  inline bool windows_to_bgra(const raw_image_t &raw, shape_t &out) {
    if (raw.width == 0 || raw.height == 0 || raw.width > kMaxSourceDim || raw.height > kMaxSourceDim) {
      return false;
    }
    const bool has_color = !raw.color.empty();
    const std::size_t rows_needed = has_color ? raw.height : static_cast<std::size_t>(raw.height) * 2;
    if (has_color && raw.color.size() != static_cast<std::size_t>(raw.width) * raw.height * 4) {
      return false;
    }
    if (!raw.mask.empty()) {
      const std::size_t stride_min = (static_cast<std::size_t>(raw.width) + 7) / 8;
      if (raw.mask_stride < stride_min ||
          static_cast<std::uint64_t>(raw.mask_stride) * rows_needed > raw.mask.size()) {
        return false;
      }
    } else if (!has_color) {
      return false;  // 單色游標沒有遮罩就沒有形狀
    }

    shape_t native;
    native.width = raw.width;
    native.height = raw.height;
    native.hot_x = std::min<std::uint16_t>(raw.hot_x, static_cast<std::uint16_t>(raw.width - 1));
    native.hot_y = std::min<std::uint16_t>(raw.hot_y, static_cast<std::uint16_t>(raw.height - 1));
    native.bgra.assign(static_cast<std::size_t>(raw.width) * raw.height * 4, 0);

    if (has_color) {
      bool any_alpha = false;
      for (std::size_t i = 3; i < raw.color.size(); i += 4) {
        if (raw.color[i] != 0) {
          any_alpha = true;
          break;
        }
      }
      if (any_alpha) {
        native.bgra = raw.color;
      } else {
        // alpha 全 0：不透明與否改由 AND 遮罩決定（AND=1 透明）。
        for (std::uint32_t y = 0; y < raw.height; ++y) {
          for (std::uint32_t x = 0; x < raw.width; ++x) {
            if (raw_mask_bit(raw, y, x)) {
              continue;  // 透明：留 (0,0,0,0)
            }
            auto *d = &native.bgra[(static_cast<std::size_t>(y) * raw.width + x) * 4];
            const auto *s = &raw.color[(static_cast<std::size_t>(y) * raw.width + x) * 4];
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            d[3] = 255;
          }
        }
      }
    } else {
      std::vector<std::pair<std::uint32_t, std::uint32_t>> inverted;
      const auto put = [&](std::uint32_t x, std::uint32_t y, std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
        auto *d = &native.bgra[(static_cast<std::size_t>(y) * raw.width + x) * 4];
        d[0] = b;
        d[1] = g;
        d[2] = r;
        d[3] = a;
      };
      for (std::uint32_t y = 0; y < raw.height; ++y) {
        for (std::uint32_t x = 0; x < raw.width; ++x) {
          const bool and_bit = raw_mask_bit(raw, y, x);
          const bool xor_bit = raw_mask_bit(raw, static_cast<std::size_t>(y) + raw.height, x);
          if (!and_bit && !xor_bit) {
            put(x, y, 0, 0, 0, 255);  // 黑
          } else if (!and_bit && xor_bit) {
            put(x, y, 255, 255, 255, 255);  // 白
          } else if (and_bit && !xor_bit) {
            put(x, y, 0, 0, 0, 0);  // 透明（畫面）
          } else {
            put(x, y, 0, 0, 0, 255);  // 反相像素畫成黑
            inverted.emplace_back(x, y);
          }
        }
      }
      // 反相像素外圍一像素內原本透明的地方補白色。
      for (const auto &[ix, iy] : inverted) {
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            const int nx = static_cast<int>(ix) + dx;
            const int ny = static_cast<int>(iy) + dy;
            if (nx < 0 || ny < 0 || nx >= raw.width || ny >= raw.height) {
              continue;
            }
            const bool and_bit = raw_mask_bit(raw, static_cast<std::size_t>(ny), static_cast<std::size_t>(nx));
            const bool xor_bit = raw_mask_bit(raw, static_cast<std::size_t>(ny) + raw.height, static_cast<std::size_t>(nx));
            if (and_bit && !xor_bit) {
              put(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(ny), 255, 255, 255, 255);
            }
          }
        }
      }
    }
    return fit_within_max_dim(native, out);
  }

  inline std::uint64_t shape_hash(const shape_t &s) {
    // FNV-1a 64：先定位再逐位元比對內容，雜湊撞到也不會把不同形狀當成同一個。
    std::uint64_t h = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t v) {
      h ^= v & 0xFF;
      h *= 1099511628211ull;
      h ^= (v >> 8) & 0xFF;
      h *= 1099511628211ull;
    };
    mix(s.width);
    mix(s.height);
    mix(s.hot_x);
    mix(s.hot_y);
    for (const auto b : s.bgra) {
      h ^= b;
      h *= 1099511628211ull;
    }
    return h;
  }

  /// 形狀編號分配：編號從 1 起遞增，用完（65535 之後）回到 1，回到 1 時跳過還在快取（最近用過）裡的編號。
  class shape_id_allocator_t {
  public:
    enum class slot_e {
      free_id,            ///< 還沒人用過，可以直接用
      in_use_evictable,   ///< 用過但已不在最近用過的名單裡（觀看端保證已淘汰），可以重用這個編號給新內容
      in_use_recent,      ///< 還在最近用過的名單裡，不可重用（觀看端可能還留著舊內容）
    };

    explicit shape_id_allocator_t(std::uint16_t next = 1):
        next_ {next == 0 ? std::uint16_t {1} : next} {}

    void reset(std::uint16_t next = 1) {
      next_ = next == 0 ? 1 : next;
    }

    std::uint16_t next_id() const {
      return next_;
    }

    /// classify(編號）回該編號的狀態；回最近用過的就跳過。
    template<class Classify>
    std::uint16_t allocate(Classify &&classify) {
      for (int i = 0; i < 65535; ++i) {
        const auto cand = next_;
        next_ = cand >= 65535 ? 1 : static_cast<std::uint16_t>(cand + 1);
        if (classify(cand) != slot_e::in_use_recent) {
          return cand;
        }
      }
      return 1;  // 最近用過最多 kCacheSize 個，65535 個編號不可能全在名單裡；這行到不了
    }

  private:
    std::uint16_t next_;
  };

  /**
   * @brief 形狀內容 → 編號的註冊表，加上「觀看端最近用過」名單（最近 kCacheSize 個，依用過順序）。
   *
   * 「用過」的定義照 ClientCursor.h：觀看端收到形狀、以及收到引用它的狀態，都算用過一次；
   * 主機在對應的東西送成功後呼叫 note_shape_sent／note_state_sent 做一樣的事。
   * 名單外的形狀觀看端不保證留著，再出現時要重送（編號不變），client_has() 回 false 就是在問這件事。
   * 編號在這一場裡不回收給別的內容（回到 1 跳過還在名單裡的，見 shape_id_allocator_t），
   * 所以內容→編號的對應可以整場留著；整場的形狀種類在實務上很少，不怕累積。
   * reset() 在重新連上時呼叫：編號從 1 重新開始、名單清空。
   */
  class shape_cache_t {
  public:
    explicit shape_cache_t(std::uint16_t next_id = 1):
        allocator_ {next_id} {}

    void reset() {
      by_id_.clear();
      by_hash_.clear();
      recent_.clear();
      allocator_.reset(1);
    }

    /// 查內容的編號，沒有就配一個新的（不會因此算「用過」：那要等真的送出去）。形狀不合法回 0。
    std::uint16_t id_for(const shape_t &shape) {
      if (!valid_shape(shape)) {
        return 0;
      }
      const auto h = shape_hash(shape);
      if (const auto it = by_hash_.find(h); it != by_hash_.end()) {
        for (const auto id : it->second) {
          if (const auto e = by_id_.find(id); e != by_id_.end() && e->second.shape == shape) {
            return id;  // 內容完全相同才回同一個編號
          }
        }
      }
      const auto id = allocator_.allocate([this](std::uint16_t cand) {
        if (by_id_.find(cand) == by_id_.end()) {
          return shape_id_allocator_t::slot_e::free_id;
        }
        return client_has(cand) ? shape_id_allocator_t::slot_e::in_use_recent
                                : shape_id_allocator_t::slot_e::in_use_evictable;
      });
      if (by_id_.find(id) != by_id_.end()) {
        erase_entry(id);  // 回到 1 時重用了已淘汰的編號：舊內容的登記先刪掉
      }
      by_id_.emplace(id, entry_t {h, shape});
      by_hash_[h].push_back(id);
      return id;
    }

    bool known(std::uint16_t id) const {
      return id != 0 && by_id_.find(id) != by_id_.end();
    }

    /// 觀看端還保證留著這個形狀嗎（在最近用過的名單裡）？
    bool client_has(std::uint16_t id) const {
      return std::find(recent_.begin(), recent_.end(), id) != recent_.end();
    }

    /// 形狀完整送到（觀看端收到形狀算用過）。
    void note_shape_sent(std::uint16_t id) {
      touch(id);
    }

    /// 引用它的狀態送到（觀看端收到狀態也算用過）。
    void note_state_sent(std::uint16_t id) {
      touch(id);
    }

    std::size_t known_count() const {
      return by_id_.size();
    }
    std::size_t recent_count() const {
      return recent_.size();
    }

  private:
    struct entry_t {
      std::uint64_t hash = 0;
      shape_t shape;
    };

    void touch(std::uint16_t id) {
      if (!known(id)) {
        return;
      }
      recent_.erase(std::remove(recent_.begin(), recent_.end(), id), recent_.end());
      recent_.insert(recent_.begin(), id);
      if (recent_.size() > kCacheSize) {
        recent_.resize(kCacheSize);  // 最後一個（最久沒用過）掉出名單
      }
    }

    void erase_entry(std::uint16_t id) {
      const auto it = by_id_.find(id);
      if (it == by_id_.end()) {
        return;
      }
      if (const auto hit = by_hash_.find(it->second.hash); hit != by_hash_.end()) {
        auto &ids = hit->second;
        ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
        if (ids.empty()) {
          by_hash_.erase(hit);
        }
      }
      by_id_.erase(it);
    }

    shape_id_allocator_t allocator_;
    std::unordered_map<std::uint16_t, entry_t> by_id_;
    std::unordered_map<std::uint64_t, std::vector<std::uint16_t>> by_hash_;
    std::vector<std::uint16_t> recent_;  // index 0 = 最近用過的
  };

  /**
   * @brief 送出計畫：形狀先送完才送引用它的狀態；送失敗就停在原地，下一圈再送同一段，不可漏。
   *
   * 串流端（control 執行緒）每圈的用法：
   *   sender.set_current_shape(最新形狀）;
   *   sender.set_client_no_draw(最近一次 0x5517 是否為 1);
   *   while (sent < kMaxChunksPerTick && sender.next_chunk(chunk)) { 送成功才 sender.chunk_sent(chunk.length) }
   *   if (!sender.shape_chunk_due() &&
   *       (sender.state_due(state, id) || sender.position_resend_due(state, id, x, y, now_ms)))
   *     { 送狀態；成功才 sender.state_sent(state, id, x, y, now_ms) }
   * 形狀送到一半換了另一個形狀：set_current_shape() 把還沒送完的那一段丟掉（觀看端那份不完整的形狀不會被狀態引用），
   * 之後再切回來時因為內容還在註冊表裡、編號不變，從頭重送。
   * 重新連上時 reset()：快取清空、送出紀錄清空，下一個形狀從編號 1 重新送。
   *
   * 位置重送（補充協定）：觀看端目前沒有自己畫（最近一次 0x5517 是 0 或還沒收到）、狀態是 FREE、
   * 而且位置變了的時候，狀態訊息每 kPositionResendMs 最多重送一次（帶最新位置）——觀看端在按鍵放開、
   * 焦點回來的那一刻才切過去，要用新的位置放自己的指標。觀看端自己畫的期間仍然只在 state 或 shapeId 改變時送。
   * 這個重送不是切換：串流端不為它印 log、也不算進切換次數（切換以有效狀態的改變為準）。
   */
  class sender_t {
  public:
    void reset() {
      cache_.reset();
      current_shape_.reset();
      current_id_ = 0;
      pending_.reset();
      sent_state_.reset();
      sent_x_ = 0;
      sent_y_ = 0;
      have_sent_pos_ = false;
      last_state_sent_ms_ = 0;
      have_state_sent_time_ = false;
      client_no_draw_ = false;
    }

    /// 最近一次 0x5517 是否為「影像裡不要畫」（觀看端自己畫）；還沒收到時是 false。由 control 執行緒每圈從場次的原子旗標同步過來。
    void set_client_no_draw(bool no_draw_in_image) {
      client_no_draw_ = no_draw_in_image;
    }
    bool client_no_draw() const {
      return client_no_draw_;
    }

    void set_current_shape(const shape_t &shape) {
      if (!valid_shape(shape)) {
        return;
      }
      if (current_shape_ && *current_shape_ == shape) {
        return;
      }
      current_shape_ = shape;
      current_id_ = cache_.id_for(shape);
      if (pending_ && pending_->id != current_id_) {
        pending_.reset();  // 送到一半換形狀：未送完的段落作廢，不留半套
      }
    }

    bool has_current_shape() const {
      return current_shape_.has_value();
    }
    std::uint16_t current_id() const {
      return current_id_;
    }

    /// 還有形狀要送嗎（送到一半，或觀看端可能已淘汰、還沒重送）。
    bool shape_chunk_due() const {
      return pending_.has_value() ||
             (current_id_ != 0 && current_shape_.has_value() && !cache_.client_has(current_id_));
    }

    /// 下一段要送的形狀資料（data 指向 sender 內部的形狀，呼叫端送完之前不可再呼叫 set_current_shape／reset）。
    bool next_chunk(shape_chunk_t &out) {
      if (!pending_) {
        if (!current_shape_ || current_id_ == 0 || cache_.client_has(current_id_)) {
          return false;
        }
        pending_ = pending_t {current_id_, *current_shape_, 0};
      }
      auto &p = *pending_;
      const auto total = static_cast<std::uint32_t>(p.shape.bgra.size());
      if (p.offset >= total) {  // 理論上不會發生（送完就清了）
        cache_.note_shape_sent(p.id);
        pending_.reset();
        return false;
      }
      const auto len = static_cast<std::uint16_t>(std::min<std::uint32_t>(total - p.offset, kShapeChunkMax));
      out = shape_chunk_t {p.id, p.shape.width, p.shape.height, p.shape.hot_x, p.shape.hot_y, p.offset, len,
                           p.shape.bgra.data() + p.offset};
      return true;
    }

    /// 一段送成功才呼叫：推進起點；整份送完才算「觀看端收到形狀」（記為用過）。
    void chunk_sent(std::uint16_t length) {
      if (!pending_) {
        return;
      }
      pending_->offset += length;
      if (pending_->offset >= pending_->shape.bgra.size()) {
        cache_.note_shape_sent(pending_->id);
        pending_.reset();
      }
    }

    /// 狀態（或它引用的形狀編號）跟上次送成功的不一樣才要送。
    bool state_due(state_e state, std::uint16_t shape_id) const {
      return !sent_state_ || sent_state_->first != state || sent_state_->second != shape_id;
    }

    /**
     * @brief 位置重送判斷：觀看端還沒自己畫、狀態 FREE、state/shapeId 與上次送成功的一致、位置變了，
     *        且距上次狀態訊息送成功已滿 kPositionResendMs。
     * @details 還沒送過任何狀態時回 false（那由 state_due 負責首送）；位置沒變、還在間隔內、
     *          不是 FREE、觀看端已在自己畫（最近一次 0x5517 為 1）任一成立都不重送。
     */
    bool position_resend_due(state_e state, std::uint16_t shape_id, std::uint16_t x, std::uint16_t y, std::uint64_t now_ms) const {
      return !client_no_draw_ && state == state_e::free && sent_state_ &&
             sent_state_->first == state && sent_state_->second == shape_id && have_sent_pos_ &&
             (x != sent_x_ || y != sent_y_) && have_state_sent_time_ &&
             now_ms >= last_state_sent_ms_ && now_ms - last_state_sent_ms_ >= kPositionResendMs;
    }

    /// 一則狀態送成功才呼叫（首送、切換與位置重送都走這裡）：記下 state、shapeId、位置與時刻，之後的重送以此為準。
    void state_sent(state_e state, std::uint16_t shape_id, std::uint16_t x, std::uint16_t y, std::uint64_t now_ms) {
      sent_state_ = {state, shape_id};
      sent_x_ = x;
      sent_y_ = y;
      have_sent_pos_ = true;
      last_state_sent_ms_ = now_ms;
      have_state_sent_time_ = true;
      cache_.note_state_sent(shape_id);
    }

    const shape_cache_t &cache() const {
      return cache_;
    }

  private:
    struct pending_t {
      std::uint16_t id = 0;
      shape_t shape;
      std::uint32_t offset = 0;
    };

    shape_cache_t cache_;
    std::optional<shape_t> current_shape_;
    std::uint16_t current_id_ = 0;
    std::optional<pending_t> pending_;
    std::optional<std::pair<state_e, std::uint16_t>> sent_state_;
    std::uint16_t sent_x_ = 0;  // 上次狀態訊息帶的位置
    std::uint16_t sent_y_ = 0;
    bool have_sent_pos_ = false;
    std::uint64_t last_state_sent_ms_ = 0;  // 上次狀態訊息送成功的時刻（重送間隔從這裡算）
    bool have_state_sent_time_ = false;
    bool client_no_draw_ = false;  // 最近一次 0x5517 是否為 1（觀看端自己畫）
  };

  /// 一次取樣（Windows 由 platf::client_cursor_sample() 填，座標是螢幕像素）。
  struct sample_t {
    cursor_visibility::sample_e visibility = cursor_visibility::sample_e::unknown;
    bool pos_valid = false;
    int x = 0;  ///< 游標熱點位置（螢幕座標）
    int y = 0;
    bool clip_valid = false;  ///< GetClipCursor 的範圍（螢幕座標，right/bottom 不含）
    int clip_left = 0;
    int clip_top = 0;
    int clip_right = 0;
    int clip_bottom = 0;
    int screen_width = 0;   ///< 游標所在螢幕的寬（像素，判剪裁範圍用），0＝不知道
    int screen_height = 0;
    /// 位置大約落後真正的游標多久（毫秒）。Windows 直接問系統是 0；Linux 只有每張畫面讀一次平面位置。
    std::uint64_t pos_lag_ms = 0;
  };

  // 「被拉回去」與 CAPTURED 的門檻（毫秒／像素，規則見 tracker_t）。
  constexpr std::uint64_t kPullStaleMs = 10;         ///< 觀看端絕對座標超過這麼久沒更新才判
  constexpr double kPullDistancePx = 4.0;            ///< 主機游標離（夾進剪裁範圍後的）目標超過這麼多像素算一次
  constexpr int kPullConfirmSamples = 2;             ///< 連續這麼多次取樣都符合才算一次（快速移動時還在追目標，不誤判）
  // 手一直在動時絕對座標不會停下來，上面那條（要等座標停 kPullStaleMs）認不出來。座標是在注入的同一刻登記的，
  // 平常取樣時游標就在那裡，差不到幾個像素；差這麼多只可能是別人把它搬走了，不必等座標停。
  constexpr double kPullFarPx = 32.0;
  constexpr std::size_t kPullFarCount = 5;           ///< kPullWindowMs 內有這麼多次取樣差超過 kPullFarPx 就進 CAPTURED
  constexpr std::uint64_t kPullWindowMs = 1000;      ///< 這段時間內算次數
  constexpr std::size_t kPullTriggerCount = 3;       ///< 這麼多次就進 CAPTURED
  constexpr std::uint64_t kCapturedMinHoldMs = 2000; ///< CAPTURED 最少維持這麼久
  constexpr std::uint64_t kCapturedMaxHoldMs = 60000;
  constexpr std::uint64_t kCleanResetMs = 60000;     ///< 連續 FREE 這麼久沒事，下次被拉回去的維持時間歸零

  /**
   * @brief 狀態判斷：藏起來沿用 cursor_visibility::tracker_t 的遲滯；看得見時再判 FREE／CAPTURED。
   *
   * - 剪裁範圍（GetClipCursor）的寬或高小於螢幕的一半 → CAPTURED。
   * - 觀看端送來絕對座標後，超過 kPullStaleMs 沒更新、主機游標卻離那個位置（先夾進剪裁範圍）超過
   *   kPullDistancePx，而且不是正在往目標移動（距離沒有變小），連續 kPullConfirmSamples 次取樣都符合，
   *   算一次「被拉回去」；同一目標位置只算一次，要等新的絕對座標或游標回到目標附近才再算。
   *   快速移動（絕對座標一直來）與網路延遲抖動（主機游標還在往目標追、距離正在變小）都不算。
   *   kPullWindowMs 內 kPullTriggerCount 次 → CAPTURED。
   * - CAPTURED 最少維持 kCapturedMinHoldMs；每次因為被拉回去再進來，維持時間加倍、上限 kCapturedMaxHoldMs；
   *   連續 FREE kCleanResetMs 沒事就把加倍歸零。離開 FREE（藏起來、不知道、進 CAPTURED）時，
   *   上次的絕對座標作廢，要等觀看端重新送絕對座標才再判被拉回去（換模式回來時不會拿舊座標誤判）。
   */
  class tracker_t {
  public:
    /// 餵進一次取樣，回最終狀態（藏起來／不知道的優先序在 CAPTURED 之上，與線格式的說明相同）。
    state_e step(const sample_t &sample, std::uint64_t now_ms) {
      if (const auto changed = vis_tracker_.step(sample.visibility, now_ms)) {
        vis_state_ = changed;
      }
      const auto vis = vis_state_.value_or(cursor_visibility::state_e::unknown);

      bool clip_small = false;
      if (sample.clip_valid && sample.screen_width > 0 && sample.screen_height > 0) {
        const auto cw = static_cast<std::int64_t>(sample.clip_right) - sample.clip_left;
        const auto ch = static_cast<std::int64_t>(sample.clip_bottom) - sample.clip_top;
        if (cw > 0 && ch > 0 &&
            (cw * 2 < sample.screen_width || ch * 2 < sample.screen_height)) {
          clip_small = true;
        }
      }

      const bool in_hold = hold_until_ > now_ms && now_ms >= hold_since_;
      // 剪裁觸發的 CAPTURED 最少維持一段：上一段還沒走完就先算 CAPTURED（不偵測被拉回去）。
      const bool in_min_hold = captured_episode_ && now_ms >= captured_since_ &&
                               now_ms - captured_since_ < kCapturedMinHoldMs;
      state_e candidate;
      if (vis == cursor_visibility::state_e::hidden) {
        candidate = state_e::hidden;
      } else if (vis != cursor_visibility::state_e::shown) {
        candidate = state_e::unknown;
      } else if (clip_small || in_hold || in_min_hold) {
        candidate = state_e::captured;
      } else {
        candidate = state_e::free;
      }

      // 「被拉回去」：只在這一刻會是 FREE 時判（已經 CAPTURED／藏起來時不重複記帳）。
      double dist = 0.0;
      bool have_dist = false;
      if (candidate == state_e::free && sample.pos_valid && abs_valid_) {
        int ex = abs_x_;
        int ey = abs_y_;
        if (sample.clip_valid && sample.clip_right > sample.clip_left && sample.clip_bottom > sample.clip_top) {
          ex = std::clamp(ex, sample.clip_left, sample.clip_right - 1);
          ey = std::clamp(ey, sample.clip_top, sample.clip_bottom - 1);
        }
        dist = std::hypot(static_cast<double>(sample.x - ex), static_cast<double>(sample.y - ey));
        have_dist = true;
        const bool stale = now_ms >= abs_at_ && now_ms - abs_at_ >= kPullStaleMs + sample.pos_lag_ms;
        // 還在往目標移動（距離正在變小）＝絕對座標還在路上，不算被拉回去。
        const bool moved_toward = have_prev_dist_ && (sample.x != prev_x_ || sample.y != prev_y_) && dist < prev_dist_;
        if (dist <= kPullDistancePx) {
          pull_disarmed_ = false;  // 回到目標附近：同一個目標可以再算一次
        }
        // 正在朝目標移動（快速甩動時落後一截）不算：跟上一次取樣的位置比，離目標沒有更近才算
        const bool approaching = std::hypot(static_cast<double>(prev_x_ - ex), static_cast<double>(prev_y_ - ey)) > dist;
        if (dist >= kPullFarPx && abs_moving_ && !approaching && sample.pos_lag_ms == 0) {  // 位置本來就落後時，快速移動一定差很多
          far_times_.push_back(now_ms);
          while (!far_times_.empty() && now_ms >= far_times_.front() && now_ms - far_times_.front() > kPullWindowMs) {
            far_times_.pop_front();
          }
        }
        // 同一個座標停著不動只算一次（下面那條）：這裡只看座標還在更新的時候，否則主機旁的人動一下滑鼠就會誤判
        const bool far_hit = abs_moving_ && far_times_.size() >= kPullFarCount;
        const bool qualifies = stale && dist > kPullDistancePx && !moved_toward && !pull_disarmed_;
        if (far_hit || qualifies) {
          if (++pull_streak_ >= kPullConfirmSamples || far_hit) {
            pull_streak_ = 0;
            pull_disarmed_ = true;
            pull_times_.push_back(now_ms);
            while (!pull_times_.empty() && now_ms >= pull_times_.front() && now_ms - pull_times_.front() > kPullWindowMs) {
              pull_times_.pop_front();
            }
            if (far_hit || pull_times_.size() >= kPullTriggerCount) {
              pull_times_.clear();
              far_times_.clear();
              hold_since_ = now_ms;
              hold_until_ = now_ms + next_pull_hold_ms_;
              next_pull_hold_ms_ = std::min<std::uint64_t>(next_pull_hold_ms_ * 2, kCapturedMaxHoldMs);
              candidate = state_e::captured;  // 這一次是被拉回去觸發的
              abs_valid_ = false;             // 離開 FREE，舊座標作廢
            }
          }
        } else {
          pull_streak_ = 0;
        }
      } else {
        pull_streak_ = 0;
      }
      if (candidate != state_e::free) {
        abs_valid_ = false;
        far_times_.clear();
      }
      abs_moving_ = false;  // 下一次取樣前有新的絕對座標才再設回來

      // CAPTURED 最少維持：剪裁範圍變大或維持時間還沒走完都先留著（被拉回去觸發的靠 hold_until_，這裡補剪裁觸發的那段）。
      if (candidate == state_e::captured && !clip_small && !(hold_until_ > now_ms && now_ms >= hold_since_)) {
        if (captured_episode_ && now_ms >= captured_since_ && now_ms - captured_since_ < kCapturedMinHoldMs) {
          // 維持中，不降級
        } else {
          candidate = state_e::free;
          captured_episode_ = false;
        }
      }
      if (candidate == state_e::captured && !captured_episode_) {
        captured_episode_ = true;
        captured_since_ = now_ms;
      } else if (candidate != state_e::captured) {
        captured_episode_ = false;
      }

      // 連續 FREE 一段時間沒事：被拉回去的加倍歸零。
      if (candidate == state_e::free) {
        if (!free_stretch_ || now_ms < free_since_) {
          free_stretch_ = true;
          free_since_ = now_ms;
        } else if (now_ms - free_since_ >= kCleanResetMs) {
          next_pull_hold_ms_ = kCapturedMinHoldMs;
          pull_times_.clear();
          free_since_ = now_ms;
        }
      } else {
        free_stretch_ = false;
      }

      if (sample.pos_valid) {
        prev_x_ = sample.x;
        prev_y_ = sample.y;
        have_prev_dist_ = have_dist;
        prev_dist_ = dist;
      } else {
        have_prev_dist_ = false;
      }

      state_ = candidate;
      return candidate;
    }

    /// 觀看端送來絕對座標（主機螢幕像素）時呼叫；同一個目標之後可以再算一次被拉回去。
    void note_absolute(int x, int y, std::uint64_t now_ms) {
      abs_valid_ = true;
      abs_x_ = x;
      abs_y_ = y;
      abs_at_ = now_ms;
      abs_moving_ = true;
      pull_disarmed_ = false;
      pull_streak_ = 0;
    }

    bool absolute_valid() const {
      return abs_valid_;
    }
    std::uint64_t next_pull_hold_ms() const {
      return next_pull_hold_ms_;
    }
    std::uint64_t captured_until_ms() const {
      return hold_until_;
    }
    std::size_t pull_count_in_window() const {
      return pull_times_.size();
    }
    state_e state() const {
      return state_;
    }

  private:
    cursor_visibility::tracker_t vis_tracker_;
    std::optional<cursor_visibility::state_e> vis_state_;
    state_e state_ = state_e::unknown;

    bool abs_valid_ = false;
    int abs_x_ = 0;
    int abs_y_ = 0;
    std::uint64_t abs_at_ = 0;
    bool pull_disarmed_ = false;
    int pull_streak_ = 0;
    std::deque<std::uint64_t> pull_times_;
    std::deque<std::uint64_t> far_times_;
    bool abs_moving_ = false;

    bool have_prev_dist_ = false;
    int prev_x_ = 0;
    int prev_y_ = 0;
    double prev_dist_ = 0.0;

    std::uint64_t hold_since_ = 0;
    std::uint64_t hold_until_ = 0;
    std::uint64_t next_pull_hold_ms_ = kCapturedMinHoldMs;
    bool captured_episode_ = false;
    std::uint64_t captured_since_ = 0;
    bool free_stretch_ = false;
    std::uint64_t free_since_ = 0;
  };
}  // namespace client_cursor
