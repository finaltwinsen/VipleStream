/**
 * @file tests/unit/test_dualgpu_layer_wait_contract.cpp
 * @brief 雙顯卡 layer 的等待統計呼叫順序（tools/linux_vr/dualgpu 的 .inc；需要 Vulkan，改用原始碼契約測試）。
 */
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {
  std::string read_source(const char *rel) {
    std::vector<fs::path> bases;
#ifdef SUNSHINE_SOURCE_DIR
    bases.emplace_back(SUNSHINE_SOURCE_DIR);
#endif
    bases.push_back(fs::path(__FILE__).parent_path() / "../../..");
    bases.emplace_back("Sunshine");
    for (const auto &b : bases) {
      std::ifstream in(b / rel, std::ios::binary);
      if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string out = ss.str();
        std::string lf;
        lf.reserve(out.size());
        for (const char c : out) {
          if (c != '\r') {
            lf.push_back(c);
          }
        }
        return lf;
      }
    }
    return {};
  }

  std::string between(const std::string &s, const std::string &from, const std::string &to) {
    const auto a = s.find(from);
    if (a == std::string::npos) {
      return {};
    }
    const auto b = s.find(to, a + from.size());
    if (b == std::string::npos) {
      return {};
    }
    return s.substr(a, b - a);
  }
}  // namespace

// bq_before_submit 在放掉 g.mu 的區間執行：不可以直接寫共用統計，等待時間要交回呼叫端在拿回鎖後才累加
TEST(DualGpuLayerWaitContract, SubmitWaitStatsUpdatedOnlyAfterRelock) {
  const std::string bq = read_source("tools/linux_vr/dualgpu/viple_layer_bq.inc");
  ASSERT_FALSE(bq.empty());
  const std::string wait_fn = between(bq, "bool bq_before_submit(uint64_t &dt)", "void bq_note_submit_wait");
  ASSERT_FALSE(wait_fn.empty());
  EXPECT_EQ(wait_fn.find("wait_waits"), std::string::npos) << wait_fn;
  EXPECT_EQ(wait_fn.find("sub_ns"), std::string::npos) << wait_fn;
  EXPECT_EQ(wait_fn.find("sub_n++"), std::string::npos) << wait_fn;
  const std::string note_fn = between(bq, "void bq_note_submit_wait(uint64_t dt)", "template <class L>");
  ASSERT_FALSE(note_fn.empty());
  EXPECT_NE(note_fn.find("sub_n++"), std::string::npos) << note_fn;
  EXPECT_NE(note_fn.find("sub_ns += dt"), std::string::npos) << note_fn;
  EXPECT_NE(note_fn.find("bq_add_wait(dt)"), std::string::npos) << note_fn;

  const std::string s1b = read_source("tools/linux_vr/dualgpu/viple_layer_s1b.inc");
  ASSERT_FALSE(s1b.empty());
  const auto unlock = s1b.find("lk.unlock();\n    uint64_t dt = 0;");
  ASSERT_NE(unlock, std::string::npos);
  const auto note = s1b.find("if (waited) bq_note_submit_wait(dt);", unlock);
  ASSERT_NE(note, std::string::npos);
  const auto relock = s1b.find("lk.lock();", unlock);
  ASSERT_NE(relock, std::string::npos);
  EXPECT_LT(unlock, relock);
  EXPECT_LT(relock, note);
}

// bq_stats 印之前要先結算尚未結束的最後一幀等待；兩個診斷模式同時開時，一筆提交只可以結算一幀
TEST(DualGpuLayerWaitContract, PrintsPendingFrameAndCountsOneFramePerSubmit) {
  const std::string bq = read_source("tools/linux_vr/dualgpu/viple_layer_bq.inc");
  ASSERT_FALSE(bq.empty());
  const std::string stats = between(bq, "std::string bq_stats()", "\n}");
  ASSERT_FALSE(stats.empty());
  EXPECT_NE(stats.find("FrameWaits waits = g.bq->wait_waits;"), std::string::npos) << stats;
  const auto settle = stats.find("waits.end_frame()");
  const auto format = stats.find("format_tail(tail, sizeof tail, waits)");
  ASSERT_NE(settle, std::string::npos) << stats;
  ASSERT_NE(format, std::string::npos) << stats;
  EXPECT_LT(settle, format);
  EXPECT_NE(bq.find("g.bq->wait_frame_pending = true;"), std::string::npos);
  EXPECT_NE(bq.find("g.bq->wait_frame_pending = false;"), std::string::npos);

  const std::string s1b = read_source("tools/linux_vr/dualgpu/viple_layer_s1b.inc");
  ASSERT_FALSE(s1b.empty());
  const auto mp = s1b.find("if (g_mp.mode > 0 && (g_mp.pend_mask & 3) == 3) {");
  ASSERT_NE(mp, std::string::npos);
  const auto else_np = s1b.find("} else if (g.s1b_nopresent && has_eye_draw) {", mp);
  ASSERT_NE(else_np, std::string::npos) << "nopresent must not close a second frame after the mp branch";
}
