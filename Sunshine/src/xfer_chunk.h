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
 * 限制：連線是「半開」（client 網路整個斷掉、FIN 沒送到）時，server 那條舊連線要等 HTTP 層的閒置逾時
 * （timeout_content，300 秒）才放掉這一段，這期間新連線拿到 409 busy；client 約 30 秒就放棄，這種情況續傳接不上
 * （清理仍正確：舊連線逾時後這一段結束，閒置 120 秒後刪暫存檔）。換手後連線很快就斷開的情況（RST）不受影響。
 *
 * 協定（只有 server 在 pick_upload 命令帶 chunk_size 時，client 才走這條；否則照舊 POST /transfer/blob）：
 *   POST /transfer/chunk?token=T&offset=O[&filename=F&size=S]   本體＝這一段（要有 Content-Length，≤ k_max_segment_bytes）
 *        第一段（offset=0）帶 filename／size，server 才決定落地檔名（同 /transfer/blob 的 §XFER-PICK）。
 *        200 {"ok":true,"next":N}；409 {"error":"offset_mismatch","next":N}（client 從 N 接著送）；
 *        409 {"error":"busy"}（同一筆的上一段還在寫）；410 canceled；413 too_large；507 no_space。
 *   POST /transfer/chunk/finish?token=T&size=TOTAL             全部送完。核對長度、改名，200 {"ok":true,"bytes":N}
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <string_view>

namespace xfer_chunk {

  /// server 在 pick_upload 命令宣告的段大小（client 照這個切）
  constexpr std::uint64_t k_segment_bytes = 8ULL * 1024 * 1024;
  /// server 接受的單段上限。比宣告值寬一倍：之後要調大宣告值時，已發佈的 server 仍收得下
  constexpr std::uint64_t k_max_segment_bytes = 16ULL * 1024 * 1024;
  /// 兩段之間最多等多久。超過就當 client 走了：刪暫存檔、標失敗。期間內斷線的 client 可以續傳
  constexpr std::chrono::seconds k_idle_timeout {120};

  /// 一筆分段上傳的進度（manager 持鎖讀寫）
  struct progress_t {
    std::uint64_t next = 0;  ///< 已寫進暫存檔的位元組數＝下一段要從哪裡開始
    std::uint64_t declared = 0;  ///< client 宣告的總長度；0＝不知道（Android 的部分提供者不給大小）
    std::uint64_t cap = 0;  ///< 沒宣告大小時的上限（剩餘磁碟空間推出來的）；0＝不限
    std::uint32_t segments = 0;  ///< 已收完的段數（含中途斷掉、只寫了一部分的段）
    bool in_flight = false;  ///< 有一個請求正在寫（段或收尾）；同一筆不允許並行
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

  /// 一段結束（正常收完或連線中途斷掉）：實際寫進去的位元組照算，client 從新的 next 接著送
  inline void commit(progress_t &p, std::uint64_t written) {
    p.next += written;
    p.in_flight = false;
    ++p.segments;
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

}  // namespace xfer_chunk
