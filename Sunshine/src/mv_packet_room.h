/**
 * @file src/mv_packet_room.h
 * @brief §MV-PKT-1024（2026-12-18）：小影像封包（1024）的場次送不送動態向量的判斷，以及平面向量多佔幾個影像封包的統計。
 *
 * 只有純計算，不依賴 VipleVr.h、asio 或 session；stream.cpp 把協商值餵進來。單元測試：tests/unit/test_mv_packet_room.cpp。
 *
 * VR（§VR-FRUC-SRV／§VR-GAME-MV 的 T_MV 資料報）：資料報最多 VIPLE_VR_MV_DGRAM_MAX（1200 B），走影像 socket。
 * 2.0.423 以前的 client 影像接收緩衝只有「影像封包大小＋16（影像加密時再＋32）」，封包 1024 的場次收不下，切斷的向量
 * 被當成影像（§VR-MV-TRUNC），所以 2.0.425 起主機對這種場次整場不送。2.0.424 起的 common-c 接收緩衝至少一個資料報，
 * 但一直沒有告訴主機；2.1.29 起 client 在 vrCaps 宣告 VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX，主機看到才照送。
 * 分片大小不能跟著封包縮：client 用「分片編號 × VIPLE_VR_MV_CHUNK_MAX」當位移，改了就是改 wire。
 *
 * 平面（§FLAT-FRUC-SRV）：向量接在 AU 尾端、跟影像一起切片與 FEC，本來就沒有封包大小的限制；這裡只算統計。
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace mv_packet_room {

  /// client 影像接收緩衝的大小：common-c 的 packetSize + MAX_RTP_HEADER_SIZE（16），影像加密時再加 ENC_VIDEO_HEADER（32）
  constexpr int client_video_room(int packetsize, bool video_encrypted) {
    return packetsize + 16 + (video_encrypted ? 32 : 0);
  }

  enum class vr_gate_e {
    fits,  ///< 影像封包夠大，舊 client 也收得下（Tailscale 的 1184、區網的 1392）
    client_declared,  ///< 影像封包比資料報小，但 client 宣告接收緩衝裝得下一個資料報
    too_small,  ///< 影像封包比資料報小、client 也沒宣告：這一場不送（舊 client 會把切斷的向量當影像）
  };

  /// VR 的 T_MV 資料報能不能送。dgram_max＝VIPLE_VR_MV_DGRAM_MAX
  constexpr vr_gate_e vr_gate(int packetsize, bool video_encrypted, bool client_rx_declared, int dgram_max) {
    if (client_video_room(packetsize, video_encrypted) >= dgram_max) {
      return vr_gate_e::fits;
    }
    return client_rx_declared ? vr_gate_e::client_declared : vr_gate_e::too_small;
  }

  constexpr bool vr_gate_sends(vr_gate_e g) {
    return g != vr_gate_e::too_small;
  }

  /// 一張影像切成幾個影像封包（資料片，不含 FEC）。per_packet＝packetsize - sizeof(NV_VIDEO_PACKET)
  constexpr std::size_t data_packets(std::size_t bytes, std::size_t per_packet) {
    return per_packet == 0 ? 0 : (bytes + per_packet - 1) / per_packet;
  }

  /// 接上 added 位元組之後多切出幾個資料片（FEC 片照百分比另外多）
  constexpr std::size_t extra_packets(std::size_t base_bytes, std::size_t added_bytes, std::size_t per_packet) {
    return data_packets(base_bytes + added_bytes, per_packet) - data_packets(base_bytes, per_packet);
  }

  /// §FLAT-FRUC-SRV 的送出統計（只在 videoBroadcastThread 存取）。每張影像 add 一次，到期由呼叫端印一行再 reset
  struct flat_tx_stats_t {
    uint64_t frames = 0;  ///< 這段期間送出的影像張數
    uint64_t with_mv = 0;  ///< 其中尾端接了向量的張數
    uint64_t mv_bytes = 0;  ///< 向量單位的位元組（含 SEI／OBU 的包裝）
    uint64_t base_packets = 0;  ///< 接了向量的那幾張，沒有向量時本來要切幾片（合計）
    uint64_t extra_packets = 0;  ///< 接了向量的那幾張，因為向量多切的片數（合計）
    int64_t window_start_ms = -1;

    /// base_bytes＝影像位元組（含幀標頭）、added＝接上的向量位元組（0＝這張沒有向量）
    void add(std::size_t base_bytes, std::size_t added, std::size_t per_packet) {
      ++frames;
      if (added == 0) {
        return;
      }
      ++with_mv;
      mv_bytes += added;
      base_packets += data_packets(base_bytes, per_packet);
      extra_packets += mv_packet_room::extra_packets(base_bytes, added, per_packet);
    }

    /// 第一次呼叫只記起點；之後滿 period_ms 回 true
    bool due(int64_t now_ms, int64_t period_ms) {
      if (window_start_ms < 0) {
        window_start_ms = now_ms;
        return false;
      }
      return now_ms - window_start_ms >= period_ms;
    }

    double avg_mv_bytes() const {
      return with_mv ? (double) mv_bytes / (double) with_mv : 0.0;
    }

    double avg_base_packets() const {
      return with_mv ? (double) base_packets / (double) with_mv : 0.0;
    }

    double avg_extra_packets() const {
      return with_mv ? (double) extra_packets / (double) with_mv : 0.0;
    }

    void reset(int64_t now_ms) {
      frames = with_mv = mv_bytes = base_packets = extra_packets = 0;
      window_start_ms = now_ms;
    }
  };

}  // namespace mv_packet_room
