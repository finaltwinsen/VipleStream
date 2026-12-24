/**
 * @file src/media_range_send.h
 * @brief §MEDIA-RANGE-STREAM：主機分享影片每一段 Range 邊讀邊送（固定大小緩衝）的純流程。
 *
 * 不依賴 Boost／Simple-Web-Server／平台 API，單元測試見 tests/unit/test_media_range_send.cpp。
 * 一次只讀一塊、送完才讀下一塊：client 不讀或跳轉關連線時最多只有一塊留在手上，
 * 不會在背後把整段讀完；每次讀寫都重新計時，回報實際讀檔與等待送出的毫秒數。
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace media_range_send {

  /// §MEDIA-RANGE-STREAM：分享路徑的 UTF-8 位元組檢查（不依賴檔案系統）。Windows 的
  /// std::filesystem::path 在轉換不合法的 UTF-8 時會丟例外，必須在交給工作執行緒前先拒絕。
  inline bool valid_utf8_path(std::string_view path) {
    for (std::size_t i = 0; i < path.size();) {
      const auto c = static_cast<unsigned char>(path[i]);
      std::uint32_t cp = 0;
      std::size_t len = 0;
      if (c == 0) {
        return false;
      }
      else if (c <= 0x7F) {
        cp = c;
        len = 1;
      }
      else if ((c & 0xE0) == 0xC0) {
        cp = c & 0x1F;
        len = 2;
      }
      else if ((c & 0xF0) == 0xE0) {
        cp = c & 0x0F;
        len = 3;
      }
      else if ((c & 0xF8) == 0xF0) {
        cp = c & 0x07;
        len = 4;
      }
      else {
        return false;
      }
      if (i + len > path.size()) {
        return false;
      }
      for (std::size_t j = 1; j < len; j++) {
        const auto cc = static_cast<unsigned char>(path[i + j]);
        if ((cc & 0xC0) != 0x80) {
          return false;
        }
        cp = (cp << 6) | (cc & 0x3F);
      }
      if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
          (cp >= 0xD800 && cp <= 0xDFFF)) {
        return false;
      }
      i += len;
    }
    return true;
  }

  /// 每段回應最多送這麼多（bytes）。由 /viple/media/roots 的 <MediaRangeMax> 宣告給新 client。
  constexpr std::uint64_t k_max_range_bytes = 64ull * 1024 * 1024;
  /// 邊讀邊送的固定緩衝；與段長無關。
  constexpr std::size_t k_buffer_bytes = 256 * 1024;

  enum class status_e {
    complete,    ///< 整段送完
    read_error,  ///< read_file 回 false
    short_read,  ///< read_file 成功但讀不滿（檔案在讀取中變短）
    send_error,  ///< start／送出失敗或 client 斷線
    cancelled,   ///< cancelled 在讀下一塊或送出前回 true
  };

  struct result_t {
    status_e status = status_e::complete;
    bool headers_started = false;  ///< start 已呼叫（206 表頭已排進回應）
    std::uint64_t bytes_read = 0;  ///< read_file 交回的位元組（含最後一次短讀）
    std::uint64_t bytes_sent = 0;  ///< 成功交給送出端的位元組
    std::int64_t read_ms = 0;      ///< 所有 read 呼叫花費的毫秒合計
    std::int64_t send_ms = 0;      ///< 所有 send 呼叫（等送出完成）花費的毫秒合計

    bool ok() const {
      return status == status_e::complete;
    }
  };

  /**
   * @brief 從 offset 起送 length 個位元組。buffer 由呼叫端準備，大小 buffer_size；固定重複使用。
   * @param read(offset, dst, want, got)：回 false 是讀取失敗；got==0 或 got<want 算檔案變短
   * @param start(total)：第一次送出前呼叫一次，把 206 狀態行與表頭排進回應（含 Content-Length=total）
   * @param send(data, n)：把 n 個位元組交給傳輸並等到完成（或失敗）；回 false 便立即停止，不再讀下一塊
   * @param cancelled()：每次讀下一塊之前檢查；true 立刻停手
   */
  template <typename ReadFn, typename StartFn, typename SendFn, typename CancelFn>
  result_t stream(std::uint64_t offset, std::uint64_t length, char *buffer, std::size_t buffer_size, ReadFn &&read, StartFn &&start,
                  SendFn &&send, CancelFn &&cancelled) {
    result_t r;
    if (length == 0 || buffer == nullptr || buffer_size == 0) {
      r.status = length == 0 ? status_e::complete : status_e::read_error;
      return r;
    }

    auto ms_since = [](std::chrono::steady_clock::time_point t0) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    };

    if (cancelled()) {
      r.status = status_e::cancelled;
      return r;
    }
    std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_size, length));
    std::size_t got = 0;
    const auto read_t0 = std::chrono::steady_clock::now();
    const bool read_ok = read(offset, buffer, want, &got);
    r.read_ms += ms_since(read_t0);
    if (!read_ok) {
      r.status = status_e::read_error;
      return r;
    }
    if (got > want) {
      got = want;  // 呼叫端起見；正常不會超過要求的量
    }
    r.bytes_read += got;
    if (got < want) {
      r.status = status_e::short_read;
      return r;
    }
    if (cancelled()) {
      r.status = status_e::cancelled;
      return r;
    }
    r.headers_started = true;
    if (!start(length)) {
      r.status = status_e::send_error;
      return r;
    }
    const auto send_t0 = std::chrono::steady_clock::now();
    const bool sent = send(buffer, got);
    r.send_ms += ms_since(send_t0);
    if (!sent) {
      r.status = status_e::send_error;
      return r;
    }
    r.bytes_sent += got;

    std::uint64_t pos = got;
    while (pos < length) {
      if (cancelled()) {
        r.status = status_e::cancelled;
        return r;
      }
      want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_size, length - pos));
      got = 0;
      const auto chunk_read_t0 = std::chrono::steady_clock::now();
      const bool chunk_read_ok = read(offset + pos, buffer, want, &got);
      r.read_ms += ms_since(chunk_read_t0);
      if (!chunk_read_ok) {
        r.status = status_e::read_error;
        return r;
      }
      if (got > want) {
        got = want;
      }
      r.bytes_read += got;
      if (got < want) {  // 包含 got==0：檔案在讀取中變短，不能補零或當成正常片尾
        r.status = status_e::short_read;
        return r;
      }
      if (cancelled()) {
        r.status = status_e::cancelled;
        return r;
      }
      const auto chunk_send_t0 = std::chrono::steady_clock::now();
      const bool chunk_sent = send(buffer, got);
      r.send_ms += ms_since(chunk_send_t0);
      if (!chunk_sent) {
        r.status = status_e::send_error;
        return r;
      }
      r.bytes_sent += got;
      pos += got;
    }
    r.status = status_e::complete;
    return r;
  }

}  // namespace media_range_send
