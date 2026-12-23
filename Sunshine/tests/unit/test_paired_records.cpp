/**
 * @file tests/unit/test_paired_records.cpp
 * @brief 配對清單合併規則（src/paired_records.h）。
 */
#include "../tests_common.h"

#include <src/paired_records.h>
#include <string>
#include <vector>

namespace {
  struct rec_t {
    std::string name;
    std::string uuid;
    std::string cert;
    bool enabled = true;
    bool is_admin = false;
  };

  std::size_t pair(std::vector<rec_t> &list, const rec_t &fresh) {
    return paired_records::replace_same_client(list, fresh, [&](const rec_t &r) {
      return r.cert == fresh.cert;
    });
  }
}  // namespace

TEST(PairedRecords, FirstPairingAppends) {
  std::vector<rec_t> list {{"a", "1", "certA"}};
  EXPECT_EQ(pair(list, {"b", "2", "certB"}), 0u);
  ASSERT_EQ(list.size(), 2u);
  EXPECT_EQ(list[0].uuid, "1");
  EXPECT_EQ(list[1].uuid, "2");
}

TEST(PairedRecords, PairingAgainReplacesEveryOldRecord) {
  std::vector<rec_t> list {{"old", "1", "certA", false, true}, {"b", "2", "certB"}, {"old2", "3", "certA", false}};
  EXPECT_EQ(pair(list, {"new", "9", "certA"}), 2u);
  ASSERT_EQ(list.size(), 2u);
  EXPECT_EQ(list[0].uuid, "2");
  EXPECT_EQ(list[1].name, "new");
  EXPECT_EQ(list[1].uuid, "1");
  EXPECT_TRUE(list[1].enabled);
  EXPECT_TRUE(list[1].is_admin);
}

namespace {
  // 憑證「壞掉」（空字串）和任何憑證都不算同一張，包含另一個壞掉的
  std::size_t merge(std::vector<rec_t> &list, int *parsed = nullptr) {
    return paired_records::merge_same_client(
      list,
      [parsed](const rec_t &r) {
        if (parsed) {
          ++*parsed;
        }
        return r.cert;
      },
      [](const std::string &a, const std::string &b) {
        return !a.empty() && a == b;
      }
    );
  }
}  // namespace

TEST(PairedRecords, LoadingMergesRepeatedRecords) {
  std::vector<rec_t> list {{"a", "1", "certA", true, false}, {"b", "2", "certB", true, true}, {"a2", "3", "certA", true, true}, {"a3", "4", "certA", false, false}};
  int parsed = 0;
  EXPECT_EQ(merge(list, &parsed), 2u);
  EXPECT_EQ(parsed, 4);
  ASSERT_EQ(list.size(), 2u);
  EXPECT_EQ(list[0].uuid, "1");
  EXPECT_EQ(list[0].name, "a");
  EXPECT_FALSE(list[0].enabled);  // 其中一筆停用
  EXPECT_FALSE(list[0].is_admin);  // 照第一筆
  EXPECT_EQ(list[1].uuid, "2");
  EXPECT_TRUE(list[1].enabled);
  EXPECT_TRUE(list[1].is_admin);

  EXPECT_EQ(merge(list), 0u);  // 再載入一次結果相同
  EXPECT_EQ(list.size(), 2u);
}

TEST(PairedRecords, LoadingKeepsUnreadableCertificatesApart) {
  std::vector<rec_t> list {{"a", "1", ""}, {"b", "2", ""}, {"c", "3", "certC"}};
  EXPECT_EQ(merge(list), 0u);
  ASSERT_EQ(list.size(), 3u);
  EXPECT_EQ(list[1].uuid, "2");

  std::vector<rec_t> none;
  EXPECT_EQ(merge(none), 0u);
}
