/**
 * @file tests/unit/test_wlr_gbm_pick.cpp
 * @brief §WLR-GBM：GBM 緩衝候選的順序、推進與記住成功候選。
 * @details 照 wayland.cpp 的用法模擬：建緩衝失敗或合成器拒絕就推進，
 *          同一個 node 的 LINEAR 與非 LINEAR 都試完才換下一個 node；
 *          成功記住後下一場從那個候選開始，全部失敗就停在 exhausted，
 *          不原地打轉（呼叫端要等至少 1 秒才從頭重來）。
 */
#include "../tests_common.h"

#include <src/platform/linux/wlr_gbm_pick.h>

#include <vector>

using namespace wlr_gbm_pick;

namespace {
  const std::vector<std::string> k_two_nodes {"/dev/dri/renderD128", "/dev/dri/renderD129"};
}  // namespace

// 順序：同一個 node 先試 LINEAR 再試非 LINEAR，兩種都試完才換下一個 node
TEST(WlrGbmPick, TriesLinearThenPlainPerNode) {
  picker_t picker;
  picker.reset(k_two_nodes);

  ASSERT_TRUE(picker.current().has_value());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD128");
  EXPECT_TRUE(picker.current()->linear);

  ASSERT_TRUE(picker.advance_on_failure());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD128");
  EXPECT_FALSE(picker.current()->linear);

  ASSERT_TRUE(picker.advance_on_failure());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD129");
  EXPECT_TRUE(picker.current()->linear);

  ASSERT_TRUE(picker.advance_on_failure());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD129");
  EXPECT_FALSE(picker.current()->linear);

  EXPECT_FALSE(picker.advance_on_failure());
  EXPECT_TRUE(picker.exhausted());
  EXPECT_EQ(picker.remaining(), 0u);
}

// 單一 node（只一張卡）也照 LINEAR → 非 LINEAR 的順序，試完就到底
TEST(WlrGbmPick, SingleNodeOrder) {
  picker_t picker;
  picker.reset({"/dev/dri/renderD128"});
  EXPECT_EQ(picker.remaining(), 2u);
  ASSERT_TRUE(picker.advance_on_failure());
  EXPECT_FALSE(picker.current()->linear);
  EXPECT_FALSE(picker.advance_on_failure());
  EXPECT_TRUE(picker.exhausted());
}

// 沒有 render node：清單是空的，一開始就 exhausted，推進不會變出候選
TEST(WlrGbmPick, NoNodesIsExhausted) {
  picker_t picker;
  picker.reset({});
  EXPECT_FALSE(picker.current().has_value());
  EXPECT_TRUE(picker.exhausted());
  EXPECT_FALSE(picker.advance_on_failure());
  EXPECT_TRUE(picker.exhausted());
}

// 成功後記住這個候選：下一場（新 picker）帶著它就從它開始，不必再試前面失敗過的
TEST(WlrGbmPick, SuccessIsRememberedForTheNextSession) {
  picker_t first;
  first.reset(k_two_nodes);
  ASSERT_TRUE(first.advance_on_failure());  // 第一場第一個候選失敗
  first.note_success();
  ASSERT_TRUE(first.remembered().has_value());
  EXPECT_EQ(first.remembered()->node_path, "/dev/dri/renderD128");
  EXPECT_FALSE(first.remembered()->linear);

  picker_t second;
  second.reset(k_two_nodes, first.remembered());
  ASSERT_TRUE(second.current().has_value());
  EXPECT_EQ(second.current()->node_path, "/dev/dri/renderD128");
  EXPECT_FALSE(second.current()->linear);
  EXPECT_EQ(second.remaining(), 3u);
}

// 記住的候選這次又失敗：只往後推進（後面的 node），不繞回去重試前面已知失敗的
TEST(WlrGbmPick, RememberedFailureAdvancesWithoutWrapping) {
  picker_t picker;
  picker.reset(k_two_nodes, candidate_t {"/dev/dri/renderD129", true});
  EXPECT_TRUE(picker.current()->linear);

  ASSERT_TRUE(picker.advance_on_failure());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD129");
  EXPECT_FALSE(picker.current()->linear);

  EXPECT_FALSE(picker.advance_on_failure());
  EXPECT_TRUE(picker.exhausted());
}

// 記住的 node 已不在（裝置變了）：從清單頭開始，不卡在不存在的候選上
TEST(WlrGbmPick, RememberedNodeGoneStartsFromTheBeginning) {
  picker_t picker;
  picker.reset({"/dev/dri/renderD128"}, candidate_t {"/dev/dri/renderD129", false});
  ASSERT_TRUE(picker.current().has_value());
  EXPECT_EQ(picker.current()->node_path, "/dev/dri/renderD128");
  EXPECT_TRUE(picker.current()->linear);
}

// 全部失敗後要從頭重來要靠 reset：重設後候選又齊（呼叫端在此之前等至少 1 秒）
TEST(WlrGbmPick, ResetAfterExhaustionStartsOver) {
  picker_t picker;
  picker.reset({"/dev/dri/renderD128"});
  ASSERT_TRUE(picker.advance_on_failure());
  ASSERT_FALSE(picker.advance_on_failure());
  ASSERT_TRUE(picker.exhausted());

  picker.reset({"/dev/dri/renderD128"});
  EXPECT_FALSE(picker.exhausted());
  EXPECT_TRUE(picker.current()->linear);
  EXPECT_EQ(picker.remaining(), 2u);
}
