/**
 * @file tests/unit/test_config_acl.cpp
 * @brief 新建機密檔的權限（src/platform/windows/config_acl.cpp）。§REVIEW-1224 S4-2。
 *
 * 只在 Windows 有內容。設定目錄是「測試執行檔旁邊的 config」，由這裡自己建立；要有提升的管理員權限才會真的收緊，
 * 一般權限執行時相關案例略過。
 */
#ifdef _WIN32

  #include "../tests_common.h"

  // standard includes
  #include <filesystem>
  #include <fstream>
  #include <iterator>
  #include <string>

  // platform includes
  #include <Windows.h>
  #include <aclapi.h>
  #include <sddl.h>

  // local includes
  #include <src/platform/windows/config_acl.h>

namespace fs = std::filesystem;
namespace ca = platf::config_acl;

namespace {
  std::string dacl_of(const fs::path &file) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) {
      return {};
    }
    LPSTR text = nullptr;
    std::string out;
    if (ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text, nullptr)) {
      out = text;
      LocalFree(text);
    }
    LocalFree(sd);
    return out;
  }

  void write_text(const fs::path &file, const std::string &text) {
    std::ofstream out {file};  // 和 file_handler::write_file() 一樣的截斷式開檔
    out << text;
  }

  std::string read_text(const fs::path &file) {
    std::ifstream in {file};
    return {std::istreambuf_iterator<char> {in}, {}};
  }

  /// <測試執行檔的目錄>\config，裡面放一份已經收緊的 sunshine.conf（代表這個目錄由服務管理）
  class ConfigAcl: public testing::Test {
  protected:
    void SetUp() override {
      WCHAR module_path[MAX_PATH] {};
      ASSERT_NE(GetModuleFileNameW(nullptr, module_path, MAX_PATH), 0u);
      config = fs::path {module_path}.remove_filename() / "config";
      ASSERT_FALSE(fs::exists(config)) << "the directory next to the test binary is in use";
      fs::create_directories(config / "credentials");
      PSECURITY_DESCRIPTOR sd = nullptr;
      ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &sd, nullptr));
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
      const HANDLE conf = CreateFileW((config / "sunshine.conf").c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
      LocalFree(sd);
      ASSERT_NE(conf, INVALID_HANDLE_VALUE);
      CloseHandle(conf);
      ours = true;
      if (ca::new_secret_file_sd(config / "probe").empty()) {
        GTEST_SKIP() << "needs an elevated administrator";
      }
    }

    void TearDown() override {
      if (ours) {
        std::error_code ec;
        fs::remove_all(config, ec);
      }
    }

    fs::path config;
    bool ours = false;
  };
}  // namespace

TEST_F(ConfigAcl, CoversTopLevelAndCredentialsOnly) {
  EXPECT_FALSE(ca::new_secret_file_sd(config / "credentials" / "cakey.pem").empty());
  EXPECT_FALSE(ca::new_secret_file_sd(config / "CREDENTIALS" / "sub" / "cakey.pem").empty());
  EXPECT_TRUE(ca::new_secret_file_sd(config / "covers" / "cakey.pem").empty());
  EXPECT_TRUE(ca::new_secret_file_sd(config / "credentials-old" / "cakey.pem").empty());
  EXPECT_TRUE(ca::new_secret_file_sd(config / "credentials" / ".." / ".." / "cakey.pem").empty());
}

TEST_F(ConfigAcl, KeyFileIsProtectedFromTheStart) {
  const auto key = config / "credentials" / "cakey.pem";
  const std::string expected = "D:P(A;;FA;;;SY)(A;;FA;;;BA)";
  EXPECT_TRUE(ca::precreate_secret_file(key));
  EXPECT_EQ(dacl_of(key), expected);
  write_text(key, "key");
  EXPECT_EQ(dacl_of(key), expected);
  EXPECT_EQ(read_text(key), "key");
}

// 只缺憑證檔的主機也會重新產生：既有的金鑰檔要能照原流程覆寫，不能因為檔案已存在就失敗
TEST_F(ConfigAcl, ExistingFileIsLeftAloneAndStillWritable) {
  const auto key = config / "credentials" / "cakey.pem";
  write_text(key, "old");
  const auto before = dacl_of(key);
  EXPECT_FALSE(ca::precreate_secret_file(key));
  EXPECT_EQ(read_text(key), "old");
  EXPECT_EQ(dacl_of(key), before);
  write_text(key, "new");
  EXPECT_EQ(read_text(key), "new");
}

TEST_F(ConfigAcl, OutsideTheConfigDirectoryNothingHappens) {
  const auto other = config / "elsewhere";
  fs::create_directories(other);
  EXPECT_FALSE(ca::precreate_secret_file(other / "cakey.pem"));
  EXPECT_FALSE(fs::exists(other / "cakey.pem"));
}

#endif  // _WIN32
