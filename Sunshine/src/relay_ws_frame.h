/**
 * @file src/relay_ws_frame.h
 * @brief §REVIEW-1213 H22：relay WebSocket 訊框的讀取（純邏輯，可獨立測試）。
 *
 * 原本 ws_recv_frame() 讀完第一個位元組後，後面的 recv 只要逾時（SO_RCVTIMEO；tcp_tunnel 的巢狀迴圈把逾時設成 100 ms）
 * 就回「失敗」，已經讀掉的標頭位元組就丟了；下一次從訊框中段開始解析，之後整條 WS 永久錯位（隧道凍結到 30 秒閒置才結束）。
 * 這裡的規則：一個訊框要嘛整筆讀完，要嘛一個位元組都沒讀（回 k_timeout），要嘛整條連線當成已斷（回 k_closed）。
 * 第一個位元組之後的逾時一律續讀，直到 mid_frame_deadline；超過就當成連線已斷（已經錯位，不能再用）。
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace relay_ws {

  // ws_recv_frame 的 opcode 哨兵值；真正的 WebSocket opcode 是 0x0–0xA，不會撞到
  constexpr std::uint8_t k_timeout = 0xFE;  ///< 還沒收到任何位元組就逾時（連線仍在）
  constexpr std::uint8_t k_closed = 0xFF;  ///< 連線關閉、讀取錯誤、訊框不合法或讀到一半逾時

  struct frame_t {
    std::uint8_t opcode = k_closed;
    std::vector<std::uint8_t> payload;
  };

  /**
   * @brief 讀滿 len 個位元組；逾時就再讀，直到 deadline。
   * @param recv      int(void *buf, int len)：>0 讀到的位元組數、0 對方關閉、<0 錯誤或逾時
   * @param timed_out bool(int n)：recv 回負值時，是不是只是逾時
   * @param now       steady_clock::time_point()
   * @return true＝讀滿；false＝關閉、錯誤或超過 deadline
   */
  template <class Recv, class TimedOut, class Now>
  bool recv_exact(Recv &recv, TimedOut &timed_out, Now &now, std::uint8_t *p, std::size_t len, std::chrono::steady_clock::time_point deadline) {
    std::size_t done = 0;
    while (done < len) {
      const int n = recv(p + done, static_cast<int>(len - done));
      if (n > 0) {
        // §REVIEW-1215 SV-R086：不修——deadline 只在 recv 逾時那一圈檢查，對端持續滴資料時不會到期。每一圈都檢查的話，
        // 合法但收得慢的大訊框（上限 1 MiB、期限 5 秒，慢速或壅塞的 WAN 上收不完）會從「收得完」變成斷線重連，
        // 等於改了調校過的逾時語意；要在真的 relay 連線上量大訊框的到達時間才能決定期限夠不夠。對端是使用者自己設定的 relay。
        done += static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0 || !timed_out(n) || now() >= deadline) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief 讀一個完整的 WebSocket 訊框（只處理 relay 用到的：不分段、server→client 不遮罩，但遮罩也照解）。
   * @param max_payload 酬載上限，超過就當成連線已斷
   * @param mid_frame   讀到第一個位元組之後，等剩下部分的最長時間
   */
  /**
   * @brief §WS-LOSS-1214：把一個遮罩過的 WebSocket 訊框（client→server 必須遮罩，RFC 6455 §5.3）接在 out 後面。
   *        送出執行緒把一批隧道封包的訊框接成一個緩衝區、一次 send；原本 ws_send_frame 每個封包自己組、自己送。
   */
  inline void append_frame(std::vector<std::uint8_t> &out, std::uint8_t opcode, const std::uint8_t *data, std::size_t len, const std::uint8_t mask[4]) {
    out.push_back(static_cast<std::uint8_t>(0x80 | (opcode & 0x0F)));  // FIN + opcode
    if (len < 126) {
      out.push_back(static_cast<std::uint8_t>(0x80 | len));
    } else if (len <= 0xFFFF) {
      out.push_back(0x80 | 126);
      out.push_back(static_cast<std::uint8_t>(len >> 8));
      out.push_back(static_cast<std::uint8_t>(len & 0xFF));
    } else {
      out.push_back(0x80 | 127);
      for (int i = 7; i >= 0; i--) {
        out.push_back(static_cast<std::uint8_t>((static_cast<std::uint64_t>(len) >> (i * 8)) & 0xFF));
      }
    }
    out.insert(out.end(), mask, mask + 4);
    const std::size_t hdr_end = out.size();
    out.resize(hdr_end + len);
    std::uint8_t *dst = out.data() + hdr_end;
    for (std::size_t i = 0; i < len; i++) {
      dst[i] = data[i] ^ mask[i & 3];
    }
  }

  template <class Recv, class TimedOut, class Now>
  frame_t read_frame(Recv recv, TimedOut timed_out, Now now, std::uint64_t max_payload, std::chrono::steady_clock::duration mid_frame) {
    frame_t f;
    std::uint8_t hdr[2];
    const int n = recv(hdr, 1);
    if (n == 0) {
      return f;
    }
    if (n < 0) {
      f.opcode = timed_out(n) ? k_timeout : k_closed;
      return f;
    }
    // 第一個位元組已經讀掉了：從這裡起不能再回 k_timeout
    const auto deadline = now() + mid_frame;
    if (!recv_exact(recv, timed_out, now, hdr + 1, 1, deadline)) {
      return f;
    }
    const std::uint8_t opcode = hdr[0] & 0x0F;
    const bool masked = (hdr[1] & 0x80) != 0;
    std::uint64_t len = hdr[1] & 0x7F;
    if (len == 126) {
      std::uint8_t ext[2];
      if (!recv_exact(recv, timed_out, now, ext, 2, deadline)) {
        return f;
      }
      len = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
    } else if (len == 127) {
      std::uint8_t ext[8];
      if (!recv_exact(recv, timed_out, now, ext, 8, deadline)) {
        return f;
      }
      len = 0;
      for (int i = 0; i < 8; i++) {
        len = (len << 8) | ext[i];
      }
    }
    if (len > max_payload) {
      return f;  // 超過上限：酬載不讀，連線已經不能再用
    }
    std::uint8_t mask[4] = {0, 0, 0, 0};
    if (masked && !recv_exact(recv, timed_out, now, mask, 4, deadline)) {
      return f;
    }
    f.payload.resize(static_cast<std::size_t>(len));
    if (len > 0 && !recv_exact(recv, timed_out, now, f.payload.data(), static_cast<std::size_t>(len), deadline)) {
      f.payload.clear();
      return f;
    }
    if (masked) {
      for (std::size_t i = 0; i < f.payload.size(); ++i) {
        f.payload[i] ^= mask[i & 3];
      }
    }
    if (opcode == 0x8) {  // close
      f.payload.clear();
      return f;
    }
    f.opcode = opcode;
    return f;
  }

}  // namespace relay_ws
