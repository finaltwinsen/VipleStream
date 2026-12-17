/**
 * @file tests/unit/test_config_retired.cpp
 * @brief Test §CFG-RETIRED：src/config_retired.h（已經拿掉的設定鍵不再印成「Unrecognized configurable option」）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <string>
#include <unordered_map>

// local imports
#include <src/config_retired.h>

namespace cr = config::retired;

TEST(ConfigRetired, KnowsTheThreeDualGpuKeysRemovedIn2128) {
  for (const char *k : {"vr_dual_gpu_try_unlisted", "vr_compat_record_baseline", "vr_compat_perf_fallback"}) {
    const cr::key_t *r = cr::find(k);
    ASSERT_NE(r, nullptr) << k;
    EXPECT_EQ(r->since, "2.1.28");
    EXPECT_FALSE(r->why.empty());
  }
}

TEST(ConfigRetired, LiveAndMisspelledKeysAreNotRetired) {
  // 還在用的鍵、拼錯的鍵都要照舊走「Unrecognized」或正常解析，不可以被這裡吃掉
  EXPECT_EQ(cr::find("vr_dual_gpu"), nullptr);
  EXPECT_EQ(cr::find("vr_av1"), nullptr);
  EXPECT_EQ(cr::find("vr_dual_gpu_try_unliste"), nullptr);
  EXPECT_EQ(cr::find("VR_DUAL_GPU_TRY_UNLISTED"), nullptr);  // 設定檔的鍵分大小寫，寫錯大小寫本來就不生效
  EXPECT_EQ(cr::find(""), nullptr);
}

TEST(ConfigRetired, TakeRemovesOnlyRetiredKeysAndDescribesEachOnce) {
  std::unordered_map<std::string, std::string> vars {
    {"vr_compat_perf_fallback", "disabled"},
    {"vr_dual_gpu", "auto"},
    {"vr_dual_gpu_try_unlisted", "enabled"},
    {"some_typo_key", "1"},
  };
  const auto lines = cr::take(vars);
  ASSERT_EQ(lines.size(), 2u);
  // 照 kKeys 的順序（不是 unordered_map 的順序），log 每次啟動都一樣
  EXPECT_NE(lines[0].find("[vr_dual_gpu_try_unlisted]"), std::string::npos);
  EXPECT_NE(lines[1].find("[vr_compat_perf_fallback]"), std::string::npos);
  for (const auto &l : lines) {
    EXPECT_EQ(l.rfind("[VIPLE-CFG-RETIRED] ", 0), 0u) << l;
    EXPECT_NE(l.find("no longer used since 2.1.28"), std::string::npos) << l;
    EXPECT_EQ(l.find("Unrecognized"), std::string::npos) << l;
  }
  // 剩下的照舊交給後面：還在用的鍵、拼錯的鍵（後者仍會印 Unrecognized）
  EXPECT_EQ(vars.size(), 2u);
  EXPECT_TRUE(vars.contains("vr_dual_gpu"));
  EXPECT_TRUE(vars.contains("some_typo_key"));

  // 第二次沒有東西可拿，不會重複印
  EXPECT_TRUE(cr::take(vars).empty());
}

TEST(ConfigRetired, NothingToTakeFromACleanConfig) {
  std::unordered_map<std::string, std::string> vars {{"vr_dual_gpu", "disabled"}};
  EXPECT_TRUE(cr::take(vars).empty());
  EXPECT_EQ(vars.size(), 1u);
}
