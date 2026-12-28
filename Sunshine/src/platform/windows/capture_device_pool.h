/**
 * @file src/platform/windows/capture_device_pool.h
 * @brief §REVIEW-1224 P11-1：列舉顯示器與開擷取這一小段時間裡，同一張卡只建一次 D3D11 裝置（純邏輯，單元測試直接 include）。
 *
 * 行程裡沒有別的裝置活著時，NVIDIA 每次 D3D11CreateDevice 都要重新載入驅動（實測 RTX 5060 Ti 每次約 205 ms）。
 * 原本開場是「列舉測一次、init() 測一次、init_device() 再建一次」，每次用完就丟，等於載入三次；探測編碼器也一樣。
 *
 * 只在範圍（platf::capture_device_scope_t）活著的期間共用，範圍結束就放掉，不留常駐裝置：筆電的獨顯照樣能休眠。
 * 每條執行緒各自一份，所以不需要鎖，也不會把正在串流的擷取裝置交給別人。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace platf::dxgi::device_pool {
  /**
   * @brief 依顯示卡（LUID）留著剛建好的裝置。
   * @tparam Ops 裝置的操作：`device`（擁有一份參考、可搬移、可轉 bool）、`static device share(device &)`（多拿一份參考）、
   *             `static bool usable(device &)`（裝置還活著，沒有被移除或重設）。
   */
  template<class Ops>
  class pool_t {
  public:
    using device = typename Ops::device;

    /// 這張卡已經有裝置就多拿一份參考；沒有、已經遺失、或這個範圍不再共用時回空的（呼叫端自己建）
    device take(std::uint64_t luid) {
      const auto it = find(luid);
      if (it == entries_.end()) {
        return device {};
      }
      if (!Ops::usable(it->second)) {
        entries_.erase(it);
        return device {};
      }
      ++reused_;
      return Ops::share(it->second);
    }

    /// 呼叫端剛建好、而且確認能用的裝置。同一張卡已經有一個就換成新的這個
    void put(std::uint64_t luid, device &dev) {
      if (!sharing_ || !dev) {
        return;
      }
      const auto it = find(luid);
      if (it != entries_.end()) {
        it->second = Ops::share(dev);
      } else {
        entries_.emplace_back(luid, Ops::share(dev));
      }
    }

    /// 目前留著、還能用的裝置各多拿一份參考（§LAUNCH-WARM：探測完先握著，等擷取開好再放）
    std::vector<device> share_all() {
      std::vector<device> out;
      for (auto &e : entries_) {
        if (Ops::usable(e.second)) {
          out.push_back(Ops::share(e.second));
        }
      }
      return out;
    }

    /// 開擷取失敗過：裝置本身可能就是原因。這個範圍剩下的時間都改回每次建新的，跟沒有共用時一樣
    void stop_sharing() {
      sharing_ = false;
      entries_.clear();
    }

    void count_created() {
      ++created_;
    }

    [[nodiscard]] int created() const {
      return created_;
    }

    [[nodiscard]] int reused() const {
      return reused_;
    }

  private:
    auto find(std::uint64_t luid) {
      return std::find_if(entries_.begin(), entries_.end(), [luid](const auto &e) {
        return e.first == luid;
      });
    }

    std::vector<std::pair<std::uint64_t, device>> entries_;
    bool sharing_ = true;
    int created_ = 0;
    int reused_ = 0;
  };
}  // namespace platf::dxgi::device_pool
