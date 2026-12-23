/**
 * @file src/paired_records.h
 * @brief 配對清單的合併規則（純邏輯，單元測試在 tests/unit/test_paired_records.cpp）。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <type_traits>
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

  /**
   * @brief §REVIEW-1224 S2-dup：載入清單時把同一張憑證的多筆紀錄合成一筆。
   *
   * 2.1.192 以前每次重新配對都多一筆；網頁一列對應一個 uuid，連線認的卻是第一筆，改到後面那幾筆就沒有作用。
   * 沿用第一筆的 uuid、名稱與管理者設定；任何一筆停用就算停用（和比對憑證時的規則相同）。
   *
   * @param list 配對清單，順序不變。
   * @param key_of 取出一筆紀錄的憑證（每筆只叫一次，解析憑證不便宜）。
   * @param same_key 兩個憑證是不是同一張；讀不懂的憑證要回 false。
   * @return 合掉幾筆。
   */
  template<class Record, class KeyOf, class SameKey>
  std::size_t merge_same_client(std::vector<Record> &list, KeyOf &&key_of, SameKey &&same_key) {
    std::vector<Record> kept;
    std::vector<std::decay_t<decltype(key_of(list.front()))>> keys;
    for (auto &record : list) {
      auto key = key_of(record);
      const auto same = std::find_if(keys.begin(), keys.end(), [&](const auto &k) {
        return same_key(k, key);
      });
      if (same == keys.end()) {
        kept.push_back(std::move(record));
        keys.push_back(std::move(key));
      } else {
        auto &first = kept[static_cast<std::size_t>(same - keys.begin())];
        first.enabled = first.enabled && record.enabled;
      }
    }
    const auto merged = list.size() - kept.size();
    list = std::move(kept);
    return merged;
  }
}  // namespace paired_records
