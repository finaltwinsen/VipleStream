/**
 * @file src/vr/vr_scan_files.h
 * @brief §VR-SCAN-BACKGROUND：開場介面掃描的串流讀取與提前停止（掃描結果與原本逐位元組比對相同）。
 *
 * 原本的 scan_game 先把整個檔讀進 std::string（最大 128 MiB、合計 512 MiB）再整份搜尋 IVR 字串；
 * 這裡改成一大塊一大塊讀（kScanStreamChunk）、只留尾巴重疊（kScanCarryBytes）跨邊界找，
 * 並在能證明後續內容不會再改變判定時（轉換層的每一種介面都已經在遊戲裡配對到）提前停。
 * 不依賴 Boost／Qt／SDL；檔案系統與 ifstream 只用標準函式庫，測試見 tests/unit/test_vr_scan_files.cpp。
 */
#pragma once

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>

// local includes
#include "vr_compat_health.h"

namespace vr::compat {

  inline constexpr int kScanMaxDepth = 6;
  inline constexpr int kScanMaxFiles = 32;
  inline constexpr size_t kScanFileCap = 128u << 20;
  inline constexpr uint64_t kScanTotalCap = 512ull << 20;
  inline constexpr int kScanMaxEntries = 50000;
  /// 串流掃描一次讀的大小（一次讀大塊，避免每個檔整份留在記憶體）
  inline constexpr size_t kScanStreamChunk = 4u << 20;
  /// 跨區塊重疊：最長的介面字串（UTF-16LE 名稱上限 64 + _nnn 與後看一位）不到 160 位元組
  inline constexpr size_t kScanCarryBytes = 512;
  /// 最短的介面字串 "IVRA_000"：ASCII 8 位元組（UTF-16LE 16）；比這短不可能含任何介面
  inline constexpr size_t kScanMinFileBytes = 8;

  struct scan_stats_t {
    uint64_t bytes = 0;  ///< 實際讀進來掃的位元組數
    int files = 0;  ///< 實際讀的檔數
    std::string per_file;  ///< "rel=bytes, rel=bytes"（log 用；不含路徑以外資訊）
    bool early_stop = false;  ///< 提前停止（轉換層的介面都已配對到）
    bool cancelled = false;  ///< 收到取消要求而中途結束
  };

  /// 串流版 extract_ifaces：eof=false 時不把「剛好到區塊尾端」當成檔案結尾（避免把後面還有數字的 _022 誤收）
  inline void extract_ifaces_part(std::string_view b, iface_map_t &out, bool eof) {
    const size_t n = b.size();
    auto digit = [](char c) {
      return c >= '0' && c <= '9';
    };
    // ASCII
    for (size_t pos = 0; (pos = b.find("IVR", pos)) != std::string_view::npos;) {
      size_t i = pos + 3;
      while (i < n && detail::is_name_char(b[i]) && i - pos < 64) {
        ++i;
      }
      if (!eof && (i >= n || i + 4 > n)) {
        break;  // 名稱或版本還沒讀完：尾巴留到下一塊
      }
      if (i > pos + 3 && i + 4 <= n && b[i] == '_' && digit(b[i + 1]) && digit(b[i + 2]) && digit(b[i + 3]) &&
          (i + 4 == n ? eof : !digit(b[i + 4]))) {
        out[std::string(b.substr(pos, i - pos))].insert((b[i + 1] - '0') * 100 + (b[i + 2] - '0') * 10 + (b[i + 3] - '0'));
        pos = i + 4;
        continue;
      }
      if (!eof && i + 4 == n) {
        break;  // 版本剛好到區塊尾端：下一塊才知道後面是不是數字
      }
      pos += 3;
    }
    // UTF-16LE（C# 的字串常數）
    static constexpr char kU16[] = {'I', '\0', 'V', '\0', 'R', '\0'};
    const std::string_view u16(kU16, sizeof(kU16));
    for (size_t pos = 0; (pos = b.find(u16, pos)) != std::string_view::npos;) {
      size_t i = pos + 6;
      std::string name = "IVR";
      while (i + 1 < n && detail::is_name_char(b[i]) && b[i + 1] == '\0' && name.size() < 64) {
        name.push_back(b[i]);
        i += 2;
      }
      if (!eof && (i + 1 >= n || i + 8 > n || i + 10 > n)) {
        break;  // 字串或後看位元組還沒讀完：尾巴留到下一塊
      }
      auto u16digit = [&](size_t k) {
        return k + 1 < n && digit(b[k]) && b[k + 1] == '\0';
      };
      if (name.size() > 3 && i + 8 <= n && b[i] == '_' && b[i + 1] == '\0' && u16digit(i + 2) && u16digit(i + 4) && u16digit(i + 6) &&
          !u16digit(i + 8)) {
        out[name].insert((b[i + 2] - '0') * 100 + (b[i + 4] - '0') * 10 + (b[i + 6] - '0'));
        pos = i + 8;
      } else {
        pos += 6;
      }
    }
  }

  /// 把一塊資料接到同一個檔案的尾巴一起掃；非最後一塊只留尾巴重疊，重複找到的介面由 map/set 去重
  inline void extract_ifaces_chunk(std::string &carry, std::string_view chunk, iface_map_t &out) {
    std::string buf;
    std::string_view view = chunk;
    if (!carry.empty()) {
      buf = std::move(carry);
      buf.append(chunk.data(), chunk.size());
      view = buf;
    }
    extract_ifaces_part(view, out, false);
    const size_t keep = std::min(view.size(), kScanCarryBytes);
    carry.assign(view.data() + (view.size() - keep), keep);
  }

  /// 檔案結尾：把尾巴用「真的到了 EOF」再掃一次，補上剛好結束在檔尾的介面
  inline void extract_ifaces_finish(std::string &carry, iface_map_t &out) {
    if (!carry.empty()) {
      extract_ifaces_part(carry, out, true);
      carry.clear();
    }
  }

  /// 掃描一個區塊；*carry 是上一個區塊尾巴。eof=true 時一併處理檔尾。
  inline void scan_ifaces_chunk(std::string &carry, std::string_view chunk, iface_map_t &out, bool eof) {
    if (eof) {
      if (!chunk.empty() || !carry.empty()) {
        std::string buf;
        std::string_view view = chunk;
        if (!carry.empty()) {
          buf = std::move(carry);
          buf.append(chunk.data(), chunk.size());
          view = buf;
        }
        extract_ifaces_part(view, out, true);
      }
      carry.clear();
      return;
    }
    extract_ifaces_chunk(carry, chunk, out);
  }

  /// 轉換層每一種介面都已經在遊戲這裡找到同版本：後續任何位元組都不會再改變 compare_ifaces 的結果
  inline bool family_covered_in(const iface_map_t &game, std::string_view name, const std::set<int> &svers) {
    const auto it = game.find(std::string(name));
    if (it == game.end()) {
      return false;
    }
    for (const int v : svers) {
      if (it->second.count(v) != 0) {
        return true;
      }
    }
    return false;
  }

  inline bool all_shim_families_matched(const iface_map_t &game, const iface_map_t &shim) {
    if (shim.empty()) {
      return false;
    }
    for (const auto &[name, svers] : shim) {
      if (!family_covered_in(game, name, svers)) {
        return false;
      }
    }
    return true;
  }

  /// 已合併的 game 加上這個檔目前掃到的 file_map 是否已讓轉換層每種介面都配對到
  inline bool all_shim_families_matched_with(const iface_map_t &game, const iface_map_t &file, const iface_map_t &shim) {
    if (shim.empty()) {
      return false;
    }
    for (const auto &[name, svers] : shim) {
      if (!family_covered_in(game, name, svers) && !family_covered_in(file, name, svers)) {
        return false;
      }
    }
    return true;
  }

  using scan_feed_fn = std::function<bool(std::string_view)>;
  using scan_read_fn = std::function<bool(const std::filesystem::path &, uint64_t cap, const scan_feed_fn &, const std::atomic<bool> *)>;

  /// 已檢查過大小的來源邊讀邊餵：一次湊成一塊（最多 chunk 位元組）交給 feed。read_some(buf, want) 回實際讀到的位元組數、
  /// 0＝檔尾、<0＝讀取錯誤。每塊（含塊內每次讀取）之前檢查取消；feed 回 false 就提前停止。回 false＝取消或讀取錯誤
  template<typename ReadSome>
  inline bool stream_scan_chunks(uint64_t size, size_t chunk, ReadSome &&read_some, const scan_feed_fn &feed, const std::atomic<bool> *cancel) {
    if (chunk == 0) {
      chunk = 1;
    }
    std::string buf;
    uint64_t left = size;
    while (left > 0) {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      const size_t want = static_cast<size_t>(std::min<uint64_t>(left, chunk));
      buf.resize(want);
      size_t got = 0;
      while (got < want) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          return false;
        }
        const long long n = read_some(buf.data() + got, want - got);
        if (n < 0) {
          return false;
        }
        if (n == 0) {
          break;
        }
        got += static_cast<size_t>(n);
      }
      if (got == 0) {
        break;
      }
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      if (!feed(std::string_view {buf.data(), got})) {
        return true;
      }
      left -= got;
      if (got < want) {
        break;
      }
    }
    return true;
  }

  inline std::string scan_path_str(const std::filesystem::path &p) {
#if defined(_WIN32)
    const auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
#else
    return p.string();
#endif
  }

  /// 一般檔案（Linux／測試）：一大塊一大塊讀；收到取消要求或 feed 回 false 就停
  inline bool default_scan_read_file(const std::filesystem::path &p, uint64_t cap, const scan_feed_fn &feed, const std::atomic<bool> *cancel) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(p, ec)) || ec) {
      return false;
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) {
      return false;
    }
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > cap) {
      return false;
    }
    f.seekg(0, std::ios::beg);
    std::string buf;
    uint64_t left = static_cast<uint64_t>(size);
    while (left > 0) {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        return false;
      }
      const size_t want = static_cast<size_t>(std::min<uint64_t>(left, kScanStreamChunk));
      buf.resize(want);
      f.read(buf.data(), static_cast<std::streamsize>(want));
      const std::streamsize got = f.gcount();
      if (got <= 0) {
        return false;
      }
      const std::string_view view(buf.data(), static_cast<size_t>(got));
      if (!feed(view)) {
        return !(cancel && cancel->load(std::memory_order_relaxed));
      }
      left -= static_cast<uint64_t>(got);
      if (static_cast<size_t>(got) < want) {
        break;
      }
    }
    return true;
  }

  /// 依原 scan_game 的目錄規則掃 install_dir，透過 read_file 讀檔；結果與整檔讀入版相同（見掃描規則）
  inline iface_verdict_t scan_game_with_reader(const std::filesystem::path &install_dir, const iface_map_t &shim, const scan_read_fn &read_file,
                                               std::string *files, scan_stats_t *stats, const std::atomic<bool> *cancel) {
    if (stats) {
      *stats = scan_stats_t {};
    }
    iface_verdict_t v;
    if (install_dir.empty()) {
      if (files) {
        *files = "none";
      }
      v.verdict = "unknown";
      v.detail = "game install folder unknown";
      return v;
    }
    iface_map_t game;
    std::string list;
    std::string reads;
    uint64_t total_bytes = 0;
    int files_read = 0;

    // 轉換層如果連 IVRSystem／IVRCompositor 都沒有，compare_ifaces 一定回 unknown，不必讀遊戲檔。
    if (shim.find("IVRSystem") == shim.end() && shim.find("IVRCompositor") == shim.end()) {
      if (files) {
        *files = "none";
      }
      return compare_ifaces(game, shim);
    }

    std::error_code ec;
    int entries = 0;
    int read = 0;
    uint64_t total = 0;
    bool complete = false;
    for (std::filesystem::recursive_directory_iterator it(install_dir, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        if (stats) {
          stats->cancelled = true;
          stats->bytes = total_bytes;
          stats->files = files_read;
          stats->per_file = reads;
        }
        if (files) {
          *files = list.empty() ? std::string("none") : list;
        }
        v.verdict = "unknown";
        v.detail = "scan cancelled";
        return v;
      }
      if (++entries > kScanMaxEntries || read >= kScanMaxFiles || total >= kScanTotalCap) {
        break;
      }
      if (it.depth() > kScanMaxDepth) {
        it.disable_recursion_pending();
        continue;
      }
      std::error_code sec;
      if (!it->is_regular_file(sec) || sec || it->is_symlink(sec)) {
        continue;
      }
      std::string rel = scan_path_str(it->path().lexically_relative(install_dir));
      if (rel.empty()) {
        continue;
      }
      for (auto &c : rel) {
        c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (!scan_candidate(rel, it.depth())) {
        continue;
      }
      const uint64_t size = it->file_size(sec);
      if (sec || size > kScanFileCap || total + size > kScanTotalCap) {
        continue;
      }
      if (size < kScanMinFileBytes) {
        continue;  // 太短不可能有 IVR<名稱>_<三位數>
      }
      iface_map_t file_map;
      std::string carry;
      uint64_t file_bytes = 0;
      bool file_complete = false;
      const bool file_read = read_file(it->path(), kScanFileCap, [&](std::string_view chunk) {
        file_bytes += chunk.size();
        scan_ifaces_chunk(carry, chunk, file_map, false);
        if (all_shim_families_matched_with(game, file_map, shim)) {
          file_complete = true;
          return false;  // 提前停止（後續內容不會改變判定）
        }
        return true;
      }, cancel);
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        if (stats) {
          stats->cancelled = true;
          stats->bytes = total_bytes;
          stats->files = files_read;
          stats->per_file = reads;
        }
        if (files) {
          *files = list.empty() ? std::string("none") : list;
        }
        v.verdict = "unknown";
        v.detail = "scan cancelled";
        return v;
      }
      if (!file_read) {
        continue;
      }
      if (!file_complete) {
        extract_ifaces_finish(carry, file_map);
      }
      for (const auto &[name, vers] : file_map) {
        auto &dst = game[name];
        dst.insert(vers.begin(), vers.end());
      }
      ++read;
      ++files_read;
      total += size;
      total_bytes += file_bytes;
      list += list.empty() ? "" : ", ";
      list += rel;
      if (!reads.empty()) {
        reads += ", ";
      }
      reads += rel + "=" + std::to_string(file_bytes);
      if (file_complete || all_shim_families_matched(game, shim)) {
        complete = true;
        break;
      }
    }
    if (stats) {
      stats->bytes = total_bytes;
      stats->files = files_read;
      stats->per_file = reads;
      stats->early_stop = complete;
      stats->cancelled = false;
    }
    if (files) {
      *files = list.empty() ? std::string("none") : list;
    }
    return compare_ifaces(game, shim);
  }

}  // namespace vr::compat
