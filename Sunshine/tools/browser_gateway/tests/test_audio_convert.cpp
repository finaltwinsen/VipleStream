// 聲音轉成不必有 Opus 解碼器就能放的格式（docs/specs/browser_streaming.md §5.2 type 4）。
// 解碼的那一半在瀏覽器（adpcm.js）：這裡把封包與正確答案寫成檔案，test_browser_logic.mjs 拿去對。
#include "audio_convert.h"
#include "backend.h"
#include "check.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <opus/opus.h>
#include <vector>

using namespace gw;

namespace {
  constexpr int frame = 480;

  /// 照瀏覽器的做法解：每包的狀態只看自己的標頭
  std::vector<int16_t> decode(const uint8_t *d, size_t frames) {
    std::vector<int16_t> out(frames * 2);
    for (size_t ch = 0; ch < 2; ++ch) {
      const auto *h = d + ch * 4;
      adpcm::channel_t c {static_cast<int16_t>(h[0] | h[1] << 8), h[2]};
      for (size_t i = 0; i < frames; ++i) {
        c.apply(d[adpcm::header_size + i] >> (ch * 4) & 15);
        out[i * 2 + ch] = static_cast<int16_t>(c.value);
      }
    }
    return out;
  }

  int16_t tone(int n, int ch) {
    const double t = n / 48000.0;
    return static_cast<int16_t>(ch == 0 ? 9000 * std::sin(2 * std::numbers::pi * 440 * t) : 6000 * std::sin(2 * std::numbers::pi * 1200 * t));
  }
}  // namespace

int main(int argc, char **argv) {
  const std::filesystem::path dir = argc > 1 ? argv[1] : ".";
  std::ofstream packets(dir / "adpcm_packets.bin", std::ios::binary);
  std::ofstream answers(dir / "adpcm_answers.bin", std::ios::binary);

  // ADPCM 本身：聲道不混、夠像，含最大音量的方波（會夾住）
  {
    adpcm::encoder_t encoder;
    double signal[2] {};
    double noise[2] {};
    for (int f = 0; f < 60; ++f) {
      std::vector<int16_t> pcm(frame * 2);
      const bool loud = f >= 50;
      for (int i = 0; i < frame; ++i) {
        for (int ch = 0; ch < 2; ++ch) {
          pcm[i * 2 + ch] = loud ? ((i / 60) % 2 ? 32767 : -32768) : tone(f * frame + i, ch);
        }
      }
      std::vector<uint8_t> out(adpcm::header_size + frame);
      encoder.encode(pcm.data(), frame, out.data());
      const auto back = decode(out.data(), frame);
      packets.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
      answers.write(reinterpret_cast<const char *>(back.data()), static_cast<std::streamsize>(back.size() * 2));
      if (f < 2 || loud) {
        continue;
      }
      for (size_t i = 0; i < pcm.size(); ++i) {
        const double e = pcm[i] - back[i];
        signal[i % 2] += double(pcm[i]) * pcm[i];
        noise[i % 2] += e * e;
      }
    }
    CHECK(10 * std::log10(signal[0] / noise[0]) > 35);
    CHECK(10 * std::log10(signal[1] / noise[1]) > 30);
  }

  // 整條：server 那種 Opus 封包進去，出來的標頭要一樣、長度要對、聽起來要是同一個音
  {
    int error = 0;
    auto *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    CHECK(error == OPUS_OK);
    audio_convert_t convert;
    CHECK(static_cast<bool>(convert));
    double energy = 0;
    for (int f = 0; f < 50; ++f) {
      std::vector<int16_t> pcm(frame * 2);
      for (int i = 0; i < frame; ++i) {
        pcm[i * 2] = tone(f * frame + i, 0);
        pcm[i * 2 + 1] = 0;
      }
      bytes_t in(audio_header_size + 1200);
      for (size_t i = 0; i < audio_header_size; ++i) {
        in[i] = static_cast<uint8_t>(i == 0 ? 2 : i == 1 ? 0 : f + i);
      }
      const int n = opus_encode(enc, pcm.data(), frame, in.data() + audio_header_size, 1200);
      CHECK(n > 0);
      in.resize(audio_header_size + static_cast<size_t>(n));
      const auto out = convert.convert(in);
      CHECK(out && out->size() == audio_header_size + adpcm::header_size + frame);
      CHECK((*out)[0] == 4 && std::equal(in.begin() + 1, in.begin() + audio_header_size, out->begin() + 1));
      if (f < 5) {
        continue;
      }
      const auto back = decode(out->data() + audio_header_size, frame);
      for (int i = 0; i < frame; ++i) {
        energy += double(back[i * 2]) * back[i * 2];
        CHECK(std::abs(back[i * 2 + 1]) < 500);
      }
    }
    const double rms = std::sqrt(energy / (45 * frame));
    CHECK(rms > 5500 && rms < 7200);  // 9000 / √2
    opus_encoder_destroy(enc);

    // 壞的與空的不可以當掉，也不影響後面
    CHECK(!convert.convert({}));
    CHECK(!convert.convert(bytes_t(audio_header_size)));
    CHECK(!convert.convert({2, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff}));
    CHECK(convert.convert({2, 0, 0, 0, 0, 0, 0, 0, 0xfc, 0xff, 0xfe}));  // Opus 的靜音封包
  }
  return report("audio_convert");
}
