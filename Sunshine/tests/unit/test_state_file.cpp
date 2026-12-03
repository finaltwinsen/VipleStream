/**
 * @file tests/unit/test_state_file.cpp
 * @brief Test src/state_file.*（配對清單與 Web UI 帳密檔的安全讀寫）。
 */
// test imports
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#else
  #include <unistd.h>
#endif

// local imports
#include <src/state_file.h>

namespace fs = std::filesystem;

namespace {
  // 夠用的「有效」判斷：不空、以 { 開頭、以 } 結尾（前後可有空白）
  bool valid(const std::string &text) {
    const auto b = text.find_first_not_of(" \r\n\t");
    const auto e = text.find_last_not_of(" \r\n\t");
    return b != std::string::npos && text[b] == '{' && text[e] == '}';
  }

  class StateFileTest: public testing::Test {
  protected:
    void SetUp() override {
      dir = fs::temp_directory_path() / ("vs_state_file_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
      fs::remove_all(dir);
      fs::create_directories(dir);
      file = dir / "sunshine_state.json";
    }

    void TearDown() override {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }

    static std::string read(const fs::path &p) {
      std::ifstream in(p, std::ios::binary);
      return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
    }

    // 存檔之後不可以留下暫存檔（檔名帶行程編號）
    int leftovers() const {
      int n = 0;
      for (const auto &entry : fs::directory_iterator(dir)) {
        n += entry.path().filename().string().find(".tmp") != std::string::npos;
      }
      return n;
    }

    static void write(const fs::path &p, const std::string &text) {
      std::ofstream out(p, std::ios::binary | std::ios::trunc);
      out << text;
    }

    fs::path dir;
    fs::path file;
  };
}  // namespace

TEST_F(StateFileTest, RoundTripWritesMainAndBackup) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"a":1})", valid, error)) << error;
  EXPECT_TRUE(error.empty()) << error;
  EXPECT_EQ(read(file), R"({"a":1})");
  EXPECT_EQ(read(state_file::backup_path(file)), R"({"a":1})");
  EXPECT_EQ(leftovers(), 0);

  const auto loaded = state_file::load(file, valid);
  EXPECT_EQ(loaded.from, state_file::source_e::main);
  EXPECT_EQ(loaded.text, R"({"a":1})");
}

TEST_F(StateFileTest, TruncatedMainFallsBackToBackup) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"devices":38})", valid, error));
  write(file, "");  // 12-03 那次：檔案被截成 0 位元組
  const auto loaded = state_file::load(file, valid);
  EXPECT_TRUE(loaded.existed);
  EXPECT_EQ(loaded.from, state_file::source_e::backup);
  EXPECT_EQ(loaded.text, R"({"devices":38})");
}

TEST_F(StateFileTest, GarbageMainFallsBackToBackup) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"devices":38})", valid, error));
  write(file, R"({"devices":)");
  EXPECT_EQ(state_file::load(file, valid).from, state_file::source_e::backup);
}

TEST_F(StateFileTest, StoringAfterCorruptionHealsBothFiles) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error));
  write(file, "not json");
  ASSERT_TRUE(state_file::store(file, R"({"v":2})", valid, error)) << error;
  EXPECT_EQ(state_file::load(file, valid).from, state_file::source_e::main);
  EXPECT_EQ(read(file), R"({"v":2})");
  EXPECT_EQ(read(state_file::backup_path(file)), R"({"v":2})");
}

// 取消配對之後檔案壞掉，還原的是取消之後的內容，不是更早那份：被取消的裝置不能因此復活
TEST_F(StateFileTest, BackupIsTheNewestContentNotThePreviousOne) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"devices":["keep","revoked"]})", valid, error));
  ASSERT_TRUE(state_file::store(file, R"({"devices":["keep"]})", valid, error));
  write(file, "");
  const auto loaded = state_file::load(file, valid);
  EXPECT_EQ(loaded.from, state_file::source_e::backup);
  EXPECT_EQ(loaded.text.find("revoked"), std::string::npos);
}

// 使用者刪掉檔案重設配對：舊的 .bak 不可以讓舊配對復活，下一次寫入也會把它換成新內容
TEST_F(StateFileTest, DeletedMainIsAFreshStartNotARestore) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"old":1})", valid, error));
  fs::remove(file);
  const auto loaded = state_file::load(file, valid);
  EXPECT_FALSE(loaded.existed);
  EXPECT_EQ(loaded.from, state_file::source_e::none);
  ASSERT_TRUE(state_file::store(file, R"({"new":1})", valid, error)) << error;
  EXPECT_EQ(read(file), R"({"new":1})");
  EXPECT_EQ(read(state_file::backup_path(file)), R"({"new":1})");
}

TEST_F(StateFileTest, BothCopiesUnusable) {
  write(file, "");
  write(state_file::backup_path(file), "garbage");
  const auto loaded = state_file::load(file, valid);
  EXPECT_TRUE(loaded.existed);
  EXPECT_EQ(loaded.from, state_file::source_e::none);
  EXPECT_TRUE(loaded.text.empty());
}

TEST_F(StateFileTest, InvalidNewContentIsRefusedAndNothingChanges) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error));
  EXPECT_FALSE(state_file::store(file, "", valid, error));
  EXPECT_FALSE(state_file::store(file, "garbage", valid, error));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(read(file), R"({"v":1})");
}

// 手改時少打一個符號：覆寫之前把使用者的內容另存一份
TEST_F(StateFileTest, UnparsableContentIsKeptAside) {
  write(file, R"({"edited by hand":)");
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":2})", valid, error)) << error;
  EXPECT_EQ(read(file), R"({"v":2})");
  EXPECT_EQ(read(dir / "sunshine_state.json.damaged"), R"({"edited by hand":)");

  fs::remove(dir / "sunshine_state.json.damaged");
  ASSERT_TRUE(state_file::store(file, R"({"v":3})", valid, error)) << error;
  EXPECT_FALSE(fs::exists(dir / "sunshine_state.json.damaged"));  // 正常的內容不必留
}

// 路徑是目錄：讀取會出錯，不可以丟例外，也不可以當成「內容壞了」去覆寫
TEST_F(StateFileTest, ReadErrorsAreNotDamage) {
  fs::create_directories(file);
  state_file::loaded_t loaded;
  ASSERT_NO_THROW(loaded = state_file::load(file, valid));
  EXPECT_TRUE(loaded.existed);
  EXPECT_TRUE(loaded.unreadable);
  EXPECT_EQ(loaded.from, state_file::source_e::none);
}

// .bak 更新不了時舊的不可以留著（裡面可能有剛取消配對的裝置）；刪不掉要講出來，主檔照樣存成功
TEST_F(StateFileTest, OutdatedBackupIsReportedWhenItCannotBeReplaced) {
  std::string error;
  fs::create_directories(state_file::backup_path(file) / "not empty");
  EXPECT_TRUE(state_file::store(file, R"({"v":1})", valid, error));
  EXPECT_EQ(read(file), R"({"v":1})");
  EXPECT_NE(error.find("could not be removed"), std::string::npos) << error;
  EXPECT_EQ(leftovers(), 0);
}

#ifdef _WIN32
// 主檔被別的程式獨占開著：內容是好的，先用 .bak 頂著，但要標成讀不到，呼叫端才不會覆寫
TEST_F(StateFileTest, LockedMainIsUnreadableNotDamaged) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error)) << error;
  HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  const auto loaded = state_file::load(file, valid);
  EXPECT_TRUE(loaded.unreadable);
  EXPECT_EQ(loaded.from, state_file::source_e::backup);
  CloseHandle(h);
  EXPECT_FALSE(state_file::load(file, valid).unreadable);
}

// 部分範圍被鎖住：開得起來、讀到一半出錯。不可以把讀到的半份當成壞掉的內容
TEST_F(StateFileTest, ReadErrorInTheMiddleIsUnreadable) {
  std::string error;
  std::string big = R"({"x":")" + std::string(100000, 'a') + R"("})";
  ASSERT_TRUE(state_file::store(file, big, valid, error)) << error;
  HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  OVERLAPPED at {};
  at.Offset = 50000;
  ASSERT_TRUE(LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1000, 0, &at));
  state_file::loaded_t loaded;
  ASSERT_NO_THROW(loaded = state_file::load(file, valid));
  EXPECT_TRUE(loaded.unreadable);
  EXPECT_EQ(loaded.from, state_file::source_e::backup);
  UnlockFileEx(h, 0, 1000, 0, &at);
  CloseHandle(h);
}

// 有人以允許刪除的方式開著主檔（防毒、備份軟體）：照樣存得進去
TEST_F(StateFileTest, SavesWhileAnotherProgramReadsTheFile) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error)) << error;
  HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  EXPECT_TRUE(state_file::store(file, R"({"v":2})", valid, error)) << error;
  CloseHandle(h);
  EXPECT_EQ(read(file), R"({"v":2})");
  EXPECT_EQ(leftovers(), 0);
}
#endif

// 存檔途中被砍掉留下的暫存檔：舊的清掉，剛寫的（可能是別的行程正在存）不動，不相干的檔案不碰
TEST_F(StateFileTest, RemovesOldLeftoversOnly) {
  const auto old = fs::file_time_type::clock::now() - std::chrono::minutes(10);
  for (const char *name : {"sunshine_state.json.tmp123", "sunshine_state.json.bak.tmp123", "sunshine_state.json.bak", "other.tmp1", "sunshine_state.json2.txt"}) {
    write(dir / name, "x");
    fs::last_write_time(dir / name, old);
  }
  write(dir / "sunshine_state.json.tmp999", "x");
  state_file::remove_leftovers(file);
  EXPECT_FALSE(fs::exists(dir / "sunshine_state.json.tmp123"));
  EXPECT_FALSE(fs::exists(dir / "sunshine_state.json.bak.tmp123"));
  EXPECT_TRUE(fs::exists(dir / "sunshine_state.json.tmp999"));
  EXPECT_TRUE(fs::exists(dir / "sunshine_state.json.bak"));
  EXPECT_TRUE(fs::exists(dir / "other.tmp1"));
  EXPECT_TRUE(fs::exists(dir / "sunshine_state.json2.txt"));
}

TEST_F(StateFileTest, NonAsciiPathAndLargeContent) {
  const fs::path unicode_file = dir / fs::path(std::u8string(u8"配對狀態") + u8".json");
  std::string big = "{\"x\":\"";
  big.append(200000, 'a');
  big += "\"}";
  std::string error;
  ASSERT_TRUE(state_file::store(unicode_file, big, valid, error)) << error;
  EXPECT_EQ(state_file::load(unicode_file, valid).text.size(), big.size());
}

// 從舊版升級上來沒有 .bak：第一次成功讀到主檔時就要補上，不必等下一次配對
TEST_F(StateFileTest, EnsureBackupCreatesAndFollowsTheMainFile) {
  write(file, R"({"old_install":1})");
  std::string error;
  ASSERT_TRUE(state_file::ensure_backup(file, R"({"old_install":1})", valid, error)) << error;
  EXPECT_EQ(read(state_file::backup_path(file)), R"({"old_install":1})");

  const auto before = fs::last_write_time(state_file::backup_path(file));
  ASSERT_TRUE(state_file::ensure_backup(file, R"({"old_install":1})", valid, error)) << error;
  EXPECT_EQ(fs::last_write_time(state_file::backup_path(file)), before);  // 相同就不重寫

  write(file, R"({"edited":1})");
  ASSERT_TRUE(state_file::ensure_backup(file, R"({"edited":1})", valid, error)) << error;
  EXPECT_EQ(read(state_file::backup_path(file)), R"({"edited":1})");
  EXPECT_EQ(read(file), R"({"edited":1})");  // 不動主檔
}

#ifndef _WIN32
TEST_F(StateFileTest, KeepsFilePermissions) {
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error));
  EXPECT_EQ(fs::status(file).permissions() & fs::perms::mask, fs::perms(0600));
  fs::permissions(file, fs::perms(0640));
  ASSERT_TRUE(state_file::store(file, R"({"v":2})", valid, error));
  EXPECT_EQ(fs::status(file).permissions() & fs::perms::mask, fs::perms(0640));
  EXPECT_EQ(fs::status(state_file::backup_path(file)).permissions() & fs::perms::mask, fs::perms(0640));
}

// 沒有讀取權限（例如 root 搬回來的備份）：內容是好的，不可以當成壞掉
TEST_F(StateFileTest, PermissionDeniedIsUnreadable) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores file permissions";
  }
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":1})", valid, error)) << error;
  fs::permissions(file, fs::perms(0));
  const auto loaded = state_file::load(file, valid);
  fs::permissions(file, fs::perms(0600));
  EXPECT_TRUE(loaded.unreadable);
  EXPECT_EQ(loaded.from, state_file::source_e::backup);
}

TEST_F(StateFileTest, SymlinkedFileStaysASymlink) {
  const fs::path elsewhere = dir / "dotfiles";
  fs::create_directories(elsewhere);
  write(elsewhere / "real.json", R"({"v":1})");
  fs::create_symlink(elsewhere / "real.json", file);
  std::string error;
  ASSERT_TRUE(state_file::store(file, R"({"v":2})", valid, error)) << error;
  EXPECT_TRUE(fs::is_symlink(file));
  EXPECT_EQ(read(elsewhere / "real.json"), R"({"v":2})");
  EXPECT_EQ(state_file::load(file, valid).text, R"({"v":2})");
}

// 目錄不准建檔、但檔案本身可寫（例如檔案單獨掛進容器）：照舊存得進去
TEST_F(StateFileTest, ReadOnlyDirectoryFallsBackToWritingInPlace) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root ignores directory permissions";
  }
  write(file, R"({"v":1})");
  fs::permissions(dir, fs::perms(0500));
  std::string error;
  const bool ok = state_file::store(file, R"({"v":2})", valid, error);
  fs::permissions(dir, fs::perms(0700));
  EXPECT_TRUE(ok) << error;
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(read(file), R"({"v":2})");
}
#endif
