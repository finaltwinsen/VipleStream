/**
 * @file src/vr/vr_win_game_probe.h
 * @brief 異色瞳 Windows 自動遊戲設定檔探測（§VR-WIN-RUNTIME）：
 *        從 Steam 安裝目錄清單自動判斷遊戲 exe 目錄與主檔名、掃描 PE 匯入表判斷繪圖 API（D3D11／D3D12／Vulkan／OpenGL）、
 *        區分 OpenVR 與 OpenXR-native、並擋下反作弊與遊戲自帶 d3d11.dll／dxgi.dll／dxvk.conf 的遊戲。
 *
 * 純邏輯函式（parse_pe_imports、probe_listing）不依賴 Windows API、Boost 或全域狀態，單元測試直接呼叫；
 * 另有薄的 std::filesystem 包裝 probe_directory()（server 端在 vr_win_runtime.cpp 搭配 read_console_user_file 安全讀檔）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>  // 拒絕原因的代碼（VIPLE_VR_DUAL_UNAVAIL_*）

namespace vr::win_game_probe {

  inline constexpr size_t kMaxPeBytes = 128u << 20;  ///< 單一 PE 檔讀取上限（128 MiB）
  inline constexpr int kMaxScanDepth = 6;
  inline constexpr int kMaxScanEntries = 50000;

  namespace detail {

    inline std::string to_lower(std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (const char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
      }
      return out;
    }

    inline bool read_u16(std::string_view b, size_t off, uint16_t &out) {
      if (off > b.size() || b.size() - off < 2) {
        return false;
      }
      const auto *p = reinterpret_cast<const unsigned char *>(b.data() + off);
      out = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
      return true;
    }

    inline bool read_u32(std::string_view b, size_t off, uint32_t &out) {
      if (off > b.size() || b.size() - off < 4) {
        return false;
      }
      const auto *p = reinterpret_cast<const unsigned char *>(b.data() + off);
      out = static_cast<uint32_t>(p[0]) |
            (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) |
            (static_cast<uint32_t>(p[3]) << 24);
      return true;
    }

    inline bool read_cstr(std::string_view b, size_t off, size_t max_len, std::string &out) {
      out.clear();
      if (off >= b.size()) {
        return false;
      }
      const size_t limit = std::min(b.size() - off, max_len);
      for (size_t i = 0; i < limit; ++i) {
        const char ch = b[off + i];
        if (ch == '\0') {
          return true;
        }
        out.push_back(ch);
      }
      return false;
    }

    /// 正規化相對路徑：'\' → '/'、去掉前後 '/'，含 ".." 節點回 false
    inline bool norm_rel(std::string_view raw, std::string &orig_out, std::string &lower_out) {
      orig_out.clear();
      lower_out.clear();
      std::string s(raw);
      for (char &c : s) {
        if (c == '\\') {
          c = '/';
        }
      }
      size_t start = 0;
      while (start < s.size() && s[start] == '/') {
        ++start;
      }
      size_t end = s.size();
      while (end > start && s[end - 1] == '/') {
        --end;
      }
      if (start >= end) {
        return false;
      }
      // 逐段檢查，去除多餘斜線與 "."，拒絕 ".."
      size_t pos = start;
      while (pos < end) {
        size_t slash = s.find('/', pos);
        if (slash == std::string::npos || slash > end) {
          slash = end;
        }
        const std::string_view seg(s.data() + pos, slash - pos);
        if (!seg.empty() && seg != ".") {
          if (seg == "..") {
            return false;
          }
          if (!orig_out.empty()) {
            orig_out.push_back('/');
          }
          orig_out.append(seg);
        }
        pos = slash + 1;
      }
      if (orig_out.empty()) {
        return false;
      }
      lower_out = to_lower(orig_out);
      return true;
    }

    inline std::string path_u8(const std::filesystem::path &p) {
      const std::u8string s = p.u8string();
      return std::string(s.begin(), s.end());
    }

    inline std::filesystem::path path_from_u8(std::string_view s) {
      return std::filesystem::path(std::u8string(s.begin(), s.end()));
    }

  }  // namespace detail

  // ── 安全 PE 匯入表解析器（僅讀位元組、全邊界檢查，不載入或執行）────────

  struct pe_imports_t {
    bool ok = false;  ///< false＝非合法 PE、截斷或偏移越界
    bool has_d3d11 = false;
    bool has_d3d12 = false;
    bool has_vulkan = false;
    bool has_opengl = false;
    std::vector<std::string> dlls;  ///< 小寫、去重
  };

  /// 解析 PE32／PE32+ 匯入表（含 delay-load 匯入表），回傳匯入的 DLL 名稱與圖形 API 旗標
  inline pe_imports_t parse_pe_imports(std::string_view bytes) {
    pe_imports_t res;
    if (bytes.size() < 64) {
      return res;
    }
    uint16_t e_magic = 0;
    uint32_t e_lfanew = 0;
    if (!detail::read_u16(bytes, 0, e_magic) || e_magic != 0x5A4Du ||
        !detail::read_u32(bytes, 0x3C, e_lfanew)) {
      return res;
    }
    if (e_lfanew < 0x40 || e_lfanew > bytes.size() || bytes.size() - e_lfanew < 24) {
      return res;
    }
    if (bytes[e_lfanew] != 'P' || bytes[e_lfanew + 1] != 'E' ||
        bytes[e_lfanew + 2] != '\0' || bytes[e_lfanew + 3] != '\0') {
      return res;
    }
    const size_t coff = static_cast<size_t>(e_lfanew) + 4;
    uint16_t num_sections = 0;
    uint16_t opt_size = 0;
    if (!detail::read_u16(bytes, coff + 2, num_sections) ||
        !detail::read_u16(bytes, coff + 16, opt_size)) {
      return res;
    }
    if (num_sections == 0 || num_sections > 256) {
      return res;
    }
    const size_t opt_off = coff + 20;
    if (opt_off > bytes.size() || opt_size > bytes.size() - opt_off) {
      return res;
    }
    const size_t sec_off = opt_off + opt_size;
    if (sec_off > bytes.size() || static_cast<size_t>(num_sections) * 40 > bytes.size() - sec_off) {
      return res;
    }
    if (opt_size < 2) {
      return res;
    }
    uint16_t magic = 0;
    if (!detail::read_u16(bytes, opt_off, magic)) {
      return res;
    }
    size_t dd_count_rel = 0;
    size_t dd_rel = 0;
    if (magic == 0x010Bu) {  // PE32
      dd_count_rel = 92;
      dd_rel = 96;
    } else if (magic == 0x020Bu) {  // PE32+
      dd_count_rel = 108;
      dd_rel = 112;
    } else {
      return res;
    }
    if (opt_size < dd_rel) {
      return res;
    }
    uint32_t num_rva = 0;
    if (!detail::read_u32(bytes, opt_off + dd_count_rel, num_rva)) {
      return res;
    }
    if (num_rva > 16 || static_cast<size_t>(num_rva) * 8 > opt_size - dd_rel) {
      return res;
    }
    const size_t dd_off = opt_off + dd_rel;

    struct section_t {
      uint32_t va = 0;
      uint32_t raw_size = 0;
      uint32_t raw_ptr = 0;
    };
    std::vector<section_t> sections;
    sections.reserve(num_sections);
    for (uint16_t i = 0; i < num_sections; ++i) {
      const size_t s = sec_off + static_cast<size_t>(i) * 40;
      section_t sec;
      if (!detail::read_u32(bytes, s + 12, sec.va) ||
          !detail::read_u32(bytes, s + 16, sec.raw_size) ||
          !detail::read_u32(bytes, s + 20, sec.raw_ptr)) {
        return res;
      }
      sections.push_back(sec);
    }

    auto rva_to_off = [&](uint32_t rva, size_t &off) -> bool {
      for (const section_t &sec : sections) {
        if (rva >= sec.va && rva - sec.va < sec.raw_size) {
          const uint32_t delta = rva - sec.va;
          if (sec.raw_ptr <= bytes.size() && delta < bytes.size() - sec.raw_ptr) {
            off = static_cast<size_t>(sec.raw_ptr) + delta;
            return true;
          }
          return false;
        }
      }
      return false;
    };

    std::set<std::string> seen;
    auto record_dll = [&](std::string_view name) {
      std::string low = detail::to_lower(name);
      if (!low.empty() && seen.insert(low).second) {
        res.dlls.push_back(low);
        if (low == "d3d11.dll") {
          res.has_d3d11 = true;
        } else if (low == "d3d12.dll") {
          res.has_d3d12 = true;
        } else if (low == "vulkan-1.dll") {
          res.has_vulkan = true;
        } else if (low == "opengl32.dll") {
          res.has_opengl = true;
        }
      }
    };

    constexpr int kMaxImportDescs = 4096;
    if (num_rva >= 2) {
      uint32_t imp_rva = 0;
      if (!detail::read_u32(bytes, dd_off + 8, imp_rva)) {
        return res;
      }
      if (imp_rva != 0) {
        size_t desc_off = 0;
        if (!rva_to_off(imp_rva, desc_off)) {
          return res;
        }
        bool terminated = false;
        for (int i = 0; i < kMaxImportDescs; ++i) {
          if (desc_off > bytes.size() || bytes.size() - desc_off < 20) {
            return res;
          }
          uint32_t oft = 0;
          uint32_t name_rva = 0;
          uint32_t ft = 0;
          if (!detail::read_u32(bytes, desc_off, oft) ||
              !detail::read_u32(bytes, desc_off + 12, name_rva) ||
              !detail::read_u32(bytes, desc_off + 16, ft)) {
            return res;
          }
          if (oft == 0 && name_rva == 0 && ft == 0) {
            terminated = true;
            break;
          }
          if (name_rva == 0) {
            return res;
          }
          size_t name_off = 0;
          std::string dll_name;
          if (!rva_to_off(name_rva, name_off) ||
              !detail::read_cstr(bytes, name_off, 256, dll_name)) {
            return res;
          }
          record_dll(dll_name);
          desc_off += 20;
        }
        if (!terminated) {
          return res;
        }
      }
    }

    // 選用：Delay-load 匯入表（index 13；grAttrs & 1 表示使用 RVA）
    if (num_rva > 13) {
      uint32_t del_rva = 0;
      if (detail::read_u32(bytes, dd_off + 13 * 8, del_rva) && del_rva != 0) {
        size_t desc_off = 0;
        if (rva_to_off(del_rva, desc_off)) {
          for (int i = 0; i < kMaxImportDescs; ++i) {
            if (desc_off > bytes.size() || bytes.size() - desc_off < 32) {
              break;
            }
            uint32_t gr_attrs = 0;
            uint32_t name_rva = 0;
            if (!detail::read_u32(bytes, desc_off, gr_attrs) ||
                !detail::read_u32(bytes, desc_off + 4, name_rva)) {
              break;
            }
            if (gr_attrs == 0 && name_rva == 0) {
              break;
            }
            if ((gr_attrs & 1u) != 0 && name_rva != 0) {
              size_t name_off = 0;
              std::string dll_name;
              if (rva_to_off(name_rva, name_off) &&
                  detail::read_cstr(bytes, name_off, 256, dll_name)) {
                record_dll(dll_name);
              }
            }
            desc_off += 32;
          }
        }
      }
    }

    res.ok = true;
    return res;
  }

  // ── 遊戲目錄探測（純函式）────────────────────────────────────────────────

  struct dir_entry_t {
    std::string rel_path;  ///< 相對於遊戲安裝目錄（保留原大小寫）
    bool is_dir = false;
  };

  using read_bytes_fn = std::function<bool(std::string_view rel_path, size_t max_bytes, std::string &out)>;

  struct probe_opts_t {
    std::string preferred_exe;  ///< 來自 Steam appinfo 的相對 exe 路徑（例 "game/bin/win64/hlvr.exe"）
    bool openxr_hint = false;   ///< appinfo 的 launch type 為 openxr
  };

  struct result_t {
    bool ok = false;
    std::string reason;  ///< ok=false 時的原因
    std::string exe_subdir;  ///< 相對路徑（'/' 分隔；根目錄＝空字串）
    std::string exe_stem;  ///< 不含 .exe
    std::string api;  ///< d3d11｜vulkan｜unknown（被 D3D12 拒絕時為 d3d12）
    bool dxvk = false;
    bool openvr = false;
    bool openxr = false;
    uint8_t code = 0;  ///< ok=false 時給頭盔看的原因（VIPLE_VR_DUAL_UNAVAIL_*）
  };

  namespace detail {

    inline result_t rejected(uint8_t code, std::string reason, std::string api = {}, bool openvr = false, bool openxr = false) {
      result_t r;
      r.reason = std::move(reason);
      r.api = std::move(api);
      r.openvr = openvr;
      r.openxr = openxr;
      r.code = code;
      return r;
    }

    inline bool is_anticheat_segment(std::string_view seg) {
      return seg.starts_with("easyanticheat") ||
             seg.starts_with("battleye") ||
             seg.find("nprotect") != std::string_view::npos ||
             seg.find("gameguard") != std::string_view::npos ||
             seg.find("vgk") != std::string_view::npos ||
             seg.find("xigncode") != std::string_view::npos ||
             seg.starts_with("equ8") ||
             seg.find("anticheat") != std::string_view::npos ||
             seg.find("anti-cheat") != std::string_view::npos;
    }

    inline bool is_anticheat_filename(std::string_view name_lower) {
      if (is_anticheat_segment(name_lower)) {
        return true;
      }
      if (name_lower.starts_with("eac") &&
          (name_lower.ends_with(".exe") || name_lower.ends_with(".dll"))) {
        return true;
      }
      if (name_lower.starts_with("beservice") && name_lower.ends_with(".exe")) {
        return true;
      }
      // .so＝遊戲為 Proton 附的 Linux 版
      if (name_lower.starts_with("beclient") && (name_lower.ends_with(".dll") || name_lower.ends_with(".so"))) {
        return true;
      }
      return false;
    }

    /// 小寫、以 / 分隔的相對路徑裡，任一層目錄名或檔名是反作弊的標記
    inline bool has_anticheat_marker(std::string_view rel_lower, bool is_dir) {
      size_t pos = 0;
      while (pos < rel_lower.size()) {
        size_t slash = rel_lower.find('/', pos);
        if (slash == std::string_view::npos) {
          slash = rel_lower.size();
        }
        const std::string_view seg = rel_lower.substr(pos, slash - pos);
        const bool is_leaf_file = !is_dir && slash == rel_lower.size();
        if (is_leaf_file ? is_anticheat_filename(seg) : is_anticheat_segment(seg)) {
          return true;
        }
        pos = slash + 1;
      }
      return false;
    }

    inline bool is_helper_exe_stem(std::string_view stem_lower) {
      return stem_lower.starts_with("unitycrashhandler") ||
             stem_lower.starts_with("crashreportclient") ||
             stem_lower.starts_with("ue4prereq") ||
             stem_lower.starts_with("ueprereq") ||
             stem_lower.starts_with("vc_redist") ||
             stem_lower.starts_with("vcredist") ||
             stem_lower.starts_with("vconsole") ||
             stem_lower.ends_with("cfg") ||
             stem_lower.find("dxsetup") != std::string_view::npos ||
             stem_lower.find("setup") != std::string_view::npos ||
             stem_lower.find("install") != std::string_view::npos;
    }

    inline bool is_nonvr_unity_path(std::string_view rel_lower) {
      return rel_lower.find("desktop") != std::string_view::npos ||
             rel_lower.find("nonvr") != std::string_view::npos ||
             rel_lower.find("flat") != std::string_view::npos;
    }

    inline size_t rel_depth(std::string_view dir_lower) {
      if (dir_lower.empty()) {
        return 0;
      }
      return 1u + static_cast<size_t>(std::count(dir_lower.begin(), dir_lower.end(), '/'));
    }

  }  // namespace detail

  /// 從目錄清單與讀檔回呼探測遊戲的執行資訊與圖形／VR API
  inline result_t probe_listing(const std::vector<dir_entry_t> &entries, const read_bytes_fn &read_bytes, const probe_opts_t &opts) {
    struct file_info_t {
      std::string dir_orig;
      std::string dir_lower;
      std::string name_orig;
      std::string name_lower;
      std::string rel_orig;
      std::string rel_lower;
    };

    std::vector<file_info_t> files;
    // dir_lower -> list of direct child dir names (lower)
    std::unordered_map<std::string, std::set<std::string>> child_dirs;
    std::unordered_map<std::string, std::string> dir_orig_map;
    dir_orig_map[""] = "";

    auto register_dir = [&](std::string_view orig, std::string_view lower) {
      if (!dir_orig_map.contains(std::string(lower))) {
        dir_orig_map[std::string(lower)] = std::string(orig);
      }
      size_t cur = lower.size();
      while (cur > 0) {
        const size_t slash = lower.rfind('/', cur - 1);
        const std::string_view parent = slash == std::string_view::npos ? std::string_view() : lower.substr(0, slash);
        const std::string_view child = slash == std::string_view::npos ? lower.substr(0, cur) : lower.substr(slash + 1, cur - slash - 1);
        if (!child.empty()) {
          child_dirs[std::string(parent)].insert(std::string(child));
        }
        if (slash == std::string_view::npos) {
          break;
        }
        const std::string_view parent_orig = orig.substr(0, slash);
        if (!dir_orig_map.contains(std::string(parent))) {
          dir_orig_map[std::string(parent)] = std::string(parent_orig);
        }
        cur = slash;
      }
    };

    for (const dir_entry_t &e : entries) {
      std::string orig, lower;
      if (!detail::norm_rel(e.rel_path, orig, lower)) {
        continue;
      }
      // 1. 反作弊檢查（任一層目錄名或檔名符合即拒絕）
      if (detail::has_anticheat_marker(lower, e.is_dir)) {
        return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_ANTICHEAT, "anti-cheat");
      }

      if (e.is_dir) {
        register_dir(orig, lower);
      } else {
        const size_t slash = lower.rfind('/');
        const std::string dir_orig = slash == std::string::npos ? std::string() : orig.substr(0, slash);
        const std::string dir_low = slash == std::string::npos ? std::string() : lower.substr(0, slash);
        const std::string name_orig = slash == std::string::npos ? orig : orig.substr(slash + 1);
        const std::string name_low = slash == std::string::npos ? lower : lower.substr(slash + 1);
        if (!dir_low.empty()) {
          register_dir(dir_orig, dir_low);
        }
        files.push_back({dir_orig, dir_low, name_orig, name_low, orig, lower});
      }
    }

    // 依目錄索引檔案
    std::unordered_map<std::string, std::vector<const file_info_t *>> files_in_dir;
    for (const file_info_t &f : files) {
      files_in_dir[f.dir_lower].push_back(&f);
    }

    enum class engine_e {
      unity,
      unreal,
      generic,
    };

    struct candidate_t {
      engine_e engine = engine_e::generic;
      std::string dir_orig;
      std::string dir_lower;
      std::string stem_orig;
      std::string exe_rel_orig;
      std::string exe_rel_lower;
    };

    std::vector<candidate_t> candidates;

    auto under_dir = [&](std::string_view file_dir, std::string_view base_dir) {
      if (base_dir.empty()) {
        return true;
      }
      return file_dir == base_dir || (file_dir.size() > base_dir.size() && file_dir.starts_with(base_dir) && file_dir[base_dir.size()] == '/');
    };

    auto find_unreal_candidates = [&](std::string_view base_dir_lower) {
      std::vector<candidate_t> out;
      for (const file_info_t &f : files) {
        if (!under_dir(f.dir_lower, base_dir_lower)) {
          continue;
        }
        const std::string_view rel_dir =
          base_dir_lower.empty() ? std::string_view(f.dir_lower) :
          f.dir_lower.size() == base_dir_lower.size() ? std::string_view() :
                                                        std::string_view(f.dir_lower).substr(base_dir_lower.size() + 1);
        if (rel_dir == "engine" || rel_dir.starts_with("engine/")) {
          continue;
        }
        if (rel_dir != "binaries/win64" && !rel_dir.ends_with("/binaries/win64")) {
          continue;
        }
        if (!f.name_lower.ends_with("-win64-shipping.exe") && !f.name_lower.ends_with("-win64-test.exe")) {
          continue;
        }
        const std::string stem_orig = f.name_orig.substr(0, f.name_orig.size() - 4);
        const std::string stem_low = f.name_lower.substr(0, f.name_lower.size() - 4);
        if (detail::is_helper_exe_stem(stem_low)) {
          continue;
        }
        out.push_back({engine_e::unreal, f.dir_orig, f.dir_lower, stem_orig, f.rel_orig, f.rel_lower});
      }
      return out;
    };

    // 2.0 Steam appinfo 指定的首選 exe（若是 Unreal 根目錄啟動器則改選 <Proj>/Binaries/Win64/*-Win64-Shipping.exe）
    if (!opts.preferred_exe.empty()) {
      std::string pref_orig, pref_lower;
      if (detail::norm_rel(opts.preferred_exe, pref_orig, pref_lower) &&
          pref_lower.ends_with(".exe") && pref_lower.size() > 4) {
        for (const file_info_t &f : files) {
          if (f.rel_lower != pref_lower) {
            continue;
          }
          // 同目錄有 Engine\ 且有 <專案>\Binaries\Win64\*-Win64-Shipping.exe → 根目錄是 Unreal 啟動器，改用真正的遊戲 exe
          const bool in_binaries_win64 = f.dir_lower == "binaries/win64" || f.dir_lower.ends_with("/binaries/win64");
          const auto cd_it = child_dirs.find(f.dir_lower);
          const bool has_engine_dir = cd_it != child_dirs.end() && cd_it->second.contains("engine");
          if (!in_binaries_win64 && has_engine_dir) {
            auto unreal = find_unreal_candidates(f.dir_lower);
            if (unreal.size() > 1) {
              return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "ambiguous Unreal layout (multiple shipping exe candidates)");
            }
            if (unreal.size() == 1) {
              candidates.push_back(std::move(unreal[0]));
              break;
            }
          }
          engine_e eng = engine_e::generic;
          if (const auto it = files_in_dir.find(f.dir_lower); it != files_in_dir.end()) {
            for (const file_info_t *sib : it->second) {
              if (sib->name_lower == "unityplayer.dll") {
                eng = engine_e::unity;
                break;
              }
            }
          }
          if (eng == engine_e::generic && in_binaries_win64) {
            eng = engine_e::unreal;
          }
          const std::string stem_orig = f.name_orig.substr(0, f.name_orig.size() - 4);
          candidates.push_back({eng, f.dir_orig, f.dir_lower, stem_orig, f.rel_orig, f.rel_lower});
          break;
        }
      }
    }

    // 2a. Unity：同目錄有 UnityPlayer.dll 與 <X>_Data 資料夾 → <X>.exe
    if (candidates.empty()) {
      for (const auto &[dir_low, flist] : files_in_dir) {
        bool has_unity_player = false;
        for (const file_info_t *f : flist) {
          if (f->name_lower == "unityplayer.dll") {
            has_unity_player = true;
            break;
          }
        }
        if (!has_unity_player) {
          continue;
        }
        const auto cd_it = child_dirs.find(dir_low);
        if (cd_it == child_dirs.end()) {
          continue;
        }
        for (const std::string &child : cd_it->second) {
          if (child.size() <= 5 || !child.ends_with("_data")) {
            continue;
          }
          const std::string prefix = child.substr(0, child.size() - 5);
          const std::string want_exe = prefix + ".exe";
          for (const file_info_t *f : flist) {
            if (f->name_lower == want_exe) {
              const std::string stem_orig = f->name_orig.substr(0, f->name_orig.size() - 4);
              const std::string stem_low = f->name_lower.substr(0, f->name_lower.size() - 4);
              if (!detail::is_helper_exe_stem(stem_low)) {
                candidates.push_back({engine_e::unity, dir_orig_map[dir_low], dir_low, stem_orig, f->rel_orig, f->rel_lower});
              }
            }
          }
        }
      }
      if (candidates.size() > 1) {
        std::vector<candidate_t> vr_only;
        for (const candidate_t &c : candidates) {
          if (!detail::is_nonvr_unity_path(c.exe_rel_lower)) {
            vr_only.push_back(c);
          }
        }
        if (!vr_only.empty()) {
          candidates = std::move(vr_only);
        }
      }
      if (candidates.size() > 1) {
        size_t min_depth = detail::rel_depth(candidates[0].dir_lower);
        for (size_t i = 1; i < candidates.size(); ++i) {
          min_depth = std::min(min_depth, detail::rel_depth(candidates[i].dir_lower));
        }
        std::vector<candidate_t> shallow;
        for (candidate_t &c : candidates) {
          if (detail::rel_depth(c.dir_lower) == min_depth) {
            shallow.push_back(std::move(c));
          }
        }
        candidates = std::move(shallow);
      }
      if (candidates.size() > 1) {
        return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "ambiguous Unity layout (multiple exe candidates)");
      }
    }

    // 2b. Unreal：<Proj>/Binaries/Win64/<Proj>-Win64-Shipping.exe（或 -Win64-Test.exe）
    if (candidates.empty()) {
      candidates = find_unreal_candidates("");
      if (candidates.size() > 1) {
        return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "ambiguous Unreal layout (multiple shipping exe candidates)");
      }
    }

    // 2c. 其他：含 openvr_api.dll 或 openxr_loader.dll 的目錄內恰好有一個非 helper .exe
    if (candidates.empty()) {
      for (const auto &[dir_low, flist] : files_in_dir) {
        bool has_vr_loader = false;
        for (const file_info_t *f : flist) {
          if (f->name_lower == "openvr_api.dll" || f->name_lower == "openxr_loader.dll") {
            has_vr_loader = true;
            break;
          }
        }
        if (!has_vr_loader) {
          continue;
        }
        for (const file_info_t *f : flist) {
          if (!f->name_lower.ends_with(".exe") || f->name_lower.size() <= 4) {
            continue;
          }
          const std::string stem_orig = f->name_orig.substr(0, f->name_orig.size() - 4);
          const std::string stem_low = f->name_lower.substr(0, f->name_lower.size() - 4);
          if (detail::is_helper_exe_stem(stem_low)) {
            continue;
          }
          candidates.push_back({engine_e::generic, f->dir_orig, f->dir_lower, stem_orig, f->rel_orig, f->rel_lower});
        }
      }
      if (candidates.size() > 1) {
        return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "ambiguous layout (multiple exe candidates)");
      }
      if (candidates.empty()) {
        return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "no game exe found");
      }
    }

    const candidate_t chosen = std::move(candidates[0]);

    // 3. OpenVR vs OpenXR：exe 目錄底下（或 Unreal 等引擎第三方目錄）有無 openvr_api.dll / openxr_loader.dll
    bool openvr_under_exe = false;
    bool openvr_anywhere = false;
    bool openxr_under_exe = false;
    bool openxr_anywhere = false;
    for (const file_info_t &f : files) {
      if (f.name_lower == "openvr_api.dll") {
        openvr_anywhere = true;
        if (under_dir(f.dir_lower, chosen.dir_lower)) {
          openvr_under_exe = true;
        }
      } else if (f.name_lower == "openxr_loader.dll") {
        openxr_anywhere = true;
        if (under_dir(f.dir_lower, chosen.dir_lower)) {
          openxr_under_exe = true;
        }
      }
    }
    // §REVIEW-1215 R030：不修——已知 has_openvr／has_openxr 只要安裝目錄任何位置有 loader DLL 就成立（子目錄也算）；這是保守策略且與 2c 一致，維持原樣
    const bool has_openvr = openvr_under_exe || openvr_anywhere;
    const bool has_openxr = openxr_under_exe || openxr_anywhere;
    const bool openxr = opts.openxr_hint || (!has_openvr && has_openxr);
    const bool openvr = !openxr;

    // 4. 圖形 API：掃 chosen exe（＋Unity 的 UnityPlayer.dll、Unreal 同目錄模組 DLL）的 PE 匯入表
    std::vector<std::string> pe_targets;
    pe_targets.push_back(chosen.exe_rel_orig);
    if (chosen.engine == engine_e::unity) {
      if (const auto it = files_in_dir.find(chosen.dir_lower); it != files_in_dir.end()) {
        for (const file_info_t *f : it->second) {
          if (f->name_lower == "unityplayer.dll") {
            pe_targets.push_back(f->rel_orig);
            break;
          }
        }
      }
    } else if (chosen.engine == engine_e::unreal) {
      if (const auto it = files_in_dir.find(chosen.dir_lower); it != files_in_dir.end()) {
        constexpr size_t kMaxUnrealDlls = 32;
        size_t count = 0;
        for (const file_info_t *f : it->second) {
          if (f->name_lower.ends_with(".dll")) {
            pe_targets.push_back(f->rel_orig);
            if (++count >= kMaxUnrealDlls) {
              break;
            }
          }
        }
      }
    }

    bool has_d3d11 = false;
    bool has_d3d12 = false;
    bool has_vulkan = false;
    bool has_opengl = false;
    if (read_bytes) {
      std::string buf;
      for (const std::string &rel : pe_targets) {
        buf.clear();
        if (!read_bytes(rel, kMaxPeBytes, buf)) {
          continue;
        }
        const pe_imports_t imp = parse_pe_imports(buf);
        if (!imp.ok) {
          continue;
        }
        has_d3d11 |= imp.has_d3d11;
        has_d3d12 |= imp.has_d3d12;
        has_vulkan |= imp.has_vulkan;
        has_opengl |= imp.has_opengl;
      }
    }

    if (has_d3d12 && !has_d3d11) {
      return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "D3D12", "d3d12", openvr, openxr);
    }

    std::string api;
    bool dxvk = true;
    // 僅匯入 opengl32.dll（含 UnityPlayer.dll）不足以證明是 OpenGL：Unity D3D11 遊戲常動態載入 d3d11.dll。
    // 因此純 Vulkan（無 d3d11/d3d12）不因 opengl32 被擋；Unity 除純 Vulkan／D3D12 外皆報 d3d11。
    if (has_vulkan && !has_d3d11 && !has_d3d12) {
      api = "vulkan";
      dxvk = false;
    } else if (has_d3d11 || chosen.engine == engine_e::unity) {
      api = "d3d11";
      dxvk = true;
    } else {
      api = "unknown";
      dxvk = true;
    }

    // OpenXR＋純 Vulkan：照探測結果建設定檔（不放 DXVK）。原本預防性地拒絕，理由是 runtime 沒有 XR_KHR_vulkan_enable2；
    // runtime 有 XR_KHR_vulkan_enable，這種遊戲實測跑得起來（Little Nightmares VR）。真的起不來由啟動後的偵測處理（§DUAL-RULES）

    // 5. 遊戲 exe 旁如果已經自帶 d3d11.dll／dxgi.dll／dxvk.conf，絕不覆蓋
    if (dxvk) {
      if (const auto it = files_in_dir.find(chosen.dir_lower); it != files_in_dir.end()) {
        for (const file_info_t *f : it->second) {
          if (f->name_lower == "d3d11.dll" || f->name_lower == "dxgi.dll" || f->name_lower == "dxvk.conf") {
            return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_GRAPHICS_API, "game ships its own d3d11/dxgi", api, openvr, openxr);
          }
        }
      }
    }

    result_t r;
    r.ok = true;
    r.reason = "ok";
    r.exe_subdir = chosen.dir_orig;
    r.exe_stem = chosen.stem_orig;
    r.api = api;
    r.dxvk = dxvk;
    r.openvr = openvr;
    r.openxr = openxr;
    return r;
  }

  inline result_t probe_listing(const std::vector<dir_entry_t> &entries, const read_bytes_fn &read_bytes = {}) {
    return probe_listing(entries, read_bytes, probe_opts_t {});
  }

  /// 檔案系統薄包裝：枚舉 install_dir（跳過符號連結、限制深度與數量）並交給 probe_listing()。
  /// read_bytes 未提供時以 std::ifstream 讀檔（供純測試與非特權環境用；Windows server 端應傳入安全讀檔回呼）。
  inline result_t probe_directory(const std::filesystem::path &install_dir, const read_bytes_fn &read_bytes, const probe_opts_t &opts) {
    if (install_dir.empty()) {
      return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "game install folder unknown");
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(install_dir, ec);
    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_directory(st)) {
      return detail::rejected(VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION, "game install folder unavailable");
    }
    std::vector<dir_entry_t> entries;
    int seen = 0;
    for (std::filesystem::recursive_directory_iterator it(install_dir, std::filesystem::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
      if (++seen > kMaxScanEntries) {
        // §REVIEW-1215 SV-R030：不修——截斷後 probe_listing 拿到的是殘缺清單、reason 看不出來。截斷就回失敗會讓現在在前
        // kMaxScanEntries 項內就判定成功的大型遊戲變成沒有自動 profile；只改 reason 字串則要動 result_t 的組法與比對字串的測試。
        // 要拿一個超過五萬項的遊戲目錄實測現在的判定結果再決定
        break;
      }
      if (it.depth() > kMaxScanDepth) {
        it.disable_recursion_pending();
        continue;
      }
      std::error_code sec;
      const auto fst = it->symlink_status(sec);
      if (sec || std::filesystem::is_symlink(fst)) {
        if (std::filesystem::is_directory(fst)) {
          it.disable_recursion_pending();
        }
        continue;
      }
      const bool is_dir = std::filesystem::is_directory(fst);
      if (!is_dir && !std::filesystem::is_regular_file(fst)) {
        continue;
      }
      const std::string rel = detail::path_u8(it->path().lexically_relative(install_dir));
      if (rel.empty()) {
        continue;
      }
      entries.push_back({rel, is_dir});
    }

    read_bytes_fn reader = read_bytes;
    if (!reader) {
      reader = [&](std::string_view rel, size_t max_bytes, std::string &out) -> bool {
        out.clear();
        const std::filesystem::path p = install_dir / detail::path_from_u8(rel);
        std::error_code fec;
        const auto fst = std::filesystem::symlink_status(p, fec);
        if (fec || std::filesystem::is_symlink(fst) || !std::filesystem::is_regular_file(fst)) {
          return false;
        }
        const auto sz = std::filesystem::file_size(p, fec);
        if (fec || sz > max_bytes) {
          return false;
        }
        std::ifstream f(p, std::ios::binary);
        if (!f) {
          return false;
        }
        out.resize(static_cast<size_t>(sz));
        f.read(out.data(), static_cast<std::streamsize>(out.size()));
        out.resize(static_cast<size_t>(std::max<std::streamsize>(f.gcount(), 0)));
        return true;
      };
    }

    return probe_listing(entries, reader, opts);
  }

  inline result_t probe_directory(const std::filesystem::path &install_dir, const read_bytes_fn &read_bytes = {}) {
    return probe_directory(install_dir, read_bytes, probe_opts_t {});
  }

  /// §AUTO-ALL：只看有沒有反作弊（Linux 用；Windows 在 probe_listing 裡一起看）
  enum class anticheat_e : uint8_t {
    none,
    found,
    too_large,  ///< 項目太多、沒看完：說不出有沒有，再看一次也一樣
    unknown,  ///< 資料夾讀不到、是空的、或裡面有讀不了的目錄：說不出有沒有，下次可能就讀得到
  };

  /// 只列檔名、不讀內容；看到第一個標記就停。遊戲資料夾本身可以是符號連結（Linux 常把遊戲搬到別的碟），底下的不跟
  inline anticheat_e scan_anticheat(const std::filesystem::path &install_dir, int max_entries = kMaxScanEntries) {
    std::error_code ec;
    if (install_dir.empty() || !std::filesystem::is_directory(install_dir, ec) || ec) {
      return anticheat_e::unknown;
    }
    int seen = 0;
    // 不用 skip_permission_denied：沒有權限的資料夾會被當成「看完了、沒有」（連根目錄都是），那樣就放行了
    std::filesystem::recursive_directory_iterator it(install_dir, ec);
    for (const std::filesystem::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
      if (++seen > max_entries) {
        return anticheat_e::too_large;
      }
      std::error_code sec;
      const bool is_dir = it->is_directory(sec);
      // 上層都看過了，只看這一層的名字
      if (detail::has_anticheat_marker(detail::to_lower(detail::path_u8(it->path().filename())), is_dir)) {
        return anticheat_e::found;
      }
      if (it.depth() >= kMaxScanDepth) {
        it.disable_recursion_pending();
      }
    }
    return ec || seen == 0 ? anticheat_e::unknown : anticheat_e::none;
  }

}  // namespace vr::win_game_probe
