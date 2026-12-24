/**
 * @file tests/unit/test_media_share.cpp
 * @brief Test src/media_share.*（§VR-PLAYER V3：路徑不可跑出分享資料夾、HTTP Range 解析與每次回應的長度上限）。
 */
#include "../tests_common.h"

#include <src/config.h>
#include <src/media_share.h>
#include <src/media_share_at.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
  #include <windows.h>
  // winioctl.h 要在 windows.h 之後
  #include <winioctl.h>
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

  void put(const fs::path &p, const std::string &text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
  }

  bool present(const fs::path &p) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
  }

#ifdef _WIN32
  // 把（空的）目錄 dir 變成指向 target 的 junction（不需要系統管理員或開發人員模式；同 test_media_share_at.cpp）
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

  bool make_link(const fs::path &link, const fs::path &target) {
    std::error_code ec;
    fs::create_directory(link, ec);
    return !ec && make_junction_in_place(link, target);
  }
#else
  bool make_link(const fs::path &link, const fs::path &target) {
    return ::symlink(target.c_str(), link.c_str()) == 0;
  }
#endif

  media_share::job_status_t wait_job(std::uint64_t id) {
    media_share::job_status_t st;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (std::chrono::steady_clock::now() < deadline) {
      media_share::background_status(id, &st);
      if (st.state != "running") {
        return st;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return st;
  }

  class MediaShareReadTest: public ::testing::Test {
  protected:
    fs::path base, share, outside;
    std::vector<std::string> saved_dirs;
    bool saved_share = false;
    bool saved_write = false;

    void SetUp() override {
      std::error_code ec;
      base = fs::temp_directory_path(ec) / ("viple_msread_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
      share = base / "share";
      outside = base / "outside";
      fs::create_directories(share, ec);
      fs::create_directories(outside, ec);
      put(outside / "secret.mp4", "SECRET-OUTSIDE");
      saved_dirs = config::nvhttp.media_dirs;
      saved_share = config::nvhttp.media_share;
      saved_write = config::nvhttp.media_write;
      config::nvhttp.media_share = true;
      config::nvhttp.media_write = true;
      config::nvhttp.media_dirs = {u8(share)};
    }

    void TearDown() override {
      config::nvhttp.media_dirs = saved_dirs;
      config::nvhttp.media_share = saved_share;
      config::nvhttp.media_write = saved_write;
      // 先拆連結／junction，remove_all 才不會走進去
      std::error_code ec;
      for (auto it = fs::recursive_directory_iterator(base, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code ec2;
        if (fs::is_symlink(it->symlink_status(ec2))) {
          it.disable_recursion_pending();
        }
#ifdef _WIN32
        const DWORD a = GetFileAttributesW(it->path().c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
          it.disable_recursion_pending();
        }
#endif
      }
      fs::remove_all(base, ec);
    }
  };

}  // namespace

TEST(MediaShareTest, SelfTest) {
  EXPECT_EQ(media_share::self_test(), 0);
}

TEST(MediaShareTest, DefaultFolderOnly) {
  // §MEDIA-DEFAULT（2.0.134 起）：沒設 media_dirs 只開放一個預設資料夾（那個資料夾不存在時是零個），不是整台 PC
  const auto saved_dirs = config::nvhttp.media_dirs;
  const bool saved_share = config::nvhttp.media_share;
  config::nvhttp.media_share = true;
  config::nvhttp.media_dirs.clear();
  const auto roots = media_share::roots();
  EXPECT_LE(roots.size(), 1u);
  for (const auto &r : roots) {
    EXPECT_FALSE(r.drive);
    std::filesystem::path p;
    std::string err;
    EXPECT_TRUE(media_share::resolve(r.index, "", &p, &err));
    EXPECT_FALSE(media_share::resolve(r.index, "..", &p, &err));
  }
  config::nvhttp.media_dirs = saved_dirs;
  config::nvhttp.media_share = saved_share;
}

TEST(MediaShareTest, WholePcWithStar) {
  // media_dirs = *＝整台 PC：每個根都是磁碟機（Linux 是 /），從根出發的 .. 一律拒絕；media_write 開著也不可寫
  const auto saved_dirs = config::nvhttp.media_dirs;
  const bool saved_share = config::nvhttp.media_share;
  const bool saved_write = config::nvhttp.media_write;
  config::nvhttp.media_share = true;
  config::nvhttp.media_write = true;
  config::nvhttp.media_dirs = {"*"};
  const auto roots = media_share::roots();
  ASSERT_FALSE(roots.empty());
  for (const auto &r : roots) {
    EXPECT_TRUE(r.drive);
    EXPECT_FALSE(media_share::root_writable(r));
  }
  std::filesystem::path p;
  std::string err;
  EXPECT_TRUE(media_share::resolve(roots[0].index, "", &p, &err));
  EXPECT_FALSE(media_share::resolve(roots[0].index, "..", &p, &err));
  EXPECT_FALSE(media_share::resolve(roots[0].index, "a/../../b", &p, &err));
  const auto refused = media_share::start_background("move", roots[0].index, "viple-no-such-item", roots[0].index, "", true);
  EXPECT_NE(refused.status, 200);
  EXPECT_EQ(refused.job, 0u);
  config::nvhttp.media_dirs = saved_dirs;
  config::nvhttp.media_share = saved_share;
  config::nvhttp.media_write = saved_write;
}

TEST(MediaShareTest, Disabled) {
  // media_share = disabled：沒有任何根，所有路徑都拒絕
  const bool saved = config::nvhttp.media_share;
  config::nvhttp.media_share = false;
  EXPECT_TRUE(media_share::roots().empty());
  std::filesystem::path p;
  std::string err;
  EXPECT_FALSE(media_share::resolve(0, "", &p, &err));
  config::nvhttp.media_share = saved;
}

TEST_F(MediaShareReadTest, ReadsFileAndRange) {
  // §REVIEW-1213 H6/T60：一般讀檔與 HTTP Range 都用開檔時拿到的 handle，不再用路徑重開
  std::string content;
  for (int i = 0; i < 200; i++) {
    content.push_back(static_cast<char>('0' + i % 10));
  }
  fs::create_directories(share / "sub");
  put(share / "sub" / "video.mp4", content);
  media_share::file_t file;
  std::string err;
  ASSERT_TRUE(media_share::open_file(0, "sub/video.mp4", &file, &err)) << err;
  EXPECT_TRUE(file.valid());
  EXPECT_EQ(file.size, content.size());

  std::string full(content.size(), '\0');
  std::size_t got = 0;
  ASSERT_TRUE(media_share::read_file(file, 0, full.data(), full.size(), &got));
  EXPECT_EQ(got, full.size());
  EXPECT_EQ(full, content);

  std::uint64_t b = 0, e = 0;
  ASSERT_TRUE(media_share::parse_range("bytes=100-", content.size(), 64, &b, &e));
  EXPECT_EQ(b, 100u);
  EXPECT_EQ(e, 163u);
  std::string part(static_cast<std::size_t>(e - b + 1), '\0');
  ASSERT_TRUE(media_share::read_file(file, b, part.data(), part.size(), &got));
  EXPECT_EQ(got, part.size());
  EXPECT_EQ(part, content.substr(static_cast<std::size_t>(b), part.size()));

  ASSERT_TRUE(media_share::parse_range("bytes=-10", content.size(), 0, &b, &e));
  EXPECT_EQ(b, 190u);
  EXPECT_EQ(e, 199u);
  std::string tail(static_cast<std::size_t>(e - b + 1), '\0');
  ASSERT_TRUE(media_share::read_file(file, b, tail.data(), tail.size(), &got));
  EXPECT_EQ(tail, content.substr(190));

  // 讀取中檔案被改名：已經開好的 handle 還是讀得到原本的內容
  std::error_code ec;
  fs::rename(share / "sub" / "video.mp4", share / "sub" / "moved.mp4", ec);
  ASSERT_FALSE(ec) << ec.message();
  std::string after(content.size(), '\0');
  ASSERT_TRUE(media_share::read_file(file, 0, after.data(), after.size(), &got));
  EXPECT_EQ(after, content);
}

TEST_F(MediaShareReadTest, LinkInsideReadableOutsideNot) {
  // 分享內的連結目前行為：指向分享根內可以讀；指向分享根外不行。改成 handle 相對開檔後要維持不變。
  fs::create_directories(share / "real");
  put(share / "real" / "video.mp4", "INSIDE-VIDEO");
  ASSERT_TRUE(make_link(share / "inlink", share / "real"));
  media_share::file_t inside;
  std::string err;
  ASSERT_TRUE(media_share::open_file(0, "inlink/video.mp4", &inside, &err)) << err;
  std::string buf(inside.size, '\0');
  std::size_t got = 0;
  ASSERT_TRUE(media_share::read_file(inside, 0, buf.data(), buf.size(), &got));
  EXPECT_EQ(buf, "INSIDE-VIDEO");

  // 子目錄被換成指向分享根外的連結：不可讀到根外
  ASSERT_TRUE(make_link(share / "outlink", outside));
  media_share::file_t secret;
  EXPECT_FALSE(media_share::open_file(0, "outlink/secret.mp4", &secret, &err));
  EXPECT_FALSE(secret.valid());
  EXPECT_FALSE(err.empty());
}

TEST_F(MediaShareReadTest, ListsFolderThroughHandle) {
  fs::create_directories(share / "sub" / "folder");
  put(share / "sub" / "b.mp4", "BBBB");
  put(share / "sub" / "note.txt", "ignored");
  std::vector<media_share::entry_t> entries;
  std::string err;
  ASSERT_TRUE(media_share::list(0, "sub", &entries, &err)) << err;
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries[0].name, "folder");
  EXPECT_TRUE(entries[0].is_dir);
  EXPECT_EQ(entries[1].name, "b.mp4");
  EXPECT_FALSE(entries[1].is_dir);
  EXPECT_EQ(entries[1].size, 4u);
}

TEST_F(MediaShareReadTest, CountDoesNotFollowLinks) {
  // 計數（複製的總位元組、刪除的總項目數）從 handle 逐層走，遇到連結只算／略過本身，不跟進根外
  fs::create_directories(share / "movies" / "sub");
  fs::create_directories(share / "dest");
  put(share / "movies" / "a.bin", "AAAAA");        // 5
  put(share / "movies" / "sub" / "b.bin", "BBB");  // 3
  ASSERT_TRUE(make_link(share / "movies" / "linked", outside));

  auto r = media_share::start_background("copy", 0, "movies", 0, "dest", true);
  ASSERT_EQ(r.status, 200) << r.message;
  ASSERT_NE(r.job, 0u);
  const auto copied = wait_job(r.job);
  EXPECT_EQ(copied.state, "done") << copied.error;
  EXPECT_EQ(copied.total, 8u);
  EXPECT_EQ(copied.done, 8u);
  EXPECT_TRUE(present(share / "dest" / "movies" / "a.bin"));
  EXPECT_FALSE(present(share / "dest" / "movies" / "linked"));
  EXPECT_TRUE(present(outside / "secret.mp4"));

  fs::create_directories(share / "trash" / "sub");
  put(share / "trash" / "a.bin", "A");
  put(share / "trash" / "sub" / "b.bin", "B");
  ASSERT_TRUE(make_link(share / "trash" / "linked", outside));
  auto d = media_share::start_background("delete", 0, "trash", 0, "", false);
  ASSERT_EQ(d.status, 200) << d.message;
  ASSERT_NE(d.job, 0u);
  const auto deleted = wait_job(d.job);
  EXPECT_EQ(deleted.state, "done") << deleted.error;
  EXPECT_EQ(deleted.total, 5u);  // trash、a.bin、sub、b.bin、linked（不進 linked 裡面）
  EXPECT_EQ(deleted.done, 5u);
  EXPECT_FALSE(present(share / "trash"));
  EXPECT_TRUE(present(outside / "secret.mp4"));
}

TEST_F(MediaShareReadTest, ExternalSourceComesFromVerifiedHandle) {
  // 縮圖／轉檔的輸入由已驗證的 handle 產生，不再把路徑交給外部程式重開。
  fs::create_directories(share / "dir");
  put(share / "dir" / "video.mp4", "HELLO-WORLD");
  media_share::file_t file;
  std::string err;
  ASSERT_TRUE(media_share::open_external_file(0, "dir/video.mp4", &file, &err)) << err;
  EXPECT_TRUE(file.valid());
  EXPECT_GT(file.mtime, 0);

  media_share::external_source_t src;
  ASSERT_TRUE(media_share::make_external_source(file, &src, &err)) << err;
#ifdef _WIN32
  EXPECT_FALSE(src.input.empty());
  EXPECT_FALSE(src.native.empty());
  EXPECT_EQ(src.fd, -1);
  // 整條路徑都被釘住：檔本身與上層資料夾都不能被改名（share mode 不含 DELETE）
  std::error_code ec;
  fs::rename(share / "dir" / "video.mp4", share / "dir" / "renamed.mp4", ec);
  EXPECT_TRUE(ec) << "file rename should be blocked while external source is open";
  ec.clear();
  fs::rename(share / "dir", share / "dir2", ec);
  EXPECT_TRUE(ec) << "parent rename should be blocked while external source is open";
  std::string buf(11, '\0');
  std::size_t got = 0;
  ASSERT_TRUE(media_share::read_file(file, 0, buf.data(), buf.size(), &got));
  EXPECT_EQ(buf, "HELLO-WORLD");
#else
  EXPECT_EQ(src.input, "/proc/self/fd/3");
  ASSERT_GE(src.fd, 3);
  std::size_t got = 0;
  char tail[6] = {};
  ASSERT_TRUE(media_share::read_file(file, 5, tail, 6, &got));
  EXPECT_EQ(std::string(tail, got), "-WORLD");
  // 新的 fd 是獨立的 open file description，從 0 開始讀，不會跟 file 的位移共用
  char head[5] = {};
  EXPECT_EQ(::pread(src.fd, head, 5, 0), 5);
  EXPECT_EQ(std::string(head, 5), "HELLO");
  EXPECT_EQ(::read(src.fd, head, 5), 5);
  EXPECT_EQ(std::string(head, 5), "HELLO");
#endif
}

TEST_F(MediaShareReadTest, ExternalSourceNotRedirectedByLinkSwap) {
  // 開檔之後才把原路徑換成指向分享根外的連結：已驗證的 handle 還是讀到原本那個檔
  fs::create_directories(share / "dir");
  put(share / "dir" / "video.mp4", "ORIGINAL");
  media_share::file_t file;
  std::string err;
  ASSERT_TRUE(media_share::open_external_file(0, "dir/video.mp4", &file, &err)) << err;
  media_share::external_source_t src;
  ASSERT_TRUE(media_share::make_external_source(file, &src, &err)) << err;
  std::error_code ec;
  fs::remove(share / "dir" / "video.mp4", ec);
#ifdef _WIN32
  // Windows 上 handle 沒有 FILE_SHARE_DELETE，連刪都刪不掉；內容仍然正確
  EXPECT_TRUE(ec);
  std::string buf(8, '\0');
  std::size_t got = 0;
  ASSERT_TRUE(media_share::read_file(file, 0, buf.data(), buf.size(), &got));
  EXPECT_EQ(buf, "ORIGINAL");
#else
  ASSERT_FALSE(ec) << ec.message();
  ASSERT_TRUE(make_link(share / "dir" / "video.mp4", outside / "secret.mp4"));
  char buf[8] = {};
  EXPECT_EQ(::pread(src.fd, buf, 8, 0), 8);
  EXPECT_EQ(std::string(buf, 8), "ORIGINAL");
#endif
}

TEST_F(MediaShareReadTest, ExternalOpenStillRefusesEscape) {
  fs::create_directories(share / "dir");
  ASSERT_TRUE(make_link(share / "escape", outside));
  media_share::file_t file;
  std::string err;
  EXPECT_FALSE(media_share::open_external_file(0, "escape/secret.mp4", &file, &err));
  EXPECT_FALSE(file.valid());
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(media_share::open_external_file(0, "../outside/secret.mp4", &file, &err));
}

TEST_F(MediaShareReadTest, OnlyVideoFilesAreServed) {
  // §REVIEW-1224 S2-3：清單只列影片，讀檔要用同一條規則（看請求的檔名）
  put(share / "notes.txt", "TEXT");
  put(share / "noext", "NOEXT");
  put(share / "Clip.MP4", "CLIP");
  media_share::file_t file;
  std::string err;
  for (const char *name : {"notes.txt", "noext", "notes.txt.", "notes.txt ", "missing.txt", ""}) {
    err.clear();
    EXPECT_FALSE(media_share::open_file(0, name, &file, &err)) << name;
    EXPECT_EQ(err, "not a file") << name;
    EXPECT_FALSE(media_share::open_external_file(0, name, &file, &err)) << name;
  }
  EXPECT_TRUE(media_share::open_file(0, "Clip.MP4", &file, &err)) << err;
  EXPECT_TRUE(media_share::open_external_file(0, "Clip.MP4", &file, &err)) << err;

  // 清單用連結自己的名字判斷，指到沒有副檔名的檔也列得出來，所以也要打得開（Windows 要有建立符號連結的權限才測得到）
#ifdef _WIN32
  const bool linked = CreateSymbolicLinkW((share / "movie.mkv").c_str(), (share / "noext").c_str(), 0x2 /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */) != 0;
#else
  const bool linked = make_link(share / "movie.mkv", share / "noext");
#endif
  if (linked) {
    EXPECT_TRUE(media_share::open_file(0, "movie.mkv", &file, &err)) << err;
  }
}

TEST_F(MediaShareReadTest, RootsWithStatusListsAvailableRoot) {
  put(share / "video.mp4", "VIDEO");
  const auto roots = media_share::roots_with_status();
  ASSERT_EQ(roots.size(), 1u);
  EXPECT_EQ(roots[0].index, 0);
  EXPECT_EQ(roots[0].name, "share");
  EXPECT_FALSE(roots[0].unavailable);
  EXPECT_FALSE(roots[0].drive);
  EXPECT_FALSE(roots[0].path.empty());
}

TEST_F(MediaShareReadTest, InvalidUtf8PathsFailWithoutThrowing) {
  // 設定檔或內部呼叫也可能帶進不合法的 UTF-8；Windows 的 fs::path 轉換會丟例外，所有入口都要先檢查並回失敗。
  put(share / "video.mp4", "VIDEO");
  std::string bad_rel = "sub/";
  bad_rel.push_back('\xff');
  bad_rel += ".mp4";
  std::string bad_name = "bad";
  bad_name.push_back('\xff');

  fs::path resolved;
  std::string err;
  EXPECT_FALSE(media_share::resolve(0, bad_rel, &resolved, &err));
  EXPECT_EQ(err, "bad path");

  media_share::file_t file;
  EXPECT_FALSE(media_share::open_file(0, bad_rel, &file, &err));
  EXPECT_EQ(err, "bad path");
  EXPECT_FALSE(file.valid());
  EXPECT_FALSE(media_share::open_external_file(0, bad_rel, &file, &err));
  EXPECT_EQ(err, "bad path");
  EXPECT_FALSE(file.valid());

  std::vector<media_share::entry_t> entries;
  EXPECT_FALSE(media_share::list(0, bad_rel, &entries, &err));
  EXPECT_EQ(err, "bad path");

  EXPECT_FALSE(media_share::valid_name(bad_name));
  const auto mkdir = media_share::make_directory(0, "", bad_name);
  EXPECT_EQ(mkdir.status, 400);
  EXPECT_EQ(mkdir.message, "bad name");

  const auto del = media_share::start_background("delete", 0, bad_rel, 0, "", false);
  EXPECT_NE(del.status, 200);
  EXPECT_EQ(del.job, 0u);
}

TEST_F(MediaShareReadTest, InvalidUtf8ConfigRootIsSkippedAndOthersStay) {
  // media_dirs 裡有不合法的 UTF-8 項目時只略過那一項，後面的根照原本編號列出來
  put(share / "video.mp4", "VIDEO");
  std::string bad_dir = "bad";
  bad_dir.push_back('\xff');
  config::nvhttp.media_dirs = {bad_dir, u8(share)};
  const auto roots = media_share::roots();
  ASSERT_EQ(roots.size(), 1u);
  EXPECT_EQ(roots[0].index, 1);
  EXPECT_EQ(roots[0].name, "share");
  media_share::file_t file;
  std::string err;
  EXPECT_TRUE(media_share::open_file(1, "video.mp4", &file, &err)) << err;
}

#ifdef _WIN32
TEST_F(MediaShareReadTest, SharedFolderMustBeTheConfiguredFolderItself) {
  // §REVIEW-1224 S2-4：設定的資料夾（或它上面任何一層）變成連結時，整個分享根都不可以用
  put(share / "video.mp4", "VIDEO");
  put(outside / "keep.mp4", "KEEP");
  std::vector<media_share::entry_t> entries;
  media_share::file_t file;
  std::string err;
  ASSERT_EQ(media_share::roots().size(), 1u);

  std::error_code ec;
  fs::rename(share, base / "share_moved", ec);
  ASSERT_FALSE(ec) << ec.message();
  ASSERT_TRUE(make_link(share, outside));
  EXPECT_TRUE(media_share::roots().empty());
  EXPECT_FALSE(media_share::open_file(0, "keep.mp4", &file, &err));
  EXPECT_FALSE(media_share::open_external_file(0, "keep.mp4", &file, &err));
  EXPECT_FALSE(media_share::list(0, "", &entries, &err));
  EXPECT_NE(media_share::make_directory(0, "", "made").status, 200);
  EXPECT_FALSE(present(outside / "made"));
  const auto del = media_share::start_background("delete", 0, "keep.mp4", 0, "", false);
  EXPECT_NE(del.status, 200);
  if (del.status == 200) {
    wait_job(del.job);
  }
  EXPECT_TRUE(present(outside / "keep.mp4"));

  ASSERT_TRUE(RemoveDirectoryW(share.c_str()));
  fs::rename(base / "share_moved", share, ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_EQ(media_share::roots().size(), 1u);
  EXPECT_TRUE(media_share::open_file(0, "video.mp4", &file, &err)) << err;
}

TEST_F(MediaShareReadTest, DefaultFolderFollowsARelocatedPublicFolder) {
  // C:\Users 整個搬到別的磁碟時，%PUBLIC% 仍是舊路徑、中間經過一個連結：預設資料夾照樣可以用；Videos 自己是連結就不行
  wchar_t saved[MAX_PATH + 1] = {};
  const DWORD n = GetEnvironmentVariableW(L"PUBLIC", saved, MAX_PATH);
  fs::create_directories(base / "disk2" / "Public" / "Videos");
  put(base / "disk2" / "Public" / "Videos" / "video.mp4", "VIDEO");
  ASSERT_TRUE(make_link(base / "users", base / "disk2"));
  SetEnvironmentVariableW(L"PUBLIC", (base / "users" / "Public").c_str());
  config::nvhttp.media_dirs.clear();
  media_share::file_t file;
  std::string err;
  EXPECT_EQ(media_share::roots().size(), 1u);
  EXPECT_TRUE(media_share::open_file(0, "video.mp4", &file, &err)) << err;
  file = media_share::file_t {};

  std::error_code ec;
  fs::rename(base / "disk2" / "Public" / "Videos", base / "disk2" / "Public" / "old", ec);
  ASSERT_FALSE(ec) << ec.message();
  EXPECT_TRUE(make_link(base / "disk2" / "Public" / "Videos", outside));
  EXPECT_TRUE(media_share::roots().empty());
  EXPECT_FALSE(media_share::open_file(0, "secret.mp4", &file, &err));
  SetEnvironmentVariableW(L"PUBLIC", n > 0 && n < MAX_PATH ? saved : nullptr);
}
#endif
