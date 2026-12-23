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
