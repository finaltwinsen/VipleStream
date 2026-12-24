/**
 * @file tests/unit/test_host_stall_encode_paths.cpp
 * @brief §HOST-STALL：編碼路徑沒發布目前這一幀時，不可以先把 published 標成 true，
 *        否則 EAGAIN／幀號不合的提早返回會讓 encode_run 的後備發布被跳過（需要編碼器，改以原始碼契約測試）。
 */
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
  std::string read_source(const char *rel) {
    std::vector<fs::path> bases;
#ifdef SUNSHINE_SOURCE_DIR
    bases.emplace_back(SUNSHINE_SOURCE_DIR);
#endif
    bases.push_back(fs::path(__FILE__).parent_path() / "../..");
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

TEST(HostStallEncodePathsContract, EarlyReturnsLeavePublishedForRunFallback) {
  const std::string video = read_source("src/video.cpp");
  ASSERT_FALSE(video.empty());

  const std::string avcodec = between(video, "int encode_avcodec(", "int encode_nvenc(");
  ASSERT_FALSE(avcodec.empty());
  EXPECT_EQ(avcodec.find("current_encode.published = true"), std::string::npos) << avcodec;
  EXPECT_NE(avcodec.find("if (host_stall_match) {"), std::string::npos) << avcodec;
  EXPECT_NE(avcodec.find("host_stall::publish_encode(host_stall::current_encode"), std::string::npos) << avcodec;

  const std::string nvenc = between(video, "int encode_nvenc(", "int encode(int64_t frame_nr");
  ASSERT_FALSE(nvenc.empty());
  EXPECT_EQ(nvenc.find("current_encode.published = true"), std::string::npos) << nvenc;
  EXPECT_NE(nvenc.find("if (host_stall_match) {"), std::string::npos) << nvenc;

  const std::string sync = between(video, "encode_e encode_run_sync(", "void captureThreadSync(");
  ASSERT_FALSE(sync.empty());
  EXPECT_NE(sync.find("host_stall_guard"), std::string::npos) << sync;

  const std::string pyro = read_source("src/pyrowave_encode.cpp");
  ASSERT_FALSE(pyro.empty());
  const std::string encode_pyro = between(pyro, "int encode_pyrowave(", "}  // namespace pyrowave");
  ASSERT_FALSE(encode_pyro.empty());
  EXPECT_EQ(encode_pyro.find("stall.published = true"), std::string::npos) << encode_pyro;
}
