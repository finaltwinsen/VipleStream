// SPDX-License-Identifier: GPL-3.0-only
// §EYE-INTER：看 shader 的 SPIR-V 回答幾件事（不依賴 Vulkan，單元測試直接引入）：
//   writes：會不會寫到附件以外的地方（storage buffer、storage image、buffer device address）
//   sets：宣告了哪幾個 descriptor set（沒宣告的 set 就算綁著也讀不到）
//   kills：會不會丟掉像素；outs：fragment shader 寫哪幾張顏色附件。兩個都是量測式切斷用的（viple_layer_inter_cut.h）
//
// 為什麼要看：D3D 轉譯層把唯讀的 StructuredBuffer／ByteAddressBuffer 也翻成 STORAGE_BUFFER，只看 descriptor set layout 的型別
// 會把「只是讀一個 buffer」當成「會寫」，那一層與它讀到的所有東西就都變成兩眼都要；另外上一支 pipeline 留下來、
// 這一支根本用不到的 set 也會被當成讀者。
//
// 判斷方法是找實際的寫入指令（store、atomic、image write、copy memory），看它的指標屬於哪種 storage class。
// 任何看不懂的東西（沒見過的 capability、指標來源不明、decoration group）一律回 known=false，呼叫端照舊用保守的判斷。
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace viple_dual_inter {

  struct SpvIo {
    bool known = false;  ///< false＝看不懂，其他欄位不能用
    bool writes = false;
    uint8_t sets = 0;  ///< bit n＝用到 set n
    bool kills = false;  ///< discard、terminate、demote，或強制先做深度測試（occlusion query 在 shader 之前就數完，看不到後面丟掉的）
    uint8_t outs = 0;  ///< bit n＝fragment shader 宣告了 Location n 的輸出（不是 fragment shader 就是 0）
  };

  /// 這些 capability 不會帶來下面沒列到的寫入指令
  inline bool spv_cap_ok(uint32_t c) {
    if (c <= 71) return c != 4 && c != 5 && c != 6 && c != 17 && c != 19 && c != 60;  // 核心（扣掉只有 OpenCL 才有的與 Linkage）
    switch (c) {
      case 4422: case 4423: case 4427: case 4428: case 4429: case 4430: case 4431:  // shading rate、ballot、draw parameters、workgroup 明確配置
      case 4433: case 4434: case 4435: case 4436: case 4437: case 4439: case 4441: case 4442:  // 16 位元儲存、device group、multiview、variable pointers
      case 4445: case 4447: case 4448: case 4449: case 4450:  // sample mask post depth coverage、8 位元儲存
      case 4464: case 4465: case 4466: case 4467: case 4468:  // float controls
      case 5009: case 5010: case 5013: case 5015: case 5254: case 5255: case 5265: case 5282: case 5284: case 5291:  // stencil export、viewport／layer、fully covered…
      case 5301: case 5302: case 5303: case 5304: case 5305: case 5306: case 5307: case 5308: case 5309: case 5310: case 5311: case 5312:  // 非一致索引
      case 5345: case 5346: case 5347:  // Vulkan 記憶體模型、physical storage buffer
      case 5363: case 5372: case 5378: case 5379:  // fragment interlock、demote
      case 5414:  // raw access chain（指標型別照樣看得到）
      case 6016: case 6017: case 6018: case 6019:  // 整數內積
        return true;
      default:
        return false;
    }
  }

  inline SpvIo spv_io(const uint32_t *w, size_t n) {
    SpvIo r;
    if (!w || n < 5 || w[0] != 0x07230203u) return r;
    std::unordered_map<uint32_t, uint32_t> ptr_type;  // 指標型別 → storage class
    std::unordered_map<uint32_t, uint32_t> ptr;  // 結果 id → 型別（只有指標）
    std::unordered_map<uint32_t, uint32_t> loc;  // 結果 id → Location
    bool frag = false;
    // 這個指標寫下去會不會離開 shader。-1＝不知道
    auto ext = [&](uint32_t id) {
      const auto it = ptr.find(id);
      if (it == ptr.end()) return -1;
      switch (ptr_type.at(it->second)) {
        case 3: case 4: case 6: case 7: return 0;  // Output、Workgroup、Private、Function
        case 2: case 11: case 12: case 5349: return 1;  // Uniform（舊的 BufferBlock）、Image（texel pointer）、StorageBuffer、PhysicalStorageBuffer
        default: return -1;
      }
    };
    for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
      if (!wc || i + wc > n) return {};
      const uint32_t *a = w + i;
      uint32_t target = 0;  // 寫入指令的指標
      if (op == 15 && wc >= 4) frag = frag || a[1] == 4;  // OpEntryPoint Fragment
      if (op == 252 || op == 4416 || op == 5380) r.kills = true;  // OpKill、OpTerminateInvocation、OpDemoteToHelperInvocation
      if (op == 16 && wc >= 3 && (a[2] == 9 || a[2] == 5017)) r.kills = true;  // OpExecutionMode EarlyFragmentTests、EarlyAndLateFragmentTestsAMD
      if (op == 71 && wc >= 4 && a[2] == 30) loc[a[1]] = a[3];
      if (op == 59 && wc >= 4 && a[3] == 3)  // Output 變數；decoration 一定在前面
        if (const auto l = loc.find(a[2]); l != loc.end() && l->second < 8) r.outs |= (uint8_t) (1u << l->second);
      switch (op) {
        case 17:  // OpCapability
          if (wc < 2 || !spv_cap_ok(a[1])) return {};
          break;
        case 71:  // OpDecorate … DescriptorSet
          if (wc >= 4 && a[2] == 34) {
            if (a[3] >= 8) return {};
            r.sets |= (uint8_t) (1u << a[3]);
          }
          break;
        case 73: case 74: case 75:  // decoration group：glslang 與轉譯層都不產生
          return {};
        case 32:  // OpTypePointer
          if (wc < 4) return {};
          ptr_type[a[1]] = a[2];
          break;
        case 99:  // OpImageWrite
          r.writes = true;
          break;
        case 62: case 63: case 64: case 228:  // OpStore、OpCopyMemory、OpCopyMemorySized、OpAtomicStore
          if (wc < 2) return {};
          target = a[1];
          break;
        case 229: case 230: case 231: case 232: case 233: case 234: case 235: case 236: case 237: case 238: case 239: case 240: case 241: case 242:  // OpAtomicExchange～Xor
        case 318: case 5614: case 5615: case 6035:  // flag test-and-set、浮點 min／max／add
          if (wc < 4) return {};
          target = a[3];
          break;
        case 319:  // OpAtomicFlagClear
          if (wc < 2) return {};
          target = a[1];
          break;
        case 12:  // OpExtInst：GLSL.std.450 的 Modf（35）與 Frexp（51）經指標回傳第二個結果；別的指令集同號時當成寫，只是比較保守
          if (wc < 5) return {};
          if ((a[4] == 35 || a[4] == 51) && wc >= 7 && ext(a[6]) != 0) r.writes = true;
          break;
        // 其他會產生指標的指令：第一個字是型別、第二個是結果
        case 1: case 55: case 57: case 59: case 60: case 61: case 65: case 66: case 67: case 70: case 83: case 120: case 124: case 169: case 245: case 5398:
          if (wc >= 3 && ptr_type.count(a[1])) ptr[a[2]] = a[1];
          break;
        default:
          break;
      }
      if (target && ext(target) != 0) r.writes = true;  // 來源不明也當成寫
      i += wc;
    }
    if (!frag) r.outs = 0;
    r.known = true;
    return r;
  }
}  // namespace viple_dual_inter
