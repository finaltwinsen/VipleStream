/**
 * @file src/xfer_as_user.h
 * @brief §XFER-AS-USER（R002）：收 client 傳來的檔案時，檔案動作要用誰的身分做。
 *
 * 純邏輯：不依賴 Sunshine 其他標頭、沒有 I/O、沒有 log。file_transfer.cpp 把 Windows 的模擬函式帶進來；
 * 單元測試用一個假的檔案系統跑重現順序（tests/unit/test_xfer_as_user.cpp）。
 *
 * 重現順序（Windows 服務＝LocalSystem）：
 *   1. 主機上一個一般權限的使用者，把自己的「下載」換成指向受保護位置（例如 System32）的 junction，
 *      或把「下載」的位置改到那裡。兩種都不需要系統管理員權限；
 *   2. 他從托盤選「從 client 接收檔案」，在已配對的 client 上選一個檔——檔名與內容都由他決定；
 *   3. 改之前服務用自己的身分建立資料夾、建檔，傳到一半取消時也用自己的身分刪檔 → 內容寫進他自己寫不進去的地方，
 *      或刪掉那裡的同名檔案，一般使用者就拿到系統權限。
 *
 * 做法：資料夾是誰的，動作就用誰的身分做（建資料夾、挑不撞名的檔名、開檔、刪檔、查剩餘空間都是）。連到哪裡都一樣，他自己
 * 寫不進去的就寫不進去。
 * 為什麼不是「看到 reparse point 就拒絕」：OneDrive 與被重新導向的資料夾本來就帶 reparse point，會擋到正常的使用者；檢查完到
 * 開檔之間也還能被換掉。用他的身分還順便讓網路磁碟上的下載資料夾寫得進去——那裡只有他連得到，服務連不到。
 */
#pragma once

#include <utility>

namespace xfer_as_user {

  /// 收檔的資料夾是誰的
  template<class Token>
  struct owner_t {
    bool signed_in_user = false;  ///< false＝行程自己的資料夾（不是服務，或服務但沒有人登入）
    Token token {};  ///< 那個使用者的權杖。傳輸收尾後放掉；和上面的旗標分開記，權杖空了不會被看成「自己的資料夾」
  };

  /**
   * @brief 用資料夾主人的身分做一件檔案動作。
   * @param impersonate `bool(const Token &, 可呼叫物件)`：換成那個身分執行，換得過去而且做完才回 true
   * @param fn 要做的事。會在別人的身分下執行，不要在裡面寫 log、載入模組或開新行程
   * @return false＝沒有做（或中途被打斷）。換不過去時絕不退回行程自己的身分——那正是要避免的事
   */
  template<class Token, class Impersonate, class Fn>
  [[nodiscard]] bool act(const owner_t<Token> &owner, Impersonate &&impersonate, Fn &&fn) {
    if (!owner.signed_in_user) {
      std::forward<Fn>(fn)();
      return true;
    }
    if (!owner.token) {
      return false;
    }
    bool ran = false;
    const bool ok = std::forward<Impersonate>(impersonate)(owner.token, [&]() {
      fn();
      ran = true;
    });
    return ok && ran;
  }

}  // namespace xfer_as_user
