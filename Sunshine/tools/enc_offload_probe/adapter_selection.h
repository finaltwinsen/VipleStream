// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marcelo Guibout
// 移植自 neural-coprocessor src/adapter_selection.hpp（MIT License，Copyright (c) 2026
// Marcelo Guibout）。修改：改成「強卡／弱卡名稱比對」的雙卡選擇、加入 DXGI 列舉
// （原檔只收呼叫端填好的表）、移除 neural_capable／outputs 等 NR 專用欄位，
// 並用 LUID 排除同一張卡；LUID 只在記憶體中使用，不寫入任何輸出。
/**
 * @file adapter_selection.h
 * @brief 依 DXGI 列舉結果選出強卡與弱卡（設計 §5.1）。
 */
#pragma once

#include "probe_common.h"

#include <string>
#include <vector>

namespace probe {

  struct adapter_entry {
    unsigned index = 0;
    DXGI_ADAPTER_DESC1 desc {};
    LUID luid {};
    bool excluded = false;  ///< 軟體轉接器或 VendorId 0x1414（Basic Render Driver／IddCx）已排除
  };

  struct adapter_choice {
    bool valid = false;
    unsigned strong_index = 0;
    unsigned weak_index = 0;
    std::string error;
  };

  /// 列舉 DXGI 轉接器（DXGI 1.6 的 EnumAdapters1，不碰任何顯示 API）
  std::vector<adapter_entry> enumerate_adapters();

  /// 選卡原則（對應設計 §5.1）：排除軟體／0x1414；強卡以名稱比對且必須唯一；
  /// 弱卡必須是 NVIDIA、與強卡不同 LUID、名稱比對且必須唯一；多張候選時拒絕猜測。
  adapter_choice choose_adapters(const std::vector<adapter_entry> &entries,
                                 const std::string &strong_match,
                                 const std::string &weak_match,
                                 bool need_weak = true,
                                 bool weak_nvidia_only = true,
                                 int force_strong_index = -1,
                                 int force_weak_index = -1);

  bool luid_equal(const LUID &a, const LUID &b);

}
