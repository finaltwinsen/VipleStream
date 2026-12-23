/**
 * @file tests/unit/test_media_share_at.cpp
 * @brief Test src/media_share_at.h（§REVIEW-1213 H6：遞迴刪除／複製以持有的目錄 handle 相對開檔）。
 *
 * 競爭用 env_t::stage 決定性地插進時間窗：在 hook 裡把子資料夾換成 junction（Windows，不需要權限）／符號連結（POSIX），
 * 或把空目錄原地變成 junction。每個情境都斷言「分享根以外的東西沒被動」。Control* 兩個測試證明同樣的掉包對舊的
 * 路徑式做法有效（攻擊本身成立），沒有它們，上面的測試通過不算證據。
 */
#include "../tests_common.h"

#include <src/media_move_policy.h>
#include <src/media_share_at.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <system_error>

#ifdef _WIN32
  #include <winioctl.h>
#else
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace at = media_share::at;

namespace {

  void put(const fs::path &p, const std::string &text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
  }

  std::string get(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  }

  bool present(const fs::path &p) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
  }

#ifdef _WIN32
  // 把（空的）目錄 dir 變成指向 target 的 junction。只要 FILE_WRITE_ATTRIBUTES，不需要系統管理員或開發人員模式。
  bool make_junction_in_place(const fs::path &dir, const fs::path &target) {
    HANDLE h = CreateFileW(dir.c_str(), FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    const std::wstring sub = L"\\??\\" + fs::absolute(target).wstring();
    std::vector<unsigned char> buf(8 + 8 + (sub.size() + 2) * sizeof(wchar_t));
    auto put16 = [&](std::size_t off, std::uint16_t v) {
      std::memcpy(buf.data() + off, &v, 2);
    };
    const std::uint32_t tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, 4);
    const auto sb = static_cast<std::uint16_t>(sub.size() * sizeof(wchar_t));
    put16(4, static_cast<std::uint16_t>(buf.size() - 8));  // ReparseDataLength
    put16(6, 0);
    put16(8, 0);  // SubstituteNameOffset
    put16(10, sb);  // SubstituteNameLength
    put16(12, static_cast<std::uint16_t>(sb + 2));  // PrintNameOffset
    put16(14, 0);  // PrintNameLength
    std::memcpy(buf.data() + 16, sub.c_str(), sb);
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()), nullptr, 0, &ret, nullptr);
    CloseHandle(h);
    return ok != FALSE;
  }

  // 在 link 建一個指向 target 的連結（Windows：建空目錄再原地變 junction）
  bool make_link(const fs::path &link, const fs::path &target) {
    std::error_code ec;
    fs::create_directory(link, ec);
    return !ec && make_junction_in_place(link, target);
  }

  void remove_link(const fs::path &link) {
    RemoveDirectoryW(link.c_str());
  }

  std::string win_err(unsigned long code) {
    return "failed: win32 " + std::to_string(code);
  }
#else
  bool make_link(const fs::path &link, const fs::path &target) {
    return ::symlink(target.c_str(), link.c_str()) == 0;
  }

  void remove_link(const fs::path &link) {
    ::unlink(link.c_str());
  }
#endif

  class MediaShareAt: public ::testing::Test {
  protected:
    fs::path root, share, outside;

    void SetUp() override {
      std::error_code ec;
      root = fs::temp_directory_path(ec) / ("viple_msat_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      share = root / "share";
      outside = root / "outside";
      fs::create_directories(share, ec);
      fs::create_directories(outside, ec);
      put(outside / "secret.txt", "SECRET");
      put(outside / "f.txt", "OUTSIDE-F");
    }

    void TearDown() override {
      // 先拆連結，remove_all 才不會（在某些實作上）走進去
      std::error_code ec;
      for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code ec2;
        if (fs::is_symlink(it->symlink_status(ec2))) {
          it.disable_recursion_pending();
        }
#ifdef _WIN32
        const DWORD a = GetFileAttributesW(it->path().c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
          it.disable_recursion_pending();
        }
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) {
          SetFileAttributesW(it->path().c_str(), a & ~FILE_ATTRIBUTE_READONLY);
        }
#endif
      }
      fs::remove_all(root, ec);
    }

    at::env_t env() {
      at::env_t e;
#ifdef _WIN32
      e.sys_error = win_err;
#endif
      return e;
    }

    void outside_intact() {
      EXPECT_EQ(get(outside / "secret.txt"), "SECRET");
      EXPECT_EQ(get(outside / "f.txt"), "OUTSIDE-F");
      std::error_code ec;
      std::size_t n = 0;
      for (fs::directory_iterator it(outside, ec), end; !ec && it != end; it.increment(ec)) {
        n++;
      }
      EXPECT_EQ(n, 2u) << "分享根以外多出了檔案";
    }
  };

}  // namespace

TEST_F(MediaShareAt, EraseNestedTreeReadonlyUnicodeAndLinks) {
  fs::create_directories(share / "a" / "b");
  put(share / "a" / "b" / "c.txt", "c");
  put(share / "a" / "ro.txt", "ro");
  put(share / "a" / fs::path(u8"中文.txt"), "u");
  fs::permissions(share / "a" / "ro.txt", fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
  ASSERT_TRUE(make_link(share / "a" / "link", outside));
  std::uint64_t done = 0;
  auto e = env();
  e.add_done = [&](std::uint64_t n) {
    done += n;
  };
  EXPECT_EQ(at::erase_tree(share, share / "a", true, e), "");
  EXPECT_FALSE(present(share / "a"));
  EXPECT_EQ(done, 6u);  // a、b、c.txt、ro.txt、中文.txt、link
  outside_intact();
}

TEST_F(MediaShareAt, EraseMissingIsOk) {
  EXPECT_EQ(at::erase_tree(share, share / "nope" / "x", true, env()), "");
  EXPECT_EQ(at::erase_tree(share, share / "nope", true, env()), "");
  EXPECT_NE(at::erase_tree(share, share, true, env()), "");  // 分享根本身不可刪
}

TEST_F(MediaShareAt, EraseRefusesIntermediateLink) {
  // 起點的上層在操作前就被換成連結：不可穿過去刪 outside/f.txt
  ASSERT_TRUE(make_link(share / "a", outside));
  EXPECT_EQ(at::erase_tree(share, share / "a" / "f.txt", true, env()), "failed: path changed during delete");
  outside_intact();
}

TEST_F(MediaShareAt, EraseRaceChildSwappedAfterListing) {
  // 報告 R004 的情境：sub 列完（f.txt 已排進待刪）之後，sub 被改名移走、原地放一個指向 outside 的連結。
  // 路徑式的舊做法接著會刪 share/a/sub/f.txt＝outside/f.txt。
  fs::create_directories(share / "a" / "sub");
  put(share / "a" / "sub" / "f.txt", "INSIDE");
  bool swapped = false;
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "erase:listed" && rel == fs::path("sub")) {
      std::error_code ec;
      fs::rename(share / "a" / "sub", share / "moved", ec);
      ASSERT_FALSE(ec) << ec.message();
      ASSERT_TRUE(make_link(share / "a" / "sub", outside));
      swapped = true;
    }
  };
  const auto r = at::erase_tree(share, share / "a", true, e);
  EXPECT_TRUE(swapped);
  outside_intact();
  // 持有的 handle 跟著被移走的目錄：刪到的是 share/moved/f.txt（分享根裡），不是 outside 的
  EXPECT_FALSE(present(share / "moved" / "f.txt"));
  // 原地的連結不是我們列過的物件：a 刪不掉（目錄不空或偵測到被換掉）是預期的
  (void) r;
}

TEST_F(MediaShareAt, EraseRaceChildBecomesLinkBeforeProbe) {
  // a 列完、還沒開 sub 之前 sub 被換成連結：只刪連結本身
  fs::create_directories(share / "a" / "sub");
  put(share / "a" / "sub" / "f.txt", "INSIDE");
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "erase:listed" && rel.empty()) {
      std::error_code ec;
      fs::rename(share / "a" / "sub", share / "moved", ec);
      ASSERT_FALSE(ec);
      ASSERT_TRUE(make_link(share / "a" / "sub", outside));
    }
  };
  EXPECT_EQ(at::erase_tree(share, share / "a", true, e), "");
  EXPECT_FALSE(present(share / "a"));
  EXPECT_EQ(get(share / "moved" / "f.txt"), "INSIDE");
  outside_intact();
}

#ifdef _WIN32
TEST_F(MediaShareAt, EraseRaceEmptyDirBecomesJunctionInPlace) {
  // 持有的空目錄被原地變成 junction（share mode 擋不住 FSCTL_SET_REPARSE_POINT）：刪的是 junction 本身
  fs::create_directories(share / "a" / "empty");
  bool converted = false;
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "erase:listed" && rel == fs::path("empty")) {
      converted = make_junction_in_place(share / "a" / "empty", outside);
    }
  };
  EXPECT_EQ(at::erase_tree(share, share / "a", true, e), "");
  EXPECT_TRUE(converted);
  EXPECT_FALSE(present(share / "a"));
  outside_intact();
}
#endif

TEST_F(MediaShareAt, EraseCancel) {
  fs::create_directories(share / "a");
  put(share / "a" / "1", "1");
  put(share / "a" / "2", "2");
  int calls = 0;
  auto e = env();
  e.add_done = [&](std::uint64_t) {
    calls++;
  };
  e.cancelled = [&] {
    return calls >= 1;
  };
  EXPECT_EQ(at::erase_tree(share, share / "a", true, e), "cancelled");
  EXPECT_TRUE(present(share / "a"));
  // 收尾（honor_cancel＝false）照樣刪完
  EXPECT_EQ(at::erase_tree(share, share / "a", false, e), "");
  EXPECT_FALSE(present(share / "a"));
}

TEST_F(MediaShareAt, CopyTreeSkipsLinksKeepsContent) {
  fs::create_directories(share / "src" / "x");
  put(share / "src" / "x" / "y.bin", std::string("\x00\x01\x02 bytes", 9));
  put(share / "src" / fs::path(u8"中文.txt"), "u");
  put(share / "src" / "ro.txt", "ro");
  fs::permissions(share / "src" / "ro.txt", fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
  ASSERT_TRUE(make_link(share / "src" / "link", outside));
  std::uint64_t bytes = 0;
  auto e = env();
  e.add_done = [&](std::uint64_t n) {
    bytes += n;
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e), "");
  EXPECT_TRUE(created);
  EXPECT_EQ(get(share / "dst" / "x" / "y.bin"), std::string("\x00\x01\x02 bytes", 9));
  EXPECT_EQ(get(share / "dst" / fs::path(u8"中文.txt")), "u");
  EXPECT_EQ(get(share / "dst" / "ro.txt"), "ro");
  EXPECT_FALSE(present(share / "dst" / "link"));
  EXPECT_EQ(bytes, 9u + 1u + 2u);
  // 目的已存在：不覆蓋
  created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e), "exists");
  EXPECT_FALSE(created);
  outside_intact();
}

TEST_F(MediaShareAt, CopyRefusesIntermediateLinkOnEitherSide) {
  ASSERT_TRUE(make_link(share / "l", outside));
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "l" / "secret.txt", share, share / "got.txt", &created, env()), "failed: path changed during copy");
  fs::create_directories(share / "src");
  put(share / "src" / "a.txt", "A");
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "l" / "planted", &created, env()), "failed: path changed during copy");
  EXPECT_FALSE(created);
  outside_intact();
}

TEST_F(MediaShareAt, CopyRaceSourceChildSwappedAfterListing) {
  // 來源列完之後，子資料夾 x 被換成指向 outside 的連結：當成連結略過，不把 outside/secret.txt 讀出來
  fs::create_directories(share / "src" / "x");
  put(share / "src" / "x" / "in.txt", "IN");
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "copy:listed" && rel.empty()) {
      std::error_code ec;
      fs::rename(share / "src" / "x", share / "xmoved", ec);
      ASSERT_FALSE(ec);
      ASSERT_TRUE(make_link(share / "src" / "x", outside));
    }
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e), "");
  EXPECT_FALSE(present(share / "dst" / "x" / "secret.txt"));
  EXPECT_FALSE(present(share / "dst" / "x"));
  outside_intact();
}

TEST_F(MediaShareAt, CopyRaceDestinationSwapped) {
  // 目的目錄剛建好就被改名移走、原地放一個指向 outside 的連結：後面的檔案仍寫進持有的那個目錄
  fs::create_directories(share / "src" / "sub");
  put(share / "src" / "a.txt", "A");
  put(share / "src" / "sub" / "b.txt", "B");
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "copy:dst_created" && rel.empty()) {
      std::error_code ec;
      fs::rename(share / "dst", share / "dmoved", ec);
      ASSERT_FALSE(ec) << ec.message();
      ASSERT_TRUE(make_link(share / "dst", outside));
    }
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e), "");
  EXPECT_EQ(get(share / "dmoved" / "a.txt"), "A");
  EXPECT_EQ(get(share / "dmoved" / "sub" / "b.txt"), "B");
  outside_intact();
  remove_link(share / "dst");
}

#ifdef _WIN32
TEST_F(MediaShareAt, CopyRaceDestinationBecomesJunctionInPlace) {
  // 批次 A 的 dir_hold_t 擋不住的情況：剛建好的空目的目錄被原地變成 junction。相對建立會失敗，不會寫到 outside。
  fs::create_directories(share / "src");
  put(share / "src" / "a.txt", "A");
  bool converted = false;
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "copy:dst_created" && rel.empty()) {
      converted = make_junction_in_place(share / "dst", outside);
    }
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e), "failed: path changed during copy");
  EXPECT_TRUE(converted);
  EXPECT_TRUE(created);  // 呼叫端會清掉：清的是 junction 本身
  EXPECT_EQ(at::erase_tree(share, share / "dst", false, env()), "");
  EXPECT_FALSE(present(share / "dst"));
  outside_intact();
}

TEST_F(MediaShareAt, ControlPathBasedCreateFollowsInPlaceJunction) {
  // 對照：同樣的掉包對路徑式建檔有效（舊 copy_file 用 CreateFileW(dst 路徑)）——檔案落到 outside
  fs::create_directories(share / "dst");
  ASSERT_TRUE(make_junction_in_place(share / "dst", outside));
  const fs::path p = share / "dst" / "planted.txt";
  HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  CloseHandle(h);
  EXPECT_TRUE(present(outside / "planted.txt"));
}
#endif

TEST_F(MediaShareAt, ControlPathBasedDeleteFollowsSwappedDir) {
  // 對照：列完之後換成連結，路徑式刪除（舊 remove_leaf 用 DeleteFileW／fs::remove(路徑)）刪到 outside 的檔
  fs::create_directories(share / "a" / "sub");
  put(share / "a" / "sub" / "f.txt", "INSIDE");
  std::error_code ec;
  fs::rename(share / "a" / "sub", share / "moved", ec);
  ASSERT_FALSE(ec);
  ASSERT_TRUE(make_link(share / "a" / "sub", outside));
  fs::remove(share / "a" / "sub" / "f.txt", ec);
  EXPECT_FALSE(present(outside / "f.txt"));
  put(outside / "f.txt", "OUTSIDE-F");
}

TEST_F(MediaShareAt, WideFolderIsNotTooDeep) {
  // 深度要算目錄層數，不是待處理項目數：300 個檔案＋前後各一個子資料夾，刪除與複製都要成功
  fs::create_directories(share / "w" / "000sub");
  fs::create_directories(share / "w" / "zzzsub");
  put(share / "w" / "000sub" / "a", "a");
  put(share / "w" / "zzzsub" / "z", "z");
  for (int i = 0; i < 300; i++) {
    put(share / "w" / ("f" + std::to_string(i)), "x");
  }
  std::uint64_t bytes = 0;
  auto e = env();
  e.add_done = [&](std::uint64_t n) {
    bytes += n;
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "w", share, share / "w2", &created, e), "");
  EXPECT_EQ(bytes, 302u);
  EXPECT_EQ(get(share / "w2" / "zzzsub" / "z"), "z");
  std::uint64_t items = 0;
  e.add_done = [&](std::uint64_t n) {
    items += n;
  };
  EXPECT_EQ(at::erase_tree(share, share / "w", true, e), "");
  EXPECT_EQ(items, 1u + 2u + 2u + 300u);
  EXPECT_FALSE(present(share / "w"));
}

TEST_F(MediaShareAt, DepthLimit) {
  // 刻意做深的樹不可吃光 handle／fd：超過上限回明確錯誤。用相對建立做出來（Windows 的完整路徑會超過 MAX_PATH）。
  auto e = env();
  std::vector<at::dir_ptr> chain;
  auto base = std::make_shared<at::handle_t>();
  ASSERT_EQ(at::open_base(share, base.get(), e), "");
  chain.push_back(base);
  const std::size_t n = at::k_max_depth + 2;
  for (std::size_t i = 0; i < n; i++) {
    auto next = std::make_shared<at::handle_t>();
    ASSERT_EQ(at::make_dir(*chain.back(), at::name_t(1, 'd'), next.get(), "changed", e), "");
    chain.push_back(next);
  }
  EXPECT_EQ(at::erase_tree(share, share / "d", true, e), "failed: folder too deep");
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "d", share, share / "c", &created, e), "failed: folder too deep");
  // 從最深一層往上清掉（copy 的半成品也一樣深度內，用 erase_tree 收）
  for (std::size_t i = n; i > 0; i--) {
    at::item_t it;
    ASSERT_EQ(at::probe(*chain[i - 1], at::name_t(1, 'd'), at::mode_e::erase, &it, "changed", e), "");
    chain[i].reset();
    ASSERT_EQ(at::remove_item(*chain[i - 1], at::name_t(1, 'd'), it, "changed", e), "");
  }
  if (created) {
    // 深度到上限才失敗：目的有 k_max_depth 層，erase_tree 剛好刪得掉
    EXPECT_EQ(at::erase_tree(share, share / "c", false, e), "");
  }
  EXPECT_FALSE(present(share / "d"));
}

TEST_F(MediaShareAt, EraseStatsDistinguishZeroByteFileAndEmptyDir) {
  auto e = env();
  // 0 位元組一般檔：算進 files_removed，不是 dirs_removed
  put(share / "zero.bin", "");
  at::erase_stats_t stats;
  EXPECT_EQ(at::erase_tree(share, share / "zero.bin", false, e, &stats), "");
  EXPECT_EQ(stats.files_removed, 1u);
  EXPECT_EQ(stats.dirs_removed, 0u);
  EXPECT_EQ(stats.other_removed, 0u);
  EXPECT_EQ(stats.first_error_code, 0u);

  // 空目錄：算進 dirs_removed，不是 files_removed
  fs::create_directories(share / "empty");
  EXPECT_EQ(at::erase_tree(share, share / "empty", false, e, &stats), "");
  EXPECT_EQ(stats.files_removed, 0u);
  EXPECT_EQ(stats.dirs_removed, 1u);
  EXPECT_EQ(stats.other_removed, 0u);
  EXPECT_EQ(stats.first_error_code, 0u);

  // 巢狀樹：2 個一般檔（含 0 位元組）＋ 3 個目錄（頂層、sub、empty）
  fs::create_directories(share / "tree" / "empty");
  fs::create_directories(share / "tree" / "sub");
  put(share / "tree" / "a.bin", "data");
  put(share / "tree" / "sub" / "zero.bin", "");
  EXPECT_EQ(at::erase_tree(share, share / "tree", false, e, &stats), "");
  EXPECT_EQ(stats.files_removed, 2u);
  EXPECT_EQ(stats.dirs_removed, 3u);
  EXPECT_EQ(stats.other_removed, 0u);
  EXPECT_EQ(stats.first_error_code, 0u);
}

TEST_F(MediaShareAt, EraseStatsReportsFirstFailureAndPartialDelete) {
#ifndef _WIN32
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root bypasses directory permission checks";
  }
#endif
  // 第一個檔就失敗：files_removed 與 dirs_removed 皆為 0，記錄錯誤碼與相對路徑
  fs::create_directories(share / "fail_first");
  put(share / "fail_first" / "a.txt", "locked");
  auto e = env();
  at::erase_stats_t stats;
#ifdef _WIN32
  HANDLE h = CreateFileW((share / "fail_first" / "a.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  const auto r1 = at::erase_tree(share, share / "fail_first", false, e, &stats);
  CloseHandle(h);
#else
  ASSERT_EQ(::chmod((share / "fail_first").c_str(), 0555), 0);
  const auto r1 = at::erase_tree(share, share / "fail_first", false, e, &stats);
  ::chmod((share / "fail_first").c_str(), 0755);
#endif
  EXPECT_NE(r1, "");
  EXPECT_EQ(stats.files_removed, 0u);
  EXPECT_EQ(stats.dirs_removed, 0u);
  EXPECT_EQ(stats.other_removed, 0u);
  EXPECT_NE(stats.first_error_code, 0u);
  EXPECT_FALSE(stats.first_failed_rel.empty());

  // 刪掉第一個檔之後讓第二個項目失敗：files_removed == 1 且記錄錯誤碼
  fs::create_directories(share / "fail_after_one");
  put(share / "fail_after_one" / "first.txt", "1");
  put(share / "fail_after_one" / "second.txt", "2");
  bool triggered = false;
#ifdef _WIN32
  HANDLE h2 = INVALID_HANDLE_VALUE;
  e.add_done = [&](std::uint64_t) {
    if (!triggered) {
      triggered = true;
      const fs::path rem = present(share / "fail_after_one" / "first.txt") ? (share / "fail_after_one" / "first.txt") : (share / "fail_after_one" / "second.txt");
      h2 = CreateFileW(rem.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    }
  };
  const auto r2 = at::erase_tree(share, share / "fail_after_one", false, e, &stats);
  if (h2 != INVALID_HANDLE_VALUE) {
    CloseHandle(h2);
  }
#else
  e.add_done = [&](std::uint64_t) {
    if (!triggered) {
      triggered = true;
      ::chmod((share / "fail_after_one").c_str(), 0555);
    }
  };
  const auto r2 = at::erase_tree(share, share / "fail_after_one", false, e, &stats);
  ::chmod((share / "fail_after_one").c_str(), 0755);
#endif
  EXPECT_TRUE(triggered);
  EXPECT_NE(r2, "");
  EXPECT_EQ(stats.files_removed, 1u);
  EXPECT_EQ(stats.dirs_removed, 0u);
  EXPECT_NE(stats.first_error_code, 0u);
  EXPECT_FALSE(stats.first_failed_rel.empty());
}

TEST_F(MediaShareAt, EraseStatsMissingDuringDeleteCountsUncertainAndKeepsCopy) {
  // T50a 情境：資料夾 {a} 複製完後，別的程式刪掉 a，刪來源時 a 在列舉後消失（probe 回 missing），
  // 接著根目錄刪不掉（多了別的項目）。刪除數全 0，但有「不確定」就不能當來源原封不動而刪掉目的複本。
  fs::create_directories(share / "src");
  put(share / "src" / "a.txt", "A");
  bool triggered = false;
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "erase:listed" && rel.empty()) {
      std::error_code ec;
      fs::remove(share / "src" / "a.txt", ec);
      ASSERT_FALSE(ec) << ec.message();
      put(share / "src" / "new.txt", "NEW");
      triggered = true;
    }
  };
  at::erase_stats_t stats;
  const auto err = at::erase_tree(share, share / "src", false, e, &stats);
  EXPECT_TRUE(triggered);
  EXPECT_NE(err, "");
  EXPECT_TRUE(present(share / "src"));
  EXPECT_EQ(stats.files_removed, 0u);
  EXPECT_EQ(stats.dirs_removed, 0u);
  EXPECT_EQ(stats.other_removed, 0u);
  EXPECT_EQ(stats.uncertain, 1u);
  EXPECT_NE(stats.first_error_code, 0u);

  media_move_policy::delete_progress_t progress;
  progress.src_is_dir = true;
  progress.src_still_there = present(share / "src");
  progress.files_removed = stats.files_removed;
  progress.dirs_removed = stats.dirs_removed;
  progress.other_removed = stats.other_removed;
  progress.uncertain = stats.uncertain;
  EXPECT_EQ(media_move_policy::decide_after_failed_delete(progress), media_move_policy::failed_delete_action_e::keep_copy);
}

TEST_F(MediaShareAt, CopyTreeMoveRejectsExistingLink) {
  fs::create_directories(share / "src" / "x");
  put(share / "src" / "x" / "in.txt", "IN");
  ASSERT_TRUE(make_link(share / "src" / "link", outside));
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, env(), true), "failed: cannot move a link across volumes");
  EXPECT_TRUE(created);  // 呼叫端要清掉已建立的目的
  EXPECT_EQ(at::erase_tree(share, share / "dst", false, env()), "");
  EXPECT_FALSE(present(share / "dst"));
  EXPECT_EQ(get(share / "src" / "x" / "in.txt"), "IN");
  EXPECT_TRUE(present(share / "src" / "link"));
  outside_intact();
}

TEST_F(MediaShareAt, CopyTreeMoveRejectsLinkAppearingDuringCopy) {
  // 複製前的檢查與複製不是原子的：列舉完來源後才出現的連結也要讓整個移動失敗，目的清掉、來源不動。
  fs::create_directories(share / "src" / "x");
  put(share / "src" / "x" / "in.txt", "IN");
  bool injected = false;
  auto e = env();
  e.stage = [&](const char *st, const fs::path &rel) {
    if (std::string(st) == "copy:listed" && rel.empty()) {
      std::error_code ec;
      fs::rename(share / "src" / "x", share / "xmoved", ec);
      ASSERT_FALSE(ec) << ec.message();
      ASSERT_TRUE(make_link(share / "src" / "x", outside));
      injected = true;
    }
  };
  bool created = false;
  EXPECT_EQ(at::copy_tree(share, share / "src", share, share / "dst", &created, e, true), "failed: cannot move a link across volumes");
  EXPECT_TRUE(injected);
  EXPECT_TRUE(created);
  EXPECT_EQ(at::erase_tree(share, share / "dst", false, env()), "");
  EXPECT_FALSE(present(share / "dst"));
  EXPECT_EQ(get(share / "xmoved" / "in.txt"), "IN");
  EXPECT_TRUE(present(share / "src" / "x"));  // 來源的連結沒有被動
  outside_intact();
}

#ifdef _WIN32
TEST_F(MediaShareAt, RestoreReadonlyAttributeOnFailedLegacyDelete) {
  // T50a：舊式 disposition fallback 清掉唯讀屬性後刪不掉時要還原；這裡直接驗還原用的 handle 路徑。
  put(share / "ro.txt", "ro");
  const fs::path p = share / "ro.txt";
  ASSERT_TRUE(SetFileAttributesW(p.c_str(), GetFileAttributesW(p.c_str()) | FILE_ATTRIBUTE_READONLY) != 0);
  auto e = env();
  at::handle_t parent;
  ASSERT_EQ(at::open_base(share, &parent, e), "");
  at::item_t item;
  ASSERT_EQ(at::probe(parent, L"ro.txt", at::mode_e::erase, &item, "changed", e), "");
  // 模擬 fallback 清掉唯讀屬性
  FILE_BASIC_INFO bi {};
  ASSERT_TRUE(GetFileInformationByHandleEx(item.h.h, FileBasicInfo, &bi, sizeof(bi)));
  bi.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
  if (bi.FileAttributes == 0) {
    bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  }
  ASSERT_TRUE(SetFileInformationByHandle(item.h.h, FileBasicInfo, &bi, sizeof(bi)));
  EXPECT_EQ(GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_READONLY, 0u);
  at::restore_readonly_handle(item.h.h);
  item.h.reset();
  EXPECT_NE(GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_READONLY, 0u);
}
#endif

#ifdef _WIN32
TEST_F(MediaShareAt, BaseMustBeTheConfiguredFolder) {
  // §REVIEW-1224 S2-4：開根時照常跟隨連結，但開到之後要確認就是設定的那個資料夾
  auto e = env();
  at::handle_t h;
  fs::create_directories(share / "Long Folder Name" / "inner");
  EXPECT_EQ(at::open_base(share, &h, e), "");

  // 同一個資料夾的其他寫法都可以：大小寫、斜線、結尾的分隔符號、短檔名、\\?\ 前綴、磁碟機根目錄
  auto text = (share / "Long Folder Name").wstring();
  EXPECT_EQ(at::open_base(text + L"\\", &h, e), "");
  EXPECT_EQ(at::open_base(L"\\\\?\\" + fs::path(text).make_preferred().wstring(), &h, e), "");
  auto upper = text;
  CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
  EXPECT_EQ(at::open_base(upper, &h, e), "");
  auto slashes = text;
  for (auto &ch : slashes) {
    ch = ch == L'\\' ? L'/' : ch;
  }
  EXPECT_EQ(at::open_base(slashes, &h, e), "");
  wchar_t brief[MAX_PATH + 1] = {};
  if (const DWORD n = GetShortPathNameW(text.c_str(), brief, MAX_PATH); n > 0 && n < MAX_PATH) {
    EXPECT_EQ(at::open_base(brief, &h, e), "");
    EXPECT_EQ(at::open_base(fs::path(brief) / "inner", &h, e), "");
  }
  EXPECT_EQ(at::open_base(share.root_path(), &h, e), "");

  // 資料夾自己是連結、或上面某一層是連結：不可以
  ASSERT_TRUE(make_link(root / "link", outside));
  EXPECT_NE(at::open_base(root / "link", &h, e), "");
  EXPECT_FALSE(h.valid());
  fs::create_directories(outside / "sub");
  EXPECT_NE(at::open_base(root / "link" / "sub", &h, e), "");
  EXPECT_NE(at::erase_tree(root / "link", root / "link" / "f.txt", true, e), "");
  bool created = false;
  EXPECT_NE(at::copy_tree(share, share / "Long Folder Name", root / "link", root / "link" / "copy", &created, e), "");
  EXPECT_FALSE(present(outside / "copy"));
  EXPECT_EQ(get(outside / "f.txt"), "OUTSIDE-F");
}
#endif
