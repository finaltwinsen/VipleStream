/**
 * @file tests/unit/test_final_path_win.cpp
 * @brief §REVIEW-1224 S2-4、R014：檔案真正的位置在不在某個資料夾底下。
 */
#include "../tests_common.h"

#ifdef _WIN32

  #include <cstring>
  #include <filesystem>
  #include <fstream>
  #include <src/platform/windows/final_path.h>
  #include <string>
  #include <vector>
  #include <winioctl.h>

namespace fs = std::filesystem;
using platf::final_path::base_t;
using platf::final_path::is_link;

namespace {
  /// 在 link 建一個指到 target 的目錄連結（junction，不需要系統管理員；作法同 test_media_share_at.cpp）
  bool make_junction(const fs::path &link, const fs::path &target) {
    std::error_code ec;
    fs::create_directory(link, ec);
    const std::wstring print = fs::absolute(target).make_preferred().wstring();
    const std::wstring subst = L"\\??\\" + print;
    const auto sub_len = static_cast<WORD>(subst.size() * 2);
    const auto print_len = static_cast<WORD>(print.size() * 2);
    // REPARSE_DATA_BUFFER 的 mount point 版：8 位元組標頭＋4 個 WORD＋兩個以 0 結尾的字串
    std::vector<BYTE> buf(8 + 8 + sub_len + 2 + print_len + 2);
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    const WORD data_len = static_cast<WORD>(buf.size() - 8);
    const WORD words[4] = {0, sub_len, static_cast<WORD>(sub_len + 2), print_len};
    std::memcpy(buf.data(), &tag, 4);
    std::memcpy(buf.data() + 4, &data_len, 2);
    std::memcpy(buf.data() + 8, words, 8);
    std::memcpy(buf.data() + 16, subst.data(), sub_len);
    std::memcpy(buf.data() + 16 + sub_len + 2, print.data(), print_len);
    const HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()), nullptr, 0, &ret, nullptr);
    CloseHandle(h);
    return ok != FALSE;
  }

  class FinalPath: public testing::Test {
  protected:
    void SetUp() override {
      root = fs::temp_directory_path() / (L"viple_final_path_" + std::to_wstring(GetCurrentProcessId()));
      fs::create_directories(root / L"base" / L"封面 圖");
      fs::create_directories(root / L"base2");
      fs::create_directories(root / L"outside");
      for (const auto &f : {root / L"base" / L"a.jpg", root / L"base" / L"封面 圖" / L"庫.jpg", root / L"base2" / L"a.jpg", root / L"outside" / L"a.jpg"}) {
        std::ofstream(f) << "x";
      }
    }

    void TearDown() override {
      // 先拆連結本身再整個刪：fs::remove_all 會走進目錄連結
      for (const auto &l : links) {
        RemoveDirectoryW(l.c_str());
      }
      std::error_code ec;
      fs::remove_all(root, ec);
    }

    fs::path link(const fs::path &at, const fs::path &target) {
      EXPECT_TRUE(make_junction(at, target));
      links.push_back(at);
      return at;
    }

    fs::path root;
    std::vector<fs::path> links;
  };
}  // namespace

TEST_F(FinalPath, PlainFilesAreInside) {
  const base_t base {root / L"base"};
  ASSERT_TRUE(base.known());
  fs::path out;
  EXPECT_TRUE(base.contains(root / L"base" / L"a.jpg", &out));
  EXPECT_EQ(out, root / L"base" / L"a.jpg");
  EXPECT_TRUE(base.contains(root / L"base" / L"封面 圖" / L"庫.jpg", &out));
  EXPECT_EQ(out, root / L"base" / L"封面 圖" / L"庫.jpg");
  EXPECT_TRUE(base.contains(root / L"base", &out));
  EXPECT_EQ(out, root / L"base");
}

TEST_F(FinalPath, SpellingDoesNotMatter) {
  const base_t base {root / L"BASE" / L""};
  EXPECT_TRUE(base.contains(root / L"base" / L"A.JPG"));
  EXPECT_TRUE(base.contains(fs::path((root / L"outside" / L".." / L"base" / L"a.jpg").generic_wstring())));
}

TEST_F(FinalPath, SiblingAndMissingAreNotInside) {
  const base_t base {root / L"base"};
  EXPECT_FALSE(base.contains(root / L"base2" / L"a.jpg"));
  EXPECT_FALSE(base.contains(root / L"outside" / L"a.jpg"));
  EXPECT_FALSE(base.contains(root));
  EXPECT_FALSE(base.contains(root / L"base" / L"none.jpg"));
}

TEST_F(FinalPath, LinkIsJudgedByItsTarget) {
  const auto out_link = link(root / L"base" / L"out", root / L"outside");
  const auto in_link = link(root / L"base" / L"in", root / L"base" / L"封面 圖");
  const base_t base {root / L"base"};
  EXPECT_FALSE(base.contains(out_link / L"a.jpg"));
  EXPECT_FALSE(base.contains(out_link));
  fs::path out;
  EXPECT_TRUE(base.contains(in_link / L"庫.jpg", &out));
  EXPECT_EQ(out, root / L"base" / L"封面 圖" / L"庫.jpg");
}

TEST_F(FinalPath, BaseMayItselfBeALink) {
  const auto moved = link(root / L"moved", root / L"base");
  const base_t base {moved};
  EXPECT_TRUE(base.contains(moved / L"a.jpg"));
  EXPECT_TRUE(base.contains(root / L"base" / L"a.jpg"));
  EXPECT_FALSE(base.contains(root / L"outside" / L"a.jpg"));
}

TEST_F(FinalPath, LongPath) {
  fs::path deep = L"\\\\?\\" + (root / L"base").make_preferred().wstring();
  for (int i = 0; i < 6; i++) {
    deep /= std::wstring(60, L'd');
    ASSERT_TRUE(CreateDirectoryW(deep.c_str(), nullptr));
  }
  const base_t base {root / L"base"};
  EXPECT_TRUE(base.contains(deep));
  for (int i = 0; i < 6; i++) {
    RemoveDirectoryW(deep.c_str());
    deep = deep.parent_path();
  }
}

TEST_F(FinalPath, UnknownBase) {
  const base_t base {root / L"none"};
  EXPECT_FALSE(base.known());
  EXPECT_FALSE(base.contains(root / L"base" / L"a.jpg"));
}

TEST_F(FinalPath, IsLink) {
  EXPECT_TRUE(is_link(link(root / L"l", root / L"outside")));
  EXPECT_FALSE(is_link(root / L"outside"));
  EXPECT_FALSE(is_link(root / L"outside" / L"a.jpg"));
  EXPECT_FALSE(is_link(root / L"none"));
}

#endif
