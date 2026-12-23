/**
 * @file tests/unit/platform/linux/test_misc.cpp
 * @brief Linux 平台工具函式的測試（依上游 Sunshine c553565b 的 tests/unit/platform/linux/test_misc.cpp 改寫）。
 *
 * sanitize_process_environment() 定義在 src/platform/linux/env_sanitize.h（只依賴 C 標準函式庫），
 * 這個檔可以不連 misc.cpp 單獨編譯。tests 的 GLOB 在 Windows 也會收到這個檔，所以整個包在 __linux__ 裡。
 */

#ifdef __linux__

  // standard includes
  #include <array>
  #include <cstdlib>
  #include <functional>
  #include <optional>
  #include <string>

  // lib includes
  #include <gtest/gtest.h>

  // local includes
  #include "src/platform/linux/misc.h"
  #include "src/thread_safe.h"

namespace {
  /**
   * @brief 測試結束時把一個環境變數還原成原本的值（原本沒有就刪掉）。
   */
  class environment_guard_t {
  public:
    explicit environment_guard_t(const char *name):
        name_ {name} {
      if (const char *value = std::getenv(name)) {
        value_ = value;
      }
    }

    ~environment_guard_t() {
      if (value_) {
        setenv(name_.c_str(), value_->c_str(), 1);
      } else {
        unsetenv(name_.c_str());
      }
    }

    environment_guard_t(const environment_guard_t &) = delete;
    environment_guard_t &operator=(const environment_guard_t &) = delete;

  private:
    std::string name_;
    std::optional<std::string> value_;
  };

  // 獨立寫一份（前 12 個與上游測試相同，其餘是 §REVIEW-1224 S4-1 補的）：實作的清單少了任何一項，這裡會抓到
  constexpr std::array unsafe_environment_variables {
    "GDK_PIXBUF_MODULEDIR",
    "GDK_PIXBUF_MODULE_FILE",
    "GIO_EXTRA_MODULES",
    "GTK3_MODULES",
    "GTK_EXE_PREFIX",
    "GTK_IM_MODULE_FILE",
    "GTK_MODULES",
    "GTK_PATH",
    "QML2_IMPORT_PATH",
    "QML_IMPORT_PATH",
    "QT_PLUGIN_PATH",
    "QT_QPA_PLATFORM_PLUGIN_PATH",
    "__EGL_VENDOR_LIBRARY_DIRS",
    "__EGL_VENDOR_LIBRARY_FILENAMES",
    "__EGL_EXTERNAL_PLATFORM_CONFIG_DIRS",
    "__EGL_EXTERNAL_PLATFORM_CONFIG_FILENAMES",
    "GBM_BACKEND",
    "GBM_BACKENDS_PATH",
    "GBM_DRIVERS_PATH",
    "LIBGL_DRIVERS_DIR",
    "LIBGL_DRIVERS_PATH",
    "MESA_LOADER_DRIVER_OVERRIDE",
    "LIBVA_DRIVERS_PATH",
    "VDPAU_DRIVER_PATH",
    "CUDA_INJECTION64_PATH",
    "SPA_PLUGIN_DIR",
    "SPA_SUPPORT_LIB",
    "PIPEWIRE_MODULE_DIR",
    "PIPEWIRE_CONFIG_DIR",
    "PIPEWIRE_CONFIG_NAME",
    "PIPEWIRE_CONFIG_PREFIX",
    "ALSA_CONFIG_DIR",
    "ALSA_CONFIG_PATH",
    "ALSA_PLUGIN_DIR",
  };
}  // namespace

TEST(ProcessEnvironmentSecurity, RemovesModuleLoaders) {
  std::array<std::optional<environment_guard_t>, unsafe_environment_variables.size()> guards;
  for (std::size_t index = 0; index < unsafe_environment_variables.size(); ++index) {
    const auto *variable = unsafe_environment_variables[index];
    guards[index].emplace(variable);
    ASSERT_EQ(setenv(variable, "/tmp/untrusted-module", 1), 0);
  }

  ASSERT_TRUE(platf::sanitize_process_environment());
  for (const auto *variable : unsafe_environment_variables) {
    EXPECT_EQ(std::getenv(variable), nullptr) << variable;
  }
}

TEST(ProcessEnvironmentSecurity, PreservesTraySessionVariables) {
  // 托盤與子程式要用的工作階段變數不能被清掉
  environment_guard_t platform_theme_guard {"QT_QPA_PLATFORMTHEME"};
  environment_guard_t wayland_display_guard {"WAYLAND_DISPLAY"};
  environment_guard_t display_guard {"DISPLAY"};
  environment_guard_t runtime_dir_guard {"XDG_RUNTIME_DIR"};
  environment_guard_t vaapi_name_guard {"LIBVA_DRIVER_NAME"};
  ASSERT_EQ(setenv("QT_QPA_PLATFORMTHEME", "gtk3", 1), 0);
  ASSERT_EQ(setenv("WAYLAND_DISPLAY", "wayland-test", 1), 0);
  ASSERT_EQ(setenv("DISPLAY", ":7", 1), 0);
  ASSERT_EQ(setenv("XDG_RUNTIME_DIR", "/run/user/test", 1), 0);
  ASSERT_EQ(setenv("LIBVA_DRIVER_NAME", "nvidia", 1), 0);

  ASSERT_TRUE(platf::sanitize_process_environment());
  EXPECT_STREQ(std::getenv("QT_QPA_PLATFORMTHEME"), "gtk3");
  EXPECT_STREQ(std::getenv("WAYLAND_DISPLAY"), "wayland-test");
  EXPECT_STREQ(std::getenv("DISPLAY"), ":7");
  EXPECT_STREQ(std::getenv("XDG_RUNTIME_DIR"), "/run/user/test");
  EXPECT_STREQ(std::getenv("LIBVA_DRIVER_NAME"), "nvidia");
}

TEST(ProcessEnvironmentSecurity, SucceedsWhenNothingIsSet) {
  std::array<std::optional<environment_guard_t>, unsafe_environment_variables.size()> guards;
  for (std::size_t index = 0; index < unsafe_environment_variables.size(); ++index) {
    guards[index].emplace(unsafe_environment_variables[index]);
    unsetenv(unsafe_environment_variables[index]);
  }
  EXPECT_TRUE(platf::sanitize_process_environment());
}

// DRM 執行緒的佇列用 reject：滿了拒收、已排隊的保留；停止後拒收
TEST(QueueOverflowPolicy, RejectKeepsQueuedItems) {
  using queue_t = safe::queue_t<int>;
  queue_t q {2, queue_t::overflow_policy_e::reject};
  EXPECT_TRUE(q.raise(1));
  EXPECT_TRUE(q.raise(2));
  EXPECT_FALSE(q.raise(3));
  EXPECT_EQ(q.cleared_count(), 0u);
  auto a = q.pop();
  ASSERT_TRUE(a);
  EXPECT_EQ(*a, 1);
  EXPECT_TRUE(q.raise(4));
  auto b = q.pop();
  auto c = q.pop();
  ASSERT_TRUE(b);
  ASSERT_TRUE(c);
  EXPECT_EQ(*b, 2);
  EXPECT_EQ(*c, 4);
  q.stop();
  EXPECT_FALSE(q.raise(5));
}

// 預設（drop_oldest）維持原本的行為：滿了整批清掉、計一次 cleared_count，新項目照收
TEST(QueueOverflowPolicy, DefaultDropOldestUnchanged) {
  safe::queue_t<int> q {2};
  EXPECT_TRUE(q.raise(1));
  EXPECT_TRUE(q.raise(2));
  EXPECT_TRUE(q.raise(3));
  EXPECT_EQ(q.cleared_count(), 1u);
  auto a = q.pop();
  ASSERT_TRUE(a);
  EXPECT_EQ(*a, 3);
  EXPECT_FALSE(q.peek());
}

// DRM 執行緒的佇列元素型別
TEST(QueueOverflowPolicy, RejectWithFunctionTasks) {
  using queue_t = safe::queue_t<std::function<void()>>;
  queue_t q {1, queue_t::overflow_policy_e::reject};
  int ran = 0;
  EXPECT_TRUE(q.raise([&ran]() {
    ++ran;
  }));
  EXPECT_FALSE(q.raise([&ran]() {
    ran += 100;
  }));
  auto task = q.pop();
  ASSERT_TRUE(task);
  (*task)();
  EXPECT_EQ(ran, 1);
}

#endif  // __linux__
