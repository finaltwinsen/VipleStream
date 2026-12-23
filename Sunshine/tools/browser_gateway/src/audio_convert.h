/**
 * @file audio_convert.h
 * @brief 主機的 Opus → 不必有解碼器就能放的格式，給沒有 AudioDecoder 的瀏覽器（Safari 26 以前）。
 */
#pragma once

#include "adpcm.h"
#include "util.h"

#include <memory>

struct OpusDecoder;

namespace gw {
  class audio_convert_t {
  public:
    audio_convert_t();

    /// 解碼器開得起來才能用；不行就照送 Opus，頁面會自己說沒有聲音
    explicit operator bool() const {
      return static_cast<bool>(decoder);
    }

    /// 進來是 §5.2 的聲音封包（type 2），出去是 type 4：標頭的序號與時間不變，頁面補空檔、調水位的規則就完全一樣。解不開回空的
    shared_bytes_t convert(const bytes_t &packet);

  private:
    struct closer_t {
      void operator()(OpusDecoder *d) const;
    };

    std::unique_ptr<OpusDecoder, closer_t> decoder;
    adpcm::encoder_t encoder;
  };
}  // namespace gw
