/**
 * @file src/audio_fec_delay.h
 * @brief §AUDIO-FEC-DELAY：聲音同位包延後送的純規則。
 *
 * 聲音一組 4 個資料包＋2 個同位包，原本兩個同位包緊跟在第 4 包之後送出；線路多半一次連掉 2 包，掃到組尾時
 * 同位包一起掉，那一組就補不回來。改成各自晚一點送：5 ms 封包時，第 1 個跟在下一組第 1 包後面（晚 5 ms）、
 * 第 2 個跟在下一組第 2 包後面（晚 10 ms）。
 *
 * 為什麼不兩個都晚 10 ms：只掉 1 包時，第 1 個同位包到了就能補，越晚到、播放端要留的緩衝越深。模擬（連掉為主、
 * 緩衝 25 ms）每分鐘聽得到的斷音：都立刻送 89、分開送 58、都晚 10 ms 79；緩衝 30 ms 以上分別是 89、41、37。
 *
 * 封包本身就 10 ms 以上時（慢的裝置、低碼率），第 1 個照舊立刻送、第 2 個跟在下一組第 1 包後面。兩個都晚的話，只掉
 * 1 包也要多等 10 ms，一次交出的量會碰到播放端的上限（桌面 30 ms、Android 40 ms）而被丟，模擬裡整體沒有變好。
 * client 的等待規則（RtpAudioQueue.c）只看最後一個同位包跟著誰，要跟這裡一致。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/// 第 parity 個同位包要跟在下一組第幾個資料包後面送（0 起算）；-1＝不延後，這一組送完立刻送
static inline int audio_fec_delay_follow_index(int parity, int packet_duration_ms) {
  return packet_duration_ms >= 10 ? parity - 1 : parity;
}

/// 第 parity 個同位包比原本晚幾毫秒送
static inline int audio_fec_delay_ms(int parity, int packet_duration_ms) {
  const int packet_ms = packet_duration_ms > 0 ? packet_duration_ms : 5;
  return (audio_fec_delay_follow_index(parity, packet_duration_ms) + 1) * packet_ms;
}

#ifdef __cplusplus
}
#endif
