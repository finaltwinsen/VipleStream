// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marcelo Guibout
// 移植自 neural-coprocessor src/adapter_selection.cpp（MIT License，Copyright (c) 2026
// Marcelo Guibout）。修改：原檔的 choose_adapter() 只做「排除 game LUID、其餘候選唯一」
// 的政策；本檔改成強卡／弱卡雙名稱比對、加入 DXGI 列舉、以 VendorId 0x10DE 限制弱卡，
// 並在候選不唯一時明確拒絕（不猜測）。原本的 R189-A 多螢幕 tiebreak 不需要，已移除。
/**
 * @file adapter_selection.cpp
 * @brief 依 DXGI 列舉結果選出強卡與弱卡。
 */
#include "adapter_selection.h"

#include <cctype>

namespace probe {

  namespace {
    std::string lower_ascii(std::string s) {
      for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      return s;
    }

    bool name_matches(const DXGI_ADAPTER_DESC1 &desc, const std::string &needle) {
      if (needle.empty()) {
        return false;
      }
      const std::string hay = lower_ascii(narrow(desc.Description));
      return hay.find(lower_ascii(needle)) != std::string::npos;
    }
  }

  bool luid_equal(const LUID &a, const LUID &b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
  }

  std::vector<adapter_entry> enumerate_adapters() {
    com_ptr<IDXGIFactory1> factory;
    // CreateDXGIFactory1／EnumAdapters1 不需要 window station，Session 0 可用
    throw_if_failed(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1");

    std::vector<adapter_entry> out;
    for (unsigned i = 0;; ++i) {
      IDXGIAdapter1 *raw = nullptr;
      if (factory->EnumAdapters1(i, &raw) == DXGI_ERROR_NOT_FOUND) {
        break;
      }
      if (raw == nullptr) {
        break;
      }

      DXGI_ADAPTER_DESC1 desc {};
      if (FAILED(raw->GetDesc1(&desc))) {
        raw->Release();
        continue;
      }

      adapter_entry e;
      e.index = i;
      e.desc = desc;
      e.luid = desc.AdapterLuid;
      e.excluded = ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) || desc.VendorId == 0x1414;
      out.push_back(e);
      raw->Release();
    }
    return out;
  }

  adapter_choice choose_adapters(const std::vector<adapter_entry> &entries,
                                 const std::string &strong_match,
                                 const std::string &weak_match,
                                 bool need_weak,
                                 bool weak_nvidia_only,
                                 int force_strong_index,
                                 int force_weak_index) {
    adapter_choice out;

    // 排除軟體轉接器與 0x1414；剩下才是實體卡
    std::vector<unsigned> hardware;
    for (unsigned i = 0; i < entries.size(); ++i) {
      if (!entries[i].excluded) {
        hardware.push_back(i);
      }
    }
    if (hardware.empty()) {
      out.error = "no hardware adapters found";
      return out;
    }
    // §REVIEW-1215 R088：--mode strong 不需要弱卡，need_weak=false 時單一硬體轉接器也要能選強卡做基線
    if (need_weak && hardware.size() < 2) {
      out.error = "need at least two hardware adapters, found " + std::to_string(hardware.size());
      return out;
    }

    // 強卡：名稱比對必須恰好命中一張（除錯時可用 DXGI index 直接指定）
    if (force_strong_index >= 0) {
      if (static_cast<size_t>(force_strong_index) >= entries.size() || entries[force_strong_index].excluded) {
        out.error = "forced strong adapter index is invalid or excluded";
        return out;
      }
      out.strong_index = static_cast<unsigned>(force_strong_index);
    }
    else {
      std::vector<unsigned> strong_hits;
      for (unsigned i : hardware) {
        if (name_matches(entries[i].desc, strong_match)) {
          strong_hits.push_back(i);
        }
      }
      // DXGI 有時會把同一張實體卡列兩次（本機 host 的 5060 Ti 就是兩筆、名稱／
      // DeviceId／VRAM 完全相同、LUID 不同）。這種情形折成第一筆，不算歧義；
      // 只要有一項不同就仍然拒絕猜測。
      if (strong_hits.size() > 1) {
        const auto &first = entries[strong_hits.front()].desc;
        bool same_card = true;
        for (unsigned i : strong_hits) {
          const auto &d = entries[i].desc;
          if (d.VendorId != first.VendorId || d.DeviceId != first.DeviceId ||
              d.DedicatedVideoMemory != first.DedicatedVideoMemory) {
            same_card = false;
            break;
          }
        }
        if (same_card) {
          // §REVIEW-1215 R088：不修——兩張同型號實體卡會被折成第一筆；多比其他欄位無法在有重複列舉的主機上驗證，判錯會讓預設啟動直接被拒，這種主機請用 --strong-index
          strong_hits.resize(1);
        }
      }
      if (strong_hits.size() != 1) {
        out.error = "strong adapter match \"" + strong_match + "\" hit " + std::to_string(strong_hits.size()) + " adapters";
        return out;
      }
      out.strong_index = strong_hits.front();
    }
    const LUID strong_luid = entries[out.strong_index].luid;

    if (!need_weak) {
      out.valid = true;
      return out;
    }

    // 弱卡：NVIDIA、不同 LUID、名稱比對，且必須恰好一張（除錯時可用 DXGI index 直接指定）
    if (force_weak_index >= 0) {
      if (static_cast<size_t>(force_weak_index) >= entries.size() || entries[force_weak_index].excluded ||
          luid_equal(entries[force_weak_index].luid, strong_luid)) {
        out.error = "forced weak adapter index is invalid, excluded, or the strong adapter";
        return out;
      }
      out.weak_index = static_cast<unsigned>(force_weak_index);
      out.valid = true;
      return out;
    }

    std::vector<unsigned> weak_hits;
    for (unsigned i : hardware) {
      if (i == out.strong_index || luid_equal(entries[i].luid, strong_luid)) {
        continue;
      }
      if (weak_nvidia_only && entries[i].desc.VendorId != 0x10DE) {
        continue;
      }
      if (name_matches(entries[i].desc, weak_match)) {
        weak_hits.push_back(i);
      }
    }
    if (weak_hits.size() != 1) {
      out.error = "weak adapter match \"" + weak_match + "\" hit " + std::to_string(weak_hits.size()) + " adapters";
      return out;
    }

    out.weak_index = weak_hits.front();
    out.valid = true;
    return out;
  }

}
