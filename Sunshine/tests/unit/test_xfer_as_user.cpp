/**
 * @file tests/unit/test_xfer_as_user.cpp
 * @brief §XFER-AS-USER（R002）：收檔時檔案動作用誰的身分做（src/xfer_as_user.h）。
 *
 * 用一個假的檔案系統跑重現順序。獨立編譯：scripts/ut/ut_build.cmd test_xfer_as_user（只依賴標頭）。
 */
#include "../tests_common.h"

#include <src/xfer_as_user.h>

#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>

namespace xu = xfer_as_user;

namespace {
  using token_t = std::shared_ptr<std::string>;  ///< 內容是使用者名稱

  /// 只模擬這件事需要的：誰能寫哪個資料夾、資料夾可以是連到別處的 junction
  struct fake_fs_t {
    std::string identity = "SYSTEM";  ///< 目前執行緒的身分
    std::map<std::string, std::set<std::string>> writers;  ///< 實際資料夾 → 誰能寫（SYSTEM 到處都能）
    std::map<std::string, std::set<std::string>> readers;  ///< 實際檔案 → 誰能讀（SYSTEM 到處都能）
    std::map<std::string, std::string> junctions;  ///< 資料夾 → 實際指到哪裡
    std::set<std::string> files;  ///< 實際位置

    std::string real_dir(const std::string &dir) const {
      const auto it = junctions.find(dir);
      return it == junctions.end() ? dir : it->second;
    }

    bool can_write(const std::string &dir) const {
      if (identity == "SYSTEM") {
        return true;
      }
      const auto it = writers.find(real_dir(dir));
      return it != writers.end() && it->second.count(identity) != 0;
    }

    bool create(const std::string &dir, const std::string &name) {
      return can_write(dir) && files.insert(real_dir(dir) + '/' + name).second;
    }

    bool remove(const std::string &dir, const std::string &name) {
      return can_write(dir) && files.erase(real_dir(dir) + '/' + name) != 0;
    }

    bool can_read(const std::string &path) const {
      if (identity == "SYSTEM") {
        return true;
      }
      const auto it = readers.find(path);
      return it != readers.end() && it->second.count(identity) != 0;
    }

    bool read_file(const std::string &path) const {
      return files.count(path) != 0 && can_read(path);
    }

    /// 換成權杖的身分執行；allow＝false 模擬 ImpersonateLoggedOnUser 失敗。和 platf::impersonate_current_user 一樣攔下例外
    auto impersonate(bool allow = true) {
      return [this, allow](const token_t &t, auto &&body) {
        if (!allow) {
          return false;
        }
        const auto before = identity;
        identity = *t;
        bool ok = true;
        try {
          body();
        } catch (const std::exception &) {
          ok = false;
        }
        identity = before;
        return ok;
      };
    }
  };

  const std::string k_downloads = "C:/Users/mallory/Downloads";
  const std::string k_system32 = "C:/Windows/System32";

  fake_fs_t make_fs() {
    fake_fs_t fs;
    fs.writers[k_downloads] = {"mallory"};
    fs.files.insert(k_system32 + "/kernel32.dll");
    return fs;
  }

  xu::owner_t<token_t> mallory() {
    return {true, std::make_shared<std::string>("mallory")};
  }
}  // namespace

// 重現：一般使用者把自己的下載資料夾換成指向 System32 的 junction，再從 client 送一個檔過來。
// 改之前（服務用自己的身分）寫得進去；改之後用他的身分，寫不進去
TEST(XferAsUser, ReproJunctionToProtectedFolder) {
  auto fs = make_fs();
  fs.junctions[k_downloads] = k_system32;

  bool created = false;
  const xu::owner_t<token_t> service_itself;  // 改之前：不分資料夾是誰的，一律是服務自己
  ASSERT_TRUE(xu::act(service_itself, fs.impersonate(), [&]() {
    created = fs.create(k_downloads, "evil.dll");
  }));
  EXPECT_TRUE(created);
  EXPECT_EQ(fs.files.count(k_system32 + "/evil.dll"), 1u) << "改之前：內容落在 System32";

  fs.files.erase(k_system32 + "/evil.dll");
  EXPECT_TRUE(xu::act(mallory(), fs.impersonate(), [&]() {
    created = fs.create(k_downloads, "evil.dll");
  }));
  EXPECT_FALSE(created);
  EXPECT_EQ(fs.files.count(k_system32 + "/evil.dll"), 0u);
  EXPECT_EQ(fs.identity, "SYSTEM") << "做完要換回來";
}

// 重現：傳到一半才換成 junction，然後取消 → 服務照路徑刪檔，刪掉 System32 裡的同名檔
TEST(XferAsUser, ReproDeleteThroughJunction) {
  auto fs = make_fs();
  const auto owner = mallory();
  ASSERT_TRUE(xu::act(owner, fs.impersonate(), [&]() {
    ASSERT_TRUE(fs.create(k_downloads, "kernel32.dll"));
  }));
  fs.junctions[k_downloads] = k_system32;

  auto before = fs;
  ASSERT_TRUE(xu::act(xu::owner_t<token_t> {}, before.impersonate(), [&]() {
    before.remove(k_downloads, "kernel32.dll");
  }));
  EXPECT_EQ(before.files.count(k_system32 + "/kernel32.dll"), 0u) << "改之前：系統檔被刪掉";

  EXPECT_TRUE(xu::act(owner, fs.impersonate(), [&]() {
    EXPECT_FALSE(fs.remove(k_downloads, "kernel32.dll"));
  }));
  EXPECT_EQ(fs.files.count(k_system32 + "/kernel32.dll"), 1u);
}

// 正常情況：存進他自己的下載資料夾；資料夾連到他自己寫得進去的地方（OneDrive、別的磁碟）也照常
TEST(XferAsUser, NormalAndRedirectedFolders) {
  auto fs = make_fs();
  const auto owner = mallory();
  bool ok = false;
  EXPECT_TRUE(xu::act(owner, fs.impersonate(), [&]() {
    ok = fs.create(k_downloads, "photo.jpg");
  }));
  EXPECT_TRUE(ok);

  fs.writers["D:/OneDrive/Downloads"] = {"mallory"};
  fs.junctions[k_downloads] = "D:/OneDrive/Downloads";
  EXPECT_TRUE(xu::act(owner, fs.impersonate(), [&]() {
    ok = fs.create(k_downloads, "photo.jpg");
  }));
  EXPECT_TRUE(ok);
  EXPECT_EQ(fs.files.count("D:/OneDrive/Downloads/photo.jpg"), 1u);
}

// 換不到那個身分：什麼都不做，絕不用服務自己的身分補做
TEST(XferAsUser, NeverFallsBackToOwnIdentity) {
  auto fs = make_fs();
  int runs = 0;
  EXPECT_FALSE(xu::act(mallory(), fs.impersonate(false), [&]() {
    ++runs;
  }));
  EXPECT_EQ(runs, 0);

  // 傳輸已經收尾、權杖放掉了：同樣不做，不可以因為權杖是空的就當成「自己的資料夾」
  auto closed = mallory();
  closed.token.reset();
  EXPECT_FALSE(xu::act(closed, fs.impersonate(), [&]() {
    ++runs;
  }));
  EXPECT_EQ(runs, 0);
}

// 做到一半丟例外：回報沒做完，身分也換回來了
TEST(XferAsUser, ExceptionCountsAsNotDone) {
  auto fs = make_fs();
  EXPECT_FALSE(xu::act(mallory(), fs.impersonate(), []() {
    throw std::runtime_error("disk offline");
  }));
  EXPECT_EQ(fs.identity, "SYSTEM");
}

// 不是服務、或沒有人登入（服務自己的資料夾）：直接做，不碰模擬
TEST(XferAsUser, OwnFolderRunsDirectly) {
  bool ran = false;
  EXPECT_TRUE(xu::act(
    xu::owner_t<token_t> {},
    [](const token_t &, auto &&) {
      ADD_FAILURE() << "自己的資料夾不應該換身分";
      return false;
    },
    [&]() {
      ran = true;
    }
  ));
  EXPECT_TRUE(ran);
}

// §XFER-SEND-AS-USER 重現：一般使用者要求主機送一個他自己讀不到的系統檔給 client。
// 改之前（服務用自己的身分）讀得到、送得出去；改之後用他的身分，讀不到就送不出去。
TEST(XferAsUser, ReproSendUnreadableFile) {
  auto fs = make_fs();
  const std::string k_protected = k_system32 + "/config/SAM";
  const std::string k_own_file = "C:/Users/mallory/Documents/report.txt";
  fs.files.insert(k_protected);
  fs.files.insert(k_own_file);
  fs.readers[k_own_file] = {"mallory"};

  bool opened = false;
  const xu::owner_t<token_t> service_itself;  // 改之前：open_for_send 直接用服務身分
  ASSERT_TRUE(xu::act(service_itself, fs.impersonate(), [&]() {
    opened = fs.read_file(k_protected);
  }));
  EXPECT_TRUE(opened) << "改之前：服務替使用者讀到了受保護檔案";

  opened = true;
  EXPECT_TRUE(xu::act(mallory(), fs.impersonate(), [&]() {
    opened = fs.read_file(k_protected);
  }));
  EXPECT_FALSE(opened) << "改之後：使用者自己讀不到的檔案送不出去";
  EXPECT_EQ(fs.identity, "SYSTEM") << "做完要換回來";

  // 正常情況：使用者自己讀得到的檔案照常送出
  opened = false;
  EXPECT_TRUE(xu::act(mallory(), fs.impersonate(), [&]() {
    opened = fs.read_file(k_own_file);
  }));
  EXPECT_TRUE(opened);

  // 服務在跑但取不到登入使用者權杖（沒有人登入）：絕不退回服務身分
  xu::owner_t<token_t> missing_token {true, nullptr};
  int runs = 0;
  EXPECT_FALSE(xu::act(missing_token, fs.impersonate(), [&]() {
    ++runs;
    opened = fs.read_file(k_protected);
  }));
  EXPECT_EQ(runs, 0);
}
