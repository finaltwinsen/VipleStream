/**
 * @file src/tailscale_path.h
 * @brief §TS-PATH：串流對象走 Tailscale 中繼時，自動嘗試恢復直連。
 *
 * 只在 client 位址落在 100.64.0.0/10 時啟動。模組自己持有狀態，不引用 session。
 */
#pragma once

#include <cstdint>
#include <string>

namespace tailscale_path {

  /// 回傳這次監看的代號（不是 Tailscale 位址回 0）
  std::uint64_t on_session_start(const std::string &client_ip);

  /// 只有 gen 仍是目前那一次監看時才停；gen==0 什麼都不做。必須立刻返回：只改狀態＋notify，不可 join、不可 sleep。
  void on_session_end(std::uint64_t gen);
  /// §ABR-PATH-UPGRADE：到目前為止「中繼 → 直連」發生過幾次（行程累計，只增不減）。碼率控制用它知道路徑換了
  std::uint64_t direct_upgrade_count();

  /// §TS-RELAY-RATE：到目前為止「進入中繼」發生過幾次（開場第一次讀到就在中繼、或從直連掉到中繼都算；行程累計，只增不減）
  std::uint64_t relay_entry_count();
  /// §TS-RELAY-RATE：代號 gen 的那一次監看目前看到的是不是 DERP 中繼。還沒讀到狀態、已經結束、gen==0、
  /// 經由 UDP peer relay（不是 DERP，容量不受那個限制）都回 false。只讀 atomic
  bool on_relay(std::uint64_t gen);
  /// §TS-RELAY-RATE：同上，目前看到的是不是直連
  bool on_direct(std::uint64_t gen);
  /// §TS-RELAY-RATE：最近 30 秒內看到 client_ip 在中繼上（上一場的監看、或 request_punch 讀到的最後狀態）。
  /// 場次剛開始、這一場的監看還沒讀到狀態時，用它決定要不要從低碼率起步
  bool recently_on_relay(const std::string &client_ip);

  /// §TS-RELAY：request_punch 的結果
  enum class punch_e {
    started,        ///< 已經丟到背景做（讀狀態；在中繼上就 restun＋ping）
    watching,       ///< 這個對象已經有場次在監看，那邊自己會重複打
    not_tailscale,  ///< 位址不在 100.64.0.0/10：什麼都不做
    rate_limited,   ///< 距離上一次不到 2 秒
    busy,           ///< 上一次還沒做完
    unavailable,    ///< 關機中、或執行緒起不來
  };
  struct punch_reply_t {
    punch_e result = punch_e::unavailable;
    int path = -1;  ///< 最近一次看到的路徑：-1 不知道、0 直連、1 中繼（是上一輪的結果，這一輪還在背景做）
  };
  /// §TS-RELAY：沒有場次時，請這台 host 對 client_ip 打一輪洞（已配對的 client 在開串流之前呼叫，見 nvhttp 的 /viple/tspunch）。
  /// 立刻返回；整個行程同時最多一輪、兩輪之間至少 2 秒。只做 status、restun、ping，不 rebind。
  punch_reply_t request_punch(const std::string &client_ip);
  const char *punch_name(punch_e result);

  /// §TS-ALWAYS：已配對的 client 每次送請求來都可以呼叫（主機清單每 3 秒問一次狀態、影片模式一直要資料）。
  /// 自己管節奏：直連時每 20 秒看一次狀態；中繼時照 ts_retry 的間隔打洞（前 30 秒每 3 秒、之後 10 秒、5 分鐘後 60 秒）。
  /// 有場次在監看這個對象、不是 Tailscale 位址就什麼都不做。立刻返回，可以從任何執行緒呼叫。
  void keep_direct(const std::string &client_ip);

  /// §TS-UNATTENDED：Windows 的 Tailscale 正在用、但沒開 Run unattended（鎖定、登出、常駐程式被關掉就斷線，外面的裝置
  /// 連不回來）。會執行一次 tailscale 指令，最多等 10 秒，不要在串流執行緒呼叫。沒裝、讀不到、不是 Windows 都回 false
  bool stops_when_locked();

}  // namespace tailscale_path
