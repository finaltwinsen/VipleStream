/**
 * @file tests/unit/test_gpu_load_linux.cpp
 * @brief Test src/platform/linux/gpu_load_logic.h（§FRUC-HOSTHZ：Linux AMD gpu_busy_percent 的解析與目錄掃描）。
 */
#include <gtest/gtest.h>

#include <src/platform/linux/gpu_load_logic.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>

using gpu_load::linux_logic::is_card_name;
using gpu_load::linux_logic::parse_busy_percent;
using gpu_load::linux_logic::read_busy_percent;

namespace {
  class temp_drm_dir_t {
  public:
    temp_drm_dir_t() {
      static std::atomic<int> seq {0};
      const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
      root_ = std::filesystem::temp_directory_path() /
              ("viple_gpu_load_test_" + std::to_string(stamp) + "_" + std::to_string(seq.fetch_add(1)));
      std::filesystem::create_directories(root_);
    }

    ~temp_drm_dir_t() {
      std::error_code ec;
      std::filesystem::remove_all(root_, ec);
    }

    const std::filesystem::path &path() const {
      return root_;
    }

    void write_card(const std::string &name, const std::string &content) {
      const auto dir = root_ / name / "device";
      std::filesystem::create_directories(dir);
      std::ofstream file(dir / "gpu_busy_percent", std::ios::binary);
      file << content;
    }

  private:
    std::filesystem::path root_;
  };
}  // namespace

TEST(GpuLoadLinux, ParsesBusyPercent) {
  ASSERT_TRUE(parse_busy_percent("0\n").has_value());
  EXPECT_DOUBLE_EQ(*parse_busy_percent("0\n"), 0.0);
  ASSERT_TRUE(parse_busy_percent(" 42\r\n").has_value());
  EXPECT_DOUBLE_EQ(*parse_busy_percent(" 42\r\n"), 42.0);
  ASSERT_TRUE(parse_busy_percent("100").has_value());
  EXPECT_DOUBLE_EQ(*parse_busy_percent("100"), 100.0);

  EXPECT_FALSE(parse_busy_percent("").has_value());
  EXPECT_FALSE(parse_busy_percent(" \n\t").has_value());
  EXPECT_FALSE(parse_busy_percent("abc").has_value());
  EXPECT_FALSE(parse_busy_percent("50cpu").has_value());
  EXPECT_FALSE(parse_busy_percent("-1").has_value());
  EXPECT_FALSE(parse_busy_percent("100.5").has_value());
  EXPECT_FALSE(parse_busy_percent("101").has_value());
}

TEST(GpuLoadLinux, CardNamesOnlyAcceptCardWithDigits) {
  EXPECT_TRUE(is_card_name("card0"));
  EXPECT_TRUE(is_card_name("card12"));
  EXPECT_FALSE(is_card_name("card"));
  EXPECT_FALSE(is_card_name("card0-HDMI-A-1"));
  EXPECT_FALSE(is_card_name("card0-DP-1"));
  EXPECT_FALSE(is_card_name("cardx"));
  EXPECT_FALSE(is_card_name("Card0"));
  EXPECT_FALSE(is_card_name("renderD128"));
}

TEST(GpuLoadLinux, ScansCardsTakesMaximumAndSkipsConnectors) {
  temp_drm_dir_t dir;
  dir.write_card("card0", "12\n");
  dir.write_card("card1", "73\n");
  dir.write_card("card0-HDMI-A-1", "99\n");  // 接頭項目，不能當成另一張卡
  dir.write_card("card", "100\n");
  dir.write_card("cardx", "100\n");

  const auto pct = read_busy_percent(dir.path());
  ASSERT_TRUE(pct.has_value());
  EXPECT_DOUBLE_EQ(*pct, 73.0);
}

TEST(GpuLoadLinux, SkipsUnreadableAndOutOfRangeFiles) {
  temp_drm_dir_t empty;
  EXPECT_FALSE(read_busy_percent(empty.path()).has_value());

  temp_drm_dir_t bad;
  bad.write_card("card0", "");
  bad.write_card("card1", "not a number\n");
  bad.write_card("card2", "150\n");
  EXPECT_FALSE(read_busy_percent(bad.path()).has_value());

  bad.write_card("card3", "0\n");
  const auto zero = read_busy_percent(bad.path());
  ASSERT_TRUE(zero.has_value());
  EXPECT_DOUBLE_EQ(*zero, 0.0);

  bad.write_card("card4", "100\n");
  const auto full = read_busy_percent(bad.path());
  ASSERT_TRUE(full.has_value());
  EXPECT_DOUBLE_EQ(*full, 100.0);
}

TEST(GpuLoadLinux, MissingDirectoryReturnsNullopt) {
  const auto missing = std::filesystem::temp_directory_path() / "viple_gpu_load_test_does_not_exist";
  EXPECT_FALSE(read_busy_percent(missing).has_value());
}
