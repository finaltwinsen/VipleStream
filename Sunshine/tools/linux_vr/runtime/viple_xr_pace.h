// §VR-RT-PACE（2026-12-20）：走我們自己 OpenXR runtime 的場次（雙顯卡 VR 加速、單顯卡的 Windows runtime 路徑、Linux 全部），
// server 怎麼指揮 runtime 的虛擬 vsync：
//   相位鎖定  server 的 LATCH 控制器（src/vr/vr_latch.h）算出的頻率修正（±350 ppm）與定時 burst（±5000 ppm、最久 2 秒）。
//             SteamVR 的場次由 driver 的 pacing 收；runtime 的場次在這之前沒有人收，相位隨機漂。
//   更新率    頭盔的面板在場次中途降一階（144 → 120 → 90 → 72 Hz）時，runtime 的週期跟著換。
//   半速節拍  §VR-HALF-STRIDE：半速場次分頻是 2、遊戲卻畫不到全速時，server 把 stride 寫成 2，runtime 每兩格放行一次 xrWaitFrame，
//             送出間隔回到平均的兩格（不再 1 格、1 格、3 格地跳）。格線本身（週期、相位、頻率修正）不變，維持到分頻變回 1。
// 版面在 viple_xr_track.h：指令＝TrackShm 尾端的 PaceCmd（server 寫），回報＝StampShm 尾端的 PaceAck（runtime 寫；
// Windows 的 tracking 區對 runtime 是唯讀的，所以回報不能放在 TrackShm）。
//
// 新舊混搭（兩邊的版號都沒有動：舊 runtime 要求 TrackShm::version 完全相等）：
//   舊 runtime＋新 server：不讀尾端、不寫回報 → pace_ready() 恆為 false，server 對 client 說「不能中途換」，相位照舊不鎖。
//   新 runtime＋舊 server：尾端是 0，或是路徑式檔案裡上一個新 server 留下的殘值。舊 server 每寫一筆追蹤只加 TrackShm::writes，
//     不會更新 PaceCmd::writes，兩者對不上就不採用 → 完全是原本的節拍。
//
// 這裡只有純函式，不依賴 OpenXR／平台，server、runtime 與單元測試（tests/unit/test_vr_xr_pace.cpp）共用。
// 時間一律是 runtime 的時鐘（ns，見 viple_xr_track.h 檔頭）。
#pragma once

#include "viple_xr_track.h"

#include <algorithm>
#include <cstdint>

namespace viple_xr {

  inline constexpr int32_t kPaceBasePpmMax = 350;  // 同 SteamVR driver 那條路徑（vr_bridge.h 的 set_pacing_ppm）
  inline constexpr int32_t kPaceBurstPpmMax = 5000;
  inline constexpr uint32_t kPaceBurstMaxUs = 2000000;
  inline constexpr uint32_t kPaceMinMhz = 60000;
  inline constexpr uint32_t kPaceMaxMhz = 240000;
  inline constexpr int64_t kPaceAckEveryNs = 100000000ll;  // 沒有變化時多久更新一次 seen_ns（診斷用）

  // ── server 端 ──

  // 新的一場：換 epoch、其餘歸零（上一場的更新率、修正與 stride 都不沿用）。seed＝任何會變的值（現在的時間）
  inline void pace_open(PaceCmd &c, uint64_t seed) {
    const uint32_t prev = c.epoch;
    uint64_t z = seed + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    c = PaceCmd {};
    c.epoch = static_cast<uint32_t>(z ^ (z >> 31));
    while (c.epoch == 0 || c.epoch == prev) {
      c.epoch++;
    }
  }

  inline void pace_set_ppm(PaceCmd &c, int32_t ppm) {
    c.base_ppm = std::clamp(ppm, -kPaceBasePpmMax, kPaceBasePpmMax);
    c.burst_ppm = 0;
    c.burst_until_ns = 0;  // 最新的指令為準：還沒結束的 burst 取消
  }

  inline void pace_set_step(PaceCmd &c, int32_t base_ppm, int32_t burst_ppm, uint32_t burst_us, int64_t now_ns) {
    pace_set_ppm(c, base_ppm);
    if (burst_us == 0) {
      return;
    }
    c.burst_ppm = std::clamp(burst_ppm, -kPaceBurstPpmMax, kPaceBurstPpmMax);
    c.burst_until_ns = now_ns + static_cast<int64_t>(std::min(burst_us, kPaceBurstMaxUs)) * 1000;
  }

  // mhz＝0：回到這一場協商的值。超出範圍回 false（不動）。頻率修正歸零：LATCH 控制器會照新的週期重新起算
  inline bool pace_set_refresh(PaceCmd &c, uint32_t mhz) {
    if (mhz != 0 && (mhz < kPaceMinMhz || mhz > kPaceMaxMhz)) {
      return false;
    }
    c.hz_mhz = mhz;
    c.hz_gen++;
    pace_set_ppm(c, 0);
    return true;
  }

  // 每幾格放行一次（0/1＝每格照舊、2＝每兩格一次）。超過 2 夾到 2，不要把不認得的值寫進共享區
  inline void pace_set_stride(PaceCmd &c, uint32_t stride) {
    c.stride = std::min(stride, 2u);
  }

  inline int32_t pace_ppm_at(const PaceCmd &c, int64_t now_ns) {
    return now_ns < c.burst_until_ns ? c.burst_ppm : c.base_ppm;
  }

  // 這一場接上過認得指令的 runtime。別場留下的回報 epoch 對不上。
  // 不看 seen_ns 有多舊：遊戲讀取畫面時會幾秒不呼叫 xrWaitFrame，但指令留在共享區，下一次呼叫一定照做；那時說「不能換」只會讓
  // 頭盔的模式表重建，或讓剛好撞上的要求被拒絕、整場停用
  inline bool pace_ready(const PaceCmd &c, const PaceAck &a) {
    return c.epoch != 0 && a.epoch == c.epoch;
  }

  // runtime 已經套用的更新率（mHz）；0＝還沒套用最新的要求、或這一場沒有要求過（跑協商的值）
  inline uint32_t pace_live_mhz(const PaceCmd &c, const PaceAck &a) {
    return c.epoch != 0 && a.epoch == c.epoch && a.hz_gen == c.hz_gen ? a.hz_mhz : 0u;
  }

  // ── runtime 端 ──

  // 這一筆追蹤帶的指令能不能用。track_ok＝有場次在跑、收過追蹤（viple_openxr.cpp 的 Track::ok）
  inline bool pace_cmd_valid(const TrackShm &t, bool track_ok) {
    const PaceCmd &c = t.pace;
    return track_ok && c.epoch != 0 && c.writes == t.writes && (c.hz_mhz == 0 || (c.hz_mhz >= kPaceMinMhz && c.hz_mhz <= kPaceMaxMhz)) &&
           c.base_ppm >= -kPaceBasePpmMax && c.base_ppm <= kPaceBasePpmMax && c.burst_ppm >= -kPaceBurstPpmMax && c.burst_ppm <= kPaceBurstPpmMax && c.stride <= 2;
  }

  // 標稱週期：指令要求的更新率，沒有就是設定檔／協商的 cfg_hz（和原本的算法逐位元相同）
  inline int64_t pace_nominal_ns(const PaceCmd *cmd, double cfg_hz) {
    if (cmd != nullptr && cmd->hz_mhz != 0) {
      return static_cast<int64_t>(1000000000000ull / cmd->hz_mhz);
    }
    return static_cast<int64_t>(1e9 / cfg_hz);
  }

  // 這一格的週期。ppm > 0 是週期變長（同 SteamVR driver 的 pacing）。burst_until_ns 離現在超過上限＝時鐘不對，不採用
  inline int64_t pace_period_ns(const PaceCmd *cmd, double cfg_hz, int64_t now_ns) {
    const int64_t nominal = pace_nominal_ns(cmd, cfg_hz);
    if (cmd == nullptr) {
      return nominal;
    }
    const bool sane = cmd->burst_until_ns - now_ns <= static_cast<int64_t>(kPaceBurstMaxUs) * 1000;
    return nominal + nominal * static_cast<int64_t>(sane ? pace_ppm_at(*cmd, now_ns) : cmd->base_ppm) / 1000000;
  }

  struct WaitPlan {
    int64_t target = 0;  // xrWaitFrame 睡到這一刻；predictedDisplayTime＝target＋週期
    int64_t next = 0;  // 下一格
    int64_t off_ns = -1;  // §VR-LATCH-ONTIME：target 離最近的格線多遠（0＝在格線上）；-1＝沒有格線
  };

  // 實際每幾格放行一次：只有明確的 2 是每兩格，0/1（舊 server 在原 pad 欄位寫 0）與沒有指令都是每格
  inline uint32_t pace_effective_stride(const PaceCmd *cmd) {
    return cmd != nullptr && cmd->stride == 2 ? 2u : 1u;
  }

  // stride 變了的時候，把「下一格」從舊步長的格線上挪到新步長的格線上，並保持上一格的格線位置：
  // 下一格＝上一格的格線＋新步長（上一格的格線＝next_ns－舊步長）。不挪的話切進 2 會先用一格的間隔放行、切回 1 會多等一格。
  // next_ns＝0（第一次）或週期不對（≤0）時不動，交給 pace_wait 自己對齊。
  inline int64_t pace_stride_adjust_next(int64_t next_ns, int64_t period_ns, uint32_t old_stride, uint32_t new_stride) {
    if (next_ns == 0 || period_ns <= 0) {
      return next_ns;
    }
    return next_ns - period_ns * (old_stride == 2 ? 2 : 1) + period_ns * (new_stride == 2 ? 2 : 1);
  }

  // xrWaitFrame 的節拍。next_ns＝上一次排的下一格（0＝第一次）。
  //   grid＝false（沒有指令可用）：原本的行為——遲到就從現在重新起算，格線跟著遊戲跑。
  //   grid＝true：遲到時照樣馬上放行，但下一格仍在原本的格線上。遲到就重新起算的話，遊戲每掉一拍虛擬 vsync 的相位就跳一次，
  //     server 鎖好的相位（每秒最多修 200 us）永遠追不回來。放行的次數不減少：只有早到的時候才等。
  //     停再久也一樣（讀取、卡頓常超過 4 格）：真的面板不會因為程式卡住就換相位。
  //   stride＝2（§VR-HALF-STRIDE）：格線仍是每一格（週期、相位與頻率修正都不變），只是步長改成兩格放行一次；
  //     遲到一樣馬上放行，下一格回到原本兩格一次的格線上。grid＝false 時 stride 不成立（沒有指令就沒有這個設定），步長照舊一格。
  inline WaitPlan pace_wait(int64_t next_ns, int64_t now_ns, int64_t period_ns, bool grid, uint32_t stride = 1) {
    WaitPlan p;
    const int64_t step_ns = grid && stride == 2 ? period_ns * 2 : period_ns;
    if (next_ns == 0 || (!grid && next_ns < now_ns - 4 * period_ns)) {
      next_ns = now_ns;  // 第一次、或沒有格線時落後太多：重新對齊
    }
    if (next_ns >= now_ns) {
      p.target = next_ns;
      p.next = next_ns + step_ns;
      p.off_ns = grid ? 0 : -1;
      return p;
    }
    p.target = now_ns;
    p.next = grid ? next_ns + ((now_ns - next_ns) / step_ns + 1) * step_ns : now_ns + period_ns;
    if (grid) {
      p.off_ns = std::min(p.next - now_ns, now_ns - (p.next - step_ns));
    }
    return p;
  }

  // §VR-LATCH-ONTIME：放進戳記（StampEntry::late_code）的值：0＝不知道（舊 runtime 一直寫 0），其餘＝離最近的格線幾 us ＋1。
  // server 的 LATCH 控制器只拿格線上的影像量相位，判定在 src/vr/vr_host_phase.h
  inline uint32_t pace_late_code(const WaitPlan &p) {
    return p.off_ns < 0 ? 0u : static_cast<uint32_t>(std::min<int64_t>(p.off_ns / 1000, 1000000)) + 1u;
  }

  // xrWaitFrame 回報的 predictedDisplayTime。last_ns＝上一次回報的值（0＝沒有）。period_ns 恆為面板週期：
  // stride＝2 時放行時刻改成兩格一次，回報值仍是「放行時刻＋一個面板週期」（不跟著變兩格，見 viple_openxr.cpp 的 predictedDisplayPeriod 一併決定的理由）。
  //   grid＝false：原本的「放行時刻＋週期」。
  //   grid＝true：遲到的一格放行後，下一個格點可能緊接著就到，兩次放行差不到 1 us；週期這時又變短（burst 結束、換回較高的更新率）
  //     還會算出比上一格更早的時刻。OpenXR 要求它遞增，有的遊戲也拿兩格的差當經過時間，所以至少隔半個週期（下一格就回到格線，不累積）。
  inline int64_t pace_display_ns(int64_t target_ns, int64_t period_ns, int64_t last_ns, bool grid) {
    const int64_t t = target_ns + period_ns;
    return grid && last_ns != 0 ? std::max(t, last_ns + period_ns / 2) : t;
  }

}  // namespace viple_xr
