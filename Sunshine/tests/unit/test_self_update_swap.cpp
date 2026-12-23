/**
 * @file tests/unit/test_self_update_swap.cpp
 * @brief 把沒人收尾的換檔記錄結掉（src/self_update_swap_win.h）的單元測試。只動自己在暫存資料夾建的檔。
 *
 * 獨立編譯：scripts/ut/ut_build.cmd test_self_update_swap（header-only，沒有其他來源）。
 */
#include <gtest/gtest.h>

#ifdef _WIN32
  #include <filesystem>
  #include <fstream>
  #include <sstream>
  #include <string>

  #include <src/self_update_swap_win.h>

namespace fs = std::filesystem;
using self_update_swap::result_e;
using self_update_swap::retire;

namespace {
  const std::string k_begin = "V1\t20261223\t\nR\tC:\\a\\x.exe\tC:\\a\\x.exe.old\n";
  const std::string k_started = k_begin + "T\t2.1.200\t2.1.200\n";

  class SelfUpdateSwap: public ::testing::Test {
  protected:
    void SetUp() override {
      dir = fs::temp_directory_path() / (L"viple swap 測試 " + std::to_wstring(GetCurrentProcessId()));
      fs::create_directories(dir);
    }

    void TearDown() override {
      std::error_code ec;
      fs::remove(dir / "self_update.swap", ec);
      fs::remove(dir / "self_update.lock", ec);
      fs::remove(dir, ec);
    }

    void write(const std::string &text) {
      std::ofstream(dir / "self_update.swap", std::ios::binary) << text;
    }

    std::string read() {
      std::ifstream in(dir / "self_update.swap", std::ios::binary);
      std::stringstream ss;
      ss << in.rdbuf();
      return ss.str();
    }

    HANDLE open(const char *name, DWORD access, DWORD share) {
      return CreateFileW((dir / name).c_str(), access, share, nullptr, OPEN_ALWAYS, 0, nullptr);
    }

    fs::path dir;
  };
}  // namespace

TEST_F(SelfUpdateSwap, NoRecordTouchesNothing) {
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::nothing);
  EXPECT_FALSE(fs::exists(dir / "self_update.lock"));
}

TEST_F(SelfUpdateSwap, RetiresTheRunningVersion) {
  write(k_started);
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::retired);
  EXPECT_FALSE(fs::exists(dir / "self_update.swap"));
  // 鎖有放掉
  const HANDLE lock = open("self_update.lock", GENERIC_READ | GENERIC_WRITE, 0);
  EXPECT_NE(lock, INVALID_HANDLE_VALUE);
  CloseHandle(lock);
}

TEST_F(SelfUpdateSwap, LeavesARecordThatIsStillNeeded) {
  for (const std::string &text : {k_begin, k_started + "\nU\t\t\n"}) {
    write(text);
    EXPECT_EQ(retire(dir, "2.1.200"), result_e::nothing);
    EXPECT_EQ(read(), text);
  }
  write(k_started);
  EXPECT_EQ(retire(dir, "2.1.199"), result_e::nothing);
  EXPECT_EQ(read(), k_started);
}

// 更新腳本整段握著鎖（不共用）：一個位元組都不可以動
TEST_F(SelfUpdateSwap, WaitsWhileAnUpdateHoldsTheLock) {
  write(k_started);
  const HANDLE lock = open("self_update.lock", GENERIC_READ | GENERIC_WRITE, 0);
  ASSERT_NE(lock, INVALID_HANDLE_VALUE);
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::busy);
  EXPECT_EQ(read(), k_started);
  CloseHandle(lock);
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::retired);
}

// 腳本拿不到鎖也照樣更新時（鎖檔本身有問題），記錄檔是開著寫的：一樣不碰
TEST_F(SelfUpdateSwap, WaitsWhileTheRecordIsBeingWritten) {
  write(k_started);
  const HANDLE writer = open("self_update.swap", GENERIC_WRITE, FILE_SHARE_READ);
  ASSERT_NE(writer, INVALID_HANDLE_VALUE);
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::busy);
  CloseHandle(writer);
  EXPECT_EQ(read(), k_started);
}

// 刪不掉（別的程式開著、不允許刪）時，留下來的記錄要寫明不必還原
TEST_F(SelfUpdateSwap, MarksTheRecordWhenItCannotBeDeleted) {
  write(k_started);
  const HANDLE reader = open("self_update.swap", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
  ASSERT_NE(reader, INVALID_HANDLE_VALUE);
  EXPECT_EQ(retire(dir, "2.1.200"), result_e::retired);
  CloseHandle(reader);
  EXPECT_EQ(read(), k_started + "\nS\t\t\n");
  EXPECT_FALSE(self_update_policy::swap_record_needs_restore(read()));
}
#endif
