/**
 * @file src/audio_heartbeat.h
 * @brief §LOGFIX-1215 LD-038／LD-007：音訊心跳（server→client，0x5512）的線上格式與送出端丟包 log 的節流。
 *
 * 為什麼需要：Windows 主機沒有任何程式在播放時本來就不送音訊封包，client 光看「多久沒收到音訊」分不出
 * 「主機沒聲音」和「音訊在半路不見了」（12-15 匿名 log：30 次中途停音全部是主機沒產生封包）。這則訊息把
 * 主機端的事實（擷取執行緒活著沒有、編了幾個、交給傳輸幾個、被丟掉幾個、離開 QUIC 佇列幾個）每 2 秒
 * 送一次，client 拿來跟自己的接收數比對後分類。
 *
 * 純邏輯、無相依，單元測試直接 include（tests/unit/test_audio_heartbeat.cpp）。
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace audio_hb {
  /// 擷取執行緒的狀態。數值就是線上格式（u8），只能往後加。
  enum capture_state_e : std::uint8_t {
    capture_not_started = 0,  ///< 音訊執行緒還沒進到擷取（還在等 client 的 ping）
    capture_running = 1,  ///< 擷取迴圈在跑（Windows 主機沒聲音時也在跑，只是每個裝置週期逾時一次）
    capture_reinit = 2,  ///< 正在（重新）初始化擷取裝置，這段時間沒有聲音
    capture_exited = 3,  ///< 擷取已經結束，這一場之後不會再有聲音
    capture_disabled = 4,  ///< 主機設定關掉了音訊串流
  };

  constexpr std::uint8_t flag_quic = 0x01;  ///< 音訊目前走 QUIC datagram（quic_left 才有意義）
  constexpr std::uint8_t flag_qstarve = 0x02;  ///< §AUDIO-QSTARVE 判定中：音訊入隊卻沒有離開 QUIC 佇列
  constexpr std::uint8_t flag_continuous = 0x04;  ///< 這個平台靜音時也持續送（Linux，或 client 要求 continuousAudio）

  constexpr std::uint8_t wire_version = 1;
  /// 版本 1 的內容長度。以後加欄位只能接在後面並把長度加大；client 依實際長度決定讀到哪裡。
  constexpr std::size_t wire_size = 32;

  /// 一則心跳的內容。計數都是這一場開始以來的累計（u32，溢位就繞回，client 取差值）。
  /// 單位是「送出端處理的 datagram」：資料封包與 FEC 封包都各算一個。
  struct report_t {
    std::uint8_t flags = 0;
    std::uint8_t capture_state = capture_not_started;
    std::uint16_t tick_age_ms = 0;  ///< 擷取迴圈上一次轉一圈距今多久（running 時才有意義；封頂 65535）
    std::uint16_t last_rtp_seq = 0;  ///< 最後一個資料封包的 RTP 序號
    std::uint32_t encoded = 0;  ///< 送出執行緒拿到並編好序號的 datagram
    std::uint32_t to_quic = 0;  ///< 交給 QUIC 且被接受
    std::uint32_t quic_refused = 0;  ///< 交給 QUIC 但被拒收（連線未就緒）——丟掉了
    std::uint32_t udp = 0;  ///< 走 UDP／通道／多連線送出
    std::uint32_t dropped = 0;  ///< 不知道 client 的連接埠，沒有送
    std::uint32_t quic_left = 0;  ///< 已經離開 QUIC 佇列（入隊－淘汰－還在佇列）
  };

  inline void put_u16(std::uint8_t *p, std::uint16_t v) {
    p[0] = (std::uint8_t) (v & 0xFF);
    p[1] = (std::uint8_t) (v >> 8);
  }

  inline void put_u32(std::uint8_t *p, std::uint32_t v) {
    p[0] = (std::uint8_t) (v & 0xFF);
    p[1] = (std::uint8_t) ((v >> 8) & 0xFF);
    p[2] = (std::uint8_t) ((v >> 16) & 0xFF);
    p[3] = (std::uint8_t) (v >> 24);
  }

  /// 編成線上格式（little-endian）。out 至少 wire_size 位元組。
  inline void encode(const report_t &r, std::uint8_t *out) {
    out[0] = wire_version;
    out[1] = r.flags;
    out[2] = r.capture_state;
    out[3] = 0;
    put_u16(out + 4, r.tick_age_ms);
    put_u16(out + 6, r.last_rtp_seq);
    put_u32(out + 8, r.encoded);
    put_u32(out + 12, r.to_quic);
    put_u32(out + 16, r.quic_refused);
    put_u32(out + 20, r.udp);
    put_u32(out + 24, r.dropped);
    put_u32(out + 28, r.quic_left);
  }

  /// 毫秒數夾進 u16（負值當 0）。
  inline std::uint16_t clamp_age_ms(long long ms) {
    if (ms < 0) {
      return 0;
    }
    return ms > 65535 ? (std::uint16_t) 65535 : (std::uint16_t) ms;
  }

  /// 已離開 QUIC 佇列的累計數＝入隊－淘汰－還在佇列（不會是負的）。
  inline std::uint64_t left_queue(std::uint64_t queued, std::uint64_t trimmed, std::uint64_t in_queue) {
    const std::uint64_t gone = trimmed + in_queue;
    return queued > gone ? queued - gone : 0;
  }

  /**
   * @brief 送出端丟包 log 的節流：第一次丟包馬上印，之後持續丟包時每 interval_ms 印一次（帶累計數）。
   *        只在音訊送出執行緒使用。
   */
  struct drop_log_t {
    static constexpr long long interval_ms = 10000;

    std::uint64_t logged_total = 0;  ///< 上一次印 log 時的累計丟包數
    long long last_log_ms = 0;
    bool ever = false;

    /// dropped_total＝目前累計丟包數。回 true＝這次要印 log。
    bool due(std::uint64_t dropped_total, long long now_ms) {
      if (dropped_total == logged_total) {
        return false;
      }
      if (ever && now_ms - last_log_ms < interval_ms) {
        return false;
      }
      ever = true;
      logged_total = dropped_total;
      last_log_ms = now_ms;
      return true;
    }
  };
}  // namespace audio_hb
