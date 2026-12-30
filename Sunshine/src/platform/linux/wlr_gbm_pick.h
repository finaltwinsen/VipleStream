/**
 * @file src/platform/linux/wlr_gbm_pick.h
 * @brief §WLR-GBM：GBM 緩衝候選的選擇與推進，只用標準函式庫。
 *
 * 有些驅動（實測 NVIDIA）的 GBM 不支援 LINEAR＋RENDERING，用它建緩衝
 * 每張都失敗。所以對每個 render node 依序試兩種旗標：
 * (a) RENDERING｜LINEAR，(b) 只有 RENDERING（modifier 照樣用
 * gbm_bo_get_modifier 取得送給合成器）；同一個 node 的兩種都試完才換 node。
 * 建緩衝失敗、或合成器以 buffer_params_failed 拒絕，就推進到下一個候選
 * 並重新請求這一張；全部試完才算失敗。成功後把這個候選記住，
 * 之後每一場（含重新建 display）都從它開始，不可每張重試。
 *
 * 真正開 node、建 GBM 緩衝與送 params 在 wayland.cpp，這一隻只做
 * 候選清單與「現在試哪一個／失敗換哪一個／成功記哪一個」的決策。
 */
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace wlr_gbm_pick {
  /// 一個候選：哪個 render node、要不要 LINEAR（true＝(a)，false＝(b)）
  struct candidate_t {
    std::string node_path;
    bool linear = false;

    bool operator==(const candidate_t &) const = default;
  };

  /// 候選清單：每個 node 先 (a) LINEAR 再 (b) 非 LINEAR，node 順序照列舉順序。
  inline std::vector<candidate_t> make_candidates(const std::vector<std::string> &nodes) {
    std::vector<candidate_t> out;
    out.reserve(nodes.size() * 2);
    for (const auto &node : nodes) {
      out.push_back({node, true});
      out.push_back({node, false});
    }
    return out;
  }

  /**
   * @brief 一場（或連續重試）的候選推進狀態。
   *
   * reset() 時若有 remembered 候選就從它開始（它在清單上才算，節點換過
   * 就從頭來）；推進只往後不繞回去——排在 remembered 前面的候選是上一場
   * 已經失敗過的，不必再試。全部候選都失敗後 exhausted()，呼叫端等一段
   * 時間（至少 1 秒）再以 reset() 從頭重來，不可原地連續重試洗 log。
   */
  class picker_t {
  public:
    void reset(std::vector<std::string> nodes, std::optional<candidate_t> remembered = std::nullopt) {
      candidates_ = make_candidates(nodes);
      index_ = 0;
      if (remembered) {
        for (std::size_t i = 0; i < candidates_.size(); ++i) {
          if (candidates_[i] == *remembered) {
            index_ = i;
            break;
          }
        }
      }
    }

    /// 現在要試的候選；試完回 nullopt
    std::optional<candidate_t> current() const {
      if (index_ >= candidates_.size()) {
        return std::nullopt;
      }
      return candidates_[index_];
    }

    bool exhausted() const {
      return !current().has_value();
    }

    /// 還剩幾個候選（含現在這一個）
    std::size_t remaining() const {
      return index_ < candidates_.size() ? candidates_.size() - index_ : 0;
    }

    /**
     * @brief 現在這個候選失敗（建不出緩衝或被合成器拒絕）：換下一個。
     * @return 換完之後還有候選可試
     */
    bool advance_on_failure() {
      if (exhausted()) {
        return false;
      }
      ++index_;
      return !exhausted();
    }

    /// 現在這個候選成功了：記住它，下一場 reset 時帶著它從這裡開始
    void note_success() {
      if (const auto now = current()) {
        remembered_ = now;
      }
    }

    std::optional<candidate_t> remembered() const {
      return remembered_;
    }

  private:
    std::vector<candidate_t> candidates_;
    std::size_t index_ = 0;
    std::optional<candidate_t> remembered_;
  };
}  // namespace wlr_gbm_pick
