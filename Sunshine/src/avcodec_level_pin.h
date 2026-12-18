/**
 * @file src/avcodec_level_pin.h
 * @brief §SF-PARAMSETS-AVC：FFmpeg 的 *_nvenc（Linux 平面串流）在建立編碼器時就決定 level／tier。
 *
 * 為什麼要有：ABR 改碼率時 video.cpp 直接改 AVCodecContext 的 bit_rate／rc_max_rate／rc_buffer_size，
 * FFmpeg nvenc.c 的 reconfig_encoder() 在下一張送幀時看到變化，就用 resetEncoder=1、forceIDR=1 呼叫
 * nvEncReconfigureEncoder，帶的 encodeConfig 是建立時那一份——level 仍是 AUTOSELECT。驅動在 reset 時照新碼率
 * 重選 level／tier（Windows 實測：HEVC 4.1 從 26 Mbps 的 High tier 變成 18 Mbps 的 Main tier），下一張 IDR 的
 * VPS／SPS（AV1 是 sequence header）就跟場次開頭不同，Steam Frame 的 iris 這類硬體解碼器會卡住。
 * Windows 原生 NVENC 是建立後讀回實際的 SPS 再固定（nvenc_base.cpp 的 pin_level_for_reconfigure），FFmpeg 開啟後
 * 改私有選項進不了它內部的 encode_config，只能在 avcodec_open2 之前明確給 level 與 tier。
 *
 * 算法模仿驅動的自動選擇。對得上的 Windows 紀錄只有：同一個 HEVC 4.1 在 26 Mbps 是 High tier、18 Mbps 是 Main tier
 * （tier 跟著碼率、level 不動）；4320×2160@120 讀回 HEVC 6.1；VR 場次讀回 AV1 5.2 High。其他組合沒有實測：
 * 先找畫面大小、每秒樣本數放得下的最低 level，
 * 再看碼率——Main tier 放得下就用 Main，否則 High tier，都放不下才往上一級。碼率用整場可能設到的最大值，
 * 之後只往下調，所以 level／tier 一直成立。表格數字取自規格（與 FFmpeg 的 h265_profile_level.c、h264_levels.c、
 * av1_levels.c 相同）；level 值直接等於 NVENC 的列舉值（HEVC level_idc、H.264 level_idc、AV1 seq_level_idx）。
 *
 * 只依賴標準庫，單元測試在 tests/unit/test_avcodec_level_pin.cpp。
 */
#pragma once

#include <cmath>
#include <cstdint>

namespace avcodec_level_pin {

  enum class codec_e {
    h264,
    hevc,
    av1,
  };

  struct choice_t {
    bool ok = false;  ///< false＝規格內沒有放得下的 level，不固定（交回驅動自動選）
    int level = 0;  ///< HEVC／H.264 的 level_idc（30×level）、AV1 的 seq_level_idx
    int tier = 0;  ///< 0＝Main、1＝High（H.264 沒有 tier，永遠 0）
    int64_t max_kbps = 0;  ///< 這個 level／tier 容許的最高碼率（kbps）；超過時驅動可能拒絕 reconfigure
  };

  namespace detail {
    struct hevc_level_t {
      int level_idc;
      int64_t max_luma_ps;
      int64_t max_luma_sr;
      int64_t main_kbps;  ///< MaxBR（Main tier，CpbVclFactor 1000 → kbps）
      int64_t high_kbps;  ///< 0＝這個 level 沒有 High tier
    };

    // ITU-T H.265 Table A.8／A.9（Main、Main 10 的 CpbVclFactor＝1000，MaxBR 的單位剛好是 kbps）
    inline constexpr hevc_level_t k_hevc[] = {
      {30, 36864, 552960, 128, 0},
      {60, 122880, 3686400, 1500, 0},
      {63, 245760, 7372800, 3000, 0},
      {90, 552960, 16588800, 6000, 0},
      {93, 983040, 33177600, 10000, 0},
      {120, 2228224, 66846720, 12000, 30000},
      {123, 2228224, 133693440, 20000, 50000},
      {150, 8912896, 267386880, 25000, 100000},
      {153, 8912896, 534773760, 40000, 160000},
      {156, 8912896, 1069547520, 60000, 240000},
      {180, 35651584, 1069547520, 60000, 240000},
      {183, 35651584, 2139095040, 120000, 480000},
      {186, 35651584, 4278190080LL, 240000, 800000},
    };

    struct h264_level_t {
      int level_idc;
      int64_t max_mbps;  ///< 每秒巨集區塊數
      int64_t max_fs;  ///< 每張巨集區塊數
      int64_t max_br;  ///< MaxBR（單位 cpbBrVclFactor bits/s）
    };

    // ITU-T H.264 Table A-1（level 1b 略過：串流的解析度用不到）
    inline constexpr h264_level_t k_h264[] = {
      {10, 1485, 99, 64},
      {11, 3000, 396, 192},
      {12, 6000, 396, 384},
      {13, 11880, 396, 768},
      {20, 11880, 396, 2000},
      {21, 19800, 792, 4000},
      {22, 20250, 1620, 4000},
      {30, 40500, 1620, 10000},
      {31, 108000, 3600, 14000},
      {32, 216000, 5120, 20000},
      {40, 245760, 8192, 20000},
      {41, 245760, 8192, 50000},
      {42, 522240, 8704, 50000},
      {50, 589824, 22080, 135000},
      {51, 983040, 36864, 240000},
      {52, 2073600, 36864, 240000},
      {60, 4177920, 139264, 240000},
      {61, 8355840, 139264, 480000},
      {62, 16711680, 139264, 800000},
    };

    struct av1_level_t {
      int seq_level_idx;
      int64_t max_pic_size;
      int max_h;
      int max_v;
      int64_t max_display_rate;
      int64_t main_kbps;  ///< MainMbps×1000（Main profile 的 BitrateProfileFactor＝1）
      int64_t high_kbps;  ///< 0＝這個 level 沒有 High tier
    };

    // AV1 規格 Annex A.3（未定義的 level 不列）
    inline constexpr av1_level_t k_av1[] = {
      {0, 147456, 2048, 1152, 4423680, 1500, 0},
      {1, 278784, 2816, 1584, 8363520, 3000, 0},
      {4, 665856, 4352, 2448, 19975680, 6000, 0},
      {5, 1065024, 5504, 3096, 31950720, 10000, 0},
      {8, 2359296, 6144, 3456, 70778880, 12000, 30000},
      {9, 2359296, 6144, 3456, 141557760, 20000, 50000},
      {12, 8912896, 8192, 4352, 267386880, 30000, 100000},
      {13, 8912896, 8192, 4352, 534773760, 40000, 160000},
      {14, 8912896, 8192, 4352, 1069547520, 60000, 240000},
      {15, 8912896, 8192, 4352, 1069547520, 60000, 240000},
      {16, 35651584, 16384, 8704, 1069547520, 60000, 240000},
      {17, 35651584, 16384, 8704, 2139095040, 100000, 480000},
      {18, 35651584, 16384, 8704, 4278190080LL, 160000, 800000},
      {19, 35651584, 16384, 8704, 4278190080LL, 160000, 800000},
    };

    /// level 放得下的前提下挑 tier：Main 放得下用 Main，否則 High（有的話）
    inline bool pick_tier(int64_t kbps, int64_t main_kbps, int64_t high_kbps, choice_t &out) {
      if (kbps <= main_kbps) {
        out.tier = 0;
        out.max_kbps = main_kbps;
        return true;
      }
      if (high_kbps > 0 && kbps <= high_kbps) {
        out.tier = 1;
        out.max_kbps = high_kbps;
        return true;
      }
      return false;
    }
  }  // namespace detail

  /**
   * @param width/height 編碼尺寸
   * @param fps 編碼幀率（可帶小數；分數幀率用 framerateX100/100）
   * @param max_kbps 整場可能設到的最高碼率
   * @param h264_high444 H.264 是否 High 4:4:4（CpbBrVclFactor 4000，其餘 High 是 1250）
   */
  inline choice_t pick(codec_e codec, int width, int height, double fps, int64_t max_kbps, bool h264_high444 = false) {
    choice_t out;
    if (width <= 0 || height <= 0 || !(fps > 0.0) || max_kbps <= 0) {
      return out;
    }
    const int64_t pic = (int64_t) width * height;
    // 每秒樣本數往上取整：剛好壓線的 59.94 這類幀率不會被算成放得下
    const auto per_second = [fps](int64_t units) {
      return (int64_t) std::ceil((double) units * fps);
    };

    switch (codec) {
      case codec_e::hevc:
        for (const auto &l : detail::k_hevc) {
          // A.4.1：寬、高各自不可超過 sqrt(MaxLumaPs×8)
          if (pic > l.max_luma_ps || (int64_t) width * width > 8 * l.max_luma_ps || (int64_t) height * height > 8 * l.max_luma_ps) {
            continue;
          }
          if (per_second(pic) > l.max_luma_sr) {
            continue;
          }
          if (detail::pick_tier(max_kbps, l.main_kbps, l.high_kbps, out)) {
            out.ok = true;
            out.level = l.level_idc;
            return out;
          }
        }
        return choice_t {};
      case codec_e::h264:
        {
          const int64_t mbs = (int64_t) ((width + 15) / 16) * ((height + 15) / 16);
          const int64_t w_mbs = (width + 15) / 16;
          const int64_t h_mbs = (height + 15) / 16;
          const int64_t factor = h264_high444 ? 4000 : 1250;
          for (const auto &l : detail::k_h264) {
            if (mbs > l.max_fs || w_mbs * w_mbs > 8 * l.max_fs || h_mbs * h_mbs > 8 * l.max_fs) {
              continue;
            }
            if (per_second(mbs) > l.max_mbps) {
              continue;
            }
            const int64_t br_kbps = l.max_br * factor / 1000;
            if (max_kbps > br_kbps) {
              continue;
            }
            out.ok = true;
            out.level = l.level_idc;
            out.tier = 0;
            out.max_kbps = br_kbps;
            return out;
          }
          return choice_t {};
        }
      case codec_e::av1:
        for (const auto &l : detail::k_av1) {
          if (pic > l.max_pic_size || width > l.max_h || height > l.max_v) {
            continue;
          }
          if (per_second(pic) > l.max_display_rate) {
            continue;
          }
          if (detail::pick_tier(max_kbps, l.main_kbps, l.high_kbps, out)) {
            out.ok = true;
            out.level = l.seq_level_idx;
            return out;
          }
        }
        return choice_t {};
    }
    return out;
  }

  /// log 用：HEVC／H.264 的 level_idc → "5.1"；AV1 的 seq_level_idx → "5.2"
  inline void level_name(codec_e codec, int level, char (&buf)[8]) {
    int major = 0;
    int minor = 0;
    if (codec == codec_e::av1) {
      major = 2 + level / 4;
      minor = level % 4;
    } else {
      const int div = codec == codec_e::hevc ? 30 : 10;
      major = level / div;
      minor = codec == codec_e::hevc ? (level % 30) / 3 : level % 10;
    }
    buf[0] = (char) ('0' + major % 10);
    buf[1] = '.';
    buf[2] = (char) ('0' + minor % 10);
    buf[3] = 0;
  }

}  // namespace avcodec_level_pin
