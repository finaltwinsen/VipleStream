// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER 的 compute 節點（VIPLE_MIRROR_INTER_CS，預設關）：不依賴 Vulkan 的部分，單元測試直接引入。
// 接到 Vulkan 的部分在 viple_layer_inter.inc；往回推與猜錯核對沿用 viple_layer_inter.h 的 Tracker。
//
// 一筆 compute dispatch 要當成鏈上的節點，條件比照任務書：
//   - 只寫 storage image，讀 sampled image、storage image（OpImageRead）或 uniform（push constant／UBO）。
//   - 寫 storage buffer／texel buffer、用 atomic（含 append 計數器，它在 SPIR-V 裡就是對 buffer 的 atomic）、
//     讀 storage buffer、看不懂的 SPIR-V、間接 dispatch、讀到上一幀的內容（跨幀保留）、CPU 讀回、
//     bindless／updateAfterBind 看不到綁了什麼、次級 command buffer、輸出兩眼都用、
//     範圍蓋不滿的輸出影像沒有一張能證明蓋滿：notify 的那一筆兩張卡都做（fail-open）。
// 兩眼都用與 CPU 讀回在錄製當下看不到未來，由 Tracker 的圖在後面讀到的時候定性（needs＝3）：
// 這裡的 CsFacts 只是同一套原因的純邏輯版本，Tracker 會把圖上的結果對回這幾個原因統計。
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "viple_layer_inter_spv.h"

namespace viple_dual_inter {

  /// 一筆 dispatch 沒能只給一張卡的原因（照 cs_classify 判斷的順序；統計與測試共用）
  enum CsWhy : uint8_t {
    kCsOk,
    kCsSecondary,     ///< 次級 command buffer：錄製順序不是執行順序，不能當節點
    kCsBindless,      ///< 用到的 set 是 updateAfterBind／variable descriptor count：看不到綁了什麼
    kCsUnknown,       ///< SPIR-V 看不懂（或沒有這支 pipeline 的資訊）
    kCsBufferWrite,   ///< 寫 storage buffer（含 texel pointer 的 store、物理位址指標）
    kCsTexel,         ///< 讀或寫 texel buffer（Dim＝Buffer 的 image）
    kCsAtomic,        ///< 用到 atomic／append 計數
    kCsBufferRead,    ///< 讀 storage buffer（往回推要追 buffer 的寫者，圖裡沒有）
    kCsIndirect,      ///< 間接 dispatch：組數在 GPU 上才知道（連 CPU 寫的參數也一併退回，見 inc）
    kCsCrossFrame,    ///< 讀到上一幀寫的內容（TAA 歷史、自動曝光累積那種先讀後寫）
    kCsCpuReadback,   ///< 寫出的影像被 CPU 讀回去（拷到 buffer）
    kCsBothEyes,      ///< 寫出的影像兩眼都用（同一筆寫兩張、兩眼各讀一張也算）
    kCsNoOutput,      ///< 沒有寫任何 storage image：沒有輸出可以往下推，就不是鏈上的節點
    kCsUntracked,     ///< 寫的影像追蹤不到（Array／mip／XR swapchain／眼睛貼圖／非附件用途）
    kCsPartial,       ///< 寫的範圍不能證明蓋滿：舊內容還看得到，當成部分覆寫
    kCsNotReady,      ///< 這一筆現在不能只給一張卡（第二張卡沒在錄、query 進行中、taint 保護關著…）
    kCsLearning,      ///< 讀者還沒看清楚（學滿之前）
    kCsWhys,
  };
  inline const char *cs_why_name(uint8_t n) {
    static const char *const k[] = {"ok",        "secondary",   "bindless",     "unknown",     "buffer-write", "texel-buffer", "atomic",
                                    "buffer-read", "indirect",    "cross-frame",  "cpu-readback", "both-eyes",    "no-output",    "untracked-output",
                                    "partial",     "not-ready",   "learning"};
    return n < kCsWhys ? k[n] : "?";
  }

  /// compute shader 的 SPIR-V 統計（spv_cs_io 的結果；known=false 時其他欄位不要用）
  struct CsIo {
    bool known = false;
    bool compute = false;  ///< 有 GLCompute entry point
    uint32_t lx = 0, ly = 0, lz = 0;  ///< LocalSize（0＝不知道，spec constant 就算不知道）
    uint8_t sets = 0;                 ///< bit n＝宣告了 descriptor set n
    bool img_write = false;           ///< OpImageWrite 寫一般 storage image
    bool img_read = false;            ///< OpImageRead 讀 storage image
    bool texel = false;               ///< 對 Dim＝Buffer 的 image 讀或寫（texel buffer）
    bool buf_write = false;           ///< store／copy／atomic 以外的方式寫到外部記憶體
    bool buf_read = false;            ///< 從 storage buffer 載入（UBO 不算）
    bool atomic = false;              ///< 任何 atomic 指令（append 計數器也是）
  };

  /// 一筆 dispatch 的事實（由 inc 從 Vulkan 側收齐，cs_classify 只做判斷）
  struct CsFacts {
    bool spv_known = false;   ///< CsIo 看得懂
    bool img_write = false;   ///< shader 會寫 storage image
    bool texel = false;       ///< shader 讀或寫 texel buffer
    bool buf_write = false;   ///< shader 會寫 storage buffer
    bool buf_read = false;    ///< shader 會讀 storage buffer
    bool atomic = false;      ///< shader 用 atomic
    bool indirect = false;    ///< vkCmdDispatchIndirect
    bool secondary = false;   ///< 在次級 command buffer 裡
    bool bindless = false;    ///< 用到的 set 看不到綁了什麼（updateAfterBind／variable count／缺 set）
    bool cross_frame = false; ///< 讀的影像是上一幀寫的（或是寫的影像同時也是這筆在讀的跨幀影像）
    bool cpu_readback = false;  ///< 寫的影像已知會被 CPU 讀回
    bool both_eyes = false;     ///< 寫的影像已知兩眼都用
    bool has_output = false;    ///< 有 storage image 實際綁著可追蹤
    bool untracked_output = false;  ///< 寫的影像有一張不能追蹤
    bool partial = false;       ///< 某一張輸出不能證明這一筆蓋滿
  };

  /// groups 個 group、每 group local 個 invocation 蓋不蓋得滿 need 個 texel（只能證明組數夠，shader 內部分支證明不了）
  inline bool cs_covers(uint32_t groups, uint32_t local, uint32_t need) { return groups && local && (uint64_t) groups * local >= need; }

  /// 判斷一筆 dispatch 能不能當成只寫影像的節點。回 kCsOk＝可以（還要看圖推不推得出單眼）；其餘照順序是第一個攔路的原因
  inline uint8_t cs_classify(const CsFacts &f) {
    if (f.secondary) return kCsSecondary;
    if (f.bindless) return kCsBindless;
    if (!f.spv_known) return kCsUnknown;
    if (f.buf_write) return kCsBufferWrite;
    if (f.texel) return kCsTexel;
    if (f.atomic) return kCsAtomic;
    if (f.buf_read) return kCsBufferRead;
    if (f.indirect) return kCsIndirect;
    if (f.cross_frame) return kCsCrossFrame;
    if (f.cpu_readback) return kCsCpuReadback;
    if (f.both_eyes) return kCsBothEyes;
    if (!f.img_write) return kCsNoOutput;
    if (!f.has_output || f.untracked_output) return kCsUntracked;
    if (f.partial) return kCsPartial;
    return kCsOk;
  }

  /// 看 compute shader 的 SPIR-V 回答 CsIo。任何看不懂的（capability、截斷的指令、來源不明的寫入目標、
  /// 入口不是 compute）一律 known=false，呼叫端照舊兩張卡都做。
  inline CsIo spv_cs_io(const uint32_t *w, size_t n) {
    CsIo r;
    if (!w || n < 5 || w[0] != 0x07230203u) return r;
    std::unordered_map<uint32_t, uint32_t> ptr_sc, ptr_elem, img_dim, arr_elem, val_type, konst;
    std::unordered_set<uint32_t> buf_blocks;
    bool bad_entry = false;
    auto unwrap = [&](uint32_t t) {
      for (int s = 0; s < 8; s++) {
        const auto a = arr_elem.find(t);
        if (a == arr_elem.end()) break;
        t = a->second;
      }
      return t;
    };
    // 這個 id 存的是哪一種記憶體：0 本地（workgroup／private／function／output／push constant）、1 uniform、2 buffer、-1 不知道
    auto mem_of = [&](uint32_t id) -> int {
      const auto it = val_type.find(id);
      if (it == val_type.end()) return -1;
      const auto sc = ptr_sc.find(it->second);
      if (sc == ptr_sc.end()) return -1;
      switch (sc->second) {
        case 3: case 4: case 6: case 7: case 9: return 0;
        case 2: return buf_blocks.count(unwrap(ptr_elem[it->second])) ? 2 : 1;
        case 10: case 11: case 12: case 5349: return 2;  // AtomicCounter、Image（texel pointer）、StorageBuffer、PhysicalStorageBuffer
        default: return -1;
      }
    };
    auto dim_of = [&](uint32_t id) -> int {
      const auto it = val_type.find(id);
      if (it == val_type.end()) return -1;
      const auto d = img_dim.find(it->second);
      if (d != img_dim.end()) return (int) d->second;
      const auto p = ptr_elem.find(it->second);
      if (p == ptr_elem.end()) return -1;
      const auto e = img_dim.find(unwrap(p->second));
      return e == img_dim.end() ? -1 : (int) e->second;
    };
    for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (!wc || i + wc > n) return {};
      const uint32_t *a = w + i;
      if (op == 15 && wc >= 2) {  // OpEntryPoint
        if (a[1] == 5) r.compute = true;
        else bad_entry = true;
      }
      if (op == 16 && wc >= 6 && a[2] == 17) r.lx = a[3], r.ly = a[4], r.lz = a[5];  // OpExecutionMode LocalSize
      if (op == 331 && wc >= 6 && a[2] == 38) {                                      // OpExecutionModeId LocalSizeId
        const auto x = konst.find(a[3]), y = konst.find(a[4]), z = konst.find(a[5]);
        if (x != konst.end() && y != konst.end() && z != konst.end()) r.lx = x->second, r.ly = y->second, r.lz = z->second;
      }
      if ((op >= 227 && op <= 242) || op == 318 || op == 319 || op == 5614 || op == 5615 || op == 6035) r.atomic = true;
      switch (op) {
        case 17:  // OpCapability
          if (wc < 2 || !spv_cap_ok(a[1])) return {};
          break;
        case 43:  // OpConstant
          if (wc >= 4) konst[a[2]] = a[3];
          break;
        case 71:  // OpDecorate
          if (wc >= 4 && a[2] == 34) {
            if (a[3] >= 8) return {};
            r.sets |= (uint8_t) (1u << a[3]);
          } else if (wc >= 3 && a[2] == 3)
            buf_blocks.insert(a[1]);  // BufferBlock（BufferBlock 的 struct 才是 storage buffer；Block 是 UBO）
          break;
        case 73: case 74: case 75:  // decoration group
          return {};
        case 25:  // OpTypeImage：a[1] 結果、a[3] Dim
          if (wc >= 4) img_dim[a[1]] = a[3];
          break;
        case 28: case 29:  // OpTypeArray／RuntimeArray
          if (wc >= 3) arr_elem[a[1]] = a[2];
          break;
        case 32:  // OpTypePointer
          if (wc < 4) return {};
          ptr_sc[a[1]] = a[2], ptr_elem[a[1]] = a[3];
          break;
        case 98: case 320: {  // OpImageRead／OpImageSparseRead：a[3] 是 image
          if (wc < 4) return {};
          const int d = dim_of(a[3]);
          if (d == 5) r.texel = true;
          else if (d >= 0) r.img_read = true;
          else return {};
          break;
        }
        case 99: {  // OpImageWrite：a[1] 是 image
          if (wc < 2) return {};
          const int d = dim_of(a[1]);
          if (d == 5) r.texel = true;
          else if (d >= 0) r.img_write = true;
          else return {};
          break;
        }
        case 61:  // OpLoad
          if (wc >= 4 && mem_of(a[3]) == 2) r.buf_read = true;
          break;
        case 62:  // OpStore
          if (wc < 2) return {};
          if (mem_of(a[1]) != 0) r.buf_write = true;  // 來源不明也當成寫（uniform 的指標寫下去只會是舊 BufferBlock）
          break;
        case 63: case 64:  // OpCopyMemory／Sized
          if (wc < 3) return {};
          if (mem_of(a[1]) != 0) r.buf_write = true;
          break;
        case 12:  // OpExtInst
          if (wc < 5) return {};
          if ((a[4] == 35 || a[4] == 51) && wc >= 7 && mem_of(a[6]) != 0) r.buf_write = true;
          break;
        default:
          break;
      }
      // 會產生新值（特別是載入結果與 access chain）的指令記下它的型別，後面認指標與 image 才認得出來
      switch (op) {
        case 1: case 55: case 57: case 59: case 60: case 61: case 65: case 66: case 67: case 70: case 83: case 120: case 124: case 169: case 245: case 5398:
          if (wc >= 3) val_type[a[2]] = a[1];
          break;
        default:
          break;
      }
      i += wc;
    }
    if (!r.compute || bad_entry) return {};
    r.known = true;
    return r;
  }
}  // namespace viple_dual_inter
