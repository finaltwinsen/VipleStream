/**
 * @file audio_convert.cpp
 */
#include "audio_convert.h"

#include "backend.h"

#include <opus/opus.h>

namespace gw {
  namespace {
    constexpr int sample_rate = 48000;
    constexpr int max_frames = sample_rate / 1000 * 120;  // Opus 一個封包最長 120 毫秒
  }  // namespace

  void audio_convert_t::closer_t::operator()(OpusDecoder *d) const {
    opus_decoder_destroy(d);
  }

  audio_convert_t::audio_convert_t() {
    int error = OPUS_OK;
    decoder.reset(opus_decoder_create(sample_rate, 2, &error));
    if (error != OPUS_OK) {
      decoder.reset();
    }
  }

  shared_bytes_t audio_convert_t::convert(const bytes_t &packet) {
    if (!decoder || packet.size() <= audio_header_size) {
      return nullptr;
    }
    std::array<int16_t, max_frames * 2> pcm;
    const int frames = opus_decode(decoder.get(), packet.data() + audio_header_size, static_cast<opus_int32>(packet.size() - audio_header_size), pcm.data(), max_frames, 0);
    if (frames <= 0) {
      return nullptr;
    }
    auto out = std::make_shared<bytes_t>(audio_header_size + adpcm::header_size + static_cast<size_t>(frames));
    std::copy_n(packet.begin(), audio_header_size, out->begin());
    (*out)[0] = 4;
    encoder.encode(pcm.data(), static_cast<size_t>(frames), out->data() + audio_header_size);
    return out;
  }
}  // namespace gw
