/**
 * @file auth.h
 * @brief 配對碼、裝置檔與限速（docs/specs/browser_streaming.md §3、§4）。
 */
#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace gw {
  struct device_t {
    std::string id;  ///< 16 個十六進位字元，同時是檔名
    std::string name;
  };

  class auth_t {
  public:
    /**
     * @brief 限次以來源計，不是整組配對碼共用。
     *
     * 共用的話，沒登入的人只要每隔幾秒送一個亂猜的碼，正確的人就永遠配對不了。全體另有寬鬆的上限：配對碼有效的 10 分鐘內
     * 最多猜 1200 次，猜中的機會約八萬分之一。
     */
    static constexpr int max_tries = 5;
    static constexpr size_t max_per_minute = 10;
    static constexpr size_t max_per_minute_all = 120;

    explicit auth_t(std::filesystem::path state_dir);

    enum class pair_result_e {
      ok,
      bad_request,  ///< 不是 8 位數字
      invalid,  ///< 錯的、過期的、沒有配對碼：對外不分，免得被拿來探測現在有沒有在配對
      rate_limited,
      failed  ///< 寫不進檔案
    };

    struct pair_t {
      pair_result_e result;
      std::string cookie;  ///< 成功時的 `<id>.<token>`
    };

    /// name 已經由呼叫端清過。now＝系統時間秒。source＝要求從哪裡來（client_source）；空的＝認不出來，只算進全體的上限
    pair_t pair(std::string_view code, std::string_view name, int64_t now, const std::string &source = {});

    /// 驗證器的 6 位數（要問 server，見 host_client）還是配對碼（這裡自己比）
    static bool is_otp(std::string_view code);

    /**
     * @brief 去問 server 之前先看次數。ok＝可以問；rate_limited＝先擋下來。
     *
     * 每分鐘的次數和配對碼合算（同一個來源不會因為換一種碼就多猜幾次）；全體的上限分開算，
     * 有人亂試 6 位數時一次性配對碼照樣能用。連續錯太多次的停用由 server 決定。
     */
    pair_result_e admit_otp(int64_t now, const std::string &source);

    /// 登記一個已經確認可以配對的瀏覽器。name 已經由呼叫端清過
    pair_t add_device(std::string_view name, int64_t now);

    /// cookie 的值（`<id>.<token>`）對得上才回傳裝置
    std::optional<device_t> authenticate(std::string_view cookie, int64_t now);
    bool exists(std::string_view id) const;
    void revoke(std::string_view id);

  private:
    std::filesystem::path device_path(std::string_view id) const;

    struct source_t {
      std::deque<int64_t> recent;
      std::string code;  ///< wrong 是對哪一組配對碼算的（檔案裡的雜湊）；產生新的就重新算
      int wrong {};
      int64_t last {};
    };

    source_t &source_of(const std::string &source, int64_t now);

    std::filesystem::path dir;
    std::map<std::string, source_t> sources;
    std::deque<int64_t> attempts;
    std::deque<int64_t> otp_attempts;
  };
}  // namespace gw
