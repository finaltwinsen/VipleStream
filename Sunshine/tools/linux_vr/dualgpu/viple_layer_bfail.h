// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-BFAIL（2026-12-17）第二張卡（B）壞掉時的決策（純函式與小狀態機，不依賴 Vulkan，單元測試直接引入）。
// 用在 layer 的地方在 viple_layer_bfail.inc。
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "../common/viple_vr_ipc_proto.h"

// ── 故障分級 ────────────────────────────────────────────────────────────

/// 數字越大越嚴重；只會往上升。NoMemory：B 還活著，只是配不出記憶體，照常等它把已送出的工作做完；
/// Hung／Lost：不可以再等它，也不可以再碰它正在用的東西
enum class BFault : int {
  None = 0,
  NoMemory = 1,
  Hung = 2,
  Lost = 3,
};

inline constexpr bool b_fault_dead(BFault f) { return f >= BFault::Hung; }

inline constexpr const char *b_fault_name(BFault f) {
  switch (f) {
    case BFault::None: return "none";
    case BFault::NoMemory: return "out of memory";
    case BFault::Hung: return "not responding";
    case BFault::Lost: return "device error";
  }
  return "?";
}

/// 回報給 server 的原因。注入的一律回 DevInjected：server 不可以因此留下會影響之後場次的失敗紀錄
inline constexpr viple_vr_ipc::DegradeReason b_fault_reason(BFault f, bool injected) {
  if (injected) return viple_vr_ipc::DegradeReason::DevInjected;
  switch (f) {
    case BFault::NoMemory: return viple_vr_ipc::DegradeReason::SecondGpuNoMemory;
    case BFault::Hung: return viple_vr_ipc::DegradeReason::SecondGpuStalled;
    case BFault::Lost: return viple_vr_ipc::DegradeReason::SecondGpuFailed;
    case BFault::None: break;
  }
  return viple_vr_ipc::DegradeReason::Unknown;
}

// ── 等 B 的 fence：一段一段等，隨時放得出來 ──────────────────────────────

inline constexpr uint64_t kBWaitSliceNs = 50000000ull;
/// 同一筆在第一張卡已經做完、第二張卡又過了這麼久還沒做完＝卡住。實測正常的等待最長幾十毫秒（2026-12-16 那一輪 114 場的
/// layer.log：上傳前等 B 最長 23 ms、背壓最長 3 ms、B 的 vkQueueSubmit2 最長 64 ms，看門狗的 2 秒門檻一次都沒到），留一百倍。
/// 再短會撞上 Windows 的 TDR（預設 2 秒）：讓驅動先回 VK_ERROR_DEVICE_LOST，原因比較準
inline constexpr uint64_t kBHungNs = 3000000000ull;

enum class BWaitAct : uint8_t {
  Keep,  ///< 再等一段
  Hung,  ///< 判定 B 卡住
  Limit,  ///< 等到上限，但不能怪 B（第一張卡也還沒做完）
};

struct BWaitClock {
  uint64_t stuck_ns = 0;
  uint64_t total_ns = 0;

  /// 一段等完還沒好。slice_ns＝這一段實際過了多久；a_done＝同一筆在第一張卡做完了沒。
  /// B 的提交可以合法地排在「第一張卡讀出來再搬過去」的後面（§DUAL-SHARED，最多 10 秒），所以第一張卡做完之前不算 B 的時間。
  /// 每一段最多算兩倍長：整台電腦睡著再醒來、行程被偵錯器停住，都不可以一次就跳過門檻
  BWaitAct step(uint64_t slice_ns, bool a_done, uint64_t limit_ns) {
    const uint64_t s = slice_ns < 2 * kBWaitSliceNs ? slice_ns : 2 * kBWaitSliceNs;
    total_ns += s;
    if (a_done) stuck_ns += s;
    else stuck_ns = 0;
    if (stuck_ns >= kBHungNs) return BWaitAct::Hung;
    return total_ns >= limit_ns ? BWaitAct::Limit : BWaitAct::Keep;
  }
};

// ── 停分眼之後，第一張卡完整畫過一幀兩眼才送 ─────────────────────────────

/// 停分眼那一刻，有些 command buffer 已經照「第一張卡只畫左眼」錄好了（DXVK 會先錄下一幀）。裡面有這種的幀不送，
/// server 沿用上一對。上限：錄一次一直重送的 command buffer 永遠是舊的，不可以因此整場沒有畫面。
/// 上限要「擋過這麼多幀」而且「從第一個被擋的那一幀起過了這麼久」兩個都成立：只看時間的話，載入場景、編譯 pipeline、驅動處理裝置遺失
/// 卡一下，還沒輪到重新錄過的那一幀就放行了（實測每幀停 650 ms 就送出右眼沒畫的影像）；從停分眼那一刻算起也一樣，
/// 停在載入畫面時要過好幾秒才有第一個擷取幀
inline constexpr uint64_t kStopGateMaxNs = 500000000ull;
inline constexpr uint32_t kStopGateMinHeld = 10;

struct SplitStopGate {
  bool on = false;
  bool timed_out = false;
  bool report = false;  ///< 「第一張卡接手」那一行 log 還沒印
  uint64_t t0 = 0;  ///< 停分眼的時間（只給 log）
  uint64_t first = 0;  ///< 第一個被擋的那一幀（held > 0 才有意義）
  uint32_t held = 0;  ///< 擋了幾幀

  void arm(uint64_t now) {
    *this = {};
    on = report = true;
    t0 = now;
  }

  /// 一幀結束時問：回 true＝這一幀不送。old_cb＝這一幀送出過停分眼之前開始錄的 command buffer
  bool hold(bool old_cb, uint64_t now) {
    if (!on) return false;
    if (!old_cb) {
      on = false;
      return false;
    }
    if (!held) first = now;
    if (held >= kStopGateMinHeld && now >= first && now - first >= kStopGateMaxNs) {
      on = false;
      timed_out = true;
      return false;
    }
    held++;
    return true;
  }
};

// ── server → layer 的命令 ───────────────────────────────────────────────

enum class LayerCmdAct : uint8_t {
  Bad,  ///< 解不開（截斷、大小不對、別的訊息、別的版本）：略過
  Unknown,  ///< 格式對、命令不認得（比較新的 server）：略過
  VerifyNow,
  StopSplit,
};

inline LayerCmdAct layer_cmd_parse(const void *bytes, size_t n, viple_vr_ipc::LayerCommand &out, viple_vr_ipc::Decode *why = nullptr) {
  const viple_vr_ipc::Decode d = viple_vr_ipc::decode_layer_command(bytes, n, out);
  if (why) *why = d;
  if (d != viple_vr_ipc::Decode::Ok) return LayerCmdAct::Bad;
  switch ((viple_vr_ipc::LayerCmd) out.cmd) {
    case viple_vr_ipc::LayerCmd::VerifyNow: return LayerCmdAct::VerifyNow;
    case viple_vr_ipc::LayerCmd::StopSplit: return LayerCmdAct::StopSplit;
    default: return LayerCmdAct::Unknown;
  }
}

// ── 開發用的故障注入（VIPLE_MIRROR_DEV_FAULT=<種類>:<秒>）─────────────────

enum class DevFault : uint8_t {
  None,
  Degrade,  ///< 自己停分眼（B 還活著）
  Stall,  ///< 不再送擷取幀
  BLost,  ///< B 的提交與等待都回 VK_ERROR_DEVICE_LOST
  BHang,  ///< B 的提交永遠做不完（等一顆不會觸發的 semaphore）
  BAlloc,  ///< 在 B 配置記憶體一律失敗
  Badeye,  ///< §DUAL-VERIFY：第二張卡的右眼少畫一部分（核對要抓得到）
  Stale,  ///< §DUAL-VERIFY：核對時第一張卡的右眼少畫一部分（不可判成第二張卡畫錯）
  BBlank,  ///< §DUAL-VERIFY-HARD：核對看到的第二張卡右眼是整片單色（只改縮圖）
  BFreeze,  ///< §DUAL-VERIFY-HARD：核對看到的第二張卡右眼凍在同一張（只改縮圖）
};

struct DevFaultCfg {
  DevFault kind = DevFault::None;
  uint32_t secs = 10;  ///< 第一個擷取幀之後幾秒開始
};

inline DevFaultCfg dev_fault_parse(const char *e) {
  DevFaultCfg c;
  if (!e || !e[0]) return c;
  const char *colon = std::strchr(e, ':');
  const size_t n = colon ? (size_t) (colon - e) : std::strlen(e);
  struct {
    const char *name;
    DevFault kind;
  } static const kTab[] = {
    {"degrade", DevFault::Degrade},
    {"stall", DevFault::Stall},
    {"blost", DevFault::BLost},
    {"bhang", DevFault::BHang},
    {"balloc", DevFault::BAlloc},
    {"badeye", DevFault::Badeye},
    {"stale", DevFault::Stale},
    {"bblank", DevFault::BBlank},
    {"bfreeze", DevFault::BFreeze},
  };
  for (auto &t : kTab)
    if (std::strlen(t.name) == n && std::strncmp(t.name, e, n) == 0) c.kind = t.kind;
  if (c.kind == DevFault::None) return c;
  const int s = colon ? std::atoi(colon + 1) : 10;
  c.secs = s < 0 ? 0u : (uint32_t) s;
  return c;
}

inline constexpr const char *dev_fault_name(DevFault f) {
  switch (f) {
    case DevFault::Degrade: return "停分眼";
    case DevFault::Stall: return "停送擷取幀";
    case DevFault::BLost: return "第二張卡裝置遺失";
    case DevFault::BHang: return "第二張卡卡住";
    case DevFault::BAlloc: return "第二張卡配置失敗";
    case DevFault::Badeye: return "第二張卡的右眼少畫一部分";
    case DevFault::Stale: return "核對時第一張卡的右眼少畫一部分";
    case DevFault::BBlank: return "核對看到的第二張卡右眼整片單色";
    case DevFault::BFreeze: return "核對看到的第二張卡右眼凍住";
    default: return "無";
  }
}
