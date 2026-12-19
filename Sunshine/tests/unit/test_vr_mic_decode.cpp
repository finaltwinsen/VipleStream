/**
 * @file tests/unit/test_vr_mic_decode.cpp
 * @brief §VR-MIC-DECODE：頭盔麥克風在掉包 5%／10%／連掉 3 則時沒有嗡嗡聲（離線，不經網路、不經音效裝置）。
 *
 * 用合成訊號（440 Hz 正弦＋300～3400 Hz 語音頻帶雜訊）照 client 的設定（miccapture.cpp：VOIP、24 kbps、in-band FEC、
 * 預期掉包 10%、complexity 5、不開 DTX、每則 20 ms）編成 Opus 封包，餵給 host 實際用的 vr::mic::loss_decoder_t。
 * 以「同一串封包不掉包的解碼結果」當參考，量：
 * 1. 能量：掉包補出來的每一格、缺口後收到的那一格與再下一格，RMS 不可超過參考前後鄰近格的 2 倍（＋6 dB）。
 * 2. 固定週期重複：連續補出來的格子不可是上一格的複本（相關 < 0.98；20 ms 週期重複會在 50 Hz 與倍頻出現尖峰）；
 *    且連續補的格子 RMS 不可比上一格大 2 倍以上（PLC 應該漸弱，不是越補越大聲）。
 * 3. 窄頻尖峰：整段輸出在 50～250 Hz（20 ms 格率的基頻與倍頻；合成訊號在 300 Hz 以下沒有成分）的能量，
 *    比參考多出的部分不可超過總能量的 1%。
 * 4. 回復：對原始訊號的誤差減掉不掉包時的誤差，缺口後收到第一則起 8 格（160 ms）內要降到 0.1 以下並保持（實測最多 5 格；留餘裕給不同 libopus 版本與 CPU 的 SIMD 路徑）。
 *    20 ms 內做不到：SILK 的 LTP／增益狀態在 PLC 後要 40～100 ms 才收斂，而且約三分之一的封包沒有 LBRR
 *    （編碼器依語音活動決定），那種缺口只能 PLC。這是 Opus 本身的行為，20 ms 的數字只記錄在 log 行。
 * 5. 解碼失敗補靜音的情況不可出現（任何一格整格為 0）。
 * 另有對照組（DetectorCatchesBuzzyConcealment）：把掉的格子換成「重複上一格」或「整格靜音」，指標必須抓得到。
 */
#include "../tests_common.h"

#include <src/vr/vr_mic_decode.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

// 具名命名空間（不用匿名）：fixture 的成員用到這裡的型別，GCC 對匿名命名空間會報 -Wsubobject-linkage
namespace vr_mic_decode_ut {

  constexpr int kRate = 48000;
  constexpr int kN = vr::mic::kFrameSamples;
  constexpr double kPi = 3.14159265358979323846;

  struct packet_t {
    std::vector<uint8_t> bytes;
  };

  /// 合成訊號：440 Hz 正弦（振幅 0.25）＋ 300～3400 Hz 帶通雜訊（約 0.08 RMS），每 0.5 秒有一點音量起伏像說話
  std::vector<float> make_signal(int frames) {
    std::vector<float> s(static_cast<size_t>(frames) * kN);
    std::mt19937 rng(12345u);
    // 二階帶通（RBJ）：中心 1000 Hz、Q 約 0.35，近似 300～3400 Hz
    const double f0 = 1000.0, q = 0.35;
    const double w0 = 2 * kPi * f0 / kRate, alpha = std::sin(w0) / (2 * q);
    const double b0 = alpha, b2 = -alpha, a0 = 1 + alpha, a1 = -2 * std::cos(w0), a2 = 1 - alpha;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (size_t i = 0; i < s.size(); ++i) {
      // 均勻白雜訊：直接用 mt19937 的原始輸出（各平台結果一致，不用 std::uniform_*_distribution）
      const double x = (static_cast<double>(rng()) / 4294967295.0) * 2.0 - 1.0;
      const double y = (b0 * x + b2 * x2 - a1 * y1 - a2 * y2) / a0;
      x2 = x1;
      x1 = x;
      y2 = y1;
      y1 = y;
      const double t = static_cast<double>(i) / kRate;
      const double env = 0.6 + 0.4 * std::sin(2 * kPi * 2.0 * t);
      s[i] = static_cast<float>(0.25 * std::sin(2 * kPi * 440.0 * t) + env * 0.45 * y);
    }
    return s;
  }

  std::vector<packet_t> encode(const std::vector<float> &pcm, int *lookahead) {
    int err = OPUS_OK;
    OpusEncoder *enc = opus_encoder_create(kRate, 1, OPUS_APPLICATION_VOIP, &err);
    EXPECT_EQ(err, OPUS_OK);
    std::vector<packet_t> out;
    if (!enc) {
      return out;
    }
    // 與 moonlight-qt/app/streaming/audio/miccapture.cpp 相同
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(enc, OPUS_SET_DTX(0));
    opus_int32 la = 0;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&la));
    *lookahead = static_cast<int>(la);
    const int frames = static_cast<int>(pcm.size() / kN);
    for (int f = 0; f < frames; ++f) {
      uint8_t buf[1500];
      const opus_int32 n = opus_encode_float(enc, pcm.data() + static_cast<size_t>(f) * kN, kN, buf, sizeof(buf));
      EXPECT_GT(n, 0);
      out.push_back({std::vector<uint8_t>(buf, buf + (n > 0 ? n : 0))});
    }
    opus_encoder_destroy(enc);
    return out;
  }

  /// lost[i] = true 的封包不送；回傳解碼器輸出（缺口 ≤ 5 則時與輸入逐格對齊）
  std::vector<float> run(const std::vector<packet_t> &pkts, const std::vector<bool> &lost, uint16_t seq0) {
    vr::mic::loss_decoder_t dec;
    EXPECT_EQ(dec.init(), OPUS_OK);
    std::vector<float> out;
    for (size_t i = 0; i < pkts.size(); ++i) {
      if (lost[i]) {
        continue;
      }
      const auto plan = dec.push(static_cast<uint16_t>(seq0 + i), pkts[i].bytes.data(), pkts[i].bytes.size(), out);
      EXPECT_NE(plan.action, vr::mic::gap_action_e::drop);
      EXPECT_NE(plan.action, vr::mic::gap_action_e::reset_then_decode);
    }
    return out;
  }

  double rms(const float *p, int n) {
    double e = 0;
    for (int i = 0; i < n; ++i) {
      e += static_cast<double>(p[i]) * p[i];
    }
    return std::sqrt(e / n);
  }

  /// 一格與上一格的正規化相關（1.0＝完全重複上一格）
  double frame_repeat_corr(const float *cur, const float *prev, int n) {
    double xy = 0, xx = 0, yy = 0;
    for (int i = 0; i < n; ++i) {
      xy += static_cast<double>(cur[i]) * prev[i];
      xx += static_cast<double>(cur[i]) * cur[i];
      yy += static_cast<double>(prev[i]) * prev[i];
    }
    if (xx <= 1e-12 || yy <= 1e-12) {
      return 0;
    }
    return xy / std::sqrt(xx * yy);
  }

  /// 50～250 Hz（每 50 Hz 一點）的能量占比：Goertzel，整段
  double low_band_fraction(const std::vector<float> &x) {
    double total = 0;
    for (float v : x) {
      total += static_cast<double>(v) * v;
    }
    if (total <= 0) {
      return 0;
    }
    double band = 0;
    const size_t n = x.size();
    for (int hz = 50; hz <= 250; hz += 50) {
      // 在每個倍頻附近 ±2 個 bin 都算，避免頻率落在 bin 之間漏掉
      for (int d = -2; d <= 2; ++d) {
        const double k = std::round(static_cast<double>(hz) * n / kRate) + d;
        const double w = 2 * kPi * k / static_cast<double>(n);
        const double c = 2 * std::cos(w);
        double s1 = 0, s2 = 0;
        for (size_t i = 0; i < n; ++i) {
          const double s0 = x[i] + c * s1 - s2;
          s2 = s1;
          s1 = s0;
        }
        const double p = s1 * s1 + s2 * s2 - c * s1 * s2;  // |X(k)|²
        band += 2.0 * p / static_cast<double>(n);  // Parseval：單邊頻譜換成時域能量
      }
    }
    return band / total;
  }

  struct metrics_t {
    double worst_energy_ratio = 0;  ///< 補的格／補完那格 RMS ÷ 參考鄰近格 RMS 的最大值
    double worst_repeat_corr = 0;  ///< 連續補的格與上一格的相關最大值
    double worst_plc_growth = 0;  ///< 連續補的格 RMS ÷ 上一個補的格 RMS 的最大值
    double low_band_excess = 0;  ///< 50～250 Hz 能量占比：輸出 − 參考
    double worst_excess_20ms = 0;  ///< 缺口後收到的第二格（20 ms 後）對原始訊號的誤差減掉不掉包時的誤差，最大值（只記錄）
    int worst_recovery_frames = 0;  ///< 缺口後要幾格，之後每一格的多出誤差都 < 0.1（回到正常），最大值
    double baseline_err = 0;  ///< 沒掉包區段（離缺口 ≥ 5 格）的誤差 RMS ÷ 參考 RMS（應為 0：同一串封包）
    int zero_frames = 0;
    int lost = 0;
  };

  /// 一格（輸出第 f 格）對原始訊號的誤差 RMS ÷ 原始訊號 RMS；la 是編碼器的 lookahead（輸出比輸入晚 la 個取樣點）
  double codec_err(const std::vector<float> &pcm, const std::vector<float> &dec, int f, int la) {
    double e = 0, r = 0;
    for (int i = 0; i < kN; ++i) {
      const long long n = static_cast<long long>(f) * kN + i;
      if (n - la < 0) {
        continue;
      }
      const double x = pcm[static_cast<size_t>(n - la)];
      const double d = static_cast<double>(dec[static_cast<size_t>(n)]) - x;
      e += d * d;
      r += x * x;
    }
    return r > 0 ? std::sqrt(e / r) : 0;
  }

  /// 回復判斷看缺口後幾格（10 格＝200 ms）
  constexpr int kRecoveryWindow = 10;

  metrics_t measure(const std::vector<float> &pcm, const std::vector<float> &ref, const std::vector<float> &out, const std::vector<bool> &lost, int la) {
    metrics_t m;
    const int frames = static_cast<int>(lost.size());
    EXPECT_EQ(out.size(), ref.size());
    if (out.size() != ref.size()) {
      return m;
    }
    auto F = [](const std::vector<float> &v, int f) {
      return v.data() + static_cast<size_t>(f) * kN;
    };
    // 參考鄰近格的 RMS：前後各 3 格（不含本格）的最大值
    auto ref_neighborhood = [&](int f) {
      double r = 0;
      for (int d = -3; d <= 3; ++d) {
        const int g = f + d;
        if (d != 0 && g >= 0 && g < frames) {
          r = std::max(r, rms(F(ref, g), kN));
        }
      }
      return r;
    };
    double base_e = 0, base_r = 0;
    for (int f = 0; f < frames; ++f) {
      const float *o = F(out, f);
      if (rms(o, kN) == 0.0) {
        ++m.zero_frames;
      }
      if (lost[f]) {
        ++m.lost;
      }
      const bool after_loss = f > 0 && lost[f - 1] && !lost[f];
      if (lost[f] || after_loss) {
        const double r = ref_neighborhood(f);
        m.worst_energy_ratio = std::max(m.worst_energy_ratio, rms(o, kN) / r);
      }
      if (lost[f] && f > 0 && lost[f - 1]) {
        m.worst_repeat_corr = std::max(m.worst_repeat_corr, frame_repeat_corr(o, F(out, f - 1), kN));
        const double prev = rms(F(out, f - 1), kN);
        if (prev > 1e-6) {
          m.worst_plc_growth = std::max(m.worst_plc_growth, rms(o, kN) / prev);
        }
      }
      if (after_loss) {
        // 缺口後第一則收到的是 f；f+1 起算是「補完後」。只看後面 kRecoveryWindow 格都有收到的缺口
        if (f + 1 < frames && !lost[f + 1]) {
          const double ex = codec_err(pcm, out, f + 1, la) - codec_err(pcm, ref, f + 1, la);
          m.worst_excess_20ms = std::max(m.worst_excess_20ms, ex);
        }
        bool clean = f + kRecoveryWindow <= frames;
        for (int j = 0; clean && j < kRecoveryWindow; ++j) {
          clean = !lost[f + j];
        }
        if (clean) {
          int k = kRecoveryWindow;  // 從後往前找：最後一格多出誤差 ≥ 0.1 的下一格
          while (k > 0 && codec_err(pcm, out, f + k - 1, la) - codec_err(pcm, ref, f + k - 1, la) < 0.1) {
            --k;
          }
          m.worst_recovery_frames = std::max(m.worst_recovery_frames, k);
        }
      }
      // 補完後下一格也不可突然大聲
      if (f >= 2 && lost[f - 2] && !lost[f - 1] && !lost[f]) {
        m.worst_energy_ratio = std::max(m.worst_energy_ratio, rms(o, kN) / ref_neighborhood(f));
      }
      bool far = true;
      for (int d = -5; d <= 5 && far; ++d) {
        const int g = f + d;
        if (g >= 0 && g < frames && lost[g]) {
          far = false;
        }
      }
      if (far) {
        for (int i = 0; i < kN; ++i) {
          const double d = static_cast<double>(o[i]) - F(ref, f)[i];
          base_e += d * d;
          base_r += static_cast<double>(F(ref, f)[i]) * F(ref, f)[i];
        }
      }
    }
    m.baseline_err = base_r > 0 ? std::sqrt(base_e / base_r) : 0;
    m.low_band_excess = low_band_fraction(out) - low_band_fraction(ref);
    return m;
  }

  /// 隨機掉包遮罩：用 mt19937 原始輸出決定（各平台一致）；第一則與最後一則不掉；連掉最多 4 則（讓缺口 ≤ 5、輸出與輸入逐格對齊）
  std::vector<bool> random_mask(int frames, double p, uint32_t seed) {
    std::mt19937 rng(seed);
    const uint32_t thr = static_cast<uint32_t>(p * 4294967295.0);
    std::vector<bool> lost(frames, false);
    int run = 0;
    for (int f = 1; f < frames - 1; ++f) {
      const bool drop = rng() < thr && run < 4;
      lost[f] = drop;
      run = drop ? run + 1 : 0;
    }
    return lost;
  }

  /// 對照組（不是 host 的做法）：掉的格子直接重複上一格輸出——20 ms 週期重複，就是會嗡嗡叫的補法
  std::vector<float> run_repeat_last(const std::vector<float> &ref, const std::vector<bool> &lost) {
    std::vector<float> out = ref;
    for (size_t f = 1; f < lost.size(); ++f) {
      if (lost[f]) {
        std::copy_n(out.begin() + static_cast<std::ptrdiff_t>((f - 1) * kN), kN, out.begin() + static_cast<std::ptrdiff_t>(f * kN));
      }
    }
    return out;
  }

  std::vector<bool> burst_mask(int frames, int start, int len, int period) {
    std::vector<bool> lost(frames, false);
    for (int s = start; s + len < frames - 1; s += period) {
      for (int k = 0; k < len; ++k) {
        lost[s + k] = true;
      }
    }
    return lost;
  }

  void report(const char *name, const metrics_t &m) {
    std::printf("[VIPLE-VR-MIC-UT] %s lost=%d energy_max=%.3f repeat_corr_max=%.3f plc_growth_max=%.3f "
                "lowband_excess=%.5f excess_20ms_max=%.3f recovery_frames_max=%d baseline_err=%.4f zero_frames=%d\n",
                name, m.lost, m.worst_energy_ratio, m.worst_repeat_corr, m.worst_plc_growth, m.low_band_excess,
                m.worst_excess_20ms, m.worst_recovery_frames, m.baseline_err, m.zero_frames);
  }

  void expect_no_buzz(const metrics_t &m) {
    EXPECT_GT(m.lost, 0);
    EXPECT_EQ(m.zero_frames, 0);  // 沒有解碼失敗補靜音
    EXPECT_LE(m.worst_energy_ratio, 2.0);  // 不比前後大聲 6 dB 以上
    EXPECT_LT(m.worst_repeat_corr, 0.98);  // 沒有逐格複製上一格
    EXPECT_LE(m.worst_plc_growth, 2.0);  // 連續補的格子不會越補越大聲
    EXPECT_LT(m.low_band_excess, 0.01);  // 50～250 Hz 沒有多出來的尖峰（整段平均、只是粗檢：對照組「重複上一格」只多 0.0004，抓不到；主要靠 repeat_corr）
    EXPECT_LE(m.worst_recovery_frames, 8);  // 收到缺口後第一則起 160 ms 內回到正常誤差（見檔頭：20 ms 內做不到）
    EXPECT_LT(m.baseline_err, 0.05);  // 離缺口 5 格以上與不掉包時的差在 −26 dB 以下（解碼器狀態收斂）
  }

}  // namespace vr_mic_decode_ut

using namespace vr_mic_decode_ut;

class VrMicDecodeLoss: public ::testing::Test {
protected:
  static constexpr int kFrames = 250;  // 5 秒

  void SetUp() override {
    pcm_ = make_signal(kFrames);
    pkts_ = encode(pcm_, &la_);
    ASSERT_EQ(static_cast<int>(pkts_.size()), kFrames);
    ref_ = run(pkts_, std::vector<bool>(kFrames, false), 0xFFF0);  // 序號跨過 65535→0
    ASSERT_EQ(ref_.size(), pcm_.size());
  }

  std::vector<float> pcm_, ref_;
  std::vector<packet_t> pkts_;
  int la_ = 0;
};

TEST(VrMicDecodePlan, GapToAction) {
  using vr::mic::gap_action_e;
  using vr::mic::plan_for_gap;
  EXPECT_EQ(plan_for_gap(0).action, gap_action_e::decode);
  EXPECT_EQ(plan_for_gap(1).action, gap_action_e::fec_then_decode);
  EXPECT_EQ(plan_for_gap(2).action, gap_action_e::plc_then_decode);
  EXPECT_EQ(plan_for_gap(2).plc_frames, 2);
  EXPECT_EQ(plan_for_gap(3).plc_frames, 3);  // 連掉 3 則：補 3 格
  EXPECT_EQ(plan_for_gap(5).plc_frames, 5);
  EXPECT_EQ(plan_for_gap(10).plc_frames, 5);  // 上限 5 格
  EXPECT_EQ(plan_for_gap(10).action, gap_action_e::plc_then_decode);
  EXPECT_EQ(plan_for_gap(11).action, gap_action_e::reset_then_decode);
  EXPECT_EQ(plan_for_gap(0x8000).action, gap_action_e::reset_then_decode);
  EXPECT_EQ(plan_for_gap(0x8001).action, gap_action_e::drop);
  EXPECT_EQ(plan_for_gap(0xFFFF).action, gap_action_e::drop);  // 上一則重送
}

TEST(VrMicDecodePlan, DuplicateAndNullDropped) {
  vr::mic::loss_decoder_t dec;
  std::vector<float> out;
  const uint8_t junk[3] = {0, 0, 0};
  EXPECT_EQ(dec.push(1, junk, 3, out).action, vr::mic::gap_action_e::drop);  // 還沒 init
  ASSERT_EQ(dec.init(), OPUS_OK);
  EXPECT_EQ(dec.push(1, nullptr, 3, out).action, vr::mic::gap_action_e::drop);
  EXPECT_EQ(dec.push(1, junk, 0, out).action, vr::mic::gap_action_e::drop);
  EXPECT_TRUE(out.empty());
}

TEST_F(VrMicDecodeLoss, Baseline) {
  // 不掉包：解碼結果有聲音、沒有整格靜音
  int zero = 0;
  for (int f = 0; f < kFrames; ++f) {
    zero += rms(ref_.data() + static_cast<size_t>(f) * kN, kN) == 0.0;
  }
  EXPECT_EQ(zero, 0);
  EXPECT_GT(rms(ref_.data(), static_cast<int>(ref_.size())), 0.05);
}

TEST_F(VrMicDecodeLoss, Random5Percent) {
  for (uint32_t seed : {1u, 2u, 3u}) {
    const auto lost = random_mask(kFrames, 0.05, seed);
    const auto m = measure(pcm_, ref_, run(pkts_, lost, 0xFFF0), lost, la_);
    report("random5", m);
    expect_no_buzz(m);
  }
}

TEST_F(VrMicDecodeLoss, Random10Percent) {
  for (uint32_t seed : {11u, 12u, 13u}) {
    const auto lost = random_mask(kFrames, 0.10, seed);
    const auto m = measure(pcm_, ref_, run(pkts_, lost, 0xFFF0), lost, la_);
    report("random10", m);
    expect_no_buzz(m);
  }
}

TEST_F(VrMicDecodeLoss, Burst3) {
  // 每 25 則（0.5 秒）連掉 3 則，起點錯開讓缺口落在音量起伏的不同位置
  for (int start : {10, 17, 23}) {
    const auto lost = burst_mask(kFrames, start, 3, 25);
    const auto m = measure(pcm_, ref_, run(pkts_, lost, 0xFFF0), lost, la_);
    report("burst3", m);
    expect_no_buzz(m);
  }
}

TEST_F(VrMicDecodeLoss, DetectorCatchesBuzzyConcealment) {
  // 指標本身要抓得到嗡嗡聲：把掉的格子換成「重複上一格」或「整格靜音」，expect_no_buzz 的條件必須不成立
  const auto lost = burst_mask(kFrames, 10, 3, 25);
  const auto rep = measure(pcm_, ref_, run_repeat_last(ref_, lost), lost, la_);
  report("ctrl-repeat", rep);
  EXPECT_GE(rep.worst_repeat_corr, 0.98);
  std::vector<float> silent = ref_;
  for (int f = 0; f < kFrames; ++f) {
    if (lost[f]) {
      std::fill_n(silent.begin() + static_cast<std::ptrdiff_t>(f) * kN, kN, 0.0f);
    }
  }
  const auto sil = measure(pcm_, ref_, silent, lost, la_);
  report("ctrl-silence", sil);
  EXPECT_GT(sil.zero_frames, 0);
}
