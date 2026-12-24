/**
 * @file tests/unit/test_vr_host_action_tail.cpp
 * @brief tail_reader_t 的檔案身分與輪替：Volatile Steam log 換檔（改名換新檔、比舊位置更大）與原地截斷重寫。
 */
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include <src/vr/vr_host_action.h>

#ifndef _WIN32
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

using namespace vr::host_action;
namespace fs = std::filesystem;

namespace {
  const char *k_lines[] = {
    "[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to ShowEula with \"\"",
    "[2026-12-07 00:14:29] GameAction [AppID 488310, ActionID 2] : LaunchApp waiting for user response to ShowEula \"\"",
    "[2026-12-07 00:14:32] GameAction [AppID 488310, ActionID 2] : LaunchApp continues with user response \"ShowEula\"",
    "[2026-12-07 00:14:34] GameAction [AppID 488310, ActionID 2] : LaunchApp changed task to Completed with \"\"",
  };

  struct tmp_file_t {
    fs::path p;

    tmp_file_t() {
      static int seq = 0;
      p = fs::temp_directory_path() / ("viple-hostaction-tail-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(++seq) + ".txt");
      std::error_code ec;
      fs::remove(p, ec);
    }

    ~tmp_file_t() {
      std::error_code ec;
      fs::remove(p, ec);
    }

    void write(const std::string &s) const {
      std::ofstream f(p, std::ios::binary | std::ios::trunc);
      f.write(s.data(), static_cast<std::streamsize>(s.size()));
    }

    void append(const std::string &s) const {
      std::ofstream f(p, std::ios::binary | std::ios::app);
      f.write(s.data(), static_cast<std::streamsize>(s.size()));
    }
  };
}  // namespace

TEST(HostActionTail, FileIdentityIsNonZeroStableAndChangesOnReplace) {
  tmp_file_t f;
  f.write("first\n");
  const uint64_t id = file_identity(f.p);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(file_identity(f.p), id);
  // 原地截斷同一個檔：身分不變（輪替靠大小變小）
  f.write(std::string(k_lines[1]) + "\n");
  EXPECT_EQ(file_identity(f.p), id);
  // 換成另一個檔（新檔比舊位置大）：身分變了
  tmp_file_t tmp;
  std::string fresh;
  for (const char *l : k_lines) {
    fresh += std::string(l) + "\n";
  }
  tmp.write(fresh);
  fs::rename(tmp.p, f.p);
  const uint64_t id2 = file_identity(f.p);
  ASSERT_NE(id2, 0u);
  EXPECT_NE(id2, id);
  // 不存在的檔：拿不到身分回 0
  EXPECT_EQ(file_identity(f.p.string() + ".missing"), 0u);
}

// 拿不到身分（回 0）時不可以蓋掉已知身分，否則之後換檔再也比不出來
TEST(HostActionTail, MissingIdentityKeepsKnownValue) {
  const uint64_t known = 0x123456789abcdefull;
  EXPECT_EQ(detail::keep_known_identity(known, 0), known);
  EXPECT_EQ(detail::keep_known_identity(known, 0x42), 0x42u);
  EXPECT_EQ(detail::keep_known_identity(0, 0), 0u);
  EXPECT_EQ(detail::keep_known_identity(0, 0x42), 0x42u);
}

TEST(HostActionTail, TruncateSameFileRotates) {
  tmp_file_t f;
  f.write(std::string(k_lines[0]) + "\n" + k_lines[1] + "\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  // Steam 截斷同一個檔重寫（檔案變小，身分相同）
  f.write(std::string(k_lines[2]) + "\n");
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_lines[2]);
  EXPECT_EQ(t.rotations(), 1u);
  // 再寫長一點（超過目前的位移）不該再算一次輪替
  f.append(std::string(k_lines[3]) + "\n");
  lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_lines[3]);
  EXPECT_EQ(t.rotations(), 1u);
}

TEST(HostActionTail, ReplaceWithLargerFileRotates) {
  tmp_file_t f;
  f.write(std::string(k_lines[0]) + "\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  // 舊檔改名、換上比舊位置更長的新檔（新檔身分不同，但大小沒有變小）
  tmp_file_t old;
  fs::rename(f.p, old.p);
  std::string fresh;
  for (const char *l : k_lines) {
    fresh += std::string(l) + "\n";
  }
  f.write(fresh);
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 4u);
  EXPECT_EQ(lines[0], k_lines[0]);
  EXPECT_EQ(lines[1], k_lines[1]);
  EXPECT_EQ(t.rotations(), 1u);
}

// 開啟時檔案存在但暫時開不了：之後能開時要從當時的檔尾開始，不能把舊 log 當成新事件重讀
TEST(HostActionTail, ExistingButLockedAtOpenStartsAtEndLater) {
  tmp_file_t f;
  f.write(std::string(k_lines[0]) + "\n");
#ifdef _WIN32
  HANDLE lock = CreateFileW(f.p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(lock, INVALID_HANDLE_VALUE);
#else
  ASSERT_EQ(::chmod(f.p.c_str(), 0), 0);
  const int probe = ::open(f.p.c_str(), O_RDONLY);
  if (probe >= 0) {
    ::close(probe);
    ::chmod(f.p.c_str(), 0644);
    GTEST_SKIP() << "cannot make the file unreadable for this user";
  }
#endif
  tail_reader_t t(f.p);
  t.open_at_end();
  EXPECT_TRUE(t.poll().empty());
#ifdef _WIN32
  CloseHandle(lock);
#else
  ASSERT_EQ(::chmod(f.p.c_str(), 0644), 0);
#endif
  // 能開之前已寫入的舊內容不可以算成新事件
  f.append(std::string(k_lines[1]) + "\n");
  EXPECT_TRUE(t.poll().empty());
  f.append(std::string(k_lines[2]) + "\n");
  const auto lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_lines[2]);
}

TEST(HostActionTail, MissingThenReappearsCountsOneRotation) {
  tmp_file_t f;
  f.write(std::string(k_lines[0]) + "\n");
  tail_reader_t t(f.p);
  t.open_at_end();
  // 檔案短暫不見：下一次 poll 沒東西，仍要記得已經看過這個檔
  fs::remove(f.p);
  EXPECT_TRUE(t.poll().empty());
  EXPECT_TRUE(t.poll().empty());
  // 再出現（新檔）：算一次輪替，且從新檔開頭讀
  f.write(std::string(k_lines[1]) + "\n" + k_lines[2] + "\n");
  auto lines = t.poll();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0], k_lines[1]);
  EXPECT_EQ(lines[1], k_lines[2]);
  EXPECT_EQ(t.rotations(), 1u);
  // 後續正常追加不算又一次輪替
  f.append(std::string(k_lines[3]) + "\n");
  lines = t.poll();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0], k_lines[3]);
  EXPECT_EQ(t.rotations(), 1u);
}
