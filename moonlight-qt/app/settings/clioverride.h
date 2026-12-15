#pragma once

// §CLI-NOPERSIST（2026-12-06）：命令列（`stream --quic`、`--video-codec` 等）帶的值只用在那一場，不寫回使用者的設定。
//
// 做法：解析命令列之前與之後，各取一份「save() 會寫出去的鍵值」；兩份不同的鍵記成 pin＝{命令列套上去的值, 原本的值}。
// save() 寫出之前，現值仍等於命令列的值的鍵改寫回原本的值；串流中被使用者另外改掉的（例如快捷鍵切換的方向盤模式）
// 照現值存——那是使用者這一刻的選擇，不是命令列帶的。
//
// 純樣板、不依賴 Qt：app 裡用 QMap<QString, QVariant>，單元測試用 std::map。

#include <utility>

namespace clioverride {

namespace detail {
// QMap 的迭代器用 key()／value()，std::map 的用 ->first／->second。QMap 的值剛好是 std::pair 時兩種都成立，
// 用 int／long 的多載優先順序讓 key()／value() 先選上
template <class It>
auto itKeyImpl(const It& it, int) -> decltype(it.key()) { return it.key(); }
template <class It>
auto itKeyImpl(const It& it, long) -> decltype((it->first)) { return it->first; }
template <class It>
auto itValueImpl(const It& it, int) -> decltype(it.value()) { return it.value(); }
template <class It>
auto itValueImpl(const It& it, long) -> decltype((it->second)) { return it->second; }
template <class It>
decltype(auto) itKey(const It& it) { return itKeyImpl(it, 0); }
template <class It>
decltype(auto) itValue(const It& it) { return itValueImpl(it, 0); }
}  // namespace detail

/**
 * @brief 比較命令列套用前（base）與套用後（cur）的鍵值，把不同的鍵記進 pins：pins[key] = {cur 的值, base 的值}。
 *        已經有 pin 的鍵（同一個行程解析第二次）保留第一次記的原本值、只更新命令列的值。
 *        base 是套用過既有 pins 的那一份（＝save() 這時會寫出去的值），所以第二次解析比的也是「設定檔裡的值」。
 *        只有一邊有的鍵不記（兩份由同一個函式產生，正常不會發生）。
 */
template <class Map, class PinMap>
void recordPins(const Map& base, const Map& cur, PinMap& pins)
{
    for (auto it = cur.begin(); it != cur.end(); ++it) {
        const auto& key = detail::itKey(it);
        const auto bit = base.find(key);
        // §REVIEW-1215 R054：不修——值回到原本的值時不清舊的 pin；清掉會改變「命令列參數不寫進設定檔」的行為
        // （頭盔啟動器與測試腳本都靠它），沒有實測過多次解析的情境。
        if (bit == base.end() || detail::itValue(bit) == detail::itValue(it)) {
            continue;
        }
        const auto pit = pins.find(key);
        if (pit != pins.end()) {
            detail::itValue(pit).first = detail::itValue(it);
        }
        else {
            pins[key] = std::make_pair(detail::itValue(it), detail::itValue(bit));
        }
    }
}

/**
 * @brief save() 寫出之前套用：現值仍是命令列的值的鍵，改成原本的值；回傳改了幾個鍵（記 log 用）。
 * §REVIEW-1215 R054：以「現值等於命令列帶的值」判斷是否回寫是既有的啟發式；使用者若在串流中剛好手動改成同一個值，
 * 存檔時仍會還原成原值，這是已知限制（要精確區分需在 UI 改值時直接清除 pin，範圍大於本輪）。
 */
template <class Map, class PinMap>
int applyPins(Map& out, const PinMap& pins)
{
    int n = 0;
    for (auto pit = pins.begin(); pit != pins.end(); ++pit) {
        auto it = out.find(detail::itKey(pit));
        if (it != out.end() && detail::itValue(it) == detail::itValue(pit).first) {
            detail::itValue(it) = detail::itValue(pit).second;
            ++n;
        }
    }
    return n;
}

}  // namespace clioverride
