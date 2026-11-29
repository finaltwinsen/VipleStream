/**
 * @file src/platform/linux/portable.cpp
 * @brief § LINUX-PORTABLE：由 /proc/self/exe 推資源目錄，並探測系統 CA 憑證。
 */
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)

#include "src/platform/linux/portable.h"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

#include <linux/limits.h>
#include <unistd.h>

#include <curl/curl.h>

#include "src/logging.h"

namespace {
  // 跟 platform/linux/misc.cpp 的 restart_on_exit 同一套：dpkg／自我更新把執行檔換掉之後，
  // readlink 會在路徑後面加 " (deleted)"，不去掉的話資源目錄會指到不存在的位置。
  constexpr char kDeleted[] = " (deleted)";

  std::string resolve_assets_dir() {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n < 0) {
      BOOST_LOG(error) << "[VIPLE-PORTABLE] readlink /proc/self/exe failed errno=" << errno;
      return {};
    }
    buf[n] = '\0';
    std::size_t len = static_cast<std::size_t>(n);
    constexpr std::size_t kDeletedLen = sizeof(kDeleted) - 1;
    if (len > kDeletedLen && std::strcmp(buf + (len - kDeletedLen), kDeleted) == 0) {
      len -= kDeletedLen;
      buf[len] = '\0';
    }

    const std::string_view full(buf, len);
    const auto slash = full.find_last_of('/');
    std::filesystem::path exe_dir;
    if (slash == std::string_view::npos) {
      exe_dir = ".";
    }
    else if (slash == 0) {
      exe_dir = "/";
    }
    else {
      exe_dir = std::string(full.substr(0, slash));
    }

    const auto relative = exe_dir / ".." / "share" / "viplestream-server";
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(relative, ec);
    if (ec) {
      return relative.lexically_normal().string();
    }
    return canonical.string();
  }

  std::string resolve_ca_bundle() {
    // 順序跟 docs/linux_portable_server.md §4.3 一樣。
    static constexpr const char *kCandidates[] = {
      "/etc/ssl/certs/ca-certificates.crt",  // Debian、Ubuntu、Arch
      "/etc/pki/tls/certs/ca-bundle.crt",  // Fedora、RHEL
      "/etc/ssl/ca-bundle.pem",  // openSUSE
      "/etc/ssl/cert.pem",
    };
    std::error_code ec;
    for (const char *candidate : kCandidates) {
      if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
        return candidate;
      }
      ec.clear();
    }
    return {};
  }
}  // namespace

namespace platf {
  const std::string &portable_assets_dir() {
    static const std::string dir = resolve_assets_dir();
    return dir;
  }

  const std::string &ca_bundle_path() {
    static const std::string path = resolve_ca_bundle();
    return path;
  }

  void apply_portable_ca_info(void *curl) {
    if (curl == nullptr) {
      return;
    }
    const std::string &ca = ca_bundle_path();
    if (ca.empty()) {
      return;
    }
    curl_easy_setopt(static_cast<CURL *>(curl), CURLOPT_CAINFO, ca.c_str());
  }

  void log_portable_paths() {
    static std::once_flag once;
    std::call_once(once, [] {
      const std::string &dir = portable_assets_dir();
      if (dir.empty()) {
        BOOST_LOG(error) << "[VIPLE-PORTABLE] cannot resolve assets directory from /proc/self/exe";
      }
      else {
        BOOST_LOG(info) << "[VIPLE-PORTABLE] assets " << dir;
      }
      const std::string &ca = ca_bundle_path();
      if (ca.empty()) {
        BOOST_LOG(warning) << "[VIPLE-CA] no CA bundle found; curl keeps its build-time default";
      }
      else {
        BOOST_LOG(info) << "[VIPLE-CA] " << ca;
      }
    });
  }
}  // namespace platf

#endif
