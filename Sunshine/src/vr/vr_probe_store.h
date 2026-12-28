/**
 * @file src/vr/vr_probe_store.h
 * @brief §VR-PROBE-STORE（§LAUNCH-FAST 第 1 項，2026-12-13）：VR 編碼器探測結果的落地檔（跨服務重啟沿用）。
 *
 * 12-13 量 Frame 的啟動時間線：服務重啟後第一場 `/launch`→接受要 1.5～1.8 秒，幾乎都是編碼器探測（H.264、HEVC、
 * HEVC 10-bit、VR 形狀各建一次編碼器）。行程內的 §VR-PROBE-CACHE 只活到服務重啟，這裡把同一份結果寫成檔案。
 *
 * 安全原則（快取錯了也不可以選到不能用的編碼器）：
 * - 鍵涵蓋所有會讓結果改變的東西：形狀、選到的那張卡（廠商／型號／子系統／修訂版／UMD 驅動版本／名稱）、全部硬體卡的指紋
 *   （含哪幾張接著輸出）、server 版號（編碼器清單與旗標佈局跟著版號走）、編碼相關設定、設定檔的修改時間與大小。任一項不同就是沒命中。
 * - 檔案任何一處格式不對就整檔不用（不猜）；項目太舊（超過 max_age）也不用。
 * - 呼叫端命中後一定還要用 VR 形狀真的開一次編碼器（和行程內快取一樣）；那一次失敗就刪掉這一筆、改做完整探測。
 *
 * 這個標頭只有純函式（不含 Windows 標頭），單元測試在 tests/unit/test_vr_probe_store.cpp。
 */
#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vr::probe_store {

  /// 檔案第一行（格式改了就換版號：舊檔整個不用）
  inline constexpr std::string_view k_magic = "VIPLE-VR-PROBE-STORE\t1";

  struct key_t {
    int packed_w = 0;
    int packed_h = 0;
    int hz = 0;
    unsigned codec_mask = 0;
    int ir_frames = 0;
    std::string adapter;  ///< 探測用的那張卡：vendor:device:subsys:rev:umd 驅動版本:名稱（Linux：CUDA 序號＠PCI 位址）
    std::string gpus;  ///< 全部硬體卡的指紋（同上＋有沒有接輸出），換卡、插拔螢幕到另一張卡就不同（Linux：probe_identity.h 的字串）
    std::string server;  ///< server 版號（編碼器清單、旗標佈局跟著版號走）
    std::string encoder;  ///< config::video.encoder
    int hevc_mode = 0;  ///< config::video.hevc_mode
    int av1_mode = 0;  ///< config::video.av1_mode
    std::string adapter_name;  ///< config::video.adapter_name
    std::string config;  ///< 設定檔的修改時間與大小（任何設定改過都作廢；沒有設定檔時是空字串）

    bool operator==(const key_t &) const = default;
  };

  /// 一個編碼器的能力旗標（bitset::to_string() 的 0／1 字串，長度＝旗標數）
  struct caps_t {
    std::string encoder;
    std::string h264, hevc, av1;

    bool operator==(const caps_t &) const = default;
  };

  /// 探測成功結束當下的那組全域（video.cpp 的 desktop_probe_snapshot_t，編碼器指標改存名稱）
  struct state_t {
    std::string chosen;
    int hevc_mode = 0;
    int av1_mode = 0;
    bool ref_frames_invalidation = false;
    bool yuv444[3] = {false, false, false};
    bool vr_intra_refresh = false;
    int capture_source = -1;
    std::vector<caps_t> caps;

    bool operator==(const state_t &) const = default;
  };

  struct entry_t {
    key_t key;
    state_t state;
    int64_t stored_unix = 0;  ///< 存的時間（秒）
    int full_ms = 0;  ///< 存的那一次完整探測花了多久（log 估算省了多少用）

    bool operator==(const entry_t &) const = default;
  };

  /// 字串欄位不可含分隔字元：tab、換行一律換成空白
  inline std::string sanitize(std::string_view s) {
    std::string out(s);
    for (auto &c : out) {
      if (c == '\t' || c == '\n' || c == '\r') {
        c = ' ';
      }
    }
    return out;
  }

  /// 旗標字串：長度要剛好 n、只能有 0／1
  inline bool bits_ok(std::string_view s, size_t n) {
    if (s.size() != n) {
      return false;
    }
    for (char c : s) {
      if (c != '0' && c != '1') {
        return false;
      }
    }
    return true;
  }

  namespace detail {
    inline std::vector<std::string_view> split(std::string_view line, char sep) {
      std::vector<std::string_view> out;
      size_t pos = 0;
      while (true) {
        const size_t next = line.find(sep, pos);
        if (next == std::string_view::npos) {
          out.push_back(line.substr(pos));
          break;
        }
        out.push_back(line.substr(pos, next - pos));
        pos = next + 1;
      }
      return out;
    }

    template<class T>
    bool to_num(std::string_view s, T &out) {
      if (s.empty()) {
        return false;
      }
      const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
      return r.ec == std::errc {} && r.ptr == s.data() + s.size();
    }

    inline bool to_bool(std::string_view s, bool &out) {
      if (s == "1") {
        out = true;
        return true;
      }
      if (s == "0") {
        out = false;
        return true;
      }
      return false;
    }

    inline void put(std::string &o, std::string_view s) {
      o += '\t';
      o += sanitize(s);
    }

    inline void put(std::string &o, int64_t v) {
      o += '\t';
      o += std::to_string(v);
    }

    inline constexpr size_t k_entry_fields = 26;  ///< "E" 一行的欄位數（含 "E"）
  }  // namespace detail

  /// 序列化：第一行 k_magic；每筆一行 "E…"，後面接它的 caps 數行 "C…"
  inline std::string serialize(const std::vector<entry_t> &entries) {
    using detail::put;
    std::string o(k_magic);
    o += '\n';
    for (const auto &e : entries) {
      const auto &k = e.key;
      const auto &s = e.state;
      o += 'E';
      put(o, e.stored_unix);
      put(o, (int64_t) e.full_ms);
      put(o, (int64_t) k.packed_w);
      put(o, (int64_t) k.packed_h);
      put(o, (int64_t) k.hz);
      put(o, (int64_t) k.codec_mask);
      put(o, (int64_t) k.ir_frames);
      put(o, k.adapter);
      put(o, k.gpus);
      put(o, k.server);
      put(o, k.encoder);
      put(o, (int64_t) k.hevc_mode);
      put(o, (int64_t) k.av1_mode);
      put(o, k.adapter_name);
      put(o, k.config);
      put(o, s.chosen);
      put(o, (int64_t) s.hevc_mode);
      put(o, (int64_t) s.av1_mode);
      put(o, (int64_t) (s.ref_frames_invalidation ? 1 : 0));
      put(o, (int64_t) (s.yuv444[0] ? 1 : 0));
      put(o, (int64_t) (s.yuv444[1] ? 1 : 0));
      put(o, (int64_t) (s.yuv444[2] ? 1 : 0));
      put(o, (int64_t) (s.vr_intra_refresh ? 1 : 0));
      put(o, (int64_t) s.capture_source);
      put(o, (int64_t) s.caps.size());
      o += '\n';
      for (const auto &c : s.caps) {
        o += 'C';
        put(o, c.encoder);
        put(o, c.h264);
        put(o, c.hevc);
        put(o, c.av1);
        o += '\n';
      }
    }
    return o;
  }

  /**
   * @brief 解析落地檔。任何一處不對（版號、欄位數、數字、旗標字串長度）就整檔不用。
   * @param text 檔案內容
   * @param flag_count 目前的旗標數（encoder_t::MAX_FLAGS）：長度不同的旗標字串＝別的版本寫的
   */
  inline std::optional<std::vector<entry_t>> parse(std::string_view text, size_t flag_count) {
    using namespace detail;
    std::vector<std::string_view> lines;
    for (auto l : split(text, '\n')) {
      if (!l.empty() && l.back() == '\r') {
        l.remove_suffix(1);
      }
      if (!l.empty()) {
        lines.push_back(l);
      }
    }
    if (lines.empty() || lines[0] != k_magic) {
      return std::nullopt;
    }
    std::vector<entry_t> out;
    size_t i = 1;
    while (i < lines.size()) {
      const auto f = split(lines[i], '\t');
      if (f.size() != k_entry_fields || f[0] != "E") {
        return std::nullopt;
      }
      entry_t e;
      auto &k = e.key;
      auto &s = e.state;
      int64_t mask = 0;
      size_t ncaps = 0;
      bool ok = to_num(f[1], e.stored_unix) && to_num(f[2], e.full_ms) && to_num(f[3], k.packed_w) && to_num(f[4], k.packed_h) &&
                to_num(f[5], k.hz) && to_num(f[6], mask) && to_num(f[7], k.ir_frames) && to_num(f[12], k.hevc_mode) &&
                to_num(f[13], k.av1_mode) && to_num(f[17], s.hevc_mode) && to_num(f[18], s.av1_mode) &&
                to_bool(f[19], s.ref_frames_invalidation) && to_bool(f[20], s.yuv444[0]) && to_bool(f[21], s.yuv444[1]) &&
                to_bool(f[22], s.yuv444[2]) && to_bool(f[23], s.vr_intra_refresh) && to_num(f[24], s.capture_source) && to_num(f[25], ncaps);
      if (!ok || mask < 0 || mask > 0xFFFFFFFFll || ncaps > 64) {
        return std::nullopt;
      }
      k.codec_mask = (unsigned) mask;
      k.adapter = std::string(f[8]);
      k.gpus = std::string(f[9]);
      k.server = std::string(f[10]);
      k.encoder = std::string(f[11]);
      k.adapter_name = std::string(f[14]);
      k.config = std::string(f[15]);
      s.chosen = std::string(f[16]);
      if (s.chosen.empty() || i + ncaps >= lines.size()) {  // 它的 caps 行要在 i+1…i+ncaps
        return std::nullopt;
      }
      for (size_t c = 0; c < ncaps; ++c) {
        const auto cf = split(lines[i + 1 + c], '\t');
        if (cf.size() != 5 || cf[0] != "C" || cf[1].empty() || !bits_ok(cf[2], flag_count) || !bits_ok(cf[3], flag_count) || !bits_ok(cf[4], flag_count)) {
          return std::nullopt;
        }
        s.caps.push_back({std::string(cf[1]), std::string(cf[2]), std::string(cf[3]), std::string(cf[4])});
      }
      out.push_back(std::move(e));
      i += 1 + ncaps;
    }
    return out;
  }

  /// 設定檔內容的指紋（大小＋FNV-1a 64），放進鍵的 config 欄；只用來看「跟存的時候一不一樣」
  inline std::string content_stamp(std::string_view content) {
    std::uint64_t h = 14695981039346656037ull;
    for (const unsigned char c : content) {
      h ^= c;
      h *= 1099511628211ull;
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = std::to_string(content.size()) + ':';
    for (int shift = 60; shift >= 0; shift -= 4) {
      out.push_back(digits[(h >> shift) & 0xF]);
    }
    return out;
  }

  enum class miss_e {
    hit,
    not_found,  ///< 沒有同鍵的項目
    expired,  ///< 有，但太舊
  };

  /**
   * @brief 找同鍵、而且還沒過期的那一筆。
   * @param max_age_s 存了超過這麼久就不用（時鐘倒退——現在比存的時間早——也當成不可信）
   */
  inline const entry_t *find(const std::vector<entry_t> &entries, const key_t &key, int64_t now_unix, int64_t max_age_s, miss_e *why = nullptr) {
    for (const auto &e : entries) {
      if (e.key == key) {
        const int64_t age = now_unix - e.stored_unix;
        if (age < 0 || age > max_age_s) {
          if (why) {
            *why = miss_e::expired;
          }
          return nullptr;
        }
        if (why) {
          *why = miss_e::hit;
        }
        return &e;
      }
    }
    if (why) {
      *why = miss_e::not_found;
    }
    return nullptr;
  }

  /// 存一筆：同鍵的舊項目先拿掉；超過 max_entries 丟最舊（存的時間最早）的
  inline void upsert(std::vector<entry_t> &entries, entry_t e, size_t max_entries) {
    std::erase_if(entries, [&](const entry_t &x) {
      return x.key == e.key;
    });
    entries.push_back(std::move(e));
    while (entries.size() > max_entries && !entries.empty()) {
      size_t oldest = 0;
      for (size_t i = 1; i < entries.size(); ++i) {
        if (entries[i].stored_unix < entries[oldest].stored_unix) {
          oldest = i;
        }
      }
      entries.erase(entries.begin() + (std::ptrdiff_t) oldest);
    }
  }

  /// 刪掉同鍵的項目；回傳有沒有刪到
  inline bool erase(std::vector<entry_t> &entries, const key_t &key) {
    return std::erase_if(entries, [&](const entry_t &x) {
             return x.key == key;
           }) > 0;
  }

  /// log 用：這一次比完整探測省了多少毫秒（不知道完整探測多久時回 0；不會是負的）
  inline int saved_ms(int full_ms, int this_ms) {
    if (full_ms <= 0 || this_ms >= full_ms) {
      return 0;
    }
    return full_ms - this_ms;
  }
}  // namespace vr::probe_store
