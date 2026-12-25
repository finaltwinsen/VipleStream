/**
 * @file src/audio_fec_delay.h
 * @brief §AUDIO-FEC-DELAY：聲音同位包延後送的純規則。
 *
 * 為什麼要延後：聲音一組 4 個資料包＋2 個同位包，舊主機在第 4 個資料包
 * 之後立刻送同位包；實測外地頭盔多數是連掉 2 包，掃到組尾時同位包一起掉
 * 就補不回來。把同位包延後約 10 ms（跟著下一組的資料包送），短暫 burst
 * 過去後還收得到同位包。5 ms 封包的下一組第 2 個資料包在 10 ms 後送出，
 * 10 ms 封包的下一組第 1 個資料包就在 10 ms 後送出；更長的舊式封包跟第 1
 * 個資料包（至少 10 ms，不硬等 10 ms 而錯過下一個可送的時點）。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/// 5 ms 封包才需要等 2 個資料包；其餘（含缺值）當成 10 ms 以上的封包長度。
static inline int audio_fec_delay_packet_ms(int packet_duration_ms) {
  return packet_duration_ms > 0 ? packet_duration_ms : 5;
}

/// 回傳下一組要等第幾個資料包送出之後才送上一組的同位包（0 起算）。
static inline int audio_fec_delay_follow_index(int packet_duration_ms) {
  return audio_fec_delay_packet_ms(packet_duration_ms) < 10 ? 1 : 0;
}

/// 延後期間要等的資料包數（也就是 log 的 <N>）。
static inline int audio_fec_delay_packets(int packet_duration_ms) {
  return audio_fec_delay_follow_index(packet_duration_ms) + 1;
}

/// 實際延後的毫秒數（5 ms × 2＝10 ms；10 ms × 1＝10 ms），也就是 log 的 <ms>。
static inline int audio_fec_delay_ms(int packet_duration_ms) {
  return audio_fec_delay_packets(packet_duration_ms) * audio_fec_delay_packet_ms(packet_duration_ms);
}

#ifdef __cplusplus
}
#endif
