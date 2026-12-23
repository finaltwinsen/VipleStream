/**
 * @file src/paired_records.h
 * @brief 配對清單的合併規則（純邏輯，單元測試在 tests/unit/test_paired_records.cpp）。
 */
#pragma once

#include <algorithm>
#include <utility>
#include <vector>

namespace paired_records {
  /**
   * @brief 配對成功時把裝置放進清單：同一張憑證的舊紀錄全部換掉，只留新的一筆（上游 Sunshine 0daeb0e3）。
   *
   * 沿用第一筆舊紀錄的 uuid 與管理者設定：場次擁有者等處用 uuid 認裝置，重新配對的還是同一台。
   * 啟用狀態不沿用——能完成配對代表 host 這邊的人剛輸入過 PIN。
   *
   * @param list 配對清單。
   * @param fresh 新紀錄（uuid 已填好，沒有舊紀錄時就用它）。
   * @param same_certificate 判斷一筆舊紀錄和新紀錄是不是同一張憑證。
   * @return 換掉幾筆舊紀錄。
   */
  template<class Record, class SameCertificate>
  std::size_t replace_same_client(std::vector<Record> &list, Record fresh, SameCertificate &&same_certificate) {
    const auto first = std::find_if(list.begin(), list.end(), [&](const Record &r) {
      return same_certificate(r);
    });
    if (first != list.end()) {
      fresh.uuid = first->uuid;
      fresh.is_admin = first->is_admin;
    }
    const auto replaced = std::erase_if(list, [&](const Record &r) {
      return same_certificate(r);
    });
    list.push_back(std::move(fresh));
    return replaced;
  }
}  // namespace paired_records
