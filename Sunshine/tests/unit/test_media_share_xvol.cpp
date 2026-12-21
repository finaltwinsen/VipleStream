/**
 * @file tests/unit/test_media_share_xvol.cpp
 * @brief §MEDIA-XVOL：§MEDIA-FILEOPS 的移動、複製、取消，用真的檔案系統跑 media_share 的公開介面。
 *
 * 同一個檔案系統的項目一律跑；跨檔案系統的項目只有找得到第二個檔案系統時才跑（Linux 的 /dev/shm 通常是 tmpfs），
 * 找不到就 GTEST_SKIP。Windows 開發機上跨磁碟區的版本（C:→D:，含複製途中來源被鎖）在 12-19 用獨立的測試程式跑過。
 * 只在系統暫存目錄（與 /dev/shm）底下建立、刪除自己的資料夾。
 */
#include "../tests_common.h"

#include <src/config.h>
#include <src/media_share.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#else
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

  std::string u8(const fs::path &p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
  }

  void fill(const fs::path &p, std::uint64_t bytes, char c) {
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    const std::vector<char> buf(1 << 20, c);
    for (std::uint64_t left = bytes; left > 0;) {
      const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
      o.write(buf.data(), static_cast<std::streamsize>(n));
      left -= n;
    }
  }

  std::uint64_t size_of(const fs::path &p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(n);
  }

  bool present(const fs::path &p) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
  }

  // 等工作結束。cancel_after_progress＝看到進度就取消；*cancelled_mid＝取消送出時還沒複製完
  media_share::job_status_t wait_job(std::uint64_t id, bool cancel_after_progress = false, bool *cancelled_mid = nullptr) {
    media_share::job_status_t st;
    bool sent = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (std::chrono::steady_clock::now() < deadline) {
      media_share::background_status(id, &st);
      if (st.state != "running") {
        return st;
      }
      if (cancel_after_progress && !sent && st.done > 0) {
        media_share::background_cancel(id);
        sent = true;
        if (cancelled_mid != nullptr) {
          *cancelled_mid = st.done < st.total;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return st;
  }

  // 第二個檔案系統上的暫存位置；找不到回空路徑
  fs::path other_volume_base(const fs::path &first) {
#ifdef _WIN32
    (void) first;
    return {};
#else
    struct stat a {};
    struct stat b {};
    if (::stat(first.c_str(), &a) != 0 || ::stat("/dev/shm", &b) != 0 || a.st_dev == b.st_dev || ::access("/dev/shm", W_OK) != 0) {
      return {};
    }
    // 容器裡的 /dev/shm 常常只有 64 MB，放不下下面 256 MB 的檔案就不用
    std::error_code ec;
    const auto sp = fs::space("/dev/shm", ec);
    if (ec || sp.available < (std::uintmax_t(512) << 20)) {
      return {};
    }
    return fs::path("/dev/shm");
#endif
  }

  class MediaShareXvol: public ::testing::Test {
  protected:
    fs::path base, a, a2;
    fs::path other;  // 第二個檔案系統上的根（可能是空）
    std::vector<std::string> saved_dirs;
    bool saved_share = false;
    bool saved_write = false;

    void SetUp() override {
      std::error_code ec;
      const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
      base = fs::temp_directory_path(ec) / ("viple_msx_" + stamp);
      a = base / "a";
      a2 = base / "a2";
      fs::create_directories(a, ec);
      fs::create_directories(a2, ec);
      const auto ob = other_volume_base(base);
      if (!ob.empty()) {
        other = ob / ("viple_msx_" + stamp);
        fs::create_directories(other, ec);
        if (ec) {
          other.clear();
        }
      }
      saved_dirs = config::nvhttp.media_dirs;
      saved_share = config::nvhttp.media_share;
      saved_write = config::nvhttp.media_write;
      config::nvhttp.media_share = true;
      config::nvhttp.media_write = true;
      config::nvhttp.media_dirs = {u8(a), u8(a2)};
      if (!other.empty()) {
        config::nvhttp.media_dirs.push_back(u8(other));
      }
    }

    void TearDown() override {
      config::nvhttp.media_dirs = saved_dirs;
      config::nvhttp.media_share = saved_share;
      config::nvhttp.media_write = saved_write;
      std::error_code ec;
      fs::remove_all(base, ec);
      if (!other.empty()) {
        fs::remove_all(other, ec);
      }
    }
  };

}  // namespace

TEST_F(MediaShareXvol, SameVolumeMove) {
  fill(a / "s.bin", 3u << 20, 's');
  const auto r = media_share::start_background("move", 0, "s.bin", 1, "", true);
  ASSERT_EQ(r.status, 200);
  const auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "done");
  EXPECT_FALSE(present(a / "s.bin"));
  EXPECT_EQ(size_of(a2 / "s.bin"), 3u << 20);
}

TEST_F(MediaShareXvol, CopyCancelledMidwayLeavesNothing) {
  fs::create_directories(a / "d" / "sub");
  fill(a / "d" / "x.bin", 4u << 20, 'x');
  fill(a / "d" / "sub" / "big.bin", 256u << 20, 'b');
  const auto r = media_share::start_background("copy", 0, "d", 1, "", true);
  ASSERT_EQ(r.status, 200);
  bool mid = false;
  const auto st = wait_job(r.job, true, &mid);
  if (!mid) {
    GTEST_SKIP() << "the copy finished before the cancel landed";
  }
  EXPECT_EQ(st.state, "cancelled");
  EXPECT_FALSE(present(a2 / "d")) << "取消後目的端留下半成品";
  EXPECT_EQ(size_of(a / "d" / "sub" / "big.bin"), 256u << 20);
  EXPECT_EQ(size_of(a / "d" / "x.bin"), 4u << 20);
}

TEST_F(MediaShareXvol, DestinationExistsIsRefused) {
  fill(a / "dup.bin", 1000, 's');
  fill(a2 / "dup.bin", 10, 'd');
  auto r = media_share::start_background("move", 0, "dup.bin", 1, "", true);
  EXPECT_EQ(r.status, 409);
  EXPECT_EQ(r.message, "exists");
  r = media_share::start_background("copy", 0, "dup.bin", 1, "", true);
  EXPECT_EQ(r.status, 409);
  EXPECT_EQ(size_of(a / "dup.bin"), 1000u);
  EXPECT_EQ(size_of(a2 / "dup.bin"), 10u);
}

TEST_F(MediaShareXvol, CrossVolumeMoveFileAndFolder) {
  if (other.empty()) {
    GTEST_SKIP() << "no second filesystem";
  }
  fill(a / "x.bin", 8u << 20, 'x');
  auto r = media_share::start_background("move", 0, "x.bin", 2, "", true);
  ASSERT_EQ(r.status, 200);
  auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "done") << st.error;
  EXPECT_FALSE(present(a / "x.bin"));
  EXPECT_EQ(size_of(other / "x.bin"), 8u << 20);

  fs::create_directories(a / "f" / "empty");
  fill(a / "f" / "y.bin", 1000, 'y');
  r = media_share::start_background("move", 0, "f", 2, "", true);
  ASSERT_EQ(r.status, 200);
  st = wait_job(r.job);
  EXPECT_EQ(st.state, "done") << st.error;
  EXPECT_FALSE(present(a / "f"));
  EXPECT_EQ(size_of(other / "f" / "y.bin"), 1000u);
  EXPECT_TRUE(fs::is_directory(other / "f" / "empty"));
}

TEST_F(MediaShareXvol, CrossVolumeMoveCancelledMidwayKeepsSource) {
  if (other.empty()) {
    GTEST_SKIP() << "no second filesystem";
  }
  fill(a / "big.bin", 256u << 20, 'b');
  const auto r = media_share::start_background("move", 0, "big.bin", 2, "", true);
  ASSERT_EQ(r.status, 200);
  bool mid = false;
  const auto st = wait_job(r.job, true, &mid);
  if (!mid) {
    GTEST_SKIP() << "the copy finished before the cancel landed";
  }
  EXPECT_EQ(st.state, "cancelled");
  EXPECT_FALSE(present(other / "big.bin")) << "取消後目的端留下半個檔案";
  EXPECT_EQ(size_of(a / "big.bin"), 256u << 20) << "取消動到了來源";
}

namespace {
#ifdef _WIN32
  struct win_handle_guard_t {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~win_handle_guard_t() {
      if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
      }
    }
  };
#else
  struct chmod_guard_t {
    fs::path p;
    ~chmod_guard_t() {
      if (!p.empty()) {
        ::chmod(p.c_str(), 0755);
      }
    }
  };
#endif
}  // namespace

TEST_F(MediaShareXvol, FolderMoveFirstFileLockedDropsCopy) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permission checks";
  }
#endif
  fs::create_directories(a / "mv_first");
  fill(a / "mv_first" / "a.bin", 4096, 'a');
#ifdef _WIN32
  win_handle_guard_t guard {CreateFileW((a / "mv_first" / "a.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)};
  ASSERT_NE(guard.h, INVALID_HANDLE_VALUE);
#else
  ASSERT_EQ(::chmod((a / "mv_first").c_str(), 0555), 0);
  chmod_guard_t guard {a / "mv_first"};
#endif
  const auto r = media_share::start_background("move", 0, "mv_first", 1, "", true, true);
  ASSERT_EQ(r.status, 200);
  const auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "failed");
  EXPECT_NE(st.error.find("source unchanged"), std::string::npos) << st.error;
  EXPECT_FALSE(present(a2 / "mv_first")) << "來源未動時不該留下目的複本";
  EXPECT_EQ(size_of(a / "mv_first" / "a.bin"), 4096u);
}

TEST_F(MediaShareXvol, FolderMovePartialDeleteKeepsCopy) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permission checks";
  }
#endif
#ifdef _WIN32
  fs::create_directories(a / "mv_partial");
  fill(a / "mv_partial" / "a_locked.bin", 2048, 'l');
  fill(a / "mv_partial" / "z_zero.bin", 0, 'z');
  win_handle_guard_t guard {CreateFileW((a / "mv_partial" / "a_locked.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)};
  ASSERT_NE(guard.h, INVALID_HANDLE_VALUE);
#else
  fs::create_directories(a / "mv_partial" / "sub");
  fill(a / "mv_partial" / "sub" / "zero.bin", 0, 'z');
  ASSERT_EQ(::chmod((a / "mv_partial").c_str(), 0555), 0);
  chmod_guard_t guard {a / "mv_partial"};
#endif
  const auto r = media_share::start_background("move", 0, "mv_partial", 1, "", true, true);
  ASSERT_EQ(r.status, 200);
  const auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "failed");
#ifdef _WIN32
  if (!present(a / "mv_partial" / "z_zero.bin")) {
    EXPECT_NE(st.error.find("partially completed"), std::string::npos) << st.error;
    EXPECT_NE(st.error.find("items remain at source"), std::string::npos) << st.error;
    EXPECT_TRUE(present(a2 / "mv_partial" / "z_zero.bin"));
    EXPECT_EQ(size_of(a2 / "mv_partial" / "a_locked.bin"), 2048u);
  } else {
    // 若 NTFS 列舉順序先碰到鎖住的檔案，必須回報來源未變並清掉目的複本
    EXPECT_NE(st.error.find("source unchanged"), std::string::npos) << st.error;
    EXPECT_FALSE(present(a2 / "mv_partial"));
  }
#else
  EXPECT_NE(st.error.find("partially completed"), std::string::npos) << st.error;
  EXPECT_NE(st.error.find("items remain at source"), std::string::npos) << st.error;
  EXPECT_TRUE(present(a2 / "mv_partial" / "sub" / "zero.bin"));
#endif
}

TEST_F(MediaShareXvol, EmptyDirOnlyFolderMoveFirstFailDropsCopy) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permission checks";
  }
#endif
  fs::create_directories(a / "mv_empty_first" / "only_empty");
#ifdef _WIN32
  win_handle_guard_t guard {CreateFileW((a / "mv_empty_first" / "only_empty").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
  ASSERT_NE(guard.h, INVALID_HANDLE_VALUE);
#else
  ASSERT_EQ(::chmod((a / "mv_empty_first").c_str(), 0555), 0);
  chmod_guard_t guard {a / "mv_empty_first"};
#endif
  const auto r = media_share::start_background("move", 0, "mv_empty_first", 1, "", true, true);
  ASSERT_EQ(r.status, 200);
  const auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "failed");
  EXPECT_NE(st.error.find("source unchanged"), std::string::npos) << st.error;
  EXPECT_FALSE(present(a2 / "mv_empty_first"));
  EXPECT_TRUE(fs::is_directory(a / "mv_empty_first" / "only_empty"));
}

TEST_F(MediaShareXvol, EmptyDirOnlyFolderMovePartialDeleteKeepsCopy) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permission checks";
  }
#endif
#ifdef _WIN32
  fs::create_directories(a / "mv_empty_partial" / "a_locked");
  fs::create_directories(a / "mv_empty_partial" / "z_free");
  win_handle_guard_t guard {CreateFileW((a / "mv_empty_partial" / "a_locked").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
  ASSERT_NE(guard.h, INVALID_HANDLE_VALUE);
#else
  fs::create_directories(a / "mv_empty_partial" / "sub" / "leaf");
  ASSERT_EQ(::chmod((a / "mv_empty_partial").c_str(), 0555), 0);
  chmod_guard_t guard {a / "mv_empty_partial"};
#endif
  const auto r = media_share::start_background("move", 0, "mv_empty_partial", 1, "", true, true);
  ASSERT_EQ(r.status, 200);
  const auto st = wait_job(r.job);
  EXPECT_EQ(st.state, "failed");
#ifdef _WIN32
  if (!present(a / "mv_empty_partial" / "z_free")) {
    EXPECT_NE(st.error.find("partially completed"), std::string::npos) << st.error;
    EXPECT_NE(st.error.find("items remain at source"), std::string::npos) << st.error;
    EXPECT_TRUE(fs::is_directory(a2 / "mv_empty_partial" / "a_locked"));
    EXPECT_TRUE(fs::is_directory(a2 / "mv_empty_partial" / "z_free"));
  } else {
    EXPECT_NE(st.error.find("source unchanged"), std::string::npos) << st.error;
    EXPECT_FALSE(present(a2 / "mv_empty_partial"));
  }
#else
  EXPECT_NE(st.error.find("partially completed"), std::string::npos) << st.error;
  EXPECT_NE(st.error.find("items remain at source"), std::string::npos) << st.error;
  EXPECT_TRUE(fs::is_directory(a2 / "mv_empty_partial" / "sub" / "leaf"));
#endif
}
