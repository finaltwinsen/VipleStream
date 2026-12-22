/**
 * @file src/browser_sandbox.h
 * @brief 瀏覽器閘道的執行身分與檔案權限（§BROWSER）。
 *
 * 閘道收外面來的連線，又用到幾個第三方的網路函式庫；它要是被攻破，不能等於拿到 server 的權限。
 *  - Windows：server 是 SYSTEM，閘道改用 LocalService、拿掉所有特權、完整性降到 medium。
 *  - Linux：server 與閘道同一個使用者，用 Landlock 限制檔案（讀不到家目錄與 server 的設定），並清掉繼承來的能力。
 *    Landlock 不管「連線到檔案路徑型的 UNIX socket」：連得到使用者的 D-Bus 就能請 systemd 在外面替它執行程式，
 *    所以再用 seccomp 不讓它開 UNIX socket。
 * 憑證與私鑰由 server 讀好、經 stdin 交過去，閘道不需要讀得到它們。
 */
#pragma once

#include <filesystem>
#include <string>

namespace browser_stream::sandbox {
#ifdef _WIN32
  /**
   * @brief 閘道要用的權杖。
   * @param token（HANDLE）server 不是以 SYSTEM 執行時（開發機的可攜執行）是空的：本來就沒有多的權限，沿用自己的身分。
   * @return 失敗回 false；這時不可以改用 SYSTEM 開閘道。
   */
  bool gateway_token(void *&token, std::string &err);

  /**
   * @brief 這段期間以閘道的身分做事。
   *
   * browser\devices\ 是閘道寫得動的資料夾：被攻破的閘道可以把它換成連結，讓 SYSTEM 去刪、去讀別的地方。
   * server 要動裡面的檔案時改用閘道的權限，能動到的就不會比閘道自己多。server 不是 SYSTEM 時什麼都不做。
   */
  class as_gateway_t {
  public:
    as_gateway_t();
    ~as_gateway_t();
    as_gateway_t(const as_gateway_t &) = delete;
    as_gateway_t &operator=(const as_gateway_t &) = delete;

    /// false＝換不成，不可以繼續
    explicit operator bool() const {
      return ok_;
    }

  private:
    bool ok_ = false;
    bool active_ = false;
  };
#elif defined(__linux__)
  struct landlock_t {
    int fd = -1;
    int abi = 0;  ///< 0＝這個核心沒有 Landlock，不限制檔案

    /// 核心有 Landlock 卻建不出規則（例如檔案代碼用完）：不可以當成沒有而放行
    bool failed() const {
      return abi > 0 && fd < 0;
    }
  };

  /**
   * @brief 在 fork 之前準備好規則。
   * @param exe 閘道的執行檔；它旁邊的 lib 也要讀得到。
   * @param assets 網頁檔（唯讀）。
   * @param state 配對資料夾（讀寫）。
   */
  landlock_t prepare(const std::filesystem::path &exe, const std::filesystem::path &assets, const std::filesystem::path &state);

  /// fork 之後、exec 之前在子行程呼叫；只用 async-signal-safe 的系統呼叫。回 false＝套不上，不可以繼續
  bool enter(const landlock_t &rules) noexcept;
#endif
}  // namespace browser_stream::sandbox
