/**
 * @file src/xfer_chunk.h
 * @brief §XFER-CHUNK：client → host 分段上傳的純邏輯（段的連續性、收尾核對、閒置逾時、查詢參數解析）。
 *
 * 不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log。file_transfer.cpp／nvhttp.cpp 用它判斷，
 * 單元測試在 tests/unit/test_xfer_chunk.cpp。
 *
 * 為什麼要分段（2026-12-18）：§REVIEW-1213 H7 之後 POST /transfer/blob 已經邊收邊寫、閒置才逾時，
 * 記憶體與 300 秒的問題已解；但整檔仍是一個請求：
 *   - 中途斷線（Wi-Fi 換手、Tailscale 換路）整檔重來，數 GB 的檔在外面幾乎傳不完；
 *   - 直接寫最終檔名，服務當掉時下載資料夾留下一個「看起來完整」的半個檔。
 * 分段後每段一個請求（約 8 MiB）、寫進不可猜的暫存檔，全部收完核對長度才以「不覆寫」的方式改名成目的檔；
 * 斷線時 server 保留已寫入的部分，client 從 server 回的位移接著送（409＋next），在閒置上限內都能續傳。
 * 限制：連線是「半開」（client 網路整個斷掉、FIN 沒送到）時，進行中的這一段只要超過 k_takeover_idle（3 秒）
 * 沒有收到新資料、此刻沒有正在寫磁碟也不是在收尾，新連線可以接手：已寫進暫存檔的位元組照算、世代加一，
 * 舊連線後續寫入會回 409 superseded 並斷開、不再碰串流；client 退避重試就能從 next 接著續傳（清理規則不變）。
 *
 * 協定（只有 server 在 pick_upload 命令帶 chunk_size 時，client 才走這條；否則照舊 POST /transfer/blob）：
 *   POST /transfer/chunk?token=T&offset=O[&filename=F&size=S]   本體＝這一段（要有 Content-Length，≤ k_max_segment_bytes）
 *        第一段（offset=0）帶 filename／size，server 才決定落地檔名（同 /transfer/blob 的 §XFER-PICK）。
 *        200 {"ok":true,"next":N}；409 {"error":"offset_mismatch","next":N}（client 從 N 接著送）；
 *        409 {"error":"busy"}（同一筆的上一段還在寫）；409 {"error":"superseded"}（已被新連線接手）；
 *        410 canceled；413 too_large；507 no_space。
 *   POST /transfer/chunk/finish?token=T&size=TOTAL             全部送完。核對長度、改名，200 {"ok":true,"bytes":N}
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace xfer_chunk {

  /// server 在 pick_upload 命令宣告的段大小（client 照這個切）
  constexpr std::uint64_t k_segment_bytes = 8ULL * 1024 * 1024;
  /// server 接受的單段上限。比宣告值寬一倍：之後要調大宣告值時，已發佈的 server 仍收得下
  constexpr std::uint64_t k_max_segment_bytes = 16ULL * 1024 * 1024;
  /// 兩段之間最多等多久。超過就當 client 走了：刪暫存檔、標失敗。期間內斷線的 client 可以續傳
  constexpr std::chrono::seconds k_idle_timeout {120};
  /// §XFER-TAKEOVER：進行中的這一段超過多久沒收進新資料，就讓新連線接手（解半開連線）
  constexpr std::chrono::seconds k_takeover_idle {3};

  /// 一筆分段上傳的進度（manager 持鎖讀寫）
  struct progress_t {
    std::uint64_t next = 0;  ///< 已寫進暫存檔的位元組數＝下一段要從哪裡開始
    std::uint64_t declared = 0;  ///< client 宣告的總長度；0＝不知道（Android 的部分提供者不給大小）
    std::uint64_t cap = 0;  ///< 沒宣告大小時的上限（剩餘磁碟空間推出來的）；0＝不限
    std::uint32_t segments = 0;  ///< 已收完的段數（含中途斷掉、只寫了一部分的段）
    std::uint32_t gen = 0;  ///< §XFER-TAKEOVER：這一段的世代，每次被新連線接手就加一
    std::uint64_t seg_written = 0;  ///< §XFER-TAKEOVER：進行中這一段已寫進暫存檔的位元組數
    bool in_flight = false;  ///< 有一個請求正在寫（段或收尾）；同一筆不允許並行
    bool writing = false;  ///< §XFER-TAKEOVER：此刻正在鎖外寫檔／flush／建暫存檔，為真時不准接手
    bool finishing = false;  ///< §XFER-TAKEOVER：in_flight 是收尾而非段，收尾不可被接手
    bool finished = false;  ///< 已收尾（成功改名）
  };

  enum class begin_result {
    ok,
    busy,  ///< 上一段（或收尾）還在進行
    offset_mismatch,  ///< 位移不是 next：client 要從 next 接著送
    too_large,  ///< 單段超過上限，或總長會超過宣告／上限
    finished,  ///< 已經收尾了
  };

  /// 一段能不能開始寫。len＝這一段的本體長度（Content-Length）；0 也接受（零位元組的檔只送一個空段來決定檔名）
  inline begin_result check_begin(const progress_t &p, std::uint64_t offset, std::uint64_t len, std::uint64_t max_segment = k_max_segment_bytes) {
    if (p.finished) {
      return begin_result::finished;
    }
    if (p.in_flight) {
      return begin_result::busy;
    }
    if (offset != p.next) {
      return begin_result::offset_mismatch;
    }
    if (len > max_segment) {
      return begin_result::too_large;
    }
    // 先檢查不會溢位，再比總長
    if (len > UINT64_MAX - offset) {
      return begin_result::too_large;
    }
    const std::uint64_t end = offset + len;
    if (p.declared > 0 && end > p.declared) {
      return begin_result::too_large;
    }
    if (p.declared == 0 && p.cap > 0 && end > p.cap) {
      return begin_result::too_large;
    }
    return begin_result::ok;
  }

  /// 一段結束（正常收完、連線中途斷掉或被接手）：實際寫進去的位元組照算，並把 seg_written 歸零，client 從新的 next 接著送
  inline void commit(progress_t &p, std::uint64_t written) {
    p.next += written;
    p.seg_written = 0;
    p.in_flight = false;
    ++p.segments;
  }

  /// §XFER-TAKEOVER：進行中的這一段是否停滯夠久，可以讓新連線接手
  inline bool can_take_over(const progress_t &p,
                            std::chrono::steady_clock::time_point last_activity,
                            std::chrono::steady_clock::time_point now,
                            std::chrono::steady_clock::duration limit = k_takeover_idle) {
    return p.in_flight && !p.finishing && !p.writing && !p.finished && (now - last_activity >= limit);
  }

  /// §XFER-TAKEOVER：接手停滯的這一段。已寫進暫存檔的照算、清掉 in_flight 與 seg_written、世代加一
  inline void take_over(progress_t &p) {
    commit(p, p.seg_written);
    ++p.gen;
  }

  enum class finish_result {
    ok,
    busy,  ///< 還有一段在寫
    finished,  ///< 已經收尾過
    length_mismatch,  ///< client 說的總長和實際收到的不一樣
    short_of_declared,  ///< 收到的比一開始宣告的少
  };

  /// 收尾前核對：client 回報的總長要等於實際寫入的，有宣告大小時也要等於宣告值
  inline finish_result check_finish(const progress_t &p, std::uint64_t claimed_total) {
    if (p.finished) {
      return finish_result::finished;
    }
    if (p.in_flight) {
      return finish_result::busy;
    }
    if (claimed_total != p.next) {
      return finish_result::length_mismatch;
    }
    if (p.declared > 0 && p.next != p.declared) {
      return finish_result::short_of_declared;
    }
    return finish_result::ok;
  }

  /// 閒置太久（有請求在寫時不算：那段的閒置由 HTTP 層的逾時管）
  inline bool idle_expired(const progress_t &p, std::chrono::steady_clock::time_point last_activity, std::chrono::steady_clock::time_point now, std::chrono::steady_clock::duration limit = k_idle_timeout) {
    return !p.finished && !p.in_flight && now - last_activity > limit;
  }

  /// 查詢參數的十進位非負整數（只接受數字、最多 20 位、不溢位）。不合法回 false
  inline bool parse_u64(std::string_view s, std::uint64_t &out) {
    if (s.empty() || s.size() > 20) {
      return false;
    }
    std::uint64_t v = 0;
    for (const char c : s) {
      if (c < '0' || c > '9') {
        return false;
      }
      const auto d = static_cast<std::uint64_t>(c - '0');
      if (v > (UINT64_MAX - d) / 10) {
        return false;
      }
      v = v * 10 + d;
    }
    out = v;
    return true;
  }

  /// 暫存檔名用的字元（沒有大小寫之分的檔案系統上也不會撞）
  constexpr std::string_view k_temp_alphabet = "abcdefghijklmnopqrstuvwxyz0123456789";
  /// 暫存檔名的隨機部分長度：36^24 ≈ 2^124，別人猜不到、也就搶不了先建同名檔或連結
  constexpr std::size_t k_temp_random_len = 24;
  /// 暫存檔名＝k_temp_prefix＋k_temp_random_len 個 k_temp_alphabet 的字元＋k_temp_suffix。建檔與清殘留都用這三個常數
  constexpr std::string_view k_temp_prefix = ".viple-upload-";
  constexpr std::string_view k_temp_suffix = ".part";

  /**
   * §XFER-LEFTOVER（§REVIEW-1219）：服務當掉或被強制結束時，寫到一半的暫存檔會留在收檔資料夾（最大可到整個檔的大小），
   * 重啟後沒有人記得它（進度只在記憶體裡），所以下一次分段上傳開始時把「夠舊」的清掉。
   * 門檻遠大於活著的暫存檔可能不被寫入的時間（兩段之間 k_idle_timeout＋HTTP 層的 300 秒），
   * 另一個 server 行程（例如同一台機器上的第二個使用者）正在收的檔不會被誤刪。
   */
  constexpr std::chrono::hours k_leftover_min_age {24};

  /// 是不是我們自己建的暫存檔名：前綴、長度、隨機部分的字元、後綴都要完全符合。使用者自己的檔不會剛好長這樣
  inline bool is_temp_name(std::string_view name) {
    if (name.size() != k_temp_prefix.size() + k_temp_random_len + k_temp_suffix.size()) {
      return false;
    }
    if (name.substr(0, k_temp_prefix.size()) != k_temp_prefix || name.substr(name.size() - k_temp_suffix.size()) != k_temp_suffix) {
      return false;
    }
    for (const char c : name.substr(k_temp_prefix.size(), k_temp_random_len)) {
      if (k_temp_alphabet.find(c) == std::string_view::npos) {
        return false;
      }
    }
    return true;
  }

  /// 殘留的暫存檔夠不夠舊。age＝現在減最後寫入時間；負值（時鐘被往回調、檔案時間在未來）一律當成不夠舊
  inline bool leftover_expired(std::chrono::seconds age, std::chrono::seconds min_age = k_leftover_min_age) {
    return age >= min_age;
  }

  /// §REVIEW-1219：傳輸 token 的亂數長度（位元組）。16 B＝128 位元，全部來自密碼學亂數（RAND_bytes）
  constexpr std::size_t k_token_random_bytes = 16;

  /**
   * §REVIEW-1219：把 16 B 亂數排成 token 字串（8-4-4-4-12 的大寫十六進位，共 36 字元）。
   * 外觀跟原本的 UUID 字串一樣：token 只由 server 產生與比對，client 當不透明字串原樣帶回，
   * 新舊版 client 都不受影響；log 的「只留前 8 碼」遮罩也照舊。長度不是 16 B 回空字串（呼叫端當成失敗）。
   */
  inline std::string format_token(std::string_view raw) {
    if (raw.size() != k_token_random_bytes) {
      return {};
    }
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(k_token_random_bytes * 2 + 4);
    for (std::size_t i = 0; i < raw.size(); ++i) {
      if (i == 4 || i == 6 || i == 8 || i == 10) {
        out.push_back('-');
      }
      const auto v = static_cast<unsigned char>(raw[i]);
      out.push_back(hex[v >> 4]);
      out.push_back(hex[v & 0x0F]);
    }
    return out;
  }

  /// §XFER-LEFTOVER：sweep_leftover_temps 的結果
  struct leftover_sweep_t {
    unsigned removed = 0;  ///< 刪掉的
    unsigned kept = 0;  ///< 名字符合但還不夠舊、或正在用的
    unsigned failed = 0;  ///< 刪不掉的
    std::uintmax_t bytes = 0;  ///< 刪掉的總大小
  };

  /**
   * §XFER-LEFTOVER（§REVIEW-1219）：清掉 dir 裡以前當掉留下的分段上傳暫存檔。只看這一層、不往下找。
   * 會刪的條件全部成立才刪：檔名完全符合我們的暫存檔格式（is_temp_name）、是一般檔案（連結與資料夾不碰）、
   * 不在 in_use（這個行程還在收的）裡、最後寫入時間超過 k_leftover_min_age。其他檔案一律不動。
   * 在 as_owner 裡呼叫，所以不寫 log、全部用不丟例外的版本。
   */
  inline leftover_sweep_t sweep_leftover_temps(const std::filesystem::path &dir, const std::vector<std::string> &in_use,
                                               std::chrono::seconds min_age = k_leftover_min_age) {
    leftover_sweep_t r;
    std::error_code ec;
    std::filesystem::directory_iterator it {dir, ec};
    const std::filesystem::directory_iterator end;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (; !ec && it != end; it.increment(ec)) {
      const std::filesystem::path entry = it->path();
      // 資料夾裡大多是使用者的檔：不可以用 path::string()（Windows 上遇到字碼頁表示不了的字元會丟例外），
      // 逐字元看原生字串；有任何非 ASCII 可見字元就不是我們的暫存檔
      const auto native_name = entry.filename().native();
      std::string name;
      bool ascii = native_name.size() <= 64;
      for (std::size_t i = 0; ascii && i < native_name.size(); ++i) {
        const auto ch = native_name[i];
        if (ch < 0x20 || ch > 0x7e) {
          ascii = false;
        } else {
          name.push_back(static_cast<char>(ch));
        }
      }
      if (!ascii || !is_temp_name(name)) {
        continue;
      }
      std::error_code fec;
      const auto st = std::filesystem::symlink_status(entry, fec);
      if (fec || !std::filesystem::is_regular_file(st)) {
        continue;
      }
      if (std::find(in_use.begin(), in_use.end(), name) != in_use.end()) {
        ++r.kept;
        continue;
      }
      const auto mtime = std::filesystem::last_write_time(entry, fec);
      if (fec) {
        continue;
      }
      if (!leftover_expired(std::chrono::duration_cast<std::chrono::seconds>(now - mtime), min_age)) {
        ++r.kept;
        continue;
      }
      auto size = std::filesystem::file_size(entry, fec);
      if (fec) {
        size = 0;
        fec.clear();
      }
      const bool removed = std::filesystem::remove(entry, fec);
      if (removed && !fec) {
        ++r.removed;
        r.bytes += size;
      } else if (fec) {
        ++r.failed;
      }
      // remove 回 false 而且沒有錯誤碼＝別人剛好先刪掉了，不算失敗
    }
    return r;
  }

}  // namespace xfer_chunk
