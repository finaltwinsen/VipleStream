/**
 * @file src/vr/steam_appinfo.cpp
 * @brief Steam 二進位 appcache/appinfo.vdf（v28／v29）與 v30 分片純邏輯解析：VR 啟動項選取與多語言名稱（§LOCNAMES）。
 */
#include "steam_appinfo.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <unordered_set>

namespace vr::steam_appinfo {
  namespace {

    inline constexpr size_t kAppEntryHeaderBytes = 60;  ///< info_state(4)+last_updated(4)+pics_token(8)+sha1(20)+change(4)+bin_sha1(20)
    inline constexpr uint32_t kMaxAppEntries = 1000000u;
    inline constexpr uint32_t kMaxStringTableEntries = 2000000u;
    inline constexpr size_t kV30HeaderBytes = 44;
    inline constexpr size_t kV30IndexEntryBytes = 80;
    inline constexpr size_t kV30DataPrefixBytes = 20;  ///< 每筆資料開頭的 SHA-1
    inline constexpr size_t kMaxKeyBytes = 1024;
    inline constexpr size_t kMaxValBytes = 65536;
    inline constexpr int kMaxVdfDepth = 32;
    inline constexpr uint32_t kMaxVdfNodes = 100000u;

    std::string to_lower(std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (const char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
      }
      return out;
    }

    bool iequals(std::string_view a, std::string_view b) {
      if (a.size() != b.size()) {
        return false;
      }
      for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
          return false;
        }
      }
      return true;
    }

    bool read_u32(std::string_view b, size_t off, uint32_t &out) {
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

    bool read_u64(std::string_view b, size_t off, uint64_t &out) {
      if (off > b.size() || b.size() - off < 8) {
        return false;
      }
      uint32_t lo = 0;
      uint32_t hi = 0;
      if (!read_u32(b, off, lo) || !read_u32(b, off + 4, hi)) {
        return false;
      }
      out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
      return true;
    }

    bool read_cstr_view(std::string_view b, size_t &pos, size_t max_len, std::string_view &out) {
      if (pos >= b.size()) {
        return false;
      }
      const size_t limit = std::min(b.size() - pos, max_len);
      const void *nul = std::memchr(b.data() + pos, '\0', limit);
      if (!nul) {
        return false;
      }
      const size_t len = static_cast<size_t>(static_cast<const char *>(nul) - (b.data() + pos));
      out = b.substr(pos, len);
      pos += len + 1;
      return true;
    }

    bool skip_wstr(std::string_view b, size_t &pos, size_t max_bytes) {
      if (pos >= b.size()) {
        return false;
      }
      const size_t limit = std::min(b.size() - pos, max_bytes);
      for (size_t i = 0; i + 1 < limit; i += 2) {
        if (b[pos + i] == '\0' && b[pos + i + 1] == '\0') {
          pos += i + 2;
          return true;
        }
      }
      return false;
    }

    int parse_launch_order(std::string_view key) {
      if (key.empty() || key.size() > 9) {
        return INT_MAX;
      }
      int val = 0;
      for (const char ch : key) {
        if (ch < '0' || ch > '9') {
          return INT_MAX;
        }
        val = val * 10 + (ch - '0');
      }
      return val;
    }

    enum class vdf_stage_e {
      root,
      appinfo,
      common,
      name_localized,
      config,
      launch,
      launch_item,
      launch_config,
      skip,
    };

    struct ordered_launch_t {
      int order = INT_MAX;
      size_t seq = 0;
      launch_entry_t entry;
    };

    struct walk_ctx_t {
      std::string_view vdf;
      size_t pos = 0;
      uint32_t nodes = 0;
      const std::vector<std::string_view> *strings = nullptr;
      std::vector<ordered_launch_t> items;
      bool want_localized = false;                     ///< §LOCNAMES：要不要收 name_localized
      std::vector<localized_name_t> localized;         ///< name_localized 的條目（照檔案順序；上限見 kMaxLocalizedPerApp）
    };

    bool read_vdf_key(walk_ctx_t &ctx, std::string_view &key) {
      if (ctx.strings != nullptr) {
        uint32_t idx = 0;
        if (!read_u32(ctx.vdf, ctx.pos, idx) || idx >= ctx.strings->size()) {
          return false;
        }
        ctx.pos += 4;
        key = (*ctx.strings)[idx];
        return true;
      }
      return read_cstr_view(ctx.vdf, ctx.pos, kMaxKeyBytes, key);
    }

    bool walk_map(walk_ctx_t &ctx, int depth, vdf_stage_e stage, launch_entry_t *cur_item) {
      if (depth > kMaxVdfDepth) {
        return false;
      }
      while (true) {
        if (ctx.pos >= ctx.vdf.size()) {
          return false;
        }
        const uint8_t type = static_cast<uint8_t>(ctx.vdf[ctx.pos++]);
        if (type == 0x08u) {
          return true;
        }
        if (++ctx.nodes > kMaxVdfNodes) {
          return false;
        }
        std::string_view key;
        if (!read_vdf_key(ctx, key)) {
          return false;
        }

        switch (type) {
          case 0x00u: {  // 子物件
            vdf_stage_e next_stage = vdf_stage_e::skip;
            launch_entry_t local_item;
            launch_entry_t *next_item = cur_item;
            if (stage == vdf_stage_e::root && iequals(key, "appinfo")) {
              next_stage = vdf_stage_e::appinfo;
            } else if (stage == vdf_stage_e::appinfo && iequals(key, "common")) {
              next_stage = vdf_stage_e::common;
            } else if (stage == vdf_stage_e::common && iequals(key, "name_localized")) {
              next_stage = vdf_stage_e::name_localized;
            } else if (stage == vdf_stage_e::appinfo && iequals(key, "config")) {
              next_stage = vdf_stage_e::config;
            } else if (stage == vdf_stage_e::config && iequals(key, "launch")) {
              next_stage = vdf_stage_e::launch;
            } else if (stage == vdf_stage_e::launch) {
              next_stage = vdf_stage_e::launch_item;
              next_item = &local_item;
            } else if (stage == vdf_stage_e::launch_item && iequals(key, "config")) {
              next_stage = vdf_stage_e::launch_config;
            }
            if (!walk_map(ctx, depth + 1, next_stage, next_item)) {
              return false;
            }
            if (stage == vdf_stage_e::launch) {
              ctx.items.push_back({parse_launch_order(key), ctx.items.size(), std::move(local_item)});
            }
            break;
          }
          case 0x01u: {  // UTF-8 字串
            std::string_view val;
            if (!read_cstr_view(ctx.vdf, ctx.pos, kMaxValBytes, val)) {
              return false;
            }
            if (stage == vdf_stage_e::name_localized && ctx.want_localized) {
              // §LOCNAMES：key 是 lang、value 是名稱。條目數有上限，超過整筆回失敗（不收一半）。
              if (ctx.localized.size() >= kMaxLocalizedPerApp) {
                return false;
              }
              ctx.localized.push_back({std::string(key), std::string(val)});
            }
            if (cur_item != nullptr) {
              if (stage == vdf_stage_e::launch_item) {
                if (iequals(key, "executable")) {
                  cur_item->executable.assign(val);
                } else if (iequals(key, "type")) {
                  cur_item->type = to_lower(val);
                }
              } else if (stage == vdf_stage_e::launch_config) {
                if (iequals(key, "oslist")) {
                  cur_item->oslist = to_lower(val);
                } else if (iequals(key, "osarch")) {
                  cur_item->osarch = to_lower(val);
                }
              }
            }
            break;
          }
          case 0x02u: {  // int32
            uint32_t raw_i = 0;
            if (!read_u32(ctx.vdf, ctx.pos, raw_i)) {
              return false;
            }
            ctx.pos += 4;
            if (cur_item != nullptr && stage == vdf_stage_e::launch_config && iequals(key, "osarch")) {
              cur_item->osarch = std::to_string(static_cast<int32_t>(raw_i));
            }
            break;
          }
          case 0x03u:  // float32
          case 0x04u:  // ptr
          case 0x06u:  // color
            if (ctx.vdf.size() - ctx.pos < 4) {
              return false;
            }
            ctx.pos += 4;
            break;
          case 0x05u:  // UTF-16LE wstring
            if (!skip_wstr(ctx.vdf, ctx.pos, kMaxValBytes)) {
              return false;
            }
            break;
          case 0x07u:  // uint64
          case 0x0Au:  // int64
            if (ctx.vdf.size() - ctx.pos < 8) {
              return false;
            }
            ctx.pos += 8;
            break;
          default:
            return false;
        }
      }
    }

    bool parse_string_table(std::string_view bytes, size_t str_off, std::vector<std::string_view> &out) {
      uint32_t count = 0;
      if (!read_u32(bytes, str_off, count)) {
        return false;
      }
      size_t pos = str_off + 4;
      const size_t avail = bytes.size() - pos;
      // 每個以 NUL 結尾的字串至少佔 1 位元組，拒絕大於剩餘位元組數的計數防範過大配置
      if (count > kMaxStringTableEntries || static_cast<size_t>(count) > avail) {
        return false;
      }
      out.clear();
      out.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        std::string_view sv;
        if (!read_cstr_view(bytes, pos, kMaxKeyBytes, sv)) {
          return false;
        }
        out.push_back(sv);
      }
      return true;
    }

    /// v30 分片的字串表：沒有開頭的計數（計數在檔頭），共 count 個 NUL 結尾字串、剛好填滿 [off, off+len)
    bool parse_string_table_v30(std::string_view bytes, size_t off, size_t len, uint32_t count, std::vector<std::string_view> &out) {
      if (count > kMaxStringTableEntries || static_cast<size_t>(count) > len) {
        return false;
      }
      const std::string_view tbl = bytes.substr(off, len);
      size_t pos = 0;
      out.clear();
      out.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        std::string_view sv;
        if (!read_cstr_view(tbl, pos, kMaxKeyBytes, sv)) {
          return false;
        }
        out.push_back(sv);
      }
      return true;
    }

    /// 一筆 app 走訪的累積結果（launch 與 localized 都收，呼叫端取需要的）
    struct collected_app_t {
      std::vector<launch_entry_t> launches;
      std::vector<localized_name_t> localized;
    };

    /// 走一筆 app 的二進位 VDF（v28／v29／v30 共用）；want_localized 為真時一起收 common/name_localized
    bool collect_app(std::string_view vdf, const std::vector<std::string_view> *strings, bool want_localized, collected_app_t &out) {
      walk_ctx_t ctx;
      ctx.vdf = vdf;
      ctx.strings = strings;
      ctx.want_localized = want_localized;
      if (!walk_map(ctx, 0, vdf_stage_e::root, nullptr)) {
        return false;
      }
      std::stable_sort(ctx.items.begin(), ctx.items.end(), [](const ordered_launch_t &a, const ordered_launch_t &b) {
        if (a.order != b.order) {
          return a.order < b.order;
        }
        return a.seq < b.seq;
      });
      out.launches.reserve(ctx.items.size());
      for (auto &it : ctx.items) {
        out.launches.push_back(std::move(it.entry));
      }
      out.localized = std::move(ctx.localized);
      return true;
    }

    struct multi_result_t {
      bool ok = false;
      std::map<uint32_t, collected_app_t> apps;  ///< appid -> 走訪結果（鍵＝在這份檔案裡找到的 appid）
    };

    /// v30 一個分片裡找 targets 裡的 appid（鍵是分片字串表索引，跟 v29 同一格式）
    multi_result_t parse_v30_shard_multi(std::string_view bytes, const std::unordered_set<uint32_t> &targets, bool want_localized) {
      multi_result_t res;
      if (bytes.size() < kV30HeaderBytes) {
        return res;
      }
      uint32_t h[9] = {};
      for (size_t i = 0; i < 9; ++i) {
        if (!read_u32(bytes, i * 4, h[i])) {
          return res;
        }
      }
      const uint32_t shard = h[2], shard_count = h[3], n = h[4], index_bytes = h[5], n_strings = h[6], str_bytes = h[7], data_bytes = h[8];
      if (shard_count == 0 || shard_count > 65536u || shard >= shard_count || n > kMaxAppEntries ||
          static_cast<uint64_t>(n) * kV30IndexEntryBytes != index_bytes) {
        return res;
      }
      // 三段要剛好填滿檔案（全用 64 位元算，不會溢位）
      const uint64_t total = static_cast<uint64_t>(kV30HeaderBytes) + index_bytes + str_bytes + data_bytes;
      if (total != bytes.size()) {
        return res;
      }
      const size_t str_off = kV30HeaderBytes + index_bytes;
      const size_t data_off = str_off + str_bytes;
      if (targets.empty()) {
        res.ok = true;
        return res;
      }
      std::vector<std::string_view> strings;
      bool strings_ready = false;  // 字串表只在真的找到要的 appid 時才解析（跟舊版單一 appid 同一行為）
      for (uint32_t k = 0; k < n; ++k) {
        const size_t e = kV30HeaderBytes + static_cast<size_t>(k) * kV30IndexEntryBytes;
        uint32_t appid = 0, off = 0, size = 0;
        if (!read_u32(bytes, e, appid) || !read_u32(bytes, e + 4, off) || !read_u32(bytes, e + 8, size)) {
          return {};
        }
        if (targets.count(appid) == 0 || res.apps.count(appid) != 0) {
          continue;  // 不在要找的清單、或同 appid 重複出現（只取第一筆）
        }
        if (off > data_bytes || size > data_bytes - off || size <= kV30DataPrefixBytes) {
          return {};
        }
        if (!strings_ready) {
          if (!parse_string_table_v30(bytes, str_off, str_bytes, n_strings, strings)) {
            return {};
          }
          strings_ready = true;
        }
        const std::string_view vdf = bytes.substr(data_off + off + kV30DataPrefixBytes, size - kV30DataPrefixBytes);
        collected_app_t coll;
        if (!collect_app(vdf, &strings, want_localized, coll)) {
          return {};
        }
        res.apps.emplace(appid, std::move(coll));
        if (res.apps.size() >= targets.size()) {
          break;  // 都找到了，後面的索引不用再看
        }
      }
      res.ok = true;  // 格式正常（沒找到的 appid 不在 apps 裡）
      return res;
    }

    /// v28／v29 單檔或一個 v30 分片裡找 targets 裡的 appid（單一與多個 appid 共用這一條路）
    /// want_localized 決定要不要收 name_localized：launch 探測的呼叫端傳 false，
    /// 這樣 localized 的條目上限不會連帶讓 launch 解析失敗（兩條路互不影響）
    multi_result_t parse_appinfo_multi(std::string_view bytes, const std::unordered_set<uint32_t> &targets, bool want_localized) {
      multi_result_t res;
      if (bytes.size() > kMaxAppinfoBytes || bytes.size() < 8) {
        return res;
      }
      {
        uint32_t m = 0;
        if (read_u32(bytes, 0, m) && m == kMagicV30) {
          return parse_v30_shard_multi(bytes, targets, want_localized);
        }
      }
      uint32_t magic = 0;
      uint32_t universe = 0;
      if (!read_u32(bytes, 0, magic) || !read_u32(bytes, 4, universe)) {
        return res;
      }
      (void) universe;
      if (magic != kMagicV28 && magic != kMagicV29) {
        return res;
      }
      const bool is_v29 = (magic == kMagicV29);

      size_t pos = 8;
      size_t entries_end = bytes.size();
      size_t str_off = 0;
      if (is_v29) {
        uint64_t raw_off = 0;
        if (!read_u64(bytes, 8, raw_off)) {
          return res;
        }
        if (raw_off < 16 || raw_off >= bytes.size()) {
          return res;
        }
        str_off = static_cast<size_t>(raw_off);
        if (bytes.size() - str_off < 4) {
          return res;
        }
        pos = 16;
        entries_end = str_off;
      }

      if (targets.empty()) {
        res.ok = true;
        return res;
      }

      std::vector<std::string_view> strings;
      bool strings_ready = false;  // 字串表只在真的找到要的 appid 時才解析（跟舊版單一 appid 同一行為）
      for (uint32_t iter = 0; iter < kMaxAppEntries && pos < entries_end; ++iter) {
        uint32_t appid = 0;
        if (!read_u32(std::string_view(bytes.data(), entries_end), pos, appid)) {
          return res;
        }
        pos += 4;
        if (appid == 0) {
          res.ok = true;
          return res;
        }
        uint32_t size = 0;
        if (!read_u32(std::string_view(bytes.data(), entries_end), pos, size)) {
          return res;
        }
        pos += 4;
        if (static_cast<size_t>(size) > entries_end - pos) {
          return res;
        }
        const size_t entry_end = pos + static_cast<size_t>(size);
        if (targets.count(appid) != 0 && res.apps.count(appid) == 0) {
          if (size < kAppEntryHeaderBytes) {
            return res;
          }
          if (!strings_ready) {
            if (is_v29 && !parse_string_table(bytes, str_off, strings)) {
              return res;
            }
            strings_ready = true;
          }
          collected_app_t coll;
          if (!collect_app(bytes.substr(pos + kAppEntryHeaderBytes, static_cast<size_t>(size) - kAppEntryHeaderBytes),
                           is_v29 ? &strings : nullptr, want_localized, coll)) {
            return {};
          }
          res.apps.emplace(appid, std::move(coll));
          if (res.apps.size() >= targets.size()) {
            res.ok = true;
            return res;  // 都找到了，後面的筆目錄不用再看
          }
        }
        pos = entry_end;
      }

      if (pos == entries_end) {
        res.ok = true;
      }
      return res;
    }

  }  // namespace

  parse_result_t parse_app_launches(std::string_view bytes, uint32_t target_appid) {
    std::unordered_set<uint32_t> targets;
    if (target_appid != 0) {
      targets.insert(target_appid);
    }
    auto multi = parse_appinfo_multi(bytes, targets, false);  // launch 探測不要 localized（上限互不影響）
    parse_result_t res;
    if (!multi.ok) {
      return res;
    }
    res.ok = true;
    const auto it = multi.apps.find(target_appid);
    if (it == multi.apps.end()) {
      return res;
    }
    res.found = true;
    res.launches = std::move(it->second.launches);
    return res;
  }

  localized_result_t parse_localized_names(std::string_view bytes, const std::vector<uint32_t> &appids) {
    localized_result_t res;
    if (appids.size() > kMaxLocalizedAppIds) {
      return res;
    }
    std::unordered_set<uint32_t> targets;
    targets.reserve(appids.size() * 2);
    for (const uint32_t id : appids) {
      if (id != 0) {
        targets.insert(id);
      }
    }
    auto multi = parse_appinfo_multi(bytes, targets, true);
    if (!multi.ok) {
      return res;
    }
    res.ok = true;
    for (auto &[appid, coll] : multi.apps) {
      res.names.emplace(appid, std::move(coll.localized));
    }
    return res;
  }

  selection_t select_vr_launch(const std::vector<launch_entry_t> &launches) {
    std::vector<const launch_entry_t *> eligible;
    eligible.reserve(launches.size());
    for (const launch_entry_t &e : launches) {
      if (e.executable.empty()) {
        continue;
      }
      const std::string oslist = to_lower(e.oslist);
      if (!oslist.empty() && oslist.find("windows") == std::string::npos) {
        continue;
      }
      const std::string osarch = to_lower(e.osarch);
      if (!osarch.empty() && osarch != "64") {
        continue;
      }
      eligible.push_back(&e);
    }

    for (const launch_entry_t *e : eligible) {
      if (to_lower(e->type) == "openxr") {
        return {e->executable, true};
      }
    }
    for (const launch_entry_t *e : eligible) {
      if (to_lower(e->type) == "vr") {
        return {e->executable, false};
      }
    }
    const launch_entry_t *only_empty = nullptr;
    int empty_count = 0;
    for (const launch_entry_t *e : eligible) {
      if (e->type.empty()) {
        only_empty = e;
        ++empty_count;
      }
    }
    if (empty_count == 1 && only_empty != nullptr) {
      return {only_empty->executable, false};
    }
    return {};
  }

}  // namespace vr::steam_appinfo
