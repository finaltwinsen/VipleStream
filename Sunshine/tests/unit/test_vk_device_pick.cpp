/**
 * @file tests/unit/test_vk_device_pick.cpp
 * @brief §FLAT-MV-GPU-ALIGN：多張同級顯示卡時 Vulkan 運算裝置的對齊規則（header-only，不帶來源）。
 */
#include "../tests_common.h"

#include <src/vk_device_pick.h>

using namespace vk_device_pick;

namespace {
  constexpr int DISCRETE = 3;
  constexpr int INTEGRATED = 2;
  constexpr int OTHER = 1;

  // DRM 字元裝置的 major 是 226；card 從 minor 0 起、render node 從 128 起
  constexpr std::uint64_t CARD0 = node_key(226, 0);
  constexpr std::uint64_t CARD1 = node_key(226, 1);
  constexpr std::uint64_t RENDER0 = node_key(226, 128);
  constexpr std::uint64_t RENDER1 = node_key(226, 129);

  cand_t gpu(int type, std::uint64_t primary, std::uint64_t render) {
    cand_t c;
    c.type_score = type;
    c.primary = primary;
    c.render = render;
    return c;
  }
}  // namespace

TEST(VkDevicePick, NodeKeyIsNeverTheNoNodeValue) {
  EXPECT_NE(node_key(0, 0), k_no_node);
  EXPECT_EQ(key_major(node_key(226, 129)), 226u);
  EXPECT_EQ(key_minor(node_key(226, 129)), 129u);
}

TEST(VkDevicePick, NoCandidates) {
  const auto p = pick(nullptr, 0, CARD0, RENDER0);
  EXPECT_EQ(p.index, -1);
  EXPECT_EQ(p.why, why_e::none);
  EXPECT_EQ(p.same_type, 0);
}

// 沒有提示：跟原本一樣，類型分數最高的第一張
TEST(VkDevicePick, NoHintKeepsFirstOfBestType) {
  const cand_t c[] = {gpu(INTEGRATED, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, k_no_node, k_no_node);
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::first_of_type);
  EXPECT_EQ(p.same_type, 1);
  EXPECT_FALSE(p.hint_unmatched);
  EXPECT_FALSE(p.hint_other_type);
}

TEST(VkDevicePick, TwoDiscreteNoHintKeepsFirst) {
  const cand_t c[] = {gpu(DISCRETE, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, k_no_node, k_no_node);
  EXPECT_EQ(p.index, 0);
  EXPECT_EQ(p.why, why_e::first_of_type);
  EXPECT_EQ(p.same_type, 2);
}

// 兩張獨顯、編碼器在第二張（VAAPI 開的是 render node）
TEST(VkDevicePick, TwoDiscreteFollowsEncoderRenderNode) {
  const cand_t c[] = {gpu(DISCRETE, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, k_no_node, RENDER1);
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::encoder_node);
  EXPECT_EQ(p.same_type, 2);
}

// GL→CUDA 與 KMS 開的是 primary node（cardN）
TEST(VkDevicePick, MatchesPrimaryNodeToo) {
  const cand_t c[] = {gpu(DISCRETE, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, k_no_node, CARD1);
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::encoder_node);
}

// 擷取與編碼在不同的卡：dmabuf 是擷取那張卡匯出的，跟擷取
TEST(VkDevicePick, CaptureWinsOverEncoder) {
  const cand_t c[] = {gpu(DISCRETE, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, CARD1, RENDER0);
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::capture_node);
}

// 提示指到內顯、另有獨顯：獨顯對內顯的取捨不變
TEST(VkDevicePick, HintOnLowerTypeDoesNotDemote) {
  const cand_t c[] = {gpu(INTEGRATED, CARD0, RENDER0), gpu(DISCRETE, CARD1, RENDER1)};
  const auto p = pick(c, 2, CARD0, RENDER0);
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::first_of_type);
  EXPECT_TRUE(p.hint_other_type);
  EXPECT_FALSE(p.hint_unmatched);
}

// 擷取在內顯（不採用）、編碼器在第二張獨顯：退到編碼器的提示
TEST(VkDevicePick, CaptureOnIgpuFallsThroughToEncoder) {
  const cand_t c[] = {gpu(DISCRETE, node_key(226, 1), node_key(226, 129)), gpu(DISCRETE, node_key(226, 2), node_key(226, 130)), gpu(INTEGRATED, CARD0, RENDER0)};
  const auto p = pick(c, 3, CARD0, node_key(226, 130));
  EXPECT_EQ(p.index, 1);
  EXPECT_EQ(p.why, why_e::encoder_node);
  EXPECT_TRUE(p.hint_other_type);
}

// 驅動沒有回報 DRM 節點：對不上，照原本的第一張，並標記給 log
TEST(VkDevicePick, UnmatchedHintFallsBack) {
  const cand_t c[] = {gpu(DISCRETE, k_no_node, k_no_node), gpu(DISCRETE, k_no_node, k_no_node)};
  const auto p = pick(c, 2, CARD1, RENDER1);
  EXPECT_EQ(p.index, 0);
  EXPECT_EQ(p.why, why_e::first_of_type);
  EXPECT_TRUE(p.hint_unmatched);
}

// 沒有節點的裝置不可被「沒有提示」對上
TEST(VkDevicePick, NoNodeNeverMatchesNoHint) {
  const cand_t c = gpu(DISCRETE, k_no_node, k_no_node);
  EXPECT_FALSE(on_node(c, k_no_node));
}

TEST(VkDevicePick, SoftwareOnlyStillPicked) {
  const cand_t c[] = {gpu(OTHER, k_no_node, k_no_node)};
  const auto p = pick(c, 1, CARD0, k_no_node);
  EXPECT_EQ(p.index, 0);
  EXPECT_EQ(p.why, why_e::first_of_type);
  EXPECT_TRUE(p.hint_unmatched);
}

TEST(VkDevicePick, WhyNames) {
  EXPECT_STREQ(why_name(why_e::capture_node), "capture-drm-node");
  EXPECT_STREQ(why_name(why_e::encoder_node), "encoder-drm-node");
  EXPECT_STREQ(why_name(why_e::first_of_type), "first-of-type");
  EXPECT_STREQ(why_name(why_e::previous), "previous-device");
}
