/**
 * @file src/rollback_guard.h
 * @brief §T61：session::start() 用的回滾動作堆疊。依序登記，失敗時反序執行，成功時取消。
 *
 * 為什麼不用 std::function／vector：登記發生在副作用之後，本身若配置失敗就沒辦法再補救；
 * 這裡用固定容量的小緩衝，只接受可平凡複製、解構的小型呼叫物件（例如捕捉參考的 lambda），登記不配置、不丟例外。
 */
#pragma once

#include <cstddef>
#include <exception>
#include <new>
#include <type_traits>
#include <utility>

namespace rollback_guard {
  class guard_t {
  public:
    static constexpr std::size_t k_capacity = 24;
    static constexpr std::size_t k_action_size = sizeof(void *) * 2;

    guard_t() = default;
    guard_t(const guard_t &) = delete;
    guard_t &operator=(const guard_t &) = delete;

    ~guard_t() noexcept {
      run();
    }

    /**
     * @brief 登記一個回滾動作。不配置記憶體，所以 noexcept。
     */
    template<class F>
    void push(F &&f) noexcept {
      using action_t = std::decay_t<F>;
      static_assert(sizeof(action_t) <= k_action_size, "rollback action is too large");
      static_assert(std::is_trivially_copyable_v<action_t>, "rollback action must be trivially copyable");
      static_assert(std::is_trivially_destructible_v<action_t>, "rollback action must be trivially destructible");
      if (used_ == k_capacity) {
        // 容量是原始碼裡的固定上限；真的用完是程式錯誤，直接中止（不可在 noexcept 裡丟例外）
        std::terminate();
      }
      auto &slot = slots_[used_++];
      slot.object = ::new (static_cast<void *>(slot.storage)) action_t(std::forward<F>(f));
      slot.invoke = [](void *object) {
        (*static_cast<action_t *>(object))();
      };
    }

    /// 依登記的相反順序執行所有尚未執行的動作；任一動作丟例外都吞掉，繼續執行其餘動作。
    void run() noexcept {
      while (used_ != 0) {
        auto &slot = slots_[--used_];
        try {
          slot.invoke(slot.object);
        } catch (...) {
        }
      }
    }

    /// 成功路徑：不再回滾。
    void dismiss() noexcept {
      used_ = 0;
    }

    std::size_t size() const noexcept {
      return used_;
    }

  private:
    struct slot_t {
      alignas(std::max_align_t) unsigned char storage[k_action_size] {};
      void *object = nullptr;
      void (*invoke)(void *) = nullptr;
    };

    slot_t slots_[k_capacity] {};
    std::size_t used_ = 0;
  };
}  // namespace rollback_guard
