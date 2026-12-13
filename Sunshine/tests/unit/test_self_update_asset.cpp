/**
 * @file tests/unit/test_self_update_asset.cpp
 * @brief Windows server 發行檔名的選檔。只測 header 裡不連網的函式。
 *
 * asset_name_for 與 apply_asset_fields 在 self_update.cpp 的匿名命名空間，
 * 測試碰不到。它們選名字與改網址時呼叫的就是這裡的三個函式。
 * 用 bool 表示是不是 Windows，所以這支測試在 Linux 建置機上測的是同一套規則。
 */
#include "../tests_common.h"

#include <src/self_update.h>

#include <string>
#include <vector>

namespace {
  const std::string kVer = "2.0.400";
  const std::string kWinNew = "VipleStream-Server-2.0.400-windows-x64.zip";
  const std::string kWinOld = "VipleStream-Server-2.0.400.zip";
  const std::string kDeb = "VipleStream-Server-2.0.400-linux-x64.deb";

  const std::vector<std::string> kWinEvil = {
    "VipleStream-Server-2.0.400-windows-x64-evil.zip",
    "VipleStream-Server-2.0.400-debug.zip",
    "VipleStream-Server-2.0.400-evil.zip",
    "VipleStream-Server-2.0.400.zip.bak",
    "VipleStream-Server-2.0.400-windows-x64.zip.exe",
    "VipleStream-Server-2.0.400-windows-x64.ZIP",
    "VipleStream-Server-2.0.400.ZIP",
    "viplestream-server-2.0.400-windows-x64.zip",
    "VipleStream-Server-2.0.399-windows-x64.zip",
    "VipleStream-Server-2.0.399.zip",
    "XVipleStream-Server-2.0.400-windows-x64.zip",
    kDeb,
  };

  const std::vector<std::string> kLinuxEvil = {
    kWinNew,
    kWinOld,
    "VipleStream-Server-2.0.400-linux-x64-evil.deb",
    "VipleStream-Server-2.0.400-linux-x64-debug.deb",
    "VipleStream-Server-2.0.400.deb",
    "VipleStream-Server-2.0.400-linux-x64.DEB",
    "VipleStream-Server-2.0.400-linux-x64.deb.bak",
    "viplestream-server-2.0.400-linux-x64.deb",
    "VipleStream-Server-2.0.399-linux-x64.deb",
  };
}  // namespace

TEST(ServerAssetName, PreferredAndLegacy) {
  EXPECT_EQ(self_update::preferred_server_asset_name(true, kVer), kWinNew);
  EXPECT_EQ(self_update::legacy_server_asset_name(true, kVer), kWinOld);
  EXPECT_EQ(self_update::preferred_server_asset_name(false, kVer), kDeb);
  EXPECT_TRUE(self_update::legacy_server_asset_name(false, kVer).empty());
  EXPECT_EQ(self_update::server_asset_download_url(kVer, kWinNew),
            "https://github.com/finaltwinsen/VipleStream/releases/download/v2.0.400/" + kWinNew);
  EXPECT_EQ(self_update::server_asset_download_url(kVer, kWinOld),
            "https://github.com/finaltwinsen/VipleStream/releases/download/v2.0.400/" + kWinOld);
  EXPECT_EQ(self_update::server_asset_download_url(kVer, kDeb),
            "https://github.com/finaltwinsen/VipleStream/releases/download/v2.0.400/" + kDeb);
}

TEST(ServerAssetName, WindowsOnlyOld) {
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, {kWinOld}), kWinOld);
}

TEST(ServerAssetName, WindowsOnlyNew) {
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, {kWinNew}), kWinNew);
}

TEST(ServerAssetName, WindowsBothNewFirst) {
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, {kWinNew, kWinOld}), kWinNew);
}

TEST(ServerAssetName, WindowsBothOldFirst) {
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, {kWinOld, kWinNew}), kWinNew);
}

TEST(ServerAssetName, WindowsEvilDoesNotWin) {
  EXPECT_TRUE(self_update::choose_server_asset_name(true, kVer, kWinEvil).empty());

  std::vector<std::string> evilThenBoth = kWinEvil;
  evilThenBoth.push_back(kWinOld);
  evilThenBoth.push_back(kWinNew);
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, evilThenBoth), kWinNew);

  std::vector<std::string> oldFirst = kWinEvil;
  oldFirst.insert(oldFirst.begin(), kWinOld);
  oldFirst.push_back(kWinNew);
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, oldFirst), kWinNew);
}

TEST(ServerAssetName, EmptyList) {
  EXPECT_TRUE(self_update::choose_server_asset_name(true, kVer, {}).empty());
  EXPECT_TRUE(self_update::choose_server_asset_name(false, kVer, {}).empty());
}

TEST(ServerAssetName, WindowsIgnoresDeb) {
  EXPECT_TRUE(self_update::choose_server_asset_name(true, kVer, {kDeb}).empty());
  EXPECT_EQ(self_update::choose_server_asset_name(true, kVer, {kDeb, kWinOld}), kWinOld);
}

TEST(ServerAssetName, LinuxOnlyDeb) {
  EXPECT_EQ(self_update::choose_server_asset_name(false, kVer, {kDeb}), kDeb);
}

TEST(ServerAssetName, LinuxIgnoresWindowsAndEvil) {
  EXPECT_TRUE(self_update::choose_server_asset_name(false, kVer, kLinuxEvil).empty());

  std::vector<std::string> evilThenDeb = kLinuxEvil;
  evilThenDeb.insert(evilThenDeb.begin(), "noise");
  evilThenDeb.push_back(kDeb);
  EXPECT_EQ(self_update::choose_server_asset_name(false, kVer, evilThenDeb), kDeb);

  EXPECT_EQ(self_update::choose_server_asset_name(false, kVer, {kDeb, kWinNew, kWinOld}), kDeb);
}

TEST(ServerAssetUrl, BrowserWins) {
  const std::string previous = self_update::server_asset_download_url(kVer, kWinNew);
  const auto url = self_update::server_asset_url_after_choice(
    kVer, kWinNew, previous, kWinOld, "https://example.invalid/old");
  EXPECT_EQ(url, "https://example.invalid/old");
}

TEST(ServerAssetUrl, BrowserWinsWhenPreviousEmpty) {
  const auto url = self_update::server_asset_url_after_choice(
    kVer, kWinNew, "", kWinOld, "https://example.invalid/browser");
  EXPECT_EQ(url, "https://example.invalid/browser");
}

TEST(ServerAssetUrl, RebuildWhenNameChangesAndBrowserEmpty) {
  const std::string previous = self_update::server_asset_download_url(kVer, kWinNew);
  const auto url = self_update::server_asset_url_after_choice(kVer, kWinNew, previous, kWinOld, "");
  EXPECT_EQ(url, self_update::server_asset_download_url(kVer, kWinOld));
  EXPECT_EQ(url.find(kWinNew), std::string::npos);
}

TEST(ServerAssetUrl, SameNameKeepsPreviousWhenBrowserEmpty) {
  const std::string previous = "https://example.invalid/same";
  const auto url = self_update::server_asset_url_after_choice(kVer, kWinOld, previous, kWinOld, "");
  EXPECT_EQ(url, previous);
}

TEST(ServerAssetUrl, EmptyPreviousStaysEmpty) {
  // 假 release 先把網址清掉。沒有 browser_download_url 時不能組回 GitHub。
  const auto url = self_update::server_asset_url_after_choice(kVer, kWinNew, "", kWinOld, "");
  EXPECT_TRUE(url.empty());
}

namespace {
  const std::string kTar = "VipleStream-Server-2.0.400-linux-x64.tar.zst";

  using self_update::linux_install_kind;
  using self_update::classify_linux_install_path;
}  // namespace

TEST(ServerAssetName, LinuxPortableNameDoesNotReplaceDeb) {
  EXPECT_EQ(self_update::portable_server_asset_name(kVer), kTar);
  EXPECT_EQ(self_update::preferred_server_asset_name(false, kVer), kDeb);
  EXPECT_EQ(self_update::choose_linux_server_asset_name(true, kVer, {kTar}), kTar);
  EXPECT_EQ(self_update::choose_linux_server_asset_name(false, kVer, {kDeb}), kDeb);
  EXPECT_TRUE(self_update::choose_linux_server_asset_name(true, kVer, {kDeb}).empty());
  EXPECT_TRUE(self_update::choose_linux_server_asset_name(false, kVer, {kTar}).empty());
  EXPECT_TRUE(self_update::choose_linux_server_asset_name(true, kVer, {kTar + ".evil", kDeb, kWinNew}).empty());
  EXPECT_EQ(self_update::choose_linux_server_asset_name(true, kVer, {kDeb, kTar, "VipleStream-Server-2.0.400-linux-x64.tar.zst.bak"}), kTar);
  EXPECT_EQ(self_update::choose_server_asset_name(false, kVer, {kTar, kDeb}), kDeb);
  EXPECT_TRUE(self_update::choose_server_asset_name(false, kVer, {kTar}).empty());
}

TEST(LinuxInstallPath, PortableRoots) {
  const auto opt = classify_linux_install_path("/opt/viplestream-server/2.0.338/bin/viplestream-server", "/home/alice");
  EXPECT_EQ(opt.kind, linux_install_kind::portable);
  EXPECT_EQ(opt.root, "/opt/viplestream-server");
  EXPECT_EQ(opt.version, "2.0.338");
  EXPECT_FALSE(opt.via_current);

  const auto varopt = classify_linux_install_path("/var/opt/viplestream-server/2.0.338/bin/viplestream-server", "");
  EXPECT_EQ(varopt.kind, linux_install_kind::portable);
  EXPECT_EQ(varopt.root, "/var/opt/viplestream-server");
  EXPECT_EQ(varopt.version, "2.0.338");

  const auto user = classify_linux_install_path("/home/alice/.local/opt/viplestream-server/2.0.338/bin/viplestream-server", "/home/alice");
  EXPECT_EQ(user.kind, linux_install_kind::portable);
  EXPECT_EQ(user.root, "/home/alice/.local/opt/viplestream-server");
  EXPECT_EQ(user.version, "2.0.338");
}

TEST(LinuxInstallPath, CurrentAndDebAndRejects) {
  const auto via = classify_linux_install_path("/opt/viplestream-server/current/bin/viplestream-server", "");
  EXPECT_EQ(via.kind, linux_install_kind::portable);
  EXPECT_TRUE(via.via_current);
  EXPECT_TRUE(via.version.empty());
  EXPECT_EQ(via.root, "/opt/viplestream-server");

  const auto bare = classify_linux_install_path("/opt/viplestream-server/2.0.338", "");
  EXPECT_EQ(bare.kind, linux_install_kind::not_portable);

  const auto deb = classify_linux_install_path("/usr/bin/viplestream-server", "/home/alice");
  EXPECT_EQ(deb.kind, linux_install_kind::not_portable);

  const auto evil = classify_linux_install_path("/opt/viplestream-server-evil/2.0.338/bin/viplestream-server", "");
  EXPECT_EQ(evil.kind, linux_install_kind::not_portable);

  const auto wrong_home = classify_linux_install_path(
    "/home/alice/.local/opt/viplestream-server/2.0.338/bin/viplestream-server", "/home/bob");
  EXPECT_EQ(wrong_home.kind, linux_install_kind::not_portable);

  const auto dots = classify_linux_install_path("/opt/viplestream-server/2.0.338/bin/../bin/viplestream-server", "");
  EXPECT_EQ(dots.kind, linux_install_kind::not_portable);

  const auto bad_ver = classify_linux_install_path("/opt/viplestream-server/..hidden/bin/viplestream-server", "");
  EXPECT_EQ(bad_ver.kind, linux_install_kind::not_portable);
}

TEST(PortableArchiveMember, AcceptsTreeAndRejectsEscapes) {
  EXPECT_TRUE(self_update::portable_archive_member_ok("viplestream-server/bin/viplestream-server", ""));
  EXPECT_TRUE(self_update::portable_archive_member_ok("dir/", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("../etc/passwd", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("/etc/passwd", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("foo/../../x", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("ok/./file", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("a\\b", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("ok/file", "/etc/passwd"));
  EXPECT_FALSE(self_update::portable_archive_member_ok("ok/file", "inside", true));
  EXPECT_FALSE(self_update::portable_archive_member_ok("has\nnewline", ""));
  // §REVIEW-1213 U072#3：- 開頭的分量會被 mv 當成選項
  EXPECT_FALSE(self_update::portable_archive_member_ok("viplestream-server/-t.", ""));
  EXPECT_FALSE(self_update::portable_archive_member_ok("viplestream-server/--target-directory=.", ""));
  EXPECT_TRUE(self_update::portable_archive_member_ok("viplestream-server/a-b", ""));
}

TEST(LocalPackageVersion, ParsesKnownFormatsAndRejectsInvalid) {
  EXPECT_EQ(self_update::parse_server_package_version("VipleStream-Server-2.0.566-windows-x64.zip"), "2.0.566");
  EXPECT_EQ(self_update::parse_server_package_version("VipleStream-Server-2.0.566.zip"), "2.0.566");
  EXPECT_EQ(self_update::parse_server_package_version("VipleStream-Server-2.0.566-linux-x64.deb"), "2.0.566");
  EXPECT_EQ(self_update::parse_server_package_version("VipleStream-Server-2.0.566-linux-x64.tar.zst"), "2.0.566");
  EXPECT_EQ(self_update::parse_server_package_version("VipleStream-Server-2.1.1-windows-x64.zip"), "2.1.1");

  EXPECT_TRUE(self_update::parse_server_package_version("").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("custom-build.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("viplestream-server-2.0.566-windows-x64.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("XVipleStream-Server-2.0.566.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566-windows-x64.ZIP").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566-debug.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566-windows-x64-evil.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566.zip.bak").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566.deb").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-latest.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2..0.zip").empty());
  EXPECT_TRUE(self_update::parse_server_package_version("VipleStream-Server-2.0.566..zip").empty());
}
