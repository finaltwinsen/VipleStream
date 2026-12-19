/**
 * @file src/param_set_keep.h
 * @brief §SF-PARAMSETS-HRD：FFmpeg 的 *_nvenc 改碼率之後，讓 IDR 的 VPS／SPS 維持跟場次開頭同一份。
 *
 * 為什麼要有：avcodec_level_pin.h 固定了 level／tier，但 FFmpeg 的 nvenc 在 CBR 下會把 HRD（碼率與緩衝大小）寫進 VPS／SPS，
 * 每次 ABR 改碼率那兩個數字就跟著變（2026-12-19 用 server 連結的同一份 FFmpeg 實測：HEVC／H.264 都只剩 HRD 欄位不同）。
 * 解碼用不到 HRD，但解碼器多半以「SPS 位元組有沒有變」判斷要不要重建，所以每次調碼率 client 都可能多頓一下。
 * 這裡記住第一張 IDR 的 VPS／SPS，之後的 IDR 若 profile／tier／level 相同，就要求送出端換回第一份。
 *
 * 同一次實測：換回之後 HEVC／H.264 各 270 張（含降碼與回升）用 ffmpeg -xerror 全部解得開；SEI 裡依賴 SPS 的欄位長度沒有變。
 * 留下來的是第一張 IDR 的 HRD，之後碼率往上調時宣告值會比實際低；解碼不看它。
 *
 * 前提由呼叫端保證：同一個編碼器、解析度與格式不變；就地改幀率時要 reset()（VUI 的時間欄位會變）。
 * 開頭的 profile／tier／level 不同時不替換，改記新的那一份。AV1 的 sequence header 沒有碼率，不需要處理。
 *
 * 只依賴標準庫，單元測試在 tests/unit/test_param_set_keep.cpp。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace param_set_keep {

  /// {這一張裡的 NAL, 要換成的 NAL}，都不含起始碼
  using swap_t = std::pair<std::string, std::string>;

  class keeper_t {
  public:
    void reset() {
      vps.clear();
      sps.clear();
    }

    /// 傳入一張 IDR 的 Annex B 位元流，回傳要換掉的 NAL（不用換就是空的）
    std::vector<swap_t> on_idr(std::string_view au, bool hevc) {
      std::string_view new_vps;
      std::string_view new_sps;
      find(au, hevc, new_vps, new_sps);
      std::vector<swap_t> out;
      if (new_sps.empty() || (hevc && new_vps.empty())) {
        return out;
      }
      if (sps.empty() || !same_head(new_sps, sps, hevc ? hevc_head : h264_head) || (hevc && !same_head(new_vps, vps, hevc_head))) {
        vps = new_vps;
        sps = new_sps;
        return out;
      }
      if (hevc && new_vps != vps) {
        out.emplace_back(std::string {new_vps}, vps);
      }
      if (new_sps != sps) {
        out.emplace_back(std::string {new_sps}, sps);
      }
      return out;
    }

  private:
    // 蓋過 profile_tier_level 的前段：H.264 是 NAL 標頭＋profile／constraint／level 4 個位元組；
    // HEVC 的 VPS／SPS 含防競爭位元組最多落在前 22 個位元組（level 之後是 HRD 以外的固定欄位，相同設定下也一定相同）
    static constexpr std::size_t h264_head = 4;
    static constexpr std::size_t hevc_head = 22;

    static bool same_head(std::string_view a, std::string_view b, std::size_t n) {
      return a.size() >= n && b.size() >= n && a.substr(0, n) == b.substr(0, n);
    }

    static void find(std::string_view au, bool hevc, std::string_view &vps_out, std::string_view &sps_out) {
      constexpr std::string_view start {"\0\0\1", 3};
      std::size_t pos = au.find(start);
      while (pos != std::string_view::npos) {
        const std::size_t begin = pos + start.size();
        if (begin >= au.size()) {
          return;
        }
        const auto head = (std::uint8_t) au[begin];
        const int type = hevc ? (head >> 1) & 0x3F : head & 0x1F;
        if (hevc ? type < 32 : (type >= 1 && type <= 5)) {
          return;  // 到影像資料了，參數集一定在前面；不必掃整張
        }
        const std::size_t next = au.find(start, begin);
        std::size_t end = next == std::string_view::npos ? au.size() : next;
        while (end > begin && au[end - 1] == '\0') {
          end--;  // 下一個起始碼是 4 位元組時，前面那個 0 不屬於這個 NAL
        }
        if (hevc && type == 32) {
          vps_out = au.substr(begin, end - begin);
        } else if (type == (hevc ? 33 : 7)) {
          sps_out = au.substr(begin, end - begin);
        }
        pos = next;
      }
    }

    std::string vps;
    std::string sps;
  };

}  // namespace param_set_keep
